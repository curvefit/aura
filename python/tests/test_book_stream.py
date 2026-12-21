"""A book whose every role is stated is written as its rows arrive (docs/SPEC.md 7.9): the same bytes however the
rows are split into batches, the same table and depth view as a book held until finish, and a bound on what a book
whose roles are found may hold."""

from __future__ import annotations

import ctypes

import numpy as np
import pyarrow as pa
import pytest

import aura
from aura import _core as C
from conftest import assert_tables_identical


def flat_book(nmsg: int, seed: int, *, snap_every: int = 50, tick: float = 0.01, dec: int = 2) -> pa.Table:
    """Messages of 1..5 bids and 0..5 asks (whole sides on a snapshot), a sequence number per message and an order
    count per level."""
    rng = np.random.default_rng(seed)
    ts, side, px, qty, snap, seq, orders = [], [], [], [], [], [], []
    t = 1_700_000_000_000
    for m in range(nmsg):
        t += int(rng.integers(0, 3))
        is_snap = m % snap_every == 0
        for s, n, base, sign in (("bid", 10 if is_snap else int(rng.integers(1, 6)), 100.0, -1),
                                 ("ask", 10 if is_snap else int(rng.integers(0, 6)), 100.5, 1)):
            for _ in range(n):
                ts.append(t)
                side.append(s)
                px.append(round(base + sign * tick * int(rng.integers(0, 40)), dec))
                q = int(rng.integers(0, 50))
                qty.append(0 if (q < 5 and not is_snap) else q + 1)
                snap.append(is_snap)
                seq.append(m)
                orders.append(int(rng.integers(1, 9)))
    return pa.table({"ts": pa.array(ts, pa.timestamp("ms")), "side": side, "price": px,
                     "qty": pa.array(qty, pa.int64()), "is_snapshot": snap, "seq": pa.array(seq, pa.int64()),
                     "orders": pa.array(orders, pa.int64())})


ROLES = dict(ts="ts", side="side", price="price", qty="qty", snapshot="is_snapshot", message_columns=["seq"],
             level_columns=["orders"])


def streamed(table: pa.Table, cuts: list[int], **kw) -> bytes:
    w = aura.BookWriter(None, **{**ROLES, **kw})
    prev = 0
    for c in list(cuts) + [table.num_rows]:
        w.write(table.slice(prev, c - prev))
        prev = c
    return w.finish()


def test_stream_roundtrip_and_any_split_gives_the_same_bytes():
    tab = flat_book(12000, 1)
    one = aura.write_book(None, tab, **ROLES, block_size=1024)
    assert_tables_identical(aura.read_table(one), tab)
    rng = np.random.default_rng(7)
    for _ in range(5):
        cuts = sorted(set(rng.integers(0, tab.num_rows, size=int(rng.integers(1, 60))).tolist()))
        assert streamed(tab, cuts, block_size=1024) == one
    # one row at a time over the first messages, then the rest: a message goes on across many batches
    assert streamed(tab, list(range(1, 300)), block_size=1024) == one


def test_stream_has_the_depth_view_of_a_book_held_until_finish():
    tab = flat_book(8000, 2)
    s = aura.write_book(None, tab, **ROLES, block_size=512)
    held = aura.write_book(None, tab, ts="ts", side="side", price="price", qty="qty", snapshot="is_snapshot",
                           message_columns=["seq"], block_size=512)  # "orders" is found: held until finish
    a, b = aura.read(s, depth=6), aura.read(held, depth=6)
    assert set(a) == set(b)
    for k in a:
        assert np.array_equal(np.asarray(a[k]), np.asarray(b[k]), equal_nan=True), k
    info = {c["name"]: c for c in aura.info(s)["columns"]}
    assert info["seq"]["level"] == "message" and info["orders"]["level"] == "level"


