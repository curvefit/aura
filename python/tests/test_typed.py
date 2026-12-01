"""The core's typed writer: every logical type round-trips, a one-shot and a streamed write of the same rows
give the same bytes, the plan is made from the first block's rows, and the files of the cross-binding type
matrix have the hashes the Rust test (tests/type_matrix.rs) also checks."""

from __future__ import annotations

import ctypes
import decimal
import hashlib
import json
import uuid
from pathlib import Path

import numpy as np
import pyarrow as pa
import pytest

import aura
from aura import _core as C
from conftest import assert_tables_identical

BS = 64  # block rows of the matrix files: 3 blocks and a tail


def _matrix(n: int, nulls: bool) -> pa.Table:
    """One column of every logical type, values that exercise each one (and nulls on every 5th row)."""
    i = np.arange(n)
    m = (i % 5 == 0) if nulls else None
    f64 = np.round((i * 37 % 1000) / 100.0, 2)
    f64[7 % n] = 0.1 + 0.2  # off the grid: an exception
    f64[11 % n] = np.nan
    f32 = (np.round((i * 13 % 500) / 4.0, 2)).astype(np.float32)
    f32[3 % n] = np.float32(1) / np.float32(3)
    f16 = (i % 50 / 8).astype(np.float16)
    f16.view(np.uint16)[5 % n] = 0x7E01  # NaN with a payload
    D = decimal.Decimal
    cols = {
        "ts": pa.array(1_700_000_000_000_000_000 + i * 1_000_003, pa.timestamp("ns", tz="UTC")),
        "b": pa.array(i % 3 == 0, mask=m),
        "i8": pa.array((i % 200 - 100).astype(np.int8), mask=m),
        "i16": pa.array((i * 31 % 60000 - 30000).astype(np.int16), mask=m),
        "i32": pa.array((i * 7919 - 50_000).astype(np.int32), mask=m),
        "i64": pa.array(i * 1_000_000_007 - 2**40, mask=m),
        "u8": pa.array((i % 256).astype(np.uint8), mask=m),
        "u16": pa.array((i * 17 % 65536).astype(np.uint16), mask=m),
        "u32": pa.array((i * 104729 % 2**32).astype(np.uint32), mask=m),
        "u64": pa.array(np.uint64(2**63) + i.astype(np.uint64) * np.uint64(3), mask=m),
        "f16": pa.array(f16, mask=m),
        "f32": pa.array(f32, mask=m),
        "f64": pa.array(f64, mask=m),
        "raw": pa.array(np.sin(i.astype(np.float64)), mask=m),
        "d32": pa.array([D(int(x)).scaleb(-2) for x in i * 7 % 90000], pa.decimal32(9, 2), mask=m),
        "d64": pa.array([D(int(x)).scaleb(-4) for x in i * 11], pa.decimal64(18, 4), mask=m),
        "d128": pa.array([D(int(x) * 10**25).scaleb(-3) for x in i], pa.decimal128(38, 3), mask=m),
        "d256": pa.array([D(int(x)).scaleb(-1) for x in i], pa.decimal256(40, 1), mask=m),
        "date32": pa.array((19000 + i).astype(np.int32), mask=m).cast(pa.date32()),
        "date64": pa.array(i * 86_400_000, mask=m).cast(pa.date64()),
        "t32": pa.array((i * 61 % 86400).astype(np.int32), mask=m).cast(pa.time32("s")),
        "t64": pa.array(i * 1_000_001 % 86_400_000_000, mask=m).cast(pa.time64("us")),
        "dur": pa.array(i * 999, mask=m).cast(pa.duration("ms")),
        "s": pa.array([f"sym{x % 9}" for x in i], mask=m),
        "ls": pa.array([f"€{x * 7 % 1000}" for x in i], pa.large_string(), mask=m),
        "sv": pa.array([f"view-{x % 4}" for x in i], pa.string_view(), mask=m),
        "dict": pa.array([f"k{x % 3}" for x in i], mask=m).dictionary_encode(),
        "bin": pa.array([bytes([x % 256, 0, 255]) for x in i], pa.binary(), mask=m),
        "fb6": pa.array([bytes([x % 256] * 6) for x in i], pa.binary(6), mask=m),
        "fb16": pa.array([bytes([(x + k) % 256 for k in range(16)]) for x in i], pa.binary(16), mask=m),
        "uuid": pa.array([uuid.UUID(int=int(x) * 2654435761).bytes for x in i], pa.binary(16), mask=m)
        .cast(pa.uuid()),
        "ndict": pa.array((i % 4).astype(np.int64), mask=m).dictionary_encode(),
        "null": pa.nulls(n),
    }
    return pa.table(cols)


