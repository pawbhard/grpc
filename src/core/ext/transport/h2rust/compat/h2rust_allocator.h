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

#ifndef GRPC_SRC_CORE_EXT_TRANSPORT_H2RUST_COMPAT_H2RUST_ALLOCATOR_H
#define GRPC_SRC_CORE_EXT_TRANSPORT_H2RUST_COMPAT_H2RUST_ALLOCATOR_H

#include <grpc/event_engine/internal/memory_allocator_impl.h>
#include <grpc/slice.h>
#include <grpc/slice_buffer.h>
#include <grpc/support/port_platform.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

#include "src/core/call/message.h"
#include "src/core/call/metadata.h"
#include "src/core/call/metadata_batch.h"
#include "src/core/ext/transport/h2rust/compat/h2rust_ffi.h"
#include "src/core/ext/transport/h2rust/compat/h2rust_platform.h"
#include "src/core/lib/resource_quota/arena.h"
#include "src/core/lib/resource_quota/resource_quota.h"
#include "src/core/lib/slice/slice.h"
#include "src/core/lib/slice/slice_buffer.h"
#include "src/core/util/debug_location.h"
#include "src/core/util/grpc_check.h"
#include "src/core/util/sync.h"
#include "absl/base/thread_annotations.h"
#include "absl/strings/string_view.h"

