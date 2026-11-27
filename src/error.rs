use std::ffi::CStr;
use std::fmt;
use std::os::raw::c_int;

use crate::ffi;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Error {
    code: i32,
    pub(crate) message: String,
}

impl Error {
    pub(crate) fn from_code(code: c_int) -> Self {
        let msg = unsafe {
            let p = ffi::aura_strerror(code);
            if p.is_null() {
                "aura error".to_string()
            } else {
                CStr::from_ptr(p).to_string_lossy().into_owned()
            }
        };
        Self { code, message: msg }
    }

    pub fn custom(msg: impl Into<String>) -> Self {
        Self {
            code: -100,
            message: msg.into(),
        }
    }

    /// The C error code (`ffi::AURA_ERR_*`), or -100 for errors raised by the Rust layer.
    pub fn code(&self) -> i32 {
        self.code
    }
}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "{} (code {})", self.message, self.code)
    }
}

impl std::error::Error for Error {}

pub type Result<T> = std::result::Result<T, Error>;

pub(crate) fn check(rc: c_int) -> Result<()> {
    if rc == ffi::AURA_OK {
        Ok(())
    } else {
        Err(Error::from_code(rc))
    }
}
