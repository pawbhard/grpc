// Copyright 2026 gRPC authors.
// Licensed under the Apache License, Version 2.0.

//! Outbound wire-buffer pool (`LazyOutBuf`), inline-indexed `StreamTable`,
//! `CallToSidTable`, fast hashers, and lazy `ColdDeque`.

use std::collections::{HashMap, HashSet, VecDeque};
use std::hash::{BuildHasherDefault, Hasher};
use std::ops::{Deref, DerefMut};

use crate::stream::Stream;

use super::{
    INLINE_STREAM_MASK, INLINE_STREAM_SLOTS, OUTBUF_POOL_CAP, OUTBUF_POOL_LARGE_CAP,
    OUTBUF_POOL_LARGE_MAX_PER_THREAD, OUTBUF_POOL_MAX_PER_THREAD, OUTBUF_PREFIX_LEN,
};

thread_local! {
    static OUTBUF_POOL: std::cell::RefCell<Vec<Vec<u8>>> =
        const { std::cell::RefCell::new(Vec::new()) };
    static OUTBUF_POOL_LARGE: std::cell::RefCell<Vec<Vec<u8>>> =
        const { std::cell::RefCell::new(Vec::new()) };
}

#[inline]
pub(super) fn new_outbuf() -> Vec<u8> {
    let mut v = OUTBUF_POOL
        .try_with(|pool| pool.borrow_mut().pop())
        .ok()
        .flatten()
        .unwrap_or_else(|| Vec::with_capacity(OUTBUF_POOL_CAP));
    v.clear();
    v.resize(OUTBUF_PREFIX_LEN, 0);
    v
}

#[cold]
#[inline(never)]
pub(super) fn new_outbuf_large() -> Vec<u8> {
    let mut v = OUTBUF_POOL_LARGE
        .try_with(|pool| pool.borrow_mut().pop())
        .ok()
        .flatten()
        .unwrap_or_else(|| Vec::with_capacity(OUTBUF_POOL_LARGE_CAP));
    v.clear();
    v.resize(OUTBUF_PREFIX_LEN, 0);
    v
}

#[inline]
pub(super) fn recycle_outbuf(v: Vec<u8>) {
    let cap = v.capacity();
    if cap == OUTBUF_POOL_CAP {
        let _ = OUTBUF_POOL.try_with(|pool| {
            let mut p = pool.borrow_mut();
            if p.len() < OUTBUF_POOL_MAX_PER_THREAD {
                p.push(v);
            }
        });
    } else if cap == OUTBUF_POOL_LARGE_CAP {
        let _ = OUTBUF_POOL_LARGE.try_with(|pool| {
            let mut p = pool.borrow_mut();
            if p.len() < OUTBUF_POOL_LARGE_MAX_PER_THREAD {
                p.push(v);
            }
        });
    }
}

/// Zero-overhead `Vec<u8>` wrapper that stays unallocated (`cap == 0`, `0 B`
/// heap footprint) on idle connections and lazily pulls from the 16 KiB / 64
/// KiB per-thread `OUTBUF_POOL` on first mutable access, guaranteeing bytes
/// `0..OUTBUF_PREFIX_LEN` are always reserved for `OutBufSliceRefcount`.
#[repr(transparent)]
pub struct LazyOutBuf(Vec<u8>);

impl LazyOutBuf {
    #[inline(always)]
    pub const fn empty() -> Self {
        Self(Vec::new())
    }

    #[cold]
    #[inline(never)]
    fn init_default(&mut self) {
        self.0 = new_outbuf();
    }

