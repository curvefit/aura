//! Block scanner: only requested columns are handed out, null masks and group counts are available
//! (finding 18 of the Rust report).

use aura::{Batch, Col, Column, File, Schema, Writer};

fn flat() -> (File, Vec<i64>, Vec<u8>) {
    let n = 1000usize;
    let v: Vec<i64> = (0..n as i64).map(|i| i * 7 - 300).collect();
    let nulls: Vec<u8> = (0..n).map(|i| (i % 4 == 1) as u8).collect();
    let schema = Schema::new([
        Col::timestamp("ts"),
        Col::int("v").nullable(),
        Col::float_raw("f"),
        Col::string("s"),
        Col::uuid("id"),
        Col::flag("flag"),
    ])
    .unwrap()
    .with_block_size(300);
    let b = Batch::new(vec![
        ("ts", Column::Int64((0..n as i64).collect())),
        ("v", Column::Int64(v.clone())),
        (
            "f",
            Column::raw_f64((0..n).map(|i| i as f64 / 3.0).collect()),
        ),
        (
            "s",
            Column::Str {
                ids: (0..n).map(|i| (i % 2) as i32).collect(),
                dict: vec!["even".into(), "odd".into()],
            },
        ),
        (
            "id",
            Column::Bytes16((0..n).map(|i| [i as u8; 16]).collect()),
        ),
        ("flag", Column::Bool((0..n).map(|i| i % 3 == 0).collect())),
    ])
    .unwrap()
    .with_nulls("v", nulls.clone())
    .unwrap();
    let mut w = Writer::create_memory(&schema).unwrap();
    w.write_batch(&b).unwrap();
    (
        File::from_bytes(w.finish_into_vec().unwrap()).unwrap(),
        v,
        nulls,
    )
}

#[test]
fn unrequested_columns_are_not_handed_out() {
    let (f, v, nulls) = flat();
    let mut sc = f.into_scanner().unwrap().with_columns(&["v"]).unwrap();
    let ts = sc.schema().column_index("ts").unwrap();
    let vi = sc.schema().column_index("v").unwrap();
    let (mut got_v, mut got_n) = (Vec::new(), Vec::new());
    let mut blocks = 0;
    while let Some(blk) = sc.next_block().unwrap() {
        assert_eq!(blk.block_index(), blocks);
        blocks += 1;
        assert!(blk.i64_slice(ts).is_none(), "ts was not requested");
        for s in 0..6 {
            if s != vi {
                assert!(blk.i64_slice(s).is_none() && blk.f64_slice(s).is_none());
                assert!(blk.u8_slice(s).is_none() && blk.str_ids(s).is_none());
                assert!(blk.bytes16_slice(s).is_none() && blk.nulls(s).is_none());
            }
        }
        assert!(blk.i64_slice(99).is_none());
        got_v.extend_from_slice(blk.i64_slice(vi).unwrap());
        got_n.extend_from_slice(blk.nulls(vi).unwrap());
    }
    assert_eq!(blocks, 4);
    assert_eq!(got_n, nulls);
    for (r, (&a, &b)) in v.iter().zip(&got_v).enumerate() {
        if nulls[r] == 0 {
            assert_eq!(a, b, "row {r}");
        }
    }
}

#[test]
fn every_kind_through_the_scanner() {
    let (f, _, _) = flat();
    let mut sc = f.into_scanner().unwrap();
    let s = sc.schema().clone();
    let idx = |n: &str| s.column_index(n).unwrap();
    let mut rows = 0usize;
    let dict: Vec<Vec<u8>> = sc
        .file()
        .str_dict(idx("s"))
        .unwrap()
        .iter()
        .map(|e| e.to_vec())
        .collect();
    while let Some(blk) = sc.next_block().unwrap() {
        let n = blk.parent_rows();
        let ts = blk.i64_slice(idx("ts")).unwrap();
        let fv = blk.f64_slice(idx("f")).unwrap();
        let ids = blk.str_ids(idx("s")).unwrap();
        let uu = blk.bytes16_slice(idx("id")).unwrap();
        let fl = blk.u8_slice(idx("flag")).unwrap();
        assert!(blk.i64_slice(idx("f")).is_none(), "floats come as f64");
        assert!(blk.nulls(idx("ts")).is_none(), "ts is not nullable");
        for k in 0..n {
            let r = rows + k;
            assert_eq!(ts[k], r as i64);
            assert_eq!(fv[k].to_bits(), (r as f64 / 3.0).to_bits());
            assert_eq!(
                dict[ids[k] as usize],
                if r % 2 == 0 {
                    b"even".to_vec()
                } else {
                    b"odd".to_vec()
                }
            );
            assert_eq!(uu[k], [r as u8; 16]);
            assert_eq!(fl[k], (r % 3 == 0) as u8);
        }
        rows += n;
    }
    assert_eq!(rows, 1000);
}

