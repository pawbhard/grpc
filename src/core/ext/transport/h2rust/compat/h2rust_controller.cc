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

void H2RustCore::PerformOp(grpc_transport_op* op) {
  PostLockWork post;
  grpc_closure* on_consumed = op->on_consumed;
  grpc_closure* ping_on_init = op->send_ping.on_initiate;
  grpc_closure* ping_on_ack = op->send_ping.on_ack;
  OrphanablePtr<ConnectivityStateWatcherInterface> start_watch =
      std::move(op->start_connectivity_watch);
  ConnectivityStateWatcherInterface* stop_watch = op->stop_connectivity_watch;
  grpc_connectivity_state start_watch_state =
      op->start_connectivity_watch_state;
  const bool do_disconnect = !op->disconnect_with_error.ok();
  const bool do_goaway = !op->goaway_error.ok();
  bool ping_init_failed = false;
  bool ping_ack_failed = false;

  {
    MutexLock lock(mu_);
    if (start_watch != nullptr) {
      state_tracker_.AddWatcher(start_watch_state, std::move(start_watch));
    }
    if (stop_watch != nullptr) {
      state_tracker_.RemoveWatcher(stop_watch);
    }
    if (do_goaway && !closed_) {
      force_flush_write_ = true;
      write_fast_coalesce_ok_ = false;
      const absl::string_view msg = op->goaway_error.message();
      // Server graceful GOAWAY ping is managed solely by Rust's
      // GoawayManager + TIMER_GRACEFUL_GOAWAY; keep it decoupled from
      // C++ inflight_pings_ / OnPingTimeout so draining RPCs are never
      // aborted with ENHANCE_YOUR_CALM.
      if (!is_client_ && !graceful_goaway_sent_) {
        graceful_goaway_sent_ = true;
      }
      H2RustStartGoaway(handle_, /*immediate=*/false, 0,
                        reinterpret_cast<const uint8_t*>(msg.data()),
                        msg.size());
    }
    if (do_disconnect && !closed_) {
      force_flush_write_ = true;
      write_fast_coalesce_ok_ = false;
      if (transport_close_status_.ok()) {
        transport_close_status_ = op->disconnect_with_error;
      }
      const absl::string_view msg = op->disconnect_with_error.message();
      H2RustDisconnect(handle_, 0x0,
                       reinterpret_cast<const uint8_t*>(msg.data()),
                       msg.size());
    }
    if (ping_on_init != nullptr || ping_on_ack != nullptr) {
      if (!closed_) {
        if (ping_on_init != nullptr) {
          pending_ping_init_.push_back(ping_on_init);
        }
        if (ping_on_ack != nullptr) {
          pending_ping_ack_.push_back(ping_on_ack);
        }
        ping_requested_ = true;
        MaybeInitiatePingLocked(post);
      } else {
        if (ping_on_init != nullptr) {
          ping_init_failed = true;
        }
        if (ping_on_ack != nullptr) {
          ping_ack_failed = true;
        }
      }
    }
    if (GPR_UNLIKELY(h2rust_flush(handle_) != 0)) {
      DrainEventsLocked(post);
    }
    MaybeStartWriteLocked(post);
    MaybeDropEndpointLocked(post);
  }
  if (ping_init_failed) {
    ExecCtx::Run(DEBUG_LOCATION, ping_on_init,
                 absl::UnavailableError("transport closed"));
  }
  if (ping_ack_failed) {
    ExecCtx::Run(DEBUG_LOCATION, ping_on_ack,
                 absl::UnavailableError("transport closed"));
  }
  if (on_consumed != nullptr) {
    ExecCtx::Run(DEBUG_LOCATION, on_consumed, absl::OkStatus());
  }
  ExecutePostLockWork(post);
}

void H2RustCore::StartWatch(RefCountedPtr<Transport::StateWatcher> watcher) {
  bool run_disconnect = false;
  PostLockWork post;
  {
    MutexLock lock(mu_);
    if (closed_) {
      run_disconnect = true;
    } else {
      watcher_ = watcher;
      last_reported_max_concurrent_streams_.reset();
      if (is_client_ && peer_settings_received_) {
        MaybeNotifyStateWatcherOfPeerMaxConcurrentStreamsLocked(post);
      }
    }
  }
  if (run_disconnect) {
    event_engine_->Run([w = std::move(watcher)]() {
      ExecCtx exec_ctx;
      w->OnDisconnect(absl::UnavailableError("h2rust transport closed"), {});
    });
  }
  ExecutePostLockWork(post);
}

void H2RustCore::StopWatch(RefCountedPtr<Transport::StateWatcher> watcher) {
  RefCountedPtr<Transport::StateWatcher> old;
  {
    MutexLock lock(mu_);
    if (watcher_ == watcher) {
      old = std::move(watcher_);
      last_reported_max_concurrent_streams_.reset();
    }
  }
}

void H2RustCore::Orphan() {
  PostLockWork post;
  bool draining = false;
  {
    MutexLock lock(mu_);
    if (!closed_) {
      if (is_client_ && peer_goaway_graceful_ && !client_calls_.empty()) {
        close_when_idle_ = true;
        draining = true;
      } else {
        force_flush_write_ = true;
        write_fast_coalesce_ok_ = false;
        H2RustDisconnect(handle_, H2ErrCode(http2::Http2ErrorCode::kNoError));
        if (GPR_UNLIKELY(h2rust_flush(handle_) != 0)) {
          DrainEventsLocked(post);
        }
        MaybeStartWriteLocked(post);
      }
    }
    if (!draining) {
      if (memory_owner_.is_valid()) {
        auto drop_res = std::move(self_reservation_);
        self_reservation_.reset();
        auto drop_mo = std::move(memory_owner_);
        post.PushAction(
            [res = std::move(drop_res), mo = std::move(drop_mo)]() mutable {
              res.reset();
              mo.Reset();
            });
      }
      MaybeDropEndpointLocked(post);
    }
  }
  if (!draining) {
    channelz_data_source_.reset();
  }
  ExecutePostLockWork(post);
}

