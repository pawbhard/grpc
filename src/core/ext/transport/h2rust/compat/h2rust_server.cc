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

void H2RustCore::SetCallDestination(
    RefCountedPtr<UnstartedCallDestination> destination) {
  PostLockWork post;
  bool start_read = false;
  size_t read_hint = kMinReadHintBytes;
  bool has_buffered = false;
  {
    MutexLock lock(mu_);
    if (closed_) return;
    call_destination_ = std::move(destination);
    H2RustSetServerReady(handle_);
    start_read = SpawnIoLoopsLocked(post, read_hint, has_buffered);
  }
  ExecutePostLockWork(post);
  if (start_read) {
    StartInitialReadLoop(read_hint, has_buffered);
  }
}

GPR_ATTRIBUTE_NOINLINE uint8_t H2RustCore::SubmitServerUnaryZcRawLocked(
    uint32_t sid, const uint8_t* init_ptr, size_t init_len, uint8_t lpm_flags,
    const SliceBuffer& payload, size_t payload_len, const uint8_t* trail_ptr,
    size_t trail_len, uint8_t ok_status, size_t& unary_pending_len,
    uint8_t& unary_has_events) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  ZcEmitCtx zctx{this, &payload};
  uint64_t packed = h2rust_server_send_unary_zc(
      handle_, sid, init_ptr, init_len, lpm_flags, payload_len, trail_ptr,
      trail_len, ok_status, &OnZcEmitChunk, &zctx);
  uint8_t ok = static_cast<uint8_t>(packed & 1u);
  if (ok != 0) {
    unary_has_events = static_cast<uint8_t>((packed >> 1) & 1u);
    unary_pending_len = pending_write_buf_len_;
  }
  return ok;
}

GPR_ATTRIBUTE_NOINLINE uint8_t H2RustCore::SubmitServerUnaryZcLocked(
    uint32_t sid, uint8_t lpm_flags, const SliceBuffer& payload,
    size_t payload_len, size_t& unary_pending_len, uint8_t& unary_has_events)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  return SubmitServerUnaryZcRawLocked(
      sid, server_init_cache_.bytes, server_init_cache_.len, lpm_flags, payload,
      payload_len, server_trail_ok_cache_, server_trail_ok_cache_len_,
      /*ok_status=*/1, unary_pending_len, unary_has_events);
}

GPR_ATTRIBUTE_NOINLINE uint8_t H2RustCore::TrySubmitServerUnaryZcUncachedLocked(
    uint32_t sid, ServerMetadataHandle& init_md,
    ServerMetadataHandle& trailing_md, bool simple_trail_ok, uint8_t lpm_flags,
    const SliceBuffer& payload, size_t total_len, size_t& unary_pending_len,
    uint8_t& unary_has_events, PostLockWork& post)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  const bool ok_status =
      trailing_md->get(GrpcStatusMetadata()).value_or(GRPC_STATUS_OK) ==
      GRPC_STATUS_OK;
  if (GPR_UNLIKELY(!ok_status && allow_tarpit_ &&
                   trailing_md->get_pointer(GrpcTarPit()) != nullptr)) {
    return 0;
  }
  if (h2rust_server_can_send_unary_zc(handle_, sid, total_len) == 0) {
    return 0;
  }
  auto abort_hpack_desync = [&]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    if (!closed_) {
      H2RustDisconnect(handle_,
                       H2ErrCode(http2::Http2ErrorCode::kCompressionError));
      if (GPR_UNLIKELY(h2rust_flush(handle_) != 0)) {
        DrainEventsLocked(post);
      }
      MaybeStartWriteLocked(post);
      MaybeDropEndpointLocked(post);
    }
  };
  auto copy_encode_buf =
      [&](uint8_t* stack_buf, size_t stack_cap, std::vector<uint8_t>& heap_buf,
          const uint8_t*& out_ptr, size_t& out_len)
          ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
            out_len = encode_buf_.Length();
            if (out_len <= stack_cap) {
              size_t pos = 0;
              for (size_t i = 0; i < encode_buf_.Count(); ++i) {
                const Slice& s = encode_buf_[i];
                std::memcpy(stack_buf + pos, s.data(), s.size());
                pos += s.size();
              }
              out_ptr = stack_buf;
            } else {
              heap_buf.resize(out_len);
              size_t pos = 0;
              for (size_t i = 0; i < encode_buf_.Count(); ++i) {
                const Slice& s = encode_buf_[i];
                std::memcpy(heap_buf.data() + pos, s.data(), s.size());
                pos += s.size();
              }
              out_ptr = heap_buf.data();
            }
            encode_buf_.Clear();
          };
  uint8_t init_stack[512];
  std::vector<uint8_t> init_heap;
  const uint8_t* init_ptr = nullptr;
  size_t init_len = 0;
  bool init_mutated = false;
  if (MatchesServerInitCache(*init_md)) {
    init_ptr = server_init_cache_.bytes;
    init_len = server_init_cache_.len;
  } else {
    if (!init_md->get(HttpStatusMetadata()).has_value()) {
      init_md->Set(HttpStatusMetadata(), 200);
    }
    if (!init_md->get(ContentTypeMetadata()).has_value()) {
      init_md->Set(ContentTypeMetadata(),
                   ContentTypeMetadata::kApplicationGrpc);
    }
    SliceVec sv;
    const bool all_idx = EncodeRawHeadersLocked(*init_md, sv, &init_mutated);
    if (all_idx && IsCacheableServerInitOk(*init_md)) {
      PopulateServerInitCache(*init_md);
    }
    copy_encode_buf(init_stack, sizeof(init_stack), init_heap, init_ptr,
                    init_len);
  }
  uint8_t trail_stack[512];
  std::vector<uint8_t> trail_heap;
  const uint8_t* trail_ptr = nullptr;
  size_t trail_len = 0;
  bool trail_mutated = false;
  if (simple_trail_ok && server_trail_ok_cache_len_ > 0) {
    trail_ptr = server_trail_ok_cache_;
    trail_len = server_trail_ok_cache_len_;
  } else {
    SliceVec sv;
    const bool all_idx =
        EncodeRawHeadersLocked(*trailing_md, sv, &trail_mutated);
    if (all_idx && simple_trail_ok) {
      CopyEncodeBufTo(server_trail_ok_cache_, &server_trail_ok_cache_len_);
    }
    if (encode_buf_.Count() == 1) {
      trail_ptr = encode_buf_[0].data();
      trail_len = encode_buf_[0].size();
    } else {
      copy_encode_buf(trail_stack, sizeof(trail_stack), trail_heap, trail_ptr,
                      trail_len);
    }
  }
  uint8_t ok = SubmitServerUnaryZcRawLocked(
      sid, init_ptr, init_len, lpm_flags, payload, total_len, trail_ptr,
      trail_len, ok_status ? 1 : 0, unary_pending_len, unary_has_events);
  encode_buf_.Clear();
  if (GPR_UNLIKELY(ok == 0 && (init_mutated || trail_mutated))) {
    abort_hpack_desync();
  }
  return ok;
}

