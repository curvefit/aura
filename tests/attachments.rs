//! Optional named attachments (docs/SPEC.md 3.8): Rust Writer/File API, CLI verify/info, and hostile checks.

use aura::{AttachmentCodec, Batch, Column, ErrorKind, File, WriteOptions, Writer};

fn sample_batch() -> Batch {
    Batch::new(vec![
        (
            "ts",
            Column::Int64((0..128).map(|i| 1_700_000_000_000 + i * 10).collect()),
        ),
        (
            "px",
            Column::Fixed64 {
                values: (0..128).map(|i| 10_000 + (i % 7)).collect(),
                scale: 2,
            },
        ),
    ])
    .unwrap()
}

#[test]
fn attachment_roundtrip_and_post_batch_streaming() {
    let big: Vec<u8> = b"{\"kind\":\"csv\",\"sep\":\",\"}\n".repeat(3000);
    let mut w = Writer::open_memory(&WriteOptions::default()).unwrap();
    w.add_attachment("before", AttachmentCodec::Raw, b"hello")
        .unwrap();
    w.write_batch(&sample_batch()).unwrap();
    w.add_attachment("source.revert", AttachmentCodec::Rans, &big)
        .unwrap();
    w.add_attachment("empty", AttachmentCodec::Auto, b"")
        .unwrap();
    let bytes = w.finish_into_vec().unwrap();

    let f = File::from_bytes(bytes).unwrap();
    assert_eq!(f.parent_rows(), 128);
    let atts = f.attachments();
    assert_eq!(atts.len(), 3);
    assert_eq!(atts[0].name, "before");
    assert_eq!(atts[0].codec, 0);
    assert_eq!(atts[1].name, "source.revert");
    assert_eq!(atts[1].codec, 1);
    assert!(atts[1].stored_len < big.len() as u64 / 2);
    assert_eq!(atts[2].name, "empty");
    assert_eq!(atts[2].raw_len, 0);

    assert_eq!(f.read_attachment("before").unwrap(), b"hello");
    assert_eq!(f.read_attachment("source.revert").unwrap(), big);
    assert_eq!(f.read_attachment("empty").unwrap(), b"");
    assert!(f.attachment_info("nope").unwrap().is_none());
    assert_eq!(
        f.read_attachment("nope").unwrap_err().code(),
        aura::ffi::AURA_ERR_NOT_FOUND
    );
}

#[test]
fn write_options_attachment_and_crc_check() {
    let payload = b"provenance-payload-1234567890".repeat(20);
    let opts = WriteOptions::default().attachment("prov", AttachmentCodec::Raw, payload.clone());
    let mut bytes = aura::write_to_vec_with(&sample_batch(), &opts).unwrap();
    let f = File::from_bytes(bytes.clone()).unwrap();
    let info = f.attachment_info("prov").unwrap().unwrap();
    assert_eq!(
        f.attachment_stored("prov", true).unwrap(),
        payload.as_slice()
    );

    // Corrupt a payload byte: table read still passes, attachment CRC verification fails.
    bytes[info.offset as usize] ^= 0x55;
    let f2 = File::from_bytes(bytes).unwrap();
    assert_eq!(f2.query().finish().unwrap().parent_rows(), 128);
    assert_eq!(
        f2.read_attachment("prov").unwrap_err().kind(),
        ErrorKind::Checksum
    );
}

/// A value replaced after the rows are written: the file is the one that had it from the start, whether the header was
/// written already (many blocks) or not (few rows), in memory and on disk
#[test]
fn metadata_replaced_at_the_end_gives_the_same_file() {
    let batch = |from: i64, n: i64| {
        Batch::new(vec![
            ("ts", Column::Int64((from..from + n).collect())),
            (
                "s",
                Column::strings((from..from + n).map(|i| format!("t{}", i % 9))),
            ),
        ])
        .unwrap()
    };
    let write = |w: &mut Writer, rows: i64, first: &[u8]| {
        w.set_metadata("before", b"1").unwrap();
        w.set_metadata("hash", first).unwrap();
        w.set_metadata("after", b"").unwrap();
        w.write_batch(&batch(0, rows)).unwrap();
        w.write_batch(&batch(rows, 5)).unwrap();
    };
    let opts = WriteOptions::default().block_size(1000);
    let dir = std::env::temp_dir().join(format!("aura-update-meta-{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    for rows in [10, 5000] {
        let mut want = Writer::open_memory(&opts).unwrap();
        write(&mut want, rows, b"the hash");
        let want = want.finish_into_vec().unwrap();

        let mut w = Writer::open_memory(&opts).unwrap();
        write(&mut w, rows, b"00000000");
        w.update_metadata("hash", b"first tr").unwrap();
        w.update_metadata("hash", b"the hash").unwrap();
        w.update_metadata("after", b"").unwrap();
        for (key, value) in [("hash", &b"short"[..]), ("none", b"the hash"), ("", b"")] {
            let e = w.update_metadata(key, value).unwrap_err().to_string();
            assert!(e.contains("no metadata entry"), "{e}");
        }
        assert!(
            w.finish_into_vec().unwrap() == want,
            "{rows} rows in memory"
        );

        let path = dir.join("f.aura");
        let mut w = Writer::open(&path, &opts).unwrap();
        write(&mut w, rows, b"00000000");
        w.update_metadata("hash", b"the hash").unwrap();
        w.finish().unwrap();
        assert!(std::fs::read(&path).unwrap() == want, "{rows} rows on disk");
        assert_eq!(File::open(&path).unwrap().metadata()["hash"], b"the hash");
    }
    let mut w = Writer::open_memory(&opts).unwrap();
    w.set_metadata("hash", b"00").unwrap();
    w.update_metadata("hash", b"ab").unwrap(); // before the first batch
    w.write_batch(&batch(0, 1)).unwrap();
    let file = File::from_bytes(w.finish_into_vec().unwrap()).unwrap();
    assert_eq!(file.metadata()["hash"], b"ab");
    std::fs::remove_dir_all(&dir).unwrap();
}
