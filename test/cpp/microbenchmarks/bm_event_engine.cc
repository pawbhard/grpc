// Copyright 2026 The gRPC Authors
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

#ifdef __linux__
#include <malloc.h>
#endif

#include <benchmark/benchmark.h>
#include <grpc/event_engine/event_engine.h>
#include <grpc/event_engine/memory_allocator.h>
#include <grpc/event_engine/memory_request.h>
#include <grpc/event_engine/slice.h>
#include <grpc/event_engine/slice_buffer.h>
#include <grpc/impl/channel_arg_names.h>
#include <grpc/slice.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/event_engine/channel_args_endpoint_config.h"
#include "src/core/lib/event_engine/default_event_engine.h"
#include "src/core/lib/event_engine/tcp_socket_utils.h"
#include "src/core/lib/resource_quota/memory_quota.h"
#include "src/core/lib/resource_quota/resource_quota.h"
#include "src/core/util/grpc_check.h"
#include "src/core/util/notification.h"
#include "test/core/test_util/test_config.h"
#include "test/cpp/microbenchmarks/helpers.h"
#include "test/cpp/util/test_config.h"
#include "absl/base/thread_annotations.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_format.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

namespace {

using ::grpc_event_engine::experimental::ChannelArgsEndpointConfig;
using ::grpc_event_engine::experimental::EventEngine;
using ::grpc_event_engine::experimental::GetDefaultEventEngine;
using ::grpc_event_engine::experimental::MemoryRequest;
using ::grpc_event_engine::experimental::ResolvedAddressSetPort;
using ::grpc_event_engine::experimental::Slice;
using ::grpc_event_engine::experimental::SliceBuffer;
using ::grpc_event_engine::experimental::URIToResolvedAddress;

// -----------------------------------------------------------------------------
// 1. MemoryQuota / Slice allocation & size-class fragmentation
// -----------------------------------------------------------------------------

#ifdef __linux__
struct SliceAllocStats {
  size_t alloc_bytes = 0;
  size_t payload_bytes = 0;
  size_t hdr_bytes = 0;
  size_t internal_frag_bytes = 0;
};

SliceAllocStats MeasureSliceAlloc(const grpc_slice& slice) {
  SliceAllocStats stats;
  stats.payload_bytes = GRPC_SLICE_LENGTH(slice);
  if (slice.refcount != nullptr) {
    const void* raw_alloc = slice.refcount;
    stats.alloc_bytes = malloc_usable_size(const_cast<void*>(raw_alloc));
    stats.hdr_bytes = GRPC_SLICE_START_PTR(slice) -
                      reinterpret_cast<const uint8_t*>(raw_alloc);
    if (stats.alloc_bytes >= stats.payload_bytes + stats.hdr_bytes) {
      stats.internal_frag_bytes =
          stats.alloc_bytes - (stats.payload_bytes + stats.hdr_bytes);
    }
  }
  return stats;
}

void RecordSliceAllocStats(benchmark::State& state,
                           const SliceAllocStats& stats) {
  state.counters["alloc_bytes"] = static_cast<double>(stats.alloc_bytes);
  state.counters["payload_bytes"] = static_cast<double>(stats.payload_bytes);
  state.counters["hdr_bytes"] = static_cast<double>(stats.hdr_bytes);
  state.counters["internal_frag_bytes"] =
      static_cast<double>(stats.internal_frag_bytes);
  state.SetLabel(
      absl::StrFormat("alloc_bytes:%zu payload_bytes:%zu hdr_bytes:%zu "
                      "internal_frag_bytes:%zu",
                      stats.alloc_bytes, stats.payload_bytes, stats.hdr_bytes,
                      stats.internal_frag_bytes));
}
#endif

void BM_MemoryOwner_MakeSlice(benchmark::State& state) {
  const size_t slice_size = static_cast<size_t>(state.range(0));
  grpc_core::MemoryQuota quota(
      grpc_core::MakeRefCounted<grpc_core::channelz::ResourceQuotaNode>(
          "bm_make_slice"));
  grpc_core::MemoryOwner owner = quota.CreateMemoryOwner();

  for (auto _ : state) {
    grpc_slice slice = owner.MakeSlice(MemoryRequest(slice_size));
    benchmark::DoNotOptimize(slice.data.refcounted.bytes);
    grpc_slice_unref(slice);
  }

#ifdef __linux__
  {
    grpc_slice sample = owner.MakeSlice(MemoryRequest(slice_size));
    RecordSliceAllocStats(state, MeasureSliceAlloc(sample));
    grpc_slice_unref(sample);
  }
#endif

  owner.Reset();
  state.SetBytesProcessed(state.iterations() *
                          static_cast<int64_t>(slice_size));
  state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_MemoryOwner_MakeSlice)
    ->Arg(8192)
    ->Arg(16384)
    ->Arg(32768)
    ->Arg(65536);

void BM_MemoryOwner_ProgressiveReadSlices(benchmark::State& state) {
  constexpr std::array<size_t, 4> kReadSliceSizes = {8192, 16384, 32768, 65536};
  constexpr size_t kTotalRequestedBytes = 8192 + 16384 + 32768 + 65536;

  grpc_core::MemoryQuota quota(
      grpc_core::MakeRefCounted<grpc_core::channelz::ResourceQuotaNode>(
          "bm_progressive_read_slices"));
  grpc_core::MemoryOwner owner = quota.CreateMemoryOwner();

  SliceBuffer buf;
  for (auto _ : state) {
    for (size_t sz : kReadSliceSizes) {
      buf.AppendIndexed(Slice(owner.MakeSlice(MemoryRequest(sz))));
    }
    benchmark::DoNotOptimize(buf.Length());
    buf.Clear();
  }

#ifdef __linux__
  {
    SliceAllocStats total;
    for (size_t sz : kReadSliceSizes) {
      buf.AppendIndexed(Slice(owner.MakeSlice(MemoryRequest(sz))));
      const SliceAllocStats s =
          MeasureSliceAlloc(buf[buf.Count() - 1].c_slice());
      total.alloc_bytes += s.alloc_bytes;
      total.payload_bytes += s.payload_bytes;
      total.hdr_bytes += s.hdr_bytes;
      total.internal_frag_bytes += s.internal_frag_bytes;
    }
    buf.Clear();
    RecordSliceAllocStats(state, total);
  }
#endif

  owner.Reset();
  state.SetBytesProcessed(state.iterations() *
                          static_cast<int64_t>(kTotalRequestedBytes));
  state.SetItemsProcessed(state.iterations() *
                          static_cast<int64_t>(kReadSliceSizes.size()));
}
BENCHMARK(BM_MemoryOwner_ProgressiveReadSlices);

// -----------------------------------------------------------------------------
// 2. EventEngine SliceBuffer hot-path ops
// -----------------------------------------------------------------------------

void BM_SliceBuffer_AppendIndexed(benchmark::State& state) {
  const size_t slice_size = static_cast<size_t>(state.range(0));
  constexpr int kBatchSize = 16;
  std::string payload(slice_size, 'a');
  SliceBuffer buf;

  for (auto _ : state) {
    for (int i = 0; i < kBatchSize; ++i) {
      benchmark::DoNotOptimize(
          buf.AppendIndexed(Slice::FromCopiedBuffer(payload)));
    }
    buf.Clear();
  }

  state.SetItemsProcessed(state.iterations() * kBatchSize);
  state.SetBytesProcessed(state.iterations() * kBatchSize *
                          static_cast<int64_t>(slice_size));
}
BENCHMARK(BM_SliceBuffer_AppendIndexed)
    ->Arg(64)
    ->Arg(1024)
    ->Arg(8192)
    ->Arg(65536);

void BM_SliceBuffer_MoveFirstNBytes(benchmark::State& state) {
  const int num_slices = static_cast<int>(state.range(0));
  constexpr size_t kSliceSize = 1024;
  constexpr int kMoveSlices = 2;

  std::string payload(kSliceSize, 'm');
  SliceBuffer src;
  SliceBuffer dst;
  for (int i = 0; i < num_slices; ++i) {
    src.AppendIndexed(Slice::FromCopiedBuffer(payload));
  }

  for (auto _ : state) {
    for (int i = 0; i < kMoveSlices; ++i) {
      src.MoveFirstNBytesIntoSliceBuffer(kSliceSize, dst);
    }
    for (int i = 0; i < kMoveSlices; ++i) {
      dst.MoveFirstNBytesIntoSliceBuffer(kSliceSize, src);
    }
  }

  state.SetItemsProcessed(state.iterations() * kMoveSlices * 2);
  state.SetBytesProcessed(state.iterations() * kMoveSlices * 2 *
                          static_cast<int64_t>(kSliceSize));
}
BENCHMARK(BM_SliceBuffer_MoveFirstNBytes)->Range(2, 256);

enum class SliceBufferBuildStyle {
  kDirectCopy,
  kRefCounted,
  kMoveFirstNBytes,
};

void RunSliceBufferBuild(benchmark::State& state, SliceBufferBuildStyle style) {
  const int num_appends = static_cast<int>(state.range(0));
  const size_t src_size = static_cast<size_t>(state.range(1));
  constexpr int kNumSrcBuffers = 5;

  std::string payload(src_size, 'b');
  Slice proto = Slice::FromCopiedBuffer(payload);
  SliceBuffer src_buf;

  for (auto _ : state) {
    if (style == SliceBufferBuildStyle::kMoveFirstNBytes) {
      state.PauseTiming();
      src_buf.Clear();
      for (int i = 0; i < kNumSrcBuffers * num_appends; ++i) {
        src_buf.AppendIndexed(proto.Ref());
      }
      state.ResumeTiming();
    }

    std::array<SliceBuffer, kNumSrcBuffers> buffers;
    for (int j = 0; j < kNumSrcBuffers; ++j) {
      for (int k = 0; k < num_appends; ++k) {
        switch (style) {
          case SliceBufferBuildStyle::kDirectCopy:
            buffers[j].Append(Slice::FromCopiedBuffer(payload));
            break;
          case SliceBufferBuildStyle::kRefCounted:
            buffers[j].AppendIndexed(proto.Ref());
            break;
          case SliceBufferBuildStyle::kMoveFirstNBytes:
            src_buf.MoveFirstNBytesIntoSliceBuffer(src_size, buffers[j]);
            break;
        }
      }
    }

    SliceBuffer final_buf;
    for (int j = 0; j < kNumSrcBuffers; ++j) {
      buffers[j].MoveFirstNBytesIntoSliceBuffer(buffers[j].Length(), final_buf);
    }
    benchmark::DoNotOptimize(final_buf.Length());
  }

  state.SetItemsProcessed(state.iterations() * kNumSrcBuffers * num_appends);
  state.SetBytesProcessed(state.iterations() * kNumSrcBuffers * num_appends *
                          static_cast<int64_t>(src_size));
}

void BM_SliceBuffer_Build_DirectCopy(benchmark::State& state) {
  RunSliceBufferBuild(state, SliceBufferBuildStyle::kDirectCopy);
}
BENCHMARK(BM_SliceBuffer_Build_DirectCopy)->ArgPair(64, 200)->ArgPair(64, 1024);

void BM_SliceBuffer_Build_RefCounted(benchmark::State& state) {
  RunSliceBufferBuild(state, SliceBufferBuildStyle::kRefCounted);
}
BENCHMARK(BM_SliceBuffer_Build_RefCounted)->ArgPair(64, 200)->ArgPair(64, 1024);

void BM_SliceBuffer_Build_MoveFirstNBytes(benchmark::State& state) {
  RunSliceBufferBuild(state, SliceBufferBuildStyle::kMoveFirstNBytes);
}
BENCHMARK(BM_SliceBuffer_Build_MoveFirstNBytes)
    ->ArgPair(64, 200)
    ->ArgPair(64, 1024);

// -----------------------------------------------------------------------------
// 3. PosixEndpoint loopback TCP I/O
// -----------------------------------------------------------------------------

struct LoopbackEndpointPair {
  std::shared_ptr<EventEngine> engine;
  std::unique_ptr<grpc_core::MemoryQuota> client_quota;
  std::unique_ptr<EventEngine::Endpoint> client;
  std::unique_ptr<EventEngine::Endpoint> server;

