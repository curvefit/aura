"""Byte mode 2 of a dictionary chunk (docs/SPEC.md 8.3, Format 1.1): long text whose values repeat each other's
pieces (the messages of a feed) is stored as LZ sequences over the column's dictionary; it reads back byte for byte,
and the file is version 12 only when a chunk took it."""

from __future__ import annotations

import json

import numpy as np
import pyarrow as pa
import pytest

import aura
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
