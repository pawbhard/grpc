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

#ifndef GRPC_SRC_CORE_EXT_TRANSPORT_H2RUST_COMPAT_H2RUST_CALL_STATE_H
#define GRPC_SRC_CORE_EXT_TRANSPORT_H2RUST_COMPAT_H2RUST_CALL_STATE_H

#include <grpc/slice.h>
#include <grpc/support/port_platform.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "src/core/call/call_spine.h"
#include "src/core/call/message.h"
#include "src/core/call/metadata.h"
#include "src/core/call/metadata_batch.h"
#include "src/core/ext/transport/h2rust/compat/h2rust_allocator.h"
#include "src/core/ext/transport/h2rust/compat/h2rust_platform.h"
#include "src/core/ext/transport/h2rust/compat/h2rust_scheduling.h"
#include "src/core/lib/promise/activity.h"
#include "src/core/lib/resource_quota/arena.h"
#include "src/core/util/sync.h"
#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_map.h"

namespace grpc_core {

// Per-server-call Arena context slot storing incoming ClientMetadata directly
// inside the Call Arena with zero ManagedNewObject::Link CAS, zero vtable,
// and an explicit empty ctor avoiding 736-byte value-init memset on
// Table::elements_ (from engineer-1 0379e01a / comp10).
struct H2RustServerClientMdSlot {
  H2RustServerClientMdSlot() {}
  ClientMetadata md;
};

template <>
struct ArenaContextType<H2RustServerClientMdSlot> {
  static void Destroy(H2RustServerClientMdSlot* p) {
    p->~H2RustServerClientMdSlot();
  }
};

// Per-client-call ManagedNew pair storing both response ServerMetadata objects
// (initial + trailing) directly inside the Call Arena with an explicit empty
// ctor avoiding 1,472-byte value-init memset on Table::elements_. Allocated via
// Arena::ManagedNew so hedged/retried calls sharing a Call Arena never race on
// a single ArenaContext slot.
struct H2RustClientUnaryMdPair {
  H2RustClientUnaryMdPair() {}
  ServerMetadata init;
  ServerMetadata trail;
};

namespace h2rust {

// Per-stream send backpressure gate (allocated ONLY for streaming calls that
// remain open after the initial batch; unary RPCs never allocate one).
struct SendGate {
  std::atomic<size_t> buffered{0};
  std::atomic<bool> closed{false};
  Mutex mu;
  Waker waker ABSL_GUARDED_BY(mu);

  void NotifyWritable(size_t new_buffered) {
    buffered.store(new_buffered, std::memory_order_release);
    Waker w;
    {
      MutexLock lock(mu);
      w = std::move(waker);
    }
    w.Wakeup();
  }

  void NotifyClosed() {
    closed.store(true, std::memory_order_release);
    Waker w;
    {
      MutexLock lock(mu);
      w = std::move(waker);
    }
    w.Wakeup();
  }
};

// Zero-allocation persistent per-stream receive mailboxes merged directly into
// ClientCallCold / ServerCallCold (allocated ONLY for open streaming calls;
// unary RPCs keep `cold == nullptr`). Merging CallCold + RecvPumpState into a
// single intrusive-refcounted 64 B-aligned object eliminates the second heap
// allocation, eliminates the double pointer chase `call_state -> cold ->
// recv_pump`, and packs all steady-state 0-byte streaming receive state
// (mutex, waker, party_hint, flow-control counters, and inline `fast0` slot)
// into a single 64-byte cache line (CL0).
struct StreamRecvItem {
  RawMsg msg;
  uint32_t defer_bytes = 0;
};

template <typename T>
class PumpRefPtr {
 public:
  PumpRefPtr() = default;
  explicit PumpRefPtr(T* p) : ptr_(p) {}
  PumpRefPtr(const PumpRefPtr&) = delete;
  PumpRefPtr& operator=(const PumpRefPtr&) = delete;
  PumpRefPtr(PumpRefPtr&& o) noexcept : ptr_(std::exchange(o.ptr_, nullptr)) {}
  PumpRefPtr& operator=(PumpRefPtr&& o) noexcept {
    if (this != &o) {
      reset();
      ptr_ = std::exchange(o.ptr_, nullptr);
    }
    return *this;
  }
  ~PumpRefPtr() { reset(); }
  void reset() {
    if (ptr_ != nullptr) {
      T* p = std::exchange(ptr_, nullptr);
      p->Unref();
    }
  }
  T* get() const { return ptr_; }
  T* operator->() const { return ptr_; }
  T& operator*() const { return *ptr_; }
  bool operator==(std::nullptr_t) const { return ptr_ == nullptr; }
  bool operator!=(std::nullptr_t) const { return ptr_ != nullptr; }

 private:
  T* ptr_ = nullptr;
};

template <typename T>
class ColdOwnerPtr {
 public:
  ColdOwnerPtr() = default;
  explicit ColdOwnerPtr(T* p) : ptr_(p) {}
  ColdOwnerPtr(const ColdOwnerPtr&) = delete;
  ColdOwnerPtr& operator=(const ColdOwnerPtr&) = delete;
  ColdOwnerPtr(ColdOwnerPtr&& o) noexcept
      : ptr_(std::exchange(o.ptr_, nullptr)) {}
  ColdOwnerPtr& operator=(ColdOwnerPtr&& o) noexcept {
    if (this != &o) {
      reset();
      ptr_ = std::exchange(o.ptr_, nullptr);
    }
    return *this;
  }
  ~ColdOwnerPtr() { reset(); }
  void reset() {
    if (ptr_ != nullptr) {
      T* p = std::exchange(ptr_, nullptr);
      p->OnTransportRelease();
    }
  }
  T* release() { return std::exchange(ptr_, nullptr); }
  T* get() const { return ptr_; }
  T* operator->() const { return ptr_; }
  T& operator*() const { return *ptr_; }
  bool operator==(std::nullptr_t) const { return ptr_ == nullptr; }
  bool operator!=(std::nullptr_t) const { return ptr_ != nullptr; }

