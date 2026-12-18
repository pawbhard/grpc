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

namespace grpc_core {
namespace h2rust {

H2RUST_NOINLINE void H2RustCore::ClearPendingZcFramesLocked()
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  pending_zc_frames_.clear();
  pending_write_buf_len_ = 0;
  has_pending_write_buf_ = false;
  zc_mid_frame_ = false;
  zc_chunk_step_ = 0;
}

H2RUST_NOINLINE bool H2RustCore::MaybeStartZcChunkWriteLocked(
    PostLockWork& post, bool reuse_write_ref)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (pending_zc_frames_.empty()) {
    ClearPendingZcFramesLocked();
    return false;
  }
  grpc_slice_buffer* src = pending_zc_frames_.front().c_slice_buffer();
  const size_t chunk =
      is_tls_transport_
          ? NextZcWriteChunkBytes(zc_chunk_step_)
          : std::max<size_t>(
                kWriteCoalesceTargetBytes,
                last_write_target_size_.load(std::memory_order_relaxed));
  if (src->length > chunk + kWriteCoalesceTargetBytes) {
    grpc_slice_buffer_move_first(src, chunk, ee_write_buf_.c_slice_buffer());
    pending_write_buf_len_ -= chunk;
    zc_mid_frame_ = true;
    if (GPR_UNLIKELY(ping_state_dirty_)) {
      ping_state_dirty_ = false;
      ping_rate_policy_.ResetPingsBeforeDataRequired();
      ping_abuse_policy_.ResetPingStrikes();
    }
    unflushed_client_calls_ = 0;
    write_in_flight_ = 1;
    post.ep_for_write = ee_endpoint_.get();
    if (!reuse_write_ref) {
      write_loop_self_ = Ref();
    }
    return true;
  }
  const size_t moved = src->length;
  grpc_slice_buffer_move_into(src, ee_write_buf_.c_slice_buffer());
  pending_zc_frames_.pop_front();
  pending_write_buf_len_ =
      pending_write_buf_len_ > moved ? (pending_write_buf_len_ - moved) : 0;
  zc_mid_frame_ = false;
  if (!pending_zc_frames_.empty()) {
    // Exact HTTP/2 frame boundary reached with more ZC frames queued:
    // write this frame now so pure connection-level control frames can
    // preempt before the next ZC frame on write completion. Keep
    // `zc_chunk_step_` warm across back-to-back ZC frames.
    if (GPR_UNLIKELY(ping_state_dirty_)) {
      ping_state_dirty_ = false;
      ping_rate_policy_.ResetPingsBeforeDataRequired();
      ping_abuse_policy_.ResetPingStrikes();
    }
    unflushed_client_calls_ = 0;
    write_in_flight_ = 1;
    post.ep_for_write = ee_endpoint_.get();
    if (!reuse_write_ref) {
      write_loop_self_ = Ref();
    }
    return true;
  }
  pending_write_buf_len_ = 0;
  has_pending_write_buf_ = false;
  zc_chunk_step_ = 0;
  return false;
}

void H2RustCore::DriveWrites(EventEngine::Endpoint* ep) {
  int max_writes = kMaxSyncWrites;
  for (int iter = 0; iter < max_writes; ++iter) {
    EventEngine::Endpoint::WriteArgs wargs;
    const uint32_t pref_crypto =
        peer_preferred_crypto_frame_size_.load(std::memory_order_relaxed);
    if (GPR_UNLIKELY(pref_crypto != 0)) {
      wargs.set_max_frame_size(pref_crypto);
    }
    const size_t write_len = ee_write_buf_.Length();
    if (http2_stats_ != nullptr) {
      http2_stats_->IncrementHttp2WritesBegun();
    }
    const size_t cur_target =
        last_write_target_size_.load(std::memory_order_relaxed);
    if (GPR_UNLIKELY(write_len >= (cur_target * 7) / 10)) {
      write_policy_active_ = true;
      write_policy_timing_ = true;
      write_size_policy_.BeginWrite(write_len);
      if (http2_stats_ != nullptr) {
        http2_stats_->IncrementHttp2WriteTargetSize(
            static_cast<int>(cur_target));
      }
    } else if (GPR_UNLIKELY(write_policy_active_)) {
      write_policy_active_ = false;
      write_size_policy_.BeginWrite(write_len);
    }
    bool trace_ztrace = false;
    if (GPR_UNLIKELY(ztrace_collector_.IsActive())) {
      ztrace_collector_.Append(
          H2BeginEndpointWrite{static_cast<uint32_t>(write_len)});
      const Timestamp now = Timestamp::Now();
      if (now - last_ztrace_time_ > Duration::Milliseconds(100)) {
        last_ztrace_time_ = now;
        trace_ztrace = true;
      }
    }
    if (GPR_UNLIKELY(has_pending_tcp_tracers_.load(std::memory_order_acquire) ||
                     trace_ztrace)) {
      AttachWriteEventSink(ep, wargs, trace_ztrace);
    }
    bool completed = ep->Write(
        [self = this](absl::Status st) {
          ExecCtx exec_ctx;
          self->OnAsyncWriteComplete(std::move(st));
        },
        &ee_write_buf_, std::move(wargs));
    if (!completed) {
      return;
    }
    ClearWriteBufAfterComplete();
    size_t next_target = cur_target;
    if (GPR_UNLIKELY(write_policy_timing_)) {
      write_policy_timing_ = false;
      write_size_policy_.EndWrite(/*success=*/true);
      next_target = write_size_policy_.WriteTargetSize();
    }
    PostLockWork post;
    RefCountedPtr<H2RustCore> drop_self;
    EventEngine::Endpoint* next_ep = nullptr;
    {
      MutexLock lock(mu_);
      write_in_flight_ = 0;
      if (GPR_UNLIKELY(next_target != cur_target)) {
        last_write_target_size_.store(next_target, std::memory_order_relaxed);
        H2RustSetWriteTargetSize(handle_, next_target);
      }
      if (GPR_UNLIKELY(ping_written_needs_timeout_)) {
        OnPingWriteCompleteLocked();
      }
      if (GPR_UNLIKELY(!closed_ && write_has_deferred_)) {
        write_has_deferred_ = false;
        if (h2rust_flush(handle_) != 0) {
          DrainEventsLocked(post);
        }
      }
      if (GPR_UNLIKELY(has_pending_write_buf_)) {
        max_writes = 80;
      }
      MaybeStartWriteLocked(post, /*reuse_write_ref=*/true);
      if (GPR_UNLIKELY(conn_write_backpressured_)) {
        MaybeReleaseConnWriteBackpressureLocked(post);
      }
      if (GPR_UNLIKELY(reading_paused_on_induced_frames_ && !closed_ &&
                       post.ep_for_write == nullptr)) {
        ResumePausedInducedReadsLocked(post);
      }
      next_ep = post.ep_for_write;
      post.ep_for_write = nullptr;
      if (next_ep == nullptr) {
        drop_self = std::move(write_loop_self_);
        MaybeDropEndpointLocked(post);
      }
    }
    if (GPR_UNLIKELY(post.slow != nullptr || post.HasChannelzCounters())) {
      ExecutePostLockWork(post);
    }
    if (next_ep == nullptr) return;
    ep = next_ep;
  }
  offload_write_ep_ = ep;
  event_engine_->Run(&write_dispatch_closure_);
}

void H2RustCore::OnDeferredWriteDispatch() {
  if (GPR_UNLIKELY(offload_write_ep_ != nullptr)) {
    EventEngine::Endpoint* next = offload_write_ep_;
    offload_write_ep_ = nullptr;
    DriveWrites(next);
    return;
  }
  PostLockWork post;
  RefCountedPtr<H2RustCore> drop_self;
  {
    MutexLock lock(mu_);
    write_in_flight_ = 0;
    force_flush_write_ = true;
    MaybeStartWriteLocked(post, /*reuse_write_ref=*/true);
    if (GPR_UNLIKELY(conn_write_backpressured_)) {
      MaybeReleaseConnWriteBackpressureLocked(post);
    }
    if (GPR_UNLIKELY(reading_paused_on_induced_frames_ && !closed_ &&
                     post.ep_for_write == nullptr)) {
      ResumePausedInducedReadsLocked(post);
    }
    if (post.ep_for_write == nullptr) {
      drop_self = std::move(write_loop_self_);
      MaybeDropEndpointLocked(post);
    }
  }
  ExecutePostLockWork(post);
}