H2RUST_COLD_NOINLINE void H2RustCore::OnWriteFlushWindowEndLocked()
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  const uint32_t cur_open = static_cast<uint32_t>(
      is_client_ ? client_calls_.size() : server_calls_.size());
  const uint32_t prev_peak = prev_window_peak_calls_;
  prev_window_peak_calls_ = cur_window_peak_calls_;
  const uint32_t win_sum = sum_window_flush_active_;
  const uint32_t win_peak_active = cur_window_peak_active_;
  sum_window_flush_active_ = 0;
  cur_window_peak_active_ = 0;
  cur_window_peak_calls_ = cur_open;
  flushes_in_window_ = 0;
  const uint32_t open_streams = static_cast<uint32_t>(
      is_client_ ? client_calls_.StreamCalls() : server_calls_.StreamCalls());
  // Server-side ActiveWorkSize spans only handler execution (~40 us) and
  // drains N->1 across partial flushes during bootstrap, so use slightly
  // gentler server sparsity cutoffs (30 / 2x) than client (34 / 4x).
  const uint32_t min_sum = is_client_ ? 34 : 30;
  const uint32_t stream_mult = is_client_ ? 4 : 2;
  const bool sparse_stream_pool =
      open_streams > 0 && win_sum < 256 && win_sum < open_streams * stream_mult;
  const bool is_sparse = win_sum < min_sum || sparse_stream_pool;
  uint8_t target_tier = 0;
  if (!is_sparse) {
    if (win_peak_active < 12) {
      target_tier = 1;
    } else if (win_peak_active < 50) {
      target_tier = 2;
    } else {
      target_tier = 3;
    }
  }
  if (target_tier < coalesce_tier_) {
    // Drop down immediately when sustained load eases (prevents bistable
    // open-loop lock-in after transient OS stalls).
    coalesce_tier_ = target_tier;
    dense_windows_ = 0;
  } else if (target_tier > coalesce_tier_) {
    // Step up from tier 0 to tier 1 only after 6 dense windows so
    // transient OS-stall bursts drain at 0 us; at tier 1 (500 us), any
    // open-loop backlog drains in ~1.5 ms and self-heals back to tier 0,
    // while sustained dense traffic reaches target_tier after 3 windows.
    const uint8_t needed = (coalesce_tier_ == 0) ? 6 : 3;
    if (++dense_windows_ >= needed) {
      coalesce_tier_ = (coalesce_tier_ == 0) ? 1 : target_tier;
      dense_windows_ = 0;
    }
  } else {
    dense_windows_ = 0;
  }
  // Require two consecutive identical open-call peak windows plus active
  // coalescing before enabling instant full-wave flush on mid/low
  // concurrency (8..49, e.g. 64x10 or 64x16); at high concurrency (>= 50),
  // keep pure pacer-paced writes off Call Party threads.
  if (coalesce_tier_ >= 1 && prev_window_peak_calls_ >= 8 &&
      (prev_window_peak_calls_ < 50 || open_streams >= 8) &&
      prev_window_peak_calls_ == prev_peak &&
      cur_window_peak_calls_ <= prev_window_peak_calls_ &&
      win_peak_active >= 8) {
    write_fast_flush_calls_ = prev_window_peak_calls_;
  } else {
    write_fast_flush_calls_ = UINT32_MAX;
  }
}

H2RUST_NOINLINE void H2RustCore::MaybeDropEndpointSlowLocked(PostLockWork& post)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (write_in_flight_ || post.ep_for_write != nullptr) return;
  if (loops_spawned_ && ee_endpoint_ != nullptr &&
      (has_pending_write_buf_ || h2rust_output_len(handle_) > 0)) {
    return;
  }
  CancelWriteCoalesceTimerLocked();
  if (GPR_UNLIKELY(has_pending_write_buf_)) {
    ClearPendingZcFramesLocked();
  }
  if (ee_endpoint_ != nullptr) {
    post.EnsureSlow().drop_ep = std::move(ee_endpoint_);
    ee_endpoint_.reset();
  }
  initial_read_buf_.Clear();
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::ExecutePostLockWorkSlow(
    PostLockWork& post) {
  FlushPostChannelzCounters(post);
  if (GPR_UNLIKELY(post.slow != nullptr)) {
    auto slow = std::move(post.slow);
    if (slow->spawn_fc_party != nullptr) {
      SpawnFcLoop(std::move(slow->spawn_fc_party));
    }
    if (!slow->fc_waker.is_unwakeable()) {
      auto w = std::move(slow->fc_waker);
      w.Wakeup();
    }
    for (auto& fn : slow->actions) {
      fn();
    }
    slow->actions.clear();
    if (post.ep_for_write != nullptr) {
      EventEngine::Endpoint* ep = post.ep_for_write;
      post.ep_for_write = nullptr;
      DriveWrites(ep);
    }
    slow->drop_ep.reset();
    return;
  }
  if (post.ep_for_write != nullptr) {
    EventEngine::Endpoint* ep = post.ep_for_write;
    post.ep_for_write = nullptr;
    DriveWrites(ep);
  }
}

