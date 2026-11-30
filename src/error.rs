use std::ffi::CStr;
use std::fmt;
use std::io;
use std::os::raw::c_int;
use std::path::{Path, PathBuf};
use std::sync::Arc;

use crate::ffi;

/// The category of an [`Error`].
///
/// Each kind except [`ErrorKind::Other`] corresponds to one error code of the C core; errors raised by the
/// Rust layer use the kind that describes them best.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
#[non_exhaustive]
pub enum ErrorKind {
    /// An argument or a batch does not fit the call or the schema (`AURA_ERR_ARGS`).
    InvalidArgument,
    /// An allocation failed (`AURA_ERR_NOMEM`).
    OutOfMemory,
    /// Opening, reading, writing or renaming a file failed (`AURA_ERR_IO`).
    Io,
    /// The data is not a valid `.aura` file or is damaged (`AURA_ERR_CORRUPT`).
    Corrupt,
    /// A CRC32 checksum did not match (`AURA_ERR_CRC`).
    Checksum,
    /// The file was written by an unsupported format version (`AURA_ERR_VERSION`).
    UnsupportedVersion,
    /// The schema breaks a limit or a rule of the format (`AURA_ERR_SCHEMA`).
    Schema,
    /// A value cannot be stored in its column, for example a float that is not exact at the column's
    /// decimal scale (`AURA_ERR_OVERFLOW`).
    OutOfRange,
    /// The `AURA_ISA` environment variable names an instruction set that this CPU or build does not have
    /// (`AURA_ERR_ISA`).
    InstructionSet,
    /// A saved plan or a stated relation does not fit the table, or a plan text does not parse
    /// (`AURA_ERR_PLAN`).
    Plan,
    /// An error code this crate does not know.
    Other,
}

impl ErrorKind {
    pub(crate) fn from_code(code: c_int) -> Self {
        match code {
            ffi::AURA_ERR_ARGS => ErrorKind::InvalidArgument,
            ffi::AURA_ERR_NOMEM => ErrorKind::OutOfMemory,
            ffi::AURA_ERR_IO => ErrorKind::Io,
            ffi::AURA_ERR_CORRUPT => ErrorKind::Corrupt,
            ffi::AURA_ERR_CRC => ErrorKind::Checksum,
            ffi::AURA_ERR_VERSION => ErrorKind::UnsupportedVersion,
            ffi::AURA_ERR_SCHEMA => ErrorKind::Schema,
            ffi::AURA_ERR_OVERFLOW => ErrorKind::OutOfRange,
            ffi::AURA_ERR_ISA => ErrorKind::InstructionSet,
            ffi::AURA_ERR_NOT_FOUND => ErrorKind::InvalidArgument,
            ffi::AURA_ERR_TYPE => ErrorKind::Schema,
            ffi::AURA_ERR_PLAN => ErrorKind::Plan,
            _ => ErrorKind::Other,
        }
    }

    fn code(self) -> i32 {
        match self {
            ErrorKind::InvalidArgument => ffi::AURA_ERR_ARGS,
            ErrorKind::OutOfMemory => ffi::AURA_ERR_NOMEM,
            ErrorKind::Io => ffi::AURA_ERR_IO,
            ErrorKind::Corrupt => ffi::AURA_ERR_CORRUPT,
            ErrorKind::Checksum => ffi::AURA_ERR_CRC,
            ErrorKind::UnsupportedVersion => ffi::AURA_ERR_VERSION,
            ErrorKind::Schema => ffi::AURA_ERR_SCHEMA,
            ErrorKind::OutOfRange => ffi::AURA_ERR_OVERFLOW,
            ErrorKind::InstructionSet => ffi::AURA_ERR_ISA,
            ErrorKind::Plan => ffi::AURA_ERR_PLAN,
            ErrorKind::Other => -100,
        }
    }
}

/// An error from reading or writing an `.aura` file.
///
/// [`Error::kind`] gives the category, [`Error::code`] the C error code, [`Error::path`] the file the
/// error is about (when there is one) and [`std::error::Error::source`] the operating-system error behind
/// an I/O failure. `Display` prints a complete sentence, for example
/// `cannot open 'trades.aura': No such file or directory (os error 2)`.
#[derive(Debug, Clone)]
pub struct Error {
    kind: ErrorKind,
    code: i32,
    pub(crate) message: String,
    path: Option<PathBuf>,
    source: Option<Arc<io::Error>>,
}