void H2RustCore::OnAsyncWriteComplete(absl::Status st) {
  ClearWriteBufAfterComplete();
  const size_t cur_target =
      last_write_target_size_.load(std::memory_order_relaxed);
  size_t next_target = cur_target;
  if (GPR_UNLIKELY(write_policy_timing_)) {
    write_policy_timing_ = false;
    write_size_policy_.EndWrite(st.ok());
    next_target = write_size_policy_.WriteTargetSize();
  }
  PostLockWork post;
  RefCountedPtr<H2RustCore> drop_self;
  {
    MutexLock lock(mu_);
    write_in_flight_ = 0;
    if (GPR_UNLIKELY(next_target != cur_target)) {
      last_write_target_size_.store(next_target, std::memory_order_relaxed);
      H2RustSetWriteTargetSize(handle_, next_target);
    }
    if (GPR_UNLIKELY(ping_written_needs_timeout_)) {
      OnPingWriteCompleteLocked();
    }
    const bool had_deferred = write_has_deferred_;
    write_has_deferred_ = false;
    if (!st.ok()) {
      ClearPendingZcFramesLocked();
      force_flush_write_ = true;
      write_fast_coalesce_ok_ = false;
      H2RustDisconnect(handle_,
                       H2ErrCode(http2::Http2ErrorCode::kInternalError));
      if (GPR_UNLIKELY(h2rust_flush(handle_) != 0)) {
        DrainEventsLocked(post);
      }
    } else if (GPR_UNLIKELY(!closed_ && had_deferred)) {
      if (h2rust_flush(handle_) != 0) {
        DrainEventsLocked(post);
      }
    }
    MaybeStartWriteLocked(post, /*reuse_write_ref=*/true);
    if (GPR_UNLIKELY(conn_write_backpressured_)) {
      MaybeReleaseConnWriteBackpressureLocked(post);
    }
    if (GPR_UNLIKELY(reading_paused_on_induced_frames_ && !closed_ &&
                     post.ep_for_write == nullptr)) {
      ResumePausedInducedReadsLocked(post);
    }
    if (post.ep_for_write == nullptr) {
      drop_self = std::move(write_loop_self_);
      MaybeDropEndpointLocked(post);
    }
  }
  ExecutePostLockWork(post);
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::ResumePausedInducedReadsLocked(
    PostLockWork& post) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  reading_paused_on_induced_frames_ = false;
  const bool has_buf = paused_read_has_buffered_;
  paused_read_has_buffered_ = false;
  post.PushAction([this, has_buf]() {
    event_engine_->Run([self = this, has_buf]() {
      ExecCtx exec_ctx;
      self->DriveReads(nullptr, kMinReadHintBytes,
                       /*has_buffered_read=*/has_buf);
    });
  });
}

bool H2RustCore::SpawnIoLoopsLocked(PostLockWork& post, size_t& read_hint,
                                    bool& has_buffered)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (loops_spawned_ || closed_) return false;
  loops_spawned_ = true;
  PostBenignReclaimerLocked();
  if (GPR_UNLIKELY(transport_framing_ext_ != nullptr)) {
    auto* ext = transport_framing_ext_;
    auto ep_keep = ee_endpoint_;
    post.PushAction([self = Ref(), ext, ep_keep = std::move(ep_keep)]() {
      MutexLock fl(self->framing_ext_mu_);
      {
        MutexLock lock(self->mu_);
        if (self->closed_ || self->transport_framing_ext_ != ext) return;
      }
      ext->SetSendFrameCallback([self](SliceBuffer data) {
        auto* core = self.get();
        core->event_engine_->Run([self, data = std::move(data)]() mutable {
          ExecCtx exec_ctx;
          self->WriteSecurityFrame(std::move(data));
        });
      });
    });
  }
  if (keepalive_state_ == KeepaliveState::kWaiting) {
    ArmKeepaliveTimerLocked(keepalive_time_);
  }
  if (GPR_UNLIKELY(h2rust_flush(handle_) != 0)) {
    DrainEventsLocked(post);
  }
  MaybeStartWriteLocked(post);
  MaybeDropEndpointLocked(post);
  if (closed_ || ee_endpoint_ == nullptr) {
    initial_read_buf_.Clear();
    read_done_ = true;
    return false;
  }
  has_buffered = (initial_read_buf_.Length() > 0);
  if (has_buffered) {
    grpc_slice_buffer_swap(initial_read_buf_.c_slice_buffer(),
                           ee_read_buf_.c_slice_buffer());
  }
  size_t need = h2rust_min_read_size(handle_);
  if (need == 0) need = 1;
  read_hint = std::max(need, read_hint_);
  return true;
}

void H2RustCore::StartInitialReadLoop(size_t hint, bool has_buffered) {
  event_engine_->Run([self = Ref(), hint, has_buffered]() mutable {
    ExecCtx exec_ctx;
    H2RustCore* core = self.get();
    core->read_loop_self_ = std::move(self);
    core->DriveReads(/*ep=*/nullptr, hint, has_buffered);
  });
}

void H2RustCore::DriveReads(std::shared_ptr<EventEngine::Endpoint> ep,
                            size_t hint, bool has_buffered_read) {
  for (int iter = 0;
       iter < (GPR_UNLIKELY(hint > kMaxReadHintBytes) ? 80 : kMaxSyncReads);
       ++iter) {
    if (!has_buffered_read) {
      if (GPR_UNLIKELY(ep == nullptr)) {
        PostLockWork post;
        {
          MutexLock lock(mu_);
          if (closed_ || ee_endpoint_ == nullptr) {
            read_done_ = true;
            MaybeDropEndpointLocked(post);
          } else {
            ep = ee_endpoint_;
            size_t need = h2rust_min_read_size(handle_);
            if (need == 0) need = 1;
            hint = std::max(need, read_hint_);
          }
        }
        ExecutePostLockWork(post);
        if (ep == nullptr) {
          auto drop_self = std::move(read_loop_self_);
          return;
        }
      }
      EventEngine::Endpoint::ReadArgs read_args;
      read_args.set_read_hint_bytes(static_cast<int64_t>(hint));
      bool completed = ep->Read(
          [self = this](absl::Status st) {
            if (GPR_LIKELY(ExecCtx::Get() != nullptr)) {
              self->OnAsyncReadComplete(std::move(st));
            } else {
              ExecCtx exec_ctx;
              self->OnAsyncReadComplete(std::move(st));
            }
          },
          &ee_read_buf_, read_args);
      if (!completed) {
        return;
      }
    }
    has_buffered_read = false;
    const int rc = ProcessReadAndDeliver(
        ep, hint, /*allow_early_rearm=*/(iter + 1 < kMaxSyncReads));
    if (GPR_UNLIKELY(rc == 0)) {
      ep.reset();
      auto drop_self = std::move(read_loop_self_);
      return;
    }
    if (rc == 2) {
      return;
    }
    if (GPR_UNLIKELY(rc == 3)) {
      has_buffered_read = true;
    }
  }
  offload_read_ep_ = std::move(ep);
  offload_read_hint_ = hint;
  const bool offload_has_buf = has_buffered_read;
  event_engine_->Run([self = this, offload_has_buf]() {
    ExecCtx exec_ctx;
    auto next = std::move(self->offload_read_ep_);
    self->DriveReads(std::move(next), self->offload_read_hint_,
                     /*has_buffered_read=*/offload_has_buf);
  });
}

GPR_ATTRIBUTE_NOINLINE int H2RustCore::CommitPausedInducedRead(
    bool has_buffered, std::shared_ptr<EventEngine::Endpoint>& next_ep,
    size_t& next_hint) {
  PostLockWork post;
  int rc = 0;
  {
    MutexLock lock(mu_);
    if (closed_ || ee_endpoint_ == nullptr) {
      next_ep.reset();
      read_done_ = true;
      MaybeDropEndpointLocked(post);
      rc = 0;
    } else if (write_in_flight_ != 0) {
      reading_paused_on_induced_frames_ = true;
      paused_read_has_buffered_ = has_buffered;
      // Must not touch `this` after unlocking `mu_`: concurrent
      // TRANSPORT_CLOSED or write completion now owns `read_loop_self_`.
      return 2;
    } else {
      next_ep = ee_endpoint_;
      size_t need = h2rust_min_read_size(handle_);
      if (need == 0) need = 1;
      next_hint = std::max(need, read_hint_);
      rc = 1;
    }
  }
  if (rc == 0) {
    ExecutePostLockWork(post);
    return 0;
  }
  if (has_buffered) {
    offload_read_ep_ = std::move(next_ep);
    offload_read_hint_ = next_hint;
    event_engine_->Run([self = this]() {
      ExecCtx exec_ctx;
      auto ep = std::move(self->offload_read_ep_);
      self->DriveReads(std::move(ep), self->offload_read_hint_,
                       /*has_buffered_read=*/true);
    });
    return 2;
  }
  return 1;
}

