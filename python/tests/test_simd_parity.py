"""The vector decoder (AVX2 or NEON) and the portable one must produce the same bits.

The test builds a portable copy of the core (AURA_NO_SIMD) next to the library the package loaded and
decodes the same files with both. The files are made to hit every way a lane item is reconstructed: dictionary
entries in and out of the 16 the vector path looks up, entries that do not fit int16 or int32, escapes (some
wider than one 64-bit load), copy symbols, special codes (nulls, order-book quantities), and the cold
symbols of a hot/cold split, all mixed inside the same groups of 16 items.
"""
import ctypes
import os
import platform
import shutil
import subprocess
from ctypes import POINTER, byref, c_int, c_int32, c_int64, c_uint8, c_void_p
from pathlib import Path

import numpy as np
import pytest

import aura
from aura import _core as C

import capi
from capi import schema, write

CSRC = Path(__file__).resolve().parents[2] / "csrc"


@pytest.fixture(scope="module")
def portable(tmp_path_factory):
    cc = os.environ.get("CC", "cc")
    if not (CSRC / "aura.c").is_file() or shutil.which(cc) is None:
        pytest.skip("needs the C sources and a C compiler")
    out = tmp_path_factory.mktemp("portable") / "libaura_portable.so"
    # AURA_NO_SIMD: on arm64 NEON is part of the base architecture, so leaving out flags is not enough
    cmd = [cc, "-O2", "-std=c11", "-fPIC", "-shared", "-DAURA_NO_SIMD", f"-I{CSRC}", str(CSRC / "aura.c"), "-o",
           str(out), "-lpthread", "-lm"]
    if platform.machine().lower() in ("x86_64", "amd64"):
        cmd.insert(1, "-mno-avx2")
    res = subprocess.run(cmd, capture_output=True, text=True)
    assert res.returncode == 0, res.stderr
    lib = ctypes.CDLL(str(out))
    lib.aura_file_open_mem.argtypes = [POINTER(c_void_p), POINTER(c_uint8), c_int64, c_int]
    lib.aura_file_close.argtypes = [c_void_p]
    lib.aura_file_num_blocks.argtypes = [c_void_p]
    lib.aura_file_num_blocks.restype = c_int64
    lib.aura_file_read_blocks.argtypes = [c_void_p, c_int64, c_int64, POINTER(C.AuraMaskC), POINTER(C.AuraColOutC),
                                          POINTER(POINTER(c_int64)), c_int32, c_int]
    lib.aura_file_read_blocks.restype = c_int
    return lib


def _decode(lib, data, specs):
    """specs: {slot: (dtype, rows, out_is_f64)} -> {slot: (values, nulls)} decoded by `lib`"""
    buf = (c_uint8 * len(data)).from_buffer_copy(data)
    f = c_void_p()
    assert lib.aura_file_open_mem(byref(f), buf, len(data), 1) == 0
    outs = (C.AuraColOutC * 255)()
    mask = C.AuraMaskC()
    res = {}
    for i, (dt, n, f64) in specs.items():
        a = np.zeros(max(n, 1), dt)
        nb = np.full(max(n, 1), 0xEE, np.uint8)
        outs[i].data = a.ctypes.data
        outs[i].nulls = nb.ctypes.data_as(POINTER(c_uint8))
        outs[i].out_is_f64 = int(f64)
        res[i] = (a, nb)
        mask.w[i >> 6] |= 1 << (i & 63)
    rc = lib.aura_file_read_blocks(f, 0, lib.aura_file_num_blocks(f), byref(mask), outs, None, 1, 1)
    lib.aura_file_close(f)
    assert rc == 0, rc
    return res


def _lane_flags(data):
    """(mode, cflags) of the first lane of every block of a one-slot RAW file"""
    c = capi.parse(data, 0)
    out = []
    for b in c["blocks"]:
        body = bytes(b["bytes"])
        _, p = capi.uv(body, 0)       # rows
        _, p = capi.uv(body, p)       # lane length
        out.append((body[p], body[p + 1] if body[p] == 5 else None))
    return out


def _mixed(rng, n, dict_vals, p_dict, p_copy, wide=False):
    """Items drawn from a skewed dictionary, short-distance repeats, and escapes (some beyond 56 bits)"""
    hi = np.where(wide & (rng.random(n) < 0.3), 1 << 62, 1 << 40)
    x = rng.integers(-hi, hi)
    kind = rng.random(n)
    if dict_vals:
        w = 0.6 ** np.arange(len(dict_vals))
        pick = rng.choice(len(dict_vals), size=n, p=w / w.sum())
        use = kind < p_dict
        x[use] = np.asarray(dict_vals, np.int64)[pick[use]]
    dist = rng.integers(1, 9, n)
    for i in np.flatnonzero((kind >= p_dict) & (kind < p_dict + p_copy) & (np.arange(n) >= 8)):
        x[i] = x[i - dist[i]]
    return x


CASES = {
    # name: (dictionary values, share of dictionary items, share of copies, wide escapes, nullable, unsigned)
    "int16_dict_copies": (list(range(-6, 7)), 0.55, 0.30, False, False, False),
    "int16_dict_nulls": (list(range(0, 12)), 0.75, 0.0, False, True, False),
    "int32_dict_copies": ([100_000 * k for k in range(1, 9)], 0.6, 0.25, False, False, False),
    "int64_dict_nulls": ([(1 << 40) + k for k in range(10)], 0.7, 0.0, True, True, False),
    "hot_cold_split": (list(range(40)), 0.95, 0.0, False, False, False),
    "hot_cold_nulls": (list(range(40)), 0.9, 0.0, False, True, False),
    "escapes_only_wide": ([], 0.0, 0.0, True, False, False),
    "unsigned_dict": (list(range(0, 15)), 0.75, 0.0, False, False, True),
}


