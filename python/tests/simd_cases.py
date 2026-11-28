"""Tables and reads for test_simd.py, run in a child process with AURA_LIB naming one build of the core.

    python simd_cases.py simd               print the SIMD kernels of the core (aura_simd)
    python simd_cases.py write DIR          write every case to DIR/<name>.aura
    python simd_cases.py read DIR OUT       read every file in DIR in several ways, pickle the results to OUT
    python simd_cases.py mutants DIR OUT    the same for damaged copies of the files (checksums not verified)

The data is deterministic, so two builds given the same arguments must produce the same files and results.
The tables are chosen to reach every SIMD kernel: symbol alphabets of 2 to 1000 values with and without
contexts, dictionary residuals that fit int16, int32 and int64, constant and varying steps, flips, decimal and
raw floats with nulls, 16-byte ids, strings, order books, and lengths around the 32-row interleave.
"""
from __future__ import annotations

import ctypes
import hashlib
import os
import pickle
import sys
from pathlib import Path

import numpy as np
import pyarrow as pa

sys.path.insert(0, str(Path(__file__).resolve().parent))
import aura  # noqa: E402
import capi  # noqa: E402  (loads the same core through AURA_LIB)

AUTO = 255


def _alphabet(rng: np.random.Generator, n: int, k: int, skew: float) -> np.ndarray:
    """n draws from k distinct spread-out values; skew > 0 makes low symbols more frequent."""
    vals = np.cumsum(rng.integers(1, 9, k)) * (3 if k % 2 else 1)
    p = np.exp(-skew * np.arange(k) / max(k, 1))
    return vals[rng.choice(k, n, p=p / p.sum())].astype(np.int64)


