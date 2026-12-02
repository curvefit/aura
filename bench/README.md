# Benchmarks

Every script here writes the same table in each format, reads each file back, and checks it against the
source before anything is timed. They differ in the question they answer.
How the read gets its speed, cycle by cycle, and every case where Aura loses: [docs/performance.md](../docs/performance.md).

| Script | Question | Data |
| :--- | :--- | :--- |
| `read_speed.py` | The read path in depth: NumPy against Arrow output, one column, time windows, the C decode and scan alone, and A/B runs of two builds of the core. | the nine provider samples |
| `ab.py` | Aura alone, between two builds of the core (write and read). | the four public files |

| `run.py` | **The driver.** One command: size, write, full decode, 1% window, one column, record iteration, order-book replay and the four book columns, Aura against Parquet (default and tuned), tparquet, DBN and DBN+zstd, on the files of a set. One results JSON. | any set file (`sets/public.json`) |
| `report.py` | Markdown tables (tparquet's style), the order-book table with its four columns, the "where Aura loses" table and the README size chart, all from the results JSON. | results JSON |
| `bookcols.py`, `book_step.c` | The four separate order-book columns (compressed size, decode cycles, in-memory bytes, replay cycles per update). Used by `run.py`. | |
| `book_values.py` | Builds a book with generated value columns (2 to 8 values per level) from an update book's own rows, for the several-values modes of `book_step.c` (docs/replay.md). | any update book |
| `mca.py` | llvm-mca reports of the replay and lane-decoder loops (`results/mca/`), and of the loops of the calls for backtest logic (the pack of the changed rows, the running sum behind the message of each row, the per-message and at-times calls); `--only LABEL ...` runs some targets. | none |
| `baseline.py` | Library of `run.py`: loaders, writers (every format) and the read timers. | |
| `competitors.py` | Library of `run.py`: record iteration (records per second over data in RAM) and end-to-end book replay (file to book state after every message), with a native DBN iteration tool and one shared C replay. | |
| `floors.py` | Hard floors of one core (stores and loads per cycle, bytes per cycle from RAM, branch and load latencies). | none |

`datasets.py` loads the public files and `dbn.py` holds the DBN record mapping.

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

## The competitor set

`fmtset.py` holds one writer and one set of readers per format; `run.py` writes every line, reads it back with its own reader and compares it with the
source bit for bit before anything is timed. The lines: Parquet (pyarrow default, snappy), **Parquet zstd 19** (the headline Parquet; every "x Parquet" ratio and
the size chart use it), Parquet zstd 19 tuned (per-column encodings chosen by trial, 65,536-row groups), Parquet zstd 3 tuned (write-time context), tparquet at its
strongest setting (pcodec level 12, zstd 22), CSV.gz at level 6 and 9, CSV.zst 19, Arrow IPC with zstd 19 and uncompressed, Vortex (default and compact, optional:
`pip install vortex-data==0.95.0`), ORC zstd, Lance (optional: `pip install pylance==15.0.0`), and DBN, DBN+zstd (Databento's encoder, zstd level 3) and DBN+zstd 19
where a record mapping exists. A format whose package is not installed is skipped with one line. `access.py` adds random access (1,000 random rows) and a
filtered scan. Vortex and Lance start runtime threads, so their writers and exactness reads run in a forked child (`fmtset.isolated`): the timing loops fork,
and a child does not inherit another process's threads.

## Random rows and block size

`aura.read(rows=...)` decodes every block that holds an asked row, whole, and takes the rows: a column of a block is one entropy stream and a book block is
replayed from its first message, so a block cannot be decoded in part. The cost of a read by row numbers is therefore the decode of the blocks it touches, and
1,000 random rows of a file of a few million rows touch all of them. Measured on four public files (commit 12e9f9e, AMD Ryzen 7 5800X, files in RAM, one
pinned core, median of 7 interleaved runs; the machine was shared, load average 17 to 19, so single numbers move by 10% or more between runs):

| file (rows) | block size | file bytes | blocks touched | 1,000 rows, ms | decode of those blocks alone, ms | 1,000 rows, 4 threads, ms |
|---|---:|---:|---:|---:|---:|---:|
| t01 trades (1,947,444) | 65,536 | 4,326,634 | 30 of 30 | 23.2 | 25.4 | 12.9 |
| | 16,384 | 4,428,751 (+2.4%) | 119 of 119 | 26.0 | 24.7 | 9.8 |
| | 4,096 | 4,770,265 (+10.3%) | 416 of 476 | 24.6 | 26.1 | 7.7 |
| t03 book updates (5,853,409) | 65,536 | 11,680,388 | 23 of 23 | 92.7 | 84.4 | 52.8 |
| | 16,384 | 11,777,926 (+0.8%) | 47 of 47 | 75.3 | 75.8 | 43.7 |
| | 4,096 | 12,326,003 (+5.5%) | 183 of 185 | 75.2 | 69.1 | 25.2 |
| t12 book updates (3,943,331) | 65,536 | 10,873,160 | 16 of 16 | 54.3 | 56.7 | 32.1 |
| | 16,384 | 10,938,513 (+0.6%) | 41 of 41 | 58.2 | 49.7 | 23.3 |
| | 4,096 | 11,969,438 (+10.1%) | 161 of 163 | 51.6 | 51.9 | 16.6 |
| t07 snapshots, 104 columns (200,000) | 65,536 | 3,854,543 | 4 of 4 | 79.7 | 74.1 | 40.3 |
| | 16,384 | 4,201,958 (+9.0%) | 13 of 13 | 98.0 | 82.9 | 41.8 |
| | 4,096 | 5,332,265 (+38.3%) | 49 of 49 | 82.6 | 78.9 | 35.0 |

"Decode of those blocks alone" calls the block decoder on each touched block into buffers that are reused, with no result built. What the table says:

- At the default block size the read is within 10% of the decode of the blocks it touches (from 9% under to 10% over, which is the noise of this
  machine); in two rows at 16,384 it is 17% and 18% over. It cannot be faster than that decode.
- Smaller blocks did not make 1,000 random rows cheaper on one thread, because the rows still touch nearly every block; they made the file 1% to 38% larger.
  With four threads smaller blocks helped the two books (more blocks to spread over the threads), not the wide table.
- A smaller block size pays for random rows only when the rows asked for leave most blocks untouched: far fewer rows than the file has blocks, or rows that
  lie close together. The default stays 65,536.
- A format that can address single values wins this read: in the same harness run Vortex (default) took 5.2, 16.4, 9.3 and 14.4 ms on the four files where
  Aura took 23.9, 84.3, 61.2 and 71.5 ms (4.6x, 5.1x, 6.6x and 5.0x), Vortex compact 19.0, 74.8, 45.5 and 54.9 ms, Parquet zstd 19 between 89 and 1,108 ms.
- One column of 1,000 rows costs the decode of that column in the touched blocks: 1.4 ms (t01, a flag column), 55.0 and 37.1 ms (a quantity column of the
  two books, which replays the book) and 2.0 ms (t07) in that run.

## Realistic replay scenarios

`scenarios.py` runs `replay_scenarios.c` (Aura replay arrays and DBN records) and `arrow_replay.c` (Arrow arrays) on the update books of a set:
best case, full output arrays, scenario 3 (a stand-in strategy between updates) in variants 3a to 3f, one pass from the file, decode once and replay
ten times, and scenario 6 (many books). `python bench/scenarios.py --set S --only IDS --files DIR --out OUT.json --scratch DIR2 --rounds 9 --core 5 --only-new`
reruns scenarios 3 and 6 into an existing results file. Scenario 6 has two layouts: identical copies in strict round robin (flattering: the same update
arrives K times in a row) and offset copies in a pseudo-random interleave (each symbol starts at a different place of the day, the order is a seeded stream).

The calls for backtest logic (docs/replay.md, "Calls for backtest logic") are measured twice. `book_step.c` times each call alone, as
modes next to the batched call (`python bench/book_step.py --scratch DIR BOOK.aura --rounds 9`): `per message: book_messages`, `changed rows:
book_changes` (also levels only, and with the message of each row) and `at times: book_at` (an ask every 8 messages and every message, the clock
being the message number). `replay_scenarios.c` has them as the `aura_lib` lines of scenarios 3c, 3d and 3f, with and without the strategy,
next to the caller-side loops they replace: `python bench/replay_scenarios.py --scratch DIR BOOK.aura --dbn RECORDS.dbn --rounds 5 --only
s3c,s3d,s3f --json OUT.json`. `--only` takes prefixes of `scenario:format` (`s3f_ask_1s:aura_lib`); `--ts-unit-ns N` states the time column's
unit when the DBN records are those of another book (3f needs it). Scenario 6 with offsets (`--only s6_many_books_offsets`) also runs the forms
behind docs/replay.md, "Many symbols in one pass": per-symbol arrays with prefetch, one merged stream of (symbol, index, size) records, merged
index and size arrays with a header per message (with and without prefetch), and the optimised DBN loop over one merged record stream (built
only up to 4 GiB); every form is checked against the same symbols replayed one after another.

## Data

- **Provider samples.** Nine one-day files from Tardis.dev, Crypto Lake and NYSE TAQ (trades, quotes,
  book updates, 20- and 25-level book snapshots). The download commands, about 325 MB, are in
  [datasets.md](datasets.md). `read_speed.py` reads the same files (`--src`).
- **Public files the project was not tuned on.** Binance trades and best bid/offer, Bybit 500-level book
  updates and UCI household power. [datasets.md](datasets.md) has the download commands, checksums and
  licenses. They live under `$AURA_BENCH_DATA` (default `./data`).

The files belong to their providers and are not in this repository.

## Setup

```bash
python3 -m venv .venv
.venv/bin/pip install -r bench/requirements.txt              # numpy pyarrow zstandard databento-dbn tparquet; Vortex and Lance are optional
cargo build --release -j3          # optional: the Python package builds the C core itself on first use
```

The scripts import Aura from this checkout's `python/`. Run
them with `python -I` when the data directory is not trusted, so it stays off the import path.

## Method common to all of them

- **Pinning.** Pin the process with `taskset` to as many cores as threads. The machine the published
  numbers come from is shared, and the libraries' defaults would use every core.
- **Interleaving.** Formats are timed round robin within each run after an untimed warm-up, so slow
  drift of the machine hits every format alike. The median over the runs is reported.
- **Warm cache.** The page cache is warm for every read.
- **Clocks.** `run.py` and `read_speed.py` report process CPU time on one thread, which on a busy
  machine is much steadier than wall time, and wall time on several threads, where CPU time would add
  the threads up. Both keep the other clock in their JSON. `ab.py` reports wall time.
- **Allocator.** `read_speed.py` sets glibc's malloc to keep freed memory, so no reader pays for faulting
  in fresh pages on every run.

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
