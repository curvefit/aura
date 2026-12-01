"""A result's buffers come from the caller's allocator (AuraReadOptions.allocator).

The Python binding passes pyarrow's memory pool, so the memory of a result that was dropped is handed back by the
pool to the next read instead of coming from the system as fresh pages (page faults were more than half of a full
read of a wide table). Checked here without a clock: the result's bytes are accounted in Arrow's pool while it
lives and leave it when it is dropped; a strict allocator sees every buffer it gave come back exactly once and no
pointer it did not give; and the data buffers of the Arrow table lie inside blocks the allocator handed out.
"""
from __future__ import annotations

import ctypes
import gc

import numpy as np
import pyarrow as pa
import pytest

import aura
from aura import _core as C


POOL_MIN_BYTES = aura._POOL_MIN_BYTES


@pytest.fixture(autouse=True)
def _pool_for_every_size(monkeypatch):
    """The binding asks the pool from 1 MiB a column on (aura._POOL_MIN_BYTES); these tests use smaller tables"""
    monkeypatch.setattr(aura, "_POOL_MIN_BYTES", 0)


def _table(n: int = 50_000) -> pa.Table:
    rng = np.random.default_rng(11)
    ts = np.cumsum(rng.integers(1, 500, n)) + 1_700_000_000_000
    px = np.round(100 + np.cumsum(rng.integers(-3, 4, n)) * 0.01, 2)
    return pa.table({
        "ts": pa.array(ts, pa.timestamp("ms")),
        "px": px,
        "qty": pa.array(rng.integers(0, 1000, n), pa.int32()),
        "flag": pa.array(rng.integers(0, 2, n).astype(bool)),
        "venue": pa.array(np.where(rng.integers(0, 3, n) == 0, "X", "Y")),
        "maybe": pa.array(np.where(rng.integers(0, 5, n) == 0, None, px), pa.float64()),
        "note": pa.array([None if k % 7 == 0 else f"n{k % 97}" for k in range(n)]),
    })


