"""Build and run bench/floors.c on the quietest physical core; writes bench/results/floors-<cpu>.json.

    python bench/floors.py --scratch /dev/shm/x [--out bench/results/floors-<cpu>.json] [--cc gcc]

Needs only Python 3 (standard library, no NumPy) and a C compiler, so it runs on a server that has nothing else:
copy bench/floors.py, bench/floors.c and bench/machine.py to one folder and run it there (it writes next to them
when --out is not given). Needs Linux (perf_event_open for cycles, /sys for the cores).

Up to three runs of the whole program; the run whose worst spread between rounds is smallest is kept (the
other runs' spreads are in the file). A spread above 10% is reported as it is."""

from __future__ import annotations

import argparse
import json
import pathlib
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import machine  # noqa: E402

HERE = pathlib.Path(__file__).resolve().parent


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--scratch", required=True)
    ap.add_argument("--out")
    ap.add_argument("--cc", default="gcc")
    a = ap.parse_args()
    scratch = pathlib.Path(a.scratch)
    scratch.mkdir(parents=True, exist_ok=True)
    exe = scratch / "floors"
    cmd = [a.cc, "-O2", "-march=native", "-Wall", "-o", str(exe), str(HERE / "floors.c")]
    subprocess.run(cmd, check=True)
    runs = []
    for attempt in range(3):  # the whole program, so a quiet moment can fix any test
        cores, busy = machine.pick_cores(1)
        cmd = [str(exe), "--core", str(cores[0])]
        print(f"run {attempt + 1}: {' '.join(cmd)} (core busy before: {busy})", flush=True)
        r = json.loads(subprocess.run(cmd, check=True, capture_output=True, text=True).stdout)
        r["core_busy_before"] = busy
        r["worst_spread_pct"] = max(t["spread_pct"] for t in r["tests"])
        runs.append(r)
        print(f"  worst spread {r['worst_spread_pct']:.1f}%", flush=True)
    best = dict(min(runs, key=lambda r: r["worst_spread_pct"]))
    # per test, keep the run in which that test was steadiest (the machine is shared, so each test's quiet
    # moment differs); every run's figure for the test is kept next to it
    tests = []
    for i, t in enumerate(best["tests"]):
        cands = [r["tests"][i] for r in runs]
        pick = dict(min(cands, key=lambda c: c["spread_pct"]))
        pick["cycles_per_op_all_runs"] = [c["cycles_per_op"] for c in cands]
        tests.append(pick)
    best["tests"] = tests
    best["worst_spread_pct"] = max(t["spread_pct"] for t in tests)
    best["all_runs_worst_spread_pct"] = [r["worst_spread_pct"] for r in runs]
    best["note"] = ("user-space cycles from perf_event_open on one pinned core, median of 9 rounds; tests whose "
                    "spread_pct is above 10 were disturbed by other jobs (shared machine); see bench/floors.c")
    try:  # a server copy of this folder has no git
        best["git_commit"] = subprocess.run(["git", "rev-parse", "HEAD"], cwd=HERE, capture_output=True, text=True).stdout.strip()
    except OSError:
        best["git_commit"] = ""
    best["command"] = "python bench/floors.py " + " ".join(sys.argv[1:])
    out = pathlib.Path(a.out) if a.out else (HERE / "results" if (HERE / "results").is_dir() else HERE) / f"floors-{machine.cpu_slug()}.json"
    out.write_text(json.dumps(best, indent=1))
    print("wrote", out)


if __name__ == "__main__":
    main()
