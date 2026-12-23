"""Grouped order-book input: messages + per-message bid/ask counts + levels (BookWriter.write_grouped and
write_book_grouped). Streams in bounded memory without repeating message columns per level row."""

from __future__ import annotations

import ctypes
import os
import subprocess
import sys

import numpy as np
import pyarrow as pa
import pytest

import aura
import capi
from conftest import assert_arrays_identical, assert_tables_identical


def make_grouped_book(
    nmsg: int,
    seed: int,
    *,
    snap_every: int = 50,
    max_per_side: int = 6,
    empty_every: int = 0,
    with_text: bool = True,
    with_null_lvls: bool = True,
    with_gap_at: tuple[int, ...] = (),
    feed_offset: int = 0,
    not_null: bool = False,
):
    """Build synthetic (messages, levels, bids, asks) and the equivalent flat table (when side is added)."""
    rng = np.random.default_rng(seed)
    gap_set = set(with_gap_at)
    m_ts, m_snap, m_seq, m_feed, m_gap = [], [], [], [], []
    bids, asks = [], []
    l_px, l_qty, l_orders, l_aux = [], [], [], []
    t = 1_700_000_000_000
    for m in range(nmsg):
        t += int(rng.integers(0, 3))
        is_snap = m % snap_every == 0
        is_gap = m in gap_set
        is_empty = empty_every > 0 and m > 0 and m % empty_every == 0
        m_ts.append(t)
        m_snap.append(is_snap)
        m_seq.append(m)
        m_feed.append(f"feed_{(m % 3) + feed_offset}")
        m_gap.append(is_gap)
        if is_empty:
            bids.append(0)
            asks.append(0)
            continue
        nb = 10 if is_snap else int(rng.integers(0, max_per_side + 1))
        na = 10 if is_snap else int(rng.integers(0, max_per_side + 1))
        if nb == 0 and na == 0 and empty_every == 0:
            nb = 1
        bids.append(nb)
        asks.append(na)
        for sign, base, cnt in ((-1, 100.0, nb), (1, 100.5, na)):
            for k in range(cnt):
                l_px.append(round(base + sign * 0.01 * int(rng.integers(0, 40)), 2))
                q = int(rng.integers(0, 50))
                l_qty.append(0 if (q < 5 and not is_snap) else q + 1)
                if with_null_lvls:
                    l_orders.append(None if (m + k) % 4 == 0 else int(rng.integers(1, 9)))
                    l_aux.append(None)
                else:
                    l_orders.append(int(rng.integers(1, 9)))
                    l_aux.append(k)

    m_fields = [
        pa.field("ts", pa.timestamp("ms"), nullable=not not_null),
        pa.field("is_snapshot", pa.bool_(), nullable=not not_null),
        pa.field("seq", pa.int64(), nullable=not not_null),
    ]
    m_cols: dict[str, pa.Array] = {
        "ts": pa.array(m_ts, pa.timestamp("ms")),
        "is_snapshot": pa.array(m_snap, pa.bool_()),
        "seq": pa.array(m_seq, pa.int64()),
    }
    if with_text:
        m_fields.append(pa.field("feed", pa.string(), nullable=not not_null))
        m_cols["feed"] = pa.array(m_feed, pa.string())
    if with_gap_at:
        m_fields.append(pa.field("gap", pa.bool_(), nullable=True))
        m_cols["gap"] = pa.array(m_gap, pa.bool_())

    l_fields = [
        pa.field("price", pa.float64(), nullable=not not_null),
        pa.field("qty", pa.int64(), nullable=not not_null),
        pa.field("orders", pa.int64(), nullable=True),
        pa.field("aux_qty", pa.int64(), nullable=True),
    ]
    l_cols = {
        "price": pa.array(l_px, pa.float64()),
        "qty": pa.array(l_qty, pa.int64()),
        "orders": pa.array(l_orders, pa.int64()),
        "aux_qty": pa.array(l_aux, pa.int64()),
    }
    msgs = pa.table(m_cols, schema=pa.schema(m_fields))
    lvls = pa.table(l_cols, schema=pa.schema(l_fields))
    return msgs, lvls, np.array(bids, dtype=np.int64), np.array(asks, dtype=np.int64)


def grouped_to_flat(
    msgs: pa.Table, lvls: pa.Table, bids: np.ndarray, asks: np.ndarray, *, side_values=("bid", "ask")
) -> pa.Table:
    """Reference expansion of grouped book data into a flat table (including null-level rows for empty messages)."""
    bval, aval = side_values
    out_m = {name: [] for name in msgs.column_names}
    out_side = []
    out_l = {name: [] for name in lvls.column_names}
    m_py = {name: msgs[name].to_pylist() for name in msgs.column_names}
    l_py = {name: lvls[name].to_pylist() for name in lvls.column_names}
    pos = 0
    for m in range(len(bids)):
        nb, na = int(bids[m]), int(asks[m])
        if nb == 0 and na == 0:
            for name in msgs.column_names:
                out_m[name].append(m_py[name][m])
            out_side.append(None)
            for name in lvls.column_names:
                out_l[name].append(None)
            continue
        for val, cnt in ((bval, nb), (aval, na)):
            for _ in range(cnt):
                for name in msgs.column_names:
                    out_m[name].append(m_py[name][m])
                out_side.append(val)
                for name in lvls.column_names:
                    out_l[name].append(l_py[name][pos])
                pos += 1
    assert pos == lvls.num_rows
    if isinstance(bval, bool):
        st = pa.bool_()
    elif isinstance(bval, int):
        st = pa.int64()
    elif isinstance(bval, bytes):
        st = pa.binary()
    else:
        st = pa.string()
    fields = list(msgs.schema) + [pa.field("side", st)] + list(lvls.schema)
    arrays = (
        [pa.array(out_m[n], msgs.schema.field(n).type) for n in msgs.column_names]
        + [pa.array(out_side, st)]
        + [pa.array(out_l[n], lvls.schema.field(n).type) for n in lvls.column_names]
    )
    return pa.Table.from_arrays(arrays, schema=pa.schema(fields))


