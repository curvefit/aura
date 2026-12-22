"""Regression tests for reported binding bugs, one section per GitHub issue."""

from __future__ import annotations

import decimal
import uuid

import numpy as np
import pyarrow as pa
import pytest

import aura
from conftest import assert_arrays_identical, assert_tables_identical

D = decimal.Decimal


# ------------------------------------------------------------------ #13: hi words and outer types in books

def test_book_message_decimals_beyond_64_bits_round_trip():
    big = D("123456789012345678901234.56")
    t = pa.table({"ts": [1, 1, 2], "side": ["bid", "ask", "bid"], "price": [1.0, 2.0, 1.0], "qty": [1.0, 1.0, 1.0],
                  "notional": pa.array([big, big, D("1.00")], pa.decimal128(38, 2))})
    raw = aura.write_book(None, t, message_columns=["notional"])
    assert [c["level"] for c in aura.info(raw)["stored_columns"] if c["name"] == "notional"] == ["message"]
    assert_tables_identical(aura.read(raw, as_arrow=True), t)
    # NumPy: the nearest doubles; as_float=False: the exact unscaled integers (Python ints beyond int64)
    assert aura.read(raw)["notional"].tolist() == [float(big), float(big), 1.0]
    assert aura.read(raw, as_float=False)["notional"].tolist() == [int(big * 100), int(big * 100), 100]


def test_book_messages_split_on_the_high_word_of_a_decimal():
    # the two values share their low 64 bits: they are different messages all the same
    t = pa.table({"ts": [1, 1], "side": ["bid", "bid"], "price": [1.0, 2.0], "qty": [1.0, 1.0],
                  "m": pa.array([D(1), D(1 + 2**64)], pa.decimal128(38, 0))})
    raw = aura.write_book(None, t, message_columns=["m"])
    assert aura.info(raw)["messages"] == 2
    assert_tables_identical(aura.read(raw, as_arrow=True), t)
    # a column that is only constant within each message in its low word stays a level column
    t = pa.table({"ts": [1, 1], "side": ["bid", "ask"], "price": [1.0, 2.0], "qty": [1.0, 1.0],
                  "x": pa.array([D(1), D(1 + 2**64)], pa.decimal128(38, 0))})
    raw = aura.write_book(None, t)
    assert {c["name"]: c["level"] for c in aura.info(raw)["stored_columns"]}["x"] == "level"
    assert_tables_identical(aura.read(raw, as_arrow=True), t)


def test_book_columns_keep_their_outer_arrow_types():
    u = pa.array([uuid.UUID(int=5).bytes, uuid.UUID(int=6).bytes, uuid.UUID(int=6).bytes, uuid.UUID(int=7).bytes],
                 pa.binary(16)).cast(pa.uuid())
    t = pa.table({"ts": [1, 1, 2, 3], "side": pa.array(["bid", "ask", "bid", "ask"], pa.string_view()),
                  "price": [1.0, 2.0, 1.0, 2.0], "qty": [1.0, 1.0, 1.0, 1.0], "u": u,
                  "venue": pa.array(["x", "x", "y", "z"], pa.string_view()),
                  "code": pa.array([3, 3, 4, 5], pa.int16()).dictionary_encode(),
                  "tag": pa.array(["a", "b", "c", "d"], pa.string_view())})
    raw = aura.write_book(None, t, message_columns=["u", "venue", "code"])
    assert {c["name"] for c in aura.info(raw)["stored_columns"] if c["level"] == "message"} >= {"u", "venue", "code"}
    assert_tables_identical(aura.read(raw, as_arrow=True), t)
    side_int = t.set_column(1, "side", pa.array([0, 1, 0, 1], pa.int8()).dictionary_encode())
    assert_tables_identical(aura.read(aura.write_book(None, side_int), as_arrow=True), side_int)


def test_outer_arrow_types_survive():
    u = pa.array([uuid.UUID(int=5).bytes, uuid.UUID(int=6).bytes, uuid.UUID(int=7).bytes], pa.binary(16)).cast(pa.uuid())
    t = pa.table({"ts": [1, 2, 3], "u": u, "s": pa.array(["a", "b", "c"], pa.string_view()),
                  "code": pa.array([3, 3, 4], pa.int16()).dictionary_encode()})
    raw = aura.write_bytes(t)
    assert_tables_identical(aura.read(raw, as_arrow=True), t)


def test_wide_snapshot_level_columns_with_an_outer_type_are_stored_as_they_are():
    cols = {"ts": np.arange(5)}
    for s, v in (("bid", 99.0), ("ask", 101.0)):
        for i in range(2):
            cols[f"{s}_{i}_price"] = pa.array([v + i] * 5).dictionary_encode()
            cols[f"{s}_{i}_size"] = pa.array([1.0 + i] * 5)
    t = pa.table(cols)
    assert_tables_identical(aura.read(aura.write_bytes(t), as_arrow=True), t)