    #[cold]
    #[inline(never)]
    fn init_or_grow(&mut self, additional: usize) {
        if self.0.is_empty() {
            let need_total = OUTBUF_PREFIX_LEN.saturating_add(additional);
            if need_total <= OUTBUF_POOL_CAP {
                self.0 = new_outbuf();
            } else if need_total <= OUTBUF_POOL_LARGE_CAP {
                self.0 = new_outbuf_large();
            } else {
                let mut v = Vec::with_capacity(need_total);
                v.resize(OUTBUF_PREFIX_LEN, 0);
                self.0 = v;
            }
            return;
        }
        let needed = self.0.len().saturating_add(additional);
        if needed <= OUTBUF_POOL_LARGE_CAP && self.0.capacity() < OUTBUF_POOL_LARGE_CAP {
            let mut large = new_outbuf_large();
            large.clear();
            large.extend_from_slice(&self.0);
            let old = std::mem::replace(&mut self.0, large);
            recycle_outbuf(old);
        } else {
            self.0.reserve(additional);
        }
    }

    #[inline(always)]
    pub fn reserve(&mut self, additional: usize) {
        if self.0.is_empty() || self.0.capacity() - self.0.len() < additional {
            self.init_or_grow(additional);
        }
    }

    #[inline(always)]
    pub fn take_inner(&mut self) -> Vec<u8> {
        std::mem::take(&mut self.0)
    }

    #[inline(always)]
    pub fn recycle_and_clear(&mut self) {
        let v = std::mem::take(&mut self.0);
        if v.capacity() > 0 {
            recycle_outbuf(v);
        }
    }
}

impl Deref for LazyOutBuf {
    type Target = Vec<u8>;
    #[inline(always)]
    fn deref(&self) -> &Vec<u8> {
        &self.0
    }
}

impl DerefMut for LazyOutBuf {
    #[inline(always)]
    fn deref_mut(&mut self) -> &mut Vec<u8> {
        if self.0.is_empty() {
            self.init_default();
        }
        &mut self.0
    }
}


#[derive(Default)]
pub struct FxHasher {
    hash: u64,
}

impl Hasher for FxHasher {
    #[inline]
    fn write(&mut self, bytes: &[u8]) {
        for &b in bytes {
            self.hash = (self.hash.rotate_left(5) ^ b as u64).wrapping_mul(0x517cc1b727220a95);
        }
    }

    #[inline]
    fn write_u32(&mut self, i: u32) {
        self.hash = (self.hash.rotate_left(5) ^ i as u64).wrapping_mul(0x517cc1b727220a95);
    }

    #[inline]
    fn write_u64(&mut self, i: u64) {
        self.hash = (self.hash.rotate_left(5) ^ i).wrapping_mul(0x517cc1b727220a95);
    }

    #[inline]
    fn finish(&self) -> u64 {
        self.hash
    }
}

pub(super) type FastHashMap<K, V> = HashMap<K, V, BuildHasherDefault<FxHasher>>;
pub(super) type FastHashSet<K> = HashSet<K, BuildHasherDefault<FxHasher>>;

#[derive(Clone, Copy)]
pub struct SeededFxBuildHasher {
    seed: u64,
}

impl Default for SeededFxBuildHasher {
    fn default() -> Self {
        use std::hash::BuildHasher;
        let rs = std::collections::hash_map::RandomState::new();
        Self {
            seed: rs.hash_one(0x9e3779b97f4a7c15u64),
        }
    }
}

impl std::hash::BuildHasher for SeededFxBuildHasher {
    type Hasher = FxHasher;
    #[inline]
    fn build_hasher(&self) -> FxHasher {
        FxHasher { hash: self.seed }
    }
}

pub(super) type SeededFastHashMap<K, V> = HashMap<K, V, SeededFxBuildHasher>;

/// Direct-indexed 256-slot stream table with lazily-boxed `SeededFastHashMap`
/// overflow fallback (24 bytes inline; single NULL check on the fast path).
/// Client-initiated HTTP/2 stream IDs are strictly consecutive odd numbers
/// (`1, 3, 5, ...`), so `(sid >> 1) & 255` maps up to 256 concurrent streams
/// with zero hashing and zero collisions.
#[repr(C)]
pub struct StreamTable {
    inline: Box<[Stream; INLINE_STREAM_SLOTS]>,
    overflow: Option<Box<SeededFastHashMap<u32, Stream>>>,
    len: usize,
}

