"""Tests for parallel OHLCV bar synthesis (`aura.ohlcv` / `aura_ohlcv`)."""

from __future__ import annotations

import datetime as dt
import math

import numpy as np
import pytest

import aura

pa = pytest.importorskip("pyarrow")


def naive_ohlcv(
    ts: np.ndarray,
    px: np.ndarray,
    qty: np.ndarray | None,
    interval: int,
    *,
    start: int | None = None,
    end: int | None = None,
    mask: np.ndarray | None = None,
    is_int: bool = False,
) -> dict[str, np.ndarray]:
    """Independent reference OHLCV implementation using exact (ts, row_idx) order for open/close."""
    buckets: dict[int, list] = {}
    n = len(ts)
    for i in range(n):
        if mask is not None and not mask[i]:
            continue
        t = ts[i]
        p = px[i]
        if t is None or p is None:
            continue
        if isinstance(p, (float, np.floating)) and math.isnan(float(p)):
            continue
        ti = int(t)
        if start is not None and ti < start:
            continue
        if end is not None and ti > end:
            continue
        pv = int(p) if is_int else float(p)
        if qty is None or qty[i] is None:
            qv = 0 if is_int else 0.0
        else:
            qraw = qty[i]
            if isinstance(qraw, (float, np.floating)) and math.isnan(float(qraw)):
                qv = 0 if is_int else 0.0
            else:
                qv = int(qraw) if is_int else float(qraw)

        b = (ti // interval) * interval
        rec = buckets.get(b)
        key = (ti, i)
        if rec is None:
            buckets[b] = [key, pv, key, pv, pv, pv, qv, 1]
        else:
            if key < rec[0]:
                rec[0], rec[1] = key, pv
            if key > rec[2]:
                rec[2], rec[3] = key, pv
            if pv > rec[4]:
                rec[4] = pv
            if pv < rec[5]:
                rec[5] = pv
            rec[6] += qv
            rec[7] += 1

    keys = sorted(buckets.keys())
    vt = np.int64 if is_int else np.float64
    return {
        "ts": np.array(keys, dtype=np.int64),
        "open": np.array([buckets[k][1] for k in keys], dtype=vt),
        "high": np.array([buckets[k][4] for k in keys], dtype=vt),
        "low": np.array([buckets[k][5] for k in keys], dtype=vt),
        "close": np.array([buckets[k][3] for k in keys], dtype=vt),
        "volume": np.array([buckets[k][6] for k in keys], dtype=vt),
        "count": np.array([buckets[k][7] for k in keys], dtype=np.int64),
    }


def _assert_bars_match(got: dict[str, np.ndarray], want: dict[str, np.ndarray], *, is_int: bool = False) -> None:
    np.testing.assert_array_equal(got["ts"].astype(np.int64), want["ts"])
    np.testing.assert_array_equal(got["count"], want["count"])
    if is_int:
        for k in ("open", "high", "low", "close", "volume"):
            assert got[k].dtype == np.int64
            np.testing.assert_array_equal(got[k], want[k])
    else:
        for k in ("open", "high", "low", "close"):
            assert got[k].dtype == np.float64
            np.testing.assert_allclose(got[k], want[k], rtol=0, atol=1e-12)
        np.testing.assert_allclose(got["volume"], want["volume"], rtol=1e-11, atol=1e-9)


def _make_trades(n: int = 200_000, seed: int = 42) -> tuple[np.ndarray, np.ndarray, np.ndarray]:
    rng = np.random.default_rng(seed)
    base_us = 1_767_225_600_000_000  # 2026-01-01T00:00:00Z in us
    dt_us = rng.integers(0, 40_000, size=n, dtype=np.int64)
    ts = base_us + np.cumsum(dt_us)
    steps = rng.integers(-5, 6, size=n, dtype=np.int64)
    px_ticks = 500_000 + np.cumsum(steps)
    qt_ticks = rng.integers(1, 5000, size=n, dtype=np.int64)
    return ts, px_ticks, qt_ticks


def test_ohlcv_intervals_and_threads(tmp_path):
    ts, px_i, qt_i = _make_trades(200_000, seed=1)
    px = px_i / 100.0
    qt = qt_i / 10.0
    p = tmp_path / "trades.aura"
    aura.write(
        p,
        {
            "id": np.arange(len(ts), dtype=np.int64),
            "ts": ts.view("datetime64[us]"),
            "price": px,
            "qty": qt,
            "side": (np.arange(len(ts)) % 2 == 0),
        },
        block_size=32768,
    )

    for iv_arg, iv_us in [
        ("100ms", 100_000),
        ("1s", 1_000_000),
        ("5s", 5_000_000),
        ("1m", 60_000_000),
        ("7m", 420_000_000),
        ("1h", 3_600_000_000),
        (250_000, 250_000),
    ]:
        want = naive_ohlcv(ts, px, qt, iv_us)
        g1 = aura.ohlcv(p, iv_arg, price="price", qty="qty", threads=1)
        g4 = aura.ohlcv(p, iv_arg, price="price", qty="qty", threads=4)
        assert g1["ts"].dtype == np.dtype("datetime64[us]")
        _assert_bars_match(g1, want)
        _assert_bars_match(g4, want)
        # Bit-exact across thread counts on ts/OHLC/count; volume within 1 ULP for float64 associativity
        for k in ("ts", "open", "high", "low", "close", "count"):
            np.testing.assert_array_equal(g1[k], g4[k])
        np.testing.assert_allclose(g1["volume"], g4["volume"], rtol=1e-13, atol=1e-12)


def test_ohlcv_int64_ticks_and_decimal(tmp_path):
    ts, px_i, qt_i = _make_trades(150_000, seed=2)

    # 1. Pure int64 tick columns
    p_i64 = tmp_path / "ticks.aura"
    aura.write(p_i64, {"ts": ts, "price": px_i, "qty": qt_i}, ts="ts", block_size=32768)

    want_i = naive_ohlcv(ts, px_i, qt_i, 1_000_000, is_int=True)
    got_t = aura.ohlcv(p_i64, "1s", price="price", qty="qty", as_float=False, threads=4)
    _assert_bars_match(got_t, want_i, is_int=True)

    got_f = aura.ohlcv(p_i64, "1s", price="price", qty="qty", as_float=True, threads=4)
    want_f = naive_ohlcv(ts, px_i.astype(np.float64), qt_i.astype(np.float64), 1_000_000)
    _assert_bars_match(got_f, want_f)

    # 2. Arrow decimal128(18, 2) & decimal128(18, 1) -> exact tick fast path AND float conversion
    p_dec = tmp_path / "dec.aura"
    import decimal
    px_dec = pa.array([decimal.Decimal(int(x)) / decimal.Decimal(100) for x in px_i[:2000]], type=pa.decimal128(18, 2))
    qt_dec = pa.array([decimal.Decimal(int(x)) / decimal.Decimal(10) for x in qt_i[:2000]], type=pa.decimal128(18, 1))
    tbl = pa.table({
        "ts": pa.array(ts[:2000], type=pa.timestamp("us", tz="UTC")),
        "price": px_dec,
        "qty": qt_dec,
    })
    aura.write(p_dec, tbl, block_size=512)

    got_dec_ticks = aura.ohlcv(p_dec, "1s", price="price", qty="qty", as_float=False, threads=4)
    _assert_bars_match(got_dec_ticks, naive_ohlcv(ts[:2000], px_i[:2000], qt_i[:2000], 1_000_000, is_int=True), is_int=True)

    got_dec_f = aura.ohlcv(p_dec, "1s", price="price", qty="qty", as_float=True, threads=4)
    _assert_bars_match(got_dec_f, naive_ohlcv(ts[:2000], px_i[:2000] / 100.0, qt_i[:2000] / 10.0, 1_000_000))

    # Arrow output preserves timestamp timezone
    atbl = aura.ohlcv(p_dec, "1s", price="price", qty="qty", as_arrow=True, threads=2)
    assert isinstance(atbl, pa.Table)
    assert atbl.schema.field("ts").type == pa.timestamp("us", tz="UTC")
    assert atbl.num_rows == len(got_dec_f["ts"])


def test_ohlcv_window_and_where_key_stats(tmp_path):
    ts, px_i, qt_i = _make_trades(100_000, seed=3)
    # 4 contiguous symbol regions across blocks so Format 1.2 key_stats prunes blocks
    syms = np.empty(len(ts), dtype=object)
    syms[:25_000] = "BTC"
    syms[25_000:50_000] = "ETH"
    syms[50_000:75_000] = "SOL"
    syms[75_000:] = "BTC"

    p = tmp_path / "multi.aura"
    aura.write(
        p,
        {"ts": ts.view("datetime64[us]"), "symbol": syms, "price": px_i, "qty": qt_i},
        key="symbol",
        block_size=16384,
    )

    # Time window spanning partial + interior blocks
    s_us = int(ts[10_000])
    e_us = int(ts[65_000])
    want_w = naive_ohlcv(ts, px_i, qt_i, 1_000_000, start=s_us, end=e_us, is_int=True)
    got_w = aura.ohlcv(p, "1s", price="price", qty="qty", start=s_us, end=e_us, as_float=False, threads=4)
    _assert_bars_match(got_w, want_w, is_int=True)

    # ISO-8601 / datetime bounds
    s_dt = dt.datetime.fromtimestamp(s_us / 1e6, tz=dt.timezone.utc)
    e_dt = dt.datetime.fromtimestamp(e_us / 1e6, tz=dt.timezone.utc)
    got_dt = aura.ohlcv(p, "1s", price="price", qty="qty", start=s_dt, end=e_dt, as_float=False, threads=4)
    _assert_bars_match(got_dt, want_w, is_int=True)

    # Empty window
    got_empty = aura.ohlcv(p, "1s", price="price", qty="qty", start=int(ts[-1]) + 10_000_000)
    assert len(got_empty["ts"]) == 0
    assert len(got_empty["open"]) == 0
    assert len(got_empty["count"]) == 0

    # where filter (single symbol + multi symbol + non-matching)
    mask_btc = syms == "BTC"
    want_btc = naive_ohlcv(ts, px_i, qt_i, 5_000_000, mask=mask_btc, is_int=True)
    got_btc = aura.ohlcv(p, "5s", price="price", qty="qty", where={"symbol": "BTC"}, as_float=False, threads=4)
    _assert_bars_match(got_btc, want_btc, is_int=True)

    mask_es = (syms == "ETH") | (syms == "SOL")
    want_es = naive_ohlcv(ts, px_i, qt_i, 5_000_000, start=s_us, end=e_us, mask=mask_es, is_int=True)
    got_es = aura.ohlcv(
        p, "5s", price="price", qty="qty", start=s_us, end=e_us,
        where={"symbol": ["ETH", "SOL"]}, as_float=False, threads=4,
    )
    _assert_bars_match(got_es, want_es, is_int=True)

    got_none = aura.ohlcv(p, "1s", price="price", qty="qty", where={"symbol": "DOGE"})
    assert len(got_none["ts"]) == 0


def test_ohlcv_out_of_order_and_shuffled(tmp_path):
    rng = np.random.default_rng(99)
    n = 40_000
    base = 1_767_225_600_000_000
    # Include deliberate tied timestamps and globally shuffled multi-block order
    ts = base + rng.integers(0, 600_000_000, size=n, dtype=np.int64)
    # Force explicit ties at bucket boundaries
    ts[:10] = base + 1_000_000
    px_i = rng.integers(1000, 9999, size=n, dtype=np.int64)
    qt_i = rng.integers(1, 500, size=n, dtype=np.int64)

    p = tmp_path / "shuffled.aura"
    aura.write(p, {"ts": ts, "price": px_i, "qty": qt_i}, ts="ts", block_size=8192)

    want = naive_ohlcv(ts, px_i, qt_i, 10_000_000, is_int=True)
    g1 = aura.ohlcv(p, "10s", price="price", qty="qty", as_float=False, threads=1)
    g4 = aura.ohlcv(p, "10s", price="price", qty="qty", as_float=False, threads=4)
    _assert_bars_match(g1, want, is_int=True)
    _assert_bars_match(g4, want, is_int=True)

    # Also test float64 shuffled path
    pf = tmp_path / "shuffled_f64.aura"
    px_f = px_i / 100.0
    qt_f = qt_i / 10.0
    aura.write(pf, {"ts": ts, "price": px_f, "qty": qt_f}, ts="ts", block_size=8192)
    want_f = naive_ohlcv(ts, px_f, qt_f, 10_000_000)
    gf1 = aura.ohlcv(pf, "10s", price="price", qty="qty", threads=1)
    gf4 = aura.ohlcv(pf, "10s", price="price", qty="qty", threads=4)
    _assert_bars_match(gf1, want_f)
    _assert_bars_match(gf4, want_f)


def test_ohlcv_nulls_nans_and_types(tmp_path):
    base = 1_767_225_600_000  # ms
    ts_list = [base + i * 250 for i in range(200)]
    ts_list[10] = None
    ts_list[50] = None
    px_list = [100.0 + (i % 7) * 0.5 for i in range(200)]
    px_list[20] = None
    px_list[30] = float("nan")
    qt_list = [float(i + 1) for i in range(200)]
    qt_list[40] = None
    qt_list[41] = float("nan")

    p = tmp_path / "nulls.aura"
    tbl = pa.table({
        "ts": pa.array(ts_list, type=pa.timestamp("ms")),
        "price": pa.array(px_list, type=pa.float64()),
        "qty": pa.array(qt_list, type=pa.float64()),
        "f32": pa.array([None if x is None else np.float32(x) for x in px_list], type=pa.float32()),
        "u64": pa.array([i + 1 for i in range(200)], type=pa.uint64()),
    })
    aura.write(p, tbl, block_size=64)

    want = naive_ohlcv(ts_list, px_list, qt_list, 1000)
    got = aura.ohlcv(p, "1s", price="price", qty="qty", threads=2)
    _assert_bars_match(got, want)

    # qty=None => volume all zeros
    want_noqty = naive_ohlcv(ts_list, px_list, None, 1000)
    got_noqty = aura.ohlcv(p, "1s", price="price", threads=2)
    _assert_bars_match(got_noqty, want_noqty)
    assert np.all(got_noqty["volume"] == 0.0)

    # float32 price + uint64 qty + in-memory bytes source
    got_f32 = aura.ohlcv(p.read_bytes(), "1s", price="f32", qty="u64", threads=2)
    assert len(got_f32["ts"]) == len(want["ts"])
    np.testing.assert_allclose(got_f32["open"], want["open"], rtol=0, atol=1e-5)

    # price == qty edge case
    got_same = aura.ohlcv(p, "1s", price="price", qty="price", threads=2)
    want_same = naive_ohlcv(ts_list, px_list, px_list, 1000)
    _assert_bars_match(got_same, want_same)


def test_ohlcv_override_ts_and_errors(tmp_path):
    p = tmp_path / "plain.aura"
    aura.write(
        p,
        {
            "t_ms": np.array([1_767_225_600_000, 1_767_225_600_500, 1_767_225_601_200], dtype=np.int64),
            "price": np.array([10.0, 12.0, 11.0]),
            "sym": np.array(["A", "A", "A"], dtype=object),
        },
        ts=False,
    )

    # File has no indexed time column => error unless ts= is passed
    with pytest.raises(aura.AuraError):
        aura.ohlcv(p, "1s", price="price")

    got = aura.ohlcv(p, "1s", price="price", ts="t_ms")
    assert len(got["ts"]) == 2
    assert list(got["open"]) == [10.0, 11.0]
    assert list(got["close"]) == [12.0, 11.0]

    # Error cases
    with pytest.raises(KeyError):
        aura.ohlcv(p, "1s", price="missing", ts="t_ms")
    with pytest.raises(TypeError):
        aura.ohlcv(p, "1s", price="sym", ts="t_ms")
    with pytest.raises(ValueError):
        aura.ohlcv(p, "0s", price="price", ts="t_ms")
    with pytest.raises(ValueError):
        aura.ohlcv(p, "500us", price="price", ts="t_ms")  # finer than ms
    with pytest.raises(ValueError):
        aura.ohlcv(p, 0, price="price", ts="t_ms")
    with pytest.raises(TypeError):
        aura.ohlcv(p, True, price="price", ts="t_ms")

    # Corrupted block payload triggers CRC error when verify_crc=True
    p_big = tmp_path / "for_crc.aura"
    ts_b, px_b, qt_b = _make_trades(5_000, seed=7)
    aura.write(p_big, {"ts": ts_b, "price": px_b, "qty": qt_b}, ts="ts")
    raw = bytearray(p_big.read_bytes())
    raw[len(raw) // 2] ^= 0xFF
    p2 = tmp_path / "corrupt.aura"
    p2.write_bytes(bytes(raw))
    with pytest.raises(aura.AuraError):
        aura.ohlcv(p2, "1s", price="price", qty="qty", verify_crc=True)
