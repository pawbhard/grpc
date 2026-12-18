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

#ifndef GRPC_SRC_CORE_EXT_TRANSPORT_H2RUST_COMPAT_H2RUST_PLATFORM_H
#define GRPC_SRC_CORE_EXT_TRANSPORT_H2RUST_COMPAT_H2RUST_PLATFORM_H

#include <grpc/slice.h>
#include <grpc/slice_buffer.h>
#include <grpc/support/port_platform.h>

#include <cstddef>
#include <cstdint>

#include "src/core/call/metadata.h"
#include "src/core/call/metadata_batch.h"
#include "src/core/ext/transport/chttp2/transport/http2_status.h"
#include "src/core/ext/transport/h2rust/compat/h2rust_ffi.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/slice/slice.h"
#include "src/core/lib/slice/slice_buffer.h"
#include "absl/status/status.h"
#include "absl/strings/string_view.h"

#if defined(__GNUC__) || defined(__clang__)
#define H2RUST_PREFETCH_READ(p) __builtin_prefetch((p), 0, 3)
#define H2RUST_PREFETCH_WRITE(p) __builtin_prefetch((p), 1, 3)
#define H2RUST_NOINLINE [[gnu::noinline]]
#define H2RUST_COLD_NOINLINE [[gnu::noinline, gnu::cold]]
#define H2RUST_CTZ64(x) static_cast<uint8_t>(__builtin_ctzll(x))
#elif defined(_MSC_VER)
#include <intrin.h>
#if defined(_M_IX86) || defined(_M_X64)
#include <xmmintrin.h>
#define H2RUST_PREFETCH_READ(p) \
  _mm_prefetch(reinterpret_cast<const char*>(p), _MM_HINT_T0)
#define H2RUST_PREFETCH_WRITE(p) \
  _mm_prefetch(reinterpret_cast<const char*>(p), _MM_HINT_T0)
#elif defined(_M_ARM64)
#define H2RUST_PREFETCH_READ(p) __prefetch(p)
#define H2RUST_PREFETCH_WRITE(p) __prefetch(p)
#else
#define H2RUST_PREFETCH_READ(p) ((void)(p))
#define H2RUST_PREFETCH_WRITE(p) ((void)(p))
#endif
#define H2RUST_NOINLINE __declspec(noinline)
#define H2RUST_COLD_NOINLINE __declspec(noinline)
namespace grpc_core {
namespace h2rust {
inline uint8_t H2RustCtz64Msvc(uint64_t x) {
  unsigned long idx = 0;
#if defined(_M_X64) || defined(_M_ARM64)
  _BitScanForward64(&idx, x);
  return static_cast<uint8_t>(idx);
#else
  const uint32_t lo = static_cast<uint32_t>(x);
  if (lo != 0) {
    _BitScanForward(&idx, lo);
    return static_cast<uint8_t>(idx);
  }
  _BitScanForward(&idx, static_cast<uint32_t>(x >> 32));
  return static_cast<uint8_t>(idx + 32);
#endif
}
}  // namespace h2rust
}  // namespace grpc_core
#define H2RUST_CTZ64(x) ::grpc_core::h2rust::H2RustCtz64Msvc(x)
#else
#define H2RUST_PREFETCH_READ(p) ((void)(p))
#define H2RUST_PREFETCH_WRITE(p) ((void)(p))
#define H2RUST_NOINLINE
#define H2RUST_COLD_NOINLINE
namespace grpc_core {
namespace h2rust {
inline uint8_t H2RustCtz64Fallback(uint64_t x) {
  uint8_t n = 0;
  while ((x & 1u) == 0 && n < 64) {
    x >>= 1;
    ++n;
  }
  return n;
}
}  // namespace h2rust
}  // namespace grpc_core
#define H2RUST_CTZ64(x) ::grpc_core::h2rust::H2RustCtz64Fallback(x)
#endif