void H2RustCore::OnWriteCoalesceTimer(uint64_t gen) {
  PostLockWork post;
  {
    MutexLock lock(mu_);
    if (!write_coalesce_armed_ || write_coalesce_timer_gen_ != gen) return;
    write_coalesce_armed_ = false;
    write_fast_coalesce_ok_ = false;
    write_coalesce_timer_ = EventEngine::TaskHandle::kInvalid;
    write_coalesce_timer_fired_ = true;
    if (write_in_flight_) {
      force_flush_write_ = true;
      return;
    }
    MaybeStartWriteLocked(post);
    MaybeDropEndpointLocked(post);
  }
  ExecutePostLockWork(post);
}

void H2RustCore::OnProtocolTimer(uint32_t tid, size_t slot, uint64_t gen) {
  PostLockWork post;
  {
    MutexLock lock(mu_);
    if (timer_gen_[slot] != gen) return;
    timers_[slot] = EventEngine::TaskHandle::kInvalid;
    H2RustOnTimer(handle_, tid);
    if (GPR_UNLIKELY(h2rust_flush(handle_) != 0)) {
      DrainEventsLocked(post);
    }
    MaybeStartWriteLocked(post);
    MaybeDropEndpointLocked(post);
  }
  ExecutePostLockWork(post);
}

Duration H2RustCore::NextAllowedPingIntervalLocked() const
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (is_client_) {
    return (!keepalive_permit_without_calls_ && client_calls_.empty())
               ? Duration::Hours(2)
               : Duration::Seconds(1);
  }
  if (!graceful_goaway_sent_) {
    return keepalive_time_ == Duration::Infinity() ? Duration::Seconds(20)
                                                   : keepalive_time_ / 2;
  }
  return Duration::Zero();
}

void H2RustCore::ArmKeepaliveTimerLocked(Duration delay)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (closed_ || keepalive_state_ == KeepaliveState::kDisabled ||
      keepalive_state_ == KeepaliveState::kDying) {
    return;
  }
  CancelKeepaliveTimerLocked();
  keepalive_need_read_mark_ = true;
  const uint64_t gen = ++keepalive_timer_gen_;
  if (GPR_UNLIKELY(keepalive_exact_read_ts_)) {
    keepalive_armed_at_ = Timestamp::Now();
  }
  keepalive_timer_ = event_engine_->RunAfter(delay, [self = Ref(), gen]() {
    ExecCtx exec_ctx;
    self->OnKeepaliveTimer(gen);
  });
}

void H2RustCore::CancelKeepaliveTimerLocked()
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  ++keepalive_timer_gen_;
  if (keepalive_timer_ != EventEngine::TaskHandle::kInvalid) {
    event_engine_->Cancel(keepalive_timer_);
    keepalive_timer_ = EventEngine::TaskHandle::kInvalid;
  }
}

void H2RustCore::ArmKeepaliveWatchdogTimerLocked()
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (closed_ || keepalive_state_ != KeepaliveState::kPinging ||
      keepalive_timeout_ == Duration::Infinity()) {
    return;
  }
  if (keepalive_watchdog_timer_ != EventEngine::TaskHandle::kInvalid) {
    return;
  }
  const uint64_t gen = ++keepalive_watchdog_gen_;
  keepalive_watchdog_timer_ =
      event_engine_->RunAfter(keepalive_timeout_, [self = Ref(), gen]() {
        ExecCtx exec_ctx;
        self->OnKeepaliveTimeout(gen);
      });
}

void H2RustCore::CancelKeepaliveWatchdogTimerLocked()
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  ++keepalive_watchdog_gen_;
  if (keepalive_watchdog_timer_ != EventEngine::TaskHandle::kInvalid) {
    event_engine_->Cancel(keepalive_watchdog_timer_);
    keepalive_watchdog_timer_ = EventEngine::TaskHandle::kInvalid;
  }
}

void H2RustCore::ArmPingTimeoutTimerLocked()
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (closed_ || inflight_pings_ == 0 ||
      ping_timeout_ == Duration::Infinity()) {
    return;
  }
  if (ping_timeout_timer_ != EventEngine::TaskHandle::kInvalid) {
    return;
  }
  const uint64_t gen = ++ping_timeout_timer_gen_;
  ping_timeout_timer_ =
      event_engine_->RunAfter(ping_timeout_, [self = Ref(), gen]() {
        ExecCtx exec_ctx;
        self->OnPingTimeout(gen);
      });
}

void H2RustCore::CancelPingTimeoutTimerLocked()
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  ++ping_timeout_timer_gen_;
  if (ping_timeout_timer_ != EventEngine::TaskHandle::kInvalid) {
    event_engine_->Cancel(ping_timeout_timer_);
    ping_timeout_timer_ = EventEngine::TaskHandle::kInvalid;
  }
}

void H2RustCore::ArmDelayedPingTimerLocked(Duration delay)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (closed_) return;
  if (delayed_ping_timer_ != EventEngine::TaskHandle::kInvalid) {
    return;
  }
  const uint64_t gen = ++delayed_ping_timer_gen_;
  delayed_ping_timer_ = event_engine_->RunAfter(delay, [self = Ref(), gen]() {
    ExecCtx exec_ctx;
    self->OnDelayedPingTimer(gen);
  });
}

