//! Read by row numbers (`ReadBuilder::rows`): the crate passes the list to the core, which returns exactly
//! those rows in the order asked and refuses a number past the end and the options whose rows are not the
//! rows of the table. The row logic is the core's (python/tests/test_read_rows.py has its matrix).

use aura::{Batch, Col, Column, ErrorKind, File, Schema, Writer};

fn file(n: usize) -> (File, Vec<i64>, Vec<u8>) {
    let v: Vec<i64> = (0..n as i64).map(|i| i * 7 - 300).collect();
    let nulls: Vec<u8> = (0..n).map(|i| (i % 4 == 1) as u8).collect();
    let schema = Schema::new([Col::timestamp("ts"), Col::int("v").nullable()])
        .unwrap()
        .with_block_size(300);
    let b = Batch::new(vec![
        ("ts", Column::Int64((0..n as i64).collect())),
        ("v", Column::Int64(v.clone())),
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
fn rows_come_back_in_the_order_asked() {
    let (f, v, _) = file(1000);
    let full = f.query().finish().unwrap();
    let full_ts = full.column("ts").unwrap().as_i64().unwrap().to_vec();
    for rows in [
        vec![999u64, 0, 299, 300, 301, 5, 5, 600],
        vec![],
        vec![0],
        (0..1000u64).rev().collect(),
    ] {
        let got = f
            .query()
            .rows(rows.iter().copied())
            .threads(2)
            .finish()
            .unwrap();
        let ts = got.column("ts").unwrap().as_i64().unwrap();
        let gv = got.column("v").unwrap().as_i64().unwrap();
        assert_eq!(ts.len(), rows.len());
        for (k, &r) in rows.iter().enumerate() {
            assert_eq!(ts[k], full_ts[r as usize]);
            if r % 4 != 1 {
                assert_eq!(gv[k], v[r as usize]);
            }
        }
        let one = f
            .query()
            .columns(&["v"])
            .rows(rows.iter().copied())
            .finish()
            .unwrap();
        assert_eq!(one.column_names(), vec!["v"]);
        assert_eq!(one.column("v").unwrap().as_i64().unwrap(), gv);
    }
}

#[test]
fn a_row_past_the_end_and_the_refused_options_are_errors() {
    let (f, _, _) = file(1000);
    let e = f.query().rows([3, 1000]).finish().unwrap_err();
    assert_eq!(e.kind(), ErrorKind::InvalidArgument);
    assert!(
        e.to_string().contains("rows[1] is 1000, past the end"),
        "{e}"
    );
    let e = f.query().rows([3]).range(10..=20).finish().unwrap_err();
    assert!(
        e.to_string()
            .contains("rows= cannot be combined with start= / end="),
        "{e}"
    );
    let e = f
        .query()
        .rows([3])
        .filter("v", [5i64])
        .finish()
        .unwrap_err();
    assert!(
        e.to_string()
            .contains("rows= cannot be combined with where="),
        "{e}"
    );
}
