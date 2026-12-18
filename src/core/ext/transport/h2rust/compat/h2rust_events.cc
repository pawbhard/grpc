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

void H2RustCore::ResolveEventRecvWindowsLocked(
    const H2RustEvent& ev, uint64_t stream_recv_bytes, uint32_t stream_init_win,
    bool in_rust_cb, uint32_t& stream_rem_win, uint32_t& conn_rem_win) const
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (GPR_LIKELY(ev.u64_a != 0)) {
    stream_rem_win = ev.u32_a;
    conn_rem_win = ev.u32_b;
    return;
  }
  if (!in_rust_cb && h2rust_recv_windows(handle_, ev.id, &stream_rem_win,
                                         &conn_rem_win) != 0) {
    return;
  }
  // Conservative lower bound if invoked mid-batch inside a small-chunk Rust
  // callback: subtract Rust's `init_win / 2` WINDOW_UPDATE batching slack so
  // C++ never overestimates remaining receive window.
  const uint64_t stream_used = stream_recv_bytes + (stream_init_win / 2);
  stream_rem_win = (stream_init_win > stream_used)
                       ? static_cast<uint32_t>(stream_init_win - stream_used)
                       : 0;
  const uint64_t conn_used = conn_recv_bytes_ + (local_init_conn_window_ / 2);
  conn_rem_win =
      (local_init_conn_window_ > conn_used)
          ? static_cast<uint32_t>(local_init_conn_window_ - conn_used)
          : 0;
}

bool H2RustCore::ClientHasNonPumpQueuedLocked(uint32_t call_id,
                                              const ClientCallCold& cold) const
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (cold.fc_queued_msg_ops > 0) return true;
  if (cold.pending_queue_idx >= 0 &&
      !pending_client_deliveries_[cold.pending_queue_idx].flushed &&
      !pending_client_deliveries_[cold.pending_queue_idx].msgs.empty()) {
    return true;
  }
  if (GPR_UNLIKELY(!pending_client_stream_msgs_.empty())) {
    for (const auto& cm : pending_client_stream_msgs_) {
      if (!cm.flushed && cm.call_id == call_id && !cm.msgs.empty()) {
        return true;
      }
    }
  }
  return false;
}

bool H2RustCore::ServerHasNonPumpQueuedLocked(uint32_t sid,
                                              const ServerCallCold& cold) const
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (cold.fc_queued_msg_ops > 0) return true;
  if (cold.pending_queue_idx >= 0 &&
      !pending_server_starts_[cold.pending_queue_idx].flushed &&
      !pending_server_starts_[cold.pending_queue_idx].msgs.empty()) {
    return true;
  }
  if (GPR_UNLIKELY(!pending_server_stream_msgs_.empty())) {
    for (const auto& sm : pending_server_stream_msgs_) {
      if (!sm.flushed && sm.sid == sid && !sm.msgs.empty()) {
        return true;
      }
    }
  }
  return false;
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::OnStreamMailboxDrainedLocked(
    uint32_t id, bool in_rust_cb, bool has_exact_wins, uint32_t stream_rem_win,
    uint32_t conn_rem_win, PostLockWork& post)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (GPR_UNLIKELY(closed_)) return;
  const uint32_t stream_init_win =
      local_init_stream_window_.load(std::memory_order_relaxed);
  auto eval = [&](auto& call_state,
                  auto& cold) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    auto drain_pump_credit = [&]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) -> bool {
      if (cold.pump_active == 0) return false;
      if (GPR_LIKELY(cold.pump_pending_credit.load(std::memory_order_relaxed) ==
                     0)) {
        return false;
      }
      const uint32_t extra =
          cold.pump_pending_credit.exchange(0, std::memory_order_acq_rel);
      if (extra == 0) return false;
      DebitRecvBytesLocked(cold.recv_bytes, extra);
      CreditImmConsumedLocked(id, extra, in_rust_cb);
      return true;
    };

    const bool drained_extra = drain_pump_credit();
    if (cold.uncredited_recv_bytes == 0) {
      cold.fc_wakeup_on_drain.store(0, std::memory_order_release);
      return;
    }
    if (in_rust_cb && drained_extra) {
      // Re-evaluate after `h2rust_feed_bytes_batched` returns and
      // `FlushPendingImmConsumedLocked` updates Rust's receive windows.
      pending_drain_recheck_.emplace_back(id);
      return;
    }
    if (!has_exact_wins || drained_extra) {
      if (in_rust_cb || h2rust_recv_windows(handle_ro_, id, &stream_rem_win,
                                            &conn_rem_win) == 0) {
        cold.fc_wakeup_on_drain.store(0, std::memory_order_release);
        return;
      }
    }
    auto compute_has_queued = [&]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
      if (cold.pump_active != 0) return cold.HasQueuedMessages();
      if constexpr (std::is_same_v<std::decay_t<decltype(cold)>,
                                   ClientCallCold>) {
        return ClientHasNonPumpQueuedLocked(id, cold);
      } else {
        return ServerHasNonPumpQueuedLocked(id, cold);
      }
    };
    bool has_queued = compute_has_queued();
    for (int attempt = 0; attempt < 2; ++attempt) {
      const SlowRecvFcDecision dec = ComputeSlowRecvFcDecision(
          /*on_read_loop=*/true, /*data_len=*/0, /*completed_msg_bytes=*/0,
          cold.uncredited_recv_bytes, cold.uncredited_msg_bytes,
          cold.recv_bytes, stream_rem_win, conn_rem_win, stream_init_win,
          has_queued, cold.lpm.MinProgressSize());
      cold.uncredited_recv_bytes = dec.next_uncredited_recv;
      cold.uncredited_msg_bytes = dec.next_uncredited_msg;
      if (dec.imm_bytes > 0) {
        DebitRecvBytesLocked(cold.recv_bytes, dec.imm_bytes);
        CreditImmConsumedLocked(id, dec.imm_bytes, in_rust_cb);
      }
      if (!dec.blocked_partial_on_queued) {
        cold.fc_wakeup_on_drain.store(0, std::memory_order_release);
        return;
      }
      if (cold.pump_active != 0) {
        const bool now_empty = cold.ArmFcWakeupOnDrainAndCheckEmpty();
        const bool more_credit = drain_pump_credit();
        if (more_credit) {
          if (in_rust_cb) {
            pending_drain_recheck_.emplace_back(id);
            return;
          }
          if (h2rust_recv_windows(handle_ro_, id, &stream_rem_win,
                                  &conn_rem_win) == 0) {
            cold.fc_wakeup_on_drain.store(0, std::memory_order_release);
            return;
          }
        }
        if (attempt == 0 && (more_credit || (now_empty && has_queued))) {
          has_queued = now_empty ? false : cold.HasQueuedMessages();
          continue;
        }
        return;
      }
      // Strict two-owner invariant for non-pump streams: migrate queued
      // non-pump messages into `fc_party_` so `PollFcLoop` wakes us on drain.
      cold.fc_wakeup_on_drain.store(1, std::memory_order_seq_cst);
      if (!call_state.uses_fc_party) {
        call_state.uses_fc_party = true;
        if constexpr (std::is_same_v<std::decay_t<decltype(call_state)>,
                                     ClientCallState>) {
          MigrateClientPendingToFcLocked(call_state, post);
        } else {
          MigrateServerPendingToFcLocked(call_state, post);
        }
      }
      return;
    }
  };
  if (is_client_) {
    ClientCallState* cs = FindClientByCallId(id);
    if (cs == nullptr || cs->closed || cs->cold == nullptr ||
        !cs->handler.has_value()) {
      return;
    }
    eval(*cs, *cs->cold);
  } else {
    ServerCallState* ss = server_calls_.Find(id);
    if (ss == nullptr || ss->closed || ss->cold == nullptr) return;
    eval(*ss, *ss->cold);
  }
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::OnStreamMailboxDrained(uint32_t id) {
  PostLockWork post;
  {
    MutexLock lock(mu_);
    if (GPR_UNLIKELY(closed_)) return;
    OnStreamMailboxDrainedLocked(id, /*in_rust_cb=*/false,
                                 /*has_exact_wins=*/false, 0, 0, post);
    if (GPR_UNLIKELY(h2rust_flush(handle_) != 0)) {
      DrainEventsLocked(post);
    }
    MaybeStartWriteLocked(post);
    MaybeDropEndpointLocked(post);
  }
  ExecutePostLockWork(post);
}

GPR_ATTRIBUTE_NOINLINE void
H2RustCore::FlushUncreditedRecvBytesForZeroWindowLocked(bool in_rust_cb)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  struct ZeroWinEntry {
    uint32_t id;
    uint32_t uncredited;
    uint32_t min_progress;
  };
  std::vector<ZeroWinEntry> entries;
  uint64_t total_debited = 0;
  if (is_client_) {
    client_calls_.ForEach([&](ClientCallState& cs) {
      if (cs.closed || cs.cold == nullptr) return;
      ClientCallCold& cold = *cs.cold;
      uint32_t bytes = 0;
      if (cold.uncredited_recv_bytes > 0) {
        bytes = cold.uncredited_recv_bytes;
        cold.uncredited_recv_bytes = 0;
        cold.uncredited_msg_bytes = 0;
        const uint64_t dec = std::min<uint64_t>(cold.recv_bytes, bytes);
        cold.recv_bytes -= dec;
        total_debited += dec;
      }
      if (cold.pump_active != 0 &&
          cold.pump_pending_credit.load(std::memory_order_relaxed) > 0) {
        const uint32_t extra =
            cold.pump_pending_credit.exchange(0, std::memory_order_acq_rel);
        if (extra > 0) {
          bytes += extra;
          const uint64_t dec = std::min<uint64_t>(cold.recv_bytes, extra);
          cold.recv_bytes -= dec;
          total_debited += dec;
        }
      }
      entries.push_back(
          ZeroWinEntry{cs.call_id, bytes, cold.lpm.MinProgressSize()});
    });
  } else {
    server_calls_.ForEach([&](ServerCallState& ss) {
      if (ss.closed || ss.cold == nullptr) return;
      ServerCallCold& cold = *ss.cold;
      uint32_t bytes = 0;
      if (cold.uncredited_recv_bytes > 0) {
        bytes = cold.uncredited_recv_bytes;
        cold.uncredited_recv_bytes = 0;
        cold.uncredited_msg_bytes = 0;
        const uint64_t dec = std::min<uint64_t>(cold.recv_bytes, bytes);
        cold.recv_bytes -= dec;
        total_debited += dec;
      }
      if (cold.pump_active != 0 &&
          cold.pump_pending_credit.load(std::memory_order_relaxed) > 0) {
        const uint32_t extra =
            cold.pump_pending_credit.exchange(0, std::memory_order_acq_rel);
        if (extra > 0) {
          bytes += extra;
          const uint64_t dec = std::min<uint64_t>(cold.recv_bytes, extra);
          cold.recv_bytes -= dec;
          total_debited += dec;
        }
      }
      entries.push_back(
          ZeroWinEntry{ss.sid, bytes, cold.lpm.MinProgressSize()});
    });
  }
  conn_recv_bytes_ = (conn_recv_bytes_ > total_debited)
                         ? (conn_recv_bytes_ - total_debited)
                         : 0;
  for (const ZeroWinEntry& e : entries) {
    if (e.uncredited > 0) {
      CreditImmConsumedLocked(e.id, e.uncredited, in_rust_cb);
    }
    SetStreamMinProgressLocked(e.id, e.min_progress, in_rust_cb);
  }
}

GPR_ATTRIBUTE_NOINLINE void
H2RustCore::RecheckUncreditedStreamsAfterWindowShrinkLocked(PostLockWork& post)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (GPR_UNLIKELY(closed_)) return;
  std::vector<uint32_t> to_recheck;
  auto inspect = [&](uint32_t id, auto& cold) {
    if (cold.uncredited_recv_bytes == 0 &&
        (cold.pump_active == 0 ||
         cold.pump_pending_credit.load(std::memory_order_relaxed) == 0)) {
      return;
    }
    uint32_t stream_rem_win = 0;
    uint32_t conn_rem_win = 0;
    if (h2rust_recv_windows(handle_ro_, id, &stream_rem_win, &conn_rem_win) ==
        0) {
      return;
    }
    const uint32_t min_progress = cold.lpm.MinProgressSize();
    if (stream_rem_win == 0 || stream_rem_win < min_progress) {
      to_recheck.push_back(id);
    }
  };
  if (is_client_) {
    client_calls_.ForEach([&](ClientCallState& cs) {
      if (!cs.closed && cs.cold != nullptr) {
        inspect(cs.call_id, *cs.cold);
      }
    });
  } else {
    server_calls_.ForEach([&](ServerCallState& ss) {
      if (!ss.closed && ss.cold != nullptr) {
        inspect(ss.sid, *ss.cold);
      }
    });
  }
  for (uint32_t id : to_recheck) {
    OnStreamMailboxDrainedLocked(id, /*in_rust_cb=*/false,
                                 /*has_exact_wins=*/false, 0, 0, post);
  }
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::FlushPendingFcRechecksLocked(
    PostLockWork& post) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (GPR_UNLIKELY(!pending_drain_recheck_.empty())) {
    NoInlineGrowVec<uint32_t> ids;
    ids.swap(pending_drain_recheck_);
    for (size_t i = 0; i < ids.size(); ++i) {
      OnStreamMailboxDrainedLocked(ids[i], /*in_rust_cb=*/false,
                                   /*has_exact_wins=*/false, 0, 0, post);
    }
  }
  if (GPR_UNLIKELY(pending_shrink_fc_recheck_)) {
    pending_shrink_fc_recheck_ = false;
    RecheckUncreditedStreamsAfterWindowShrinkLocked(post);
  }
}

