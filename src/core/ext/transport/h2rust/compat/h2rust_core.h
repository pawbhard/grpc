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

#ifndef GRPC_SRC_CORE_EXT_TRANSPORT_H2RUST_COMPAT_H2RUST_CORE_H
#define GRPC_SRC_CORE_EXT_TRANSPORT_H2RUST_COMPAT_H2RUST_CORE_H

#include <grpc/credentials.h>
#include <grpc/impl/channel_arg_names.h>
#include <grpc/slice.h>
#include <grpc/status.h>
#include <grpc/support/port_platform.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "src/core/call/call_spine.h"
#include "src/core/call/message.h"
#include "src/core/call/metadata.h"
#include "src/core/call/metadata_batch.h"
#include "src/core/call/metadata_info.h"
#include "src/core/channelz/property_list.h"
#include "src/core/ext/transport/chttp2/transport/hpack_encoder.h"
#include "src/core/ext/transport/chttp2/transport/hpack_parser.h"
#include "src/core/ext/transport/chttp2/transport/http2_settings.h"
#include "src/core/ext/transport/chttp2/transport/http2_settings_manager.h"
#include "src/core/ext/transport/chttp2/transport/http2_stats_collector.h"
#include "src/core/ext/transport/chttp2/transport/http2_status.h"
#include "src/core/ext/transport/chttp2/transport/http2_ztrace_collector.h"
#include "src/core/ext/transport/chttp2/transport/internal_channel_arg_names.h"
#include "src/core/ext/transport/chttp2/transport/ping_abuse_policy.h"
#include "src/core/ext/transport/chttp2/transport/ping_rate_policy.h"
#include "src/core/ext/transport/chttp2/transport/transport_common.h"
#include "src/core/ext/transport/chttp2/transport/write_size_policy.h"
#include "src/core/ext/transport/h2rust/compat/h2rust_allocator.h"
#include "src/core/ext/transport/h2rust/compat/h2rust_call_state.h"
#include "src/core/ext/transport/h2rust/compat/h2rust_ffi.h"
#include "src/core/ext/transport/h2rust/compat/h2rust_platform.h"
#include "src/core/ext/transport/h2rust/compat/h2rust_scheduling.h"
#include "src/core/ext/transport/h2rust/compat/h2rust_transport.h"
#include "src/core/lib/debug/trace.h"
#include "src/core/lib/experiments/experiments.h"
#include "src/core/lib/iomgr/closure.h"
#include "src/core/lib/iomgr/error.h"
#include "src/core/lib/iomgr/exec_ctx.h"
#include "src/core/lib/promise/activity.h"
#include "src/core/lib/promise/context.h"
#include "src/core/lib/promise/party.h"
#include "src/core/lib/promise/poll.h"
#include "src/core/lib/resource_quota/arena.h"
#include "src/core/lib/resource_quota/resource_quota.h"
#include "src/core/lib/slice/slice.h"
#include "src/core/lib/slice/slice_buffer.h"
#include "src/core/lib/transport/bdp_estimator.h"
#include "src/core/lib/transport/connectivity_state.h"
#include "src/core/lib/transport/transport_framing_endpoint_extension.h"
#include "src/core/service_config/service_config_call_data.h"
#include "src/core/telemetry/call_tracer.h"
#include "src/core/telemetry/metrics.h"
#include "src/core/telemetry/tcp_tracer.h"
#include "src/core/util/debug_location.h"
#include "src/core/util/grpc_check.h"
#include "src/core/util/ref_counted.h"
#include "src/core/util/status_helper.h"
#include "src/core/util/sync.h"
#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_map.h"
#include "absl/functional/any_invocable.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"

namespace grpc_core {
namespace h2rust {

using ::grpc_event_engine::experimental::EventEngine;
using ::grpc_event_engine::experimental::MemoryAllocator;

// Direct mutex-driven HTTP/2 transport core (no transport Party, no MPSCQ,
// no cross-thread outbound destruction, and FIFO inline Call delivery outside
// the lock so WorkStealingThreadPool LIFO offloads are eliminated).
class H2RustCore final : public RefCounted<H2RustCore, NonPolymorphicRefCount> {
 public:
  H2RustCore(
      bool is_client, std::unique_ptr<EventEngine::Endpoint> endpoint,
      SliceBuffer already_received, const ChannelArgs& channel_args,
      std::shared_ptr<EventEngine> event_engine,
      absl::AnyInvocable<void(absl::StatusOr<uint32_t>)> on_receive_settings,
      absl::AnyInvocable<void()> on_close_callback,
      MemoryAllocator server_allocator = {});

  ~H2RustCore();

  void SpawnTransportLoops();

  void StartClientCall(CallHandler call_handler);

  void SetCallDestination(RefCountedPtr<UnstartedCallDestination> destination);

  void PerformOp(grpc_transport_op* op);

  void StartWatch(RefCountedPtr<Transport::StateWatcher> watcher);

  void StopWatch(RefCountedPtr<Transport::StateWatcher> watcher);

  RefCountedPtr<channelz::SocketNode> GetSocketNode() const {
    return channelz_socket_;
  }

  static GPR_ATTRIBUTE_NOINLINE void WatchClientCancelAfterFinish(
      RefCountedPtr<H2RustCore> s, CallHandler h, uint32_t cid);

  void Orphan();

 private:
  // Compact 1-cache-line unary delivery records (steady-state single-message
  // unary fast paths; bypasses 96 B PendingServerStart / 128 B
  // PendingClientDelivery and eliminates per-RPC null metadata /
  // InlineRawMsgVec construction and destruction).
  struct PendingServerUnary {
    CallInitiator initiator;
    UnstartedCallHandler handler;
    RawMsg msg;
    uint32_t sid;

    PendingServerUnary(uint32_t s, CallInitiator init, UnstartedCallHandler h,
                       RawMsg&& m)
        : initiator(std::move(init)),
          handler(std::move(h)),
          msg(std::move(m)),
          sid(s) {}
  };
  static_assert(sizeof(PendingServerUnary) <= 64,
                "PendingServerUnary must fit in 1 cache line");

  struct PendingClientUnary {
    CallHandler handler;
    FastServerMd fast_init_md;
    RawMsg msg;

    PendingClientUnary(CallHandler h, FastServerMd fi, RawMsg&& m)
        : handler(std::move(h)), fast_init_md(fi), msg(std::move(m)) {}
  };
  static_assert(sizeof(PendingClientUnary) <= 64,
                "PendingClientUnary must fit in 1 cache line");

  struct PendingServerStart {
    uint32_t sid;
    CallInitiator initiator;
    UnstartedCallHandler handler;
    InlineRawMsgVec msgs;
    bool eos = false;
    bool flushed = false;

    PendingServerStart(uint32_t s, CallInitiator init, UnstartedCallHandler h,
                       bool e)
        : sid(s),
          initiator(std::move(init)),
          handler(std::move(h)),
          eos(e),
          flushed(false) {}
  };

  struct PendingClientDelivery {
    uint32_t call_id;
    std::optional<CallHandler> handler;
    bool ever_spawned_recv = false;
    ServerMetadataHandle init_md;
    FastServerMd fast_init_md;
    InlineRawMsgVec msgs;
    ServerMetadataHandle trailing_md;
    bool fast_trail_ok = false;
    bool flushed = false;

    PendingClientDelivery(uint32_t cid, std::optional<CallHandler> h, bool ever,
                          ServerMetadataHandle imd, FastServerMd fast_init,
                          ServerMetadataHandle tmd, bool fast_trail)
        : call_id(cid),
          handler(std::move(h)),
          ever_spawned_recv(ever),
          init_md(std::move(imd)),
          fast_init_md(fast_init),
          trailing_md(std::move(tmd)),
          fast_trail_ok(fast_trail),
          flushed(false) {}
  };

  // Lazy slow-path streaming receive flow-control queue (>1 MiB without EOS).
  // Never allocated or touched on unary RPCs or streams < 1 MiB.
  struct PendingRecvFc {
    uint32_t id;
    uint32_t bytes;
    absl::AnyInvocable<Poll<StatusFlag>()> poll;
  };

  struct FcOp {
    enum class Kind : uint8_t {
      kClientInitMd,
      kClientMsgs,
      kClientTrailingMd,
      kServerStart,
      kServerMsgs,
      kServerFinish,
    };
    Kind kind;
    uint32_t id = 0;
    uint32_t defer_bytes = 0;
    bool eos = false;
    std::optional<CallHandler> client_handler;
    CallInitiator server_init;
    std::optional<UnstartedCallHandler> server_unstarted;
    std::optional<ServerMetadataHandle> md;
    InlineRawMsgVec msgs;
  };

  struct PendingServerStreamMsg {
    uint32_t sid = 0;
    CallInitiator initiator;
    InlineRawMsgVec msgs;
    bool do_fin = false;
    bool flushed = false;

    PendingServerStreamMsg(uint32_t s, CallInitiator ci, InlineRawMsgVec&& m,
                           bool fin)
        : sid(s), initiator(std::move(ci)), msgs(std::move(m)), do_fin(fin) {}
  };

  struct PendingClientStreamMsg {
    uint32_t call_id = 0;
    CallHandler handler;
    InlineRawMsgVec msgs;
    bool flushed = false;

    PendingClientStreamMsg(uint32_t cid, CallHandler h, InlineRawMsgVec&& m)
        : call_id(cid), handler(std::move(h)), msgs(std::move(m)) {}
  };

  struct PendingServerPumpSpawn {
    uint32_t sid = 0;
    CallInitiator initiator;
    UnstartedCallHandler handler;
    PumpRefPtr<ServerCallCold> pump;

    PendingServerPumpSpawn(uint32_t s, CallInitiator init,
                           UnstartedCallHandler h, PumpRefPtr<ServerCallCold> p)
        : sid(s),
          initiator(std::move(init)),
          handler(std::move(h)),
          pump(std::move(p)) {}
  };

  struct PendingClientPumpSpawn {
    uint32_t call_id = 0;
    CallHandler handler;
    PumpRefPtr<ClientCallCold> pump;

    PendingClientPumpSpawn(uint32_t cid, CallHandler h,
                           PumpRefPtr<ClientCallCold> p)
        : call_id(cid), handler(std::move(h)), pump(std::move(p)) {}
  };

  struct PendingImmConsumed {
    uint32_t id;
    uint32_t bytes;
  };
  static constexpr size_t kMaxBatchedDataChunks = 32;

  struct SlowPostWork {
    std::shared_ptr<EventEngine::Endpoint> drop_ep;
    Waker fc_waker;
    RefCountedPtr<Party> spawn_fc_party;
    std::vector<absl::AnyInvocable<void()>> actions;
  };

  // Work deferred until after `mu_` is unlocked (prevents deadlocks and keeps
  // Call Party / Endpoint / SendGate callbacks strictly outside `mu_`).
  // Compact 16-byte layout with zero std::shared_ptr ctor/dtor on the hot path
  // (`ep_for_write` is guaranteed alive by `write_in_flight_` +
  // `write_loop_self_`).
  struct PostLockWork {
    EventEngine::Endpoint* ep_for_write = nullptr;
    uint32_t cz_msgs_recvd = 0;
    uint32_t cz_msgs_sent = 0;
    uint32_t cz_streams_started_remote = 0;
    uint32_t cz_streams_succeeded = 0;
    uint32_t cz_streams_failed = 0;
    std::unique_ptr<SlowPostWork> slow;

    bool HasChannelzCounters() const {
      return (cz_msgs_recvd | cz_msgs_sent | cz_streams_started_remote |
              cz_streams_succeeded | cz_streams_failed) != 0;
    }
    SlowPostWork& EnsureSlow() {
      if (GPR_UNLIKELY(slow == nullptr)) {
        slow = std::make_unique<SlowPostWork>();
      }
      return *slow;
    }
    void PushAction(absl::AnyInvocable<void()> fn) {
      EnsureSlow().actions.push_back(std::move(fn));
    }
  };

  bool UseFastRecvFc(uint64_t in_flight_stream_bytes, bool eos) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    const uint32_t init_win =
        local_init_stream_window_.load(std::memory_order_relaxed);
    return eos ||
           (init_win >= 4096 && in_flight_stream_bytes < (init_win / 2) &&
            conn_recv_bytes_ < (local_init_conn_window_ / 2));
  }

  GPR_ATTRIBUTE_NOINLINE uint32_t EffectiveMaxRecvMsgLenFromSvcCfgCold(
      const ServiceConfigCallData* svc_cfg) const;

  GPR_ATTRIBUTE_NOINLINE uint32_t
  EffectiveMaxRecvMsgLenCold(Arena* arena) const {
    if (is_client_ && arena != nullptr) {
      if (const auto* svc_cfg = arena->GetContext<ServiceConfigCallData>();
          svc_cfg != nullptr) {
        return EffectiveMaxRecvMsgLenFromSvcCfgCold(svc_cfg);
      }
    }
    return max_recv_msg_len_;
  }

  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION bool HasCustomMaxRecvMsgLen(
      Arena* arena) const {
    if (GPR_LIKELY(is_client_ && arena != nullptr)) {
      if (const auto* svc_cfg = arena->GetContext<ServiceConfigCallData>();
          GPR_UNLIKELY(svc_cfg != nullptr)) {
        return EffectiveMaxRecvMsgLenFromSvcCfgCold(svc_cfg) <
               max_recv_msg_len_;
      }
    }
    return false;
  }

  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION uint32_t ClientMaxRecvMsgLen(
      bool has_custom_max_recv, std::optional<CallHandler>& handler) const {
    if (GPR_UNLIKELY(has_custom_max_recv)) {
      return EffectiveMaxRecvMsgLenCold(handler.has_value() ? handler->arena()
                                                            : nullptr);
    }
    return max_recv_msg_len_;
  }

  void ResolveEventRecvWindowsLocked(const H2RustEvent& ev,
                                     uint64_t stream_recv_bytes,
                                     uint32_t stream_init_win, bool in_rust_cb,
                                     uint32_t& stream_rem_win,
                                     uint32_t& conn_rem_win) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  bool ClientHasNonPumpQueuedLocked(uint32_t call_id,
                                    const ClientCallCold& cold) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  bool ServerHasNonPumpQueuedLocked(uint32_t sid,
                                    const ServerCallCold& cold) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_NOINLINE void OnStreamMailboxDrainedLocked(
      uint32_t id, bool in_rust_cb, bool has_exact_wins,
      uint32_t stream_rem_win, uint32_t conn_rem_win, PostLockWork& post)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_NOINLINE void OnStreamMailboxDrained(uint32_t id);

  void DebitRecvBytesLocked(uint64_t& stream_recv_bytes, uint64_t bytes)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    const uint64_t dec = std::min(stream_recv_bytes, bytes);
    stream_recv_bytes -= dec;
    conn_recv_bytes_ = (conn_recv_bytes_ > dec) ? (conn_recv_bytes_ - dec) : 0;
  }