def _book(n: int = 20_000) -> dict:
    m = np.arange(n, dtype=np.int64)
    side = np.where(m % 2 == 0, "bid", "ask").astype(object)
    price = np.where(m % 2 == 0, 100.0 - ((m * 7) % 13) * 0.25, 101.0 + ((m * 5) % 11) * 0.25)
    return {"ts": 1_700_000_000_000 + (m // 2) * 250, "side": side, "price": price, "qty": (m * 5) % 9}


class _Strict:
    """An allocator that keeps what it gave and records every pointer it is asked to free without having given it"""

    def __init__(self) -> None:
        self.held: dict[int, pa.Buffer] = {}
        self.given = 0
        self.nbytes = 0
        self.unknown: list[int] = []

    def make(self) -> C.AuraAllocatorC:
        def alloc(_ctx, nbytes):
            b = pa.allocate_buffer(nbytes)
            assert b.address % 64 == 0
            self.held[b.address] = b
            self.given += 1
            self.nbytes += nbytes
            return b.address

        def free(_ctx, p):
            if self.held.pop(p, None) is None:
                self.unknown.append(p)

        return C.AuraAllocatorC(C.ALLOC_FN(alloc), C.FREE_FN(free), None)


def _inside(t: pa.Table, strict: _Strict) -> None:
    """Every data buffer of the table lies in a block the allocator handed out"""
    for col in t.columns:
        for chunk in col.chunks:
            for b in chunk.buffers():
                if b is not None and b.size:
                    assert any(a <= b.address < a + h.size for a, h in strict.held.items()), col


READS = [
    ("table", {}),
    ("table", {"columns": ["px"]}),
    ("table", {"columns": ["note", "flag"]}),
    ("table", {"where": {"venue": "X"}}),
    ("table", {"start": 1_700_000_900_000, "end": 1_700_003_000_000}),
    ("book", {}),
    ("book", {"columns": ["price"]}),
    ("book", {"nested": True, "as_arrow": False}),
    ("book", {"depth": 5, "as_arrow": False}),
    # by row numbers: the copied rows, the block buffers of the threads and the result
    ("table", {"rows": [700, 3, 3, 0, 699]}),
    ("table", {"rows": [5, 1], "columns": ["note", "px"], "threads": 3}),
    ("table", {"rows": []}),
    ("book", {"rows": [900, 2, 2, 0]}),
    ("book", {"rows": [40, 1, 0], "nested": True, "as_arrow": False}),
]


@pytest.mark.parametrize("which,kw", READS)
def test_every_buffer_goes_back_to_the_allocator_that_gave_it(monkeypatch, which, kw) -> None:
    data = aura.write_bytes(_table()) if which == "table" else aura.write_book(None, _book())
    plain = dict({"as_arrow": True}, **kw)
    monkeypatch.setattr(aura, "_pool_allocator", lambda: None)  # the reference: the C library's memory
    want = aura.read(data, **plain)
    strict = _Strict()
    monkeypatch.setattr(aura, "_pool_allocator", strict.make)
    got = aura.read(data, **plain)
    assert strict.given > 0 and not strict.unknown
    if plain["as_arrow"]:
        assert got.equals(want)
        _inside(got, strict)
    else:
        for k in want:
            assert np.array_equal(np.asarray(got[k]), np.asarray(want[k]), equal_nan=np.asarray(want[k]).dtype.kind == "f"), k
    del got, want
    gc.collect()
    assert not strict.held and not strict.unknown, (len(strict.held), strict.unknown)


def test_a_read_of_level_columns_alone_builds_no_list_of_messages(monkeypatch) -> None:
    """The table view of an update book repeats a message's values on its level rows through a list of 8 bytes per
    row (the message of every row). A read of level columns alone (one price column) does not need it: it was a
    fifth of such a read. What the read takes from the allocator is then the column, the group of every row and
    the two counts per message."""
    t = _book(60_000)
    data = aura.write_book(None, t)
    rows, messages = 60_000, 30_000
    took = {}
    for cols in (["price"], ["price", "ts"]):
        strict = _Strict()
        monkeypatch.setattr(aura, "_pool_allocator", strict.make)
        got = aura.read(data, columns=cols, as_arrow=True)
        assert got.num_rows == rows and np.array_equal(got["price"].to_numpy(), t["price"])
        took[len(cols)] = strict.nbytes
        del got
    slack = 16 * 192  # every buffer is rounded up to 64 bytes and has 64 more
    assert took[1] <= 8 * rows + rows + 2 * 8 * messages + slack, took
    assert took[2] >= took[1] + 2 * 8 * rows, took  # the message column and the list


def test_a_window_decodes_the_blocks_that_can_hold_its_rows(monkeypatch) -> None:
    """Times out of order (two days appended, the later one first) give one block whose range spans every other
    block's, so the first and the last block that meet a window lie far apart. The blocks between them that
    cannot hold a row of the window are not decoded: the read takes from the allocator the rows of the blocks
    that meet it (here three of forty), not the span (a window of 1% of the rows decoded half of such a file)."""
    block, blocks = 4096, 40
    n = block * blocks
    half = n // 2
    t0 = 1_700_000_000_000
    later = t0 + 86_400_000 + np.arange(half, dtype=np.int64) * 100
    earlier = t0 + np.arange(n - half, dtype=np.int64) * 100
    ts = np.concatenate([later[: half - 7], earlier, later[half - 7:]])  # the step back is inside a block
    rng = np.random.default_rng(5)
    t = {"ts": ts, "px": np.round(100 + np.cumsum(rng.integers(-3, 4, n)) * 0.01, 2), "qty": rng.integers(0, 1000, n)}
    data = aura.write_bytes(t, block_size=block)
    assert aura.info(data)["blocks"] == blocks
    lo, hi = int(earlier[len(earlier) // 2]), int(earlier[len(earlier) // 2 + block // 2])
    sel = (ts >= lo) & (ts <= hi)
    strict = _Strict()
    monkeypatch.setattr(aura, "_pool_allocator", strict.make)
    got = aura.read(data, start=lo, end=hi)
    for k in t:
        assert np.array_equal(got[k], t[k][sel]), k
    # the block of the step back, and the one or two the window lies in: 3 columns of 8 bytes, decoded and gathered
    assert strict.nbytes <= 3 * block * 3 * 8 * 2 + 64 * 192, strict.nbytes
    got = aura.read(data, start=lo, end=hi, where={"qty": [int(v) for v in np.unique(t["qty"][sel])[:5]]})
    keep = sel & np.isin(t["qty"], np.unique(t["qty"][sel])[:5])
    for k in t:
        assert np.array_equal(got[k], t[k][keep]), k


def test_a_results_memory_is_in_arrows_pool_while_it_lives(monkeypatch) -> None:
    monkeypatch.setattr(aura, "_POOL_MIN_BYTES", POOL_MIN_BYTES)  # the binding's own rule
    t = _table(200_000)
    data = aura.write_bytes(t)
    gc.collect()
    before = pa.total_allocated_bytes()
    got = aura.read(data, as_arrow=True)
    assert pa.total_allocated_bytes() - before >= 200_000 * (8 + 8 + 4 + 8)  # ts, px, qty, maybe: the values alone
    assert got.equals(t)
    del got
    gc.collect()
    assert pa.total_allocated_bytes() == before
    # a small table's buffers stay with the C library: the pool's two calls per buffer would cost more than they save
    small = _table(2_000)
    data = aura.write_bytes(small)
    strict = _Strict()
    monkeypatch.setattr(aura, "_pool_allocator", strict.make)
    got = aura.read(data, as_arrow=True)
    assert strict.given == 0 and got.equals(small)


def test_an_allocator_that_fails_is_an_out_of_memory_error_not_a_crash() -> None:
    data = aura.write_bytes(_table(5_000))
    lib = C.load_lib()
    f = ctypes.c_void_p()
    buf = (ctypes.c_uint8 * len(data)).from_buffer_copy(data)
    assert lib.aura_file_open_mem(ctypes.byref(f), buf, len(data), 0) == 0
    calls = {"alloc": 0, "free": 0}

    def alloc(_ctx, nbytes):
        calls["alloc"] += 1
        return None

    def free(_ctx, p):
        calls["free"] += 1

    al = C.AuraAllocatorC(C.ALLOC_FN(alloc), C.FREE_FN(free), None)
    o = C.AuraReadOptionsC()
    o.allocator = ctypes.pointer(al)
    r = ctypes.c_void_p()
    rc = lib.aura_read(f, ctypes.byref(o), ctypes.byref(r))
    assert rc != 0 and not r.value and calls["alloc"] > 0 and calls["free"] == 0
    rows = (ctypes.c_uint64 * 3)(4_999, 0, 7)  # the same for a read by row numbers
    o.rows, o.nrows = rows, 3
    assert lib.aura_read(f, ctypes.byref(o), ctypes.byref(r)) != 0 and not r.value and calls["free"] == 0
    o.rows, o.nrows = None, 0
    half = C.AuraAllocatorC(C.ALLOC_FN(alloc), C.FREE_FN(), None)  # no free function: refused
    o.allocator = ctypes.pointer(half)
    assert lib.aura_read(f, ctypes.byref(o), ctypes.byref(r)) != 0 and not r.value
    lib.aura_file_close(f)