 private:
  T* ptr_ = nullptr;
};

struct SlowRecvFcDecision {
  uint32_t defer_bytes = 0;
  uint32_t imm_bytes = 0;
  uint32_t next_uncredited_recv = 0;
  uint32_t next_uncredited_msg = 0;
  bool blocked_partial_on_queued = false;
};

// Computes receive flow-control credit split (`defer_bytes` attached to
// delivered messages vs `imm_bytes` credited immediately to Rust) when slow FC
// applies for a non-EOS DATA frame of `data_len` bytes (or `data_len == 0`
// when re-evaluating on mailbox drain).
//
// `stream_in_flight_recv_bytes` already includes `data_len` and tracks actual
// uncredited in-flight bytes on this stream (`deferred + prev_uncredited +
// data_len`). `stream_rem_win` and `conn_rem_win` are Rust's actual remaining
// receive windows (accounting for Rust's `WINDOW_UPDATE` batching threshold).
// Partial-LPM bytes are credited immediately only when zero completed messages
// are queued/deferred AND the actual remaining effective receive window cannot
// finish the in-progress LPM message.
inline SlowRecvFcDecision ComputeSlowRecvFcDecision(
    bool on_read_loop, uint32_t data_len, uint64_t completed_msg_bytes,
    uint32_t prev_uncredited_recv, uint32_t prev_uncredited_msg,
    uint64_t stream_in_flight_recv_bytes, uint32_t stream_rem_win,
    uint32_t conn_rem_win, uint32_t stream_init_win, bool has_queued_completed,
    uint32_t min_progress) {
  SlowRecvFcDecision out;
  const uint32_t total_uncredited = prev_uncredited_recv + data_len;
  if (!on_read_loop) {
    out.imm_bytes = total_uncredited;
    return out;
  }
  if (completed_msg_bytes > 0) {
    const uint64_t total_msg_bytes =
        uint64_t{prev_uncredited_msg} + completed_msg_bytes;
    out.defer_bytes = static_cast<uint32_t>(
        std::min<uint64_t>(total_uncredited, total_msg_bytes));
    // Hold any trailing partial-LPM bytes for the next in-progress message
    // rather than crediting them immediately while a completed message is
    // queued.
    out.next_uncredited_recv = total_uncredited - out.defer_bytes;
    out.next_uncredited_msg = 0;
    return out;
  }
  const uint32_t safe_prev_msg =
      std::min(prev_uncredited_msg, prev_uncredited_recv);
  const uint32_t partial_bytes = total_uncredited - safe_prev_msg;
  const uint64_t deferred =
      (stream_in_flight_recv_bytes > total_uncredited)
          ? (stream_in_flight_recv_bytes - total_uncredited)
          : 0;
  const uint32_t eff_rem_win = std::min(stream_rem_win, conn_rem_win);
  if (eff_rem_win < min_progress) {
    if (!has_queued_completed && deferred == 0) {
      if (safe_prev_msg > 0 &&
          (stream_init_win <= safe_prev_msg ||
           (stream_init_win - safe_prev_msg) < min_progress ||
           uint64_t{eff_rem_win} + partial_bytes < min_progress)) {
        out.imm_bytes = total_uncredited;
        out.next_uncredited_recv = 0;
        out.next_uncredited_msg = 0;
      } else {
        out.imm_bytes = partial_bytes;
        out.next_uncredited_recv = safe_prev_msg;
        out.next_uncredited_msg = safe_prev_msg;
      }
      return out;
    }
    out.blocked_partial_on_queued = true;
  }
  out.next_uncredited_recv = total_uncredited;
  out.next_uncredited_msg = safe_prev_msg;
  return out;
}

enum class SpscFastStatus : uint8_t {
  kWaiting = 0,
  kConsumedFast0 = 1,
  kNeedSlow = 2,
};

// Shared wait-free SPSC + fallback mutex/ring receive mailbox for both
// client (`ClientCallCold`) and server (`ServerCallCold`) streaming calls.
// Preserves exact 64-byte Cache Line 0 isolation (zero read-loop counters in
// CL0) so Party pump threads and the read loop never false-share.
struct alignas(64) StreamCallColdBase {
  static constexpr size_t kInlineCap = 8;
  static constexpr size_t kFast0MaxBytes =
      std::min<size_t>(18, GRPC_SLICE_INLINED_SIZE);
  static_assert(kFast0MaxBytes <= GRPC_SLICE_INLINED_SIZE,
                "kFast0MaxBytes must fit inside grpc_slice inlined bytes");
  static constexpr uint8_t kFast0Empty = 0xffu;
  static constexpr uint8_t kSpscSlowLocked = 0;
  static constexpr uint8_t kSpscWaiting = 1;
  static constexpr uint8_t kSpscHasFast0 = 2;
  static constexpr uint8_t kSpscSlowFromFast0 = 3;

  // Cache line 0 (exact 64 B): hot wait-free SPSC fast0 handoff + fallback
  // mutex, waker, and party prefetch hint. Zero read-loop-private counters.
  Mutex mu;  // 0..8
  union {
    Waker waker;  // 8..24 (SPSC or mu)
  };
  const char* party_hint = nullptr;  // 24..32

  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION void ArmWakerWhenUnwakeable(
      Party* party) noexcept {
    GRPC_DCHECK(waker.is_unwakeable());
    new (&waker) Waker(party->MakeOwningWaker());
  }
  uint32_t fast0_defer_bytes = 0;                    // 32..36 (SPSC)
  std::atomic<uint8_t> spsc_state{kSpscSlowLocked};  // 36
  uint8_t fast0_len = kFast0Empty;                   // 37 (SPSC: 0..18 or 0xff)
  uint8_t fast0_compressed = 0;                      // 38 (SPSC)
  uint8_t head ABSL_GUARDED_BY(mu) = 0;              // 39
  uint8_t count ABSL_GUARDED_BY(mu) = 0;             // 40
  uint8_t has_overflow ABSL_GUARDED_BY(mu) = 0;      // 41
  uint8_t abandoned ABSL_GUARDED_BY(mu) = 0;         // 42
  uint8_t pump_flags ABSL_GUARDED_BY(mu) = 0;        // 43
  uint8_t fast0_bytes[kFast0MaxBytes] = {};          // 44..62
  std::atomic<uint8_t> fc_wakeup_on_drain{0};        // 62 (CL0 padding slot)

  // Cache line 1: read-loop-private fields (owned strictly by H2RustCore::mu_,
  // never touched by Party pump threads — zero cross-core cache-line bounces).
  alignas(64) uint64_t recv_bytes = 0;
  uint32_t uncredited_recv_bytes = 0;
  uint32_t uncredited_msg_bytes = 0;
  int32_t pending_queue_idx = -1;
  uint32_t fc_queued_msg_ops = 0;
  uint8_t lpm_nonempty = 0;
  uint8_t pump_active = 0;
  bool pending_trailers_ok = true;
  bool pending_trailers_only = false;
  LpmDecoder lpm;

  // Cache line 2+: inline ring for >18 B or burst messages & cold state.
  alignas(64) StreamRecvItem ring[kInlineCap] ABSL_GUARDED_BY(mu);
  std::unique_ptr<std::deque<StreamRecvItem>> overflow ABSL_GUARDED_BY(mu);
  std::shared_ptr<SendGate> gate;
  std::atomic<uint32_t> refs{1};
  // Batched slow-FC deferred credits (touched only when defer_bytes > 0).
  std::atomic<uint32_t> pump_pending_credit{0};

  // Called by producer while holding `mu` (and serialized under H2RustCore::mu_
  // or after removal from the call table). Transitions SPSC state out of fast
  // mode without racing with Consumer's ownership of `waker` in kSpscHasFast0 /
  // kSpscSlowFromFast0.
  Waker TakeWakerSlowLocked() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu) {
    uint8_t s = spsc_state.load(std::memory_order_acquire);
    for (;;) {
      if (s == kSpscSlowLocked) {
        return std::move(waker);
      }
      if (s == kSpscWaiting) {
        // Producer is the sole actor able to leave kSpscWaiting.
        spsc_state.store(kSpscSlowLocked, std::memory_order_release);
        return std::move(waker);
      }
      if (s == kSpscHasFast0) {
        if (spsc_state.compare_exchange_weak(s, kSpscSlowFromFast0,
                                             std::memory_order_acq_rel,
                                             std::memory_order_acquire)) {
          return Waker();
        }
        continue;
      }
      // kSpscSlowFromFast0: Consumer still owns `waker` and will enter
      // PollSlowPath() under `mu` after delivering fast0.
      return Waker();
    }
  }

  GPR_ATTRIBUTE_NOINLINE void PushOverflowLocked(StreamRecvItem&& item)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu) {
    if (overflow == nullptr) {
      overflow = std::make_unique<std::deque<StreamRecvItem>>();
    }
    overflow->push_back(std::move(item));
    has_overflow = 1;
  }

  void PushInitMsgsLocked(InlineRawMsgVec& msgs,
                          const char* hint) ABSL_NO_THREAD_SAFETY_ANALYSIS {
    party_hint = hint;
    lpm_nonempty = !lpm.empty() ? 1 : 0;
    pump_active = 1;
    for (size_t i = 0; i < msgs.size(); ++i) {
      if (count < kInlineCap && has_overflow == 0) {
        ring[(head + count) & (kInlineCap - 1)] =
            StreamRecvItem{std::move(msgs[i]), 0};
        ++count;
      } else {
        PushOverflowLocked(StreamRecvItem{std::move(msgs[i]), 0});
      }
    }
  }

