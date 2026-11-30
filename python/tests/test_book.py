"""Order books: the flat update table must come back identical and depth views must match a replay."""

from __future__ import annotations

import math

import numpy as np
import pyarrow as pa
import pytest

import aura
import capi
from conftest import assert_arrays_identical, assert_tables_identical


def simulate(msgs: int, *, levels: int = 12, tick: float = 0.5, snap_every: int = 700, seed: int = 0,
             qty_decimals: int = 3):
    """Random L2 update stream plus the expected top-of-book after every message."""
    r = np.random.default_rng(seed)
    rows: list[tuple] = []
    bids: dict[float, float] = {}
    asks: dict[float, float] = {}
    expect = []
    t, mid = 1_700_000_000_000, 60_000.0
    for m in range(msgs):
        t += int(r.integers(1, 40))
        if m % snap_every == 0:
            bids.clear()
            asks.clear()
            mid += float(r.integers(-20, 21)) * tick
            for side, book, sign in ((0, bids, -1), (1, asks, 1)):
                for d in range(1, levels + 1):
                    q = round(int(r.integers(1, 5000)) / 10**qty_decimals, qty_decimals)
                    book[mid + sign * tick * d] = q
                    rows.append((t, True, side, mid + sign * tick * d, q, m))
        else:
            ups = []
            for _ in range(int(r.integers(1, 5))):
                side = int(r.integers(0, 2))
                p = mid + (-1 if side == 0 else 1) * tick * int(r.integers(1, levels + 4))
                q = 0.0 if r.random() < 0.3 else round(int(r.integers(1, 5000)) / 10**qty_decimals, qty_decimals)
                ups.append((side, p, q))
            ups.sort(key=lambda u: u[0])
            for side, p, q in ups:
                book = bids if side == 0 else asks
                if q == 0:
                    book.pop(p, None)
                else:
                    book[p] = q
                rows.append((t, False, side, p, q, m))
        expect.append((t, sorted(bids.items(), reverse=True), sorted(asks.items())))
    cols = list(zip(*rows))
    flat = {
        "ts": np.array(cols[0], dtype=np.int64), "is_snapshot": np.array(cols[1], dtype=bool),
        "side": np.array(cols[2], dtype=np.int8), "price": np.array(cols[3]), "qty": np.array(cols[4]),
        "seq": np.array(cols[5], dtype=np.int32),
    }
    return flat, expect


def check_depth(view: dict, expect: list, k: int, first: int = 0) -> None:
    assert len(view["ts"]) == len(expect) - first
    for i, (t, bids, asks) in enumerate(expect[first:]):
        assert view["ts"][i] == t
        for name, levels in (("bid", bids), ("ask", asks)):
            for j in range(k):
                px, qty = view[f"{name}_px"][i, j], view[f"{name}_qty"][i, j]
                if j < len(levels):
                    assert (px, qty) == levels[j], (i, name, j)
                else:
                    assert math.isnan(px) and qty == 0


@pytest.mark.parametrize("block_size", [64, 1000, 65_536])
def test_flat_table_roundtrip_and_depth(block_size: int) -> None:
    flat, expect = simulate(4000)
    b = aura.write_book(None, flat, block_size=block_size)
    got = aura.read(b)
    assert list(got) == list(flat)
    for k in flat:
        assert_arrays_identical(got[k], flat[k], k)
    for depth in (1, 5, 20):
        check_depth(aura.read(b, depth=depth), expect, depth)
    info = aura.info(b)
    assert info["order_book"] and info["rows"] == len(flat["ts"]) and info["messages"] == len(expect)


def test_depth_from_the_middle_of_the_file() -> None:
    flat, expect = simulate(6000, snap_every=2500)
    b = aura.write_book(None, flat, block_size=256)
    for first in (1, 255, 256, 257, 3333, 5999):
        view = aura.read(b, start=expect[first][0], depth=3)
        skip = first
        while skip > 0 and expect[skip - 1][0] == expect[first][0]:
            skip -= 1
        check_depth(view, expect, 3, skip)
    window = aura.read(b, start=expect[100][0], end=expect[200][0], depth=1)
    assert window["ts"][0] == expect[100][0] and window["ts"][-1] == expect[200][0]


@pytest.mark.parametrize("side_kind", ["int8", "words", "letters", "is_bid", "is_ask", "dictionary", "custom"])
def test_side_column_spellings(side_kind: str) -> None:
    flat, expect = simulate(1500, seed=3)
    ask = flat["side"] == 1
    kw = {}
    cols = {"ts": pa.array(flat["ts"], type=pa.timestamp("ms", tz="UTC")), "is_snapshot": flat["is_snapshot"]}
    name = "side"
    if side_kind == "int8":
        side = pa.array(flat["side"])
    elif side_kind == "words":
        side = pa.array(np.where(ask, "ask", "bid"))
    elif side_kind == "letters":
        side = pa.array(np.where(ask, "S", "B"))
    elif side_kind == "dictionary":
        side = pa.array(np.where(ask, "sell", "buy")).dictionary_encode()
    elif side_kind == "is_bid":
        name, side = "is_bid", pa.array(~ask)
    elif side_kind == "is_ask":
        name, side = "is_ask", pa.array(ask)
    else:
        side, kw = pa.array(np.where(ask, 2, 1).astype(np.int16)), {"side_values": (1, 2)}
    cols[name] = side
    cols["price"], cols["qty"] = flat["price"], flat["qty"]
    tbl = pa.table(cols)
    b = aura.write_book(None, tbl, **kw)
    assert_tables_identical(aura.read(b, as_arrow=True), tbl)
    view = aura.read(b, depth=2)
    assert view["ts"].dtype == np.dtype("datetime64[ms]")
    assert (view["bid_px"][-1, 0], view["bid_qty"][-1, 0]) == expect[-1][1][0]
    assert (view["ask_px"][-1, 0], view["ask_qty"][-1, 0]) == expect[-1][2][0]


