"""Time-range reads (start=/end=, time_range, block pruning) on every kind of time column.

The block directory stores the smallest and largest stored value of the time column as int64. A reader
turns that into a range in the column's own order (raw doubles, float32/float16 bits, unsigned 64-bit)
before it prunes blocks, and filters rows in that order too.
"""
from __future__ import annotations

from ctypes import byref, c_int64

import numpy as np
import pytest

import aura
import capi
from capi import C, L, schema, write

BS = 16  # rows per block


def _expect(t, lo, hi):
    m = np.ones(len(t), bool)
    if lo is not None:
        m &= t >= lo
    if hi is not None:
        m &= t <= hi
    return m


def _check_reads(b, t, lo, hi, v):
    want = v[_expect(t, lo, hi)]
    got = aura.read(b, start=lo, end=hi)
    assert np.asarray(got["v"]).tolist() == want.tolist(), (lo, hi)
    scanned = [x for blk in aura.scan(b, start=lo, end=hi) for x in np.asarray(blk["v"]).tolist()]
    assert scanned == want.tolist(), (lo, hi)
    got = aura.read(b, start=lo, end=hi, where={"k": [0, 1, 2]})  # the two-phase (block-pruned) path
    assert np.asarray(got["v"]).tolist() == want.tolist(), (lo, hi)


def _table(t):
    n = len(t)
    return {"t": t, "k": (np.arange(n) % 3).astype(np.int64), "v": np.arange(n, dtype=np.int64)}


RAW = [
    -20.123456789 + 0.37 * np.arange(80),           # negative, crossing zero
    -(1e-300 + np.arange(80) * 1e300 / 79)[::-1],  # all negative, wide magnitudes
    np.tile([-5.0, -0.0, 0.0, 2.5, -0.0, 1e-300, -1e-300, 0.0], 10),
]


@pytest.mark.parametrize("t", RAW, ids=["crossing", "negative", "signed-zeros"])
def test_raw_double_time_column(t):
    t = np.asarray(t, np.float64)
    b = aura.write_bytes(_table(t), ts="t", block_size=BS)
    info = aura.info(b)
    assert info["columns"][0]["storage"] == "float64" and info["columns"][0]["decimals"] is None
    assert info["time_range"] == (float(t.min()), float(t.max()))
    v = np.arange(len(t))
    pts = np.quantile(t, [0, 0.1, 0.33, 0.5, 0.8, 1]).tolist() + [0.0, -0.0, -12.0, -5.0, 1e-300]
    for lo in [None] + pts:
        for hi in [None] + pts:
            _check_reads(b, t, lo, hi, v)


def test_raw_double_ranges_prune_blocks():
    t = -1000.0 + np.arange(160) * 1.5  # monotone, blocks of one sign except the one crossing zero
    b = aura.write_bytes(_table(t), ts="t", block_size=BS)
    with aura._File(b, True) as f:
        assert f.select_time(-950.0, -940.0)[2:4] == (2, 3)   # inside block 2 only
        assert f.select_time(-1000.0, -999.0)[2:4] == (0, 1)
        assert f.select_time(None, -1001.0)[2:6] == (0, 0, 0, 0)
    assert np.asarray(aura.read(b, start=-950.0, end=-940.0)["v"]).tolist() == [34, 35, 36, 37, 38, 39, 40]


def test_nan_times_are_never_in_a_range():
    t = np.r_[-3.0, np.nan, 1.0, -np.nan, 2.0, np.inf, -np.inf, 0.5].repeat(4)
    b = aura.write_bytes(_table(t), ts="t", block_size=BS)
    v = np.arange(len(t))
    for lo, hi in [(-10.0, 10.0), (None, 1.0), (0.0, None), (-1e308, 1e308)]:
        _check_reads(b, t, lo, hi, v)


