use std::ffi::CString;
use std::io;
use std::path::Path;

use crate::error::Error;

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
