// Copyright 2026 gRPC authors.
// Licensed under the Apache License, Version 2.0.

//! Per-stream state mirroring `InitStreamState` in `Chttp2Transport.tla`.

use std::collections::VecDeque;

use crate::flow_control::StreamFlowControl;

/// Bitflags packed into `Stream::flags` so `Stream` fits in exactly 32 bytes
/// (2 streams per 64-byte cache line, 8 KiB per 256-slot `StreamTable`).
pub const ST_READ_CLOSED: u32 = 1 << 0;
pub const ST_WRITE_CLOSED: u32 = 1 << 1;
pub const ST_EOS_SENT: u32 = 1 << 2;
pub const ST_EOS_RECVD: u32 = 1 << 3;
pub const ST_SENT_INIT_MD: u32 = 1 << 4;
pub const ST_SENT_TRAIL_MD: u32 = 1 << 5;
pub const ST_WANT_SEND_TRAIL_MD: u32 = 1 << 6;
pub const ST_PENDING_TRAILERS_ONLY: u32 = 1 << 7;
pub const ST_TRAILERS_ONLY: u32 = 1 << 8;
pub const ST_ERROR: u32 = 1 << 9;
pub const ST_INIT_MD_RECVD: u32 = 1 << 10;
pub const ST_TRAIL_MD_RECVD: u32 = 1 << 11;
pub const ST_REQUESTED_INIT_HEADERS: u32 = 1 << 12;
pub const ST_REQUESTED_SERVER_TRAILERS: u32 = 1 << 13;
pub const ST_IN_DIRTY_QUEUE: u32 = 1 << 14;
pub const ST_CONN_BLOCKED: u32 = 1 << 15;
pub const ST_HDRS_SHIFT: u32 = 16;
pub const ST_HDRS_MASK: u32 = 0x3 << ST_HDRS_SHIFT;

pub const ST_CLIENT_UNARY_EOS: u32 =
    ST_SENT_INIT_MD | ST_SENT_TRAIL_MD | ST_EOS_SENT | ST_WRITE_CLOSED;
pub const ST_SERVER_UNARY_RECVD: u32 =
    (1 << ST_HDRS_SHIFT) | ST_INIT_MD_RECVD | ST_EOS_RECVD | ST_READ_CLOSED;

/// Infrequently used per-stream buffers (flow-control overflow / deferred
/// server trailers), boxed lazily so steady-state unary streams stay compact.
#[derive(Debug, Clone, Default)]
pub struct StreamCold {
    pub send_buf: VecDeque<u8>,
    pub pending_trailers_block: Option<(Vec<u8>, bool)>, // (hpack_block, ok_status) on server
    pub min_progress_size: u32,
}

#[repr(C)]
#[derive(Debug, Clone)]
pub struct Stream {
    pub sid: u32, // 0 = empty slot in StreamTable
    pub call_id: u32, // Client call handle (0 on server).
    pub flags: u32,
    pub buffered_recv_bytes: u32,
    pub fc: StreamFlowControl,
    pub cold: Option<Box<StreamCold>>,
    #[cfg(target_pointer_width = "32")]
    _pad: u32,
}

const _: () = assert!(std::mem::size_of::<Stream>() == 32);

impl Stream {
    #[inline]
    pub fn empty() -> Self {
        Self::new(0, 0)
    }

    #[inline]
    pub fn new(sid: u32, call_id: u32) -> Self {
        Self {
            sid,
            call_id,
            flags: 0,
            buffered_recv_bytes: 0,
            fc: StreamFlowControl::default(),
            cold: None,
            #[cfg(target_pointer_width = "32")]
            _pad: 0,
        }
    }

    #[inline(always)]
    pub fn reset_in_place(&mut self, sid: u32, call_id: u32) {
        self.sid = sid;
        self.call_id = call_id;
        self.flags = 0;
        self.buffered_recv_bytes = 0;
        self.fc.send_win_delta = 0;
        self.fc.recv_win_delta = 0;
        if self.cold.is_some() {
            self.cold = None;
        }
    }

