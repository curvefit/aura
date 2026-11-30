"""The planner's work is bounded in the number of columns.

A write plans its columns once, on a sample of the first block. Every candidate that reads another column is first
screened on per-column sketches (a constant number of values per pair), and a column then estimates and prices only
a constant number of candidates on the sample. The work is counted by the core (aura_plan_work: candidates screened,
candidates estimated on the sample, lanes priced with the lane coder), not timed: seconds flake on a loaded machine.
"""
from __future__ import annotations

import ctypes
import threading

import numpy as np
import pyarrow as pa

import aura
from conftest import assert_tables_identical

L = aura._core.load_lib()
L.aura_plan_work.argtypes = [ctypes.POINTER(ctypes.c_uint64)]
L.aura_plan_work.restype = None

# Bounds per column of the screens' design (planner.c): the own-history candidates, PLAN_SCREEN_KEEP screened ones
# and FOLLOW estimated; their lanes priced, with the contexts. Generous: the point is that they do not grow with N.
EST_PER_COLUMN = 30
PRICED_PER_COLUMN = 20


def _work() -> np.ndarray:
    out = (ctypes.c_uint64 * 3)()
    L.aura_plan_work(out)
    return np.array(list(out), dtype=np.int64)


def _planned(data, **kw) -> tuple[bytes, np.ndarray]:
    w0 = _work()
    b = aura.write_bytes(data, **kw)
    return b, _work() - w0


def _mixed(ncols: int, rows: int, seed: int) -> pa.Table:
    """The coordinator's wide table: random walks at their own levels, every 8th column the sum of the two before it,
    every 5th a decimal; a time column first"""
    rng = np.random.default_rng(seed)
    cols = {"ts": pa.array(np.cumsum(rng.integers(1, 2000, rows)) + 1_700_000_000_000_000, pa.timestamp("us"))}
    prev: list[np.ndarray] = []
    for j in range(ncols - 1):
        v = prev[-1] + prev[-2] if j % 8 == 7 else np.cumsum(rng.integers(-50, 51, rows)) + 1_000_000 * (j + 1)
        prev.append(v)
        cols[f"c{j}"] = pa.array(v / 100.0 if j % 5 == 3 else v)
    return pa.table(cols)


def _near_related(ncols: int, rows: int, seed: int) -> pa.Table:
    """Every column close to every other: one walk around 100,000 plus a little noise of each column's own, so every
    reference screen, the products (100,000 * 100,000 / 10^5 is within 1/16 of 100,000) and the float expressions
    (a third are raw floats, some the sum or product of two others) all find candidates for every column"""
    rng = np.random.default_rng(seed)
    base = 100_000 + np.cumsum(rng.integers(-3, 4, rows))
    cols: dict[str, np.ndarray] = {"ts": np.arange(rows, dtype=np.int64) * 1000}
    for j in range(ncols - 1):
        v = base + rng.integers(-2, 3, rows)
        if j % 3 == 2:
            a, b = cols[f"c{j - 2}"], cols[f"c{j - 1}"]
            fa, fb = np.asarray(a, np.float64), np.asarray(b, np.float64)
            cols[f"c{j}"] = fa + fb if j % 2 else fa * fb / 1e5
        elif j % 7 == 1:
            cols[f"c{j}"] = np.round(v / 1000.0, 3)
        else:
            cols[f"c{j}"] = v
    return pa.table(cols)


def test_planning_work_grows_with_the_columns_not_with_their_square() -> None:
    """64 and 256 columns: the candidates estimated and the lanes priced stay a constant per column; the screens
    (a constant number of values per pair) grow at most with the square of the columns"""
    work = {}
    for n in (64, 256):
        t = _mixed(n, 1_000, 1)
        b, w = _planned(t)
        assert_tables_identical(aura.read(b, as_arrow=True), t)
        work[n] = w
        assert w[1] <= EST_PER_COLUMN * n, (n, w)
        assert w[2] <= PRICED_PER_COLUMN * n, (n, w)
    assert work[256][0] <= 20 * work[64][0], work  # pairs: 16x, and margin for the per-column parts


def test_a_table_of_512_near_related_columns_plans_inside_the_bound() -> None:
    """The adversarial case: every pair passes the cheap tests, so only the bounds per column hold the work"""
    t = _near_related(512, 1_000, 2)
    b, w = _planned(t)
    assert_tables_identical(aura.read(b, as_arrow=True), t)
    assert w[1] <= EST_PER_COLUMN * 512, w
    assert w[2] <= PRICED_PER_COLUMN * 512, w
    assert w[0] <= 40 * 512 * 512, w


def test_the_plan_is_the_same_on_every_thread() -> None:
    """The planner keeps no state between calls and none shared between threads: four threads planning the same wide
    table at once write the bytes one thread writes (the instruction-set variants: isa_cases.py, many_columns)"""
    t = _near_related(96, 3_000, 3)
    one = aura.write_bytes(t)
    got: list[bytes] = [b""] * 4

    def run(k: int) -> None:
        got[k] = aura.write_bytes(t)

    ths = [threading.Thread(target=run, args=(k,)) for k in range(4)]
    for th in ths:
        th.start()
    for th in ths:
        th.join()
    assert all(g == one for g in got)


def test_the_relations_of_a_wide_table_are_found() -> None:
    """The screens keep what the pricing accepts: in a 200-column table, a sum of two columns, a column one apart
    from another, and a notional (volume x price) are each found among many unrelated walks"""
    rng = np.random.default_rng(4)
    n = 6_000
    cols: dict[str, np.ndarray] = {"ts": np.arange(n, dtype=np.int64) * 1000}
    for j in range(196):
        cols[f"w{j:03d}"] = np.cumsum(rng.integers(-40, 41, n)) + 50_000 * (j + 1)
    price = np.round(30_000 + np.cumsum(rng.normal(0, 3, n)), 2)
    vol = np.round(rng.lognormal(0, 1.5, n), 4)
    cols["price"] = price
    cols["vol"] = vol
    cols["notional"] = np.round(price * vol, 6)
    cols["w_next"] = cols["w010"] + 7
    b = aura.write_bytes(cols)
    got = aura.read(b)
    for k in cols:
        assert np.array_equal(got[k], cols[k]), k
    by = {c["name"]: c for c in aura.info(b)["columns"]}
    assert by["w_next"]["refers_to"] == ["w010"], by["w_next"]
    assert set(by["notional"]["refers_to"]) == {"price", "vol"}, by["notional"]