def test_snapshot_run_split_across_batches_clears_once():
    # two snapshot messages with one time (a snapshot sent in two parts) cut between batches: only the first clears
    rows = {"ts": [1, 1, 2, 2, 2, 2, 3], "side": ["bid", "ask", "bid", "ask", "bid", "ask", "bid"],
            "price": [9.0, 11.0, 8.0, 12.0, 7.0, 13.0, 8.0], "qty": [1, 1, 2, 2, 3, 3, 0],
            "is_snapshot": [True, True, True, True, True, True, False], "seq": [1, 1, 2, 2, 3, 3, 4],
            "orders": [1, 1, 1, 1, 1, 1, 1]}
    tab = pa.table(rows)
    whole = aura.write_book(None, tab, **ROLES)
    for cut in range(1, tab.num_rows):
        assert streamed(tab, [cut]) == whole
    d = aura.read(whole, depth=3)
    # after the second part (seq 3) the book holds both parts of the snapshot at time 2, not the one at time 1
    assert list(np.asarray(d["bid_px"])[2][:2]) == [8.0, 7.0]
    assert list(np.asarray(d["ask_px"])[2][:2]) == [12.0, 13.0]


def test_stream_scale_is_planned_on_the_first_rows():
    tab = flat_book(15000, 3)  # more rows than the plan's (65,536): the last one is not seen by the plan
    n = tab.num_rows
    assert n > 70000
    finer = tab.set_column(2, "price", pa.array(tab["price"].to_numpy()[:n - 1].tolist() + [100.123]))
    with pytest.raises(aura.AuraTypeError, match="state the scale"):
        aura.write_book(None, finer, **ROLES, block_size=256)
    # stated: every value is exact at 3 decimals, and the table reads back
    out = aura.write_book(None, finer, **ROLES, block_size=256, relations={"price": ("scale", 3)})
    assert_tables_identical(aura.read_table(out), finer)
    # a stated scale that drops decimals is refused
    with pytest.raises(aura.AuraTypeError, match="stated scale"):
        aura.write_book(None, finer, **ROLES, relations={"price": ("scale", 1)})


def test_stream_checks_every_batch():
    tab = flat_book(15000, 4)  # the bad row is beyond the plan's rows
    bad = tab.set_column(1, "side", pa.array(tab["side"].to_pylist()[:-1] + ["mid"]))
    with pytest.raises(aura.AuraTypeError, match="side column .side."):
        aura.write_book(None, bad, **ROLES)
    neg = tab.set_column(3, "qty", pa.array(tab["qty"].to_pylist()[:-1] + [-1]))
    with pytest.raises(aura.AuraTypeError, match="negative"):
        aura.write_book(None, neg, **ROLES)


def test_suggest_book_reports_the_stated_roles_of_a_book_that_streams():
    tab = flat_book(200, 5)
    s = aura.suggest_book(tab, **ROLES)
    assert s["message"] is None
    assert {k: v["column"] for k, v in s["roles"].items()} == {
        "time": "ts", "side": "side", "price": "price", "quantity": "qty", "snapshot": "is_snapshot"}
    assert all(v["evidence"] == "stated" for v in s["roles"].values())


def test_book_held_until_finish_is_bounded():
    # a book whose roles are found holds its rows: a batch that would pass 2^30 values is refused before any row of
    # it is read, with what to state instead
    tab = flat_book(50, 6)
    w = aura.Writer(None, _roles=[(C.ROLE_SIDE, "side", None)])
    w.write(tab)
    ncol = tab.num_columns
    arr = (C.AuraArrayInC * ncol)()
    buf = ctypes.create_string_buffer(64)
    for i in range(ncol):
        arr[i].values = ctypes.cast(buf, ctypes.c_void_p)
    rows = (1 << 30) // ncol
    rc = w._lib.aura_writer_write(w._ptr, arr, rows)
    msg = w._lib.aura_last_error().decode()
    w.close()
    assert rc != 0
    assert "level_columns" in msg and "message_columns" in msg and "2^30" in msg


