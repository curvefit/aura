//! Paths reach the core byte for byte (finding 16 of the Rust report).

#![cfg(unix)]

use std::ffi::OsStr;
use std::os::unix::ffi::OsStrExt;
use std::path::PathBuf;

use aura::{Batch, Column, File};

#[test]
fn non_utf8_file_name_is_used_as_given() {
    let dir = std::env::temp_dir().join(format!("aura-paths-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    let name = OsStr::from_bytes(b"trades_\xff\xfe.aura");
    let path: PathBuf = dir.join(name);

    let b = Batch::new(vec![("ts", Column::Int64(vec![1, 2, 3]))]).unwrap();
    let entries = |dir: &PathBuf| -> Vec<_> {
        std::fs::read_dir(dir)
            .unwrap()
            .map(|e| e.unwrap().file_name())
            .collect()
    };

    // Some file systems (APFS on macOS) accept only UTF-8 names. There the core must fail with the
    // OS error (its text: the core's message carries strerror, without Rust's "(os error N)") and write
    // nothing, not create the file under another spelling.
    if let Err(refused) = std::fs::write(&path, b"") {
        let e = aura::write(&path, &b).unwrap_err();
        let why = refused.to_string();
        let why = why.split(" (os error").next().unwrap();
        assert!(e.to_string().contains(why), "{e} / {refused}");
        assert!(entries(&dir).is_empty());
    } else {
        std::fs::remove_file(&path).unwrap();
        aura::write(&path, &b).unwrap();

        // exactly one file, with exactly the requested name (no U+FFFD substitution)
        assert_eq!(entries(&dir), vec![name.to_os_string()]);
        assert_eq!(File::open(&path).unwrap().parent_rows(), 3);
        assert_eq!(aura::read(&path).finish().unwrap().parent_rows(), 3);

        // the lossy spelling of the name does not exist
        let lossy = dir.join(name.to_string_lossy().as_ref());
        assert!(File::open(&lossy).is_err());
    }

    // a NUL in a path is an error, not a truncated path
    let e = File::open(OsStr::from_bytes(b"a\0b.aura")).unwrap_err();
    assert!(e.to_string().contains("NUL"), "{e}");
    let _ = std::fs::remove_dir_all(&dir);
}
