// Copyright 2026 gRPC authors.
// Licensed under the Apache License, Version 2.0.

//! Optional NDJSON trace emitter for TLC validation against `Chttp2Transport.tla`.
//! Zero-overhead when `GRPC_H2RUST_TRACE_FILE` is unset and no path is configured.

use std::fmt::{self, Write as _};
use std::fs::OpenOptions;
use std::io::Write;
use std::sync::Mutex;
use std::sync::atomic::{AtomicU64, Ordering};

use crate::types::Role;

static GLOBAL_SEQ: AtomicU64 = AtomicU64::new(1);
static WRITE_LOCK: Mutex<()> = Mutex::new(());

/// Emit a trace event without evaluating format arguments when tracing is disabled.
#[macro_export]
macro_rules! trace_ev {
    ($tracer:expr, $action:expr) => {{
        let t = &mut $tracer;
        if t.enabled() {
            t.emit_cold($action, "");
        }
    }};
    ($tracer:expr, $action:expr, $($arg:tt)+) => {{
        let t = &mut $tracer;
        if t.enabled() {
            t.emit_fmt($action, format_args!($($arg)+));
        }
    }};
}

#[repr(C)]
pub struct Tracer {
    file: Option<std::fs::File>,
    role: Role,
}

impl Tracer {
    pub fn from_env(role: Role) -> Self {
        let file = std::env::var("GRPC_H2RUST_TRACE_FILE")
            .ok()
            .filter(|s| !s.is_empty())
            .and_then(|p| OpenOptions::new().create(true).append(true).open(p).ok());
        Self { role, file }
    }

    pub fn set_path(&mut self, path: &str) {
        if path.is_empty() {
            self.file = None;
        } else {
            self.file = OpenOptions::new().create(true).append(true).open(path).ok();
        }
    }

    #[inline]
    pub fn enabled(&self) -> bool {
        self.file.is_some()
    }

    #[inline]
    pub fn emit(&mut self, action: &str, fields_json: &str) {
        if self.file.is_some() {
            self.emit_cold(action, fields_json);
        }
    }

    #[cold]
    #[inline(never)]
    pub fn emit_cold(&mut self, action: &str, fields_json: &str) {
        let Some(ref mut f) = self.file else {
            return;
        };
        let seq = GLOBAL_SEQ.fetch_add(1, Ordering::Relaxed);
        let mut line = String::with_capacity(64 + action.len() + fields_json.len());
        let _ = write!(
            line,
            "{{\"seq\":{},\"role\":\"{}\",\"action\":\"{}\"",
            seq,
            self.role.as_tla(),
            action
        );
        if !fields_json.is_empty() {
            line.push(',');
            line.push_str(fields_json);
        }
        line.push_str("}\n");
        let _guard = WRITE_LOCK.lock().unwrap_or_else(|e| e.into_inner());
        let _ = f.write_all(line.as_bytes());
    }

    #[cold]
    #[inline(never)]
    pub fn emit_fmt(&mut self, action: &str, args: fmt::Arguments<'_>) {
        let Some(ref mut f) = self.file else {
            return;
        };
        let seq = GLOBAL_SEQ.fetch_add(1, Ordering::Relaxed);
        let mut line = String::with_capacity(96 + action.len());
        let _ = write!(
            line,
            "{{\"seq\":{},\"role\":\"{}\",\"action\":\"{}\",{}}}\n",
            seq,
            self.role.as_tla(),
            action,
            args
        );
        let _guard = WRITE_LOCK.lock().unwrap_or_else(|e| e.into_inner());
        let _ = f.write_all(line.as_bytes());
    }
}
