"""Decode speed of every instruction-set variant of the core against the scalar one.

    python python/tests/isa_bench.py [--rows N] [--rounds R] [--columns] [--files F.aura ...]

Writes a few synthetic tables (trades, quotes, order-book updates, small-alphabet integers), or takes --files,
then times aura_file_read_blocks over every column (decimals as doubles, one thread) with and without checksum
checks, and aura_crc32 over the whole file. Each variant (AURA_ISA, every one this CPU runs) runs in a child
process of its own; the variants alternate round by round, each child reports its best of 5 repetitions, and the
table shows the median over rounds. --columns adds each column decoded on its own (with the columns it is
predicted from). Pin it to one core (taskset) for stable numbers.
"""
from __future__ import annotations

import argparse
import json
import os
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))


def tables(n: int) -> dict[str, object]:
    rng = np.random.default_rng(42)
    ts = 1_750_000_000_000_000 + np.cumsum(rng.integers(0, 4000, n))
    trades = {
        "ts": ts,
        "price": np.round(60_000 + np.cumsum(rng.integers(-3, 4, n)) * 0.1, 1),
        "qty": np.round(rng.lognormal(-4, 1.5, n), 5),
        "is_buy": np.repeat(rng.random(n // 3 + 1) < 0.5, 3)[:n],
        "trade_id": 9_000_000_000 + np.arange(n, dtype=np.int64),
    }
    bid = 60_000 + np.cumsum(rng.integers(-1, 2, n)) * 0.1
    quotes = {
        "ts": ts,
        "bid": np.round(bid, 1),
        "ask": np.round(bid + rng.choice([0.1, 0.2, 0.3], n, p=[0.8, 0.15, 0.05]), 1),
        "bid_size": np.round(rng.integers(1, 20_000, n) * 0.001, 3),
        "ask_size": np.round(rng.integers(1, 20_000, n) * 0.001, 3),
    }
    m = n // 2
    book = {
        "ts": 1_700_000_000_000 + np.cumsum(rng.integers(0, 20, m)),
        "side": np.where(rng.integers(0, 2, m) == 1, "bid", "ask").astype(object),
        "price": np.round(100 + rng.integers(-50, 50, m) * 0.01, 2),
        "qty": np.round(rng.integers(0, 40, m) * 0.5, 1),
    }
    alpha = {"ts": np.arange(n, dtype=np.int64)}
    for k in (2, 4, 12, 40, 200):
        p = np.exp(-3.0 * np.arange(k) / k)
        alpha[f"s{k}"] = rng.choice(k, n, p=p / p.sum()).astype(np.int64) * 3
    return {"trades": trades, "quotes": quotes, "book": book, "alphabets": alpha}


def write_all(n: int, out: Path) -> list[Path]:
    import aura

    paths = []
    for name, t in tables(n).items():
        p = out / f"{name}.aura"
        if name == "book":
            aura.write_book(str(p), t)
        else:
            aura.write(str(p), t)
        paths.append(p)
    return paths


def child(files: list[str], columns: bool = False) -> None:
    """Runs under AURA_LIB: best-of-5 seconds per file for decode, decode with CRC, and CRC alone."""
    import ctypes
    from ctypes import byref, c_void_p

    import capi  # noqa: F401  (declares the stored-form read calls and their structs on aura._core)
    from aura import _core as C

    L = C.load_lib()
    L.aura_simd.restype = ctypes.c_char_p
    L.aura_crc32.argtypes = [ctypes.POINTER(ctypes.c_uint8), ctypes.c_int64, ctypes.c_uint32]
    L.aura_crc32.restype = ctypes.c_uint32
    out = {"simd": L.aura_simd().decode(), "files": {}}
    for path in files:
        data = Path(path).read_bytes()
        buf = (ctypes.c_uint8 * len(data)).from_buffer_copy(data)
        f = c_void_p()
        assert L.aura_file_open_mem(byref(f), buf, len(data), 0) == 0
        sc = L.aura_file_schema(f).contents
        npar, nch, nb = L.aura_file_parent_rows(f), L.aura_file_child_rows(f), L.aura_file_num_blocks(f)
        outs = (C.AuraColOutC * C.AURA_MAX_COLUMNS)()
        keep = []
        for i in range(sc.num_columns):  # every column as stored (strings as ids), outputs allocated once
            sl = sc.columns[i]
            rows = max(npar if sl.axis == 0 else nch, 1)
            width = {C.AURA_KIND_BOOL: 1, C.AURA_KIND_STR: 4, C.AURA_KIND_BYTES16: 16}.get(sl.phys_kind, 8)
            a, nl = np.zeros(rows * width, np.uint8), np.zeros(rows, np.uint8)
            keep += [a, nl]
            outs[i].data = a.ctypes.data
            outs[i].nulls = nl.ctypes.data_as(ctypes.POINTER(ctypes.c_uint8))
            outs[i].out_is_f64 = int(sl.phys_kind == C.AURA_KIND_FLOAT64)  # decimals as doubles, as read() does
        mask = C.AuraMaskC.of(range(sc.num_columns))

        def best(fn):
            t = []
            for _ in range(5):
                t0 = time.perf_counter()
                fn()
                t.append(time.perf_counter() - t0)
            return min(t)

        def dec(verify):
            assert L.aura_file_read_blocks(f, 0, nb, byref(mask), outs, None, 1, verify) == 0

        dec(1)  # warm up (and fault in the outputs)
        res = out["files"][Path(path).stem] = {
            "rows": int(npar + nch), "bytes": len(data),
            "decode": best(lambda: dec(0)), "decode_crc": best(lambda: dec(1)),
            "crc": best(lambda: L.aura_crc32(buf, len(data), 0)),
        }
        if columns:  # each column alone (with the columns it is predicted from)
            for i in range(sc.num_columns):
                one = C.AuraMaskC.of([i])
                res["col:" + sc.columns[i].name.decode()] = best(
                    lambda: L.aura_file_read_blocks(f, 0, nb, byref(one), outs, None, 1, 0))
        L.aura_file_close(f)
    print(json.dumps(out))


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--rows", type=int, default=2_000_000)
    ap.add_argument("--rounds", type=int, default=5)
    ap.add_argument("--columns", action="store_true", help="also time each column on its own")
    ap.add_argument("--files", nargs="*", help="time these .aura files instead of the synthetic tables")
    ap.add_argument("--child", nargs="*")
    a = ap.parse_args()
    if a.child is not None:
        child(a.child, a.columns)
        return

    import ctypes

    import aura

    L = aura._core.load_lib()
    L.aura_isa_list.restype = ctypes.c_char_p
    variants = L.aura_isa_list().decode().split(",")
    with tempfile.TemporaryDirectory() as d:
        files = a.files or [str(p) for p in write_all(a.rows, Path(d))]
        runs: dict[str, list[dict]] = {v: [] for v in variants}
        names = {}
        for r in range(a.rounds):
            for v in (variants if r % 2 == 0 else variants[::-1]):
                env = dict(os.environ, AURA_ISA=v)
                env["PYTHONPATH"] = str(Path(aura.__file__).resolve().parent.parent) + os.pathsep + env.get("PYTHONPATH", "")
                cmd = [sys.executable, __file__, *(["--columns"] if a.columns else []), "--child", *files]
                res = subprocess.run(cmd, env=env, capture_output=True, text=True, check=True)
                got = json.loads(res.stdout)
                names[v] = got["simd"]
                runs[v].append(got["files"])

    def med(kind, f, key):
        return statistics.median(run[f][key] for run in runs[kind])

    others = [v for v in variants if v != "scalar"]
    print(f"Decode benchmark, variants {', '.join(names[v] for v in variants)}: one thread, median of {a.rounds} "
          "rounds (each the best of 5); ns per row, speedup against scalar")
    head = f"{'file':<14} {'rows':>9} {'MB':>6}  {'what':<16} {'scalar':>8}"
    for v in others:
        head += f" {v:>8} {'x':>6}"
    print(head)
    for f in runs["scalar"][0]:
        info = runs["scalar"][0][f]
        rows, mb = info["rows"], info["bytes"] / 1e6
        keys = [("decode", "decode"), ("decode_crc", "decode+crc"), ("crc", "crc32")]
        keys += [(k, k[4:]) for k in info if k.startswith("col:")]
        for key, label in keys:
            base = med("scalar", f, key)
            line = f"{f:<14} {rows:>9} {mb:>6.1f}  {label[:16]:<16} {base * 1e9 / rows:>8.2f}"
            for v in others:
                t = med(v, f, key)
                line += f" {t * 1e9 / rows:>8.2f} {base / t:>5.2f}x"
            print(line)
    print(json.dumps({v: runs[v] for v in variants}), file=sys.stderr)


if __name__ == "__main__":
    main()
