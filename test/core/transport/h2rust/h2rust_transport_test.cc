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

#include <grpc/event_engine/memory_request.h>
#include <grpc/impl/channel_arg_names.h>
#include <grpc/slice.h>
#include <grpc/slice_buffer.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <tuple>
#include <type_traits>
#include <vector>

#include "src/core/call/metadata_batch.h"
#include "src/core/ext/transport/chttp2/transport/http2_status.h"
#include "src/core/ext/transport/h2rust/compat/h2rust_allocator.h"
#include "src/core/ext/transport/h2rust/compat/h2rust_call_state.h"
#include "src/core/ext/transport/h2rust/compat/h2rust_ffi.h"
#include "src/core/ext/transport/h2rust/compat/h2rust_platform.h"
#include "src/core/ext/transport/h2rust/compat/h2rust_scheduling.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/event_engine/default_event_engine.h"
#include "src/core/lib/promise/activity.h"
#include "src/core/lib/resource_quota/memory_quota.h"
#include "src/core/lib/resource_quota/resource_quota.h"
#include "src/core/lib/slice/slice.h"
#include "src/core/lib/slice/slice_buffer.h"
#include "test/core/test_util/test_config.h"
#include "gtest/gtest.h"
#include "absl/base/thread_annotations.h"
#include "absl/status/status.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

