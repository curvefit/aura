"""Lanes with more than 256 symbols in the 32-way rANS coder (CODER_IL32, SPEC 6.4 and 6.6, format version 8).

A CODER_IL32 stream may hold up to 1024 symbols at table log 11 or below (256 at table log 12): the reader keeps a
table slot's symbol, frequency and offset in one 32-bit word with the symbol in the top 32 - 2 * table_log bits.
The writer writes both coders for such a lane and keeps the smaller. The cases read back lanes of 260-520 symbols
both ways, refuse a stream whose alphabet does not fit its table log, and check the symbol field at its edges.
"""
import numpy as np
import pytest

import capi

CODER_IL32, CODER_STATIC = 1, 2


def _lane(n, nclass, skew, ctx=False, seed=3):
    """A RAW file whose column x holds n values spread over about nclass escape classes (bit length x sign x the two
    bits after the leading one) plus a few small dictionary values; skew > 0 makes the low classes more frequent.
    With ctx, x comes second, with the SIGN3 contexts of the first column c (SPEC 5.2), and the sign of c picks
    the low or the high half of the classes, so contexts pay."""
    rng = np.random.default_rng(seed)
    nb = nclass // 8 + 3
    c = rng.integers(-1, 2, n).astype(np.int64)
    w = (np.arange(3, nb) + 1.0) ** -skew
    bl = rng.choice(np.arange(3, nb), n, p=w / w.sum())
    if ctx:
        half = (nb - 3) // 2
        bl = np.where(c < 0, 3 + (bl - 3) % half, 3 + half + (bl - 3) % (nb - 3 - half))
    mant = rng.integers(0, 4, n)
    low = rng.integers(0, 1 << 62, n, dtype=np.int64) & ((np.int64(1) << (bl - 3).astype(np.int64)) - 1)
    u = (np.int64(1) << (bl - 1).astype(np.int64)) | (mant.astype(np.int64) << (bl - 3).astype(np.int64)) | low
    x = np.where(rng.random(n) < 0.5, -u, u)
    x = np.where(rng.random(n) < 0.05, rng.integers(0, 3, n), x).astype(np.int64)
    K = capi.C.AURA_KIND_INT64
    cols = [dict(name="x", kind=K, op=capi.C.AURA_OP_RAW)]
    if ctx:
        cols = [dict(name="c", kind=K, op=capi.C.AURA_OP_RAW), dict(name="x", kind=K, op=capi.C.AURA_OP_RAW, cm=4, cs=0)]
    S = capi.schema(cols)
    rc, data, _ = capi.write(S, [(n, 0, None, ([(c, None, False)] if ctx else []) + [(x, None, False)])])
    assert rc == 0, rc
    return data, x


def _coder_offset(body, col):
    """Offset of the coder byte of column col's lane in a block of RAW columns, and the lane's S_tot (SPEC 4.4,
    6.3)"""
    _, p = capi.uv(body, 0)  # rows
    for _ in range(col):
        ln, p = capi.uv(body, p)
        p += ln
    _, p = capi.uv(body, p)  # lane length
    assert body[p] == 5  # L_CDE
    cflags = body[p + 1]
    assert not cflags & 0x12  # no special codes, no copies
    p += 2
    _, p = capi.uv(body, p)  # g
    k, p = capi.uv(body, p)
    for _ in range(k):
        _, p = capi.uv(body, p)
    e, p = capi.uv(body, p)
    return p + 2 * e, k + e


def _read(data, n, col=0):
    f = capi.File(data)
    assert f.rc == 0, f.rc
    try:
        rc, res = f.read({col: (np.int64, n, False)})
    finally:
        f.close()
    return rc, res[col][0][:n] if rc == 0 else None


@pytest.mark.parametrize("ctx", [False, True])
@pytest.mark.parametrize("n", [3000, 40_000])
@pytest.mark.parametrize("nclass,skew", [(270, 1.5), (400, 0.0), (520, 1.0)])
def test_wide_lanes_read_back_exactly(n, nclass, skew, ctx):
    data, x = _lane(n, nclass, skew, ctx)
    body = capi.parse(data, 0)["blocks"][0]["bytes"]
    p, s_tot = _coder_offset(body, int(ctx))
    assert s_tot > 256, s_tot
    assert body[p] in (CODER_IL32, CODER_STATIC)
    rc, got = _read(data, n, int(ctx))
    assert rc == 0, rc
    assert np.array_equal(got, x)