void H2RustCore::CancelDelayedPingTimerLocked()
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  ++delayed_ping_timer_gen_;
  if (delayed_ping_timer_ != EventEngine::TaskHandle::kInvalid) {
    event_engine_->Cancel(delayed_ping_timer_);
    delayed_ping_timer_ = EventEngine::TaskHandle::kInvalid;
  }
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::NoteKeepaliveReadActivityLocked()
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (GPR_UNLIKELY(keepalive_state_ == KeepaliveState::kPinging)) {
    CancelKeepaliveWatchdogTimerLocked();
    keepalive_state_ = KeepaliveState::kWaiting;
    keepalive_read_seen_ = false;
    ArmKeepaliveTimerLocked(keepalive_time_);
    return;
  }
  if (keepalive_need_read_mark_) {
    keepalive_read_seen_ = true;
    if (GPR_UNLIKELY(keepalive_exact_read_ts_)) {
      last_read_time_ = Timestamp::Now();
    } else {
      keepalive_need_read_mark_ = false;
    }
  }
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::NotePingDataReadLocked()
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (ping_sent_since_read_) {
    ping_sent_since_read_ = false;
    ping_rate_policy_.ReceivedDataFrame();
  }
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::OnPingWriteCompleteLocked()
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  ping_written_needs_timeout_ = false;
  if (GPR_UNLIKELY(bdp_ping_needs_start_)) {
    bdp_ping_needs_start_ = false;
    if (bdp_estimator_.has_value()) {
      bdp_estimator_->StartPing();
    }
  }
  ArmPingTimeoutTimerLocked();
  if (GPR_UNLIKELY(keepalive_state_ == KeepaliveState::kPinging)) {
    ArmKeepaliveWatchdogTimerLocked();
  }
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::ScheduleBdpPingLocked(
    PostLockWork& post) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (!bdp_probe_enabled_ || closed_ || !bdp_estimator_.has_value() ||
      bdp_ping_pending_ || bdp_ping_in_flight_) {
    return;
  }
  bdp_ping_blocked_ = false;
  bdp_estimator_->SchedulePing();
  bdp_ping_pending_ = true;
  ping_requested_ = true;
  MaybeInitiatePingLocked(post);
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::ApplyBdpFlowControlUpdateLocked(
    double memory_pressure, uint8_t& has_effects, size_t& out_len)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (!bdp_probe_enabled_ || closed_ || !bdp_estimator_.has_value()) return;
  const uint32_t target =
      ComputeBdpTargetWindow(bdp_estimator_->EstimateBdp(), memory_pressure);
  const uint32_t cur_init_win =
      local_init_stream_window_.load(std::memory_order_relaxed);
  const uint32_t next_init_win =
      has_explicit_stream_window_ ? cur_init_win : target;
  const uint32_t next_max_frame =
      has_explicit_max_frame_size_
          ? local_max_frame_size_
          : std::clamp(target, Http2Settings::min_max_frame_size(),
                       Http2Settings::max_max_frame_size());
  const uint32_t next_conn_win =
      std::max<uint32_t>(std::max<uint32_t>(next_init_win, 65535u),
                         static_cast<uint32_t>(std::min<uint64_t>(
                             uint64_t{next_init_win} * 4u, 1u << 30)));
  if (next_init_win != cur_init_win ||
      next_max_frame != local_max_frame_size_ ||
      next_conn_win != local_init_conn_window_) {
    local_init_stream_window_.store(next_init_win, std::memory_order_relaxed);
    local_max_frame_size_ = next_max_frame;
    local_init_conn_window_ = next_conn_win;
    H2RustUpdateFlowControlTargets(handle_, next_init_win, next_max_frame,
                                   next_conn_win);
    if (GPR_UNLIKELY(next_init_win == 0 && cur_init_win != 0)) {
      FlushUncreditedRecvBytesForZeroWindowLocked(/*in_rust_cb=*/false);
    }
    if (http2_stats_ != nullptr) {
      http2_stats_->IncrementHttp2SettingsWrites();
    }
    GRPC_TRACE_LOG(bdp_estimator, INFO)
        << "H2RustCore[" << this << "] BDP update init_win=" << next_init_win
        << " max_frame=" << next_max_frame << " conn_win=" << next_conn_win;
    if (h2rust_flush(handle_) != 0) {
      has_effects = 1;
    }
    out_len = h2rust_output_len(handle_);
  }
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::OnBdpPingCompleteLocked(
    PostLockWork& post) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (!bdp_probe_enabled_ || closed_ || !bdp_estimator_.has_value()) return;
  ExecCtx::Get()->InvalidateNow();
  const Timestamp next_ping = bdp_estimator_->CompletePing();
  const double pressure =
      memory_owner_.is_valid()
          ? memory_owner_.GetPressureInfo().pressure_control_value
          : 0.0;
  uint8_t dummy_eff = 0;
  size_t dummy_out = 0;
  ApplyBdpFlowControlUpdateLocked(pressure, dummy_eff, dummy_out);
  if (dummy_eff != 0) {
    DrainEventsLocked(post);
  }
  const Duration delay =
      std::max(Duration::Milliseconds(1), next_ping - Timestamp::Now());
  CancelBdpTimerLocked();
  const uint64_t gen = ++bdp_timer_gen_;
  bdp_timer_ = event_engine_->RunAfter(delay, [self = Ref(), gen]() {
    ExecCtx exec_ctx;
    self->OnBdpTimer(gen);
  });
}

void H2RustCore::CancelBdpTimerLocked() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  ++bdp_timer_gen_;
  if (bdp_timer_ != EventEngine::TaskHandle::kInvalid) {
    event_engine_->Cancel(bdp_timer_);
    bdp_timer_ = EventEngine::TaskHandle::kInvalid;
  }
}

