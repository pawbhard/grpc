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
#include "src/core/lib/promise/map.h"

namespace grpc_core {
namespace h2rust {

void H2RustCore::StartClientCall(CallHandler call_handler) {
  using PullInitProm =
      decltype(std::declval<CallHandler&>().PullClientInitialMetadata());
  using PullProm = decltype(std::declval<CallHandler&>().PullMessage());
  static_assert(alignof(grpc_metadata_batch) >= 4);
  static_assert(alignof(Message) >= 4);
  struct alignas(64) ClientStreamCold {
    // Cache line 0 (<= 64 B): steady-state streaming PullProm ONLY.
    // Cold metadata/fallback fields sit at offset >= 64 and are never
    // touched during steady-state streaming send polls.
    union PullSlot {
      PullSlot() {}
      ~PullSlot() {}
      PullProm pull;
    } pull_slot;

    alignas(64) std::optional<PullInitProm> pull_init;
    ClientMetadataHandle init_md;
    MessageHandle pending_msg;
    uint32_t call_id = 0;
    std::shared_ptr<SendGate> gate;
    std::vector<MessageHandle> extra_msgs;
    size_t total_sent_bytes = 0;
    uint8_t coalesce_yields = 0;
    bool got_init = false;
    bool sent_start = false;
  };
  static_assert(alignof(ClientStreamCold) >= 4);
  static_assert(sizeof(ClientStreamCold::PullSlot) <= 64,
                "ClientStreamCold PullProm must fit in a single cache line");

  // 32-byte continuation promise (56 B ParticipantImpl -> 64 B single-CL
  // glibc malloc chunk, down from 152 B / 160 B in 9a63da7c):
  // PullClientInitialMetadata() runs inline on the stack inside
  // StartClientCall when Activity::current() == party, removing PullInitProm,
  // got_init, and PromUnion from the unary hot path while keeping init_md and
  // pending_msg bit-tagged in 2 pointers with zero destructor bloat.
  // When IsCold() is true, `msg_tagged` is unused for Message* and packs
  // `(uint64_t{call_id} << 2) | (has_pull ? 2 : 0) | (steady_fast ? 1 : 0)`.
  struct ClientUnaryContinuation {
    enum : uintptr_t {
      kColdSteadyBit = uintptr_t{1},
      kColdHasPullBit = uintptr_t{2},
    };

    RefCountedPtr<H2RustCore> self;
    CallHandler handler;
    // bit 1 == 1 => ClientStreamCold*, bit 1 == 0 => grpc_metadata_batch*
    // with bit 0 = PooledDeleter::has_freelist().
    uintptr_t init_or_cold = 0;
    // When !IsCold(): Message* with bit 0 = PooledDeleter::has_freelist().
    // When IsCold(): (call_id << 2) | kColdHasPullBit | kColdSteadyBit.
    uintptr_t msg_tagged = 0;

    GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION static uintptr_t PackInitMd(
        ClientMetadataHandle&& h) {
      const bool del = h.get_deleter().has_freelist();
      grpc_metadata_batch* p = h.release();
      if (GPR_UNLIKELY(p == nullptr)) return 0;
      return reinterpret_cast<uintptr_t>(p) |
             (del ? uintptr_t{1} : uintptr_t{0});
    }

    GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION static uintptr_t PackMsg(
        MessageHandle&& h) {
      const bool del = h.get_deleter().has_freelist();
      Message* p = h.release();
      if (GPR_UNLIKELY(p == nullptr)) return 0;
      return reinterpret_cast<uintptr_t>(p) |
             (del ? uintptr_t{1} : uintptr_t{0});
    }

    GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION static uintptr_t PackCold(
        ClientStreamCold* c) {
      return reinterpret_cast<uintptr_t>(c) | uintptr_t{2};
    }

    GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION static ClientMetadataHandle
    UnpackInitMd(uintptr_t& slot) {
      return UnpackInitMdTag(std::exchange(slot, 0));
    }

    GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION static MessageHandle UnpackMsg(
        uintptr_t& slot) {
      return UnpackMsgTag(std::exchange(slot, 0));
    }

    bool IsCold() const { return (init_or_cold & uintptr_t{2}) != 0; }

    ClientStreamCold* ColdPtr() const {
      return reinterpret_cast<ClientStreamCold*>(init_or_cold & ~uintptr_t{3});
    }

    ClientUnaryContinuation(RefCountedPtr<H2RustCore> s, CallHandler h,
                            uintptr_t ioc, uintptr_t mt = 0) noexcept
        : self(std::move(s)),
          handler(std::move(h)),
          init_or_cold(ioc),
          msg_tagged(mt) {}

    ClientUnaryContinuation(ClientUnaryContinuation&& o) noexcept
        : self(std::move(o.self)),
          handler(std::move(o.handler)),
          init_or_cold(std::exchange(o.init_or_cold, 0)),
          msg_tagged(std::exchange(o.msg_tagged, 0)) {}

    ClientUnaryContinuation(const ClientUnaryContinuation&) = delete;
    ClientUnaryContinuation& operator=(const ClientUnaryContinuation&) = delete;
    ClientUnaryContinuation& operator=(ClientUnaryContinuation&&) = delete;

    static GPR_ATTRIBUTE_NOINLINE void DestroyNonEmpty(uintptr_t ioc,
                                                       uintptr_t mt) {
      if ((ioc & uintptr_t{2}) != 0) {
        auto* c = reinterpret_cast<ClientStreamCold*>(ioc & ~uintptr_t{3});
        if ((mt & kColdHasPullBit) != 0) {
          c->pull_slot.pull.~PullProm();
        }
        delete c;
        return;
      }
      if (ioc != 0) {
        (void)UnpackInitMdTag(ioc);
      }
      if (mt != 0) {
        (void)UnpackMsgTag(mt);
      }
    }

    ~ClientUnaryContinuation() {
      if (GPR_UNLIKELY((init_or_cold | msg_tagged) != 0)) {
        DestroyNonEmpty(init_or_cold, msg_tagged);
      }
    }

    GPR_ATTRIBUTE_NOINLINE bool CheckBackpressure(ClientStreamCold* c) {
      MutexLock lock(c->gate->mu);
      if (!c->gate->closed.load(std::memory_order_acquire) &&
          c->gate->buffered.load(std::memory_order_acquire) >
              kSendHighWaterBytes) {
        c->gate->waker = handler.party()->MakeNonOwningWaker();
        return true;
      }
      return false;
    }

    GPR_ATTRIBUTE_NOINLINE void PushExtraMsg(ClientStreamCold* c,
                                             MessageHandle msg) {
      if (c->total_sent_bytes == 0 && c->pending_msg != nullptr) {
        c->total_sent_bytes =
            kGrpcLpmHeaderSize + c->pending_msg->payload()->Length();
      }
      c->total_sent_bytes += kGrpcLpmHeaderSize + msg->payload()->Length();
      c->extra_msgs.push_back(std::move(msg));
    }

    GPR_ATTRIBUTE_NOINLINE Poll<Empty> HandleZeroMsgFinish() {
      MsgBatch msgs;
      const uint32_t cid = self->SubmitClientStartBatch(
          handler, UnpackInitMd(init_or_cold), msgs, nullptr,
          /*finish=*/true, /*cancel=*/false);
      if (cid != 0) {
        H2RustCore::WatchClientCancelAfterFinish(std::move(self),
                                                 std::move(handler), cid);
      }
      return Empty{};
    }

    GPR_ATTRIBUTE_NOINLINE Poll<Empty> HandleCancelled() {
      (void)UnpackInitMd(init_or_cold);
      (void)UnpackMsg(msg_tagged);
      handler.PushServerTrailingMetadata(
          MakeErrorTrailers(absl::CancelledError(), true));
      return Empty{};
    }

    GPR_ATTRIBUTE_NOINLINE Poll<Empty> HandleSlowPath(ClientStreamCold* c,
                                                      bool sent_start,
                                                      bool finished,
                                                      bool cancelled) {
      // Steady-state streaming fast path: single message on an open stream —
      // bypass MsgBatch, SendGate churn, and SubmitClientSendBatch when the
      // window is open and payload is contiguous.
      if (GPR_LIKELY(sent_start && !finished && !cancelled && c != nullptr &&
                     c->pending_msg != nullptr && c->extra_msgs.empty() &&
                     c->call_id != 0)) {
        if (GPR_LIKELY(
                self->TrySubmitClientStreamMsg(c->call_id, c->pending_msg))) {
          c->pending_msg.reset();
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

      if (!sent_start) {
        if (cancelled) {
          c->init_md.reset();
          handler.PushServerTrailingMetadata(
              MakeErrorTrailers(absl::CancelledError(), true));
          return Empty{};
        }
        std::shared_ptr<SendGate> gate;
        if (!finished) {
          c->sent_start = true;
          if (c->total_sent_bytes == 0 && msgs.first != nullptr) {
            c->total_sent_bytes =
                kGrpcLpmHeaderSize + msgs.first->payload()->Length();
          }
          if (c->total_sent_bytes >= kSendGateAllocThresholdBytes) {
            c->gate = std::make_shared<SendGate>();
            gate = c->gate;
          }
        }
        const uint32_t cid = self->SubmitClientStartBatch(
            handler, std::move(c->init_md), msgs, gate, finished,
            /*cancel=*/false);
        if (cid != 0) {
          if (finished) {
            H2RustCore::WatchClientCancelAfterFinish(std::move(self),
                                                     std::move(handler), cid);
            return Empty{};
          }
          c->call_id = cid;
          if (GPR_UNLIKELY(!handler.OnDone([s = self, cid](bool is_cancelled) {
                if (is_cancelled) s->SubmitClientCancel(cid);
              }))) {
            self->SubmitClientCancel(cid);
          }
        } else if (finished) {
          return Empty{};
        }
      } else if (c->call_id != 0 && (!msgs.empty() || finished || cancelled)) {
        if (c->total_sent_bytes < kSendGateAllocThresholdBytes &&
            msgs.first != nullptr) {
          c->total_sent_bytes +=
              kGrpcLpmHeaderSize + msgs.first->payload()->Length();
        }
        std::shared_ptr<SendGate> gate_to_attach;
        if (!finished && !cancelled && c->gate == nullptr) {
          c->gate = std::make_shared<SendGate>();
          gate_to_attach = c->gate;
        }
        self->SubmitClientSendBatch(c->call_id, msgs, std::move(gate_to_attach),
                                    finished, cancelled);
      }

      if (finished || cancelled) {
        if (cancelled) {
          handler.PushServerTrailingMetadata(
              MakeErrorTrailers(absl::CancelledError(), true));
        } else if (c->call_id != 0) {
          H2RustCore::WatchClientCancelAfterFinish(
              std::move(self), std::move(handler), c->call_id);
        }
        return Empty{};
      }
      if (c->got_init && c->sent_start && c->call_id != 0 &&
          c->gate == nullptr && c->extra_msgs.empty() &&
          c->pending_msg == nullptr && (msg_tagged & kColdHasPullBit) != 0) {
#if UINTPTR_MAX >= UINT64_MAX
        msg_tagged =
            (uintptr_t{c->call_id} << 2) | kColdHasPullBit | kColdSteadyBit;
#else
        msg_tagged = kColdHasPullBit | kColdSteadyBit;
#endif
      } else {
        msg_tagged &= kColdHasPullBit;
      }
      return Pending{};
    }

    GPR_ATTRIBUTE_NOINLINE Poll<Empty> HandlePendingPull(PullProm&& pull) {
      auto* c = new ClientStreamCold();
      c->init_md = UnpackInitMd(init_or_cold);
      c->pending_msg = UnpackMsg(msg_tagged);
      new (&c->pull_slot.pull) PullProm(std::move(pull));
      c->got_init = true;
      c->coalesce_yields = 1;
      init_or_cold = PackCold(c);
      msg_tagged = kColdHasPullBit;
      if (c->pending_msg == nullptr) {
        Party* party = handler.party();
        party->ForceImmediateRepoll(party->CurrentParticipant());
        return Pending{};
      }
      return HandleSlowPath(c, /*sent_start=*/false, /*finished=*/false,
                            /*cancelled=*/false);
    }

    GPR_ATTRIBUTE_NOINLINE Poll<Empty> HandleExtraMsg(MessageHandle extra) {
      auto* c = new ClientStreamCold();
      c->init_md = UnpackInitMd(init_or_cold);
      c->pending_msg = UnpackMsg(msg_tagged);
      c->got_init = true;
      c->coalesce_yields = 1;
      PushExtraMsg(c, std::move(extra));
      init_or_cold = PackCold(c);
      msg_tagged = 0;
      return HandleColdPollSlow(c, /*already_got_msg=*/true);
    }

    GPR_ATTRIBUTE_NOINLINE Poll<Empty> HandleColdPollSlow(
        ClientStreamCold* c, bool already_got_msg) {
      if (!c->got_init) {
        if (!c->pull_init.has_value()) {
          c->pull_init.emplace(handler.PullClientInitialMetadata());
        }
        auto r = (*c->pull_init)();
        if (r.pending()) return Pending{};
        auto res = std::move(r.value());
        c->pull_init.reset();
        if (!res.ok()) {
          handler.PushServerTrailingMetadata(
              MakeErrorTrailers(absl::CancelledError(), true));
          return Empty{};
        }
        c->init_md = std::move(res.value());
        c->got_init = true;
      }

      if (c->gate != nullptr &&
          !c->gate->closed.load(std::memory_order_acquire) &&
          c->gate->buffered.load(std::memory_order_acquire) >
              kSendHighWaterBytes) {
        if (CheckBackpressure(c)) return Pending{};
      }

      bool got_msg = already_got_msg;
      bool finished = false;
      bool cancelled = false;
      while (true) {
        if ((msg_tagged & kColdHasPullBit) == 0) {
          new (&c->pull_slot.pull) PullProm(handler.PullMessage());
          msg_tagged |= kColdHasPullBit;
        }
        auto r = c->pull_slot.pull();
        if (r.pending()) break;
        auto next = std::move(r.value());
        c->pull_slot.pull.~PullProm();
        msg_tagged &= ~kColdHasPullBit;
        if (!next.ok()) {
          cancelled = true;
          break;
        }
        if (!next.has_value()) {
          finished = true;
          break;
        }
        auto msg = next.TakeValue();
        if (c->pending_msg == nullptr && c->extra_msgs.empty()) {
          c->pending_msg = std::move(msg);
        } else {
          PushExtraMsg(c, std::move(msg));
        }
        got_msg = true;
      }

      const bool sent_start = c->sent_start;
      if (!sent_start && !finished && !cancelled &&
          (c->coalesce_yields == 0 || (got_msg && c->coalesce_yields < 2))) {
        ++c->coalesce_yields;
        Party* party = handler.party();
        party->ForceImmediateRepoll(party->CurrentParticipant());
        return Pending{};
      }

      if (!sent_start && finished && !cancelled && c->extra_msgs.empty() &&
          c->pending_msg != nullptr) {
        H2RustCore* core = self.get();
        core->SubmitClientStartUnary(std::move(self), std::move(handler),
                                     PackInitMd(std::move(c->init_md)),
                                     PackMsg(std::move(c->pending_msg)));
        return Empty{};
      }

      return HandleSlowPath(c, sent_start, finished, cancelled);
    }

    GPR_ATTRIBUTE_NOINLINE Poll<Empty> HandleColdPoll() {
      ClientStreamCold* c = ColdPtr();
      if (GPR_LIKELY((msg_tagged & kColdSteadyBit) != 0)) {
        auto r = c->pull_slot.pull();
        if (GPR_UNLIKELY(r.pending())) return Pending{};
#if UINTPTR_MAX >= UINT64_MAX
        const uint32_t call_id = static_cast<uint32_t>(msg_tagged >> 2);
#else
        const uint32_t call_id = c->call_id;
#endif
        c->pull_slot.pull.~PullProm();
        msg_tagged &= ~kColdHasPullBit;
        if (GPR_UNLIKELY(!r.value().ok() || !r.value().has_value())) {
          const bool ok_val = r.value().ok();
          msg_tagged = 0;
          return HandleSlowPath(c, /*sent_start=*/true, /*finished=*/ok_val,
                                /*cancelled=*/!ok_val);
        }
        MessageHandle msg = [&]() {
          auto next = std::move(r.value());
          return next.TakeValue();
        }();  // Destroys `next` -> CallState is kIdle with no armed waker.
        // Hand off steady-state streaming outbound to dedicated 128 B inline
        // ClientStreamOutbound (frees ClientStreamCold immediately).
        if (GPR_LIKELY(self->TrySubmitClientStreamMsg(call_id, msg))) {
          self->SpawnClientStreamOutbound(std::move(handler), call_id);
          return Empty{};
        }
        c->pending_msg = std::move(msg);
        msg_tagged = 0;
        return HandleColdPollSlow(c, /*already_got_msg=*/true);
      }
      return HandleColdPollSlow(c, /*already_got_msg=*/false);
    }

    Poll<Empty> operator()() {
      if (GPR_UNLIKELY(IsCold())) {
        return HandleColdPoll();
      }
      PullProm pull(handler.PullMessage());
      auto r = pull();
      if (GPR_UNLIKELY(r.pending())) {
        return HandlePendingPull(std::move(pull));
      }
      auto next = std::move(r.value());
      if (GPR_UNLIKELY(!next.ok())) {
        return HandleCancelled();
      }
      if (next.has_value()) {
        if (GPR_LIKELY(msg_tagged == 0)) {
          msg_tagged = PackMsg(next.TakeValue());
          // Destroying `next` wakes client_to_server_serializer to run
          // FinishSends() in this Party turn; yield once via direct Party.
          Party* party = handler.party();
          party->ForceImmediateRepoll(party->CurrentParticipant());
          return Pending{};
        }
        return HandleExtraMsg(next.TakeValue());
      }
      if (GPR_LIKELY(msg_tagged != 0)) {
        H2RustCore* core = self.get();
        core->SubmitClientStartUnary(std::move(self), std::move(handler),
                                     std::exchange(init_or_cold, 0),
                                     std::exchange(msg_tagged, 0));
        return Empty{};
      }
      return HandleZeroMsgFinish();
    }

    static GPR_ATTRIBUTE_NOINLINE void HandleInitCancelled(CallHandler h) {
      h.PushServerTrailingMetadata(
          MakeErrorTrailers(absl::CancelledError(), true));
    }
  };
#if UINTPTR_MAX == UINT64_MAX
  static_assert(sizeof(ClientUnaryContinuation) == 32);
#endif

  struct ClientUnaryFactory {
    ClientUnaryContinuation cont;
    ClientUnaryContinuation operator()() { return std::move(cont); }

    static GPR_ATTRIBUTE_NOINLINE void SpawnSlow(RefCountedPtr<H2RustCore> s,
                                                 CallHandler h,
                                                 ClientStreamCold* c) {
      Party* p = h.party();
      p->Spawn("h2rust_c_out",
               ClientUnaryFactory{ClientUnaryContinuation(
                   std::move(s), std::move(h),
                   ClientUnaryContinuation::PackCold(c), 0)},
               [](Empty) {});
    }

    static GPR_ATTRIBUTE_NOINLINE void SpawnPendingInit(
        RefCountedPtr<H2RustCore> s, CallHandler h, PullInitProm&& pull_init) {
      auto* c = new ClientStreamCold();
      c->pull_init.emplace(std::move(pull_init));
      c->got_init = false;
      SpawnSlow(std::move(s), std::move(h), c);
    }

    static GPR_ATTRIBUTE_NOINLINE void SpawnOffParty(
        RefCountedPtr<H2RustCore> s, CallHandler h) {
      auto* c = new ClientStreamCold();
      c->got_init = false;
      SpawnSlow(std::move(s), std::move(h), c);
    }
  };
#if UINTPTR_MAX == UINT64_MAX
  static_assert(sizeof(ClientUnaryFactory) == 32);
#endif

  Party* party = call_handler.party();
  if (GPR_LIKELY(Activity::current() == party)) {
    PullInitProm pull_init(call_handler.PullClientInitialMetadata());
    auto r_init = pull_init();
    if (GPR_LIKELY(r_init.ready())) {
      auto res = std::move(r_init.value());
      if (GPR_UNLIKELY(!res.ok())) {
        ClientUnaryContinuation::HandleInitCancelled(std::move(call_handler));
        return;
      }
      ClientMetadataHandle init_md = std::move(res.value());
      party->Spawn(
          "h2rust_c_out",
          ClientUnaryFactory{ClientUnaryContinuation(
              Ref(), std::move(call_handler),
              ClientUnaryContinuation::PackInitMd(std::move(init_md)))},
          [](Empty) {});
      return;
    }
    ClientUnaryFactory::SpawnPendingInit(Ref(), std::move(call_handler),
                                         std::move(pull_init));
    return;
  }
  ClientUnaryFactory::SpawnOffParty(Ref(), std::move(call_handler));
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::WatchClientCancelAfterFinish(
    RefCountedPtr<H2RustCore> s, CallHandler h, uint32_t cid) {
  Party* p = h.party();
  p->Spawn(
      "h2rust_c_cancel",
      [s = std::move(s), h = std::move(h), cid]() mutable {
        return Map(h.WasCancelled(),
                   [s = std::move(s), cid](bool cancelled) mutable {
                     if (cancelled) s->SubmitClientCancel(cid);
                     return Empty{};
                   });
      },
      [](Empty) {});
}

GPR_ATTRIBUTE_NOINLINE uint32_t H2RustCore::SubmitClientStartUnaryZcRawLocked(
    const uint8_t* hdr_ptr, size_t hdr_len, uint8_t lpm_flags,
    const SliceBuffer& payload, size_t payload_len, size_t& pending_len)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  ZcEmitCtx zctx{this, &payload};
  uint32_t cid = h2rust_client_start_unary_zc(
      handle_, hdr_ptr, hdr_len, lpm_flags, payload_len, &OnZcEmitChunk, &zctx);
  if (cid != 0) {
    pending_len = pending_write_buf_len_;
  }
  return cid;
}

GPR_ATTRIBUTE_NOINLINE uint32_t
H2RustCore::TrySubmitClientStartUnaryZcUncachedLocked(
    CallHandler& handler, ClientMetadataHandle& init_md, uint8_t lpm_flags,
    const SliceBuffer& payload, size_t total_len, bool has_custom_max_recv,
    RefCountedPtr<H2RustCore>& self_ref,
    absl::AnyInvocable<void(bool)>& failed_on_done, PostLockWork& post)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (h2rust_client_can_send_unary_zc(handle_, total_len) == 0) return 0;
  EnsureClientInitDefaults(*init_md);
  SliceVec sv;
  bool hpack_mutated = false;
  const bool all_idx = EncodeRawHeadersLocked(*init_md, sv, &hpack_mutated);
  if (all_idx && IsCacheableClientInit(*init_md)) {
    PopulateClientInitCache(*init_md);
  }
  const size_t hdr_len = encode_buf_.Length();
  uint8_t stack_hdr[512];
  std::vector<uint8_t> heap_hdr;
  const uint8_t* hdr_ptr = nullptr;
  if (encode_buf_.Count() == 1) {
    hdr_ptr = encode_buf_[0].data();
  } else if (hdr_len <= sizeof(stack_hdr)) {
    size_t pos = 0;
    for (size_t i = 0; i < encode_buf_.Count(); ++i) {
      const Slice& s = encode_buf_[i];
      std::memcpy(stack_hdr + pos, s.data(), s.size());
      pos += s.size();
    }
    hdr_ptr = stack_hdr;
  } else {
    heap_hdr.resize(hdr_len);
    size_t pos = 0;
    for (size_t i = 0; i < encode_buf_.Count(); ++i) {
      const Slice& s = encode_buf_[i];
      std::memcpy(heap_hdr.data() + pos, s.data(), s.size());
      pos += s.size();
    }
    hdr_ptr = heap_hdr.data();
  }
  size_t pending_len = 0;
  uint32_t unary_cid = SubmitClientStartUnaryZcRawLocked(
      hdr_ptr, hdr_len, lpm_flags, payload, total_len, pending_len);
  encode_buf_.Clear();
  if (GPR_UNLIKELY(unary_cid == 0)) {
    if (GPR_UNLIKELY(hpack_mutated && !closed_)) {
      H2RustDisconnect(handle_,
                       H2ErrCode(http2::Http2ErrorCode::kCompressionError));
      if (GPR_UNLIKELY(h2rust_flush(handle_) != 0)) {
        DrainEventsLocked(post);
      }
      MaybeStartWriteLocked(post);
      MaybeDropEndpointLocked(post);
    }
    return 0;
  }
  next_expected_call_id_.store(unary_cid + 1, std::memory_order_relaxed);
  const bool has_ct = handler.arena() != nullptr &&
                      handler.arena()->GetContext<CallTracer>() != nullptr;
  RegisterUnaryOnDoneLocked(handler, self_ref, unary_cid, failed_on_done);
  client_calls_.EmplaceUnary(unary_cid, std::move(handler), has_ct,
                             has_custom_max_recv);
  RecordCallConcurrencyLocked(client_calls_.size(),
                              client_calls_.ActiveWorkSize());
  ++unflushed_client_calls_;
  MaybeStartWriteWithLenLocked(post, pending_len);
  return unary_cid;
}

GPR_ATTRIBUTE_NOINLINE uint32_t
H2RustCore::SubmitClientStartUnaryNonContiguousLocked(
    const MessageHandle& msg, const SliceBuffer& payload, size_t& pending_len)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  const size_t total_len = payload.Length();
  if (GPR_UNLIKELY(total_len >= kZeroCopySendThresholdBytes &&
                   total_len <= size_t{UINT32_MAX})) {
    const uint8_t lpm_flags =
        (msg->flags() & GRPC_WRITE_INTERNAL_COMPRESS) != 0 ? 1 : 0;
    uint32_t cid = SubmitClientStartUnaryZcLocked(lpm_flags, payload, total_len,
                                                  pending_len);
    if (cid != 0) return cid;
  }
  uint8_t hdr[5];
  FillLpmHeader(msg, hdr);
  SliceVec data_sv;
  data_sv.Push(hdr, 5);
  data_sv.PushSliceBuffer(payload);
  H2RustSlice init_s{client_init_cache_.bytes, client_init_cache_.len};
  uint32_t cid = H2RustClientStartUnaryCall(handle_, &init_s, 1, data_sv.data(),
                                            data_sv.size());
  pending_len = h2rust_output_len(handle_);
  return cid;
}

GPR_ATTRIBUTE_NOINLINE uint32_t H2RustCore::SubmitClientStartUnarySlowLocked(
    CallHandler handler, ClientMetadataHandle init_md, MessageHandle msg,
    bool has_custom_max_recv, RefCountedPtr<H2RustCore>& self_ref,
    absl::AnyInvocable<void(bool)>& failed_on_done, PostLockWork& post)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  MsgBatch msgs;
  msgs.first = std::move(msg);
  std::shared_ptr<SendGate> no_gate;
  return HandleClientStartSlowLocked(
      std::move(handler), std::move(init_md), msgs, no_gate, /*finish=*/true,
      /*cancel=*/false, has_custom_max_recv, post, &self_ref, &failed_on_done);
}

void H2RustCore::SubmitClientStartUnary(RefCountedPtr<H2RustCore> self_ref,
                                        CallHandler&& handler,
                                        uintptr_t init_tagged,
                                        uintptr_t msg_tagged) {
  ClientMetadataHandle init_md = UnpackInitMdTag(init_tagged);
  MessageHandle msg = UnpackMsgTag(msg_tagged);
  // Start RFO for `mu_` CL before LPM extraction.
  H2RUST_PREFETCH_WRITE(&mu_);
  // Pre-extract unary LPM flags and contiguous payload pointer outside `mu_`.
  const uint8_t lpm_flags =
      (msg->flags() & GRPC_WRITE_INTERNAL_COMPRESS) != 0 ? 1 : 0;
  const SliceBuffer* payload = msg->payload();
  const uint8_t* fast_p_ptr = nullptr;
  size_t fast_p_len = 0;
  const size_t n_slices = payload->Count();
  bool fast_small = (n_slices <= 1);
  if (GPR_LIKELY(n_slices == 1)) {
    const Slice& ps = (*payload)[0];
    fast_p_ptr = ps.data();
    fast_p_len = ps.size();
    if (GPR_UNLIKELY(fast_p_len >= kZeroCopySendThresholdBytes)) {
      if (GPR_UNLIKELY(fast_p_len > size_t{UINT32_MAX})) {
        CrashLpmLengthOverflow(fast_p_len);
      }
      fast_small = false;
    }
  }
  // Pre-mutex lookahead prefetch using the immutable read-only pointer block:
  // hides cross-core client_calls_ slot misses behind MutexLock +
  // MatchesClientInitCache.
  const uint32_t cid_hint =
      next_expected_call_id_.load(std::memory_order_relaxed);
  if (ClientCallState* const cslots =
          client_slots_ro_.load(std::memory_order_acquire);
      GPR_LIKELY(cslots != nullptr)) {
    H2RUST_PREFETCH_WRITE(cslots + (cid_hint & ClientCallTable::kMask));
  }
  Arena* const call_arena = handler.arena();
  CallTracer* const call_tracer =
      call_arena != nullptr ? call_arena->GetContext<CallTracer>() : nullptr;
  const bool has_custom_max_recv =
      call_arena != nullptr && HasCustomMaxRecvMsgLen(call_arena);
  if (GPR_UNLIKELY(call_tracer != nullptr)) {
    MaybeQueueTcpCallTracer(call_arena);
  }
  const size_t msg_bytes = fast_small ? fast_p_len : payload->Length();
  PostLockWork post;
  absl::AnyInvocable<void(bool)> failed_on_done;
  bool rejected_closed = false;
  bool rejected_mcs = false;
  uint32_t registered_cid = 0;
  size_t sent_hdr_bytes = 0;
  {
    MutexLock lock(mu_);
    if (GPR_UNLIKELY(closed_)) {
      rejected_closed = true;
    } else if (GPR_LIKELY(MatchesClientInitCache(*init_md))) {
      uint32_t unary_cid = 0;
      size_t pending_len = 0;
      if (GPR_LIKELY(fast_small)) {
        const uint64_t packed = h2rust_client_start_unary_fast(
            handle_ro_, client_init_cache_.bytes, client_init_cache_.len,
            lpm_flags, fast_p_ptr, fast_p_len);
        unary_cid = static_cast<uint32_t>(packed);
        pending_len = static_cast<size_t>(packed >> 32);
      } else {
        unary_cid = SubmitClientStartUnaryNonContiguousLocked(msg, *payload,
                                                              pending_len);
      }
      if (GPR_LIKELY(unary_cid != 0)) {
        sent_hdr_bytes = client_init_cache_.len;
        next_expected_call_id_.store(unary_cid + 1, std::memory_order_relaxed);
        RegisterUnaryOnDoneLocked(handler, self_ref, unary_cid, failed_on_done);
        client_calls_.EmplaceUnary(unary_cid, std::move(handler),
                                   call_tracer != nullptr, has_custom_max_recv);
        RecordCallConcurrencyLocked(client_calls_.size(),
                                    client_calls_.ActiveWorkSize());
        const uint32_t unflushed = ++unflushed_client_calls_;
        if (GPR_UNLIKELY(!write_fast_coalesce_ok_ ||
                         unflushed >= write_fast_flush_calls_ ||
                         pending_len >= kWriteCoalesceTargetBytes)) {
          MaybeStartWriteWithLenLocked(post, pending_len);
        }
        registered_cid = unary_cid;
      } else if (GPR_UNLIKELY(max_concurrent_streams_reject_on_client_ &&
                              H2RustClientAtMcs(handle_))) {
        rejected_mcs = true;
      } else {
        registered_cid = SubmitClientStartUnarySlowLocked(
            std::move(handler), std::move(init_md), std::move(msg),
            has_custom_max_recv, self_ref, failed_on_done, post);
      }
    } else {
      const size_t total_len = msg_bytes;
      // Skip uncached ZC on the first two calls (`call_id <= 2`) while the
      // HPACK dynamic table and per-thread allocator arenas warm up; all
      // subsequent large unary calls with per-call metadata (e.g.
      // grpc-timeout, authorization) use zero-copy regardless of cache miss.
      if (GPR_UNLIKELY(total_len >= kZeroCopySendThresholdBytes &&
                       total_len <= size_t{UINT32_MAX} &&
                       next_expected_call_id_.load(std::memory_order_relaxed) >
                           2)) {
        registered_cid = TrySubmitClientStartUnaryZcUncachedLocked(
            handler, init_md, lpm_flags, *payload, total_len,
            has_custom_max_recv, self_ref, failed_on_done, post);
      } else if (GPR_LIKELY(fast_small) &&
                 H2RustClientCanSendInitNow(handle_)) {
        // 1-FFI fast path for small unary RPCs with per-call metadata (e.g.
        // grpc-timeout, authorization, trace headers): encode once and invoke
        // `h2rust_client_start_unary_fast` + `EmplaceUnary` instead of 4 FFI
        // calls in `HandleClientStartSlowLocked`.
        EnsureClientInitDefaults(*init_md);
        SliceVec sv;
        bool hpack_mutated = false;
        const bool all_idx =
            EncodeRawHeadersLocked(*init_md, sv, &hpack_mutated);
        if (all_idx && IsCacheableClientInit(*init_md)) {
          PopulateClientInitCache(*init_md);
        }
        if (GPR_LIKELY(encode_buf_.Count() == 1)) {
          const Slice& hs = encode_buf_[0];
          const uint64_t packed =
              h2rust_client_start_unary_fast(handle_ro_, hs.data(), hs.size(),
                                             lpm_flags, fast_p_ptr, fast_p_len);
          const uint32_t unary_cid = static_cast<uint32_t>(packed);
          const size_t pending_len = static_cast<size_t>(packed >> 32);
          if (GPR_LIKELY(unary_cid != 0)) {
            sent_hdr_bytes = hs.size();
            encode_buf_.Clear();
            next_expected_call_id_.store(unary_cid + 1,
                                         std::memory_order_relaxed);
            RegisterUnaryOnDoneLocked(handler, self_ref, unary_cid,
                                      failed_on_done);
            client_calls_.EmplaceUnary(unary_cid, std::move(handler),
                                       call_tracer != nullptr,
                                       has_custom_max_recv);
            RecordCallConcurrencyLocked(client_calls_.size(),
                                        client_calls_.ActiveWorkSize());
            const uint32_t unflushed = ++unflushed_client_calls_;
            if (GPR_UNLIKELY(!write_fast_coalesce_ok_ ||
                             unflushed >= write_fast_flush_calls_ ||
                             pending_len >= kWriteCoalesceTargetBytes)) {
              MaybeStartWriteWithLenLocked(post, pending_len);
            }
            registered_cid = unary_cid;
          } else {
            uint32_t cid = H2RustClientStartWithHeaders(
                handle_, sv.data(), sv.size(), /*flush=*/false);
            sent_hdr_bytes = hs.size();
            encode_buf_.Clear();
            if (cid != 0) {
              next_expected_call_id_.store(cid + 1, std::memory_order_relaxed);
              RegisterUnaryOnDoneLocked(handler, self_ref, cid, failed_on_done);
              client_calls_.Emplace(cid, cid, std::move(handler), std::nullopt,
                                    nullptr, call_tracer != nullptr,
                                    has_custom_max_recv);
              RecordCallConcurrencyLocked(client_calls_.size(),
                                          client_calls_.ActiveWorkSize());
              ++unflushed_client_calls_;
              SendClientMessageSlicesLocked(cid, msg, /*end_stream=*/1,
                                            /*flush=*/0);
              if (GPR_UNLIKELY(h2rust_flush(handle_) != 0)) {
                DrainEventsLocked(post);
              }
              MaybeStartWriteLocked(post);
              MaybeDropEndpointLocked(post);
              registered_cid = cid;
            } else if (GPR_UNLIKELY(hpack_mutated && !closed_)) {
              H2RustDisconnect(
                  handle_, H2ErrCode(http2::Http2ErrorCode::kCompressionError));
              if (GPR_UNLIKELY(h2rust_flush(handle_) != 0)) {
                DrainEventsLocked(post);
              }
              MaybeStartWriteLocked(post);
              MaybeDropEndpointLocked(post);
            }
          }
        } else {
          uint32_t cid = H2RustClientStartWithHeaders(
              handle_, sv.data(), sv.size(), /*flush=*/false);
          sent_hdr_bytes = encode_buf_.Length();
          encode_buf_.Clear();
          if (cid != 0) {
            next_expected_call_id_.store(cid + 1, std::memory_order_relaxed);
            RegisterUnaryOnDoneLocked(handler, self_ref, cid, failed_on_done);
            client_calls_.Emplace(cid, cid, std::move(handler), std::nullopt,
                                  nullptr, call_tracer != nullptr,
                                  has_custom_max_recv);
            RecordCallConcurrencyLocked(client_calls_.size(),
                                        client_calls_.ActiveWorkSize());
            ++unflushed_client_calls_;
            SendClientMessageSlicesLocked(cid, msg, /*end_stream=*/1,
                                          /*flush=*/0);
            if (GPR_UNLIKELY(h2rust_flush(handle_) != 0)) {
              DrainEventsLocked(post);
            }
            MaybeStartWriteLocked(post);
            MaybeDropEndpointLocked(post);
            registered_cid = cid;
          } else if (GPR_UNLIKELY(hpack_mutated && !closed_)) {
            H2RustDisconnect(
                handle_, H2ErrCode(http2::Http2ErrorCode::kCompressionError));
            if (GPR_UNLIKELY(h2rust_flush(handle_) != 0)) {
              DrainEventsLocked(post);
            }
            MaybeStartWriteLocked(post);
            MaybeDropEndpointLocked(post);
          }
        }
      }
      if (registered_cid == 0) {
        if (GPR_UNLIKELY(closed_)) {
          rejected_closed = true;
        } else if (GPR_UNLIKELY(max_concurrent_streams_reject_on_client_ &&
                                H2RustClientAtMcs(handle_))) {
          rejected_mcs = true;
        } else {
          registered_cid = SubmitClientStartUnarySlowLocked(
              std::move(handler), std::move(init_md), std::move(msg),
              has_custom_max_recv, self_ref, failed_on_done, post);
        }
      }
    }
  }
  if (GPR_UNLIKELY(rejected_closed)) {
    ExecutePostLockWork(post);
    RejectClosedUnaryClient(std::move(handler));
    return;
  }
  if (GPR_UNLIKELY(rejected_mcs)) {
    ExecutePostLockWork(post);
    RejectMcsClient(std::move(handler));
    return;
  }
  if (GPR_LIKELY(registered_cid != 0)) {
    if (GPR_UNLIKELY(call_tracer != nullptr)) {
      call_tracer->RecordOutgoingBytes(
          {18 + kGrpcLpmHeaderSize, msg_bytes, sent_hdr_bytes});
    }
    if (channelz_socket_ro_ != nullptr) {
      channelz_socket_ro_->RecordStreamStartedFromLocal();
      channelz_socket_ro_->RecordMessagesSent(1);
    }
    if (GPR_UNLIKELY(failed_on_done != nullptr)) {
      ExecutePostLockWork(post);
      failed_on_done(/*is_cancelled=*/true);
      return;
    }
  }
  ExecutePostLockWork(post);
}

uint32_t H2RustCore::SubmitClientStartBatch(CallHandler handler,
                                            ClientMetadataHandle init_md,
                                            MsgBatch& msgs,
                                            std::shared_ptr<SendGate> gate,
                                            bool finish, bool cancel) {
  // Pre-extract unary LPM flags and contiguous payload pointer outside `mu_`.
  uint8_t lpm_flags = 0;
  const uint8_t* fast_p_ptr = nullptr;
  size_t fast_p_len = 0;
  bool fast_contiguous = false;
  const bool maybe_unary = finish && !cancel && msgs.size() == 1;
  if (GPR_LIKELY(maybe_unary)) {
    lpm_flags =
        (msgs.first->flags() & GRPC_WRITE_INTERNAL_COMPRESS) != 0 ? 1 : 0;
    const SliceBuffer* payload = msgs.first->payload();
    if (GPR_LIKELY(payload->Count() <= 1)) {
      fast_contiguous = true;
      if (payload->Count() == 1) {
        const Slice& ps = (*payload)[0];
        fast_p_ptr = ps.data();
        fast_p_len = ps.size();
        GRPC_CHECK_LE(fast_p_len, size_t{UINT32_MAX});
      }
    }
  }
  Arena* const call_arena = handler.arena();
  const bool has_call_tracer =
      (call_arena != nullptr &&
       call_arena->GetContext<CallTracer>() != nullptr);
  const bool has_custom_max_recv = HasCustomMaxRecvMsgLen(call_arena);
  const size_t batch_msg_count = msgs.size();
  size_t batch_data_bytes = 0;
  if (GPR_UNLIKELY(has_call_tracer)) {
    msgs.ForEach([&](const MessageHandle& m) {
      batch_data_bytes += m->payload()->Length();
    });
  }
  PostLockWork post;
  bool rejected_closed = false;
  bool rejected_mcs = false;
  uint32_t result_call_id = 0;
  size_t sent_hdr_bytes = 0;
  {
    MutexLock lock(mu_);
    if (closed_) {
      rejected_closed = true;
    } else if (maybe_unary && MatchesClientInitCache(*init_md)) {
      // Hide client_calls_ L3 slot miss behind the Rust FFI call.
      client_calls_.PrefetchWrite(
          next_expected_call_id_.load(std::memory_order_relaxed));
      uint32_t unary_cid = 0;
      size_t pending_len = 0;
      if (GPR_LIKELY(fast_contiguous)) {
        if (GPR_UNLIKELY(fast_p_len >= kZeroCopySendThresholdBytes)) {
          unary_cid = SubmitClientStartUnaryZcLocked(
              lpm_flags, *msgs.first->payload(), fast_p_len, pending_len);
        } else {
          const uint64_t packed = h2rust_client_start_unary_fast(
              handle_ro_, client_init_cache_.bytes, client_init_cache_.len,
              lpm_flags, fast_p_ptr, fast_p_len);
          unary_cid = static_cast<uint32_t>(packed);
          pending_len = static_cast<size_t>(packed >> 32);
        }
      } else {
        uint8_t hdr[5];
        FillLpmHeader(msgs.first, hdr);
        SliceVec data_sv;
        data_sv.Push(hdr, 5);
        data_sv.PushSliceBuffer(*msgs.first->payload());
        H2RustSlice init_s{client_init_cache_.bytes, client_init_cache_.len};
        unary_cid = H2RustClientStartUnaryCall(handle_, &init_s, 1,
                                               data_sv.data(), data_sv.size());
        pending_len = h2rust_output_len(handle_);
      }
      if (unary_cid != 0) {
        sent_hdr_bytes = client_init_cache_.len;
        next_expected_call_id_.store(unary_cid + 1, std::memory_order_relaxed);
        client_calls_.Emplace(unary_cid, unary_cid, std::move(handler),
                              std::nullopt, std::move(gate), has_call_tracer,
                              has_custom_max_recv);
        RecordCallConcurrencyLocked(client_calls_.size(),
                                    client_calls_.ActiveWorkSize());
        const uint32_t unflushed = ++unflushed_client_calls_;
        if (GPR_UNLIKELY(!write_fast_coalesce_ok_ ||
                         unflushed >= write_fast_flush_calls_ ||
                         pending_len >= kWriteCoalesceTargetBytes)) {
          MaybeStartWriteWithLenLocked(post, pending_len);
        }
        result_call_id = unary_cid;
      } else if (GPR_UNLIKELY(max_concurrent_streams_reject_on_client_ &&
                              H2RustClientAtMcs(handle_))) {
        rejected_mcs = true;
      } else {
        result_call_id = HandleClientStartSlowLocked(
            std::move(handler), std::move(init_md), msgs, gate, finish, cancel,
            has_custom_max_recv, post);
      }
    } else if (GPR_UNLIKELY(max_concurrent_streams_reject_on_client_ &&
                            H2RustClientAtMcs(handle_))) {
      rejected_mcs = true;
    } else {
      result_call_id = HandleClientStartSlowLocked(
          std::move(handler), std::move(init_md), msgs, gate, finish, cancel,
          has_custom_max_recv, post);
    }
  }
  // `init_md` destroys right here on the calling thread!
  if (rejected_closed) {
    if (gate != nullptr) gate->NotifyClosed();
    handler.PushServerTrailingMetadata(MakeErrorTrailers(
        absl::UnavailableError("h2rust transport closed"), true));
    return 0;
  }
  if (GPR_UNLIKELY(rejected_mcs)) {
    ExecutePostLockWork(post);
    if (gate != nullptr) gate->NotifyClosed();
    RejectMcsClient(std::move(handler));
    return 0;
  }
  if (result_call_id != 0) {
    if (GPR_UNLIKELY(has_call_tracer)) {
      RecordCallOutgoingBytes(call_arena,
                              9 + batch_msg_count * (9 + kGrpcLpmHeaderSize),
                              batch_data_bytes, sent_hdr_bytes);
    }
    if (GPR_UNLIKELY(channelz_socket_ro_ != nullptr)) {
      channelz_socket_ro_->RecordStreamStartedFromLocal();
      if (batch_msg_count > 0) {
        channelz_socket_ro_->RecordMessagesSent(
            static_cast<uint32_t>(batch_msg_count));
      }
    }
  }
  ExecutePostLockWork(post);
  return result_call_id;
}

uint32_t H2RustCore::HandleClientStartSlowLocked(
    CallHandler handler, ClientMetadataHandle init_md, const MsgBatch& msgs,
    std::shared_ptr<SendGate>& gate, bool finish, bool cancel,
    bool has_custom_max_recv, PostLockWork& post,
    RefCountedPtr<H2RustCore>* on_done_self,
    absl::AnyInvocable<void(bool)>* failed_on_done)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  EnsureClientInitDefaults(*init_md);
  uint32_t call_id = 0;
  bool hpack_mutated = false;
  std::optional<ClientMetadataHandle> pending_md;
  if (H2RustClientCanSendInitNow(handle_)) {
    if (MatchesClientInitCache(*init_md)) {
      H2RustSlice s{client_init_cache_.bytes, client_init_cache_.len};
      call_id = H2RustClientStartWithHeaders(handle_, &s, 1, /*flush=*/false);
    } else {
      SliceVec sv;
      const bool all_idx = EncodeRawHeadersLocked(*init_md, sv, &hpack_mutated);
      if (all_idx && IsCacheableClientInit(*init_md)) {
        PopulateClientInitCache(*init_md);
      }
      call_id = H2RustClientStartWithHeaders(handle_, sv.data(), sv.size(),
                                             /*flush=*/false);
      encode_buf_.Clear();
    }
  } else {
    call_id = h2rust_client_queue_call(handle_);
    pending_md = std::move(init_md);
  }
  if (call_id == 0) {
    if (GPR_UNLIKELY(hpack_mutated && !closed_)) {
      H2RustDisconnect(handle_,
                       H2ErrCode(http2::Http2ErrorCode::kCompressionError));
      if (GPR_UNLIKELY(h2rust_flush(handle_) != 0)) {
        DrainEventsLocked(post);
      }
      MaybeStartWriteLocked(post);
      MaybeDropEndpointLocked(post);
    }
    post.PushAction([h = std::move(handler), g = std::move(gate)]() mutable {
      if (g != nullptr) g->NotifyClosed();
      h.SpawnPushServerTrailingMetadata(MakeErrorTrailers(
          absl::UnavailableError("h2rust transport closed"), true));
    });
    return 0;
  }
  next_expected_call_id_.store(call_id + 1, std::memory_order_relaxed);
  const bool has_ct = handler.arena() != nullptr &&
                      handler.arena()->GetContext<CallTracer>() != nullptr;
  if (on_done_self != nullptr && failed_on_done != nullptr) {
    RegisterUnaryOnDoneLocked(handler, *on_done_self, call_id, *failed_on_done);
  }
  ClientCallState& cs = client_calls_.Emplace(
      call_id, call_id, std::move(handler), std::move(pending_md), gate, has_ct,
      has_custom_max_recv);
  const size_t n = msgs.size();
  if (!finish && !cancel) {
    client_calls_.MarkStream(cs);
    if (n > 0) {
      client_calls_.OnStreamMsgSent(cs, static_cast<uint32_t>(n));
    }
  }
  RecordCallConcurrencyLocked(client_calls_.size(),
                              client_calls_.ActiveWorkSize());
  ++unflushed_client_calls_;
  const bool fuse_last = !cancel && finish && n > 0;
  size_t idx = 0;
  msgs.ForEach([&](const MessageHandle& m) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    const uint8_t eos = (fuse_last && idx + 1 == n) ? 1 : 0;
    SendClientMessageSlicesLocked(call_id, m, eos, /*flush=*/0);
    ++idx;
  });
  if (cancel) {
    cs.closed = true;
    if (gate != nullptr) {
      post.PushAction([g = gate]() { g->NotifyClosed(); });
    }
    h2rust_stream_cancel(handle_, call_id,
                         H2ErrCode(http2::Http2ErrorCode::kCancel), nullptr, 0);
  } else if (finish && !fuse_last) {
    H2RustClientFinishSends(handle_, call_id, /*flush=*/false);
  } else if (!finish && gate != nullptr) {
    UpdateSendGateBufferedLocked(*gate, call_id);
  }
  if (GPR_UNLIKELY(h2rust_flush(handle_) != 0)) {
    DrainEventsLocked(post);
  }
  MaybeStartWriteLocked(post);
  MaybeDropEndpointLocked(post);
  return call_id;
}

