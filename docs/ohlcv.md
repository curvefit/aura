# On-the-fly OHLCV bar synthesis

**Store raw trades once. Synthesize any candle timeframe in milliseconds—no pre-aggregated tables, no candle ETL, no database server.**

Aura synthesizes OHLCV bars (`ts`, `open`, `high`, `low`, `close`, `volume`, `count`) directly from compressed raw trade `.aura` files at **any arbitrary timeframe** (`100ms`, `1s`, `3s`, `5s`, `1m`, `7m`, `13m`, `4h`, `1d`, `1w`, or any integer tick width) in parallel inside the C core—with zero file format changes and full per-block CRC-32 verification.

## Why this replaces pre-computed candle tables

Traditional charting backends, trading UIs, and backtesting servers pay twice: they store raw trades *and* build/maintain separate pre-materialized OHLCV tables for every fixed timeframe (`1s`, `5s`, `15s`, `1m`, `5m`, `15m`, `1h`, `4h`, `1d`, …). That multiplies disk bills and ingest complexity—and the moment a user asks for `100ms`, `3s`, `7m`, or `90m`, the pre-built tables can't answer it anyway.

Aura's compression + parallel C core breaks that assumption:

| | Pre-aggregated DB / candle tables | Single raw trades `.aura` + `aura.ohlcv` |
| :--- | :--- | :--- |
| **Storage (1.29M Binance trades / 1 day)** | 102 MB CSV + duplicated `1s`/`1m`/`5m`/… tables & B-tree indexes | **4.73 MB total** (`3.66 B/trade`, **21.6× smaller than CSV**, **4.2× smaller than ZIP**) |
| **Storage (12.92M trades / 10 days)** | Multi-GB indexed tables + write amplification | **47.27 MB total** (~1.7 GB/year at 1.3M trades/day) |
| **Supported timeframes** | Fixed list decided at ingest time | **Literally any timeframe** (`100ms`, `1s`, `3s`, `7m`, `13m`, `4h`, `1d`, …) |
| **Zoomed chart viewport (`1h → 1s`, `5m → 100ms`)** | Network hop + DB query + index scan | **0.88–1.48 ms** on 1 thread (block directory skips untouched blocks) |
| **Full-day synthesis (`1.29M trades → 1s / 1m`)** | Pre-built only | **5.4–7.1 ms** warm (**8.3 ms** cold from NVMe) |
| **Ingest / ETL maintenance** | Continuous bar-rollup jobs, backfill bugs, late-trade fixes | **Append raw trades once**; every timeframe is always consistent with the ticks |

- **Tiny storage footprint (~3–4 B/trade).** Timestamp deltas, tick-grid prices, and quantities compress heavily in Aura—especially when you omit high-entropy exchange trade IDs that charting doesn't need. A full day of Binance `CELOUSDT` aggTrades (1,291,773 rows: 102 MB CSV / 20 MB ZIP) fits in **4.73 MB (`3.66 B/trade`)**; 10 days (12.92M trades) fit in **47.27 MB**.
- **250–290M trades/s straight from compressed bytes.** Every timeframe—`100ms`, `1s`, `7m`, `1h`, `1d`—is synthesized on demand directly from the compressed `.aura` blocks across cores with per-block CRC-32 verification enabled.
- **Sub-millisecond zoomed viewports.** Every 65,536-row block is time-indexed in the footer directory, so a chart viewport request (`1h → 1s` or `5m → 100ms`) skips almost the entire file and returns in **0.88–1.48 ms**—even inside a 10-day, 12.9M-trade file.
- **Works on every existing file.** `aura_ohlcv` is a pure read-side aggregation over Format 1.0–1.3 `.aura` files; no extra index or wire change is needed.

### Production scaling tip: multi-year coarse charts

Aura's block directory indexes `[min_ts, max_ts]` (and Format 1.2 `key_stats`), **not** per-block OHLCV summaries. Asking for a `1d` bar over a 10-day file still decodes `(ts, price, qty)` for every block in those 10 days (~45 ms for 12.9M trades).

