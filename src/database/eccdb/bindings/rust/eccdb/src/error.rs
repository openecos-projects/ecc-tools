// SPDX-License-Identifier: MulanPSL-2.0

use std::{ffi::CStr, slice};

use eccdb_sys as sys;

pub type Result<T> = std::result::Result<T, EccdbError>;

#[derive(Debug, thiserror::Error)]
pub enum EccdbError {
    #[error("invalid argument: {0}")]
    InvalidArgument(String),
    #[error("invalid database handle: {0}")]
    InvalidDbHandle(String),
    #[error("not found: {0}")]
    NotFound(String),
    #[error("conflict: {0}")]
    Conflict(String),
    #[error("frozen read-only database: {0}")]
    FrozenReadOnly(String),
    #[error("I/O failed: {0}")]
    IoFailed(String),
    #[error("schema mismatch: {0}")]
    SchemaMismatch(String),
    #[error("cancelled: {0}")]
    Cancelled(String),
    #[error("internal error: {0}")]
    Internal(String),
    #[error("unrecognized EccDB status {code}: {message}")]
    UnknownStatus { code: u32, message: String },
    #[error("EccDB returned an invalid UTF-8 string")]
    InvalidUtf8(#[from] std::string::FromUtf8Error),
}

pub(crate) fn check(code: sys::eccdb_status_t) -> Result<()> {
    if code == sys::ECCDB_OK {
        return Ok(());
    }

    // SAFETY: The ABI supplies a thread-local NUL-terminated message. Copy
    // it before any other ABI call on this thread.
    let message = unsafe {
        let ptr = sys::eccdb_last_error_message();
        if ptr.is_null() {
            String::new()
        } else {
            CStr::from_ptr(ptr).to_string_lossy().into_owned()
        }
    };
    Err(match code {
        sys::ECCDB_ERR_INVALID_ARGUMENT => EccdbError::InvalidArgument(message),
        sys::ECCDB_ERR_INVALID_DB_HANDLE => EccdbError::InvalidDbHandle(message),
        sys::ECCDB_ERR_NOT_FOUND => EccdbError::NotFound(message),
        sys::ECCDB_ERR_CONFLICT => EccdbError::Conflict(message),
        sys::ECCDB_ERR_FROZEN_READ_ONLY => EccdbError::FrozenReadOnly(message),
        sys::ECCDB_ERR_IO_FAILED => EccdbError::IoFailed(message),
        sys::ECCDB_ERR_SCHEMA_MISMATCH => EccdbError::SchemaMismatch(message),
        sys::ECCDB_ERR_CANCELLED => EccdbError::Cancelled(message),
        sys::ECCDB_ERR_INTERNAL => EccdbError::Internal(message),
        _ => EccdbError::UnknownStatus { code, message },
    })
}

pub(crate) fn output<T: Default>(call: impl FnOnce(*mut T) -> sys::eccdb_status_t) -> Result<T> {
    let mut value = T::default();
    check(call(&mut value))?;
    Ok(value)
}

pub(crate) fn count32(count: usize) -> Result<u32> {
    u32::try_from(count)
        .map_err(|_| EccdbError::InvalidArgument("input exceeds the ABI count limit".into()))
}

pub(crate) fn string_view(text: &str) -> Result<sys::eccdb_str_view_t> {
    Ok(sys::eccdb_str_view_t {
        data: text.as_ptr().cast(),
        len: count32(text.len())?,
    })
}

/// The caller must supply a live string view from a successful ABI call.
pub(crate) unsafe fn copy_string(view: sys::eccdb_str_view_t) -> Result<String> {
    if view.len == 0 {
        return Ok(String::new());
    }
    // SAFETY: A nonempty live view points to initialized bytes for its length.
    let bytes = unsafe { slice::from_raw_parts(view.data.cast::<u8>(), view.len as usize) };
    Ok(String::from_utf8(bytes.to_vec())?)
}
