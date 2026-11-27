//! `ReadBuilder::depth` argument and file checks (finding 10 of the Rust report).

use aura::{Batch, Column, ErrorKind, File, Schema, Writer, MAX_DEPTH};

fn book_file() -> File {
    let b = Batch::new_grouped(
        vec![
            ("ts", Column::Int64(vec![10, 20, 30])),
            ("is_snapshot", Column::Bool(vec![true, false, false])),
        ],
        vec![("bids", -1, vec![2, 1, 0]), ("asks", 1, vec![1, 0, 1])],
        vec![
            (
                "price",
                Column::Fixed64 {
                    values: vec![9_990, 9_980, 10_010, 9_990, 10_020],
                    scale: 2,
                },
            ),
            (
                "qty",
                Column::Fixed64 {
                    values: vec![5, 7, 3, 0, 4],
                    scale: 0,
                },
            ),
        ],
    )
    .unwrap();
    let mut w = Writer::create_memory(&Schema::book(2, 0).unwrap()).unwrap();
    w.write_batch(&b).unwrap();
    File::from_bytes(w.finish_into_vec().unwrap()).unwrap()
}

#[test]
fn k_out_of_range_is_an_error_not_a_panic_or_abort() {
    let f = book_file();
    for k in [0usize, MAX_DEPTH + 1, 1 << 40, 4_294_967_297, usize::MAX] {
        let e = f.query().depth(k).unwrap_err();
        assert_eq!(e.kind(), ErrorKind::InvalidArgument, "k = {k}");
        assert!(
            e.to_string().contains("depth must be between 1 and 64"),
            "{e}"
        );
    }
    let d = f.query().depth(MAX_DEPTH).unwrap();
    assert_eq!((d.rows, d.depth, d.bid_px.len()), (3, 64, 3 * 64));
    let d = f.query().depth(2).unwrap();
    // after message 1: bids 99.90 (qty 0 removes it) -> best bid 99.80
    assert_eq!(d.bid_px[2], 99.8);
    assert_eq!(d.ask_px[4], 100.10);
}

#[test]
fn non_book_file_is_an_error() {
    let b = Batch::new(vec![
        ("ts", Column::Int64(vec![1, 2, 3])),
        (
            "price",
            Column::Fixed64 {
                values: vec![1, 2, 3],
                scale: 2,
            },
        ),
    ])
    .unwrap();
    let f = File::from_bytes(aura::write_to_vec(&b).unwrap()).unwrap();
    assert!(!f.schema().is_order_book());
    let e = f.query().depth(2).unwrap_err();
    assert!(e.to_string().contains("needs an order-book file"), "{e}");
    assert!(book_file().schema().is_order_book());
}
