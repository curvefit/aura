"""Lane items read back exactly, under whatever instruction set this process runs (AURA_ISA).

The files hit every way a lane item is reconstructed: dictionary entries in and out of the 16 the vector paths
look up, entries that do not fit int16 or int32, escapes (some wider than one 64-bit load), copy symbols,
special codes (nulls, order-book quantities), the cold symbols of a hot/cold split, all mixed inside the same
groups of 16 items, and run lanes. test_isa.py reads the same files under every variant and compares them.
"""
import numpy as np
import pytest
from isa_cases import LANES, lane_case, run_case

import aura
import capi


def _decode(data, specs):
    """specs: {column: (dtype, rows, out_is_f64)} -> {column: (values, nulls)}"""
    f = capi.File(data)
    assert f.rc == 0
    try:
        rc, res = f.read(specs)
    finally:
        f.close()
    assert rc == 0, rc
    return {i: (res[i][0][: specs[i][1]], res[i][1][: specs[i][1]]) for i in specs}


def _lane_flags(data):
    """(mode, cflags) of the first lane of every block of a one-column RAW file"""
    c = capi.parse(data, 0)
    out = []
    for b in c["blocks"]:
        body = bytes(b["bytes"])
        _, p = capi.uv(body, 0)  # rows
        _, p = capi.uv(body, p)  # lane length
        out.append((body[p], body[p + 1] if body[p] == 5 else None))
    return out


@pytest.mark.parametrize("case", sorted(LANES))
def test_lane_items_read_back_exactly(case):
    _, p_dict, p_copy, _, nullable, _ = LANES[case]
    data, x, nulls = lane_case(case)
    n = len(x)
    lanes = _lane_flags(data)
    assert all(mode == 5 for mode, _ in lanes), lanes  # every block is an L_CDE lane
    if p_copy:
        assert any(cf & 0x10 for _, cf in lanes), lanes  # CF_COPY
    if nullable:
        assert all(cf & 0x02 for _, cf in lanes), lanes  # CF_SENTINEL
    got, got_nulls = _decode(data, {0: (np.int64, n, False)})[0]
    valid = nulls == 0 if nullable else np.ones(n, bool)
    assert np.array_equal(got[valid], x[valid])
    assert np.array_equal(got_nulls, nulls if nullable else np.zeros(n, np.uint8))


def test_order_book_state_lanes_read_back_exactly():
    """Quantity lanes of a book carry three special codes (delete, previous, unchanged) next to the values"""
    rng = np.random.default_rng(7)
    n = 120_000
    px = np.round(100 + rng.integers(-40, 40, n) * 0.01, 2)
    qty = np.where(rng.random(n) < 0.3, 0.0, np.round(rng.integers(1, 30, n) * 0.5, 1))
    ts = 1_700_000_000_000 + np.cumsum(rng.integers(0, 3, n))
    side = np.where(rng.integers(0, 2, n) == 1, "bid", "ask").astype(object)
    data = aura.write_book(None, {"ts": ts, "side": side, "price": px, "qty": qty})
    back = aura.read(data)
    assert np.array_equal(back["price"], px) and np.array_equal(back["qty"], qty)


@pytest.mark.parametrize("nullable", [False, True])
def test_run_lanes_read_back_exactly(nullable):
    """L_RLE lanes (values held for a few rows) expand in place in the output; runs of 1 to 9 rows, with nulls"""
    data, x, nulls = run_case(nullable)
    n = len(x)
    assert any(mode == 6 for mode, _ in _lane_flags(data)), _lane_flags(data)  # L_RLE
    got, got_nulls = _decode(data, {0: (np.int64, n, False)})[0]
    valid = nulls == 0 if nullable else np.ones(n, bool)
    assert np.array_equal(got[valid], x[valid])
    assert np.array_equal(got_nulls, nulls if nullable else np.zeros(n, np.uint8))

