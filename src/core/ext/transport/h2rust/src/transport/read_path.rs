// Copyright 2026 gRPC authors.
// Licensed under the Apache License, Version 2.0.

//! Inbound HTTP/2 frame decoding, fast streaming DATA reads, unary fusion,
//! flow-control accounting, and protocol abuse defenses.

use crate::frame::{BorrowedFrame, FRAME_CB_YIELD_BIT, encode_security_frame};
use crate::stream::{ST_SERVER_UNARY_RECVD, Stream};
use crate::trace_ev;
use crate::types::{
    Effect, ErrorCode, FRAME_DATA, FRAME_HEADER_LEN, Frame, MAX_STREAM_ID, Role,
    TIMER_GRACEFUL_GOAWAY, TIMER_SETTINGS_ACK,
};

use super::{
    BorrowedEvent, FAST0_MAX_BYTES, FAST_CLIENT_RECV_OK, FAST_HAS_RAPID_RESET_STRIKES,
    FAST_READ_CLEAN, FAST_SERVER_RECV_OK, GRPC_SLICE_INLINED_SIZE, H2RustTransport,
    MAX_DEFERRED_BYTES, MAX_DEFERRED_FRAMES, MAX_EMPTY_DATA_FRAMES, MAX_PENDING_PING_ACKS,
    MAX_PENDING_SETTINGS_ACKS, MAX_RAPID_RESET_STRIKES, TransportCore,
};

impl H2RustTransport {
    pub fn on_bytes(&mut self, data: &[u8]) {
        self.feed_bytes(data);
        self.core.flush_all();
    }

    /// Feed incoming wire bytes without running `flush_all()`. Call `flush()`
    /// once after feeding all slices in a read batch.
    pub fn feed_bytes(&mut self, data: &[u8]) {
        if self.core.is_closed() {
            return;
        }
        let core = &mut self.core;
        let res = self.decoder.feed_cb_with_max_frame(data, |bf| {
            if core.is_closed() {
                return 0;
            }
            if core.role == Role::Server
                && !core.server_ready
                && matches!(bf, BorrowedFrame::Headers { .. } | BorrowedFrame::Data { .. })
            {
                let frame = bf.into_owned();
                core.push_deferred_frame(frame);
                return 0;
            }
            let is_settings_ack = matches!(bf, BorrowedFrame::Settings { ack: true, .. });
            core.handle_frame(bf.into_owned());
            if is_settings_ack {
                core.decoder_max_frame_dirty = false;
                core.settings.acked.max_frame_size
            } else {
                0
            }
        });
        self.decoder
            .set_max_frame_size(self.core.settings.acked.max_frame_size);
        if let Err(code) = res {
            self.core.close_with_error(code);
        }
    }

    /// Register-hot streaming `DATA` (`<= 23 B`, `flags == 0`) fast loop:
    /// bypasses `feed_cb_impl`, the out-of-line `on_frame` closure, and 64-byte
    /// `BorrowedFrame` construction on 100% of steady-state streaming waves.
    /// Returns `(consumed_bytes, chunks_emitted)`.
    #[inline(always)]
    pub fn feed_small_data_fast<F>(&mut self, data: &[u8], cap: usize, mut push_chunk: F) -> (usize, usize)
    where
        F: FnMut(usize, *const u8, u32, u32),
    {
        if cap == 0
            || data.len() < FRAME_HEADER_LEN
            || !self.decoder.is_idle_header_ready()
            || self.core.is_closed()
            || !self.core.server_ready
            || self.core.is_first_frame
            || self.core.tracer.enabled()
        {
            return (0, 0);
        }
        let acked_init_win = self.core.fast_acked_init_win as i64;
        let is_client = self.core.role == Role::Client;
        let mut conn_recv_win = self.core.conn_fc.recv_win;
        let base_ptr = data.as_ptr();
        let total_len = data.len();
        let mut pos = 0usize;
        let mut count = 0usize;
        let mut added_buf = 0u64;
        while count < cap && total_len - pos >= FRAME_HEADER_LEN {
            unsafe {
                let hp = base_ptr.add(pos);
                let w0 = u32::from_be(std::ptr::read_unaligned(hp as *const u32));
                let flen = (w0 >> 8) as usize;
                let ftype = (w0 & 0xff) as u8;
                let flags = *hp.add(4);
                if ftype != FRAME_DATA
                    || flags != 0
                    || flen == 0
                    || flen > GRPC_SLICE_INLINED_SIZE
                {
                    break;
                }
                let frame_total = FRAME_HEADER_LEN + flen;
                if total_len - pos < frame_total {
                    break;
                }
                let sid = u32::from_be(std::ptr::read_unaligned(hp.add(5) as *const u32)) & MAX_STREAM_ID;
                let n = flen as i64;
                if sid == 0 || n > conn_recv_win {
                    break;
                }
                let Some(st) = self.core.streams.get_mut(&sid) else {
                    break;
                };
                if st.read_closed() || !st.init_md_recvd() {
                    break;
                }
                let st_win = st.fc.recv_win_delta as i64 + acked_init_win;
                if n > st_win {
                    break;
                }
                conn_recv_win -= n;
                st.fc.recv_win_delta = (st.fc.recv_win_delta as i64 - n) as i32;
                st.buffered_recv_bytes = st.buffered_recv_bytes.saturating_add(flen as u32);
                added_buf += flen as u64;
                let id = if is_client { st.call_id } else { sid };
                let payload_ptr = hp.add(FRAME_HEADER_LEN);
                push_chunk(count, payload_ptr, id, flen as u32);
                pos += frame_total;
                count += 1;
            }
        }
        self.core.conn_fc.recv_win = conn_recv_win;
        self.core.conn_buffered_recv_bytes += added_buf;
        (pos, count)
    }