void H2RustCore::OnAsyncReadComplete(absl::Status st) {
  if (!st.ok()) {
    OnReadError();
    return;
  }
  std::shared_ptr<EventEngine::Endpoint> next_ep;
  size_t next_hint = kMinReadHintBytes;
  const int rc = ProcessReadAndDeliver(next_ep, next_hint,
                                       /*allow_early_rearm=*/true);
  if (rc == 2) {
    return;
  }
  if (GPR_LIKELY(rc != 0)) {
    DriveReads(std::move(next_ep), next_hint,
               /*has_buffered_read=*/(rc == 3));
  } else {
    next_ep.reset();
    auto drop_self = std::move(read_loop_self_);
  }
}

void H2RustCore::OnReadError() {
  auto drop_self = std::move(read_loop_self_);
  PostLockWork post;
  {
    MutexLock lock(mu_);
    read_done_ = true;
    H2RustOnPeerClose(handle_);
    if (GPR_UNLIKELY(h2rust_flush(handle_) != 0)) {
      DrainEventsLocked(post);
    }
    MaybeStartWriteLocked(post);
    MaybeDropEndpointLocked(post);
  }
  ExecutePostLockWork(post);
}

int H2RustCore::ProcessReadAndDeliver(
    std::shared_ptr<EventEngine::Endpoint>& next_ep, size_t& next_hint,
    bool allow_early_rearm) {
  const grpc_slice_buffer* raw_sb_pre = ee_read_buf_.c_slice_buffer();
  const bool has_fast_pump =
      fast_pump_ready_ro_->load(std::memory_order_relaxed) != 0;
  if (GPR_UNLIKELY(has_fast_pump && raw_sb_pre->count == 1 &&
                   raw_sb_pre->length - 14 <= 434)) {
    const grpc_slice& s0 = raw_sb_pre->slices[0];
    const uint8_t* ptr =
        s0.refcount ? s0.data.refcounted.bytes : s0.data.inlined.bytes;
    const int fast_rc = ProcessSmallStreamRead(
        &s0, ptr, raw_sb_pre->length, next_ep, next_hint, allow_early_rearm);
    if (GPR_LIKELY(fast_rc >= 0)) {
      return fast_rc;
    }
  }
  PostLockWork post;
  bool keep_reading = false;
  bool offload_buffered_tail = false;
  bool want_pause_induced = false;
  bool want_pause_has_buffered = false;
  size_t consumed_total = 0;
  size_t read_total_len = 0;
  {
    MutexLock lock(mu_);
    if (closed_) {
      read_done_ = true;
      MaybeDropEndpointLocked(post);
    } else {
      if (GPR_UNLIKELY(keepalive_need_read_mark_)) {
        NoteKeepaliveReadActivityLocked();
      }
      if (!is_client_) {
        if (GPR_UNLIKELY(pressure_check_countdown_ == 0)) {
          RefreshMemoryPressureLocked();
        } else {
          --pressure_check_countdown_;
        }
      }
      const grpc_slice_buffer* raw_sb = ee_read_buf_.c_slice_buffer();
      const bool check_http1 =
          GPR_UNLIKELY(is_client_ && !peer_settings_received_);
      const size_t total_len = raw_sb->length;
      read_total_len = total_len;
      if (total_len >= read_hint_) {
        read_hint_ = std::min(read_hint_ * 2, kMaxReadHintBytes);
      } else if (total_len * 4 < read_hint_) {
        read_hint_ = std::max(read_hint_ / 2, kMinReadHintBytes);
      }
      active_post_ = &post;
      size_t need = 1;
      size_t out_len = 0;
      size_t batch_data_bytes = 0;
      uint8_t batch_read_flags = 0;
      uint8_t has_effects = 0;
      bool wrote_fc = false;
      const size_t scount = raw_sb->count;
      if (GPR_LIKELY(scount > 0)) {
        H2RustDataChunk chunks[kMaxBatchedDataChunks];
        H2RustReadBatch batch;
        batch.chunks = chunks;
        batch.chunks_cap = kMaxBatchedDataChunks;
        batch.chunk_count = 0;
        batch.min_read_size = 1;
        batch.output_len = 0;
        batch.data_bytes = 0;
        batch.consumed_bytes = 0;
        batch.read_flags = 0;
        batch.event_cb = &OnBorrowedEvent;
        batch.flush_chunks_cb = &OnFlushDataChunks;
        batch.ctx = this;
        bool stopped_mid_batch = false;
        for (size_t i = 0; i < scount; ++i) {
          const grpc_slice& s = raw_sb->slices[i];
          const size_t slen = GRPC_SLICE_LENGTH(s);
          const uint8_t is_last = (i + 1 == scount) ? 1 : 0;
          current_read_slice_ = &s;
          batch.chunk_count = 0;
          batch.consumed_bytes = 0;
          batch.read_flags = 0;
          const uint8_t eff = h2rust_feed_bytes_batched(
              handle_, GRPC_SLICE_START_PTR(s), slen, &batch, is_last);
          if (is_last) {
            has_effects = eff;
            need = batch.min_read_size;
            out_len = batch.output_len;
          }
          if (GPR_UNLIKELY(has_pending_disconnect_)) {
            FlushPendingDisconnectLocked(has_effects, wrote_fc);
            current_read_slice_ = nullptr;
            consumed_total = total_len;
            stopped_mid_batch = true;
            break;
          }
          if (GPR_UNLIKELY(batch.chunk_count > 0)) {
            if (DeliverBatchedDataChunksLocked(chunks, batch.chunk_count,
                                               /*in_rust_cb=*/false)) {
              wrote_fc = true;
            }
          }
          if (GPR_UNLIKELY(!pending_imm_consumed_.empty())) {
            FlushPendingImmConsumedLocked();
            wrote_fc = true;
          }
          if (GPR_UNLIKELY(!pending_min_progress_.empty())) {
            FlushPendingMinProgressLocked();
            wrote_fc = true;
          }
          if (GPR_UNLIKELY(!pending_stream_cancels_.empty())) {
            FlushPendingStreamCancelsLocked();
            wrote_fc = true;
          }
          if (GPR_UNLIKELY(pending_shrink_fc_recheck_ ||
                           !pending_drain_recheck_.empty())) {
            FlushPendingFcRechecksLocked(post);
            wrote_fc = true;
          }
          current_read_slice_ = nullptr;
          consumed_total += batch.consumed_bytes;
          batch_read_flags |= batch.read_flags;
          if (GPR_UNLIKELY(batch.consumed_bytes < slen ||
                           (batch.read_flags & (H2RUST_READ_FLAG_PAUSE_INDUCED |
                                                H2RUST_READ_FLAG_YIELD)) !=
                               0)) {
            if (!is_last) {
              has_effects = h2rust_flush(handle_);
              need = h2rust_min_read_size(handle_);
              out_len = h2rust_output_len(handle_);
            }
            stopped_mid_batch = true;
            break;
          }
        }
        if (!stopped_mid_batch) {
          consumed_total = total_len;
        }
        batch_data_bytes = batch.data_bytes;
      } else {
        has_effects = h2rust_flush(handle_);
        need = h2rust_min_read_size(handle_);
        out_len = h2rust_output_len(handle_);
      }
      active_post_ = nullptr;
      if (GPR_UNLIKELY(ping_sent_since_read_) &&
          (batch_read_flags & H2RUST_READ_FLAG_SAW_DATA_OR_HEADERS) != 0) {
        NotePingDataReadLocked();
      }
      ExtractPendingDeliveriesLocked();
      if (GPR_UNLIKELY(small_read_bdp_bytes_ > 0)) {
        batch_data_bytes += small_read_bdp_bytes_;
        small_read_bdp_bytes_ = 0;
      }
      if (GPR_LIKELY(batch_data_bytes > 0 && bdp_probe_enabled_) && !closed_) {
        bdp_estimator_->AddIncomingBytes(
            static_cast<int64_t>(batch_data_bytes));
        if (GPR_UNLIKELY(bdp_ping_blocked_)) {
          ScheduleBdpPingLocked(post);
          out_len = h2rust_output_len(handle_);
        }
      }
      if (!is_client_ && !closed_) {
        if (GPR_UNLIKELY(high_memory_pressure_)) {
          const uint32_t rej = H2RustTakeHighPressureRejects(handle_);
          if (rej > 0 && rq_telemetry_storage_ != nullptr) {
            for (uint32_t i = 0; i < rej; ++i) {
              rq_telemetry_storage_->Increment(
                  ResourceQuotaDomain::kCallsRejected);
            }
          }
        }
        UpdateMaxConcurrentStreamsFromStreamQuotaLocked(has_effects, out_len);
      }
      MaybeMaintainReclaimersLocked();
      if (GPR_UNLIKELY(check_http1 && !peer_settings_received_ &&
                       h2rust_is_closed(handle_) != 0 &&
                       transport_close_status_.ok())) {
        absl::Status h1 = TryDetectHttp1ServerResponse(raw_sb);
        if (!h1.ok()) {
          transport_close_status_ = std::move(h1);
          GRPC_TRACE_LOG(http, INFO)
              << "H2RustCore[" << this
              << "] HTTP/1.x server detected: " << transport_close_status_;
        }
      }
      if (GPR_UNLIKELY(has_effects != 0)) {
        DrainEventsLocked(post);
        out_len = h2rust_output_len(handle_);
        need = h2rust_min_read_size(handle_);
      } else if (GPR_UNLIKELY(wrote_fc)) {
        out_len = h2rust_output_len(handle_);
      }
      const size_t pending_write_len =
          out_len +
          (GPR_UNLIKELY(has_pending_write_buf_) ? pending_write_buf_len_ : 0);
      if (GPR_UNLIKELY(pending_write_len > 0)) {
        if (out_len > 0) {
          CheckUrgentControlLocked();
        }
        MaybeStartWriteWithLenLocked(post, pending_write_len);
      }
      MaybeDropEndpointLocked(post);
      keep_reading = !closed_ && ee_endpoint_ != nullptr;
      if (keep_reading) {
        if (GPR_UNLIKELY((batch_read_flags & H2RUST_READ_FLAG_PAUSE_INDUCED) !=
                             0 &&
                         write_in_flight_ != 0)) {
          want_pause_induced = true;
          want_pause_has_buffered = (consumed_total < read_total_len);
          next_ep.reset();
        } else {
          if (next_ep == nullptr) {
            next_ep = ee_endpoint_;
          }
          if (need == 0) need = 1;
          next_hint = std::max(need, read_hint_);
          if (GPR_UNLIKELY(consumed_total < read_total_len)) {
            offload_buffered_tail = true;
          }
        }
      } else {
        next_ep.reset();
        read_done_ = true;
      }
    }
  }
  // Release consumed read buffer slices immediately on the allocating I/O
  // thread (small <=23B payloads were already copied into MakeInlinedSlice).
  if (GPR_LIKELY(consumed_total >= read_total_len)) {
    ee_read_buf_.Clear();
  } else if (consumed_total > 0) {
    grpc_slice_buffer discard_sb;
    grpc_slice_buffer_init(&discard_sb);
    grpc_slice_buffer_move_first(ee_read_buf_.c_slice_buffer(), consumed_total,
                                 &discard_sb);
    grpc_slice_buffer_destroy(&discard_sb);
  }
  // Outside `mu_` and with `g_run_state == nullptr`: deliver all incoming
  // calls in strict FIFO order inline on this EventEngine thread.
  if (!deliver_server_unaries_.empty()) {
    const size_t n = deliver_server_unaries_.size();
    for (size_t i = 0; i < n; ++i) {
      if (i + 2 < n) {
        const char* p2 = reinterpret_cast<const char*>(
            deliver_server_unaries_[i + 2].initiator.party());
        H2RUST_PREFETCH_WRITE(p2);
        H2RUST_PREFETCH_WRITE(p2 + 128);
      }
      auto& u = deliver_server_unaries_[i];
      SpawnServerOutbound(u.sid, std::move(u.initiator), std::move(u.handler),
                          u.msg.Materialize().release(),
                          /*eos=*/true);
    }
    deliver_server_unaries_.clear();
  }
  if (GPR_UNLIKELY(!deliver_server_starts_.empty())) {
    DeliverSlowServerStarts();
  }
  if (GPR_UNLIKELY(has_stream_deliveries_)) {
    DeliverStreamWork();
  }
  if (!deliver_client_unaries_.empty()) {
    const size_t n = deliver_client_unaries_.size();
    for (size_t i = 0; i < n; ++i) {
      if (i + 2 < n) {
        const char* p2 = reinterpret_cast<const char*>(
            deliver_client_unaries_[i + 2].handler.party());
        H2RUST_PREFETCH_WRITE(p2);
        H2RUST_PREFETCH_WRITE(p2 + 128);
        H2RUST_PREFETCH_WRITE(p2 + 192);
        H2RUST_PREFETCH_WRITE(p2 + 256);
      }
      if (i + 1 < n) {
        const char* a1 = reinterpret_cast<const char*>(
            deliver_client_unaries_[i + 1].handler.arena());
        if (GPR_LIKELY(a1 != nullptr)) {
          H2RUST_PREFETCH_WRITE(a1);
        }
      }
      auto& u = deliver_client_unaries_[i];
      DeliverFastClientUnary(std::move(u.handler), u.fast_init_md, u.msg);
    }
    deliver_client_unaries_.clear();
  }
  if (GPR_UNLIKELY(!deliver_client_deliveries_.empty())) {
    DeliverSlowClientDeliveries();
  }
  ExecutePostLockWork(post);
  if (GPR_UNLIKELY(want_pause_induced)) {
    return CommitPausedInducedRead(want_pause_has_buffered, next_ep, next_hint);
  }
  if (GPR_UNLIKELY(offload_buffered_tail)) {
    offload_read_ep_ = std::move(next_ep);
    offload_read_hint_ = next_hint;
    event_engine_->Run([self = this]() {
      ExecCtx exec_ctx;
      auto ep = std::move(self->offload_read_ep_);
      self->DriveReads(std::move(ep), self->offload_read_hint_,
                       /*has_buffered_read=*/true);
    });
    return 2;
  }
  return keep_reading;
}