impl StreamTable {
    pub fn new() -> Self {
        let inline: Box<[Stream; INLINE_STREAM_SLOTS]> =
            Box::new(std::array::from_fn(|_| Stream::empty()));
        Self {
            inline,
            overflow: None,
            len: 0,
        }
    }

    #[inline(always)]
    fn slot(sid: u32) -> usize {
        ((sid >> 1) as usize) & INLINE_STREAM_MASK
    }

    #[cfg(test)]
    #[inline(always)]
    pub fn inline_ptr(&self) -> *const u8 {
        self.inline.as_ptr() as *const u8
    }

    #[inline(always)]
    pub fn inline_mut_ptr(&mut self) -> *mut Stream {
        self.inline.as_mut_ptr()
    }

    #[inline(always)]
    fn overflow_is_empty(&self) -> bool {
        match &self.overflow {
            None => true,
            Some(m) => m.is_empty(),
        }
    }

    #[inline]
    pub fn len(&self) -> usize {
        self.len
    }

    #[inline]
    pub fn is_empty(&self) -> bool {
        self.len == 0
    }

    #[cold]
    #[inline(never)]
    fn get_overflow(&self, sid: &u32) -> Option<&Stream> {
        self.overflow.as_ref().and_then(|m| m.get(sid))
    }

    #[cold]
    #[inline(never)]
    fn get_mut_overflow(&mut self, sid: &u32) -> Option<&mut Stream> {
        self.overflow.as_mut().and_then(|m| m.get_mut(sid))
    }

    #[inline]
    pub fn get(&self, sid: &u32) -> Option<&Stream> {
        let s = *sid;
        let idx = Self::slot(s);
        let slot = &self.inline[idx];
        if slot.sid == s && s != 0 {
            return Some(slot);
        }
        if self.overflow.is_none() {
            return None;
        }
        self.get_overflow(sid)
    }

    #[inline]
    pub fn get_mut(&mut self, sid: &u32) -> Option<&mut Stream> {
        let s = *sid;
        let idx = Self::slot(s);
        if self.inline[idx].sid == s && s != 0 {
            return Some(&mut self.inline[idx]);
        }
        if self.overflow.is_none() {
            return None;
        }
        self.get_mut_overflow(sid)
    }

    #[inline]
    pub fn contains_key(&self, sid: &u32) -> bool {
        self.get(sid).is_some()
    }

    /// Emplaces a brand-new stream whose `sid` is strictly greater than any
    /// previously inserted stream ID (guaranteed by monotonic client allocation
    /// and server `sid > last_new_stream_id` checks), so an empty inline slot
    /// (`cur_sid == 0`) can never already exist in `self.overflow`.
    #[inline(always)]
    pub fn emplace_in_place_raw(
        &mut self,
        sid: u32,
        call_id: u32,
        flags: u32,
        buffered_recv_bytes: u32,
        send_win_delta: i32,
        recv_win_delta: i32,
    ) {
        let idx = Self::slot(sid);
        let cur_sid = self.inline[idx].sid;
        if cur_sid == 0 {
            debug_assert!(self.overflow.as_ref().is_none_or(|m| !m.contains_key(&sid)));
            self.len += 1;
            self.inline[idx].init_in_place_raw(
                sid,
                call_id,
                flags,
                buffered_recv_bytes,
                send_win_delta,
                recv_win_delta,
            );
            return;
        }
        let slot = self.emplace_in_place_slow(sid, call_id, idx, cur_sid);
        slot.init_in_place_raw(
            sid,
            call_id,
            flags,
            buffered_recv_bytes,
            send_win_delta,
            recv_win_delta,
        );
    }

