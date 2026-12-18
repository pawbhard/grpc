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

#ifndef GRPC_SRC_CORE_EXT_TRANSPORT_H2RUST_COMPAT_H2RUST_FFI_H
#define GRPC_SRC_CORE_EXT_TRANSPORT_H2RUST_COMPAT_H2RUST_FFI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct H2RustHandle H2RustHandle;

typedef struct H2RustConfig {
  uint8_t is_client;
  uint32_t init_conn_window;
  uint32_t init_stream_window;
  uint32_t max_frame_size;
  uint32_t max_concurrent_streams;
  uint32_t max_header_list_size;
  uint32_t header_table_size;
  uint8_t allow_true_binary;
  uint8_t allow_security_frame;
  uint32_t max_security_frame_size;
  uint32_t preferred_receive_crypto_frame_size;
  uint8_t ack_pings;
  uint32_t init_streams_before_ack;
  uint8_t max_concurrent_streams_overload_protection;
  uint32_t max_deallocating_streams;
  uint32_t max_requests_per_read;
  uint8_t ping_on_rst_stream_percent;
  uint32_t initial_sequence_number;
  uint64_t settings_timeout_ms;
  uint64_t graceful_goaway_timeout_ms;
  uint8_t has_handshake;
  uint32_t hs_sent_init_win;
  uint32_t hs_sent_max_conc;
  uint32_t hs_sent_max_frame;
  uint32_t hs_peer_init_win;
  uint32_t hs_peer_max_conc;
  uint32_t hs_peer_max_frame;
  uint32_t hs_peer_header_table_size;
  uint8_t hs_peer_allow_true_binary;
  uint32_t hs_peer_preferred_crypto_frame_size;
  uint8_t hs_peer_allow_security_frame;
} H2RustConfig;

enum {
  H2RUST_EVENT_NONE = 0,
  H2RUST_EVENT_PEER_SETTINGS = 1,
  H2RUST_EVENT_INCOMING_STREAM = 2,
  H2RUST_EVENT_NEED_CLIENT_INIT_HEADERS = 3,
  H2RUST_EVENT_RECV_HEADERS = 4,
  // flags = end_stream (0/1); when u64_a != 0, u32_a = actual stream_rem_win
  // and u32_b = actual conn_rem_win.
  H2RUST_EVENT_RECV_DATA = 5,
  H2RUST_EVENT_NEED_SERVER_TRAILERS = 6,
  H2RUST_EVENT_STREAM_CLOSED = 7,
  H2RUST_EVENT_STREAM_WRITABLE = 8,
  H2RUST_EVENT_GOAWAY_RECEIVED = 9,
  H2RUST_EVENT_PING_ACK = 10,
  H2RUST_EVENT_SET_TIMER = 11,
  H2RUST_EVENT_CANCEL_TIMER = 12,
  H2RUST_EVENT_TRANSPORT_CLOSED = 13,
  // u32_a = acked header_table_size, u32_b = acked initial_window_size.
  H2RUST_EVENT_ACKED_HEADER_TABLE_SIZE = 14,
  H2RUST_EVENT_UNARY_REQUEST = 15,
  H2RUST_EVENT_UNARY_RESPONSE = 16,
  H2RUST_EVENT_PING_RECEIVED = 17,
  H2RUST_EVENT_REQUEST_PING = 18,
  H2RUST_EVENT_SECURITY_FRAME = 19,
  H2RUST_EVENT_STREAM_IDS_EXHAUSTED = 20,
};

enum {
  H2RUST_READ_FLAG_PAUSE_INDUCED = 1u << 0,
  H2RUST_READ_FLAG_YIELD = 1u << 1,
  H2RUST_READ_FLAG_SAW_DATA_OR_HEADERS = 1u << 2,
};

enum {
  H2RUST_HDR_FLAG_EOS = 1u << 0,
  H2RUST_HDR_FLAG_IS_TRAILERS = 1u << 1,
  H2RUST_HDR_FLAG_TRAILERS_ONLY = 1u << 2,
  H2RUST_HDR_FLAG_DISCARD_ONLY = 1u << 3,
};

