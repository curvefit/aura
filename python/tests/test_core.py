"""C core through its own API: layouts, arguments and hostile files the Python layer never produces.

Most of these started as sanitizer findings. They assert on results here; the CI sanitizer job runs the
same tests against an ASan + UBSan build, where the undefined behaviour itself is caught.
"""
from __future__ import annotations

import struct

import numpy as np
import pytest

import capi
from capi import C, L, File, schema, write

ERR_ARGS, ERR_CORRUPT, ERR_SCHEMA = -1, -4, -7
RAW, STEP, GRID, SIGNED_STEP, FLIP, DIFF = 0, 1, 2, 3, 4, 5
LADDER, STATE, AUTO = 10, 11, 255
NULLABLE, OMIT, SNAP = C.AURA_COL_NULLABLE, C.AURA_COL_OMIT_WHEN_ZERO, C.AURA_COL_SNAP_CLEAR


def i64(a):
    return (np.asarray(a, dtype=np.int64), None, False)


def read_i64(data, specs, **kw):
    f = File(data)
    assert f.rc == 0, f.rc
    try:
        rc, res = f.read({i: (np.int64, n, False) for i, n in specs.items()}, **kw)
    finally:
        f.close()
    assert rc == 0, rc
    return {i: res[i][0][: specs[i]] for i in specs}, {i: res[i][1][: specs[i]] for i in specs}


# ------------------------------------------------------------------------------------------ blocks stand alone

def test_price_ladder_without_a_quantity_column_decodes_block_by_block():
    """A book with prices but no state column: every block must decode without the blocks before it."""
    m = 6
    S = schema([dict(name="ts", kind=0, op=RAW), dict(name="price", kind=0, axis=1, op=LADDER, cm=0)],
               num_groups=1, block_target=2, ts_column=0)
    px = np.array([1000, 1010, 1020, 1030, 1040, 1050], np.int64)
    rc, data, _ = write(S, [(m, m, [np.ones(m, np.int64)], [i64(np.arange(m)), i64(px)])])
    assert rc == 0
    f = File(data)
    assert L.aura_file_num_blocks(f.f) == 3
    for kw, want in [({}, px), ({}, px), (dict(b0=1, b1=3), px[2:]), (dict(nthreads=3), px), (dict(b0=2, b1=3), px[4:])]:
        rc, res = f.read({1: (np.int64, len(want), False)}, **kw)
        assert rc == 0 and res[1][0][: len(want)].tolist() == want.tolist(), kw
    f.close()


def test_scratch_buffers_follow_the_file_being_read():
    """Reader scratch lives per thread: a two-group file read after a one-group file needs its own buffers."""
    def book(ng):
        m = 4
        S = schema([dict(name="ts", kind=0, op=RAW), dict(name="q", kind=0, axis=1, op=RAW)], num_groups=ng)
        q = np.arange(m * ng, dtype=np.int64) * 7
        rc, data, _ = write(S, [(m, m * ng, [np.ones(m, np.int64)] * ng, [i64(np.arange(m)), i64(q)])])
        assert rc == 0
        return data, q

    for ng in (1, 2, 1, 3):
        data, q = book(ng)
        vals, _ = read_i64(data, {1: len(q)})
        assert vals[1].tolist() == q.tolist()


def test_direct_key_state_column_can_be_read_alone():
    m = 8
    S = schema([dict(name="ts", kind=0), dict(name="order_id", kind=0, axis=1, op=RAW),
                dict(name="qty", kind=0, axis=1, op=STATE, ra=1), dict(name="price", kind=0, axis=1, op=LADDER)],
               num_groups=1, key_mode=C.AURA_KEY_DIRECT)
    oid = [1, 2, 1, 3, 2, 1, 4, 4]
    qty = np.array([5, 6, 7, 8, 9, 10, 11, 12], np.int64)
    rc, data, _ = write(S, [(m, m, [np.ones(m, np.int64)], [i64(np.arange(m)), i64(oid), i64(qty), i64(np.arange(100, 108))])])
    assert rc == 0
    both, _ = read_i64(data, {2: m, 3: m})
    alone, _ = read_i64(data, {2: m})
    assert both[2].tolist() == qty.tolist() and alone[2].tolist() == qty.tolist()


def test_second_state_column_of_a_direct_key_book_can_be_read_alone():
    rng = np.random.default_rng(31)
    m = 5000
    S = schema([dict(name="ts", kind=0), dict(name="order_id", kind=0, axis=1, op=RAW),
                dict(name="qty", kind=0, axis=1, op=STATE, ra=1), dict(name="flags", kind=0, axis=1, op=STATE, ra=1)],
               num_groups=1, key_mode=C.AURA_KEY_DIRECT, block_target=512)
    oid = rng.integers(1, 40, m)
    qty, flg = rng.integers(0, 6, m), rng.integers(0, 3, m)
    rc, data, _ = write(S, [(m, m, [np.ones(m, np.int64)], [i64(np.arange(m)), i64(oid), i64(qty), i64(flg)])])
    assert rc == 0
    both, _ = read_i64(data, {2: m, 3: m})
    second, _ = read_i64(data, {3: m})
    first, _ = read_i64(data, {2: m})
    assert both[2].tolist() == qty.tolist() and both[3].tolist() == flg.tolist()
    assert second[3].tolist() == flg.tolist() and first[2].tolist() == qty.tolist()


