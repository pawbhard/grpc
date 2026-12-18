// Copyright 2026 gRPC authors.
// Licensed under the Apache License, Version 2.0.

//! Outbound HTTP/2 frame serialization, control-frame priority, zero-copy
//! streaming data emission, and wire-buffer handoff.

use std::collections::VecDeque;

use crate::frame::{
    SliceCursor, encode_data, encode_data_from_deque, encode_goaway, encode_ping, encode_preface,
    encode_rst_stream, encode_settings, encode_settings_ack, encode_window_update, write_header,
    write_header_be_ptr, write_header_ptr, write_slice_ptr,
};
use crate::goaway::GoawaySentState;
use crate::stream::ST_SENT_INIT_MD;
use crate::trace_ev;
use crate::types::{
    Effect, ErrorCode, FRAME_DATA, FRAME_HEADER_LEN, Role, TIMER_SETTINGS_ACK,
};

use super::stream_table::{LazyOutBuf, recycle_outbuf};
use super::{
    FAST_READ_CLEAN, GRPC_SLICE_INLINED_SIZE, H2RUST_TAKE_FLAG_PING_RESET, MAX_RETAINED_BUF_CAP,
    OUTBUF_CAP_OFF, OUTBUF_PREFIX_LEN, OUTBUF_STATE_CLIENT_PREFACE_SENT,
    OUTBUF_STATE_HAS_PING_RESET, STREAM_WRITE_QUANTUM, ST_STREAM_SEND_MASK, TransportCore,
    ZcEmitHeader,
};

impl TransportCore {
    #[inline]
    pub fn output_len(&self) -> usize {
        self.outbuf.len().saturating_sub(self.outbuf_head)
    }

    #[inline]
    pub fn has_urgent_control(&self) -> bool {
        self.urgent_control_out
    }

    /// True iff `outbuf` is non-empty, contains an urgent control frame, and
    /// consists EXCLUSIVELY of pure connection-level control frames (`PING`,
    /// `PING ACK`, `SETTINGS ACK`, connection `WINDOW_UPDATE`, `GOAWAY`) so
    /// flushing `outbuf` ahead of queued ZC frames at a frame boundary cannot
    /// reorder any stream frame or HPACK dynamic table update.
    #[inline]
    pub fn can_preempt_zc(&self) -> bool {
        let len = self.output_len();
        self.urgent_control_out && len > 0 && self.outbuf_pure_ctrl_len == len
    }

    #[inline]
    pub fn shrink_idle_buffers(&mut self) {
        if self.streams.is_empty() && self.output_len() == 0 {
            self.outbuf.recycle_and_clear();
        }
    }

    #[inline]
    pub(super) fn write_pure_conn_ctrl<F: FnOnce(&mut LazyOutBuf)>(&mut self, f: F) {
        let was_pure = self.outbuf_pure_ctrl_len == self.output_len();
        f(&mut self.outbuf);
        if was_pure {
            self.outbuf_pure_ctrl_len = self.output_len();
        }
    }

    pub fn drain_output(&mut self, dst: &mut [u8]) -> usize {
        let avail = self.output_len();
        let n = dst.len().min(avail);
        if n == 0 {
            return 0;
        }
        dst[..n].copy_from_slice(&self.outbuf[self.outbuf_head..self.outbuf_head + n]);
        self.outbuf_head += n;
        if self.outbuf_head == self.outbuf.len() {
            self.pending_induced_frames = 0;
            if self.streams.is_empty() || self.outbuf.capacity() > MAX_RETAINED_BUF_CAP {
                self.outbuf.recycle_and_clear();
            } else {
                self.outbuf.truncate(OUTBUF_PREFIX_LEN);
            }
            self.outbuf_head = OUTBUF_PREFIX_LEN;
            self.urgent_control_out = false;
            self.outbuf_pure_ctrl_len = 0;
            self.outbuf_state_flags &= !OUTBUF_STATE_HAS_PING_RESET;
        } else {
            self.outbuf_pure_ctrl_len = 0;
        }
        n
    }

