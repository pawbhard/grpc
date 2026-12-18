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
#include "src/core/util/shared_bit_gen.h"
#include "absl/random/random.h"

namespace grpc_core {
namespace h2rust {

void H2RustCore::InvalidateEncodeCacheLocked()
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  server_init_cache_.valid = false;
  server_trail_ok_cache_len_ = 0;
  client_init_cache_.valid = 0;
  client_init_cache_extra_count_ = 0;
  client_init_cache_next_evict_ = 0;
  for (auto& e : client_init_cache_extra_) {
    e.valid = 0;
  }
}

bool H2RustCore::IsCacheableServerInitOk(const grpc_metadata_batch& md) {
  if (md.get(HttpStatusMetadata()) != 200) return false;
  if (md.get(ContentTypeMetadata()) != ContentTypeMetadata::kApplicationGrpc) {
    return false;
  }
  size_t expected = 2;
  if (md.get_pointer(GrpcAcceptEncodingMetadata()) != nullptr) ++expected;
  if (md.count() == expected) return true;
  if (md.get_pointer(GrpcStatusFromWire()) != nullptr) ++expected;
  if (md.get_pointer(GrpcCallWasCancelled()) != nullptr) ++expected;
  if (md.get_pointer(GrpcTrailersOnly()) != nullptr) ++expected;
  if (md.get_pointer(GrpcRegisteredMethod()) != nullptr) ++expected;
  if (md.get_pointer(PeerString()) != nullptr) ++expected;
  if (md.get_pointer(LocalAddressString()) != nullptr) ++expected;
  return md.count() == expected;
}

GPR_ATTRIBUTE_NOINLINE bool H2RustCore::MatchesServerInitCacheExtras(
    const grpc_metadata_batch& md, size_t total, size_t expected) {
  if (md.get_pointer(GrpcStatusFromWire()) != nullptr) ++expected;
  if (md.get_pointer(GrpcCallWasCancelled()) != nullptr) ++expected;
  if (md.get_pointer(GrpcTrailersOnly()) != nullptr) ++expected;
  if (md.get_pointer(GrpcRegisteredMethod()) != nullptr) ++expected;
  if (md.get_pointer(PeerString()) != nullptr) ++expected;
  if (md.get_pointer(LocalAddressString()) != nullptr) ++expected;
  return total == expected;
}

void H2RustCore::PopulateServerInitCache(const grpc_metadata_batch& md)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  server_init_cache_.accept_encoding = md.get(GrpcAcceptEncodingMetadata());
  CopyEncodeBufTo(server_init_cache_.bytes, &server_init_cache_.len);
  server_init_cache_.valid = true;
}

GPR_ATTRIBUTE_NOINLINE bool H2RustCore::IsSimpleServerTrailOkExtras(
    const grpc_metadata_batch& md, size_t total) {
  size_t expected = 1;
  if (md.get_pointer(GrpcStatusFromWire()) != nullptr) ++expected;
  if (md.get_pointer(GrpcCallWasCancelled()) != nullptr) ++expected;
  if (md.get_pointer(GrpcTrailersOnly()) != nullptr) ++expected;
  if (md.get_pointer(GrpcStatusContext()) != nullptr) ++expected;
  if (md.get_pointer(PeerString()) != nullptr) ++expected;
  if (md.get_pointer(LocalAddressString()) != nullptr) ++expected;
  return total == expected;
}

