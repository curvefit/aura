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
import os
import subprocess
import sys

from typing import Any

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
        self.live_bytes = 0
        self.peak_bytes = 0
        self.unknown: list[int] = []

    def make(self) -> C.AuraAllocatorC:
        def alloc(_ctx, nbytes):
            b = pa.allocate_buffer(nbytes)
            assert b.address % 64 == 0
            self.held[b.address] = b
            self.given += 1
            self.nbytes += nbytes
            self.live_bytes += nbytes
            if self.live_bytes > self.peak_bytes:
                self.peak_bytes = self.live_bytes
            return b.address

        def free(_ctx, p):
            b = self.held.pop(p, None)
            if b is None:
                self.unknown.append(p)
            else:
                self.live_bytes -= b.size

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


def _arrow_buffer_bytes(t: pa.Table) -> int:
    seen: set[tuple[int, int]] = set()
    for col in t.columns:
        for chunk in col.chunks:
            for b in chunk.buffers():
                if b is not None and b.size:
                    seen.add((b.address, b.size))
    return sum(sz for _, sz in seen)


def test_out_text_frees_gathered_id_buffers(monkeypatch) -> None:
    """Gathering a multi-value text column under a filter/window frees its temporary id and null arrays rather than
    keeping them pinned on the result until the result is dropped."""
    t = _table(60_000)
    data = aura.write_bytes(t)
    strict = _Strict()
    monkeypatch.setattr(aura, "_pool_allocator", strict.make)
    got = aura.read(data, columns=["note"], where={"venue": "X"}, as_arrow=True)
    n = got.num_rows
    assert n > 10_000
    # Output holds only offsets + bytes + validity (plus 64-byte alignment padding), NOT a 4*n gathered id buffer
    # or 1*n gathered null-byte buffer pinned on r->mem.
    actual = _arrow_buffer_bytes(got)
    assert strict.live_bytes < actual + 2 * n, (strict.live_bytes, actual, n)
    del got
    gc.collect()
    assert not strict.held and not strict.unknown


