"""Damaged book blocks (docs/SPEC.md 7.4, 7.5): every field of a block's book section, mutated in a file whose
CRCs are made right again, is refused (AURA_ERR_CORRUPT) by every read that decodes it, and never read out of
bounds (the sanitizer jobs run this file too). Also the writer's book counts (aura_writer_book_counts)."""
from __future__ import annotations

from ctypes import c_void_p

import numpy as np
import pytest

import capi
from capi import L, book_section, enc_uv, schema, write, zz

LADDER, STATE, RAW = 10, 11, 0
CORRUPT = -4


def i64(a):
    return (np.ascontiguousarray(a, dtype=np.int64), None, False)


def book_file(msgs=40, block=8, seed=3, counts=None):
    """A two-sided book of `msgs` messages (two bids, two asks each, prices moving), `block` messages per block"""
    rng = np.random.default_rng(seed)
    S = schema([dict(name="ts", kind=0), dict(name="px", kind=0, axis=1, op=LADDER, cm=5),
                dict(name="qty", kind=0, axis=1, op=STATE, ra=1, cm=5)],
               num_groups=2, key_mode=1, block_target=block)
    px, qty = [], []
    for m in range(msgs):
        mid = 1000 + int(rng.integers(-3, 4))
        px += [mid - 1, mid - 2 - int(rng.integers(0, 3)), mid + 1, mid + 2 + int(rng.integers(0, 3))]
        qty += [int(x) for x in rng.integers(0, 9, 4)]
    gc = [np.full(msgs, 2, np.int64)] * 2
    rc, data, _ = write(S, [(msgs, 4 * msgs, gc, [i64(np.arange(msgs)), i64(px), i64(qty)])], counts=counts)
    assert rc == 0
    return data, np.array(px, np.int64), np.array(qty, np.int64)


def reads(data, n_child):
    """Return codes of a price read, a quantity read and a depth view of the whole file"""
    f = capi.File(data)
    if f.rc != 0:
        return [f.rc]
    out = []
    for col in (1, 2):
        rc, _ = f.read({col: (np.int64, n_child, False)})
        out.append(rc)
    n_par = L.aura_file_parent_rows(f.f)
    bufs = [np.zeros(n_par * 2, np.int64) for _ in range(4)]
    rc = L.aura_file_read_depth_ex(f.f, 0, L.aura_file_num_blocks(f.f), 2, 0, None, None,
                                *[c_void_p(b.ctypes.data) for b in bufs], 1, 1)
    out.append(rc)
    f.close()
    return out


def mutate(data, blk, fn):
    c = capi.parse(data, 2)
    b = c["blocks"][blk]["bytes"]
    c["blocks"][blk]["bytes"] = bytearray(fn(bytes(b)))
    return capi.build(c)


def const_lane(v):
    """An L_CONST lane of value v (SPEC 6.1)"""
    body = bytes([1, 0]) + enc_uv(zz(v))
    return enc_uv(len(body)) + body


def test_the_file_reads_and_the_parser_finds_the_fields():
    data, px, qty = book_file()
    assert reads(data, len(px)) == [0, 0, 0]
    b = capi.parse(data, 2)["blocks"][1]["bytes"]
    sec = book_section(b, 2, 1)
    assert sec["mode"] in (2, 3) and sec["width"] == 16
    assert all(g["cnt"] >= 2 for g in sec["groups"])
    # rebuilding the block from the parsed pieces gives the same file
    assert mutate(data, 1, lambda x: x) == data


@pytest.mark.parametrize("mode", [0, 1, 4, 255])
def test_unknown_level_mode(mode):
    data, px, _ = book_file()
    sec = book_section(capi.parse(data, 2)["blocks"][1]["bytes"], 2, 1)
    bad = mutate(data, 1, lambda b: b[:sec["mode_at"]] + bytes([mode]) + b[sec["mode_at"] + 1:])
    assert reads(bad, len(px)) == [CORRUPT] * 3


@pytest.mark.parametrize("width", [0, 8, 32, 64])
def test_wrong_index_width(width):
    data, px, _ = book_file()
    sec = book_section(capi.parse(data, 2)["blocks"][1]["bytes"], 2, 1)
    bad = mutate(data, 1, lambda b: b[:sec["width_at"]] + bytes([width]) + b[sec["width_at"] + 1:])
    assert reads(bad, len(px)) == [CORRUPT] * 3


@pytest.mark.parametrize("delta", [1, -1, 1 << 20, 1 << 40])
def test_table_counts_that_disagree(delta):
    """A group count that does not match the starting book's lanes, or one beyond the rows the table can have.
    (Group 0's gaps here are one constant lane, which decodes to any count: with one level more, the table and the
    level numbers are those of another well-formed block, so the price read alone has nothing to refuse.)"""
    data, px, _ = book_file()
    sec = book_section(capi.parse(data, 2)["blocks"][1]["bytes"], 2, 1)
    g = sec["groups"][0]
    cnt_end = g["first_at"]
    bad = mutate(data, 1, lambda b: b[:g["cnt_at"]] + enc_uv(g["cnt"] + delta) + b[cnt_end:])
    got = reads(bad, len(px))
    assert got[1:] == [CORRUPT] * 2
    assert got[0] == (0 if delta == 1 else CORRUPT)


