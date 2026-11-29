"""The batched item path of L_CDE lanes (lane_decode.c, cde_group) at its edges, under whatever instruction set this
process runs (AURA_ISA; test_isa.py compares the variants on the same files through isa_cases.bitlen_case).

A group of 16 items reads its escape bits with one unaligned 64-bit load per item when the whole group fits the
escape stream, and with the bounded reader otherwise (the last bytes of a stream, classes wider than 56 bits, or a
damaged lane whose bit lengths run past the end). The cases put escapes of every bit length 0..64 next to
dictionary items, copies and nulls, in lanes shorter than one group and in lanes that end inside a group.
"""
import numpy as np
import pytest
from isa_cases import bitlen_case

import capi


def _read(data, n):
    f = capi.File(data)
    assert f.rc == 0, f.rc
    try:
        rc, res = f.read({0: (np.int64, n, False)})
    finally:
        f.close()
    return rc, (res[0][0][:n], res[0][1][:n]) if rc == 0 else None


@pytest.mark.parametrize("n", [1, 7, 15, 16, 17, 31, 33, 255, 4099, 70_001])
@pytest.mark.parametrize("kind", ["all_bits", "narrow", "escapes_only", "dict_only", "copies", "nulls"])
def test_batched_items_read_back_exactly(kind, n):
    data, x, nulls = bitlen_case(kind, n)
    rc, got = _read(data, n)
    assert rc == 0, rc
    vals, got_nulls = got
    valid = nulls == 0 if nulls is not None else np.ones(n, bool)
    assert np.array_equal(vals[valid], x[valid])
    if nulls is not None:
        assert np.array_equal(got_nulls, nulls)


def _cde_classes(body):
    """Offsets of the escape class words (2 bytes each) of the first lane of a one-column RAW block, and the lane's
    cflags. Layout (SPEC 6.3): mode, cflags, [nsp], g, K, K dictionary varints, E, E class words."""
    _, p = capi.uv(body, 0)  # rows
    _, p = capi.uv(body, p)  # lane length
    assert body[p] == 5  # L_CDE
    cflags = body[p + 1]
    p += 2
    if cflags & 0x02:  # CF_SENTINEL: special codes
        p += 1
    _, p = capi.uv(body, p)  # g
    k, p = capi.uv(body, p)
    for _ in range(k):
        _, p = capi.uv(body, p)
    e, p = capi.uv(body, p)
    return [p + 2 * j for j in range(e)], cflags


def _mutated(data, change):
    """The file with every escape class word w of its first block replaced by change(w), CRCs recomputed"""
    c = capi.parse(data, 0)
    body = c["blocks"][0]["bytes"]
    offs, _ = _cde_classes(body)
    assert offs
    for o in offs:
        w = body[o] | body[o + 1] << 8
        w = change(w)
        body[o], body[o + 1] = w & 0xFF, w >> 8
    return capi.build(c)


def _bl(fn):
    """change() for the bit length field (low 7 bits) of a class word"""
    return lambda w: (w & ~0x7F) | fn(w & 0x7F)


@pytest.mark.parametrize("kind", ["narrow", "all_bits"])
@pytest.mark.parametrize(
    "what,change",
    [
        ("bit lengths past the end of the stream (one 64-bit load each)", _bl(lambda b: min(b + 9, 59) if b >= 3 else b)),
        ("bit lengths past the end of the stream (wider than one load)", _bl(lambda b: 64 if b >= 3 else b)),
        ("bit lengths short of the end of the stream", _bl(lambda b: b - 2 if b >= 5 else b)),
        ("invalid escape class (bit length above 64)", _bl(lambda b: 65 + (b & 7))),
    ],
)
def test_damaged_escape_classes_are_refused(kind, what, change):
    n = 20_000
    data, _, _ = bitlen_case(kind, n)
    bad = _mutated(data, change)
    assert bad != data, what
    rc, _ = _read(bad, n)
    assert rc != 0, what