bool H2RustCore::IsCacheableClientInit(const grpc_metadata_batch& md) {
  size_t expected = 0;
  if (md.get_pointer(HttpMethodMetadata()) != nullptr) ++expected;
  if (md.get_pointer(HttpSchemeMetadata()) != nullptr) ++expected;
  if (md.get_pointer(HttpPathMetadata()) != nullptr) ++expected;
  if (md.get_pointer(HttpAuthorityMetadata()) != nullptr) ++expected;
  if (md.get_pointer(TeMetadata()) != nullptr) ++expected;
  if (md.get_pointer(ContentTypeMetadata()) != nullptr) ++expected;
  if (md.get_pointer(UserAgentMetadata()) != nullptr) ++expected;
  if (md.get_pointer(GrpcAcceptEncodingMetadata()) != nullptr) ++expected;
  if (md.count() == expected) return true;
  if (md.get_pointer(WaitForReady()) != nullptr) ++expected;
  if (md.get_pointer(GrpcRegisteredMethod()) != nullptr) ++expected;
  if (md.get_pointer(IsTransparentRetry()) != nullptr) ++expected;
  if (md.get_pointer(GrpcStreamNetworkState()) != nullptr) ++expected;
  if (md.get_pointer(LbPolicyDrop()) != nullptr) ++expected;
  if (md.get_pointer(PeerString()) != nullptr) ++expected;
  if (md.get_pointer(LocalAddressString()) != nullptr) ++expected;
  return md.count() == expected;
}

GPR_ATTRIBUTE_NOINLINE bool H2RustCore::TryPromoteClientInitCacheExtraLocked(
    const grpc_metadata_batch& md) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  for (size_t i = 0; i < kClientInitCacheExtraSlots; ++i) {
    if (MatchesClientInitCacheEntry(client_init_cache_extra_[i], md)) {
      std::swap(client_init_cache_, client_init_cache_extra_[i]);
      std::swap(client_init_cache_own_, client_init_cache_extra_own_[i]);
      RefreshClientInitCachePtrs(client_init_cache_, client_init_cache_own_);
      RefreshClientInitCachePtrs(client_init_cache_extra_[i],
                                 client_init_cache_extra_own_[i]);
      return true;
    }
  }
  return false;
}