def _il32_case():
    """A wide lane the writer stores with CODER_IL32 (with contexts that pay: the 32-way coder is smaller there)"""
    n = 40_000
    data, x = _lane(n, 300, 1.0, ctx=True)
    body = capi.parse(data, 0)["blocks"][0]["bytes"]
    p, s_tot = _coder_offset(body, 1)
    assert s_tot > 256 and body[p] == CODER_IL32, (s_tot, body[p])
    return data, x, p, s_tot


def test_the_writer_uses_the_32_way_coder_for_a_wide_lane():
    data, x, p, s_tot = _il32_case()
    body = capi.parse(data, 0)["blocks"][0]["bytes"]
    assert 9 <= body[p + 1] <= 11  # table log at most 11 for more than 256 symbols
    rc, got = _read(data, len(x), 1)
    assert rc == 0 and np.array_equal(got, x)


@pytest.mark.parametrize("places", [[0, 1, 2, 2, 2, 3, 5, 8], [2, 5, 8], list(range(12))])
@pytest.mark.parametrize("low", [1, -(10**7)])
def test_a_lane_of_many_decimal_exponents_keeps_those_that_save_most(places, low):
    """Seven digits before 0 to 11 zeros: with the bit lengths, signs and exponents that is more classes than the writer
    allows with every exponent, and without any the zeros cost up to 5 bytes a value (6.3, writer side)."""
    n, rng = 6000, np.random.default_rng(4)
    x = rng.integers(low, 10**7, n) * 10 ** (max(places) - np.asarray(places, np.int64)[rng.integers(0, len(places), n)])
    S = capi.schema([dict(name="x", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_RAW)], block_target=2048)
    rc, data, _ = capi.write(S, [(n, 0, None, [(x, None, False)])])
    assert rc == 0 and data[4] == 11
    f = capi.File(data)
    rc, res = f.read({0: (np.int64, n, False)})
    f.close()
    assert rc == 0 and np.array_equal(res[0][0], x)
    assert len(data) < 4.6 * n


def test_a_wide_alphabet_at_table_log_12_is_refused():
    """32 - 2 * 12 = 8 bits hold at most 256 symbols: a stream of S_tot > 256 at table log 12 is corrupt"""
    data, x, p, _ = _il32_case()
    c = capi.parse(data, 0)
    c["blocks"][0]["bytes"][p + 1] = 12
    rc, _ = _read(capi.build(c), len(x), 1)
    assert rc != 0