void H2RustCore::AppendSliceBufferRange(grpc_slice_buffer* dst,
                                        const SliceBuffer& src,
                                        size_t& slice_idx, size_t& slice_off,
                                        size_t len) {
  const grpc_slice_buffer* ssb = src.c_slice_buffer();
  size_t rem = len;
  while (rem > 0) {
    GRPC_CHECK_LT(slice_idx, ssb->count);
    const grpc_slice& s = ssb->slices[slice_idx];
    const size_t slen = GRPC_SLICE_LENGTH(s);
    const size_t avail = slen - slice_off;
    const size_t take = std::min(rem, avail);
    if (slice_off == 0 && take == slen) {
      grpc_slice_buffer_add(dst, CSliceRef(s));
    } else {
      grpc_slice_buffer_add(dst,
                            grpc_slice_sub(s, slice_off, slice_off + take));
    }
    slice_off += take;
    rem -= take;
    if (slice_off == slen) {
      ++slice_idx;
      slice_off = 0;
    }
  }
}

void H2RustCore::OnZcEmitChunk(
    void* raw_ctx, uint8_t* hdr_base, uint8_t* hdr_data, size_t hdr_len,
    size_t /*payload_off*/, size_t payload_len) ABSL_NO_THREAD_SAFETY_ANALYSIS {
  if (GPR_UNLIKELY(hdr_base == nullptr && hdr_len == 0 && payload_len == 0)) {
    return;
  }
  auto* zctx = static_cast<ZcEmitCtx*>(raw_ctx);
  H2RustCore* core = zctx->core;
  if (payload_len > 0 || core->pending_zc_frames_.empty()) {
    core->pending_zc_frames_.emplace_back();
  }
  grpc_slice_buffer* dst = core->pending_zc_frames_.back().c_slice_buffer();
  if (hdr_base != nullptr) {
    grpc_slice_buffer_add(dst, WrapOutBufSlice(hdr_base, hdr_data, hdr_len));
    core->pending_write_buf_len_ += hdr_len;
    core->has_pending_write_buf_ = true;
  } else if (hdr_len > 0) {
    grpc_slice s;
    if (GPR_LIKELY(hdr_len <= GRPC_SLICE_INLINED_SIZE)) {
      s.refcount = nullptr;
      s.data.inlined.length = static_cast<uint8_t>(hdr_len);
      std::memcpy(s.data.inlined.bytes, hdr_data, hdr_len);
    } else {
      s = grpc_slice_from_copied_buffer(reinterpret_cast<const char*>(hdr_data),
                                        hdr_len);
    }
    grpc_slice_buffer_add(dst, s);
    core->pending_write_buf_len_ += hdr_len;
    core->has_pending_write_buf_ = true;
  }
  if (payload_len > 0) {
    AppendSliceBufferRange(dst, *zctx->payload, zctx->slice_idx,
                           zctx->slice_off, payload_len);
    core->pending_write_buf_len_ += payload_len;
    core->has_pending_write_buf_ = true;
  }
}

