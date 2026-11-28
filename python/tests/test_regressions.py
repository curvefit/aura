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
    assert aura.read(raw)["notional"].tolist() == [big, big, D("1.00")]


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


def test_explicit_schema_keeps_outer_arrow_types():
    u = pa.array([uuid.UUID(int=5).bytes, uuid.UUID(int=6).bytes, uuid.UUID(int=7).bytes], pa.binary(16)).cast(pa.uuid())
    t = pa.table({"ts": [1, 2, 3], "u": u, "s": pa.array(["a", "b", "c"], pa.string_view()),
                  "code": pa.array([3, 3, 4], pa.int16()).dictionary_encode()})
    raw = aura.write_bytes(t, schema=aura.Schema({"ts": "timestamp", "u": "uuid", "s": "str", "code": "int"}))
    assert_tables_identical(aura.read(raw, as_arrow=True), t)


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
        raw = aura.write_bytes(_wide(missing))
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
    raw = aura.write_bytes(_wide())
    for as_float in (True, False):
        for where, want in (({"bid_1_price": np.nan}, [2]), ({"ask_1_size": [np.nan, 3.0]}, [3, 4]),
                            ({"bid_1_price": None}, [])):
            assert aura.read(raw, where=where, as_float=as_float)["ts"].tolist() == want, (where, as_float)
            assert _rows(list(aura.scan(raw, where=where, as_float=as_float))) == want, (where, as_float)


# ------------------------------------------------------------------ #20: float16 NaN under an explicit schema

@pytest.mark.parametrize("n", [3, 4])
@pytest.mark.parametrize("spec", ["float(2)", "price(2)", "float(2)?"])
def test_float16_with_nan_in_a_declared_decimal_column(n, spec):
    x = np.array([1.25, np.nan, 2.5, -0.5][:n], np.float16)
    raw = aura.write_bytes({"x": x}, schema=aura.Schema({"x": spec}))
    assert_arrays_identical(aura.read(raw)["x"], x, spec)
    assert aura.read(raw, as_arrow=True)["x"].type == pa.float16()


def test_float16_nan_payload_and_unknown_float_widths_are_refused():
    x = np.array([1.25, np.nan, 2.5], np.float16)
    x.view(np.uint16)[1] = 0x7E01  # a NaN with a payload: a decimal column keeps only the canonical NaN
    with pytest.raises(aura.AuraTypeError, match="payload"):
        aura.write_bytes({"x": x}, schema=aura.Schema({"x": "float(2)"}))
    assert_arrays_identical(aura.read(aura.write_bytes({"x": x}, schema=aura.Schema({"x": "float"})))["x"], x)
    if np.dtype(np.longdouble).itemsize not in (2, 4, 8):
        with pytest.raises(aura.AuraTypeError, match="longdouble|float128|float96"):
            aura._float_nan_mask(np.zeros(2, np.longdouble), None)