def test_eight_state_columns_round_trip():
    rng = np.random.default_rng(32)
    n = 600
    S = schema([dict(name="ts", kind=0), dict(name="px", kind=0, axis=1, op=LADDER)]
               + [dict(name=f"q{k}", kind=0, axis=1, op=STATE, ra=1) for k in range(8)], num_groups=2, key_mode=1)
    px = np.empty(2 * n, np.int64)
    px[0::2], px[1::2] = 100 - rng.integers(0, 6, n), 101 + rng.integers(0, 6, n)
    qs = [rng.integers(0, 5, 2 * n) for _ in range(8)]
    rc, data, _ = write(S, [(n, 2 * n, [np.ones(n, np.int64)] * 2, [i64(np.arange(n)), i64(px)] + [i64(q) for q in qs])])
    assert rc == 0
    got, _ = read_i64(data, {i: 2 * n for i in range(1, 10)})
    assert got[1].tolist() == px.tolist()
    for k in range(8):
        assert got[2 + k].tolist() == qs[k].tolist(), k
    last, _ = read_i64(data, {9: 2 * n})
    assert last[9].tolist() == qs[7].tolist()


# ---------------------------------------------------------------------------------------------- omit when zero

def test_omit_when_zero_planned_from_a_sample_stays_exact():
    """The planner sees the first 4,096 messages. Rows that break "zero wherever qty is zero" later on, in
    another block, must still come back as written."""
    m = 140_000
    S = schema([dict(name="ts", kind=0, op=AUTO, cm=AUTO), dict(name="price", kind=0, axis=1, op=AUTO, cm=AUTO),
                dict(name="qty", kind=0, axis=1, op=AUTO, cm=AUTO),
                dict(name="order_count", kind=0, axis=1, op=AUTO, cm=AUTO)], num_groups=2)
    g = np.random.default_rng(0)
    nc = 2 * m
    px = np.empty(nc, np.int64)
    px[0::2] = 1000 - g.integers(0, 3, m)
    px[1::2] = 1001 + g.integers(0, 3, m)
    qty = g.integers(0, 4, nc).astype(np.int64)
    cnt = np.where(qty == 0, 0, g.integers(1, 9, nc)).astype(np.int64)
    zero = np.nonzero(qty == 0)[0]
    late = np.concatenate([zero[(zero > 9000)][:3], zero[zero > 200_000][:2]])  # first block and a later one
    cnt[late] = 7
    rc, data, final = write(S, [(m, nc, [np.ones(m, np.int64)] * 2, [i64(np.arange(m)), i64(px), i64(qty), i64(cnt)])])
    assert rc == 0
    assert final[3][4] & OMIT, "the planner no longer picks omit-when-zero here; the test lost its subject"
    vals, _ = read_i64(data, {0: m, 1: nc, 2: nc, 3: nc}, with_gc=2)
    assert np.array_equal(vals[3], cnt) and np.array_equal(vals[2], qty) and np.array_equal(vals[1], px)


def test_omit_when_zero_keeps_nulls_and_values_on_absent_rows():
    S = schema([dict(name="c", kind=0, op=RAW), dict(name="v", kind=0, flags=NULLABLE | OMIT, op=RAW, cond=0)])
    c = np.array([0, 1, 0, 1, 0, 3], np.int64)
    for v, vn in [([0, 5, 0, 6, 0, 1], [1, 0, 0, 0, 0, 0]),      # a null on an absent row
                  ([0, 5, 9, 6, 0, 1], [0, 0, 0, 0, 0, 0]),      # a value on an absent row
                  ([0, 5, 0, 6, 0, 1], [0, 1, 0, 0, 0, 0]),      # the rule holds: rows stay omitted
                  ([0, 5, 0, 6, 0, 1], [0, 0, 0, 0, 0, 0])]:
        v, vn = np.array(v, np.int64), np.array(vn, np.uint8)
        rc, data, _ = write(S, [(6, 0, None, [i64(c), (v, vn, False)])])
        assert rc == 0
        vals, nulls = read_i64(data, {0: 6, 1: 6})
        assert nulls[1].tolist() == vn.tolist()
        assert np.where(vn == 0, vals[1], 0).tolist() == np.where(vn == 0, v, 0).tolist()


