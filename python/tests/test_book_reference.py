"""The order-book test rig: the core's book against the naive reference book (book_naive.py).

Every synthetic book of book_gen.py is written with the core and read back, and must give
(a) the exact rows, bit for bit, as a whole and block by block;
(b) the naive book after every message, in depth views of 1 level, a middle depth and 64 levels;
(c) the three checks of the book build order: exact rows (a); each block read on its own, from the
    starting book it stores, equals the naive replay of everything before it, and the core's own book at
    the end of block N plus the next message equals block N+1's first view; and AURA_ISA=scalar against
    every other variant: identical files and identical decoded values, also across writer and reader.

Each check has a positive control that breaks the book on purpose and requires the check to fail.

AURA_BOOK_SWEEP=<seeds> runs that many more (and larger) books on up to 4 processes.
"""
from __future__ import annotations

import json
import os
import subprocess
import sys
from pathlib import Path

import numpy as np
import pytest

import aura
import book_gen as G
import book_naive as N
import book_rig as R

RIG = Path(__file__).resolve().parent / "book_rig.py"
FAST_SEEDS = range(0, 150)
ISA_SEEDS = list(range(1000, 1040))
M = N.MISSING_PX


# ------------------------------------------------------------------------------- hand-written semantics

def _flat(rows, snapshot=False):
    t, s, p, q = (np.array(c, np.int64) for c in zip(*[r[:4] for r in rows]))
    tab = {"t": t, "s": s.astype(np.int8), "p": p, "q": q}
    kw = {"ts": "t", "side": "s", "price": "p", "qty": "q", "block_size": 16, "snapshot": False}
    if snapshot:
        tab["f"] = np.array([r[4] for r in rows], np.bool_)
        kw["snapshot"] = "f"
    msgs, starts = N.messages_from_rows(t.tolist(), s.tolist(), p.tolist(), q.tolist(),
                                        tab["f"].tolist() if snapshot else None)
    return G.Case(-1, "flat", tab, kw, 0, 0, msgs, starts, {})


def _views(case, tmp_path, k=3):
    path = tmp_path / "hand.aura"
    R.write_case(case, path)
    R.check_rows(case, path)
    core = aura.read(path, depth=k, as_float=False)
    naive = R.naive_arrays(N.replay(case.messages, k), k)
    return core, naive


def _side(arr, i):
    return arr[i].tolist()


def test_quantity_zero_removes_and_missing_levels(tmp_path):
    # t, side, price, qty
    case = _flat([(1, 0, 100, 5), (1, 0, 99, 6), (1, 1, 101, 7),
                  (2, 0, 100, 0),                     # remove the best bid
                  (3, 1, 500, 0),                     # remove a level that does not rest: no change
                  (4, 1, 101, 0)])                    # the ask side becomes empty
    core, naive = _views(case, tmp_path)
    want_bid = [[100, 99, M], [99, M, M], [99, M, M], [99, M, M]]
    want_ask = [[101, M, M], [101, M, M], [101, M, M], [M, M, M]]
    assert naive["bid_px"].tolist() == want_bid and naive["ask_px"].tolist() == want_ask
    assert naive["ask_qty"].tolist()[3] == [0, 0, 0]
    R.compare_views(core, naive, "hand: quantity 0")


def test_same_level_twice_in_one_message_last_wins(tmp_path):
    case = _flat([(1, 0, 100, 5), (1, 0, 100, 9), (1, 0, 99, 1), (1, 0, 99, 0), (1, 1, 101, 3), (1, 1, 101, 0),
                  (1, 1, 101, 4)])
    core, naive = _views(case, tmp_path)
    assert len(case.messages) == 1
    assert _side(naive["bid_px"], 0) == [100, M, M] and _side(naive["bid_qty"], 0) == [9, 0, 0]
    assert _side(naive["ask_px"], 0) == [101, M, M] and _side(naive["ask_qty"], 0) == [4, 0, 0]
    R.compare_views(core, naive, "hand: same level twice")


def test_crossed_book_is_kept(tmp_path):
    case = _flat([(1, 0, 105, 1), (1, 0, 100, 2), (1, 1, 99, 3), (1, 1, 104, 4)])
    core, naive = _views(case, tmp_path)
    assert _side(naive["bid_px"], 0) == [105, 100, M] and _side(naive["ask_px"], 0) == [99, 104, M]
    R.compare_views(core, naive, "hand: crossed")


