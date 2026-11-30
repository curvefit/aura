"""The "realistic replay" part of the harness for the update books of a set: the scenarios of bench/replay_scenarios.c (Aura
replay arrays and DBN records) and the Arrow replay of bench/arrow_replay.c, per file, into one results JSON.

    python bench/scenarios.py --set bench/sets/public.json --only t12_lake_book_updates t03_pub_l2 t19_bybit_book_updates \\
        --files DIR --out results-scenarios.json --scratch DIR2

`--files DIR` is the folder `bench/run.py` leaves its files in (--ram-dir, or the --archive folder): <id>/<id>.aura,
<id>/<id>.default.parquet and mbo/<id>.mbo.dbn(.zst). `run.py --stages scenarios` calls `run_file` with the paths of its own
state. Update books only (kind "flat" in bench/bookfeed.py): the snapshot books are not replayed by these programs.
The files are copied to RAM (--scratch) first, so the numbers do not depend on the disk."""

from __future__ import annotations

import argparse
import json
import pathlib
import shutil
import subprocess
import sys
import time

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import arrow_replay  # noqa: E402,F401  (its main is not run)
import bookfeed  # noqa: E402
import machine  # noqa: E402
import replay_scenarios  # noqa: E402


def run_file(entry: dict, paths: dict, scratch: pathlib.Path, rounds: int = 5, log=print) -> dict:
    """paths: aura, dbn, dbn_zst, parquet_default (files anywhere). Copies them to `scratch` (RAM) and measures."""
    out: dict = {}
    d = scratch / entry["id"]
    d.mkdir(parents=True, exist_ok=True)
    local = {}
    for k, p in paths.items():
        if p and pathlib.Path(p).exists():
            dst = d / pathlib.Path(p).name
            if not dst.exists():
                subprocess.run(["cp", str(p), str(dst)], check=True)
            local[k] = str(dst)
    log(f"  scenarios for {entry['id']}: Aura and DBN")
    try:
        out["scenarios"] = replay_scenarios.run(d / "build", local["aura"], local["dbn"], local.get("dbn_zst"), rounds)
    except Exception as ex:  # noqa: BLE001
        out["scenarios"] = {"error": f"{type(ex).__name__}: {ex}"}
    log("  arrow replay")
    try:
        import json as _j
        import pyarrow.parquet as pq
        spec = bookfeed.spec_for(entry)
        t = pq.read_table(local["parquet_default"])
        if entry.get("limit_rows"):
            t = t.slice(0, entry["limit_rows"])
        info = arrow_replay.dump(t, spec, d / "arrays")
        exe = d / "arrow_replay"
        subprocess.run(["gcc", "-O2", "-march=native", "-Wall", "-Wextra", "-o", str(exe), str(HERE / "arrow_replay.c"), "-lm"], check=True)
        cores, busy = machine.pick_cores(1)
        cmd = ["taskset", "-c", str(cores[0]), str(exe), str(d / "arrays"), "--rounds", str(rounds)]
        la = machine.load()
        p = subprocess.run(cmd, capture_output=True, text=True)
        parts = p.stdout.split("JSON ", 1)
        res = _j.loads(parts[1]) if p.returncode == 0 and len(parts) == 2 else {"error": f"exit {p.returncode}: {(p.stdout + p.stderr)[-500:]}"}
        res.update(command=" ".join(cmd), core=cores[0], loadavg_before=la, loadavg_after=machine.load(), program_log=p.stderr,
                   source="the Parquet default file read with pyarrow", **info)
        out["arrow"] = res
    except Exception as ex:  # noqa: BLE001
        out["arrow"] = {"error": f"{type(ex).__name__}: {ex}"}
    return out


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--set", required=True)
    ap.add_argument("--only", nargs="*")
    ap.add_argument("--files", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--scratch", required=True)
    ap.add_argument("--rounds", type=int, default=5)
    ap.add_argument("--core", type=int, help="pin the scenario program to this core (default: the quietest)")
    ap.add_argument("--only-new", action="store_true",
                    help="rerun only scenario 3 (variants a to f) and scenario 6 and replace those lines in an existing results file")
    a = ap.parse_args()
    entries = [e for e in json.load(open(a.set))["files"] if bookfeed.spec_for(e) and bookfeed.spec_for(e)["kind"] == "flat" and (not a.only or e["id"] in a.only)]
    out = pathlib.Path(a.out)
    res = json.loads(out.read_text()) if out.exists() else {"files": {}}
    root = pathlib.Path(a.files)
    for e in entries:
        i = e["id"]
        print(f"=== {i}", flush=True)
        paths = {"aura": root / i / f"{i}.aura", "parquet_default": root / i / f"{i}.default.parquet",
                 "dbn": root / "mbo" / f"{i}.mbo.dbn", "dbn_zst": root / "mbo" / f"{i}.mbo.dbn.zst"}
        if a.only_new:
            d = pathlib.Path(a.scratch) / i
            d.mkdir(parents=True, exist_ok=True)
            local = {}
            for k, p in paths.items():
                if p.exists():
                    dst = d / p.name
                    if not dst.exists():
                        subprocess.run(["cp", str(p), str(dst)], check=True)
                    local[k] = str(dst)
            new = replay_scenarios.run(d / "build", local["aura"], local["dbn"], local.get("dbn_zst"), a.rounds, core=a.core, only_new=True)
            old = res["files"].get(i, {"id": i, "type": e["type"]})
            keep = [r for r in old.get("scenarios", {}).get("results", []) if not r["scenario"].startswith(("s3", "s6"))]
            if "error" in new:
                old["scenarios_new_error"] = new["error"]
            else:
                new["results"] = keep + new["results"]
                new["note"] = "scenarios 1, 2, 4, 5 from the first run of this file; scenarios 3 and 6 rerun with --only-new"
                old["scenarios"] = new
            res["files"][i] = old
        else:
            res["files"][i] = {"id": i, "type": e["type"], **run_file(e, paths, pathlib.Path(a.scratch), a.rounds)}
        res["date"] = time.strftime("%Y-%m-%d %H:%M:%S")
        out.write_text(json.dumps(res, indent=1).replace(str(pathlib.Path(a.scratch).resolve()), "$RAM_DIR"))


if __name__ == "__main__":
    main()
