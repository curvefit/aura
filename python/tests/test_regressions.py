"""Regression tests for reported binding bugs, one section per GitHub issue."""

from __future__ import annotations

import decimal
import uuid

import numpy as np
import pyarrow as pa

import aura
from conftest import assert_tables_identical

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