# ------------------------------------------------------------------ #18: where= on wide-book levels, as ticks

def _wide(missing: str | None = None):
    nan = np.nan
    t = {"ts": np.array([1, 2, 3, 4]),
         "bid_0_price": np.array([105.5, 105.0, 105.5, 104.5]), "bid_0_size": np.array([1.25, 2.0, 3.0, 1.25]),
         "bid_1_price": np.array([105.0, nan, 105.0, 104.0]), "bid_1_size": np.array([2.0, nan, 2.0, 5.0]),
         "ask_0_price": np.array([106.0, 106.0, 106.0, 105.0]), "ask_0_size": np.ones(4),
         "ask_1_price": np.array([106.5, 106.5, nan, 105.5]), "ask_1_size": np.array([2.0, 2.0, nan, 3.0])}
    if missing == "null":
        t = pa.table({k: pa.array(v, mask=np.isnan(v)) if v.dtype.kind == "f" else v for k, v in t.items()})
    return t


def _rows(parts) -> list:
    return np.concatenate([np.asarray(p["ts"]) for p in parts]).tolist() if parts else []


def test_where_on_wide_book_levels_is_in_user_units_whatever_as_float():
    for missing in (None, "null"):
        raw = aura.write_bytes(_wide(missing), fold=True)
        assert aura.info(raw)["book_layout"] == "wide"
        for where, want in (({"bid_0_price": 105.5}, [1, 3]), ({"bid_0_size": [1.25, 3]}, [1, 3, 4]),
                            ({"ask_1_price": 106.5, "bid_0_price": 105.0}, [2]), ({"bid_0_price": 105.55}, []),
                            ({"bid_1_price": None}, [2] if missing == "null" else [])):
            for as_float in (True, False):
                got = aura.read(raw, where=where, as_float=as_float)
                assert got["ts"].tolist() == want, (missing, where, as_float)
                assert _rows(list(aura.scan(raw, where=where, as_float=as_float))) == want, (missing, where, as_float)
        ticks = aura.read(raw, where={"bid_0_price": 105.5}, as_float=False)
        assert ticks["bid_0_price"].tolist() == [1055, 1055] and ticks["bid_0_size"].tolist() == [125, 300]


def test_where_nan_on_wide_book_levels_matches_missing_levels_whatever_as_float():
    raw = aura.write_bytes(_wide(), fold=True)
    for as_float in (True, False):
        for where, want in (({"bid_1_price": np.nan}, [2]), ({"ask_1_size": [np.nan, 3.0]}, [3, 4]),
                            ({"bid_1_price": None}, [])):
            assert aura.read(raw, where=where, as_float=as_float)["ts"].tolist() == want, (where, as_float)
            assert _rows(list(aura.scan(raw, where=where, as_float=as_float))) == want, (where, as_float)


# ------------------------------------------------------------------ #20: float16 NaN and NaN payloads

@pytest.mark.parametrize("n", [3, 4])
def test_float16_with_nan_round_trips(n):
    x = np.array([1.25, np.nan, 2.5, -0.5][:n], np.float16)
    raw = aura.write_bytes({"x": x})
    assert_arrays_identical(aura.read(raw)["x"], x)
    assert aura.read(raw, as_arrow=True)["x"].type == pa.float16()


def test_nan_payloads_round_trip_and_unknown_float_widths_are_refused():
    x = np.array([1.25, np.nan, 2.5], np.float16)
    x.view(np.uint16)[1] = 0x7E01  # a NaN with a payload
    assert_arrays_identical(aura.read(aura.write_bytes({"x": x}))["x"], x)
    d = np.array([1.25, np.nan, 2.5, 3.75] * 50)
    d.view(np.uint64)[1] = 0x7FF8000000000123  # in a column stored as decimals: an exception, bit for bit
    raw = aura.write_bytes({"d": d})
    assert {c["name"]: c["decimals"] for c in aura.info(raw)["columns"]}["d"] == 2
    assert_arrays_identical(aura.read(raw)["d"], d)
    if np.dtype(np.longdouble).itemsize > 8:
        with pytest.raises(aura.AuraTypeError, match="extended precision"):
            aura.write_bytes({"x": np.zeros(2, np.longdouble)})


# ------------------------------------------------------------------ #21: all-null and empty batches of text
# (integer, UUID and clock text: dictionary text until the core stores such text as numbers, step P-B)

