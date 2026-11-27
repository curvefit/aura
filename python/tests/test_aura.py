from __future__ import annotations

import math
import os
import tempfile
from pathlib import Path

import numpy as np
import pyarrow as pa
import pytest

import aura


def test_zero_config_numpy_and_arrow_roundtrip(tmp_path: Path) -> None:
    rng = np.random.default_rng(42)
    n = 10_000
    ts = np.cumsum(rng.integers(1, 15, size=n, dtype=np.int64)) + 1_700_000_000_000
    side = rng.integers(0, 2, size=n, dtype=np.uint8).astype(bool)
    price = np.round(5000.0 + np.cumsum(rng.choice([-0.25, 0.0, 0.25], size=n)), 2)
    qty = np.round(rng.integers(1, 500, size=n) * 0.01, 2)
    symbols = rng.choice(["ES", "NQ", "CL", "GC"], size=n)
    uuids = [os.urandom(16) for _ in range(n)]

    tbl = pa.table({
        "ts": pa.array(ts, type=pa.int64()),
        "side": pa.array(side, type=pa.bool_()),
        "price": pa.array(price, type=pa.float64()),
        "qty": pa.array(qty, type=pa.float64()),
        "symbol": pa.array(symbols, type=pa.string()),
        "id": pa.array(uuids, type=pa.binary(16)),
        "opt_note": pa.array([None if i % 5 == 0 else f"tag_{i % 3}" for i in range(n)], type=pa.string()),
    })

    out_file = tmp_path / "trades.aura"
    aura.write(out_file, tbl, metadata={"source": "unit_test"})

    meta = aura.info(out_file)
    assert meta["parent_rows"] == n
    assert meta["metadata"]["source"] == b"unit_test"

    # Full Arrow roundtrip
    got_tbl = aura.read(out_file, as_arrow=True, threads=4)
    assert got_tbl.num_rows == n
    np.testing.assert_array_equal(got_tbl["ts"].to_numpy(), ts)
    np.testing.assert_array_equal(got_tbl["side"].to_numpy(), side)
    np.testing.assert_allclose(got_tbl["price"].to_numpy(), price, atol=1e-9)
    np.testing.assert_allclose(got_tbl["qty"].to_numpy(), qty, atol=1e-9)
    assert got_tbl["symbol"].to_pylist() == symbols.tolist()
    assert got_tbl["id"].to_pylist() == uuids
    assert got_tbl["opt_note"].to_pylist() == [None if i % 5 == 0 else f"tag_{i % 3}" for i in range(n)]

    # Projected + timestamp slice
    t0, t1 = int(ts[2000]), int(ts[4500])
    sliced = aura.read(out_file, columns=["ts", "price"], start=t0, end=t1)
    mask = (ts >= t0) & (ts <= t1)
    np.testing.assert_array_equal(sliced["ts"], ts[mask])
    np.testing.assert_allclose(sliced["price"], price[mask], atol=1e-9)

    # Zero-alloc L2 block scanner
    tot_rows = 0
    px_sum = 0.0
    for blk in aura.scan(out_file, columns=["price"], as_float=True):
        tot_rows += len(blk["price"])
        px_sum += float(np.sum(blk["price"]))
    assert tot_rows == n
    assert math.isclose(px_sum, float(np.sum(price)), rel_tol=1e-11)


def test_decimal128_and_presets() -> None:
    n = 2_000
    ts = np.arange(n, dtype=np.int64) * 60_000 + 1_767_225_600_000  # 2026-01-01T00:00:00Z
    open_p = 100.0 + np.sin(np.arange(n) * 0.1)
    open_p = np.round(open_p, 2)
    close_p = np.round(open_p + np.cos(np.arange(n) * 0.2) * 0.5, 2)
    high_p = np.maximum(open_p, close_p) + 0.25
    low_p = np.minimum(open_p, close_p) - 0.25
    vol = np.round(np.arange(1, n + 1) * 1.25, 2)

    raw_bytes = aura.write_bytes(
        {"ts": ts, "open": open_p, "close": close_p, "high": high_p, "low": low_p, "volume": vol},
        schema=aura.candles(2, 2),
        block_size=512,
    )
    got = aura.read(raw_bytes, start="2026-01-01T02:00:00Z", end="2026-01-01T05:00:00Z")
    assert len(got["ts"]) == 181  # inclusive minutes from 120..300
    np.testing.assert_allclose(got["high"], high_p[120:301], atol=1e-9)
    np.testing.assert_allclose(got["low"], low_p[120:301], atol=1e-9)

    # Decimal128 input via PyArrow
    dec_arr = pa.Array.from_pandas(np.round(open_p, 2)).cast(pa.decimal128(18, 2))
    dec_tbl = pa.table({"ts": ts, "px": dec_arr})
    b2 = aura.write_bytes(dec_tbl)
    g2 = aura.read(b2)
    np.testing.assert_allclose(g2["px"], open_p, atol=1e-9)


