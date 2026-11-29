//! `Writer::write_batch` matches batch columns to the schema by name and checks every column before
//! anything reaches the C core (findings 1, 2, 6, 7 and 17 of the Rust report).

use aura::{Axis, Batch, Col, Column, ErrorKind, File, Schema, Writer};

fn ts_v_schema() -> Schema {
    Schema::new([Col::timestamp("ts"), Col::int("v")]).unwrap()
}

fn roundtrip(schema: &Schema, batches: &[Batch]) -> Batch {
    let mut w = Writer::create_memory(schema).unwrap();
    for b in batches {
        w.write_batch(b).unwrap();
    }
    File::from_bytes(w.finish_into_vec().unwrap())
        .unwrap()
        .query()
        .finish()
        .unwrap()
}

fn write_err(schema: &Schema, b: &Batch) -> aura::Error {
    let mut w = Writer::create_memory(schema).unwrap();
    w.write_batch(b).unwrap_err()
}

#[test]
fn columns_are_matched_by_name_not_position() {
    // F17: columns in a different order than the schema
    let b = Batch::new(vec![
        ("v", Column::Int64(vec![7, 8, 9])),
        ("ts", Column::Int64(vec![1000, 1001, 1002])),
    ])
    .unwrap();
    let got = roundtrip(&ts_v_schema(), &[b]);
    assert_eq!(
        got.column("ts").unwrap().as_i64().unwrap(),
        &[1000, 1001, 1002]
    );
    assert_eq!(got.column("v").unwrap().as_i64().unwrap(), &[7, 8, 9]);
    assert_eq!(got.column_names(), ["ts", "v"]);
}

#[test]
fn wrong_missing_and_extra_names_are_errors() {
    let s = ts_v_schema();
    let wrong = Batch::new(vec![
        ("time", Column::Int64(vec![1])),
        ("v", Column::Int64(vec![1])),
    ])
    .unwrap();
    let e = write_err(&s, &wrong);
    assert_eq!(e.kind(), ErrorKind::InvalidArgument);
    assert!(
        e.to_string()
            .contains("batch column 'time' is not in the schema"),
        "{e}"
    );

    let missing = Batch::new(vec![("ts", Column::Int64(vec![1, 2]))]).unwrap();
    let e = write_err(&s, &missing);
    assert!(e.to_string().contains("missing schema column 'v'"), "{e}");

    let mut extra = Batch::new(vec![
        ("ts", Column::Int64(vec![1])),
        ("v", Column::Int64(vec![1])),
    ])
    .unwrap();
    extra
        .push_column("w", Axis::Parent, Column::Int64(vec![1]), None)
        .unwrap();
    assert!(write_err(&s, &extra)
        .to_string()
        .contains("'w' is not in the schema"));

    // duplicate names cannot be put into a batch at all
    let e = Batch::new(vec![
        ("v", Column::Int64(vec![1])),
        ("v", Column::Int64(vec![2])),
    ])
    .unwrap_err();
    assert!(e.to_string().contains("duplicate column name 'v'"), "{e}");
}

#[test]
fn kind_scale_and_length_are_checked() {
    // F7: a Bool given to an Int64 column (C would read 8 bytes per row from a 1-byte buffer)
    let s = ts_v_schema();
    let n = 100_000;
    let b = Batch::new(vec![
        ("ts", Column::Int64((0..n).collect())),
        ("v", Column::Bool(vec![true; n as usize])),
    ])
    .unwrap();
    let e = write_err(&s, &b);
    assert!(
        e.to_string()
            .contains("column 'v': the schema expects Column::Int64, the batch has Column::Bool"),
        "{e}"
    );

    // Int64 into a Bytes16 column
    let s16 = Schema::new([Col::timestamp("ts"), Col::uuid("id")]).unwrap();
    let b = Batch::new(vec![
        ("ts", Column::Int64(vec![1, 2])),
        ("id", Column::Int64(vec![3, 4])),
    ])
    .unwrap();
    assert!(write_err(&s16, &b)
        .to_string()
        .contains("expects Column::Bytes16"));

    // scale must match
    let sp = Schema::new([Col::timestamp("ts"), Col::price("px", 2)]).unwrap();
    let b = Batch::new(vec![
        ("ts", Column::Int64(vec![1])),
        (
            "px",
            Column::Fixed64 {
                values: vec![100],
                scale: 4,
            },
        ),
    ])
    .unwrap();
    let e = write_err(&sp, &b);
    assert!(
        e.to_string()
            .contains("expects Column::Fixed64 with scale 2"),
        "{e}"
    );
    let b = Batch::new(vec![
        ("ts", Column::Int64(vec![1])),
        ("px", Column::Int64(vec![100])),
    ])
    .unwrap();
    assert!(write_err(&sp, &b).to_string().contains("with scale 2"));

    // columns of different lengths cannot form a batch
    let e = Batch::new(vec![
        ("ts", Column::Int64(vec![1, 2, 3])),
        ("v", Column::Int64(vec![1])),
    ])
    .unwrap_err();
    assert!(e.to_string().contains("has 1 rows"), "{e}");
    let mut b = Batch::new(vec![("ts", Column::Int64(vec![1, 2, 3]))]).unwrap();
    assert!(b
        .push_column("v", Axis::Parent, Column::Int64(vec![1; 1000]), None)
        .is_err());
}

