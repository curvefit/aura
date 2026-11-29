"""Record iteration and end-to-end book replay: Aura against Parquet (default, tuned), tparquet and DBN.

    prepare   write every format of the public tuning files (bench/baseline.py's writers) and, for the
              order books, the DBN order-by-order files (bench/bookfeed.py)
    verify    replay each book through every format and compare the first 20,000 messages with the naive
              reference book (python/tests/book_naive.py): top of book and top 25 must match exactly
    time      iteration (all files) and replay (books), one pinned core and four cores

    AURA_BENCH_DATA=/path/to/datasets python bench/competitors.py prepare --scratch /dev/shm/x --big-dir /disk/x \
        --out bench/results/competitors-iteration-replay.json
    ... verify / time with the same --scratch and --out

Definitions
-----------
Record iteration: records per second over data already in RAM. A record is a trade (trade files), a quote
update (top-of-book files), one price-level update (update books: one row, in DBN one order-by-order
record), one snapshot message (snapshot books: one row of K bid and K ask levels; in DBN the same message is
one 'R' record plus one record per level, so DBN's records per second count several records per message).
Each format decodes the file and then folds two fields of every record into a checksum
(`fold_cols`): decode alone and decode plus pass are reported.

Book replay: from the file (page cache warm) to the state of the book after every message, as the best bid
and ask (price, size) and as the top 25 levels per side (top 20 for the 20 level file). One replay, in C
(bench/replay.c), shared by every competitor; Aura needs none (its decoder produces the book).

Aura's adapter is the three functions between the `AURA ADAPTER` markers; the rest does not import aura.
"""

from __future__ import annotations

import argparse
import ctypes
import json
import os
import pathlib
import shutil
import statistics
import subprocess
import sys
import time
import traceback

import numpy as np
import pyarrow as pa
import pyarrow.compute as pc
import pyarrow.parquet as pq

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parent
sys.path.insert(0, str(REPO / "python"))
sys.path.insert(0, str(HERE))

import baseline  # noqa: E402  (writers, loaders, environment)
import bookfeed  # noqa: E402
import machine  # noqa: E402

READ_LIMIT_S = baseline.READ_LIMIT_S
ROUNDS = 7
VERIFY_MSGS = 20000
TOP = 25


# ==================================================================================================
# AURA ADAPTER: the only code that calls aura. Today's public API (main at the commit in the results,
# before the book rework). When the API changes, rewrite these three functions and nothing else.

def aura_read_columns(path: str, threads: int) -> dict:
    """The whole file as {column name: numpy array}."""
    import aura
    return aura.read(path, threads=threads)


def aura_scan_blocks(path: str, columns: list[str], threads: int):
    """Blocks of the listed columns, {column name: numpy array} each."""
    import aura
    return aura.scan(path, columns=columns, threads=threads)


def aura_book(path: str, depth: int, threads: int) -> dict:
    """The top `depth` levels after every message: ts, bid_px, bid_qty, ask_px, ask_qty ((messages, depth))."""
    import aura
    return aura.read(path, depth=depth, threads=threads)


def aura_label() -> str:
    # the commit that last changed the Aura code this checkout runs
    return f"main at {baseline.sh(['git', 'log', '-1', '--format=%h', '--', 'python', 'csrc', 'src'], REPO)}, before the book rework"
# END AURA ADAPTER
# ==================================================================================================


def build_lib(scratch: pathlib.Path) -> ctypes.CDLL:
    so = scratch / "libbenchreplay.so"
    subprocess.run(["gcc", "-O2", "-march=native", "-Wall", "-shared", "-fPIC", "-o", str(so), str(HERE / "replay.c")], check=True)
    lib = ctypes.CDLL(str(so))
    lib.bu_perf_open.restype = ctypes.c_int
    lib.bu_perf_stop.argtypes = [ctypes.c_void_p]
    v, i64, i32 = ctypes.c_void_p, ctypes.c_int64, ctypes.c_int
    lib.replay_flat.argtypes = [v, i64, v, v, v, i32, v, i32, v, v]
    lib.replay_wide.argtypes = [v, i64, i64, v, v, v, v, v]
    lib.replay_mbo.argtypes = [v, v, i64, v]
    lib.replay_mbo_fast.argtypes = [v, v, i64, v]
    for fn in (lib.replay_flat, lib.replay_wide, lib.replay_mbo, lib.replay_mbo_fast):
        fn.restype = ctypes.c_int
    return lib


