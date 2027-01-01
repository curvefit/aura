"""Targeted regression, cliff, hostile, and cross-ISA bit-exact tests for Finding F5
(Order Book Replay & Depth):

1. book_lvl_fused Pass 2+3 fusion, px_needed == 1 unlock (narrow/wide, empty sides,
   SIMD/scalar run tails, hostile out-of-range indices), 1-pass book_lvl_check,
   and mode-3 book_lvl_prev gallop + reusable scratch across blocks.
2. Depth views (depth 1..64): dirty-side cutoff memcpy, L1 & heap (>65536 levels)
   occupancy bitsets, direct as_float decimal conversion (scales 0..22 & |t| > 2^51),
   O(n) late-snapshot book_view1_arrays, and aura_replay_book_top dense/sparse walks.
3. Backtest replay & ARM64 NEON parity:
   - size_width == 64 && index_width == 16 (single-value & multi-value rsrc_rows,
     negative/zero sizes, mid-batch wipes, noout/out, levels_only).
   - aura_replay_book_changes with empty messages at start/middle/end of chunks.
   - aura_replay_book_at dense asks (>1024 asks/run, rbook_merge_sc), huge quiet gaps
     (rbook_count_before), non-monotonic clocks, clears, multi-block boundaries, A == 0 runs.
   - Inline aura_step / aura_step_levels / aura_step64 / aura_step64_levels / aura_stepv
     empty-side & below-best wipe O(1) cliff guard (C11 & C++17).
   - Explicit AURA_ISA=scalar vs AURA_ISA=neon bit-exact digest comparison across all paths.
"""
from __future__ import annotations

import ctypes
import hashlib
import json
import os
import subprocess
import sys
import time
from ctypes import POINTER, c_int32, c_int64, c_uint32, c_void_p
from pathlib import Path

import numpy as np
import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))

import aura  # noqa: E402
from aura import _core as C  # noqa: E402
import book_gen as G  # noqa: E402
import book_naive as N  # noqa: E402
import book_rig as R  # noqa: E402
import book_values as BV  # noqa: E402
import capi  # noqa: E402
from test_book_backtest import _all_at, _tops  # noqa: E402
from test_book_hostile import CORRUPT, book_file, const_lane, mutate, reads  # noqa: E402
from test_book_reference import _flat  # noqa: E402


def _make_flat(rows, block_size=1 << 16, snapshot=False, px_scale=0, q_scale=0):
    t, s, p, q = (np.array(c, np.int64) for c in zip(*[r[:4] for r in rows]))
    tab = {"t": t, "s": s.astype(np.int8), "p": p, "q": q}
    kw = {"ts": "t", "side": "s", "price": "p", "qty": "q", "block_size": block_size, "snapshot": False}
    if px_scale:
        tab["p"] = p.astype(np.float64) / (10.0 ** px_scale)
    if q_scale:
        tab["q"] = q.astype(np.float64) / (10.0 ** q_scale)
    if snapshot:
        tab["f"] = np.array([r[4] for r in rows], np.bool_)
        kw["snapshot"] = "f"
    msgs, starts = N.messages_from_rows(
        t.tolist(), s.tolist(), p.tolist(), q.tolist(),
        tab["f"].tolist() if snapshot else None,
    )
    return G.Case(-55, "flat", tab, kw, px_scale, q_scale, msgs, starts, {})


# ------------------------------------------------------------------ Item 1: book_lvl_fused / mode-3

def test_mode2_price1col_tails_empty_sides_and_wide(tmp_path):
    """Mode-2 1-col price read (px_needed == 1) with run lengths 0..15, empty bid/ask blocks,
    and both narrow (<= 65536) and wide (> 65536) level tables."""
    rows = []
    t = 0
    # Block 1: empty bid side (cnt0 == 0), varying ask run lengths 1..15
    for rlen in range(1, 16):
        t += 1
        for j in range(rlen):
            rows.append((t, 1, 200_000 + j * 2, 1 + (j % 5)))
    # Block 2: empty ask side (cnt1 == 0), varying bid run lengths 1..15
    for rlen in range(1, 16):
        t += 1
        for j in range(rlen):
            rows.append((t, 0, 199_900 - j * 2, 1 + (j % 5)))
    # Block 3: mixed two-sided runs 0..15 on each side
    for rlen in range(16):
        t += 1
        for j in range(rlen):
            rows.append((t, 0, 199_900 - j, 2))
        for j in range(15 - rlen):
            rows.append((t, 1, 200_000 + j, 3))

    path = tmp_path / "m2_narrow.aura"
    case = _make_flat(rows, block_size=16, px_scale=2, q_scale=1)
    R.write_case(case, path)
    p_only = aura.read(path, columns=["p"])["p"]
    full = aura.read(path)
    np.testing.assert_array_equal(p_only.view(np.uint64), full["p"].view(np.uint64))
    with R.CoreFile(path) as f:
        R.check_rows(case, path)
        R.check_depth(case, path, f)
        R.check_float_view(case, f)

    # Wide level table (T > 65536 -> 32-bit level indexes in mode-2)
    wrows = [(1, 0, 5_000_000 - k, 1 + (k % 3)) for k in range(35_000)]
    wrows += [(1, 1, 5_000_001 + k, 1 + (k % 3)) for k in range(35_000)]
    wrows += [(2, 0, 5_000_000 - (k * 7) % 35_000, k % 2) for k in range(200)]
    wrows += [(2, 1, 5_000_001 + (k * 11) % 35_000, k % 2) for k in range(200)]
    wpath = tmp_path / "m2_wide.aura"
    wcase = _make_flat(wrows, block_size=16)
    R.write_case(wcase, wpath)
    wp_only = aura.read(wpath, columns=["p"])["p"]
    wfull = aura.read(wpath)
    np.testing.assert_array_equal(wp_only, wfull["p"])
    with R.CoreFile(wpath) as f:
        # Also tests heap occupancy bitset fallback (T > 65536) at depth=8 and depth=64!
        R.check_depth(wcase, wpath, f)