  GPR_ATTRIBUTE_NOINLINE Waker PushSmallSlow(bool compressed,
                                             const uint8_t* payload,
                                             uint8_t len,
                                             uint32_t defer_bytes) {
    MutexLock lock(mu);
    if (GPR_UNLIKELY(abandoned != 0)) return Waker();
    RawMsg raw;
    raw.flags = compressed ? GRPC_WRITE_INTERNAL_COMPRESS : 0;
    raw.payload_len = len;
    if (len > 0) {
      raw.payload.refcount = nullptr;
      raw.payload.data.inlined.length = len;
      std::memcpy(raw.payload.data.inlined.bytes, payload, len);
    }
    if (GPR_LIKELY(count < kInlineCap && has_overflow == 0)) {
      if (count == 0) head = 0;
      ring[(head + count) & (kInlineCap - 1)] =
          StreamRecvItem{std::move(raw), defer_bytes};
      ++count;
    } else {
      PushOverflowLocked(StreamRecvItem{std::move(raw), defer_bytes});
    }
    return TakeWakerSlowLocked();
  }

  GPR_ATTRIBUTE_NOINLINE void PushSmallSlowToVec(
      bool compressed, const uint8_t* payload, uint8_t len,
      uint32_t defer_bytes, NoInlineGrowVec<PendingPumpWake>& out_wakers) {
    Waker w = PushSmallSlow(compressed, payload, len, defer_bytes);
    if (!w.is_unwakeable()) {
      out_wakers.emplace_back(std::move(w), party_hint);
    }
  }

  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION void PushSmallFast(
      bool compressed, const uint8_t* payload, uint8_t len,
      uint32_t defer_bytes, NoInlineGrowVec<PendingPumpWake>& out_wakers) {
    // Wait-free SPSC fast path: zero mutex, zero CAS, zero temp Waker drop.
    if (GPR_LIKELY(spsc_state.load(std::memory_order_acquire) ==
                   kSpscWaiting)) {
      fast0_len = len;
      fast0_compressed = compressed ? 1 : 0;
      fast0_defer_bytes = defer_bytes;
      if (len > 0) CopySmallBounded(fast0_bytes, payload, len);
      if (GPR_LIKELY(!waker.is_unwakeable())) {
        out_wakers.emplace_back(std::move(waker), party_hint);
      }
      spsc_state.store(kSpscHasFast0, std::memory_order_release);
      return;
    }
    PushSmallSlowToVec(compressed, payload, len, defer_bytes, out_wakers);
  }

  GPR_ATTRIBUTE_NOINLINE static void CopyFast0Payload(uint8_t* dst,
                                                      const uint8_t* src,
                                                      uint8_t len) noexcept {
    CopySmallBounded(dst, src, len);
  }

  GPR_ATTRIBUTE_NOINLINE void PushSmallSlowToBuf(
      bool compressed, const uint8_t* payload, uint8_t len,
      uint32_t defer_bytes, PendingPumpWake* wakes, size_t& wn) {
    Waker w = PushSmallSlow(compressed, payload, len, defer_bytes);
    if (!w.is_unwakeable()) {
      new (&wakes[wn++]) PendingPumpWake(std::move(w), party_hint);
    }
  }

  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION void PushSmallFastToBuf(
      bool compressed, const uint8_t* payload, uint8_t len,
      uint32_t defer_bytes, PendingPumpWake* wakes, size_t& wn) {
    if (GPR_LIKELY(spsc_state.load(std::memory_order_acquire) ==
                   kSpscWaiting)) {
      fast0_len = len;
      fast0_compressed = compressed ? 1 : 0;
      fast0_defer_bytes = defer_bytes;
      if (GPR_UNLIKELY(len > 0)) CopyFast0Payload(fast0_bytes, payload, len);
      if (GPR_LIKELY(!waker.is_unwakeable())) {
        new (&wakes[wn++]) PendingPumpWake(std::move(waker), party_hint);
      }
      spsc_state.store(kSpscHasFast0, std::memory_order_release);
      return;
    }
    PushSmallSlowToBuf(compressed, payload, len, defer_bytes, wakes, wn);
  }

  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION Waker
  PushSmallFastSingle(bool compressed, const uint8_t* payload, uint8_t len,
                      uint32_t defer_bytes) {
    if (GPR_LIKELY(spsc_state.load(std::memory_order_acquire) ==
                   kSpscWaiting)) {
      fast0_len = len;
      fast0_compressed = compressed ? 1 : 0;
      fast0_defer_bytes = defer_bytes;
      if (GPR_UNLIKELY(len > 0)) CopyFast0Payload(fast0_bytes, payload, len);
      Waker w = std::move(waker);
      spsc_state.store(kSpscHasFast0, std::memory_order_release);
      return w;
    }
    return PushSmallSlow(compressed, payload, len, defer_bytes);
  }

  Waker PushOneBase(RawMsg&& msg, uint32_t defer_bytes, uint8_t extra_flags) {
    MutexLock lock(mu);
    if (GPR_UNLIKELY(abandoned != 0)) return Waker();
    if (GPR_LIKELY(count < kInlineCap && has_overflow == 0)) {
      if (GPR_LIKELY(count == 0)) head = 0;
      ring[(head + count) & (kInlineCap - 1)] =
          StreamRecvItem{std::move(msg), defer_bytes};
      ++count;
    } else {
      PushOverflowLocked(StreamRecvItem{std::move(msg), defer_bytes});
    }
    if (GPR_UNLIKELY(extra_flags != 0)) pump_flags |= extra_flags;
    return TakeWakerSlowLocked();
  }

  Waker PushManyBase(InlineRawMsgVec& msgs, uint32_t defer_bytes,
                     uint8_t extra_flags) {
    MutexLock lock(mu);
    if (GPR_UNLIKELY(abandoned != 0)) return Waker();
    const size_t n = msgs.size();
    for (size_t i = 0; i < n; ++i) {
      const uint32_t credit = (i + 1 == n) ? defer_bytes : 0;
      if (GPR_LIKELY(count < kInlineCap && has_overflow == 0)) {
        if (count == 0) head = 0;
        ring[(head + count) & (kInlineCap - 1)] =
            StreamRecvItem{std::move(msgs[i]), credit};
        ++count;
      } else {
        PushOverflowLocked(StreamRecvItem{std::move(msgs[i]), credit});
      }
    }
    if (GPR_UNLIKELY(extra_flags != 0)) pump_flags |= extra_flags;
    return TakeWakerSlowLocked();
  }

  Waker Abandon() {
    MutexLock lock(mu);
    abandoned = 1;
    return TakeWakerSlowLocked();
  }

  bool HasQueuedMessages() {
    const uint8_t s = spsc_state.load(std::memory_order_seq_cst);
    if (s == kSpscHasFast0 || s == kSpscSlowFromFast0) return true;
    if (s == kSpscWaiting) return false;
    MutexLock lock(mu);
    return count > 0 || has_overflow != 0 || fast0_len != kFast0Empty;
  }

  // Cold helper (called ONLY on blocked_partial slow-FC path under
  // H2RustCore::mu_). Lock order: H2RustCore::mu_ -> mu (never inverted).
  // Arms `fc_wakeup_on_drain = 1` under `mu` with seq_cst Dekker ordering
  // against wait-free fast0 transitions and returns true if mailbox is empty.
  GPR_ATTRIBUTE_NOINLINE bool ArmFcWakeupOnDrainAndCheckEmpty() {
    MutexLock lock(mu);
    fc_wakeup_on_drain.store(1, std::memory_order_seq_cst);
    const uint8_t s = spsc_state.load(std::memory_order_seq_cst);
    if (s == kSpscWaiting) return true;
    if (s == kSpscHasFast0 || s == kSpscSlowFromFast0) return false;
    return count == 0 && has_overflow == 0 && fast0_len == kFast0Empty;
  }

