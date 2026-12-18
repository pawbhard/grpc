// Copyright 2026 gRPC authors.
// Licensed under the Apache License, Version 2.0.

//! Core HTTP/2 & gRPC transport types mirroring `doc/core/chttp2_tla/Http2Types.tla`.

pub const CLIENT_PREFACE: &[u8; 24] = b"PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
pub const FRAME_HEADER_LEN: usize = 9;
pub const MAX_STREAM_ID: u32 = (1 << 31) - 1;
pub const MAX_WINDOW_SIZE: i64 = (1 << 31) - 1;
pub const DEFAULT_INITIAL_WINDOW_SIZE: u32 = 65_535;
pub const DEFAULT_MAX_FRAME_SIZE: u32 = 16_384;
pub const MAX_MAX_FRAME_SIZE: u32 = 16_777_215;
pub const DEFAULT_HEADER_TABLE_SIZE: u32 = 4_096;

// Wire frame types (RFC 9113 Section 6).
pub const FRAME_DATA: u8 = 0x0;
pub const FRAME_HEADERS: u8 = 0x1;
pub const FRAME_PRIORITY: u8 = 0x2;
pub const FRAME_RST_STREAM: u8 = 0x3;
pub const FRAME_SETTINGS: u8 = 0x4;
pub const FRAME_PUSH_PROMISE: u8 = 0x5;
pub const FRAME_PING: u8 = 0x6;
pub const FRAME_GOAWAY: u8 = 0x7;
pub const FRAME_WINDOW_UPDATE: u8 = 0x8;
pub const FRAME_CONTINUATION: u8 = 0x9;
pub const FRAME_SECURITY: u8 = 0xC8;

// Wire flags.
pub const FLAG_ACK: u8 = 0x1;
pub const FLAG_END_STREAM: u8 = 0x1;
pub const FLAG_END_HEADERS: u8 = 0x4;
pub const FLAG_PADDED: u8 = 0x8;
pub const FLAG_PRIORITY: u8 = 0x20;

// Wire SETTINGS IDs (RFC 9113 Section 6.5.2 + gRPC extension).
pub const SETTING_HEADER_TABLE_SIZE: u16 = 0x1;
pub const SETTING_ENABLE_PUSH: u16 = 0x2;
pub const SETTING_MAX_CONCURRENT_STREAMS: u16 = 0x3;
pub const SETTING_INITIAL_WINDOW_SIZE: u16 = 0x4;
pub const SETTING_MAX_FRAME_SIZE: u16 = 0x5;
pub const SETTING_MAX_HEADER_LIST_SIZE: u16 = 0x6;
pub const SETTING_GRPC_ALLOW_TRUE_BINARY: u16 = 0xFE03;
pub const SETTING_GRPC_PREFERRED_RECEIVE_CRYPTO_FRAME_SIZE: u16 = 0xFE04;
pub const SETTING_GRPC_ALLOW_SECURITY_FRAME: u16 = 0xFE05;

pub const MIN_PREFERRED_CRYPTO_FRAME_SIZE: u32 = 16_384;
pub const MAX_PREFERRED_CRYPTO_FRAME_SIZE: u32 = 0x7fff_ffff;

// Timer IDs emitted to C++ EventEngine.
pub const TIMER_SETTINGS_ACK: u32 = 1;
pub const TIMER_GRACEFUL_GOAWAY: u32 = 2;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Role {
    Client,
    Server,
}

impl Role {
    pub fn as_tla(self) -> &'static str {
        match self {
            Role::Client => "cli",
            Role::Server => "srv",
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u32)]
pub enum ErrorCode {
    NoError = 0x0,
    ProtocolError = 0x1,
    InternalError = 0x2,
    FlowControlError = 0x3,
    SettingsTimeout = 0x4,
    StreamClosed = 0x5,
    FrameSizeError = 0x6,
    RefusedStream = 0x7,
    Cancel = 0x8,
    CompressionError = 0x9,
    ConnectError = 0xa,
    EnhanceYourCalm = 0xb,
}