def test_snapshot_replaces_book_and_runs_with_one_time_clear_once(tmp_path):
    # t, side, price, qty, snapshot
    case = _flat([(1, 0, 100, 5, False), (1, 0, 99, 6, False), (1, 1, 101, 7, False), (1, 1, 102, 8, False),
                  (2, 0, 99, 6, True),               # snapshot: only bid 99 (same quantity) and ask 103 stay
                  (2, 1, 103, 1, True),
                  (2, 0, 98, 2, True),               # ask -> bid: next message, same time: adds, no clear
                  (3, 1, 104, 1, False),
                  (4, 0, 97, 0, True)], snapshot=True)  # a snapshot of one removed level: empty book
    core, naive = _views(case, tmp_path)
    assert [c for c, _ in case.messages] == [False, True, False, False, True]
    assert naive["bid_px"].tolist() == [[100, 99, M], [99, M, M], [99, 98, M], [99, 98, M], [M, M, M]]
    assert naive["ask_px"].tolist() == [[101, 102, M], [103, M, M], [103, M, M], [103, 104, M], [M, M, M]]
    R.compare_views(core, naive, "hand: snapshots")


def test_wide_rows_replace_the_book(tmp_path):
    nan = np.nan
    tab = {"ts": np.array([1, 2, 3, 4], np.int64),
           "bid_0_price": np.array([10.0, 9.0, nan, 9.0]), "bid_0_size": np.array([1.0, 2.0, nan, 0.0]),
           "bid_1_price": np.array([11.0, nan, nan, 8.0]), "bid_1_size": np.array([3.0, nan, nan, 5.0]),
           "ask_0_price": np.array([12.0, 13.0, nan, 13.0]), "ask_0_size": np.array([4.0, 1.0, nan, 1.0]),
           "ask_1_price": np.array([12.0, nan, nan, 14.0]), "ask_1_size": np.array([6.0, nan, nan, 2.0])}
    bids = [[(10, 1), (11, 3)], [(9, 2), None], [None, None], [(9, 0), (8, 5)]]
    asks = [[(12, 4), (12, 6)], [(13, 1), None], [None, None], [(13, 1), (14, 2)]]
    case = G.Case(-2, "wide", tab, {"block_size": 16}, 0, 0, N.messages_from_wide(bids, asks), [0, 1, 2, 3], {})
    core, naive = _views(case, tmp_path)
    # unsorted levels come out best first; a price listed twice keeps its last quantity; a quantity of 0
    # is not resting; a row with no levels empties the book
    assert naive["bid_px"].tolist() == [[11, 10, M], [9, M, M], [M, M, M], [8, M, M]]
    assert naive["ask_px"].tolist() == [[12, M, M], [13, M, M], [M, M, M], [13, 14, M]]
    assert naive["ask_qty"].tolist()[0] == [6, 0, 0]
    with R.CoreFile(tmp_path / "hand.aura") as f:
        R.compare_views(R.to_case_ticks(f.depth(0, f.nblocks, 3), case, f), naive, "hand: wide")


def test_extreme_prices_and_quantities(tmp_path):
    lo, hi = -(1 << 63) + 1, (1 << 63) - 1
    case = _flat([(1, 0, hi, hi), (1, 0, lo, 1), (1, 0, 0, hi - 1), (1, 1, lo, hi), (1, 1, hi, 1),
                  (2, 0, hi, 1), (2, 0, lo, hi), (2, 1, lo, 0), (2, 1, -1, hi),
                  (3, 0, hi, 0), (3, 0, hi, hi), (3, 1, hi, hi)])
    core, naive = _views(case, tmp_path)
    assert naive["bid_px"].tolist()[0] == [hi, 0, lo] and naive["bid_qty"].tolist()[0] == [hi, hi - 1, 1]
    assert naive["ask_px"].tolist()[1] == [-1, hi, M]
    R.compare_views(core, naive, "hand: int64 limits")