void H2RustCore::PopulateClientInitCache(const grpc_metadata_batch& md)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (client_init_cache_.valid) {
    const size_t evict = client_init_cache_next_evict_;
    client_init_cache_extra_[evict] = client_init_cache_;
    client_init_cache_extra_own_[evict] = std::move(client_init_cache_own_);
    RefreshClientInitCachePtrs(client_init_cache_extra_[evict],
                               client_init_cache_extra_own_[evict]);
    client_init_cache_next_evict_ =
        static_cast<uint8_t>((evict + 1) % kClientInitCacheExtraSlots);
    if (client_init_cache_extra_count_ < kClientInitCacheExtraSlots) {
      ++client_init_cache_extra_count_;
    }
  }
  uint8_t core = 0;
  uint8_t pm = 0;
  if (auto v = md.get(HttpMethodMetadata())) {
    pm |= kCliCacheMethod;
    client_init_cache_.method = static_cast<uint8_t>(*v);
    ++core;
  } else {
    client_init_cache_.method = 0;
  }
  if (auto v = md.get(HttpSchemeMetadata())) {
    pm |= kCliCacheScheme;
    client_init_cache_.scheme = static_cast<uint8_t>(*v);
    ++core;
  } else {
    client_init_cache_.scheme = 0;
  }
  if (auto v = md.get(TeMetadata())) {
    pm |= kCliCacheTe;
    client_init_cache_.te = static_cast<uint8_t>(*v);
    ++core;
  } else {
    client_init_cache_.te = 0;
  }
  if (auto v = md.get(ContentTypeMetadata())) {
    pm |= kCliCacheContentType;
    client_init_cache_.content_type = static_cast<uint8_t>(*v);
    ++core;
  } else {
    client_init_cache_.content_type = 0;
  }
  if (auto v = md.get(GrpcAcceptEncodingMetadata())) {
    pm |= kCliCacheAcceptEncoding;
    client_init_cache_.accept_encoding = *v;
    ++core;
  } else {
    client_init_cache_.accept_encoding = CompressionAlgorithmSet();
  }
  if (const auto* p = md.get_pointer(HttpPathMetadata())) {
    client_init_cache_own_.path = p->Ref();
    pm |= kCliCachePath;
    client_init_cache_.path_ptr = client_init_cache_own_.path->data();
    client_init_cache_.path_len =
        static_cast<uint32_t>(client_init_cache_own_.path->size());
    ++core;
  } else {
    client_init_cache_own_.path.reset();
    client_init_cache_.path_ptr = nullptr;
    client_init_cache_.path_len = 0;
  }
  if (const auto* a = md.get_pointer(HttpAuthorityMetadata())) {
    client_init_cache_own_.authority = a->Ref();
    pm |= kCliCacheAuthority;
    client_init_cache_.auth_ptr = client_init_cache_own_.authority->data();
    client_init_cache_.auth_len =
        static_cast<uint32_t>(client_init_cache_own_.authority->size());
    ++core;
  } else {
    client_init_cache_own_.authority.reset();
    client_init_cache_.auth_ptr = nullptr;
    client_init_cache_.auth_len = 0;
  }
  if (const auto* ua = md.get_pointer(UserAgentMetadata())) {
    client_init_cache_own_.user_agent = ua->Ref();
    pm |= kCliCacheUserAgent;
    client_init_cache_.ua_ptr = client_init_cache_own_.user_agent->data();
    client_init_cache_.ua_len =
        static_cast<uint32_t>(client_init_cache_own_.user_agent->size());
    ++core;
  } else {
    client_init_cache_own_.user_agent.reset();
    client_init_cache_.ua_ptr = nullptr;
    client_init_cache_.ua_len = 0;
  }
  client_init_cache_.presence_mask = pm;
  client_init_cache_.core_count = core;
  CopyEncodeBufTo(client_init_cache_.bytes, &client_init_cache_.len);
  client_init_cache_.valid = 1;
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::FailClientStreamOnHpackErrorLocked(
    uint32_t call_id, const absl::Status& st, bool in_rust_cb,
    PostLockWork& post) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  ClientCallState* cs = FindClientByCallId(call_id);
  if (cs != nullptr && !cs->closed) {
    if (GPR_UNLIKELY(channelz_socket_ro_ != nullptr)) {
      channelz_socket_ro_->RecordStreamFailed();
    }
    cs->trail_md_pushed = true;
    cs->closed = true;
    const bool uses_fc = cs->uses_fc_party;
    std::optional<CallHandler> handler = std::move(cs->handler);
    auto drop_cold = std::move(cs->cold);
    ReleaseCallRecvBytesLocked(drop_cold);
    PumpRefPtr<ClientCallCold> pump;
    if (drop_cold != nullptr && drop_cold->pump_active != 0) {
      drop_cold->pump_active = 0;
      pump = drop_cold->RefPump();
    }
    EraseClientByCallId(call_id);
    if (drop_cold != nullptr) {
      post.PushAction([c = std::move(drop_cold)]() mutable {
        if (c->gate != nullptr) c->gate->NotifyClosed();
        c.reset();
      });
    }
    if (handler.has_value()) {
      auto err_md = MakeErrorTrailers(st, /*cancelled=*/true);
      if (pump != nullptr) {
        Waker w = pump->Abandon();
        post.PushAction([w = std::move(w), h = std::move(*handler),
                         md = std::move(err_md)]() mutable {
          w.Wakeup();
          h.SpawnPushServerTrailingMetadata(std::move(md));
        });
      } else if (uses_fc) {
        FcOp op;
        op.kind = FcOp::Kind::kClientTrailingMd;
        op.id = call_id;
        op.client_handler = std::move(handler);
        op.md = std::move(err_md);
        EnqueueFcOpLocked(std::move(op), post);
      } else {
        post.PushAction(
            [h = std::move(*handler), md = std::move(err_md)]() mutable {
              h.SpawnPushServerTrailingMetadata(std::move(md));
            });
      }
    }
  }
  if (GPR_UNLIKELY(in_rust_cb)) {
    pending_stream_cancels_.emplace_back(
        PendingStreamCancel{call_id, false, false, 0});
  } else {
    h2rust_stream_cancel(handle_, call_id,
                         H2ErrCode(http2::Http2ErrorCode::kCancel), nullptr, 0);
  }
}

