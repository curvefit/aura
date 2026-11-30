"""Dump the Arrow arrays of an order-book file (what a Parquet read gives) to a folder in RAM and run bench/arrow_replay.c
on them: the book replayed as Arrow columns (straight from the columns; positions precomputed; hash map keyed by price).

    python bench/arrow_replay.py --scratch DIR FILE.parquet --spec set.json --id t12_lake_book_updates [--json OUT] [--rounds 5]

The column roles come from the set entry (bench/bookfeed.py spec_for). The buffers are pyarrow's own (no copy or
conversion; a string side column is its offsets and data, a bool column its bitmap). Only plain float64 prices and sizes
and no nulls are replayed; anything else is reported as not done (convert to int64 ticks first)."""

from __future__ import annotations

import argparse
import json
import pathlib
import subprocess
import sys

import pyarrow as pa
import pyarrow.compute as pc
import pyarrow.parquet as pq

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import bookfeed  # noqa: E402
import machine  # noqa: E402


def dump(t: pa.Table, spec: dict, d: pathlib.Path) -> dict:
    d.mkdir(parents=True, exist_ok=True)

    def col(name: str) -> pa.Array:
        a = t[name].combine_chunks()
        if isinstance(a, pa.ChunkedArray):
            a = pa.concat_arrays(a.chunks) if a.num_chunks else pa.array([], a.type)
        if pa.types.is_dictionary(a.type):
            a = a.dictionary_decode()
        if a.null_count:
            raise ValueError(f"{name}: has nulls")
        if a.offset:
            a = pa.concat_arrays([a])  # copies to offset 0
        return a

    def put(name: str, buf) -> None:
        (d / name).write_bytes(buf.to_pybytes() if buf is not None else b"")

    ts, px, qt = col(spec["ts"]), col(spec["price"]), col(spec["qty"])
    if not (pa.types.is_float64(px.type) and pa.types.is_float64(qt.type)):
        raise ValueError(f"price {px.type} / size {qt.type}: not float64 (convert to int64 ticks first)")
    put("ts.bin", ts.buffers()[1])
    put("price.bin", px.buffers()[1])
    put("qty.bin", qt.buffers()[1])
    kind, name, *_ = spec["side"]
    s = col(name)
    if pa.types.is_boolean(s.type):
        side_kind = 0
        put("side.bin", s.buffers()[1])
    elif pa.types.is_string(s.type):
        side_kind = 1
        put("side_offsets.bin", s.buffers()[1])
        put("side.bin", s.buffers()[2])
    else:
        raise ValueError(f"side column type {s.type}")
    has_snap = bool(spec["snap"])
    if has_snap:
        put("snap.bin", col(spec["snap"]).buffers()[1])
    distinct = len(pc.unique(px))
    (d / "meta.txt").write_text(f"n={len(px)}\ndistinct_prices={distinct}\nside_kind={side_kind}\nhas_snap={int(has_snap)}\n")
    return {"rows": len(px), "distinct_prices": distinct}


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("parquet")
    ap.add_argument("--scratch", required=True)
    ap.add_argument("--set", required=True)
    ap.add_argument("--id", required=True)
    ap.add_argument("--rounds", type=int, default=5)
    ap.add_argument("--json")
    ap.add_argument("--cc", default="gcc")
    a = ap.parse_args()
    entry = next(e for e in json.load(open(a.set))["files"] if e["id"] == a.id)
    spec = bookfeed.spec_for(entry)
    scratch = pathlib.Path(a.scratch)
    scratch.mkdir(parents=True, exist_ok=True)
    exe = scratch / "arrow_replay"
    subprocess.run([a.cc, "-O2", "-march=native", "-Wall", "-Wextra", "-o", str(exe), str(HERE / "arrow_replay.c"), "-lm"], check=True)
    t = pq.read_table(a.parquet)
    if entry.get("limit_rows"):
        t = t.slice(0, entry["limit_rows"])
    info = dump(t, spec, scratch / "arrays")
    cores, busy = machine.pick_cores(1)
    cmd = ["taskset", "-c", str(cores[0]), str(exe), str(scratch / "arrays"), "--rounds", str(a.rounds)]
    la = machine.load()
    p = subprocess.run(cmd, capture_output=True, text=True)
    parts = p.stdout.split("JSON ", 1)
    if p.returncode or len(parts) < 2:
        out = {"error": f"exit {p.returncode}: {(p.stdout + p.stderr)[-500:]}"}
    else:
        out = json.loads(parts[1])
    out.update(command=" ".join(cmd), core=cores[0], loadavg_before=la, loadavg_after=machine.load(), program_log=p.stderr, source="the Parquet default file read with pyarrow", **info)
    print(p.stderr)
    if a.json:
        pathlib.Path(a.json).write_text(json.dumps(out, indent=1))


if __name__ == "__main__":
    main()
