// Copyright 2026 gRPC authors.
// Licensed under the Apache License, Version 2.0.

//! Server-side HTTP/2 stream lifecycle: unary fast/ZC responses, streaming
//! sends, trailers, cancellation, and consumption.

use crate::frame::{
    encode_headers, encode_headers_slices, encode_rst_stream, write_header_be_ptr,
    write_header_ptr, write_slice_ptr,
};
use crate::trace_ev;
use crate::types::{
    Effect, ErrorCode, FLAG_END_HEADERS, FLAG_END_STREAM, FRAME_DATA, FRAME_HEADER_LEN,
    FRAME_HEADERS, FRAME_RST_STREAM, Role,
};

use super::{
    FAST_SERVER_SEND_OK, FAST_SERVER_UNARY_OK, GRPC_SLICE_INLINED_SIZE,
    OUTBUF_STATE_HAS_PING_RESET, STREAM_WRITE_QUANTUM, TransportCore, ZcEmitHeader,
};

impl TransportCore {
    pub fn server_send_buffered(&self, sid: u32) -> usize {
        self.streams.get(&sid).map_or(0, |st| st.send_buf_len())
    }


    #[inline]
    pub fn server_send_stream_msg_fast(&mut self, sid: u32, lpm_flags: u8, payload: &[u8]) -> bool {
        debug_assert_eq!(self.fast_unary_flags, self.compute_fast_unary_flags());
        if (self.fast_unary_flags & FAST_SERVER_SEND_OK) == 0 {
            return false;
        }
        self.send_stream_msg_fast_with_sid(sid, 0, lpm_flags, payload)
    }