GPR_ATTRIBUTE_NOINLINE uint8_t H2RustCore::SubmitServerUnaryNonContiguousLocked(
    uint32_t sid, const MessageHandle& msg, const SliceBuffer& payload,
    size_t& unary_pending_len, uint8_t& unary_has_events)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  const size_t total_len = payload.Length();
  if (GPR_UNLIKELY(total_len >= kZeroCopySendThresholdBytes &&
                   total_len <= size_t{UINT32_MAX})) {
    const uint8_t lpm_flags =
        (msg->flags() & GRPC_WRITE_INTERNAL_COMPRESS) != 0 ? 1 : 0;
    uint8_t ok = SubmitServerUnaryZcLocked(sid, lpm_flags, payload, total_len,
                                           unary_pending_len, unary_has_events);
    if (ok != 0) return ok;
  }
  uint8_t hdr[5];
  FillLpmHeader(msg, hdr);
  SliceVec data_sv;
  data_sv.Push(hdr, 5);
  data_sv.PushSliceBuffer(payload);
  H2RustSlice init_s{server_init_cache_.bytes, server_init_cache_.len};
  H2RustSlice trail_s{server_trail_ok_cache_, server_trail_ok_cache_len_};
  uint8_t ok = H2RustServerSendUnaryResponse(handle_, sid, &init_s, 1,
                                             data_sv.data(), data_sv.size(),
                                             &trail_s, 1, /*ok_status=*/true)
                   ? 1
                   : 0;
  unary_pending_len = h2rust_output_len(handle_);
  unary_has_events = 1;
  return ok;
}

void H2RustCore::SubmitServerUnary(uint32_t sid, uintptr_t init_tagged,
                                   uintptr_t msg_tagged,
                                   ServerMetadataHandle trailing_md) {
  ServerMetadataHandle init_md = UnpackServerMdTag(init_tagged);
  MessageHandle msg = UnpackMsgTag(msg_tagged);
  // Pre-mutex lookahead prefetch via immutable read-only pointer block:
  // hides cross-core mu_ and server_calls_ slot misses behind trailer/LPM
  // extraction and MutexLock acquisition.
  H2RUST_PREFETCH_WRITE(&mu_);
  if (ServerCallState* const sslots =
          server_slots_ro_.load(std::memory_order_acquire);
      GPR_LIKELY(sslots != nullptr)) {
    H2RUST_PREFETCH_WRITE(sslots + ((sid >> 1) & ServerCallTable::kMask));
  }
  // Pre-extract trailer check, LPM flags, and contiguous payload outside
  // `mu_`.
  const bool simple_trail_ok = IsSimpleServerTrailOk(*trailing_md);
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
  CallInitiator drop_init;
  ServerCallCold* drop_cold = nullptr;
  PostLockWork post;
  bool fallback_slow = false;
  {
    MutexLock lock(mu_);
    ServerCallState* ss = server_calls_.Find(sid);
    if (GPR_LIKELY(ss != nullptr && !ss->closed)) {
      CallTracer* call_tracer = nullptr;
      if (GPR_UNLIKELY(ss->has_call_tracer)) {
        Arena* const call_arena = ss->initiator.arena();
        call_tracer = call_arena != nullptr
                          ? call_arena->GetContext<CallTracer>()
                          : nullptr;
        if (call_tracer != nullptr) {
          MaybeQueueTcpCallTracerLocked(call_arena);
        }
      }
      if (GPR_LIKELY(simple_trail_ok && !ss->sent_init_md &&
                     server_trail_ok_cache_len_ > 0 &&
                     MatchesServerInitCache(*init_md))) {
        uint8_t unary_ok = 0;
        size_t unary_pending_len = 0;
        uint8_t unary_has_events = 0;
        if (GPR_LIKELY(fast_small)) {
          const H2RustServerUnaryReq req{server_init_cache_.bytes,
                                         server_init_cache_.len,
                                         fast_p_ptr,
                                         fast_p_len,
                                         server_trail_ok_cache_,
                                         server_trail_ok_cache_len_,
                                         lpm_flags,
                                         /*ok_status=*/1};
          const uint64_t packed =
              h2rust_server_send_unary_fast(handle_ro_, sid, &req);
          unary_ok = static_cast<uint8_t>(packed & 1u);
          unary_has_events = static_cast<uint8_t>((packed >> 1) & 1u);
          unary_pending_len = static_cast<size_t>(packed >> 2);
        } else {
          unary_ok = SubmitServerUnaryNonContiguousLocked(
              sid, msg, *payload, unary_pending_len, unary_has_events);
        }
        if (GPR_LIKELY(unary_ok != 0)) {
          if (GPR_UNLIKELY(call_tracer != nullptr)) {
            call_tracer->RecordOutgoingBytes(
                {27 + kGrpcLpmHeaderSize,
                 fast_small ? fast_p_len : payload->Length(),
                 static_cast<size_t>(server_init_cache_.len) +
                     server_trail_ok_cache_len_});
          }
          if (channelz_socket_ro_ != nullptr) {
            ++post.cz_msgs_sent;
            ++post.cz_streams_succeeded;
          }
          ss->sent_init_md = true;
          ss->closed = true;
          drop_init = std::move(ss->initiator);
          if (GPR_UNLIKELY(ss->cold != nullptr)) {
            ReleaseCallRecvBytesLocked(ss->cold);
            drop_cold = ss->cold.release();
          }
          server_calls_.Erase(sid);
          if (GPR_UNLIKELY(unary_has_events != 0)) {
            DrainEventsLocked(post);
          }
          if (GPR_UNLIKELY(!write_fast_coalesce_ok_ ||
                           server_calls_.ActiveWorkSize() == 0 ||
                           unary_pending_len >= kWriteCoalesceTargetBytes)) {
            MaybeStartWriteWithLenLocked(post, unary_pending_len);
          }
        } else {
          fallback_slow = true;
        }
      } else if (GPR_UNLIKELY(!ss->sent_init_md && !fast_small &&
                              payload->Length() >=
                                  kZeroCopySendThresholdBytes &&
                              payload->Length() <= size_t{UINT32_MAX})) {
        size_t unary_pending_len = 0;
        uint8_t unary_has_events = 0;
        uint8_t unary_ok = TrySubmitServerUnaryZcUncachedLocked(
            sid, init_md, trailing_md, simple_trail_ok, lpm_flags, *payload,
            payload->Length(), unary_pending_len, unary_has_events, post);
        if (GPR_LIKELY(unary_ok != 0)) {
          if (GPR_UNLIKELY(call_tracer != nullptr)) {
            call_tracer->RecordOutgoingBytes(
                {27 + kGrpcLpmHeaderSize, payload->Length(), 0});
          }
          if (channelz_socket_ro_ != nullptr) {
            ++post.cz_msgs_sent;
            if (trailing_md->get(GrpcStatusMetadata())
                    .value_or(GRPC_STATUS_OK) == GRPC_STATUS_OK) {
              ++post.cz_streams_succeeded;
            } else {
              ++post.cz_streams_failed;
            }
          }
          ss->sent_init_md = true;
          ss->closed = true;
          drop_init = std::move(ss->initiator);
          if (GPR_UNLIKELY(ss->cold != nullptr)) {
            ReleaseCallRecvBytesLocked(ss->cold);
            drop_cold = ss->cold.release();
          }
          server_calls_.Erase(sid);
          if (GPR_UNLIKELY(unary_has_events != 0)) {
            DrainEventsLocked(post);
          }
          MaybeStartWriteWithLenLocked(post, unary_pending_len);
        } else if (!closed_) {
          fallback_slow = true;
        }
      } else {
        fallback_slow = true;
      }
    }
  }
  if (GPR_UNLIKELY(fallback_slow)) {
    SubmitServerUnarySlow(sid, std::move(init_md), std::move(msg),
                          std::move(trailing_md));
    return;
  }
  if (GPR_UNLIKELY(drop_cold != nullptr)) {
    FinishServerUnaryCold(drop_cold);
  }
  ExecutePostLockWork(post);
}

