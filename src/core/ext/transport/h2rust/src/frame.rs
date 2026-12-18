// Copyright 2026 gRPC authors.
// Licensed under the Apache License, Version 2.0.

//! Incremental RFC 9113 HTTP/2 deframer (1-byte-at-a-time safe) and serializer.

use std::collections::VecDeque;

use crate::types::{
    CLIENT_PREFACE, ErrorCode, FLAG_ACK, FLAG_END_HEADERS, FLAG_END_STREAM, FLAG_PADDED,
    FLAG_PRIORITY, FRAME_CONTINUATION, FRAME_DATA, FRAME_GOAWAY, FRAME_HEADER_LEN, FRAME_HEADERS,
    FRAME_PING, FRAME_PRIORITY, FRAME_PUSH_PROMISE, FRAME_RST_STREAM, FRAME_SECURITY,
    FRAME_SETTINGS, FRAME_WINDOW_UPDATE, Frame, MAX_STREAM_ID,
};

const MAX_RETAINED_PAYLOAD_CAP: usize = 64 * 1024;
const DEFAULT_MAX_HEADER_BLOCK_SIZE: u32 = 16 * 1024 * 1024;
const MAX_CONTINUATION_FRAMES: u32 = 1024;
const MAX_EMPTY_CONTINUATION_FRAMES: u32 = 128;