enum {
  H2RUST_CLOSED_FLAG_IS_ERROR = 1u << 0,
  H2RUST_CLOSED_FLAG_UNSEEN = 1u << 1,
  H2RUST_CLOSED_FLAG_NOT_SENT_ON_WIRE = 1u << 2,
};

typedef struct H2RustEvent {
  uint32_t kind;
  uint32_t id;
  uint32_t u32_a;
  uint32_t u32_b;
  uint64_t u64_a;
  uint32_t flags;
  const uint8_t* data_ptr;
  size_t data_len;
  const uint8_t* ptr2;
  size_t len2;
  const uint8_t* ptr3;
  size_t len3;
} H2RustEvent;

typedef struct H2RustSlice {
  const uint8_t* ptr;
  size_t len;
} H2RustSlice;

typedef struct H2RustServerUnaryReq {
  const uint8_t* init_ptr;
  size_t init_len;
  const uint8_t* payload_ptr;
  size_t payload_len;
  const uint8_t* trail_ptr;
  size_t trail_len;
  uint8_t lpm_flags;
  uint8_t ok_status;
} H2RustServerUnaryReq;

typedef struct H2RustDataChunk {
  const uint8_t* ptr;
  uint32_t id;
  uint32_t len;
} H2RustDataChunk;

typedef struct H2RustStreamMsg {
  const uint8_t* lpm_ptr;
  uint32_t id;
  uint16_t data_len;
  uint8_t mlen;
  uint8_t cmp;
} H2RustStreamMsg;

typedef void (*H2RustEventCb)(void* ctx, const H2RustEvent* ev);
typedef void (*H2RustFlushChunksCb)(void* ctx, const H2RustDataChunk* chunks,
                                    size_t count);

typedef struct H2RustReadBatch {
  H2RustDataChunk* chunks;
  size_t chunks_cap;
  size_t chunk_count;
  size_t min_read_size;
  size_t output_len;
  size_t data_bytes;
  size_t consumed_bytes;
  uint8_t read_flags;
  H2RustEventCb event_cb;
  H2RustFlushChunksCb flush_chunks_cb;
  void* ctx;
} H2RustReadBatch;

typedef void (*H2RustEmitChunkCb)(void* ctx, uint8_t* hdr_base,
                                  uint8_t* hdr_data, size_t hdr_len,
                                  size_t payload_off, size_t payload_len);

enum {
  H2RUST_CLOSE_DISCONNECT = 0,
  H2RUST_CLOSE_GOAWAY_GRACEFUL = 1,
  H2RUST_CLOSE_GOAWAY_IMMEDIATE = 2,
};

enum {
  H2RUST_CTRL_ON_PEER_CLOSE = 0,
  H2RUST_CTRL_ON_TIMER = 1,
  H2RUST_CTRL_SET_SERVER_READY = 2,
  H2RUST_CTRL_SHRINK_IDLE_BUFFERS = 3,
};

enum {
  H2RUST_TUNE_LOCAL_MCS = 1u << 0,
  H2RUST_TUNE_HIGH_MEMORY_PRESSURE = 1u << 1,
  H2RUST_TUNE_FLOW_CONTROL_TARGETS = 1u << 2,
  H2RUST_TUNE_SERVER_EXTRA_STREAMS_DELTA = 1u << 3,
  H2RUST_TUNE_WRITE_TARGET_SIZE = 1u << 4,
};

enum {
  H2RUST_QUERY_ACKED_HEADER_TABLE_SIZE = 0,
  H2RUST_QUERY_TAKE_HIGH_PRESSURE_REJECTS = 1,
  H2RUST_QUERY_CLIENT_CAN_SEND_INIT_NOW = 2,
  H2RUST_QUERY_CLIENT_AT_MCS = 3,
};

enum {
  H2RUST_SF_CLIENT_CAN_PROVIDE_INIT = 1u << 0,
  H2RUST_SF_SERVER_CAN_SEND_INIT = 1u << 1,
  H2RUST_SF_SERVER_CAN_SEND_TRAILERS = 1u << 2,
  H2RUST_SF_SERVER_CAN_CANCEL_WITH_TRAILERS = 1u << 3,
};

