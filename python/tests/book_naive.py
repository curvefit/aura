"""The naive reference order book: deliberately slow and obviously correct.

Every later change to the core's order-book code is checked against this file (test_book_reference.py),
so it stays plain: one dict per side, Python integers, a full sort whenever the top of the book is asked
for. No numpy, no caching, no incremental best price.

Semantics, from docs/SPEC.md section 7 and the docstrings of ``aura.write_book`` and ``aura.read``:

- A book event is (time, side, price in ticks, quantity, snapshot flag); side 0 is the bid side, 1 the ask
  side. Events come in messages, and the book is observed after every message.
- A quantity of 0 removes the level (SPEC 7.3 "wipe"); removing a level that does not rest is a no-op.
  Any other quantity sets the level, so a later event in the same message wins.
- A clearing snapshot message replaces the book: after its events are applied, every resting level of
  either side that none of its events touched is removed (SPEC 7.6). That equals "clear, then apply".
- The depth-K view lists the K best resting levels of each side: bids highest price first, asks lowest
  first (SPEC 7.7). A missing level is price INT64_MIN and quantity 0. Crossed books are not repaired.

``messages_from_rows`` turns the flat rows of ``write_book`` into messages with the rule its docstring
states: a new message starts where the time, the snapshot flag or a message column changes, or where the
side goes from ask back to bid; only the first message of a run of snapshot messages with the same time
clears the book. ``messages_from_wide`` does the same for a wide snapshot table: every row is a clearing
snapshot listing its bid levels, then its ask levels, each side best level first.
"""
from __future__ import annotations

from typing import Iterable, Sequence

MISSING_PX = -(1 << 63)
BID, ASK = 0, 1


class NaiveBook:
    def __init__(self) -> None:
        self.sides: tuple[dict[int, int], dict[int, int]] = ({}, {})  # price -> quantity > 0

    def copy(self) -> "NaiveBook":
        b = NaiveBook()
        b.sides = (dict(self.sides[BID]), dict(self.sides[ASK]))
        return b

    def apply(self, side: int, price: int, qty: int) -> None:
        if qty < 0:
            raise ValueError("an order book quantity cannot be negative")
        if qty == 0:
            self.sides[side].pop(price, None)
        else:
            self.sides[side][price] = qty

    def apply_message(self, clear: bool, events: Iterable[tuple[int, int, int]]) -> None:
        touched: set[tuple[int, int]] = set()
        for side, price, qty in events:
            self.apply(side, price, qty)
            touched.add((side, price))
        if clear:
            for side in (BID, ASK):
                for price in list(self.sides[side]):
                    if (side, price) not in touched:
                        del self.sides[side][price]

    def top(self, side: int, k: int) -> list[tuple[int, int]]:
        prices = sorted(self.sides[side], reverse=(side == BID))[:k]
        levels = [(p, self.sides[side][p]) for p in prices]
        return levels + [(MISSING_PX, 0)] * (k - len(levels))

    def levels(self) -> tuple[list[tuple[int, int]], list[tuple[int, int]]]:
        """The whole book, each side best level first."""
        return self.top(BID, len(self.sides[BID])), self.top(ASK, len(self.sides[ASK]))


def replay(messages: Sequence[tuple[bool, list[tuple[int, int, int]]]], k: int,
           start: NaiveBook | None = None) -> list[tuple[list[tuple[int, int]], list[tuple[int, int]]]]:
    """The depth-k view (bids, asks) after every message, from an empty book or a copy of `start`."""
    book = start.copy() if start is not None else NaiveBook()
    out = []
    for clear, events in messages:
        book.apply_message(clear, events)
        out.append((book.top(BID, k), book.top(ASK, k)))
    return out


def book_after(messages: Sequence[tuple[bool, list[tuple[int, int, int]]]]) -> NaiveBook:
    book = NaiveBook()
    for clear, events in messages:
        book.apply_message(clear, events)
    return book


def messages_from_rows(ts: Sequence[int], side: Sequence[int], price: Sequence[int], qty: Sequence[int],
                       snapshot: Sequence[bool | None] | None = None, keys: Sequence[Sequence[object]] = ()) \
        -> tuple[list[tuple[bool, list[tuple[int, int, int]]]], list[int]]:
    """(messages, first row of each message) from flat update rows; side 1 = ask.

    The snapshot flag is a message column: a change of it (a null included) starts a message, and only a
    true flag (not a null) makes a snapshot."""
    msgs: list[tuple[bool, list[tuple[int, int, int]]]] = []
    starts: list[int] = []
    snaps = list(snapshot) if snapshot is not None else [False] * len(ts)
    for i in range(len(ts)):
        new = i == 0 or ts[i] != ts[i - 1] or (side[i - 1] == ASK and side[i] == BID) \
            or snaps[i] != snaps[i - 1] or any(col[i] != col[i - 1] for col in keys)
        if new:
            run = i > 0 and snaps[i - 1] is True and ts[i] == ts[i - 1]
            msgs.append((snaps[i] is True and not run, []))
            starts.append(i)
        msgs[-1][1].append((int(side[i]), int(price[i]), int(qty[i])))
    return msgs, starts


def messages_from_wide(bids: Sequence[Sequence[tuple[int, int] | None]],
                       asks: Sequence[Sequence[tuple[int, int] | None]]) \
        -> list[tuple[bool, list[tuple[int, int, int]]]]:
    """One clearing snapshot per row; a level given as None is absent from that row."""
    msgs = []
    for row_b, row_a in zip(bids, asks):
        ev = [(BID, p, q) for lv in row_b if lv is not None for p, q in [lv]]
        ev += [(ASK, p, q) for lv in row_a if lv is not None for p, q in [lv]]
        msgs.append((True, ev))
    return msgs