def test_mode2_hostile_oob_rejected_on_price1col_and_depth():
    """Hostile out-of-range bid/ask index in a mode-2 block (exact boundary cnt0, cnt1, -1)
    must fail with AURA_ERR_CORRUPT on 1-col price reads (px_needed == 1), qty reads, and depth."""
    data, px, _ = book_file(msgs=40, block=8, seed=7)
    b1 = capi.parse(data, 2)["blocks"][1]["bytes"]
    sec = capi.book_section(b1, 2, 1)
    assert sec["mode"] == 2
    ts_end = capi.lane_end(b1, sec["end"])
    px_end = capi.lane_end(b1, ts_end)
    cnt0, cnt1 = sec["groups"][0]["cnt"], sec["groups"][1]["cnt"]
    for v in (-1, cnt0, cnt1, max(cnt0, cnt1) + 1):
        bad = mutate(data, 1, lambda raw, a=ts_end, z=px_end, val=v: raw[:a] + const_lane(val) + raw[z:])
        assert reads(bad, len(px)) == [CORRUPT, CORRUPT, CORRUPT], f"v={v} cnt0={cnt0} cnt1={cnt1}"


def test_mode3_prev_gallop_and_reusable_scratch(tmp_path):
    """Multi-block mode-3 book (explicitly verified blocks_mode3 >= 3) with varying snapshot sizes,
    gaps, and repeats across blocks exercising book_lvl_prev gallop search and reusable scratch."""
    rng = np.random.default_rng(19)
    n_msgs = 360
    lv_b = 50_000 - 3 * np.arange(60, dtype=np.int64)
    lv_a = 50_001 + 3 * np.arange(60, dtype=np.int64)
    on_b = rng.random(60) < 0.6
    on_a = rng.random(60) < 0.6
    rows = []
    for m in range(n_msgs):
        # Slowly evolving snapshots with occasional large gaps -> forces mode-3 prev encoding
        on_b ^= rng.random(60) < 0.03
        on_a ^= rng.random(60) < 0.03
        if m % 50 == 25:
            # Large gap jump (few active levels at edges) to exercise gallop search
            sel_b = [0, 58, 59]
            sel_a = [0, 58, 59]
        else:
            sel_b = np.flatnonzero(on_b).tolist() or [0]
            sel_a = np.flatnonzero(on_a).tolist() or [0]
        for idx in sel_b:
            rows.append((m, 0, int(lv_b[idx]), 1 + ((m + idx) % 11), True))
        for idx in sel_a:
            rows.append((m, 1, int(lv_a[idx]), 1 + ((m + idx) % 11), True))

    path = tmp_path / "m3_gallop.aura"
    case = _make_flat(rows, block_size=60, snapshot=True)
    R.write_case(case, path)
    # Confirm we actually produced mode-3 blocks!
    raw = path.read_bytes()
    parsed = capi.parse(raw, 2)
    modes = [capi.book_section(b["bytes"], 2, 1)["mode"] for b in parsed["blocks"]]
    assert modes.count(3) >= 3, f"expected >= 3 mode-3 blocks, got modes={modes}"
    np.testing.assert_array_equal(aura.read(path, columns=["p"])["p"], aura.read(path)["p"])
    with R.CoreFile(path) as f:
        R.check_rows(case, path)
        R.check_depth(case, path, f)


# ------------------------------------------------------------------ Item 2: depth views, float scales, view1

