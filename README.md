# Aura (`.aura`)

**Aura** is a unified, causal-DAG and seeded-state columnar event format for sequential, hierarchical, and market microstructure data (trades, BBO quotes, OHLCV bars, L2/L3 order books, and arbitrary user schemas), powered by a zero-dependency C11 + AVX2/BMI2/PCLMUL core with ergonomic **Rust** and **Python** bindings.

---

## Why Aura?

Existing formats force an uncomfortable tradeoff on sequential and order book data:

| Capability | Apache Parquet | Databento DBN | Vortex | **Aura (`.aura` v1)** |
| :--- | :--- | :--- | :--- | :--- |
| **Compression model** | Independent columns + Zstd | Fixed C structs + Zstd | Cascaded lightweight codecs | **Causal Column DAG + Seeded Key-Value State** |
| **Column projection** | Yes | No (row-major) | Yes | **Yes ($O(1)$ 2-instruction `deps_mask` skip)** |
| **Arbitrary user columns** | Yes | No (rigid structs) | Yes | **Yes (`Int64`, `Float64`, `Bool`, `Bytes16`, `Str`, `Nullable`)** |
| **Mid-day order book seek** | Replay from 00:00 or store bloated snapshots | Replay from 00:00 or fixed MBP-10 | No stateful replay | **1–3 ms random seek + instant `depth=K` view via block seeds** |
| **CPU inner loop** | Byte LZ77 + Huffman | Zstd byte stream | Bitpacking / gather | **`VPSHUFB` 32-way register-LUT ANS + `VPCLMULQDQ` prefix-XOR** |

### Three Core Ideas

1. **Causal Column DAG (Zero-Bloat Cross-Column Prediction):** Each column $i$ can predict itself from earlier columns $j < i$ using total wrapping `int64 -> int64` operators (`STEP`, `GRID`, `SIGNED_STEP`, `FLIP`, `DIFF`, `CLAMP_HI`, `CLAMP_LO`, `PRODUCT`). In OHLCV bars, `close` predicts off `open`, `high` off `max(open, close)`, and `low` off `min(open, close)`. Every predictor is total: even anomalous rows (`high < open`, crossed quotes, negative deltas) round-trip bit-exactly.
2. **2-Axis Relational Events + Seeded Stateful Blocks:** Hierarchical events like L2 order books have a **Parent** axis (messages) and a **Child** axis (`bids`, `asks` level updates). Every 64K-row block stores a compact resting `BookHT` seed at its header, enabling embarrassedly parallel multi-core decoding and instant mid-file seeks (`depth=1` BBO or `depth=10` Top-10) without replaying from the start of the day.
3. **`VPSHUFB` Hardware Co-Design:** Residual alphabets are split into `15` hot symbols + `1` cold escape so both 32-way interleaved ANS symbol lookup and 16-wide dictionary value resolution execute inside 256-bit YMM registers via single-cycle `_mm256_shuffle_epi8` (`VPSHUFB`), eliminating `vpgatherdd` stalls.

---

## Quick Start

### Python

```python
import aura

# 1. Zero-config write & read (auto-discovers decimal scales & causal predictors in <0.3 ms)
aura.write("trades.aura", df)
cols = aura.read("trades.aura", columns=["ts", "price"], start="2026-01-07T14:30:00Z")

# 2. L2 Order Book: materialize Top-10 resting book from any mid-day timestamp window!
aura.write("book.aura", flat_book_df, group_by=("ts", "side"), schema=aura.book(2, 4))
top10 = aura.read("book.aura", start=t0, end=t1, depth=10)
# -> {"ts": (N,), "bid_px": (N, 10), "bid_qty": (N, 10), "ask_px": (N, 10), "ask_qty": (N, 10)}

# 3. Zero-allocation L2-cache-resident block scanner
total_notional = 0.0
for blk in aura.scan("trades.aura", columns=["price", "qty"], as_float=True):
    total_notional += (blk["price"] * blk["qty"]).sum()
```

### Rust

```rust
use aura::{Batch, Column, read, scan, write};

fn main() -> aura::Result<()> {
    let batch = Batch::new(vec![
        ("ts",    Column::Int64(vec![1_700_000_000_000, 1_700_000_000_005, 1_700_000_000_012])),
        ("side",  Column::Bool(vec![false, true, false])),
        ("price", Column::Fixed64 { values: vec![585_025, 585_000, 585_050], scale: 2 }),
        ("qty",   Column::Fixed64 { values: vec![12, 4, 8], scale: 0 }),
    ])?;

    write("es_trades.aura", &batch)?;

    // Projected multi-core read with exact timestamp range
    let slice = read("es_trades.aura")
        .columns(&["ts", "price"])
        .range(1_700_000_000_000..=1_700_000_000_010)
        .floats(true)
        .finish()?;

    // Zero-allocation L2-resident scanner
    let mut scanner = scan("es_trades.aura")?.with_columns(&["price", "qty"])?;
    while let Some(blk) = scanner.next_block()? {
        let px = blk.i64_slice(2).unwrap();
        let qt = blk.i64_slice(3).unwrap();
        std::hint::black_box((px.len(), qt.len()));
    }
    Ok(())
}
```

### CLI

```bash
# Build CLI (with optional Parquet conversion support)
cargo build --release --features parquet-io

# Inspect file schema, resolved causal predictors, and block directory stats
./target/release/aura info trades.aura

# Convert Parquet <-> Aura and run read/scan speed benchmarks
./target/release/aura from-parquet input.parquet output.aura
./target/release/aura bench output.aura --threads 8
```

---

## Specification & Architecture

See [docs/SPEC.md](docs/SPEC.md) for the complete `.aura` v1 wire format specification, predictor algebra, `BookHT` block seed layout, `VPSHUFB` `CODER_SHUF32` bitstream, and `AIX1` trailer format.

## License

Apache-2.0. See [LICENSE](LICENSE).
