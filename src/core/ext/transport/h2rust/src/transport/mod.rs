// Copyright 2026 gRPC authors.
// Licensed under the Apache License, Version 2.0.

//! Sans-I/O HTTP/2 transport state machine implementing `Chttp2Transport.tla`
//! 1-to-1. Zero async runtime, zero I/O, zero external crates.

mod client;
mod read_path;
mod server;
mod stream_table;
mod write_path;

pub use stream_table::{CallToSidTable, ColdDeque, FxHasher, LazyOutBuf, SeededFxBuildHasher, StreamTable};
use stream_table::{FastHashMap, FastHashSet};

use std::collections::VecDeque;
use std::ops::{Deref, DerefMut};

use crate::config::Http2Config;
use crate::flow_control::ConnFlowControl;
use crate::frame::{FrameDecoder, encode_goaway, encode_ping, encode_security_frame};
use crate::goaway::{GoawayManager, GoawaySentState};
use crate::settings::{SettingsManager, SettingsValues};
use crate::stream::{ST_SENT_INIT_MD, ST_WANT_SEND_TRAIL_MD, ST_WRITE_CLOSED, Stream};
use crate::trace::Tracer;
use crate::trace_ev;
use crate::types::{
    ConnState, DEFAULT_INITIAL_WINDOW_SIZE, Effect, ErrorCode, Frame, MAX_STREAM_ID, Role,
    TIMER_GRACEFUL_GOAWAY, TIMER_SETTINGS_ACK,
};

const MAX_RETAINED_BUF_CAP: usize = 64 * 1024;
const STREAM_WRITE_QUANTUM: usize = 64 * 1024;
const MAX_PENDING_PING_ACKS: usize = 64;
const MAX_PENDING_SETTINGS_ACKS: u32 = 64;
const MAX_DEFERRED_FRAMES: usize = 256;
const MAX_DEFERRED_BYTES: usize = 4 * 1024 * 1024;
const MAX_RAPID_RESET_STRIKES: u32 = 1000;
const MAX_EMPTY_DATA_FRAMES: u32 = 16_384;
pub const PAUSE_PENDING_INDUCED_FRAMES: u32 = 10_000;
const HARD_MAX_PENDING_INDUCED_FRAMES: u32 = 20_000;
pub const OUTBUF_PREFIX_LEN: usize = 32;
const OUTBUF_CAP_OFF: usize = 24;
/// Matches `GRPC_SLICE_INLINED_SIZE` in `include/grpc/impl/slice_type.h`:
/// `sizeof(size_t) + sizeof(uint8_t*) - 1 + sizeof(void*)` = `3 * size_of::<usize>() - 1`
/// (23 B on 64-bit, 11 B on 32-bit).
pub const GRPC_SLICE_INLINED_SIZE: usize = 3 * core::mem::size_of::<usize>() - 1;
/// Max payload length (after 5-byte gRPC LPM header) eligible for wait-free
/// inline `fast0` delivery (18 B on 64-bit, 6 B on 32-bit).
pub const FAST0_MAX_BYTES: usize = GRPC_SLICE_INLINED_SIZE - 5;

pub enum ZcEmitHeader<'a> {
    Owned(*mut u8, usize),
    Inline(&'a [u8]),
}
const OUTBUF_POOL_CAP: usize = 16 * 1024;
const OUTBUF_POOL_MAX_PER_THREAD: usize = 8;
const OUTBUF_POOL_LARGE_CAP: usize = 64 * 1024;
const OUTBUF_POOL_LARGE_MAX_PER_THREAD: usize = 4;
const CALL_TO_SID_NONEMPTY: u8 = 1 << 0;
const CALL_TO_SID_HAS_OFFSET: u8 = 1 << 1;
const CALL_TO_SID_NEEDS_RESYNC: u8 = 1 << 2;
const OUTBUF_STATE_CLIENT_PREFACE_SENT: u8 = 1 << 0;
const OUTBUF_STATE_HAS_PING_RESET: u8 = 1 << 1;
pub const H2RUST_TAKE_FLAG_PING_RESET: u8 = 0x40;
pub const INLINE_STREAM_SLOTS: usize = 256;
const INLINE_STREAM_MASK: usize = INLINE_STREAM_SLOTS - 1;
const FAST_CLIENT_UNARY_OK: u8 = 1 << 0;
const FAST_SERVER_UNARY_OK: u8 = 1 << 1;
const FAST_CLIENT_SEND_OK: u8 = 1 << 2;
const FAST_SERVER_SEND_OK: u8 = 1 << 3;
const FAST_CLIENT_RECV_OK: u8 = 1 << 4;
const FAST_SERVER_RECV_OK: u8 = 1 << 5;
const FAST_READ_CLEAN: u8 = 1 << 6;
const FAST_HAS_RAPID_RESET_STRIKES: u8 = 1 << 7;
const ST_STREAM_SEND_MASK: u32 = ST_WRITE_CLOSED | ST_WANT_SEND_TRAIL_MD | ST_SENT_INIT_MD;


