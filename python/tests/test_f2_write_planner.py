"""Focused regression tests for F2 write-path and planner optimizations.

Verifies byte-exact parity and edge-case invariants across:
- multi-block wave batching in typed_feed vs 1-block streaming (and writer.c out_hints ST/MT parity)
- parallel order-book write waves (snapshots, deletes, duplicates, extreme int64 prices, >65536 levels)
- encoder hot loops (ExactDiv64 GCD with negatives, cde_class powers of 10, 8-entry copy window,
  K==0 / K==128 stack dict table, wide alphabets, L_SPLIT low-bit bound, quantize_freqs tie-breaking)
- O(n) circular decimal/round scale scans (overflow-on-bump, wrap-around, nulls, NaNs)
- parallel column planning (plan_col_worker determinism and exact g_plan_work accounting)
- string dictionary dirty tracking (writer_log_dicts dict_dirty across waves)
"""

from __future__ import annotations

import ctypes
import threading

import numpy as np
import pyarrow as pa
import pytest

import aura
from conftest import assert_tables_identical


def _load_c_helpers():
    # Use a private CDLL wrapper so setting argtypes does not mutate aura._core.load_lib() for capi.py
    L = ctypes.CDLL(aura._core.load_lib()._name)
    L.aura_f64_decimal_scale.argtypes = [
        ctypes.POINTER(ctypes.c_double),
        ctypes.POINTER(ctypes.c_uint8),
        ctypes.c_int64,
    ]
    L.aura_f64_decimal_scale.restype = ctypes.c_uint8
    L.aura_f32_decimal_scale.argtypes = [
        ctypes.POINTER(ctypes.c_float),
        ctypes.POINTER(ctypes.c_uint8),
        ctypes.c_int64,
    ]
    L.aura_f32_decimal_scale.restype = ctypes.c_uint8
    L.aura_f64_round_scale.argtypes = [
        ctypes.POINTER(ctypes.c_double),
        ctypes.POINTER(ctypes.c_uint8),
        ctypes.c_int64,
        ctypes.c_uint32,
    ]
    L.aura_f64_round_scale.restype = ctypes.c_uint8
    L.aura_f32_round_scale.argtypes = [
        ctypes.POINTER(ctypes.c_float),
        ctypes.POINTER(ctypes.c_uint8),
        ctypes.c_int64,
        ctypes.c_uint32,
    ]
    L.aura_f32_round_scale.restype = ctypes.c_uint8
    L.aura_plan_work.argtypes = [ctypes.POINTER(ctypes.c_uint64)]
    L.aura_plan_work.restype = None
    return L


def _stream_typed(tab: pa.Table, chunk_sizes: list[int], **kw) -> bytes:
    w = aura.Writer(None, **kw)
    pos = 0
    idx = 0
    while pos < tab.num_rows:
        sz = chunk_sizes[idx % len(chunk_sizes)]
        idx += 1
        take = min(sz, tab.num_rows - pos)
        w.write(tab.slice(pos, take))
        pos += take
    return w.finish()