def test_depth_dirty_side_cutoff_and_late_snapshot_view1(tmp_path):
    """Exercises bid_dirty/ask_dirty memcpy (single-sided deltas & updates strictly beyond
    last0/last1), snapshot clears inside/outside cutoff, occupancy bitset at depth=2/8/64,
    and late-snapshot book_view1_arrays across many RA_STRIPs."""
    rng = np.random.default_rng(42)
    rows = []
    # Message 0: deep resting book (80 bids, 80 asks)
    for k in range(80):
        rows.append((0, 0, 10_000 - k, 10 + (k % 7), True))
        rows.append((0, 1, 10_001 + k, 10 + (k % 7), True))
    # Messages 1..600: mostly single-sided + deep updates beyond depth 8 and 64
    for m in range(1, 601):
        kind = m % 6
        if kind == 0:
            # bid-only update deep behind best (ask untouched -> ask_dirty == 0!)
            rows.append((m, 0, 10_000 - int(rng.integers(20, 80)), int(rng.integers(0, 15)), False))
        elif kind == 1:
            # ask-only update near best (bid untouched -> bid_dirty == 0!)
            rows.append((m, 1, 10_001 + int(rng.integers(0, 5)), int(rng.integers(0, 15)), False))
        elif kind == 2:
            # bid-only best wipe + refill
            rows.append((m, 0, 10_000, 0, False))
            rows.append((m, 0, 10_000 - int(rng.integers(1, 4)), int(rng.integers(1, 20)), False))
        elif kind == 3:
            # both sides deep beyond depth=8 (neither top-8 changes!)
            rows.append((m, 0, 10_000 - int(rng.integers(15, 75)), int(rng.integers(1, 10)), False))
            rows.append((m, 1, 10_001 + int(rng.integers(15, 75)), int(rng.integers(1, 10)), False))
        elif kind == 4:
            # ask-only wipe at depth 0..2
            rows.append((m, 1, 10_001 + int(rng.integers(0, 3)), 0, False))
        else:
            # both sides touch top
            rows.append((m, 0, 10_000, int(rng.integers(1, 20)), False))
            rows.append((m, 1, 10_001, int(rng.integers(1, 20)), False))
    # Late snapshot inside the same block (exercises book_view1_arrays cend caching + clears)
    for k in range(30):
        rows.append((601, 0, 9_990 - 2 * k, 5, True))
        rows.append((601, 1, 10_010 + 2 * k, 6, True))
    for m in range(602, 650):
        rows.append((m, m & 1, (9_990 if (m & 1) == 0 else 10_010), 1 + (m % 9), False))

    path = tmp_path / "depth_dirty.aura"
    case = _make_flat(rows, block_size=1024, snapshot=True, px_scale=2, q_scale=3)
    R.write_case(case, path)
    with R.CoreFile(path) as f:
        for k in (1, 2, 8, 64):
            for as_f in (False, True):
                got = f.depth(0, f.nblocks, k, as_float=as_f)
                want = R.naive_arrays(N.replay(case.messages, k), k)
                if not as_f:
                    for col in ("bid_px", "bid_qty", "ask_px", "ask_qty"):
                        np.testing.assert_array_equal(got[col], want[col], err_msg=f"k={k} col={col}")
                else:
                    for col, sc, is_px in (
                        ("bid_px", f.px_scale, True), ("ask_px", f.px_scale, True),
                        ("bid_qty", f.q_scale, False), ("ask_qty", f.q_scale, False),
                    ):
                        w = want[col].astype(np.float64) / (10.0 ** sc)
                        if is_px:
                            w = np.where(want[col] == N.MISSING_PX, np.nan, w)
                        # Compare NaN locations and exact bit patterns for finite values
                        np.testing.assert_array_equal(np.isnan(got[col]), np.isnan(w), err_msg=f"k={k} col={col}")
                        fin = ~np.isnan(w)
                        np.testing.assert_array_equal(
                            got[col][fin].view(np.uint64), w[fin].view(np.uint64),
                            err_msg=f"bit mismatch k={k} col={col}",
                        )


def test_depth_empty_level_block_as_float(tmp_path):
    """A wide book with a block of all-empty messages (T == 0, end0 == 0, tab_f64 == NULL)
    read at depth=1, 2, 8 with as_float=False and as_float=True (zero NULL pointer-offset UB)."""
    n = 32
    bp0, bq0 = np.full(n, np.nan), np.full(n, np.nan)
    bp1, bq1 = np.full(n, np.nan), np.full(n, np.nan)
    ap0, aq0 = np.full(n, np.nan), np.full(n, np.nan)
    ap1, aq1 = np.full(n, np.nan), np.full(n, np.nan)
    # Block 0 (0..15): active book, cleared on message 15 (size 0); Block 1 (16..31): all empty (T == 0!)
    bp0[:15], bq0[:15] = 100.0, 5.0
    bp1[:15], bq1[:15] = 99.0, 4.0
    ap0[:15], aq0[:15] = 101.0, 6.0
    ap1[:15], aq1[:15] = 102.0, 3.0
    tab = {
        "ts": np.arange(n, dtype=np.int64),
        "bid_0_price": bp0, "bid_0_size": bq0,
        "bid_1_price": bp1, "bid_1_size": bq1,
        "ask_0_price": ap0, "ask_0_size": aq0,
        "ask_1_price": ap1, "ask_1_size": aq1,
    }
    path = tmp_path / "empty_t0.aura"
    aura.write(path, tab, fold=True, block_size=16)
    sec1 = capi.book_section(capi.parse(path.read_bytes(), 2)["blocks"][1]["bytes"], 2, 1)
    assert sec1["groups"][0]["cnt"] == 0 and sec1["groups"][1]["cnt"] == 0
    for k in (1, 2, 8):
        d_i = aura.read(path, depth=k, as_float=False)
        d_f = aura.read(path, depth=k, as_float=True)
        for side in ("bid", "ask"):
            assert np.all(d_i[f"{side}_px"][16:] == np.iinfo(np.int64).min)
            assert np.all(d_i[f"{side}_qty"][16:] == 0)
            assert np.all(np.isnan(d_f[f"{side}_px"][16:]))
            assert np.all(d_f[f"{side}_qty"][16:] == 0.0)


