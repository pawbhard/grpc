//
//
// Copyright 2015 gRPC authors.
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
//
//
#ifndef GRPC_SRC_CORE_LIB_EVENT_ENGINE_THREAD_POOL_WORK_STEALING_THREAD_POOL_H
#define GRPC_SRC_CORE_LIB_EVENT_ENGINE_THREAD_POOL_WORK_STEALING_THREAD_POOL_H

#include <grpc/event_engine/event_engine.h>
#include <grpc/support/port_platform.h>
#include <grpc/support/thd_id.h>
#include <stddef.h>
#include <stdint.h>

#include <atomic>
#include <memory>
#include <vector>

#include "src/core/lib/event_engine/thread_pool/thread_count.h"
#include "src/core/lib/event_engine/thread_pool/thread_pool.h"
#include "src/core/lib/event_engine/work_queue/basic_work_queue.h"
#include "src/core/lib/event_engine/work_queue/work_queue.h"
#include "src/core/util/backoff.h"
#include "src/core/util/notification.h"
#include "src/core/util/sync.h"
#include "src/core/util/time.h"
#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_set.h"
#include "absl/functional/any_invocable.h"

namespace grpc_event_engine::experimental {

class WorkStealingThreadPool final : public ThreadPool {
 public:
  explicit WorkStealingThreadPool(size_t reserve_threads);
  // Asserts Quiesce was called.
  ~WorkStealingThreadPool() override;
  // Shut down the pool, and wait for all threads to exit.
  // This method is safe to call from within a ThreadPool thread.
  void Quiesce() override;
  // Run must not be called after Quiesce completes
  void Run(absl::AnyInvocable<void()> callback) override;
  void Run(EventEngine::Closure* closure) override;

#if GRPC_ENABLE_FORK_SUPPORT
  // Forkable
  // These methods are exposed on the public object to allow for testing.
  void PrepareFork() override;
  void PostFork() override;
#endif  // GRPC_ENABLE_FORK_SUPPORT

 private:
  // A basic communication mechanism to signal waiting threads that work is
  // available.
  class WorkSignal {
   public:
    void Signal();
    void SignalAll();
    void EnterSearch();
    // Transitions out of the searching state without finding work.
    void ExitSearch();
    // Transitions out of the searching state after popping/stealing a closure.
    // Returns true if the caller should hand off by calling Signal() before
    // running the closure (either because more work is known to remain, or
    // because a concurrent Signal() set kNeedHandoff while this thread was the
    // last active searcher).
    bool ExitSearchFoundWork(bool has_more_work);
    // Atomically transitions a searching worker to waiting under mu_, runs
    // `should_abort_wait()` after a seq_cst barrier, and sleeps if false.
    // Updates `*is_searching` to reflect whether the caller remains in the
    // searching state on return (true on abort or non-timeout wakeup; false on
    // timeout). Returns whether a timeout occurred.
    template <typename ShouldAbortFn>
    bool SleepFromSearch(grpc_core::Duration time,
                         ShouldAbortFn&& should_abort_wait, bool* is_searching);

   private:
    static constexpr uint64_t kWaiterMask = 0xFFFFFFFFULL;
    static constexpr uint64_t kSearchingShift = 32;
    static constexpr uint64_t kSearchingInc = uint64_t{1} << kSearchingShift;
    static constexpr uint64_t kSearchingMask = 0x7FFFFFFF00000000ULL;
    static constexpr uint64_t kNeedHandoff = uint64_t{1} << 63;

    // Bits [0..31]: sleeping waiters inside SleepFromSearch (under mu_).
    // Bits [32..62]: active searching workers scanning queues.
    // Bit 63: sticky handoff flag set lock-free by Signal() when
    //         waiters > 0 && searching > 0.
    // Invariant: (state_ & kSearchingMask) == 0 ==> (state_ & kNeedHandoff) ==
    // 0.
    alignas(GPR_CACHELINE_SIZE) std::atomic<uint64_t> state_{0};
    alignas(GPR_CACHELINE_SIZE) grpc_core::Mutex mu_;
    grpc_core::CondVar cv_ ABSL_GUARDED_BY(mu_);
  };

  // A pool of WorkQueues that participate in work stealing.
  //
  // Every worker thread registers and unregisters its thread-local thread pool
  // here, and steals closures from other threads when work is otherwise
  // unavailable.
  class TheftRegistry {
   public:
    TheftRegistry();
    // Allow any member of the registry to steal from the provided queue.
    void Enroll(WorkQueue* queue);
    // Disallow work stealing from the provided queue.
    void Unenroll(WorkQueue* queue);
    // Returns one closure from another thread, or nullptr if none are
    // available. Skips `self_queue` and uses `shard_idx` to avoid cross-thread
    // lock contention while iterating registered queues. If `has_more_work` is
    // non-null and a closure is stolen, sets `*has_more_work` to whether the
    // victim queue still contains work.
    EventEngine::Closure* StealOne(size_t shard_idx, WorkQueue* self_queue,
                                   bool* has_more_work = nullptr);
    // Lock-free empty check across registered queues other than `self_queue`.
    bool HasWork(size_t shard_idx, WorkQueue* self_queue);

   private:
    struct alignas(GPR_CACHELINE_SIZE) ReaderShard {
      grpc_core::Mutex mu;
    };

    class WriteGuard {
     public:
      explicit WriteGuard(TheftRegistry* registry)
          : registry_(registry), write_lock_(registry->write_mu_) {
        registry_->LockAllReaders();
      }
      ~WriteGuard() { registry_->UnlockAllReaders(); }

     private:
      TheftRegistry* registry_;
      grpc_core::MutexLock write_lock_;
    };