namespace grpc_core {
namespace h2rust {

using ::grpc_event_engine::experimental::MemoryAllocator;
using ::grpc_event_engine::experimental::MemoryRequest;

// Embedded grpc_slice_refcount placed directly in the 32-byte prefix of Rust's
// output Vec (bytes 0..16; bytes 24..32 hold the Vec capacity; bytes 32.. hold
// the 32-byte-aligned HTTP/2 wire bytes). Eliminates per-flush heap-allocated
// NewSliceRefcount and enables zero-alloc 2-buffer ping-pong recycling.
struct OutBufSliceRefcount : public grpc_slice_refcount {
  OutBufSliceRefcount() : grpc_slice_refcount(&Destroy) {}
  ~OutBufSliceRefcount() = default;
  static void Destroy(grpc_slice_refcount* rc) {
    h2rust_free_output_buf(static_cast<void*>(rc));
  }
};
static_assert(
    sizeof(OutBufSliceRefcount) <= 24,
    "OutBufSliceRefcount must fit inside Rust OUTBUF_PREFIX_LEN[0..24]");
static_assert(alignof(OutBufSliceRefcount) <= 8,
              "OutBufSliceRefcount must be <= 8-byte aligned");

H2RUST_COLD_NOINLINE inline grpc_slice WrapOutBufSliceUnalignedSlow(
    uint8_t* base, uint8_t* data, size_t len) {
  return grpc_slice_new_with_user_data(data, len, h2rust_free_output_buf, base);
}

GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION inline void WrapOutBufSliceInto(
    grpc_slice* dst, uint8_t* base, uint8_t* data, size_t len) {
  if (GPR_LIKELY((reinterpret_cast<uintptr_t>(base) &
                  (alignof(OutBufSliceRefcount) - 1)) == 0)) {
    dst->refcount = new (base) OutBufSliceRefcount();
    dst->data.refcounted.bytes = data;
    dst->data.refcounted.length = len;
    return;
  }
  *dst = WrapOutBufSliceUnalignedSlow(base, data, len);
}

H2RUST_COLD_NOINLINE inline void AddOutBufSliceSlow(grpc_slice_buffer* wsb,
                                                    uint8_t* base,
                                                    uint8_t* data, size_t len) {
  grpc_slice s;
  WrapOutBufSliceInto(&s, base, data, len);
  grpc_slice_buffer_add(wsb, s);
}

GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION inline grpc_slice WrapOutBufSlice(
    uint8_t* base, uint8_t* data, size_t len) {
  grpc_slice s;
  WrapOutBufSliceInto(&s, base, data, len);
  return s;
}

// Reusable 1 KiB refcounted write slice buffer per H2RustCore for small writes
// (24..1024 B, covering 100% of 64x16 streaming waves at ~224 B). Eliminates
// per-write 16 KiB Rust outbuf swaps (new_outbuf/free_output_raw),
// WrapOutBufSlice, grpc_slice_buffer_add, and 1 MiB L2/L3 churn across 64
// channels while remaining 100% safe if an Endpoint retains/moves slices.
struct alignas(64) SmallWriteSliceBuf : public grpc_slice_refcount {
  static constexpr size_t kCap = 1024;
  uint8_t data[kCap];
  SmallWriteSliceBuf() : grpc_slice_refcount(&Destroy) {}
  static void Destroy(grpc_slice_refcount* rc) {
    delete static_cast<SmallWriteSliceBuf*>(rc);
  }
};

// Split-cache-line CAS credit-batching wrapper over ResourceQuota
// MemoryAllocator for per-RPC server Call Arenas: starts with a small 16 KiB
// chunk (bounding light-connection hoarding) and doubles up to 256 KiB under
// sustained QPS, caps ReleaseSlow() credits at the current chunk size so burst
// frees never leak quota, and retains `inner_` until destruction so concurrent
// or post-Shutdown Release() calls never violate ~GrpcMemoryAllocatorImpl().
class BatchedQuotaMemoryAllocatorImpl final
    : public ::grpc_event_engine::experimental::internal::MemoryAllocatorImpl {
 public:
  static constexpr size_t kInitialChunkBytes = 16 * 1024;
  static constexpr size_t kChunkBytes = 256 * 1024;
  static constexpr size_t kHighWaterBytes = 512 * 1024;

  explicit BatchedQuotaMemoryAllocatorImpl(MemoryAllocator inner)
      : inner_(std::move(inner)) {}

  ~BatchedQuotaMemoryAllocatorImpl() override {
    Shutdown();
    MutexLock lock(mu_);
    const int64_t rem =
        reserve_credits_.exchange(0, std::memory_order_relaxed) +
        released_bytes_.exchange(0, std::memory_order_relaxed);
    if (rem > 0 && inner_.IsValid()) {
      inner_.Release(static_cast<size_t>(rem));
    }
  }

  size_t Reserve(MemoryRequest request) override {
    const size_t min_req = request.min();
    if (GPR_UNLIKELY(min_req == 0 ||
                     min_req > static_cast<size_t>(INT64_MAX))) {
      return 0;
    }
    const int64_t need = static_cast<int64_t>(min_req);
    int64_t cur = reserve_credits_.load(std::memory_order_relaxed);
    while (cur >= need) {
      if (GPR_LIKELY(reserve_credits_.compare_exchange_weak(
              cur, cur - need, std::memory_order_relaxed,
              std::memory_order_relaxed))) {
        return min_req;
      }
    }
    return ReserveSlow(need);
  }

  grpc_slice MakeSlice(MemoryRequest request) override {
    MutexLock lock(mu_);
    if (GPR_UNLIKELY(shutdown_ || !inner_.IsValid())) {
      return grpc_slice_malloc(request.min());
    }
    return inner_.MakeSlice(request);
  }

  void Release(size_t n) override {
    if (GPR_UNLIKELY(n == 0 || n > static_cast<size_t>(INT64_MAX))) return;
    if (GPR_UNLIKELY(shutdown_atomic_.load(std::memory_order_acquire))) {
      ReleaseAfterShutdown(n);
      return;
    }
    // Seq-cst Dekker pair with Shutdown(): either Shutdown()'s seq_cst
    // exchange(0) observes `n`, or our seq_cst load of `shutdown_atomic_`
    // observes `true` and forwards to ReleaseSlow() / inner_.
    const int64_t after = released_bytes_.fetch_add(static_cast<int64_t>(n),
                                                    std::memory_order_seq_cst) +
                          static_cast<int64_t>(n);
    if (GPR_UNLIKELY(after >=
                         high_water_bytes_.load(std::memory_order_relaxed) ||
                     shutdown_atomic_.load(std::memory_order_seq_cst))) {
      ReleaseSlow();
    }
  }

  size_t FlushCredits() {
    MutexLock lock(mu_);
    if (shutdown_ || !inner_.IsValid()) return 0;
    chunk_bytes_ = kInitialChunkBytes;
    high_water_bytes_.store(static_cast<int64_t>(kInitialChunkBytes * 2),
                            std::memory_order_relaxed);
    const int64_t rem =
        reserve_credits_.exchange(0, std::memory_order_relaxed) +
        released_bytes_.exchange(0, std::memory_order_relaxed);
    if (rem > 0) {
      inner_.Release(static_cast<size_t>(rem));
      return static_cast<size_t>(rem);
    }
    return 0;
  }

  void Shutdown() override {
    MutexLock lock(mu_);
    if (shutdown_) return;
    shutdown_ = true;
    shutdown_atomic_.store(true, std::memory_order_seq_cst);
    const int64_t rem =
        reserve_credits_.exchange(0, std::memory_order_relaxed) +
        released_bytes_.exchange(0, std::memory_order_seq_cst);
    if (rem > 0 && inner_.IsValid()) {
      inner_.Release(static_cast<size_t>(rem));
    }
  }

 private:
  GPR_ATTRIBUTE_NOINLINE size_t ReserveSlow(int64_t need) {
    MutexLock lock(mu_);
    if (shutdown_ || !inner_.IsValid()) return 0;
    const int64_t reclaimed =
        released_bytes_.exchange(0, std::memory_order_relaxed);
    if (reclaimed > 0) {
      if (reclaimed >= need) {
        const int64_t leftover = reclaimed - need;
        if (leftover > 0) {
          const int64_t cap = static_cast<int64_t>(chunk_bytes_);
          const int64_t avail =
              reserve_credits_.load(std::memory_order_relaxed);
          const int64_t room = avail < cap ? (cap - avail) : 0;
          const int64_t keep = std::min(leftover, room);
          if (keep > 0) {
            reserve_credits_.fetch_add(keep, std::memory_order_relaxed);
          }
          if (leftover > keep) {
            inner_.Release(static_cast<size_t>(leftover - keep));
          }
        }
        return static_cast<size_t>(need);
      }
      const int64_t cap = static_cast<int64_t>(chunk_bytes_);
      const int64_t avail = reserve_credits_.load(std::memory_order_relaxed);
      const int64_t room = avail < cap ? (cap - avail) : 0;
      const int64_t keep = std::min(reclaimed, room);
      if (keep > 0) {
        reserve_credits_.fetch_add(keep, std::memory_order_relaxed);
      }
      if (reclaimed > keep) {
        inner_.Release(static_cast<size_t>(reclaimed - keep));
      }
    }
    int64_t cur = reserve_credits_.load(std::memory_order_relaxed);
    while (cur >= need) {
      if (reserve_credits_.compare_exchange_weak(cur, cur - need,
                                                 std::memory_order_relaxed,
                                                 std::memory_order_relaxed)) {
        return static_cast<size_t>(need);
      }
    }
    const size_t max_req = std::max(chunk_bytes_, static_cast<size_t>(need));
    const size_t got =
        inner_.Reserve(MemoryRequest(static_cast<size_t>(need), max_req));
    if (GPR_UNLIKELY(got < static_cast<size_t>(need))) {
      if (got > 0) {
        inner_.Release(got);
      }
      return 0;
    }
    if (got > static_cast<size_t>(need)) {
      reserve_credits_.fetch_add(static_cast<int64_t>(got) - need,
                                 std::memory_order_relaxed);
    }
    if (chunk_bytes_ < kChunkBytes) {
      chunk_bytes_ = std::min(chunk_bytes_ * 2, kChunkBytes);
      high_water_bytes_.store(static_cast<int64_t>(chunk_bytes_ * 2),
                              std::memory_order_relaxed);
    }
    return static_cast<size_t>(need);
  }

  GPR_ATTRIBUTE_NOINLINE void ReleaseSlow() {
    MutexLock lock(mu_);
    const int64_t cur = released_bytes_.exchange(0, std::memory_order_relaxed);
    if (cur <= 0) return;
    if (shutdown_) {
      if (inner_.IsValid()) {
        inner_.Release(static_cast<size_t>(cur));
      }
      return;
    }
    const int64_t cap = static_cast<int64_t>(chunk_bytes_);
    const int64_t avail = reserve_credits_.load(std::memory_order_relaxed);
    const int64_t room = avail < cap ? (cap - avail) : 0;
    const int64_t keep = std::min(cur, room);
    if (keep > 0) {
      reserve_credits_.fetch_add(keep, std::memory_order_relaxed);
    }
    if (cur > keep && inner_.IsValid()) {
      inner_.Release(static_cast<size_t>(cur - keep));
    }
  }

  GPR_ATTRIBUTE_NOINLINE void ReleaseAfterShutdown(size_t n) {
    MutexLock lock(mu_);
    const int64_t residual =
        released_bytes_.exchange(0, std::memory_order_relaxed);
    const size_t total =
        n + (residual > 0 ? static_cast<size_t>(residual) : size_t{0});
    if (total > 0 && inner_.IsValid()) {
      inner_.Release(total);
    }
  }

  alignas(64) std::atomic<int64_t> reserve_credits_{0};
  alignas(64) std::atomic<int64_t> released_bytes_{0};
  std::atomic<int64_t> high_water_bytes_{
      static_cast<int64_t>(kInitialChunkBytes * 2)};
  std::atomic<bool> shutdown_atomic_{false};
  alignas(64) Mutex mu_;
  MemoryAllocator inner_ ABSL_GUARDED_BY(mu_);
  size_t chunk_bytes_ ABSL_GUARDED_BY(mu_) = kInitialChunkBytes;
  bool shutdown_ ABSL_GUARDED_BY(mu_) = false;
};

// Zero-atomic, false-sharing-free server Call ArenaFactory: isolates
// read-mostly `size_estimate_` onto its own 64 B cache line away from
// `RefCounted::refs_` and uses a thread-local sample counter in `FinalizeArena`
// (zero atomic RMWs on the hot path; ignores unused pre-allocated spare arenas
// on transport close).
class H2RustServerArenaFactory final : public ArenaFactory {
 public:
  H2RustServerArenaFactory(MemoryAllocator inner, size_t initial_size)
      : H2RustServerArenaFactory(
            std::make_shared<BatchedQuotaMemoryAllocatorImpl>(std::move(inner)),
            initial_size) {}

