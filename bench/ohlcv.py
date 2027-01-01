#!/usr/bin/env python3
"""Reproducible benchmark for Aura's parallel OHLCV bar synthesis (`aura.ohlcv` / `aura_ohlcv`).

Usage:
    python bench/ohlcv.py trades.aura --price price --qty qty [--ts ts] [--threads 1,4,8] [--cold]
    python bench/ohlcv.py --synthetic [--rows 12917730] [--threads 1,4,8] [--cold]

Reports warm median wall clock (ms) and throughput (M trades/s) across arbitrary timeframes (100ms, 1s,
5s, 1m, 7m, 1h, 1d) and zoomed chart viewport windows (1h -> 1s, 5m -> 100ms), plus optional cold-disk
runs with page-cache eviction (POSIX `posix_fadvise(..., POSIX_FADV_DONTNEED)`).
"""

from __future__ import annotations

import argparse
import os
import pathlib
import platform
import statistics
import subprocess
import sys
import tempfile
import time

import numpy as np

REPO = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO / "python"))
import aura  # noqa: E402


def _evict_page_cache(path: str) -> None:
    if not hasattr(os, "posix_fadvise"):
        return
    fd = os.open(path, os.O_RDONLY)
    try:
        os.fsync(fd)
        os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
    finally:
        os.close(fd)


def _cpu_name() -> str:
    try:
        with open("/proc/cpuinfo") as f:
            for line in f:
                if line.startswith("model name"):
                    return line.split(":", 1)[1].strip()
    except OSError:
        pass
    return platform.processor() or platform.machine()


def _git_sha() -> str:
    try:
        return subprocess.check_output(["git", "-C", str(REPO), "rev-parse", "--short", "HEAD"], text=True).strip()
    except Exception:
        return "unknown"


def _make_synthetic(path: pathlib.Path, rows: int, *, ticks: bool, seed: int = 20260701) -> None:
    rng = np.random.default_rng(seed)
    base_us = 1_782_864_000_000_000
    chunk = 1_000_000
    cur_t = base_us
    cur_p = 500_000
    with aura.Writer(path, ts="ts") as w:
        done = 0
        while done < rows:
            n = min(chunk, rows - done)
            dt = rng.integers(0, 120_000, size=n, dtype=np.int64)
            ts = cur_t + np.cumsum(dt)
            cur_t = int(ts[-1])
            steps = rng.integers(-3, 4, size=n, dtype=np.int64)
            px_i = cur_p + np.cumsum(steps)
            cur_p = int(px_i[-1])
            qt_i = rng.integers(1, 50_000, size=n, dtype=np.int64)
            if ticks:
                w.write({"ts": ts, "price": px_i, "qty": qt_i})
            else:
                w.write({"ts": ts, "price": px_i / 1e5, "qty": qt_i / 10.0})
            done += n


