// Copyright 2026 gRPC authors.
// Licensed under the Apache License, Version 2.0.

//! gRPC-over-HTTP/2 request header validation helpers (modeled on `grpc` 0.10.0
//! `server/transport/hyper/validation.rs`).

/// Validates a gRPC `content-type` header value per the gRPC-over-HTTP/2 spec:
/// case-insensitive `application/grpc`, optionally followed by `+...` or `;...`.
pub fn is_valid_grpc_content_type(ct: &str) -> bool {
    const PREFIX: &str = "application/grpc";
    let Some((prefix, rest)) = ct.split_at_checked(PREFIX.len()) else {
        return false;
    };
    prefix.eq_ignore_ascii_case(PREFIX)
        && (rest.is_empty() || rest.starts_with('+') || rest.starts_with(';'))
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum RequestValidationError {
    MethodNotAllowed,       // HTTP 405
    UnsupportedMediaType,   // HTTP 415
}

pub fn validate_request_basics(
    method: &str,
    content_type: Option<&str>,
) -> Result<(), RequestValidationError> {
    if method != "POST" {
        return Err(RequestValidationError::MethodNotAllowed);
    }
    if let Some(ct) = content_type {
        if !is_valid_grpc_content_type(ct) {
            return Err(RequestValidationError::UnsupportedMediaType);
        }
    }
    Ok(())
}
