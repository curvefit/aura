"""Messages without levels through the flat input (docs/SPEC.md 7.2, 7.9): a row whose price, side and quantity are
null is a message of its own with no level rows. The file marks that such messages are rows of the table (Format
1.1, version byte 12) and every read of the table gives the row back; a file without them stays version 11."""

from __future__ import annotations

import numpy as np
import pyarrow as pa
import pyarrow.compute as pc
import pytest

import aura
from conftest import assert_tables_identical
from test_book_stream import ROLES, flat_book

SCHEMA = pa.schema([("ts", pa.int64()), ("side", pa.string()), ("price", pa.float64()), ("qty", pa.int64()),
                    ("is_snapshot", pa.bool_()), ("seq", pa.int64()), ("orders", pa.int64())])


def small() -> pa.Table:
    """Update, empty update, update, empty snapshot (empties the book), snapshot"""
    return pa.table({"ts": [1, 1, 2, 3, 3, 4, 5, 5],
                     "side": ["bid", "ask", None, "bid", "ask", None, "bid", "ask"],
                     "price": [9.0, 11.0, None, 8.0, 12.0, None, 7.0, 13.0],
                     "qty": [1, 1, None, 2, 2, None, 3, 3],
                     "is_snapshot": [True, True, False, False, False, True, True, True],
                     "seq": [1, 1, 2, 3, 3, 4, 5, 5],
                     "orders": [1, 1, None, 2, 2, None, 3, 3]}, schema=SCHEMA)


HOLD = dict(ts="ts", side="side", price="price", qty="qty", snapshot="is_snapshot", message_columns=["seq"])


@pytest.mark.parametrize("roles", [ROLES, HOLD], ids=["streamed", "held"])
def test_messages_without_levels_read_back(roles):
    tab = small()
    b = aura.write_book(None, tab, **roles)
    assert b[4] == 12  # Format 1.1
    assert_tables_identical(aura.read_table(b), tab)
    d = aura.read(b, depth=2)
    bid = np.asarray(d["bid_px"])
    assert len(bid) == 5  # five messages: the two without levels are messages too
    assert bid[1].tolist()[0] == 9.0  # an empty update leaves the book as it is
    assert np.isnan(bid[3]).all()  # an empty snapshot empties it
    assert bid[4].tolist()[0] == 7.0
    # rows= and where= count the rows of messages without levels
    assert aura.read_table(b, rows=[2, 5])["seq"].to_pylist() == [2, 4]
    got = aura.read_table(b, where={"seq": 4})
    assert got.num_rows == 1 and got["price"].null_count == 1 and got["side"].null_count == 1
    assert aura.read_table(b, start=2, end=3)["seq"].to_pylist() == [2, 3, 3]
    with pytest.raises(ValueError, match="ascending"):
        aura.read_table(b, rows=[5, 2])


def test_a_book_without_them_stays_version_11():
    tab = small().filter(pc.is_valid(small()["price"]))
    assert aura.write_book(None, tab, **ROLES)[4] == 11
    assert aura.write_book(None, tab, **HOLD)[4] == 11


def test_one_found_after_the_header_is_written():
    # blocks of 64 messages: the header is written long before the empty message near the end, and is written again
    # at finish with the flag and the version; the plan leaves the flag out (a fact of the rows, not a coding)
    tab = flat_book(20000, 9)
    cols = {c: tab[c].to_pylist() for c in tab.column_names}
    k = tab.num_rows - 5
    for c in ("side", "price", "qty", "orders"):
        cols[c].insert(k, None)
    cols["ts"].insert(k, cols["ts"][k])
    cols["is_snapshot"].insert(k, False)
    cols["seq"].insert(k, -7)
    t2 = pa.table({c: pa.array(v, tab[c].type) for c, v in cols.items()})
    b = aura.write_book(None, t2, **ROLES, block_size=64)
    assert b[4] == 12
    assert_tables_identical(aura.read_table(b), t2)
    plan = aura.plan(b)
    assert plan.startswith("aura-plan version=11") and "empty" not in plan.splitlines()[0]
    w = aura.BookWriter(None, **ROLES, block_size=64)
    for i in range(0, t2.num_rows, 9999):
        w.write(t2.slice(i, 9999))
    assert w.finish() == b


@pytest.mark.parametrize("roles", [ROLES, HOLD], ids=["streamed", "held"])
def test_a_row_without_a_price_holds_no_level_value(roles):
    tab = small()
    with pytest.raises(aura.AuraTypeError, match="neither a side nor a quantity"):
        aura.write_book(None, tab.set_column(3, "qty", pa.array([1, 1, 5, 2, 2, None, 3, 3], pa.int64())), **roles)
    if roles is ROLES:  # a level column (stated) with a value there
        bad = tab.set_column(6, "orders", pa.array([1, 1, 4, 2, 2, None, 3, 3], pa.int64()))
        with pytest.raises(aura.AuraTypeError, match="level column is null there"):
            aura.write_book(None, bad, **roles)