#[test]
fn null_masks_are_checked() {
    let s = ts_v_schema();
    // mask on a column that is not nullable
    let b = Batch::new(vec![
        ("ts", Column::Int64(vec![1, 2, 3])),
        ("v", Column::Int64(vec![1, 2, 3])),
    ])
    .unwrap()
    .with_nulls("v", vec![0, 1, 0])
    .unwrap();
    let e = write_err(&s, &b);
    assert!(
        e.to_string()
            .contains("has a null mask but is not nullable"),
        "{e}"
    );

    // mask shorter than the column
    let b = Batch::new(vec![
        ("ts", Column::Int64((0..1000).collect())),
        ("v", Column::Int64(vec![1; 1000])),
    ])
    .unwrap();
    let e = b.with_nulls("v", vec![0, 1, 0]).unwrap_err();
    assert!(
        e.to_string()
            .contains("has 3 entries, the column has 1000 rows"),
        "{e}"
    );

    // a correct nullable column round-trips
    let sn = Schema::new([Col::timestamp("ts"), Col::int("v").nullable()]).unwrap();
    let b = Batch::new(vec![
        ("ts", Column::Int64((0..10).collect())),
        ("v", Column::Int64((0..10).collect())),
    ])
    .unwrap()
    .with_nulls("v", (0..10).map(|i| (i % 3 == 0) as u8).collect())
    .unwrap();
    let got = roundtrip(&sn, &[b]);
    let nulls = got.nulls("v").unwrap();
    assert_eq!(nulls, &[1, 0, 0, 1, 0, 0, 1, 0, 0, 1]);
    assert!(got.get("v").unwrap().is_null(3));
}

#[test]
fn group_counts_are_checked() {
    // F13: negative counts are rejected when the batch is built
    let e = Batch::new_grouped(
        vec![("ts", Column::Int64(vec![1, 2]))],
        vec![("bids", -1, vec![2, -1]), ("asks", 1, vec![0, 1])],
        vec![(
            "price",
            Column::Fixed64 {
                values: vec![1, 2],
                scale: 2,
            },
        )],
    )
    .unwrap_err();
    assert!(e.to_string().contains("negative count -1"), "{e}");

    // counts vector of the wrong length
    let e = Batch::new_grouped(
        vec![("ts", Column::Int64(vec![1, 2]))],
        vec![("bids", -1, vec![1])],
        Vec::<(&str, Column)>::new(),
    )
    .unwrap_err();
    assert!(
        e.to_string()
            .contains("has 1 counts, the batch has 2 parent rows"),
        "{e}"
    );

    // child column length must equal the sum of counts
    let e = Batch::new_grouped(
        vec![("ts", Column::Int64(vec![1, 2]))],
        vec![("bids", -1, vec![1, 1])],
        vec![("qty", Column::Int64(vec![1, 2, 3]))],
    )
    .unwrap_err();
    assert!(e.to_string().contains("group counts add up to 2"), "{e}");

    // groups must match the schema's
    let book = Schema::book(2, 0).unwrap();
    let b = Batch::new_grouped(
        vec![
            ("ts", Column::Int64(vec![1])),
            ("is_snapshot", Column::Bool(vec![true])),
        ],
        vec![("asks", 1, vec![1]), ("bids", -1, vec![1])],
        vec![
            (
                "price",
                Column::Fixed64 {
                    values: vec![101, 99],
                    scale: 2,
                },
            ),
            (
                "qty",
                Column::Fixed64 {
                    values: vec![1, 1],
                    scale: 0,
                },
            ),
        ],
    )
    .unwrap();
    let e = write_err(&book, &b);
    assert!(
        e.to_string()
            .contains("do not match the schema groups [bids, asks]"),
        "{e}"
    );

    // a flat batch cannot be written to a book schema
    let flat = Batch::new(vec![
        ("ts", Column::Int64(vec![1])),
        ("is_snapshot", Column::Bool(vec![true])),
    ])
    .unwrap();
    assert!(write_err(&book, &flat)
        .to_string()
        .contains("missing schema column"));

    // a parent column given on the child axis
    let mut b = Batch::new_grouped(
        vec![("ts", Column::Int64(vec![1]))],
        vec![("bids", -1, vec![1]), ("asks", 1, vec![0])],
        vec![
            (
                "price",
                Column::Fixed64 {
                    values: vec![99],
                    scale: 2,
                },
            ),
            (
                "qty",
                Column::Fixed64 {
                    values: vec![1],
                    scale: 0,
                },
            ),
        ],
    )
    .unwrap();
    b.push_column("is_snapshot", Axis::Child, Column::Bool(vec![true]), None)
        .unwrap();
    let e = write_err(&book, &b);
    assert!(
        e.to_string()
            .contains("'is_snapshot' is a parent column in the schema but a child column"),
        "{e}"
    );
}