@pytest.mark.parametrize("scale", [0, 1, 2, 8, 12, 18])
def test_depth_as_float_bit_exact_extreme_ticks_and_scales(scale):
    """Bit-exact float64 parity for ticks / 10**scale across scales 0..18 including |t| > 2^51
    (rounding boundaries where FMA/recip approximations diverge from IEEE-754 double div)."""
    ticks = np.array([
        0, 1, 3, 7, 10, 999_999,
        (1 << 51) + 1, (1 << 52) + 3, (1 << 53) - 1, (1 << 53) + 1, (1 << 53) + 3,
        (1 << 60) + 1234567, (1 << 62) - 19,
    ], dtype=np.int64)
    # Build two-sided book via low-level schema so we can set exact decimal scale 0..22
    n_lvl = len(ticks)
    S = capi.schema([
        dict(name="ts", kind=0),
        dict(name="px", kind=1, scale=scale, axis=1, op=10, cm=5),
        dict(name="qty", kind=1, scale=scale, axis=1, op=11, ra=1, cm=5),
    ], num_groups=2, key_mode=1, block_target=16)
    msgs = 10
    px_list, qty_list, gc0, gc1 = [], [], [], []
    for m in range(msgs):
        # bids: sorted descending positive ticks; asks: shifted larger positive ticks
        b = [int(ticks[(m + j) % n_lvl]) + 1000 for j in range(4)]
        a = [int(ticks[(m + j) % n_lvl]) + 2000 for j in range(4)]
        px_list.extend(sorted(set(b), reverse=True))
        nb = len(set(b))
        px_list.extend(sorted(set(a)))
        na = len(set(a))
        qty_list.extend([int(ticks[(m + j) % n_lvl]) for j in range(nb + na)])
        gc0.append(nb)
        gc1.append(na)
    rc, data, _ = capi.write(S, [(
        msgs, len(px_list),
        [np.array(gc0, np.int64), np.array(gc1, np.int64)],
        [
            (np.arange(msgs, dtype=np.int64), None, False),
            (np.array(px_list, np.int64), None, False),
            (np.array(qty_list, np.int64), None, False),
        ],
    )])
    assert rc == 0
    f = capi.File(data)
    assert f.rc == 0
    try:
        p10 = float(10 ** scale)
        for k in (1, 4):
            bi = [np.zeros((msgs, k), np.int64) for _ in range(4)]
            bf = [np.zeros((msgs, k), np.float64) for _ in range(4)]
            assert capi.L.aura_file_read_depth_ex(
                f.f, 0, capi.L.aura_file_num_blocks(f.f), k, 0, None, None,
                *[c_void_p(a.ctypes.data) for a in bi], 1, 1,
            ) == 0
            assert capi.L.aura_file_read_depth_ex(
                f.f, 0, capi.L.aura_file_num_blocks(f.f), k, 1, None, None,
                *[c_void_p(a.ctypes.data) for a in bf], 1, 1,
            ) == 0
            for idx, is_px in ((0, True), (1, False), (2, True), (3, False)):
                want = bi[idx].astype(np.float64) / p10
                if is_px:
                    want = np.where(bi[idx] == N.MISSING_PX, np.nan, want)
                np.testing.assert_array_equal(np.isnan(bf[idx]), np.isnan(want))
                fin = ~np.isnan(want)
                np.testing.assert_array_equal(
                    bf[idx][fin].view(np.uint64), want[fin].view(np.uint64),
                    err_msg=f"scale={scale} k={k} idx={idx}",
                )
    finally:
        f.close()


# ------------------------------------------------------------------ Item 3 & 4: Backtest replay & inline step

def test_backtest_w64_iw16_single_and_multi_value(tmp_path):
    """64-bit sizes with 16-bit indexes (crypto >2^32 sizes, negative/zero wipes, mid-batch
    best wipes, both single-value rarr_rows and 3-value rsrc_rows with sources)."""
    rng = np.random.default_rng(77)
    big = 1 << 34
    rows = []
    # Single-value 64-bit sizes with frequent best hits, mid-batch wipes, and empty sides
    for m in range(250):
        n_r = int(rng.integers(1, 14))
        for _ in range(n_r):
            side = int(rng.integers(0, 2))
            px = (500 - int(rng.integers(0, 12))) if side == 0 else (501 + int(rng.integers(0, 12)))
            r = rng.random()
            q = 0 if r < 0.35 else (big + int(rng.integers(1, 1 << 20)))
            rows.append((m, side, px, q))
    path = tmp_path / "w64_1v.aura"
    case = _make_flat(rows, block_size=64)
    R.write_case(case, path)
    rep = aura.read(path, replay=True)
    assert all(b["index"].dtype == np.uint16 and b["size"].dtype == np.int64 for b in rep["blocks"])
    with R.CoreFile(path) as f:
        R.check_replay(case, path, f)
        R.check_step(f, path, "w64_1v")

    # Multi-value (3 values: 64-bit size, 32-bit count, 64-bit extra) with 16-bit indexes
    msgs = []
    for m in range(180):
        ev = []
        for _ in range(int(rng.integers(1, 12))):
            side = int(rng.integers(0, 2))
            px = (200 - int(rng.integers(0, 10))) if side == 0 else (201 + int(rng.integers(0, 10)))
            r = rng.random()
            v0 = 0 if r < 0.35 else (big + int(rng.integers(1, 10000)))
            v1 = int(rng.integers(0, 500))
            v2 = (1 << 41) + int(rng.integers(0, 10000))
            ev.append((side, px, (v0, v1, v2)))
        msgs.append((m, m % 45 == 0, ev))
    mv_case = {"seed": -55, "nv": 3, "kinds": [], "messages": msgs, "block": 48, "per_row": False}
    mv_path = tmp_path / "w64_mv.aura"
    BV.write_case(mv_case, mv_path)
    mv_rep = aura.read(mv_path, replay=True)
    assert all(b["index"].dtype == np.uint16 and b["values"]["qty"].dtype == np.int64 for b in mv_rep["blocks"])
    BV.check_case(mv_case, mv_path)