def test_without_snapshot_column_and_with_extra_columns() -> None:
    flat, expect = simulate(2000, snap_every=10**9, seed=5)
    r = np.random.default_rng(1)
    n = len(flat["ts"])
    tbl = pa.table({
        "ts": flat["ts"], "side": pa.array(np.where(flat["side"] == 1, "ask", "bid")), "price": flat["price"],
        "amount": flat["qty"], "seq": flat["seq"], "venue": pa.array(r.choice(["X", "Y"], n)),
        "orders": pa.array(r.integers(0, 50, n).astype(np.int16), mask=r.random(n) < 0.1),
    })
    b = aura.write_book(None, tbl)
    assert_tables_identical(aura.read(b, as_arrow=True), tbl)
    assert_tables_identical(aura.read(b, columns=["venue", "side", "price"], as_arrow=True),
                            tbl.select(["venue", "side", "price"]))
    check_depth(aura.read(b, depth=4), expect, 4)
    lo, hi = expect[300][0], expect[900][0]
    m = (flat["ts"] >= lo) & (flat["ts"] <= hi)
    assert_tables_identical(aura.read(b, start=lo, end=hi, as_arrow=True), tbl.filter(pa.array(m)))


def test_messages_sharing_a_timestamp_keep_row_order() -> None:
    ts = np.array([10, 10, 10, 10, 10, 20, 20], dtype=np.int64)
    side = np.array([1, 0, 0, 1, 0, 1, 1], dtype=np.int8)  # ask before bid: three messages at ts=10
    price = np.array([101.0, 99.0, 98.5, 101.5, 99.5, 102.0, 101.0])
    qty = np.array([1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 0.0])
    flat = {"ts": ts, "side": side, "price": price, "qty": qty}
    b = aura.write_book(None, flat)
    got = aura.read(b)
    for k in flat:
        assert_arrays_identical(got[k], flat[k], k)
    top = aura.read(b, depth=1)
    assert top["bid_px"][-1, 0] == 99.5 and top["ask_px"][-1, 0] == 101.5


def test_empty_and_single_row_books() -> None:
    empty = {"ts": np.zeros(0, np.int64), "side": np.zeros(0, np.int8), "price": np.zeros(0), "qty": np.zeros(0)}
    b = aura.write_book(None, empty)
    assert all(len(v) == 0 for v in aura.read(b).values())
    assert len(aura.read(b, depth=3)["ts"]) == 0
    one = {"ts": np.array([5], np.int64), "side": np.array([0], np.int8), "price": np.array([1.5]), "qty": np.array([2.0])}
    b = aura.write_book(None, one)
    assert aura.read(b)["price"].tolist() == [1.5]
    top = aura.read(b, depth=2)
    assert top["bid_px"][0, 0] == 1.5 and math.isnan(top["ask_px"][0, 0]) and math.isnan(top["bid_px"][0, 1])


def test_book_errors() -> None:
    flat, _ = simulate(50)
    top = aura.read(aura.write_book(None, flat), depth=5)
    # nothing stated and no side column: a book call never stores a plain table; the error says what to state
    no_side = {k: v for k, v in flat.items() if k != "side"}
    with pytest.raises(ValueError, match="state side="):
        aura.write_book(None, no_side)
    assert aura.suggest_book(no_side)["message"].startswith("order book roles not found")
    # a side the names do not explain: the prices say which value is the bid (docs/SPEC.md 7.9)
    for side in (flat["side"] == 1, flat["side"] + 5):
        b = aura.write_book(None, {**flat, "side": side})
        assert aura.read(b)["side"].tolist() == side.tolist()
        got = aura.read(b, depth=5)
        assert all(np.array_equal(got[k], top[k], equal_nan=True) for k in top)
    with pytest.raises(aura.AuraTypeError, match="side_values"):
        aura.write_book(None, {**flat, "side": np.full(len(flat["side"]), 7)}, side="side")
    with pytest.raises(aura.AuraTypeError, match="quantities >= 0"):
        aura.write_book(None, {**flat, "qty": np.where(flat["qty"] > 0, -flat["qty"], 0.0)}, qty="qty")
    with pytest.raises(aura.AuraTypeError, match="exact decimal"):
        aura.write_book(None, {**flat, "price": flat["price"] * math.pi}, price="price")
    # Classic `ticks * 0.01` lands 1 ULP off `ticks / 100.0`: refused with a scale-specific hint (round it first)
    ticks_px = (np.arange(len(flat["price"]), dtype=np.float64) % 50 + 10_000) * 0.01
    with pytest.raises(aura.AuraTypeError, match=r"exact decimal.*np\.round\(\.\.\., 2\)"):
        aura.write_book(None, {**flat, "price": ticks_px}, price="price")
    b_round = aura.write_book(None, {**flat, "price": np.round(ticks_px, 2)})
    assert aura.read(b_round)["price"].tolist() == np.round(ticks_px, 2).tolist()
    b = aura.write_book(None, flat)
    for bad in (0, 65, -1):
        with pytest.raises(ValueError, match="between 1 and 64"):
            aura.read(b, depth=bad)


# ----------------------------------------------------------------------- nested (message / level) layout