  size_t FlushCredits() {
    if (batched_allocator_ != nullptr) {
      return batched_allocator_->FlushCredits();
    }
    return 0;
  }

  RefCountedPtr<Arena> MakeArena() override {
    return Arena::Create(size_estimate_.load(std::memory_order_relaxed), Ref());
  }

  void FinalizeArena(Arena* arena) override {
    const size_t used = arena->TotalUsedBytes();
    const size_t cur = size_estimate_.load(std::memory_order_relaxed);
    if (GPR_UNLIKELY(used > cur)) {
      size_estimate_.store(RoundUp(used), std::memory_order_relaxed);
      return;
    }
    static thread_local uint32_t tls_sample_counter = 0;
    if (GPR_UNLIKELY((++tls_sample_counter & 255) == 0 && used >= 2048)) {
      const size_t target = RoundUp(used);
      if (target < cur) {
        size_estimate_.store(RoundUp((3 * cur + target) / 4),
                             std::memory_order_relaxed);
      }
    }
  }

 private:
  H2RustServerArenaFactory(
      std::shared_ptr<BatchedQuotaMemoryAllocatorImpl> batched,
      size_t initial_size)
      : ArenaFactory(MemoryAllocator(batched)),
        batched_allocator_(std::move(batched)),
        size_estimate_(RoundUp(initial_size)) {}

  static constexpr size_t kRoundUp = 256;
  static constexpr size_t RoundUp(size_t n) {
    return (n + 2 * kRoundUp) & ~(kRoundUp - 1);
  }

  std::shared_ptr<BatchedQuotaMemoryAllocatorImpl> batched_allocator_;
  alignas(64) std::atomic<size_t> size_estimate_;
};

// Stack-backed scatter-gather slice list (zero heap allocation up to 16
// slices).
struct SliceVec {
  static constexpr size_t kInlineCap = 16;
  H2RustSlice inline_buf[kInlineCap];
  size_t count = 0;
  std::vector<H2RustSlice> heap;

  void Push(const uint8_t* ptr, size_t len) {
    if (len == 0) return;
    if (heap.empty()) {
      if (count < kInlineCap) {
        inline_buf[count++] = H2RustSlice{ptr, len};
        return;
      }
      heap.assign(inline_buf, inline_buf + count);
    }
    heap.push_back(H2RustSlice{ptr, len});
    ++count;
  }

  void PushSliceBuffer(const SliceBuffer& sb) {
    const size_t n = sb.Count();
    for (size_t i = 0; i < n; ++i) {
      const Slice& s = sb[i];
      Push(s.data(), s.size());
    }
  }

