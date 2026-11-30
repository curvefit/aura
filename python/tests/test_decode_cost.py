"""The planner's decode-work table is measured, and this test measures it again.

planner.c charges a candidate the instructions per row its predictor form, its context mode and its references add
to a read (aura_plan_decode_ins), at one exchange rate of bits per row per instruction per row. The entries were
measured on x86-64 (the AVX2 pass): a column coded with the form against the same residual lane coded as STEP, read
whole with the instruction counter of the thread. This test repeats that measurement for every entry and fails when
one is off by more than 25% (2 instructions per row near zero), so the table cannot rot. It needs the hardware
counter (Linux x86-64, perf_event_open allowed) and the AVX2 pass; elsewhere it is skipped.
"""
from __future__ import annotations

import ctypes
import os
import platform
from ctypes import byref

import numpy as np
import pytest

import aura
import capi
from aura import _core as C

L = capi.L
L.aura_plan_decode_ins.argtypes = [ctypes.c_uint8, ctypes.c_uint8, ctypes.c_uint8]
L.aura_plan_decode_ins.restype = ctypes.c_double
NO = C.AURA_NO_COLUMN
N = 200_000
I64, F64, BOOL = C.AURA_KIND_INT64, C.AURA_KIND_FLOAT64, C.AURA_KIND_BOOL


class _Counter:
    """Instructions retired in user space by this thread (perf_event_open)"""

    def __init__(self) -> None:
        self.fd = -1
        if platform.system() != "Linux" or platform.machine() != "x86_64":
            return
        libc = ctypes.CDLL(None, use_errno=True)
        attr = (ctypes.c_uint8 * 64)()
        ctypes.c_uint32.from_buffer(attr, 0).value = 0  # PERF_TYPE_HARDWARE
        ctypes.c_uint32.from_buffer(attr, 4).value = 64  # PERF_ATTR_SIZE_VER0
        ctypes.c_uint64.from_buffer(attr, 8).value = 1  # PERF_COUNT_HW_INSTRUCTIONS
        ctypes.c_uint64.from_buffer(attr, 40).value = 1 | (1 << 5) | (1 << 6)  # disabled, exclude_kernel, exclude_hv
        libc.syscall.restype = ctypes.c_long
        self.fd = libc.syscall(298, attr, 0, -1, -1, 0)
        self.libc = libc

    def count(self, fn) -> int:
        self.libc.ioctl(self.fd, 0x2403, 0)  # RESET
        self.libc.ioctl(self.fd, 0x2400, 0)  # ENABLE
        fn()
        self.libc.ioctl(self.fd, 0x2401, 0)  # DISABLE
        return int.from_bytes(os.read(self.fd, 8), "little")


_CAL: list[float] = []


def _counter() -> _Counter:
    c = _Counter()
    if c.fd < 0:
        pytest.skip("no instruction counter here (Linux x86-64 with perf_event_open)")
    L.aura_simd.restype = ctypes.c_char_p
    if L.aura_simd().decode() != "avx2":
        pytest.skip("the table is of the AVX2 pass")
    if not _CAL:  # an optimized build: a walk coded by its steps reads as the reference entry says, within half
        walk = np.cumsum(np.random.default_rng(8).integers(-50, 51, N)) + 1_000_000
        _CAL.append(_alone(c, I64, C.AURA_OP_STEP, walk) / L.aura_plan_decode_ins(C.AURA_OP_AUTO, C.AURA_KIND_INT64, 0))
    if not 0.5 <= _CAL[0] <= 1.5:
        pytest.skip(f"not the optimized build the table was measured on (a plain read costs {_CAL[0]:.2f}x)")
    return c


