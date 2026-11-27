"""Order books: the flat update table must come back identical and depth views must match a replay."""

from __future__ import annotations

import math

import numpy as np
import pyarrow as pa
import pytest

import aura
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
    with pytest.raises(ValueError, match="could not find the side"):
        aura.write_book(None, {k: v for k, v in flat.items() if k != "side"})
    with pytest.raises(aura.AuraTypeError, match="True means bid or ask"):
        aura.write_book(None, {**flat, "side": flat["side"] == 1})
    with pytest.raises(aura.AuraTypeError, match="side_values"):
        aura.write_book(None, {**flat, "side": flat["side"] + 5})
    with pytest.raises(aura.AuraTypeError, match="quantities >= 0"):
        aura.write_book(None, {**flat, "qty": np.where(flat["qty"] > 0, -flat["qty"], 0.0)})
    with pytest.raises(aura.AuraTypeError, match="exact decimal"):
        aura.write_book(None, {**flat, "price": flat["price"] * math.pi})
    b = aura.write_book(None, flat)
    for bad in (0, 65, -1):
        with pytest.raises(ValueError, match="between 1 and 64"):
            aura.read(b, depth=bad)


def test_legacy_group_by_with_book_preset() -> None:
    flat, expect = simulate(800, qty_decimals=0, seed=9)
    flat.pop("seq")
    b = aura.write_bytes(flat, group_by=(["ts", "is_snapshot"], "side"), schema=aura.book(1, 0), block_size=128)
    got = aura.read(b)
    for k in flat:
        assert_arrays_identical(got[k], flat[k], k)
    check_depth(aura.read(b, depth=2), expect, 2)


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
    schema = aura.book(1, 0, extra_child={"oid": "seq"})
    return aura.write_bytes({"ts": ts, "is_snapshot": snap}, schema=schema, child_data=child,
                            groups=[("bids", -1, nb), ("asks", 1, na)], **kw)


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
