# Benchmarks

Every script here writes the same table in each format, reads each file back, and checks it against the
source before anything is timed. They differ in the question they answer.

| Script | Question | Data |
| :--- | :--- | :--- |
| `formats.py` | The numbers in the top-level README: size, full reads and 1% time-window reads against Parquet, Arrow IPC, CSV.gz and DBN, on one and three threads. It also regenerates the README's tables and chart. | the nine provider samples and the four public files |
| `compare.py` | Per dataset, in more detail: write time, read time, one column, more codecs (Parquet snappy, Arrow IPC lz4), and whether each format round-trips exactly. | the four public files |
| `read_speed.py` | The read path in depth: NumPy against Arrow output, one column, time windows, the C decode and scan alone, and A/B runs of two builds of the core. | the nine provider samples |
| `ab.py` | Aura alone, between two builds of the core (write and read). | the four public files |

| `run.py` | **The driver.** One command: size, write, full decode, 1% window, one column, record iteration, order-book replay and the four book columns, Aura against Parquet (default and tuned), tparquet, DBN and DBN+zstd, on the files of a set. One results JSON. | any set file (`sets/public.json`) |
| `report.py` | Markdown tables (tparquet's style), the order-book table with its four columns, the "where Aura loses" table and the README size chart, all from the results JSON. | results JSON |
| `bookcols.py`, `book_step.c` | The four separate order-book columns (compressed size, decode cycles, in-memory bytes, replay cycles per update). Used by `run.py`. | |
| `book_values.py` | Builds a book with generated value columns (2 to 8 values per level) from an update book's own rows, for the several-values modes of `book_step.c` (docs/replay.md). | any update book |
| `mca.py` | llvm-mca reports of the replay and lane-decoder loops (`results/mca/`). | none |
| `baseline.py` | Library of `run.py`: loaders, writers (every format) and the read timers. | |
| `competitors.py` | Library of `run.py`: record iteration (records per second over data in RAM) and end-to-end book replay (file to book state after every message), with a native DBN iteration tool and one shared C replay. | |
| `floors.py` | Hard floors of one core (stores and loads per cycle, bytes per cycle from RAM, branch and load latencies). | none |

`datasets.py` loads the public files and `dbn.py` holds the DBN record mapping used by `compare.py`.

## The final measurement: run.py and report.py

```bash
export AURA_BENCH_DATA=/path/to/aura-datasets           # read-only; default ./data
python bench/run.py --set bench/sets/public.json --out bench/results/run-<date>.json \
    --ram-dir /dev/shm/aura-bench [--only t01_pub_trades ...] [--stages prepare,verify,read,records,replay,book,floors] \
    [--plugin loaders.py] [--archive DIR] [--threads 4]
python bench/report.py bench/results/run-<date>.json --out tables.md --svg docs/benchmark-size.svg
python bench/mca.py --scratch /dev/shm/aura-bench/mca      # llvm-mca reports, bench/results/mca/
```

The set is a file argument (a file for the hold-out set works the same way). `--only` takes file ids,
`--stages` leaves stages out. The run keeps itself on `--threads` physical cores (the quietest at the start; one
thread rows use one of them, the four thread rows all four), reads every file from the bytes in RAM, and writes
one JSON in which every file carries its stage log, and the top carries the command line, git commit, machine,
load average, library versions and a list of what could not be measured. The Python environment needs `numpy
pyarrow zstandard databento-dbn tparquet`; `gcc` builds the C parts and `cargo` the Rust `dbn` crate tool (without
`cargo` those rows are listed as not measured).

What each stage records: `prepare` file size and write time of every format, with Aura and tparquet read back and
compared with the source; `verify` order books against the naive reference book; `read` full, window and
one-column reads, one thread (CPU time, wall time and, for the measuring thread, user-space cycles, instructions
and branch misses from `perf_event_open`; marked incomplete when the library decoded on other threads) and four
threads (wall); `records` record iteration; `replay` end-to-end book replay; `book` the four columns (below);
`floors` the hard floors of one core. An order book entry of a set may carry its column roles in a `feed` key
(`bookfeed.py`).

The four order-book columns are never added together: **size** (compressed bytes per update), **decode** (cycles
per update from the file's bytes in RAM to the in-memory form: Aura to replay arrays, DBN+zstd to DBN records,
Parquet and tparquet to Arrow), **memory** (bytes per update of that form) and **replay** (cycles per update
applying every update and having the best bid and ask after each). The unit is one update row (one level
update = one DBN record). Batched and one by one replay are separate, labelled rows; the plain DBN loop and the
optimised DBN loop (`replay_mbo_fast`) are both kept and labelled.

Cycles are user-space only (the counters exclude the kernel): the copy of a file read from RAM by the kernel is
in the times, not in the cycle counts. The machine is shared, so every result carries the load average and the
spread of its rounds.

## Realistic replay scenarios

`scenarios.py` runs `replay_scenarios.c` (Aura replay arrays and DBN records) and `arrow_replay.c` (Arrow arrays) on the update books of a set:
best case, full output arrays, scenario 3 (a stand-in strategy between updates) in variants 3a to 3f, one pass from the file, decode once and replay
ten times, and scenario 6 (many books). `python bench/scenarios.py --set S --only IDS --files DIR --out OUT.json --scratch DIR2 --rounds 9 --core 5 --only-new`
reruns scenarios 3 and 6 into an existing results file. Scenario 6 has two layouts: identical copies in strict round robin (flattering: the same update
arrives K times in a row) and offset copies in a pseudo-random interleave (each symbol starts at a different place of the day, the order is a seeded stream).

## Data

- **Provider samples.** Nine one-day files from Tardis.dev, Crypto Lake and NYSE TAQ (trades, quotes,
  book updates, 20- and 25-level book snapshots). `formats.py fetch --data DIR` downloads them, about
  325 MB; their URLs are in `formats.py`. `read_speed.py` reads the same files (`--src`).
- **Public files the project was not tuned on.** Binance trades and best bid/offer, Bybit 500-level book
  updates and UCI household power. [datasets.md](datasets.md) has the download commands, checksums and
  licenses. They live under `$AURA_BENCH_DATA` (default `./data`).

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
gcc -O3 -std=c11 -fPIC -shared -Icsrc csrc/aura.c -o /tmp/new.so -lpthread -lm
.venv/bin/python -I bench/ab.py --lib base=/tmp/base.so --lib new=/tmp/new.so --dataset power --cpus 4 --rounds 7 --reps 2
.venv/bin/python -I bench/ab.py --lib base=/tmp/base.so --lib new=/tmp/new.so --dataset l2 --book --cpus 4
```

No `-m` flags: the library picks its instruction set at run time (`AURA_ISA` forces one, for example
`AURA_ISA=scalar`). `python/tests/isa_bench.py` times every variant against the scalar code directly.


## competitors.py: record iteration and book replay

Run by `run.py` (stages `records` and `replay`; needs `numpy pyarrow zstandard databento-dbn tparquet` in the Python
environment, `gcc`, `cargo`):

```bash
python bench/run.py --set bench/sets/public.json --out results.json --ram-dir /dev/shm/x --stages prepare,verify,records,replay
```

The `prepare` stage runs `baseline.py`'s writers (Aura with its defaults, Parquet default and tuned, tparquet, DBN) and
adds, for the six order books, a DBN order-by-order file (`bookfeed.py` documents the mapping and what it
loses). the `verify` stage replays every book through every format and compares the first 20,000 messages with the
naive book of `python/tests/book_naive.py`: the top of book and the top 25 levels (top 20 for the 20 level
file) must match exactly, and a format that does not match is not timed. the timing picks the quietest physical
core (both SMT siblings checked) for each file, pins to it, runs 7 timed rounds after a warm-up in a child
process, and repeats a batch up to three times when the spread of its rounds is above 10%; the batch with the
smallest spread is kept and every attempt's spread is in the JSON. Cycles are user-space cycles from
`perf_event_open` (one core runs only).

What is measured:

- **Record iteration**: decode the file already in RAM and fold two fields of every record into a checksum.
  A record is a trade, a quote update, one price-level update (update books; one MBO record in DBN), or one
  snapshot message (snapshot books; one row with all levels, in DBN one 'R' record plus one record per level).
  DBN is also run by `bench/dbn-iter` (Rust, `dbn` crate): its decoder, and a raw walk of the record bytes.
  The Python route for DBN views the records as a NumPy structured array (what databento's
  `DBNStore.to_ndarray()` does on a v3 file; that package is not installed here).
- **Book replay**: file to best bid and ask (price, size) after every message, and to the top 25 levels per
  side. One plain C replay (flat arrays by price tick, `replay.c`) is shared by Parquet, tparquet and DBN;
  Aura's decoder produces the book itself. The competitor replay writes into a reused 4,096 message buffer;
  Aura materialises every message's levels, because its API has no streaming book read.
- Aura's side lives in the three functions between the `AURA ADAPTER` markers in `competitors.py`, run on the
  public API of the commit named in the results (`aura_label`), and is meant to be run again unchanged except
  for those functions.

- **DBN loops** (stage `replay`, update books): the best bid and ask replay on DBN
  records from RAM with the plain shared loop and with `replay_mbo_fast` (no side branch, one rare branch for a
  record that beats or empties the best, an 8 record AVX2 check against the best at the start of the batch),
  and end to end from the zstd file (read, decompress, replay). The optimised loop is verified against the naive
  book like every other replay and works on DBN's 56 byte records only; Parquet and tparquet use the plain loop.
- Report tables: `python bench/competitors_report.py bench/results/competitors-iteration-replay.json bench/results/floors-<cpu>.json`.
- Caveats: the machine is shared (load average 10 to 24 during the runs), so many cells carry a spread above 10%
  (marked `*` in the report); the DBN order-by-order files are large and live on a disk, so `time` reads them once
  into the page cache first; the L3 latency of `floors.c` is disturbed by the other jobs (its minimum over
  rounds is in the JSON).

Results: `bench/results/competitors-iteration-replay.json` (every number with its command, commit, machine,
load average before and after, and where the files were) and `floors-<cpu>.json`.