def test_changes_empty_messages_w32_and_w64(tmp_path):
    """aura_replay_book_changes with empty messages at start, middle, and end of a chunk,
    both levels_only=False/True and both w64=0 and w64=1."""
    for scale_q in (1.0, float(1 << 34)):
        n = 60
        px = np.full(n, 100.0)
        q = np.array([(2 + (i % 5)) * scale_q for i in range(n)], dtype=np.float64)
        # Empty messages at start (0..2), middle (15..20), and end (55..59)
        for sl in (slice(0, 3), slice(15, 21), slice(55, 60)):
            px[sl] = np.nan
            q[sl] = np.nan
        q[14] = 0.0
        tab = {"ts": np.arange(n, dtype=np.int64)}
        for side, sgn in (("bid", -1), ("ask", 1)):
            for i in range(2):
                tab[f"{side}_{i}_price"] = px + (50 if side == "ask" else 0) + sgn * i
                tab[f"{side}_{i}_size"] = q.copy()
        lv = [[(int(p), float(s)), (int(p) - 1, float(s))] if not np.isnan(p) else [None, None] for p, s in zip(px, q)]
        la = [[(int(p) + 50, float(s)), (int(p) + 51, float(s))] if not np.isnan(p) else [None, None] for p, s in zip(px, q)]
        case = G.Case(-56, "wide", tab, {"block_size": 64}, 0, 0, N.messages_from_wide(lv, la), list(range(n)), {})
        path = tmp_path / f"empty_chg_{int(scale_q > 1)}.aura"
        R.write_case(case, path)
        with R.CoreFile(path) as f:
            R.check_replay(case, path, f)
        rep = aura.read(path, replay=True)
        gr = rep["group_rows"].tolist()
        msg_of_row = np.repeat(np.arange(n), gr)
        for lvl_only in (False, True):
            book = aura.ReplayBook(rep)
            r = book.changes(4096, levels_only=lvl_only)
            assert r["done"] == sum(gr)
            assert r["group"].tolist() == msg_of_row[r["row"]].tolist()


def test_replay_at_dense_quiet_gap_nonmono_clears_multiblock(tmp_path):
    """aura_replay_book_at covering: dense asks (>2000 asks in one run -> rbook_merge_sc),
    huge quiet gap (>5000 asks before next message -> rbook_count_before), clears (mm == 0),
    multi-block boundaries, A == 0 runs, and non-monotonic message clocks."""
    rng = np.random.default_rng(101)
    rows = []
    times_m = []
    t = 1000
    for m in range(120):
        if m == 40:
            t += 10_000  # huge quiet gap
        elif m == 80:
            t += 5_000   # second quiet gap across a block boundary
        else:
            t += int(rng.integers(0, 4))
        times_m.append(t)
        is_snap = (m == 0 or m == 60)
        if is_snap:
            for k in range(10):
                rows.append((t, 0, 500 - k, 10 + k, True))
                rows.append((t, 1, 501 + k, 10 + k, True))
        else:
            side = int(rng.integers(0, 2))
            px = (500 - int(rng.integers(0, 6))) if side == 0 else (501 + int(rng.integers(0, 6)))
            rows.append((t, side, px, int(rng.integers(0, 20)), False))

    path = tmp_path / "at_cliffs.aura"
    case = _make_flat(rows, block_size=32, snapshot=True)
    R.write_case(case, path)
    rep = aura.read(path, replay=True)
    assert len(rep["blocks"]) >= 3
    clock = rep["columns"]["t"]

    # Reference top after every message
    naive = R.naive_arrays(N.replay(case.messages, 1), 1)
    want_m = [
        (None if int(naive["bid_px"][m, 0]) == N.MISSING_PX else int(naive["bid_px"][m, 0]),
         int(naive["bid_qty"][m, 0]),
         None if int(naive["ask_px"][m, 0]) == N.MISSING_PX else int(naive["ask_px"][m, 0]),
         int(naive["ask_qty"][m, 0]))
        for m in range(len(case.messages))
    ]
    none = (None, 0, None, 0)

    def ref_at(clk, asks):
        # Running max of clk (definition of aura_replay_book_at on non-monotonic clocks)
        pm = np.maximum.accumulate(np.asarray(clk, np.int64))
        idx = np.searchsorted(pm, asks, side="right") - 1
        return [none if i < 0 else want_m[int(i)] for i in idx]

    # 1. Dense 1-tick grid covering both quiet gaps (15,000+ asks, >2000 asks/run, multi-block)
    dense_asks = np.arange(clock[0] - 5, clock[-1] + 10, 1, dtype=np.int64)
    got_dense = _all_at(rep, aura.ReplayBook(rep), clock, dense_asks)
    assert got_dense == ref_at(clock, dense_asks)

    # 2. Sparse asks with A == 0 runs (only 3 asks near the very end)
    sparse_asks = np.array([clock[-5], clock[-1], clock[-1] + 100], dtype=np.int64)
    assert _all_at(rep, aura.ReplayBook(rep), clock, sparse_asks) == ref_at(clock, sparse_asks)

    # 3. Non-monotonic clock (retrograde timestamps)
    nm_clock = clock.copy()
    nm_clock[10] = nm_clock[9] - 5
    nm_clock[50] = nm_clock[49] - 5000
    assert _all_at(rep, aura.ReplayBook(rep), nm_clock, dense_asks[::7]) == ref_at(nm_clock, dense_asks[::7])