  template <typename ConsumeFn>
  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION SpscFastStatus
  TryPollFast0Base(bool allow_fast0, ConsumeFn&& consume) {
    const uint8_t s = spsc_state.load(std::memory_order_acquire);
    if (GPR_LIKELY(allow_fast0 && s == kSpscHasFast0)) {
      const uint8_t len = fast0_len;
      const uint8_t cmp = fast0_compressed;
      const uint32_t defer_bytes = fast0_defer_bytes;
      consume(len, cmp, defer_bytes, fast0_bytes);
      fast0_len = kFast0Empty;
      return SpscFastStatus::kConsumedFast0;
    }
    if (GPR_LIKELY(s == kSpscWaiting)) {
      return SpscFastStatus::kWaiting;
    }
    return SpscFastStatus::kNeedSlow;
  }

  template <typename ArmWakerFn>
  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION bool TryTransitionFast0ToWaiting(
      ArmWakerFn&& arm_waker) {
    arm_waker();
    uint8_t expected = kSpscHasFast0;
    return spsc_state.compare_exchange_strong(expected, kSpscWaiting,
                                              std::memory_order_seq_cst,
                                              std::memory_order_acquire);
  }

  template <typename ArmWakerFn>
  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION bool TryReenterWaitingAfterPendingPush(
      ArmWakerFn&& arm_waker) {
    uint8_t expected = kSpscHasFast0;
    if (GPR_LIKELY(spsc_state.load(std::memory_order_acquire) == expected)) {
      arm_waker();
      if (GPR_LIKELY(spsc_state.compare_exchange_strong(
              expected, kSpscWaiting, std::memory_order_seq_cst,
              std::memory_order_acquire))) {
        return true;
      }
    }
    return false;
  }

  bool DrainFast0UnderLock(uint8_t cur_s, RawMsg& out_msg, uint32_t& out_defer,
                           Waker& drop_waker)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu) {
    if (cur_s != kSpscSlowFromFast0 && cur_s != kSpscHasFast0) return false;
    if (!waker.is_unwakeable()) {
      drop_waker = std::move(waker);
    }
    bool got = false;
    if (fast0_len != kFast0Empty) {
      out_msg.flags = fast0_compressed != 0 ? GRPC_WRITE_INTERNAL_COMPRESS : 0;
      out_msg.payload_len = fast0_len;
      if (fast0_len > 0) {
        out_msg.payload.refcount = nullptr;
        out_msg.payload.data.inlined.length = fast0_len;
        CopySmallBounded(out_msg.payload.data.inlined.bytes, fast0_bytes,
                         fast0_len);
      }
      out_defer = fast0_defer_bytes;
      fast0_len = kFast0Empty;
      got = true;
    }
    spsc_state.store(kSpscSlowLocked, std::memory_order_release);
    return got;
  }

  template <typename ArmWakerFn>
  void PopRingUnderLock(ArmWakerFn&& arm_waker, bool can_arm_fast,
                        RawMsg& out_msg, uint32_t& out_defer,
                        bool& out_waker_armed)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu) {
    auto& slot = ring[head];
    out_msg = std::move(slot.msg);
    out_defer = slot.defer_bytes;
    head = (head + 1) & (kInlineCap - 1);
    --count;
    if (GPR_UNLIKELY(has_overflow != 0)) {
      ring[(head + count) & (kInlineCap - 1)] = std::move(overflow->front());
      overflow->pop_front();
      if (overflow->empty()) has_overflow = 0;
      ++count;
    } else if (GPR_LIKELY(count == 0)) {
      head = 0;
      if (GPR_LIKELY(can_arm_fast && pump_flags == 0)) {
        if (GPR_LIKELY(waker.is_unwakeable())) {
          arm_waker();
        }
        out_waker_armed = true;
      }
    }
  }

  template <typename ArmWakerFn>
  bool TryPublishWaitingAfterSlowMsgBase(ArmWakerFn&& arm_waker, bool can_wait,
                                         bool* out_need_drain_wakeup) {
    MutexLock lock(mu);
    if (GPR_LIKELY(abandoned == 0 && count == 0 && has_overflow == 0 &&
                   pump_flags == 0 && can_wait)) {
      if (GPR_UNLIKELY(waker.is_unwakeable())) {
        arm_waker();
      }
      spsc_state.store(kSpscWaiting, std::memory_order_release);
      if (out_need_drain_wakeup != nullptr) {
        *out_need_drain_wakeup =
            (fc_wakeup_on_drain.load(std::memory_order_relaxed) != 0);
      }
      return true;
    }
    return false;
  }

  GPR_ATTRIBUTE_NOINLINE void ExitFastToSlowLocked() {
    MutexLock lock(mu);
    spsc_state.store(kSpscSlowLocked, std::memory_order_release);
  }

  GPR_ATTRIBUTE_NOINLINE void ClearWakerFromSlow() {
    Waker drop;
    {
      MutexLock lock(mu);
      spsc_state.store(kSpscSlowLocked, std::memory_order_release);
      drop = std::move(waker);
    }
  }

 protected:
  StreamCallColdBase() { new (&waker) Waker(); }
  StreamCallColdBase(const StreamCallColdBase&) = delete;
  StreamCallColdBase& operator=(const StreamCallColdBase&) = delete;
  ~StreamCallColdBase() { waker.~Waker(); }

  void CleanupCommonBeforeUnref() {
    if (pump_active != 0) {
      pump_active = 0;
      Waker w = Abandon();
      w.Wakeup();
    }
    gate.reset();
    lpm.Clear();
  }
};

struct alignas(64) ClientCallCold final : public StreamCallColdBase {
  static constexpr uint8_t kHasInitMd = 1u << 0;
  static constexpr uint8_t kHasTrailers = 1u << 1;
  static constexpr uint8_t kFastTrailOk = 1u << 2;

  FastServerMd fast_init_md ABSL_GUARDED_BY(mu);
  ServerMetadataHandle pump_init_md ABSL_GUARDED_BY(mu);
  ServerMetadataHandle trailing_md ABSL_GUARDED_BY(mu);
  std::optional<ClientMetadataHandle> init_md;

  PumpRefPtr<ClientCallCold> RefPump() {
    refs.fetch_add(1, std::memory_order_relaxed);
    return PumpRefPtr<ClientCallCold>(this);
  }

  void Unref() {
    if (refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      delete this;
    }
  }

  void OnTransportRelease() {
    CleanupCommonBeforeUnref();
    init_md.reset();
    Unref();
  }

  void InitPumpBeforeSpawn(FastServerMd fi, ServerMetadataHandle imd,
                           InlineRawMsgVec& msgs,
                           const char* hint) ABSL_NO_THREAD_SAFETY_ANALYSIS {
    if (fi.kind != FastServerMd::Kind::kNone || imd != nullptr) {
      pump_flags |= kHasInitMd;
      fast_init_md = fi;
      pump_init_md = std::move(imd);
    }
    PushInitMsgsLocked(msgs, hint);
  }

  Waker PushOne(RawMsg&& msg, uint32_t defer_bytes) {
    return PushOneBase(std::move(msg), defer_bytes, 0);
  }

  Waker PushMany(InlineRawMsgVec& msgs, uint32_t defer_bytes) {
    return PushManyBase(msgs, defer_bytes, 0);
  }

  Waker PushTrailers(bool fast_ok, ServerMetadataHandle md) {
    MutexLock lock(mu);
    if (GPR_UNLIKELY(abandoned != 0)) return Waker();
    trailing_md = std::move(md);
    pump_flags =
        static_cast<uint8_t>((pump_flags & ~kFastTrailOk) | kHasTrailers |
                             (fast_ok ? kFastTrailOk : 0));
    return TakeWakerSlowLocked();
  }

  enum class SlowKind : uint8_t {
    kWaiting = 0,
    kInitMd = 1,
    kMessage = 2,
    kTrailers = 3,
    kAbandoned = 4,
  };

  struct SlowDequeueResult {
    SlowKind kind = SlowKind::kWaiting;
    bool fast_trail = false;
    bool waker_armed = false;
    bool entered_waiting = false;
    bool need_drain_wakeup = false;
    uint32_t defer_bytes = 0;
    FastServerMd fast_init_md{};
    ServerMetadataHandle init_md;
    ServerMetadataHandle trailing_md;
    RawMsg msg;
  };