def test_omit_when_zero_keeps_nulls_of_a_string_column_on_absent_rows():
    """A string id on an absent row is ignored by contract, but a null there still has to come back."""
    S = schema([dict(name="c", kind=0, op=RAW), dict(name="s", kind=C.AURA_KIND_STR, flags=NULLABLE | OMIT, op=RAW,
                                                     cond=0)])
    c = np.array([0, 1, 0, 1, 0, 3], np.int64)
    for ids, sn in [([0, 1, 0, 0, 0, 1], [1, 0, 0, 0, 0, 0]),     # a null on an absent row
                    ([9, 1, -4, 0, 0, 1], [1, 0, 0, 0, 0, 0]),    # ... and ids out of range on absent rows
                    ([9, 1, -4, 0, 0, 1], [0, 0, 0, 0, 0, 0])]:   # the rule holds: absent rows stay omitted
        ids, sn = np.array(ids, np.int32), np.array(sn, np.uint8)
        rc, data, _ = write(S, [(6, 0, None, [i64(c), (ids, sn, False)])], dicts={1: ["a", "b"]})
        assert rc == 0
        f = File(data)
        assert f.rc == 0
        rc, res = f.read({1: (np.int32, 6, False)})
        f.close()
        assert rc == 0, rc
        assert res[1][1][:6].tolist() == sn.tolist()
        present = (c != 0) & (sn == 0)
        assert res[1][0][:6][present].tolist() == ids[present].tolist()

    # a column predicted from the string column must not see the ignored ids either
    c = np.array([1, 0, 1, 0, 1, 1, 0, 1], np.int64)
    ids = np.array([0, 7, 1, -3, 0, 1, 5, 0], np.int32)
    v = np.array([100, 5, 200, 6, 110, 210, 7, 120], np.int64)
    for op in (12, 13, DIFF):  # KEY_STEP, KEY_STATE, DIFF
        S = schema([dict(name="c", kind=0, op=RAW), dict(name="s", kind=C.AURA_KIND_STR, flags=OMIT, op=RAW, cond=0),
                    dict(name="v", kind=0, op=op, ra=1)])
        rc, data, final = write(S, [(8, 0, None, [i64(c), (ids, None, False), i64(v)])], dicts={1: ["a", "b"]})
        assert rc == 0 and final[2][:2] == (op, 1)
        vals, _ = read_i64(data, {2: 8})
        assert vals[2].tolist() == v.tolist(), op


# ------------------------------------------------------------------------------------------------ value ranges

def test_extreme_steps_and_prices_round_trip():
    step = 3 * 10**18
    v = np.array([((i * step + 2**63) % 2**64) - 2**63 for i in range(9)], dtype=np.int64)
    rc, data, _ = write(schema([dict(name="seq", kind=0, op=STEP)]), [(9, 0, None, [i64(v)])])
    assert rc == 0 and read_i64(data, {0: 9})[0][0].tolist() == v.tolist()

    side = np.array([0, 1, 1, 0, 1, 0, 1, 1], np.uint8)
    px = np.array([0, capi.I64MIN, 0, capi.I64MIN, 0, 5, 6, 7], np.int64)
    for op in (AUTO, SIGNED_STEP):
        S = schema([dict(name="side", kind=C.AURA_KIND_BOOL, op=RAW), dict(name="px", kind=0, op=op, ra=0, cm=0)])
        rc, data, _ = write(S, [(8, 0, None, [(side, None, False), i64(px)])])
        assert rc == 0 and read_i64(data, {1: 8})[0][1].tolist() == px.tolist()

    # two bid levels almost 2^64 ticks apart, then both removed
    S = schema([dict(name="ts", kind=0), dict(name="price", kind=0, axis=1, op=LADDER),
                dict(name="qty", kind=0, axis=1, op=STATE, ra=1)], num_groups=2, key_mode=C.AURA_KEY_GROUP_PRICE)
    px = np.array([capi.I64MAX - 1, capi.I64MIN + 1, capi.I64MAX - 1, capi.I64MIN + 1], np.int64)
    qty = np.array([5, 7, 0, 0], np.int64)
    rc, data, _ = write(S, [(4, 4, [np.ones(4, np.int64), np.zeros(4, np.int64)], [i64(np.arange(4)), i64(px), i64(qty)])])
    assert rc == 0
    vals, _ = read_i64(data, {1: 4, 2: 4}, with_gc=2)
    assert vals[1].tolist() == px.tolist() and vals[2].tolist() == qty.tolist()


def test_book_seed_with_levels_almost_2_64_ticks_apart():
    """The block-start seed stores resting prices as gaps; levels further apart than INT64_MAX must wrap, not
    overflow (UBSan: signed integer overflow in bht_write_seed)."""
    S = schema([dict(name="ts", kind=0), dict(name="price", kind=0, axis=1, op=LADDER),
                dict(name="qty", kind=0, axis=1, op=STATE, ra=1)], num_groups=2, key_mode=C.AURA_KEY_GROUP_PRICE,
               block_target=1)
    for px in ([capi.I64MAX - 1, capi.I64MIN + 1, 7], [capi.I64MIN + 1, capi.I64MAX - 1, capi.I64MAX - 2]):
        px = np.array(px, np.int64)
        qty = np.array([5, 7, 3], np.int64)
        rc, data, _ = write(S, [(3, 3, [np.ones(3, np.int64), np.zeros(3, np.int64)],
                                 [i64(np.arange(3)), i64(px), i64(qty)])])
        assert rc == 0
        vals, _ = read_i64(data, {1: 3, 2: 3}, with_gc=2)
        assert vals[1].tolist() == px.tolist() and vals[2].tolist() == qty.tolist()


def test_fixed_interval_grid():
    """A constant second difference is stored as one value; the reader must not sum the rest of its buffer."""
    ts = (1_700_000_000 + 60 * np.arange(1000)).astype(np.int64)
    rc, data, _ = write(schema([dict(name="ts", kind=0, op=GRID, cm=0)]), [(1000, 0, None, [i64(ts)])])
    assert rc == 0
    f = File(data)
    out = np.full(1000, 0x5A5A5A5A5A5A5A5A, np.int64)
    cols = (C.AuraColOutC * 255)()
    cols[0].data = out.ctypes.data
    mask = C.AuraMaskC()
    mask.w[0] = 1
    assert L.aura_file_read_blocks(f.f, 0, 1, capi.byref(mask), cols, None, 1, 1) == 0
    f.close()
    assert out.tolist() == ts.tolist()