def _book_top(book: aura.ReplayBook, d: int) -> dict[str, np.ndarray]:
    lib = book._h.lib
    fn = lib.aura_replay_book_top
    fn.argtypes = [c_void_p, c_int32, c_void_p, c_void_p, c_void_p, c_void_p]
    fn.restype = c_int32
    bp = np.empty(d, np.int64)
    bq = np.empty(d, np.int64)
    ap = np.empty(d, np.int64)
    aq = np.empty(d, np.int64)
    rc = fn(book._bk, d, bp.ctypes.data, bq.ctypes.data, ap.ctypes.data, aq.ctypes.data)
    assert rc == 0, f"aura_replay_book_top failed: {rc}"
    return {"bid_px": bp, "bid_qty": bq, "ask_px": ap, "ask_qty": aq}


def test_replay_top_dense_and_sparse_w32_and_w64(tmp_path):
    """aura_replay_book_top at depth=1, 8, 64 on both dense (k+1 resting) and sparse (>16 empty
    gap exercising NEON 16-wide skip) books, for both 32-bit and 64-bit sizes."""
    for big in (0, 1 << 35):
        rows = []
        # Dense cluster near best + sparse levels spaced by 25 empty levels
        for k in range(8):
            rows.append((1, 0, 50_000 - k, big + 1 + k))
            rows.append((1, 1, 50_001 + k, big + 1 + k))
        for k in range(1, 40):
            rows.append((1, 0, 50_000 - 8 - 25 * k, big + 10 + k))
            rows.append((1, 1, 50_001 + 8 + 25 * k, big + 10 + k))
        # Wipe a few levels to create extra gaps
        rows += [(2, 0, 50_000 - 3, 0), (2, 1, 50_001 + 2, 0), (2, 0, 50_000 - 8 - 50, 0)]
        path = tmp_path / f"top_{int(big > 0)}.aura"
        case = _make_flat(rows, block_size=16)
        R.write_case(case, path)
        rep = aura.read(path, replay=True)
        book = aura.ReplayBook(rep)
        while book.messages(10)["done"]:
            pass
        want = R.naive_arrays(N.replay(case.messages, 64), 64)
        for d in (1, 8, 64):
            top = _book_top(book, d)
            for col in ("bid_px", "bid_qty", "ask_px", "ask_qty"):
                w = want[col][-1, :d]
                g = top[col]
                if "px" in col:
                    w = np.where(w == N.MISSING_PX, np.iinfo(np.int64).min, w)
                np.testing.assert_array_equal(g, w, err_msg=f"big={big} d={d} col={col}")