#[derive(Debug)]
pub enum BorrowedFrame<'a> {
    Settings { ack: bool, entries: &'a [u8] },
    Ping { ack: bool, opaque: u64 },
    WindowUpdate { sid: u32, delta: u32 },
    Headers { sid: u32, end_stream: bool, block: &'a [u8] },
    Data {
        sid: u32,
        end_stream: bool,
        pad_bytes: u16,
        payload: &'a [u8],
    },
    UnaryRequest {
        sid: u32,
        hdr_block: &'a [u8],
        data_payload: &'a [u8],
    },
    UnaryResponse {
        sid: u32,
        init_block: &'a [u8],
        data_payload: &'a [u8],
        trail_block: &'a [u8],
    },
    RstStream { sid: u32, code: u32 },
    GoAway { last_sid: u32, code: u32, debug: &'a [u8] },
    Security { payload: &'a [u8] },
    Unknown,
}

impl BorrowedFrame<'_> {
    pub fn into_owned(self) -> Frame {
        match self {
            BorrowedFrame::Settings { ack, entries } => {
                let mut v = Vec::with_capacity(entries.len() / 6);
                for chunk in entries.chunks_exact(6) {
                    v.push((
                        u16::from_be_bytes([chunk[0], chunk[1]]),
                        u32::from_be_bytes([chunk[2], chunk[3], chunk[4], chunk[5]]),
                    ));
                }
                Frame::Settings { ack, entries: v }
            }
            BorrowedFrame::Ping { ack, opaque } => Frame::Ping { ack, opaque },
            BorrowedFrame::WindowUpdate { sid, delta } => Frame::WindowUpdate { sid, delta },
            BorrowedFrame::Headers {
                sid,
                end_stream,
                block,
            } => Frame::Headers {
                sid,
                end_stream,
                block: block.to_vec(),
            },
            BorrowedFrame::Data {
                sid,
                end_stream,
                pad_bytes,
                payload,
            } => Frame::Data {
                sid,
                end_stream,
                pad_bytes,
                payload: payload.to_vec(),
            },
            BorrowedFrame::UnaryRequest { .. } | BorrowedFrame::UnaryResponse { .. } => {
                // `into_owned` is only invoked when `FUSE_UNARY` is false.
                Frame::Unknown
            }
            BorrowedFrame::RstStream { sid, code } => Frame::RstStream { sid, code },
            BorrowedFrame::GoAway {
                last_sid,
                code,
                debug,
            } => Frame::GoAway {
                last_sid,
                code,
                debug: debug.to_vec(),
            },
            BorrowedFrame::Security { payload } => Frame::Security {
                payload: payload.to_vec(),
            },
            BorrowedFrame::Unknown => Frame::Unknown,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum DeframeState {
    Preface(u8),
    Header(u8),
    Payload {
        len: u32,
        sid: u32,
        ftype: u8,
        flags: u8,
    },
    DataStream {
        rem: u32,
        sid: u32,
        end_stream: bool,
    },
}

struct PendingHeaderBlock {
    sid: u32,
    end_stream: bool,
    frames: u32,
    empty_frames: u32,
    buf: Vec<u8>,
}

#[repr(C, align(64))]
pub struct FrameDecoder {
    state: DeframeState,
    max_frame_size: u32,
    pending_headers: Option<Box<PendingHeaderBlock>>,
    payload_buf: Vec<u8>,
    header_buf: [u8; FRAME_HEADER_LEN],
    max_header_block_size: u32,
}

#[cfg(target_pointer_width = "64")]
const _: () = {
    assert!(std::mem::size_of::<FrameDecoder>() == 64);
};

pub const FRAME_CB_YIELD_BIT: u32 = 1 << 31;
pub const FRAME_CB_MAX_FRAME_MASK: u32 = 0x7fff_ffff;

impl FrameDecoder {
    pub fn new(expect_client_preface: bool, max_frame_size: u32) -> Self {
        Self {
            state: if expect_client_preface {
                DeframeState::Preface(0)
            } else {
                DeframeState::Header(0)
            },
            max_frame_size,
            pending_headers: None,
            payload_buf: Vec::new(),
            header_buf: [0u8; FRAME_HEADER_LEN],
            max_header_block_size: DEFAULT_MAX_HEADER_BLOCK_SIZE,
        }
    }

    #[inline]
    pub fn set_max_frame_size(&mut self, max_frame_size: u32) {
        self.max_frame_size = max_frame_size;
    }

    #[inline]
    pub fn set_max_header_block_size(&mut self, max_header_block_size: u32) {
        self.max_header_block_size = max_header_block_size.max(1024);
    }

    #[inline(always)]
    pub fn is_idle_header_ready(&self) -> bool {
        matches!(self.state, DeframeState::Header(0)) && self.pending_headers.is_none()
    }

    pub fn min_read_size(&self) -> usize {
        match self.state {
            DeframeState::Preface(pos) => CLIENT_PREFACE.len() - pos as usize,
            DeframeState::Header(pos) => FRAME_HEADER_LEN - pos as usize,
            DeframeState::Payload { len, .. } => (len as usize) - self.payload_buf.len(),
            DeframeState::DataStream { rem, .. } => rem as usize,
        }
    }

    pub fn feed(&mut self, input: &[u8]) -> Result<Vec<Frame>, ErrorCode> {
        let mut frames = Vec::new();
        self.feed_cb(input, |f| frames.push(f.into_owned()))?;
        Ok(frames)
    }

    /// Zero-copy fast-path deframer: borrows frame payloads directly from `input`
    /// whenever a full frame sits contiguously in `input` and `state == Header(0)`.
    pub fn feed_cb<F>(&mut self, input: &[u8], mut on_frame: F) -> Result<(), ErrorCode>
    where
        F: FnMut(BorrowedFrame<'_>),
    {
        self.feed_cb_impl::<false, false, _>(input, |bf| {
            on_frame(bf);
            0
        })
        .map(|_| ())
    }

    pub fn feed_cb_with_max_frame<F>(&mut self, input: &[u8], on_frame: F) -> Result<(), ErrorCode>
    where
        F: FnMut(BorrowedFrame<'_>) -> u32,
    {
        self.feed_cb_impl::<false, false, F>(input, on_frame)
            .map(|_| ())
    }

    /// Zero-copy fast-path deframer with role-scoped contiguous-slice unary
    /// lookahead:
    /// - Server (`is_client == false`): fuses `HEADERS(END_HEADERS) + DATA(END_STREAM)`
    ///   into `UnaryRequest` (never fuses `UnaryResponse`).
    /// - Client (`is_client == true`): fuses
    ///   `HEADERS(END_HEADERS) + DATA(0) + HEADERS(END_HEADERS|END_STREAM)`
    ///   into `UnaryResponse` (never fuses `UnaryRequest`).
    /// Returns total bytes consumed from `input` (which may be `< input.len()`
    /// when `on_frame` sets `FRAME_CB_YIELD_BIT`).
    #[inline]
    pub fn feed_cb_fused<F>(
        &mut self,
        input: &[u8],
        is_client: bool,
        on_frame: F,
    ) -> Result<usize, ErrorCode>
    where
        F: FnMut(BorrowedFrame<'_>) -> u32,
    {
        if is_client {
            self.feed_cb_impl::<false, true, F>(input, on_frame)
        } else {
            self.feed_cb_impl::<true, false, F>(input, on_frame)
        }
    }

    #[inline(always)]
    fn parse_frame_hdr(b: &[u8]) -> (usize, u8, u8, u32) {
        let w0 = u32::from_be_bytes([b[0], b[1], b[2], b[3]]);
        let len = (w0 >> 8) as usize;
        let ftype = (w0 & 0xff) as u8;
        let flags = b[4];
        let sid = u32::from_be_bytes([b[5], b[6], b[7], b[8]]) & MAX_STREAM_ID;
        (len, ftype, flags, sid)
    }

    #[inline]
    fn feed_cb_impl<const FUSE_UNARY_REQUEST: bool, const FUSE_UNARY_RESPONSE: bool, F>(
        &mut self,
        mut input: &[u8],
        mut on_frame: F,
    ) -> Result<usize, ErrorCode>
    where
        F: FnMut(BorrowedFrame<'_>) -> u32,
    {
        let fuse_fast = FUSE_UNARY_REQUEST || FUSE_UNARY_RESPONSE;
        let orig_len = input.len();
        let mut max_frame_size = self.max_frame_size as usize;
        while !input.is_empty() {
            match self.state {
                DeframeState::Header(0) if input.len() >= FRAME_HEADER_LEN => {
                    let (len, ftype, flags, sid) = Self::parse_frame_hdr(input);
                    if len > max_frame_size {
                        return Err(ErrorCode::FrameSizeError);
                    }
                    let total = FRAME_HEADER_LEN + len;
                    if input.len() >= total {
                        let payload = &input[FRAME_HEADER_LEN..total];
                        input = &input[total..];
                        if fuse_fast && sid != 0 && self.pending_headers.is_none() {
                            if ftype == FRAME_HEADERS
                                && flags == FLAG_END_HEADERS
                                && input.len() >= FRAME_HEADER_LEN
                            {
                                let (len2, ftype2, flags2, sid2) = Self::parse_frame_hdr(input);
                                if ftype2 == FRAME_DATA
                                    && sid2 == sid
                                    && len2 <= max_frame_size
                                {
                                    let total2 = FRAME_HEADER_LEN + len2;
                                    if FUSE_UNARY_REQUEST
                                        && flags2 == FLAG_END_STREAM
                                        && input.len() >= total2
                                    {
                                        let data_payload = &input[FRAME_HEADER_LEN..total2];
                                        input = &input[total2..];
                                        let cb_ret = on_frame(BorrowedFrame::UnaryRequest {
                                            sid,
                                            hdr_block: payload,
                                            data_payload,
                                        });
                                        if (cb_ret & FRAME_CB_YIELD_BIT) != 0 {
                                            break;
                                        }
                                        continue;
                                    }
                                    if FUSE_UNARY_RESPONSE
                                        && flags2 == 0
                                        && input.len() >= total2 + FRAME_HEADER_LEN
                                    {
                                        let data_payload = &input[FRAME_HEADER_LEN..total2];
                                        let rem2 = &input[total2..];
                                        let (len3, ftype3, flags3, sid3) =
                                            Self::parse_frame_hdr(rem2);
                                        if ftype3 == FRAME_HEADERS
                                            && flags3 == (FLAG_END_HEADERS | FLAG_END_STREAM)
                                            && sid3 == sid
                                            && len3 <= max_frame_size
                                        {
                                            let total3 = FRAME_HEADER_LEN + len3;
                                            if rem2.len() >= total3 {
                                                let trail_block = &rem2[FRAME_HEADER_LEN..total3];
                                                input = &rem2[total3..];
                                                let cb_ret =
                                                    on_frame(BorrowedFrame::UnaryResponse {
                                                        sid,
                                                        init_block: payload,
                                                        data_payload,
                                                        trail_block,
                                                    });
                                                if (cb_ret & FRAME_CB_YIELD_BIT) != 0 {
                                                    break;
                                                }
                                                continue;
                                            }
                                        }
                                    }
                                }
                            } else if ftype == FRAME_DATA && (flags & FLAG_PADDED) == 0 {
                                let cb_ret = on_frame(BorrowedFrame::Data {
                                    sid,
                                    end_stream: (flags & FLAG_END_STREAM) != 0,
                                    pad_bytes: 0,
                                    payload,
                                });
                                if (cb_ret & FRAME_CB_YIELD_BIT) != 0 {
                                    break;
                                }
                                continue;
                            }
                        }
                        let next = dispatch_frame_borrowed(
                            ftype,
                            flags,
                            sid,
                            payload,
                            &mut self.pending_headers,
                            self.max_header_block_size as usize,
                            &mut on_frame,
                        )?;
                        if next != 0 {
                            let next_mf = next & FRAME_CB_MAX_FRAME_MASK;
                            if next_mf != 0 {
                                self.max_frame_size = next_mf;
                                max_frame_size = next_mf as usize;
                            }
                            if (next & FRAME_CB_YIELD_BIT) != 0 {
                                break;
                            }
                        }
                    } else if fuse_fast
                        && ftype == FRAME_DATA
                        && (flags & FLAG_PADDED) == 0
                        && sid != 0
                        && self.pending_headers.is_none()
                    {
                        let chunk = &input[FRAME_HEADER_LEN..];
                        let rem = len - chunk.len();
                        input = &[];
                        self.state = DeframeState::DataStream {
                            rem: rem as u32,
                            sid,
                            end_stream: (flags & FLAG_END_STREAM) != 0,
                        };
                        if !chunk.is_empty() {
                            let cb_ret = on_frame(BorrowedFrame::Data {
                                sid,
                                end_stream: false,
                                pad_bytes: 0,
                                payload: chunk,
                            });
                            if (cb_ret & FRAME_CB_YIELD_BIT) != 0 {
                                break;
                            }
                        }
                    } else {
                        self.payload_buf.clear();
                        self.payload_buf.reserve(len);
                        self.payload_buf.extend_from_slice(&input[FRAME_HEADER_LEN..]);
                        input = &[];
                        self.state = DeframeState::Payload {
                            len: len as u32,
                            ftype,
                            flags,
                            sid,
                        };
                    }
                }
                DeframeState::Preface(pos_u8) => {
                    let mut pos = pos_u8 as usize;
                    let take = (CLIENT_PREFACE.len() - pos).min(input.len());
                    if &input[..take] != &CLIENT_PREFACE[pos..pos + take] {
                        return Err(ErrorCode::ProtocolError);
                    }
                    pos += take;
                    input = &input[take..];
                    if pos == CLIENT_PREFACE.len() {
                        self.state = DeframeState::Header(0);
                    } else {
                        self.state = DeframeState::Preface(pos as u8);
                    }
                }
                DeframeState::Header(pos_u8) => {
                    let mut pos = pos_u8 as usize;
                    let take = (FRAME_HEADER_LEN - pos).min(input.len());
                    self.header_buf[pos..pos + take].copy_from_slice(&input[..take]);
                    pos += take;
                    input = &input[take..];
                    if pos == FRAME_HEADER_LEN {
                        let (len, ftype, flags, sid) = Self::parse_frame_hdr(&self.header_buf);
                        if len > max_frame_size {
                            return Err(ErrorCode::FrameSizeError);
                        }
                        self.payload_buf.clear();
                        if len == 0 {
                            let next = dispatch_frame_borrowed(
                                ftype,
                                flags,
                                sid,
                                &[],
                                &mut self.pending_headers,
                                self.max_header_block_size as usize,
                                &mut on_frame,
                            )?;
                            if next != 0 {
                                let next_mf = next & FRAME_CB_MAX_FRAME_MASK;
                                if next_mf != 0 {
                                    self.max_frame_size = next_mf;
                                    max_frame_size = next_mf as usize;
                                }
                            }
                            self.state = DeframeState::Header(0);
                            if (next & FRAME_CB_YIELD_BIT) != 0 {
                                break;
                            }
                        } else if fuse_fast
                            && ftype == FRAME_DATA
                            && (flags & FLAG_PADDED) == 0
                            && sid != 0
                            && self.pending_headers.is_none()
                        {
                            self.state = DeframeState::DataStream {
                                rem: len as u32,
                                sid,
                                end_stream: (flags & FLAG_END_STREAM) != 0,
                            };
                        } else {
                            self.payload_buf.reserve(len);
                            self.state = DeframeState::Payload {
                                len: len as u32,
                                ftype,
                                flags,
                                sid,
                            };
                        }
                    } else {
                        self.state = DeframeState::Header(pos as u8);
                    }
                }
                DeframeState::Payload {
                    len: len_u32,
                    ftype,
                    flags,
                    sid,
                } => {
                    let len = len_u32 as usize;
                    let need = len - self.payload_buf.len();
                    let take = need.min(input.len());
                    self.payload_buf.extend_from_slice(&input[..take]);
                    input = &input[take..];
                    if self.payload_buf.len() == len {
                        let next = dispatch_frame_borrowed(
                            ftype,
                            flags,
                            sid,
                            &self.payload_buf,
                            &mut self.pending_headers,
                            self.max_header_block_size as usize,
                            &mut on_frame,
                        )?;
                        if next != 0 {
                            let next_mf = next & FRAME_CB_MAX_FRAME_MASK;
                            if next_mf != 0 {
                                self.max_frame_size = next_mf;
                                max_frame_size = next_mf as usize;
                            }
                        }
                        self.payload_buf.clear();
                        if self.payload_buf.capacity() > MAX_RETAINED_PAYLOAD_CAP {
                            self.payload_buf = Vec::new();
                        }
                        self.state = DeframeState::Header(0);
                        if (next & FRAME_CB_YIELD_BIT) != 0 {
                            break;
                        }
                    }
                }
                DeframeState::DataStream {
                    rem: rem_u32,
                    sid,
                    end_stream,
                } => {
                    let rem = rem_u32 as usize;
                    let take = rem.min(input.len());
                    let chunk = &input[..take];
                    input = &input[take..];
                    let left = rem - take;
                    let done = left == 0;
                    if done {
                        self.state = DeframeState::Header(0);
                    } else {
                        self.state = DeframeState::DataStream {
                            rem: left as u32,
                            sid,
                            end_stream,
                        };
                    }
                    let cb_ret = on_frame(BorrowedFrame::Data {
                        sid,
                        end_stream: done && end_stream,
                        pad_bytes: 0,
                        payload: chunk,
                    });
                    if (cb_ret & FRAME_CB_YIELD_BIT) != 0 {
                        break;
                    }
                }
            }
        }
        Ok(orig_len - input.len())
    }
}

#[inline(never)]
fn dispatch_frame_borrowed<F>(
    ftype: u8,
    flags: u8,
    sid: u32,
    data: &[u8],
    pending_headers: &mut Option<Box<PendingHeaderBlock>>,
    max_header_block_size: usize,
    on_frame: &mut F,
) -> Result<u32, ErrorCode>
where
    F: FnMut(BorrowedFrame<'_>) -> u32,
{
    if let Some(ph) = pending_headers.as_mut() {
        if ftype != FRAME_CONTINUATION || sid != ph.sid {
            return Err(ErrorCode::ProtocolError);
        }
        ph.frames = ph.frames.saturating_add(1);
        if data.is_empty() {
            ph.empty_frames = ph.empty_frames.saturating_add(1);
        }
        if ph.frames > MAX_CONTINUATION_FRAMES
            || ph.empty_frames > MAX_EMPTY_CONTINUATION_FRAMES
            || ph.buf.len().saturating_add(data.len()) > max_header_block_size
        {
            return Err(ErrorCode::EnhanceYourCalm);
        }
        ph.buf.extend_from_slice(data);
        if (flags & FLAG_END_HEADERS) != 0 {
            let Some(done) = pending_headers.take() else {
                return Err(ErrorCode::InternalError);
            };
            return Ok(on_frame(BorrowedFrame::Headers {
                sid: done.sid,
                end_stream: done.end_stream,
                block: &done.buf,
            }));
        }
        return Ok(0);
    }

    if ftype == FRAME_CONTINUATION {
        return Err(ErrorCode::ProtocolError);
    }

    match ftype {
        FRAME_DATA => {
            if sid == 0 {
                return Err(ErrorCode::ProtocolError);
            }
            let slice = strip_padding(data, flags)?;
            let pad_bytes = (data.len() - slice.len()) as u16;
            Ok(on_frame(BorrowedFrame::Data {
                sid,
                end_stream: (flags & FLAG_END_STREAM) != 0,
                pad_bytes,
                payload: slice,
            }))
        }
        FRAME_HEADERS => {
            if sid == 0 {
                return Err(ErrorCode::ProtocolError);
            }
            let mut slice = strip_padding(data, flags)?;
            if (flags & FLAG_PRIORITY) != 0 {
                if slice.len() < 5 {
                    return Err(ErrorCode::FrameSizeError);
                }
                let dep = u32::from_be_bytes([slice[0], slice[1], slice[2], slice[3]])
                    & MAX_STREAM_ID;
                if dep == sid {
                    return Err(ErrorCode::ProtocolError);
                }
                slice = &slice[5..];
            }
            let end_stream = (flags & FLAG_END_STREAM) != 0;
            if (flags & FLAG_END_HEADERS) != 0 {
                Ok(on_frame(BorrowedFrame::Headers {
                    sid,
                    end_stream,
                    block: slice,
                }))
            } else {
                if slice.len() > max_header_block_size {
                    return Err(ErrorCode::EnhanceYourCalm);
                }
                *pending_headers = Some(Box::new(PendingHeaderBlock {
                    sid,
                    end_stream,
                    frames: 0,
                    empty_frames: 0,
                    buf: slice.to_vec(),
                }));
                Ok(0)
            }
        }
        FRAME_PRIORITY => {
            if sid == 0 {
                return Err(ErrorCode::ProtocolError);
            }
            if data.len() != 5 {
                return Err(ErrorCode::FrameSizeError);
            }
            Ok(on_frame(BorrowedFrame::Unknown))
        }
        FRAME_RST_STREAM => {
            if sid == 0 {
                return Err(ErrorCode::ProtocolError);
            }
            if data.len() != 4 {
                return Err(ErrorCode::FrameSizeError);
            }
            let code = u32::from_be_bytes([data[0], data[1], data[2], data[3]]);
            Ok(on_frame(BorrowedFrame::RstStream { sid, code }))
        }
        FRAME_SETTINGS => {
            if sid != 0 {
                return Err(ErrorCode::ProtocolError);
            }
            let ack = (flags & FLAG_ACK) != 0;
            if ack {
                if !data.is_empty() {
                    return Err(ErrorCode::FrameSizeError);
                }
                return Ok(on_frame(BorrowedFrame::Settings {
                    ack: true,
                    entries: &[],
                }));
            }
            if data.len() % 6 != 0 {
                return Err(ErrorCode::FrameSizeError);
            }
            Ok(on_frame(BorrowedFrame::Settings {
                ack: false,
                entries: data,
            }))
        }
        FRAME_PUSH_PROMISE => Err(ErrorCode::ProtocolError),
        FRAME_PING => {
            if sid != 0 {
                return Err(ErrorCode::ProtocolError);
            }
            if data.len() != 8 {
                return Err(ErrorCode::FrameSizeError);
            }
            let opaque = u64::from_be_bytes([
                data[0], data[1], data[2], data[3], data[4], data[5], data[6], data[7],
            ]);
            Ok(on_frame(BorrowedFrame::Ping {
                ack: (flags & FLAG_ACK) != 0,
                opaque,
            }))
        }
        FRAME_GOAWAY => {
            if sid != 0 {
                return Err(ErrorCode::ProtocolError);
            }
            if data.len() < 8 {
                return Err(ErrorCode::FrameSizeError);
            }
            let last_sid =
                u32::from_be_bytes([data[0], data[1], data[2], data[3]]) & MAX_STREAM_ID;
            let code = u32::from_be_bytes([data[4], data[5], data[6], data[7]]);
            Ok(on_frame(BorrowedFrame::GoAway {
                last_sid,
                code,
                debug: &data[8..],
            }))
        }
        FRAME_WINDOW_UPDATE => {
            if data.len() != 4 {
                return Err(ErrorCode::FrameSizeError);
            }
            let delta =
                u32::from_be_bytes([data[0], data[1], data[2], data[3]]) & MAX_STREAM_ID;
            Ok(on_frame(BorrowedFrame::WindowUpdate { sid, delta }))
        }
        FRAME_SECURITY => {
            if sid != 0 {
                return Ok(on_frame(BorrowedFrame::Unknown));
            }
            Ok(on_frame(BorrowedFrame::Security { payload: data }))
        }
        _ => Ok(on_frame(BorrowedFrame::Unknown)),
    }
}

#[inline]
fn strip_padding(data: &[u8], flags: u8) -> Result<&[u8], ErrorCode> {
    if (flags & FLAG_PADDED) == 0 {
        return Ok(data);
    }
    if data.is_empty() {
        return Err(ErrorCode::ProtocolError);
    }
    let pad_len = data[0] as usize;
    if pad_len >= data.len() {
        return Err(ErrorCode::ProtocolError);
    }
    Ok(&data[1..data.len() - pad_len])
}

// ---------------------------------------------------------------------------
// Frame Serialization
// ---------------------------------------------------------------------------

#[inline(always)]
pub unsafe fn write_header_be_ptr(
    p: *mut u8,
    len: usize,
    ftype: u8,
    flags: u8,
    sid_be: u32,
) -> *mut u8 {
    unsafe {
        let w0 = (((len as u32) << 8) | (ftype as u32)).to_be();
        std::ptr::write_unaligned(p as *mut u32, w0);
        *p.add(4) = flags;
        std::ptr::write_unaligned(p.add(5) as *mut u32, sid_be);
        p.add(FRAME_HEADER_LEN)
    }
}

#[inline(always)]
pub unsafe fn write_header_ptr(
    p: *mut u8,
    len: usize,
    ftype: u8,
    flags: u8,
    sid: u32,
) -> *mut u8 {
    unsafe { write_header_be_ptr(p, len, ftype, flags, (sid & 0x7fff_ffff).to_be()) }
}

#[cold]
#[inline(never)]
unsafe fn copy_slice_slow(p: *mut u8, src: *const u8, n: usize) -> *mut u8 {
    unsafe {
        std::ptr::copy_nonoverlapping(src, p, n);
        p.add(n)
    }
}

#[inline(always)]
pub unsafe fn write_slice_ptr(p: *mut u8, s: &[u8]) -> *mut u8 {
    let n = s.len();
    if n == 0 {
        return p;
    }
    unsafe {
        let src = s.as_ptr();
        // Straight-line fast path for 8..=16B payloads (covers 9B streaming msgs & small headers).
        if n >= 8 && n <= 16 {
            std::ptr::write_unaligned(
                p as *mut u64,
                std::ptr::read_unaligned(src as *const u64),
            );
            std::ptr::write_unaligned(
                p.add(n - 8) as *mut u64,
                std::ptr::read_unaligned(src.add(n - 8) as *const u64),
            );
            return p.add(n);
        }
        if n < 8 {
            if n >= 4 {
                std::ptr::write_unaligned(
                    p as *mut u32,
                    std::ptr::read_unaligned(src as *const u32),
                );
                std::ptr::write_unaligned(
                    p.add(n - 4) as *mut u32,
                    std::ptr::read_unaligned(src.add(n - 4) as *const u32),
                );
            } else if n >= 2 {
                std::ptr::write_unaligned(
                    p as *mut u16,
                    std::ptr::read_unaligned(src as *const u16),
                );
                *p.add(n - 1) = *src.add(n - 1);
            } else {
                *p = *src;
            }
            return p.add(n);
        }
        if n <= 32 {
            std::ptr::write_unaligned(
                p as *mut u64,
                std::ptr::read_unaligned(src as *const u64),
            );
            std::ptr::write_unaligned(
                p.add(8) as *mut u64,
                std::ptr::read_unaligned(src.add(8) as *const u64),
            );
            std::ptr::write_unaligned(
                p.add(n - 16) as *mut u64,
                std::ptr::read_unaligned(src.add(n - 16) as *const u64),
            );
            std::ptr::write_unaligned(
                p.add(n - 8) as *mut u64,
                std::ptr::read_unaligned(src.add(n - 8) as *const u64),
            );
            return p.add(n);
        }
        copy_slice_slow(p, src, n)
    }
}

#[inline]
pub fn write_header(out: &mut Vec<u8>, len: usize, ftype: u8, flags: u8, sid: u32) {
    let hdr = [
        ((len >> 16) & 0xff) as u8,
        ((len >> 8) & 0xff) as u8,
        (len & 0xff) as u8,
        ftype,
        flags,
        ((sid >> 24) & 0x7f) as u8,
        ((sid >> 16) & 0xff) as u8,
        ((sid >> 8) & 0xff) as u8,
        (sid & 0xff) as u8,
    ];
    out.extend_from_slice(&hdr);
}

pub fn encode_preface(out: &mut Vec<u8>) {
    out.extend_from_slice(CLIENT_PREFACE);
}

pub fn encode_settings(out: &mut Vec<u8>, entries: &[(u16, u32)]) {
    out.reserve(FRAME_HEADER_LEN + entries.len() * 6);
    write_header(out, entries.len() * 6, FRAME_SETTINGS, 0, 0);
    for &(id, val) in entries {
        out.extend_from_slice(&id.to_be_bytes());
        out.extend_from_slice(&val.to_be_bytes());
    }
}

pub fn encode_settings_ack(out: &mut Vec<u8>) {
    write_header(out, 0, FRAME_SETTINGS, FLAG_ACK, 0);
}

pub fn encode_ping(out: &mut Vec<u8>, ack: bool, opaque: u64) {
    out.reserve(FRAME_HEADER_LEN + 8);
    write_header(out, 8, FRAME_PING, if ack { FLAG_ACK } else { 0 }, 0);
    out.extend_from_slice(&opaque.to_be_bytes());
}

pub fn encode_rst_stream(out: &mut Vec<u8>, sid: u32, code: u32) {
    out.reserve(FRAME_HEADER_LEN + 4);
    write_header(out, 4, FRAME_RST_STREAM, 0, sid);
    out.extend_from_slice(&code.to_be_bytes());
}

pub fn encode_window_update(out: &mut Vec<u8>, sid: u32, delta: u32) {
    out.reserve(FRAME_HEADER_LEN + 4);
    write_header(out, 4, FRAME_WINDOW_UPDATE, 0, sid);
    out.extend_from_slice(&(delta & MAX_STREAM_ID).to_be_bytes());
}

pub fn encode_goaway(out: &mut Vec<u8>, last_sid: u32, code: u32, debug: &[u8]) {
    out.reserve(FRAME_HEADER_LEN + 8 + debug.len());
    write_header(out, 8 + debug.len(), FRAME_GOAWAY, 0, 0);
    out.extend_from_slice(&(last_sid & MAX_STREAM_ID).to_be_bytes());
    out.extend_from_slice(&code.to_be_bytes());
    out.extend_from_slice(debug);
}

#[inline]
pub fn encode_data(out: &mut Vec<u8>, sid: u32, payload: &[u8], end_stream: bool) {
    out.reserve(FRAME_HEADER_LEN + payload.len());
    write_header(
        out,
        payload.len(),
        FRAME_DATA,
        if end_stream { FLAG_END_STREAM } else { 0 },
        sid,
    );
    out.extend_from_slice(payload);
}

pub fn encode_data_from_deque(
    out: &mut Vec<u8>,
    sid: u32,
    src: &mut VecDeque<u8>,
    len: usize,
    end_stream: bool,
) {
    out.reserve(FRAME_HEADER_LEN + len);
    write_header(
        out,
        len,
        FRAME_DATA,
        if end_stream { FLAG_END_STREAM } else { 0 },
        sid,
    );
    let mut rem = len;
    while rem > 0 {
        let (front, _) = src.as_slices();
        let take = front.len().min(rem);
        out.extend_from_slice(&front[..take]);
        src.drain(..take);
        rem -= take;
    }
}

pub fn encode_headers(
    out: &mut Vec<u8>,
    sid: u32,
    block: &[u8],
    end_stream: bool,
    max_frame_size: u32,
) {
    encode_headers_slices(out, sid, &[block], block.len(), end_stream, max_frame_size);
}

#[inline]
pub fn encode_headers_slices(
    out: &mut Vec<u8>,
    sid: u32,
    slices: &[&[u8]],
    total_len: usize,
    end_stream: bool,
    max_frame_size: u32,
) {
    let max_chunk = (max_frame_size as usize).max(1);
    if total_len <= max_chunk {
        let mut flags = FLAG_END_HEADERS;
        if end_stream {
            flags |= FLAG_END_STREAM;
        }
        out.reserve(FRAME_HEADER_LEN + total_len);
        write_header(out, total_len, FRAME_HEADERS, flags, sid);
        for s in slices {
            out.extend_from_slice(s);
        }
        return;
    }
    let mut cursor = SliceCursor::new(slices);
    let mut rem = total_len;
    let mut first = true;
    while rem > 0 {
        let chunk = rem.min(max_chunk);
        let is_last = chunk == rem;
        let ftype = if first {
            FRAME_HEADERS
        } else {
            FRAME_CONTINUATION
        };
        let mut flags = 0u8;
        if first && end_stream {
            flags |= FLAG_END_STREAM;
        }
        if is_last {
            flags |= FLAG_END_HEADERS;
        }
        out.reserve(FRAME_HEADER_LEN + chunk);
        write_header(out, chunk, ftype, flags, sid);
        cursor.copy_into_vec(out, chunk);
        rem -= chunk;
        first = false;
    }
}

pub fn encode_security_frame(out: &mut Vec<u8>, payload: &[u8]) {
    out.reserve(FRAME_HEADER_LEN + payload.len());
    write_header(out, payload.len(), FRAME_SECURITY, 0, 0);
    out.extend_from_slice(payload);
}

pub struct SliceCursor<'a> {
    slices: &'a [&'a [u8]],
    idx: usize,
    off: usize,
}

impl<'a> SliceCursor<'a> {
    #[inline]
    pub fn new(slices: &'a [&'a [u8]]) -> Self {
        Self {
            slices,
            idx: 0,
            off: 0,
        }
    }

    #[inline]
    pub fn copy_into_vec(&mut self, out: &mut Vec<u8>, mut n: usize) {
        while n > 0 && self.idx < self.slices.len() {
            let cur = self.slices[self.idx];
            let avail = cur.len() - self.off;
            if avail == 0 {
                self.idx += 1;
                self.off = 0;
                continue;
            }
            let take = avail.min(n);
            out.extend_from_slice(&cur[self.off..self.off + take]);
            self.off += take;
            n -= take;
        }
    }

    pub fn copy_rest_into_deque(&mut self, out: &mut VecDeque<u8>) {
        while self.idx < self.slices.len() {
            let cur = self.slices[self.idx];
            if self.off < cur.len() {
                let _ = std::io::Write::write_all(out, &cur[self.off..]);
            }
            self.idx += 1;
            self.off = 0;
        }
    }
}
