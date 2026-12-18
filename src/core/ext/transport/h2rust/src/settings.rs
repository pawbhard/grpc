// Copyright 2026 gRPC authors.
// Licensed under the Apache License, Version 2.0.

//! Four-snapshot HTTP/2 SETTINGS manager mirroring `Http2SettingsManager` and
//! `Chttp2Transport.tla` (`local` / `sent` / `acked` / `peer`, at most one
//! `SETTINGS` frame in flight at a time).

use crate::config::HandshakeSettings;
use crate::types::{
    DEFAULT_HEADER_TABLE_SIZE, DEFAULT_INITIAL_WINDOW_SIZE, DEFAULT_MAX_FRAME_SIZE, ErrorCode,
    MAX_MAX_FRAME_SIZE, MAX_PREFERRED_CRYPTO_FRAME_SIZE, MAX_WINDOW_SIZE,
    MIN_PREFERRED_CRYPTO_FRAME_SIZE, Role, SETTING_ENABLE_PUSH, SETTING_GRPC_ALLOW_SECURITY_FRAME,
    SETTING_GRPC_ALLOW_TRUE_BINARY, SETTING_GRPC_PREFERRED_RECEIVE_CRYPTO_FRAME_SIZE,
    SETTING_HEADER_TABLE_SIZE, SETTING_INITIAL_WINDOW_SIZE, SETTING_MAX_CONCURRENT_STREAMS,
    SETTING_MAX_FRAME_SIZE, SETTING_MAX_HEADER_LIST_SIZE,
};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum SettingsState {
    First,
    Sending,
    Idle,
}

