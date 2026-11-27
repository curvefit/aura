//! Findings of the second round of newcomer testing: byte-string columns, extreme range bounds, null
//! times, in-memory writers, order books inferred from a batch, values a book cannot hold, column sizes.

use aura::{read, write_to_vec, Batch, Column, File, Schema, Writer};

fn book_batch(
    price: Vec<i64>,
    qty: Vec<i64>,
    bids: Vec<i64>,
    asks: Vec<i64>,
) -> aura::Result<Batch> {
    let n = bids.len() as i64;
    Batch::new_grouped(
        vec![
            ("ts", Column::Int64((0..n).map(|t| 1_000 + t).collect())),
            (
                "is_snapshot",
                Column::Bool((0..n).map(|t| t == 0).collect()),
            ),
        ],
        vec![("bids", -1, bids), ("asks", 1, asks)],
        vec![
            (
                "price",
                Column::Fixed64 {
                    values: price,
                    scale: 2,
                },
            ),
            (
                "qty",
                Column::Fixed64 {
                    values: qty,
                    scale: 0,
                },
            ),
        ],
    )
}

#[test]
fn binary_columns_round_trip_and_text_stays_text() {
    let bin: Vec<Vec<u8>> = vec![vec![0xff, 0x00, 0x80], vec![], b"plain".to_vec()];
    let batch = Batch::new(vec![
        ("ts", Column::Int64(vec![1, 2, 3, 4])),
        (
            "payload",
            Column::Binary {
                ids: vec![0, 1, 2, 0],
                dict: bin.clone(),
            },
        ),
        (
            "name",
            Column::Str {
                ids: vec![0, 0, 1, 1],
                dict: vec!["a".into(), "\u{e9}".into()],
            },
        ),
    ])
    .unwrap();
    let f = File::from_bytes(write_to_vec(&batch).unwrap()).unwrap();
    let got = f.query().finish().unwrap();
    let p = got.column("payload").unwrap();
    assert!(matches!(p, Column::Binary { .. }), "{p:?}");
    let rows: Vec<&[u8]> = (0..4).map(|r| p.bytes_at(r).unwrap()).collect();
    assert_eq!(rows, [&bin[0][..], &bin[1][..], &bin[2][..], &bin[0][..]]);
    let name = got.column("name").unwrap();
    assert!(matches!(name, Column::Str { .. }));
    assert_eq!(name.str_at(3), Some("\u{e9}"));
    assert_eq!(name.bytes_at(3), Some("\u{e9}".as_bytes()));
    // a binary column whose values all happen to be text reads as Str, with the same bytes
    let ascii = Batch::new(vec![(
        "b",
        Column::Binary {
            ids: vec![0],
            dict: vec![b"ok".to_vec()],
        },
    )])
    .unwrap();
    let got = File::from_bytes(write_to_vec(&ascii).unwrap())
        .unwrap()
        .query()
        .finish()
        .unwrap();
    assert_eq!(got.column("b").unwrap().bytes_at(0), Some(&b"ok"[..]));
}

#[test]
fn exclusive_bounds_at_the_ends_of_i64_select_nothing() {
    let ts = vec![i64::MIN, i64::MIN + 1, -5, 0, 5, i64::MAX - 1, i64::MAX];
    let batch = Batch::new(vec![
        ("ts", Column::Int64(ts.clone())),
        ("v", Column::Int64((0..7).collect())),
    ])
    .unwrap();
    let f = File::from_bytes(write_to_vec(&batch).unwrap()).unwrap();
    let rows = |b: aura::Batch| b.column("ts").unwrap().as_i64().unwrap().to_vec();
    use std::ops::Bound::*;
    assert!(rows(f.query().range(..i64::MIN).finish().unwrap()).is_empty());
    assert!(rows(f.query().range(i64::MIN..i64::MIN).finish().unwrap()).is_empty());
    assert!(rows(
        f.query()
            .range((Excluded(i64::MAX), Unbounded))
            .finish()
            .unwrap()
    )
    .is_empty());
    assert!(rows(
        f.query()
            .range((Excluded(i64::MAX), Included(i64::MAX)))
            .finish()
            .unwrap()
    )
    .is_empty());
    assert_eq!(
        rows(f.query().range(..=i64::MIN).finish().unwrap()),
        [i64::MIN]
    );
    assert_eq!(
        rows(
            f.query()
                .range((Excluded(i64::MAX - 1), Unbounded))
                .finish()
                .unwrap()
        ),
        [i64::MAX]
    );
    assert_eq!(rows(f.query().range(-5..5).finish().unwrap()), [-5, 0]);
}

#[test]
fn rows_with_a_null_time_are_never_in_a_range() {
    let schema = Schema::new([aura::Col::timestamp("ts").nullable(), aura::Col::int("v")]).unwrap();
    let batch = Batch::new(vec![
        ("ts", Column::Int64(vec![1, 2, 0, 4, 5])),
        ("v", Column::Int64(vec![10, 20, 30, 40, 50])),
    ])
    .unwrap()
    .with_nulls("ts", vec![0, 0, 1, 0, 0])
    .unwrap();
    let mut w = Writer::create_memory(&schema).unwrap();
    w.write_batch(&batch).unwrap();
    let f = File::from_bytes(w.finish_into_vec().unwrap()).unwrap();
    for range in [0..=5, 2..=4, i64::MIN..=i64::MAX] {
        let got = f.query().range(range.clone()).finish().unwrap();
        let v = got.column("v").unwrap().as_i64().unwrap().to_vec();
        assert!(!v.contains(&30), "{range:?}: {v:?}");
    }
    let all = f.query().finish().unwrap();
    assert_eq!(all.parent_rows(), 5);
}

