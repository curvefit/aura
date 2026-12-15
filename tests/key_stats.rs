//! Integration tests for Format 1.2 (v13) per-block key statistics (`WriteOptions::key`, `Col::key_stats`).

use aura::{Batch, Col, Column, ErrorKind, File, Schema, WriteOptions, Writer};

fn corrupt_block_byte(bytes: &[u8], block: usize) -> Vec<u8> {
    let f = File::from_bytes(bytes.to_vec()).unwrap();
    let bi = f.block_info(block).unwrap();
    let mut out = bytes.to_vec();
    let pos = bi.offset as usize + (bi.len as usize) / 2;
    out[pos] ^= 0xFF;
    out
}

#[test]
fn key_stats_prunes_corrupted_blocks_text_and_int() {
    let n_syms = 64usize;
    let per_sym = 32usize;
    let n = n_syms * per_sym;
    let ts: Vec<i64> = (0..n as i64).map(|i| i * 1_000_000).collect();
    let syms: Vec<String> = (0..n).map(|i| format!("SYM_{:03}", i / per_sym)).collect();
    let sym_ids: Vec<i64> = (0..n).map(|i| (i / per_sym) as i64).collect();
    let vals: Vec<f64> = (0..n).map(|i| i as f64 * 0.5).collect();

    let batch = Batch::new(vec![
        ("ts", Column::Int64(ts)),
        ("sym", Column::strings(syms.iter().map(|s| s.as_str()))),
        ("sym_id", Column::Int64(sym_ids)),
        ("val", Column::raw_f64(vals)),
    ])
    .unwrap();

    let opts_key = WriteOptions::new().block_size(256).key("sym").key("sym_id");
    let opts_plain = WriteOptions::new().block_size(256);

    let with_key = aura::write_to_vec_with(&batch, &opts_key).unwrap();
    let without_key = aura::write_to_vec_with(&batch, &opts_plain).unwrap();

    assert_eq!(with_key[4], 13);
    assert_eq!(without_key[4], 11);

    let f_key = File::from_bytes(with_key.clone()).unwrap();
    assert_eq!(f_key.schema().key_columns(), vec!["sym", "sym_id"]);
    assert_eq!(f_key.num_blocks(), 8);

    let bad_key = corrupt_block_byte(&with_key, 0);
    let bad_plain = corrupt_block_byte(&without_key, 0);

    // Without key stats, block 0's CRC error fails the query even though SYM_042 is in block 5
    let err = File::from_bytes(bad_plain)
        .unwrap()
        .query()
        .filter("sym", ["SYM_042"])
        .verify_crc(true)
        .finish()
        .unwrap_err();
    assert_eq!(err.kind(), ErrorKind::Checksum);

    // With key stats, block 0 is skipped before CRC verification for both query() and scan()!
    let fk = File::from_bytes(bad_key.clone()).unwrap();
    for pred_col in ["sym", "sym_id"] {
        let res = if pred_col == "sym" {
            fk.query()
                .filter("sym", ["SYM_042"])
                .verify_crc(true)
                .threads(1)
                .finish()
                .unwrap()
        } else {
            fk.query()
                .filter("sym_id", [42i64])
                .verify_crc(true)
                .threads(2)
                .finish()
                .unwrap()
        };
        assert_eq!(res.parent_rows(), per_sym);
        let got_ids = res.column("sym_id").unwrap().as_i64().unwrap();
        assert!(got_ids.iter().all(|&x| x == 42));

        let mut sc = if pred_col == "sym" {
            File::from_bytes(bad_key.clone())
                .unwrap()
                .into_scanner()
                .unwrap()
                .filter("sym", ["SYM_042"])
                .verify_crc(true)
                .threads(1)
        } else {
            File::from_bytes(bad_key.clone())
                .unwrap()
                .into_scanner()
                .unwrap()
                .filter("sym_id", [42i64])
                .verify_crc(true)
                .threads(2)
        };
        let mut scanned_rows = 0usize;
        let mut scanned_blocks = 0usize;
        while let Some(b) = sc.next_block().unwrap() {
            scanned_rows += b.parent_rows();
            scanned_blocks += 1;
        }
        assert_eq!(scanned_blocks, 1);
        assert_eq!(scanned_rows, per_sym);
    }

    // Querying a key inside corrupted block 0 fails with CRC error
    let err0 = fk
        .query()
        .filter("sym", ["SYM_000"])
        .verify_crc(true)
        .finish()
        .unwrap_err();
    assert_eq!(err0.kind(), ErrorKind::Checksum);
}

#[test]
fn key_stats_explicit_schema_col_modifier_and_nulls() {
    let schema = Schema::new([
        Col::timestamp("ts"),
        Col::string("sym").nullable().key_stats(),
        Col::int("kid").key_stats(),
    ])
    .unwrap()
    .with_block_size(32);

    let mut w = Writer::create_memory(&schema).unwrap();
    // Block 0: "AAA" + nulls, kid = 10
    // Block 1: 40 distinct strings (>32 -> range mode) across two batches, kid = 20..59
    let b0 = Batch::new(vec![
        ("ts", Column::Int64((0..32).collect())),
        ("sym", Column::strings(std::iter::repeat_n("AAA", 32))),
        ("kid", Column::Int64(vec![10; 32])),
    ])
    .unwrap()
    .with_nulls("sym", (0..32).map(|i| u8::from(i % 4 == 0)).collect())
    .unwrap();
    w.write_batch(&b0).unwrap();

    let s1: Vec<String> = (0..64).map(|i| format!("K{:02}", i % 40)).collect();
    let b1 = Batch::new(vec![
        ("ts", Column::Int64((32..96).collect())),
        ("sym", Column::strings(s1.iter().map(|s| s.as_str()))),
        (
            "kid",
            Column::Int64((0..64).map(|i| 20 + (i % 40) as i64).collect()),
        ),
    ])
    .unwrap()
    .with_nulls("sym", vec![0u8; 64])
    .unwrap();
    w.write_batch(&b1).unwrap();

    let bytes = w.finish_into_vec().unwrap();
    assert_eq!(bytes[4], 13);

    // Corrupt blocks 1 & 2, verify null query (only block 0 has nulls!) succeeds!
    let bad = corrupt_block_byte(&corrupt_block_byte(&bytes, 1), 2);
    let f = File::from_bytes(bad).unwrap();
    let got = f
        .query()
        .filter("sym", [aura::FilterValue::Null])
        .verify_crc(true)
        .finish()
        .unwrap();
    assert_eq!(got.parent_rows(), 8);
}