void H2RustCore::UpdateSendGateBufferedLocked(SendGate& gate, uint32_t id)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  const size_t stream_buf = h2rust_stream_send_buffered(handle_, id);
  const size_t conn_buf = h2rust_output_len(handle_) +
                          (has_pending_write_buf_ ? pending_write_buf_len_ : 0);
  if (GPR_UNLIKELY(conn_buf >= kConnWriteHighWaterBytes)) {
    conn_write_backpressured_ = true;
    gate.buffered.store(std::max(stream_buf, kSendHighWaterBytes + 1),
                        std::memory_order_release);
  } else {
    gate.buffered.store(stream_buf, std::memory_order_release);
  }
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::MaybeReleaseConnWriteBackpressureLocked(
    PostLockWork& post) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  const size_t conn_buf = h2rust_output_len(handle_) +
                          (has_pending_write_buf_ ? pending_write_buf_len_ : 0);
  if (conn_buf >= kConnWriteHighWaterBytes / 2) return;
  conn_write_backpressured_ = false;
  std::vector<std::pair<std::shared_ptr<SendGate>, size_t>> to_wake;
  H2RustHandle* const h = handle_;
  if (is_client_) {
    client_calls_.ForEach([&](ClientCallState& cs) {
      if (cs.cold != nullptr && cs.cold->gate != nullptr) {
        to_wake.emplace_back(cs.cold->gate,
                             h2rust_stream_send_buffered(h, cs.call_id));
      }
    });
  } else {
    server_calls_.ForEach([&](ServerCallState& ss) {
      if (ss.cold != nullptr && ss.cold->gate != nullptr) {
        to_wake.emplace_back(ss.cold->gate,
                             h2rust_stream_send_buffered(h, ss.sid));
      }
    });
  }
  if (!to_wake.empty()) {
    post.PushAction([wakes = std::move(to_wake)]() mutable {
      for (auto& [g, buf] : wakes) {
        g->NotifyWritable(buf);
      }
    });
  }
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::DeliverSlowServerStarts() {
  for (auto& ps : deliver_server_starts_) {
    if (ps.flushed) continue;
    ps.flushed = true;
    DeliverServerStart(ps.sid, std::move(ps.initiator), std::move(ps.handler),
                       ps.msgs, ps.eos);
  }
  deliver_server_starts_.clear();
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::DeliverSlowClientDeliveries() {
  for (auto& pd : deliver_client_deliveries_) {
    if (pd.flushed) continue;
    pd.flushed = true;
    if (pd.handler.has_value()) {
      DeliverClientBatch(std::move(*pd.handler), pd.ever_spawned_recv,
                         std::move(pd.init_md), pd.fast_init_md, pd.msgs,
                         std::move(pd.trailing_md), pd.fast_trail_ok);
    }
  }
  deliver_client_deliveries_.clear();
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::DeliverStreamWork() {
  has_stream_deliveries_ = false;
  if (GPR_UNLIKELY(!deliver_server_pump_spawns_.empty())) {
    for (auto& sp : deliver_server_pump_spawns_) {
      SpawnServerOutboundWithPump(sp.sid, std::move(sp.initiator),
                                  std::move(sp.handler), std::move(sp.pump));
    }
    deliver_server_pump_spawns_.clear();
  }
  if (GPR_UNLIKELY(!deliver_client_pump_spawns_.empty())) {
    for (auto& cp : deliver_client_pump_spawns_) {
      SpawnClientRecvPump(cp.call_id, std::move(cp.handler),
                          std::move(cp.pump));
    }
    deliver_client_pump_spawns_.clear();
  }
  if (GPR_LIKELY(!deliver_pump_wakers_.empty())) {
    const size_t n = deliver_pump_wakers_.size();
    if (GPR_UNLIKELY(n >= 8)) {
      if (GPR_UNLIKELY(deliver_offload_mode_.load(std::memory_order_relaxed) !=
                       0)) {
        if (GPR_LIKELY((++deliver_sample_ctr_ & 2047u) != 0)) {
          DispatchPumpWakesOnEventEngine(event_engine_.get(),
                                         deliver_pump_wakers_.begin(), n);
          deliver_pump_wakers_.clear_woken();
          goto after_pump_wakers;
        }
        DeliverPumpWakersTimedInline(deliver_pump_wakers_.begin(), n);
        deliver_pump_wakers_.clear_woken();
        goto after_pump_wakers;
      }
      if (GPR_UNLIKELY((++deliver_sample_ctr_ & 31u) == 0)) {
        DeliverPumpWakersTimedInline(deliver_pump_wakers_.begin(), n);
        deliver_pump_wakers_.clear_woken();
        goto after_pump_wakers;
      }
    }
    for (size_t i = 0; i < n; ++i) {
      if (i + 2 < n) {
        const char* p2 = deliver_pump_wakers_[i + 2].party_hint;
        if (GPR_LIKELY(p2 != nullptr)) {
          H2RUST_PREFETCH_WRITE(p2);
          H2RUST_PREFETCH_WRITE(p2 + 64);
        }
      }
      deliver_pump_wakers_[i].waker.Wakeup();
    }
    deliver_pump_wakers_.clear_woken();
  }
after_pump_wakers:
  if (GPR_UNLIKELY(!deliver_server_stream_msgs_.empty())) {
    DeliverServerStreamMsgs();
  }
  if (GPR_UNLIKELY(!deliver_client_stream_msgs_.empty())) {
    DeliverClientStreamMsgs();
  }
}

void H2RustCore::CreditStreamConsumed(uint32_t id, uint32_t bytes) {
  PostLockWork post;
  {
    MutexLock lock(mu_);
    if (GPR_UNLIKELY(closed_)) return;
    bool check_drain = false;
    if (is_client_) {
      if (ClientCallState* cs = FindClientByCallId(id);
          cs != nullptr && cs->cold != nullptr) {
        DebitRecvBytesLocked(cs->cold->recv_bytes, bytes);
        check_drain =
            cs->cold->fc_wakeup_on_drain.load(std::memory_order_acquire) != 0;
      }
      h2rust_stream_consumed(handle_, id, bytes);
    } else {
      if (ServerCallState* ss = server_calls_.Find(id);
          ss != nullptr && ss->cold != nullptr) {
        DebitRecvBytesLocked(ss->cold->recv_bytes, bytes);
        check_drain =
            ss->cold->fc_wakeup_on_drain.load(std::memory_order_acquire) != 0;
      }
      h2rust_stream_consumed(handle_, id, bytes);
    }
    if (GPR_UNLIKELY(check_drain)) {
      OnStreamMailboxDrainedLocked(id, /*in_rust_cb=*/false,
                                   /*has_exact_wins=*/false, 0, 0, post);
    }
    if (GPR_UNLIKELY(h2rust_flush(handle_) != 0)) {
      DrainEventsLocked(post);
    }
    MaybeStartWriteLocked(post);
    MaybeDropEndpointLocked(post);
  }
  ExecutePostLockWork(post);
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::DeliverServerStreamMsgs() {
  for (auto& sm : deliver_server_stream_msgs_) {
    if (sm.flushed) continue;
    sm.flushed = true;
    if (GPR_LIKELY(sm.msgs.size() == 1 && !sm.do_fin)) {
      sm.initiator.SpawnPushMessage(sm.msgs[0].Materialize());
    } else {
      Party::WakeupHold hold(sm.initiator.party());
      for (size_t i = 0; i < sm.msgs.size(); ++i) {
        sm.initiator.SpawnPushMessage(sm.msgs[i].Materialize());
      }
      if (sm.do_fin) sm.initiator.SpawnFinishSends();
    }
  }
  deliver_server_stream_msgs_.clear();
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::DeliverClientStreamMsgs() {
  for (auto& cm : deliver_client_stream_msgs_) {
    if (cm.flushed) continue;
    cm.flushed = true;
    if (GPR_LIKELY(cm.msgs.size() == 1)) {
      cm.handler.SpawnPushMessage(cm.msgs[0].Materialize());
    } else {
      Party::WakeupHold hold(cm.handler.party());
      for (size_t i = 0; i < cm.msgs.size(); ++i) {
        cm.handler.SpawnPushMessage(cm.msgs[i].Materialize());
      }
    }
  }
  deliver_client_stream_msgs_.clear();
}

void H2RustCore::EnqueueFcOpLocked(FcOp&& op, PostLockWork& post)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (!op.msgs.empty()) {
    if (op.kind == FcOp::Kind::kClientMsgs) {
      if (ClientCallState* cs = FindClientByCallId(op.id);
          cs != nullptr && cs->cold != nullptr) {
        ++cs->cold->fc_queued_msg_ops;
      }
    } else if (op.kind == FcOp::Kind::kServerMsgs ||
               op.kind == FcOp::Kind::kServerStart) {
      if (ServerCallState* ss = server_calls_.Find(op.id);
          ss != nullptr && ss->cold != nullptr) {
        ++ss->cold->fc_queued_msg_ops;
      }
    }
  }
  fc_inbox_.push_back(std::move(op));
  if (!fc_loop_spawned_) {
    fc_loop_spawned_ = true;
    auto arena = arena_factory_->MakeArena();
    arena->SetContext<EventEngine>(event_engine_.get());
    fc_party_ = Party::Make(std::move(arena));
    post.EnsureSlow().spawn_fc_party = fc_party_;
  } else if (!fc_waker_.is_unwakeable()) {
    post.EnsureSlow().fc_waker = std::move(fc_waker_);
  }
}

void H2RustCore::SpawnFcLoop(RefCountedPtr<Party> fc_party) {
  fc_party->Spawn(
      "h2rust_recv_fc_loop",
      [self = Ref()]() -> Poll<absl::Status> { return self->PollFcLoop(); },
      [self = Ref()](absl::Status) {
        RefCountedPtr<Party> drop_party;
        {
          MutexLock lock(self->mu_);
          drop_party = std::move(self->fc_party_);
          self->fc_loop_spawned_ = false;
          self->fc_waker_ = Waker();
        }
      });
}

Poll<absl::Status> H2RustCore::PollFcLoop() {
  std::deque<FcOp> ops;
  bool is_closed = false;
  {
    MutexLock lock(mu_);
    ops.swap(fc_inbox_);
    is_closed = closed_;
  }
  std::vector<uint32_t> completed_no_defer_ops;
  for (auto& op : ops) {
    switch (op.kind) {
      case FcOp::Kind::kClientInitMd:
        if (op.client_handler.has_value() && op.md.has_value()) {
          op.client_handler->SpawnPushServerInitialMetadata(std::move(*op.md));
        }
        break;
      case FcOp::Kind::kClientMsgs:
        if (!op.msgs.empty()) {
          if (op.client_handler.has_value()) {
            for (size_t i = 0; i + 1 < op.msgs.size(); ++i) {
              op.client_handler->SpawnPushMessage(op.msgs[i].Materialize());
            }
            if (op.defer_bytes > 0) {
              auto fut = op.client_handler->SpawnPushMessageWithWaiting(
                  op.msgs.back().Materialize());
              pending_recv_fc_.push_back(PendingRecvFc{
                  op.id, op.defer_bytes,
                  [fut = std::move(fut)]() mutable { return fut(); }});
            } else {
              op.client_handler->SpawnPushMessage(op.msgs.back().Materialize());
              completed_no_defer_ops.push_back(op.id);
            }
          } else {
            completed_no_defer_ops.push_back(op.id);
          }
        }
        break;
      case FcOp::Kind::kClientTrailingMd:
        if (op.client_handler.has_value() && op.md.has_value()) {
          op.client_handler->SpawnPushServerTrailingMetadata(std::move(*op.md));
        }
        break;
      case FcOp::Kind::kServerStart: {
        const bool had_msgs = !op.msgs.empty();
        if (op.server_unstarted.has_value()) {
          DeliverServerStart(op.id, std::move(op.server_init),
                             std::move(*op.server_unstarted), op.msgs, op.eos);
        }
        if (had_msgs) {
          completed_no_defer_ops.push_back(op.id);
        }
        break;
      }
      case FcOp::Kind::kServerMsgs:
        if (!op.msgs.empty()) {
          for (size_t i = 0; i + 1 < op.msgs.size(); ++i) {
            op.server_init.SpawnPushMessage(op.msgs[i].Materialize());
          }
          if (op.defer_bytes > 0) {
            auto fut = op.server_init.SpawnPushMessageWithWaiting(
                op.msgs.back().Materialize());
            pending_recv_fc_.push_back(PendingRecvFc{
                op.id, op.defer_bytes,
                [fut = std::move(fut)]() mutable { return fut(); }});
          } else {
            op.server_init.SpawnPushMessage(op.msgs.back().Materialize());
            completed_no_defer_ops.push_back(op.id);
          }
        }
        if (op.eos) {
          op.server_init.SpawnFinishSends();
        }
        break;
      case FcOp::Kind::kServerFinish:
        op.server_init.SpawnFinishSends();
        break;
    }
  }
  std::vector<std::pair<uint32_t, uint32_t>> credited;
  for (size_t i = 0; i < pending_recv_fc_.size();) {
    if (pending_recv_fc_[i].poll().ready()) {
      credited.emplace_back(pending_recv_fc_[i].id, pending_recv_fc_[i].bytes);
      pending_recv_fc_[i] = std::move(pending_recv_fc_.back());
      pending_recv_fc_.pop_back();
    } else {
      ++i;
    }
  }
  if (!credited.empty() || !completed_no_defer_ops.empty()) {
    PostLockWork post;
    {
      MutexLock lock(mu_);
      if (!closed_) {
        std::vector<uint32_t> drain_wakeups;
        auto note_op_done =
            [&](uint32_t id, uint32_t debit_bytes)
                ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
                  if (is_client_) {
                    if (ClientCallState* cs = FindClientByCallId(id);
                        cs != nullptr && cs->cold != nullptr) {
                      if (debit_bytes > 0) {
                        DebitRecvBytesLocked(cs->cold->recv_bytes, debit_bytes);
                      }
                      if (cs->cold->fc_queued_msg_ops > 0) {
                        --cs->cold->fc_queued_msg_ops;
                      }
                      if (cs->cold->fc_queued_msg_ops == 0 &&
                          cs->cold->fc_wakeup_on_drain.load(
                              std::memory_order_acquire) != 0) {
                        drain_wakeups.push_back(id);
                      }
                    }
                  } else {
                    if (ServerCallState* ss = server_calls_.Find(id);
                        ss != nullptr && ss->cold != nullptr) {
                      if (debit_bytes > 0) {
                        DebitRecvBytesLocked(ss->cold->recv_bytes, debit_bytes);
                      }
                      if (ss->cold->fc_queued_msg_ops > 0) {
                        --ss->cold->fc_queued_msg_ops;
                      }
                      if (ss->cold->fc_queued_msg_ops == 0 &&
                          ss->cold->fc_wakeup_on_drain.load(
                              std::memory_order_acquire) != 0) {
                        drain_wakeups.push_back(id);
                      }
                    }
                  }
                };
        for (uint32_t id : completed_no_defer_ops) {
          note_op_done(id, /*debit_bytes=*/0);
        }
        for (const auto& [id, bytes] : credited) {
          note_op_done(id, bytes);
          h2rust_stream_consumed(handle_, id, bytes);
        }
        for (uint32_t id : drain_wakeups) {
          OnStreamMailboxDrainedLocked(id, /*in_rust_cb=*/false,
                                       /*has_exact_wins=*/false, 0, 0, post);
        }
        if (!credited.empty() || !drain_wakeups.empty()) {
          if (GPR_UNLIKELY(h2rust_flush(handle_) != 0)) {
            DrainEventsLocked(post);
          }
          MaybeStartWriteLocked(post);
          MaybeDropEndpointLocked(post);
        }
      }
    }
    ExecutePostLockWork(post);
  }
  if (is_closed) {
    pending_recv_fc_.clear();
    return absl::OkStatus();
  }
  {
    MutexLock lock(mu_);
    if (!fc_inbox_.empty() || closed_) {
      auto* activity = GetContext<Activity>();
      activity->ForceImmediateRepoll(activity->CurrentParticipant());
      return Pending{};
    }
    fc_waker_ = GetContext<Activity>()->MakeOwningWaker();
  }
  return Pending{};
}

void H2RustCore::OnBorrowedEvent(void* ctx, const H2RustEvent* ev)
    ABSL_NO_THREAD_SAFETY_ANALYSIS {
  auto* self = static_cast<H2RustCore*>(ctx);
  // Called strictly inside `ProcessReadAndDeliver` while `mu_` is held.
  self->HandleBorrowedEventLocked(*ev);
}

void H2RustCore::OnFlushDataChunks(void* ctx, const H2RustDataChunk* chunks,
                                   size_t count)
    ABSL_NO_THREAD_SAFETY_ANALYSIS {
  auto* self = static_cast<H2RustCore*>(ctx);
  // Called strictly inside `h2rust_feed_bytes_batched` while `mu_` is held.
  if (GPR_UNLIKELY(self->has_pending_disconnect_)) return;
  self->DeliverBatchedDataChunksLocked(chunks, count, /*in_rust_cb=*/true);
}

void H2RustCore::HandleBorrowedEventLocked(const H2RustEvent& ev)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (GPR_UNLIKELY(has_pending_disconnect_)) return;
  if (GPR_LIKELY(ev.kind == H2RUST_EVENT_UNARY_REQUEST)) {
    HandleUnaryRequestOnReadLoopLocked(ev);
    return;
  }
  if (GPR_LIKELY(ev.kind == H2RUST_EVENT_UNARY_RESPONSE)) {
    HandleUnaryResponseOnReadLoopLocked(ev, *active_post_);
    return;
  }
  if (GPR_UNLIKELY(ev.kind == H2RUST_EVENT_ACKED_HEADER_TABLE_SIZE)) {
    if (ev.u32_a != acked_header_table_size_) {
      acked_header_table_size_ = ev.u32_a;
      hpack_parser_.hpack_table()->SetMaxBytes(ev.u32_a);
    }
    ++hpack_decode_epoch_;
    const uint32_t acked_init_win = ev.u32_b;
    const uint32_t prev_acked_init_win = acked_init_stream_window_;
    acked_init_stream_window_ = acked_init_win;
    if (GPR_UNLIKELY(acked_init_win == 0)) {
      FlushUncreditedRecvBytesForZeroWindowLocked(/*in_rust_cb=*/true);
    } else if (GPR_UNLIKELY(acked_init_win < prev_acked_init_win)) {
      pending_shrink_fc_recheck_ = true;
    }
    return;
  }
  if (GPR_UNLIKELY(ev.kind == H2RUST_EVENT_RECV_DATA && ev.flags == 0 &&
                   ev.data_len >= kGrpcLpmHeaderSize)) {
    const uint8_t* d = ev.data_ptr;
    const uint32_t mlen = (static_cast<uint32_t>(d[1]) << 24) |
                          (static_cast<uint32_t>(d[2]) << 16) |
                          (static_cast<uint32_t>(d[3]) << 8) |
                          static_cast<uint32_t>(d[4]);
    if (GPR_UNLIKELY(kGrpcLpmHeaderSize + mlen == ev.data_len)) {
      if (HandleStreamDataLargeOnReadLoopLocked(ev, mlen,
                                                /*in_rust_cb=*/true)) {
        return;
      }
    }
  }
  HandleDataOrHeaderEventLocked(ev, /*on_read_loop=*/true,
                                /*in_rust_cb=*/true, *active_post_);
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::FlushPendingStreamCancelsLocked()
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (is_client_) {
    for (const PendingStreamCancel& item : pending_stream_cancels_) {
      h2rust_stream_cancel(handle_ro_, item.id,
                           H2ErrCode(http2::Http2ErrorCode::kCancel), nullptr,
                           0);
    }
  } else {
    for (const PendingStreamCancel& item : pending_stream_cancels_) {
      if (item.send_resource_exhausted) {
        SendServerLpmTooLargeTrailersLocked(item.id, item.sent_init_md,
                                            item.max_len);
      } else {
        h2rust_stream_cancel(handle_ro_, item.id,
                             H2ErrCode(http2::Http2ErrorCode::kCancel), nullptr,
                             0);
      }
    }
  }
  pending_stream_cancels_.clear();
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::HandleLpmErrorLocked(
    uint32_t id, LpmStatus st, bool in_rust_cb, PostLockWork& post,
    uint32_t effective_max_len) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  const absl::Status err =
      (st == LpmStatus::kTooLarge)
          ? absl::ResourceExhaustedError(absl::StrCat(
                is_client_ ? "CLIENT" : "SERVER",
                ": Received message larger than max (", effective_max_len, ")"))
          : absl::InternalError("Invalid gRPC length-prefixed message framing");
  if (is_client_) {
    ClientCallState* cs = FindClientByCallId(id);
    if (cs != nullptr && !cs->closed) {
      if (GPR_UNLIKELY(channelz_socket_ro_ != nullptr)) {
        channelz_socket_ro_->RecordStreamFailed();
      }
      if (cs->cold != nullptr && cs->cold->pending_queue_idx >= 0) {
        const int32_t idx = cs->cold->pending_queue_idx;
        cs->cold->pending_queue_idx = -1;
        if (static_cast<size_t>(idx) < pending_client_deliveries_.size()) {
          pending_client_deliveries_[idx].flushed = true;
        }
      }
      cs->closed = true;
      cs->trail_md_pushed = true;
      auto drop_handler = std::move(cs->handler);
      auto drop_cold = std::move(cs->cold);
      ReleaseCallRecvBytesLocked(drop_cold);
      EraseClientByCallId(id);
      Waker pump_waker;
      if (drop_cold != nullptr && drop_cold->pump_active != 0) {
        drop_cold->pump_active = 0;
        pump_waker = drop_cold->PushTrailers(
            /*fast_ok=*/false, MakeErrorTrailers(err, /*cancelled=*/true));
      }
      post.PushAction([h = std::move(drop_handler), c = std::move(drop_cold),
                       w = std::move(pump_waker), err]() mutable {
        if (c != nullptr && c->gate != nullptr) c->gate->NotifyClosed();
        if (!w.is_unwakeable()) {
          w.Wakeup();
        } else if (h.has_value()) {
          h->SpawnPushServerTrailingMetadata(
              MakeErrorTrailers(err, /*cancelled=*/true));
        }
        c.reset();
        h.reset();
      });
    }
    if (GPR_UNLIKELY(in_rust_cb)) {
      pending_stream_cancels_.emplace_back(
          PendingStreamCancel{id, false, false, 0});
    } else {
      h2rust_stream_cancel(
          handle_, id, H2ErrCode(http2::Http2ErrorCode::kCancel), nullptr, 0);
    }
  } else {
    bool sent_init_md = false;
    ServerCallState* ss = server_calls_.Find(id);
    if (ss != nullptr && !ss->closed) {
      sent_init_md = ss->sent_init_md;
      if (GPR_UNLIKELY(channelz_socket_ro_ != nullptr)) {
        channelz_socket_ro_->RecordStreamFailed();
      }
      if (ss->cold != nullptr && ss->cold->pending_queue_idx >= 0) {
        const int32_t idx = ss->cold->pending_queue_idx;
        ss->cold->pending_queue_idx = -1;
        if (static_cast<size_t>(idx) < pending_server_starts_.size()) {
          pending_server_starts_[idx].flushed = true;
        }
      }
      ss->closed = true;
      auto drop_init = std::move(ss->initiator);
      auto drop_cold = std::move(ss->cold);
      ReleaseCallRecvBytesLocked(drop_cold);
      server_calls_.Erase(id);
      Waker pump_waker;
      if (drop_cold != nullptr && drop_cold->pump_active != 0) {
        drop_cold->pump_active = 0;
        pump_waker = drop_cold->Abandon();
      }
      post.PushAction([init = std::move(drop_init), c = std::move(drop_cold),
                       w = std::move(pump_waker)]() mutable {
        if (c != nullptr && c->gate != nullptr) c->gate->NotifyClosed();
        w.Wakeup();
        init.SpawnCancel();
        c.reset();
      });
    }
    if (st == LpmStatus::kTooLarge) {
      if (GPR_UNLIKELY(in_rust_cb)) {
        pending_stream_cancels_.emplace_back(
            PendingStreamCancel{id, /*send_resource_exhausted=*/true,
                                sent_init_md, effective_max_len});
      } else {
        SendServerLpmTooLargeTrailersLocked(id, sent_init_md,
                                            effective_max_len);
      }
    } else if (GPR_UNLIKELY(in_rust_cb)) {
      pending_stream_cancels_.emplace_back(
          PendingStreamCancel{id, false, false, 0});
    } else {
      h2rust_stream_cancel(
          handle_, id, H2ErrCode(http2::Http2ErrorCode::kCancel), nullptr, 0);
    }
  }
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::FlushPendingImmConsumedLocked()
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  for (const auto& item : pending_imm_consumed_) {
    h2rust_stream_consumed(handle_ro_, item.id, item.bytes);
  }
  pending_imm_consumed_.clear();
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::FlushPendingMinProgressLocked()
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  for (const auto& item : pending_min_progress_) {
    h2rust_stream_set_min_progress(handle_ro_, item.id, item.bytes);
  }
  pending_min_progress_.clear();
}

GPR_ATTRIBUTE_NOINLINE uint32_t H2RustCore::ConsumeSlowRecvFcLocked(
    uint32_t id, uint32_t data_len, uint64_t& stream_recv_bytes,
    uint32_t& uncredited_recv_bytes, uint32_t& uncredited_msg_bytes,
    bool in_rust_cb, bool& wrote_fc) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  const uint32_t credit_bytes = data_len + uncredited_recv_bytes;
  const uint32_t defer_bytes = static_cast<uint32_t>(std::min<uint64_t>(
      credit_bytes, uint64_t{uncredited_msg_bytes} + data_len));
  const uint32_t imm_bytes = credit_bytes - defer_bytes;
  uncredited_recv_bytes = 0;
  uncredited_msg_bytes = 0;
  if (GPR_UNLIKELY(imm_bytes > 0)) {
    DebitRecvBytesLocked(stream_recv_bytes, imm_bytes);
    if (GPR_UNLIKELY(in_rust_cb)) {
      pending_imm_consumed_.emplace_back(PendingImmConsumed{id, imm_bytes});
    } else {
      h2rust_stream_consumed(handle_ro_, id, imm_bytes);
      wrote_fc = true;
    }
  }
  return defer_bytes;
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::DeliverSingleChunkSlowLocked(
    const H2RustDataChunk& c, bool in_rust_cb)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  H2RustEvent ev{};
  ev.kind = H2RUST_EVENT_RECV_DATA;
  ev.id = c.id;
  ev.flags = 0;
  ev.data_ptr = c.ptr;
  ev.data_len = c.len;
  HandleDataOrHeaderEventLocked(ev, /*on_read_loop=*/true, in_rust_cb,
                                *active_post_);
}