impl ErrorCode {
    pub fn from_u32(v: u32) -> Self {
        match v {
            0x0 => ErrorCode::NoError,
            0x1 => ErrorCode::ProtocolError,
            0x2 => ErrorCode::InternalError,
            0x3 => ErrorCode::FlowControlError,
            0x4 => ErrorCode::SettingsTimeout,
            0x5 => ErrorCode::StreamClosed,
            0x6 => ErrorCode::FrameSizeError,
            0x7 => ErrorCode::RefusedStream,
            0x8 => ErrorCode::Cancel,
            0x9 => ErrorCode::CompressionError,
            0xa => ErrorCode::ConnectError,
            0xb => ErrorCode::EnhanceYourCalm,
            _ => ErrorCode::InternalError,
        }
    }

    pub fn as_tla(self) -> &'static str {
        match self {
            ErrorCode::NoError => "NO_ERROR",
            ErrorCode::ProtocolError => "PROTOCOL_ERROR",
            ErrorCode::FlowControlError => "FLOW_CONTROL_ERROR",
            ErrorCode::RefusedStream => "REFUSED_STREAM",
            ErrorCode::Cancel => "CANCEL",
            ErrorCode::EnhanceYourCalm => "ENHANCE_YOUR_CALM",
            _ => "PROTOCOL_ERROR",
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ConnState {
    Open,
    Closed,
}

impl ConnState {
    pub fn as_tla(self) -> &'static str {
        match self {
            ConnState::Open => "OPEN",
            ConnState::Closed => "CLOSED",
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum Frame {
    Settings {
        ack: bool,
        entries: Vec<(u16, u32)>,
    },
    Ping {
        ack: bool,
        opaque: u64,
    },
    Headers {
        sid: u32,
        end_stream: bool,
        block: Vec<u8>,
    },
    Data {
        sid: u32,
        end_stream: bool,
        pad_bytes: u16,
        payload: Vec<u8>,
    },
    RstStream {
        sid: u32,
        code: u32,
    },
    WindowUpdate {
        sid: u32,
        delta: u32,
    },
    GoAway {
        last_sid: u32,
        code: u32,
        debug: Vec<u8>,
    },
    Security {
        payload: Vec<u8>,
    },
    Unknown,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum Effect {
    PeerSettings {
        max_concurrent_streams: u32,
        header_table_size: u32,
        allow_true_binary: bool,
        preferred_receive_crypto_frame_size: u32,
        allow_security_frame: bool,
    },
    AckedHeaderTableSize {
        header_table_size: u32,
        acked_init_win: u32,
    },
    IncomingStream {
        sid: u32,
        end_stream: bool,
        block: Vec<u8>,
    },
    NeedClientInitHeaders {
        call_id: u32,
        sid: u32,
    },
    RecvHeaders {
        id: u32,
        end_stream: bool,
        is_trailers: bool,
        trailers_only: bool,
        discard_only: bool,
        block: Vec<u8>,
    },
    RecvData {
        id: u32,
        end_stream: bool,
        payload: Vec<u8>,
    },
    NeedServerTrailers {
        sid: u32,
    },
    StreamClosed {
        id: u32,
        error_code: u32,
        is_error: bool,
        unseen: bool,
        not_sent_on_wire: bool,
    },
    StreamWritable {
        id: u32,
    },
    GoAwayReceived {
        last_sid: u32,
        error_code: u32,
        debug: Vec<u8>,
    },
    PingAck {
        opaque: u64,
    },
    PingReceived {
        opaque: u64,
    },
    SetTimer {
        timer_id: u32,
        duration_ms: u64,
    },
    CancelTimer {
        timer_id: u32,
    },
    TransportClosed {
        error_code: u32,
        is_error: bool,
    },
    RequestPing,
    SecurityFrame {
        payload: Vec<u8>,
    },
    StreamIdsExhausted,
}
