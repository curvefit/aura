"""The four separate columns of an order-book comparison, never added up and never mixed:

    size      bytes per update of the compressed file on disk
    decode    cycles per update from the file's bytes in RAM to the format's in-memory form: Aura to its
              replay arrays, DBN+zstd to DBN records, Parquet and tparquet to Arrow (DBN records on disk are
              the in-memory form already: a view of the bytes, near zero)
    memory    bytes per update of that in-memory form
    replay    cycles per update over the in-memory form: apply every update and have the best bid and ask
              (index or price, and size) after each

The unit is one update row = one level update = one DBN record (the 'R' clear records of the order-by-order
DBN file are not updates; their cost is inside the DBN replay loops and is divided over the updates).
Cycles are user-space cycles of one pinned thread from perf_event_open; instructions and branch misses are in
the JSON next to them. Replay rows are labelled: batched (the best after every update written into a small
reused buffer, the form a consumer that reads every update while it is hot uses) and one by one (the caller's
own loop between two updates). Aura's replay is `aura_replay_book_rows` (batched) and the inline `aura_step`
(one by one) of bench/book_step.c; the competitors' replay is the one plain C loop of bench/replay.c over the
columns Arrow gives (Parquet, tparquet) or the DBN records, and for DBN also the optimised loop (batched
only: its loop works on 56 byte records and writes the best after every record).
"""

from __future__ import annotations

import ctypes
import io
import json
import os
import pathlib
import subprocess
import time

import numpy as np
import pyarrow as pa
import pyarrow.parquet as pq

import baseline
import bookfeed
import competitors as comp
import machine

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent


def build_book_step(scratch: pathlib.Path, cc: str = "gcc") -> pathlib.Path:
    """The core as the Python package builds it (-O3, run-time instruction set), the program with -O2 -march=native."""
    scratch.mkdir(parents=True, exist_ok=True)
    obj, exe = scratch / f"aura_{cc}.o", scratch / f"book_step_{cc}"
    subprocess.run([cc, "-O3", "-std=c11", "-c", str(ROOT / "csrc" / "aura.c"), "-o", str(obj)], check=True)
    subprocess.run([cc, "-O2", "-march=native", "-Wall", "-Wextra", f"-I{ROOT / 'csrc'}", "-o", str(exe),
                    str(HERE / "book_step.c"), str(obj), "-lpthread", "-lm"], check=True)
    return exe


def run_book_step(exe: pathlib.Path, aura_file: str, dbn_file: str | None, core: int, rounds: int) -> dict:
    cmd = ["taskset", "-c", str(core), str(exe), aura_file, "--rounds", str(rounds), "--json"]
    if dbn_file:
        cmd += ["--dbn", dbn_file]
    p = subprocess.run(cmd, capture_output=True, text=True, timeout=3600)
    line = next((x for x in p.stdout.splitlines() if x.startswith("JSON ")), None)
    if p.returncode or not line:
        return {"error": f"book_step exit {p.returncode}: {(p.stdout + p.stderr)[-400:]}", "command": " ".join(cmd)}
    out = json.loads(line[5:])
    out["command"] = " ".join(cmd)
    out["check_line"] = next((x for x in p.stdout.splitlines() if x.startswith("check:")), "")
    return out


def _mem_arrow(t: pa.Table, cols: list[str] | None = None) -> int:
    return int(sum(t[c].nbytes for c in (cols or t.column_names)))


def count_updates(dbn_path: str) -> tuple[int, int]:
    """(update records, all records) of an order-by-order DBN file: 'R' records clear the book, they are not updates."""
    rec = comp.dbn_records_from(dbn_path, "mbo", False)
    return int((rec["action"] != ord("R")).sum()), len(rec)


