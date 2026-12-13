"""Gaps in the recording of a book (docs/SPEC.md 7.10, Format 1.1): a stated boolean column marks the first message
after the recorder was down. The book is cleared there, so nothing of the old book is carried, and until the next
snapshot message the book is unknown: the depth view gives no levels and a book_unknown flag, the replay marks the
messages."""

from __future__ import annotations

import numpy as np
import pyarrow as pa
import pytest

import aura
from conftest import assert_tables_identical
from test_book_stream import flat_book

# 1 snapshot | 2 update | 3 first after a gap | 4 update | 5 snapshot | 6 update
GAPPY = pa.table({"ts": [1, 1, 2, 3, 4, 5, 5, 6],
                  "side": ["bid", "ask", "bid", "bid", "ask", "bid", "ask", "ask"],
                  "price": [9.0, 11.0, 8.0, 8.5, 10.5, 9.5, 10.0, 10.2],
                  "qty": [1, 1, 2, 4, 4, 3, 3, 1],
                  "is_snapshot": [True, True, False, False, False, True, True, False],
                  "gap": [False, False, False, True, False, False, False, False],
                  "seq": [1, 1, 2, 3, 4, 5, 5, 6]})
STREAM = dict(ts="ts", side="side", price="price", qty="qty", snapshot="is_snapshot", gap="gap", message_columns=["seq"])
HELD = dict(ts="ts", side="side", price="price", qty="qty", snapshot="is_snapshot", gap="gap")


@pytest.mark.parametrize("roles", [STREAM, HELD], ids=["streamed", "held"])
def test_a_gap_leaves_the_book_unknown_until_a_snapshot(roles):
    b = aura.write_book(None, GAPPY, **roles)
    assert b[4] == 12
    assert_tables_identical(aura.read_table(b), GAPPY)
    d = aura.read(b, depth=2)
    assert np.asarray(d["book_unknown"]).tolist() == [False, False, True, True, False, False]
    bid, ask = np.asarray(d["bid_px"]), np.asarray(d["ask_px"])
    assert bid[1].tolist() == [9.0, 8.0]
    assert np.isnan(bid[2:4]).all() and np.isnan(ask[2:4]).all()
    assert (bid[4][0], ask[4][0]) == (9.5, 10.0)  # the snapshot, nothing of the book before the gap
    ticks = aura.read(b, depth=1, as_float=False)
    assert np.asarray(ticks["bid_px"])[2][0] == -(1 << 63)
    rep = aura.read(b, replay=True)
    assert rep["unknown"].tolist() == [0, 0, 1, 1, 0, 0]
    # the book after the gap holds only what came after it: the replay's clears empty it at message 3
    blk = rep["blocks"][0]
    assert 2 in blk["clear_group"].tolist()
    # a saved plan writes the same file again
    if roles is HELD:
        assert aura.write_bytes(GAPPY, plan=aura.plan(b)) == b


def test_without_a_gap_column_there_is_no_flag():
    b = aura.write_book(None, GAPPY.drop_columns(["gap"]), ts="ts", side="side", price="price", qty="qty",
                        snapshot="is_snapshot")
    assert b[4] == 11
    assert "book_unknown" not in aura.read(b, depth=1)
    assert aura.read(b, replay=True)["unknown"] is None


def test_the_unknown_state_carries_across_batches():
    tab = flat_book(15000, 12, snap_every=4000)  # > 65,536 rows, snapshots every 4000 messages
    seq = tab["seq"].to_numpy()
    gap = (seq == 1234) | (seq == 9000)
    tab = tab.append_column("gap", pa.array(gap))
    roles = dict(ts="ts", side="side", price="price", qty="qty", snapshot="is_snapshot", gap="gap",
                 message_columns=["seq"], level_columns=["orders"])
    whole = aura.write_book(None, tab, **roles, block_size=256)
    w = aura.BookWriter(None, **roles, block_size=256)
    for i in range(0, tab.num_rows, 7777):
        w.write(tab.slice(i, 7777))
    assert w.finish() == whole
    d = aura.read(whole, depth=1)
    unk = np.asarray(d["book_unknown"])
    msgs = np.unique(seq)
    want = ((msgs >= 1234) & (msgs < 4000)) | ((msgs >= 9000) & (msgs < 12000))
    assert unk.tolist() == want.tolist()
    assert np.isnan(np.asarray(d["bid_px"])[unk]).all()


def test_a_book_without_snapshots_stays_unknown_after_a_gap():
    tab = GAPPY.drop_columns(["is_snapshot"])
    b = aura.write_book(None, tab, ts="ts", side="side", price="price", qty="qty", snapshot=False, gap="gap",
                        message_columns=["seq"])
    unk = np.asarray(aura.read(b, depth=1)["book_unknown"]).tolist()
    assert unk == [False, False, True, True, True, True]
    assert_tables_identical(aura.read_table(b), tab)


def test_the_gap_column_is_boolean():
    bad = GAPPY.set_column(5, "gap", pa.array([0, 0, 0, 1, 0, 0, 0, 0]))
    with pytest.raises(aura.AuraTypeError, match="gap column 'gap' must be boolean"):
        aura.write_book(None, bad, **STREAM)
