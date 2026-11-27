"""Predictors the planner finds from the data alone: per-key series (KEY_STEP, KEY_STATE) and the step of
one column from the step of another (DELTA_DIFF)."""

from __future__ import annotations

import numpy as np
import pyarrow as pa
import pytest

import aura

N = 40_000


def tape(seed: int = 5) -> dict[str, np.ndarray]:
    """An interleaved tape of 300 symbols: a per-symbol counter, sticky per-symbol prices and sizes."""
    rng = np.random.default_rng(seed)
    sym = rng.integers(0, 300, N)
    seq = np.zeros(N, np.int64)
    price = np.zeros(N, np.int64)
    size = np.zeros(N, np.int64)
    last_p = rng.integers(1_000, 500_000, 300)
    last_s = rng.integers(1, 50, 300) * 100
    count = np.zeros(300, np.int64)
    for t, k in enumerate(sym):
        count[k] += 1
        seq[t] = count[k]
        if rng.random() < 0.15:
            last_p[k] += rng.integers(-3, 4)
        if rng.random() < 0.3:
            last_s[k] = rng.integers(0, 50) * 100
        price[t], size[t] = last_p[k], last_s[k]
    ts = 34_200_000_000 + np.cumsum(rng.integers(0, 2_000_000, N))
    return {"ts": ts, "sym": np.array([f"S{k:03d}" for k in sym]), "seq": seq, "price": price, "size": size}


def test_interleaved_series_are_predicted_per_key() -> None:
    t = tape()
    b = aura.write_bytes(t, block_size=8192)  # several blocks: each one starts its keys afresh
    got = aura.read(b)
    assert all(got[k].tolist() == v.tolist() for k, v in t.items())
    cols = {c["name"]: c for c in aura.info(b)["columns"]}
    assert cols["seq"]["predictor"] == "key_step" and cols["seq"]["refers_to"] == ["sym"]
    assert cols["seq"]["compressed_bytes"] < N // 8  # +1 per key: under a bit a row, first values included
    assert cols["price"]["predictor"] in ("key_step", "key_state") and cols["price"]["refers_to"] == ["sym"]
    # the value columns cost about what they cost with each symbol's rows stored together (the order of the
    # symbols is information of its own, and every block learns its symbols' first values again)
    order = np.lexsort((np.arange(N), t["sym"]))
    grouped = aura.write_bytes({k: v[order] for k, v in t.items() if k != "ts"}, block_size=8192)

    def values(raw: bytes) -> int:
        return sum(c["compressed_bytes"] for c in aura.info(raw)["columns"] if c["name"] in ("seq", "price", "size"))
    assert values(b) < 1.5 * values(grouped)


@pytest.mark.parametrize("key_type", ["int", "str", "wide"])
def test_key_predictors_with_nulls(key_type: str) -> None:
    """Short key ranges (string ids, small codes) index a flat table, wide ones a hash table: same result."""
    t = tape(7)
    key = t["sym"] if key_type == "str" else np.char.lstrip(t["sym"], "S").astype(np.int64)
    if key_type == "wide":
        key = key * 1_000_003 - 7_000_000_000
    rng = np.random.default_rng(1)
    vnull = rng.random(N) < 0.02
    knull = rng.random(N) < 0.01
    tbl = pa.table({
        "key": pa.array(key, mask=knull),
        "seq": pa.array(t["seq"], mask=vnull),
        "size": pa.array(t["size"]),
    })
    b = aura.write_bytes(tbl, block_size=4096)
    assert aura.read(b, as_arrow=True).equals(tbl)
    assert aura.read(b, columns=["size"], as_arrow=True)["size"].equals(tbl["size"])


def test_step_of_a_reference_in_other_units() -> None:
    rng = np.random.default_rng(2)
    exch_ms = 1_700_000_000_000 + np.cumsum(rng.integers(0, 30, N))
    recv_ns = exch_ms * 1_000_000 + 4_000_000 + np.cumsum(rng.integers(-2_000, 2_001, N))  # drifting latency
    t = {"exch_ms": exch_ms, "recv_ns": recv_ns}
    b = aura.write_bytes(t)
    got = aura.read(b)
    assert got["recv_ns"].tolist() == recv_ns.tolist()
    col = {c["name"]: c for c in aura.info(b)["columns"]}["recv_ns"]
    assert col["predictor"] == "delta_diff" and col["refers_to"] == ["exch_ms"]
    assert col["compressed_bytes"] < 2 * N  # the latency's drift, not the clock


def test_damaged_key_lanes_are_refused_or_caught() -> None:
    t = tape(9)
    b = bytearray(aura.write_bytes({k: t[k][:6000] for k in ("sym", "seq", "price")}))
    blocks = 16 + int.from_bytes(b[8:12], "little")
    seen = set()
    for pos in range(blocks, len(b) - 64, 3):
        orig = b[pos]
        b[pos] = orig ^ 0x55
        try:
            aura.read(bytes(b), verify_crc=False)
            seen.add("read")
        except aura.AuraError:
            seen.add("refused")
        b[pos] = orig
    assert "refused" in seen


@pytest.mark.parametrize("dtype", [np.float32, np.float64])
def test_computed_float_columns_are_coded_in_ulps(dtype: type) -> None:
    """Ratios, shares and percentage changes of other columns, including divisions by zero (inf, NaN), -0.0
    and nulls: stored as their distance in ULPs from the expression, bit for bit."""
    rng = np.random.default_rng(4)
    n = 20_000
    buy = rng.integers(0, 5_000, n).astype(np.float64)
    sell = rng.integers(0, 5_000, n).astype(np.float64)
    sell[::97] = 0.0  # buy / 0 -> inf, 0 / 0 -> NaN
    buy[::389] = 0.0
    with np.errstate(all="ignore"):
        ratio = (buy / sell).astype(dtype)
        share = (buy / (buy + sell)).astype(dtype)
        pct = ((buy - np.roll(buy, 1)) / np.roll(buy, 1) * 100.0).astype(dtype)
    share[5] = -0.0
    nulls = rng.random(n) < 0.01
    tbl = pa.table({"buy": buy, "sell": sell, "ratio": ratio, "share": pa.array(share, mask=nulls), "pct": pct})
    b = aura.write_bytes(tbl)
    got = aura.read(b, as_arrow=True)
    for name in ("ratio", "share", "pct"):
        x, y = tbl[name].combine_chunks(), got[name].combine_chunks()
        assert x.is_null().equals(y.is_null())
        bits = np.uint32 if dtype == np.float32 else np.uint64
        xv = x.fill_null(0).to_numpy(zero_copy_only=False).view(bits)
        yv = y.fill_null(0).to_numpy(zero_copy_only=False).view(bits)
        assert np.array_equal(xv, yv), name
    cols = {c["name"]: c for c in aura.info(b)["columns"]}
    for name in ("ratio", "share"):
        assert cols[name]["predictor"] == "float_expr", (name, cols[name])
        assert cols[name]["compressed_bytes"] < n // 4  # a couple of bits a row instead of 32 or 64