    #[inline(always)]
    pub fn init_in_place_raw(
        &mut self,
        sid: u32,
        call_id: u32,
        flags: u32,
        buffered_recv_bytes: u32,
        send_win_delta: i32,
        recv_win_delta: i32,
    ) {
        // Callers only invoke `init_in_place_raw` on an empty (`sid == 0`) or
        // already-reset slot where `cold` is guaranteed `None`, keeping
        // `Option<Box<StreamCold>>` drop glue off unary hot paths.
        debug_assert!(self.cold.is_none());
        self.sid = sid;
        self.call_id = call_id;
        self.flags = flags;
        self.buffered_recv_bytes = buffered_recv_bytes;
        self.fc.send_win_delta = send_win_delta;
        self.fc.recv_win_delta = recv_win_delta;
    }

    #[inline(always)]
    fn flag(&self, bit: u32) -> bool {
        (self.flags & bit) != 0
    }

    #[inline(always)]
    fn set_flag(&mut self, bit: u32, v: bool) {
        if v {
            self.flags |= bit;
        } else {
            self.flags &= !bit;
        }
    }

    #[inline(always)] pub fn read_closed(&self) -> bool { self.flag(ST_READ_CLOSED) }
    #[inline(always)] pub fn set_read_closed(&mut self, v: bool) { self.set_flag(ST_READ_CLOSED, v); }
    #[inline(always)] pub fn write_closed(&self) -> bool { self.flag(ST_WRITE_CLOSED) }
    #[inline(always)] pub fn set_write_closed(&mut self, v: bool) { self.set_flag(ST_WRITE_CLOSED, v); }
    #[inline(always)] pub fn eos_sent(&self) -> bool { self.flag(ST_EOS_SENT) }
    #[inline(always)] pub fn set_eos_sent(&mut self, v: bool) { self.set_flag(ST_EOS_SENT, v); }
    #[inline(always)] pub fn eos_recvd(&self) -> bool { self.flag(ST_EOS_RECVD) }
    #[inline(always)] pub fn set_eos_recvd(&mut self, v: bool) { self.set_flag(ST_EOS_RECVD, v); }
    #[inline(always)] pub fn sent_init_md(&self) -> bool { self.flag(ST_SENT_INIT_MD) }
    #[inline(always)] pub fn set_sent_init_md(&mut self, v: bool) { self.set_flag(ST_SENT_INIT_MD, v); }
    #[inline(always)] pub fn sent_trail_md(&self) -> bool { self.flag(ST_SENT_TRAIL_MD) }
    #[inline(always)] pub fn set_sent_trail_md(&mut self, v: bool) { self.set_flag(ST_SENT_TRAIL_MD, v); }
    #[inline(always)] pub fn want_send_trail_md(&self) -> bool { self.flag(ST_WANT_SEND_TRAIL_MD) }
    #[inline(always)] pub fn set_want_send_trail_md(&mut self, v: bool) { self.set_flag(ST_WANT_SEND_TRAIL_MD, v); }
    #[inline(always)] pub fn pending_trailers_only(&self) -> bool { self.flag(ST_PENDING_TRAILERS_ONLY) }
    #[inline(always)] pub fn set_pending_trailers_only(&mut self, v: bool) { self.set_flag(ST_PENDING_TRAILERS_ONLY, v); }
    #[inline(always)] pub fn trailers_only(&self) -> bool { self.flag(ST_TRAILERS_ONLY) }
    #[inline(always)] pub fn set_trailers_only(&mut self, v: bool) { self.set_flag(ST_TRAILERS_ONLY, v); }
    #[inline(always)] pub fn error(&self) -> bool { self.flag(ST_ERROR) }
    #[inline(always)] pub fn set_error(&mut self, v: bool) { self.set_flag(ST_ERROR, v); }
    #[inline(always)] pub fn init_md_recvd(&self) -> bool { self.flag(ST_INIT_MD_RECVD) }
    #[inline(always)] pub fn set_init_md_recvd(&mut self, v: bool) { self.set_flag(ST_INIT_MD_RECVD, v); }
    #[inline(always)] pub fn trail_md_recvd(&self) -> bool { self.flag(ST_TRAIL_MD_RECVD) }
    #[inline(always)] pub fn set_trail_md_recvd(&mut self, v: bool) { self.set_flag(ST_TRAIL_MD_RECVD, v); }
    #[inline(always)] pub fn requested_init_headers(&self) -> bool { self.flag(ST_REQUESTED_INIT_HEADERS) }
    #[inline(always)] pub fn set_requested_init_headers(&mut self, v: bool) { self.set_flag(ST_REQUESTED_INIT_HEADERS, v); }
    #[inline(always)] pub fn requested_server_trailers(&self) -> bool { self.flag(ST_REQUESTED_SERVER_TRAILERS) }
    #[inline(always)] pub fn set_requested_server_trailers(&mut self, v: bool) { self.set_flag(ST_REQUESTED_SERVER_TRAILERS, v); }
    #[inline(always)] pub fn in_dirty_queue(&self) -> bool { self.flag(ST_IN_DIRTY_QUEUE) }
    #[inline(always)] pub fn set_in_dirty_queue(&mut self, v: bool) { self.set_flag(ST_IN_DIRTY_QUEUE, v); }
    #[inline(always)] pub fn in_conn_blocked(&self) -> bool { self.flag(ST_CONN_BLOCKED) }
    #[inline(always)] pub fn set_in_conn_blocked(&mut self, v: bool) { self.set_flag(ST_CONN_BLOCKED, v); }