  const H2RustSlice* data() const {
    return heap.empty() ? inline_buf : heap.data();
  }
  size_t size() const { return count; }
};

// Lightweight 24-byte vector whose reallocation/growth path is strictly
// out-of-line so hot read-loop handlers (`HandleUnaryRequestOnReadLoopLocked` /
// `HandleUnaryResponseOnReadLoopLocked`) never inline `std::vector` growth,
// element move/destroy loops, or exception unwind tables.
template <typename T>
class NoInlineGrowVec {
 public:
  static_assert(alignof(T) <= __STDCPP_DEFAULT_NEW_ALIGNMENT__,
                "NoInlineGrowVec assumes default new alignment");
  NoInlineGrowVec() = default;
  NoInlineGrowVec(const NoInlineGrowVec&) = delete;
  NoInlineGrowVec& operator=(const NoInlineGrowVec&) = delete;
  NoInlineGrowVec(NoInlineGrowVec&&) = delete;
  NoInlineGrowVec& operator=(NoInlineGrowVec&&) = delete;

  ~NoInlineGrowVec() {
    clear();
    if (data_ != nullptr) ::operator delete(data_);
  }

  GPR_ATTRIBUTE_NOINLINE void reserve(size_t new_cap) {
    if (new_cap <= cap_) return;
    T* next = static_cast<T*>(::operator new(new_cap * sizeof(T)));
    for (size_t i = 0; i < size_; ++i) {
      new (next + i) T(std::move(data_[i]));
      data_[i].~T();
    }
    if (data_ != nullptr) ::operator delete(data_);
    data_ = next;
    cap_ = new_cap;
  }

  GPR_ATTRIBUTE_NOINLINE void Grow() { reserve(cap_ == 0 ? 64 : cap_ * 2); }

  template <typename... Args>
  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION T& emplace_back(Args&&... args) {
    if (GPR_UNLIKELY(size_ == cap_)) Grow();
    T* slot = data_ + size_;
    new (slot) T(std::forward<Args>(args)...);
    ++size_;
    return *slot;
  }

  void clear() noexcept {
    T* p = data_;
    const size_t n = size_;
    size_ = 0;
    for (size_t i = 0; i < n; ++i) {
      p[i].~T();
    }
  }

  // Drops count without running element destructors; caller guarantees all
  // elements are in an already-consumed trivially-droppable state (e.g.,
  // PendingPumpWake after Waker::Wakeup() reset every Waker to Unwakeable).
  void clear_woken() noexcept { size_ = 0; }

  void swap(NoInlineGrowVec& o) noexcept {
    std::swap(data_, o.data_);
    std::swap(size_, o.size_);
    std::swap(cap_, o.cap_);
  }

  bool empty() const noexcept { return size_ == 0; }
  size_t size() const noexcept { return size_; }
  T& operator[](size_t i) noexcept { return data_[i]; }
  const T& operator[](size_t i) const noexcept { return data_[i]; }
  T* begin() noexcept { return data_; }
  T* end() noexcept { return data_ + size_; }
  const T* begin() const noexcept { return data_; }
  const T* end() const noexcept { return data_ + size_; }

 private:
  T* data_ = nullptr;
  size_t size_ = 0;
  size_t cap_ = 0;
};

// Zero-allocation message batch for 0 or 1 messages (unary RPC fast path),
// falling back to std::vector for multi-message streaming batches.
struct MsgBatch {
  MessageHandle first;
  std::vector<MessageHandle> rest;

  void Push(MessageHandle msg) {
    if (first == nullptr) {
      first = std::move(msg);
    } else {
      rest.push_back(std::move(msg));
    }
  }

  bool empty() const { return first == nullptr; }
  size_t size() const { return first == nullptr ? 0 : 1 + rest.size(); }

  void Clear() {
    first.reset();
    if (!rest.empty()) rest.clear();
  }