_TEXT_PLANS = {
    "int": ([str(10**9 + 7 * i) for i in range(64)], "int64"),
    "uuid": ([str(uuid.UUID(int=(i * 2654435761) << 40)) for i in range(64)], "bytes16"),
    "tmpl": ([f"09:30:{i // 10:02d}.{i % 10:03d}{i:03d}" for i in range(64)], "int64"),
}
_EMPTYISH = {
    "null strings": pa.array([None, None], pa.string()),
    "null type": pa.nulls(3),
    "empty": pa.array([], pa.string()),
    "empty null type": pa.nulls(0),
    "null dictionary": pa.DictionaryArray.from_arrays(pa.array([None, None], pa.int32()), pa.array(["not a number"])),
}


def _stream(batches, block_size):
    w = aura.Writer(None, block_size=block_size)
    for b in batches:
        w.write({"k": np.arange(len(b), dtype=np.int64), "s": b})
    return w.finish()


def _expect(batches):
    s = pa.concat_arrays([b.cast(pa.string()) for b in batches])
    return pa.table({"k": pa.array(np.concatenate([np.arange(len(b), dtype=np.int64) for b in batches])), "s": s})


@pytest.mark.parametrize("plan", sorted(_TEXT_PLANS))
@pytest.mark.parametrize("what", sorted(_EMPTYISH))
def test_streamed_text_stored_as_numbers_takes_all_null_and_empty_batches(plan, what):
    words, storage = _TEXT_PLANS[plan]
    first, later = pa.array(words), _EMPTYISH[what]
    # planned from the first batch (a block's worth of rows), then the all-null / empty batch
    batches = [first, later, first.slice(5, 7)]
    raw = _stream(batches, block_size=16)
    assert {c["name"]: c["storage"] for c in aura.info(raw)["columns"]}["s"] == storage
    assert_tables_identical(aura.read(raw, as_arrow=True), _expect(batches))
    # held before the plan is made: it does not change the plan the other rows give
    batches = [first.slice(0, 20), later, first.slice(20)]
    raw = _stream(batches, block_size=4096)
    assert {c["name"]: c["storage"] for c in aura.info(raw)["columns"]}["s"] == storage
    assert_tables_identical(aura.read(raw, as_arrow=True), _expect(batches))


# ------------------------------------------------------------------ #22: side_values on binary side columns

def _sided(side):
    return pa.table({"ts": [0, 0, 1, 1, 2], "side": side, "price": [1.0, 2, 1, 2, 1], "qty": [1.0, 1, 1, 1, 3]})


@pytest.mark.parametrize("side_values", [(b"B", b"A"), ("B", "A"), (b"B", "A")])
@pytest.mark.parametrize("typ", [pa.binary(), pa.large_binary(), pa.string(), pa.large_string()])
def test_side_values_match_in_the_side_column_type(side_values, typ):
    t = _sided(pa.array(["B", "A", "B", "A", "B"]).cast(typ))
    raw = aura.write_book(None, t, side_values=side_values)
    assert_tables_identical(aura.read(raw, as_arrow=True), t)
    binary = pa.types.is_binary(typ) or pa.types.is_large_binary(typ)
    a, b = (b"A", b"B") if binary else ("A", "B")
    assert aura.read(raw)["side"].tolist() == [b, a, b, a, b]
    assert aura.read(raw, where={"side": a})["ts"].tolist() == [0, 1]
    assert aura.read(raw, depth=1)["ask_px"][:, 0].tolist() == [2.0, 2.0, 2.0]


def test_side_values_that_are_missing_or_not_text_are_refused():
    t = _sided(pa.array([b"B", b"A", b"B", b"X", b"B"]))
    with pytest.raises(aura.AuraTypeError, match="other than"):
        aura.write_book(None, t, side_values=(b"B", b"A"))
    # bytes that are not text are side values of a binary column like any other (the file keeps them as bytes)
    t = _sided(pa.array([b"\xff", b"\xfe", b"\xff", b"\xfe", b"\xff"]))
    raw = aura.write_book(None, t, side_values=(b"\xff", b"\xfe"))
    assert_tables_identical(aura.read(raw, as_arrow=True), t)
    with pytest.raises(aura.AuraTypeError, match="str or bytes"):
        aura.write_book(None, _sided(pa.array(["B", "A", "B", "A", "B"])), side_values=(1, 0))


def test_side_values_must_differ():
    # one value for both sides used to write a file that could not be read back
    for side, pair in ((["B"] * 5, ("B", "B")), (["B"] * 5, ("B", b"B")), ([True] * 5, (True, 1)), ([1] * 5, (1, 1))):
        with pytest.raises(ValueError, match="two different values"):
            aura.write_book(None, _sided(pa.array(side)), side_values=pair)


# ------------------------------------------------------------------ #23: extra level columns of a book

