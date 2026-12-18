// Copyright 2026 gRPC authors.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include <grpc/impl/channel_arg_names.h>
#include <grpc/slice.h>
#include <grpc/slice_buffer.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <vector>

#include "src/core/ext/transport/chttp2/transport/http2_settings.h"
#include "src/core/ext/transport/chttp2/transport/http2_settings_manager.h"
#include "src/core/ext/transport/chttp2/transport/http2_status.h"
#include "src/core/ext/transport/chttp2/transport/internal_channel_arg_names.h"
#include "src/core/ext/transport/chttp2/transport/transport_common.h"
#include "src/core/ext/transport/h2rust/compat/h2rust_platform.h"
#include "src/core/lib/experiments/experiments.h"
#include "src/core/util/no_destruct.h"
#include "src/core/util/time.h"
#include "absl/container/flat_hash_map.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"

namespace grpc_core {
namespace h2rust {

namespace {
constexpr int64_t kInitialBdpDefault = 65536;
}  // namespace

absl::Status StatusFromHttp2Error(uint32_t code, absl::string_view msg) {
  switch (static_cast<http2::Http2ErrorCode>(code)) {
    case http2::Http2ErrorCode::kNoError:
      return absl::OkStatus();
    case http2::Http2ErrorCode::kCancel:
      return absl::CancelledError(msg);
    case http2::Http2ErrorCode::kRefusedStream:
      return absl::UnavailableError(msg);
    case http2::Http2ErrorCode::kEnhanceYourCalm:
      return absl::ResourceExhaustedError(msg);
    case http2::Http2ErrorCode::kConnectError:
      return absl::UnavailableError(msg);
    case http2::Http2ErrorCode::kInadequateSecurity:
      return absl::PermissionDeniedError(msg);
    default:
      return absl::InternalError(
          absl::StrFormat("%s (http2 error %u)", msg, code));
  }
}

ServerMetadataHandle MakeErrorTrailers(absl::Status status, bool cancelled) {
  auto md = ServerMetadataFromStatus(std::move(status));
  if (cancelled) {
    md->Set(GrpcCallWasCancelled(), true);
  }
  return md;
}

const grpc_slice* InternStaticSliceRaw(const Slice& s) {
  const absl::string_view sv = s.as_string_view();
  if (sv.size() > 256) return nullptr;
  static constexpr size_t kArenaBytes = 64 * 1024;
  static constexpr size_t kMaxEntries = 256;
  static absl::Mutex mu(absl::kConstInit);
  static char arena[kArenaBytes];
  static size_t used = 0;
  static grpc_slice slices[kMaxEntries];
  static size_t count = 0;
  static NoDestruct<absl::flat_hash_map<absl::string_view, const grpc_slice*>>
      index;
  absl::MutexLock lock(mu);
  if (auto it = index->find(sv); it != index->end()) {
    return it->second;
  }
  if (count >= kMaxEntries) return nullptr;
  grpc_slice raw;
  absl::string_view key_sv;
  if (sv.size() <= GRPC_SLICE_INLINED_SIZE) {
    raw.refcount = nullptr;
    raw.data.inlined.length = static_cast<uint8_t>(sv.size());
    if (!sv.empty()) {
      std::memcpy(raw.data.inlined.bytes, sv.data(), sv.size());
    }
    slices[count] = raw;
    key_sv = absl::string_view(
        reinterpret_cast<const char*>(slices[count].data.inlined.bytes),
        sv.size());
  } else {
    if (used + sv.size() > kArenaBytes) return nullptr;
    char* dst = arena + used;
    std::memcpy(dst, sv.data(), sv.size());
    used += sv.size();
    raw.refcount = grpc_slice_refcount::NoopRefcount();
    raw.data.refcounted.bytes = reinterpret_cast<uint8_t*>(dst);
    raw.data.refcounted.length = sv.size();
    slices[count] = raw;
    key_sv = absl::string_view(dst, sv.size());
  }
  const grpc_slice* slot = &slices[count++];
  index->emplace(key_sv, slot);
  return slot;
}

Slice InternStaticPeerSlice(absl::string_view sv) {
  if (sv.empty() || sv.size() > 256) {
    return Slice::FromCopiedString(sv);
  }
  static constexpr size_t kMaxEntries = 512;
  static constexpr size_t kArenaBytes = 32 * 1024;
  static std::atomic<bool> full{false};
  static absl::Mutex mu(absl::kConstInit);
  static char arena[kArenaBytes];
  static size_t used = 0;
  static grpc_slice slices[kMaxEntries];
  static size_t count = 0;
  static NoDestruct<absl::flat_hash_map<absl::string_view, const grpc_slice*>>
      index;
  // Once the 512-entry table is full (e.g., ephemeral-port churn), bypass the
  // global mutex completely and return an owned refcounted copy.
  if (GPR_UNLIKELY(full.load(std::memory_order_relaxed))) {
    return Slice::FromCopiedString(sv);
  }
  absl::MutexLock lock(mu);
  if (auto it = index->find(sv); it != index->end()) {
    return Slice(*it->second);
  }
  if (count >= kMaxEntries) {
    full.store(true, std::memory_order_relaxed);
    return Slice::FromCopiedString(sv);
  }
  if (used + sv.size() > kArenaBytes) {
    if (kArenaBytes - used < 16) {
      full.store(true, std::memory_order_relaxed);
    }
    return Slice::FromCopiedString(sv);
  }
  char* dst = arena + used;
  std::memcpy(dst, sv.data(), sv.size());
  used += sv.size();
  grpc_slice raw;
  raw.refcount = grpc_slice_refcount::NoopRefcount();
  raw.data.refcounted.bytes = reinterpret_cast<uint8_t*>(dst);
  raw.data.refcounted.length = sv.size();
  slices[count] = raw;
  const grpc_slice* slot = &slices[count++];
  index->emplace(absl::string_view(dst, sv.size()), slot);
  if (count >= kMaxEntries) {
    full.store(true, std::memory_order_relaxed);
  }
  return Slice(raw);
}

uint32_t ComputeBdpTargetWindow(int64_t bdp_estimate, double memory_pressure) {
  const double bdp = static_cast<double>(bdp_estimate) * 2.0;
  auto lerp = [](double t, double t_min, double t_max, double a, double b) {
    return a + ((b - a) * (t - t_min) / (t_max - t_min));
  };
  constexpr double kAnythingGoesPressure = 0.2;
  constexpr double kAdjustedToBdpPressure = 0.5;
  constexpr double kOneMegabyte = 1024.0 * 1024.0;
  const double kAnythingGoesWindow = std::max(4.0 * kOneMegabyte, bdp);
  double raw = 0.0;
  if (memory_pressure < kAnythingGoesPressure) {
    raw = kAnythingGoesWindow;
  } else if (memory_pressure < kAdjustedToBdpPressure) {
    raw = lerp(memory_pressure, kAnythingGoesPressure, kAdjustedToBdpPressure,
               kAnythingGoesWindow, bdp);
  } else if (memory_pressure < 1.0) {
    raw = lerp(memory_pressure, kAdjustedToBdpPressure, 1.0, bdp, 0.0);
  }
  constexpr uint32_t kMaxInitWin = 1u << 30;  // 1 GiB
  constexpr uint32_t kMinPosInitWin = 1024;
  const uint32_t clamped = static_cast<uint32_t>(
      std::clamp(raw, 0.0, static_cast<double>(kMaxInitWin)));
  if (clamped < kMinPosInitWin) return 0;
  const uint32_t target = RoundUpPow2U32(clamped);
  return std::min(target, Http2Settings::max_initial_window_size());
}

H2RustConfig BuildRustConfig(const ChannelArgs& args, bool is_client,
                             double initial_memory_pressure) {
  Http2Settings local;
  InitLocalSettings(local, is_client);
  ReadSettingsFromChannelArgs(args, local, is_client);

  const bool bdp_probe = args.GetBool(GRPC_ARG_HTTP2_BDP_PROBE).value_or(true);
  if (bdp_probe) {
    const uint32_t init_target =
        ComputeBdpTargetWindow(kInitialBdpDefault, initial_memory_pressure);
    if (!args.Contains(GRPC_ARG_HTTP2_STREAM_LOOKAHEAD_BYTES)) {
      local.SetInitialWindowSize(init_target);
    }
    if (!args.Contains(GRPC_ARG_HTTP2_MAX_FRAME_SIZE)) {
      local.SetMaxFrameSize(std::clamp(init_target,
                                       Http2Settings::min_max_frame_size(),
                                       Http2Settings::max_max_frame_size()));
    }
  }

  H2RustConfig cfg{};
  cfg.is_client = is_client ? 1 : 0;
  cfg.init_conn_window = std::max<uint32_t>(
      local.initial_window_size(),
      static_cast<uint32_t>(std::min<uint64_t>(
          uint64_t{local.initial_window_size()} * 4u, 16u * 1024u * 1024u)));
  cfg.init_stream_window = local.initial_window_size();
  cfg.max_frame_size = local.max_frame_size();
  cfg.max_concurrent_streams = local.max_concurrent_streams();
  cfg.max_header_list_size = local.max_header_list_size();
  cfg.header_table_size = local.header_table_size();
  cfg.allow_true_binary = local.allow_true_binary_metadata() ? 1 : 0;
  cfg.allow_security_frame =
      args.GetBool(GRPC_ARG_SECURITY_FRAME_ALLOWED).value_or(false) ? 1 : 0;
  cfg.max_security_frame_size = static_cast<uint32_t>(
      std::clamp<int>(args.GetInt(GRPC_ARG_MAX_SECURITY_FRAME_SIZE)
                          .value_or(Http2Settings::min_max_frame_size()),
                      0, Http2Settings::min_max_frame_size()));
  if (args.GetBool(GRPC_ARG_EXPERIMENTAL_HTTP2_PREFERRED_CRYPTO_FRAME_SIZE)
          .value_or(false)) {
    cfg.preferred_receive_crypto_frame_size = std::clamp<uint32_t>(
        local.max_frame_size() * 2u,
        Http2Settings::min_preferred_receive_crypto_message_size(),
        Http2Settings::max_preferred_receive_crypto_message_size());
  }
  cfg.ack_pings = args.GetBool("grpc.http2.ack_pings").value_or(true) ? 1 : 0;
  cfg.init_streams_before_ack = local.max_concurrent_streams();
  cfg.max_concurrent_streams_overload_protection =
      args.GetBool(GRPC_ARG_MAX_CONCURRENT_STREAMS_OVERLOAD_PROTECTION)
              .value_or(true)
          ? 1
          : 0;
  cfg.max_deallocating_streams = static_cast<uint32_t>(std::max<int>(
      0, args.GetInt("grpc.http2.max_deallocating_streams")
             .value_or(IsH2MaxDeallocatingStreamsHeadroomEnabled() ? 100 : 0)));
  cfg.max_requests_per_read = static_cast<uint32_t>(std::clamp<int>(
      args.GetInt("grpc.http2.max_requests_per_read").value_or(32), 1, 10000));
  cfg.ping_on_rst_stream_percent = static_cast<uint8_t>(std::clamp<int>(
      args.GetInt("grpc.http2.ping_on_rst_stream_percent").value_or(1), 0,
      100));
  const int initial_seq =
      args.GetInt(GRPC_ARG_HTTP2_INITIAL_SEQUENCE_NUMBER).value_or(-1);
  if (initial_seq > 0) {
    const uint32_t expected_parity = is_client ? 1u : 0u;
    if ((static_cast<uint32_t>(initial_seq) & 1u) != expected_parity) {
      LOG(ERROR) << GRPC_ARG_HTTP2_INITIAL_SEQUENCE_NUMBER
                 << ": low bit must be " << expected_parity << " on "
                 << (is_client ? "client" : "server");
    } else {
      cfg.initial_sequence_number = static_cast<uint32_t>(initial_seq);
    }
  }
  const Http2KeepaliveDefaults ka_defaults =
      GetHttp2KeepaliveDefaults(is_client);
  const Duration ka_time =
      std::max(Duration::Milliseconds(1),
               args.GetDurationFromIntMillis(GRPC_ARG_KEEPALIVE_TIME_MS)
                   .value_or(ka_defaults.keepalive_time));
  const Duration ka_timeout =
      std::max(Duration::Zero(),
               args.GetDurationFromIntMillis(GRPC_ARG_KEEPALIVE_TIMEOUT_MS)
                   .value_or(ka_time == Duration::Infinity()
                                 ? Duration::Infinity()
                                 : ka_defaults.keepalive_timeout));
  if (ka_timeout != Duration::Infinity()) {
    const Duration st =
        args.GetDurationFromIntMillis("grpc.http2.settings_timeout")
            .value_or(std::max(ka_timeout * 2, Duration::Minutes(2)));
    cfg.settings_timeout_ms =
        st == Duration::Infinity()
            ? 0
            : static_cast<uint64_t>(std::max<int64_t>(1, st.millis()));
  } else {
    cfg.settings_timeout_ms = 0;
  }
  cfg.graceful_goaway_timeout_ms = 20000;

  if (const auto* hs = args.GetObject<Http2SettingsHandshakeResult>();
      hs != nullptr) {
    cfg.has_handshake = 1;
    cfg.hs_sent_init_win = hs->local_settings_sent().initial_window_size();
    cfg.hs_sent_max_conc = hs->local_settings_sent().max_concurrent_streams();
    cfg.hs_sent_max_frame = hs->local_settings_sent().max_frame_size();
    cfg.hs_peer_init_win = hs->peer_initial_settings().initial_window_size();
    cfg.hs_peer_max_conc = hs->peer_initial_settings().max_concurrent_streams();
    cfg.hs_peer_max_frame = hs->peer_initial_settings().max_frame_size();
    cfg.hs_peer_header_table_size =
        hs->peer_initial_settings().header_table_size();
    cfg.hs_peer_allow_true_binary =
        hs->peer_initial_settings().allow_true_binary_metadata() ? 1 : 0;
    cfg.hs_peer_preferred_crypto_frame_size =
        hs->peer_initial_settings().preferred_receive_crypto_message_size();
    cfg.hs_peer_allow_security_frame =
        hs->peer_initial_settings().allow_security_frame() ? 1 : 0;
  }
  return cfg;
}

absl::Status TryDetectHttp1ServerResponse(const grpc_slice_buffer* sb) {
  if (sb == nullptr || sb->length < 8) return absl::OkStatus();
  char head[64];
  size_t copied = 0;
  for (size_t i = 0; i < sb->count && copied < sizeof(head); ++i) {
    const grpc_slice& s = sb->slices[i];
    const size_t n = std::min(sizeof(head) - copied, GRPC_SLICE_LENGTH(s));
    if (n > 0) {
      std::memcpy(head + copied, GRPC_SLICE_START_PTR(s), n);
      copied += n;
    }
  }
  const absl::string_view sv(head, copied);
  if (!absl::StartsWith(sv, "HTTP/1.") || (sv[7] != '0' && sv[7] != '1')) {
    return absl::OkStatus();
  }
  if (sv.size() < 12) {
    return absl::UnknownError("Trying to connect an http1.x server");
  }
  if (sv[8] != ' ' || !absl::ascii_isdigit(static_cast<unsigned char>(sv[9])) ||
      !absl::ascii_isdigit(static_cast<unsigned char>(sv[10])) ||
      !absl::ascii_isdigit(static_cast<unsigned char>(sv[11]))) {
    return absl::UnknownError("Trying to connect an http1.x server");
  }
  const int http_status =
      (sv[9] - '0') * 100 + (sv[10] - '0') * 10 + (sv[11] - '0');
  absl::StatusCode code = absl::StatusCode::kUnknown;
  switch (http_status) {
    case 400:
      code = absl::StatusCode::kInternal;
      break;
    case 401:
      code = absl::StatusCode::kUnauthenticated;
      break;
    case 403:
      code = absl::StatusCode::kPermissionDenied;
      break;
    case 404:
      code = absl::StatusCode::kUnimplemented;
      break;
    case 429:
    case 502:
    case 503:
    case 504:
      code = absl::StatusCode::kUnavailable;
      break;
    default:
      break;
  }
  return absl::Status(
      code, absl::StrCat("Trying to connect an http1.x server (HTTP status ",
                         http_status, ")"));
}

}  // namespace h2rust
}  // namespace grpc_core
