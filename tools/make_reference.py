"""Write the reference files of tests/reference/ (see its README.md) into a folder.

    python3 tools/make_reference.py tests/reference

Every input is synthetic and made here from fixed seeds (no clock, no machine facts, no file of this machine), so
running it twice, under another instruction set (AURA_ISA=scalar) or with another number of writer threads gives
the same bytes. Per case it writes the input table, the .aura file the writer makes from it with the case's call,
and the expected outputs of a read; tests/reference/manifest.json lists them with their SHA-256, index.txt is the
same list in lines for the Rust test, and the coverage table of README.md is made from tools/aura_walk.py, which
walks each file by the spec alone. Regenerate after a deliberate format change (bump AURA_VERSION and update
docs/SPEC.md first) or a change of the writer's choices (no version bump) and commit the folder;
test_reference.py and tests/reference.rs then hold the core to it.
"""
from __future__ import annotations

import hashlib
import json
import os
import struct
import sys
from pathlib import Path
from typing import Any, Callable

import numpy as np
import pyarrow as pa

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "python"))
sys.path.insert(0, str(ROOT / "python" / "tests"))
sys.path.insert(0, str(ROOT / "tools"))

import aura  # noqa: E402
import book_naive  # noqa: E402
import reference_io as rio  # noqa: E402
from aura_walk import walk  # noqa: E402

M64 = (1 << 64) - 1


# ------------------------------------------------------------------------------------------------ deterministic data
def mix(seed: int, n: int) -> np.ndarray:
    """n pseudo-random uint64 (splitmix64 of seed * 2^32 + i): the same on every machine and NumPy version."""
    with np.errstate(over="ignore"):
        z = (np.arange(n, dtype=np.uint64) + np.uint64((seed << 32) & M64)) * np.uint64(0x9E3779B97F4A7C15)
        z = (z ^ (z >> np.uint64(30))) * np.uint64(0xBF58476D1CE4E5B9)
        z = (z ^ (z >> np.uint64(27))) * np.uint64(0x94D049BB133111EB)
        return z ^ (z >> np.uint64(31))


def ints(seed: int, n: int, lo: int, hi: int) -> np.ndarray:
    """n integers in lo .. hi - 1"""
    return (mix(seed, n) % np.uint64(hi - lo)).astype(np.int64) + lo


def walk_ints(seed: int, n: int, start: int, lo: int, hi: int) -> np.ndarray:
    return start + np.cumsum(ints(seed, n, lo, hi))


def mask(seed: int, n: int, every: int) -> np.ndarray:
    """about one row in `every` True"""
    return ints(seed, n, 0, every) == 0


def unit(seed: int, n: int) -> np.ndarray:
    return (mix(seed, n) >> np.uint64(11)).astype(np.float64) / float(1 << 53)


def T(name: str, **kw: Any) -> dict[str, Any]:
    """A reference type: {"type": name, ...parameters, "hold": ...}"""
    return {"type": name, **kw}


def arr(values: Any, t: dict[str, Any], nulls: Any = None) -> Any:
    """An Arrow array of type t from Python or NumPy values, with nulls where `nulls` is True."""
    typ = rio.arrow_type(t)
    m = None if nulls is None else np.asarray(nulls, dtype=bool)
    if t["type"] == "null":
        return pa.nulls(len(values))
    if isinstance(values, np.ndarray) and values.dtype.kind in "iufb" and t["type"] not in ("decimal",):
        if t["type"] in ("timestamp", "date64", "time64", "duration"):
            a = pa.array(values.astype(np.int64), pa.int64(), mask=m).cast(typ)
        elif t["type"] in ("date32", "time32"):
            a = pa.array(values.astype(np.int32), pa.int32(), mask=m).cast(typ)
        else:
            a = pa.array(values, typ, mask=m)
    else:
        vals = list(values)
        if m is not None:
            vals = [None if m[k] else v for k, v in enumerate(vals)]
        a = pa.array(vals, typ)
    return a


# ------------------------------------------------------------------------------------------------ cases
class Case:
    def __init__(self, name: str, covers: list[str], columns: list[tuple[str, dict[str, Any], Any]], *,
                 call: str = "write", opts: dict[str, Any] | None = None, plan: str | None = None,
                 reads: list[dict[str, Any]] | None = None, book: dict[str, Any] | None = None,
                 why: str = "", large: str | None = None) -> None:
        self.name, self.covers, self.columns, self.call = name, covers, columns, call
        self.opts, self.plan, self.reads, self.book = dict(opts or {}), plan, reads or [], book
        self.why, self.large = why, large


CASES: list[Callable[[], Case]] = []
REFUSED: list[dict[str, Any]] = []


def case(fn: Callable[[], Case]) -> Callable[[], Case]:
    CASES.append(fn)
    return fn


def plan_text(block_rows: int, time: str, lines: list[str], profile: str = "default") -> str:
    return f"aura-plan version=11 block_rows={block_rows} profile={profile} time={time}\n" + \
        "".join(ln + "\n" for ln in lines)


@case
def types_integers() -> Case:
    n = 40
    nul = mask(11, n, 7)
    i8 = ints(1, n, -128, 128); i8[:2] = [-128, 127]
    i16 = ints(2, n, -32768, 32768)
    i32 = ints(3, n, -(1 << 31), 1 << 31)
    i64 = (mix(4, n).view(np.int64)); i64[:2] = [-(1 << 63), (1 << 63) - 1]
    u64 = mix(5, n); u64[:2] = [M64, 1 << 63]
    return Case("types_integers", ["1.5", "4.4", "10"], [
        ("i8", T("int8"), arr(i8, T("int8"), nul)),
        ("i16", T("int16"), arr(i16, T("int16"))),
        ("i32", T("int32"), arr(i32, T("int32"), nul)),
        ("i64", T("int64"), arr(i64, T("int64"))),
        ("u8", T("uint8"), arr(ints(6, n, 0, 256), T("uint8"))),
        ("u16", T("uint16"), arr(ints(7, n, 0, 65536), T("uint16"), nul)),
        ("u32", T("uint32"), arr(ints(8, n, 0, 1 << 32), T("uint32"))),
        ("u64", T("uint64"), arr(u64, T("uint64"), nul)),
    ], opts={"ts": False}, why="every integer width, signed and unsigned, their extreme values and nulls")


@case
def types_floats() -> Case:
    n = 64
    nul = mask(21, n, 9)
    f16 = (ints(22, n, -2000, 2000) / 8).astype(np.float16)
    f16[:4] = [np.inf, -np.inf, np.nan, -0.0]
    f32d = (ints(23, n, 0, 100000) / 100).astype(np.float32)               # exact at 2 decimals as float32
    f32b = mix(24, n).astype(np.uint32).view(np.float32).copy()              # any bit pattern
    f32b[np.isnan(f32b)] = 1.5
    f64d = ints(25, n, -50000, 50000) / 100.0
    f64d[3], f64d[9], f64d[15], f64d[20] = -0.0, np.inf, np.nan, 0.1 + 0.2   # off the grid: exceptions
    f64r = (mix(26, n) >> np.uint64(2)).view(np.float64).copy()
    f64r[~np.isfinite(f64r)] = 2.0
    return Case("types_floats", ["1.1", "1.5", "4.6"], [
        ("f16", T("float16"), arr(f16, T("float16"), nul)),
        ("f32_dec", T("float32"), arr(f32d, T("float32"))),
        ("f32_bits", T("float32"), arr(f32b, T("float32"), nul)),
        ("f64_dec", T("float64"), arr(f64d, T("float64"))),
        ("f64_raw", T("float64"), arr(f64r, T("float64"), nul)),
    ], opts={"ts": False}, why="float16 bits, float32 at a decimal scale and as bit patterns, float64 at a decimal scale "
                               "with exceptions (-0.0, inf, NaN, a value off the grid) and as raw bits")


@case
def types_decimals() -> Case:
    import decimal as D
    n = 24
    nul = mask(31, n, 6)
    d32 = [D.Decimal(int(v)).scaleb(-2) for v in ints(32, n, -10**8, 10**8)]
    d64 = [D.Decimal(int(v)).scaleb(-4) for v in ints(33, n, -10**17, 10**17)]
    big = [int(v) * (10**15 if k % 5 == 0 else 1) for k, v in enumerate(ints(34, n, -10**12, 10**12))]
    d128 = [D.Decimal(v).scaleb(-6) for v in big]                           # some beyond int64: 128-bit exceptions
    d256 = [D.Decimal(int(v)).scaleb(-3) for v in ints(35, n, -10**15, 10**15)]
    return Case("types_decimals", ["1.5", "4.6", "11.5"], [
        ("d32", T("decimal", width=4, precision=9, scale=2), arr(d32, T("decimal", width=4, precision=9, scale=2), nul)),
        ("d64", T("decimal", width=8, precision=18, scale=4), arr(d64, T("decimal", width=8, precision=18, scale=4))),
        ("d128", T("decimal", width=16, precision=38, scale=6), arr(d128, T("decimal", width=16, precision=38, scale=6), nul)),
        ("d256", T("decimal", width=32, precision=76, scale=3), arr(d256, T("decimal", width=32, precision=76, scale=3))),
    ], opts={"ts": False}, why="decimals of 4, 8, 16 and 32 bytes; 128-bit values beyond int64 as exceptions")