  template <typename Fn>
  void ForEach(Fn&& fn) const ABSL_NO_THREAD_SAFETY_ANALYSIS {
    if (first != nullptr) {
      fn(first);
      for (const auto& m : rest) {
        fn(m);
      }
    }
  }
};

GPR_ATTRIBUTE_NOINLINE inline void CrashLpmLengthOverflow(size_t len) {
  GRPC_CHECK_LE(len, size_t{UINT32_MAX});
}

inline void FillLpmHeader(const MessageHandle& msg, uint8_t hdr[5]) {
  const SliceBuffer* payload = msg->payload();
  const size_t len64 = payload->Length();
  if (GPR_UNLIKELY(len64 > size_t{UINT32_MAX})) {
    CrashLpmLengthOverflow(len64);
  }
  const uint32_t len = static_cast<uint32_t>(len64);
  hdr[0] = (msg->flags() & GRPC_WRITE_INTERNAL_COMPRESS) != 0 ? 1 : 0;
  hdr[1] = static_cast<uint8_t>((len >> 24) & 0xff);
  hdr[2] = static_cast<uint8_t>((len >> 16) & 0xff);
  hdr[3] = static_cast<uint8_t>((len >> 8) & 0xff);
  hdr[4] = static_cast<uint8_t>(len & 0xff);
}

// Inline bounds-safe copy for small payloads (<= 24 B): zero `call memcpy@plt`
// and zero reads past `[src, src + len)`.
GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION inline void CopySmallBounded(
    uint8_t* dst, const uint8_t* src, size_t len) noexcept {
  if (GPR_LIKELY(len <= 8)) {
    if (len >= 4) {
      std::memcpy(dst, src, 4);
      std::memcpy(dst + len - 4, src + len - 4, 4);
    } else if (len >= 2) {
      std::memcpy(dst, src, 2);
      dst[len - 1] = src[len - 1];
    } else if (len == 1) {
      dst[0] = src[0];
    }
    return;
  }
  if (len <= 16) {
    std::memcpy(dst, src, 8);
    std::memcpy(dst + len - 8, src + len - 8, 8);
    return;
  }
  std::memcpy(dst, src, 16);
  std::memcpy(dst + len - 8, src + len - 8, 8);
}

inline Slice MakeInlinedSlice(const uint8_t* data, size_t len) {
  grpc_slice s;
  s.refcount = nullptr;
  s.data.inlined.length = static_cast<uint8_t>(len);
  if (len > 0) CopySmallBounded(s.data.inlined.bytes, data, len);
  return Slice(s);
}

inline bool PtrInSlice(const grpc_slice* backing, const uint8_t* ptr,
                       size_t len) {
  if (backing == nullptr || ptr == nullptr) return false;
  const uintptr_t base =
      reinterpret_cast<uintptr_t>(GRPC_SLICE_START_PTR(*backing));
  const size_t blen = GRPC_SLICE_LENGTH(*backing);
  const uintptr_t p = reinterpret_cast<uintptr_t>(ptr);
  return p >= base && (p - base) <= blen && len <= blen - (p - base);
}

// Allocates a Metadata object directly inside the Call's own contiguous Arena
// (zero heap malloc, zero cross-arena glibc free lock; destroyed automatically
// when the Call Arena finishes). Falls back to Arena::MakePooled if arena is
// null. Safe for ClientMetadata and ServerMetadata (Call V3 never releases or
// requires has_freelist() on metadata handles, and ClientCall/ServerCall hold
// RefCountedPtr<Arena> in base class Call past all metadata member dtors).
template <typename T>
struct ArenaDefaultInitMd {
  ArenaDefaultInitMd() {}
  T md;
};

template <typename T>
inline Arena::PoolPtr<T> MakeArenaMetadata(Arena* arena) {
  if (GPR_LIKELY(arena != nullptr)) {
    return Arena::PoolPtr<T>(&arena->ManagedNew<ArenaDefaultInitMd<T>>()->md,
                             Arena::PooledDeleter(nullptr));
  }
  return Arena::MakePooledForOverwrite<T>();
}

// High bit disjoint from all public and internal GRPC_WRITE_* flags.
// When set in `RawMsg::flags`, `RawMsg::payload` carries a pre-materialized
// `Message*` (with non-null `PreMaterializedRefcountSentinel()` so `~RawMsg()`
// and move-assignment need zero extra branch on small RPCs).
constexpr uint32_t kRawMsgPreMaterializedFlag = 0x20000000u;
static_assert((kRawMsgPreMaterializedFlag &
               (GRPC_WRITE_USED_MASK | GRPC_WRITE_INTERNAL_USED_MASK)) == 0,
              "kRawMsgPreMaterializedFlag overlaps GRPC_WRITE_* flags");

inline grpc_slice_refcount* PreMaterializedRefcountSentinel() {
  static uint8_t tag = 0;
  return reinterpret_cast<grpc_slice_refcount*>(&tag);
}

// Deferred inbound message parsed under `mu_` without heap-allocating
// `Message` while the transport lock is held; stores raw `grpc_slice` directly
// so <=23 B payloads write straight into `payload.data.inlined.bytes` on the
// heap (zero stack-local `grpc_slice` canary, zero out-of-line call, zero
// `Slice::~Slice()` overhead for empty/inlined payloads).
struct RawMsg {
  grpc_slice payload;
  uint32_t flags = 0;
  uint32_t payload_len = 0;

  GPR_ATTRIBUTE_NOINLINE static void UnrefSliceCold(const grpc_slice& s) {
    if (GPR_UNLIKELY(s.refcount == PreMaterializedRefcountSentinel())) {
      Message* p = nullptr;
      std::memcpy(&p, s.data.inlined.bytes, sizeof(p));
      delete p;
      return;
    }
    CSliceUnref(s);
  }

  GPR_ATTRIBUTE_NOINLINE MessageHandle MaterializePrebuiltCold() {
    Message* p = nullptr;
    std::memcpy(&p, payload.data.inlined.bytes, sizeof(p));
    payload.refcount = nullptr;
    payload.data.inlined.length = 0;
    flags &= ~kRawMsgPreMaterializedFlag;
    payload_len = 0;
    return MessageHandle(p);
  }

  RawMsg() noexcept {
    payload.refcount = nullptr;
    payload.data.inlined.length = 0;
  }

  RawMsg(const RawMsg&) = delete;
  RawMsg& operator=(const RawMsg&) = delete;

  RawMsg(RawMsg&& o) noexcept
      : payload(o.payload), flags(o.flags), payload_len(o.payload_len) {
    o.payload.refcount = nullptr;
    o.payload.data.inlined.length = 0;
    o.flags = 0;
    o.payload_len = 0;
  }

  RawMsg& operator=(RawMsg&& o) noexcept {
    if (this != &o) {
      if (GPR_UNLIKELY(payload.refcount != nullptr)) UnrefSliceCold(payload);
      payload = o.payload;
      flags = o.flags;
      payload_len = o.payload_len;
      o.payload.refcount = nullptr;
      o.payload.data.inlined.length = 0;
      o.flags = 0;
      o.payload_len = 0;
    }
    return *this;
  }

  ~RawMsg() {
    if (GPR_UNLIKELY(payload.refcount != nullptr)) UnrefSliceCold(payload);
  }

  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION MessageHandle Materialize() {
    if (GPR_UNLIKELY((flags & kRawMsgPreMaterializedFlag) != 0)) {
      return MaterializePrebuiltCold();
    }
    auto msg = Arena::MakePooledForOverwrite<Message>();
    if (GPR_UNLIKELY(flags != 0)) msg->mutable_flags() = flags;
    if (GPR_LIKELY(payload_len > 0)) {
      grpc_slice_buffer* sb = msg->payload()->c_slice_buffer();
      sb->slices[0] = payload;
      sb->count = 1;
      sb->length = payload_len;
      payload.refcount = nullptr;
      payload.data.inlined.length = 0;
    }
    return msg;
  }
};

// Stack-backed raw message list for LPM decoding (zero heap alloc for 0-1 msg,
// compact 56-byte layout so PendingClientDelivery / PendingServerStart stay
// L1-cache friendly).
struct InlineRawMsgVec {
  RawMsg first;
  std::unique_ptr<std::vector<RawMsg>> extra;
  uint32_t count = 0;

  bool empty() const { return count == 0; }
  size_t size() const { return count; }

