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


def _gap_table(n_msgs, gap_at, *, snap_at=(0,), extra=False, extra_nulls=False, lvl_mode=None, qty_type=pa.int64()):
    """Synthetic book table for gap + nullable column combinations."""
    ts, side, px, qty, snap, gap, seq, lvl = [], [], [], [], [], [], [], []
    snap_set = set(snap_at)
    gap_set = set(gap_at)
    for m in range(n_msgs):
        for s, p in ((0, 100 - m % 3), (1, 101 + m % 3)):
            ts.append(1000 + m)
            side.append(s)
            px.append(p)
            qty.append(5 + m)
            snap.append(m in snap_set)
            gap.append(m in gap_set)
            seq.append(None if (extra_nulls and m % 2 == 1) else m)
            if lvl_mode == "all_null":
                lvl.append(None)
            elif lvl_mode == "partly_null":
                lvl.append(None if (m + s) % 2 == 0 else m * 10 + s)
            elif lvl_mode == "str_partly_null":
                lvl.append(None if (m + s) % 2 == 0 else f"lv{m % 4}")
            elif lvl_mode == "int32":
                lvl.append(m * 10 + s)
    d = dict(
        ts=pa.array(ts, pa.int64()),
        side=pa.array(side, pa.int8()),
        price=pa.array(px, pa.int64()),
        qty=pa.array(qty, qty_type),
        is_snapshot=pa.array(snap, pa.bool_()),
        gap=pa.array(gap, pa.bool_()),
    )
    if extra:
        d["seq"] = pa.array(seq, pa.int64())
    if lvl_mode is not None:
        typ = pa.string() if lvl_mode == "str_partly_null" else pa.int32() if lvl_mode == "int32" else pa.int64()
        d["count"] = pa.array(lvl, typ)
    return pa.table(d)


@pytest.mark.parametrize("lvl_mode", ["all_null", "partly_null", "str_partly_null", "int32"])
@pytest.mark.parametrize("extra,extra_nulls", [(False, False), (True, False), (True, True)])
@pytest.mark.parametrize("stated", [True, False], ids=["streamed", "held"])
def test_gap_with_nullable_or_converted_level_and_message_columns(lvl_mode, extra, extra_nulls, stated):
    """A book with gap= stores t->n + 1 inner columns (side derived, _snapshot_start and _book_unknown added);
    any last column that converts through cv_buf/cv_null (nullable, non-8-byte, text) must round-trip cleanly."""
    t = _gap_table(6, gap_at=(2,), snap_at=(0, 4), extra=extra, extra_nulls=extra_nulls, lvl_mode=lvl_mode)
    kw = dict(ts="ts", side="side", price="price", qty="qty", snapshot="is_snapshot", side_values=(0, 1), gap="gap")
    if stated:
        kw["message_columns"] = ["seq"] if extra else []
        kw["level_columns"] = ["count"]
    b = aura.write_book(None, t, **kw)
    assert_tables_identical(aura.read_table(b), t)
    d = aura.read(b, depth=2)
    assert np.asarray(d["book_unknown"]).tolist() == [False, False, True, True, False, False]
    assert np.isnan(np.asarray(d["bid_px"])[2:4]).all()
    assert not np.isnan(np.asarray(d["bid_px"])[4][0])
    # Saved plan round-trip on held books with gap + nullable level column
    if not stated:
        assert aura.write_bytes(t, plan=aura.plan(b)) == b


@pytest.mark.parametrize("stated", [True, False], ids=["streamed", "held"])
def test_gap_with_non_direct_qty_and_no_extra_level_columns(stated):
    """When there are no extra level columns, qty itself sits at inner slot t->n; a non-8-byte qty (int32)
    goes through convert_column and also needs slot t->n reserved."""
    t = _gap_table(5, gap_at=(2,), snap_at=(0, 4), qty_type=pa.int32())
    kw = dict(ts="ts", side="side", price="price", qty="qty", snapshot="is_snapshot", side_values=(0, 1), gap="gap")
    if stated:
        kw["message_columns"] = []
        kw["level_columns"] = []
    b = aura.write_book(None, t, **kw)
    assert_tables_identical(aura.read_table(b), t)
    d = aura.read(b, depth=2)
    assert np.asarray(d["book_unknown"]).tolist() == [False, False, True, True, False]


@pytest.mark.parametrize("stated", [True, False], ids=["streamed", "held"])
@pytest.mark.parametrize(
    "case,n_msgs,snap_at,gap_at,want_unk",
    [
        ("gap_on_first_delta", 4, (2,), (0,), [True, True, False, False]),
        ("gap_on_first_snapshot", 4, (0,), (0,), [False, False, False, False]),
        ("gap_on_last_message", 4, (0,), (3,), [False, False, False, True]),
        ("gap_right_after_snapshot", 5, (0, 3), (1,), [False, True, True, False, False]),
        ("consecutive_gaps", 5, (0, 4), (1, 2), [False, True, True, True, False]),
    ],
)
def test_gap_boundary_positions_with_nullable_level_column(stated, case, n_msgs, snap_at, gap_at, want_unk):
    t = _gap_table(n_msgs, gap_at=gap_at, snap_at=snap_at, extra=True, extra_nulls=True, lvl_mode="partly_null")
    kw = dict(ts="ts", side="side", price="price", qty="qty", snapshot="is_snapshot", side_values=(0, 1), gap="gap")
    if stated:
        kw["message_columns"] = ["seq"]
        kw["level_columns"] = ["count"]
    b = aura.write_book(None, t, **kw)
    assert_tables_identical(aura.read_table(b), t)
    d = aura.read(b, depth=2)
    unk = np.asarray(d["book_unknown"])
    assert unk.tolist() == want_unk
    if unk.any():
        assert np.isnan(np.asarray(d["bid_px"])[unk]).all()
        assert np.isnan(np.asarray(d["ask_px"])[unk]).all()
    if (~unk).any():
        assert not np.isnan(np.asarray(d["bid_px"])[~unk][:, 0]).any()
    rep = aura.read(b, replay=True)
    assert rep["unknown"].tolist() == [int(x) for x in want_unk]