    /// Ultra-lean fused H2 DATA + 5-byte LPM parser for steady-state small streaming reads.
    /// Returns:
    /// - `0`: fell back before mutating any state (caller runs full `feed_bytes_batched`).
    /// - `(1 << 63) | count`: all `data` bytes consumed cleanly with valid inline LPM (`mlen <= 18`),
    ///   zero pending effects, zero output bytes, and `conn_fc.recv_win > target/2`.
    /// - `(pos << 16) | count` (bit 63 clear): consumed prefix `[0..pos)` into `out[0..count)`;
    ///   caller delivers `0..count` and feeds `&data[pos..]` via the general path.
    #[inline]
    pub fn feed_small_stream_fast<F>(&mut self, data: &[u8], cap: usize, mut push_msg: F) -> u64
    where
        F: FnMut(usize, *const u8, u32, u16, u8, u8),
    {
        let total_len = data.len();
        let cap = cap.min(u16::MAX as usize);
        if cap == 0
            || total_len < FRAME_HEADER_LEN + 5
            || (total_len as u64) >= (1u64 << 47)
            || !self.decoder.is_idle_header_ready()
            || self.core.is_closed()
            || !self.core.server_ready
            || self.core.is_first_frame
            || self.core.tracer.enabled()
            || (self.core.fast_unary_flags & FAST_READ_CLEAN) == 0
            || self.core.output_len() != 0
            || self.core.conn_fc.recv_win <= self.core.conn_fc.target_recv_win / 2 + (total_len as i64)
        {
            return 0;
        }
        debug_assert_eq!(self.core.fast_unary_flags, self.core.compute_fast_unary_flags());
        let acked_init_win = self.core.fast_acked_init_win as i64;
        let is_client = self.core.role == Role::Client;
        let mut conn_recv_win = self.core.conn_fc.recv_win;
        let base_ptr = data.as_ptr();
        let mut pos = 0usize;
        let mut count = 0usize;
        let mut added_buf = 0u64;
        while count < cap && total_len - pos >= FRAME_HEADER_LEN + 5 {
            unsafe {
                let hp = base_ptr.add(pos);
                let w0 = u32::from_be(std::ptr::read_unaligned(hp as *const u32));
                let flen = (w0 >> 8) as usize;
                let ftype = (w0 & 0xff) as u8;
                let flags = *hp.add(4);
                if ftype != FRAME_DATA || flags != 0 || flen < 5 || flen > GRPC_SLICE_INLINED_SIZE {
                    break;
                }
                let frame_total = FRAME_HEADER_LEN + flen;
                if total_len - pos < frame_total {
                    break;
                }
                let lpm_ptr = hp.add(FRAME_HEADER_LEN);
                let lpm_cmp = *lpm_ptr;
                let lpm_len = u32::from_be(std::ptr::read_unaligned(lpm_ptr.add(1) as *const u32));
                if lpm_cmp > 1
                    || (lpm_len as usize) > FAST0_MAX_BYTES
                    || 5 + (lpm_len as usize) != flen
                {
                    break;
                }
                let sid = u32::from_be(std::ptr::read_unaligned(hp.add(5) as *const u32)) & MAX_STREAM_ID;
                if sid == 0 {
                    break;
                }
                let Some(st) = self.core.streams.get_mut(&sid) else {
                    break;
                };
                if st.read_closed() || !st.init_md_recvd() {
                    break;
                }
                let n = flen as i64;
                let st_win = st.fc.recv_win_delta as i64 + acked_init_win;
                if n > st_win {
                    break;
                }
                conn_recv_win -= n;
                st.fc.recv_win_delta = (st.fc.recv_win_delta as i64 - n) as i32;
                st.buffered_recv_bytes = st.buffered_recv_bytes.saturating_add(flen as u32);
                added_buf += flen as u64;
                let id = if is_client { st.call_id } else { sid };
                push_msg(count, lpm_ptr, id, flen as u16, lpm_len as u8, lpm_cmp);
                pos += frame_total;
                count += 1;
            }
        }
        if count == 0 {
            return 0;
        }
        self.core.conn_fc.recv_win = conn_recv_win;
        self.core.conn_buffered_recv_bytes += added_buf;
        if pos == total_len {
            (1u64 << 63) | (count as u64)
        } else {
            ((pos as u64) << 16) | (count as u64)
        }
    }

    /// Zero-copy incoming byte feeder: delivers `IncomingStream`, `RecvHeaders`,
    /// and `RecvData` directly via `sink` with borrowed slices pointing into
    /// `data` (when contiguous) or the decoder's staging buffer.
    #[inline]
    pub fn feed_bytes_cb<F>(&mut self, data: &[u8], sink: &mut F) -> usize
    where
        F: FnMut(BorrowedEvent<'_>),
    {
        if self.core.is_closed() {
            return data.len();
        }
        let core = &mut self.core;
        core.read_requests_started = 0;
        core.read_should_yield = false;
        let is_client = core.role == Role::Client;
        let res = self.decoder.feed_cb_fused(data, is_client, |bf| {
            if core.is_closed() {
                return FRAME_CB_YIELD_BIT;
            }
            if !core.server_ready && core.defer_frame_before_ready(&bf) {
                return 0;
            }
            core.handle_frame_borrowed(bf, sink)
        });
        if self.core.decoder_max_frame_dirty {
            self.core.decoder_max_frame_dirty = false;
            self.decoder
                .set_max_frame_size(self.core.settings.acked.max_frame_size);
        }
        match res {
            Ok(consumed) => consumed,
            Err(code) => {
                self.core.close_with_error(code);
                data.len()
            }
        }
    }
}


impl TransportCore {
    #[inline(always)]
    pub fn finish_read_fast_or_slow(&mut self) -> u8 {
        if (self.fast_unary_flags & FAST_READ_CLEAN) != 0
            && !self
                .conn_fc
                .needs_window_update(false, self.conn_buffered_recv_bytes)
        {
            debug_assert_eq!(self.fast_unary_flags, self.compute_fast_unary_flags());
            return 0;
        }
        self.finish_read_slow()
    }

    #[cold]
    #[inline(never)]
    pub(super) fn finish_read_slow(&mut self) -> u8 {
        self.flush_all();
        u8::from(self.has_effects())
    }


    pub(super) fn handle_frame(&mut self, frame: Frame) {
        let mut owned_effects: Vec<Effect> = Vec::new();
        let mut sink = |ev: BorrowedEvent<'_>| match ev {
            BorrowedEvent::IncomingStream {
                sid,
                end_stream,
                block,
            } => owned_effects.push(Effect::IncomingStream {
                sid,
                end_stream,
                block: block.to_vec(),
            }),
            BorrowedEvent::RecvHeaders {
                id,
                end_stream,
                is_trailers,
                trailers_only,
                discard_only,
                block,
            } => owned_effects.push(Effect::RecvHeaders {
                id,
                end_stream,
                is_trailers,
                trailers_only,
                discard_only,
                block: block.to_vec(),
            }),
            BorrowedEvent::RecvData {
                id,
                end_stream,
                payload,
                ..
            } => owned_effects.push(Effect::RecvData {
                id,
                end_stream,
                payload: payload.to_vec(),
            }),
            BorrowedEvent::AckedHeaderTableSize {
                header_table_size,
                acked_init_win,
            } => {
                owned_effects.push(Effect::AckedHeaderTableSize {
                    header_table_size,
                    acked_init_win,
                });
            }
            BorrowedEvent::UnaryRequest { .. } | BorrowedEvent::UnaryResponse { .. } => {
                // `handle_frame` only processes individual non-fused frames.
            }
        };
        match frame {
            Frame::Settings { ack: false, entries } => {
                if self.is_first_frame {
                    self.is_first_frame = false;
                }
                self.recv_settings(&entries);
            }
            Frame::Settings { ack: true, .. } => {
                self.handle_frame_borrowed(
                    BorrowedFrame::Settings {
                        ack: true,
                        entries: &[],
                    },
                    &mut sink,
                );
            }
            Frame::Ping { ack, opaque } => {
                self.handle_frame_borrowed(BorrowedFrame::Ping { ack, opaque }, &mut sink);
            }
            Frame::WindowUpdate { sid, delta } => {
                self.handle_frame_borrowed(BorrowedFrame::WindowUpdate { sid, delta }, &mut sink);
            }
            Frame::Headers {
                sid,
                end_stream,
                block,
            } => {
                self.handle_frame_borrowed(
                    BorrowedFrame::Headers {
                        sid,
                        end_stream,
                        block: &block,
                    },
                    &mut sink,
                );
            }
            Frame::Data {
                sid,
                end_stream,
                pad_bytes,
                payload,
            } => {
                self.handle_frame_borrowed(
                    BorrowedFrame::Data {
                        sid,
                        end_stream,
                        pad_bytes,
                        payload: &payload,
                    },
                    &mut sink,
                );
            }
            Frame::RstStream { sid, code } => {
                self.handle_frame_borrowed(BorrowedFrame::RstStream { sid, code }, &mut sink);
            }
            Frame::GoAway {
                last_sid,
                code,
                debug,
            } => {
                self.handle_frame_borrowed(
                    BorrowedFrame::GoAway {
                        last_sid,
                        code,
                        debug: &debug,
                    },
                    &mut sink,
                );
            }
            Frame::Security { payload } => {
                self.handle_frame_borrowed(
                    BorrowedFrame::Security { payload: &payload },
                    &mut sink,
                );
            }
            Frame::Unknown => {
                self.handle_frame_borrowed(BorrowedFrame::Unknown, &mut sink);
            }
        }
        if !owned_effects.is_empty() {
            self.fast_unary_flags &= !FAST_READ_CLEAN;
            self.effects.extend(owned_effects);
        }
    }