def stream_grouped(
    msgs: pa.Table, lvls: pa.Table, bids: np.ndarray, asks: np.ndarray, cuts: list[int], **kw
) -> bytes:
    w = aura.BookWriter(None, **kw)
    prev_m = 0
    prev_l = 0
    for c in list(cuts) + [len(bids)]:
        nb = bids[prev_m:c]
        na = asks[prev_m:c]
        nl = int(nb.sum() + na.sum())
        w.write_grouped(msgs.slice(prev_m, c - prev_m), lvls.slice(prev_l, nl), nb, na)
        prev_m = c
        prev_l += nl
    return w.finish()


def assert_grouped_reads_exact(raw: bytes, msgs: pa.Table, lvls: pa.Table, bids: np.ndarray, asks: np.ndarray):
    got = aura.read(raw)
    assert np.array_equal(got["_bids_count"], bids)
    assert np.array_equal(got["_asks_count"], asks)
    for name in msgs.column_names:
        assert_tables_identical(aura.read_table(raw, columns=[name]), msgs.select([name]))
    for name in lvls.column_names:
        assert_tables_identical(aura.read_table(raw, columns=[name]), lvls.select([name]))
    # Scan concatenation matches full read
    scan_m = {name: [] for name in msgs.column_names}
    scan_l = {name: [] for name in lvls.column_names}
    sb, sa = [], []
    for blk in aura.scan(raw, as_arrow=True):
        sb.append(blk["_bids_count"].to_numpy())
        sa.append(blk["_asks_count"].to_numpy())
        for name in msgs.column_names:
            scan_m[name].append(blk[name])
        for name in lvls.column_names:
            scan_l[name].append(blk[name])
    if len(bids):
        assert np.array_equal(np.concatenate(sb), bids)
        assert np.array_equal(np.concatenate(sa), asks)
        for name in msgs.column_names:
            assert_tables_identical(pa.table({name: pa.chunked_array(scan_m[name]).combine_chunks()}), msgs.select([name]))
        for name in lvls.column_names:
            assert_tables_identical(pa.table({name: pa.chunked_array(scan_l[name]).combine_chunks()}), lvls.select([name]))


def test_grouped_roundtrip_batch_invariance_and_depth_parity():
    msgs, lvls, bids, asks = make_grouped_book(12_000, 1, max_per_side=6)
    assert lvls.num_rows > 70_000  # crosses 65,536 planning sample
    kw = dict(ts="ts", price="price", qty="qty", snapshot="is_snapshot", block_size=512)
    one = aura.write_book_grouped(None, msgs, lvls, bids, asks, **kw)
    info = aura.info(one)
    assert info["order_book"] and info["book_layout"] == "nested"
    assert info["messages"] == len(bids) and info["levels"] == lvls.num_rows
    assert_grouped_reads_exact(one, msgs, lvls, bids, asks)

    # Arbitrary batch splits, including 1-message batches, non-zero Arrow slice offsets, and empty batches
    rng = np.random.default_rng(7)
    for _ in range(4):
        cuts = sorted(set(rng.integers(0, len(bids), size=int(rng.integers(2, 40))).tolist()))
        assert stream_grouped(msgs, lvls, bids, asks, cuts, **kw) == one
    assert stream_grouped(msgs, lvls, bids, asks, list(range(1, 80)) + [80, 80, 5000, 5000], **kw) == one

    # Unstated roles resolved by name on the right axis give the same book values & depth
    auto = aura.write_book_grouped(None, msgs, lvls, bids, asks, block_size=512)
    assert_grouped_reads_exact(auto, msgs, lvls, bids, asks)

    # Compare depth and replay against flat write_book on the exact same book events
    flat = grouped_to_flat(msgs, lvls, bids, asks)
    flat_bytes = aura.write_book(
        None,
        flat,
        ts="ts",
        side="side",
        price="price",
        qty="qty",
        snapshot="is_snapshot",
        message_columns=["seq", "feed"],
        level_columns=["orders", "aux_qty"],
        block_size=512,
    )
    d_grp = aura.read(one, depth=6)
    d_flt = aura.read(flat_bytes, depth=6)
    assert set(d_grp) == set(d_flt)
    for k in d_grp:
        assert_arrays_identical(np.asarray(d_grp[k]), np.asarray(d_flt[k]), k)
    r_grp = aura.read(one, replay=True)
    r_flt = aura.read(flat_bytes, replay=True)
    assert np.array_equal(r_grp["group_rows"], r_flt["group_rows"])