def test_flat_orderbook_auto_grouping_and_depth_k(tmp_path: Path) -> None:
    # Build flat (ts, is_snapshot, side, price, qty) stream across multiple blocks
    rows_ts, rows_snap, rows_side, rows_px, rows_qty = [], [], [], [], []
    ref_bids: dict[int, int] = {}
    ref_asks: dict[int, int] = {}
    exp_bbo = []

    rng = np.random.default_rng(7)
    for m in range(200):
        t = 1_700_000_000_000 + m * 10
        snap = m in (0, 95)
        if snap:
            ref_bids.clear()
            ref_asks.clear()
            for d in range(8):
                bp = 50_000 - d * 5
                bq = int(rng.integers(5, 100))
                ref_bids[bp] = bq
                rows_ts.append(t); rows_snap.append(True); rows_side.append(0)
                rows_px.append(bp / 100.0); rows_qty.append(float(bq))
            for d in range(8):
                ap = 50_005 + d * 5
                aq = int(rng.integers(5, 100))
                ref_asks[ap] = aq
                rows_ts.append(t); rows_snap.append(True); rows_side.append(1)
                rows_px.append(ap / 100.0); rows_qty.append(float(aq))
        else:
            bp = 50_000 - int(rng.integers(0, 6)) * 5
            bq = 0 if rng.random() < 0.3 else int(rng.integers(1, 100))
            if bq == 0:
                ref_bids.pop(bp, None)
            else:
                ref_bids[bp] = bq
            rows_ts.append(t); rows_snap.append(False); rows_side.append(0)
            rows_px.append(bp / 100.0); rows_qty.append(float(bq))

            ap = 50_005 + int(rng.integers(0, 6)) * 5
            aq = 0 if rng.random() < 0.3 else int(rng.integers(1, 100))
            if aq == 0:
                ref_asks.pop(ap, None)
            else:
                ref_asks[ap] = aq
            rows_ts.append(t); rows_snap.append(False); rows_side.append(1)
            rows_px.append(ap / 100.0); rows_qty.append(float(aq))

        best_b = max(ref_bids.items()) if ref_bids else (None, 0)
        best_a = min(ref_asks.items()) if ref_asks else (None, 0)
        exp_bbo.append((
            t,
            math.nan if best_b[0] is None else best_b[0] / 100.0,
            float(best_b[1]),
            math.nan if best_a[0] is None else best_a[0] / 100.0,
            float(best_a[1]),
        ))

    flat = {
        "ts": np.array(rows_ts, dtype=np.int64),
        "is_snapshot": np.array(rows_snap, dtype=bool),
        "side": np.array(rows_side, dtype=np.uint8),
        "price": np.array(rows_px, dtype=np.float64),
        "qty": np.array(rows_qty, dtype=np.float64),
    }

    book_path = tmp_path / "book.aura"
    sch = aura.book(2, 0)
    sch._raw.block_target = 32  # force ~7 blocks!
    aura.write(book_path, flat, group_by=(["ts", "is_snapshot"], "side"), schema=sch)

    # Mid-day seek starting inside block 3!
    bbo = aura.read(book_path, start=1_700_000_000_000 + 110 * 10, depth=1, threads=2)
    assert len(bbo["ts"]) == 90
    for idx, m in enumerate(range(110, 200)):
        et, ebp, ebq, eap, eaq = exp_bbo[m]
        assert bbo["ts"][idx] == et
        if math.isnan(ebp):
            assert math.isnan(bbo["bid_px"][idx, 0])
        else:
            assert math.isclose(bbo["bid_px"][idx, 0], ebp, abs_tol=1e-9)
        assert math.isclose(bbo["bid_qty"][idx, 0], ebq, abs_tol=1e-9)
        if math.isnan(eap):
            assert math.isnan(bbo["ask_px"][idx, 0])
        else:
            assert math.isclose(bbo["ask_px"][idx, 0], eap, abs_tol=1e-9)
        assert math.isclose(bbo["ask_qty"][idx, 0], eaq, abs_tol=1e-9)


def test_corrupt_bytes_raise_aura_error() -> None:
    raw = bytearray(aura.write_bytes({"ts": np.arange(100, dtype=np.int64)}))
    raw[-1] ^= 0xFF
    with pytest.raises(aura.AuraError):
        aura.read(bytes(raw))
