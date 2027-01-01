"""Durable regression and cliff tests for Slice C (planner, book snapshots/streaming, dict HashDoS, lane/encoder)."""

from __future__ import annotations

import ctypes
import struct
import time

import numpy as np
import pyarrow as pa
import pytest

import aura
from aura import _core as C
from conftest import assert_tables_identical


def _u64(x: int) -> int:
    return x & 0xFFFFFFFFFFFFFFFF


def _rol64(x: int, r: int) -> int:
    return _u64((x << r) | (x >> (64 - r)))


def _craft_old_dict_hash_collisions(n: int) -> list[bytes]:
    """Craft n distinct 16-byte payloads that all hashed identically under the old unkeyed dict_hash."""
    c1 = 0x87C37B91114253D5
    c2 = 0x4CF5AD432745937F
    inv_c1 = pow(c1, -1, 1 << 64)
    h0 = _u64(0x9E3779B97F4A7C15 ^ _u64(16 * 0xC2B2AE3D27D4EB4F))
    target = 0x123456789ABCDEF0
    out: list[bytes] = []
    for k in range(n):
        v0 = 0x4141414100000000 | k
        h1 = _u64(_rol64(_u64(h0 ^ _u64(v0 * c1)), 31) * c2)
        v1 = _u64(_u64(target ^ h1) * inv_c1)
        out.append(struct.pack("<QQ", v0, v1))
    return out


# ------------------------------------------------------------------ B1: PlanScreen.nidx[2][5]


def test_b1_plan_screen_nidx_per_row_nan_determinism():
    """PlanScreen stores a separate nidx per sampled row j=0..4 so NaNs on row8[4] do not truncate ix[0..3],
    and NaNs on row8[0] do not cause uninitialized reads in ix[0]."""
    rng = np.random.default_rng(53)
    n = 512  # mp = 512 -> row8[0][0] = 1, row8[0][4] = 256

    # Direction 1 (m_4 < m_0): f_hi is largest finite value on row8[0..3] and NaN on row8[4]=256.
    a = -1_000_000_000_000 + rng.integers(-1000, 1000, size=n, dtype=np.int64)
    f_hi = 1e12 + rng.uniform(0.0, 1e6, size=n) + 0.333333333333333
    f_hi[256] = np.nan
    target = a.astype(np.float64) + f_hi
    tab1 = pa.table({
        "ts": pa.array(np.arange(n, dtype=np.int64) * 1000, pa.timestamp("us")),
        "a": pa.array(a, pa.int64()),
        "f_hi": pa.array(f_hi, pa.float64()),
        "target": pa.array(target, pa.float64()),
    })
    raw1 = aura.write_bytes(tab1)
    assert aura.write_bytes(tab1) == raw1
    preds1 = {c["name"]: c.get("predictor") for c in aura.info(raw1)["columns"]}
    assert preds1["target"] == "float_expr", f"expected float_expr, got {preds1}"
    assert_tables_identical(aura.read_table(raw1), tab1)

    # Direction 2 (m_0 < m_4): NaNs on row8[0]=1, all finite on row8[4]=256 -> no uninit read, deterministic.
    f_hi2 = 1e12 + rng.uniform(0.0, 1e6, size=n) + 0.333333333333333
    f_other = 1e11 + rng.uniform(0.0, 1e5, size=n) + 0.777777777777777
    f_hi2[1] = np.nan
    f_other[1] = np.nan
    target2 = a.astype(np.float64) + f_hi2
    tab2 = pa.table({
        "ts": pa.array(np.arange(n, dtype=np.int64) * 1000, pa.timestamp("us")),
        "a": pa.array(a, pa.int64()),
        "f_hi": pa.array(f_hi2, pa.float64()),
        "f_other": pa.array(f_other, pa.float64()),
        "target": pa.array(target2, pa.float64()),
    })
    raw2 = aura.write_bytes(tab2)
    assert aura.write_bytes(tab2) == raw2
    preds2 = {c["name"]: c.get("predictor") for c in aura.info(raw2)["columns"]}
    assert preds2["target"] == "float_expr", f"expected float_expr, got {preds2}"
    assert_tables_identical(aura.read_table(raw2), tab2)


