"""Tests for Format 1.2 (v13) per-block key statistics (AURA_COL_KEY_STATS) and where= block pruning."""
from __future__ import annotations

import struct
import zlib
from pathlib import Path
from typing import Any

import numpy as np
import pyarrow as pa
import pytest

import aura
import capi


def _corrupt_block_byte(raw: bytes, block_idx: int) -> bytes:
    """Flip one byte inside block `block_idx` without touching its header/footer CRCs."""
    f = capi.File(raw, verify=1)
    assert f.rc == 0
    try:
        ptr = capi.L.aura_file_block_info(f.f, block_idx)
        assert ptr
        off = int(ptr.contents.offset)
        ln = int(ptr.contents.len)
        assert ln > 4
    finally:
        f.close()
    buf = bytearray(raw)
    buf[off + ln // 2] ^= 0xFF
    return bytes(buf)


def _rewrite_footer_crc(buf: bytearray) -> bytes:
    """Recompute trailer footer_crc32 over [dict_offset, len - 32)."""
    tr_off = len(buf) - 32
    dict_off = struct.unpack_from("<Q", buf, tr_off + 8)[0]
    crc = zlib.crc32(buf[dict_off:tr_off]) & 0xFFFFFFFF
    struct.pack_into("<I", buf, tr_off + 20, crc)
    return bytes(buf)


def _rewrite_header_crc(buf: bytearray) -> bytes:
    """Recompute header_crc32 over prefix[0..12] + header[528..528+hlen]."""
    hlen = struct.unpack_from("<I", buf, 8)[0]
    crc = zlib.crc32(buf[528:528 + hlen], zlib.crc32(buf[:12])) & 0xFFFFFFFF
    struct.pack_into("<I", buf, 12, crc)
    return bytes(buf)


def _directory_slice(raw: bytes) -> tuple[int, int]:
    tr_off = len(raw) - 32
    idx_off = struct.unpack_from("<Q", raw, tr_off)[0]
    adir_len = struct.unpack_from("<I", raw, tr_off + 24)[0]
    return idx_off, tr_off - adir_len


def _blocks_read_count(raw: bytes, col: str, val: Any) -> int:
    """Call aura_read directly and inspect aura_result_blocks."""
    f = capi.File(raw, verify=1)
    assert f.rc == 0
    try:
        opt = capi.C.AuraReadOptionsC()
        opt.verify_crc = 1
        opt.nthreads = 1
        pred = capi.C.AuraPredicateC()
        cname = col.encode("utf-8")
        pred.column = cname
        v = capi.C.AuraValueC()
        if val is None:
            v.kind = capi.C.AURA_V_NULL
        elif isinstance(val, str):
            b = val.encode("utf-8")
            v.kind = capi.C.AURA_V_TEXT
            v.text = b
            v.len = len(b)
        else:
            v.kind = capi.C.AURA_V_INT
            v.i = int(val)
        pred.values = capi.C.POINTER(capi.C.AuraValueC)(v)
        pred.nvalues = 1
        opt.where = capi.C.POINTER(capi.C.AuraPredicateC)(pred)
        opt.nwhere = 1
        res = capi.C.c_void_p()
        rc = capi.L.aura_read(f.f, capi.byref(opt), capi.byref(res))
        assert rc == 0
        try:
            b0, b1 = capi.C.c_int64(), capi.C.c_int64()
            capi.L.aura_result_blocks(res, capi.byref(b0), capi.byref(b1))
            return int(b1.value - b0.value)
        finally:
            capi.L.aura_result_free(res)
    finally:
        f.close()


# ---------------------------------------------------------------------------- deterministic block-skipping proof
def test_key_stats_skips_corrupted_nonmatching_blocks_text_and_int() -> None:
    """Core proof that fails without key stats: corrupt block 0 and verify where= on a key in block 5
    succeeds with verify_crc=True ONLY when key= is stated, both for read() and scan()."""
    n_syms = 80
    per_sym = 32
    n = n_syms * per_sym
    ts = np.arange(n, dtype=np.int64) * 1_000_000
    syms = [f"SYM_{i // per_sym:03d}" for i in range(n)]
    sym_ids = np.array([i // per_sym for i in range(n)], dtype=np.int64)
    vals = np.arange(n, dtype=np.float64) * 0.25
    tbl = pa.table({"ts": ts, "sym": syms, "sym_id": sym_ids, "val": vals})

    with_key = aura.write_bytes(tbl, block_size=256, key=["sym", "sym_id"])
    no_key = aura.write_bytes(tbl, block_size=256)

    assert with_key[4] == 13
    assert no_key[4] == 11
    assert aura.info(with_key)["key_columns"] == ["sym", "sym_id"]
    assert "key_columns" not in aura.info(no_key)
    assert "format 1.2 (v13)" in aura.info(with_key)["notes"]
    assert "format 1.0 (v11)" in aura.info(no_key)["notes"]
    assert aura.info(with_key)["blocks"] == 10

    # Block 5 holds SYM_040..SYM_047 (sym_id 40..47)
    assert _blocks_read_count(with_key, "sym", "SYM_042") == 1
    assert _blocks_read_count(with_key, "sym_id", 42) == 1
    assert _blocks_read_count(with_key, "sym", "SYM_999") == 0
    assert _blocks_read_count(with_key, "sym_id", 999) == 0
    # Without key stats, all 10 blocks are examined
    assert _blocks_read_count(no_key, "sym", "SYM_042") == 10

    bad_with_key = _corrupt_block_byte(with_key, 0)
    bad_no_key = _corrupt_block_byte(no_key, 0)

    # Without key stats, querying block 5 still trips block 0's CRC error
    with pytest.raises(aura.AuraError):
        aura.read(bad_no_key, where={"sym": "SYM_042"}, verify_crc=True)
    with pytest.raises(aura.AuraError):
        list(aura.scan(bad_no_key, where={"sym": "SYM_042"}, verify_crc=True))

    # With key stats, block 0 is skipped completely before CRC check / decode!
    for wpred in ({"sym": "SYM_042"}, {"sym_id": 42}):
        for threads in (1, 3):
            got = aura.read(bad_with_key, where=wpred, verify_crc=True, threads=threads)
            assert len(got["ts"]) == per_sym
            assert set(got["sym"].tolist()) == {"SYM_042"}
            assert np.all(got["sym_id"] == 42)
            scanned = list(aura.scan(bad_with_key, where=wpred, verify_crc=True, threads=threads))
            assert len(scanned) == 1
            assert np.array_equal(scanned[0]["ts"], got["ts"])
            assert np.array_equal(scanned[0]["val"], got["val"])

    # Non-existent key touches zero blocks (even with block 0 corrupted)
    empty = aura.read(bad_with_key, where={"sym": "NO_SUCH_SYM"}, verify_crc=True)
    assert len(empty["ts"]) == 0
    assert list(aura.scan(bad_with_key, where={"sym": "NO_SUCH_SYM"}, verify_crc=True)) == []

    # Querying a key actually inside corrupted block 0 MUST fail with CRC error
    with pytest.raises(aura.AuraError):
        aura.read(bad_with_key, where={"sym": "SYM_001"}, verify_crc=True)
    with pytest.raises(aura.AuraError):
        list(aura.scan(bad_with_key, where={"sym": "SYM_001"}, verify_crc=True))


# ---------------------------------------------------------------------------- set vs range mode & nulls
def test_key_stats_set_boundary_range_nulls_and_all_null_blocks() -> None:
    """Exercise exact set (1..32 distinct), >32 range mode (33 and 60 distinct), mixed nulls, and all-null blocks."""
    # Block 0 (64 rows): exactly 32 distinct values (boundary of set mode)
    # Block 1 (64 rows): 33 distinct values (triggers range mode)
    # Block 2 (64 rows): 2 distinct values + nulls
    # Block 3 (64 rows): all null
    # Block 4 (64 rows): 60 distinct values + nulls (range mode + has_null)
    syms: list[str | None] = []
    ints: list[int | None] = []
    for i in range(64):
        syms.append(f"A{i % 32:02d}")
        ints.append(-1000 + (i % 32) * 10)
    for i in range(64):
        syms.append(f"B{i % 33:02d}")
        ints.append(1000 + (i % 33) * 10)
    for i in range(64):
        if i % 3 == 0:
            syms.append(None)
            ints.append(None)
        else:
            syms.append("C00" if i % 2 else "C01")
            ints.append(5000 if i % 2 else 5005)
    for i in range(64):
        syms.append(None)
        ints.append(None)
    for i in range(64):
        if i == 0:
            syms.append(None)
            ints.append(None)
        else:
            syms.append(f"D{i % 60:02d}")
            ints.append(10000 + (i % 60))

    n = len(syms)
    tbl = pa.table({
        "ts": np.arange(n, dtype=np.int64),
        "sym": pa.array(syms, type=pa.string()),
        "k": pa.array(ints, type=pa.int64()),
        "v": np.arange(n, dtype=np.int64) * 3,
    })
    raw = aura.write_bytes(tbl, block_size=64, key=["sym", "k"])
    assert raw[4] == 13
    assert aura.info(raw)["blocks"] == 5

    # Exact set mode skips holes inside [min, max]!
    # Block 0 has -1000, -990, ..., -690 (step 10), so -995 is inside [min, max] but NOT in exact set!
    assert _blocks_read_count(raw, "k", -995) == 0
    assert _blocks_read_count(raw, "k", -990) == 1
    # Block 2 has {5000, 5005, None}: 5002 is inside [5000, 5005] but exact set skips it!
    assert _blocks_read_count(raw, "k", 5002) == 0
    assert _blocks_read_count(raw, "k", 5005) == 1
    # Range mode (block 1: 1000..1320 step 10): 1005 is inside [1000, 1320] so block 1 is checked (and returns 0 rows)
    assert _blocks_read_count(raw, "k", 1005) == 1
    assert len(aura.read(raw, where={"k": 1005})["ts"]) == 0
    # Outside block 1's range (e.g. 2000) skips block 1 and every other block!
    assert _blocks_read_count(raw, "k", 2000) == 0

    # Null queries match ONLY blocks 2, 3, 4 (blocks 0 and 1 have has_null=0!)
    assert _blocks_read_count(raw, "sym", None) == 3
    assert _blocks_read_count(raw, "k", None) == 3

    # Verify bit-exact parity against unfiltered reference for a wide set of queries
    full = aura.read(raw)
    queries = [
        {"sym": "A00"},
        {"sym": "A31"},
        {"sym": "B32"},
        {"sym": "C00"},
        {"sym": "D59"},
        {"sym": "MISSING"},
        {"sym": None},
        {"sym": ["A05", "C01", None]},
        {"k": -1000},
        {"k": -995},
        {"k": 1010},
        {"k": 5005},
        {"k": 10055},
        {"k": None},
        {"k": [-1000, 5005, None]},
        {"sym": "C00", "k": 5000},
        {"sym": "C00", "k": 5005},  # matches block 2 on both cols individually, 0 rows
        {"sym": "A00", "k": 5000},  # block 0 matches sym only, block 2 matches k only -> 0 blocks!
    ]
    for q in queries:
        got_r = aura.read(raw, where=q, as_arrow=True)
        got_s_batches = list(aura.scan(raw, where=q, as_arrow=True))
        got_s = pa.Table.from_batches(got_s_batches, schema=got_r.schema) if got_s_batches else got_r.slice(0, 0)
        assert got_r.equals(got_s), f"read vs scan mismatch for {q}"

        # Compare against naive Python filter on full table
        keep = np.ones(n, dtype=bool)
        for col, target in q.items():
            targets = target if isinstance(target, list) else [target]
            arr = tbl.column(col).to_pylist()
            keep &= np.array([x in targets for x in arr], dtype=bool)
        expected = tbl.filter(pa.array(keep))
        assert got_r.equals(expected), f"mismatch vs reference for {q}"

    # Corrupt blocks 0 and 1, verify null query still succeeds!
    bad01 = _corrupt_block_byte(_corrupt_block_byte(raw, 0), 1)
    got_nulls = aura.read(bad01, where={"sym": None}, verify_crc=True)
    assert len(got_nulls["ts"]) == sum(x is None for x in syms)


# ---------------------------------------------------------------------------- all supported types & extremes
def test_key_stats_integer_extremes_uint64_dates_binary_and_text_forms() -> None:
    """Cover signed INT64_MIN/INT64_MAX, UINT64_MAX (>2^63), date/time/duration, binary, fixed_binary,
    and numeric-looking strings (which must use dictionary storage instead of AURA_TEXT_INT)."""
    i64_min = -(1 << 63)
    i64_max = (1 << 63) - 1
    u64_hi = (1 << 63) + 12345
    u64_max = (1 << 64) - 1

    # 3 blocks of 40 rows each
    i64_col = [i64_min, -1, 0] * 13 + [i64_min] + [1, 2, 3] * 13 + [1] + [i64_max - 1, i64_max] * 20
    u64_col = [0, 1] * 20 + [u64_hi, u64_hi + 1] * 20 + [u64_max - 1, u64_max] * 20
    i8_col = [-128, -1] * 20 + [0, 1] * 20 + [126, 127] * 20
    d32_col = [1000] * 40 + [2000] * 40 + [3000] * 40
    # Numeric strings that would normally trigger AURA_TEXT_INT if not marked as key
    num_str = [f"{100000 + (i // 40) * 100 + (i % 5)}" for i in range(120)]
    bin_col = [f"bin_{i // 40}_{i % 3}".encode() for i in range(120)]
    fbin20 = [f"FB{i // 40:02d}_{i % 4:02d}".encode().ljust(20, b"_") for i in range(120)]

    tbl = pa.table({
        "ts": np.arange(120, dtype=np.int64),
        "i64": pa.array(i64_col, pa.int64()),
        "u64": pa.array(u64_col, pa.uint64()),
        "i8": pa.array(i8_col, pa.int8()),
        "d32": pa.array(d32_col, pa.date32()),
        "num_str": pa.array(num_str, pa.string()),
        "bin": pa.array(bin_col, pa.binary()),
        "fbin20": pa.array(fbin20, pa.binary(20)),
    })
    raw = aura.write_bytes(tbl, block_size=40, key=["i64", "u64", "i8", "d32", "num_str", "bin", "fbin20"])
    assert raw[4] == 13
    assert aura.read(raw, as_arrow=True).equals(tbl)

    # Verify exact block pruning on each key column (including extreme 64-bit signed/unsigned bounds)
    assert _blocks_read_count(raw, "i64", i64_min) == 1
    assert _blocks_read_count(raw, "i64", i64_max) == 1
    assert _blocks_read_count(raw, "i8", -128) == 1
    assert _blocks_read_count(raw, "i8", 127) == 1
    assert _blocks_read_count(raw, "num_str", "100202") == 1
    assert _blocks_read_count(raw, "num_str", "999999") == 0

    # Corrupt block 0 and verify reads hitting block 2 succeed across every type!
    bad0 = _corrupt_block_byte(raw, 0)
    assert len(aura.read(bad0, where={"i64": i64_max}, verify_crc=True)["ts"]) == 20
    assert len(aura.read(bad0, where={"u64": u64_max}, verify_crc=True)["ts"]) == 20
    assert len(aura.read(bad0, where={"i8": 127}, verify_crc=True)["ts"]) == 20
    assert len(aura.read(bad0, where={"d32": 3000}, verify_crc=True)["ts"]) == 40
    assert len(aura.read(bad0, where={"num_str": "100202"}, verify_crc=True)["ts"]) == 8
    assert len(aura.read(bad0, where={"bin": b"bin_2_1"}, verify_crc=True)["ts"]) == 13
    assert len(aura.read(bad0, where={"fbin20": b"FB02_03".ljust(20, b"_")}, verify_crc=True)["ts"]) == 10


def test_key_stats_with_time_window_and_streaming_parallel_waves(tmp_path: Path) -> None:
    """Verify streaming Writer (including parallel multi-block waves) + start=/end= combined with where=."""
    path = tmp_path / "streamed.aura"
    n_blocks = 12
    bs = 128
    with aura.Writer(path, block_size=bs, key="sym", relations={"sym": ["plain", "key"]}) as w:
        # Write 12 blocks in 3 waves of 4 blocks (triggers parallel write_worker!)
        for wave in range(3):
            rows = 4 * bs
            base = wave * rows
            ts = np.arange(base, base + rows, dtype=np.int64) * 10
            sym = [f"S{(base + i) // bs:02d}" for i in range(rows)]
            val = np.arange(base, base + rows, dtype=np.int64)
            w.write({"ts": ts, "sym": sym, "val": val})

    raw = path.read_bytes()
    assert raw[4] == 13
    assert aura.info(raw)["blocks"] == n_blocks
    assert _blocks_read_count(raw, "sym", "S07") == 1

    bad0 = _corrupt_block_byte(raw, 0)
    # Time window spanning blocks 5..9 intersected with sym="S07" (block 7)
    got = aura.read(bad0, start=5 * bs * 10, end=10 * bs * 10 - 1, where={"sym": "S07"}, verify_crc=True)
    assert len(got["ts"]) == bs
    assert np.all(got["val"] == np.arange(7 * bs, 8 * bs))
    # Disjoint time window and key -> 0 rows and block 0 untouched
    empty = aura.read(bad0, start=2 * bs * 10, end=3 * bs * 10 - 1, where={"sym": "S07"}, verify_crc=True)
    assert len(empty["ts"]) == 0


# ---------------------------------------------------------------------------- saved plan, book, join, repair
def test_key_stats_saved_plan_roundtrip() -> None:
    n = 160
    tbl = pa.table({
        "ts": np.arange(n, dtype=np.int64),
        "sym": [f"K{i // 40}" for i in range(n)],
        "v": np.arange(n, dtype=np.float64),
    })
    raw = aura.write_bytes(tbl, block_size=40, key="sym")
    plan_txt = aura.plan(raw)
    assert "version=13" in plan_txt
    assert "key_stats" in plan_txt

    rewritten = aura.write_bytes(tbl, plan=plan_txt)
    assert rewritten == raw
    assert _blocks_read_count(rewritten, "sym", "K2") == 1


def test_key_stats_order_book_message_column_and_plan() -> None:
    """Order book with key= on a message column skips blocks cleanly and preserves key_stats in saved book plans."""
    ts, side, px, qty, snap, feed = [], [], [], [], [], []
    for m in range(120):
        f_name = f"FEED_{m // 20}"
        for s, p in ((0, 100), (1, 101)):
            ts.append(1000 + m)
            side.append(s)
            px.append(p)
            qty.append(10 + (m % 5))
            snap.append(m % 20 == 0)
            feed.append(f_name)
    tbl = pa.table({
        "ts": pa.array(ts, pa.int64()),
        "side": pa.array(side, pa.int8()),
        "price": pa.array(px, pa.int64()),
        "qty": pa.array(qty, pa.int64()),
        "is_snapshot": pa.array(snap, pa.bool_()),
        "feed": pa.array(feed, pa.string()),
    })
    raw = aura.write_book(
        None, tbl, ts="ts", side="side", price="price", qty="qty", snapshot="is_snapshot",
        side_values=(0, 1), message_columns=["feed"], block_size=20, key="feed",
    )
    assert raw[4] == 13
    assert aura.info(raw)["blocks"] == 6
    assert aura.info(raw)["key_columns"] == ["feed"]

    bad0 = _corrupt_block_byte(raw, 0)
    got = aura.read(bad0, where={"feed": "FEED_4"}, verify_crc=True)
    assert len(got["ts"]) == 40
    assert set(got["feed"].tolist()) == {"FEED_4"}
    scanned = list(aura.scan(bad0, where={"feed": "FEED_4"}, verify_crc=True))
    assert len(scanned) == 1

    # Saved book plan preserves key_stats (also via streaming BookWriter)
    p = aura.plan(raw)
    assert "key_stats" in p
    w = aura.BookWriter(None, plan=p)
    w.write(tbl.slice(0, 120))
    w.write(tbl.slice(120))
    streamed = w.finish()
    assert streamed is not None
    assert streamed[4] == 13
    assert aura.info(streamed)["key_columns"] == ["feed"]
    assert aura.read(streamed, as_arrow=True).equals(tbl)

    # Level column as key must be rejected cleanly
    with pytest.raises((aura.AuraError, ValueError)):
        aura.write_book(
            None, tbl, ts="ts", side="side", price="price", qty="qty", snapshot="is_snapshot",
            side_values=(0, 1), message_columns=["feed"], key="price",
        )


def test_key_stats_join_and_repair(tmp_path: Path) -> None:
    """Verify aura.join (both byte-copy and dict-recoding, and mixed key/no-key) and aura.repair
    (directory-intact and truncated-footer scan) preserve and rebuild key statistics."""
    t1 = pa.table({"ts": np.arange(0, 80, dtype=np.int64), "sym": ["AAA"] * 40 + ["BBB"] * 40, "v": np.arange(80)})
    t2_same = pa.table({"ts": np.arange(80, 160, dtype=np.int64), "sym": ["AAA"] * 40 + ["CCC"] * 40, "v": np.arange(80, 160)})
    t2_diff = pa.table({"ts": np.arange(80, 160, dtype=np.int64), "sym": ["DDD"] * 40 + ["AAA"] * 40, "v": np.arange(80, 160)})

    p1 = tmp_path / "p1.aura"
    p2s = tmp_path / "p2s.aura"
    p2d = tmp_path / "p2d.aura"
    p2nokey = tmp_path / "p2nokey.aura"
    aura.write(p1, t1, block_size=40, key="sym")
    aura.write(p2s, t2_same, block_size=40, key="sym")
    aura.write(p2d, t2_diff, block_size=40, key="sym")
    aura.write(p2nokey, t2_diff, block_size=40)

    # 1. Join fast path (identical dicts -> byte copy)
    j_fast = aura.join(None, [p1, p2s])
    assert j_fast is not None and j_fast[4] == 13
    assert _blocks_read_count(j_fast, "sym", "CCC") == 1
    bad0 = _corrupt_block_byte(j_fast, 0)
    assert len(aura.read(bad0, where={"sym": "CCC"}, verify_crc=True)["ts"]) == 40

    # 2. Join recode path (different dict order -> remapped IDs & recomputed key stats)
    j_recode = aura.join(None, [p1, p2d])
    assert j_recode is not None and j_recode[4] == 13
    assert _blocks_read_count(j_recode, "sym", "DDD") == 1
    assert _blocks_read_count(j_recode, "sym", "BBB") == 1
    # "AAA" lives in blocks 0 and 3; corrupt middle blocks 1 & 2 and verify they are skipped!
    bad12 = _corrupt_block_byte(_corrupt_block_byte(j_recode, 1), 2)
    assert len(aura.read(bad12, where={"sym": "AAA"}, verify_crc=True)["ts"]) == 80
    assert len(list(aura.scan(bad12, where={"sym": "AAA"}, verify_crc=True))) == 2
    bad0_r = _corrupt_block_byte(j_recode, 0)
    assert len(aura.read(bad0_r, where={"sym": "DDD"}, verify_crc=True)["ts"]) == 40

    # 3. Join mixed (one with key_stats, one without -> unified file gets key_stats on all blocks)
    j_mixed = aura.join(None, [p2nokey, p1])
    assert j_mixed is not None and j_mixed[4] == 13
    assert aura.info(j_mixed)["key_columns"] == ["sym"]
    assert _blocks_read_count(j_mixed, "sym", "BBB") == 1

    # 4. Repair (directory intact): corrupt block 1, repair drops it and keeps valid key stats on kept blocks
    corrupt_path = tmp_path / "corrupt.aura"
    corrupt_path.write_bytes(_corrupt_block_byte(j_recode, 1))
    rep = aura.repair(corrupt_path, None)
    assert not rep["scanned"]
    assert rep["blocks_kept"] == 3 and rep["blocks_dropped"] == 1
    repaired = rep["data"]
    assert repaired[4] == 13
    assert _blocks_read_count(repaired, "sym", "DDD") == 1
    assert _blocks_read_count(repaired, "sym", "BBB") == 0

    # 5. Repair (scan mode — truncated footer on integer-key file): reconstructs key stats from blocks!
    ti = pa.table({"ts": np.arange(160, dtype=np.int64), "kid": np.repeat([10, 20, 30, 40], 40)})
    int_bytes = aura.write_bytes(ti, block_size=40, key="kid")
    trunc_path = tmp_path / "trunc.aura"
    trunc_path.write_bytes(int_bytes[:-20])
    rep_scan = aura.repair(trunc_path, None)
    assert rep_scan["scanned"]
    assert rep_scan["blocks_kept"] == 4
    repaired_int = rep_scan["data"]
    assert repaired_int[4] == 13
    assert _blocks_read_count(repaired_int, "kid", 30) == 1
    assert len(aura.read(_corrupt_block_byte(repaired_int, 0), where={"kid": 30}, verify_crc=True)["ts"]) == 40


# ---------------------------------------------------------------------------- invalid requests & hostile inputs
def test_key_stats_invalid_columns_rejected() -> None:
    tbl = pa.table({
        "ts": np.arange(16, dtype=np.int64),
        "f64": np.linspace(1.0, 2.0, 16),
        "f32": pa.array(np.linspace(1.0, 2.0, 16, dtype=np.float32), pa.float32()),
        "b": [True, False] * 8,
        "fb16": pa.array([b"0123456789abcdef"] * 16, pa.binary(16)),
        **{f"k{i}": np.arange(16, dtype=np.int64) for i in range(9)},
    })
    for bad_col in ("f64", "f32", "b", "fb16", "does_not_exist"):
        with pytest.raises((aura.AuraError, ValueError)):
            aura.write_bytes(tbl, key=bad_col)
    # More than 8 key columns rejected
    with pytest.raises((aura.AuraError, ValueError)):
        aura.write_bytes(tbl, key=[f"k{i}" for i in range(9)])
    # Non-string key argument rejected cleanly
    with pytest.raises(TypeError):
        aura.write_bytes(tbl, key=b"k0")  # type: ignore[arg-type]


def test_key_stats_hostile_files_rejected() -> None:
    """Reader never trusts a file: every malformed version/tag/count/overflow/dict-id/truncated directory fails."""
    # Non-nullable string key (single block of 40 rows, 2 values -> tag byte at end of block 0 entry)
    tbl_nn = pa.table({"ts": np.arange(40, dtype=np.int64), "sym": ["AA", "BB"] * 20})
    raw = aura.write_bytes(tbl_nn, block_size=40, key="sym")
    assert raw[4] == 13

    AURA_ERR_CORRUPT = -4
    AURA_ERR_PLAN = -12
    # 1. Downgrade version byte 13 -> 12 or 11 (with valid header CRC) -> AURA_ERR_CORRUPT
    for old_v in (11, 12):
        b = bytearray(raw)
        b[4] = old_v
        mut = _rewrite_header_crc(b)
        f = capi.File(mut, verify=1)
        try:
            assert f.rc == AURA_ERR_CORRUPT
        finally:
            f.close()

    # Locate the tag byte of block 0's key_stats entry inside the block directory.
    # For a single-block flat file with 1 key column of 2 values (ids 0, 1 -> gap 0):
    # the key_stats record is 3 bytes at the end of the directory: [tag=0x08, v0=0x00, gap=0x00].
    idx_off, dir_end = _directory_slice(raw)
    tag_pos = dir_end - 3
    assert raw[tag_pos] == (2 << 2)
    assert raw[tag_pos + 1] == 0 and raw[tag_pos + 2] == 0

    def _expect_corrupt(mut: bytearray) -> None:
        data = _rewrite_footer_crc(mut)
        f = capi.File(data, verify=1)
        try:
            assert f.rc == AURA_ERR_CORRUPT
        finally:
            f.close()

    # 2. has_null=1 on non-nullable column
    m = bytearray(raw)
    m[tag_pos] |= 0x01
    _expect_corrupt(m)

    # 3. is_range=1 with count != 0
    m = bytearray(raw)
    m[tag_pos] = (1 << 2) | 0x02
    _expect_corrupt(m)

    # 4. is_range=0 with count > 32 (e.g. 33)
    m = bytearray(raw)
    m[tag_pos] = (33 << 2)
    _expect_corrupt(m)

    # 5. tag == 0 on non-empty block (parent_rows == 40)
    m = bytearray(raw)
    del m[tag_pos + 1:dir_end]
    m[tag_pos] = 0
    _expect_corrupt(m)

    # 6. Out-of-range dict id (>= str_count == 2) in set mode
    m = bytearray(raw)
    m[tag_pos + 2] = 5  # v1 = 0 + 5 + 1 = 6 >= 2
    _expect_corrupt(m)

    # 7. Out-of-range dict id in range mode
    m = bytearray(raw)
    m[tag_pos] = 0x02  # is_range=1, count=0
    m[tag_pos + 1] = 0
    m[tag_pos + 2] = 2  # hi = 0 + 2 = 2 >= str_count (2)
    _expect_corrupt(m)

    # 8. Truncated key stats (drop last byte)
    m = bytearray(raw)
    del m[dir_end - 1]
    _expect_corrupt(m)

    # 9. Unsigned 64-bit range overflow (lo = UINT64_MAX, span = 1)
    tbl_u = pa.table({"ts": np.arange(40, dtype=np.int64), "u": pa.array(np.arange(40, dtype=np.uint64), pa.uint64())})
    raw_u = aura.write_bytes(tbl_u, block_size=40, key="u")
    idx_u, end_u = _directory_slice(raw_u)
    # Block has 40 distinct values -> range mode: [tag=0x02, lo=0x00, span=39]
    assert raw_u[end_u - 3] == 0x02
    m = bytearray(raw_u)
    # Replace [lo=0, span=39] with [lo=UINT64_MAX (10-byte varint), span=1]
    u64_max_uv = bytes([0xFF] * 9 + [0x01])
    m[end_u - 2:end_u] = u64_max_uv + b"\x01"
    _expect_corrupt(m)

    # 10. Saved plan bytes claiming version 12 with AURA_COL_KEY_STATS -> AURA_ERR_PLAN
    f = capi.File(raw, verify=1)
    assert f.rc == 0
    try:
        pptr, plen = capi.C.c_void_p(), capi.C.c_int64()
        assert capi.L.aura_file_plan(f.f, capi.byref(pptr), capi.byref(plen)) == 0
        pbytes = bytearray(capi.ctypes.string_at(pptr, plen.value))
        capi.L.aura_free(pptr)
    finally:
        f.close()
    assert pbytes[4] == 13
    pbytes[4] = 12
    tptr = capi.C.c_void_p()
    rc = capi.L.aura_plan_text(bytes(pbytes), len(pbytes), capi.byref(tptr))
    assert rc == AURA_ERR_PLAN