  LoopbackEndpointPair()
      : engine(GetDefaultEventEngine()),
        client_quota(std::make_unique<grpc_core::MemoryQuota>(
            grpc_core::MakeRefCounted<grpc_core::channelz::ResourceQuotaNode>(
                "bm_ee_client"))) {
    grpc_core::ChannelArgs args;
    args =
        args.Set(GRPC_ARG_RESOURCE_QUOTA, grpc_core::ResourceQuota::Default());
    ChannelArgsEndpointConfig config(args);

    grpc_core::Notification server_ready;
    grpc_core::Notification listener_shutdown;
    auto listener_or = engine->CreateListener(
        [this, &server_ready](std::unique_ptr<EventEngine::Endpoint> ep,
                              grpc_core::MemoryAllocator /*allocator*/) {
          server = std::move(ep);
          server_ready.Notify();
        },
        [&listener_shutdown](absl::Status /*status*/) {
          listener_shutdown.Notify();
        },
        config,
        std::make_unique<grpc_core::MemoryQuota>(
            grpc_core::MakeRefCounted<grpc_core::channelz::ResourceQuotaNode>(
                "bm_ee_server")));
    GRPC_CHECK_OK(listener_or);
    auto listener = std::move(*listener_or);

    EventEngine::ResolvedAddress connect_addr;
    absl::StatusOr<int> bound_port;
    auto bind_addr_v6 = URIToResolvedAddress("ipv6:[::1]:0");
    if (bind_addr_v6.ok()) {
      bound_port = listener->Bind(*bind_addr_v6);
      if (bound_port.ok()) {
        connect_addr = *bind_addr_v6;
      }
    }
    if (!bound_port.ok()) {
      auto bind_addr_v4 = URIToResolvedAddress("ipv4:127.0.0.1:0");
      GRPC_CHECK_OK(bind_addr_v4);
      bound_port = listener->Bind(*bind_addr_v4);
      GRPC_CHECK_OK(bound_port);
      connect_addr = *bind_addr_v4;
    }
    ResolvedAddressSetPort(connect_addr, *bound_port);
    GRPC_CHECK_OK(listener->Start());

    grpc_core::Notification client_ready;
    engine->Connect(
        [this, &client_ready](
            absl::StatusOr<std::unique_ptr<EventEngine::Endpoint>> ep) {
          GRPC_CHECK_OK(ep);
          client = std::move(*ep);
          client_ready.Notify();
        },
        connect_addr, config, client_quota->CreateMemoryAllocator("bm_ee_conn"),
        std::chrono::seconds(30));

    client_ready.WaitForNotification();
    server_ready.WaitForNotification();
    GRPC_CHECK(client != nullptr);
    GRPC_CHECK(server != nullptr);

    listener.reset();
    listener_shutdown.WaitForNotification();
  }