def test_book_writer_streams_with_saved_plan(tmp_path):
    """BookWriter(plan=...) and write_book(..., plan=...) stream flat books in bounded memory without the 2^30 cap."""
    tab1 = flat_book(15000, 11, snap_every=200)
    feeds1 = pa.array([f"feed_{i % 3}" for i in range(tab1.num_rows)], pa.string())
    # Make feed constant per message (same seq => same feed)
    seq1 = tab1["seq"].to_numpy()
    feeds1 = pa.array([f"feed_{int(s) % 3}" for s in seq1], pa.string())
    tab1 = tab1.append_column("feed", feeds1)
    roles = {**ROLES, "message_columns": ["seq", "feed"]}

    base_path = tmp_path / "base.aura"
    aura.write_book(base_path, tab1, **roles, block_size=256)
    plan = aura.plan(base_path)

    tab2 = flat_book(15000, 12, snap_every=200)
    seq2 = tab2["seq"].to_numpy()
    feeds2 = pa.array([f"feed_{(int(s) % 3) + 2}" for s in seq2], pa.string())
    tab2 = tab2.append_column("feed", feeds2)

    # Single-call write_book(..., plan=plan) and Writer(..., plan=plan) match BookWriter(..., plan=plan)
    one = aura.write_book(None, tab2, plan=plan)
    assert aura.write_bytes(tab2, plan=plan) == one
    assert_tables_identical(aura.read_table(one), tab2)

    # Multi-batch streaming to disk flushes blocks before finish() and is byte-identical across arbitrary splits
    out_path = tmp_path / "streamed.aura"
    with aura.BookWriter(out_path, plan=plan) as w:
        step = 13_333  # deliberately cuts across messages
        tmp_sizes = []
        for lo in range(0, tab2.num_rows, step):
            w.write(tab2.slice(lo, min(step, tab2.num_rows - lo)))
            tmps = [p.stat().st_size for p in tmp_path.iterdir() if ".aura-tmp-" in p.name]
            if tmps:
                tmp_sizes.append(max(tmps))
        assert tmp_sizes and max(tmp_sizes) > 0, "expected streamed book blocks flushed to disk before finish()"
        # Also verify the 2^30 held-book cap does not apply when streaming with a saved plan
        specs = (C.AuraColumnSpecC * tab2.num_columns)()
        keep = []
        for i, f in enumerate(tab2.schema):
            b = f.name.encode("utf-8")
            keep.append(b)
            specs[i].name = b
            specs[i].type = aura._types._arrow_type_spec(f.name, f.type)
        huge_rows = (1 << 30) // tab2.num_columns + 1000
        assert w._lib.aura_writer_check_batch(w._ptr, specs, tab2.num_columns, huge_rows) == 0

    assert out_path.read_bytes() == one
    # Joined result across the two books with differing text dictionaries is exact
    joined = tmp_path / "joined.aura"
    aura.join(joined, [base_path, out_path])
    assert_tables_identical(aura.read_table(joined), pa.concat_tables([tab1, tab2]))

    # 0-row table with a saved book plan works
    empty = tab2.slice(0, 0)
    empty_bytes = aura.write_book(None, empty, plan=plan)
    assert aura.read_table(empty_bytes).num_rows == 0

    # Later batch with finer decimals than the saved plan's scale is refused
    finer = tab2.set_column(
        2, "price", pa.array(tab2["price"].to_numpy()[: tab2.num_rows - 1].tolist() + [100.123])
    )
    with pytest.raises(aura.AuraTypeError, match="saved plan"):
        with aura.BookWriter(None, plan=plan) as w:
            for lo in range(0, finer.num_rows, 20_000):
                w.write(finer.slice(lo, min(20_000, finer.num_rows - lo)))