For a low-cost backend serving both sub-second zooming and multi-year daily/weekly history across hundreds of millions of trades, the clean hybrid architecture is:

1. Store **raw trades** in `.aura` (~3–4 B/trade) and serve every sub-minute, custom-interval (`100ms`, `1s`, `3s`, `7m`), or zoomed viewport request directly with `aura.ohlcv` / `aura::ohlcv`.
2. Store one tiny companion **`1m` OHLCV** `.aura` file (~4–5 MB per symbol-year) for multi-month or multi-year coarse rollups (`1h`, `4h`, `1d`, `1w`), aggregated with standard `first / max / min / last / sum` over the `1m` rows.

## API

### Python

```python
import aura

# Any duration string ("100ms", "1s", "5s", "1m", "7m", "4h", "1d", "1w") or native integer ticks
bars = aura.ohlcv("trades.aura", "1s", price="price", qty="qty")
# {"ts": ndarray, "open": ..., "high": ..., "low": ..., "close": ..., "volume": ..., "count": int64 ndarray}

# Zoomed viewport (block-level time pruning, ~1 ms)
view = aura.ohlcv(
    "trades.aura",
    "100ms",
    price="price",
    qty="qty",
    start="2026-07-01T12:00:00Z",
    end="2026-07-01T12:05:00Z",
)

# Exact unscaled int64 ticks (fastest path; skips int->double scaling)
ticks = aura.ohlcv("trades.aura", "7m", price="price", qty="qty", as_float=False)

# Multi-symbol file with Format 1.2 key_stats pruning, returning a pyarrow.Table
tbl = aura.ohlcv(
    "all_symbols.aura",
    "1m",
    price="price",
    qty="qty",
    where={"symbol": "BTCUSDT"},
    as_arrow=True,
    threads=8,
)
```

Signature:

```python
aura.ohlcv(
    source,                      # path or bytes/memoryview
    interval,                    # duration string or positive int in time column's native unit
    *,
    price,                       # price column name (required)
    qty=None,                    # quantity column name (optional; omitted => volume is 0)
    ts=None,                     # override time column name (default: file's indexed time column)
    start=None,                  # inclusive window start (same types as aura.read)
    end=None,                    # inclusive window end
    where=None,                  # row equality / membership filter dict (uses Format 1.2 key_stats)
    as_arrow=False,              # return pyarrow.Table instead of dict of NumPy arrays
    as_float=True,               # False => exact int64 ticks when stored columns support them
    threads=0,                   # worker threads (0 = automatic)
    verify_crc=True,             # verify CRC-32 on every decoded block
)
```

### Rust

```rust
use aura::{ohlcv, File};

let bars = ohlcv("trades.aura", "1s")
    .price("price")
    .qty("qty")
    .range(1_782_864_000_000_000i64..=1_782_867_600_000_000i64)
    .filter("symbol", "BTCUSDT")
    .threads(8)
    .finish()?;

// Or reuse an open File handle and request exact i64 ticks:
let f = File::open("trades.aura")?;
let tick_bars = f.ohlcv("7m").price("price").qty("qty").ticks(true).finish()?;
if let Some(close_ticks) = tick_bars.close.as_ticks() {
    println!("bars={} price_scale={} last={}", tick_bars.bars, tick_bars.price_scale, close_ticks[tick_bars.bars - 1]);
}
```

`OhlcvBars` returns `bars`, `rows_scanned`, `interval`, `time_unit`, `is_ticks`, `price_scale`, `qty_scale`, `ts: Vec<i64>`, `open`/`high`/`low`/`close`/`volume: OhlcvValues` (`Float(Vec<f64>)` or `Ticks(Vec<i64>)`), and `count: Vec<i64>`.

### Command line