@pytest.mark.parametrize("base", [2**63 - 1000, 2**63 + 5, 2**64 - 8000])
def test_uint64_time_column_beyond_2_63(base):
    t = np.array([base + 100 * i for i in range(80)], np.uint64)
    b = aura.write_bytes(_table(t), ts="t", block_size=BS)
    assert aura.info(b)["time_range"] == (int(t.min()), int(t.max()))
    v = np.arange(len(t))
    pts = [int(x) for x in t[[0, 3, 17, 40, 79]]] + [base - 1, base + 7950, 2**63, 2**63 - 1]
    for lo in [None] + pts:
        for hi in [None] + pts:
            if (lo is not None and not 0 <= lo < 2**64) or (hi is not None and not 0 <= hi < 2**64):
                continue
            _check_reads(b, t.astype(object), lo, hi, v)


@pytest.mark.parametrize("dt", [np.float32, np.float16])
def test_narrow_float_time_column(dt):
    t = (-10.0 + np.arange(80) / 3.0).astype(dt)  # not on a decimal grid: stored as bit patterns
    b = aura.write_bytes(_table(t), ts="t", block_size=BS)
    assert aura.info(b)["columns"][0]["storage"] == "int64"
    assert aura.info(b)["time_range"] == (float(t.min()), float(t.max()))
    v = np.arange(len(t))
    tf = t.astype(np.float64)
    for lo in [None, -10.0, -7.3, -0.0, 0.1, 5.0, 16.4]:
        for hi in [None, -9.9, -3.0, 0.0, 3.3, 20.0]:
            _check_reads(b, tf, lo, hi, v)


def test_decimal_float_bounds_round_toward_the_range():
    t = np.round(np.arange(40) * 0.01 + 1.0, 2)  # a float time column is stored raw (its block range stays exact)
    b = aura.write_bytes(_table(t), ts="t", block_size=BS)
    assert aura.info(b)["columns"][0]["decimals"] is None
    v = np.arange(len(t))
    for lo, hi in [(1.234, 1.256), (1.23, 1.25), (1, 1.2), (1.0, None), (None, 1.005), (1.105, 1.105)]:
        _check_reads(b, t, lo, hi, v)
    # an integer bound is a value in the column's unit, not a stored tick
    assert np.asarray(aura.read(b, start=1, end=1)["v"]).tolist() == [0]


def test_integer_time_bounds_between_ticks_and_beyond_int64():
    t = np.arange(-40, 40, dtype=np.int64) * 3
    b = aura.write_bytes(_table(t), ts="t", block_size=BS)
    v = np.arange(len(t))
    for lo, hi in [(-7.5, 7.5), (-6.0, 6.0), (2**63, None), (None, 2**63 + 5), (-(2**64), 2**64), (None, -(2**63) - 1)]:
        _check_reads(b, t.astype(object), lo, hi, v)


def _select(data, order, lo, hi):
    f = capi.File(data)
    assert f.rc == 0
    b0, b1, pr, cr = c_int64(), c_int64(), c_int64(), c_int64()
    rc = L.aura_file_select_blocks_by(f.f, order, int(lo is not None), lo or 0, int(hi is not None), hi or 0,
                                      byref(b0), byref(b1), byref(pr), byref(cr))
    f.close()
    return rc, b0.value, b1.value