  ~LoopbackEndpointPair() {
    client.reset();
    server.reset();
  }
};

void EndpointWriteSync(EventEngine::Endpoint* ep, SliceBuffer* buf) {
  grpc_core::Notification done;
  if (!ep->Write(
          [&done](absl::Status status) {
            GRPC_CHECK_OK(status);
            done.Notify();
          },
          buf, EventEngine::Endpoint::WriteArgs())) {
    done.WaitForNotification();
  }
}

void EndpointReadExactSync(EventEngine::Endpoint* ep, SliceBuffer* read_buf,
                           size_t target_bytes) {
  size_t received = 0;
  while (received < target_bytes) {
    EventEngine::Endpoint::ReadArgs read_args;
    read_args.set_read_hint_bytes(
        static_cast<int64_t>(target_bytes - received));
    grpc_core::Notification done;
    if (!ep->Read(
            [&done](absl::Status status) {
              GRPC_CHECK_OK(status);
              done.Notify();
            },
            read_buf, read_args)) {
      done.WaitForNotification();
    }
    received += read_buf->Length();
  }
  GRPC_CHECK_EQ(received, target_bytes);
}

class EchoServer {
 public:
  EchoServer(EventEngine::Endpoint* endpoint, size_t msg_size)
      : endpoint_(endpoint), msg_size_(msg_size) {}