```bash
# Print TSV bars to stdout
aura ohlcv trades.aura 1s --price price --qty qty

# Zoomed viewport + multi-symbol filter, writing the synthesized bars as an .aura file
aura ohlcv trades.aura 7m --price price --qty qty \
    --start 2026-07-01T12:00:00Z --end 2026-07-01T13:00:00Z \
    --where symbol=BTCUSDT --threads 8 --out bars_7m.aura

# Exact int64 tick output
aura ohlcv trades.aura 100ms --price price --qty qty --ticks --out bars_100ms.aura
```

Options: `--price COL`, `--qty COL`, `--ts COL`, `--start T`, `--end T`, `--where COL=V1|V2` (repeatable), `--ticks`, `--threads N`, `--no-verify`, `--out FILE.aura`.

### C

```c
#include "aura.h"

AuraFile *f = NULL;
aura_file_open_path(&f, "trades.aura", 0);

AuraOhlcvOptions opt = {0};
opt.price_column  = "price";
opt.qty_column    = "qty";
opt.interval_text = "1s";          /* or opt.interval = 1000000 (native ticks) */
opt.out_flags     = AURA_OUT_TICKS; /* 0 for double; AURA_OUT_TICKS for int64_t ticks when possible */
opt.nthreads      = 0;             /* 0 = automatic */
opt.verify_crc    = 1;

AuraOhlcv *bars = NULL;
if (aura_ohlcv(f, &opt, &bars) == AURA_OK) {
    for (int64_t i = 0; i < bars->bars; i++) {
        /* bars->ts[i], ((const int64_t *)bars->open)[i], ..., bars->count[i] */
    }
    aura_ohlcv_free(bars);
}
aura_file_close(f);
```

## Semantics

- **Bucket alignment:** Every trade with timestamp `t` maps to `bucket = floor(t / interval) * interval` using exact mathematical floor division (negative pre-epoch timestamps floor toward $-\infty$, not toward zero). Empty buckets are omitted; bars are returned strictly ascending by `ts`.
- **Duration strings:** `<positive integer><unit>` where `<unit>` is `ns`, `us` / `µs`, `ms`, `s`, `m`, `h`, `d`, or `w`, resolved against the time column's `AuraLogical` unit (`TIMESTAMP`, `TIME`, or `DATE`). Intervals finer than the column's unit (for example `"100ms"` on a seconds column) return `AURA_ERR_ARGS`. Plain integer time columns accept integer `interval` ticks directly.
- **Exact ordering & determinism:** `open` is the price of the earliest valid trade in the bucket by `(ts, row_idx)`; `close` is the price of the latest valid trade by `(ts, row_idx)`. Out-of-order rows, cross-block timestamp overlaps, and ties on the same timestamp produce exact results independent of thread count (bit-exact on `int64` ticks; `float64` `volume` at block boundaries can differ by floating-point addition associativity).
- **Nulls and NaNs:** Rows with null `ts` or null/NaN `price` are ignored. Rows with null/NaN `qty` still update `open`, `high`, `low`, `close`, and `count`, contributing `0` to `volume`.
- **Tick mode (`as_float=False` / `--ticks` / `AURA_OUT_TICKS`):** Used whenever the stored `price` (and optional `qty`) columns are `AURA_KIND_INT64` without floating-point exceptions (including Arrow `decimal128` columns stored as scaled `int64` ticks). Otherwise Aura automatically falls back to `float64` (`is_ticks == 0`). When `qty` is omitted, `volume` is all zeros.

## How it works (`csrc/core/ohlcv.c`)

