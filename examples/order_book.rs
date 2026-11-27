//! L2 order book: write messages with bid/ask level updates, then rebuild the top 3 levels after
//! every message with `depth`.
//!
//! Run with `cargo run --release --example order_book`.

use aura::{Batch, Column, File, Schema, Writer};

fn main() -> aura::Result<()> {
    // Parent rows are messages (ts, is_snapshot); child rows are levels (price, qty), grouped into
    // bids and asks by per-message counts. A quantity of 0 removes a level.
    // Message 0: snapshot with 3 bids and 3 asks.
    // Message 1: bid 99.98 changes to 40, ask 100.02 is removed.
    // Message 2: new best bid 100.00.
    let msgs = Batch::new_grouped(
        vec![
            ("ts", Column::Int64(vec![1_000, 1_005, 1_009])),
            ("is_snapshot", Column::Bool(vec![true, false, false])),
        ],
        vec![
            ("bids", -1, vec![3, 1, 1]), // levels per message
            ("asks", 1, vec![3, 1, 0]),
        ],
        vec![
            (
                "price",
                Column::Fixed64 {
                    // msg 0 bids, msg 0 asks, msg 1 bid, msg 1 ask, msg 2 bid
                    values: vec![
                        9_998, 9_997, 9_995, 10_002, 10_003, 10_005, 9_998, 10_002, 10_000,
                    ],
                    scale: 2,
                },
            ),
            (
                "qty",
                Column::Fixed64 {
                    values: vec![10, 20, 30, 15, 25, 35, 40, 0, 5],
                    scale: 0,
                },
            ),
        ],
    )?;

    let mut w = Writer::create_memory(&Schema::book(2, 0)?)?;
    w.write_batch(&msgs)?;
    let f = File::from_bytes(w.finish_into_vec()?)?;

    let k = 3;
    let book = f.query().depth(k)?;
    for m in 0..book.rows {
        let lvl = |px: &[f64], qty: &[f64]| {
            (0..k)
                .map(|l| {
                    let i = m * k + l;
                    if px[i].is_nan() {
                        "-".to_string()
                    } else {
                        format!("{:.2}x{}", px[i], qty[i])
                    }
                })
                .collect::<Vec<_>>()
                .join(" ")
        };
        println!(
            "ts {}: bids [{}]  asks [{}]",
            book.ts[m],
            lvl(&book.bid_px, &book.bid_qty),
            lvl(&book.ask_px, &book.ask_qty)
        );
    }

    // The same messages as flat rows: one row per level, with group counts per message
    let flat = f.query().finish()?;
    println!(
        "{} messages, {} level rows, bid counts {:?}",
        flat.parent_rows(),
        flat.child_rows(),
        flat.groups()[0].counts()
    );
    Ok(())
}