# -------------------------------------------------------------------------------------------- refused up front

def _n():
    return 8


def _schema_cases():
    n = _n()
    one = [np.zeros(n, np.int64)]
    one[0][0] = 1
    return {
        "state column in a flat table": (
            schema([dict(name="k", kind=0), dict(name="q", kind=0, op=STATE, ra=0)]),
            (n, 0, None, [i64(np.arange(n)), i64(np.arange(n))])),
        "signed step without a side column": (
            schema([dict(name="px", kind=0, op=SIGNED_STEP, ra=capi.NO)]), (n, 0, None, [i64(np.arange(n))])),
        "parent column predicted from a child column": (
            schema([dict(name="c", kind=0, axis=1), dict(name="p", kind=0, op=DIFF, ra=0)], num_groups=1),
            (n, 1, one, [i64([0]), i64(np.arange(n))])),
        "difference against a 16-byte column": (
            schema([dict(name="id", kind=C.AURA_KIND_BYTES16), dict(name="p", kind=0, op=DIFF, ra=0)]),
            (n, 0, None, [(np.zeros(16 * n, np.uint8), None, False), i64(np.arange(n))])),
        "snapshot flag after the level columns": (
            schema([dict(name="price", kind=0, axis=1, op=AUTO, cm=AUTO), dict(name="qty", kind=0, axis=1, op=AUTO, cm=AUTO),
                    dict(name="is_snapshot", kind=C.AURA_KIND_BOOL, flags=SNAP, op=AUTO, cm=AUTO)], num_groups=2),
            (n, 2 * n, [np.ones(n, np.int64)] * 2, [i64(np.tile([100, 101], n)), i64(np.tile([5, 6], n)),
                                                     (np.zeros(n, np.uint8), None, False)])),
        "price ladder on a parent column": (
            schema([dict(name="p", kind=0, op=LADDER), dict(name="c", kind=0, axis=1)], num_groups=1),
            (n, 1, one, [i64(np.arange(n)), i64([0])])),
        "context column on the other axis": (
            schema([dict(name="p", kind=0), dict(name="c", kind=0, axis=1, op=RAW, cm=C.AURA_CTX_SIGN3, cs=0)], num_groups=1),
            (n, 4 * n, [np.full(n, 4, np.int64)], [i64(np.arange(n)), i64(np.zeros(4 * n))])),
        "flip predictor on an integer column": (
            schema([dict(name="v", kind=0, op=FLIP)]), (n, 0, None, [i64(np.arange(n))])),
        "omit-when-zero without a condition column": (
            schema([dict(name="v", kind=0, flags=OMIT, op=RAW)]), (n, 0, None, [i64(np.arange(n))])),
        "snapshot flag on a level column": (
            schema([dict(name="ts", kind=0), dict(name="s", kind=C.AURA_KIND_BOOL, axis=1, flags=SNAP)], num_groups=1),
            (n, 1, one, [i64(np.arange(n)), (np.zeros(1, np.uint8), None, False)])),
        "column between the price ladder and the quantity": (
            schema([dict(name="ts", kind=0), dict(name="px", kind=0, axis=1, op=LADDER),
                    dict(name="twice", kind=0, axis=1, op=DIFF, ra=1), dict(name="q", kind=0, axis=1, op=STATE, ra=1)],
                   num_groups=2, key_mode=1),
            (n, 2 * n, [np.ones(n, np.int64)] * 2, [i64(np.arange(n)), i64(np.tile([100, 101], n)),
                                                     i64(np.tile([100, 101], n)), i64(np.ones(2 * n))])),
        "two price ladders": (
            schema([dict(name="ts", kind=0), dict(name="px", kind=0, axis=1, op=LADDER),
                    dict(name="px2", kind=0, axis=1, op=LADDER)], num_groups=2, key_mode=1),
            (n, 2 * n, [np.ones(n, np.int64)] * 2, [i64(np.arange(n)), i64(np.tile([100, 101], n)),
                                                     i64(np.tile([100, 101], n))])),
        "nine quantity columns on one book": (
            schema([dict(name="ts", kind=0), dict(name="px", kind=0, axis=1, op=LADDER)]
                   + [dict(name=f"q{k}", kind=0, axis=1, op=STATE, ra=1) for k in range(9)], num_groups=2, key_mode=1),
            (n, 2 * n, [np.ones(n, np.int64)] * 2, [i64(np.arange(n)), i64(np.tile([100, 101], n))]
             + [i64(np.ones(2 * n))] * 9)),
        "unknown column flag": (
            schema([dict(name="v", kind=0, flags=0x80)]), (n, 0, None, [i64(np.arange(n))])),
        "unknown context mode": (
            schema([dict(name="v", kind=0, op=RAW, cm=77)]), (n, 0, None, [i64(np.arange(n))])),
    }


@pytest.mark.parametrize("case", sorted(_schema_cases()))
def test_schemas_the_coder_cannot_run_are_refused(case):
    S, batch = _schema_cases()[case]
    rc, data, _ = write(S, [batch])
    assert rc == ERR_SCHEMA and data is None