impl Error {
    /// The error for a C return code, with the core's description of it.
    pub(crate) fn from_code(code: c_int) -> Self {
        let msg = unsafe {
            let p = ffi::aura_strerror(code);
            if p.is_null() {
                "aura error".to_string()
            } else {
                CStr::from_ptr(p).to_string_lossy().into_owned()
            }
        };
        Self {
            kind: ErrorKind::from_code(code),
            code,
            message: msg,
            path: None,
            source: None,
        }
    }

    /// An error of `kind` with a message.
    pub fn new(kind: ErrorKind, msg: impl Into<String>) -> Self {
        Self {
            kind,
            code: kind.code(),
            message: msg.into(),
            path: None,
            source: None,
        }
    }

    /// An [`ErrorKind::InvalidArgument`] error with a message.
    pub fn custom(msg: impl Into<String>) -> Self {
        Self::new(ErrorKind::InvalidArgument, msg)
    }

    pub(crate) fn schema(msg: impl Into<String>) -> Self {
        Self::new(ErrorKind::Schema, msg)
    }

    /// An I/O error about `path`; `what` says what was being done ("cannot open", ...).
    pub(crate) fn io(what: &str, path: &Path, err: io::Error) -> Self {
        Self {
            kind: ErrorKind::Io,
            code: ffi::AURA_ERR_IO,
            message: format!("{what} '{}': {err}", path.display()),
            path: Some(path.to_path_buf()),
            source: Some(Arc::new(err)),
        }
    }

    /// Prefix the message with `context` ("context: message").
    pub(crate) fn with_path(mut self, path: &Path) -> Self {
        self.path = Some(path.to_path_buf());
        self
    }

    pub(crate) fn context(mut self, context: impl fmt::Display) -> Self {
        self.message = format!("{context}: {}", self.message);
        self
    }

    /// Attach `path` and prefix the message with "`what` 'path'", unless the error already names a path.
    pub(crate) fn at(mut self, what: &str, path: &Path) -> Self {
        if self.path.is_none() {
            self.message = format!("{what} '{}': {}", path.display(), self.message);
            self.path = Some(path.to_path_buf());
        }
        self
    }

    /// The category of the error.
    pub fn kind(&self) -> ErrorKind {
        self.kind
    }

    /// The C error code (`AURA_ERR_*`, all negative). Errors raised by the Rust layer carry the code of
    /// their [`ErrorKind`]; [`ErrorKind::Other`] carries the unknown code or -100.
    pub fn code(&self) -> i32 {
        self.code
    }

    /// The description of the error: the same text that `Display` prints.
    pub fn message(&self) -> &str {
        &self.message
    }

    /// The file the error is about, when there is one.
    pub fn path(&self) -> Option<&Path> {
        self.path.as_deref()
    }
}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(&self.message)
    }
}

impl std::error::Error for Error {
    fn source(&self) -> Option<&(dyn std::error::Error + 'static)> {
        self.source
            .as_deref()
            .map(|e| e as &(dyn std::error::Error + 'static))
    }
}

/// `Result` with this crate's [`Error`].
pub type Result<T> = std::result::Result<T, Error>;

/// The error of a failed call with the core's own text of it (`aura_last_error`), else the code's text.
pub(crate) fn last(rc: c_int) -> Error {
    let mut e = Error::from_code(rc);
    let p = unsafe { ffi::aura_last_error() };
    if !p.is_null() {
        let text = unsafe { CStr::from_ptr(p) }.to_string_lossy();
        if !text.is_empty() {
            e.message = text.into_owned();
        }
    }
    e
}

/// `Ok` for `AURA_OK`, else [`last`].
pub(crate) fn check_last(rc: c_int) -> Result<()> {
    if rc == ffi::AURA_OK {
        Ok(())
    } else {
        Err(last(rc))
    }
}

pub(crate) fn check(rc: c_int) -> Result<()> {
    if rc == ffi::AURA_OK {
        Ok(())
    } else {
        Err(Error::from_code(rc))
    }
}