    #[cold]
    #[inline(never)]
    pub(super) fn push_deferred_frame(&mut self, frame: Frame) {
        let frame_bytes = match &frame {
            Frame::Headers { block, .. } => block.len(),
            Frame::Data { payload, .. } => payload.len(),
            _ => 0,
        };
        if self.deferred_frames.len() >= MAX_DEFERRED_FRAMES
            || self.deferred_bytes.saturating_add(frame_bytes) > MAX_DEFERRED_BYTES
        {
            self.close_with_error(ErrorCode::EnhanceYourCalm);
            return;
        }
        self.deferred_bytes += frame_bytes;
        self.deferred_frames.push_back(frame);
    }

    #[cold]
    #[inline(never)]
    pub(super) fn defer_frame_before_ready(&mut self, bf: &BorrowedFrame<'_>) -> bool {
        if self.role != Role::Server || self.server_ready {
            return false;
        }
        match *bf {
            BorrowedFrame::Headers {
                sid,
                end_stream,
                block,
            } => {
                self.push_deferred_frame(Frame::Headers {
                    sid,
                    end_stream,
                    block: block.to_vec(),
                });
                true
            }
            BorrowedFrame::Data {
                sid,
                end_stream,
                pad_bytes,
                payload,
            } => {
                self.push_deferred_frame(Frame::Data {
                    sid,
                    end_stream,
                    pad_bytes,
                    payload: payload.to_vec(),
                });
                true
            }
            BorrowedFrame::UnaryRequest {
                sid,
                hdr_block,
                data_payload,
            } => {
                self.push_deferred_frame(Frame::Headers {
                    sid,
                    end_stream: false,
                    block: hdr_block.to_vec(),
                });
                if !self.is_closed() {
                    self.push_deferred_frame(Frame::Data {
                        sid,
                        end_stream: true,
                        pad_bytes: 0,
                        payload: data_payload.to_vec(),
                    });
                }
                true
            }
            BorrowedFrame::UnaryResponse {
                sid,
                init_block,
                data_payload,
                trail_block,
            } => {
                self.push_deferred_frame(Frame::Headers {
                    sid,
                    end_stream: false,
                    block: init_block.to_vec(),
                });
                if !self.is_closed() {
                    self.push_deferred_frame(Frame::Data {
                        sid,
                        end_stream: false,
                        pad_bytes: 0,
                        payload: data_payload.to_vec(),
                    });
                }
                if !self.is_closed() {
                    self.push_deferred_frame(Frame::Headers {
                        sid,
                        end_stream: true,
                        block: trail_block.to_vec(),
                    });
                }
                true
            }
            _ => false,
        }
    }