    #[inline(always)]
    pub fn emplace_in_place(&mut self, sid: u32, call_id: u32) -> &mut Stream {
        let idx = Self::slot(sid);
        let cur_sid = self.inline[idx].sid;
        if cur_sid == 0 {
            debug_assert!(self.overflow.as_ref().is_none_or(|m| !m.contains_key(&sid)));
            self.len += 1;
            let slot = &mut self.inline[idx];
            slot.reset_in_place(sid, call_id);
            return slot;
        }
        self.emplace_in_place_slow(sid, call_id, idx, cur_sid)
    }

    #[cold]
    #[inline(never)]
    fn emplace_in_place_slow(
        &mut self,
        sid: u32,
        call_id: u32,
        idx: usize,
        cur_sid: u32,
    ) -> &mut Stream {
        if cur_sid == sid {
            let slot = &mut self.inline[idx];
            slot.reset_in_place(sid, call_id);
            slot
        } else {
            let m = self
                .overflow
                .get_or_insert_with(|| Box::new(SeededFastHashMap::default()));
            let existed = m.contains_key(&sid);
            let slot = m.entry(sid).or_insert_with(|| Stream::new(sid, call_id));
            if existed {
                slot.reset_in_place(sid, call_id);
            } else {
                self.len += 1;
            }
            slot
        }
    }

    #[cold]
    #[inline(never)]
    fn drop_slot_cold(slot: &mut Stream) {
        slot.cold = None;
    }

    #[inline(always)]
    pub fn remove_if_map<F, R>(&mut self, sid: u32, f: F) -> Option<R>
    where
        F: FnOnce(&Stream) -> Option<R>,
    {
        let idx = Self::slot(sid);
        let slot = &mut self.inline[idx];
        if slot.sid == sid && sid != 0 {
            if let Some(res) = f(slot) {
                slot.sid = 0;
                if slot.cold.is_some() {
                    Self::drop_slot_cold(slot);
                }
                self.len -= 1;
                return Some(res);
            }
            return None;
        }
        if self.overflow.is_none() {
            return None;
        }
        self.remove_if_map_overflow(sid, f)
    }

    #[cold]
    #[inline(never)]
    fn remove_if_map_overflow<F, R>(&mut self, sid: u32, f: F) -> Option<R>
    where
        F: FnOnce(&Stream) -> Option<R>,
    {
        let m = self.overflow.as_mut()?;
        let res = f(m.get(&sid)?)?;
        m.remove(&sid);
        if m.is_empty() {
            self.overflow = None;
        }
        self.len -= 1;
        Some(res)
    }

    #[inline]
    pub fn insert(&mut self, sid: u32, st: Stream) {
        let idx = Self::slot(sid);
        let cur_sid = self.inline[idx].sid;
        if cur_sid == 0 {
            if let Some(m) = self.overflow.as_mut() {
                if m.remove(&sid).is_some() {
                    self.len -= 1;
                }
                if m.is_empty() {
                    self.overflow = None;
                }
            }
            self.inline[idx] = st;
            self.len += 1;
        } else if cur_sid == sid {
            self.inline[idx] = st;
        } else {
            let m = self
                .overflow
                .get_or_insert_with(|| Box::new(SeededFastHashMap::default()));
            if m.insert(sid, st).is_none() {
                self.len += 1;
            }
        }
    }

    #[inline]
    pub fn remove(&mut self, sid: &u32) -> Option<Stream> {
        let s = *sid;
        let idx = Self::slot(s);
        if self.inline[idx].sid == s && s != 0 {
            self.len -= 1;
            return Some(std::mem::replace(&mut self.inline[idx], Stream::empty()));
        }
        let m = self.overflow.as_mut()?;
        let r = m.remove(sid);
        if r.is_some() {
            self.len -= 1;
            if m.is_empty() {
                self.overflow = None;
            }
        }
        r
    }