#[test]
fn rejected_batch_writes_nothing() {
    let s = Schema::new([Col::timestamp("ts"), Col::string("sym")]).unwrap();
    let mut w = Writer::create_memory(&s).unwrap();
    let bad = Batch::new(vec![
        ("ts", Column::Int64(vec![1, 2])),
        (
            "sym",
            Column::Str {
                ids: vec![0, 5],
                dict: vec!["never".into()],
            },
        ),
    ])
    .unwrap();
    let e = w.write_batch(&bad).unwrap_err();
    assert!(
        e.to_string().contains(
            "column 'sym' row 1: string id 5 is outside the batch dictionary (1 entries)"
        ),
        "{e}"
    );
    let ok = Batch::new(vec![
        ("ts", Column::Int64(vec![3])),
        (
            "sym",
            Column::Str {
                ids: vec![0],
                dict: vec!["kept".into()],
            },
        ),
    ])
    .unwrap();
    w.write_batch(&ok).unwrap();
    let f = File::from_bytes(w.finish_into_vec().unwrap()).unwrap();
    assert_eq!(f.parent_rows(), 1);
    // the rejected batch's string was not interned
    assert_eq!(f.str_dict(1).unwrap().len(), 1);
}

#[test]
fn second_batch_dictionary_is_kept() {
    // F4: a per-batch string dictionary in a later batch must not be dropped
    let s = Schema::new([Col::timestamp("ts"), Col::string("sym")]).unwrap();
    let b1 = Batch::new(vec![
        ("ts", Column::Int64(vec![1, 2, 3])),
        (
            "sym",
            Column::Str {
                ids: vec![0, 1, 0],
                dict: vec!["AAA".into(), "BBB".into()],
            },
        ),
    ])
    .unwrap();
    let b2 = Batch::new(vec![
        ("ts", Column::Int64(vec![4, 5, 6])),
        (
            "sym",
            Column::Str {
                ids: vec![0, 1, 1],
                dict: vec!["CCC".into(), "DDD".into()],
            },
        ),
    ])
    .unwrap();
    let got = roundtrip(&s, &[b1, b2]);
    let col = got.column("sym").unwrap();
    let strings: Vec<&str> = (0..6).map(|r| col.str_at(r).unwrap()).collect();
    assert_eq!(strings, ["AAA", "BBB", "AAA", "CCC", "DDD", "DDD"]);
}

#[test]
fn nul_inside_a_string_survives() {
    // F6: "a\0b" used to become the empty string
    let b = Batch::new(vec![
        ("ts", Column::Int64(vec![1, 2, 3])),
        (
            "s",
            Column::Str {
                ids: vec![0, 1, 0],
                dict: vec!["a\0b".into(), "c".into()],
            },
        ),
    ])
    .unwrap();
    let got = File::from_bytes(aura::write_to_vec(&b).unwrap())
        .unwrap()
        .query()
        .finish()
        .unwrap();
    let col = got.column("s").unwrap();
    assert_eq!(col.str_at(0), Some("a\0b"));
    assert_eq!(col.str_at(1), Some("c"));
    assert_eq!(col.str_at(2), Some("a\0b"));
}