    #[inline]
    pub fn server_send_stream_msg_zc<F>(
        &mut self,
        sid: u32,
        lpm_flags: u8,
        payload_len: usize,
        emit: F,
    ) -> bool
    where
        F: FnMut(Option<ZcEmitHeader<'_>>, usize, usize),
    {
        debug_assert_eq!(self.fast_unary_flags, self.compute_fast_unary_flags());
        if (self.fast_unary_flags & FAST_SERVER_SEND_OK) == 0 {
            return false;
        }
        self.send_stream_msg_zc_with_sid(sid, 0, lpm_flags, payload_len, emit)
    }


    pub fn server_can_send_init_headers_now(&self, sid: u32) -> bool {
        if self.role != Role::Server || self.is_closed() {
            return false;
        }
        self.streams
            .get(&sid)
            .is_some_and(|st| !st.write_closed() && !st.sent_init_md())
    }

    pub fn server_send_init_headers_slices(
        &mut self,
        sid: u32,
        slices: &[&[u8]],
        total_len: usize,
        flush: bool,
    ) -> bool {
        if self.role != Role::Server || self.is_closed() {
            return false;
        }
        let need_dirty = {
            let Some(st) = self.streams.get_mut(&sid) else {
                return false;
            };
            if st.write_closed() || st.sent_init_md() {
                return false;
            }
            st.set_sent_init_md(true);
            !st.send_buf_is_empty() || st.want_send_trail_md()
        };
        self.flush_settings();
        if self.settings.pending_acks > 0 {
            self.flush_settings_acks();
        }
        let max_frame = self.settings.peer.max_frame_size;
        encode_headers_slices(&mut self.outbuf, sid, slices, total_len, false, max_frame);
        self.outbuf_state_flags |= OUTBUF_STATE_HAS_PING_RESET;
        trace_ev!(self.tracer, "SendInitHeaders", "\"sid\":{}", sid);
        if need_dirty {
            self.mark_stream_dirty(sid);
        }
        if flush {
            self.flush_all();
        }
        true
    }

    pub fn server_send_init_headers(&mut self, sid: u32, hpack_block: &[u8]) {
        let _ = self.server_send_init_headers_slices(sid, &[hpack_block], hpack_block.len(), true);
    }

    /// Fused single-FFI server unary response: removes the stream from
    /// `StreamTable` and writes initial HEADERS, response DATA, trailing
    /// HEADERS(END_STREAM), and optional early-close RST_STREAM(NoError) in
    /// one `outbuf.reserve` without touching `dirty_streams`.
    /// Returns `false` without mutating state if flow control, frame size, or
    /// stream state requires the multi-step fallback path.
    /// Direct straight-line server unary response taking `(lpm_flags, payload)`
    /// directly so the 9-byte DATA header and 5-byte LPM header are written
    /// inline without C++ `FillLpmHeader` or slice-of-slices loops.
    #[inline]
    pub fn server_send_unary_fast(
        &mut self,
        sid: u32,
        init: &[u8],
        lpm_flags: u8,
        payload: &[u8],
        trail: &[u8],
        ok_status: bool,
    ) -> bool {
        debug_assert_eq!(self.fast_unary_flags, self.compute_fast_unary_flags());
        if (self.fast_unary_flags & FAST_SERVER_UNARY_OK) == 0 {
            return false;
        }
        let init_len = init.len();
        let Some(data_total) = payload.len().checked_add(5) else {
            return false;
        };
        let trail_len = trail.len();
        let peer_init_win = self.fast_peer_init_win;
        let max_frame = self.fast_peer_max_frame as usize;
        if init_len.max(data_total).max(trail_len) > max_frame
            || (data_total as i64) > self.conn_fc.send_win
        {
            return false;
        }
        let Some((need_rst, recv_buf)) = self.streams.remove_if_map(sid, |st| {
            if !st.write_closed()
                && !st.sent_init_md()
                && st.send_buf_is_empty()
                && (data_total as i64) <= st.fc.send_window(peer_init_win)
            {
                Some((!st.read_closed(), st.buffered_recv_bytes))
            } else {
                None
            }
        }) else {
            return false;
        };
        self.release_conn_recv_buf(recv_buf);
        let need = FRAME_HEADER_LEN
            + init_len
            + FRAME_HEADER_LEN
            + data_total
            + FRAME_HEADER_LEN
            + trail_len
            + if need_rst { FRAME_HEADER_LEN + 4 } else { 0 };
        self.outbuf.reserve(need);
        unsafe {
            let old_len = self.outbuf.len();
            let mut p = self.outbuf.as_mut_ptr().add(old_len);
            let sid_be = (sid & 0x7fff_ffff).to_be();
            p = write_header_be_ptr(p, init_len, FRAME_HEADERS, FLAG_END_HEADERS, sid_be);
            p = write_slice_ptr(p, init);
            p = write_header_be_ptr(p, data_total, FRAME_DATA, 0, sid_be);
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
            p = write_header_be_ptr(
                p,
                trail_len,
                FRAME_HEADERS,
                FLAG_END_HEADERS | FLAG_END_STREAM,
                sid_be,
            );
            p = write_slice_ptr(p, trail);
            if need_rst {
                p = write_header_be_ptr(p, 4, FRAME_RST_STREAM, 0, sid_be);
                std::ptr::write_unaligned(p as *mut u32, (ErrorCode::NoError as u32).to_be());
                p = p.add(4);
            }
            debug_assert_eq!(
                p.offset_from(self.outbuf.as_mut_ptr().add(old_len)) as usize,
                need
            );
            self.outbuf.set_len(old_len + need);
        }
        self.conn_fc.on_send_data(data_total);
        self.note_server_stream_completed();
        if self.tracer.enabled() {
            self.trace_server_send_unary(sid, data_total, ok_status, need_rst);
        }
        true
    }

    #[inline]
    pub fn server_can_send_unary_zc(&self, sid: u32, payload_len: usize) -> u32 {
        if (self.fast_unary_flags & FAST_SERVER_UNARY_OK) == 0 || payload_len > u32::MAX as usize {
            return 0;
        }
        let Some(data_total) = payload_len.checked_add(5) else {
            return 0;
        };
        let max_frame = self.fast_peer_max_frame;
        if max_frame < 5 || (data_total as i64) > self.conn_fc.send_win {
            return 0;
        }
        let peer_init_win = self.fast_peer_init_win;
        if self.streams.get(&sid).is_some_and(|st| {
            !st.write_closed()
                && !st.sent_init_md()
                && st.send_buf_is_empty()
                && (data_total as i64) <= st.fc.send_window(peer_init_win)
        }) {
            max_frame
        } else {
            0
        }
    }

    #[inline]
    #[allow(clippy::too_many_arguments)]
    pub fn server_send_unary_zc<F>(
        &mut self,
        sid: u32,
        init: &[u8],
        lpm_flags: u8,
        payload_len: usize,
        trail: &[u8],
        ok_status: bool,
        mut emit: F,
    ) -> bool
    where
        F: FnMut(Option<ZcEmitHeader<'_>>, usize, usize),
    {
        debug_assert_eq!(self.fast_unary_flags, self.compute_fast_unary_flags());
        if (self.fast_unary_flags & FAST_SERVER_UNARY_OK) == 0 || payload_len > u32::MAX as usize {
            return false;
        }
        let Some(data_total) = payload_len.checked_add(5) else {
            return false;
        };
        let init_len = init.len();
        let trail_len = trail.len();
        let peer_init_win = self.fast_peer_init_win;
        let max_frame = self.fast_peer_max_frame as usize;
        if max_frame < 5 || (data_total as i64) > self.conn_fc.send_win {
            return false;
        }
        let Some((need_rst, recv_buf)) = self.streams.remove_if_map(sid, |st| {
            if !st.write_closed()
                && !st.sent_init_md()
                && st.send_buf_is_empty()
                && (data_total as i64) <= st.fc.send_window(peer_init_win)
            {
                Some((!st.read_closed(), st.buffered_recv_bytes))
            } else {
                None
            }
        }) else {
            return false;
        };
        self.release_conn_recv_buf(recv_buf);
        let sid_be = (sid & 0x7fff_ffff).to_be();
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
                        p = write_header_be_ptr(p, take, FRAME_DATA, 0, sid_be);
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
                        p = write_header_be_ptr(p, take, FRAME_DATA, 0, sid_be);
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
                let mut hdr9 = [0u8; FRAME_HEADER_LEN];
                unsafe {
                    write_header_be_ptr(hdr9.as_mut_ptr(), take, FRAME_DATA, 0, sid_be);
                }
                emit(Some(ZcEmitHeader::Inline(&hdr9)), payload_off, take);
                payload_off += take;
            }
            rem -= take;
        }
        debug_assert_eq!(payload_off, payload_len);
        let tail_need =
            FRAME_HEADER_LEN + trail_len + if need_rst { FRAME_HEADER_LEN + 4 } else { 0 };
        if trail_len <= max_frame && tail_need <= GRPC_SLICE_INLINED_SIZE && self.output_len() == 0
        {
            let mut tail_buf = [0u8; GRPC_SLICE_INLINED_SIZE];
            unsafe {
                let mut p = tail_buf.as_mut_ptr();
                p = write_header_be_ptr(
                    p,
                    trail_len,
                    FRAME_HEADERS,
                    FLAG_END_HEADERS | FLAG_END_STREAM,
                    sid_be,
                );
                p = write_slice_ptr(p, trail);
                if need_rst {
                    p = write_header_be_ptr(p, 4, FRAME_RST_STREAM, 0, sid_be);
                    std::ptr::write_unaligned(p as *mut u32, (ErrorCode::NoError as u32).to_be());
                    p = p.add(4);
                }
                debug_assert_eq!(p.offset_from(tail_buf.as_ptr()) as usize, tail_need);
            }
            emit(Some(ZcEmitHeader::Inline(&tail_buf[..tail_need])), payload_len, 0);
        } else if trail_len <= max_frame {
            self.outbuf.reserve(tail_need);
            unsafe {
                let old_len = self.outbuf.len();
                let mut p = self.outbuf.as_mut_ptr().add(old_len);
                p = write_header_be_ptr(
                    p,
                    trail_len,
                    FRAME_HEADERS,
                    FLAG_END_HEADERS | FLAG_END_STREAM,
                    sid_be,
                );
                p = write_slice_ptr(p, trail);
                if need_rst {
                    p = write_header_be_ptr(p, 4, FRAME_RST_STREAM, 0, sid_be);
                    std::ptr::write_unaligned(p as *mut u32, (ErrorCode::NoError as u32).to_be());
                    p = p.add(4);
                }
                debug_assert_eq!(
                    p.offset_from(self.outbuf.as_mut_ptr().add(old_len)) as usize,
                    tail_need
                );
                self.outbuf.set_len(old_len + tail_need);
            }
            let tail = self.take_output_raw().map(|(b, l)| ZcEmitHeader::Owned(b, l));
            emit(tail, payload_len, 0);
        } else {
            encode_headers(&mut self.outbuf, sid, trail, true, max_frame as u32);
            if need_rst {
                encode_rst_stream(&mut self.outbuf, sid, ErrorCode::NoError as u32);
            }
            let tail = self.take_output_raw().map(|(b, l)| ZcEmitHeader::Owned(b, l));
            emit(tail, payload_len, 0);
        }
        self.conn_fc.on_send_data(data_total);
        self.note_server_stream_completed();
        if self.tracer.enabled() {
            self.trace_server_send_unary(sid, data_total, ok_status, need_rst);
        }
        true
    }