    #[inline]
    pub fn remove_if<F>(&mut self, sid: u32, pred: F) -> Option<Stream>
    where
        F: FnOnce(&Stream) -> bool,
    {
        let idx = Self::slot(sid);
        if self.inline[idx].sid == sid && sid != 0 {
            if pred(&self.inline[idx]) {
                self.len -= 1;
                return Some(std::mem::replace(&mut self.inline[idx], Stream::empty()));
            }
            return None;
        }
        if self.overflow_is_empty() {
            return None;
        }
        let m = self.overflow.as_mut()?;
        if let Some(st) = m.get(&sid) {
            if !pred(st) {
                return None;
            }
        } else {
            return None;
        }
        self.len -= 1;
        let r = m.remove(&sid);
        if m.is_empty() {
            self.overflow = None;
        }
        r
    }

    pub fn any_value<F>(&self, mut f: F) -> bool
    where
        F: FnMut(&Stream) -> bool,
    {
        if self.len == 0 {
            return false;
        }
        for slot in self.inline.iter() {
            if slot.sid != 0 && f(slot) {
                return true;
            }
        }
        if let Some(m) = self.overflow.as_ref() {
            for st in m.values() {
                if f(st) {
                    return true;
                }
            }
        }
        false
    }

    pub fn for_each_mut<F>(&mut self, mut f: F)
    where
        F: FnMut(u32, &mut Stream),
    {
        if self.len == 0 {
            return;
        }
        for slot in self.inline.iter_mut() {
            if slot.sid != 0 {
                let sid = slot.sid;
                f(sid, slot);
            }
        }
        if let Some(m) = self.overflow.as_mut() {
            for (&sid, st) in m.iter_mut() {
                f(sid, st);
            }
        }
    }

    pub fn collect_keys_gt(&self, threshold: u32) -> Vec<u32> {
        let mut out = Vec::new();
        if self.len == 0 {
            return out;
        }
        for slot in self.inline.iter() {
            if slot.sid > threshold {
                out.push(slot.sid);
            }
        }
        if let Some(m) = self.overflow.as_ref() {
            for &sid in m.keys() {
                if sid > threshold {
                    out.push(sid);
                }
            }
        }
        out
    }

    pub fn drain_all(&mut self) -> Vec<Stream> {
        let mut out = Vec::with_capacity(self.len);
        if self.len == 0 {
            return out;
        }
        for slot in self.inline.iter_mut() {
            if slot.sid != 0 {
                out.push(std::mem::replace(slot, Stream::empty()));
            }
        }
        if let Some(mut m) = self.overflow.take() {
            for (_, st) in m.drain() {
                out.push(st);
            }
        }
        self.len = 0;
        out
    }
}

impl Default for StreamTable {
    fn default() -> Self {
        Self::new()
    }
}

/// Direct-indexed 256-slot client `call_id -> sid` table (empty on servers).
/// Uses thin `Option<Box<[(u32, u32); 256]>>` + lazily-boxed overflow (16 B
/// inline total, zero bounds check on `call_id & 255`).
#[repr(C)]
pub struct CallToSidTable {
    inline: Option<Box<[(u32, u32); INLINE_STREAM_SLOTS]>>,
    overflow: Option<Box<FastHashMap<u32, u32>>>,
}

impl CallToSidTable {
    pub fn new(_is_client: bool) -> Self {
        // Lazily allocated: canonical client calls (sid == 2*call_id - 1) never
        // allocate or touch this table.
        Self {
            inline: None,
            overflow: None,
        }
    }

    #[inline(always)]
    pub fn is_unallocated(&self) -> bool {
        self.inline.is_none() && self.overflow.is_none()
    }

    #[inline]
    pub fn get(&self, call_id: &u32) -> Option<&u32> {
        let c = *call_id;
        if c == 0 {
            return None;
        }
        if let Some(arr) = self.inline.as_ref() {
            let entry = &arr[(c as usize) & INLINE_STREAM_MASK];
            if entry.0 == c {
                return Some(&entry.1);
            }
        }
        self.overflow.as_ref().and_then(|m| m.get(call_id))
    }