GPR_ATTRIBUTE_NOINLINE bool H2RustCore::DeliverSingleDataChunkLocked(
    const H2RustDataChunk& c, bool in_rust_cb)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (GPR_LIKELY(c.len >= kGrpcLpmHeaderSize)) {
    const uint8_t* d = c.ptr;
    const uint32_t mlen = (static_cast<uint32_t>(d[1]) << 24) |
                          (static_cast<uint32_t>(d[2]) << 16) |
                          (static_cast<uint32_t>(d[3]) << 8) |
                          static_cast<uint32_t>(d[4]);
    if (GPR_LIKELY(d[0] <= 1 && mlen <= ServerCallCold::kFast0MaxBytes &&
                   kGrpcLpmHeaderSize + mlen == c.len)) {
      const uint8_t cmp = d[0];
      const uint32_t init_win =
          local_init_stream_window_.load(std::memory_order_relaxed);
      const uint64_t fast_fc_limit =
          (init_win >= 4096 && conn_recv_bytes_ < (local_init_conn_window_ / 2))
              ? (init_win / 2)
              : 0;
      bool wrote_fc = false;
      if (is_client_) {
        ClientCallState* cs = FindClientByCallId(c.id);
        if (GPR_LIKELY(cs != nullptr && cs->fast_pump_ready &&
                       mlen <= ClientMaxRecvMsgLen(cs->has_custom_max_recv,
                                                   cs->handler))) {
          client_calls_.OnStreamMsgRecvd(*cs);
          ClientCallCold* cold = cs->cold.get();
          const uint64_t new_recv = cold->recv_bytes + c.len;
          cold->recv_bytes = new_recv;
          conn_recv_bytes_ += c.len;
          uint32_t defer_bytes = 0;
          if (GPR_LIKELY(new_recv < fast_fc_limit)) {
            cold->uncredited_recv_bytes += c.len;
            cold->uncredited_msg_bytes += c.len;
          } else {
            defer_bytes = ConsumeSlowRecvFcLocked(
                c.id, c.len, cold->recv_bytes, cold->uncredited_recv_bytes,
                cold->uncredited_msg_bytes, in_rust_cb, wrote_fc);
          }
          cold->PushSmallFast(cmp != 0, d + kGrpcLpmHeaderSize,
                              static_cast<uint8_t>(mlen), defer_bytes,
                              pending_pump_wakers_);
          if (GPR_UNLIKELY(cs->has_call_tracer && cs->handler.has_value())) {
            RecordCallIncomingBytes(cs->handler->arena(),
                                    9 + kGrpcLpmHeaderSize, mlen, 0);
          }
          if (channelz_socket_ro_ != nullptr && active_post_ != nullptr) {
            ++active_post_->cz_msgs_recvd;
          }
          return wrote_fc;
        }
      } else {
        ServerCallState* ss = server_calls_.Find(c.id);
        if (GPR_LIKELY(ss != nullptr && ss->fast_pump_ready &&
                       mlen <= max_recv_msg_len_)) {
          server_calls_.OnStreamMsgRecvd(*ss);
          RecordCallConcurrencyLocked(server_calls_.size(),
                                      server_calls_.ActiveWorkSize());
          ServerCallCold* cold = ss->cold.get();
          const uint64_t new_recv = cold->recv_bytes + c.len;
          cold->recv_bytes = new_recv;
          conn_recv_bytes_ += c.len;
          uint32_t defer_bytes = 0;
          if (GPR_LIKELY(new_recv < fast_fc_limit)) {
            cold->uncredited_recv_bytes += c.len;
            cold->uncredited_msg_bytes += c.len;
          } else {
            defer_bytes = ConsumeSlowRecvFcLocked(
                c.id, c.len, cold->recv_bytes, cold->uncredited_recv_bytes,
                cold->uncredited_msg_bytes, in_rust_cb, wrote_fc);
          }
          cold->PushSmallFast(cmp != 0, d + kGrpcLpmHeaderSize,
                              static_cast<uint8_t>(mlen), defer_bytes,
                              pending_pump_wakers_);
          if (GPR_UNLIKELY(ss->has_call_tracer)) {
            RecordCallIncomingBytes(ss->initiator.arena(),
                                    9 + kGrpcLpmHeaderSize, mlen, 0);
          }
          if (channelz_socket_ro_ != nullptr && active_post_ != nullptr) {
            ++active_post_->cz_msgs_recvd;
          }
          return wrote_fc;
        }
      }
    }
  }
  DeliverSingleChunkSlowLocked(c, in_rust_cb);
  return true;
}

GPR_ATTRIBUTE_NOINLINE bool H2RustCore::DeliverBatchedDataChunksLocked(
    const H2RustDataChunk* chunks, size_t count, bool in_rust_cb)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (GPR_UNLIKELY(count == 1)) {
    return DeliverSingleDataChunkLocked(chunks[0], in_rust_cb);
  }
  struct ResolvedChunk {
    void* cold;
    uint32_t id;
    uint8_t mlen;
    uint8_t cmp;
    uint8_t idx;
    uint8_t _pad;
  };
  ResolvedChunk resolved[kMaxBatchedDataChunks];
  size_t r = 0;
  const uint32_t init_win =
      local_init_stream_window_.load(std::memory_order_relaxed);
  const uint64_t fast_fc_limit =
      (init_win >= 4096 && conn_recv_bytes_ < (local_init_conn_window_ / 2))
          ? (init_win / 2)
          : 0;
  bool wrote_fc = false;

  auto flush_client_resolved = [&]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    for (size_t j = 0; j < r; ++j) {
      const auto& rc = resolved[j];
      auto* cold = static_cast<ClientCallCold*>(rc.cold);
      const H2RustDataChunk& c = chunks[rc.idx];
      const uint32_t data_len = c.len;
      const uint64_t new_recv = cold->recv_bytes + data_len;
      cold->recv_bytes = new_recv;
      conn_recv_bytes_ += data_len;
      uint32_t defer_bytes = 0;
      if (GPR_LIKELY(new_recv < fast_fc_limit)) {
        cold->uncredited_recv_bytes += data_len;
        cold->uncredited_msg_bytes += data_len;
      } else {
        defer_bytes = ConsumeSlowRecvFcLocked(
            rc.id, data_len, cold->recv_bytes, cold->uncredited_recv_bytes,
            cold->uncredited_msg_bytes, in_rust_cb, wrote_fc);
      }
      cold->PushSmallFast(rc.cmp != 0, c.ptr + kGrpcLpmHeaderSize, rc.mlen,
                          defer_bytes, pending_pump_wakers_);
    }
    if (channelz_socket_ro_ != nullptr && active_post_ != nullptr) {
      active_post_->cz_msgs_recvd += static_cast<uint32_t>(r);
    }
    r = 0;
  };

  auto flush_server_resolved = [&]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    RecordCallConcurrencyLocked(server_calls_.size(),
                                server_calls_.ActiveWorkSize());
    for (size_t j = 0; j < r; ++j) {
      const auto& rc = resolved[j];
      auto* cold = static_cast<ServerCallCold*>(rc.cold);
      const H2RustDataChunk& c = chunks[rc.idx];
      const uint32_t data_len = c.len;
      const uint64_t new_recv = cold->recv_bytes + data_len;
      cold->recv_bytes = new_recv;
      conn_recv_bytes_ += data_len;
      uint32_t defer_bytes = 0;
      if (GPR_LIKELY(new_recv < fast_fc_limit)) {
        cold->uncredited_recv_bytes += data_len;
        cold->uncredited_msg_bytes += data_len;
      } else {
        defer_bytes = ConsumeSlowRecvFcLocked(
            rc.id, data_len, cold->recv_bytes, cold->uncredited_recv_bytes,
            cold->uncredited_msg_bytes, in_rust_cb, wrote_fc);
      }
      cold->PushSmallFast(rc.cmp != 0, c.ptr + kGrpcLpmHeaderSize, rc.mlen,
                          defer_bytes, pending_pump_wakers_);
    }
    if (channelz_socket_ro_ != nullptr && active_post_ != nullptr) {
      active_post_->cz_msgs_recvd += static_cast<uint32_t>(r);
    }
    r = 0;
  };

  if (is_client_) {
    for (size_t i = 0; i < count; ++i) {
      const H2RustDataChunk& c = chunks[i];
      if (GPR_LIKELY(c.len >= kGrpcLpmHeaderSize)) {
        const uint8_t* d = c.ptr;
        const uint32_t mlen = (static_cast<uint32_t>(d[1]) << 24) |
                              (static_cast<uint32_t>(d[2]) << 16) |
                              (static_cast<uint32_t>(d[3]) << 8) |
                              static_cast<uint32_t>(d[4]);
        if (GPR_LIKELY(d[0] <= 1 && mlen <= ServerCallCold::kFast0MaxBytes &&
                       kGrpcLpmHeaderSize + mlen == c.len)) {
          ClientCallState* cs = FindClientByCallId(c.id);
          if (GPR_LIKELY(cs != nullptr && cs->fast_pump_ready &&
                         mlen <= ClientMaxRecvMsgLen(cs->has_custom_max_recv,
                                                     cs->handler))) {
            client_calls_.OnStreamMsgRecvd(*cs);
            if (GPR_UNLIKELY(cs->has_call_tracer && cs->handler.has_value())) {
              RecordCallIncomingBytes(cs->handler->arena(),
                                      9 + kGrpcLpmHeaderSize, mlen, 0);
            }
            char* cp = reinterpret_cast<char*>(cs->cold.get());
            H2RUST_PREFETCH_WRITE(cp);
            H2RUST_PREFETCH_WRITE(cp + 64);
            resolved[r++] = ResolvedChunk{cp,
                                          c.id,
                                          static_cast<uint8_t>(mlen),
                                          d[0],
                                          static_cast<uint8_t>(i),
                                          0};
            continue;
          }
        }
      }
      if (r > 0) flush_client_resolved();
      DeliverSingleChunkSlowLocked(c, in_rust_cb);
      wrote_fc = true;
    }
    if (GPR_LIKELY(r > 0)) flush_client_resolved();
  } else {
    for (size_t i = 0; i < count; ++i) {
      const H2RustDataChunk& c = chunks[i];
      if (GPR_LIKELY(c.len >= kGrpcLpmHeaderSize)) {
        const uint8_t* d = c.ptr;
        const uint32_t mlen = (static_cast<uint32_t>(d[1]) << 24) |
                              (static_cast<uint32_t>(d[2]) << 16) |
                              (static_cast<uint32_t>(d[3]) << 8) |
                              static_cast<uint32_t>(d[4]);
        if (GPR_LIKELY(d[0] <= 1 && mlen <= ServerCallCold::kFast0MaxBytes &&
                       kGrpcLpmHeaderSize + mlen == c.len)) {
          ServerCallState* ss = server_calls_.Find(c.id);
          if (GPR_LIKELY(ss != nullptr && ss->fast_pump_ready &&
                         mlen <= max_recv_msg_len_)) {
            server_calls_.OnStreamMsgRecvd(*ss);
            if (GPR_UNLIKELY(ss->has_call_tracer)) {
              RecordCallIncomingBytes(ss->initiator.arena(),
                                      9 + kGrpcLpmHeaderSize, mlen, 0);
            }
            char* cp = reinterpret_cast<char*>(ss->cold.get());
            H2RUST_PREFETCH_WRITE(cp);
            H2RUST_PREFETCH_WRITE(cp + 64);
            resolved[r++] = ResolvedChunk{cp,
                                          c.id,
                                          static_cast<uint8_t>(mlen),
                                          d[0],
                                          static_cast<uint8_t>(i),
                                          0};
            continue;
          }
        }
      }
      if (r > 0) flush_server_resolved();
      DeliverSingleChunkSlowLocked(c, in_rust_cb);
      wrote_fc = true;
    }
    if (GPR_LIKELY(r > 0)) flush_server_resolved();
  }

  // Hide initial Party cache/DTLB misses for the first 2 wakers behind
  // ExtractPendingDeliveriesLocked(), MaybeStartWriteWithLenLocked(),
  // mu_.Unlock(), and ee_read_buf_.Clear().
  const size_t wn = pending_pump_wakers_.size();
  if (wn > 0) {
    const char* p0 = pending_pump_wakers_[0].party_hint;
    if (GPR_LIKELY(p0 != nullptr)) {
      H2RUST_PREFETCH_WRITE(p0);
      H2RUST_PREFETCH_WRITE(p0 + 64);
    }
    if (wn > 1) {
      const char* p1 = pending_pump_wakers_[1].party_hint;
      if (GPR_LIKELY(p1 != nullptr)) {
        H2RUST_PREFETCH_WRITE(p1);
        H2RUST_PREFETCH_WRITE(p1 + 64);
      }
    }
  }
  return wrote_fc;
}

GPR_ATTRIBUTE_NOINLINE bool H2RustCore::HandleStreamDataLargeOnReadLoopLocked(
    const H2RustEvent& ev, uint32_t msg_len, bool in_rust_cb)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  const size_t len = ev.data_len;
  const uint8_t* data = ev.data_ptr;
  if (GPR_UNLIKELY(data[0] > 1 || msg_len > max_recv_msg_len_)) return false;
  const uint32_t data_len = static_cast<uint32_t>(len);
  auto fill_raw = [&]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) -> RawMsg {
    RawMsg raw;
    raw.flags = data[0] != 0 ? GRPC_WRITE_INTERNAL_COMPRESS : 0;
    raw.payload_len = msg_len;
    if (msg_len > 0) {
      if (GPR_LIKELY(msg_len <= GRPC_SLICE_INLINED_SIZE)) {
        raw.payload.refcount = nullptr;
        raw.payload.data.inlined.length = static_cast<uint8_t>(msg_len);
        std::memcpy(raw.payload.data.inlined.bytes, data + kGrpcLpmHeaderSize,
                    msg_len);
      } else {
        PopulateLargeRawMsgPayload(current_read_slice_, data, len, msg_len,
                                   raw.payload);
      }
    }
    return raw;
  };
  if (is_client_) {
    ClientCallState* cs = FindClientByCallId(ev.id);
    ClientCallCold* cold = (cs != nullptr) ? cs->cold.get() : nullptr;
    if (GPR_UNLIKELY(cold == nullptr || cold->pump_active == 0 ||
                     cold->lpm_nonempty != 0)) {
      return false;
    }
    if (GPR_UNLIKELY(msg_len > ClientMaxRecvMsgLen(cs->has_custom_max_recv,
                                                   cs->handler))) {
      return false;
    }
    client_calls_.OnStreamMsgRecvd(*cs);
    cold->recv_bytes += data_len;
    conn_recv_bytes_ += data_len;
    if (GPR_UNLIKELY(cs->has_call_tracer && cs->handler.has_value())) {
      RecordCallIncomingBytes(cs->handler->arena(), 9 + kGrpcLpmHeaderSize,
                              msg_len, 0);
    }
    if (GPR_UNLIKELY(channelz_socket_ro_ != nullptr)) {
      channelz_socket_ro_->RecordMessageReceived();
    }
    uint32_t defer_bytes = 0;
    if (GPR_LIKELY(UseFastRecvFc(cold->recv_bytes, /*eos=*/false))) {
      cold->uncredited_recv_bytes += data_len;
      cold->uncredited_msg_bytes += data_len;
    } else {
      bool dummy_wrote = false;
      defer_bytes = ConsumeSlowRecvFcLocked(
          ev.id, data_len, cold->recv_bytes, cold->uncredited_recv_bytes,
          cold->uncredited_msg_bytes, in_rust_cb, dummy_wrote);
    }
    Waker w = cold->PushOne(fill_raw(), defer_bytes);
    if (!w.is_unwakeable()) {
      pending_pump_wakers_.emplace_back(std::move(w), cold->party_hint);
    }
    return true;
  }
  ServerCallState* ss = server_calls_.Find(ev.id);
  ServerCallCold* cold = (ss != nullptr) ? ss->cold.get() : nullptr;
  if (GPR_UNLIKELY(cold == nullptr || cold->pump_active == 0 ||
                   cold->lpm_nonempty != 0)) {
    return false;
  }
  server_calls_.OnStreamMsgRecvd(*ss);
  RecordCallConcurrencyLocked(server_calls_.size(),
                              server_calls_.ActiveWorkSize());
  cold->recv_bytes += data_len;
  conn_recv_bytes_ += data_len;
  if (GPR_UNLIKELY(ss->has_call_tracer)) {
    RecordCallIncomingBytes(ss->initiator.arena(), 9 + kGrpcLpmHeaderSize,
                            msg_len, 0);
  }
  if (GPR_UNLIKELY(channelz_socket_ro_ != nullptr)) {
    channelz_socket_ro_->RecordMessageReceived();
  }
  uint32_t defer_bytes = 0;
  if (GPR_LIKELY(UseFastRecvFc(cold->recv_bytes, /*eos=*/false))) {
    cold->uncredited_recv_bytes += data_len;
    cold->uncredited_msg_bytes += data_len;
  } else {
    bool dummy_wrote = false;
    defer_bytes = ConsumeSlowRecvFcLocked(
        ev.id, data_len, cold->recv_bytes, cold->uncredited_recv_bytes,
        cold->uncredited_msg_bytes, in_rust_cb, dummy_wrote);
  }
  Waker w = cold->PushOne(fill_raw(), defer_bytes, /*fin=*/false);
  if (!w.is_unwakeable()) {
    pending_pump_wakers_.emplace_back(std::move(w), cold->party_hint);
  }
  return true;
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::HandleUnaryRequestDecodeErrorLocked(
    uint32_t sid, const absl::Status& st) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (IsHpackStreamError(st)) {
    FailServerStreamOnHpackErrorLocked(sid, /*in_rust_cb=*/true);
    return;
  }
  GRPC_TRACE_LOG(http, INFO)
      << "h2rust HPACK parse error on unary stream " << sid << ": " << st;
  RequestDisconnectLocked(H2ErrCode(http2::Http2ErrorCode::kCompressionError),
                          /*in_rust_cb=*/true);
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::HandleUnaryRequestFallbackLocked(
    uint32_t sid, CallInitiator initiator, UnstartedCallHandler handler,
    const H2RustEvent& ev, bool has_tracer) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  InlineRawMsgVec msgs;
  if (ev.len2 > 0) {
    const uint32_t max_len = max_recv_msg_len_;
    const LpmStatus lpm_st = ParseDirectRawMsgs(current_read_slice_, ev.ptr2,
                                                ev.len2, msgs, max_len);
    if (GPR_UNLIKELY(lpm_st != LpmStatus::kOk)) {
      HandleLpmErrorLocked(sid, lpm_st, /*in_rust_cb=*/true, *active_post_,
                           max_len);
      return;
    }
    if (GPR_UNLIKELY(has_tracer)) {
      const size_t lpm_hdrs = msgs.size() * kGrpcLpmHeaderSize;
      const size_t data_bytes = ev.len2 >= lpm_hdrs ? ev.len2 - lpm_hdrs : 0;
      RecordCallIncomingBytes(initiator.arena(), size_t{9} + lpm_hdrs,
                              data_bytes, 0);
    }
    if (channelz_socket_ro_ != nullptr && active_post_ != nullptr) {
      active_post_->cz_msgs_recvd += static_cast<uint32_t>(msgs.size());
    }
  }
  auto& ps = pending_server_starts_.emplace_back(
      sid, std::move(initiator), std::move(handler), /*eos=*/true);
  ps.msgs = std::move(msgs);
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::HandleUnaryResponseFallbackLocked(
    const H2RustEvent& ev, std::optional<CallHandler> handler,
    bool ever_spawned_recv, bool has_tracer, bool has_custom_max_recv,
    FastServerMd fast_init) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  InlineRawMsgVec msgs;
  if (ev.len2 > 0) {
    const uint32_t max_len = ClientMaxRecvMsgLen(has_custom_max_recv, handler);
    const LpmStatus lpm_st = ParseDirectRawMsgs(current_read_slice_, ev.ptr2,
                                                ev.len2, msgs, max_len);
    if (GPR_UNLIKELY(lpm_st != LpmStatus::kOk)) {
      if (channelz_socket_ro_ != nullptr && active_post_ != nullptr) {
        ++active_post_->cz_streams_failed;
      }
      if (handler.has_value()) {
        const absl::Status err =
            lpm_st == LpmStatus::kTooLarge
                ? absl::ResourceExhaustedError(
                      absl::StrCat("CLIENT: Received message larger than max (",
                                   max_len, ")"))
                : absl::InternalError("Invalid gRPC LPM framing");
        auto err_md = MakeErrorTrailers(err, /*cancelled=*/true);
        active_post_->PushAction(
            [h = std::move(*handler), em = std::move(err_md)]() mutable {
              h.SpawnPushServerTrailingMetadata(std::move(em));
            });
      }
      return;
    }
    if (GPR_UNLIKELY(has_tracer && handler.has_value())) {
      const size_t lpm_hdrs = msgs.size() * kGrpcLpmHeaderSize;
      const size_t data_bytes = ev.len2 >= lpm_hdrs ? ev.len2 - lpm_hdrs : 0;
      RecordCallIncomingBytes(handler->arena(), size_t{9} + lpm_hdrs,
                              data_bytes, 0);
    }
    if (channelz_socket_ro_ != nullptr && active_post_ != nullptr) {
      active_post_->cz_msgs_recvd += static_cast<uint32_t>(msgs.size());
    }
  }
  if (channelz_socket_ro_ != nullptr && active_post_ != nullptr) {
    ++active_post_->cz_streams_succeeded;
  }
  auto& pd = pending_client_deliveries_.emplace_back(
      ev.id, std::move(handler), ever_spawned_recv, ServerMetadataHandle(),
      fast_init, ServerMetadataHandle(), true);
  pd.msgs = std::move(msgs);
}

