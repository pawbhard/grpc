// Copyright 2026 gRPC authors.
// Licensed under the Apache License, Version 2.0.

//! Typed `Http2Config` with RFC 9113 clamping (modeled on `grpc` 0.10.0 `http2_config.rs`).

use crate::types::{
    DEFAULT_HEADER_TABLE_SIZE, DEFAULT_INITIAL_WINDOW_SIZE, DEFAULT_MAX_FRAME_SIZE,
    MAX_MAX_FRAME_SIZE, MAX_WINDOW_SIZE, Role,
};

#[derive(Debug, Clone)]
pub struct HandshakeSettings {
    pub sent_init_win: u32,
    pub sent_max_conc: u32,
    pub sent_max_frame: u32,
    pub peer_init_win: u32,
    pub peer_max_conc: u32,
    pub peer_max_frame: u32,
    pub peer_header_table_size: u32,
    pub peer_allow_true_binary: bool,
    pub peer_preferred_crypto_frame_size: u32,
    pub peer_allow_security_frame: bool,
}

#[derive(Debug, Clone)]
pub struct Http2Config {
    pub role: Role,
    pub init_conn_window: u32,
    pub init_stream_window: u32,
    pub max_frame_size: u32,
    pub max_concurrent_streams: u32,
    pub max_header_list_size: u32,
    pub header_table_size: u32,
    pub allow_true_binary: bool,
    pub allow_security_frame: bool,
    pub max_security_frame_size: u32,
    pub preferred_receive_crypto_frame_size: u32,
    pub ack_pings: bool,
    pub init_streams_before_ack: u32,
    pub max_concurrent_streams_overload_protection: bool,
    pub max_deallocating_streams: u32,
    pub max_requests_per_read: u32,
    pub ping_on_rst_stream_percent: u8,
    pub initial_sequence_number: u32,
    pub settings_timeout_ms: u64,
    pub graceful_goaway_timeout_ms: u64,
    pub handshake: Option<HandshakeSettings>,
}

impl Http2Config {
    pub fn default_for(role: Role) -> Self {
        Self {
            role,
            init_conn_window: DEFAULT_INITIAL_WINDOW_SIZE,
            init_stream_window: DEFAULT_INITIAL_WINDOW_SIZE,
            max_frame_size: DEFAULT_MAX_FRAME_SIZE,
            max_concurrent_streams: if role == Role::Client { 0 } else { u32::MAX },
            max_header_list_size: 16 * 1024,
            header_table_size: DEFAULT_HEADER_TABLE_SIZE,
            allow_true_binary: true,
            allow_security_frame: false,
            max_security_frame_size: DEFAULT_MAX_FRAME_SIZE,
            preferred_receive_crypto_frame_size: 0,
            ack_pings: true,
            init_streams_before_ack: u32::MAX,
            max_concurrent_streams_overload_protection: true,
            max_deallocating_streams: 0,
            max_requests_per_read: 32,
            ping_on_rst_stream_percent: 1,
            initial_sequence_number: 0,
            settings_timeout_ms: 0,
            graceful_goaway_timeout_ms: 20_000,
            handshake: None,
        }
    }

    pub fn clamp(mut self) -> Self {
        self.init_conn_window = self
            .init_conn_window
            .clamp(DEFAULT_INITIAL_WINDOW_SIZE, MAX_WINDOW_SIZE as u32);
        self.init_stream_window = self.init_stream_window.min(MAX_WINDOW_SIZE as u32);
        self.max_frame_size = self
            .max_frame_size
            .clamp(DEFAULT_MAX_FRAME_SIZE, MAX_MAX_FRAME_SIZE);
        self.max_security_frame_size = self.max_security_frame_size.min(DEFAULT_MAX_FRAME_SIZE);
        if self.preferred_receive_crypto_frame_size != 0 {
            self.preferred_receive_crypto_frame_size = self
                .preferred_receive_crypto_frame_size
                .clamp(
                    crate::types::MIN_PREFERRED_CRYPTO_FRAME_SIZE,
                    crate::types::MAX_PREFERRED_CRYPTO_FRAME_SIZE,
                );
        }
        if self.role == Role::Client {
            self.max_concurrent_streams = 0;
        }
        if let Some(hs) = self.handshake.as_mut() {
            hs.sent_init_win = hs.sent_init_win.min(MAX_WINDOW_SIZE as u32);
            hs.sent_max_frame = hs
                .sent_max_frame
                .clamp(DEFAULT_MAX_FRAME_SIZE, MAX_MAX_FRAME_SIZE);
            hs.peer_init_win = hs.peer_init_win.min(MAX_WINDOW_SIZE as u32);
            hs.peer_max_frame = hs
                .peer_max_frame
                .clamp(DEFAULT_MAX_FRAME_SIZE, MAX_MAX_FRAME_SIZE);
        }
        self
    }

    /// Unclamped constructor for small-window unit/TLA+ trace tests.
    #[cfg(test)]
    pub fn new_test(role: Role) -> Self {
        Self {
            role,
            init_conn_window: 2,
            init_stream_window: 1,
            max_frame_size: 16_384,
            max_concurrent_streams: if role == Role::Client { 0 } else { 1 },
            max_header_list_size: 16 * 1024,
            header_table_size: DEFAULT_HEADER_TABLE_SIZE,
            allow_true_binary: true,
            allow_security_frame: false,
            max_security_frame_size: DEFAULT_MAX_FRAME_SIZE,
            preferred_receive_crypto_frame_size: 0,
            ack_pings: true,
            init_streams_before_ack: 1,
            max_concurrent_streams_overload_protection: false,
            max_deallocating_streams: 0,
            max_requests_per_read: 32,
            ping_on_rst_stream_percent: 0,
            initial_sequence_number: 0,
            settings_timeout_ms: 0,
            graceful_goaway_timeout_ms: 20_000,
            handshake: None,
        }
    }
}
