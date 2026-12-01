"""The replay calls for backtest logic on hand-written books: aura_replay_book_messages (the top once per message),
aura_replay_book_changes (the rows that changed the top) and aura_replay_book_at (the top at a list of times),
through the Python wrapper aura.ReplayBook, with the answers written out by hand. Every book also goes through
the rig (book_rig.check_replay): the naive book after every message, and the three calls with call sizes 1, 7, 8,
9, 64 and 4,096 against an independent replay. The generated books of the sweep run the same rig
(test_book_reference.py, test_book_values.py).

A message never spans two blocks (blocks are cut between messages), so "across a block boundary" is a call that
asks for more than the block has left."""
from __future__ import annotations

import numpy as np
import pytest

import aura
import book_gen as G
import book_naive as N
import book_rig as R
from test_book_reference import _flat


def _open(case, tmp_path):
    path = tmp_path / "hand.aura"
    R.write_case(case, path)
    with R.CoreFile(path) as f:
        R.check_replay(case, path, f)
    rep = aura.read(path, replay=True)
    return rep, aura.ReplayBook(rep)


def _tops(rep, r):
    """[(bid price or None, bid size, ask price or None, ask size)] of a call's answers"""
    blk = rep["blocks"][r["block"]]
    tops = zip(*(r[k].tolist() for k in ("bid_index", "ask_index", "bid_size", "ask_size")))
    return [(b, bq, a, aq) for b, a, bq, aq in (R._price_top(blk, t) for t in tops)]


def _all_at(rep, book, clock, times):
    times, out, calls = np.asarray(times, np.int64), [], 0
    while len(out) < len(times):
        r = book.at(clock, times[len(out):])
        out += _tops(rep, r)
        calls += 1
        assert calls <= len(times) + len(rep["blocks"]) + 1
    return out


# t, side (1 = ask), price, size: one row per message but the fifth; a side and then the book empties
ROWS = [(1, 0, 100, 5), (2, 1, 101, 7), (3, 0, 100, 0), (4, 1, 101, 0), (5, 0, 99, 2), (5, 1, 102, 3),
        (6, 0, 99, 2),      # the same size again: not a change
        (7, 0, 99, 9),      # the size at the best alone
        (8, 1, 105, 4)]     # behind the best: not a change
TOPS = [(100, 5, None, 0), (100, 5, 101, 7), (None, 0, 101, 7), (None, 0, None, 0), (99, 2, 102, 3), (99, 2, 102, 3),
        (99, 9, 102, 3), (99, 9, 102, 3)]


def test_once_per_message_empty_side_and_a_book_that_empties(tmp_path):
    rep, book = _open(_flat(ROWS), tmp_path)
    assert rep["group_rows"].tolist() == [1, 1, 1, 1, 2, 1, 1, 1] and len(rep["blocks"]) == 1
    got, ends = [], []
    for n in (1, 1, 3, 64):                       # one message per call, then calls that end inside and past the block
        r = book.messages(n)
        got += _tops(rep, r)
        ends += r["row_end"].tolist()
    assert got == TOPS and ends == [1, 2, 3, 4, 6, 7, 8, 9]
    r = book.messages(5)
    assert r["done"] == 0 and len(r["bid_index"]) == 0, "past the end of the read"


def test_changed_rows_both_forms(tmp_path):
    rep, book = _open(_flat(ROWS), tmp_path)
    r = book.changes(4096)
    assert r["done"] == 9 and r["row"].tolist() == [0, 1, 2, 3, 4, 5, 7] and r["group"].tolist() == [0, 1, 2, 3, 4, 4, 6]
    assert _tops(rep, r) == TOPS[:4] + [(99, 2, None, 0), (99, 2, 102, 3), (99, 9, 102, 3)]
    assert book.changes(8)["done"] == 0
    book = aura.ReplayBook(rep)                   # a best index alone: the size at the best (row 7) is no change
    rows = []
    for n in (1, 1, 2, 1, 4096):
        r = book.changes(n, levels_only=True)
        rows += r["row"].tolist()
    assert rows == [0, 1, 2, 3, 4, 5]