def replay_columns_job(lib, t: pa.Table, spec: dict, g: dict):
    """Timed function and the number of updates for the plain C replay over Arrow columns (best bid and ask
    only, K = 1). The columns are taken from Arrow before the timed call (`prep_s`, wall time, is reported)."""
    t0 = time.perf_counter()
    cfg, outs = comp.make_cfg(g, 1, 4096, 0)
    stats = (ctypes.c_int64 * 2)()
    if spec["kind"] == "flat":
        c = bookfeed.flat_columns(t, spec)
        snap = c["snap"]
        args = (ctypes.byref(cfg), ctypes.c_int64(len(c["ts"])), comp._ptr(c["ts"]), comp._ptr(c["side"]),
                comp._ptr(snap) if snap is not None else None, 1, comp._ptr(c["price"]), 1, comp._ptr(c["qty"]), stats)
        fn = lib.replay_flat
    else:
        c = bookfeed.wide_columns(t, spec)

        def arr(cols):
            a = (ctypes.c_void_p * len(cols))()
            for i, x in enumerate(cols):
                a[i] = comp._ptr(x)
            return a
        ptrs = [arr(c[k]) for k in ("bpx", "bq", "apx", "aq")]
        args = (ctypes.byref(cfg), ctypes.c_int64(len(c["ts"])), ctypes.c_int64(spec["K"]), *ptrs, stats)
        fn = lib.replay_wide
    prep = time.perf_counter() - t0

    def job():
        rc = fn(*args)
        assert rc == 0
        return {"updates": stats[1]}
    keep = (c, cfg, outs)  # arrays must outlive the job
    return job, prep, keep