@case
def decimal_places() -> Case:
    # four blocks of 32 rows; the values of `price` need 2, 5, 0 and 3 places of the 18 of its type
    import decimal as D
    n = 128
    with D.localcontext() as c:
        c.prec = 80
        nul = mask(36, n, 9)
        t38 = T("decimal", width=16, precision=38, scale=18)
        t76 = T("decimal", width=32, precision=76, scale=30)
        ticks, places = walk_ints(37, n, 6_000_000, -40, 41), np.repeat([2, 5, 0, 3], 32)
        price = [D.Decimal(int(v)).scaleb(-int(p)) for v, p in zip(ticks, places)]
        qty = [D.Decimal(int(v)).scaleb(-1) for v in ints(38, n, 1, 5000)]
        quote = [p * q for p, q in zip(price, qty)]
        price[40] += D.Decimal(1).scaleb(-18)                                  # off the grid of its block
        price[90] = D.Decimal(10**38 - 1).scaleb(-18)                          # the largest decimal of 38 digits
        price[91] = -price[90]
        wide = [D.Decimal(int(v)).scaleb(-4) for v in ints(39, n, -10**9, 10**9)]
    lines = ["price: decimal(38,18,16) kind=int64 pred=step scale=5 flags=nullable,exceptions pos=0",
             "qty: decimal(38,18,16) kind=int64 pred=raw scale=1 flags=exceptions pos=1",
             "quote: decimal(38,18,16) kind=int64 pred=product(qty,price) scale=6 flags=exceptions pos=2",
             "wide: decimal(76,30,32) kind=int64 pred=raw scale=4 flags=exceptions pos=3"]
    return Case("decimal_places", ["4.7", "1.5", "3.3"], [
        ("price", t38, arr(price, t38, nul)), ("qty", t38, arr(qty, t38)), ("quote", t38, arr(quote, t38)),
        ("wide", t76, arr(wide, t76)),
    ], plan=plan_text(32, "-", lines), why="Format 1.3 (version 14): decimals of 18 and 30 places stored at the places "
                                           "each block needs (2, 5, 0 and 3), rests (a value off its grid, the largest "
                                           "and smallest value of 38 digits), nulls, and a PRODUCT of two such columns")