namespace grpc_core {
namespace h2rust {

constexpr uint32_t H2ErrCode(http2::Http2ErrorCode c) {
  return static_cast<uint32_t>(c);
}

constexpr size_t kGrpcLpmHeaderSize = 5;
constexpr size_t kMinReadHintBytes = 16 * 1024;
constexpr size_t kMaxReadHintBytes = 256 * 1024;
constexpr size_t kSendHighWaterBytes = 1024 * 1024;
constexpr size_t kConnWriteHighWaterBytes = 16 * 1024 * 1024;
constexpr size_t kSendGateAllocThresholdBytes = 64 * 1024;
constexpr size_t kZeroCopySendThresholdBytes = 32 * 1024;
constexpr size_t kTlsRecordPlaintextBytes = 16384 - 100;
constexpr size_t kWriteCoalesceTargetBytes = 14 * 1024;
constexpr int64_t kWriteCoalesceLowConcUs = 500;
constexpr int64_t kWriteCoalesceMidConcUs = 8000;
constexpr int64_t kWriteCoalesceStreamMidConcUs = 8000;
constexpr int64_t kWriteCoalesceHighConcUs = 10000;
constexpr uint32_t kWriteCoalescePeakDecayFlushes = 16;
constexpr int kMaxSyncReads = 2;
constexpr int kMaxSyncWrites = 4;
constexpr uint32_t kDefaultWindowSize = 4 * 1024 * 1024;
constexpr uint32_t kDefaultMaxFrameSize = 1024 * 1024;

// Progressive TLS-record-aligned zero-copy write chunk schedule (1->2->3->4
// records = 16,284 -> 32,568 -> 48,852 -> 65,136 B steady state).
inline size_t NextZcWriteChunkBytes(uint8_t& step) {
  static constexpr uint8_t kMults[] = {1, 2, 3, 4};
  constexpr uint8_t kLast = static_cast<uint8_t>(sizeof(kMults) - 1);
  const size_t bytes = size_t{kMults[step]} * kTlsRecordPlaintextBytes;
  if (step < kLast) ++step;
  return bytes;
}

inline uint32_t RoundUpPow2U32(uint32_t v) {
  if (v <= 1) return 1;
  --v;
  v |= v >> 1;
  v |= v >> 2;
  v |= v >> 4;
  v |= v >> 8;
  v |= v >> 16;
  return v + 1;
}

struct CountDefaultInitMdEncoder {
  size_t count = 0;
  bool ok = true;
  void Encode(const Slice&, const Slice&) {}
  void Encode(HttpStatusMetadata, uint32_t st) {
    if (st != 200) ok = false;
    ++count;
  }
  template <typename Which>
  void Encode(Which, const typename Which::ValueType&) {
    ++count;
  }
};

struct TrailersOnlyMetadataEncoder {
  grpc_metadata_batch* trailing_md;
  template <typename Which, typename Value>
  void Encode(Which which, Value value) {
    if constexpr (Which::kTransferOnTrailersOnly) {
      trailing_md->Set(which, value);
    }
  }
  template <typename Which>
  void Encode(Which which, const Slice& value) {
    if constexpr (Which::kTransferOnTrailersOnly) {
      trailing_md->Set(which, value.Ref());
    }
  }
  void Encode(const Slice&, const Slice&) {}
};

absl::Status StatusFromHttp2Error(uint32_t code, absl::string_view msg);
ServerMetadataHandle MakeErrorTrailers(absl::Status status, bool cancelled);
const grpc_slice* InternStaticSliceRaw(const Slice& s);
Slice InternStaticPeerSlice(absl::string_view sv);
uint32_t ComputeBdpTargetWindow(int64_t bdp_estimate, double memory_pressure);
H2RustConfig BuildRustConfig(const ChannelArgs& args, bool is_client,
                             double initial_memory_pressure);
absl::Status TryDetectHttp1ServerResponse(const grpc_slice_buffer* sb);

// Thin typed C++ wrappers over the consolidated cold/slow C FFI surface
// (keeps the extern "C" ABI compact while preserving readable call sites).
inline void H2RustOnPeerClose(H2RustHandle* h) {
  h2rust_control_op(h, H2RUST_CTRL_ON_PEER_CLOSE, 0);
}
inline void H2RustOnTimer(H2RustHandle* h, uint32_t timer_id) {
  h2rust_control_op(h, H2RUST_CTRL_ON_TIMER, timer_id);
}
inline void H2RustSetServerReady(H2RustHandle* h) {
  h2rust_control_op(h, H2RUST_CTRL_SET_SERVER_READY, 0);
}
inline void H2RustShrinkIdleBuffers(H2RustHandle* h) {
  h2rust_control_op(h, H2RUST_CTRL_SHRINK_IDLE_BUFFERS, 0);
}
inline void H2RustDisconnect(H2RustHandle* h, uint32_t error_code,
                             const uint8_t* debug = nullptr,
                             size_t debug_len = 0) {
  h2rust_close_or_goaway(h, H2RUST_CLOSE_DISCONNECT, error_code, debug,
                         debug_len);
}
inline void H2RustStartGoaway(H2RustHandle* h, bool immediate,
                              uint32_t error_code, const uint8_t* debug,
                              size_t debug_len) {
  h2rust_close_or_goaway(
      h,
      immediate ? H2RUST_CLOSE_GOAWAY_IMMEDIATE : H2RUST_CLOSE_GOAWAY_GRACEFUL,
      error_code, debug, debug_len);
}
inline uint32_t H2RustAckedHeaderTableSize(H2RustHandle* h) {
  return h2rust_query_u32(h, H2RUST_QUERY_ACKED_HEADER_TABLE_SIZE);
}
inline uint32_t H2RustTakeHighPressureRejects(H2RustHandle* h) {
  return h2rust_query_u32(h, H2RUST_QUERY_TAKE_HIGH_PRESSURE_REJECTS);
}
inline bool H2RustClientCanSendInitNow(H2RustHandle* h) {
  return h2rust_query_u32(h, H2RUST_QUERY_CLIENT_CAN_SEND_INIT_NOW) != 0;
}
inline bool H2RustClientAtMcs(H2RustHandle* h) {
  return h2rust_query_u32(h, H2RUST_QUERY_CLIENT_AT_MCS) != 0;
}
inline void H2RustSetLocalMcs(H2RustHandle* h, uint32_t mcs) {
  H2RustTuningUpdate u{};
  u.mask = H2RUST_TUNE_LOCAL_MCS;
  u.local_mcs = mcs;
  h2rust_apply_tuning(h, &u);
}
inline void H2RustSetHighMemoryPressure(H2RustHandle* h, bool high) {
  H2RustTuningUpdate u{};
  u.mask = H2RUST_TUNE_HIGH_MEMORY_PRESSURE;
  u.high_memory_pressure = high ? 1 : 0;
  h2rust_apply_tuning(h, &u);
}
inline void H2RustUpdateFlowControlTargets(H2RustHandle* h,
                                           uint32_t init_stream_win,
                                           uint32_t max_frame_size,
                                           uint32_t target_conn_win) {
  H2RustTuningUpdate u{};
  u.mask = H2RUST_TUNE_FLOW_CONTROL_TARGETS;
  u.init_stream_win = init_stream_win;
  u.max_frame_size = max_frame_size;
  u.target_conn_win = target_conn_win;
  h2rust_apply_tuning(h, &u);
}
inline void H2RustAdjustExtraStreams(H2RustHandle* h, int32_t delta) {
  H2RustTuningUpdate u{};
  u.mask = H2RUST_TUNE_SERVER_EXTRA_STREAMS_DELTA;
  u.extra_streams_delta = delta;
  h2rust_apply_tuning(h, &u);
}
inline void H2RustSetWriteTargetSize(H2RustHandle* h, size_t target_bytes) {
  H2RustTuningUpdate u{};
  u.mask = H2RUST_TUNE_WRITE_TARGET_SIZE;
  u.write_target_size = target_bytes;
  h2rust_apply_tuning(h, &u);
}
inline uint32_t H2RustClientStartWithHeaders(H2RustHandle* h,
                                             const H2RustSlice* slices,
                                             size_t count, bool flush) {
  H2RustClientSlowSendReq r{};
  r.op = H2RUST_CLI_SLOW_START_WITH_HEADERS;
  r.flush = flush ? 1 : 0;
  r.init_slices = slices;
  r.init_count = count;
  return h2rust_client_send_slow(h, &r);
}
inline uint32_t H2RustClientStartUnaryCall(H2RustHandle* h,
                                           const H2RustSlice* init_slices,
                                           size_t init_count,
                                           const H2RustSlice* data_slices,
                                           size_t data_count) {
  H2RustClientSlowSendReq r{};
  r.op = H2RUST_CLI_SLOW_START_UNARY;
  r.init_slices = init_slices;
  r.init_count = init_count;
  r.data_slices = data_slices;
  r.data_count = data_count;
  return h2rust_client_send_slow(h, &r);
}
inline bool H2RustClientProvideInitHeaders(H2RustHandle* h, uint32_t call_id,
                                           const H2RustSlice* slices,
                                           size_t count) {
  H2RustClientSlowSendReq r{};
  r.op = H2RUST_CLI_SLOW_PROVIDE_INIT_HEADERS;
  r.call_id = call_id;
  r.init_slices = slices;
  r.init_count = count;
  return h2rust_client_send_slow(h, &r) != 0;
}
inline void H2RustClientSendSlices(H2RustHandle* h, uint32_t call_id,
                                   const H2RustSlice* slices, size_t count,
                                   bool end_stream, bool flush) {
  H2RustClientSlowSendReq r{};
  r.op = H2RUST_CLI_SLOW_SEND_DATA;
  r.flush = flush ? 1 : 0;
  r.end_stream = end_stream ? 1 : 0;
  r.call_id = call_id;
  r.data_slices = slices;
  r.data_count = count;
  h2rust_client_send_slow(h, &r);
}
inline void H2RustClientFinishSends(H2RustHandle* h, uint32_t call_id,
                                    bool flush) {
  H2RustClientSlowSendReq r{};
  r.op = H2RUST_CLI_SLOW_FINISH_SENDS;
  r.flush = flush ? 1 : 0;
  r.call_id = call_id;
  h2rust_client_send_slow(h, &r);
}
inline bool H2RustServerSendInitHeaders(H2RustHandle* h, uint32_t sid,
                                        const H2RustSlice* slices, size_t count,
                                        bool flush) {
  H2RustServerSlowSendReq r{};
  r.op = H2RUST_SRV_SLOW_SEND_INIT_HEADERS;
  r.flush = flush ? 1 : 0;
  r.sid = sid;
  r.init_slices = slices;
  r.init_count = count;
  return h2rust_server_send_slow(h, &r) != 0;
}
inline void H2RustServerSendSlices(H2RustHandle* h, uint32_t sid,
                                   const H2RustSlice* slices, size_t count,
                                   bool flush) {
  H2RustServerSlowSendReq r{};
  r.op = H2RUST_SRV_SLOW_SEND_DATA;
  r.flush = flush ? 1 : 0;
  r.sid = sid;
  r.data_slices = slices;
  r.data_count = count;
  h2rust_server_send_slow(h, &r);
}
inline bool H2RustServerSendTrailers(H2RustHandle* h, uint32_t sid,
                                     const H2RustSlice* slices, size_t count,
                                     bool ok_status, bool trailers_only,
                                     bool flush) {
  H2RustServerSlowSendReq r{};
  r.op = H2RUST_SRV_SLOW_SEND_TRAILERS;
  r.flush = flush ? 1 : 0;
  r.ok_status = ok_status ? 1 : 0;
  r.trailers_only = trailers_only ? 1 : 0;
  r.sid = sid;
  r.trail_slices = slices;
  r.trail_count = count;
  return h2rust_server_send_slow(h, &r) != 0;
}
inline bool H2RustServerSendUnaryResponse(
    H2RustHandle* h, uint32_t sid, const H2RustSlice* init_slices,
    size_t init_count, const H2RustSlice* data_slices, size_t data_count,
    const H2RustSlice* trail_slices, size_t trail_count, bool ok_status) {
  H2RustServerSlowSendReq r{};
  r.op = H2RUST_SRV_SLOW_SEND_UNARY;
  r.ok_status = ok_status ? 1 : 0;
  r.sid = sid;
  r.init_slices = init_slices;
  r.init_count = init_count;
  r.data_slices = data_slices;
  r.data_count = data_count;
  r.trail_slices = trail_slices;
  r.trail_count = trail_count;
  return h2rust_server_send_slow(h, &r) != 0;
}
inline void H2RustServerQueueTrailers(H2RustHandle* h, uint32_t sid,
                                      bool trailers_only) {
  H2RustServerSlowSendReq r{};
  r.op = H2RUST_SRV_SLOW_QUEUE_TRAILERS;
  r.trailers_only = trailers_only ? 1 : 0;
  r.sid = sid;
  h2rust_server_send_slow(h, &r);
}
inline bool H2RustClientCanProvideInitNow(H2RustHandle* h, uint32_t call_id) {
  return (h2rust_stream_flags(h, call_id) &
          H2RUST_SF_CLIENT_CAN_PROVIDE_INIT) != 0;
}
inline bool H2RustServerCanSendInitNow(H2RustHandle* h, uint32_t sid) {
  return (h2rust_stream_flags(h, sid) & H2RUST_SF_SERVER_CAN_SEND_INIT) != 0;
}
inline bool H2RustServerCanSendTrailersNow(H2RustHandle* h, uint32_t sid) {
  return (h2rust_stream_flags(h, sid) & H2RUST_SF_SERVER_CAN_SEND_TRAILERS) !=
         0;
}
inline bool H2RustServerCanCancelWithTrailers(H2RustHandle* h, uint32_t sid) {
  return (h2rust_stream_flags(h, sid) &
          H2RUST_SF_SERVER_CAN_CANCEL_WITH_TRAILERS) != 0;
}

}  // namespace h2rust
}  // namespace grpc_core

#endif  // GRPC_SRC_CORE_EXT_TRANSPORT_H2RUST_COMPAT_H2RUST_PLATFORM_H
