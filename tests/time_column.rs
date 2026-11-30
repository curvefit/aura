//! Time column choice and `range()` on files without one (finding 11 of the Rust report).

use aura::{Batch, Col, Column, ErrorKind, File, Schema, WriteOptions, Writer};

fn batch(names: [&str; 2]) -> Batch {
    Batch::new(vec![
        (names[0], Column::Int64((0..1000).collect())),
        (
            names[1],
            Column::Int64((0..1000).map(|i| 1_000_000 + i).collect()),
        ),
    ])
    .unwrap()
}

fn open(bytes: Vec<u8>) -> File {
    File::from_bytes(bytes).unwrap()
}

#[test]
fn range_without_a_time_column_is_an_error() {
    // "when" is not recognised as a time name, so the file has no time column
    let f = open(aura::write_to_vec(&batch(["when", "v"])).unwrap());
    assert_eq!(f.schema().time_column(), None);
    assert_eq!(f.time_range(), None);
    let e = f.query().range(100..=200).finish().unwrap_err();
    assert_eq!(e.kind(), ErrorKind::Schema);
    assert!(
        e.to_string().contains("this file has no time column"),
        "{e}"
    );
    // without a range the file reads normally
    assert_eq!(f.query().finish().unwrap().parent_rows(), 1000);
}

#[test]
fn time_column_can_be_named_when_writing() {
    let opts = WriteOptions::new().time_column("when");
    let f = open(aura::write_to_vec_with(&batch(["when", "v"]), &opts).unwrap());
    assert_eq!(f.schema().time_column(), Some("when"));
    assert_eq!(
        f.time_range(),
        Some((aura::TimeValue::Int(0), aura::TimeValue::Int(999)))
    );
    let got = f.query().range(100..=200).finish().unwrap();
    assert_eq!(got.parent_rows(), 101);
    assert_eq!(got.column("when").unwrap().as_i64().unwrap()[0], 100);

    // the same through Schema and Writer, picking the second column
    let schema = Schema::new([Col::int("counts"), Col::int("t")])
        .unwrap()
        .with_time_column("t")
        .unwrap();
    let mut w = Writer::create_memory(&schema).unwrap();
    w.write_batch(&batch(["counts", "t"])).unwrap();
    let f = open(w.finish_into_vec().unwrap());
    assert_eq!(f.schema().time_column(), Some("t"));
    let got = f.query().range(1_000_100..=1_000_110).finish().unwrap();
    assert_eq!(got.parent_rows(), 11);
}

#[test]
fn automatic_choice_uses_whole_words() {
    // "counts" is not a time name; "timestamp" is
    let f = open(aura::write_to_vec(&batch(["counts", "timestamp"])).unwrap());
    assert_eq!(f.schema().time_column(), Some("timestamp"));
    let got = f.query().range(1_000_100..=1_000_110).finish().unwrap();
    assert_eq!(got.parent_rows(), 11);
}

#[test]
fn no_time_column_can_be_requested() {
    let opts = WriteOptions::new().no_time_column();
    let f = open(aura::write_to_vec_with(&batch(["ts", "v"]), &opts).unwrap());
    assert_eq!(f.schema().time_column(), None);
    assert!(f.query().range(..10).finish().is_err());

    let s = Schema::new([Col::timestamp("ts"), Col::int("v")]).unwrap();
    assert_eq!(s.time_column(), Some("ts"));
    assert_eq!(s.without_time_column().time_column(), None);
}

#[test]
fn time_column_must_be_a_parent_integer() {
    let s = Schema::new([
        Col::timestamp("ts"),
        Col::string("sym"),
        Col::float_raw("f"),
    ])
    .unwrap();
    let e = s.clone().with_time_column("sym").unwrap_err();
    assert_eq!(e.kind(), ErrorKind::Schema);
    assert!(
        e.to_string().contains("must be a parent Int64 column"),
        "{e}"
    );
    assert!(s.clone().with_time_column("f").is_err());
    let e = s.with_time_column("nope").unwrap_err();
    assert!(e.to_string().contains("'nope' is not in the schema"), "{e}");
    let e = aura::write_to_vec_with(&batch(["a", "b"]), &WriteOptions::new().time_column("c"))
        .unwrap_err();
    assert!(e.to_string().contains("no such column 'c'"), "{e}");
}