void H2RustCore::HandleUnaryRequestOnReadLoopLocked(const H2RustEvent& ev)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  const uint32_t sid = ev.id;
  if (GPR_UNLIKELY(call_destination_ == nullptr)) {
    HandleUnaryRequestNullDestLocked(ev);
    return;
  }
  server_calls_.PrefetchWrite(sid);
  auto arena = MakeServerCallArena();
  auto* md_slot = arena->New<H2RustServerClientMdSlot>();
  arena->SetContext<H2RustServerClientMdSlot>(md_slot);
  ClientMetadataHandle md(&md_slot->md, Arena::PooledDeleter(nullptr));
  CallTracer* const call_tracer = GPR_UNLIKELY(has_server_call_tracers_ro_)
                                      ? arena->GetContext<CallTracer>()
                                      : nullptr;
  absl::Status st =
      DecodeHeadersLocked(sid, ev.data_ptr, ev.data_len,
                          /*eos=*/false,
                          /*is_trailers=*/false, md.get(), call_tracer);
  if (GPR_UNLIKELY(!st.ok())) {
    if (GPR_UNLIKELY(call_tracer != nullptr)) {
      active_post_->PushAction(
          [m = std::move(md), a = std::move(arena)]() mutable {
            m.reset();
            a.reset();
          });
    }
    HandleUnaryRequestDecodeErrorLocked(sid, st);
    return;
  }
  md->Set(PeerString(), peer_string_.Ref());
  md->Set(LocalAddressString(), local_address_string_.Ref());
  auto pair = MakeCallPair(std::move(md), std::move(arena));
  CallInitiator init = pair.initiator;
  const bool has_ct = (call_tracer != nullptr);
  server_calls_.EmplaceUnary(sid, std::move(init), has_ct);
  RecordCallConcurrencyLocked(server_calls_.size(),
                              server_calls_.ActiveWorkSize());
  if (channelz_socket_ro_ != nullptr && active_post_ != nullptr) {
    ++active_post_->cz_streams_started_remote;
  }
  RawMsg raw;
  if (GPR_LIKELY(TryParseSingleDirectRawMsg(current_read_slice_, ev.ptr2,
                                            ev.len2, raw, max_recv_msg_len_))) {
    if (GPR_UNLIKELY(call_tracer != nullptr)) {
      call_tracer->RecordIncomingBytes(
          {18 + kGrpcLpmHeaderSize, raw.payload_len, ev.data_len});
    }
    if (channelz_socket_ro_ != nullptr && active_post_ != nullptr) {
      ++active_post_->cz_msgs_recvd;
    }
    pending_server_unaries_.emplace_back(sid, std::move(pair.initiator),
                                         std::move(pair.handler),
                                         std::move(raw));
    return;
  }
  if (GPR_UNLIKELY(call_tracer != nullptr)) {
    call_tracer->RecordIncomingBytes({9, 0, ev.data_len});
  }
  HandleUnaryRequestFallbackLocked(sid, std::move(pair.initiator),
                                   std::move(pair.handler), ev, has_ct);
}

void H2RustCore::HandleUnaryResponseOnReadLoopLocked(const H2RustEvent& ev,
                                                     PostLockWork& post)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  auto taken = client_calls_.TakeUnaryByCallId(ev.id);
  if (GPR_UNLIKELY(taken.cold != nullptr)) {
    ReleaseCallRecvBytesLocked(taken.cold);
  }
  if (taken.found) {
    MaybeScheduleIdleDisconnectLocked();
  }
  const FastServerMd fast_init =
      TryMatchFastServerMdLocked(ev.data_ptr, ev.data_len,
                                 /*is_trailers=*/false);
  const FastServerMd fast_trail =
      TryMatchFastServerMdLocked(ev.ptr3, ev.len3, /*is_trailers=*/true);
  if (GPR_LIKELY(taken.found && taken.cold == nullptr &&
                 taken.handler.has_value() &&
                 fast_init.kind == FastServerMd::Kind::kInitOk &&
                 fast_trail.kind == FastServerMd::Kind::kTrailOk)) {
    RawMsg raw;
    if (GPR_LIKELY(!taken.ever_spawned_recv &&
                   TryParseSingleDirectRawMsg(
                       current_read_slice_, ev.ptr2, ev.len2, raw,
                       ClientMaxRecvMsgLen(taken.has_custom_max_recv,
                                           taken.handler)))) {
      if (GPR_UNLIKELY(taken.has_call_tracer)) {
        RecordCallIncomingBytes(taken.handler->arena(), 27 + kGrpcLpmHeaderSize,
                                raw.payload_len, ev.data_len + ev.len3);
      }
      if (channelz_socket_ro_ != nullptr) {
        ++post.cz_msgs_recvd;
        ++post.cz_streams_succeeded;
      }
      pending_client_unaries_.emplace_back(std::move(*taken.handler), fast_init,
                                           std::move(raw));
      return;
    }
    if (GPR_UNLIKELY(taken.has_call_tracer)) {
      RecordCallIncomingBytes(taken.handler->arena(), 18, 0,
                              ev.data_len + ev.len3);
    }
    HandleUnaryResponseFallbackLocked(
        ev, std::move(taken.handler), taken.ever_spawned_recv,
        taken.has_call_tracer, taken.has_custom_max_recv, fast_init);
    return;
  }
  HandleUnaryResponseSlowLocked(ev, std::move(taken), fast_init, fast_trail,
                                post);
}

H2RUST_NOINLINE void H2RustCore::HandleUnaryResponseSlowLocked(
    const H2RustEvent& ev, ClientCallTable::TakenUnaryClient taken,
    FastServerMd fast_init, FastServerMd fast_trail, PostLockWork& post)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (!taken.found) {
    if (fast_init.kind == FastServerMd::Kind::kNone) {
      absl::Status st1 = DecodeHeadersLocked(ev.id, ev.data_ptr, ev.data_len,
                                             false, false, nullptr);
      if (!st1.ok() && !IsHpackStreamError(st1)) {
        RequestDisconnectLocked(
            H2ErrCode(http2::Http2ErrorCode::kCompressionError),
            /*in_rust_cb=*/true);
        return;
      }
    }
    if (fast_trail.kind == FastServerMd::Kind::kNone) {
      absl::Status st2 =
          DecodeHeadersLocked(ev.id, ev.ptr3, ev.len3, true, true, nullptr);
      if (!st2.ok() && !IsHpackStreamError(st2)) {
        RequestDisconnectLocked(
            H2ErrCode(http2::Http2ErrorCode::kCompressionError),
            /*in_rust_cb=*/true);
      }
    }
    return;
  }
  if (taken.cold != nullptr) {
    post.PushAction([c = std::move(taken.cold)]() mutable {
      if (c->gate != nullptr) c->gate->NotifyClosed();
      c.reset();
    });
  }
  Arena* const call_arena =
      taken.handler.has_value() ? taken.handler->arena() : nullptr;
  CallTracer* const call_tracer =
      call_arena != nullptr ? call_arena->GetContext<CallTracer>() : nullptr;
  ServerMetadataHandle init_md;
  if (fast_init.kind != FastServerMd::Kind::kInitOk) {
    fast_init = FastServerMd{};
    ServerMetadataHandle md;
    grpc_metadata_batch* target = nullptr;
    if (taken.handler.has_value()) {
      md = MakeArenaMetadata<ServerMetadata>(call_arena);
      target = md.get();
    }
    absl::Status st1 = DecodeHeadersLocked(ev.id, ev.data_ptr, ev.data_len,
                                           false, false, target, call_tracer);
    if (!st1.ok()) {
      if (IsHpackStreamError(st1)) {
        absl::Status st2 =
            DecodeHeadersLocked(ev.id, ev.ptr3, ev.len3, true, true, nullptr);
        if (!st2.ok() && !IsHpackStreamError(st2)) {
          RequestDisconnectLocked(
              H2ErrCode(http2::Http2ErrorCode::kCompressionError),
              /*in_rust_cb=*/true);
        }
        if (taken.handler.has_value()) {
          auto err_md = MakeErrorTrailers(st1, /*cancelled=*/true);
          post.PushAction([h = std::move(*taken.handler), m = std::move(md),
                           em = std::move(err_md)]() mutable {
            m.reset();
            h.SpawnPushServerTrailingMetadata(std::move(em));
          });
        }
      } else {
        RequestDisconnectLocked(
            H2ErrCode(http2::Http2ErrorCode::kCompressionError),
            /*in_rust_cb=*/true);
        if (taken.handler.has_value()) {
          post.PushAction(
              [h = std::move(taken.handler), m = std::move(md)]() mutable {
                m.reset();
                h.reset();
              });
        }
      }
      return;
    }
    if (target != nullptr) {
      md->Set(PeerString(), peer_string_.Ref());
      init_md = std::move(md);
    }
  }
  const bool fast_trail_ok = (fast_trail.kind == FastServerMd::Kind::kTrailOk);
  ServerMetadataHandle trail_md;
  if (!fast_trail_ok) {
    ServerMetadataHandle md;
    grpc_metadata_batch* target = nullptr;
    if (taken.handler.has_value()) {
      md = MakeArenaMetadata<ServerMetadata>(call_arena);
      target = md.get();
    }
    absl::Status st2 = DecodeHeadersLocked(ev.id, ev.ptr3, ev.len3, true, true,
                                           target, call_tracer);
    if (!st2.ok()) {
      if (IsHpackStreamError(st2)) {
        if (taken.handler.has_value()) {
          auto err_md = MakeErrorTrailers(st2, /*cancelled=*/true);
          post.PushAction([h = std::move(*taken.handler),
                           im = std::move(init_md), tm = std::move(md),
                           em = std::move(err_md)]() mutable {
            tm.reset();
            im.reset();
            h.SpawnPushServerTrailingMetadata(std::move(em));
          });
        }
      } else {
        RequestDisconnectLocked(
            H2ErrCode(http2::Http2ErrorCode::kCompressionError),
            /*in_rust_cb=*/true);
        if (taken.handler.has_value() || init_md != nullptr) {
          post.PushAction([h = std::move(taken.handler),
                           im = std::move(init_md),
                           tm = std::move(md)]() mutable {
            tm.reset();
            im.reset();
            h.reset();
          });
        }
      }
      return;
    }
    if (target != nullptr) {
      trail_md = std::move(md);
    }
  }
  if (!taken.handler.has_value()) return;
  InlineRawMsgVec msgs;
  if (ev.len2 > 0) {
    const uint32_t max_len =
        ClientMaxRecvMsgLen(taken.has_custom_max_recv, taken.handler);
    const LpmStatus lpm_st = ParseDirectRawMsgs(current_read_slice_, ev.ptr2,
                                                ev.len2, msgs, max_len);
    if (GPR_UNLIKELY(lpm_st != LpmStatus::kOk)) {
      if (GPR_UNLIKELY(channelz_socket_ro_ != nullptr)) {
        channelz_socket_ro_->RecordStreamFailed();
      }
      const absl::Status err =
          lpm_st == LpmStatus::kTooLarge
              ? absl::ResourceExhaustedError(absl::StrCat(
                    "CLIENT: Received message larger than max (", max_len, ")"))
              : absl::InternalError("Invalid gRPC LPM framing");
      auto err_md = MakeErrorTrailers(err, /*cancelled=*/true);
      post.PushAction([h = std::move(*taken.handler), im = std::move(init_md),
                       tm = std::move(trail_md),
                       em = std::move(err_md)]() mutable {
        im.reset();
        tm.reset();
        h.SpawnPushServerTrailingMetadata(std::move(em));
      });
      return;
    }
    if (GPR_UNLIKELY(channelz_socket_ro_ != nullptr)) {
      for (size_t i = 0; i < msgs.size(); ++i) {
        channelz_socket_ro_->RecordMessageReceived();
      }
    }
  }
  if (GPR_UNLIKELY(channelz_socket_ro_ != nullptr)) {
    const bool ok_status =
        fast_trail_ok ||
        (trail_md != nullptr &&
         trail_md->get(GrpcStatusMetadata()).value_or(GRPC_STATUS_OK) ==
             GRPC_STATUS_OK);
    if (ok_status) {
      channelz_socket_ro_->RecordStreamSucceeded();
    } else {
      channelz_socket_ro_->RecordStreamFailed();
    }
  }
  if (GPR_UNLIKELY(call_tracer != nullptr)) {
    const size_t lpm_hdrs = msgs.size() * kGrpcLpmHeaderSize;
    const size_t data_bytes = ev.len2 >= lpm_hdrs ? ev.len2 - lpm_hdrs : 0;
    call_tracer->RecordIncomingBytes(
        {size_t{18} + (ev.len2 > 0 ? size_t{9} + lpm_hdrs : size_t{0}),
         data_bytes, ev.data_len + ev.len3});
  }
  auto& pd = pending_client_deliveries_.emplace_back(
      ev.id, std::move(taken.handler), taken.ever_spawned_recv,
      std::move(init_md), fast_init, std::move(trail_md), fast_trail_ok);
  pd.msgs = std::move(msgs);
}

void H2RustCore::MigrateClientPendingToFcLocked(ClientCallState& cs,
                                                PostLockWork& post)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (cs.cold != nullptr && cs.cold->pending_queue_idx >= 0) {
    auto& slot = pending_client_deliveries_[cs.cold->pending_queue_idx];
    cs.cold->pending_queue_idx = -1;
    if (!slot.flushed) {
      slot.flushed = true;
      cs.ever_spawned_recv = true;
      if ((slot.fast_init_md.kind != FastServerMd::Kind::kNone ||
           slot.init_md != nullptr) &&
          cs.handler.has_value()) {
        FcOp op;
        op.kind = FcOp::Kind::kClientInitMd;
        op.id = cs.call_id;
        op.client_handler = *cs.handler;
        op.md = slot.fast_init_md.kind != FastServerMd::Kind::kNone
                    ? MaterializeFastServerMd(cs.handler->arena(),
                                              slot.fast_init_md, &peer_string_)
                    : std::move(slot.init_md);
        EnqueueFcOpLocked(std::move(op), post);
      }
      if (!slot.msgs.empty() && cs.handler.has_value()) {
        FcOp op;
        op.kind = FcOp::Kind::kClientMsgs;
        op.id = cs.call_id;
        op.client_handler = *cs.handler;
        op.msgs = std::move(slot.msgs);
        EnqueueFcOpLocked(std::move(op), post);
      }
    }
  }
  if (!pending_client_stream_msgs_.empty()) {
    for (auto& cm : pending_client_stream_msgs_) {
      if (cm.flushed || cm.call_id != cs.call_id) continue;
      cm.flushed = true;
      cs.ever_spawned_recv = true;
      if (!cm.msgs.empty()) {
        FcOp op;
        op.kind = FcOp::Kind::kClientMsgs;
        op.id = cs.call_id;
        op.client_handler = std::move(cm.handler);
        op.msgs = std::move(cm.msgs);
        EnqueueFcOpLocked(std::move(op), post);
      }
    }
  }
}

void H2RustCore::MigrateServerPendingToFcLocked(ServerCallState& ss,
                                                PostLockWork& post)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (ss.cold != nullptr && ss.cold->pending_queue_idx >= 0) {
    auto& slot = pending_server_starts_[ss.cold->pending_queue_idx];
    ss.cold->pending_queue_idx = -1;
    if (!slot.flushed) {
      slot.flushed = true;
      FcOp op;
      op.kind = FcOp::Kind::kServerStart;
      op.id = slot.sid;
      op.server_init = std::move(slot.initiator);
      op.server_unstarted.emplace(std::move(slot.handler));
      op.msgs = std::move(slot.msgs);
      op.eos = slot.eos;
      EnqueueFcOpLocked(std::move(op), post);
    }
  }
  if (!pending_server_stream_msgs_.empty()) {
    for (auto& sm : pending_server_stream_msgs_) {
      if (sm.flushed || sm.sid != ss.sid) continue;
      sm.flushed = true;
      if (!sm.msgs.empty()) {
        FcOp op;
        op.kind = FcOp::Kind::kServerMsgs;
        op.id = sm.sid;
        op.server_init = sm.initiator;
        op.msgs = std::move(sm.msgs);
        EnqueueFcOpLocked(std::move(op), post);
      }
      if (sm.do_fin) {
        FcOp fin;
        fin.kind = FcOp::Kind::kServerFinish;
        fin.id = sm.sid;
        fin.server_init = std::move(sm.initiator);
        EnqueueFcOpLocked(std::move(fin), post);
      }
    }
  }
}