void H2RustCore::OnBdpTimer(uint64_t gen) {
  PostLockWork post;
  {
    MutexLock lock(mu_);
    if (bdp_timer_gen_ != gen) return;
    bdp_timer_ = EventEngine::TaskHandle::kInvalid;
    if (closed_ || !bdp_probe_enabled_ || !bdp_estimator_.has_value()) return;
    if (bdp_estimator_->accumulator() > 0) {
      ScheduleBdpPingLocked(post);
      MaybeStartWriteLocked(post);
    } else {
      bdp_ping_blocked_ = true;
    }
    MaybeDropEndpointLocked(post);
  }
  ExecutePostLockWork(post);
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::MaybeInitiatePingLocked(
    PostLockWork& post) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (closed_ || !ping_requested_) return;
  ExecCtx::Get()->InvalidateNow();
  const auto res = ping_rate_policy_.RequestSendPing(
      NextAllowedPingIntervalLocked(), inflight_pings_);
  if (std::holds_alternative<Chttp2PingRatePolicy::SendGranted>(res)) {
    const uint64_t opaque = h2rust_send_ping(handle_);
    if (opaque == 0) return;
    ping_requested_ = false;
    if (GPR_UNLIKELY(bdp_ping_pending_)) {
      bdp_ping_pending_ = false;
      bdp_ping_in_flight_ = true;
      bdp_ping_needs_start_ = true;
      bdp_ping_opaque_ = opaque;
    }
    CancelDelayedPingTimerLocked();
    ping_rate_policy_.SentPing();
    ++inflight_pings_;
    if (http2_stats_ != nullptr) {
      http2_stats_->IncrementHttp2PingsSent();
    }
    if (keepalive_state_ == KeepaliveState::kPinging &&
        channelz_socket_ != nullptr) {
      channelz_socket_->RecordKeepaliveSent();
    }
    if (GPR_UNLIKELY(ztrace_collector_.IsActive())) {
      ztrace_collector_.Append(H2PingTrace<false>{false, opaque});
    }
    GRPC_TRACE_LOG(http2_ping, INFO)
        << "H2RustCore[" << this << "] SendPing opaque=" << opaque
        << " inflight=" << inflight_pings_;
    ping_written_needs_timeout_ = true;
    ping_state_dirty_ = true;
    ping_sent_since_read_ = true;
    force_flush_write_ = true;
    write_fast_coalesce_ok_ = false;
    if (!pending_ping_init_.empty()) {
      auto cbs = std::move(pending_ping_init_);
      pending_ping_init_.clear();
      post.PushAction([cbs = std::move(cbs)]() {
        for (grpc_closure* c : cbs) {
          ExecCtx::Run(DEBUG_LOCATION, c, absl::OkStatus());
        }
      });
    }
    if (!pending_ping_ack_.empty()) {
      auto& dst = ping_waiters_[opaque];
      dst.insert(dst.end(), pending_ping_ack_.begin(), pending_ping_ack_.end());
      pending_ping_ack_.clear();
    }
  } else if (const auto* too_soon =
                 std::get_if<Chttp2PingRatePolicy::TooSoon>(&res)) {
    ArmDelayedPingTimerLocked(too_soon->wait);
  }
}

void H2RustCore::OnKeepaliveTimer(uint64_t gen) {
  PostLockWork post;
  {
    MutexLock lock(mu_);
    if (keepalive_timer_gen_ != gen) return;
    keepalive_timer_ = EventEngine::TaskHandle::kInvalid;
    if (closed_) {
      keepalive_state_ = KeepaliveState::kDying;
      keepalive_need_read_mark_ = false;
      return;
    }
    if (keepalive_state_ != KeepaliveState::kWaiting) return;
    if (keepalive_read_seen_) {
      keepalive_read_seen_ = false;
      Duration next_delay = keepalive_time_;
      if (keepalive_exact_read_ts_ && last_read_time_ > keepalive_armed_at_) {
        ExecCtx::Get()->InvalidateNow();
        const Duration elapsed = Timestamp::Now() - last_read_time_;
        next_delay = elapsed < keepalive_time_ ? (keepalive_time_ - elapsed)
                                               : Duration::Milliseconds(1);
      }
      ArmKeepaliveTimerLocked(next_delay);
      return;
    }
    const bool has_calls =
        is_client_ ? !client_calls_.empty() : !server_calls_.empty();
    if (!has_calls && !keepalive_permit_without_calls_) {
      ArmKeepaliveTimerLocked(keepalive_time_);
      return;
    }
    keepalive_state_ = KeepaliveState::kPinging;
    keepalive_need_read_mark_ = true;
    GRPC_TRACE_LOG(http_keepalive, INFO)
        << "H2RustCore[" << this << "] Keepalive timer fired; sending ping";
    if (inflight_pings_ == 0) {
      ping_requested_ = true;
      MaybeInitiatePingLocked(post);
      MaybeStartWriteLocked(post);
    } else if (!ping_written_needs_timeout_) {
      ArmKeepaliveWatchdogTimerLocked();
    }
    MaybeDropEndpointLocked(post);
  }
  ExecutePostLockWork(post);
}

