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

#ifndef GRPC_SRC_CORE_EXT_TRANSPORT_H2RUST_COMPAT_H2RUST_SCHEDULING_H
#define GRPC_SRC_CORE_EXT_TRANSPORT_H2RUST_COMPAT_H2RUST_SCHEDULING_H

#include <grpc/event_engine/event_engine.h>
#include <grpc/support/port_platform.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <utility>

#include "src/core/ext/transport/h2rust/compat/h2rust_platform.h"
#include "src/core/lib/iomgr/exec_ctx.h"
#include "src/core/lib/promise/activity.h"

namespace grpc_core {
namespace h2rust {

using ::grpc_event_engine::experimental::EventEngine;

struct PendingPumpWake {
  union {
    Waker waker;
  };
  const char* party_hint;

  PendingPumpWake(Waker&& w, const char* hint = nullptr) noexcept
      : waker(std::move(w)), party_hint(hint) {}
  PendingPumpWake(PendingPumpWake&& o) noexcept
      : waker(std::move(o.waker)), party_hint(o.party_hint) {}
  PendingPumpWake(const PendingPumpWake&) = delete;
  PendingPumpWake& operator=(const PendingPumpWake&) = delete;
  PendingPumpWake& operator=(PendingPumpWake&&) = delete;
  ~PendingPumpWake() {
    if (GPR_UNLIKELY(!waker.is_unwakeable())) {
      waker.~Waker();
    }
  }
};

// Fixed-capacity single-allocation chunk of up to 16 pump wakes transferred to
// `EventEngine::Run` via `std::unique_ptr` (1 heap allocation per chunk, zero
// `shared_ptr` refcount/vector indirection, and leak-safe if a custom
// EventEngine drops queued closures on shutdown).
struct PumpWakeChunk {
  static constexpr size_t kCap = 16;
  struct alignas(PendingPumpWake) Slot {
    unsigned char bytes[sizeof(PendingPumpWake)];
  };
  Slot slots[kCap];
  size_t count = 0;

  PumpWakeChunk(PendingPumpWake* src, size_t n) noexcept : count(n) {
    for (size_t i = 0; i < n; ++i) {
      ::new (&slots[i])
          PendingPumpWake(std::move(src[i].waker), src[i].party_hint);
    }
  }
  PumpWakeChunk(const PumpWakeChunk&) = delete;
  PumpWakeChunk& operator=(const PumpWakeChunk&) = delete;
  ~PumpWakeChunk() {
    PendingPumpWake* items = reinterpret_cast<PendingPumpWake*>(slots);
    for (size_t i = 0; i < count; ++i) {
      items[i].~PendingPumpWake();
    }
  }
  void WakeAll() {
    PendingPumpWake* items = reinterpret_cast<PendingPumpWake*>(slots);
    for (size_t i = 0; i < count; ++i) {
      if (i + 2 < count) {
        const char* p2 = items[i + 2].party_hint;
        if (GPR_LIKELY(p2 != nullptr)) {
          H2RUST_PREFETCH_WRITE(p2);
          H2RUST_PREFETCH_WRITE(p2 + 64);
        }
      }
      items[i].waker.Wakeup();
    }
  }
};

// Offloads multi-stream pump wakeups onto EventEngine workers in chunks of up
// to 16 wakes so the read-loop thread can re-arm `Endpoint::Read()` promptly
// without spawning unmanaged OS threads (100% fork-safe and compatible with
// custom/fuzzing EventEngine implementations).
inline void DispatchPumpWakesOnEventEngine(EventEngine* ee,
                                           PendingPumpWake* wakes, size_t n) {
  if (GPR_UNLIKELY(ee == nullptr)) {
    for (size_t i = 0; i < n; ++i) {
      wakes[i].waker.Wakeup();
    }
    return;
  }
  size_t off = 0;
  while (off < n) {
    const size_t take = std::min(PumpWakeChunk::kCap, n - off);
    auto chunk = std::make_unique<PumpWakeChunk>(wakes + off, take);
    ee->Run([chunk = std::move(chunk)]() mutable {
      ExecCtx exec_ctx;
      chunk->WakeAll();
    });
    off += take;
  }
}

}  // namespace h2rust
}  // namespace grpc_core

#endif  // GRPC_SRC_CORE_EXT_TRANSPORT_H2RUST_COMPAT_H2RUST_SCHEDULING_H