@pytest.mark.parametrize(
    "side_values",
    [("bid", "ask"), (0, 1), (True, False), (b"B", b"A")],
    ids=["str", "int", "bool", "bytes"],
)
def test_grouped_with_derived_side_matches_flat_table_and_empty_rows(side_values):
    msgs, lvls, bids, asks = make_grouped_book(400, 2, snap_every=40, empty_every=17)
    flat = grouped_to_flat(msgs, lvls, bids, asks, side_values=side_values)
    b = aura.write_book_grouped(
        None,
        msgs,
        lvls,
        bids,
        asks,
        ts="ts",
        price="price",
        qty="qty",
        snapshot="is_snapshot",
        side="side",
        side_values=side_values,
        block_size=64,
    )
    assert b[4] == 12  # AURA_BOOK_EMPTY_ROWS set for derived side with empty messages
    info = aura.info(b)
    assert info["order_book"] and info["book_layout"] == "flat"
    assert_tables_identical(aura.read_table(b), flat)
    # Streaming across batches with derived side is byte-identical
    assert (
        stream_grouped(
            msgs,
            lvls,
            bids,
            asks,
            [1, 17, 18, 100, 250],
            ts="ts",
            price="price",
            qty="qty",
            snapshot="is_snapshot",
            side="side",
            side_values=side_values,
            block_size=64,
        )
        == b
    )


def test_grouped_empty_messages_zero_message_columns_and_empty_book():
    # Heartbeats + empty snapshot clearing the book (without derived side: stays Format 1.0 version 11)
    msgs = pa.table({"ts": [1, 2, 3, 4, 5], "is_snapshot": [True, False, True, False, False]})
    lvls = pa.table({"price": [99.5, 100.5, 98.0], "qty": [5, 4, 3]})
    bids = np.array([1, 0, 0, 0, 1], dtype=np.int64)
    asks = np.array([1, 0, 0, 0, 0], dtype=np.int64)
    b = aura.write_book_grouped(None, msgs, lvls, bids, asks, ts="ts", price="price", qty="qty", snapshot="is_snapshot")
    assert b[4] == 11
    assert_grouped_reads_exact(b, msgs, lvls, bids, asks)
    d = aura.read(b, depth=2)
    assert d["bid_px"][0, 0] == 99.5
    assert d["bid_px"][1, 0] == 99.5  # empty delta leaves book intact
    assert np.isnan(d["bid_px"][2]).all() and np.isnan(d["ask_px"][2]).all()  # empty snapshot clears book
    assert d["bid_px"][4, 0] == 98.0

    # Empty book (0 messages, 0 levels)
    e_msgs = msgs.slice(0, 0)
    e_lvls = lvls.slice(0, 0)
    eb = aura.write_book_grouped(
        None, e_msgs, e_lvls, np.zeros(0, np.int64), np.zeros(0, np.int64),
        ts="ts", price="price", qty="qty", snapshot="is_snapshot",
    )
    assert len(aura.read(eb)["ts"]) == 0
    assert aura.read(eb, depth=2)["bid_px"].shape == (0, 2)

    # Zero message columns (ts=False, snapshot=False)
    z_lvls = {"price": np.array([100, 101, 99], np.int64), "qty": np.array([5, 6, 7], np.int64)}
    zb = aura.write_book_grouped(
        None, {}, z_lvls, [1, 1], [1, 0], ts=False, snapshot=False, price="price", qty="qty"
    )
    got = aura.read(zb)
    assert got["price"].tolist() == [100, 101, 99]
    assert got["_bids_count"].tolist() == [1, 1] and got["_asks_count"].tolist() == [1, 0]
    assert aura.read(zb, depth=1)["bid_px"].tolist() == [[100.0], [100.0]]


def test_grouped_gap_with_nullable_and_all_null_levels():
    # Covers > 65,536 levels, gap at start/middle/end, all-null and partly-null level columns, empty messages
    nmsg = 12_000
    gap_at = (0, 4_500, nmsg - 1)
    msgs, lvls, bids, asks = make_grouped_book(
        nmsg, 5, snap_every=2_000, max_per_side=6, empty_every=333, with_gap_at=gap_at
    )
    assert lvls.num_rows > 65_536
    kw = dict(ts="ts", price="price", qty="qty", snapshot="is_snapshot", gap="gap", block_size=256)
    one = aura.write_book_grouped(None, msgs, lvls, bids, asks, **kw)
    assert one[4] == 12
    assert_grouped_reads_exact(one, msgs, lvls, bids, asks)
    streamed = stream_grouped(msgs, lvls, bids, asks, [1, 100, 4499, 4500, 4501, 9000], **kw)
    assert streamed == one
    d = aura.read(one, depth=2)
    unk = np.asarray(d["book_unknown"])
    want = np.zeros(nmsg, dtype=bool)
    # m=0 is both gap and snapshot -> snapshot wins (not unknown); m=4500..5999 unknown; m=nmsg-1 unknown
    want[4500:6000] = True
    want[nmsg - 1] = True
    assert unk.tolist() == want.tolist()
    assert np.isnan(np.asarray(d["bid_px"])[unk]).all()
    assert aura.read(one, replay=True)["unknown"].tolist() == [int(x) for x in want]

    # Also with derived side= (flat layout): gap + all-null level col + empty messages
    flat_b = aura.write_book_grouped(None, msgs, lvls, bids, asks, side="side", side_values=(0, 1), **kw)
    assert_tables_identical(aura.read_table(flat_b), grouped_to_flat(msgs, lvls, bids, asks, side_values=(0, 1)))