  void Start() { StartRead(); }

  void WaitForStop() { stopped_.WaitForNotification(); }

 private:
  void StartRead() {
    while (true) {
      EventEngine::Endpoint::ReadArgs read_args;
      read_args.set_read_hint_bytes(
          static_cast<int64_t>(msg_size_ - accumulated_.Length()));
      const bool sync = endpoint_->Read(
          [this](absl::Status status) { OnRead(std::move(status)); },
          &read_buf_, read_args);
      if (!sync) return;
      if (!ProcessReadBytes()) return;
    }
  }

  void OnRead(absl::Status status) {
    if (!status.ok()) {
      stopped_.Notify();
      return;
    }
    if (!ProcessReadBytes()) return;
    StartRead();
  }

  bool ProcessReadBytes() {
    read_buf_.MoveFirstNBytesIntoSliceBuffer(read_buf_.Length(), accumulated_);
    if (accumulated_.Length() < msg_size_) {
      return true;
    }
    accumulated_.MoveFirstNBytesIntoSliceBuffer(msg_size_, write_buf_);
    return endpoint_->Write(
        [this](absl::Status status) {
          if (!status.ok()) {
            stopped_.Notify();
            return;
          }
          StartRead();
        },
        &write_buf_, EventEngine::Endpoint::WriteArgs());
  }