@case
def types_times() -> Case:
    n = 20
    nul = mask(41, n, 5)
    base = 1_767_225_600  # 2026-01-01T00:00:00Z
    s = base + np.cumsum(ints(42, n, 0, 90))
    cols = [
        ("t_s", T("timestamp", unit="s", tz="Europe/Paris"), arr(s, T("timestamp", unit="s", tz="Europe/Paris"))),
        ("t_ms", T("timestamp", unit="ms", tz="UTC"), arr(s * 1000 + ints(43, n, 0, 1000), T("timestamp", unit="ms", tz="UTC"), nul)),
        ("t_us", T("timestamp", unit="us"), arr(s * 10**6 + ints(44, n, 0, 10**6), T("timestamp", unit="us"))),
        ("t_ns", T("timestamp", unit="ns"), arr(s * 10**9 + ints(45, n, 0, 10**9), T("timestamp", unit="ns"), nul)),
        ("d32", T("date32"), arr(s // 86400, T("date32"))),
        ("d64", T("date64"), arr((s // 86400) * 86_400_000, T("date64"), nul)),
        ("tm32_s", T("time32", unit="s"), arr(ints(46, n, 0, 86400), T("time32", unit="s"))),
        ("tm32_ms", T("time32", unit="ms"), arr(ints(47, n, 0, 86_400_000), T("time32", unit="ms"), nul)),
        ("tm64_us", T("time64", unit="us"), arr(ints(48, n, 0, 86_400_000_000), T("time64", unit="us"))),
        ("tm64_ns", T("time64", unit="ns"), arr(ints(49, n, 0, 86_400_000_000_000), T("time64", unit="ns"))),
        ("dur_s", T("duration", unit="s"), arr(ints(50, n, -1000, 1000), T("duration", unit="s"))),
        ("dur_ms", T("duration", unit="ms"), arr(ints(51, n, 0, 10**6), T("duration", unit="ms"), nul)),
        ("dur_us", T("duration", unit="us"), arr(ints(52, n, 0, 10**9), T("duration", unit="us"))),
        ("dur_ns", T("duration", unit="ns"), arr(ints(53, n, 0, 10**12), T("duration", unit="ns"))),
    ]
    return Case("types_times", ["1.3", "1.5", "3.3"], cols,
                why="timestamps of every unit with and without a zone (the first one is the time column), dates, "
                    "times of day and durations of every unit")


@case
def types_text() -> Case:
    n = 32
    nul = mask(61, n, 6)
    words = ["", "bid", "ask", "a\x00b", "café", "日本"]
    pick = ints(62, n, 0, len(words))
    s = [words[k] for k in pick]
    b = [bytes([0xFF, k, 0x80]) for k in ints(63, n, 0, 4)]
    fb5 = [bytes([65 + k % 3]) * 5 for k in ints(64, n, 0, 3)]
    fb16 = [bytes([k % 2]) * 16 for k in ints(65, n, 0, 2)]
    uu = [bytes([k % 3] * 16) for k in ints(66, n, 0, 3)]
    flag = ints(67, n, 0, 2).astype(bool)
    idict = ints(68, n, 0, 3) * 1000
    return Case("types_text", ["1.5", "3.3", "8"], [
        ("s", T("string"), arr(s, T("string"), nul)),
        ("b", T("binary"), arr(b, T("binary"))),
        ("s_large", T("string", hold="large"), arr(s, T("string", hold="large"))),
        ("s_view", T("string", hold="view"), arr(s, T("string"), nul)),
        ("s_dict", T("string", hold="dict", index_type="int8", ordered=False), arr(s, T("string"))),
        ("i_dict", T("int64", hold="dict", index_type="int16", ordered=True), arr(idict, T("int64"))),
        ("fb5", T("fixed_binary", fixed_width=5), arr(fb5, T("fixed_binary", fixed_width=5), nul)),
        ("fb16", T("fixed_binary", fixed_width=16), arr(fb16, T("fixed_binary", fixed_width=16))),
        ("uuid", T("uuid"), arr(uu, T("uuid"), nul)),
        ("nothing", T("null"), pa.nulls(n)),
        ("flag", T("bool"), arr(flag, T("bool"), nul)),
    ], opts={"ts": False}, why="text and bytes in every holding (plain, large, view, dictionary), fixed binary of 5 "
                               "and 16 bytes, UUIDs, the NULL type, booleans; few distinct values: dictionaries")


@case
def text_forms() -> Case:
    import uuid as U
    n = 64
    nul = mask(71, n, 13)
    iv = [str(int(v)) for v in ints(72, n, -10**12, 10**12)]
    iv[5], iv[17] = "007", "-0"                                             # not canonical: exceptions
    tv = [f"T-{int(v):06d}.x" for v in walk_ints(73, n, 1000, 1, 50)]
    tv[9] = "T-12.x"                                                         # does not fit the template
    raw = [U.UUID(int=int(v) << 64 | int(w)) for v, w in zip(mix(74, n), mix(75, n))]
    lo = [str(u) for u in raw]
    up = [str(u).upper() for u in raw]
    hl = [u.hex for u in raw]
    hu = [u.hex.upper() for u in raw]
    lo[3], hu[4] = "not-a-uuid", "X" * 32
    return Case("text_forms", ["1.6", "4.6", "8"], [
        ("int_text", T("string"), arr(iv, T("string"), nul)),
        ("tmpl_text", T("string"), arr(tv, T("string"))),
        ("uuid_lower", T("string"), arr(lo, T("string"), nul)),
        ("uuid_upper", T("binary"), arr([x.encode() for x in up], T("binary"))),
        ("uuid_hex_lower", T("string"), arr(hl, T("string"))),
        ("uuid_hex_upper", T("fixed_binary", fixed_width=32), arr([x.encode() for x in hu], T("fixed_binary", fixed_width=32))),
    ], opts={"ts": False}, why="text stored as numbers: integer, template and the four UUID spellings, each with "
                               "rows that do not have the form (exceptions in the column's dictionary) and nulls")


def _pred_table(n: int) -> list[tuple[str, dict[str, Any], Any]]:
    a = walk_ints(81, n, 10_000, -20, 21)
    b = a + ints(82, n, -30, 31)
    sg = ints(83, n, 0, 2)
    key = ints(84, n, 0, 4)
    kval = np.zeros(n, np.int64)
    last = {k: 1000 * (k + 1) for k in range(4)}
    for i in range(n):
        last[int(key[i])] += int(ints(85 + i, 1, -3, 4)[0])
        kval[i] = last[int(key[i])] if i % 9 else 0
    ms = walk_ints(86, n, 1_700_000_000_000, 0, 40)
    us = ms * 1000 + ints(87, n, 0, 900)
    px = walk_ints(88, n, 20_000, -3, 4)
    qty = ints(89, n, 1, 50)
    side = (np.diff(np.concatenate([[px[0]], px])) < 0).astype(np.int64)
    side[::11] ^= 1
    return [
        ("a", T("int64"), arr(a, T("int64"))),
        ("b", T("int64"), arr(b, T("int64"))),
        ("grid", T("int64"), arr(5000 + 7 * np.arange(n) + ints(90, n, -1, 2), T("int64"))),
        ("sg", T("int64"), arr(sg, T("int64"))),
        ("ss", T("int64"), arr(np.cumsum(np.where(sg == 1, -1, 1) * ints(91, n, 0, 5)), T("int64"))),
        ("fl", T("bool"), arr(np.cumsum(mask(92, n, 4)) % 2 == 1, T("bool"))),
        ("d", T("int64"), arr(a + ints(93, n, -2, 3), T("int64"))),
        ("dp", T("int64"), arr(np.concatenate([[a[0]], a[:-1]]) + ints(94, n, 0, 3), T("int64"))),
        ("hi", T("int64"), arr(np.maximum(a, b) + ints(95, n, 0, 3), T("int64"))),
        ("lo", T("int64"), arr(np.minimum(a, b) - ints(96, n, 0, 3), T("int64"))),
        ("px", T("float64"), arr(px / 100, T("float64"))),
        ("qty", T("int64"), arr(qty, T("int64"))),
        ("notional", T("float64"), arr(px * qty / 100, T("float64"))),
        ("key", T("int64"), arr(key, T("int64"))),
        ("ks", T("int64"), arr(kval + 1, T("int64"))),
        ("kst", T("int64"), arr(kval, T("int64"))),
        ("ms", T("int64"), arr(ms, T("int64"))),
        ("us", T("int64"), arr(us, T("int64"))),
        ("side", T("int8"), arr(side, T("int8"))),
    ]


@case
def predictors_stated() -> Case:
    rel = {"grid": "grid", "ss": ("signed_step", "sg"), "fl": "flip", "d": ("diff", "a"), "dp": ("diff_prev", "a"),
           "hi": ("clamp_hi", "a", "b"), "lo": ("clamp_lo", "a", "b"), "notional": ("product", "px", "qty"),
           "ks": ("key_step", "key"), "kst": ("key_state", "key"), "us": ("delta_diff", "ms"),
           "side": ("follow", "px"), "a": "step", "b": ("diff", "a")}
    return Case("predictors_stated", ["5.1", "5.5", "4.3"], _pred_table(96), opts={"ts": False, "relations": rel},
                why="stated relations (5.5): every predictor of 5.1 but LADDER, STATE and FLOAT_EXPR (own case) "
                    "on columns it fits, with a non-zero reference shift (us from ms)")


@case
def float_expressions() -> Case:
    n = 64
    a = 100 + unit(101, n) * 50
    b = 20 + unit(102, n) * 10
    ap = np.concatenate([[np.nan], a[:-1]])
    with np.errstate(invalid="ignore", divide="ignore"):
        ex = [a.copy(), (a - ap) / ap, ((a - ap) / ap) * 100.0, ((a - ap) / ap) * 10000.0, a + b, a - b,
              0.5 * (a + b), a * b, a / b, b / a, a / (a + b), (a - b) / (a + b)]
    cols = [("a", T("float64"), arr(a, T("float64"))), ("b", T("float64"), arr(b, T("float64")))]
    rel: dict[str, Any] = {"a": "plain", "b": "plain"}
    for e, v in enumerate(ex):
        v = np.where(np.isnan(v), 0.0, v)
        cols.append((f"e{e}", T("float64"), arr(v, T("float64"))))
        rel[f"e{e}"] = ("float_expr", "a") if e < 4 else ("float_expr", "a", "b")  # 0..3 read ref_a alone
    cols.append(("f32", T("float32"), arr((a / b).astype(np.float32), T("float32"))))
    rel["f32"] = ("float_expr", "a", "b")
    return Case("float_expressions", ["5.1"], cols, opts={"ts": False, "relations": rel},
                why="FLOAT_EXPR with each of the twelve expressions of 5.1 (one column computed by each), on raw "
                    "doubles and on float32 bit patterns")


@case
def follow_forms() -> Case:
    n, bs = 64, 16
    px = walk_ints(111, n, 5000, -4, 5)
    up = np.diff(np.concatenate([[px[0]], px]))
    rule = np.where(up > 0, 1, np.where(up < 0, 0, -1))
    side = np.zeros(n, np.int64)
    for i in range(n):
        side[i] = rule[i] if rule[i] >= 0 else (side[i - 1] if i else 0)
    side[5] ^= 1
    three = side.copy()
    three[48:] = ints(112, 16, 0, 3)                     # block 3 holds three values: form 0 (steps)
    lines = [
        "px: int64 kind=int64 pred=step pos=0",
        "g: int64 kind=int64 pred=follow(px) form=gaps pos=1",
        "f: int64 kind=int64 pred=follow(px) form=flags pos=2",
        "c: int64 kind=int64 pred=follow form=changes pos=3",
    ]
    return Case("follow_forms", ["5.1", "4.3", "5.5"], [
        ("px", T("int64"), arr(px, T("int64"))),
        ("g", T("int64"), arr(three, T("int64"))),
        ("f", T("int64"), arr(side, T("int64"))),
        ("c", T("int64"), arr(side, T("int64"))),
    ], plan=plan_text(bs, "-", lines), why="FOLLOW in its four block forms (steps in a block of three values, "
                                            "changes, gaps, flags), written from a saved plan that names the forms")


@case
def contexts() -> Case:
    n = 256
    t = walk_ints(121, n, 1000, 0, 3)
    t[ints(122, n, 0, 4) == 0] += 50
    c = walk_ints(123, n, 0, -2, 3)
    flag = (ints(124, n, 0, 5) == 0).astype(np.int64)
    v = lambda s: walk_ints(s, n, 100, -3, 4)  # noqa: E731
    lines = [
        "t: int64 kind=int64 pred=step pos=0",
        "c: int64 kind=int64 pred=step pos=1",
        "flag: int64 kind=int64 pred=raw pos=2",
        "z2: int64 kind=int64 pred=step ctx=zero2(t) pos=3",
        "dt6: int64 kind=int64 pred=step ctx=dt6(t) pos=4",
        "df4: int64 kind=int64 pred=raw(flag) ctx=dt_flip4(t) pos=5",
        "s3: int64 kind=int64 pred=raw ctx=sign3(c) pos=6",
        "pp5: int64 kind=int64 pred=step ctx=price_path5(c) pos=7",
        "d8: int64 kind=int64 pred=step ctx=depth8 pos=8",
        "sp2: int64 kind=int64 pred=raw ctx=zero2(t) pos=9",
    ]
    moved = np.concatenate([[1], (np.diff(t) != 0).astype(np.int64)])
    sp2 = np.where(moved == 1, 100, 200)
    sp2[[17, 140]] = [7, 8]
    return Case("contexts", ["5.2", "6.6", "5.5"], [
        ("t", T("int64"), arr(t, T("int64"))), ("c", T("int64"), arr(c, T("int64"))),
        ("flag", T("int64"), arr(flag, T("int64"))),
        ("z2", T("int64"), arr(v(125), T("int64"))), ("dt6", T("int64"), arr(v(126), T("int64"))),
        ("df4", T("int64"), arr(v(127) * 3 + flag, T("int64"))), ("s3", T("int64"), arr(np.sign(c) * 5 + ints(128, n, 0, 3), T("int64"))),
        ("pp5", T("int64"), arr(v(129), T("int64"))), ("d8", T("int64"), arr(v(130), T("int64"))),
        ("sp2", T("int64"), arr(sp2, T("int64"))),
    ], plan=plan_text(65536, "-", lines), why="every context mode of 5.2 on a lane long enough to be coded with "
                                              "its classes (DEPTH8 on a parent column: one class), from a saved plan")


@case
def omit_when_zero() -> Case:
    bs, n = 16, 48
    cond = ints(131, n, 0, 3)
    cond[:16][cond[:16] == 0] = 0
    v = np.where(cond != 0, ints(132, n, 1, 20), 0)
    v[16 + int(np.flatnonzero(cond[16:32])[0])] = 0               # block 1: a present 0, no "minus one"
    v[32 + int(np.flatnonzero(cond[32:] == 0)[0])] = 9            # block 2: an absent row that is not 0: dense
    q = ints(133, n, 50, 60)
    w = np.where(cond != 0, q + ints(134, n, -2, 3), 0)
    lines = [
        "cond: int64 kind=int64 pred=raw pos=0",
        "q: int64 kind=int64 pred=raw pos=1",
        "v: int64 kind=int64 pred=raw flags=omit_when_zero,shift_m1 cond=cond pos=2",
        "w: int64 kind=int64 pred=diff(q) flags=omit_when_zero cond=cond pos=3",
    ]
    return Case("omit_when_zero", ["4.5", "5.3", "5.5"], [
        ("cond", T("int64"), arr(cond, T("int64"))), ("q", T("int64"), arr(q, T("int64"))),
        ("v", T("int64"), arr(v, T("int64"))), ("w", T("int64"), arr(w, T("int64"))),
    ], plan=plan_text(bs, "-", lines), why="OMIT_WHEN_ZERO with SHIFT_M1 (omit flag 1), a block with a present 0 "
                                           "(flag 0) and a block that breaks the rule (flag 2, dense); DIFF under omit")


@case
def lanes() -> Case:
    n = 512
    sparse = np.full(n, 7, np.int64); sparse[[40, 300]] = [9, -4]
    runs = np.repeat(ints(141, n // 16, -1000, 1000), 16)
    raw64 = mix(142, n).view(np.int64)
    rawnul = mask(143, n, 10)
    f32 = (mix(144, n) >> np.uint64(34)).astype(np.uint32)
    f32 |= np.uint32(0x3F000000)
    hot = ints(145, n, 0, 12)
    tail = ints(146, n, 0, 4) == 0
    shuf = np.where(tail, ints(147, n, 1000, 1_000_000), hot)
    pool = ints(148, 40, -10**9, 10**9)
    copyv = pool[(np.arange(n) // 3 + ints(149, n, 0, 2)) % 40]
    dec = ints(150, n, 1, 9) * 10 ** ints(151, n, 0, 12)
    many = (ints(152, n, 1, 1 << 20) << ints(153, n, 0, 40)) * np.where(mask(154, n, 2), -1, 1)
    one_class = (1 << 20) + ints(155, n, 0, 1 << 18)
    b16 = np.zeros((n, 16), np.uint8)
    b16[:, :] = 0x5A
    b16[:, 8:10] = mix(156, n).view(np.uint8).reshape(n, 8)[:, :2]
    names = ["sparse", "runs", "raw64", "raw64_nulls", "f32_bits", "f64_bits", "shuf", "copies", "decimal_escapes",
             "many_classes", "one_class", "masked16", "const", "f32_float"]
    lines = [f"{nm}: {ty} kind={k}{sc} pred=raw{fl} pos={i}" for i, (nm, ty, k, sc, fl) in enumerate([
        ("sparse", "int64", "int64", "", ""), ("runs", "int64", "int64", "", ""), ("raw64", "int64", "int64", "", ""),
        ("raw64_nulls", "int64", "int64", "", " flags=nullable"), ("f32_bits", "uint32", "int64", "", " flags=unsigned"),
        ("f64_bits", "float64", "float64", " scale=raw", ""), ("shuf", "int64", "int64", "", ""),
        ("copies", "int64", "int64", "", ""), ("decimal_escapes", "int64", "int64", "", ""),
        ("many_classes", "int64", "int64", "", ""), ("one_class", "int64", "int64", "", ""),
        ("masked16", "uuid", "bytes16", "", ""), ("const", "int64", "int64", "", ""),
        ("f32_float", "float32", "int64", "", " flags=unsigned,f32")])]
    f64 = (mix(157, n) >> np.uint64(2)).view(np.float64).copy(); f64[~np.isfinite(f64)] = 1.0
    f32f = f32.view(np.float32).copy()
    cols = [
        ("sparse", T("int64"), arr(sparse, T("int64"))), ("runs", T("int64"), arr(runs, T("int64"))),
        ("raw64", T("int64"), arr(raw64, T("int64"))), ("raw64_nulls", T("int64"), arr(raw64[::-1].copy(), T("int64"), rawnul)),
        ("f32_bits", T("uint32"), arr(f32.astype(np.int64), T("uint32"))), ("f64_bits", T("float64"), arr(f64, T("float64"))),
        ("shuf", T("int64"), arr(shuf, T("int64"))), ("copies", T("int64"), arr(copyv, T("int64"))),
        ("decimal_escapes", T("int64"), arr(dec, T("int64"))), ("many_classes", T("int64"), arr(many, T("int64"))),
        ("one_class", T("int64"), arr(one_class, T("int64"))), ("masked16", T("uuid"), arr([bytes(r) for r in b16], T("uuid"))),
        ("const", T("int64"), arr(np.full(n, -3), T("int64"))), ("f32_float", T("float32"), arr(f32f, T("float32"))),
    ]
    assert [c[0] for c in cols] == names
    return Case("lanes", ["6.1", "6.2", "6.3", "6.4", "6.5", "6.8", "6.9", "6.10"], cols,
                plan=plan_text(65536, "-", lines), why="one RAW column per lane mode and coder of section 6, written "
                                                       "from a saved plan so that the predictor does not hide the shape")


@case
def lanes_wide_alphabet() -> Case:
    n = 2048
    sign = np.where(mask(171, n, 2), -1, 1)
    bl = ints(172, n, 3, 62)
    wide = sign * ((np.int64(1) << (bl - 1)) | (ints(173, n, 0, 1 << 30) << np.maximum(bl - 31, 0)) % (np.int64(1) << (bl - 1)))
    dec = sign * ints(174, n, 1, 1 << 20) * (10 ** ints(175, n, 0, 13))
    nul = mask(176, n, 8)
    lines = ["wide: int64 kind=int64 pred=raw pos=0", "classes_nulls: int64 kind=int64 pred=raw flags=nullable pos=1"]
    return Case("lanes_wide_alphabet", ["6.3", "6.4", "6.6", "6.10"], [
        ("wide", T("int64"), arr(wide, T("int64"))),
        ("classes_nulls", T("int64"), arr(dec, T("int64"), nul)),
    ], plan=plan_text(65536, "-", lines), why="a lane of more than 256 symbols (escape classes of every bit length, sign "
                                              "and mantissa: the 32-way coder at table log 11 or less, or the static "
                                              "coder) and one that would need more escape classes than there are "
                                              "with every decimal exponent, with nulls",
        large="more than 512 escape classes need more than 512 rows")


@case
def lanes_small_blocks() -> Case:
    n = 34
    lines = ["v: int64 kind=int64 pred=step pos=0", "g: int64 kind=int64 pred=grid pos=1",
             "r: int64 kind=int64 pred=raw flags=nullable pos=2"]
    nul = np.zeros(n, bool)
    nul[[3, 32]] = True
    return Case("lanes_small_blocks", ["6.1", "6.10", "4.3", "1.4"], [
        ("v", T("int64"), arr(walk_ints(161, n, 0, -5, 6), T("int64"))),
        ("g", T("int64"), arr(3 * np.arange(n) + ints(162, n, 0, 2), T("int64"))),
        ("r", T("int64"), arr(mix(163, n).view(np.int64), T("int64"), nul)),
    ], plan=plan_text(16, "-", lines), why="blocks of 16, 16 and 2 rows: a GRID lane with no items (L_EMPTY), seeds "
                                           "of a two-row block, and a last block of one null and one 64-bit value "
                                           "(L_RAW64 with special codes)")


@case
def dictionary_chunks() -> Case:
    n = 65537
    vals = [int(k).to_bytes(3, "big") for k in range(n)]
    return Case("dictionary_chunks", ["8.2", "8.3", "8.4"], [("key", T("binary"), arr(vals, T("binary")))],
                opts={"ts": False, "relations": {"key": "plain"}},
                why="65,537 distinct entries: a dictionary of two chunks (8.3 starts a chunk after 65,536 entries)",
                large="a second dictionary chunk needs more than 65,536 distinct entries")


def _flat_book(n_msgs: int, seed: int, *, snapshot_every: int = 0, extra: bool = False) -> dict[str, Any]:
    """Flat level updates: per message a time, a few bid rows then a few ask rows; prices in ticks."""
    ts, side, px, qty, snap, cnt = [], [], [], [], [], []
    mid = 10_000
    t = 1_000
    for m in range(n_msgs):
        t += int(ints(seed + 7 * m, 1, 1, 4)[0])
        mid += int(ints(seed + 7 * m + 1, 1, -2, 3)[0])
        is_snap = bool(snapshot_every) and m % snapshot_every == 0
        nb = 3 if is_snap else int(ints(seed + 7 * m + 2, 1, 0, 3)[0])
        na = 3 if is_snap else int(ints(seed + 7 * m + 3, 1, 0, 3)[0])
        if nb + na == 0:
            na = 1
        for k in range(nb):
            ts.append(t); side.append(0); px.append(mid - 1 - k - int(ints(seed + 7 * m + 4 + k, 1, 0, 2)[0]))
            q = int(ints(seed + 31 * m + k, 1, 0, 40)[0]); qty.append(0 if q < 6 and not is_snap else q + 1)
            snap.append(is_snap); cnt.append(int(ints(seed + 37 * m + k, 1, 1, 5)[0]))
        for k in range(na):
            ts.append(t); side.append(1); px.append(mid + 1 + k + int(ints(seed + 7 * m + 5 + k, 1, 0, 2)[0]))
            q = int(ints(seed + 41 * m + k, 1, 0, 40)[0]); qty.append(0 if q < 6 and not is_snap else q + 1)
            snap.append(is_snap); cnt.append(int(ints(seed + 43 * m + k, 1, 1, 5)[0]))
    return {"ts": np.array(ts), "side": np.array(side), "px": np.array(px), "qty": np.array(qty),
            "snap": np.array(snap), "count": np.array(cnt)}


@case
def book_flat() -> Case:
    b = _flat_book(60, 171, snapshot_every=20)
    n = len(b["ts"])
    sides = ["bid" if s == 0 else "ask" for s in b["side"]]
    seq = np.cumsum(np.concatenate([[1], (np.diff(b["ts"]) != 0).astype(np.int64)]))
    cols = [("ts", T("timestamp", unit="ms"), arr(b["ts"], T("timestamp", unit="ms"))),
            ("side", T("string"), arr(sides, T("string"))),
            ("price", T("float64"), arr(b["px"] / 100, T("float64"))),
            ("qty", T("int64"), arr(b["qty"], T("int64"))),
            ("orders", T("int64"), arr(np.where(b["qty"] == 0, 0, b["count"]), T("int64"))),
            ("is_snapshot", T("bool"), arr(b["snap"], T("bool"))),
            ("seq", T("int64"), arr(seq, T("int64")))]
    assert n == len(seq)
    return Case("book_flat", ["7", "4.2", "5.2", "11.3"], cols, call="write_book",
                opts={"side": "side", "message_columns": ["seq"], "block_size": 16},
                book={"kind": "flat", "rows": b, "price_scale": 2},
                why="a flat book of level updates: text side stated, time, price, quantity and snapshot flag found, a "
                    "message column, a further level column (a second STATE value), snapshot messages, several blocks "
                    "with starting books")


@case
def book_empty_messages() -> Case:
    """Format 1.1: rows whose price, side and quantity are null are messages without levels"""
    b = _flat_book(30, 191, snapshot_every=12)
    ts, side, px, qty, snap = list(b["ts"]), ["bid" if s == 0 else "ask" for s in b["side"]], list(b["px"] / 100), \
        list(b["qty"]), list(b["snap"])
    for at, is_snap in ((9, False), (40, True), (77, False)):  # an empty update, an empty snapshot, another update
        ts.insert(at, ts[at]); side.insert(at, None); px.insert(at, None); qty.insert(at, None); snap.insert(at, is_snap)
    seq = list(range(len(ts)))
    return Case("book_empty_messages", ["7.2", "7.9", "10"], [
        ("ts", T("timestamp", unit="ms"), arr(np.array(ts, np.int64), T("timestamp", unit="ms"))),
        ("side", T("string"), arr(side, T("string"))),
        ("price", T("float64"), arr(px, T("float64"))),
        ("qty", T("int64"), arr(qty, T("int64"))),
        ("is_snapshot", T("bool"), arr(snap, T("bool"))),
        ("seq", T("int64"), arr(seq, T("int64")))],
        call="write_book", opts={"ts": "ts", "side": "side", "price": "price", "qty": "qty", "snapshot": "is_snapshot",
                                 "message_columns": ["seq"], "block_size": 16},
        why="Format 1.1 (version 12): book_flags AURA_BOOK_EMPTY_ROWS, messages without level rows that read back as "
            "rows with a null side, price and quantity; an empty snapshot empties the book")


@case
def book_gaps() -> Case:
    """Format 1.1: a gap flag clears the book, a hidden flag marks it unknown until the next snapshot"""
    b = _flat_book(40, 201, snapshot_every=15)
    sides = ["bid" if s == 0 else "ask" for s in b["side"]]
    ts = b["ts"]
    first = np.concatenate([[True], np.diff(ts) != 0])
    msg = np.cumsum(first) - 1
    gap = [bool(first[k] and msg[k] in (6, 22)) for k in range(len(ts))]
    return Case("book_gaps", ["7.10", "3.3", "10"], [
        ("ts", T("timestamp", unit="ms"), arr(ts, T("timestamp", unit="ms"))),
        ("side", T("string"), arr(sides, T("string"))),
        ("price", T("float64"), arr(b["px"] / 100, T("float64"))),
        ("qty", T("int64"), arr(b["qty"], T("int64"))),
        ("is_snapshot", T("bool"), arr(b["snap"], T("bool"))),
        ("gap", T("bool"), arr(gap, T("bool")))],
        call="write_book", opts={"ts": "ts", "side": "side", "price": "price", "qty": "qty", "snapshot": "is_snapshot",
                                 "gap": "gap", "block_size": 16},
        why="Format 1.1 (version 12): the gap role (10) on a message column, the hidden unknown flag (role 11) and the "
            "clear flag set on every message after a gap")


@case
def dictionary_lz() -> Case:
    """Format 1.1: text whose values repeat pieces of earlier ones, as LZ sequences (byte mode 2)"""
    n = 3000
    sym = ints(211, n, 0, 25)
    num = ints(212, n, 0, 10**9)
    vals = [f'{{"stream":"s{int(s)}@markPrice","data":{{"e":"markPriceUpdate","E":{1797033600000 + 7 * k},'
            f'"s":"S{int(s)}USDT","p":"{int(v) / 1e4:.4f}","T":1797062400000}}}}' for k, (s, v) in enumerate(zip(sym, num))]
    return Case("dictionary_lz", ["8.3", "10"], [
        ("k", T("int64"), arr(np.arange(n), T("int64"))),
        ("payload", T("string"), arr(vals, T("string")))],
        why="Format 1.1 (version 12): a dictionary whose chunk takes byte mode 2, LZ sequences with repeat offsets "
            "reaching back over earlier entries")


@case
def book_no_time_no_snapshot() -> Case:
    b = _flat_book(40, 181)
    return Case("book_no_time_no_snapshot", ["7", "7.9"], [
        ("is_ask", T("bool"), arr(b["side"] == 1, T("bool"))),
        ("px", T("int64"), arr(b["px"], T("int64"))),
        ("size", T("int64"), arr(b["qty"], T("int64"))),
    ], call="write_book", opts={"ts": False, "snapshot": False, "price": "px", "qty": "size"},
        book={"kind": "flat", "rows": {**b, "ts": np.arange(len(b["px"]))}, "price_scale": 0, "no_time": True},
        why="a book stated to have no time column and no snapshot flag (book_flags), a boolean side found by its "
            "name; without a time every row of a side run is one message")


def _wide(n: int, seed: int, levels: int, missing: str) -> tuple[list[tuple[str, dict[str, Any], Any]], dict[str, Any]]:
    cols: list[tuple[str, dict[str, Any], Any]] = [("ts", T("int64"), arr(walk_ints(seed, n, 10**9, 1, 5), T("int64")))]
    bids_rows: list[list[Any]] = [[] for _ in range(n)]
    asks_rows: list[list[Any]] = [[] for _ in range(n)]
    mid = 50_000 + np.cumsum(np.where(mask(seed + 1, n, 6), ints(seed + 3, n, -1, 2), 0))
    off = [0, 1, 3, 6, 10]  # irregular gaps that repeat from row to row: level numbers coded in mode 3
    depth = ints(seed + 2, n, 1, levels + 1) if missing != "full" else np.full(n, levels)
    data = {}
    for side, rows_ in (("bid", bids_rows), ("ask", asks_rows)):
        for lv in range(levels):
            pxs = mid - 1 - off[lv] if side == "bid" else mid + 1 + off[lv]
            q = ints(seed + 10 + lv + (100 if side == "ask" else 0), n, 1, 90)
            have = depth > lv if lv else np.ones(n, bool)
            p = pxs / 10
            qq = q.astype(np.float64)
            for i in range(n):
                rows_[i].append((int(pxs[i]), int(q[i])) if have[i] else None)
            if missing == "nan":
                p = np.where(have, p, np.float64(np.nan)); qq = np.where(have, qq, np.float64(np.nan))
                data[f"{side}_{lv}_price"] = arr(p, T("float64"))
                data[f"{side}_{lv}_size"] = arr(qq, T("float64"))
            else:
                data[f"{side}_{lv}_price"] = arr(p, T("float64"), ~have)
                data[f"{side}_{lv}_size"] = arr(qq, T("float64"), ~have)
    for k, v in data.items():
        cols.append((k, T("float64"), v))
    return cols, {"kind": "wide", "bids": bids_rows, "asks": asks_rows, "price_scale": 1}


@case
def book_wide_fold_nulls() -> Case:
    cols, bk = _wide(24, 191, 3, "null")
    return Case("book_wide_fold_nulls", ["7.9"], cols, opts={"fold": True}, book=bk,
                why="a wide snapshot table folded into a book (fold=True): level 0 always present (missing none), "
                    "deeper levels missing as nulls (missing null); hidden price, quantity and clear flag columns")


@case
def book_wide_fold_nan() -> Case:
    cols, bk = _wide(24, 201, 2, "nan")
    return Case("book_wide_fold_nan", ["7.9"], cols, opts={"fold": True}, book=bk,
                why="a wide snapshot table whose missing levels are the canonical NaN (missing nan)")


@case
def book_wide_fold_full() -> Case:
    cols, bk = _wide(8, 205, 2, "full")
    return Case("book_wide_fold_full", ["7.9"], cols, opts={"fold": True}, book=bk,
                why="a wide snapshot table with every level on every row (missing none)")


@case
def book_from_plan() -> Case:
    src = _flat_book(30, 211, snapshot_every=10)
    b = _flat_book(30, 221, snapshot_every=15)

    def cols_of(x: dict[str, Any]) -> list[tuple[str, dict[str, Any], Any]]:
        venue = [["X", "Y"][int(t) % 2] for t in x["ts"]]
        return [("ts", T("int64"), arr(x["ts"], T("int64"))), ("side", T("int8"), arr(x["side"], T("int8"))),
                ("price", T("int64"), arr(x["px"], T("int64"))), ("qty", T("int64"), arr(x["qty"], T("int64"))),
                ("orders", T("int64"), arr(np.where(x["qty"] == 0, 0, x["count"]), T("int64"))),
                ("snap", T("bool"), arr(x["snap"], T("bool"))), ("venue", T("string"), arr(venue, T("string")))]
    data = pa.table({n: a for n, _, a in cols_of(src)})
    text = aura.plan(aura.write_book(None, data, ts="ts", side="side", price="price", qty="qty", snapshot="snap",
                                     block_size=16))
    # the book's coding stated: orders as a second STATE column (a value per level, docs/replay.md), venue a level
    # field (stored per level row although it is constant within each message)
    lines, venue = [], ""
    for ln in text.splitlines():
        if ln.startswith("venue:"):
            venue = ln
            continue
        if ln.startswith("orders:"):
            ln = "orders: int64 kind=int64 pred=state(price) ctx=depth8 axis=1 pos=4"
        lines.append(ln)
        if ln.startswith("orders:"):
            lines.append("venue: string kind=str pred=raw axis=1 role=level pos=6")
    assert venue
    text = "\n".join(lines) + "\n"
    return Case("book_from_plan", ["5.5", "7.6", "7.9", "11.3"], cols_of(b), plan=text,
                book={"kind": "flat", "rows": b, "price_scale": 0},
                why="a book written with a plain write call and the saved plan of another book: the plan carries the "
                    "roles and the integer side values, states a second STATE column (orders: two values per level "
                    "in the replay arrays) and a level field")


@case
def windows_and_rows() -> Case:
    n = 80
    ts = walk_ints(231, n, 1_767_225_600_000, 1, 1000)
    lines = ["ts: timestamp(ms) kind=int64 pred=step pos=0", "v: float64 kind=float64 scale=2 pred=step pos=1"]
    return Case("windows_and_rows", ["3.7", "11.6", "1.3"], [
        ("ts", T("timestamp", unit="ms"), arr(ts, T("timestamp", unit="ms"))),
        ("v", T("float64"), arr(walk_ints(232, n, 10_000, -9, 10) / 100, T("float64"))),
    ], plan=plan_text(16, "ts", lines), reads=[
        {"name": "window", "start": int(ts[20]), "end": int(ts[45])},
        {"name": "rows", "rows": [79, 0, 33, 33, 16, 15]},
    ], why="five blocks of 16 rows: a time-window read (inclusive, in the column's unit) and a read by row numbers "
           "(repeated and out of order); the expected rows of both are stored")


def _time_order(name: str, t: dict[str, Any], values: np.ndarray, lo: int, hi: int, why: str) -> Case:
    n = len(values)
    v = values[np.argsort(np.arange(n) % 3, kind="stable")]  # not sorted: blocks overlap in time
    vals = np.sort(values)
    return Case(name, ["1.3", "3.7", "11.6"], [
        ("t", t, arr(v, t)), ("x", T("int64"), arr(ints(301, n, 0, 9), T("int64"))),
    ], opts={"ts": "t", "block_size": 16}, reads=[{"name": "window", "start": vals[lo].item(), "end": vals[hi].item()}],
        why=why)


@case
def time_float64() -> Case:
    v = (ints(311, 48, -4000, 4000) / 8.0)
    v[5] = -0.0
    return _time_order("time_float64", T("float64"), v, 10, 30,
                       why="a float64 time column (stored raw, order F64): negative and positive times in one block")


@case
def time_float32() -> Case:
    v = (ints(312, 48, -4000, 4000) / 8.0).astype(np.float32)
    return _time_order("time_float32", T("float32"), v, 5, 40,
                       why="a float32 time column (order F32: float bit patterns), signs mixed")


@case
def time_float16() -> Case:
    v = (ints(313, 48, -400, 400) / 4.0).astype(np.float16)
    return _time_order("time_float16", T("float16"), v, 12, 20,
                       why="a float16 time column (order F16)")


@case
def time_uint64() -> Case:
    v = mix(314, 48) >> np.uint64(1)
    v[::3] |= np.uint64(1 << 63)
    return _time_order("time_uint64", T("uint64"), v, 8, 44,
                       why="a uint64 time column (order UINT64): values with and without the top bit in one block")


@case
def notes_and_metadata() -> Case:
    n = 12
    return Case("notes_and_metadata", ["3.1.1", "3.2"], [
        ("time", T("int64"), arr(walk_ints(241, n, 1000, 1, 3), T("int64"))),
        ("x", T("float64"), arr(ints(242, n, 0, 100) / 4, T("float64"))),
    ], opts={"description": "reference file: notes area with a description", "metadata": {"source": "synthetic", "k": "é"}},
        why="the notes area with a description and a time line (its 512 bytes stored as notes.bin), metadata "
            "entries (prefix flag 0x02), a time column found by its name")


@case
def saved_plan() -> Case:
    def table(seed: int) -> list[tuple[str, dict[str, Any], Any]]:
        n = 300
        bid = walk_ints(seed, n, 10_000, -3, 4)
        return [("ts", T("timestamp", unit="us"), arr(walk_ints(seed + 1, n, 10**15, 1, 900), T("timestamp", unit="us"))),
                ("bid", T("float64"), arr(bid / 100, T("float64"))),
                ("ask", T("float64"), arr((bid + ints(seed + 2, n, 1, 3)) / 100, T("float64"))),
                ("venue", T("string"), arr([["X", "Y", "Z"][k] for k in ints(seed + 3, n, 0, 3)], T("string")))]
    src = pa.table({n: a for n, _, a in table(251)})
    text = aura.plan(aura.write_bytes(src))
    return Case("saved_plan", ["5.5", "3.1.2"], table(261), plan=text,
                why="a table written with the saved plan of another table of the same columns: nothing is discovered")


@case
def profile_small() -> Case:
    n = 200
    return Case("profile_small", ["3.1.2", "3.2", "6.3"], [
        ("v", T("int64"), arr(ints(271, n, 0, 30), T("int64"))),
        ("w", T("int64"), arr(walk_ints(272, n, 0, -9, 10), T("int64"))),
    ], opts={"ts": False, "profile": "small"}, why="the small profile: the plan text is not stored (L = 0)")


@case
def profile_fast() -> Case:
    n = 200
    return Case("profile_fast", ["3.2", "6.3"], [
        ("v", T("int64"), arr(ints(281, n, 0, 30) * 7, T("int64"))),
    ], opts={"ts": False, "profile": "fast"}, why="the fast profile (no copy symbols)")


@case
def no_discovery() -> Case:
    n = 50
    return Case("no_discovery", ["5.5"], [
        ("ts", T("timestamp", unit="s"), arr(walk_ints(291, n, 1_767_225_600, 1, 60), T("timestamp", unit="s"))),
        ("p", T("float64"), arr(walk_ints(292, n, 500, -2, 3) / 10, T("float64"))),
        ("id", T("string"), arr([str(int(k)) for k in walk_ints(293, n, 100, 1, 9)], T("string"))),
    ], opts={"discover": False}, why="discover=False: every column plain in the caller's order (raw float bits, "
                                     "dictionary text), the time column still chosen")


@case
def key_stats() -> Case:
    # 4 blocks of 40/40/40/20 rows covering Format 1.2 key statistics:
    #   block 0: small exact set (3 distinct strings/ints/uint64 near UINT64_MAX)
    #   block 1: >32 distinct values -> inclusive [min, max] range mode
    #   block 2: exact set with nulls
    #   block 3: all-null block for sym/sid, single uint64 value for uid
    n = 140
    ts = walk_ints(301, n, 1_767_225_600_000_000_000, 1_000_000, 5_000_000)
    sym_vals: list[str | None] = []
    sid_vals: list[int | None] = []
    uid_vals: list[int] = []
    u_hi = (1 << 64) - 100
    for i in range(n):
        if i < 40:
            k = i % 3
            sym_vals.append(("AAA", "BBB", "CCC")[k])
            sid_vals.append((-1000, 0, 42)[k])
            uid_vals.append(u_hi + k * 10)
        elif i < 80:
            k = i - 40  # 40 distinct (>32) -> range mode
            sym_vals.append(f"S{k:02d}")
            sid_vals.append(-20 + k)
            uid_vals.append(k * 7)
        elif i < 120:
            is_null = (i % 4 == 0)
            sym_vals.append(None if is_null else ("BBB", "DDD")[i % 2])
            sid_vals.append(None if is_null else 999)
            uid_vals.append(u_hi + 50)
        else:
            sym_vals.append(None)
            sid_vals.append(None)
            uid_vals.append(0)
    val = (walk_ints(302, n, 10_000, -5, 6) / 100.0)
    return Case("key_stats", ["3.7", "5.3", "10", "11.7"], [
        ("ts", T("timestamp", unit="ns"), arr(ts, T("timestamp", unit="ns"))),
        ("sym", T("string"), arr(sym_vals, T("string"))),
        ("sid", T("int64"), arr(sid_vals, T("int64"))),
        ("uid", T("uint64"), arr(np.array(uid_vals, dtype=np.uint64), T("uint64"))),
        ("val", T("float64"), arr(val, T("float64"))),
    ], opts={"block_size": 40, "key": ["sym", "sid", "uid"]},
       why="Format 1.2 (v13) per-block key statistics on dictionary string, signed int64 and uint64 columns "
           "(exact set, >32 range, nulls, all-null block)")


REFUSED_FROM = "profile_fast"


# ------------------------------------------------------------------------------------------------ the core form of a call
REL = {"time": 1, "scale": 2, "role": 3, "predict": 4, "plain": 5, "key": 6}
ROLE = {"side": 1, "price": 2, "qty": 3, "snapshot": 4, "message": 5, "gap": 10}
W_FLAG = {"no_time": 0x01, "book": 0x04, "fold": 0x08, "no_discover": 0x10, "discover": 0x20}
PROFILES = {"fast": 0, "default": 1, "small": 2}
PRED_CODE = {n: k for k, n in enumerate(["raw", "step", "grid", "signed_step", "flip", "diff", "diff_prev", "clamp_hi",
                                         "clamp_lo", "product", "ladder", "state", "key_step", "key_state",
                                         "delta_diff", "float_expr", "follow"])}


def _value(x: Any) -> dict[str, Any]:
    if isinstance(x, bool):
        return {"kind": "bool", "value": int(x)}
    if isinstance(x, int):
        return {"kind": "int", "value": x}
    return {"kind": "text", "value": str(x)}


def core_call(c: Case) -> dict[str, Any]:
    """AuraWriteOptions as the Python binding builds them for this call (the Rust test passes the same)."""
    o = c.opts
    flags, rels = 0, []
    ts = o.get("ts")
    if ts is False:
        flags |= W_FLAG["no_time"]
    elif isinstance(ts, str):
        rels.append({"kind": REL["time"], "code": 0, "column": ts})
    key = o.get("key")
    if key is not None:
        for kcol in ([key] if isinstance(key, str) else list(key)):
            rels.append({"kind": REL["key"], "code": 0, "column": kcol})
    if o.get("fold"):
        flags |= W_FLAG["fold"]
    if o.get("discover") is not None:
        flags |= W_FLAG["discover"] if o["discover"] else W_FLAG["no_discover"]
    if c.call == "write_book":
        flags |= W_FLAG["book"]
        roles = [{"kind": REL["role"], "code": ROLE[r], "column": o[r]} for r in ("side", "price", "qty") if o.get(r)]
        if o.get("side_values") is not None:
            roles = [x for x in roles if x["code"] != ROLE["side"]] + [
                {"kind": REL["role"], "code": ROLE["side"], "column": o.get("side"),
                 "values": [_value(v) for v in o["side_values"]]}]
        if o.get("snapshot") is not None:
            roles.append({"kind": REL["role"], "code": ROLE["snapshot"],
                          "column": o["snapshot"] if o["snapshot"] is not False else None})
        roles += [{"kind": REL["role"], "code": ROLE["message"], "column": m} for m in o.get("message_columns", [])]
        if o.get("gap"):
            roles.append({"kind": REL["role"], "code": ROLE["gap"], "column": o["gap"]})
        rels += roles
    for col, how in (o.get("relations") or {}).items():
        for one in (how if isinstance(how, list) else [how]):
            parts = (one,) if isinstance(one, str) else tuple(one)
            if parts[0] in ("plain", "time", "key"):
                rels.append({"kind": REL[parts[0]], "code": 0, "column": col})
            elif parts[0] == "scale":
                rels.append({"kind": REL["scale"], "code": parts[1], "column": col})
            else:
                r = {"kind": REL["predict"], "code": PRED_CODE[parts[0]], "column": col}
                if len(parts) > 1:
                    r["ref_a"] = parts[1]
                if len(parts) > 2:
                    r["ref_b"] = parts[2]
                rels.append(r)
    return {"flags": flags, "block_rows": int(o.get("block_size", 65536)), "profile": PROFILES[o.get("profile", "default")],
            "description": o.get("description"), "meta": [[k, v] for k, v in (o.get("metadata") or {}).items()],
            "relations": rels, "plan": "plan.txt" if c.plan is not None else None}


def python_call(c: Case, table: Any) -> bytes:
    kw = {k: v for k, v in c.opts.items()}
    rel = kw.get("relations")
    if rel:
        kw["relations"] = {k: (v if isinstance(v, (str, list)) else tuple(v)) for k, v in rel.items()}
    if "side_values" in kw:
        kw["side_values"] = tuple(kw["side_values"])
    if c.plan is not None:
        kw["plan"] = c.plan
    if c.call == "write_book":
        return aura.write_book(None, table, **kw)
    return aura.write_bytes(table, **kw)


# ------------------------------------------------------------------------------------------------ outputs
def sha(b: bytes) -> str:
    return hashlib.sha256(b).hexdigest()


def table_of(columns: list[tuple[str, dict[str, Any], Any]]) -> tuple[list[tuple[str, dict[str, Any], dict[str, Any]]], int]:
    canon = [(nm, t, rio.canon_from_arrow(a, t)) for nm, t, a in columns]
    rows = len(columns[0][2]) if columns else 0
    return canon, rows


def read_canon(data: bytes, types: dict[str, dict[str, Any]], **kw: Any) -> tuple[list[tuple[str, dict[str, Any], dict[str, Any]]], int]:
    got = aura.read(data, as_arrow=True, **kw)
    out = []
    for nm in got.column_names:
        t = types[nm]
        out.append((nm, t, rio.canon_from_arrow(got.column(nm), t)))
    return out, got.num_rows


def same(a: list[Any], b: list[Any]) -> bool:
    return [(n, t, c) for n, t, c in a] == [(n, t, c) for n, t, c in b]


def book_outputs(c: Case, data: bytes, blob: rio.Blob, case_dir: str) -> dict[str, Any]:
    """Replay arrays (docs/replay.md), the best bid and ask after every message and the book after the last one,
    each checked against book_naive.py (the slow obviously-correct book)."""
    bk = c.book
    assert bk is not None
    if bk["kind"] == "flat":
        r = bk["rows"]
        if bk.get("no_time"):
            msgs, _ = book_naive.messages_from_rows([0] * len(r["px"]), r["side"], r["px"], r["qty"])
        else:
            msgs, _ = book_naive.messages_from_rows(r["ts"], r["side"], r["px"], r["qty"], [bool(x) for x in r["snap"]])
    else:
        msgs = book_naive.messages_from_wide(bk["bids"], bk["asks"])
    naive = book_naive.replay(msgs, 1)
    core = aura.read(data, depth=1, as_float=False)
    tops = {"bid_px": np.array([x[0][0][0] for x in naive], np.int64), "bid_qty": np.array([x[0][0][1] for x in naive], np.int64),
            "ask_px": np.array([x[1][0][0] for x in naive], np.int64), "ask_qty": np.array([x[1][0][1] for x in naive], np.int64)}
    for k, v in tops.items():
        if not np.array_equal(np.asarray(core[k]).reshape(-1), v):
            raise SystemExit(f"{c.name}: the core's depth-1 {k} differs from book_naive.py")
    final = book_naive.book_after(msgs)
    fb, fa = final.levels()
    if len(fb) <= 64 and len(fa) <= 64 and msgs:
        deep = aura.read(data, depth=64, as_float=False)
        for side, lv in (("bid", fb), ("ask", fa)):
            got = [(int(p), int(q)) for p, q in zip(deep[f"{side}_px"][-1], deep[f"{side}_qty"][-1]) if q]
            if got != lv:
                raise SystemExit(f"{c.name}: the core's book after the last message differs from book_naive.py ({side})")
    rep = aura.read(data, replay=True)
    blocks = []
    for b in rep["blocks"]:
        arrays = []
        for key in ("index", "size", "price", "start", "clear_group", "clear_index"):
            a = np.ascontiguousarray(b[key])
            arrays.append({"name": key, "dtype": a.dtype.str.replace(">", "<").replace("=", "<"), "at": blob.put(a.tobytes())})
        for vn, a in b["values"].items():
            a = np.ascontiguousarray(a)
            arrays.append({"name": f"value:{vn}", "dtype": a.dtype.str, "at": blob.put(a.tobytes())})
            s = np.ascontiguousarray(b["value_start"][vn])
            arrays.append({"name": f"value_start:{vn}", "dtype": s.dtype.str, "at": blob.put(s.tobytes())})
        blocks.append({"row0": int(b["row0"]), "group0": int(b["group0"]), "bid_levels": int(b["bid_levels"]),
                       "levels": int(len(b["price"])), "arrays": arrays})
    # the replay arrays applied as docs/replay.md says give the naive book's best after every message
    bests = _apply_replay(rep)
    if (not np.array_equal(bests[0], tops["bid_px"]) or not np.array_equal(bests[1], tops["ask_px"])):
        raise SystemExit(f"{c.name}: the replay arrays applied by docs/replay.md disagree with book_naive.py")
    tarr = [{"name": k, "dtype": "<i8", "at": blob.put(v.tobytes())} for k, v in tops.items()]
    fside = np.array([0] * len(fb) + [1] * len(fa), np.int64)
    fpx = np.array([p for p, _ in fb] + [p for p, _ in fa], np.int64)
    fq = np.array([q for _, q in fb] + [q for _, q in fa], np.int64)
    farr = [{"name": "side", "dtype": "<i8", "at": blob.put(fside.tobytes())},
            {"name": "price", "dtype": "<i8", "at": blob.put(fpx.tobytes())},
            {"name": "qty", "dtype": "<i8", "at": blob.put(fq.tobytes())}]
    return {"blob": f"{case_dir}/book.bin", "messages": len(msgs), "value_columns": list(rep["value_columns"]),
            "group_rows": blob.put(np.ascontiguousarray(rep["group_rows"]).tobytes()),
            "replay_blocks": blocks, "best_after_each_message": tarr, "book_after_last_message": farr,
            "checked_against": "python/tests/book_naive.py"}


def _apply_replay(rep: dict[str, Any]) -> tuple[np.ndarray, np.ndarray]:
    """The best bid and ask price (ticks) after every message, from the replay arrays alone (docs/replay.md)."""
    gr = np.asarray(rep["group_rows"])
    starts = [int(b["group0"]) for b in rep["blocks"]] + [len(gr)]
    out_b, out_a = [], []
    for bi, b in enumerate(rep["blocks"]):
        book = np.array(b["start"], dtype=np.int64)
        idx, size, price = np.asarray(b["index"]), np.asarray(b["size"]), np.asarray(b["price"])
        cg, ci = np.asarray(b["clear_group"]), np.asarray(b["clear_index"])
        nb, row, k = int(b["bid_levels"]), 0, 0
        for g in range(starts[bi + 1] - starts[bi]):
            for r in range(row, row + int(gr[starts[bi] + g])):
                book[idx[r]] = size[r]
            row += int(gr[starts[bi] + g])
            while k < len(cg) and int(cg[k]) == g:
                book[ci[k]] = 0
                k += 1
            bid = next((i for i in range(0, nb) if book[i] > 0), None)
            ask = next((i for i in range(nb, len(price)) if book[i] > 0), None)
            out_b.append(int(price[bid]) if bid is not None else book_naive.MISSING_PX)
            out_a.append(int(price[ask]) if ask is not None else book_naive.MISSING_PX)
    return np.array(out_b, np.int64), np.array(out_a, np.int64)


# ------------------------------------------------------------------------------------------------ main
def build_case(c: Case, out: Path) -> dict[str, Any]:
    d = out / c.name
    d.mkdir(parents=True, exist_ok=True)
    canon, rows = table_of(c.columns)
    types = {nm: t for nm, t, _ in canon}
    blob = rio.Blob()
    inp = rio.table_entry(canon, rows, blob, f"{c.name}/input.bin")
    (d / "input.bin").write_bytes(bytes(blob.data))
    # the written table is rebuilt from the stored buffers, exactly as the tests rebuild it
    in_bytes = bytes(blob.data)
    table = pa.table({col["name"]: rio.arrow_from_canon(col, rows, in_bytes) for col in inp["columns"]})
    for (nm, t, cn), col in zip(canon, inp["columns"]):
        if rio.canon_from_arrow(table.column(nm), t) != cn:
            raise SystemExit(f"{c.name}: column {nm} does not survive the reference layout")
    if c.plan is not None:
        (d / "plan.txt").write_text(c.plan)
    data = python_call(c, table)
    (d / "file.aura").write_bytes(data)
    w = walk(data)
    files = {"input.bin": in_bytes, "file.aura": data}
    if c.plan is not None:
        files["plan.txt"] = c.plan.encode()
    entry: dict[str, Any] = {"name": c.name, "covers": c.covers, "why": c.why, "call": c.call,
                             "python_options": {k: v for k, v in c.opts.items()}, "core_options": core_call(c),
                             "rows": rows, "columns": len(canon), "file_rows": aura.info(data)["rows"],
                             "blocks": w["blocks"], "input": inp}
    if c.plan is not None:
        entry["python_options"]["plan"] = "plan.txt"
    if c.large:
        entry["large_because"] = c.large
    # expected outputs
    eb = rio.Blob()
    got, grows = read_canon(data, types)
    if same(got, canon) and grows == rows:
        entry["expected"] = "input"
    else:
        # no case's full read differs from its input today; a case that does must say by which rule (README.md)
        raise SystemExit(f"{c.name}: a full read does not give the input back; state the rule in the case")
    reads = []
    for r in c.reads:
        kw: dict[str, Any] = {}
        if "start" in r:
            kw["start"], kw["end"] = r["start"], r["end"]
        if "rows" in r:
            kw["rows"] = r["rows"]
        t_, n_ = read_canon(data, types, **kw)
        reads.append({**r, "table": rio.table_entry(t_, n_, eb, f"{c.name}/expected.bin")})
    if reads:
        entry["reads"] = reads
    if eb.data:
        (d / "expected.bin").write_bytes(bytes(eb.data))
        files["expected.bin"] = bytes(eb.data)
    if c.book is not None:
        bb = rio.Blob()
        entry["book"] = book_outputs(c, data, bb, c.name)
        (d / "book.bin").write_bytes(bytes(bb.data))
        files["book.bin"] = bytes(bb.data)
    if c.name == "notes_and_metadata":
        (d / "notes.bin").write_bytes(data[16:528])
        files["notes.bin"] = data[16:528]
        entry["notes"] = "notes.bin"
    entry["files"] = {f"{c.name}/{k}": {"bytes": len(v), "sha256": sha(v)} for k, v in sorted(files.items())}
    entry["features"] = w["features"]
    return entry


def refused_cases(out: Path, base: bytes) -> list[dict[str, Any]]:
    d = out / "refused"
    d.mkdir(parents=True, exist_ok=True)
    old = bytearray(base)
    old[4] = 9
    crc = bytearray(base)
    hlen = struct.unpack_from("<I", base, 8)[0]
    crc[528 + hlen + 1] ^= 0x01                      # a byte of block 0: its block_crc32 no longer holds
    cut = base[:len(base) - 7]
    out_ = []
    for name, data, code, stage, why in (
            ("old_version.aura", bytes(old), "AURA_ERR_VERSION", "open", "the version byte says 9 (10.0: refused)"),
            ("bad_checksum.aura", bytes(crc), "AURA_ERR_CRC", "read", "one bit of block 0 flipped: its block_crc32 fails"),
            ("truncated.aura", cut, "AURA_ERR_CORRUPT", "open", "the last 7 bytes cut off (3.10: truncated)")):
        (d / name).write_bytes(data)
        out_.append({"file": f"refused/{name}", "error": code, "stage": stage, "verify_crc": True, "why": why,
                     "made_from": f"{REFUSED_FROM}/file.aura", "bytes": len(data), "sha256": sha(data)})
    return out_


def index_lines(entries: list[dict[str, Any]], refused: list[dict[str, Any]]) -> str:
    """The manifest as lines of space-separated words for the Rust test (the crate has no JSON parser). Text is
    hex-encoded; '-' is none."""
    def hx(s: Any) -> str:
        if s is None:
            return "-"
        b = s.encode("utf-8") if isinstance(s, str) else bytes(s)
        return b.hex() if b else "="

    def bound(v: Any) -> str:
        """A time bound as the core's AuraValue: int (AURA_V_INT), uint (AURA_V_UINT) or float (the bits in hex)."""
        if isinstance(v, float):
            return "float " + struct.pack("<d", v).hex()
        return f"uint {v}" if v >= 1 << 63 else f"int {v}"

    def table_lines(tag: str, tab: dict[str, Any]) -> list[str]:
        out = [f"{tag} {tab['blob']} {tab['rows']} {len(tab['columns'])}"]
        for col in tab["columns"]:
            t = col["type"]
            r = lambda k: "-" if col[k] is None else f"{col[k][0]} {col[k][1]}"  # noqa: E731
            out.append(" ".join([
                           "col", hx(col["name"]), t["type"], str(t.get("unit", "-")), t.get("hold", "plain"),
                           t.get("index_type", "-"), str(int(bool(t.get("ordered", False)))), str(t.get("width", 0)),
                           str(t.get("precision", 0)), str(t.get("scale", 0)), str(t.get("fixed_width", 0)),
                           hx(t.get("tz") or None), str(col["null_count"]),
                           *(["-", "-"] if col["values"] is None else [str(x) for x in col["values"]]),
                           *(["-", "-"] if col["validity"] is None else [str(x) for x in col["validity"]]),
                           *(["-", "-"] if col["offsets"] is None else [str(x) for x in col["offsets"]]),
                           str(col["offset_width"] or 0)]))
        return out

    lines = ["# tests/reference/index.txt: written by tools/make_reference.py, the same facts as manifest.json",
             "# case NAME CALL; options FLAGS BLOCK_ROWS PROFILE PLAN DESCRIPTION; meta KEY VALUE; rel KIND CODE COLUMN",
             "# REF_A REF_B NVALUES [VKIND VALUE]...; input|expected|read BLOB ROWS NCOLS + col lines; read args;",
             "# aura FILE; book BLOB MESSAGES BLOCKS + grouprows, values, top, final, block and array lines;",
             "# refused FILE ERROR STAGE; text is hex, '-' none, '=' empty"]
    for e in entries:
        co = e["core_options"]
        lines.append(f"case {e['name']} {e['call']}")
        lines.append(f"options {co['flags']} {co['block_rows']} {co['profile']} "
                     f"{e['name'] + '/plan.txt' if co['plan'] else '-'} {hx(co['description'])}")
        for k, v in co["meta"]:
            lines.append(f"meta {hx(k)} {hx(v)}")
        for r in co["relations"]:
            vals = r.get("values") or []
            words = []
            for v in vals:
                words += [v["kind"], hx(v["value"]) if v["kind"] == "text" else str(v["value"])]
            lines.append(" ".join(["rel", str(r["kind"]), str(r["code"]), hx(r.get("column")), hx(r.get("ref_a")),
                                   hx(r.get("ref_b")), str(len(vals)), *words]))
        lines += table_lines("input", e["input"])
        lines.append(f"aura {e['name']}/file.aura")
        if e["expected"] == "input":
            lines.append("expected input")
        else:
            lines += table_lines("expected", e["expected"])
        for r in e.get("reads", []):
            if "start" in r:
                lines.append(f"read window {bound(r['start'])} {bound(r['end'])}")
            else:
                lines.append("read rows " + " ".join(str(x) for x in r["rows"]))
            lines += table_lines("readtable", r["table"])
        if "book" in e:
            bk = e["book"]
            lines.append(f"book {bk['blob']} {bk['messages']} {len(bk['replay_blocks'])}")
            lines.append(f"grouprows {bk['group_rows'][0]} {bk['group_rows'][1]}")
            lines.append("values " + " ".join(hx(v) for v in bk["value_columns"]))
            for a in bk["best_after_each_message"]:
                lines.append(f"top {a['name']} {a['at'][0]} {a['at'][1]}")
            for a in bk["book_after_last_message"]:
                lines.append(f"final {a['name']} {a['at'][0]} {a['at'][1]}")
            for b in bk["replay_blocks"]:
                lines.append(f"block {b['row0']} {b['group0']} {b['bid_levels']} {b['levels']}")
                for a in b["arrays"]:
                    lines.append(f"array {a['name']} {a['dtype']} {a['at'][0]} {a['at'][1]}")
        lines.append("end")
    for r in refused:
        lines.append(f"refused {r['file']} {r['error']} {r['stage']}")
    return "\n".join(lines) + "\n"


def main() -> None:
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    out = Path(sys.argv[1])
    out.mkdir(parents=True, exist_ok=True)
    entries = []
    for fn in CASES:
        c = fn()
        print(f"case {c.name} ...", flush=True)
        entries.append(build_case(c, out))
    base = (out / REFUSED_FROM / "file.aura").read_bytes()
    refused = refused_cases(out, base)
    manifest = {"format_version": aura.AURA_VERSION, "layout": "README.md", "cases": entries, "refused": refused}
    (out / "manifest.json").write_text(json.dumps(manifest, indent=1, sort_keys=False, ensure_ascii=False) + "\n")
    (out / "index.txt").write_text(index_lines(entries, refused))
    try:
        import coverage_table  # noqa: E402  (tools/coverage_table.py)
        coverage_table.write_readme(out, manifest)
    except ImportError:
        print("no coverage table")
    total = sum(f.stat().st_size for f in out.rglob("*") if f.is_file())
    print(f"{len(entries)} cases, {len(refused)} refused files, {total} bytes in {out}")


if __name__ == "__main__":
    main()