def test_a_block_of_empty_snapshots(tmp_path):
    """Wide rows with no levels at all, for longer than a block: the book stays empty, then refills."""
    n = 40
    px = np.full(n, np.nan)
    px[:3] = [5.0, 6.0, 7.0]
    px[-2:] = [8.0, 9.0]
    q = np.where(np.isnan(px), np.nan, 2.0)
    tab = {"ts": np.arange(n, dtype=np.int64)}
    for side in ("bid", "ask"):
        for i in range(2):
            tab[f"{side}_{i}_price"] = px + (100 if side == "ask" else 0) + i * (1 if side == "ask" else -1)
            tab[f"{side}_{i}_size"] = q.copy()
    bids = [[(int(p), 2), (int(p) - 1, 2)] if not np.isnan(p) else [None, None] for p in px]
    asks = [[(int(p) + 100, 2), (int(p) + 101, 2)] if not np.isnan(p) else [None, None] for p in px]
    case = G.Case(-4, "wide", tab, {"block_size": 16}, 0, 0, N.messages_from_wide(bids, asks), list(range(n)), {})
    path = tmp_path / "empty.aura"
    R.write_case(case, path)
    R.check_rows(case, path)
    with R.CoreFile(path) as f:
        assert f.nblocks == 3 and f.block_rows[1][3] == 0   # the middle block has no level rows
        R.check_depth(case, path, f)
        R.check_blocks(case, f)


def test_message_rule_of_flat_rows():
    """The naive message split follows write_book's documented rule."""
    msgs, starts = N.messages_from_rows([1, 1, 1, 1, 2, 2], [0, 1, 0, 1, 1, 0], [1, 2, 3, 4, 5, 6], [1] * 6)
    assert starts == [0, 2, 4, 5]
    msgs, starts = N.messages_from_rows([1, 1, 1], [0, 0, 0], [1, 2, 3], [1] * 3, keys=[[7, 8, 8]])
    assert starts == [0, 1]


# ---------------------------------------------------------------------------------- differential test

@pytest.mark.parametrize("seed", FAST_SEEDS)
def test_differential(seed, tmp_path):
    case = G.make_case(seed)
    R.run_case(case, tmp_path)