  EventEngine::Endpoint* endpoint_;
  size_t msg_size_;
  SliceBuffer read_buf_;
  SliceBuffer accumulated_;
  SliceBuffer write_buf_;
  grpc_core::Notification stopped_;
};

class DrainServer {
 public:
  explicit DrainServer(EventEngine::Endpoint* endpoint) : endpoint_(endpoint) {}

  void Start() { StartRead(); }

  void WaitForBytes(uint64_t target_bytes) {
    absl::MutexLock lock(mu_);
    auto cond = [this, target_bytes]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
      return bytes_received_ >= target_bytes || stopped_;
    };
    mu_.Await(absl::Condition(&cond));
    GRPC_CHECK_GE(bytes_received_, target_bytes);
  }

  void WaitForStop() {
    absl::MutexLock lock(mu_);
    mu_.Await(absl::Condition(&stopped_));
  }

 private:
  void StartRead() {
    while (true) {
      const bool sync = endpoint_->Read(
          [this](absl::Status status) { OnRead(std::move(status)); },
          &read_buf_, EventEngine::Endpoint::ReadArgs());
      if (!sync) return;
      RecordBytes(read_buf_.Length());
    }
  }

  void OnRead(absl::Status status) {
    if (!status.ok()) {
      absl::MutexLock lock(mu_);
      stopped_ = true;
      return;
    }
    RecordBytes(read_buf_.Length());
    StartRead();
  }

  void RecordBytes(size_t n) {
    absl::MutexLock lock(mu_);
    bytes_received_ += n;
  }

  EventEngine::Endpoint* endpoint_;
  SliceBuffer read_buf_;
  absl::Mutex mu_;
  uint64_t bytes_received_ ABSL_GUARDED_BY(mu_) = 0;
  bool stopped_ ABSL_GUARDED_BY(mu_) = false;
};

