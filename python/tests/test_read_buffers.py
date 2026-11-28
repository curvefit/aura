"""Output buffers of reads: where they come from, and that every result owns its memory."""

from __future__ import annotations

import gc

import numpy as np
import pyarrow as pa

import aura


def _table(n: int) -> pa.Table:
    rng = np.random.default_rng(7)
    ts = np.cumsum(rng.integers(1, 1000, n)).astype(np.int64)
    price = np.round(100 + np.cumsum(rng.normal(0, 0.01, n)), 2)
    qty = rng.integers(1, 500, n).astype(np.float64) / 100
    side = np.where(rng.random(n) < 0.5, "buy", "sell")
    nullable = pa.array(rng.integers(0, 9, n), mask=rng.random(n) < 0.1)
    return pa.table({"ts": pa.array(ts, pa.timestamp("ns")), "price": price, "qty": qty, "side": side,
                     "n": nullable})


def test_large_outputs_come_from_the_arrow_pool(tmp_path):
    # big decode outputs are pyarrow pool buffers (the pool keeps freed memory for the next read, so the
    # kernel does not fault in and zero fresh pages every time); the arrays own them and release them
    p = tmp_path / "t.aura"
    aura.write(p, _table(200_000))
    gc.collect()
    before = pa.total_allocated_bytes()
    got = aura.read(p, columns=["price", "qty"], threads=1)
    held = pa.total_allocated_bytes() - before
    assert held >= 2 * 8 * 200_000
    owner = got["price"]
    while isinstance(owner, np.ndarray) and owner.base is not None:
        owner = owner.base
    assert isinstance(owner, pa.Buffer)
    del got
    gc.collect()
    assert pa.total_allocated_bytes() - before < held


def test_results_are_writable_and_independent(tmp_path):
    p = tmp_path / "t.aura"
    t = _table(150_000)
    aura.write(p, t)
    a = aura.read(p, threads=2)
    b = aura.read(p, threads=1)
    for name in ("ts", "price", "qty"):
        assert a[name].flags.writeable and a[name].flags.c_contiguous, name
        assert a[name].ctypes.data % 8 == 0
    a["price"][:] = -1.0
    a["qty"].fill(0)
    assert not np.shares_memory(a["price"], b["price"])
    np.testing.assert_array_equal(b["price"], t["price"].to_numpy())
    del a
    gc.collect()
    c = aura.read(p, threads=1)  # may reuse a's memory: b must not change, c must be right
    np.testing.assert_array_equal(b["qty"], t["qty"].to_numpy())
    np.testing.assert_array_equal(c["price"], t["price"].to_numpy())
    np.testing.assert_array_equal(np.ma.getmaskarray(c["n"]), t["n"].is_null().to_numpy())
    assert aura.read(p, as_arrow=True).equals(t)


def test_depth_and_wide_reads_with_pool_buffers(tmp_path):
    n = 4000
    rng = np.random.default_rng(3)
    cols = {"timestamp": pa.array(np.arange(n, dtype=np.int64) * 1000, pa.timestamp("us"))}
    for side, sign in (("bids", -1), ("asks", 1)):
        for k in range(5):
            cols[f"{side}[{k}].price"] = np.round(100 + sign * (0.01 * (k + 1)) + rng.integers(0, 3, n) * 0.01, 2)
            cols[f"{side}[{k}].amount"] = rng.integers(1, 100, n).astype(np.float64)
    t = pa.table(cols)
    p = tmp_path / "w.aura"
    aura.write(p, t)
    assert aura.read(p, as_arrow=True).equals(t)
    got = aura.read(p, threads=1)
    for name in t.column_names:
        np.testing.assert_array_equal(np.asarray(got[name]).view(np.int64), t[name].to_numpy().view(np.int64))
