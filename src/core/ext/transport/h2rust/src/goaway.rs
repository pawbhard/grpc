// Copyright 2026 gRPC authors.
// Licensed under the Apache License, Version 2.0.

//! Two-phase graceful GOAWAY state machine mirroring `GracefulGoaway` and
//! `Chttp2Transport.tla` (`NONE` -> `GRACEFUL` -> `FINAL_SCHEDULED` -> `FINAL_SENT`).

use crate::types::MAX_STREAM_ID;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum GoawaySentState {
    None,
    Graceful,
    FinalScheduled,
    FinalSent,
}

impl GoawaySentState {
    pub fn as_tla(self) -> &'static str {
        match self {
            GoawaySentState::None => "NONE",
            GoawaySentState::Graceful => "GRACEFUL",
            GoawaySentState::FinalScheduled => "FINAL_SCHEDULED",
            GoawaySentState::FinalSent => "FINAL_SENT",
        }
    }
}

#[repr(C)]
#[derive(Debug, Clone)]
pub struct GoawayManager {
    pub sent_state: GoawaySentState,
    pub recvd: bool,
    pub sent_last_id: u32,
    pub scheduled_error_code: u32,
    pub recvd_last_id: u32,
    pub graceful_ping_opaque: Option<u64>,
    pub scheduled_debug: Vec<u8>,
}

impl Default for GoawayManager {
    fn default() -> Self {
        Self {
            sent_state: GoawaySentState::None,
            sent_last_id: MAX_STREAM_ID,
            scheduled_error_code: 0,
            graceful_ping_opaque: None,
            scheduled_debug: Vec::new(),
            recvd: false,
            recvd_last_id: MAX_STREAM_ID,
        }
    }
}

impl GoawayManager {
    pub fn start_graceful(&mut self, ping_opaque: u64) -> bool {
        self.start_graceful_with_debug(ping_opaque, &[])
    }

    pub fn start_graceful_with_debug(&mut self, ping_opaque: u64, debug: &[u8]) -> bool {
        if self.sent_state != GoawaySentState::None {
            return false;
        }
        self.sent_state = GoawaySentState::Graceful;
        self.sent_last_id = MAX_STREAM_ID;
        self.graceful_ping_opaque = Some(ping_opaque);
        self.scheduled_debug = debug[..debug.len().min(256)].to_vec();
        true
    }

    pub fn schedule_final(&mut self, error_code: u32) -> bool {
        self.schedule_final_with_debug(error_code, &[])
    }

    pub fn schedule_final_with_debug(&mut self, error_code: u32, debug: &[u8]) -> bool {
        if matches!(
            self.sent_state,
            GoawaySentState::None | GoawaySentState::Graceful
        ) {
            self.sent_state = GoawaySentState::FinalScheduled;
            self.scheduled_error_code = error_code;
            if !debug.is_empty() {
                self.scheduled_debug = debug[..debug.len().min(256)].to_vec();
            }
            true
        } else {
            false
        }
    }

    pub fn on_ping_ack(&mut self, opaque: u64) -> bool {
        if self.sent_state == GoawaySentState::Graceful
            && self.graceful_ping_opaque == Some(opaque)
        {
            self.sent_state = GoawaySentState::FinalScheduled;
            self.scheduled_error_code = 0;
            true
        } else {
            false
        }
    }

    pub fn on_final_sent(&mut self, last_sid: u32) {
        self.sent_state = GoawaySentState::FinalSent;
        self.sent_last_id = last_sid;
    }

    pub fn is_final(&self) -> bool {
        matches!(
            self.sent_state,
            GoawaySentState::FinalScheduled | GoawaySentState::FinalSent
        )
    }

    pub fn on_received(&mut self, last_sid: u32) -> u32 {
        let new_last = if self.recvd {
            self.recvd_last_id.min(last_sid)
        } else {
            last_sid
        };
        self.recvd = true;
        self.recvd_last_id = new_last;
        new_last
    }
}