def _ins_per_row(cnt: _Counter, data: bytes, reps: int = 5) -> float:
    f = capi.File(data, 0)
    assert f.rc == 0
    nb = L.aura_file_num_blocks(f.f)
    outs = (C.AuraColOutC * C.AURA_MAX_COLUMNS)()
    keep = []
    mask = C.AuraMaskC()
    for i, f64 in enumerate(_cols_of(data)):
        a = np.zeros(N, np.float64 if f64 else np.int64)
        keep.append(a)
        outs[i].data = a.ctypes.data
        outs[i].out_is_f64 = 1 if f64 else 0
        mask.w[i >> 6] |= 1 << (i & 63)
    vals = sorted(cnt.count(lambda: L.aura_file_read_blocks(f.f, 0, nb, byref(mask), outs, None, 1, 0))
                  for _ in range(reps))
    f.close()
    return vals[reps // 2] / N


_KINDS: dict[bytes, list[bool]] = {}


def _cols_of(data: bytes) -> list[bool]:
    return _KINDS[data]


def _write(cols, data, params=None) -> bytes:
    S = capi.schema(cols)
    for i, p in (params or {}).items():
        S.columns[i].pred_param = p
    rc, b, final = capi.write(S, [(N, 0, None, [(d, None, c["kind"] == F64) for d, c in zip(data, cols)])])
    assert rc == 0
    _KINDS[b] = [c["kind"] == F64 for c in cols]
    return b


def _same_lane(cnt, refs, x, op, ra, rb, resid, param=None, ctx=(0, NO), kind=I64, scale=0, plain=C.AURA_OP_STEP):
    """whole-read instructions per row of x coded by op, less x's residuals coded as the steps of a STEP column"""
    cols = [dict(name=f"r{j}", kind=k, op=o, scale=sc) for j, (_, k, o, sc) in enumerate(refs)]
    data = [d for d, _, _, _ in refs]
    xi = len(cols)
    form = _write(cols + [dict(name="x", kind=kind, op=op, ra=ra, rb=rb, cm=ctx[0], cs=ctx[1], scale=scale)],
                  data + [x], {xi: param} if param is not None else None)
    if resid is None:
        base = _write(cols + [dict(name="x", kind=kind, op=plain, ra=ra if plain == C.AURA_OP_SIGNED_STEP else NO,
                                   scale=scale)], data + [x])
    else:
        base = _write(cols + [dict(name="x", kind=kind, op=C.AURA_OP_STEP, scale=scale)],
                      data + [np.cumsum(resid).astype(np.int64)])
    return _ins_per_row(cnt, form) - _ins_per_row(cnt, base)


def _check(measured: float, op: int, param: int = 0, ctx: int = 0) -> None:
    want = L.aura_plan_decode_ins(op, param, ctx)
    assert abs(measured - want) <= max(0.25 * abs(want), 2.0), (op, param, ctx, measured, want)


def _cases():
    rng = np.random.default_rng(7)
    a = np.cumsum(rng.integers(-50, 51, N)) + 1_000_000
    P = C.AURA_OP_STEP
    e = rng.integers(-3, 4, N)
    yield "DIFF", ([(a, I64, P, 0)], a + e, C.AURA_OP_DIFF, 0, NO, np.r_[0, e[1:]]), {}
    yield "DIFF_PREV", ([(a, I64, P, 0)], np.r_[a[0], a[:-1]] + e, C.AURA_OP_DIFF_PREV, 0, NO, e), {}
    e2 = rng.integers(-2, 3, N)
    yield "DELTA_DIFF", ([(a, I64, P, 0)], a + np.cumsum(e2), C.AURA_OP_DELTA_DIFF, 0, NO, e2), {}
    flag = rng.random(N) < 0.5
    st = rng.integers(1, 40, N) * np.where(flag, -1, 1)
    yield "SIGNED_STEP", ([(flag.astype(np.uint8), BOOL, C.AURA_OP_FLIP, 0)], np.cumsum(st) + 10**6,
                          C.AURA_OP_SIGNED_STEP, 0, NO, np.abs(st)), {}
    u = rng.integers(0, 30, N)
    prev = np.r_[a[0], a[:-1]]
    yield "CLAMP_HI", ([(a, I64, P, 0), (prev, I64, P, 0)], np.maximum(a, prev) + u, C.AURA_OP_CLAMP_HI, 0, 1, u), {}
    qty = rng.integers(1, 1000, N)
    pn = rng.integers(-a // 20, a // 20 + 1)
    yield "PRODUCT", ([(a, I64, P, 2), (qty, I64, C.AURA_OP_RAW, 3)], a * qty + pn, C.AURA_OP_PRODUCT, 0, 1, pn), \
        {"scale": 5}
    key = rng.integers(0, 8, N)
    lv = np.cumsum(rng.integers(-5, 6, (N, 8)), axis=0)[np.arange(N), key] + 1000
    kr = np.zeros(N, np.int64)
    last: dict[int, int] = {}
    for t in range(N):
        k = int(key[t])
        kr[t] = lv[t] - (last[k] if k in last else (lv[t - 1] if t else 0))
        last[k] = lv[t]
    yield "KEY_STEP", ([(key, I64, C.AURA_OP_RAW, 0)], lv, C.AURA_OP_KEY_STEP, 0, NO, kr), {}
    yield "KEY_STATE", ([(key, I64, C.AURA_OP_RAW, 0)], lv, C.AURA_OP_KEY_STATE, 0, NO, kr), {}
    mv = np.sign(np.diff(a, prepend=a[0]))
    side = np.zeros(N, np.int64)
    cur = 0
    for k in range(N):
        cur = 1 if mv[k] > 0 else (0 if mv[k] < 0 else cur)
        side[k] = cur
    side = np.where(rng.random(N) < 0.02, 1 - side, side)
    for form, nm in ((1, "FOLLOW_changes"), (2, "FOLLOW_gaps"), (3, "FOLLOW_flags")):
        yield nm, ([(a, I64, P, 0)], side, C.AURA_OP_FOLLOW, NO if form == 1 else 0, NO, None), {"param": form}
    fa = a / 100.0
    fq = rng.lognormal(0, 1, N)
    yield "FLOAT_EXPR", ([(fa, F64, P, 2), (fq, F64, C.AURA_OP_RAW, 255)], fa * fq * (1 + rng.normal(0, 0.01, N)),
                         C.AURA_OP_FLOAT_EXPR, 0, 1, None), {"param": 7, "kind": F64, "scale": 255, "plain": C.AURA_OP_RAW}
    tsrc = np.cumsum(rng.integers(0, 3, N))
    yield "CTX_DT_FLIP4", ([(flag.astype(np.uint8), BOOL, C.AURA_OP_FLIP, 0), (tsrc, I64, P, 0)], np.cumsum(st) + 10**6,
                           C.AURA_OP_SIGNED_STEP, 0, NO, None), {"ctx": (C.AURA_CTX_DT_FLIP4, 1), "plain": C.AURA_OP_SIGNED_STEP}
    src = np.cumsum(rng.integers(-3, 4, N)) + 5000
    b = np.cumsum(rng.integers(-30, 31, N)) + 2_000_000
    for cm, nm in ((C.AURA_CTX_ZERO2, "CTX_ZERO2"), (C.AURA_CTX_SIGN3, "CTX_SIGN3"), (C.AURA_CTX_PRICE_PATH5, "CTX_PATH5"),
                   (C.AURA_CTX_DT6, "CTX_DT6")):
        yield nm, ([(src, I64, P, 0)], b, C.AURA_OP_STEP, NO, NO, None), {"ctx": (cm, 0)}


CASES = {nm: (args, kw) for nm, args, kw in _cases()}


def _alone(cnt, kind, op, x) -> float:
    """a one-column file read whole: what a read of another column alone pays for it as a reference"""
    return _ins_per_row(cnt, _write([dict(name="r", kind=kind, op=op)], [x]))


@pytest.mark.parametrize("name", list(CASES))
def test_the_decode_cost_table_is_what_a_read_costs(name: str) -> None:
    cnt = _counter()
    (refs, x, op, ra, rb, resid), kw = CASES[name]
    got = _same_lane(cnt, refs, x, op, ra, rb, resid, **kw)
    ctx = kw.get("ctx", (0, NO))[0]
    if ctx:  # the context's entry: the form is the plain one in both files
        _check(got, 0, 0, ctx)
    else:
        _check(got, op, kw.get("param", 0) or 0)


def test_a_reference_costs_what_reading_it_alone_costs() -> None:
    """The reference entries: a number column coded by its steps (a walk), a small-alphabet key and a flag"""
    cnt = _counter()
    rng = np.random.default_rng(8)
    walk = np.cumsum(rng.integers(-50, 51, N)) + 1_000_000
    _check(_alone(cnt, I64, C.AURA_OP_STEP, walk), C.AURA_OP_AUTO, C.AURA_KIND_INT64)
    small = (_alone(cnt, I64, C.AURA_OP_RAW, rng.integers(0, 8, N)) +
             _alone(cnt, BOOL, C.AURA_OP_FLIP, (rng.random(N) < 0.5).astype(np.uint8))) / 2
    _check(small, C.AURA_OP_AUTO, C.AURA_KIND_STR)
