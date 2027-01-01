"""Durable regression, hazard, and adversarial-cliff tests for:
- rdict_decode / rdict_lz narrow byte/int16 decoding, mode-1 delta bounds, LZ overlap runs, and OOM/corrupt handling
- AuraScan shared refcounted string dictionaries (lifetime independence after scan/file close, custom allocator isolation)
- RowFilter AURA_OUT_TEXT_IDS_ONLY & pre-built ReadPlan (FIXED_BINARY validation, large-dict scan+window+where)
- OHLCV directory-bounded pre-sizing (forged min_ts/max_ts, sparse huge span), px_tick/qt_tick decoupling,
  lazy keyed-hash OOO + PUSH hash-sync invariant, and 2-pass stack T-way min-heap merge.
"""
from __future__ import annotations

import ctypes
import math
import os
import struct
import subprocess
import sys
import zlib
from ctypes import POINTER, byref, c_int64, c_uint8, c_void_p, string_at

import numpy as np
import pyarrow as pa
import pytest

import aura
from aura import _core as C
import capi
from capi import File, L


def _enc_sv(v: int) -> bytes:
    return capi.enc_uv(capi.zz(v))


def _lane_empty() -> bytes:
    return capi.enc_uv(1) + bytes([0])


def _lane_const(val: int) -> bytes:
    body = bytes([1, 0]) + _enc_sv(val)
    return capi.enc_uv(len(body)) + body


def _lane_sparse_1(default: int, exceptions: list[tuple[int, int]]) -> bytes:
    body = bytearray([2, 1]) + bytearray(_enc_sv(default)) + bytearray(capi.enc_uv(len(exceptions)))
    prev = -1
    for idx, ev in exceptions:
        body += capi.enc_uv(idx - prev - 1) + _enc_sv(ev)
        prev = idx
    return capi.enc_uv(len(body)) + bytes(body)


def _lane_raw64(vals: list[int]) -> bytes:
    body = bytearray([4, 0])
    for v in vals:
        body += struct.pack("<q", v)
    return capi.enc_uv(len(body)) + bytes(body)


def _lane_rle_const_len(run_vals_lane: bytes, n_runs: int, run_len_minus_1: int) -> bytes:
    body = bytes([6]) + capi.enc_uv(n_runs) + run_vals_lane + _lane_const(run_len_minus_1)
    return capi.enc_uv(len(body)) + body


def _craft_dict_file(count: int, total: int, body: bytes, version: int = 12) -> bytes:
    base = aura.write_bytes(pa.table({"s": pa.array([f"x{i}" for i in range(count)], type=pa.string())}))
    c = capi.parse(base, 0)
    c["prefix"][4] = version
    rec = capi.enc_uv(count) + capi.enc_uv(total) + capi.enc_uv(len(body)) + body
    c["dicts"] = rec + struct.pack("<I", zlib.crc32(rec) & 0xFFFFFFFF)
    return capi.build(c)


# ---------------------------------------------------------------------------- rdict_decode / rdict_lz traps & cliffs

