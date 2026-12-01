"""Predictors the planner finds from the data alone: per-key series (KEY_STEP, KEY_STATE) and the step of
one column from the step of another (DELTA_DIFF)."""

from __future__ import annotations

import ctypes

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
    blocks = 16 + 512 + int.from_bytes(b[8:12], "little")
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


def test_causal_dag_caps_transitive_fan_in() -> None:
    """A long chain of correlated columns breaks into bounded dependency subtrees so projecting one column
    never has to decode the whole table."""
    rng = np.random.default_rng(11)
    n = 16_000
    cols: dict[str, np.ndarray] = {}
    cur = 100_000 + np.cumsum(rng.integers(-5, 6, n))
    cols["c00"] = cur
    for k in range(1, 30):
        cur = cur + rng.integers(-2, 3, n)
        cols[f"c{k:02d}"] = cur
    b = aura.write_bytes(cols)
    got = aura.read(b, columns=["c29"])
    assert np.array_equal(got["c29"], cols["c29"])

    with aura._File(b, True) as f:
        for idx in range(f.ncolumns):
            want = aura._core.AuraMaskC()
            deps = aura._core.AuraMaskC()
            want.w[idx >> 6] = 1 << (idx & 63)
            f.lib.aura_file_deps_mask(f.ptr, ctypes.byref(want), ctypes.byref(deps))
            fan_in = sum(int(deps.w[w]).bit_count() for w in range(4))
            # No hard cap: every reference is charged its decode work (planner.c, plan_ref_ins), so a chain stops
            # where the charge passes the bytes it saves. A table of 16,000 rows is planned on a sample of 1,000
            # rows (one row in 16), where a lane's fixed header weighs more than in 4,096 and a reference looks a
            # little better: measured 7 to 8 over three seeds here (6 to 7 with the fixed sample of 4,096 rows,
            # and still 6 for a table of a block or more).
            assert fan_in <= 8, (f.names[idx], fan_in)
    info = {c["name"]: c for c in aura.info(b)["columns"]}
    assert info["c29"]["compressed_bytes"] < n


def test_product_predictor_survives_upstream_dependencies() -> None:
    """MDL dependency weighting still picks PRODUCT(price, qty) when price and qty depend on earlier columns."""
    rng = np.random.default_rng(19)
    n = 16_000
    ts = 1_700_000_000_000 + np.cumsum(rng.integers(0, 5, n))
    side = rng.integers(0, 2, n) == 1
    best_match = np.ones(n, dtype=bool)
    step = rng.choice([0, 0, 0, 1, 2], n) * np.where(side, -1, 1)
    price = np.round((50_000_00 + np.cumsum(step)) / 100.0, 2)
    qty = np.round(rng.integers(1, 500, n) / 1000.0, 3)
    quote_qty = np.round(price * qty, 5)
    tbl = {
        "time": ts,
        "is_buyer_maker": side,
        "is_best_match": best_match,
        "id": np.arange(1, n + 1, dtype=np.int64),
        "price": price,
        "qty": qty,
        "quote_qty": quote_qty,
    }
    b = aura.write_bytes(tbl)
    got = aura.read(b)
    assert np.array_equal(got["quote_qty"], quote_qty)
    cols = {c["name"]: c for c in aura.info(b)["columns"]}
    assert cols["quote_qty"]["predictor"] == "product"
    assert set(cols["quote_qty"]["refers_to"]) == {"price", "qty"}
    assert cols["quote_qty"]["compressed_bytes"] < 256


def test_planner_samples_across_first_block_for_late_interleaving() -> None:
    """If the first few thousand rows belong to one key and interleaving starts later in block 0,
    stratified block-0 sampling still discovers per-key prediction."""
    rng = np.random.default_rng(12)
    n_mono = 8_000
    n_rest = 32_000
    sym_rest = rng.integers(0, 200, n_rest)
    sym_ids = np.concatenate([np.zeros(n_mono, dtype=np.int64), sym_rest])
    n = len(sym_ids)
    seq = np.zeros(n, np.int64)
    counts = np.zeros(200, np.int64)
    for i, k in enumerate(sym_ids):
        counts[k] += 1
        seq[i] = counts[k]
    t = {"sym": np.array([f"S{k:03d}" for k in sym_ids]), "seq": seq}
    b = aura.write_bytes(t, block_size=65536)
    got = aura.read(b)
    assert np.array_equal(got["sym"], t["sym"])
    assert np.array_equal(got["seq"], t["seq"])
    cols = {c["name"]: c for c in aura.info(b)["columns"]}
    assert cols["seq"]["predictor"] == "key_step" and cols["seq"]["refers_to"] == ["sym"]
    assert cols["seq"]["compressed_bytes"] < n // 4

