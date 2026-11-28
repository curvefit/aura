#!/usr/bin/env python3
"""Interleaved A/B timing of Aura writes and reads between two builds of the core.

    python -I bench/ab.py --lib base=/path/libaura_a.so --lib new=/path/libaura_b.so --dataset l2 --cpus 4

Each round starts one process per build, in alternating order, and each process times one write (and one
full read) of the dataset after an untimed warm-up; the medians over --rounds rounds are printed with
the file sizes. A process per build is needed because a process loads one core library (AURA_LIB).
"""

from __future__ import annotations

import argparse
import json
import os
import statistics
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent


def child(dataset: str, book: bool, reps: int) -> None:
    sys.path.insert(0, str(HERE))
    sys.path.insert(0, str(HERE.parent / "python"))
    import aura
    import datasets
    t = datasets.load(dataset)
    w = (lambda: aura.write_book(None, t)) if book else (lambda: aura.write_bytes(t))
    b = w()  # warm-up
    ws, rs = [], []
    for _ in range(reps):
        t0 = time.perf_counter()
        b = w()
        ws.append(time.perf_counter() - t0)
        t0 = time.perf_counter()
        aura.read(b, as_arrow=True, threads=1)
        rs.append(time.perf_counter() - t0)
    print(json.dumps({"bytes": len(b), "write": ws, "read": rs}))


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--lib", action="append", default=[], help="name=path of a libaura build (two or more)")
    ap.add_argument("--dataset", required=True)
    ap.add_argument("--book", action="store_true", help="write with aura.write_book")
    ap.add_argument("--rounds", type=int, default=7)
    ap.add_argument("--reps", type=int, default=1, help="timed writes per process")
    ap.add_argument("--cpus", help="pin the child processes to these CPUs")
    ap.add_argument("--child", action="store_true", help=argparse.SUPPRESS)
    a = ap.parse_args()
    if a.child:
        child(a.dataset, a.book, a.reps)
        return
    libs = [x.split("=", 1) for x in a.lib]
    res = {n: {"write": [], "read": [], "bytes": None} for n, _ in libs}
    pre = ["taskset", "-c", a.cpus] if a.cpus else []
    for r in range(a.rounds):
        order = libs if r % 2 == 0 else libs[::-1]
        for name, lib in order:
            cmd = pre + [sys.executable, "-I", __file__, "--child", "--dataset", a.dataset, "--reps", str(a.reps)]
            if a.book:
                cmd.append("--book")
            out = subprocess.run(cmd, env={**os.environ, "AURA_LIB": lib}, capture_output=True, text=True, check=True)
            d = json.loads(out.stdout.strip().splitlines()[-1])
            res[name]["write"] += d["write"]
            res[name]["read"] += d["read"]
            res[name]["bytes"] = d["bytes"]
    base = None
    for name, v in res.items():
        wm, rm = statistics.median(v["write"]), statistics.median(v["read"])
        base = base or (wm, rm, v["bytes"])
        print(f"{name:10s} bytes {v['bytes']:>12,} ({v['bytes'] / base[2] - 1:+.2%})  write {wm * 1e3:8.1f} ms "
              f"({wm / base[0] - 1:+.1%})  read {rm * 1e3:7.1f} ms ({rm / base[1] - 1:+.1%})  n={len(v['write'])}")


if __name__ == "__main__":
    main()