class Cfg(ctypes.Structure):
    _fields_ = [("span", ctypes.c_int64), ("pmin_f", ctypes.c_double), ("inv_tick_f", ctypes.c_double),
                ("pmin_i", ctypes.c_int64), ("inv_tick_i", ctypes.c_double), ("qmul", ctypes.c_double),
                ("K", ctypes.c_int64), ("chunk", ctypes.c_int64), ("limit", ctypes.c_int64),
                ("out", ctypes.c_void_p * 4)]


def make_cfg(g: dict, K: int, chunk: int, limit: int) -> tuple[Cfg, list[np.ndarray]]:
    pm, tick = g["pmul"], g["tick"]
    cfg = Cfg(span=g["span"], pmin_f=g["pmin_n"] / pm, inv_tick_f=pm / tick,
              pmin_i=g["pmin_n"] * (10 ** 9 // pm), inv_tick_i=pm / (tick * 1e9), qmul=float(g["qmul"]),
              K=K, chunk=chunk, limit=limit)
    outs = [np.zeros(chunk * K, np.int64) for _ in range(4)]
    for i, o in enumerate(outs):
        cfg.out[i] = o.ctypes.data
    return cfg, outs


# ==================================================================================================
# Timing in a child process with cycle counters


def _child(fn, reps: int, wfd: int, lib) -> None:
    def send(msg: str) -> None:
        os.write(wfd, (msg + "\n").encode())

    have = lib.bu_perf_open() == 0
    out = []
    for r in range(reps + 1):  # round 0 is the warm-up
        send("S")
        cnt = (ctypes.c_uint64 * 3)()
        c0, t0 = time.process_time(), time.perf_counter()
        if have:
            lib.bu_perf_start()
        extra = fn()
        if have:
            lib.bu_perf_stop(ctypes.byref(cnt))
        wall = time.perf_counter() - t0
        cpu = time.process_time() - c0
        send("E")
        if r:
            out.append({"wall_s": wall, "cpu_s": cpu, "cycles": cnt[0], "instructions": cnt[1],
                        "branch_misses": cnt[2], **(extra or {})})
    send("R " + json.dumps({"rounds": out, "counters": have}))


def run_rounds(fn, lib, reps: int = ROUNDS, limit: float = READ_LIMIT_S) -> dict:
    """`reps` timed rounds of fn() in a forked child (killed after `limit` s without progress)."""
    import select
    rfd, wfd = os.pipe()
    sys.stdout.flush()
    pid = os.fork()
    if pid == 0:
        code = 0
        try:
            os.close(rfd)
            _child(fn, reps, wfd, lib)
        except BaseException:  # noqa: BLE001
            traceback.print_exc()
            code = 1
        os._exit(code)
    os.close(wfd)
    buf, result = b"", None
    while result is None:
        ready, _, _ = select.select([rfd], [], [], limit)
        if not ready:
            os.kill(pid, 9)
            os.waitpid(pid, 0)
            os.close(rfd)
            return {"error": f"no progress for {int(limit)} s, killed"}
        chunk = os.read(rfd, 1 << 20)
        if not chunk:
            break
        buf += chunk
        while b"\n" in buf:
            line, buf = buf.split(b"\n", 1)
            if line.startswith(b"R "):
                result = json.loads(line[2:])
    os.close(rfd)
    os.waitpid(pid, 0)
    return result or {"error": "child exited without a result"}


def summarize(res: dict, per: float | None, mt: bool) -> dict:
    """Medians over the rounds; cycles are the headline on one core, wall time on several."""
    if "error" in res:
        return res
    rounds = res["rounds"]
    med = {k: statistics.median(r[k] for r in rounds) for k in ("wall_s", "cpu_s", "cycles", "instructions", "branch_misses")}
    primary = "wall_s" if (mt or not res["counters"]) else "cycles"
    vals = [r[primary] for r in rounds]
    spread = (max(vals) - min(vals)) / statistics.median(vals) if statistics.median(vals) else 0.0
    out = {"median": med, "spread": spread, "spread_on": primary, "rounds": len(rounds),
           "wall_s": [r["wall_s"] for r in rounds], "cycles": [r["cycles"] for r in rounds]}
    for k in rounds[0]:
        if k.endswith("_s") and k not in med and k != "wall_s":
            out.setdefault("stages", {})[k] = statistics.median(r[k] for r in rounds)
    for k in rounds[0]:
        if k in ("records", "messages", "updates", "checksum"):
            out[k] = rounds[0][k]
    if per:
        out["per_s"] = per / med["wall_s"]
        if med["cycles"]:
            out["cycles_per_unit"] = med["cycles"] / per
    return out


def measure(fn, lib, per: float | None, mt: bool = False, tries: int = 3, wait: float = 20.0) -> dict:
    """Up to `tries` batches of rounds; the batch with the smallest spread is kept; stops early below 10%."""
    best, spreads = None, []
    for t in range(tries):
        s = summarize(run_rounds(fn, lib), per, mt)
        if "error" in s:
            return s
        spreads.append(round(s["spread"], 3))
        if best is None or s["spread"] < best["spread"]:
            best = s
        if s["spread"] <= 0.10:
            break
        if t + 1 < tries:
            time.sleep(wait)
    best["attempt_spreads"] = spreads
    return best


# ==================================================================================================
# Fold columns, per file


def fold_cols(entry: dict, res: dict) -> list[str]:
    """The two fields every format folds into the checksum for this file (see the module doc)."""
    b = bookfeed.BOOKS.get(entry["id"])
    if b and b["kind"] == "flat":
        return [b["price"], b["qty"]]
    if b:
        nb, _, na, _ = b["names"]
        return [nb.format(i=0), na.format(i=0)]
    d = entry.get("dbn")
    if d:
        return [d["price"], d["size"]] if d["kind"] == "trades" else [d["bid_px"], d["ask_px"]]
    ts = res.get("time_column")
    num = [n for n, t in res["schema"].items() if n != ts and ("double" in t or "int" in t)]
    return num[:2]


def fold_numpy(cols: list) -> float:
    s = 0.0
    for a in cols:
        s += float(np.add.reduce(a, dtype=np.float64 if a.dtype.kind == "f" else np.int64))
    return s


def table_cols(t: pa.Table, names: list[str]) -> list[np.ndarray]:
    return [t[n].combine_chunks().to_numpy(zero_copy_only=False) for n in names]


def read_bytes(path) -> pa.Buffer:
    return pa.py_buffer(pathlib.Path(path).read_bytes())


# ==================================================================================================
# Iteration


def iteration_jobs(res: dict, entry: dict, files: dict, lib) -> dict:
    """{label: (callable, records)} for one file. Each callable decodes and folds, and returns stage times."""
    import tparquet
    rows = res["rows"]
    cols = fold_cols(entry, res)
    jobs: dict = {}
    if "aura" in files:
        ap = files["aura"]

        def aura_read():
            t0 = time.perf_counter()
            d = aura_read_columns(ap, 1)
            t1 = time.perf_counter()
            s = fold_numpy([d[c] for c in cols])
            return {"decode_s": t1 - t0, "pass_s": time.perf_counter() - t1, "checksum": s}
        jobs["aura_read"] = (aura_read, rows)

        def aura_scan():
            s = 0.0
            for blk in aura_scan_blocks(ap, cols, 1):
                s += fold_numpy([blk[c] for c in cols])
            return {"checksum": s}
        jobs["aura_scan"] = (aura_scan, rows)
    for k in ("parquet_default", "parquet_tuned", "tparquet"):
        if k not in files:
            continue
        p = files[k]
        reader = (lambda p=p: tparquet.read_table(p)) if k == "tparquet" else (lambda p=p: pq.read_table(p, use_threads=False))

        def job(reader=reader):
            t0 = time.perf_counter()
            t = reader()
            t1 = time.perf_counter()
            s = fold_numpy(table_cols(t, cols))
            return {"decode_s": t1 - t0, "pass_s": time.perf_counter() - t1, "checksum": s}
        jobs[k] = (job, rows)
    kind = res.get("dbn_kind")
    for k, zst in (("dbn", False), ("dbn_zst", True)):
        if k in files and kind:
            jobs[k + "_numpy"] = (dbn_numpy_job(files[k], kind, zst), res["dbn_records"])
    return jobs


def dbn_dtype(kind: str) -> np.dtype:
    return bookfeed.MBO if kind == "mbo" else baseline.DBN_DTYPE[kind]


def dbn_fields(kind: str) -> list[str]:
    return {"trades": ["price", "size"], "mbp1": ["bid_px_00", "ask_px_00"], "mbo": ["price", "size"]}[kind]


def dbn_records_from(path, kind: str, zst: bool) -> np.ndarray:
    if zst:
        import zstandard
        with open(path, "rb") as f:
            raw = zstandard.ZstdDecompressor().stream_reader(f).read()
    else:
        raw = pathlib.Path(path).read_bytes()
    return baseline.dbn_records(raw, dbn_dtype(kind))


def dbn_numpy_job(path: str, kind: str, zst: bool):
    """The Python route: records as a NumPy structured array (what databento's DBNStore.to_ndarray does on a
    DBN v3 file), then a field sum."""
    f = dbn_fields(kind)

    def job():
        t0 = time.perf_counter()
        rec = dbn_records_from(path, kind, zst)
        t1 = time.perf_counter()
        s = float(rec[f[0]].astype(np.float64).sum() + rec[f[1]].astype(np.float64).sum())
        return {"decode_s": t1 - t0, "pass_s": time.perf_counter() - t1, "checksum": s, "records": len(rec)}
    return job


def rust_dbn(exe: pathlib.Path, path: str, kind: str, zst: bool, mode: str, core: int) -> dict:
    cmd = [str(exe), path, "--kind", kind, "--mode", mode, "--rounds", str(ROUNDS), "--core", str(core)] + (["--zstd"] if zst else [])
    best, spreads = None, []
    for t in range(3):
        r = json.loads(subprocess.run(cmd, capture_output=True, text=True, check=True, timeout=READ_LIMIT_S).stdout)
        rounds = r["rounds"]
        n = rounds[0]["records"]
        cyc = [x["cycles"] for x in rounds]
        sec = [x["seconds"] for x in rounds]
        prim = cyc if all(cyc) else sec
        spread = (max(prim) - min(prim)) / statistics.median(prim)
        out = {"median": {"wall_s": statistics.median(sec), "cycles": statistics.median(cyc),
                          "instructions": statistics.median(x["instructions"] for x in rounds)},
               "records": n, "checksum": rounds[0]["checksum"], "rounds": len(rounds), "spread": spread,
               "wall_s": sec, "cycles": cyc, "per_s": n / statistics.median(sec),
               "cycles_per_unit": statistics.median(cyc) / n, "command": " ".join(cmd)}
        spreads.append(round(spread, 3))
        if best is None or spread < best["spread"]:
            best = out
        if spread <= 0.10:
            break
        time.sleep(20)
    best["attempt_spreads"] = spreads
    return best


# ==================================================================================================
# Replay pipelines. Each returns stage times and, in verify mode, the output arrays through `outs`.


def _ptr(a: np.ndarray) -> int:
    return a.ctypes.data


def flat_replay(lib, t: pa.Table, spec: dict, g: dict, K: int, chunk: int, limit: int) -> tuple[dict, list]:
    t1 = time.perf_counter()
    c = bookfeed.flat_columns(t, spec)  # the front end: columns to the arrays the replay reads
    t2 = time.perf_counter()
    cfg, outs = make_cfg(g, K, chunk, limit)
    stats = (ctypes.c_int64 * 2)()
    snap = c["snap"]
    rc = lib.replay_flat(ctypes.byref(cfg), ctypes.c_int64(len(c["ts"])), _ptr(c["ts"]), _ptr(c["side"]),
                         _ptr(snap) if snap is not None else None, 1, _ptr(c["price"]), 1, _ptr(c["qty"]), stats)
    assert rc == 0
    t3 = time.perf_counter()
    return {"prep_s": t2 - t1, "replay_s": t3 - t2, "messages": stats[0], "updates": stats[1]}, outs


def wide_replay(lib, t: pa.Table, spec: dict, g: dict, K: int, chunk: int, limit: int) -> tuple[dict, list]:
    t1 = time.perf_counter()
    c = bookfeed.wide_columns(t, spec)
    P = ctypes.POINTER(ctypes.c_double)

    def arr(cols):
        a = (ctypes.c_void_p * len(cols))()
        for i, x in enumerate(cols):
            a[i] = _ptr(x)
        return a
    ptrs = [arr(c[k]) for k in ("bpx", "bq", "apx", "aq")]
    t2 = time.perf_counter()
    cfg, outs = make_cfg(g, K, chunk, limit)
    stats = (ctypes.c_int64 * 2)()
    rc = lib.replay_wide(ctypes.byref(cfg), ctypes.c_int64(len(c["ts"])), ctypes.c_int64(spec["K"]), *ptrs, stats)
    assert rc == 0
    t3 = time.perf_counter()
    return {"prep_s": t2 - t1, "replay_s": t3 - t2, "messages": stats[0], "updates": stats[1]}, outs


def mbo_replay(lib, rec: np.ndarray, g: dict, K: int, chunk: int, limit: int, fast: bool = False) -> tuple[dict, list]:
    t2 = time.perf_counter()
    cfg, outs = make_cfg(g, K, chunk, limit)
    stats = (ctypes.c_int64 * 2)()
    fn = lib.replay_mbo_fast if fast else lib.replay_mbo  # fast: best bid and ask only (K = 1)
    rc = fn(ctypes.byref(cfg), _ptr(rec), ctypes.c_int64(len(rec)), stats)
    assert rc == 0
    return {"replay_s": time.perf_counter() - t2, "messages": stats[0], "updates": stats[1]}, outs


def replay_pipeline(lib, fmt: str, files: dict, spec: dict, g: dict, K: int, chunk: int, limit: int, threads: int):
    """File to book state for one format. Returns (stage dict, output arrays or None)."""
    import tparquet
    kind = spec["kind"]
    if fmt == "aura":
        t0 = time.perf_counter()
        d = aura_book(files["aura"], K, 0 if threads > 1 else 1)
        return {"decode_s": time.perf_counter() - t0}, d
    if fmt.startswith("dbn"):
        base = fmt.replace("_fast", "")
        t0 = time.perf_counter()
        rec = dbn_records_from(files[base], "mbo", base == "dbn_zst")
        t1 = time.perf_counter()
        st, outs = mbo_replay(lib, rec, g, K, chunk, limit, fast=fmt.endswith("_fast"))
        st["decode_s"] = t1 - t0
        return st, outs
    t0 = time.perf_counter()
    if fmt == "tparquet":
        t = tparquet.read_table(files[fmt])
    else:
        t = pq.read_table(files[fmt], use_threads=threads > 1)
    st, outs = (flat_replay if kind == "flat" else wide_replay)(lib, t, spec, g, K, chunk, limit)
    st["decode_s"] = time.perf_counter() - t0 - st["prep_s"] - st["replay_s"]
    return st, outs


def aura_outputs_to_numbers(d: dict, g: dict, n: int):
    """Aura's float arrays to the grid's integer numbers (price number, quantity number), MISSING for NaN."""
    miss = np.iinfo(np.int64).min
    out = []
    for px, q in (("bid_px", "bid_qty"), ("ask_px", "ask_qty")):
        p = d[px][:n]
        out.append(np.where(np.isnan(p), miss, np.round(np.nan_to_num(p) * g["pmul"])).astype(np.int64))
        out.append(np.round(d[q][:n] * g["qmul"]).astype(np.int64))
    return out


def replay_numbers(outs: list, g: dict, n: int, K: int):
    """C replay output (price index, quantity) to the same integer numbers."""
    miss = np.iinfo(np.int64).min
    res = []
    for s in range(2):
        px = outs[2 * s][: n * K].reshape(n, K)
        res.append(np.where(px == miss, miss, g["pmin_n"] + px * g["tick"]))
        res.append(outs[2 * s + 1][: n * K].reshape(n, K))
    return res


def naive_arrays(top: list, K: int):
    miss = np.iinfo(np.int64).min
    n = len(top)
    bp = np.full((n, K), miss, np.int64); bq = np.zeros((n, K), np.int64)
    ap = np.full((n, K), miss, np.int64); aq = np.zeros((n, K), np.int64)
    for i, (b, a) in enumerate(top):
        for k, (p, q) in enumerate(b):
            bp[i, k], bq[i, k] = p, q
        for k, (p, q) in enumerate(a):
            ap[i, k], aq[i, k] = p, q
    return [bp, bq, ap, aq]


# ==================================================================================================
# Phases


def load_state(a) -> dict:
    out = pathlib.Path(a.out)
    return json.load(open(out)) if out.exists() else {"environment": baseline.environment(), "files": {}}


def save_state(a, st: dict) -> None:
    out = pathlib.Path(a.out)
    tmp = out.with_suffix(".tmp")
    tmp.write_text(json.dumps(st, indent=1))
    os.replace(tmp, out)


def entries_of(a) -> list[dict]:
    es = json.load(open(a.sets))["files"]
    return [e for e in es if not a.ids or e["id"] in a.ids]


def phase_prepare(a) -> None:
    st = load_state(a)
    scratch, big = pathlib.Path(a.scratch), pathlib.Path(a.big_dir)
    big.mkdir(parents=True, exist_ok=True)
    root = baseline.DATA_ROOT
    for i, e in enumerate(entries_of(a), 1):
        if e["id"] in st["files"] and "formats" in st["files"][e["id"]] and not a.redo:
            print(f"=== prepare {i}: {e['id']} done already")
            continue
        print(f"=== prepare {i}: {e['id']}", flush=True)
        res = baseline.prepare_one(e, root, scratch, {})
        if e["id"] in bookfeed.BOOKS:
            spec = bookfeed.BOOKS[e["id"]]
            t = baseline.load_source(e, root)
            g = bookfeed.file_grid(t, spec)
            conv = bookfeed.flat_to_mbo if spec["kind"] == "flat" else bookfeed.wide_to_mbo
            rec, dropped = conv(t, spec, g)
            dp, dz = big / f"{e['id']}.mbo.dbn", big / f"{e['id']}.mbo.dbn.zst"
            bookfeed.write_mbo(rec, dp, dz)
            res["grid"] = g
            res["formats"]["dbn"] = {"file": str(dp), "bytes": dp.stat().st_size}
            res["formats"]["dbn_zst"] = {"file": str(dz), "bytes": dz.stat().st_size}
            res["dbn_note"] = {"dbn_kind": "mbo", "dropped_columns": dropped, "lossy": []}
            res["dbn_records"] = int(len(rec))
            res["dbn_messages"] = int(((rec["flags"] & bookfeed.F_LAST) != 0).sum())
            print(f"[{e['id']}] mbo: {len(rec):,} records, {dp.stat().st_size:,} B, zst {dz.stat().st_size:,} B", flush=True)
            del rec, t
        elif res.get("dbn_note"):
            res["dbn_records"] = res["rows"]
        res["dbn_kind"] = res.get("dbn_note", {}).get("dbn_kind")
        st["files"][e["id"]] = res
        save_state(a, st)


def file_paths(res: dict) -> dict:
    return {k: v["file"] for k, v in res["formats"].items() if "bytes" in v and pathlib.Path(v["file"]).exists()}


def phase_verify(a) -> None:
    lib = build_lib(pathlib.Path(a.scratch))
    st = load_state(a)
    for e in entries_of(a):
        if e["id"] not in bookfeed.BOOKS:
            continue
        res = st["files"][e["id"]]
        spec = bookfeed.BOOKS[e["id"]]
        files = file_paths(res)
        g = res["grid"]
        K = min(TOP, spec["levels"])
        t = baseline.load_source(e, baseline.DATA_ROOT)
        if spec["kind"] == "flat":
            c = bookfeed.flat_columns(t, spec)
            rows = bookfeed.rows_for_messages(c, VERIFY_MSGS)
            msgs, nm = bookfeed.flat_messages(c, g, rows)
        else:
            c = bookfeed.wide_columns(t, spec)
            msgs = bookfeed.wide_messages(c, g, VERIFY_MSGS)
        n = min(VERIFY_MSGS, len(msgs))
        want = naive_arrays(bookfeed.naive_top(msgs, K, n), K)
        out: dict = {"messages_checked": n, "top_k": K}
        fast_ok = spec["kind"] == "flat"  # the optimised loop is run on the update books
        for fmt in ("aura", "parquet_default", "parquet_tuned", "tparquet", "dbn", "dbn_zst") + (("dbn_fast", "dbn_zst_fast") if fast_ok else ()):
            if fmt.replace("_fast", "") not in files:
                continue
            try:
                ok = True
                if fmt == "aura":
                    d = aura_book(files[fmt], K, 1)
                    got = aura_outputs_to_numbers(d, g, n)
                    got = [x.reshape(n, K) for x in got]
                    ok = all(np.array_equal(x, y) for x, y in zip(got, want))
                    out[fmt] = {"top_k_match": ok, "top_of_book_match": all(np.array_equal(x[:, :1], y[:, :1]) for x, y in zip(got, want))}
                else:
                    for kk, label in (((K, "top_k_match"), (1, "top_of_book_match")) if not fmt.endswith("_fast") else ((1, "top_of_book_match"),)):
                        _, outs = replay_pipeline(lib, fmt, files, spec, g, kk, n + 16, n, 1)
                        got = replay_numbers(outs, g, n, kk)
                        m = all(np.array_equal(x, y[:, :kk]) for x, y in zip(got, want))
                        out.setdefault(fmt, {})[label] = m
                        ok = ok and m
                print(f"[{e['id']}] verify {fmt}: {out[fmt]}", flush=True)
            except Exception as ex:  # noqa: BLE001
                out[fmt] = {"error": f"{type(ex).__name__}: {ex}"}
                print(f"[{e['id']}] verify {fmt}: FAILED {ex}", flush=True)
                traceback.print_exc()
        res.setdefault("verify", {}).update(out)
        save_state(a, st)


def phase_time(a) -> None:
    scratch = pathlib.Path(a.scratch)
    lib = build_lib(scratch)
    exe = pathlib.Path(os.environ.get("CARGO_TARGET_DIR", scratch / "cargo-target")) / "release" / "dbn-iter"
    st = load_state(a)
    st["aura_label"] = aura_label()
    for i, e in enumerate(entries_of(a), 1):
        res = st["files"].get(e["id"])
        if not res or "formats" not in res:
            continue
        files = file_paths(res)
        for k in ("dbn", "dbn_zst"):  # the DBN order-by-order files may live on a disk: bring them into the page cache
            if k in files:
                with open(files[k], "rb") as fh:
                    while fh.read(64 << 20):
                        pass
        cores, busy = machine.pick_cores(1)
        core = cores[0]
        os.sched_setaffinity(0, {core})
        batch = {"core": core, "core_busy": busy, "loadavg_before": machine.load()}
        print(f"=== time {i}: {e['id']} on core {core} {busy} load {batch['loadavg_before']}", flush=True)
        if a.what in ("all", "iteration"):
            it = {}
            for label, (fn, per) in iteration_jobs(res, e, files, lib).items():
                it[label] = measure(fn, lib, per)
                it[label]["unit"] = "rows" if not label.startswith("dbn") else "dbn records"
                print(f"  iter {label}: {it[label].get('per_s', 0) / 1e6:.2f} M/s, {it[label].get('cycles_per_unit', 0):.1f} cyc/rec, "
                      f"spread {it[label].get('spread', 0):.2f} {it[label].get('error', '')}", flush=True)
            kind = res.get("dbn_kind")
            if kind and exe.exists():
                for k, zst in (("dbn", False), ("dbn_zst", True)):
                    for mode in (("decoder", "raw") if not zst else ("decoder",)):
                        label = f"{k}_rust_{mode}"
                        try:
                            it[label] = rust_dbn(exe, files[k], kind, zst, mode, core)
                            it[label]["unit"] = "dbn records"
                            print(f"  iter {label}: {it[label]['per_s'] / 1e6:.2f} M/s, {it[label]['cycles_per_unit']:.1f} cyc/rec, spread {it[label]['spread']:.2f}", flush=True)
                        except Exception as ex:  # noqa: BLE001
                            it[label] = {"error": str(ex)[-300:]}
            res["iteration"] = {"core": core, "results": it, "loadavg_before": batch["loadavg_before"], "core_busy": busy}
        if a.what in ("all", "replay") and e["id"] in bookfeed.BOOKS:
            spec = bookfeed.BOOKS[e["id"]]
            g = res["grid"]
            rp = {}
            for cores_n, label in ((1, "1t"), (4, "4t")):
                if cores_n == 4:
                    cs, bz = machine.pick_cores(4)
                    os.sched_setaffinity(0, set(cs))
                    rp["cores_4t"] = cs
                else:
                    os.sched_setaffinity(0, {core})
                for K, name in ((1, "best"), (min(TOP, spec["levels"]), "top")):
                    for fmt in ("aura", "parquet_default", "parquet_tuned", "tparquet", "dbn", "dbn_zst"):
                        if fmt not in files or (cores_n == 4 and fmt.startswith("dbn")):
                            continue
                        ver = res.get("verify", {}).get(fmt, {})
                        if not (ver.get("top_k_match") and ver.get("top_of_book_match")):
                            rp.setdefault(label, {}).setdefault(name, {})[fmt] = {"error": "not verified against the naive book"}
                            continue
                        chunk = 4096
                        fn = (lambda fmt=fmt, K=K, cn=cores_n: _timed_replay(lib, fmt, files, spec, g, K, chunk, cn))
                        m = measure(fn, lib, None, mt=cores_n > 1)
                        rp.setdefault(label, {}).setdefault(name, {})[fmt] = m
                        msgs = m.get("messages") or (res.get("dbn_messages") if fmt.startswith("dbn") else None)
                        if "median" in m and msgs:
                            m["messages_per_s"] = msgs / m["median"]["wall_s"]
                            m["cycles_per_message"] = m["median"]["cycles"] / msgs if m["median"]["cycles"] and cores_n == 1 else None
                            if m.get("updates"):
                                m["level_updates_per_s"] = m["updates"] / m["median"]["wall_s"]
                                m["cycles_per_level_update"] = m["median"]["cycles"] / m["updates"] if cores_n == 1 and m["median"]["cycles"] else None
                        print(f"  replay {label} {name} {fmt}: " + (m.get("error") or f"{m.get('messages_per_s', 0) / 1e6:.2f} M msg/s, wall {m['median']['wall_s']:.3f} s, spread {m['spread']:.2f}"), flush=True)
            os.sched_setaffinity(0, {core})
            res["replay"] = rp
        res.setdefault("time_batches", []).append({**batch, "loadavg_after": machine.load()})
        os.sched_setaffinity(0, set(range(os.cpu_count())))
        save_state(a, st)


def phase_dbnfast(a) -> None:
    """DBN best-bid-and-ask replay, plain and optimised, from RAM and end to end from the zstd file (update books)."""
    lib = build_lib(pathlib.Path(a.scratch))
    st = load_state(a)
    st["aura_label"] = aura_label()
    for e in entries_of(a):
        spec = bookfeed.BOOKS.get(e["id"])
        if not spec or spec["kind"] != "flat":
            continue
        res = st["files"][e["id"]]
        files, g = file_paths(res), res["grid"]
        ver = res.get("verify", {})
        if not all(ver.get(f, {}).get("top_of_book_match") for f in ("dbn", "dbn_zst", "dbn_fast", "dbn_zst_fast")):
            print(f"[{e['id']}] DBN loops not verified, skipped", flush=True)
            continue
        core = machine.pick_cores(1)[0][0]
        os.sched_setaffinity(0, {core})
        rec = dbn_records_from(files["dbn"], "mbo", False)  # in RAM before the timed rounds
        msgs = res["dbn_messages"]
        jobs = {
            "dbn_ram_plain": lambda: mbo_replay(lib, rec, g, 1, 4096, 0)[0],
            "dbn_ram_fast": lambda: mbo_replay(lib, rec, g, 1, 4096, 0, fast=True)[0],
            "dbn_zst_end_to_end_plain": lambda: replay_pipeline(lib, "dbn_zst", files, spec, g, 1, 4096, 0, 1)[0],
            "dbn_zst_end_to_end_fast": lambda: replay_pipeline(lib, "dbn_zst_fast", files, spec, g, 1, 4096, 0, 1)[0],
        }
        out = {"core": core, "loadavg_before": machine.load(), "messages": msgs, "records": res["dbn_records"]}
        for label, fn in jobs.items():
            m = measure(fn, lib, None)
            if "median" in m:
                m["messages_per_s"] = msgs / m["median"]["wall_s"]
                m["cycles_per_message"] = m["median"]["cycles"] / msgs
                m["cycles_per_record"] = m["median"]["cycles"] / res["dbn_records"]
            out[label] = m
            print(f"[{e['id']}] {label}: " + (m.get("error") or f"{m['messages_per_s'] / 1e6:.2f} M msg/s, {m['cycles_per_message']:.1f} cyc/msg, {m['cycles_per_record']:.1f} cyc/record, spread {m['spread']:.2f}"), flush=True)
        out["loadavg_after"] = machine.load()
        res["dbn_fast"] = out
        os.sched_setaffinity(0, set(range(os.cpu_count())))
        save_state(a, st)


def _timed_replay(lib, fmt, files, spec, g, K, chunk, cores_n) -> dict:
    st, d = replay_pipeline(lib, fmt, files, spec, g, K, chunk, 0, cores_n)
    if fmt == "aura":
        st["messages"] = len(d["bid_px"])
        st["updates"] = 0
    return st


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("phase", choices=["prepare", "verify", "time", "dbnfast"])
    ap.add_argument("--sets", default=str(HERE / "sets" / "public.json"))
    ap.add_argument("--scratch", required=True)
    ap.add_argument("--big-dir", help="prepare: where the (large) DBN order-by-order files go")
    ap.add_argument("--out", required=True)
    ap.add_argument("--ids", nargs="*")
    ap.add_argument("--redo", action="store_true")
    ap.add_argument("--what", choices=["all", "iteration", "replay"], default="all")
    a = ap.parse_args()
    {"prepare": phase_prepare, "verify": phase_verify, "time": phase_time, "dbnfast": phase_dbnfast}[a.phase](a)


if __name__ == "__main__":
    main()
