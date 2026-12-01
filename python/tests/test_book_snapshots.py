"""Order books of snapshots (docs/SPEC.md 7.7): every message replaces the book, which the replay does by
stamping the levels a snapshot lists and clearing the other resting ones over the range that holds them. The
books here shift, gain and lose levels, have quantities of zero, levels far apart, sides that run empty, more
levels than a depth view shows, and snapshots whose rows are not in book order or list a level twice. Every read
is checked against a plain dict book built from the table itself.
"""
from __future__ import annotations

import numpy as np
import pyarrow as pa
import pytest

import aura
from conftest import assert_tables_identical


def evolving_book(n=1500, depth=8, seed=0, gaps=(1, 4), far=False, zeros=False, missing=False, empty_side=False,
                  unordered=False, duplicates=False, shift_only=False):
    """Snapshots of a book that changes a little at a time: quantities change, levels are added and removed
    anywhere (with shift_only only the whole side moves), the best price moves, deeper levels come into view,
    and quantities often go back to an earlier value. Returns a wide table (one row per snapshot, a price and a size column per level and side)."""
    g = np.random.default_rng(seed)
    deep = depth * 2 + 4
    sides = []
    for sgn in (-1, 1):
        px = list(10_000 + sgn * (1 + np.cumsum(g.integers(gaps[0], gaps[1] + 1, deep))))
        sides.append({"px": px, "qt": {p: int(g.integers(1, 9)) * 10 for p in px}, "sgn": sgn})
    rows = {f"{sd}_{i}_{w}": np.full(n, np.nan) for sd in ("bid", "ask") for i in range(depth) for w in ("price", "size")}
    ts = 1_700_000_000_000 + np.cumsum(g.integers(1, 40, n))
    for t in range(n):
        for s_i, s in enumerate(sides):
            sgn, px, qt = s["sgn"], s["px"], s["qt"]
            for _ in range(int(g.integers(0, 3))):
                p = px[int(g.integers(0, min(len(px), depth + 2)))]
                old = qt[p]
                qt[p] = old if g.random() < 0.3 else int(g.integers(1, 9)) * 10
            r = g.random()
            if shift_only and r < 0.30:
                r = 1.0
            if r < 0.15 and len(px) > depth + 1:      # a level goes
                del px[int(g.integers(0, depth + 1))]
            elif r < 0.30:                             # a level comes, between two or in front
                k = int(g.integers(0, depth))
                lo = px[k - 1] if k else px[0] - sgn * int(g.integers(1, 3))
                hi = px[k]
                if abs(hi - lo) > 1 or not k:
                    p = (lo + hi) // 2 if k else lo
                    if p not in qt or p not in px:
                        px.insert(k, p)
                        qt.setdefault(p, int(g.integers(1, 9)) * 10)
            elif r < 0.34:                             # the whole side moves
                step = int(g.integers(1, 3)) * (1 if g.random() < 0.5 else -1)
                if far:
                    step *= 300
                moved = [p + step for p in px]
                if not set(moved) & set(px) or True:
                    px[:] = moved
                    for p in moved:
                        qt.setdefault(p, int(g.integers(1, 9)) * 10)
            if far and g.random() < 0.02:              # a level far behind the others
                p = px[-1] + sgn * 400
                px.append(p)
                qt.setdefault(p, 50)
            px.sort(key=lambda p: sgn * p)
            px[:] = list(dict.fromkeys(px))
            while len(px) < deep:
                p = px[-1] + sgn * int(g.integers(gaps[0], gaps[1] + 1))
                px.append(p)
                qt.setdefault(p, int(g.integers(1, 9)) * 10)
            del px[deep * 2:]
            have = depth
            if missing and t > n // 3:
                have = int(g.integers(0 if empty_side else 1, depth + 1))
            if empty_side and s_i == 1 and (t // 50) % 4 == 1:
                have = 0
            sd = "bid" if sgn < 0 else "ask"
            vis = px[:have]
            if unordered and t % 97 == 5 and have > 2:
                vis = [vis[1], vis[0]] + vis[2:]
            if duplicates and t % 89 == 7 and have > 2:
                vis = [vis[0], vis[0]] + vis[2:]
            for i, p in enumerate(vis):
                rows[f"{sd}_{i}_price"][t] = p / 100
                q = qt[p]
                if zeros and g.random() < 0.05:
                    q = 0
                rows[f"{sd}_{i}_size"][t] = q
    cols = {"timestamp": ts}
    for i in range(depth):
        for sd in ("bid", "ask"):
            cols[f"{sd}_{i}_price"] = np.round(rows[f"{sd}_{i}_price"], 2)
            cols[f"{sd}_{i}_size"] = rows[f"{sd}_{i}_size"]
    if not missing and not empty_side:
        assert not any(np.isnan(v).any() for k, v in cols.items() if k != "timestamp")
    return pa.table(cols)


CASES = {
    "plain": {},
    "contiguous": {"gaps": (1, 1), "shift_only": True},
    "walk_far": {"far": True, "gaps": (1, 40)},
    "zeros": {"zeros": True},
    "missing": {"missing": True},
    "empty_side": {"missing": True, "empty_side": True},
    "many_levels": {"depth": 70, "n": 300},
    "unordered": {"unordered": True},
    "duplicates": {"duplicates": True},
}


def expected_views(t: pa.Table, depth: int, k: int):
    """The depth-k view after every row of a wide snapshot table, from a dict per side (last listing wins, a
    quantity of 0 or a missing level does not rest)"""
    cols = {n: t[n].to_numpy(zero_copy_only=False) for n in t.column_names}
    n = len(cols["timestamp"])
    out = {"bid_px": np.full((n, k), np.nan), "bid_qty": np.zeros((n, k)),
           "ask_px": np.full((n, k), np.nan), "ask_qty": np.zeros((n, k))}
    for r in range(n):
        for sd, key, rev in (("bid", "bid", True), ("ask", "ask", False)):
            book = {}
            for i in range(depth):
                p, q = cols[f"{sd}_{i}_price"][r], cols[f"{sd}_{i}_size"][r]
                if np.isnan(p):
                    continue
                book[float(p)] = float(q)
            lv = sorted(((p, q) for p, q in book.items() if q > 0), reverse=rev)[:k]
            for j, (p, q) in enumerate(lv):
                out[f"{key}_px"][r, j] = p
                out[f"{key}_qty"][r, j] = q
    return out


@pytest.mark.parametrize("case", list(CASES))
@pytest.mark.parametrize("block_size", [64, 65536])
def test_snapshot_books_match_a_dict_book(case, block_size):
    kw = CASES[case]
    t = evolving_book(seed=len(case) + block_size, **kw)
    raw = aura.write_bytes(t, block_size=block_size, fold=True)
    assert aura.info(raw)["order_book"], "the wide table must be stored as a book"
    assert_tables_identical(aura.read(raw, as_arrow=True), t)
    assert_tables_identical(aura.read(raw, as_arrow=True, threads=3), t)
    depth = kw.get("depth", 8)
    for k in sorted({1, 3, min(depth, 64)}):
        got, want = aura.read(raw, depth=k), expected_views(t, depth, k)
        for key, v in want.items():
            assert np.array_equal(np.asarray(got[key]), v, equal_nan=True), (case, k, key)
    for nm in ("bid_0_price", f"ask_{depth - 1}_size"):
        assert_tables_identical(aura.read(raw, columns=[nm], as_arrow=True), t.select([nm]))


def test_snapshot_books_written_as_updates():
    """write_book rows that are all snapshots, with an order count column the writer keeps with the book"""
    t = evolving_book(n=800, seed=7)
    rows = []
    for r in t.to_pylist():
        for sd in ("bid", "ask"):
            for i in range(8):
                rows.append((r["timestamp"], sd, r[f"{sd}_{i}_price"], r[f"{sd}_{i}_size"],
                             int(r[f"{sd}_{i}_size"] // 10) if i % 3 else 0, True))
    ts, side, px, qt, cnt, snap = map(list, zip(*rows))
    flat = pa.table({"ts": ts, "side": side, "price": px, "qty": qt, "orders": cnt, "is_snapshot": snap})
    raw = aura.write_book(None, flat, block_size=50)
    preds = {c["name"]: c["predictor"] for c in aura.info(raw)["stored_columns"]}
    assert preds["qty"] == "state" and preds["price"] == "ladder"
    assert_tables_identical(aura.read(raw, as_arrow=True), flat)
    got, want = aura.read(raw, depth=5), expected_views(t, 8, 5)
    for key, v in want.items():
        assert np.array_equal(np.asarray(got[key]), v, equal_nan=True), key


@pytest.mark.parametrize("missing", [False, True])
def test_the_level_columns_of_a_large_wide_table_are_filled_in_tiles_by_the_pool(missing):
    """The level columns of a folded wide table are filled together, a tile of messages at a time, by the read's
    threads once the table is large enough (4 MiB of level values): every thread count gives the table back,
    with levels a snapshot does not have, with a window and with a selection of columns."""
    t = evolving_book(n=20_000, depth=8, seed=21, missing=missing)
    assert 8 * t.num_rows * (t.num_columns - 1) >= 4 << 20
    raw = aura.write_bytes(t, fold=True)
    assert aura.info(raw)["order_book"]
    for threads in (1, 2, 4, 7):
        assert_tables_identical(aura.read(raw, as_arrow=True, threads=threads), t)
    ts = t["timestamp"].to_numpy()
    lo, hi = int(ts[4_000]), int(ts[19_500])
    sel = pa.array((ts >= lo) & (ts <= hi))
    assert_tables_identical(aura.read(raw, as_arrow=True, threads=4, start=lo, end=hi), t.filter(sel))
    names = ["ask_7_size", "timestamp", "bid_0_price", "bid_7_price"]
    assert_tables_identical(aura.read(raw, columns=names, as_arrow=True, threads=4), t.select(names))
    got = aura.read(raw, threads=4)
    for nm in t.column_names:
        want = t[nm].to_numpy(zero_copy_only=False)
        assert np.array_equal(np.asarray(got[nm], dtype=want.dtype), want, equal_nan=want.dtype.kind == "f"), nm
