"""Byte mode 2 of a dictionary chunk (docs/SPEC.md 8.3, Format 1.1): long text whose values repeat each other's
pieces (the messages of a feed) is stored as LZ sequences over the column's dictionary; it reads back byte for byte,
and the file is version 12 only when a chunk took it."""

from __future__ import annotations

import json
import sys
from ctypes import POINTER, addressof, byref, c_char_p, c_int64, c_uint8, c_void_p, string_at

import numpy as np
import pyarrow as pa
import pytest

import aura
from capi import File, L
from conftest import assert_tables_identical


def feed(n: int, seed: int = 1) -> list[str]:
    """JSON messages of a feed: a few layouts, symbols, numbers that change"""
    rng = np.random.default_rng(seed)
    syms = [f"SYM{k}USDT" for k in range(40)]
    out = []
    for i in range(n):
        s = syms[int(rng.integers(0, len(syms)))]
        if i % 3:
            out.append(json.dumps({"stream": f"{s.lower()}@markPrice", "data": {"e": "markPriceUpdate", "E": 1797033600000 + i,
                                   "s": s, "p": f"{rng.random() * 1000:.8f}", "r": f"{rng.normal() * 1e-4:.8f}",
                                   "T": 1797062400000}}))
        else:
            out.append(json.dumps({"T": "funding-fee", "P": 1797033600103279818 + i, "d": {"s": s, "fr": "0",
                                   "ts": 1797033600000 + 7 * i}}))
    return out


def test_feed_text_reads_back_and_is_smaller():
    t = pa.table({"ts": np.arange(30000, dtype=np.int64), "payload": feed(30000)})
    lz = aura.write_bytes(t)
    plain = aura.write_bytes(t, profile="fast")  # the fast profile does not try byte mode 2
    assert lz[4] == 12 and plain[4] == 11
    assert len(lz) * 3 < len(plain)
    assert_tables_identical(aura.read_table(lz), t)
    assert_tables_identical(aura.read_table(lz, start=20000, end=20009), t.slice(20000, 10))
    assert aura.read_table(lz, where={"ts": [5, 29999]})["payload"].to_pylist() == [t["payload"][5].as_py(),
                                                                                    t["payload"][29999].as_py()]


def test_many_chunks_reach_back_into_earlier_ones():
    # more than 65,536 distinct values and more than 1 MiB: several chunks, matches into the ones before
    vals = feed(140000, seed=4)
    t = pa.table({"payload": vals, "v": np.arange(len(vals), dtype=np.int64)})
    b = aura.write_bytes(t, profile="small")
    assert b[4] == 12
    assert_tables_identical(aura.read_table(b), t)


def test_binary_and_repeated_values():
    rng = np.random.default_rng(9)
    base = bytes(rng.integers(0, 256, 300, dtype=np.uint8))
    vals = [base[: int(k)] + bytes([j % 251]) + base[int(k):] for j, k in enumerate(rng.integers(0, 300, 5000))]
    t = pa.table({"blob": pa.array(vals + vals[:100], pa.binary())})
    b = aura.write_bytes(t)
    assert_tables_identical(aura.read_table(b), t)


def test_short_text_stays_as_it_was():
    t = pa.table({"side": ["buy", "sell"] * 5000, "x": np.arange(10000)})
    assert aura.write_bytes(t)[4] == 11


def test_a_version_11_file_does_not_take_byte_mode_2():
    t = pa.table({"payload": feed(5000)})
    b = bytearray(aura.write_bytes(t))
    assert b[4] == 12
    b[4] = 11  # the header's checksum no longer holds: read without checks, the dictionary is refused
    with pytest.raises(Exception):
        aura.read_table(bytes(b), verify_crc=False)