def test_core_selects_blocks_in_the_order_of_the_time_column():
    """aura_file_select_blocks (AUTO) compares a raw double time column as doubles, a float32 one as floats;
    aura_file_select_blocks_by also takes the order from the caller (uint64, float16)."""
    i64 = lambda a: (np.asarray(a, np.int64), None, False)  # noqa: E731
    t = -20.5 + np.arange(12) * 2.0  # blocks of 4: [-20.5, -14.5], [-12.5, -6.5], [-4.5, 1.5]
    S = schema([dict(name="t", kind=C.AURA_KIND_FLOAT64, scale=255)], block_target=4, ts_column=0)
    rc, data, _ = write(S, [(12, 0, None, [(t, None, True)])])
    assert rc == 0
    bits = lambda x: int(np.float64(x).view(np.int64))  # noqa: E731
    f = capi.File(data)
    b0, b1, pr, cr = c_int64(), c_int64(), c_int64(), c_int64()
    assert L.aura_file_select_blocks(f.f, 1, bits(-12.0), 1, bits(-7.0), byref(b0), byref(b1), byref(pr), byref(cr)) == 0
    assert (b0.value, b1.value, pr.value) == (1, 2, 4)
    f.close()
    for lo, hi, want in [(-12.0, -7.0, (1, 2)), (-13.0, -0.0, (1, 3)), (-30.0, -20.6, (0, 0)), (1.5, None, (2, 3)),
                         (None, -14.5, (0, 1)), (0.0, 0.0, (2, 3)), (-0.0, 1e300, (2, 3))]:
        assert _select(data, 0, None if lo is None else bits(lo), None if hi is None else bits(hi))[1:] == want, (lo, hi)
        assert _select(data, 3, None if lo is None else bits(lo), None if hi is None else bits(hi))[1:] == want, (lo, hi)

    # uint64 values stored as int64 bits, crossing 2^63 inside block 1
    u = [2**63 - 600 + 100 * i for i in range(12)]
    S = schema([dict(name="t", kind=0)], block_target=4, ts_column=0)
    rc, data, _ = write(S, [(12, 0, None, [i64([x - 2**64 if x >= 2**63 else x for x in u])])])
    assert rc == 0
    s64 = lambda x: x - 2**64 if x >= 2**63 else x  # noqa: E731
    for lo, hi, want in [(u[0], u[3], (0, 1)), (u[8], None, (2, 3)), (u[7], None, (1, 3)), (u[9], u[11], (2, 3)),
                         (u[5], u[6], (1, 2)), (None, u[3], (0, 1)), (2**64 - 1, None, (0, 0)), (None, 0, (0, 0))]:
        assert _select(data, 2, None if lo is None else s64(lo), None if hi is None else s64(hi))[1:] == want, (lo, hi)

    # float32 bits on an F32 column (AUTO) and float16 bits on a plain int64 column (by order)
    for width, flags, order, dt, ut in [(32, C.AURA_COL_F32, 0, np.float32, np.uint32), (16, 0, 5, np.float16, np.uint16)]:
        vals = (-6.5 + np.arange(12)).astype(dt)  # [-6.5..-3.5], [-2.5..0.5], [1.5..4.5]
        S = schema([dict(name="t", kind=0, flags=flags, lt=11 if flags else 5)], block_target=4, ts_column=0)
        rc, data, _ = write(S, [(12, 0, None, [i64(vals.view(ut).astype(np.int64))])])
        assert rc == 0
        fb = lambda x: int(np.array(x, dt).view(ut))  # noqa: E731
        for lo, hi, want in [(-5.0, -4.0, (0, 1)), (-3.0, 0.0, (1, 2)), (-4.0, 0.0, (0, 2)), (-0.0, -0.0, (1, 2)), (2.0, None, (2, 3)),
                             (None, -7.0, (0, 0))]:
            assert _select(data, order, None if lo is None else fb(lo), None if hi is None else fb(hi))[1:] == want
        assert _select(data, order, -1, None)[0] == -1  # not a bit pattern of the order: AURA_ERR_ARGS


# ------------------------------------------------------------------------------------------- null times

