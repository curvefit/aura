"""Build and run bench/book_step.c (applying an Aura book file's updates in memory: batched, one by one with the
inline step of aura.h, apply only; DBN records through bench/replay.c's loops) on the quietest physical core.

    python bench/book_step.py --scratch /dev/shm/x BOOK.aura [--dbn RECORDS.dbn] [--rounds 7] [--cc gcc]

The core is built as the Python package builds it (-O3 -std=c11, no instruction-set flags: the variant is chosen
at run time), the program with -O2 -march=native, the flags a caller's own loop would use. Prints the program's
table with the commit, the compiler, the core and the load average. Keep the files in RAM (/dev/shm) for numbers
that do not depend on the disk."""

from __future__ import annotations

import argparse
import pathlib
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import machine  # noqa: E402

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("book")
    ap.add_argument("--scratch", required=True)
    ap.add_argument("--dbn")
    ap.add_argument("--rounds", type=int, default=7)
    ap.add_argument("--cc", default="gcc")
    a = ap.parse_args()
    scratch = pathlib.Path(a.scratch)
    scratch.mkdir(parents=True, exist_ok=True)
    obj, exe = scratch / f"aura_{a.cc}.o", scratch / f"book_step_{a.cc}"
    subprocess.run([a.cc, "-O3", "-std=c11", "-c", str(ROOT / "csrc" / "aura.c"), "-o", str(obj)], check=True)
    subprocess.run([a.cc, "-O2", "-march=native", "-Wall", "-Wextra", f"-I{ROOT / 'csrc'}", "-o", str(exe),
                    str(HERE / "book_step.c"), str(obj), "-lpthread", "-lm"], check=True)
    cores, busy = machine.pick_cores(1)
    cmd = ["taskset", "-c", str(cores[0]), str(exe), a.book, "--rounds", str(a.rounds)]
    if a.dbn:
        cmd += ["--dbn", a.dbn]
    commit = subprocess.run(["git", "rev-parse", "--short", "HEAD"], cwd=ROOT, capture_output=True, text=True).stdout
    print(f"commit {commit.strip()}, {a.cc}, {machine.cpu_name()}, core {cores[0]} (busy before: {busy}), "
          f"load {machine.load()}", flush=True)
    print(" ".join(cmd), flush=True)
    sys.exit(subprocess.run(cmd).returncode)


if __name__ == "__main__":
    main()