def _stream(t: pa.Table, cuts: list[int], block_size: int) -> bytes:
    w = aura.Writer(None, block_size=block_size)
    prev = 0
    for c in cuts + [t.num_rows]:
        w.write(t.slice(prev, c - prev))
        prev = c
    return w.finish()


@pytest.mark.parametrize("nulls", [False, True])
@pytest.mark.parametrize("n", [3 * BS + 5, BS, 40])
def test_every_type_round_trips_and_one_shot_equals_streamed(n, nulls):
    t = _matrix(n, nulls)
    one = aura.write_bytes(t, block_size=BS)
    assert_tables_identical(aura.read(one, as_arrow=True), t)
    for cuts in ([1, 2, 30], [BS - 1, BS, BS + 1], list(range(7, n, 7)), [n // 2]):
        cuts = [c for c in cuts if 0 < c < n]
        assert _stream(t, cuts, BS) == one, (n, nulls, cuts)
    # per type: each column alone (no column refers to another), one-shot against two halves
    for name in t.column_names:
        single = t.select([name])
        assert _stream(single, [n // 3], BS) == aura.write_bytes(single, block_size=BS), name


def test_the_plan_is_made_from_the_first_block():
    """Rows of the first block decide; a later value that does not fit is kept exactly (it costs space only)."""
    first = np.round(np.arange(BS) * 0.25, 2)
    later = np.array([0.1 + 0.2, np.nan, -0.0, 1e300, 123.456789])
    t = {"x": np.concatenate([first, later])}
    raw = aura.write_bytes(t, block_size=BS)
    info = {c["name"]: c for c in aura.info(raw)["columns"]}
    assert info["x"]["decimals"] == 2 and info["x"]["exceptions"] and info["x"]["nullable"]
    got = aura.read(raw)["x"]
    assert np.array_equal(got.view(np.uint64), t["x"].view(np.uint64))
    # all rows within one block: the whole sample is known, so no fallback is reserved
    small = aura.write_bytes({"x": first}, block_size=BS)
    info = {c["name"]: c for c in aura.info(small)["columns"]}
    assert info["x"]["decimals"] == 2 and not info["x"]["exceptions"] and not info["x"]["nullable"]


def test_float32_decimal_or_bits_is_priced_on_the_sample():
    dec = (np.arange(5000) % 400 / 4).astype(np.float32)          # quarter steps: decimals
    ratio = (np.arange(1, 5001) / np.float32(7)).astype(np.float32)  # float32 arithmetic: the bits
    raw = aura.write_bytes({"dec": dec, "ratio": ratio})
    info = {c["name"]: c for c in aura.info(raw)["columns"]}
    assert info["dec"]["decimals"] == 2, info["dec"]
    assert info["ratio"]["storage"] == "int64" and info["ratio"]["decimals"] is None, info["ratio"]
    got = aura.read(raw)
    for k in ("dec", "ratio"):
        assert np.array_equal(got[k].view(np.uint32), locals()[k].view(np.uint32))


# ------------------------------------------------------------------ the C surface directly (ctypes)

L = C.load_lib()


def _spec(name: str, t: int, **kw) -> C.AuraColumnSpecC:
    s = C.AuraColumnSpecC()
    s.name = name.encode()
    s.type.type = t
    for k, v in kw.items():
        setattr(s.type, k, v)
    return s


def _open(specs, **opt):
    o = C.AuraWriteOptionsC()
    for k, v in opt.items():
        setattr(o, k, v)
    w = ctypes.c_void_p()
    arr = (C.AuraColumnSpecC * len(specs))(*specs)
    rc = L.aura_writer_open(ctypes.byref(w), None, arr, len(specs), ctypes.byref(o))
    return rc, w


def _last() -> str:
    return L.aura_last_error().decode()


def _i64_in(v: np.ndarray, keep: list) -> C.AuraArrayInC:
    a = C.AuraArrayInC()
    v = np.ascontiguousarray(v)
    keep.append(v)
    a.values = v.ctypes.data
    return a


def _finish(w) -> bytes:
    assert L.aura_writer_finish(w) == 0, _last()
    n = ctypes.c_int64()
    p = L.aura_writer_buf_data(w, ctypes.byref(n))
    out = ctypes.string_at(p, n.value)
    L.aura_writer_close(w)
    return out


def test_open_refuses_bad_columns_and_options_with_a_message():
    cases = [
        ([_spec("a", 5), _spec("a", 5)], {}, -10, "duplicate column name 'a'"),
        ([_spec("x" * 64, 5)], {}, -10, "too long"),
        ([_spec("a", 24)], {}, -10, "unknown logical type"),
        ([_spec("a", 13, dec_width=3, dec_precision=5)], {}, -10, "decimal width"),
        ([_spec("a", 13, dec_width=8, dec_precision=18, dec_scale=19)], {}, -10, "scale must be 0 .. 18"),
        ([_spec("a", 14, unit=4)], {}, -10, "unknown unit"),
        ([_spec("a", 5, tz=b"UTC")], {}, -10, "time zone on a type other than timestamp"),
        ([_spec("a", 5, hold=1)], {}, -10, "large and view"),
        ([_spec("a", 5)], {"block_rows": 8}, -1, "block_rows must be 16"),
        ([_spec("a", 5)], {"profile": 3}, -1, "unknown profile"),
    ]
    for specs, opt, code, text in cases:
        rc, w = _open(specs, **opt)
        assert rc == code and text in _last(), (rc, _last())
    # relations: a stated time column and scale must fit
    for kind, col, t, text in [(1, b"s", 20, "time column 's' must be"), (2, b"a", 5, "float columns only"),
                               (1, b"zz", 5, "no such column 'zz'")]:
        rel = (C.AuraRelationC * 1)()
        rel[0].kind, rel[0].column = kind, col
        rc, w = _open([_spec("a", 5), _spec("s", t)], relations=rel, nrelations=1)
        assert rc == -7 and text in _last(), (rc, _last())
    meta = (C.AuraMetaC * 1)()
    meta[0].key, meta[0].value_len = b"aura:x", 0
    rc, w = _open([_spec("a", 5)], meta=meta, nmeta=1)
    assert rc == -1 and "must not start with 'aura:'" in _last()


def test_a_refused_batch_writes_nothing():
    rc, w = _open([_spec("v", 5), _spec("s", 20)])
    assert rc == 0
    keep: list = []
    good_offs = np.array([0, 1, 3], np.int32)
    data = np.frombuffer(b"abc", np.uint8)

    def text(offs, raw=data):
        a = C.AuraArrayInC()
        o = np.ascontiguousarray(offs, np.int32)
        keep.extend([o, raw])
        a.offsets, a.values = o.ctypes.data, raw.ctypes.data
        return a

    arr = (C.AuraArrayInC * 2)(_i64_in(np.array([1, 2], np.int64), keep), text(good_offs))
    assert L.aura_writer_write(w, arr, 2) == 0
    for offs, raw, why in [(np.array([0, 3, 1]), data, "offsets decrease"),
                           (np.array([0, 1, 2]), np.frombuffer(b"\xff\xfe", np.uint8), "not valid UTF-8")]:
        bad = (C.AuraArrayInC * 2)(_i64_in(np.array([3, 4], np.int64), keep), text(offs, raw))
        assert L.aura_writer_write(w, bad, 2) != 0 and why in _last(), _last()
    # a dictionary index outside the dictionary
    d = C.AuraArrayInC()
    ids = np.array([0, 5], np.int32)
    doffs = np.array([0, 1], np.int64)
    keep += [ids, doffs]
    d.values, d.flags, d.dict_offsets, d.dict_bytes, d.dict_len = ids.ctypes.data, 0x0C, doffs.ctypes.data, \
        data.ctypes.data, 1
    bad = (C.AuraArrayInC * 2)(_i64_in(np.array([3, 4], np.int64), keep), d)
    assert L.aura_writer_write(w, bad, 2) == -1 and "outside the dictionary" in _last()
    got = aura.read(_finish(w))
    assert got["v"].tolist() == [1, 2] and got["s"].tolist() == ["a", "bc"]


def test_a_stated_scale_keeps_values_off_it_and_a_decimal_beyond_128_bits_is_refused():
    rel = (C.AuraRelationC * 1)()
    rel[0].kind, rel[0].code, rel[0].column = 2, 1, b"x"  # AURA_REL_SCALE 1
    rc, w = _open([_spec("x", 12)], relations=rel, nrelations=1)
    assert rc == 0
    keep: list = []
    x = np.array([1.5, 2.25, np.nan, -0.0, 7.1])
    assert L.aura_writer_write(w, (C.AuraArrayInC * 1)(_i64_in(x, keep)), len(x)) == 0
    raw = _finish(w)
    info = aura.info(raw)["columns"][0]
    assert info["decimals"] == 1 and info["exceptions"]
    assert np.array_equal(aura.read(raw)["x"].view(np.uint64), x.view(np.uint64))

    rc, w = _open([_spec("d", 13, dec_width=32, dec_precision=60, dec_scale=0)])
    assert rc == 0
    v = np.zeros((2, 4), np.int64)
    v[1, 2] = 1  # beyond 128 bits
    assert L.aura_writer_write(w, (C.AuraArrayInC * 1)(_i64_in(v, keep)), 2) == -8
    assert "does not fit in 128 bits" in _last() and "row 1" in _last()
    L.aura_writer_close(w)


# ------------------------------------------------------------------ cross-binding byte identity

def cross_binding_table(n: int = 300) -> dict:
    """The rows tests/type_matrix.rs builds with the Rust crate (same formulas, so the same doubles)."""
    i = np.arange(n, dtype=np.int64)
    return {
        "ts": 1_700_000_000_000 + i * 250,
        "i64": (i * 7919) % 1000 - 500,
        "px": (i * 37 % 1000).astype(np.float64) / 100.0,
        "raw": i.astype(np.float64) * 0.1,
        "flag": i % 3 == 0,
        "sym": np.array([f"s{x % 7}" for x in i.tolist()], dtype=object),
        "blob": np.array([bytes([x % 256, 1, 2]) for x in i.tolist()], dtype=object),
        "id": np.array([[(x + k) % 256 for k in range(16)] for x in i.tolist()], np.uint8),
        "dec": pa.array([decimal.Decimal(int(x)).scaleb(-2) for x in (i * 3).tolist()], pa.decimal64(18, 2)),
        "opt": np.ma.MaskedArray(i * 2, mask=(i % 5 == 0)),
        # text stored as numbers, each with a value that is not of its form in the first block and a later one
        "itext": np.array(["n/a" if x in (10, 200) else str(x * 7919 - 1_000_000) for x in i.tolist()], dtype=object),
        "utext": np.array(["?" if x in (10, 200) else
                           f"{x * 40503:08x}-{x % 65536:04x}-4{x % 4096:03x}-a{x * 7 % 4096:03x}-{x * 2654435761:012x}"
                           for x in i.tolist()], dtype=object),
        "ttext": np.array(["09:61" if x in (10, 200) else f"09:{x // 60 % 60:02d}:{x % 60:02d}.{x * 7 % 1000:03d}"
                           for x in i.tolist()], dtype=object),
    }


def relations_table(n: int = 4000) -> dict:
    """Columns the planner relates (FOLLOW, a moved order, DIFF_PREV, a product); tests/type_matrix.rs builds the
    same rows: a price walk, a flag that follows its moves (wrong on every 97th row), a bar's open as the previous
    close, a volume and its notional"""
    i = np.arange(n, dtype=np.int64)
    p = 10_000 + np.cumsum((i * 2654435761) % 7 - 3)
    side = np.zeros(n, bool)
    for k in range(1, n):
        side[k] = True if p[k] > p[k - 1] else False if p[k] < p[k - 1] else side[k - 1]
        if k % 97 == 0:
            side[k] = not side[k]
    close = p / 100.0
    vol = ((i * 40503) % 5000 + 1) / 1000.0
    return {"ts": 1_700_000_000_000 + i * 60_000, "side": side, "open": np.concatenate([close[:1], close[:-1]]),
            "close": close, "vol": vol, "notional": vol * close}


def book_table(n: int = 3000) -> dict:
    """Level updates for the book input (docs/SPEC.md 7.9); tests/type_matrix.rs builds the same rows and writes them
    as a book with no role stated, as aura.write_book does here"""
    m = np.arange(n, dtype=np.int64)
    side = np.where(m % 2 == 0, "bid", "ask").astype(object)
    price = np.where(m % 2 == 0, 100.0 - ((m * 7) % 13) * 0.25, 101.0 + ((m * 5) % 11) * 0.25)
    return {"ts": 1_700_000_000_000 + (m // 2) * 250, "side": side, "price": price, "qty": (m * 5) % 9}


# next to a copied test folder (CI copies it there), else in a checkout
MATRIX_HASHES = Path(__file__).resolve().parent / "type_matrix.json"
if not MATRIX_HASHES.is_file():
    MATRIX_HASHES = Path(__file__).resolve().parents[2] / "tests" / "type_matrix.json"


def test_cross_binding_type_matrix_hashes():
    """The same table written by Python here and by Rust in tests/type_matrix.rs gives the same bytes: both
    check the SHA-256 of their files against tests/type_matrix.json."""
    if not MATRIX_HASHES.is_file():
        pytest.skip("tests/type_matrix.json is in the repository checkout, not next to a copied test folder")
    want = json.loads(MATRIX_HASHES.read_text())
    got = {}
    t = cross_binding_table()
    got["all"] = hashlib.sha256(aura.write_bytes(t)).hexdigest()
    for k in t:
        got[k] = hashlib.sha256(aura.write_bytes({k: t[k]}, block_size=64)).hexdigest()
    got["relations"] = hashlib.sha256(aura.write_bytes(relations_table())).hexdigest()
    book = aura.write_book(None, book_table())
    assert aura.info(book)["book_layout"] == "flat"
    got["book"] = hashlib.sha256(book).hexdigest()
    assert got == want["files"], json.dumps(got, indent=1)
    plans = {c["name"]: (c["predictor"], c["refers_to"]) for c in aura.info(aura.write_bytes(relations_table()))["columns"]}
    assert plans["side"] == ("follow", ["close"]) and plans["notional"][0] == "float_expr", plans


# ------------------------------------------------------------------ cross-binding row filter

def _filter_cases(t: dict) -> list:
    """(column, values) where= cases on cross_binding_table: every type, nulls, misses, values of other kinds"""
    return [
        ("ts", [1_700_000_000_000 + 250 * 4, 1_700_000_000_000 + 250 * 299, 5]),
        ("i64", [-500, 3, 7]), ("i64", [3.0, 3.5]), ("i64", [None]),
        ("px", [0.37]), ("px", [1.0, 2.5, 3]), ("px", [decimal.Decimal("0.74")]), ("px", [float("nan")]),
        ("raw", [3 * 0.1, 0.3]),
        ("flag", [True]), ("flag", [False, None]),
        ("sym", ["s3"]), ("sym", ["s0", "s6", "nope"]), ("sym", []),
        ("blob", [bytes([5, 1, 2]), b"x"]),
        ("id", [bytes([(7 + k) % 256 for k in range(16)]), b"short"]),
        ("dec", [decimal.Decimal("0.06"), 0.09, decimal.Decimal("0.061"), 3]),
        ("opt", [None]), ("opt", [4, None]), ("opt", [6]),
        ("itext", ["n/a", str(5 * 7919 - 1_000_000), "0" + str(6 * 7919 - 1_000_000)]),
        ("utext", ["?", t["utext"][11]]),
        ("ttext", ["09:61", t["ttext"][12]]),
    ]


def _filter_brute(cols: dict, name: str, vals: list) -> list:
    """The rows whose value equals one of vals, by Python equality on the values read back (a null equals only
    None; the value is taken in the column's own type)"""
    out = []
    for r, v in enumerate(cols[name]):
        hit = False
        for x in vals:
            if x is None or v is None:
                hit |= x is None and v is None
            elif isinstance(v, decimal.Decimal):
                hit |= decimal.Decimal(str(x)) == v if isinstance(x, float) else decimal.Decimal(x) == v
            elif isinstance(v, float):  # a number cast to the column's float
                hit |= not isinstance(x, bool) and float(x) == v
            elif isinstance(v, bool) or isinstance(x, bool):
                hit |= type(v) is type(x) and v == x
            else:
                hit |= v == x
        if hit:
            out.append(r)
    return out


def _matrix_value(x) -> str:
    if x is None:
        return "null:"
    if isinstance(x, bool):
        return f"bool:{int(x)}"
    if isinstance(x, int):
        return f"int:{x}"
    if isinstance(x, float):
        return f"float:{x!r}"
    if isinstance(x, decimal.Decimal):
        return f"dec:{x}"
    if isinstance(x, str):
        return "text:" + x.encode("utf-8").hex()
    return "bytes:" + bytes(x).hex()


FILTER_MATRIX = Path(__file__).resolve().parents[2] / "tests" / "filter_matrix.txt"  # in a checkout


def test_cross_binding_filter_matrix():
    """where= on every type of the type matrix: the core's rows equal a brute-force filter of the values read back,
    in read and scan; tests/filter_matrix.txt holds the rows and tests/type_matrix.rs gets the same through Rust."""
    t = cross_binding_table()
    raw = aura.write_bytes(t, block_size=64)
    tbl = aura.read(raw, as_arrow=True)
    cols = {k: tbl[k].to_pylist() for k in tbl.column_names}
    lines = []
    for name, vals in _filter_cases(t):
        want = _filter_brute(cols, name, vals)
        got = aura.read(raw, columns=["ts"], where={name: vals})["ts"]
        rows = ((np.asarray(got) - 1_700_000_000_000) // 250).tolist()
        assert rows == want, (name, vals)
        sc = [x for b in aura.scan(raw, columns=["ts"], where={name: vals}) for x in b["ts"].tolist()]
        assert [(x - 1_700_000_000_000) // 250 for x in sc] == want, (name, vals)
        assert_tables_identical(aura.read(raw, where={name: vals}, as_arrow=True), tbl.take(pa.array(want, pa.int64())))
        lines.append("\t".join([name, "|".join(_matrix_value(x) for x in vals), ",".join(map(str, want))]))
    both = aura.read(raw, columns=["ts"], where={"sym": ["s1", "s4"], "flag": True, "opt": [None, 2, 8, 14]})["ts"]
    want = sorted(set(_filter_brute(cols, "sym", ["s1", "s4"])) & set(_filter_brute(cols, "flag", [True]))
                  & set(_filter_brute(cols, "opt", [None, 2, 8, 14])))
    assert ((np.asarray(both) - 1_700_000_000_000) // 250).tolist() == want and want
    with pytest.raises(TypeError, match=r"where\['sym'\]: expected str"):
        aura.read(raw, where={"sym": 3})
    with pytest.raises(TypeError, match=r"where\['flag'\]: expected bool"):
        aura.read(raw, where={"flag": 1})
    if FILTER_MATRIX.is_file():
        assert FILTER_MATRIX.read_text().splitlines() == lines
