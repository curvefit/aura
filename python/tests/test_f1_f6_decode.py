"""Targeted regression, boundary, hostile-input, and cross-ISA parity tests for F1 and F6 decode optimizations."""

from __future__ import annotations

import ctypes
import os
import pickle
import struct
import subprocess
import sys
from pathlib import Path

import numpy as np
import pyarrow as pa
import pytest

import aura
import capi


def _rewrite_header(data: bytes, fn) -> bytes:
    info = aura.info(data)
    c = capi.parse(data, 2 if info["order_book"] else 0)
    ncols = int.from_bytes(data[6:8], "little")
    ts_at, cols = capi.header_columns(c["header"], ncols)
    fn(c["header"], ts_at, cols)
    return capi.build(c)


def _variants() -> list[str]:
    lib = aura._core.load_lib()
    lib.aura_isa_list.restype = ctypes.c_char_p
    return lib.aura_isa_list().decode().split(",")


def _run_isa_reader(isa: str, paths: list[Path], modes: list[dict]) -> list[bytes]:
    code = """
import os, pickle, sys
from pathlib import Path
import aura
paths = [Path(p) for p in pickle.loads(bytes.fromhex(sys.argv[1]))]
modes = pickle.loads(bytes.fromhex(sys.argv[2]))
out = []
for p, kw in zip(paths, modes):
    try:
        res = aura.read(p, **kw)
        if hasattr(res, "schema"):  # pyarrow.Table
            sig = []
            for name in res.schema.names:
                col = res[name].combine_chunks()
                bufs = [bytes(b) if b is not None else None for b in col.buffers()]
                sig.append((name, str(col.type), len(col), col.null_count, bufs))
            out.append(("ok_pa", sig))
        else:
            sig = []
            for k, v in res.items():
                if hasattr(v, "mask") and hasattr(v, "data"):
                    d = v.data
                    db = d.view(f"u{d.dtype.itemsize}").tobytes() if d.dtype.kind == "f" else (d.tolist() if d.dtype == object else d.tobytes())
                    sig.append((k, f"ma:{d.dtype}", db, v.mask.tobytes()))
                elif hasattr(v, "dtype") and v.dtype == object:
                    sig.append((k, "object", v.tolist()))
                elif hasattr(v, "view") and v.dtype.kind == "f":
                    sig.append((k, str(v.dtype), v.view(f"u{v.dtype.itemsize}").tobytes()))
                elif hasattr(v, "tobytes"):
                    sig.append((k, str(v.dtype), v.tobytes()))
                else:
                    sig.append((k, type(v).__name__, repr(v)))
            out.append(("ok_np", sig))
    except aura.AuraError as e:
        out.append(("err", type(e).__name__, "corrupt" if ("corrupt" in str(e).lower() or "damaged" in str(e).lower()) else str(e)))
sys.stdout.buffer.write(pickle.dumps(out))
"""
    env = dict(os.environ)
    env["AURA_ISA"] = isa
    pkg = str(Path(aura.__file__).resolve().parent.parent)
    env["PYTHONPATH"] = pkg + os.pathsep + env.get("PYTHONPATH", "")
    a1 = pickle.dumps([str(p) for p in paths]).hex()
    a2 = pickle.dumps(modes).hex()
    res = subprocess.run([sys.executable, "-c", code, a1, a2], env=env, capture_output=True)
    assert res.returncode == 0, f"AURA_ISA={isa} failed:\n{res.stderr.decode()}"
    return pickle.loads(res.stdout)


