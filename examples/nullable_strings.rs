//! Nullable and string columns: null masks, per-batch string dictionaries, and float columns stored
//! as decimals or as raw bits.
//!
//! Run with `cargo run --release --example nullable_strings`.

use aura::{Batch, Col, Column, File, Schema, Writer};

fn main() -> aura::Result<()> {
    let schema = Schema::new([
        Col::timestamp("ts"),
        Col::string("venue"),
        Col::string("note").nullable(),
        Col::float("fee", 4).nullable(), // decimal storage, 4 places
        Col::float_raw("score"),         // raw IEEE bits
    ])?;
    let mut w = Writer::create_memory(&schema)?;

    // Batch 1. A string column carries its own dictionary; ids index it.
    let b1 = Batch::new(vec![
        ("ts", Column::Int64(vec![1, 2, 3, 4])),
        (
            "venue",
            Column::Str {
                ids: vec![0, 1, 0, 0],
                dict: vec!["XNAS".into(), "XNYS".into()],
            },
        ),
        (
            "note",
            Column::Str {
                ids: vec![0, 0, 1, 0],
                dict: vec!["".into(), "late print".into()],
            },
        ),
        (
            "fee",
            Column::decimal_f64(vec![0.0012, 0.0, 0.0015, 0.0], 4),
        ),
        ("score", Column::raw_f64(vec![0.1, f64::NAN, -0.0, 1e-310])),
    ])?
    // non-zero marks a null row; the value under a null is ignored
    .with_nulls("note", vec![1, 1, 0, 1])?
    .with_nulls("fee", vec![0, 1, 0, 1])?;
    w.write_batch(&b1)?;

    // Batch 2 has a different dictionary; equal strings share one file-wide entry
    let b2 = Batch::new(vec![
        ("ts", Column::Int64(vec![5, 6])),
        (
            "venue",
            Column::Str {
                ids: vec![0, 1],
                dict: vec!["BATS".into(), "XNAS".into()],
            },
        ),
        (
            "note",
            Column::Str {
                ids: vec![0, 0],
                dict: vec!["odd lot".into()],
            },
        ),
        ("fee", Column::decimal_f64(vec![0.0021, 0.0001], 4)),
        ("score", Column::raw_f64(vec![2.5, f64::INFINITY])),
    ])?;
    w.write_batch(&b2)?;

    // A value that is not exact at the column's scale is refused, naming the row and value
    let bad = Batch::new(vec![
        ("ts", Column::Int64(vec![7])),
        (
            "venue",
            Column::Str {
                ids: vec![0],
                dict: vec!["XNAS".into()],
            },
        ),
        (
            "note",
            Column::Str {
                ids: vec![0],
                dict: vec!["".into()],
            },
        ),
        ("fee", Column::decimal_f64(vec![0.00015], 4)),
        ("score", Column::raw_f64(vec![0.0])),
    ])?;
    println!("refused: {}", w.write_batch(&bad).unwrap_err());

    let f = File::from_bytes(w.finish_into_vec()?)?;
    let got = f.query().finish()?;
    let venue = got.column("venue").unwrap();
    let note = got.get("note").unwrap();
    let fee = got.get("fee").unwrap();
    let score = got.column("score").unwrap().as_f64().unwrap();
    println!("ts\tvenue\tnote\tfee\tscore");
    for (r, sc) in score.iter().enumerate() {
        let n = if note.is_null(r) {
            "NULL"
        } else {
            note.data().str_at(r).unwrap()
        };
        let fe = if fee.is_null(r) {
            "NULL".to_string()
        } else {
            format!("{}", fee.data().as_f64().unwrap()[r])
        };
        println!(
            "{}\t{}\t{n}\t{fe}\t{:?}",
            got.column("ts").unwrap().as_i64().unwrap()[r],
            venue.str_at(r).unwrap(),
            sc
        );
    }
    println!("venue dictionary: {} entries", f.str_dict(1)?.len());
    Ok(())
}