void H2RustCore::OnKeepaliveTimeout(uint64_t gen) {
  PostLockWork post;
  {
    MutexLock lock(mu_);
    if (keepalive_watchdog_gen_ != gen) return;
    keepalive_watchdog_timer_ = EventEngine::TaskHandle::kInvalid;
    if (closed_ || keepalive_state_ != KeepaliveState::kPinging) return;
    keepalive_state_ = KeepaliveState::kDying;
    keepalive_need_read_mark_ = false;
    CancelKeepaliveTimerLocked();
    CancelPingTimeoutTimerLocked();
    if (transport_close_status_.ok()) {
      transport_close_status_ =
          absl::UnavailableError(GRPC_CHTTP2_KEEPALIVE_TIMEOUT_STR);
    }
    GRPC_TRACE_LOG(http_keepalive, INFO)
        << "H2RustCore[" << this << "] Keepalive timeout; disconnecting";
    force_flush_write_ = true;
    write_fast_coalesce_ok_ = false;
    constexpr absl::string_view kKeepaliveTimeoutDebug = "keepalive_timeout";
    H2RustDisconnect(
        handle_, 0xb,
        reinterpret_cast<const uint8_t*>(kKeepaliveTimeoutDebug.data()),
        kKeepaliveTimeoutDebug.size());
    if (GPR_UNLIKELY(h2rust_flush(handle_) != 0)) {
      DrainEventsLocked(post);
    }
    MaybeStartWriteLocked(post);
    MaybeDropEndpointLocked(post);
  }
  ExecutePostLockWork(post);
}

void H2RustCore::OnDelayedPingTimer(uint64_t gen) {
  PostLockWork post;
  {
    MutexLock lock(mu_);
    if (delayed_ping_timer_gen_ != gen) return;
    delayed_ping_timer_ = EventEngine::TaskHandle::kInvalid;
    if (closed_) return;
    MaybeInitiatePingLocked(post);
    MaybeStartWriteLocked(post);
    MaybeDropEndpointLocked(post);
  }
  ExecutePostLockWork(post);
}