void H2RustCore::DeliverFastClientUnary(CallHandler handler,
                                        FastServerMd fast_init_md,
                                        RawMsg& raw_msg) {
  Party* party = handler.party();
  // Factory-executed Poll #1 + compact 32 B factory (pre-materialized 8 B
  // OwnedMsgPtr instead of 40 B RawMsg) + 32 B FastClientUnaryTrail promise:
  // ParticipantImpl fits in 56 B (64 B single cache line, down from 96 B).
  using PushProm = decltype(std::declval<CallHandler&>().PushMessage(
      std::declval<MessageHandle>()));
  static_assert(std::is_trivially_destructible_v<PushProm>,
                "PushProm expected trivially destructible");
  struct FastClientUnaryTrail {
    static H2RustClientUnaryMdPair* DoneSentinel() {
      return reinterpret_cast<H2RustClientUnaryMdPair*>(uintptr_t{1});
    }
    CallHandler h;
    H2RustClientUnaryMdPair* md_pair;
    union PushSlot {
      PushSlot() {}
      ~PushSlot() {}
      PushProm push;
    } slot;

    FastClientUnaryTrail(CallHandler handler_in, H2RustClientUnaryMdPair* mp,
                         PushProm&& p) noexcept
        : h(std::move(handler_in)), md_pair(mp) {
      new (&slot.push) PushProm(std::move(p));
    }
    explicit FastClientUnaryTrail(CallHandler handler_in) noexcept
        : h(std::move(handler_in)), md_pair(DoneSentinel()) {}
    FastClientUnaryTrail(FastClientUnaryTrail&& o) noexcept
        : h(std::move(o.h)), md_pair(o.md_pair) {
      if (GPR_LIKELY(md_pair != DoneSentinel())) {
        new (&slot.push) PushProm(std::move(o.slot.push));
      }
    }
    FastClientUnaryTrail(const FastClientUnaryTrail&) = delete;
    FastClientUnaryTrail& operator=(const FastClientUnaryTrail&) = delete;
    FastClientUnaryTrail& operator=(FastClientUnaryTrail&&) = delete;

    GPR_ATTRIBUTE_NOINLINE static bool InitMdNullArena(CallHandler& handler,
                                                       FastServerMd fi,
                                                       const char* peer_ptr,
                                                       uint16_t peer_len) {
      return IsStatusOk(
          handler.PushServerInitialMetadata(MaterializeFastServerInitMd(
              nullptr, fi, Slice::FromStaticBuffer(peer_ptr, peer_len))));
    }

    GPR_ATTRIBUTE_NOINLINE static FastClientUnaryTrail MakeCancelledDone(
        CallHandler handler) {
      handler.PushServerTrailingMetadata(
          MakeErrorTrailers(absl::CancelledError(), true));
      return FastClientUnaryTrail(std::move(handler));
    }

    GPR_ATTRIBUTE_NOINLINE Empty PushCancelledError() {
      h.PushServerTrailingMetadata(
          MakeErrorTrailers(absl::CancelledError(), true));
      return Empty{};
    }

    GPR_ATTRIBUTE_NOINLINE void FinishTrailSlow() {
      h.PushServerTrailingMetadata(MaterializeFastServerMd(
          nullptr, FastServerMd{FastServerMd::Kind::kTrailOk, std::nullopt},
          nullptr));
    }

    Poll<Empty> operator()() {
      if (GPR_UNLIKELY(md_pair == DoneSentinel())) return Empty{};
      auto r = slot.push();
      if (r.pending()) return Pending{};
      if (GPR_UNLIKELY(!IsStatusOk(r.value()))) {
        return PushCancelledError();
      }
      if (GPR_LIKELY(md_pair != nullptr)) {
        FillFastServerTrailOkMd(md_pair->trail);
        h.PushServerTrailingMetadata(ServerMetadataHandle(
            &md_pair->trail, Arena::PooledDeleter(nullptr)));
      } else {
        FinishTrailSlow();
      }
      return Empty{};
    }
  };
  static_assert(sizeof(FastClientUnaryTrail) <= 32,
                "FastClientUnaryTrail must stay <= 32 B");
  Message* msg_ptr = raw_msg.Materialize().release();
  if (GPR_UNLIKELY(peer_string_.c_slice().refcount !=
                   grpc_slice_refcount::NoopRefcount())) {
    DeliverFastClientUnaryRefPeer<FastClientUnaryTrail>(
        party, std::move(handler), fast_init_md, msg_ptr);
    return;
  }
  const char* peer_ptr = reinterpret_cast<const char*>(peer_string_.data());
  const uint16_t peer_len = static_cast<uint16_t>(peer_string_.size());
  auto factory = [h = std::move(handler), peer_ptr, umsg = OwnedMsgPtr(msg_ptr),
                  fi = fast_init_md,
                  peer_len]() mutable -> FastClientUnaryTrail {
    Arena* arena = h.arena();
    H2RustClientUnaryMdPair* md_pair = nullptr;
    if (GPR_LIKELY(arena != nullptr)) {
      md_pair = arena->ManagedNew<H2RustClientUnaryMdPair>();
      FillFastServerInitMdStaticPeer(md_pair->init, fi, peer_ptr, peer_len);
      if (GPR_UNLIKELY(
              !IsStatusOk(h.PushServerInitialMetadata(ServerMetadataHandle(
                  &md_pair->init, Arena::PooledDeleter(nullptr)))))) {
        return FastClientUnaryTrail::MakeCancelledDone(std::move(h));
      }
    } else if (GPR_UNLIKELY(!FastClientUnaryTrail::InitMdNullArena(
                   h, fi, peer_ptr, peer_len))) {
      return FastClientUnaryTrail::MakeCancelledDone(std::move(h));
    }
    auto push = h.PushMessage(umsg.Take());
    return FastClientUnaryTrail(std::move(h), md_pair, std::move(push));
  };
  static_assert(
      sizeof(factory) <= 32,
      "h2rust_c_u factory must fit in <= 32 B (64 B ParticipantImpl)");
  party->Spawn("h2rust_c_u", std::move(factory), [](Empty) {});
}