/// Zero-copy borrowed event delivered synchronously from `feed_bytes_cb`.
pub enum BorrowedEvent<'a> {
    IncomingStream {
        sid: u32,
        end_stream: bool,
        block: &'a [u8],
    },
    RecvHeaders {
        id: u32,
        end_stream: bool,
        is_trailers: bool,
        trailers_only: bool,
        discard_only: bool,
        block: &'a [u8],
    },
    RecvData {
        id: u32,
        end_stream: bool,
        stream_rem_win: u32,
        conn_rem_win: u32,
        payload: &'a [u8],
    },
    UnaryRequest {
        sid: u32,
        hdr_block: &'a [u8],
        data_payload: &'a [u8],
    },
    UnaryResponse {
        id: u32,
        init_block: &'a [u8],
        data_payload: &'a [u8],
        trail_block: &'a [u8],
    },
    AckedHeaderTableSize {
        header_table_size: u32,
        acked_init_win: u32,
    },
}


#[cfg(all(target_pointer_width = "64", unix))]
const _: () = {
    assert!(std::mem::size_of::<StreamTable>() == 24);
    assert!(std::mem::size_of::<CallToSidTable>() == 16);
    assert!(std::mem::size_of::<Tracer>() == 8);
    assert!(std::mem::size_of::<ColdDeque<u32>>() == 8);
};

#[repr(C)]
pub struct TransportCore {
    // --- Cache line 0 (0..64): ultra-hot wire buffer, StreamTable, Tracer, cached peer frame/win ---
    pub outbuf: LazyOutBuf,
    pub streams: StreamTable,
    pub tracer: Tracer,
    pub fast_peer_max_frame: u32,
    pub fast_peer_init_win: u32,
    // --- Cache line 1 (64..128): flow control, outbuf_head, hot IDs & cached fast-unary guard ---
    pub conn_fc: ConnFlowControl,
    pub outbuf_head: usize,
    pub next_call_id: u32,
    pub next_stream_id: u32,
    pub fast_max_concurrent_streams: u32,
    pub last_new_stream_id: u32,
    pub streams_before_ack: u32,
    pub fast_acked_init_win: u32,
    pub fast_unary_flags: u8,
    pub role: Role,
    pub conn_state: ConnState,
    pub decoder_max_frame_dirty: bool,
    pub is_first_frame: bool,
    pub server_ready: bool,
    pub call_to_sid_flags: u8,
    pub outbuf_state_flags: u8,
    // --- Cache lines 2..4: non-canonical call_to_sid, settings, cold queues, goaway ---
    pub call_to_sid: CallToSidTable,
    pub settings: SettingsManager,
    pub queued_calls: ColdDeque<u32>,
    pub pending_init_hdr_sids: ColdDeque<u32>,
    pub effects: ColdDeque<Effect>,
    pub dirty_streams: ColdDeque<u32>,
    pub pending_rsts: ColdDeque<(u32, u32)>,
    pub pending_ping_acks: ColdDeque<u64>,
    pub goaway: GoawayManager,
    // --- Cold tail: rarely touched during steady-state unary/streaming RPCs ---
    pub conn_err: bool,
    pub init_conn_window_announced: bool,
    pub urgent_control_out: bool,
    pub ack_pings: bool,
    pub outbuf_pure_ctrl_len: usize,
    pub max_stream_id: u32,
    pub next_ping_opaque: u64,
    pub pings_in_flight: FastHashSet<u64>,
    pub conn_blocked_streams: VecDeque<u32>,
    // Buffered client DATA/finish queued before `sid` is assigned.
    pub queued_call_data: FastHashMap<u32, VecDeque<u8>>,
    pub queued_call_finish: FastHashSet<u32>,
    pub deferred_frames: VecDeque<Frame>,
    pub deferred_bytes: usize,
    pub conn_buffered_recv_bytes: u64,
    pub rapid_reset_strikes: u32,
    pub settings_timeout_ms: u64,
    pub graceful_goaway_timeout_ms: u64,
    pub max_concurrent_streams_overload_protection: bool,
    pub max_deallocating_streams: u32,
    pub high_memory_pressure: bool,
    pub high_pressure_rejects: u32,
    pub red_rng_state: u64,
    pub max_requests_per_read: u32,
    pub ping_on_rst_stream_percent: u8,
    pub empty_data_frames: u32,
    pub pending_induced_frames: u32,
    pub extra_streams: u32,
    pub read_requests_started: u32,
    pub read_should_yield: bool,
    pub max_security_frame_size: u32,
    pub pending_security_frame: Option<Vec<u8>>,
    pub peer_settings_seen: bool,
    pub write_target_size: usize,
    pub stream_ids_exhausted_notified: bool,
    pub canonical_sid_offset: i64,
}

#[cfg(all(target_pointer_width = "64", unix))]
const _: () = assert!(std::mem::offset_of!(TransportCore, call_to_sid) == 128);
const _: () = assert!(std::mem::size_of::<Stream>() == 32);
const _: () = assert!(INLINE_STREAM_SLOTS == 256);

/// Top-level transport with 64-byte `FrameDecoder` on Cache Line 0 followed
/// by 64-byte-aligned `TransportCore` on Cache Line 1+, avoiding the cold
/// CL-10 miss when entering `h2rust_feed_bytes_batched` /
/// `h2rust_feed_small_stream_fast`.
#[repr(C)]
pub struct H2RustTransport {
    pub decoder: FrameDecoder,
    pub core: TransportCore,
}

