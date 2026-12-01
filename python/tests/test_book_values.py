"""Several values per level in the replay arrays (docs/replay.md): generated books of 1 .. 8 value columns of mixed
widths against a naive book that keeps every value of every level (book_values.py): the arrays in a plain Python
loop, the core's batched call with sources and call sizes that change, whole groups with every value at both
bests, and the inline step aura_stepv built as C and as C++, after every row. Reading the first value alone gives
the arrays of a book that has only that value.

AURA_BOOK_SWEEP=<seeds> runs that many more books on up to 4 processes."""
from __future__ import annotations

import ctypes
import os
import sys
from ctypes import byref, c_void_p
from pathlib import Path

import numpy as np
import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))

import aura  # noqa: E402
from aura import _core as C  # noqa: E402

import book_values as B  # noqa: E402

FAST_SEEDS = range(0, 120)
ERR_ARGS = -1  # AURA_ERR_ARGS


def _hand(rows, nv, block=1 << 16, per_row=False):
    """rows: (message, clears, side, price, values...)"""
    msgs: list = []
    for m, clear, side, price, *vals in rows:
        if not msgs or msgs[-1][0] != m:
            msgs.append((m, bool(clear), []))
        msgs[-1][2].append((side, price, tuple(vals)))
    return {"seed": -1, "nv": nv, "kinds": [], "messages": msgs, "block": block, "per_row": per_row}


def test_values_layout_and_sources(tmp_path):
    """The layout by hand: each value's starting book sits in front of its rows; a value is 0 while its level rests;
    a value changes while the quantity does not; one 64-bit value among 32-bit ones; a clearing snapshot"""
    big = 1 << 40
    case = _hand([(1, 0, 0, 100, 5, 0, 7),          # v1 is 0 while the level rests
                  (1, 0, 0, 99, 6, 2, big),
                  (1, 0, 1, 101, 3, 1, 9),
                  (2, 0, 0, 100, 5, 4, 8),          # the quantity stays, both other values change
                  (3, 0, 1, 102, 2, 3, 3),
                  (4, 0, 0, 100, 0, 9, 9),          # the best bid leaves; its other values are not interpreted
                  (5, 1, 1, 103, 4, 6, 1),          # a snapshot of one ask level: everything else is cleared
                  (6, 0, 0, 98, 1, 1, 1),
                  (7, 0, 1, 104, 2, 2, 2), (8, 0, 0, 97, 3, 0, 5),
                  (9, 0, 1, 103, 4, 7, 1),          # again a value changes alone
                  (10, 0, 0, 98, 0, 0, 0)], 3, block=4)
    path = tmp_path / "hand.aura"
    assert B.write_case(case, path) == ["qty", "v1", "v2"]
    rep = aura.read(path, replay=True)
    assert rep["value_columns"] == ["qty", "v1", "v2"] and rep["not_carried"] == []
    rows, books = B.loop_replay(rep)
    assert rows == [((100, (5, 0, 7)), None), ((100, (5, 0, 7)), None), ((100, (5, 0, 7)), (101, (3, 1, 9))),
                    ((100, (5, 4, 8)), (101, (3, 1, 9))), ((100, (5, 4, 8)), (101, (3, 1, 9))),
                    ((99, (6, 2, big)), (101, (3, 1, 9))), ((99, (6, 2, big)), (101, (3, 1, 9))),
                    ((98, (1, 1, 1)), (103, (4, 6, 1))), ((98, (1, 1, 1)), (103, (4, 6, 1))),
                    ((98, (1, 1, 1)), (103, (4, 6, 1))), ((98, (1, 1, 1)), (103, (4, 7, 1))),
                    ((97, (3, 0, 5)), (103, (4, 7, 1)))]
    assert books[4] == ([], [(103, (4, 6, 1))])
    o = rep["blocks"][-1]   # starts from the book after the snapshot: the 64-bit value is gone
    assert len(rep["blocks"]) == 3 and o["values"]["qty"].dtype == np.uint32 and o["values"]["v1"].dtype == np.uint32
    assert [b["values"]["v2"].dtype for b in rep["blocks"]] == [np.int64, np.int64, np.uint32]   # per block and value
    assert o["size"].tolist() == o["values"]["qty"].tolist() and o["start"].tolist() == o["value_start"]["qty"].tolist()
    with B.Arrays(path) as a:
        for b, blk in enumerate(a.blocks):
            nt = blk.levels
            for j in range(3):
                t = ctypes.c_uint32 if blk.value_width[j] == 32 else ctypes.c_int64
                assert blk.value[j] % 64 == 0, "rows are 64-byte aligned"
                front = np.ctypeslib.as_array(ctypes.cast(blk.value[j] - (nt + 1) * ctypes.sizeof(t), ctypes.POINTER(t)), (nt + 1,))
                want = list(rep["blocks"][b]["value_start"][f"v{j}" if j else "qty"]) + [0]
                assert front.tolist() == want, f"block {b} value {j}: the starting book is not in front of the rows"
                assert blk.value_start[j] == blk.value[j] - (nt + 1) * ctypes.sizeof(t)
    B.check_case(case, path)