GPR_ATTRIBUTE_NOINLINE void H2RustCore::FailServerStreamOnHpackErrorLocked(
    uint32_t sid, bool in_rust_cb) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (GPR_UNLIKELY(channelz_socket_ro_ != nullptr)) {
    channelz_socket_ro_->RecordStreamFailed();
  }
  if (GPR_UNLIKELY(in_rust_cb)) {
    pending_stream_cancels_.emplace_back(
        PendingStreamCancel{sid, false, false, 0});
  } else {
    h2rust_stream_cancel(handle_, sid,
                         H2ErrCode(http2::Http2ErrorCode::kCancel), nullptr, 0);
  }
}

GPR_ATTRIBUTE_NOINLINE absl::Status H2RustCore::DecodeHeadersSlowLocked(
    uint32_t sid, const uint8_t* data, size_t len, bool eos, bool is_trailers,
    grpc_metadata_batch* out, CallTracer* call_tracer)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
  if (GPR_LIKELY(hpack_decode_fast_ok_ && max_header_list_size_soft_ >= 512 &&
                 hpack_parser_.buffered_bytes() == 0 && len > 0 &&
                 len <= kMaxFastHpackBytes)) {
    if (IsAllSingleByteIndexed(data, len)) {
      HPackTable* tbl = hpack_parser_.hpack_table();
      const HPackTable::Memento* ms[kMaxFastHpackBytes];
      uint32_t total_size = 0;
      uint8_t pseudo_mask = 0;
      bool saw_regular_header = false;
      bool ok = true;
      for (size_t i = 0; i < len; ++i) {
        const HPackTable::Memento* m = tbl->Lookup(data[i] & 0x7f);
        if (GPR_UNLIKELY(m == nullptr || m->parse_status.get() != nullptr)) {
          ok = false;
          break;
        }
        total_size += m->md.transport_size();
        if (GPR_UNLIKELY(total_size >= max_header_list_size_)) {
          ok = false;
          break;
        }
        const absl::string_view key = m->md.key();
        if (!key.empty() && key[0] == ':') {
          if (GPR_UNLIKELY(is_trailers || saw_regular_header)) {
            ok = false;
            break;
          }
          uint8_t bit = 0;
          if (key == HttpStatusMetadata::key()) {
            if (!is_client_) {
              ok = false;
              break;
            }
            bit = 1u << 0;
          } else if (key == HttpMethodMetadata::key()) {
            if (is_client_) {
              ok = false;
              break;
            }
            bit = 1u << 1;
          } else if (key == HttpSchemeMetadata::key()) {
            if (is_client_) {
              ok = false;
              break;
            }
            bit = 1u << 2;
          } else if (key == HttpPathMetadata::key()) {
            if (is_client_) {
              ok = false;
              break;
            }
            bit = 1u << 3;
          } else if (key == HttpAuthorityMetadata::key()) {
            if (is_client_) {
              ok = false;
              break;
            }
            bit = 1u << 4;
          } else {
            ok = false;
            break;
          }
          if (GPR_UNLIKELY((pseudo_mask & bit) != 0)) {
            ok = false;
            break;
          }
          pseudo_mask |= bit;
        } else {
          saw_regular_header = true;
          if (GPR_UNLIKELY(key == HostMetadata::key())) {
            ok = false;
            break;
          }
        }
        ms[i] = m;
      }
      if (GPR_LIKELY(ok) && !is_trailers) {
        if (is_client_) {
          if ((pseudo_mask & (1u << 0)) == 0) ok = false;
        } else {
          if ((pseudo_mask & ((1u << 1) | (1u << 2) | (1u << 3))) !=
              ((1u << 1) | (1u << 2) | (1u << 3))) {
            ok = false;
          }
        }
      }
      if (GPR_LIKELY(ok)) {
        if (out == nullptr) {
          return absl::OkStatus();
        }
        const size_t slot_idx = hpack_decode_cache_next_++ & 3;
        auto& slot = hpack_decode_fast_[slot_idx];
        auto& cold_slot = hpack_decode_cold_[slot_idx];
        const uint8_t key_len =
            static_cast<uint8_t>(len | (is_trailers ? 0x80u : 0u));
        slot.epoch = hpack_decode_epoch_;
        slot.len_key = key_len;
        std::memcpy(slot.bytes, data, len);
        slot.fast_kind = FastServerMd::Kind::kNone;
        slot.fast_has_accept_encoding = 0;
        slot.use_typed = 0;
        slot.typed_mask = 0;
        slot.fallback_len = 0;
        slot.http_path = nullptr;
        slot.http_authority = nullptr;
        slot.user_agent = nullptr;
        std::memcpy(cold_slot.mementos, ms,
                    len * sizeof(const HPackTable::Memento*));
        out->Set(GrpcStatusFromWire(), true);
        for (size_t i = 0; i < len; ++i) {
          out->Set(ms[i]->md);
        }
        if (is_client_) {
          if (!is_trailers && out->get(HttpStatusMetadata()) == 200 &&
              out->get(ContentTypeMetadata()) ==
                  ContentTypeMetadata::kApplicationGrpc) {
            auto enc = out->get(GrpcAcceptEncodingMetadata());
            const size_t expected = 3 + (enc.has_value() ? 1 : 0);
            if (out->count() == expected) {
              slot.fast_kind = FastServerMd::Kind::kInitOk;
              if (enc.has_value()) {
                slot.fast_has_accept_encoding = 1;
                slot.accept_encoding = *enc;
              }
            }
          } else if (is_trailers &&
                     out->get(GrpcStatusMetadata()) == GRPC_STATUS_OK &&
                     out->count() == 2) {
            slot.fast_kind = FastServerMd::Kind::kTrailOk;
          }
        }
        bool typed_ok = true;
        uint16_t mask = 0;
        uint8_t fb_len = 0;
        for (size_t i = 0; i < len; ++i) {
          const absl::string_view key = ms[i]->md.key();
          if (key == HttpStatusMetadata::key()) {
            auto v = out->get(HttpStatusMetadata());
            if ((mask & kTypedHttpStatus) || !v.has_value() || *v > 65535u) {
              typed_ok = false;
              break;
            }
            mask |= kTypedHttpStatus;
            slot.http_status = static_cast<uint16_t>(*v);
          } else if (key == ContentTypeMetadata::key()) {
            auto v = out->get(ContentTypeMetadata());
            if ((mask & kTypedContentType) || !v.has_value()) {
              typed_ok = false;
              break;
            }
            mask |= kTypedContentType;
            slot.content_type = static_cast<uint8_t>(*v);
          } else if (key == GrpcStatusMetadata::key()) {
            auto v = out->get(GrpcStatusMetadata());
            if ((mask & kTypedGrpcStatus) || !v.has_value() ||
                static_cast<uint32_t>(*v) > 255u) {
              typed_ok = false;
              break;
            }
            mask |= kTypedGrpcStatus;
            slot.grpc_status = static_cast<uint8_t>(*v);
          } else if (key == GrpcAcceptEncodingMetadata::key()) {
            auto v = out->get(GrpcAcceptEncodingMetadata());
            if ((mask & kTypedAcceptEncoding) || !v.has_value()) {
              typed_ok = false;
              break;
            }
            mask |= kTypedAcceptEncoding;
            slot.accept_encoding = *v;
          } else if (key == HttpMethodMetadata::key()) {
            auto v = out->get(HttpMethodMetadata());
            if ((mask & kTypedHttpMethod) || !v.has_value()) {
              typed_ok = false;
              break;
            }
            mask |= kTypedHttpMethod;
            slot.http_method = static_cast<uint8_t>(*v);
          } else if (key == HttpSchemeMetadata::key()) {
            auto v = out->get(HttpSchemeMetadata());
            if ((mask & kTypedHttpScheme) || !v.has_value()) {
              typed_ok = false;
              break;
            }
            mask |= kTypedHttpScheme;
            slot.http_scheme = static_cast<uint8_t>(*v);
          } else if (key == TeMetadata::key()) {
            auto v = out->get(TeMetadata());
            if ((mask & kTypedTe) || !v.has_value()) {
              typed_ok = false;
              break;
            }
            mask |= kTypedTe;
            slot.te = static_cast<uint8_t>(*v);
          } else if (key == HttpPathMetadata::key()) {
            const Slice* p = out->get_pointer(HttpPathMetadata());
            const grpc_slice* raw =
                p != nullptr ? InternStaticSliceRaw(*p) : nullptr;
            if ((mask & kTypedHttpPath) || raw == nullptr) {
              typed_ok = false;
              break;
            }
            mask |= kTypedHttpPath;
            slot.http_path = raw;
          } else if (key == HttpAuthorityMetadata::key()) {
            const Slice* p = out->get_pointer(HttpAuthorityMetadata());
            const grpc_slice* raw =
                p != nullptr ? InternStaticSliceRaw(*p) : nullptr;
            if ((mask & kTypedHttpAuthority) || raw == nullptr) {
              typed_ok = false;
              break;
            }
            mask |= kTypedHttpAuthority;
            slot.http_authority = raw;
          } else if (key == UserAgentMetadata::key()) {
            const Slice* p = out->get_pointer(UserAgentMetadata());
            const grpc_slice* raw =
                p != nullptr ? InternStaticSliceRaw(*p) : nullptr;
            if ((mask & kTypedUserAgent) || raw == nullptr) {
              typed_ok = false;
              break;
            }
            mask |= kTypedUserAgent;
            slot.user_agent = raw;
          } else {
            cold_slot.fallback_mementos[fb_len++] = ms[i];
          }
        }
        if (typed_ok) {
          slot.use_typed = 1;
          slot.typed_mask = mask;
          slot.fallback_len = fb_len;
        }
        return absl::OkStatus();
      }
    }
  }

  const auto boundary = eos ? HPackParser::Boundary::EndOfStream
                            : HPackParser::Boundary::EndOfHeaders;
  const auto type = is_trailers ? HPackParser::LogInfo::kTrailers
                                : HPackParser::LogInfo::kHeaders;
  hpack_parser_.BeginFrame(
      out, max_header_list_size_soft_, max_header_list_size_, boundary,
      HPackParser::Priority::None, HPackParser::LogInfo{sid, type, is_client_});
  Slice slice;
  if (len > 0) {
    if (len <= GRPC_SLICE_INLINED_SIZE) {
      slice = MakeInlinedSlice(data, len);
    } else if (PtrInSlice(current_read_slice_, data, len)) {
      const size_t off = static_cast<size_t>(
          data - GRPC_SLICE_START_PTR(*current_read_slice_));
      slice = Slice(grpc_slice_sub(*current_read_slice_, off, off + len));
    } else {
      slice = Slice::FromCopiedBuffer(reinterpret_cast<const char*>(data), len);
    }
  }
  SharedBitGen g;
  const uint64_t table_epoch_before =
      hpack_parser_.hpack_table()->mutation_epoch();
  absl::Status st = hpack_parser_.Parse(slice.c_slice(), /*is_last=*/true,
                                        absl::BitGenRef(g), call_tracer);
  hpack_parser_.FinishFrame();
  if (GPR_UNLIKELY(!st.ok())) {
    ++hpack_decode_epoch_;
    hpack_decode_fast_ok_ = false;
  } else if (hpack_parser_.hpack_table()->mutation_epoch() !=
             table_epoch_before) {
    ++hpack_decode_epoch_;
  }
  return st;
}

}  // namespace h2rust
}  // namespace grpc_core