def test_multi_chunk_default_lz_and_one_batch_equivalence(tmp_path):
    # > 8 MiB of structured JSON (spans multiple 4 MiB LZ chunks in default profile), plus nullable
    # large_string, dictionary-encoded text, and wide fixed_size_binary (all exercised by tstage_borrow).
    n = 12000
    payloads = [
        json.dumps({
            "ch": "snapshot",
            "seq": i,
            "sym": f"SYM{i % 17}",
            "items": [{"k": k, "p": f"{100 + k * 0.25:.2f}", "q": (i + k) % 97} for k in range(18)],
        }, separators=(",", ":"))
        for i in range(n)
    ]
    note = [None if i % 5 == 0 else f"note_{i % 31}" for i in range(n)]
    dict_col = pa.array([None if i % 7 == 0 else f"grp_{i % 9}" for i in range(n)], type=pa.string()).dictionary_encode()
    fixed32 = pa.array([None if i % 11 == 0 else bytes([i % 251]) * 32 for i in range(n)], type=pa.binary(32))
    t = pa.table({
        "ts": pa.array(np.arange(n, dtype=np.int64) * 100),
        "payload": pa.array(payloads, type=pa.large_string()),
        "note": pa.array(note, type=pa.string()),
        "grp": dict_col,
        "blob32": fixed32,
    })

    # One-shot single RecordBatch (uses AURA_W_ONE_BATCH + tstage_borrow)
    rb = t.combine_chunks().to_batches()[0]
    one_bytes = aura.write_bytes(rb)
    assert one_bytes[4] == 12
    assert_tables_identical(aura.read_table(one_bytes), t)

    # Multi-chunk Table (4 chunks) matches one-shot byte-for-byte
    chunked = pa.concat_tables([t.slice(i, 3000) for i in range(0, n, 3000)])
    chunked_bytes = aura.write_bytes(chunked)
    assert chunked_bytes == one_bytes

    # Streaming Writer across batches also matches byte-for-byte
    with aura.Writer(None) as w:
        w.write(t.slice(0, 4500))
        w.write(t.slice(4500, n - 4500))
        stream_bytes = w.finish()
    assert stream_bytes == one_bytes

    # Empty table with one-shot path round-trips cleanly
    empty_t = t.slice(0, 0)
    empty_b = aura.write_bytes(empty_t)
    assert_tables_identical(aura.read_table(empty_b), empty_t)

    # Second write on an AURA_W_ONE_BATCH writer is refused cleanly
    w_one = aura.Writer(None, _one_batch=True)
    try:
        w_one.write(t.slice(0, 10))
        with pytest.raises(ValueError, match="AURA_W_ONE_BATCH"):
            w_one.write(t.slice(10, 10))
    finally:
        w_one.close()

    # Large unique dictionary (> 8 MiB) written to a file exercises chunked 4 MiB DR01 journal records
    out_file = str(tmp_path / "big_json.aura")
    aura.write(out_file, rb)
    assert_tables_identical(aura.read_table(out_file), t)


@pytest.fixture
def text_memory():
    """Sets how much text the core holds in memory (aura_set_text_memory), for this test's thread"""
    L.aura_set_text_memory.argtypes, L.aura_set_text_memory.restype = [c_int64], c_int64
    yield L.aura_set_text_memory
    L.aura_set_text_memory(0)