void H2RustCore::SubmitClientSendBatch(uint32_t call_id, const MsgBatch& msgs,
                                       std::shared_ptr<SendGate> gate,
                                       bool finish, bool cancel) {
  PostLockWork post;
  bool notify_gate_closed = false;
  {
    MutexLock lock(mu_);
    ClientCallState* cs = client_calls_.FindByCallId(call_id);
    if (cs == nullptr || cs->closed) {
      notify_gate_closed = (gate != nullptr);
    } else {
      if (gate != nullptr) cs->EnsureCold().gate = gate;
      const size_t n = msgs.size();
      const bool fuse_last = !cancel && finish && n > 0;
      bool all_buffered = (!finish && !cancel && n > 0);
      size_t sent_data_bytes = 0;
      size_t idx = 0;
      msgs.ForEach(
          [&](const MessageHandle& m) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
            const uint32_t mf = m->flags();
            if ((mf & GRPC_WRITE_BUFFER_HINT) == 0 ||
                (mf & GRPC_WRITE_THROUGH) != 0) {
              all_buffered = false;
            }
            sent_data_bytes += m->payload()->Length();
            const uint8_t eos = (fuse_last && idx + 1 == n) ? 1 : 0;
            SendClientMessageSlicesLocked(call_id, m, eos, /*flush=*/0);
            ++idx;
          });
      if (n > 0) {
        if (GPR_UNLIKELY(cs->has_call_tracer && cs->handler.has_value())) {
          RecordCallOutgoingBytes(cs->handler->arena(),
                                  n * (9 + kGrpcLpmHeaderSize), sent_data_bytes,
                                  0);
        }
        if (GPR_UNLIKELY(channelz_socket_ro_ != nullptr)) {
          channelz_socket_ro_->RecordMessagesSent(static_cast<uint32_t>(n));
        }
      }
      if (n > 0 && !finish && !cancel) {
        const bool wave_drained =
            client_calls_.OnStreamMsgSent(*cs, static_cast<uint32_t>(n));
        RecordCallConcurrencyLocked(client_calls_.size(),
                                    client_calls_.ActiveWorkSize());
        MarkStreamingWriteLocked();
        if (wave_drained && !all_buffered) {
          force_flush_write_ = true;
          write_fast_coalesce_ok_ = false;
        }
      }
      if (cancel) {
        cs->closed = true;
        if (GPR_UNLIKELY(channelz_socket_ro_ != nullptr)) {
          channelz_socket_ro_->RecordStreamFailed();
        }
        if (cs->cold != nullptr && cs->cold->gate != nullptr) {
          post.PushAction([g = cs->cold->gate]() { g->NotifyClosed(); });
        }
        if (cs->cold != nullptr && cs->cold->pump_active != 0) {
          cs->cold->pump_active = 0;
          client_calls_.SetFastPumpReady(*cs, false);
          Waker w = cs->cold->Abandon();
          if (!w.is_unwakeable()) {
            post.PushAction([w = std::move(w)]() mutable { w.Wakeup(); });
          }
        }
        h2rust_stream_cancel(handle_, call_id,
                             H2ErrCode(http2::Http2ErrorCode::kCancel), nullptr,
                             0);
      } else if (finish && !fuse_last) {
        H2RustClientFinishSends(handle_, call_id, /*flush=*/false);
      } else if (!finish && cs->cold != nullptr && cs->cold->gate != nullptr) {
        UpdateSendGateBufferedLocked(*cs->cold->gate, call_id);
      }
      if (GPR_UNLIKELY(h2rust_flush(handle_) != 0)) {
        DrainEventsLocked(post);
      }
      const bool suppress_flush =
          all_buffered && !force_flush_write_ &&
          h2rust_output_len(handle_) < write_buffer_size_ &&
          h2rust_has_urgent_control(handle_) == 0 &&
          h2rust_stream_send_buffered(handle_, call_id) <
              std::min(write_buffer_size_, kSendHighWaterBytes);
      if (!suppress_flush) {
        MaybeStartWriteLocked(post);
      }
      MaybeDropEndpointLocked(post);
    }
  }
  if (notify_gate_closed) {
    gate->NotifyClosed();
  }
  ExecutePostLockWork(post);
}

