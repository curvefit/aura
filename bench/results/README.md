# Phase 0 baseline results

The "before" numbers of the cleanup run. Later work is compared against these.

| File | What |
| :--- | :--- |
| `aura-baseline-phase0.json` | Aura on the public tuning files: size, write time, round-trip exactness, full / 1% window / one-column reads, book replay (top of book and full depth). |
| `competitors-phase0.json` | The same files in Parquet (pyarrow defaults, and tuned), DBN (plain and zstd; only where a DBN schema fits the data) and tparquet (its default writer settings): size, write time, the same reads. |

Both cover the 21 public tuning files of `bench/sets/public.json` only.

## How they were made

- Aura commit: `3d33ab83dab264880535e48f17359f49cc9889ee` (origin/main at the time). The Python package built the C core from source on import (`cc -O3`, its default SIMD flags); `cargo build --release -j4` was also run.
- Machine: AMD Ryzen 7 5800X (8 cores / 16 threads), 125 GB RAM, Linux 7.2.11. The box was shared with other jobs; every timing batch records the 1-minute load average before and after (`load_average` in the Aura file).
- Libraries: pyarrow 26.0.1, databento-dbn 0.75.0, tparquet 1.0.0 (commit 788721b, built from source), numpy 2.5.5, Python 3.14.
- Files lived in `/dev/shm` (RAM), page cache warm. Source data: `$AURA_BENCH_DATA` (see `bench/datasets.md`), rows limited as in the set file.
- Timing: median of 5 runs after a warm-up, formats interleaved. "1t" is one pinned core (`os.sched_setaffinity`, core 2) with single-threaded readers (Aura `threads=1`, pyarrow `use_threads=False`), headline = process CPU time. "mt" is 4 cores with each library's default threading (Aura `threads=0`, pyarrow with 4 CPU and I/O threads), headline = wall time. Both clocks are in the JSON.
- Aura: `aura.write(path, table)` with defaults; update-book files through `aura.write_book(path, table)`; book snapshot tables through `aura.write` (default folding). Parquet default: `pq.write_table(t, path)`. Parquet tuned: zstd level 3, 65,536-row row groups, byte-stream-split on float columns, dictionary on the rest. tparquet: `tparquet.write_table(t, path)`. DBN: records built from a per-file field mapping (`dbn` in the set file), prices at 1e-9, sizes at the smallest exact power of ten; columns without a DBN field are dropped (listed in `dbn_note`); the DBN "full read" is the (decompressed) record array, not Arrow columns.
- Reads: full = file to Arrow table; window = the middle 1% of rows by time (Aura `start=`/`end=`, Parquet row-group filters; tparquet has no filter pushdown, so the harness reads the time column and then the covering row groups; DBN reads everything then slices); column = the first float64 column (else the first integer column that is not the time column).
- Book replay: `aura.read(path, depth=1)` and `depth=K` (K = 64 for update books, the number of levels for snapshot tables), file to arrays, rows/s counts the update rows (or snapshot rows) of the file.

## Reproduce

```bash
export AURA_BENCH_DATA=/path/to/aura-datasets
python3 -m venv v && v/bin/pip install numpy pyarrow zstandard databento-dbn "./tparquet/python[pyarrow]"
cargo build --release -j4
PYTHONPATH=python taskset -c 9-12 v/bin/python bench/baseline.py prepare --sets bench/sets/public.json --scratch /dev/shm/x --out out.json
PYTHONPATH=python v/bin/python bench/baseline.py time --sets bench/sets/public.json --scratch /dev/shm/x --out out.json --core 2 --mt-cores 1,2,3,5
```

`prepare` writes every format and checks Aura's round trip; `time` adds the timings (it waits for the 1-minute load to fall below 10, at most 40 minutes, then runs anyway).

In the JSON files the name of the last text column of the NYSE quote file (`t14_nyse_bbo`) is replaced by `last_text_column`, and the data path by `$AURA_BENCH_DATA`.