impl Deref for H2RustTransport {
    type Target = TransportCore;
    #[inline]
    fn deref(&self) -> &TransportCore {
        &self.core
    }
}

impl DerefMut for H2RustTransport {
    #[inline]
    fn deref_mut(&mut self) -> &mut TransportCore {
        &mut self.core
    }
}

impl H2RustTransport {
    pub fn new(cfg: Http2Config) -> Self {
        let role = cfg.role;
        let local = SettingsValues {
            header_table_size: cfg.header_table_size,
            enable_push: role == Role::Server,
            max_concurrent_streams: if role == Role::Client {
                0
            } else {
                cfg.max_concurrent_streams
            },
            initial_window_size: cfg.init_stream_window,
            max_frame_size: cfg.max_frame_size,
            max_header_list_size: cfg.max_header_list_size,
            allow_true_binary: cfg.allow_true_binary,
            preferred_receive_crypto_frame_size: cfg.preferred_receive_crypto_frame_size,
            allow_security_frame: cfg.allow_security_frame,
        };

        let (settings, is_first_frame, client_preface_sent, expect_preface, acked_max_frame) =
            if let Some(ref hs) = cfg.handshake {
                let sm = SettingsManager::from_handshake(local, hs);
                let amf = sm.acked.max_frame_size;
                (sm, false, true, false, amf)
            } else {
                let sm = SettingsManager::new(role, local, DEFAULT_INITIAL_WINDOW_SIZE);
                let amf = sm.acked.max_frame_size;
                (sm, true, false, role == Role::Server, amf)
            };

        let conn_fc = ConnFlowControl::new(cfg.init_conn_window);
        let init_conn_window_announced = conn_fc.recv_win >= conn_fc.target_recv_win;

        let default_next_sid = if role == Role::Client { 1 } else { 2 };
        let next_stream_id = if cfg.initial_sequence_number > 0
            && (cfg.initial_sequence_number & 1) == (default_next_sid & 1)
            && cfg.initial_sequence_number <= MAX_STREAM_ID
        {
            cfg.initial_sequence_number
        } else {
            default_next_sid
        };

        let mut core = TransportCore {
            role,
            conn_state: ConnState::Open,
            conn_err: false,
            decoder_max_frame_dirty: false,
            is_first_frame,
            settings,
            conn_fc,
            goaway: GoawayManager::default(),
            next_stream_id,
            last_new_stream_id: 0,
            streams_before_ack: if role == Role::Server {
                cfg.init_streams_before_ack
            } else {
                u32::MAX
            },
            next_ping_opaque: 1,
            pings_in_flight: FastHashSet::default(),
            pending_ping_acks: ColdDeque::new(),
            pending_rsts: ColdDeque::new(),
            streams: StreamTable::new(),
            dirty_streams: ColdDeque::new(),
            conn_blocked_streams: VecDeque::new(),
            pending_init_hdr_sids: ColdDeque::new(),
            next_call_id: 1,
            queued_calls: ColdDeque::new(),
            call_to_sid: CallToSidTable::new(role == Role::Client),
            call_to_sid_flags: if role == Role::Client && next_stream_id != 1 {
                CALL_TO_SID_HAS_OFFSET
            } else {
                0
            },
            outbuf_state_flags: if client_preface_sent {
                OUTBUF_STATE_CLIENT_PREFACE_SENT
            } else {
                0
            },
            queued_call_data: FastHashMap::default(),
            queued_call_finish: FastHashSet::default(),
            server_ready: role == Role::Client,
            deferred_frames: VecDeque::new(),
            deferred_bytes: 0,
            conn_buffered_recv_bytes: 0,
            rapid_reset_strikes: 0,
            outbuf: LazyOutBuf::empty(),
            outbuf_head: OUTBUF_PREFIX_LEN,
            effects: ColdDeque::new(),
            settings_timeout_ms: cfg.settings_timeout_ms,
            graceful_goaway_timeout_ms: cfg.graceful_goaway_timeout_ms,
            tracer: Tracer::from_env(role),
            fast_peer_max_frame: 0,
            fast_peer_init_win: 0,
            fast_max_concurrent_streams: 0,
            fast_acked_init_win: 0,
            fast_unary_flags: 0,
            init_conn_window_announced,
            urgent_control_out: false,
            ack_pings: cfg.ack_pings,
            outbuf_pure_ctrl_len: 0,
            max_stream_id: MAX_STREAM_ID,
            max_concurrent_streams_overload_protection: cfg
                .max_concurrent_streams_overload_protection,
            max_deallocating_streams: cfg.max_deallocating_streams,
            high_memory_pressure: false,
            high_pressure_rejects: 0,
            red_rng_state: 0x9e37_79b9_7f4a_7c15
                ^ (cfg.max_concurrent_streams as u64).wrapping_mul(0xbf58_476d_1ce4_e5b9),
            max_requests_per_read: cfg.max_requests_per_read.clamp(1, 10_000),
            ping_on_rst_stream_percent: cfg.ping_on_rst_stream_percent.min(100),
            empty_data_frames: 0,
            pending_induced_frames: 0,
            extra_streams: 0,
            read_requests_started: 0,
            read_should_yield: false,
            max_security_frame_size: cfg.max_security_frame_size,
            pending_security_frame: None,
            peer_settings_seen: cfg.handshake.is_some(),
            write_target_size: usize::MAX,
            stream_ids_exhausted_notified: false,
            canonical_sid_offset: if role == Role::Client {
                (next_stream_id as i64) - 1
            } else {
                0
            },
        };
        core.recompute_fast_unary_flags();

        // Enqueue initial SETTINGS (and client preface if applicable) immediately.
        if cfg.handshake.is_some() {
            // If peer initial settings came from handshake, notify shim, arm
            // the SETTINGS ACK watchdog for the local settings sent during
            // handshake, and flush ACK.
            core.push_effect(Effect::PeerSettings {
                max_concurrent_streams: core.settings.peer.max_concurrent_streams,
                header_table_size: core.settings.peer.header_table_size,
                allow_true_binary: core.settings.peer.allow_true_binary,
                preferred_receive_crypto_frame_size: core
                    .settings
                    .peer
                    .preferred_receive_crypto_frame_size,
                allow_security_frame: core.settings.peer.allow_security_frame,
            });
            if core.settings_timeout_ms > 0 {
                core.push_effect(Effect::SetTimer {
                    timer_id: TIMER_SETTINGS_ACK,
                    duration_ms: core.settings_timeout_ms,
                });
            }
            core.flush_all();
        } else {
            core.flush_settings();
        }

        let mut decoder = FrameDecoder::new(expect_preface, acked_max_frame);
        let max_hdr_block = cfg
            .max_header_list_size
            .saturating_mul(2)
            .clamp(256 * 1024, 16 * 1024 * 1024);
        decoder.set_max_header_block_size(max_hdr_block);

        Self { core, decoder }
    }