def test_null_times_are_left_out_of_block_ranges():
    import pyarrow as pa
    t = pa.table({"ts": pa.array([None, 1700000000, 1700000010, 1700000030], pa.int64()), "v": [1, 2, 3, 4]})
    b = aura.write_bytes(t, ts="ts")
    assert aura.info(b)["time_range"] == (1700000000, 1700000030)
    assert np.asarray(aura.read(b, end=1700000005)["v"]).tolist() == [2]

    # negative times, and a block whose times are all null
    ts = [None] * 16 + list(range(-40, -24)) + [None, -3] * 8
    b = aura.write_bytes(pa.table({"ts": pa.array(ts, pa.int64()), "v": np.arange(48)}), ts="ts", block_size=BS)
    assert aura.info(b)["time_range"] == (-40, -3)
    s64 = lambda x: (x + 2**63) % 2**64 - 2**63  # noqa: E731
    blocks = capi.parse(b, 0)["blocks"]
    assert (s64(blocks[0]["min_ts"]), s64(blocks[0]["min_ts"] + blocks[0]["span"])) == (capi.I64MAX, capi.I64MIN)
    assert (s64(blocks[2]["min_ts"]), blocks[2]["span"]) == (-3, 0)
    with aura._File(b, True) as f:
        assert f.block_time_range(0) is None and f.block_time_range(2) == (-3, -3)
        for lo, hi, want in [(None, 0, (1, 3)), (-100, -30, (1, 2)), (capi.I64MIN, None, (1, 3)), (None, capi.I64MAX, (1, 3)),
                             (-2, None, (0, 0))]:
            assert f.select_time(lo, hi)[2:4] == want, (lo, hi)
    v = np.arange(48)
    tv = np.array([np.nan if x is None else x for x in ts])
    for lo, hi in [(None, 0), (-100, 100), (-3, -3), (-40, -40)]:
        want = v[_expect(tv, lo, hi)]
        assert np.asarray(aura.read(b, start=lo, end=hi)["v"]).tolist() == want.tolist()
        assert [x for blk in aura.scan(b, start=lo, end=hi) for x in np.asarray(blk["v"]).tolist()] == want.tolist()


def test_depth_reads_never_return_a_null_time():
    import pyarrow as pa
    n = 6
    w = {"ts": pa.array([-3, None, 2, 5, 9, 20], pa.int64())}
    for s, v in (("bid", 90.0), ("ask", 110.0)):
        for i in range(2):
            w[f"{s}_{i}_price"] = pa.array(np.full(n, v + i) + (np.arange(n) % 2) * (0.5 if s == "ask" else -0.5))
            w[f"{s}_{i}_size"] = pa.array(np.arange(n) + 1.0)
    b = aura.write_bytes(pa.table(w), ts="ts")
    assert aura.info(b)["order_book"]
    d = aura.read(b, depth=1, start=-5, end=12)
    assert d["ts"].tolist() == [-3, 2, 5, 9] and d["bid_px"].shape == (4, 1)
    assert d["bid_qty"][:, 0].tolist() == [1.0, 3.0, 4.0, 5.0]
    d = aura.read(b, depth=1)
    assert isinstance(d["ts"], np.ma.MaskedArray) and d["ts"].mask.tolist() == [False, True] + [False] * 4
    assert aura.read(b, start=-5, end=12)["ts"].tolist() == [-3, 2, 5, 9]


def test_a_directory_that_counts_null_times_still_reads_right():
    """Writers before this rule counted a null time with its fill value (0 for leading nulls): such a
    directory is wider than the times, and every read still returns exactly the rows in range."""
    import pyarrow as pa
    ts = [None, None, 5, 6] * 16 + [None] * 16 + [100, None, 120, 130] * 4
    b = aura.write_bytes(pa.table({"ts": pa.array(ts, pa.int64()), "v": np.arange(len(ts))}), ts="ts", block_size=BS)
    c = capi.parse(b, 0)
    for k, blk in enumerate(c["blocks"]):
        vals = [0 if x is None else x for x in ts[BS * k:BS * k + BS]]  # a leading null as 0, then forward-filled
        for j in range(1, BS):
            if ts[BS * k + j] is None:
                vals[j] = vals[j - 1]
        blk["min_ts"], blk["span"] = min(vals), max(vals) - min(vals)
    old = capi.build(c)
    assert capi.open_rc(old) == 0
    with aura._File(old, True) as f:
        assert f.block_time_range(0) == (0, 6)  # what the old directory says
    v = np.arange(len(ts))
    tv = np.array([np.nan if x is None else x for x in ts])
    for lo, hi in [(None, 4), (0, 0), (5, 6), (100, None), (7, 119), (-5, 200)]:
        want = v[_expect(tv, lo, hi)]
        assert np.asarray(aura.read(old, start=lo, end=hi)["v"]).tolist() == want.tolist(), (lo, hi)
        assert [x for blk in aura.scan(old, start=lo, end=hi) for x in np.asarray(blk["v"]).tolist()] == want.tolist()