  template <typename ConsumeFn>
  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION SpscFastStatus
  TryPollFast0(bool init_pushed, ConsumeFn&& consume) {
    return TryPollFast0Base(init_pushed, std::forward<ConsumeFn>(consume));
  }

  template <typename ArmWakerFn>
  void TryDequeueSlow(ArmWakerFn&& arm_waker, bool& init_pushed,
                      SlowDequeueResult& out) {
    out = SlowDequeueResult{};
    if (GPR_UNLIKELY(spsc_state.load(std::memory_order_acquire) ==
                     kSpscWaiting)) {
      out.kind = SlowKind::kWaiting;
      return;
    }
    Waker drop_waker;
    {
      MutexLock lock(mu);
      const uint8_t cur_s = spsc_state.load(std::memory_order_acquire);
      if (GPR_UNLIKELY(cur_s == kSpscWaiting)) {
        out.kind = SlowKind::kWaiting;
        return;
      }
      if (DrainFast0UnderLock(cur_s, out.msg, out.defer_bytes, drop_waker)) {
        out.kind = SlowKind::kMessage;
        return;
      }
      if (GPR_UNLIKELY(abandoned != 0)) {
        if (!waker.is_unwakeable()) drop_waker = std::move(waker);
        out.kind = SlowKind::kAbandoned;
      } else if (GPR_UNLIKELY(!init_pushed && (pump_flags & kHasInitMd) != 0)) {
        out.kind = SlowKind::kInitMd;
        out.fast_init_md = fast_init_md;
        fast_init_md = FastServerMd{};
        out.init_md = std::move(pump_init_md);
        pump_flags &= ~kHasInitMd;
        init_pushed = true;
      } else if (count > 0) {
        PopRingUnderLock(arm_waker, init_pushed, out.msg, out.defer_bytes,
                         out.waker_armed);
        out.kind = SlowKind::kMessage;
      } else if (GPR_UNLIKELY((pump_flags & kHasTrailers) != 0)) {
        out.kind = SlowKind::kTrailers;
        out.fast_trail = (pump_flags & kFastTrailOk) != 0;
        out.trailing_md = std::move(trailing_md);
        pump_flags &= ~(kHasTrailers | kFastTrailOk);
        if (!waker.is_unwakeable()) drop_waker = std::move(waker);
      } else {
        if (GPR_LIKELY(waker.is_unwakeable())) arm_waker();
        if (GPR_LIKELY(init_pushed)) {
          spsc_state.store(kSpscWaiting, std::memory_order_release);
          out.entered_waiting = true;
          out.need_drain_wakeup =
              (fc_wakeup_on_drain.load(std::memory_order_relaxed) != 0);
        }
        out.kind = SlowKind::kWaiting;
      }
    }
  }

  template <typename ArmWakerFn>
  bool TryPublishWaitingAfterSlowMsg(ArmWakerFn&& arm_waker, bool init_pushed,
                                     bool* out_need_drain_wakeup = nullptr) {
    return TryPublishWaitingAfterSlowMsgBase(
        std::forward<ArmWakerFn>(arm_waker), init_pushed,
        out_need_drain_wakeup);
  }
};
#if UINTPTR_MAX == UINT64_MAX && defined(GPR_ABSEIL_SYNC)
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
#endif
static_assert(offsetof(ClientCallCold, recv_bytes) == 64,
              "ClientCallCold CL0 must fit in a single 64-byte cache line");
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
#endif

struct alignas(64) ServerCallCold final : public StreamCallColdBase {
  static constexpr uint8_t kDoFin = 1u << 0;

  std::optional<ServerMetadataHandle> pending_trailers;

  PumpRefPtr<ServerCallCold> RefPump() {
    refs.fetch_add(1, std::memory_order_relaxed);
    return PumpRefPtr<ServerCallCold>(this);
  }

  void Unref() {
    if (refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      delete this;
    }
  }

  void OnTransportRelease() {
    CleanupCommonBeforeUnref();
    pending_trailers.reset();
    Unref();
  }

  void InitPumpBeforeSpawn(InlineRawMsgVec& msgs,
                           const char* hint) ABSL_NO_THREAD_SAFETY_ANALYSIS {
    PushInitMsgsLocked(msgs, hint);
  }

  Waker PushOne(RawMsg&& msg, uint32_t defer_bytes, bool fin) {
    return PushOneBase(std::move(msg), defer_bytes, fin ? kDoFin : 0);
  }

  Waker PushMany(InlineRawMsgVec& msgs, uint32_t defer_bytes, bool fin) {
    return PushManyBase(msgs, defer_bytes, fin ? kDoFin : 0);
  }

  Waker PushFinish() {
    MutexLock lock(mu);
    if (GPR_UNLIKELY(abandoned != 0)) return Waker();
    pump_flags |= kDoFin;
    return TakeWakerSlowLocked();
  }

  enum class SlowKind : uint8_t {
    kWaiting = 0,
    kMessage = 1,
    kFinish = 2,
    kAbandoned = 3,
  };

  struct SlowDequeueResult {
    SlowKind kind = SlowKind::kWaiting;
    bool waker_armed = false;
    bool entered_waiting = false;
    bool need_drain_wakeup = false;
    uint32_t defer_bytes = 0;
    RawMsg msg;
  };

  template <typename ConsumeFn>
  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION SpscFastStatus
  TryPollFast0(ConsumeFn&& consume) {
    return TryPollFast0Base(/*allow_fast0=*/true,
                            std::forward<ConsumeFn>(consume));
  }

  template <typename ArmWakerFn>
  void TryDequeueSlow(ArmWakerFn&& arm_waker, SlowDequeueResult& out) {
    out = SlowDequeueResult{};
    if (GPR_UNLIKELY(spsc_state.load(std::memory_order_acquire) ==
                     kSpscWaiting)) {
      out.kind = SlowKind::kWaiting;
      return;
    }
    Waker drop_waker;
    {
      MutexLock lock(mu);
      const uint8_t cur_s = spsc_state.load(std::memory_order_acquire);
      if (GPR_UNLIKELY(cur_s == kSpscWaiting)) {
        out.kind = SlowKind::kWaiting;
        return;
      }
      if (DrainFast0UnderLock(cur_s, out.msg, out.defer_bytes, drop_waker)) {
        out.kind = SlowKind::kMessage;
        return;
      }
      if (GPR_UNLIKELY(abandoned != 0)) {
        if (!waker.is_unwakeable()) drop_waker = std::move(waker);
        out.kind = SlowKind::kAbandoned;
      } else if (count > 0) {
        PopRingUnderLock(arm_waker, /*can_arm_fast=*/true, out.msg,
                         out.defer_bytes, out.waker_armed);
        out.kind = SlowKind::kMessage;
      } else if (GPR_UNLIKELY((pump_flags & kDoFin) != 0)) {
        out.kind = SlowKind::kFinish;
        pump_flags &= ~kDoFin;
        if (!waker.is_unwakeable()) drop_waker = std::move(waker);
      } else {
        if (GPR_LIKELY(waker.is_unwakeable())) arm_waker();
        spsc_state.store(kSpscWaiting, std::memory_order_release);
        out.entered_waiting = true;
        out.need_drain_wakeup =
            (fc_wakeup_on_drain.load(std::memory_order_relaxed) != 0);
        out.kind = SlowKind::kWaiting;
      }
    }
  }

  template <typename ArmWakerFn>
  bool TryPublishWaitingAfterSlowMsg(ArmWakerFn&& arm_waker,
                                     bool* out_need_drain_wakeup = nullptr) {
    return TryPublishWaitingAfterSlowMsgBase(
        std::forward<ArmWakerFn>(arm_waker), /*can_wait=*/true,
        out_need_drain_wakeup);
  }
};
#if UINTPTR_MAX == UINT64_MAX && defined(GPR_ABSEIL_SYNC)
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
#endif
static_assert(offsetof(ServerCallCold, recv_bytes) == 64,
              "ServerCallCold CL0 must fit in a single 64-byte cache line");
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
#endif