def test_grouped_snapshot_run_split_across_batches():
    # Two consecutive snapshot messages sharing ts=2: only the first clears, even when split between batches
    msgs = pa.table({"ts": [1, 2, 2, 3], "is_snapshot": [True, True, True, False], "seq": [1, 2, 3, 4]})
    lvls = pa.table({"price": [9.0, 11.0, 8.0, 12.0, 7.0, 13.0, 8.0], "qty": [1, 1, 2, 2, 3, 3, 0]})
    bids = np.array([1, 1, 1, 1], dtype=np.int64)
    asks = np.array([1, 1, 1, 0], dtype=np.int64)
    kw = dict(ts="ts", price="price", qty="qty", snapshot="is_snapshot")
    whole = aura.write_book_grouped(None, msgs, lvls, bids, asks, **kw)
    for cut in range(1, len(bids)):
        assert stream_grouped(msgs, lvls, bids, asks, [cut], **kw) == whole
    d = aura.read(whole, depth=3)
    assert list(np.asarray(d["bid_px"])[2][:2]) == [8.0, 7.0]
    assert list(np.asarray(d["ask_px"])[2][:2]) == [12.0, 13.0]


def test_grouped_saved_plan_nested_flat_and_join(tmp_path):
    msgs1, lvls1, b1, a1 = make_grouped_book(4_000, 11, snap_every=200, feed_offset=0)
    msgs2, lvls2, b2, a2 = make_grouped_book(12_000, 12, snap_every=200, feed_offset=2)
    assert lvls2.num_rows > 65_536

    # 1. Nested book saved plan: export from day 1, stream day 2 with plan=, verify disk flush + join
    p1 = tmp_path / "g1.aura"
    aura.write_book_grouped(p1, msgs1, lvls1, b1, a1, ts="ts", price="price", qty="qty", snapshot="is_snapshot", block_size=256)
    gplan = aura.plan(p1)

    p2 = tmp_path / "g2.aura"
    tmp_sizes = []
    with aura.BookWriter(p2, plan=gplan) as w:
        prev_m = prev_l = 0
        for end_m in range(1500, len(b2) + 1500, 1500):
            c = min(end_m, len(b2))
            nb, na = b2[prev_m:c], a2[prev_m:c]
            nl = int(nb.sum() + na.sum())
            # Deliberately reorder columns on later batches to test name matching
            m_batch = msgs2.slice(prev_m, c - prev_m).select(list(reversed(msgs2.column_names)))
            l_batch = lvls2.slice(prev_l, nl).select(list(reversed(lvls2.column_names)))
            w.write_grouped(m_batch, l_batch, nb, na)
            prev_m, prev_l = c, prev_l + nl
            tmps = [p.stat().st_size for p in tmp_path.iterdir() if ".aura-tmp-" in p.name]
            if tmps:
                tmp_sizes.append(max(tmps))
    assert tmp_sizes and max(tmp_sizes) > 0, "expected streamed grouped blocks flushed before finish()"
    assert p2.read_bytes() == aura.write_book_grouped(None, msgs2, lvls2, b2, a2, plan=gplan)
    assert_grouped_reads_exact(p2.read_bytes(), msgs2, lvls2, b2, a2)

    joined = tmp_path / "joined_grouped.aura"
    aura.join(joined, [p1, p2])
    assert_grouped_reads_exact(
        joined.read_bytes(),
        pa.concat_tables([msgs1, msgs2]),
        pa.concat_tables([lvls1, lvls2]),
        np.concatenate([b1, b2]),
        np.concatenate([a1, a2]),
    )

    # 2. Flat book saved plan applied to grouped input -> flat-compatible file joinable with flat day 1!
    flat1 = grouped_to_flat(msgs1, lvls1, b1, a1, side_values=(0, 1))
    fp1 = tmp_path / "flat1.aura"
    aura.write_book(
        fp1,
        flat1,
        ts="ts",
        side="side",
        side_values=(0, 1),
        price="price",
        qty="qty",
        snapshot="is_snapshot",
        message_columns=["seq", "feed"],
        level_columns=["orders", "aux_qty"],
        block_size=256,
    )
    fplan = aura.plan(fp1)
    fp2 = tmp_path / "grouped_as_flat2.aura"
    aura.write_book_grouped(fp2, msgs2, lvls2, b2, a2, plan=fplan)
    assert aura.info(fp2)["book_layout"] == "flat"
    flat2 = grouped_to_flat(msgs2, lvls2, b2, a2, side_values=(0, 1))
    assert_tables_identical(aura.read_table(fp2), flat2)

    joined_flat = tmp_path / "joined_flat.aura"
    aura.join(joined_flat, [fp1, fp2])
    assert_tables_identical(aura.read_table(joined_flat), pa.concat_tables([flat1, flat2]))