void H2RustCore::SubmitServerBatch(
    uint32_t sid, std::optional<ServerMetadataHandle> init_md,
    const MsgBatch& msgs, std::optional<ServerMetadataHandle> trailing_md,
    std::shared_ptr<SendGate> gate) {
  // Hide server_calls_ L3 slot miss behind MutexLock acquisition.
  if (ServerCallState* const sslots =
          server_slots_ro_.load(std::memory_order_acquire);
      GPR_LIKELY(sslots != nullptr)) {
    H2RUST_PREFETCH_WRITE(sslots + ((sid >> 1) & ServerCallTable::kMask));
  }
  const bool maybe_unary = init_md.has_value() && msgs.size() == 1 &&
                           trailing_md.has_value() &&
                           IsSimpleServerTrailOk(**trailing_md);
  uint8_t lpm_flags = 0;
  const uint8_t* fast_p_ptr = nullptr;
  size_t fast_p_len = 0;
  bool fast_contiguous = false;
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
  // Declared BEFORE `mu_` lock so destroyed CallInitiator / SendGate /
  // Metadata / Messages are always freed strictly OUTSIDE `mu_` on the
  // allocating server thread.
  CallInitiator drop_init;
  std::shared_ptr<SendGate> close_gate;
  PostLockWork post;
  {
    MutexLock lock(mu_);
    ServerCallState* ss = server_calls_.Find(sid);
    if (ss == nullptr || ss->closed) {
      close_gate = std::move(gate);
    } else {
      if (gate != nullptr) ss->EnsureCold().gate = std::move(gate);
      bool done_unary = false;
      size_t unary_pending_len = 0;
      uint8_t unary_has_events = 1;
      if (init_md.has_value()) {
        if (GPR_LIKELY(maybe_unary && !ss->sent_init_md &&
                       server_trail_ok_cache_len_ > 0 &&
                       MatchesServerInitCache(**init_md))) {
          uint8_t unary_ok = 0;
          if (GPR_LIKELY(fast_contiguous)) {
            const H2RustServerUnaryReq req{server_init_cache_.bytes,
                                           server_init_cache_.len,
                                           fast_p_ptr,
                                           fast_p_len,
                                           server_trail_ok_cache_,
                                           server_trail_ok_cache_len_,
                                           lpm_flags,
                                           /*ok_status=*/1};
            const uint64_t packed =
                h2rust_server_send_unary_fast(handle_ro_, sid, &req);
            unary_ok = static_cast<uint8_t>(packed & 1u);
            unary_has_events = static_cast<uint8_t>((packed >> 1) & 1u);
            unary_pending_len = static_cast<size_t>(packed >> 2);
          } else {
            uint8_t hdr[5];
            FillLpmHeader(msgs.first, hdr);
            SliceVec data_sv;
            data_sv.Push(hdr, 5);
            data_sv.PushSliceBuffer(*msgs.first->payload());
            H2RustSlice init_s{server_init_cache_.bytes,
                               server_init_cache_.len};
            H2RustSlice trail_s{server_trail_ok_cache_,
                                server_trail_ok_cache_len_};
            unary_ok = H2RustServerSendUnaryResponse(
                           handle_, sid, &init_s, 1, data_sv.data(),
                           data_sv.size(), &trail_s, 1, /*ok_status=*/true)
                           ? 1
                           : 0;
            unary_pending_len = h2rust_output_len(handle_);
            unary_has_events = 1;
          }
          if (unary_ok != 0) {
            if (GPR_UNLIKELY(ss->has_call_tracer)) {
              RecordCallOutgoingBytes(
                  ss->initiator.arena(), 27 + kGrpcLpmHeaderSize,
                  msgs.first->payload()->Length(),
                  static_cast<size_t>(server_init_cache_.len) +
                      server_trail_ok_cache_len_);
            }
            if (GPR_UNLIKELY(channelz_socket_ro_ != nullptr)) {
              channelz_socket_ro_->RecordMessagesSent(1);
              channelz_socket_ro_->RecordStreamSucceeded();
            }
            ss->sent_init_md = true;
            ss->closed = true;
            drop_init = std::move(ss->initiator);
            if (ss->cold != nullptr) {
              ReleaseCallRecvBytesLocked(ss->cold);
              close_gate = std::move(ss->cold->gate);
              if (ss->cold != nullptr) {
                post.PushAction(
                    [c = std::move(ss->cold)]() mutable { c.reset(); });
              }
            }
            server_calls_.Erase(sid);
            done_unary = true;
          }
        }
        // Match chttp2 CountDefaultMetadataEncoder +
        // TrailersOnlyMetadataEncoder (writing.cc): allow typed default
        // initial headers (including GrpcAcceptEncodingMetadata set by
        // ServerCompressionFilter) to coalesce into Trailers-Only for A6
        // retry parity, transferring kTransferOnTrailersOnly traits.
        bool can_coalesce_trailers_only = false;
        if (!done_unary && msgs.empty() && trailing_md.has_value() &&
            !ss->sent_init_md) {
          CountDefaultInitMdEncoder enc;
          (*init_md)->Encode(&enc);
          if (enc.ok && enc.count == (*init_md)->count()) {
            TrailersOnlyMetadataEncoder xfer{trailing_md->get()};
            (*init_md)->Encode(&xfer);
            can_coalesce_trailers_only = true;
          }
        }
        if (!done_unary && !can_coalesce_trailers_only && !closed_ &&
            !ss->sent_init_md && H2RustServerCanSendInitNow(handle_, sid)) {
          if (!(*init_md)->get(HttpStatusMetadata()).has_value()) {
            (*init_md)->Set(HttpStatusMetadata(), 200);
          }
          if (!(*init_md)->get(ContentTypeMetadata()).has_value()) {
            (*init_md)->Set(ContentTypeMetadata(),
                            ContentTypeMetadata::kApplicationGrpc);
          }
          if (MatchesServerInitCache(**init_md)) {
            H2RustSlice s{server_init_cache_.bytes, server_init_cache_.len};
            if (H2RustServerSendInitHeaders(handle_, sid, &s, 1,
                                            /*flush=*/false)) {
              ss->sent_init_md = true;
            }
          } else {
            SliceVec sv;
            const bool all_idx = EncodeRawHeadersLocked(**init_md, sv);
            if (all_idx && IsCacheableServerInitOk(**init_md)) {
              PopulateServerInitCache(**init_md);
            }
            const bool sent_ok = H2RustServerSendInitHeaders(
                handle_, sid, sv.data(), sv.size(), /*flush=*/false);
            encode_buf_.Clear();
            if (GPR_LIKELY(sent_ok)) {
              ss->sent_init_md = true;
            } else if (GPR_UNLIKELY(!all_idx)) {
              H2RustDisconnect(
                  handle_, H2ErrCode(http2::Http2ErrorCode::kCompressionError));
            }
          }
        }
      }
      bool all_buffered = (!done_unary && !init_md.has_value() &&
                           !trailing_md.has_value() && msgs.size() > 0);
      if (!done_unary) {
        size_t sent_data_bytes = 0;
        msgs.ForEach([&](const MessageHandle& m)
                         ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
                           const uint32_t mf = m->flags();
                           if ((mf & GRPC_WRITE_BUFFER_HINT) == 0 ||
                               (mf & GRPC_WRITE_THROUGH) != 0) {
                             all_buffered = false;
                           }
                           sent_data_bytes += m->payload()->Length();
                           SendServerMessageSlicesLocked(sid, m, /*flush=*/0);
                         });
        if (msgs.size() > 0) {
          if (GPR_UNLIKELY(ss->has_call_tracer)) {
            RecordCallOutgoingBytes(ss->initiator.arena(),
                                    msgs.size() * (9 + kGrpcLpmHeaderSize),
                                    sent_data_bytes, 0);
          }
          if (GPR_UNLIKELY(channelz_socket_ro_ != nullptr)) {
            channelz_socket_ro_->RecordMessagesSent(
                static_cast<uint32_t>(msgs.size()));
          }
        }
        if (msgs.size() > 0 && !trailing_md.has_value()) {
          RecordCallConcurrencyLocked(server_calls_.size(),
                                      server_calls_.ActiveWorkSize());
          server_calls_.OnStreamMsgSent(*ss,
                                        static_cast<uint32_t>(msgs.size()));
          if (!init_md.has_value()) {
            MarkStreamingWriteLocked();
          }
        }
        if (trailing_md.has_value()) {
          auto& md = *trailing_md;
          const bool ok =
              md->get(GrpcStatusMetadata()).value_or(GRPC_STATUS_OK) ==
              GRPC_STATUS_OK;
          if (GPR_UNLIKELY(channelz_socket_ro_ != nullptr)) {
            if (ok) {
              channelz_socket_ro_->RecordStreamSucceeded();
            } else {
              channelz_socket_ro_->RecordStreamFailed();
            }
          }
          const bool is_to = !ss->sent_init_md;
          if (is_to) {
            if (!md->get(HttpStatusMetadata()).has_value()) {
              md->Set(HttpStatusMetadata(), 200);
            }
            if (!md->get(ContentTypeMetadata()).has_value()) {
              md->Set(ContentTypeMetadata(),
                      ContentTypeMetadata::kApplicationGrpc);
            }
          }
          if (GPR_UNLIKELY(!ok && allow_tarpit_ &&
                           md->get_pointer(GrpcTarPit()) != nullptr)) {
            ss->closed = true;
            drop_init = std::move(ss->initiator);
            if (ss->cold != nullptr) {
              ReleaseCallRecvBytesLocked(ss->cold);
              close_gate = std::move(ss->cold->gate);
              post.PushAction(
                  [c = std::move(ss->cold)]() mutable { c.reset(); });
            }
            server_calls_.Erase(sid);
            H2RustAdjustExtraStreams(handle_, +1);
            const Duration delay = TarpitDuration(min_tarpit_duration_ms_,
                                                  max_tarpit_duration_ms_);
            post.PushAction([self = Ref(), sid, md = std::move(md), is_to,
                             delay]() mutable {
              self->event_engine_->RunAfter(
                  delay, [self, sid, md = std::move(md), is_to]() mutable {
                    ExecCtx exec_ctx;
                    self->FinishTarpittedServerTrailers(sid, std::move(md),
                                                        is_to);
                  });
            });
          } else if (H2RustServerCanSendTrailersNow(handle_, sid)) {
            ss->closed = true;
            drop_init = std::move(ss->initiator);
            if (ss->cold != nullptr) {
              ReleaseCallRecvBytesLocked(ss->cold);
              close_gate = std::move(ss->cold->gate);
              post.PushAction(
                  [c = std::move(ss->cold)]() mutable { c.reset(); });
            }
            if (!is_to && server_trail_ok_cache_len_ > 0 &&
                IsSimpleServerTrailOk(*md)) {
              H2RustSlice s{server_trail_ok_cache_, server_trail_ok_cache_len_};
              H2RustServerSendTrailers(handle_, sid, &s, 1, ok,
                                       /*trailers_only=*/false,
                                       /*flush=*/false);
            } else {
              SliceVec sv;
              const bool all_idx = EncodeRawHeadersLocked(*md, sv);
              if (!is_to && all_idx && IsSimpleServerTrailOk(*md)) {
                CopyEncodeBufTo(server_trail_ok_cache_,
                                &server_trail_ok_cache_len_);
              }
              const bool sent_ok = H2RustServerSendTrailers(
                  handle_, sid, sv.data(), sv.size(), ok, is_to,
                  /*flush=*/false);
              encode_buf_.Clear();
              if (GPR_UNLIKELY(!sent_ok && !all_idx)) {
                H2RustDisconnect(
                    handle_,
                    H2ErrCode(http2::Http2ErrorCode::kCompressionError));
              }
            }
            server_calls_.Erase(sid);
          } else {
            auto& cold = ss->EnsureCold();
            cold.pending_trailers = std::move(md);
            cold.pending_trailers_ok = ok;
            cold.pending_trailers_only = is_to;
            H2RustServerQueueTrailers(handle_, sid, is_to);
          }
        } else if (ss->cold != nullptr && ss->cold->gate != nullptr) {
          UpdateSendGateBufferedLocked(*ss->cold->gate, sid);
        }
      }
      if (GPR_LIKELY(done_unary)) {
        if (GPR_UNLIKELY(unary_has_events != 0)) {
          DrainEventsLocked(post);
        }
        if (GPR_UNLIKELY(!write_fast_coalesce_ok_ || server_calls_.empty() ||
                         unary_pending_len >= kWriteCoalesceTargetBytes)) {
          MaybeStartWriteWithLenLocked(post, unary_pending_len);
        }
      } else {
        if (GPR_UNLIKELY(h2rust_flush(handle_) != 0)) {
          DrainEventsLocked(post);
        }
        const bool suppress_flush =
            all_buffered && !force_flush_write_ &&
            h2rust_output_len(handle_) < write_buffer_size_ &&
            h2rust_has_urgent_control(handle_) == 0 &&
            h2rust_stream_send_buffered(handle_, sid) <
                std::min(write_buffer_size_, kSendHighWaterBytes);
        if (!suppress_flush) {
          MaybeStartWriteLocked(post);
        }
      }
      MaybeDropEndpointLocked(post);
    }
  }
  if (close_gate != nullptr) close_gate->NotifyClosed();
  ExecutePostLockWork(post);
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::SendServerLpmTooLargeTrailersLocked(
    uint32_t sid, bool sent_init_md, uint32_t max_len)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (closed_) return;
  if (!H2RustServerCanCancelWithTrailers(handle_ro_, sid)) {
    h2rust_stream_cancel(handle_ro_, sid,
                         H2ErrCode(http2::Http2ErrorCode::kCancel), nullptr, 0);
    return;
  }
  grpc_metadata_batch trail_md;
  if (!sent_init_md) {
    trail_md.Set(HttpStatusMetadata(), 200);
    trail_md.Set(ContentTypeMetadata(), ContentTypeMetadata::kApplicationGrpc);
  }
  trail_md.Set(GrpcStatusMetadata(), GRPC_STATUS_RESOURCE_EXHAUSTED);
  trail_md.Set(
      GrpcMessageMetadata(),
      Slice::FromCopiedString(absl::StrCat(
          "SERVER: Received message larger than max (", max_len, ")")));
  SliceVec sv;
  bool mutates_table = false;
  EncodeRawHeadersLocked(trail_md, sv, &mutates_table);
  std::string encoded = encode_buf_.JoinIntoString();
  encode_buf_.Clear();
  const uint8_t emitted = h2rust_stream_cancel(
      handle_ro_, sid, H2ErrCode(http2::Http2ErrorCode::kCancel),
      reinterpret_cast<const uint8_t*>(encoded.data()), encoded.size());
  if (GPR_UNLIKELY(emitted == 0 && mutates_table)) {
    H2RustDisconnect(handle_ro_,
                     H2ErrCode(http2::Http2ErrorCode::kCompressionError));
  }
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::SpawnServerOutboundWithPump(
    uint32_t sid, CallInitiator initiator, UnstartedCallHandler handler,
    PumpRefPtr<ServerCallCold> pump) {
  SpawnServerOutbound(sid, initiator, std::move(handler), nullptr,
                      /*eos=*/false);
  SpawnServerRecvPump(sid, std::move(initiator), std::move(pump));
}