def test_top_at_times_before_on_between_after_and_repeated(tmp_path):
    rep, book = _open(_flat(ROWS), tmp_path)
    clock, none = rep["columns"]["t"], (None, 0, None, 0)
    times = [-5, 0, 0, 1, 1, 2, 4, 4, 5, 6, 6, 7, 8, 8, 9, 1000, 1000]
    want = [none, none, none, TOPS[0], TOPS[0], TOPS[1], TOPS[3], TOPS[3], TOPS[4], TOPS[5], TOPS[5], TOPS[6], TOPS[7],
            TOPS[7], TOPS[7], TOPS[7], TOPS[7]]
    assert _all_at(rep, book, clock, times) == want
    # after the last message every ask is the last top; a second clock with equal times: the last of them counts
    assert _all_at(rep, book, clock, [9, 2000]) == [TOPS[7]] * 2
    book = aura.ReplayBook(rep)
    assert _all_at(rep, book, [10, 10, 10, 20, 20, 30, 30, 30], [9, 10, 19, 20, 29, 30]) == \
        [none, TOPS[2], TOPS[2], TOPS[4], TOPS[4], TOPS[7]]
    # mixed with the other calls on one book: two messages, then asks, then the changed rows of the rest
    book = aura.ReplayBook(rep)
    assert _tops(rep, book.messages(2)) == TOPS[:2]
    assert _all_at(rep, book, clock, [0, 2, 3, 5]) == [TOPS[1], TOPS[1], TOPS[2], TOPS[4]]
    r = book.changes(64)
    assert r["done"] == 3 and r["row"].tolist() == [7] and r["group"].tolist() == [6]
    with pytest.raises(ValueError):
        book.at(clock[:-1], [1])
    # an ask that falls inside a message a rows call stopped in: the book as it stands, and the message goes on
    book = aura.ReplayBook(rep)
    assert book.changes(5)["done"] == 5
    assert _all_at(rep, book, clock, [4]) == [(99, 2, None, 0)]
    r = book.messages(1)
    assert _tops(rep, r) == [TOPS[4]] and r["row_end"].tolist() == [6]


def test_snapshot_message_the_top_after_its_clears(tmp_path):
    # t, side, price, size, snapshot flag: the snapshot at t = 2 replaces the book, its levels 100 and 101 go
    rows = [(1, 0, 100, 5, False), (1, 1, 101, 5, False), (2, 0, 99, 1, True), (2, 1, 103, 2, True),
            (3, 0, 98, 4, False)]
    rep, book = _open(_flat(rows, snapshot=True), tmp_path)
    assert _tops(rep, book.messages(8)) == [(100, 5, 101, 5), (99, 1, 103, 2), (99, 1, 103, 2)]
    book = aura.ReplayBook(rep)
    r = book.changes(8)
    # row 2 rests behind the best bid 100; the message's last row carries its clears, which uncover 99 and 103
    assert r["row"].tolist() == [0, 1, 3] and _tops(rep, r) == [(100, 5, None, 0), (100, 5, 101, 5), (99, 1, 103, 2)]
    assert _all_at(rep, aura.ReplayBook(rep), rep["columns"]["t"], [1, 2, 3]) == [(100, 5, 101, 5), (99, 1, 103, 2), (99, 1, 103, 2)]