    pub fn min_read_size(&self) -> usize {
        if self.core.is_closed() {
            return 0;
        }
        self.decoder.min_read_size()
    }

    /// SAFETY: `base` must have been returned by `take_output_raw` and not yet freed.
    pub unsafe fn free_output_raw(base: *mut u8) {
        unsafe { TransportCore::free_output_raw(base) }
    }

    pub fn set_server_ready(&mut self) {
        self.core.set_server_ready();
        self.decoder
            .set_max_frame_size(self.core.settings.acked.max_frame_size);
    }

}

impl TransportCore {
    #[inline]
    pub fn is_closed(&self) -> bool {
        self.conn_state == ConnState::Closed
    }

    #[inline]
    fn compute_fast_unary_flags(&self) -> u8 {
        if self.is_closed() {
            return 0;
        }
        let mut flags = 0u8;
        let can_send = self.settings.sent_initial() && self.settings.pending_acks == 0;
        if self.role == Role::Client {
            if can_send {
                flags |= FAST_CLIENT_SEND_OK;
                if !self.settings.dirty
                    && self.settings.acked.initial_window_size > 0
                    && self.max_stream_id == MAX_STREAM_ID
                    && self.goaway.sent_state == GoawaySentState::None
                    && !self.goaway.recvd
                    && self.queued_calls.is_empty()
                    && self.pending_init_hdr_sids.is_empty()
                {
                    flags |= FAST_CLIENT_UNARY_OK;
                }
            }
            if self.queued_calls.is_empty()
                && self.goaway.sent_state != GoawaySentState::FinalSent
            {
                flags |= FAST_CLIENT_RECV_OK;
            }
        } else {
            if can_send {
                flags |= FAST_SERVER_SEND_OK;
                if !self.settings.dirty && self.goaway.sent_state == GoawaySentState::None {
                    flags |= FAST_SERVER_UNARY_OK;
                }
            }
            if !self.goaway.is_final() && !self.high_memory_pressure {
                flags |= FAST_SERVER_RECV_OK;
            }
        }
        if can_send
            && !self.settings.dirty
            && self.settings.state != crate::settings::SettingsState::First
            && self.pending_ping_acks.is_empty()
            && self.pending_rsts.is_empty()
            && self.goaway.sent_state != GoawaySentState::FinalScheduled
            && self.queued_calls.is_empty()
            && self.dirty_streams.is_empty()
            && self.pending_init_hdr_sids.is_empty()
            && self.effects.is_empty()
        {
            flags |= FAST_READ_CLEAN;
        }
        if self.rapid_reset_strikes != 0 {
            flags |= FAST_HAS_RAPID_RESET_STRIKES;
        }
        flags
    }

    #[inline(always)]
    fn push_effect(&mut self, e: Effect) {
        self.fast_unary_flags &= !FAST_READ_CLEAN;
        self.effects.push_back(e);
    }

    #[inline(always)]
    fn push_dirty_stream(&mut self, sid: u32) {
        self.fast_unary_flags &= !FAST_READ_CLEAN;
        self.dirty_streams.push_back(sid);
    }

    #[inline(always)]
    fn push_pending_rst(&mut self, item: (u32, u32)) {
        self.fast_unary_flags &= !FAST_READ_CLEAN;
        self.pending_rsts.push_back(item);
    }

    #[inline(always)]
    fn push_pending_ping_ack(&mut self, opaque: u64) {
        self.fast_unary_flags &= !FAST_READ_CLEAN;
        self.pending_ping_acks.push_back(opaque);
    }

