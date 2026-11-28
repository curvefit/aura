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
| `csrc/aura.c`, `csrc/aura.h` | The codec: one C11 file, no dependencies. |
| `python/aura/` | Python binding (ctypes). Type mapping, Arrow and pandas input, order-book helpers. |
| `python/tests/` | Python tests. `capi.py` and `test_core.py` drive the C API directly. |
| `src/`, `examples/`, `tests/` | Rust binding, command-line tool, examples and tests. |
| `docs/SPEC.md` | The file format. |
| `bench/` | Benchmarks against Parquet, Arrow IPC, CSV.gz and DBN on public data; `formats.py` regenerates the README's tables and chart. See [bench/README.md](bench/README.md). |

## Building and testing

```bash
pip install -e ".[dev]"
python -m pytest python/tests

cargo fmt --check
cargo clippy --all-targets -- -D warnings
cargo test --release
```

Run from a checkout, the Python package compiles the core on first import and again whenever
`csrc/aura.c` changes. To run the tests against your own build of the core, for example with sanitizers,
point `AURA_LIB` at it:

```bash
gcc -O1 -g -std=c11 -fPIC -shared -fsanitize=address,undefined -fno-sanitize-recover=undefined \
    -mavx2 -mbmi2 -mpopcnt -mpclmul -Icsrc csrc/aura.c -o /tmp/libaura_san.so -lpthread -lm
AURA_LIB=/tmp/libaura_san.so LD_PRELOAD="$(gcc -print-file-name=libasan.so)" \
    ASAN_OPTIONS=detect_leaks=0 PYTHONMALLOC=malloc python -m pytest python/tests
```

The `-m` flags are for x86-64 (the AVX2 kernels). On arm64/aarch64 leave them out: NEON needs no flag. Add
`-DAURA_NO_SIMD` (and no `-m` flags) for the portable C code on any CPU.

### SIMD kernels

The core has AVX2 kernels for x86-64 and NEON kernels for arm64/aarch64 next to the portable C code. A
kernel must give exactly the result of the portable code, for any input, including damaged files.
`python/tests/test_simd.py` builds the core with and without its SIMD kernels, writes and reads the same
tables through both, and compares the bytes; CI runs it on x86-64, Linux arm64 and macOS arm64. To build
without SIMD: `AURA_NO_SIMD=1` for `cargo` and `pip install`, `-DAURA_NO_SIMD` for a compiler command.

## Changes

- A change to what the writer puts in a file, or to what the reader accepts, is a format change. Update
  `docs/SPEC.md` in the same commit and, if old readers could misread the new files, raise
  `AURA_VERSION`.
- Every fix needs a test that fails without it. Round-trip tests compare values bit for bit, and types,
  nulls and column order as well.
- The reader must never trust a file. Lengths, counts and offsets read from disk are checked before they
  are used.
- Keep commits small and say in the message what changed and why.
