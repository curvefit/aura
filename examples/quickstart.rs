//! Quick start: write a table of trades in one call and in batches, then read it back whole, by
//! column and time range, and block by block.
//!
//! Run with `cargo run --release --example quickstart`.

use aura::{read, scan, write, Batch, Column, Schema, Writer};

fn main() -> aura::Result<()> {
    let n = 100_000usize;
    let mut ts = Vec::with_capacity(n);
    let mut side = Vec::with_capacity(n);
    let mut price = Vec::with_capacity(n);
    let mut qty = Vec::with_capacity(n);

    let mut cur_ts = 1_700_000_000_000i64;
    let mut cur_px = 500_000i64;
    for i in 0..n {
        cur_ts += (i % 5) as i64;
        let s = (i % 3) == 0;
        cur_px += if s { -25 } else { 25 };
        ts.push(cur_ts);
        side.push(s);
        price.push(cur_px);
        qty.push(((i % 10) + 1) as i64 * 10);
    }

    let batch = Batch::new(vec![
        ("ts", Column::Int64(ts)),
        ("side", Column::Bool(side)),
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
                scale: 1,
            },
        ),
    ])?;

    let path = std::env::temp_dir().join("aura_quickstart.aura");
    write(&path, &batch)?;

    let projected = read(&path)
        .columns(&["ts", "price"])
        .floats(true)
        .finish()?;
    println!(
        "Wrote & read {} rows ({} bytes on disk)",
        projected.parent_rows(),
        std::fs::metadata(&path).map(|m| m.len()).unwrap_or(0)
    );

    let mut sc = scan(&path)?.with_columns(&["price", "qty"])?;
    let mut total_rows = 0usize;
    while let Some(blk) = sc.next_block()? {
        total_rows += blk.parent_rows();
    }
    println!("Scanned {total_rows} rows block by block");

    // 2-axis L2 order book
    let book_schema = Schema::book(2, 0)?;
    let mut w = Writer::create_memory(&book_schema)?;
    let book_batch = Batch::new_grouped(
        vec![
            ("ts", Column::Int64(vec![1000, 1005])),
            ("is_snapshot", Column::Bool(vec![true, false])),
        ],
        vec![("bids", -1, vec![2, 1]), ("asks", 1, vec![2, 1])],
        vec![
            (
                "price",
                Column::Fixed64 {
                    values: vec![10_000, 9_995, 10_005, 10_010, 10_000, 10_005],
                    scale: 2,
                },
            ),
            (
                "qty",
                Column::Fixed64 {
                    values: vec![50, 30, 40, 60, 0, 25],
                    scale: 0,
                },
            ),
        ],
    )?;
    w.write_batch(&book_batch)?;
    let mem = w.finish_into_vec()?;
    let f = aura::File::from_bytes(mem)?;
    let top2 = f.query().depth(2)?;
    println!(
        "After BBO bid wipe, new best bid = {:.2} (qty {:.0}), best ask = {:.2} (qty {:.0})",
        top2.bid_px[2], top2.bid_qty[2], top2.ask_px[2], top2.ask_qty[2]
    );

    let _ = std::fs::remove_file(&path);
    Ok(())
}
