"""Tables and reads for test_isa.py, run in a child process with AURA_ISA naming one instruction-set variant.

    python isa_cases.py isa                     print the variant in use and the variants available
    python isa_cases.py write DIR               write every case to DIR/<name>.aura
    python isa_cases.py read OUT DIR...         read every file of every DIR in several ways, pickle to OUT
    python isa_cases.py mutants OUT DIR         the same for damaged copies of the files (checksums not verified)
    python isa_cases.py crc                     print the inputs on which aura_crc32 differs from zlib.crc32

The data is deterministic, so two variants given the same arguments must produce the same files and results.
The tables are chosen to reach every SIMD kernel: symbol alphabets of 2 to 1000 values with and without
contexts, dictionary residuals that fit int16, int32 and int64, escapes, copy and special symbols, constant and
varying steps, flips, decimal floats at every scale, floats with exceptions and nulls, 16-byte ids, strings,
text stored as numbers, trades, quotes, flat and wide order books, and lengths around the 32-row interleave.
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


def _many_columns(n: int, seed: int) -> dict[str, np.ndarray]:
    """48 columns for the planner's screens: walks, sums of two, decimals, raw-float products and ratios, flags"""
    rng = np.random.default_rng(seed)
    t: dict[str, np.ndarray] = {"ts": 1_700_000_000_000 + np.cumsum(rng.integers(1, 50, n))}
    for j in range(47):
        if j % 6 == 5:
            t[f"m{j}"] = t[f"m{j - 1}"] * t[f"m{j - 3}"] if j % 12 == 5 else t[f"m{j - 1}"] / (t[f"m{j - 3}"] + 1.0)
        elif j % 6 == 4:
            t[f"m{j}"] = np.round(rng.lognormal(0, 1, n), 3)
        elif j % 6 == 3:
            t[f"m{j}"] = rng.random(n) < 0.3
        else:
            t[f"m{j}"] = np.cumsum(rng.integers(-20, 21, n)) + 10_000 * (j % 7 + 1)
    return t


def _contexts(n: int, seed: int) -> bytes:
    """Explicit context modes through the C API: alphabets coded under 2 to 8 contexts."""
    rng = np.random.default_rng(seed)
    C = capi.C
    columns = [dict(name="ts", kind=0, op=AUTO, cm=AUTO), dict(name="side", kind=C.AURA_KIND_BOOL, op=AUTO, cm=AUTO)]
    cols = [np.cumsum(rng.integers(0, 6, n)).astype(np.int64), (rng.random(n) < 0.4).astype(np.uint8)]
    for j, cm in enumerate((C.AURA_CTX_ZERO2, C.AURA_CTX_SIGN3, C.AURA_CTX_DT6, C.AURA_CTX_DT_FLIP4,
                            C.AURA_CTX_DEPTH8, C.AURA_CTX_PRICE_PATH5, AUTO)):
        for k in (2, 4, 9, 40):
            columns.append(dict(name=f"c{j}_{k}", kind=0, op=0, cm=cm, cs=j % 2))
            cols.append(_alphabet(rng, n, k, 2.0) * (1 + j))
    S = capi.schema(columns, ts_column=0)
    rc, data, _ = capi.write(S, [(n, 0, None, [(c, None, False) for c in cols])])
    assert rc == 0, rc
    return data


def _trades(n: int, seed: int) -> pa.Table:
    rng = np.random.default_rng(seed)
    px = np.round(30_000 + np.cumsum(rng.integers(-5, 6, n)) * 0.1, 1)
    return pa.table({
        "ts": pa.array(1_700_000_000_000_000 + np.cumsum(rng.integers(0, 5000, n)), pa.timestamp("us", tz="UTC")),
        "id": pa.array(10_000_000 + np.arange(n) + np.cumsum(rng.random(n) < 0.01), pa.int64()),
        "price": pa.array(px, pa.float64()),
        "qty": pa.array(np.round(rng.integers(1, 100_000, n) * 1e-5, 5), pa.float64()),
        "is_buyer_maker": pa.array(rng.random(n) < 0.5, pa.bool_()),
        "symbol": pa.array(np.where(rng.random(n) < 0.9, "BTCUSDT", "ETHUSDT").tolist(), pa.string()),
    })


