// Copyright 2026 gRPC authors.
// Licensed under the Apache License, Version 2.0.

//! `h2rust` — Sans-I/O HTTP/2 transport core derived from `Chttp2Transport.tla`,
//! exposed via a flat `extern "C"` ABI (matching `compat/h2rust_ffi.h`).

pub mod config;
pub mod flow_control;
pub mod frame;
pub mod goaway;
pub mod settings;
pub mod stream;
pub mod trace;
pub mod transport;
pub mod types;
pub mod validation;

use std::ffi::c_void;
use std::ptr;
use std::slice;

use crate::config::{HandshakeSettings, Http2Config};
use crate::transport::{BorrowedEvent, H2RustTransport, OUTBUF_PREFIX_LEN, ZcEmitHeader};
use crate::types::{Effect, Role};

#[repr(C)]
#[derive(Clone, Copy)]
pub struct H2RustSlice {
    pub ptr: *const u8,
    pub len: usize,
}

#[repr(C)]
#[derive(Copy, Clone)]
pub struct H2RustDataChunk {
    pub ptr: *const u8,
    pub id: u32,
    pub len: u32,
}

#[repr(C)]
#[derive(Copy, Clone)]
pub struct H2RustStreamMsg {
    pub lpm_ptr: *const u8,
    pub id: u32,
    pub data_len: u16,
    pub mlen: u8,
    pub cmp: u8,
}

pub type H2RustEventCb = Option<unsafe extern "C" fn(ctx: *mut c_void, ev: *const H2RustEvent)>;
pub type H2RustFlushChunksCb = Option<
    unsafe extern "C" fn(ctx: *mut c_void, chunks: *const H2RustDataChunk, count: usize),
>;

#[repr(C)]
pub struct H2RustReadBatch {
    pub chunks: *mut H2RustDataChunk,
    pub chunks_cap: usize,
    pub chunk_count: usize,
    pub min_read_size: usize,
    pub output_len: usize,
    pub data_bytes: usize,
    pub consumed_bytes: usize,
    pub read_flags: u8,
    pub event_cb: H2RustEventCb,
    pub flush_chunks_cb: H2RustFlushChunksCb,
    pub ctx: *mut c_void,
}

#[inline(always)]
unsafe fn raw_slice<'a>(s: &H2RustSlice) -> &'a [u8] {
    if s.len == 0 || s.ptr.is_null() {
        &[]
    } else {
        unsafe { slice::from_raw_parts(s.ptr, s.len) }
    }
}

#[inline(always)]
unsafe fn raw_bytes<'a>(ptr: *const u8, len: usize) -> &'a [u8] {
    if len == 0 || ptr.is_null() {
        &[]
    } else {
        unsafe { slice::from_raw_parts(ptr, len) }
    }
}

#[cold]
#[inline(never)]
unsafe fn with_slices_slow<R: Default>(
    raw: &[H2RustSlice],
    f: impl FnOnce(&[&[u8]], usize) -> R,
) -> R {
    let count = raw.len();
    let mut total = 0usize;
    if count <= 16 {
        let mut stack: [&[u8]; 16] = [&[]; 16];
        for (i, s) in raw.iter().enumerate() {
            let sl = unsafe { raw_slice(s) };
            let Some(next) = total.checked_add(sl.len()) else {
                return R::default();
            };
            total = next;
            stack[i] = sl;
        }
        f(&stack[..count], total)
    } else {
        let mut vec = Vec::with_capacity(count);
        for s in raw {
            let sl = unsafe { raw_slice(s) };
            let Some(next) = total.checked_add(sl.len()) else {
                return R::default();
            };
            total = next;
            vec.push(sl);
        }
        f(&vec, total)
    }
}

#[inline(always)]
unsafe fn with_slices<R: Default>(
    slices: *const H2RustSlice,
    count: usize,
    f: impl FnOnce(&[&[u8]], usize) -> R,
) -> R {
    if slices.is_null() || count == 0 {
        return f(&[], 0);
    }
    let raw = unsafe { slice::from_raw_parts(slices, count) };
    match count {
        1 => {
            let s0 = unsafe { raw_slice(&raw[0]) };
            f(&[s0], s0.len())
        }
        2 => {
            let s0 = unsafe { raw_slice(&raw[0]) };
            let s1 = unsafe { raw_slice(&raw[1]) };
            let Some(total) = s0.len().checked_add(s1.len()) else {
                return R::default();
            };
            f(&[s0, s1], total)
        }
        3 => {
            let s0 = unsafe { raw_slice(&raw[0]) };
            let s1 = unsafe { raw_slice(&raw[1]) };
            let s2 = unsafe { raw_slice(&raw[2]) };
            let Some(total) = s0
                .len()
                .checked_add(s1.len())
                .and_then(|n| n.checked_add(s2.len()))
            else {
                return R::default();
            };
            f(&[s0, s1, s2], total)
        }
        _ => unsafe { with_slices_slow(raw, f) },
    }
}

pub struct H2RustHandle {
    inner: H2RustTransport,
    last_event_buf: Vec<u8>,
}

#[repr(C)]
pub struct H2RustConfig {
    pub is_client: u8,
    pub init_conn_window: u32,
    pub init_stream_window: u32,
    pub max_frame_size: u32,
    pub max_concurrent_streams: u32,
    pub max_header_list_size: u32,
    pub header_table_size: u32,
    pub allow_true_binary: u8,
    pub allow_security_frame: u8,
    pub max_security_frame_size: u32,
    pub preferred_receive_crypto_frame_size: u32,
    pub ack_pings: u8,
    pub init_streams_before_ack: u32,
    pub max_concurrent_streams_overload_protection: u8,
    pub max_deallocating_streams: u32,
    pub max_requests_per_read: u32,
    pub ping_on_rst_stream_percent: u8,
    pub initial_sequence_number: u32,
    pub settings_timeout_ms: u64,
    pub graceful_goaway_timeout_ms: u64,
    pub has_handshake: u8,
    pub hs_sent_init_win: u32,
    pub hs_sent_max_conc: u32,
    pub hs_sent_max_frame: u32,
    pub hs_peer_init_win: u32,
    pub hs_peer_max_conc: u32,
    pub hs_peer_max_frame: u32,
    pub hs_peer_header_table_size: u32,
    pub hs_peer_allow_true_binary: u8,
    pub hs_peer_preferred_crypto_frame_size: u32,
    pub hs_peer_allow_security_frame: u8,
}

#[repr(u32)]
pub enum H2RustEventKind {
    None = 0,
    PeerSettings = 1,
    IncomingStream = 2,
    NeedClientInitHeaders = 3,
    RecvHeaders = 4,
    RecvData = 5,
    NeedServerTrailers = 6,
    StreamClosed = 7,
    StreamWritable = 8,
    GoAwayReceived = 9,
    PingAck = 10,
    SetTimer = 11,
    CancelTimer = 12,
    TransportClosed = 13,
    AckedHeaderTableSize = 14,
    UnaryRequest = 15,
    UnaryResponse = 16,
    PingReceived = 17,
    RequestPing = 18,
    SecurityFrame = 19,
    StreamIdsExhausted = 20,
}

const H2RUST_READ_FLAG_PAUSE_INDUCED: u8 = 1 << 0;
const H2RUST_READ_FLAG_YIELD: u8 = 1 << 1;
const H2RUST_READ_FLAG_SAW_DATA_OR_HEADERS: u8 = 1 << 2;

