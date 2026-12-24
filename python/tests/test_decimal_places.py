"""Decimals stored at the places each block needs (docs/SPEC.md 4.7): the zeros behind a value's last place cost
nothing, whatever the scale of the type; every value comes back exactly; other files keep their bytes."""

from __future__ import annotations

import ctypes
import decimal
import os
import random
import subprocess
import sys
import textwrap
from decimal import Decimal

import numpy as np
import pyarrow as pa
import pytest

import aura
import capi
from aura import _types as T

MAX128 = (1 << 127) - 1
AURA_ERR_OVERFLOW = -8


def dec(values, precision: int, scale: int, bits: int = 128, nulls=None) -> pa.Array:
    """A decimal array of the integers `values` in units of the last place (Python integers of any size)"""
    raw = b"".join((int(v) & ((1 << bits) - 1)).to_bytes(bits // 8, "little") for v in values)
    valid = None if nulls is None else pa.py_buffer(np.packbits(~np.asarray(nulls, bool), bitorder="little").tobytes())
    t = getattr(pa, f"decimal{bits}")(precision, scale)
    return pa.Array.from_buffers(t, len(values), [valid, pa.py_buffer(raw)])


def doubles(values, scale: int, nulls=None) -> np.ndarray:
    """What the integers `values` read as (docs/SPEC.md 4.6): Python rounds an int to the nearest double, once"""
    d = np.array([float(v) for v in values]) / float(10**scale)
    d[np.zeros(len(d), bool) if nulls is None else np.asarray(nulls, bool)] = np.nan
    return d


def same_doubles(got, want: np.ndarray) -> None:
    got = np.ma.filled(got, np.nan)
    assert got.dtype == np.float64 and len(got) == len(want)
    bad = np.flatnonzero((got.view(np.int64) != want.view(np.int64)) & ~(np.isnan(got) & np.isnan(want)))
    assert not len(bad), (len(bad), bad[0], got[bad[0]], want[bad[0]])


def walk(n: int, seed: int = 7, start: int = 1_000_000) -> list[int]:
    return (start + np.cumsum(np.random.default_rng(seed).integers(-60, 61, n))).tolist()


def trip(t: pa.Table, version: int = 14, **kw) -> bytes:
    """Write, read back whole, column by column and as a scan, and write the same rows in pieces."""
    raw = aura.write_bytes(t, **kw)
    assert raw[4] == version, raw[4]
    got = aura.read(raw, as_arrow=True)
    got.validate(full=True)
    assert got.equals(t)
    for name in t.column_names:
        assert aura.read(raw, columns=[name], as_arrow=True)[name].equals(t[name]), name
    assert pa.Table.from_batches(list(aura.scan(raw, as_arrow=True))).combine_chunks().equals(t.combine_chunks())
    return raw


def columns(raw: bytes) -> dict[str, dict]:
    return {c["name"]: c for c in aura.info(raw)["columns"]}


@pytest.mark.parametrize("bits,precision,scale", [(128, 38, 18), (256, 76, 18), (128, 38, 30), (256, 76, 32)])
def test_zeros_behind_the_last_place_cost_nothing(bits, precision, scale):
    n = 20_000
    for ticks in (walk(n), np.random.default_rng(3).integers(0, 10**8, n).tolist()):
        tight = aura.write_bytes(pa.table({"x": dec(ticks, 18, 3)}))
        assert tight[4] == 11  # a tight column is stored as before
        wide = trip(pa.table({"x": dec([v * 10 ** (scale - 3) for v in ticks], precision, scale, bits)}))
        assert len(wide) < len(tight) + 120


def test_mixed_places_in_one_block():
    r = random.Random(5)
    v = []
    for _ in range(6000):
        p = r.choice([0, 1, 2, 2, 2, 3, 5, 8])
        v.append(r.randrange(-(10**7), 10**7) * 10 ** (18 - p))
    raw = trip(pa.table({"x": dec(v, 38, 18)}))
    assert columns(raw)["x"]["exceptions"]
    # about 24 bits of digits, a sign and which places: far less than ticks of the most places (5.6 bytes)
    assert len(raw) < 6000 * 4.4


def test_each_block_has_its_own_places():
    """The rows of one name after another, each with its own number of places: about the size of the names apart."""
    parts = [(walk(4096, k, 10**6), p) for k, p in enumerate([2, 8, 0, 5])]
    v = [x * 10 ** (18 - p) for xs, p in parts for x in xs]
    raw = trip(pa.table({"x": dec(v, 38, 18)}), block_size=4096)
    apart = sum(len(aura.write_bytes(pa.table({"x": dec(xs, 18, 0)}))) for xs, _ in parts)
    assert len(raw) < apart * 1.05
    found = [b["bytes"][2] for b in capi.parse(raw, 0)["blocks"]]  # u8 places behind uv n_parent (two bytes)
    assert found == [2, 8, 0, 5]


@pytest.mark.parametrize("rows", [30, 60, 100, 165, 220, 1000])
def test_small_blocks_cost_two_bytes_more(rows):
    """The places and a count of no exceptions. A tenth of the values has fewer places than the others: in a small
    block, fewer places and most rows as exceptions looked smaller, but every lane has a fixed cost."""
    ticks = walk(4000)
    size = []
    for v, prec, scale in ((ticks, 18, 2), ([x * 10**16 for x in ticks], 38, 18)):
        raw = aura.write_bytes(pa.table({"x": dec(v, prec, scale)}), block_size=rows)
        size.append([b["len"] for b in capi.parse(raw, 0)["blocks"]])
    assert size[1] == [n + 2 for n in size[0]]


def test_blocks_cut_by_their_text_and_a_killed_writer(tmp_path):
    """Long texts end blocks early and leave memory for the journal beside the file (aura_set_text_memory): the blocks
    cut so state their own places too, whatever the batches, and what a killed writer left is repaired with them."""
    n, part, text_mem = 4000, 1000, 1 << 18
    r = np.random.default_rng(5)
    ticks = walk(n)
    places = [(2, 8, 0, 5)[k // part] for k in range(n)]
    x = [v * 10 ** (18 - p) for v, p in zip(ticks, places)]
    x[17] += 1           # a value of every place among those of 2
    x[2500] = 1 - 10**37  # and one that is far from the others
    text = [None if k % 9 == 8 else f"{k:06d}" + "abcdefgh" * int(m) for k, m in enumerate(r.integers(20, 90, n))]
    text[-50:] = text[:50]  # values that left memory long ago
    t = pa.table({"ts": np.arange(n), "x": dec(x, 38, 18, nulls=[k % 31 == 0 for k in range(n)]), "s": text,
                  "w": dec([v * 10**27 for v in walk(n, 2)], 76, 30, 256)})
    L = capi.L
    L.aura_set_text_memory.argtypes, L.aura_set_text_memory.restype = [ctypes.c_int64], ctypes.c_int64
    L.aura_set_text_memory(text_mem)
    try:
        raw = trip(t)
        path = tmp_path / "a.aura"
        aura.write(path, t)  # with a journal; write_bytes has none
        assert path.read_bytes() == raw
        for step in (7, 300):
            with aura.Writer(None) as w:
                for at in range(0, n, step):
                    w.write(t.slice(at, step))
                assert w.finish() == raw, step
        whole = aura.info(aura.write_bytes(t.set_column(1, "x", dec(ticks, 18, 0, nulls=t["x"].is_null()))))
        size_of_ticks = next(c["compressed_bytes"] for c in whole["columns"] if c["name"] == "x")
    finally:
        L.aura_set_text_memory(0)
    assert aura.info(raw)["blocks"] > sum(len(v or "") for v in text) // (text_mem // 4) // 2
    size = {c["name"]: c["compressed_bytes"] for c in aura.info(raw)["columns"]}
    assert size["x"] < size_of_ticks * 1.12, (size, size_of_ticks)  # three blocks have two numbers of places
    code = textwrap.dedent(f"""
        import ctypes, os, sys
        sys.path.insert(0, {os.path.dirname(os.path.abspath(__file__))!r})
        import pyarrow as pa, aura, capi
        capi.L.aura_set_text_memory.argtypes = [ctypes.c_int64]
        capi.L.aura_set_text_memory({text_mem})
        t = pa.ipc.open_file({str(tmp_path / "t.arrow")!r}).read_all()
        w = aura.Writer({str(tmp_path / "killed.aura")!r})
        for at in range(0, 3300, 100):
            w.write(t.slice(at, 100))
        os._exit(0)  # killed: no finish
    """)
    with pa.ipc.new_file(str(tmp_path / "t.arrow"), t.schema) as f:
        f.write_table(t)
    subprocess.run([sys.executable, "-c", code], check=True, env=os.environ.copy())
    left = sorted(f for f in os.listdir(tmp_path) if ".aura-tmp-" in f)
    assert len(left) == 2 and left[1] == left[0] + ".dict", left
    rep = aura.repair(tmp_path / left[0], tmp_path / "killed.aura")
    assert rep["scanned"] and rep["blocks_kept"] > 1 and 2 * part < rep["rows_kept"] < n
    fixed = (tmp_path / "killed.aura").read_bytes()
    assert fixed[4] == 14
    assert aura.read(fixed, as_arrow=True).equals(t.slice(0, rep["rows_kept"]).combine_chunks())


def test_one_value_without_trailing_zeros_among_many():
    ticks = walk(20_000)
    v = [x * 10**15 for x in ticks]
    clean = trip(pa.table({"x": dec(v, 38, 18)}))
    v[777] += 1            # one unit of the last place
    v[778] = 10**20 + 123  # and one value that needs every place
    assert len(trip(pa.table({"x": dec(v, 38, 18)}))) < len(clean) + 120


def test_negative_values_nulls_and_zeros():
    n = 5000
    ticks = [(-1) ** k * x for k, x in enumerate(walk(n))]
    v = [x * 10**15 for x in ticks]
    nulls = np.random.default_rng(1).random(n) < 0.3
    for k in np.flatnonzero(nulls)[::2]:
        v[k] = MAX128  # what stands under a null is not a value
    t = pa.table({"x": dec(v, 38, 18, nulls=nulls), "all_null": dec([0] * n, 38, 18, nulls=np.ones(n, bool)),
                  "zero": dec([0] * n, 38, 18), "one": dec([10**18] * n, 76, 18, 256)})
    for bs in (65536, 512):
        trip(t, block_size=bs)


@pytest.mark.parametrize("scale", [0, 1, 18, 19, 30, 38, 45, 76])
def test_the_largest_values_of_128_bits(scale):
    version = 14 if scale > 18 else 11  # these need every place: up to 18 places they are stored as before
    edge = [MAX128, -MAX128, -MAX128 - 1, 0, 1, -1, 2**63 - 1, 2**63, -(2**63), -(2**63) - 1, 10**38 - 1, 10**18, 5, -5]
    v = edge * 40 + [10**scale if scale <= 38 else 10**38] * 5
    t = pa.table({"x": dec(v, 76, scale, 256)})
    trip(t, version)
    trip(t, version, block_size=16)


def test_a_value_beyond_128_bits_is_refused():
    for big in ((1 << 255) - 1, -(1 << 255), 1 << 127, -(1 << 127) - 1):
        for scale in (18, 38):
            with pytest.raises(aura.AuraTypeError, match="128 bits"):
                aura.write_bytes(pa.table({"x": dec([10**18, big, 10**18], 76, scale, 256)}))


def test_random_columns():
    """Random scales, places, magnitudes, nulls, artefacts of a computation and columns near each other"""
    r = random.Random(11)
    for _ in range(60):
        n, d = r.choice([1, 2, 17, 300, 3000]), {}
        for c in range(r.randrange(1, 4)):
            bits = r.choice([128, 256])
            prec = r.choice([19, 38] if bits == 128 else [38, 76])
            scale = min(prec, r.choice([1, 8, 18, 19, 30, 38, 76]))
            lim = min(MAX128, 10**prec - 1)
            base, x, kind, v = r.randrange(scale + 1), r.randrange(1, 10**9), r.randrange(6), []
            for i in range(n):
                x += r.randrange(-9, 10)
                w = {0: x * 10 ** (scale - base), 1: x * 10 ** (scale - base) + r.choice([0] * 30 + [1, -1]),
                     2: r.randrange(-lim, lim), 3: r.choice([lim, -lim, 0, 1]),
                     4: r.randrange(-(10**6), 10**6) * 10 ** (scale - r.randrange(scale + 1)),
                     5: x * 10 ** (scale - base) if i < n // 2 else x}[kind]
                while abs(w) > lim:
                    w = abs(w) // 10
                v.append(w)
            nulls = [r.random() < 0.2 for _ in range(n)] if r.random() < 0.4 else None
            d[f"c{c}"] = dec(v, prec, scale, bits, nulls)
        t = pa.table(d)
        raw = aura.write_bytes(t, block_size=r.choice([64, 1000, 65536]))
        assert aura.read(raw, as_arrow=True).equals(t)


def test_streamed_rows_may_need_other_places_later():
    first, later = [x * 10**16 for x in walk(3000)], [x * 10**11 + 1 for x in walk(3000, 9)]
    t = pa.table({"x": dec(first + later + [10**38 - 1], 38, 18)})
    w = aura.Writer(None, block_size=1000)
    for k in range(0, t.num_rows, 700):
        w.write(t.slice(k, 700))
    raw = w.finish()
    assert raw[4] == 14 and aura.read(raw, as_arrow=True).equals(t)


def test_columns_that_follow_each_other_keep_their_predictors():
    """quote = price * qty, high/low from open and close, and a price next to another: coded as at a tight scale."""
    n, g = 8192, np.random.default_rng(2)
    price, qty = walk(n), g.integers(1, 9000, n).tolist()
    near = [p + int(k) for p, k in zip(price, g.integers(0, 3, n))]
    close = walk(n, 4)
    hi = [max(a, b) + int(k) for a, b, k in zip(price, close, g.integers(0, 2, n) * g.integers(0, 9, n))]
    quote = [p * q for p, q in zip(price, qty)]
    rel = {"near": ("diff", "price"), "hi": ("clamp_hi", "price", "close"), "quote": ("product", "price", "qty")}

    def table(scale, prec, mul, places):
        return pa.table({c: dec([v * 10 ** (scale - places[c]) if mul else v for v in vs], prec, scale if mul else places[c])
                         for c, vs in (("price", price), ("close", close), ("near", near), ("hi", hi), ("qty", qty),
                                       ("quote", quote))})

    places = {"price": 2, "close": 2, "near": 2, "hi": 2, "qty": 1, "quote": 3}
    tight = aura.write_bytes(table(0, 18, False, places), relations=rel)
    wide = trip(table(18, 38, True, places), relations=rel)
    a, b = columns(tight), columns(wide)
    for c in rel:
        assert b[c]["predictor"] == a[c]["predictor"] and b[c]["refers_to"] == a[c]["refers_to"], c
        assert b[c]["compressed_bytes"] <= a[c]["compressed_bytes"] + 16, c
    # and the planner finds the relations it finds at a tight scale
    three = ["price", "qty", "quote"]
    assert columns(trip(table(18, 38, True, places).select(three)))["quote"]["predictor"] == "product"
    a, b = (columns(aura.write_bytes(t)) for t in (table(0, 18, False, places), table(18, 38, True, places)))
    assert {c: (x["predictor"], x["refers_to"]) for c, x in a.items()} == \
        {c: (x["predictor"], x["refers_to"]) for c, x in b.items()}


def test_a_double_computed_from_a_places_column():
    n = 4096
    price = walk(n)
    d = np.array(price, np.float64) / 1000
    t = pa.table({"p": dec([x * 10**27 for x in price], 38, 30), "ratio": pa.array(d / 7.0), "again": pa.array(d)})
    trip(t, relations={"ratio": "plain"})


@pytest.mark.parametrize("scale", [1, 8, 18, 19, 22, 23, 30, 38, 40, 45, 57, 76])
def test_doubles_do_not_depend_on_the_places(scale):
    """Every row reads as (double)value / (double)10^scale, bit for bit, in blocks of different places, with ticks on
    both sides of 2^53, exceptions and nulls; whole, by column, by rows, block by block and streamed"""
    r, lim, v = random.Random(scale), 10**38 - 1, []
    for part in range(8):
        z = 10 ** r.randrange(min(max(0, scale - 18), 30), min(scale, 37) + 1)
        for k in range(500):
            x = r.randrange(-(10 ** r.randrange(1, 19)), 10 ** r.randrange(1, 19)) * z
            if part % 2 and k % 9 == 0:
                x = r.choice([x + 1, r.randrange(-lim, lim), r.randrange(2**64, 2**65), (2**53 + k) * z, (k - 2**53) * z])
            v.append(x if abs(x) <= lim else x % lim)
    nulls = [r.random() < 0.1 for _ in v]
    want = {"x": doubles(v, scale), "y": doubles(v[::-1], scale, nulls)}
    t = pa.table({"x": dec(v, 76, scale, 256), "y": dec(v[::-1], 76, scale, 256, nulls)})
    raw = trip(t, 14 if scale > 1 else 11, block_size=500)
    with aura.Writer(None, block_size=500) as w:
        for at in range(0, len(v), 700):
            w.write(t.slice(at, 700))
        streamed = w.finish()
    for b in (raw, streamed):
        got, parts = aura.read(b), list(aura.scan(b))
        for c, d in want.items():
            same_doubles(got[c], d)
            same_doubles(aura.read(b, columns=[c])[c], d)
            same_doubles(np.concatenate([np.ma.filled(p[c], np.nan) for p in parts]), d)
            same_doubles(aura.read(b, rows=range(3, 4000, 7))[c], d[3::7])


def test_equal_decimals_are_equal_doubles():
    """In a block of few places, in one of every place, and in a file from before version 14"""
    x = 748454207485 * 10**15  # 748454207485 / 10^3 is one double, x / 10^18 with both rounded first the next one
    assert float(x) / 1e18 != 748454207.485
    r = random.Random(1)
    full = [r.randrange(2**64, 2**65) for _ in range(1000)]
    v = [k * 10**15 for k in range(10**8, 10**8 + 999)] + [x] + full[1:] + [x]
    raw = trip(pa.table({"x": dec(v, 38, 18)}), block_size=1000)
    places = [b["bytes"][2] for b in capi.parse(raw, 0)["blocks"]]
    assert places[0] == 3 < places[1]
    late = [*range(1000), x, *full]  # the planned rows fit int64: stored at the 18 places of the type, as version 11
    old = trip(pa.table({"x": dec(late, 38, 18)}), 11, block_size=1000, discover=False)
    same_doubles(aura.read(raw)["x"], doubles(v, 18))
    same_doubles(aura.read(old)["x"], doubles(late, 18))
    assert aura.read(raw)["x"][999] == aura.read(raw)["x"][1999] == aura.read(old)["x"][1000] == float(x) / 1e18


@pytest.mark.parametrize("bits,precision,scale", [(32, 9, 19), (64, 18, 19), (64, 18, 30)])
def test_a_null_behind_the_largest_value_of_a_narrow_decimal(bits, precision, scale):
    """The tick of a null follows the row before it: times its power of ten it may not fit the type's width"""
    v = np.arange(1000, 20_001_000, 1000)
    nulls = np.zeros(len(v), bool)
    v[9000], nulls[9001] = (1 << (bits - 1)) - 1, True  # not in the sample that chooses the places
    with aura.Writer(None) as w:  # the writer of the core takes any integer of the width, pyarrow those of the precision
        w._write_normalized([T.Column("x", f"decimal{bits}({precision}, {scale})", v, nulls)], set())
        raw = w.finish()
    assert raw[4] == 14
    got = aura.read(raw, as_float=False)["x"]
    assert got.dtype == f"i{bits // 8}" and got.tolist() == [None if z else x for x, z in zip(v.tolist(), nulls)]
    same_doubles(aura.read(raw)["x"], doubles(v.tolist(), scale, nulls))
    if hasattr(pa, f"decimal{bits}"):
        got = aura.read(raw, as_arrow=True)["x"].combine_chunks()
        assert got.equals(dec(v.tolist(), precision, scale, bits, nulls))


def test_as_doubles_and_where():
    n = 3000
    ticks = [x if k % 500 else x * 10**6 + 1 for k, x in enumerate(walk(n))]
    v = [x * 10**15 for x in ticks]
    v[17] += 1
    t = pa.table({"k": pa.array(range(n)), "x": dec(v, 38, 18)})
    raw = trip(t, block_size=1000)
    want = [Decimal(x).scaleb(-18) for x in v]
    for k in (0, 5, 17, 500, 2999):
        got = aura.read(raw, where={"x": [want[k]]}, as_arrow=True)
        assert got["k"].to_pylist() == [i for i, x in enumerate(want) if x == want[k]], k
    assert aura.read(raw, rows=[17, 0, 500], as_arrow=True)["x"].to_pylist() == [want[17], want[0], want[500]]
    # the core's doubles: the value over 10^scale, for the ticks as for an exception row
    f = capi.File(raw)
    at = aura._File(raw, True).names.index("x")
    rc, res = f.read({at: (np.float64, n, True)})
    f.close()
    assert rc == 0
    same_doubles(res[at][0], doubles(v, 18))


def test_a_reader_without_high_words_is_told():
    """int64 output holds values up to 2^63: a larger one is an error, not a wrapped number (docs/SPEC.md 11.5)"""
    def read(values, nulls=None):
        raw = aura.write_bytes(pa.table({"x": dec(values, 38, 19, nulls=nulls)}))
        assert raw[4] == 14
        f = capi.File(raw)
        rc, res = f.read({0: (np.int64, len(values), False)})
        f.close()
        return rc, res[0][0].tolist()

    v = [k * 10**15 for k in range(1, 200)]
    rc, out = read(v + [10**19], [False] * 199 + [True])
    assert rc == 0 and out[:199] == v
    assert read(v + [10**19])[0] == AURA_ERR_OVERFLOW
    assert read(v + [-(10**19) - 1])[0] == AURA_ERR_OVERFLOW


def test_tight_columns_keep_the_version_and_the_bytes():
    """A file goes to version 14 only for a column that gains from it: one with a value beyond int64, however many
    blocks it has and however its rows come"""
    n = 4000
    for t in (pa.table({"x": dec(walk(n), 18, 4)}), pa.table({"x": dec([v * 100 for v in walk(n)], 38, 6)}),
              pa.table({"x": pa.array([Decimal(v) for v in walk(n)], pa.decimal128(38, 0))})):
        raw = trip(t, version=11)
        assert not columns(raw)["x"]["exceptions"]
    for n, block_size in ((17, 16), (4000, 1000), (65_537, 65_536)):
        t = pa.table({"x": dec([v * 100 for v in walk(n)], 38, 6), "nulls": dec([0] * n, 38, 6, nulls=np.ones(n, bool)),
                      "y": dec([v * 10**10 for v in range(n)], 38, 18)})
        for kw in ({}, {"discover": False}):
            trip(t, 11, block_size=block_size, **kw)
        with aura.Writer(None, block_size=block_size) as w:
            for at in range(0, n, 900):
                w.write(t.slice(at, 900))
            assert w.finish()[4] == 11


def test_a_wide_value_after_the_first_block():
    """The rows held before the plan decide (docs/SPEC.md 1.5): a value beyond int64 among them makes a places column,
    the first one after them is an exception as before. The same bytes, however the rows come"""
    n = 6000
    v = [x * 10**10 for x in walk(n // 2)] + [x * 10**16 for x in walk(n // 2)]
    t = pa.table({"x": dec(v, 38, 18), "k": pa.array(range(n))})
    size = {}
    for version, kw in ((14, {}), (11, {"discover": False})):  # without discovery a block is held
        raw = trip(t, version, block_size=1000, **kw)
        assert columns(raw)["x"]["exceptions"]
        size[version] = columns(raw)["x"]["compressed_bytes"]
        for step in (700, 5999):
            with aura.Writer(None, block_size=1000, **kw) as w:
                for at in range(0, n, step):
                    w.write(t.slice(at, step))
                assert w.finish() == raw, (version, step)
    assert size[14] < 0.6 * size[11]


def test_the_decimals_of_a_column_are_those_of_its_type():
    """info's decimals are the scale of the integers a read gives, not the places the column is stored at"""
    v = [x * 10**16 for x in walk(3000)]
    raw = aura.write_bytes(pa.table({"x": dec(v, 38, 18), "y": dec([x * 10**5 for x in v], 76, 30, 256),
                                     "tight": dec(walk(3000), 18, 2), "whole": dec(walk(3000), 38, 0)}))
    assert raw[4] == 14
    assert {c: d["decimals"] for c, d in columns(raw).items()} == {"x": 18, "y": 30, "tight": 2, "whole": None}
    assert aura.read(raw, as_float=False)["x"].tolist() == v
    assert "scale=2" in aura.plan(raw)  # the plan states the places


def test_plan_text_and_a_saved_plan():
    v = [x * 10**16 for x in walk(3000)]
    t = pa.table({"x": dec(v, 38, 18)})
    raw = trip(t)
    plan = aura.plan(raw)
    assert "x: decimal(38,18,16)" in plan and "scale=2" in plan and "exceptions" in plan
    assert aura.write_bytes(t, plan=plan) == raw
    other = pa.table({"x": dec([x * 10**9 + 1 for x in walk(500)] + [10**37], 38, 18)})
    again = aura.write_bytes(other, plan=plan)
    assert again[4] == 14 and aura.read(again, as_arrow=True).equals(other)
    for bad in (plan.replace("scale=2", "scale=19"), plan.replace("flags=exceptions", "")):
        assert bad != plan
        with pytest.raises((aura.AuraError, ValueError), match="scale"):
            aura.write_bytes(t, plan=bad)


def test_join(tmp_path):
    """Files whose blocks have other places, and one that is not stored so, join without a change of a value"""
    v = [[x * 10**16 for x in walk(3000)], [x * 10**14 for x in walk(3000, 2)], walk(3000, 3)]
    ts = [pa.table({"k": pa.array(range(k * 3000, k * 3000 + 3000)), "x": dec(p, 38, 18)}) for k, p in enumerate(v)]
    paths = []
    for k, t in enumerate(ts):
        paths.append(tmp_path / f"{k}.aura")
        aura.write(paths[-1], t, block_size=1000)
    assert [p.read_bytes()[4] for p in paths] == [14, 14, 11]
    for order in ([0, 1], [0, 1, 2], [2, 0, 1]):
        out = tmp_path / "out.aura"
        aura.join(out, [paths[k] for k in order])
        assert aura.read(out, as_arrow=True).equals(pa.concat_tables([ts[k] for k in order]).combine_chunks())
        out.unlink()


# ------------------------------------------------------------------------------------------------ damaged files
def _header(raw: bytes, fn, version: int | None = None) -> bytes:
    c = capi.parse(raw, 0)
    _, cols = capi.header_columns(c["header"], int.from_bytes(raw[6:8], "little"))
    fn(c["header"], cols)
    if version is not None:
        c["prefix"][4] = version
    return capi.build(c)


def test_damaged_headers_are_refused():
    raw = aura.write_bytes(pa.table({"x": dec([x * 10**16 for x in walk(500)], 38, 18)}))
    assert _header(raw, lambda h, cols: None) == raw

    def put(field, value, extra=0):
        return lambda h, cols: h.__setitem__(cols[0][field] + extra, value)

    bad = {"a type scale of 0": _header(raw, put("params", 0, 2)),
           "a type scale equal to the column's": _header(raw, put("params", 2, 2)),
           "a type scale below the column's": _header(raw, put("params", 1, 2)),
           "a type scale beyond 76": _header(raw, put("params", 77, 2)),
           "a width of 3": _header(raw, put("params", 0x83)),
           "a column scale beyond the type's": _header(raw, put("scale", 19)),
           "no exceptions flag": _header(raw, put("flags", 0)),
           "version 13": _header(raw, lambda h, cols: None, 13),
           "version 11": _header(raw, lambda h, cols: None, 11)}
    for what, b in bad.items():
        for call in (aura.info, aura.read, lambda b: aura.read(b, verify_crc=False)):
            with pytest.raises(aura.AuraError, match="damaged"):
                call(b)
                print(what)


def test_places_of_a_block_out_of_range_are_refused():
    for scale, bad in ((18, [19, 38, 200, 255]), (45, [0, 6, 46, 255])):
        raw = aura.write_bytes(pa.table({"x": dec([x * 10**16 for x in walk(500)], 76, scale, 256)}))
        assert raw[4] == 14
        for p in bad:
            c = capi.parse(raw, 0)
            c["blocks"][0]["bytes"][2] = p
            with pytest.raises(aura.AuraError, match="corrupt"):
                aura.read(capi.build(c))


def test_damaged_blocks_never_crash():
    r = random.Random(3)
    v = [x * 10**16 for x in walk(1500)]
    for k in range(0, 1500, 11):
        v[k] = r.choice([v[k] + 1, r.randrange(-(10**38) + 1, 10**38), v[k] - 1])
    t = pa.table({"x": dec(v, 38, 18, nulls=[k % 13 == 0 for k in range(1500)]), "y": dec([2 * x * 10**12 for x in walk(1500, 2)], 76, 30, 256)})
    b = bytearray(aura.write_bytes(t))
    assert b[4] == 14
    start = 16 + 512 + int.from_bytes(b[8:12], "little")
    seen = set()
    for pos in range(start, len(b) - 64):
        orig = b[pos]
        for flip in (0x33, 0x80, 0xFF):
            b[pos] = orig ^ flip
            try:
                got = aura.read(bytes(b), verify_crc=False, as_arrow=True)
                seen.add("ok" if got.equals(t) else "changed")
            except aura.AuraError:
                seen.add("refused")
        b[pos] = orig
    assert "refused" in seen
    for cut in range(start, len(b), 97):
        with pytest.raises(aura.AuraError):
            aura.read(bytes(b[:cut]), verify_crc=False)


def test_decimal_context_is_not_used():
    """Values come back exactly whatever the caller's decimal context rounds to"""
    with decimal.localcontext() as c:
        c.prec = 5
        t = pa.table({"x": dec([10**37 + 1, 7 * 10**17], 38, 18)})
        assert aura.read(aura.write_bytes(t), as_arrow=True).equals(t)