enum {
  H2RUST_CLI_SLOW_START_WITH_HEADERS = 0,
  H2RUST_CLI_SLOW_START_UNARY = 1,
  H2RUST_CLI_SLOW_PROVIDE_INIT_HEADERS = 2,
  H2RUST_CLI_SLOW_SEND_DATA = 3,
  H2RUST_CLI_SLOW_FINISH_SENDS = 4,
};

enum {
  H2RUST_SRV_SLOW_SEND_INIT_HEADERS = 0,
  H2RUST_SRV_SLOW_SEND_DATA = 1,
  H2RUST_SRV_SLOW_SEND_TRAILERS = 2,
  H2RUST_SRV_SLOW_SEND_UNARY = 3,
  H2RUST_SRV_SLOW_QUEUE_TRAILERS = 4,
};

typedef struct H2RustTuningUpdate {
  uint32_t mask;
  uint32_t local_mcs;
  uint8_t high_memory_pressure;
  uint32_t init_stream_win;
  uint32_t max_frame_size;
  uint32_t target_conn_win;
  int32_t extra_streams_delta;
  size_t write_target_size;
} H2RustTuningUpdate;

typedef struct H2RustClientSlowSendReq {
  uint8_t op;
  uint8_t flush;
  uint8_t end_stream;
  uint32_t call_id;
  const H2RustSlice* init_slices;
  size_t init_count;
  const H2RustSlice* data_slices;
  size_t data_count;
} H2RustClientSlowSendReq;

typedef struct H2RustServerSlowSendReq {
  uint8_t op;
  uint8_t flush;
  uint8_t ok_status;
  uint8_t trailers_only;
  uint32_t sid;
  const H2RustSlice* init_slices;
  size_t init_count;
  const H2RustSlice* data_slices;
  size_t data_count;
  const H2RustSlice* trail_slices;
  size_t trail_count;
} H2RustServerSlowSendReq;

H2RustHandle* h2rust_new(const H2RustConfig* cfg);
void h2rust_free(H2RustHandle* h);

size_t h2rust_min_read_size(const H2RustHandle* h);
uint8_t h2rust_feed_bytes_batched(H2RustHandle* h, const uint8_t* data,
                                  size_t len, H2RustReadBatch* batch,
                                  uint8_t finish);
uint64_t h2rust_feed_small_stream_fast(H2RustHandle* h, const uint8_t* data,
                                       size_t len, H2RustStreamMsg* out,
                                       size_t cap);
uint8_t h2rust_flush(H2RustHandle* h);
void h2rust_control_op(H2RustHandle* h, uint32_t op, uint32_t arg);
void h2rust_close_or_goaway(H2RustHandle* h, uint8_t mode, uint32_t error_code,
                            const uint8_t* debug, size_t debug_len);
uint64_t h2rust_send_ping(H2RustHandle* h);

size_t h2rust_output_len(const H2RustHandle* h);
// Flags OR'd into h2rust_prepare_and_take_output_or_inline() return value
// (low 6 bits hold mode 0/1/2):
// - H2RUST_TAKE_FLAG_PING_RESET: output includes DATA, HEADERS, or
//   WINDOW_UPDATE (resets ping rate/abuse strike counters).
// - H2RUST_TAKE_FLAG_DEFERRED: streams were deferred by write_target_size or
//   PING-ACK priority and need another h2rust_flush() on write completion.
#define H2RUST_TAKE_FLAG_PING_RESET 0x40u
#define H2RUST_TAKE_FLAG_DEFERRED 0x80u
uint8_t h2rust_prepare_and_take_output_or_inline(
    H2RustHandle* h, uint8_t** out_base, uint8_t** out_data, size_t* out_len,
    uint8_t* inline_dst, size_t inline_cap);
void h2rust_free_output_buf(void* base);
uint8_t h2rust_has_urgent_control(const H2RustHandle* h);
uint8_t h2rust_can_preempt_zc(const H2RustHandle* h);
uint32_t h2rust_query_u32(H2RustHandle* h, uint32_t kind);
void h2rust_apply_tuning(H2RustHandle* h, const H2RustTuningUpdate* u);
uint8_t h2rust_send_security_frame(H2RustHandle* h, const uint8_t* data,
                                   size_t len);