    #[cold]
    #[inline(never)]
    pub(super) fn trace_server_send_unary(
        &mut self,
        sid: u32,
        data_total: usize,
        ok_status: bool,
        need_rst: bool,
    ) {
        trace_ev!(self.tracer, "SendInitHeaders", "\"sid\":{}", sid);
        trace_ev!(self.tracer, "AppQueueData", "\"sid\":{},\"len\":{}", sid, data_total);
        trace_ev!(self.tracer, "SendData", "\"sid\":{},\"len\":{}", sid, data_total);
        trace_ev!(self.tracer, "AppQueueTrailers", "\"sid\":{}", sid);
        trace_ev!(
            self.tracer,
            "ServerSendTrailers",
            "\"sid\":{},\"ok\":{},\"trailersOnly\":false",
            sid,
            ok_status
        );
        if need_rst {
            trace_ev!(
                self.tracer,
                "SendRstStream",
                "\"sid\":{},\"code\":{}",
                sid,
                ErrorCode::NoError as u32
            );
        }
    }

    #[inline]
    pub fn server_send_unary_response_slices(
        &mut self,
        sid: u32,
        init_slices: &[&[u8]],
        init_total: usize,
        data_slices: &[&[u8]],
        data_total: usize,
        trail_slices: &[&[u8]],
        trail_total: usize,
        ok_status: bool,
    ) -> bool {
        if self.role != Role::Server
            || self.is_closed()
            || !self.settings.sent_initial()
            || self.settings.pending_acks != 0
        {
            return false;
        }
        let peer_init_win = self.settings.peer.initial_window_size;
        let max_frame = self.settings.peer.max_frame_size as usize;
        if init_total > max_frame
            || data_total > max_frame
            || trail_total > max_frame
            || (data_total as i64) > self.conn_fc.send_win
        {
            return false;
        }
        let Some((need_rst, recv_buf)) = self.streams.remove_if_map(sid, |st| {
            if !st.write_closed()
                && !st.sent_init_md()
                && st.send_buf_is_empty()
                && (data_total as i64) <= st.fc.send_window(peer_init_win)
            {
                Some((!st.read_closed(), st.buffered_recv_bytes))
            } else {
                None
            }
        }) else {
            return false;
        };
        self.release_conn_recv_buf(recv_buf);
        self.flush_settings();
        let need = FRAME_HEADER_LEN
            + init_total
            + if data_total > 0 {
                FRAME_HEADER_LEN + data_total
            } else {
                0
            }
            + FRAME_HEADER_LEN
            + trail_total
            + if need_rst { FRAME_HEADER_LEN + 4 } else { 0 };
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
                p = write_header_ptr(p, data_total, FRAME_DATA, 0, sid);
                for s in data_slices {
                    p = write_slice_ptr(p, s);
                }
            }
            p = write_header_ptr(
                p,
                trail_total,
                FRAME_HEADERS,
                FLAG_END_HEADERS | FLAG_END_STREAM,
                sid,
            );
            for s in trail_slices {
                p = write_slice_ptr(p, s);
            }
            if need_rst {
                p = write_header_ptr(p, 4, FRAME_RST_STREAM, 0, sid);
                let code_bytes = (ErrorCode::NoError as u32).to_be_bytes();
                p = write_slice_ptr(p, &code_bytes);
            }
            debug_assert_eq!(p.offset_from(self.outbuf.as_mut_ptr().add(old_len)) as usize, need);
            self.outbuf.set_len(old_len + need);
        }
        if data_total > 0 {
            self.conn_fc.on_send_data(data_total);
        }
        self.note_server_stream_completed();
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
        trace_ev!(self.tracer, "AppQueueEndStream", "\"sid\":{}", sid);
        trace_ev!(
            self.tracer,
            "ServerSendTrailers",
            "\"sid\":{},\"ok\":{}",
            sid,
            ok_status
        );
        self.maybe_close_after_final_goaway();
        true
    }

    pub fn server_send_data_slices(
        &mut self,
        sid: u32,
        slices: &[&[u8]],
        total_len: usize,
        flush: bool,
    ) {
        if self.role != Role::Server || self.is_closed() || total_len == 0 {
            return;
        }
        self.send_data_slices_on_stream(sid, slices, total_len, flush);
    }

    pub fn server_send_data(&mut self, sid: u32, data: &[u8]) {
        self.server_send_data_slices(sid, &[data], data.len(), true);
    }

    #[inline]
    pub fn server_can_send_trailers_now(&self, sid: u32) -> bool {
        if self.role != Role::Server || self.is_closed() {
            return false;
        }
        self.streams
            .get(&sid)
            .is_some_and(|st| !st.write_closed() && st.send_buf_is_empty())
    }

    /// Fast path (#12): emit `AppQueueEndStream` + `HEADERS(END_STREAM)` in one
    /// call when `send_buf` is already empty, skipping `NeedServerTrailers`.
    pub fn server_send_trailers_slices(
        &mut self,
        sid: u32,
        slices: &[&[u8]],
        total_len: usize,
        ok_status: bool,
        trailers_only: bool,
        flush: bool,
    ) -> bool {
        if self.role != Role::Server || self.is_closed() {
            return false;
        }
        let Some(st) = self
            .streams
            .remove_if(sid, |st| !st.write_closed() && st.send_buf_is_empty())
        else {
            return false;
        };
        self.release_conn_recv_buf(st.buffered_recv_bytes);
        let sent_init = st.sent_init_md();
        trace_ev!(self.tracer, "AppQueueEndStream", "\"sid\":{}", sid);
        let is_to = (trailers_only && !sent_init) || !sent_init;
        self.emit_server_trailers_slices_removed(
            sid,
            st.read_closed(),
            slices,
            total_len,
            ok_status,
            is_to,
        );
        if flush {
            self.flush_all();
        }
        true
    }

    pub fn server_queue_trailers(&mut self, sid: u32, trailers_only: bool) {
        if self.role != Role::Server || self.is_closed() {
            return;
        }
        let mut changed = false;
        if let Some(st) = self.streams.get_mut(&sid) {
            if !st.write_closed() && !st.want_send_trail_md() {
                st.set_want_send_trail_md(true);
                st.set_pending_trailers_only(trailers_only && !st.sent_init_md() && st.send_buf_is_empty());
                trace_ev!(self.tracer, "AppQueueEndStream", "\"sid\":{}", sid);
                changed = true;
            }
        }
        if changed {
            self.mark_stream_dirty(sid);
            self.flush_all();
        }
    }

    pub fn server_provide_trailers(
        &mut self,
        sid: u32,
        hpack_block: &[u8],
        ok_status: bool,
        trailers_only: bool,
    ) {
        if self.role != Role::Server || self.is_closed() {
            return;
        }
        let Some(st) = self.streams.get_mut(&sid) else {
            return;
        };
        if st.write_closed() {
            return;
        }
        let sent_init = st.sent_init_md();
        let _is_to = trailers_only && !sent_init && st.send_buf_is_empty();
        if !st.send_buf_is_empty() {
            st.set_want_send_trail_md(true);
            st.set_pending_trailers(hpack_block.to_vec(), ok_status);
            if !st.in_dirty_queue() {
                st.set_in_dirty_queue(true);
                self.push_dirty_stream(sid);
            }
            self.flush_all();
            return;
        }
        self.emit_server_trailers_now(sid, hpack_block, ok_status, !sent_init);
    }

    pub fn server_can_cancel_with_trailers(&self, sid: u32) -> bool {
        self.role == Role::Server
            && !self.is_closed()
            && self.streams.get(&sid).is_some_and(|st| !st.write_closed())
    }


    pub fn server_cancel(&mut self, sid: u32, hpack_block: &[u8]) -> bool {
        self.server_cancel_with_code(sid, hpack_block, ErrorCode::Cancel as u32)
    }

    pub fn server_cancel_with_code(
        &mut self,
        sid: u32,
        hpack_block: &[u8],
        error_code: u32,
    ) -> bool {
        if self.role != Role::Server {
            return false;
        }
        let Some(st) = self.remove_stream(sid) else {
            return false;
        };
        let is_to = !st.sent_init_md();
        let read_closed = st.read_closed();
        let write_closed = st.write_closed();
        let mut emitted_headers = false;
        if !self.is_closed() && !hpack_block.is_empty() && !write_closed {
            self.flush_settings();
            let max_frame = self.settings.peer.max_frame_size;
            encode_headers(&mut self.outbuf, sid, hpack_block, true, max_frame);
            self.outbuf_state_flags |= OUTBUF_STATE_HAS_PING_RESET;
            if !read_closed {
                encode_rst_stream(&mut self.outbuf, sid, ErrorCode::NoError as u32);
            }
            self.urgent_control_out = true;
            emitted_headers = true;
        } else if !self.is_closed() {
            self.push_pending_rst((sid, error_code));
        }
        trace_ev!(
            self.tracer,
            "ServerCancelStream",
            "\"sid\":{},\"trailersOnly\":{}",
            sid,
            is_to
        );
        self.push_effect(Effect::StreamClosed {
            id: sid,
            error_code,
            is_error: true,
            unseen: false,
            not_sent_on_wire: false,
        });
        self.maybe_close_after_final_goaway();
        self.flush_all();
        emitted_headers
    }

    pub fn server_consumed(&mut self, sid: u32, len: u32) {
        if self.role != Role::Server || len == 0 {
            return;
        }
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


    pub(super) fn emit_server_trailers_now(&mut self, sid: u32, block: &[u8], ok_status: bool, is_to: bool) {
        let Some(st) = self.remove_stream(sid) else {
            return;
        };
        self.emit_server_trailers_slices_removed(
            sid,
            st.read_closed(),
            &[block],
            block.len(),
            ok_status,
            is_to,
        );
    }

    pub(super) fn emit_server_trailers_slices_removed(
        &mut self,
        sid: u32,
        read_closed: bool,
        slices: &[&[u8]],
        total_len: usize,
        ok_status: bool,
        is_to: bool,
    ) {
        self.flush_settings();
        if is_to && self.settings.pending_acks > 0 {
            self.flush_settings_acks();
        }
        let max_frame = self.settings.peer.max_frame_size;
        encode_headers_slices(&mut self.outbuf, sid, slices, total_len, true, max_frame);
        self.outbuf_state_flags |= OUTBUF_STATE_HAS_PING_RESET;
        if !read_closed {
            // Early server completion while client hasn't half-closed (writing.cc:654).
            encode_rst_stream(&mut self.outbuf, sid, ErrorCode::NoError as u32);
            self.urgent_control_out = true;
        }
        trace_ev!(
            self.tracer,
            if is_to {
                "ServerSendTrailersOnly"
            } else {
                "ServerSendTrailers"
            },
            "\"sid\":{},\"ok\":{}",
            sid,
            ok_status
        );
        self.note_server_stream_completed();
        self.maybe_close_after_final_goaway();
    }

}