#[test]
fn group_counts_and_bad_projections() {
    let b = Batch::new_grouped(
        vec![
            ("ts", Column::Int64(vec![1, 2, 3])),
            ("is_snapshot", Column::Bool(vec![true, false, false])),
        ],
        vec![("bids", -1, vec![2, 0, 1]), ("asks", 1, vec![1, 1, 0])],
        vec![
            (
                "price",
                Column::Fixed64 {
                    values: vec![99, 98, 101, 100, 97],
                    scale: 0,
                },
            ),
            (
                "qty",
                Column::Fixed64 {
                    values: vec![1, 2, 3, 4, 5],
                    scale: 0,
                },
            ),
        ],
    )
    .unwrap();
    let mut w = Writer::create_memory(&Schema::book(0, 0).unwrap()).unwrap();
    w.write_batch(&b).unwrap();
    let f = File::from_bytes(w.finish_into_vec().unwrap()).unwrap();
    let mut sc = f.into_scanner().unwrap();
    let blk = sc.next_block().unwrap().unwrap();
    assert_eq!(blk.group_counts(0).unwrap(), &[2, 0, 1]);
    assert_eq!(blk.group_counts(1).unwrap(), &[1, 1, 0]);
    assert!(blk.group_counts(2).is_none());
    assert_eq!(blk.child_rows(), 5);
    assert_eq!(blk.i64_slice(3).unwrap(), &[1, 2, 3, 4, 5]);
    assert!(sc.next_block().unwrap().is_none());

    let (f, _, _) = flat();
    let e = f
        .into_scanner()
        .unwrap()
        .with_columns(&["v", "v"])
        .err()
        .unwrap();
    assert!(e.to_string().contains("requested more than once"), "{e}");
    let (f, _, _) = flat();
    let e = f
        .into_scanner()
        .unwrap()
        .with_columns(&["x"])
        .err()
        .unwrap();
    assert!(e.to_string().contains("unknown column 'x'"), "{e}");
}

#[test]
fn multithreaded_ring_scanner_wraparound_early_drop_and_crc_error() {
    let n = 4000usize;
    let schema = Schema::new([
        Col::timestamp("ts"),
        Col::int("v").nullable(),
        Col::price("px", 2),
        Col::flag("flag"),
    ])
    .unwrap()
    .with_block_size(160); // 25 blocks > SCAN_RING_CAP (8), exercising ring wrap-around & backpressure
    let nulls: Vec<u8> = (0..n).map(|i| (i % 7 == 3) as u8).collect();
    let b = Batch::new(vec![
        ("ts", Column::Int64((0..n as i64).collect())),
        (
            "v",
            Column::Int64((0..n as i64).map(|i| i * 13 - 99).collect()),
        ),
        (
            "px",
            Column::Fixed64 {
                values: (0..n as i64).map(|i| 10_000 + (i % 29) - 14).collect(),
                scale: 2,
            },
        ),
        (
            "flag",
            Column::Bool((0..n).map(|i| (i * 5) % 3 == 0).collect()),
        ),
    ])
    .unwrap()
    .with_nulls("v", nulls.clone())
    .unwrap();
    let mut w = Writer::create_memory(&schema).unwrap();
    w.write_batch(&b).unwrap();
    let raw = w.finish_into_vec().unwrap();

    for threads in [1usize, 2, 4, 8, 64] {
        let f = File::from_bytes(raw.clone()).unwrap();
        let mut sc = f.into_scanner().unwrap().threads(threads);
        let mut seen_blocks = 0usize;
        let mut seen_rows = 0usize;
        while let Some(blk) = sc.next_block().unwrap() {
            assert_eq!(blk.block_index(), seen_blocks);
            let m = blk.parent_rows();
            let ts = blk.i64_slice(0).unwrap();
            let v = blk.i64_slice(1).unwrap();
            let vn = blk.nulls(1).unwrap();
            let px = blk.i64_slice(2).unwrap();
            let fl = blk.u8_slice(3).unwrap();
            for k in 0..m {
                let r = seen_rows + k;
                assert_eq!(ts[k], r as i64);
                assert_eq!(vn[k], nulls[r]);
                if vn[k] == 0 {
                    assert_eq!(v[k], r as i64 * 13 - 99);
                }
                assert_eq!(px[k], 10_000 + (r as i64 % 29) - 14);
                assert_eq!(fl[k], ((r * 5) % 3 == 0) as u8);
            }
            seen_rows += m;
            seen_blocks += 1;
        }
        assert_eq!(seen_blocks, 25);
        assert_eq!(seen_rows, n);
    }

    // Early drop while background workers have prefetched blocks queued in the ring
    {
        let f = File::from_bytes(raw.clone()).unwrap();
        let mut sc = f.into_scanner().unwrap().threads(4);
        assert!(sc.next_block().unwrap().is_some());
        assert!(sc.next_block().unwrap().is_some());
    }

    // Corrupt block 11 surfaces cleanly at block 11 under multi-threaded prefetch
    let mut bad = raw;
    let bi = File::from_bytes(bad.clone())
        .unwrap()
        .block_info(11)
        .unwrap();
    bad[(bi.offset + bi.len / 2) as usize] ^= 0x55;
    let f = File::from_bytes(bad).unwrap();
    let mut sc = f.into_scanner().unwrap().threads(4).verify_crc(true);
    for expected in 0..11 {
        let blk = sc.next_block().unwrap().unwrap();
        assert_eq!(blk.block_index(), expected);
    }
    assert!(sc.next_block().is_err());
    // the error stays: a later call reports it again instead of waiting for a worker that has stopped
    assert!(sc.next_block().is_err());
}

