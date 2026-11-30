"""The core's read surface (aura_read, aura_scan): the window matrix (window_matrix.json, the expected rows
worked out with exact fractions by window_matrix.py; tests/window_matrix.rs checks the same through Rust), bound
errors, the caller's row selection, and the open-failure texts."""
from __future__ import annotations

import datetime as dt
import json
import pathlib

import numpy as np
import pyarrow as pa
import pytest

import aura

MATRIX = json.loads((pathlib.Path(__file__).resolve().parent / "window_matrix.json").read_text())


def _column(c):
    vals = [float("nan") if v == "nan" else v for v in c["values"]]
    t = c["type"]
    if t.startswith("timestamp"):
        return pa.array(vals, pa.timestamp(t[10:-1]))
    if t == "date64":
        return pa.array(vals, pa.int64()).cast(pa.date64())
    if t == "date32":
        return pa.array(vals, pa.int32()).cast(pa.date32())
    if t == "halffloat":
        return pa.array(np.array([np.nan if v is None else v for v in vals], np.float16),
                        mask=np.array([v is None for v in vals]))
    typ = {"int64": pa.int64(), "uint64": pa.uint64(), "double": pa.float64(), "float": pa.float32()}[t]
    return pa.array(vals, typ)


def _bound(b):
    if b is None:
        return None
    k = b["kind"]
    if k in ("int", "uint", "float"):
        return b["value"]
    if k == "text":
        return b["text"]
    if k == "date":
        return dt.date(1970, 1, 1) + dt.timedelta(days=b["days"])
    return np.datetime64(b["secs"] * 10**9 + b["nanos"], "ns")


@pytest.mark.parametrize("case", MATRIX["cases"], ids=[c["name"] for c in MATRIX["cases"]])
def test_window_matrix(case):
    t = pa.table({"t": _column(case), "v": np.arange(len(case["values"]), dtype=np.int64)})
    raw = aura.write_bytes(t, ts="t", block_size=16)
    assert aura.info(raw)["time_column"] == "t"
    for (lo, hi), want in zip(case["bounds"], case["expect"]):
        a, b = _bound(lo), _bound(hi)
        assert aura.read(raw, start=a, end=b)["v"].tolist() == want, (lo, hi)
        assert aura.read(raw, start=a, end=b, columns=["v"], as_arrow=True)["v"].to_pylist() == want, (lo, hi)
        assert [x for blk in aura.scan(raw, start=a, end=b) for x in blk["v"].tolist()] == want, (lo, hi)


def test_bounds_the_core_refuses():
    raw = aura.write_bytes({"ts": 1_700_000_000_000 + np.arange(10)})
    for bad in ("yesterday", "2025-02-30", "2025-06-01T25:00:00", "2025-06-01T10:00:00+0x", "2025-06-01T10"):
        with pytest.raises(ValueError, match="cannot parse"):
            aura.read(raw, start=bad)
    with pytest.raises(ValueError, match="end=inf is not a time"):
        aura.read(raw, end=float("inf"))
    with pytest.raises(TypeError, match="not a bool"):
        aura.read(raw, start=True)
    with pytest.raises(aura.AuraError, match="no time column"):
        aura.read(aura.write_bytes({"a": np.arange(3)}, ts=False), end="2025-01-01")


def test_the_core_filter_skips_blocks_and_keeps_rows():
    n = 4000
    raw = aura.write_bytes({"ts": np.arange(n, dtype=np.int64) + 10**12, "v": np.arange(n) * 3}, block_size=256)
    with aura._File(raw, True) as f:
        k: list = []
        r = aura._core_read(f, ["v"], None, None, where=aura._predicates({"v": [15, 18, 3000, 11997, 1]}, k))
        assert aura._wrap(f, r, False)["v"].tolist() == [15, 18, 3000, 11997]
        w = aura._core_read(f, ["v"], 10**12 + 100, 10**12 + 1099, where=aura._predicates({"v": [300, 1800, 15]}, k))
        assert aura._wrap(f, w, False)["v"].tolist() == [300, 1800]
        none = aura._core_read(f, ["ts", "v"], None, None, where=aura._predicates({"v": [2]}, k))
        assert none.rows == 0 and [o.length for o in none.cols] == [0, 0]
        with pytest.raises(TypeError, match="expected number for integer column, got str"):
            aura._core_read(f, ["v"], None, None, where=aura._predicates({"v": ["3"]}, k))
        with pytest.raises(KeyError, match="available"):
            aura._core_read(f, ["v"], None, None, where=aura._predicates({"w": [3]}, k))


def test_open_failures_say_why(tmp_path):
    good = aura.write_bytes({"ts": np.arange(100), "v": np.arange(100)})
    cases = {
        "not an Aura file": b"PAR1" + good[4:],
        "is empty": b"",
        "format version 3": good[:4] + bytes([3]) + good[5:],
        "newer release": good[:4] + bytes([200]) + good[5:],
        "no 'AIX1' trailer": good[:-1],
    }
    for want, data in cases.items():
        with pytest.raises(aura.AuraError, match=want):
            aura.read(data)
        p = tmp_path / "x.aura"
        p.write_bytes(data)
        with pytest.raises(aura.AuraError, match=want):
            aura.read(p)
    with pytest.raises(FileNotFoundError, match="no such file"):
        aura.read(tmp_path / "missing.aura")
    with pytest.raises(IsADirectoryError):
        aura.read(tmp_path)


def test_bounds_before_1970_on_a_float_time_column():
    """Moments before the epoch are negative rationals: the core's exact compare of a double with them (found by the
    fuzzer: it shifted negative numbers) rounds toward the range on both signs."""
    t = np.array([-3e8, -1.5, -0.25, 0.0, 2.5, 1.7e9])  # seconds
    raw = aura.write_bytes({"t": t, "v": np.arange(6)}, ts="t")
    assert aura.read(raw, start="1960-06-01", end="1969-12-31T23:59:59.75Z")["v"].tolist() == [0, 1, 2]
    assert aura.read(raw, start=np.datetime64(-1_500_000_001, "ns"), end=-0.25)["v"].tolist() == [1, 2]
    assert aura.read(raw, end=np.datetime64(-1_499_999_999, "ns"))["v"].tolist() == [0, 1]
