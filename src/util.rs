use std::ffi::CString;
use std::io;
use std::path::Path;

use crate::error::Error;
use crate::ffi;
use crate::schema::Schema;

/// `path` as a C string for the core's `fopen`/`open`: the path's bytes unchanged on unix (non-UTF-8
/// names included), the UTF-8 text elsewhere.
pub(crate) fn path_cstring(path: &Path) -> Result<CString, Error> {
    #[cfg(unix)]
    let bytes = {
        use std::os::unix::ffi::OsStrExt;
        path.as_os_str().as_bytes().to_vec()
    };
    #[cfg(not(unix))]
    let bytes = path
        .to_str()
        .ok_or_else(|| Error::custom(format!("path '{}' is not valid Unicode", path.display())))?
        .as_bytes()
        .to_vec();
    CString::new(bytes)
        .map_err(|_| Error::custom(format!("path '{}' contains a NUL byte", path.display())))
}

/// The error for a failed open of `path` by the C core: for `AURA_ERR_IO` the operating-system error
/// (found again by opening the file from Rust), otherwise the core's error with the path attached.
pub(crate) fn open_error(rc: i32, path: &Path) -> Error {
    if rc != ffi::AURA_ERR_IO {
        return Error::from_code(rc).at("cannot open", path);
    }
    let os = io::Error::last_os_error();
    match std::fs::File::open(path) {
        Err(e) => Error::io("cannot open", path, e),
        Ok(f) => match f.metadata() {
            Ok(m) if m.is_dir() => {
                Error::io("cannot open", path, io::Error::other("is a directory"))
            }
            Ok(m) if !m.is_file() => {
                Error::io("cannot open", path, io::Error::other("not a regular file"))
            }
            _ => Error::io("cannot read", path, os),
        },
    }
}

/// Reject a path that does not exist or is a directory with the operating system's reason, before the C
/// core maps it (a directory would otherwise be reported as corrupt data).
pub(crate) fn check_openable(path: &Path) -> Result<(), Error> {
    let m = std::fs::metadata(path).map_err(|e| Error::io("cannot open", path, e))?;
    if m.is_dir() {
        return Err(Error::io(
            "cannot open",
            path,
            io::Error::other("is a directory"),
        ));
    }
    Ok(())
}

/// Error for a requested column name that `schema` does not have.
pub(crate) fn unknown_column(schema: &Schema, name: &str) -> Error {
    Error::custom(format!(
        "unknown column '{name}' (the file has: {})",
        schema.column_names().join(", ")
    ))
}

/// `Vec` of `n` copies of `v`, or an out-of-memory error instead of an abort when the allocation fails.
pub(crate) fn try_vec<T: Clone>(n: usize, v: T) -> Result<Vec<T>, Error> {
    let mut out = Vec::new();
    out.try_reserve_exact(n).map_err(|_| {
        Error::new(
            crate::ErrorKind::OutOfMemory,
            format!("cannot allocate {n} values"),
        )
    })?;
    out.resize(n, v);
    Ok(out)
}