@pytest.mark.parametrize("n", [0, 1, 2, 7, 8, 9, 15, 16, 17, 31, 32, 33, 63, 64, 65, 257, 1025])
def test_f1_narrow_ints_and_f32_edge_lengths(n: int) -> None:
    """Direct narrow-int (1/2/4B) and decimal float32 emit across every SIMD/tail boundary."""
    rng = np.random.default_rng(1000 + n)
    m = (np.arange(n) % 11 == 3) if n > 0 else np.zeros(0, dtype=bool)
    f32_dec = (np.round((rng.integers(-50000, 50000, size=n)) / 100.0, 2)).astype(np.float32)
    if n >= 5:
        f32_dec[0] = np.float32(-0.0)
        f32_dec[1] = np.float32(np.inf)
        f32_dec[2] = np.float32(-np.inf)
        f32_dec[4] = np.float32(1.0) / np.float32(3.0)  # exception row
    f32_raw = (rng.standard_normal(n)).astype(np.float32)
    f16_vals = (rng.integers(-1000, 1000, size=n) / 8.0).astype(np.float16)

    tbl = pa.table({
        "ts": pa.array(np.arange(n, dtype=np.int64) * 1000, type=pa.timestamp("us")),
        "i8": pa.array(rng.integers(-128, 128, size=n, dtype=np.int8), mask=m),
        "u8": pa.array(rng.integers(0, 256, size=n, dtype=np.uint8), mask=m),
        "i16": pa.array(rng.integers(-32768, 32768, size=n, dtype=np.int16), mask=m),
        "u16": pa.array(rng.integers(0, 65536, size=n, dtype=np.uint16), mask=m),
        "i32": pa.array(rng.integers(-2**31, 2**31, size=n, dtype=np.int32), mask=m),
        "u32": pa.array(rng.integers(0, 2**32, size=n, dtype=np.uint32), mask=m),
        "d32": pa.array(rng.integers(-50000, 50000, size=n, dtype=np.int32), mask=m, type=pa.date32()),
        "t32": pa.array(rng.integers(0, 86400, size=n, dtype=np.int32), mask=m, type=pa.time32("s")),
        "f16": pa.array(f16_vals, mask=m, type=pa.float16()),
        "f32_dec": pa.array(f32_dec, mask=m, type=pa.float32()),
        "f32_raw": pa.array(f32_raw, mask=m, type=pa.float32()),
        "f32_allnull": pa.array([None] * n, type=pa.float32()),
        "i16_allnull": pa.array([None] * n, type=pa.int16()),
    })
    raw = aura.write_bytes(tbl, block_size=64 if n > 64 else 1024)
    for thr in (1, 4):
        got = aura.read(raw, as_arrow=True, threads=thr)
        assert got.equals(tbl), (n, thr)
        # Bit-exact float32 comparison (distinguishes -0.0 from +0.0 and NaN payloads)
        for col in ("f32_dec", "f32_raw"):
            a = tbl[col].combine_chunks()
            b = got[col].combine_chunks()
            assert a.null_count == b.null_count
            if n > 0:
                valid = ~m
                ua = np.frombuffer(a.buffers()[1], dtype=np.uint32)[valid]
                ub = np.frombuffer(b.buffers()[1], dtype=np.uint32)[valid]
                assert np.array_equal(ua, ub), (n, thr, col)
    # Also verify non-slab paths (rows, window, scan) match
    if n >= 5:
        sub = aura.read(raw, as_arrow=True, rows=[n - 1, 0, 2, 0])
        assert sub["i8"].to_pylist() == [tbl["i8"][k].as_py() for k in (n - 1, 0, 2, 0)]
        assert sub["f32_dec"].to_pylist() == [tbl["f32_dec"][k].as_py() for k in (n - 1, 0, 2, 0)]


def test_f1_narrow_range_violations_refused_at_simd_and_tail_positions() -> None:
    """SPEC 10: OUT_NARROW fused range check must reject out-of-range values at SIMD and scalar-tail offsets."""
    # Test every narrow integer/float16/date32/time32 type at multiple indices across SIMD lane & tail boundaries
    cases = [
        # (target_type_code, out_of_range_values, valid_base_val, as_time64)
        (2, (-129, 128), 0, False),           # INT8
        (6, (-1, 256), 0, False),             # UINT8
        (3, (-32769, 32768), 0, False),       # INT16
        (7, (-1, 65536), 0, False),           # UINT16
        (10, (-1, 65536), 0, False),          # FLOAT16
        (4, (-(2**31) - 1, 2**31), 0, False), # INT32
        (15, (-(2**31) - 1, 2**31), 0, False),# DATE32
        (17, (-(2**31) - 1, 2**31), 0, True), # TIME32 (relabelled from TIME64 so unit byte exists)
        (8, (-1, 2**32), 0, False),           # UINT32
    ]
    n = 71  # 64 (NEON/AVX) + 7 (scalar tail)
    for type_code, bad_vals, base_val, as_time64 in cases:
        for bad_v in bad_vals:
            for pos in (0, 15, 16, 63, 64, 70):
                arr = np.full(n, base_val, dtype=np.int64)
                arr[pos] = bad_v
                vcol = pa.array(arr, type=pa.time64("us")) if as_time64 else arr
                good = aura.write_bytes(pa.table({"v": vcol, "w": np.arange(n, dtype=np.int64)}))
                stored_v = aura._File(good, True).names.index("v")

                def patch(h, ts, cols, idx=stored_v, tc=type_code, t64=as_time64):
                    h[cols[idx]["type"]] = tc
                    if t64:
                        h[cols[idx]["params"]] = 0  # TIME32 unit = seconds

                bad = _rewrite_header(good, patch)
                assert aura.info(bad)["columns"][0]["type"] != "int64"  # header itself is valid
                for kw in ({}, {"columns": ["v"]}, {"threads": 4}):
                    with pytest.raises(aura.AuraError, match="corrupt|damaged"):
                        aura.read(bad, **kw)
                assert aura.read(bad, columns=["w"])["w"].tolist() == list(range(n))