    #[inline(always)]
    pub fn hdrs_recvd(&self) -> u8 {
        ((self.flags & ST_HDRS_MASK) >> ST_HDRS_SHIFT) as u8
    }

    #[inline(always)]
    pub fn set_hdrs_recvd(&mut self, n: u8) {
        self.flags = (self.flags & !ST_HDRS_MASK) | (((n as u32) & 0x3) << ST_HDRS_SHIFT);
    }

    #[inline(always)]
    pub fn send_buf_is_empty(&self) -> bool {
        self.cold.as_ref().is_none_or(|c| c.send_buf.is_empty())
    }

    #[inline]
    pub fn send_buf_len(&self) -> usize {
        self.cold.as_ref().map_or(0, |c| c.send_buf.len())
    }

    #[inline]
    pub fn send_buf_mut(&mut self) -> &mut VecDeque<u8> {
        &mut self
            .cold
            .get_or_insert_with(|| Box::new(StreamCold::default()))
            .send_buf
    }

    #[inline]
    pub fn set_send_buf(&mut self, buf: VecDeque<u8>) {
        if !buf.is_empty() {
            self.cold
                .get_or_insert_with(|| Box::new(StreamCold::default()))
                .send_buf = buf;
        }
    }

    #[inline]
    pub fn shrink_send_buf_if_needed(&mut self, max_cap: usize) {
        if let Some(ref mut c) = self.cold {
            if c.send_buf.is_empty() && c.send_buf.capacity() > max_cap {
                c.send_buf = VecDeque::new();
            }
        }
    }

    #[inline]
    pub fn set_pending_trailers(&mut self, block: Vec<u8>, ok_status: bool) {
        self.cold
            .get_or_insert_with(|| Box::new(StreamCold::default()))
            .pending_trailers_block = Some((block, ok_status));
    }

    #[inline]
    pub fn take_pending_trailers(&mut self) -> Option<(Vec<u8>, bool)> {
        self.cold
            .as_mut()
            .and_then(|c| c.pending_trailers_block.take())
    }

    #[inline(always)]
    pub fn is_fully_closed(&self) -> bool {
        (self.flags & (ST_READ_CLOSED | ST_WRITE_CLOSED)) == (ST_READ_CLOSED | ST_WRITE_CLOSED)
    }

    #[inline(always)]
    pub fn mark_closed(&mut self, close_r: bool, close_w: bool, is_err: bool) {
        let mut bits = 0u32;
        if close_r {
            bits |= ST_READ_CLOSED;
        }
        if close_w {
            bits |= ST_WRITE_CLOSED;
        }
        if is_err {
            bits |= ST_ERROR;
        }
        self.flags |= bits;
    }

    #[inline(always)]
    pub fn buffered_recv(&self) -> usize {
        self.buffered_recv_bytes as usize
    }

    #[inline]
    pub fn min_progress_size(&self) -> u32 {
        self.cold
            .as_ref()
            .map_or(1, |c| c.min_progress_size.max(1))
    }

    #[inline]
    pub fn set_min_progress_size(&mut self, bytes: u32) {
        if bytes <= 1 && self.cold.is_none() {
            return;
        }
        self.cold
            .get_or_insert_with(|| Box::new(StreamCold::default()))
            .min_progress_size = bytes;
    }

    #[inline]
    pub fn note_recv_for_min_progress(&mut self, bytes: u32) {
        if let Some(ref mut c) = self.cold {
            c.min_progress_size = c.min_progress_size.saturating_sub(bytes);
        }
    }
}
