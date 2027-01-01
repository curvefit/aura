"""Regression, trap, and adversarial-cliff tests for core decode optimizations (Slice A).

Covers:
- CODER_STATIC zero-frequency adversarial cliff (O(N * S) -> O(N)) and all 3 n-dispatch tiers (n < 64, 64..4095, >= 4096)
- Narrow-int validation on BOTH early-emitted nullable OP_RAW col_direct and bottom-emitted paths (+ all-null L_CONST)
- DEC_F_NO_CONST_FILL / out_has_spec edge cases across column_null_lane, OP_RAW, OP_DIFF, OP_GRID, OP_FLIP, OP_PRODUCT,
  OMIT_WHEN_ZERO, L_RLE, and L_BYTES16 mode-1 exact-tail decoding
- AURA_CTX_PRICE_PATH5 >= 16-row flat runs (Hillis-Steele boundary), DT6 wrapping boundaries, DT_FLIP4, FLOAT_EXPR
  scales 1..18 / |v| > 2^51 / DECIMAL scale > 18, and KEY_STEP/KEY_STATE direct-span SoA fresh-same transitions
"""
from __future__ import annotations

import decimal
import time
import numpy as np
import pyarrow as pa
import pytest

import aura
import capi

AURA_T_INT8, AURA_T_INT16, AURA_T_INT32 = 2, 3, 4
AURA_T_UINT8, AURA_T_UINT16, AURA_T_UINT32 = 6, 7, 8


