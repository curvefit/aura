//! Metadata limits, block size limit, thread counts and block directory entries (other items of the
//! Rust report).

use aura::{
    Batch, Col, Column, ErrorKind, File, Schema, Writer, MAX_METADATA, MAX_METADATA_KEY,
    MAX_METADATA_VALUE,
};

fn small() -> Batch {
    Batch::new(vec![("ts", Column::Int64(vec![1, 2, 3]))]).unwrap()
}

fn schema() -> Schema {
    Schema::new([Col::timestamp("ts")]).unwrap()
}

#[test]
fn metadata_limits_have_clear_messages() {
    let mut w = Writer::create_memory(&schema()).unwrap();
    for i in 0..MAX_METADATA {
        w.set_metadata(&format!("k{i}"), b"v").unwrap();
    }
    let e = w.set_metadata("one-more", b"v").unwrap_err();
    assert_eq!(e.kind(), ErrorKind::InvalidArgument);
    assert!(
        e.to_string().contains("too many metadata entries (max 32)"),
        "{e}"
    );
    w.write_batch(&small()).unwrap();
    let f = File::from_bytes(w.finish_into_vec().unwrap()).unwrap();
    assert_eq!(f.metadata().len(), MAX_METADATA);

    let mut w = Writer::create_memory(&schema()).unwrap();
    let e = w
        .set_metadata(&"k".repeat(MAX_METADATA_KEY + 1), b"")
        .unwrap_err();
    assert!(e.to_string().contains("1 to 4096 bytes"), "{e}");
    assert!(w.set_metadata("", b"").is_err());
    assert!(w
        .set_metadata("a\0b", b"")
        .unwrap_err()
        .to_string()
        .contains("NUL"));
    let e = w
        .set_metadata("big", &vec![0u8; MAX_METADATA_VALUE + 1])
        .unwrap_err();
    assert!(e.to_string().contains("(max 67108864)"), "{e}");
    w.set_metadata(&"k".repeat(MAX_METADATA_KEY), &vec![7u8; 1000])
        .unwrap();
    w.write_batch(&small()).unwrap();
    let e = w.set_metadata("late", b"x").unwrap_err();
    assert!(
        e.to_string().contains("before the first write_batch"),
        "{e}"
    );
    let f = File::from_bytes(w.finish_into_vec().unwrap()).unwrap();
    assert_eq!(f.metadata()[&"k".repeat(MAX_METADATA_KEY)], vec![7u8; 1000]);
}

#[test]
fn block_size_limit() {
    let e = Writer::create_memory(&schema().with_block_size(1 << 25))
        .err()
        .unwrap();
    assert_eq!(e.kind(), ErrorKind::Schema);
    assert!(
        e.to_string().contains("block size 33554432 is too large"),
        "{e}"
    );
    // 0 means the default
    let mut w = Writer::create_memory(&schema().with_block_size(0)).unwrap();
    w.write_batch(&small()).unwrap();
    assert!(w.finish_into_vec().is_ok());
}

#[test]
fn thread_counts_and_block_info() {
    let n = 10_000i64;
    let b = Batch::new(vec![
        ("ts", Column::Int64((0..n).collect())),
        ("v", Column::Int64((0..n).map(|i| i % 17).collect())),
    ])
    .unwrap();
    let mut w = Writer::create_memory(&b.infer_schema().unwrap().with_block_size(1000)).unwrap();
    w.write_batch(&b).unwrap();
    let f = File::from_bytes(w.finish_into_vec().unwrap()).unwrap();
    let reference = f.query().threads(1).finish().unwrap();
    for t in [0usize, 2, 7, 64, 1000, usize::MAX] {
        assert_eq!(
            f.query().threads(t).finish().unwrap(),
            reference,
            "threads {t}"
        );
    }
    assert_eq!(f.num_blocks(), 10);
    let bi = f.block_info(3).unwrap();
    assert_eq!((bi.parent_rows, bi.first_parent_row), (1000, 3000));
    assert_eq!((bi.min_ts, bi.max_ts), (3000, 3999));
    assert!(f.block_info(10).is_none());
    assert!(f.block_info(usize::MAX).is_none());
    assert_eq!(
        f.time_range(),
        Some((aura::TimeValue::Int(0), aura::TimeValue::Int(n - 1)))
    );
}