void BM_PosixEndpoint_PingPong(benchmark::State& state) {
  const size_t msg_size = static_cast<size_t>(state.range(0));
  LoopbackEndpointPair pair;
  EchoServer server(pair.server.get(), msg_size);
  server.Start();

  Slice payload = Slice::FromCopiedString(std::string(msg_size, 'p'));
  SliceBuffer client_out;
  SliceBuffer client_in;

  for (auto _ : state) {
    client_out.Clear();
    client_out.AppendIndexed(payload.Ref());
    EndpointWriteSync(pair.client.get(), &client_out);
    EndpointReadExactSync(pair.client.get(), &client_in, msg_size);
  }

  pair.client.reset();
  server.WaitForStop();

  state.SetBytesProcessed(state.iterations() * static_cast<int64_t>(msg_size) *
                          2);
  state.SetItemsProcessed(state.iterations() * 2);
}
BENCHMARK(BM_PosixEndpoint_PingPong)
    ->Arg(64)
    ->Arg(1024)
    ->Arg(16384)
    ->Arg(65536)
    ->UseRealTime()
    ->MeasureProcessCPUTime();

void BM_PosixEndpoint_WriteReadThroughput(benchmark::State& state) {
  const size_t msg_size = static_cast<size_t>(state.range(0));
  constexpr int kBatchCount = 16;
  LoopbackEndpointPair pair;
  DrainServer server(pair.server.get());
  server.Start();

  Slice payload = Slice::FromCopiedString(std::string(msg_size, 'w'));
  SliceBuffer write_buf;
  uint64_t total_sent = 0;

  for (auto _ : state) {
    for (int i = 0; i < kBatchCount; ++i) {
      write_buf.Clear();
      write_buf.AppendIndexed(payload.Ref());
      EndpointWriteSync(pair.client.get(), &write_buf);
    }
    total_sent += static_cast<uint64_t>(kBatchCount) * msg_size;
    server.WaitForBytes(total_sent);
  }

  pair.client.reset();
  server.WaitForStop();

  state.SetBytesProcessed(state.iterations() * kBatchCount *
                          static_cast<int64_t>(msg_size));
  state.SetItemsProcessed(state.iterations() * kBatchCount);
}
BENCHMARK(BM_PosixEndpoint_WriteReadThroughput)
    ->Arg(1024)
    ->Arg(16384)
    ->Arg(65536)
    ->UseRealTime()
    ->MeasureProcessCPUTime();

// -----------------------------------------------------------------------------
// 4. EventEngine Timer RunAfter + Cancel
// -----------------------------------------------------------------------------

void RunAfterCancelBench(benchmark::State& state, bool shuffled) {
  auto engine = GetDefaultEventEngine();
  const int num_timers = static_cast<int>(state.range(0));

  std::vector<EventEngine::Duration> delays(num_timers);
  std::vector<int> cancel_order(num_timers);
  for (int i = 0; i < num_timers; ++i) {
    delays[i] = std::chrono::hours(1) + std::chrono::milliseconds(i);
    cancel_order[i] = i;
  }
  if (shuffled) {
    std::mt19937 rng(42 + static_cast<uint32_t>(state.thread_index()));
    std::shuffle(delays.begin(), delays.end(), rng);
    std::shuffle(cancel_order.begin(), cancel_order.end(), rng);
  }

  std::vector<EventEngine::TaskHandle> handles(num_timers);
  for (auto _ : state) {
    for (int i = 0; i < num_timers; ++i) {
      handles[i] = engine->RunAfter(delays[i], []() {});
    }
    for (int i = 0; i < num_timers; ++i) {
      GRPC_CHECK(engine->Cancel(handles[cancel_order[i]]));
    }
  }

  state.SetItemsProcessed(state.iterations() * num_timers);
}

void BM_EventEngine_RunAfterCancel_InOrder(benchmark::State& state) {
  RunAfterCancelBench(state, /*shuffled=*/false);
}
BENCHMARK(BM_EventEngine_RunAfterCancel_InOrder)->Arg(16)->Arg(128)->Arg(1024);

void BM_EventEngine_RunAfterCancel_Shuffled(benchmark::State& state) {
  RunAfterCancelBench(state, /*shuffled=*/true);
}
BENCHMARK(BM_EventEngine_RunAfterCancel_Shuffled)->Arg(16)->Arg(128)->Arg(1024);