def columns_for(res: dict, e: dict, files: dict, lib, exe: pathlib.Path, rounds: int, log=print) -> dict:
    spec = bookfeed.spec_for(e)
    g = res["grid"]
    out: dict = {"unit": "one update row (one level update = one DBN record)"}
    n_upd, n_rec = count_updates(files["dbn"])
    out["updates"], out["dbn_records"] = n_upd, n_rec
    quiet, busy = machine.pick_cores(1)
    core = quiet[0]
    out["core"], out["core_busy"], out["loadavg_before"] = core, busy, machine.load()
    os.sched_setaffinity(0, {core})
    fm: dict = {}
    out["formats"] = fm

    def per_update(m: dict) -> dict:
        """Medians of a comp.measure result as per-update numbers."""
        if "error" in m:
            return {"error": m["error"]}
        md = m["median"]
        return {"cycles": md["cycles"] / n_upd, "instructions": md["instructions"] / n_upd,
                "branch_misses": md["branch_misses"] / n_upd, "wall_s": md["wall_s"], "spread": m["spread"],
                "rounds": m["rounds"], "attempt_spreads": m.get("attempt_spreads")}

    import fmtset
    # size
    for k in ("aura", "parquet_default", "parquet_zstd19", "parquet_tuned", "tparquet", "vortex", "vortex_compact", "dbn", "dbn_zst"):
        if k in files:
            fp_ = comp.aura_book_file(files, spec) if k == "aura" else files[k]
            fm.setdefault(k, {})["size_bytes_per_update"] = fmtset.file_size(pathlib.Path(fp_)) / n_upd

    # decode and memory
    import fmtset
    src_schema = pa.ipc.read_schema(pa.py_buffer(bytes.fromhex(res["arrow_schema_ipc"])))
    for k in ("parquet_default", "parquet_zstd19", "parquet_tuned", "tparquet", "vortex", "vortex_compact"):
        if k not in files:
            continue
        fk = fmtset.BY_KEY[k]
        fm.setdefault(k, {})
        # the file's bytes are in RAM (a BufferReader of them; Vortex maps the file, which lives in RAM); Vortex and Lance start
        # runtime threads, so their first use is in a child (the timing loops fork)
        reader = lambda fk=fk, k=k: fk.read(files[k], False)  # noqa: E731
        t = fmtset.isolated(reader)() if fk.isolate else reader()
        need = ([spec["ts"], spec["side"][1], spec["price"], spec["qty"]] + ([spec["snap"]] if spec["snap"] else [])
                if spec["kind"] == "flat" else None)
        fm[k]["memory_bytes_per_update"] = _mem_arrow(t) / n_upd
        if need:
            fm[k]["memory_replay_columns_bytes_per_update"] = _mem_arrow(t, need) / n_upd
        fm[k]["decode"] = per_update(comp.measure(lambda: (reader(), {})[1], lib, None))
        log(f"    decode {k}: {fm[k]['decode'].get('cycles', 0):.1f} cyc/update", flush=True)
        t = fmtset.fix_types(t, src_schema)  # the replay loop reads the source's own types (a string view cast back to a string)
        job, prep, keep = replay_columns_job(lib, t, spec, g)
        fm[k]["replay_batched"] = per_update(comp.measure(job, lib, None))
        fm[k]["replay_batched"].update(label="plain C loop over the Arrow columns (bench/replay.c), best bid and ask after every message",
                                       prep_s=prep, includes_column_prep=False)
        log(f"    replay {k}: {fm[k]['replay_batched'].get('cycles', 0):.1f} cyc/update", flush=True)
        del t, keep
    # DBN
    raw = pathlib.Path(files["dbn"]).read_bytes()
    fm["dbn"]["memory_bytes_per_update"] = len(comp.dbn_records_from(files["dbn"], "mbo", False)) * 56 / n_upd
    fm["dbn"]["decode"] = per_update(comp.measure(lambda: (baseline.dbn_records(raw, bookfeed.MBO), {})[1], lib, None))
    fm["dbn"]["decode"]["note"] = "a view of the bytes: the file is the in-memory form"
    if "dbn_zst" in files:
        import zstandard
        zraw = pathlib.Path(files["dbn_zst"]).read_bytes()

        def unzst():
            r = zstandard.ZstdDecompressor().stream_reader(io.BytesIO(zraw)).read()
            return {"n": len(r)}
        fm["dbn_zst"]["decode"] = per_update(comp.measure(unzst, lib, None))
        fm["dbn_zst"]["memory_bytes_per_update"] = fm["dbn"]["memory_bytes_per_update"]
        log(f"    decode dbn_zst: {fm['dbn_zst']['decode'].get('cycles', 0):.1f} cyc/update", flush=True)
    del raw

    # Aura decode and both replays, and the DBN replay loops, from bench/book_step.c on the same core
    bs = run_book_step(exe, comp.aura_book_file(files, spec), files["dbn"], core, rounds)
    if spec["kind"] == "wide":
        fm["aura"]["note"] = "the opt-in book form of the snapshot table (a plain snapshot table has no replay view)"
    out["book_step"] = bs
    if "error" in bs:
        fm["aura"]["error"] = bs["error"]
    else:
        def conv(mode: str) -> dict:
            m = bs["modes"][mode]
            f = m["per"] / n_upd  # per-row (or per-record) numbers to per-update numbers
            return {"cycles": m["cycles"] * f, "cycles_min": m["cycles_min"] * f, "cycles_max": m["cycles_max"] * f,
                    "instructions": m["instructions"] * f, "branch_misses": m["branch_misses"] * f,
                    "rows_per_unit": bs["rows"] / n_upd}
        mem = bs["mem_bytes"]
        fm["aura"]["memory_bytes_per_update"] = (mem["rows"] + mem["levels"] + mem["clears"] + mem["groups"]) / n_upd
        fm["aura"]["memory_rows_bytes_per_update"] = mem["rows"] / n_upd
        fm["aura"]["decode"] = {**conv("decode: aura_file_read_replay (not a replay)"),
                                "label": "aura_file_read_replay, 1 thread, file in RAM, no group columns, CRC not verified"}
        fm["aura"]["replay_batched"] = {**conv("batched: aura_replay_book_rows x 4096"), "label": "aura_replay_book_rows, 4,096 rows per call"}
        fm["aura"]["replay_one_by_one"] = {**conv("one by one: aura_step + 4 bests read"), "label": "inline aura_step, then the four best values read"}
        fm["aura"]["replay_one_by_one_levels"] = {**conv("one by one: aura_step_levels, levels only"), "label": "inline aura_step_levels, best level indexes only"}
        fm["aura"]["replay_apply_only"] = {**conv("apply only: book[index] = size"), "label": "book[index] = size and nothing else (floor)"}
        for k, mode in (("dbn", "DBN records: replay_mbo (plain)"), ("dbn_zst", "DBN records: replay_mbo (plain)")):
            if k in fm:
                fm[k]["replay_batched"] = {**conv(mode), "label": "plain C loop over DBN records (bench/replay.c)"}
        fm["dbn"]["replay_batched_optimised"] = {**conv("DBN records: replay_mbo_fast (optimised)"),
                                                  "label": "replay_mbo_fast: no side branch, multiply for divide, 8 records at a time"}
        fm["dbn_zst"]["replay_batched_optimised"] = fm["dbn"]["replay_batched_optimised"]
        fm["dbn_zst"]["note"] = "replay runs over the DBN records the decode produces: same numbers as DBN"
    out["loadavg_after"] = machine.load()
    os.sched_setaffinity(0, machine.home_cores())
    return out