def _bench_case(
    path: str,
    label: str,
    interval: str,
    *,
    price: str,
    qty: str | None,
    ts: str | None,
    start: int | None,
    end: int | None,
    as_float: bool,
    threads: int,
    rounds: int,
    cold: bool = False,
    c_api: bool = False,
) -> tuple[float, float, int, int]:
    import ctypes
    from aura import _core as C

    def run_once() -> tuple[int, int]:
        if not c_api:
            out = aura.ohlcv(path, interval, price=price, qty=qty, ts=ts, start=start, end=end,
                             as_float=as_float, threads=threads)
            nb = len(out["ts"])
            return nb, (int(out["count"].sum()) if nb else 0)
        keep: list[object] = []
        o = C.AuraOhlcvOptionsC()
        bp = price.encode(); keep.append(bp); o.price_column = bp
        if qty:
            bq = qty.encode(); keep.append(bq); o.qty_column = bq
        if ts:
            bt = ts.encode(); keep.append(bt); o.ts_column = bt
        bi = interval.encode(); keep.append(bi); o.interval_text = bi
        if start is not None:
            vs = C.AuraValueC(kind=C.AURA_V_INT, i=int(start)); keep.append(vs); o.start = ctypes.pointer(vs)
        if end is not None:
            ve = C.AuraValueC(kind=C.AURA_V_INT, i=int(end)); keep.append(ve); o.end = ctypes.pointer(ve)
        o.out_flags = 0 if as_float else C.AURA_OUT_TICKS
        o.nthreads = threads
        o.verify_crc = 1
        lib = C.load_lib()
        fp = ctypes.c_void_p()
        rc = lib.aura_file_open_path(ctypes.byref(fp), path.encode(), 0)
        if rc != 0:
            raise RuntimeError(f"open failed: {rc}")
        try:
            ptr = ctypes.POINTER(C.AuraOhlcvC)()
            rc = lib.aura_ohlcv(fp, ctypes.byref(o), ctypes.byref(ptr))
            if rc != 0:
                raise RuntimeError(f"aura_ohlcv failed: {rc}")
            try:
                r = ptr.contents
                return int(r.bars), int(r.rows_scanned)
            finally:
                lib.aura_ohlcv_free(ptr)
        finally:
            lib.aura_file_close(fp)

    if not cold:
        run_once()
    times: list[float] = []
    bars = 0
    rows = 0
    for _ in range(rounds):
        if cold:
            _evict_page_cache(path)
        t0 = time.perf_counter()
        bars, rows = run_once()
        times.append((time.perf_counter() - t0) * 1e3)
    med = statistics.median(times)
    mn = min(times)
    mrows = (rows / (med * 1e-3)) / 1e6 if med > 0 else 0.0
    print(f"| {label:<26} | {threads:>2}T | {bars:>9,} | {med:>7.2f} ms | {mn:>7.2f} ms | {mrows:>6.1f} M/s |")
    return med, mn, bars, rows


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("file", nargs="?", help="path to a trades .aura file")
    ap.add_argument("--price", default="price")
    ap.add_argument("--qty", default="qty")
    ap.add_argument("--ts", default=None)
    ap.add_argument("--threads", default="1,4,8", help="comma-separated thread counts for 1s scaling")
    ap.add_argument("--rounds", type=int, default=11)
    ap.add_argument("--ticks", action="store_true", help="request as_float=False (int64 ticks)")
    ap.add_argument("--c-api", action="store_true", help="call C aura_ohlcv directly (excludes Python NumPy copy)")
    ap.add_argument("--cold", action="store_true", help="also run cold-disk 1s test (posix_fadvise DONTNEED)")
    ap.add_argument("--synthetic", action="store_true", help="generate a synthetic trades file in a temp dir")
    ap.add_argument("--rows", type=int, default=2_000_000, help="rows for --synthetic (default 2,000,000)")
    a = ap.parse_args()

    tmp_ctx = None
    if a.synthetic:
        tmp_ctx = tempfile.TemporaryDirectory(prefix="aura_ohlcv_bench_")
        path = str(pathlib.Path(tmp_ctx.name) / "synth_trades.aura")
        _make_synthetic(pathlib.Path(path), a.rows, ticks=a.ticks)
    else:
        if not a.file:
            ap.error("pass a trades .aura file or --synthetic")
        path = a.file

    try:
        info = aura.info(path)
        n = info["rows"]
        sz = info["file_bytes"]
        t0, t1 = info["time_range"]
        # Determine 1h / 5m in the file's unit from total span or magnitude
        unit_scale = 1 if abs(t0) < 1e11 else 10**3 if abs(t0) < 1e14 else 10**6 if abs(t0) < 1e17 else 10**9
        thr_list = [int(x) for x in a.threads.split(",") if x.strip()]
        best_thr = max(thr_list)

        import ctypes
        lib = aura._core.load_lib()
        lib.aura_simd.restype = ctypes.c_char_p
        isa = lib.aura_simd().decode()
        print(f"CPU: {_cpu_name()} | commit: {_git_sha()} | ISA: {isa}")
        print(f"File: {path} | rows={n:,} | blocks={info['blocks']} | size={sz/1e6:.2f} MB ({sz/n:.2f} B/row) | mode={'ticks' if a.ticks else 'float64'}")
        print()
        print("| Query | Thr | Bars | Median | Min | Throughput |")
        print("| :--- | ---: | ---: | ---: | ---: | ---: |")

        for thr in thr_list:
            _bench_case(path, "Full -> 1s", "1s", price=a.price, qty=a.qty, ts=a.ts,
                        start=None, end=None, as_float=not a.ticks, threads=thr, rounds=a.rounds, c_api=a.c_api)
        for iv in ("100ms", "5s", "1m", "7m", "1h", "1d"):
            _bench_case(path, f"Full -> {iv}", iv, price=a.price, qty=a.qty, ts=a.ts,
                        start=None, end=None, as_float=not a.ticks, threads=best_thr, rounds=a.rounds, c_api=a.c_api)
        _bench_case(path, "1h window -> 1s", "1s", price=a.price, qty=a.qty, ts=a.ts,
                    start=t0, end=t0 + 3600 * unit_scale, as_float=not a.ticks, threads=1, rounds=a.rounds, c_api=a.c_api)
        _bench_case(path, "5m window -> 100ms", "100ms", price=a.price, qty=a.qty, ts=a.ts,
                    start=t0, end=t0 + 300 * unit_scale, as_float=not a.ticks, threads=1, rounds=a.rounds, c_api=a.c_api)
        if a.cold:
            _bench_case(path, "COLD disk -> 1s", "1s", price=a.price, qty=a.qty, ts=a.ts,
                        start=None, end=None, as_float=not a.ticks, threads=best_thr, rounds=5, cold=True, c_api=a.c_api)
    finally:
        if tmp_ctx is not None:
            tmp_ctx.cleanup()


if __name__ == "__main__":
    main()