def test_one_value_arrays_are_unchanged(tmp_path):
    """Reading the first value of a book with several gives, byte for byte, the arrays of the same book written
    with that value alone; so does a middle value left out. A book with one value has no sources."""
    for seed in [s for s in range(60) if B.make_case(s)["nv"] >= 3][:6]:
        case = B.make_case(seed)
        p_all, p_one = tmp_path / f"all{seed}.aura", tmp_path / f"one{seed}.aura"
        B.write_case(case, p_all)
        one = dict(case, nv=1, per_row=False,
                   messages=[(t, c, [(s, p, v[:1]) for s, p, v in ev]) for t, c, ev in case["messages"]])
        B.write_case(one, p_one)
        with B.Arrays(p_all, B.FIRST_VALUE) as a, B.Arrays(p_one) as b, B.Arrays(p_all) as full:
            assert a.nv == b.nv == 1 and len(a.blocks) == len(b.blocks)
            for k in range(len(a.blocks)):
                assert a.block_bytes(k) == b.block_bytes(k), f"seed {seed} block {k}: the first value's arrays differ"
                assert a.blocks[k].value[0] == a.blocks[k].size and a.blocks[k].value_start[0] == a.blocks[k].start
            # leave out value 1: the others, in order, with the same rows
            lib = full.lib
            with B.Arrays(p_all, 1 << 9) as skip:
                cols = [lib.aura_replay_value_column(skip.rp, j) for j in range(skip.nv)]
                allc = [lib.aura_replay_value_column(full.rp, j) for j in range(full.nv)]
                assert skip.nv == full.nv - 1 and cols == allc[:1] + allc[2:]
                assert lib.aura_replay_column_state(skip.rp, allc[1]) == B.COL_SKIPPED
                assert lib.aura_replay_column_state(full.rp, allc[1]) == B.COL_VALUE
                assert lib.aura_replay_value_column(skip.rp, skip.nv) == -1
                for k in range(len(full.blocks)):
                    fb, sb = full.block_bytes(k), skip.block_bytes(k)
                    assert sb[:9] == fb[:9] and sb[9] == fb[9][:1] + fb[9][2:], f"seed {seed} block {k}"
                assert skip.batched([37]) == [tuple(None if x is None else (x[0], x[1][:1] + x[1][2:]) for x in w)
                                              for w in full.batched([37])]


def test_columns_the_arrays_cannot_carry(tmp_path):
    """A level column the file stores per row is reported, not carried; the table read still has it. The planner's
    own choice for further level columns (aura.write_book) is reported the same way."""
    case = B.make_case(13)
    case["per_row"] = True
    path = tmp_path / "per_row.aura"
    names = B.write_case(case, path)
    rep = aura.read(path, replay=True)
    assert rep["value_columns"] == names and rep["not_carried"] == ["tag"]
    tab = aura.read(path)
    assert len(tab["tag"]) == sum(len(b["index"]) for b in rep["blocks"])
    # write_book: the planner decides how a further level column is stored; the arrays say which it is
    n = 400
    rng = np.random.default_rng(1)
    side = (np.arange(n) % 2).astype(np.int8)
    t = {"ts": np.arange(n, dtype=np.int64) // 3, "side": side,
         "price": np.where(side == 0, 999 - rng.integers(0, 5, n), 1001 + rng.integers(0, 5, n)).astype(np.int64),
         "qty": rng.integers(0, 9, n), "orders": rng.integers(0, 1 << 20, n)}
    p2 = tmp_path / "planned.aura"
    aura.write_book(p2, t, ts="ts", side="side", price="price", qty="qty", snapshot=False)
    rep2 = aura.read(p2, replay=True)
    assert rep2["value_columns"][0] == "qty"
    assert set(rep2["value_columns"][1:]) | set(rep2["not_carried"]) == {"orders"}