  void push_back(RawMsg msg) {
    if (count == 0) {
      first = std::move(msg);
      count = 1;
      return;
    }
    if (extra == nullptr) {
      extra = std::make_unique<std::vector<RawMsg>>();
      extra->reserve(4);
    }
    extra->push_back(std::move(msg));
    ++count;
  }

  void append_from(InlineRawMsgVec& src) {
    if (src.count == 0) return;
    push_back(std::move(src.first));
    if (src.extra != nullptr) {
      for (auto& m : *src.extra) {
        push_back(std::move(m));
      }
      src.extra->clear();
    }
    src.count = 0;
  }

  RawMsg& operator[](size_t i) { return i == 0 ? first : (*extra)[i - 1]; }
  const RawMsg& operator[](size_t i) const {
    return i == 0 ? first : (*extra)[i - 1];
  }
  RawMsg& back() { return (*this)[count - 1]; }
  const RawMsg& back() const { return (*this)[count - 1]; }
};

// Compact value representation of steady-state indexed server metadata so
// `HandleDataOrHeaderEventLocked` avoids metadata work under `mu_` and
// `ClientUnaryDelivery` materializes directly into the Call's Arena.
struct FastServerMd {
  enum class Kind : uint8_t { kNone = 0, kInitOk = 1, kTrailOk = 2 };
  Kind kind = Kind::kNone;
  std::optional<CompressionAlgorithmSet> accept_encoding;
};

// Populates all validated HTTP/2 response metadata fields uniformly with the
// slow HPACK decode path (`:status: 200`, `content-type: application/grpc`,
// and `GrpcStatusFromWire`) so filters, interceptors, and tracers observe
// identical Call v3 metadata regardless of cache hit/miss.
inline void FillFastServerInitMd(ServerMetadata& md, const FastServerMd& fast,
                                 const Slice* peer_string) {
  md.Set(HttpStatusMetadata(), 200);
  md.Set(ContentTypeMetadata(), ContentTypeMetadata::kApplicationGrpc);
  if (fast.accept_encoding.has_value()) {
    md.Set(GrpcAcceptEncodingMetadata(), *fast.accept_encoding);
  }
  if (peer_string != nullptr) {
    md.Set(PeerString(), peer_string->Ref());
  }
}

inline void FillFastServerInitMdMovePeer(ServerMetadata& md,
                                         const FastServerMd& fast,
                                         Slice peer_string) {
  md.Set(HttpStatusMetadata(), 200);
  md.Set(ContentTypeMetadata(), ContentTypeMetadata::kApplicationGrpc);
  if (fast.accept_encoding.has_value()) {
    md.Set(GrpcAcceptEncodingMetadata(), *fast.accept_encoding);
  }
  md.Set(PeerString(), std::move(peer_string));
}

inline void FillFastServerInitMdStaticPeer(ServerMetadata& md,
                                           const FastServerMd& fast,
                                           const char* peer_ptr,
                                           uint16_t peer_len) {
  md.Set(HttpStatusMetadata(), 200);
  md.Set(ContentTypeMetadata(), ContentTypeMetadata::kApplicationGrpc);
  if (fast.accept_encoding.has_value()) {
    md.Set(GrpcAcceptEncodingMetadata(), *fast.accept_encoding);
  }
  md.Set(PeerString(), Slice::FromStaticBuffer(peer_ptr, peer_len));
}

inline void FillFastServerTrailOkMd(ServerMetadata& md) {
  md.Set(GrpcStatusMetadata(), GRPC_STATUS_OK);
  md.Set(GrpcStatusFromWire(), true);
}

inline ServerMetadataHandle MaterializeFastServerMd(Arena* arena,
                                                    const FastServerMd& fast,
                                                    const Slice* peer_string) {
  auto md = MakeArenaMetadata<ServerMetadata>(arena);
  if (fast.kind == FastServerMd::Kind::kInitOk) {
    FillFastServerInitMd(*md, fast, peer_string);
  } else {
    FillFastServerTrailOkMd(*md);
  }
  return md;
}

inline ServerMetadataHandle MaterializeFastServerInitMd(
    Arena* arena, const FastServerMd& fast, Slice peer_string) {
  auto md = MakeArenaMetadata<ServerMetadata>(arena);
  FillFastServerInitMdMovePeer(*md, fast, std::move(peer_string));
  return md;
}

enum class LpmStatus : uint8_t {
  kOk = 0,
  kBadFraming = 1,
  kTooLarge = 2,
};

// Incremental 5-byte gRPC Length-Prefixed Message (LPM) deframer with:
// - deferred `RawMsg` output (zero `new Message` under `mu_` for single-chunk)
// - zero-refcount inlined slices for payloads <= GRPC_SLICE_INLINED_SIZE (23 B)
// - zero-copy refcounted `grpc_slice_sub` for larger payloads inside `backing`
// - lazy `grpc_slice_buffer` accumulation for multi-chunk messages (avoids
//   2 MiB `std::vector` mmap/memset/memmove/munmap on 1 MiB payloads)
class LpmDecoder {
 public:
  bool empty() const { return hdr_len_ == 0 && !in_msg_; }
  void Clear() {
    hdr_len_ = 0;
    in_msg_ = false;
    remaining_ = 0;
    msg_flags_ = 0;
    accum_.reset();
  }