def _quotes(n: int, seed: int) -> pa.Table:
    rng = np.random.default_rng(seed)
    bid = 500_000 + np.cumsum(rng.integers(-2, 3, n))
    ask = bid + rng.choice([1, 1, 1, 2, 3, 50], n)
    return pa.table({
        "ts": pa.array(1_700_000_000_000 + np.cumsum(rng.integers(0, 40, n)), pa.timestamp("ms", tz="UTC")),
        "bid_px": pa.array(bid / 100, pa.float64()),
        "bid_qty": pa.array(np.round(rng.integers(1, 9000, n) * 0.001, 3), pa.float64()),
        "ask_px": pa.array(ask / 100, pa.float64()),
        "ask_qty": pa.array(np.round(rng.integers(1, 9000, n) * 0.001, 3), pa.float64()),
    })


def _scales(n: int, seed: int) -> bytes:
    """Decimal columns at every scale 0..18 through the C API (ticks up to 2^53, the FMA / division edges)."""
    rng = np.random.default_rng(seed)
    C = capi.C
    columns, cols = [], []
    for sc in range(19):
        columns.append(dict(name=f"s{sc}", kind=C.AURA_KIND_FLOAT64, scale=sc))
        t = rng.integers(-(1 << 53), 1 << 53, n) >> rng.integers(0, 54, n)
        t[:8] = [0, 1, -1, 1 << 51, -(1 << 51), (1 << 52) + 1, 1 << 53, -(1 << 53)]
        cols.append(t.astype(np.int64))
    S = capi.schema(columns)
    rc, data, _ = capi.write(S, [(n, 0, None, [(c, None, False) for c in cols])])
    assert rc == 0, rc
    return data


