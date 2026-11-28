# Benchmarks

Every script here writes the same table in each format, reads each file back, and checks it against the
source before anything is timed. They differ in the question they answer.

| Script | Question | Data |
| :--- | :--- | :--- |
| `formats.py` | The numbers in the top-level README: size, full reads and 1% time-window reads against Parquet, Arrow IPC, CSV.gz and DBN, on one and three threads. It also regenerates the README's tables and chart. | the nine provider samples and the four public files |
| `compare.py` | Per dataset, in more detail: write time, read time, one column, more codecs (Parquet snappy, Arrow IPC lz4), and whether each format round-trips exactly. | the four public files |
| `read_speed.py` | The read path in depth: NumPy against Arrow output, one column, time windows, the C decode and scan alone, and A/B runs of two builds of the core. | the nine provider samples |
| `ab.py` | Aura alone, between two builds of the core (write and read). | the four public files |

`datasets.py` loads the public files and `dbn.py` holds the DBN record mapping used by `compare.py`.

## Data

- **Provider samples.** Nine one-day files from Tardis.dev, Crypto Lake and NYSE TAQ (trades, quotes,
  book updates, 20- and 25-level book snapshots). `formats.py fetch --data DIR` downloads them, about
  325 MB; their URLs are in `formats.py`. `read_speed.py` reads the same files (`--src`).
- **Public files the project was not tuned on.** Binance trades and best bid/offer, Bybit 500-level book
  updates and UCI household power. [datasets.md](datasets.md) has the download commands, checksums and
  licenses. They live under `$AURA_BENCH_DATA` (default `/media/anton/shared/aura-datasets`).

The files belong to their providers and are not in this repository.

## Setup

```bash
python3 -m venv .venv
.venv/bin/pip install numpy pyarrow zstandard databento-dbn
cargo build --release -j3          # optional: the Python package builds the C core itself on first use
```

The scripts import Aura from this checkout's `python/` (`compare.py` also takes `--aura-src DIR`). Run
them with `python -I` when the data directory is not trusted, so it stays off the import path.

## Method common to all of them

- **Pinning.** Pin the process with `taskset` to as many cores as threads. The machine the published
  numbers come from is shared, and the libraries' defaults would use every core.
- **Interleaving.** Formats are timed round robin within each run after an untimed warm-up, so slow
  drift of the machine hits every format alike. The median over the runs is reported.
- **Warm cache.** The page cache is warm for every read.
- **Clocks.** `formats.py` and `read_speed.py` report process CPU time on one thread, which on a busy
  machine is much steadier than wall time, and wall time on several threads, where CPU time would add
  the threads up. Both keep the other clock in their JSON. `compare.py` and `ab.py` report wall time.
- **Allocator.** `formats.py` re-execs itself with glibc's malloc and pyarrow's mimalloc pool set to
  keep freed memory, so no reader pays for faulting in fresh pages on every run. `read_speed.py` sets
  glibc's malloc the same way.

## formats.py: the README's numbers

```bash
.venv/bin/python bench/formats.py fetch --data /data/aura-bench           # provider samples
taskset -c 2,3,4 .venv/bin/python bench/formats.py run --data /data/aura-bench --out /data/aura-bench/out
.venv/bin/python bench/formats.py table --readme README.md --svg docs/benchmark-size.svg
```

`run` measures every dataset, or only those named (`nyse_trades pub_l2 ...`), and merges the results
into `bench/results.json`. Run one dataset per process if a single command must stay short.
`table --readme` rewrites the text between the README's `BENCHMARKS` markers, including the summary
lines, which are computed from the numbers. `--svg` rewrites both chart files.

What `formats.py` measures:

- **Writing.** Aura uses `aura.write(path, table)` with no options, or `aura.write_book` for book
  updates. Parquet zstd is written at pyarrow's default level and at level 19, with row groups of
  1,048,576 rows. Arrow IPC is written with zstd and uncompressed, and CSV with gzip level 6.
- **Full read.** The whole file into an Arrow table.
- **1% time-window read.** The rows between the 49.5th and 50.5th percentile of the file's time column,
  all columns, into an Arrow table. Aura uses `start=` / `end=`; Parquet uses `filters=`, which skips row
  groups by their statistics. Both row counts are checked.
- **Threads.** One thread, then `--threads` (default 3): Aura `threads=N`, pyarrow `use_threads=True`
  with N CPU and I/O threads.
- **DBN.** The trades and quotes samples are converted to `TradeMsg` / `MBP1Msg` records. The `.dbn.zst`
  is written by databento-dbn's own encoder and checked with its decoder. The same record fields are
  then written with Aura and Parquet, so all four files hold identical information. A DBN read is the
  decompressed bytes viewed as a NumPy record array.

## compare.py: the public files in detail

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

### What compare.py measures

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

## read_speed.py: the read path in depth

```bash
.venv/bin/python bench/read_speed.py prepare                  # every format of every sample, once
taskset -c 3 .venv/bin/python bench/read_speed.py run --threads 1
taskset -c 3,5,7 .venv/bin/python bench/read_speed.py run --threads 3
taskset -c 3 .venv/bin/python bench/read_speed.py core --lib A.so --lib B.so    # A/B of two C cores
taskset -c 3 .venv/bin/python bench/read_speed.py columns --lib A.so            # C decode time per column
```

Measures: `full_np` (the whole file to NumPy), `full_arrow` (to a `pyarrow.Table`), `col` (one price
column), `range` (a 1% time window, all columns, to NumPy), and for Aura alone `c_decode` and `c_scan`
(the C core with no Python work). The prepared files go to `--data` (default `build/bench-data`, which git
ignores).

## ab.py: comparing two builds of Aura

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