void H2RustCore::SubmitClientCancel(uint32_t call_id) {
  PostLockWork post;
  std::shared_ptr<SendGate> close_gate;
  Waker close_pump_waker;
  {
    MutexLock lock(mu_);
    ClientCallState* cs = client_calls_.FindByCallId(call_id);
    if (cs != nullptr && !cs->closed) {
      cs->closed = true;
      if (GPR_UNLIKELY(channelz_socket_ro_ != nullptr)) {
        channelz_socket_ro_->RecordStreamFailed();
      }
      if (cs->cold != nullptr) {
        close_gate = cs->cold->gate;
        if (cs->cold->pump_active != 0) {
          cs->cold->pump_active = 0;
          client_calls_.SetFastPumpReady(*cs, false);
          close_pump_waker = cs->cold->Abandon();
        }
      }
      h2rust_stream_cancel(handle_, call_id,
                           H2ErrCode(http2::Http2ErrorCode::kCancel), nullptr,
                           0);
      if (GPR_UNLIKELY(h2rust_flush(handle_) != 0)) {
        DrainEventsLocked(post);
      }
      MaybeStartWriteLocked(post);
      MaybeDropEndpointLocked(post);
    }
  }
  if (close_gate != nullptr) close_gate->NotifyClosed();
  close_pump_waker.Wakeup();
  ExecutePostLockWork(post);
}