namespace grpc_core {
namespace h2rust {
namespace {

using ::grpc_event_engine::experimental::GetDefaultEventEngine;
using ::grpc_event_engine::experimental::MemoryRequest;

TEST(H2RustPlatformTest,
     FastServerMetadataPopulatesStatusContentTypeAndFromWire) {
  FastServerMd init_fast;
  init_fast.kind = FastServerMd::Kind::kInitOk;
  init_fast.accept_encoding = CompressionAlgorithmSet({GRPC_COMPRESS_GZIP});
  Slice peer = Slice::FromStaticString("ipv4:127.0.0.1:443");

  ServerMetadata md1;
  FillFastServerInitMd(md1, init_fast, &peer);
  EXPECT_EQ(md1.get(HttpStatusMetadata()), 200u);
  EXPECT_EQ(md1.get(ContentTypeMetadata()),
            ContentTypeMetadata::kApplicationGrpc);
  EXPECT_EQ(md1.get(GrpcAcceptEncodingMetadata()), init_fast.accept_encoding);

  ServerMetadata md2;
  FillFastServerInitMdMovePeer(md2, init_fast, peer.Ref());
  EXPECT_EQ(md2.get(HttpStatusMetadata()), 200u);
  EXPECT_EQ(md2.get(ContentTypeMetadata()),
            ContentTypeMetadata::kApplicationGrpc);

  ServerMetadata md3;
  FillFastServerInitMdStaticPeer(md3, init_fast, "peer", 4);
  EXPECT_EQ(md3.get(HttpStatusMetadata()), 200u);
  EXPECT_EQ(md3.get(ContentTypeMetadata()),
            ContentTypeMetadata::kApplicationGrpc);

  ServerMetadata trail;
  FillFastServerTrailOkMd(trail);
  EXPECT_EQ(trail.get(GrpcStatusMetadata()), GRPC_STATUS_OK);
  EXPECT_EQ(trail.get(GrpcStatusFromWire()), true);
}

TEST(H2RustPlatformTest, StatusFromHttp2ErrorMapping) {
  EXPECT_TRUE(
      StatusFromHttp2Error(H2ErrCode(http2::Http2ErrorCode::kNoError), "ok")
          .ok());
  EXPECT_EQ(
      StatusFromHttp2Error(H2ErrCode(http2::Http2ErrorCode::kCancel), "cancel")
          .code(),
      absl::StatusCode::kCancelled);
  EXPECT_EQ(StatusFromHttp2Error(
                H2ErrCode(http2::Http2ErrorCode::kRefusedStream), "refused")
                .code(),
            absl::StatusCode::kUnavailable);
  EXPECT_EQ(StatusFromHttp2Error(
                H2ErrCode(http2::Http2ErrorCode::kEnhanceYourCalm), "calm")
                .code(),
            absl::StatusCode::kResourceExhausted);
  EXPECT_EQ(StatusFromHttp2Error(
                H2ErrCode(http2::Http2ErrorCode::kInadequateSecurity), "sec")
                .code(),
            absl::StatusCode::kPermissionDenied);
  EXPECT_EQ(StatusFromHttp2Error(
                H2ErrCode(http2::Http2ErrorCode::kHTTP11Required), "h11")
                .code(),
            absl::StatusCode::kInternal);
  EXPECT_EQ(StatusFromHttp2Error(
                H2ErrCode(http2::Http2ErrorCode::kProtocolError), "proto")
                .code(),
            absl::StatusCode::kInternal);
}

TEST(H2RustPlatformTest, TryDetectHttp1ServerResponseFullAndSplit) {
  auto check = [](absl::string_view text) {
    grpc_slice_buffer sb;
    grpc_slice_buffer_init(&sb);
    grpc_slice_buffer_add(
        &sb, grpc_slice_from_copied_buffer(text.data(), text.size()));
    absl::Status st = TryDetectHttp1ServerResponse(&sb);
    grpc_slice_buffer_destroy(&sb);
    return st;
  };
  EXPECT_EQ(check("HTTP/1.1 404 Not Found\r\n").code(),
            absl::StatusCode::kUnimplemented);
  EXPECT_EQ(check("HTTP/1.1 503 Service Unavailable\r\n").code(),
            absl::StatusCode::kUnavailable);
  // 9-11 byte split response must still be detected as HTTP/1.x.
  EXPECT_EQ(check("HTTP/1.1 ").code(), absl::StatusCode::kUnknown);
  EXPECT_EQ(check("HTTP/1.0 50").code(), absl::StatusCode::kUnknown);
  // Non-HTTP/1.x bytes must return OK.
  EXPECT_TRUE(check("PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n").ok());
}

TEST(H2RustPlatformTest, TrailersOnlyDefaultInitMetadataCoalescing) {
  grpc_metadata_batch init_md;
  init_md.Set(HttpStatusMetadata(), 200);
  init_md.Set(ContentTypeMetadata(), ContentTypeMetadata::kApplicationGrpc);
  init_md.Set(GrpcAcceptEncodingMetadata(),
              CompressionAlgorithmSet({GRPC_COMPRESS_GZIP}));
  CountDefaultInitMdEncoder enc;
  init_md.Encode(&enc);
  EXPECT_TRUE(enc.ok);
  EXPECT_EQ(enc.count, init_md.count());

  // Adding a custom metadata key must disable Trailers-Only coalescing.
  init_md.Append("x-custom-key", Slice::FromStaticString("v"),
                 [](absl::string_view, const Slice&) {});
  CountDefaultInitMdEncoder enc2;
  init_md.Encode(&enc2);
  EXPECT_NE(enc2.count, init_md.count());

  // Non-200 HTTP status must disable Trailers-Only coalescing.
  grpc_metadata_batch non200;
  non200.Set(HttpStatusMetadata(), 502);
  CountDefaultInitMdEncoder enc3;
  non200.Encode(&enc3);
  EXPECT_FALSE(enc3.ok);
}

TEST(H2RustPlatformTest, TakeOutputSetsPingResetFlagOnDataHeadersWindowUpdate) {
  H2RustConfig cli_cfg =
      BuildRustConfig(ChannelArgs()
                          .Set(GRPC_ARG_HTTP2_STREAM_LOOKAHEAD_BYTES, 65535)
                          .Set(GRPC_ARG_HTTP2_MAX_FRAME_SIZE, 16384),
                      /*is_client=*/true, 0.0);
  cli_cfg.init_conn_window = 65535;
  H2RustHandle* cli = h2rust_new(&cli_cfg);
  ASSERT_NE(cli, nullptr);
  uint8_t* base = nullptr;
  uint8_t* data = nullptr;
  size_t len = 0;
  uint8_t inline_buf[256];
  // Initial preface + SETTINGS only (no conn WINDOW_UPDATE) -> no PING_RESET.
  uint8_t k0 = h2rust_prepare_and_take_output_or_inline(
      cli, &base, &data, &len, inline_buf, sizeof(inline_buf));
  EXPECT_EQ(k0 & 0x3fu, 2u);
  EXPECT_EQ(k0 & H2RUST_TAKE_FLAG_PING_RESET, 0u);

  // PING only -> no PING_RESET.
  (void)h2rust_send_ping(cli);
  uint8_t k1 = h2rust_prepare_and_take_output_or_inline(
      cli, &base, &data, &len, inline_buf, sizeof(inline_buf));
  EXPECT_EQ(k1 & 0x3fu, 2u);
  EXPECT_EQ(k1 & H2RUST_TAKE_FLAG_PING_RESET, 0u);

  // HEADERS -> sets H2RUST_TAKE_FLAG_PING_RESET.
  const uint8_t hdrs[] = {0x83, 0x86, 0x41, 0x01, 'a'};
  H2RustSlice hs{hdrs, sizeof(hdrs)};
  const uint32_t cid =
      H2RustClientStartWithHeaders(cli, &hs, 1, /*flush=*/true);
  EXPECT_NE(cid, 0u);
  uint8_t k2 = h2rust_prepare_and_take_output_or_inline(
      cli, &base, &data, &len, inline_buf, sizeof(inline_buf));
  EXPECT_EQ(k2 & 0x3fu, 2u);
  EXPECT_NE(k2 & H2RUST_TAKE_FLAG_PING_RESET, 0u);

  // DATA -> sets H2RUST_TAKE_FLAG_PING_RESET.
  const uint8_t body[] = {0x00, 0x00, 0x00, 0x00, 0x01, 'x'};
  H2RustSlice ds{body, sizeof(body)};
  H2RustClientSendSlices(cli, cid, &ds, 1, /*end_stream=*/false,
                         /*flush=*/true);
  uint8_t k3 = h2rust_prepare_and_take_output_or_inline(
      cli, &base, &data, &len, inline_buf, sizeof(inline_buf));
  EXPECT_EQ(k3 & 0x3fu, 2u);
  EXPECT_NE(k3 & H2RUST_TAKE_FLAG_PING_RESET, 0u);

  // WINDOW_UPDATE -> sets H2RUST_TAKE_FLAG_PING_RESET.
  H2RustUpdateFlowControlTargets(cli, 65535, 16384, 131072);
  (void)h2rust_flush(cli);
  uint8_t k4 = h2rust_prepare_and_take_output_or_inline(
      cli, &base, &data, &len, inline_buf, sizeof(inline_buf));
  EXPECT_EQ(k4 & 0x3fu, 2u);
  EXPECT_NE(k4 & H2RUST_TAKE_FLAG_PING_RESET, 0u);
  h2rust_free(cli);
}

TEST(H2RustAllocatorTest, LpmValidationAndMaxRecvLength) {
  // Valid 5-byte LPM header + 3-byte payload.
  const uint8_t valid[] = {0x00, 0x00, 0x00, 0x00, 0x03, 'a', 'b', 'c'};
  RawMsg raw;
  EXPECT_TRUE(
      TryParseSingleDirectRawMsg(nullptr, valid, sizeof(valid), raw, 1024));
  EXPECT_EQ(raw.payload_len, 3u);

  // Complete oversized frame falls off unary fast path, but ParseDirectRawMsgs
  // passes complete messages to MessageSizeFilter so per-method overrides work.
  EXPECT_FALSE(
      TryParseSingleDirectRawMsg(nullptr, valid, sizeof(valid), raw, 2));
  InlineRawMsgVec msgs;
  EXPECT_EQ(ParseDirectRawMsgs(nullptr, valid, sizeof(valid), msgs, 2),
            LpmStatus::kOk);
  EXPECT_EQ(msgs.size(), 1u);

  // Incomplete oversized frame must be rejected immediately with kTooLarge to
  // prevent unbounded buffering.
  const uint8_t oversized_partial[] = {0x00, 0x00, 0x00, 0x00, 0x10, 'a', 'b'};
  InlineRawMsgVec oversized_msgs;
  EXPECT_EQ(ParseDirectRawMsgs(nullptr, oversized_partial,
                               sizeof(oversized_partial), oversized_msgs, 2),
            LpmStatus::kTooLarge);

  // Invalid compressed flag > 1 -> bad framing.
  const uint8_t bad_cmp[] = {0x02, 0x00, 0x00, 0x00, 0x01, 'x'};
  EXPECT_FALSE(
      TryParseSingleDirectRawMsg(nullptr, bad_cmp, sizeof(bad_cmp), raw, 1024));
  InlineRawMsgVec bad_msgs;
  EXPECT_EQ(
      ParseDirectRawMsgs(nullptr, bad_cmp, sizeof(bad_cmp), bad_msgs, 1024),
      LpmStatus::kBadFraming);

  // Truncated trailing bytes within max_recv_msg_len -> bad framing.
  const uint8_t truncated[] = {0x00, 0x00, 0x00, 0x00, 0x04, 'a', 'b'};
  InlineRawMsgVec trunc_msgs;
  EXPECT_EQ(ParseDirectRawMsgs(nullptr, truncated, sizeof(truncated),
                               trunc_msgs, 1024),
            LpmStatus::kBadFraming);
}

TEST(H2RustAllocatorTest, BatchedQuotaAllocatorReserveFlushAndShutdownRace) {
  auto rq = MakeResourceQuota("h2rust_test_quota");
  auto inner = rq->memory_quota()->CreateMemoryAllocator("h2rust_test");
  auto batched =
      std::make_shared<BatchedQuotaMemoryAllocatorImpl>(std::move(inner));

  size_t r1 = batched->Reserve(MemoryRequest(1024));
  EXPECT_EQ(r1, 1024u);
  batched->Release(r1);
  batched->FlushCredits();

  // Concurrent reserve/release racing with Shutdown must not crash or succeed
  // after Shutdown completes.
  std::atomic<bool> go{false};
  std::thread worker([&]() {
    while (!go.load(std::memory_order_acquire)) {
    }
    for (int i = 0; i < 200; ++i) {
      size_t got = batched->Reserve(MemoryRequest(4096));
      if (got > 0) batched->Release(got);
    }
  });
  go.store(true, std::memory_order_release);
  batched->Shutdown();
  worker.join();
  EXPECT_EQ(batched->Reserve(MemoryRequest(1024)), 0u);
}

TEST(H2RustSchedulingTest, DispatchPumpWakesOnEventEngineWakesAllEntries) {
  class CountingWakeable final : public Wakeable {
   public:
    void Wakeup(WakeupMask) override {
      absl::MutexLock lock(mu_);
      ++wakes_;
      cv_.SignalAll();
    }
    void WakeupAsync(WakeupMask) override { Wakeup(0); }
    void Drop(WakeupMask) override {}
    std::string ActivityDebugTag(WakeupMask) const override {
      return "test_ee_dispatch";
    }
    int WaitUntil(int target, absl::Duration timeout) {
      absl::MutexLock lock(mu_);
      const absl::Time dl = absl::Now() + timeout;
      while (wakes_ < target) {
        if (cv_.WaitWithDeadline(&mu_, dl)) break;
      }
      return wakes_;
    }

   private:
    absl::Mutex mu_;
    absl::CondVar cv_;
    int wakes_ ABSL_GUARDED_BY(mu_) = 0;
  };
  constexpr int kCount = 40;  // Spans 3 chunks (16 + 16 + 8).
  CountingWakeable wakeable;
  std::vector<PendingPumpWake> wakes;
  wakes.reserve(kCount);
  for (int i = 0; i < kCount; ++i) {
    wakes.emplace_back(Waker(&wakeable, 0), nullptr);
  }
  auto ee = GetDefaultEventEngine();
  DispatchPumpWakesOnEventEngine(ee.get(), wakes.data(), wakes.size());
  EXPECT_EQ(wakeable.WaitUntil(kCount,
                               absl::Seconds(5 * grpc_test_slowdown_factor())),
            kCount);
}

TEST(H2RustPlatformTest, BuildRustConfigSecurityClampAndParity) {
  ChannelArgs args = ChannelArgs()
                         .Set(GRPC_ARG_SECURITY_FRAME_ALLOWED, true)
                         .Set(GRPC_ARG_MAX_SECURITY_FRAME_SIZE, 999999)
                         .Set(GRPC_ARG_HTTP2_INITIAL_SEQUENCE_NUMBER, 7);
  H2RustConfig cfg = BuildRustConfig(args, /*is_client=*/true, 0.0);
  EXPECT_EQ(cfg.allow_security_frame, 1);
  EXPECT_EQ(cfg.max_security_frame_size, 16384u);
  EXPECT_EQ(cfg.initial_sequence_number, 7u);

  // Invalid parity must be rejected (ignored -> 0): even on client, odd on
  // server.
  ChannelArgs bad_client =
      ChannelArgs().Set(GRPC_ARG_HTTP2_INITIAL_SEQUENCE_NUMBER, 8);
  EXPECT_EQ(BuildRustConfig(bad_client, /*is_client=*/true, 0.0)
                .initial_sequence_number,
            0u);
  ChannelArgs bad_server =
      ChannelArgs().Set(GRPC_ARG_HTTP2_INITIAL_SEQUENCE_NUMBER, 7);
  EXPECT_EQ(BuildRustConfig(bad_server, /*is_client=*/false, 0.0)
                .initial_sequence_number,
            0u);
  ChannelArgs ok_server =
      ChannelArgs().Set(GRPC_ARG_HTTP2_INITIAL_SEQUENCE_NUMBER, 8);
  EXPECT_EQ(BuildRustConfig(ok_server, /*is_client=*/false, 0.0)
                .initial_sequence_number,
            8u);
}

TEST(H2RustPlatformTest, ComputeBdpTargetWindowPressureCurve) {
  // Low pressure (< 0.2): at least 4 MiB.
  EXPECT_EQ(ComputeBdpTargetWindow(65536, 0.0), 4u * 1024u * 1024u);
  EXPECT_EQ(ComputeBdpTargetWindow(65536, 0.19), 4u * 1024u * 1024u);
  // Adjusted-to-BDP pressure (0.5): 2 * bdp_estimate = 131072 (power of 2).
  EXPECT_EQ(ComputeBdpTargetWindow(65536, 0.5), 131072u);
  // High pressure (>= 1.0): 0.
  EXPECT_EQ(ComputeBdpTargetWindow(65536, 1.0), 0u);
}

TEST(H2RustCallStateTest, SpscWaitingRepollSafetyAndNoHang) {
  static_assert(ClientCallCold::kFast0MaxBytes <= GRPC_SLICE_INLINED_SIZE);
  static_assert(ServerCallCold::kFast0MaxBytes <= GRPC_SLICE_INLINED_SIZE);

  class TestWakeable final : public Wakeable {
   public:
    void Wakeup(WakeupMask) override {
      absl::MutexLock lock(mu_);
      woken_ = true;
      cv_.Signal();
    }
    void WakeupAsync(WakeupMask) override { Wakeup(0); }
    void Drop(WakeupMask) override {}
    std::string ActivityDebugTag(WakeupMask) const override {
      return "test_spsc";
    }
    void TriggerSpuriousRepoll() {
      absl::MutexLock lock(mu_);
      woken_ = true;
      cv_.Signal();
    }
    bool WaitForWake(absl::Duration timeout) {
      absl::MutexLock lock(mu_);
      if (!woken_) {
        cv_.WaitWithTimeout(&mu_, timeout);
      }
      const bool was = woken_;
      woken_ = false;
      return was;
    }

   private:
    absl::Mutex mu_;
    absl::CondVar cv_;
    bool woken_ ABSL_GUARDED_BY(mu_) = false;
  };

  constexpr uint32_t kNumMsgs = 2000;

  // 1. ServerCallCold: exercise production TryPollFast0 /
  // TryTransitionFast0ToWaiting / TryDequeueSlow /
  // TryPublishWaitingAfterSlowMsg directly under concurrent pushes and spurious
  // Party re-polls in kSpscWaiting.
  {
    TestWakeable wakeable;
    auto* cold = new ServerCallCold();
    cold->pump_active = 1;
    auto pump_ref = cold->RefPump();

    // Deterministic check: calling TryDequeueSlow and TryPollFast0 in
    // kSpscWaiting must leave `spsc_state == kSpscWaiting` and never re-arm or
    // touch `waker`.
    auto arm_waker = [&]() {
      ASSERT_TRUE(cold->waker.is_unwakeable());
      new (&cold->waker) Waker(&wakeable, 0);
    };
    ServerCallCold::SlowDequeueResult init_step;
    cold->TryDequeueSlow(arm_waker, init_step);
    EXPECT_EQ(init_step.kind, ServerCallCold::SlowKind::kWaiting);
    EXPECT_TRUE(init_step.entered_waiting);
    EXPECT_EQ(cold->spsc_state.load(std::memory_order_acquire),
              ServerCallCold::kSpscWaiting);
    EXPECT_FALSE(cold->waker.is_unwakeable());
    EXPECT_EQ(cold->TryPollFast0(
                  [](uint8_t, uint8_t, uint32_t, const uint8_t*) { FAIL(); }),
              SpscFastStatus::kWaiting);
    ServerCallCold::SlowDequeueResult repoll_step;
    cold->TryDequeueSlow([&]() { FAIL() << "must not re-arm in kSpscWaiting"; },
                         repoll_step);
    EXPECT_EQ(repoll_step.kind, ServerCallCold::SlowKind::kWaiting);
    EXPECT_FALSE(repoll_step.entered_waiting);
    EXPECT_EQ(cold->spsc_state.load(std::memory_order_acquire),
              ServerCallCold::kSpscWaiting);
    // Verify Dekker arming helper observes kSpscWaiting as empty and
    // TryDequeueSlow / TryPublishWaitingAfterSlowMsg report need_drain_wakeup
    // under mu without requiring LOCK xchg on the store.
    EXPECT_TRUE(cold->ArmFcWakeupOnDrainAndCheckEmpty());
    EXPECT_EQ(cold->fc_wakeup_on_drain.load(std::memory_order_seq_cst), 1u);
    cold->spsc_state.store(ServerCallCold::kSpscSlowLocked,
                           std::memory_order_release);
    bool srv_need_wakeup = false;
    EXPECT_TRUE(
        cold->TryPublishWaitingAfterSlowMsg(arm_waker, &srv_need_wakeup));
    EXPECT_TRUE(srv_need_wakeup);
    cold->fc_wakeup_on_drain.store(0, std::memory_order_release);

    std::vector<uint32_t> received;
    received.reserve(kNumMsgs);

    std::thread consumer([&]() {
      auto poll_once = [&]() -> bool {
        uint32_t v = 0;
        const SpscFastStatus fs =
            cold->TryPollFast0([&](uint8_t len, uint8_t /*cmp*/,
                                   uint32_t /*defer*/, const uint8_t* bytes) {
              EXPECT_EQ(len, sizeof(uint32_t));
              std::memcpy(&v, bytes, sizeof(v));
            });
        if (fs == SpscFastStatus::kConsumedFast0) {
          received.push_back(v);
          if (cold->TryTransitionFast0ToWaiting(arm_waker)) {
            return false;
          }
          // Producer moved kSpscHasFast0 -> kSpscSlowFromFast0; fall into slow.
        } else if (fs == SpscFastStatus::kWaiting) {
          return false;
        }
        for (;;) {
          ServerCallCold::SlowDequeueResult step;
          cold->TryDequeueSlow(arm_waker, step);
          if (step.kind == ServerCallCold::SlowKind::kMessage) {
            uint32_t sv = 0;
            EXPECT_EQ(step.msg.payload_len, sizeof(uint32_t));
            std::memcpy(&sv, step.msg.payload.data.inlined.bytes, sizeof(sv));
            received.push_back(sv);
            if (step.waker_armed &&
                cold->TryPublishWaitingAfterSlowMsg(arm_waker)) {
              return false;
            }
            continue;
          }
          if (step.kind == ServerCallCold::SlowKind::kFinish) {
            return true;
          }
          return false;
        }
      };

      const absl::Time deadline =
          absl::Now() + absl::Seconds(5 * grpc_test_slowdown_factor());
      while (absl::Now() < deadline) {
        if (poll_once()) break;
        if (cold->spsc_state.load(std::memory_order_acquire) ==
            ServerCallCold::kSpscWaiting) {
          if (poll_once()) break;
        }
        wakeable.WaitForWake(absl::Milliseconds(10));
      }
    });

    for (uint32_t i = 0; i < kNumMsgs; ++i) {
      uint8_t buf[sizeof(uint32_t)];
      std::memcpy(buf, &i, sizeof(i));
      Waker w = cold->PushSmallFastSingle(/*compressed=*/false, buf,
                                          sizeof(buf), /*defer_bytes=*/0);
      w.Wakeup();
      if ((i & 31u) == 0) {
        wakeable.TriggerSpuriousRepoll();
      }
    }
    Waker fin_w = cold->PushFinish();
    fin_w.Wakeup();
    consumer.join();

    ASSERT_EQ(received.size(), static_cast<size_t>(kNumMsgs));
    for (uint32_t i = 0; i < kNumMsgs; ++i) {
      EXPECT_EQ(received[i], i);
    }
    pump_ref.reset();
    cold->OnTransportRelease();
  }

  // 2. ClientCallCold: exercise production TryPollFast0 /
  // TryTransitionFast0ToWaiting / TryDequeueSlow /
  // TryPublishWaitingAfterSlowMsg directly under concurrent pushes and spurious
  // Party re-polls.
  {
    TestWakeable wakeable;
    auto* cold = new ClientCallCold();
    cold->pump_active = 1;
    auto pump_ref = cold->RefPump();
    bool init_pushed = true;

    auto arm_waker = [&]() {
      ASSERT_TRUE(cold->waker.is_unwakeable());
      new (&cold->waker) Waker(&wakeable, 0);
    };
    ClientCallCold::SlowDequeueResult init_step;
    cold->TryDequeueSlow(arm_waker, init_pushed, init_step);
    EXPECT_EQ(init_step.kind, ClientCallCold::SlowKind::kWaiting);
    EXPECT_TRUE(init_step.entered_waiting);
    EXPECT_EQ(cold->spsc_state.load(std::memory_order_acquire),
              ClientCallCold::kSpscWaiting);
    EXPECT_EQ(cold->TryPollFast0(init_pushed, [](uint8_t, uint8_t, uint32_t,
                                                 const uint8_t*) { FAIL(); }),
              SpscFastStatus::kWaiting);
    ClientCallCold::SlowDequeueResult repoll_step;
    cold->TryDequeueSlow([&]() { FAIL() << "must not re-arm in kSpscWaiting"; },
                         init_pushed, repoll_step);
    EXPECT_EQ(repoll_step.kind, ClientCallCold::SlowKind::kWaiting);
    EXPECT_FALSE(repoll_step.entered_waiting);
    EXPECT_TRUE(cold->ArmFcWakeupOnDrainAndCheckEmpty());
    EXPECT_EQ(cold->fc_wakeup_on_drain.load(std::memory_order_seq_cst), 1u);
    cold->spsc_state.store(ClientCallCold::kSpscSlowLocked,
                           std::memory_order_release);
    bool cli_need_wakeup = false;
    EXPECT_TRUE(cold->TryPublishWaitingAfterSlowMsg(arm_waker, init_pushed,
                                                    &cli_need_wakeup));
    EXPECT_TRUE(cli_need_wakeup);
    cold->fc_wakeup_on_drain.store(0, std::memory_order_release);

    std::vector<uint32_t> received;
    received.reserve(kNumMsgs);

    std::thread consumer([&]() {
      auto poll_once = [&]() -> bool {
        uint32_t v = 0;
        const SpscFastStatus fs = cold->TryPollFast0(
            init_pushed, [&](uint8_t len, uint8_t /*cmp*/, uint32_t /*defer*/,
                             const uint8_t* bytes) {
              EXPECT_EQ(len, sizeof(uint32_t));
              std::memcpy(&v, bytes, sizeof(v));
            });
        if (fs == SpscFastStatus::kConsumedFast0) {
          received.push_back(v);
          if (cold->TryTransitionFast0ToWaiting(arm_waker)) {
            return false;
          }
        } else if (fs == SpscFastStatus::kWaiting) {
          return false;
        }
        for (;;) {
          ClientCallCold::SlowDequeueResult step;
          cold->TryDequeueSlow(arm_waker, init_pushed, step);
          if (step.kind == ClientCallCold::SlowKind::kMessage) {
            uint32_t sv = 0;
            EXPECT_EQ(step.msg.payload_len, sizeof(uint32_t));
            std::memcpy(&sv, step.msg.payload.data.inlined.bytes, sizeof(sv));
            received.push_back(sv);
            if (step.waker_armed &&
                cold->TryPublishWaitingAfterSlowMsg(arm_waker, init_pushed)) {
              return false;
            }
            continue;
          }
          if (step.kind == ClientCallCold::SlowKind::kTrailers) {
            return true;
          }
          return false;
        }
      };

      const absl::Time deadline =
          absl::Now() + absl::Seconds(5 * grpc_test_slowdown_factor());
      while (absl::Now() < deadline) {
        if (poll_once()) break;
        if (cold->spsc_state.load(std::memory_order_acquire) ==
            ClientCallCold::kSpscWaiting) {
          if (poll_once()) break;
        }
        wakeable.WaitForWake(absl::Milliseconds(10));
      }
    });

    for (uint32_t i = 0; i < kNumMsgs; ++i) {
      uint8_t buf[sizeof(uint32_t)];
      std::memcpy(buf, &i, sizeof(i));
      Waker w = cold->PushSmallFastSingle(/*compressed=*/false, buf,
                                          sizeof(buf), /*defer_bytes=*/0);
      w.Wakeup();
      if ((i & 31u) == 0) {
        wakeable.TriggerSpuriousRepoll();
      }
    }
    Waker tr_w = cold->PushTrailers(/*fast_ok=*/true, ServerMetadataHandle());
    tr_w.Wakeup();
    consumer.join();

    ASSERT_EQ(received.size(), static_cast<size_t>(kNumMsgs));
    for (uint32_t i = 0; i < kNumMsgs; ++i) {
      EXPECT_EQ(received[i], i);
    }
    pump_ref.reset();
    cold->OnTransportRelease();
  }
}

TEST(H2RustCallStateTest, PartialLpmSlowRecvFcBackpressureAndInFlightTracking) {
  constexpr uint32_t kStreamWin = 4u * 1024u * 1024u;
  constexpr uint32_t kConnWin = 16u * 1024u * 1024u;
  constexpr uint32_t kOneMib = 1024u * 1024u;

  // 1. Attack pattern: [1 MiB - 1] partial + [1 B] completing frame on a 4 MiB
  // window. Remaining window (3 MiB) can easily finish the 1 B tail, so NO
  // immediate credit may be issued on the partial chunk.
  const SlowRecvFcDecision partial_ok = ComputeSlowRecvFcDecision(
      /*on_read_loop=*/true, /*data_len=*/kOneMib - 1,
      /*completed_msg_bytes=*/0, /*prev_uncredited_recv=*/0,
      /*prev_uncredited_msg=*/0, /*stream_in_flight_recv_bytes=*/kOneMib - 1,
      /*stream_rem_win=*/kStreamWin - (kOneMib - 1),
      /*conn_rem_win=*/kConnWin - (kOneMib - 1), kStreamWin,
      /*has_queued_completed=*/false, /*min_progress=*/1);
  EXPECT_EQ(partial_ok.imm_bytes, 0u);
  EXPECT_EQ(partial_ok.defer_bytes, 0u);
  EXPECT_FALSE(partial_ok.blocked_partial_on_queued);
  EXPECT_EQ(partial_ok.next_uncredited_recv, kOneMib - 1);

  // Completing [1 B] frame + [500 B] start of next message: entire 1 MiB msg
  // is deferred until app consumes it; trailing 500 B partial stays uncredited.
  const SlowRecvFcDecision finish_plus_next = ComputeSlowRecvFcDecision(
      /*on_read_loop=*/true, /*data_len=*/501,
      /*completed_msg_bytes=*/kOneMib,
      /*prev_uncredited_recv=*/partial_ok.next_uncredited_recv,
      /*prev_uncredited_msg=*/partial_ok.next_uncredited_msg,
      /*stream_in_flight_recv_bytes=*/kOneMib + 500,
      /*stream_rem_win=*/kStreamWin - (kOneMib + 500),
      /*conn_rem_win=*/kConnWin - (kOneMib + 500), kStreamWin,
      /*has_queued_completed=*/false, /*min_progress=*/kOneMib - 500);
  EXPECT_EQ(finish_plus_next.defer_bytes, kOneMib);
  EXPECT_EQ(finish_plus_next.imm_bytes, 0u);
  EXPECT_FALSE(finish_plus_next.blocked_partial_on_queued);
  EXPECT_EQ(finish_plus_next.next_uncredited_recv, 500u);
  EXPECT_EQ(finish_plus_next.next_uncredited_msg, 0u);

  // 2. While a completed message is queued/deferred, partial LPM frames must
  // NEVER receive immediate credit even when min_progress > remaining window,
  // and must set `blocked_partial_on_queued` so drain re-evaluates FC.
  const SlowRecvFcDecision blocked_by_queued = ComputeSlowRecvFcDecision(
      /*on_read_loop=*/true, /*data_len=*/65536,
      /*completed_msg_bytes=*/0,
      /*prev_uncredited_recv=*/500, /*prev_uncredited_msg=*/0,
      /*stream_in_flight_recv_bytes=*/kOneMib + 500 + 65536,
      /*stream_rem_win=*/kStreamWin - (kOneMib + 500 + 65536),
      /*conn_rem_win=*/kConnWin - (kOneMib + 500 + 65536), kStreamWin,
      /*has_queued_completed=*/true, /*min_progress=*/8u * kOneMib);
  EXPECT_EQ(blocked_by_queued.imm_bytes, 0u);
  EXPECT_TRUE(blocked_by_queued.blocked_partial_on_queued);
  EXPECT_EQ(blocked_by_queued.next_uncredited_recv, 500u + 65536u);

  // Also blocked when has_queued_completed is false but deferred > 0 (message
  // blocked inside PushMessage waiting on app read).
  const SlowRecvFcDecision blocked_by_deferred = ComputeSlowRecvFcDecision(
      /*on_read_loop=*/true, /*data_len=*/65536,
      /*completed_msg_bytes=*/0,
      /*prev_uncredited_recv=*/500, /*prev_uncredited_msg=*/0,
      /*stream_in_flight_recv_bytes=*/kOneMib + 500 + 65536,
      /*stream_rem_win=*/kStreamWin - (kOneMib + 500 + 65536),
      /*conn_rem_win=*/kConnWin - (kOneMib + 500 + 65536), kStreamWin,
      /*has_queued_completed=*/false, /*min_progress=*/8u * kOneMib);
  EXPECT_EQ(blocked_by_deferred.imm_bytes, 0u);
  EXPECT_TRUE(blocked_by_deferred.blocked_partial_on_queued);
  EXPECT_EQ(blocked_by_deferred.next_uncredited_recv, 500u + 65536u);

  // 3. Single benign message larger than receive window (8 MiB on 4 MiB window)
  // with zero completed messages queued and deferred == 0: MUST credit partial
  // bytes so the single message completes without deadlock.
  const SlowRecvFcDecision huge_single_msg = ComputeSlowRecvFcDecision(
      /*on_read_loop=*/true, /*data_len=*/65536,
      /*completed_msg_bytes=*/0,
      /*prev_uncredited_recv=*/0, /*prev_uncredited_msg=*/0,
      /*stream_in_flight_recv_bytes=*/65536,
      /*stream_rem_win=*/kStreamWin - 65536,
      /*conn_rem_win=*/kConnWin - 65536, kStreamWin,
      /*has_queued_completed=*/false, /*min_progress=*/8u * kOneMib - 65536);
  EXPECT_EQ(huge_single_msg.imm_bytes, 65536u);
  EXPECT_FALSE(huge_single_msg.blocked_partial_on_queued);
  EXPECT_EQ(huge_single_msg.next_uncredited_recv, 0u);

  // 4. Edge branches: !on_read_loop, stream_init_win <= safe_prev_msg, and
  // (stream_init_win - safe_prev_msg) < min_progress (livelock prevention).
  const SlowRecvFcDecision off_loop = ComputeSlowRecvFcDecision(
      /*on_read_loop=*/false, /*data_len=*/1000, /*completed_msg_bytes=*/0,
      /*prev_uncredited_recv=*/500, /*prev_uncredited_msg=*/200,
      /*stream_in_flight_recv_bytes=*/1500, /*stream_rem_win=*/60000,
      /*conn_rem_win=*/60000, /*stream_init_win=*/65536,
      /*has_queued_completed=*/true, /*min_progress=*/10);
  EXPECT_EQ(off_loop.imm_bytes, 1500u);
  EXPECT_EQ(off_loop.next_uncredited_recv, 0u);

  const SlowRecvFcDecision init_le_prev = ComputeSlowRecvFcDecision(
      /*on_read_loop=*/true, /*data_len=*/500, /*completed_msg_bytes=*/0,
      /*prev_uncredited_recv=*/70000, /*prev_uncredited_msg=*/70000,
      /*stream_in_flight_recv_bytes=*/70500, /*stream_rem_win=*/0,
      /*conn_rem_win=*/kConnWin, /*stream_init_win=*/65536,
      /*has_queued_completed=*/false, /*min_progress=*/1000);
  EXPECT_EQ(init_le_prev.imm_bytes, 70500u);
  EXPECT_EQ(init_le_prev.next_uncredited_recv, 0u);

  // stream_init_win (65536) > safe_prev_msg (30000), but
  // stream_init_win - safe_prev_msg (35536) < min_progress (40000): must credit
  // all total_uncredited to prevent livelock.
  const SlowRecvFcDecision prev_starves_progress = ComputeSlowRecvFcDecision(
      /*on_read_loop=*/true, /*data_len=*/500, /*completed_msg_bytes=*/0,
      /*prev_uncredited_recv=*/30000, /*prev_uncredited_msg=*/30000,
      /*stream_in_flight_recv_bytes=*/30500, /*stream_rem_win=*/35036,
      /*conn_rem_win=*/kConnWin, /*stream_init_win=*/65536,
      /*has_queued_completed=*/false, /*min_progress=*/40000);
  EXPECT_EQ(prev_starves_progress.imm_bytes, 30500u);
  EXPECT_EQ(prev_starves_progress.next_uncredited_recv, 0u);
  EXPECT_EQ(prev_starves_progress.next_uncredited_msg, 0u);

  // 5. Pipelined mixed-size streaming (F11): small fast-FC Msg 1 (defer_bytes
  // == 0) queued while partial-LPM Msg 2 exhausts window -> blocked on queued
  // -> after Msg 1 drains (data_len == 0, has_queued == false), re-evaluation
  // releases imm_bytes immediately.
  const SlowRecvFcDecision mixed_blocked = ComputeSlowRecvFcDecision(
      /*on_read_loop=*/true, /*data_len=*/35536, /*completed_msg_bytes=*/0,
      /*prev_uncredited_recv=*/30000, /*prev_uncredited_msg=*/30000,
      /*stream_in_flight_recv_bytes=*/65536, /*stream_rem_win=*/0,
      /*conn_rem_win=*/kConnWin, /*stream_init_win=*/65536,
      /*has_queued_completed=*/true, /*min_progress=*/1000);
  EXPECT_EQ(mixed_blocked.imm_bytes, 0u);
  EXPECT_TRUE(mixed_blocked.blocked_partial_on_queued);
  const SlowRecvFcDecision mixed_after_drain = ComputeSlowRecvFcDecision(
      /*on_read_loop=*/true, /*data_len=*/0, /*completed_msg_bytes=*/0,
      /*prev_uncredited_recv=*/mixed_blocked.next_uncredited_recv,
      /*prev_uncredited_msg=*/mixed_blocked.next_uncredited_msg,
      /*stream_in_flight_recv_bytes=*/65536, /*stream_rem_win=*/0,
      /*conn_rem_win=*/kConnWin, /*stream_init_win=*/65536,
      /*has_queued_completed=*/false, /*min_progress=*/1000);
  EXPECT_EQ(mixed_after_drain.imm_bytes, 35536u);
  EXPECT_FALSE(mixed_after_drain.blocked_partial_on_queued);

  // 6. Second oversized message after fc_party_ drain (F1/F3/F11): Msg 1
  // (> win/2) deferred in fc_party_ blocks Msg 2 partial frames; once fc_party_
  // debits Msg 1's recv_bytes and decrements fc_queued_msg_ops to 0, Msg 2
  // immediately receives imm_bytes.
  constexpr uint32_t kMsg1Bytes = 40000;
  constexpr uint32_t kMsg2Part = 25536;
  const SlowRecvFcDecision fc_msg2_blocked = ComputeSlowRecvFcDecision(
      /*on_read_loop=*/true, /*data_len=*/kMsg2Part, /*completed_msg_bytes=*/0,
      /*prev_uncredited_recv=*/0, /*prev_uncredited_msg=*/0,
      /*stream_in_flight_recv_bytes=*/kMsg1Bytes + kMsg2Part,
      /*stream_rem_win=*/0, /*conn_rem_win=*/kConnWin,
      /*stream_init_win=*/65536, /*has_queued_completed=*/true,
      /*min_progress=*/50000);
  EXPECT_EQ(fc_msg2_blocked.imm_bytes, 0u);
  EXPECT_TRUE(fc_msg2_blocked.blocked_partial_on_queued);
  // After PollFcLoop debits kMsg1Bytes from recv_bytes and decrements
  // fc_queued_msg_ops to 0:
  const SlowRecvFcDecision fc_msg2_unblocked = ComputeSlowRecvFcDecision(
      /*on_read_loop=*/true, /*data_len=*/0, /*completed_msg_bytes=*/0,
      /*prev_uncredited_recv=*/fc_msg2_blocked.next_uncredited_recv,
      /*prev_uncredited_msg=*/fc_msg2_blocked.next_uncredited_msg,
      /*stream_in_flight_recv_bytes=*/kMsg2Part,
      /*stream_rem_win=*/kMsg1Bytes, /*conn_rem_win=*/kConnWin,
      /*stream_init_win=*/65536, /*has_queued_completed=*/false,
      /*min_progress=*/50000);
  EXPECT_EQ(fc_msg2_unblocked.imm_bytes, kMsg2Part);
  EXPECT_FALSE(fc_msg2_unblocked.blocked_partial_on_queued);

  // 7. HasQueuedMessages across kSpscWaiting, kSpscHasFast0,
  // kSpscSlowFromFast0, ring, and overflow (> kInlineCap) on BOTH
  // ClientCallCold & ServerCallCold.
  auto verify_has_queued = [](auto* cold) {
    using Cold = std::remove_pointer_t<decltype(cold)>;
    EXPECT_FALSE(cold->HasQueuedMessages());
    // kSpscWaiting -> false.
    cold->spsc_state.store(Cold::kSpscWaiting, std::memory_order_release);
    EXPECT_FALSE(cold->HasQueuedMessages());
    // kSpscHasFast0 via PushSmallFastSingle -> true.
    uint8_t byte = 42;
    (void)cold->PushSmallFastSingle(/*compressed=*/false, &byte, 1, 0);
    EXPECT_EQ(cold->spsc_state.load(std::memory_order_acquire),
              Cold::kSpscHasFast0);
    EXPECT_TRUE(cold->HasQueuedMessages());
    // PushSmallSlow while in kSpscHasFast0 moves to kSpscSlowFromFast0 -> true.
    (void)cold->PushSmallSlow(/*compressed=*/false, &byte, 1, 0);
    EXPECT_EQ(cold->spsc_state.load(std::memory_order_acquire),
              Cold::kSpscSlowFromFast0);
    EXPECT_TRUE(cold->HasQueuedMessages());
    // kSpscSlowLocked with ring items -> true.
    cold->spsc_state.store(Cold::kSpscSlowLocked, std::memory_order_release);
    EXPECT_TRUE(cold->HasQueuedMessages());
    // Overflow (> kInlineCap) -> true.
    for (size_t i = 0; i <= Cold::kInlineCap + 2; ++i) {
      (void)cold->PushSmallSlow(/*compressed=*/false, &byte, 1, 0);
    }
    EXPECT_TRUE(cold->HasQueuedMessages());
    cold->OnTransportRelease();
  };
  verify_has_queued(new ClientCallCold());
  verify_has_queued(new ServerCallCold());

  // 8. Real Rust FFI 4-frame 66,000 B message on 65,536 B stream window after
  // a prior un-announced (< init_win / 2) message (F2 regression test):
  // verifies Rust's WINDOW_UPDATE batching threshold cannot cause window
  // overestimation deadlock when ComputeSlowRecvFcDecision uses actual Rust
  // recv windows.
  H2RustConfig cli_cfg =
      BuildRustConfig(ChannelArgs()
                          .Set(GRPC_ARG_HTTP2_STREAM_LOOKAHEAD_BYTES, 65536)
                          .Set(GRPC_ARG_HTTP2_MAX_FRAME_SIZE, 16384),
                      /*is_client=*/true, 0.0);
  H2RustConfig srv_cfg =
      BuildRustConfig(ChannelArgs()
                          .Set(GRPC_ARG_HTTP2_STREAM_LOOKAHEAD_BYTES, 65536)
                          .Set(GRPC_ARG_HTTP2_MAX_FRAME_SIZE, 16384),
                      /*is_client=*/false, 0.0);
  H2RustHandle* cli = h2rust_new(&cli_cfg);
  H2RustHandle* srv = h2rust_new(&srv_cfg);
  ASSERT_NE(cli, nullptr);
  ASSERT_NE(srv, nullptr);
  H2RustSetServerReady(srv);

  struct FeedCtx {
    std::vector<std::tuple<uint32_t, uint32_t, uint64_t, size_t>> data_events;
  };
  auto on_ev = +[](void* ctx, const H2RustEvent* ev) {
    auto* f = static_cast<FeedCtx*>(ctx);
    if (ev->kind == H2RUST_EVENT_RECV_DATA) {
      f->data_events.emplace_back(ev->u32_a, ev->u32_b, ev->u64_a,
                                  ev->data_len);
    }
  };
  auto drain_to = [&](H2RustHandle* src, H2RustHandle* dst, FeedCtx* fctx) {
    for (;;) {
      h2rust_flush(src);
      uint8_t* base = nullptr;
      uint8_t* data = nullptr;
      size_t len = 0;
      uint8_t inline_buf[1024];
      uint8_t kind = h2rust_prepare_and_take_output_or_inline(
          src, &base, &data, &len, inline_buf, sizeof(inline_buf));
      uint8_t mode = kind & 0x3fu;
      if (mode == 0 || len == 0) break;
      const uint8_t* ptr = (mode == 2) ? inline_buf : data;
      H2RustReadBatch batch{};
      batch.event_cb = on_ev;
      batch.ctx = fctx;
      h2rust_feed_bytes_batched(dst, ptr, len, &batch, /*finish=*/1);
      if (mode == 1 && base != nullptr) {
        h2rust_free_output_buf(base);
      }
      H2RustEvent tmp{};
      while (h2rust_poll_event(dst, &tmp) != 0) {
      }
    }
  };
  auto pump_pair = [&](FeedCtx* srv_ctx, FeedCtx* cli_ctx) {
    for (int round = 0; round < 6; ++round) {
      drain_to(cli, srv, srv_ctx);
      drain_to(srv, cli, cli_ctx);
    }
  };
  FeedCtx srv_ctx;
  FeedCtx cli_ctx;
  pump_pair(&srv_ctx, &cli_ctx);

  // Open client stream 1.
  const uint8_t hdrs[] = {0x83, 0x86, 0x41, 0x01, 'a'};
  H2RustSlice hslice{hdrs, sizeof(hdrs)};
  const uint32_t cid =
      H2RustClientStartWithHeaders(cli, &hslice, 1, /*flush=*/true);
  ASSERT_NE(cid, 0u);
  pump_pair(&srv_ctx, &cli_ctx);

  // Prior 20,000 B message: consumed on server (< 65536 / 2), so Rust batches
  // WINDOW_UPDATE and actual stream_rem_win stays at 45,536 B.
  std::vector<uint8_t> prior(20000, 0x11);
  H2RustSlice pslice{prior.data(), prior.size()};
  H2RustClientSendSlices(cli, cid, &pslice, 1, /*end_stream=*/false,
                         /*flush=*/true);
  pump_pair(&srv_ctx, &cli_ctx);
  h2rust_stream_consumed(srv, /*sid=*/1, 20000);
  pump_pair(&srv_ctx, &cli_ctx);

  uint32_t s_rem = 0;
  uint32_t c_rem = 0;
  ASSERT_NE(h2rust_recv_windows(srv, /*sid=*/1, &s_rem, &c_rem), 0);
  EXPECT_EQ(s_rem, 65536u - 20000u);

  // Now send a 66,000 B message (5 B LPM + 65,995 B payload) across 4x16 KiB
  // + tail frames. Client stops when peer stream window hits 0 (after 45,536
  // B).
  std::vector<uint8_t> msg66k(66000, 0x22);
  msg66k[0] = 0;
  const uint32_t plen = 66000 - 5;
  msg66k[1] = static_cast<uint8_t>((plen >> 24) & 0xff);
  msg66k[2] = static_cast<uint8_t>((plen >> 16) & 0xff);
  msg66k[3] = static_cast<uint8_t>((plen >> 8) & 0xff);
  msg66k[4] = static_cast<uint8_t>(plen & 0xff);
  H2RustSlice mslice{msg66k.data(), msg66k.size()};
  H2RustClientSendSlices(cli, cid, &mslice, 1, /*end_stream=*/false,
                         /*flush=*/true);
  srv_ctx.data_events.clear();
  pump_pair(&srv_ctx, &cli_ctx);
  ASSERT_FALSE(srv_ctx.data_events.empty());

  // Feed arrived bytes into LpmDecoder and run ComputeSlowRecvFcDecision using
  // the actual Rust windows carried on H2RUST_EVENT_RECV_DATA.
  uint32_t total_arrived = 0;
  uint32_t last_s_rem = UINT32_MAX;
  uint32_t last_c_rem = UINT32_MAX;
  for (const auto& [sr, cr, has_wins, dlen] : srv_ctx.data_events) {
    EXPECT_NE(has_wins, 0u);
    total_arrived += static_cast<uint32_t>(dlen);
    last_s_rem = sr;
    last_c_rem = cr;
  }
  EXPECT_EQ(total_arrived, 45536u);
  EXPECT_EQ(last_s_rem, 0u);

  const uint32_t remaining_for_msg = 66000u - total_arrived;
  const SlowRecvFcDecision dec = ComputeSlowRecvFcDecision(
      /*on_read_loop=*/true, /*data_len=*/0, /*completed_msg_bytes=*/0,
      /*prev_uncredited_recv=*/total_arrived, /*prev_uncredited_msg=*/0,
      /*stream_in_flight_recv_bytes=*/total_arrived,
      /*stream_rem_win=*/last_s_rem, /*conn_rem_win=*/last_c_rem,
      /*stream_init_win=*/65536, /*has_queued_completed=*/false,
      /*min_progress=*/remaining_for_msg);
  EXPECT_EQ(dec.imm_bytes, total_arrived);
  EXPECT_FALSE(dec.blocked_partial_on_queued);

  // Credit Rust with imm_bytes -> Rust emits WINDOW_UPDATE -> client finishes
  // sending the remaining 20,464 B of the 66,000 B message without deadlock!
  h2rust_stream_consumed(srv, /*sid=*/1, dec.imm_bytes);
  srv_ctx.data_events.clear();
  pump_pair(&srv_ctx, &cli_ctx);
  uint32_t tail_arrived = 0;
  for (const auto& [sr, cr, flags, dlen] : srv_ctx.data_events) {
    (void)sr;
    (void)cr;
    (void)flags;
    tail_arrived += static_cast<uint32_t>(dlen);
  }
  EXPECT_EQ(total_arrived + tail_arrived, 66000u);
  EXPECT_EQ(h2rust_is_closed(srv), 0);
  EXPECT_EQ(h2rust_is_closed(cli), 0);

  h2rust_free(cli);
  h2rust_free(srv);
}

TEST(H2RustCallStateTest, PositiveInitialWindowShrinkUnblocksUncreditedStream) {
  constexpr uint32_t kInitWin = 4u * 1024u * 1024u;
  constexpr uint32_t kShrunkWin = 65536u;
  constexpr uint32_t kMsgBytes = 200u * 1024u;

  H2RustConfig cli_cfg =
      BuildRustConfig(ChannelArgs()
                          .Set(GRPC_ARG_HTTP2_STREAM_LOOKAHEAD_BYTES, kInitWin)
                          .Set(GRPC_ARG_HTTP2_MAX_FRAME_SIZE, 16384),
                      /*is_client=*/true, 0.0);
  H2RustConfig srv_cfg =
      BuildRustConfig(ChannelArgs()
                          .Set(GRPC_ARG_HTTP2_STREAM_LOOKAHEAD_BYTES, kInitWin)
                          .Set(GRPC_ARG_HTTP2_MAX_FRAME_SIZE, 16384),
                      /*is_client=*/false, 0.0);
  H2RustHandle* cli = h2rust_new(&cli_cfg);
  H2RustHandle* srv = h2rust_new(&srv_cfg);
  ASSERT_NE(cli, nullptr);
  ASSERT_NE(srv, nullptr);
  H2RustSetServerReady(srv);

  struct ShrinkCtx {
    uint32_t last_acked_init_win = 65535;
    uint32_t ack_events = 0;
    uint32_t total_data = 0;
  };
  auto on_ev = +[](void* ctx, const H2RustEvent* ev) {
    auto* c = static_cast<ShrinkCtx*>(ctx);
    if (ev->kind == H2RUST_EVENT_ACKED_HEADER_TABLE_SIZE) {
      c->last_acked_init_win = ev->u32_b;
      ++c->ack_events;
    } else if (ev->kind == H2RUST_EVENT_RECV_DATA) {
      c->total_data += static_cast<uint32_t>(ev->data_len);
    }
  };
  auto drain_to = [&](H2RustHandle* src, H2RustHandle* dst, ShrinkCtx* sctx) {
    for (;;) {
      h2rust_flush(src);
      uint8_t* base = nullptr;
      uint8_t* data = nullptr;
      size_t len = 0;
      uint8_t inline_buf[1024];
      uint8_t kind = h2rust_prepare_and_take_output_or_inline(
          src, &base, &data, &len, inline_buf, sizeof(inline_buf));
      uint8_t mode = kind & 0x3fu;
      if (mode == 0 || len == 0) break;
      const uint8_t* ptr = (mode == 2) ? inline_buf : data;
      H2RustReadBatch batch{};
      batch.event_cb = on_ev;
      batch.ctx = sctx;
      h2rust_feed_bytes_batched(dst, ptr, len, &batch, /*finish=*/1);
      if (mode == 1 && base != nullptr) {
        h2rust_free_output_buf(base);
      }
      H2RustEvent tmp{};
      while (h2rust_poll_event(dst, &tmp) != 0) {
        on_ev(sctx, &tmp);
      }
    }
  };
  auto pump_pair = [&](ShrinkCtx* srv_ctx, ShrinkCtx* cli_ctx) {
    for (int round = 0; round < 6; ++round) {
      drain_to(cli, srv, srv_ctx);
      drain_to(srv, cli, cli_ctx);
    }
  };

  ShrinkCtx srv_ctx;
  ShrinkCtx cli_ctx;
  pump_pair(&srv_ctx, &cli_ctx);
  EXPECT_EQ(srv_ctx.last_acked_init_win, kInitWin);

  // Open stream 1 and send a 200 KiB message (< 4 MiB / 2, fast-FC uncredited).
  const uint8_t hdrs[] = {0x83, 0x86, 0x41, 0x01, 'a'};
  H2RustSlice hslice{hdrs, sizeof(hdrs)};
  const uint32_t cid =
      H2RustClientStartWithHeaders(cli, &hslice, 1, /*flush=*/true);
  ASSERT_NE(cid, 0u);
  std::vector<uint8_t> msg1(kMsgBytes, 0x33);
  msg1[0] = 0;
  const uint32_t plen1 = kMsgBytes - kGrpcLpmHeaderSize;
  msg1[1] = static_cast<uint8_t>((plen1 >> 24) & 0xff);
  msg1[2] = static_cast<uint8_t>((plen1 >> 16) & 0xff);
  msg1[3] = static_cast<uint8_t>((plen1 >> 8) & 0xff);
  msg1[4] = static_cast<uint8_t>(plen1 & 0xff);
  H2RustSlice m1slice{msg1.data(), msg1.size()};
  H2RustClientSendSlices(cli, cid, &m1slice, 1, /*end_stream=*/false,
                         /*flush=*/true);
  pump_pair(&srv_ctx, &cli_ctx);
  ASSERT_EQ(srv_ctx.total_data, kMsgBytes);

  // Shrink server INITIAL_WINDOW_SIZE from 4 MiB down to positive 64 KiB (<
  // 200 KiB uncredited_recv_bytes).
  const uint32_t prev_acked = srv_ctx.last_acked_init_win;
  H2RustUpdateFlowControlTargets(srv, kShrunkWin, 16384, kShrunkWin * 4);
  pump_pair(&srv_ctx, &cli_ctx);
  EXPECT_EQ(srv_ctx.last_acked_init_win, kShrunkWin);
  EXPECT_LT(srv_ctx.last_acked_init_win, prev_acked);

  // Rust's stream receive window is now negative (65536 - 204800 <= 0), so
  // h2rust_recv_windows reports 0 and client cannot make progress until
  // uncredited bytes are released.
  uint32_t s_rem = UINT32_MAX;
  uint32_t c_rem = UINT32_MAX;
  ASSERT_NE(h2rust_recv_windows(srv, /*sid=*/1, &s_rem, &c_rem), 0);
  EXPECT_EQ(s_rem, 0u);

  // Client attempts to send a second 1024 B message — blocked while window <=
  // 0.
  srv_ctx.total_data = 0;
  std::vector<uint8_t> msg2(1024, 0x44);
  H2RustSlice m2slice{msg2.data(), msg2.size()};
  H2RustClientSendSlices(cli, cid, &m2slice, 1, /*end_stream=*/false,
                         /*flush=*/true);
  pump_pair(&srv_ctx, &cli_ctx);
  EXPECT_EQ(srv_ctx.total_data, 0u);

  // 1. If the mailbox still has queued messages, OOM backpressure MUST hold
  // (no immediate credit, blocked_partial_on_queued == true).
  const SlowRecvFcDecision queued_dec = ComputeSlowRecvFcDecision(
      /*on_read_loop=*/true, /*data_len=*/0, /*completed_msg_bytes=*/0,
      /*prev_uncredited_recv=*/kMsgBytes, /*prev_uncredited_msg=*/kMsgBytes,
      /*stream_in_flight_recv_bytes=*/kMsgBytes, /*stream_rem_win=*/s_rem,
      /*conn_rem_win=*/c_rem, /*stream_init_win=*/kShrunkWin,
      /*has_queued_completed=*/true, /*min_progress=*/kGrpcLpmHeaderSize);
  EXPECT_EQ(queued_dec.imm_bytes, 0u);
  EXPECT_TRUE(queued_dec.blocked_partial_on_queued);

  // 2. Once drained (has_queued_completed == false), OnStreamMailboxDrained /
  // ComputeSlowRecvFcDecision releases all kMsgBytes uncredited bytes,
  // emitting WINDOW_UPDATE and immediately unblocking msg2.
  const SlowRecvFcDecision drained_dec = ComputeSlowRecvFcDecision(
      /*on_read_loop=*/true, /*data_len=*/0, /*completed_msg_bytes=*/0,
      /*prev_uncredited_recv=*/kMsgBytes, /*prev_uncredited_msg=*/kMsgBytes,
      /*stream_in_flight_recv_bytes=*/kMsgBytes, /*stream_rem_win=*/s_rem,
      /*conn_rem_win=*/c_rem, /*stream_init_win=*/kShrunkWin,
      /*has_queued_completed=*/false, /*min_progress=*/kGrpcLpmHeaderSize);
  EXPECT_EQ(drained_dec.imm_bytes, kMsgBytes);
  EXPECT_FALSE(drained_dec.blocked_partial_on_queued);
  EXPECT_EQ(drained_dec.next_uncredited_recv, 0u);

  h2rust_stream_consumed(srv, /*sid=*/1, drained_dec.imm_bytes);
  pump_pair(&srv_ctx, &cli_ctx);
  EXPECT_EQ(srv_ctx.total_data, 1024u);
  EXPECT_EQ(h2rust_is_closed(srv), 0);
  EXPECT_EQ(h2rust_is_closed(cli), 0);

  h2rust_free(cli);
  h2rust_free(srv);
}

TEST(H2RustAllocatorTest,
     BatchedQuotaAllocatorAdaptiveChunkCapAndPostShutdownRelease) {
  auto rq = MakeResourceQuota("h2rust_batch_f_quota");
  auto inner = rq->memory_quota()->CreateMemoryAllocator("h2rust_batch_f");
  auto batched =
      std::make_shared<BatchedQuotaMemoryAllocatorImpl>(std::move(inner));

  // First light reservation pulls only kInitialChunkBytes (16 KiB) rather than
  // hoarding 256 KiB.
  EXPECT_EQ(batched->Reserve(MemoryRequest(1024)), 1024u);
  batched->Release(1024);
  const size_t flushed_light = batched->FlushCredits();
  EXPECT_EQ(flushed_light, BatchedQuotaMemoryAllocatorImpl::kInitialChunkBytes);
  EXPECT_EQ(batched->FlushCredits(), 0u);

  // Oversized Reserve(INT64_MAX + 1) must be rejected cleanly instead of
  // wrapping signed int64_t negative.
  EXPECT_EQ(
      batched->Reserve(MemoryRequest(static_cast<size_t>(INT64_MAX) + 1u)), 0u);

  // Large burst free must be capped at the current chunk size so credits are
  // immediately returned to the underlying MemoryQuota instead of hoarded.
  constexpr size_t kBurstBytes = 1024 * 1024;
  EXPECT_EQ(batched->Reserve(MemoryRequest(kBurstBytes)), kBurstBytes);
  batched->Release(kBurstBytes);
  const size_t flushed_after_burst = batched->FlushCredits();
  EXPECT_LE(flushed_after_burst, BatchedQuotaMemoryAllocatorImpl::kChunkBytes);

  // Post-Shutdown Release() must forward directly to inner_ instead of
  // dropping quota or hitting ~GrpcMemoryAllocatorImpl() assertion.
  const size_t held = batched->Reserve(MemoryRequest(4096));
  EXPECT_EQ(held, 4096u);
  batched->Shutdown();
  EXPECT_EQ(batched->Reserve(MemoryRequest(1024)), 0u);
  batched->Release(held);
}

TEST(H2RustPlatformTest, InternStaticPeerSliceOverflowAndHashLookup) {
  // Intern >512 unique peer strings to verify both hash-map deduplication and
  // the lock-free overflow fallback past the 512-entry cap.
  const std::string first_key = "ipv4:10.250.0.1:50051";
  Slice first_a = InternStaticPeerSlice(first_key);
  Slice first_b = InternStaticPeerSlice(first_key);
  EXPECT_EQ(first_a.as_string_view(), first_key);
  EXPECT_EQ(first_b.as_string_view(), first_key);

  for (int i = 0; i < 600; ++i) {
    std::string peer = "ipv4:10.251." + std::to_string(i / 256) + "." +
                       std::to_string(i % 256) + ":50051";
    Slice s = InternStaticPeerSlice(peer);
    EXPECT_EQ(s.as_string_view(), peer);
  }
  // Overflow key after cap is reached still returns a valid owning Slice.
  const std::string overflow_key = "ipv4:10.252.9.9:50051";
  Slice ov = InternStaticPeerSlice(overflow_key);
  EXPECT_EQ(ov.as_string_view(), overflow_key);
}

}  // namespace
}  // namespace h2rust
}  // namespace grpc_core

int main(int argc, char** argv) {
  grpc::testing::TestEnvironment env(&argc, argv);
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