H2RUST_NOINLINE void H2RustCore::HandleDataOrHeaderEventLocked(
    const H2RustEvent& ev, bool on_read_loop, bool in_rust_cb,
    PostLockWork& post) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  switch (ev.kind) {
    case H2RUST_EVENT_UNARY_REQUEST: {
      const uint32_t sid = ev.id;
      if (GPR_UNLIKELY(call_destination_ == nullptr)) {
        absl::Status st = DecodeHeadersLocked(sid, ev.data_ptr, ev.data_len,
                                              false, false, nullptr);
        if (!st.ok() && !IsHpackStreamError(st)) {
          GRPC_TRACE_LOG(http, INFO)
              << "h2rust HPACK parse error on unary stream " << sid << ": "
              << st;
          RequestDisconnectLocked(
              H2ErrCode(http2::Http2ErrorCode::kCompressionError), in_rust_cb);
        }
        return;
      }
      server_calls_.PrefetchWrite(sid);
      auto arena = MakeServerCallArena();
      auto* md_slot = arena->New<H2RustServerClientMdSlot>();
      arena->SetContext<H2RustServerClientMdSlot>(md_slot);
      ClientMetadataHandle md(&md_slot->md, Arena::PooledDeleter(nullptr));
      CallTracer* const call_tracer = GPR_UNLIKELY(has_server_call_tracers_ro_)
                                          ? arena->GetContext<CallTracer>()
                                          : nullptr;
      absl::Status st =
          DecodeHeadersLocked(sid, ev.data_ptr, ev.data_len,
                              /*eos=*/false,
                              /*is_trailers=*/false, md.get(), call_tracer);
      if (GPR_UNLIKELY(!st.ok())) {
        if (GPR_UNLIKELY(call_tracer != nullptr)) {
          post.PushAction([m = std::move(md), a = std::move(arena)]() mutable {
            m.reset();
            a.reset();
          });
        }
        if (IsHpackStreamError(st)) {
          FailServerStreamOnHpackErrorLocked(sid, in_rust_cb);
        } else {
          GRPC_TRACE_LOG(http, INFO)
              << "h2rust HPACK parse error on unary stream " << sid << ": "
              << st;
          RequestDisconnectLocked(
              H2ErrCode(http2::Http2ErrorCode::kCompressionError), in_rust_cb);
        }
        return;
      }
      md->Set(PeerString(), peer_string_.Ref());
      md->Set(LocalAddressString(), local_address_string_.Ref());
      auto pair = MakeCallPair(std::move(md), std::move(arena));
      CallInitiator init = pair.initiator;
      server_calls_.Emplace(sid, std::move(init), -1,
                            /*finish_called=*/true, call_tracer != nullptr);
      RecordCallConcurrencyLocked(server_calls_.size(),
                                  server_calls_.ActiveWorkSize());
      if (GPR_UNLIKELY(channelz_socket_ro_ != nullptr)) {
        channelz_socket_ro_->RecordStreamStartedFromRemote();
      }
      InlineRawMsgVec msgs;
      if (ev.len2 > 0) {
        const uint32_t max_len = max_recv_msg_len_;
        const LpmStatus lpm_st = ParseDirectRawMsgs(
            current_read_slice_, ev.ptr2, ev.len2, msgs, max_len);
        if (GPR_UNLIKELY(lpm_st != LpmStatus::kOk)) {
          HandleLpmErrorLocked(sid, lpm_st, in_rust_cb, post, max_len);
          return;
        }
        if (GPR_UNLIKELY(channelz_socket_ro_ != nullptr)) {
          for (size_t i = 0; i < msgs.size(); ++i) {
            channelz_socket_ro_->RecordMessageReceived();
          }
        }
      }
      if (GPR_UNLIKELY(call_tracer != nullptr)) {
        const size_t lpm_hdrs = msgs.size() * kGrpcLpmHeaderSize;
        const size_t data_bytes = ev.len2 >= lpm_hdrs ? ev.len2 - lpm_hdrs : 0;
        call_tracer->RecordIncomingBytes(
            {size_t{9} + (ev.len2 > 0 ? size_t{9} + lpm_hdrs : size_t{0}),
             data_bytes, ev.data_len});
      }
      if (GPR_LIKELY(on_read_loop)) {
        auto& ps = pending_server_starts_.emplace_back(
            sid, std::move(pair.initiator), std::move(pair.handler),
            /*eos=*/true);
        ps.msgs = std::move(msgs);
      } else {
        post.PushAction([this, sid, init = std::move(pair.initiator),
                         handler = std::move(pair.handler),
                         msgs = std::move(msgs)]() mutable {
          DeliverServerStart(sid, std::move(init), std::move(handler), msgs,
                             /*eos=*/true);
        });
      }
      return;
    }
    case H2RUST_EVENT_UNARY_RESPONSE: {
      auto taken = client_calls_.TakeUnaryByCallId(ev.id);
      if (GPR_UNLIKELY(taken.cold != nullptr)) {
        ReleaseCallRecvBytesLocked(taken.cold);
      }
      if (taken.found) {
        MaybeScheduleIdleDisconnectLocked();
      }
      if (GPR_UNLIKELY(!taken.found)) {
        if (TryMatchFastServerMdLocked(ev.data_ptr, ev.data_len,
                                       /*is_trailers=*/false)
                .kind == FastServerMd::Kind::kNone) {
          absl::Status st1 = DecodeHeadersLocked(
              ev.id, ev.data_ptr, ev.data_len, false, false, nullptr);
          if (!st1.ok() && !IsHpackStreamError(st1)) {
            RequestDisconnectLocked(
                H2ErrCode(http2::Http2ErrorCode::kCompressionError),
                in_rust_cb);
            return;
          }
        }
        if (TryMatchFastServerMdLocked(ev.ptr3, ev.len3, /*is_trailers=*/true)
                .kind == FastServerMd::Kind::kNone) {
          absl::Status st2 =
              DecodeHeadersLocked(ev.id, ev.ptr3, ev.len3, true, true, nullptr);
          if (!st2.ok() && !IsHpackStreamError(st2)) {
            RequestDisconnectLocked(
                H2ErrCode(http2::Http2ErrorCode::kCompressionError),
                in_rust_cb);
          }
        }
        return;
      }
      if (GPR_UNLIKELY(taken.cold != nullptr)) {
        post.PushAction([c = std::move(taken.cold)]() mutable {
          if (c->gate != nullptr) c->gate->NotifyClosed();
          c.reset();
        });
      }
      CallTracer* const resp_call_tracer =
          (GPR_UNLIKELY(taken.has_call_tracer) && taken.handler.has_value() &&
           taken.handler->arena() != nullptr)
              ? taken.handler->arena()->GetContext<CallTracer>()
              : nullptr;
      FastServerMd fast_init = TryMatchFastServerMdLocked(
          ev.data_ptr, ev.data_len, /*is_trailers=*/false);
      ServerMetadataHandle init_md;
      if (GPR_UNLIKELY(fast_init.kind != FastServerMd::Kind::kInitOk)) {
        fast_init = FastServerMd{};
        ServerMetadataHandle md;
        grpc_metadata_batch* target = nullptr;
        if (taken.handler.has_value()) {
          md = MakeArenaMetadata<ServerMetadata>(taken.handler->arena());
          target = md.get();
        }
        absl::Status st1 =
            DecodeHeadersLocked(ev.id, ev.data_ptr, ev.data_len, false, false,
                                target, resp_call_tracer);
        if (GPR_UNLIKELY(!st1.ok())) {
          if (IsHpackStreamError(st1)) {
            absl::Status st2 = DecodeHeadersLocked(ev.id, ev.ptr3, ev.len3,
                                                   true, true, nullptr);
            if (!st2.ok() && !IsHpackStreamError(st2)) {
              RequestDisconnectLocked(
                  H2ErrCode(http2::Http2ErrorCode::kCompressionError),
                  in_rust_cb);
            }
            if (taken.handler.has_value()) {
              auto err_md = MakeErrorTrailers(st1, /*cancelled=*/true);
              post.PushAction([h = std::move(*taken.handler), m = std::move(md),
                               em = std::move(err_md)]() mutable {
                m.reset();
                h.SpawnPushServerTrailingMetadata(std::move(em));
              });
            }
          } else {
            RequestDisconnectLocked(
                H2ErrCode(http2::Http2ErrorCode::kCompressionError),
                in_rust_cb);
            if (taken.handler.has_value()) {
              post.PushAction(
                  [h = std::move(taken.handler), m = std::move(md)]() mutable {
                    m.reset();
                    h.reset();
                  });
            }
          }
          return;
        }
        if (target != nullptr) {
          md->Set(PeerString(), peer_string_.Ref());
          init_md = std::move(md);
        }
      }
      FastServerMd fast_trail =
          TryMatchFastServerMdLocked(ev.ptr3, ev.len3, /*is_trailers=*/true);
      bool fast_trail_ok = (fast_trail.kind == FastServerMd::Kind::kTrailOk);
      ServerMetadataHandle trail_md;
      if (GPR_UNLIKELY(!fast_trail_ok)) {
        ServerMetadataHandle md;
        grpc_metadata_batch* target = nullptr;
        if (taken.handler.has_value()) {
          md = MakeArenaMetadata<ServerMetadata>(taken.handler->arena());
          target = md.get();
        }
        absl::Status st2 = DecodeHeadersLocked(ev.id, ev.ptr3, ev.len3, true,
                                               true, target, resp_call_tracer);
        if (GPR_UNLIKELY(!st2.ok())) {
          if (IsHpackStreamError(st2)) {
            if (taken.handler.has_value()) {
              auto err_md = MakeErrorTrailers(st2, /*cancelled=*/true);
              post.PushAction([h = std::move(*taken.handler),
                               im = std::move(init_md), tm = std::move(md),
                               em = std::move(err_md)]() mutable {
                tm.reset();
                im.reset();
                h.SpawnPushServerTrailingMetadata(std::move(em));
              });
            }
          } else {
            RequestDisconnectLocked(
                H2ErrCode(http2::Http2ErrorCode::kCompressionError),
                in_rust_cb);
            if (taken.handler.has_value() || init_md != nullptr) {
              post.PushAction([h = std::move(taken.handler),
                               im = std::move(init_md),
                               tm = std::move(md)]() mutable {
                tm.reset();
                im.reset();
                h.reset();
              });
            }
          }
          return;
        }
        if (target != nullptr) {
          trail_md = std::move(md);
        }
      }
      if (GPR_UNLIKELY(!taken.handler.has_value())) return;
      InlineRawMsgVec msgs;
      if (ev.len2 > 0) {
        const uint32_t max_len =
            ClientMaxRecvMsgLen(taken.has_custom_max_recv, taken.handler);
        const LpmStatus lpm_st = ParseDirectRawMsgs(
            current_read_slice_, ev.ptr2, ev.len2, msgs, max_len);
        if (GPR_UNLIKELY(lpm_st != LpmStatus::kOk)) {
          if (GPR_UNLIKELY(channelz_socket_ro_ != nullptr)) {
            channelz_socket_ro_->RecordStreamFailed();
          }
          const absl::Status err =
              lpm_st == LpmStatus::kTooLarge
                  ? absl::ResourceExhaustedError(absl::StrCat(
                        "CLIENT: Received message larger than max (", max_len,
                        ")"))
                  : absl::InternalError("Invalid gRPC LPM framing");
          auto err_md = MakeErrorTrailers(err, /*cancelled=*/true);
          post.PushAction([h = std::move(*taken.handler),
                           im = std::move(init_md), tm = std::move(trail_md),
                           em = std::move(err_md)]() mutable {
            im.reset();
            tm.reset();
            h.SpawnPushServerTrailingMetadata(std::move(em));
          });
          return;
        }
      }
      if (GPR_UNLIKELY(resp_call_tracer != nullptr)) {
        const size_t lpm_hdrs = msgs.size() * kGrpcLpmHeaderSize;
        const size_t data_bytes = ev.len2 >= lpm_hdrs ? ev.len2 - lpm_hdrs : 0;
        resp_call_tracer->RecordIncomingBytes(
            {size_t{18} + (ev.len2 > 0 ? size_t{9} + lpm_hdrs : size_t{0}),
             data_bytes, ev.data_len + ev.len3});
      }
      if (GPR_UNLIKELY(channelz_socket_ro_ != nullptr)) {
        for (size_t i = 0; i < msgs.size(); ++i) {
          channelz_socket_ro_->RecordMessageReceived();
        }
        const bool ok_status =
            fast_trail_ok ||
            (trail_md != nullptr &&
             trail_md->get(GrpcStatusMetadata()).value_or(GRPC_STATUS_OK) ==
                 GRPC_STATUS_OK);
        if (ok_status) {
          channelz_socket_ro_->RecordStreamSucceeded();
        } else {
          channelz_socket_ro_->RecordStreamFailed();
        }
      }
      if (GPR_LIKELY(on_read_loop)) {
        auto& pd = pending_client_deliveries_.emplace_back(
            ev.id, std::move(taken.handler), taken.ever_spawned_recv,
            std::move(init_md), fast_init, std::move(trail_md), fast_trail_ok);
        pd.msgs = std::move(msgs);
      } else {
        post.PushAction([this, h = std::move(*taken.handler),
                         ever = taken.ever_spawned_recv,
                         im = std::move(init_md), fi = fast_init,
                         msgs = std::move(msgs), tm = std::move(trail_md),
                         ft = fast_trail_ok]() mutable {
          DeliverClientBatch(std::move(h), ever, std::move(im), fi, msgs,
                             std::move(tm), ft);
        });
      }
      return;
    }
    case H2RUST_EVENT_INCOMING_STREAM: {
      const uint32_t sid = ev.id;
      const bool eos = (ev.flags != 0);
      if (GPR_UNLIKELY(call_destination_ == nullptr)) {
        absl::Status st = DecodeHeadersLocked(sid, ev.data_ptr, ev.data_len,
                                              eos, false, nullptr);
        if (!st.ok() && !IsHpackStreamError(st)) {
          GRPC_TRACE_LOG(http, INFO)
              << "h2rust HPACK parse error on incoming stream " << sid << ": "
              << st;
          RequestDisconnectLocked(
              H2ErrCode(http2::Http2ErrorCode::kCompressionError), in_rust_cb);
        }
        return;
      }
      server_calls_.PrefetchWrite(sid);
      auto arena = MakeServerCallArena();
      auto* md_slot = arena->New<H2RustServerClientMdSlot>();
      arena->SetContext<H2RustServerClientMdSlot>(md_slot);
      ClientMetadataHandle md(&md_slot->md, Arena::PooledDeleter(nullptr));
      CallTracer* const call_tracer = GPR_UNLIKELY(has_server_call_tracers_ro_)
                                          ? arena->GetContext<CallTracer>()
                                          : nullptr;
      absl::Status st = DecodeHeadersLocked(sid, ev.data_ptr, ev.data_len, eos,
                                            false, md.get(), call_tracer);
      if (!st.ok()) {
        if (GPR_UNLIKELY(call_tracer != nullptr)) {
          post.PushAction([m = std::move(md), a = std::move(arena)]() mutable {
            m.reset();
            a.reset();
          });
        }
        if (IsHpackStreamError(st)) {
          FailServerStreamOnHpackErrorLocked(sid, in_rust_cb);
        } else {
          GRPC_TRACE_LOG(http, INFO)
              << "h2rust HPACK parse error on incoming stream " << sid << ": "
              << st;
          RequestDisconnectLocked(
              H2ErrCode(http2::Http2ErrorCode::kCompressionError), in_rust_cb);
        }
        return;
      }
      if (GPR_UNLIKELY(call_tracer != nullptr)) {
        call_tracer->RecordIncomingBytes({9, 0, ev.data_len});
      }
      if (GPR_UNLIKELY(channelz_socket_ro_ != nullptr)) {
        channelz_socket_ro_->RecordStreamStartedFromRemote();
      }
      md->Set(PeerString(), peer_string_.Ref());
      md->Set(LocalAddressString(), local_address_string_.Ref());
      auto pair = MakeCallPair(std::move(md), std::move(arena));
      CallInitiator init = pair.initiator;
      if (on_read_loop) {
        const int32_t idx = static_cast<int32_t>(pending_server_starts_.size());
        if (!eos) has_incomplete_server_starts_ = true;
        pending_server_starts_.emplace_back(sid, std::move(pair.initiator),
                                            std::move(pair.handler), eos);
        ServerCallState& ss = server_calls_.Emplace(
            sid, std::move(init), eos ? -1 : idx, eos, call_tracer != nullptr);
        if (!eos) server_calls_.MarkStream(ss);
        RecordCallConcurrencyLocked(server_calls_.size(),
                                    server_calls_.ActiveWorkSize());
      } else {
        ServerCallState& ss =
            server_calls_.Emplace(sid, init, -1, eos, call_tracer != nullptr);
        if (!eos) server_calls_.MarkStream(ss);
        RecordCallConcurrencyLocked(server_calls_.size(),
                                    server_calls_.ActiveWorkSize());
        post.PushAction([this, sid, init = std::move(init),
                         handler = std::move(pair.handler), eos]() mutable {
          SpawnServerOutbound(sid, std::move(init), std::move(handler), nullptr,
                              eos);
        });
      }
      return;
    }
    case H2RUST_EVENT_RECV_HEADERS: {
      const bool eos = (ev.flags & H2RUST_HDR_FLAG_EOS) != 0;
      const bool is_trailers = (ev.flags & H2RUST_HDR_FLAG_IS_TRAILERS) != 0;
      const bool is_trailers_only =
          (ev.flags & H2RUST_HDR_FLAG_TRAILERS_ONLY) != 0;
      const bool discard = (ev.flags & H2RUST_HDR_FLAG_DISCARD_ONLY) != 0;
      if (discard) {
        absl::Status st = DecodeHeadersLocked(0, ev.data_ptr, ev.data_len, eos,
                                              is_trailers, nullptr);
        if (!st.ok() && !IsHpackStreamError(st)) {
          RequestDisconnectLocked(
              H2ErrCode(http2::Http2ErrorCode::kCompressionError), in_rust_cb);
        }
        return;
      }
      if (is_client_) {
        ClientCallState* cs = FindClientByCallId(ev.id);
        if (GPR_LIKELY(cs != nullptr && on_read_loop && !cs->uses_fc_party)) {
          const FastServerMd fast =
              TryMatchFastServerMdLocked(ev.data_ptr, ev.data_len, is_trailers);
          if (!is_trailers && !eos &&
              fast.kind == FastServerMd::Kind::kInitOk) {
            if (GPR_UNLIKELY(cs->has_call_tracer && cs->handler.has_value())) {
              RecordCallIncomingBytes(cs->handler->arena(), 9, 0, ev.data_len);
            }
            auto& pd = GetOrCreatePendingClientDeliveryLocked(*cs);
            pd.fast_init_md = fast;
            pd.init_md.reset();
            return;
          }
          if (is_trailers && !is_trailers_only &&
              fast.kind == FastServerMd::Kind::kTrailOk) {
            if (GPR_UNLIKELY(cs->has_call_tracer && cs->handler.has_value())) {
              RecordCallIncomingBytes(cs->handler->arena(), 9, 0, ev.data_len);
            }
            if (GPR_UNLIKELY(channelz_socket_ro_ != nullptr)) {
              channelz_socket_ro_->RecordStreamSucceeded();
            }
            cs->trail_md_pushed = true;
            cs->closed = true;
            const bool ever_spawned = cs->ever_spawned_recv;
            const int32_t idx = cs->PendingDeliveryIdx();
            std::optional<CallHandler> handler = std::move(cs->handler);
            auto drop_cold = std::move(cs->cold);
            ReleaseCallRecvBytesLocked(drop_cold);
            EraseClientByCallId(ev.id);
            if (GPR_UNLIKELY(drop_cold != nullptr &&
                             drop_cold->pump_active != 0)) {
              drop_cold->pump_active = 0;
              Waker w = drop_cold->PushTrailers(/*fast_ok=*/true,
                                                ServerMetadataHandle());
              SchedulePumpWakeLocked(std::move(w), on_read_loop, post,
                                     drop_cold->party_hint);
              post.PushAction(
                  [c = std::move(drop_cold), h = std::move(handler)]() mutable {
                    if (c->gate != nullptr) c->gate->NotifyClosed();
                    c.reset();
                    h.reset();
                  });
              return;
            }
            if (GPR_UNLIKELY(drop_cold != nullptr)) {
              post.PushAction([c = std::move(drop_cold)]() mutable {
                if (c->gate != nullptr) c->gate->NotifyClosed();
                c.reset();
              });
            }
            if (!handler.has_value()) return;
            if (idx >= 0) {
              auto& pd = pending_client_deliveries_[idx];
              pd.handler = std::move(handler);
              pd.ever_spawned_recv = ever_spawned;
              pd.fast_trail_ok = true;
              pd.trailing_md.reset();
            } else {
              pending_client_deliveries_.emplace_back(
                  ev.id, std::move(handler), ever_spawned,
                  ServerMetadataHandle(), FastServerMd{},
                  ServerMetadataHandle(), true);
            }
            return;
          }
        }
        ServerMetadataHandle md;
        grpc_metadata_batch* target = nullptr;
        Arena* call_arena = nullptr;
        if (cs != nullptr) {
          call_arena = cs->handler.has_value() ? cs->handler->arena() : nullptr;
          md = MakeArenaMetadata<ServerMetadata>(call_arena);
          target = md.get();
        }
        CallTracer* const call_tracer =
            call_arena != nullptr ? call_arena->GetContext<CallTracer>()
                                  : nullptr;
        absl::Status st =
            DecodeHeadersLocked(ev.id, ev.data_ptr, ev.data_len, eos,
                                is_trailers, target, call_tracer);
        if (!st.ok()) {
          if (IsHpackStreamError(st)) {
            FailClientStreamOnHpackErrorLocked(ev.id, st, in_rust_cb, post);
          } else {
            RequestDisconnectLocked(
                H2ErrCode(http2::Http2ErrorCode::kCompressionError),
                in_rust_cb);
          }
          return;
        }
        if (GPR_UNLIKELY(call_tracer != nullptr)) {
          call_tracer->RecordIncomingBytes({9, 0, ev.data_len});
        }
        if (cs != nullptr) {
          if (is_trailers || eos) {
            if (!is_trailers || is_trailers_only) {
              md->Set(PeerString(), peer_string_.Ref());
            }
            if (is_trailers_only) {
              md->Set(GrpcTrailersOnly(), true);
            }
            if (GPR_UNLIKELY(channelz_socket_ro_ != nullptr)) {
              const auto grpc_st = md->get(GrpcStatusMetadata());
              const bool status_ok =
                  grpc_st.has_value()
                      ? (*grpc_st == GRPC_STATUS_OK)
                      : (md->get(HttpStatusMetadata()).value_or(200) == 200);
              if (status_ok) {
                channelz_socket_ro_->RecordStreamSucceeded();
              } else {
                channelz_socket_ro_->RecordStreamFailed();
              }
            }
            cs->trail_md_pushed = true;
            cs->closed = true;
            const bool ever_spawned = cs->ever_spawned_recv;
            const bool uses_fc = cs->uses_fc_party;
            const int32_t idx = cs->PendingDeliveryIdx();
            std::optional<CallHandler> handler = std::move(cs->handler);
            auto drop_cold = std::move(cs->cold);
            ReleaseCallRecvBytesLocked(drop_cold);
            EraseClientByCallId(ev.id);
            if (GPR_UNLIKELY(drop_cold != nullptr &&
                             drop_cold->pump_active != 0)) {
              drop_cold->pump_active = 0;
              Waker w =
                  drop_cold->PushTrailers(/*fast_ok=*/false, std::move(md));
              SchedulePumpWakeLocked(std::move(w), on_read_loop, post,
                                     drop_cold->party_hint);
              post.PushAction(
                  [c = std::move(drop_cold), h = std::move(handler)]() mutable {
                    if (c->gate != nullptr) c->gate->NotifyClosed();
                    c.reset();
                    h.reset();
                  });
              return;
            }
            if (GPR_UNLIKELY(drop_cold != nullptr)) {
              post.PushAction([c = std::move(drop_cold)]() mutable {
                if (c->gate != nullptr) c->gate->NotifyClosed();
                c.reset();
              });
            }
            if (!handler.has_value()) return;
            if (uses_fc) {
              FcOp op;
              op.kind = FcOp::Kind::kClientTrailingMd;
              op.id = ev.id;
              op.client_handler = std::move(handler);
              op.md = std::move(md);
              EnqueueFcOpLocked(std::move(op), post);
            } else if (on_read_loop && idx >= 0) {
              auto& pd = pending_client_deliveries_[idx];
              pd.handler = std::move(handler);
              pd.ever_spawned_recv = ever_spawned;
              pd.fast_trail_ok = false;
              pd.trailing_md = std::move(md);
            } else if (on_read_loop) {
              pending_client_deliveries_.emplace_back(
                  ev.id, std::move(handler), ever_spawned,
                  ServerMetadataHandle(), FastServerMd{}, std::move(md), false);
            } else {
              post.PushAction(
                  [h = std::move(*handler), md = std::move(md)]() mutable {
                    h.SpawnPushServerTrailingMetadata(std::move(md));
                  });
            }
          } else {
            md->Set(PeerString(), peer_string_.Ref());
            if (cs->uses_fc_party && cs->handler.has_value()) {
              FcOp op;
              op.kind = FcOp::Kind::kClientInitMd;
              op.id = ev.id;
              op.client_handler = *cs->handler;
              op.md = std::move(md);
              EnqueueFcOpLocked(std::move(op), post);
            } else if (on_read_loop) {
              auto& pd = GetOrCreatePendingClientDeliveryLocked(*cs);
              pd.fast_init_md = FastServerMd{};
              pd.init_md = std::move(md);
            } else if (cs->handler.has_value()) {
              cs->ever_spawned_recv = true;
              post.PushAction([h = *cs->handler, md = std::move(md)]() mutable {
                h.SpawnPushServerInitialMetadata(std::move(md));
              });
            }
          }
        }
      } else {
        absl::Status st = DecodeHeadersLocked(ev.id, ev.data_ptr, ev.data_len,
                                              eos, true, nullptr);
        if (!st.ok()) {
          RequestDisconnectLocked(
              H2ErrCode(http2::Http2ErrorCode::kCompressionError), in_rust_cb);
          return;
        }
        ServerCallState* ss = server_calls_.Find(ev.id);
        if (ss != nullptr && eos && !ss->finish_sends_called) {
          ss->finish_sends_called = true;
          if (ss->cold != nullptr) {
            ReleaseCallRecvBytesLocked(ss->cold);
            ss->cold->uncredited_recv_bytes = 0;
            ss->cold->uncredited_msg_bytes = 0;
          }
          if (ss->cold != nullptr && ss->cold->pump_active != 0) {
            Waker w = ss->cold->PushFinish();
            SchedulePumpWakeLocked(std::move(w), on_read_loop, post,
                                   ss->cold->party_hint);
          } else if (ss->uses_fc_party) {
            FcOp op;
            op.kind = FcOp::Kind::kServerFinish;
            op.id = ev.id;
            op.server_init = ss->initiator;
            EnqueueFcOpLocked(std::move(op), post);
          } else if (ss->PendingStartIdx() >= 0) {
            pending_server_starts_[ss->cold->pending_queue_idx].eos = true;
            ss->cold->pending_queue_idx = -1;
          } else {
            post.PushAction(
                [init = ss->initiator]() mutable { init.SpawnFinishSends(); });
          }
        }
      }
      return;
    }
    case H2RUST_EVENT_RECV_DATA: {
      const bool eos = (ev.flags != 0);
      const uint32_t data_len = static_cast<uint32_t>(ev.data_len);
      auto sum_msg_bytes = [&](const InlineRawMsgVec& msgs, size_t start_idx) {
        uint64_t msg_bytes = 0;
        for (size_t i = start_idx; i < msgs.size(); ++i) {
          msg_bytes += kGrpcLpmHeaderSize + msgs[i].payload_len;
        }
        return msg_bytes;
      };
      if (is_client_) {
        ClientCallState* cs = FindClientByCallId(ev.id);
        if (cs == nullptr || !cs->handler.has_value()) return;
        const uint32_t max_len =
            ClientMaxRecvMsgLen(cs->has_custom_max_recv, cs->handler);
        auto& cold = cs->EnsureCold();
        if (!eos) {
          cold.recv_bytes += data_len;
          conn_recv_bytes_ += data_len;
        }
        const uint32_t stream_init_win =
            local_init_stream_window_.load(std::memory_order_relaxed);
        uint32_t stream_rem_win = 0;
        uint32_t conn_rem_win = 0;
        if (!eos) {
          ResolveEventRecvWindowsLocked(ev, cold.recv_bytes, stream_init_win,
                                        in_rust_cb, stream_rem_win,
                                        conn_rem_win);
        }
        const uint32_t eff_rem_win = std::min(stream_rem_win, conn_rem_win);
        if (cold.pump_active != 0) {
          InlineRawMsgVec msgs;
          const LpmStatus lpm_st = cold.lpm.PushInto(
              current_read_slice_, ev.data_ptr, ev.data_len, msgs, max_len);
          if (GPR_UNLIKELY(lpm_st != LpmStatus::kOk ||
                           (eos && !cold.lpm.empty()))) {
            HandleLpmErrorLocked(
                ev.id,
                lpm_st != LpmStatus::kOk ? lpm_st : LpmStatus::kBadFraming,
                in_rust_cb, post, max_len);
            return;
          }
          cold.lpm_nonempty = !cold.lpm.empty() ? 1 : 0;
          client_calls_.SetFastPumpReady(*cs, cold.lpm_nonempty == 0);
          const uint32_t min_progress = cold.lpm.MinProgressSize();
          if (GPR_UNLIKELY(!eos && stream_init_win == 0)) {
            SetStreamMinProgressLocked(ev.id, min_progress, in_rust_cb);
          }
          uint32_t defer_bytes = 0;
          uint32_t imm_bytes = 0;
          bool blocked_partial = false;
          if (eos) {
            if (cold.uncredited_recv_bytes > 0) {
              DebitRecvBytesLocked(cold.recv_bytes, cold.uncredited_recv_bytes);
              cold.uncredited_recv_bytes = 0;
              cold.uncredited_msg_bytes = 0;
            }
          } else if (on_read_loop && UseFastRecvFc(cold.recv_bytes, false) &&
                     (!msgs.empty() || eff_rem_win >= min_progress)) {
            cold.uncredited_recv_bytes += data_len;
            if (!msgs.empty()) {
              cold.uncredited_msg_bytes =
                  static_cast<uint32_t>(std::min<uint64_t>(
                      cold.uncredited_recv_bytes,
                      cold.uncredited_msg_bytes + sum_msg_bytes(msgs, 0)));
            }
          } else {
            const uint64_t completed_bytes =
                msgs.empty() ? 0 : sum_msg_bytes(msgs, 0);
            const SlowRecvFcDecision dec = ComputeSlowRecvFcDecision(
                on_read_loop, data_len, completed_bytes,
                cold.uncredited_recv_bytes, cold.uncredited_msg_bytes,
                cold.recv_bytes, stream_rem_win, conn_rem_win, stream_init_win,
                /*has_queued_completed=*/completed_bytes == 0 &&
                    cold.HasQueuedMessages(),
                min_progress);
            defer_bytes = dec.defer_bytes;
            imm_bytes = dec.imm_bytes;
            blocked_partial = dec.blocked_partial_on_queued;
            cold.uncredited_recv_bytes = dec.next_uncredited_recv;
            cold.uncredited_msg_bytes = dec.next_uncredited_msg;
          }
          if (GPR_UNLIKELY(blocked_partial)) {
            if (cold.ArmFcWakeupOnDrainAndCheckEmpty()) {
              OnStreamMailboxDrainedLocked(ev.id, in_rust_cb,
                                           /*has_exact_wins=*/true,
                                           stream_rem_win, conn_rem_win, post);
            }
          }
          if (imm_bytes > 0) {
            DebitRecvBytesLocked(cold.recv_bytes, imm_bytes);
            CreditImmConsumedLocked(ev.id, imm_bytes, in_rust_cb);
          }
          if (!msgs.empty()) {
            if (GPR_UNLIKELY(cs->has_call_tracer)) {
              const size_t lpm_hdrs = msgs.size() * kGrpcLpmHeaderSize;
              const size_t mbytes = static_cast<size_t>(sum_msg_bytes(msgs, 0));
              RecordCallIncomingBytes(
                  cs->handler->arena(), size_t{9} + lpm_hdrs,
                  mbytes >= lpm_hdrs ? mbytes - lpm_hdrs : 0, 0);
            }
            if (GPR_UNLIKELY(channelz_socket_ro_ != nullptr)) {
              for (size_t i = 0; i < msgs.size(); ++i) {
                channelz_socket_ro_->RecordMessageReceived();
              }
            }
            client_calls_.OnStreamMsgRecvd(*cs,
                                           static_cast<uint32_t>(msgs.size()));
            Waker w = cold.PushMany(msgs, defer_bytes);
            SchedulePumpWakeLocked(std::move(w), on_read_loop, post,
                                   cold.party_hint);
          }
          return;
        }
        if (!cs->uses_fc_party && on_read_loop &&
            UseFastRecvFc(cold.recv_bytes, eos) &&
            (eos || eff_rem_win >= cold.lpm.MinProgressSize())) {
          if (!eos) {
            cold.uncredited_recv_bytes += data_len;
          } else if (cold.uncredited_recv_bytes > 0) {
            DebitRecvBytesLocked(cold.recv_bytes, cold.uncredited_recv_bytes);
            cold.uncredited_recv_bytes = 0;
            cold.uncredited_msg_bytes = 0;
          }
          if (cold.pending_queue_idx >= 0) {
            auto& pd_msgs =
                pending_client_deliveries_[cold.pending_queue_idx].msgs;
            const size_t before = pd_msgs.size();
            const LpmStatus lpm_st =
                cold.lpm.PushInto(current_read_slice_, ev.data_ptr, ev.data_len,
                                  pd_msgs, max_len);
            if (GPR_UNLIKELY(lpm_st != LpmStatus::kOk ||
                             (eos && !cold.lpm.empty()))) {
              HandleLpmErrorLocked(
                  ev.id,
                  lpm_st != LpmStatus::kOk ? lpm_st : LpmStatus::kBadFraming,
                  in_rust_cb, post, max_len);
              return;
            }
            if (pd_msgs.size() > before) {
              client_calls_.OnStreamMsgRecvd(
                  *cs, static_cast<uint32_t>(pd_msgs.size() - before));
            }
            if (!eos && pd_msgs.size() > before) {
              cold.uncredited_msg_bytes = static_cast<uint32_t>(
                  std::min<uint64_t>(cold.uncredited_recv_bytes,
                                     cold.uncredited_msg_bytes +
                                         sum_msg_bytes(pd_msgs, before)));
            }
          } else {
            InlineRawMsgVec msgs;
            const LpmStatus lpm_st = cold.lpm.PushInto(
                current_read_slice_, ev.data_ptr, ev.data_len, msgs, max_len);
            if (GPR_UNLIKELY(lpm_st != LpmStatus::kOk ||
                             (eos && !cold.lpm.empty()))) {
              HandleLpmErrorLocked(
                  ev.id,
                  lpm_st != LpmStatus::kOk ? lpm_st : LpmStatus::kBadFraming,
                  in_rust_cb, post, max_len);
              return;
            }
            if (!msgs.empty()) {
              client_calls_.OnStreamMsgRecvd(
                  *cs, static_cast<uint32_t>(msgs.size()));
              if (!eos) {
                cold.uncredited_msg_bytes =
                    static_cast<uint32_t>(std::min<uint64_t>(
                        cold.uncredited_recv_bytes,
                        cold.uncredited_msg_bytes + sum_msg_bytes(msgs, 0)));
              }
              if (GPR_LIKELY(cs->ever_spawned_recv && !eos)) {
                pending_client_stream_msgs_.emplace_back(ev.id, *cs->handler,
                                                         std::move(msgs));
              } else {
                GetOrCreatePendingClientDeliveryLocked(*cs).msgs.append_from(
                    msgs);
              }
            }
          }
          if (!eos && eff_rem_win < cold.lpm.MinProgressSize()) {
            OnStreamMailboxDrainedLocked(ev.id, in_rust_cb,
                                         /*has_exact_wins=*/true,
                                         stream_rem_win, conn_rem_win, post);
          }
          return;
        }
        // Slow path (>1 MiB streaming or off-read-loop): route through lazy
        // fc_party_ in strict FIFO order.
        InlineRawMsgVec msgs;
        const LpmStatus lpm_st = cold.lpm.PushInto(
            current_read_slice_, ev.data_ptr, ev.data_len, msgs, max_len);
        if (GPR_UNLIKELY(lpm_st != LpmStatus::kOk ||
                         (eos && !cold.lpm.empty()))) {
          HandleLpmErrorLocked(
              ev.id, lpm_st != LpmStatus::kOk ? lpm_st : LpmStatus::kBadFraming,
              in_rust_cb, post, max_len);
          return;
        }
        const uint32_t min_progress = cold.lpm.MinProgressSize();
        if (GPR_UNLIKELY(!eos && stream_init_win == 0)) {
          SetStreamMinProgressLocked(ev.id, min_progress, in_rust_cb);
        }
        uint32_t defer_bytes = 0;
        uint32_t imm_bytes = 0;
        bool blocked_partial = false;
        if (!eos) {
          const uint64_t completed_bytes =
              msgs.empty() ? 0 : sum_msg_bytes(msgs, 0);
          const bool has_queued = ClientHasNonPumpQueuedLocked(ev.id, cold);
          const SlowRecvFcDecision dec = ComputeSlowRecvFcDecision(
              on_read_loop, data_len, completed_bytes,
              cold.uncredited_recv_bytes, cold.uncredited_msg_bytes,
              cold.recv_bytes, stream_rem_win, conn_rem_win, stream_init_win,
              has_queued, min_progress);
          defer_bytes = dec.defer_bytes;
          imm_bytes = dec.imm_bytes;
          blocked_partial = dec.blocked_partial_on_queued;
          cold.uncredited_recv_bytes = dec.next_uncredited_recv;
          cold.uncredited_msg_bytes = dec.next_uncredited_msg;
        } else if (cold.uncredited_recv_bytes > 0) {
          DebitRecvBytesLocked(cold.recv_bytes, cold.uncredited_recv_bytes);
          cold.uncredited_recv_bytes = 0;
          cold.uncredited_msg_bytes = 0;
        }
        if (GPR_UNLIKELY(blocked_partial)) {
          cold.fc_wakeup_on_drain.store(1, std::memory_order_seq_cst);
          if (!cs->uses_fc_party) {
            cs->uses_fc_party = true;
            MigrateClientPendingToFcLocked(*cs, post);
          }
        }
        if (imm_bytes > 0) {
          DebitRecvBytesLocked(cold.recv_bytes, imm_bytes);
          CreditImmConsumedLocked(ev.id, imm_bytes, in_rust_cb);
        }
        if (!msgs.empty()) {
          client_calls_.OnStreamMsgRecvd(*cs,
                                         static_cast<uint32_t>(msgs.size()));
          cs->ever_spawned_recv = true;
          if (defer_bytes > 0 || cs->uses_fc_party) {
            cs->uses_fc_party = true;
            MigrateClientPendingToFcLocked(*cs, post);
            FcOp op;
            op.kind = FcOp::Kind::kClientMsgs;
            op.id = ev.id;
            op.defer_bytes = defer_bytes;
            op.client_handler = *cs->handler;
            op.msgs = std::move(msgs);
            EnqueueFcOpLocked(std::move(op), post);
          } else {
            post.PushAction(
                [h = *cs->handler, msgs = std::move(msgs)]() mutable {
                  Party::WakeupHold hold(h.party());
                  for (size_t i = 0; i < msgs.size(); ++i) {
                    h.SpawnPushMessage(msgs[i].Materialize());
                  }
                });
          }
        }
      } else {
        ServerCallState* ss = server_calls_.Find(ev.id);
        if (ss == nullptr) return;
        const uint32_t max_len = max_recv_msg_len_;
        auto& cold = ss->EnsureCold();
        if (!eos) {
          cold.recv_bytes += data_len;
          conn_recv_bytes_ += data_len;
        }
        const uint32_t stream_init_win =
            local_init_stream_window_.load(std::memory_order_relaxed);
        uint32_t stream_rem_win = 0;
        uint32_t conn_rem_win = 0;
        if (!eos) {
          ResolveEventRecvWindowsLocked(ev, cold.recv_bytes, stream_init_win,
                                        in_rust_cb, stream_rem_win,
                                        conn_rem_win);
        }
        const uint32_t eff_rem_win = std::min(stream_rem_win, conn_rem_win);
        const bool fast_fc = UseFastRecvFc(cold.recv_bytes, eos);
        if (cold.pump_active != 0) {
          InlineRawMsgVec msgs;
          const LpmStatus lpm_st = cold.lpm.PushInto(
              current_read_slice_, ev.data_ptr, ev.data_len, msgs, max_len);
          if (GPR_UNLIKELY(lpm_st != LpmStatus::kOk ||
                           (eos && !cold.lpm.empty()))) {
            HandleLpmErrorLocked(
                ev.id,
                lpm_st != LpmStatus::kOk ? lpm_st : LpmStatus::kBadFraming,
                in_rust_cb, post, max_len);
            return;
          }
          cold.lpm_nonempty = !cold.lpm.empty() ? 1 : 0;
          server_calls_.SetFastPumpReady(*ss, cold.lpm_nonempty == 0);
          const uint32_t min_progress = cold.lpm.MinProgressSize();
          if (GPR_UNLIKELY(!eos && stream_init_win == 0)) {
            SetStreamMinProgressLocked(ev.id, min_progress, in_rust_cb);
          }
          uint32_t defer_bytes = 0;
          uint32_t imm_bytes = 0;
          bool blocked_partial = false;
          if (eos) {
            if (cold.uncredited_recv_bytes > 0) {
              DebitRecvBytesLocked(cold.recv_bytes, cold.uncredited_recv_bytes);
              cold.uncredited_recv_bytes = 0;
              cold.uncredited_msg_bytes = 0;
            }
          } else if (on_read_loop && fast_fc &&
                     (!msgs.empty() || eff_rem_win >= min_progress)) {
            cold.uncredited_recv_bytes += data_len;
            if (!msgs.empty()) {
              cold.uncredited_msg_bytes =
                  static_cast<uint32_t>(std::min<uint64_t>(
                      cold.uncredited_recv_bytes,
                      cold.uncredited_msg_bytes + sum_msg_bytes(msgs, 0)));
            }
          } else {
            const uint64_t completed_bytes =
                msgs.empty() ? 0 : sum_msg_bytes(msgs, 0);
            const SlowRecvFcDecision dec = ComputeSlowRecvFcDecision(
                on_read_loop, data_len, completed_bytes,
                cold.uncredited_recv_bytes, cold.uncredited_msg_bytes,
                cold.recv_bytes, stream_rem_win, conn_rem_win, stream_init_win,
                /*has_queued_completed=*/completed_bytes == 0 &&
                    cold.HasQueuedMessages(),
                min_progress);
            defer_bytes = dec.defer_bytes;
            imm_bytes = dec.imm_bytes;
            blocked_partial = dec.blocked_partial_on_queued;
            cold.uncredited_recv_bytes = dec.next_uncredited_recv;
            cold.uncredited_msg_bytes = dec.next_uncredited_msg;
          }
          if (GPR_UNLIKELY(blocked_partial)) {
            if (cold.ArmFcWakeupOnDrainAndCheckEmpty()) {
              OnStreamMailboxDrainedLocked(ev.id, in_rust_cb,
                                           /*has_exact_wins=*/true,
                                           stream_rem_win, conn_rem_win, post);
            }
          }
          if (imm_bytes > 0) {
            DebitRecvBytesLocked(cold.recv_bytes, imm_bytes);
            CreditImmConsumedLocked(ev.id, imm_bytes, in_rust_cb);
          }
          const bool do_fin = eos && !ss->finish_sends_called;
          if (do_fin) ss->finish_sends_called = true;
          if (!msgs.empty() || do_fin) {
            if (!msgs.empty()) {
              if (GPR_UNLIKELY(ss->has_call_tracer)) {
                const size_t lpm_hdrs = msgs.size() * kGrpcLpmHeaderSize;
                const size_t mbytes =
                    static_cast<size_t>(sum_msg_bytes(msgs, 0));
                RecordCallIncomingBytes(
                    ss->initiator.arena(), size_t{9} + lpm_hdrs,
                    mbytes >= lpm_hdrs ? mbytes - lpm_hdrs : 0, 0);
              }
              if (GPR_UNLIKELY(channelz_socket_ro_ != nullptr)) {
                for (size_t i = 0; i < msgs.size(); ++i) {
                  channelz_socket_ro_->RecordMessageReceived();
                }
              }
              server_calls_.OnStreamMsgRecvd(
                  *ss, static_cast<uint32_t>(msgs.size()));
              RecordCallConcurrencyLocked(server_calls_.size(),
                                          server_calls_.ActiveWorkSize());
            }
            Waker w = cold.PushMany(msgs, defer_bytes, do_fin);
            SchedulePumpWakeLocked(std::move(w), on_read_loop, post,
                                   cold.party_hint);
          }
          return;
        }
        if (!ss->uses_fc_party && on_read_loop && fast_fc &&
            (eos || eff_rem_win >= cold.lpm.MinProgressSize())) {
          if (!eos) {
            cold.uncredited_recv_bytes += data_len;
          } else if (cold.uncredited_recv_bytes > 0) {
            DebitRecvBytesLocked(cold.recv_bytes, cold.uncredited_recv_bytes);
            cold.uncredited_recv_bytes = 0;
            cold.uncredited_msg_bytes = 0;
          }
          if (cold.pending_queue_idx >= 0) {
            const int32_t idx = cold.pending_queue_idx;
            auto& ps = pending_server_starts_[idx];
            const size_t before = ps.msgs.size();
            const LpmStatus lpm_st =
                cold.lpm.PushInto(current_read_slice_, ev.data_ptr, ev.data_len,
                                  ps.msgs, max_len);
            if (GPR_UNLIKELY(lpm_st != LpmStatus::kOk ||
                             (eos && !cold.lpm.empty()))) {
              ps.flushed = true;
              cold.pending_queue_idx = -1;
              HandleLpmErrorLocked(
                  ev.id,
                  lpm_st != LpmStatus::kOk ? lpm_st : LpmStatus::kBadFraming,
                  in_rust_cb, post, max_len);
              return;
            }
            if (ps.msgs.size() > before) {
              server_calls_.OnStreamMsgRecvd(
                  *ss, static_cast<uint32_t>(ps.msgs.size() - before));
              RecordCallConcurrencyLocked(server_calls_.size(),
                                          server_calls_.ActiveWorkSize());
            }
            if (eos) {
              if (!ss->finish_sends_called) {
                ss->finish_sends_called = true;
                ps.eos = true;
              }
              cold.pending_queue_idx = -1;
            } else if (ps.msgs.size() > before) {
              cold.uncredited_msg_bytes = static_cast<uint32_t>(
                  std::min<uint64_t>(cold.uncredited_recv_bytes,
                                     cold.uncredited_msg_bytes +
                                         sum_msg_bytes(ps.msgs, before)));
            }
            if (!eos && eff_rem_win < cold.lpm.MinProgressSize()) {
              OnStreamMailboxDrainedLocked(ev.id, in_rust_cb,
                                           /*has_exact_wins=*/true,
                                           stream_rem_win, conn_rem_win, post);
            }
            return;
          }
          InlineRawMsgVec msgs;
          const LpmStatus lpm_st = cold.lpm.PushInto(
              current_read_slice_, ev.data_ptr, ev.data_len, msgs, max_len);
          if (GPR_UNLIKELY(lpm_st != LpmStatus::kOk ||
                           (eos && !cold.lpm.empty()))) {
            HandleLpmErrorLocked(
                ev.id,
                lpm_st != LpmStatus::kOk ? lpm_st : LpmStatus::kBadFraming,
                in_rust_cb, post, max_len);
            return;
          }
          if (!msgs.empty()) {
            server_calls_.OnStreamMsgRecvd(*ss,
                                           static_cast<uint32_t>(msgs.size()));
            RecordCallConcurrencyLocked(server_calls_.size(),
                                        server_calls_.ActiveWorkSize());
          }
          if (!eos && !msgs.empty()) {
            cold.uncredited_msg_bytes =
                static_cast<uint32_t>(std::min<uint64_t>(
                    cold.uncredited_recv_bytes,
                    cold.uncredited_msg_bytes + sum_msg_bytes(msgs, 0)));
          }
          const bool do_fin = eos && !ss->finish_sends_called;
          if (do_fin) ss->finish_sends_called = true;
          if (!msgs.empty() || do_fin) {
            pending_server_stream_msgs_.emplace_back(ev.id, ss->initiator,
                                                     std::move(msgs), do_fin);
          }
          if (!eos && eff_rem_win < cold.lpm.MinProgressSize()) {
            OnStreamMailboxDrainedLocked(ev.id, in_rust_cb,
                                         /*has_exact_wins=*/true,
                                         stream_rem_win, conn_rem_win, post);
          }
          return;
        }
        InlineRawMsgVec msgs;
        const LpmStatus lpm_st = cold.lpm.PushInto(
            current_read_slice_, ev.data_ptr, ev.data_len, msgs, max_len);
        if (GPR_UNLIKELY(lpm_st != LpmStatus::kOk ||
                         (eos && !cold.lpm.empty()))) {
          HandleLpmErrorLocked(
              ev.id, lpm_st != LpmStatus::kOk ? lpm_st : LpmStatus::kBadFraming,
              in_rust_cb, post, max_len);
          return;
        }
        const uint32_t min_progress = cold.lpm.MinProgressSize();
        if (GPR_UNLIKELY(!eos && stream_init_win == 0)) {
          SetStreamMinProgressLocked(ev.id, min_progress, in_rust_cb);
        }
        uint32_t defer_bytes = 0;
        uint32_t imm_bytes = 0;
        bool blocked_partial = false;
        if (!eos) {
          const uint64_t completed_bytes =
              msgs.empty() ? 0 : sum_msg_bytes(msgs, 0);
          const bool has_queued = ServerHasNonPumpQueuedLocked(ev.id, cold);
          const SlowRecvFcDecision dec = ComputeSlowRecvFcDecision(
              on_read_loop, data_len, completed_bytes,
              cold.uncredited_recv_bytes, cold.uncredited_msg_bytes,
              cold.recv_bytes, stream_rem_win, conn_rem_win, stream_init_win,
              has_queued, min_progress);
          defer_bytes = dec.defer_bytes;
          imm_bytes = dec.imm_bytes;
          blocked_partial = dec.blocked_partial_on_queued;
          cold.uncredited_recv_bytes = dec.next_uncredited_recv;
          cold.uncredited_msg_bytes = dec.next_uncredited_msg;
        } else if (cold.uncredited_recv_bytes > 0) {
          DebitRecvBytesLocked(cold.recv_bytes, cold.uncredited_recv_bytes);
          cold.uncredited_recv_bytes = 0;
          cold.uncredited_msg_bytes = 0;
        }
        if (GPR_UNLIKELY(blocked_partial)) {
          cold.fc_wakeup_on_drain.store(1, std::memory_order_seq_cst);
          if (!ss->uses_fc_party) {
            ss->uses_fc_party = true;
            MigrateServerPendingToFcLocked(*ss, post);
          }
        }
        if (imm_bytes > 0) {
          DebitRecvBytesLocked(cold.recv_bytes, imm_bytes);
          CreditImmConsumedLocked(ev.id, imm_bytes, in_rust_cb);
        }
        const bool do_fin = eos && !ss->finish_sends_called;
        if (do_fin) ss->finish_sends_called = true;
        if (!msgs.empty()) {
          server_calls_.OnStreamMsgRecvd(*ss,
                                         static_cast<uint32_t>(msgs.size()));
          RecordCallConcurrencyLocked(server_calls_.size(),
                                      server_calls_.ActiveWorkSize());
        }
        if (defer_bytes > 0 || ss->uses_fc_party) {
          ss->uses_fc_party = true;
          MigrateServerPendingToFcLocked(*ss, post);
          if (!msgs.empty() || do_fin) {
            FcOp op;
            op.kind = FcOp::Kind::kServerMsgs;
            op.id = ev.id;
            op.defer_bytes = defer_bytes;
            op.eos = do_fin;
            op.server_init = ss->initiator;
            op.msgs = std::move(msgs);
            EnqueueFcOpLocked(std::move(op), post);
          }
        } else if (!msgs.empty() || do_fin) {
          post.PushAction(
              [init = ss->initiator, msgs = std::move(msgs), do_fin]() mutable {
                Party::WakeupHold hold(init.party());
                for (size_t i = 0; i < msgs.size(); ++i) {
                  init.SpawnPushMessage(msgs[i].Materialize());
                }
                if (do_fin) {
                  init.SpawnFinishSends();
                }
              });
        }
      }
      return;
    }
    default:
      return;
  }
}