def test_const_text_plain_and_flat_book_parallel(monkeypatch) -> None:
    """Constant non-null dictionary text fills offsets and tiled bytes in parallel on both plain tables and flat
    books (single-entry dicts, multi-entry dicts constant over a window, empty strings, large strings, fixed binary)
    without repeating a 4-byte-per-row dictionary id buffer."""
    n = 150_000  # > 2 * TEXT_CHUNK (131,072) so the parallel worker path runs
    ts = 1_700_000_000_000 + np.arange(n, dtype=np.int64) * 10
    plain = pa.table({
        "ts": pa.array(ts, pa.timestamp("ms")),
        "ex": pa.array(["bybit"] * n, pa.string()),
        "empty": pa.array([""] * n, pa.string()),
        "big": pa.array(["BTCUSDT"] * n, pa.large_string()),
        "fix": pa.array([b"01234567"] * n, pa.binary(8)),
    })
    pdata = aura.write_bytes(plain)
    for thr in (1, 4):
        got = aura.read(pdata, as_arrow=True, threads=thr)
        assert got.equals(plain), thr

    # Flat update book with 4 levels/message (35k messages -> 140k level rows, triggers long_runs)
    np_msg, k_per = 35_000, 4
    nc = np_msg * k_per
    m = np.repeat(np.arange(np_msg, dtype=np.int64), k_per)
    sym = np.where(m < np_msg // 2, "BTCUSDT", "ETHUSDT")
    book = pa.table({
        "ts": pa.array(1_700_000_000_000 + m * 100, pa.timestamp("ms")),
        "ex": pa.array(["bybit"] * nc, pa.string()),
        "sym": pa.array(sym, pa.string()),
        "side": pa.array(np.where(np.arange(nc) % k_per < 2, "bid", "ask"), pa.string()),
        "price": pa.array(100.0 + (np.arange(nc) % k_per) * 0.5, pa.float64()),
        "qty": pa.array(1.0 + (np.arange(nc) % 7), pa.float64()),
    })
    bdata = aura.write_book(None, book)
    for thr in (1, 4):
        got = aura.read(bdata, as_arrow=True, threads=thr)
        assert got.equals(book), thr
        # Window covering only the first half: sym has 2 dict entries but is constant over the kept messages
        w_end = 1_700_000_000_000 + (np_msg // 2 - 1) * 100
        wgot = aura.read(bdata, start=1_700_000_000_000, end=w_end, as_arrow=True, threads=thr)
        assert wgot.equals(book.slice(0, (np_msg // 2) * k_per)), thr

    # Reading the constant axis-0 string column alone must not allocate a 4*nc repeated dictionary id buffer
    strict = _Strict()
    monkeypatch.setattr(aura, "_pool_allocator", strict.make)
    ex_only = aura.read(bdata, columns=["ex"], as_arrow=True, threads=4)
    assert ex_only.equals(book.select(["ex"]))
    # Expected allocations: message counts (2*8*np) + axis-0 ids (4*np) + fgrp (nc) + offsets (4*(nc+1)) + bytes (5*nc)
    # Without out_const_text, out_repeated allocates an extra 4*nc repeated id buffer (~560 KB).
    want_max = 2 * 8 * np_msg + 4 * np_msg + nc + 4 * (nc + 1) + 5 * nc + 32 * 256
    assert strict.nbytes <= want_max, (strict.nbytes, want_max)
    del ex_only
    gc.collect()
    assert not strict.held and not strict.unknown


@pytest.mark.parametrize("pair", [
    ("bid", "ask"),
    ("buy", "sell"),
    ("", "ask"),
    ("long_bid_side_label_01", "long_ask_side_label_02"),
])
def test_side_text_parallel_equal_and_variable_widths(pair) -> None:
    """Derived side text handles equal-length, unequal-length, empty, and >16-byte labels identically on 1 and 4
    threads across chunk boundaries (> 2 * TEXT_CHUNK rows)."""
    np_msg, k_per = 35_000, 4
    nc = np_msg * k_per
    m = np.repeat(np.arange(np_msg, dtype=np.int64), k_per)
    side_vals = np.where((np.arange(nc) % k_per) < 2, pair[0], pair[1])
    book = pa.table({
        "ts": pa.array(1_700_000_000_000 + m * 100, pa.timestamp("ms")),
        "side": pa.array(side_vals, pa.string()),
        "price": pa.array(100.0 + (np.arange(nc) % k_per) * 0.5, pa.float64()),
        "qty": pa.array(1.0 + (np.arange(nc) % 5), pa.float64()),
    })
    bdata = aura.write_book(None, book)
    for thr in (1, 4):
        got = aura.read(bdata, columns=["side", "price"], as_arrow=True, threads=thr)
        assert got.equals(book.select(["side", "price"])), (pair, thr)


def test_flat_book_long_runs_skips_fmsg_at_three_levels_per_message(monkeypatch) -> None:
    """Update books with >= 3 levels/message (e.g. 4 levels/msg) take the long_runs path and avoid allocating an
    8-byte-per-row message index array, while producing identical output on 1 and 4 threads."""
    np_msg, k_per = 35_000, 4
    nc = np_msg * k_per
    m = np.repeat(np.arange(np_msg, dtype=np.int64), k_per)
    book = pa.table({
        "ts": pa.array(1_700_000_000_000 + m * 100, pa.timestamp("ms")),
        "seq": pa.array(m * 3 + 7, pa.int64()),
        "side": pa.array(np.where(np.arange(nc) % k_per < 2, "bid", "ask"), pa.string()),
        "price": pa.array(100.0 + (np.arange(nc) % k_per) * 0.5, pa.float64()),
        "qty": pa.array(1.0 + (np.arange(nc) % 5), pa.float64()),
    })
    bdata = aura.write_book(None, book)
    for thr in (1, 4):
        strict = _Strict()
        monkeypatch.setattr(aura, "_pool_allocator", strict.make)
        got = aura.read(bdata, columns=["ts", "price"], as_arrow=True, threads=thr)
        assert got.equals(book.select(["ts", "price"])), thr
        # Without long_runs (threshold 8*np), fmsg adds an extra 8*nc = 1.12 MB temporary allocation.
        # With long_runs: counts (2*8*np) + ts_msg (8*np) + price (8*nc) + fgrp (nc) + ts_out (8*nc).
        want_max = 3 * 8 * np_msg + 2 * 8 * nc + nc + 64 * 256
        assert strict.nbytes <= want_max, (thr, strict.nbytes, want_max)
        del got
        gc.collect()
        assert not strict.held and not strict.unknown


@pytest.mark.parametrize("missing", ["none", "nan", "null"])
def test_wide_snapshot_book_fused_read_and_single_slab(monkeypatch, missing: str) -> None:
    """Fused block-by-block wide snapshot reads decode each block into small per-thread scratch and scatter into one
    level slab, avoiding a full-file intermediate child array and 100 separate per-column allocations."""
    np_msg, depth = 12_000, 25
    rng = np.random.default_rng(17)
    cols: dict[str, Any] = {
        "exchange": pa.array(["bybit"] * np_msg, pa.string()),
        "timestamp": pa.array(1_700_000_000_000 + np.arange(np_msg, dtype=np.int64) * 50, pa.timestamp("us")),
    }
    mid = 1000.0 + np.cumsum(rng.integers(-2, 3, np_msg)) * 0.1
    bid_n = np.full(np_msg, depth) if missing == "none" else rng.integers(15, depth + 1, np_msg)
    ask_n = np.full(np_msg, depth) if missing == "none" else rng.integers(15, depth + 1, np_msg)
    for lv in range(depth):
        bp = np.round(mid - (lv + 1) * 0.1, 1)
        bq = np.round(1.0 + rng.integers(1, 50, np_msg) * 0.01, 2)
        ap = np.round(mid + (lv + 1) * 0.1, 1)
        aq = np.round(1.0 + rng.integers(1, 50, np_msg) * 0.01, 2)
        if missing == "nan":
            bp = np.where(lv < bid_n, bp, np.nan)
            bq = np.where(lv < bid_n, bq, np.nan)
            ap = np.where(lv < ask_n, ap, np.nan)
            aq = np.where(lv < ask_n, aq, np.nan)
            cols[f"bids[{lv}].price"] = pa.array(bp, pa.float64())
            cols[f"bids[{lv}].amount"] = pa.array(bq, pa.float64())
            cols[f"asks[{lv}].price"] = pa.array(ap, pa.float64())
            cols[f"asks[{lv}].amount"] = pa.array(aq, pa.float64())
        elif missing == "null":
            cols[f"bids[{lv}].price"] = pa.array(bp, pa.float64(), mask=(lv >= bid_n))
            cols[f"bids[{lv}].amount"] = pa.array(bq, pa.float64(), mask=(lv >= bid_n))
            cols[f"asks[{lv}].price"] = pa.array(ap, pa.float64(), mask=(lv >= ask_n))
            cols[f"asks[{lv}].amount"] = pa.array(aq, pa.float64(), mask=(lv >= ask_n))
        else:
            cols[f"bids[{lv}].price"] = pa.array(bp, pa.float64())
            cols[f"bids[{lv}].amount"] = pa.array(bq, pa.float64())
            cols[f"asks[{lv}].price"] = pa.array(ap, pa.float64())
            cols[f"asks[{lv}].amount"] = pa.array(aq, pa.float64())
    tbl = pa.table(cols)
    bdata = aura.write_book(None, tbl, block_size=2048)
    assert aura.info(bdata)["blocks"] >= 6

    for thr in (1, 4):
        strict = _Strict()
        monkeypatch.setattr(aura, "_pool_allocator", strict.make)
        got = aura.read(bdata, as_arrow=True, threads=thr)
        assert got.schema.equals(tbl.schema), (missing, thr)
        for name in tbl.column_names:
            gc_col, tc_col = got[name].combine_chunks(), tbl[name].combine_chunks()
            if pa.types.is_floating(tc_col.type):
                gn = gc_col.to_numpy(zero_copy_only=False)
                tn = tc_col.to_numpy(zero_copy_only=False)
                assert np.array_equal(gn, tn, equal_nan=True), (missing, thr, name)
                assert gc_col.is_null().equals(tc_col.is_null()), (missing, thr, name)
            else:
                assert gc_col.equals(tc_col), (missing, thr, name)
        _inside(got, strict)
        # Single-slab level output + small per-thread child scratch: far fewer allocations than 100 level columns
        # and peak memory well below output (~9.6 MB) + full-file intermediate levels (~9.6 MB).
        if missing != "null":
            assert strict.given <= 20, (missing, thr, strict.given)
        if thr == 1:
            out_bytes = np_msg * depth * 4 * 8
            # Peak without read_wide_fused is >= 2 * out_bytes (~19.2 MB); with fusion it is ~out_bytes + 1 block (~11.5 MB).
            assert strict.peak_bytes < int(out_bytes * 1.45), (missing, strict.peak_bytes, out_bytes)
        del got
        gc.collect()
        assert not strict.held and not strict.unknown

    # Partial column subset and ticks mode (as_float=False) also match the unfused reference path
    sub = ["timestamp", "bids[0].price", "asks[24].amount"]
    sub_got = aura.read(bdata, columns=sub, as_arrow=True, threads=4)
    for name in sub:
        gc_col, tc_col = sub_got[name].combine_chunks(), tbl[name].combine_chunks()
        if pa.types.is_floating(tc_col.type):
            assert np.array_equal(gc_col.to_numpy(zero_copy_only=False), tc_col.to_numpy(zero_copy_only=False), equal_nan=True)
            assert gc_col.is_null().equals(tc_col.is_null())
        else:
            assert gc_col.equals(tc_col)
    ticks_1 = aura.read(bdata, as_arrow=True, as_float=False, threads=1)
    ticks_4 = aura.read(bdata, as_arrow=True, as_float=False, threads=4)
    assert ticks_1.equals(ticks_4)


@pytest.mark.skipif(sys.platform != "linux", reason="Linux sched_getaffinity check")
def test_default_threads_respects_linux_cpu_affinity() -> None:
    """When threads=0 (automatic), the core uses the process's CPU affinity mask rather than all online CPUs."""
    cpus = sorted(os.sched_getaffinity(0))
    if len(cpus) < 2:
        pytest.skip("host exposes fewer than 2 CPUs")
    t = _table(20_000)
    data = aura.write_bytes(t, block_size=2048)
    assert aura.info(data)["blocks"] >= 8
    script = (
        "import os, aura\n"
        f"os.sched_setaffinity(0, {{{cpus[0]}}})\n"
        "def nth():\n"
        "    for ln in open('/proc/self/status'):\n"
        "        if ln.startswith('Threads:'): return int(ln.split()[1])\n"
        "data = open(os.environ['AURA_TEST_FILE'], 'rb').read()\n"
        "b = nth()\n"
        "r = aura.read(data, as_arrow=True, threads=0)\n"
        "a = nth()\n"
        "assert r.num_rows == 20000 and a == b, (b, a)\n"
    )
    import tempfile
    with tempfile.NamedTemporaryFile(suffix=".aura") as tf:
        tf.write(data)
        tf.flush()
        env = dict(os.environ, AURA_TEST_FILE=tf.name)
        env["PYTHONPATH"] = os.path.dirname(os.path.dirname(aura.__file__)) + (
            os.pathsep + env["PYTHONPATH"] if env.get("PYTHONPATH") else ""
        )
        res = subprocess.run([sys.executable, "-c", script], env=env, capture_output=True, text=True)
        assert res.returncode == 0, res.stderr + res.stdout


def test_free_thp_pages_parses_buddyinfo(tmp_path) -> None:
    """_free_thp_pages sums order >= thp_order blocks in unprotected Normal/HighMem/Movable zones (ignoring
    DMA and lowmem-reserved DMA32 when Normal exists), falls back to DMA32 on <4 GiB hosts, and returns None if unavailable."""
    buddy = tmp_path / "buddyinfo"
    buddy.write_text(
        "Node 0, zone      DMA      1      0      0      0      0      0      0      0      1      5      2\n"
        "Node 0, zone    DMA32   1000    500    250    100     50     25     10      5      3     10      4\n"
        "Node 0, zone   Normal   2000   1000    500    200    100     50     20     10      5     30      6\n"
        "Node 1, zone   Normal    100     50     25     10      5      2      1      0      0      7      1\n"
    )
    # DMA and lowmem-reserved DMA32 are ignored when Normal exists: (30 + 2*6) + (7 + 2*1) = 51.
    assert aura._free_thp_pages(9, str(buddy)) == 51
    assert aura._free_thp_pages(10, str(buddy)) == 7
    # On small <4 GiB hosts with only DMA + DMA32, fall back to DMA32: 10 + 2*4 = 18.
    small = tmp_path / "buddyinfo_small"
    small.write_text(
        "Node 0, zone      DMA      1      0      0      0      0      0      0      0      1      5      2\n"
        "Node 0, zone    DMA32   1000    500    250    100     50     25     10      5      3     10      4\n"
    )
    assert aura._free_thp_pages(9, str(small)) == 18
    assert aura._free_thp_pages(9, str(tmp_path / "missing")) is None


def _vma_flags_for(addr: int) -> set[str]:
    with open("/proc/self/smaps") as f:
        in_vma = False
        for line in f:
            if "-" in line[:30] and " " in line:
                lo, hi = (int(x, 16) for x in line.split()[0].split("-"))
                in_vma = lo <= addr < hi
            elif in_vma and line.startswith("VmFlags:"):
                return set(line.split()[1:])
    raise AssertionError(f"VMA for {hex(addr)} not found in /proc/self/smaps")


@pytest.mark.skipif(sys.platform != "linux", reason="Linux /proc/self/smaps THP check")
def test_linux_mimalloc_pool_adapts_hugepage_advice(monkeypatch) -> None:
    """On Linux with PyArrow's mimalloc pool, >= 1 MiB buffers keep huge-page advice when free THP buddy blocks
    are plentiful (avoiding 4 KiB minor-fault storms), advise MADV_NOHUGEPAGE when free THP blocks are scarce
    (avoiding synchronous compaction stalls), and restore MADV_HUGEPAGE once free THP blocks recover."""
    if pa.default_memory_pool().backend_name != "mimalloc":
        pytest.skip("default Arrow pool is not mimalloc")
    try:
        enabled = open("/sys/kernel/mm/transparent_hugepage/enabled").read()
        defrag = open("/sys/kernel/mm/transparent_hugepage/defrag").read()
    except OSError:
        enabled, defrag = "[never]", "[never]"
    if "[never]" in enabled or "[never]" in defrag or "[defer]" in defrag:
        pytest.skip(f"THP defrag does not synchronously compact madvise VMAs: {enabled.strip()} / {defrag.strip()}")
    monkeypatch.setattr(aura, "_POOL_MIN_BYTES", POOL_MIN_BYTES)
    n = 200_000  # 1.6 MiB per float64/int64 column (> 1 MiB threshold)
    t = _table(n)
    data = aura.write_bytes(t)

    # 1. Unfragmented RAM: do not advise MADV_NOHUGEPAGE; keep mimalloc's initial huge-page advice intact
    # (note: under LD_PRELOAD=libasan.so, mimalloc's initial VMA may lack 'hg' before any explicit madvise).
    probe = pa.allocate_buffer(2 << 20)
    probe_has_hg = "hg" in _vma_flags_for(probe.address)
    del probe
    monkeypatch.setattr(aura, "_free_thp_pages", lambda _order: 10_000)
    got = aura.read(data, as_arrow=True)
    vmflags = _vma_flags_for(got["px"].chunks[0].buffers()[1].address)
    assert "nh" not in vmflags, vmflags
    if probe_has_hg:
        assert "hg" in vmflags, vmflags
    del got
    gc.collect()

    # 2. Fragmented RAM: advise MADV_NOHUGEPAGE so faulting does not trigger synchronous compaction stalls.
    monkeypatch.setattr(aura, "_free_thp_pages", lambda _order: 0)
    got = aura.read(data, as_arrow=True)
    vmflags = _vma_flags_for(got["px"].chunks[0].buffers()[1].address)
    assert "nh" in vmflags and "hg" not in vmflags, vmflags
    del got
    gc.collect()

    # 3. Recovery: once free THP buddy blocks return, reused mimalloc regions are restored to MADV_HUGEPAGE.
    monkeypatch.setattr(aura, "_free_thp_pages", lambda _order: 10_000)
    got = aura.read(data, as_arrow=True)
    vmflags = _vma_flags_for(got["px"].chunks[0].buffers()[1].address)
    assert "hg" in vmflags and "nh" not in vmflags, vmflags
    del got
    gc.collect()


def test_full_read_uses_single_result_slab_and_direct_bool_bitmap(monkeypatch) -> None:
    """Full reads of plain tables and flat books pre-allocate one contiguous backing slab so the result's buffers
    come from one allocator call (preventing mimalloc's lazy arena purge on multi-buffer reads), and non-null bool
    message columns on flat books pack straight into the bitmap without an nc-byte intermediate buffer."""
    # Plain table with 20 numeric columns + 1 constant string column: 1 backing slab for all 21 output columns
    # (+ 1 small temp dict-id buffer for the string column).
    n = 40_000
    rng = np.random.default_rng(23)
    cols: dict[str, Any] = {
        "ts": pa.array(1_700_000_000_000 + np.arange(n, dtype=np.int64) * 10, pa.timestamp("us")),
        "ex": pa.array(["bybit"] * n, pa.string()),
    }
    for k in range(20):
        cols[f"c{k}"] = pa.array(np.round(100.0 + rng.normal(0, 1, n), 2), pa.float64())
    plain = pa.table(cols)
    pdata = aura.write_bytes(plain)
    strict = _Strict()
    monkeypatch.setattr(aura, "_pool_allocator", strict.make)
    got = aura.read(pdata, as_arrow=True, threads=1)
    assert got.equals(plain)
    _inside(got, strict)
    # Without the single result slab, 20+ numeric columns make >= 21 separate allocations; with it, only 1 slab lives.
    assert len(strict.held) == 1, len(strict.held)
    del got
    gc.collect()
    assert not strict.held and not strict.unknown

    # Flat book with mixed/sparse bool message column (true runs crossing byte boundaries + odd counts)
    np_msg = 35_000
    counts = np.where(np.arange(np_msg) % 7 == 0, 5, 3)
    nc = int(counts.sum())
    m = np.repeat(np.arange(np_msg, dtype=np.int64), counts)
    is_snap = (m == 0) | (m % 11 == 3) | (m == np_msg - 1)
    # Put bids before asks within each message so every message stays intact (nc / np = 3.28 >= 3 -> long_runs)
    within = np.arange(nc) - np.repeat(np.concatenate([[0], np.cumsum(counts)[:-1]]), counts)
    side = np.where(within < 2, "bid", "ask")
    book = pa.table({
        "ts": pa.array(1_700_000_000_000 + m * 100, pa.timestamp("ms")),
        "is_snapshot": pa.array(is_snap, pa.bool_()),
        "side": pa.array(side, pa.string()),
        "price": pa.array(100.0 + (np.arange(nc) % 13) * 0.5, pa.float64()),
        "qty": pa.array(1.0 + (np.arange(nc) % 5), pa.float64()),
    })
    bdata = aura.write_book(None, book)
    strict = _Strict()
    monkeypatch.setattr(aura, "_pool_allocator", strict.make)
    bgot = aura.read(bdata, as_arrow=True, threads=4)
    assert bgot.equals(book)
    _inside(bgot, strict)
    # The entire flat-book result lives in 1 single slab (no separate per-column allocations left live).
    assert len(strict.held) == 1, len(strict.held)
    del bgot
    gc.collect()
    assert not strict.held and not strict.unknown

    # Reading is_snapshot alone must NOT allocate an nc-byte temporary bool array (~125 KB)
    strict2 = _Strict()
    monkeypatch.setattr(aura, "_pool_allocator", strict2.make)
    sgot = aura.read(bdata, columns=["is_snapshot"], as_arrow=True, threads=1)
    assert sgot.equals(book.select(["is_snapshot"]))
    # Expected: 1 slab (counts 2*8*np + fgrp nc + bitmap nc/8) + axis-0 bool temp (np)
    want_max = 2 * 8 * np_msg + nc + (nc + 7) // 8 + np_msg + 32 * 256
    assert strict2.nbytes <= want_max, (strict2.nbytes, want_max)
    del sgot
    gc.collect()
    assert not strict2.held and not strict2.unknown
