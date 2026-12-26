# Contributing

Bug reports and patches are welcome.

## Reporting a bug

The most useful report is a file or a few lines of code that show the problem:

- a script that writes a table and reads back something different, or
- an `.aura` file that crashes or is misread, with the version that wrote it (`aura --version`,
  `aura.__version__`).

Say what you expected and what you got. A wrong round trip or a crash on any input, including a damaged
file, is always a bug.

## Layout

| Path | What it is |
| :--- | :--- |
| `csrc/aura.h` | The public C API. |
| `csrc/aura.c`, `csrc/core/` | The codec in C11 with GCC/Clang builtins, no dependencies: `aura.c` is a unity file that includes the modules under `core/` (see below). |
| `tools/amalgamate.py` | Writes the single-file core for distribution (`dist/aura.c` and `dist/aura.h`). |
| `python/aura/` | Python binding (ctypes). Type mapping, Arrow and pandas input, order-book helpers. |
| `python/tests/` | Python tests. `capi.py` and `test_core.py` drive the C API directly. |
| `src/`, `examples/`, `tests/` | Rust binding, command-line tool, examples and tests. |
| `docs/SPEC.md` | The file format. |
| `bench/` | Benchmarks against Parquet, Arrow IPC, CSV.gz and DBN on public data; `run.py` measures and `report.py` writes the tables and the chart. See [bench/README.md](bench/README.md). |

### The C core

The core is one translation unit: every function is `static`, and the speed depends on inlining across
modules, so the modules are not compiled on their own. `csrc/aura.c` includes `core/internal.h` (feature macros,
system and SIMD headers, constants, the types more than one module uses, and the few declarations a module needs
before the module that defines them) and then the modules in this order; a module may call only the modules
before it and what `internal.h` declares. Each module starts with a comment saying what it holds, what it may
call and which sections of `docs/SPEC.md` it implements.

| Module | What it holds |
| :--- | :--- |
| `util.c` | Dependency masks, wrapping math, tick conversion, the byte writer and reader, bit streams, the histogram hash table. |
| `isa.c` | Instruction-set dispatch (`AURA_ISA`), BMI2 bit scatter / gather. |
| `checksum.c` | CRC-32. |
| `rans.c` | Frequency tables and the rANS symbol coders. |
| `lane_encode.c`, `lane_decode.c` | The lane modes (SPEC section 6). |
| `simd.c` | Prefix sums, prefix XOR, bitmaps and the output strips of the reader. |
| `book.c` | Order books, the writer's side: the level table of a block, level numbers and their modes 2 and 3, state items, the writer's book between blocks. |
| `schema.c` | Schema building, validation and column dependencies. |
| `predictors.c` | Predictors, contexts and the block context builder. |
| `planner.c` | AUTO planning and the scale probes the bindings use. |
| `block_encode.c` | Exceptions and `encode_block`. |
| `book_replay.c` | Order books, the reader's side: level table and starting book, level numbers, the sizes of every row, the replay arrays and their apply (docs/replay.md), the depth view. |
| `block_decode.c` | `decode_block`, its scratch and the depth sinks; `decode_block_isa` picks the pass. |
| `threading.c` | The persistent thread pool and the per-thread decode scratch. |
| `writer.c` | The container writer (`AuraWriter`), string dictionary encoding, and the file of a writer on a path (hidden temporary file, sync, rename). |
| `typed_writer.c` | The typed writer (`aura_writer_open` / `aura_writer_write_named`): columns by name and logical type, the representation step, conversion to lanes. |
| `book_input.c` | Order books through the typed writer: roles stated or found, messages, the wide fold, derived columns (docs/SPEC.md 7.9). |
| `container.c` | Container parsing, file open (and why it failed), metadata, dictionaries, the time column's order. |
| `reader.c` | The stored-form read paths (`aura_file_read_blocks`, the depth view, replay arrays), text materialization, the block buffer and the scanner. |
| `read_surface.c` | The read surface of the bindings: `aura_read` / `aura_scan_*` (typed outputs in buffers the result owns), time windows, file facts. |
| `row_filter.c` | The row filter of `aura_read` / `aura_scan_*` (`where`): values converted to each column's type, rows matched per block. |