#[test]
fn finish_on_an_in_memory_writer_is_an_error() {
    let schema = Schema::new([aura::Col::int("v")]).unwrap();
    let mut w = Writer::create_memory(&schema).unwrap();
    w.write_batch(&Batch::new(vec![("v", Column::Int64(vec![1, 2]))]).unwrap())
        .unwrap();
    let e = w.finish().unwrap_err();
    assert!(e.to_string().contains("finish_into_vec"), "{e}");
}

#[test]
fn a_book_shaped_batch_becomes_an_order_book() {
    // two messages, three levels: too small for the automatic planner to pick book predictors
    let batch = book_batch(
        vec![9_998, 10_002, 9_997],
        vec![10, 15, 20],
        vec![1, 1],
        vec![1, 0],
    )
    .unwrap();
    let f = File::from_bytes(write_to_vec(&batch).unwrap()).unwrap();
    assert!(f.schema().is_order_book());
    let book = f.query().depth(2).unwrap();
    assert_eq!(book.rows, 2);
    assert_eq!(&book.bid_px[2..4], &[99.98, 99.97]);
    assert_eq!(&book.bid_qty[2..4], &[10.0, 20.0]);
    assert_eq!(book.ask_px[2], 100.02);
    // the flat rows are unchanged
    let flat = f.query().finish().unwrap();
    assert_eq!(flat.column("qty").unwrap().as_i64().unwrap(), &[10, 15, 20]);
}

#[test]
fn an_order_book_refuses_values_its_depth_view_would_misread() {
    for (price, qty, what) in [
        (vec![i64::MIN, 10_002], vec![1, 1], "i64::MIN"),
        (vec![9_998, 10_002], vec![1, -5], "negative quantity"),
    ] {
        let batch = book_batch(price, qty, vec![1], vec![1]).unwrap();
        let mut w = Writer::create_memory(&Schema::book(2, 0).unwrap()).unwrap();
        let e = w.write_batch(&batch).unwrap_err();
        assert!(e.to_string().contains(what), "{e}");
    }
}

#[test]
fn column_bytes_add_up() {
    let n = 50_000;
    let batch = Batch::new(vec![
        ("ts", Column::Int64((0..n).map(|i| 1_000 + 3 * i).collect())),
        (
            "v",
            Column::Int64((0..n).map(|i| (i * 7919) % 1013).collect()),
        ),
        (
            "s",
            Column::Str {
                ids: (0..n).map(|i| (i % 3) as i32).collect(),
                dict: vec!["x".into(), "y".into(), "z".into()],
            },
        ),
    ])
    .unwrap();
    let bytes = write_to_vec(&batch).unwrap();
    let f = File::from_bytes(bytes.clone()).unwrap();
    let (cols, in_blocks) = f.column_bytes().unwrap();
    assert_eq!(cols.len(), 3);
    assert!(cols[1] > cols[0] && cols.iter().all(|&b| b > 0));
    assert!(cols.iter().sum::<u64>() + in_blocks < bytes.len() as u64);
    // and the same file reads back through the path API
    let p = std::env::temp_dir().join(format!("aura_second_round_{}.aura", std::process::id()));
    std::fs::write(&p, &bytes).unwrap();
    assert_eq!(read(&p).finish().unwrap().parent_rows(), n as usize);
    std::fs::remove_file(&p).ok();
}

#[test]
fn unreadable_bytes_say_why() {
    let batch = Batch::new(vec![("v", Column::Int64((0..1000).collect()))]).unwrap();
    let good = write_to_vec(&batch).unwrap();
    let cases: [(Vec<u8>, &str); 3] = [
        (Vec::new(), "empty"),
        (b"just some text, not a table".to_vec(), "not an Aura file"),
        (good[..good.len() / 2].to_vec(), "truncated"),
    ];
    for (bytes, want) in cases {
        let e = File::from_bytes(bytes).unwrap_err();
        assert!(e.to_string().contains(want), "{e}");
        assert_eq!(e.kind(), aura::ErrorKind::Corrupt);
    }
}

#[test]
fn strings_helper_builds_a_dictionary() {
    let c = Column::strings(["b", "a", "b", "", "a"]);
    match &c {
        Column::Str { ids, dict } => {
            assert_eq!(ids, &[0, 1, 0, 2, 1]);
            assert_eq!(dict, &["b", "a", ""]);
        }
        other => panic!("{other:?}"),
    }
    let batch = Batch::new(vec![("s", c)]).unwrap();
    let got = File::from_bytes(write_to_vec(&batch).unwrap())
        .unwrap()
        .query()
        .finish()
        .unwrap();
    let s = got.column("s").unwrap();
    assert_eq!(
        (0..5).map(|r| s.str_at(r).unwrap()).collect::<Vec<_>>(),
        ["b", "a", "b", "", "a"]
    );
}
