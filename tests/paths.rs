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
    aura::write(&path, &b).unwrap();

    // exactly one file, with exactly the requested name (no U+FFFD substitution)
    let entries: Vec<_> = std::fs::read_dir(&dir)
        .unwrap()
        .map(|e| e.unwrap().file_name())
        .collect();
    assert_eq!(entries, vec![name.to_os_string()]);
    assert_eq!(File::open(&path).unwrap().parent_rows(), 3);
    assert_eq!(aura::read(&path).finish().unwrap().parent_rows(), 3);

    // the lossy spelling of the name does not exist
    let lossy = dir.join(name.to_string_lossy().as_ref());
    assert!(File::open(&lossy).is_err());

    // a NUL in a path is an error, not a truncated path
    let e = File::open(OsStr::from_bytes(b"a\0b.aura")).unwrap_err();
    assert!(e.to_string().contains("NUL"), "{e}");
    let _ = std::fs::remove_dir_all(&dir);
}