# ------------------------------------------------------------------ C6a: book_state_items O(T + n_child)


def test_c6a_book_state_items_snapshot_edges_and_scaling():
    """Verify rest[] / all_rest tracking in book_state_items on edge cases (0->+->0->+ duplicates,
    all_rest overflow, duplicate levels & wipes inside snapshots, empty snapshots, S>1 state cols) and scaling."""
    # Edge-case table with S=2 state columns (qty + orders), non-snapshot 0->+->0->+ cycles exceeding T
    # (forcing all_rest=1 fallback), duplicate levels inside a snapshot (with wipe and restore), and empty snapshot.
    rows_ts, rows_side, rows_px, rows_qty, rows_ord, rows_snap, rows_seq = [], [], [], [], [], [], []
    seq = 0

    def add(ts, side, px, qty, orders, snap, s):
        rows_ts.append(ts)
        rows_side.append(side)
        rows_px.append(px)
        rows_qty.append(qty)
        rows_ord.append(orders)
        rows_snap.append(snap)
        rows_seq.append(s)

    # Initial snapshot establishing 4 levels (T = 6 total across block)
    for px, side in ((100, "bid"), (99, "bid"), (101, "ask"), (102, "ask")):
        add(1, side, px, 10, 2, True, seq)
    seq += 1
    # 20 non-snapshot 0 -> + -> 0 -> + cycles on 2 levels (exceeds T=6 -> triggers all_rest=1!)
    for step in range(20):
        add(2 + step * 2, "bid", 98, 0 if step % 2 else 5, 0 if step % 2 else 1, False, seq)
        seq += 1
        add(3 + step * 2, "ask", 103, 0 if step % 2 else 7, 0 if step % 2 else 3, False, seq)
        seq += 1
    # Clearing snapshot with duplicate level: first >0 then 0 (explicit wipe), and another 0 then >0 (restore)
    add(100, "bid", 100, 15, 4, True, seq)
    add(100, "bid", 100, 0, 0, True, seq)   # wiped within same snapshot -> must NOT remain resting
    add(100, "bid", 99, 0, 0, True, seq)
    add(100, "bid", 99, 25, 5, True, seq)   # restored within same snapshot -> must remain resting once
    add(100, "ask", 101, 30, 6, True, seq)
    seq += 1
    # Follow-up non-snapshot update checking cleared levels (98, 100, 102, 103) stay cleared & prv matches reader
    add(101, "bid", 98, 5, 1, False, seq)
    add(101, "ask", 102, 10, 2, False, seq)
    seq += 1
    # Another clearing snapshot clearing everything except one level
    add(102, "bid", 99, 12, 2, True, seq)

    tab = pa.table({
        "ts": pa.array(rows_ts, pa.timestamp("ms")),
        "side": pa.array(rows_side),
        "price": pa.array(rows_px, pa.int64()),
        "qty": pa.array(rows_qty, pa.int64()),
        "orders": pa.array(rows_ord, pa.int64()),
        "is_snapshot": pa.array(rows_snap),
        "seq": pa.array(rows_seq, pa.int64()),
    })
    roles = dict(ts="ts", side="side", price="price", qty="qty", snapshot="is_snapshot",
                 message_columns=["seq"], level_columns=["orders"])
    raw = aura.write_book(None, tab, **roles)
    assert_tables_identical(aura.read_table(raw), tab)
    depth = aura.read(raw, depth=4)
    # Message after duplicate-level snapshot (seq=41, index 41): bid_px[0]=99 (100 wiped!), ask_px[0]=101
    assert depth["bid_px"][41][0] == 99
    assert depth["bid_qty"][41][0] == 25
    assert depth["ask_px"][41][0] == 101
    assert depth["ask_qty"][41][0] == 30
    # Final snapshot (last message): only bid 99=12 rests; asks cleared
    assert depth["bid_px"][-1][0] == 99
    assert depth["bid_qty"][-1][0] == 12
    assert np.isnan(depth["ask_px"][-1][0])

    # Deep clearing-snapshot scaling cliff: 2,000 snapshots x T = 8,192 distinct prices must finish fast
    rng = np.random.default_rng(42)
    n_msg, n_prices, lvls = 2000, 4096, 8
    n_rows = n_msg * 2 * lvls
    offs = np.arange(lvls, dtype=np.int64)
    bpx = 10000 + rng.integers(0, n_prices - lvls, size=n_msg)[:, None] + offs[None, :]
    apx = 10000 + n_prices + rng.integers(0, n_prices - lvls, size=n_msg)[:, None] + offs[None, :]
    big = pa.table({
        "ts": pa.array(np.repeat(np.arange(n_msg, dtype=np.int64) * 1000, 2 * lvls), pa.timestamp("ms")),
        "side": pa.array(np.tile(["bid"] * lvls + ["ask"] * lvls, n_msg)),
        "price": pa.array(np.concatenate([bpx, apx], axis=1).reshape(n_rows), pa.int64()),
        "qty": pa.array(rng.integers(1, 500, size=n_rows, dtype=np.int64), pa.int64()),
        "is_snapshot": pa.array(np.ones(n_rows, dtype=bool)),
        "seq": pa.array(np.repeat(np.arange(n_msg, dtype=np.int64), 2 * lvls), pa.int64()),
    })
    t0 = time.monotonic()
    big_raw = aura.write_book(None, big, ts="ts", side="side", price="price", qty="qty",
                              snapshot="is_snapshot", message_columns=["seq"])
    elapsed = time.monotonic() - t0
    assert elapsed < 5.0, f"book_state_items snapshot regression: {elapsed:.2f}s"
    assert_tables_identical(aura.read_table(big_raw), big)