def _places(n: int, seed: int) -> pa.Table:
    """Decimals of 18, 20 and 30 places stored at the places each block needs (docs/SPEC.md 4.7): places that change
    along the rows and from value to value, values off the grid, beyond int64 at every scale, and nulls."""
    rng = np.random.default_rng(seed)

    def col(ticks, places, scale: int, bits: int, nulls=None) -> pa.Array:
        v = [int(t) * 10 ** (scale - int(p)) for t, p in zip(ticks, places)]
        for k in rng.choice(n, n // 200 + 1, replace=False):
            v[k] = [v[k] + 1, 10**37 + int(k), -(10**36) - 1, 0][k % 4]
        raw = b"".join((x & ((1 << bits) - 1)).to_bytes(bits // 8, "little") for x in v)
        valid = None if nulls is None else pa.py_buffer(np.packbits(~nulls, bitorder="little").tobytes())
        t = pa.decimal128(38, scale) if bits == 128 else pa.decimal256(76, scale)
        return pa.Array.from_buffers(t, n, [valid, pa.py_buffer(raw)])

    price = 1_000_000 + np.cumsum(rng.integers(-60, 61, n))
    by_row = np.array([2, 5, 0, 8])[np.arange(n) * 4 // n]
    mixed = np.array([0, 1, 2, 2, 2, 3, 5, 8])[rng.integers(0, 8, n)]
    return pa.table({
        "price": col(price, by_row, 18, 128),
        "near": col(price + rng.integers(0, 3, n), by_row, 18, 256),
        "size": col(rng.integers(1, 10**7, n), mixed, 18, 128, rng.random(n) < 0.1),
        "signed": col(rng.integers(-(10**7), 10**7, n), mixed, 20, 128),
        "fine": col(rng.integers(-(10**5), 10**5, n), np.full(n, 4), 30, 256),
    })


def _lane_mix(rng: np.random.Generator, n: int, dict_vals: list, p_dict: float, p_copy: float, wide: bool) -> np.ndarray:
    """Items drawn from a skewed dictionary, short-distance repeats, and escapes (some beyond 56 bits)"""
    hi = np.where(wide & (rng.random(n) < 0.3), 1 << 62, 1 << 40)
    x = rng.integers(-hi, hi)
    kind = rng.random(n)
    if dict_vals:
        w = 0.6 ** np.arange(len(dict_vals))
        pick = rng.choice(len(dict_vals), size=n, p=w / w.sum())
        use = kind < p_dict
        x[use] = np.asarray(dict_vals, np.int64)[pick[use]]
    dist = rng.integers(1, 9, n)
    for i in np.flatnonzero((kind >= p_dict) & (kind < p_dict + p_copy) & (np.arange(n) >= 8)):
        x[i] = x[i - dist[i]]
    return x


# lane cases: (dictionary values, share of dictionary items, share of copies, wide escapes, nullable, unsigned)
LANES = {
    "int16_dict_copies": (list(range(-6, 7)), 0.55, 0.30, False, False, False),
    "int16_dict_nulls": (list(range(0, 12)), 0.75, 0.0, False, True, False),
    "int32_dict_copies": ([100_000 * k for k in range(1, 9)], 0.6, 0.25, False, False, False),
    "int64_dict_nulls": ([(1 << 40) + k for k in range(10)], 0.7, 0.0, True, True, False),
    "hot_cold_split": (list(range(40)), 0.95, 0.0, False, False, False),
    "hot_cold_nulls": (list(range(40)), 0.9, 0.0, False, True, False),
    "escapes_only_wide": ([], 0.0, 0.0, True, False, False),
    "unsigned_dict": (list(range(0, 15)), 0.75, 0.0, False, False, True),
}


def lane_case(name: str, n: int = 140_000) -> tuple[bytes, np.ndarray, np.ndarray | None]:
    """A one-column RAW file whose L_CDE lanes mix dictionary items, escapes, copies and special codes."""
    dvals, p_dict, p_copy, wide, nullable, unsigned = LANES[name]
    rng = np.random.default_rng(sum(map(ord, name)))
    x = _lane_mix(rng, n, dvals, p_dict, p_copy, wide)
    if unsigned:
        x = np.abs(x)
    nulls = (rng.random(n) < 0.08).astype(np.uint8) if nullable else None
    C = capi.C
    flags = (C.AURA_COL_NULLABLE if nullable else 0) | (C.AURA_COL_UNSIGNED if unsigned else 0)
    S = capi.schema([dict(name="x", kind=C.AURA_KIND_INT64, flags=flags, op=C.AURA_OP_RAW)])
    rc, data, _ = capi.write(S, [(n, 0, None, [(x, nulls, False)])])
    assert rc == 0, rc
    return data, x, nulls


def _bitlen_values(rng: np.random.Generator, n: int, top: int) -> np.ndarray:
    """n values whose bit lengths are spread evenly over 0..top (top <= 64), signs mixed, the extremes included"""
    bl = rng.integers(0, top + 1, n)
    mag = [((1 << (b - 1)) + int(rng.integers(0, 1 << min(b - 1, 62)))) if b else 0 for b in bl]
    sgn = rng.random(n) < 0.5
    out = np.array([(-int(m) if s else int(m)) for m, s in zip(mag, sgn)], dtype=object)
    out = np.clip(out, -(1 << 63), (1 << 63) - 1).astype(np.int64)
    if top >= 64 and n >= 4:
        out[:4] = [np.iinfo(np.int64).min, np.iinfo(np.int64).max, 0, -1]
    return out


def bitlen_case(kind: str, n: int) -> tuple[bytes, np.ndarray, np.ndarray | None]:
    """A one-column RAW file for the batched item path: escapes of every bit length next to dictionary items,
    copies and nulls. kind: all_bits (0..64 bits: classes wider than one 64-bit load), narrow (0..50 bits),
    escapes_only, dict_only, copies, nulls."""
    rng = np.random.default_rng(sum(map(ord, kind)) * 1000 + n)
    nullable = kind == "nulls"
    if kind == "dict_only":
        x = rng.choice(np.array([0, 3, -7, 12, 100, -1000, 5], np.int64), n)
    elif kind == "escapes_only":
        x = rng.integers(-(1 << 30), 1 << 30, n)
    else:
        x = _bitlen_values(rng, n, 50 if kind == "narrow" else 64)
        d = rng.random(n) < 0.3
        x[d] = rng.choice(np.array([0, 1, -2, 40, 777], np.int64), int(d.sum()))
        if kind == "copies":
            dist = rng.integers(1, 9, n)
            for i in np.flatnonzero((rng.random(n) < 0.25) & (np.arange(n) >= 8)):
                x[i] = x[i - dist[i]]
    nulls = (rng.random(n) < 0.1).astype(np.uint8) if nullable else None
    C = capi.C
    S = capi.schema([dict(name="x", kind=C.AURA_KIND_INT64, flags=C.AURA_COL_NULLABLE if nullable else 0,
                          op=C.AURA_OP_RAW)])
    rc, data, _ = capi.write(S, [(n, 0, None, [(x, nulls, False)])])
    assert rc == 0, rc
    return data, x, nulls


def run_case(nullable: bool, n: int = 150_000) -> tuple[bytes, np.ndarray, np.ndarray | None]:
    """A one-column file with L_RLE lanes: values held for 1 to 9 rows, with null runs"""
    rng = np.random.default_rng(21 + nullable)
    lens = rng.integers(1, 10, n)
    reps = np.cumsum(lens)
    nrun = int(np.searchsorted(reps, n)) + 1
    vals = rng.integers(-5, 60, nrun).astype(np.int64)
    x = np.repeat(vals, lens[:nrun])[:n]
    nulls = None
    if nullable:
        nulls = np.repeat(rng.random(nrun) < 0.1, lens[:nrun])[:n].astype(np.uint8)
    C = capi.C
    S = capi.schema([dict(name="x", kind=C.AURA_KIND_INT64, flags=C.AURA_COL_NULLABLE if nullable else 0,
                          op=C.AURA_OP_RAW)])
    rc, data, _ = capi.write(S, [(n, 0, None, [(x, nulls, False)])])
    assert rc == 0, rc
    return data, x, nulls


def _texts(n: int, seed: int) -> dict[str, np.ndarray]:
    """Text stored as numbers: integer, UUID and clock text, a few values of each that are not of the form."""
    rng = np.random.default_rng(seed)
    ids = 6_000_000_000 + np.cumsum(rng.integers(1, 50, n))
    raw = rng.integers(0, 256, (n, 16), dtype=np.uint8)
    hx = [r.tobytes().hex() for r in raw]
    ns = 9 * 3600 * 10**9 + np.cumsum(rng.integers(1, 10**6, n))
    t = {
        "ts": 1_700_000_000_000 + np.arange(n, dtype=np.int64) * 250,
        "id": np.array([str(x) for x in ids], dtype=object),
        "uuid": np.array([f"{h[:8]}-{h[8:12]}-{h[12:16]}-{h[16:20]}-{h[20:]}" for h in hx], dtype=object),
        "clock": np.array([f"{x // 3600 // 10**9:02d}:{x // 60 // 10**9 % 60:02d}:{x // 10**9 % 60:02d}."
                           f"{x % 10**9:09d}" for x in ns], dtype=object),
    }
    for k, bad in (("id", "007"), ("uuid", "not a uuid"), ("clock", "09:61")):
        t[k][rng.integers(0, n, 20)] = bad
    return t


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
    out["many_columns"] = aura.write_bytes(_many_columns(20_001, 17))
    out["contexts"] = _contexts(n, 11)
    out["contexts_short"] = _contexts(1001, 12)
    out["trades"] = aura.write_bytes(_trades(n, 13))
    out["quotes"] = aura.write_bytes(_quotes(n, 14))
    out["scales"] = _scales(70_001, 15)
    out["decimal_places"] = aura.write_bytes(_places(20_000, 16), block_size=4096)
    out["texts"] = aura.write_bytes(_texts(70_003, 16), block_size=16_384)
    for name in LANES:
        out[f"lane_{name}"] = lane_case(name)[0]
    for nullable in (False, True):
        out[f"runs_{'nulls' if nullable else 'plain'}"] = run_case(nullable)[0]
    for kind in ("all_bits", "narrow", "copies", "nulls"):
        for m in (15, 33, 70_001):
            out[f"bitlen_{kind}_n{m}"] = bitlen_case(kind, m)[0]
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


MUTANT_FILES = ("ints_default", "ints_n33", "floats", "nullable", "ids", "bools", "book", "wide", "contexts_short",
                "trades", "quotes", "lane_int16_dict_copies", "lane_hot_cold_nulls")


def mutants(data: bytes, count: int = 12) -> list[bytes]:
    """Copies of a file with one byte changed, spread over the whole file."""
    rng = np.random.default_rng(len(data))
    out = []
    for pos in np.linspace(16, len(data) - 1, count).astype(int):
        b = bytearray(data)
        b[pos] ^= int(rng.integers(1, 256))
        out.append(bytes(b))
    return out


def _isa() -> str:
    lib = aura._core.load_lib()
    lib.aura_simd.restype = ctypes.c_char_p
    lib.aura_isa_list.restype = ctypes.c_char_p
    return f"{lib.aura_simd().decode()} {lib.aura_isa_list().decode()}"


def _crc_mismatches() -> list:
    """aura_crc32 has PCLMUL, PMULL and CRC32-instruction paths for long inputs and short tails"""
    import random
    import zlib

    lib = aura._core.load_lib()
    lib.aura_crc32.argtypes = [ctypes.c_char_p, ctypes.c_int64, ctypes.c_uint32]
    lib.aura_crc32.restype = ctypes.c_uint32
    rnd = random.Random(7)
    buf = rnd.randbytes(1 << 17)
    cases = [(n, rnd.randrange(64), 0) for n in range(300)]
    cases += [(rnd.randrange(1 << 16), rnd.randrange(64), rnd.randrange(1 << 32)) for _ in range(300)]
    return [(n, off, seed) for n, off, seed in cases
            if lib.aura_crc32(buf[off:off + n], n, seed) != zlib.crc32(buf[off:off + n], seed)]


def main(argv: list[str]) -> None:
    if argv[0] == "isa":
        print(_isa())
        return
    if argv[0] == "crc":
        print(_crc_mismatches())
        return
    mode = argv[0]
    if mode == "write":
        d = Path(argv[1])
        d.mkdir(parents=True, exist_ok=True)
        for name, data in cases().items():
            (d / f"{name}.aura").write_bytes(data)
        return
    out, dirs = Path(argv[1]), [Path(x) for x in argv[2:]]
    res = {}
    for d in dirs:
        for p in sorted(d.glob("*.aura")):
            if mode == "read":
                res[(d.name, p.stem)] = reads(p.read_bytes())
            elif mode == "mutants":
                if p.stem in MUTANT_FILES:
                    for j, m in enumerate(mutants(p.read_bytes())):
                        res[(d.name, f"{p.stem}#{j}")] = reads(m, verify=False, quick=True)
            else:
                raise SystemExit(f"unknown mode {mode!r}")
    with open(out, "wb") as fh:
        pickle.dump(res, fh)


if __name__ == "__main__":
    main(sys.argv[1:])