impl SettingsState {
    pub fn as_tla(self) -> &'static str {
        match self {
            SettingsState::First => "FIRST",
            SettingsState::Sending => "SENDING",
            SettingsState::Idle => "IDLE",
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct SettingsValues {
    pub header_table_size: u32,
    pub enable_push: bool,
    pub max_concurrent_streams: u32,
    pub initial_window_size: u32,
    pub max_frame_size: u32,
    pub max_header_list_size: u32,
    pub allow_true_binary: bool,
    pub preferred_receive_crypto_frame_size: u32,
    pub allow_security_frame: bool,
}

impl Default for SettingsValues {
    fn default() -> Self {
        Self {
            header_table_size: DEFAULT_HEADER_TABLE_SIZE,
            enable_push: true,
            max_concurrent_streams: u32::MAX,
            initial_window_size: DEFAULT_INITIAL_WINDOW_SIZE,
            max_frame_size: DEFAULT_MAX_FRAME_SIZE,
            max_header_list_size: u32::MAX,
            allow_true_binary: false,
            preferred_receive_crypto_frame_size: 0,
            allow_security_frame: false,
        }
    }
}

impl SettingsValues {
    pub fn apply(&mut self, id: u16, value: u32) -> Result<(), ErrorCode> {
        match id {
            SETTING_HEADER_TABLE_SIZE => self.header_table_size = value,
            SETTING_ENABLE_PUSH => match value {
                0 => self.enable_push = false,
                1 => self.enable_push = true,
                _ => return Err(ErrorCode::ProtocolError),
            },
            SETTING_MAX_CONCURRENT_STREAMS => self.max_concurrent_streams = value,
            SETTING_INITIAL_WINDOW_SIZE => {
                if value as i64 > MAX_WINDOW_SIZE {
                    return Err(ErrorCode::FlowControlError);
                }
                self.initial_window_size = value;
            }
            SETTING_MAX_FRAME_SIZE => {
                if !(DEFAULT_MAX_FRAME_SIZE..=MAX_MAX_FRAME_SIZE).contains(&value) {
                    return Err(ErrorCode::ProtocolError);
                }
                self.max_frame_size = value;
            }
            SETTING_MAX_HEADER_LIST_SIZE => self.max_header_list_size = value,
            SETTING_GRPC_ALLOW_TRUE_BINARY => match value {
                0 => self.allow_true_binary = false,
                1 => self.allow_true_binary = true,
                _ => return Err(ErrorCode::ProtocolError),
            },
            SETTING_GRPC_PREFERRED_RECEIVE_CRYPTO_FRAME_SIZE => {
                self.preferred_receive_crypto_frame_size = value.clamp(
                    MIN_PREFERRED_CRYPTO_FRAME_SIZE,
                    MAX_PREFERRED_CRYPTO_FRAME_SIZE,
                );
            }
            SETTING_GRPC_ALLOW_SECURITY_FRAME => match value {
                0 => self.allow_security_frame = false,
                1 => self.allow_security_frame = true,
                _ => return Err(ErrorCode::ProtocolError),
            },
            _ => {} // Unknown settings MUST be ignored (RFC 9113 Section 6.5.2).
        }
        Ok(())
    }

    pub fn diff(&self, is_first: bool, old: &SettingsValues) -> Vec<(u16, u32)> {
        let mut out = Vec::new();
        if is_first || self.header_table_size != old.header_table_size {
            if self.header_table_size != old.header_table_size {
                out.push((SETTING_HEADER_TABLE_SIZE, self.header_table_size));
            }
        }
        if self.enable_push != old.enable_push {
            out.push((SETTING_ENABLE_PUSH, u32::from(self.enable_push)));
        }
        if self.max_concurrent_streams != old.max_concurrent_streams {
            out.push((SETTING_MAX_CONCURRENT_STREAMS, self.max_concurrent_streams));
        }
        if is_first || self.initial_window_size != old.initial_window_size {
            out.push((SETTING_INITIAL_WINDOW_SIZE, self.initial_window_size));
        }
        if self.max_frame_size != old.max_frame_size {
            out.push((SETTING_MAX_FRAME_SIZE, self.max_frame_size));
        }
        if self.max_header_list_size != old.max_header_list_size {
            out.push((SETTING_MAX_HEADER_LIST_SIZE, self.max_header_list_size));
        }
        if self.allow_true_binary != old.allow_true_binary {
            out.push((SETTING_GRPC_ALLOW_TRUE_BINARY, u32::from(self.allow_true_binary)));
        }
        if self.preferred_receive_crypto_frame_size != old.preferred_receive_crypto_frame_size
            && self.preferred_receive_crypto_frame_size != 0
        {
            out.push((
                SETTING_GRPC_PREFERRED_RECEIVE_CRYPTO_FRAME_SIZE,
                self.preferred_receive_crypto_frame_size,
            ));
        }
        if self.allow_security_frame != old.allow_security_frame {
            out.push((
                SETTING_GRPC_ALLOW_SECURITY_FRAME,
                u32::from(self.allow_security_frame),
            ));
        }
        out
    }
}

#[repr(C)]
#[derive(Debug, Clone)]
pub struct SettingsManager {
    pub peer: SettingsValues,
    pub acked: SettingsValues,
    pub pending_acks: u32,
    pub state: SettingsState,
    pub dirty: bool,
    pub local: SettingsValues,
    pub sent: SettingsValues,
}

impl SettingsManager {
    pub fn new(role: Role, local: SettingsValues, init_window_for_peer_and_acked: u32) -> Self {
        let mut base = SettingsValues {
            initial_window_size: init_window_for_peer_and_acked,
            ..SettingsValues::default()
        };
        if role == Role::Client {
            base.enable_push = true;
        }
        Self {
            state: SettingsState::First,
            local,
            sent: base,
            acked: base,
            peer: base,
            pending_acks: 0,
            dirty: true,
        }
    }

    pub fn from_handshake(local: SettingsValues, hs: &HandshakeSettings) -> Self {
        let mut sent = SettingsValues::default();
        sent.initial_window_size = hs.sent_init_win;
        sent.max_concurrent_streams = hs.sent_max_conc;
        sent.max_frame_size = hs.sent_max_frame;
        sent.enable_push = local.enable_push;
        sent.header_table_size = local.header_table_size;
        sent.max_header_list_size = local.max_header_list_size;
        sent.allow_true_binary = local.allow_true_binary;
        sent.preferred_receive_crypto_frame_size = local.preferred_receive_crypto_frame_size;
        sent.allow_security_frame = local.allow_security_frame;

        let mut peer = SettingsValues::default();
        peer.initial_window_size = hs.peer_init_win;
        peer.max_concurrent_streams = hs.peer_max_conc;
        peer.max_frame_size = hs.peer_max_frame;
        peer.header_table_size = hs.peer_header_table_size;
        peer.allow_true_binary = hs.peer_allow_true_binary;
        peer.preferred_receive_crypto_frame_size = hs.peer_preferred_crypto_frame_size;
        peer.allow_security_frame = hs.peer_allow_security_frame;

        let dirty = local != sent;
        Self {
            state: SettingsState::Sending,
            local,
            sent,
            acked: SettingsValues::default(),
            peer,
            pending_acks: 1, // Must ACK the peer's initial SETTINGS from handshake.
            dirty,
        }
    }

    #[inline]
    pub fn maybe_send_update(&mut self) -> Option<Vec<(u16, u32)>> {
        if !self.dirty && self.state != SettingsState::First {
            return None;
        }
        match self.state {
            SettingsState::Sending => None,
            SettingsState::Idle => {
                if self.local == self.sent {
                    self.dirty = false;
                    return None;
                }
                let entries = self.local.diff(false, &self.sent);
                self.sent = self.local;
                self.state = SettingsState::Sending;
                self.dirty = false;
                Some(entries)
            }
            SettingsState::First => {
                let entries = self.local.diff(true, &self.sent);
                self.sent = self.local;
                self.state = SettingsState::Sending;
                self.dirty = false;
                Some(entries)
            }
        }
    }

    pub fn recv_ack(&mut self) -> Result<(), ErrorCode> {
        if self.state != SettingsState::Sending {
            return Err(ErrorCode::ProtocolError);
        }
        self.state = SettingsState::Idle;
        self.acked = self.sent;
        Ok(())
    }

    pub fn recv_peer(&mut self, entries: &[(u16, u32)]) -> Result<i64, ErrorCode> {
        let mut incoming = self.peer;
        let old_win = incoming.initial_window_size as i64;
        for &(id, val) in entries {
            incoming.apply(id, val)?;
        }
        let delta = incoming.initial_window_size as i64 - old_win;
        self.peer = incoming;
        self.pending_acks += 1;
        Ok(delta)
    }

    pub fn sent_initial(&self) -> bool {
        self.state != SettingsState::First
    }
}