void H2RustCore::SpawnServerOutbound(uint32_t sid, CallInitiator initiator,
                                     UnstartedCallHandler handler,
                                     Message* unary_msg_raw, bool eos) {
  using PullInitProm =
      decltype(std::declval<CallInitiator&>().PullServerInitialMetadata());
  using PullMsgProm = decltype(std::declval<CallInitiator&>().PullMessage());
  using PullTrailProm =
      decltype(std::declval<CallInitiator&>().PullServerTrailingMetadata());
  static_assert(alignof(grpc_metadata_batch) >= 4);
  static_assert(alignof(Message) >= 4);
  struct alignas(64) ServerStreamCold {
    // Cache line 0 (<= 64 B): steady-state streaming PullMsgProm ONLY.
    // Cold metadata/fallback fields sit at offset >= 64 and are never
    // touched during steady-state streaming send polls.
    union PullMsgSlot {
      PullMsgSlot() {}
      ~PullMsgSlot() {}
      PullMsgProm pull_msg;
    } msg_slot;

    alignas(64) ServerMetadataHandle init_md;
    MessageHandle pending_msg;
    std::shared_ptr<SendGate> gate;
    std::vector<MessageHandle> extra_msgs;
    size_t total_sent_bytes = 0;
    std::optional<PullTrailProm> pull_trail;
  };
  static_assert(alignof(ServerStreamCold) >= 4);
  static_assert(sizeof(ServerStreamCold::PullMsgSlot) <= 64,
                "ServerStreamCold PullMsgProm must fit in a single cache line");

  // Compact server outbound promise: bit-tagged init_or_cold + msg_tagged
  // remove 32 B of metadata/message/cold pointer overhead, and keeping
  // PullMsgProm stack-local (parked in ServerStreamCold only when Pending
  // on streaming) eliminates prom_kind=2 state churn on Polls #2/#4 and
  // shrinks ParticipantImpl from 160 B (176 B chunk) down to <=128 B.
  struct ServerOutboundPoll {
    RefCountedPtr<H2RustCore> self;
    CallInitiator init;
    // bit 1 == 1 => ServerStreamCold*, bit 1 == 0 => grpc_metadata_batch*
    // with bit 0 = PooledDeleter::has_freelist().
    uintptr_t init_or_cold = 0;
    // Message* with bit 0 = PooledDeleter::has_freelist().
    uintptr_t msg_tagged = 0;
    uint32_t sid;
    uint8_t prom_kind = 0;  // 0 = none, 1 = pull_init
    uint8_t coalesce_yields = 0;
    uint8_t flags = 0;  // bit0=got_init, bit1=msgs_done, bit2=sent_init
    union PromUnion {
      PromUnion() {}
      ~PromUnion() {}
      PullInitProm pull_init;
    } prom;

    enum : uint8_t {
      kGotInit = 1u << 0,
      kMsgsDone = 1u << 1,
      kSentInit = 1u << 2,
      kSteadyStreamFast = 1u << 3,
      kColdHasPullMsg = 1u << 4,
    };

    GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION static uintptr_t PackServerMd(
        ServerMetadataHandle&& h) {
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
        ServerStreamCold* c) {
      return reinterpret_cast<uintptr_t>(c) | uintptr_t{2};
    }

    bool IsCold() const { return (init_or_cold & uintptr_t{2}) != 0; }

    ServerStreamCold* ColdPtr() const {
      return reinterpret_cast<ServerStreamCold*>(init_or_cold & ~uintptr_t{3});
    }

    ServerOutboundPoll(RefCountedPtr<H2RustCore> s, uint32_t id,
                       CallInitiator ci) noexcept
        : self(std::move(s)), init(std::move(ci)), sid(id) {}

    ServerOutboundPoll(ServerOutboundPoll&& o) noexcept
        : self(std::move(o.self)), init(std::move(o.init)), sid(o.sid) {
      GRPC_DCHECK_EQ(o.prom_kind, 0);
      GRPC_DCHECK_EQ(o.init_or_cold, 0u);
      GRPC_DCHECK_EQ(o.msg_tagged, 0u);
    }

    ServerOutboundPoll(const ServerOutboundPoll&) = delete;
    ServerOutboundPoll& operator=(const ServerOutboundPoll&) = delete;
    ServerOutboundPoll& operator=(ServerOutboundPoll&&) = delete;

    GPR_ATTRIBUTE_NOINLINE void DestroyNonEmpty() {
      if (prom_kind == 1) {
        prom.pull_init.~PullInitProm();
        prom_kind = 0;
      }
      if (IsCold()) {
        ServerStreamCold* c = ColdPtr();
        if ((flags & kColdHasPullMsg) != 0) {
          c->msg_slot.pull_msg.~PullMsgProm();
          flags &= ~kColdHasPullMsg;
        }
        delete c;
        init_or_cold = 0;
      } else if (init_or_cold != 0) {
        (void)UnpackServerMdTag(std::exchange(init_or_cold, 0));
      }
      if (msg_tagged != 0) {
        (void)UnpackMsgTag(std::exchange(msg_tagged, 0));
      }
    }

    ~ServerOutboundPoll() {
      if (GPR_UNLIKELY((init_or_cold | msg_tagged | prom_kind) != 0)) {
        DestroyNonEmpty();
      }
    }

    GPR_ATTRIBUTE_NOINLINE ServerStreamCold* EnsureCold() {
      if (IsCold()) return ColdPtr();
      auto* c = new ServerStreamCold();
      if (init_or_cold != 0) {
        c->init_md = UnpackServerMdTag(std::exchange(init_or_cold, 0));
      }
      if (msg_tagged != 0) {
        c->pending_msg = UnpackMsgTag(std::exchange(msg_tagged, 0));
      }
      init_or_cold = PackCold(c);
      return c;
    }

    GPR_ATTRIBUTE_NOINLINE bool CheckBackpressure(ServerStreamCold* c) {
      MutexLock lock(c->gate->mu);
      if (!c->gate->closed.load(std::memory_order_acquire) &&
          c->gate->buffered.load(std::memory_order_acquire) >
              kSendHighWaterBytes) {
        c->gate->waker = init.party()->MakeNonOwningWaker();
        return true;
      }
      return false;
    }

    GPR_ATTRIBUTE_NOINLINE void PushExtraMsg(ServerStreamCold* c,
                                             MessageHandle msg) {
      if (c->total_sent_bytes == 0 && c->pending_msg != nullptr) {
        c->total_sent_bytes =
            kGrpcLpmHeaderSize + c->pending_msg->payload()->Length();
      }
      c->total_sent_bytes += kGrpcLpmHeaderSize + msg->payload()->Length();
      c->extra_msgs.push_back(std::move(msg));
    }

    GPR_ATTRIBUTE_NOINLINE Poll<Empty> HandleSlowPath(
        ServerStreamCold* c, ServerMetadataHandle trailing_md) {
      // Steady-state streaming fast path: single message on an open server
      // stream — bypass MsgBatch, optional metadata, SendGate, and
      // SubmitServerBatch when window is open and payload is contiguous.
      if (GPR_LIKELY((flags & kSentInit) != 0 && (flags & kMsgsDone) == 0 &&
                     trailing_md == nullptr && c != nullptr &&
                     c->pending_msg != nullptr && c->extra_msgs.empty())) {
        if (GPR_LIKELY(self->TrySubmitServerStreamMsg(sid, c->pending_msg))) {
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

      const bool sent_init = (flags & kSentInit) != 0;
      const bool has_init = !sent_init && c->init_md != nullptr;
      if (has_init || !msgs.empty() || trailing_md != nullptr) {
        if (has_init) flags |= kSentInit;
        std::shared_ptr<SendGate> gate_to_attach;
        if (trailing_md == nullptr) {
          size_t msg_bytes =
              msgs.first != nullptr
                  ? kGrpcLpmHeaderSize + msgs.first->payload()->Length()
                  : 0;
          if (c->total_sent_bytes == 0) c->total_sent_bytes = msg_bytes;
          if (c->gate == nullptr &&
              (sent_init ||
               c->total_sent_bytes >= kSendGateAllocThresholdBytes)) {
            c->gate = std::make_shared<SendGate>();
            gate_to_attach = c->gate;
          }
        }
        std::optional<ServerMetadataHandle> opt_init;
        if (has_init) opt_init = std::move(c->init_md);
        std::optional<ServerMetadataHandle> opt_trail;
        if (trailing_md != nullptr) opt_trail = std::move(trailing_md);
        self->SubmitServerBatch(sid, std::move(opt_init), msgs,
                                std::move(opt_trail),
                                std::move(gate_to_attach));
      }

      if ((flags & kMsgsDone) != 0 && !c->pull_trail.has_value()) {
        return Empty{};
      }
      if ((flags & (kSentInit | kMsgsDone | kColdHasPullMsg)) ==
              (kSentInit | kColdHasPullMsg) &&
          c->gate == nullptr && c->extra_msgs.empty() &&
          c->pending_msg == nullptr) {
        flags |= kSteadyStreamFast;
      } else {
        flags &= ~kSteadyStreamFast;
      }
      return Pending{};
    }

    GPR_ATTRIBUTE_NOINLINE Poll<Empty> HandleColdPollSlow(ServerStreamCold* c) {
      if (c->gate != nullptr &&
          !c->gate->closed.load(std::memory_order_acquire) &&
          c->gate->buffered.load(std::memory_order_acquire) >
              kSendHighWaterBytes) {
        if (CheckBackpressure(c)) return Pending{};
      }

      const bool sent_init = (flags & kSentInit) != 0;
      while ((flags & kMsgsDone) == 0) {
        if ((flags & kColdHasPullMsg) == 0) {
          new (&c->msg_slot.pull_msg) PullMsgProm(init.PullMessage());
          flags |= kColdHasPullMsg;
        }
        auto r = c->msg_slot.pull_msg();
        if (r.pending()) break;
        auto next = std::move(r.value());
        c->msg_slot.pull_msg.~PullMsgProm();
        flags &= ~kColdHasPullMsg;
        if (!next.ok() || !next.has_value()) {
          flags |= kMsgsDone;
          break;
        }
        auto msg = next.TakeValue();
        if (c->pending_msg == nullptr && c->extra_msgs.empty()) {
          c->pending_msg = std::move(msg);
        } else {
          PushExtraMsg(c, std::move(msg));
        }
        if (!sent_init && coalesce_yields == 0) {
          break;
        }
      }

      ServerMetadataHandle trailing_md;
      if ((flags & kMsgsDone) != 0) {
        if (!c->pull_trail.has_value()) {
          c->pull_trail.emplace(init.PullServerTrailingMetadata());
        }
        auto r = (*c->pull_trail)();
        if (r.ready()) {
          trailing_md = std::move(r.value());
          c->pull_trail.reset();
        }
      }

      if (!sent_init && c->init_md != nullptr && trailing_md == nullptr &&
          coalesce_yields < 2) {
        ++coalesce_yields;
        Party* party = init.party();
        party->ForceImmediateRepoll(party->CurrentParticipant());
        return Pending{};
      }

      if (!sent_init && c->init_md != nullptr && c->pending_msg != nullptr &&
          trailing_md != nullptr && c->extra_msgs.empty()) {
        flags |= kSentInit;
        self->SubmitServerUnary(sid, PackServerMd(std::move(c->init_md)),
                                PackMsg(std::move(c->pending_msg)),
                                std::move(trailing_md));
        return Empty{};
      }

      return HandleSlowPath(c, std::move(trailing_md));
    }

    GPR_ATTRIBUTE_NOINLINE Poll<Empty> HandleColdPoll() {
      ServerStreamCold* c = ColdPtr();
      if (GPR_LIKELY((flags & kSteadyStreamFast) != 0)) {
        auto r = c->msg_slot.pull_msg();
        if (GPR_UNLIKELY(r.pending())) return Pending{};
        c->msg_slot.pull_msg.~PullMsgProm();
        flags &= ~kColdHasPullMsg;
        if (GPR_UNLIKELY(!r.value().ok() || !r.value().has_value())) {
          flags =
              static_cast<uint8_t>((flags & ~kSteadyStreamFast) | kMsgsDone);
          return HandleColdPollSlow(c);
        }
        MessageHandle msg = [&]() {
          auto next = std::move(r.value());
          return next.TakeValue();
        }();  // Destroys `next` -> CallState is kIdle with no armed waker.
        // Hand off steady-state streaming outbound to dedicated 128 B inline
        // ServerStreamOutbound (frees ServerStreamCold immediately).
        if (GPR_LIKELY(self->TrySubmitServerStreamMsg(sid, msg))) {
          self->SpawnServerStreamOutbound(sid, std::move(init));
          return Empty{};
        }
        c->pending_msg = std::move(msg);
        flags &= ~kSteadyStreamFast;
        return HandleColdPollSlow(c);
      }
      return HandleColdPollSlow(c);
    }

    GPR_ATTRIBUTE_NOINLINE Poll<Empty> HandlePendingMsg(PullMsgProm&& pm) {
      ServerStreamCold* c = EnsureCold();
      new (&c->msg_slot.pull_msg) PullMsgProm(std::move(pm));
      flags |= kColdHasPullMsg;
      if ((flags & kSentInit) == 0 && c->init_md != nullptr &&
          coalesce_yields < 2) {
        ++coalesce_yields;
        Party* party = init.party();
        party->ForceImmediateRepoll(party->CurrentParticipant());
        return Pending{};
      }
      return HandleSlowPath(c, nullptr);
    }

    GPR_ATTRIBUTE_NOINLINE Poll<Empty> HandleExtraMsg(MessageHandle extra) {
      ServerStreamCold* c = EnsureCold();
      PushExtraMsg(c, std::move(extra));
      return HandleColdPollSlow(c);
    }

    GPR_ATTRIBUTE_NOINLINE Poll<Empty> HandlePendingTrail(PullTrailProm&& pt) {
      ServerStreamCold* c = EnsureCold();
      c->pull_trail.emplace(std::move(pt));
      if ((flags & kSentInit) == 0 && c->init_md != nullptr &&
          coalesce_yields < 2) {
        ++coalesce_yields;
        Party* party = init.party();
        party->ForceImmediateRepoll(party->CurrentParticipant());
        return Pending{};
      }
      return HandleSlowPath(c, nullptr);
    }

    GPR_ATTRIBUTE_NOINLINE Poll<Empty> HandleTrailersOnlyOrZeroMsg(
        ServerMetadataHandle trailing_md) {
      ServerStreamCold* c = EnsureCold();
      return HandleSlowPath(c, std::move(trailing_md));
    }

    Poll<Empty> operator()() {
      if ((flags & kGotInit) == 0) {
        if (prom_kind != 1) {
          new (&prom.pull_init) PullInitProm(init.PullServerInitialMetadata());
          prom_kind = 1;
        }
        auto r = prom.pull_init();
        if (r.pending()) return Pending{};
        auto opt_init = std::move(r.value());
        prom.pull_init.~PullInitProm();
        prom_kind = 0;
        flags |= kGotInit;
        if (GPR_LIKELY(opt_init.has_value())) {
          init_or_cold = PackServerMd(std::move(*opt_init));
        } else {
          flags |= kMsgsDone;
        }
      }
      if (GPR_UNLIKELY(IsCold())) {
        return HandleColdPoll();
      }

      if (GPR_LIKELY((flags & kMsgsDone) == 0)) {
        PullMsgProm pm(init.PullMessage());
        auto r = pm();
        if (GPR_UNLIKELY(r.pending())) {
          return HandlePendingMsg(std::move(pm));
        }
        auto next = std::move(r.value());
        if (next.ok() && next.has_value()) {
          if (GPR_LIKELY(msg_tagged == 0)) {
            msg_tagged = PackMsg(next.TakeValue());
            // Poll 2 unary coalescing yield: destroying `next` wakes
            // ServerCall to push trailing_md; yield via direct Party.
            ++coalesce_yields;
            Party* party = init.party();
            party->ForceImmediateRepoll(party->CurrentParticipant());
            return Pending{};
          }
          return HandleExtraMsg(next.TakeValue());
        }
        flags |= kMsgsDone;
      }

      PullTrailProm pt(init.PullServerTrailingMetadata());
      auto rt = pt();
      if (GPR_UNLIKELY(rt.pending())) {
        return HandlePendingTrail(std::move(pt));
      }
      ServerMetadataHandle trailing_md = std::move(rt.value());

      // Steady-state unary fast path: zero optional/MsgBatch/SendGate churn.
      if (GPR_LIKELY(init_or_cold != 0 && msg_tagged != 0 &&
                     trailing_md != nullptr)) {
        flags |= kSentInit;
        self->SubmitServerUnary(sid, std::exchange(init_or_cold, 0),
                                std::exchange(msg_tagged, 0),
                                std::move(trailing_md));
        return Empty{};
      }

      return HandleTrailersOnlyOrZeroMsg(std::move(trailing_md));
    }
  };
  Party* party = initiator.party();
  party->Spawn(
      "h2rust_s_out",
      [self = Ref(), sid, init = std::move(initiator),
       unstarted = std::move(handler), umsg = OwnedMsgPtr(unary_msg_raw),
       eos]() mutable -> ServerOutboundPoll {
        // Run StartCall + unary request delivery directly inside
        // Party::Spawn's factory lambda (already inside RunPartyAndUnref
        // with ScopedActivity + Arena context); unary_msg_raw was
        // pre-materialized outside Spawn to keep the factory compact (40 B).
        self->call_destination_->StartCall(std::move(unstarted));
        if (GPR_LIKELY(umsg.p != nullptr)) {
          (void)init.PushMessage(umsg.Take());
        }
        if (GPR_LIKELY(eos)) init.FinishSends();
        return ServerOutboundPoll(std::move(self), sid, std::move(init));
      },
      [](Empty) {});
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::FinishTarpittedServerTrailers(
    uint32_t sid, ServerMetadataHandle md, bool is_to) {
  PostLockWork post;
  {
    MutexLock lock(mu_);
    H2RustAdjustExtraStreams(handle_, -1);
    if (!closed_) {
      if (H2RustServerCanSendTrailersNow(handle_, sid)) {
        SliceVec sv;
        const bool all_idx = EncodeRawHeadersLocked(*md, sv);
        const bool sent_ok = H2RustServerSendTrailers(
            handle_, sid, sv.data(), sv.size(), /*ok_status=*/false, is_to,
            /*flush=*/true);
        encode_buf_.Clear();
        if (GPR_UNLIKELY(!sent_ok && !all_idx)) {
          H2RustDisconnect(handle_,
                           H2ErrCode(http2::Http2ErrorCode::kCompressionError));
        }
      } else {
        h2rust_stream_cancel(handle_, sid,
                             H2ErrCode(http2::Http2ErrorCode::kCancel), nullptr,
                             0);
      }
      if (GPR_UNLIKELY(h2rust_flush(handle_) != 0)) {
        DrainEventsLocked(post);
      }
      MaybeStartWriteLocked(post);
      MaybeDropEndpointLocked(post);
    }
  }
  ExecutePostLockWork(post);
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::DeliverServerStartSlow(
    uint32_t sid, CallInitiator initiator, UnstartedCallHandler handler,
    InlineRawMsgVec& msgs, bool eos) {
  Party::WakeupHold hold(initiator.party());
  CallInitiator init = initiator;
  SpawnServerOutbound(sid, std::move(initiator), std::move(handler), nullptr,
                      /*eos=*/false);
  for (size_t i = 0; i < msgs.size(); ++i) {
    init.SpawnPushMessage(msgs[i].Materialize());
  }
  if (eos) {
    init.SpawnFinishSends();
  }
}

void H2RustCore::DeliverServerStart(uint32_t sid, CallInitiator initiator,
                                    UnstartedCallHandler handler,
                                    InlineRawMsgVec& msgs, bool eos) {
  if (GPR_LIKELY(eos && msgs.size() <= 1)) {
    Message* raw_msg = GPR_LIKELY(msgs.size() == 1)
                           ? msgs[0].Materialize().release()
                           : nullptr;
    SpawnServerOutbound(sid, std::move(initiator), std::move(handler), raw_msg,
                        /*eos=*/true);
    return;
  }
  DeliverServerStartSlow(sid, std::move(initiator), std::move(handler), msgs,
                         eos);
}

}  // namespace h2rust
}  // namespace grpc_core