def test_batches_with_bad_group_counts_or_undeclared_nulls_are_refused():
    S = lambda: schema([dict(name="ts", kind=0), dict(name="q", kind=0, axis=1, op=RAW)], num_groups=1)  # noqa: E731
    cols = [i64(np.arange(4)), i64(np.arange(4))]
    for counts in ([1, 0, 1, 0], [100, 100, 100, 100], [5, -1, 0, 0], [2**62, 2**62, 2**62, 2**62 + 4]):
        rc, data, _ = write(S(), [(4, 4, [np.array(counts, np.int64)], cols)])
        assert rc == ERR_ARGS and data is None, counts
    rc, data, _ = write(S(), [(4, 4, [np.array([1, 1, 1, 1], np.int64)], cols)])
    assert rc == 0
    rc, _, _ = write(schema([dict(name="v", kind=0)]), [(4, 3, None, [i64(np.arange(4))])])
    assert rc == ERR_ARGS  # child rows in a flat table

    nulls = np.array([1, 0], np.uint8)
    rc, data, _ = write(schema([dict(name="v", kind=0)]), [(2, 0, None, [(np.array([5, 6], np.int64), nulls, False)])])
    assert rc == ERR_ARGS and data is None
    rc, data, _ = write(schema([dict(name="v", kind=0)]), [(2, 0, None, [(np.array([5, 6], np.int64), nulls * 0, False)])])
    assert rc == 0  # an all-clear mask is fine


def test_book_prices_and_quantities_given_as_doubles_must_be_finite():
    """A price-keyed book refuses a bad price or quantity in the batch that holds it, doubles included: a NaN
    or infinity (and a negative or NaN quantity) is AURA_ERR_ARGS from write_batch, not a failure at finish."""
    S = lambda: schema([dict(name="ts", kind=0), dict(name="px", kind=0, axis=1, scale=2, op=LADDER),  # noqa: E731
                        dict(name="qty", kind=0, axis=1, scale=4, op=STATE, ra=1)],
                       num_groups=2, key_mode=C.AURA_KEY_GROUP_PRICE)
    gcs = [np.array([1, 1], np.int64), np.array([1, 0], np.int64)]
    good_px, good_qty = [100.25, 100.5, 100.0], [1.5, 0.0, 2.0]
    nan, inf = float("nan"), float("inf")
    for px, qty in [([nan, 100.5, 100.0], good_qty), ([100.25, inf, 100.0], good_qty), ([100.25, 100.5, -inf], good_qty),
                    (good_px, [nan, 0.0, 2.0]), (good_px, [1.5, inf, 2.0]), (good_px, [1.5, 0.0, -2.0])]:
        cols = [i64([1, 2]), (np.array(px, np.float64), None, True), (np.array(qty, np.float64), None, True)]
        rc, data, _ = write(S(), [(2, 3, gcs, cols)])
        assert rc == ERR_ARGS and data is None, (px, qty)
    cols = [i64([1, 2]), (np.array(good_px, np.float64), None, True), (np.array(good_qty, np.float64), None, True)]
    rc, data, _ = write(S(), [(2, 3, gcs, cols)])
    assert rc == 0
    vals, _ = read_i64(data, {1: 3, 2: 3}, with_gc=2)
    assert vals[1].tolist() == [10025, 10050, 10000] and vals[2].tolist() == [15000, 0, 20000]


def test_depth_view_needs_an_order_book_and_plain_columns_report_no_nulls():
    S = schema([dict(name="ts", kind=0), dict(name="q", kind=0, axis=1)], num_groups=2)
    rc, data, _ = write(S, [(3, 6, [np.ones(3, np.int64)] * 2, [i64(np.arange(3)), i64(np.arange(6))])])
    assert rc == 0
    f = File(data)
    out = [np.full(3, 0x7777, np.int64) for _ in range(4)]
    assert L.aura_file_read_depth(f.f, 0, 1, 1, 0, None, *[o.ctypes.data for o in out], 1, 1) == ERR_SCHEMA
    f.close()

    S = schema([dict(name="id", kind=C.AURA_KIND_BYTES16), dict(name="v", kind=0)])
    ids = np.arange(32, dtype=np.uint8)
    rc, data, _ = write(S, [(2, 0, None, [(ids, None, False), i64([5, 6])])])
    assert rc == 0
    f = File(data)
    rc, res = f.read({0: ("b16", 2, False), 1: (np.int64, 2, False)})  # the harness pre-fills nulls with 0xEE
    f.close()
    assert rc == 0 and res[0][1][:2].tolist() == [0, 0] and res[1][1][:2].tolist() == [0, 0]
    assert res[0][0][:32].tolist() == ids.tolist()


# ---------------------------------------------------------------------- hostile files with every CRC recomputed

def _flat(vals, op=RAW):
    rc, data, _ = write(schema([dict(name="v", kind=0, op=op)]), [(len(vals), 0, None, [i64(vals)])])
    assert rc == 0
    return data


def test_rebuilt_file_is_identical():
    """The surgery helpers must reproduce a file byte for byte, or the hostile cases below prove nothing."""
    data = _flat(np.arange(1000) * 3)
    assert capi.build(capi.parse(data, 0)) == data


