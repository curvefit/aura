"""Repairing damaged files (aura.repair; docs/SPEC.md 3.13): what can be read is written as a new file, nothing is
invented."""

from __future__ import annotations

import os
import subprocess
import sys
import textwrap

import numpy as np
import pyarrow as pa
import pytest

import aura
import capi
from conftest import assert_tables_identical
from test_book_stream import ROLES, flat_book


def numbers(n: int = 200000) -> pa.Table:
    rng = np.random.default_rng(3)
    return pa.table({"ts": np.arange(n, dtype=np.int64), "px": np.round(100 + rng.random(n), 2),
                     "qty": rng.integers(1, 9, n)})


def blocks_of(path) -> list[dict]:
    """The directory of a file: per block its offset and length"""
    f = capi.File(open(path, "rb").read())
    assert f.rc == 0
    out = []
    for b in range(capi.L.aura_file_num_blocks(f.f)):
        bi = capi.L.aura_file_block_info(f.f, b).contents
        out.append({"offset": bi.offset, "bytes": bi.len})
    f.close()
    return out


def test_a_damaged_block_is_dropped(tmp_path):
    t = numbers()
    p = str(tmp_path / "t.aura")
    aura.write(p, t, block_size=16384)
    raw = bytearray(open(p, "rb").read())
    blk = blocks_of(p)[3]
    raw[blk["offset"] + blk["bytes"] // 2] ^= 0x5A
    bad = str(tmp_path / "bad.aura")
    open(bad, "wb").write(bytes(raw))
    rep = aura.repair(bad, str(tmp_path / "fixed.aura"))
    assert not rep["scanned"] and rep["blocks_dropped"] == 1 and rep["rows_dropped"] == 16384
    got = aura.read_table(str(tmp_path / "fixed.aura"))
    keep = np.ones(t.num_rows, bool)
    keep[3 * 16384:4 * 16384] = False
    assert_tables_identical(got, t.filter(pa.array(keep)))


def cut_after_blocks(path) -> bytes:
    """The file's bytes up to the end of its last block (what a killed writer leaves, without its last partial block)"""
    b = blocks_of(path)
    end = b[-1]["offset"] + b[-1]["bytes"]
    return open(path, "rb").read()[:end]


def test_a_cut_file_gives_its_blocks(tmp_path):
    t = numbers()
    p = str(tmp_path / "t.aura")
    aura.write(p, t, block_size=16384)
    cut = str(tmp_path / "cut.aura")
    open(cut, "wb").write(cut_after_blocks(p) + b"\x07" * 100)  # and some bytes of a block it did not finish
    rep = aura.repair(cut, None)
    assert rep["scanned"] and rep["rows_kept"] == t.num_rows and rep["bytes_unread"] == 100
    assert_tables_identical(aura.read_table(rep["data"]), t)


def test_a_cut_file_with_text_cannot_give_its_text(tmp_path):
    t = numbers(50000).append_column("sym", pa.array(["A", "B"] * 25000))
    p = str(tmp_path / "t.aura")
    aura.write(p, t, block_size=16384)
    cut = str(tmp_path / "cut.aura")
    open(cut, "wb").write(cut_after_blocks(p))
    with pytest.raises(aura.AuraError, match="'sym'"):
        aura.repair(cut, None)


def test_a_damaged_directory_with_its_trailer(tmp_path):
    t = numbers(60000).append_column("sym", pa.array(["A", "B", "C"] * 20000))
    p = str(tmp_path / "t.aura")
    aura.write(p, t, block_size=16384)
    raw = bytearray(open(p, "rb").read())
    raw[-40] ^= 0xFF  # a byte of the directory: the footer's checksum fails, the trailer is whole
    bad = str(tmp_path / "bad.aura")
    open(bad, "wb").write(bytes(raw))
    rep = aura.repair(bad, None)
    assert rep["scanned"] and rep["rows_kept"] == t.num_rows
    assert_tables_identical(aura.read_table(rep["data"]), t)


def test_a_damaged_header_is_not_repaired(tmp_path):
    p = str(tmp_path / "t.aura")
    aura.write(p, numbers(1000))
    raw = bytearray(open(p, "rb").read())
    raw[600] ^= 0x01  # the plan text (covered by the header's checksum)
    open(p, "wb").write(bytes(raw))
    with pytest.raises(aura.AuraError, match="header"):
        aura.repair(p, None)


def test_the_file_a_killed_writer_leaves(tmp_path):
    # a streamed book, the writer killed before finish: its hidden temporary file holds the blocks it wrote
    t = flat_book(12000, 7)
    src = str(tmp_path / "src.parquet")
    import pyarrow.parquet as pq
    pq.write_table(t, src)
    target = str(tmp_path / "book.aura")
    code = textwrap.dedent(f"""
        import os, pyarrow.parquet as pq, aura
        roles = {ROLES!r}
        w = aura.BookWriter({target!r}, block_size=256, **roles)
        for b in pq.ParquetFile({src!r}).iter_batches(batch_size=5000):
            w.write(b)
        os._exit(0)  # killed: no finish
    """)
    subprocess.run([sys.executable, "-c", code], check=True, env=os.environ.copy())
    assert not os.path.exists(target)
    tmp = [f for f in os.listdir(tmp_path) if ".aura-tmp-" in f]
    assert len(tmp) == 1
    rep = aura.repair(str(tmp_path / tmp[0]), target)
    assert rep["scanned"] and rep["blocks_kept"] > 0
    got = aura.read_table(target)
    # what was recovered is the start of the table, row for row
    assert got.num_rows == rep["level_rows_kept"] and 0 < got.num_rows < t.num_rows
    assert_tables_identical(got, t.slice(0, got.num_rows))


def test_killed_writer_with_text_columns_is_repaired(tmp_path):
    # A killed streaming writer with text columns (low-card, growing high-card, nullable, all-null,
    # text-form with exceptions, and key_stats) recovers via the sibling <tmp>.dict journal.
    n = 60000
    syms = ["AAPL", "MSFT", "GOOG", "NVDA"]
    t = pa.table({
        "ts": pa.array(np.arange(n, dtype=np.int64)),
        "sym": pa.array([syms[(i // 3000) % len(syms)] for i in range(n)]),
        "tag": pa.array([f"batch_{i // 1000}_v{i % 7}" for i in range(n)]),
        "note": pa.array([None if i % 3 == 0 else f"n{i % 19}" for i in range(n)], type=pa.string()),
        "empty_txt": pa.array([None] * n, type=pa.string()),
        "oid": pa.array([f"ORD-{i:08d}" if i % 50 != 0 else f"EX-{i}" for i in range(n)]),
        "px": pa.array(np.arange(n, dtype=np.int64) * 5),
    })
    src = str(tmp_path / "src.parquet")
    import pyarrow.parquet as pq
    pq.write_table(t, src)

    # Normal finish leaves zero temporary or .dict files behind
    clean = str(tmp_path / "clean.aura")
    with aura.Writer(clean, block_size=2048, key=["sym"]) as w:
        for b in pq.ParquetFile(src).iter_batches(batch_size=3000):
            w.write(b)
    assert [f for f in os.listdir(tmp_path) if ".aura-tmp-" in f] == []
    assert_tables_identical(aura.read_table(clean), t)

    # Killed writer leaves <tmp> and <tmp>.dict; aura.repair recovers the exact flushed prefix
    target = str(tmp_path / "killed.aura")
    code = textwrap.dedent(f"""
        import os, pyarrow.parquet as pq, aura
        w = aura.Writer({target!r}, block_size=2048, discover=False, key=["sym"])
        for idx, b in enumerate(pq.ParquetFile({src!r}).iter_batches(batch_size=4000)):
            w.write(b)
            if idx == 9:
                os._exit(0)
    """)
    subprocess.run([sys.executable, "-c", code], check=True, env=os.environ.copy())
    assert not os.path.exists(target)
    tmps = sorted(f for f in os.listdir(tmp_path) if ".aura-tmp-" in f)
    assert len(tmps) == 2 and tmps[1] == tmps[0] + ".dict", tmps

    rep = aura.repair(str(tmp_path / tmps[0]), target)
    assert rep["scanned"] and rep["blocks_kept"] > 0 and 0 < rep["rows_kept"] < n
    got = aura.read_table(target)
    assert got.num_rows == rep["rows_kept"]
    assert_tables_identical(got, t.slice(0, got.num_rows))
    # Key-stats pruning also works on the repaired file
    sub = aura.read_table(target, where={"sym": "MSFT"})
    want_sub = t.slice(0, got.num_rows).filter(pa.compute.equal(t.slice(0, got.num_rows)["sym"], "MSFT"))
    assert_tables_identical(sub, want_sub)


def test_killed_book_writer_with_text_columns_is_repaired(tmp_path):
    # A killed BookWriter with text message columns and nullable level columns recovers bit-exact
    base = flat_book(12000, 7)
    n = base.num_rows
    # Message-constant text columns (grouped by ts) + nullable level column
    ts = base["ts"].cast(pa.int64()).to_numpy()
    ts0 = int(ts[0])
    feeds = []
    kinds = []
    oc = []
    f_names = ["feed_a", "feed_b", "feed_c"]
    for i in range(n):
        m = (int(ts[i]) - ts0) // 1000
        feeds.append(f_names[(m // 2) % len(f_names)])
        kinds.append("snap" if bool(base["is_snapshot"][i].as_py()) else "delta")
        oc.append(None if i % 4 == 0 else (i % 11) + 1)
    t = (
        base.append_column("feed", pa.array(feeds))
            .append_column("kind", pa.array(kinds))
            .append_column("order_count", pa.array(oc, type=pa.int64()))
    )
    src = str(tmp_path / "book_src.parquet")
    import pyarrow.parquet as pq
    pq.write_table(t, src)
    target = str(tmp_path / "book_text.aura")
    book_roles = {
        **ROLES,
        "message_columns": list(ROLES["message_columns"]) + ["feed", "kind"],
        "level_columns": list(ROLES["level_columns"]) + ["order_count"],
    }
    code = textwrap.dedent(f"""
        import os, pyarrow.parquet as pq, aura
        roles = {book_roles!r}
        w = aura.BookWriter(
            {target!r},
            block_size=256,
            **roles,
        )
        for b in pq.ParquetFile({src!r}).iter_batches(batch_size=5000):
            w.write(b)
        os._exit(0)
    """)
    subprocess.run([sys.executable, "-c", code], check=True, env=os.environ.copy())
    assert not os.path.exists(target)
    tmps = sorted(f for f in os.listdir(tmp_path) if ".aura-tmp-" in f)
    assert len(tmps) == 2 and tmps[1] == tmps[0] + ".dict", tmps

    rep = aura.repair(str(tmp_path / tmps[0]), target)
    assert rep["scanned"] and rep["blocks_kept"] > 0 and 0 < rep["level_rows_kept"] < n
    got = aura.read_table(target)
    assert got.num_rows == rep["level_rows_kept"]
    assert_tables_identical(got, t.slice(0, got.num_rows))
    # Depth query also works cleanly on the repaired book
    d = aura.read(target, depth=2)
    assert len(d["ts"]) == rep["rows_kept"]


def test_repair_dict_journal_damage_and_untrusted_inputs(tmp_path):
    # Produce a real killed writer temporary file + .dict journal with multiple delta records
    n = 40000
    t = pa.table({
        "ts": pa.array(np.arange(n, dtype=np.int64)),
        "sym": pa.array([f"S_{i // 500}" for i in range(n)]),
    })
    src = str(tmp_path / "src.parquet")
    import pyarrow.parquet as pq
    pq.write_table(t, src)
    target = str(tmp_path / "out.aura")
    code = textwrap.dedent(f"""
        import os, pyarrow.parquet as pq, aura
        w = aura.Writer({target!r}, block_size=1024, discover=False)
        for idx, b in enumerate(pq.ParquetFile({src!r}).iter_batches(batch_size=4000)):
            w.write(b)
            if idx == 6:
                os._exit(0)
    """)
    subprocess.run([sys.executable, "-c", code], check=True, env=os.environ.copy())
    tmps = sorted(f for f in os.listdir(tmp_path) if ".aura-tmp-" in f)
    assert len(tmps) == 2
    raw_tmp = open(tmp_path / tmps[0], "rb").read()
    raw_dict = open(tmp_path / tmps[1], "rb").read()

    # Full repair baseline
    rep_full = aura.repair(str(tmp_path / tmps[0]), None)
    assert rep_full["rows_kept"] > 4096

    # (a) Truncated / corrupted tail of .dict: recovers earlier blocks whose IDs were logged before the cut,
    # stops cleanly before any block referencing missing IDs, and never invents strings.
    trunc_tmp = str(tmp_path / "trunc.tmp")
    open(trunc_tmp, "wb").write(raw_tmp)
    cut_len = max(16, len(raw_dict) // 2)
    open(trunc_tmp + ".dict", "wb").write(raw_dict[:cut_len])
    rep_trunc = aura.repair(trunc_tmp, None)
    assert rep_trunc["scanned"] and 0 < rep_trunc["rows_kept"] < rep_full["rows_kept"]
    got_trunc = aura.read_table(rep_trunc["data"])
    assert_tables_identical(got_trunc, t.slice(0, rep_trunc["rows_kept"]))

    # Corrupt one byte near the end of the journal (invalid record CRC-32)
    flip_tmp = str(tmp_path / "flip.tmp")
    open(flip_tmp, "wb").write(raw_tmp)
    bad_tail = bytearray(raw_dict)
    bad_tail[-1] ^= 0xFF
    open(flip_tmp + ".dict", "wb").write(bytes(bad_tail))
    rep_flip = aura.repair(flip_tmp, None)
    assert rep_flip["scanned"] and 0 < rep_flip["rows_kept"] < rep_full["rows_kept"]
    assert_tables_identical(aura.read_table(rep_flip["data"]), t.slice(0, rep_flip["rows_kept"]))

    # (b) Mismatched header CRC in .dict: journal is ignored and repair refuses with missing-dict error
    bad_hdr_tmp = str(tmp_path / "bad_hdr.tmp")
    open(bad_hdr_tmp, "wb").write(raw_tmp)
    bad_hdr = bytearray(raw_dict)
    bad_hdr[8] ^= 0x01
    open(bad_hdr_tmp + ".dict", "wb").write(bytes(bad_hdr))
    with pytest.raises(aura.AuraError, match="'sym'"):
        aura.repair(bad_hdr_tmp, None)

    # (c) Crafted .dict with valid CRC-32 containing duplicate entries: refused cleanly (never writes invalid IDs)
    import struct, zlib
    dup_tmp = str(tmp_path / "dup.tmp")
    open(dup_tmp, "wb").write(raw_tmp)
    payload = b"\x03S_0\x03S_0"  # two identical strings with IDs 0 and 1
    rec_hdr = b"DR01" + struct.pack("<HIIQ", 1, 0, 2, len(payload))
    rec_crc = struct.pack("<I", zlib.crc32(rec_hdr + payload) & 0xFFFFFFFF)
    open(dup_tmp + ".dict", "wb").write(raw_dict[:16] + rec_hdr + payload + rec_crc)
    with pytest.raises(aura.AuraError, match="damaged"):
        aura.repair(dup_tmp, None)


@pytest.mark.skipif(not hasattr(os, "pathconf"), reason="needs the file system's name limit (POSIX pathconf)")
def test_text_file_with_a_name_too_long_for_its_journal_is_written(tmp_path):
    # The temporary name is the target's plus 27 bytes, the journal's 5 more: a name whose temporary file fits but
    # whose journal does not is still written (without a journal), as it was before journals.
    name_max = os.pathconf(tmp_path, "PC_NAME_MAX")
    base = "k" * (name_max - 27 - 6) + ".aura"  # temporary name: name_max - 1 bytes; journal: name_max + 4
    path = tmp_path / base
    t = pa.table({"ts": np.arange(100, dtype=np.int64), "sym": [f"S{i % 7}" for i in range(100)]})
    aura.write(path, t)
    assert_tables_identical(aura.read_table(path), t)
    assert sorted(os.listdir(tmp_path)) == [base]


def test_repair_order_book_corrupt_block0_recovers_without_cascading_drop(tmp_path):
    """Regression test for SPEC 7.4 cascading block-drop bug: when block 0 of an order book is damaged, later
    intact blocks carry resting levels (T > C) that exceed lim = C + min(0, 2^24). Repair must recode the
    initial post-drop block(s) cleanly so SPEC 7.4 holds, recover ALL intact blocks, and pass strict read/depth/replay."""
    rng = np.random.default_rng(2026)
    ts, side, px, qty, snap, seq = [], [], [], [], [], []
    # Message 0 (in block 0): deep snapshot resting 300 bid + 300 ask levels (600 resting levels total)
    for j in range(300):
        ts.append(0); side.append(0); px.append(round(500.0 - j * 0.1, 1)); qty.append(10 + (j % 7)); snap.append(True); seq.append(0)
    for j in range(300):
        ts.append(0); side.append(1); px.append(round(501.0 + j * 0.1, 1)); qty.append(10 + (j % 7)); snap.append(True); seq.append(0)
    # 600 subsequent delta messages (2 child rows each = 1200 rows across ~10 blocks of 64 messages = 128 child rows/block!)
    # Every block 1..N has T >= 600 > C = 128 (and even 4 consecutive blocks have w->tot_child < 600 - 128!)
    for m in range(1, 601):
        bp = round(500.0 - int(rng.integers(0, 20)) * 0.1, 1)
        ap = round(501.0 + int(rng.integers(0, 20)) * 0.1, 1)
        ts.append(m * 10); side.append(0); px.append(bp); qty.append(int(rng.integers(1, 50))); snap.append(False); seq.append(m)
        ts.append(m * 10); side.append(1); px.append(ap); qty.append(int(rng.integers(1, 50))); snap.append(False); seq.append(m)

    tab = pa.table({
        "ts": pa.array(ts, pa.int64()),
        "side": pa.array(side, pa.int8()),
        "price": pa.array(px, pa.float64()),
        "qty": pa.array(qty, pa.int64()),
        "is_snapshot": pa.array(snap, pa.bool_()),
        "seq": pa.array(seq, pa.int64()),
    })
    roles = dict(ts="ts", side="side", price="price", qty="qty", snapshot="is_snapshot",
                 side_values=(0, 1), message_columns=["seq"])
    src = str(tmp_path / "book.aura")
    aura.write_book(src, tab, block_size=64, **roles)
    blks = blocks_of(src)
    assert len(blks) >= 8

    # Count how many child rows were in block 0
    f0 = capi.File(open(src, "rb").read())
    assert f0.rc == 0
    blk0_child = capi.L.aura_file_block_info(f0.f, 0).contents.child_rows
    blk0_parent = capi.L.aura_file_block_info(f0.f, 0).contents.parent_rows
    f0.close()

    # Corrupt block 0 payload
    raw = bytearray(open(src, "rb").read())
    raw[blks[0]["offset"] + blks[0]["bytes"] // 2] ^= 0xFF
    bad = str(tmp_path / "book_corrupt0.aura")
    open(bad, "wb").write(bytes(raw))

    fixed = str(tmp_path / "book_fixed.aura")
    rep = aura.repair(bad, fixed)
    assert not rep["scanned"]
    assert rep["blocks_dropped"] == 1
    assert rep["blocks_kept"] == len(blks) - 1
    assert rep["rows_dropped"] == blk0_parent
    assert rep["level_rows_dropped"] == blk0_child
    assert rep["level_rows_kept"] == tab.num_rows - blk0_child

    # Strict read_table (verify_crc=True) matches exact surviving rows bit-for-bit!
    got = aura.read_table(fixed, verify_crc=True)
    assert_tables_identical(got, tab.slice(blk0_child))

    # In-memory repair (out_path=None) produces identical strict-readable result
    rep_mem = aura.repair(bad, None)
    assert rep_mem["blocks_kept"] == len(blks) - 1
    assert_tables_identical(aura.read_table(rep_mem["data"], verify_crc=True), tab.slice(blk0_child))

    # Depth view and replay succeed cleanly under strict CRC verification
    d_fixed = aura.read(fixed, depth=5, verify_crc=True)
    assert len(d_fixed["ts"]) == rep["rows_kept"]
    d_orig = aura.read(src, depth=5, verify_crc=True)
    # Once w->tot_child catches up (the final blocks are copied verbatim with full resting book), depth matches exact original!
    for k in ("bid_px", "bid_qty", "ask_px", "ask_qty"):
        assert np.array_equal(np.asarray(d_fixed[k])[-64:], np.asarray(d_orig[k])[-64:], equal_nan=True), k
    rep_arr = aura.read(fixed, replay=True, verify_crc=True)
    assert len(rep_arr["blocks"]) == rep["blocks_kept"]
    assert len(rep_arr["group_rows"]) == rep["rows_kept"]
    assert sum(len(b["index"]) for b in rep_arr["blocks"]) == rep["level_rows_kept"]