def test_rdict_mode0_and_mode2_large_single_chunk_decode() -> None:
    """Adversarial single-chunk 16 MiB mode 0 and mode 2 (nseq=0) dictionaries decode exact bytes."""
    n16 = 16 << 20
    # Mode 0 L_CONST
    body0 = capi.enc_uv(1) + bytes([0]) + _lane_const(0) + _lane_const(n16) + _lane_const(ord("A"))
    f0 = File(_craft_dict_file(1, n16, body0, version=11))
    try:
        cnt, offs, data = c_int64(), POINTER(c_int64)(), POINTER(c_uint8)()
        assert L.aura_file_str_dict(f0.f, 0, byref(cnt), byref(offs), byref(data)) == 0
        assert cnt.value == 1 and offs[0] == 0 and offs[1] == n16
        assert data[0] == ord("A") and data[n16 // 2] == ord("A") and data[n16 - 1] == ord("A")
    finally:
        f0.close()

    # Mode 2 LZ nseq=0 L_CONST
    body2 = (
        capi.enc_uv(1) + bytes([2]) + _lane_const(0) + _lane_const(n16)
        + capi.enc_uv(0) + _lane_const(n16) + _lane_empty() + _lane_empty() + _lane_const(ord("Z"))
    )
    f2 = File(_craft_dict_file(1, n16, body2, version=12))
    try:
        cnt, offs, data = c_int64(), POINTER(c_int64)(), POINTER(c_uint8)()
        assert L.aura_file_str_dict(f2.f, 0, byref(cnt), byref(offs), byref(data)) == 0
        assert cnt.value == 1 and offs[1] == n16
        assert data[0] == ord("Z") and data[n16 - 1] == ord("Z")
    finally:
        f2.close()

    # Mode 0 L_RLE with L_CONST run length (crafted R=n runs of length 1 or 1 run of length n16)
    body_rle = (
        capi.enc_uv(1) + bytes([0]) + _lane_const(0) + _lane_const(n16)
        + _lane_rle_const_len(_lane_const(ord("Q")), 1, n16 - 1)
    )
    fr = File(_craft_dict_file(1, n16, body_rle, version=11))
    try:
        cnt, offs, data = c_int64(), POINTER(c_int64)(), POINTER(c_uint8)()
        assert L.aura_file_str_dict(fr.f, 0, byref(cnt), byref(offs), byref(data)) == 0
        assert cnt.value == 1 and offs[1] == n16
        assert data[0] == ord("Q") and data[n16 - 1] == ord("Q")
    finally:
        fr.close()


def test_rdict_mode1_full_delta_range_and_bounds_rejection() -> None:
    """Mode 1 supports full signed delta range [-255..+255] and rejects out-of-range deltas or byte sums."""
    # Entry 0: [255, 0, 128] (len=3), Entry 1: [0, 255, 128, 42] (deltas: -255, +255, 0; tail: 42)
    bv = [255, 0, 128, -255, 255, 0, 42]
    body_ok = (
        capi.enc_uv(2) + bytes([1])
        + _lane_const(0)
        + _lane_raw64([3, 1])  # len[0]=3, len[1]=3+1=4
        + _lane_raw64(bv)
    )
    f = File(_craft_dict_file(2, 7, body_ok, version=11))
    try:
        cnt, offs, data = c_int64(), POINTER(c_int64)(), POINTER(c_uint8)()
        assert L.aura_file_str_dict(f.f, 0, byref(cnt), byref(offs), byref(data)) == 0
        assert cnt.value == 2 and offs[2] == 7
        raw = string_at(data, 7)
        assert raw[:3] == bytes([255, 0, 128])
        assert raw[3:7] == bytes([0, 255, 128, 42])
    finally:
        f.close()

    # Corrupt: sum underflows < 0 (0 + (-1) = -1) -> AURA_ERR_CORRUPT (-4)
    for bad_bv in ([0, -1], [255, 1], [10, 256], [10, -256]):
        body_bad = capi.enc_uv(2) + bytes([1]) + _lane_const(0) + _lane_raw64([1, 0]) + _lane_raw64(bad_bv)
        fb = File(_craft_dict_file(2, 2, body_bad, version=11))
        try:
            cnt, offs, data = c_int64(), POINTER(c_int64)(), POINTER(c_uint8)()
            assert L.aura_file_str_dict(fb.f, 0, byref(cnt), byref(offs), byref(data)) == -4
        finally:
            fb.close()


def test_rdict_lz_overlapping_runs_and_sparse_full_override() -> None:
    """Mode 2 LZ overlapping runs (o=1, 2, 3, 7, 13) round-trip byte-for-byte; L_SPARSE full override works."""
    vals = []
    for i in range(400):
        vals.append(
            f"{i:04d}|"
            + ("A" * 200) + "|"
            + ("XY" * 90) + "|"
            + ("123" * 70) + "|"
            + ("ABCDEFG" * 40) + "|"
            + ("0123456789abc" * 25)
        )
    t = pa.table({"ts": np.arange(len(vals), dtype=np.int64), "s": vals})
    b = aura.write_bytes(t)
    assert b[4] == 12
    assert aura.read_table(b)["s"].to_pylist() == vals

    # L_SPARSE with out-of-range default (999) completely overwritten by nexc == n exceptions must succeed
    body_sp = capi.enc_uv(1) + bytes([0]) + _lane_const(0) + _lane_const(3) + _lane_sparse_1(999, [(0, 65), (1, 66), (2, 67)])
    f = File(_craft_dict_file(1, 3, body_sp, version=11))
    try:
        cnt, offs, data = c_int64(), POINTER(c_int64)(), POINTER(c_uint8)()
        assert L.aura_file_str_dict(f.f, 0, byref(cnt), byref(offs), byref(data)) == 0
        assert string_at(data, 3) == b"ABC"
    finally:
        f.close()

    # L_SPARSE with out-of-range default (999) partially overwritten must fail with AURA_ERR_CORRUPT (-4)
    body_sp_bad = capi.enc_uv(1) + bytes([0]) + _lane_const(0) + _lane_const(3) + _lane_sparse_1(999, [(0, 65), (2, 67)])
    fb = File(_craft_dict_file(1, 3, body_sp_bad, version=11))
    try:
        cnt, offs, data = c_int64(), POINTER(c_int64)(), POINTER(c_uint8)()
        assert L.aura_file_str_dict(fb.f, 0, byref(cnt), byref(offs), byref(data)) == -4
    finally:
        fb.close()


# ---------------------------------------------------------------------------- SharedDict lifetime & RowFilter C4 traps

def test_scan_take_shared_dict_outlives_scan_and_file() -> None:
    """AuraResult taken from aura_scan_take keeps shared dict_offsets/dict_bytes valid after BOTH scan and file close."""
    L.aura_scan_take.argtypes = [c_void_p, POINTER(c_void_p), POINTER(c_int64)]
    L.aura_scan_take.restype = ctypes.c_int

    n_blk = 6
    blk_sz = 128
    n = n_blk * blk_sz
    uniq = [f"SYM_{i:04d}_{'K' * 120}" for i in range(64)]
    t = pa.table({
        "ts": np.arange(n, dtype=np.int64) * 1000,
        "sym": pa.array([uniq[i % len(uniq)] for i in range(n)], type=pa.string()),
    })
    raw = aura.write_bytes(t, block_size=blk_sz)

    f = File(raw)
    opt = C.AuraReadOptionsC()
    opt.out_flags = C.AURA_OUT_BOOL_BYTES | C.AURA_OUT_NULL_BYTES | C.AURA_OUT_TEXT_DICT
    opt.nthreads = 2
    opt.verify_crc = 1
    sc = c_void_p()
    assert L.aura_scan_open(byref(sc), f.f, byref(opt)) == 0

    taken: list[c_void_p] = []
    try:
        while True:
            res = c_void_p()
            bidx = c_int64()
            rc = L.aura_scan_take(sc, byref(res), byref(bidx))
            assert rc >= 0
            if rc == 0:
                break
            taken.append(res)
        assert len(taken) == n_blk

        # Confirm shared pointer identity across taken scan blocks (zero per-block dict copy!)
        c0 = L.aura_result_column(taken[0], 1).contents
        c1 = L.aura_result_column(taken[1], 1).contents
        assert c0.dict_bytes == c1.dict_bytes
        assert c0.dict_offsets == c1.dict_offsets

        # Close BOTH AuraScan and AuraFile while taken AuraResults remain alive!
        L.aura_scan_close(sc)
        sc = c_void_p()
        f.close()

        # Every taken result's dict_offsets and dict_bytes must still hold exact intact strings
        for r in taken:
            col = L.aura_result_column(r, 1).contents
            assert col.dict_len == len(uniq)
            offs_p = ctypes.cast(col.dict_offsets, POINTER(ctypes.c_int32))
            for k in (0, 17, len(uniq) - 1):
                a, b_ = offs_p[k], offs_p[k + 1]
                assert string_at(col.dict_bytes + a, b_ - a).decode() == uniq[k]
    finally:
        for r in taken:
            L.aura_result_free(r)
        if sc:
            L.aura_scan_close(sc)


def test_public_out_flags_strip_internal_ids_only_bit() -> None:
    """Public aura_read/aura_scan_open strip internal AURA_OUT_TEXT_IDS_ONLY (0x10000000) bit."""
    words = ["alpha", "beta_long", "gamma!"]
    t = pa.table({"ts": np.arange(10, dtype=np.int64), "s": [words[i % 3] for i in range(10)]})
    f = File(aura.write_bytes(t))
    try:
        opt = C.AuraReadOptionsC()
        opt.out_flags = C.AURA_OUT_TEXT_DICT | 0x10000000
        opt.verify_crc = 1
        r = c_void_p()
        assert L.aura_read(f.f, byref(opt), byref(r)) == 0
        try:
            col = L.aura_result_column(r, 1).contents
            assert col.dict_offsets and col.dict_bytes and col.dict_len == 3
        finally:
            L.aura_result_free(r)
    finally:
        f.close()


def test_scan_window_where_out_of_order_blocks_and_empty_window() -> None:
    """Pre-built ReadPlan in RowFilter handles OOO block windows, empty windows, and book derived side filters."""
    blk_sz = 128
    # Block 0: ts 1000..1127, Block 1: ts 0..127 (OOO!), Block 2: ts 2000..2127
    ts = np.concatenate([
        np.arange(1000, 1000 + blk_sz, dtype=np.int64),
        np.arange(0, blk_sz, dtype=np.int64),
        np.arange(2000, 2000 + blk_sz, dtype=np.int64),
    ])
    sym = [f"S{i % 5}" for i in range(len(ts))]
    t = pa.table({"ts": ts, "sym": sym})
    raw = aura.write_bytes(t, block_size=blk_sz)

    # Window covering [50, 1050] with where={"sym": "S2"}
    got_read = aura.read(raw, start=50, end=1050, where={"sym": "S2"})
    got_scan_ts = np.concatenate([b["ts"] for b in aura.scan(raw, start=50, end=1050, where={"sym": "S2"}, threads=2)])
    assert np.array_equal(got_scan_ts, got_read["ts"])

    # Empty window with where=
    assert list(aura.scan(raw, start=5000, end=6000, where={"sym": "S2"}, threads=2)) == []
    assert len(aura.read(raw, start=5000, end=6000, where={"sym": "S2"})["ts"]) == 0


def test_custom_allocator_isolation_read_vs_scan() -> None:
    """aura_read with a custom AuraAllocator allocates dict_offsets/dict_bytes from that allocator (NOT SharedDict)
    and frees every allocation; aura_scan clears custom allocator and shares SharedDict across blocks."""
    libc = ctypes.CDLL(None)
    libc.malloc.argtypes = [ctypes.c_size_t]
    libc.malloc.restype = c_void_p
    libc.free.argtypes = [c_void_p]
    libc.free.restype = None

    alloc_ranges: dict[int, int] = {}
    freed_ptrs: set[int] = set()

    @C.ALLOC_FN
    def my_alloc(_ctx, sz: int):
        p = libc.malloc(max(sz, 1))
        if p:
            alloc_ranges[p] = max(sz, 1)
        return p

    @C.FREE_FN
    def my_free(_ctx, p):
        if p:
            freed_ptrs.add(p)
            libc.free(p)

    al = C.AuraAllocatorC(my_alloc, my_free, None)

    uniq = [f"ALLOC_SYM_{i:04d}_{'A' * 80}" for i in range(64)]
    n = 4 * 128
    t = pa.table({
        "ts": np.arange(n, dtype=np.int64) * 1000,
        "sym": pa.array([uniq[i % len(uniq)] for i in range(n)], type=pa.string()),
    })
    raw = aura.write_bytes(t, block_size=128)
    f = File(raw)
    try:
        # (a) aura_read with custom allocator -> dict buffers live inside custom-allocated slabs and are freed on close
        opt = C.AuraReadOptionsC()
        opt.out_flags = C.AURA_OUT_BOOL_BYTES | C.AURA_OUT_NULL_BYTES | C.AURA_OUT_TEXT_DICT
        opt.nthreads = 1
        opt.verify_crc = 1
        opt.allocator = ctypes.pointer(al)
        res = c_void_p()
        assert L.aura_read(f.f, byref(opt), byref(res)) == 0
        try:
            col = L.aura_result_column(res, 1).contents
            assert col.dict_len == len(uniq)
            assert any(lo <= col.dict_offsets < lo + sz for lo, sz in alloc_ranges.items()), \
                "aura_read dict_offsets did not come from custom allocator"
            assert any(lo <= col.dict_bytes < lo + sz for lo, sz in alloc_ranges.items()), \
                "aura_read dict_bytes did not come from custom allocator"
        finally:
            L.aura_result_free(res)
        assert alloc_ranges and set(alloc_ranges.keys()) == freed_ptrs

        # (b) aura_scan_open ignores custom allocator (forces NULL) and uses SharedDict across blocks
        alloc_ranges.clear()
        freed_ptrs.clear()
        sc = c_void_p()
        assert L.aura_scan_open(byref(sc), f.f, byref(opt)) == 0
        try:
            ptrs = []
            while True:
                r = c_void_p()
                bidx = c_int64()
                rc = L.aura_scan_next(sc, byref(r), byref(bidx))
                assert rc >= 0
                if rc == 0:
                    break
                col = L.aura_result_column(r, 1).contents
                ptrs.append((col.dict_offsets, col.dict_bytes))
            assert len(ptrs) == 4
            assert len(set(ptrs)) == 1, "expected shared SharedDict pointers across scan blocks"
            assert not alloc_ranges, "aura_scan must ignore caller custom allocator"
        finally:
            L.aura_scan_close(sc)
    finally:
        f.close()


def test_fixed_binary_dict_validation_under_where_and_scan() -> None:
    """Valid FIXED_BINARY(8) matches identically across read/scan with where=; corrupt entry length (!= 8)
    is rejected with AURA_ERR_CORRUPT (-4) by BOTH pred_compile (where=) and SharedDict (aura_scan)."""
    vals = [b"AAAAAAAA", b"BBBBBBBB", b"CCCCCCCC", b"DDDDDDDD"]
    n = 256
    t = pa.table({
        "ts": np.arange(n, dtype=np.int64) * 1000,
        "tag": pa.array([vals[i % 4] for i in range(n)], type=pa.binary(8)),
    })
    raw = aura.write_bytes(t, block_size=64)
    # Valid read & scan with where=
    got_r = aura.read(raw, where={"tag": b"BBBBBBBB"})
    got_s = np.concatenate([b["ts"] for b in aura.scan(raw, where={"tag": b"BBBBBBBB"}, threads=2)])
    assert len(got_r["ts"]) == n // 4 and np.array_equal(got_r["ts"], got_s)

    # Corrupt dictionary entry 1 to length 5 ("SHORT") while schema says fixed_width=8
    c = capi.parse(raw, 0)
    bad_strs = [b"AAAAAAAA", b"SHORT", b"CCCCCCCC", b"DDDDDDDD"]
    bad_blob = b"".join(bad_strs)
    bad_lens = [len(s) for s in bad_strs]
    body = (
        capi.enc_uv(len(bad_strs))
        + bytes([0])
        + _lane_const(0)
        + _lane_raw64(bad_lens)
        + _lane_raw64(list(bad_blob))
    )
    c["prefix"][4] = 11
    rec = capi.enc_uv(len(bad_strs)) + capi.enc_uv(len(bad_blob)) + capi.enc_uv(len(body)) + body
    c["dicts"] = rec + struct.pack("<I", zlib.crc32(rec) & 0xFFFFFFFF)
    corrupt = capi.build(c)

    # (a) where= via aura.read -> pred_compile FIXED_BINARY length check rejects!
    with pytest.raises(aura.AuraError):
        aura.read(corrupt, where={"tag": b"AAAAAAAA"})

    # (b) where= via aura.scan -> pred_compile rejects!
    with pytest.raises(aura.AuraError):
        list(aura.scan(corrupt, where={"tag": b"AAAAAAAA"}, threads=2))

    # (c) aura_scan_open + aura_scan_next with AURA_OUT_TEXT_DICT (no where=) -> shared_dict_get rejects with -4!
    fc = File(corrupt)
    try:
        opt = C.AuraReadOptionsC()
        opt.out_flags = C.AURA_OUT_BOOL_BYTES | C.AURA_OUT_NULL_BYTES | C.AURA_OUT_TEXT_DICT
        opt.nthreads = 1
        opt.verify_crc = 1
        sc = c_void_p()
        assert L.aura_scan_open(byref(sc), fc.f, byref(opt)) == 0
        try:
            r = c_void_p()
            bidx = c_int64()
            rc = L.aura_scan_next(sc, byref(r), byref(bidx))
            assert rc == -4, f"expected AURA_ERR_CORRUPT (-4) from shared_dict_get FIXED_BINARY check, got {rc}"
        finally:
            L.aura_scan_close(sc)
    finally:
        fc.close()


def test_book_derived_side_filters_read_and_scan() -> None:
    """Order book derived `side` column exercises out_side with AURA_OUT_TEXT_IDS_ONLY under both aura.read and aura.scan."""
    n_msg = 600
    ts = np.repeat(np.arange(n_msg, dtype=np.int64) * 1000, 4)
    side = np.tile(["bid", "bid", "ask", "ask"], n_msg)
    px = np.tile([100, 99, 101, 102], n_msg).astype(np.int64)
    qt = (1 + (np.arange(4 * n_msg, dtype=np.int64) % 17))
    snap = np.zeros(4 * n_msg, dtype=bool)
    snap[:4] = True
    tab = pa.table({
        "ts": pa.array(ts, type=pa.timestamp("ms")),
        "side": pa.array(side, type=pa.string()),
        "price": pa.array(px, type=pa.int64()),
        "qty": pa.array(qt, type=pa.int64()),
        "is_snapshot": pa.array(snap),
    })
    raw = aura.write_book(None, tab, ts="ts", side="side", price="price", qty="qty", snapshot="is_snapshot")

    for target in ("bid", "ask"):
        want_mask = side == target
        for threads in (1, 2):
            got_r = aura.read(raw, where={"side": target}, threads=threads)
            assert len(got_r["price"]) == int(want_mask.sum())
            assert np.array_equal(got_r["price"], px[want_mask])
            assert np.array_equal(got_r["qty"], qt[want_mask])
            assert all(s == target for s in got_r["side"])

        # Combined window + derived side filter (multi-threaded)
        win_mask = want_mask & (ts >= 100_000) & (ts <= 300_000)
        got_w = aura.read(raw, start=100_000, end=300_000, where={"side": target}, threads=2, as_arrow=True)
        assert got_w.num_rows == int(win_mask.sum())
        assert np.array_equal(got_w["price"].to_numpy(), px[win_mask])
        assert np.array_equal(got_w["qty"].to_numpy(), qt[win_mask])

    # Multi-value side filter matches all rows; non-matching value yields zero rows cleanly
    assert len(aura.read(raw, where={"side": ["bid", "ask"]}, threads=2)["price"]) == len(px)
    assert len(aura.read(raw, where={"side": "unknown"}, threads=2)["price"]) == 0


# ---------------------------------------------------------------------------- OHLCV T5 + C3 traps & cliffs

def _oracle_ohlcv(ts: np.ndarray, px: np.ndarray, qt: np.ndarray | None, tf: int) -> dict[str, np.ndarray]:
    """Simple exact Python reference oracle (preserving exact (ts, row) open/close tie-breaking)."""
    buckets: dict[int, list] = {}
    for row in range(len(ts)):
        t = int(ts[row])
        p = px[row]
        if p is None or (isinstance(p, float) and math.isnan(p)):
            continue
        q = 0.0 if qt is None else qt[row]
        if q is None or (isinstance(q, float) and math.isnan(q)):
            q = 0.0
        b = (t // tf) * tf
        st = buckets.get(b)
        if st is None:
            buckets[b] = [t, row, p, t, row, p, p, p, q, 1]
        else:
            if t < st[0] or (t == st[0] and row < st[1]):
                st[0], st[1], st[2] = t, row, p
            if t > st[3] or (t == st[3] and row > st[4]):
                st[3], st[4], st[5] = t, row, p
            if p > st[6]:
                st[6] = p
            if p < st[7]:
                st[7] = p
            st[8] += q
            st[9] += 1
    keys = sorted(buckets.keys())
    return {
        "ts": np.array(keys, dtype=np.int64),
        "open": np.array([buckets[k][2] for k in keys]),
        "high": np.array([buckets[k][6] for k in keys]),
        "low": np.array([buckets[k][7] for k in keys]),
        "close": np.array([buckets[k][5] for k in keys]),
        "volume": np.array([buckets[k][8] for k in keys]),
        "count": np.array([buckets[k][9] for k in keys], dtype=np.int64),
    }


@pytest.mark.parametrize("mode", ["i64", "mixed_if", "f64"])
def test_ohlcv_ooo_hash_promotion_and_push_sync(mode: str) -> None:
    """Trigger OOO hash promotion (>32 shift), then forward PUSH of cur_b into ht, then OOO back into cur_b.
    Verifies PUSH_{I,IF,F} syncs flushed cur_b into ch->ht across all 3 fold modes without duplicating buckets."""
    # Phase 1: 60 monotonic bars at buckets 100..159 (seconds in ms)
    rows_t, rows_p, rows_q = [], [], []
    for b in range(100, 160):
        rows_t.append(b * 1000 + 500)
        rows_p.append(1000 + b)
        rows_q.append(10)
    # Phase 2: 50 OOO bars at buckets 0..49 -> shift distance > 32 -> promotes ch->ht while cur_b=159 is in regs!
    for b in range(49, -1, -1):
        rows_t.append(b * 1000 + 300)
        rows_p.append(2000 + b)
        rows_q.append(7)
    # Phase 3: Forward bar at bucket 200 -> flushes cur_b=159 via PUSH_* (MUST insert 159 into ch->ht!)
    rows_t.append(200 * 1000 + 100)
    rows_p.append(3000)
    rows_q.append(5)
    # Phase 4: OOO rows hitting bucket 159 (both earlier and later than 159_500!) -> MUST merge into 159, NOT duplicate!
    rows_t.extend([159 * 1000 + 100, 159 * 1000 + 900, 159 * 1000 + 500])
    rows_p.extend([999, 5555, 1234])
    rows_q.extend([3, 4, 2])
    # Phase 5: Another forward push (250) + OOO back to 200
    rows_t.extend([250 * 1000 + 200, 200 * 1000 + 50, 200 * 1000 + 900])
    rows_p.extend([4000, 2900, 3100])
    rows_q.extend([8, 1, 6])

    ts = np.array(rows_t, dtype=np.int64)
    px_i = np.array(rows_p, dtype=np.int64)
    qt_i = np.array(rows_q, dtype=np.int64)

    if mode == "i64":
        tbl = pa.table({"ts": pa.array(ts, type=pa.timestamp("ms")), "price": px_i, "qty": qt_i})
        ref = _oracle_ohlcv(ts, px_i, qt_i, 1000)
        as_float = False
    elif mode == "mixed_if":
        # price = exact decimal128(18, 2) (px_tick=1), qty = raw f64 (qt_tick=0) + NaN on one row
        buf128 = np.empty((len(px_i), 2), dtype=np.int64)
        buf128[:, 0] = px_i
        buf128[:, 1] = np.where(px_i < 0, -1, 0)
        px_dec = pa.Array.from_buffers(pa.decimal128(18, 2), len(px_i), [None, pa.py_buffer(buf128.tobytes())])
        qt_f = qt_i.astype(np.float64) + 0.1234567891234
        qt_f[5] = float("nan")
        tbl = pa.table({"ts": pa.array(ts, type=pa.timestamp("ms")), "price": px_dec, "qty": qt_f})
        ref = _oracle_ohlcv(ts, px_i.astype(np.float64) / 100.0, qt_f, 1000)
        as_float = True
    else:
        px_f = px_i.astype(np.float64) + 0.1234567891234
        qt_f = qt_i.astype(np.float64) + 0.2345678912345
        tbl = pa.table({"ts": pa.array(ts, type=pa.timestamp("ms")), "price": px_f, "qty": qt_f})
        ref = _oracle_ohlcv(ts, px_f, qt_f, 1000)
        as_float = True

    raw = aura.write_bytes(tbl, block_size=64)  # multiple blocks to test both 1T and multi-chunk T-way merge!
    for threads in (1, 4):
        got = aura.ohlcv(raw, "1s", price="price", qty="qty", as_float=as_float, threads=threads)
        assert np.array_equal(got["ts"].view(np.int64), ref["ts"]), f"duplicate/missing ts in mode={mode} threads={threads}"
        assert np.array_equal(got["count"], ref["count"])
        if mode == "i64":
            for k in ("open", "high", "low", "close", "volume"):
                assert np.array_equal(got[k], ref[k])
        else:
            for k in ("open", "high", "low", "close"):
                assert np.array_equal(got[k], ref[k])
            assert np.allclose(got["volume"], ref["volume"], rtol=1e-12, atol=1e-12)


def test_ohlcv_forged_dir_min_max_ts_and_sparse_huge_span() -> None:
    """(a) Forged block directory min_ts==max_ts still grows cleanly; (b) 10-year sparse gap clamps cap to chunk_rows."""
    # (a) Forged directory min_ts/span=0 while actual block has 4000 distinct 1s bars
    n = 4000
    ts = np.arange(n, dtype=np.int64) * 1000
    px = np.arange(n, dtype=np.int64) + 100
    qt = np.ones(n, dtype=np.int64)
    raw = aura.write_bytes(pa.table({"ts": pa.array(ts, type=pa.timestamp("ms")), "price": px, "qty": qt}))
    c = capi.parse(raw, 0)
    forged = capi.build(c, override=lambda b, e: {**e, "span": 0})
    got = aura.ohlcv(forged, "1s", price="price", qty="qty", as_float=False, threads=1)
    assert len(got["ts"]) == n and int(got["count"].sum()) == n

    # (b) 10-year gap in ms with 2 trades at 100ms interval -> must NOT over-allocate 3B bars!
    ts_sparse = np.array([1_700_000_000_000, 1_700_000_000_000 + 10 * 365 * 86400 * 1000], dtype=np.int64)
    raw_sp = aura.write_bytes(
        pa.table({"ts": pa.array(ts_sparse, type=pa.timestamp("ms")), "price": np.array([10, 20]), "qty": np.array([1, 2])})
    )
    got_sp = aura.ohlcv(raw_sp, "100ms", price="price", qty="qty", as_float=False, threads=1)
    assert len(got_sp["ts"]) == 2 and np.array_equal(got_sp["open"], np.array([10, 20]))


def test_ohlcv_reversed_50k_bars_and_tick_volume_overflow_in_heap_merge() -> None:
    """(a) Reversed 60K bars runs cleanly without quadratic blowup; (b) i128 volume overflow triggers error in T-way merge."""
    n = 60_000
    ts = (np.arange(n, dtype=np.int64) * 1000)[::-1].copy()
    px = np.arange(n, dtype=np.int64) + 50
    qt = np.ones(n, dtype=np.int64)
    raw = aura.write_bytes(pa.table({"ts": pa.array(ts, type=pa.timestamp("ms")), "price": px, "qty": qt}), block_size=16384)
    got = aura.ohlcv(raw, "1s", price="price", qty="qty", as_float=False, threads=4)
    ts_ms = got["ts"].view(np.int64)
    assert len(ts_ms) == n and ts_ms[0] == 0 and ts_ms[-1] == (n - 1) * 1000

    # Tick-mode i128 volume overflow inside globally !ordered T-way merge -> raises AuraError (AURA_ERR_OVERFLOW)
    big = (1 << 62) + 10
    ts_ov = np.array([2000] * 16 + [1000] * 16, dtype=np.int64)  # 2 blocks of 16 rows -> !ordered & sums overflow int64!
    px_ov = np.arange(32, dtype=np.int64) + 10
    qt_ov = np.array([big] * 32, dtype=np.int64)
    raw_ov = aura.write_bytes(pa.table({"ts": pa.array(ts_ov, type=pa.timestamp("ms")), "price": px_ov, "qty": qt_ov}), block_size=16)
    with pytest.raises(aura.AuraError):
        aura.ohlcv(raw_ov, "1s", price="price", qty="qty", as_float=False, threads=2)
    # Float mode succeeds cleanly on the same >INT64_MAX volume!
    got_f = aura.ohlcv(raw_ov, "1s", price="price", qty="qty", as_float=True, threads=2)
    assert len(got_f["ts"]) == 2 and got_f["volume"][0] == float(16 * big)


def test_ohlcv_mixed_if_large_ticks_and_nan_negzero() -> None:
    """OFOLD_IF (px_tick && !qt_tick): |price_ticks| > 2^53, negative prices, NaN and -0.0 qty match oracle."""
    big_tick = (1 << 54) + 12345  # > 2^53
    ts = np.array([1000, 1100, 1200, 2000, 2100, 2200], dtype=np.int64)
    px_i = np.array([big_tick, big_tick + 7, -big_tick, -500, 0, 500], dtype=np.int64)
    qt_f = np.array([-0.0, float("nan"), 1.2345678912345, 0.0, -0.0, 2.5], dtype=np.float64)
    buf128 = np.empty((len(px_i), 2), dtype=np.int64)
    buf128[:, 0] = px_i
    buf128[:, 1] = np.where(px_i < 0, -1, 0)
    px_dec = pa.Array.from_buffers(pa.decimal128(18, 2), len(px_i), [None, pa.py_buffer(buf128.tobytes())])
    raw = aura.write_bytes(pa.table({"ts": pa.array(ts, type=pa.timestamp("ms")), "price": px_dec, "qty": qt_f}))
    got = aura.ohlcv(raw, "1s", price="price", qty="qty", as_float=True, threads=1)
    ref = _oracle_ohlcv(ts, px_i.astype(np.float64) / 100.0, qt_f, 1000)
    assert np.array_equal(got["ts"].view(np.int64), ref["ts"])
    for k in ("open", "high", "low", "close"):
        assert np.array_equal(got[k], ref[k])
    assert np.allclose(got["volume"], ref["volume"], rtol=1e-12, atol=1e-12)
    assert np.array_equal(got["count"], ref["count"])


def test_ohlcv_ofold_if_nullable_qty_and_no_qty_modes() -> None:
    """(a) OFOLD_IF (px_tick=1, qt_tick=0) with nullable qty/price/ts & OOO timestamps: null qty adds 0.0 while
    counting the trade; (b) qty=None (qt == NULL) across OFOLD_I64 and OFOLD_F64 ordered & OOO matches oracle."""
    import decimal

    # (a) OFOLD_IF with nullable qty, nullable price, nullable ts, NaN qty, and OOO rows across blocks
    n = 160
    ts_list: list[int | None] = [1000 + (i // 4) * 1000 + (i % 4) * 100 for i in range(n)]
    # Inject OOO rows in second half back into early buckets
    ts_list[90] = 1050
    ts_list[91] = 1350
    ts_list[120] = None  # null ts -> skipped
    px_list: list[decimal.Decimal | None] = [decimal.Decimal(10000 + i * 3) / 100 for i in range(n)]
    px_list[15] = None   # null price -> skipped
    qt_list: list[float | None] = [float((i % 7) + 0.1234567891234) for i in range(n)]
    qt_list[0] = None    # null qty -> contributes 0.0, trade still counted!
    qt_list[4] = None
    qt_list[90] = None
    qt_list[91] = float("nan")

    tbl_if = pa.table({
        "ts": pa.array(ts_list, type=pa.timestamp("ms")),
        "price": pa.array(px_list, type=pa.decimal128(18, 2)),
        "qty": pa.array(qt_list, type=pa.float64()),
    })
    raw_if = aura.write_bytes(tbl_if, block_size=32)
    # Build exact oracle filtering null ts/price
    valid_ts, valid_px, valid_qt = [], [], []
    for t_v, p_v, q_v in zip(ts_list, px_list, qt_list):
        if t_v is None or p_v is None:
            continue
        valid_ts.append(t_v)
        valid_px.append(float(p_v))
        valid_qt.append(0.0 if q_v is None else q_v)
    ref_if = _oracle_ohlcv(np.array(valid_ts, np.int64), np.array(valid_px, np.float64), np.array(valid_qt, np.float64), 1000)

    for threads in (1, 4):
        got_if = aura.ohlcv(raw_if, "1s", price="price", qty="qty", as_float=True, threads=threads)
        assert np.array_equal(got_if["ts"].view(np.int64), ref_if["ts"])
        for k in ("open", "high", "low", "close"):
            assert np.array_equal(got_if[k], ref_if[k])
        assert np.allclose(got_if["volume"], ref_if["volume"], rtol=1e-12, atol=1e-12)
        assert np.array_equal(got_if["count"], ref_if["count"])

    # (b) qty=None (qt == NULL) across OFOLD_I64 (tick price) and OFOLD_F64 (raw float price) with OOO rows
    ts2 = np.concatenate([
        np.arange(0, 80, dtype=np.int64) * 500,
        np.arange(79, -1, -1, dtype=np.int64) * 500 + 250,
    ])
    px_i = np.arange(len(ts2), dtype=np.int64) * 10 + 500
    px_f = px_i.astype(np.float64) + 0.1234567891234
    raw_i = aura.write_bytes(pa.table({"ts": pa.array(ts2, type=pa.timestamp("ms")), "price": px_i}), block_size=32)
    raw_f = aura.write_bytes(pa.table({"ts": pa.array(ts2, type=pa.timestamp("ms")), "price": px_f}), block_size=32)
    ref_i = _oracle_ohlcv(ts2, px_i, None, 1000)
    ref_f = _oracle_ohlcv(ts2, px_f, None, 1000)
    for threads in (1, 4):
        gi = aura.ohlcv(raw_i, "1s", price="price", qty=None, as_float=False, threads=threads)
        assert np.array_equal(gi["ts"].view(np.int64), ref_i["ts"])
        for k in ("open", "high", "low", "close", "count"):
            assert np.array_equal(gi[k], ref_i[k])
        assert np.all(gi["volume"] == 0)

        gf = aura.ohlcv(raw_f, "1s", price="price", qty=None, as_float=True, threads=threads)
        assert np.array_equal(gf["ts"].view(np.int64), ref_f["ts"])
        for k in ("open", "high", "low", "close", "count"):
            assert np.array_equal(gf[k], ref_f[k])
        assert np.all(gf["volume"] == 0.0)


def test_ohlcv_adversarial_wide_span_lconst_bounded_ram(tmp_path) -> None:
    """Axis 1 #1 regression: a tiny (~15 KiB) crafted L_CONST all-null-price file claiming ~21M rows across
    min_ts=0..100,000,000ms queried at interval=1ms MUST cap init_est (<= 65536 bars/chunk) and stay under
    bounded RSS instead of allocating ~2 GiB upfront."""
    blk_rows = 65_536
    n_blocks = 320  # 20,971,520 total rows across 320 tiny L_CONST blocks!
    # Build two tiny template blocks via capi.write: block_lo (ts=0, all-null price) & block_hi (ts=100_000_000, all-null price)
    sch = capi.schema([
        dict(name="ts", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_RAW),
        dict(name="price", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_RAW, flags=capi.C.AURA_COL_NULLABLE),
        dict(name="qty", kind=capi.C.AURA_KIND_INT64, op=capi.C.AURA_OP_RAW),
    ], block_target=blk_rows, ts_column=0)
    sch.columns[0].logical.type = 14  # AURA_T_TIMESTAMP
    sch.columns[0].logical.unit = 1   # AURA_UNIT_MS

    ts_lo = np.zeros(blk_rows, np.int64)
    ts_hi = np.full(blk_rows, 100_000_000, np.int64)
    px_z = np.zeros(blk_rows, np.int64)
    px_nl = np.ones(blk_rows, np.uint8)
    qt_o = np.ones(blk_rows, np.int64)
    rc, two_blk, _ = capi.write(sch, [
        (blk_rows, 0, None, [(ts_lo, None, False), (px_z, px_nl, False), (qt_o, None, False)]),
        (blk_rows, 0, None, [(ts_hi, None, False), (px_z, px_nl, False), (qt_o, None, False)]),
    ])
    assert rc == 0, rc

    cf = capi.parse(two_blk, 0)
    b_lo = cf["blocks"][0]
    b_hi = cf["blocks"][1]
    cf["blocks"] = [
        dict(b_lo, bytes=bytearray(b_lo["bytes"]), pr=blk_rows, cr=0, min_ts=0, span=0)
        for _ in range(n_blocks - 1)
    ] + [dict(b_hi, bytes=bytearray(b_hi["bytes"]), pr=blk_rows, cr=0, min_ts=100_000_000, span=0)]
    crafted = capi.build(cf)
    assert len(crafted) < 32_768, f"expected tiny crafted file, got {len(crafted)} bytes"

    p = tmp_path / "adv_wide_null_21m.aura"
    p.write_bytes(crafted)

    # Measure isolated child RSS to prove upfront allocation is strictly capped (unfixed allocates ~2.0 GiB!).
    code = (
        "import resource, sys, aura\n"
        "res = aura.ohlcv(sys.argv[1], '1ms', price='price', qty='qty', as_float=False, threads=1)\n"
        "ru = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss\n"
        "rss_mib = ru / (1024 * 1024) if sys.platform == 'darwin' else ru / 1024\n"
        "print(f'{len(res[\"ts\"])} {rss_mib:.2f}')\n"
    )
    proc = subprocess.run(
        [sys.executable, "-c", code, str(p)],
        env=dict(os.environ),
        capture_output=True,
        text=True,
        check=True,
    )
    bars_s, rss_s = proc.stdout.strip().split()
    assert int(bars_s) == 0, f"expected 0 bars on all-null prices, got {bars_s}"
    assert float(rss_s) < 256.0, f"OHLCV upfront RAM cap breached: peak RSS = {rss_s} MiB (expected << 256 MiB)"