void H2RustCore::DeliverClientBatch(CallHandler handler, bool ever_spawned_recv,
                                    ServerMetadataHandle init_md,
                                    FastServerMd fast_init_md,
                                    InlineRawMsgVec& msgs,
                                    ServerMetadataHandle trailing_md,
                                    bool fast_trail_ok) {
  if (GPR_LIKELY(!ever_spawned_recv && fast_trail_ok && msgs.size() == 1 &&
                 fast_init_md.kind == FastServerMd::Kind::kInitOk)) {
    DeliverFastClientUnary(std::move(handler), fast_init_md, msgs[0]);
    return;
  }
  DeliverClientBatchSlow(std::move(handler), ever_spawned_recv,
                         std::move(init_md), fast_init_md, msgs,
                         std::move(trailing_md), fast_trail_ok);
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::DeliverClientBatchSlow(
    CallHandler handler, bool ever_spawned_recv, ServerMetadataHandle init_md,
    FastServerMd fast_init_md, InlineRawMsgVec& msgs,
    ServerMetadataHandle trailing_md, bool fast_trail_ok) {
  if (!ever_spawned_recv && (fast_trail_ok || trailing_md != nullptr) &&
      msgs.size() <= 1) {
    Party* party = handler.party();
    if (msgs.empty()) {
      party->Spawn(
          "h2rust_c_md",
          [h = std::move(handler), imd = std::move(init_md),
           fast_init = fast_init_md,
           peer = fast_init_md.kind != FastServerMd::Kind::kNone
                      ? peer_string_.Ref()
                      : Slice(),
           tmd = std::move(trailing_md),
           fast_trail = fast_trail_ok]() mutable -> Empty {
            if (fast_init.kind != FastServerMd::Kind::kNone) {
              if (!IsStatusOk(
                      h.PushServerInitialMetadata(MaterializeFastServerInitMd(
                          h.arena(), fast_init, std::move(peer))))) {
                h.PushServerTrailingMetadata(
                    MakeErrorTrailers(absl::CancelledError(), true));
                return Empty{};
              }
            } else if (imd != nullptr) {
              if (!IsStatusOk(h.PushServerInitialMetadata(std::move(imd)))) {
                h.PushServerTrailingMetadata(
                    MakeErrorTrailers(absl::CancelledError(), true));
                return Empty{};
              }
            }
            h.PushServerTrailingMetadata(
                fast_trail ? MaterializeFastServerMd(
                                 h.arena(),
                                 FastServerMd{FastServerMd::Kind::kTrailOk,
                                              std::nullopt},
                                 nullptr)
                           : std::move(tmd));
            return Empty{};
          },
          [](Empty) {});
    } else {
      struct ClientUnaryDelivery {
        CallHandler h;
        ServerMetadataHandle imd;
        FastServerMd fast_init;
        Slice peer;
        RawMsg raw_msg;
        ServerMetadataHandle tmd;
        bool fast_trail;
        H2RustClientUnaryMdPair* md_pair = nullptr;
        using PushProm = decltype(std::declval<CallHandler&>().PushMessage(
            std::declval<MessageHandle>()));
        std::optional<PushProm> push;

        Poll<Empty> operator()() {
          if (!push.has_value()) {
            if (GPR_LIKELY(fast_init.kind != FastServerMd::Kind::kNone &&
                           fast_trail && h.arena() != nullptr)) {
              Arena* arena = h.arena();
              md_pair = arena->ManagedNew<H2RustClientUnaryMdPair>();
              FillFastServerInitMdMovePeer(md_pair->init, fast_init,
                                           std::move(peer));
              if (!IsStatusOk(h.PushServerInitialMetadata(ServerMetadataHandle(
                      &md_pair->init, Arena::PooledDeleter(nullptr))))) {
                h.PushServerTrailingMetadata(
                    MakeErrorTrailers(absl::CancelledError(), true));
                return Empty{};
              }
              fast_init.kind = FastServerMd::Kind::kNone;
            } else if (fast_init.kind != FastServerMd::Kind::kNone) {
              if (!IsStatusOk(
                      h.PushServerInitialMetadata(MaterializeFastServerInitMd(
                          h.arena(), fast_init, std::move(peer))))) {
                h.PushServerTrailingMetadata(
                    MakeErrorTrailers(absl::CancelledError(), true));
                return Empty{};
              }
              fast_init.kind = FastServerMd::Kind::kNone;
            } else if (imd != nullptr) {
              if (!IsStatusOk(h.PushServerInitialMetadata(std::move(imd)))) {
                h.PushServerTrailingMetadata(
                    MakeErrorTrailers(absl::CancelledError(), true));
                return Empty{};
              }
            }
            push.emplace(h.PushMessage(raw_msg.Materialize()));
          }
          auto r = (*push)();
          if (r.pending()) return Pending{};
          if (!IsStatusOk(r.value())) {
            h.PushServerTrailingMetadata(
                MakeErrorTrailers(absl::CancelledError(), true));
            return Empty{};
          }
          if (GPR_LIKELY(md_pair != nullptr)) {
            FillFastServerTrailOkMd(md_pair->trail);
            h.PushServerTrailingMetadata(ServerMetadataHandle(
                &md_pair->trail, Arena::PooledDeleter(nullptr)));
          } else {
            h.PushServerTrailingMetadata(
                fast_trail ? MaterializeFastServerMd(
                                 h.arena(),
                                 FastServerMd{FastServerMd::Kind::kTrailOk,
                                              std::nullopt},
                                 nullptr)
                           : std::move(tmd));
          }
          return Empty{};
        }
      };
      party->Spawn("h2rust_c_unary",
                   ClientUnaryDelivery{
                       std::move(handler), std::move(init_md), fast_init_md,
                       fast_init_md.kind != FastServerMd::Kind::kNone
                           ? peer_string_.Ref()
                           : Slice(),
                       std::move(msgs[0]), std::move(trailing_md),
                       fast_trail_ok, nullptr, std::nullopt},
                   [](Empty) {});
    }
    return;
  }
  Party::WakeupHold hold(handler.party());
  if (fast_init_md.kind != FastServerMd::Kind::kNone) {
    handler.SpawnPushServerInitialMetadata(
        MaterializeFastServerMd(handler.arena(), fast_init_md, &peer_string_));
  } else if (init_md != nullptr) {
    handler.SpawnPushServerInitialMetadata(std::move(init_md));
  }
  for (size_t i = 0; i < msgs.size(); ++i) {
    handler.SpawnPushMessage(msgs[i].Materialize());
  }
  if (fast_trail_ok) {
    handler.SpawnPushServerTrailingMetadata(MaterializeFastServerMd(
        handler.arena(),
        FastServerMd{FastServerMd::Kind::kTrailOk, std::nullopt}, nullptr));
  } else if (trailing_md != nullptr) {
    handler.SpawnPushServerTrailingMetadata(std::move(trailing_md));
  }
}

H2RustCore::PendingClientDelivery&
H2RustCore::GetOrCreatePendingClientDeliveryLocked(ClientCallState& cs)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  auto& cold = cs.EnsureCold();
  if (cold.pending_queue_idx < 0) {
    cold.pending_queue_idx =
        static_cast<int32_t>(pending_client_deliveries_.size());
    has_incomplete_client_deliveries_ = true;
    pending_client_deliveries_.emplace_back(
        cs.call_id, std::nullopt, false, ServerMetadataHandle(), FastServerMd{},
        ServerMetadataHandle(), false);
  }
  return pending_client_deliveries_[cold.pending_queue_idx];
}

}  // namespace h2rust
}  // namespace grpc_core