  LpmStatus PushInto(const grpc_slice* backing, const uint8_t* data, size_t len,
                     InlineRawMsgVec& out,
                     uint32_t max_recv_msg_len = UINT32_MAX) {
    if (len == 0) return LpmStatus::kOk;
    const grpc_slice* zero_copy =
        PtrInSlice(backing, data, len) ? backing : nullptr;
    const size_t backing_base =
        zero_copy != nullptr
            ? static_cast<size_t>(data - GRPC_SLICE_START_PTR(*zero_copy))
            : 0;
    size_t offset = 0;
    while (offset < len) {
      if (GPR_LIKELY(hdr_len_ == 0 && !in_msg_)) {
        while (len - offset >= kGrpcLpmHeaderSize) {
          const uint8_t compressed = data[offset];
          if (GPR_UNLIKELY(compressed > 1)) {
            Clear();
            return LpmStatus::kBadFraming;
          }
          const uint32_t msg_len =
              (static_cast<uint32_t>(data[offset + 1]) << 24) |
              (static_cast<uint32_t>(data[offset + 2]) << 16) |
              (static_cast<uint32_t>(data[offset + 3]) << 8) |
              static_cast<uint32_t>(data[offset + 4]);
          if (len - offset - kGrpcLpmHeaderSize < msg_len) {
            if (GPR_UNLIKELY(msg_len > max_recv_msg_len)) {
              Clear();
              return LpmStatus::kTooLarge;
            }
            msg_flags_ = compressed != 0 ? GRPC_WRITE_INTERNAL_COMPRESS : 0;
            remaining_ = msg_len;
            in_msg_ = true;
            offset += kGrpcLpmHeaderSize;
            break;
          }
          RawMsg raw;
          raw.flags = compressed != 0 ? GRPC_WRITE_INTERNAL_COMPRESS : 0;
          raw.payload_len = msg_len;
          if (msg_len > 0) {
            if (msg_len <= GRPC_SLICE_INLINED_SIZE) {
              raw.payload.refcount = nullptr;
              raw.payload.data.inlined.length = static_cast<uint8_t>(msg_len);
              std::memcpy(raw.payload.data.inlined.bytes,
                          data + offset + kGrpcLpmHeaderSize, msg_len);
            } else if (zero_copy != nullptr) {
              const size_t sub_begin =
                  backing_base + offset + kGrpcLpmHeaderSize;
              raw.payload =
                  grpc_slice_sub(*zero_copy, sub_begin, sub_begin + msg_len);
            } else {
              raw.payload = grpc_slice_from_copied_buffer(
                  reinterpret_cast<const char*>(data + offset +
                                                kGrpcLpmHeaderSize),
                  msg_len);
            }
          }
          out.push_back(std::move(raw));
          offset += kGrpcLpmHeaderSize + msg_len;
        }
        if (!in_msg_) {
          if (offset < len) {
            const size_t rem = len - offset;
            std::memcpy(hdr_, data + offset, rem);
            hdr_len_ = static_cast<uint8_t>(rem);
          }
          return LpmStatus::kOk;
        }
      } else if (hdr_len_ > 0) {
        const size_t take =
            std::min<size_t>(kGrpcLpmHeaderSize - hdr_len_, len - offset);
        std::memcpy(hdr_ + hdr_len_, data + offset, take);
        hdr_len_ += static_cast<uint8_t>(take);
        offset += take;
        if (hdr_len_ < kGrpcLpmHeaderSize) return LpmStatus::kOk;
        const uint8_t compressed = hdr_[0];
        if (GPR_UNLIKELY(compressed > 1)) {
          Clear();
          return LpmStatus::kBadFraming;
        }
        const uint32_t msg_len = (static_cast<uint32_t>(hdr_[1]) << 24) |
                                 (static_cast<uint32_t>(hdr_[2]) << 16) |
                                 (static_cast<uint32_t>(hdr_[3]) << 8) |
                                 static_cast<uint32_t>(hdr_[4]);
        hdr_len_ = 0;
        const uint32_t flags =
            compressed != 0 ? GRPC_WRITE_INTERNAL_COMPRESS : 0;
        if (msg_len == 0) {
          RawMsg raw;
          raw.flags = flags;
          raw.payload_len = 0;
          out.push_back(std::move(raw));
          continue;
        }
        if (GPR_UNLIKELY(msg_len > max_recv_msg_len &&
                         len - offset < msg_len)) {
          Clear();
          return LpmStatus::kTooLarge;
        }
        msg_flags_ = flags;
        remaining_ = msg_len;
        in_msg_ = true;
      }
      // `in_msg_` is true here: accumulate payload bytes without copying when
      // `data` lies inside `zero_copy`.
      const size_t take = std::min<size_t>(remaining_, len - offset);
      if (take > 0) {
        if (accum_ == nullptr) {
          accum_ = std::make_unique<AccumBuf>();
        }
        grpc_slice chunk;
        if (zero_copy != nullptr) {
          const size_t sub_begin = backing_base + offset;
          chunk = grpc_slice_sub(*zero_copy, sub_begin, sub_begin + take);
        } else {
          chunk = grpc_slice_from_copied_buffer(
              reinterpret_cast<const char*>(data + offset), take);
        }
        grpc_slice_buffer_add(&accum_->sb, chunk);
        remaining_ -= static_cast<uint32_t>(take);
        offset += take;
      }
      if (remaining_ == 0) {
        in_msg_ = false;
        MessageHandle msg = Arena::MakePooled<Message>();
        if (GPR_UNLIKELY(msg_flags_ != 0)) msg->mutable_flags() = msg_flags_;
        grpc_slice_buffer_swap(&accum_->sb, msg->payload()->c_slice_buffer());
        const uint32_t total_len =
            static_cast<uint32_t>(msg->payload()->Length());
        RawMsg raw;
        raw.flags = msg_flags_ | kRawMsgPreMaterializedFlag;
        raw.payload_len = total_len;
        raw.payload.refcount = PreMaterializedRefcountSentinel();
        Message* p = msg.release();
        std::memcpy(raw.payload.data.inlined.bytes, &p, sizeof(p));
        msg_flags_ = 0;
        out.push_back(std::move(raw));
      }
    }
    return LpmStatus::kOk;
  }

  uint32_t MinProgressSize() const {
    if (in_msg_) return remaining_;
    return hdr_len_ > 0 ? (kGrpcLpmHeaderSize - hdr_len_) : kGrpcLpmHeaderSize;
  }