1. **Column projection & block pruning:** Aura computes the minimal dependency mask for `(ts, price[, qty])` plus any `where` filter columns and predictor references. Blocks whose footer `[min_ts, max_ts]` cannot intersect `[start, end]`, or whose Format 1.2 `key_stats` exclude `where`, are skipped before reading, verifying, or decoding their bytes.
2. **Contiguous per-worker block ranges:** Surviving blocks are split into contiguous ranges across Aura's persistent thread pool (`run_pool_job`). Keeping contiguous blocks on each worker avoids duplicate boundary bars across threads and lets each worker fold directly into a thread-local arena that grows lazily from 256 bars (staying in L1/L2 cache for coarse intervals like `1m`–`1d`).
3. **Division-free bucketing:** Within each decoded 65,536-row block, the hot loop checks `((uint64_t)t - (uint64_t)cur_b) < interval`—one subtract and one unsigned compare while trades remain inside the current bar. On bucket transitions, a precomputed 128-bit Granlund–Montgomery reciprocal (`ohlcv_fastdiv`) computes `floor(t / interval)` with a single wide multiply and shift instead of a hardware `idiv`.
4. **Direct tick decode & zero-copy scatter:** In tick mode (`AURA_OUT_TICKS`), price and quantity lanes decode straight into `int64_t` buffers (`col_direct`) without per-row int-to-double conversion. After merging worker chunks (an $O(\text{bars})$ monotonic merge with an exact `(ts, row_idx)` `qsort` fallback for unsorted streams), the 7 output arrays (`ts`, `open`, `high`, `low`, `close`, `volume`, `count`) are scattered in parallel into a single 64-byte-aligned slab.

## Benchmarks

Measured with [`bench/ohlcv.py`](../bench/ohlcv.py) on an **AMD Ryzen 7 5800X** (8 cores / 16 threads, Linux x86-64, `clang -O3`, AVX2, commit `03e4ae8f` + `ohlcv.c`), quiet machine, **CRC-32 verification enabled (`verify_crc=1`)**, including file open and close (median of 11 warm rounds; median of 5 cold-disk rounds after `posix_fadvise(..., POSIX_FADV_DONTNEED)`).

### 1. Reproducible synthetic benchmark (2,000,000 trades, 8.89 MB, 4.44 B/row, 31 blocks)

Reproduce directly on any machine with no external dataset:

```bash
python bench/ohlcv.py --synthetic --rows 2000000 --ticks --c-api --threads 1,4,8 --cold
python bench/ohlcv.py --synthetic --rows 2000000 --threads 1,4,8 --cold
```

| Query | Threads | Bars | C API (`i64` ticks) | Throughput (`i64`) | Python API (`f64`) | Throughput (`f64`) |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| Full → `1s` | 1T | 120,027 | 23.14 ms | 86.4 M/s | 34.78 ms | 57.5 M/s |
| Full → `1s` | 4T | 120,027 | 12.28 ms | 162.9 M/s | 20.70 ms | 96.6 M/s |
| Full → `1s` | 8T | 120,027 | **11.45 ms** | **174.7 M/s** | 21.60 ms | 92.6 M/s |
| Full → `100ms` | 8T | 1,166,925 | 57.76 ms | 34.6 M/s | 69.25 ms | 28.9 M/s |
| Full → `5s` | 8T | 24,006 | 10.64 ms | 188.0 M/s | 19.35 ms | 103.4 M/s |
| Full → `1m` | 8T | 2,001 | **8.28 ms** | **241.6 M/s** | 13.72 ms | 145.8 M/s |
| Full → `7m` | 8T | 287 | 10.99 ms | 182.0 M/s | 13.55 ms | 147.7 M/s |
| Full → `1h` | 8T | 34 | 9.57 ms | 209.1 M/s | 13.98 ms | 143.0 M/s |
| Full → `1d` | 8T | 2 | 11.95 ms | 167.4 M/s | 12.53 ms | 159.6 M/s |
| `1h` window → `1s` | 1T | 3,601 | **1.48 ms** | 40.6 M/s | **1.47 ms** | 40.7 M/s |
| `5m` window → `100ms` | 1T | 2,921 | **1.34 ms** | 3.8 M/s | **1.45 ms** | 3.5 M/s |
| Cold NVMe → `1s` | 8T | 120,027 | **17.37 ms** | **115.1 M/s** | **17.38 ms** | **115.1 M/s** |

