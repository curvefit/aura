# Aura

Aura (`.aura`) is a compact columnar file format for ordered event data: trades, quotes, bars, sensor
logs, and level-2 order books. It is lossless and needs no configuration. On the market-data files we
tested it is about half the size of Parquet with zstd for trades and quotes, and a fifth to a third for
order books ([numbers below](#size-on-real-files)).

- **Exact round trip.** The same column names, order, types, values (floats bit for bit, including NaN
  and -0.0) and nulls come back. Nothing is rounded unless you ask for it.
- **No tuning.** `aura.write(path, table)` picks an encoding for every column from the data.
- **Reads only what you ask for.** Column projection and time-range reads decode only the blocks and
  columns they need. Every block has a checksum.
- **Understands order books.** A file of book updates keeps the resting book, so you can read the top
  *K* levels at any time of day without replaying from midnight.
- A C11 core with no dependencies, with **Python** and **Rust** bindings and a small command-line tool.

Status: beta. The file format is at version 2 and may still change before 1.0; a reader refuses files of
a version it does not know instead of guessing.

## Install

Aura is not on PyPI or crates.io yet. Build it from a clone:

```bash
git clone https://github.com/curvefit/aura && cd aura

pip install .            # Python package `aura` (NumPy required; pyarrow, pandas, polars optional)
cargo build --release    # Rust crate and the `aura` command-line tool (target/release/aura)
cargo install --path .   # optional: put `aura` on your PATH
```

Requirements: a C11 compiler (gcc or clang) on Linux or macOS, and an x86-64 or arm64 CPU.

### Platforms

| Platform | SIMD kernels | Tested in CI |
| :--- | :--- | :--- |
| Linux x86-64 | AVX2, BMI2, PCLMUL (Intel and AMD CPUs from about 2015 on) | gcc and clang, Python 3.10 and 3.13, ASan + UBSan |
| Linux arm64 (aarch64) | NEON; CRC32 and PMULL when the CPU has them (checked at run time) | gcc and clang, Python 3.10 and 3.13, ASan + UBSan, wheels |
| macOS arm64 (Apple Silicon) | NEON, CRC32, PMULL | macOS 15 and 26, Python 3.10 and 3.13, wheels |

Every build writes and reads the same bytes, and CI checks that the SIMD kernels give exactly the
results of the portable C code (`python/tests/test_simd.py`). Set `AURA_NO_SIMD=1` when building
(`pip install`, `cargo build`) for the portable code, for example on an x86-64 CPU without AVX2.
`aura bench` prints which kernels a build uses. macOS on Intel builds the x86-64 kernels but is not
tested in CI; other CPUs and Windows are not supported.

## Python

```python
import numpy as np
import aura

n = 100_000
table = {
    "ts": 1_700_000_000_000 + np.arange(n) * 250,           # integer milliseconds
    "symbol": np.array(["ES", "NQ"], dtype=object)[np.arange(n) % 2],
    "price": np.round(5000 + np.cumsum(np.random.default_rng(0).integers(-2, 3, n)) * 0.25, 2),
    "qty": np.random.default_rng(1).integers(1, 50, n),
}

aura.write("ticks.aura", table)                 # dict of arrays, Arrow table, pandas or polars frame
back = aura.read("ticks.aura")                  # {"ts": array, "symbol": array, ...}
assert all(np.array_equal(back[k], table[k]) for k in table)

# Only two columns, only one minute of the day, only ES rows (inclusive bounds on the time column)
part = aura.read("ticks.aura", columns=["ts", "price"], where={"symbol": "ES"},
                 start="2023-11-14T22:14:00Z", end="2023-11-14T22:15:00Z")

# One block (65,536 rows) at a time, in bounded memory (scan takes columns=, start=, end=, where= too)
total = sum(int(block["qty"].sum()) for block in aura.scan("ticks.aura", columns=["qty"]))

# What is in the file: columns, types, encodings, compressed bytes per column, time range
print(aura.info("ticks.aura")["columns"][2])
```

`aura.read(..., as_arrow=True)` returns a `pyarrow.Table` with the original schema, and
`aura.read_pandas` a DataFrame. To write a file piece by piece:

```python
import aura

with aura.Writer("stream.aura") as w:
    for start in range(0, 300_000, 1000):
        w.write({"ts": list(range(start, start + 1000)), "v": [1.5] * 1000})
```

Batches can be any size; the writer gathers rows into full blocks and decides how to store each column
from the first block's worth of rows (65,536 by default). If a float or double column later has values
with more decimal places than those rows had, they are kept exactly as exceptions. Declare the columns
to fix their storage up front:

```python
import aura

schema = aura.Schema({"ts": "timestamp", "price": "float", "qty": "float(4)", "venue": "str?"})
with aura.Writer("declared.aura", schema) as w:     # "float": raw doubles; "float(4)": 4 decimals; "?": nullable
    w.write({"ts": [1, 2], "price": [1.5, 2.123456789], "qty": [1.0, 0.0001], "venue": ["X", None]})
```

`help(aura.Schema)` lists the type words; `aura.trades()`, `aura.quotes()`, `aura.candles()` and
`aura.book()` are ready-made schemas. The file appears under its name only when the writer finishes, so a
crash never leaves a half-written file under that name (a hidden temporary file next to it may remain).

**Supported column types:** all integer widths, float16/32/64, bool, text, bytes, 16-byte ids (Arrow
`fixed_size_binary(16)`, `uuid.UUID` objects, or UUID text), timestamps (any unit and time zone), dates,
times, durations and decimals that fit 64 bits; nulls in every type. Up to 255 columns with names of at
most 63 bytes. Nested columns (lists, structs) are refused with a message that says so.

**Time ranges.** `start=` and `end=` are inclusive and filter on the file's time column: the first
timestamp column, else an integer column named like `ts`/`time`/`timestamp` (choose with `ts=`). They take
integers in the column's own unit, ISO 8601 strings (no zone means UTC), `datetime`, `numpy.datetime64` or
`date`; a `date` (or `"2025-06-01"`) as `end=` means the end of that day. For a plain integer time column
the unit is guessed from the size of its values, which is reliable for dates after 1973; near 1970 give
integer bounds. Rows whose time is null are never in a range.

### Order books

```python
import numpy as np
import aura

rng = np.random.default_rng(2)
n = 50_000
updates = {
    "ts": 1_700_000_000_000 + np.cumsum(rng.integers(0, 20, n)),
    "side": np.where(rng.integers(0, 2, n) == 1, "bid", "ask").astype(object),
    "price": np.round(100 + rng.integers(-50, 50, n) * 0.01, 2),
    "qty": np.round(rng.integers(0, 40, n) * 0.5, 1),          # quantity 0 removes the level
}
aura.write_book("book.aura", updates)

same = aura.read("book.aura")                    # the update rows, exactly as written
top = aura.read("book.aura", depth=5, start=int(updates["ts"][40_000]))
print(top["bid_px"].shape)                       # (messages, 5): best five bids after every message
```

`depth=` returns the time column (under its own name) and `bid_px`, `bid_qty`, `ask_px`, `ask_qty`, best
level first. A *message* is a run of rows with the same time in which bids come before asks; a row that
goes from ask back to bid starts a new one. Rows with a true `is_snapshot` column replace the book: the
first snapshot message at a given time clears it and the rest of that snapshot adds to it, so a snapshot
may list its levels in any order.

A table of book *snapshots* with one price and one quantity column per level (`bid_0_price`,
`bid_0_size`, ... or `bids[0].price`, `bids[0].amount`, ...) needs nothing special: `aura.write` recognises
the layout, stores it as an order book, and `aura.read` returns the same wide table. Pass `fold=False` to
store the columns as they are.

## Rust

```rust
use aura::{read, write, Batch, Column};

fn main() -> aura::Result<()> {
    let batch = Batch::new(vec![
        ("ts", Column::Int64(vec![1000, 1004, 1008])),
        ("side", Column::Bool(vec![false, true, false])),
        // fixed point: 5000.00, 4999.75, 5000.25
        ("price", Column::Fixed64 { values: vec![500_000, 499_975, 500_025], scale: 2 }),
        ("qty", Column::Fixed64 { values: vec![10, 25, 15], scale: 0 }),
    ])?;
    write("trades.aura", &batch)?;

    // Two columns of the rows with ts in 1004..=1008, prices as f64
    let got = read("trades.aura").columns(&["ts", "price"]).range(1004..=1008).floats(true).finish()?;
    assert_eq!(got.column("price").unwrap().as_f64().unwrap(), &[4999.75, 5000.25]);
    Ok(())
}
```

`examples/` has complete programs for streaming writes, nullable and string columns, and order books
(`cargo run --release --example order_book`). `cargo doc --open` shows the full API.

The Python binding stores type information (time zones, decimal precision, column order, text stored as
numbers) as JSON in the file's metadata (`aura:types`,
[section 9 of the specification](docs/SPEC.md#9-metadata-conventions-of-the-python-binding)). By default
the Rust crate and `aura head` interpret `aura:types`: columns are returned in the order written, text
stored as numbers (integer strings, clock templates, UUIDs) comes back as `Column::Str`, `float32` and
`float16` bit lanes as `Column::Float64`, and decimal NaN markers as `f64::NAN`. Pass
`.raw_columns(true)` on `ReadBuilder` to read the underlying physical slots directly.

### Command line

```bash
aura info trades.aura              # columns, rows, blocks, time range, bytes per column, metadata keys
aura verify trades.aura            # check every checksum and decode every block
aura head trades.aura -n 5         # first rows as tab-separated text
aura bench trades.aura --threads 8 # time a full read and a block scan
```

## Size on real files

Every file below was written with `aura.write(path, table)` and no options, read back, and compared with
the source table: all of them are identical. Parquet was written by pyarrow with zstd at its default
level and at level 19. Sizes are in bytes.

| Data | Rows | Columns | Aura | Parquet zstd | Parquet zstd-19 | Aura / Parquet zstd |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| Futures trades, one day | 1,959,946 | 8 | 4,593,445 | 12,403,332 | 11,614,193 | 37% |
| Spot trades, one day | 2,190,208 | 6 | 11,624,577 | 23,426,759 | 21,674,984 | 50% |
| US equity trades, one day | 748,242 | 12 | 4,749,288 | 10,420,220 | 8,817,430 | 46% |
| US equity quotes, one day | 4,908,146 | 11 | 35,768,332 | 72,661,031 | 56,818,589 | 49% |
| Futures quotes, one day | 1,210,001 | 8 | 4,592,854 | 13,594,289 | 13,240,793 | 34% |
| Spot best bid and offer, one day | 713,858 | 5 | 4,395,834 | 8,835,987 | 7,715,540 | 50% |
| Derivatives ticker, one day | 118,524 | 11 | 725,794 | 2,752,367 | 2,082,941 | 26% |
| Five-minute metric bars, 19 files | 169,632 | 3 to 37 | 5,895,391 | 11,269,256 | 10,680,870 | 52% |
| Order-book updates (`write_book`) | 3,943,331 | 6 | 11,216,242 | 32,215,116 | 28,769,539 | 35% |
| Top-20 book snapshots, wide table | 140,676 | 83 | 4,068,664 | 16,627,444 | 14,604,555 | 24% |
| Top-25 book snapshots, wide table | 1,429,796 | 104 | 16,435,483 | 88,261,672 | 77,656,707 | 19% |
| **Total** | 17,532,360 | | **104,065,904** | 292,467,473 | 253,676,141 | **36%** |

The inputs are public market-data samples. The order-book updates file is also 13,380,300 bytes with
plain `aura.write`; the two snapshot tables were written with plain `aura.write`, which stores them as
order books on its own. The script that produced the table
writes each file once, so the numbers are exact and repeatable; we do not quote speeds here because the
machine that ran it was busy with other work. Run `aura bench` on your own files for that.

Aura is built for ordered numeric event data. On tables that are mostly free text, or whose rows have no
order to exploit, expect it to be close to Parquet rather than far ahead.

## How it works

- **Prediction before coding.** Each column is predicted from its own earlier rows and, where it helps,
  from columns to its left (a close from its open, an ask from its bid, a notional from price times size,
  a quantity from the quantity resting at that price), up to a power of ten, so tick sizes and time units
  need not be declared. Only the difference from the prediction is stored. The writer tries the same
  candidates on every column, whatever it is called, prices them with the real coder on the first block,
  and records its choice in the file header, so a reader needs no guessing.
- **Exact decimals.** A float column whose values are short decimals (prices, sizes) is stored as
  integers with a scale; any other float column is stored as raw IEEE bits. A few values off the grid
  (an average that lands one ULP off `x.x5`, a sub-penny print, `-0.0`) do not spoil the column: they
  are kept as exceptions next to the integers. Either way the bits you wrote are the bits you read.
- **Text that is really numbers.** Integer ids written as text, clock strings such as
  `09:30:00.733235874`, and UUIDs are stored as numbers and formatted back byte for byte. Other text goes
  through a per-column dictionary.
- **Entropy coding.** Residuals are coded with an interleaved ANS coder whose tables fit in vector
  registers, with bit-packing and sparse layouts where those are smaller.
- **Independent blocks.** A file is a sequence of blocks of 65,536 rows (in an order book, 65,536
  messages or fewer when their levels pass 262,144 rows). Each one decodes on its own, has
  a CRC, and is listed in a directory with its time range, which is what makes time-range reads and
  multi-threaded decoding possible.
- **Order-book state.** A book file has two kinds of rows, messages and price levels. The codec tracks
  the resting book while it encodes and decodes, and every block starts with a compact copy of the book,
  so any block can be decoded alone and `depth=K` reads work from any point in the file.

The full format is described in [docs/SPEC.md](docs/SPEC.md).

## Limits

- At most 255 columns; no nested types. Integers fit 64 bits (uint64 is supported in Python; the Rust
  crate sees it as int64 with the same bits). Decimals may use up to 128 bits: the rare value beyond
  `int64` is kept as an exception, and the Rust crate reports an overflow when it meets one.
- Files are written once. To add rows, write a new file.
- One time column per file is indexed for range reads.
- Version 1 files (written before November 2026) are not readable by this version.

## Development

```bash
pip install -e ".[dev]" && python -m pytest python/tests    # Python tests (they exercise the C core)
cargo test --release                                        # Rust tests
```

CI also runs the Python tests against builds of the core with AddressSanitizer and
UndefinedBehaviorSanitizer, with and without AVX2 on x86-64 and with and without NEON on Linux arm64. See [CONTRIBUTING.md](CONTRIBUTING.md) for how to report a bug or send a
change, and [CHANGELOG.md](CHANGELOG.md) for what changed.

## License

Apache-2.0. See [LICENSE](LICENSE).