def test_level_budget_splits_blocks(tmp_path):
    """Messages so large that blocks are cut by their level count, not their message count."""
    rng = np.random.default_rng(7)
    n_msg, per = 15, 20000   # fewer messages than one block holds, more levels than its budget
    ts = np.repeat(np.arange(n_msg, dtype=np.int64), per)
    side = np.tile(np.r_[np.zeros(per // 2, np.int8), np.ones(per // 2, np.int8)], n_msg)
    px = np.where(side == 0, 10**6 - rng.integers(0, 3000, len(ts)), 10**6 + 1 + rng.integers(0, 3000, len(ts)))
    q = rng.integers(0, 4, len(ts)).astype(np.int64)
    tab = {"t": ts, "s": side, "p": px.astype(np.int64), "q": q}
    msgs, starts = N.messages_from_rows(ts.tolist(), side.tolist(), tab["p"].tolist(), q.tolist())
    kw = {"ts": "t", "side": "s", "price": "p", "qty": "q", "block_size": 16, "snapshot": False}
    case = G.Case(-3, "flat", tab, kw, 0, 0, msgs, starts, {})
    info = R.run_case(case, tmp_path)
    assert info["blocks"] >= 2, info


def _book_modes(path, n_state=1):
    """(level_mode, level_width, table size) of every block of a two-sided book file (SPEC 7.4)"""
    import capi
    data = Path(path).read_bytes()
    out = []
    for b in capi.parse(data, 2)["blocks"]:
        sec = capi.book_section(b["bytes"], 2, n_state)
        out.append((sec["mode"], sec["width"], sum(g["cnt"] for g in sec["groups"])))
    return out


def test_a_block_whose_table_needs_32_bit_level_numbers(tmp_path):
    """More than 65,536 distinct prices in one block: 32-bit level numbers (the next block too, whose table holds
    the levels resting from the first)"""
    n = 40_000
    rows = [(1, 0, 10**6 - 3 * i, 1 + i % 7) for i in range(n)] + [(1, 1, 10**6 + 1 + 3 * i, 2) for i in range(n)]
    rows += [(t, t % 2, 10**6 - 3 * (t % 50) if t % 2 == 0 else 10**6 + 1 + 3 * (t % 50), t % 4) for t in range(2, 40)]
    case = _flat(rows)
    case.kw["block_size"] = 20
    info = R.run_case(case, tmp_path)
    modes = _book_modes(tmp_path / f"book_{case.seed}.aura")
    assert info["blocks"] == 2 and all(m[1] == 32 and m[2] > 65536 for m in modes), modes


def test_one_price_and_books_that_run_empty(tmp_path):
    """Blocks whose table holds one price (both sides at one level, which also crosses the book), sides that
    run empty and fill again"""
    rows = []
    for t in range(1, 60):
        rows.append((t, 0, 500, 0 if t % 5 == 0 else t))
        if t % 3 == 0:
            rows.append((t, 1, 500, 0 if t % 6 == 0 else 2 * t))
    case = _flat(rows)
    R.run_case(case, tmp_path)
    assert all(m[2] <= 2 for m in _book_modes(tmp_path / f"book_{case.seed}.aura"))


def test_a_table_of_a_million_prices(tmp_path):
    """One snapshot-sized message of a million levels, then updates near the touch and far out"""
    n = 500_000
    rows = [(1, 0, 10**9 - 2 * i, 1 + i % 5) for i in range(n)] + [(1, 1, 10**9 + 1 + 2 * i, 3) for i in range(n)]
    rows += [(2, 0, 10**9, 0), (2, 1, 10**9 + 1, 0), (3, 0, 10**9 - 2 * (n - 1), 0), (4, 1, 10**9 + 2 * n, 9)]
    case = _flat(rows)
    case.kw["block_size"] = 65536
    R.run_case(case, tmp_path, window=False)
    modes = _book_modes(tmp_path / f"book_{case.seed}.aura")
    assert modes[0][2] >= 10**6 and modes[0][1] == 32


def test_mode_2_and_mode_3_blocks_in_one_file(tmp_path):
    """Snapshots that keep listing a slowly changing subset of the block's levels (mode 3), then updates spread
    over many levels (mode 2), in one file"""
    rng = np.random.default_rng(5)
    on = rng.random((2, 30)) < 0.5
    rows = []
    for t in range(1, 301):
        on ^= rng.random((2, 30)) < 0.03
        for side in (0, 1):
            for j in np.flatnonzero(on[side]):
                px = 2000 - 5 * int(j) if side == 0 else 2001 + 5 * int(j)
                rows.append((t, side, px, 1 + (t + int(j)) % 9, True))
    for t in range(301, 801):
        side = t % 2
        rows.append((t, side, 2000 - int(rng.integers(0, 600)) if side == 0 else 2001 + int(rng.integers(0, 600)),
                     int(rng.integers(0, 5)), False))
    case = _flat(rows, snapshot=True)
    case.kw["block_size"] = 50
    R.run_case(case, tmp_path)
    modes = {m[0] for m in _book_modes(tmp_path / f"book_{case.seed}.aura")}
    assert modes == {2, 3}, modes


def _deep_sparse_book(levels: int, updates: int, rng) -> dict:
    """One message resting `levels` levels per side, 10 ticks apart, then one-level updates near the touch"""
    b = 10**8 - 10 * np.arange(levels)
    a = 10**8 + 5 + 10 * np.arange(levels)
    t = np.r_[np.zeros(2 * levels, np.int64), np.arange(1, updates + 1)]
    side = np.r_[np.zeros(levels, np.int8), np.ones(levels, np.int8), (np.arange(updates) % 2).astype(np.int8)]
    near = rng.integers(0, 20, updates)
    px = np.r_[b, a, np.where(np.arange(updates) % 2 == 0, 10**8 - 10 * near, 10**8 + 5 + 10 * near)]
    q = np.r_[np.ones(2 * levels, np.int64), rng.integers(0, 3, updates)]
    return {"t": t, "s": side, "p": px.astype(np.int64), "q": q}


def test_depth_view_cost_does_not_grow_with_resting_levels(tmp_path):
    """The guard for the depth view of a sparse deep book: 64,000 resting levels per side, 10 ticks apart, and
    20,000 one-level updates near the touch, read at depth 64, take about the time of the same book with 4,000
    levels (the old 256-tick window scanned every resting level per message: hundreds of times slower)."""
    import time
    rng = np.random.default_rng(11)
    times = {}
    for levels in (4_000, 64_000):
        tab = _deep_sparse_book(levels, 20_000, rng)
        path = tmp_path / f"deep_{levels}.aura"
        aura.write_book(path, tab, ts="t", side="s", price="p", qty="q", snapshot=False)
        aura.read(path, depth=64, threads=1)  # warm
        runs = []
        for _ in range(5):
            t0 = time.perf_counter()
            v = aura.read(path, depth=64, threads=1)
            runs.append(time.perf_counter() - t0)
        times[levels] = sorted(runs)[2]
        assert v["bid_px"].shape[1] == 64 and not np.isnan(v["bid_px"][-1]).any()
    ratio = times[64_000] / times[4_000]
    assert ratio < 3.0, times


# --------------------------------------------------------------------------------- instruction sets

def _variants() -> list[str]:
    import ctypes

    lib = aura._core.load_lib()
    lib.aura_isa_list.restype = ctypes.c_char_p
    return lib.aura_isa_list().decode().split(",")


def _digest(isa: str, out: Path, src: Path | None) -> dict:
    env = dict(os.environ)
    env["AURA_ISA"] = isa
    pkg = str(Path(aura.__file__).resolve().parent.parent)
    env["PYTHONPATH"] = pkg + os.pathsep + env.get("PYTHONPATH", "")
    res = subprocess.run([sys.executable, str(RIG), "isa-digest", str(out), str(src) if src else "-",
                          ",".join(map(str, ISA_SEEDS))], env=env, capture_output=True, text=True)
    assert res.returncode == 0, f"AURA_ISA={isa}: {res.stdout[-2000:]}\n{res.stderr[-4000:]}"
    got = json.loads(res.stdout.strip().splitlines()[-1])
    assert got["isa"] == isa
    return got["digests"]


def _same_digests(ref: dict, got: dict, what: str) -> None:
    diffs = [f"seed {s} {k}" for s in ref for k in ref[s] if ref[s][k] != got.get(s, {}).get(k)]
    assert not diffs, f"{what}: {len(diffs)} differ: {diffs[:10]}"


def test_isa_variants_identical(tmp_path):
    variants = _variants()
    assert variants[0] == "scalar"
    written = {v: _digest(v, tmp_path / v, None) for v in variants}
    for v in variants[1:]:
        _same_digests(written["scalar"], written[v], f"files and reads written with {v}")
    for w in variants:   # every file read under every other variant
        for r in variants:
            if r != w:
                _same_digests(written["scalar"], _digest(r, tmp_path / f"{w}-by-{r}", tmp_path / w),
                              f"written by {w}, read by {r}")


# -------------------------------------------------------------------------------- positive controls

def _seed_with(pred) -> G.Case:
    for s in FAST_SEEDS:
        c = G.make_case(s)
        if pred(c):
            return c
    raise AssertionError("no seed has the shape this control needs")


def test_control_rows_detects_one_changed_value(tmp_path):
    case = G.make_case(0)
    path = tmp_path / "c.aura"
    R.write_case(case, path)
    R.check_rows(case, path)
    case.table["q"] = case.table["q"].copy()
    case.table["q"][len(case.table["q"]) // 2] += 1
    with pytest.raises(AssertionError, match="rows: q row"):
        R.check_rows(case, path)


def _corrupt_best_bid(case: G.Case, at: int) -> list:
    """The messages with the event that set the best bid shown after message `at` given another quantity."""
    view = N.replay(case.messages[:at + 1], 1)[-1][0][0]
    assert view[0] != M
    msgs = [(c, list(ev)) for c, ev in case.messages]
    for m in range(at, -1, -1):
        for j in range(len(msgs[m][1]) - 1, -1, -1):
            s, p, q = msgs[m][1][j]
            if s == N.BID and p == view[0]:
                msgs[m][1][j] = (s, p, q - 1 if q > 1 else q + 1)
                return msgs
    raise AssertionError("no event set that level")


def test_control_depth_detects_one_wrong_quantity(tmp_path):
    case = _seed_with(lambda c: c.kind == "flat" and R.real_depth(c) >= 3 and len(c.messages) > 50)
    path = tmp_path / "c.aura"
    R.write_case(case, path)
    with R.CoreFile(path) as f:
        R.check_depth(case, path, f)
        at = next(i for i, (b, _a) in enumerate(N.replay(case.messages, 1)) if b[0][0] != M and i > 20)
        with pytest.raises(AssertionError, match=f"seed {case.seed} depth 1: message"):
            R.check_depth(case, path, f, messages=_corrupt_best_bid(case, at))


def test_control_blocks_detects_a_wrong_starting_book(tmp_path):
    """A wrong book carried over a block boundary is caught by the block-alone read and by the
    naive-free boundary check."""
    case = _seed_with(lambda c: c.kind == "flat" and 3 <= R.real_depth(c) <= 64 and c.kw["block_size"] <= 33
                      and len(c.messages) > 100)
    path = tmp_path / "c.aura"
    R.write_case(case, path)
    with R.CoreFile(path) as f:
        assert R.check_blocks(case, f) > 0
        p0 = f.block_rows[1][0]
        bad = _corrupt_best_bid(case, p0 - 1) if N.replay(case.messages[:p0], 1)[-1][0][0][0] != M else None
        if bad is not None:
            with pytest.raises(AssertionError, match="block"):
                R.check_blocks(case, f, messages=bad)
        # without the naive book: the end of block N with its best levels moved one tick away from the
        # best price, plus the first message of block N+1, must not match block N+1's first view
        tried = 0
        for b in range(1, f.nblocks):
            p0 = f.block_rows[b][0]
            if case.messages[p0][0]:
                continue   # a clearing snapshot drops the carried-over book, so the shift cannot show
            end = {n: v[-1].copy() for n, v in f.depth(b - 1, b, R.MAX_DEPTH).items()}
            first = f.depth(b, b + 1, R.MAX_DEPTH)
            for pre, step in (("bid", -1), ("ask", 1)):
                if end[pre + "_px"][0] != M:
                    end[pre + "_px"][0] += step
            start = N.NaiveBook()
            for side, pre in ((N.BID, "bid"), (N.ASK, "ask")):
                for px, q in zip(end[pre + "_px"].tolist(), end[pre + "_qty"].tolist()):
                    if px != M:
                        start.sides[side][px] = q
            if not start.sides[0] and not start.sides[1]:
                continue
            got = R.naive_arrays(N.replay([case.messages[p0]], R.MAX_DEPTH, start), R.MAX_DEPTH)
            with pytest.raises(AssertionError):
                R.compare_views({n: v[:1] for n, v in first.items()}, got, f"control: shifted level, block {b}")
            tried += 1
        assert tried > 0
        print(f"seed {case.seed}: shifted starting book caught at {tried} of {f.nblocks - 1} boundaries")


def test_control_window_detects_an_off_by_one_window(tmp_path):
    case = _seed_with(lambda c: c.kind == "flat" and len(c.messages) > 100 and R.real_depth(c) >= 2
                      and len(set(np.asarray(c.table["t"])[c.starts].tolist())) == len(c.messages))
    path = tmp_path / "c.aura"
    R.write_case(case, path)
    mts = np.asarray(case.table["t"])[case.starts]
    lo, hi = int(mts[40]), int(mts[80])
    got = aura.read(path, start=lo, end=hi, depth=4, as_float=False)
    views = N.replay(case.messages, 4)
    R.compare_views(got, R.naive_arrays(views[40:81], 4), "window")
    with pytest.raises(AssertionError):
        R.compare_views(got, R.naive_arrays(views[41:82], 4), "window shifted by one message")


def test_control_isa_compare_detects_a_different_file(tmp_path):
    case = G.make_case(ISA_SEEDS[0])
    a, b = tmp_path / "a.aura", tmp_path / "b.aura"
    R.write_case(case, a)
    case.kw["block_size"] = 16 if case.kw["block_size"] != 16 else 17
    R.write_case(case, b)
    da, db = R.digest_file(a, case), R.digest_file(b, case)
    _same_digests({0: da}, {0: dict(da)}, "same file")
    with pytest.raises(AssertionError, match="file"):
        _same_digests({0: da}, {0: db}, "other block size")
    assert da["rows"] == db["rows"]   # the rows are the same; the file and the per-block views are not


# ------------------------------------------------------------------------------------- larger sweep

@pytest.mark.skipif(not os.environ.get("AURA_BOOK_SWEEP"), reason="set AURA_BOOK_SWEEP=<number of seeds>")
def test_book_sweep(tmp_path):
    count = int(os.environ["AURA_BOOK_SWEEP"])
    procs = max(1, min(4, os.cpu_count() or 1))
    fails = R.sweep(100000, count, tmp_path, procs)
    assert not fails, (f"{len(fails)} of {count} seeds fail, first: {fails[:5]}; run one alone with "
                       f"PYTHONPATH=python python python/tests/book_rig.py sweep {fails[0][0]} 1 <scratch dir> 1")
