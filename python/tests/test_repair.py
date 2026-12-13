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