H2RUST_NOINLINE void H2RustCore::DrainEventsLocked(PostLockWork& post)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  H2RustEvent ev{};
  while (h2rust_poll_event(handle_, &ev) != 0) {
    switch (ev.kind) {
      case H2RUST_EVENT_UNARY_REQUEST:
      case H2RUST_EVENT_UNARY_RESPONSE:
      case H2RUST_EVENT_INCOMING_STREAM:
      case H2RUST_EVENT_RECV_HEADERS:
      case H2RUST_EVENT_RECV_DATA:
        HandleDataOrHeaderEventLocked(ev, /*on_read_loop=*/false,
                                      /*in_rust_cb=*/false, post);
        break;
      case H2RUST_EVENT_PEER_SETTINGS: {
        peer_max_concurrent_streams_ = ev.u32_a;
        hpack_encoder_.SetMaxTableSize(ev.u32_b);
        InvalidateEncodeCacheLocked();
        peer_allow_true_binary_ = (ev.flags & 1u) != 0;
        peer_allow_security_frame_ = (ev.flags & 2u) != 0;
        peer_preferred_crypto_frame_size_.store(static_cast<uint32_t>(ev.u64_a),
                                                std::memory_order_relaxed);
        peer_settings_received_ = true;
        if (on_receive_settings_ != nullptr) {
          auto cb = std::move(on_receive_settings_);
          on_receive_settings_ = nullptr;
          uint32_t mc = ev.u32_a;
          post.PushAction([this, cb = std::move(cb), mc]() mutable {
            event_engine_->Run([cb = std::move(cb), mc]() mutable {
              ExecCtx exec_ctx;
              cb(mc);
            });
          });
        }
        if (is_client_ && watcher_ != nullptr) {
          MaybeNotifyStateWatcherOfPeerMaxConcurrentStreamsLocked(post);
        }
        break;
      }
      case H2RUST_EVENT_ACKED_HEADER_TABLE_SIZE: {
        if (ev.u32_a != acked_header_table_size_) {
          acked_header_table_size_ = ev.u32_a;
          hpack_parser_.hpack_table()->SetMaxBytes(ev.u32_a);
        }
        ++hpack_decode_epoch_;
        const uint32_t acked_init_win = ev.u32_b;
        const uint32_t prev_acked_init_win = acked_init_stream_window_;
        acked_init_stream_window_ = acked_init_win;
        if (GPR_UNLIKELY(acked_init_win == 0)) {
          FlushUncreditedRecvBytesForZeroWindowLocked(/*in_rust_cb=*/false);
        } else if (GPR_UNLIKELY(acked_init_win < prev_acked_init_win)) {
          RecheckUncreditedStreamsAfterWindowShrinkLocked(post);
        }
        break;
      }
      case H2RUST_EVENT_NEED_CLIENT_INIT_HEADERS: {
        ClientCallState* cs = FindClientByCallId(ev.id);
        if (cs != nullptr && cs->cold != nullptr &&
            cs->cold->init_md.has_value()) {
          auto drop_imd = std::move(cs->cold->init_md);
          cs->cold->init_md.reset();
          if (!closed_ && !cs->closed &&
              H2RustClientCanProvideInitNow(handle_, ev.id)) {
            SliceVec sv;
            const bool all_idx = EncodeRawHeadersLocked(**drop_imd, sv);
            const bool sent_ok = H2RustClientProvideInitHeaders(
                handle_, ev.id, sv.data(), sv.size());
            encode_buf_.Clear();
            if (GPR_UNLIKELY(!sent_ok && !all_idx)) {
              H2RustDisconnect(
                  handle_, H2ErrCode(http2::Http2ErrorCode::kCompressionError));
            }
          }
          post.PushAction(
              [imd = std::move(drop_imd)]() mutable { imd.reset(); });
        }
        break;
      }
      case H2RUST_EVENT_NEED_SERVER_TRAILERS: {
        ServerCallState* ss = server_calls_.Find(ev.id);
        if (ss != nullptr && ss->cold != nullptr &&
            ss->cold->pending_trailers.has_value()) {
          bool ok = ss->cold->pending_trailers_ok;
          bool is_to = ss->cold->pending_trailers_only;
          auto drop_trailers = std::move(ss->cold->pending_trailers);
          ss->cold->pending_trailers.reset();
          if (!closed_ && !ss->closed &&
              H2RustServerCanSendTrailersNow(handle_, ev.id)) {
            SliceVec sv;
            const bool all_idx = EncodeRawHeadersLocked(**drop_trailers, sv);
            if (!is_to && all_idx && IsSimpleServerTrailOk(**drop_trailers)) {
              CopyEncodeBufTo(server_trail_ok_cache_,
                              &server_trail_ok_cache_len_);
            }
            ss->closed = true;
            auto drop_init = std::move(ss->initiator);
            auto drop_cold = std::move(ss->cold);
            ReleaseCallRecvBytesLocked(drop_cold);
            const bool sent_ok = H2RustServerSendTrailers(
                handle_, ev.id, sv.data(), sv.size(), ok, is_to,
                /*flush=*/true);
            encode_buf_.Clear();
            if (GPR_UNLIKELY(!sent_ok && !all_idx)) {
              H2RustDisconnect(
                  handle_, H2ErrCode(http2::Http2ErrorCode::kCompressionError));
            }
            server_calls_.Erase(ev.id);
            post.PushAction([c = std::move(drop_cold),
                             init = std::move(drop_init),
                             tr = std::move(drop_trailers)]() mutable {
              if (c != nullptr && c->gate != nullptr) c->gate->NotifyClosed();
              tr.reset();
              c.reset();
            });
          } else {
            post.PushAction(
                [tr = std::move(drop_trailers)]() mutable { tr.reset(); });
          }
        }
        break;
      }
      case H2RUST_EVENT_STREAM_WRITABLE: {
        const size_t conn_buf =
            h2rust_output_len(handle_) +
            (has_pending_write_buf_ ? pending_write_buf_len_ : 0);
        if (GPR_UNLIKELY(conn_buf >= kConnWriteHighWaterBytes)) {
          conn_write_backpressured_ = true;
          break;
        }
        if (is_client_) {
          ClientCallState* cs = FindClientByCallId(ev.id);
          if (cs != nullptr && cs->cold != nullptr &&
              cs->cold->gate != nullptr) {
            const size_t buf = h2rust_stream_send_buffered(handle_, ev.id);
            post.PushAction(
                [g = cs->cold->gate, buf]() { g->NotifyWritable(buf); });
          }
        } else {
          ServerCallState* ss = server_calls_.Find(ev.id);
          if (ss != nullptr && ss->cold != nullptr &&
              ss->cold->gate != nullptr) {
            const size_t buf = h2rust_stream_send_buffered(handle_, ev.id);
            post.PushAction(
                [g = ss->cold->gate, buf]() { g->NotifyWritable(buf); });
          }
        }
        break;
      }
      case H2RUST_EVENT_STREAM_CLOSED: {
        const bool is_err = (ev.flags & H2RUST_CLOSED_FLAG_IS_ERROR) != 0;
        const bool unseen = (ev.flags & H2RUST_CLOSED_FLAG_UNSEEN) != 0;
        const bool not_sent_on_wire =
            (ev.flags & H2RUST_CLOSED_FLAG_NOT_SENT_ON_WIRE) != 0;
        if (is_client_) {
          ClientCallState* cs = FindClientByCallId(ev.id);
          if (cs != nullptr) {
            const bool push = !cs->trail_md_pushed;
            if (push && !cs->closed && (is_err || unseen) &&
                GPR_UNLIKELY(channelz_socket_ro_ != nullptr)) {
              channelz_socket_ro_->RecordStreamFailed();
            }
            const bool uses_fc = cs->uses_fc_party;
            std::optional<CallHandler> handler = std::move(cs->handler);
            auto drop_cold = std::move(cs->cold);
            ReleaseCallRecvBytesLocked(drop_cold);
            PumpRefPtr<ClientCallCold> pump;
            if (drop_cold != nullptr && drop_cold->pump_active != 0) {
              drop_cold->pump_active = 0;
              pump = drop_cold->RefPump();
            }
            EraseClientByCallId(ev.id);
            if (drop_cold != nullptr) {
              post.PushAction([c = std::move(drop_cold)]() mutable {
                if (c->gate != nullptr) c->gate->NotifyClosed();
                c.reset();
              });
            }
            if (push && handler.has_value()) {
              absl::Status st;
              if (unseen) {
                st = absl::UnavailableError(stream_ids_exhausted_
                                                ? "Stream IDs exhausted"
                                                : "stream rejected by GOAWAY");
              } else if (is_err && !transport_close_status_.ok()) {
                st = transport_close_status_;
              } else if (is_err && ev.u32_a == 0 && !last_goaway_status_.ok()) {
                st = last_goaway_status_;
              } else {
                st = StatusFromHttp2Error(ev.u32_a,
                                          is_err ? "stream closed" : "ok");
              }
              auto md = MakeErrorTrailers(std::move(st), is_err);
              if (not_sent_on_wire) {
                md->Set(GrpcStreamNetworkState(),
                        GrpcStreamNetworkState::kNotSentOnWire);
              } else if (unseen) {
                md->Set(GrpcStreamNetworkState(),
                        GrpcStreamNetworkState::kNotSeenByServer);
              }
              if (pump != nullptr) {
                if (is_err) {
                  Waker w = pump->Abandon();
                  post.PushAction([w = std::move(w), h = std::move(*handler),
                                   md = std::move(md)]() mutable {
                    w.Wakeup();
                    h.SpawnPushServerTrailingMetadata(std::move(md));
                  });
                } else {
                  Waker w =
                      pump->PushTrailers(/*fast_ok=*/false, std::move(md));
                  post.PushAction(
                      [w = std::move(w), h = std::move(handler)]() mutable {
                        w.Wakeup();
                        h.reset();
                      });
                }
              } else if (uses_fc) {
                FcOp op;
                op.kind = FcOp::Kind::kClientTrailingMd;
                op.id = ev.id;
                op.client_handler = std::move(handler);
                op.md = std::move(md);
                EnqueueFcOpLocked(std::move(op), post);
              } else {
                post.PushAction(
                    [h = std::move(*handler), md = std::move(md)]() mutable {
                      h.SpawnPushServerTrailingMetadata(std::move(md));
                    });
              }
            } else {
              Waker w = pump != nullptr ? pump->Abandon() : Waker();
              if (!w.is_unwakeable() || handler.has_value()) {
                post.PushAction(
                    [w = std::move(w), h = std::move(handler)]() mutable {
                      w.Wakeup();
                      h.reset();
                    });
              }
            }
          }
        } else {
          ServerCallState* ss = server_calls_.Find(ev.id);
          if (ss != nullptr) {
            if (!ss->closed && is_err &&
                GPR_UNLIKELY(channelz_socket_ro_ != nullptr)) {
              channelz_socket_ro_->RecordStreamFailed();
            }
            auto init = std::move(ss->initiator);
            auto drop_cold = std::move(ss->cold);
            ReleaseCallRecvBytesLocked(drop_cold);
            server_calls_.Erase(ev.id);
            post.PushAction(
                [c = std::move(drop_cold), init = std::move(init)]() mutable {
                  if (c != nullptr && c->gate != nullptr)
                    c->gate->NotifyClosed();
                  c.reset();
                  init.SpawnCancel();
                });
          }
        }
        break;
      }
      case H2RUST_EVENT_GOAWAY_RECEIVED: {
        const absl::string_view debug =
            (ev.data_ptr != nullptr && ev.data_len > 0)
                ? absl::string_view(reinterpret_cast<const char*>(ev.data_ptr),
                                    ev.data_len)
                : absl::string_view();
        absl::Status st =
            !debug.empty()
                ? (ev.u32_b == 0 ? absl::UnavailableError(debug)
                                 : StatusFromHttp2Error(ev.u32_b, debug))
                : StatusFromHttp2Error(ev.u32_b, "GOAWAY received");
        if (st.ok()) st = absl::UnavailableError("GOAWAY received");
        if (!debug.empty() && last_goaway_status_.ok()) {
          last_goaway_status_ = st;
        }
        if (is_client_ && ev.u32_b == 0) {
          peer_goaway_graceful_ = true;
        }
        if (GPR_UNLIKELY(ztrace_collector_.IsActive())) {
          ztrace_collector_.Append(
              H2GoAwayTrace<true>{ev.u32_a, ev.u32_b, std::string(debug)});
        }
        GRPC_TRACE_LOG(http, INFO)
            << "H2RustCore[" << this
            << "] GOAWAY received last_sid=" << ev.u32_a << " code=" << ev.u32_b
            << " debug=" << debug;
        state_tracker_.SetState(GRPC_CHANNEL_TRANSIENT_FAILURE, st, "goaway");
        if (watcher_ != nullptr) {
          auto w = std::move(watcher_);
          watcher_.reset();
          Transport::StateWatcher::DisconnectInfo info;
          info.reason = Transport::StateWatcher::kGoaway;
          info.http2_error_code = static_cast<http2::Http2ErrorCode>(ev.u32_b);
          if (is_client_ && ev.u32_b == 0xb && debug == "too_many_pings") {
            if (keepalive_time_ != Duration::Infinity()) {
              keepalive_time_ =
                  keepalive_time_ * KEEPALIVE_TIME_BACKOFF_MULTIPLIER;
            }
            info.keepalive_time = keepalive_time_;
          }
          post.PushAction([this, w = std::move(w), st, info]() mutable {
            event_engine_->Run([w = std::move(w), st, info]() {
              ExecCtx exec_ctx;
              w->OnDisconnect(st, info);
            });
          });
        }
        break;
      }
      case H2RUST_EVENT_PING_ACK: {
        if (GPR_UNLIKELY(ztrace_collector_.IsActive())) {
          ztrace_collector_.Append(H2PingTrace<true>{true, ev.u64_a});
        }
        GRPC_TRACE_LOG(http2_ping, INFO)
            << "H2RustCore[" << this << "] RecvPingAck opaque=" << ev.u64_a;
        if (inflight_pings_ > 0) --inflight_pings_;
        if (inflight_pings_ == 0) {
          CancelPingTimeoutTimerLocked();
        }
        if (keepalive_state_ == KeepaliveState::kPinging) {
          CancelKeepaliveWatchdogTimerLocked();
          keepalive_state_ = KeepaliveState::kWaiting;
          keepalive_read_seen_ = false;
          ArmKeepaliveTimerLocked(keepalive_time_);
        }
        if (GPR_UNLIKELY(bdp_ping_in_flight_ && ev.u64_a == bdp_ping_opaque_)) {
          bdp_ping_in_flight_ = false;
          bdp_ping_opaque_ = 0;
          if (bdp_ping_needs_start_) {
            bdp_ping_needs_start_ = false;
            if (bdp_estimator_.has_value()) {
              bdp_estimator_->StartPing();
            }
          }
          OnBdpPingCompleteLocked(post);
        }
        auto it = ping_waiters_.find(ev.u64_a);
        if (it != ping_waiters_.end()) {
          auto cbs = std::move(it->second);
          ping_waiters_.erase(it);
          post.PushAction([cbs = std::move(cbs)]() {
            for (grpc_closure* c : cbs) {
              ExecCtx::Run(DEBUG_LOCATION, c, absl::OkStatus());
            }
          });
        }
        if (ping_requested_) {
          MaybeInitiatePingLocked(post);
        }
        break;
      }
      case H2RUST_EVENT_PING_RECEIVED: {
        if (GPR_UNLIKELY(ztrace_collector_.IsActive())) {
          ztrace_collector_.Append(H2PingTrace<true>{false, ev.u64_a});
        }
        if (!is_client_ && !closed_) {
          const bool transport_idle =
              server_calls_.empty() && !keepalive_permit_without_calls_;
          ping_state_dirty_ = true;
          if (ping_abuse_policy_.ReceivedOnePing(transport_idle)) {
            if (transport_close_status_.ok()) {
              transport_close_status_ =
                  absl::ResourceExhaustedError("too_many_pings");
            }
            force_flush_write_ = true;
            write_fast_coalesce_ok_ = false;
            constexpr absl::string_view kTooMany = "too_many_pings";
            H2RustDisconnect(handle_, 0xb,
                             reinterpret_cast<const uint8_t*>(kTooMany.data()),
                             kTooMany.size());
          }
        }
        break;
      }
      case H2RUST_EVENT_REQUEST_PING: {
        if (!closed_) {
          ping_requested_ = true;
          MaybeInitiatePingLocked(post);
        }
        break;
      }
      case H2RUST_EVENT_SECURITY_FRAME: {
        if (GPR_UNLIKELY(ztrace_collector_.IsActive())) {
          ztrace_collector_.Append(
              H2SecurityTrace<true>{static_cast<uint32_t>(ev.data_len)});
        }
        if (!closed_ && transport_framing_ext_ != nullptr &&
            ev.data_ptr != nullptr && ev.data_len > 0) {
          SliceBuffer sb;
          sb.Append(Slice::FromCopiedBuffer(ev.data_ptr, ev.data_len));
          auto* ext = transport_framing_ext_;
          auto ep_keep = ee_endpoint_;
          post.PushAction([ext, ep_keep = std::move(ep_keep),
                           sb = std::move(sb)]() mutable {
            ext->ReceiveFrame(std::move(sb));
          });
        }
        break;
      }
      case H2RUST_EVENT_STREAM_IDS_EXHAUSTED: {
        stream_ids_exhausted_ = true;
        peer_goaway_graceful_ = true;
        const absl::Status st =
            absl::UnavailableError("Transport Stream IDs exhausted");
        GRPC_TRACE_LOG(http, INFO)
            << "H2RustCore[" << this << "] stream IDs exhausted";
        state_tracker_.SetState(GRPC_CHANNEL_TRANSIENT_FAILURE, st,
                                "no_more_stream_ids");
        if (watcher_ != nullptr) {
          auto w = std::move(watcher_);
          watcher_.reset();
          Transport::StateWatcher::DisconnectInfo info;
          post.PushAction([this, w = std::move(w), st, info]() mutable {
            event_engine_->Run([w = std::move(w), st, info]() {
              ExecCtx exec_ctx;
              w->OnDisconnect(st, info);
            });
          });
        }
        break;
      }
      case H2RUST_EVENT_SET_TIMER: {
        const uint32_t tid = ev.u32_a;
        const size_t slot = TimerSlot(tid);
        if (timers_[slot] != EventEngine::TaskHandle::kInvalid) {
          event_engine_->Cancel(timers_[slot]);
          timers_[slot] = EventEngine::TaskHandle::kInvalid;
        }
        const uint64_t gen = ++timer_gen_[slot];
        timers_[slot] = event_engine_->RunAfter(
            Duration::Milliseconds(ev.u64_a), [self = Ref(), tid, slot, gen]() {
              ExecCtx exec_ctx;
              self->OnProtocolTimer(tid, slot, gen);
            });
        break;
      }
      case H2RUST_EVENT_CANCEL_TIMER: {
        const size_t slot = TimerSlot(ev.u32_a);
        ++timer_gen_[slot];
        if (timers_[slot] != EventEngine::TaskHandle::kInvalid) {
          event_engine_->Cancel(timers_[slot]);
          timers_[slot] = EventEngine::TaskHandle::kInvalid;
        }
        break;
      }
      case H2RUST_EVENT_TRANSPORT_CLOSED: {
        closed_ = true;
        write_fast_coalesce_ok_ = false;
        if (GPR_UNLIKELY(has_pending_write_buf_ &&
                         (!loops_spawned_ || ee_endpoint_ == nullptr))) {
          ClearPendingZcFramesLocked();
        }
        keepalive_state_ = KeepaliveState::kDying;
        keepalive_need_read_mark_ = false;
        CancelKeepaliveTimerLocked();
        CancelKeepaliveWatchdogTimerLocked();
        CancelPingTimeoutTimerLocked();
        CancelDelayedPingTimerLocked();
        CancelBdpTimerLocked();
        conn_recv_bytes_ = 0;
        bdp_ping_pending_ = false;
        bdp_ping_in_flight_ = false;
        bdp_ping_needs_start_ = false;
        if (GPR_UNLIKELY(reading_paused_on_induced_frames_)) {
          reading_paused_on_induced_frames_ = false;
          paused_read_has_buffered_ = false;
          read_done_ = true;
          post.PushAction([drop_read = std::move(read_loop_self_)]() mutable {
            drop_read.reset();
          });
        }
        absl::Status st =
            !transport_close_status_.ok()
                ? transport_close_status_
                : (!last_goaway_status_.ok() && ev.u32_a == 0
                       ? last_goaway_status_
                       : StatusFromHttp2Error(ev.u32_a,
                                              ev.flags ? "transport error"
                                                       : "transport closed"));
        if (st.ok()) st = absl::UnavailableError("transport closed");
        GRPC_TRACE_LOG(http, INFO)
            << "H2RustCore[" << this << "] transport closed: " << st;
        state_tracker_.SetState(GRPC_CHANNEL_SHUTDOWN, st, "close");
        std::vector<std::shared_ptr<SendGate>> gates;
        std::vector<Waker> pump_wakers;
        client_calls_.ForEach([&](ClientCallState& cs) {
          if (cs.cold != nullptr) {
            if (cs.cold->gate != nullptr) gates.push_back(cs.cold->gate);
            if (cs.cold->pump_active != 0) {
              cs.cold->pump_active = 0;
              cs.fast_pump_ready = false;
              Waker w = cs.cold->Abandon();
              if (!w.is_unwakeable()) pump_wakers.push_back(std::move(w));
            }
          }
        });
        client_calls_.ClearFastPumpReadyCount();
        server_calls_.ForEach([&](ServerCallState& ss) {
          if (ss.cold != nullptr) {
            if (ss.cold->gate != nullptr) gates.push_back(ss.cold->gate);
            if (ss.cold->pump_active != 0) {
              ss.cold->pump_active = 0;
              ss.fast_pump_ready = false;
              Waker w = ss.cold->Abandon();
              if (!w.is_unwakeable()) pump_wakers.push_back(std::move(w));
            }
          }
        });
        server_calls_.ClearFastPumpReadyCount();
        if (!pending_pump_wakers_.empty()) {
          for (auto& pw : pending_pump_wakers_) {
            if (!pw.waker.is_unwakeable()) {
              pump_wakers.push_back(std::move(pw.waker));
            }
          }
          pending_pump_wakers_.clear();
        }
        if (!gates.empty() || !pump_wakers.empty()) {
          post.PushAction([gates = std::move(gates),
                           wakers = std::move(pump_wakers)]() mutable {
            for (const auto& g : gates) g->NotifyClosed();
            for (auto& w : wakers) w.Wakeup();
          });
        }
        if (on_receive_settings_ != nullptr) {
          auto cb = std::move(on_receive_settings_);
          on_receive_settings_ = nullptr;
          post.PushAction([this, cb = std::move(cb), st]() mutable {
            event_engine_->Run([cb = std::move(cb), st]() mutable {
              ExecCtx exec_ctx;
              cb(st);
            });
          });
        }
        if (watcher_ != nullptr) {
          auto w = std::move(watcher_);
          watcher_.reset();
          post.PushAction([this, w = std::move(w), st]() mutable {
            event_engine_->Run([w = std::move(w), st]() {
              ExecCtx exec_ctx;
              w->OnDisconnect(st, {});
            });
          });
        }
        if (!ping_waiters_.empty() || !pending_ping_init_.empty() ||
            !pending_ping_ack_.empty()) {
          auto waiters = std::move(ping_waiters_);
          ping_waiters_.clear();
          auto p_init = std::move(pending_ping_init_);
          pending_ping_init_.clear();
          auto p_ack = std::move(pending_ping_ack_);
          pending_ping_ack_.clear();
          post.PushAction([waiters = std::move(waiters),
                           p_init = std::move(p_init), p_ack = std::move(p_ack),
                           st]() {
            for (const auto& [_, cbs] : waiters) {
              for (grpc_closure* c : cbs) {
                ExecCtx::Run(DEBUG_LOCATION, c, st);
              }
            }
            for (grpc_closure* c : p_init) {
              ExecCtx::Run(DEBUG_LOCATION, c, st);
            }
            for (grpc_closure* c : p_ack) {
              ExecCtx::Run(DEBUG_LOCATION, c, st);
            }
          });
        }
        for (size_t slot = 0; slot < timers_.size(); ++slot) {
          ++timer_gen_[slot];
          if (timers_[slot] != EventEngine::TaskHandle::kInvalid) {
            event_engine_->Cancel(timers_[slot]);
            timers_[slot] = EventEngine::TaskHandle::kInvalid;
          }
        }
        CancelWriteCoalesceTimerLocked();
        if (GPR_UNLIKELY(transport_framing_ext_ != nullptr)) {
          auto* ext = transport_framing_ext_;
          auto ep_keep = ee_endpoint_;
          transport_framing_ext_ = nullptr;
          post.PushAction([self = Ref(), ext, ep_keep = std::move(ep_keep)]() {
            MutexLock fl(self->framing_ext_mu_);
            ext->SetSendFrameCallback(nullptr);
          });
        }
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
        if (!fc_waker_.is_unwakeable()) {
          post.EnsureSlow().fc_waker = std::move(fc_waker_);
        }
        if (on_close_callback_ != nullptr) {
          auto cb = std::move(on_close_callback_);
          on_close_callback_ = nullptr;
          post.PushAction([this, cb = std::move(cb)]() mutable {
            event_engine_->Run([cb = std::move(cb)]() mutable {
              ExecCtx exec_ctx;
              cb();
            });
          });
        }
        break;
      }
      default:
        break;
    }
  }
}

}  // namespace h2rust
}  // namespace grpc_core