def test_directory_with_wrapping_offsets_or_absurd_counts_is_corrupt():
    data = _flat(np.arange(4))
    c = capi.parse(data, 0)
    for off, ln in [((1 << 64) - 64, 100), ((1 << 64) - (1 << 40), (1 << 40) + 20), (len(data), 4), (0, 8)]:
        bad = capi.build(c, override=lambda b, e, off=off, ln=ln: dict(e, off=off, len=ln))
        assert capi.open_rc(bad) != 0, (off, ln)

    lane = bytes([1, 0]) + capi.enc_uv(capi.zz(7))           # a constant lane: a few bytes claiming any row count
    for rows, copies in [((1 << 61) + 1, 1), (1 << 62, 3), (1 << 40, 1)]:
        blk = dict(c["blocks"][0])
        blk["bytes"] = bytearray(capi.enc_uv(rows) + capi.enc_uv(len(lane)) + lane)
        blk["pr"] = rows
        bad = capi.build(dict(c, blocks=[dict(blk) for _ in range(copies)]))
        assert capi.open_rc(bad) != 0, rows

    bad = bytearray(data)
    struct.pack_into("<I", bad, len(bad) - 12, 0x10000000)   # 268 million blocks in a directory of a few bytes
    assert capi.open_rc(bytes(bad)) != 0


def test_lane_claiming_more_raw_bits_than_it_holds_is_corrupt():
    g = np.random.default_rng(3)
    vals = g.integers(1 << 39, 1 << 40, 200).astype(np.int64) * 2 + 1   # distinct 40-bit values: escapes with raw bits
    c = capi.parse(_flat(vals), 0)
    blk = bytes(c["blocks"][0]["bytes"])
    n, p = capi.uv(blk, 0)
    ll, p = capi.uv(blk, p)
    lane = blk[p:p + ll]
    raw = max(r for r in range(1, len(lane) - 2)
              if lane[len(lane) - r - len(capi.enc_uv(r)):len(lane) - r] == capi.enc_uv(r))
    assert raw > 100
    k = len(capi.enc_uv(raw))
    cut = lane[:len(lane) - raw - k] + capi.enc_uv(1) + lane[len(lane) - raw:len(lane) - raw + 1]
    c["blocks"][0]["bytes"] = bytearray(capi.enc_uv(n) + capi.enc_uv(len(cut)) + cut)
    bad = capi.build(c)
    f = File(bad)
    assert f.rc == 0  # the container is intact; only the lane lies
    rc, _ = f.read({0: (np.int64, 200, False)})
    f.close()
    assert rc == ERR_CORRUPT


def test_header_pointing_the_time_column_outside_the_schema_is_refused():
    S = schema([dict(name="ts", kind=0), dict(name="px", kind=0, axis=1, op=LADDER),
                dict(name="q", kind=0, axis=1, op=STATE, ra=1)], num_groups=2, key_mode=1, ts_column=0)
    rc, data, _ = write(S, [(4, 8, [np.ones(4, np.int64)] * 2, [i64(np.arange(4)), i64(np.tile([10, 11], 4)), i64(np.ones(8))])])
    assert rc == 0
    c = capi.parse(data, 2)
    h = c["header"]
    assert capi.open_rc(capi.build(c)) == 0
    hits = 0
    for p in range(len(h)):                      # every header byte in turn, CRC recomputed: open must never crash
        for v in (100, 0xFF, 0x7F):
            old = h[p]
            h[p] = v
            bad = capi.build(c)
            h[p] = old
            f = File(bad)
            if f.rc == 0:
                out = [np.zeros(4 * 3, np.int64) for _ in range(4)]
                ts = np.zeros(4, np.int64)
                L.aura_file_read_depth(f.f, 0, 1, 3, 0, ts.ctypes.data_as(capi.POINTER(capi.c_int64)),
                                       *[o.ctypes.data for o in out], 1, 1)
                f.read({0: (np.int64, 4, False), 1: (np.int64, 8, False), 2: (np.int64, 8, False)}, with_gc=2)
            else:
                hits += 1
            f.close()
    assert hits > 0


def test_writer_refuses_metadata_the_reader_would_refuse():
    S = schema([dict(name="v", kind=0)])
    w = capi.c_void_p()
    assert L.aura_writer_open_buf(capi.byref(w), capi.byref(S)) == 0
    val = (capi.c_uint8 * 4)(1, 2, 3, 4)
    assert L.aura_writer_set_meta(w, b"k" * 4097, val, 4) == ERR_ARGS
    assert L.aura_writer_set_meta(w, b"k", None, 4) == ERR_ARGS
    assert L.aura_writer_set_meta(w, b"k" * 4096, val, 4) == 0
    v = np.arange(5, dtype=np.int64)
    cin = (C.AuraColInC * 255)()
    cin[0].data = v.ctypes.data
    assert L.aura_writer_write_batch(w, 5, 0, None, cin) == 0
    assert L.aura_writer_finish(w) == 0
    n = capi.c_int64()
    data = capi.ctypes.string_at(L.aura_writer_buf_data(w, capi.byref(n)), n.value)
    L.aura_writer_close(w)
    assert capi.open_rc(data) == 0


