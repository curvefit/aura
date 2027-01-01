"""Targeted correctness and work-avoidance tests for F3 (single-pass streaming where=, short-circuits,
parent-axis pre-filter) and F4 (text_measure/text_fill, parallel dict decode, window slice, read_row_list_empty)."""
from __future__ import annotations

from decimal import Decimal
from pathlib import Path
import uuid

import numpy as np
import pyarrow as pa
import pytest

import aura
import capi


def _blocks_decoded() -> int:
    return int(capi.L.aura_blocks_decoded())


def _table_eq(got: pa.Table, want: pa.Table) -> None:
    assert got.column_names == want.column_names
    assert got.num_rows == want.num_rows
    for name in got.column_names:
        a = got[name].combine_chunks()
        b = want[name].combine_chunks()
        if pa.types.is_floating(a.type):
            va = a.to_numpy(zero_copy_only=False)
            vb = b.to_numpy(zero_copy_only=False)
            assert np.array_equal(va, vb, equal_nan=True), f"float mismatch on {name}"
        else:
            assert a.equals(b), f"column mismatch on {name}: {a[:5]} vs {b[:5]}"


def test_f3_empty_and_constant_dict_short_circuits() -> None:
    n = 10_000
    tbl = pa.table(
        {
            "ts": pa.array(np.arange(n, dtype=np.int64) * 1000, type=pa.timestamp("us")),
            "exchange": pa.array(["okex-swap"] * n, type=pa.string()),
            "maybe_const": pa.array([None if i % 10 == 0 else "ONLY" for i in range(n)], type=pa.string()),
            "flag": pa.array((np.arange(n) % 2) == 0, type=pa.bool_()),
            "bucket": pa.array(np.arange(n, dtype=np.int32) % 50, type=pa.int32()),
            "px": pa.array(100.0 + (np.arange(n) % 100) * 0.25, type=pa.float64()),
        },
        schema=pa.schema(
            [
                pa.field("ts", pa.timestamp("us"), nullable=False),
                pa.field("exchange", pa.string(), nullable=False),
                pa.field("maybe_const", pa.string(), nullable=True),
                pa.field("flag", pa.bool_(), nullable=False),
                pa.field("bucket", pa.int32(), nullable=False),
                pa.field("px", pa.float64(), nullable=False),
            ]
        ),
    )
    raw = aura.write_bytes(tbl, block_size=1024)
    assert aura.info(raw)["blocks"] == 10

    # O(1) empty short-circuit: 0 blocks decoded for read() and scan()
    for where in (
        {"exchange": "nonexistent"},
        {"exchange": None},
        {"bucket": []},
        {"flag": []},
    ):
        before = _blocks_decoded()
        got = aura.read(raw, where=where, as_arrow=True, threads=4)
        assert got.num_rows == 0
        assert got.column_names == tbl.column_names
        assert _blocks_decoded() - before == 0, f"expected 0 decoded blocks for {where}"

        before = _blocks_decoded()
        batches = list(aura.scan(raw, where=where, as_arrow=True, threads=4))
        assert batches == []
        assert _blocks_decoded() - before == 0, f"scan expected 0 decoded blocks for {where}"

    # Invalid column or type must still raise even when another predicate is empty
    with pytest.raises(KeyError):
        aura.read(raw, where={"exchange": "nonexistent", "no_such_col": 1})
    with pytest.raises(TypeError):
        aura.read(raw, where={"exchange": "nonexistent", "bucket": "not-an-int"})

    # 100%-matching constant dict / bool tautology matches unfiltered read bit-exact
    for where in (
        {"exchange": "okex-swap"},
        {"flag": [True, False]},
        {"exchange": "okex-swap", "flag": [True, False]},
    ):
        for thr in (1, 4):
            got = aura.read(raw, where=where, as_arrow=True, threads=thr)
            _table_eq(got, tbl)
        scanned = pa.Table.from_batches(list(aura.scan(raw, where=where, as_arrow=True, threads=4)), schema=tbl.schema)
        _table_eq(scanned, tbl)

    # Nullable constant-dict column MUST NOT drop NULL rows when filtering for "ONLY"
    got_nonnull = aura.read(raw, where={"maybe_const": "ONLY"}, as_arrow=True, threads=4)
    want_nonnull = tbl.filter(pa.compute.is_valid(tbl["maybe_const"]))
    _table_eq(got_nonnull, want_nonnull)
    assert got_nonnull.num_rows == n - (n // 10)

    # Mixed tautology + selective predicate
    got_mix = aura.read(raw, where={"exchange": "okex-swap", "bucket": 7}, as_arrow=True, threads=4)
    want_mix = tbl.filter(pa.compute.equal(tbl["bucket"], 7))
    _table_eq(got_mix, want_mix)


def test_f3_flat_book_parent_child_side_and_empty_rows(tmp_path: Path) -> None:
    """Flat order book with sparse snapshots, side filter, child filter, empty-level messages, and as_float=False."""
    rows_ts, rows_side, rows_px, rows_qty, rows_snap, rows_seq = [], [], [], [], [], []
    n_msgs = 2500
    for m in range(n_msgs):
        ts = 1_700_000_000_000 + m * 10
        is_snap = m in (0, 1200, 2400)  # only 3 of ~10 blocks contain snapshots
        if m % 17 == 0 and not is_snap:
            # Message with no levels (empty row)
            rows_ts.append(ts)
            rows_side.append(None)
            rows_px.append(None)
            rows_qty.append(None)
            rows_snap.append(False)
            rows_seq.append(m)
            continue
        nb = 4 if is_snap else (1 + (m % 3))
        na = 4 if is_snap else (1 + ((m + 1) % 2))
        for k in range(nb):
            rows_ts.append(ts)
            rows_side.append("bid")
            rows_px.append(100.0 - (k + 1) * 0.25)
            rows_qty.append(10 + k + (m % 5))
            rows_snap.append(is_snap)
            rows_seq.append(m)
        for k in range(na):
            rows_ts.append(ts)
            rows_side.append("ask")
            rows_px.append(100.0 + (k + 1) * 0.25)
            rows_qty.append(20 + k + (m % 4))
            rows_snap.append(is_snap)
            rows_seq.append(m)

    tbl = pa.table(
        {
            "ts": pa.array(rows_ts, type=pa.timestamp("ms")),
            "side": pa.array(rows_side, type=pa.string()),
            "price": pa.array(rows_px, type=pa.float64()),
            "qty": pa.array(rows_qty, type=pa.int64()),
            "is_snapshot": pa.array(rows_snap, type=pa.bool_()),
            "seq": pa.array(rows_seq, type=pa.int64()),
        }
    )
    book_path = tmp_path / "flat_book.aura"
    aura.write_book(
        book_path,
        tbl,
        ts="ts",
        side="side",
        price="price",
        qty="qty",
        snapshot="is_snapshot",
        message_columns=["seq"],
        block_size=256,
    )
    raw = book_path.read_bytes()

    queries = [
        {"is_snapshot": True},
        {"is_snapshot": True, "side": "bid"},
        {"is_snapshot": True, "side": "ask", "qty": [20, 22]},
        {"side": "bid", "price": 99.75},
        {"side": None},
        {"price": None},
        {"side": ["bid", "ask", None]},
        {"seq": [0, 17, 34, 1200, 2400]},
        {"seq": [17, 34], "side": None},
    ]
    n = tbl.num_rows
    for q in queries:
        keep = np.ones(n, dtype=bool)
        for col, target in q.items():
            targets = target if isinstance(target, list) else [target]
            vals = tbl[col].to_pylist()
            keep &= np.array([v in targets for v in vals], dtype=bool)
        want = tbl.filter(pa.array(keep))
        for thr in (1, 4):
            got = aura.read(raw, where=q, as_arrow=True, threads=thr)
            _table_eq(got, want)

    # Filter on float price with as_float=False (fform != oform: ticks output while filtering by float value)
    got_ticks = aura.read(raw, where={"price": 99.75}, as_float=False, threads=4)
    want_px = tbl.filter(pa.compute.equal(tbl["price"], 99.75))
    assert len(got_ticks["price"]) == want_px.num_rows
    assert np.all(got_ticks["price"] == 9975)  # scale 2 decimal ticks for 99.75

    # Single-pass guarantee: read() decodes each block at most once (not 2-3x)
    nblk = aura.info(raw)["blocks"]
    before = _blocks_decoded()
    _ = aura.read(raw, where={"is_snapshot": True}, as_arrow=True, threads=4)
    assert _blocks_decoded() - before == nblk

    # F4.3: read_row_list_empty should scan the file once + touched blocks, not twice
    before = _blocks_decoded()
    sel = np.array([0, 10, n // 2, n - 1], dtype=np.int64)
    got_rows = aura.read(raw, rows=sel, as_arrow=True, threads=4)
    _table_eq(got_rows, tbl.take(sel))
    assert _blocks_decoded() - before <= nblk + len(sel)


def test_f3_wide_snapshot_and_exotic_types() -> None:
    """Wide snapshot derived level filter (with missing levels) and exotic types (f16, f32, decimal, text_form,
    bytes16, u64, null, duplicate predicates, time window + where=)."""
    # 1) Wide snapshot table with missing levels
    n_snap = 600
    ts_s = np.arange(n_snap, dtype=np.int64) * 1000
    bid_px_0 = np.array([100.0 + (i % 5) * 0.5 for i in range(n_snap)], dtype=np.float64)
    bid_qty_0 = np.array([10.0 + (i % 7) for i in range(n_snap)], dtype=np.float64)
    bid_px_1 = np.array([np.nan if i % 4 == 0 else (99.0 + (i % 3) * 0.5) for i in range(n_snap)], dtype=np.float64)
    bid_qty_1 = np.array([0.0 if i % 4 == 0 else (5.0 + (i % 3)) for i in range(n_snap)], dtype=np.float64)
    ask_px_0 = bid_px_0 + 1.0
    ask_qty_0 = bid_qty_0 + 1.0
    ask_px_1 = np.where(np.isnan(bid_px_1), np.nan, ask_px_0 + 1.0)
    ask_qty_1 = np.where(np.isnan(bid_px_1), 0.0, ask_qty_0 + 1.0)
    wide_tbl = pa.table(
        {
            "ts": pa.array(ts_s, type=pa.timestamp("ms")),
            "bid_px_0": pa.array(bid_px_0),
            "bid_qty_0": pa.array(bid_qty_0),
            "bid_px_1": pa.array(bid_px_1),
            "bid_qty_1": pa.array(bid_qty_1),
            "ask_px_0": pa.array(ask_px_0),
            "ask_qty_0": pa.array(ask_qty_0),
            "ask_px_1": pa.array(ask_px_1),
            "ask_qty_1": pa.array(ask_qty_1),
        }
    )
    wide_raw = aura.write_bytes(wide_tbl, block_size=128)
    for q in (
        {"bid_px_0": 101.0},
        {"bid_px_1": float("nan")},
        {"bid_qty_1": 0.0},
        {"bid_px_0": 100.5, "ask_px_1": 102.5},
    ):
        got = aura.read(wide_raw, where=q, as_arrow=True, threads=4)
        scanned_batches = list(aura.scan(wide_raw, where=q, as_arrow=True, threads=4))
        scanned = pa.Table.from_batches(scanned_batches, schema=got.schema) if scanned_batches else got.slice(0, 0)
        _table_eq(got, scanned)
        keep = np.ones(n_snap, dtype=bool)
        for col, target in q.items():
            arr = wide_tbl[col].to_numpy(zero_copy_only=False)
            if isinstance(target, float) and np.isnan(target):
                keep &= np.isnan(arr)
            else:
                keep &= (arr == target)
        _table_eq(got, wide_tbl.filter(pa.array(keep)))

    # 2) Exotic types + text_form + decimals + window + where=
    n = 4096
    rng = np.random.default_rng(77)
    uuids = [str(uuid.UUID(int=0x10000000000000000000000000000000 + i)) for i in range(n)]
    uuids[10] = "NOT_A_UUID"
    tpls = [f"{(i // 3600) % 24:02d}:{(i // 60) % 60:02d}:{i % 60:02d}.{i * 12345 % 1000000000:09d}" for i in range(n)]
    tpls[20] = "TPL_EXC"
    int_txt = [str(6_000_000_000 + i * 7) if i % 100 != 0 else ("-9223372036854775808" if i == 0 else "HALT") for i in range(n)]
    b16 = [uuid.UUID(int=0x20000000000000000000000000000000 + (i % 32)).bytes for i in range(n)]
    dec8 = [Decimal(f"{(i - 2000) / 100:.2f}") for i in range(n)]
    u64 = np.array([10 + i if i % 2 == 0 else ((1 << 63) + i) for i in range(n)], dtype=np.uint64)
    f32_dec = np.round((10.0 + (np.arange(n) % 40) * 0.25), 2).astype(np.float32)
    f32_raw = rng.normal(0.0, 1.0, size=n).astype(np.float32)
    f32_raw[5] = np.float32("nan")
    f16 = np.array([(i % 16) * 0.5 for i in range(n)], dtype=np.float16)
    ex_tbl = pa.table(
        {
            "ts": pa.array(np.arange(n, dtype=np.int64) * 100, type=pa.timestamp("us")),
            "u_str": pa.array(uuids, type=pa.string()),
            "t_str": pa.array(tpls, type=pa.string()),
            "i_str": pa.array(int_txt, type=pa.string()),
            "fb16": pa.array(b16, type=pa.binary(16)),
            "dec": pa.array(dec8, type=pa.decimal128(12, 2)),
            "u64": pa.array(u64, type=pa.uint64()),
            "f32d": pa.array(f32_dec, type=pa.float32()),
            "f32r": pa.array(f32_raw, type=pa.float32()),
            "f16": pa.array(f16, type=pa.float16()),
            "i8": pa.array((np.arange(n) % 20 - 10).astype(np.int8), type=pa.int8()),
            "all_null": pa.array([None] * n, type=pa.null()),
        }
    )
    ex_raw = aura.write_bytes(ex_tbl, block_size=512)

    ex_queries = [
        {"u_str": [uuids[0], uuids[10], uuids[2048]]},
        {"t_str": [tpls[1], tpls[20], tpls[3000]]},
        {"i_str": [int_txt[0], int_txt[1], "HALT"]},
        {"fb16": b16[7]},
        {"dec": [Decimal("0.00"), Decimal("-19.99"), Decimal("20.00")]},
        {"u64": [int(u64[0]), int(u64[1])]},
        {"f32d": 10.5},
        {"f32r": float("nan")},
        {"f16": 2.5},
        {"i8": [-10, 0, 9]},
        {"all_null": None},
    ]
    for q in ex_queries:
        got = aura.read(ex_raw, where=q, as_arrow=True, threads=4)
        keep = np.ones(n, dtype=bool)
        for col, target in q.items():
            targets = target if isinstance(target, list) else [target]
            vals = ex_tbl[col].to_pylist()
            if len(targets) == 1 and isinstance(targets[0], float) and np.isnan(targets[0]):
                keep &= np.array([v is not None and np.isnan(v) for v in vals], dtype=bool)
            else:
                keep &= np.array([v in targets for v in vals], dtype=bool)
        _table_eq(got, ex_tbl.filter(pa.array(keep)))

    # Window + where= together (non-matching window & partial window)
    w_got = aura.read(ex_raw, start=100_000, end=250_000, where={"i8": [0, 1]}, as_arrow=True, threads=4)
    ts_arr = ex_tbl["ts"].cast(pa.int64()).to_numpy()
    i8_arr = ex_tbl["i8"].to_numpy()
    w_keep = (ts_arr >= 100_000) & (ts_arr <= 250_000) & np.isin(i8_arr, [0, 1])
    _table_eq(w_got, ex_tbl.filter(pa.array(w_keep)))


def test_f4_large_dict_and_text_forms_edge_values() -> None:
    """Exercise F4 text_measure/text_fill (>65536 dict entries without TAB, 1..40 byte strings,
    INT64_MIN/0/10^8 boundary decimals, 15-digit templates) under 1t and 4t."""
    n = 80_000
    vocab = [f"v-{k:x}-" + ("x" * (k % 35)) for k in range(70_000)]
    big_dict = [vocab[(i * 9973) % len(vocab)] for i in range(n)]
    edge_ints = [0, 1, -1, 9, 10, 99, 100, 99999999, 100000000, -100000000, (1 << 63) - 1, -(1 << 63)]
    int_col = [str(edge_ints[i % len(edge_ints)]) if i < 200 else str(10_000_000_000 + i) for i in range(n)]
    tpl_col = [f"{(i // 3600) % 24:02d}:{(i // 60) % 60:02d}:{i % 60:02d}.{i * 99991 % 1000000000:09d}" for i in range(n)]
    tbl = pa.table(
        {
            "ts": pa.array(np.arange(n, dtype=np.int64), type=pa.timestamp("us")),
            "big": pa.array(big_dict, type=pa.string()),
            "ints": pa.array(int_col, type=pa.string()),
            "tpls": pa.array(tpl_col, type=pa.string()),
        }
    )
    raw = aura.write_bytes(tbl, block_size=16384)
    for thr in (1, 4):
        got = aura.read(raw, as_arrow=True, threads=thr)
        _table_eq(got, tbl)