    #[inline(always)]
    fn push_pending_init_hdr(&mut self, sid: u32) {
        self.fast_unary_flags &= !FAST_READ_CLEAN;
        self.pending_init_hdr_sids.push_back(sid);
    }

    #[inline(always)]
    fn push_queued_call(&mut self, call_id: u32) {
        self.fast_unary_flags &= !FAST_READ_CLEAN;
        self.queued_calls.push_back(call_id);
    }

    #[inline(always)]
    fn release_conn_recv_buf(&mut self, bytes: u32) {
        if bytes != 0 {
            self.conn_buffered_recv_bytes =
                self.conn_buffered_recv_bytes.saturating_sub(bytes as u64);
        }
    }

    #[inline(always)]
    fn remove_stream(&mut self, sid: u32) -> Option<Stream> {
        let st = self.streams.remove(&sid)?;
        self.release_conn_recv_buf(st.buffered_recv_bytes);
        if (self.call_to_sid_flags & (CALL_TO_SID_NONEMPTY | CALL_TO_SID_NEEDS_RESYNC)) != 0
            && self.streams.is_empty()
            && self.queued_calls.is_empty()
        {
            self.resync_canonical_sid_offset();
        }
        Some(st)
    }


    #[cold]
    #[inline(never)]
    fn recompute_fast_unary_flags(&mut self) {
        self.fast_peer_max_frame = self.settings.peer.max_frame_size;
        self.fast_peer_init_win = self.settings.peer.initial_window_size;
        self.fast_max_concurrent_streams = if self.role == Role::Client {
            self.settings.peer.max_concurrent_streams
        } else {
            self.settings
                .acked
                .max_concurrent_streams
                .min(self.settings.local.max_concurrent_streams)
                .saturating_sub(self.extra_streams)
        };
        self.fast_acked_init_win = self.settings.acked.initial_window_size;
        self.fast_unary_flags = self.compute_fast_unary_flags();
    }


    #[inline]
    pub fn has_effects(&self) -> bool {
        !self.effects.is_empty()
    }

    #[inline]
    pub fn poll_effect(&mut self) -> Option<Effect> {
        let e = self.effects.pop_front();
        if e.is_some() && self.effects.is_empty() {
            self.recompute_fast_unary_flags();
        }
        e
    }

    pub fn set_server_ready(&mut self) {
        if self.role != Role::Server || self.is_closed() || self.server_ready {
            return;
        }
        self.server_ready = true;
        while let Some(frame) = self.deferred_frames.pop_front() {
            if self.is_closed() {
                break;
            }
            self.handle_frame(frame);
        }
        self.deferred_bytes = 0;
        self.flush_all();
    }


    pub fn on_peer_close(&mut self) {
        if self.is_closed() {
            return;
        }
        self.tracer.emit("ObservePeerClose", "");
        self.close_internal(ErrorCode::NoError, false);
    }

    pub fn on_timer(&mut self, timer_id: u32) {
        if self.is_closed() {
            return;
        }
        match timer_id {
            TIMER_SETTINGS_ACK => {
                if self.settings.state == crate::settings::SettingsState::Sending {
                    self.close_with_error(ErrorCode::SettingsTimeout);
                }
            }
            TIMER_GRACEFUL_GOAWAY => {
                if self.goaway.sent_state == GoawaySentState::Graceful {
                    self.goaway.schedule_final(ErrorCode::NoError as u32);
                    self.recompute_fast_unary_flags();
                    self.tracer
                        .emit("ScheduleImmediateGoaway", "\"reason\":\"timeout\"");
                    self.flush_all();
                }
            }
            _ => {}
        }
    }

    pub fn disconnect(&mut self, error_code: u32) {
        self.disconnect_with_debug(error_code, &[]);
    }

    pub fn disconnect_with_debug(&mut self, error_code: u32, debug: &[u8]) {
        if self.is_closed() {
            return;
        }
        let code = ErrorCode::from_u32(error_code);
        if self.settings.state != crate::settings::SettingsState::First
            && self.goaway.schedule_final_with_debug(error_code, debug)
        {
            self.recompute_fast_unary_flags();
            if self.role == Role::Client {
                self.cancel_all_queued_calls_unseen();
            }
            self.tracer.emit("ScheduleImmediateGoaway", "");
        }
        self.flush_final_goaway();
        if !self.is_closed() {
            self.close_internal(code, error_code != ErrorCode::NoError as u32);
        }
    }

    pub fn start_goaway(&mut self, immediate: bool, error_code: u32) {
        self.start_goaway_with_debug(immediate, error_code, &[]);
    }