    void LockAllReaders() ABSL_NO_THREAD_SAFETY_ANALYSIS;
    void UnlockAllReaders() ABSL_NO_THREAD_SAFETY_ANALYSIS;

    grpc_core::Mutex write_mu_;
    const size_t num_reader_shards_;
    std::unique_ptr<ReaderShard[]> reader_locks_;
    std::vector<WorkQueue*> queues_;
  };

  // An implementation of the ThreadPool
  // This object is held as a shared_ptr between the owning ThreadPool and each
  // worker thread. This design allows a ThreadPool worker thread to be the last
  // owner of the ThreadPool itself.
  class WorkStealingThreadPoolImpl
      : public std::enable_shared_from_this<WorkStealingThreadPoolImpl> {
   public:
    explicit WorkStealingThreadPoolImpl(size_t reserve_threads);
    // Start all threads.
    void Start();
    // Add a closure to a work queue, preferably a thread-local queue if
    // available, otherwise the global queue.
    void Run(EventEngine::Closure* closure);
    // Start a new thread.
    // The reason argument determines whether thread creation is rate-limited;
    // threads created to populate the initial pool are not rate-limited, but
    // all others thread creation scenarios are rate-limited.
    void StartThread();
    // Shut down the pool, and wait for all threads to exit.
    // This method is safe to call from within a ThreadPool thread.
    void Quiesce();
    // Sets a throttled state.
    // After the initial pool has been created, if the pool is backlogged when
    // a new thread has started, it is rate limited.
    // Returns the previous throttling state.
    bool SetThrottled(bool throttle);
    // Set the shutdown flag.
    void SetShutdown(bool is_shutdown);
    // Set the forking flag.
    void SetForking(bool is_forking);
    // Forkable
    // Ensures that the thread pool is empty before forking.
    // Postfork parent and child have the same behavior.
    void PrepareFork();
    void Postfork();
    // Thread ID tracking
    void TrackThread(gpr_thd_id tid);
    void UntrackThread(gpr_thd_id tid);
    // Accessor methods
    bool IsShutdown();
    bool IsForking();
    bool IsQuiesced();
    size_t reserve_threads() { return reserve_threads_; }
    BusyThreadCount* busy_thread_count() { return &busy_thread_count_; }
    LivingThreadCount* living_thread_count() { return &living_thread_count_; }
    TheftRegistry* theft_registry() { return &theft_registry_; }
    WorkQueue* queue() { return &queue_; }
    WorkSignal* work_signal() { return &work_signal_; }

   private:
    // Lifeguard monitors the pool and keeps it healthy.
    // It has two main responsibilities:
    //  * scale the pool to match demand.
    //  * distribute work to worker threads if the global queue is backing up
    //    and there are threads that can accept work.
    class Lifeguard {
     public:
      explicit Lifeguard(WorkStealingThreadPoolImpl* pool);
      ~Lifeguard();

     private:
      // The main body of the lifeguard thread.
      void LifeguardMain();
      // Starts a new thread if the pool is backlogged
      // Return true if a new thread was started.
      bool MaybeStartNewThread();

      WorkStealingThreadPoolImpl* pool_;
      grpc_core::BackOff backoff_;
      // Used for signaling that the lifeguard thread has stopped running.
      std::unique_ptr<grpc_core::Notification> lifeguard_should_shut_down_;
      std::unique_ptr<grpc_core::Notification> lifeguard_is_shut_down_;
      std::atomic<bool> lifeguard_running_{false};
    };

    void DumpStacksAndCrash();

    const size_t reserve_threads_;
    BusyThreadCount busy_thread_count_;
    LivingThreadCount living_thread_count_;
    TheftRegistry theft_registry_;
    BasicWorkQueue queue_;
    // Track shutdown and fork bits separately.
    // It's possible for a ThreadPool to initiate shut down while fork handlers
    // are running, and similarly possible for a fork event to occur during
    // shutdown.
    std::atomic<bool> shutdown_{false};
    std::atomic<bool> forking_{false};
    std::atomic<bool> quiesced_{false};
    std::atomic<uint64_t> last_started_thread_{0};
    // After pool creation we use this to rate limit creation of threads to one
    // at a time.
    std::atomic<bool> throttled_{false};
    WorkSignal work_signal_;
    grpc_core::Mutex lifeguard_ptr_mu_;
    std::unique_ptr<Lifeguard> lifeguard_ ABSL_GUARDED_BY(lifeguard_ptr_mu_);
    // Set of threads for verbose failure debugging
    grpc_core::Mutex thd_set_mu_;
    absl::flat_hash_set<gpr_thd_id> thds_ ABSL_GUARDED_BY(thd_set_mu_);
  };

  class ThreadState {
   public:
    explicit ThreadState(std::shared_ptr<WorkStealingThreadPoolImpl> pool);
    void ThreadBody();
    void SleepIfRunning();
    bool Step();
    // After the pool is shut down, ensure all local and global callbacks are
    // executed before quitting the thread.
    void FinishDraining();

   private:
    // pool_ must be the first member so that it is alive when the thread count
    // is decremented at time of destruction. This is necessary when this thread
    // state holds the last shared_ptr keeping the pool alive.
    std::shared_ptr<WorkStealingThreadPoolImpl> pool_;
    // auto_thread_counter_ must be declared after pool_, so that the thread
    // count is decremented after all other pool state is cleaned up.
    LivingThreadCount::AutoThreadCounter auto_thread_counter_;
    grpc_core::BackOff backoff_;
    size_t busy_count_idx_;
  };

  const std::shared_ptr<WorkStealingThreadPoolImpl> pool_;
};

}  // namespace grpc_event_engine::experimental

#endif  // GRPC_SRC_CORE_LIB_EVENT_ENGINE_THREAD_POOL_WORK_STEALING_THREAD_POOL_H
