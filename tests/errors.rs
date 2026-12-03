//! Error kinds, messages, paths and OS error sources (findings 12 and 19 of the Rust report).

use std::error::Error as _;
use std::path::PathBuf;

use aura::{Batch, Col, Column, ErrorKind, File, Schema, Writer};

fn tmp_dir(tag: &str) -> PathBuf {
    let d = std::env::temp_dir().join(format!("aura-errors-{tag}-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&d);
    std::fs::create_dir_all(&d).unwrap();
    d
}

#[test]
fn missing_file_names_the_path_and_the_os_error() {
    let d = tmp_dir("missing");
    let p = d.join("nope.aura");
    let e = File::open(&p).unwrap_err();
    assert_eq!(e.kind(), ErrorKind::Io);
    assert_eq!(e.code(), aura::ffi::AURA_ERR_IO);
    assert_eq!(e.path(), Some(p.as_path()));
    let msg = e.to_string();
    assert!(msg.contains("nope.aura"), "{msg}");
    assert!(
        msg.contains("No such file or directory") || msg.contains("cannot find the file"),
        "{msg}"
    );
    let src = e.source().expect("OS error as source");
    let io = src.downcast_ref::<std::io::Error>().unwrap();
    assert_eq!(io.kind(), std::io::ErrorKind::NotFound);
    // usable as a boxed std error
    let boxed: Box<dyn std::error::Error + Send + Sync> = Box::new(e);
    assert!(boxed.to_string().contains("cannot open"));
    let _ = std::fs::remove_dir_all(&d);
}

#[test]
fn directory_and_non_aura_files() {
    let d = tmp_dir("dir");
    let e = File::open(&d).unwrap_err();
    assert_eq!(e.kind(), ErrorKind::Io);
    assert!(e.to_string().contains("is a directory"), "{e}");

    let txt = d.join("notes.txt");
    std::fs::write(&txt, b"this is not an aura file, just some text").unwrap();
    let e = File::open(&txt).unwrap_err();
    assert_eq!(e.kind(), ErrorKind::Corrupt);
    assert_eq!(e.path(), Some(txt.as_path()));
    assert!(e.to_string().contains("notes.txt"), "{e}");

    let empty = d.join("empty.aura");
    std::fs::write(&empty, b"").unwrap();
    assert_eq!(File::open(&empty).unwrap_err().kind(), ErrorKind::Corrupt);
    let _ = std::fs::remove_dir_all(&d);
}

#[test]
fn writer_in_missing_directory() {
    let d = tmp_dir("nodir");
    let p = d.join("no/such/dir/out.aura");
    let schema = Schema::new([Col::int("v")]).unwrap();
    let e = Writer::create(&p, &schema).err().unwrap();
    assert_eq!(e.kind(), ErrorKind::Io);
    let msg = e.to_string();
    assert!(
        msg.contains("No such file or directory")
            || msg.contains("cannot find the file")
            || msg.contains("cannot find the path"),
        "{msg}"
    );
    assert!(e.path().is_some());
    let _ = std::fs::remove_dir_all(&d);
}

#[test]
fn schema_limits_have_specific_messages() {
    let many: Vec<Col> = (0..1025).map(|i| Col::int(&format!("c{i}"))).collect();
    let e = Schema::new(many).unwrap_err();
    assert_eq!(e.kind(), ErrorKind::Schema);
    assert!(
        e.to_string().contains("too many columns: 1025 (max 1024)"),
        "{e}"
    );
    let max: Vec<Col> = (0..1024).map(|i| Col::int(&format!("c{i}"))).collect();
    assert_eq!(Schema::new(max).unwrap().num_columns(), 1024);

    let long = "x".repeat(64);
    let e = Schema::new([Col::int(&long)]).unwrap_err();
    assert!(e.to_string().contains("64 bytes long (max 63)"), "{e}");
    assert!(Schema::new([Col::int(&"x".repeat(63))]).is_ok());

    let e = Schema::new([Col::int("")]).unwrap_err();
    assert!(e.to_string().contains("name is empty"), "{e}");
    let e = Schema::new([Col::int("a"), Col::flag("a")]).unwrap_err();
    assert!(e.to_string().contains("duplicate column name 'a'"), "{e}");
    let e = Schema::new([Col::int("a\0b")]).unwrap_err();
    assert!(e.to_string().contains("NUL"), "{e}");
    let e = Schema::new([Col::price("p", 19)]).unwrap_err();
    assert!(
        e.to_string().contains("scale 19 is out of range (0..=18)"),
        "{e}"
    );
    let e = Schema::new([Col::float("f", 30)]).unwrap_err();
    assert!(e.to_string().contains("RAW_FLOAT_SCALE"), "{e}");
    assert!(Schema::new([Col::float_raw("f"), Col::price("p", 18)]).is_ok());
    let e = Schema::new(Vec::<Col>::new()).unwrap_err();
    assert!(e.to_string().contains("at least one column"), "{e}");

    let s = Schema::new([Col::int("v")]).unwrap();
    let groups: Vec<(String, i8)> = (0..9).map(|i| (format!("g{i}"), 0)).collect();
    let refs: Vec<(&str, i8)> = groups.iter().map(|(n, d)| (n.as_str(), *d)).collect();
    let e = s.clone().with_groups(&refs).unwrap_err();
    assert!(
        e.to_string().contains("too many child groups: 9 (max 8)"),
        "{e}"
    );
    let e = s.clone().with_groups(&[("a", 1), ("a", -1)]).unwrap_err();
    assert!(e.to_string().contains("duplicate group name"), "{e}");
    let e = s.with_groups(&[("a", 2)]).unwrap_err();
    assert!(e.to_string().contains("direction"), "{e}");

    let b = Batch::new(Vec::<(&str, Column)>::new()).unwrap();
    assert!(b
        .infer_schema()
        .unwrap_err()
        .to_string()
        .contains("at least one column"));
}

#[test]
fn duplicate_and_unknown_projection() {
    let b = Batch::new(vec![
        ("ts", Column::Int64(vec![1, 2, 3])),
        ("v", Column::Int64(vec![4, 5, 6])),
    ])
    .unwrap();
    let f = File::from_bytes(aura::write_to_vec(&b).unwrap()).unwrap();
    let e = f.query().columns(&["v", "v"]).finish().unwrap_err();
    assert_eq!(e.kind(), ErrorKind::InvalidArgument);
    assert!(e.to_string().contains("lists the name 'v' twice"), "{e}");
    let e = f.query().columns(&["w"]).finish().unwrap_err();
    assert!(
        e.to_string()
            .contains("no column named 'w'; available: ['ts', 'v']"),
        "{e}"
    );
}

#[cfg(unix)]
#[test]
fn only_regular_files_open_and_short_files_are_truncated() {
    let d = tmp_dir("regular");
    // a FIFO would block a plain open() until a writer appears
    let fifo = d.join("pipe.aura");
    let ok = std::process::Command::new("mkfifo")
        .arg(&fifo)
        .status()
        .unwrap()
        .success();
    assert!(ok, "mkfifo");
    for p in [fifo.as_path(), std::path::Path::new("/dev/null")] {
        let e = File::open(p).unwrap_err();
        assert_eq!(e.kind(), ErrorKind::Io);
        assert!(e.to_string().contains("not a regular file"), "{e}");
    }
    // prefix magic but shorter than prefix + trailer
    let short = d.join("short.aura");
    std::fs::write(&short, b"AURA\x0b\x00\x01\x00 and then it ends").unwrap();
    let e = File::open(&short).unwrap_err();
    assert_eq!(e.kind(), ErrorKind::Corrupt);
    assert!(e.to_string().contains("truncated"), "{e}");
}