def _il32_stream(sym, ctx, nct, S, tl):
    """A CODER_IL32 stream (SPEC 6.6) of sym under contexts ctx (or None), written by the encoding rule of the spec
    with a table log the caller picks; dense frequency tables, unused contexts marked 0"""
    n = len(sym)
    T = 1 << tl
    n2 = (n + 31) // 32 * 32
    c_of = np.zeros(n2, np.int64)
    if ctx is not None:
        c_of[:n] = ctx
    cnt = np.zeros((nct, S), np.int64)
    np.add.at(cnt, (c_of[:n], sym), 1)
    pad = int(np.argmax(cnt[0])) if cnt[0].any() else 0
    cnt[0, pad] += n2 - n
    s_of = np.concatenate([sym, np.full(n2 - n, pad)]).astype(np.int64)
    F = np.zeros((nct, S), np.int64)
    for c in range(nct):
        tot = cnt[c].sum()
        if not tot:
            continue
        f = np.where(cnt[c] > 0, np.maximum(1, cnt[c] * T // tot), 0)
        f[np.argmax(f)] += T - f.sum()
        assert f.min() >= 0 and f.sum() == T
        F[c] = f
    Cum = np.concatenate([np.zeros((nct, 1), np.int64), np.cumsum(F, axis=1)[:, :-1]], axis=1)
    X = [1 << 16] * 32
    words = [[], [], [], []]
    for i in range(n2 - 1, -1, -1):
        k = i & 31
        c, s = int(c_of[i]), int(s_of[i])
        f, st = int(F[c, s]), int(Cum[c, s])
        x = X[k]
        if x >= f << (32 - tl):
            words[k // 8].append(x & 0xFFFF)
            x >>= 16
        X[k] = ((x // f) << tl) + (x % f) + st
    out = bytearray([tl])
    for c in range(nct):
        if not F[c].any():
            out.append(0)
            continue
        out.append(1)
        for v in F[c]:
            out += capi.enc_uv(int(v))
    for x in X:
        out += int(x).to_bytes(4, "little")
    for q in range(4):
        out += capi.enc_uv(len(words[q]))
    for q in range(4):
        for w in reversed(words[q]):
            out += int(w).to_bytes(2, "little")
    return bytes(out)


def _synthetic(tl, S=300, n=20_000, seed=9):
    """A two-column file whose second column's lane is built here: L_CDE with no dictionary and S escape classes
    that carry no raw bits (bit lengths 0..3, every sign, mantissa and decimal exponent), so every symbol is one
    value and the escape stream is empty; the symbols in a CODER_IL32 stream of table log tl under the SIGN3
    contexts of the first column. A reader that cut a symbol to 8 bits would still consume every byte."""
    cls = [bl | sg << 7 | m << 8 | e << 10 for e in range(19) for bl in range(4) for sg in range(2)
           for m in range(4 if bl == 3 else 2 if bl == 2 else 1)][:S]
    assert len(set(cls)) == S
    def val(w):
        bl, sg, m, e = w & 0x7F, w >> 7 & 1, w >> 8 & 3, w >> 10
        u = [0, 1, 2 | m, 4 | m][bl] * 10 ** e
        return -u if sg else u
    rng = np.random.default_rng(seed)
    c = rng.integers(-1, 2, n).astype(np.int64)
    ctx = c + 1
    sym = (rng.integers(0, S, n) // (ctx + 1) + ctx * (S // 3)) % S  # a distribution per context
    x = np.array([val(cls[s]) for s in sym], np.int64)
    K = capi.C.AURA_KIND_INT64
    sch = capi.schema([dict(name="c", kind=K, op=capi.C.AURA_OP_RAW), dict(name="x", kind=K, op=capi.C.AURA_OP_RAW, cm=4, cs=0)])
    rc, data, _ = capi.write(sch, [(n, 0, None, [(c, None, False), (x, None, False)])])
    assert rc == 0, rc
    cf = capi.parse(data, 0)
    body = cf["blocks"][0]["bytes"]
    _, q = capi.uv(body, 0)
    ln0, q = capi.uv(body, q)
    q1 = q + ln0
    ln1, ls = capi.uv(body, q1)
    lane = bytes([5, 0x08]) + capi.enc_uv(1) + capi.enc_uv(0) + capi.enc_uv(S)
    lane += b"".join(w.to_bytes(2, "little") for w in cls)
    lane += bytes([CODER_IL32]) + _il32_stream(sym, ctx, 3, S, tl) + capi.enc_uv(0)
    cf["blocks"][0]["bytes"] = bytearray(bytes(body[:q1]) + capi.enc_uv(len(lane)) + lane + bytes(body[ls + ln1:]))
    return capi.build(cf), x


@pytest.mark.parametrize("tl", [9, 10, 11])
def test_wide_streams_at_every_table_log_that_holds_them(tl):
    data, x = _synthetic(tl)
    rc, got = _read(data, len(x), 1)
    assert rc == 0, rc
    assert np.array_equal(got, x)


def test_a_valid_wide_stream_at_table_log_12_is_refused():
    """The stream itself is well formed (frequencies sum to 2^12, states and words consistent, nothing left
    over), but 300 symbols do not fit the 8 symbol bits a table log of 12 leaves: refused, never decoded with a
    cut symbol"""
    data, x = _synthetic(12)
    rc, got = _read(data, len(x), 1)
    assert rc != 0, "decoded" + ("" if got is None or not np.array_equal(got, x) else " (and correct)")