def test_grouped_key_stats_not_null_and_repair(tmp_path):
    msgs, lvls, bids, asks = make_grouped_book(2_000, 15, snap_every=200, not_null=True)
    # Sort messages by feed to test block pruning on key="feed"
    order = np.argsort(msgs["feed"].to_numpy(zero_copy_only=False), kind="stable")
    # Build sorted grouped book cleanly
    m_sorted = msgs.take(pa.array(order))
    b_sorted = bids[order]
    a_sorted = asks[order]
    starts = np.concatenate([[0], np.cumsum(bids + asks)])
    lvl_idx = np.concatenate([np.arange(starts[i], starts[i + 1]) for i in order])
    l_sorted = lvls.take(pa.array(lvl_idx))

    kp = tmp_path / "keyed.aura"
    aura.write_book_grouped(
        kp,
        m_sorted,
        l_sorted,
        b_sorted,
        a_sorted,
        ts="ts",
        price="price",
        qty="qty",
        snapshot="is_snapshot",
        key="feed",
        block_size=128,
    )
    info = aura.info(kp)
    assert info["key_columns"] == ["feed"]
    # not_null preserved on message and level columns
    m_back = aura.read_table(kp, columns=["ts", "seq", "feed"])
    for nm in ("ts", "seq", "feed"):
        assert not m_back.schema.field(nm).nullable
    l_back = aura.read_table(kp, columns=["price", "qty"])
    for nm in ("price", "qty"):
        assert not l_back.schema.field(nm).nullable
    # Filter on key column returns exact messages + their levels
    one_feed = aura.read(kp, where={"feed": "feed_1"})
    mask = m_sorted["feed"].to_numpy(zero_copy_only=False) == "feed_1"
    assert np.array_equal(one_feed["seq"], m_sorted["seq"].to_numpy()[mask])

    # Killed grouped BookWriter with text column recovers via dictionary journal
    out_path = tmp_path / "killed.aura"
    script = f"""
import os, numpy as np, pyarrow as pa, aura
n = 2000
msgs = pa.table({{
    "ts": pa.array(np.arange(n, dtype=np.int64) * 10),
    "is_snapshot": pa.array([i % 50 == 0 for i in range(n)]),
    "feed": pa.array([f"src_{{i % 7}}" for i in range(n)]),
}})
lvls = pa.table({{
    "price": pa.array(np.tile([99.0, 101.0], n)),
    "qty": pa.array(np.full(2 * n, 5, dtype=np.int64)),
}})
b = np.ones(n, dtype=np.int64)
a = np.ones(n, dtype=np.int64)
w = aura.BookWriter({str(out_path)!r}, ts="ts", price="price", qty="qty", snapshot="is_snapshot", block_size=64)
for k in range(40):
    w.write_grouped(msgs, lvls, b, a)
os._exit(0)  # killed: no finish
"""
    env = dict(os.environ)
    subprocess.run([sys.executable, "-c", script], env=env, check=True)
    tmps = [p for p in tmp_path.iterdir() if ".aura-tmp-" in p.name and not p.name.endswith(".dict")]
    assert len(tmps) == 1
    repaired = tmp_path / "repaired.aura"
    rep = aura.repair(tmps[0], repaired)
    assert rep["blocks_kept"] > 0 and rep["rows_kept"] > 0
    got = aura.read(repaired)
    assert len(got["feed"]) == rep["rows_kept"]
    assert set(got["feed"].tolist()).issubset({f"src_{i}" for i in range(7)})


def test_grouped_deep_book_streams_in_bounded_memory(tmp_path):
    """Deep book (~500 levels/message) flushes blocks incrementally without repeating message columns."""
    rng = np.random.default_rng(42)
    n_batches = 6
    m_per_batch = 50
    per_side = 250  # 500 levels/msg -> 25,000 levels/batch -> 150,000 levels total
    p = tmp_path / "deep.aura"
    all_ts, all_seq, all_px, all_qty = [], [], [], []
    tmp_sizes = []
    with aura.BookWriter(p, ts="ts", price="price", qty="qty", snapshot="is_snapshot", block_size=64) as w:
        for bi in range(n_batches):
            ts = np.arange(bi * m_per_batch, (bi + 1) * m_per_batch, dtype=np.int64) * 100
            seq = np.arange(bi * m_per_batch, (bi + 1) * m_per_batch, dtype=np.int64)
            snap = np.zeros(m_per_batch, dtype=bool)
            if bi == 0:
                snap[0] = True
            feed = [f"venue_{i % 2}" for i in range(m_per_batch)]
            nb = np.full(m_per_batch, per_side, dtype=np.int64)
            na = np.full(m_per_batch, per_side, dtype=np.int64)
            px_b = 100_000 - np.arange(per_side, dtype=np.int64)
            px_a = 100_001 + np.arange(per_side, dtype=np.int64)
            px = np.tile(np.concatenate([px_b, px_a]), m_per_batch)
            qty = rng.integers(1, 500, size=m_per_batch * 2 * per_side, dtype=np.int64)
            msgs = {"ts": ts, "is_snapshot": snap, "seq": seq, "feed": feed}
            lvls = {"price": px, "qty": qty, "order_count": pa.nulls(len(px), type=pa.int64())}
            w.write_grouped(msgs, lvls, nb, na)
            all_ts.append(ts)
            all_seq.append(seq)
            all_px.append(px)
            all_qty.append(qty)
            tmps = [x.stat().st_size for x in tmp_path.iterdir() if ".aura-tmp-" in x.name]
            if tmps:
                tmp_sizes.append(max(tmps))
    assert tmp_sizes and max(tmp_sizes) > 0
    got = aura.read(p)
    assert np.array_equal(got["ts"], np.concatenate(all_ts))
    assert np.array_equal(got["seq"], np.concatenate(all_seq))
    assert np.array_equal(got["price"], np.concatenate(all_px))
    assert np.array_equal(got["qty"], np.concatenate(all_qty))


