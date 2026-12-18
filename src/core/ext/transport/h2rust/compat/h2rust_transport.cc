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

#include "src/core/ext/transport/h2rust/compat/h2rust_core.h"
#include "src/core/lib/event_engine/extensions/channelz.h"
#include "src/core/lib/event_engine/extensions/receive_coalescing_extension.h"
#include "src/core/lib/event_engine/extensions/tcp_trace.h"
#include "src/core/lib/event_engine/query_extensions.h"
#include "src/core/lib/event_engine/tcp_socket_utils.h"
#include "src/core/telemetry/default_tcp_tracer.h"
#include "src/core/transport/auth_context.h"
#include "src/core/transport/message_size_service_config.h"
#include "src/core/util/env.h"
#include "absl/strings/ascii.h"

namespace grpc_core {
namespace h2rust {

namespace {

enum class H2RustMode : uint8_t {
  kOff = 0,
  kClient = 1,
  kServer = 2,
  kBoth = 3,
};

H2RustMode GetH2RustMode() {
  static const H2RustMode mode = []() {
    auto v = GetEnv("GRPC_H2RUST_MODE");
    if (!v.has_value() || v->empty()) return H2RustMode::kBoth;
    std::string lower = absl::AsciiStrToLower(*v);
    if (lower == "client") return H2RustMode::kClient;
    if (lower == "server") return H2RustMode::kServer;
    if (lower == "both") return H2RustMode::kBoth;
    if (lower == "off" || lower == "0" || lower == "false" || lower == "none") {
      return H2RustMode::kOff;
    }
    return H2RustMode::kOff;
  }();
  return mode;
}

}  // namespace

bool ShouldEnableClient() {
  const H2RustMode mode = GetH2RustMode();
  return mode == H2RustMode::kClient || mode == H2RustMode::kBoth;
}

bool ShouldEnableServer() {
  const H2RustMode mode = GetH2RustMode();
  return mode == H2RustMode::kServer || mode == H2RustMode::kBoth;
}

H2RustCore::H2RustCore(
    bool is_client, std::unique_ptr<EventEngine::Endpoint> endpoint,
    SliceBuffer already_received, const ChannelArgs& channel_args,
    std::shared_ptr<EventEngine> event_engine,
    absl::AnyInvocable<void(absl::StatusOr<uint32_t>)> on_receive_settings,
    absl::AnyInvocable<void()> on_close_callback,
    MemoryAllocator server_allocator)
    : is_client_(is_client),
      message_size_parser_index_(MessageSizeParser::ParserIndex()),
      ee_endpoint_(std::move(endpoint)),
      event_engine_(std::move(event_engine)),
      initial_read_buf_(std::move(already_received)),
      on_receive_settings_(std::move(on_receive_settings)),
      on_close_callback_(std::move(on_close_callback)),
      state_tracker_(is_client ? "h2rust_client" : "h2rust_server",
                     GRPC_CHANNEL_READY),
      ping_rate_policy_(channel_args, is_client),
      ping_abuse_policy_(channel_args) {
  ResourceQuotaRefPtr rq = channel_args.GetObjectRef<ResourceQuota>() != nullptr
                               ? channel_args.GetObjectRef<ResourceQuota>()
                               : ResourceQuota::Default();
  memory_owner_ = rq->memory_quota()->CreateMemoryOwner();
  self_reservation_.emplace(memory_owner_.MakeReservation(sizeof(H2RustCore)));
  rq_telemetry_storage_ =
      memory_owner_.telemetry_storage()
          ->RefAsSubclass<InstrumentStorage<ResourceQuotaDomain>>();
  if (!is_client_) {
    stream_quota_ = rq->stream_quota();
  }
  const Http2KeepaliveDefaults ka_defaults =
      GetHttp2KeepaliveDefaults(is_client);
  keepalive_time_ =
      std::max(Duration::Milliseconds(1),
               channel_args.GetDurationFromIntMillis(GRPC_ARG_KEEPALIVE_TIME_MS)
                   .value_or(ka_defaults.keepalive_time));
  keepalive_timeout_ = std::max(
      Duration::Zero(),
      channel_args.GetDurationFromIntMillis(GRPC_ARG_KEEPALIVE_TIMEOUT_MS)
          .value_or(keepalive_time_ == Duration::Infinity()
                        ? Duration::Infinity()
                        : ka_defaults.keepalive_timeout));
  ping_timeout_ =
      std::max(Duration::Zero(),
               channel_args.GetDurationFromIntMillis(GRPC_ARG_PING_TIMEOUT_MS)
                   .value_or(keepalive_time_ == Duration::Infinity()
                                 ? Duration::Infinity()
                                 : Duration::Minutes(1)));
  keepalive_permit_without_calls_ =
      channel_args.GetBool(GRPC_ARG_KEEPALIVE_PERMIT_WITHOUT_CALLS)
          .value_or(ka_defaults.keepalive_permit_without_calls);
  if (keepalive_time_ != Duration::Infinity()) {
    keepalive_state_ = KeepaliveState::kWaiting;
    keepalive_exact_read_ts_ = keepalive_time_ < Duration::Seconds(10);
  }
  if (ee_endpoint_ != nullptr) {
    if (auto* rc_ext = grpc_event_engine::experimental::QueryExtension<
            grpc_event_engine::experimental::ReceiveCoalescingExtension>(
            ee_endpoint_.get());
        rc_ext != nullptr) {
      rc_ext->EnableRpcReceiveCoalescing();
    }
    if (auto uri = grpc_event_engine::experimental::ResolvedAddressToURI(
            ee_endpoint_->GetPeerAddress());
        uri.ok()) {
      peer_string_ = InternStaticPeerSlice(*uri);
    }
    if (auto uri = grpc_event_engine::experimental::ResolvedAddressToURI(
            ee_endpoint_->GetLocalAddress());
        uri.ok()) {
      local_address_string_ = InternStaticPeerSlice(*uri);
    }
  }
  if (!is_client_) {
    auto srv_factory = MakeRefCounted<H2RustServerArenaFactory>(
        server_allocator.IsValid()
            ? std::move(server_allocator)
            : DefaultMemoryAllocatorForSimpleArenaAllocator(),
        3072);
    server_arena_factory_ = srv_factory.get();
    arena_factory_ = std::move(srv_factory);
  } else {
    arena_factory_ = SimpleArenaAllocator(1024);
  }

  const double init_pressure =
      memory_owner_.is_valid()
          ? memory_owner_.GetPressureInfo().pressure_control_value
          : 0.0;
  bdp_probe_enabled_ =
      channel_args.GetBool(GRPC_ARG_HTTP2_BDP_PROBE).value_or(true);
  allow_tarpit_ =
      channel_args.GetBool(GRPC_ARG_HTTP_ALLOW_TARPIT).value_or(true);
  min_tarpit_duration_ms_ = static_cast<int>(
      channel_args
          .GetDurationFromIntMillis(GRPC_ARG_HTTP_TARPIT_MIN_DURATION_MS)
          .value_or(Duration::Milliseconds(100))
          .millis());
  max_tarpit_duration_ms_ = static_cast<int>(
      channel_args
          .GetDurationFromIntMillis(GRPC_ARG_HTTP_TARPIT_MAX_DURATION_MS)
          .value_or(Duration::Seconds(1))
          .millis());
  if (min_tarpit_duration_ms_ < 0) min_tarpit_duration_ms_ = 0;
  if (max_tarpit_duration_ms_ < min_tarpit_duration_ms_) {
    max_tarpit_duration_ms_ = min_tarpit_duration_ms_;
  }
  has_explicit_stream_window_ =
      channel_args.Contains(GRPC_ARG_HTTP2_STREAM_LOOKAHEAD_BYTES);
  has_explicit_max_frame_size_ =
      channel_args.Contains(GRPC_ARG_HTTP2_MAX_FRAME_SIZE);
  bdp_estimator_.emplace(peer_string_.as_string_view());

  H2RustConfig cfg = BuildRustConfig(channel_args, is_client, init_pressure);
  configured_local_mcs_ = cfg.max_concurrent_streams;
  last_local_mcs_ = cfg.max_concurrent_streams;
  max_header_list_size_ = cfg.max_header_list_size;
  local_max_frame_size_ = cfg.max_frame_size;
  write_buffer_size_ = static_cast<size_t>(std::max(
      0,
      channel_args.GetInt(GRPC_ARG_HTTP2_WRITE_BUFFER_SIZE).value_or(65536)));
  max_write_coalesce_us_ = std::clamp<int64_t>(
      channel_args.GetInt("grpc.h2rust.max_write_coalesce_us")
          .value_or(kWriteCoalesceHighConcUs),
      0, kWriteCoalesceHighConcUs);
  // Subchannel::StartConnectingLocked() unconditionally sets
  // GRPC_ARG_MAX_CONCURRENT_STREAMS_REJECT_ON_CLIENT=true for Call v1
  // (where Subchannel::CreateCall queues calls in Subchannel first).
  // Call v3 Subchannel::call_destination() does not implement connection
  // scaling or queueing yet (see subchannel.cc TODO(roth)), so reading
  // GRPC_ARG_MAX_CONCURRENT_STREAMS_REJECT_ON_CLIENT directly would force
  // every default Call v3 client to reject RPCs past MAX_CONCURRENT_STREAMS
  // instead of queueing them. Gate client-side MCS rejection on an explicit
  // h2rust arg until Subchannel implements Call v3 stream limiting.
  max_concurrent_streams_reject_on_client_ =
      channel_args
          .GetBool("grpc.h2rust.max_concurrent_streams_reject_on_client")
          .value_or(false);
  stats_plugin_group_ =
      channel_args.GetObjectRef<GlobalStatsPluginRegistry::StatsPluginGroup>();
  has_server_call_tracers_ro_ =
      (stats_plugin_group_ != nullptr && IsCallTracerInTransportEnabled());
  max_header_list_size_soft_ = GetSoftLimitFromChannelArgs(channel_args);
  if (const int max_hpack_enc =
          channel_args.GetInt(GRPC_ARG_HTTP2_HPACK_TABLE_SIZE_ENCODER)
              .value_or(-1);
      max_hpack_enc >= 0) {
    hpack_encoder_.SetMaxUsableSize(static_cast<uint32_t>(max_hpack_enc));
  }
  local_init_stream_window_.store(cfg.init_stream_window,
                                  std::memory_order_relaxed);
  local_init_conn_window_ = cfg.init_conn_window;
  max_recv_msg_len_ =
      GetMaxRecvSizeFromChannelArgs(channel_args).value_or(UINT32_MAX);
  handle_ = h2rust_new(&cfg);
  GRPC_CHECK_NE(handle_, nullptr);
  acked_header_table_size_ = H2RustAckedHeaderTableSize(handle_);
  if (acked_header_table_size_ != 4096) {
    hpack_parser_.hpack_table()->SetMaxBytes(acked_header_table_size_);
  }
  last_write_target_size_.store(write_size_policy_.WriteTargetSize(),
                                std::memory_order_relaxed);
  H2RustSetWriteTargetSize(
      handle_, last_write_target_size_.load(std::memory_order_relaxed));
  allow_security_frame_ = (cfg.allow_security_frame != 0);
  if (allow_security_frame_ && ee_endpoint_ != nullptr) {
    transport_framing_ext_ = grpc_event_engine::experimental::QueryExtension<
        TransportFramingEndpointExtension>(ee_endpoint_.get());
  }
  http2_stats_ =
      CreateHttp2StatsCollector(channel_args.GetObject<grpc_auth_context>());
  hpack_parser_.hpack_table()->SetHttp2StatsCollector(http2_stats_);
  if (ee_endpoint_ != nullptr && channel_args.GetBool(GRPC_ARG_ENABLE_CHANNELZ)
                                     .value_or(GRPC_ENABLE_CHANNELZ_DEFAULT)) {
    const std::string local_addr =
        local_address_string_.empty()
            ? "unknown"
            : std::string(local_address_string_.as_string_view());
    const std::string peer_addr =
        peer_string_.empty() ? "unknown"
                             : std::string(peer_string_.as_string_view());
    channelz_socket_ = MakeRefCounted<channelz::SocketNode>(
        local_addr, peer_addr, absl::StrCat("http2 ", peer_addr),
        channel_args.GetObjectRef<channelz::SocketNode::Security>());
    if (auto* epte = grpc_event_engine::experimental::QueryExtension<
            grpc_event_engine::experimental::ChannelzExtension>(
            ee_endpoint_.get());
        epte != nullptr) {
      epte->SetSocketNode(channelz_socket_);
    }
    channelz_data_source_ = std::make_unique<ChannelzDataSource>(this);
  }
  if (ee_endpoint_ != nullptr &&
      channel_args.GetBool(GRPC_ARG_TCP_TRACING_ENABLED).value_or(false)) {
    auto* epte = grpc_event_engine::experimental::QueryExtension<
        grpc_event_engine::experimental::TcpTraceExtension>(ee_endpoint_.get());
    if (epte != nullptr && stats_plugin_group_ != nullptr) {
      epte->EnableTcpTelemetry(stats_plugin_group_->GetCollectionScope(),
                               /*is_control_endpoint=*/false,
                               /*trace_full_buffer=*/false);
      epte->SetTcpTracer(
          std::make_shared<DefaultTcpTracer>(stats_plugin_group_));
    }
  }
  GRPC_TRACE_LOG(http, INFO)
      << "H2RustCore[" << this
      << "] created role=" << (is_client_ ? "client" : "server")
      << " peer=" << peer_string_.as_string_view();
  const auto* sec = channel_args.GetObject<channelz::SocketNode::Security>();
  is_tls_transport_ =
      (sec != nullptr &&
       sec->type == channelz::SocketNode::Security::ModelType::kTls);
  handle_ro_ = handle_;
  client_slots_ro_.store(client_calls_.slots_ptr(), std::memory_order_relaxed);
  server_slots_ro_.store(server_calls_.slots_ptr(), std::memory_order_relaxed);
  fast_pump_ready_ro_ = is_client_ ? client_calls_.fast_pump_ready_count_ptr()
                                   : server_calls_.fast_pump_ready_count_ptr();
  channelz_socket_ro_ = channelz_socket_.get();
  write_dispatch_closure_.core = this;
}

H2RustCore::~H2RustCore() {
  channelz_data_source_.reset();
  if (small_write_buf_ != nullptr) {
    if (!write_used_small_buf_) {
      small_write_buf_->Unref(DEBUG_LOCATION);
    }
    small_write_buf_ = nullptr;
    write_used_small_buf_ = false;
  }
  if (handle_ != nullptr) {
    h2rust_free(handle_);
    handle_ = nullptr;
  }
  self_reservation_.reset();
  if (memory_owner_.is_valid()) {
    memory_owner_.Reset();
  }
}

void H2RustCore::SpawnTransportLoops() {
  PostLockWork post;
  bool start_read = false;
  size_t read_hint = kMinReadHintBytes;
  bool has_buffered = false;
  {
    MutexLock lock(mu_);
    start_read = SpawnIoLoopsLocked(post, read_hint, has_buffered);
  }
  ExecutePostLockWork(post);
  if (start_read) {
    StartInitialReadLoop(read_hint, has_buffered);
  }
}

// ---------------------------------------------------------------------------
// H2RustClientTransport
// ---------------------------------------------------------------------------

H2RustClientTransport::H2RustClientTransport(
    std::unique_ptr<EventEngine::Endpoint> endpoint,
    SliceBuffer already_received, const ChannelArgs& channel_args,
    std::shared_ptr<EventEngine> event_engine,
    absl::AnyInvocable<void(absl::StatusOr<uint32_t>)> on_receive_settings)
    : core_(MakeRefCounted<H2RustCore>(
          /*is_client=*/true, std::move(endpoint), std::move(already_received),
          channel_args, std::move(event_engine), std::move(on_receive_settings),
          nullptr)) {}

H2RustClientTransport::~H2RustClientTransport() = default;

void H2RustClientTransport::SpawnTransportLoops() {
  core_->SpawnTransportLoops();
}

void H2RustClientTransport::StartCall(CallHandler call_handler) {
  core_->StartClientCall(std::move(call_handler));
}

void H2RustClientTransport::PerformOp(grpc_transport_op* op) {
  core_->PerformOp(op);
}

void H2RustClientTransport::StartWatch(RefCountedPtr<StateWatcher> watcher) {
  core_->StartWatch(std::move(watcher));
}

void H2RustClientTransport::StopWatch(RefCountedPtr<StateWatcher> watcher) {
  core_->StopWatch(std::move(watcher));
}

RefCountedPtr<channelz::SocketNode> H2RustClientTransport::GetSocketNode()
    const {
  return core_->GetSocketNode();
}

void H2RustClientTransport::Orphan() {
  core_->Orphan();
  Unref();
}

// ---------------------------------------------------------------------------
// H2RustServerTransport
// ---------------------------------------------------------------------------

H2RustServerTransport::H2RustServerTransport(
    std::unique_ptr<EventEngine::Endpoint> endpoint,
    SliceBuffer already_received, const ChannelArgs& channel_args,
    std::shared_ptr<EventEngine> event_engine,
    absl::AnyInvocable<void(absl::StatusOr<uint32_t>)> on_receive_settings,
    absl::AnyInvocable<void()> on_close_callback,
    MemoryAllocator server_allocator)
    : core_(MakeRefCounted<H2RustCore>(
          /*is_client=*/false, std::move(endpoint), std::move(already_received),
          channel_args, std::move(event_engine), std::move(on_receive_settings),
          std::move(on_close_callback), std::move(server_allocator))) {}

H2RustServerTransport::~H2RustServerTransport() = default;

void H2RustServerTransport::SetCallDestination(
    RefCountedPtr<UnstartedCallDestination> unstarted_call_handler) {
  core_->SetCallDestination(std::move(unstarted_call_handler));
}

void H2RustServerTransport::PerformOp(grpc_transport_op* op) {
  core_->PerformOp(op);
}

void H2RustServerTransport::StartWatch(RefCountedPtr<StateWatcher> watcher) {
  core_->StartWatch(std::move(watcher));
}

void H2RustServerTransport::StopWatch(RefCountedPtr<StateWatcher> watcher) {
  core_->StopWatch(std::move(watcher));
}

RefCountedPtr<channelz::SocketNode> H2RustServerTransport::GetSocketNode()
    const {
  return core_->GetSocketNode();
}

void H2RustServerTransport::Orphan() {
  core_->Orphan();
  Unref();
}

}  // namespace h2rust
}  // namespace grpc_core
