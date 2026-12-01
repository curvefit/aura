"""Read by row numbers (aura.read(rows=), AuraReadOptions.rows): the result is the full read followed by a take,
bit for bit, whatever the table, the block size and the order of the numbers; only the blocks that hold an asked
row are decoded."""
from __future__ import annotations

import numpy as np
import pyarrow as pa
import pytest

import aura
import book_gen
import isa_cases
from aura import _core as C
from conftest import assert_arrays_identical, assert_tables_identical
from test_typed import _matrix, book_table, cross_binding_table, relations_table

L = C.load_lib()
L.aura_blocks_decoded.restype = C.ctypes.c_uint64
L.aura_blocks_decoded.argtypes = []


def _row_sets(n: int, block: int, seed: int = 0) -> list[np.ndarray]:
    """Row lists over n rows written in blocks of `block`: both sides of every block edge, the first and the last
    row, none, one, all, repeats, descending and random order."""
    rng = np.random.default_rng(seed)
    edges = sorted({r for e in range(block, n, block) for r in (e - 1, e, e + 1) if 0 <= r < n})
    sets = [
        np.zeros(0, np.int64),
        np.array([0]),
        np.array([n - 1]),
        np.array([0, n - 1]),
        np.array(edges, np.int64),
        np.array(edges[::-1], np.int64),
        np.arange(n),
        np.arange(n)[::-1],
        np.array([n // 2] * 5 + [0, n - 1, n // 2, 0]),
        rng.integers(0, n, 3 * n),
        rng.permutation(n)[: max(1, n // 7)],
    ]
    return [s.astype(np.int64) for s in sets]


def _take(col, idx: np.ndarray):
    return col[idx]


def _take_arrow(t: pa.Table, idx: np.ndarray) -> pa.Table:
    """t.take(idx); a view column (pyarrow has no take for it) through its plain type and back"""
    cols = []
    for c in t.columns:
        c = c.combine_chunks()
        via = {pa.string_view(): pa.large_string(), pa.binary_view(): pa.large_binary()}.get(c.type)
        cols.append(c.cast(via).take(pa.array(idx)).cast(c.type) if via is not None else c.take(pa.array(idx)))
    return pa.table(cols, schema=t.schema)


def _plain_number_dicts(t: pa.Table) -> pa.Table:
    """A dictionary column of numbers as its values: the binding builds that dictionary from the values of the
    rows it read (as it does for a filtered read), so a read of some rows has the entries of those rows only.
    The type is checked here, the values by the caller."""
    for i, f in enumerate(t.schema):
        if pa.types.is_dictionary(f.type) and not (pa.types.is_string(f.type.value_type) or
                                                   pa.types.is_large_string(f.type.value_type)):
            t = t.set_column(i, f.name, t.column(i).cast(f.type.value_type))
    return t


def _same_numpy(got: dict, full: dict, idx: np.ndarray, what: str) -> None:
    assert list(got) == list(full), what
    for name, want_all in full.items():
        want, g = _take(want_all, idx), got[name]
        w = f"{what} column {name!r}"
        if isinstance(want, np.ma.MaskedArray) and np.ma.is_masked(want):
            assert isinstance(g, np.ma.MaskedArray), w
            valid = ~np.ma.getmaskarray(want)
            assert np.array_equal(np.ma.getmaskarray(g), ~valid), w
            g, want = np.ma.getdata(g)[valid], np.ma.getdata(want)[valid]  # the rows that hold a value
        else:
            assert not np.ma.is_masked(g), w
        if np.asarray(want).dtype == object and np.asarray(g).dtype == np.int64:
            # ticks wider than 64 bits (as_float=False): Python ints when a row read needs them, else int64, so
            # a read of rows that all fit differs in dtype from the take of a full read, never in value
            assert np.asarray(g).tolist() == np.asarray(want).tolist(), w
        else:
            assert_arrays_identical(np.asarray(g), np.asarray(want), w)


def _check(data: bytes, n: int, block: int, **kw) -> None:
    """Every row set of the file, as NumPy and as Arrow, against the full read and a take"""
    full_np = aura.read(data, **kw)
    full_pa = aura.read(data, as_arrow=True, **kw)
    assert full_pa.num_rows == n
    for i, idx in enumerate(_row_sets(n, block)):
        what = f"block {block}, row set {i} ({len(idx)} rows)"
        _same_numpy(aura.read(data, rows=idx, **kw), full_np, idx, what)
        got = aura.read(data, rows=idx.tolist() if i % 2 else idx.astype(np.uint32), as_arrow=True, threads=1 + i % 4, **kw)
        assert_tables_identical(_plain_number_dicts(got), _plain_number_dicts(_take_arrow(full_pa, idx)))


@pytest.mark.parametrize("nulls", [False, True])
@pytest.mark.parametrize("block", [64, 100, 4096])
def test_every_logical_type(nulls, block):
    n = 300
    t = _matrix(n, nulls)
    data = aura.write_bytes(t, block_size=block)
    _check(data, n, block)
    _check(data, n, block, as_float=False)


@pytest.mark.parametrize("block", [64, 128, 1000])
def test_text_forms_and_related_columns(block):
    for t in (cross_binding_table(300), relations_table(1000)):
        n = len(t["ts"])
        _check(aura.write_bytes(t, block_size=block), n, block)


def test_columns_with_rows():
    n, block = 1000, 128
    t = relations_table(n)
    data = aura.write_bytes(t, block_size=block)
    full = aura.read(data)
    idx = np.array([999, 0, 127, 128, 500, 500])
    for cols in (["notional"], ["close", "ts"], ["side", "open", "vol"]):
        got = aura.read(data, columns=cols, rows=idx)
        _same_numpy(got, {c: full[c] for c in cols}, idx, str(cols))


@pytest.mark.parametrize("block", [64, 256, 4096])
def test_book_of_updates(block):
    t = book_table(3000)
    data = aura.write_book(None, t, block_size=block)
    assert aura.info(data).get("order_book")
    _check(data, 3000, block)
    _check(data, 3000, block, as_float=False)
    full = aura.read(data)
    idx = np.array([2999, 0, 1500, 1500, 63, 64, 65])
    _same_numpy(aura.read(data, columns=["qty", "side"], rows=idx), {c: full[c] for c in ("qty", "side")}, idx, "columns")


@pytest.mark.parametrize("seed", [1, 2, 3, 4, 5, 6])
def test_generated_books(seed, tmp_path):
    case = book_gen.make_case(seed)
    path = tmp_path / "book.aura"
    if case.kind == "flat":
        aura.write_book(path, case.table, **case.kw)
    else:
        aura.write(path, case.table, fold=True, **case.kw)
    data = path.read_bytes()
    info = aura.info(data)
    n = aura.read(data, as_arrow=True).num_rows
    _check(data, n, int(info.get("block_size", 0)) or max(1, n // 3))


def test_book_messages_and_levels():
    """nested=True: the row numbers count messages; each brings its level rows"""
    t = book_table(3000)
    data = aura.write_book(None, t, block_size=64)
    full = aura.read(data, nested=True)
    counts = full["_bids_count"] + full["_asks_count"]
    nmsg = len(counts)
    start = np.concatenate([[0], np.cumsum(counts)])
    for idx in _row_sets(nmsg, 64):
        got = aura.read(data, nested=True, rows=idx)
        lev = np.concatenate([np.arange(start[m], start[m + 1]) for m in idx] + [np.zeros(0, np.int64)]).astype(np.int64)
        assert list(got) == list(full)
        for name, want_all in full.items():
            pick = idx if len(want_all) == nmsg else lev
            assert len(want_all) in (nmsg, int(start[-1])), name
            assert_arrays_identical(np.asarray(got[name]), np.asarray(want_all[pick]), name)


@pytest.mark.parametrize("fold", [False, True])
@pytest.mark.parametrize("block", [128, 1000, 65536])
def test_wide_snapshot_table(fold, block):
    n = 3000
    w = isa_cases._wide(n, 21)
    data = aura.write_bytes(w, fold=fold, block_size=block)
    assert bool(aura.info(data).get("order_book")) == fold
    _check(data, n, block)
    _check(data, n, block, as_float=False)
    full = aura.read(data)
    cols = ["ask_3_size", "ts", "bid_0_price"]
    idx = np.array([2999, 127, 128, 0, 0])
    _same_numpy(aura.read(data, columns=cols, rows=idx), {c: full[c] for c in cols}, idx, "columns")


def test_a_row_past_the_end_is_named():
    data = aura.write_bytes({"a": np.arange(10)}, block_size=16)
    with pytest.raises(ValueError, match=r"rows\[2\] is 10, past the end: the table has 10 rows"):
        aura.read(data, rows=[0, 9, 10])
    with pytest.raises(ValueError, match="past the end"):
        aura.read(data, rows=np.array([2**63 + 5], np.uint64))
    with pytest.raises(ValueError, match="0 or more"):
        aura.read(data, rows=[-1])
    with pytest.raises(TypeError):
        aura.read(data, rows=[1.5])
    with pytest.raises(TypeError):
        aura.read(data, rows=[[1, 2]])
    empty = aura.write_bytes({"a": np.arange(0)})
    assert len(aura.read(empty, rows=[])["a"]) == 0
    with pytest.raises(ValueError, match="past the end"):
        aura.read(empty, rows=[0])
    book = aura.write_book(None, book_table(100), block_size=16)
    with pytest.raises(ValueError, match=r"rows\[0\] is 100, past the end"):
        aura.read(book, rows=[100])


def test_refused_combinations():
    t = book_table(200)
    plain = aura.write_bytes(t, block_size=16)
    book = aura.write_book(None, t, block_size=16)
    for data in (plain, book):
        with pytest.raises(ValueError, match="rows= cannot be combined with start= / end="):
            aura.read(data, rows=[1], start=int(t["ts"][0]))
        with pytest.raises(ValueError, match="rows= cannot be combined with start= / end="):
            aura.read(data, rows=[1], end=int(t["ts"][-1]))
        with pytest.raises(ValueError, match="rows= cannot be combined with where="):
            aura.read(data, rows=[1], where={"qty": 3})
    with pytest.raises(ValueError, match="rows= cannot be combined with depth="):
        aura.read(book, rows=[1], depth=2)
    with pytest.raises(ValueError, match="replay=True"):
        aura.read(book, rows=[1], replay=True)


@pytest.mark.parametrize("threads", [1, 4])
def test_only_the_blocks_of_the_asked_rows_are_decoded(threads):
    n, block = 1000, 100  # 10 blocks
    t = relations_table(n)
    data = aura.write_bytes(t, block_size=block)
    assert aura.info(data)["blocks"] == 10
    for kw in ({}, {"columns": ["close"]}):
        for rows, blocks in (([305, 399, 300, 702, 305], 2), ([], 0), ([999], 1), ([0, 100, 200, 950], 4),
                             (np.arange(n), 10)):
            before = L.aura_blocks_decoded()
            aura.read(data, rows=rows, threads=threads, **kw)
            assert L.aura_blocks_decoded() - before == blocks, (rows, kw)
    book = aura.write_book(None, book_table(1000), block_size=100)
    nb = aura.info(book)["blocks"]
    assert nb >= 5
    before = L.aura_blocks_decoded()
    aura.read(book, rows=[0, 1, 999], threads=threads)
    assert L.aura_blocks_decoded() - before == 2
