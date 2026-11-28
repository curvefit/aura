"""Fast read paths must give exactly what the general ones give."""
from __future__ import annotations

import ctypes
from ctypes import POINTER, byref, c_int32, c_uint8, c_void_p

import numpy as np
import pyarrow as pa
import pytest

import aura
from conftest import assert_tables_identical
from test_book import wide_snapshots


def _both(monkeypatch, raw, **kw):
    """(core writes the level columns, Python unfolds the level rows) for the same read"""
    direct = aura.read(raw, **kw)
    with monkeypatch.context() as m:
        m.setattr(aura, "_wide_direct_ok", lambda f, slots: False)
        general = aura.read(raw, **kw)
    return direct, general


def _same(a, b):
    if isinstance(a, pa.Table):
        assert_tables_identical(a, b)
        return
    assert list(a) == list(b)
    for k in a:
        x, y = a[k], b[k]
        assert type(x) is type(y) and x.dtype == y.dtype, k
        if isinstance(x, np.ma.MaskedArray):
            assert np.array_equal(np.ma.getmaskarray(x), np.ma.getmaskarray(y)), k
            x, y = x.data, y.data
        assert np.array_equal(x, y, equal_nan=x.dtype.kind == "f"), k


@pytest.mark.parametrize("missing,ints", [(None, False), ("nan", False), ("null", False), ("null", True), (None, True)])
def test_wide_levels_written_by_the_core_match_the_python_unfold(monkeypatch, missing, ints):
    t = wide_snapshots(n=9000, depth=7, seed=11, missing=missing, ints=ints)
    raw = aura.write_bytes(t, block_size=1024)
    assert aura.info(raw)["book_layout"] == "wide"
    ts = t["timestamp"].to_numpy()
    lo, hi = int(ts[3000]), int(ts[5200])
    level = [c for c in t.column_names if c not in ("timestamp", "seq")]
    for kw in (dict(), dict(as_arrow=True), dict(as_float=False), dict(as_float=False, as_arrow=True),
               dict(start=lo, end=hi), dict(start=lo, end=hi, as_arrow=True), dict(threads=3),
               dict(columns=[level[5], "seq", level[0]]), dict(columns=level[::-3], as_float=False),
               dict(columns=[level[-1]], start=lo, end=hi, as_arrow=True)):
        direct, general = _both(monkeypatch, raw, **kw)
        _same(direct, general)
    assert_tables_identical(aura.read(raw, as_arrow=True), t)


def test_wide_levels_of_a_damaged_count_are_refused():
    """A message claiming more levels than the table has columns is damage, not a crash"""
    t = wide_snapshots(n=200, depth=3, seed=2)
    raw = aura.write_bytes(t)
    from aura import _core as C
    lib = C.load_lib()
    f = aura._File(raw, True)
    try:
        price = f.names.index(f.book["price"])
        out = (POINTER(c_void_p) * C.AURA_MAX_SLOTS)()
        cols = (c_int32 * 2)(2, 3)            # one bid column fewer than the book has
        arrs = [np.empty(200, np.float64) for _ in range(5)]
        ptrs = (c_void_p * 5)(*[a.ctypes.data for a in arrs])
        out[price] = ctypes.cast(ptrs, POINTER(c_void_p))
        f64 = (c_uint8 * C.AURA_MAX_SLOTS)()
        f64[price] = 1
        rc = lib.aura_file_read_wide(f.ptr, 0, lib.aura_file_num_blocks(f.ptr), byref(C.AuraMaskC.of([price])),
                                     cols, f64, out, None, 1, 1)
        assert rc == -4  # AURA_ERR_CORRUPT
    finally:
        f.close()
