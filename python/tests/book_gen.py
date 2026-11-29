"""Synthetic order books for the book test rig: seeded, deterministic, built to be awkward.

``make_case(seed)`` returns one book. The seed picks the shape (an L2 update feed for ``aura.write_book``
or a top-N snapshot table for ``aura.write``) and every parameter: depth from 1 to over 1,000 levels,
level spacing from 1 tick to 10**15 ticks, prices around 0, negative, or a few levels from either int64
limit, sparse books with gaps, crossed and empty books, large jumps of the best price, single-update and
bursty messages, the same level touched twice in one message, snapshots on most messages or almost none,
quantities that undo, repeat or go to zero, huge quantities, integer ticks or exact decimal floats, an
extra per-level column, and blocks as small as the writer allows. No real provider sends books like
these, and any provider could.

A case holds the table to write, the writer's keyword arguments, the decimal scale of its price and
quantity columns (0 for integer ticks) and the book events as integer ticks, from which the naive book
(book_naive.py) is built. Column names are neutral; the writer is told which column is which, except for
wide tables, whose level columns ``aura.write`` finds by name (the API requires a pattern such as
``bid_0_price``).
"""
from __future__ import annotations

from dataclasses import dataclass, field
from typing import Any

import numpy as np

import book_naive as N

I64MIN, I64MAX = -(1 << 63), (1 << 63) - 1
# Decimal floats stay below 2**49 ticks: then ticks / 10**s (s <= 8) is a double from which the ticks
# come back exactly (round(v * 10**s)), so the floats are exact decimals of the written scale.
F53 = (1 << 49) - 1


@dataclass
class Case:
    seed: int
    kind: str                      # "flat" (write_book) or "wide" (write of a top-N snapshot table)
    table: dict[str, Any]
    kw: dict[str, Any]
    scale_px: int                  # decimals of the price column as written (0: int64 ticks)
    scale_q: int
    messages: list = field(default_factory=list)   # naive book input, integer ticks
    starts: list = field(default_factory=list)     # first row of each message (flat)
    desc: dict[str, Any] = field(default_factory=dict)


def _pick(rng: np.random.Generator, options: list) -> Any:
    return options[int(rng.integers(len(options)))]


def _params(rng: np.random.Generator, big: bool) -> dict[str, Any]:
    p: dict[str, Any] = {}
    p["depth"] = _pick(rng, [1, 1, 2, 3, 5, 10, 30, 63, 64, 65, 200] + ([1200] if big else [130]))
    p["tick"] = _pick(rng, [1, 1, 1, 2, 7, 100, 10**6, 10**12, 10**15])
    p["decimal"] = bool(rng.random() < 0.3)            # floats ticks / 10**s instead of int64 ticks
    lim = F53 if p["decimal"] else I64MAX
    p["base"] = _pick(rng, ["zero", "mid", "neg", "max", "min", "wide"])
    p["gap"] = _pick(rng, [1, 1, 2, 5, 50])             # mean spacing of resting levels, in level steps
    p["cross"] = _pick(rng, [0.0, 0.0, 0.0, 0.05, 0.5])  # share of events placed on the wrong side of mid
    p["jump"] = _pick(rng, [0.0, 0.0, 0.01, 0.1])        # chance per message of a large best-price jump
    p["snap"] = _pick(rng, [0.0, 0.0, 0.001, 0.02, 0.2, 0.9])
    p["burst"] = _pick(rng, ["single", "small", "mixed", "big"])
    p["dup"] = _pick(rng, [0.0, 0.05, 0.3])             # chance an event repeats a level of its message
    p["qty"] = _pick(rng, ["small", "small", "wide", "huge"]) if not p["decimal"] else _pick(rng, ["small", "wide"])
    p["undo"] = _pick(rng, [0.0, 0.2, 0.6])
    p["block"] = _pick(rng, [16, 16, 17, 33, 100, 65536])
    p["same_ts"] = _pick(rng, [0.0, 0.3, 0.9])          # chance a message reuses the previous time
    p["seq"] = bool(rng.random() < 0.5)                  # a message-id column passed as message_columns
    p["extra"] = _pick(rng, [None, None, "level", "message"])
    p["sort_sides"] = bool(rng.random() < 0.85)          # rows bids then asks; else interleaved (splits)
    p["coding"] = _pick(rng, ["book", "book", "lead", "auto", "previous"])
    p["profile"] = _pick(rng, ["default", "default", "fast", "small"])
    p["ts_back"] = _pick(rng, [0.0, 0.0, 0.0, 0.02])
    p["scale"] = int(rng.integers(1, 9)) if p["decimal"] else 0
    p["qscale"] = int(rng.integers(0, 7)) if p["decimal"] else 0
    p["lim"] = lim
    if p["decimal"]:
        p["tick"] = min(p["tick"], 10**6)
    return p