    pub fn start_goaway_with_debug(&mut self, immediate: bool, error_code: u32, debug: &[u8]) {
        if self.is_closed() {
            return;
        }
        let capped = &debug[..debug.len().min(256)];
        if !immediate && self.role == Role::Server {
            if self.goaway.sent_state == GoawaySentState::None {
                let opaque = self.alloc_ping_opaque();
                if self.goaway.start_graceful_with_debug(opaque, capped) {
                    self.recompute_fast_unary_flags();
                    self.pings_in_flight.insert(opaque);
                    self.flush_settings();
                    self.write_pure_conn_ctrl(|out| {
                        encode_goaway(
                            out,
                            MAX_STREAM_ID,
                            ErrorCode::NoError as u32,
                            capped,
                        );
                        encode_ping(out, false, opaque);
                    });
                    self.urgent_control_out = true;
                    trace_ev!(
                        self.tracer,
                        "ServerStartGracefulGoaway",
                        "\"lastSid\":{},\"pid\":{}",
                        MAX_STREAM_ID,
                        opaque
                    );
                    if self.graceful_goaway_timeout_ms > 0 {
                        self.push_effect(Effect::SetTimer {
                            timer_id: TIMER_GRACEFUL_GOAWAY,
                            duration_ms: self.graceful_goaway_timeout_ms,
                        });
                    }
                }
            }
        } else if self.goaway.schedule_final_with_debug(error_code, capped) {
            self.recompute_fast_unary_flags();
            if self.role == Role::Client {
                self.cancel_all_queued_calls_unseen();
            }
            self.tracer.emit("ScheduleImmediateGoaway", "");
        }
        self.flush_all();
    }

    pub fn send_ping(&mut self) -> u64 {
        if self.is_closed() {
            return 0;
        }
        self.flush_settings();
        let opaque = self.alloc_ping_opaque();
        self.pings_in_flight.insert(opaque);
        self.write_pure_conn_ctrl(|out| encode_ping(out, false, opaque));
        self.urgent_control_out = true;
        trace_ev!(self.tracer, "SendPing", "\"pid\":{}", opaque);
        opaque
    }

    pub fn update_local_initial_window(&mut self, new_win: u32) {
        if self.is_closed() {
            return;
        }
        let clamped = new_win.min(crate::types::MAX_WINDOW_SIZE as u32);
        if self.settings.local.initial_window_size != clamped {
            self.settings.local.initial_window_size = clamped;
            self.settings.dirty = true;
            self.recompute_fast_unary_flags();
            trace_ev!(self.tracer, "QueueDynamicWindowSetting", "\"w\":{}", clamped);
            self.flush_settings();
        }
    }

    // -----------------------------------------------------------------------
    // Client Call API
    // -----------------------------------------------------------------------


    pub fn set_local_max_concurrent_streams(&mut self, mcs: u32) {
        if self.role != Role::Server || self.is_closed() {
            return;
        }
        if self.settings.local.max_concurrent_streams == mcs {
            return;
        }
        self.settings.local.max_concurrent_streams = mcs;
        if self.settings.local != self.settings.sent {
            self.settings.dirty = true;
        }
        self.recompute_fast_unary_flags();
    }

    pub fn set_high_memory_pressure(&mut self, high: bool) {
        if self.high_memory_pressure == high {
            return;
        }
        self.high_memory_pressure = high;
        self.recompute_fast_unary_flags();
    }

    pub fn take_high_pressure_rejects(&mut self) -> u32 {
        let n = self.high_pressure_rejects;
        self.high_pressure_rejects = 0;
        n
    }

    pub fn update_flow_control_targets(
        &mut self,
        init_stream_win: u32,
        max_frame_size: u32,
        target_conn_win: u32,
    ) {
        if self.is_closed() {
            return;
        }
        let init_win = init_stream_win.min(crate::types::MAX_WINDOW_SIZE as u32);
        let max_frame = max_frame_size.clamp(
            crate::types::DEFAULT_MAX_FRAME_SIZE,
            crate::types::MAX_MAX_FRAME_SIZE,
        );
        let conn_win = target_conn_win.clamp(
            DEFAULT_INITIAL_WINDOW_SIZE,
            crate::types::MAX_WINDOW_SIZE as u32,
        );
        let mut settings_changed = false;
        if self.settings.local.initial_window_size != init_win {
            self.settings.local.initial_window_size = init_win;
            settings_changed = true;
        }
        if self.settings.local.max_frame_size != max_frame {
            self.settings.local.max_frame_size = max_frame;
            settings_changed = true;
        }
        if settings_changed && self.settings.local != self.settings.sent {
            self.settings.dirty = true;
        }
        self.conn_fc.target_recv_win = conn_win as i64;
        if settings_changed {
            self.recompute_fast_unary_flags();
        }
    }

    #[cold]
    #[inline(never)]
    fn next_rng_u64(&mut self) -> u64 {
        let mut x = self.red_rng_state;
        if x == 0 {
            x = 0x9e37_79b9_7f4a_7c15;
        }
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        self.red_rng_state = x;
        x.wrapping_mul(0x2545_f491_4f6c_dd1d)
    }

    #[cold]
    #[inline(never)]
    fn note_induced_frame(&mut self) -> bool {
        self.pending_induced_frames = self.pending_induced_frames.saturating_add(1);
        if self.pending_induced_frames >= HARD_MAX_PENDING_INDUCED_FRAMES {
            self.close_with_error(ErrorCode::EnhanceYourCalm);
            return false;
        }
        true
    }

    pub fn should_pause_induced_reads(&self) -> bool {
        !self.is_closed() && self.pending_induced_frames >= PAUSE_PENDING_INDUCED_FRAMES
    }

