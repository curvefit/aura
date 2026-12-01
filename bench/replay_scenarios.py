"""Build and run bench/replay_scenarios.c: realistic replay scenarios for an order-book file (see the C file's header).

    python bench/replay_scenarios.py --scratch DIR BOOK.aura --dbn RECORDS.dbn [--dbn-zst RECORDS.dbn.zst] [--rounds 5] [--json OUT]

Builds the core as the Python package builds it (-O3, run-time instruction set) and the program with -O2
-march=native, runs it on the quietest physical core with the files in RAM, prints the program's lines and writes
the JSON it prints (plus the command, commit and load average) to --json. Needs gcc and libzstd (zstd.h). `--only-new` runs scenario 3 (variants a to f) and scenario 6 only; `--only s3c,s3f_ask_1s:aura_lib` runs the
lines whose "scenario:format" starts with one of the given prefixes (scenario 6 only when one of them names it); `--ts-unit-ns N` states the time column's unit when the DBN records are those of
another book (scenario 3f needs it); `--core` pins to a given core."""

from __future__ import annotations

import argparse
import json
import pathlib
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import machine  # noqa: E402

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent


def run(scratch: pathlib.Path, aura_file: str, dbn: str, dbn_zst: str | None, rounds: int, cc: str = "gcc", core: int | None = None,
        only_new: bool = False, only: str | None = None, ts_unit_ns: int = 0) -> dict:
    scratch.mkdir(parents=True, exist_ok=True)
    obj, exe = scratch / f"aura_{cc}.o", scratch / f"replay_scenarios_{cc}"
    subprocess.run([cc, "-O3", "-std=c11", "-c", str(ROOT / "csrc" / "aura.c"), "-o", str(obj)], check=True)
    subprocess.run([cc, "-O2", "-march=native", "-Wall", "-Wextra", "-Wno-unused-function", f"-I{ROOT / 'csrc'}", "-o", str(exe),
                    str(HERE / "replay_scenarios.c"), str(obj), "-lpthread", "-lm", "-lzstd"], check=True)
    cores, busy = ([core], {}) if core is not None else machine.pick_cores(1)
    cmd = ["taskset", "-c", str(cores[0]), str(exe), aura_file, "--dbn", dbn, "--rounds", str(rounds)] + (["--dbn-zst", dbn_zst] if dbn_zst else []) + (["--only-new"] if only_new else [])
    cmd += (["--only", only] if only else []) + (["--ts-unit-ns", str(ts_unit_ns)] if ts_unit_ns else [])
    la = machine.load()
    p = subprocess.run(cmd, capture_output=True, text=True)
    line = p.stdout.split("JSON ", 1)
    if p.returncode or len(line) < 2:
        return {"error": f"exit {p.returncode}: {(p.stdout + p.stderr)[-600:]}", "command": " ".join(cmd)}
    out = json.loads(line[1])
    out.update(command=" ".join(cmd), core=cores[0], core_busy=busy, loadavg_before=la, loadavg_after=machine.load(),
               commit=subprocess.run(["git", "rev-parse", "--short", "HEAD"], cwd=ROOT, capture_output=True, text=True).stdout.strip(),
               program_log=p.stderr)
    return out


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("book")
    ap.add_argument("--scratch", required=True)
    ap.add_argument("--dbn", required=True)
    ap.add_argument("--dbn-zst")
    ap.add_argument("--rounds", type=int, default=5)
    ap.add_argument("--json")
    ap.add_argument("--core", type=int)
    ap.add_argument("--only-new", action="store_true")
    ap.add_argument("--only")
    ap.add_argument("--ts-unit-ns", type=int, default=0)
    a = ap.parse_args()
    r = run(pathlib.Path(a.scratch), a.book, a.dbn, a.dbn_zst, a.rounds, core=a.core, only_new=a.only_new, only=a.only,
            ts_unit_ns=a.ts_unit_ns)
    print(r.get("program_log", r.get("error", "")))
    if a.json:
        pathlib.Path(a.json).write_text(json.dumps(r, indent=1))


if __name__ == "__main__":
    main()