def _static_stream(sym: np.ndarray, F: list[int]) -> bytes:
    """Valid CODER_STATIC stream (SPEC 6.5, STATIC_L=15, STATIC_TOT=32768)."""
    S = len(F)
    assert sum(F) == 32768
    C = [0] * (S + 1)
    for s in range(S):
        C[s + 1] = C[s] + F[s]
    nz = [(s, f) for s, f in enumerate(F) if f > 0]
    out = bytearray()
    if len(nz) * 2 + 1 < S:
        out.append(2)
        out += capi.enc_uv(len(nz))
        prev = -1
        for s, f in nz:
            out += capi.enc_uv(s - prev - 1)
            out += capi.enc_uv(f)
            prev = s
    else:
        out.append(1)
        for f in F:
            out += capi.enc_uv(f)
    x = 1 << 23
    bs = bytearray()
    for s in reversed(sym.tolist()):
        f, st = F[s], C[s]
        xmax = ((1 << (23 - 15)) << 8) * f
        while x >= xmax:
            bs.append(x & 0xFF)
            x >>= 8
        x = ((x // f) << 15) + (x % f) + st
    bs.reverse()
    payload = x.to_bytes(4, "little") + bytes(bs)
    out += capi.enc_uv(len(payload))
    out += payload
    return bytes(out)


def _make_static_file(sym: np.ndarray, F: list[int], S: int) -> tuple[bytes, np.ndarray]:
    """1-column RAW INT64 .aura file with L_CDE (K<=256 + E<=512 zero-bit escape classes) + CODER_STATIC."""
    K = min(S, 256)
    E = S - K
    esc_cls = [
        bl | (sg << 7) | (m << 8) | (e << 10)
        for e in range(19) for bl in range(4) for sg in range(2)
        for m in (range(4) if bl == 3 else (range(2) if bl == 2 else range(1)))
    ]
    while len(esc_cls) < E:
        esc_cls.extend(esc_cls[: E - len(esc_cls)])
    esc_cls = esc_cls[:E]

    def _esc_val(w: int) -> int:
        bl, sg, m, e = w & 0x7F, (w >> 7) & 1, (w >> 8) & 3, (w >> 10) & 0x1F
        u = [0, 1, 2 | m, 4 | m][bl] * (10 ** e)
        return -u if sg else u

    lut = np.array(list(range(K)) + [_esc_val(w) for w in esc_cls], dtype=np.int64)
    want = lut[sym]
    n = len(sym)
    sch = capi.schema([dict(name="x", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_RAW)], block_target=max(n, 64))
    rc, data, _ = capi.write(sch, [(n, 0, None, [(np.zeros(n, np.int64), None, False)])])
    assert rc == 0, rc
    cf = capi.parse(data, 0)
    lane = bytearray([5, 0]) + capi.enc_uv(1) + capi.enc_uv(K)
    for k in range(K):
        lane += capi.enc_uv(k << 1)
    lane += capi.enc_uv(E)
    for w in esc_cls:
        lane += int(w).to_bytes(2, "little")
    lane.append(2)  # CODER_STATIC
    lane += _static_stream(sym, F)
    lane += capi.enc_uv(0)
    cf["blocks"][0]["bytes"] = bytearray(capi.enc_uv(n) + capi.enc_uv(len(lane)) + bytes(lane))
    return capi.build(cf), want


def _read_col0(data: bytes, n: int) -> tuple[int, np.ndarray | None, np.ndarray | None]:
    f = capi.File(data)
    assert f.rc == 0, f.rc
    try:
        rc, res = f.read({0: (np.int64, n, False)})
    finally:
        f.close()
    if rc != 0:
        return rc, None, None
    return rc, res[0][0][:n], res[0][1][:n]


@pytest.mark.parametrize("n", [1, 31, 63, 64, 512, 4095, 4096, 16384])
def test_rans_static_all_n_tiers_exact_and_corrupt_rejected(n: int) -> None:
    rng = np.random.default_rng(100 + n)
    S = 512
    w = np.exp(-np.arange(S) / 70.0)
    p = w / w.sum()
    F = np.maximum(1, (p * 32768).astype(np.int64))
    F[0] += 32768 - int(F.sum())
    sym = rng.choice(S, n, p=p).astype(np.uint16)
    data, want = _make_static_file(sym, F.tolist(), S)
    rc, got, _ = _read_col0(data, n)
    assert rc == 0 and np.array_equal(got, want)

    # Flipping last byte of payload (corrupt final state / stream) must fail in every n tier
    cf = capi.parse(data, 0)
    blk = cf["blocks"][0]["bytes"]
    blk[-2] ^= 0x55  # before trailing raw_len=0 byte
    rc_bad, _, _ = _read_col0(capi.build(cf), n)
    assert rc_bad != 0


def test_rans_static_zero_freq_adversarial_cliff_fast_and_exact() -> None:
    """S=768 with F[0]=1, F[1..765]=0, F[766]=31, F[767]=32736: every sym=766 used to walk 766 zero entries."""
    F = [0] * 768
    F[0] = 1
    F[766] = 31
    F[767] = 32736
    n = 65536
    sym = np.full(n, 766, dtype=np.uint16)
    data, want = _make_static_file(sym, F, 768)
    t0 = time.perf_counter()
    rc, got, _ = _read_col0(data, n)
    dt = time.perf_counter() - t0
    assert rc == 0 and np.array_equal(got, want)
    assert dt < 0.5, f"zero-freq cliff took {dt:.3f}s (expected << 0.5s)"


@pytest.mark.parametrize("ltype,ok_val,bad_val", [
    (AURA_T_UINT8, 200, 300),
    (AURA_T_INT8, -128, -129),
    (AURA_T_INT16, 32767, 32768),
    (AURA_T_UINT16, 65535, 70000),
    (AURA_T_INT32, -2147483648, -2147483649),
    (AURA_T_UINT32, 4294967295, 4294967296),
])
@pytest.mark.parametrize("early_emit", [True, False])
def test_narrow_int_corrupt_rejected_on_early_and_bottom_emit(
    ltype: int, ok_val: int, bad_val: int, early_emit: bool
) -> None:
    """Early-emit nullable OP_RAW col_direct (col_emitted[i]=1 at :725-728) AND bottom-emit paths must reject OOR."""
    n = 128
    vals_ok = np.full(n, ok_val, dtype=np.int64)
    vals_bad = vals_ok.copy()
    vals_bad[73] = bad_val
    # early_emit=True: nullable OP_RAW with >=1 null (not all-null), single column (column_needed_later=0)
    # early_emit=False: OP_STEP (bottom-emitted) or nullable OP_RAW with no nulls (bottom-emitted)
    nl = np.zeros(n, np.uint8)
    if early_emit:
        nl[10] = 1
    op = capi.C.AURA_OP_RAW if early_emit else capi.C.AURA_OP_STEP
    flags = capi.C.AURA_COL_NULLABLE if early_emit else 0

    sch_i64 = capi.schema([dict(name="u", kind=capi.C.AURA_KIND_INT64, op=op, flags=flags)], block_target=n)
    rc, d_bad, _ = capi.write(sch_i64, [(n, 0, None, [(vals_bad, nl if early_emit else None, False)])])
    assert rc == 0, rc

    sch_narrow = capi.schema([dict(name="u", kind=capi.C.AURA_KIND_INT64, op=op, flags=flags, lt=ltype)], block_target=n)
    rc, d_ok, _ = capi.write(sch_narrow, [(n, 0, None, [(vals_ok, nl if early_emit else None, False)])])
    assert rc == 0, rc

    # Valid file reads back cleanly
    rc1, got, got_nl = _read_col0(d_ok, n)
    assert rc1 == 0
    if early_emit:
        assert got_nl[10] == 1 and got[73] == ok_val
    else:
        assert np.array_equal(got, vals_ok)

    # Splicing out-of-range block payload into narrow schema must fail with AURA_ERR_CORRUPT (-4)
    cf_n = capi.parse(d_ok, 0)
    cf_b = capi.parse(d_bad, 0)
    cf_n["blocks"][0]["bytes"] = cf_b["blocks"][0]["bytes"]
    rc2, _, _ = _read_col0(capi.build(cf_n), n)
    assert rc2 == -4, f"expected AURA_ERR_CORRUPT (-4), got {rc2}"


def test_narrow_int_all_null_early_emit_passes() -> None:
    """All-null L_CONST (is_const==2) on narrow UINT8/INT8 writes 0 under nulls and passes validation."""
    n = 256
    for ltype in (AURA_T_UINT8, AURA_T_INT8):
        sch = capi.schema([dict(name="u", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_RAW,
                                flags=capi.C.AURA_COL_NULLABLE, lt=ltype)], block_target=n)
        rc, data, _ = capi.write(sch, [(n, 0, None, [(np.zeros(n, np.int64), np.ones(n, np.uint8), False)])])
        assert rc == 0, rc
        rc_r, _, got_nl = _read_col0(data, n)
        assert rc_r == 0 and np.all(got_nl == 1)


def test_lconst_no_fill_and_out_has_spec_edge_cases() -> None:
    """Exercises DEC_F_NO_CONST_FILL non-zero constants (OP_GRID d2!=0, OP_FLIP alternating, OP_DIFF const/all-null,
    OP_PRODUCT const!=0, column_null_lane L_CONST(0/1), and BYTES16 mode-1 exact-tail lengths)."""
    n = 512
    z = np.zeros(n, np.uint8)
    ones = np.ones(n, np.uint8)
    base = np.arange(n, dtype=np.int64) * 3 + 10
    grid_d2 = np.array([100 + k * 5 + (k * (k - 1) // 2) * 3 for k in range(n)], dtype=np.int64)  # d2 == 3 const!
    flip_alt = (np.arange(n) & 1).astype(np.uint8)  # OP_FLIP with L_CONST(1)!
    flip_const = np.ones(n, np.uint8)               # OP_FLIP with L_CONST(0)
    diff_c0 = base.copy()                           # OP_DIFF L_CONST(0)
    diff_c7 = base + 7                              # OP_DIFF L_CONST(7)
    diff_allnull = np.zeros(n, np.int64)            # OP_DIFF all-null L_CONST(sp0=1)
    diff_mixed_nl = (np.arange(n) % 17 == 0).astype(np.uint8)
    diff_mixed = base + np.where(diff_mixed_nl, 0, 4)
    prod_a = np.arange(1, n + 1, dtype=np.int64)
    prod_b = np.full(n, 11, dtype=np.int64)
    prod_c5 = prod_a * prod_b + 5                   # OP_PRODUCT L_CONST(5)

    cols = [
        dict(name="base", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_STEP, flags=capi.C.AURA_COL_NULLABLE),
        dict(name="grid_d2", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_GRID, flags=capi.C.AURA_COL_NULLABLE),
        dict(name="grid_allnull", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_GRID, flags=capi.C.AURA_COL_NULLABLE),
        dict(name="flip_alt", kind=capi.C.AURA_KIND_BOOL, op=capi.C.AURA_OP_FLIP, flags=capi.C.AURA_COL_NULLABLE),
        dict(name="flip_const", kind=capi.C.AURA_KIND_BOOL, op=capi.C.AURA_OP_FLIP, flags=capi.C.AURA_COL_NULLABLE),
        dict(name="diff_c0", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_DIFF, ra=0, flags=capi.C.AURA_COL_NULLABLE),
        dict(name="diff_c7", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_DIFF, ra=0, flags=capi.C.AURA_COL_NULLABLE),
        dict(name="diff_allnull", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_DIFF, ra=0, flags=capi.C.AURA_COL_NULLABLE),
        dict(name="diff_mixed", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_DIFF, ra=0, flags=capi.C.AURA_COL_NULLABLE),
        dict(name="pa", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_RAW),
        dict(name="pb", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_RAW),
        dict(name="prod_c5", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_PRODUCT, ra=9, rb=10, flags=capi.C.AURA_COL_NULLABLE),
    ]
    bats = [
        (base, z, False), (grid_d2, z, False), (np.zeros(n, np.int64), ones, False),
        (flip_alt, z, False), (flip_const, z, False),
        (diff_c0, z, False), (diff_c7, z, False), (diff_allnull, ones, False), (diff_mixed, diff_mixed_nl, False),
        (prod_a, None, False), (prod_b, None, False), (prod_c5, z, False),
    ]
    sch = capi.schema(cols, block_target=n)
    rc, data, _ = capi.write(sch, [(n, 0, None, bats)])
    assert rc == 0, rc
    f = capi.File(data)
    assert f.rc == 0
    specs = {i: (np.uint8 if cols[i]["kind"] == capi.C.AURA_KIND_BOOL else np.int64, n, False) for i in range(len(cols))}
    rc_r, res = f.read(specs)
    f.close()
    assert rc_r == 0
    for i, (want_v, want_nl, _) in enumerate(bats):
        got_v, got_nl = res[i][0][:n], res[i][1][:n]
        exp_nl = want_nl if want_nl is not None else z
        assert np.array_equal(got_nl, exp_nl), cols[i]["name"]
        valid = exp_nl == 0
        assert np.array_equal(got_v[valid], want_v[valid]), cols[i]["name"]

    # BYTES16 mode-1 across exact-tail boundary lengths (n=1..1000) with partial and full free_b
    rng = np.random.default_rng(77)
    for nb_rows in (1, 2, 3, 7, 16, 17, 129, 1000):
        arr = np.zeros((nb_rows, 16), dtype=np.uint8)
        arr[:, 0:4] = [0xAA, 0xBB, 0xCC, 0xDD]
        arr[:, 4:10] = rng.integers(0, 256, (nb_rows, 6), dtype=np.uint8)
        arr[:, 10:16] = [0x11, 0x22, 0x33, 0x44, 0x55, 0x66]
        tbl = pa.table({"id": pa.FixedSizeBinaryArray.from_buffers(pa.binary(16), nb_rows, [None, pa.py_buffer(arr.tobytes())])})
        back = aura.read(aura.write_bytes(tbl), as_arrow=True)
        assert back["id"].combine_chunks().equals(tbl["id"].combine_chunks())


def test_price_path5_flat_runs_dt6_boundaries_fexpr_and_key_soa() -> None:
    """Tests PRICE_PATH5 >=16-row flat runs, DT6 wrapping boundaries, FLOAT_EXPR scales/chunks, and KEY_STATE fresh-same."""
    n = 1024
    # Construct px with initial 25 flat rows (last=4 >16), up + 20 flat rows, down + 35 flat rows, rapid toggles
    px = np.zeros(n, dtype=np.int64)
    px[:25] = 100
    px[25:46] = 101     # up at 25, then 20 flat rows
    px[46:82] = 99      # down at 46, then 35 flat rows
    px[82:120] = 99 + (np.arange(38) % 3) - 1
    rng = np.random.default_rng(31)
    px[120:] = 100 + np.cumsum(rng.choice([-1, 0, 1], n - 120, p=[0.1, 0.8, 0.1]))

    # DT6 boundary values including negative & wrapping deltas
    ts_deltas = np.array([0, 1, 2, 3, 4, 15, 16, 127, 128, -1, -128, (1 << 62)], dtype=np.int64)
    ts = np.cumsum(np.resize(ts_deltas, n), dtype=np.int64)
    side = (np.arange(n) % 5 < 2).astype(np.int64)
    vals = rng.integers(-50, 50, n, dtype=np.int64)

    # Test seeded=0 (OP_RAW), seeded=1 (OP_STEP), seeded=2 (OP_GRID) on PRICE_PATH5, DT6, DT_FLIP4
    sch = capi.schema([
        dict(name="px", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_RAW),
        dict(name="ts", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_RAW),
        dict(name="sd", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_RAW),
        dict(name="p0", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_RAW, cm=capi.C.AURA_CTX_PRICE_PATH5, cs=0),
        dict(name="p1", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_STEP, cm=capi.C.AURA_CTX_PRICE_PATH5, cs=0),
        dict(name="p2", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_GRID, cm=capi.C.AURA_CTX_PRICE_PATH5, cs=0),
        dict(name="d0", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_RAW, cm=capi.C.AURA_CTX_DT6, cs=1),
        dict(name="d1", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_STEP, cm=capi.C.AURA_CTX_DT6, cs=1),
        dict(name="f0", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_RAW, cm=capi.C.AURA_CTX_DT_FLIP4, cs=1, ra=2),
        dict(name="f1", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_STEP, cm=capi.C.AURA_CTX_DT_FLIP4, cs=1, ra=2),
    ], block_target=n)
    bats = [(px, None, False), (ts, None, False), (side, None, False)] + [(vals, None, False)] * 7
    rc, data, _ = capi.write(sch, [(n, 0, None, bats)])
    assert rc == 0, rc
    f = capi.File(data)
    rc_r, res = f.read({i: (np.int64, n, False) for i in range(10)})
    f.close()
    assert rc_r == 0
    for i in range(3, 10):
        assert np.array_equal(res[i][0][:n], vals)

    # KEY_STATE direct-span SoA fresh-same trap: row 0 = 42, row 1 (new key!) = 42 (v == prev_x on fresh key!)
    keys = np.array([10, 20, 20, 10, 30, 30, 20, 40, 10, 40] * 100, dtype=np.int64)
    kvals = np.array([42, 42, 0, 42, 0, 42, 42, 42, 99, 42] * 100, dtype=np.int64)
    sch_k = capi.schema([
        dict(name="k", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_RAW),
        dict(name="ks", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_KEY_STEP, ra=0),
        dict(name="kt", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_KEY_STATE, ra=0),
    ], block_target=len(keys))
    rc, kd, _ = capi.write(sch_k, [(len(keys), 0, None, [(keys, None, False), (kvals, None, False), (kvals, None, False)])])
    assert rc == 0
    fk = capi.File(kd)
    rc_k, res_k = fk.read({1: (np.int64, len(keys), False), 2: (np.int64, len(keys), False)})
    fk.close()
    assert rc_k == 0 and np.array_equal(res_k[1][0][: len(keys)], kvals) and np.array_equal(res_k[2][0][: len(keys)], kvals)

    # FLOAT_EXPR with chunk boundary (>256 rows), decimal scale <=18 (no exceptions), and |v| > 2^51 fallback
    a_f = np.round(100.0 + np.cumsum(rng.integers(-5, 6, 700)) * 0.01, 2)
    a_f[300] = 3e13          # tk = 3e15 in (2^51, 2^53] -> stays in tick lane (no exception!), hits |v| > 2^51 fallback
    a_f[301] = -3e13         # negative |tk| > 2^51 in odd NEON lane
    a_f[303] = 2.5e13 + 0.01 # single lane > 2^51 paired with small even lane
    b_f = np.round(10.0 + rng.integers(1, 500, 700) * 0.01, 2)
    ret_f = np.empty(700, np.float64)
    ret_f[0] = 0.0
    ret_f[1:] = (a_f[1:] - a_f[:-1]) / a_f[:-1]
    prod_f = a_f * b_f + rng.normal(0, 1e-6, 700)  # non-decimal so prod genuinely plans as float_expr
    tbl_f = pa.table({"a": a_f, "b": b_f, "prod": prod_f, "ret": ret_f})
    raw_f = aura.write_bytes(tbl_f)
    info_f = {c["name"]: c for c in aura.info(raw_f)["columns"]}
    assert info_f["a"]["decimals"] == 2 and info_f["a"]["exceptions"] is False, info_f["a"]
    assert info_f["b"]["decimals"] == 2 and info_f["b"]["exceptions"] is False, info_f["b"]
    assert info_f["prod"]["predictor"] == "float_expr", info_f["prod"]
    assert info_f["ret"]["predictor"] == "float_expr", info_f["ret"]
    back_f = aura.read(raw_f, as_arrow=True)
    for col in ("a", "b", "prod", "ret"):
        g = back_f[col].to_numpy()
        w = tbl_f[col].to_numpy()
        assert np.array_equal(g.view("u8"), w.view("u8")), col


def _dec_uv(buf: bytes, pos: int) -> tuple[int, int]:
    v = s = 0
    while True:
        b = buf[pos]
        pos += 1
        v |= (b & 0x7F) << s
        if not (b & 0x80):
            return v, pos
        s += 7


def _lane_const(val: int) -> bytes:
    body = bytes([1, 0]) + capi.enc_uv(capi.zz(val))
    return capi.enc_uv(len(body)) + body


def _lane_sparse_1(default: int, excs: list[tuple[int, int]]) -> bytes:
    body = bytearray([2, 1]) + bytearray(capi.enc_uv(capi.zz(default))) + bytearray(capi.enc_uv(len(excs)))
    prev = -1
    for idx, val in excs:
        body += capi.enc_uv(idx - prev - 1) + capi.enc_uv(capi.zz(val))
        prev = idx
    return capi.enc_uv(len(body)) + bytes(body)


def test_omit_when_zero_all_branches() -> None:
    """Exercise AURA_COL_OMIT_WHEN_ZERO across all-zero cond (act=0), mixed cond with nulls/DIFF/SHIFT_M1, and dense cond."""
    n = 128
    # Block 0: all-zero cond (act == 0 -> L_EMPTY)
    c0 = np.zeros(n, np.int64)
    v0 = np.zeros(n, np.int64)
    nl0 = np.zeros(n, np.uint8)

    # Block 1: mixed cond (even rows active, odd omitted), with some nulls on active rows
    c1 = np.where((np.arange(n) & 1) == 0, 100 + np.arange(n, dtype=np.int64), 0)
    nl1 = np.zeros(n, np.uint8)
    nl1[0] = 1
    nl1[12] = 1
    nl1[64] = 1
    raw1 = np.where(c1 != 0, 500 + np.arange(n, dtype=np.int64) * 3, 0)
    raw1[nl1 != 0] = 0
    diff1 = np.where(c1 != 0, c1 + 7, 0)
    diff1[nl1 != 0] = 0
    shift1 = np.where(c1 != 0, 1 + (np.arange(n, dtype=np.int64) % 10), 0)

    # Block 2: all-nonzero cond (omit_dense, zero nulls -> has_spec=0)
    c2 = np.arange(1, n + 1, dtype=np.int64)
    raw2 = c2 * 5
    diff2 = c2 - 3
    shift2 = c2 + 1
    nl2 = np.zeros(n, np.uint8)

    sch = capi.schema([
        dict(name="cond", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_RAW),
        dict(name="omit_raw", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_RAW,
             flags=capi.C.AURA_COL_OMIT_WHEN_ZERO | capi.C.AURA_COL_NULLABLE, cond=0),
        dict(name="omit_diff", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_DIFF, ra=0,
             flags=capi.C.AURA_COL_OMIT_WHEN_ZERO | capi.C.AURA_COL_NULLABLE, cond=0),
        dict(name="omit_shift", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_RAW,
             flags=capi.C.AURA_COL_OMIT_WHEN_ZERO | capi.C.AURA_COL_SHIFT_M1, cond=0),
    ], block_target=n)
    batches = [
        (n, 0, None, [(c0, None, False), (v0, nl0, False), (v0, nl0, False), (v0, None, False)]),
        (n, 0, None, [(c1, None, False), (raw1, nl1, False), (diff1, nl1, False), (shift1, None, False)]),
        (n, 0, None, [(c2, None, False), (raw2, nl2, False), (diff2, nl2, False), (shift2, None, False)]),
    ]
    rc, data, _ = capi.write(sch, batches)
    assert rc == 0, rc

    tot = 3 * n
    f = capi.File(data)
    assert f.rc == 0
    rc_r, res = f.read({i: (np.int64, tot, False) for i in range(4)})
    f.close()
    assert rc_r == 0

    want_c = np.concatenate([c0, c1, c2])
    want_raw = np.concatenate([v0, raw1, raw2])
    want_diff = np.concatenate([v0, diff1, diff2])
    want_shift = np.concatenate([v0, shift1, shift2])
    want_nl = np.concatenate([nl0, nl1, nl2])
    assert np.array_equal(res[0][0][:tot], want_c)
    assert np.array_equal(res[1][1][:tot], want_nl)
    assert np.array_equal(res[2][1][:tot], want_nl)
    valid = want_nl == 0
    assert np.array_equal(res[1][0][:tot][valid], want_raw[valid])
    assert np.array_equal(res[2][0][:tot][valid], want_diff[valid])
    assert np.array_equal(res[3][0][:tot], want_shift)


def test_l_rle_decode_and_corrupt_rejected() -> None:
    """Exercise L_RLE lane decode (with specials / out_has_spec=1 and without specials) and reject corrupt run sum."""
    vals = np.repeat(np.array([10, 20, 30, 40, 50, 60, 70, 80], dtype=np.int64), 64)
    n = len(vals)
    nl = np.zeros(n, np.uint8)
    nl[128:192] = 1  # whole run of nulls -> L_RLE with specials (out_has_spec=1)!
    sch = capi.schema([
        dict(name="x_null", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_RAW, flags=capi.C.AURA_COL_NULLABLE),
        dict(name="x_clean", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_RAW),
    ], block_target=n)
    rc, data, _ = capi.write(sch, [(n, 0, None, [(vals, nl, False), (vals, None, False)])])
    assert rc == 0, rc

    # Confirm the encoder actually emitted L_RLE (mode == 6) for BOTH lanes!
    cf = capi.parse(data, 0)
    blk = bytes(cf["blocks"][0]["bytes"])
    n_b, pos = _dec_uv(blk, 0)
    assert n_b == n
    l0_len, pos0 = _dec_uv(blk, pos)
    assert blk[pos0] == 6, f"expected L_RLE (6) for x_null, got {blk[pos0]}"
    l1_len, pos1 = _dec_uv(blk, pos0 + l0_len)
    assert blk[pos1] == 6, f"expected L_RLE (6) for x_clean, got {blk[pos1]}"

    f = capi.File(data)
    rc_r, res = f.read({0: (np.int64, n, False), 1: (np.int64, n, False)})
    f.close()
    assert rc_r == 0
    assert np.array_equal(res[0][1][:n], nl)
    assert np.array_equal(res[0][0][:n][nl == 0], vals[nl == 0])
    assert np.array_equal(res[1][0][:n], vals)

    # Craft a corrupt L_RLE lane whose run lengths sum to n + 5 (!= n) -> MUST fail with AURA_ERR_CORRUPT (-4)
    sch1 = capi.schema([dict(name="x", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_RAW)], block_target=n)
    rc1, d1, _ = capi.write(sch1, [(n, 0, None, [(vals, None, False)])])
    assert rc1 == 0
    cf1 = capi.parse(d1, 0)
    bad_rle = bytes([6]) + capi.enc_uv(2) + _lane_const(7) + _lane_const(n // 2 + 5)
    cf1["blocks"][0]["bytes"] = bytearray(capi.enc_uv(n) + capi.enc_uv(len(bad_rle)) + bad_rle)
    rc_bad, _, _ = _read_col0(capi.build(cf1), n)
    assert rc_bad == -4, f"expected AURA_ERR_CORRUPT (-4), got {rc_bad}"


def test_fexpr_decimal_scale_gt_18() -> None:
    """Exercise fexpr_values scale >= 19 && scale <= 76 branch using a DECIMAL(38, 22) reference column."""
    rng = np.random.default_rng(77)
    n = 512
    ticks = rng.integers(10_000, 10_000_000, size=n, dtype=np.int64)
    dec_vals = [decimal.Decimal(int(t)) * decimal.Decimal("1e-22") for t in ticks]
    a_dec = pa.array(dec_vals, type=pa.decimal128(38, 22))
    a_flt = np.array([float(v) for v in dec_vals], dtype=np.float64)
    b_flt = rng.uniform(1e-17, 5e-15, size=n)
    y_mul = a_flt * b_flt
    tbl = pa.table({"a_dec": a_dec, "b": b_flt, "y_mul": y_mul})
    raw = aura.write_bytes(tbl)
    info = {c["name"]: c for c in aura.info(raw)["columns"]}
    assert info["a_dec"]["decimals"] == 22, info["a_dec"]
    assert info["y_mul"]["predictor"] == "float_expr", info["y_mul"]
    assert "a_dec" in info["y_mul"]["refers_to"], info["y_mul"]

    back = aura.read(raw, as_arrow=True)
    assert back["a_dec"].combine_chunks().equals(tbl["a_dec"].combine_chunks())
    assert np.array_equal(back["y_mul"].to_numpy().view("u8"), y_mul.view("u8"))


def test_column_null_lane_mixed_and_corrupt_gt1_rejected() -> None:
    """Exercise column_null_lane mixed nulls AND reject corrupt null values > 1 on BOTH L_CONST and non-const paths."""
    n = 256
    vals = np.arange(n, dtype=np.int64) * 5 + 10
    nl_mix = ((np.arange(n) % 13) == 0).astype(np.uint8)
    sch = capi.schema([
        dict(name="s", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_STEP, flags=capi.C.AURA_COL_NULLABLE),
    ], block_target=n)
    rc, data, _ = capi.write(sch, [(n, 0, None, [(vals, nl_mix, False)])])
    assert rc == 0, rc
    rc_r, got_v, got_nl = _read_col0(data, n)
    assert rc_r == 0
    assert np.array_equal(got_nl, nl_mix)
    assert np.array_equal(got_v[nl_mix == 0], vals[nl_mix == 0])

    # Extract valid value lane (lane 1 after null lane 0) so we can splice corrupt null lanes in front of it.
    cf = capi.parse(data, 0)
    blk = bytes(cf["blocks"][0]["bytes"])
    n_b, pos = _dec_uv(blk, 0)
    assert n_b == n
    nl_len, pos_nl = _dec_uv(blk, pos)
    val_tail = blk[pos_nl + nl_len:]

    # (a) Corrupt L_CONST(2) null lane -> hits block_decode.c null_const > 1 check
    cf_c = capi.parse(data, 0)
    cf_c["blocks"][0]["bytes"] = bytearray(capi.enc_uv(n) + _lane_const(2) + val_tail)
    rc_c, _, _ = _read_col0(capi.build(cf_c), n)
    assert rc_c == -4, f"expected AURA_ERR_CORRUPT (-4) for L_CONST(2) null lane, got {rc_c}"

    # (b) Corrupt non-const L_SPARSE null lane with value 2 at row 17 -> hits bad >> 1 loop check
    cf_s = capi.parse(data, 0)
    cf_s["blocks"][0]["bytes"] = bytearray(capi.enc_uv(n) + _lane_sparse_1(0, [(17, 2)]) + val_tail)
    rc_s, _, _ = _read_col0(capi.build(cf_s), n)
    assert rc_s == -4, f"expected AURA_ERR_CORRUPT (-4) for non-const null value 2, got {rc_s}"


def test_nullable_bytes16_null_const_and_mixed() -> None:
    """Exercise nullable L_BYTES16 across all-null (null_const=1), all-non-null (hn=0 and explicit hn=1 L_CONST(0)),
    mixed nulls, and corrupt hn > 1 rejection."""
    rng = np.random.default_rng(88)
    n = 64
    raw16 = rng.integers(0, 256, (n, 16), dtype=np.uint8)
    items_full = [bytes(raw16[i]) for i in range(n)]
    items_allnull = [None] * n
    items_mixed = [None if (i % 7 == 0) else bytes(raw16[i]) for i in range(n)]

    # Multi-block file: block 0 = full, block 1 = all-null (hits null_const && res_buf[0]==1!), block 2 = mixed
    all_items = items_full + items_allnull + items_mixed
    tbl = pa.table({"id": pa.array(all_items, type=pa.binary(16))})
    data = aura.write_bytes(tbl, block_size=n)
    back = aura.read(data, as_arrow=True)
    assert back["id"].combine_chunks().equals(tbl["id"].combine_chunks())

    # Single-block explicit hn=1 + L_CONST(0) null lane (hits null_const && res_buf[0]==0 in block_decode.c!)
    sch = capi.schema([
        dict(name="id", kind=capi.C.AURA_KIND_BYTES16, op=capi.C.AURA_OP_RAW, flags=capi.C.AURA_COL_NULLABLE),
    ], block_target=n)
    rc, d_mix, _ = capi.write(sch, [(n, 0, None, [(raw16.reshape(-1), np.zeros(n, np.uint8), False)])])
    assert rc == 0, rc
    cf = capi.parse(d_mix, 0)
    blk = bytes(cf["blocks"][0]["bytes"])
    n_b, pos = _dec_uv(blk, 0)
    assert n_b == n
    blen, pos_sub = _dec_uv(blk, pos)
    sub = blk[pos_sub:pos_sub + blen]
    assert sub[0] == 0  # encoder writes hn=0 when zero nulls
    b16_payload = sub[1:]
    # Splice hn=1 + L_CONST(0) before b16_payload -> must decode identically with 0 nulls!
    sub_c0 = bytes([1]) + _lane_const(0) + b16_payload
    cf["blocks"][0]["bytes"] = bytearray(capi.enc_uv(n) + capi.enc_uv(len(sub_c0)) + sub_c0)
    f = capi.File(capi.build(cf))
    assert f.rc == 0
    rc_c0, res_c0 = f.read({0: ("b16", n, False)})
    f.close()
    assert rc_c0 == 0
    assert np.all(res_c0[0][1][:n] == 0)
    assert np.array_equal(res_c0[0][0][:n * 16], raw16.reshape(-1))

    # Corrupt hn=2 -> must fail with AURA_ERR_CORRUPT (-4)
    sub_bad = bytes([2]) + b16_payload
    cf["blocks"][0]["bytes"] = bytearray(capi.enc_uv(n) + capi.enc_uv(len(sub_bad)) + sub_bad)
    fb = capi.File(capi.build(cf))
    assert fb.rc == 0
    rc_bad, _ = fb.read({0: ("b16", n, False)})
    fb.close()
    assert rc_bad == -4, f"expected AURA_ERR_CORRUPT (-4) for bytes16 hn=2, got {rc_bad}"
