// Copyright 2026 gRPC authors.
// Licensed under the Apache License, Version 2.0.

//! Client-side HTTP/2 stream lifecycle: call_id <-> stream_id mapping, unary
//! fast/ZC paths, streaming sends, queueing, cancellation, and consumption.

use std::collections::VecDeque;

use crate::frame::{
    encode_data, encode_headers, encode_headers_slices, write_header_be_ptr, write_header_ptr,
    write_slice_ptr,
};
use crate::goaway::GoawaySentState;
use crate::stream::{ST_CLIENT_UNARY_EOS, ST_SENT_INIT_MD, Stream};
use crate::trace_ev;
use crate::types::{
    Effect, ErrorCode, FLAG_END_HEADERS, FLAG_END_STREAM, FRAME_DATA, FRAME_HEADER_LEN,
    FRAME_HEADERS, MAX_STREAM_ID, Role,
};

use super::{
    CALL_TO_SID_HAS_OFFSET, CALL_TO_SID_NEEDS_RESYNC, CALL_TO_SID_NONEMPTY, FAST_CLIENT_SEND_OK,
    FAST_CLIENT_UNARY_OK, OUTBUF_STATE_HAS_PING_RESET, STREAM_WRITE_QUANTUM, TransportCore,
    ZcEmitHeader,
};

impl TransportCore {
    #[inline(always)]
    pub(super) fn canonical_client_sid(&self, call_id: u32) -> u32 {
        let base = call_id.wrapping_mul(2).wrapping_sub(1);
        if (self.call_to_sid_flags & CALL_TO_SID_HAS_OFFSET) == 0 {
            base
        } else {
            ((base as i64).wrapping_add(self.canonical_sid_offset)) as u32
        }
    }

    #[cold]
    #[inline(never)]
    pub(super) fn resync_canonical_sid_offset(&mut self) {
        if !self.streams.is_empty() || !self.queued_calls.is_empty() {
            return;
        }
        self.call_to_sid.clear();
        let expected_base = (self.next_call_id as i64)
            .wrapping_mul(2)
            .wrapping_sub(1);
        let offset = (self.next_stream_id as i64).wrapping_sub(expected_base);
        self.canonical_sid_offset = offset;
        self.call_to_sid_flags = if offset != 0 {
            CALL_TO_SID_HAS_OFFSET
        } else {
            0
        };
    }

    #[inline(always)]
    pub(super) fn record_client_sid(&mut self, call_id: u32, sid: u32) {
        if call_id == 0 || sid != self.canonical_client_sid(call_id) {
            self.call_to_sid_flags |= CALL_TO_SID_NONEMPTY;
            self.call_to_sid.insert(call_id, sid);
        }
    }

    #[inline(always)]
    pub(super) fn forget_client_sid(&mut self, call_id: u32) {
        debug_assert!(
            (self.call_to_sid_flags & CALL_TO_SID_NONEMPTY) != 0
                || self.call_to_sid.is_unallocated()
        );
        if (self.call_to_sid_flags & (CALL_TO_SID_NONEMPTY | CALL_TO_SID_NEEDS_RESYNC)) != 0 {
            if !self.call_to_sid.is_unallocated() {
                self.call_to_sid.remove(&call_id);
            }
            if self.streams.is_empty() && self.queued_calls.is_empty() {
                self.resync_canonical_sid_offset();
            }
        }
    }

    #[inline]
    pub fn resolve_client_sid(&self, call_id: u32) -> Option<u32> {
        debug_assert!(
            (self.call_to_sid_flags & CALL_TO_SID_NONEMPTY) != 0
                || self.call_to_sid.is_unallocated()
        );
        if (self.call_to_sid_flags & CALL_TO_SID_NONEMPTY) != 0
            && !self.call_to_sid.is_unallocated()
        {
            if let Some(&sid) = self.call_to_sid.get(&call_id) {
                return Some(sid);
            }
        }
        if call_id != 0 {
            let guess = self.canonical_client_sid(call_id);
            if let Some(st) = self.streams.get(&guess) {
                if st.call_id == call_id {
                    return Some(guess);
                }
            }
        }
        None
    }

    #[inline]
    pub(super) fn take_client_sid(&mut self, call_id: u32) -> Option<u32> {
        debug_assert!(
            (self.call_to_sid_flags & CALL_TO_SID_NONEMPTY) != 0
                || self.call_to_sid.is_unallocated()
        );
        if (self.call_to_sid_flags & CALL_TO_SID_NONEMPTY) != 0
            && !self.call_to_sid.is_unallocated()
        {
            if let Some(sid) = self.call_to_sid.remove(&call_id) {
                return Some(sid);
            }
        }
        if call_id != 0 {
            let guess = self.canonical_client_sid(call_id);
            if let Some(st) = self.streams.get(&guess) {
                if st.call_id == call_id {
                    return Some(guess);
                }
            }
        }
        None
    }