def test_grouped_scale_and_validation_errors():
    msgs, lvls, bids, asks = make_grouped_book(12_000, 19, max_per_side=6)
    assert lvls.num_rows > 70_000
    # Finer float price past the planning sample is refused unless scale is stated
    finer_px = lvls["price"].to_numpy().copy()
    finer_px[-1] = 100.123
    finer_lvls = lvls.set_column(0, "price", pa.array(finer_px))
    kw = dict(ts="ts", price="price", qty="qty", snapshot="is_snapshot", block_size=256)
    with pytest.raises(aura.AuraTypeError, match="state the scale"):
        aura.write_book_grouped(None, msgs, finer_lvls, bids, asks, **kw)
    ok = aura.write_book_grouped(None, msgs, finer_lvls, bids, asks, relations={"price": ("scale", 3)}, **kw)
    assert_grouped_reads_exact(ok, msgs, finer_lvls, bids, asks)

    sm_m = {"ts": [1, 2], "is_snapshot": [True, False]}
    sm_l = {"price": [99.0, 101.0], "qty": [5, 6]}
    # Count validation errors
    with pytest.raises(ValueError, match="bids has 2 counts, asks has 1"):
        aura.write_book_grouped(None, sm_m, sm_l, [1, 0], [1], ts="ts", price="price", qty="qty")
    with pytest.raises(ValueError, match="messages has 2 rows"):
        aura.write_book_grouped(None, sm_m, sm_l, [1], [1], ts="ts", price="price", qty="qty")
    with pytest.raises(ValueError, match="negative level count"):
        aura.write_book_grouped(None, sm_m, sm_l, [-1, 2], [1, 0], ts="ts", price="price", qty="qty")
    with pytest.raises(ValueError, match="add up to 3 levels, but levels has 2"):
        aura.write_book_grouped(None, sm_m, sm_l, [1, 1], [1, 0], ts="ts", price="price", qty="qty")
    with pytest.raises(ValueError, match="must not contain nulls"):
        aura.write_book_grouped(None, sm_m, sm_l, pa.array([1, None], pa.int64()), [1, 0], ts="ts", price="price", qty="qty")
    with pytest.raises(TypeError, match="whole numbers"):
        aura.write_book_grouped(None, sm_m, sm_l, [1.0, 0.0], [1, 0], ts="ts", price="price", qty="qty")
    with pytest.raises(TypeError, match="whole numbers"):
        aura.write_book_grouped(None, sm_m, sm_l, [True, False], [True, False], ts="ts", price="price", qty="qty")
    with pytest.raises(ValueError, match="1-dimensional"):
        aura.write_book_grouped(None, sm_m, sm_l, np.zeros((2, 1), np.int64), [1, 0], ts="ts", price="price", qty="qty")

    # Schema and value errors
    with pytest.raises(aura.AuraTypeError, match="duplicate column name"):
        aura.write_book_grouped(None, {"ts": [1], "price": [1]}, sm_l, [1], [1], ts="ts", price="price", qty="qty")
    with pytest.raises(aura.AuraTypeError, match="at least price and quantity"):
        aura.write_book_grouped(None, sm_m, {"price": [99.0, 101.0]}, [1, 0], [1, 0], ts="ts", price="price")
    with pytest.raises(ValueError, match="must not appear in messages or levels"):
        aura.write_book_grouped(None, sm_m, {**sm_l, "side": ["bid", "ask"]}, [1, 0], [1, 0],
                                ts="ts", side="side", price="price", qty="qty")
    with pytest.raises(ValueError, match="must be a level column"):
        aura.write_book_grouped(None, {"ts": [1, 2], "p": [1, 2]}, sm_l, [1, 0], [1, 0], ts="ts", price="p", qty="qty")
    with pytest.raises(ValueError, match="must be a message column"):
        aura.write_book_grouped(None, sm_m, {**sm_l, "k": [1, 2]}, [1, 0], [1, 0], ts="ts", price="price", qty="qty", key="k")
    with pytest.raises(aura.AuraTypeError, match="negative"):
        aura.write_book_grouped(None, sm_m, {"price": [99.0, 101.0], "qty": [5, -1]}, [1, 0], [1, 0],
                                ts="ts", price="price", qty="qty")
    with pytest.raises(aura.AuraTypeError, match="-0.0"):
        aura.write_book_grouped(None, sm_m, {"price": [-0.0, 101.0], "qty": [5, 1]}, [1, 0], [1, 0],
                                ts="ts", price="price", qty="qty")

    # Cannot mix flat write() and write_grouped() on the same BookWriter
    w1 = aura.BookWriter(None, ts="ts", price="price", qty="qty", snapshot="is_snapshot")
    w1.write_grouped(sm_m, sm_l, [1, 0], [1, 0])
    with pytest.raises(ValueError, match="cannot mix grouped and flat"):
        w1.write({"ts": [1], "side": ["bid"], "price": [99.0], "qty": [1], "is_snapshot": [False]})
    w1.close()

    w2 = aura.BookWriter(None, ts="ts", side="side", price="price", qty="qty", snapshot="is_snapshot")
    w2.write({"ts": [1], "side": ["bid"], "price": [99.0], "qty": [1], "is_snapshot": [True]})
    with pytest.raises(ValueError, match="cannot mix flat and grouped"):
        w2.write_grouped(sm_m, sm_l, [1, 0], [1, 0])
    w2.close()

    # Later batch schema mismatch is refused cleanly
    w3 = aura.BookWriter(None, ts="ts", price="price", qty="qty", snapshot="is_snapshot")
    w3.write_grouped(sm_m, sm_l, [1, 0], [1, 0])
    with pytest.raises(aura.AuraTypeError, match="same level columns"):
        w3.write_grouped(sm_m, {"price": [99.0, 101.0], "size": [5, 6]}, [1, 0], [1, 0])
    w3.close()


