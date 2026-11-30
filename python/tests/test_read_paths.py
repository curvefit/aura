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


@pytest.mark.parametrize("missing,ints", [(None, False), ("nan", False), ("null", False), ("null", True), (None, True)])
def test_wide_levels_come_back_in_every_read_form(missing, ints):
    t = wide_snapshots(n=9000, depth=7, seed=11, missing=missing, ints=ints)
    raw = aura.write_bytes(t, block_size=1024)
    assert aura.info(raw)["book_layout"] == "wide"
    ts = t["timestamp"].to_numpy()
    lo, hi = int(ts[3000]), int(ts[5200])
    level = [c for c in t.column_names if c not in ("timestamp", "seq")]
    assert_tables_identical(aura.read(raw, as_arrow=True), t)
    assert_tables_identical(aura.read(raw, as_arrow=True, threads=3), t)
    win = pa.compute.and_(pa.compute.greater_equal(t["timestamp"], pa.scalar(lo, t["timestamp"].type)),
                          pa.compute.less_equal(t["timestamp"], pa.scalar(hi, t["timestamp"].type)))
    assert_tables_identical(aura.read(raw, start=lo, end=hi, as_arrow=True), t.filter(win))
    cols = [level[5], "seq", level[0]]
    assert_tables_identical(aura.read(raw, columns=cols, as_arrow=True), t.select(cols))
    got = aura.read(raw, columns=[level[-1]], start=lo, end=hi)
    want = t.filter(win)[level[-1]]
    _same({"x": got[level[-1]]}, {"x": aura.read(raw, start=lo, end=hi)[level[-1]]})
    assert np.ma.getdata(got[level[-1]]).tolist()[:5] == np.ma.getdata(
        aura.read(raw, start=lo, end=hi)[level[-1]]).tolist()[:5] and len(got[level[-1]]) == len(want)


def _same(a, b):
    assert list(a) == list(b)
    for k in a:
        x, y = a[k], b[k]
        assert type(x) is type(y) and x.dtype == y.dtype, k
        if isinstance(x, np.ma.MaskedArray):
            assert np.array_equal(np.ma.getmaskarray(x), np.ma.getmaskarray(y)), k
            x, y = x.data, y.data
        assert np.array_equal(x, y, equal_nan=x.dtype.kind == "f"), k


def test_wide_levels_of_a_damaged_count_are_refused():
    """A message claiming more levels than the table has columns is damage, not a crash"""
    t = wide_snapshots(n=200, depth=3, seed=2)
    raw = aura.write_bytes(t)
    from aura import _core as C
    lib = C.load_lib()
    f = aura._File(raw, True)
    try:
        price = f.names.index(f.book["price"])
        out = (POINTER(c_void_p) * C.AURA_MAX_COLUMNS)()
        cols = (c_int32 * 2)(2, 3)            # one bid column fewer than the book has
        arrs = [np.empty(200, np.float64) for _ in range(5)]
        ptrs = (c_void_p * 5)(*[a.ctypes.data for a in arrs])
        out[price] = ctypes.cast(ptrs, POINTER(c_void_p))
        f64 = (c_uint8 * C.AURA_MAX_COLUMNS)()
        f64[price] = 1
        rc = lib.aura_file_read_wide(f.ptr, 0, lib.aura_file_num_blocks(f.ptr), byref(C.AuraMaskC.of([price])),
                                     cols, f64, out, None, 1, 1)
        assert rc == -4  # AURA_ERR_CORRUPT
    finally:
        f.close()


def test_integer_text_is_python_str_of_every_value():
    import capi
    rng = np.random.default_rng(4)
    v = np.concatenate([np.array([0, 1, -1, 9, 10, -10, 99, 100, 2**63 - 1, -2**63, 10**18, -10**18 + 1], np.int64),
                        rng.integers(-2**63, 2**63 - 1, 5000, dtype=np.int64),
                        rng.integers(-1000, 1000, 5000).astype(np.int64)])
    for threads in (1, 3):
        assert capi.int_text(v, threads) == [str(int(x)) for x in v]


def test_dictionary_text_takes_entries_and_refuses_ids_outside_the_dictionary():
    import capi
    words = [b"", b"a", b"bid", b"\x00\xff", "€uro".encode()]
    ids = [1, 0, 4, 3, 2, 2, 0, 4]
    t = pa.table({"b": pa.array([None if k == 4 else words[i] for k, i in enumerate(ids)], pa.binary())})
    raw = aura.write_bytes(t, ts=False)
    assert_tables_identical(aura.read(raw, as_arrow=True), t)
    assert aura.read(raw)["b"].tolist() == t["b"].to_pylist()
    f = capi.text_file(words, binary=True)
    try:
        assert capi.form_text(f, np.array([-1], np.int32)) == -4  # AURA_ERR_CORRUPT
        assert capi.form_text(f, np.array([0, 5], np.int32)) == -4
    finally:
        f.close()


def test_text_offsets_are_64_bits_for_large_text_and_past_two_gigabytes():
    """Arrow string arrays index bytes with int32: a column held with 64-bit offsets (or of more bytes) gets them"""
    import capi
    for typ, width in ((pa.string(), 4), (pa.large_string(), 8), (pa.large_binary(), 8)):
        t = pa.table({"s": pa.array(["x%d" % (k % 7) for k in range(50)], typ)})
        raw = aura.write_bytes(t, ts=False)
        with aura._File(raw, True) as f:
            r = aura._core_read(f, None, None, None, flags=aura._flags(True, True))
            assert r.cols[0].offsets_width == width
        assert_tables_identical(aura.read(raw, as_arrow=True), t)
    words = [str(x) for x in range(10)]
    f = capi.text_file(words)
    try:
        assert f.sc.columns[0].text_form == 1  # integer text
        v = np.arange(10, dtype=np.int64)
        off64 = np.empty(11, np.int64)
        data = np.empty(10, np.uint8)
        assert capi.L.aura_file_text(f.ptr, 0, v.ctypes.data, None, None, 10, None, off64.ctypes.data,
                                     data.ctypes.data, 1) == 10
        assert off64.tolist() == list(range(11)) and bytes(data) == b"0123456789"
    finally:
        f.close()