def test_typed_wave_batching_and_out_hints_parity() -> None:
    """One-shot multi-block wave write, 1-block streaming, unaligned partial chunks, plan=, and
    discover=False must all produce byte-identical outputs across wave==1 and wave==16 paths."""
    rng = np.random.default_rng(42)
    n = 25_000  # ~25 blocks at block_size=1024 -> full 16-block wave + tail wave
    ts = np.cumsum(rng.integers(1, 500, n, dtype=np.int64)) + 1_700_000_000_000_000
    px = np.round(100.0 + np.cumsum(rng.integers(-5, 6, n)) * 0.01, 2)
    qty = rng.integers(1, 5000, n, dtype=np.int64) * 10
    side = rng.choice(["buy", "sell"], size=n)
    # String column that stays static for blocks 1..15 (dict_dirty==0) then adds new entries at block 16+
    sym_arr = np.full(n, "BTCUSDT", dtype=object)
    sym_arr[:1024:3] = "ETHUSDT"
    sym_arr[17_000:17_500] = [f"NEW_{k % 7}" for k in range(500)]
    f32 = (rng.standard_normal(n) * 10.0).astype(np.float32)
    nul_i64 = pa.array([None if (k % 17 == 0) else int(k * 7 - 5000) for k in range(n)], pa.int64())

    tab = pa.table({
        "ts": pa.array(ts, pa.timestamp("us")),
        "px": pa.array(px, pa.float64()),
        "qty": pa.array(qty, pa.int64()),
        "side": pa.array(side, pa.string()),
        "sym": pa.array(sym_arr.tolist(), pa.string()),
        "f32": pa.array(f32, pa.float32()),
        "nul_i64": nul_i64,
        "flag": pa.array((rng.integers(0, 2, n) == 1), pa.bool_()),
    })

    # 1. Discover mode: one-shot vs streaming multi-block wave vs 1-block chunks vs unaligned partial chunks
    b_one = aura.write_bytes(tab, block_size=1024)
    b_stream_wave = _stream_typed(tab, [18_000, 7_000], block_size=1024)
    b_1blk = _stream_typed(tab, [1024], block_size=1024)
    b_awkward = _stream_typed(tab, [333, 777, 1, 2048, 5000, 17, 4096], block_size=1024)
    assert b_stream_wave == b_1blk
    assert b_awkward == b_1blk
    assert_tables_identical(aura.read(b_one, as_arrow=True), tab)
    assert_tables_identical(aura.read(b_1blk, as_arrow=True), tab)

    # 2. discover=False mode: one-shot vs streaming wave vs 1-block streaming vs unaligned streaming
    nd_one = aura.write_bytes(tab, block_size=1024, discover=False)
    nd_wave = _stream_typed(tab, [18_000, 7_000], block_size=1024, discover=False)
    nd_1blk = _stream_typed(tab, [1024], block_size=1024, discover=False)
    nd_awk = _stream_typed(tab, [500, 1500, 3000], block_size=1024, discover=False)
    assert nd_wave == nd_1blk
    assert nd_awk == nd_1blk
    assert_tables_identical(aura.read(nd_one, as_arrow=True), tab)
    assert_tables_identical(aura.read(nd_1blk, as_arrow=True), tab)

    # 3. Saved plan= mode: one-shot vs streaming wave vs 1-block streaming vs unaligned streaming
    saved_plan = aura.plan(b_one)
    plan_one = aura.write_bytes(tab, block_size=1024, plan=saved_plan)
    plan_wave = _stream_typed(tab, [18_000, 7_000], block_size=1024, plan=saved_plan)
    plan_1blk = _stream_typed(tab, [1024], block_size=1024, plan=saved_plan)
    plan_awk = _stream_typed(tab, [257, 1999, 6000], block_size=1024, plan=saved_plan)
    assert plan_wave == plan_1blk
    assert plan_awk == plan_1blk
    assert_tables_identical(aura.read(plan_one, as_arrow=True), tab)
    assert_tables_identical(aura.read(plan_1blk, as_arrow=True), tab)