# ------------------------------------------------------------------ T3-Book1: book_stream_flush error precedence


def _stream_pair(px_type, qt_type, bad_px, bad_qt):
    """Stream a valid 70,000-row planning batch (scales px=2, qt=2) with all roles stated (t->stream=1),
    then a small second batch with bad_px/bad_qt."""
    n_init = 70_000
    ts0 = np.repeat(np.arange(n_init // 2, dtype=np.int64), 2)
    side0 = np.tile(["bid", "ask"], n_init // 2)
    px0 = np.tile([100.25, 100.75], n_init // 2)
    qt0 = np.tile([1.25, 2.50], n_init // 2)
    snap0 = np.zeros(n_init, dtype=bool)
    init = pa.table({
        "ts": pa.array(ts0, pa.int64()),
        "side": pa.array(side0),
        "price": pa.array(px0, type=px_type),
        "qty": pa.array(qt0, type=qt_type),
        "is_snapshot": pa.array(snap0),
    })
    tail = pa.table({
        "ts": pa.array([n_init, n_init], pa.int64()),
        "side": pa.array(["bid", "ask"]),
        "price": pa.array(bad_px, type=px_type),
        "qty": pa.array(bad_qt, type=qt_type),
        "is_snapshot": pa.array([False, False]),
    })
    roles = dict(ts="ts", side="side", price="price", qty="qty", snapshot="is_snapshot")
    w = aura.BookWriter(None, **roles)
    w.write(init)
    w.write(tail)
    return w.finish()


@pytest.mark.parametrize("ftype", [pa.float64(), pa.float32()])
def test_t3_book_stream_multi_error_precedence(ftype):
    """book_stream_flush fast path preserves exact 4-step validation precedence for both float64 and float32."""
    # Valid streaming batch round-trips cleanly
    raw = _stream_pair(ftype, ftype, [100.50, 101.00], [3.25, 4.75])
    assert aura.read_table(raw).num_rows == 70_002

    # 1. px exact-at-finer-scale + qt has -0.0 -> qt -0.0 fails BEFORE px planned-scale error
    with pytest.raises(aura.AuraTypeError, match=r"'qty' holds -0\.0"):
        _stream_pair(ftype, ftype, [100.125, 100.50], [-0.0, 1.0])

    # 2. px exact-at-finer-scale + qt has NaN (sc==255) -> qt NaN fails BEFORE px planned-scale error
    with pytest.raises(aura.AuraTypeError, match=r"'qty' must be a non-null.*NaN"):
        _stream_pair(ftype, ftype, [100.125, 100.50], [float("nan"), 1.0])

    # 3. px exact-at-finer-scale + qt is negative -> qt negative fails BEFORE px planned-scale error
    with pytest.raises(aura.AuraTypeError, match=r"'qty' has negative values"):
        _stream_pair(ftype, ftype, [100.125, 100.50], [-1.0, 1.0])

    # 4. px exact-at-finer-scale + qt exact-at-finer-scale -> px planned-scale fails BEFORE qt planned-scale
    with pytest.raises(aura.AuraTypeError, match=r"'price': .* is not exact at 2 decimals"):
        _stream_pair(ftype, ftype, [100.125, 100.50], [1.125, 2.0])

    # 5. px valid + qt has BOTH negative and NaN -> qt sc==255 (NaN) fails BEFORE negative check
    with pytest.raises(aura.AuraTypeError, match=r"'qty' must be a non-null.*NaN"):
        _stream_pair(ftype, ftype, [100.25, 100.50], [-1.0, float("nan")])

    # 6. px valid + qt is negative at finer scale -> qt negative fails BEFORE planned-scale error
    with pytest.raises(aura.AuraTypeError, match=r"'qty' has negative values"):
        _stream_pair(ftype, ftype, [100.25, 100.50], [-1.125, 1.0])

    # 7. px has BOTH -0.0 and NaN -> px -0.0 fails BEFORE NaN
    with pytest.raises(aura.AuraTypeError, match=r"'price' holds -0\.0"):
        _stream_pair(ftype, ftype, [-0.0, float("nan")], [1.0, 1.0])

    # 8. book_stream_check_num with null in qty -> hits st_has_null fallback in book_stream_check_num
    with pytest.raises(aura.AuraTypeError, match=r"'qty' must be a non-null"):
        _stream_pair(ftype, ftype, [100.25, 100.50], [None, 1.0])

    # 9. px exact-at-finer-scale + qt has null -> qt null fails BEFORE px planned-scale error
    with pytest.raises(aura.AuraTypeError, match=r"'qty' must be a non-null"):
        _stream_pair(ftype, ftype, [100.125, 100.50], [None, 1.0])

    # 10. null price with non-null side -> rejected by book_empty_rows before numeric check
    with pytest.raises(aura.AuraTypeError, match=r"'price' is null"):
        _stream_pair(ftype, ftype, [None, 100.50], [1.0, 1.0])


# ------------------------------------------------------------------ C1: seeded dict_hash & TStage.ht


def test_c1_dict_hash_collision_cliff_and_determinism():
    """Adversarial collisions crafted against the old unkeyed dict_hash run in linear time in both
    WDict (flat write) and TStage (held book write), and produce deterministic identical bytes."""
    n = 8192
    payloads = _craft_old_dict_hash_collisions(n)
    tab = pa.table({
        "ts": pa.array(np.arange(n, dtype=np.int64) * 1000, pa.timestamp("us")),
        "key": pa.array(payloads, type=pa.binary()),
    })
    t0 = time.monotonic()
    b1 = aura.write_bytes(tab)
    elapsed = time.monotonic() - t0
    b2 = aura.write_bytes(tab)
    assert elapsed < 3.0, f"dict_hash collision cliff regressed: {elapsed:.2f}s"
    assert b1 == b2, "random per-table hash seed must never alter compressed output bytes"
    assert_tables_identical(aura.read_table(b1), tab)

    # Also test TStage.ht growth & seeded hashing via held book (`hold_all=1`, unstated level col)
    b_tab = pa.table({
        "ts": pa.array(np.repeat(np.arange(n // 2, dtype=np.int64), 2), pa.timestamp("ms")),
        "side": pa.array(np.tile(["bid", "ask"], n // 2)),
        "price": pa.array(np.tile([100, 101], n // 2), pa.int64()),
        "qty": pa.array(np.ones(n, dtype=np.int64), pa.int64()),
        "ref": pa.array(payloads, type=pa.binary()),
    })
    t0 = time.monotonic()
    bk1 = aura.write_book(None, b_tab, ts="ts", side="side", price="price", qty="qty")
    elapsed_bk = time.monotonic() - t0
    bk2 = aura.write_book(None, b_tab, ts="ts", side="side", price="price", qty="qty")
    assert elapsed_bk < 3.0, f"TStage.ht collision cliff regressed: {elapsed_bk:.2f}s"
    assert bk1 == bk2
    assert_tables_identical(aura.read_table(bk1), b_tab)


# ------------------------------------------------------------------ T4: sparse cls_map reset + K==0


def test_t4_sparse_cls_map_reset_on_decimal_overflow_and_k0():
    """Exercise goto choose_exps (many decimal exponents overflowing CDE_DEC_CLS=192) and K==0 lanes
    followed by ordinary lanes on the same thread to verify sparse cls_map reset leaves zero stale entries."""
    rng = np.random.default_rng(91)
    n = 4096
    # Column 1: mix of all powers of 10 (10^0..10^15) x varied bit lengths -> triggers E >= 192 -> goto choose_exps!
    exps = rng.integers(0, 15, size=n)
    mant = rng.integers(1, 5000, size=n)
    dec_heavy = np.array([int(m) * (10 ** int(e)) * (-1 if i % 3 == 0 else 1)
                          for i, (m, e) in enumerate(zip(mant, exps))], dtype=np.int64)
    # Column 2: K==0 high-cardinality non-flat int64
    k0_col = rng.integers(0, 1 << 50, size=n, dtype=np.int64)
    # Column 3: follow-up column with completely different classes on the same thread
    normal = rng.integers(-50000, 50000, size=n, dtype=np.int64)
    tab = pa.table({
        "ts": pa.array(np.arange(n, dtype=np.int64) * 1000, pa.timestamp("us")),
        "dec_heavy": pa.array(dec_heavy, pa.int64()),
        "k0_col": pa.array(k0_col, pa.int64()),
        "normal": pa.array(normal, pa.int64()),
    })
    raw = aura.write_bytes(tab)
    assert_tables_identical(aura.read_table(raw), tab)


# ------------------------------------------------------------------ T3-Enc: named batches, fexpr, wdict_nolz


def test_t3_named_batches_fexpr_and_wdict_roundtrip(tmp_path):
    """Verify fast-path i=k named batch matching (same order, reversed order, duplicates, missing/extra),
    chunked fexpr_residuals across float64 & float32 expressions, and wdict_encode single-pass mode."""
    # 1. Named batches: same order, reversed order, and error checks
    out = tmp_path / "named.aura"
    b0 = pa.table({"a": [1, 2], "b": [3, 4], "c": [5, 6]})
    b1 = pa.table({"a": [7, 8], "b": [9, 10], "c": [11, 12]})
    b2 = pa.table({"c": [17, 18], "a": [13, 14], "b": [15, 16]})  # reordered
    with aura.Writer(out) as w:
        w.write(b0)
        w.write(b1)
        w.write(b2)
    got = aura.read_table(out)
    assert got["a"].to_pylist() == [1, 2, 7, 8, 13, 14]
    assert got["b"].to_pylist() == [3, 4, 9, 10, 15, 16]
    assert got["c"].to_pylist() == [5, 6, 11, 12, 17, 18]

    with pytest.raises(aura.AuraTypeError, match="missing"):
        with aura.Writer(tmp_path / "miss.aura") as w:
            w.write(b0)
            w.write(pa.table({"a": [1], "b": [2]}))

    with pytest.raises(aura.AuraTypeError, match="unexpected"):
        with aura.Writer(tmp_path / "extra.aura") as w:
            w.write(b0)
            w.write(pa.table({"a": [1], "b": [2], "c": [3], "d": [4]}))

    with pytest.raises(aura.AuraTypeError, match="duplicate"):
        with aura.Writer(tmp_path / "dup.aura") as w:
            w.write(b0)
            dup_tbl = pa.Table.from_arrays([pa.array([1]), pa.array([2]), pa.array([3])], names=["a", "a", "b"])
            w.write(dup_tbl)

    # Direct C API coverage of aura_writer_check_batch (fast-path i=k, reordered, duplicate, extra, missing, type mismatch)
    L = C.load_lib()
    AURA_T_INT64, AURA_T_FLOAT64, AURA_ERR_TYPE = 5, 12, -10

    def _specs(items: list[tuple[bytes, int]]):
        arr = (C.AuraColumnSpecC * len(items))()
        for idx, (nm, ty) in enumerate(items):
            arr[idx].name = nm
            arr[idx].type.type = ty
        return arr

    w_ptr = ctypes.c_void_p()
    rc = L.aura_writer_open(ctypes.byref(w_ptr), None, None, 0, None)
    assert rc == 0
    try:
        sp_init = _specs([(b"a", AURA_T_INT64), (b"b", AURA_T_INT64), (b"c", AURA_T_INT64)])
        assert L.aura_writer_check_batch(w_ptr, sp_init, 3, 2) == 0  # initializes schema
        assert L.aura_writer_check_batch(w_ptr, sp_init, 3, 2) == 0  # fast path i == k
        sp_reord = _specs([(b"c", AURA_T_INT64), (b"a", AURA_T_INT64), (b"b", AURA_T_INT64)])
        assert L.aura_writer_check_batch(w_ptr, sp_reord, 3, 2) == 0  # reordered fallback
        sp_dup = _specs([(b"a", AURA_T_INT64), (b"a", AURA_T_INT64), (b"b", AURA_T_INT64)])
        assert L.aura_writer_check_batch(w_ptr, sp_dup, 3, 2) == AURA_ERR_TYPE
        assert b"twice" in L.aura_last_error()
        sp_extra = _specs([(b"a", AURA_T_INT64), (b"b", AURA_T_INT64), (b"c", AURA_T_INT64), (b"d", AURA_T_INT64)])
        assert L.aura_writer_check_batch(w_ptr, sp_extra, 4, 2) == AURA_ERR_TYPE
        assert b"unexpected" in L.aura_last_error()
        sp_miss = _specs([(b"a", AURA_T_INT64), (b"b", AURA_T_INT64)])
        assert L.aura_writer_check_batch(w_ptr, sp_miss, 2, 2) == AURA_ERR_TYPE
        assert b"missing" in L.aura_last_error()
        sp_type = _specs([(b"a", AURA_T_INT64), (b"b", AURA_T_FLOAT64), (b"c", AURA_T_INT64)])
        assert L.aura_writer_check_batch(w_ptr, sp_type, 3, 2) == AURA_ERR_TYPE
        assert b"same column types" in L.aura_last_error()
    finally:
        L.aura_writer_close(w_ptr)

    # 2. Chunked fexpr_residuals across float64 & float32 (including NaN / 0-div / Inf)
    #    Random IID decimal bases + non-decimal targets so EVERY derived column genuinely plans as float_expr!
    rng = np.random.default_rng(101)
    n = 1024
    a = np.round(rng.uniform(10.0, 500.0, size=n), 2)
    b = np.round(rng.uniform(10.0, 500.0, size=n), 2)
    a[10] = 0.0
    b[10] = 0.0  # triggers 0/0 -> NaN in ratio/imb expressions
    ap = np.empty_like(a)
    ap[0] = np.nan
    ap[1:] = a[:-1]
    eps = rng.uniform(0.0, 1e-14, size=n)
    with np.errstate(divide="ignore", invalid="ignore"):
        ftab = pa.table({
            "ts": pa.array(np.arange(n, dtype=np.int64) * 1000, pa.timestamp("us")),
            "a": pa.array(a, pa.float64()),
            "b": pa.array(b, pa.float64()),
            "sum_f64": pa.array(a + b + eps, pa.float64()),
            "diff_f64": pa.array(a - b + eps, pa.float64()),
            "mid_f64": pa.array(0.5 * (a + b) + eps, pa.float64()),
            "prod_f64": pa.array(a * b + eps, pa.float64()),
            "div_f64": pa.array(a / b, pa.float64()),
            "imb_f64": pa.array((a - b) / (a + b), pa.float64()),
            "ret_f64": pa.array((a - ap) / ap, pa.float64()),
            "sum_f32": pa.array((a + b + 1e-5).astype(np.float32), pa.float32()),
            "div_f32": pa.array((a / b).astype(np.float32), pa.float32()),
        })
    fraw = aura.write_bytes(ftab)
    fpreds = {c["name"]: c.get("predictor") for c in aura.info(fraw)["columns"]}
    for col in ("sum_f64", "diff_f64", "mid_f64", "prod_f64", "div_f64", "imb_f64", "ret_f64", "sum_f32", "div_f32"):
        assert fpreds[col] == "float_expr", f"expected {col} to plan as float_expr, got {fpreds}"
    assert_tables_identical(aura.read_table(fraw), ftab)

    # 3. wdict_encode single histogram pass (fast & default profiles on incompressible strings)
    alphabet = np.frombuffer(b"abcdefghijklmnopqrstuvwxyz0123456789", dtype=np.uint8)
    raw_s = alphabet[rng.integers(0, len(alphabet), size=(2000, 48))]
    stab = pa.table({
        "ts": pa.array(np.arange(2000, dtype=np.int64), pa.int64()),
        "tok": pa.array([row.tobytes().decode("ascii") for row in raw_s], pa.string()),
    })
    for prof in ("fast", "default", "small"):
        sraw = aura.write_bytes(stab, profile=prof)
        assert_tables_identical(aura.read_table(sraw), stab)


def test_plan_product_order_pass0b_movable_and_factor_retention():
    """Exercise plan_product_order Pass 0b with n_movable > 0:
    - p_move = round(f1 * f2, 2) starts before f1 -> Pass 1 moves p_move behind f1 as 'product'.
    - p_stay = round(f3 * f4, 2) starts before f3, BUT dep_ret/dep_div are float_expr referencing p_stay ->
      Pass 0b marks factor[p_stay]=1 and decrements n_movable so p_stay stays in place."""
    rng = np.random.default_rng(77)
    n = 512
    f0 = np.round(rng.uniform(2.0, 20.0, size=n), 2)
    f1 = np.round(rng.uniform(1000.0, 9000.0, size=n), 2)
    f2 = np.round(rng.uniform(0.01, 0.09, size=n), 2)
    f3 = np.round(rng.uniform(1000.0, 9000.0, size=n), 2)
    f4 = np.round(rng.uniform(0.01, 0.09, size=n), 2)
    p_move = np.round(f1 * f2, 2)
    p_stay = np.round(f3 * f4, 2)
    ap = np.empty(n, np.float64)
    ap[0] = np.nan
    ap[1:] = p_stay[:-1]
    dep_ret = (p_stay - ap) / ap
    dep_div = p_stay / f0
    tab = pa.table({
        "ts": pa.array(np.arange(n, dtype=np.int64) * 1000, pa.timestamp("us")),
        "f0": pa.array(f0, pa.float64()),
        "p_move": pa.array(p_move, pa.float64()),
        "p_stay": pa.array(p_stay, pa.float64()),
        "dep_ret": pa.array(dep_ret, pa.float64()),
        "dep_div": pa.array(dep_div, pa.float64()),
        "f1": pa.array(f1, pa.float64()),
        "f2": pa.array(f2, pa.float64()),
        "f3": pa.array(f3, pa.float64()),
        "f4": pa.array(f4, pa.float64()),
    })
    raw = aura.write_bytes(tab)
    assert aura.write_bytes(tab) == raw
    info = {c["name"]: c for c in aura.info(raw)["columns"]}
    assert info["p_move"]["predictor"] == "product" and set(info["p_move"]["refers_to"]) == {"f1", "f2"}, info["p_move"]
    assert info["p_stay"]["predictor"] != "product", info["p_stay"]
    assert info["dep_ret"]["predictor"] == "float_expr" and info["dep_ret"]["refers_to"] == ["p_stay"], info["dep_ret"]
    assert info["dep_div"]["predictor"] == "float_expr" and "p_stay" in info["dep_div"]["refers_to"], info["dep_div"]
    assert_tables_identical(aura.read_table(raw), tab)