def test_f1_decimal_f32_nan_payloads_and_exceptions() -> None:
    """Decimal FLOAT32 direct emit must preserve exact IEEE-754 NaN payloads and exception rows."""
    n = 2000
    vals = (np.arange(n, dtype=np.int64) % 500 - 250).astype(np.float64) / 100.0
    u32 = vals.astype(np.float32).view(np.uint32).copy()
    # Inject distinct quiet NaN payloads, -0.0, +/-inf, subnormal, non-decimal
    specials = {
        3: 0x7FC01234,    # quiet NaN payload 1
        17: 0xFFC05678,   # negative quiet NaN payload 2
        64: 0x80000000,   # -0.0f
        65: 0x7F800000,   # +inf
        129: 0xFF800000,  # -inf
        255: 0x00000001,  # smallest subnormal
        511: struct.unpack("<I", struct.pack("<f", 1.0 / 7.0))[0],
    }
    for idx, bits in specials.items():
        u32[idx] = bits
    f32 = u32.view(np.float32)
    mask = np.zeros(n, dtype=bool)
    mask[10] = True
    mask[130] = True
    tbl = pa.table({"ts": np.arange(n, dtype=np.int64), "x": pa.array(f32, mask=mask, type=pa.float32())})
    raw = aura.write_bytes(tbl, block_size=256)
    for thr in (1, 4):
        got = aura.read(raw, as_arrow=True, threads=thr)
        col = got["x"].combine_chunks()
        got_u32 = np.frombuffer(col.buffers()[1], dtype=np.uint32)
        assert col.null_count == 2
        valid = ~mask
        assert np.array_equal(got_u32[valid], u32[valid]), thr
        # Also verify raw ticks / as_float=False / wide paths do not crash
        got_np = aura.read(raw, threads=thr)
        assert got_np["x"].dtype == np.float32


def test_f1_wide_table_chained_deps_and_scratch_reuse() -> None:
    """104-column table with mixed independent + chained deps + exceptions + places verifies liveness & slot reuse."""
    rng = np.random.default_rng(42)
    n = 4096
    cols: dict[str, object] = {"ts": pa.array(np.arange(n, dtype=np.int64) * 10, type=pa.timestamp("us"))}
    base_px = np.round(100.0 + np.cumsum(rng.normal(0, 0.05, n)), 2)
    base_px[17] = np.pi  # force float64 exception on a referenced column
    cols["px_ref"] = base_px
    cols["px_diff"] = np.round(base_px + rng.integers(-5, 6, n) * 0.01, 2)
    cols["px_hi"] = np.maximum(base_px, cols["px_diff"]) + 0.02
    cols["qty_ref"] = rng.integers(0, 50, n, dtype=np.int64)
    cols["notional"] = np.round(base_px * cols["qty_ref"], 2)
    for j in range(98):
        if j % 5 == 0:
            cols[f"c{j:03d}"] = pa.array(rng.integers(-100, 100, n, dtype=np.int8))
        elif j % 5 == 1:
            cols[f"c{j:03d}"] = pa.array(np.round(rng.normal(50, 1, n), 2).astype(np.float32))
        elif j % 5 == 2:
            cols[f"c{j:03d}"] = pa.array([f"k{v}" for v in (np.arange(n) % 4)])
        elif j % 5 == 3:
            cols[f"c{j:03d}"] = pa.array((np.arange(n) + j) % 3 == 0)
        else:
            cols[f"c{j:03d}"] = np.round(base_px * (1 + 0.001 * j) + rng.normal(0, 0.02, n), 2)
    tbl = pa.table(cols)
    assert tbl.num_columns == 104
    raw = aura.write_bytes(tbl, block_size=1024)
    # Repeat multiple times on 4 threads to exercise TLS scratch caching and trimming
    for _ in range(3):
        got = aura.read(raw, as_arrow=True, threads=4)
        assert got.equals(tbl)
    got1 = aura.read(raw, as_arrow=True, threads=1)
    assert got1.equals(tbl)