#[repr(C)]
pub struct H2RustEvent {
    pub kind: u32,
    pub id: u32,
    pub u32_a: u32,
    pub u32_b: u32,
    pub u64_a: u64,
    pub flags: u32,
    pub data_ptr: *const u8,
    pub data_len: usize,
    pub ptr2: *const u8,
    pub len2: usize,
    pub ptr3: *const u8,
    pub len3: usize,
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_new(cfg: *const H2RustConfig) -> *mut H2RustHandle {
    let c = unsafe { &*cfg };
    let role = if c.is_client != 0 {
        Role::Client
    } else {
        Role::Server
    };
    let mut rust_cfg = Http2Config {
        role,
        init_conn_window: c.init_conn_window,
        init_stream_window: c.init_stream_window,
        max_frame_size: c.max_frame_size,
        max_concurrent_streams: c.max_concurrent_streams,
        max_header_list_size: c.max_header_list_size,
        header_table_size: c.header_table_size,
        allow_true_binary: c.allow_true_binary != 0,
        allow_security_frame: c.allow_security_frame != 0,
        max_security_frame_size: if c.max_security_frame_size == 0 {
            crate::types::DEFAULT_MAX_FRAME_SIZE
        } else {
            c.max_security_frame_size
        },
        preferred_receive_crypto_frame_size: c.preferred_receive_crypto_frame_size,
        ack_pings: c.ack_pings != 0,
        init_streams_before_ack: c.init_streams_before_ack,
        max_concurrent_streams_overload_protection: c.max_concurrent_streams_overload_protection
            != 0,
        max_deallocating_streams: c.max_deallocating_streams,
        max_requests_per_read: if c.max_requests_per_read == 0 {
            32
        } else {
            c.max_requests_per_read
        },
        ping_on_rst_stream_percent: c.ping_on_rst_stream_percent,
        initial_sequence_number: c.initial_sequence_number,
        settings_timeout_ms: c.settings_timeout_ms,
        graceful_goaway_timeout_ms: c.graceful_goaway_timeout_ms,
        handshake: if c.has_handshake != 0 {
            Some(HandshakeSettings {
                sent_init_win: c.hs_sent_init_win,
                sent_max_conc: c.hs_sent_max_conc,
                sent_max_frame: c.hs_sent_max_frame,
                peer_init_win: c.hs_peer_init_win,
                peer_max_conc: c.hs_peer_max_conc,
                peer_max_frame: c.hs_peer_max_frame,
                peer_header_table_size: c.hs_peer_header_table_size,
                peer_allow_true_binary: c.hs_peer_allow_true_binary != 0,
                peer_preferred_crypto_frame_size: c.hs_peer_preferred_crypto_frame_size,
                peer_allow_security_frame: c.hs_peer_allow_security_frame != 0,
            })
        } else {
            None
        },
    };
    rust_cfg = rust_cfg.clamp();
    Box::into_raw(Box::new(H2RustHandle {
        inner: H2RustTransport::new(rust_cfg),
        last_event_buf: Vec::new(),
    }))
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_free(h: *mut H2RustHandle) {
    if !h.is_null() {
        drop(unsafe { Box::from_raw(h) });
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_min_read_size(h: *const H2RustHandle) -> usize {
    unsafe { &*h }.inner.min_read_size()
}

#[cold]
#[inline(never)]
unsafe fn emit_borrowed_event_slow(
    func: unsafe extern "C" fn(*mut c_void, *const H2RustEvent),
    ctx: *mut c_void,
    bev: BorrowedEvent<'_>,
) {
    let ev = match bev {
        BorrowedEvent::IncomingStream {
            sid,
            end_stream,
            block,
        } => H2RustEvent {
            kind: H2RustEventKind::IncomingStream as u32,
            id: sid,
            u32_a: 0,
            u32_b: 0,
            u64_a: 0,
            flags: u32::from(end_stream),
            data_ptr: if block.is_empty() {
                ptr::null()
            } else {
                block.as_ptr()
            },
            data_len: block.len(),
            ptr2: ptr::null(),
            len2: 0,
            ptr3: ptr::null(),
            len3: 0,
        },
        BorrowedEvent::RecvHeaders {
            id,
            end_stream,
            is_trailers,
            trailers_only,
            discard_only,
            block,
        } => {
            let mut flags = 0u32;
            if end_stream {
                flags |= 1 << 0;
            }
            if is_trailers {
                flags |= 1 << 1;
            }
            if trailers_only {
                flags |= 1 << 2;
            }
            if discard_only {
                flags |= 1 << 3;
            }
            H2RustEvent {
                kind: H2RustEventKind::RecvHeaders as u32,
                id,
                u32_a: 0,
                u32_b: 0,
                u64_a: 0,
                flags,
                data_ptr: if block.is_empty() {
                    ptr::null()
                } else {
                    block.as_ptr()
                },
                data_len: block.len(),
                ptr2: ptr::null(),
                len2: 0,
                ptr3: ptr::null(),
                len3: 0,
            }
        }
        BorrowedEvent::RecvData {
            id,
            end_stream,
            stream_rem_win,
            conn_rem_win,
            payload,
        } => H2RustEvent {
            kind: H2RustEventKind::RecvData as u32,
            id,
            u32_a: stream_rem_win,
            u32_b: conn_rem_win,
            u64_a: 1,
            flags: u32::from(end_stream),
            data_ptr: if payload.is_empty() {
                ptr::null()
            } else {
                payload.as_ptr()
            },
            data_len: payload.len(),
            ptr2: ptr::null(),
            len2: 0,
            ptr3: ptr::null(),
            len3: 0,
        },
        BorrowedEvent::AckedHeaderTableSize {
            header_table_size,
            acked_init_win,
        } => H2RustEvent {
            kind: H2RustEventKind::AckedHeaderTableSize as u32,
            id: 0,
            u32_a: header_table_size,
            u32_b: acked_init_win,
            u64_a: 0,
            flags: 0,
            data_ptr: ptr::null(),
            data_len: 0,
            ptr2: ptr::null(),
            len2: 0,
            ptr3: ptr::null(),
            len3: 0,
        },
        BorrowedEvent::UnaryRequest { .. } | BorrowedEvent::UnaryResponse { .. } => return,
    };
    unsafe { func(ctx, &ev) };
}

#[cold]
#[inline(never)]
unsafe fn flush_data_chunks_cold(
    flush_cb: H2RustFlushChunksCb,
    event_cb: unsafe extern "C" fn(*mut c_void, *const H2RustEvent),
    ctx: *mut c_void,
    chunks: *const H2RustDataChunk,
    count: usize,
) {
    if let Some(fcb) = flush_cb {
        unsafe { fcb(ctx, chunks, count) };
        return;
    }
    for i in 0..count {
        let c = unsafe { *chunks.add(i) };
        let ev = H2RustEvent {
            kind: H2RustEventKind::RecvData as u32,
            id: c.id,
            u32_a: 0,
            u32_b: 0,
            u64_a: 0,
            flags: 0,
            data_ptr: c.ptr,
            data_len: c.len as usize,
            ptr2: ptr::null(),
            len2: 0,
            ptr3: ptr::null(),
            len3: 0,
        };
        unsafe { event_cb(ctx, &ev) };
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_feed_bytes_batched(
    h: *mut H2RustHandle,
    data: *const u8,
    len: usize,
    batch: *mut H2RustReadBatch,
    finish: u8,
) -> u8 {
    let h_ref = unsafe { &mut *h };
    let batch_ref = unsafe { &mut *batch };
    // Ultra-lean register-hot leaf fast path for steady-state streaming DATA waves (<= 23B):
    // Checks byte 3 == FRAME_DATA (0) first so unary (FRAME_HEADERS == 1) tail-calls straight
    // into `feed_bytes_batched_general` in 1 branch + 1 jump with zero register spills.
    if !data.is_null()
        && len >= 9
        && unsafe { *data.add(3) } == 0
        && !batch_ref.chunks.is_null()
        && batch_ref.chunks_cap > 0
        && batch_ref.event_cb.is_some()
    {
        let bytes = unsafe { slice::from_raw_parts(data, len) };
        let chunks_ptr = batch_ref.chunks;
        let chunks_cap = batch_ref.chunks_cap;
        let (fast_consumed, fast_chunks) =
            h_ref
                .inner
                .feed_small_data_fast(bytes, chunks_cap, |idx, ptr, id, plen| unsafe {
                    *chunks_ptr.add(idx) = H2RustDataChunk { ptr, id, len: plen };
                });
        if fast_consumed == len && fast_chunks > 0 {
            batch_ref.chunk_count = fast_chunks;
            batch_ref.consumed_bytes = len;
            batch_ref.read_flags = H2RUST_READ_FLAG_SAW_DATA_OR_HEADERS;
            batch_ref.data_bytes = batch_ref
                .data_bytes
                .saturating_add(fast_consumed.saturating_sub(fast_chunks * 9));
            if finish != 0 {
                let has_eff = h_ref.inner.finish_read_fast_or_slow();
                batch_ref.min_read_size = if h_ref.inner.is_closed() { 0 } else { 9 };
                batch_ref.output_len = h_ref.inner.output_len();
                return has_eff;
            }
            return 0;
        }
        if fast_chunks > 0 {
            batch_ref.data_bytes = batch_ref
                .data_bytes
                .saturating_add(fast_consumed.saturating_sub(fast_chunks * 9));
        }
        return unsafe {
            feed_bytes_batched_general(h, data, len, batch, finish, fast_consumed, fast_chunks)
        };
    }
    unsafe { feed_bytes_batched_general(h, data, len, batch, finish, 0, 0) }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_feed_small_stream_fast(
    h: *mut H2RustHandle,
    data: *const u8,
    len: usize,
    out: *mut H2RustStreamMsg,
    cap: usize,
) -> u64 {
    if data.is_null() || out.is_null() || cap == 0 || len < 14 {
        return 0;
    }
    let h_ref = unsafe { &mut *h };
    let bytes = unsafe { slice::from_raw_parts(data, len) };
    h_ref
        .inner
        .feed_small_stream_fast(bytes, cap, |idx, lpm_ptr, id, data_len, mlen, cmp| unsafe {
            *out.add(idx) = H2RustStreamMsg {
                lpm_ptr,
                id,
                data_len,
                mlen,
                cmp,
            };
        })
}

#[inline(never)]
unsafe fn feed_bytes_batched_general(
    h: *mut H2RustHandle,
    data: *const u8,
    len: usize,
    batch: *mut H2RustReadBatch,
    finish: u8,
    consumed_prefix: usize,
    mut chunk_len: usize,
) -> u8 {
    let h = unsafe { &mut *h };
    let batch = unsafe { &mut *batch };
    let bytes = if data.is_null() || len == 0 {
        &[]
    } else {
        unsafe { slice::from_raw_parts(data, len) }
    };
    let in_start = if bytes.is_empty() {
        0usize
    } else {
        bytes.as_ptr() as usize
    };
    let in_end = in_start.wrapping_add(bytes.len());
    let Some(func) = batch.event_cb else {
        h.inner.feed_bytes(bytes);
        batch.chunk_count = 0;
        if finish != 0 {
            let has_eff = h.inner.finish_read_fast_or_slow();
            batch.min_read_size = h.inner.min_read_size();
            batch.output_len = h.inner.output_len();
            return has_eff;
        }
        return 0;
    };
    let ctx = batch.ctx;
    let flush_cb = batch.flush_chunks_cb;
    let chunks_ptr = batch.chunks;
    let chunks_cap = if chunks_ptr.is_null() {
        0
    } else {
        batch.chunks_cap
    };
    if chunk_len == chunks_cap && chunk_len > 0 {
        unsafe { flush_data_chunks_cold(flush_cb, func, ctx, chunks_ptr, chunk_len) };
        chunk_len = 0;
    }
    let rem_bytes = &bytes[consumed_prefix..];
    let mut data_bytes = 0usize;
    let mut saw_data_or_headers = chunk_len > 0;
    let mut sink = |bev: BorrowedEvent<'_>| match bev {
        BorrowedEvent::UnaryRequest {
            sid,
            hdr_block,
            data_payload,
        } => {
            saw_data_or_headers = true;
            data_bytes = data_bytes.saturating_add(data_payload.len());
            if chunk_len > 0 {
                unsafe { flush_data_chunks_cold(flush_cb, func, ctx, chunks_ptr, chunk_len) };
                chunk_len = 0;
            }
            let ev = H2RustEvent {
                kind: H2RustEventKind::UnaryRequest as u32,
                id: sid,
                u32_a: 0,
                u32_b: 0,
                u64_a: 0,
                flags: 0,
                data_ptr: if hdr_block.is_empty() {
                    ptr::null()
                } else {
                    hdr_block.as_ptr()
                },
                data_len: hdr_block.len(),
                ptr2: if data_payload.is_empty() {
                    ptr::null()
                } else {
                    data_payload.as_ptr()
                },
                len2: data_payload.len(),
                ptr3: ptr::null(),
                len3: 0,
            };
            unsafe { func(ctx, &ev) };
        }
        BorrowedEvent::UnaryResponse {
            id,
            init_block,
            data_payload,
            trail_block,
        } => {
            saw_data_or_headers = true;
            data_bytes = data_bytes.saturating_add(data_payload.len());
            if chunk_len > 0 {
                unsafe { flush_data_chunks_cold(flush_cb, func, ctx, chunks_ptr, chunk_len) };
                chunk_len = 0;
            }
            let ev = H2RustEvent {
                kind: H2RustEventKind::UnaryResponse as u32,
                id,
                u32_a: 0,
                u32_b: 0,
                u64_a: 0,
                flags: 0,
                data_ptr: if init_block.is_empty() {
                    ptr::null()
                } else {
                    init_block.as_ptr()
                },
                data_len: init_block.len(),
                ptr2: if data_payload.is_empty() {
                    ptr::null()
                } else {
                    data_payload.as_ptr()
                },
                len2: data_payload.len(),
                ptr3: if trail_block.is_empty() {
                    ptr::null()
                } else {
                    trail_block.as_ptr()
                },
                len3: trail_block.len(),
            };
            unsafe { func(ctx, &ev) };
        }
        BorrowedEvent::RecvData {
            id,
            end_stream: false,
            stream_rem_win,
            conn_rem_win,
            payload,
        } => {
            saw_data_or_headers = true;
            let plen = payload.len();
            data_bytes = data_bytes.saturating_add(plen);
            let in_input = plen == 0 || {
                let p = payload.as_ptr() as usize;
                p >= in_start && p.wrapping_add(plen) <= in_end
            };
            // Batch only small streaming DATA frames (<= GRPC_SLICE_INLINED_SIZE:
            // 23B = 5B LPM + 18B inline fast0 on 64-bit, 11B on 32-bit);
            // larger frames (e.g. 16 KiB 1MB chunks) go straight to event_cb with zero re-dispatch.
            if chunks_cap > 0
                && in_input
                && plen <= crate::transport::GRPC_SLICE_INLINED_SIZE
            {
                unsafe {
                    *chunks_ptr.add(chunk_len) = H2RustDataChunk {
                        ptr: if plen == 0 {
                            ptr::null()
                        } else {
                            payload.as_ptr()
                        },
                        id,
                        len: plen as u32,
                    };
                }
                chunk_len += 1;
                if chunk_len == chunks_cap {
                    unsafe { flush_data_chunks_cold(flush_cb, func, ctx, chunks_ptr, chunk_len) };
                    chunk_len = 0;
                }
            } else {
                if chunk_len > 0 {
                    unsafe { flush_data_chunks_cold(flush_cb, func, ctx, chunks_ptr, chunk_len) };
                    chunk_len = 0;
                }
                unsafe {
                    emit_borrowed_event_slow(
                        func,
                        ctx,
                        BorrowedEvent::RecvData {
                            id,
                            end_stream: false,
                            stream_rem_win,
                            conn_rem_win,
                            payload,
                        },
                    );
                }
            }
        }
        other => {
            match &other {
                BorrowedEvent::RecvData { payload, .. } => {
                    saw_data_or_headers = true;
                    data_bytes = data_bytes.saturating_add(payload.len());
                }
                BorrowedEvent::IncomingStream { .. } | BorrowedEvent::RecvHeaders { .. } => {
                    saw_data_or_headers = true;
                }
                BorrowedEvent::AckedHeaderTableSize { .. }
                | BorrowedEvent::UnaryRequest { .. }
                | BorrowedEvent::UnaryResponse { .. } => {}
            }
            if chunk_len > 0 {
                unsafe { flush_data_chunks_cold(flush_cb, func, ctx, chunks_ptr, chunk_len) };
                chunk_len = 0;
            }
            unsafe { emit_borrowed_event_slow(func, ctx, other) };
        }
    };
    let mut consumed_rem = 0usize;
    if !rem_bytes.is_empty() {
        consumed_rem = h.inner.feed_bytes_cb(rem_bytes, &mut sink);
    }
    batch.chunk_count = chunk_len;
    batch.consumed_bytes = consumed_prefix.saturating_add(consumed_rem);
    let mut rflags = 0u8;
    if h.inner.should_pause_induced_reads() {
        rflags |= H2RUST_READ_FLAG_PAUSE_INDUCED;
    }
    if consumed_rem < rem_bytes.len() || h.inner.read_should_yield {
        rflags |= H2RUST_READ_FLAG_YIELD;
    }
    if saw_data_or_headers {
        rflags |= H2RUST_READ_FLAG_SAW_DATA_OR_HEADERS;
    }
    batch.read_flags = rflags;
    batch.data_bytes = batch.data_bytes.saturating_add(data_bytes);
    if finish != 0 {
        let has_eff = h.inner.finish_read_fast_or_slow();
        batch.min_read_size = h.inner.min_read_size();
        batch.output_len = h.inner.output_len();
        return has_eff;
    }
    0
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_prepare_and_take_output_or_inline(
    h: *mut H2RustHandle,
    out_base: *mut *mut u8,
    out_data: *mut *mut u8,
    out_len: *mut usize,
    inline_dst: *mut u8,
    inline_cap: usize,
) -> u8 {
    let h = unsafe { &mut *h };
    let (raw_kind, base, len) = unsafe {
        h.inner
            .prepare_and_take_output_or_inline_raw(inline_dst, inline_cap)
    };
    let mode = raw_kind & 0x3f;
    if mode == 1 {
        unsafe {
            *out_base = base;
            *out_data = base.add(OUTBUF_PREFIX_LEN);
            *out_len = len;
        }
    } else if mode == 2 {
        unsafe {
            *out_len = len;
        }
    }
    if h.inner.has_deferred_writes() {
        raw_kind | 0x80
    } else {
        raw_kind
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_free_output_buf(base: *mut c_void) {
    unsafe { H2RustTransport::free_output_raw(base as *mut u8) };
}

#[inline(always)]
unsafe fn fill_up_to_2<'a>(
    raw: *const H2RustSlice,
    count: usize,
    buf: &mut [&'a [u8]; 2],
) -> Option<(usize, usize)> {
    if raw.is_null() || count == 0 {
        return Some((0, 0));
    }
    match count {
        1 => {
            let s0 = unsafe { raw_slice(&*raw) };
            buf[0] = s0;
            Some((1, s0.len()))
        }
        2 => {
            let s0 = unsafe { raw_slice(&*raw) };
            let s1 = unsafe { raw_slice(&*raw.add(1)) };
            buf[0] = s0;
            buf[1] = s1;
            Some((2, s0.len().checked_add(s1.len())?))
        }
        _ => None,
    }
}

const H2RUST_CLOSE_DISCONNECT: u8 = 0;
const H2RUST_CLOSE_GOAWAY_GRACEFUL: u8 = 1;
const H2RUST_CLOSE_GOAWAY_IMMEDIATE: u8 = 2;

const H2RUST_CTRL_ON_PEER_CLOSE: u32 = 0;
const H2RUST_CTRL_ON_TIMER: u32 = 1;
const H2RUST_CTRL_SET_SERVER_READY: u32 = 2;
const H2RUST_CTRL_SHRINK_IDLE_BUFFERS: u32 = 3;

const H2RUST_TUNE_LOCAL_MCS: u32 = 1 << 0;
const H2RUST_TUNE_HIGH_MEMORY_PRESSURE: u32 = 1 << 1;
const H2RUST_TUNE_FLOW_CONTROL_TARGETS: u32 = 1 << 2;
const H2RUST_TUNE_SERVER_EXTRA_STREAMS_DELTA: u32 = 1 << 3;
const H2RUST_TUNE_WRITE_TARGET_SIZE: u32 = 1 << 4;

const H2RUST_QUERY_ACKED_HEADER_TABLE_SIZE: u32 = 0;
const H2RUST_QUERY_TAKE_HIGH_PRESSURE_REJECTS: u32 = 1;
const H2RUST_QUERY_CLIENT_CAN_SEND_INIT_NOW: u32 = 2;
const H2RUST_QUERY_CLIENT_AT_MCS: u32 = 3;

const H2RUST_SF_CLIENT_CAN_PROVIDE_INIT: u32 = 1 << 0;
const H2RUST_SF_SERVER_CAN_SEND_INIT: u32 = 1 << 1;
const H2RUST_SF_SERVER_CAN_SEND_TRAILERS: u32 = 1 << 2;
const H2RUST_SF_SERVER_CAN_CANCEL_WITH_TRAILERS: u32 = 1 << 3;

const H2RUST_CLI_SLOW_START_WITH_HEADERS: u8 = 0;
const H2RUST_CLI_SLOW_START_UNARY: u8 = 1;
const H2RUST_CLI_SLOW_PROVIDE_INIT_HEADERS: u8 = 2;
const H2RUST_CLI_SLOW_SEND_DATA: u8 = 3;
const H2RUST_CLI_SLOW_FINISH_SENDS: u8 = 4;

const H2RUST_SRV_SLOW_SEND_INIT_HEADERS: u8 = 0;
const H2RUST_SRV_SLOW_SEND_DATA: u8 = 1;
const H2RUST_SRV_SLOW_SEND_TRAILERS: u8 = 2;
const H2RUST_SRV_SLOW_SEND_UNARY: u8 = 3;
const H2RUST_SRV_SLOW_QUEUE_TRAILERS: u8 = 4;

#[repr(C)]
pub struct H2RustTuningUpdate {
    pub mask: u32,
    pub local_mcs: u32,
    pub high_memory_pressure: u8,
    pub init_stream_win: u32,
    pub max_frame_size: u32,
    pub target_conn_win: u32,
    pub extra_streams_delta: i32,
    pub write_target_size: usize,
}

#[repr(C)]
pub struct H2RustClientSlowSendReq {
    pub op: u8,
    pub flush: u8,
    pub end_stream: u8,
    pub call_id: u32,
    pub init_slices: *const H2RustSlice,
    pub init_count: usize,
    pub data_slices: *const H2RustSlice,
    pub data_count: usize,
}

#[repr(C)]
pub struct H2RustServerSlowSendReq {
    pub op: u8,
    pub flush: u8,
    pub ok_status: u8,
    pub trailers_only: u8,
    pub sid: u32,
    pub init_slices: *const H2RustSlice,
    pub init_count: usize,
    pub data_slices: *const H2RustSlice,
    pub data_count: usize,
    pub trail_slices: *const H2RustSlice,
    pub trail_count: usize,
}

#[repr(C)]
pub struct H2RustServerUnaryReq {
    pub init_ptr: *const u8,
    pub init_len: usize,
    pub payload_ptr: *const u8,
    pub payload_len: usize,
    pub trail_ptr: *const u8,
    pub trail_len: usize,
    pub lpm_flags: u8,
    pub ok_status: u8,
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_client_start_unary_fast(
    h: *mut H2RustHandle,
    init_ptr: *const u8,
    init_len: usize,
    lpm_flags: u8,
    payload_ptr: *const u8,
    payload_len: usize,
) -> u64 {
    let h = unsafe { &mut *h };
    let init = unsafe { raw_bytes(init_ptr, init_len) };
    let payload = unsafe { raw_bytes(payload_ptr, payload_len) };
    let cid = h
        .inner
        .client_start_unary_fast(init, lpm_flags, payload, true);
    if cid == 0 {
        return 0;
    }
    let pending = h.inner.output_len().min(u32::MAX as usize) as u64;
    (pending << 32) | (cid as u64)
}

pub type H2RustEmitChunkCb = Option<
    unsafe extern "C" fn(
        ctx: *mut c_void,
        hdr_base: *mut u8,
        hdr_data: *mut u8,
        hdr_len: usize,
        payload_off: usize,
        payload_len: usize,
    ),
>;

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_client_can_send_unary_zc(
    h: *const H2RustHandle,
    payload_len: usize,
) -> u32 {
    unsafe { &*h }.inner.client_can_send_unary_zc(payload_len)
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_client_start_unary_zc(
    h: *mut H2RustHandle,
    init_ptr: *const u8,
    init_len: usize,
    lpm_flags: u8,
    payload_len: usize,
    emit_cb: H2RustEmitChunkCb,
    ctx: *mut c_void,
) -> u32 {
    let Some(cb) = emit_cb else {
        return 0;
    };
    let h = unsafe { &mut *h };
    let init = unsafe { raw_bytes(init_ptr, init_len) };
    h.inner
        .client_start_unary_zc(init, lpm_flags, payload_len, true, |hdr, off, len| {
            let (base, data, hlen) = match hdr {
                Some(ZcEmitHeader::Owned(b, l)) => (b, unsafe { b.add(OUTBUF_PREFIX_LEN) }, l),
                Some(ZcEmitHeader::Inline(s)) => (ptr::null_mut(), s.as_ptr() as *mut u8, s.len()),
                None => (ptr::null_mut(), ptr::null_mut(), 0),
            };
            unsafe { cb(ctx, base, data, hlen, off, len) };
        })
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_client_send_slow(
    h: *mut H2RustHandle,
    req: *const H2RustClientSlowSendReq,
) -> u32 {
    if req.is_null() {
        return 0;
    }
    let h = unsafe { &mut *h };
    let r = unsafe { &*req };
    match r.op {
        H2RUST_CLI_SLOW_START_WITH_HEADERS => unsafe {
            with_slices(r.init_slices, r.init_count, |s, total| {
                h.inner
                    .client_start_call_with_headers_slices(s, total, r.flush != 0)
            })
        },
        H2RUST_CLI_SLOW_START_UNARY => {
            if r.init_count <= 2 && r.data_count <= 2 {
                let mut init_buf: [&[u8]; 2] = [&[], &[]];
                let mut data_buf: [&[u8]; 2] = [&[], &[]];
                let Some((ic, init_total)) =
                    (unsafe { fill_up_to_2(r.init_slices, r.init_count, &mut init_buf) })
                else {
                    return 0;
                };
                let Some((dc, data_total)) =
                    (unsafe { fill_up_to_2(r.data_slices, r.data_count, &mut data_buf) })
                else {
                    return 0;
                };
                return h.inner.client_start_unary_call_slices(
                    &init_buf[..ic],
                    init_total,
                    &data_buf[..dc],
                    data_total,
                    true,
                );
            }
            unsafe {
                with_slices(r.init_slices, r.init_count, |init_s, init_total| {
                    with_slices(r.data_slices, r.data_count, |data_s, data_total| {
                        h.inner.client_start_unary_call_slices(
                            init_s, init_total, data_s, data_total, true,
                        )
                    })
                })
            }
        }
        H2RUST_CLI_SLOW_PROVIDE_INIT_HEADERS => u32::from(unsafe {
            with_slices(r.init_slices, r.init_count, |s, total| {
                h.inner
                    .client_provide_init_headers_slices(r.call_id, s, total)
            })
        }),
        H2RUST_CLI_SLOW_SEND_DATA => {
            unsafe {
                with_slices(r.data_slices, r.data_count, |s, total| {
                    h.inner.client_send_data_slices_opt(
                        r.call_id,
                        s,
                        total,
                        r.end_stream != 0,
                        r.flush != 0,
                    );
                });
            }
            1
        }
        H2RUST_CLI_SLOW_FINISH_SENDS => {
            h.inner.client_finish_sends_opt(r.call_id, r.flush != 0);
            1
        }
        _ => 0,
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_client_send_stream_msg_fast(
    h: *mut H2RustHandle,
    call_id: u32,
    lpm_flags: u8,
    payload_ptr: *const u8,
    payload_len: usize,
) -> u64 {
    let h = unsafe { &mut *h };
    let payload = unsafe { raw_bytes(payload_ptr, payload_len) };
    if !h
        .inner
        .client_send_stream_msg_fast(call_id, lpm_flags, payload)
    {
        return 0;
    }
    ((h.inner.output_len() as u64) << 1) | 1
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_client_send_stream_msg_zc(
    h: *mut H2RustHandle,
    call_id: u32,
    lpm_flags: u8,
    payload_len: usize,
    emit_cb: H2RustEmitChunkCb,
    ctx: *mut c_void,
) -> u8 {
    let Some(cb) = emit_cb else {
        return 0;
    };
    let h = unsafe { &mut *h };
    let ok = h
        .inner
        .client_send_stream_msg_zc(call_id, lpm_flags, payload_len, |hdr, off, len| match hdr {
            Some(ZcEmitHeader::Owned(base, hlen)) => unsafe {
                cb(ctx, base, base.add(OUTBUF_PREFIX_LEN), hlen, off, len);
            },
            Some(ZcEmitHeader::Inline(slice)) => unsafe {
                cb(ctx, ptr::null_mut(), slice.as_ptr() as *mut u8, slice.len(), off, len);
            },
            None => unsafe {
                cb(ctx, ptr::null_mut(), ptr::null_mut(), 0, off, len);
            },
        });
    u8::from(ok)
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_server_send_stream_msg_fast(
    h: *mut H2RustHandle,
    sid: u32,
    lpm_flags: u8,
    payload_ptr: *const u8,
    payload_len: usize,
) -> u64 {
    let h = unsafe { &mut *h };
    let payload = unsafe { raw_bytes(payload_ptr, payload_len) };
    if !h.inner.server_send_stream_msg_fast(sid, lpm_flags, payload) {
        return 0;
    }
    ((h.inner.output_len() as u64) << 1) | 1
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_server_send_stream_msg_zc(
    h: *mut H2RustHandle,
    sid: u32,
    lpm_flags: u8,
    payload_len: usize,
    emit_cb: H2RustEmitChunkCb,
    ctx: *mut c_void,
) -> u8 {
    let Some(cb) = emit_cb else {
        return 0;
    };
    let h = unsafe { &mut *h };
    let ok = h
        .inner
        .server_send_stream_msg_zc(sid, lpm_flags, payload_len, |hdr, off, len| match hdr {
            Some(ZcEmitHeader::Owned(base, hlen)) => unsafe {
                cb(ctx, base, base.add(OUTBUF_PREFIX_LEN), hlen, off, len);
            },
            Some(ZcEmitHeader::Inline(slice)) => unsafe {
                cb(ctx, ptr::null_mut(), slice.as_ptr() as *mut u8, slice.len(), off, len);
            },
            None => unsafe {
                cb(ctx, ptr::null_mut(), ptr::null_mut(), 0, off, len);
            },
        });
    u8::from(ok)
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_server_send_slow(
    h: *mut H2RustHandle,
    req: *const H2RustServerSlowSendReq,
) -> u8 {
    if req.is_null() {
        return 0;
    }
    let h = unsafe { &mut *h };
    let r = unsafe { &*req };
    match r.op {
        H2RUST_SRV_SLOW_SEND_INIT_HEADERS => u8::from(unsafe {
            with_slices(r.init_slices, r.init_count, |s, total| {
                h.inner
                    .server_send_init_headers_slices(r.sid, s, total, r.flush != 0)
            })
        }),
        H2RUST_SRV_SLOW_SEND_DATA => {
            unsafe {
                with_slices(r.data_slices, r.data_count, |s, total| {
                    h.inner.server_send_data_slices(r.sid, s, total, r.flush != 0);
                });
            }
            1
        }
        H2RUST_SRV_SLOW_SEND_TRAILERS => u8::from(unsafe {
            with_slices(r.trail_slices, r.trail_count, |s, total| {
                h.inner.server_send_trailers_slices(
                    r.sid,
                    s,
                    total,
                    r.ok_status != 0,
                    r.trailers_only != 0,
                    r.flush != 0,
                )
            })
        }),
        H2RUST_SRV_SLOW_SEND_UNARY => {
            if r.init_count <= 2 && r.data_count <= 2 && r.trail_count <= 2 {
                let mut init_buf: [&[u8]; 2] = [&[], &[]];
                let mut data_buf: [&[u8]; 2] = [&[], &[]];
                let mut trail_buf: [&[u8]; 2] = [&[], &[]];
                let Some((ic, init_total)) =
                    (unsafe { fill_up_to_2(r.init_slices, r.init_count, &mut init_buf) })
                else {
                    return 0;
                };
                let Some((dc, data_total)) =
                    (unsafe { fill_up_to_2(r.data_slices, r.data_count, &mut data_buf) })
                else {
                    return 0;
                };
                let Some((tc, trail_total)) =
                    (unsafe { fill_up_to_2(r.trail_slices, r.trail_count, &mut trail_buf) })
                else {
                    return 0;
                };
                return u8::from(h.inner.server_send_unary_response_slices(
                    r.sid,
                    &init_buf[..ic],
                    init_total,
                    &data_buf[..dc],
                    data_total,
                    &trail_buf[..tc],
                    trail_total,
                    r.ok_status != 0,
                ));
            }
            u8::from(unsafe {
                with_slices(r.init_slices, r.init_count, |init_s, init_total| {
                    with_slices(r.data_slices, r.data_count, |data_s, data_total| {
                        with_slices(r.trail_slices, r.trail_count, |trail_s, trail_total| {
                            h.inner.server_send_unary_response_slices(
                                r.sid,
                                init_s,
                                init_total,
                                data_s,
                                data_total,
                                trail_s,
                                trail_total,
                                r.ok_status != 0,
                            )
                        })
                    })
                })
            })
        }
        H2RUST_SRV_SLOW_QUEUE_TRAILERS => {
            h.inner.server_queue_trailers(r.sid, r.trailers_only != 0);
            1
        }
        _ => 0,
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_server_send_unary_fast(
    h: *mut H2RustHandle,
    sid: u32,
    req: *const H2RustServerUnaryReq,
) -> u64 {
    if req.is_null() {
        return 0;
    }
    let h = unsafe { &mut *h };
    let req = unsafe { &*req };
    let init = unsafe { raw_bytes(req.init_ptr, req.init_len) };
    let trail = unsafe { raw_bytes(req.trail_ptr, req.trail_len) };
    let payload = unsafe { raw_bytes(req.payload_ptr, req.payload_len) };
    let ok = h.inner.server_send_unary_fast(
        sid,
        init,
        req.lpm_flags,
        payload,
        trail,
        req.ok_status != 0,
    );
    if !ok {
        return 0;
    }
    let pending = (h.inner.output_len() as u64).min((1u64 << 61) - 1);
    let has_events = u64::from(h.inner.has_effects());
    (pending << 2) | (has_events << 1) | 1
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_server_can_send_unary_zc(
    h: *const H2RustHandle,
    sid: u32,
    payload_len: usize,
) -> u32 {
    unsafe { &*h }.inner.server_can_send_unary_zc(sid, payload_len)
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_server_send_unary_zc(
    h: *mut H2RustHandle,
    sid: u32,
    init_ptr: *const u8,
    init_len: usize,
    lpm_flags: u8,
    payload_len: usize,
    trail_ptr: *const u8,
    trail_len: usize,
    ok_status: u8,
    emit_cb: H2RustEmitChunkCb,
    ctx: *mut c_void,
) -> u64 {
    let Some(cb) = emit_cb else {
        return 0;
    };
    let h = unsafe { &mut *h };
    let init = unsafe { raw_bytes(init_ptr, init_len) };
    let trail = unsafe { raw_bytes(trail_ptr, trail_len) };
    let ok = h.inner.server_send_unary_zc(
        sid,
        init,
        lpm_flags,
        payload_len,
        trail,
        ok_status != 0,
        |hdr, off, len| {
            let (base, data, hlen) = match hdr {
                Some(ZcEmitHeader::Owned(b, l)) => (b, unsafe { b.add(OUTBUF_PREFIX_LEN) }, l),
                Some(ZcEmitHeader::Inline(s)) => (ptr::null_mut(), s.as_ptr() as *mut u8, s.len()),
                None => (ptr::null_mut(), ptr::null_mut(), 0),
            };
            unsafe { cb(ctx, base, data, hlen, off, len) };
        },
    );
    if !ok {
        return 0;
    }
    let has_events = u64::from(h.inner.has_effects());
    (has_events << 1) | 1
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_flush(h: *mut H2RustHandle) -> u8 {
    let inner = &mut unsafe { &mut *h }.inner;
    inner.flush();
    u8::from(inner.has_effects())
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_control_op(h: *mut H2RustHandle, op: u32, arg: u32) {
    let inner = &mut unsafe { &mut *h }.inner;
    match op {
        H2RUST_CTRL_ON_PEER_CLOSE => inner.on_peer_close(),
        H2RUST_CTRL_ON_TIMER => inner.on_timer(arg),
        H2RUST_CTRL_SET_SERVER_READY => inner.set_server_ready(),
        H2RUST_CTRL_SHRINK_IDLE_BUFFERS => inner.shrink_idle_buffers(),
        _ => {}
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_close_or_goaway(
    h: *mut H2RustHandle,
    mode: u8,
    error_code: u32,
    debug: *const u8,
    debug_len: usize,
) {
    let bytes = unsafe { raw_bytes(debug, debug_len) };
    let inner = &mut unsafe { &mut *h }.inner;
    match mode {
        H2RUST_CLOSE_DISCONNECT => {
            if bytes.is_empty() {
                inner.disconnect(error_code);
            } else {
                inner.disconnect_with_debug(error_code, bytes);
            }
        }
        H2RUST_CLOSE_GOAWAY_GRACEFUL => inner.start_goaway_with_debug(false, error_code, bytes),
        H2RUST_CLOSE_GOAWAY_IMMEDIATE => inner.start_goaway_with_debug(true, error_code, bytes),
        _ => {}
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_send_ping(h: *mut H2RustHandle) -> u64 {
    unsafe { &mut *h }.inner.send_ping()
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_output_len(h: *const H2RustHandle) -> usize {
    unsafe { &*h }.inner.output_len()
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_has_urgent_control(h: *const H2RustHandle) -> u8 {
    u8::from(unsafe { &*h }.inner.has_urgent_control())
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_can_preempt_zc(h: *const H2RustHandle) -> u8 {
    u8::from(unsafe { &*h }.inner.can_preempt_zc())
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_query_u32(h: *mut H2RustHandle, kind: u32) -> u32 {
    let inner = &mut unsafe { &mut *h }.inner;
    match kind {
        H2RUST_QUERY_ACKED_HEADER_TABLE_SIZE => inner.settings.acked.header_table_size,
        H2RUST_QUERY_TAKE_HIGH_PRESSURE_REJECTS => inner.take_high_pressure_rejects(),
        H2RUST_QUERY_CLIENT_CAN_SEND_INIT_NOW => u32::from(inner.client_can_send_init_headers_now()),
        H2RUST_QUERY_CLIENT_AT_MCS => u32::from(inner.client_at_max_concurrent_streams()),
        _ => 0,
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_apply_tuning(
    h: *mut H2RustHandle,
    u: *const H2RustTuningUpdate,
) {
    if u.is_null() {
        return;
    }
    let inner = &mut unsafe { &mut *h }.inner;
    let u = unsafe { &*u };
    if (u.mask & H2RUST_TUNE_LOCAL_MCS) != 0 {
        inner.set_local_max_concurrent_streams(u.local_mcs);
    }
    if (u.mask & H2RUST_TUNE_HIGH_MEMORY_PRESSURE) != 0 {
        inner.set_high_memory_pressure(u.high_memory_pressure != 0);
    }
    if (u.mask & H2RUST_TUNE_FLOW_CONTROL_TARGETS) != 0 {
        inner.update_flow_control_targets(u.init_stream_win, u.max_frame_size, u.target_conn_win);
    }
    if (u.mask & H2RUST_TUNE_SERVER_EXTRA_STREAMS_DELTA) != 0 {
        inner.server_adjust_extra_streams(u.extra_streams_delta);
    }
    if (u.mask & H2RUST_TUNE_WRITE_TARGET_SIZE) != 0 {
        inner.set_write_target_size(u.write_target_size);
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_send_security_frame(
    h: *mut H2RustHandle,
    data: *const u8,
    len: usize,
) -> u8 {
    let h = unsafe { &mut *h };
    let bytes = unsafe { raw_bytes(data, len) };
    u8::from(h.inner.send_security_frame(bytes))
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_is_closed(h: *const H2RustHandle) -> u8 {
    u8::from(unsafe { &*h }.inner.is_closed())
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_client_queue_call(h: *mut H2RustHandle) -> u32 {
    unsafe { &mut *h }.inner.client_queue_call()
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_stream_send_buffered(h: *const H2RustHandle, id: u32) -> usize {
    let inner = &unsafe { &*h }.inner;
    if inner.role == Role::Client {
        inner.client_send_buffered(id)
    } else {
        inner.server_send_buffered(id)
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_stream_consumed(h: *mut H2RustHandle, id: u32, len: u32) {
    let inner = &mut unsafe { &mut *h }.inner;
    if inner.role == Role::Client {
        inner.client_consumed(id, len);
    } else {
        inner.server_consumed(id, len);
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_stream_cancel(
    h: *mut H2RustHandle,
    id: u32,
    error_code: u32,
    trail_block: *const u8,
    trail_len: usize,
) -> u8 {
    let inner = &mut unsafe { &mut *h }.inner;
    if inner.role == Role::Client {
        inner.client_cancel_with_code(id, error_code);
        return 0;
    }
    let bytes = unsafe { raw_bytes(trail_block, trail_len) };
    u8::from(inner.server_cancel_with_code(id, bytes, error_code))
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_stream_flags(h: *mut H2RustHandle, id: u32) -> u32 {
    let inner = &mut unsafe { &mut *h }.inner;
    let mut flags = 0u32;
    if inner.role == Role::Client {
        if inner.client_can_provide_init_headers_now(id) {
            flags |= H2RUST_SF_CLIENT_CAN_PROVIDE_INIT;
        }
    } else {
        if inner.server_can_send_init_headers_now(id) {
            flags |= H2RUST_SF_SERVER_CAN_SEND_INIT;
        }
        if inner.server_can_send_trailers_now(id) {
            flags |= H2RUST_SF_SERVER_CAN_SEND_TRAILERS;
        }
        if inner.server_can_cancel_with_trailers(id) {
            flags |= H2RUST_SF_SERVER_CAN_CANCEL_WITH_TRAILERS;
        }
    }
    flags
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_recv_windows(
    h: *const H2RustHandle,
    id: u32,
    out_stream_rem_win: *mut u32,
    out_conn_rem_win: *mut u32,
) -> u8 {
    let h = unsafe { &*h };
    let Some((stream_rem, conn_rem)) = h.inner.recv_windows(id) else {
        return 0;
    };
    if !out_stream_rem_win.is_null() {
        unsafe { *out_stream_rem_win = stream_rem };
    }
    if !out_conn_rem_win.is_null() {
        unsafe { *out_conn_rem_win = conn_rem };
    }
    1
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_stream_set_min_progress(
    h: *mut H2RustHandle,
    id: u32,
    min_progress: u32,
) {
    unsafe { &mut *h }
        .inner
        .set_stream_min_progress(id, min_progress);
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn h2rust_poll_event(
    h: *mut H2RustHandle,
    out: *mut H2RustEvent,
) -> u8 {
    let h = unsafe { &mut *h };
    let Some(effect) = h.inner.poll_effect() else {
        return 0;
    };
    let ev = unsafe { &mut *out };
    h.last_event_buf.clear();
    *ev = H2RustEvent {
        kind: H2RustEventKind::None as u32,
        id: 0,
        u32_a: 0,
        u32_b: 0,
        u64_a: 0,
        flags: 0,
        data_ptr: std::ptr::null(),
        data_len: 0,
        ptr2: std::ptr::null(),
        len2: 0,
        ptr3: std::ptr::null(),
        len3: 0,
    };
    match effect {
        Effect::PeerSettings {
            max_concurrent_streams,
            header_table_size,
            allow_true_binary,
            preferred_receive_crypto_frame_size,
            allow_security_frame,
        } => {
            ev.kind = H2RustEventKind::PeerSettings as u32;
            ev.u32_a = max_concurrent_streams;
            ev.u32_b = header_table_size;
            ev.u64_a = preferred_receive_crypto_frame_size as u64;
            ev.flags = u32::from(allow_true_binary) | (u32::from(allow_security_frame) << 1);
        }
        Effect::AckedHeaderTableSize {
            header_table_size,
            acked_init_win,
        } => {
            ev.kind = H2RustEventKind::AckedHeaderTableSize as u32;
            ev.u32_a = header_table_size;
            ev.u32_b = acked_init_win;
        }
        Effect::IncomingStream {
            sid,
            end_stream,
            block,
        } => {
            ev.kind = H2RustEventKind::IncomingStream as u32;
            ev.id = sid;
            ev.flags = u32::from(end_stream);
            h.last_event_buf = block;
        }
        Effect::NeedClientInitHeaders { call_id, sid } => {
            ev.kind = H2RustEventKind::NeedClientInitHeaders as u32;
            ev.id = call_id;
            ev.u32_a = sid;
        }
        Effect::RecvHeaders {
            id,
            end_stream,
            is_trailers,
            trailers_only,
            discard_only,
            block,
        } => {
            ev.kind = H2RustEventKind::RecvHeaders as u32;
            ev.id = id;
            ev.flags = u32::from(end_stream)
                | (u32::from(is_trailers) << 1)
                | (u32::from(trailers_only) << 2)
                | (u32::from(discard_only) << 3);
            h.last_event_buf = block;
        }
        Effect::RecvData {
            id,
            end_stream,
            payload,
        } => {
            ev.kind = H2RustEventKind::RecvData as u32;
            ev.id = id;
            ev.flags = u32::from(end_stream);
            h.last_event_buf = payload;
        }
        Effect::NeedServerTrailers { sid } => {
            ev.kind = H2RustEventKind::NeedServerTrailers as u32;
            ev.id = sid;
        }
        Effect::StreamClosed {
            id,
            error_code,
            is_error,
            unseen,
            not_sent_on_wire,
        } => {
            ev.kind = H2RustEventKind::StreamClosed as u32;
            ev.id = id;
            ev.u32_a = error_code;
            ev.flags = u32::from(is_error)
                | (u32::from(unseen) << 1)
                | (u32::from(not_sent_on_wire) << 2);
        }
        Effect::StreamWritable { id } => {
            ev.kind = H2RustEventKind::StreamWritable as u32;
            ev.id = id;
        }
        Effect::GoAwayReceived {
            last_sid,
            error_code,
            debug,
        } => {
            ev.kind = H2RustEventKind::GoAwayReceived as u32;
            ev.u32_a = last_sid;
            ev.u32_b = error_code;
            h.last_event_buf = debug;
        }
        Effect::PingAck { opaque } => {
            ev.kind = H2RustEventKind::PingAck as u32;
            ev.u64_a = opaque;
        }
        Effect::PingReceived { opaque } => {
            ev.kind = H2RustEventKind::PingReceived as u32;
            ev.u64_a = opaque;
        }
        Effect::SetTimer {
            timer_id,
            duration_ms,
        } => {
            ev.kind = H2RustEventKind::SetTimer as u32;
            ev.u32_a = timer_id;
            ev.u64_a = duration_ms;
        }
        Effect::CancelTimer { timer_id } => {
            ev.kind = H2RustEventKind::CancelTimer as u32;
            ev.u32_a = timer_id;
        }
        Effect::TransportClosed {
            error_code,
            is_error,
        } => {
            ev.kind = H2RustEventKind::TransportClosed as u32;
            ev.u32_a = error_code;
            ev.flags = u32::from(is_error);
        }
        Effect::RequestPing => {
            ev.kind = H2RustEventKind::RequestPing as u32;
        }
        Effect::SecurityFrame { payload } => {
            ev.kind = H2RustEventKind::SecurityFrame as u32;
            h.last_event_buf = payload;
            ev.data_ptr = if h.last_event_buf.is_empty() {
                ptr::null()
            } else {
                h.last_event_buf.as_ptr()
            };
            ev.data_len = h.last_event_buf.len();
        }
        Effect::StreamIdsExhausted => {
            ev.kind = H2RustEventKind::StreamIdsExhausted as u32;
        }
    }
    if !h.last_event_buf.is_empty() {
        ev.data_ptr = h.last_event_buf.as_ptr();
        ev.data_len = h.last_event_buf.len();
    }
    1
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::flow_control::ConnFlowControl;
    use crate::frame::{FrameDecoder, encode_headers, encode_preface, encode_settings};
    use crate::settings::SettingsState;
    use crate::types::{CLIENT_PREFACE, ErrorCode, FRAME_SETTINGS, Frame, MAX_STREAM_ID};

    fn drain_all(t: &mut H2RustTransport) -> Vec<u8> {
        let mut buf = vec![0u8; t.output_len()];
        let n = t.drain_output(&mut buf);
        buf.truncate(n);
        buf
    }

    fn pump_pair(cli: &mut H2RustTransport, srv: &mut H2RustTransport) {
        for _ in 0..32 {
            let c_out = drain_all(cli);
            let s_out = drain_all(srv);
            if c_out.is_empty() && s_out.is_empty() {
                break;
            }
            if !c_out.is_empty() {
                srv.on_bytes(&c_out);
            }
            if !s_out.is_empty() {
                cli.on_bytes(&s_out);
            }
        }
    }

    fn collect_effects(t: &mut H2RustTransport) -> Vec<Effect> {
        let mut out = Vec::new();
        while let Some(e) = t.poll_effect() {
            out.push(e);
        }
        out
    }

    #[test]
    fn deframer_one_byte_at_a_time_and_continuation() {
        let mut wire = Vec::new();
        encode_preface(&mut wire);
        encode_settings(&mut wire, &[(0x3, 4)]);
        encode_headers(&mut wire, 1, b"hello-world-continuation", true, 5);
        let bytes: Vec<u8> = wire.into_iter().collect();

        let mut dec = FrameDecoder::new(true, 16_384);
        let mut got = Vec::new();
        for &b in &bytes {
            got.extend(dec.feed(&[b]).unwrap());
        }
        assert_eq!(got.len(), 2);
        assert!(matches!(got[0], Frame::Settings { ack: false, .. }));
        assert_eq!(
            got[1],
            Frame::Headers {
                sid: 1,
                end_stream: true,
                block: b"hello-world-continuation".to_vec(),
            }
        );
    }

    #[test]
    fn unary_rpc_and_trailers_only() {
        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        let mut srv = H2RustTransport::new(Http2Config::default_for(Role::Server));
        srv.set_server_ready();
        pump_pair(&mut cli, &mut srv);
        assert_eq!(cli.settings.state, SettingsState::Idle);
        assert_eq!(srv.settings.state, SettingsState::Idle);

        let cid = cli.client_queue_call();
        assert_eq!(cid, 1);
        assert!(cli.client_provide_init_headers(cid, b"req-hdr"));
        cli.client_send_data(cid, b"ping");
        cli.client_finish_sends(cid);
        pump_pair(&mut cli, &mut srv);

        let s_fx = collect_effects(&mut srv);
        assert!(s_fx.iter().any(|e| matches!(e, Effect::IncomingStream { sid: 1, .. })));
        assert!(s_fx.iter().any(|e| matches!(e, Effect::RecvData { id: 1, payload, .. } if payload == b"ping")));
        assert!(s_fx.iter().any(|e| matches!(e, Effect::RecvData { id: 1, end_stream: true, .. })));

        srv.server_send_init_headers(1, b"rsp-hdr");
        srv.server_send_data(1, b"pong");
        srv.server_provide_trailers(1, b"rsp-trl", true, false);
        pump_pair(&mut cli, &mut srv);

        let c_fx = collect_effects(&mut cli);
        assert!(c_fx.iter().any(|e| matches!(e, Effect::RecvData { id: 1, payload, .. } if payload == b"pong")));
        assert!(c_fx.iter().any(|e| matches!(e, Effect::RecvHeaders { id: 1, is_trailers: true, trailers_only: false, end_stream: true, .. })));
        assert!(cli.streams.is_empty());
        assert!(srv.streams.is_empty());

        // Trailers-Only response on call 2.
        let cid2 = cli.client_queue_call();
        assert!(cli.client_provide_init_headers(cid2, b"req2"));
        cli.client_finish_sends(cid2);
        pump_pair(&mut cli, &mut srv);
        srv.server_provide_trailers(3, b"to-only", true, true);
        pump_pair(&mut cli, &mut srv);
        let c_fx2 = collect_effects(&mut cli);
        assert!(c_fx2.iter().any(|e| matches!(e, Effect::RecvHeaders { id: 2, trailers_only: true, end_stream: true, .. })));
    }

    #[test]
    fn tlc_bug2_no_rst_stream_before_initial_settings() {
        let mut cli_cfg = Http2Config::new_test(Role::Client);
        cli_cfg.init_conn_window = 65_535;
        cli_cfg.init_stream_window = 65_535;
        let mut srv_cfg = Http2Config::new_test(Role::Server);
        srv_cfg.init_streams_before_ack = 1;
        srv_cfg.max_concurrent_streams = 1;
        let mut cli = H2RustTransport::new(cli_cfg);
        let mut srv = H2RustTransport::new(srv_cfg);
        // Simulate server not having sent initial SETTINGS yet.
        let _ = drain_all(&mut srv);
        srv.settings.state = SettingsState::First;
        srv.set_server_ready();

        let c1 = cli.client_queue_call();
        let c2 = cli.client_queue_call();
        assert!(cli.client_provide_init_headers(c1, b"h1"));
        assert!(cli.client_provide_init_headers(c2, b"h2"));
        let c_out = drain_all(&mut cli);
        srv.on_bytes(&c_out);

        let s_out = drain_all(&mut srv);
        assert!(s_out.len() >= 9);
        // First frame emitted by server MUST be SETTINGS (type 0x4), never RST_STREAM!
        assert_eq!(s_out[3], FRAME_SETTINGS);
        cli.on_bytes(&s_out);
        assert!(!cli.conn_err);
    }

    #[test]
    fn tlc_bug3_zero_len_data_eos_allowed_under_negative_window() {
        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        let mut srv = H2RustTransport::new(Http2Config::default_for(Role::Server));
        srv.set_server_ready();
        pump_pair(&mut cli, &mut srv);

        let c1 = cli.client_queue_call();
        assert!(cli.client_provide_init_headers(c1, b"h1"));
        cli.client_send_data(c1, b"abcd");
        pump_pair(&mut cli, &mut srv);

        // Shrink server's INITIAL_WINDOW_SIZE to 0 -> effective stream window goes negative
        // (min_progress gives +1 byte credit: -4 + 1 = -3).
        srv.update_local_initial_window(0);
        pump_pair(&mut cli, &mut srv);
        assert_eq!(srv.streams.get(&1).unwrap().fc.recv_window(0), -3);

        // Client half-close DATA(len=0, END_STREAM=TRUE) MUST succeed!
        cli.client_finish_sends(c1);
        pump_pair(&mut cli, &mut srv);
        assert!(!srv.conn_err);
        assert!(srv.streams.get(&1).unwrap().read_closed());
        assert!(!srv.streams.get(&1).unwrap().error());
    }

    #[test]
    fn tlc_bug4_strict_stream_id_ordering_for_client_headers() {
        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        let mut srv = H2RustTransport::new(Http2Config::default_for(Role::Server));
        srv.set_server_ready();
        pump_pair(&mut cli, &mut srv);
        let _ = collect_effects(&mut cli);

        let c1 = cli.client_queue_call();
        let c2 = cli.client_queue_call();
        let fx = collect_effects(&mut cli);
        // Only c1 (sid=1) should be requested first.
        assert!(fx.iter().any(|e| matches!(e, Effect::NeedClientInitHeaders { call_id: 1, sid: 1 })));
        assert!(!fx.iter().any(|e| matches!(e, Effect::NeedClientInitHeaders { call_id: 2, .. })));
        // Attempting to provide c2's headers out of order MUST be rejected.
        assert!(!cli.client_provide_init_headers(c2, b"h2"));
        // Once c1 provides headers, c2 is requested and accepted.
        assert!(cli.client_provide_init_headers(c1, b"h1"));
        assert!(cli.client_provide_init_headers(c2, b"h2"));
    }

    #[test]
    fn graceful_goaway_and_unseen_stream_cancellation() {
        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        let mut srv = H2RustTransport::new(Http2Config::default_for(Role::Server));
        srv.set_server_ready();
        pump_pair(&mut cli, &mut srv);

        let c1 = cli.client_queue_call();
        assert!(cli.client_provide_init_headers(c1, b"h1"));
        pump_pair(&mut cli, &mut srv);

        // Server initiates two-phase graceful GOAWAY.
        srv.start_goaway(false, ErrorCode::NoError as u32);
        assert_eq!(srv.goaway.sent_state, crate::goaway::GoawaySentState::Graceful);
        assert_eq!(srv.goaway.sent_last_id, MAX_STREAM_ID);

        // Client receives GOAWAY(2^31-1) + PING, replies PING_ACK -> server sends final GOAWAY(1).
        pump_pair(&mut cli, &mut srv);
        assert_eq!(srv.goaway.sent_state, crate::goaway::GoawaySentState::FinalSent);
        assert_eq!(srv.goaway.sent_last_id, 1);
        assert!(cli.goaway.recvd);
        assert_eq!(cli.goaway.recvd_last_id, 1);
        // Existing stream 1 is still alive; new calls are rejected.
        assert_eq!(cli.client_queue_call(), 0);
        assert!(srv.streams.contains_key(&1));

        // Finish stream 1 -> server closes cleanly.
        srv.server_provide_trailers(1, b"ok", true, true);
        pump_pair(&mut cli, &mut srv);
        assert!(srv.is_closed());
    }

    #[test]
    fn validation_and_client_preface_check() {
        assert!(validation::is_valid_grpc_content_type("application/grpc"));
        assert!(validation::is_valid_grpc_content_type("Application/GRPC+proto"));
        assert!(validation::is_valid_grpc_content_type("application/grpc;charset=utf-8"));
        assert!(!validation::is_valid_grpc_content_type("application/json"));
        assert_eq!(
            validation::validate_request_basics("GET", Some("application/grpc")),
            Err(validation::RequestValidationError::MethodNotAllowed)
        );
        assert_eq!(CLIENT_PREFACE.len(), 24);
        let mut fc = ConnFlowControl::new_symmetric(4);
        assert!(fc.check_and_consume_recv(4).is_ok());
        assert_eq!(fc.check_recv(1), Err(ErrorCode::FlowControlError));
    }

    #[test]
    fn emit_trace_and_verify_ndjson_format() {
        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        let mut srv = H2RustTransport::new(Http2Config::default_for(Role::Server));
        srv.set_server_ready();
        pump_pair(&mut cli, &mut srv);
        let c1 = cli.client_queue_call();
        cli.client_provide_init_headers(c1, b"h");
        cli.client_send_data(c1, b"x");
        cli.client_finish_sends(c1);
        pump_pair(&mut cli, &mut srv);
        srv.server_queue_trailers(1, true);
        srv.server_provide_trailers(1, b"t", true, true);
        pump_pair(&mut cli, &mut srv);
        assert!(cli.streams.is_empty());
        assert!(srv.streams.is_empty());
        if let Ok(path) = std::env::var("GRPC_H2RUST_TRACE_FILE") {
            let content = std::fs::read_to_string(&path).unwrap();
            assert!(content.contains("\"action\":\"SendSettings\""));
            assert!(content.contains("\"action\":\"ClientQueueCall\""));
            assert!(content.contains("\"action\":\"ServerSendTrailersOnly\""));
        }
    }

    #[test]
    fn tlc_bug1_no_window_update_on_idle_stream() {
        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        let mut srv = H2RustTransport::new(Http2Config::default_for(Role::Server));
        srv.set_server_ready();
        pump_pair(&mut cli, &mut srv);
        // Shrink client's initial window to 0 so min_progress wants to send WINDOW_UPDATE.
        cli.update_local_initial_window(0);
        pump_pair(&mut cli, &mut srv);
        // Queue call 1 (assigned sid=1, but HEADERS NOT sent yet -> idle on wire!).
        let _c1 = cli.client_queue_call();
        // Output MUST be empty — no WINDOW_UPDATE emitted before HEADERS!
        assert_eq!(cli.output_len(), 0);
    }

    #[test]
    fn max_concurrent_streams_queueing_and_idle_cancel() {
        let cli_cfg = Http2Config::default_for(Role::Client);
        let mut srv_cfg = Http2Config::default_for(Role::Server);
        srv_cfg.max_concurrent_streams = 1;
        let mut cli = H2RustTransport::new(cli_cfg);
        let mut srv = H2RustTransport::new(srv_cfg);
        srv.set_server_ready();
        pump_pair(&mut cli, &mut srv);

        let c1 = cli.client_queue_call();
        let c2 = cli.client_queue_call();
        assert_eq!(cli.resolve_client_sid(c1), Some(1));
        assert_eq!(cli.resolve_client_sid(c2), None); // Queued!
        // Canonical mappings never allocate call_to_sid.
        assert!(cli.call_to_sid.is_unallocated());

        // Cancel c1 BEFORE sending HEADERS -> idle stream, MUST NOT emit RST_STREAM.
        cli.client_cancel(c1);
        assert_eq!(cli.output_len(), 0);
        // c2 is now admitted on sid=3 (still canonical: 2*2 - 1 == 3)!
        assert_eq!(cli.resolve_client_sid(c2), Some(3));
        assert!(cli.call_to_sid.is_unallocated());

        // Queue c3 and c4, cancel queued c3 (does not consume a sid), then cancel c2
        // so c4 (call_id=4) gets non-canonical sid=5 (!= 2*4 - 1 = 7).
        let c3 = cli.client_queue_call();
        let c4 = cli.client_queue_call();
        cli.client_cancel(c3);
        cli.client_cancel(c2);
        assert_eq!(cli.resolve_client_sid(c3), None);
        assert_eq!(cli.resolve_client_sid(c4), Some(5));
        assert!(!cli.call_to_sid.is_unallocated());
        cli.client_cancel(c4);
        assert_eq!(cli.resolve_client_sid(c4), None);
    }

    #[test]
    fn closed_stream_data_consumes_conn_window() {
        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        let mut srv = H2RustTransport::new(Http2Config::default_for(Role::Server));
        srv.set_server_ready();
        pump_pair(&mut cli, &mut srv);

        let c1 = cli.client_queue_call();
        assert!(cli.client_provide_init_headers(c1, b"h1"));
        pump_pair(&mut cli, &mut srv);

        // Server cancels/closes stream 1, then client DATA arrives before client sees RST.
        srv.server_cancel(1, b"err");
        let _ = drain_all(&mut srv); // Clear outbuf so conn WINDOW_UPDATE isn't piggybacked.
        let before = srv.conn_fc.recv_win;
        cli.client_send_data(c1, b"12345");
        let c_out = drain_all(&mut cli);
        srv.on_bytes(&c_out);
        assert_eq!(srv.conn_fc.recv_win, before - 5);
    }

    #[test]
    fn stream_table_and_call_to_sid_collisions_and_overflow() {
        use crate::stream::Stream;
        use crate::transport::{CallToSidTable, StreamTable};

        let mut st = StreamTable::new();
        assert!(st.is_empty());
        // Insert 300 concurrent odd streams (exceeds 256 inline slots -> tests overflow!).
        for i in 0..300u32 {
            let sid = 2 * i + 1;
            st.insert(sid, Stream::new(sid, i + 1));
        }
        assert_eq!(st.len(), 300);
        for i in 0..300u32 {
            let sid = 2 * i + 1;
            assert_eq!(st.get(&sid).unwrap().call_id, i + 1);
            assert!(st.contains_key(&sid));
        }
        // Remove inline slot 0 (sid=1) while overflow (sid=513) collides with slot 0!
        assert_eq!(st.remove(&1).unwrap().sid, 1);
        assert_eq!(st.len(), 299);
        assert!(st.get(&1).is_none());
        assert_eq!(st.get(&513).unwrap().sid, 513);
        // Re-inserting sid=513 updates without duplicating!
        st.insert(513, Stream::new(513, 9999));
        assert_eq!(st.len(), 299);
        assert_eq!(st.get(&513).unwrap().call_id, 9999);
        // remove_if false leaves stream intact; true removes it.
        assert!(st.remove_if(513, |_| false).is_none());
        assert_eq!(st.len(), 299);
        assert_eq!(st.remove_if(513, |s| s.call_id == 9999).unwrap().sid, 513);
        assert_eq!(st.len(), 298);
        let drained = st.drain_all();
        assert_eq!(drained.len(), 298);
        assert!(st.is_empty());

        let mut c2s = CallToSidTable::new(true);
        for c in 1..=300u32 {
            c2s.insert(c, 2 * c - 1);
        }
        for c in 1..=300u32 {
            assert_eq!(c2s.get(&c), Some(&(2 * c - 1)));
        }
        assert_eq!(c2s.remove(&1), Some(1));
        assert!(c2s.get(&1).is_none());
        assert_eq!(c2s.get(&257), Some(&513));
        assert_eq!(c2s.remove(&257), Some(513));
        assert!(c2s.get(&257).is_none());
    }

    #[test]
    fn fused_unary_client_and_server_fast_paths() {
        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        let mut srv = H2RustTransport::new(Http2Config::default_for(Role::Server));
        srv.set_server_ready();
        pump_pair(&mut cli, &mut srv);
        let _ = collect_effects(&mut cli);
        let _ = collect_effects(&mut srv);

        // Normal unary RPC using fused client + fused server paths.
        // Client fused HEADERS + DATA(END_STREAM) emits exactly 2 wire frames.
        let cid = cli.client_start_unary_call_slices(&[b"req-hdr"], 7, &[b"hello"], 5, true);
        assert_eq!(cid, 1);
        let wire1 = drain_all(&mut cli);
        let mut dec = crate::frame::FrameDecoder::new(false, 16_384);
        let frames1 = dec.feed(&wire1).unwrap();
        assert_eq!(frames1.len(), 2);
        assert!(matches!(
            &frames1[0],
            crate::types::Frame::Headers { sid: 1, end_stream: false, block } if block == b"req-hdr"
        ));
        assert!(matches!(
            &frames1[1],
            crate::types::Frame::Data { sid: 1, end_stream: true, payload, .. } if payload == b"hello"
        ));
        srv.on_bytes(&wire1);
        let s_fx = collect_effects(&mut srv);
        assert!(s_fx.iter().any(|e| matches!(e, Effect::IncomingStream { sid: 1, .. })));
        assert!(s_fx.iter().any(|e| matches!(
            e,
            Effect::RecvData { id: 1, end_stream: true, payload } if payload == b"hello"
        )));

        assert!(srv.server_send_unary_response_slices(
            1,
            &[b"rsp-hdr"],
            7,
            &[b"world"],
            5,
            &[b"rsp-trl"],
            7,
            true,
        ));
        pump_pair(&mut cli, &mut srv);
        let c_fx = collect_effects(&mut cli);
        assert!(c_fx.iter().any(|e| matches!(e, Effect::RecvHeaders { id: 1, is_trailers: false, .. })));
        assert!(c_fx.iter().any(|e| matches!(e, Effect::RecvData { id: 1, payload, .. } if payload == b"world")));
        assert!(c_fx.iter().any(|e| matches!(e, Effect::RecvHeaders { id: 1, is_trailers: true, end_stream: true, .. })));
        assert!(cli.streams.is_empty());
        assert!(srv.streams.is_empty());

        // Split half-close unary RPC (finish=false on start, then finish separately).
        let cid_hc = cli.client_start_unary_call_slices(&[b"req-hc"], 6, &[b"part1"], 5, false);
        assert_eq!(cid_hc, 2);
        cli.client_finish_sends_opt(cid_hc, true);
        pump_pair(&mut cli, &mut srv);
        let s_fx_hc = collect_effects(&mut srv);
        assert!(s_fx_hc.iter().any(|e| matches!(e, Effect::RecvData { id: 3, payload, .. } if payload == b"part1")));
        assert!(s_fx_hc.iter().any(|e| matches!(e, Effect::RecvData { id: 3, end_stream: true, .. })));
        assert!(srv.server_send_unary_response_slices(3, &[b"rh"], 2, &[b"ok"], 2, &[b"rt"], 2, true));
        pump_pair(&mut cli, &mut srv);
        assert!(cli.streams.is_empty());
        assert!(srv.streams.is_empty());

        // Split data+finish RPC (0 bytes on start, then client_send_slices_and_finish).
        let cid_sf = cli.client_start_unary_call_slices(&[b"req-sf"], 6, &[], 0, false);
        assert_eq!(cid_sf, 3);
        let _ = drain_all(&mut cli); // drain HEADERS
        cli.client_send_slices_and_finish(cid_sf, &[b"body"], 4);
        let wire_sf = drain_all(&mut cli);
        let mut dec_sf = crate::frame::FrameDecoder::new(false, 16_384);
        let frames_sf = dec_sf.feed(&wire_sf).unwrap();
        assert_eq!(frames_sf.len(), 1);
        assert!(matches!(
            &frames_sf[0],
            crate::types::Frame::Data { sid: 5, end_stream: true, payload, .. } if payload == b"body"
        ));
        // Send HEADERS + fused DATA(END_STREAM) on a fresh stream for full roundtrip.
        let cid_sf2 = cli.client_start_unary_call_slices(&[b"req-sf2"], 7, &[], 0, false);
        assert_eq!(cid_sf2, 4);
        cli.client_send_slices_and_finish(cid_sf2, &[b"body2"], 5);
        pump_pair(&mut cli, &mut srv);
        let s_fx_sf = collect_effects(&mut srv);
        assert!(s_fx_sf.iter().any(|e| matches!(
            e,
            Effect::RecvData { id: 7, end_stream: true, payload } if payload == b"body2"
        )));
        assert!(srv.server_send_unary_response_slices(7, &[b"rh"], 2, &[b"ok"], 2, &[b"rt"], 2, true));
        pump_pair(&mut cli, &mut srv);
        // Clean up sid=5 on client via cancel so streams are empty.
        cli.client_cancel(cid_sf);
        pump_pair(&mut cli, &mut srv);
        assert!(cli.streams.is_empty());
        assert!(srv.streams.is_empty());

        // Outbuf pool take/free roundtrip.
        let cid_pool = cli.client_start_unary_call_slices(&[b"p"], 1, &[b"q"], 1, true);
        assert_eq!(cid_pool, 5);
        let (base, len) = cli.take_output_raw().unwrap();
        assert!(len > 0);
        unsafe { H2RustTransport::free_output_raw(base) };
        cli.client_cancel(cid_pool);
        pump_pair(&mut cli, &mut srv);

        // Large payload (> max_frame_size) exercises client fallback cleanly.
        let big = vec![0x42u8; 40_000];
        let cid2 = cli.client_start_unary_call_slices(&[b"req2"], 4, &[&big], big.len(), true);
        assert_eq!(cid2, 6);
        pump_pair(&mut cli, &mut srv);
        let s_fx2 = collect_effects(&mut srv);
        let recvd: usize = s_fx2
            .iter()
            .filter_map(|e| match e {
                Effect::RecvData { id: 11, payload, .. } => Some(payload.len()),
                _ => None,
            })
            .sum();
        assert_eq!(recvd, 40_000);
        // Oversized server response returns false without mutating stream state.
        assert!(!srv.server_send_unary_response_slices(
            11,
            &[b"r2"],
            2,
            &[&big],
            big.len(),
            &[b"t2"],
            2,
            true,
        ));
        assert!(srv.streams.contains_key(&11));
        srv.server_send_init_headers(11, b"r2");
        srv.server_send_data(11, b"ok");
        srv.server_provide_trailers(11, b"t2", true, false);
        pump_pair(&mut cli, &mut srv);
        assert!(cli.streams.is_empty());
        assert!(srv.streams.is_empty());
    }

    #[test]
    fn fused_unary_wire_lookahead_callbacks() {
        use crate::transport::BorrowedEvent;

        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        let mut srv = H2RustTransport::new(Http2Config::default_for(Role::Server));
        srv.set_server_ready();
        pump_pair(&mut cli, &mut srv);
        let _ = collect_effects(&mut cli);
        let _ = collect_effects(&mut srv);

        // Client emits HEADERS + DATA(END_STREAM); server feed_bytes_cb fuses into 1 UnaryRequest!
        let cid = cli.client_start_unary_call_slices(&[b"req-h"], 5, &[b"hello"], 5, true);
        assert_eq!(cid, 1);
        let c_wire = drain_all(&mut cli);
        let mut srv_got_unary = false;
        let mut srv_ev_count = 0usize;
        srv.feed_bytes_cb(&c_wire, &mut |ev| {
            srv_ev_count += 1;
            if let BorrowedEvent::UnaryRequest {
                sid: 1,
                hdr_block,
                data_payload,
                ..
            } = ev
            {
                assert_eq!(hdr_block, b"req-h");
                assert_eq!(data_payload, b"hello");
                srv_got_unary = true;
            }
        });
        assert!(srv_got_unary);
        assert_eq!(srv_ev_count, 1);

        // Server emits HEADERS + DATA + TRAILERS(END_STREAM); client feed_bytes_cb fuses into 1 UnaryResponse!
        assert!(srv.server_send_unary_response_slices(
            1,
            &[b"rsp-h"],
            5,
            &[b"world"],
            5,
            &[b"rsp-t"],
            5,
            true,
        ));
        let s_wire = drain_all(&mut srv);
        let mut cli_got_unary = false;
        let mut cli_ev_count = 0usize;
        cli.feed_bytes_cb(&s_wire, &mut |ev| {
            cli_ev_count += 1;
            if let BorrowedEvent::UnaryResponse {
                id: 1,
                init_block,
                data_payload,
                trail_block,
                ..
            } = ev
            {
                assert_eq!(init_block, b"rsp-h");
                assert_eq!(data_payload, b"world");
                assert_eq!(trail_block, b"rsp-t");
                cli_got_unary = true;
            }
        });
        assert!(cli_got_unary);
        assert_eq!(cli_ev_count, 1);
        assert!(cli.streams.is_empty());
        assert!(srv.streams.is_empty());
    }

    #[test]
    fn zero_copy_unary_split_and_streaming_data_deframe() {
        use crate::transport::BorrowedEvent;

        let mut cfg_c = Http2Config::default_for(Role::Client);
        cfg_c.max_frame_size = 16_384;
        cfg_c.init_stream_window = 256_000;
        cfg_c.init_conn_window = 256_000;
        let mut cfg_s = Http2Config::default_for(Role::Server);
        cfg_s.max_frame_size = 16_384;
        cfg_s.init_stream_window = 256_000;
        cfg_s.init_conn_window = 256_000;
        let mut cli = H2RustTransport::new(cfg_c);
        let mut srv = H2RustTransport::new(cfg_s);
        srv.set_server_ready();
        pump_pair(&mut cli, &mut srv);
        let _ = collect_effects(&mut cli);
        let _ = collect_effects(&mut srv);

        let req_payload: Vec<u8> = (0..40_000usize).map(|i| (i * 31 + 7) as u8).collect();
        let mut c_wire = Vec::new();
        let cid = cli.client_start_unary_zc(b"req-h", 0, req_payload.len(), true, |hdr, off, len| {
            match hdr {
                Some(ZcEmitHeader::Owned(base, hlen)) => {
                    let slice =
                        unsafe { std::slice::from_raw_parts(base.add(OUTBUF_PREFIX_LEN), hlen) };
                    c_wire.extend_from_slice(slice);
                    unsafe { H2RustTransport::free_output_raw(base) };
                }
                Some(ZcEmitHeader::Inline(slice)) => {
                    c_wire.extend_from_slice(slice);
                }
                None => {}
            }
            if len > 0 {
                c_wire.extend_from_slice(&req_payload[off..off + len]);
            }
        });
        assert_eq!(cid, 1);

        let mut srv_lpm = Vec::new();
        let mut srv_eos_count = 0usize;
        let mut srv_chunks = 0usize;
        for part in c_wire.chunks(1_000) {
            srv.feed_bytes_cb(part, &mut |ev| {
                if let BorrowedEvent::RecvData {
                    id: 1,
                    end_stream,
                    payload,
                    ..
                } = ev
                {
                    srv_chunks += 1;
                    srv_lpm.extend_from_slice(payload);
                    if end_stream {
                        srv_eos_count += 1;
                    }
                }
            });
        }
        assert_eq!(srv_eos_count, 1);
        assert!(srv_chunks > 3);
        assert_eq!(srv_lpm.len(), 5 + req_payload.len());
        assert_eq!(srv_lpm[0], 0);
        assert_eq!(
            u32::from_be_bytes([srv_lpm[1], srv_lpm[2], srv_lpm[3], srv_lpm[4]]) as usize,
            req_payload.len()
        );
        assert_eq!(&srv_lpm[5..], req_payload.as_slice());

        let rsp_payload: Vec<u8> = (0..40_000usize).map(|i| (i * 17 + 3) as u8).collect();
        let mut s_wire = Vec::new();
        assert!(srv.server_send_unary_zc(
            1,
            b"rsp-h",
            1,
            rsp_payload.len(),
            b"rsp-t",
            true,
            |hdr, off, len| {
                match hdr {
                    Some(ZcEmitHeader::Owned(base, hlen)) => {
                        let slice = unsafe {
                            std::slice::from_raw_parts(base.add(OUTBUF_PREFIX_LEN), hlen)
                        };
                        s_wire.extend_from_slice(slice);
                        unsafe { H2RustTransport::free_output_raw(base) };
                    }
                    Some(ZcEmitHeader::Inline(slice)) => {
                        s_wire.extend_from_slice(slice);
                    }
                    None => {}
                }
                if len > 0 {
                    s_wire.extend_from_slice(&rsp_payload[off..off + len]);
                }
            }
        ));
        let mut cli_lpm = Vec::new();
        let mut cli_got_trail = false;
        for part in s_wire.chunks(1_000) {
            cli.feed_bytes_cb(part, &mut |ev| match ev {
                BorrowedEvent::RecvData { id: 1, payload, .. } => {
                    cli_lpm.extend_from_slice(payload);
                }
                BorrowedEvent::RecvHeaders {
                    id: 1,
                    is_trailers: true,
                    ..
                } => {
                    cli_got_trail = true;
                }
                _ => {}
            });
        }
        assert!(cli_got_trail);
        assert_eq!(cli_lpm.len(), 5 + rsp_payload.len());
        assert_eq!(cli_lpm[0], 1);
        assert_eq!(&cli_lpm[5..], rsp_payload.as_slice());
        assert!(cli.streams.is_empty());
        assert!(srv.streams.is_empty());
    }

    #[test]
    fn streaming_send_msg_fast_path_client_and_server() {
        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        let mut srv = H2RustTransport::new(Http2Config::default_for(Role::Server));
        srv.set_server_ready();
        let c0 = drain_all(&mut cli);
        srv.on_bytes(&c0);
        let s0 = drain_all(&mut srv);
        cli.on_bytes(&s0);
        let c1 = drain_all(&mut cli);
        srv.on_bytes(&c1);
        let s1 = drain_all(&mut srv);
        cli.on_bytes(&s1);
        let _ = collect_effects(&mut cli);
        let _ = collect_effects(&mut srv);

        // Open bidirectional stream on client.
        let cid = cli.client_start_call_with_headers_slices(&[b"hdr"], 3, false);
        assert_eq!(cid, 1);
        assert!(cli.client_send_stream_msg_fast(cid, 0, b"ping"));
        let cw = drain_all(&mut cli);
        let mut got_req = Vec::new();
        srv.feed_bytes_cb(&cw, &mut |ev| {
            if let BorrowedEvent::RecvData { id: 1, end_stream: false, payload, .. } = ev {
                got_req.extend_from_slice(payload);
            }
        });
        assert_eq!(got_req, &[0, 0, 0, 0, 4, b'p', b'i', b'n', b'g']);

        // Server sends initial headers then fast streaming reply.
        srv.server_send_init_headers_slices(1, &[b"shdr"], 4, false);
        assert!(srv.server_send_stream_msg_fast(1, 0, b""));
        let sw = drain_all(&mut srv);
        let mut got_rsp = Vec::new();
        cli.feed_bytes_cb(&sw, &mut |ev| {
            if let BorrowedEvent::RecvData { id: 1, end_stream: false, payload, .. } = ev {
                got_rsp.extend_from_slice(payload);
            }
        });
        assert_eq!(got_rsp, &[0, 0, 0, 0, 0]);
        // Invalid stream returns false without panic.
        assert!(!cli.client_send_stream_msg_fast(999, 0, b"x"));
        assert!(!srv.server_send_stream_msg_fast(999, 0, b"x"));
    }

    #[test]
    fn fast_2cl_hot_data_and_unary_waves() {
        use crate::transport::BorrowedEvent;

        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        let mut srv = H2RustTransport::new(Http2Config::default_for(Role::Server));
        srv.set_server_ready();
        pump_pair(&mut cli, &mut srv);
        let _ = collect_effects(&mut cli);
        let _ = collect_effects(&mut srv);

        let c1 = cli.client_start_unary_fast(b"h1", 0, b"a", true);
        let c2 = cli.client_start_unary_fast(b"h2", 0, b"b", true);
        assert_eq!((c1, c2), (1, 2));
        let wire = drain_all(&mut cli);
        let mut req_sids = Vec::new();
        srv.feed_bytes_cb(&wire, &mut |ev| {
            if let BorrowedEvent::UnaryRequest { sid, .. } = ev {
                req_sids.push(sid);
            }
        });
        assert_eq!(req_sids, vec![1, 3]);

        assert!(srv.server_send_unary_fast(1, b"s1", 0, b"x", b"t1", true));
        assert!(srv.server_send_unary_fast(3, b"s2", 0, b"y", b"t2", true));
        let swire = drain_all(&mut srv);
        let mut rsp_ids = Vec::new();
        cli.feed_bytes_cb(&swire, &mut |ev| {
            if let BorrowedEvent::UnaryResponse { id, .. } = ev {
                rsp_ids.push(id);
            }
        });
        assert_eq!(rsp_ids, vec![1, 2]);
        assert!(cli.streams.is_empty());
        assert!(srv.streams.is_empty());

        // Coalesced streaming DATA wave on distinct open streams.
        let a = cli.client_start_call_with_headers_slices(&[b"sh"], 2, false);
        let b = cli.client_start_call_with_headers_slices(&[b"sh"], 2, false);
        let init_w = drain_all(&mut cli);
        srv.feed_bytes_cb(&init_w, &mut |_| {});
        assert!(cli.client_send_stream_msg_fast(a, 0, b"m1"));
        assert!(cli.client_send_stream_msg_fast(b, 0, b"m2"));
        let data_w = drain_all(&mut cli);
        let mut data_ids = Vec::new();
        srv.feed_bytes_cb(&data_w, &mut |ev| {
            if let BorrowedEvent::RecvData { id, end_stream: false, .. } = ev {
                data_ids.push(id);
            }
        });
        assert_eq!(data_ids, vec![5, 7]);
    }

    #[test]
    fn test_feed_bytes_batched_ordering_and_overflow() {
        use std::cell::RefCell;
        // Set up an open server transport with two open streaming streams (sid 1, 3).
        let mut srv_cfg = Http2Config::default_for(Role::Server);
        srv_cfg.init_stream_window = 1 << 20;
        let mut srv_h = Box::new(H2RustHandle {
            inner: H2RustTransport::new(srv_cfg),
            last_event_buf: Vec::new(),
        });
        srv_h.inner.set_server_ready();
        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        let mut wire = vec![0u8; 65536];
        let mut drain = |t: &mut H2RustTransport| -> Vec<u8> {
            let mut out = Vec::new();
            loop {
                let n = t.drain_output(&mut wire);
                if n == 0 {
                    break;
                }
                out.extend_from_slice(&wire[..n]);
            }
            out
        };
        // Complete client/server handshake.
        let c0 = drain(&mut cli);
        srv_h.inner.feed_bytes(&c0);
        srv_h.inner.flush();
        let s0 = drain(&mut srv_h.inner);
        cli.feed_bytes(&s0);
        cli.flush();
        let c1 = drain(&mut cli);
        srv_h.inner.feed_bytes(&c1);
        srv_h.inner.flush();
        let s1 = drain(&mut srv_h.inner);
        cli.feed_bytes(&s1);
        cli.flush();
        while srv_h.inner.poll_effect().is_some() {}

        // Open streams 1 and 3.
        let hdr = [0x83u8, 0x86, 0x41, 0x86, 0xa0, 0xe4, 0x1d, 0x13, 0x9d, 0x09];
        let _c1_id = cli.client_start_call_with_headers_slices(&[&hdr], hdr.len(), false);
        let _c2_id = cli.client_start_call_with_headers_slices(&[&hdr], hdr.len(), false);
        cli.flush();
        let open_bytes = drain(&mut cli);
        srv_h.inner.feed_bytes(&open_bytes);
        srv_h.inner.flush();
        while srv_h.inner.poll_effect().is_some() {}

        // Build raw wire payload: 5 DATA frames on sid=1 (cap=4 triggers 1 flush + 1 leftover),
        // then a PADDED DATA frame on sid=1 (must flush the 1 leftover before emitting via event_cb),
        // then DATA(END_STREAM) on sid=1 (must emit via event_cb),
        // then 2 DATA frames on sid=3 (returned in batch.chunk_count == 2).
        let mut frame_bytes = Vec::new();
        let push_frame = |dst: &mut Vec<u8>, ftype: u8, flags: u8, sid: u32, payload: &[u8]| {
            let l = payload.len();
            dst.push(((l >> 16) & 0xff) as u8);
            dst.push(((l >> 8) & 0xff) as u8);
            dst.push((l & 0xff) as u8);
            dst.push(ftype);
            dst.push(flags);
            dst.extend_from_slice(&(sid & 0x7fff_ffff).to_be_bytes());
            dst.extend_from_slice(payload);
        };
        for i in 0u8..5 {
            push_frame(&mut frame_bytes, 0, 0, 1, &[0, 0, 0, 0, 1, 0x10 + i]);
        }
        // Padded DATA frame: pad_len=2, payload=[0,0,0,0,1,0xAA], 2 pad bytes.
        push_frame(&mut frame_bytes, 0, 0x08, 1, &[2, 0, 0, 0, 0, 1, 0xAA, 0, 0]);
        // END_STREAM DATA frame on sid=1.
        push_frame(&mut frame_bytes, 0, 0x01, 1, &[0, 0, 0, 0, 1, 0xBB]);
        // Two regular DATA frames on sid=3.
        push_frame(&mut frame_bytes, 0, 0, 3, &[0, 0, 0, 0, 1, 0xC1]);
        push_frame(&mut frame_bytes, 0, 0, 3, &[0, 0, 0, 0, 1, 0xC2]);

        struct Log {
            entries: RefCell<Vec<(String, u32, u8)>>,
            flush_sizes: RefCell<Vec<usize>>,
        }
        let log = Log {
            entries: RefCell::new(Vec::new()),
            flush_sizes: RefCell::new(Vec::new()),
        };
        unsafe extern "C" fn on_ev(ctx: *mut c_void, ev: *const H2RustEvent) {
            let log = unsafe { &*(ctx as *const Log) };
            let ev = unsafe { &*ev };
            let b = if ev.data_len > 0 {
                unsafe { *ev.data_ptr.add(ev.data_len - 1) }
            } else {
                0
            };
            log.entries
                .borrow_mut()
                .push((format!("ev:{}:{}", ev.kind, ev.flags), ev.id, b));
        }
        unsafe extern "C" fn on_flush(
            ctx: *mut c_void,
            chunks: *const H2RustDataChunk,
            count: usize,
        ) {
            let log = unsafe { &*(ctx as *const Log) };
            log.flush_sizes.borrow_mut().push(count);
            for i in 0..count {
                let c = unsafe { *chunks.add(i) };
                let b = unsafe { *c.ptr.add(c.len as usize - 1) };
                log.entries.borrow_mut().push(("chunk".to_string(), c.id, b));
            }
        }
        let mut chunks = [H2RustDataChunk {
            ptr: ptr::null(),
            id: 0,
            len: 0,
        }; 4];
        let mut batch = H2RustReadBatch {
            chunks: chunks.as_mut_ptr(),
            chunks_cap: 4,
            chunk_count: 0,
            min_read_size: 0,
            output_len: 0,
            data_bytes: 0,
            consumed_bytes: 0,
            read_flags: 0,
            event_cb: Some(on_ev),
            flush_chunks_cb: Some(on_flush),
            ctx: (&log as *const Log) as *mut c_void,
        };
        let raw_h = Box::into_raw(srv_h);
        unsafe {
            h2rust_feed_bytes_batched(
                raw_h,
                frame_bytes.as_ptr(),
                frame_bytes.len(),
                &mut batch,
                1,
            );
        }
        // Remaining 2 chunks on sid=3 must be returned directly in batch without flush_cb.
        // Note: contiguous PADDED DATA is also zero-copy inside `frame_bytes`, so it safely
        // batches with chunk #5 -> flush_sizes == [4, 2] strictly before END_STREAM (ev:5:1).
        assert_eq!(batch.chunk_count, 2);
        assert_eq!(*log.flush_sizes.borrow(), vec![4, 2]);
        for i in 0..batch.chunk_count {
            let c = chunks[i];
            let b = unsafe { *c.ptr.add(c.len as usize - 1) };
            log.entries.borrow_mut().push(("tail".to_string(), c.id, b));
        }
        let got: Vec<(String, u32, u8)> = log.entries.borrow().clone();
        assert_eq!(
            got,
            vec![
                ("chunk".to_string(), 1, 0x10),
                ("chunk".to_string(), 1, 0x11),
                ("chunk".to_string(), 1, 0x12),
                ("chunk".to_string(), 1, 0x13),
                ("chunk".to_string(), 1, 0x14),
                ("chunk".to_string(), 1, 0xAA),
                ("ev:5:1".to_string(), 1, 0xBB),
                ("tail".to_string(), 3, 0xC1),
                ("tail".to_string(), 3, 0xC2),
            ]
        );
        // Also verify split PADDED DATA (reassembled in decoder.payload_buf, NOT in input)
        // is delivered via event_cb rather than returning a dangling chunk pointer.
        let mut split_padded = Vec::new();
        push_frame(&mut split_padded, 0, 0x08, 3, &[2, 0, 0, 0, 0, 1, 0xDD, 0, 0]);
        let mid = 12;
        log.entries.borrow_mut().clear();
        log.flush_sizes.borrow_mut().clear();
        unsafe {
            h2rust_feed_bytes_batched(raw_h, split_padded[..mid].as_ptr(), mid, &mut batch, 0);
            assert_eq!(batch.chunk_count, 0);
            h2rust_feed_bytes_batched(
                raw_h,
                split_padded[mid..].as_ptr(),
                split_padded.len() - mid,
                &mut batch,
                1,
            );
            assert_eq!(batch.chunk_count, 0);
        }
        assert_eq!(
            *log.entries.borrow(),
            vec![("ev:5:0".to_string(), 3, 0xDD)]
        );
        unsafe {
            drop(Box::from_raw(raw_h));
        }
    }

    #[test]
    fn test_prepare_and_take_output_or_inline_and_zc_hdrs() {
        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        // Client preface is 24 bytes + SETTINGS frame (> 23 B) -> kind == 1
        let mut inline_buf = [0u8; 23];
        let (kind, base1, len1) = unsafe {
            cli.prepare_and_take_output_or_inline_raw(inline_buf.as_mut_ptr(), 23)
        };
        assert_eq!(kind & 0x3f, 1);
        // Client initial preface + SETTINGS has no DATA/HEADERS/WINDOW_UPDATE -> PING_RESET unset.
        assert_eq!(kind & crate::transport::H2RUST_TAKE_FLAG_PING_RESET, 0);
        assert!(!base1.is_null());
        assert_eq!(base1 as usize % 8, 0);
        assert!(len1 >= 24);
        assert_eq!(
            unsafe { std::slice::from_raw_parts(base1.add(OUTBUF_PREFIX_LEN), 24) },
            b"PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"
        );
        unsafe { H2RustTransport::free_output_raw(base1) };

        // Empty output -> kind == 0
        let (kind0, _, _) = unsafe {
            cli.prepare_and_take_output_or_inline_raw(inline_buf.as_mut_ptr(), 23)
        };
        assert_eq!(kind0, 0);

        // Tiny frame (17 bytes <= 23 B, e.g. PING) -> kind == 2 inline copy
        let _ = cli.send_ping();
        let (kind2, base2, len2) = unsafe {
            cli.prepare_and_take_output_or_inline_raw(inline_buf.as_mut_ptr(), 23)
        };
        assert_eq!(kind2, 2);
        assert!(base2.is_null());
        assert_eq!(len2, 17);
        assert_eq!(inline_buf[3], 6); // FRAME_PING

        // Larger frame (> 23 B, e.g. 2 PINGs = 34 bytes) -> kind == 1
        let _ = cli.send_ping();
        let _ = cli.send_ping();
        let (kind3, base3, len3) = unsafe {
            cli.prepare_and_take_output_or_inline_raw(inline_buf.as_mut_ptr(), 23)
        };
        assert_eq!(kind3, 1);
        assert!(!base3.is_null());
        assert_eq!(len3, 34);
        unsafe { H2RustTransport::free_output_raw(base3) };

        // Verify ZC multi-chunk emits Owned for chunk 0 and Inline(9B) for chunks 1..N!
        let mut cli2 = H2RustTransport::new(Http2Config::default_for(Role::Client));
        let mut srv = H2RustTransport::new(Http2Config::default_for(Role::Server));
        srv.set_server_ready();
        pump_pair(&mut cli2, &mut srv);
        let _ = collect_effects(&mut cli2);
        let _ = collect_effects(&mut srv);
        let mut owned_cnt = 0usize;
        let mut inline_cnt = 0usize;
        let cid = cli2.client_start_unary_zc(b"h", 0, 40_000, true, |hdr, _off, _len| match hdr {
            Some(ZcEmitHeader::Owned(b, _l)) => {
                owned_cnt += 1;
                unsafe { H2RustTransport::free_output_raw(b) };
            }
            Some(ZcEmitHeader::Inline(s)) => {
                assert_eq!(s.len(), 9);
                inline_cnt += 1;
            }
            None => {}
        });
        assert!(cid > 0);
        assert_eq!(owned_cnt, 1);
        assert_eq!(inline_cnt, 2); // 40,005 bytes across 3 x 16,384B frames -> 1 owned + 2 inline 9B
    }

    #[test]
    fn feed_small_stream_fast_matches_general_and_falls_back_cleanly() {
        let mut cfg_c = Http2Config::default_for(Role::Client);
        cfg_c.init_conn_window = 4 * 1024 * 1024;
        cfg_c.init_stream_window = 4 * 1024 * 1024;
        let mut cfg_s = Http2Config::default_for(Role::Server);
        cfg_s.init_conn_window = 4 * 1024 * 1024;
        cfg_s.init_stream_window = 4 * 1024 * 1024;
        let mut cli = H2RustTransport::new(cfg_c);
        let mut srv = H2RustTransport::new(cfg_s);
        srv.set_server_ready();
        pump_pair(&mut cli, &mut srv);
        let _ = collect_effects(&mut cli);
        let _ = collect_effects(&mut srv);

        // Open 2 streams from client to server.
        let c1 = cli.client_start_call_with_headers_slices(&[b"\x83"], 1, false);
        let c2 = cli.client_start_call_with_headers_slices(&[b"\x83"], 1, false);
        assert!(c1 > 0 && c2 > 0);
        pump_pair(&mut cli, &mut srv);
        let _ = collect_effects(&mut cli);
        let _ = collect_effects(&mut srv);

        // Helper to build a single DATA frame with LPM header.
        let mk_data = |sid: u32, cmp: u8, payload: &[u8]| -> Vec<u8> {
            let flen = 5 + payload.len();
            let mut v = Vec::with_capacity(9 + flen);
            v.extend_from_slice(&[(flen >> 16) as u8, (flen >> 8) as u8, flen as u8, 0, 0]);
            v.extend_from_slice(&sid.to_be_bytes());
            v.push(cmp);
            v.extend_from_slice(&(payload.len() as u32).to_be_bytes());
            v.extend_from_slice(payload);
            v
        };

        // 1) Single 0B DATA+LPM frame -> all_clean (bit 63 set), count == 1.
        let f1 = mk_data(1, 0, b"");
        let mut out = [H2RustStreamMsg {
            lpm_ptr: ptr::null(),
            id: 0,
            data_len: 0,
            mlen: 0,
            cmp: 0,
        }; 8];
        let mut srv_h = H2RustHandle {
            inner: srv,
            last_event_buf: Vec::new(),
        };
        let p1 = unsafe {
            h2rust_feed_small_stream_fast(&mut srv_h, f1.as_ptr(), f1.len(), out.as_mut_ptr(), 8)
        };
        assert_eq!(p1 >> 63, 1);
        assert_eq!(p1 & 0xffff, 1);
        assert_eq!(out[0].id, 1);
        assert_eq!(out[0].data_len, 5);
        assert_eq!(out[0].mlen, 0);
        assert_eq!(out[0].cmp, 0);

        // 2) Multi-frame wave (0B + 7B compressed) -> all_clean, count == 2.
        let mut wave = mk_data(1, 0, b"");
        wave.extend_from_slice(&mk_data(3, 1, b"abcdefg"));
        let p2 = unsafe {
            h2rust_feed_small_stream_fast(&mut srv_h, wave.as_ptr(), wave.len(), out.as_mut_ptr(), 8)
        };
        assert_eq!(p2 >> 63, 1);
        assert_eq!(p2 & 0xffff, 2);
        assert_eq!(out[0].id, 1);
        assert_eq!(out[0].mlen, 0);
        assert_eq!(out[1].id, 3);
        assert_eq!(out[1].data_len, 12);
        assert_eq!(out[1].mlen, 7);
        assert_eq!(out[1].cmp, 1);
        assert_eq!(unsafe { slice::from_raw_parts(out[1].lpm_ptr.add(5), 7) }, b"abcdefg");

        // 3) Mixed buffer: 1 valid DATA + 1 PING -> partial (bit 63 == 0), count == 1, consumed == 14.
        let mut mixed = mk_data(1, 0, b"");
        mixed.extend_from_slice(&[0, 0, 8, 6, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8]);
        let p3 = unsafe {
            h2rust_feed_small_stream_fast(&mut srv_h, mixed.as_ptr(), mixed.len(), out.as_mut_ptr(), 8)
        };
        assert_eq!(p3 >> 63, 0);
        assert_eq!(p3 & 0xffff, 1);
        assert_eq!((p3 >> 16) as usize, 14);
        assert_eq!(out[0].id, 1);

        // 4) Invalid LPM length mismatch on frame 0 -> returns 0 with ZERO state mutation.
        let mut bad = mk_data(1, 0, b"hi");
        bad[13] = 99; // mlen=99 != flen-5=2
        let p4 = unsafe {
            h2rust_feed_small_stream_fast(&mut srv_h, bad.as_ptr(), bad.len(), out.as_mut_ptr(), 8)
        };
        assert_eq!(p4, 0);

        // 5) Pending output_len > 0 -> returns 0 so caller flushes pending output normally.
        let _ = srv_h.inner.send_ping();
        let p5 = unsafe {
            h2rust_feed_small_stream_fast(&mut srv_h, f1.as_ptr(), f1.len(), out.as_mut_ptr(), 8)
        };
        assert_eq!(p5, 0);
    }

    #[test]
    fn ffi_with_slices_slow_null_and_fill_up_to_2_safety() {
        let a = b"abc";
        let b = b"de";
        let slices = [
            H2RustSlice { ptr: a.as_ptr(), len: a.len() },
            H2RustSlice { ptr: ptr::null(), len: 1024 },
            H2RustSlice { ptr: b.as_ptr(), len: b.len() },
            H2RustSlice { ptr: ptr::null(), len: usize::MAX },
        ];
        // Null slices must contribute 0 bytes (never inflating total or overflowing).
        let (cnt, tot) = unsafe {
            with_slices(slices.as_ptr(), slices.len(), |sl, total| {
                let actual: usize = sl.iter().map(|x| x.len()).sum();
                assert_eq!(total, actual);
                (sl.len(), total)
            })
        };
        assert_eq!(cnt, 4);
        assert_eq!(tot, 5);

        // fill_up_to_2 with null pointer + non-zero count must not dereference.
        let mut buf: [&[u8]; 2] = [&[], &[]];
        let res = unsafe { fill_up_to_2(ptr::null(), 2, &mut buf) };
        assert_eq!(res, Some((0, 0)));
    }

    #[test]
    fn ffi_handshake_settings_clamped() {
        let mut cfg = Http2Config::default_for(Role::Client);
        cfg.handshake = Some(HandshakeSettings {
            sent_init_win: u32::MAX,
            sent_max_conc: 100,
            sent_max_frame: 100,
            peer_init_win: u32::MAX,
            peer_max_conc: 100,
            peer_max_frame: u32::MAX,
            peer_header_table_size: 4096,
            peer_allow_true_binary: true,
            peer_preferred_crypto_frame_size: 0,
            peer_allow_security_frame: false,
        });
        let clamped = cfg.clamp();
        let hs = clamped.handshake.unwrap();
        assert_eq!(hs.sent_init_win, crate::types::MAX_WINDOW_SIZE as u32);
        assert_eq!(hs.sent_max_frame, crate::types::DEFAULT_MAX_FRAME_SIZE);
        assert_eq!(hs.peer_init_win, crate::types::MAX_WINDOW_SIZE as u32);
        assert_eq!(hs.peer_max_frame, crate::types::MAX_MAX_FRAME_SIZE);
    }

    #[test]
    fn part2_padded_data_flow_control_and_bypass_rejected() {
        use crate::types::{FLAG_END_HEADERS, FLAG_PADDED, FRAME_DATA, FRAME_HEADERS, FRAME_RST_STREAM};
        let mut srv_cfg = Http2Config::default_for(Role::Server);
        srv_cfg.init_conn_window = 65_535;
        srv_cfg.init_stream_window = 100;
        let mut srv = H2RustTransport::new(srv_cfg);
        srv.set_server_ready();
        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        pump_pair(&mut cli, &mut srv);

        // Open stream 1 with HEADERS(END_HEADERS).
        let mut wire = Vec::new();
        crate::frame::encode_headers(&mut wire, 1, b"\x82", false, 16_384);
        // Send padded DATA: pad_len=50, payload="abcd" (4B), 50 pad bytes => wire_len = 55.
        let mut padded_body = Vec::with_capacity(55);
        padded_body.push(50u8);
        padded_body.extend_from_slice(b"abcd");
        padded_body.resize(55, 0);
        let wl = padded_body.len();
        wire.extend_from_slice(&[
            ((wl >> 16) & 0xff) as u8,
            ((wl >> 8) & 0xff) as u8,
            (wl & 0xff) as u8,
            FRAME_DATA,
            FLAG_PADDED,
            0, 0, 0, 1,
        ]);
        wire.extend_from_slice(&padded_body);
        srv.on_bytes(&wire);
        // Full 55 wire bytes must be debited from conn_fc and stream fc, while buffered_recv_bytes is only 4.
        assert_eq!(srv.conn_fc.recv_win, 65_535 - 55);
        // Server must emit stream WINDOW_UPDATE for the 51 pad bytes (51 >= init/2 = 50)!
        let out = drain_all(&mut srv);
        let mut dec = crate::frame::FrameDecoder::new(false, 16_384);
        let frames = dec.feed(&out).unwrap();
        assert!(
            frames.iter().any(|f| matches!(f, crate::types::Frame::WindowUpdate { sid: 1, delta } if *delta == 51)),
            "expected stream WINDOW_UPDATE(51) for padding bytes, got {frames:?}"
        );

        // Now test zero-payload padded bypass: pad_len=150 (wire_len=151 > remaining stream window 96) => RST_STREAM(FLOW_CONTROL_ERROR).
        let mut bad = Vec::new();
        let mut pad_only = vec![150u8];
        pad_only.resize(151, 0);
        bad.extend_from_slice(&[0, 0, 151, FRAME_DATA, FLAG_PADDED, 0, 0, 0, 1]);
        bad.extend_from_slice(&pad_only);
        let conn_before = srv.conn_fc.recv_win;
        srv.on_bytes(&bad);
        // Conn window MUST still be debited by 151 bytes on stream FC error, and stream 1 must be removed.
        assert_eq!(srv.conn_fc.recv_win, conn_before - 151);
        assert!(srv.streams.get(&1).is_none());
        let out2 = drain_all(&mut srv);
        let frames2 = dec.feed(&out2).unwrap();
        assert!(
            frames2.iter().any(|f| matches!(f, crate::types::Frame::RstStream { sid: 1, code } if *code == crate::types::ErrorCode::FlowControlError as u32)),
            "expected RST_STREAM(FlowControlError), got {frames2:?}"
        );
        let _ = (FLAG_END_HEADERS, FRAME_HEADERS, FRAME_RST_STREAM);
    }

    #[test]
    fn part2_mid_buffer_settings_max_frame_size_increase() {
        use crate::types::{FLAG_ACK, FRAME_DATA, FRAME_SETTINGS};
        let mut srv_cfg = Http2Config::default_for(Role::Server);
        srv_cfg.max_frame_size = 65_536;
        srv_cfg.init_conn_window = 1_048_576;
        srv_cfg.init_stream_window = 1_048_576;
        let mut srv = H2RustTransport::new(srv_cfg);
        srv.set_server_ready();
        // Drain server's initial SETTINGS (advertising MAX_FRAME_SIZE=65536).
        let _ = drain_all(&mut srv);

        // Client sends preface + empty SETTINGS + HEADERS(1) first.
        let mut setup = Vec::new();
        setup.extend_from_slice(crate::types::CLIENT_PREFACE);
        setup.extend_from_slice(&[0, 0, 0, FRAME_SETTINGS, 0, 0, 0, 0, 0]);
        crate::frame::encode_headers(&mut setup, 1, b"\x82", false, 16_384);
        srv.on_bytes(&setup);
        let _ = drain_all(&mut srv);
        assert!(!srv.is_closed());

        // Now coalesce [SETTINGS ACK][DATA(len=32768)] into ONE buffer!
        let mut coalesced = Vec::with_capacity(9 + 9 + 32_768);
        coalesced.extend_from_slice(&[0, 0, 0, FRAME_SETTINGS, FLAG_ACK, 0, 0, 0, 0]);
        let dlen = 32_768usize;
        coalesced.extend_from_slice(&[
            ((dlen >> 16) & 0xff) as u8,
            ((dlen >> 8) & 0xff) as u8,
            (dlen & 0xff) as u8,
            FRAME_DATA,
            0,
            0, 0, 0, 1,
        ]);
        coalesced.resize(coalesced.len() + dlen, 0xAB);

        let mut got_data = 0usize;
        srv.feed_bytes_cb(&coalesced, &mut |ev| {
            if let BorrowedEvent::RecvData { id: 1, payload, .. } = ev {
                got_data += payload.len();
            }
        });
        assert!(!srv.is_closed(), "coalesced SETTINGS ACK + 32KiB DATA must not trigger FRAME_SIZE_ERROR");
        assert_eq!(got_data, 32_768);
    }

    #[test]
    fn part2_fast_read_clean_flushes_refused_stream_rst() {
        let mut srv_cfg = Http2Config::default_for(Role::Server);
        srv_cfg.max_concurrent_streams = 1;
        let mut srv = H2RustTransport::new(srv_cfg);
        srv.set_server_ready();
        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        pump_pair(&mut cli, &mut srv);
        // Drain all effects/output so FAST_READ_CLEAN == 1.
        while srv.poll_effect().is_some() {}
        let _ = drain_all(&mut srv);
        assert_eq!(srv.output_len(), 0);

        // Open stream 1, then exceed max_concurrent_streams with stream 3 in a steady-state read.
        let mut wire = Vec::new();
        crate::frame::encode_headers(&mut wire, 1, b"\x82", false, 16_384);
        crate::frame::encode_headers(&mut wire, 3, b"\x82", false, 16_384);
        srv.feed_bytes_cb(&wire, &mut |_| {});
        // finish_read_fast_or_slow must NOT skip flush_all()!
        let _ = srv.finish_read_fast_or_slow();
        let out = drain_all(&mut srv);
        let mut dec = crate::frame::FrameDecoder::new(false, 16_384);
        let frames = dec.feed(&out).unwrap();
        assert!(
            frames.iter().any(|f| matches!(f, crate::types::Frame::RstStream { sid: 3, code } if *code == crate::types::ErrorCode::RefusedStream as u32)),
            "expected RST_STREAM(RefusedStream) for sid 3, got {frames:?}"
        );
    }

    #[test]
    fn part2_init_stream_window_zero_emits_initial_update() {
        let mut srv_cfg = Http2Config::default_for(Role::Server);
        srv_cfg.init_stream_window = 0;
        let mut srv = H2RustTransport::new(srv_cfg);
        srv.set_server_ready();
        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        pump_pair(&mut cli, &mut srv);

        let mut wire = Vec::new();
        crate::frame::encode_headers(&mut wire, 1, b"\x82", false, 16_384);
        srv.on_bytes(&wire);
        let out = drain_all(&mut srv);
        let mut dec = crate::frame::FrameDecoder::new(false, 16_384);
        let frames = dec.feed(&out).unwrap();
        assert!(
            frames.iter().any(|f| matches!(f, crate::types::Frame::WindowUpdate { sid: 1, delta: 1 })),
            "expected initial stream WINDOW_UPDATE(1) when init_stream_window == 0, got {frames:?}"
        );
    }

    #[test]
    fn part4_server_init_headers_writability_and_return_status() {
        let mut srv = H2RustTransport::new(Http2Config::default_for(Role::Server));
        srv.set_server_ready();
        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        pump_pair(&mut cli, &mut srv);

        assert!(!srv.server_can_send_init_headers_now(1));
        assert!(!srv.server_send_init_headers_slices(1, &[b"\x88"], 1, false));

        let mut wire = Vec::new();
        crate::frame::encode_headers(&mut wire, 1, b"\x82", false, 16_384);
        srv.on_bytes(&wire);
        assert!(srv.server_can_send_init_headers_now(1));
        assert!(srv.server_send_init_headers_slices(1, &[b"\x88"], 1, false));
        // Duplicate init headers must be rejected before encoding.
        assert!(!srv.server_can_send_init_headers_now(1));
        assert!(!srv.server_send_init_headers_slices(1, &[b"\x88"], 1, false));
    }

    #[test]
    fn part4_client_can_provide_init_headers_now_matches_provide() {
        let mut srv_cfg = Http2Config::default_for(Role::Server);
        srv_cfg.max_concurrent_streams = 1;
        let mut srv = H2RustTransport::new(srv_cfg);
        srv.set_server_ready();
        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        pump_pair(&mut cli, &mut srv);

        let cid1 = cli.client_queue_call();
        assert_ne!(cid1, 0);
        assert!(cli.client_can_provide_init_headers_now(cid1));
        assert!(cli.client_provide_init_headers_slices(cid1, &[b"\x82"], 1));
        assert!(!cli.client_can_provide_init_headers_now(cid1));
        assert!(!cli.client_provide_init_headers_slices(cid1, &[b"\x82"], 1));
    }

    #[test]
    fn part6_continuation_and_ping_and_settings_and_rapid_reset_caps() {
        // 1. CONTINUATION zero-byte flood (CVE-2024-27316).
        let mut srv = H2RustTransport::new(Http2Config::default_for(Role::Server));
        srv.set_server_ready();
        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        pump_pair(&mut cli, &mut srv);
        let mut wire = Vec::new();
        crate::frame::write_header(&mut wire, 1, crate::types::FRAME_HEADERS, 0, 1);
        wire.push(0x82);
        for _ in 0..1030 {
            crate::frame::write_header(&mut wire, 0, crate::types::FRAME_CONTINUATION, 0, 1);
        }
        srv.on_bytes(&wire);
        assert!(srv.is_closed(), "CONTINUATION flood must close transport");

        // 2. PING flood without flushing acks.
        let mut srv2 = H2RustTransport::new(Http2Config::default_for(Role::Server));
        srv2.set_server_ready();
        let mut cli2 = H2RustTransport::new(Http2Config::default_for(Role::Client));
        pump_pair(&mut cli2, &mut srv2);
        let mut ping_wire = Vec::new();
        for i in 1u64..=70 {
            crate::frame::encode_ping(&mut ping_wire, false, i);
        }
        srv2.feed_bytes(&ping_wire);
        assert!(srv2.is_closed(), "PING flood must close transport");

        // 3. SETTINGS flood without flushing acks.
        let mut srv3 = H2RustTransport::new(Http2Config::default_for(Role::Server));
        srv3.set_server_ready();
        let mut cli3 = H2RustTransport::new(Http2Config::default_for(Role::Client));
        pump_pair(&mut cli3, &mut srv3);
        let mut set_wire = Vec::new();
        for _ in 0..70 {
            crate::frame::encode_settings(&mut set_wire, &[]);
        }
        srv3.feed_bytes(&set_wire);
        assert!(srv3.is_closed(), "SETTINGS flood must close transport");

        // 4. Rapid Reset (CVE-2023-44487).
        let mut srv4 = H2RustTransport::new(Http2Config::default_for(Role::Server));
        srv4.set_server_ready();
        let mut cli4 = H2RustTransport::new(Http2Config::default_for(Role::Client));
        pump_pair(&mut cli4, &mut srv4);
        let mut rst_wire = Vec::new();
        for i in 0..1005u32 {
            let sid = 1 + i * 2;
            crate::frame::encode_headers(&mut rst_wire, sid, b"\x82", false, 16_384);
            crate::frame::encode_rst_stream(&mut rst_wire, sid, crate::types::ErrorCode::Cancel as u32);
        }
        srv4.on_bytes(&rst_wire);
        assert!(srv4.is_closed(), "Rapid Reset flood must close transport");
    }

    #[test]
    fn part6_conn_recv_window_backpressure_and_release() {
        let mut srv_cfg = Http2Config::default_for(Role::Server);
        srv_cfg.init_conn_window = 65_535;
        srv_cfg.init_stream_window = 65_535;
        let mut srv = H2RustTransport::new(srv_cfg);
        srv.set_server_ready();
        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        pump_pair(&mut cli, &mut srv);
        let _ = drain_all(&mut srv);

        // Open stream 1 and send 40 KiB of unconsumed DATA (> half of 65535).
        let mut wire = Vec::new();
        crate::frame::encode_headers(&mut wire, 1, b"\x82", false, 16_384);
        let chunk = vec![0u8; 10_000];
        for _ in 0..4 {
            crate::frame::encode_data(&mut wire, 1, &chunk, false);
        }
        srv.on_bytes(&wire);
        assert_eq!(srv.conn_buffered_recv_bytes, 40_000);
        // Because all 40 KiB are still unconsumed, effective target = 65535 - 40000 = 25535 <= recv_win (25535):
        // server MUST NOT send a connection WINDOW_UPDATE yet!
        let out = drain_all(&mut srv);
        let mut dec = crate::frame::FrameDecoder::new(false, 16_384);
        let frames = dec.feed(&out).unwrap();
        assert!(
            !frames.iter().any(|f| matches!(f, crate::types::Frame::WindowUpdate { sid: 0, .. })),
            "unconsumed bytes must hold back connection WINDOW_UPDATE, got {frames:?}"
        );

        // Once app consumes 40 KiB, server immediately sends connection WINDOW_UPDATE(40000).
        srv.server_consumed(1, 40_000);
        srv.flush();
        assert_eq!(srv.conn_buffered_recv_bytes, 0);
        let out2 = drain_all(&mut srv);
        let frames2 = dec.feed(&out2).unwrap();
        assert!(
            frames2.iter().any(|f| matches!(f, crate::types::Frame::WindowUpdate { sid: 0, delta: 40_000 })),
            "expected conn WINDOW_UPDATE(40000) after consume, got {frames2:?}"
        );
    }

    #[test]
    fn part7_urgent_control_flag_set_and_cleared() {
        let mut srv = H2RustTransport::new(Http2Config::default_for(Role::Server));
        srv.set_server_ready();
        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        pump_pair(&mut cli, &mut srv);
        let _ = drain_all(&mut cli);
        let _ = drain_all(&mut srv);
        assert!(!cli.has_urgent_control());
        assert!(!srv.has_urgent_control());

        // Normal client unary RPC data must NOT mark urgent_control_out.
        let cid = cli.client_start_unary_fast(b"\x82", 0, b"hi", true);
        assert_ne!(cid, 0);
        assert!(!cli.has_urgent_control());
        let _ = drain_all(&mut cli);

        // Incoming PING must mark urgent_control_out until output is drained.
        let mut ping_wire = Vec::new();
        crate::frame::encode_ping(&mut ping_wire, false, 0x1234);
        srv.on_bytes(&ping_wire);
        assert!(srv.has_urgent_control());
        let mut inline_buf = [0u8; 64];
        let (kind, _ptr, len) = unsafe {
            srv.prepare_and_take_output_or_inline_raw(inline_buf.as_mut_ptr(), inline_buf.len())
        };
        assert_eq!(kind, 2);
        assert_eq!(len, 17);
        assert!(!srv.has_urgent_control());

        // Incoming SETTINGS must mark urgent_control_out for SETTINGS ACK.
        let mut set_wire = Vec::new();
        crate::frame::encode_settings(&mut set_wire, &[]);
        srv.on_bytes(&set_wire);
        assert!(srv.has_urgent_control());
        let taken = srv.take_output_raw();
        assert!(taken.is_some());
        assert!(!srv.has_urgent_control());
        if let Some((base, _)) = taken {
            unsafe { H2RustTransport::free_output_raw(base) };
        }
    }

    #[test]
    fn part8_ack_pings_false_and_goaway_debug_and_settings_timeout() {
        // 1. ack_pings == false suppresses PING ACK while still emitting PingReceived on server.
        let mut srv_cfg = Http2Config::default_for(Role::Server);
        srv_cfg.ack_pings = false;
        let mut srv = H2RustTransport::new(srv_cfg);
        srv.set_server_ready();
        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        pump_pair(&mut cli, &mut srv);
        let _ = drain_all(&mut srv);
        while srv.poll_effect().is_some() {}

        let opaque = cli.send_ping();
        let wire = drain_all(&mut cli);
        srv.on_bytes(&wire);
        assert_eq!(srv.output_len(), 0, "ack_pings=false must not emit PING ACK");
        let mut saw_ping_recvd = false;
        while let Some(ev) = srv.poll_effect() {
            if matches!(ev, Effect::PingReceived { opaque: op } if op == opaque) {
                saw_ping_recvd = true;
            }
        }
        assert!(saw_ping_recvd, "server must emit PingReceived effect");

        // 2. disconnect_with_debug transmits GOAWAY debug bytes to peer.
        srv.disconnect_with_debug(ErrorCode::EnhanceYourCalm as u32, b"too_many_pings");
        let goaway_wire = drain_all(&mut srv);
        cli.on_bytes(&goaway_wire);
        let mut saw_debug = false;
        while let Some(ev) = cli.poll_effect() {
            if let Effect::GoAwayReceived {
                error_code, debug, ..
            } = ev
            {
                assert_eq!(error_code, ErrorCode::EnhanceYourCalm as u32);
                assert_eq!(debug, b"too_many_pings");
                saw_debug = true;
            }
        }
        assert!(saw_debug, "client must receive GOAWAY debug payload");

        // 3. settings_timeout_ms arms TIMER_SETTINGS_ACK and closes on timeout.
        let mut cli_cfg = Http2Config::default_for(Role::Client);
        cli_cfg.settings_timeout_ms = 5000;
        let mut cli2 = H2RustTransport::new(cli_cfg);
        let mut saw_set_timer = false;
        while let Some(ev) = cli2.poll_effect() {
            if matches!(
                ev,
                Effect::SetTimer {
                    timer_id: crate::types::TIMER_SETTINGS_ACK,
                    duration_ms: 5000
                }
            ) {
                saw_set_timer = true;
            }
        }
        assert!(saw_set_timer, "initial SETTINGS must arm TIMER_SETTINGS_ACK");
        cli2.on_timer(crate::types::TIMER_SETTINGS_ACK);
        assert!(cli2.is_closed(), "SETTINGS timeout must close transport");
    }

    #[test]
    fn part9_goaway_distinguishes_not_sent_on_wire_vs_not_seen_by_server() {
        let mut srv_cfg = Http2Config::default_for(Role::Server);
        srv_cfg.max_concurrent_streams = 2;
        let mut srv = H2RustTransport::new(srv_cfg);
        srv.set_server_ready();
        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        pump_pair(&mut cli, &mut srv);
        while cli.poll_effect().is_some() {}

        // Start 2 active calls (sid 1, 3) and 1 queued call (cid 3, never sent on wire).
        let cid1 = cli.client_start_unary_fast(b"\x82", 0, b"a", true);
        let cid2 = cli.client_start_unary_fast(b"\x82", 0, b"b", true);
        let cid3 = cli.client_queue_call();
        assert_eq!((cid1, cid2, cid3), (1, 2, 3));
        let _ = drain_all(&mut cli);

        // Server sends GOAWAY(last_sid = 1): cid2 (sid=3 > 1) -> unseen/not_seen_by_server,
        // cid3 (queued) -> unseen + not_sent_on_wire.
        let mut goaway_wire = Vec::new();
        crate::frame::encode_goaway(&mut goaway_wire, 1, ErrorCode::NoError as u32, b"");
        cli.on_bytes(&goaway_wire);
        let mut cid2_flags = None;
        let mut cid3_flags = None;
        while let Some(ev) = cli.poll_effect() {
            if let Effect::StreamClosed {
                id,
                unseen,
                not_sent_on_wire,
                ..
            } = ev
            {
                if id == cid2 {
                    cid2_flags = Some((unseen, not_sent_on_wire));
                } else if id == cid3 {
                    cid3_flags = Some((unseen, not_sent_on_wire));
                }
            }
        }
        assert_eq!(cid2_flags, Some((true, false)));
        assert_eq!(cid3_flags, Some((true, true)));
    }

    #[test]
    fn part10_high_pressure_overload_red_and_dynamic_mcs() {
        // 1. High memory pressure rejects new server streams with ENHANCE_YOUR_CALM.
        let mut srv_cfg = Http2Config::default_for(Role::Server);
        srv_cfg.max_concurrent_streams = 10;
        let mut srv = H2RustTransport::new(srv_cfg);
        srv.set_server_ready();
        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        pump_pair(&mut cli, &mut srv);
        while srv.poll_effect().is_some() {}
        while cli.poll_effect().is_some() {}

        srv.set_high_memory_pressure(true);
        let cid1 = cli.client_start_unary_fast(b"\x82", 0, b"a", true);
        assert_eq!(cid1, 1);
        pump_pair(&mut cli, &mut srv);
        assert_eq!(srv.take_high_pressure_rejects(), 1);
        let mut saw_eyc = false;
        while let Some(ev) = cli.poll_effect() {
            if let Effect::StreamClosed {
                id, error_code, ..
            } = ev
            {
                if id == cid1 && error_code == ErrorCode::EnhanceYourCalm as u32 {
                    saw_eyc = true;
                }
            }
        }
        assert!(saw_eyc, "high memory pressure must emit RST(ENHANCE_YOUR_CALM)");
        srv.set_high_memory_pressure(false);

        // 2. Dynamic local MCS update lowers local MCS, triggers overload protection (REFUSED_STREAM)
        //    before client ACKs the lowered SETTINGS, and advertises the new SETTINGS.
        let mut srv2_cfg = Http2Config::default_for(Role::Server);
        srv2_cfg.max_concurrent_streams = 20;
        srv2_cfg.max_concurrent_streams_overload_protection = true;
        srv2_cfg.max_deallocating_streams = 0;
        let mut srv2 = H2RustTransport::new(srv2_cfg);
        srv2.set_server_ready();
        let mut cli2 = H2RustTransport::new(Http2Config::default_for(Role::Client));
        pump_pair(&mut cli2, &mut srv2);
        while srv2.poll_effect().is_some() {}
        while cli2.poll_effect().is_some() {}

        // Lower server local MCS to 1 without letting client ACK it yet (acked stays 20).
        srv2.set_local_max_concurrent_streams(1);
        // Open 3 streams on client while client still thinks peer MCS == 20.
        let c1 = cli2.client_start_unary_fast(b"\x82", 0, b"1", false);
        let c2 = cli2.client_start_unary_fast(b"\x82", 0, b"2", false);
        let c3 = cli2.client_start_unary_fast(b"\x82", 0, b"3", false);
        assert_eq!((c1, c2, c3), (1, 2, 3));
        let wire_c = drain_all(&mut cli2);
        srv2.on_bytes(&wire_c);
        // c1 (cur=0 <= 1) accepted, c2 (cur=1 <= 1) accepted, c3 (cur=2 > 1+0) refused by overload!
        let wire_s = drain_all(&mut srv2);
        cli2.on_bytes(&wire_s);
        let mut refused_c3 = false;
        let mut saw_mcs_1 = false;
        while let Some(ev) = cli2.poll_effect() {
            match ev {
                Effect::StreamClosed {
                    id, error_code, ..
                } if id == c3 && error_code == ErrorCode::RefusedStream as u32 => {
                    refused_c3 = true;
                }
                Effect::PeerSettings {
                    max_concurrent_streams: 1,
                    ..
                } => {
                    saw_mcs_1 = true;
                }
                _ => {}
            }
        }
        assert!(refused_c3, "overload protection must refuse stream beyond local_mcs + headroom");
        assert!(saw_mcs_1, "set_local_max_concurrent_streams must emit updated SETTINGS");

        // 3. Random Early Detection (RED) rejects probabilistically when overload protection is off
        //    and local_mcs < cur_streams < acked_mcs.
        let mut srv3_cfg = Http2Config::default_for(Role::Server);
        srv3_cfg.max_concurrent_streams = 20;
        srv3_cfg.max_concurrent_streams_overload_protection = false;
        let mut srv3 = H2RustTransport::new(srv3_cfg);
        srv3.set_server_ready();
        let mut cli3 = H2RustTransport::new(Http2Config::default_for(Role::Client));
        pump_pair(&mut cli3, &mut srv3);
        while srv3.poll_effect().is_some() {}
        while cli3.poll_effect().is_some() {}

        srv3.set_local_max_concurrent_streams(1);
        for _ in 0..19 {
            cli3.client_start_unary_fast(b"\x82", 0, b"x", false);
        }
        let wire3_c = drain_all(&mut cli3);
        srv3.on_bytes(&wire3_c);
        let wire3_s = drain_all(&mut srv3);
        cli3.on_bytes(&wire3_s);
        let mut red_refused = 0usize;
        while let Some(ev) = cli3.poll_effect() {
            if let Effect::StreamClosed { error_code, .. } = ev {
                if error_code == ErrorCode::RefusedStream as u32 {
                    red_refused += 1;
                }
            }
        }
        assert!(
            red_refused > 0 && red_refused < 19,
            "RED must reject some but not all streams between local_mcs=1 and acked_mcs=20, got {}",
            red_refused
        );
    }

    #[test]
    fn part11_dynamic_flow_control_window_and_frame_targets() {
        let mut srv_cfg = Http2Config::default_for(Role::Server);
        srv_cfg.init_stream_window = 4 * 1024 * 1024;
        srv_cfg.max_frame_size = 4 * 1024 * 1024;
        srv_cfg.init_conn_window = 16 * 1024 * 1024;
        let mut srv = H2RustTransport::new(srv_cfg);
        srv.set_server_ready();
        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        pump_pair(&mut cli, &mut srv);
        while srv.poll_effect().is_some() {}
        while cli.poll_effect().is_some() {}

        // 1. Scale up BDP targets: 16 MiB stream window, max 16 MiB-1 frame size, 64 MiB conn win.
        srv.update_flow_control_targets(16 * 1024 * 1024, 16_777_215, 64 * 1024 * 1024);
        srv.flush();
        pump_pair(&mut srv, &mut cli);
        assert_eq!(srv.settings.acked.initial_window_size, 16 * 1024 * 1024);
        assert_eq!(srv.settings.acked.max_frame_size, 16_777_215);
        assert_eq!(cli.settings.peer.initial_window_size, 16 * 1024 * 1024);
        assert_eq!(cli.settings.peer.max_frame_size, 16_777_215);
        assert_eq!(srv.conn_fc.target_recv_win, 64 * 1024 * 1024);

        // 2. Scale down under 100% memory pressure to 0 stream window and 16 KiB frame size.
        srv.update_flow_control_targets(0, 16_384, 65_535);
        srv.flush();
        pump_pair(&mut srv, &mut cli);
        assert_eq!(srv.settings.acked.initial_window_size, 0);
        assert_eq!(srv.settings.acked.max_frame_size, 16_384);
        assert_eq!(cli.settings.peer.initial_window_size, 0);
        assert_eq!(cli.settings.peer.max_frame_size, 16_384);

        // 3. Verify batch.data_bytes counts DATA payload bytes and ignores control frames (PING).
        let mut ping_wire = Vec::new();
        crate::frame::encode_ping(&mut ping_wire, false, 42);
        let mut srv_h = Box::new(H2RustHandle {
            inner: srv,
            last_event_buf: Vec::new(),
        });
        extern "C" fn noop_ev(_ctx: *mut c_void, _ev: *const H2RustEvent) {}
        let mut batch = H2RustReadBatch {
            chunks: ptr::null_mut(),
            chunks_cap: 0,
            chunk_count: 0,
            min_read_size: 0,
            output_len: 0,
            data_bytes: 0,
            consumed_bytes: 0,
            read_flags: 0,
            event_cb: Some(noop_ev),
            flush_chunks_cb: None,
            ctx: ptr::null_mut(),
        };
        let raw_h = Box::into_raw(srv_h);
        unsafe {
            h2rust_feed_bytes_batched(raw_h, ping_wire.as_ptr(), ping_wire.len(), &mut batch, 1);
            srv_h = Box::from_raw(raw_h);
        }
        assert_eq!(batch.data_bytes, 0, "PING must not increment data_bytes");
        drop(srv_h);
    }

    #[test]
    fn part12_abuse_defenses_empty_data_ping_on_rst_yield_and_induced_pause() {
        // 1. Empty non-EOS DATA flood closes with ENHANCE_YOUR_CALM at 16,384.
        let mut srv = H2RustTransport::new(Http2Config::default_for(Role::Server));
        srv.set_server_ready();
        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        pump_pair(&mut cli, &mut srv);
        let cid = cli.client_queue_call();
        cli.client_provide_init_headers(cid, b"\x82");
        pump_pair(&mut cli, &mut srv);
        while srv.poll_effect().is_some() {}

        let mut empty_chunk = Vec::with_capacity(9 * 1024);
        for _ in 0..1024 {
            crate::frame::encode_data(&mut empty_chunk, 1, b"", false);
        }
        for _ in 0..15 {
            srv.on_bytes(&empty_chunk);
            assert!(!srv.is_closed(), "below 16384 empty DATA frames must remain open");
        }
        srv.on_bytes(&empty_chunk);
        assert!(srv.is_closed(), "16384 empty DATA frames must close with ENHANCE_YOUR_CALM");

        // 2. 100% ping-on-RST emits Effect::RequestPing on known server stream RST.
        let mut srv2_cfg = Http2Config::default_for(Role::Server);
        srv2_cfg.ping_on_rst_stream_percent = 100;
        let mut srv2 = H2RustTransport::new(srv2_cfg);
        srv2.set_server_ready();
        let mut cli2 = H2RustTransport::new(Http2Config::default_for(Role::Client));
        pump_pair(&mut cli2, &mut srv2);
        let c2 = cli2.client_queue_call();
        cli2.client_provide_init_headers(c2, b"\x82");
        pump_pair(&mut cli2, &mut srv2);
        while srv2.poll_effect().is_some() {}
        cli2.client_cancel(c2);
        let rst_wire = drain_all(&mut cli2);
        srv2.on_bytes(&rst_wire);
        let mut saw_req_ping = false;
        while let Some(ev) = srv2.poll_effect() {
            if matches!(ev, Effect::RequestPing) {
                saw_req_ping = true;
            }
        }
        assert!(saw_req_ping, "ping_on_rst_stream_percent=100 must emit Effect::RequestPing");

        // 3. max_requests_per_read = 2 yields mid-slice and leaves remaining bytes unconsumed.
        let mut srv3_cfg = Http2Config::default_for(Role::Server);
        srv3_cfg.max_requests_per_read = 2;
        srv3_cfg.max_concurrent_streams = 10;
        let mut srv3 = H2RustTransport::new(srv3_cfg);
        srv3.set_server_ready();
        let mut cli3 = H2RustTransport::new(Http2Config::default_for(Role::Client));
        pump_pair(&mut cli3, &mut srv3);
        let _ = cli3.client_start_unary_fast(b"\x82", 0, b"1", false);
        let _ = cli3.client_start_unary_fast(b"\x82", 0, b"2", false);
        let _ = cli3.client_start_unary_fast(b"\x82", 0, b"3", false);
        let burst = drain_all(&mut cli3);
        let consumed1 = srv3.feed_bytes_cb(&burst, &mut |_| {});
        assert!(
            consumed1 < burst.len(),
            "max_requests_per_read=2 must yield mid-slice ({} vs {})",
            consumed1,
            burst.len()
        );
        assert!(srv3.read_should_yield);
        let consumed2 = srv3.feed_bytes_cb(&burst[consumed1..], &mut |_| {});
        assert_eq!(consumed1 + consumed2, burst.len());

        // 4. Induced-frame backpressure pauses at 10,000 and closes at 20,000, and
        //    extra_streams accounts toward server MCS.
        let mut srv4_cfg = Http2Config::default_for(Role::Server);
        srv4_cfg.max_concurrent_streams = 1;
        let mut srv4 = H2RustTransport::new(srv4_cfg);
        srv4.set_server_ready();
        let mut cli4 = H2RustTransport::new(Http2Config::default_for(Role::Client));
        pump_pair(&mut cli4, &mut srv4);
        srv4.server_adjust_extra_streams(1);
        assert_eq!(srv4.fast_max_concurrent_streams, 0);
        srv4.server_adjust_extra_streams(-1);
        assert_eq!(srv4.fast_max_concurrent_streams, 1);

        srv4.pending_induced_frames = crate::transport::PAUSE_PENDING_INDUCED_FRAMES - 1;
        assert!(!srv4.should_pause_induced_reads());
        srv4.pending_induced_frames = crate::transport::PAUSE_PENDING_INDUCED_FRAMES;
        assert!(srv4.should_pause_induced_reads());
        let mut settings_wire = Vec::new();
        crate::frame::encode_settings(&mut settings_wire, &[]);
        srv4.pending_induced_frames = 19_999;
        srv4.on_bytes(&settings_wire);
        assert!(srv4.is_closed(), "20,000 pending induced frames must close transport");
    }

    #[test]
    fn part13_security_frames_preferred_crypto_size_and_control_priority() {
        // 1. Both peers negotiate 0xFE04 (preferred crypto size) and 0xFE05 (security frame).
        let mut srv_cfg = Http2Config::default_for(Role::Server);
        srv_cfg.allow_security_frame = true;
        srv_cfg.max_security_frame_size = 16_384;
        srv_cfg.preferred_receive_crypto_frame_size = 65_536;
        srv_cfg.init_stream_window = 256 * 1024;
        srv_cfg.init_conn_window = 256 * 1024;
        let mut srv = H2RustTransport::new(srv_cfg);
        srv.set_server_ready();

        let mut cli_cfg = Http2Config::default_for(Role::Client);
        cli_cfg.allow_security_frame = true;
        cli_cfg.max_security_frame_size = 16_384;
        cli_cfg.preferred_receive_crypto_frame_size = 32_768;
        let mut cli = H2RustTransport::new(cli_cfg);

        // Queue two security frames BEFORE peer SETTINGS arrives: only the latest must send!
        assert!(cli.send_security_frame(b"old-key"));
        assert!(cli.send_security_frame(b"latest-key"));
        assert!(!cli.send_security_frame(&vec![0u8; 20_000])); // exceeds max_security_frame_size

        pump_pair(&mut cli, &mut srv);

        assert_eq!(cli.settings.peer.preferred_receive_crypto_frame_size, 65_536);
        assert!(cli.settings.peer.allow_security_frame);
        assert_eq!(srv.settings.peer.preferred_receive_crypto_frame_size, 32_768);
        assert!(srv.settings.peer.allow_security_frame);

        let mut saw_sec = None;
        while let Some(ev) = srv.poll_effect() {
            if let Effect::SecurityFrame { payload } = ev {
                saw_sec = Some(payload);
            }
        }
        assert_eq!(saw_sec.as_deref(), Some(b"latest-key".as_slice()));

        // 2. PING ACK flushes ahead of queued bulk stream DATA (data_target = 0 on PING ACK),
        //    and deferred writes remain queued so subsequent flushes drain the full payload.
        let cid = cli.client_queue_call();
        cli.client_provide_init_headers(cid, b"\x82");
        cli.set_write_target_size(32 * 1024);
        cli.client_send_data(cid, &vec![b'x'; 200 * 1024]);
        // First pass writes 32 KiB and must keep stream deferred (has_deferred_writes == true).
        let first_chunk = drain_all(&mut cli);
        assert!(first_chunk.len() >= 32 * 1024);
        assert!(cli.has_deferred_writes(), "write_target_size cap must preserve deferred stream");
        // Send a server PING while client still has buffered DATA remaining.
        let mut ping_wire = Vec::new();
        crate::frame::encode_ping(&mut ping_wire, false, 777);
        cli.on_bytes(&ping_wire);
        let out_after_ping = drain_all(&mut cli);
        // Must contain only the 17-byte PING ACK (9B hdr + 8B payload) without bulk DATA!
        assert_eq!(out_after_ping.len(), 17);
        assert_eq!(out_after_ping[3], crate::types::FRAME_PING);
        assert_eq!(out_after_ping[4], crate::types::FLAG_ACK);
        assert!(cli.has_deferred_writes(), "PING ACK deferral must preserve deferred stream");
        // Now drain remaining deferred chunks across flush cycles (simulating write completions),
        // delivering to server so flow control windows stay open.
        cli.client_finish_sends(cid);
        srv.on_bytes(&first_chunk);
        srv.on_bytes(&out_after_ping);
        for _ in 0..16 {
            let sw = drain_all(&mut srv);
            if !sw.is_empty() {
                cli.on_bytes(&sw);
            }
            if cli.has_deferred_writes() {
                cli.flush();
            }
            let cw = drain_all(&mut cli);
            if !cw.is_empty() {
                srv.on_bytes(&cw);
            }
            if cli.client_send_buffered(cid) == 0 && !cli.has_deferred_writes() {
                break;
            }
        }
        assert_eq!(cli.client_send_buffered(cid), 0, "all deferred DATA must drain completely");
        assert!(!cli.has_deferred_writes());
    }

    #[test]
    fn part15_initial_sequence_number() {
        let mut srv = H2RustTransport::new(Http2Config::default_for(Role::Server));
        srv.set_server_ready();
        let mut cli_cfg = Http2Config::default_for(Role::Client);
        cli_cfg.initial_sequence_number = 101;
        let mut cli = H2RustTransport::new(cli_cfg);
        pump_pair(&mut cli, &mut srv);

        let c1 = cli.client_queue_call();
        cli.client_provide_init_headers(c1, b"\x82");
        let c2 = cli.client_queue_call();
        cli.client_provide_init_headers(c2, b"\x82");
        assert_eq!(cli.next_stream_id, 105);

        // Wrong parity (even on client) must fall back to default 1.
        let mut bad_cfg = Http2Config::default_for(Role::Client);
        bad_cfg.initial_sequence_number = 100;
        let bad_cli = H2RustTransport::new(bad_cfg);
        assert_eq!(bad_cli.next_stream_id, 1);
    }

    #[test]
    fn batch_a_empty_data_flood_not_bypassed_by_fast_path() {
        let mut srv_h = Box::new(H2RustHandle {
            inner: H2RustTransport::new(Http2Config::default_for(Role::Server)),
            last_event_buf: Vec::new(),
        });
        srv_h.inner.set_server_ready();
        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        pump_pair(&mut cli, &mut srv_h.inner);

        let mut open_wire = Vec::new();
        crate::frame::encode_headers(&mut open_wire, 1, b"\x82", false, 16_384);
        srv_h.inner.on_bytes(&open_wire);

        let mut empty_chunk = Vec::new();
        for _ in 0..64 {
            crate::frame::encode_data(&mut empty_chunk, 1, b"", false);
        }
        unsafe extern "C" fn noop_cb(_ctx: *mut c_void, _ev: *const H2RustEvent) {}
        let mut chunks = [H2RustDataChunk {
            ptr: ptr::null(),
            id: 0,
            len: 0,
        }; 32];
        for _ in 0..300 {
            let mut batch = H2RustReadBatch {
                chunks: chunks.as_mut_ptr(),
                chunks_cap: chunks.len(),
                chunk_count: 0,
                min_read_size: 1,
                output_len: 0,
                data_bytes: 0,
                consumed_bytes: 0,
                read_flags: 0,
                event_cb: Some(noop_cb),
                flush_chunks_cb: None,
                ctx: ptr::null_mut(),
            };
            unsafe {
                h2rust_feed_bytes_batched(
                    &mut *srv_h,
                    empty_chunk.as_ptr(),
                    empty_chunk.len(),
                    &mut batch,
                    1,
                );
            }
            if srv_h.inner.is_closed() {
                break;
            }
        }
        assert!(
            srv_h.inner.is_closed(),
            "empty DATA flood via h2rust_feed_bytes_batched must close transport"
        );
    }

    #[test]
    fn batch_a_fused_unary_respects_max_requests_per_read() {
        let mut srv_cfg = Http2Config::default_for(Role::Server);
        srv_cfg.max_requests_per_read = 2;
        let mut srv_h = Box::new(H2RustHandle {
            inner: H2RustTransport::new(srv_cfg),
            last_event_buf: Vec::new(),
        });
        srv_h.inner.set_server_ready();
        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        pump_pair(&mut cli, &mut srv_h.inner);

        // Build 4 fused unary requests (HEADERS(END_HEADERS) + DATA(END_STREAM)).
        let mut wire = Vec::new();
        for i in 0..4u32 {
            let sid = 1 + i * 2;
            crate::frame::encode_headers(&mut wire, sid, b"\x82", false, 16_384);
            crate::frame::encode_data(&mut wire, sid, b"\x00\x00\x00\x00\x01a", true);
        }
        let mut unary_count = 0usize;
        unsafe extern "C" fn count_unary_cb(ctx: *mut c_void, ev: *const H2RustEvent) {
            let cnt = unsafe { &mut *(ctx as *mut usize) };
            if unsafe { (*ev).kind } == H2RustEventKind::UnaryRequest as u32 {
                *cnt += 1;
            }
        }
        let mut chunks = [H2RustDataChunk {
            ptr: ptr::null(),
            id: 0,
            len: 0,
        }; 8];
        let mut batch = H2RustReadBatch {
            chunks: chunks.as_mut_ptr(),
            chunks_cap: chunks.len(),
            chunk_count: 0,
            min_read_size: 1,
            output_len: 0,
            data_bytes: 0,
            consumed_bytes: 0,
            read_flags: 0,
            event_cb: Some(count_unary_cb),
            flush_chunks_cb: None,
            ctx: &mut unary_count as *mut usize as *mut c_void,
        };
        unsafe {
            h2rust_feed_bytes_batched(&mut *srv_h, wire.as_ptr(), wire.len(), &mut batch, 1);
        }
        assert_eq!(unary_count, 2, "must stop at max_requests_per_read=2");
        assert!(
            batch.consumed_bytes < wire.len(),
            "must leave tail bytes unconsumed ({} vs {})",
            batch.consumed_bytes,
            wire.len()
        );
        assert_ne!(batch.read_flags & H2RUST_READ_FLAG_YIELD, 0);
        assert_ne!(batch.read_flags & H2RUST_READ_FLAG_SAW_DATA_OR_HEADERS, 0);
    }

    #[test]
    fn batch_a_unary_does_not_corrupt_conn_buffered_recv_bytes() {
        let mut srv = H2RustTransport::new(Http2Config::default_for(Role::Server));
        srv.set_server_ready();
        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        pump_pair(&mut cli, &mut srv);

        // Open streaming sid=1 with 1000 buffered bytes (non-EOS).
        let mut stream_wire = Vec::new();
        crate::frame::encode_headers(&mut stream_wire, 1, b"\x82", false, 16_384);
        let payload = vec![0x42u8; 1000];
        crate::frame::encode_data(&mut stream_wire, 1, &payload, false);
        srv.feed_bytes_cb(&stream_wire, &mut |_| {});
        assert_eq!(srv.conn_buffered_recv_bytes, 1000);

        // Process a fused unary request on sid=3 with 500-byte payload and respond.
        let mut unary_wire = Vec::new();
        crate::frame::encode_headers(&mut unary_wire, 3, b"\x82", false, 16_384);
        let u_payload = vec![0x11u8; 500];
        crate::frame::encode_data(&mut unary_wire, 3, &u_payload, true);
        srv.feed_bytes_cb(&unary_wire, &mut |_| {});
        assert_eq!(srv.conn_buffered_recv_bytes, 1000);

        let sent = srv.server_send_unary_fast(3, b"\x88", 0, b"ok", b"\x88", true);
        assert!(sent);
        assert_eq!(
            srv.conn_buffered_recv_bytes, 1000,
            "completing unary RPC must not subtract from streaming conn_buffered_recv_bytes"
        );
    }

    #[test]
    fn batch_a_min_progress_and_window_update_clamp() {
        let mut sfc = crate::flow_control::StreamFlowControl::default();
        // Under memory pressure (acked_init_win == 0), open window for full min_progress_size.
        let wu = sfc.maybe_send_update(0, 0, 65_536, false);
        assert_eq!(wu, 65_536);

        // Guard against 0x8000_0000 wrapping to wire WINDOW_UPDATE(0).
        let mut sfc2 = crate::flow_control::StreamFlowControl::default();
        sfc2.recv_win_delta = -(crate::types::MAX_WINDOW_SIZE as i32);
        let wu2 = sfc2.maybe_send_update(0, 0, 1, false);
        assert!(wu2 > 0 && (wu2 as i64) <= crate::types::MAX_WINDOW_SIZE);
    }

    #[test]
    fn batch_a_stream_ids_exhausted_emits_effect() {
        let mut srv = H2RustTransport::new(Http2Config::default_for(Role::Server));
        srv.set_server_ready();
        let mut cli_cfg = Http2Config::default_for(Role::Client);
        cli_cfg.initial_sequence_number = MAX_STREAM_ID;
        let mut cli = H2RustTransport::new(cli_cfg);
        pump_pair(&mut cli, &mut srv);

        let cid = cli.client_start_unary_fast(b"\x82", 0, b"hi", true);
        assert_ne!(cid, 0);
        let mut saw_exhausted = false;
        while let Some(eff) = cli.poll_effect() {
            if matches!(eff, Effect::StreamIdsExhausted) {
                saw_exhausted = true;
            }
        }
        assert!(
            saw_exhausted,
            "allocating MAX_STREAM_ID must emit Effect::StreamIdsExhausted"
        );
    }

    #[test]
    fn batch_a_acked_header_table_size_sync_and_ping_ack_flag() {
        let mut srv = H2RustTransport::new(Http2Config::default_for(Role::Server));
        srv.set_server_ready();
        let mut cli_cfg = Http2Config::default_for(Role::Client);
        cli_cfg.header_table_size = 2048;
        let mut cli_h = Box::new(H2RustHandle {
            inner: H2RustTransport::new(cli_cfg),
            last_event_buf: Vec::new(),
        });
        // Complete initial preface/settings exchange up to before client receives SETTINGS ACK.
        let cw = drain_all(&mut cli_h.inner);
        srv.on_bytes(&cw);
        let sw = drain_all(&mut srv);
        // sw contains server SETTINGS + SETTINGS ACK for client's SETTINGS(header_table_size=2048).
        let mut events = Vec::<(u32, u32)>::new();
        unsafe extern "C" fn rec_cb(ctx: *mut c_void, ev: *const H2RustEvent) {
            let log = unsafe { &mut *(ctx as *mut Vec<(u32, u32)>) };
            let e = unsafe { &*ev };
            log.push((e.kind, e.u32_a));
        }
        let mut batch = H2RustReadBatch {
            chunks: ptr::null_mut(),
            chunks_cap: 0,
            chunk_count: 0,
            min_read_size: 1,
            output_len: 0,
            data_bytes: 0,
            consumed_bytes: 0,
            read_flags: 0,
            event_cb: Some(rec_cb),
            flush_chunks_cb: None,
            ctx: &mut events as *mut Vec<(u32, u32)> as *mut c_void,
        };
        unsafe {
            h2rust_feed_bytes_batched(&mut *cli_h, sw.as_ptr(), sw.len(), &mut batch, 1);
        }
        assert!(
            events
                .iter()
                .any(|&(k, v)| k == H2RustEventKind::AckedHeaderTableSize as u32 && v == 2048),
            "SETTINGS ACK must deliver AckedHeaderTableSize synchronously via BorrowedEvent"
        );
        assert_eq!(
            batch.read_flags & H2RUST_READ_FLAG_SAW_DATA_OR_HEADERS,
            0,
            "SETTINGS/SETTINGS ACK read must not set SAW_DATA_OR_HEADERS"
        );

        // PING ACK must not set H2RUST_READ_FLAG_SAW_DATA_OR_HEADERS either.
        let pid = cli_h.inner.send_ping();
        let mut ping_ack_wire = Vec::new();
        crate::frame::encode_ping(&mut ping_ack_wire, true, pid);
        let mut batch2 = H2RustReadBatch {
            chunks: ptr::null_mut(),
            chunks_cap: 0,
            chunk_count: 0,
            min_read_size: 1,
            output_len: 0,
            data_bytes: 0,
            consumed_bytes: 0,
            read_flags: 0,
            event_cb: Some(rec_cb),
            flush_chunks_cb: None,
            ctx: &mut events as *mut Vec<(u32, u32)> as *mut c_void,
        };
        unsafe {
            h2rust_feed_bytes_batched(
                &mut *cli_h,
                ping_ack_wire.as_ptr(),
                ping_ack_wire.len(),
                &mut batch2,
                1,
            );
        }
        assert_eq!(
            batch2.read_flags & H2RUST_READ_FLAG_SAW_DATA_OR_HEADERS,
            0,
            "PING ACK read must not set SAW_DATA_OR_HEADERS"
        );
    }

    #[test]
    fn batch_b_stream_table_inline_fast_path_with_overflow_and_zc_prechecks() {
        let mut srv = H2RustTransport::new(Http2Config::default_for(Role::Server));
        srv.set_server_ready();
        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        pump_pair(&mut cli, &mut srv);

        // Create slot-0 collision (sid=1 and sid=513) so `streams.overflow` is allocated,
        // then verify empty inline slot (sid=3) still emplaces directly into inline[1].
        cli.streams.emplace_in_place_raw(1, 1, 0, 0, 0, 0);
        cli.streams.emplace_in_place_raw(513, 2, 0, 0, 0, 0);
        assert!(cli.streams.get(&513).is_some());
        cli.streams.emplace_in_place_raw(3, 3, 0, 0, 0, 0);
        let inline1_sid =
            unsafe { (*(cli.streams.inline_ptr() as *const crate::stream::Stream).add(1)).sid };
        assert_eq!(inline1_sid, 3);
        assert_eq!(cli.streams.len(), 3);
        cli.streams.remove(&1);
        cli.streams.remove(&513);
        cli.streams.remove(&3);

        // Verify client/server ZC prechecks agree with peer max frame size and windows.
        let cli_max_f = cli.client_can_send_unary_zc(32 * 1024);
        assert!(cli_max_f >= 16_384);
        assert_eq!(cli.client_can_send_unary_zc(16 * 1024 * 1024), 0);

        let mut req_wire = Vec::new();
        crate::frame::encode_headers(&mut req_wire, 1, b"\x82", false, 16_384);
        crate::frame::encode_data(&mut req_wire, 1, b"\x00\x00\x00\x00\x01a", true);
        srv.feed_bytes_cb(&req_wire, &mut |_| {});
        let srv_max_f = srv.server_can_send_unary_zc(1, 32 * 1024);
        assert!(srv_max_f >= 16_384);
        assert_eq!(srv.server_can_send_unary_zc(999, 32 * 1024), 0);

        // Verify client & server ZC unary support HEADERS + CONTINUATION (> max_frame).
        let big_init = vec![0x82u8; (cli_max_f as usize) + 128];
        let big_trail = vec![0x88u8; (srv_max_f as usize) + 128];
        let payload = vec![0x55u8; 4096];
        let mut cli_wire = Vec::new();
        let zc_cid = cli.client_start_unary_zc(&big_init, 0, payload.len(), true, |hdr, off, len| {
            if let Some(h) = hdr {
                match h {
                    crate::transport::ZcEmitHeader::Owned(base, hlen) => {
                        let bytes = unsafe {
                            std::slice::from_raw_parts(
                                base.add(crate::transport::OUTBUF_PREFIX_LEN),
                                hlen,
                            )
                        };
                        cli_wire.extend_from_slice(bytes);
                        unsafe { H2RustTransport::free_output_raw(base) };
                    }
                    crate::transport::ZcEmitHeader::Inline(s) => cli_wire.extend_from_slice(s),
                }
            }
            cli_wire.extend_from_slice(&payload[off..off + len]);
        });
        assert_ne!(zc_cid, 0, "client ZC must support init > max_frame via CONTINUATION");

        let mut srv_wire = Vec::new();
        let zc_ok = srv.server_send_unary_zc(
            1,
            &big_init,
            0,
            payload.len(),
            &big_trail,
            true,
            |hdr, off, len| {
                if let Some(h) = hdr {
                    match h {
                        crate::transport::ZcEmitHeader::Owned(base, hlen) => {
                            let bytes = unsafe {
                                std::slice::from_raw_parts(
                                    base.add(crate::transport::OUTBUF_PREFIX_LEN),
                                    hlen,
                                )
                            };
                            srv_wire.extend_from_slice(bytes);
                            unsafe { H2RustTransport::free_output_raw(base) };
                        }
                        crate::transport::ZcEmitHeader::Inline(s) => srv_wire.extend_from_slice(s),
                    }
                }
                srv_wire.extend_from_slice(&payload[off..off + len]);
            },
        );
        assert!(zc_ok, "server ZC must support init/trail > max_frame via CONTINUATION");
    }

    #[test]
    fn batch_c_settings_security_fast_data_and_handshake_timer() {
        // 1. SETTINGS 0xFE03 / 0xFE05 must reject values > 1 with PROTOCOL_ERROR.
        let mut sv = crate::settings::SettingsValues::default();
        assert_eq!(
            sv.apply(crate::types::SETTING_GRPC_ALLOW_TRUE_BINARY, 2),
            Err(ErrorCode::ProtocolError)
        );
        assert_eq!(
            sv.apply(crate::types::SETTING_GRPC_ALLOW_SECURITY_FRAME, 2),
            Err(ErrorCode::ProtocolError)
        );
        assert!(sv.apply(crate::types::SETTING_GRPC_ALLOW_TRUE_BINARY, 1).is_ok());
        assert!(sv.apply(crate::types::SETTING_GRPC_ALLOW_SECURITY_FRAME, 1).is_ok());

        // 2. max_security_frame_size clamps to [0, 16384] and rejects oversized frames.
        let mut cfg = Http2Config::default_for(Role::Server);
        cfg.allow_security_frame = true;
        cfg.max_security_frame_size = 32 * 1024;
        let clamped = cfg.clamp();
        assert_eq!(clamped.max_security_frame_size, 16_384);

        let mut cfg_small = Http2Config::default_for(Role::Server);
        cfg_small.allow_security_frame = true;
        cfg_small.max_security_frame_size = 64;
        let mut srv = H2RustTransport::new(cfg_small.clamp());
        srv.set_server_ready();
        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        pump_pair(&mut cli, &mut srv);
        let mut sec_wire = Vec::new();
        crate::frame::encode_security_frame(&mut sec_wire, &[0xABu8; 100]);
        srv.feed_bytes_cb(&sec_wire, &mut |_| {});
        assert!(
            srv.is_closed(),
            "SECURITY frame exceeding max_security_frame_size must close transport"
        );

        // 3. Handshake constructor arms TIMER_SETTINGS_ACK when settings_timeout_ms > 0.
        let mut hs_cfg = Http2Config::default_for(Role::Client);
        hs_cfg.settings_timeout_ms = 5_000;
        hs_cfg.handshake = Some(crate::config::HandshakeSettings {
            sent_init_win: 65_535,
            sent_max_conc: 100,
            sent_max_frame: 16_384,
            peer_init_win: 65_535,
            peer_max_conc: 100,
            peer_max_frame: 16_384,
            peer_header_table_size: 4096,
            peer_allow_true_binary: true,
            peer_preferred_crypto_frame_size: 0,
            peer_allow_security_frame: false,
        });
        let mut hs_cli = H2RustTransport::new(hs_cfg.clamp());
        let mut saw_settings_timer = false;
        while let Some(eff) = hs_cli.poll_effect() {
            if let Effect::SetTimer {
                timer_id: crate::types::TIMER_SETTINGS_ACK,
                duration_ms: 5_000,
            } = eff
            {
                saw_settings_timer = true;
            }
        }
        assert!(saw_settings_timer, "handshake path must arm TIMER_SETTINGS_ACK");

        // 4. Fast DATA paths must reject frames on streams with !init_md_recvd().
        let mut srv2 = H2RustTransport::new(Http2Config::default_for(Role::Server));
        srv2.set_server_ready();
        let mut cli2 = H2RustTransport::new(Http2Config::default_for(Role::Client));
        pump_pair(&mut cli2, &mut srv2);
        // Client opens stream 1 (no server response HEADERS received yet -> !init_md_recvd()).
        let cid = cli2.client_start_call_with_headers_slices(&[b"\x82"], 1, true);
        assert_ne!(cid, 0);
        let _ = cli2.take_output_raw();
        let mut bad_data = Vec::new();
        crate::frame::encode_data(&mut bad_data, 1, b"\x00\x00\x00\x00\x01x", false);
        let mut fast_cnt = 0usize;
        let (pos, cnt) = cli2.feed_small_data_fast(&bad_data, 8, |_, _, _, _| {
            fast_cnt += 1;
        });
        assert_eq!((pos, cnt, fast_cnt), (0, 0, 0));
        let packed = cli2.feed_small_stream_fast(&bad_data, 8, |_, _, _, _, _, _| {});
        assert_eq!(packed, 0);

        // 5. client_at_max_concurrent_streams strictly checks peer MCS and never
        // conflates GOAWAY with MCS exhaustion.
        let mut srv_mcs_cfg = Http2Config::default_for(Role::Server);
        srv_mcs_cfg.max_concurrent_streams = 1;
        let mut srv3 = H2RustTransport::new(srv_mcs_cfg.clamp());
        srv3.set_server_ready();
        let mut cli3 = H2RustTransport::new(Http2Config::default_for(Role::Client));
        pump_pair(&mut cli3, &mut srv3);
        assert!(!cli3.client_at_max_concurrent_streams());
        let cid3 = cli3.client_start_call_with_headers_slices(&[b"\x82"], 1, true);
        assert_ne!(cid3, 0);
        assert!(cli3.client_at_max_concurrent_streams());
        let mut goaway_wire = Vec::new();
        crate::frame::encode_goaway(&mut goaway_wire, 1, ErrorCode::NoError as u32, b"");
        cli3.feed_bytes_cb(&goaway_wire, &mut |_| {});
        assert!(
            !cli3.client_at_max_concurrent_streams(),
            "GOAWAY must not be classified as MCS exhaustion"
        );
    }

    #[test]
    fn batch_d_empty_continuation_cap_call_id_wrap_and_abi() {
        // 1. Stream size invariant (32 bytes across all pointer widths).
        assert_eq!(std::mem::size_of::<crate::stream::Stream>(), 32);

        // 2. Empty CONTINUATION flood caps at 128 frames with ENHANCE_YOUR_CALM.
        let mut dec = FrameDecoder::new(false, 16_384);
        let mut wire = Vec::new();
        // HEADERS without END_HEADERS on stream 1.
        wire.extend_from_slice(&[0, 0, 1, crate::types::FRAME_HEADERS, 0, 0, 0, 0, 1, 0x82]);
        for _ in 0..129 {
            wire.extend_from_slice(&[0, 0, 0, crate::types::FRAME_CONTINUATION, 0, 0, 0, 0, 1]);
        }
        let err = dec.feed(&wire).unwrap_err();
        assert_eq!(err, ErrorCode::EnhanceYourCalm);

        // 3. next_call_id wraps safely past 0.
        let mut srv = H2RustTransport::new(Http2Config::default_for(Role::Server));
        srv.set_server_ready();
        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        pump_pair(&mut cli, &mut srv);
        cli.next_call_id = u32::MAX;
        let c_max = cli.client_start_call_with_headers_slices(&[b"\x82"], 1, true);
        let c_next = cli.client_start_call_with_headers_slices(&[b"\x82"], 1, true);
        assert_eq!(c_max, u32::MAX);
        assert_eq!(c_next, 1);
    }

    #[test]
    fn batch_e_rapid_reset_strict_strikes_skip_batch_and_recovery() {
        // 1. Stream-ID skipping (1, 5, 9, ...) must NOT forgive Rapid Reset strikes.
        let mut srv = H2RustTransport::new(Http2Config::default_for(Role::Server));
        srv.set_server_ready();
        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        pump_pair(&mut cli, &mut srv);
        for i in 0..1001u32 {
            let sid = 1 + i * 4; // Legal RFC 9113 stream-ID skipping (+4 each).
            let mut wire = Vec::new();
            crate::frame::encode_headers(&mut wire, sid, b"\x82", false, 16_384);
            crate::frame::encode_rst_stream(&mut wire, sid, ErrorCode::Cancel as u32);
            srv.feed_bytes_cb(&wire, &mut |_| {});
            if srv.is_closed() {
                break;
            }
        }
        assert!(
            srv.is_closed(),
            "stream-ID skipping Rapid Reset must close server with ENHANCE_YOUR_CALM"
        );
        let mut saw_eyc = false;
        while let Some(eff) = srv.poll_effect() {
            if let Effect::TransportClosed { error_code, .. } = eff {
                if error_code == ErrorCode::EnhanceYourCalm as u32 {
                    saw_eyc = true;
                }
            }
        }
        assert!(saw_eyc, "expected TransportClosed(ENHANCE_YOUR_CALM)");

        // 2. Batched reset waves accumulate +N strikes (not +1), and completed
        // server responses recover strikes 1-for-1.
        let mut srv2 = H2RustTransport::new(Http2Config::default_for(Role::Server));
        srv2.set_server_ready();
        let mut cli2 = H2RustTransport::new(Http2Config::default_for(Role::Client));
        pump_pair(&mut cli2, &mut srv2);
        let mut wave = Vec::new();
        for i in 0..10u32 {
            let sid = 1 + i * 2;
            crate::frame::encode_headers(&mut wave, sid, b"\x82", false, 16_384);
        }
        for i in 0..10u32 {
            let sid = 1 + i * 2;
            crate::frame::encode_rst_stream(&mut wave, sid, ErrorCode::Cancel as u32);
        }
        let mut pos = 0usize;
        while pos < wave.len() && !srv2.is_closed() {
            let n = srv2.feed_bytes_cb(&wave[pos..], &mut |_| {});
            assert!(n > 0);
            pos += n;
        }
        assert_eq!(srv2.core.rapid_reset_strikes, 10);

        // Completing 3 unary responses recovers 3 strikes (10 -> 7).
        for i in 0..3u32 {
            let sid = 21 + i * 2;
            let mut req = Vec::new();
            crate::frame::encode_headers(&mut req, sid, b"\x82", false, 16_384);
            crate::frame::encode_data(&mut req, sid, b"\x00\x00\x00\x00\x00", true);
            srv2.feed_bytes_cb(&req, &mut |_| {});
            assert!(srv2.server_send_unary_fast(sid, b"\x88", 0, b"", b"\x88", true));
        }
        assert_eq!(srv2.core.rapid_reset_strikes, 7);
    }

    #[test]
    fn batch_e_acked_init_win_zero_unary_and_shrink_flush() {
        // 1. client_start_unary_call_slices with acked_init_win == 0 must emit
        // an initial stream WINDOW_UPDATE so the server is never deadlocked.
        let mut cli_cfg = Http2Config::default_for(Role::Client);
        cli_cfg.init_stream_window = 0;
        let mut cli = H2RustTransport::new(cli_cfg.clamp());
        let mut srv = H2RustTransport::new(Http2Config::default_for(Role::Server));
        srv.set_server_ready();
        pump_pair(&mut cli, &mut srv);
        assert_eq!(cli.core.fast_acked_init_win, 0);

        let cid = cli.client_start_unary_call_slices(&[b"\x82"], 1, &[b"hello"], 5, true);
        assert_ne!(cid, 0);
        let mut out = vec![0u8; 4096];
        let n = cli.drain_output(&mut out);
        let mut dec = FrameDecoder::new(false, 16_384);
        let frames = dec.feed(&out[..n]).unwrap();
        let has_stream_wu = frames.iter().any(|f| {
            matches!(
                f,
                crate::types::Frame::WindowUpdate { sid: 1, delta } if *delta > 0
            )
        });
        assert!(
            has_stream_wu,
            "client_start_unary_call_slices must emit initial stream WINDOW_UPDATE when acked_init_win == 0"
        );

        // 2. Shrinking local init_stream_window to 0 reports acked_init_win == 0
        // via AckedHeaderTableSize and restores positive recv_window once consumed.
        let mut cli2 = H2RustTransport::new(Http2Config::default_for(Role::Client));
        let mut srv2 = H2RustTransport::new(Http2Config::default_for(Role::Server));
        srv2.set_server_ready();
        pump_pair(&mut cli2, &mut srv2);
        let cid2 = cli2.client_start_call_with_headers_slices(&[b"\x82"], 1, false);
        assert_ne!(cid2, 0);
        pump_pair(&mut cli2, &mut srv2);
        srv2.server_send_init_headers(1, b"\x88");
        srv2.server_send_data(1, &[0u8; 1000]);
        pump_pair(&mut cli2, &mut srv2);

        // Shrink client init_stream_window to 0 and have server ACK it.
        cli2.update_flow_control_targets(0, 16_384, 65_535);
        cli2.flush();
        let mut c2s = vec![0u8; 4096];
        let cn = cli2.drain_output(&mut c2s);
        srv2.feed_bytes_cb(&c2s[..cn], &mut |_| {});
        srv2.flush();
        let mut s2c = vec![0u8; 4096];
        let sn = srv2.drain_output(&mut s2c);
        let mut saw_zero_acked_win = false;
        cli2.feed_bytes_cb(&s2c[..sn], &mut |ev| {
            if let crate::transport::BorrowedEvent::AckedHeaderTableSize {
                acked_init_win: 0,
                ..
            } = ev
            {
                saw_zero_acked_win = true;
            }
        });
        assert!(saw_zero_acked_win, "SETTINGS ACK must report acked_init_win == 0");

        // Flush uncredited bytes + set min_progress -> emits WINDOW_UPDATE > 1000.
        cli2.client_consumed(cid2, 1000);
        cli2.set_stream_min_progress(cid2, 5);
        let mut wu_out = vec![0u8; 4096];
        let wn = cli2.drain_output(&mut wu_out);
        let mut dec2 = FrameDecoder::new(false, 16_384);
        let wu_frames = dec2.feed(&wu_out[..wn]).unwrap();
        let wu_sum: u32 = wu_frames
            .iter()
            .filter_map(|f| match f {
                crate::types::Frame::WindowUpdate { sid: 1, delta } => Some(*delta),
                _ => None,
            })
            .sum();
        assert!(
            wu_sum >= 1005,
            "expected stream WINDOW_UPDATE >= 1005 after flushing uncredited bytes on zero window, got {}",
            wu_sum
        );
    }

    #[test]
    fn batch_e_unary_response_fusion_client_only_and_yield_bit() {
        // Build HEADERS(EH) + DATA(0) + HEADERS(EH|ES) for sid=1 followed by
        // another HEADERS(EH) for sid=3.
        let mut wire = Vec::new();
        crate::frame::encode_headers(&mut wire, 1, b"\x88", false, 16_384);
        crate::frame::encode_data(&mut wire, 1, b"abc", false);
        crate::frame::encode_headers(&mut wire, 1, b"\x88", true, 16_384);
        let first_three_len = wire.len();
        crate::frame::encode_headers(&mut wire, 3, b"\x88", true, 16_384);

        // 1. Server (is_client=false) must NEVER fuse UnaryResponse.
        let mut srv_dec = FrameDecoder::new(false, 16_384);
        let mut srv_saw_unary_resp = false;
        let mut srv_frames = 0usize;
        let consumed_srv = srv_dec
            .feed_cb_fused(&wire, false, |bf| {
                srv_frames += 1;
                if matches!(bf, crate::frame::BorrowedFrame::UnaryResponse { .. }) {
                    srv_saw_unary_resp = true;
                }
                0
            })
            .unwrap();
        assert_eq!(consumed_srv, wire.len());
        assert!(!srv_saw_unary_resp, "Server must never fuse UnaryResponse");
        assert_eq!(srv_frames, 4);

        // 2. Client (is_client=true) fuses UnaryResponse AND honors FRAME_CB_YIELD_BIT.
        let mut cli_dec = FrameDecoder::new(false, 16_384);
        let mut cli_saw_unary_resp = false;
        let mut cli_frames = 0usize;
        let consumed_cli = cli_dec
            .feed_cb_fused(&wire, true, |bf| {
                cli_frames += 1;
                if matches!(bf, crate::frame::BorrowedFrame::UnaryResponse { .. }) {
                    cli_saw_unary_resp = true;
                }
                crate::frame::FRAME_CB_YIELD_BIT
            })
            .unwrap();
        assert!(cli_saw_unary_resp, "Client must fuse UnaryResponse");
        assert_eq!(cli_frames, 1);
        assert_eq!(
            consumed_cli, first_three_len,
            "FRAME_CB_YIELD_BIT on UnaryResponse must stop before next frame"
        );

        // 3. Contiguous DATA frames also honor FRAME_CB_YIELD_BIT.
        let mut data_wire = Vec::new();
        crate::frame::encode_data(&mut data_wire, 1, b"one", false);
        let first_data_len = data_wire.len();
        crate::frame::encode_data(&mut data_wire, 1, b"two", false);
        let mut data_dec = FrameDecoder::new(false, 16_384);
        let mut data_calls = 0usize;
        let data_consumed = data_dec
            .feed_cb_fused(&data_wire, true, |_| {
                data_calls += 1;
                crate::frame::FRAME_CB_YIELD_BIT
            })
            .unwrap();
        assert_eq!(data_calls, 1);
        assert_eq!(data_consumed, first_data_len);
    }

    #[test]
    fn batch_e_client_data_protocol_errors_eos_and_before_headers() {
        // 1. Client DATA before initial HEADERS (both non-EOS and EOS) must fail
        // immediately with PROTOCOL_ERROR and never deliver RecvData.
        for eos in [false, true] {
            let mut srv = H2RustTransport::new(Http2Config::default_for(Role::Server));
            srv.set_server_ready();
            let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
            pump_pair(&mut cli, &mut srv);
            let cid = cli.client_start_call_with_headers_slices(&[b"\x82"], 1, false);
            assert_ne!(cid, 0);
            let mut bad = Vec::new();
            crate::frame::encode_data(&mut bad, 1, b"\x00\x00\x00\x00\x01x", eos);
            let mut delivered_data = false;
            cli.feed_bytes_cb(&bad, &mut |ev| {
                if matches!(ev, crate::transport::BorrowedEvent::RecvData { .. }) {
                    delivered_data = true;
                }
            });
            assert!(
                !delivered_data,
                "client must not deliver DATA before initial HEADERS (eos={})",
                eos
            );
            let mut saw_proto_err = false;
            while let Some(eff) = cli.poll_effect() {
                if let Effect::StreamClosed {
                    id,
                    error_code,
                    is_error: true,
                    ..
                } = eff
                {
                    if id == cid && error_code == ErrorCode::ProtocolError as u32 {
                        saw_proto_err = true;
                    }
                }
            }
            assert!(
                saw_proto_err,
                "expected StreamClosed(ProtocolError) for DATA before HEADERS (eos={})",
                eos
            );
        }

        // 2. Client DATA(END_STREAM) without trailers (even BEFORE client half-close)
        // must fail immediately with PROTOCOL_ERROR.
        let mut srv = H2RustTransport::new(Http2Config::default_for(Role::Server));
        srv.set_server_ready();
        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        pump_pair(&mut cli, &mut srv);
        let cid = cli.client_start_call_with_headers_slices(&[b"\x82"], 1, false);
        assert_ne!(cid, 0);
        let mut resp = Vec::new();
        crate::frame::encode_headers(&mut resp, 1, b"\x88", false, 16_384);
        crate::frame::encode_data(&mut resp, 1, b"\x00\x00\x00\x00\x01x", true);
        cli.feed_bytes_cb(&resp, &mut |_| {});
        let mut saw_proto_err = false;
        while let Some(eff) = cli.poll_effect() {
            if let Effect::StreamClosed {
                id,
                error_code,
                is_error: true,
                ..
            } = eff
            {
                if id == cid && error_code == ErrorCode::ProtocolError as u32 {
                    saw_proto_err = true;
                }
            }
        }
        assert!(
            saw_proto_err,
            "client DATA(END_STREAM) without trailers must fail immediately with PROTOCOL_ERROR"
        );
    }

    #[test]
    fn batch_e_slice_inlined_size_and_graceful_goaway_ping_decouple() {
        // 1. Portable GRPC_SLICE_INLINED_SIZE and FAST0_MAX_BYTES invariants.
        assert_eq!(
            crate::transport::GRPC_SLICE_INLINED_SIZE,
            3 * core::mem::size_of::<usize>() - 1
        );
        assert_eq!(
            crate::transport::FAST0_MAX_BYTES,
            crate::transport::GRPC_SLICE_INLINED_SIZE - 5
        );

        // 2. Graceful GOAWAY ping ACK must NOT emit Effect::PingAck (keeping C++
        // inflight_pings_ and OnPingTimeout decoupled from graceful GOAWAY).
        let mut srv = H2RustTransport::new(Http2Config::default_for(Role::Server));
        srv.set_server_ready();
        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        pump_pair(&mut cli, &mut srv);
        srv.start_goaway(false, 0);
        let mut out = vec![0u8; 4096];
        let n = srv.drain_output(&mut out);
        let mut dec = FrameDecoder::new(false, 16_384);
        let frames = dec.feed(&out[..n]).unwrap();
        let ping_opaque = frames
            .iter()
            .find_map(|f| match f {
                crate::types::Frame::Ping { ack: false, opaque } => Some(*opaque),
                _ => None,
            })
            .expect("graceful GOAWAY must emit a PING");
        let mut ack_wire = Vec::new();
        crate::frame::encode_ping(&mut ack_wire, true, ping_opaque);
        srv.feed_bytes_cb(&ack_wire, &mut |_| {});
        let mut saw_ping_ack = false;
        let mut saw_cancel_timer = false;
        while let Some(eff) = srv.poll_effect() {
            match eff {
                Effect::PingAck { .. } => saw_ping_ack = true,
                Effect::CancelTimer {
                    timer_id: crate::types::TIMER_GRACEFUL_GOAWAY,
                } => saw_cancel_timer = true,
                _ => {}
            }
        }
        assert!(
            saw_cancel_timer,
            "graceful GOAWAY PING ACK must cancel TIMER_GRACEFUL_GOAWAY"
        );
        assert!(
            !saw_ping_ack,
            "graceful GOAWAY PING ACK must not emit Effect::PingAck"
        );
    }

    #[test]
    fn batch_e_recv_windows_and_server_cancel_write_closed_guard() {
        let mut srv = H2RustTransport::new(Http2Config::default_for(Role::Server));
        srv.set_server_ready();
        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        pump_pair(&mut cli, &mut srv);

        let hdrs: &[u8] = b"\x83\x86\x41\x01a";
        let cid = cli.client_start_call_with_headers_slices(&[hdrs], hdrs.len(), true);
        assert_ne!(cid, 0);
        pump_pair(&mut cli, &mut srv);

        // Stream 1 exists on both sides and reports exact initial windows.
        assert!(srv.server_can_cancel_with_trailers(1));
        let (s_win_before, c_win_before) = srv.recv_windows(1).expect("stream 1 open");
        assert!(s_win_before > 0);
        assert!(c_win_before > 0);

        // Client sends 100 bytes; both recv_windows() and BorrowedEvent::RecvData
        // must report exact remaining stream & connection windows.
        cli.client_send_data(cid, &[0u8; 100]);
        let mut wire = vec![0u8; 4096];
        let wn = cli.drain_output(&mut wire);
        let mut ev_wins = None;
        srv.feed_bytes_cb(&wire[..wn], &mut |ev| {
            if let BorrowedEvent::RecvData {
                id: 1,
                stream_rem_win,
                conn_rem_win,
                ..
            } = ev
            {
                ev_wins = Some((stream_rem_win, conn_rem_win));
            }
        });
        assert_eq!(ev_wins, Some((s_win_before - 100, c_win_before - 100)));
        assert_eq!(
            srv.recv_windows(1),
            Some((s_win_before - 100, c_win_before - 100))
        );

        // Server sends trailers (closing write side), then server_can_cancel_with_trailers
        // must be false and server_cancel must NOT emit hpack_block.
        let tr: &[u8] = b"\x88";
        assert!(srv.server_send_trailers_slices(1, &[tr], tr.len(), true, true, true));
        assert!(!srv.server_can_cancel_with_trailers(1));
        assert!(!srv.server_cancel(1, b"\x88"));

        // On an open stream, server_cancel with non-empty hpack_block returns true.
        let cid2 = cli.client_start_call_with_headers_slices(&[hdrs], hdrs.len(), true);
        assert_ne!(cid2, 0);
        pump_pair(&mut cli, &mut srv);
        assert!(srv.server_can_cancel_with_trailers(3));
        assert!(srv.server_cancel(3, b"\x88"));
        // Second cancel on already-removed stream returns false.
        assert!(!srv.server_can_cancel_with_trailers(3));
        assert!(!srv.server_cancel(3, b"\x88"));
    }

    #[test]
    fn batch_f_lazy_idle_outbuf_and_64k_pool() {
        let mut srv = H2RustTransport::new(Http2Config::default_for(Role::Server));
        srv.set_server_ready();
        let mut cli = H2RustTransport::new(Http2Config::default_for(Role::Client));
        pump_pair(&mut cli, &mut srv);

        // Idle transports with no active streams must drop outbuf capacity to 0.
        assert_eq!(cli.outbuf.capacity(), 0);
        assert_eq!(srv.outbuf.capacity(), 0);

        // Writing a >16 KiB frame grows into the 64 KiB pool class and recycles
        // back to 0 capacity once taken.
        let hdrs: &[u8] = b"\x83\x86\x41\x01a";
        let cid = cli.client_start_call_with_headers_slices(&[hdrs], hdrs.len(), true);
        assert_ne!(cid, 0);
        pump_pair(&mut cli, &mut srv);
        let big = vec![0x5au8; 24 * 1024];
        cli.client_send_data(cid, &big);
        assert!(cli.outbuf.capacity() >= 24 * 1024);
        assert_eq!(cli.outbuf.capacity(), 64 * 1024);
        let taken = cli.take_output_raw().expect("non-empty outbuf");
        assert_eq!(cli.outbuf.capacity(), 0);
        unsafe { H2RustTransport::free_output_raw(taken.0) };

        // Pure connection-level control frames (PING) can preempt queued ZC frames;
        // mixing any stream frame (HEADERS/DATA/RST_STREAM) immediately disables preemption.
        assert!(!cli.can_preempt_zc());
        let _ = cli.send_ping();
        assert!(cli.can_preempt_zc());
        let _ = cli.client_start_call_with_headers_slices(&[hdrs], hdrs.len(), true);
        assert!(!cli.can_preempt_zc());
        let taken2 = cli.take_output_raw().expect("mixed outbuf");
        unsafe { H2RustTransport::free_output_raw(taken2.0) };
        assert!(!cli.can_preempt_zc());

        // Stream frame first followed by PING must ALSO disallow preemption.
        let _ = cli.client_start_call_with_headers_slices(&[hdrs], hdrs.len(), true);
        let _ = cli.send_ping();
        assert!(cli.has_urgent_control());
        assert!(!cli.can_preempt_zc());
        let taken3 = cli.take_output_raw().expect("stream+ping outbuf");
        unsafe { H2RustTransport::free_output_raw(taken3.0) };
    }

    #[test]
    fn batch_g1_take_flag_ping_reset_and_consolidated_ffi() {
        let mut cfg = Http2Config::default_for(Role::Client);
        cfg.init_conn_window = 65_535;
        let mut cli = H2RustTransport::new(cfg);
        let mut inline_buf = [0u8; 256];
        // Initial preface + SETTINGS only (no conn WINDOW_UPDATE) -> PING_RESET clear.
        let (k0, b0, _) = unsafe {
            cli.prepare_and_take_output_or_inline_raw(inline_buf.as_mut_ptr(), inline_buf.len())
        };
        assert_eq!(k0 & 0x3f, 2);
        assert!(b0.is_null());
        assert_eq!(k0 & crate::transport::H2RUST_TAKE_FLAG_PING_RESET, 0);

        // PING only -> PING_RESET clear.
        let _ = cli.send_ping();
        let (k1, _, _) = unsafe {
            cli.prepare_and_take_output_or_inline_raw(inline_buf.as_mut_ptr(), inline_buf.len())
        };
        assert_eq!(k1, 2);

        // HEADERS -> PING_RESET set, then cleared on next PING.
        let hdrs: &[u8] = b"\x83\x86\x41\x01a";
        let cid = cli.client_start_call_with_headers_slices(&[hdrs], hdrs.len(), true);
        assert_ne!(cid, 0);
        let (k2, _, _) = unsafe {
            cli.prepare_and_take_output_or_inline_raw(inline_buf.as_mut_ptr(), inline_buf.len())
        };
        assert_eq!(k2 & 0x3f, 2);
        assert_ne!(k2 & crate::transport::H2RUST_TAKE_FLAG_PING_RESET, 0);

        let _ = cli.send_ping();
        let (k3, _, _) = unsafe {
            cli.prepare_and_take_output_or_inline_raw(inline_buf.as_mut_ptr(), inline_buf.len())
        };
        assert_eq!(k3, 2);
    }

    #[test]
    fn batch_f_call_to_sid_offset_and_cancel_recovery() {
        // Initial sequence number > 1 uses canonical offset with zero CallToSidTable alloc.
        let mut srv_cfg = Http2Config::default_for(Role::Server);
        srv_cfg.max_concurrent_streams = 1;
        let mut srv = H2RustTransport::new(srv_cfg);
        srv.set_server_ready();
        let mut cli_cfg = Http2Config::default_for(Role::Client);
        cli_cfg.initial_sequence_number = 101;
        let mut cli = H2RustTransport::new(cli_cfg);
        pump_pair(&mut cli, &mut srv);

        let hdrs: &[u8] = b"\x83\x86\x41\x01a";
        let cid1 = cli.client_start_call_with_headers_slices(&[hdrs], hdrs.len(), true);
        assert_eq!(cli.resolve_client_sid(cid1), Some(101));
        assert!(cli.call_to_sid.is_unallocated());

        // Queue a 2nd call above MCS=1, then cancel it before SID assignment.
        let cid2 = cli.client_queue_call();
        assert_ne!(cid2, 0);
        cli.client_cancel(cid2);

        // Complete stream 101 so streams & queued_calls become empty -> offset resyncs.
        pump_pair(&mut cli, &mut srv);
        let tr: &[u8] = b"\x88";
        assert!(srv.server_send_trailers_slices(101, &[tr], tr.len(), true, true, true));
        cli.client_finish_sends_opt(cid1, true);
        pump_pair(&mut cli, &mut srv);
        assert!(cli.streams.is_empty());

        // Next call uses resynced canonical offset with zero CallToSidTable allocation.
        let cid3 = cli.client_start_call_with_headers_slices(&[hdrs], hdrs.len(), true);
        assert_eq!(cli.resolve_client_sid(cid3), Some(103));
        assert!(cli.call_to_sid.is_unallocated());
    }

    #[test]
    fn batch_f_overflow_stream_fast_read_and_streaming_zc_quantum() {
        let mut srv_cfg = Http2Config::default_for(Role::Server);
        srv_cfg.max_concurrent_streams = 512;
        srv_cfg.max_frame_size = 1024 * 1024;
        srv_cfg.init_stream_window = 4 * 1024 * 1024;
        srv_cfg.init_conn_window = 16 * 1024 * 1024;
        let mut srv = H2RustTransport::new(srv_cfg);
        srv.set_server_ready();
        let mut cli_cfg = Http2Config::default_for(Role::Client);
        cli_cfg.max_frame_size = 1024 * 1024;
        cli_cfg.init_stream_window = 4 * 1024 * 1024;
        cli_cfg.init_conn_window = 16 * 1024 * 1024;
        let mut cli = H2RustTransport::new(cli_cfg);
        pump_pair(&mut cli, &mut srv);

        // Open 260 concurrent streams so stream #260 (sid=519) lives in StreamTable overflow.
        let hdrs: &[u8] = b"\x83\x86\x41\x01a";
        let mut last_cid = 0;
        for _ in 0..260 {
            last_cid = cli.client_start_call_with_headers_slices(&[hdrs], hdrs.len(), true);
            assert_ne!(last_cid, 0);
        }
        pump_pair(&mut cli, &mut srv);
        while srv.poll_effect().is_some() {}
        let overflow_sid = cli.resolve_client_sid(last_cid).unwrap();
        assert_eq!(overflow_sid, 519);

        // Send a small 3-byte LPM payload on overflow stream 519; feed_small_stream_fast
        // must consume it cleanly instead of bailing on inline slot mismatch.
        assert!(cli.client_send_stream_msg_fast(last_cid, 0, b"abc"));
        let mut wire = vec![0u8; 4096];
        let wn = cli.drain_output(&mut wire);
        let mut got_sid = 0u32;
        let mut got_mlen = 0u8;
        let packed = srv.feed_small_stream_fast(&wire[..wn], 8, |_i, _p, id, _dl, mlen, _cmp| {
            got_sid = id;
            got_mlen = mlen;
        });
        assert_eq!(packed, (1u64 << 63) | 1u64);
        assert_eq!(got_sid, overflow_sid);
        assert_eq!(got_mlen, 3);

        // Streaming ZC on multi-stream connection must chunk at 64 KiB STREAM_WRITE_QUANTUM
        // so control frames can interleave at frame boundaries.
        let payload_len = 140 * 1024;
        let mut frame_count = 0usize;
        let mut total_payload = 0usize;
        let mut reassembled = Vec::new();
        let big_payload = vec![0x33u8; payload_len];
        let ok = cli.client_send_stream_msg_zc(last_cid, 0, payload_len, |hdr, off, len| {
            frame_count += 1;
            total_payload += len;
            match hdr {
                Some(ZcEmitHeader::Owned(base, hlen)) => {
                    let s = unsafe { slice::from_raw_parts(base.add(OUTBUF_PREFIX_LEN), hlen) };
                    reassembled.extend_from_slice(s);
                    unsafe { H2RustTransport::free_output_raw(base) };
                }
                Some(ZcEmitHeader::Inline(s)) => reassembled.extend_from_slice(s),
                None => {}
            }
            reassembled.extend_from_slice(&big_payload[off..off + len]);
        });
        assert!(ok);
        assert_eq!(total_payload, payload_len);
        assert_eq!(frame_count, 3, "140 KiB + 5 B across 64 KiB quantum = 3 DATA frames");

        // Feed reassembled ZC frames into server and verify exact byte delivery.
        let mut srv_received = 0usize;
        srv.feed_bytes_cb(&reassembled, &mut |ev| {
            if let BorrowedEvent::RecvData { id, payload, .. } = ev {
                assert_eq!(id, overflow_sid);
                srv_received += payload.len();
            }
        });
        assert_eq!(srv_received, 5 + payload_len);

        // Server streaming ZC must also emit valid frames back to client.
        let shdrs: &[u8] = b"\x88";
        assert!(srv.server_send_init_headers_slices(overflow_sid, &[shdrs], shdrs.len(), true));
        pump_pair(&mut cli, &mut srv);
        let mut srv_frames = 0usize;
        let mut srv_wire = Vec::new();
        assert!(srv.server_send_stream_msg_zc(overflow_sid, 0, 100 * 1024, |hdr, off, len| {
            srv_frames += 1;
            match hdr {
                Some(ZcEmitHeader::Owned(base, hlen)) => {
                    let s = unsafe { slice::from_raw_parts(base.add(OUTBUF_PREFIX_LEN), hlen) };
                    srv_wire.extend_from_slice(s);
                    unsafe { H2RustTransport::free_output_raw(base) };
                }
                Some(ZcEmitHeader::Inline(s)) => srv_wire.extend_from_slice(s),
                None => {}
            }
            srv_wire.extend_from_slice(&big_payload[off..off + len]);
        }));
        assert_eq!(srv_frames, 2, "100 KiB + 5 B across 64 KiB quantum = 2 DATA frames");
        let mut cli_received = 0usize;
        cli.feed_bytes_cb(&srv_wire, &mut |ev| {
            if let BorrowedEvent::RecvData { id, payload, .. } = ev {
                assert_eq!(id, last_cid);
                cli_received += payload.len();
            }
        });
        assert_eq!(cli_received, 5 + 100 * 1024);
    }
}
