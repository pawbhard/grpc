// Copyright 2023 The gRPC Authors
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
#include "src/core/lib/event_engine/work_queue/basic_work_queue.h"

#include <grpc/support/port_platform.h>

#include <utility>

#include "src/core/lib/event_engine/common_closures.h"
#include "src/core/util/sync.h"

namespace grpc_event_engine::experimental {

BasicWorkQueue::BasicWorkQueue(void* owner) : owner_(owner) {}

bool BasicWorkQueue::Empty() const {
  return size_.load(std::memory_order_acquire) == 0;
}

size_t BasicWorkQueue::Size() const {
  return size_.load(std::memory_order_acquire);
}

EventEngine::Closure* BasicWorkQueue::PopMostRecent() {
  if (size_.load(std::memory_order_acquire) == 0) return nullptr;
  grpc_core::MutexLock lock(mu_);
  if (q_.empty()) return nullptr;
  auto tmp = q_.back();
  q_.pop_back();
  size_.store(q_.size(), std::memory_order_release);
  return tmp;
}

EventEngine::Closure* BasicWorkQueue::PopOldest() {
  if (size_.load(std::memory_order_acquire) == 0) return nullptr;
  grpc_core::MutexLock lock(mu_);
  if (q_.empty()) return nullptr;
  auto tmp = q_.front();
  q_.pop_front();
  size_.store(q_.size(), std::memory_order_release);
  return tmp;
}

void BasicWorkQueue::Add(EventEngine::Closure* closure) {
  grpc_core::MutexLock lock(mu_);
  q_.push_back(closure);
  size_.store(q_.size(), std::memory_order_release);
}

void BasicWorkQueue::Add(absl::AnyInvocable<void()> invocable) {
  auto* closure = SelfDeletingClosure::Create(std::move(invocable));
  grpc_core::MutexLock lock(mu_);
  q_.push_back(closure);
  size_.store(q_.size(), std::memory_order_release);
}

}  // namespace grpc_event_engine::experimental