def test_f6_key_rebuild_direct_hash_multiblock_and_grow() -> None:
    """F6: KEY_STEP and KEY_STATE across direct-span and large-span hash tables (>5000 keys, multi-block epoch reuse)."""
    rng = np.random.default_rng(7)
    n = 40_000  # multiple blocks with block_size=8192
    # 1) Direct-span keys (span=120_000, distinct=400)
    direct_keys = rng.choice(np.arange(0, 120_000, 300, dtype=np.int64), size=n)
    # 2) Sparse huge-span keys (>5000 distinct keys in [0, 10^14] -> forces hash table + multiple grows + epoch resets)
    pool = rng.integers(-10**13, 10**13, size=6000, dtype=np.int64)
    hash_keys = pool[rng.integers(0, len(pool), size=n)]

    def build_key_series(keys: np.ndarray):
        step_out = np.empty(n, dtype=np.int64)
        state_out = np.empty(n, dtype=np.int64)
        cur_s: dict[int, int] = {}
        cur_st: dict[int, tuple[int, int]] = {}
        for i in range(n):
            k = int(keys[i])
            v = cur_s.get(k, 0) + int(rng.integers(1, 5))
            cur_s[k] = v
            step_out[i] = v
            c, p = cur_st.get(k, (100, 0))
            r = i % 7
            if r == 0:
                nv = 0
            elif r in (1, 2):
                nv = c
            elif r == 3 and p != 0:
                nv = p
            else:
                nv = c + int(rng.integers(-3, 4))
            cur_st[k] = (nv, c) if nv != c else (c, p)
            state_out[i] = nv
        return step_out, state_out

    d_step, d_state = build_key_series(direct_keys)
    h_step, h_state = build_key_series(hash_keys)

    for keys, stp, stt in ((direct_keys, d_step, d_state), (hash_keys, h_step, h_state)):
        tbl = pa.table({
            "ts": np.arange(n, dtype=np.int64),
            "k": keys,
            "s_step": stp,
            "s_state": stt,
        })
        raw = aura.write_bytes(tbl, block_size=8192)
        for thr in (1, 4):
            got = aura.read(raw, as_arrow=True, threads=thr)
            assert got.equals(tbl), thr