void H2RustCore::OnPingTimeout(uint64_t gen) {
  PostLockWork post;
  {
    MutexLock lock(mu_);
    if (ping_timeout_timer_gen_ != gen) return;
    ping_timeout_timer_ = EventEngine::TaskHandle::kInvalid;
    if (closed_ || inflight_pings_ == 0) return;
    if (transport_close_status_.ok()) {
      transport_close_status_ =
          absl::UnavailableError(GRPC_CHTTP2_PING_TIMEOUT_STR);
    }
    GRPC_TRACE_LOG(http2_ping, INFO)
        << "H2RustCore[" << this << "] Ping timeout; disconnecting";
    force_flush_write_ = true;
    write_fast_coalesce_ok_ = false;
    constexpr absl::string_view kPingTimeoutDebug = "ping_timeout";
    H2RustDisconnect(handle_, 0xb,
                     reinterpret_cast<const uint8_t*>(kPingTimeoutDebug.data()),
                     kPingTimeoutDebug.size());
    if (GPR_UNLIKELY(h2rust_flush(handle_) != 0)) {
      DrainEventsLocked(post);
    }
    MaybeStartWriteLocked(post);
    MaybeDropEndpointLocked(post);
  }
  ExecutePostLockWork(post);
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::RequestDisconnectLocked(uint32_t code,
                                                                bool in_rust_cb)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (in_rust_cb) {
    if (!has_pending_disconnect_) {
      has_pending_disconnect_ = true;
      pending_disconnect_code_ = code;
    }
  } else {
    H2RustDisconnect(handle_, code);
  }
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::FlushPendingDisconnectLocked(
    uint8_t& has_effects, bool& wrote_fc) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  const uint32_t code = pending_disconnect_code_;
  has_pending_disconnect_ = false;
  pending_disconnect_code_ = 0;
  pending_imm_consumed_.clear();
  pending_min_progress_.clear();
  pending_stream_cancels_.clear();
  pending_drain_recheck_.clear();
  pending_shrink_fc_recheck_ = false;
  H2RustDisconnect(handle_, code);
  has_effects = 1;
  wrote_fc = true;
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::RefreshMemoryPressureLocked()
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (!memory_owner_.is_valid()) return;
  const auto info = memory_owner_.GetPressureInfo();
  const bool high =
      info.pressure_control_value >
      MemoryOwner::memory_pressure_high_threshold_reject_new_streams();
  if (GPR_UNLIKELY(high != high_memory_pressure_)) {
    high_memory_pressure_ = high;
    H2RustSetHighMemoryPressure(handle_, high);
  }
  if (GPR_LIKELY(info.instantaneous_pressure < 0.5 &&
                 info.pressure_control_value < 0.5)) {
    pressure_check_countdown_ = 63;
  } else {
    pressure_check_countdown_ = 0;
  }
  if (GPR_UNLIKELY(bdp_probe_enabled_ &&
                   (info.pressure_control_value >= 0.2 ||
                    local_init_stream_window_.load(std::memory_order_relaxed) <
                        kDefaultWindowSize))) {
    uint8_t dummy_eff = 0;
    size_t dummy_out = 0;
    ApplyBdpFlowControlUpdateLocked(info.pressure_control_value, dummy_eff,
                                    dummy_out);
  }
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::PostBenignReclaimerLocked()
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (benign_reclaimer_registered_ || closed_ || !memory_owner_.is_valid()) {
    return;
  }
  benign_reclaimer_registered_ = true;
  memory_owner_.PostReclaimer(
      ReclamationPass::kBenign,
      [self = Ref()](std::optional<ReclamationSweep> sweep) mutable {
        if (!sweep.has_value()) return;
        auto* core = self.get();
        core->event_engine_->Run(
            [self = std::move(self), sweep = std::move(*sweep)]() mutable {
              ExecCtx exec_ctx;
              self->RunBenignReclaimer(std::move(sweep));
            });
      });
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::PostDestructiveReclaimerLocked()
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (destructive_reclaimer_registered_ || closed_ ||
      !memory_owner_.is_valid()) {
    return;
  }
  destructive_reclaimer_registered_ = true;
  memory_owner_.PostReclaimer(
      ReclamationPass::kDestructive,
      [self = Ref()](std::optional<ReclamationSweep> sweep) mutable {
        if (!sweep.has_value()) return;
        auto* core = self.get();
        core->event_engine_->Run(
            [self = std::move(self), sweep = std::move(*sweep)]() mutable {
              ExecCtx exec_ctx;
              self->RunDestructiveReclaimer(std::move(sweep));
            });
      });
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::RunBenignReclaimer(
    ReclamationSweep sweep) {
  size_t flushed_credits = 0;
  if (server_arena_factory_ != nullptr) {
    flushed_credits = server_arena_factory_->FlushCredits();
  }
  PostLockWork post;
  {
    MutexLock lock(mu_);
    benign_reclaimer_registered_ = false;
    pressure_check_countdown_ = 0;
    bool pressure_relieved = false;
    if (flushed_credits > 0 && memory_owner_.is_valid()) {
      const auto pi = memory_owner_.GetPressureInfo();
      pressure_relieved =
          pi.pressure_control_value < 0.5 && pi.instantaneous_pressure < 0.8;
    }
    const bool is_empty =
        is_client_ ? client_calls_.empty() : server_calls_.empty();
    if (!closed_ && is_empty) {
      H2RustShrinkIdleBuffers(handle_);
    }
    if (!closed_ && is_empty && !pressure_relieved) {
      if (rq_telemetry_storage_ != nullptr) {
        rq_telemetry_storage_->Increment(
            ResourceQuotaDomain::kConnectionsDropped);
      }
      if (transport_close_status_.ok()) {
        transport_close_status_ = absl::ResourceExhaustedError("Buffers full");
      }
      force_flush_write_ = true;
      write_fast_coalesce_ok_ = false;
      constexpr absl::string_view kBuffersFull = "Buffers full";
      H2RustDisconnect(handle_, 0xb,
                       reinterpret_cast<const uint8_t*>(kBuffersFull.data()),
                       kBuffersFull.size());
      if (GPR_UNLIKELY(h2rust_flush(handle_) != 0)) {
        DrainEventsLocked(post);
      }
      MaybeStartWriteLocked(post);
      MaybeDropEndpointLocked(post);
    }
  }
  ExecutePostLockWork(post);
  sweep.Finish();
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::RunDestructiveReclaimer(
    ReclamationSweep sweep) {
  if (server_arena_factory_ != nullptr) {
    server_arena_factory_->FlushCredits();
  }
  PostLockWork post;
  {
    MutexLock lock(mu_);
    destructive_reclaimer_registered_ = false;
    pressure_check_countdown_ = 0;
    if (!closed_) {
      if (is_client_) {
        const uint32_t cid = client_calls_.FirstActiveCallId();
        if (cid != 0) {
          if (rq_telemetry_storage_ != nullptr) {
            rq_telemetry_storage_->Increment(
                ResourceQuotaDomain::kCallsDropped);
          }
          ClientCallState* cs = FindClientByCallId(cid);
          if (cs != nullptr && !cs->closed) {
            cs->trail_md_pushed = true;
            cs->closed = true;
            const bool uses_fc = cs->uses_fc_party;
            std::optional<CallHandler> handler = std::move(cs->handler);
            auto drop_cold = std::move(cs->cold);
            ReleaseCallRecvBytesLocked(drop_cold);
            PumpRefPtr<ClientCallCold> pump;
            if (drop_cold != nullptr && drop_cold->pump_active != 0) {
              drop_cold->pump_active = 0;
              pump = drop_cold->RefPump();
            }
            EraseClientByCallId(cid);
            if (drop_cold != nullptr) {
              post.PushAction([c = std::move(drop_cold)]() mutable {
                if (c->gate != nullptr) c->gate->NotifyClosed();
                c.reset();
              });
            }
            if (handler.has_value()) {
              auto err_md = MakeErrorTrailers(
                  absl::ResourceExhaustedError("Buffers full"),
                  /*cancelled=*/true);
              if (pump != nullptr) {
                Waker w = pump->Abandon();
                post.PushAction([w = std::move(w), h = std::move(*handler),
                                 md = std::move(err_md)]() mutable {
                  w.Wakeup();
                  h.SpawnPushServerTrailingMetadata(std::move(md));
                });
              } else if (uses_fc) {
                FcOp op;
                op.kind = FcOp::Kind::kClientTrailingMd;
                op.id = cid;
                op.client_handler = std::move(handler);
                op.md = std::move(err_md);
                EnqueueFcOpLocked(std::move(op), post);
              } else {
                post.PushAction([h = std::move(*handler),
                                 md = std::move(err_md)]() mutable {
                  h.SpawnPushServerTrailingMetadata(std::move(md));
                });
              }
            }
          }
          h2rust_stream_cancel(
              handle_, cid, H2ErrCode(http2::Http2ErrorCode::kEnhanceYourCalm),
              nullptr, 0);
          if (GPR_UNLIKELY(h2rust_flush(handle_) != 0)) {
            DrainEventsLocked(post);
          }
          MaybeStartWriteLocked(post);
          if (!closed_ && !client_calls_.empty()) {
            PostDestructiveReclaimerLocked();
          }
        }
      } else {
        const uint32_t sid = server_calls_.FirstActiveSid();
        if (sid != 0) {
          if (rq_telemetry_storage_ != nullptr) {
            rq_telemetry_storage_->Increment(
                ResourceQuotaDomain::kCallsDropped);
          }
          ServerCallState* ss = server_calls_.Find(sid);
          if (ss != nullptr && !ss->closed) {
            ss->closed = true;
            CallInitiator init = std::move(ss->initiator);
            auto drop_cold = std::move(ss->cold);
            ReleaseCallRecvBytesLocked(drop_cold);
            PumpRefPtr<ServerCallCold> pump;
            if (drop_cold != nullptr && drop_cold->pump_active != 0) {
              drop_cold->pump_active = 0;
              pump = drop_cold->RefPump();
            }
            server_calls_.Erase(sid);
            if (drop_cold != nullptr) {
              post.PushAction([c = std::move(drop_cold)]() mutable {
                if (c->gate != nullptr) c->gate->NotifyClosed();
                c.reset();
              });
            }
            if (pump != nullptr) {
              Waker w = pump->Abandon();
              post.PushAction(
                  [w = std::move(w), init = std::move(init)]() mutable {
                    w.Wakeup();
                    init.SpawnCancel();
                  });
            } else {
              post.PushAction(
                  [init = std::move(init)]() mutable { init.SpawnCancel(); });
            }
          }
          h2rust_stream_cancel(
              handle_, sid, H2ErrCode(http2::Http2ErrorCode::kEnhanceYourCalm),
              nullptr, 0);
          if (GPR_UNLIKELY(h2rust_flush(handle_) != 0)) {
            DrainEventsLocked(post);
          }
          MaybeStartWriteLocked(post);
          if (!closed_ && !server_calls_.empty()) {
            PostDestructiveReclaimerLocked();
          }
        }
      }
      MaybeDropEndpointLocked(post);
    }
  }
  ExecutePostLockWork(post);
  sweep.Finish();
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::WriteSecurityFrame(SliceBuffer data) {
  if (data.Length() == 0) return;
  std::string flat = data.JoinIntoString();
  PostLockWork post;
  {
    MutexLock lock(mu_);
    if (!closed_) {
      if (h2rust_send_security_frame(
              handle_, reinterpret_cast<const uint8_t*>(flat.data()),
              flat.size()) != 0) {
        force_flush_write_ = true;
        write_fast_coalesce_ok_ = false;
        if (GPR_UNLIKELY(h2rust_flush(handle_) != 0)) {
          DrainEventsLocked(post);
        }
        MaybeStartWriteLocked(post);
      }
      MaybeDropEndpointLocked(post);
    }
  }
  ExecutePostLockWork(post);
}

void H2RustCore::OnPeerMaxConcurrentStreamsUpdateComplete() {
  event_engine_->Run([self = Ref()]() {
    ExecCtx exec_ctx;
    PostLockWork post;
    {
      MutexLock lock(self->mu_);
      self->mcs_notification_in_flight_ = false;
      self->MaybeNotifyStateWatcherOfPeerMaxConcurrentStreamsLocked(post);
    }
    self->ExecutePostLockWork(post);
  });
}

void H2RustCore::MaybeNotifyStateWatcherOfPeerMaxConcurrentStreamsLocked(
    PostLockWork& post) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (!is_client_ || closed_ || watcher_ == nullptr ||
      !peer_settings_received_) {
    return;
  }
  if (mcs_notification_in_flight_) return;
  if (last_reported_max_concurrent_streams_.has_value() &&
      *last_reported_max_concurrent_streams_ == peer_max_concurrent_streams_) {
    return;
  }
  last_reported_max_concurrent_streams_ = peer_max_concurrent_streams_;
  mcs_notification_in_flight_ = true;
  auto w = watcher_;
  const uint32_t mc = peer_max_concurrent_streams_;
  post.PushAction([self = Ref(), w = std::move(w), mc]() mutable {
    self->event_engine_->Run(
        [self = std::move(self), w = std::move(w), mc]() mutable {
          ExecCtx exec_ctx;
          w->OnPeerMaxConcurrentStreamsUpdate(
              mc, std::make_unique<MaxConcurrentStreamsUpdateDoneHandleImpl>(
                      std::move(self)));
        });
  });
}

H2RUST_COLD_NOINLINE void H2RustCore::ScheduleIdleDisconnectLocked()
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  idle_disconnect_scheduled_ = true;
  event_engine_->Run([self = Ref()]() {
    ExecCtx exec_ctx;
    PostLockWork post;
    {
      MutexLock lock(self->mu_);
      self->idle_disconnect_scheduled_ = false;
      if (!self->closed_ && self->close_when_idle_ &&
          self->client_calls_.empty()) {
        self->close_when_idle_ = false;
        self->force_flush_write_ = true;
        self->write_fast_coalesce_ok_ = false;
        H2RustDisconnect(self->handle_,
                         H2ErrCode(http2::Http2ErrorCode::kNoError));
        if (GPR_UNLIKELY(h2rust_flush(self->handle_) != 0)) {
          self->DrainEventsLocked(post);
        }
        self->MaybeStartWriteLocked(post);
        self->MaybeDropEndpointLocked(post);
      }
    }
    self->ExecutePostLockWork(post);
  });
}

}  // namespace h2rust
}  // namespace grpc_core