H2RUST_COLD_NOINLINE int H2RustCore::FinishSlowSmallStreamReadAndUnlock(
    const grpc_slice* s0, const uint8_t* ptr, size_t slen,
    const H2RustStreamMsg* msgs, size_t count, size_t from_idx, size_t consumed,
    std::shared_ptr<EventEngine::Endpoint>& next_ep, size_t& next_hint)
    ABSL_UNLOCK_FUNCTION(mu_) {
  PostLockWork post;
  bool keep_reading = false;
  size_t consumed_total = slen;
  bool offload_buffered_tail = false;
  bool want_pause_induced = false;
  bool want_pause_has_buffered = false;
  if (GPR_UNLIKELY(closed_)) {
    read_done_ = true;
    MaybeDropEndpointLocked(post);
  } else {
    if (slen >= read_hint_) {
      read_hint_ = std::min(read_hint_ * 2, kMaxReadHintBytes);
    } else if (slen * 4 < read_hint_) {
      read_hint_ = std::max(read_hint_ / 2, kMinReadHintBytes);
    }
    active_post_ = &post;
    current_read_slice_ = s0;
    size_t need = 1;
    size_t out_len = 0;
    uint8_t has_effects = 0;
    if (channelz_socket_ro_ != nullptr && from_idx > 0) {
      post.cz_msgs_recvd += static_cast<uint32_t>(from_idx);
    }
    bool wrote_fc = (from_idx == count && consumed == slen);
    for (size_t i = from_idx; i < count; ++i) {
      const H2RustStreamMsg& m = msgs[i];
      H2RustDataChunk c{m.lpm_ptr, m.id, static_cast<uint32_t>(m.data_len)};
      if (DeliverSingleDataChunkLocked(c, /*in_rust_cb=*/false)) {
        wrote_fc = true;
      }
    }
    consumed_total = consumed;
    uint8_t batch_read_flags = 0;
    size_t batch_data_bytes = consumed;
    const bool check_http1 =
        GPR_UNLIKELY(is_client_ && !peer_settings_received_);
    if (!is_client_ && !closed_) {
      if (GPR_UNLIKELY(pressure_check_countdown_ == 0)) {
        RefreshMemoryPressureLocked();
      } else {
        --pressure_check_countdown_;
      }
    }
    if (consumed < slen) {
      H2RustDataChunk chunks[kMaxBatchedDataChunks];
      H2RustReadBatch batch{};
      batch.chunks = chunks;
      batch.chunks_cap = kMaxBatchedDataChunks;
      batch.min_read_size = 1;
      batch.event_cb = &OnBorrowedEvent;
      batch.flush_chunks_cb = &OnFlushDataChunks;
      batch.ctx = this;
      has_effects = h2rust_feed_bytes_batched(handle_, ptr + consumed,
                                              slen - consumed, &batch,
                                              /*finish=*/1);
      need = batch.min_read_size;
      out_len = batch.output_len;
      if (GPR_UNLIKELY(has_pending_disconnect_)) {
        FlushPendingDisconnectLocked(has_effects, wrote_fc);
        consumed_total = slen;
      } else {
        if (GPR_UNLIKELY(batch.chunk_count > 0)) {
          if (DeliverBatchedDataChunksLocked(chunks, batch.chunk_count,
                                             /*in_rust_cb=*/false)) {
            wrote_fc = true;
          }
        }
        consumed_total = consumed + batch.consumed_bytes;
        batch_read_flags = batch.read_flags;
        batch_data_bytes += batch.data_bytes;
      }
    } else {
      has_effects = h2rust_flush(handle_);
      need = h2rust_min_read_size(handle_);
      out_len = h2rust_output_len(handle_);
    }
    if (GPR_UNLIKELY(
            ping_sent_since_read_ &&
            (count > 0 ||
             (batch_read_flags & H2RUST_READ_FLAG_SAW_DATA_OR_HEADERS) != 0))) {
      NotePingDataReadLocked();
    }
    if (GPR_UNLIKELY(!pending_imm_consumed_.empty())) {
      FlushPendingImmConsumedLocked();
      wrote_fc = true;
    }
    if (GPR_UNLIKELY(!pending_min_progress_.empty())) {
      FlushPendingMinProgressLocked();
      wrote_fc = true;
    }
    if (GPR_UNLIKELY(!pending_stream_cancels_.empty())) {
      FlushPendingStreamCancelsLocked();
      wrote_fc = true;
    }
    if (GPR_UNLIKELY(pending_shrink_fc_recheck_ ||
                     !pending_drain_recheck_.empty())) {
      FlushPendingFcRechecksLocked(post);
      wrote_fc = true;
    }
    current_read_slice_ = nullptr;
    active_post_ = nullptr;
    ExtractPendingDeliveriesLocked();
    const size_t total_bdp_bytes = small_read_bdp_bytes_ + batch_data_bytes;
    small_read_bdp_bytes_ = 0;
    if (GPR_UNLIKELY(total_bdp_bytes > 0 && bdp_probe_enabled_) && !closed_) {
      bdp_estimator_->AddIncomingBytes(static_cast<int64_t>(total_bdp_bytes));
      if (GPR_UNLIKELY(bdp_ping_blocked_)) {
        ScheduleBdpPingLocked(post);
        out_len = h2rust_output_len(handle_);
      }
    }
    if (!is_client_ && !closed_) {
      if (GPR_UNLIKELY(high_memory_pressure_)) {
        const uint32_t rej = H2RustTakeHighPressureRejects(handle_);
        if (rej > 0 && rq_telemetry_storage_ != nullptr) {
          for (uint32_t i = 0; i < rej; ++i) {
            rq_telemetry_storage_->Increment(
                ResourceQuotaDomain::kCallsRejected);
          }
        }
      }
      UpdateMaxConcurrentStreamsFromStreamQuotaLocked(has_effects, out_len);
    }
    if (GPR_UNLIKELY(check_http1 && transport_close_status_.ok() &&
                     h2rust_is_closed(handle_) != 0 &&
                     !peer_settings_received_)) {
      absl::Status http1 =
          TryDetectHttp1ServerResponse(ee_read_buf_.c_slice_buffer());
      if (!http1.ok()) {
        transport_close_status_ = std::move(http1);
      }
    }
    MaybeMaintainReclaimersLocked();
    if (GPR_UNLIKELY(has_effects != 0)) {
      DrainEventsLocked(post);
      out_len = h2rust_output_len(handle_);
      need = h2rust_min_read_size(handle_);
    } else {
      out_len = h2rust_output_len(handle_);
    }
    const size_t pending_write_len =
        out_len +
        (GPR_UNLIKELY(has_pending_write_buf_) ? pending_write_buf_len_ : 0);
    if (GPR_UNLIKELY(pending_write_len > 0)) {
      if (out_len > 0) {
        CheckUrgentControlLocked();
      }
      MaybeStartWriteWithLenLocked(post, pending_write_len);
    }
    MaybeDropEndpointLocked(post);
    keep_reading = !closed_ && ee_endpoint_ != nullptr;
    if (keep_reading) {
      if (GPR_UNLIKELY((batch_read_flags & H2RUST_READ_FLAG_PAUSE_INDUCED) !=
                           0 &&
                       write_in_flight_ != 0)) {
        want_pause_induced = true;
        want_pause_has_buffered = (consumed_total < slen);
        next_ep.reset();
      } else {
        if (next_ep == nullptr) {
          next_ep = ee_endpoint_;
        }
        if (need == 0) need = 1;
        next_hint = std::max(need, read_hint_);
        if (GPR_UNLIKELY(consumed_total < slen)) {
          offload_buffered_tail = true;
        }
      }
    } else {
      next_ep.reset();
      read_done_ = true;
    }
  }
  mu_.unlock();
  if (GPR_LIKELY(consumed_total >= slen)) {
    ee_read_buf_.Clear();
  } else if (consumed_total > 0) {
    grpc_slice_buffer discard_sb;
    grpc_slice_buffer_init(&discard_sb);
    grpc_slice_buffer_move_first(ee_read_buf_.c_slice_buffer(), consumed_total,
                                 &discard_sb);
    grpc_slice_buffer_destroy(&discard_sb);
  }
  if (!deliver_server_unaries_.empty()) {
    for (auto& u : deliver_server_unaries_) {
      SpawnServerOutbound(u.sid, std::move(u.initiator), std::move(u.handler),
                          u.msg.Materialize().release(),
                          /*eos=*/true);
    }
    deliver_server_unaries_.clear();
  }
  if (GPR_UNLIKELY(!deliver_server_starts_.empty())) {
    DeliverSlowServerStarts();
  }
  if (has_stream_deliveries_) {
    DeliverStreamWork();
  }
  if (!deliver_client_unaries_.empty()) {
    for (auto& u : deliver_client_unaries_) {
      DeliverFastClientUnary(std::move(u.handler), u.fast_init_md, u.msg);
    }
    deliver_client_unaries_.clear();
  }
  if (GPR_UNLIKELY(!deliver_client_deliveries_.empty())) {
    DeliverSlowClientDeliveries();
  }
  ExecutePostLockWork(post);
  if (GPR_UNLIKELY(want_pause_induced)) {
    return CommitPausedInducedRead(want_pause_has_buffered, next_ep, next_hint);
  }
  if (GPR_UNLIKELY(offload_buffered_tail)) {
    offload_read_ep_ = std::move(next_ep);
    offload_read_hint_ = next_hint;
    event_engine_->Run([self = this]() {
      ExecCtx exec_ctx;
      auto ep = std::move(self->offload_read_ep_);
      self->DriveReads(std::move(ep), self->offload_read_hint_,
                       /*has_buffered_read=*/true);
    });
    return 2;
  }
  return keep_reading ? 1 : 0;
}

