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
        m.setattr(aura, "_wide_direct_ok", lambda f, columns: False)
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
    from aura import _core as C
    lib = C.load_lib()
    rng = np.random.default_rng(4)
    v = np.concatenate([np.array([0, 1, -1, 9, 10, -10, 99, 100, 2**63 - 1, -2**63, 10**18, -10**18 + 1], np.int64),
                        rng.integers(-2**63, 2**63 - 1, 5000, dtype=np.int64),
                        rng.integers(-1000, 1000, 5000).astype(np.int64)])
    nulls = (rng.random(len(v)) < 0.1).astype(np.uint8)
    for nb in (None, nulls):
        valid = None if nb is None else pa.py_buffer(np.packbits(nb == 0, bitorder="little"))
        got = aura._int_text(lib, v, nb, valid)
        want = [None if (nb is not None and nb[k]) else str(int(x)) for k, x in enumerate(v)]
        assert got.type == pa.string() and got.to_pylist() == want


def test_dictionary_text_takes_entries_and_refuses_ids_outside_the_dictionary():
    from aura import _core as C
    lib = C.load_lib()
    words = [b"", b"a", b"bid", b"\x00\xff", "€uro".encode()]
    offs = np.concatenate([[0], np.cumsum([len(w) for w in words])]).astype(np.int64)
    data = np.frombuffer(b"".join(words), np.uint8)
    ids = np.array([1, 0, 4, 3, 2, 2, 0, 4], np.int32)
    nb = np.array([0, 0, 0, 0, 1, 0, 0, 0], np.uint8)
    valid = pa.py_buffer(np.packbits(nb == 0, bitorder="little"))
    got = aura._dict_text(lib, offs, data, ids, nb, valid, True)
    assert got.to_pylist() == [None if nb[k] else words[i] for k, i in enumerate(ids)]
    got = aura._dict_text(lib, offs, data, ids[[0, 1, 2]], None, None, False)
    assert got.type == pa.string() and got.to_pylist() == ["a", "", "€uro"]
    with pytest.raises(aura.AuraError):
        aura._dict_text(lib, offs, data, np.array([0, 5], np.int32), None, None, False)
    assert lib.aura_dict_text(offs.ctypes.data, data.ctypes.data, 5, np.array([-1], np.int32).ctypes.data,
                              None, 1, None, None, None) == -1


def test_text_offsets_switch_to_64_bits_past_two_gigabytes(monkeypatch):
    """Arrow string arrays index bytes with int32: a column of more bytes needs large_string"""
    calls = []
    real = aura._text_buffers

    def fake(call, n, total, valid, binary):
        calls.append(total)
        return real(call, n, total, valid, binary)
    monkeypatch.setattr(aura, "_text_buffers", fake)
    from aura import _core as C
    v = np.arange(10, dtype=np.int64)
    out = aura._int_text(C.load_lib(), v, None, None)
    assert out.to_pylist() == [str(x) for x in v] and calls == [10]
    off64 = np.empty(11, np.int64)
    data = np.empty(10, np.uint8)
    assert C.load_lib().aura_int64_text(v.ctypes.data, None, 10, None, off64.ctypes.data, data.ctypes.data) == 10
    assert off64.tolist() == list(range(11)) and bytes(data) == b"0123456789"