@pytest.mark.parametrize("gap", [-1, -2, -(1 << 62)])
def test_unsorted_table(gap):
    """Gaps that make two prices equal or step backwards (in two's complement: a step of 0 or past 2^63)"""
    data, px, _ = book_file()
    sec = book_section(capi.parse(data, 2)["blocks"][1]["bytes"], 2, 1)
    g = sec["groups"][1]
    bad = mutate(data, 1, lambda b: b[:g["lane_at"]] + const_lane(gap) + b[g["lane_end"]:])
    assert reads(bad, len(px)) == [CORRUPT] * 3


def test_table_passing_int64_max():
    data, px, _ = book_file()
    sec = book_section(capi.parse(data, 2)["blocks"][1]["bytes"], 2, 1)
    g = sec["groups"][1]
    first = enc_uv(zz((1 << 63) - 3))
    bad = mutate(data, 1, lambda b: b[:g["first_at"]] + first + const_lane(0) + b[g["lane_end"]:])
    assert reads(bad, len(px)) == [CORRUPT] * 3


def test_starting_book_with_the_wrong_number_of_levels():
    data, px, _ = book_file()
    sec = book_section(capi.parse(data, 2)["blocks"][1]["bytes"], 2, 1)
    at, end = sec["seeds"][0]
    empty = enc_uv(1) + bytes([0])  # L_EMPTY: zero items
    bad = mutate(data, 1, lambda b: b[:at] + empty + b[end:])
    got = reads(bad, len(px))
    assert got[1:] == [CORRUPT] * 2  # the price read alone steps over the starting book
    assert got[0] == 0


@pytest.mark.parametrize("v", [10**6, -10**6, 1 << 40, -(1 << 62)])
def test_level_number_outside_the_table(v):
    """The level lane of a block with residuals that leave the group's range: refused by the one check per
    block, before any loop indexes the arrays; residual 0 in mode 2 stays inside and reads (the control)"""
    data, px, _ = book_file()
    b1 = capi.parse(data, 2)["blocks"][1]["bytes"]
    sec = book_section(b1, 2, 1)
    ts_end = capi.lane_end(b1, sec["end"])
    px_end = capi.lane_end(b1, ts_end)
    bad = mutate(data, 1, lambda b: b[:ts_end] + const_lane(v) + b[px_end:])
    assert reads(bad, len(px)) == [CORRUPT] * 3
    if sec["mode"] == 2:
        ok = mutate(data, 1, lambda b: b[:ts_end] + const_lane(0) + b[px_end:])
        assert reads(ok, len(px)) == [0, 0, 0]


def counts_of(S, batches):
    c = {}
    rc, _, _ = write(S, batches, counts=c)
    assert rc == 0
    return c


def test_writer_counts_blocks_modes_widths_and_repeats():
    """aura_writer_book_counts: blocks per mode, blocks whose table needs 32-bit level numbers, messages that
    list a level twice"""
    c = {}
    book_file(counts=c)
    assert c["blocks"] == 5 and c["blocks_mode2"] + c["blocks_mode3"] == 5 and c["blocks_wide"] == 0
    assert c["messages"] == 40 and 4 <= c["max_levels"] <= 40
    S = schema([dict(name="ts", kind=0), dict(name="px", kind=0, axis=1, op=LADDER, cm=5),
                dict(name="qty", kind=0, axis=1, op=STATE, ra=1, cm=5)], num_groups=2, key_mode=1)
    # one message of 70,000 distinct prices: a 32-bit block; then a message listing one level twice
    n = 35_000
    px = np.r_[1_000_000 - 2 * np.arange(n), 1_000_001 + 2 * np.arange(n), [999_000, 999_000]]
    qty = np.ones(len(px), np.int64)
    c = counts_of(S, [(2, len(px), [np.array([n, 2]), np.array([n, 0])], [i64([0, 1]), i64(px), i64(qty)])])
    assert c["blocks"] == 1 and c["blocks_wide"] == 1 and c["max_levels"] == 2 * n
    assert c["messages_repeat"] == 1
    # snapshots that list a slowly changing subset of the levels the block uses cost nothing in mode 3; spread-out
    # updates take mode 2
    m = 400
    rng = np.random.default_rng(1)
    lv = [1000 - 7 * np.arange(40), 1001 + 7 * np.arange(40)]
    on = rng.random((2, 40)) < 0.5
    spx, nb, na = [], [], []
    for _ in range(m):
        on ^= rng.random((2, 40)) < 0.02
        for g in (0, 1):
            spx += lv[g][on[g]].tolist()
        nb.append(int(on[0].sum()))
        na.append(int(on[1].sum()))
    S2 = schema([dict(name="ts", kind=0), dict(name="snap", kind=2, flags=0x10),
                 dict(name="px", kind=0, axis=1, op=LADDER, cm=5), dict(name="qty", kind=0, axis=1, op=STATE, ra=2,
                                                                       cm=5)], num_groups=2, key_mode=1, block_target=100)
    upx = np.r_[1000 - rng.integers(0, 400, m), 1001 + rng.integers(0, 400, m)]
    up = np.empty(2 * m, np.int64)
    up[0::2], up[1::2] = upx[:m], upx[m:]
    batches = [(m, len(spx), [np.array(nb), np.array(na)],
                [i64(np.arange(m)), (np.ones(m, np.uint8), None, False), i64(spx), i64(np.arange(len(spx)) % 13 + 1)]),
               (m, 2 * m, [np.ones(m), np.ones(m)],
                [i64(np.arange(m) + m), (np.zeros(m, np.uint8), None, False), i64(up), i64(rng.integers(0, 9, 2 * m))])]
    c = counts_of(S2, batches)
    assert c["blocks"] == 8 and c["blocks_mode3"] >= 4 and c["blocks_mode2"] >= 1, c