    #[cold]
    #[inline(never)]
    pub fn insert(&mut self, call_id: u32, sid: u32) {
        if call_id != 0 {
            let arr = self
                .inline
                .get_or_insert_with(|| Box::new([(0u32, 0u32); INLINE_STREAM_SLOTS]));
            let entry = &mut arr[(call_id as usize) & INLINE_STREAM_MASK];
            if entry.0 == 0 && self.overflow.is_none() {
                *entry = (call_id, sid);
                return;
            }
            if entry.0 == 0 {
                if let Some(m) = self.overflow.as_mut() {
                    m.remove(&call_id);
                    if m.is_empty() {
                        self.overflow = None;
                    }
                }
                *entry = (call_id, sid);
                return;
            }
            if entry.0 == call_id {
                entry.1 = sid;
                return;
            }
        }
        self.insert_overflow(call_id, sid);
    }

    #[cold]
    #[inline(never)]
    fn insert_overflow(&mut self, call_id: u32, sid: u32) {
        self.overflow
            .get_or_insert_with(|| Box::new(FastHashMap::default()))
            .insert(call_id, sid);
    }

    #[cold]
    #[inline(never)]
    pub fn remove(&mut self, call_id: &u32) -> Option<u32> {
        let c = *call_id;
        if c != 0 {
            if let Some(arr) = self.inline.as_mut() {
                let entry = &mut arr[(c as usize) & INLINE_STREAM_MASK];
                if entry.0 == c {
                    let sid = entry.1;
                    entry.0 = 0;
                    return Some(sid);
                }
            }
        }
        let m = self.overflow.as_mut()?;
        let r = m.remove(call_id);
        if m.is_empty() {
            self.overflow = None;
        }
        r
    }

    pub fn clear(&mut self) {
        self.inline = None;
        self.overflow = None;
    }
}

/// Lazily-boxed 8-byte `VecDeque` wrapper so steady-state empty checks on hot
/// unary paths cost a single null-pointer check without bloating `TransportCore`.
#[repr(transparent)]
pub struct ColdDeque<T>(Option<Box<VecDeque<T>>>);

impl<T> ColdDeque<T> {
    #[inline(always)]
    pub const fn new() -> Self {
        Self(None)
    }

    #[inline(always)]
    pub fn is_empty(&self) -> bool {
        match &self.0 {
            None => true,
            Some(q) => q.is_empty(),
        }
    }

    #[inline(always)]
    pub fn len(&self) -> usize {
        match &self.0 {
            None => 0,
            Some(q) => q.len(),
        }
    }

    #[inline]
    pub fn front(&self) -> Option<&T> {
        self.0.as_ref().and_then(|q| q.front())
    }

    #[cold]
    #[inline(never)]
    pub fn push_back(&mut self, v: T) {
        self.0.get_or_insert_with(|| Box::new(VecDeque::new())).push_back(v);
    }

    #[inline]
    pub fn pop_front(&mut self) -> Option<T> {
        let q = self.0.as_mut()?;
        let v = q.pop_front();
        if q.is_empty() {
            self.0 = None;
        }
        v
    }

    #[cold]
    #[inline(never)]
    pub fn extend<I: IntoIterator<Item = T>>(&mut self, iter: I) {
        let mut it = iter.into_iter();
        if let Some(first) = it.next() {
            let q = self.0.get_or_insert_with(|| Box::new(VecDeque::new()));
            q.push_back(first);
            q.extend(it);
        }
    }

    #[inline]
    pub fn clear(&mut self) {
        self.0 = None;
    }
}

impl<T: PartialEq> ColdDeque<T> {
    #[inline]
    pub fn contains(&self, v: &T) -> bool {
        self.0.as_ref().map_or(false, |q| q.contains(v))
    }

    #[cold]
    #[inline(never)]
    pub fn remove_first_eq(&mut self, v: &T) -> bool {
        let Some(q) = self.0.as_mut() else {
            return false;
        };
        if let Some(pos) = q.iter().position(|x| x == v) {
            q.remove(pos);
            if q.is_empty() {
                self.0 = None;
            }
            true
        } else {
            false
        }
    }
}

