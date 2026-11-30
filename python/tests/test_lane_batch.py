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


def _copy_lane(n, dist_of, nulls_every=0, seed=5):
    """A one-column file whose items repeat the item dist_of(i) back (1..8) wherever dist_of gives one, next to
    escapes (random 40-bit values) and small dictionary values; nulls_every > 0 adds nulls (special codes)."""
    rng = np.random.default_rng(seed)
    x = np.where(rng.random(n) < 0.5, rng.integers(-(1 << 40), 1 << 40, n), rng.integers(0, 4, n)).astype(np.int64)
    for i in range(8, n):
        d = dist_of(i)
        if d:
            x[i] = x[i - d]
    nulls = None
    flags = 0
    if nulls_every:
        nulls = (np.arange(n) % nulls_every == 3).astype(np.uint8)
        flags = capi.C.AURA_COL_NULLABLE
    S = capi.schema([dict(name="x", kind=capi.C.AURA_KIND_INT64, flags=flags, op=capi.C.AURA_OP_RAW)])
    rc, data, _ = capi.write(S, [(n, 0, None, [(x, nulls, False)])])
    assert rc == 0, rc
    return data, x, nulls


@pytest.mark.parametrize(
    "name,dist_of",
    [
        *[(f"distance_{d}", (lambda d: lambda i: d if (i * 2654435761) % 1000 < 300 else 0)(d)) for d in range(1, 9)],
        ("copies_of_copies", lambda i: 1 if i % 16 in (4, 5, 6, 7) else 0),  # runs of 4 copies, each of the last
        # a copy as the first item of a group (reaching into the group before), next to other copies
        ("first_item_of_a_group", lambda i: (i // 16) % 8 + 1 if i % 16 == 0 else (2 if i % 3 == 0 else 0)),
        ("whole_groups", lambda i: 2 if (i // 16) % 5 == 0 else 0),
        ("mixed_shares", lambda i: (i % 7) + 1 if (i * 2654435761) % 97 < (i // 512) % 97 else 0),
    ],
)
@pytest.mark.parametrize("nulls_every", [0, 11])
def test_copy_symbols_read_back_exactly(name, dist_of, nulls_every):
    n = 40_000
    data, x, nulls = _copy_lane(n, dist_of, nulls_every)
    body = capi.parse(data, 0)["blocks"][0]["bytes"]
    _, cflags = _cde_classes(body) if body[capi.uv(body, capi.uv(body, 0)[1])[1]] == 5 else ([], 0)
    assert cflags & 0x10, (name, hex(cflags))  # CF_COPY: the lane uses copy symbols
    rc, got = _read(data, n)
    assert rc == 0, rc
    vals, got_nulls = got
    valid = nulls == 0 if nulls is not None else np.ones(n, bool)
    assert np.array_equal(vals[valid], x[valid]), name
    if nulls is not None:
        assert np.array_equal(got_nulls, nulls)
