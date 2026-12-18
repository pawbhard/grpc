// Copyright 2026 gRPC authors.
// Licensed under the Apache License, Version 2.0.

//! Connection- and stream-level HTTP/2 flow control (RFC 9113 §5.2, §6.9).
//!
//! Uses CHTTP2's delta representation for streams:
//!   effective_send_window = send_win_delta + peer_initial_window_size
//!   effective_recv_window = recv_win_delta + acked_initial_window_size
//! Effective send/recv windows MAY go negative when `INITIAL_WINDOW_SIZE` shrinks.
//! Flow-control overflow checks apply ONLY when `len > 0` (so `DATA(0, END_STREAM)`
//! is always allowed, even under a negative window).

use crate::types::{DEFAULT_INITIAL_WINDOW_SIZE, ErrorCode, MAX_WINDOW_SIZE};

#[repr(C)]
#[derive(Debug, Clone)]
pub struct ConnFlowControl {
    pub send_win: i64,
    pub recv_win: i64,
    pub target_recv_win: i64,
}

impl ConnFlowControl {
    pub fn new(init_conn_window: u32) -> Self {
        let w = init_conn_window as i64;
        Self {
            send_win: DEFAULT_INITIAL_WINDOW_SIZE as i64,
            recv_win: DEFAULT_INITIAL_WINDOW_SIZE as i64,
            target_recv_win: w,
        }
    }

    /// For tests where both sides start with an identical custom window.
    #[cfg(test)]
    pub fn new_symmetric(w: i64) -> Self {
        Self {
            send_win: w,
            recv_win: w,
            target_recv_win: w,
        }
    }

    pub fn on_send_data(&mut self, len: usize) {
        self.send_win -= len as i64;
    }

    pub fn check_and_consume_recv(&mut self, len: usize) -> Result<(), ErrorCode> {
        let n = len as i64;
        if n > 0 && n > self.recv_win {
            return Err(ErrorCode::FlowControlError);
        }
        self.recv_win -= n;
        Ok(())
    }

    pub fn check_recv(&self, len: usize) -> Result<(), ErrorCode> {
        let n = len as i64;
        if n > 0 && n > self.recv_win {
            return Err(ErrorCode::FlowControlError);
        }
        Ok(())
    }

    pub fn on_recv_window_update(&mut self, delta: u32) -> Result<(), ErrorCode> {
        if delta == 0 {
            return Err(ErrorCode::ProtocolError);
        }
        let next = self.send_win + delta as i64;
        if next > MAX_WINDOW_SIZE {
            return Err(ErrorCode::FlowControlError);
        }
        self.send_win = next;
        Ok(())
    }

    #[inline(always)]
    pub fn effective_target_recv_win(&self, buffered_recv_bytes: u64) -> i64 {
        (self.target_recv_win - buffered_recv_bytes.min(MAX_WINDOW_SIZE as u64) as i64).max(0)
    }

    /// Fast inline CL-1 check avoiding out-of-line `flush_conn_window_update`
    /// on 99.9% of steady-state write flushes.
    #[inline(always)]
    pub fn needs_window_update(&self, writing_anyway: bool, buffered_recv_bytes: u64) -> bool {
        let target = self.effective_target_recv_win(buffered_recv_bytes);
        if self.recv_win >= target {
            return false;
        }
        if self.recv_win <= self.target_recv_win / 2 {
            return true;
        }
        if writing_anyway {
            let deficit = target - self.recv_win;
            let min_opportunistic = (self.target_recv_win / 8).min(16_384).max(1);
            return deficit >= min_opportunistic;
        }
        false
    }

    /// Returns a connection-level `WINDOW_UPDATE` delta when `recv_win` is below
    /// effective target (target minus unconsumed received bytes).
    pub fn maybe_send_update(&mut self, writing_anyway: bool, buffered_recv_bytes: u64) -> u32 {
        let target = self.effective_target_recv_win(buffered_recv_bytes);
        if self.recv_win >= target {
            return 0;
        }
        let deficit = target - self.recv_win;
        let min_opportunistic = (self.target_recv_win / 8).min(16_384).max(1);
        if (writing_anyway && deficit >= min_opportunistic)
            || self.recv_win <= self.target_recv_win / 2
        {
            let u = deficit.min(MAX_WINDOW_SIZE) as u32;
            self.recv_win += u as i64;
            u
        } else {
            0
        }
    }
}

#[derive(Debug, Clone, Copy, Default)]
pub struct StreamFlowControl {
    pub send_win_delta: i32,
    pub recv_win_delta: i32,
}

impl StreamFlowControl {
    #[inline(always)]
    pub fn send_window(&self, peer_init_win: u32) -> i64 {
        self.send_win_delta as i64 + peer_init_win as i64
    }

    #[inline(always)]
    pub fn recv_window(&self, acked_init_win: u32) -> i64 {
        self.recv_win_delta as i64 + acked_init_win as i64
    }

    #[inline(always)]
    pub fn on_send_data(&mut self, len: usize) {
        self.send_win_delta = (self.send_win_delta as i64 - len as i64) as i32;
    }

    #[inline(always)]
    pub fn on_recv_data(&mut self, len: usize, acked_init_win: u32) -> Result<(), ErrorCode> {
        let n = len as i64;
        if n > 0 && n > self.recv_window(acked_init_win) {
            return Err(ErrorCode::FlowControlError);
        }
        self.recv_win_delta = (self.recv_win_delta as i64 - n) as i32;
        Ok(())
    }

    pub fn on_recv_window_update(
        &mut self,
        delta: u32,
        peer_init_win: u32,
    ) -> Result<(), ErrorCode> {
        if delta == 0 {
            return Err(ErrorCode::ProtocolError);
        }
        let next = self.send_window(peer_init_win) + delta as i64;
        if next > MAX_WINDOW_SIZE {
            return Err(ErrorCode::FlowControlError);
        }
        self.send_win_delta = (self.send_win_delta as i64 + delta as i64) as i32;
        Ok(())
    }

    /// Computes a stream `WINDOW_UPDATE` delta restoring `recv_win_delta` toward
    /// `min_progress_size` when `acked_init_win == 0`, matching CHTTP2's
    /// `SetMinProgressSize` to avoid 1-byte/RTT livelock under memory pressure.
    pub fn maybe_send_update(
        &mut self,
        acked_init_win: u32,
        buffered: usize,
        min_progress_size: u32,
        force: bool,
    ) -> u32 {
        let init = acked_init_win as i64;
        let min_progress = if init == 0 {
            (min_progress_size.max(1) as i64).min(MAX_WINDOW_SIZE)
        } else {
            0
        };
        let target_delta = min_progress - buffered as i64;
        let deficit = target_delta - self.recv_win_delta as i64;
        if deficit <= 0 {
            return 0;
        }
        let max_allowed = MAX_WINDOW_SIZE - self.recv_window(acked_init_win);
        if max_allowed <= 0 {
            return 0;
        }
        let threshold = (init / 2).max(1);
        if force || deficit >= threshold || self.recv_window(acked_init_win) <= 0 {
            let u = deficit.min(max_allowed).min(MAX_WINDOW_SIZE) as u32;
            self.recv_win_delta = (self.recv_win_delta as i64 + u as i64) as i32;
            u
        } else {
            0
        }
    }
}