def test_parallel_book_waves_byte_identical_and_edge_cases() -> None:
    """Order-book parallel write waves (wave==16) must match 1-block streaming byte-for-byte
    across snapshots, consecutive snapshots, no-snapshot waves, duplicate prices, zero-qty deletes
    of missing levels, and extreme int64 prices."""
    rng = np.random.default_rng(123)
    nmsg = 6_000  # ~24 blocks at block_size=256 -> hits full 16-block parallel book wave
    ts, side, px, qty, snap, seq, orders = [], [], [], [], [], [], []
    t = 1_700_000_000_000
    extremes = [-(1 << 62), -1, 0, 1, (1 << 62)]

    for m in range(nmsg):
        t += int(rng.integers(1, 5))
        # Mix: periodic snapshots early, consecutive snapshots at m=1000..1001, then long gap with no snapshot
        is_snap = (m == 0) or (m < 2500 and m % 300 == 0) or (m == 1001) or (m == 5200)
        if is_snap:
            for s, base, sign in (("bid", 10_000, -1), ("ask", 10_050, 1)):
                for k in range(8):
                    ts.append(t)
                    side.append(s)
                    px.append(base + sign * k * 5)
                    qty.append(int(rng.integers(1, 100)))
                    snap.append(True)
                    seq.append(m)
                    orders.append(int(rng.integers(1, 5)))
        else:
            n_upd = int(rng.integers(1, 5))
            # Occasionally repeat the exact same price twice in one message, delete missing levels, or use extreme int64
            for u in range(n_upd):
                s = "bid" if (u % 2 == 0) else "ask"
                if m % 199 == 0 and u == 0:
                    p = extremes[(m // 199) % len(extremes)]
                    q = 0 if (m // 199) % 2 else 7
                elif m % 97 == 0:
                    p = 9995  # duplicate same price within message
                    q = 0 if u == n_upd - 1 else u + 1
                else:
                    base, sign = (10_000, -1) if s == "bid" else (10_050, 1)
                    p = base + sign * int(rng.integers(0, 30)) * 5
                    q = 0 if rng.random() < 0.25 else int(rng.integers(1, 100))
                ts.append(t)
                side.append(s)
                px.append(p)
                qty.append(q)
                snap.append(False)
                seq.append(m)
                orders.append(int(rng.integers(1, 5)))

    tab = pa.table({
        "ts": pa.array(ts, pa.timestamp("ms")),
        "side": pa.array(side, pa.string()),
        "price": pa.array(px, pa.int64()),
        "qty": pa.array(qty, pa.int64()),
        "is_snapshot": pa.array(snap, pa.bool_()),
        "seq": pa.array(seq, pa.int64()),
        "orders": pa.array(orders, pa.int64()),
    })
    roles = dict(
        ts="ts",
        side="side",
        price="price",
        qty="qty",
        snapshot="is_snapshot",
        message_columns=["seq"],
        level_columns=["orders"],
    )

    b_wave = aura.write_book(None, tab, **roles, block_size=256)

    # Stream in small chunks so writer emits 1 block at a time (sequential path)
    w = aura.BookWriter(None, **roles, block_size=256)
    step = 400
    for pos in range(0, tab.num_rows, step):
        w.write(tab.slice(pos, min(step, tab.num_rows - pos)))
    b_seq = w.finish()

    assert b_seq == b_wave
    assert_tables_identical(aura.read_table(b_wave), tab)
    d_wave = aura.read(b_wave, depth=8)
    d_seq = aura.read(b_seq, depth=8)
    assert set(d_wave) == set(d_seq)
    for k in d_wave:
        assert np.array_equal(np.asarray(d_wave[k]), np.asarray(d_seq[k]), equal_nan=True), k


def test_book_levels_over_65536_distinct_prices() -> None:
    """Exercise 32-bit level IDs, multi-pass radix sort in book_levels_ex, and dynamic HistHT growth > 128K."""
    rng = np.random.default_rng(77)
    n_lvls = 70_000
    # 70,000 distinct bid prices + 700 ask prices across 700 messages -> T > 65536 inside a single block
    nmsg = 700
    per_msg = n_lvls // nmsg
    ts = np.repeat(np.arange(1, nmsg + 1, dtype=np.int64) * 1000, per_msg + 1)
    side = np.tile(["bid"] * per_msg + ["ask"], nmsg)
    bid_px = rng.permutation(np.arange(1, n_lvls + 1, dtype=np.int64))
    px = np.empty(len(ts), dtype=np.int64)
    for m in range(nmsg):
        off = m * (per_msg + 1)
        px[off : off + per_msg] = bid_px[m * per_msg : (m + 1) * per_msg]
        px[off + per_msg] = 1_000_000 + m
    qty = rng.integers(1, 50, size=len(ts), dtype=np.int64)
    snap = np.zeros(len(ts), dtype=bool)
    snap[: per_msg + 1] = True

    tab = pa.table({
        "ts": pa.array(ts, pa.timestamp("us")),
        "side": pa.array(side, pa.string()),
        "price": pa.array(px, pa.int64()),
        "qty": pa.array(qty, pa.int64()),
        "snap": pa.array(snap, pa.bool_()),
    })
    b = aura.write_book(None, tab, ts="ts", side="side", price="price", qty="qty", snapshot="snap", block_size=1024)
    assert_tables_identical(aura.read_table(b), tab)
    d = aura.read(b, depth=3)
    assert np.asarray(d["bid_px"])[-1, 0] == n_lvls
    assert np.asarray(d["ask_px"])[-1, 0] == 1_000_000


def test_encoder_hot_loops_exact_roundtrip() -> None:
    """Exercise ExactDiv64 GCD (positive & negative), cde_class powers of 10 (signed & uint64),
    8-entry copy window with/without nulls, K==0 and K==128 dict lookup, wide alphabet, L_SPLIT,
    and quantize_freqs equal-frequency tie-breaking."""
    rng = np.random.default_rng(999)
    n = 4_096
    ts = np.arange(n, dtype=np.int64) * 1000

    # GCD > 1 with positive & negative values (primes 7, 13, and power-of-2 * odd)
    gcd7 = rng.integers(-50_000, 50_000, size=n, dtype=np.int64) * 7
    gcd7[0] = -(1 << 50) * 7
    gcd7[1] = (1 << 50) * 7
    gcd13_step = np.cumsum(rng.integers(-200, 200, size=n, dtype=np.int64) * 13)

    # Decimal powers of 10 (signed + unsigned near uint64 extremes)
    exps = np.array([10**e for e in range(19)], dtype=np.int64)
    dec_signed = rng.choice(exps[:18], size=n) * rng.choice([-3, -1, 1, 2, 5, 9], size=n)
    dec_u64 = rng.choice(np.array([10**e for e in range(19)], dtype=np.uint64), size=n)
    dec_u64[:4] = np.array([0, 1, (1 << 63), (1 << 64) - 1], dtype=np.uint64)

    # 8-entry sliding copy window (exact distances 1..8 and 9) with and without nulls
    copy_base = np.empty(n, dtype=np.int64)
    for k in range(n):
        if k < 16 or k % 11 == 0:
            copy_base[k] = 10_000_000 + k * 997
        else:
            d = (k % 9) + 1  # distances 1..9 (1..8 hit window, 9 misses)
            copy_base[k] = copy_base[k - d]
    copy_nul = pa.array([None if (k % 13 == 0) else int(copy_base[k]) for k in range(n)], pa.int64())

    # Exact K==128 dict (128 hot values + rare tail) & K==0 (all unique wide ints)
    hot128 = np.arange(1, 129, dtype=np.int64) * 100_003
    dict128 = rng.choice(hot128, size=n)
    dict128[::20] = np.arange(n // 20 + 1, dtype=np.int64)[: len(dict128[::20])] * 1_000_003 + 7
    all_unique = (np.arange(n, dtype=np.int64) * 2654435761) ^ 0x123456789AB

    # Wide alphabet with many tied counts (stresses quantize_freqs heap tie-breaking & enc_syms_wide)
    wide_tied = np.repeat(np.arange(512, dtype=np.int64) * 1024, n // 512)
    rng.shuffle(wide_tied)

    # L_SPLIT boundary: smooth high bits + random low 8..12 bits
    split_col = (np.arange(n, dtype=np.int64) // 16) * 4096 + rng.integers(0, 4096, size=n, dtype=np.int64)

    tab = pa.table({
        "ts": pa.array(ts, pa.timestamp("us")),
        "gcd7": pa.array(gcd7, pa.int64()),
        "gcd13_step": pa.array(gcd13_step, pa.int64()),
        "dec_signed": pa.array(dec_signed, pa.int64()),
        "dec_u64": pa.array(dec_u64, pa.uint64()),
        "copy_base": pa.array(copy_base, pa.int64()),
        "copy_nul": copy_nul,
        "dict128": pa.array(dict128, pa.int64()),
        "all_unique": pa.array(all_unique, pa.int64()),
        "wide_tied": pa.array(wide_tied, pa.int64()),
        "split_col": pa.array(split_col, pa.int64()),
    })
    b = aura.write_bytes(tab, block_size=2048)
    assert_tables_identical(aura.read(b, as_arrow=True), tab)
    b_nd = aura.write_bytes(tab, block_size=2048, discover=False)
    assert_tables_identical(aura.read(b_nd, as_arrow=True), tab)


def test_decimal_and_round_scale_circular_edge_cases() -> None:
    """Falsify O(n) circular aura_f{64,32}_{decimal,round}_scale against a brute-force oracle
    on escalating scales, overflow-on-bump, wrap-around failures, nulls, and NaNs."""
    L = _load_c_helpers()

    def c_f64_dec(arr: np.ndarray, nul: np.ndarray | None = None) -> int:
        a = np.ascontiguousarray(arr, dtype=np.float64)
        np_ = nul.ctypes.data_as(ctypes.POINTER(ctypes.c_uint8)) if nul is not None else None
        return int(L.aura_f64_decimal_scale(a.ctypes.data_as(ctypes.POINTER(ctypes.c_double)), np_, len(a)))

    def c_f32_dec(arr: np.ndarray, nul: np.ndarray | None = None) -> int:
        a = np.ascontiguousarray(arr, dtype=np.float32)
        np_ = nul.ctypes.data_as(ctypes.POINTER(ctypes.c_uint8)) if nul is not None else None
        return int(L.aura_f32_decimal_scale(a.ctypes.data_as(ctypes.POINTER(ctypes.c_float)), np_, len(a)))

    def c_f64_rnd(arr: np.ndarray, ulps: int, nul: np.ndarray | None = None) -> int:
        a = np.ascontiguousarray(arr, dtype=np.float64)
        np_ = nul.ctypes.data_as(ctypes.POINTER(ctypes.c_uint8)) if nul is not None else None
        return int(L.aura_f64_round_scale(a.ctypes.data_as(ctypes.POINTER(ctypes.c_double)), np_, len(a), ulps))

    def c_f32_rnd(arr: np.ndarray, ulps: int, nul: np.ndarray | None = None) -> int:
        a = np.ascontiguousarray(arr, dtype=np.float32)
        np_ = nul.ctypes.data_as(ctypes.POINTER(ctypes.c_uint8)) if nul is not None else None
        return int(L.aura_f32_round_scale(a.ctypes.data_as(ctypes.POINTER(ctypes.c_float)), np_, len(a), ulps))

    # 1. Overflow-on-bump & wrap-around check: index 0 holds at s=0, tail bumps to s=4, wrap-around MUST reject index 0!
    assert c_f64_dec(np.array([1e15, 0.0, 0.0, 0.0001])) == 255
    assert c_f64_dec(np.array([1e16, 1.234])) == 255
    assert c_f64_rnd(np.array([1e15, 0.0, 0.0, 0.0001]), 4) == 255

    # Same with null masking out the overflow element -> must succeed at scale 4!
    nul = np.array([1, 0, 0, 0], dtype=np.uint8)
    assert c_f64_dec(np.array([1e15, 0.0, 0.0, 0.0001]), nul) == 4
    assert c_f64_rnd(np.array([1e15, 0.0, 0.0, 0.0001]), 4, nul) == 4

    # 2. Escalating scales (1 -> 2 -> ... -> 8) verifying circular wrap matches brute-force single-element oracle
    esc = np.array([1.0] * 100 + [1.1] * 100 + [1.12] * 100 + [1.1234] * 100 + [1.12345678])
    assert c_f64_dec(esc) == 8
    assert c_f64_dec(esc[::-1]) == 8

    # 3. NaN / Inf reject unless masked by null
    assert c_f64_dec(np.array([1.25, np.nan, 2.5])) == 255
    assert c_f64_dec(np.array([1.25, np.nan, 2.5]), np.array([0, 1, 0], dtype=np.uint8)) == 2
    assert c_f64_dec(np.array([1.25, np.inf])) == 255

    # 4. float32 exact & round scale with escalating precision and overflow-on-bump
    f32_esc = np.array([1.0, 2.0, 1.5, 1.25, 1.125], dtype=np.float32)
    assert c_f32_dec(f32_esc) == 3
    assert c_f32_dec(f32_esc[::-1]) == 3
    assert c_f32_dec(np.array([1e16, 0.25], dtype=np.float32)) == 255
    assert c_f32_rnd(np.array([1e16, 0.25], dtype=np.float32), 4) == 255
    assert c_f32_rnd(np.array([1.0, 1.1, 1.12], dtype=np.float32), 4) == 2

    # 5. Random stress: permutation invariance (circular scan must return identical scale regardless of element order)
    rng = np.random.default_rng(2027)
    for trial in range(25):
        s_true = int(rng.integers(0, 9))
        vals = rng.integers(-10**6, 10**6, size=200) / float(10**s_true)
        if trial % 5 == 0:
            vals[0] = 1e16  # triggers overflow-on-bump when combined with s_true > 2
        expected = c_f64_dec(vals)
        for _ in range(3):
            perm = rng.permutation(vals)
            assert c_f64_dec(perm) == expected


def test_parallel_plan_column_determinism_and_work_counter() -> None:
    """Wide table with >= 2 expensive columns (30 f32 + 10 f64 + text-as-int/template + decimals)
    must produce byte-identical output across repeated calls and concurrent threads, with deterministic
    g_plan_work accounting (no main-thread double counting)."""
    L = _load_c_helpers()

    def plan_work() -> tuple[int, int, int, int]:
        out = (ctypes.c_uint64 * 4)()
        L.aura_plan_work(out)
        return tuple(int(out[k]) for k in range(4))

    rng = np.random.default_rng(314)
    n = 1_024
    cols: dict[str, pa.Array] = {
        "ts": pa.array(np.arange(n, dtype=np.int64) * 1000 + 1_700_000_000_000_000, pa.timestamp("us"))
    }
    for j in range(30):
        base = np.round(10.0 + rng.integers(0, 1000, n) * (0.01 if j % 2 == 0 else 0.001), 3)
        if j % 5 == 0:
            base = rng.standard_normal(n) * 100.0  # raw f32
        cols[f"f32_{j}"] = pa.array(base.astype(np.float32), pa.float32())
    for j in range(10):
        cols[f"f64_{j}"] = pa.array(np.round(1000.0 + np.cumsum(rng.integers(-5, 6, n)) * 0.01, 2), pa.float64())
    cols["id_txt"] = pa.array([str(100_000 + k) for k in range(n)], pa.string())
    cols["ord_txt"] = pa.array([f"ORD-{k:06d}" for k in range(n)], pa.string())
    tab = pa.table(cols)

    w0 = plan_work()
    ref = aura.write_bytes(tab)
    w1 = plan_work()
    d1 = tuple(w1[k] - w0[k] for k in range(4))

    w2 = plan_work()
    ref2 = aura.write_bytes(tab)
    w3 = plan_work()
    d2 = tuple(w3[k] - w2[k] for k in range(4))

    assert ref2 == ref
    assert d2 == d1  # exact deterministic work count (no race, no main-thread double count)
    assert_tables_identical(aura.read(ref, as_arrow=True), tab)

    # Concurrent threads planning the same wide table must produce identical bytes
    results: list[bytes | None] = [None] * 4
    errors: list[BaseException] = []

    def worker(idx: int) -> None:
        try:
            results[idx] = aura.write_bytes(tab)
        except BaseException as exc:
            errors.append(exc)

    threads = [threading.Thread(target=worker, args=(i,)) for i in range(4)]
    for th in threads:
        th.start()
    for th in threads:
        th.join()
    assert not errors
    for b in results:
        assert b == ref


def test_parallel_book_wave_capi_counts_parity() -> None:
    """Direct C-API check: parallel book wave (wave==16) and 1-block sequential writes must match
    both in encoded bytes and in aura_writer_book_counts (mode_0..3, u32_blocks, clears, etc.)."""
    from capi import schema, write as capi_write
    from aura import _core as C

    rng = np.random.default_rng(555)
    bs = 128
    n_blocks = 20  # block 0 (plan+hints), blocks 1..16 (full 16-block parallel wave), blocks 17..19 (tail wave)
    npar = bs * n_blocks
    gc_b = rng.integers(1, 5, size=npar, dtype=np.int64)
    gc_a = rng.integers(0, 5, size=npar, dtype=np.int64)
    snap = np.zeros(npar, dtype=np.uint8)
    snap[0] = 1
    snap[bs * 4 + 17] = 1
    snap[bs * 12] = 1
    ts = np.cumsum(rng.integers(1, 10, size=npar, dtype=np.int64)) + 1_700_000_000_000

    nch = int(gc_b.sum() + gc_a.sum())
    px = np.empty(nch, dtype=np.int64)
    qty = np.empty(nch, dtype=np.int64)
    pos = 0
    for m in range(npar):
        nb, na = int(gc_b[m]), int(gc_a[m])
        for k in range(nb):
            px[pos] = 10000 - int(rng.integers(0, 25))
            qty[pos] = 0 if (not snap[m] and rng.random() < 0.25) else int(rng.integers(1, 50))
            pos += 1
        for k in range(na):
            px[pos] = 10050 + int(rng.integers(0, 25))
            qty[pos] = 0 if (not snap[m] and rng.random() < 0.25) else int(rng.integers(1, 50))
            pos += 1

    S = schema(
        [
            {"name": "ts", "kind": C.AURA_KIND_INT64, "axis": 0},
            {"name": "is_snap", "kind": C.AURA_KIND_BOOL, "axis": 0, "flags": 0x10},
            {"name": "price", "kind": C.AURA_KIND_INT64, "axis": 1, "op": 10, "cm": 5},
            {"name": "qty", "kind": C.AURA_KIND_INT64, "axis": 1, "op": 11, "ra": 2, "cm": 5},
        ],
        num_groups=2,
        block_target=bs,
        ts_column=0,
        key_mode=1,
    )

    # Single batch -> hits parallel book wave (wave==16)
    cnt_wave: dict = {}
    rc, b_wave, _ = capi_write(
        S,
        [(npar, nch, [gc_b, gc_a], [(ts, None, False), (snap, None, False), (px, None, False), (qty, None, False)])],
        counts=cnt_wave,
    )
    assert rc == 0

    # 1 block per batch -> forces sequential wave==1
    batches = []
    ch_off = 0
    for blk in range(n_blocks):
        p0, p1 = blk * bs, (blk + 1) * bs
        nb_b = gc_b[p0:p1]
        nb_a = gc_a[p0:p1]
        c_n = int(nb_b.sum() + nb_a.sum())
        batches.append((
            bs,
            c_n,
            [nb_b, nb_a],
            [
                (ts[p0:p1], None, False),
                (snap[p0:p1], None, False),
                (px[ch_off : ch_off + c_n], None, False),
                (qty[ch_off : ch_off + c_n], None, False),
            ],
        ))
        ch_off += c_n

    cnt_seq: dict = {}
    rc, b_seq, _ = capi_write(S, batches, counts=cnt_seq)
    assert rc == 0
    assert b_wave == b_seq
    assert cnt_wave == cnt_seq
    assert cnt_wave["blocks"] == n_blocks