def test_grouped_error_row_counts_from_the_batch_start():
    # A bad value after the planning sample is reported at its level row in the batch, not in the rest after the sample
    n = 70_000  # 2 levels per message: the sample ends at level row 65,536
    msgs = {"ts": np.arange(n, dtype=np.int64)}
    px = np.tile([99.5, 100.5], n)
    px[2 * n - 3] = -0.0
    lvls = {"price": px, "qty": np.ones(2 * n, np.int64)}
    one = np.ones(n, np.int64)
    with pytest.raises(aura.AuraTypeError, match=f"-0.0 at row {2 * n - 3};"):
        aura.write_book_grouped(None, msgs, lvls, one, one, ts="ts", price="price", qty="qty", snapshot=False)


def write_plain(msgs: pa.Table, lvls: pa.Table, counts: list[np.ndarray], cuts: list[int], **options) -> bytes:
    """The grouped write without AURA_W_BOOK, which the Python package does not offer: parent rows `msgs` that own
    counts[g] child rows of `lvls` in one or two groups, in batches that end at the parent rows `cuts`"""
    from ctypes import POINTER, c_int64

    ends = np.cumsum(sum(counts))
    w = aura.Writer(None, **options)
    at = 0
    for c in cuts:
        keep: list = []
        l0, l1 = (int(ends[at - 1]) if at else 0), (int(ends[c - 1]) if c else 0)
        ms, ma, nm, _ = aura._pack_table_arrays(msgs.slice(at, c - at), keep)
        ls, la, nl, _ = aura._pack_table_arrays(lvls.slice(l0, l1 - l0), keep)
        gc = [np.ascontiguousarray(k[at:c], np.int64) for k in counts]
        ptr = [k.ctypes.data_as(POINTER(c_int64)) for k in gc] + [None]
        rc = w._lib.aura_writer_write_book_grouped(w._ptr, ms, ma, nm, c - at, ptr[0], ptr[1], ls, la, nl, l1 - l0)
        assert rc == 0, w._lib.aura_last_error()
        at = c
    w._started = True
    return w.finish()


@pytest.mark.parametrize("groups", [1, 2])
def test_grouped_rows_that_are_no_book(groups: int) -> None:
    """Without AURA_W_BOOK the grouped write is a plain table of parent and child rows: names and values that would
    make (or break) a book mean nothing, and the bytes do not depend on the batches."""
    n = 70_000
    counts = [np.arange(n, dtype=np.int64) % 3, np.arange(n, dtype=np.int64) % 2][:groups]
    nl = int(sum(counts).sum())
    msgs = pa.table({"seq": pa.array([None if i % 5 == 0 else i for i in range(n)], pa.int64()),
                     "event_time": np.arange(n) * 10})
    lvls = pa.table({"time": np.arange(nl) % 7, "price": np.arange(nl) % 11, "qty": np.arange(nl) % 5 - 1,
                     "word": pa.array([None if i % 4 == 0 else f"w{i % 9}" for i in range(nl)])})

    one = write_plain(msgs, lvls, counts, [n])
    assert one == write_plain(msgs, lvls, counts, [0, 1, 40_000, 40_001, n])
    got = aura.read(one, nested=True)
    for k, name in enumerate(["items"] if groups == 1 else ["bids", "asks"]):
        assert np.array_equal(got[f"_{name}_count"], counts[k])
    cols = {name: aura.read(one, columns=[name], nested=True, as_arrow=True).column(name).combine_chunks()
            for name in msgs.column_names + lvls.column_names}
    for t in (msgs, lvls):
        for name in t.column_names:
            assert cols[name].cast(t[name].type).equals(t[name].combine_chunks()), name
    assert aura.info(one)["time_column"] == "event_time"
    with pytest.raises(aura.AuraError, match="order-book"):
        aura.read(one, depth=1)


def _block_counts(n: int) -> dict[str, np.ndarray]:
    """Child rows per parent row, for blocks of 16 parents: blocks without any after, before and between others"""
    some = np.arange(n) % 4
    k = np.arange(n) // 16
    return {"last": np.where(k < k[-1], some, 0), "first": np.where(k > 0, some, 0), "middle": np.where(k % 2, some, 0),
            "none": np.zeros(n, np.int64)}