    pub fn client_send_buffered(&self, call_id: u32) -> usize {
        if let Some(sid) = self.resolve_client_sid(call_id) {
            self.streams.get(&sid).map_or(0, |st| st.send_buf_len())
        } else {
            self.queued_call_data.get(&call_id).map_or(0, VecDeque::len)
        }
    }


    /// Allocates the next non-zero client call ID, wrapping safely past 0.
    #[inline(always)]
    pub(super) fn alloc_call_id(&mut self) -> u32 {
        let id = self.next_call_id;
        let next = id.wrapping_add(1);
        self.next_call_id = if next == 0 { 1 } else { next };
        id
    }

    pub fn client_queue_call(&mut self) -> u32 {
        if self.role != Role::Client
            || self.is_closed()
            || self.goaway.recvd
            || self.goaway.sent_state != GoawaySentState::None
        {
            return 0;
        }
        let call_id = self.alloc_call_id();
        self.push_queued_call(call_id);
        self.recompute_fast_unary_flags();
        trace_ev!(self.tracer, "ClientQueueCall", "\"callId\":{}", call_id);
        self.admit_queued_calls();
        self.flush_all();
        call_id
    }

    #[inline]
    pub fn client_can_send_init_headers_now(&mut self) -> bool {
        self.role == Role::Client
            && !self.is_closed()
            && self.settings.sent_initial()
            && !self.goaway.recvd
            && self.goaway.sent_state == GoawaySentState::None
            && self.queued_calls.is_empty()
            && self.streams.len() < self.settings.peer.max_concurrent_streams as usize
            && self.next_stream_id <= self.max_stream_id
            && self.first_pending_init_hdr_sid().is_none()
    }

    /// True strictly when the client transport is open/healthy and has reached
    /// the peer's advertised `SETTINGS_MAX_CONCURRENT_STREAMS` limit (never
    /// conflates GOAWAY, stream-ID exhaustion, or closed transports with MCS).
    #[inline]
    pub fn client_at_max_concurrent_streams(&self) -> bool {
        self.role == Role::Client
            && !self.is_closed()
            && !self.goaway.recvd
            && self.goaway.sent_state == GoawaySentState::None
            && self.next_stream_id <= self.max_stream_id
            && self.streams.len() >= self.settings.peer.max_concurrent_streams as usize
    }

    /// Fast path (#12): queue, admit, and emit initial HEADERS in one call when
    /// `client_can_send_init_headers_now()` is true, skipping the
    /// `NeedClientInitHeaders` round-trip while emitting identical TLA+ events.
    pub fn client_start_call_with_headers_slices(
        &mut self,
        slices: &[&[u8]],
        total_len: usize,
        flush: bool,
    ) -> u32 {
        if !self.client_can_send_init_headers_now() {
            return 0;
        }
        let call_id = self.alloc_call_id();
        trace_ev!(self.tracer, "ClientQueueCall", "\"callId\":{}", call_id);
        let sid = self.next_stream_id;
        self.next_stream_id = self.next_stream_id.saturating_add(2);
        if self.next_stream_id > self.max_stream_id {
            self.maybe_notify_stream_ids_exhausted();
        }
        let mut st = Stream::new(sid, call_id);
        st.set_sent_init_md(true);
        if self.fast_acked_init_win == 0 {
            st.set_in_dirty_queue(true);
            self.push_dirty_stream(sid);
        }
        self.streams.insert(sid, st);
        self.record_client_sid(call_id, sid);
        trace_ev!(
            self.tracer,
            "ClientStartQueuedCall",
            "\"callId\":{},\"sid\":{}",
            call_id,
            sid
        );
        self.flush_settings();
        if self.settings.pending_acks > 0 {
            self.flush_settings_acks();
        }
        let max_frame = self.settings.peer.max_frame_size;
        encode_headers_slices(&mut self.outbuf, sid, slices, total_len, false, max_frame);
        self.outbuf_state_flags |= OUTBUF_STATE_HAS_PING_RESET;
        trace_ev!(self.tracer, "SendInitHeaders", "\"sid\":{}", sid);
        if flush {
            self.flush_all();
        }
        call_id
    }