def test_inline_step_empty_side_and_below_best_cliff(tmp_path):
    """Inline aura_step / aura_step_levels / aura_step64 / aura_step64_levels / aura_stepv
    compiled as C11 and C++17: empty-side and below-best zero-size wipes on 50,000 levels
    must be O(1) per row and match reference state."""
    src = tmp_path / "step_cliff.c"
    src.write_text(r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "aura.h"

int main(void) {
    const int64_t nb = 25000, nt = 50000;
    const int64_t reps = 40000;
    uint32_t *bk32 = (uint32_t *)calloc((size_t)(nt + 1), sizeof(uint32_t));
    int64_t  *bk64 = (int64_t  *)calloc((size_t)(nt + 1), sizeof(int64_t));
    int32_t  *src  = (int32_t  *)malloc((size_t)(nt + 1) * sizeof(int32_t));
    uint32_t *val0 = (uint32_t *)calloc((size_t)(reps + 8), sizeof(uint32_t));
    if (!bk32 || !bk64 || !src || !val0) return 2;
    for (int64_t k = 0; k <= nt; k++) src[k] = -1;

    AuraStep s32 = {bk32, nt, nt, 0, 0, nb, nt};
    AuraStep s32l = {bk32, nt, nt, 0, 0, nb, nt};
    AuraStep64 s64 = {bk64, nt, nt, 0, 0, nb, nt};
    AuraStep64 s64l = {bk64, nt, nt, 0, 0, nb, nt};
    AuraStepV sv = {src, val0 + 1, nt, nt, -1, -1, nb, nt, 0};

    /* 1. Empty-side zero wipes on 50,000 levels: previously O(reps * nb) = 1e9 steps */
    for (int64_t i = 0; i < reps; i++) {
        uint32_t b = (uint32_t)(i % (nb - 1));
        uint32_t a = (uint32_t)(nb + (i % (nb - 1)));
        aura_step(&s32, b, 0);        aura_step(&s32, a, 0);
        aura_step_levels(&s32l, b, 0); aura_step_levels(&s32l, a, 0);
        aura_step64(&s64, b, 0);      aura_step64(&s64, a, -5);
        aura_step64_levels(&s64l, b, -1); aura_step64_levels(&s64l, a, 0);
        aura_stepv(&sv, b, 0, i);     aura_stepv(&sv, a, 0, i);
    }
    if (s32.bid != nt || s32.ask != nt || s32.bid_size != 0 || s32.ask_size != 0) return 10;
    if (s32l.bid != nt || s32l.ask != nt) return 11;
    if (s64.bid != nt || s64.ask != nt || s64.bid_size != 0 || s64.ask_size != 0) return 12;
    if (s64l.bid != nt || s64l.ask != nt) return 13;
    if (sv.bid != nt || sv.ask != nt || sv.bid_src != -1 || sv.ask_src != -1) return 14;

    /* 2. Rest deep at nb-1 and nt-1, then issue below-best zero wipes */
    val0[1 + reps] = 77;
    aura_step(&s32, (uint32_t)(nb - 1), 77);       aura_step(&s32, (uint32_t)(nt - 1), 88);
    aura_step_levels(&s32l, (uint32_t)(nb - 1), 77); aura_step_levels(&s32l, (uint32_t)(nt - 1), 88);
    aura_step64(&s64, (uint32_t)(nb - 1), 77);     aura_step64(&s64, (uint32_t)(nt - 1), 88);
    aura_step64_levels(&s64l, (uint32_t)(nb - 1), 77); aura_step64_levels(&s64l, (uint32_t)(nt - 1), 88);
    aura_stepv(&sv, (uint32_t)(nb - 1), 1, reps);  aura_stepv(&sv, (uint32_t)(nt - 1), 1, reps);

    for (int64_t i = 0; i < reps; i++) {
        uint32_t b = (uint32_t)(i % (nb - 1));
        uint32_t a = (uint32_t)(nb + (i % (nb - 1)));
        aura_step(&s32, b, 0);        aura_step(&s32, a, 0);
        aura_step_levels(&s32l, b, 0); aura_step_levels(&s32l, a, 0);
        aura_step64(&s64, b, -3);     aura_step64(&s64, a, 0);
        aura_step64_levels(&s64l, b, 0); aura_step64_levels(&s64l, a, -2);
        aura_stepv(&sv, b, 0, i);     aura_stepv(&sv, a, 0, i);
    }
    if (s32.bid != nb - 1 || s32.ask != nt - 1 || s32.bid_size != 77 || s32.ask_size != 88) return 20;
    if (s32l.bid != nb - 1 || s32l.ask != nt - 1) return 21;
    if (s64.bid != nb - 1 || s64.ask != nt - 1 || s64.bid_size != 77 || s64.ask_size != 88) return 22;
    if (s64l.bid != nb - 1 || s64l.ask != nt - 1) return 23;
    if (sv.bid != nb - 1 || sv.ask != nt - 1 || sv.bid_src != reps || sv.ask_src != reps) return 24;

    /* 3. Wipe actual bests -> must empty back to nt */
    aura_step(&s32, (uint32_t)(nb - 1), 0); aura_step(&s32, (uint32_t)(nt - 1), 0);
    aura_step64(&s64, (uint32_t)(nb - 1), 0); aura_step64(&s64, (uint32_t)(nt - 1), -1);
    aura_stepv(&sv, (uint32_t)(nb - 1), 0, 0); aura_stepv(&sv, (uint32_t)(nt - 1), 0, 0);
    if (s32.bid != nt || s32.ask != nt || s32.bid_size != 0 || s32.ask_size != 0) return 30;
    if (s64.bid != nt || s64.ask != nt || s64.bid_size != 0 || s64.ask_size != 0) return 31;
    if (sv.bid != nt || sv.ask != nt || sv.bid_src != -1 || sv.ask_src != -1) return 32;

    free(bk32); free(bk64); free(src); free(val0);
    return 0;
}
''')
    here = Path(__file__).resolve().parent
    inc_path = None if os.name == "nt" else next(
        (c for c in (here.parent.parent / "csrc", C._find_csrc()) if c and (c / "aura.h").is_file()), None
    )
    if inc_path is None:
        pytest.skip("csrc/aura.h unavailable (out-of-tree or Windows test run)")
    inc = str(inc_path)
    built = 0
    for lang, cc, std in (("c", os.environ.get("CC", "cc"), "-std=c11"),
                          ("c++", os.environ.get("CXX", "c++"), "-std=c++17")):
        exe = tmp_path / f"step_cliff_{lang.replace('+', 'p')}"
        try:
            subprocess.check_call([cc, "-O3", std, "-Wall", "-Wextra", "-Werror", f"-I{inc}", "-x", lang, str(src), "-o", str(exe)])
        except FileNotFoundError:
            assert lang != "c", f"C compiler {cc!r} not found"
            continue
        built += 1
        t0 = time.monotonic()
        subprocess.check_call([str(exe)])
        elapsed = time.monotonic() - t0
        assert elapsed < 2.0, f"{lang} empty/below-best wipe cliff regressed: {elapsed:.2f}s"
    assert built >= 1


def test_cross_isa_scalar_vs_active_bit_exact(tmp_path):
    """Explicit bit-exact parity between AURA_ISA=scalar and every available SIMD ISA
    across mode-2, mode-3, depth=1/8/64 (i64 & f64), w32 & w64 replay, changes, at, top,
    and multi-value rsrc_rows."""
    lib = C.load_lib()
    isa_list_fn = lib.aura_isa_list
    isa_list_fn.restype = ctypes.c_char_p
    isas = [x for x in isa_list_fn().decode().split(",") if x]
    if len(isas) < 2:
        pytest.skip(f"only one ISA available: {isas}")

    # Build 3 diverse fixtures once
    rng = np.random.default_rng(314)
    # Fixture A: deep realistic mode-2 book with snapshots, single-sided updates, quiet gap
    rows_a = []
    t = 1000
    for k in range(80):
        rows_a.append((t, 0, 10_000 - k, 1 + k % 9, True))
        rows_a.append((t, 1, 10_001 + k, 1 + k % 9, True))
    for m in range(1, 300):
        t += 5000 if m == 150 else int(rng.integers(0, 3))
        if m == 220:
            for k in range(40):
                rows_a.append((t, 0, 9995 - 2 * k, 3 + k % 5, True))
                rows_a.append((t, 1, 10005 + 2 * k, 3 + k % 5, True))
        else:
            side = int(rng.integers(0, 2))
            for _ in range(int(rng.integers(1, 6))):
                px = (10_000 - int(rng.integers(0, 80))) if side == 0 else (10_001 + int(rng.integers(0, 80)))
                q = 0 if rng.random() < 0.2 else int(rng.integers(1, 50))
                rows_a.append((t, side, px, q, False))
    p_a = tmp_path / "isa_a.aura"
    R.write_case(_make_flat(rows_a, block_size=64, snapshot=True, px_scale=2, q_scale=3), p_a)

    # Fixture B: 64-bit sizes + 16-bit indexes + 3 value columns (rsrc_rows)
    big = 1 << 35
    msgs_b = []
    for m in range(150):
        ev = []
        for _ in range(int(rng.integers(1, 10))):
            side = int(rng.integers(0, 2))
            px = (500 - int(rng.integers(0, 12))) if side == 0 else (501 + int(rng.integers(0, 12)))
            v0 = 0 if rng.random() < 0.35 else (big + int(rng.integers(1, 1000)))
            ev.append((side, px, (v0, int(rng.integers(0, 50)), big + m)))
        msgs_b.append((m, m % 50 == 0, ev))
    p_b = tmp_path / "isa_b.aura"
    BV.write_case({"seed": -57, "nv": 3, "kinds": [], "messages": msgs_b, "block": 40, "per_row": False}, p_b)

    worker = r'''
import ctypes, hashlib, json, sys, numpy as np
sys.path.insert(0, sys.argv[1])
import aura

p_a, p_b = sys.argv[2], sys.argv[3]
out = {}

def h_dict(d):
    h = hashlib.sha256()
    for k in sorted(d):
        v = d[k]
        if isinstance(v, np.ndarray):
            h.update(k.encode())
            h.update(np.ascontiguousarray(v).view(np.uint8).tobytes())
    return h.hexdigest()

out["a_px1"] = h_dict(aura.read(p_a, columns=["p"]))
out["a_full"] = h_dict(aura.read(p_a))
for d in (1, 8, 64):
    for f in (False, True):
        out[f"a_d{d}_f{int(f)}"] = h_dict(aura.read(p_a, depth=d, as_float=f))

for tag, path in (("a", p_a), ("b", p_b)):
    rep = aura.read(path, replay=True)
    for mode in ("msg", "chg0", "chg1", "top64"):
        bk = aura.ReplayBook(rep)
        h = hashlib.sha256()
        if mode == "msg":
            while True:
                r = bk.messages(37)
                if r["done"] == 0: break
                h.update(h_dict(r).encode())
        elif mode in ("chg0", "chg1"):
            while True:
                r = bk.changes(73, levels_only=(mode == "chg1"))
                if r["done"] == 0: break
                h.update(h_dict(r).encode())
        else:
            bk.messages(25)
            lib = bk._h.lib
            fn = lib.aura_replay_book_top
            fn.argtypes = [ctypes.c_void_p, ctypes.c_int32, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p]
            fn.restype = ctypes.c_int32
            bp, bq, ap, aq = (np.empty(64, np.int64) for _ in range(4))
            assert fn(bk._bk, 64, bp.ctypes.data, bq.ctypes.data, ap.ctypes.data, aq.ctypes.data) == 0
            h.update(h_dict({"bp": bp, "bq": bq, "ap": ap, "aq": aq}).encode())
        out[f"{tag}_{mode}"] = h.hexdigest()
    # aura_replay_book_at on clock
    if "t" in rep["columns"]:
        clk = rep["columns"]["t"]
        asks = np.arange(clk[0] - 2, clk[-1] + 5, 3, dtype=np.int64)
        bk = aura.ReplayBook(rep)
        h = hashlib.sha256()
        pos = 0
        while pos < len(asks):
            r = bk.at(clk, asks[pos:pos + 257])
            h.update(h_dict(r).encode())
            pos += len(r["bid_index"])
        out[f"{tag}_at"] = h.hexdigest()

print(json.dumps(out))
'''
    py_root = str(Path(aura.__file__).resolve().parent.parent)
    digests = {}
    for isa_name in isas:
        env = dict(os.environ, AURA_ISA=isa_name)
        raw = subprocess.check_output([sys.executable, "-c", worker, py_root, str(p_a), str(p_b)], env=env, text=True)
        digests[isa_name] = json.loads(raw)
    ref = digests["scalar"]
    for isa_name in isas:
        assert digests[isa_name] == ref, f"ISA mismatch ({isa_name} vs scalar): {digests}"
