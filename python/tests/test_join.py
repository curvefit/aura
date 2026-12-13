"""Files joined block by block (aura.join, aura.append; docs/SPEC.md 3.12): every read of the joined file gives the
rows of the files one after the other, its blocks are the files' blocks byte for byte except where a text column's
merged dictionary renumbers a value."""

from __future__ import annotations

import os

import numpy as np
import pyarrow as pa
import pytest

import aura
from conftest import assert_tables_identical
from test_book_stream import ROLES, flat_book


def day(k: int, first: str, n: int = 40000) -> pa.Table:
    """A day of trades: a text side whose first value decides its dictionary's order, and a code column of numbers
    as text with a few words (a text form with exceptions, whose dictionary also depends on the order)"""
    rng = np.random.default_rng(k)
    side = np.where(rng.random(n) < 0.5, "buy", "sell").astype(object)
    side[0] = first
    code = [str(int(x)) for x in rng.integers(1000, 9000, n)]
    words = ["halt", "auction"] if first == "buy" else ["auction", "halt"]
    for j, w in zip((5, 9, 77), words + words):
        code[j] = w
    return pa.table({"ts": np.arange(n, dtype=np.int64) + k * 10**6, "px": np.round(100 + rng.random(n), 2),
                     "side": side.tolist(), "code": code})


def test_join_reads_as_the_files_one_after_the_other(tmp_path):
    days = [day(0, "buy"), day(1, "sell"), day(2, "buy")]
    first = str(tmp_path / "d0.aura")
    aura.write(first, days[0], block_size=8192)
    plan = aura.plan(first)
    assert "text=int" in plan  # the code column has a text form: its exceptions are mapped too
    paths = [first]
    for k in (1, 2):
        paths.append(str(tmp_path / f"d{k}.aura"))
        aura.write(paths[-1], days[k], block_size=8192, plan=plan)
    out = str(tmp_path / "month.aura")
    aura.join(out, paths)
    want = pa.concat_tables(days)
    assert_tables_identical(aura.read_table(out), want)
    assert_tables_identical(aura.read_table(aura.join(None, paths)), want)
    assert aura.read_table(out, start=10**6, end=10**6 + 9)["ts"].to_pylist() == list(range(10**6, 10**6 + 10))
    # a file whose dictionaries need no new numbers keeps its blocks: joining a file with itself is its blocks twice
    one = open(first, "rb").read()
    twice = aura.join(None, [first, first])
    assert one[528 + 1000:528 + 2000] in twice


def test_append_replaces_the_file_in_one_step(tmp_path):
    a, b = day(0, "buy"), day(1, "buy")
    pa_, pb = str(tmp_path / "a.aura"), str(tmp_path / "b.aura")
    aura.write(pa_, a, block_size=8192)
    aura.write(pb, b, block_size=8192, plan=aura.plan(pa_))
    aura.append(pa_, pb)
    assert_tables_identical(aura.read_table(pa_), pa.concat_tables([a, b]))
    assert not [f for f in os.listdir(tmp_path) if ".aura-tmp-" in f]


def test_join_books(tmp_path):
    t1, t2 = flat_book(3000, 1), flat_book(3000, 2)
    p1, p2 = str(tmp_path / "b1.aura"), str(tmp_path / "b2.aura")
    aura.write_book(p1, t1, **ROLES, block_size=512)
    aura.write(p2, t2, plan=aura.plan(p1))
    j = aura.join(None, [p1, p2])
    assert_tables_identical(aura.read_table(j), pa.concat_tables([t1, t2]))
    dj, d1, d2 = aura.read(j, depth=3), aura.read(p1, depth=3), aura.read(p2, depth=3)
    for k in ("bid_px", "bid_qty", "ask_px", "ask_qty"):
        assert np.array_equal(np.asarray(dj[k]), np.concatenate([np.asarray(d1[k]), np.asarray(d2[k])]), equal_nan=True)


def test_join_a_book_with_messages_without_levels(tmp_path):
    tab = flat_book(500, 3)
    cols = {c: tab[c].to_pylist() for c in tab.column_names}
    for c in ("side", "price", "qty", "orders"):
        cols[c].insert(7, None)
    cols["ts"].insert(7, cols["ts"][7])
    cols["is_snapshot"].insert(7, False)
    cols["seq"].insert(7, -1)
    empty = pa.table({c: pa.array(v, tab[c].type) for c, v in cols.items()})
    p1, p2 = str(tmp_path / "plain.aura"), str(tmp_path / "empty.aura")
    aura.write_book(p1, tab, **ROLES)
    aura.write_book(p2, empty, **ROLES)
    assert open(p1, "rb").read()[4] == 11 and open(p2, "rb").read()[4] == 12
    if aura.plan(p1) != aura.plan(p2):
        pytest.skip("the two books were planned differently")
    j = aura.join(None, [p1, p2])
    assert j[4] == 12
    assert_tables_identical(aura.read_table(j), pa.concat_tables([tab, empty]))


def test_join_refuses_files_coded_differently_or_damaged(tmp_path):
    p1, p2, p3 = (str(tmp_path / f"{n}.aura") for n in ("a", "b", "c"))
    aura.write(p1, day(0, "buy"), block_size=8192)
    aura.write(p2, pa.table({"x": [1, 2, 3]}))
    with pytest.raises(aura.AuraError, match="coded differently"):
        aura.join(None, [p1, p2])
    aura.write(p3, day(1, "buy"), block_size=8192, plan=aura.plan(p1), metadata={"k": "v"})
    with pytest.raises(ValueError, match="metadata differ"):
        aura.join(None, [p1, p3])
    raw = bytearray(open(p1, "rb").read())
    raw[600] ^= 0xFF  # a byte of the first block
    bad = str(tmp_path / "bad.aura")
    open(bad, "wb").write(bytes(raw))
    with pytest.raises(aura.AuraError, match="damaged") as e:
        aura.join(None, [p1, bad])
    assert str(e.value).count("cannot join") == 1  # the reason is quoted once, not the prefix again


def test_a_long_path_keeps_the_reason(tmp_path):
    # the message quotes the open's own error: with a long path the reason still ends it
    d = tmp_path / ("d" * 120) / ("e" * 120)
    d.mkdir(parents=True)
    p1, bad = str(d / "a.aura"), str(d / "bad.aura")
    aura.write(p1, day(0, "buy"), block_size=8192)
    raw = bytearray(open(p1, "rb").read())
    raw[600] ^= 0xFF
    open(bad, "wb").write(bytes(raw))
    with pytest.raises(aura.AuraError) as e:
        aura.join(None, [p1, bad])
    assert str(e.value).count("cannot join") == 1 and str(e.value).endswith("damaged"), str(e.value)