On x86-64 the unity file includes the decode modules (`predictors.c`, `simd.c`, `lane_decode.c`, `book_replay.c`,
`block_decode.c`) a second time at its end, compiled for AVX2 (`#pragma GCC target`, `#pragma clang attribute`): `core/decode_names.h`
renames their functions to `name_avx2_pass`, and `decode_block_isa` runs that pass when the variant in use is avx2 or
avx512, the baseline pass otherwise (`AURA_ISA=scalar`). So ordinary loops of the decode path use AVX2 without any
`-m` flag. Types, data, hand-written kernels and the encoder-only functions of `predictors.c` sit inside
`#ifndef AURA_VARIANT` and exist once;
a new function in one of them must be added to `decode_names.h` (the second pass fails to compile otherwise).

Every build compiles `csrc/aura.c` (with `-Icsrc`). For a single file to drop into another project, run
`python3 tools/amalgamate.py`: it inlines every quoted include and writes `dist/aura.c` (self-contained; `dist/`
is not committed) and a copy of `aura.h` beside it. CI builds that file with gcc and clang (`-Wall -Wextra
-Werror`) and runs the Python tests against it.

## Building and testing

```bash
pip install -e ".[dev]"
python -m pytest python/tests

cargo fmt --check
cargo clippy --all-targets -- -D warnings
cargo test --release

# the Parquet port and revert, and the Rust CLI against the Python package
cargo clippy --all-targets --features parquet -- -D warnings
cargo test --release --features parquet && cargo build --release --features parquet
AURA_EXPECT_CLI=1 python -m pytest python/tests/test_port_revert.py
```

Run from a checkout, the Python package compiles the core on first import and again whenever
any file under `csrc/` changes. To run the tests against your own build of the core, for example with sanitizers,
point `AURA_LIB` at it:

```bash
gcc -O1 -g -std=c11 -fPIC -shared -fsanitize=address,undefined -fno-sanitize-recover=undefined \
    --param=asan-use-after-return=0 -Icsrc csrc/aura.c -o /tmp/libaura_san.so -lpthread -lm
for isa in scalar avx2; do  # every variant the CPU has: scalar, avx2, avx512 (x86-64); scalar, neon (arm64)
    AURA_ISA=$isa AURA_LIB=/tmp/libaura_san.so LD_PRELOAD="$(gcc -print-file-name=libasan.so)" \
        ASAN_OPTIONS=detect_leaks=0 PYTHONMALLOC=malloc python -m pytest python/tests
done
```

`--param=asan-use-after-return=0` keeps ASan's fake stack (32-byte aligned frames) away from the AVX-512
kernels' 64-byte stack columns.

### Fuzzing the reader

