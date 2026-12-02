# Rules for agents and contributors

Aura is a columnar file format for market data. These rules hold for every change, by a person or an
agent. Build, test and layout details are in [CONTRIBUTING.md](CONTRIBUTING.md); the format is in
[docs/SPEC.md](docs/SPEC.md).

## Ground rules

1. **The format lives in the core only.** Bindings convert types and call the core's API, nothing else.
   No encodings, metadata keys, planning or file logic (such as atomic writes) in Python or Rust
   bindings. The Python package is a thin wrapper of a few hundred lines.
2. **Specialize by data shape, never by source.** Order books, trades and quotes can get specialized
   handling, but it lives in the core, is chosen automatically and stays invisible to the user. Nothing
   may be keyed to a provider, a dataset or a specific column name.
3. **Decode stays simple and fast.** Encode can be heavy while it discovers a plan, and must be fast
   once a plan is known or saved.
4. **Bit-exact or it does not ship.** Every file reads back exactly as written: names, order, types,
   values (floats bit for bit) and nulls. Every binding must write byte-identical files for the same
   input.
5. **Never claim what you did not run.** Every number, test result and "it works" comes from real
   output, and every benchmark is reproducible: record its exact command, commit, machine and data. If
   something cannot be run, say so. Never guess.
6. **Versions.** Until v1.0 the format may change with a version bump; from v1.0 on, improvements ship
   as new versions and every version stays readable.
7. **Spec and code change together.** Any change to the format updates `docs/SPEC.md` in the same
   commit.
8. **Input data is read-only.** Never modify, move or delete source datasets or benchmark data.
   Outputs go to a scratch folder.
9. **Debuggable output.** Long jobs print clear progress and status, so a failure shows where and why
   it happened.

## What follows from them

- No constants fitted to data. Tick size, depth, price scale, window size and similar values are
  measured at encode time and stored in the file. Fixed numbers come only from hardware (cache sizes,
  SIMD widths, the strip length), each with a comment saying why.
- A relationship between columns earns a place in the planner only if it holds for market data in
  general, the encoder can verify it per block and record that it holds, the reader gains from it, and
  the reader falls back cleanly to the plain path when it does not hold.
- A wrong plan may only cost size, never data.
- The reader never trusts a file: lengths, counts and offsets read from disk are checked before use.
- The instruction set never changes a byte: a file written with any SIMD variant reads identically
  with every other, and the scalar path is always available.
- Every fix needs a test that fails without it.

## Where things are and how to run them

- Build and test: `pip install -e ".[dev]"`, `python -m pytest python/tests`, `cargo fmt --all --check`,
  `cargo clippy --all-targets -- -D warnings`, `cargo test --release`. Run both test suites again with
  `AURA_ISA=scalar` (the instruction set is chosen at run time). Sanitizer build: see CONTRIBUTING.md.
- The core is C11 with GCC/Clang builtins, one translation unit: `csrc/aura.c` includes the modules in
  `csrc/core/`. The format is `docs/SPEC.md`; the replay API is `docs/replay.md`.
- Benchmarks: `python bench/run.py --set bench/sets/public.json --out <results.json> --ram-dir <folder in RAM>
  [--only <file id>]`, then `bench/report.py` for the tables. Details and the public data are in
  `bench/README.md` and `bench/datasets.md`.
- CI: `ci.yml` is the fast set on every push and pull request; `slow.yml` is the slow set (nightly, by hand with
  `gh workflow run slow.yml --ref <branch>`, or on a pull request labelled `run-slow`). Run the slow set before
  merging a format change. See "Continuous integration" in CONTRIBUTING.md.
- The Python package has a soft size cap, checked by `tools/python_line_cap.py` (warn only).
- Reference files for a second implementation: `tests/reference/` (inputs, `.aura` files, expected outputs, a
  coverage table), checked by `python/tests/test_reference.py` and `tests/reference.rs`; regenerate with
  `python3 tools/make_reference.py tests/reference` after a format change or a change of the writer's choices
  (CONTRIBUTING.md, "Reference files").
- Replay calls for backtest logic (step through a book message by message or row by row): `docs/replay.md`
  (Python `aura.read(path, replay=True)` and `aura.ReplayBook`, Rust `File::replay`).
- Reading by row numbers: `aura.read(path, rows=[...])` (Rust `ReadBuilder::rows`); only the blocks holding those
  rows are decoded.
- Cold-cache order-book replay from a real disk: `bench/cold_read.py` (its docstring has the command).
- Opening a file: the path must be a regular file; a file that shrinks while it is open can still raise `SIGBUS`
  (`docs/SPEC.md`, section 3.10).
- Order-book roles (time, side, price, quantity, snapshot flag) are stated by the caller or found without
  ambiguity from values, then names; otherwise writing the book is an error naming what to state
  (`docs/SPEC.md`, section 7.9; `aura.suggest_book` shows the decision, `aura.info` marks roles stated or found).
- Wide snapshot tables (one price and one quantity column per level) are plain columns by default; the book
  form is an opt-in (`AURA_W_FOLD_SNAPSHOTS`, Python `fold=True`, CLI `--fold`): smaller, slower to read.