def test_f6_flip_follow_rle_split_edge_cases() -> None:
    """F6: FLIP (bitmap + bytes, edge lengths), FOLLOW_CHANGES (STR non-null & nullable), L_RLE (>512 runs), L_SPLIT."""
    rng = np.random.default_rng(123)
    for n in (0, 1, 2, 7, 8, 15, 16, 17, 63, 64, 65, 2000):
        # FLIP: alternating + random booleans, both nullable and non-null
        b_alt = (np.arange(n) & 1) == 0
        b_const = np.ones(n, dtype=bool)
        b_rand = rng.integers(0, 2, size=n) == 1
        m = (np.arange(n) % 13 == 5) if n > 0 else np.zeros(0, dtype=bool)
        # FOLLOW_CHANGES: 2-valued string column, non-null and nullable
        s_two = np.where((np.cumsum(rng.integers(0, 10, size=n) == 0) & 1) == 0, "BID", "ASK") if n > 0 else np.array([], dtype=object)
        s_one = np.array(["BID"] * n, dtype=object)
        # L_RLE: > 600 runs when n == 2000 (triggers ws->rle_buf dynamic growth > 512 stack buf)
        rle_vals = np.repeat(np.arange(n // 2 + 1, dtype=np.int64) % 5, 2)[:n]
        # L_SPLIT: high-entropy floats
        f_split = rng.standard_normal(n)

        tbl = pa.table({
            "ts": np.arange(n, dtype=np.int64),
            "b_alt": pa.array(b_alt),
            "b_const": pa.array(b_const),
            "b_rand_null": pa.array(b_rand, mask=m),
            "s_two": pa.array(s_two, type=pa.string()),
            "s_two_null": pa.array(s_two, mask=m, type=pa.string()),
            "s_one": pa.array(s_one, type=pa.string()),
            "i_rle": pa.array(rle_vals),
            "f_split": pa.array(f_split),
        })
        raw = aura.write_bytes(tbl, block_size=512 if n > 512 else 1024)
        assert aura.read(raw, as_arrow=True, threads=1).equals(tbl), n
        assert aura.read(raw, as_arrow=True, threads=4).equals(tbl), n
        got_np = aura.read(raw, threads=1)
        assert np.array_equal(got_np["b_alt"], b_alt)
        assert np.array_equal(got_np["b_const"], b_const)
        assert got_np["s_two"].tolist() == s_two.tolist()


def test_f6_depth8_book_with_and_without_snapshots_and_deep_msgs() -> None:
    """F6: DEPTH8 specialization (ng=2, !has_snap) and fallback (has_snap or cnt > 8 per message)."""
    rng = np.random.default_rng(99)
    for with_snap in (False, True):
        ts_list, side_list, px_list, qty_list, snap_list = [], [], [], [], []
        for msg in range(400):
            # Mix normal small msgs (<= 8 levels -> fast path) and deep msgs (12 levels -> guard fallback)
            nb = 12 if (msg % 37 == 0) else int(rng.integers(0, 6))
            na = 11 if (msg % 41 == 0) else int(rng.integers(0, 6))
            if nb + na == 0:
                nb = 1
            t = 1_000_000 + msg * 100
            is_s = with_snap and (msg == 0 or msg % 100 == 0)
            for k in range(nb):
                ts_list.append(t)
                side_list.append(0)
                px_list.append(round(100.00 - k * 0.01, 2))
                qty_list.append(int(rng.integers(0, 50)))
                if with_snap:
                    snap_list.append(is_s)
            for k in range(na):
                ts_list.append(t)
                side_list.append(1)
                px_list.append(round(100.01 + k * 0.01, 2))
                qty_list.append(int(rng.integers(0, 50)))
                if with_snap:
                    snap_list.append(is_s)
        d = {
            "ts": pa.array(ts_list, type=pa.timestamp("us")),
            "side": pa.array(side_list, type=pa.int8()),
            "price": pa.array(px_list, type=pa.float64()),
            "qty": pa.array(qty_list, type=pa.int64()),
        }
        if with_snap:
            d["is_snapshot"] = pa.array(snap_list, type=pa.bool_())
        tbl = pa.table(d)
        raw = aura.write_bytes(tbl, block_size=128)
        assert aura.read(raw, as_arrow=True, threads=1).equals(tbl), with_snap
        assert aura.read(raw, as_arrow=True, threads=4).equals(tbl), with_snap


def test_f1_f6_cross_isa_bit_exact_parity(tmp_path: Path) -> None:
    """Every F1 & F6 decode path (including hostile narrow-int rejection) must match bit-for-bit across all ISAs."""
    variants = _variants()
    assert "scalar" in variants
    if len(variants) < 2:
        pytest.skip("only scalar ISA available")

    rng = np.random.default_rng(2027)
    n = 1500
    m = np.arange(n) % 9 == 2
    # Include |t| > 2^51 ticks for float64/float32 emit exactness parity
    big_f64 = np.array([1e16 + k * 0.25 if k % 17 == 0 else round(rng.normal(100, 10), 2) for k in range(n)])
    f32_arr = np.round(rng.normal(50, 20, n), 2).astype(np.float32)
    f32_u = f32_arr.view(np.uint32).copy()
    f32_u[7] = 0x7FC0ABCD
    f32_u[71] = 0x80000000
    f32_arr = f32_u.view(np.float32)

    p_mix = tmp_path / "mix.aura"
    aura.write(p_mix, pa.table({
        "ts": pa.array(np.arange(n, dtype=np.int64) * 100, type=pa.timestamp("us")),
        "i8": pa.array(rng.integers(-128, 128, n, dtype=np.int8), mask=m),
        "u8": pa.array(rng.integers(0, 256, n, dtype=np.uint8), mask=m),
        "i16": pa.array(rng.integers(-32768, 32768, n, dtype=np.int16), mask=m),
        "u16": pa.array(rng.integers(0, 65536, n, dtype=np.uint16), mask=m),
        "i32": pa.array(rng.integers(-2**31, 2**31, n, dtype=np.int32), mask=m),
        "u32": pa.array(rng.integers(0, 2**32, n, dtype=np.uint32), mask=m),
        "f16": pa.array((rng.integers(-500, 500, n) / 4.0).astype(np.float16), mask=m, type=pa.float16()),
        "f32": pa.array(f32_arr, mask=m, type=pa.float32()),
        "f64": pa.array(big_f64, mask=m),
        "b_flip": pa.array((np.cumsum(rng.integers(0, 6, n) == 0) & 1) == 1),
        "s_fol": pa.array(np.where((np.cumsum(rng.integers(0, 8, n) == 0) & 1) == 0, "A", "B")),
    }), block_size=256)

    # Corrupt narrow-int file: must fail identically on scalar and SIMD
    bad_raw = aura.write_bytes({"v": np.array([10] * 65 + [300, 5], dtype=np.int64)})
    stored_v = aura._File(bad_raw, True).names.index("v")
    p_bad = tmp_path / "bad_u8.aura"
    p_bad.write_bytes(_rewrite_header(bad_raw, lambda h, ts, cols: h.__setitem__(cols[stored_v]["type"], 6)))

    paths = [p_mix, p_mix, p_mix, p_bad]
    modes = [
        {"as_arrow": True, "threads": 1},
        {"as_arrow": True, "threads": 4},
        {"threads": 1},
        {"threads": 1},
    ]
    ref = _run_isa_reader("scalar", paths, modes)
    assert ref[3][0] == "err" and ref[3][2] == "corrupt"
    for v in variants[1:]:
        got = _run_isa_reader(v, paths, modes)
        assert got == ref, f"ISA mismatch: scalar vs {v}"


def test_scan_flat_book_narrow_parent_columns(tmp_path: Path) -> None:
    """Integration regression: scan_build_block on a flat order book (long_runs: nc >= 3*np)
    with narrow parent columns (int8/int16/int32/float32) must not set OUT_NARROW on axis-0
    parent buffers expanded via out_repeated."""
    nmsg = 64
    per = 5  # nc = 5 * np >= 3 * np triggers long_runs -> out_repeated
    ts = np.repeat(np.arange(1, nmsg + 1, dtype=np.int64) * 1000, per)
    side = np.tile(["bid", "bid", "bid", "ask", "ask"], nmsg)
    px = np.tile([100, 99, 98, 101, 102], nmsg).astype(np.int64)
    qty = np.tile([10, 20, 30, 15, 25], nmsg).astype(np.int64)
    p_i8 = np.repeat((np.arange(nmsg) % 100 - 50).astype(np.int8), per)
    p_i16 = np.repeat((np.arange(nmsg) * 300 - 9000).astype(np.int16), per)
    p_i32 = np.repeat((np.arange(nmsg) * 100_000 - 3_000_000).astype(np.int32), per)
    p_f32 = np.repeat(np.round(1.25 + np.arange(nmsg) * 0.1, 2).astype(np.float32), per)
    tab = pa.table({
        "ts": pa.array(ts, pa.timestamp("us")),
        "side": pa.array(side, pa.string()),
        "price": pa.array(px, pa.int64()),
        "qty": pa.array(qty, pa.int64()),
        "p_i8": pa.array(p_i8, pa.int8()),
        "p_i16": pa.array(p_i16, pa.int16()),
        "p_i32": pa.array(p_i32, pa.int32()),
        "p_f32": pa.array(p_f32, pa.float32()),
    })
    path = tmp_path / "flat_narrow_parent.aura"
    aura.write_book(
        path, tab, ts="ts", side="side", price="price", qty="qty", snapshot=False,
        message_columns=["p_i8", "p_i16", "p_i32", "p_f32"], block_size=16,
    )
    full = aura.read_table(path)
    assert full.equals(tab)
    # Also verify scan (levels view) decodes narrow axis-0 parent columns cleanly across blocks
    p_got = {c: [] for c in ("p_i8", "p_i16", "p_i32", "p_f32")}
    c_got = {c: [] for c in ("price", "qty")}
    for blk in aura.scan(path, as_arrow=True):
        for c in p_got:
            p_got[c].append(blk[c])
        for c in c_got:
            c_got[c].append(blk[c])
    assert pa.concat_arrays(p_got["p_i8"]).to_numpy().tolist() == p_i8[::per].tolist()
    assert pa.concat_arrays(p_got["p_i16"]).to_numpy().tolist() == p_i16[::per].tolist()
    assert pa.concat_arrays(p_got["p_i32"]).to_numpy().tolist() == p_i32[::per].tolist()
    np.testing.assert_array_equal(pa.concat_arrays(p_got["p_f32"]).to_numpy(), p_f32[::per])
    assert pa.concat_arrays(c_got["price"]).to_numpy().tolist() == px.tolist()
    assert pa.concat_arrays(c_got["qty"]).to_numpy().tolist() == qty.tolist()