void BM_EventEngine_RunAfterCancel_MT(benchmark::State& state) {
  RunAfterCancelBench(state, /*shuffled=*/true);
}
BENCHMARK(BM_EventEngine_RunAfterCancel_MT)
    ->Arg(64)
    ->ThreadRange(1, 4)
    ->UseRealTime()
    ->MeasureProcessCPUTime();

// -----------------------------------------------------------------------------
// 5. EventEngine chained closure scheduling
// -----------------------------------------------------------------------------

class ChainedClosure final : public EventEngine::Closure {
 public:
  ChainedClosure(EventEngine* engine, int remaining,
                 grpc_core::Notification* done)
      : engine_(engine), remaining_(remaining), done_(done) {}

  void Run() override {
    if (remaining_-- == 0) {
      done_->Notify();
      return;
    }
    engine_->Run(this);
  }

 private:
  EventEngine* engine_;
  int remaining_;
  grpc_core::Notification* done_;
};

class BusyWorkChainedClosure final : public EventEngine::Closure {
 public:
  BusyWorkChainedClosure(EventEngine* engine, int remaining,
                         absl::Duration busy_work,
                         grpc_core::Notification* done)
      : engine_(engine),
        remaining_(remaining),
        busy_work_(busy_work),
        done_(done) {}

  void Run() override {
    if (remaining_.fetch_sub(1, std::memory_order_relaxed) > 0) {
      in_flight_.fetch_add(1, std::memory_order_relaxed);
      engine_->Run(this);
    }
    absl::Time deadline = absl::Now() + busy_work_;
    while (absl::Now() < deadline) {
    }
    benchmark::DoNotOptimize(deadline);
    if (in_flight_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      done_->Notify();
    }
  }

 private:
  EventEngine* engine_;
  std::atomic<int> remaining_;
  std::atomic<int> in_flight_{1};
  const absl::Duration busy_work_;
  grpc_core::Notification* done_;
};

void BM_EventEngine_ChainedRun(benchmark::State& state) {
  auto engine = GetDefaultEventEngine();
  const int batch = static_cast<int>(state.range(0));
  for (auto _ : state) {
    grpc_core::Notification done;
    ChainedClosure closure(engine.get(), batch, &done);
    engine->Run(&closure);
    done.WaitForNotification();
  }
  state.SetItemsProcessed(state.iterations() * batch);
}
BENCHMARK(BM_EventEngine_ChainedRun)
    ->Arg(256)
    ->ThreadRange(1, 4)
    ->UseRealTime()
    ->MeasureProcessCPUTime();

void BM_EventEngine_BusyWorkChainedRun(benchmark::State& state) {
  auto engine = GetDefaultEventEngine();
  const int batch = static_cast<int>(state.range(0));
  const absl::Duration busy_work = absl::Microseconds(state.range(1));
  for (auto _ : state) {
    grpc_core::Notification done;
    BusyWorkChainedClosure closure(engine.get(), batch, busy_work, &done);
    engine->Run(&closure);
    done.WaitForNotification();
  }
  state.SetItemsProcessed(state.iterations() * batch);
}
BENCHMARK(BM_EventEngine_BusyWorkChainedRun)
    ->Args({64, 5})
    ->ThreadRange(1, 4)
    ->UseRealTime()
    ->MeasureProcessCPUTime();

}  // namespace

// Some distros have RunSpecifiedBenchmarks under the benchmark namespace,
// and others do not. This allows us to support both modes.
namespace benchmark {
void RunTheBenchmarksNamespaced() { RunSpecifiedBenchmarks(); }
}  // namespace benchmark

int main(int argc, char** argv) {
  grpc::testing::TestEnvironment env(&argc, argv);
  LibraryInitializer libInit;
  benchmark::Initialize(&argc, argv);
  grpc::testing::InitTest(&argc, &argv, false);

  benchmark::RunTheBenchmarksNamespaced();
  return 0;
}