@pytest.mark.parametrize("where", ["last", "first", "middle", "none"])
@pytest.mark.parametrize("nullable", [False, True])
def test_every_predictor_in_a_block_without_child_rows(where: str, nullable: bool) -> None:
    """A FOLLOW column crashed the writer in a block where its axis has no rows, and the reader then used a form it
    had never read. Every predictor on the child axis, read whole, column by column and on several threads."""
    from aura import _core as C

    n = 128
    counts = _block_counts(n)[where].astype(np.int64)
    c = int(counts.sum())
    rng = np.random.default_rng(7)
    walk = 1000 + np.cumsum(rng.integers(-1, 2, c))
    move = np.diff(walk, prepend=1000)
    side = np.zeros(c, np.int64)
    for i in range(1, c):
        side[i] = 1 if move[i] > 0 else 0 if move[i] < 0 else side[i - 1]
    F = C.AURA_OP_FOLLOW
    kinds: list[tuple[str, np.ndarray, int, list[int], int]] = [
        ("walk", walk, C.AURA_OP_RAW, [], C.AURA_CTX_NONE),
        ("other", walk * 3 + rng.integers(0, 3, c), C.AURA_OP_STEP, [], C.AURA_CTX_NONE),
        ("grid", np.arange(c) * 5, C.AURA_OP_GRID, [], C.AURA_CTX_NONE),
        ("signed", walk + 1, C.AURA_OP_SIGNED_STEP, [0], C.AURA_CTX_NONE),
        ("diff", walk + 2, C.AURA_OP_DIFF, [0], C.AURA_CTX_NONE),
        ("diff_prev", walk + 3, C.AURA_OP_DIFF_PREV, [0], C.AURA_CTX_NONE),
        ("hi", walk * 4, C.AURA_OP_CLAMP_HI, [0, 1], C.AURA_CTX_NONE),
        ("lo", walk - 4, C.AURA_OP_CLAMP_LO, [0, 1], C.AURA_CTX_NONE),
        ("product", walk * walk, C.AURA_OP_PRODUCT, [0, 1], C.AURA_CTX_NONE),
        ("key_step", walk % 7, C.AURA_OP_KEY_STEP, [0], C.AURA_CTX_NONE),
        ("key_state", walk % 5, C.AURA_OP_KEY_STATE, [0], C.AURA_CTX_NONE),
        ("delta", walk + 9, C.AURA_OP_DELTA_DIFF, [0], C.AURA_CTX_NONE),
        ("changes", side, F, [], C.AURA_CTX_NONE),
        ("follows", side, F, [0], C.AURA_CTX_NONE),
        ("in_context", side, F, [0], C.AURA_CTX_ZERO2),
    ]
    columns = [{"name": "seq", "kind": C.AURA_KIND_INT64, "op": C.AURA_OP_STEP}]
    data = [(np.arange(n, dtype=np.int64), None, False)]
    for name, v, op, refs, cm in kinds:
        columns.append({"name": name, "kind": C.AURA_KIND_INT64, "axis": 1, "op": op, "cm": cm,
                        "flags": C.AURA_COL_NULLABLE if nullable else 0,
                        **dict(zip(("ra", "rb"), (r + 1 for r in refs)))})
        data.append((v.astype(np.int64), np.arange(c) % 9 == 4 if nullable else None, False))
    rc, blob, plan = capi.write(capi.schema(columns, num_groups=1, block_target=16), [(n, c, [counts], data)])
    assert rc == 0
    assert [p[0] for p in plan[1:]] == [k[2] for k in kinds]
    assert blob == capi.write(capi.schema(columns, num_groups=1, block_target=16), [(n, c, [counts], data)])[1]

    def check(cols: dict, names: list[str]) -> None:
        for name in names:
            i = [k[0] for k in kinds].index(name)
            got = cols[name]
            want = [None if nullable and r % 9 == 4 else int(x) for r, x in enumerate(kinds[i][1])]
            assert pa.array(got).to_pylist() == want if not isinstance(got, pa.Array) else got.to_pylist() == want, name

    names = [k[0] for k in kinds]
    for threads in (1, 3):
        t = aura.read(blob, nested=True, columns=names, as_arrow=True, threads=threads)
        check({k: t[k].combine_chunks() for k in names}, names)
        for name in names:
            t = aura.read(blob, nested=True, columns=[name], as_arrow=True, threads=threads)
            check({name: t[name].combine_chunks()}, [name])


def test_a_book_with_messages_without_levels_for_a_whole_block() -> None:
    """The same through write_book_grouped: a taker side beside the price, and a block of messages without levels"""
    n = 200
    counts = np.where(np.arange(n) < 100, 2, 0)
    c = int(counts.sum())
    price = 10_000 + np.cumsum(np.random.default_rng(1).choice([-1, 0, 0, 1], c))
    taker, last = [], "sell"
    for m in np.diff(price, prepend=10_000):
        last = "buy" if m > 0 else "sell" if m < 0 else last
        taker.append(last)
    lvls = {"price": price, "qty": np.arange(c) % 9, "taker": taker}
    blob = aura.write_book_grouped(None, {"ts": np.arange(n)}, lvls, counts, np.zeros(n, np.int64), ts="ts", price="price",
                                   qty="qty", snapshot=False, block_size=64)
    assert "follow" in aura.plan(blob)
    for threads in (1, 3):
        for cols in (["price", "qty", "taker"], ["taker"], ["price"]):
            got = aura.read(blob, nested=True, columns=cols, threads=threads)
            for name in cols:
                assert list(got[name]) == list(lvls[name])


def test_blocks_of_long_message_text_do_not_depend_on_the_batches():
    msgs, lvls, bids, asks = make_grouped_book(3000, 5, max_per_side=4)
    text = [None if i % 10 == 0 else f"{i}:" * (100 + i % 300) for i in range(len(msgs))]
    msgs = msgs.append_column("raw", pa.array(text))
    whole = aura.write_book_grouped(None, msgs, lvls, bids, asks)
    capi.L.aura_set_text_memory.argtypes = [ctypes.c_int64]
    capi.L.aura_set_text_memory(1 << 18)
    try:
        one = aura.write_book_grouped(None, msgs, lvls, bids, asks)
        for cuts in ([1, 2, 50, 51, 700, 2999], list(range(10, 3000, 10))):
            assert stream_grouped(msgs, lvls, bids, asks, cuts) == one
    finally:
        capi.L.aura_set_text_memory(0)
    assert aura.info(whole)["blocks"] == 1
    assert aura.info(one)["blocks"] > sum(len(t or "") for t in text) // (80 << 10)
    assert_grouped_reads_exact(one, msgs, lvls, bids, asks)