    /// Zero-copy output handoff: transfers ownership of `outbuf` (bytes
    /// `0..24` reserved for caller's embedded `grpc_slice_refcount`, bytes
    /// `24..32` store capacity `u64`, 32-byte-aligned payload begins at
    /// `base.add(OUTBUF_PREFIX_LEN)` with length `data_len`).
    /// Free with `free_output_raw(base)`.
    pub fn take_output_raw(&mut self) -> Option<(*mut u8, usize)> {
        let data_len = self.output_len();
        if data_len == 0 {
            return None;
        }
        if self.outbuf_head > OUTBUF_PREFIX_LEN {
            self.outbuf
                .copy_within(self.outbuf_head.., OUTBUF_PREFIX_LEN);
            self.outbuf.truncate(OUTBUF_PREFIX_LEN + data_len);
        }
        let mut v = self.outbuf.take_inner();
        self.outbuf_head = OUTBUF_PREFIX_LEN;
        self.urgent_control_out = false;
        self.outbuf_pure_ctrl_len = 0;
        self.outbuf_state_flags &= !OUTBUF_STATE_HAS_PING_RESET;
        self.pending_induced_frames = 0;
        let cap = v.capacity() as u64;
        v[OUTBUF_CAP_OFF..OUTBUF_PREFIX_LEN].copy_from_slice(&cap.to_ne_bytes());
        let ptr = v.as_mut_ptr();
        std::mem::forget(v);
        Some((ptr, data_len))
    }

    /// SAFETY: `base` must have been returned by `take_output_raw` or
    /// `prepare_and_swap_output_raw` and not yet freed.
    pub unsafe fn free_output_raw(base: *mut u8) {
        if base.is_null() {
            return;
        }
        let cap_bytes = unsafe { *(base.add(OUTBUF_CAP_OFF) as *const [u8; 8]) };
        let cap = u64::from_ne_bytes(cap_bytes) as usize;
        let v = unsafe { Vec::from_raw_parts(base, 0, cap) };
        recycle_outbuf(v);
    }

    /// Emits any coalesced connection-level `WINDOW_UPDATE` right before draining
    /// `outbuf` so we don't emit a 13-byte frame per individual incoming `DATA`.
    #[inline]
    pub fn prepare_write(&mut self) {
        if self.output_len() > 0 {
            self.flush_conn_window_update(true);
        }
    }

    /// Fused `prepare_write` + `take_output_raw` for a single FFI crossing per
    /// write flush.
    #[inline]
    pub fn prepare_and_take_output_raw(&mut self) -> Option<(*mut u8, usize)> {
        if self.output_len() == 0 {
            return None;
        }
        self.flush_conn_window_update(true);
        self.take_output_raw()
    }

    /// Returns true if streams were deferred by `write_target_size` or
    /// PING-ACK control priority and need another `flush()` after the current
    /// write completes.
    #[inline]
    pub fn has_deferred_writes(&self) -> bool {
        !self.dirty_streams.is_empty()
    }

