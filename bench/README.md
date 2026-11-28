# Benchmarks

`compare.py` writes one table in every format, reads each file back and checks it against the source,
then times writes and reads. The tables are built from public files described in
[datasets.md](datasets.md) (download commands there). `bench/read_speed.py` is a separate read-speed
benchmark and is not part of this harness.

## Setup

```bash
python3 -m venv .venv
.venv/bin/pip install numpy pyarrow zstandard databento-dbn
cargo build --release -j3          # optional: the Python package builds the C core itself on first use
```

`python -I` keeps the downloaded data's directory off the import path; `compare.py` imports Aura from
this checkout's `python/` (or from `--aura-src DIR`).

## Run

```bash
# one dataset, single-threaded, pinned to one core, five timed runs (median reported)
.venv/bin/python -I bench/compare.py --dataset trades --threads 1 --cpus 4 --json results.json
# the same with three threads on three cores
.venv/bin/python -I bench/compare.py --dataset trades --threads 3 --cpus 4,5,6 --json results.json
# Markdown tables of everything in results.json
.venv/bin/python -I bench/compare.py --report results.json
```

Datasets: `trades`, `quotes`, `l2`, `power`. Files are written to `--work` (default
`$AURA_BENCH_DATA/_work`, which should not be the RAM-backed `/tmp`) and deleted afterwards.

## What is measured

| Format | How it is written | How it is read |
| :--- | :--- | :--- |
| Aura | `aura.write(path, table)`, no options; for `l2` also `aura.write_book(path, table)` | `aura.read(path, as_arrow=True)` |
| Parquet zstd / snappy | `pyarrow.parquet.write_table`, row groups of 1,048,576 rows, default level and dictionary settings | `pyarrow.parquet.read_table` |
| Arrow IPC lz4 / zstd | Arrow IPC file (Feather V2), record batches of 65,536 rows | `pyarrow.ipc.open_file(...).read_all()`, no memory map |
| DBN, DBN zstd | `TradeMsg` / `Mbp1Msg` records (see `dbn.py`); zstd level 3, one frame | records as a NumPy structured array, converted to the table's columns |
| CSV gzip | `pyarrow.csv.write_csv`, gzip level 6 | `pyarrow.csv.read_csv` with the table's column types |

- **Bytes**: file size. Each file is read back once before timing; "Exact" says whether the result equals
  the source table (names, order, types, values, nulls). Parquet has no second-resolution timestamp, so it
  returns `power.ts` as milliseconds; that is reported as a type change.
- **Write ms**: from the in-memory Arrow table to a closed file on disk.
- **Read ms**: the whole file into memory as Arrow (or, for DBN, NumPy) columns, warm page cache.
- **Read one column**: the column named in the table header (`price`, `best_bid_price`, `price`,
  `Voltage`). DBN and CSV have to read every record for it.
- Times are the median of `--runs` runs (default 5). The formats are timed round robin within each run
  and one untimed run comes first, so slow drift of the machine hits every format alike.
- `--threads N` sets pyarrow's CPU and I/O pools, Aura's decoder threads and zstd's workers to `N`;
  `--cpus` pins the process (Aura's encoder starts one worker per online CPU, so pinning is what limits
  it). `1 thread` rows are single-threaded; `3 threads` rows use three threads on three cores, because
  the shared benchmark machine allows no more (the libraries' defaults would use every core).

The DBN rows hold the columns DBN can represent. For `trades` that is fewer columns than the table, so
Aura and Parquet are also written with exactly those columns, labelled "(DBN fields)".

## Comparing two builds of Aura

`ab.py` times Aura alone between builds of the core, which is how the before/after numbers in commit
messages were measured: one process per build and round, builds in alternating order, medians over the
rounds.

```bash
gcc -O3 -std=c11 -fPIC -shared -mavx2 -mbmi2 -mpopcnt -mpclmul -Icsrc csrc/aura.c -o /tmp/new.so -lpthread -lm
.venv/bin/python -I bench/ab.py --lib base=/tmp/base.so --lib new=/tmp/new.so --dataset power --cpus 4 --rounds 7 --reps 2
.venv/bin/python -I bench/ab.py --lib base=/tmp/base.so --lib new=/tmp/new.so --dataset l2 --book --cpus 4
```

The `-m` flags select the x86-64 AVX2 kernels; on arm64 leave them out (NEON needs no flag). Add
`-DAURA_NO_SIMD` for the portable code on either. `python/tests/simd_bench.py` times the SIMD build of the
core against the portable one directly.

