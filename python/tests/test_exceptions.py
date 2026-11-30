"""Decimal float columns with exceptions (AURA_COL_EXCEPTIONS): the few values off the decimal grid are kept
bit for bit, the rest are stored as ticks."""

from __future__ import annotations

import numpy as np
import pytest

import aura

N = 20_000


def prices(n: int = N, seed: int = 7) -> np.ndarray:
    """1-decimal prices, with about 1 in 300 values one ULP off the grid (as an interpolated median gives)."""
    rng = np.random.default_rng(seed)
    v = np.round(95_000 + np.cumsum(rng.integers(-40, 41, n)) / 10.0, 1)
    off = rng.choice(n, n // 300, replace=False)
    v[off] = np.nextafter(v[off], np.inf)
    return v


def bits(a: np.ndarray) -> list[int]:
    return np.asarray(a, dtype=np.float64).view(np.uint64).tolist()


def test_a_few_values_off_the_grid_keep_the_column_decimal() -> None:
    px = prices()
    b = aura.write_bytes({"px": px}, block_size=4096)  # several blocks, each with its own exceptions
    assert bits(aura.read(b)["px"]) == bits(px)
    col = aura.info(b)["columns"][0]
    assert col["decimals"] == 1 and col["exceptions"]
    # about the size of the same prices without the stray values; raw doubles would be several times larger
    exact = aura.write_bytes({"px": np.round(px, 1)}, block_size=4096)
    assert len(b) < len(exact) * 1.1 and len(b) * 3 < 8 * len(px)


def test_exact_columns_are_unchanged() -> None:
    px = np.round(np.linspace(1, 2, 5000), 2)
    col = aura.info(aura.write_bytes({"px": px}))["columns"][0]
    assert col["decimals"] == 2 and not col["exceptions"]


def test_special_values_nulls_and_projection() -> None:
    px = prices(5000)
    px[[10, 11, 4000]] = [-0.0, np.inf, -np.inf]
    nulls = np.zeros(len(px), dtype=bool)
    nulls[[12, 999]] = True
    other = np.arange(len(px))
    b = aura.write_bytes({"px": np.ma.MaskedArray(px, nulls), "n": other}, block_size=1000)
    got = aura.read(b)
    keep = ~nulls
    assert bits(got["px"].data[keep]) == bits(px[keep]) and got["px"].mask.tolist() == nulls.tolist()
    assert np.signbit(got["px"][10]) and got["px"][11] == np.inf and got["px"][4000] == -np.inf
    assert aura.info(b)["columns"][0]["exceptions"]
    # a reader that skips the column steps over its exceptions
    assert aura.read(b, columns=["n"])["n"].tolist() == other.tolist()
    # block by block, and as_float=False: ticks cannot hold the exceptions, so this column stays doubles
    parts = [blk["px"] for blk in aura.scan(b, as_float=False)]
    assert bits(np.ma.concatenate(parts).data[keep]) == bits(px[keep])


def test_streamed_double_columns_take_later_values_off_the_grid() -> None:
    w = aura.Writer(None, block_size=1024)
    first = np.round(np.arange(1024) * 0.25, 2)
    w.write({"x": first})
    later = np.array([0.1 + 0.2, np.nan, 1e300, 5e-324, 2.5])
    w.write({"x": later})
    got = aura.read(w.finish())["x"]
    assert bits(got[:1024]) == bits(first)
    assert bits(got[1024:][[0, 2, 3, 4]]) == bits(later[[0, 2, 3, 4]]) and np.isnan(got[1025])


def test_streamed_float32_columns_take_later_values_off_the_grid() -> None:
    import pyarrow as pa

    w = aura.Writer(None, block_size=1024)
    first = np.round(np.arange(1024) * 0.2, 1).astype(np.float32)  # 1-decimal float32 (e.g. 100.2f != 1002/10 in f64)
    w.write({"x": first})
    later = np.array([100.125, -0.0, np.inf, -np.inf, np.nan, 2.4], dtype=np.float32)
    w.write({"x": later})
    raw = w.finish()
    col = aura.info(raw)["columns"][0]
    assert col["type"] == "float" and col["decimals"] == 1 and col["exceptions"]
    assert col["compressed_bytes"] < 1024  # on-grid batch-0 float32 values do not trigger exceptions

    got = aura.read(raw)["x"]
    assert got.dtype == np.float32
    assert got[:1024].view(np.uint32).tolist() == first.view(np.uint32).tolist()
    idx = [0, 1, 2, 3, 5]
    assert got[1024:][idx].view(np.uint32).tolist() == later[idx].view(np.uint32).tolist()
    assert np.isnan(got[1028])

    tbl = aura.read(raw, as_arrow=True)
    assert tbl.schema.field("x").type == pa.float32()
    arr = tbl["x"].combine_chunks().to_numpy(zero_copy_only=False)
    assert arr[:1024].view(np.uint32).tolist() == first.view(np.uint32).tolist()
    assert arr[1024:][idx].view(np.uint32).tolist() == later[idx].view(np.uint32).tolist()
    assert np.isnan(arr[1028])


def test_the_time_column_never_has_exceptions() -> None:
    t = prices(4096)
    b = aura.write_bytes({"t": t, "v": np.arange(4096)}, ts="t")
    col = aura.info(b)["columns"][0]
    assert not col["exceptions"] and bits(aura.read(b)["t"]) == bits(t)
    assert aura.read(b, start=t[100], end=t[100])["v"].tolist() == np.flatnonzero(t == t[100]).tolist()


def test_a_damaged_exception_section_is_refused() -> None:
    px = prices(2048)
    b = bytearray(aura.write_bytes({"px": px}))
    seen = set()
    blocks = 16 + 512 + int.from_bytes(b[8:12], "little")  # the header names the column; flip only block bytes
    for pos in range(blocks, len(b) - 64):
        orig = b[pos]
        b[pos] = orig ^ 0x5A
        try:
            got = aura.read(bytes(b), verify_crc=False)["px"]
            seen.add("ok" if bits(got) == bits(px) else "changed")
        except aura.AuraError:
            seen.add("refused")
        b[pos] = orig
    assert "refused" in seen  # and no crash; changed values are what the CRC is for
    with pytest.raises(aura.AuraError):
        b[len(b) // 2] ^= 0xFF
        aura.read(bytes(b))


def test_damaged_wide_decimal_exceptions_are_refused() -> None:
    import decimal
    import pyarrow as pa
    vals = [decimal.Decimal(10**17 + 13 * k).scaleb(-9) for k in range(3000)]
    for r in (5, 900, 2999):
        vals[r] = decimal.Decimal(10**25 + r).scaleb(-9)
    t = pa.table({"d": pa.array(vals, type=pa.decimal128(38, 9))})
    b = bytearray(aura.write_bytes(t))
    blocks = 16 + 512 + int.from_bytes(b[8:12], "little")
    seen = set()
    for pos in range(blocks, len(b) - 64):
        orig = b[pos]
        b[pos] = orig ^ 0x33
        try:
            got = aura.read(bytes(b), verify_crc=False, as_arrow=True)["d"]
            seen.add("ok" if got.equals(t["d"]) else "changed")
        except aura.AuraError:
            seen.add("refused")
        b[pos] = orig
    assert "refused" in seen


def test_relations_up_to_a_power_of_ten_are_found() -> None:
    """Integer ticks at different tick sizes: the notional is price * qty / 10^3, the receive time is in
    microseconds against an exchange time in milliseconds. Nobody declares the units."""
    rng = np.random.default_rng(3)
    n = 50_000
    price = 25_000_000 + np.cumsum(rng.integers(-50, 51, n))          # 2 decimals
    qty = rng.integers(1, 200_000, n)                                   # 3 decimals
    quote = (price * qty + 500) // 1000                                 # 2 decimals, rounded half up
    ts_ms = 1_700_000_000_000 + np.cumsum(rng.integers(0, 40, n))
    recv_us = ts_ms * 1000 + rng.integers(200, 900, n)
    t = {"ts_ms": ts_ms, "recv_us": recv_us, "price": price, "qty": qty, "quote": quote}
    b = aura.write_bytes(t)
    got = aura.read(b)
    assert all(got[k].tolist() == v.tolist() for k, v in t.items())
    cols = {c["name"]: c for c in aura.info(b)["columns"]}
    assert cols["quote"]["predictor"] == "product" and cols["quote"]["compressed_bytes"] < 200
    assert cols["recv_us"]["refers_to"] == ["ts_ms"] and cols["recv_us"]["compressed_bytes"] < 1.3 * n