    /// Fused single-FFI client unary call: starts the stream and emits initial
    /// HEADERS, optional request DATA, and optional half-close DATA(0, END_STREAM)
    /// in one reserve and one table insert whenever flow control and frame size
    /// permit. Returns 0 without mutating state when the call must be queued.
    /// Direct straight-line unary client start taking `(lpm_flags, payload)`
    /// directly so the 9-byte DATA header and 5-byte LPM header are written
    /// inline without C++ `FillLpmHeader` or slice-of-slices loops.
    #[inline]
    pub fn client_start_unary_fast(
        &mut self,
        init: &[u8],
        lpm_flags: u8,
        payload: &[u8],
        finish: bool,
    ) -> u32 {
        debug_assert_eq!(self.fast_unary_flags, self.compute_fast_unary_flags());
        let init_len = init.len();
        let Some(data_total) = payload.len().checked_add(5) else {
            return 0;
        };
        let max_frame = self.fast_peer_max_frame as usize;
        let peer_init_win = self.fast_peer_init_win as i64;
        if (self.fast_unary_flags & FAST_CLIENT_UNARY_OK) != 0
            && self.streams.len() < self.fast_max_concurrent_streams as usize
            && self.next_stream_id < MAX_STREAM_ID
            && init_len.max(data_total) <= max_frame
            && (data_total as i64) <= peer_init_win
            && (data_total as i64) <= self.conn_fc.send_win
        {
            let call_id = self.alloc_call_id();
            let sid = self.next_stream_id;
            self.next_stream_id += 2;
            self.conn_fc.on_send_data(data_total);
            let need = FRAME_HEADER_LEN + init_len + FRAME_HEADER_LEN + data_total;
            self.outbuf.reserve(need);
            unsafe {
                let old_len = self.outbuf.len();
                let mut p = self.outbuf.as_mut_ptr().add(old_len);
                let sid_be = (sid & 0x7fff_ffff).to_be();
                p = write_header_be_ptr(p, init_len, FRAME_HEADERS, FLAG_END_HEADERS, sid_be);
                p = write_slice_ptr(p, init);
                let flags = if finish { FLAG_END_STREAM } else { 0 };
                p = write_header_be_ptr(p, data_total, FRAME_DATA, flags, sid_be);
                self.outbuf_state_flags |= OUTBUF_STATE_HAS_PING_RESET;
                *p = lpm_flags;
                std::ptr::write_unaligned(
                    p.add(1) as *mut u32,
                    (payload.len() as u32).to_be(),
                );
                p = p.add(5);
                if !payload.is_empty() {
                    p = write_slice_ptr(p, payload);
                }
                debug_assert_eq!(
                    p.offset_from(self.outbuf.as_mut_ptr().add(old_len)) as usize,
                    need
                );
                self.outbuf.set_len(old_len + need);
            }
            let st_flags = if finish {
                ST_CLIENT_UNARY_EOS
            } else {
                ST_SENT_INIT_MD
            };
            self.streams.emplace_in_place_raw(
                sid,
                call_id,
                st_flags,
                0,
                -(data_total as i32),
                0,
            );
            self.record_client_sid(call_id, sid);
            if self.tracer.enabled() {
                self.trace_client_start_unary(call_id, sid, data_total, finish);
            }
            return call_id;
        }
        self.client_start_unary_fast_slow(init, lpm_flags, payload, finish)
    }

    #[inline]
    pub fn client_can_send_unary_zc(&self, payload_len: usize) -> u32 {
        let Some(data_total) = payload_len.checked_add(5) else {
            return 0;
        };
        let max_frame = self.fast_peer_max_frame;
        if (self.fast_unary_flags & FAST_CLIENT_UNARY_OK) == 0
            || payload_len > u32::MAX as usize
            || self.streams.len() >= self.fast_max_concurrent_streams as usize
            || self.next_stream_id >= MAX_STREAM_ID
            || max_frame < 5
            || (data_total as i64) > (self.fast_peer_init_win as i64)
            || (data_total as i64) > self.conn_fc.send_win
        {
            return 0;
        }
        max_frame
    }