def test_wide_snapshot_table_with_two_values(tmp_path):
    """A wide snapshot table with a second column per level, stored as a book (fold=True): the fold takes the price
    and the quantity of each level; the second value stays a column of the message, exact in the table read. The
    arrays then carry one value. (Snapshot books with several values per level through the level columns are in the
    generated cases: every message a clearing snapshot.)"""
    rng = np.random.default_rng(5)
    n, depth = 300, 4
    mid = 10000 + np.cumsum(rng.integers(-1, 2, n))
    t = {"ts": np.arange(n, dtype=np.int64) * 10}
    for side, sg in (("bid", -1), ("ask", 1)):
        for i in range(depth):
            t[f"{side}_px_{i}"] = (mid + sg * (i + 1)).astype(np.int64)
            t[f"{side}_qty_{i}"] = rng.integers(1, 50, n).astype(np.int64)
            t[f"{side}_orders_{i}"] = rng.integers(1, 9, n).astype(np.int64)
    path = tmp_path / "wide.aura"
    aura.write(path, t, fold=True)
    assert aura.info(path).get("order_book")
    rep = aura.read(path, replay=True)
    assert len(rep["value_columns"]) == 1 and rep["not_carried"] == []
    back = aura.read(path, as_float=False)
    for k, v in t.items():
        assert np.array_equal(np.asarray(back[k]), v), k
    # None: no C check without the header of a source checkout (the tests copied elsewhere)
    assert B.check_step(path, "wide") in (None, sum(len(b["index"]) for b in rep["blocks"]))


def test_snapshot_only_book_with_values(tmp_path):
    """Every message a clearing snapshot of the top levels with two values per level (what a wide snapshot table
    with two values per level is as a book)"""
    rng = np.random.default_rng(11)
    rows, mid = [], 5000
    for m in range(120):
        mid += int(rng.integers(-1, 2))
        for side in (0, 1):
            for i in range(int(rng.integers(0, 6))):
                rows.append((m, 1, side, mid - 1 - i if side == 0 else mid + 1 + i, int(rng.integers(1, 30)), int(rng.integers(0, 5))))
    st = B.check_case(_hand(rows, 2, block=64), tmp_path / "snap.aura")
    assert st["clears"] > 0 and st["blocks"] > 1


def test_flags_and_arguments(tmp_path):
    case = B.make_case(5)
    path = tmp_path / "f.aura"
    B.write_case(case, path)
    lib = C.load_lib()
    B._api(lib)
    f, rp = c_void_p(), c_void_p()
    assert lib.aura_file_open_path(byref(f), str(path).encode(), 1) == 0
    try:
        n = lib.aura_file_num_blocks(f)
        assert lib.aura_file_read_replay(f, 0, n, 1, 1, 1 << 8, byref(rp)) == ERR_ARGS   # the quantity stays
        assert lib.aura_file_read_replay(f, 0, n, 1, 1, 1 << 16, byref(rp)) == ERR_ARGS
        assert lib.aura_replay_values(None) == 0 and lib.aura_replay_value_column(None, 0) == -1
        assert lib.aura_replay_column_state(None, 0) == 0
    finally:
        lib.aura_file_close(f)


@pytest.mark.parametrize("chunk", range(4))
def test_generated_value_books(tmp_path, chunk):
    seen = {}
    for seed in FAST_SEEDS[chunk::4]:
        st = B.check_case(B.make_case(seed), tmp_path / f"v{seed}.aura")
        seen[st["nv"]] = seen.get(st["nv"], 0) + 1
    assert len(seen) >= 4, f"values per level covered: {seen}"


def test_positive_control_a_wrong_value_is_caught(tmp_path):
    """Each check sees a single wrong value: a file whose first resting level has its second value changed by one
    disagrees with the naive book of the unchanged case in the Python loop and in the batched call"""
    case = B.make_case(next(s for s in range(60) if B.make_case(s)["nv"] >= 2))
    want, _ = B.naive_replay(B.case_messages(case))
    m, e = next((i, j) for i, msg in enumerate(case["messages"]) for j, ev in enumerate(msg[2]) if ev[2][0] > 0)
    s, p, v = case["messages"][m][2][e]
    case["messages"][m][2][e] = (s, p, (v[0], v[1] + 1) + v[2:])
    path = tmp_path / "pc.aura"
    B.write_case(case, path)
    got, _ = B.loop_replay(aura.read(path, replay=True))
    assert got != want and sum(g != w for g, w in zip(got, want)) >= 1
    with B.Arrays(path) as a:
        assert a.batched([37]) != want

@pytest.mark.skipif(not os.environ.get("AURA_BOOK_SWEEP"), reason="set AURA_BOOK_SWEEP=<number of seeds>")
def test_value_book_sweep(tmp_path):
    count = int(os.environ["AURA_BOOK_SWEEP"])
    fails = B.sweep(200000, count, tmp_path, max(1, min(4, os.cpu_count() or 1)))
    assert not fails, (f"{len(fails)} of {count} seeds fail, first: {fails[:5]}; run one alone with "
                       f"PYTHONPATH=python python python/tests/book_values.py sweep {fails[0][0]} 1 1")
