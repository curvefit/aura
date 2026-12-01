"""Text columns given as Arrow string or binary arrays go to the core as they are (offsets and bytes).

The binding used to dictionary-encode every such column with Arrow first (about 170 instructions a row); the core
now finds the distinct values itself: a row that repeats the row before it takes its id after one compare, and
bytes that are all ASCII are valid UTF-8 without a walk per row. The file is the same whatever the input layout.
"""
from __future__ import annotations

import numpy as np
import pyarrow as pa
import pytest

import aura
from conftest import assert_tables_identical
from test_decode_cost import _Counter


def _shapes(n: int) -> dict:
    rng = np.random.default_rng(4)
    runs = np.repeat(rng.integers(0, 2, n // 5 + 1), 5)[:n]
    sym = np.repeat(rng.integers(0, 300, n // 3 + 1), 3)[:n]
    return {
        "constant": pa.array(["bybit"] * n),
        "two values in runs": pa.array(np.where(runs == 1, "bid", "ask")),
        "300 symbols in runs": pa.array(["S%03d" % k for k in sym]),
    }


def test_an_arrow_string_column_costs_little_more_than_a_dictionary_column() -> None:
    cnt = _Counter()
    if cnt.fd < 0:
        pytest.skip("no instruction counter here (Linux x86-64 with perf_event_open)")
    n = 200_000
    for name, a in _shapes(n).items():
        cost = {}
        for form, arr in (("string", a), ("dictionary", a.dictionary_encode())):
            t = pa.table({"x": pa.array(np.arange(n)), "s": arr})
            assert_tables_identical(aura.read(aura.write_bytes(t), as_arrow=True), t)
            cost[form] = min(cnt.count(lambda t=t: aura.write_bytes(t)) for _ in range(3)) / n
        # measured: 39, 50 and 69 instructions a row above the dictionary input (173, 181 and 174 when the binding
        # dictionary-encoded the column with Arrow)
        assert cost["string"] <= cost["dictionary"] + 110, (name, cost)


def _same_file_from_every_layout(a: pa.Array, **kw) -> None:
    """string (offsets), large_string, dictionary and a sliced array give the same rows back, and the two plain
    layouts and the dictionary give the same file bytes (large_string differs in its type only)"""
    n = len(a)
    x = pa.array(np.arange(n))
    t = pa.table({"x": x, "s": a})
    plain = aura.write_bytes(t, **kw)
    assert_tables_identical(aura.read(plain, as_arrow=True), t)
    big = a.cast(pa.large_string() if pa.types.is_string(a.type) else pa.large_binary())
    tb = pa.table({"x": x, "s": big})
    assert_tables_identical(aura.read(aura.write_bytes(tb, **kw), as_arrow=True), tb)
    d = pa.table({"x": x, "s": a.dictionary_encode()})
    back = aura.read(aura.write_bytes(d, **kw), as_arrow=True)
    assert back["s"].combine_chunks().cast(a.type).equals(a)
    # the same rows through a Python list (the binding's own dictionary of distinct values): the same file
    if pa.types.is_string(a.type):
        assert aura.write_bytes({"x": np.arange(n), "s": a.to_pylist()}, **kw) == plain
    if n > 10:
        sl = pa.table({"x": x.slice(3, n - 7), "s": a.slice(3, n - 7)})  # an Arrow array with an offset
        assert_tables_identical(aura.read(aura.write_bytes(sl, **kw), as_arrow=True), sl)


@pytest.mark.parametrize("block_size", [64, 65536])
def test_text_of_every_shape_through_the_plain_layout(block_size) -> None:
    n = 5_000
    rng = np.random.default_rng(9)
    cases = {
        "runs": ["bid" if (k // 7) % 2 else "ask" for k in range(n)],
        "constant": ["x"] * n,
        "empty strings": [""] * n,
        "empty and not": ["" if k % 3 else "v" for k in range(n)],
        "unique": ["id%06d" % k for k in rng.permutation(n)],
        "nulls between repeats": [None if k % 5 == 0 else "same" for k in range(n)],
        "nulls and runs": [None if k % 11 == 0 else "s%d" % (k // 13 % 4) for k in range(n)],
        "not ascii": ["zürich" if k % 2 else "東京" for k in range(n)],
        "one row not ascii": ["plain"] * (n - 1) + ["café"],
        "long": ["a" * 300 + str(k % 3) for k in range(n)],
        "same length, different bytes": ["abcdefgh1", "abcdefgh2", "abcdefgh1", "abcdXfgh1"] * (n // 4),
    }
    for name, vals in cases.items():
        _same_file_from_every_layout(pa.array(vals, pa.string()), block_size=block_size)
    blobs = [None if k % 9 == 0 else bytes([k % 3, 255, 0, k % 2]) for k in range(n)]
    _same_file_from_every_layout(pa.array(blobs, pa.binary()), block_size=block_size)


def test_text_that_is_not_utf8_is_refused_wherever_it_is() -> None:
    """A row that is not UTF-8 is an error naming the row, among ASCII rows and among other multi-byte rows; rows
    that are valid only when joined (a lead byte ending one row, its continuation starting the next) are refused"""
    def table(rows: list[bytes]) -> pa.Table:
        offs = np.concatenate([[0], np.cumsum([len(r) for r in rows])]).astype(np.int32)
        arr = pa.Array.from_buffers(pa.string(), len(rows), [None, pa.py_buffer(offs.tobytes()), pa.py_buffer(b"".join(rows))])
        return pa.table({"s": arr})

    good = [b"abc"] * 50
    assert aura.read(aura.write_bytes(table(good)))["s"].tolist() == ["abc"] * 50
    for bad_row, rows in ((20, good[:20] + [b"\xff"] + good[21:]),
                          (49, good[:49] + [b"ab\xc3"]),
                          (10, good[:10] + [b"\xc3", b"\xa9"] + good[12:]),
                          (0, [b"\xe6\x9d"] + [b"\xe6\x9d\xb1"] * 30)):
        with pytest.raises(aura.AuraTypeError, match=f"row {bad_row} is not valid UTF-8"):
            aura.write_bytes(table(rows))
    joined = [b"caf\xc3\xa9"] * 30  # valid rows of two-byte characters
    assert aura.read(aura.write_bytes(table(joined)))["s"].tolist() == ["café"] * 30