def nested_book(msgs: list[tuple[int, bool, list[tuple[float, float]], list[tuple[float, float]]]], **kw) -> bytes:
    """Write messages given as (ts, is_snapshot, bids, asks) through the two-level API (allows empty messages)."""
    ts = np.array([m[0] for m in msgs], dtype=np.int64)
    snap = np.array([m[1] for m in msgs], dtype=bool)
    nb = np.array([len(m[2]) for m in msgs], dtype=np.int64)
    na = np.array([len(m[3]) for m in msgs], dtype=np.int64)
    levels = [lv for m in msgs for lv in (m[2] + m[3])]
    price = np.array([lv[0] for lv in levels], dtype=np.float64)
    qty = np.array([lv[1] for lv in levels], dtype=np.float64)
    child = {"price": price, "qty": qty, "oid": np.arange(len(levels), dtype=np.int64) * 3 + 7}
    return capi.nested_write({"ts": ts, "is_snapshot": snap}, [("bids", -1, nb), ("asks", 1, na)], child, book=(1, 0),
                             block_size=kw.get("block_size", 65536))


@pytest.mark.parametrize("block_size", [16, 17, 64, 65_536])
def test_blocks_without_any_levels(block_size: int) -> None:
    msgs = [(10, True, [(99.5, 5.0), (99.0, 2.0)], [(100.5, 4.0)])]
    msgs += [(11 + i, False, [], []) for i in range(40)]            # heartbeats: whole blocks with no levels
    msgs += [(60, False, [(99.5, 6.0)], [])]
    msgs += [(61 + i, False, [], []) for i in range(40)]
    b = nested_book(msgs, block_size=block_size)
    got = aura.read(b, nested=True)
    assert got["oid"].tolist() == [7, 10, 13, 16]
    assert got["price"].tolist() == [99.5, 99.0, 100.5, 99.5]
    assert got["_bids_count"].sum() == 3 and got["_asks_count"].sum() == 1 and len(got["ts"]) == len(msgs)
    top = aura.read(b, depth=2)
    assert top["bid_px"][-1].tolist() == [99.5, 99.0] and top["bid_qty"][-1].tolist() == [6.0, 2.0]
    assert top["ask_px"][20, 0] == 100.5


@pytest.mark.parametrize("block_size", [16, 64, 65_536])
def test_empty_snapshot_clears_the_book(block_size: int) -> None:
    msgs = [(1, True, [(99.5, 5.0)], [(100.5, 4.0)])]
    msgs += [(2 + i, False, [], []) for i in range(20)]
    msgs += [(30, True, [], [])]                                      # the book is now empty
    msgs += [(31 + i, False, [], []) for i in range(40)]
    msgs += [(80, False, [], [(101.0, 1.0)])]
    b = nested_book(msgs, block_size=block_size)
    top = aura.read(b, depth=1)
    assert top["bid_px"][5, 0] == 99.5
    after = np.flatnonzero(top["ts"] >= 30)
    assert np.isnan(top["bid_px"][after, 0]).all()
    assert np.isnan(top["ask_px"][after[:-1], 0]).all() and top["ask_px"][-1, 0] == 101.0
    for start in (30, 35, 50, 79, 80):                                # seeded from every later block
        view = aura.read(b, start=start, depth=1)
        assert np.isnan(view["bid_px"][:, 0]).all()


def test_sparse_books_deeper_than_the_tick_window() -> None:
    """Levels thousands of ticks apart: the top-K must still be exact (and not crawl)."""
    r = np.random.default_rng(4)
    rows, bids, asks, expect = [], {}, {}, []
    t = 0
    for m in range(1500):
        t += 1
        for _ in range(3):
            side = int(r.integers(0, 2))
            p = (50_000 - int(r.integers(1, 400)) * 1000 if side == 0 else 50_000 + int(r.integers(1, 400)) * 1000) / 10
            q = 0.0 if r.random() < 0.2 else float(r.integers(1, 100))
            book = bids if side == 0 else asks
            if q == 0:
                book.pop(p, None)
            else:
                book[p] = q
            rows.append((t, side, p, q))
        rows_m = sorted(rows[-3:], key=lambda x: x[1])
        rows[-3:] = rows_m
        expect.append((t, sorted(bids.items(), reverse=True), sorted(asks.items())))
    # replay in stored order so the expectation matches bids-then-asks within a message
    bids, asks, expect = {}, {}, []
    for i in range(0, len(rows), 3):
        for t_, side, p, q in rows[i:i + 3]:
            book = bids if side == 0 else asks
            if q == 0:
                book.pop(p, None)
            else:
                book[p] = q
        expect.append((rows[i][0], sorted(bids.items(), reverse=True), sorted(asks.items())))
    cols = list(zip(*rows))
    flat = {"ts": np.array(cols[0], np.int64), "side": np.array(cols[1], np.int8),
            "price": np.array(cols[2]), "qty": np.array(cols[3])}
    b = aura.write_book(None, flat, block_size=200)
    for depth in (1, 7, 64):
        check_depth(aura.read(b, depth=depth), expect, depth)


def test_snapshot_feeds_stay_fast() -> None:
    """A feed made only of full snapshots whose prices drift must cost about the same as the diffs would."""
    import time
    r = np.random.default_rng(5)
    levels, msgs = 25, 6000
    mid = 100_000 + np.cumsum(r.integers(-3, 4, msgs)) * 7
    ts = np.repeat(np.arange(msgs, dtype=np.int64), 2 * levels)
    side = np.tile(np.repeat(np.array([0, 1], np.int8), levels), msgs)
    off = np.tile(np.concatenate([-(np.arange(levels) + 1), np.arange(levels) + 1]), msgs)
    price = (np.repeat(mid, 2 * levels) + off) / 100
    qty = r.integers(1, 1000, len(ts)).astype(np.float64)
    flat = {"ts": ts, "is_snapshot": np.ones(len(ts), bool), "side": side, "price": price, "qty": qty}
    t0 = time.perf_counter()
    b = aura.write_book(None, flat)
    took = time.perf_counter() - t0
    got = aura.read(b)
    for k in flat:
        assert_arrays_identical(got[k], flat[k], k)
    top = aura.read(b, depth=1)
    assert top["bid_px"][-1, 0] == (mid[-1] - 1) / 100 and top["ask_px"][-1, 0] == (mid[-1] + 1) / 100
    assert took < 20, f"writing {msgs} snapshots took {took:.1f} s"