def test_messages_without_rows_inside_a_step(tmp_path):
    """Wide snapshots on fixed prices (no clears): snapshot 8 lists its levels with size 0 (the book empties by its
    rows), snapshots 9 to 13 are empty (no rows, nothing to clear), then the levels come back. The empty messages
    lie inside one step of aura_replay_book_changes, so the message of each changed row after them must skip 5
    messages: with AVX2 the pack counts a mark per row where a message starts, which the empty messages share, and
    the call takes the message numbers of that step from the walk over the group counts instead."""
    n = 40
    px, q = np.full(n, 5.0), np.array([2.0 + i % 3 for i in range(n)])
    q[8] = 0.0
    px[9:14] = q[9:14] = np.nan
    tab = {"ts": np.arange(n, dtype=np.int64)}
    for side, sgn in (("bid", -1), ("ask", 1)):
        for i in range(2):
            tab[f"{side}_{i}_price"] = px + (100 if side == "ask" else 0) + sgn * i
            tab[f"{side}_{i}_size"] = q.copy()
    lv = [[(int(p), float(s)), (int(p) - 1, float(s))] if not np.isnan(p) else [None, None] for p, s in zip(px, q)]
    la = [[(int(p) + 100, float(s)), (int(p) + 101, float(s))] if not np.isnan(p) else [None, None] for p, s in zip(px, q)]
    case = G.Case(-5, "wide", tab, {"block_size": 64}, 0, 0, N.messages_from_wide(lv, la), list(range(n)), {})
    rep, book = _open(case, tmp_path)
    gr = rep["group_rows"].tolist()
    assert gr[8:15] == [4, 0, 0, 0, 0, 0, 4] and len(rep["blocks"]) == 1 and len(rep["blocks"][0]["clear_group"]) == 0
    r = book.changes(4096)
    msg = np.repeat(np.arange(n), gr)
    assert r["done"] == sum(gr) and r["group"].tolist() == msg[r["row"]].tolist()
    assert r["row"].tolist()[16:21] == [32, 33, 34, 35, 36] and r["group"].tolist()[16:21] == [8, 8, 8, 8, 14]


@pytest.mark.parametrize("levels", [40, 1500])
def test_long_messages_and_calls_across_blocks(tmp_path, levels):
    """Messages of `levels` rows (1,500: longer than the calls' scratch of 1,024 rows) in blocks of 16 messages:
    calls that end inside a message and calls that ask for more than the block has left"""
    rows, t = [], 0
    for m in range(40):
        t += 1
        if m % 3 == 0:      # a long message: every bid level rewritten, best last
            rows += [(t, 0, 10_000 - levels + i, 1 + (m + i) % 7) for i in range(levels)]
        elif m % 3 == 1:    # one row
            rows.append((t, 1, 10_001 + m, 3))
        else:               # the best bid goes, the next one shows
            rows += [(t, 0, 10_000 - 1, 0), (t, 1, 10_001, 1 + m)]
    case = _flat(rows)
    rep, book = _open(case, tmp_path)
    assert len(rep["blocks"]) == 3 and int(rep["group_rows"].max()) == levels
    naive = R.naive_arrays(R.N.replay(case.messages, 1), 1)
    want = [(int(naive["bid_px"][m, 0]), int(naive["bid_qty"][m, 0]), int(naive["ask_px"][m, 0]), int(naive["ask_qty"][m, 0]))
            for m in range(40)]
    want = [(None if b == R.N.MISSING_PX else b, bq, None if a == R.N.MISSING_PX else a, aq) for b, bq, a, aq in want]
    got, done = [], []
    while True:
        r = book.messages(64)                     # more than a block has: the call stops at the block's end
        if r["done"] == 0:
            break
        got += _tops(rep, r)
        done.append(r["done"])
    assert got == want and done == [16, 16, 8]
    # the changed rows, in calls that end inside the long messages: the last listed row of a message is its top
    book, last = aura.ReplayBook(rep), {}
    for b, blk in enumerate(rep["blocks"]):
        left = len(blk["index"])
        while left:
            r = book.changes(min(left, 700))
            assert r["block"] == b and r["done"] == min(left, 700)
            left -= r["done"]
            for g, top in zip(r["group"].tolist(), _tops(rep, r)):
                last[int(blk["group0"]) + g] = top
    assert all(last[m] == want[m] for m in last) and len(last) >= 27
    asks = np.arange(0, 42)
    assert _all_at(rep, aura.ReplayBook(rep), rep["columns"]["t"], asks) == [(None, 0, None, 0)] + want + [want[-1]]