#[test]
fn multithreaded_scan_with_text_filter_and_deep_book() {
    // Plain table with text filter across many blocks: workers evaluate the dictionary LUT concurrently
    let n_blocks = 12usize;
    let per_blk = 256usize;
    let n = n_blocks * per_blk;
    let dict: Vec<String> = (0..n_blocks).map(|b| format!("SYM_{b:02}")).collect();
    let ids: Vec<i32> = (0..n).map(|i| (i / per_blk) as i32).collect();
    let schema = Schema::new([
        Col::timestamp("ts"),
        Col::string("sym"),
        Col::int("v").nullable(),
    ])
    .unwrap()
    .with_block_size(per_blk as u32);
    let nulls: Vec<u8> = (0..n).map(|i| (i % 7 == 0) as u8).collect();
    let b = Batch::new(vec![
        ("ts", Column::Int64((0..n as i64).collect())),
        (
            "sym",
            Column::Str {
                ids,
                dict: dict.clone(),
            },
        ),
        ("v", Column::Int64((0..n as i64).map(|i| i * 5).collect())),
    ])
    .unwrap()
    .with_nulls("v", nulls)
    .unwrap();
    let mut w = Writer::create_memory(&schema).unwrap();
    w.write_batch(&b).unwrap();
    let raw = w.finish_into_vec().unwrap();

    for threads in [1usize, 3] {
        let f = File::from_bytes(raw.clone()).unwrap();
        let mut sc = f
            .into_scanner()
            .unwrap()
            .threads(threads)
            .filter("sym", ["SYM_04"]);
        let mut got = Vec::new();
        let mut blocks = 0usize;
        while let Some(blk) = sc.next_block().unwrap() {
            assert_eq!(blk.block_index(), 4);
            blocks += 1;
            got.extend_from_slice(blk.i64_slice(0).unwrap());
        }
        assert_eq!(blocks, 1);
        let want: Vec<i64> = ((4 * per_blk) as i64..(5 * per_blk) as i64).collect();
        assert_eq!(got, want);
    }

    // Grouped book with multiple blocks scanned on 1 and 3 threads
    let n_msgs = 200usize;
    let per_side = 32usize;
    let mut ts = Vec::with_capacity(n_msgs);
    let mut snap = Vec::with_capacity(n_msgs);
    let mut bc = Vec::with_capacity(n_msgs);
    let mut ac = Vec::with_capacity(n_msgs);
    let mut px = Vec::with_capacity(n_msgs * per_side * 2);
    let mut qty = Vec::with_capacity(n_msgs * per_side * 2);
    for m in 0..n_msgs {
        ts.push(1_000_000 + m as i64 * 10);
        snap.push(m % 40 == 0);
        bc.push(per_side as i64);
        ac.push(per_side as i64);
        for k in 0..per_side {
            px.push(10_000 - k as i64 - (m % 3) as i64);
            qty.push(100 + ((m + k) % 17) as i64);
        }
        for k in 0..per_side {
            px.push(10_001 + k as i64 + (m % 3) as i64);
            qty.push(200 + ((m + k) % 19) as i64);
        }
    }
    let b = Batch::new_grouped(
        vec![
            ("ts", Column::Int64(ts.clone())),
            ("is_snapshot", Column::Bool(snap)),
        ],
        vec![("bids", -1, bc), ("asks", 1, ac)],
        vec![
            (
                "price",
                Column::Fixed64 {
                    values: px.clone(),
                    scale: 2,
                },
            ),
            (
                "qty",
                Column::Fixed64 {
                    values: qty.clone(),
                    scale: 2,
                },
            ),
        ],
    )
    .unwrap();
    let schema = Schema::book(2, 2).unwrap().with_block_size(32);
    let mut w = Writer::create_memory(&schema).unwrap();
    w.write_batch(&b).unwrap();
    let book_raw = w.finish_into_vec().unwrap();
    for threads in [1usize, 3] {
        let f = File::from_bytes(book_raw.clone()).unwrap();
        let mut sc = f.into_scanner().unwrap().threads(threads);
        let mut got_px = Vec::new();
        let mut got_qty = Vec::new();
        let mut got_ts = Vec::new();
        while let Some(blk) = sc.next_block().unwrap() {
            got_ts.extend_from_slice(blk.i64_slice(0).unwrap());
            got_px.extend_from_slice(blk.i64_slice(2).unwrap());
            got_qty.extend_from_slice(blk.i64_slice(3).unwrap());
        }
        assert_eq!(got_ts, ts);
        assert_eq!(got_px, px);
        assert_eq!(got_qty, qty);
    }
}