# ----------------------------------------------------------------------------------- wide snapshot tables

def wide_snapshots(n=3000, depth=5, seed=0, style="bid_{i}_price", missing=None, ints=False):
    """A table with one row per snapshot and price/size columns per level, plus the book it describes."""
    g = np.random.default_rng(seed)
    mid = 10_000 + np.cumsum(g.integers(-2, 3, n))
    cols = {"timestamp": 1_700_000_000_000 + np.cumsum(g.integers(1, 40, n)), "seq": np.arange(n) * 3}
    names = {
        "bid_{i}_price": lambda sd, i, k: f"{sd}_{i}_{'price' if k == 'px' else 'size'}",
        "bids[{i}].price": lambda sd, i, k: f"{sd}s[{i}].{'price' if k == 'px' else 'amount'}",
        "bid_px_{i}": lambda sd, i, k: f"{sd}_{'px' if k == 'px' else 'qty'}_{i + 1}",
        "bp{i}": lambda sd, i, k: f"{sd[0]}{'p' if k == 'px' else 'v'}{i + 1}",
    }[style]
    have = np.full((2, n), depth)
    if missing:
        have = g.integers(0, depth + 1, (2, n))
        have[:, : n // 2] = depth
    for i in range(depth):
        for s_i, sd in enumerate(("bid", "ask")):
            gap = np.cumsum(g.integers(1, 4, n) * 0 + 1) * 0 + (i * 2 + g.integers(0, 2, n))
            px = (mid - 1 - gap) if sd == "bid" else (mid + 1 + gap)
            qt = g.integers(0, 50, n) * 5
            if ints:
                pxc, qtc = px.astype(np.int64), qt.astype(np.int64)
            else:
                pxc, qtc = np.round(px * 0.01, 2), np.round(qt * 0.1, 1)
            gone = have[s_i] <= i
            if missing == "nan":
                pxc = np.where(gone, np.nan, pxc)
                qtc = np.where(gone, np.nan, qtc)
            elif missing == "null":
                typ = pa.int64() if ints else pa.float64()
                pxc = pa.array(pxc, type=typ, mask=gone)
                qtc = pa.array(qtc, type=typ, mask=gone)
            cols[names(sd, i, "px")] = pxc
            cols[names(sd, i, "qt")] = qtc
    return pa.table(cols)


@pytest.mark.parametrize("style", ["bid_{i}_price", "bids[{i}].price", "bid_px_{i}", "bp{i}"])
def test_wide_snapshot_tables_are_stored_as_a_book_and_come_back_identical(style):
    t = wide_snapshots(style=style)
    raw = aura.write_bytes(t, fold=True)
    info = aura.info(raw)
    assert info["order_book"] and info["book_layout"] == "wide" and info["rows"] == t.num_rows
    assert info["levels"] == t.num_rows * 10
    assert_tables_identical(aura.read(raw, as_arrow=True), t)
    plain = aura.write_bytes(t, fold=False)
    assert not aura.info(plain)["order_book"]
    assert_tables_identical(aura.read(plain, as_arrow=True), t)
    got = aura.read(raw)
    for nm in t.column_names:
        assert_arrays_identical(got[nm], t[nm].to_numpy(), nm)


@pytest.mark.parametrize("missing,ints", [("nan", False), ("null", False), ("null", True), (None, True)])
def test_wide_snapshots_with_short_books(missing, ints):
    t = wide_snapshots(n=2000, depth=6, seed=3, missing=missing, ints=ints)
    raw = aura.write_bytes(t, fold=True)
    assert aura.info(raw)["book_layout"] == "wide"
    assert_tables_identical(aura.read(raw, as_arrow=True), t)
    assert sum(b.num_rows for b in aura.scan(raw, as_arrow=True)) == t.num_rows


def test_wide_snapshot_projection_time_window_scan_and_depth():
    t = wide_snapshots(n=150_000, depth=4, seed=5)
    raw = aura.write_bytes(t, fold=True)
    assert aura.info(raw)["blocks"] >= 3
    ts = t["timestamp"].to_numpy()
    lo, hi = int(ts[70_000]), int(ts[70_050])
    win = t.slice(70_000, 51)
    assert_tables_identical(aura.read(raw, start=lo, end=hi, as_arrow=True), win)
    cols = ["ask_2_size", "timestamp", "bid_0_price"]
    assert_tables_identical(aura.read(raw, columns=cols, start=lo, end=hi, as_arrow=True), win.select(cols))
    assert_tables_identical(aura.read(raw, columns=["seq"], as_arrow=True), t.select(["seq"]))
    assert_tables_identical(aura.read(raw, columns=["bid_3_size"], as_arrow=True), t.select(["bid_3_size"]))
    assert aura.read(raw, columns=[]) == {}
    with pytest.raises(KeyError):
        aura.read(raw, columns=["price"])
    assert_tables_identical(pa.Table.from_batches(list(aura.scan(raw, as_arrow=True))), t)
    parts = list(aura.scan(raw, columns=["bid_1_price", "seq"]))
    assert np.array_equal(np.concatenate([p["bid_1_price"] for p in parts]), t["bid_1_price"].to_numpy())
    assert list(parts[0]) == ["bid_1_price", "seq"]

    top = aura.read(raw, depth=4, start=lo, end=hi)
    live = np.stack([win[f"bid_{i}_size"].to_numpy() for i in range(4)], 1) > 0
    want_px = np.stack([win[f"bid_{i}_price"].to_numpy() for i in range(4)], 1)
    for r in range(len(win)):  # the depth view lists resting levels best first, skipping zero sizes
        px = np.unique(want_px[r][live[r]])[::-1]
        assert np.allclose(top["bid_px"][r][: len(px)], px), r


def test_tables_that_only_look_like_snapshots_are_stored_as_they_are():
    base = wide_snapshots(n=500, depth=3, seed=9)
    cases = {}
    d = base.to_pydict()
    d["bid_1_price"][7] = float("nan")                       # a hole above a present level
    cases["hole"] = pa.table(d)
    d = base.to_pydict()
    d["ask_0_size"][3] = -1.0                                # negative quantity
    cases["negative"] = pa.table(d)
    d = base.to_pydict()
    d["bid_0_price"][11] = 1 / 3                             # not an exact decimal
    cases["inexact"] = pa.table(d)
    cases["no quantity for a level"] = base.drop_columns(["ask_2_size"])
    cases["one side"] = base.select([n for n in base.column_names if not n.startswith("ask")])
    cases["float32 levels"] = base.set_column(base.column_names.index("bid_0_price"), "bid_0_price",
                                              base["bid_0_price"].cast(pa.float32()))
    for what, t in cases.items():
        raw = aura.write_bytes(t)
        assert not aura.info(raw)["order_book"], what
        assert_tables_identical(aura.read(raw, as_arrow=True), t)
    # an ordinary quotes table is not a book either
    q = pa.table({"ts": [1, 2, 3], "bid_px": [1.0, 1.1, 1.2], "ask_px": [1.2, 1.3, 1.4], "bid_qty": [1, 2, 3], "ask_qty": [3, 2, 1]})
    assert not aura.info(aura.write_bytes(q))["order_book"]


def test_scan_of_book_blocks_without_levels():
    n = 3000
    cols = {"ts": np.arange(n) + 10**12}
    for sd in ("bid", "ask"):
        for i in range(2):
            cols[f"{sd}_{i}_price"] = np.full(n, np.nan)
            cols[f"{sd}_{i}_size"] = np.full(n, np.nan)
    t = pa.table(cols)
    raw = aura.write_bytes(t, fold=True, block_size=1024)
    assert aura.info(raw)["book_layout"] == "wide" and aura.info(raw)["levels"] == 0
    assert_tables_identical(aura.read(raw, as_arrow=True), t)
    assert_tables_identical(pa.Table.from_batches(list(aura.scan(raw, as_arrow=True))), t)
    assert sum(len(b["ts"]) for b in aura.scan(raw)) == n


def test_wide_snapshots_keep_a_nullable_time_column():
    t = wide_snapshots(n=4000, depth=3, seed=12)
    ts = t["timestamp"].to_pylist()
    ts[17] = None
    t = t.set_column(0, "timestamp", pa.array(ts, pa.int64()))
    for fold in (True, False):
        raw = aura.write_bytes(t, fold=fold)
        assert aura.info(raw)["time_column"] == "timestamp"
        assert aura.info(raw)["order_book"] is fold
        assert_tables_identical(aura.read(raw, as_arrow=True), t)
        lo, hi = ts[1000], ts[1200]
        got = aura.read(raw, start=lo, end=hi, as_arrow=True)
        assert_tables_identical(got, t.slice(1000, 201))
        assert sum(b.num_rows for b in aura.scan(raw, start=lo, end=hi, as_arrow=True)) == 201


# ------------------------------------------------------------------------- findings of the second book round

def _book(path, **cols):
    aura.write_book(path, {k: (np.array(v, dtype=object) if k == "side" else np.asarray(v)) for k, v in cols.items()})
    return path


def test_a_snapshot_split_over_several_messages_replaces_the_book_once(tmp_path):
    # bids and asks alternate inside one snapshot, which splits it into five messages
    p = _book(tmp_path / "a.aura", ts=[0, 0] + [1] * 10, side=["bid", "ask"] + ["bid", "ask"] * 5,
              price=[90.0, 110] + [99.0, 101, 98, 102, 97, 103, 96, 104, 95, 105], qty=np.ones(12),
              is_snapshot=[False, False] + [True] * 10)
    d = aura.read(p, depth=6)
    assert d["bid_px"][-1][:5].tolist() == [99, 98, 97, 96, 95] and np.isnan(d["bid_px"][-1][5])
    assert d["ask_px"][-1][:5].tolist() == [101, 102, 103, 104, 105]
    # ask listed first: the snapshot at ts 2 replaces the one at ts 1, and keeps both sides
    p = _book(tmp_path / "b.aura", ts=[1, 1, 2, 2], side=["ask", "bid", "ask", "bid"], price=[101.0, 99, 102, 98],
              qty=[5.0, 6, 7, 8], is_snapshot=[True] * 4)
    d = aura.read(p, depth=2)
    assert d["bid_px"][-1].tolist()[0] == 98 and d["ask_px"][-1].tolist()[0] == 102
    assert np.isnan(d["bid_px"][-1][1]) and np.isnan(d["ask_px"][-1][1])
    assert aura.read(p)["is_snapshot"].tolist() == [True] * 4
    assert "_snapshot_start" not in aura.read(p) and [c["name"] for c in aura.info(p)["columns"]] == ["ts", "side", "price", "qty", "is_snapshot"]


def test_a_null_snapshot_flag_is_not_a_snapshot_and_survives(tmp_path):
    snap = pa.array([True, True, None, None, False, False])
    t = pa.table({"ts": [1, 1, 2, 2, 3, 3], "side": ["bid", "ask"] * 3, "price": [100.0, 102, 99, 103, 98, 104],
                  "qty": [1.0] * 6, "is_snapshot": snap})
    p = tmp_path / "n.aura"
    aura.write_book(p, t)
    assert_tables_identical(aura.read(p, as_arrow=True), t)
    d = aura.read(p, depth=3)
    assert d["bid_px"][1].tolist()[:2] == [100, 99]


def test_depth_on_a_float_time_column_and_on_a_book_without_time(tmp_path):
    # a float time column is the time when stated (the core's time rule takes integers and timestamps, 1.5)
    p = tmp_path / "f.aura"
    aura.write_book(p, {"ts": np.array([1.5, 1.5, 2.25, 2.25]), "side": np.array(["bid", "ask"] * 2, dtype=object),
                        "price": np.array([99.0, 101, 98, 102]), "qty": np.array([1.0, 1, 2, 2])}, ts="ts")
    d = aura.read(p, depth=1)
    assert d["ts"].dtype == np.float64 and d["ts"].tolist() == [1.5, 2.25]
    assert aura.read(p, depth=1, start=2.0)["ts"].tolist() == [2.25]
    w = {f"{s}_{i}_{k}": np.array([v + i, v + i + 0.5, v + i]) for s, v in (("bid", 90.0), ("ask", 110.0))
         for i in range(2) for k in ("price", "size")}
    q = tmp_path / "w.aura"
    aura.write(q, w, fold=True)
    assert aura.info(q)["order_book"] and aura.info(q)["time_column"] is None
    assert list(aura.read(q, depth=1)) == ["bid_px", "bid_qty", "ask_px", "ask_qty"]


def test_book_values_an_order_book_cannot_hold_are_refused_clearly(tmp_path):
    base = dict(ts=np.array([1, 1, 2]), side=np.array(["bid", "ask", "bid"], dtype=object),
                price=np.array([100, 101, 99], dtype=np.uint64))
    with pytest.raises(aura.AuraTypeError, match="2\\*\\*63"):
        aura.write_book(tmp_path / "u.aura", {**base, "qty": np.array([2**63 + 5, 7, 1], dtype=np.uint64)}, qty="qty")
    aura.write_book(tmp_path / "u.aura", {**base, "qty": np.array([5, 7, 1], dtype=np.uint64)})
    assert aura.read(tmp_path / "u.aura")["qty"].dtype == np.uint64
    with pytest.raises(aura.AuraTypeError, match="-0.0 at row 1"):
        aura.write_book(tmp_path / "z.aura", {**base, "price": np.array([1.0, 2, 3]), "qty": np.array([1.0, -0.0, 1])},
                        qty="qty")
    with pytest.raises(ValueError, match="pair"):
        aura.write_book(tmp_path / "s.aura", {**base, "qty": np.ones(3)}, side_values=("bid",))


def test_wide_snapshots_read_as_ticks_mask_missing_levels(tmp_path):
    nan = np.nan
    t = {"ts": np.array([1, 2, 3]),
         "bid_0_price": np.array([99.5, 99.5, 99.5]), "bid_0_size": np.ones(3),
         "bid_1_price": np.array([99.0, nan, 99.0]), "bid_1_size": np.array([2.0, nan, 2.0]),
         "ask_0_price": np.array([100.0, 100.0, 100.0]), "ask_0_size": np.ones(3),
         "ask_1_price": np.array([100.5, 100.5, nan]), "ask_1_size": np.array([2.0, 2.0, nan])}
    p = tmp_path / "w.aura"
    aura.write(p, t, fold=True)
    r = aura.read(p, as_float=False)
    assert np.ma.getmaskarray(r["bid_1_price"]).tolist() == [False, True, False]
    assert np.ma.getmaskarray(r["ask_1_size"]).tolist() == [False, False, True]
    assert r["bid_1_price"][0] == 990       # ticks of the book's price scale (one decimal)
    info = aura.info(p)
    by = {c["name"]: c for c in info["columns"]}
    assert list(by) == list(t) and by["bid_1_price"]["stored_as"] == "price" and by["bid_1_price"]["decimals"] == 1
    assert sum(c["compressed_bytes"] for c in info["stored_columns"]) + info["overhead_bytes"] == info["file_bytes"]


def test_wide_snapshots_take_the_first_timestamp_column_as_time():
    n = 5
    W = pa.table({"recv_time": pa.array(np.arange(n) * 1_000_000 + 1_700_000_000_000_000, pa.timestamp("us", tz="UTC")),
                  **{f"{s}_{i}_{k}": pa.array([v + i] * n) for s, v in (("bid", 99.0), ("ask", 101.0))
                     for i in range(2) for k in ("price", "size")}})
    for fold in (False, True):
        raw = aura.write_bytes(W, fold=fold)
        assert aura.info(raw)["time_column"] == "recv_time" and aura.info(raw)["order_book"] is fold
        assert aura.read(raw, start="2023-11-14T22:13:21Z", end="2023-11-14T22:13:22Z", as_arrow=True).num_rows == 2


def test_side_columns_of_bytes_and_empty_books(tmp_path):
    t = pa.table({"ts": [0, 1, 2, 3], "side": pa.array([b"bid", b"ask", b"bid", b"ask"]),
                  "price": [1.0, 2, 1, 2], "qty": [1.0, 1, 1, 1]})
    p = tmp_path / "b.aura"
    aura.write_book(p, t)
    assert_tables_identical(aura.read(p, as_arrow=True), t)
    assert aura.read(p)["side"].tolist() == [b"bid", b"ask", b"bid", b"ask"]
    for side in (np.zeros(0, dtype=object), np.zeros(0, dtype="U3")):
        aura.write_book(p, {"ts": np.zeros(0, np.int64), "side": side, "price": np.zeros(0), "qty": np.zeros(0)})
        assert len(aura.read(p)["ts"]) == 0 and aura.read(p, depth=2)["bid_px"].shape == (0, 2)


def test_depth_arguments_are_checked(tmp_path):
    p = _book(tmp_path / "d.aura", ts=[1, 1], side=["bid", "ask"], price=[1.0, 2.0], qty=[1.0, 1.0])
    for bad in (True, 2.7, "3"):
        with pytest.raises(TypeError):
            aura.read(p, depth=bad)
    for kw in (dict(columns=["ts"]), dict(nested=True), dict(as_arrow=True)):
        with pytest.raises(ValueError):
            aura.read(p, depth=2, **kw)


@pytest.mark.parametrize("missing", [None, "nan", "null"])
def test_deep_wide_snapshots_unfold_contiguous_and_single_pass(missing):
    t = wide_snapshots(n=1500, depth=25, seed=31, missing=missing)
    raw = aura.write_bytes(t, fold=True, block_size=512)
    assert aura.info(raw)["book_layout"] == "wide"
    assert_tables_identical(aura.read(raw, as_arrow=True), t)
    got_np = aura.read(raw)
    for k, v in got_np.items():
        data = v.data if isinstance(v, np.ma.MaskedArray) else v
        assert data.flags.c_contiguous, k
    assert_tables_identical(pa.Table.from_batches(list(aura.scan(raw, as_arrow=True))), t)



# ----------------------------------------------------------------------- level columns besides the quantity

def level_book(msgs: int = 3000, seed: int = 11, levels: int = 20, tick: float = 0.5) -> pa.Table:
    """Book updates with two more level columns: `reg_qty`, a second quantity that is never above `qty`
    (equal to it on 4 updates in 5), and `orders`, the number of orders at the level, which mostly keeps
    its value from one update of the level to the next. Both are 0 when the level is removed."""
    r = np.random.default_rng(seed)
    book: dict[tuple[int, float], tuple[float, int]] = {}
    rows = []
    t, mid = 1_700_000_000_000, 60_000.0
    for _ in range(msgs):
        t += int(r.integers(1, 40))
        ups = []
        for _ in range(int(r.integers(1, 6))):
            side = int(r.integers(0, 2))
            p = mid + (-1 if side == 0 else 1) * tick * int(r.integers(1, levels + 1))
            old = book.get((side, p))
            if old is not None and r.random() < 0.25:
                q, o, v = 0.0, 0, 0.0
            else:
                q = round(int(r.integers(1, 5000)) / 1000, 3)
                o = int(r.geometric(0.05)) if old is None else max(1, old[1] + int(r.choice([-1, 0, 1], p=[0.35, 0.4, 0.25])))
                v = q if r.random() < 0.8 else round(q * r.random(), 3)
            ups.append((side, p, q, o, v))
        ups.sort(key=lambda u: u[0])
        for side, p, q, o, v in ups:
            if q == 0:
                book.pop((side, p), None)
            else:
                book[(side, p)] = (q, o)
            rows.append((t, "ask" if side else "bid", p, q, o, v))
    c = list(zip(*rows))
    return pa.table({"ts": np.array(c[0], np.int64), "side": pa.array(c[1]), "price": np.array(c[2]),
                     "qty": np.array(c[3]), "orders": np.array(c[4], np.int64), "reg_qty": np.array(c[5])})


def stored(data: bytes) -> dict:
    return {c["name"]: c for c in aura.info(data)["stored_columns"]}


def test_a_second_quantity_below_the_book_quantity_is_stored_as_the_difference():
    """Issue #24: the planner chose the difference from the book quantity only when it was never negative,
    and otherwise kept the values as they are, at about 3.5 times the size."""
    t = level_book()
    b = aura.write_book(None, t)
    assert_tables_identical(aura.read(b, as_arrow=True), t)
    by = stored(b)
    assert by["reg_qty"]["predictor"] == "diff" and by["reg_qty"]["refers_to"] == ["qty"]
    assert by["reg_qty"]["compressed_bytes"] * 3 < by["qty"]["compressed_bytes"]
    # what a level column is called does not change how it is stored
    renamed = t.rename_columns(["ts", "side", "price", "qty", "c1", "c2"])
    b2 = aura.write_book(None, renamed)
    assert_tables_identical(aura.read(b2, as_arrow=True), renamed)
    by2 = stored(b2)
    for a, z in (("orders", "c1"), ("reg_qty", "c2")):
        assert (by2[z]["predictor"], by2[z]["compressed_bytes"]) == (by[a]["predictor"], by[a]["compressed_bytes"]), a
    # an order count that persists per level is predicted per level rather than stored as it is
    assert by["orders"]["predictor"] != "raw"


def venue_book(msgs: int = 3000, seed: int = 3, levels: int = 10, venues: int = 2, tick: float = 0.5):
    """A consolidated book of several venues: group 2v holds venue v's bids and 2v + 1 its asks, so one price
    rests in several groups at once. Per level a quantity and the number of orders, which mostly keeps its
    value from one update of the level to the next."""
    r = np.random.default_rng(seed)
    ng = 2 * venues
    book: dict[tuple[int, int], tuple[int, int]] = {}
    ts, counts = [], [[] for _ in range(ng)]
    px, qty, orders = [], [], []
    t, mid = 1_700_000_000_000, 120_000
    for _ in range(msgs):
        t += int(r.integers(1, 40))
        ups: dict[int, dict[int, tuple[int, int]]] = {g: {} for g in range(ng)}
        for _ in range(int(r.integers(1, 8))):
            g = int(r.integers(0, ng))
            p = mid + (-1 if g % 2 == 0 else 1) * int(r.integers(1, levels + 1))
            old = book.get((g, p))
            if old is not None and r.random() < 0.1:
                q, o = 0, 0
            else:
                q = int(r.integers(1, 5000))
                o = int(r.geometric(0.02)) if old is None else \
                    (old[1] if r.random() < 0.85 else max(1, old[1] + int(r.choice([-1, 1]))))
            ups[g][p] = (q, o)
        ts.append(t)
        for g in range(ng):
            counts[g].append(len(ups[g]))
            for p, (q, o) in ups[g].items():
                if q == 0:
                    book.pop((g, p), None)
                else:
                    book[(g, p)] = (q, o)
                px.append(p)
                qty.append(q)
                orders.append(o)
    groups = [(f"g{g}", -1 if g % 2 == 0 else 1, np.array(counts[g], np.int64)) for g in range(ng)]
    child = {"price": np.array(px, np.int64), "qty": np.array(qty, np.int64), "orders": np.array(orders, np.int64)}
    return {"ts": np.array(ts, np.int64)}, groups, child


@pytest.mark.parametrize("block_size", [256, 65_536])
def test_a_level_column_that_persists_per_level_is_replayed_with_the_book(block_size):
    """Issue #25: only the book quantity could be a STATE column, although the book replays up to eight. An
    order count that keeps its value per level, in a book where two venues' levels share prices, is coded
    against the book's levels (keyed by group and price) rather than by price alone."""
    par, groups, child = venue_book()
    b = capi.nested_write(par, groups, child, block_size=block_size)
    back = aura.read(b, nested=True)
    for k, v in {**par, **child}.items():
        assert_arrays_identical(back[k], v, k)
    by = {c["name"]: c for c in aura.info(b)["columns"]}
    assert by["orders"]["predictor"] == "state" and by["qty"]["predictor"] == "state"
    alone = capi.nested_write(par, groups, {k: child[k] for k in ("price", "qty")}, block_size=block_size)
    want, got = aura.read(alone, depth=4), aura.read(b, depth=4)
    for k in want:
        assert_arrays_identical(got[k], want[k], k)
    assert aura.read(b, columns=["orders"])["orders"].tolist() == child["orders"].tolist()


@pytest.mark.parametrize("decimals", [None, 4])
def test_a_notional_level_column_stays_predicted_when_levels_are_removed(decimals):
    """notional = price * qty is 0 on every removed level. A column named like a quantity used to be stored
    as it is (omit-when-zero, raw) as soon as one quantity was 0, which cost 26.7 MB on a 3.9M-row book where
    the product predicts every value exactly."""
    flat, _ = simulate(3000, snap_every=10**9, seed=7)
    assert (flat["qty"] == 0).any()
    notional = flat["price"] * flat["qty"]
    tbl = pa.table({**flat, "notional": notional if decimals is None else np.round(notional, decimals)})
    b = aura.write_book(None, tbl)
    assert_tables_identical(aura.read(b, as_arrow=True), tbl)
    by = stored(b)
    assert by["notional"]["predictor"] == ("float_expr" if decimals is None else "product")
    assert by["notional"]["refers_to"] == ["price", "qty"] and by["notional"]["compressed_bytes"] < 64


def test_a_snapshot_flag_is_found_when_an_update_shares_its_time():
    """The role rule judges a snapshot candidate on the messages cut with it as a key: a snapshot and an update with
    the same time are two messages, so the flag changes inside the time's rows and is still the snapshot flag
    (docs/SPEC.md 7.9). Neutral names: only the values say it."""
    rows = []
    for t in range(60):
        if t % 10 == 0:  # a snapshot of 5 + 5 levels, then an update at the same time
            rows += [(t, 0, 100 - k, 1 + k, True) for k in range(5)] + [(t, 1, 101 + k, 1 + k, True) for k in range(5)]
            rows += [(t, 1, 101, 9, False)]  # an ask after the asks: the same message without the flag as a key
        else:
            rows += [(t, t % 2, 100 if t % 2 == 0 else 101, t % 7 + 1, False)]
    c = list(zip(*rows))
    t = {"a": np.array(c[0], np.int64), "b": np.array(c[1], np.int8), "c": np.array(c[2], np.int64),
         "d": np.array(c[3], np.int64), "e": np.array(c[4])}
    # the time stated: the quantities 1..7 rise more than they fall, so they are a time candidate too
    assert "the time could be 'a' or 'd'" in aura.suggest_book(t)["message"]
    b = aura.write_book(None, t, ts="a")
    roles = {x["name"]: x["role"] for x in aura.info(b)["stored_columns"]}
    assert roles["e"] == "snapshot" and roles["c"] == "price" and roles["d"] == "quantity", roles
    stated = aura.write_book(None, t, ts="a", side="b", price="c", qty="d", snapshot="e")
    for k in ("bid_px", "bid_qty", "ask_px", "ask_qty"):
        np.testing.assert_array_equal(aura.read(b, depth=5)[k], aura.read(stated, depth=5)[k])


def test_wide_snapshot_tables_are_plain_unless_folded_on_request():
    """A plain write stores a wide snapshot table's level columns as ordinary columns (no role search); fold=True
    (or write_book) is the opt-in that stores it as a book; fold=True on a table without that layout is an error,
    never a plain table (docs/SPEC.md 7.9)."""
    t = wide_snapshots(n=500, depth=4, seed=5)
    plain = aura.write_bytes(t)
    assert not aura.info(plain)["order_book"]
    folded = aura.write_bytes(t, fold=True)
    assert aura.info(folded)["book_layout"] == "wide"
    assert aura.write_book(None, t) == folded
    for raw in (plain, folded):
        assert_tables_identical(aura.read(raw, as_arrow=True), t)
    with pytest.raises(aura.AuraTypeError, match="wide snapshot table"):
        aura.write_bytes({"a": np.arange(10), "b": np.arange(10) * 0.5}, fold=True)