`tests/fuzz/fuzz_hostile.c` reads files nobody vouches for. It takes small valid files, changes bytes in them
(flips, boundary values, cuts, inserts, bytes of another file, with extra weight on the header and the trailer)
and reads every result through the whole read surface of a core built with ASan + UBSan: open with and without
CRC verification, the file facts, `aura_read` in the table, levels and depth views with time windows and row
filters, `aura_scan_*`, the replay arrays with one and with several values per level, the batched applies and the
inline steps on them, and the stored-form block
and depth reads. On every file that opens it reads the notes area and the plan (`aura_file_notes`,
`aura_file_plan`, the plan's text parsed back to the same plan), gives the plan text parser text nobody vouches
for (the file's plan text with bytes and words changed, and the plan text stored in the file), and writes its
own small table with every plan the parser accepts: the file must read back value for value. It also checks that
every buffer a result hands out is as long as the result says. A sanitizer
report, a result that would mislead a binding, or a read of more than 30 seconds stops the worker and saves the
input. One command from the repository root builds it (gcc by default, `CC=clang` for clang), makes the seeds and
runs it:

```bash
tests/fuzz/run.sh 600 avx2 4     # seconds, AURA_ISA, worker processes; exit status 1 when something was found
tests/fuzz/run.sh 600 scalar 4
```

The seed files are not in the repository: `tests/fuzz/make_seeds.py` writes them (70 files, 1.7 MB) from the test
suite's generators, so they change with the format. A run is repeatable: worker `w` uses seed number
`AURA_FUZZ_SEED + w` (default 1), and the same number gives the same inputs and read options in the same order.
A saved input is named `<why>-s<seed number>-e<execution>`; `fuzz_hostile --file <seed number> <input>` reads it
again with that execution's options. Work files go to `build/fuzz/` (`AURA_FUZZ_DIR`).

A finding is fixed in the reader with a check that fails cleanly, and gets a test that fails without the fix: a
test in `python/tests/`, or the input itself (minimised) as `tests/fuzz/regress/<name>.bin`, which `run.sh`
reads before every run.

### Reference files

`tests/reference/` holds small `.aura` files, the synthetic inputs they were written from and the outputs a read of
them gives (tables, time-window and row reads, an order book's replay arrays and best prices, the files a reader must
refuse): one case per format feature, with a coverage table of the format's items in its `README.md`. They are what a
second implementation of the format must reproduce. `python/tests/test_reference.py` and `tests/reference.rs` check
that the writer still gives those bytes and the reader those outputs; a failure says which case changed.

They change when the format changes (bump `AURA_VERSION` and update `docs/SPEC.md` first) or when the writer makes
other choices for the same input (a planner or coder change: no version bump). Then regenerate and commit the folder:

```bash
python3 tools/make_reference.py tests/reference
```

The generator makes every input from fixed seeds, so its output does not depend on the machine, the instruction set
or the number of threads. `tools/aura_walk.py FILE` lists the format features a file holds, walking its bytes by
`docs/SPEC.md` alone (the coverage table is made with it).

### Continuous integration

Two workflows run on GitHub's standard hosted runners.

- `ci.yml`, the fast set, runs on every push to `main` and every pull request (target: under 10 minutes):
  build and tests on Linux x86-64, Linux arm64 and `macos-latest` (Apple Silicon) with the Rust and Python
  bindings, gcc and clang with `-Werror`, the single-file build, `cargo fmt` and clippy, and one sanitizer build
  (ASan + UBSan, x86-64, AVX2) so a memory error stops a pull request. A 30-second run of the hostile-file
  fuzzer (see "Fuzzing the reader" above) is a job of its own. It also prints the size of the Python
  package against its soft cap (`tools/python_line_cap.py`: warns above 6,000 lines, would fail above 6,500;
  warn only for now, set `ENFORCE = True` in that file to make it fail).
- `slow.yml`, the slow set: the other sanitizer builds (x86-64 scalar and three on arm64), the hostile-file tests
  under sanitizers, the hostile-file fuzzer for 10 minutes per instruction set (x86-64; a finding fails the job
  and its inputs are uploaded as an artifact), the whole suites on the scalar code and every instruction-set comparison, the order-book
  sweep, wheels and a benchmark smoke run (`bench/run.py --only t01_pub_trades`, no timing claims). It runs
  nightly on `main`, by hand, and on a pull request that carries the label `run-slow`.

To run the slow set on a branch before merging (for example after a format change): add the label `run-slow` to
the pull request (each later push runs it again), or run `gh workflow run slow.yml --ref <branch>` (Actions >
Slow > Run workflow). The by-hand route needs `slow.yml` to be on `main` already. A format change should have a
green slow run before it is merged.

### Instruction sets

One build of the core holds every instruction-set variant of its CPU family: scalar, AVX2 and AVX-512 on
x86-64, scalar and NEON (with the CRC32 and PMULL instructions where the CPU has them) on arm64/aarch64. The
kernels of a variant carry target attributes, so no `-m` flag is needed; a plain `cc -std=c11 -O2 csrc/aura.c`
gives a library that picks the best variant the CPU has when it is first used. `AURA_ISA=scalar|avx2|avx512|neon`
forces one (an unknown or unavailable name makes every open fail with `AURA_ERR_ISA`); `aura_simd()` and
`aura bench` name the variant in use.

A kernel must give exactly the result of the scalar code, for any input, including damaged files.
`python/tests/test_isa.py` (and `tests/isa.rs` for the Rust binding) writes the same tables under every
variant the machine runs, requires byte-identical files, and reads every file under every variant;
`python/tests/isa_bench.py` times the variants against each other. CI runs them on x86-64, Linux arm64 and
macOS arm64 (`test_isa.py` and `tests/isa.rs` in the fast set; the scalar re-runs of the whole suites and the timing in the slow set).

## Changes

- A change to what the writer puts in a file, or to what the reader accepts, is a format change. Update
  `docs/SPEC.md` in the same commit and raise `AURA_VERSION`; files of
  older versions are refused with an error that says to re-encode (no compatibility paths before 1.0).
- Every fix needs a test that fails without it. Round-trip tests compare values bit for bit, and types,
  nulls and column order as well.
- The reader must never trust a file. Lengths, counts and offsets read from disk are checked before they
  are used.
- Keep commits small and say in the message what changed and why.