H2RUST_NOINLINE int H2RustCore::ProcessSmallStreamRead(
    const grpc_slice* s0, const uint8_t* ptr, size_t slen,
    std::shared_ptr<EventEngine::Endpoint>& next_ep, size_t& next_hint,
    bool allow_early_rearm) {
  if (GPR_UNLIKELY(max_recv_msg_len_ < ServerCallCold::kFast0MaxBytes)) {
    return -1;
  }
  H2RustStreamMsg msgs[kMaxBatchedDataChunks];
  struct alignas(PendingPumpWake) RawWakeSlot {
    unsigned char bytes[sizeof(PendingPumpWake)];
  };
  static_assert(sizeof(RawWakeSlot) == sizeof(PendingPumpWake));
  static_assert(alignof(RawWakeSlot) == alignof(PendingPumpWake));
  RawWakeSlot wakes_raw[kMaxBatchedDataChunks];
  PendingPumpWake* wakes = reinterpret_cast<PendingPumpWake*>(wakes_raw);
  size_t wn = 0;
  Waker single_waker;
  bool did_single = false;
  bool need_slow = false;
  size_t count = 0;
  size_t slow_from = 0;
  size_t slow_consumed = slen;
  mu_.lock();
  if (GPR_UNLIKELY(closed_ || ee_endpoint_ == nullptr)) {
    mu_.unlock();
    return -1;
  }
  if (GPR_UNLIKELY(keepalive_need_read_mark_)) {
    NoteKeepaliveReadActivityLocked();
  }
  const uint64_t packed = h2rust_feed_small_stream_fast(
      handle_, ptr, slen, msgs, kMaxBatchedDataChunks);
  if (GPR_UNLIKELY(packed == 0)) {
    return FinishSlowSmallStreamReadAndUnlock(s0, ptr, slen, msgs,
                                              /*count=*/0, /*from_idx=*/0,
                                              /*consumed=*/0, next_ep,
                                              next_hint);
  }
  if (GPR_UNLIKELY(ping_sent_since_read_)) {
    NotePingDataReadLocked();
  }
  const uint32_t init_win =
      local_init_stream_window_.load(std::memory_order_relaxed);
  const uint64_t fast_fc_limit =
      (init_win >= 4096 && conn_recv_bytes_ < (local_init_conn_window_ / 2))
          ? (init_win / 2)
          : 0;
  if (packed == ((uint64_t{1} << 63) | 1u)) {
    count = 1;
    const H2RustStreamMsg& m = msgs[0];
    const uint32_t data_len = static_cast<uint32_t>(m.data_len);
    if (is_client_) {
      ClientCallState* cs = FindClientByCallId(m.id);
      ClientCallCold* cold =
          GPR_LIKELY(cs != nullptr && cs->fast_pump_ready &&
                     m.mlen <= ClientMaxRecvMsgLen(cs->has_custom_max_recv,
                                                   cs->handler))
              ? cs->cold.get()
              : nullptr;
      if (GPR_LIKELY(cold != nullptr &&
                     cold->recv_bytes + data_len < fast_fc_limit)) {
        client_calls_.OnStreamMsgRecvd(*cs);
        cold->recv_bytes += data_len;
        conn_recv_bytes_ += data_len;
        cold->uncredited_recv_bytes += data_len;
        cold->uncredited_msg_bytes += data_len;
        single_waker = cold->PushSmallFastSingle(
            m.cmp != 0, m.lpm_ptr + kGrpcLpmHeaderSize, m.mlen, 0);
        if (GPR_UNLIKELY(cs->has_call_tracer && cs->handler.has_value())) {
          RecordCallIncomingBytes(cs->handler->arena(), 9 + kGrpcLpmHeaderSize,
                                  m.mlen, 0);
        }
        const char* ph = cold->party_hint;
        if (GPR_LIKELY(ph != nullptr)) {
          H2RUST_PREFETCH_WRITE(ph);
          H2RUST_PREFETCH_WRITE(ph + 64);
          H2RUST_PREFETCH_WRITE(ph + 128);
        }
        did_single = true;
      } else {
        need_slow = true;
        slow_from = 0;
      }
    } else {
      ServerCallState* ss = server_calls_.Find(m.id);
      ServerCallCold* cold = GPR_LIKELY(ss != nullptr && ss->fast_pump_ready)
                                 ? ss->cold.get()
                                 : nullptr;
      if (GPR_LIKELY(cold != nullptr &&
                     cold->recv_bytes + data_len < fast_fc_limit)) {
        server_calls_.OnStreamMsgRecvd(*ss);
        RecordCallConcurrencyLocked(server_calls_.size(),
                                    server_calls_.ActiveWorkSize());
        cold->recv_bytes += data_len;
        conn_recv_bytes_ += data_len;
        cold->uncredited_recv_bytes += data_len;
        cold->uncredited_msg_bytes += data_len;
        single_waker = cold->PushSmallFastSingle(
            m.cmp != 0, m.lpm_ptr + kGrpcLpmHeaderSize, m.mlen, 0);
        if (GPR_UNLIKELY(ss->has_call_tracer)) {
          RecordCallIncomingBytes(ss->initiator.arena(), 9 + kGrpcLpmHeaderSize,
                                  m.mlen, 0);
        }
        const char* ph = cold->party_hint;
        if (GPR_LIKELY(ph != nullptr)) {
          H2RUST_PREFETCH_WRITE(ph);
          H2RUST_PREFETCH_WRITE(ph + 64);
          H2RUST_PREFETCH_WRITE(ph + 128);
        }
        did_single = true;
      } else {
        need_slow = true;
        slow_from = 0;
      }
    }
  } else {
    const bool all_clean = (packed >> 63) != 0;
    count = static_cast<size_t>(packed & 0xffffu);
    slow_consumed =
        all_clean ? slen
                  : static_cast<size_t>((packed >> 16) & 0x7fffffffffffULL);
    void* colds[kMaxBatchedDataChunks];
    size_t resolved_n = 0;
    bool wrote_fc = false;
    if (is_client_) {
      for (size_t i = 0; i < count; ++i) {
        ClientCallState* cs = FindClientByCallId(msgs[i].id);
        if (GPR_UNLIKELY(cs == nullptr || !cs->fast_pump_ready ||
                         msgs[i].mlen >
                             ClientMaxRecvMsgLen(cs->has_custom_max_recv,
                                                 cs->handler))) {
          need_slow = true;
          slow_from = i;
          break;
        }
        client_calls_.OnStreamMsgRecvd(*cs);
        if (GPR_UNLIKELY(cs->has_call_tracer && cs->handler.has_value())) {
          RecordCallIncomingBytes(cs->handler->arena(), 9 + kGrpcLpmHeaderSize,
                                  msgs[i].mlen, 0);
        }
        char* cp = reinterpret_cast<char*>(cs->cold.get());
        H2RUST_PREFETCH_WRITE(cp);
        H2RUST_PREFETCH_WRITE(cp + 64);
        colds[resolved_n++] = cp;
      }
      for (size_t i = 0; i < resolved_n; ++i) {
        auto* cold = static_cast<ClientCallCold*>(colds[i]);
        const H2RustStreamMsg& m = msgs[i];
        const uint32_t data_len = static_cast<uint32_t>(m.data_len);
        const uint64_t new_recv = cold->recv_bytes + data_len;
        cold->recv_bytes = new_recv;
        conn_recv_bytes_ += data_len;
        uint32_t defer_bytes = 0;
        if (GPR_LIKELY(new_recv < fast_fc_limit)) {
          cold->uncredited_recv_bytes += data_len;
          cold->uncredited_msg_bytes += data_len;
        } else {
          defer_bytes = ConsumeSlowRecvFcLocked(
              m.id, data_len, cold->recv_bytes, cold->uncredited_recv_bytes,
              cold->uncredited_msg_bytes, /*in_rust_cb=*/false, wrote_fc);
        }
        cold->PushSmallFastToBuf(m.cmp != 0, m.lpm_ptr + kGrpcLpmHeaderSize,
                                 m.mlen, defer_bytes, wakes, wn);
      }
    } else {
      for (size_t i = 0; i < count; ++i) {
        ServerCallState* ss = server_calls_.Find(msgs[i].id);
        if (GPR_UNLIKELY(ss == nullptr || !ss->fast_pump_ready)) {
          need_slow = true;
          slow_from = i;
          break;
        }
        server_calls_.OnStreamMsgRecvd(*ss);
        if (GPR_UNLIKELY(ss->has_call_tracer)) {
          RecordCallIncomingBytes(ss->initiator.arena(), 9 + kGrpcLpmHeaderSize,
                                  msgs[i].mlen, 0);
        }
        char* cp = reinterpret_cast<char*>(ss->cold.get());
        H2RUST_PREFETCH_WRITE(cp);
        H2RUST_PREFETCH_WRITE(cp + 64);
        colds[resolved_n++] = cp;
      }
      if (GPR_LIKELY(resolved_n > 0)) {
        RecordCallConcurrencyLocked(server_calls_.size(),
                                    server_calls_.ActiveWorkSize());
      }
      for (size_t i = 0; i < resolved_n; ++i) {
        auto* cold = static_cast<ServerCallCold*>(colds[i]);
        const H2RustStreamMsg& m = msgs[i];
        const uint32_t data_len = static_cast<uint32_t>(m.data_len);
        const uint64_t new_recv = cold->recv_bytes + data_len;
        cold->recv_bytes = new_recv;
        conn_recv_bytes_ += data_len;
        uint32_t defer_bytes = 0;
        if (GPR_LIKELY(new_recv < fast_fc_limit)) {
          cold->uncredited_recv_bytes += data_len;
          cold->uncredited_msg_bytes += data_len;
        } else {
          defer_bytes = ConsumeSlowRecvFcLocked(
              m.id, data_len, cold->recv_bytes, cold->uncredited_recv_bytes,
              cold->uncredited_msg_bytes, /*in_rust_cb=*/false, wrote_fc);
        }
        cold->PushSmallFastToBuf(m.cmp != 0, m.lpm_ptr + kGrpcLpmHeaderSize,
                                 m.mlen, defer_bytes, wakes, wn);
      }
    }
    if (GPR_UNLIKELY(need_slow || !all_clean || wrote_fc)) {
      if (!need_slow) {
        need_slow = true;
        slow_from = count;
      }
      for (size_t k = 0; k < wn; ++k) {
        pending_pump_wakers_.emplace_back(std::move(wakes[k].waker),
                                          wakes[k].party_hint);
        wakes[k].~PendingPumpWake();
      }
      wn = 0;
    } else if (GPR_LIKELY(wn > 0 && deliver_offload_mode_.load(
                                        std::memory_order_relaxed) == 0)) {
      const char* p0 = wakes[0].party_hint;
      if (GPR_LIKELY(p0 != nullptr)) {
        H2RUST_PREFETCH_WRITE(p0);
        H2RUST_PREFETCH_WRITE(p0 + 64);
        H2RUST_PREFETCH_WRITE(p0 + 128);
      }
      if (wn > 1) {
        const char* p1 = wakes[1].party_hint;
        if (GPR_LIKELY(p1 != nullptr)) {
          H2RUST_PREFETCH_WRITE(p1);
          H2RUST_PREFETCH_WRITE(p1 + 64);
          H2RUST_PREFETCH_WRITE(p1 + 128);
        }
      }
    }
  }
  if (GPR_UNLIKELY(++small_read_maint_ctr_ >= 64)) {
    small_read_maint_ctr_ = 0;
    if (!need_slow) {
      need_slow = true;
      slow_from = count;
      if (did_single) {
        if (!single_waker.is_unwakeable()) {
          pending_pump_wakers_.emplace_back(std::move(single_waker), nullptr);
        }
        did_single = false;
      } else if (wn > 0) {
        for (size_t k = 0; k < wn; ++k) {
          pending_pump_wakers_.emplace_back(std::move(wakes[k].waker),
                                            wakes[k].party_hint);
          wakes[k].~PendingPumpWake();
        }
        wn = 0;
      }
    }
  }
  if (GPR_UNLIKELY(need_slow)) {
    return FinishSlowSmallStreamReadAndUnlock(s0, ptr, slen, msgs, count,
                                              slow_from, slow_consumed, next_ep,
                                              next_hint);
  }
  small_read_bdp_bytes_ += slen;
  if (GPR_UNLIKELY(read_hint_ > kMinReadHintBytes && slen * 4 < read_hint_)) {
    read_hint_ = std::max(read_hint_ / 2, kMinReadHintBytes);
  }
  if (next_ep == nullptr) {
    next_ep = ee_endpoint_;
  }
  next_hint = read_hint_;
  mu_.unlock();
  if (channelz_socket_ro_ != nullptr && count > 0) {
    channelz_socket_ro_->RecordMessagesReceived(static_cast<uint32_t>(count));
  }
  ee_read_buf_.Clear();
  if (did_single) {
    if (GPR_LIKELY(!single_waker.is_unwakeable())) {
      single_waker.Wakeup();
    }
    return 1;
  }
  if (GPR_UNLIKELY(wn >= 8)) {
    if (GPR_UNLIKELY(deliver_offload_mode_.load(std::memory_order_relaxed) !=
                     0)) {
      if (GPR_LIKELY((++deliver_sample_ctr_ & 2047u) != 0)) {
        DispatchPumpWakesOnEventEngine(event_engine_.get(), wakes, wn);
        return 1;
      }
      DeliverPumpWakersTimedInline(wakes, wn);
      return 1;
    }
    if (GPR_UNLIKELY((++deliver_sample_ctr_ & 31u) == 0)) {
      DeliverPumpWakersTimedInline(wakes, wn);
      return 1;
    }
  }
  int ret_rc = 1;
  RefCountedPtr<H2RustCore> early_rearm_keep_alive;
  if (GPR_LIKELY(allow_early_rearm && wn >= 2 && next_ep != nullptr)) {
    early_rearm_keep_alive = Ref();
    EventEngine::Endpoint::ReadArgs read_args;
    read_args.set_read_hint_bytes(static_cast<int64_t>(next_hint));
    std::shared_ptr<EventEngine::Endpoint> ep_rearm = std::move(next_ep);
    bool completed = ep_rearm->Read(
        [self = this](absl::Status st) {
          if (GPR_LIKELY(ExecCtx::Get() != nullptr)) {
            self->OnAsyncReadComplete(std::move(st));
          } else {
            ExecCtx exec_ctx;
            self->OnAsyncReadComplete(std::move(st));
          }
        },
        &ee_read_buf_, read_args);
    if (!completed) {
      ep_rearm.reset();
      ret_rc = 2;
    } else {
      next_ep = std::move(ep_rearm);
      ret_rc = 3;
    }
  }
  for (size_t i = 0; i < wn; ++i) {
    if (i + 2 < wn) {
      const char* p2 = wakes[i + 2].party_hint;
      if (GPR_LIKELY(p2 != nullptr)) {
        H2RUST_PREFETCH_WRITE(p2);
        H2RUST_PREFETCH_WRITE(p2 + 64);
        H2RUST_PREFETCH_WRITE(p2 + 128);
      }
    }
    wakes[i].waker.Wakeup();
  }
  return ret_rc;
}