 private:
  struct AccumBuf {
    grpc_slice_buffer sb;
    AccumBuf() { grpc_slice_buffer_init(&sb); }
    ~AccumBuf() { grpc_slice_buffer_destroy(&sb); }
  };

  uint8_t hdr_len_ = 0;
  bool in_msg_ = false;
  uint8_t hdr_[kGrpcLpmHeaderSize] = {};
  uint32_t remaining_ = 0;
  uint32_t msg_flags_ = 0;
  std::unique_ptr<AccumBuf> accum_;
};

H2RUST_NOINLINE inline LpmStatus ParseDirectRawMsgsSlow(
    const grpc_slice* backing, const uint8_t* data, size_t len,
    InlineRawMsgVec& out, uint32_t max_recv_msg_len) {
  LpmDecoder lpm;
  const LpmStatus st = lpm.PushInto(backing, data, len, out, max_recv_msg_len);
  if (st != LpmStatus::kOk) return st;
  return lpm.empty() ? LpmStatus::kOk : LpmStatus::kBadFraming;
}

// Out-of-line large (>23 B) payload materializer so cold `grpc_slice_sub` /
// `grpc_slice_from_copied_buffer` code stays out of hot read-loop handlers
// while <=23 B payloads write directly into `raw.payload.data.inlined.bytes`.
GPR_ATTRIBUTE_NOINLINE inline void PopulateLargeRawMsgPayload(
    const grpc_slice* backing, const uint8_t* data, size_t len,
    uint32_t msg_len, grpc_slice& out) {
  if (PtrInSlice(backing, data, len)) {
    const size_t pos = static_cast<size_t>((data + kGrpcLpmHeaderSize) -
                                           GRPC_SLICE_START_PTR(*backing));
    out = grpc_slice_sub(*backing, pos, pos + msg_len);
  } else {
    out = grpc_slice_from_copied_buffer(
        reinterpret_cast<const char*>(data + kGrpcLpmHeaderSize), msg_len);
  }
}

// Single-message direct LPM parser for steady-state unary fast paths.
// Returns true iff the slice contains exactly one complete LPM message.
GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION inline bool TryParseSingleDirectRawMsg(
    const grpc_slice* backing, const uint8_t* data, size_t len, RawMsg& raw,
    uint32_t max_recv_msg_len) {
  if (GPR_UNLIKELY(len < kGrpcLpmHeaderSize)) return false;
  const uint8_t compressed = data[0];
  if (GPR_UNLIKELY(compressed > 1)) return false;
  const uint32_t msg_len = (static_cast<uint32_t>(data[1]) << 24) |
                           (static_cast<uint32_t>(data[2]) << 16) |
                           (static_cast<uint32_t>(data[3]) << 8) |
                           static_cast<uint32_t>(data[4]);
  if (GPR_UNLIKELY(msg_len > max_recv_msg_len ||
                   kGrpcLpmHeaderSize + msg_len != len)) {
    return false;
  }
  raw.flags = compressed != 0 ? GRPC_WRITE_INTERNAL_COMPRESS : 0;
  raw.payload_len = msg_len;
  if (msg_len > 0) {
    if (GPR_LIKELY(msg_len <= GRPC_SLICE_INLINED_SIZE)) {
      raw.payload.refcount = nullptr;
      raw.payload.data.inlined.length = static_cast<uint8_t>(msg_len);
      std::memcpy(raw.payload.data.inlined.bytes, data + kGrpcLpmHeaderSize,
                  msg_len);
    } else {
      PopulateLargeRawMsgPayload(backing, data, len, msg_len, raw.payload);
    }
  }
  return true;
}

// Direct single-pass LPM parser for fused unary DATA frames, bypassing
// `LpmDecoder` entirely on the common single-message case while falling back
// cleanly out-of-line for multi-message, invalid, or partial frames.
GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION inline LpmStatus ParseDirectRawMsgs(
    const grpc_slice* backing, const uint8_t* data, size_t len,
    InlineRawMsgVec& out, uint32_t max_recv_msg_len = UINT32_MAX) {
  if (len == 0) return LpmStatus::kOk;
  if (GPR_LIKELY(len >= kGrpcLpmHeaderSize)) {
    const uint8_t compressed = data[0];
    if (GPR_UNLIKELY(compressed > 1)) {
      return LpmStatus::kBadFraming;
    }
    const uint32_t msg_len = (static_cast<uint32_t>(data[1]) << 24) |
                             (static_cast<uint32_t>(data[2]) << 16) |
                             (static_cast<uint32_t>(data[3]) << 8) |
                             static_cast<uint32_t>(data[4]);
    if (GPR_LIKELY(kGrpcLpmHeaderSize + msg_len == len && out.count == 0)) {
      out.count = 1;
      RawMsg& raw = out.first;
      raw.flags = compressed != 0 ? GRPC_WRITE_INTERNAL_COMPRESS : 0;
      raw.payload_len = msg_len;
      if (msg_len > 0) {
        if (GPR_LIKELY(msg_len <= GRPC_SLICE_INLINED_SIZE)) {
          raw.payload.refcount = nullptr;
          raw.payload.data.inlined.length = static_cast<uint8_t>(msg_len);
          std::memcpy(raw.payload.data.inlined.bytes, data + kGrpcLpmHeaderSize,
                      msg_len);
        } else {
          PopulateLargeRawMsgPayload(backing, data, len, msg_len, raw.payload);
        }
      }
      return LpmStatus::kOk;
    }
  }
  return ParseDirectRawMsgsSlow(backing, data, len, out, max_recv_msg_len);
}

}  // namespace h2rust
}  // namespace grpc_core

#endif  // GRPC_SRC_CORE_EXT_TRANSPORT_H2RUST_COMPAT_H2RUST_ALLOCATOR_H