def test_gap_right_after_snapshot_at_same_timestamp():
    """A gap message sharing the timestamp of the preceding snapshot still clears and marks unknown."""
    t = pa.table({
        "ts": pa.array([10, 10, 10, 10, 11, 11], pa.int64()),
        "side": pa.array([0, 1, 0, 1, 0, 1], pa.int8()),
        "price": pa.array([100, 101, 99, 102, 98, 103], pa.int64()),
        "qty": pa.array([5, 5, 6, 6, 7, 7], pa.int64()),
        "is_snapshot": pa.array([True, True, False, False, True, True], pa.bool_()),
        "gap": pa.array([False, False, True, True, False, False], pa.bool_()),
        "count": pa.array([None, None, None, 1, None, None], pa.int64()),
    })
    for stated in (True, False):
        kw = dict(ts="ts", side="side", price="price", qty="qty", snapshot="is_snapshot",
                  side_values=(0, 1), gap="gap")
        if stated:
            kw["message_columns"] = []
            kw["level_columns"] = ["count"]
        b = aura.write_book(None, t, **kw)
        assert_tables_identical(aura.read_table(b), t)
        d = aura.read(b, depth=2)
        assert np.asarray(d["book_unknown"]).tolist() == [False, True, False]
        assert np.isnan(np.asarray(d["bid_px"])[1]).all()
        assert np.asarray(d["bid_px"])[2][0] == 98.0


def test_gap_streaming_book_writer_multi_block_with_nullable_level_and_message_columns():
    """BookWriter streaming across > 65,536 rows and multiple blocks with gap=, nullable message column,
    and all-null + partly-null level columns (including nulls arriving only in later batches)."""
    n_msgs = 35000  # 70,000 rows > 65,536 plan sample
    t = _gap_table(n_msgs, gap_at=(0, 17500, n_msgs - 1), snap_at=(100, 20000),
                   extra=True, extra_nulls=True, lvl_mode="all_null")
    # Second level column: non-null in first half, partly null in second half
    second = [i if i < 40000 else (None if i % 3 == 0 else i) for i in range(t.num_rows)]
    t = t.append_column("extra_lvl", pa.array(second, pa.int64()))
    kw = dict(ts="ts", side="side", price="price", qty="qty", snapshot="is_snapshot",
              side_values=(0, 1), gap="gap", message_columns=["seq"], level_columns=["count", "extra_lvl"],
              block_size=1024)
    whole = aura.write_book(None, t, **kw)
    w = aura.BookWriter(None, **kw)
    for i in range(0, t.num_rows, 3333):  # odd step splits messages across batches
        w.write(t.slice(i, 3333))
    streamed = w.finish()
    assert streamed == whole
    assert_tables_identical(aura.read_table(streamed), t)
    d = aura.read(streamed, depth=2)
    unk = np.asarray(d["book_unknown"])
    want = np.zeros(n_msgs, dtype=bool)
    want[0:100] = True
    want[17500:20000] = True
    want[n_msgs - 1] = True
    assert unk.tolist() == want.tolist()
    assert np.isnan(np.asarray(d["bid_px"])[unk]).all()


def test_gap_with_nullable_gap_column_and_empty_message():
    """Nulls in the gap column mean false; a gap on a message without levels still clears and sets unknown."""
    t = pa.table({
        "ts": pa.array([1, 1, 2, 3, 4, 4], pa.int64()),
        "side": pa.array([0, 1, None, 0, 0, 1], pa.int8()),
        "price": pa.array([100, 101, None, 99, 95, 105], pa.int64()),
        "qty": pa.array([5, 5, None, 2, 3, 3], pa.int64()),
        "is_snapshot": pa.array([True, True, False, False, True, True], pa.bool_()),
        "gap": pa.array([None, None, True, False, None, None], pa.bool_()),
        "count": pa.array([None, None, None, 4, None, 7], pa.int64()),
    })
    for stated in (True, False):
        kw = dict(ts="ts", side="side", price="price", qty="qty", snapshot="is_snapshot",
                  side_values=(0, 1), gap="gap")
        if stated:
            kw["message_columns"] = []
            kw["level_columns"] = ["count"]
        b = aura.write_book(None, t, **kw)
        assert_tables_identical(aura.read_table(b), t)
        d = aura.read(b, depth=2)
        assert np.asarray(d["book_unknown"]).tolist() == [False, True, True, False]
        assert np.isnan(np.asarray(d["bid_px"])[1:3]).all()
        assert (np.asarray(d["bid_px"])[3][0], np.asarray(d["ask_px"])[3][0]) == (95.0, 105.0)