struct ClientCallState {
  uint32_t call_id = 0;
  bool ever_spawned_recv : 1;
  bool uses_fc_party : 1;
  bool trail_md_pushed : 1;
  bool closed : 1;
  bool fast_pump_ready : 1;
  bool is_stream_call : 1;
  bool has_call_tracer : 1;
  bool has_custom_max_recv : 1;
  uint16_t stream_in_flight = 0;
  std::optional<CallHandler> handler;
  ColdOwnerPtr<ClientCallCold> cold;

  ClientCallState()
      : ever_spawned_recv(false),
        uses_fc_party(false),
        trail_md_pushed(false),
        closed(false),
        fast_pump_ready(false),
        is_stream_call(false),
        has_call_tracer(false),
        has_custom_max_recv(false) {}
  ClientCallState(uint32_t cid, CallHandler h,
                  std::optional<ClientMetadataHandle> imd,
                  std::shared_ptr<SendGate> g, bool has_tracer = false,
                  bool custom_max_recv = false)
      : call_id(cid),
        ever_spawned_recv(false),
        uses_fc_party(false),
        trail_md_pushed(false),
        closed(false),
        fast_pump_ready(false),
        is_stream_call(false),
        has_call_tracer(has_tracer),
        has_custom_max_recv(custom_max_recv),
        handler(std::move(h)) {
    if (imd.has_value() || g != nullptr) {
      cold = ColdOwnerPtr<ClientCallCold>(new ClientCallCold());
      cold->init_md = std::move(imd);
      cold->gate = std::move(g);
    }
  }

  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION void InitUnaryInEmptySlot(
      uint32_t cid, CallHandler&& h, bool has_tracer = false,
      bool custom_max_recv = false) {
    call_id = cid;
    ever_spawned_recv = false;
    uses_fc_party = false;
    trail_md_pushed = false;
    closed = false;
    fast_pump_ready = false;
    is_stream_call = false;
    has_call_tracer = has_tracer;
    has_custom_max_recv = custom_max_recv;
    stream_in_flight = 0;
    handler.emplace(std::move(h));
  }

  void InitInEmptySlot(uint32_t cid, CallHandler h,
                       std::optional<ClientMetadataHandle> imd,
                       std::shared_ptr<SendGate> g, bool has_tracer = false,
                       bool custom_max_recv = false) {
    call_id = cid;
    ever_spawned_recv = false;
    uses_fc_party = false;
    trail_md_pushed = false;
    closed = false;
    fast_pump_ready = false;
    is_stream_call = false;
    has_call_tracer = has_tracer;
    has_custom_max_recv = custom_max_recv;
    stream_in_flight = 0;
    handler.emplace(std::move(h));
    if (GPR_UNLIKELY(imd.has_value() || g != nullptr)) {
      cold = ColdOwnerPtr<ClientCallCold>(new ClientCallCold());
      cold->init_md = std::move(imd);
      cold->gate = std::move(g);
    }
  }

  int32_t PendingDeliveryIdx() const {
    return cold != nullptr ? cold->pending_queue_idx : -1;
  }

  ClientCallCold& EnsureCold() {
    if (cold == nullptr) {
      cold = ColdOwnerPtr<ClientCallCold>(new ClientCallCold());
    }
    return *cold;
  }
};
#if UINTPTR_MAX == UINT64_MAX
static_assert(
    sizeof(ClientCallState) == 32,
    "ClientCallState must stay 32 bytes (8 KiB table, zero CL split)");
#endif

struct ServerCallState {
  CallInitiator initiator;
  ColdOwnerPtr<ServerCallCold> cold;
  uint32_t sid = 0;
  bool sent_init_md : 1;
  bool uses_fc_party : 1;
  bool finish_sends_called : 1;
  bool closed : 1;
  bool fast_pump_ready : 1;
  bool is_stream_call : 1;
  bool has_call_tracer : 1;
  uint16_t stream_pending_replies = 0;

  ServerCallState()
      : sent_init_md(false),
        uses_fc_party(false),
        finish_sends_called(false),
        closed(false),
        fast_pump_ready(false),
        is_stream_call(false),
        has_call_tracer(false) {}
  ServerCallState(uint32_t stream_id, CallInitiator init, int32_t start_idx,
                  bool finish_called, bool has_tracer = false)
      : initiator(std::move(init)),
        sid(stream_id),
        sent_init_md(false),
        uses_fc_party(false),
        finish_sends_called(finish_called),
        closed(false),
        fast_pump_ready(false),
        is_stream_call(false),
        has_call_tracer(has_tracer) {
    if (GPR_UNLIKELY(start_idx >= 0)) {
      cold = ColdOwnerPtr<ServerCallCold>(new ServerCallCold());
      cold->pending_queue_idx = start_idx;
    }
  }

  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION void InitUnaryInEmptySlot(
      uint32_t stream_id, CallInitiator&& init, bool has_tracer = false) {
    initiator = std::move(init);
    sid = stream_id;
    sent_init_md = false;
    uses_fc_party = false;
    finish_sends_called = true;
    closed = false;
    fast_pump_ready = false;
    is_stream_call = false;
    has_call_tracer = has_tracer;
    stream_pending_replies = 0;
  }

  void InitInEmptySlot(uint32_t stream_id, CallInitiator init,
                       int32_t start_idx, bool finish_called,
                       bool has_tracer = false) {
    initiator = std::move(init);
    sid = stream_id;
    sent_init_md = false;
    uses_fc_party = false;
    finish_sends_called = finish_called;
    closed = false;
    fast_pump_ready = false;
    is_stream_call = false;
    has_call_tracer = has_tracer;
    stream_pending_replies = 0;
    if (GPR_UNLIKELY(start_idx >= 0)) {
      cold = ColdOwnerPtr<ServerCallCold>(new ServerCallCold());
      cold->pending_queue_idx = start_idx;
    }
  }

  int32_t PendingStartIdx() const {
    return cold != nullptr ? cold->pending_queue_idx : -1;
  }

  ServerCallCold& EnsureCold() {
    if (cold == nullptr) {
      cold = ColdOwnerPtr<ServerCallCold>(new ServerCallCold());
    }
    return *cold;
  }
};
#if UINTPTR_MAX == UINT64_MAX
static_assert(sizeof(ServerCallState) == 24,
              "ServerCallState must stay 24 bytes (6 KiB table)");
#endif

// Direct-indexed 256-slot table for active server calls keyed by HTTP/2 stream
// ID (odd sequential IDs 1, 3, 5, ...), with flat_hash_map overflow fallback.
// Lazily allocated on first insert so client transports allocate 0 bytes.
// Direct storage (sid == 0 empty sentinel) avoids std::optional overhead.
class ServerCallTable {
 public:
  static constexpr size_t kSlots = 256;
  static constexpr size_t kMask = kSlots - 1;

  void InitSlots() {
    if (slots_ == nullptr) {
      slots_ = std::make_unique<std::array<ServerCallState, kSlots>>();
    }
  }

  ServerCallState* slots_ptr() {
    return slots_ != nullptr ? slots_->data() : nullptr;
  }

  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION void PrefetchWrite(uint32_t sid) const {
    if (GPR_LIKELY(slots_ != nullptr)) {
      H2RUST_PREFETCH_WRITE(&(*slots_)[Index(sid)]);
    }
  }