@pytest.mark.parametrize("case", sorted(CASES))
def test_vector_and_portable_lane_decoders_agree(portable, case):
    dvals, p_dict, p_copy, wide, nullable, unsigned = CASES[case]
    rng = np.random.default_rng(sum(map(ord, case)))
    n = 140_000
    x = _mixed(rng, n, dvals, p_dict, p_copy, wide)
    if unsigned:
        x = np.abs(x)
    nulls = (rng.random(n) < 0.08).astype(np.uint8) if nullable else None
    flags = (C.AURA_SF_NULLABLE if nullable else 0) | (C.AURA_SF_UNSIGNED if unsigned else 0)
    S = schema([dict(name="x", kind=C.AURA_KIND_INT64, flags=flags, op=C.AURA_OP_RAW)])
    rc, data, _ = write(S, [(n, 0, None, [(x, nulls, False)])])
    assert rc == 0
    lanes = _lane_flags(data)
    assert all(mode == 5 for mode, _ in lanes), lanes  # every block is an L_CDE lane
    if p_copy:
        assert any(cf & 0x10 for _, cf in lanes), lanes  # CF_COPY
    if nullable:
        assert all(cf & 0x02 for _, cf in lanes), lanes  # CF_SENTINEL
    spec = {0: (np.int64, n, False)}
    got = _decode(capi.L, data, spec)[0]
    ref = _decode(portable, data, spec)[0]
    assert np.array_equal(got[0], ref[0]) and np.array_equal(got[1], ref[1])
    valid = nulls == 0 if nullable else np.ones(n, bool)
    assert np.array_equal(got[0][valid], x[valid])
    assert np.array_equal(got[1], nulls if nullable else np.zeros(n, np.uint8))


def test_order_book_state_lanes_agree(portable):
    """Quantity lanes of a book carry three special codes (delete, previous, unchanged) next to the values"""
    rng = np.random.default_rng(7)
    n = 120_000
    px = np.round(100 + rng.integers(-40, 40, n) * 0.01, 2)
    qty = np.where(rng.random(n) < 0.3, 0.0, np.round(rng.integers(1, 30, n) * 0.5, 1))
    ts = 1_700_000_000_000 + np.cumsum(rng.integers(0, 3, n))
    side = np.where(rng.integers(0, 2, n) == 1, "bid", "ask").astype(object)
    data = aura.write_book(None, {"ts": ts, "side": side, "price": px, "qty": qty})
    f = capi.File(data)
    sc = capi.L.aura_file_schema(f.f).contents
    nslots = sc.num_slots
    p_rows = capi.L.aura_file_parent_rows(f.f)
    c_rows = capi.L.aura_file_child_rows(f.f)
    f.close()
    specs = {}
    for i in range(nslots):
        sl = sc.slots[i]
        rows = p_rows if sl.axis == 0 else c_rows
        if sl.phys_kind == C.AURA_KIND_BOOL:
            specs[i] = (np.uint8, rows, False)
        elif sl.phys_kind == C.AURA_KIND_STR:
            specs[i] = (np.int32, rows, False)
        else:
            specs[i] = (np.int64, rows, False)
    got = _decode(capi.L, data, specs)
    ref = _decode(portable, data, specs)
    for i in specs:
        assert np.array_equal(got[i][0], ref[i][0]) and np.array_equal(got[i][1], ref[i][1]), i
    back = aura.read(data)
    assert np.array_equal(back["price"], px) and np.array_equal(back["qty"], qty)


@pytest.mark.parametrize("nullable", [False, True])
def test_run_lanes_decode_alike_and_exactly(portable, nullable):
    """L_RLE lanes (values held for a few rows) expand in place in the output; runs of 1 to 9 rows, with nulls"""
    rng = np.random.default_rng(21 + nullable)
    n = 150_000
    lens = rng.integers(1, 10, n)
    reps = np.cumsum(lens)
    nrun = int(np.searchsorted(reps, n)) + 1
    vals = rng.integers(-5, 60, nrun).astype(np.int64)
    x = np.repeat(vals, lens[:nrun])[:n]
    nulls = None
    if nullable:
        run_null = rng.random(nrun) < 0.1
        nulls = np.repeat(run_null, lens[:nrun])[:n].astype(np.uint8)
    flags = C.AURA_SF_NULLABLE if nullable else 0
    S = schema([dict(name="x", kind=C.AURA_KIND_INT64, flags=flags, op=C.AURA_OP_RAW)])
    rc, data, _ = write(S, [(n, 0, None, [(x, nulls, False)])])
    assert rc == 0
    assert any(mode == 6 for mode, _ in _lane_flags(data)), _lane_flags(data)  # L_RLE
    spec = {0: (np.int64, n, False)}
    got = _decode(capi.L, data, spec)[0]
    ref = _decode(portable, data, spec)[0]
    assert np.array_equal(got[0], ref[0]) and np.array_equal(got[1], ref[1])
    valid = nulls == 0 if nullable else np.ones(n, bool)
    assert np.array_equal(got[0][valid], x[valid])
    assert np.array_equal(got[1], nulls if nullable else np.zeros(n, np.uint8))