uint8_t h2rust_is_closed(const H2RustHandle* h);

uint32_t h2rust_client_queue_call(H2RustHandle* h);
uint32_t h2rust_client_send_slow(H2RustHandle* h,
                                 const H2RustClientSlowSendReq* req);
uint64_t h2rust_client_start_unary_fast(H2RustHandle* h,
                                        const uint8_t* init_ptr,
                                        size_t init_len, uint8_t lpm_flags,
                                        const uint8_t* payload_ptr,
                                        size_t payload_len);
uint32_t h2rust_client_can_send_unary_zc(const H2RustHandle* h,
                                         size_t payload_len);
uint32_t h2rust_client_start_unary_zc(H2RustHandle* h, const uint8_t* init_ptr,
                                      size_t init_len, uint8_t lpm_flags,
                                      size_t payload_len,
                                      H2RustEmitChunkCb emit_cb, void* ctx);
uint64_t h2rust_client_send_stream_msg_fast(H2RustHandle* h, uint32_t call_id,
                                            uint8_t lpm_flags,
                                            const uint8_t* payload_ptr,
                                            size_t payload_len);
uint8_t h2rust_client_send_stream_msg_zc(H2RustHandle* h, uint32_t call_id,
                                         uint8_t lpm_flags, size_t payload_len,
                                         H2RustEmitChunkCb emit_cb, void* ctx);

uint8_t h2rust_server_send_slow(H2RustHandle* h,
                                const H2RustServerSlowSendReq* req);
uint64_t h2rust_server_send_stream_msg_fast(H2RustHandle* h, uint32_t sid,
                                            uint8_t lpm_flags,
                                            const uint8_t* payload_ptr,
                                            size_t payload_len);
uint8_t h2rust_server_send_stream_msg_zc(H2RustHandle* h, uint32_t sid,
                                         uint8_t lpm_flags, size_t payload_len,
                                         H2RustEmitChunkCb emit_cb, void* ctx);
uint64_t h2rust_server_send_unary_fast(H2RustHandle* h, uint32_t sid,
                                       const H2RustServerUnaryReq* req);
uint32_t h2rust_server_can_send_unary_zc(const H2RustHandle* h, uint32_t sid,
                                         size_t payload_len);
uint64_t h2rust_server_send_unary_zc(H2RustHandle* h, uint32_t sid,
                                     const uint8_t* init_ptr, size_t init_len,
                                     uint8_t lpm_flags, size_t payload_len,
                                     const uint8_t* trail_ptr, size_t trail_len,
                                     uint8_t ok_status,
                                     H2RustEmitChunkCb emit_cb, void* ctx);

size_t h2rust_stream_send_buffered(const H2RustHandle* h, uint32_t id);
void h2rust_stream_consumed(H2RustHandle* h, uint32_t id, uint32_t len);
// On client, cancels `call_id` with `error_code` (returns 0).
// On server, returns 1 iff `trail_block` was emitted on wire as trailing
// HEADERS; 0 otherwise (even if RST_STREAM was queued).
uint8_t h2rust_stream_cancel(H2RustHandle* h, uint32_t id, uint32_t error_code,
                             const uint8_t* trail_block, size_t trail_len);
uint32_t h2rust_stream_flags(H2RustHandle* h, uint32_t id);
void h2rust_stream_set_min_progress(H2RustHandle* h, uint32_t id,
                                    uint32_t min_progress);
// Queries current remaining stream/connection receive windows for `id`
// (`call_id` on client, `sid` on server). Returns 1 if stream exists, 0
// otherwise. Must not be called re-entrantly from inside Rust read callbacks.
uint8_t h2rust_recv_windows(const H2RustHandle* h, uint32_t id,
                            uint32_t* out_stream_rem_win,
                            uint32_t* out_conn_rem_win);

uint8_t h2rust_poll_event(H2RustHandle* h, H2RustEvent* out);

#ifdef __cplusplus
}
#endif

#endif  // GRPC_SRC_CORE_EXT_TRANSPORT_H2RUST_COMPAT_H2RUST_FFI_H