  ServerCallState* Find(uint32_t sid) {
    if (slots_ != nullptr && sid != 0) {
      ServerCallState& s = (*slots_)[Index(sid)];
      if (s.sid == sid) return &s;
    }
    if (!overflow_.empty()) {
      auto it = overflow_.find(sid);
      if (it != overflow_.end()) return &it->second;
    }
    return nullptr;
  }

  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION void EmplaceUnary(
      uint32_t sid, CallInitiator&& init, bool has_tracer = false) {
    if (GPR_LIKELY(slots_ != nullptr)) {
      ServerCallState& s = (*slots_)[Index(sid)];
      if (GPR_LIKELY(s.sid == 0)) {
        s.InitUnaryInEmptySlot(sid, std::move(init), has_tracer);
        ++count_;
        return;
      }
    }
    Emplace(sid, std::move(init), -1, /*finish_called=*/true, has_tracer);
  }

  H2RUST_NOINLINE ServerCallState& Emplace(uint32_t sid, CallInitiator init,
                                           int32_t start_idx,
                                           bool finish_called,
                                           bool has_tracer = false) {
    if (GPR_UNLIKELY(slots_ == nullptr)) {
      slots_ = std::make_unique<std::array<ServerCallState, kSlots>>();
    }
    ServerCallState& s = (*slots_)[Index(sid)];
    if (GPR_LIKELY(s.sid == 0)) {
      s.InitInEmptySlot(sid, std::move(init), start_idx, finish_called,
                        has_tracer);
      ++count_;
      return s;
    }
    if (s.sid == sid) {
      return s;
    }
    auto [it, inserted] = overflow_.try_emplace(
        sid, sid, std::move(init), start_idx, finish_called, has_tracer);
    if (inserted) ++count_;
    return it->second;
  }

  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION void MarkStream(ServerCallState& s) {
    if (GPR_UNLIKELY(!s.is_stream_call)) {
      s.is_stream_call = true;
      ++stream_calls_;
    }
  }

  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION void OnStreamMsgRecvd(
      ServerCallState& s, uint32_t count = 1) {
    if (GPR_UNLIKELY(!s.is_stream_call)) {
      s.is_stream_call = true;
      ++stream_calls_;
    }
    if (GPR_LIKELY(count > 0)) {
      if (s.stream_pending_replies == 0) ++active_stream_calls_;
      const uint32_t next = uint32_t{s.stream_pending_replies} + count;
      s.stream_pending_replies =
          static_cast<uint16_t>(next > UINT16_MAX ? UINT16_MAX : next);
    }
  }

  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION bool OnStreamMsgSent(
      ServerCallState& s, uint32_t count = 1) {
    bool became_idle = false;
    if (GPR_LIKELY(s.is_stream_call) && s.stream_pending_replies > 0 &&
        count > 0) {
      if (count >= s.stream_pending_replies) {
        s.stream_pending_replies = 0;
        --active_stream_calls_;
        became_idle = true;
      } else {
        s.stream_pending_replies =
            static_cast<uint16_t>(s.stream_pending_replies - count);
      }
    }
    return became_idle && ActiveWorkSize() == 0;
  }

  void Erase(uint32_t sid) {
    if (slots_ != nullptr && sid != 0) {
      ServerCallState& s = (*slots_)[Index(sid)];
      if (s.sid == sid) {
        ReleaseStreamAccounting(s);
        s.initiator = CallInitiator{};
        s.cold.reset();
        s.sid = 0;
        s.fast_pump_ready = false;
        --count_;
        return;
      }
    }
    if (!overflow_.empty()) {
      auto it = overflow_.find(sid);
      if (it != overflow_.end()) {
        ReleaseStreamAccounting(it->second);
        overflow_.erase(it);
        --count_;
      }
    }
  }

  void SetFastPumpReady(ServerCallState& s, bool ready) {
    if (s.fast_pump_ready != ready) {
      s.fast_pump_ready = ready;
      if (ready) {
        fast_pump_ready_count_.fetch_add(1, std::memory_order_relaxed);
      } else {
        fast_pump_ready_count_.fetch_sub(1, std::memory_order_relaxed);
      }
    }
  }
  bool HasFastPumpReady() const {
    return fast_pump_ready_count_.load(std::memory_order_relaxed) != 0;
  }
  const std::atomic<uint32_t>* fast_pump_ready_count_ptr() const {
    return &fast_pump_ready_count_;
  }
  void ClearFastPumpReadyCount() {
    fast_pump_ready_count_.store(0, std::memory_order_relaxed);
  }

  size_t size() const { return count_; }
  uint32_t StreamCalls() const { return stream_calls_; }
  size_t ActiveWorkSize() const {
    return (count_ - stream_calls_) + active_stream_calls_;
  }
  bool empty() const { return count_ == 0; }

  uint32_t FirstActiveSid() const {
    if (slots_ != nullptr) {
      for (const auto& s : *slots_) {
        if (s.sid != 0 && !s.closed) return s.sid;
      }
    }
    for (const auto& [sid, ss] : overflow_) {
      if (!ss.closed) return sid;
    }
    return 0;
  }

  template <typename Fn>
  void ForEach(Fn&& fn) {
    if (slots_ != nullptr) {
      for (auto& s : *slots_) {
        if (s.sid != 0) fn(s);
      }
    }
    for (auto& [_, ss] : overflow_) {
      fn(ss);
    }
  }

 private:
  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION void ReleaseStreamAccounting(
      ServerCallState& s) {
    if (GPR_UNLIKELY(s.fast_pump_ready)) {
      s.fast_pump_ready = false;
      fast_pump_ready_count_.fetch_sub(1, std::memory_order_relaxed);
    }
    if (GPR_UNLIKELY(s.is_stream_call)) {
      --stream_calls_;
      if (s.stream_pending_replies > 0) --active_stream_calls_;
      s.is_stream_call = false;
      s.stream_pending_replies = 0;
    }
  }
  static constexpr size_t Index(uint32_t sid) { return (sid >> 1) & kMask; }
  std::unique_ptr<std::array<ServerCallState, kSlots>> slots_;
  absl::flat_hash_map<uint32_t, ServerCallState> overflow_;
  size_t count_ = 0;
  uint32_t stream_calls_ = 0;
  uint32_t active_stream_calls_ = 0;
  std::atomic<uint32_t> fast_pump_ready_count_{0};
};

// Direct-indexed 256-slot client call table keyed directly by Rust `call_id`
// (`call_id == 0` empty sentinel, avoiding `std::optional` wrapper overhead).
// Because `SubmitClientStartBatch` synchronously obtains `call_id` under `mu_`,
// no client token or token_to_call_id side table is needed at all.
class ClientCallTable {
 public:
  static constexpr size_t kSlots = 256;
  static constexpr size_t kMask = kSlots - 1;

  struct TakenUnaryClient {
    std::optional<CallHandler> handler;
    ColdOwnerPtr<ClientCallCold> cold;
    bool ever_spawned_recv = false;
    bool has_call_tracer = false;
    bool has_custom_max_recv = false;
    bool found = false;
  };

  void InitSlots() {
    if (slots_ == nullptr) {
      slots_ = std::make_unique<std::array<ClientCallState, kSlots>>();
    }
  }

  ClientCallState* slots_ptr() {
    return slots_ != nullptr ? slots_->data() : nullptr;
  }

  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION void PrefetchWrite(
      uint32_t call_id) const {
    if (GPR_LIKELY(slots_ != nullptr)) {
      H2RUST_PREFETCH_WRITE(&(*slots_)[call_id & kMask]);
    }
  }

  ClientCallState* FindByCallId(uint32_t call_id) {
    if (slots_ != nullptr && call_id != 0) {
      ClientCallState& s = (*slots_)[call_id & kMask];
      if (s.call_id == call_id) return &s;
    }
    if (!overflow_.empty()) {
      auto it = overflow_.find(call_id);
      if (it != overflow_.end()) return &it->second;
    }
    return nullptr;
  }

  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION void EmplaceUnary(
      uint32_t call_id, CallHandler&& h, bool has_tracer = false,
      bool custom_max_recv = false) {
    if (GPR_LIKELY(slots_ != nullptr)) {
      ClientCallState& s = (*slots_)[call_id & kMask];
      if (GPR_LIKELY(s.call_id == 0)) {
        s.InitUnaryInEmptySlot(call_id, std::move(h), has_tracer,
                               custom_max_recv);
        ++count_;
        return;
      }
    }
    Emplace(call_id, call_id, std::move(h), std::nullopt, nullptr, has_tracer,
            custom_max_recv);
  }