    /// Fused `prepare_write` + inline tiny-frame copy or zero-copy output handoff:
    /// - Returns `(0, null, 0)` when no output is pending.
    /// - Returns `(2, null, data_len)` when `data_len <= inline_cap`, copying
    ///   straight into `inline_dst` and resetting `self.outbuf` in-place (zero
    ///   `Vec` swap, zero refcount, zero `Destroy` call).
    /// - Returns `(1, base, data_len)` via `take_output_raw()`, allowing caller to
    ///   embed `OutBufSliceRefcount` in `base[0..24]` and return the buffer directly
    ///   to the L2-hot per-thread LIFO `OUTBUF_POOL` on destroy.
    ///
    /// SAFETY: If `inline_cap > 0`, `inline_dst` must be valid for `inline_cap` writable bytes.
    #[inline]
    pub unsafe fn prepare_and_take_output_or_inline_raw(
        &mut self,
        inline_dst: *mut u8,
        inline_cap: usize,
    ) -> (u8, *mut u8, usize) {
        if self.output_len() == 0 {
            return (0, std::ptr::null_mut(), 0);
        }
        self.pending_induced_frames = 0;
        if self
            .conn_fc
            .needs_window_update(true, self.conn_buffered_recv_bytes)
        {
            self.flush_conn_window_update(true);
        }
        let data_len = self.output_len();
        if data_len == 0 {
            return (0, std::ptr::null_mut(), 0);
        }
        let ping_reset_bit = if (self.outbuf_state_flags & OUTBUF_STATE_HAS_PING_RESET) != 0 {
            H2RUST_TAKE_FLAG_PING_RESET
        } else {
            0
        };
        if data_len <= inline_cap && !inline_dst.is_null() {
            unsafe {
                let src = std::slice::from_raw_parts(
                    self.outbuf.as_ptr().add(self.outbuf_head),
                    data_len,
                );
                let _ = write_slice_ptr(inline_dst, src);
            }
            if (self.streams.is_empty()
                && self.last_new_stream_id == 0
                && self.next_call_id == 1)
                || self.outbuf.capacity() > MAX_RETAINED_BUF_CAP
            {
                self.outbuf.recycle_and_clear();
            } else {
                self.outbuf.truncate(OUTBUF_PREFIX_LEN);
            }
            self.outbuf_head = OUTBUF_PREFIX_LEN;
            self.urgent_control_out = false;
            self.outbuf_pure_ctrl_len = 0;
            self.outbuf_state_flags &= !OUTBUF_STATE_HAS_PING_RESET;
            return (2 | ping_reset_bit, std::ptr::null_mut(), data_len);
        }
        if self.outbuf_head > OUTBUF_PREFIX_LEN {
            self.outbuf
                .copy_within(self.outbuf_head.., OUTBUF_PREFIX_LEN);
            self.outbuf.truncate(OUTBUF_PREFIX_LEN + data_len);
        }
        let mut v = self.outbuf.take_inner();
        self.outbuf_head = OUTBUF_PREFIX_LEN;
        self.urgent_control_out = false;
        self.outbuf_pure_ctrl_len = 0;
        self.outbuf_state_flags &= !OUTBUF_STATE_HAS_PING_RESET;
        self.pending_induced_frames = 0;
        let cap = v.capacity() as u64;
        v[OUTBUF_CAP_OFF..OUTBUF_PREFIX_LEN].copy_from_slice(&cap.to_ne_bytes());
        let ptr = v.as_mut_ptr();
        std::mem::forget(v);
        (1 | ping_reset_bit, ptr, data_len)
    }


    #[inline]
    pub fn flush(&mut self) {
        self.flush_all();
    }

    #[inline]
    pub(super) fn has_pending_flush_work(&self) -> bool {
        !self.dirty_streams.is_empty()
            || !self.pending_rsts.is_empty()
            || !self.pending_ping_acks.is_empty()
            || self.settings.pending_acks > 0
            || self.goaway.sent_state == GoawaySentState::FinalScheduled
            || !self.queued_calls.is_empty()
            || !self.pending_init_hdr_sids.is_empty()
            || self.conn_fc.recv_win <= self.conn_fc.target_recv_win / 2
    }