def long_text(n: int, size: int) -> pa.Table:
    """Values of about `size` bytes that differ in a few places, every ninth row null, the last ones those of the start"""
    rng = np.random.default_rng(3)
    base = "".join(f'{{"s":"SYM{k}","p":"{v:.8f}"}},' for k, v in enumerate(rng.random(size // 28)))
    vals = []
    for i in range(n):
        at = int(rng.integers(0, len(base) - 20))
        base = base[:at] + f"{i:012d}" + base[at + 12:]
        vals.append(None if i % 9 == 8 else base)
    vals += vals[: n // 20]
    return pa.table({"ts": np.arange(len(vals), dtype=np.int64) * 7, "text": vals, "k": [f"key{i % 5}" for i in range(len(vals))]})


@pytest.mark.parametrize("profile", ["default", "fast"])
def test_a_dictionary_kept_in_the_journal_is_coded_as_one_in_memory(tmp_path, text_memory, profile):
    # 42 MiB of text: the coder's window over it moves (16 MiB at a time), and the values that come again at the end
    # are compared with ones that left memory long ago. A writer without a path has no journal and holds everything.
    t = long_text(1400, 32768)
    text_memory(1 << 20)
    path = str(tmp_path / "a.aura")
    aura.write(path, t, profile=profile)
    data = open(path, "rb").read()
    assert data == aura.write_bytes(t, profile=profile)
    assert_tables_identical(aura.read_table(path), t)
    assert [p.name for p in tmp_path.iterdir()] == ["a.aura"]


@pytest.mark.skipif(sys.platform == "win32", reason="nobody else can write to the open journal there")
def test_a_journal_damaged_during_the_write_fails_it(tmp_path, text_memory):
    # one byte of a value that is in the journal only: the file was written with it, and read back without an error
    t = long_text(600, 8192).select(["text"])
    text_memory(1 << 20)
    w = aura.Writer(str(tmp_path / "a.aura"))
    try:
        w.write(t.slice(0, 400))
        journal = next(p for p in tmp_path.iterdir() if p.name.endswith(".dict"))
        value = t["text"][3].as_py().encode()
        with open(journal, "r+b") as f:
            at = f.read().index(value) + 5000
            f.seek(at)
            old = f.read(1)
            f.seek(at)
            f.write(b"~")
        assert old != b"~"
        with pytest.raises((OSError, aura.AuraError), match="journal was damaged"):
            w.write(t.slice(400))
            w.finish()
    finally:
        w.close()
    assert list(tmp_path.iterdir()) == []


@pytest.mark.skipif(sys.platform == "win32", reason="no limit on the size of a file")
def test_a_full_disk_is_named(tmp_path):
    import resource

    was = resource.getrlimit(resource.RLIMIT_FSIZE)  # Python ignores the signal, so a write past it is an error
    resource.setrlimit(resource.RLIMIT_FSIZE, (1 << 20, was[1]))
    try:
        with pytest.raises(OSError, match="cannot write.*File too large"):
            aura.write(str(tmp_path / "a.aura"), long_text(600, 8192))
    finally:
        resource.setrlimit(resource.RLIMIT_FSIZE, was)
    assert list(tmp_path.iterdir()) == []


def test_a_block_ends_with_its_text(text_memory):
    # a quarter of the text memory or a row more, whatever the batches were; without long texts nothing changes
    t = long_text(600, 4096)
    whole = aura.write_bytes(t)
    assert aura.info(whole)["blocks"] == 1
    text_memory(1 << 18)
    data = aura.write_bytes(t)
    rows, sizes = 0, [len(v.as_py() or "") + 4 for v in t["text"]]
    for b in aura.scan(data, columns=["ts"]):
        n = len(b["ts"])
        text = sum(sizes[rows: rows + n])
        assert text - sizes[rows + n - 1] < 1 << 16 and (text >= 1 << 16 or rows + n == t.num_rows)
        rows += n
    assert rows == t.num_rows
    assert_tables_identical(aura.read_table(data), t)
    for step in (1, 7, 100):
        with aura.Writer(None) as w:
            for at in range(0, t.num_rows, step):
                w.write(t.slice(at, step))
            assert w.finish() == data, step
    text_memory(0)
    assert aura.write_bytes(t) == whole


def test_a_dictionary_decoded_into_a_scratch_file(tmp_path, text_memory):
    t = long_text(700, 8192)
    f = File(aura.write_bytes(t))
    text_memory(1 << 20)
    L.aura_file_spill.argtypes = [c_void_p, c_char_p]
    assert L.aura_file_spill(f.f, str(tmp_path / "out").encode()) == 0
    col = next(i for i in range(3) if L.aura_file_schema(f.f).contents.columns[i].name == b"text")
    n, offs, data = c_int64(), POINTER(c_int64)(), POINTER(c_uint8)()
    assert L.aura_file_str_dict(f.f, col, byref(n), byref(offs), byref(data)) == 0
    want = list(dict.fromkeys(v for v in t["text"].to_pylist() if v is not None))
    assert offs[n.value] > 1 << 20
    assert [string_at(addressof(data.contents) + offs[i], offs[i + 1] - offs[i]).decode() for i in range(n.value)] == want
    assert list(tmp_path.iterdir()) == []
    f.close()
    # a folder that is not there is an error, not a file that takes the memory after all
    if sys.platform != "win32":
        f = File(aura.write_bytes(t))
        assert L.aura_file_spill(f.f, str(tmp_path / "no" / "out").encode()) == 0
        assert L.aura_file_str_dict(f.f, col, byref(n), byref(offs), byref(data)) != 0
        f.close()