H2RUST_COLD_NOINLINE void H2RustCore::DeliverPumpWakersTimedInline(
    PendingPumpWake* items, size_t n) {
  const auto t0 = std::chrono::steady_clock::now();
  for (size_t i = 0; i < n; ++i) {
    if (i + 2 < n) {
      const char* p2 = items[i + 2].party_hint;
      if (GPR_LIKELY(p2 != nullptr)) {
        H2RUST_PREFETCH_WRITE(p2);
        H2RUST_PREFETCH_WRITE(p2 + 64);
      }
    }
    items[i].waker.Wakeup();
  }
  const int64_t dt_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() - t0)
                            .count();
  const int64_t n64 = static_cast<int64_t>(n);
  if (deliver_offload_mode_.load(std::memory_order_relaxed) == 0) {
    if (dt_ns >= n64 * 10000) {
      if (++deliver_slow_streak_ >= 3) {
        deliver_offload_mode_.store(1, std::memory_order_relaxed);
        deliver_fast_streak_ = 0;
      }
    } else {
      deliver_slow_streak_ = 0;
    }
  } else {
    if (dt_ns < n64 * 6000) {
      if (++deliver_fast_streak_ >= 3) {
        deliver_offload_mode_.store(0, std::memory_order_relaxed);
        deliver_slow_streak_ = 0;
      }
    } else {
      deliver_fast_streak_ = 0;
    }
  }
}

}  // namespace h2rust
}  // namespace grpc_core