def _mid(rng: np.random.Generator, p: dict[str, Any]) -> int:
    lim, span = p["lim"], p["tick"] * p["depth"] * p["gap"] * 4
    return {
        "zero": 0,
        "mid": int(rng.integers(1, 10**9)) * p["tick"] % (lim // 2),
        "neg": -int(rng.integers(1, 10**9)) * p["tick"] % (lim // 2),
        "max": lim - min(span // 3, lim // 4),
        "min": -lim + min(span // 3, lim // 4),
        "wide": 0,
    }[p["base"]]


def _qty(rng: np.random.Generator, p: dict[str, Any]) -> int:
    k = p["qty"]
    if k == "small":
        return int(rng.integers(1, 10))
    if k == "wide":
        return int(rng.integers(1, 1 << int(rng.integers(1, 50))))
    return _pick(rng, [I64MAX, I64MAX - 1, 1, int(rng.integers(1, I64MAX, dtype=np.int64)), 1 << 62])


def _price(p: dict[str, Any], mid: int, side: int, off: int, crossed: bool) -> int | None:
    """Level `off` (>= 0) away from the mid on `side`, or None outside the price range."""
    step = (off + 1) * p["tick"]
    if p["base"] == "wide":            # the two sides near opposite int64 limits: wrapping residuals
        lo, hi = -p["lim"] + 1 + (mid % 997), p["lim"] - (mid % 991)
        px = (hi - step) if side == N.BID else (lo + step)
        px = px if not crossed else ((lo + step) if side == N.BID else (hi - step))
    else:
        sgn = -1 if (side == N.BID) != crossed else 1
        px = mid + sgn * step
    if not -p["lim"] <= px <= p["lim"] or px == I64MIN:
        return None
    return px


class _Model:
    """The generator's own idea of the book, to pick plausible levels (not the oracle)."""

    def __init__(self) -> None:
        self.cur: tuple[dict[int, int], dict[int, int]] = ({}, {})
        self.prev: tuple[dict[int, int], dict[int, int]] = ({}, {})

    def set(self, side: int, px: int, q: int) -> None:
        self.prev[side][px] = self.cur[side].get(px, 0)
        if q:
            self.cur[side][px] = q
        else:
            self.cur[side].pop(px, None)


def _event(rng: np.random.Generator, p: dict[str, Any], mdl: _Model, mid: int, side: int) -> tuple[int, int] | None:
    levels = mdl.cur[side]
    want_more = len(levels) < p["depth"]
    r = rng.random()
    if levels and (r < 0.55 or not want_more):
        px = _pick(rng, list(levels))
        r2 = rng.random()
        if not want_more and r2 < 0.5:
            return px, 0
        if r2 < p["undo"] and mdl.prev[side].get(px, 0) > 0:
            return px, mdl.prev[side][px]               # back to the value before
        if r2 < p["undo"] + 0.1:
            return px, levels[px]                       # the same value again
        if r2 < p["undo"] + 0.2:
            return px, 0
        return px, _qty(rng, p)
    off = int(rng.geometric(1.0 / p["gap"])) - 1 + int(rng.integers(0, max(1, p["depth"])))
    px = _price(p, mid, side, off, bool(rng.random() < p["cross"]))
    if px is None:
        return None
    if rng.random() < 0.05:
        return px, 0                                    # removes a level that may not rest
    return px, _qty(rng, p)


def _flat(seed: int, rng: np.random.Generator, big: bool) -> Case:
    p = _params(rng, big)
    n_msg = int(rng.integers(60, 900 if big else 400))
    if p["depth"] >= 200:
        n_msg = min(n_msg, 200 if big else 120)
        p["snap"] = min(p["snap"], 0.02)
    mdl = _Model()
    mid = _mid(rng, p)
    t = int(rng.integers(0, 1 << 60))
    rows: list[tuple[int, int, int, int, bool, int, int]] = []   # ts, side, px, q, snap, seq, extra
    seq = 0
    budget = 60000 if big else 12000
    for _m in range(n_msg):
        if len(rows) > budget:
            break
        if rng.random() >= p["same_ts"]:
            t += int(rng.geometric(0.3)) if rng.random() < 0.95 else int(rng.integers(1, 1 << 30))
        if rng.random() < p["ts_back"]:
            t -= int(rng.integers(1, 1000))      # time going backwards: the window check skips such books
        if rng.random() < p["jump"]:
            mid += int(rng.integers(-1, 2)) * p["tick"] * int(rng.integers(10, 10**6))
            mid = max(-p["lim"] // 2, min(p["lim"] // 2, mid)) if p["base"] not in ("max", "min") else mid
        seq += 1
        x_msg = int(rng.integers(0, 100))
        if rng.random() < p["snap"]:
            # a snapshot: the model's book with some changes, listed bids then asks, sometimes split into a
            # run of messages with the same time (an ask followed by a bid starts the next message)
            for _ in range(int(rng.integers(0, 3))):
                for side in (N.BID, N.ASK):
                    ev = _event(rng, p, mdl, mid, side)
                    if ev is not None:
                        mdl.set(side, *ev)
            ev_rows = [(s, px, q) for s in (N.BID, N.ASK) for px, q in sorted(mdl.cur[s].items(), reverse=(s == N.BID))]
            if rng.random() < 0.1 and ev_rows:
                ev_rows.append(ev_rows[int(rng.integers(len(ev_rows)))])   # a level listed twice
            if not ev_rows or rng.random() < 0.05:
                px = _price(p, mid, N.BID, 0, False)
                ev_rows = [(N.BID, px if px is not None else 0, 0)]       # an empty book after the snapshot
                mdl.cur[N.BID].clear(), mdl.cur[N.ASK].clear()
            if rng.random() < 0.3 and len(ev_rows) > 2:
                cut = int(rng.integers(1, len(ev_rows)))
                ev_rows = ev_rows[cut:] + ev_rows[:cut]
            for s, px, q in ev_rows:
                rows.append((t, s, px, q, True, seq, x_msg))
            continue
        kind = p["burst"]
        if kind == "single":
            n_ev = 1
        elif kind == "small":
            n_ev = int(rng.integers(1, 6))
        elif kind == "mixed":
            n_ev = 1 if rng.random() < 0.5 else int(rng.integers(1, 3 * p["depth"] + 3))
        else:
            n_ev = int(rng.integers(1, 4 * p["depth"] + 40))
        evs: list[tuple[int, int, int]] = []
        for _ in range(n_ev):
            if evs and rng.random() < p["dup"]:
                s, px, _q = evs[int(rng.integers(len(evs)))]
                q = _pick(rng, [0, _qty(rng, p), _q])
            else:
                s = int(rng.integers(0, 2))
                e = _event(rng, p, mdl, mid, s)
                if e is None:
                    continue
                px, q = e
            evs.append((s, px, q))
            mdl.set(s, px, q)
        if not evs:
            continue
        if p["sort_sides"]:
            evs.sort(key=lambda e: e[0])                     # stable: bids, then asks, each in event order
        for s, px, q in evs:
            rows.append((t, s, px, q, False, seq, x_msg))
    if not rows:
        rows.append((t, 0, 0, 1, False, 1, 0))

    ts = np.array([r[0] for r in rows], np.int64)
    side = np.array([r[1] for r in rows], np.int8)
    px_t = [r[2] for r in rows]
    q_t = [r[3] for r in rows]
    snap = np.array([r[4] for r in rows], np.bool_)
    table: dict[str, Any] = {"t": ts, "s": side}
    if p["decimal"]:
        table["p"] = np.array(px_t, np.float64) / 10.0 ** p["scale"]
        table["q"] = np.array(q_t, np.float64) / 10.0 ** p["qscale"]
    else:
        table["p"] = np.array(px_t, np.int64)
        table["q"] = np.array(q_t, np.int64)
    kw: dict[str, Any] = {"ts": "t", "side": "s", "price": "p", "qty": "q", "block_size": p["block"],
                          "price_coding": p["coding"], "profile": p["profile"]}
    has_snap = p["snap"] > 0 or rng.random() < 0.2
    snap_vals: list[bool | None] = snap.tolist()
    if has_snap:
        table["f"] = snap
        kw["snapshot"] = "f"
        if rng.random() < 0.2:   # null flags (not a snapshot) on some messages that are not snapshots
            msg_null = rng.random(seq + 2) < 0.3
            nulls = np.array([msg_null[r[5]] and not r[4] for r in rows], np.bool_)
            table["f"] = np.ma.masked_array(snap, nulls)
            snap_vals = [None if n else bool(v) for v, n in zip(snap.tolist(), nulls.tolist())]
    else:
        kw["snapshot"] = False
    if p["seq"]:
        table["m"] = np.array([r[5] for r in rows], np.int64)
        kw["message_columns"] = ["m"]
    if p["extra"] == "level":
        table["x"] = rng.integers(0, 50, len(rows)).astype(np.int64)
    elif p["extra"] == "message":
        table["x"] = np.array([r[6] for r in rows], np.int64)     # constant within a message
    keys = [table["m"].tolist()] if p["seq"] else []
    msgs, starts = N.messages_from_rows(ts.tolist(), side.tolist(), px_t, q_t,
                                        snap_vals if has_snap else None, keys)
    if p["decimal"]:   # the ticks really are what the floats say
        assert all(int(round(v * 10.0 ** p["scale"])) == t_ for v, t_ in zip(table["p"].tolist(), px_t))
        assert all(int(round(v * 10.0 ** p["qscale"])) == t_ for v, t_ in zip(table["q"].tolist(), q_t))
    desc = {k: v for k, v in p.items() if k != "lim"}
    desc.update(rows=len(rows), messages=len(msgs))
    return Case(seed, "flat", table, kw, p["scale"], p["qscale"], msgs, starts, desc)


def _wide(seed: int, rng: np.random.Generator) -> Case:
    p = _params(rng, False)
    nlev = _pick(rng, [2, 3, 5, 10, 25, 60])
    p["depth"] = nlev
    n_rows = int(rng.integers(20, 400))
    missing = _pick(rng, ["none", "nan", "nan"]) if p["decimal"] or rng.random() < 0.5 else \
        _pick(rng, ["none", "null"])
    as_float = p["decimal"] or missing == "nan"
    if as_float:
        p["lim"] = F53
        p["tick"] = min(p["tick"], 10**6)
        p["qty"] = _pick(rng, ["small", "wide"])
        if p["base"] in ("max", "min", "wide"):
            p["base"] = "neg"
    # Half the tables are clean top-N snapshots as exchanges send them (levels best first, no repeats, no
    # crossed levels, ticks that keep a block's prices close): the shape the snapshot merge replay takes. A
    # generator of its own, so the other draws of the seed stay as they were.
    clean = bool(np.random.default_rng([seed, 0xC1EA]).random() < 0.5)
    if clean:
        p["cross"], p["dup"], p["tick"], p["jump"] = 0.0, 0.0, min(p["tick"], 100), min(p["jump"], 0.01)
    mid = _mid(rng, p)
    t = int(rng.integers(0, 1 << 60))
    pattern = _pick(rng, ["{s}_{i}_{w}", "{s}s[{i}].{w}", "{s}_{w}_{i}"])
    first = _pick(rng, [0, 1])
    words = _pick(rng, [("price", "size"), ("price", "qty"), ("px", "amount")])
    bids_rows: list[list[tuple[int, int] | None]] = []
    asks_rows: list[list[tuple[int, int] | None]] = []
    ts = []
    for _r in range(n_rows):
        if rng.random() >= p["same_ts"]:
            t += int(rng.geometric(0.2))
        ts.append(t)
        if rng.random() < p["jump"]:
            mid += int(rng.integers(-1, 2)) * p["tick"] * int(rng.integers(10, 10**5))
        mid += int(rng.integers(-2, 3)) * p["tick"]
        rows_side = []
        for side in (N.BID, N.ASK):
            have = nlev if missing == "none" else int(rng.integers(0, nlev + 1)) if rng.random() < 0.3 else nlev
            lv: list[tuple[int, int] | None] = []
            off = 0
            for _i in range(have):
                off += int(rng.geometric(1.0 / p["gap"])) if p["gap"] > 1 else 1
                px = _price(p, mid, side, off, bool(rng.random() < p["cross"]))
                if px is None:
                    px = _price(p, 0, side, off, False)
                    px = 0 if px is None else px
                q = _qty(rng, p) if rng.random() > 0.05 else 0          # a listed level with quantity 0
                if lv and rng.random() < p["dup"]:
                    px = lv[int(rng.integers(len(lv)))][0]              # the same price listed twice
                lv.append((px, q))
            if lv and rng.random() < 0.1 and not clean:
                rng.shuffle(lv)                                          # levels not in book order
            rows_side.append(lv + [None] * (nlev - len(lv)))
        bids_rows.append(rows_side[0])
        asks_rows.append(rows_side[1])
    table: dict[str, Any] = {"ts": np.array(ts, np.int64)}
    cols_px, cols_q = {}, {}
    for side, name, rows in ((N.BID, "bid", bids_rows), (N.ASK, "ask", asks_rows)):
        for i in range(nlev):
            pxv = [r[i][0] if r[i] is not None else None for r in rows]
            qv = [r[i][1] if r[i] is not None else None for r in rows]
            if as_float:
                pa_ = np.array([np.nan if v is None else v / 10.0 ** p["scale"] for v in pxv], np.float64)
                qa_ = np.array([np.nan if v is None else v / 10.0 ** p["qscale"] for v in qv], np.float64)
            else:
                absent = np.array([v is None for v in pxv], np.bool_)
                pa_ = np.array([0 if v is None else v for v in pxv], np.int64)
                qa_ = np.array([0 if v is None else v for v in qv], np.int64)
                if missing == "null":    # missing deep levels as nulls of int64 columns
                    pa_, qa_ = np.ma.masked_array(pa_, absent), np.ma.masked_array(qa_, absent.copy())
            cols_px[(side, i)] = (pattern.format(s=name, i=i + first, w=words[0]), pa_)
            cols_q[(side, i)] = (pattern.format(s=name, i=i + first, w=words[1]), qa_)
    order = [(s, i) for s in (N.BID, N.ASK) for i in range(nlev)]
    if rng.random() < 0.5:
        order = [(s, i) for i in range(nlev) for s in (N.BID, N.ASK)]
    for key in order:
        table[cols_px[key][0]] = cols_px[key][1]
        table[cols_q[key][0]] = cols_q[key][1]
    msgs = N.messages_from_wide(bids_rows, asks_rows)
    desc = {k: v for k, v in p.items() if k != "lim"}
    desc.update(levels=nlev, rows=n_rows, missing=missing, pattern=pattern, words=words, clean=clean)
    kw = {"block_size": p["block"], "profile": p["profile"], "price_coding": p["coding"]}
    return Case(seed, "wide", table, kw, p["scale"], p["qscale"], msgs, list(range(n_rows)), desc)


def make_case(seed: int, big: bool = False) -> Case:
    """The book of `seed`: three in four are L2 update feeds, one in four top-N snapshot tables."""
    rng = np.random.default_rng([seed, 0xB00C])
    if rng.random() < 0.25:
        return _wide(seed, rng)
    return _flat(seed, rng, big)
