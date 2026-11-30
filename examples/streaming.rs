//! Streaming writer: write a trades file in several batches (the core decides how each column is
//! stored), then read a time window back and scan the file block by block.
//!
//! Run with `cargo run --release --example streaming`.

use aura::{read, scan, Batch, Column, WriteOptions, Writer};

fn main() -> aura::Result<()> {
    let path = std::env::temp_dir().join("aura_example_streaming.aura");

    // ts, side, price (2 decimals), qty (0 decimals), seq
    let mut w = Writer::open(&path, &WriteOptions::new().block_size(50_000))?;
    w.set_metadata("symbol", b"ESZ6")?;

    let (mut ts, mut px, mut seq) = (1_700_000_000_000i64, 500_000i64, 0i64);
    for batch_no in 0..8 {
        let n = 25_000;
        let mut cols = (Vec::new(), Vec::new(), Vec::new(), Vec::new(), Vec::new());
        for i in 0..n {
            ts += (i % 7) as i64;
            let sell = (i * 31 + batch_no) % 5 < 2;
            px += if sell { -25 } else { 25 };
            seq += 1;
            cols.0.push(ts);
            cols.1.push(sell);
            cols.2.push(px);
            cols.3.push(1 + (i % 9) as i64);
            cols.4.push(seq);
        }
        // Columns are matched to the first batch's by name, in any order
        let b = Batch::new(vec![
            ("seq", Column::Int64(cols.4)),
            ("ts", Column::Int64(cols.0)),
            ("side", Column::Bool(cols.1)),
            (
                "price",
                Column::Fixed64 {
                    values: cols.2,
                    scale: 2,
                },
            ),
            (
                "qty",
                Column::Fixed64 {
                    values: cols.3,
                    scale: 0,
                },
            ),
        ])?;
        w.write_batch(&b)?;
    }
    // The file appears at `path` only now (written to a temporary file and renamed)
    w.finish()?;

    let f = aura::File::open(&path)?;
    let (t0, t1) = f.time_range().expect("ts is the time column");
    println!(
        "wrote {} rows in {} blocks, {} bytes, time {t0} .. {t1}",
        f.parent_rows(),
        f.num_blocks(),
        std::fs::metadata(&path).map(|m| m.len()).unwrap_or(0)
    );

    // Only the blocks that overlap the window are decoded
    let (t0, t1) = (t0.as_i64().unwrap_or(0), t1.as_i64().unwrap_or(0));
    let mid = (t0 + t1) / 2;
    let window = read(&path)
        .columns(&["ts", "price"])
        .range(mid..mid + 1_000)
        .floats(true)
        .finish()?;
    let prices = window.column("price").unwrap().as_f64().unwrap();
    println!(
        "{} trades in [{mid}, {}), first price {:.2}",
        window.parent_rows(),
        mid + 1_000,
        prices.first().copied().unwrap_or(f64::NAN)
    );

    // Block-by-block scan with one reusable buffer
    let mut sc = scan(&path)?.with_columns(&["qty"])?;
    let qty = sc.schema().column_index("qty").unwrap();
    let mut volume = 0i64;
    while let Some(blk) = sc.next_block()? {
        volume += blk.i64_slice(qty).unwrap().iter().sum::<i64>();
    }
    println!("total volume {volume}");

    std::fs::remove_file(&path).ok();
    Ok(())
}