  template <typename ColdPtr>
  void ReleaseCallRecvBytesLocked(const ColdPtr& cold)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    if (GPR_UNLIKELY(cold != nullptr && cold->recv_bytes > 0)) {
      DebitRecvBytesLocked(cold->recv_bytes, cold->recv_bytes);
    }
  }

  GPR_ATTRIBUTE_NOINLINE void FlushUncreditedRecvBytesForZeroWindowLocked(
      bool in_rust_cb) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_NOINLINE void RecheckUncreditedStreamsAfterWindowShrinkLocked(
      PostLockWork& post) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_NOINLINE void FlushPendingFcRechecksLocked(PostLockWork& post)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  void UpdateSendGateBufferedLocked(SendGate& gate, uint32_t id)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_NOINLINE void MaybeReleaseConnWriteBackpressureLocked(
      PostLockWork& post) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  static constexpr size_t TimerSlot(uint32_t tid) { return (tid == 1) ? 0 : 1; }

  void RecordCallConcurrencyLocked(size_t open_calls, size_t active_work)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    if (is_client_) {
      if (GPR_UNLIKELY(client_slots_ro_.load(std::memory_order_relaxed) ==
                       nullptr)) {
        client_slots_ro_.store(client_calls_.slots_ptr(),
                               std::memory_order_release);
      }
    } else {
      if (GPR_UNLIKELY(server_slots_ro_.load(std::memory_order_relaxed) ==
                       nullptr)) {
        server_slots_ro_.store(server_calls_.slots_ptr(),
                               std::memory_order_release);
      }
    }
    const uint32_t a = static_cast<uint32_t>(active_work);
    if (a > cur_flush_peak_active_) {
      cur_flush_peak_active_ = a;
    }
    const uint32_t o = static_cast<uint32_t>(open_calls);
    if (o > cur_window_peak_calls_) {
      cur_window_peak_calls_ = o;
      if (o > prev_window_peak_calls_) {
        write_fast_flush_calls_ = UINT32_MAX;
      }
    }
  }

  H2RUST_COLD_NOINLINE void OnWriteFlushWindowEndLocked()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION void OnWriteFlushLocked()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    unflushed_client_calls_ = 0;
    const uint32_t cur_active =
        static_cast<uint32_t>(is_client_ ? client_calls_.ActiveWorkSize()
                                         : server_calls_.ActiveWorkSize());
    const uint32_t flush_peak = std::max(cur_flush_peak_active_, cur_active);
    sum_window_flush_active_ += flush_peak;
    if (flush_peak > cur_window_peak_active_) {
      cur_window_peak_active_ = flush_peak;
    }
    cur_flush_peak_active_ = 0;
    if (GPR_UNLIKELY(++flushes_in_window_ >= kWriteCoalescePeakDecayFlushes)) {
      OnWriteFlushWindowEndLocked();
    }
  }

  int64_t WriteCoalesceDelayUsLocked() const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    if (!is_client_ && server_calls_.ActiveWorkSize() == 0) return 0;
    if (GPR_UNLIKELY(max_write_coalesce_us_ == 0)) return 0;
    int64_t delay = 0;
    switch (coalesce_tier_) {
      case 0:
        return 0;
      case 1:
        delay = kWriteCoalesceLowConcUs;
        break;
      case 2: {
        const size_t open_streams = is_client_ ? client_calls_.StreamCalls()
                                               : server_calls_.StreamCalls();
        delay = open_streams > 0 ? kWriteCoalesceStreamMidConcUs
                                 : kWriteCoalesceMidConcUs;
        break;
      }
      default:
        delay = kWriteCoalesceHighConcUs;
        break;
    }
    return std::min(delay, max_write_coalesce_us_);
  }

  // Track queued open-stream writes so steady-state mid-concurrency waves
  // (8..49 active streams per channel) flush immediately once all streams have
  // contributed instead of forcing one syscall per message, while single-stream
  // connections (`eff <= 1`) flush immediately via
  // `WriteCoalesceDelayUsLocked`.
  void MarkStreamingWriteLocked() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    ++unflushed_client_calls_;
  }

  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION void CancelWriteCoalesceTimerLocked()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    if (GPR_UNLIKELY(write_coalesce_armed_)) {
      write_coalesce_armed_ = false;
      write_fast_coalesce_ok_ = false;
      ++write_coalesce_timer_gen_;
      if (write_coalesce_timer_ != EventEngine::TaskHandle::kInvalid) {
        event_engine_->Cancel(write_coalesce_timer_);
        write_coalesce_timer_ = EventEngine::TaskHandle::kInvalid;
      }
    }
  }

  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION void CheckUrgentControlLocked()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    if (GPR_UNLIKELY(h2rust_has_urgent_control(handle_) != 0)) {
      force_flush_write_ = true;
      write_fast_coalesce_ok_ = false;
    }
  }

  void MaybeStartWriteLocked(PostLockWork& post, bool reuse_write_ref = false)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    if (write_in_flight_ || !loops_spawned_ || ee_endpoint_ == nullptr) {
      return;
    }
    const size_t out_len = h2rust_output_len(handle_);
    if (GPR_LIKELY(out_len > 0)) {
      CheckUrgentControlLocked();
    }
    const size_t pending_len =
        out_len +
        (GPR_UNLIKELY(has_pending_write_buf_) ? pending_write_buf_len_ : 0);
    MaybeStartWriteWithLenLocked(post, pending_len, reuse_write_ref);
  }

  H2RUST_NOINLINE void ClearPendingZcFramesLocked()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  H2RUST_NOINLINE bool MaybeStartZcChunkWriteLocked(PostLockWork& post,
                                                    bool reuse_write_ref)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  H2RUST_COLD_NOINLINE SmallWriteSliceBuf* ReallocSmallWriteBufSlowLocked()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    if (small_write_buf_ != nullptr) {
      small_write_buf_->Unref(DEBUG_LOCATION);
    }
    small_write_buf_ = new SmallWriteSliceBuf();
    return small_write_buf_;
  }

  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION SmallWriteSliceBuf*
  AcquireSmallWriteBufLocked() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    SmallWriteSliceBuf* b = small_write_buf_;
    if (GPR_LIKELY(b != nullptr && b->IsUnique())) {
      return b;
    }
    return ReallocSmallWriteBufSlowLocked();
  }

  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION void ClearWriteBufAfterComplete() {
    grpc_slice_buffer* wsb = ee_write_buf_.c_slice_buffer();
    if (GPR_LIKELY(wsb->count == 1 && wsb->slices == wsb->base_slices)) {
      grpc_slice_refcount* rc = wsb->slices[0].refcount;
      if (write_used_small_buf_) {
        write_used_small_buf_ = false;
        if (GPR_LIKELY(rc == small_write_buf_)) {
          wsb->count = 0;
          wsb->length = 0;
          return;
        }
        small_write_buf_ = nullptr;
      } else if (GPR_LIKELY(rc == nullptr)) {
        wsb->count = 0;
        wsb->length = 0;
        return;
      }
    } else if (GPR_UNLIKELY(write_used_small_buf_)) {
      write_used_small_buf_ = false;
      small_write_buf_ = nullptr;
    }
    ee_write_buf_.Clear();
  }

  void MaybeStartWriteWithLenLocked(PostLockWork& post, size_t pending_len,
                                    bool reuse_write_ref = false,
                                    bool wave_drained = false)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    if (write_in_flight_ || !loops_spawned_ || ee_endpoint_ == nullptr) {
      return;
    }
    const bool has_pending_zc = GPR_UNLIKELY(has_pending_write_buf_);
    if (pending_len == 0 && !has_pending_zc) {
      write_coalesce_timer_fired_ = false;
      return;
    }
    if (!has_pending_zc && !wave_drained &&
        GPR_LIKELY(write_fast_coalesce_ok_ &&
                   pending_len < kWriteCoalesceTargetBytes &&
                   unflushed_client_calls_ < write_fast_flush_calls_ &&
                   (is_client_ || server_calls_.ActiveWorkSize() > 0))) {
      return;
    }
    const bool full_client_wave =
        wave_drained || unflushed_client_calls_ >= write_fast_flush_calls_;
    const int64_t delay_us = WriteCoalesceDelayUsLocked();
    const bool should_coalesce =
        !has_pending_zc && !closed_ && !force_flush_write_ &&
        !write_coalesce_timer_fired_ && !full_client_wave &&
        peer_settings_received_ && pending_len < kWriteCoalesceTargetBytes &&
        delay_us > 0;
    if (should_coalesce) {
      if (!write_coalesce_armed_) {
        write_coalesce_armed_ = true;
        write_fast_coalesce_ok_ = true;
        const uint64_t gen = ++write_coalesce_timer_gen_;
        write_coalesce_timer_ = event_engine_->RunAfter(
            std::chrono::microseconds(delay_us), [self = Ref(), gen]() {
              ExecCtx exec_ctx;
              self->OnWriteCoalesceTimer(gen);
            });
      }
      return;
    }
    CancelWriteCoalesceTimerLocked();
    force_flush_write_ = false;
    write_coalesce_timer_fired_ = false;
    bool started = false;
    // At an exact HTTP/2 frame boundary (`!zc_mid_frame_`), allow pure
    // connection-level control frames (PING/PING ACK, SETTINGS ACK, stream-0
    // WINDOW_UPDATE, GOAWAY) in Rust's `outbuf` to preempt queued ZC frames
    // cleanly without reordering any stream frame or HPACK dynamic table state.
    const bool urgent_preempt_zc =
        has_pending_zc && !zc_mid_frame_ && h2rust_can_preempt_zc(handle_) != 0;
    if (has_pending_zc && !urgent_preempt_zc) {
      if (MaybeStartZcChunkWriteLocked(post, reuse_write_ref)) {
        return;
      }
      started = ee_write_buf_.Length() > 0;
    }
    uint8_t* base = nullptr;
    uint8_t* data = nullptr;
    size_t len = 0;
    grpc_slice_buffer* wsb = ee_write_buf_.c_slice_buffer();
    const bool wsb_direct = GPR_LIKELY(!started && wsb->count == 0 &&
                                       wsb->slices == wsb->base_slices);
    uint8_t* inline_dst = nullptr;
    size_t inline_cap = 0;
    SmallWriteSliceBuf* sbuf = nullptr;
    if (wsb_direct) {
      if (pending_len <= GRPC_SLICE_INLINED_SIZE) {
        inline_dst = wsb->slices[0].data.inlined.bytes;
        inline_cap = GRPC_SLICE_INLINED_SIZE;
      } else if (pending_len <= SmallWriteSliceBuf::kCap) {
        sbuf = AcquireSmallWriteBufLocked();
        inline_dst = sbuf->data;
        inline_cap = SmallWriteSliceBuf::kCap;
      }
    }
    const uint8_t raw_take_kind = h2rust_prepare_and_take_output_or_inline(
        handle_, &base, &data, &len, inline_dst, inline_cap);
    write_has_deferred_ = (raw_take_kind & H2RUST_TAKE_FLAG_DEFERRED) != 0;
    const bool has_ping_reset_frame =
        (raw_take_kind & H2RUST_TAKE_FLAG_PING_RESET) != 0;
    const uint8_t take_kind = raw_take_kind & 0x3fu;
    if (take_kind == 2) {
      if (sbuf != nullptr) {
        wsb->slices[0].refcount = sbuf;
        wsb->slices[0].data.refcounted.bytes = sbuf->data;
        wsb->slices[0].data.refcounted.length = len;
        write_used_small_buf_ = true;
      } else {
        wsb->slices[0].refcount = nullptr;
        wsb->slices[0].data.inlined.length = static_cast<uint8_t>(len);
      }
      wsb->count = 1;
      wsb->length = len;
      started = true;
    } else if (take_kind == 1) {
      if (GPR_LIKELY(wsb_direct)) {
        WrapOutBufSliceInto(&wsb->slices[0], base, data, len);
        wsb->count = 1;
        wsb->length = len;
      } else {
        AddOutBufSliceSlow(wsb, base, data, len);
      }
      started = true;
    }
    if (started) {
      if (GPR_UNLIKELY(ping_state_dirty_)) {
        if ((has_pending_zc && !urgent_preempt_zc) || has_ping_reset_frame) {
          ping_state_dirty_ = false;
          ping_rate_policy_.ResetPingsBeforeDataRequired();
          ping_abuse_policy_.ResetPingStrikes();
        }
      }
      OnWriteFlushLocked();
      write_in_flight_ = 1;
      post.ep_for_write = ee_endpoint_.get();
      if (!reuse_write_ref) {
        write_loop_self_ = Ref();
      }
    }
  }

  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION void MaybeDropEndpointLocked(
      PostLockWork& post) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    if (GPR_LIKELY(!closed_)) return;
    MaybeDropEndpointSlowLocked(post);
  }

  H2RUST_NOINLINE void MaybeDropEndpointSlowLocked(PostLockWork& post)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION void FlushPostChannelzCounters(
      PostLockWork& post) {
    if (channelz_socket_ro_ != nullptr && post.HasChannelzCounters()) {
      if (post.cz_msgs_recvd > 0) {
        channelz_socket_ro_->RecordMessagesReceived(post.cz_msgs_recvd);
        post.cz_msgs_recvd = 0;
      }
      if (post.cz_msgs_sent > 0) {
        channelz_socket_ro_->RecordMessagesSent(post.cz_msgs_sent);
        post.cz_msgs_sent = 0;
      }
      if (post.cz_streams_started_remote > 0) {
        channelz_socket_ro_->RecordStreamsStartedFromRemote(
            post.cz_streams_started_remote);
        post.cz_streams_started_remote = 0;
      }
      if (post.cz_streams_succeeded > 0) {
        channelz_socket_ro_->RecordStreamsSucceeded(post.cz_streams_succeeded);
        post.cz_streams_succeeded = 0;
      }
      if (post.cz_streams_failed > 0) {
        channelz_socket_ro_->RecordStreamsFailed(post.cz_streams_failed);
        post.cz_streams_failed = 0;
      }
    }
  }

  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION void ExecutePostLockWork(
      PostLockWork& post) {
    if (GPR_LIKELY(post.ep_for_write == nullptr && post.slow == nullptr &&
                   !post.HasChannelzCounters())) {
      return;
    }
    ExecutePostLockWorkSlow(post);
  }

  GPR_ATTRIBUTE_NOINLINE void ExecutePostLockWorkSlow(PostLockWork& post);

  void OnWriteCoalesceTimer(uint64_t gen);

  void OnProtocolTimer(uint32_t tid, size_t slot, uint64_t gen);

  // ---- Keepalive & Unified Ping Engine (Chttp2PingRate/AbusePolicy) ----
  Duration NextAllowedPingIntervalLocked() const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  void ArmKeepaliveTimerLocked(Duration delay)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  void CancelKeepaliveTimerLocked() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  void ArmKeepaliveWatchdogTimerLocked() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  void CancelKeepaliveWatchdogTimerLocked() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  void ArmPingTimeoutTimerLocked() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  void CancelPingTimeoutTimerLocked() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  void ArmDelayedPingTimerLocked(Duration delay)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  void CancelDelayedPingTimerLocked() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_NOINLINE void NoteKeepaliveReadActivityLocked()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_NOINLINE void NotePingDataReadLocked()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_NOINLINE void OnPingWriteCompleteLocked()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_NOINLINE void ScheduleBdpPingLocked(PostLockWork& post)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_NOINLINE void ApplyBdpFlowControlUpdateLocked(
      double memory_pressure, uint8_t& has_effects, size_t& out_len)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_NOINLINE void OnBdpPingCompleteLocked(PostLockWork& post)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  void CancelBdpTimerLocked() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  void OnBdpTimer(uint64_t gen);

  GPR_ATTRIBUTE_NOINLINE void MaybeInitiatePingLocked(PostLockWork& post)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  void OnKeepaliveTimer(uint64_t gen);

  void OnKeepaliveTimeout(uint64_t gen);

  void OnDelayedPingTimer(uint64_t gen);

  void OnPingTimeout(uint64_t gen);

  void DriveWrites(EventEngine::Endpoint* ep);

  void OnDeferredWriteDispatch();

  void OnAsyncWriteComplete(absl::Status st);

  GPR_ATTRIBUTE_NOINLINE void ResumePausedInducedReadsLocked(PostLockWork& post)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  bool SpawnIoLoopsLocked(PostLockWork& post, size_t& read_hint,
                          bool& has_buffered)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  // Starts the direct EventEngine read loop on an EventEngine worker (where
  // `g_run_state == nullptr`, enabling zero-offload FIFO inline Call delivery),
  // draining any handshake-buffered bytes before issuing the first socket Read.
  // Does not capture a strong `shared_ptr<EventEngine::Endpoint>` so `Orphan()`
  // or early close can tear down the socket without waiting for this callback.
  void StartInitialReadLoop(size_t hint, bool has_buffered);

  void DriveReads(std::shared_ptr<EventEngine::Endpoint> ep, size_t hint,
                  bool has_buffered_read = false);

  // Commits an induced-frame read pause AFTER `ee_read_buf_`, `deliver_*`, and
  // post-lock work have completed outside `mu_`, preventing UAF (`delete this`)
  // or concurrent read-loop restarts racing on `ee_read_buf_` / `deliver_*`.
  GPR_ATTRIBUTE_NOINLINE int CommitPausedInducedRead(
      bool has_buffered, std::shared_ptr<EventEngine::Endpoint>& next_ep,
      size_t& next_hint);

  void OnAsyncReadComplete(absl::Status st);

  void OnReadError();

  int ProcessReadAndDeliver(std::shared_ptr<EventEngine::Endpoint>& next_ep,
                            size_t& next_hint, bool allow_early_rearm);

  GPR_ATTRIBUTE_NOINLINE void DeliverSlowServerStarts();

  GPR_ATTRIBUTE_NOINLINE void DeliverSlowClientDeliveries();

  GPR_ATTRIBUTE_NOINLINE void DeliverStreamWork();

  void CreditStreamConsumed(uint32_t id, uint32_t bytes);

  void SchedulePumpWakeLocked(Waker&& w, bool on_read_loop, PostLockWork& post,
                              const char* party_hint = nullptr)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    if (w.is_unwakeable()) return;
    if (GPR_LIKELY(on_read_loop)) {
      pending_pump_wakers_.emplace_back(std::move(w), party_hint);
    } else {
      post.PushAction([w = std::move(w)]() mutable { w.Wakeup(); });
    }
  }

  GPR_ATTRIBUTE_NOINLINE void DeliverServerStreamMsgs();

  GPR_ATTRIBUTE_NOINLINE void DeliverClientStreamMsgs();

  void ExtractPendingDeliveriesLocked() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    if (!pending_server_unaries_.empty()) {
      deliver_server_unaries_.swap(pending_server_unaries_);
      pending_server_unaries_.clear();
    }
    if (GPR_UNLIKELY(!pending_server_starts_.empty())) {
      if (GPR_UNLIKELY(has_incomplete_server_starts_)) {
        has_incomplete_server_starts_ = false;
        for (auto& ps : pending_server_starts_) {
          if (ps.flushed) continue;
          if (!ps.eos) {
            ServerCallState* ss = server_calls_.Find(ps.sid);
            if (ss != nullptr) {
              if (ss->cold != nullptr) {
                ss->cold->pending_queue_idx = -1;
              }
              if (!ss->uses_fc_party) {
                auto& cold = ss->EnsureCold();
                cold.InitPumpBeforeSpawn(ps.msgs, reinterpret_cast<const char*>(
                                                      ps.initiator.party()));
                server_calls_.SetFastPumpReady(*ss, cold.lpm_nonempty == 0);
                pending_server_pump_spawns_.emplace_back(
                    ps.sid, std::move(ps.initiator), std::move(ps.handler),
                    cold.RefPump());
                ps.flushed = true;
              }
            }
          }
        }
      }
      deliver_server_starts_.swap(pending_server_starts_);
      pending_server_starts_.clear();
    }
    if (GPR_UNLIKELY(!pending_server_pump_spawns_.empty())) {
      deliver_server_pump_spawns_.swap(pending_server_pump_spawns_);
      pending_server_pump_spawns_.clear();
      has_stream_deliveries_ = true;
    }
    if (GPR_UNLIKELY(!pending_pump_wakers_.empty())) {
      deliver_pump_wakers_.swap(pending_pump_wakers_);
      pending_pump_wakers_.clear();
      has_stream_deliveries_ = true;
    }
    if (GPR_UNLIKELY(!pending_server_stream_msgs_.empty())) {
      deliver_server_stream_msgs_.swap(pending_server_stream_msgs_);
      pending_server_stream_msgs_.clear();
      has_stream_deliveries_ = true;
    }
    if (GPR_UNLIKELY(!pending_client_stream_msgs_.empty())) {
      deliver_client_stream_msgs_.swap(pending_client_stream_msgs_);
      pending_client_stream_msgs_.clear();
      has_stream_deliveries_ = true;
    }
    if (!pending_client_unaries_.empty()) {
      deliver_client_unaries_.swap(pending_client_unaries_);
      pending_client_unaries_.clear();
    }
    if (GPR_UNLIKELY(!pending_client_deliveries_.empty())) {
      if (GPR_UNLIKELY(has_incomplete_client_deliveries_)) {
        has_incomplete_client_deliveries_ = false;
        for (auto& pd : pending_client_deliveries_) {
          if (pd.flushed) continue;
          if (!pd.handler.has_value()) {
            ClientCallState* cs = FindClientByCallId(pd.call_id);
            if (cs == nullptr || !cs->handler.has_value()) {
              pd.flushed = true;
              continue;
            }
            if (cs->cold != nullptr) {
              cs->cold->pending_queue_idx = -1;
            }
            if (!cs->uses_fc_party && !cs->ever_spawned_recv) {
              auto& cold = cs->EnsureCold();
              cold.InitPumpBeforeSpawn(
                  pd.fast_init_md, std::move(pd.init_md), pd.msgs,
                  reinterpret_cast<const char*>(cs->handler->party()));
              cs->ever_spawned_recv = true;
              client_calls_.SetFastPumpReady(*cs, cold.lpm_nonempty == 0);
              pending_client_pump_spawns_.emplace_back(pd.call_id, *cs->handler,
                                                       cold.RefPump());
              pd.flushed = true;
              continue;
            }
            cs->ever_spawned_recv = true;
            pd.handler = *cs->handler;
            pd.ever_spawned_recv = true;
          }
        }
      }
      deliver_client_deliveries_.swap(pending_client_deliveries_);
      pending_client_deliveries_.clear();
    }
    if (GPR_UNLIKELY(!pending_client_pump_spawns_.empty())) {
      deliver_client_pump_spawns_.swap(pending_client_pump_spawns_);
      pending_client_pump_spawns_.clear();
      has_stream_deliveries_ = true;
    }
  }

  // Lazy FC Party (only instantiated if a stream exceeds window/4 without EOS).
  void EnqueueFcOpLocked(FcOp&& op, PostLockWork& post)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  void SpawnFcLoop(RefCountedPtr<Party> fc_party);

  Poll<absl::Status> PollFcLoop();

  // -------------------------------------------------------------------------
  // Direct Call-Thread Outbound Submission (no MPSCQ / OpNode / Party hop!)
  // -------------------------------------------------------------------------

  static void EnsureClientInitDefaults(grpc_metadata_batch& md) {
    if (!md.get(HttpMethodMetadata()).has_value()) {
      md.Set(HttpMethodMetadata(), HttpMethodMetadata::kPost);
    }
    if (!md.get(HttpSchemeMetadata()).has_value()) {
      md.Set(HttpSchemeMetadata(), HttpSchemeMetadata::kHttp);
    }
    if (!md.get(TeMetadata()).has_value()) {
      md.Set(TeMetadata(), TeMetadata::kTrailers);
    }
    if (!md.get(ContentTypeMetadata()).has_value()) {
      md.Set(ContentTypeMetadata(), ContentTypeMetadata::kApplicationGrpc);
    }
  }

  struct ZcEmitCtx {
    H2RustCore* core;
    const SliceBuffer* payload;
    size_t slice_idx = 0;
    size_t slice_off = 0;
  };

  static void AppendSliceBufferRange(grpc_slice_buffer* dst,
                                     const SliceBuffer& src, size_t& slice_idx,
                                     size_t& slice_off, size_t len);

  // Invoked synchronously from Rust FFI callbacks while caller holds `mu_`.
  // Each invocation with `payload_len > 0` pushes a new frame-aligned
  // `SliceBuffer` onto `pending_zc_frames_` so urgent control frames can
  // preempt cleanly at HTTP/2 frame boundaries without HOL blocking.
  static void OnZcEmitChunk(void* raw_ctx, uint8_t* hdr_base, uint8_t* hdr_data,
                            size_t hdr_len, size_t /*payload_off*/,
                            size_t payload_len) ABSL_NO_THREAD_SAFETY_ANALYSIS;

  GPR_ATTRIBUTE_NOINLINE uint32_t SubmitClientStartUnaryZcRawLocked(
      const uint8_t* hdr_ptr, size_t hdr_len, uint8_t lpm_flags,
      const SliceBuffer& payload, size_t payload_len, size_t& pending_len)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_NOINLINE uint32_t SubmitClientStartUnaryZcLocked(
      uint8_t lpm_flags, const SliceBuffer& payload, size_t payload_len,
      size_t& pending_len) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    return SubmitClientStartUnaryZcRawLocked(client_init_cache_.bytes,
                                             client_init_cache_.len, lpm_flags,
                                             payload, payload_len, pending_len);
  }

  static void RegisterUnaryOnDoneLocked(
      CallHandler& handler, RefCountedPtr<H2RustCore>& self_ref, uint32_t cid,
      absl::AnyInvocable<void(bool)>& failed_on_done) {
    absl::AnyInvocable<void(bool)> on_done = [s = std::move(self_ref),
                                              cid](bool is_cancelled) {
      if (is_cancelled) s->SubmitClientCancel(cid);
    };
    if (GPR_UNLIKELY(!handler.OnDone(std::move(on_done)))) {
      failed_on_done = std::move(on_done);
    }
  }

  GPR_ATTRIBUTE_NOINLINE uint32_t TrySubmitClientStartUnaryZcUncachedLocked(
      CallHandler& handler, ClientMetadataHandle& init_md, uint8_t lpm_flags,
      const SliceBuffer& payload, size_t total_len, bool has_custom_max_recv,
      RefCountedPtr<H2RustCore>& self_ref,
      absl::AnyInvocable<void(bool)>& failed_on_done, PostLockWork& post)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_NOINLINE uint32_t SubmitClientStartUnaryNonContiguousLocked(
      const MessageHandle& msg, const SliceBuffer& payload, size_t& pending_len)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_NOINLINE uint32_t SubmitClientStartUnarySlowLocked(
      CallHandler handler, ClientMetadataHandle init_md, MessageHandle msg,
      bool has_custom_max_recv, RefCountedPtr<H2RustCore>& self_ref,
      absl::AnyInvocable<void(bool)>& failed_on_done, PostLockWork& post)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_NOINLINE static void RejectClosedUnaryClient(
      CallHandler handler) {
    handler.PushServerTrailingMetadata(MakeErrorTrailers(
        absl::UnavailableError("h2rust transport closed"), true));
  }

  GPR_ATTRIBUTE_NOINLINE static void RejectMcsClient(CallHandler handler) {
    auto err_md = MakeErrorTrailers(
        absl::ResourceExhaustedError("Too many streams"), /*cancelled=*/true);
    err_md->Set(GrpcStreamNetworkState(),
                GrpcStreamNetworkState::kNotSentOnWire);
    handler.PushServerTrailingMetadata(std::move(err_md));
  }

  RefCountedPtr<Arena> MakeServerCallArena() {
    auto arena = arena_factory_->MakeArena();
    arena->SetContext<EventEngine>(event_engine_.get());
    if (GPR_UNLIKELY(has_server_call_tracers_ro_)) {
      stats_plugin_group_->AddServerCallTracers(arena.get(),
                                                /*additional_tracers=*/{});
    }
    return arena;
  }

  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION static void RecordCallIncomingBytes(
      Arena* arena, size_t framing, size_t data, size_t header) {
    if (GPR_UNLIKELY(arena != nullptr)) {
      if (auto* ct = arena->GetContext<CallTracer>();
          GPR_UNLIKELY(ct != nullptr)) {
        ct->RecordIncomingBytes({framing, data, header});
      }
    }
  }

  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION static void RecordCallOutgoingBytes(
      Arena* arena, size_t framing, size_t data, size_t header) {
    if (GPR_UNLIKELY(arena != nullptr)) {
      if (auto* ct = arena->GetContext<CallTracer>();
          GPR_UNLIKELY(ct != nullptr)) {
        ct->RecordOutgoingBytes({framing, data, header});
      }
    }
  }

  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION static ClientMetadataHandle
  UnpackInitMdTag(uintptr_t v) {
    auto* p = reinterpret_cast<grpc_metadata_batch*>(v & ~uintptr_t{3});
    if (GPR_LIKELY((v & 1) != 0)) {
      return ClientMetadataHandle(p, Arena::PooledDeleter());
    }
    return ClientMetadataHandle(p, Arena::PooledDeleter(nullptr));
  }

  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION static ServerMetadataHandle
  UnpackServerMdTag(uintptr_t v) {
    auto* p = reinterpret_cast<grpc_metadata_batch*>(v & ~uintptr_t{3});
    if (GPR_LIKELY((v & 1) != 0)) {
      return ServerMetadataHandle(p, Arena::PooledDeleter());
    }
    return ServerMetadataHandle(p, Arena::PooledDeleter(nullptr));
  }

  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION static MessageHandle UnpackMsgTag(
      uintptr_t v) {
    auto* p = reinterpret_cast<Message*>(v & ~uintptr_t{3});
    if (GPR_LIKELY((v & 1) != 0)) {
      return MessageHandle(p, Arena::PooledDeleter());
    }
    return MessageHandle(p, Arena::PooledDeleter(nullptr));
  }

  void SubmitClientStartUnary(RefCountedPtr<H2RustCore> self_ref,
                              CallHandler&& handler, uintptr_t init_tagged,
                              uintptr_t msg_tagged);

  uint32_t SubmitClientStartBatch(CallHandler handler,
                                  ClientMetadataHandle init_md, MsgBatch& msgs,
                                  std::shared_ptr<SendGate> gate, bool finish,
                                  bool cancel);

  uint32_t HandleClientStartSlowLocked(
      CallHandler handler, ClientMetadataHandle init_md, const MsgBatch& msgs,
      std::shared_ptr<SendGate>& gate, bool finish, bool cancel,
      bool has_custom_max_recv, PostLockWork& post,
      RefCountedPtr<H2RustCore>* on_done_self = nullptr,
      absl::AnyInvocable<void(bool)>* failed_on_done = nullptr)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  ClientCallState* ClientFixedSlotPtr(uint32_t call_id) const {
    ClientCallState* const slots =
        client_slots_ro_.load(std::memory_order_acquire);
    return slots != nullptr ? slots + (call_id & ClientCallTable::kMask)
                            : nullptr;
  }

  ServerCallState* ServerFixedSlotPtr(uint32_t sid) const {
    ServerCallState* const slots =
        server_slots_ro_.load(std::memory_order_acquire);
    return slots != nullptr ? slots + ((sid >> 1) & ServerCallTable::kMask)
                            : nullptr;
  }

  template <bool kIsClient>
  GPR_ATTRIBUTE_NOINLINE bool TrySubmitStreamMsgDirect(
      uint32_t id, MessageHandle& msg,
      std::conditional_t<kIsClient, ClientCallState*, ServerCallState*> slot) {
    const SliceBuffer* payload = msg->payload();
    const size_t n_slices = payload->Count();
    const uint32_t mflags = msg->flags();
    const uint8_t lpm_flags =
        (mflags & GRPC_WRITE_INTERNAL_COMPRESS) != 0 ? 1 : 0;
    const uint8_t* p_ptr = nullptr;
    size_t p_len = 0;
    bool use_zc = false;
    if (GPR_LIKELY(n_slices == 1)) {
      const Slice& ps = (*payload)[0];
      p_ptr = ps.data();
      p_len = ps.size();
      if (GPR_UNLIKELY(p_len > size_t{UINT32_MAX})) return false;
      use_zc = (p_len >= kZeroCopySendThresholdBytes);
    } else if (n_slices > 1) {
      p_len = payload->Length();
      if (p_len < kZeroCopySendThresholdBytes || p_len > size_t{UINT32_MAX}) {
        return false;
      }
      use_zc = true;
    }
    PostLockWork post;
    bool handled = false;
    Arena* call_arena = nullptr;
    {
      MutexLock lock(mu_);
      std::conditional_t<kIsClient, ClientCallState*, ServerCallState*> call =
          nullptr;
      if constexpr (kIsClient) {
        call = GPR_LIKELY(slot != nullptr && slot->call_id == id)
                   ? slot
                   : client_calls_.FindByCallId(id);
      } else {
        call = GPR_LIKELY(slot != nullptr && slot->sid == id)
                   ? slot
                   : server_calls_.Find(id);
      }
      if (GPR_UNLIKELY(call == nullptr || call->closed)) {
        handled = true;
      } else {
        size_t pending_len = 0;
        bool sent_ok = false;
        if (GPR_UNLIKELY(use_zc)) {
          ZcEmitCtx zctx{this, payload};
          const uint8_t ok =
              kIsClient
                  ? h2rust_client_send_stream_msg_zc(
                        handle_, id, lpm_flags, p_len, &OnZcEmitChunk, &zctx)
                  : h2rust_server_send_stream_msg_zc(
                        handle_, id, lpm_flags, p_len, &OnZcEmitChunk, &zctx);
          if (ok != 0) {
            sent_ok = true;
            pending_len = pending_write_buf_len_;
          }
        } else {
          const uint64_t packed =
              kIsClient ? h2rust_client_send_stream_msg_fast(
                              handle_, id, lpm_flags, p_ptr, p_len)
                        : h2rust_server_send_stream_msg_fast(
                              handle_, id, lpm_flags, p_ptr, p_len);
          if (GPR_LIKELY(packed != 0)) {
            sent_ok = true;
            pending_len = static_cast<size_t>(packed >> 1);
          }
        }
        if (GPR_LIKELY(sent_ok)) {
          handled = true;
          bool wave_drained = false;
          if constexpr (kIsClient) {
            if (GPR_UNLIKELY(call->has_call_tracer &&
                             call->handler.has_value())) {
              call_arena = call->handler->arena();
            }
            wave_drained = client_calls_.OnStreamMsgSent(*call);
            RecordCallConcurrencyLocked(client_calls_.size(),
                                        client_calls_.ActiveWorkSize());
          } else {
            if (GPR_UNLIKELY(call->has_call_tracer)) {
              call_arena = call->initiator.arena();
            }
            RecordCallConcurrencyLocked(server_calls_.size(),
                                        server_calls_.ActiveWorkSize());
            wave_drained = server_calls_.OnStreamMsgSent(*call);
          }
          const uint32_t unflushed = ++unflushed_client_calls_;
          const bool write_through =
              GPR_UNLIKELY((mflags & GRPC_WRITE_THROUGH) != 0);
          const bool buffer_hint =
              GPR_UNLIKELY((mflags & GRPC_WRITE_BUFFER_HINT) != 0);
          if (write_through) {
            force_flush_write_ = true;
            write_fast_coalesce_ok_ = false;
          }
          const bool suppress_flush =
              GPR_UNLIKELY(buffer_hint && !write_through) &&
              !force_flush_write_ && !wave_drained && !use_zc &&
              unflushed < write_fast_flush_calls_ &&
              pending_len < write_buffer_size_ &&
              h2rust_has_urgent_control(handle_) == 0 &&
              h2rust_stream_send_buffered(handle_, id) <
                  std::min(write_buffer_size_, kSendHighWaterBytes);
          if (GPR_LIKELY(!suppress_flush) &&
              GPR_UNLIKELY(use_zc || write_through ||
                           !write_fast_coalesce_ok_ || wave_drained ||
                           unflushed >= write_fast_flush_calls_ ||
                           pending_len >= kWriteCoalesceTargetBytes)) {
            if (GPR_LIKELY(write_in_flight_ == 0)) {
              MaybeStartWriteWithLenLocked(post, pending_len,
                                           /*reuse_write_ref=*/false,
                                           wave_drained);
            } else if (GPR_UNLIKELY(wave_drained)) {
              force_flush_write_ = true;
              write_fast_coalesce_ok_ = false;
            }
          }
        }
      }
    }
    if (GPR_UNLIKELY(call_arena != nullptr)) {
      RecordCallOutgoingBytes(call_arena, 9 + kGrpcLpmHeaderSize, p_len, 0);
    }
    if (handled && channelz_socket_ro_ != nullptr) {
      channelz_socket_ro_->RecordMessagesSent(1);
    }
    if (GPR_UNLIKELY(post.ep_for_write != nullptr)) {
      if (GPR_LIKELY(handled)) msg.reset();
      DriveWrites(post.ep_for_write);
    }
    return handled;
  }

  bool TrySubmitClientStreamMsg(uint32_t call_id, MessageHandle& msg) {
    return TrySubmitStreamMsgDirect<true>(call_id, msg,
                                          ClientFixedSlotPtr(call_id));
  }

  bool TrySubmitServerStreamMsg(uint32_t sid, MessageHandle& msg) {
    return TrySubmitStreamMsgDirect<false>(sid, msg, ServerFixedSlotPtr(sid));
  }

  void SubmitClientSendBatch(uint32_t call_id, const MsgBatch& msgs,
                             std::shared_ptr<SendGate> gate, bool finish,
                             bool cancel);

  void SubmitClientCancel(uint32_t call_id);

  GPR_ATTRIBUTE_NOINLINE uint8_t SubmitServerUnaryZcRawLocked(
      uint32_t sid, const uint8_t* init_ptr, size_t init_len, uint8_t lpm_flags,
      const SliceBuffer& payload, size_t payload_len, const uint8_t* trail_ptr,
      size_t trail_len, uint8_t ok_status, size_t& unary_pending_len,
      uint8_t& unary_has_events) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_NOINLINE uint8_t SubmitServerUnaryZcLocked(
      uint32_t sid, uint8_t lpm_flags, const SliceBuffer& payload,
      size_t payload_len, size_t& unary_pending_len, uint8_t& unary_has_events)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_NOINLINE uint8_t TrySubmitServerUnaryZcUncachedLocked(
      uint32_t sid, ServerMetadataHandle& init_md,
      ServerMetadataHandle& trailing_md, bool simple_trail_ok,
      uint8_t lpm_flags, const SliceBuffer& payload, size_t total_len,
      size_t& unary_pending_len, uint8_t& unary_has_events, PostLockWork& post)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_NOINLINE uint8_t SubmitServerUnaryNonContiguousLocked(
      uint32_t sid, const MessageHandle& msg, const SliceBuffer& payload,
      size_t& unary_pending_len, uint8_t& unary_has_events)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_NOINLINE void SubmitServerUnarySlow(
      uint32_t sid, ServerMetadataHandle init_md, MessageHandle msg,
      ServerMetadataHandle trailing_md) {
    MsgBatch msgs;
    msgs.first = std::move(msg);
    SubmitServerBatch(sid, std::move(init_md), msgs, std::move(trailing_md),
                      nullptr);
  }

  GPR_ATTRIBUTE_NOINLINE static void FinishServerUnaryCold(
      ServerCallCold* cold) {
    ColdOwnerPtr<ServerCallCold> owned(cold);
    if (owned->gate != nullptr) owned->gate->NotifyClosed();
  }

  void SubmitServerUnary(uint32_t sid, uintptr_t init_tagged,
                         uintptr_t msg_tagged,
                         ServerMetadataHandle trailing_md);

  void SubmitServerBatch(uint32_t sid,
                         std::optional<ServerMetadataHandle> init_md,
                         const MsgBatch& msgs,
                         std::optional<ServerMetadataHandle> trailing_md,
                         std::shared_ptr<SendGate> gate);

  template <bool kIsClient>
  void SendMessageSlicesLocked(uint32_t id, const MessageHandle& msg,
                               uint8_t end_stream, uint8_t flush)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    const uint32_t mflags = msg->flags();
    if (GPR_UNLIKELY((mflags & GRPC_WRITE_THROUGH) != 0)) {
      force_flush_write_ = true;
      write_fast_coalesce_ok_ = false;
    } else if (GPR_UNLIKELY((mflags & GRPC_WRITE_BUFFER_HINT) != 0 &&
                            (!kIsClient || end_stream == 0) &&
                            h2rust_output_len(handle_) +
                                    msg->payload()->Length() <
                                write_buffer_size_)) {
      flush = 0;
    }
    uint8_t hdr[5];
    FillLpmHeader(msg, hdr);
    SliceVec sv;
    sv.Push(hdr, 5);
    sv.PushSliceBuffer(*msg->payload());
    if constexpr (kIsClient) {
      H2RustClientSendSlices(handle_, id, sv.data(), sv.size(), end_stream != 0,
                             flush != 0);
    } else {
      H2RustServerSendSlices(handle_, id, sv.data(), sv.size(), flush != 0);
    }
  }

  void SendClientMessageSlicesLocked(uint32_t call_id, const MessageHandle& msg,
                                     uint8_t end_stream, uint8_t flush)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    SendMessageSlicesLocked<true>(call_id, msg, end_stream, flush);
  }

  void SendServerMessageSlicesLocked(uint32_t sid, const MessageHandle& msg,
                                     uint8_t flush)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    SendMessageSlicesLocked<false>(sid, msg, /*end_stream=*/0, flush);
  }

  static bool IsAllSingleByteIndexed(const uint8_t* data, size_t len) {
    if (len == 0 || len > kMaxFastHpackBytes) return false;
    for (size_t i = 0; i < len; ++i) {
      const uint8_t b = data[i];
      if (b <= 0x80 || b == 0xff) return false;
    }
    return true;
  }

  void InvalidateEncodeCacheLocked() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  template <typename HeaderSet>
  bool EncodeRawHeadersLocked(const HeaderSet& md, SliceVec& sv,
                              bool* out_mutates_table = nullptr)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    encode_buf_.Clear();
    const uint64_t epoch_before = hpack_encoder_.table_mutation_epoch();
    hpack_encoder_.EncodeRawHeaders(md, encode_buf_, peer_allow_true_binary_);
    const bool mutates =
        (hpack_encoder_.table_mutation_epoch() != epoch_before);
    sv.PushSliceBuffer(encode_buf_);
    const size_t total = encode_buf_.Length();
    bool all_indexed = (!mutates && total > 0 && total <= kMaxFastHpackBytes);
    if (all_indexed) {
      for (size_t i = 0; i < encode_buf_.Count(); ++i) {
        const Slice& s = encode_buf_[i];
        if (!IsAllSingleByteIndexed(s.data(), s.size())) {
          all_indexed = false;
          break;
        }
      }
    }
    if (mutates) {
      InvalidateEncodeCacheLocked();
    }
    if (out_mutates_table != nullptr) {
      *out_mutates_table = mutates;
    }
    return all_indexed;
  }

  void CopyEncodeBufTo(uint8_t* dst, uint8_t* out_len) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    size_t pos = 0;
    for (size_t i = 0; i < encode_buf_.Count(); ++i) {
      const Slice& s = encode_buf_[i];
      std::memcpy(dst + pos, s.data(), s.size());
      pos += s.size();
    }
    *out_len = static_cast<uint8_t>(pos);
  }

  static bool IsCacheableServerInitOk(const grpc_metadata_batch& md);

  GPR_ATTRIBUTE_NOINLINE static bool MatchesServerInitCacheExtras(
      const grpc_metadata_batch& md, size_t total, size_t expected);

  bool MatchesServerInitCache(const grpc_metadata_batch& md) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    if (GPR_UNLIKELY(!server_init_cache_.valid)) return false;
    size_t expected = 0;
    if (const auto* st = md.get_pointer(HttpStatusMetadata())) {
      if (*st != 200) return false;
      ++expected;
    }
    if (const auto* ct = md.get_pointer(ContentTypeMetadata())) {
      if (*ct != ContentTypeMetadata::kApplicationGrpc) return false;
      ++expected;
    }
    if (const auto* ae = md.get_pointer(GrpcAcceptEncodingMetadata())) {
      if (!(server_init_cache_.accept_encoding == *ae)) return false;
      ++expected;
    } else if (server_init_cache_.accept_encoding.has_value()) {
      return false;
    }
    const size_t total = md.count();
    if (GPR_LIKELY(total == expected)) return true;
    return MatchesServerInitCacheExtras(md, total, expected);
  }

  void PopulateServerInitCache(const grpc_metadata_batch& md)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_NOINLINE static bool IsSimpleServerTrailOkExtras(
      const grpc_metadata_batch& md, size_t total);

  static bool IsSimpleServerTrailOk(const grpc_metadata_batch& md) {
    if (GPR_UNLIKELY(md.get(GrpcStatusMetadata()) != GRPC_STATUS_OK)) {
      return false;
    }
    const size_t total = md.count();
    if (GPR_LIKELY(total == 1)) return true;
    return IsSimpleServerTrailOkExtras(md, total);
  }

  static bool IsCacheableClientInit(const grpc_metadata_batch& md);

  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION static bool SliceMatchesPtrLen(
      bool has_cached, const uint8_t* c_ptr, size_t c_len, const Slice* cur) {
    if (GPR_UNLIKELY(!has_cached)) return cur == nullptr;
    if (GPR_UNLIKELY(cur == nullptr)) return false;
    const grpc_slice& raw = cur->c_slice();
    const uint8_t* b;
    size_t n;
    if (raw.refcount != nullptr) {
      b = raw.data.refcounted.bytes;
      n = raw.data.refcounted.length;
    } else {
      b = raw.data.inlined.bytes;
      n = raw.data.inlined.length;
    }
    return n == c_len && (c_ptr == b || std::memcmp(c_ptr, b, c_len) == 0);
  }

  template <typename Entry>
  static bool MatchesClientInitCacheEntry(const Entry& entry,
                                          const grpc_metadata_batch& md) {
    if (GPR_UNLIKELY(!entry.valid)) return false;
    const uint8_t pm = entry.presence_mask;
    const size_t total = md.count();
    size_t expected = 0;
    if (const auto* m = md.get_pointer(HttpMethodMetadata())) {
      if (GPR_UNLIKELY(!(pm & kCliCacheMethod) ||
                       entry.method != static_cast<uint8_t>(*m))) {
        return false;
      }
      ++expected;
    } else if (GPR_UNLIKELY(!(pm & kCliCacheMethod) ||
                            entry.method != static_cast<uint8_t>(
                                                HttpMethodMetadata::kPost))) {
      return false;
    }
    if (const auto* sc = md.get_pointer(HttpSchemeMetadata())) {
      if (GPR_UNLIKELY(!(pm & kCliCacheScheme) ||
                       entry.scheme != static_cast<uint8_t>(*sc))) {
        return false;
      }
      ++expected;
    } else if (GPR_UNLIKELY(!(pm & kCliCacheScheme) ||
                            entry.scheme != static_cast<uint8_t>(
                                                HttpSchemeMetadata::kHttp))) {
      return false;
    }
    if (const auto* te = md.get_pointer(TeMetadata())) {
      if (GPR_UNLIKELY(!(pm & kCliCacheTe) ||
                       entry.te != static_cast<uint8_t>(*te))) {
        return false;
      }
      ++expected;
    } else if (GPR_UNLIKELY(!(pm & kCliCacheTe) ||
                            entry.te !=
                                static_cast<uint8_t>(TeMetadata::kTrailers))) {
      return false;
    }
    if (const auto* ct = md.get_pointer(ContentTypeMetadata())) {
      if (GPR_UNLIKELY(!(pm & kCliCacheContentType) ||
                       entry.content_type != static_cast<uint8_t>(*ct))) {
        return false;
      }
      ++expected;
    } else if (GPR_UNLIKELY(!(pm & kCliCacheContentType) ||
                            entry.content_type !=
                                static_cast<uint8_t>(
                                    ContentTypeMetadata::kApplicationGrpc))) {
      return false;
    }
    if (const auto* ae = md.get_pointer(GrpcAcceptEncodingMetadata())) {
      if (GPR_UNLIKELY(!(pm & kCliCacheAcceptEncoding) ||
                       !(entry.accept_encoding == *ae))) {
        return false;
      }
      ++expected;
    } else if (GPR_UNLIKELY((pm & kCliCacheAcceptEncoding) != 0)) {
      return false;
    }
    const Slice* path = md.get_pointer(HttpPathMetadata());
    if (!SliceMatchesPtrLen((pm & kCliCachePath) != 0, entry.path_ptr,
                            entry.path_len, path)) {
      return false;
    }
    if (path != nullptr) ++expected;
    const Slice* auth = md.get_pointer(HttpAuthorityMetadata());
    if (!SliceMatchesPtrLen((pm & kCliCacheAuthority) != 0, entry.auth_ptr,
                            entry.auth_len, auth)) {
      return false;
    }
    if (auth != nullptr) ++expected;
    const Slice* ua = md.get_pointer(UserAgentMetadata());
    if (!SliceMatchesPtrLen((pm & kCliCacheUserAgent) != 0, entry.ua_ptr,
                            entry.ua_len, ua)) {
      return false;
    }
    if (ua != nullptr) ++expected;
    if (total == expected) return true;
    if (md.get_pointer(GrpcRegisteredMethod()) != nullptr) ++expected;
    if (total == expected) return true;
    if (md.get_pointer(WaitForReady()) != nullptr) ++expected;
    if (md.get_pointer(IsTransparentRetry()) != nullptr) ++expected;
    if (md.get_pointer(GrpcStreamNetworkState()) != nullptr) ++expected;
    if (md.get_pointer(LbPolicyDrop()) != nullptr) ++expected;
    if (md.get_pointer(PeerString()) != nullptr) ++expected;
    if (md.get_pointer(LocalAddressString()) != nullptr) ++expected;
    return total == expected;
  }

  template <typename Hot, typename Own>
  static void RefreshClientInitCachePtrs(Hot& hot, const Own& own) {
    hot.path_ptr = own.path.has_value() ? own.path->data() : nullptr;
    hot.auth_ptr = own.authority.has_value() ? own.authority->data() : nullptr;
    hot.ua_ptr = own.user_agent.has_value() ? own.user_agent->data() : nullptr;
  }

  GPR_ATTRIBUTE_NOINLINE bool TryPromoteClientInitCacheExtraLocked(
      const grpc_metadata_batch& md) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  // Single-pass cache match over hot Slot 0 (`ClientInitEncodeCacheHot`, 64 B),
  // falling back out-of-line to 3 secondary slots for multi-method channels.
  bool MatchesClientInitCache(const grpc_metadata_batch& md)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    if (GPR_LIKELY(MatchesClientInitCacheEntry(client_init_cache_, md))) {
      return true;
    }
    if (GPR_UNLIKELY(client_init_cache_extra_count_ > 0)) {
      return TryPromoteClientInitCacheExtraLocked(md);
    }
    return false;
  }

  void PopulateClientInitCache(const grpc_metadata_batch& md)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  static void OnBorrowedEvent(void* ctx, const H2RustEvent* ev)
      ABSL_NO_THREAD_SAFETY_ANALYSIS;

  static void OnFlushDataChunks(void* ctx, const H2RustDataChunk* chunks,
                                size_t count) ABSL_NO_THREAD_SAFETY_ANALYSIS;

  void HandleBorrowedEventLocked(const H2RustEvent& ev)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_NOINLINE void RequestDisconnectLocked(uint32_t code,
                                                      bool in_rust_cb)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_NOINLINE void FlushPendingDisconnectLocked(uint8_t& has_effects,
                                                           bool& wrote_fc)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_NOINLINE void SendServerLpmTooLargeTrailersLocked(
      uint32_t sid, bool sent_init_md, uint32_t max_len)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_NOINLINE void FlushPendingStreamCancelsLocked()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_NOINLINE void HandleLpmErrorLocked(uint32_t id, LpmStatus st,
                                                   bool in_rust_cb,
                                                   PostLockWork& post,
                                                   uint32_t effective_max_len)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  void CreditImmConsumedLocked(uint32_t id, uint32_t bytes, bool in_rust_cb)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    if (GPR_UNLIKELY(in_rust_cb)) {
      pending_imm_consumed_.emplace_back(PendingImmConsumed{id, bytes});
    } else {
      h2rust_stream_consumed(handle_, id, bytes);
    }
  }

  GPR_ATTRIBUTE_NOINLINE void FlushPendingImmConsumedLocked()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  void SetStreamMinProgressLocked(uint32_t id, uint32_t min_progress,
                                  bool in_rust_cb)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    if (GPR_UNLIKELY(in_rust_cb)) {
      pending_min_progress_.emplace_back(PendingImmConsumed{id, min_progress});
    } else {
      h2rust_stream_set_min_progress(handle_, id, min_progress);
    }
  }

  GPR_ATTRIBUTE_NOINLINE void FlushPendingMinProgressLocked()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_NOINLINE uint32_t ConsumeSlowRecvFcLocked(
      uint32_t id, uint32_t data_len, uint64_t& stream_recv_bytes,
      uint32_t& uncredited_recv_bytes, uint32_t& uncredited_msg_bytes,
      bool in_rust_cb, bool& wrote_fc) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_NOINLINE void DeliverSingleChunkSlowLocked(
      const H2RustDataChunk& c, bool in_rust_cb)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  // Zero-canary single-chunk fast path (100% of 1x1 streaming ping-pong):
  // single payload copy straight from ee_read_buf_ into cold->fast0_bytes.
  GPR_ATTRIBUTE_NOINLINE bool DeliverSingleDataChunkLocked(
      const H2RustDataChunk& c, bool in_rust_cb)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  // Zero-callback 2-pass batched streaming DATA delivery:
  // Pass 1 resolves CallCold pointers, updates active-work counters, and
  // prefetches CallCold CL 0+1 with ZERO payload copy. Pass 2 updates recv FC
  // with hoisted fast_fc_limit and single-copies straight from ee_read_buf_
  // into cold->fast0_bytes.
  GPR_ATTRIBUTE_NOINLINE bool DeliverBatchedDataChunksLocked(
      const H2RustDataChunk* chunks, size_t count, bool in_rust_cb)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_NOINLINE bool HandleStreamDataLargeOnReadLoopLocked(
      const H2RustEvent& ev, uint32_t msg_len, bool in_rust_cb)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_NOINLINE void HandleUnaryRequestDecodeErrorLocked(
      uint32_t sid, const absl::Status& st) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_NOINLINE void HandleUnaryRequestNullDestLocked(
      const H2RustEvent& ev) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    absl::Status st = DecodeHeadersLocked(ev.id, ev.data_ptr, ev.data_len,
                                          false, false, nullptr);
    if (!st.ok() && !IsHpackStreamError(st)) {
      HandleUnaryRequestDecodeErrorLocked(ev.id, st);
    }
  }

  GPR_ATTRIBUTE_NOINLINE void HandleUnaryRequestFallbackLocked(
      uint32_t sid, CallInitiator initiator, UnstartedCallHandler handler,
      const H2RustEvent& ev, bool has_tracer)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_NOINLINE void HandleUnaryResponseFallbackLocked(
      const H2RustEvent& ev, std::optional<CallHandler> handler,
      bool ever_spawned_recv, bool has_tracer, bool has_custom_max_recv,
      FastServerMd fast_init) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  void HandleUnaryRequestOnReadLoopLocked(const H2RustEvent& ev)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  void HandleUnaryResponseOnReadLoopLocked(const H2RustEvent& ev,
                                           PostLockWork& post)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  H2RUST_NOINLINE void HandleUnaryResponseSlowLocked(
      const H2RustEvent& ev, ClientCallTable::TakenUnaryClient taken,
      FastServerMd fast_init, FastServerMd fast_trail, PostLockWork& post)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  struct OwnedMsgPtr {
    Message* p = nullptr;
    OwnedMsgPtr() = default;
    explicit OwnedMsgPtr(Message* ptr) noexcept : p(ptr) {}
    OwnedMsgPtr(OwnedMsgPtr&& o) noexcept : p(std::exchange(o.p, nullptr)) {}
    OwnedMsgPtr(const OwnedMsgPtr&) = delete;
    OwnedMsgPtr& operator=(const OwnedMsgPtr&) = delete;
    OwnedMsgPtr& operator=(OwnedMsgPtr&&) = delete;
    ~OwnedMsgPtr() {
      if (GPR_UNLIKELY(p != nullptr)) {
        delete p;
      }
    }
    MessageHandle Take() {
      return MessageHandle(std::exchange(p, nullptr), Arena::PooledDeleter());
    }
  };

  template <bool kIsClient>
  GPR_ATTRIBUTE_NOINLINE void SpawnStreamRecvPump(
      uint32_t id,
      std::conditional_t<kIsClient, CallHandler, CallInitiator> endpoint,
      PumpRefPtr<std::conditional_t<kIsClient, ClientCallCold, ServerCallCold>>
          pump) {
    using EndpointT = std::conditional_t<kIsClient, CallHandler, CallInitiator>;
    using ColdT = std::conditional_t<kIsClient, ClientCallCold, ServerCallCold>;
    struct StreamRecvPump {
      RefCountedPtr<H2RustCore> core;
      uint32_t id;
      EndpointT ep;
      PumpRefPtr<ColdT> state;
      using PushProm = decltype(std::declval<EndpointT&>().PushMessage(
          std::declval<MessageHandle>()));
      std::optional<PushProm> push;
      uint32_t active_defer_bytes = 0;
      bool init_pushed = !kIsClient;

      void AddDeferredCredit(uint32_t bytes) {
        const uint32_t cur = state->pump_pending_credit.fetch_add(
                                 bytes, std::memory_order_relaxed) +
                             bytes;
        const uint32_t thresh = std::min<uint32_t>(
            16384u,
            core->local_init_stream_window_.load(std::memory_order_relaxed) >>
                3);
        if (cur >= thresh) {
          FlushCredit(/*force=*/true);
        }
      }

      void FlushCredit(bool force) {
        const uint32_t cur =
            state->pump_pending_credit.load(std::memory_order_relaxed);
        if (GPR_UNLIKELY(cur > 0)) {
          const uint32_t thresh = std::min<uint32_t>(
              16384u,
              core->local_init_stream_window_.load(std::memory_order_relaxed) >>
                  3);
          if (force || cur >= thresh) {
            const uint32_t bytes = state->pump_pending_credit.exchange(
                0, std::memory_order_acq_rel);
            if (GPR_LIKELY(bytes > 0)) {
              core->CreditStreamConsumed(id, bytes);
            }
          }
        }
      }

      void MaybeWakeupOnDrain() {
        if (GPR_UNLIKELY(state->fc_wakeup_on_drain.load(
                             std::memory_order_seq_cst) != 0)) {
          if (state->fc_wakeup_on_drain.exchange(
                  0, std::memory_order_acq_rel) != 0) {
            core->OnStreamMailboxDrained(id);
          }
        }
      }

      void CancelEndpoint() {
        if constexpr (kIsClient) {
          ep.PushServerTrailingMetadata(
              MakeErrorTrailers(absl::CancelledError(), true));
        } else {
          ep.Cancel();
        }
      }

      GPR_ATTRIBUTE_NOINLINE Poll<Empty> PollSlowPath() {
        auto arm = [&]() { state->ArmWakerWhenUnwakeable(ep.party()); };
        for (;;) {
          if (GPR_UNLIKELY(push.has_value())) {
            auto r = (*push)();
            if (r.pending()) return Pending{};
            push.reset();
            if (GPR_UNLIKELY(active_defer_bytes > 0)) {
              AddDeferredCredit(active_defer_bytes);
              active_defer_bytes = 0;
            }
            if (GPR_UNLIKELY(!IsStatusOk(r.value()))) {
              FlushCredit(/*force=*/true);
              CancelEndpoint();
              return Empty{};
            }
          }
          typename ColdT::SlowDequeueResult step;
          if constexpr (kIsClient) {
            state->TryDequeueSlow(arm, init_pushed, step);
            if (GPR_UNLIKELY(step.kind == ColdT::SlowKind::kInitMd)) {
              ServerMetadataHandle md =
                  step.fast_init_md.kind != FastServerMd::Kind::kNone
                      ? MaterializeFastServerMd(ep.arena(), step.fast_init_md,
                                                &core->peer_string_)
                      : std::move(step.init_md);
              if (GPR_UNLIKELY(!IsStatusOk(
                      ep.PushServerInitialMetadata(std::move(md))))) {
                FlushCredit(/*force=*/true);
                state->ClearWakerFromSlow();
                CancelEndpoint();
                return Empty{};
              }
              continue;
            }
          } else {
            state->TryDequeueSlow(arm, step);
          }
          if (GPR_LIKELY(step.kind == ColdT::SlowKind::kMessage)) {
            auto p = ep.PushMessage(step.msg.Materialize());
            auto r = p();
            if (GPR_LIKELY(r.ready())) {
              if (GPR_UNLIKELY(step.defer_bytes > 0)) {
                AddDeferredCredit(step.defer_bytes);
              }
              if (GPR_UNLIKELY(!IsStatusOk(r.value()))) {
                FlushCredit(/*force=*/true);
                state->ClearWakerFromSlow();
                CancelEndpoint();
                return Empty{};
              }
              if (GPR_LIKELY(step.waker_armed)) {
                bool need_drain_wakeup = false;
                const bool published = [&]() {
                  if constexpr (kIsClient) {
                    return state->TryPublishWaitingAfterSlowMsg(
                        arm, init_pushed, &need_drain_wakeup);
                  } else {
                    return state->TryPublishWaitingAfterSlowMsg(
                        arm, &need_drain_wakeup);
                  }
                }();
                if (published) {
                  if (GPR_UNLIKELY(need_drain_wakeup)) {
                    MaybeWakeupOnDrain();
                  }
                  return Pending{};
                }
              }
              continue;
            }
            FlushCredit(/*force=*/true);
            push.emplace(std::move(p));
            active_defer_bytes = step.defer_bytes;
            return Pending{};
          }
          if (step.kind == ColdT::SlowKind::kWaiting) {
            if (GPR_UNLIKELY(step.need_drain_wakeup)) {
              MaybeWakeupOnDrain();
            }
            return Pending{};
          }
          if constexpr (kIsClient) {
            if (step.kind == ColdT::SlowKind::kTrailers) {
              FlushCredit(/*force=*/true);
              ServerMetadataHandle md =
                  step.fast_trail
                      ? MaterializeFastServerMd(
                            ep.arena(),
                            FastServerMd{FastServerMd::Kind::kTrailOk,
                                         std::nullopt},
                            nullptr)
                      : std::move(step.trailing_md);
              ep.PushServerTrailingMetadata(std::move(md));
            }
          } else {
            if (step.kind == ColdT::SlowKind::kFinish) {
              FlushCredit(/*force=*/true);
              ep.FinishSends();
            }
          }
          return Empty{};
        }
      }

      Poll<Empty> operator()() {
        auto arm = [&]() { state->ArmWakerWhenUnwakeable(ep.party()); };
        if (push.has_value()) {
          auto r = (*push)();
          if (GPR_UNLIKELY(r.pending())) return Pending{};
          push.reset();
          if (GPR_UNLIKELY(active_defer_bytes > 0)) {
            AddDeferredCredit(active_defer_bytes);
            active_defer_bytes = 0;
          }
          if (GPR_UNLIKELY(!IsStatusOk(r.value()))) {
            FlushCredit(/*force=*/true);
            state->ClearWakerFromSlow();
            CancelEndpoint();
            return Empty{};
          }
          if (state->TryReenterWaitingAfterPendingPush(arm)) {
            MaybeWakeupOnDrain();
            return Pending{};
          }
          return PollSlowPath();
        }
        MessageHandle msg;
        uint32_t defer_bytes = 0;
        auto consume_fast0 = [&](uint8_t fast0_len, uint8_t fast0_cmp,
                                 uint32_t db, const uint8_t* fast0_bytes) {
          defer_bytes = db;
          msg = Arena::MakePooledForOverwrite<Message>();
          if (GPR_UNLIKELY(fast0_len > 0)) {
            grpc_slice s;
            s.refcount = nullptr;
            s.data.inlined.length = fast0_len;
            CopySmallBounded(s.data.inlined.bytes, fast0_bytes, fast0_len);
            grpc_slice_buffer* sb = msg->payload()->c_slice_buffer();
            sb->slices[0] = s;
            sb->count = 1;
            sb->length = fast0_len;
          }
          if (GPR_UNLIKELY(fast0_cmp != 0)) {
            msg->mutable_flags() = GRPC_WRITE_INTERNAL_COMPRESS;
          }
        };
        const SpscFastStatus fs = [&]() {
          if constexpr (kIsClient) {
            return state->TryPollFast0(init_pushed, consume_fast0);
          } else {
            return state->TryPollFast0(consume_fast0);
          }
        }();
        if (GPR_LIKELY(fs == SpscFastStatus::kConsumedFast0)) {
          auto p = ep.PushMessage(std::move(msg));
          auto r = p();
          if (GPR_LIKELY(r.ready())) {
            if (GPR_UNLIKELY(defer_bytes > 0)) {
              AddDeferredCredit(defer_bytes);
            }
            if (GPR_UNLIKELY(!IsStatusOk(r.value()))) {
              FlushCredit(/*force=*/true);
              state->ClearWakerFromSlow();
              CancelEndpoint();
              return Empty{};
            }
            if (GPR_LIKELY(state->TryTransitionFast0ToWaiting(arm))) {
              MaybeWakeupOnDrain();
              return Pending{};
            }
            return PollSlowPath();
          }
          FlushCredit(/*force=*/true);
          push.emplace(std::move(p));
          active_defer_bytes = defer_bytes;
          return Pending{};
        }
        if (GPR_LIKELY(fs == SpscFastStatus::kWaiting)) {
          return Pending{};
        }
        return PollSlowPath();
      }
    };
    Party* party = endpoint.party();
    party->Spawn(kIsClient ? "h2rust_c_rx" : "h2rust_s_rx",
                 StreamRecvPump{Ref(), id, std::move(endpoint), std::move(pump),
                                std::nullopt, 0, !kIsClient},
                 [](Empty) {});
  }

  void SpawnServerRecvPump(uint32_t sid, CallInitiator initiator,
                           PumpRefPtr<ServerCallCold> pump) {
    SpawnStreamRecvPump<false>(sid, std::move(initiator), std::move(pump));
  }

  void SpawnClientRecvPump(uint32_t call_id, CallHandler handler,
                           PumpRefPtr<ClientCallCold> pump) {
    SpawnStreamRecvPump<true>(call_id, std::move(handler), std::move(pump));
  }

  GPR_ATTRIBUTE_NOINLINE void SpawnServerOutboundWithPump(
      uint32_t sid, CallInitiator initiator, UnstartedCallHandler handler,
      PumpRefPtr<ServerCallCold> pump);

  void SpawnServerOutbound(uint32_t sid, CallInitiator initiator,
                           UnstartedCallHandler handler, Message* unary_msg_raw,
                           bool eos);

  FastServerMd TryMatchFastServerMdLocked(const uint8_t* data, size_t len,
                                          bool is_trailers) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    if (GPR_LIKELY(hpack_decode_fast_ok_ &&
                   hpack_parser_.buffered_bytes() == 0 && len > 0 &&
                   len <= kMaxFastHpackBytes)) {
      const uint8_t key_len =
          static_cast<uint8_t>(len | (is_trailers ? 0x80u : 0u));
      const uint8_t b0 = data[0];
      for (size_t idx = 0; idx < hpack_decode_fast_.size(); ++idx) {
        const auto& entry = hpack_decode_fast_[idx];
        if (entry.epoch == hpack_decode_epoch_ && entry.len_key == key_len &&
            entry.bytes[0] == b0 &&
            (len == 1 ||
             std::memcmp(entry.bytes + 1, data + 1, len - 1) == 0)) {
          if (entry.fast_kind != FastServerMd::Kind::kNone) {
            return FastServerMd{entry.fast_kind,
                                entry.fast_has_accept_encoding
                                    ? std::optional<CompressionAlgorithmSet>(
                                          entry.accept_encoding)
                                    : std::nullopt};
          }
          return FastServerMd{};
        }
      }
    }
    return FastServerMd{};
  }

  static bool IsHpackStreamError(const absl::Status& st) {
    intptr_t stream_id = 0;
    return grpc_error_get_int(st, StatusIntProperty::kStreamId, &stream_id);
  }

  GPR_ATTRIBUTE_NOINLINE void FailClientStreamOnHpackErrorLocked(
      uint32_t call_id, const absl::Status& st, bool in_rust_cb,
      PostLockWork& post) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_NOINLINE void RefreshMemoryPressureLocked()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  void UpdateMaxConcurrentStreamsFromStreamQuotaLocked(uint8_t& has_effects,
                                                       size_t& out_len)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    if (stream_quota_ == nullptr || closed_) return;
    const uint32_t open_streams = static_cast<uint32_t>(server_calls_.size());
    const uint32_t quota_mcs =
        stream_quota_->GetConnectionMaxConcurrentRequests(open_streams);
    const uint32_t target_mcs = std::min(quota_mcs, configured_local_mcs_);
    if (GPR_UNLIKELY(target_mcs != last_local_mcs_)) {
      last_local_mcs_ = target_mcs;
      H2RustSetLocalMcs(handle_, target_mcs);
      if (h2rust_flush(handle_) != 0) {
        has_effects = 1;
      }
      out_len = h2rust_output_len(handle_);
    }
  }

  void MaybeMaintainReclaimersLocked() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    if (closed_ || !memory_owner_.is_valid()) return;
    const bool is_empty =
        is_client_ ? client_calls_.empty() : server_calls_.empty();
    if (GPR_UNLIKELY(!destructive_reclaimer_registered_ && !is_empty)) {
      PostDestructiveReclaimerLocked();
    } else if (GPR_UNLIKELY(!benign_reclaimer_registered_ && is_empty)) {
      PostBenignReclaimerLocked();
    }
  }

  GPR_ATTRIBUTE_NOINLINE void PostBenignReclaimerLocked()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_NOINLINE void PostDestructiveReclaimerLocked()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_NOINLINE void RunBenignReclaimer(ReclamationSweep sweep);

  GPR_ATTRIBUTE_NOINLINE void RunDestructiveReclaimer(ReclamationSweep sweep);

  GPR_ATTRIBUTE_NOINLINE void WriteSecurityFrame(SliceBuffer data);

  GPR_ATTRIBUTE_NOINLINE void FinishTarpittedServerTrailers(
      uint32_t sid, ServerMetadataHandle md, bool is_to);

  GPR_ATTRIBUTE_NOINLINE void FailServerStreamOnHpackErrorLocked(
      uint32_t sid, bool in_rust_cb) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  GPR_ATTRIBUTE_NOINLINE absl::Status DecodeHeadersSlowLocked(
      uint32_t sid, const uint8_t* data, size_t len, bool eos, bool is_trailers,
      grpc_metadata_batch* out, CallTracer* call_tracer)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  absl::Status DecodeHeadersLocked(uint32_t sid, const uint8_t* data,
                                   size_t len, bool eos, bool is_trailers,
                                   grpc_metadata_batch* out,
                                   CallTracer* call_tracer = nullptr)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    if (GPR_LIKELY(hpack_decode_fast_ok_ && max_header_list_size_soft_ >= 512 &&
                   hpack_parser_.buffered_bytes() == 0)) {
      if (len == 0) {
        if (is_trailers) {
          if (out != nullptr) {
            out->Set(GrpcStatusFromWire(), true);
          }
          return absl::OkStatus();
        }
      } else if (GPR_LIKELY(len <= kMaxFastHpackBytes)) {
        const uint8_t key_len =
            static_cast<uint8_t>(len | (is_trailers ? 0x80u : 0u));
        const uint8_t b0 = data[0];
        for (size_t idx = 0; idx < hpack_decode_fast_.size(); ++idx) {
          const auto& entry = hpack_decode_fast_[idx];
          if (entry.epoch == hpack_decode_epoch_ && entry.len_key == key_len &&
              entry.bytes[0] == b0 &&
              (len == 1 ||
               std::memcmp(entry.bytes + 1, data + 1, len - 1) == 0)) {
            if (out != nullptr) {
              if (GPR_UNLIKELY(is_client_ && (is_trailers || eos))) {
                out->Set(GrpcStatusFromWire(), true);
              }
              if (GPR_LIKELY(entry.use_typed != 0)) {
                const uint16_t mask = entry.typed_mask;
                if (mask & kTypedGrpcStatus) {
                  out->Set(GrpcStatusMetadata(),
                           static_cast<grpc_status_code>(entry.grpc_status));
                }
                if (mask & kTypedHttpStatus) {
                  out->Set(HttpStatusMetadata(),
                           static_cast<uint32_t>(entry.http_status));
                }
                if (mask & kTypedContentType) {
                  out->Set(ContentTypeMetadata(),
                           static_cast<ContentTypeMetadata::ValueType>(
                               entry.content_type));
                }
                if (mask & kTypedAcceptEncoding) {
                  out->Set(GrpcAcceptEncodingMetadata(), entry.accept_encoding);
                }
                if (mask &
                    (kTypedHttpMethod | kTypedHttpScheme | kTypedTe |
                     kTypedHttpPath | kTypedHttpAuthority | kTypedUserAgent)) {
                  if (mask & kTypedHttpMethod) {
                    out->Set(HttpMethodMetadata(),
                             static_cast<HttpMethodMetadata::ValueType>(
                                 entry.http_method));
                  }
                  if (mask & kTypedHttpScheme) {
                    out->Set(HttpSchemeMetadata(),
                             static_cast<HttpSchemeMetadata::ValueType>(
                                 entry.http_scheme));
                  }
                  if (mask & kTypedTe) {
                    out->Set(TeMetadata(),
                             static_cast<TeMetadata::ValueType>(entry.te));
                  }
                  if (mask & kTypedHttpPath) {
                    out->Set(HttpPathMetadata(), Slice(*entry.http_path));
                  }
                  if (mask & kTypedHttpAuthority) {
                    out->Set(HttpAuthorityMetadata(),
                             Slice(*entry.http_authority));
                  }
                  if (mask & kTypedUserAgent) {
                    out->Set(UserAgentMetadata(), Slice(*entry.user_agent));
                  }
                }
                if (GPR_UNLIKELY(entry.fallback_len > 0)) {
                  const auto& cold = hpack_decode_cold_[idx];
                  for (uint8_t i = 0; i < entry.fallback_len; ++i) {
                    out->Set(cold.fallback_mementos[i]->md);
                  }
                }
              } else {
                const auto& cold = hpack_decode_cold_[idx];
                for (size_t i = 0; i < len; ++i) {
                  out->Set(cold.mementos[i]->md);
                }
              }
            }
            return absl::OkStatus();
          }
        }
      }
    }
    return DecodeHeadersSlowLocked(sid, data, len, eos, is_trailers, out,
                                   call_tracer);
  }

  ClientCallState* FindClientByCallId(uint32_t call_id)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    return client_calls_.FindByCallId(call_id);
  }

  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION void MaybeScheduleIdleDisconnectLocked()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    if (GPR_UNLIKELY(close_when_idle_ && !idle_disconnect_scheduled_ &&
                     client_calls_.empty() && !closed_)) {
      ScheduleIdleDisconnectLocked();
    }
  }

  void EraseClientByCallId(uint32_t call_id)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    if (ClientCallState* cs = FindClientByCallId(call_id); cs != nullptr) {
      ReleaseCallRecvBytesLocked(cs->cold);
    }
    client_calls_.EraseByCallId(call_id);
    MaybeScheduleIdleDisconnectLocked();
  }

  GPR_ATTRIBUTE_NOINLINE void DeliverServerStartSlow(
      uint32_t sid, CallInitiator initiator, UnstartedCallHandler handler,
      InlineRawMsgVec& msgs, bool eos);

  void DeliverServerStart(uint32_t sid, CallInitiator initiator,
                          UnstartedCallHandler handler, InlineRawMsgVec& msgs,
                          bool eos);

  template <typename TrailT>
  H2RUST_COLD_NOINLINE void DeliverFastClientUnaryRefPeer(
      Party* party, CallHandler handler, FastServerMd fast_init_md,
      Message* msg_ptr) {
    auto factory = [h = std::move(handler), peer = peer_string_.Ref(),
                    umsg = OwnedMsgPtr(msg_ptr),
                    fi = fast_init_md]() mutable -> TrailT {
      Arena* arena = h.arena();
      H2RustClientUnaryMdPair* md_pair = nullptr;
      if (GPR_LIKELY(arena != nullptr)) {
        md_pair = arena->ManagedNew<H2RustClientUnaryMdPair>();
        FillFastServerInitMdMovePeer(md_pair->init, fi, std::move(peer));
        if (GPR_UNLIKELY(
                !IsStatusOk(h.PushServerInitialMetadata(ServerMetadataHandle(
                    &md_pair->init, Arena::PooledDeleter(nullptr)))))) {
          return TrailT::MakeCancelledDone(std::move(h));
        }
      } else if (GPR_UNLIKELY(!IsStatusOk(
                     h.PushServerInitialMetadata(MaterializeFastServerInitMd(
                         nullptr, fi, std::move(peer)))))) {
        return TrailT::MakeCancelledDone(std::move(h));
      }
      auto push = h.PushMessage(umsg.Take());
      return TrailT(std::move(h), md_pair, std::move(push));
    };
    party->Spawn("h2rust_c_u", std::move(factory), [](Empty) {});
  }

  void DeliverFastClientUnary(CallHandler handler, FastServerMd fast_init_md,
                              RawMsg& raw_msg);

  void DeliverClientBatch(CallHandler handler, bool ever_spawned_recv,
                          ServerMetadataHandle init_md,
                          FastServerMd fast_init_md, InlineRawMsgVec& msgs,
                          ServerMetadataHandle trailing_md, bool fast_trail_ok);

  GPR_ATTRIBUTE_NOINLINE void DeliverClientBatchSlow(
      CallHandler handler, bool ever_spawned_recv, ServerMetadataHandle init_md,
      FastServerMd fast_init_md, InlineRawMsgVec& msgs,
      ServerMetadataHandle trailing_md, bool fast_trail_ok);

  PendingClientDelivery& GetOrCreatePendingClientDeliveryLocked(
      ClientCallState& cs) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  void MigrateClientPendingToFcLocked(ClientCallState& cs, PostLockWork& post)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  void MigrateServerPendingToFcLocked(ServerCallState& ss, PostLockWork& post)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  H2RUST_NOINLINE void HandleDataOrHeaderEventLocked(const H2RustEvent& ev,
                                                     bool on_read_loop,
                                                     bool in_rust_cb,
                                                     PostLockWork& post)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  H2RUST_NOINLINE void DrainEventsLocked(PostLockWork& post)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  template <bool kIsClient>
  H2RUST_COLD_NOINLINE void SpawnStreamOutbound(
      uint32_t id,
      std::conditional_t<kIsClient, CallHandler, CallInitiator> endpoint) {
    using EndpointT = std::conditional_t<kIsClient, CallHandler, CallInitiator>;
    using CallStateT =
        std::conditional_t<kIsClient, ClientCallState, ServerCallState>;
    using PullProm = decltype(std::declval<EndpointT&>().PullMessage());
    using NextMsg = std::decay_t<decltype(std::declval<PullProm&>()().value())>;
    using PullTrailProm =
        decltype(std::declval<CallInitiator&>().PullServerTrailingMetadata());
    struct EmptyTrail {};
    static_assert(alignof(CallStateT) >= 2);

    struct StreamOutboundCold {
      CallStateT* slot = nullptr;
      MessageHandle pending_msg;
      std::shared_ptr<SendGate> gate;
      std::vector<MessageHandle> extra_msgs;
      size_t total_sent_bytes = 0;
      std::conditional_t<kIsClient, EmptyTrail, std::optional<PullTrailProm>>
          pull_trail;
    };
    static_assert(alignof(StreamOutboundCold) >= 2);

    // Dedicated steady-state streaming outbound participant (client & server).
    // Packs hot transport/slot pointers + 64 B inline PullProm into exact 96 B
    // (120 B = 2-cache-line ParticipantImpl including started_), avoiding cold
    // pointer chases and cross-core prefetch RFO on every steady-state message.
    struct StreamOutbound {
      enum : uint8_t {
        kHasPull = 1u << 0,
        kSlow = 1u << 1,
        kMsgsDone = 1u << 2,
      };

      RefCountedPtr<H2RustCore> self;
      EndpointT ep;
      // bit 0 == 0 => CallStateT*, bit 0 == 1 => StreamOutboundCold*
      uintptr_t slot_or_cold;
      uint32_t id;
      uint8_t flags = 0;
      union PullSlot {
        PullSlot() {}
        ~PullSlot() {}
        PullProm pull;
      } pull_slot;

      StreamOutbound(RefCountedPtr<H2RustCore> s, EndpointT e, CallStateT* st,
                     uint32_t i) noexcept
          : self(std::move(s)),
            ep(std::move(e)),
            slot_or_cold(reinterpret_cast<uintptr_t>(st)),
            id(i) {}

      StreamOutbound(StreamOutbound&& o) noexcept
          : self(std::move(o.self)),
            ep(std::move(o.ep)),
            slot_or_cold(std::exchange(o.slot_or_cold, 0)),
            id(o.id),
            flags(std::exchange(o.flags, 0)) {
        GRPC_DCHECK_EQ(flags, 0);
      }

      StreamOutbound(const StreamOutbound&) = delete;
      StreamOutbound& operator=(const StreamOutbound&) = delete;
      StreamOutbound& operator=(StreamOutbound&&) = delete;

      H2RUST_COLD_NOINLINE void DestroyNonEmpty() {
        if ((flags & kHasPull) != 0) {
          pull_slot.pull.~PullProm();
          flags &= ~kHasPull;
        }
        if ((slot_or_cold & uintptr_t{1}) != 0) {
          delete ColdPtr();
          slot_or_cold = 0;
        }
      }

      ~StreamOutbound() {
        if (GPR_UNLIKELY(((flags & kHasPull) != 0) ||
                         ((slot_or_cold & uintptr_t{1}) != 0))) {
          DestroyNonEmpty();
        }
      }

      StreamOutboundCold* ColdPtr() const {
        return reinterpret_cast<StreamOutboundCold*>(slot_or_cold &
                                                     ~uintptr_t{1});
      }

      H2RUST_COLD_NOINLINE StreamOutboundCold* EnsureCold() {
        if ((slot_or_cold & uintptr_t{1}) != 0) return ColdPtr();
        auto* c = new StreamOutboundCold();
        c->slot = reinterpret_cast<CallStateT*>(slot_or_cold);
        slot_or_cold = reinterpret_cast<uintptr_t>(c) | uintptr_t{1};
        flags |= kSlow;
        return c;
      }

      H2RUST_COLD_NOINLINE bool CheckBackpressure(StreamOutboundCold* c) {
        MutexLock lock(c->gate->mu);
        if (!c->gate->closed.load(std::memory_order_acquire) &&
            c->gate->buffered.load(std::memory_order_acquire) >
                kSendHighWaterBytes) {
          c->gate->waker = ep.party()->MakeNonOwningWaker();
          return true;
        }
        return false;
      }

      H2RUST_COLD_NOINLINE void PushExtraMsg(StreamOutboundCold* c,
                                             MessageHandle msg) {
        if (c->total_sent_bytes == 0 && c->pending_msg != nullptr) {
          c->total_sent_bytes =
              kGrpcLpmHeaderSize + c->pending_msg->payload()->Length();
        }
        c->total_sent_bytes += kGrpcLpmHeaderSize + msg->payload()->Length();
        c->extra_msgs.push_back(std::move(msg));
      }

      H2RUST_COLD_NOINLINE Poll<Empty> HandleEnd(bool ok_val) {
        if constexpr (kIsClient) {
          MsgBatch empty_msgs;
          self->SubmitClientSendBatch(id, empty_msgs, nullptr,
                                      /*finish=*/ok_val, /*cancel=*/!ok_val);
          if (!ok_val) {
            ep.PushServerTrailingMetadata(
                MakeErrorTrailers(absl::CancelledError(), true));
          } else if (id != 0) {
            H2RustCore::WatchClientCancelAfterFinish(std::move(self),
                                                     std::move(ep), id);
          }
          return Empty{};
        } else {
          (void)ok_val;
          flags |= kMsgsDone;
          PullTrailProm pt(ep.PullServerTrailingMetadata());
          auto rt = pt();
          if (GPR_LIKELY(rt.ready())) {
            MsgBatch empty_msgs;
            std::optional<ServerMetadataHandle> opt_trail(
                std::move(rt.value()));
            self->SubmitServerBatch(id, std::nullopt, empty_msgs,
                                    std::move(opt_trail), nullptr);
            return Empty{};
          }
          StreamOutboundCold* c = EnsureCold();
          c->pull_trail.emplace(std::move(pt));
          return Pending{};
        }
      }

      H2RUST_COLD_NOINLINE Poll<Empty> HandleColdLoop(StreamOutboundCold* c,
                                                      bool skip_fast_try) {
        if (c->gate != nullptr &&
            !c->gate->closed.load(std::memory_order_acquire) &&
            c->gate->buffered.load(std::memory_order_acquire) >
                kSendHighWaterBytes) {
          if (CheckBackpressure(c)) return Pending{};
        }

        bool finished = false;
        bool cancelled = false;
        while (kIsClient || (flags & kMsgsDone) == 0) {
          if ((flags & kHasPull) == 0) {
            new (&pull_slot.pull) PullProm(ep.PullMessage());
            flags |= kHasPull;
          }
          auto r = pull_slot.pull();
          if (r.pending()) break;
          MessageHandle msg;
          bool got_msg = false;
          bool ok_val = false;
          {
            auto next = std::move(r.value());
            pull_slot.pull.~PullProm();
            flags &= ~kHasPull;
            if (next.ok() && next.has_value()) {
              msg = next.TakeValue();
              got_msg = true;
            } else {
              ok_val = next.ok();
            }
          }
          if (!got_msg) {
            if constexpr (kIsClient) {
              finished = ok_val;
              cancelled = !ok_val;
            } else {
              flags |= kMsgsDone;
            }
            break;
          }
          if (c->pending_msg == nullptr && c->extra_msgs.empty()) {
            c->pending_msg = std::move(msg);
          } else {
            PushExtraMsg(c, std::move(msg));
          }
        }

        ServerMetadataHandle trailing_md;
        if constexpr (!kIsClient) {
          if ((flags & kMsgsDone) != 0) {
            if (!c->pull_trail.has_value()) {
              c->pull_trail.emplace(ep.PullServerTrailingMetadata());
            }
            auto rt = (*c->pull_trail)();
            if (rt.ready()) {
              trailing_md = std::move(rt.value());
              c->pull_trail.reset();
            }
          }
        }

        const bool stream_active =
            kIsClient ? (!finished && !cancelled)
                      : ((flags & kMsgsDone) == 0 && trailing_md == nullptr);
        if (!skip_fast_try && stream_active && c->pending_msg != nullptr &&
            c->extra_msgs.empty() && c->gate == nullptr) {
          if (self->TrySubmitStreamMsgDirect<kIsClient>(id, c->pending_msg,
                                                        c->slot)) {
            c->pending_msg.reset();
            if ((flags & kHasPull) != 0) {
              CallStateT* orig_slot = c->slot;
              delete c;
              slot_or_cold = reinterpret_cast<uintptr_t>(orig_slot);
              flags &= ~kSlow;
            }
            return Pending{};
          }
        }

        MsgBatch msgs;
        if (c->pending_msg != nullptr) {
          msgs.first = std::move(c->pending_msg);
        }
        if (!c->extra_msgs.empty()) {
          msgs.rest = std::move(c->extra_msgs);
          c->extra_msgs.clear();
        }
        if constexpr (kIsClient) {
          if (!msgs.empty() || finished || cancelled) {
            if (msgs.rest.empty() && msgs.first != nullptr &&
                c->total_sent_bytes < kSendGateAllocThresholdBytes) {
              c->total_sent_bytes +=
                  kGrpcLpmHeaderSize + msgs.first->payload()->Length();
            }
            std::shared_ptr<SendGate> gate_to_attach;
            if (!finished && !cancelled && c->gate == nullptr) {
              c->gate = std::make_shared<SendGate>();
              gate_to_attach = c->gate;
            }
            self->SubmitClientSendBatch(id, msgs, std::move(gate_to_attach),
                                        finished, cancelled);
          }
          if (finished || cancelled) {
            if (cancelled) {
              ep.PushServerTrailingMetadata(
                  MakeErrorTrailers(absl::CancelledError(), true));
            } else if (id != 0) {
              H2RustCore::WatchClientCancelAfterFinish(std::move(self),
                                                       std::move(ep), id);
            }
            return Empty{};
          }
          if (c->gate == nullptr && c->extra_msgs.empty() &&
              c->pending_msg == nullptr && (flags & kHasPull) != 0) {
            CallStateT* orig_slot = c->slot;
            delete c;
            slot_or_cold = reinterpret_cast<uintptr_t>(orig_slot);
            flags &= ~kSlow;
          }
          return Pending{};
        } else {
          if (!msgs.empty() || trailing_md != nullptr) {
            std::shared_ptr<SendGate> gate_to_attach;
            if (trailing_md == nullptr) {
              if (msgs.rest.empty() && msgs.first != nullptr &&
                  c->total_sent_bytes < kSendGateAllocThresholdBytes) {
                c->total_sent_bytes +=
                    kGrpcLpmHeaderSize + msgs.first->payload()->Length();
              }
              if (c->gate == nullptr &&
                  (skip_fast_try ||
                   c->total_sent_bytes >= kSendGateAllocThresholdBytes)) {
                c->gate = std::make_shared<SendGate>();
                gate_to_attach = c->gate;
              }
            }
            std::optional<ServerMetadataHandle> opt_trail;
            if (trailing_md != nullptr) opt_trail = std::move(trailing_md);
            self->SubmitServerBatch(id, std::nullopt, msgs,
                                    std::move(opt_trail),
                                    std::move(gate_to_attach));
          }
          if ((flags & kMsgsDone) != 0 && !c->pull_trail.has_value()) {
            return Empty{};
          }
          if ((flags & (kMsgsDone | kHasPull)) == kHasPull &&
              c->gate == nullptr && c->extra_msgs.empty() &&
              c->pending_msg == nullptr) {
            CallStateT* orig_slot = c->slot;
            delete c;
            slot_or_cold = reinterpret_cast<uintptr_t>(orig_slot);
            flags &= ~kSlow;
          }
          return Pending{};
        }
      }

      H2RUST_COLD_NOINLINE Poll<Empty> HandleSubmitFallback(MessageHandle msg) {
        StreamOutboundCold* c = EnsureCold();
        c->pending_msg = std::move(msg);
        return HandleColdLoop(c, /*skip_fast_try=*/true);
      }

      H2RUST_COLD_NOINLINE Poll<Empty> HandleBurstOrEnd(MessageHandle msg,
                                                        NextMsg next2) {
        pull_slot.pull.~PullProm();
        flags &= ~kHasPull;
        bool ok_val = false;
        bool has_val = false;
        MessageHandle msg2;
        {
          auto n = std::move(next2);
          ok_val = n.ok();
          has_val = n.has_value();
          if (ok_val && has_val) {
            msg2 = n.TakeValue();
          }
        }
        if (!ok_val || !has_val) {
          if constexpr (kIsClient) {
            MsgBatch msgs;
            msgs.first = std::move(msg);
            self->SubmitClientSendBatch(id, msgs, nullptr, /*finish=*/ok_val,
                                        /*cancel=*/!ok_val);
            if (!ok_val) {
              ep.PushServerTrailingMetadata(
                  MakeErrorTrailers(absl::CancelledError(), true));
            } else if (id != 0) {
              H2RustCore::WatchClientCancelAfterFinish(std::move(self),
                                                       std::move(ep), id);
            }
            return Empty{};
          } else {
            flags |= kMsgsDone;
            PullTrailProm pt(ep.PullServerTrailingMetadata());
            auto rt = pt();
            if (rt.ready()) {
              MsgBatch msgs;
              msgs.first = std::move(msg);
              std::optional<ServerMetadataHandle> opt_trail(
                  std::move(rt.value()));
              self->SubmitServerBatch(id, std::nullopt, msgs,
                                      std::move(opt_trail), nullptr);
              return Empty{};
            }
            StreamOutboundCold* c = EnsureCold();
            c->pending_msg = std::move(msg);
            c->pull_trail.emplace(std::move(pt));
            return HandleColdLoop(c, /*skip_fast_try=*/true);
          }
        }
        StreamOutboundCold* c = EnsureCold();
        c->pending_msg = std::move(msg);
        PushExtraMsg(c, std::move(msg2));
        return HandleColdLoop(c, /*skip_fast_try=*/true);
      }

      H2RUST_COLD_NOINLINE Poll<Empty> HandleColdOrInit() {
        if (GPR_UNLIKELY((flags & kSlow) != 0)) {
          return HandleColdLoop(ColdPtr(), /*skip_fast_try=*/false);
        }
        while (true) {
          new (&pull_slot.pull) PullProm(ep.PullMessage());
          flags |= kHasPull;
          auto r = pull_slot.pull();
          if (GPR_LIKELY(r.pending())) return Pending{};
          pull_slot.pull.~PullProm();
          flags &= ~kHasPull;
          if (!r.value().ok() || !r.value().has_value()) {
            const bool ok_val = r.value().ok();
            return HandleEnd(ok_val);
          }
          MessageHandle msg = [&]() {
            auto next = std::move(r.value());
            return next.TakeValue();
          }();
          if (!self->TrySubmitStreamMsgDirect<kIsClient>(
                  id, msg, reinterpret_cast<CallStateT*>(slot_or_cold))) {
            return HandleSubmitFallback(std::move(msg));
          }
        }
      }

      GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION Poll<Empty> operator()() {
        if (GPR_UNLIKELY(flags != kHasPull)) {
          return HandleColdOrInit();
        }
        auto r = pull_slot.pull();
        if (GPR_UNLIKELY(r.pending())) return Pending{};
        pull_slot.pull.~PullProm();
        flags = 0;
        if (GPR_UNLIKELY(!r.value().ok() || !r.value().has_value())) {
          const bool ok_val = r.value().ok();
          return HandleEnd(ok_val);
        }
        MessageHandle msg = [&]() {
          auto next = std::move(r.value());
          return next.TakeValue();
        }();
        // Re-arm PullMessage() while CallState/Party are still hot in L1
        // (before TrySubmitStreamMsgDirect / TLS / sendmsg evicts L1).
        new (&pull_slot.pull) PullProm(ep.PullMessage());
        flags = kHasPull;
        auto r2 = pull_slot.pull();
        if (GPR_LIKELY(r2.pending())) {
          if (GPR_LIKELY(self->TrySubmitStreamMsgDirect<kIsClient>(
                  id, msg, reinterpret_cast<CallStateT*>(slot_or_cold)))) {
            return Pending{};
          }
          return HandleSubmitFallback(std::move(msg));
        }
        return HandleBurstOrEnd(std::move(msg), std::move(r2.value()));
      }
    };
#if UINTPTR_MAX == UINT64_MAX
    static_assert(
        sizeof(StreamOutbound) == 96,
        "StreamOutbound must stay 96 B (120 B ParticipantImpl <= 2 CL)");
#endif

    struct StreamOutboundFactory {
      RefCountedPtr<H2RustCore> self;
      EndpointT ep;
      CallStateT* slot;
      uint32_t id;
      StreamOutbound operator()() {
        return StreamOutbound(std::move(self), std::move(ep), slot, id);
      }
    };
    static_assert(sizeof(StreamOutboundFactory) <= sizeof(StreamOutbound));

    Party* party = endpoint.party();
    CallStateT* fixed_slot = [&]() {
      if constexpr (kIsClient) {
        return ClientFixedSlotPtr(id);
      } else {
        return ServerFixedSlotPtr(id);
      }
    }();
    party->Spawn(
        kIsClient ? "h2rust_c_strm" : "h2rust_s_strm",
        StreamOutboundFactory{Ref(), std::move(endpoint), fixed_slot, id},
        [](Empty) {});
  }

  void SpawnClientStreamOutbound(CallHandler handler, uint32_t call_id) {
    SpawnStreamOutbound<true>(call_id, std::move(handler));
  }

  void SpawnServerStreamOutbound(uint32_t sid, CallInitiator initiator) {
    SpawnStreamOutbound<false>(sid, std::move(initiator));
  }

  H2RUST_COLD_NOINLINE int FinishSlowSmallStreamReadAndUnlock(
      const grpc_slice* s0, const uint8_t* ptr, size_t slen,
      const H2RustStreamMsg* msgs, size_t count, size_t from_idx,
      size_t consumed, std::shared_ptr<EventEngine::Endpoint>& next_ep,
      size_t& next_hint) ABSL_UNLOCK_FUNCTION(mu_);

  // Dedicated zero-cold-CL fast path for steady-state small streaming DATA
  // reads (1x1 and 64x16 up to 32 msgs / 448 B; 0% of unary/1MB/64x100).
  H2RUST_NOINLINE int ProcessSmallStreamRead(
      const grpc_slice* s0, const uint8_t* ptr, size_t slen,
      std::shared_ptr<EventEngine::Endpoint>& next_ep, size_t& next_hint,
      bool allow_early_rearm);

  H2RUST_COLD_NOINLINE void DeliverPumpWakersTimedInline(PendingPumpWake* items,
                                                         size_t n);

  const bool is_client_;
  const size_t message_size_parser_index_;

  // Immutable post-construction base pointers isolated on a dedicated
  // read-only cache line so cross-core pre-mutex prefetches never suffer RFO.
  alignas(64) H2RustHandle* handle_ro_ = nullptr;
  std::atomic<ClientCallState*> client_slots_ro_{nullptr};
  std::atomic<ServerCallState*> server_slots_ro_{nullptr};
  const std::atomic<uint32_t>* fast_pump_ready_ro_ = nullptr;
  channelz::SocketNode* channelz_socket_ro_ = nullptr;
  bool has_server_call_tracers_ro_ = false;
  bool is_tls_transport_ = false;

  // Dedicated single-owner I/O buffers (at most 1 read and 1 write in flight).
  alignas(64) grpc_event_engine::experimental::SliceBuffer ee_read_buf_;
  RefCountedPtr<H2RustCore> read_loop_self_;
  std::shared_ptr<EventEngine::Endpoint> offload_read_ep_;
  size_t offload_read_hint_ = kMinReadHintBytes;
  uint16_t deliver_sample_ctr_ = 0;
  std::atomic<uint8_t> deliver_offload_mode_{0};
  uint8_t deliver_slow_streak_ = 0;
  uint8_t deliver_fast_streak_ = 0;
  NoInlineGrowVec<PendingServerUnary> deliver_server_unaries_;
  NoInlineGrowVec<PendingClientUnary> deliver_client_unaries_;
  struct WriteDispatchClosure final : public EventEngine::Closure {
    H2RustCore* core = nullptr;
    void Run() override {
      ExecCtx exec_ctx;
      core->OnDeferredWriteDispatch();
    }
  };

  alignas(64) grpc_event_engine::experimental::SliceBuffer ee_write_buf_;
  RefCountedPtr<H2RustCore> write_loop_self_;
  EventEngine::Endpoint* offload_write_ep_ = nullptr;
  SmallWriteSliceBuf* small_write_buf_ = nullptr;
  bool write_used_small_buf_ = false;
  WriteDispatchClosure write_dispatch_closure_;

  // Main per-transport state mutex and hot per-RPC fields co-located on the
  // first cache lines (cold HPACK encoder/parser live at the tail).
  alignas(64) Mutex mu_;
  H2RustHandle* handle_ ABSL_GUARDED_BY(mu_) = nullptr;
  std::shared_ptr<EventEngine::Endpoint> ee_endpoint_ ABSL_GUARDED_BY(mu_);
  bool write_fast_coalesce_ok_ ABSL_GUARDED_BY(mu_) = false;
  bool write_coalesce_armed_ ABSL_GUARDED_BY(mu_) = false;
  uint8_t write_in_flight_ ABSL_GUARDED_BY(mu_) =
      0;  // 0=idle, 1=writing, 2=deferred
  bool closed_ ABSL_GUARDED_BY(mu_) = false;
  bool loops_spawned_ ABSL_GUARDED_BY(mu_) = false;
  bool peer_settings_received_ ABSL_GUARDED_BY(mu_) = false;
  bool force_flush_write_ ABSL_GUARDED_BY(mu_) = false;
  bool write_coalesce_timer_fired_ ABSL_GUARDED_BY(mu_) = false;
  bool hpack_decode_fast_ok_ ABSL_GUARDED_BY(mu_) = true;
  bool has_incomplete_server_starts_ ABSL_GUARDED_BY(mu_) = false;
  bool has_incomplete_client_deliveries_ ABSL_GUARDED_BY(mu_) = false;
  bool has_pending_write_buf_ ABSL_GUARDED_BY(mu_) = false;
  bool zc_mid_frame_ ABSL_GUARDED_BY(mu_) = false;
  uint8_t hpack_decode_cache_next_ ABSL_GUARDED_BY(mu_) = 0;
  uint8_t zc_chunk_step_ ABSL_GUARDED_BY(mu_) = 0;
  uint8_t dense_windows_ ABSL_GUARDED_BY(mu_) = 0;
  uint8_t coalesce_tier_ ABSL_GUARDED_BY(mu_) = 0;
  std::atomic<uint32_t> next_expected_call_id_{1};
  uint32_t flushes_in_window_ ABSL_GUARDED_BY(mu_) = 0;
  uint32_t unflushed_client_calls_ ABSL_GUARDED_BY(mu_) = 0;
  uint32_t write_fast_flush_calls_ ABSL_GUARDED_BY(mu_) = UINT32_MAX;
  uint32_t cur_window_peak_calls_ ABSL_GUARDED_BY(mu_) = 0;
  uint32_t prev_window_peak_calls_ ABSL_GUARDED_BY(mu_) = 0;
  uint32_t cur_flush_peak_active_ ABSL_GUARDED_BY(mu_) = 0;
  uint32_t cur_window_peak_active_ ABSL_GUARDED_BY(mu_) = 0;
  ClientCallTable client_calls_ ABSL_GUARDED_BY(mu_);
  ServerCallTable server_calls_ ABSL_GUARDED_BY(mu_);

  static constexpr size_t kMaxFastHpackBytes = 16;
  static constexpr uint16_t kTypedHttpStatus = 1u << 0;
  static constexpr uint16_t kTypedContentType = 1u << 1;
  static constexpr uint16_t kTypedGrpcStatus = 1u << 2;
  static constexpr uint16_t kTypedAcceptEncoding = 1u << 3;
  static constexpr uint16_t kTypedHttpMethod = 1u << 4;
  static constexpr uint16_t kTypedHttpScheme = 1u << 5;
  static constexpr uint16_t kTypedTe = 1u << 6;
  static constexpr uint16_t kTypedHttpPath = 1u << 7;
  static constexpr uint16_t kTypedHttpAuthority = 1u << 8;
  static constexpr uint16_t kTypedUserAgent = 1u << 9;

  static constexpr uint8_t kCliCacheMethod = 1u << 0;
  static constexpr uint8_t kCliCacheScheme = 1u << 1;
  static constexpr uint8_t kCliCacheTe = 1u << 2;
  static constexpr uint8_t kCliCacheContentType = 1u << 3;
  static constexpr uint8_t kCliCacheAcceptEncoding = 1u << 4;
  static constexpr uint8_t kCliCachePath = 1u << 5;
  static constexpr uint8_t kCliCacheAuthority = 1u << 6;
  static constexpr uint8_t kCliCacheUserAgent = 1u << 7;

  // Unified single-cache-line HPACK decode cache entry: key + fast server
  // match + all typed metadata fields and immortal static slice pointers fit
  // in 64 bytes (256 B total for 4 slots, zero second-CL miss on cache hit).
  struct alignas(64) HPackDecodeFastEntry {
    uint64_t epoch = 0;
    uint8_t bytes[kMaxFastHpackBytes] = {};
    // bits 0..6: len (1..kMaxFastHpackBytes); bit 7: is_trailers.
    uint8_t len_key = 0;
    uint8_t fallback_len = 0;
    uint8_t use_typed = 0;
    FastServerMd::Kind fast_kind = FastServerMd::Kind::kNone;
    uint16_t typed_mask = 0;
    uint16_t http_status = 0;
    uint8_t content_type = 0;
    uint8_t grpc_status = 0;
    uint8_t http_method = 0;
    uint8_t http_scheme = 0;
    uint8_t te = 0;
    uint8_t fast_has_accept_encoding = 0;
    CompressionAlgorithmSet accept_encoding;
    const grpc_slice* http_path = nullptr;
    const grpc_slice* http_authority = nullptr;
    const grpc_slice* user_agent = nullptr;
  };
  static_assert(sizeof(HPackDecodeFastEntry) == 64);

  struct HPackDecodeColdEntry {
    const HPackTable::Memento* fallback_mementos[kMaxFastHpackBytes] = {};
    const HPackTable::Memento* mementos[kMaxFastHpackBytes] = {};
  };

  struct ServerInitEncodeCache {
    bool valid = false;
    uint8_t len = 0;
    uint8_t bytes[kMaxFastHpackBytes] = {};
    std::optional<CompressionAlgorithmSet> accept_encoding;
  };

  // Single-cache-line client outbound init-metadata encode cache (owning Slices
  // live in cold tail `client_init_cache_own_`).
  struct alignas(64) ClientInitEncodeCacheHot {
    uint8_t valid = 0;
    uint8_t len = 0;
    uint8_t core_count = 0;
    uint8_t presence_mask = 0;
    uint8_t method = 0;
    uint8_t scheme = 0;
    uint8_t te = 0;
    uint8_t content_type = 0;
    CompressionAlgorithmSet accept_encoding;
    uint32_t path_len = 0;
    uint32_t auth_len = 0;
    uint32_t ua_len = 0;
    const uint8_t* path_ptr = nullptr;
    const uint8_t* auth_ptr = nullptr;
    const uint8_t* ua_ptr = nullptr;
    uint8_t bytes[kMaxFastHpackBytes] = {};
  };
  static_assert(sizeof(ClientInitEncodeCacheHot) == 64);

  struct ClientInitEncodeCacheOwn {
    std::optional<Slice> path;
    std::optional<Slice> authority;
    std::optional<Slice> user_agent;
  };

  ServerInitEncodeCache server_init_cache_ ABSL_GUARDED_BY(mu_);
  uint8_t server_trail_ok_cache_[kMaxFastHpackBytes] ABSL_GUARDED_BY(mu_) = {};
  uint8_t server_trail_ok_cache_len_ ABSL_GUARDED_BY(mu_) = 0;
  uint64_t hpack_decode_epoch_ ABSL_GUARDED_BY(mu_) = 1;
  ClientInitEncodeCacheHot client_init_cache_ ABSL_GUARDED_BY(mu_);
  std::array<HPackDecodeFastEntry, 4> hpack_decode_fast_ ABSL_GUARDED_BY(mu_);

  const grpc_slice* current_read_slice_ ABSL_GUARDED_BY(mu_) = nullptr;
  PostLockWork* active_post_ ABSL_GUARDED_BY(mu_) = nullptr;
  size_t read_hint_ ABSL_GUARDED_BY(mu_) = kMinReadHintBytes;
  std::atomic<uint32_t> local_init_stream_window_{kDefaultWindowSize};
  bool has_pending_disconnect_ ABSL_GUARDED_BY(mu_) = false;
  bool conn_write_backpressured_ ABSL_GUARDED_BY(mu_) = false;
  uint32_t local_init_conn_window_ ABSL_GUARDED_BY(mu_) = 16 * 1024 * 1024;
  uint32_t max_recv_msg_len_ = GRPC_DEFAULT_MAX_RECV_MESSAGE_LENGTH;
  uint64_t conn_recv_bytes_ ABSL_GUARDED_BY(mu_) = 0;
  uint64_t small_read_bdp_bytes_ ABSL_GUARDED_BY(mu_) = 0;
  uint8_t small_read_maint_ctr_ ABSL_GUARDED_BY(mu_) = 0;
  RefCountedPtr<ArenaFactory> arena_factory_;
  // Set once in SetCallDestination before server reads begin.
  RefCountedPtr<UnstartedCallDestination> call_destination_;
  std::shared_ptr<EventEngine> event_engine_;
  Slice peer_string_ = Slice::FromStaticString("unknown");
  Slice local_address_string_ = Slice::FromStaticString("unknown");
  NoInlineGrowVec<PendingServerUnary> pending_server_unaries_
      ABSL_GUARDED_BY(mu_);
  NoInlineGrowVec<PendingClientUnary> pending_client_unaries_
      ABSL_GUARDED_BY(mu_);
  std::deque<grpc_event_engine::experimental::SliceBuffer> pending_zc_frames_
      ABSL_GUARDED_BY(mu_);
  size_t pending_write_buf_len_ ABSL_GUARDED_BY(mu_) = 0;
  uint32_t sum_window_flush_active_ ABSL_GUARDED_BY(mu_) = 0;

  EventEngine::TaskHandle write_coalesce_timer_ ABSL_GUARDED_BY(mu_) =
      EventEngine::TaskHandle::kInvalid;
  uint64_t write_coalesce_timer_gen_ ABSL_GUARDED_BY(mu_) = 0;

  // Cold lifecycle, slow-path streaming, and HPACK codec state (rarely touched
  // in steady-state unary).
  SliceBuffer initial_read_buf_ ABSL_GUARDED_BY(mu_);
  absl::AnyInvocable<void(absl::StatusOr<uint32_t>)> on_receive_settings_;
  absl::AnyInvocable<void()> on_close_callback_;
  ConnectivityStateTracker state_tracker_ ABSL_GUARDED_BY(mu_);
  RefCountedPtr<Transport::StateWatcher> watcher_ ABSL_GUARDED_BY(mu_);
  uint32_t max_header_list_size_ = 16384;
  uint32_t max_header_list_size_soft_ = 8192;
  uint32_t acked_header_table_size_ ABSL_GUARDED_BY(mu_) = 4096;
  uint32_t acked_init_stream_window_ ABSL_GUARDED_BY(mu_) = 65535;
  uint32_t peer_max_concurrent_streams_ ABSL_GUARDED_BY(mu_) = 100;
  bool peer_allow_true_binary_ ABSL_GUARDED_BY(mu_) = false;
  bool read_done_ ABSL_GUARDED_BY(mu_) = false;
  absl::flat_hash_map<uint64_t, std::vector<grpc_closure*>> ping_waiters_
      ABSL_GUARDED_BY(mu_);
  std::vector<grpc_closure*> pending_ping_init_ ABSL_GUARDED_BY(mu_);
  std::vector<grpc_closure*> pending_ping_ack_ ABSL_GUARDED_BY(mu_);
  enum class KeepaliveState : uint8_t {
    kDisabled = 0,
    kWaiting = 1,
    kPinging = 2,
    kDying = 3,
  };
  Chttp2PingRatePolicy ping_rate_policy_ ABSL_GUARDED_BY(mu_);
  Chttp2PingAbusePolicy ping_abuse_policy_ ABSL_GUARDED_BY(mu_);
  Duration keepalive_time_ = Duration::Infinity();
  Duration keepalive_timeout_ = Duration::Infinity();
  Duration ping_timeout_ = Duration::Infinity();
  Timestamp keepalive_armed_at_ ABSL_GUARDED_BY(mu_) = Timestamp::InfPast();
  Timestamp last_read_time_ ABSL_GUARDED_BY(mu_) = Timestamp::InfPast();
  EventEngine::TaskHandle keepalive_timer_ ABSL_GUARDED_BY(mu_) =
      EventEngine::TaskHandle::kInvalid;
  uint64_t keepalive_timer_gen_ ABSL_GUARDED_BY(mu_) = 0;
  EventEngine::TaskHandle keepalive_watchdog_timer_ ABSL_GUARDED_BY(mu_) =
      EventEngine::TaskHandle::kInvalid;
  uint64_t keepalive_watchdog_gen_ ABSL_GUARDED_BY(mu_) = 0;
  EventEngine::TaskHandle ping_timeout_timer_ ABSL_GUARDED_BY(mu_) =
      EventEngine::TaskHandle::kInvalid;
  uint64_t ping_timeout_timer_gen_ ABSL_GUARDED_BY(mu_) = 0;
  EventEngine::TaskHandle delayed_ping_timer_ ABSL_GUARDED_BY(mu_) =
      EventEngine::TaskHandle::kInvalid;
  uint64_t delayed_ping_timer_gen_ ABSL_GUARDED_BY(mu_) = 0;
  size_t inflight_pings_ ABSL_GUARDED_BY(mu_) = 0;
  KeepaliveState keepalive_state_ ABSL_GUARDED_BY(mu_) =
      KeepaliveState::kDisabled;
  bool keepalive_permit_without_calls_ = false;
  bool keepalive_need_read_mark_ ABSL_GUARDED_BY(mu_) = false;
  bool keepalive_exact_read_ts_ ABSL_GUARDED_BY(mu_) = false;
  bool keepalive_read_seen_ ABSL_GUARDED_BY(mu_) = false;
  bool graceful_goaway_sent_ ABSL_GUARDED_BY(mu_) = false;
  bool ping_requested_ ABSL_GUARDED_BY(mu_) = false;
  bool ping_written_needs_timeout_ ABSL_GUARDED_BY(mu_) = false;
  bool ping_state_dirty_ ABSL_GUARDED_BY(mu_) = true;
  bool ping_sent_since_read_ ABSL_GUARDED_BY(mu_) = false;
  absl::Status transport_close_status_ ABSL_GUARDED_BY(mu_);
  absl::Status last_goaway_status_ ABSL_GUARDED_BY(mu_);
  std::array<EventEngine::TaskHandle, 2> timers_ ABSL_GUARDED_BY(mu_) = {
      EventEngine::TaskHandle::kInvalid, EventEngine::TaskHandle::kInvalid};
  std::array<uint64_t, 2> timer_gen_ ABSL_GUARDED_BY(mu_) = {0, 0};
  // Lazy slow-path streaming receive flow-control state (>1 MiB without EOS).
  RefCountedPtr<Party> fc_party_ ABSL_GUARDED_BY(mu_);
  bool fc_loop_spawned_ ABSL_GUARDED_BY(mu_) = false;
  // Owned by the single serialized read loop (set on swap, cleared in
  // DeliverStreamWork).
  bool has_stream_deliveries_ = false;
  Waker fc_waker_ ABSL_GUARDED_BY(mu_);
  std::deque<FcOp> fc_inbox_ ABSL_GUARDED_BY(mu_);
  // Owned exclusively by fc_party_ (never accessed concurrently).
  std::vector<PendingRecvFc> pending_recv_fc_;
  NoInlineGrowVec<PendingServerStart> pending_server_starts_
      ABSL_GUARDED_BY(mu_);
  NoInlineGrowVec<PendingServerStart> deliver_server_starts_;
  NoInlineGrowVec<PendingClientDelivery> pending_client_deliveries_
      ABSL_GUARDED_BY(mu_);
  NoInlineGrowVec<PendingClientDelivery> deliver_client_deliveries_;
  NoInlineGrowVec<PendingServerPumpSpawn> pending_server_pump_spawns_
      ABSL_GUARDED_BY(mu_);
  NoInlineGrowVec<PendingServerPumpSpawn> deliver_server_pump_spawns_;
  NoInlineGrowVec<PendingClientPumpSpawn> pending_client_pump_spawns_
      ABSL_GUARDED_BY(mu_);
  NoInlineGrowVec<PendingClientPumpSpawn> deliver_client_pump_spawns_;
  NoInlineGrowVec<PendingPumpWake> pending_pump_wakers_ ABSL_GUARDED_BY(mu_);
  NoInlineGrowVec<PendingPumpWake> deliver_pump_wakers_;
  NoInlineGrowVec<PendingImmConsumed> pending_imm_consumed_
      ABSL_GUARDED_BY(mu_);
  NoInlineGrowVec<PendingImmConsumed> pending_min_progress_
      ABSL_GUARDED_BY(mu_);
  struct PendingStreamCancel {
    uint32_t id = 0;
    bool send_resource_exhausted = false;
    bool sent_init_md = false;
    uint32_t max_len = 0;
  };
  NoInlineGrowVec<PendingStreamCancel> pending_stream_cancels_
      ABSL_GUARDED_BY(mu_);
  NoInlineGrowVec<uint32_t> pending_drain_recheck_ ABSL_GUARDED_BY(mu_);
  bool pending_shrink_fc_recheck_ ABSL_GUARDED_BY(mu_) = false;
  uint32_t pending_disconnect_code_ ABSL_GUARDED_BY(mu_) = 0;
  NoInlineGrowVec<PendingServerStreamMsg> pending_server_stream_msgs_
      ABSL_GUARDED_BY(mu_);
  NoInlineGrowVec<PendingServerStreamMsg> deliver_server_stream_msgs_;
  NoInlineGrowVec<PendingClientStreamMsg> pending_client_stream_msgs_
      ABSL_GUARDED_BY(mu_);
  NoInlineGrowVec<PendingClientStreamMsg> deliver_client_stream_msgs_;
  std::array<HPackDecodeColdEntry, 4> hpack_decode_cold_ ABSL_GUARDED_BY(mu_);
  static constexpr size_t kClientInitCacheExtraSlots = 3;
  std::array<ClientInitEncodeCacheHot, kClientInitCacheExtraSlots>
      client_init_cache_extra_ ABSL_GUARDED_BY(mu_);
  std::array<ClientInitEncodeCacheOwn, kClientInitCacheExtraSlots>
      client_init_cache_extra_own_ ABSL_GUARDED_BY(mu_);
  uint8_t client_init_cache_extra_count_ ABSL_GUARDED_BY(mu_) = 0;
  uint8_t client_init_cache_next_evict_ ABSL_GUARDED_BY(mu_) = 0;
  ClientInitEncodeCacheOwn client_init_cache_own_ ABSL_GUARDED_BY(mu_);
  H2RustServerArenaFactory* server_arena_factory_ = nullptr;
  int64_t max_write_coalesce_us_ = kWriteCoalesceHighConcUs;
  SliceBuffer encode_buf_ ABSL_GUARDED_BY(mu_);
  HPackCompressor hpack_encoder_ ABSL_GUARDED_BY(mu_);
  HPackParser hpack_parser_ ABSL_GUARDED_BY(mu_);
  // ResourceQuota ownership (self_reservation_ declared after memory_owner_ so
  // destruction releases the reservation before resetting the allocator).
  MemoryOwner memory_owner_ ABSL_GUARDED_BY(mu_);
  std::optional<MemoryAllocator::Reservation> self_reservation_;
  RefCountedPtr<InstrumentStorage<ResourceQuotaDomain>> rq_telemetry_storage_;
  RefCountedPtr<StreamQuota> stream_quota_ ABSL_GUARDED_BY(mu_);
  uint32_t configured_local_mcs_ = UINT32_MAX;
  uint32_t last_local_mcs_ ABSL_GUARDED_BY(mu_) = UINT32_MAX;
  uint32_t local_max_frame_size_ ABSL_GUARDED_BY(mu_) = kDefaultMaxFrameSize;
  uint8_t pressure_check_countdown_ ABSL_GUARDED_BY(mu_) = 0;
  bool high_memory_pressure_ ABSL_GUARDED_BY(mu_) = false;
  bool benign_reclaimer_registered_ ABSL_GUARDED_BY(mu_) = false;
  bool destructive_reclaimer_registered_ ABSL_GUARDED_BY(mu_) = false;
  // BDP estimator and dynamic flow-control auto-tuning state.
  std::optional<BdpEstimator> bdp_estimator_ ABSL_GUARDED_BY(mu_);
  EventEngine::TaskHandle bdp_timer_ ABSL_GUARDED_BY(mu_) =
      EventEngine::TaskHandle::kInvalid;
  uint64_t bdp_timer_gen_ ABSL_GUARDED_BY(mu_) = 0;
  uint64_t bdp_ping_opaque_ ABSL_GUARDED_BY(mu_) = 0;
  bool bdp_probe_enabled_ = true;
  bool bdp_ping_blocked_ ABSL_GUARDED_BY(mu_) = true;
  bool bdp_ping_pending_ ABSL_GUARDED_BY(mu_) = false;
  bool bdp_ping_in_flight_ ABSL_GUARDED_BY(mu_) = false;
  bool bdp_ping_needs_start_ ABSL_GUARDED_BY(mu_) = false;
  bool has_explicit_stream_window_ = false;
  bool has_explicit_max_frame_size_ = false;
  // Protocol abuse defense state (tarpit & induced-frame read pause).
  bool allow_tarpit_ = true;
  int min_tarpit_duration_ms_ = 100;
  int max_tarpit_duration_ms_ = 1000;
  bool reading_paused_on_induced_frames_ ABSL_GUARDED_BY(mu_) = false;
  bool paused_read_has_buffered_ ABSL_GUARDED_BY(mu_) = false;
  // ALTS security frames, preferred crypto frame size, and write-size policy.
  TransportFramingEndpointExtension* transport_framing_ext_ = nullptr;
  Mutex framing_ext_mu_;
  std::shared_ptr<GlobalStatsPluginRegistry::StatsPluginGroup>
      stats_plugin_group_;
  bool max_concurrent_streams_reject_on_client_ = false;
  // Single-owner write-loop policy state (mutated only while write_in_flight_).
  Chttp2WriteSizePolicy write_size_policy_;
  std::atomic<size_t> last_write_target_size_{128 * 1024};
  std::atomic<uint32_t> peer_preferred_crypto_frame_size_{0};
  bool allow_security_frame_ = false;
  bool peer_allow_security_frame_ ABSL_GUARDED_BY(mu_) = false;
  class ChannelzDataSource final : public channelz::DataSource {
   public:
    explicit ChannelzDataSource(H2RustCore* core)
        : channelz::DataSource(core->channelz_socket_), core_(core) {
      SourceConstructed();
    }
    ~ChannelzDataSource() { SourceDestructing(); }

    void AddData(channelz::DataSink sink) override {
      auto self = core_->RefIfNonZero();
      if (self == nullptr) return;
      self->event_engine_->Run([t = std::move(self),
                                sink = std::move(sink)]() mutable {
        ExecCtx exec_ctx;
        channelz::PropertyList props;
        {
          MutexLock lock(t->mu_);
          props.Set("is_client", t->is_client_)
              .Set("closed", t->closed_)
              .Set("active_client_calls", t->client_calls_.size())
              .Set("active_server_calls", t->server_calls_.size())
              .Set("local_init_stream_window",
                   t->local_init_stream_window_.load(std::memory_order_relaxed))
              .Set("local_init_conn_window", t->local_init_conn_window_)
              .Set("local_max_frame_size", t->local_max_frame_size_)
              .Set("peer_max_concurrent_streams",
                   t->peer_max_concurrent_streams_)
              .Set("max_concurrent_streams_reject_on_client",
                   t->max_concurrent_streams_reject_on_client_)
              .Set("write_target_size",
                   t->last_write_target_size_.load(std::memory_order_relaxed))
              .Set("write_buffer_size", t->write_buffer_size_)
              .Set("allow_tarpit", t->allow_tarpit_)
              .Set("min_tarpit_duration_ms", t->min_tarpit_duration_ms_)
              .Set("max_tarpit_duration_ms", t->max_tarpit_duration_ms_)
              .Set("keepalive_time", t->keepalive_time_)
              .Set("keepalive_timeout", t->keepalive_timeout_)
              .Set("keepalive_permit_without_calls",
                   t->keepalive_permit_without_calls_)
              .Set("bdp_probe_enabled", t->bdp_probe_enabled_)
              .Set("allow_security_frame", t->allow_security_frame_)
              .Set("peer_allow_security_frame", t->peer_allow_security_frame_)
              .Set("peer_preferred_crypto_frame_size",
                   t->peer_preferred_crypto_frame_size_.load(
                       std::memory_order_relaxed))
              .Set("reading_paused_on_induced_frames",
                   t->reading_paused_on_induced_frames_)
              .Set("ping_rate_policy",
                   t->ping_rate_policy_.ChannelzProperties())
              .Set("last_goaway_status", t->last_goaway_status_.ToString());
        }
        sink.AddData("http2", std::move(props));
      });
    }

    std::unique_ptr<channelz::ZTrace> GetZTrace(
        absl::string_view name) override {
      if (name == "transport_frames") {
        return core_->ztrace_collector_.MakeZTrace();
      }
      return channelz::DataSource::GetZTrace(name);
    }

   private:
    H2RustCore* core_;
  };

  struct PendingTcpTracer {
    std::shared_ptr<TcpCallTracer> tracer;
    size_t byte_offset = 0;
  };

  H2RUST_COLD_NOINLINE void MaybeQueueTcpCallTracer(Arena* arena);

  H2RUST_COLD_NOINLINE void MaybeQueueTcpCallTracerLocked(Arena* arena)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  H2RUST_COLD_NOINLINE void AttachWriteEventSink(
      EventEngine::Endpoint* ep, EventEngine::Endpoint::WriteArgs& wargs,
      bool trace_ztrace);

  bool write_has_deferred_ = false;
  bool write_policy_active_ = false;
  bool write_policy_timing_ = false;
  // Observability: channelz, ztrace, HTTP/2 stats, and TCP call tracers.
  RefCountedPtr<channelz::SocketNode> channelz_socket_;
  std::unique_ptr<ChannelzDataSource> channelz_data_source_;
  Http2ZTraceCollector ztrace_collector_;
  Timestamp last_ztrace_time_ = Timestamp::ProcessEpoch();
  std::shared_ptr<Http2StatsCollector> http2_stats_;
  class MaxConcurrentStreamsUpdateDoneHandleImpl final
      : public Transport::StateWatcher::MaxConcurrentStreamsUpdateDoneHandle {
   public:
    explicit MaxConcurrentStreamsUpdateDoneHandleImpl(
        RefCountedPtr<H2RustCore> core)
        : core_(std::move(core)) {}
    ~MaxConcurrentStreamsUpdateDoneHandleImpl() override {
      core_->OnPeerMaxConcurrentStreamsUpdateComplete();
    }

   private:
    RefCountedPtr<H2RustCore> core_;
  };

  void OnPeerMaxConcurrentStreamsUpdateComplete();

  void MaybeNotifyStateWatcherOfPeerMaxConcurrentStreamsLocked(
      PostLockWork& post) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  H2RUST_COLD_NOINLINE void ScheduleIdleDisconnectLocked()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  std::vector<PendingTcpTracer> pending_tcp_call_tracers_ ABSL_GUARDED_BY(mu_);
  std::atomic<bool> has_pending_tcp_tracers_{false};
  // Part 15 secondary compatibility state.
  size_t write_buffer_size_ = 65536;
  std::optional<uint32_t> last_reported_max_concurrent_streams_
      ABSL_GUARDED_BY(mu_);
  bool mcs_notification_in_flight_ ABSL_GUARDED_BY(mu_) = false;
  bool peer_goaway_graceful_ ABSL_GUARDED_BY(mu_) = false;
  bool close_when_idle_ ABSL_GUARDED_BY(mu_) = false;
  bool idle_disconnect_scheduled_ ABSL_GUARDED_BY(mu_) = false;
  bool stream_ids_exhausted_ ABSL_GUARDED_BY(mu_) = false;
};

}  // namespace h2rust
}  // namespace grpc_core

#endif  // GRPC_SRC_CORE_EXT_TRANSPORT_H2RUST_COMPAT_H2RUST_CORE_H