def _ints(n: int, seed: int) -> dict[str, np.ndarray]:
    rng = np.random.default_rng(seed)
    t = {
        "ts": 1_700_000_000_000 + np.arange(n, dtype=np.int64) * 250,
        "ts_jitter": 1_700_000_000_000_000 + np.cumsum(rng.integers(0, 2000, n)),
        "walk": 400_000 + np.cumsum(rng.integers(-3, 4, n)),
        "walk_wide": np.cumsum(rng.integers(-40_000, 40_001, n)),
        "big": (1 << 62) + np.cumsum(rng.integers(-5, 6, n)),
        "near_min": np.full(n, -(1 << 63), np.int64) + rng.integers(0, 3, n),
        "huge_steps": np.cumsum(rng.integers(-(1 << 55), 1 << 55, n)),
    }
    for k in (2, 3, 4, 5, 8, 12, 16, 17, 33, 100, 256, 1000):
        t[f"sym{k}"] = _alphabet(rng, n, k, 3.0)
        t[f"flat{k}"] = _alphabet(rng, n, k, 0.0)
    t["sym16_wide"] = _alphabet(rng, n, 16, 2.0) * 70_000  # dictionary entries beyond int16
    t["sym8_huge"] = _alphabet(rng, n, 8, 2.0) * (1 << 40)  # beyond int32
    t["mostly_one"] = np.where(rng.random(n) < 0.002, rng.integers(-1000, 1000, n), 7)
    t["runs"] = np.repeat(rng.integers(0, 50, n // 20 + 1), 20)[:n]
    return t


def _floats(n: int, seed: int) -> dict[str, np.ndarray]:
    rng = np.random.default_rng(seed)
    px = np.round(100 + np.cumsum(rng.integers(-2, 3, n)) * 0.01, 2)
    off = px.copy()
    off[rng.integers(0, n, n // 500)] += 1e-9  # exceptions off the grid
    off[::997] = -0.0
    nan = px.copy()
    nan[rng.random(n) < 0.01] = np.nan
    return {
        "ts": 1_700_000_000_000_000_000 + np.cumsum(rng.integers(1, 10**6, n)),
        "px": px,
        "px_exc": off,
        "px_nan": nan,
        "qty": np.round(rng.integers(1, 5000, n) * 0.001, 3),
        "raw": rng.standard_normal(n),
        "f32": rng.standard_normal(n).astype(np.float32),
        "f16": (rng.integers(0, 2000, n) * 0.25).astype(np.float16),
        "big_dec": np.round(rng.integers(-(1 << 52), 1 << 52, n) * 0.01, 2),
    }


def _nullable(n: int, seed: int) -> pa.Table:
    rng = np.random.default_rng(seed)
    mask = rng.random(n) < 0.05
    words = np.array(["", "a", "bb", "ccc", "ES", "NQ", "a much longer string value", "été"], dtype=object)
    return pa.table({
        "ts": pa.array(1_600_000_000 + np.arange(n), pa.int64()),
        "i": pa.array(rng.integers(-50, 50, n), pa.int64(), mask=mask),
        "u8": pa.array(rng.integers(0, 4, n).astype(np.uint8), pa.uint8(), mask=np.roll(mask, 3)),
        "px": pa.array(np.round(rng.integers(1000, 1100, n) * 0.5, 1), pa.float64(), mask=np.roll(mask, 7)),
        "flag": pa.array(rng.random(n) < 0.3, pa.bool_(), mask=np.roll(mask, 11)),
        "s": pa.array(words[rng.integers(0, len(words), n)].tolist(), pa.string(), mask=np.roll(mask, 13)),
        "many_s": pa.array([f"id-{v}" for v in rng.integers(0, 5000, n)], pa.string()),
    })


def _ids(n: int, seed: int) -> pa.Table:
    rng = np.random.default_rng(seed)
    fixed = np.frombuffer(bytes(range(16)) * n, np.uint8).reshape(n, 16).copy()
    fixed[:, 3] = rng.integers(0, 256, n)
    fixed[:, 9] = rng.integers(0, 4, n)
    fixed[:, 15] ^= rng.integers(0, 2, n).astype(np.uint8)
    rand = rng.integers(0, 256, (n, 16), dtype=np.uint8)
    t = pa.binary(16)
    return pa.table({
        "masked": pa.FixedSizeBinaryArray.from_buffers(t, n, [None, pa.py_buffer(fixed.tobytes())]),
        "random": pa.FixedSizeBinaryArray.from_buffers(t, n, [None, pa.py_buffer(rand.tobytes())]),
    })


def _bools(n: int, seed: int) -> dict[str, np.ndarray]:
    rng = np.random.default_rng(seed)
    return {
        "ts": np.arange(n, dtype=np.int64) * 3,
        "coin": rng.random(n) < 0.5,
        "rare": rng.random(n) < 0.01,
        "runs": np.repeat(rng.random(n // 37 + 1) < 0.5, 37)[:n],
        "side": np.where(rng.random(n) < 0.8, 0, 1).cumsum() % 2 == 1,
    }


def _book(n: int, seed: int) -> dict[str, np.ndarray]:
    rng = np.random.default_rng(seed)
    return {
        "ts": 1_700_000_000_000 + np.cumsum(rng.integers(0, 20, n)),
        "side": np.where(rng.integers(0, 2, n) == 1, "bid", "ask").astype(object),
        "price": np.round(100 + rng.integers(-50, 50, n) * 0.01, 2),
        "qty": np.round(rng.integers(0, 40, n) * 0.5, 1),
    }


def _wide(n: int, seed: int) -> dict[str, np.ndarray]:
    rng = np.random.default_rng(seed)
    mid = 1000 + np.cumsum(rng.integers(-1, 2, n))
    t: dict[str, np.ndarray] = {"ts": 1_700_000_000_000 + np.arange(n) * 100}
    for lv in range(5):
        t[f"bid_{lv}_price"] = np.round((mid - 1 - lv) * 0.1, 1)
        t[f"bid_{lv}_size"] = np.round(rng.integers(1, 300, n) * 0.01, 2)
        t[f"ask_{lv}_price"] = np.round((mid + 1 + lv) * 0.1, 1)
        t[f"ask_{lv}_size"] = np.round(rng.integers(1, 300, n) * 0.01, 2)
    return t


def _contexts(n: int, seed: int) -> bytes:
    """Explicit context modes through the C API: alphabets coded under 2 to 8 contexts."""
    rng = np.random.default_rng(seed)
    C = capi.C
    slots = [dict(name="ts", kind=0, op=AUTO, cm=AUTO), dict(name="side", kind=C.AURA_KIND_BOOL, op=AUTO, cm=AUTO)]
    cols = [np.cumsum(rng.integers(0, 6, n)).astype(np.int64), (rng.random(n) < 0.4).astype(np.uint8)]
    for j, cm in enumerate((C.AURA_CTX_ZERO2, C.AURA_CTX_SIGN3, C.AURA_CTX_DT6, C.AURA_CTX_DT_FLIP4,
                            C.AURA_CTX_DEPTH8, C.AURA_CTX_PRICE_PATH5, AUTO)):
        for k in (2, 4, 9, 40):
            slots.append(dict(name=f"c{j}_{k}", kind=0, op=0, cm=cm, cs=j % 2))
            cols.append(_alphabet(rng, n, k, 2.0) * (1 + j))
    S = capi.schema(slots, ts_slot=0)
    rc, data, _ = capi.write(S, [(n, 0, None, [(c, None, False) for c in cols])])
    assert rc == 0, rc
    return data


def cases() -> dict[str, bytes]:
    n = 200_003  # four blocks; the last one ends off the 32-row interleave
    out: dict[str, bytes] = {}
    for prof in ("default", "small", "fast"):
        out[f"ints_{prof}"] = aura.write_bytes(_ints(n, 1), profile=prof)
    out["ints_short_block"] = aura.write_bytes(_ints(70_001, 2), block_size=4099)
    for m in (1, 2, 31, 32, 33, 63, 65, 1000):
        out[f"ints_n{m}"] = aura.write_bytes(_ints(m, 3 + m))
    out["floats"] = aura.write_bytes(_floats(n, 4))
    out["floats_small"] = aura.write_bytes(_floats(n, 5), profile="small")
    out["nullable"] = aura.write_bytes(_nullable(100_001, 6))
    out["ids"] = aura.write_bytes(_ids(50_001, 7))
    out["bools"] = aura.write_bytes(_bools(n, 8))
    out["book"] = _book_bytes(_book(150_001, 9))
    out["wide"] = aura.write_bytes(_wide(70_003, 10))
    out["contexts"] = _contexts(n, 11)
    out["contexts_short"] = _contexts(1001, 12)
    return out


def _book_bytes(t: dict[str, np.ndarray]) -> bytes:
    import tempfile

    with tempfile.TemporaryDirectory() as d:
        p = os.path.join(d, "b.aura")
        aura.write_book(p, t)
        return Path(p).read_bytes()


def _digest(res: object) -> object:
    """A read result reduced to (dtype, shape, SHA-256 of the bytes) per array, so results stay small."""
    if isinstance(res, dict):
        return {k: _digest(v) for k, v in res.items()}
    if isinstance(res, list):
        return [_digest(v) for v in res]
    a = np.ascontiguousarray(np.asarray(res))
    raw = pickle.dumps(a.tolist()) if a.dtype == object else a.tobytes()
    return (a.dtype.str, a.shape, hashlib.sha256(raw).hexdigest())


def reads(data: bytes, verify: bool = True, quick: bool = False) -> dict[str, object]:
    """Read one file in several ways (quick: a full read and a scan). An error becomes ("error", ...)."""
    out: dict[str, object] = {}

    def attempt(key, fn):
        try:
            out[key] = fn()
        except Exception as e:  # noqa: BLE001 - the error itself is the result to compare
            out[key] = ("error", type(e).__name__, str(e))

    attempt("full", lambda: _digest(aura.read(data, verify_crc=verify, threads=1)))
    attempt("scan", lambda: [_digest(b) for b in aura.scan(data, verify_crc=verify)])
    if quick:
        return out
    attempt("full_mt", lambda: _digest(aura.read(data, verify_crc=verify, threads=3)))
    attempt("ticks", lambda: _digest(aura.read(data, as_float=False, verify_crc=verify, threads=1)))
    try:
        info = aura.info(data)
    except Exception as e:  # noqa: BLE001
        out["info"] = ("error", type(e).__name__, str(e))
        return out
    names = [c["name"] for c in info["columns"]]
    if len(names) > 2:
        attempt("cols", lambda: _digest(aura.read(data, columns=names[-2:], verify_crc=verify, threads=1)))
    lo, hi = info["time_range"] or (None, None)
    if isinstance(lo, int) and isinstance(hi, int) and hi > lo:
        a, b = lo + (hi - lo) // 3, lo + 2 * (hi - lo) // 3
        attempt("range", lambda: _digest(aura.read(data, start=a, end=b, verify_crc=verify, threads=1)))
    if info["order_book"]:
        attempt("depth", lambda: _digest(aura.read(data, depth=5, verify_crc=verify, threads=1)))
    return out


MUTANT_FILES = ("ints_default", "ints_n33", "floats", "nullable", "ids", "bools", "book", "wide", "contexts_short")


def mutants(data: bytes, count: int = 12) -> list[bytes]:
    """Copies of a file with one byte changed, spread over the whole file."""
    rng = np.random.default_rng(len(data))
    out = []
    for pos in np.linspace(16, len(data) - 1, count).astype(int):
        b = bytearray(data)
        b[pos] ^= int(rng.integers(1, 256))
        out.append(bytes(b))
    return out


def _simd_name() -> str:
    lib = aura._core.load_lib()
    lib.aura_simd.restype = ctypes.c_char_p
    return lib.aura_simd().decode()


def main(argv: list[str]) -> None:
    if argv[0] == "simd":
        print(_simd_name())
        return
    mode, d = argv[0], Path(argv[1])
    if mode == "write":
        d.mkdir(parents=True, exist_ok=True)
        for name, data in cases().items():
            (d / f"{name}.aura").write_bytes(data)
        return
    files = sorted(d.glob("*.aura"))
    if mode == "read":
        res = {p.stem: reads(p.read_bytes()) for p in files}
    elif mode == "mutants":
        res = {}
        for p in files:
            if p.stem in MUTANT_FILES:
                for j, m in enumerate(mutants(p.read_bytes())):
                    res[f"{p.stem}#{j}"] = reads(m, verify=False, quick=True)
    else:
        raise SystemExit(f"unknown mode {mode!r}")
    with open(argv[2], "wb") as fh:
        pickle.dump(res, fh)


if __name__ == "__main__":
    main(sys.argv[1:])