def test_file_without_a_time_column_has_an_empty_time_index():
    S = schema([dict(name="v", kind=0)], block_target=100)
    rc, data, _ = write(S, [(50, 0, None, [i64(np.arange(50))]) for _ in range(7)])     # 350 rows in batches of 50
    assert rc == 0
    blocks = capi.parse(data, 0)["blocks"]
    assert [b["pr"] for b in blocks] == [100, 100, 100, 50]
    assert all(b["min_ts"] == 0 and b["span"] == 0 for b in blocks)
    f = File(data)
    b0, b1 = capi.c_int64(), capi.c_int64()
    assert L.aura_file_select_blocks(f.f, 1, 10, 0, 0, capi.byref(b0), capi.byref(b1), None, None) == ERR_ARGS
    assert L.aura_file_select_blocks(f.f, 0, 0, 0, 0, capi.byref(b0), capi.byref(b1), None, None) == 0
    assert (b0.value, b1.value) == (0, 4)
    f.close()


def test_header_with_unknown_flags_unresolved_plan_or_absurd_block_size_is_refused():
    S = schema([dict(name="ts", kind=0, op=STEP), dict(name="v", kind=0, op=DIFF, ra=0)], ts_column=0)
    rc, data, final = write(S, [(100, 0, None, [i64(np.arange(100)), i64(np.arange(100) + 3)])])
    assert rc == 0 and capi.open_rc(data) == 0
    c = capi.parse(data, 0)

    c["prefix"][5] |= 0x80                                           # a flag bit nobody defined
    assert capi.open_rc(capi.build(c)) != 0
    c["prefix"][5] &= 0x7F
    assert capi.open_rc(capi.build(c)) == 0

    h = bytes(c["header"])
    bt, p = capi.uv(h, 0)
    assert bt == 65536
    for huge in ((1 << 32) + 65536, (1 << 24) + 1, 0):               # would wrap to a valid size if truncated
        c["header"] = bytearray(capi.enc_uv(huge) + h[p:])
        assert capi.open_rc(capi.build(c)) == ERR_CORRUPT, huge
    c["header"] = bytearray(h)

    # the predictor byte of the last column: DIFF (5) -> AUTO (255) must not open
    hits = 0
    for q in range(len(h)):
        if h[q] != DIFF:
            continue
        hb = bytearray(h)
        hb[q] = AUTO
        c["header"] = hb
        f = File(capi.build(c))
        if f.rc == 0:
            sch = L.aura_file_schema(f.f).contents
            assert all(sch.columns[i].pred_op != AUTO and sch.columns[i].ctx_mode != AUTO for i in range(sch.num_columns))
            f.close()
        else:
            hits += 1
    assert hits >= 1


def test_directory_child_rows_beyond_what_a_writer_produces_are_corrupt():
    S = schema([dict(name="ts", kind=0), dict(name="px", kind=0, axis=1, op=LADDER),
                dict(name="q", kind=0, axis=1, op=STATE, ra=1)], num_groups=2, key_mode=1, ts_column=0, block_target=64)
    n = 200
    rc, data, _ = write(S, [(n, 2 * n, [np.ones(n, np.int64)] * 2,
                             [i64(np.arange(n)), i64(np.tile([100, 101], n)), i64(np.ones(2 * n))])])
    assert rc == 0 and capi.open_rc(data) == 0
    c = capi.parse(data, 2)
    for cr in (1 << 31, 262145):              # 64-message blocks may hold at most max(4 * 64, 262144) levels
        def big(b, e, cr=cr):
            return {**e, "cr": cr} if b is c["blocks"][0] else e
        assert capi.open_rc(capi.build(c, override=big)) == ERR_CORRUPT


# ------------------------------------------------------------------------------------------ run-length lanes

def _lane(payload):
    return capi.enc_uv(len(payload)) + payload


def _const(v):
    return _lane(bytes([1, 0]) + capi.enc_uv(capi.zz(v)))


def _rle(r, values, lens, tail=b""):
    return _lane(bytes([6]) + capi.enc_uv(r) + values + lens + tail)


def _read_with_lane(lane, n=100):
    c = capi.parse(_flat(np.arange(n) * 7), 0)
    c["blocks"][0]["bytes"] = bytearray(capi.enc_uv(n) + lane)
    f = File(capi.build(c))
    assert f.rc == 0
    rc, res = f.read({0: (np.int64, n, False)})
    f.close()
    return rc, res[0][0][:n] if rc == 0 else None


def test_run_lane_expands_its_runs():
    rc, got = _read_with_lane(_rle(2, _const(-5), _const(49)))
    assert rc == 0 and got.tolist() == [-5] * 100


@pytest.mark.parametrize("lane", [
    _rle(2, _const(-5), _const(50)),                      # runs longer than the lane
    _rle(2, _const(-5), _const(48)),                      # runs shorter than the lane
    _rle(2, _const(-5), _const(-1)),                      # a negative run length
    _rle(0, _lane(bytes([0])), _lane(bytes([0]))),        # no runs
    _rle(101, _const(1), _const(0)),                      # more runs than items
    _rle(2, _const(-5), _const(49), tail=b"\0"),          # bytes left over
    _rle(2, _rle(2, _const(1), _const(0)), _const(49)),   # a run lane inside a run lane
])
def test_malformed_run_lanes_are_corrupt(lane):
    rc, _ = _read_with_lane(lane)
    assert rc == ERR_CORRUPT


def _split(B, hi_lane, low: bytes, n=100):
    return _lane(bytes([7, B]) + hi_lane + low)