    pub(super) fn send_data_slices_on_stream(
        &mut self,
        sid: u32,
        slices: &[&[u8]],
        total_len: usize,
        flush: bool,
    ) {
        let can_fast_path = self.settings.sent_initial() && self.settings.pending_acks == 0;
        let peer_init_win = self.settings.peer.initial_window_size;
        let max_frame = self.settings.peer.max_frame_size as usize;
        let mut cursor = SliceCursor::new(slices);
        let mut rem = total_len;
        let mut need_dirty = false;
        let mut fast_written = 0usize;
        if let Some(st) = self.streams.get_mut(&sid) {
            if st.write_closed() || st.want_send_trail_md() {
                return;
            }
            trace_ev!(
                self.tracer,
                "AppQueueData",
                "\"sid\":{},\"len\":{}",
                sid,
                total_len
            );
            // Fast path (#8): bypass `st.send_buf` when empty and window is open,
            // bounded by `write_target_size` so large writes honor write-size policy.
            if can_fast_path && st.send_buf_is_empty() && st.sent_init_md() {
                while rem > 0 && fast_written < self.write_target_size {
                    let s_win = st.fc.send_window(peer_init_win);
                    let eff = s_win.min(self.conn_fc.send_win).min(max_frame as i64);
                    if eff <= 0 {
                        break;
                    }
                    let rem_target = self.write_target_size - fast_written;
                    let take = rem.min(eff as usize).min(rem_target);
                    self.outbuf.reserve(FRAME_HEADER_LEN + take);
                    write_header(&mut self.outbuf, take, FRAME_DATA, 0, sid);
                    self.outbuf_state_flags |= OUTBUF_STATE_HAS_PING_RESET;
                    cursor.copy_into_vec(&mut self.outbuf, take);
                    self.conn_fc.on_send_data(take);
                    st.fc.on_send_data(take);
                    fast_written += take;
                    rem -= take;
                    trace_ev!(self.tracer, "SendData", "\"sid\":{},\"len\":{}", sid, take);
                }
            }
            if rem > 0 {
                cursor.copy_rest_into_deque(st.send_buf_mut());
                need_dirty = true;
            }
        } else {
            return;
        }
        if need_dirty {
            self.mark_stream_dirty(sid);
            if flush && fast_written < self.write_target_size {
                self.flush_all();
            } else {
                self.recompute_fast_unary_flags();
            }
        } else if flush {
            self.flush_all();
        }
    }