    #[inline]
    pub fn client_start_unary_zc<F>(
        &mut self,
        init: &[u8],
        lpm_flags: u8,
        payload_len: usize,
        finish: bool,
        mut emit: F,
    ) -> u32
    where
        F: FnMut(Option<ZcEmitHeader<'_>>, usize, usize),
    {
        debug_assert_eq!(self.fast_unary_flags, self.compute_fast_unary_flags());
        let Some(data_total) = payload_len.checked_add(5) else {
            return 0;
        };
        let init_len = init.len();
        let max_frame = self.fast_peer_max_frame as usize;
        let peer_init_win = self.fast_peer_init_win as i64;
        if (self.fast_unary_flags & FAST_CLIENT_UNARY_OK) == 0
            || payload_len > u32::MAX as usize
            || self.streams.len() >= self.fast_max_concurrent_streams as usize
            || self.next_stream_id >= MAX_STREAM_ID
            || max_frame < 5
            || (data_total as i64) > peer_init_win
            || (data_total as i64) > self.conn_fc.send_win
        {
            return 0;
        }
        let call_id = self.alloc_call_id();
        let sid = self.next_stream_id;
        self.next_stream_id += 2;
        let sid_be = (sid & 0x7fff_ffff).to_be();
        self.conn_fc.on_send_data(data_total);
        // Piggyback any pending connection-level WINDOW_UPDATE onto the first
        // emitted header chunk so large ping-pong RPCs do not emit standalone
        // 13-byte WINDOW_UPDATE writes every half-window.
        self.flush_conn_window_update(true);
        let mut rem = data_total;
        let mut payload_off = 0usize;
        let mut first = true;
        // On concurrent multi-stream connections or >1 MiB payloads, cap ZC
        // DATA frames to `STREAM_WRITE_QUANTUM` (64 KiB) so urgent control
        // frames (PING ACK, RST_STREAM, WINDOW_UPDATE) can interleave at clean
        // HTTP/2 frame boundaries without HOL blocking.
        let zc_frame_limit = if !self.streams.is_empty() || payload_len > 1024 * 1024 {
            max_frame.min(STREAM_WRITE_QUANTUM).max(5)
        } else {
            max_frame
        };
        while rem > 0 {
            let take = rem.min(zc_frame_limit);
            let is_last = take == rem;
            let flags = if finish && is_last { FLAG_END_STREAM } else { 0 };
            if first {
                let chunk_payload = take - 5;
                if init_len <= max_frame {
                    let need = FRAME_HEADER_LEN + init_len + FRAME_HEADER_LEN + 5;
                    self.outbuf.reserve(need);
                    unsafe {
                        let old_len = self.outbuf.len();
                        let mut p = self.outbuf.as_mut_ptr().add(old_len);
                        p = write_header_be_ptr(
                            p,
                            init_len,
                            FRAME_HEADERS,
                            FLAG_END_HEADERS,
                            sid_be,
                        );
                        p = write_slice_ptr(p, init);
                        p = write_header_be_ptr(p, take, FRAME_DATA, flags, sid_be);
                        *p = lpm_flags;
                        std::ptr::write_unaligned(
                            p.add(1) as *mut u32,
                            (payload_len as u32).to_be(),
                        );
                        p = p.add(5);
                        debug_assert_eq!(
                            p.offset_from(self.outbuf.as_mut_ptr().add(old_len)) as usize,
                            need
                        );
                        self.outbuf.set_len(old_len + need);
                    }
                } else {
                    encode_headers(&mut self.outbuf, sid, init, false, max_frame as u32);
                    let need = FRAME_HEADER_LEN + 5;
                    self.outbuf.reserve(need);
                    unsafe {
                        let old_len = self.outbuf.len();
                        let mut p = self.outbuf.as_mut_ptr().add(old_len);
                        p = write_header_be_ptr(p, take, FRAME_DATA, flags, sid_be);
                        *p = lpm_flags;
                        std::ptr::write_unaligned(
                            p.add(1) as *mut u32,
                            (payload_len as u32).to_be(),
                        );
                        self.outbuf.set_len(old_len + need);
                    }
                }
                let hdr = self.take_output_raw().map(|(b, l)| ZcEmitHeader::Owned(b, l));
                emit(hdr, payload_off, chunk_payload);
                payload_off += chunk_payload;
                first = false;
            } else {
                // Zero-alloc inline 9-byte DATA frame header (fits inlined grpc_slice <= 23B):
                // avoids allocating 63 x 16 KiB OutBuf Vecs per 1 MiB RPC.
                let mut hdr9 = [0u8; FRAME_HEADER_LEN];
                unsafe {
                    write_header_be_ptr(hdr9.as_mut_ptr(), take, FRAME_DATA, flags, sid_be);
                }
                emit(Some(ZcEmitHeader::Inline(&hdr9)), payload_off, take);
                payload_off += take;
            }
            rem -= take;
        }
        debug_assert_eq!(payload_off, payload_len);
        let st_flags = if finish {
            ST_CLIENT_UNARY_EOS
        } else {
            ST_SENT_INIT_MD
        };
        self.streams.emplace_in_place_raw(
            sid,
            call_id,
            st_flags,
            0,
            -(data_total as i32),
            0,
        );
        self.record_client_sid(call_id, sid);
        if self.tracer.enabled() {
            self.trace_client_start_unary(call_id, sid, data_total, finish);
        }
        call_id
    }

    #[cold]
    #[inline(never)]
    pub(super) fn trace_client_start_unary(
        &mut self,
        call_id: u32,
        sid: u32,
        data_total: usize,
        finish: bool,
    ) {
        trace_ev!(
            self.tracer,
            "ClientStartQueuedCall",
            "\"callId\":{},\"sid\":{}",
            call_id,
            sid
        );
        trace_ev!(self.tracer, "SendInitHeaders", "\"sid\":{}", sid);
        trace_ev!(self.tracer, "AppQueueData", "\"sid\":{},\"len\":{}", sid, data_total);
        trace_ev!(self.tracer, "SendData", "\"sid\":{},\"len\":{}", sid, data_total);
        if finish {
            trace_ev!(self.tracer, "AppQueueEndStream", "\"sid\":{}", sid);
            trace_ev!(self.tracer, "ClientSendEndStream", "\"sid\":{}", sid);
        }
    }

    #[cold]
    #[inline(never)]
    pub(super) fn client_start_unary_fast_slow(
        &mut self,
        init: &[u8],
        lpm_flags: u8,
        payload: &[u8],
        finish: bool,
    ) -> u32 {
        if payload.len() > u32::MAX as usize {
            return 0;
        }
        let init_len = init.len();
        let init_s = [init];
        let plen_be = (payload.len() as u32).to_be_bytes();
        let hdr5 = [lpm_flags, plen_be[0], plen_be[1], plen_be[2], plen_be[3]];
        if payload.is_empty() {
            let data_s: [&[u8]; 1] = [&hdr5];
            self.client_start_unary_call_slices(&init_s, init_len, &data_s, 5, finish)
        } else {
            let data_s: [&[u8]; 2] = [&hdr5, payload];
            self.client_start_unary_call_slices(
                &init_s,
                init_len,
                &data_s,
                5 + payload.len(),
                finish,
            )
        }
    }

    #[inline]
    pub fn client_start_unary_call_slices(
        &mut self,
        init_slices: &[&[u8]],
        init_total: usize,
        data_slices: &[&[u8]],
        data_total: usize,
        finish: bool,
    ) -> u32 {
        if !self.client_can_send_init_headers_now() {
            return 0;
        }
        let call_id = self.alloc_call_id();
        trace_ev!(self.tracer, "ClientQueueCall", "\"callId\":{}", call_id);
        let sid = self.next_stream_id;
        self.next_stream_id = self.next_stream_id.saturating_add(2);
        if self.next_stream_id > self.max_stream_id {
            self.maybe_notify_stream_ids_exhausted();
        }
        trace_ev!(
            self.tracer,
            "ClientStartQueuedCall",
            "\"callId\":{},\"sid\":{}",
            call_id,
            sid
        );
        self.flush_settings();
        if self.settings.pending_acks > 0 {
            self.flush_settings_acks();
        }
        let peer_init_win = self.settings.peer.initial_window_size;
        let max_frame = self.settings.peer.max_frame_size as usize;
        if init_total <= max_frame
            && data_total <= max_frame
            && (data_total as i64) <= (peer_init_win as i64)
            && (data_total as i64) <= self.conn_fc.send_win
            && self.settings.pending_acks == 0
            && self.fast_acked_init_win > 0
        {
            if data_total > 0 {
                self.conn_fc.on_send_data(data_total);
            }
            let need = FRAME_HEADER_LEN
                + init_total
                + if data_total > 0 {
                    FRAME_HEADER_LEN + data_total
                } else if finish {
                    FRAME_HEADER_LEN
                } else {
                    0
                };
            self.outbuf.reserve(need);
            unsafe {
                let old_len = self.outbuf.len();
                let mut p = self.outbuf.as_mut_ptr().add(old_len);
                p = write_header_ptr(p, init_total, FRAME_HEADERS, FLAG_END_HEADERS, sid);
                self.outbuf_state_flags |= OUTBUF_STATE_HAS_PING_RESET;
                for s in init_slices {
                    p = write_slice_ptr(p, s);
                }
                if data_total > 0 {
                    let flags = if finish { FLAG_END_STREAM } else { 0 };
                    p = write_header_ptr(p, data_total, FRAME_DATA, flags, sid);
                    for s in data_slices {
                        p = write_slice_ptr(p, s);
                    }
                } else if finish {
                    p = write_header_ptr(p, 0, FRAME_DATA, FLAG_END_STREAM, sid);
                }
                debug_assert_eq!(p.offset_from(self.outbuf.as_mut_ptr().add(old_len)) as usize, need);
                self.outbuf.set_len(old_len + need);
            }
            let st = self.streams.emplace_in_place(sid, call_id);
            st.set_sent_init_md(true);
            if finish {
                st.set_sent_trail_md(true);
                st.set_eos_sent(true);
                st.set_write_closed(true);
            }
            if data_total > 0 {
                st.fc.on_send_data(data_total);
            }
            self.record_client_sid(call_id, sid);
            trace_ev!(self.tracer, "SendInitHeaders", "\"sid\":{}", sid);
            if data_total > 0 {
                trace_ev!(
                    self.tracer,
                    "AppQueueData",
                    "\"sid\":{},\"len\":{}",
                    sid,
                    data_total
                );
                trace_ev!(
                    self.tracer,
                    "SendData",
                    "\"sid\":{},\"len\":{}",
                    sid,
                    data_total
                );
            }
            if finish {
                trace_ev!(self.tracer, "AppQueueEndStream", "\"sid\":{}", sid);
                trace_ev!(self.tracer, "ClientSendEndStream", "\"sid\":{}", sid);
            }
            return call_id;
        }

        // General fallback (large payload or tight flow-control window).
        let mut st = Stream::new(sid, call_id);
        st.set_sent_init_md(true);
        if self.fast_acked_init_win == 0 {
            st.set_in_dirty_queue(true);
            self.push_dirty_stream(sid);
        }
        self.streams.insert(sid, st);
        self.record_client_sid(call_id, sid);
        encode_headers_slices(
            &mut self.outbuf,
            sid,
            init_slices,
            init_total,
            false,
            self.settings.peer.max_frame_size,
        );
        self.outbuf_state_flags |= OUTBUF_STATE_HAS_PING_RESET;
        trace_ev!(self.tracer, "SendInitHeaders", "\"sid\":{}", sid);
        if data_total > 0 {
            self.send_data_slices_on_stream(sid, data_slices, data_total, !finish);
        }
        if finish {
            self.client_finish_sends_opt(call_id, true);
        } else if data_total == 0 {
            self.flush_all();
        }
        call_id
    }

    pub fn client_can_provide_init_headers_now(&mut self, call_id: u32) -> bool {
        if self.role != Role::Client || self.is_closed() {
            return false;
        }
        let Some(sid) = self.resolve_client_sid(call_id) else {
            return false;
        };
        let Some(st) = self.streams.get(&sid) else {
            return false;
        };
        if st.write_closed() || st.sent_init_md() {
            return false;
        }
        self.first_pending_init_hdr_sid() == Some(sid)
    }

    pub fn client_provide_init_headers_slices(
        &mut self,
        call_id: u32,
        slices: &[&[u8]],
        total_len: usize,
    ) -> bool {
        if self.role != Role::Client || self.is_closed() {
            return false;
        }
        let Some(sid) = self.resolve_client_sid(call_id) else {
            return false;
        };
        let Some(st) = self.streams.get(&sid) else {
            return false;
        };
        if st.write_closed() || st.sent_init_md() {
            return false;
        }
        // RFC 9113 §5.1.1 (TLC bug #4): ensure no active lower sid has !sent_init_md.
        if self.first_pending_init_hdr_sid() != Some(sid) {
            return false;
        }
        self.pending_init_hdr_sids.pop_front();
        self.recompute_fast_unary_flags();
        self.flush_settings();
        if self.settings.pending_acks > 0 {
            self.flush_settings_acks();
        }
        let max_frame = self.settings.peer.max_frame_size;
        encode_headers_slices(&mut self.outbuf, sid, slices, total_len, false, max_frame);
        self.outbuf_state_flags |= OUTBUF_STATE_HAS_PING_RESET;
        let Some(st) = self.streams.get_mut(&sid) else {
            return false;
        };
        st.set_sent_init_md(true);
        st.set_requested_init_headers(false);
        trace_ev!(self.tracer, "SendInitHeaders", "\"sid\":{}", sid);
        self.mark_stream_dirty(sid);
        self.flush_all();
        true
    }

    pub fn client_provide_init_headers(&mut self, call_id: u32, hpack_block: &[u8]) -> bool {
        self.client_provide_init_headers_slices(call_id, &[hpack_block], hpack_block.len())
    }


    #[inline]
    pub fn client_send_stream_msg_fast(
        &mut self,
        call_id: u32,
        lpm_flags: u8,
        payload: &[u8],
    ) -> bool {
        debug_assert_eq!(self.fast_unary_flags, self.compute_fast_unary_flags());
        if (self.fast_unary_flags & FAST_CLIENT_SEND_OK) == 0 || call_id == 0 {
            return false;
        }
        let sid = if (self.call_to_sid_flags & CALL_TO_SID_NONEMPTY) == 0 {
            self.canonical_client_sid(call_id)
        } else {
            let Some(s) = self.resolve_client_sid(call_id) else {
                return false;
            };
            s
        };
        self.send_stream_msg_fast_with_sid(sid, call_id, lpm_flags, payload)
    }


    #[inline]
    pub fn client_send_stream_msg_zc<F>(
        &mut self,
        call_id: u32,
        lpm_flags: u8,
        payload_len: usize,
        emit: F,
    ) -> bool
    where
        F: FnMut(Option<ZcEmitHeader<'_>>, usize, usize),
    {
        debug_assert_eq!(self.fast_unary_flags, self.compute_fast_unary_flags());
        if (self.fast_unary_flags & FAST_CLIENT_SEND_OK) == 0 || call_id == 0 {
            return false;
        }
        let sid = if (self.call_to_sid_flags & CALL_TO_SID_NONEMPTY) == 0 {
            self.canonical_client_sid(call_id)
        } else {
            let Some(s) = self.resolve_client_sid(call_id) else {
                return false;
            };
            s
        };
        self.send_stream_msg_zc_with_sid(sid, call_id, lpm_flags, payload_len, emit)
    }


    pub fn client_send_data_slices(
        &mut self,
        call_id: u32,
        slices: &[&[u8]],
        total_len: usize,
        flush: bool,
    ) {
        if self.role != Role::Client || self.is_closed() || total_len == 0 {
            return;
        }
        if let Some(sid) = self.resolve_client_sid(call_id) {
            self.send_data_slices_on_stream(sid, slices, total_len, flush);
        } else if self.queued_calls.contains(&call_id) {
            let entry = self.queued_call_data.entry(call_id).or_default();
            for s in slices {
                let _ = std::io::Write::write_all(entry, s);
            }
        }
    }

    pub fn client_send_data(&mut self, call_id: u32, data: &[u8]) {
        self.client_send_data_slices(call_id, &[data], data.len(), true);
    }

    pub fn client_send_data_slices_opt(
        &mut self,
        call_id: u32,
        slices: &[&[u8]],
        total_len: usize,
        end_stream: bool,
        flush: bool,
    ) {
        if end_stream {
            self.client_send_slices_and_finish(call_id, slices, total_len);
            if flush {
                self.flush_all();
            }
        } else {
            self.client_send_data_slices(call_id, slices, total_len, flush);
        }
    }

    pub fn client_send_slices_and_finish(
        &mut self,
        call_id: u32,
        slices: &[&[u8]],
        total_len: usize,
    ) {
        if self.role != Role::Client || self.is_closed() {
            return;
        }
        if total_len == 0 {
            self.client_finish_sends_opt(call_id, false);
            return;
        }
        if let Some(sid) = self.resolve_client_sid(call_id) {
            let can_fast = self.settings.sent_initial() && self.settings.pending_acks == 0;
            let peer_init_win = self.settings.peer.initial_window_size;
            let max_frame = self.settings.peer.max_frame_size as usize;
            if can_fast
                && total_len <= max_frame
                && (total_len as i64) <= self.conn_fc.send_win
            {
                let mut fast_done = false;
                let mut completed_err: Option<bool> = None;
                if let Some(st) = self.streams.get_mut(&sid) {
                    if !st.write_closed()
                        && !st.want_send_trail_md()
                        && st.sent_init_md()
                        && st.send_buf_is_empty()
                        && (total_len as i64) <= st.fc.send_window(peer_init_win)
                    {
                        let need = FRAME_HEADER_LEN + total_len;
                        self.outbuf.reserve(need);
                        unsafe {
                            let old_len = self.outbuf.len();
                            let mut p = self.outbuf.as_mut_ptr().add(old_len);
                            p = write_header_ptr(p, total_len, FRAME_DATA, FLAG_END_STREAM, sid);
                            self.outbuf_state_flags |= OUTBUF_STATE_HAS_PING_RESET;
                            for s in slices {
                                p = write_slice_ptr(p, s);
                            }
                            debug_assert_eq!(
                                p.offset_from(self.outbuf.as_mut_ptr().add(old_len)) as usize,
                                need
                            );
                            self.outbuf.set_len(old_len + need);
                        }
                        self.conn_fc.on_send_data(total_len);
                        st.fc.on_send_data(total_len);
                        st.set_sent_trail_md(true);
                        st.set_eos_sent(true);
                        st.mark_closed(false, true, false);
                        trace_ev!(self.tracer, "AppQueueData", "\"sid\":{},\"len\":{}", sid, total_len);
                        trace_ev!(self.tracer, "SendData", "\"sid\":{},\"len\":{}", sid, total_len);
                        trace_ev!(self.tracer, "AppQueueEndStream", "\"sid\":{}", sid);
                        trace_ev!(self.tracer, "ClientSendEndStream", "\"sid\":{}", sid);
                        if st.is_fully_closed() {
                            completed_err = Some(st.error());
                        }
                        fast_done = true;
                    }
                }
                if fast_done {
                    if let Some(is_err) = completed_err {
                        self.remove_stream(sid);
                        self.forget_client_sid(call_id);
                        self.push_effect(Effect::StreamClosed {
                            id: call_id,
                            error_code: if is_err {
                                ErrorCode::InternalError as u32
                            } else {
                                ErrorCode::NoError as u32
                            },
                            is_error: is_err,
                            unseen: false,
                            not_sent_on_wire: false,
                        });
                        if !self.queued_calls.is_empty() {
                            self.admit_queued_calls();
                        }
                        self.maybe_close_after_final_goaway();
                    }
                    return;
                }
            }
            self.send_data_slices_on_stream(sid, slices, total_len, false);
            self.client_finish_sends_opt(call_id, false);
        } else if self.queued_calls.contains(&call_id) {
            let entry = self.queued_call_data.entry(call_id).or_default();
            for s in slices {
                let _ = std::io::Write::write_all(entry, s);
            }
            self.queued_call_finish.insert(call_id);
        }
    }

    pub fn client_finish_sends_opt(&mut self, call_id: u32, flush: bool) {
        if self.role != Role::Client || self.is_closed() {
            return;
        }
        if let Some(sid) = self.resolve_client_sid(call_id) {
            let can_emit_now = self.settings.sent_initial() && self.settings.pending_acks == 0;
            let mut need_dirty = false;
            let mut completed_err: Option<bool> = None;
            if let Some(st) = self.streams.get_mut(&sid) {
                if !st.write_closed() && !st.want_send_trail_md() {
                    trace_ev!(self.tracer, "AppQueueEndStream", "\"sid\":{}", sid);
                    if can_emit_now && st.sent_init_md() && st.send_buf_is_empty() {
                        encode_data(&mut self.outbuf, sid, &[], true);
                        self.outbuf_state_flags |= OUTBUF_STATE_HAS_PING_RESET;
                        st.set_sent_trail_md(true);
                        st.set_eos_sent(true);
                        st.mark_closed(false, true, false);
                        trace_ev!(self.tracer, "ClientSendEndStream", "\"sid\":{}", sid);
                        if st.is_fully_closed() {
                            completed_err = Some(st.error());
                        }
                    } else {
                        st.set_want_send_trail_md(true);
                        need_dirty = true;
                    }
                }
            }
            if let Some(is_err) = completed_err {
                self.remove_stream(sid);
                self.forget_client_sid(call_id);
                self.push_effect(Effect::StreamClosed {
                    id: call_id,
                    error_code: if is_err {
                        ErrorCode::InternalError as u32
                    } else {
                        ErrorCode::NoError as u32
                    },
                    is_error: is_err,
                    unseen: false,
                    not_sent_on_wire: false,
                });
                if !self.queued_calls.is_empty() {
                    self.admit_queued_calls();
                }
                self.maybe_close_after_final_goaway();
            }
            if need_dirty {
                self.mark_stream_dirty(sid);
                if flush {
                    self.flush_all();
                }
            } else if flush && self.has_pending_flush_work() {
                self.flush_all();
            }
        } else if self.queued_calls.contains(&call_id) {
            self.queued_call_finish.insert(call_id);
        }
    }

    pub fn client_finish_sends(&mut self, call_id: u32) {
        self.client_finish_sends_opt(call_id, true);
    }


    pub fn client_cancel(&mut self, call_id: u32) {
        self.client_cancel_with_code(call_id, ErrorCode::Cancel as u32);
    }

    pub fn client_cancel_with_code(&mut self, call_id: u32, error_code: u32) {
        if self.role != Role::Client {
            return;
        }
        if self.queued_calls.remove_first_eq(&call_id) {
            self.recompute_fast_unary_flags();
            self.queued_call_data.remove(&call_id);
            self.queued_call_finish.remove(&call_id);
            if self.streams.is_empty() && self.queued_calls.is_empty() {
                self.resync_canonical_sid_offset();
            } else {
                self.call_to_sid_flags |= CALL_TO_SID_NEEDS_RESYNC;
            }
            trace_ev!(self.tracer, "ClientCancelQueuedCall", "\"callId\":{}", call_id);
            self.push_effect(Effect::StreamClosed {
                id: call_id,
                error_code,
                is_error: true,
                unseen: true,
                not_sent_on_wire: true,
            });
            return;
        }
        if let Some(sid) = self.take_client_sid(call_id) {
            if let Some(st) = self.remove_stream(sid) {
                // RFC 9113 §6.4: never send RST_STREAM for an idle stream (!sent_init_md).
                if st.sent_init_md() && !self.is_closed() {
                    self.push_pending_rst((sid, error_code));
                }
                trace_ev!(self.tracer, "ClientCancelStream", "\"sid\":{}", sid);
                self.push_effect(Effect::StreamClosed {
                    id: call_id,
                    error_code,
                    is_error: true,
                    unseen: false,
                    not_sent_on_wire: false,
                });
                self.admit_queued_calls();
                self.maybe_close_after_final_goaway();
                self.flush_all();
            }
        }
    }

    pub fn client_consumed(&mut self, call_id: u32, len: u32) {
        if self.role != Role::Client || len == 0 {
            return;
        }
        if let Some(sid) = self.resolve_client_sid(call_id) {
            let mut released = 0u32;
            if let Some(st) = self.streams.get_mut(&sid) {
                let actual = (len as u32).min(st.buffered_recv_bytes);
                st.buffered_recv_bytes -= actual;
                released = actual;
                trace_ev!(self.tracer, "AppDrainData", "\"sid\":{},\"len\":{}", sid, len);
                if !st.in_dirty_queue() {
                    st.set_in_dirty_queue(true);
                    self.push_dirty_stream(sid);
                }
            }
            self.release_conn_recv_buf(released);
            self.flush_all();
        }
    }

    // -----------------------------------------------------------------------
    // Server Stream API
    // -----------------------------------------------------------------------

}