### 2. Real Binance trades (`CELOUSDT-aggTrades-2026-07-01`, `ts`/`price`/`qty`/`is_buyer_maker`, 3.66 B/row)

- **1 day:** 1,291,773 trades — 102 MB CSV / 20 MB ZIP → **4.73 MB** `.aura` (20 blocks).
- **10 days (10× concatenated with contiguous timestamps):** 12,917,730 trades → **47.27 MB** `.aura` (198 blocks).

| Query | 1-day C (`i64` ticks) | 1-day Python (`i64` ticks) | 1-day C (`f64`) | 10-day C (`i64` ticks, 12.92M) | 10-day C (`f64`, 12.92M) |
| :--- | ---: | ---: | ---: | ---: | ---: |
| Full → `1s` (1T) | 14.25 ms (90.7 M/s) | 14.89 ms (86.8 M/s) | 19.22 ms (67.2 M/s) | 172.67 ms (74.8 M/s) | 195.26 ms (66.2 M/s) |
| Full → `1s` (4T) | **7.06 ms** (182.9 M/s) | **8.75 ms** (147.6 M/s) | **10.50 ms** (123.0 M/s) | 80.65 ms (160.2 M/s) | **71.96 ms** (179.5 M/s) |
| Full → `1s` (8T) | 7.80 ms (165.6 M/s) | 9.12 ms (141.6 M/s) | 11.57 ms (111.6 M/s) | **50.76 ms** (**254.5 M/s**) | 88.59 ms (145.8 M/s) |
| Full → `100ms` (max T) | 12.20 ms (105.9 M/s) | 26.66 ms (48.5 M/s) | 19.07 ms (67.7 M/s) | 193.20 ms (66.9 M/s) | 228.55 ms (56.5 M/s) |
| Full → `5s` (max T) | 6.71 ms (192.6 M/s) | 6.09 ms (212.0 M/s) | 13.18 ms (98.0 M/s) | 58.68 ms (220.1 M/s) | 91.25 ms (141.6 M/s) |
| Full → `1m` (max T) | **5.35 ms** (**241.3 M/s**) | 5.70 ms (226.7 M/s) | 11.49 ms (112.4 M/s) | 51.88 ms (249.0 M/s) | 80.30 ms (160.9 M/s) |
| Full → `7m` (max T) | 5.64 ms (228.8 M/s) | **5.14 ms** (**251.1 M/s**) | 9.94 ms (130.0 M/s) | **44.26 ms** (**291.8 M/s**) | **75.88 ms** (170.2 M/s) |
| Full → `1h` (max T) | 5.60 ms (230.6 M/s) | 6.62 ms (195.2 M/s) | **8.95 ms** (144.3 M/s) | 50.98 ms (253.4 M/s) | 78.64 ms (164.3 M/s) |
| Full → `1d` (max T) | 5.75 ms (224.6 M/s) | 7.08 ms (182.4 M/s) | 9.40 ms (137.4 M/s) | 45.20 ms (**285.8 M/s**) | 77.78 ms (166.1 M/s) |
| `1h` window → `1s` (1T) | **0.99 ms** (3,151 bars) | **0.97 ms** (3,151 bars) | **0.99 ms** (3,151 bars) | **0.91 ms** (3,151 bars) | **1.03 ms** (3,151 bars) |
| `5m` window → `100ms` (1T) | **1.05 ms** (259 bars) | 1.21 ms (259 bars) | **0.95 ms** (259 bars) | **0.88 ms** (259 bars) | **0.95 ms** (259 bars) |
| Cold NVMe → `1s` (max T) | **8.27 ms** (156.3 M/s) | **9.96 ms** (129.7 M/s) | 15.61 ms (82.8 M/s) | **88.25 ms** (146.4 M/s) | 116.57 ms (110.8 M/s) |

*(`max T` = 8T for 1-day, 16T for 10-day; 10-day `1s` peaked at 8T for `i64` ticks and 4T for `f64`.)*