def _near_decimal_book(n: int = 4000, seed: int = 7) -> dict:
    rng = np.random.default_rng(seed)
    price = np.round((10_000 + rng.integers(-50, 50, n)) * 0.01, 2)
    qty = np.round(rng.integers(0, 500, n) * 0.1, 1)
    return {"ts": np.repeat(np.arange(n // 4), 4), "side": np.tile(["bid", "bid", "ask", "ask"], n // 4).astype(object),
            "price": price, "qty": qty, "notional": price * qty, "fee": qty * 0.003, "orders": rng.integers(1, 9, n)}


def test_book_keeps_extra_level_columns_bit_for_bit():
    t = _near_decimal_book(n=400)
    odd = {"third": t["qty"] / 3, "nan": np.where(np.arange(400) % 7 == 0, np.nan, t["qty"] * 0.003),
           "negzero": np.where(np.arange(400) % 5 == 0, -0.0, t["qty"] * 0.003),
           "f16": (t["qty"] * 0.5).astype(np.float16)}
    got = aura.read(aura.write_book(None, {**t, **odd}))
    for nm, v in {**t, **odd}.items():
        if nm != "side":
            assert_arrays_identical(got[nm], v, nm)


# ------------------------------------------------------------------ #27: what depth= gives for a missing level

def test_depth_ticks_mark_a_missing_level_with_int64_min_as_documented():
    raw = aura.write_book(None, {"ts": np.array([1, 1, 2]), "side": np.array(["bid", "ask", "bid"], dtype=object),
                                 "price": np.array([0.0, 100.5, 99.0]), "qty": np.array([1.0, 2.0, 3.0])})
    lo = np.iinfo(np.int64).min
    d = aura.read(raw, depth=3, as_float=False)
    assert d["bid_px"].tolist() == [[0, lo, lo], [990, 0, lo]]  # a real price of 0 is not a missing level
    assert d["bid_qty"].tolist() == [[1, 0, 0], [3, 1, 0]]
    assert d["ask_px"].tolist() == [[1005, lo, lo]] * 2 and d["ask_qty"].tolist() == [[2, 0, 0]] * 2
    f = aura.read(raw, depth=3)
    assert np.isnan(f["bid_px"][0, 1:]).all() and f["bid_px"][1].tolist()[:2] == [99.0, 0.0]
    doc = " ".join(aura.read.__doc__.split())
    assert "INT64_MIN" in doc and "integer ticks and a 0 price" not in doc


def test_bool_bytes_without_null_bytes_gives_a_byte_per_row():
    """Found by tests/fuzz/fuzz_hostile.c on a valid file: aura_read with AURA_OUT_BOOL_BYTES but without
    AURA_OUT_NULL_BYTES took the decoder's bitmap for a bool column of a whole-file read and still described it as
    one byte per row (value_bytes 1), so a caller reading `length` bytes read ceil(length / 8) bytes of bits and
    then past the end of the buffer. The bindings always pass both flags, so only a C caller could meet it."""
    from aura import _core as core

    n = 4000
    flag = (np.arange(n) * 7 % 5 < 2)
    data = aura.write_bytes({"ts": np.arange(n, dtype=np.int64), "flag": flag})
    with aura._File(data, True) as f:
        for flags in (core.AURA_OUT_BOOL_BYTES, core.AURA_OUT_BOOL_BYTES | core.AURA_OUT_NULL_BYTES):
            r = aura._core_read(f, ["flag"], None, None, flags=flags)
            o = r.cols[0]
            assert (o.length, o.value_bytes) == (n, 1)
            np.testing.assert_array_equal(r.view(o.values, n, np.uint8), flag.astype(np.uint8))
        r = aura._core_read(f, ["flag"], None, None, flags=0)  # the Arrow layout: a bitmap, no bytes per value
        o = r.cols[0]
        assert o.value_bytes == 0
        np.testing.assert_array_equal(np.unpackbits(r.view(o.values, (n + 7) // 8, np.uint8), bitorder="little")[:n],
                                      flag.astype(np.uint8))


@pytest.mark.parametrize("columns", [1, 6, 40])
def test_float_columns_with_nan_on_some_sampled_rows(columns):
    """The search for a float as an expression of two others keeps the other columns' values at five sampled rows,
    leaving out those that are NaN there. It took the number of values at the last row for all five, so with NaN on the
    earlier rows it read entries nobody had written and crashed on their column numbers."""
    rng = np.random.default_rng(1)
    a = -(1 + rng.random(1000)).astype("f4")
    t = {"a": a, "b": np.nextafter(a, np.float32(0))}
    for c in range(columns):
        t[f"c{c}"] = (10 + rng.normal(size=1000)).astype("f4")
        t[f"c{c}"][:499] = np.nan
    back = aura.read(aura.write_bytes(t))
    for name, x in t.items():
        np.testing.assert_array_equal(back[name].view("u4"), x.view("u4"))