    pub fn server_adjust_extra_streams(&mut self, delta: i32) {
        if self.role != Role::Server {
            return;
        }
        if delta >= 0 {
            self.extra_streams = self.extra_streams.saturating_add(delta as u32);
        } else {
            self.extra_streams = self.extra_streams.saturating_sub(delta.unsigned_abs());
        }
        self.recompute_fast_unary_flags();
    }

    pub fn set_write_target_size(&mut self, target_bytes: usize) {
        self.write_target_size = target_bytes.max(32 * 1024);
    }

    pub fn send_security_frame(&mut self, payload: &[u8]) -> bool {
        if self.is_closed() || payload.is_empty() {
            return false;
        }
        if payload.len() > self.max_security_frame_size as usize {
            return false;
        }
        if !self.peer_settings_seen {
            self.pending_security_frame = Some(payload.to_vec());
            return true;
        }
        if !self.settings.peer.allow_security_frame {
            return false;
        }
        self.flush_settings();
        encode_security_frame(&mut self.outbuf, payload);
        self.urgent_control_out = true;
        true
    }

    #[cold]
    #[inline(never)]
    fn red_should_reject(&mut self, size: u64, soft_limit: u64, hard_limit: u64) -> bool {
        if size <= soft_limit {
            return false;
        }
        if size >= hard_limit {
            return true;
        }
        let r = (self.next_rng_u64() >> 11) as f64 / ((1u64 << 53) as f64);
        let prob = (size - soft_limit) as f64 / (hard_limit - soft_limit) as f64;
        r < prob
    }


    pub fn recv_windows(&self, id: u32) -> Option<(u32, u32)> {
        let sid = if self.role == Role::Client {
            self.resolve_client_sid(id)?
        } else {
            id
        };
        let st = self.streams.get(&sid)?;
        let stream_rem = st
            .fc
            .recv_window(self.settings.acked.initial_window_size)
            .max(0)
            .min(u32::MAX as i64) as u32;
        let conn_rem = self.conn_fc.recv_win.max(0).min(u32::MAX as i64) as u32;
        Some((stream_rem, conn_rem))
    }


    pub fn set_stream_min_progress(&mut self, id: u32, min_progress: u32) {
        if self.is_closed() {
            return;
        }
        let sid = if self.role == Role::Client {
            let Some(s) = self.resolve_client_sid(id) else {
                return;
            };
            s
        } else {
            id
        };
        let mut need_flush = false;
        if let Some(st) = self.streams.get_mut(&sid) {
            if !st.read_closed() {
                st.set_min_progress_size(min_progress);
                if self.fast_acked_init_win == 0 {
                    if !st.in_dirty_queue() {
                        st.set_in_dirty_queue(true);
                        self.push_dirty_stream(sid);
                    }
                    need_flush = true;
                }
            }
        }
        if need_flush {
            self.flush_all();
        }
    }

    // -----------------------------------------------------------------------
    // Internal Frame Dispatch (`RecvFrame` in Chttp2Transport.tla)
    // -----------------------------------------------------------------------


    #[inline(always)]
    fn note_server_stream_completed(&mut self) {
        if (self.fast_unary_flags & FAST_HAS_RAPID_RESET_STRIKES) != 0 {
            self.note_server_stream_completed_slow();
        }
    }

    #[cold]
    #[inline(never)]
    fn note_server_stream_completed_slow(&mut self) {
        if self.rapid_reset_strikes != 0 {
            self.rapid_reset_strikes -= 1;
        }
        if self.rapid_reset_strikes == 0 {
            self.fast_unary_flags &= !FAST_HAS_RAPID_RESET_STRIKES;
        }
    }

    // -----------------------------------------------------------------------
    // Helpers
    // -----------------------------------------------------------------------

    #[cold]
    #[inline(never)]
    fn maybe_notify_stream_ids_exhausted(&mut self) {
        if self.role == Role::Client
            && self.next_stream_id > self.max_stream_id
            && !self.stream_ids_exhausted_notified
        {
            self.stream_ids_exhausted_notified = true;
            self.push_effect(Effect::StreamIdsExhausted);
        }
    }

    #[cold]
    #[inline(never)]
    fn admit_queued_calls(&mut self) {
        if self.role != Role::Client
            || self.is_closed()
            || !self.settings.sent_initial()
            || self.goaway.recvd
            || self.goaway.sent_state != GoawaySentState::None
        {
            return;
        }
        let mut admitted = false;
        while self.streams.len() < self.settings.peer.max_concurrent_streams as usize {
            let Some(&call_id) = self.queued_calls.front() else {
                break;
            };
            if self.next_stream_id > self.max_stream_id {
                self.maybe_notify_stream_ids_exhausted();
                self.cancel_all_queued_calls_unseen();
                break;
            }
            admitted = true;
            self.queued_calls.pop_front();
            let sid = self.next_stream_id;
            self.next_stream_id = self.next_stream_id.saturating_add(2);
            if self.next_stream_id > self.max_stream_id {
                self.maybe_notify_stream_ids_exhausted();
            }
            let mut st = Stream::new(sid, call_id);
            if let Some(buf) = self.queued_call_data.remove(&call_id) {
                st.set_send_buf(buf);
            }
            if self.queued_call_finish.remove(&call_id) {
                st.set_want_send_trail_md(true);
            }
            st.set_in_dirty_queue(true);
            self.streams.insert(sid, st);
            self.record_client_sid(call_id, sid);
            self.push_pending_init_hdr(sid);
            self.push_dirty_stream(sid);
            trace_ev!(
                self.tracer,
                "ClientStartQueuedCall",
                "\"callId\":{},\"sid\":{}",
                call_id,
                sid
            );
        }
        if admitted {
            self.recompute_fast_unary_flags();
        }
    }