    #[inline(always)]
    pub(super) fn handle_frame_borrowed<F>(&mut self, frame: BorrowedFrame<'_>, sink: &mut F) -> u32
    where
        F: FnMut(BorrowedEvent<'_>),
    {
        if !self.is_first_frame {
            match frame {
                BorrowedFrame::UnaryRequest {
                    sid,
                    hdr_block,
                    data_payload,
                } => {
                    self.recv_unary_request(sid, hdr_block, data_payload, sink);
                    if self.role == Role::Server {
                        self.read_requests_started = self.read_requests_started.saturating_add(1);
                        if self.read_requests_started >= self.max_requests_per_read
                            || self.should_pause_induced_reads()
                        {
                            self.read_should_yield = true;
                            return FRAME_CB_YIELD_BIT;
                        }
                    }
                    return 0;
                }
                BorrowedFrame::UnaryResponse {
                    sid,
                    init_block,
                    data_payload,
                    trail_block,
                } => {
                    return self.recv_unary_response(
                        sid,
                        init_block,
                        data_payload,
                        trail_block,
                        sink,
                    );
                }
                BorrowedFrame::Data {
                    sid,
                    end_stream,
                    pad_bytes,
                    payload,
                } => {
                    return self.recv_data(sid, end_stream, pad_bytes, payload, sink);
                }
                other => {
                    return self.handle_frame_borrowed_slow(other, sink);
                }
            }
        }
        self.handle_frame_borrowed_slow(frame, sink)
    }

    #[cold]
    #[inline(never)]
    pub(super) fn handle_frame_borrowed_slow<F>(&mut self, frame: BorrowedFrame<'_>, sink: &mut F) -> u32
    where
        F: FnMut(BorrowedEvent<'_>),
    {
        if self.is_first_frame {
            if !matches!(frame, BorrowedFrame::Settings { ack: false, .. }) {
                self.close_with_error(ErrorCode::ProtocolError);
                return 0;
            }
            self.is_first_frame = false;
        }

        match frame {
            BorrowedFrame::UnaryRequest {
                sid,
                hdr_block,
                data_payload,
            } => {
                self.recv_unary_request(sid, hdr_block, data_payload, sink);
                if self.role == Role::Server {
                    self.read_requests_started = self.read_requests_started.saturating_add(1);
                    if self.read_requests_started >= self.max_requests_per_read
                        || self.should_pause_induced_reads()
                    {
                        self.read_should_yield = true;
                        return FRAME_CB_YIELD_BIT;
                    }
                }
            }
            BorrowedFrame::UnaryResponse {
                sid,
                init_block,
                data_payload,
                trail_block,
            } => {
                let ret =
                    self.recv_unary_response(sid, init_block, data_payload, trail_block, sink);
                if ret != 0 {
                    return ret;
                }
            }
            BorrowedFrame::Data {
                sid,
                end_stream,
                pad_bytes,
                payload,
            } => {
                let ret = self.recv_data(sid, end_stream, pad_bytes, payload, sink);
                if ret != 0 {
                    return ret;
                }
            }
            BorrowedFrame::Headers {
                sid,
                end_stream,
                block,
            } => {
                if self.role == Role::Server {
                    self.recv_headers_server(sid, end_stream, block, sink);
                    if self.read_should_yield || self.should_pause_induced_reads() {
                        return FRAME_CB_YIELD_BIT;
                    }
                } else {
                    self.recv_headers_client(sid, end_stream, block, sink);
                }
            }
            BorrowedFrame::WindowUpdate { sid, delta } => self.recv_window_update(sid, delta),
            BorrowedFrame::Settings {
                ack: false,
                entries,
            } => {
                let mut parsed = Vec::with_capacity(entries.len() / 6);
                for chunk in entries.chunks_exact(6) {
                    parsed.push((
                        u16::from_be_bytes([chunk[0], chunk[1]]),
                        u32::from_be_bytes([chunk[2], chunk[3], chunk[4], chunk[5]]),
                    ));
                }
                self.recv_settings(&parsed);
            }
            BorrowedFrame::Settings { ack: true, .. } => {
                self.recv_settings_ack(sink);
                if self.decoder_max_frame_dirty {
                    self.decoder_max_frame_dirty = false;
                    return self.settings.acked.max_frame_size;
                }
            }
            BorrowedFrame::Ping { ack: false, opaque } => {
                self.recv_ping(opaque);
                if self.should_pause_induced_reads() {
                    return FRAME_CB_YIELD_BIT;
                }
            }
            BorrowedFrame::Ping { ack: true, opaque } => self.recv_ping_ack(opaque),
            BorrowedFrame::RstStream { sid, code } => {
                self.recv_rst_stream(sid, code);
                if self.role == Role::Server && !self.is_closed() {
                    self.read_should_yield = true;
                    return FRAME_CB_YIELD_BIT;
                }
            }
            BorrowedFrame::GoAway {
                last_sid,
                code,
                debug,
            } => self.recv_goaway(last_sid, code, debug),
            BorrowedFrame::Security { payload } => {
                if payload.len() > self.max_security_frame_size as usize {
                    self.close_with_error(ErrorCode::FrameSizeError);
                    return 0;
                }
                if self.settings.local.allow_security_frame && !payload.is_empty() {
                    self.push_effect(Effect::SecurityFrame {
                        payload: payload.to_vec(),
                    });
                }
            }
            BorrowedFrame::Unknown => {}
        }
        if self.is_closed() || self.read_should_yield || self.should_pause_induced_reads() {
            return FRAME_CB_YIELD_BIT;
        }
        0
    }

    pub(super) fn recv_settings(&mut self, entries: &[(u16, u32)]) {
        if self.settings.pending_acks >= MAX_PENDING_SETTINGS_ACKS {
            self.close_with_error(ErrorCode::EnhanceYourCalm);
            return;
        }
        if !self.note_induced_frame() {
            return;
        }
        let delta = match self.settings.recv_peer(entries) {
            Ok(d) => d,
            Err(code) => {
                self.close_with_error(code);
                return;
            }
        };
        self.recompute_fast_unary_flags();
        let peer = self.settings.peer;
        trace_ev!(
            self.tracer,
            "RecvSettings",
            "\"initWin\":{},\"maxConc\":{},\"delta\":{}",
            peer.initial_window_size,
            peer.max_concurrent_streams,
            delta
        );
        self.peer_settings_seen = true;
        self.push_effect(Effect::PeerSettings {
            max_concurrent_streams: peer.max_concurrent_streams,
            header_table_size: peer.header_table_size,
            allow_true_binary: peer.allow_true_binary,
            preferred_receive_crypto_frame_size: peer.preferred_receive_crypto_frame_size,
            allow_security_frame: peer.allow_security_frame,
        });
        if let Some(sec_buf) = self.pending_security_frame.take() {
            if peer.allow_security_frame && !self.is_closed() {
                self.flush_settings();
                encode_security_frame(&mut self.outbuf, &sec_buf);
                self.urgent_control_out = true;
            }
        }
        // Check if any open stream's send window overflowed MAX_WINDOW_SIZE (RFC 9113 §6.9.2).
        if delta > 0 {
            if self
                .streams
                .any_value(|st| st.fc.send_window(peer.initial_window_size) > crate::types::MAX_WINDOW_SIZE)
            {
                self.close_with_error(ErrorCode::FlowControlError);
                return;
            }
            let dirty = &mut self.dirty_streams;
            let mut pushed = false;
            self.streams.for_each_mut(|sid, st| {
                if !st.send_buf_is_empty() && !st.in_dirty_queue() {
                    st.set_in_dirty_queue(true);
                    dirty.push_back(sid);
                    pushed = true;
                }
            });
            if pushed {
                self.fast_unary_flags &= !FAST_READ_CLEAN;
            }
        }
        self.admit_queued_calls();
    }

    pub(super) fn recv_settings_ack<F>(&mut self, sink: &mut F)
    where
        F: FnMut(BorrowedEvent<'_>),
    {
        let prev_acked_win = self.settings.acked.initial_window_size;
        if let Err(code) = self.settings.recv_ack() {
            self.close_with_error(code);
            return;
        }
        self.recompute_fast_unary_flags();
        self.decoder_max_frame_dirty = true;
        self.streams_before_ack = u32::MAX;
        if self.settings.acked.initial_window_size != prev_acked_win {
            let dirty = &mut self.dirty_streams;
            let mut pushed = false;
            self.streams.for_each_mut(|sid, st| {
                if !st.read_closed() && !st.in_dirty_queue() {
                    st.set_in_dirty_queue(true);
                    dirty.push_back(sid);
                    pushed = true;
                }
            });
            if pushed {
                self.fast_unary_flags &= !FAST_READ_CLEAN;
            }
        }
        self.push_effect(Effect::CancelTimer {
            timer_id: TIMER_SETTINGS_ACK,
        });
        sink(BorrowedEvent::AckedHeaderTableSize {
            header_table_size: self.settings.acked.header_table_size,
            acked_init_win: self.settings.acked.initial_window_size,
        });
        trace_ev!(
            self.tracer,
            "RecvSettingsAck",
            "\"ackedInitWin\":{},\"ackedMaxConc\":{}",
            self.settings.acked.initial_window_size,
            self.settings.acked.max_concurrent_streams
        );
    }

    pub(super) fn recv_ping(&mut self, opaque: u64) {
        if self.role == Role::Server {
            self.push_effect(Effect::PingReceived { opaque });
        }
        if self.ack_pings {
            if self.pending_ping_acks.len() >= MAX_PENDING_PING_ACKS {
                self.close_with_error(ErrorCode::EnhanceYourCalm);
                return;
            }
            if !self.note_induced_frame() {
                return;
            }
            self.push_pending_ping_ack(opaque);
        }
        trace_ev!(self.tracer, "RecvPing", "\"pid\":{}", opaque);
    }

    pub(super) fn recv_ping_ack(&mut self, opaque: u64) {
        self.pings_in_flight.remove(&opaque);
        let is_graceful_goaway_ping =
            self.role == Role::Server && self.goaway.graceful_ping_opaque == Some(opaque);
        let triggered_final = self.role == Role::Server && self.goaway.on_ping_ack(opaque);
        if triggered_final {
            self.recompute_fast_unary_flags();
            self.push_effect(Effect::CancelTimer {
                timer_id: TIMER_GRACEFUL_GOAWAY,
            });
        }
        trace_ev!(self.tracer, "RecvPingAck", "\"pid\":{}", opaque);
        if !is_graceful_goaway_ping {
            self.push_effect(Effect::PingAck { opaque });
        }
    }

    pub(super) fn recv_window_update(&mut self, sid: u32, delta: u32) {
        trace_ev!(
            self.tracer,
            "RecvWindowUpdate",
            "\"sid\":{},\"delta\":{}",
            sid,
            delta
        );
        if sid == 0 {
            if let Err(code) = self.conn_fc.on_recv_window_update(delta) {
                self.close_with_error(code);
            } else if self.conn_fc.send_win > 0 {
                while let Some(bsid) = self.conn_blocked_streams.pop_front() {
                    if let Some(st) = self.streams.get_mut(&bsid) {
                        st.set_in_conn_blocked(false);
                    }
                    self.mark_stream_dirty(bsid);
                }
            }
            return;
        }
        if delta == 0 {
            self.close_with_error(ErrorCode::ProtocolError);
            return;
        }
        let peer_init_win = self.settings.peer.initial_window_size;
        let overflow = if let Some(st) = self.streams.get_mut(&sid) {
            if st.fc.on_recv_window_update(delta, peer_init_win).is_err() {
                true
            } else {
                if !st.send_buf_is_empty() && !st.in_dirty_queue() {
                    st.set_in_dirty_queue(true);
                    self.push_dirty_stream(sid);
                }
                false
            }
        } else {
            return; // Unknown/closed stream WINDOW_UPDATE ignored (parsing.cc:908).
        };
        if overflow {
            self.push_pending_rst((sid, ErrorCode::FlowControlError as u32));
            if let Some(st) = self.remove_stream(sid) {
                let id = self.id_for_stream(&st);
                if self.role == Role::Client {
                    self.forget_client_sid(st.call_id);
                }
                self.push_effect(Effect::StreamClosed {
                    id,
                    error_code: ErrorCode::FlowControlError as u32,
                    is_error: true,
                    unseen: false,
                    not_sent_on_wire: false,
                });
                self.admit_queued_calls();
                self.maybe_close_after_final_goaway();
            }
        }
    }

    #[inline]
    pub(super) fn recv_unary_request<F>(
        &mut self,
        sid: u32,
        hdr_block: &[u8],
        data_payload: &[u8],
        sink: &mut F,
    ) where
        F: FnMut(BorrowedEvent<'_>),
    {
        debug_assert_eq!(self.fast_unary_flags, self.compute_fast_unary_flags());
        let data_len = data_payload.len();
        let acked_init_win = self.fast_acked_init_win;
        if (self.fast_unary_flags & FAST_SERVER_RECV_OK) != 0
            && (sid & 1) == 1
            && sid > self.last_new_stream_id
            && self.streams.len() < self.fast_max_concurrent_streams as usize
            && self.streams_before_ack > 0
            && (data_len as i64) <= (acked_init_win as i64)
            && (data_len == 0 || (data_len as i64) <= self.conn_fc.recv_win)
        {
            if self.tracer.enabled() {
                self.trace_recv_unary_request(sid, data_len);
            }
            self.streams_before_ack -= 1;
            self.last_new_stream_id = sid;
            self.conn_fc.recv_win -= data_len as i64;
            self.streams.emplace_in_place_raw(
                sid,
                0,
                ST_SERVER_UNARY_RECVD,
                0,
                0,
                -(data_len as i32),
            );
            sink(BorrowedEvent::UnaryRequest {
                sid,
                hdr_block,
                data_payload,
            });
            return;
        }
        self.recv_unary_request_slow(sid, hdr_block, data_payload, sink);
    }

    #[cold]
    #[inline(never)]
    pub(super) fn trace_recv_unary_request(&mut self, sid: u32, data_len: usize) {
        trace_ev!(
            self.tracer,
            "RecvHeadersServer",
            "\"sid\":{},\"eos\":false",
            sid
        );
        trace_ev!(
            self.tracer,
            "RecvData",
            "\"sid\":{},\"len\":{},\"eos\":true",
            sid,
            data_len
        );
    }

    #[cold]
    #[inline(never)]
    pub(super) fn recv_unary_request_slow<F>(
        &mut self,
        sid: u32,
        hdr_block: &[u8],
        data_payload: &[u8],
        sink: &mut F,
    ) where
        F: FnMut(BorrowedEvent<'_>),
    {
        if self.role == Role::Server {
            self.recv_headers_server(sid, false, hdr_block, sink);
        } else {
            self.recv_headers_client(sid, false, hdr_block, sink);
        }
        if !self.is_closed() {
            self.recv_data(sid, true, 0, data_payload, sink);
        }
    }

    #[inline]
    pub(super) fn recv_unary_response<F>(
        &mut self,
        sid: u32,
        init_block: &[u8],
        data_payload: &[u8],
        trail_block: &[u8],
        sink: &mut F,
    ) -> u32
    where
        F: FnMut(BorrowedEvent<'_>),
    {
        debug_assert_eq!(self.fast_unary_flags, self.compute_fast_unary_flags());
        let data_len = data_payload.len();
        let acked_init_win = self.fast_acked_init_win;
        if (self.fast_unary_flags & FAST_CLIENT_RECV_OK) != 0
            && (data_len == 0 || (data_len as i64) <= self.conn_fc.recv_win)
        {
            if let Some((call_id, need_rst, recv_buf)) = self.streams.remove_if_map(sid, |st| {
                if !st.read_closed()
                    && st.hdrs_recvd() == 0
                    && (data_len as i64) <= st.fc.recv_window(acked_init_win)
                {
                    Some((
                        st.call_id,
                        !st.write_closed() && st.sent_init_md(),
                        st.buffered_recv_bytes,
                    ))
                } else {
                    None
                }
            }) {
                self.release_conn_recv_buf(recv_buf);
                if self.tracer.enabled() {
                    self.trace_recv_unary_response(sid, data_len);
                }
                self.conn_fc.recv_win -= data_len as i64;
                self.forget_client_sid(call_id);
                if need_rst {
                    self.push_pending_rst_cold(sid, ErrorCode::NoError as u32);
                }
                sink(BorrowedEvent::UnaryResponse {
                    id: call_id,
                    init_block,
                    data_payload,
                    trail_block,
                });
                return 0;
            }
        }
        self.recv_unary_response_slow(sid, init_block, data_payload, trail_block, sink);
        if self.is_closed() || self.should_pause_induced_reads() {
            FRAME_CB_YIELD_BIT
        } else {
            0
        }
    }

    #[cold]
    #[inline(never)]
    pub(super) fn trace_recv_unary_response(&mut self, sid: u32, data_len: usize) {
        trace_ev!(
            self.tracer,
            "RecvHeadersClient",
            "\"sid\":{},\"eos\":false",
            sid
        );
        trace_ev!(
            self.tracer,
            "RecvData",
            "\"sid\":{},\"len\":{},\"eos\":false",
            sid,
            data_len
        );
        trace_ev!(
            self.tracer,
            "RecvHeadersClient",
            "\"sid\":{},\"eos\":true",
            sid
        );
    }

    #[cold]
    #[inline(never)]
    pub(super) fn push_pending_rst_cold(&mut self, sid: u32, code: u32) {
        self.push_pending_rst((sid, code));
    }

    #[cold]
    #[inline(never)]
    pub(super) fn recv_unary_response_slow<F>(
        &mut self,
        sid: u32,
        init_block: &[u8],
        data_payload: &[u8],
        trail_block: &[u8],
        sink: &mut F,
    ) where
        F: FnMut(BorrowedEvent<'_>),
    {
        if self.role == Role::Server {
            self.recv_headers_server(sid, false, init_block, sink);
            if !self.is_closed() {
                self.recv_data(sid, false, 0, data_payload, sink);
            }
            if !self.is_closed() {
                self.recv_headers_server(sid, true, trail_block, sink);
            }
        } else {
            self.recv_headers_client(sid, false, init_block, sink);
            if !self.is_closed() {
                self.recv_data(sid, false, 0, data_payload, sink);
            }
            if !self.is_closed() {
                self.recv_headers_client(sid, true, trail_block, sink);
            }
        }
    }

    pub(super) fn recv_headers_server<F>(
        &mut self,
        sid: u32,
        end_stream: bool,
        block: &[u8],
        sink: &mut F,
    ) where
        F: FnMut(BorrowedEvent<'_>),
    {
        trace_ev!(
            self.tracer,
            "RecvHeadersServer",
            "\"sid\":{},\"eos\":{}",
            sid,
            end_stream
        );
        if let Some(st) = self.streams.get_mut(&sid) {
            if st.read_closed() || st.hdrs_recvd() >= 2 {
                sink(BorrowedEvent::RecvHeaders {
                    id: 0,
                    end_stream,
                    is_trailers: false,
                    trailers_only: false,
                    discard_only: true,
                    block,
                });
                return;
            }
            if st.hdrs_recvd() == 1 {
                if !end_stream {
                    self.close_with_error(ErrorCode::ProtocolError);
                    return;
                }
                st.set_hdrs_recvd(2);
                st.set_trail_md_recvd(true);
                st.set_eos_recvd(true);
                st.mark_closed(true, false, false);
                let released = st.buffered_recv_bytes;
                st.buffered_recv_bytes = 0;
                let write_closed = st.write_closed();
                self.release_conn_recv_buf(released);
                if write_closed {
                    self.remove_stream(sid);
                    self.maybe_close_after_final_goaway();
                }
                sink(BorrowedEvent::RecvHeaders {
                    id: sid,
                    end_stream: true,
                    is_trailers: true,
                    trailers_only: false,
                    discard_only: false,
                    block,
                });
                return;
            }
            sink(BorrowedEvent::RecvHeaders {
                id: 0,
                end_stream,
                is_trailers: false,
                trailers_only: false,
                discard_only: true,
                block,
            });
            return;
        }

        if sid % 2 == 0 || sid <= self.last_new_stream_id {
            sink(BorrowedEvent::RecvHeaders {
                id: 0,
                end_stream,
                is_trailers: false,
                trailers_only: false,
                discard_only: true,
                block,
            });
            return;
        }
        let cur_streams = (self.streams.len() as u64).saturating_add(self.extra_streams as u64);
        if cur_streams >= self.settings.acked.max_concurrent_streams as u64 {
            if !self.note_induced_frame() {
                return;
            }
            self.push_pending_rst((sid, ErrorCode::RefusedStream as u32));
            sink(BorrowedEvent::RecvHeaders {
                id: 0,
                end_stream,
                is_trailers: false,
                trailers_only: false,
                discard_only: true,
                block,
            });
            return;
        }
        if self.high_memory_pressure {
            self.high_pressure_rejects = self.high_pressure_rejects.saturating_add(1);
            if !self.note_induced_frame() {
                return;
            }
            self.push_pending_rst((sid, ErrorCode::EnhanceYourCalm as u32));
            sink(BorrowedEvent::RecvHeaders {
                id: 0,
                end_stream,
                is_trailers: false,
                trailers_only: false,
                discard_only: true,
                block,
            });
            return;
        }
        let local_mcs = self.settings.local.max_concurrent_streams as u64;
        if self.max_concurrent_streams_overload_protection
            && cur_streams > local_mcs.saturating_add(self.max_deallocating_streams as u64)
        {
            if !self.note_induced_frame() {
                return;
            }
            self.push_pending_rst((sid, ErrorCode::RefusedStream as u32));
            sink(BorrowedEvent::RecvHeaders {
                id: 0,
                end_stream,
                is_trailers: false,
                trailers_only: false,
                discard_only: true,
                block,
            });
            return;
        }
        let acked_mcs = self.settings.acked.max_concurrent_streams as u64;
        if cur_streams >= local_mcs && self.red_should_reject(cur_streams, local_mcs, acked_mcs) {
            if !self.note_induced_frame() {
                return;
            }
            self.push_pending_rst((sid, ErrorCode::RefusedStream as u32));
            sink(BorrowedEvent::RecvHeaders {
                id: 0,
                end_stream,
                is_trailers: false,
                trailers_only: false,
                discard_only: true,
                block,
            });
            return;
        }
        if self.goaway.is_final() {
            sink(BorrowedEvent::RecvHeaders {
                id: 0,
                end_stream,
                is_trailers: false,
                trailers_only: false,
                discard_only: true,
                block,
            });
            return;
        }
        if self.streams_before_ack == 0 {
            self.last_new_stream_id = sid;
            if !self.note_induced_frame() {
                return;
            }
            self.push_pending_rst((sid, ErrorCode::EnhanceYourCalm as u32));
            sink(BorrowedEvent::RecvHeaders {
                id: 0,
                end_stream,
                is_trailers: false,
                trailers_only: false,
                discard_only: true,
                block,
            });
            return;
        }
        self.streams_before_ack -= 1;
        self.last_new_stream_id = sid;
        self.read_requests_started = self.read_requests_started.saturating_add(1);
        if self.read_requests_started >= self.max_requests_per_read {
            self.read_should_yield = true;
        }
        let mut st = Stream::new(sid, 0);
        st.set_hdrs_recvd(1);
        st.set_init_md_recvd(true);
        st.set_eos_recvd(end_stream);
        st.set_read_closed(end_stream);
        if !end_stream && self.fast_acked_init_win == 0 {
            st.set_in_dirty_queue(true);
            self.push_dirty_stream(sid);
        }
        self.streams.insert(sid, st);
        sink(BorrowedEvent::IncomingStream {
            sid,
            end_stream,
            block,
        });
    }

    #[inline]
    pub(super) fn recv_headers_client<F>(
        &mut self,
        sid: u32,
        end_stream: bool,
        block: &[u8],
        sink: &mut F,
    ) where
        F: FnMut(BorrowedEvent<'_>),
    {
        trace_ev!(
            self.tracer,
            "RecvHeadersClient",
            "\"sid\":{},\"eos\":{}",
            sid,
            end_stream
        );
        let Some(st) = self.streams.get_mut(&sid) else {
            sink(BorrowedEvent::RecvHeaders {
                id: 0,
                end_stream,
                is_trailers: false,
                trailers_only: false,
                discard_only: true,
                block,
            });
            return;
        };
        if st.read_closed() || st.hdrs_recvd() >= 2 {
            sink(BorrowedEvent::RecvHeaders {
                id: 0,
                end_stream,
                is_trailers: false,
                trailers_only: false,
                discard_only: true,
                block,
            });
            return;
        }
        let call_id = st.call_id;
        let hdrs_recvd = st.hdrs_recvd();
        if hdrs_recvd == 0 && !end_stream {
            st.set_hdrs_recvd(1);
            st.set_init_md_recvd(true);
            sink(BorrowedEvent::RecvHeaders {
                id: call_id,
                end_stream: false,
                is_trailers: false,
                trailers_only: false,
                discard_only: false,
                block,
            });
            return;
        }
        if hdrs_recvd == 1 && !end_stream {
            self.close_with_error(ErrorCode::ProtocolError);
            return;
        }
        let is_trailers_only = hdrs_recvd == 0;
        let need_rst = !st.write_closed() && st.sent_init_md();
        self.remove_stream(sid);
        self.forget_client_sid(call_id);
        if need_rst {
            self.push_pending_rst((sid, ErrorCode::NoError as u32));
        }
        sink(BorrowedEvent::RecvHeaders {
            id: call_id,
            end_stream: true,
            is_trailers: true,
            trailers_only: is_trailers_only,
            discard_only: false,
            block,
        });
        if !self.queued_calls.is_empty() {
            self.admit_queued_calls();
        }
        self.maybe_close_after_final_goaway();
    }

    #[cold]
    #[inline(never)]
    pub(super) fn trace_recv_data(&mut self, sid: u32, len: usize, end_stream: bool) {
        trace_ev!(
            self.tracer,
            "RecvData",
            "\"sid\":{},\"len\":{},\"eos\":{}",
            sid,
            len,
            end_stream
        );
    }

    #[inline]
    pub(super) fn recv_data<F>(
        &mut self,
        sid: u32,
        end_stream: bool,
        pad_bytes: u16,
        payload: &[u8],
        sink: &mut F,
    ) -> u32
    where
        F: FnMut(BorrowedEvent<'_>),
    {
        let len = payload.len();
        let n = len as i64;
        if !end_stream && pad_bytes == 0 && n > 0 && n <= self.conn_fc.recv_win {
            let acked_init_win = self.fast_acked_init_win;
            let role = self.role;
            if let Some(st) = self.streams.get_mut(&sid) {
                if !st.read_closed()
                    && st.init_md_recvd()
                    && st.fc.on_recv_data(len, acked_init_win).is_ok()
                {
                    self.conn_fc.recv_win -= n;
                    st.buffered_recv_bytes = st.buffered_recv_bytes.saturating_add(len as u32);
                    let id = if role == Role::Client { st.call_id } else { sid };
                    let stream_rem_win = st
                        .fc
                        .recv_window(acked_init_win)
                        .max(0)
                        .min(u32::MAX as i64) as u32;
                    let conn_rem_win = self.conn_fc.recv_win.max(0).min(u32::MAX as i64) as u32;
                    self.conn_buffered_recv_bytes += len as u64;
                    if self.tracer.enabled() {
                        self.trace_recv_data(sid, len, false);
                    }
                    sink(BorrowedEvent::RecvData {
                        id,
                        end_stream: false,
                        stream_rem_win,
                        conn_rem_win,
                        payload,
                    });
                    return 0;
                }
            }
        }
        self.recv_data_slow(sid, end_stream, pad_bytes, payload, sink);
        if self.is_closed() || self.should_pause_induced_reads() {
            FRAME_CB_YIELD_BIT
        } else {
            0
        }
    }

    #[cold]
    #[inline(never)]
    pub(super) fn recv_data_slow<F>(
        &mut self,
        sid: u32,
        end_stream: bool,
        pad_bytes: u16,
        payload: &[u8],
        sink: &mut F,
    ) where
        F: FnMut(BorrowedEvent<'_>),
    {
        let payload_len = payload.len();
        if !end_stream && payload_len == 0 {
            self.empty_data_frames = self.empty_data_frames.saturating_add(1);
            if self.empty_data_frames >= MAX_EMPTY_DATA_FRAMES {
                self.close_with_error(ErrorCode::EnhanceYourCalm);
                return;
            }
        }
        let wire_len = payload_len + pad_bytes as usize;
        if self.tracer.enabled() {
            self.trace_recv_data(sid, wire_len, end_stream);
        }
        if let Err(code) = self.conn_fc.check_recv(wire_len) {
            self.close_with_error(code);
            return;
        }
        let acked_init_win = self.fast_acked_init_win;
        let role = self.role;
        enum RecvDataOutcome {
            Missing,
            FcError,
            ProtocolError,
            AlreadyClosed,
            Deliver {
                id: u32,
                stream_rem_win: u32,
                fully_closed: bool,
                mark_dirty: bool,
            },
        }
        let mut released_buf = 0u32;
        let mut added_buf = 0u64;
        let outcome = match self.streams.get_mut(&sid) {
            None => RecvDataOutcome::Missing,
            Some(st) => {
                if st.fc.on_recv_data(wire_len, acked_init_win).is_err() {
                    let _ = self.conn_fc.check_and_consume_recv(wire_len);
                    st.mark_closed(true, true, true);
                    RecvDataOutcome::FcError
                } else {
                    let _ = self.conn_fc.check_and_consume_recv(wire_len);
                    if st.read_closed() {
                        RecvDataOutcome::AlreadyClosed
                    } else if role == Role::Client && (!st.init_md_recvd() || end_stream) {
                        st.mark_closed(true, true, true);
                        RecvDataOutcome::ProtocolError
                    } else {
                        if end_stream {
                            released_buf = st.buffered_recv_bytes;
                            st.buffered_recv_bytes = 0;
                            st.set_eos_recvd(true);
                            st.mark_closed(true, false, false);
                        } else {
                            st.buffered_recv_bytes =
                                st.buffered_recv_bytes.saturating_add(payload_len as u32);
                            if acked_init_win == 0 {
                                st.note_recv_for_min_progress(payload_len as u32);
                            }
                            added_buf = payload_len as u64;
                        }
                        let mut mark_dirty = false;
                        if pad_bytes > 0 && !end_stream && !st.in_dirty_queue() {
                            st.set_in_dirty_queue(true);
                            mark_dirty = true;
                        }
                        let id = if role == Role::Client { st.call_id } else { sid };
                        let stream_rem_win = st
                            .fc
                            .recv_window(acked_init_win)
                            .max(0)
                            .min(u32::MAX as i64) as u32;
                        RecvDataOutcome::Deliver {
                            id,
                            stream_rem_win,
                            fully_closed: st.is_fully_closed(),
                            mark_dirty,
                        }
                    }
                }
            }
        };
        if added_buf != 0 {
            self.conn_buffered_recv_bytes += added_buf;
        }
        self.release_conn_recv_buf(released_buf);
        match outcome {
            RecvDataOutcome::Missing => {
                let _ = self.conn_fc.check_and_consume_recv(wire_len);
            }
            RecvDataOutcome::AlreadyClosed => {}
            RecvDataOutcome::FcError => {
                self.push_pending_rst((sid, ErrorCode::FlowControlError as u32));
                if let Some(removed) = self.remove_stream(sid) {
                    let id = self.id_for_stream(&removed);
                    if role == Role::Client {
                        self.forget_client_sid(removed.call_id);
                    }
                    self.push_effect(Effect::StreamClosed {
                        id,
                        error_code: ErrorCode::FlowControlError as u32,
                        is_error: true,
                        unseen: false,
                        not_sent_on_wire: false,
                    });
                    self.admit_queued_calls();
                    self.maybe_close_after_final_goaway();
                }
            }
            RecvDataOutcome::ProtocolError => {
                self.push_pending_rst((sid, ErrorCode::ProtocolError as u32));
                if let Some(removed) = self.remove_stream(sid) {
                    let id = self.id_for_stream(&removed);
                    if role == Role::Client {
                        self.forget_client_sid(removed.call_id);
                    }
                    self.push_effect(Effect::StreamClosed {
                        id,
                        error_code: ErrorCode::ProtocolError as u32,
                        is_error: true,
                        unseen: false,
                        not_sent_on_wire: false,
                    });
                    self.admit_queued_calls();
                    self.maybe_close_after_final_goaway();
                }
            }
            RecvDataOutcome::Deliver {
                id,
                stream_rem_win,
                fully_closed,
                mark_dirty,
            } => {
                if mark_dirty {
                    self.push_dirty_stream(sid);
                }
                let conn_rem_win = self.conn_fc.recv_win.max(0).min(u32::MAX as i64) as u32;
                sink(BorrowedEvent::RecvData {
                    id,
                    end_stream,
                    stream_rem_win,
                    conn_rem_win,
                    payload,
                });
                if fully_closed {
                    self.remove_stream(sid);
                    self.maybe_close_after_final_goaway();
                }
            }
        }
    }

    pub(super) fn recv_rst_stream(&mut self, sid: u32, code: u32) {
        trace_ev!(
            self.tracer,
            "RecvRstStream",
            "\"sid\":{},\"code\":{}",
            sid,
            code
        );
        if self.role == Role::Server {
            // Strict CVE-2023-44487 Rapid Reset accounting: every RST_STREAM
            // received before response completion (or on an already-closed /
            // unknown stream) incurs +1 strike with zero stream-ID-skip
            // forgiveness; strikes recover only on completed server streams.
            let is_uncompleted_reset = match self.streams.get(&sid) {
                Some(st) => !st.eos_sent(),
                None => true,
            };
            if is_uncompleted_reset {
                self.rapid_reset_strikes = self.rapid_reset_strikes.saturating_add(1);
                if self.rapid_reset_strikes > MAX_RAPID_RESET_STRIKES {
                    self.close_with_error(ErrorCode::EnhanceYourCalm);
                    return;
                }
                self.fast_unary_flags |= FAST_HAS_RAPID_RESET_STRIKES;
            }
        }
        let Some(st) = self.remove_stream(sid) else {
            return; // Ignore RST_STREAM on unknown/closed stream (parsing.cc:936).
        };
        if self.role == Role::Server && self.ping_on_rst_stream_percent > 0 {
            if self.ping_on_rst_stream_percent >= 100
                || (self.next_rng_u64() % 100) < self.ping_on_rst_stream_percent as u64
            {
                if !self.note_induced_frame() {
                    return;
                }
                self.push_effect(Effect::RequestPing);
            }
        }
        let is_err = code != ErrorCode::NoError as u32 || !st.trail_md_recvd();
        let id = self.id_for_stream(&st);
        if self.role == Role::Client {
            self.forget_client_sid(st.call_id);
        }
        self.push_effect(Effect::StreamClosed {
            id,
            error_code: code,
            is_error: is_err,
            unseen: false,
            not_sent_on_wire: false,
        });
        self.admit_queued_calls();
        self.maybe_close_after_final_goaway();
    }

    pub(super) fn recv_goaway(&mut self, last_sid: u32, code: u32, debug: &[u8]) {
        let new_last = self.goaway.on_received(last_sid);
        self.recompute_fast_unary_flags();
        trace_ev!(
            self.tracer,
            "RecvGoAway",
            "\"lastSid\":{},\"code\":{}",
            new_last,
            code
        );
        self.push_effect(Effect::GoAwayReceived {
            last_sid: new_last,
            error_code: code,
            debug: debug[..debug.len().min(1024)].to_vec(),
        });
        if self.role == Role::Client {
            self.cancel_all_queued_calls_unseen();
            let to_remove = self.streams.collect_keys_gt(new_last);
            for sid in to_remove {
                if let Some(st) = self.remove_stream(sid) {
                    self.forget_client_sid(st.call_id);
                    if st.sent_init_md() {
                        self.push_pending_rst((sid, ErrorCode::Cancel as u32));
                    }
                    self.push_effect(Effect::StreamClosed {
                        id: st.call_id,
                        error_code: code,
                        is_error: true,
                        unseen: true,
                        not_sent_on_wire: false,
                    });
                }
            }
        }
        self.maybe_close_after_final_goaway();
    }

    // -----------------------------------------------------------------------
    // Outgoing Flush Cycle (mirrors writing.cc:689-762)
    // -----------------------------------------------------------------------

}