    /// Direct straight-line streaming DATA framing (9B DATA header + 5B LPM +
    /// Fast streaming send path: writes a single DATA frame (5-byte LPM header +
    /// contiguous payload) straight into `outbuf`, bypassing `SliceVec`,
    /// `SliceCursor`, `send_buf`, and `flush_all` when window is open.
    /// Touches only TransportCore CL0+CL1 + StreamTable slot (zero cold CL3 settings).
    #[inline(always)]
    pub(super) fn send_stream_msg_fast_with_sid(
        &mut self,
        sid: u32,
        expect_call_id: u32,
        lpm_flags: u8,
        payload: &[u8],
    ) -> bool {
        let Some(data_total) = payload.len().checked_add(5) else {
            return false;
        };
        if data_total > self.fast_peer_max_frame as usize
            || (data_total as i64) > self.conn_fc.send_win
        {
            return false;
        }
        let peer_init_win = self.fast_peer_init_win;
        let Some(st) = self.streams.get_mut(&sid) else {
            return false;
        };
        if (expect_call_id != 0 && st.call_id != expect_call_id)
            || (st.flags & ST_STREAM_SEND_MASK) != ST_SENT_INIT_MD
            || !st.send_buf_is_empty()
            || (data_total as i64) > st.fc.send_window(peer_init_win)
        {
            return false;
        }
        let need = FRAME_HEADER_LEN + data_total;
        self.outbuf.reserve(need);
        unsafe {
            let old_len = self.outbuf.len();
            let mut p = self.outbuf.as_mut_ptr().add(old_len);
            p = write_header_ptr(p, data_total, FRAME_DATA, 0, sid);
            self.outbuf_state_flags |= OUTBUF_STATE_HAS_PING_RESET;
            *p = lpm_flags;
            std::ptr::write_unaligned(p.add(1) as *mut u32, (payload.len() as u32).to_be());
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
        self.conn_fc.on_send_data(data_total);
        st.fc.on_send_data(data_total);
        if self.tracer.enabled() {
            self.trace_send_stream_msg(sid, data_total);
        }
        true
    }

    #[cold]
    #[inline(never)]
    pub(super) fn trace_send_stream_msg(&mut self, sid: u32, data_total: usize) {
        trace_ev!(
            self.tracer,
            "AppQueueData",
            "\"sid\":{},\"len\":{}",
            sid,
            data_total
        );
        trace_ev!(self.tracer, "SendData", "\"sid\":{},\"len\":{}", sid, data_total);
    }


    #[inline]
    pub(super) fn send_stream_msg_zc_with_sid<F>(
        &mut self,
        sid: u32,
        expect_call_id: u32,
        lpm_flags: u8,
        payload_len: usize,
        mut emit: F,
    ) -> bool
    where
        F: FnMut(Option<ZcEmitHeader<'_>>, usize, usize),
    {
        let Some(data_total) = payload_len.checked_add(5) else {
            return false;
        };
        let max_frame = self.fast_peer_max_frame as usize;
        if payload_len > u32::MAX as usize
            || max_frame < 5
            || (data_total as i64) > self.conn_fc.send_win
        {
            return false;
        }
        let peer_init_win = self.fast_peer_init_win;
        let multi_stream = self.streams.len() > 1;
        {
            let Some(st) = self.streams.get_mut(&sid) else {
                return false;
            };
            if (expect_call_id != 0 && st.call_id != expect_call_id)
                || (st.flags & ST_STREAM_SEND_MASK) != ST_SENT_INIT_MD
                || !st.send_buf_is_empty()
                || (data_total as i64) > st.fc.send_window(peer_init_win)
            {
                return false;
            }
            st.fc.on_send_data(data_total);
        }
        self.conn_fc.on_send_data(data_total);
        self.flush_conn_window_update(true);
        let sid_be = (sid & 0x7fff_ffff).to_be();
        let zc_frame_limit = if multi_stream || payload_len > 1024 * 1024 {
            max_frame.min(STREAM_WRITE_QUANTUM).max(5)
        } else {
            max_frame
        };
        let mut rem = data_total;
        let mut payload_off = 0usize;
        let mut first = true;
        while rem > 0 {
            let take = rem.min(zc_frame_limit);
            if first {
                let chunk_payload = take - 5;
                let need = FRAME_HEADER_LEN + 5;
                if self.output_len() == 0 && need <= GRPC_SLICE_INLINED_SIZE {
                    let mut hdr14 = [0u8; FRAME_HEADER_LEN + 5];
                    unsafe {
                        let p = write_header_be_ptr(hdr14.as_mut_ptr(), take, FRAME_DATA, 0, sid_be);
                        *p = lpm_flags;
                        std::ptr::write_unaligned(
                            p.add(1) as *mut u32,
                            (payload_len as u32).to_be(),
                        );
                    }
                    emit(Some(ZcEmitHeader::Inline(&hdr14)), payload_off, chunk_payload);
                } else {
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
                    let hdr = self.take_output_raw().map(|(b, l)| ZcEmitHeader::Owned(b, l));
                    emit(hdr, payload_off, chunk_payload);
                }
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
        if self.tracer.enabled() {
            self.trace_send_stream_msg(sid, data_total);
        }
        true
    }


    #[inline]
    pub(super) fn flush_all(&mut self) {
        if self.is_closed() {
            return;
        }
        if self.settings.dirty || self.settings.state == crate::settings::SettingsState::First {
            self.flush_settings();
        }
        if !self.settings.sent_initial() {
            return;
        }
        let mut wrote_ping_ack = false;
        if !self.pending_ping_acks.is_empty() {
            self.flush_ping_acks();
            wrote_ping_ack = true;
        }
        if self.settings.pending_acks > 0 {
            self.flush_settings_acks();
        }
        if !self.pending_rsts.is_empty() {
            self.flush_pending_rsts();
        }
        if self.goaway.sent_state == GoawaySentState::FinalScheduled {
            self.flush_final_goaway();
            if self.is_closed() {
                return;
            }
        }
        if !self.queued_calls.is_empty() {
            self.admit_queued_calls();
        }
        if !self.dirty_streams.is_empty() || !self.pending_init_hdr_sids.is_empty() {
            let data_target = if wrote_ping_ack {
                0
            } else {
                self.write_target_size
            };
            self.flush_streams(data_target);
        }
        // Only emit urgent (<= half target) connection WINDOW_UPDATE here;
        // opportunistic updates are coalesced once in `prepare_write()` right
        // before draining `outbuf`.
        if self.conn_fc.recv_win <= self.conn_fc.target_recv_win / 2 {
            self.flush_conn_window_update(false);
        }
        self.recompute_fast_unary_flags();
    }

    #[cold]
    #[inline(never)]
    pub(super) fn flush_settings(&mut self) {
        if (!self.settings.dirty && self.settings.state != crate::settings::SettingsState::First)
            || self.is_closed()
        {
            return;
        }
        if let Some(entries) = self.settings.maybe_send_update() {
            if self.role == Role::Client
                && (self.outbuf_state_flags & OUTBUF_STATE_CLIENT_PREFACE_SENT) == 0
            {
                encode_preface(&mut self.outbuf);
                self.outbuf_state_flags |= OUTBUF_STATE_CLIENT_PREFACE_SENT;
            }
            encode_settings(&mut self.outbuf, &entries);
            self.urgent_control_out = true;
            trace_ev!(
                self.tracer,
                "SendSettings",
                "\"initWin\":{},\"maxConc\":{}",
                self.settings.sent.initial_window_size,
                self.settings.sent.max_concurrent_streams
            );
            if self.settings_timeout_ms > 0 {
                self.push_effect(Effect::SetTimer {
                    timer_id: TIMER_SETTINGS_ACK,
                    duration_ms: self.settings_timeout_ms,
                });
            }
            // If configured conn recv window exceeds default 64KiB, advertise immediately.
            if !self.init_conn_window_announced {
                self.init_conn_window_announced = true;
                self.flush_conn_window_update(true);
            }
            self.recompute_fast_unary_flags();
        }
    }

    #[cold]
    #[inline(never)]
    pub(super) fn flush_settings_acks(&mut self) {
        if !self.settings.sent_initial() || self.is_closed() {
            return;
        }
        let had = self.settings.pending_acks > 0;
        while self.settings.pending_acks > 0 {
            self.settings.pending_acks -= 1;
            self.write_pure_conn_ctrl(|out| encode_settings_ack(out));
            self.urgent_control_out = true;
            self.tracer.emit("SendSettingsAck", "");
        }
        if had {
            self.recompute_fast_unary_flags();
        }
    }

    #[cold]
    #[inline(never)]
    pub(super) fn flush_ping_acks(&mut self) {
        if !self.settings.sent_initial() || self.is_closed() {
            return;
        }
        while let Some(opaque) = self.pending_ping_acks.pop_front() {
            self.write_pure_conn_ctrl(|out| encode_ping(out, true, opaque));
            self.urgent_control_out = true;
            trace_ev!(self.tracer, "SendPingAck", "\"pid\":{}", opaque);
        }
    }

    #[cold]
    #[inline(never)]
    pub(super) fn flush_pending_rsts(&mut self) {
        if !self.settings.sent_initial() || self.is_closed() {
            return;
        }
        while let Some((sid, code)) = self.pending_rsts.pop_front() {
            encode_rst_stream(&mut self.outbuf, sid, code);
            self.urgent_control_out = true;
            trace_ev!(
                self.tracer,
                "SendPendingRst",
                "\"sid\":{},\"code\":{}",
                sid,
                code
            );
        }
    }

    #[cold]
    #[inline(never)]
    pub(super) fn flush_final_goaway(&mut self) {
        if !self.settings.sent_initial()
            || self.is_closed()
            || self.goaway.sent_state != GoawaySentState::FinalScheduled
        {
            return;
        }
        let last_id = self.last_new_stream_id;
        let code = self.goaway.scheduled_error_code;
        let was_pure = self.outbuf_pure_ctrl_len == self.output_len();
        encode_goaway(&mut self.outbuf, last_id, code, &self.goaway.scheduled_debug);
        if was_pure {
            self.outbuf_pure_ctrl_len = self.output_len();
        }
        self.urgent_control_out = true;
        self.goaway.on_final_sent(last_id);
        self.recompute_fast_unary_flags();
        trace_ev!(
            self.tracer,
            "SendFinalGoaway",
            "\"lastSid\":{},\"code\":{}",
            last_id,
            code
        );
        self.maybe_close_after_final_goaway();
    }

    #[cold]
    #[inline(never)]
    pub(super) fn flush_conn_window_update(&mut self, writing_anyway: bool) {
        if !self.settings.sent_initial() || self.is_closed() {
            return;
        }
        let u = self
            .conn_fc
            .maybe_send_update(writing_anyway, self.conn_buffered_recv_bytes);
        if u > 0 {
            self.write_pure_conn_ctrl(|out| encode_window_update(out, 0, u));
            self.outbuf_state_flags |= OUTBUF_STATE_HAS_PING_RESET;
            if !writing_anyway {
                self.urgent_control_out = true;
            }
            trace_ev!(self.tracer, "SendConnWindowUpdate", "\"delta\":{}", u);
        }
    }

    #[cold]
    #[inline(never)]
    pub(super) fn flush_streams(&mut self, data_target: usize) {
        let peer_init_win = self.settings.peer.initial_window_size;
        let acked_init_win = self.settings.acked.initial_window_size;
        let max_frame = self.settings.peer.max_frame_size as usize;
        let can_send_headers_or_data = self.settings.pending_acks == 0;
        let mut total_data_written = 0usize;

        // 1. Client initial HEADERS in strict ascending stream-ID order (TLC bug #4).
        if !self.pending_init_hdr_sids.is_empty() {
            self.maybe_request_next_client_init_headers(can_send_headers_or_data);
        }

        if self.dirty_streams.is_empty() {
            return;
        }

        let mut completed_client_sids = Vec::new();
        let mut ready_server_trailers = Vec::new();
        let mut requeue_next_pass = VecDeque::new();

        while let Some(sid) = self.dirty_streams.pop_front() {
            if self.is_closed() {
                break;
            }
            let Some(st) = self.streams.get_mut(&sid) else {
                continue;
            };
            st.set_in_dirty_queue(false);

            // 2. Stream WINDOW_UPDATE (never on idle client stream, TLC bug #1).
            if !st.read_closed() && (self.role == Role::Server || st.sent_init_md()) {
                let buffered = st.buffered_recv();
                let min_p = if acked_init_win == 0 {
                    st.min_progress_size()
                } else {
                    0
                };
                let u = st
                    .fc
                    .maybe_send_update(acked_init_win, buffered, min_p, false);
                if u > 0 {
                    encode_window_update(&mut self.outbuf, sid, u);
                    self.outbuf_state_flags |= OUTBUF_STATE_HAS_PING_RESET;
                    self.urgent_control_out = true;
                    trace_ev!(
                        self.tracer,
                        "SendStreamWindowUpdate",
                        "\"sid\":{},\"delta\":{}",
                        sid,
                        u
                    );
                }
            }

            // 3. DATA frames (round-robin bounded quantum per pass to prevent starvation,
            //    respecting Chttp2WriteSizePolicy target and PING-ACK control priority).
            if can_send_headers_or_data
                && st.sent_init_md()
                && !st.write_closed()
                && !st.send_buf_is_empty()
            {
                if data_target > 0 && total_data_written < data_target {
                    let mut sent_this_pass = 0usize;
                    while !st.send_buf_is_empty()
                        && sent_this_pass < STREAM_WRITE_QUANTUM
                        && total_data_written < data_target
                    {
                        let s_win = st.fc.send_window(peer_init_win);
                        let eff = s_win.min(self.conn_fc.send_win).min(max_frame as i64);
                        if eff <= 0 {
                            break;
                        }
                        let rem_target = data_target.saturating_sub(total_data_written);
                        let take = st
                            .send_buf_len()
                            .min(eff as usize)
                            .min(rem_target.max(1));
                        let fuse_eos = self.role == Role::Client
                            && st.want_send_trail_md()
                            && take == st.send_buf_len();
                        encode_data_from_deque(
                            &mut self.outbuf,
                            sid,
                            st.send_buf_mut(),
                            take,
                            fuse_eos,
                        );
                        self.outbuf_state_flags |= OUTBUF_STATE_HAS_PING_RESET;
                        total_data_written = total_data_written.saturating_add(take);
                        self.conn_fc.on_send_data(take);
                        st.fc.on_send_data(take);
                        sent_this_pass += take;
                        trace_ev!(self.tracer, "SendData", "\"sid\":{},\"len\":{}", sid, take);
                        if fuse_eos {
                            st.set_sent_trail_md(true);
                            st.set_eos_sent(true);
                            st.set_want_send_trail_md(false);
                            st.mark_closed(false, true, false);
                            trace_ev!(self.tracer, "ClientSendEndStream", "\"sid\":{}", sid);
                            if st.is_fully_closed() {
                                completed_client_sids.push((sid, st.call_id, st.error()));
                            }
                        }
                    }
                    if st.send_buf_is_empty() {
                        st.shrink_send_buf_if_needed(MAX_RETAINED_BUF_CAP);
                        let id = if self.role == Role::Client {
                            st.call_id
                        } else {
                            sid
                        };
                        self.fast_unary_flags &= !FAST_READ_CLEAN;
                        self.effects.push_back(Effect::StreamWritable { id });
                    } else if st.fc.send_window(peer_init_win) > 0 {
                        if self.conn_fc.send_win > 0 {
                            requeue_next_pass.push_back(sid);
                        } else if !st.in_conn_blocked() {
                            st.set_in_conn_blocked(true);
                            self.conn_blocked_streams.push_back(sid);
                        }
                    }
                } else if st.fc.send_window(peer_init_win) > 0 {
                    if self.conn_fc.send_win > 0 {
                        requeue_next_pass.push_back(sid);
                    } else if !st.in_conn_blocked() {
                        st.set_in_conn_blocked(true);
                        self.conn_blocked_streams.push_back(sid);
                    }
                }
            }

            // 4. Client half-close: DATA(len=0, END_STREAM=TRUE).
            if self.role == Role::Client
                && st.sent_init_md()
                && !st.write_closed()
                && st.send_buf_is_empty()
                && st.want_send_trail_md()
            {
                encode_data(&mut self.outbuf, sid, &[], true);
                self.outbuf_state_flags |= OUTBUF_STATE_HAS_PING_RESET;
                st.set_sent_trail_md(true);
                st.set_eos_sent(true);
                st.set_want_send_trail_md(false);
                st.mark_closed(false, true, false);
                trace_ev!(self.tracer, "ClientSendEndStream", "\"sid\":{}", sid);
                if st.is_fully_closed() {
                    completed_client_sids.push((sid, st.call_id, st.error()));
                }
            }

            // 5. Server trailers / Trailers-Only.
            if self.role == Role::Server
                && !st.write_closed()
                && st.send_buf_is_empty()
                && st.want_send_trail_md()
            {
                if let Some((block, ok)) = st.take_pending_trailers() {
                    ready_server_trailers.push((sid, block, ok, !st.sent_init_md()));
                } else if !st.requested_server_trailers() {
                    st.set_requested_server_trailers(true);
                    self.push_effect(Effect::NeedServerTrailers { sid });
                }
            }

            // Move any streams that hit the per-pass quantum to the back of the queue
            // so all streams share the connection send window fairly, while stopping
            // once the current write-size target has been reached.
            if self.dirty_streams.is_empty()
                && !requeue_next_pass.is_empty()
                && data_target > 0
                && total_data_written < data_target
            {
                while let Some(rsid) = requeue_next_pass.pop_front() {
                    self.mark_stream_dirty(rsid);
                }
            }
        }
        // Preserve streams deferred by write_target_size or PING-ACK priority for
        // the next flush cycle after the current write completes.
        while let Some(rsid) = requeue_next_pass.pop_front() {
            self.mark_stream_dirty(rsid);
        }

        for (sid, call_id, is_err) in completed_client_sids {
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
        }

        for (sid, block, ok, is_to) in ready_server_trailers {
            self.emit_server_trailers_now(sid, &block, ok, is_to);
        }

        if self.role == Role::Client {
            if !self.queued_calls.is_empty() {
                self.admit_queued_calls();
            }
            if !self.pending_init_hdr_sids.is_empty() {
                self.maybe_request_next_client_init_headers(can_send_headers_or_data);
            }
        }
        self.maybe_close_after_final_goaway();
    }

}