    #[inline]
    fn mark_stream_dirty(&mut self, sid: u32) {
        if let Some(st) = self.streams.get_mut(&sid) {
            if !st.in_dirty_queue() {
                st.set_in_dirty_queue(true);
                self.push_dirty_stream(sid);
            }
        }
    }

    #[inline]
    fn maybe_request_next_client_init_headers(&mut self, can_send: bool) {
        if self.role != Role::Client || !can_send || self.is_closed() {
            return;
        }
        if let Some(first_sid) = self.first_pending_init_hdr_sid() {
            if let Some(st) = self.streams.get_mut(&first_sid) {
                if !st.sent_init_md() && !st.write_closed() && !st.requested_init_headers() {
                    st.set_requested_init_headers(true);
                    self.fast_unary_flags &= !FAST_READ_CLEAN;
                    self.effects.push_back(Effect::NeedClientInitHeaders {
                        call_id: st.call_id,
                        sid: first_sid,
                    });
                }
            }
        }
    }

    #[inline]
    fn first_pending_init_hdr_sid(&mut self) -> Option<u32> {
        let mut popped = false;
        while let Some(&sid) = self.pending_init_hdr_sids.front() {
            if let Some(st) = self.streams.get(&sid) {
                if !st.sent_init_md() && !st.write_closed() {
                    if popped {
                        self.recompute_fast_unary_flags();
                    }
                    return Some(sid);
                }
            }
            self.pending_init_hdr_sids.pop_front();
            popped = true;
        }
        if popped {
            self.recompute_fast_unary_flags();
        }
        None
    }

    fn cancel_all_queued_calls_unseen(&mut self) {
        let mut popped = false;
        while let Some(call_id) = self.queued_calls.pop_front() {
            popped = true;
            self.queued_call_data.remove(&call_id);
            self.queued_call_finish.remove(&call_id);
            self.push_effect(Effect::StreamClosed {
                id: call_id,
                error_code: ErrorCode::NoError as u32,
                is_error: true,
                unseen: true,
                not_sent_on_wire: true,
            });
        }
        if popped {
            self.recompute_fast_unary_flags();
        }
    }

    fn alloc_ping_opaque(&mut self) -> u64 {
        let p = self.next_ping_opaque;
        self.next_ping_opaque = self.next_ping_opaque.wrapping_add(1).max(1);
        p
    }

    #[inline]
    fn id_for_stream(&self, st: &Stream) -> u32 {
        if self.role == Role::Client {
            st.call_id
        } else {
            st.sid
        }
    }

    #[inline]
    fn maybe_close_after_final_goaway(&mut self) {
        if self.goaway.sent_state == GoawaySentState::FinalSent
            && !self.is_closed()
            && self.streams.is_empty()
        {
            self.close_internal(
                ErrorCode::from_u32(self.goaway.scheduled_error_code),
                false,
            );
        }
    }

    fn close_with_error(&mut self, code: ErrorCode) {
        if self.is_closed() {
            return;
        }
        self.conn_err = true;
        if self.settings.sent_initial() {
            let last_id = self.last_new_stream_id;
            self.write_pure_conn_ctrl(|out| encode_goaway(out, last_id, code as u32, b""));
            self.urgent_control_out = true;
        }
        self.close_internal(code, true);
    }

    #[cold]
    #[inline(never)]
    fn close_internal(&mut self, code: ErrorCode, is_error: bool) {
        if self.is_closed() {
            return;
        }
        self.conn_state = ConnState::Closed;
        self.fast_unary_flags = 0;
        self.deferred_frames.clear();
        self.deferred_bytes = 0;
        self.conn_buffered_recv_bytes = 0;
        self.dirty_streams.clear();
        self.conn_blocked_streams.clear();
        self.pending_init_hdr_sids.clear();
        self.push_effect(Effect::CancelTimer {
            timer_id: TIMER_SETTINGS_ACK,
        });
        self.push_effect(Effect::CancelTimer {
            timer_id: TIMER_GRACEFUL_GOAWAY,
        });
        let remaining = self.streams.drain_all();
        self.call_to_sid.clear();
        self.call_to_sid_flags = 0;
        self.canonical_sid_offset = 0;
        for st in remaining {
            let id = self.id_for_stream(&st);
            self.push_effect(Effect::StreamClosed {
                id,
                error_code: code as u32,
                is_error: true,
                unseen: false,
                not_sent_on_wire: false,
            });
        }
        while let Some(call_id) = self.queued_calls.pop_front() {
            self.queued_call_data.remove(&call_id);
            self.queued_call_finish.remove(&call_id);
            self.push_effect(Effect::StreamClosed {
                id: call_id,
                error_code: code as u32,
                is_error: true,
                unseen: true,
                not_sent_on_wire: true,
            });
        }
        self.push_effect(Effect::TransportClosed {
            error_code: code as u32,
            is_error,
        });
    }
}