def test_split_lane_joins_top_and_low_bits():
    low = bytes((7 * k + 1) & 0xFF for k in range((100 * 23 + 7) // 8))
    rc, got = _read_with_lane(_split(23, _const(0x7F), low))
    bits = int.from_bytes(low, "little")
    assert rc == 0 and got.tolist() == [(0x7F << 23) | ((bits >> (23 * i)) & ((1 << 23) - 1)) for i in range(100)]


@pytest.mark.parametrize("lane", [
    _split(24, _const(1), bytes((100 * 24 + 7) // 8)),                  # a width other than 23 or 52
    _split(23, _const(1), bytes((100 * 23 + 7) // 8 - 1)),              # low bits short by a byte
    _split(23, _const(1), bytes((100 * 23 + 7) // 8 + 1)),              # a byte left over
    _split(52, _const(1 << 12), bytes((100 * 52 + 7) // 8)),            # top bits wider than 64 - B
    _split(23, _rle(2, _const(1), _const(49)), bytes((100 * 23 + 7) // 8)),  # a run lane inside
    _split(23, _split(23, _const(1), bytes((100 * 23 + 7) // 8)), b""),       # a split lane inside
])
def test_malformed_split_lanes_are_corrupt(lane):
    rc, _ = _read_with_lane(lane)
    assert rc == ERR_CORRUPT


def _raw64(vals: np.ndarray, spec: bytes | None = None, has_spec: int | None = None, tail: bytes = b"") -> bytes:
    hs = (1 if spec is not None else 0) if has_spec is None else has_spec
    body = bytes([4, hs]) + np.asarray(vals, dtype="<i8").tobytes() + (spec or b"") + tail
    return _lane(body)


def test_raw64_lane_roundtrips_and_caps_incompressible_expansion():
    rng = np.random.default_rng(77)
    vals = rng.integers(-(1 << 62), 1 << 62, size=100, dtype=np.int64)
    rc, got = _read_with_lane(_raw64(vals))
    assert rc == 0 and np.array_equal(got, vals)

    # Full-entropy 64-bit integers automatically emit L_RAW64 instead of expanding beyond 8 B/row
    rnd = rng.integers(np.iinfo(np.int64).min, np.iinfo(np.int64).max, size=4096, dtype=np.int64)
    data = _flat(rnd)
    f = File(data)
    assert f.rc == 0
    rc2, res = f.read({0: (np.int64, 4096, False)})
    f.close()
    assert rc2 == 0 and np.array_equal(res[0][0][:4096], rnd)
    assert len(data) < 4096 * 8 + 256


@pytest.mark.parametrize("lane", [
    _lane(bytes([4, 2]) + bytes(800)),                            # invalid has_spec flag > 1
    _lane(bytes([4, 1]) + bytes(800) + bytes(100)),               # has_spec=1 on a lane with n_spec=0 (STEP/RAW non-null)
    _lane(bytes([4, 0]) + bytes(799)),                            # truncated by 1 byte
    _lane(bytes([4, 0]) + bytes(801)),                            # 1 trailing byte
])
def test_malformed_raw64_lanes_are_corrupt(lane):
    # Test against a STEP non-nullable column (where value lane has n_spec == 0)
    S = schema([dict(name="x", kind=0, op=STEP)])
    _, base, _ = write(S, [(101, 0, None, [i64(np.arange(101, dtype=np.int64))])])
    c = capi.parse(base, 0)
    c["blocks"][0]["bytes"] = bytearray(capi.enc_uv(101) + capi.enc_uv(0) + lane)
    f = File(capi.build(c))
    assert f.rc == 0
    rc, _ = f.read({0: (np.int64, 101, False)})
    f.close()
    assert rc == ERR_CORRUPT


# ------------------------------------------------------------------------------------- copies next to specials

def test_copies_in_lanes_with_special_codes():
    """A value that repeats one of the last few values is coded as a copy (CDE_COPY). Lanes with special codes
    (in-band nulls, book transitions) used to go without copies, so a nullable column cost many times what the
    same values cost without a null. Copies refer only to normal items; specials stay specials."""
    g = np.random.default_rng(7)
    n = 60_000
    seg = np.repeat(np.arange(n // 600 + 1), 600)[:n]
    v = (g.integers(1, 10**9, (seg[-1] + 1, 5))[seg, np.arange(n) % 5]).astype(np.int64)  # period 5 per segment
    nulls = (np.repeat(g.random(n // 300 + 1) < 0.2, 300)[:n]).astype(np.uint8)
    rc, data, _ = write(schema([dict(name="x", kind=0, op=RAW, flags=NULLABLE)]), [(n, 0, None, [(v, nulls, False)])])
    assert rc == 0
    vals, nl = read_i64(data, {0: n})
    assert nl[0].tolist() == nulls.tolist()
    assert np.array_equal(np.where(nulls == 1, 0, vals[0]), np.where(nulls == 1, 0, v))
    rc, plain, _ = write(schema([dict(name="x", kind=0, op=RAW)]), [(n, 0, None, [i64(v)])])
    sizes = []
    for d in (data, plain):
        f = File(d)
        out = (capi.c_int64 * 2)()
        assert L.aura_file_column_bytes(f.f, out) == 0
        f.close()
        sizes.append(out[0])
    assert sizes[0] < sizes[1] * 4, sizes  # it was 54 times the size: 147,609 B against 2,741 B