  H2RUST_NOINLINE ClientCallState& Emplace(
      uint32_t call_id, uint32_t cid, CallHandler h,
      std::optional<ClientMetadataHandle> imd, std::shared_ptr<SendGate> g,
      bool has_tracer = false, bool custom_max_recv = false) {
    if (GPR_UNLIKELY(slots_ == nullptr)) {
      slots_ = std::make_unique<std::array<ClientCallState, kSlots>>();
    }
    ClientCallState& s = (*slots_)[call_id & kMask];
    if (GPR_LIKELY(s.call_id == 0)) {
      s.InitInEmptySlot(cid, std::move(h), std::move(imd), std::move(g),
                        has_tracer, custom_max_recv);
      ++count_;
      return s;
    }
    if (s.call_id == call_id) {
      return s;
    }
    auto [it, inserted] =
        overflow_.try_emplace(call_id, cid, std::move(h), std::move(imd),
                              std::move(g), has_tracer, custom_max_recv);
    if (inserted) ++count_;
    return it->second;
  }

  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION void MarkStream(ClientCallState& s) {
    if (GPR_UNLIKELY(!s.is_stream_call)) {
      s.is_stream_call = true;
      ++stream_calls_;
    }
  }

  // Returns true iff this send transitioned `s` from 0->1 in-flight and
  // every open call on the transport is now an in-flight stream call
  // (`active_stream_calls_ <= stream_calls_ <= count_`, so equality with
  // `count_` implies all calls are streams and zero idle client streams
  // remain).
  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION bool OnStreamMsgSent(
      ClientCallState& s, uint32_t count = 1) {
    if (GPR_UNLIKELY(!s.is_stream_call)) {
      s.is_stream_call = true;
      ++stream_calls_;
    }
    bool became_active = false;
    if (GPR_LIKELY(count > 0)) {
      if (s.stream_in_flight == 0) {
        ++active_stream_calls_;
        became_active = true;
      }
      const uint32_t next = uint32_t{s.stream_in_flight} + count;
      s.stream_in_flight =
          static_cast<uint16_t>(next > UINT16_MAX ? UINT16_MAX : next);
    }
    return became_active && active_stream_calls_ == count_;
  }

  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION void OnStreamMsgRecvd(
      ClientCallState& s, uint32_t count = 1) {
    if (GPR_LIKELY(s.is_stream_call) && s.stream_in_flight > 0 && count > 0) {
      if (count >= s.stream_in_flight) {
        s.stream_in_flight = 0;
        --active_stream_calls_;
      } else {
        s.stream_in_flight = static_cast<uint16_t>(s.stream_in_flight - count);
      }
    }
  }

  TakenUnaryClient TakeUnaryByCallId(uint32_t call_id) {
    TakenUnaryClient out;
    if (GPR_LIKELY(slots_ != nullptr && call_id != 0)) {
      ClientCallState& s = (*slots_)[call_id & kMask];
      if (GPR_LIKELY(s.call_id == call_id)) {
        ReleaseStreamAccounting(s);
        if (GPR_LIKELY(s.handler.has_value())) {
          out.handler.emplace(std::move(*s.handler));
          s.handler.reset();
        }
        out.cold = std::move(s.cold);
        out.ever_spawned_recv = s.ever_spawned_recv;
        out.has_call_tracer = s.has_call_tracer;
        out.has_custom_max_recv = s.has_custom_max_recv;
        out.found = true;
        s.call_id = 0;
        s.fast_pump_ready = false;
        --count_;
        return out;
      }
    }
    if (GPR_UNLIKELY(!overflow_.empty())) {
      auto it = overflow_.find(call_id);
      if (it != overflow_.end()) {
        ReleaseStreamAccounting(it->second);
        if (it->second.handler.has_value()) {
          out.handler.emplace(std::move(*it->second.handler));
        }
        out.cold = std::move(it->second.cold);
        out.ever_spawned_recv = it->second.ever_spawned_recv;
        out.has_call_tracer = it->second.has_call_tracer;
        out.has_custom_max_recv = it->second.has_custom_max_recv;
        out.found = true;
        overflow_.erase(it);
        --count_;
        return out;
      }
    }
    return out;
  }

  void EraseByCallId(uint32_t call_id) {
    if (slots_ != nullptr && call_id != 0) {
      ClientCallState& s = (*slots_)[call_id & kMask];
      if (s.call_id == call_id) {
        ReleaseStreamAccounting(s);
        s.handler.reset();
        s.cold.reset();
        s.call_id = 0;
        s.fast_pump_ready = false;
        --count_;
        return;
      }
    }
    if (!overflow_.empty()) {
      auto it = overflow_.find(call_id);
      if (it != overflow_.end()) {
        ReleaseStreamAccounting(it->second);
        overflow_.erase(it);
        --count_;
      }
    }
  }

  void SetFastPumpReady(ClientCallState& s, bool ready) {
    if (s.fast_pump_ready != ready) {
      s.fast_pump_ready = ready;
      if (ready) {
        fast_pump_ready_count_.fetch_add(1, std::memory_order_relaxed);
      } else {
        fast_pump_ready_count_.fetch_sub(1, std::memory_order_relaxed);
      }
    }
  }
  bool HasFastPumpReady() const {
    return fast_pump_ready_count_.load(std::memory_order_relaxed) != 0;
  }
  const std::atomic<uint32_t>* fast_pump_ready_count_ptr() const {
    return &fast_pump_ready_count_;
  }
  void ClearFastPumpReadyCount() {
    fast_pump_ready_count_.store(0, std::memory_order_relaxed);
  }

  size_t size() const { return count_; }
  uint32_t StreamCalls() const { return stream_calls_; }
  size_t ActiveWorkSize() const {
    return (count_ - stream_calls_) + active_stream_calls_;
  }
  bool empty() const { return count_ == 0; }

  uint32_t FirstActiveCallId() const {
    if (slots_ != nullptr) {
      for (const auto& s : *slots_) {
        if (s.call_id != 0 && !s.closed) return s.call_id;
      }
    }
    for (const auto& [cid, cs] : overflow_) {
      if (!cs.closed) return cid;
    }
    return 0;
  }

  template <typename Fn>
  void ForEach(Fn&& fn) {
    if (slots_ != nullptr) {
      for (auto& s : *slots_) {
        if (s.call_id != 0) fn(s);
      }
    }
    for (auto& [_, cs] : overflow_) {
      fn(cs);
    }
  }

 private:
  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION void ReleaseStreamAccounting(
      ClientCallState& s) {
    if (GPR_UNLIKELY(s.fast_pump_ready)) {
      s.fast_pump_ready = false;
      fast_pump_ready_count_.fetch_sub(1, std::memory_order_relaxed);
    }
    if (GPR_UNLIKELY(s.is_stream_call)) {
      --stream_calls_;
      if (s.stream_in_flight > 0) --active_stream_calls_;
      s.is_stream_call = false;
      s.stream_in_flight = 0;
    }
  }
  std::unique_ptr<std::array<ClientCallState, kSlots>> slots_;
  absl::flat_hash_map<uint32_t, ClientCallState> overflow_;
  size_t count_ = 0;
  uint32_t stream_calls_ = 0;
  uint32_t active_stream_calls_ = 0;
  std::atomic<uint32_t> fast_pump_ready_count_{0};
};

}  // namespace h2rust
}  // namespace grpc_core

#endif  // GRPC_SRC_CORE_EXT_TRANSPORT_H2RUST_COMPAT_H2RUST_CALL_STATE_H
