"""Decimal columns read as doubles: every kernel (scalar division, the AVX2 FMA sequence, AVX-512) must give
exactly ticks / 10^scale, the correctly rounded IEEE quotient, bit for bit.

The hard values are the ticks closest to a half-way point between two doubles (where an approximate quotient
rounds the wrong way), the edges where a kernel switches from its vector path to division (2^51, 2^52, 2^53),
and multiples of 10^scale. The scratch harness of the review ran 10^8 values per scale; this is the fast check.
"""
import random

import numpy as np
import pytest
from capi import File, schema, write

from aura import _core as C

N_RANDOM = 20_000
N_HARD = 4_000


def hard_ticks(scale: int, rng: random.Random, lim: int) -> list[int]:
    """Ticks t (|t| <= lim) next to (midpoint of two adjacent doubles) * 10^scale, computed in exact integers."""
    out = []
    hi = max(1, lim // 10**scale)
    emax = hi.bit_length()
    while len(out) < N_HARD:
        e = rng.randrange(-60, emax + 1)
        m = rng.getrandbits(52) | (1 << 52)  # q = m * 2^(e - 53); its successor is (m + 1) * 2^(e - 53)
        num = (2 * m + 1) * 10**scale  # midpoint * 10^scale = num * 2^(e - 54)
        sh = e - 54
        x = num << sh if sh >= 0 else (num + (1 << (-sh - 1))) >> -sh
        if x > lim:
            continue
        for d in (-1, 0, 1):
            out.append((x + d) * (-1 if rng.random() < 0.5 else 1))
    return out


def ticks_for(scale: int) -> np.ndarray:
    rng = random.Random(1000 + scale)
    lim = 1 << 53
    vals = [0, 1, -1, lim, -lim, lim - 1, 1 - lim]
    for b in (51, 52):
        vals += [(1 << b) + d for d in range(-3, 4)] + [-(1 << b) + d for d in range(-3, 4)]
    vals += [rng.randrange(-lim, lim + 1) >> rng.randrange(0, 54) for _ in range(N_RANDOM)]
    vals += [k * 10**scale + d for k in (1, 3, 7, 10**3, 10**6) for d in range(-2, 3) if abs(k * 10**scale + d) <= lim]
    vals += hard_ticks(scale, rng, 1 << 52) + hard_ticks(scale, rng, lim)
    return np.array(vals, dtype=np.int64)


@pytest.mark.parametrize("scale", range(19))
def test_decimal_ticks_read_as_the_correctly_rounded_quotient(scale: int) -> None:
    t = ticks_for(scale)
    n = len(t)
    S = schema([{"name": "px", "kind": C.AURA_KIND_FLOAT64, "scale": scale}])
    rc, data, _ = write(S, [(n, 0, None, [(t, None, False)])])
    assert rc == 0
    f = File(data)
    assert f.rc == 0
    try:
        rc, res = f.read({0: (np.float64, n, True)})
        assert rc == 0
        got = res[0][0][:n]
        rc, res = f.read({0: (np.int64, n, False)})
        assert rc == 0
        assert np.array_equal(res[0][0][:n], t)
    finally:
        f.close()
    want = t.astype(np.float64) / np.float64(10**scale)  # numpy divides in IEEE double, correctly rounded
    bad = np.flatnonzero(got.view(np.int64) != want.view(np.int64))
    assert bad.size == 0, f"scale {scale}: {bad.size} of {n} differ, first tick {t[bad[0]]}: {got[bad[0]]!r} != {want[bad[0]]!r}"