def test_book_writer_saved_plan_with_secondary_state_and_later_nulls():
    """A saved book plan with a non-null secondary level column stays valid and exact when streamed batches add nulls."""
    tab1 = flat_book(4000, 21, snap_every=100)
    plan = aura.plan(aura.write_book(None, tab1, **ROLES, block_size=128))
    tab2 = flat_book(15000, 22, snap_every=200)
    # Introduce nulls only past the first 70,000 rows (after streaming plan has been finalized)
    orders = tab2["orders"].to_pylist()
    assert len(orders) > 70_000
    orders[-1] = None
    orders[-5] = None
    tab2 = tab2.set_column(6, "orders", pa.array(orders, pa.int64()))
    with aura.BookWriter(None, plan=plan) as w:
        for lo in range(0, tab2.num_rows, 25_000):
            w.write(tab2.slice(lo, min(25_000, tab2.num_rows - lo)))
        out = w.finish()
    assert_tables_identical(aura.read_table(out), tab2)


def test_saved_book_plan_gives_its_own_file_unless_held_whole_and_longer_than_the_sample():
    """docs/SPEC.md 5.5: a book's plan gives its own table's file byte for byte, except a book held whole (roles found)
    with more rows than the sample of 7.9: written with its plan it streams, takes NULLABLE as a streamed book does,
    and reads back the same in a file that is not byte for byte the plan's."""
    small, big = flat_book(2000, 31), flat_book(15000, 32)
    assert small.num_rows < 65536 < big.num_rows
    found = {k: v for k, v in ROLES.items() if k not in ("message_columns", "level_columns")}
    for tab, roles, same in ((small, ROLES, True), (small, found, True), (big, ROLES, True), (big, found, False)):
        f = aura.write_book(None, tab, **roles)
        again = aura.write_book(None, tab, plan=aura.plan(f))
        assert (again == f) is same
        assert_tables_identical(aura.read_table(again), tab)


def test_chunked_arrow_table_over_hold_cap_refused_before_copy():
    """A huge chunked Arrow table exceeding 2^30 values is refused before combine_chunks() copies it."""
    import time

    n_chunk = 100_000
    n_rep = 2_000  # 200M rows x 6 cols = 1.2e9 > 2^30 values, but ~5 MB actual Arrow buffers
    ts = pa.chunked_array([pa.array(np.arange(n_chunk, dtype=np.int64))] * n_rep)
    side = pa.chunked_array([pa.array(np.zeros(n_chunk, dtype=np.int8))] * n_rep)
    px = pa.chunked_array([pa.array(np.full(n_chunk, 100, dtype=np.int64))] * n_rep)
    qty = pa.chunked_array([pa.array(np.ones(n_chunk, dtype=np.int64))] * n_rep)
    snap = pa.chunked_array([pa.array(np.zeros(n_chunk, dtype=np.bool_))] * n_rep)
    seq = pa.chunked_array([pa.array(np.arange(n_chunk, dtype=np.int64))] * n_rep)

    big_tbl = pa.table({"ts": ts, "side": side, "price": px, "qty": qty, "is_snapshot": snap, "seq": seq})
    t0 = time.monotonic()
    with pytest.raises(ValueError, match="2\\^30"):
        aura.write_book(None, big_tbl)
    assert time.monotonic() - t0 < 5.0

    # Same for a dict of ChunkedArrays
    big_dict = {"ts": ts, "side": side, "price": px, "qty": qty, "is_snapshot": snap, "seq": seq}
    t0 = time.monotonic()
    with pytest.raises(ValueError, match="2\\^30"):
        aura.write_book(None, big_dict)
    assert time.monotonic() - t0 < 5.0

    # Multi-chunk table within bounds streams chunk-by-chunk and round-trips identically
    small = flat_book(400, 31)
    chunked = pa.concat_tables([small.slice(i, min(97, small.num_rows - i)) for i in range(0, small.num_rows, 97)])
    assert chunked.column(0).num_chunks > 1
    out = aura.write_book(None, chunked, **ROLES, block_size=64)
    assert_tables_identical(aura.read_table(out), small)
