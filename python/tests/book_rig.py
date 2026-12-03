"""The book test rig: write a synthetic book with the core, read it back, and compare with the naive book.

The checks (each raises AssertionError with the first difference it finds):

- ``check_rows``: the table reads back exactly, bit for bit, as a whole and block by block (``aura.scan``).
- ``check_depth``: the depth view after every message equals the naive book at depth 1, a middle depth and
  the largest depth the core offers (64, which covers the whole book when it has at most 64 levels).
- ``check_blocks``: each block read on its own, from the starting book it stores, gives the naive book
  after every message (replay of all earlier blocks); and, without the naive book, the core's book at the
  end of block N with the first message of block N+1 applied equals the core's first view of block N+1.
- ``check_window``: a time-window read gives the naive book on exactly the messages in the window.
- ``check_float_view``: with as_float=True the view is ticks / 10**scale (SPEC 7.7), NaN for a missing price.

Run as a script for the instruction-set check (``isa-digest``) and the large sweep (``sweep``); see main().
"""
from __future__ import annotations

import ctypes
import hashlib
import json
import os
import sys
from ctypes import POINTER, byref, c_int64, c_uint8, c_void_p
from pathlib import Path
from typing import Any

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))

import aura  # noqa: E402
from aura import _core as C  # noqa: E402
import capi  # noqa: E402,F401  (declares the container read API this rig calls)

import book_gen as G  # noqa: E402
import book_naive as N  # noqa: E402
import sweep_guard  # noqa: E402

MAX_DEPTH = 64  # the core's depth view stops at 64 levels (aura_file_read_depth_ex)


# ---------------------------------------------------------------------------------------------- writing

def write_case(case: G.Case, path: Path) -> None:
    if case.kind == "flat":
        aura.write_book(path, case.table, **case.kw)
    else:
        aura.write(path, case.table, fold=True, **case.kw)  # the opt-in: plain columns by default
        assert aura.info(path).get("order_book"), f"seed {case.seed}: wide table was not stored as a book"


# ------------------------------------------------------------------------------------------- C API reads

class CoreFile:
    """A file opened through the C API: block layout, book column scales and depth views of block ranges."""

    def __init__(self, path: Path) -> None:
        self.lib = C.load_lib()
        self.ptr = c_void_p()
        rc = self.lib.aura_file_open_path(byref(self.ptr), str(path).encode(), 1)
        assert rc == 0, f"open failed: {rc}"
        sc = self.lib.aura_file_schema(self.ptr).contents
        columns = [sc.columns[i] for i in range(sc.num_columns)]
        px = [s for s in columns if s.pred_op == C.AURA_OP_LADDER]
        st = [s for s in columns if s.pred_op == C.AURA_OP_STATE]
        assert px and st, "not an order-book file"
        self.px_scale = 0 if px[0].phys_kind == C.AURA_KIND_INT64 else int(px[0].scale)
        self.q_scale = 0 if st[0].phys_kind == C.AURA_KIND_INT64 else int(st[0].scale)
        self.nblocks = int(self.lib.aura_file_num_blocks(self.ptr))
        self.block_rows = []
        for b in range(self.nblocks):
            bi = self.lib.aura_file_block_info(self.ptr, b).contents
            self.block_rows.append((int(bi.parent_row0), int(bi.parent_rows), int(bi.child_row0), int(bi.child_rows)))

    def close(self) -> None:
        if self.ptr:
            self.lib.aura_file_close(self.ptr)
            self.ptr = c_void_p()

    def __enter__(self) -> "CoreFile":
        return self

    def __exit__(self, *a: Any) -> None:
        self.close()

    def depth(self, b0: int, b1: int, k: int, as_float: bool = False) -> dict[str, np.ndarray]:
        m = sum(self.block_rows[b][1] for b in range(b0, b1))
        dt = np.float64 if as_float else np.int64
        out = {n: np.zeros((m, k), dt) for n in ("bid_px", "bid_qty", "ask_px", "ask_qty")}
        ts = np.zeros(m, np.int64)
        tn = np.zeros(m, np.uint8)
        if m:
            rc = self.lib.aura_file_read_depth_ex(
                self.ptr, b0, b1, k, int(as_float), ts.ctypes.data_as(POINTER(c_int64)),
                tn.ctypes.data_as(POINTER(c_uint8)), *(out[n].ctypes.data_as(c_void_p) for n in
                                                       ("bid_px", "bid_qty", "ask_px", "ask_qty")), 1, 1)
            assert rc == 0, f"aura_file_read_depth_ex({b0}, {b1}, {k}) failed: {rc}"
        return out


# --------------------------------------------------------------------------------------------- compare

def naive_arrays(views: list, k: int) -> dict[str, np.ndarray]:
    m = len(views)
    out = {n: np.zeros((m, k), np.int64) for n in ("bid_px", "bid_qty", "ask_px", "ask_qty")}
    for i, (bids, asks) in enumerate(views):
        for j in range(k):
            out["bid_px"][i, j], out["bid_qty"][i, j] = bids[j]
            out["ask_px"][i, j], out["ask_qty"][i, j] = asks[j]
    return out


def to_case_ticks(core: dict[str, np.ndarray], case: G.Case, f: CoreFile) -> dict[str, np.ndarray]:
    """Core ticks (file scales) -> ticks of the scales the case was written with."""
    assert f.px_scale <= case.scale_px and f.q_scale <= case.scale_q, \
        f"file scales {f.px_scale}/{f.q_scale} above the written {case.scale_px}/{case.scale_q}"
    fp, fq = 10 ** (case.scale_px - f.px_scale), 10 ** (case.scale_q - f.q_scale)
    out = {}
    for n, v in core.items():
        v = v.copy()
        if n.endswith("_px") and fp != 1:
            ok = v != N.MISSING_PX
            v[ok] *= fp
        elif n.endswith("_qty") and fq != 1:
            v *= fq
        out[n] = v
    return out


def compare_views(core: dict[str, np.ndarray], want: dict[str, np.ndarray], what: str,
                  msg_index: np.ndarray | None = None) -> None:
    assert core.keys() >= want.keys()
    for n in ("bid_px", "bid_qty", "ask_px", "ask_qty"):
        a, b = core[n], want[n]
        assert a.shape == b.shape, f"{what}: {n} shape {a.shape}, naive {b.shape}"
        if not np.array_equal(a, b):
            i = int(np.flatnonzero((a != b).any(axis=1))[0])
            j = int(np.flatnonzero(a[i] != b[i])[0])
            m = int(msg_index[i]) if msg_index is not None else i
            side = n[:3]
            raise AssertionError(
                f"{what}: message {m}, {side} level {j}: core "
                f"({core[side + '_px'][i, j]}, {core[side + '_qty'][i, j]}) vs naive "
                f"({want[side + '_px'][i, j]}, {want[side + '_qty'][i, j]}); core row {core[side + '_px'][i, :4].tolist()} "
                f"naive row {want[side + '_px'][i, :4].tolist()}")


def _bits(a: np.ndarray) -> np.ndarray:
    a = np.ascontiguousarray(a)
    return a.view(f"u{a.dtype.itemsize}") if a.dtype.kind == "f" else a


def compare_tables(got: dict[str, Any], want: dict[str, Any], what: str) -> None:
    assert list(got) == list(want), f"{what}: columns {list(got)} != {list(want)}"
    for n in want:
        gm, wm = np.ma.getmaskarray(got[n]), np.ma.getmaskarray(want[n])
        assert np.array_equal(gm, wm), f"{what}: {n} nulls differ"
        g, w = np.ma.getdata(got[n]).copy(), np.ma.getdata(want[n]).copy()
        if wm.any():
            g[wm], w[wm] = 0, 0
        assert g.dtype == w.dtype, f"{what}: {n} dtype {g.dtype} != {w.dtype}"
        assert g.shape == w.shape, f"{what}: {n} shape {g.shape} != {w.shape}"
        if not np.array_equal(_bits(g), _bits(w)):
            i = int(np.flatnonzero(_bits(g) != _bits(w))[0])
            raise AssertionError(f"{what}: {n} row {i}: read {g[i]!r}, written {w[i]!r}")


# ------------------------------------------------------------------------------------------------ checks

def depths_for(case: G.Case) -> list[int]:
    real = real_depth(case)
    mid = max(1, min(MAX_DEPTH, (real + 1) // 2, 10))
    return sorted({1, mid, MAX_DEPTH})


def real_depth(case: G.Case) -> int:
    if "real_depth" not in case.desc:
        book, d = N.NaiveBook(), 0
        for clear, ev in case.messages:
            book.apply_message(clear, ev)
            d = max(d, len(book.sides[0]), len(book.sides[1]))
        case.desc["real_depth"] = d
    return case.desc["real_depth"]


def check_rows(case: G.Case, path: Path) -> None:
    compare_tables(aura.read(path), case.table, f"seed {case.seed} rows")
    # one column at a time: a price-only read may skip the book replay (lead coding), a quantity-only
    # read needs it; both must give the same values
    if case.kind == "flat":
        one = [case.kw["price"], case.kw["qty"], case.kw["side"]]
    else:
        one = [n for n in case.table if n != "ts"][:4]
    for n in one:
        compare_tables(aura.read(path, columns=[n]), {n: case.table[n]}, f"seed {case.seed} column {n} alone")
    if case.kind != "flat":
        return
    # block by block: each block's message and level rows rebuild its slice of the flat table
    names = [n for n in case.table if n != case.kw["side"]]
    msg_cols = {c["name"] for c in aura.info(path)["stored_columns"] if c["level"] == "message"}
    r0 = 0
    for bi, blk in enumerate(aura.scan(path)):
        nb, na = blk["_bids_count"], blk["_asks_count"]
        nrows = int(nb.sum() + na.sum())
        want = {n: case.table[n][r0:r0 + nrows] for n in names}  # masks kept
        side_w = np.asarray(case.table[case.kw["side"]])[r0:r0 + nrows]
        is_ask = np.concatenate([np.r_[np.zeros(b, bool), np.ones(a, bool)] for b, a in zip(nb, na)]) \
            if len(nb) else np.zeros(0, bool)
        assert np.array_equal(is_ask, side_w == 1), f"seed {case.seed} block {bi}: sides differ"
        for n in names:
            v = blk[n]
            if n in msg_cols:
                v = np.ma.repeat(v, nb + na) if np.ma.isMaskedArray(v) else np.repeat(v, nb + na)
            compare_tables({n: v}, {n: want[n]}, f"seed {case.seed} block {bi}")
        r0 += nrows
    assert r0 == len(case.table["t"]), f"seed {case.seed}: blocks hold {r0} rows, wrote {len(case.table['t'])}"


def check_depth(case: G.Case, path: Path, f: CoreFile, messages: list | None = None) -> None:
    msgs = case.messages if messages is None else messages
    views = N.replay(msgs, MAX_DEPTH)
    for k in depths_for(case):
        core = to_case_ticks(f.depth(0, f.nblocks, k), case, f)
        compare_views(core, naive_arrays([(b[:k], a[:k]) for b, a in views], k), f"seed {case.seed} depth {k}")
    # the public API gives the same view
    k = depths_for(case)[-1]
    pub = aura.read(path, depth=k, as_float=False)
    ref = f.depth(0, f.nblocks, k)
    for n in ref:
        assert np.array_equal(pub[n], ref[n]), f"seed {case.seed}: aura.read(depth={k}) differs from the C API in {n}"


def check_blocks(case: G.Case, f: CoreFile, messages: list | None = None, starts: list | None = None) -> int:
    """Returns the number of block boundaries compared without the naive book (full-depth books only)."""
    msgs = case.messages if messages is None else messages
    k = MAX_DEPTH
    views = N.replay(msgs, k)
    full = real_depth(case) <= k
    prev_end = None
    literal = 0
    for b in range(f.nblocks):
        p0, pn, _c0, _cn = f.block_rows[b]
        if pn == 0:
            continue
        core = to_case_ticks(f.depth(b, b + 1, k), case, f)
        want = naive_arrays(views[p0:p0 + pn], k)
        compare_views(core, want, f"seed {case.seed} block {b} read alone (stored starting book + replay)",
                      np.arange(p0, p0 + pn))
        if prev_end is not None and full:
            # rule 2 without the naive book: the core's end-of-block book, plus the first message of the
            # next block, is what the next block's stored starting book gives after that message
            start = N.NaiveBook()
            for side, pre in ((N.BID, "bid"), (N.ASK, "ask")):
                for px, q in zip(prev_end[pre + "_px"].tolist(), prev_end[pre + "_qty"].tolist()):
                    if px != N.MISSING_PX:
                        start.sides[side][px] = q
            got = N.replay([msgs[p0]], k, start)
            compare_views({n: v[:1] for n, v in core.items()}, naive_arrays(got, k),
                          f"seed {case.seed}: end of block {b - 1} + message {p0} vs block {b}'s first view")
            literal += 1
        prev_end = {n: v[-1] for n, v in core.items()}
    return literal


def check_window(case: G.Case, path: Path, f: CoreFile, rng: np.random.Generator) -> None:
    ts = np.asarray(case.table["t" if case.kind == "flat" else "ts"])
    starts = np.asarray(case.starts)
    mts = ts[starts]
    if len(mts) < 3 or (np.diff(mts) < 0).any():
        return
    lo = int(mts[int(rng.integers(len(mts) // 2, len(mts)))])
    hi = int(mts[min(len(mts) - 1, int(np.searchsorted(mts, lo, "right")) + int(rng.integers(0, 50)))])
    k = depths_for(case)[-1]
    got = aura.read(path, start=lo, end=hi, depth=k, as_float=False)
    sel = np.flatnonzero((mts >= lo) & (mts <= hi))
    views = N.replay(case.messages, k)
    want = naive_arrays([views[i] for i in sel], k)
    compare_views(to_case_ticks(got, case, f), want, f"seed {case.seed} window [{lo}, {hi}]", sel)


def check_float_view(case: G.Case, f: CoreFile) -> None:
    k = depths_for(case)[-1]
    ticks = f.depth(0, f.nblocks, k)
    fl = f.depth(0, f.nblocks, k, as_float=True)
    for n in ticks:
        sc = f.px_scale if n.endswith("_px") else f.q_scale
        w = ticks[n].astype(np.float64) / 10.0 ** sc
        if n.endswith("_px"):
            w[ticks[n] == N.MISSING_PX] = np.nan
        assert np.array_equal(_bits(np.where(np.isnan(fl[n]), np.nan, fl[n])), _bits(np.where(np.isnan(w), np.nan, w))), \
            f"seed {case.seed}: float depth view {n} is not ticks / 10**{sc}"


def _replay_api(lib: Any) -> None:
    """argtypes of the stepping helper (the binding does not wrap it; the rig drives it through the C API)"""
    if getattr(lib, "_rig_replay", False):
        return
    lib.aura_replay_book_open.argtypes = [c_void_p, POINTER(c_void_p)]
    lib.aura_replay_book_rows.argtypes = [c_void_p, c_int64, c_void_p, c_void_p, c_void_p, c_void_p]
    lib.aura_replay_book_rows.restype = c_int64
    lib.aura_replay_book_close.argtypes = [c_void_p]
    lib.aura_replay_book_close.restype = None
    lib._rig_replay = True


def helper_rows(f: CoreFile, step: int) -> list[tuple[np.ndarray, ...]]:
    """The core's apply (aura_replay_book_rows, `step` rows per call): per block, the best bid and ask index and size
    after every row"""
    lib = f.lib
    _replay_api(lib)
    rp, bk, out = c_void_p(), c_void_p(), []
    assert lib.aura_file_read_replay(f.ptr, 0, f.nblocks, 1, 1, 0, byref(rp)) == 0, "aura_file_read_replay failed"
    try:
        assert lib.aura_replay_book_open(rp, byref(bk)) == 0
        for b in range(lib.aura_replay_num_blocks(rp)):
            o = lib.aura_replay_block(rp, b).contents
            st = np.uint32 if o.size_width == 32 else np.int64
            res = (np.zeros(o.rows, np.uint32), np.zeros(o.rows, np.uint32), np.zeros(o.rows, st), np.zeros(o.rows, st))
            got = 0
            while got < o.rows:
                k = lib.aura_replay_book_rows(bk, min(step, o.rows - got),
                                              *(a[got:].ctypes.data_as(c_void_p) for a in res))
                assert k > 0, f"block {b}: aura_replay_book_rows returned {k} at row {got} of {o.rows}"
                got += k
            out.append(res)
    finally:
        if bk:
            lib.aura_replay_book_close(bk)
        lib.aura_replay_free(rp)
    return out


def loop_replay(rep: dict[str, Any], on_book: Any = None, tops: list | None = None) -> tuple[list, list]:
    """An independent replay of the arrays (heaps, no batches): the best (index, size) of each side after every
    row, per block, and the whole book after every group as ([(price, size)] bids, asks), best first. With on_book
    each book is handed to on_book(book) and not kept: the books of a deep case after every one of its messages
    are gigabytes of tuples (1,200 levels a side after 15,000 messages held 5.6 GB in one sweep worker). With
    tops, per block (the top before the block's first message, [the top after every message and its clears]) is
    appended to it, each top as the rows are: (bid index, ask index, bid size, ask size)."""
    import heapq
    rows, books, gr = [], [], rep["group_rows"]
    for o in rep["blocks"]:
        nb, nt, px = int(o["bid_levels"]), len(o["start"]), o["price"]
        bk, heaps = [int(v) for v in o["start"]], ([], [])
        for i, v in enumerate(bk):
            if v > 0:
                heapq.heappush(heaps[i >= nb], i)
        def best(s: int) -> int:
            h = heaps[s]
            while h and bk[h[0]] <= 0:
                heapq.heappop(h)
            return h[0] if h else (nb if s == 0 else nt)
        idx, sz, out, r, ci = o["index"].tolist(), o["size"].tolist(), [], 0, 0
        cg, cx = o["clear_group"].tolist(), o["clear_index"].tolist()
        top = lambda: (lambda b0, b1: (b0, b1, bk[b0] if b0 < nb else 0, bk[b1] if b1 < nt else 0))(best(0), best(1))  # noqa: E731
        mt: list = []
        if tops is not None:
            tops.append((top(), mt))
        for g in range(int(o["group0"]), int(o["group0"]) + len(o["groups_rows"])):
            for _ in range(int(gr[g])):
                n, bk[idx[r]] = idx[r], sz[r]
                if sz[r] > 0:
                    heapq.heappush(heaps[n >= nb], n)
                b0, b1 = best(0), best(1)
                out.append((b0, b1, bk[b0] if b0 < nb else 0, bk[b1] if b1 < nt else 0))
                r += 1
            while ci < len(cg) and cg[ci] == g - int(o["group0"]):
                bk[cx[ci]], ci = 0, ci + 1
            book = tuple([(int(px[i]), bk[i]) for i in sorted(i for i in set(h) if bk[i] > 0)] for h in heaps)
            if tops is not None:   # the top is the first level of each side of the book the naive book is compared with
                t = top()
                assert [x[0] if x else None for x in book] == [(int(px[t[0]]), t[2]) if t[0] < nb else None,
                                                               (int(px[t[1]]), t[3]) if t[1] < nt else None]
                mt.append(t)
            if on_book is None:
                books.append(book)
            else:
                on_book(book)
        rows.append(out)
    return rows, books


CALL_SIZES = (1, 7, 8, 9, 64, 4096)


class _Outs:
    """Output arrays for a call for backtest logic (AuraTops), n entries each; sizes of dtype st"""

    def __init__(self, n: int, nv: int, st: Any) -> None:
        self.a = [np.full(n, 0xDEAD, np.uint32), np.full(n, 0xDEAD, np.uint32), np.full(n, 0xDEAD, st),
                  np.full(n, 0xDEAD, st)] + ([np.full(n, -7, np.int32), np.full(n, -7, np.int32)] if nv > 1 else [])

    def at(self, k: int) -> Any:
        p = [x[k:].ctypes.data_as(c_void_p) for x in self.a] + [None] * (6 - len(self.a))
        return byref(C.AuraTopsC(*p))

    def tops(self, i0: int, i1: int) -> list[tuple[int, ...]]:
        return list(zip(*(x[i0:i1].tolist() for x in self.a[:4])))

    def check_sources(self, blk: dict[str, Any], i0: int, i1: int, what: str) -> None:
        """several values: value 0 at each source is the size written beside it"""
        if len(self.a) == 6:
            name = next(iter(blk["values"]))
            piece = np.concatenate([blk["values"][name], blk["value_start"][name], [0]]).astype(np.int64)
            for src, sz in ((self.a[4], self.a[2]), (self.a[5], self.a[3])):
                assert np.array_equal(piece[src[i0:i1]], sz[i0:i1].astype(np.int64)), f"{what}: sizes differ from value 0 at the sources"


def _size_type(o: Any) -> Any:
    return np.uint32 if o.size_width == 32 else np.int64


def _eager_rows(blk: dict[str, Any], rows_b: list, top_b: tuple) -> tuple[tuple, list]:
    """The top before a block's first row and after every row as the rows-type calls leave the book: after a
    message's last row the top is the one after its clears and after the clears of the messages without rows that
    follow it"""
    prev, e = top_b[0], list(rows_b)
    ends = np.cumsum(blk["groups_rows"]).tolist()
    for g in sorted(set(blk["clear_group"].tolist())):
        if ends[g] == 0:
            prev = top_b[1][g]
        else:
            e[ends[g] - 1] = top_b[1][g]
    return prev, e


def _want_changes(blk: dict[str, Any], prev: tuple, e: list, i0: int, i1: int, levels_only: bool) -> list[int]:
    cut = 2 if levels_only else 4
    return [i for i in range(i0, i1) if e[i][:cut] != (e[i - 1] if i else prev)[:cut]]


def _check_changes_call(lib: Any, bk: Any, o: Any, blk: dict[str, Any], prev: tuple, e: list, row: int, m: int,
                        nv: int, levels_only: bool, with_group: bool, what: str) -> None:
    """One aura_replay_book_changes call of m rows at row `row` of the block against the tops e"""
    out, rw, gp, ch = _Outs(m, nv, _size_type(o)), np.full(m, 0xDEAD, np.uint32), np.full(m, 0xDEAD, np.uint32), c_int64(-1)
    k = lib.aura_replay_book_changes(bk, m, int(levels_only), out.at(0), rw.ctypes.data_as(c_void_p),
                                     gp.ctypes.data_as(c_void_p) if with_group else None, byref(ch))
    assert k == m, f"{what}: aura_replay_book_changes applied {k} of {m} rows at row {row}"
    want, got = _want_changes(blk, prev, e, row, row + m, levels_only), rw[:ch.value].tolist()
    if nv == 1:
        assert got == want, f"{what} rows {row}..{row + m}: changed rows {got[:8]} vs replay {want[:8]}"
    else:   # sources: every row that moved a best or wrote a best level, none that changed is missed
        assert set(want) <= set(got) and got == sorted(set(got)), f"{what} rows {row}..{row + m}: a changed row is missing"
        ix, ends = blk["index"], set((np.cumsum(blk["groups_rows"]) - 1).tolist())
        if not levels_only:
            assert all(int(ix[i]) in e[i][:2] or i in ends for i in set(got) - set(want)), f"{what}: a listed row did not touch a best"
    assert out.tops(0, ch.value) == [e[i] for i in got], f"{what} rows {row}..{row + m}: a changed row's top differs"
    out.check_sources(blk, 0, ch.value, what)
    if with_group:
        grp = np.repeat(np.arange(o.groups), blk["groups_rows"])
        assert gp[:ch.value].tolist() == grp[got].tolist(), f"{what} rows {row}..{row + m}: the message of a changed row differs"


def _price_top(blk: dict[str, Any], t: tuple) -> tuple:
    nb, nt = int(blk["bid_levels"]), len(blk["start"])
    return (int(blk["price"][t[0]]) if t[0] < nb else None, int(blk["price"][t[1]]) if t[1] < nt else None, int(t[2]), int(t[3]))


def _check_at(lib: Any, rp: Any, rep: dict[str, Any], tops: list, nv: int, clock: np.ndarray, asks: np.ndarray,
              skip: int, what: str) -> None:
    """aura_replay_book_at on a new book (after `skip` messages by aura_replay_book_messages): every ask against the
    top after the last message whose time is not above it, found by a plain walk"""
    flat, asks = [(b, t) for b, (_, mt) in enumerate(tops) for t in mt], np.ascontiguousarray(asks, np.int64)
    skip = min(skip, len(rep["blocks"][0]["groups_rows"]))
    g, want = skip, []
    for t in asks.tolist():
        while g < len(flat) and clock[g] <= t:
            g += 1
        want.append(_price_top(rep["blocks"][flat[g - 1][0]], flat[g - 1][1]) if g else _price_top(rep["blocks"][0], tops[0][0]))
    bk, n = c_void_p(), len(asks)
    assert lib.aura_replay_book_open(rp, byref(bk)) == 0
    try:
        assert lib.aura_replay_book_messages(bk, skip, None, None) == skip
        out, blocks, done, calls, bc = _Outs(n, nv, np.int64), np.zeros(n, np.int64), 0, 0, c_int64(-1)
        while done < n:
            m = min(3 * CALL_SIZES[calls % len(CALL_SIZES)] + 2, n - done)
            k = lib.aura_replay_book_at(bk, clock.ctypes.data_as(c_void_p), asks[done:].ctypes.data_as(c_void_p), m,
                                        out.at(done), byref(bc))
            assert 0 <= k <= m and 0 <= bc.value < len(rep["blocks"]), f"{what}: aura_replay_book_at returned {k}, block {bc.value}"
            blocks[done:done + k] = bc.value
            done, calls = done + k, calls + 1
            assert calls <= n + len(rep["blocks"]) + 8, f"{what}: aura_replay_book_at does not come to an end"
        have = [_price_top(rep["blocks"][int(blocks[i])], t) for i, t in enumerate(out.tops(0, n))]
        bad = next((i for i in range(n) if have[i] != want[i]), None)
        assert bad is None, f"{what}: ask {bad} (time {asks[bad]}) got {have[bad]} vs {want[bad]}"
        for b in set(blocks.tolist()):
            i = np.nonzero(blocks == b)[0]
            out.check_sources(rep["blocks"][b], int(i[0]), int(i[-1]) + 1, f"{what} block {b} asks")
    finally:
        lib.aura_replay_book_close(bk)


def check_backtest(f: CoreFile, rep: dict[str, Any], tops: list, rows: list, what: str) -> None:
    """The calls for backtest logic against the independent replay (loop_replay with tops, whose books the caller
    compared with the naive book), each with call sizes that change: aura_replay_book_messages (the top after every
    message), aura_replay_book_changes (the rows that changed the top, both forms, with and without the message of
    the row), the three and aura_replay_book_rows mixed on one book in a random order, and aura_replay_book_at
    (asks on, between, before and after the message times, repeated; on two clocks)"""
    lib = f.lib
    _replay_api(lib)
    rp = c_void_p()
    assert lib.aura_file_read_replay(f.ptr, 0, f.nblocks, 1, 1, 0, byref(rp)) == 0, "aura_file_read_replay failed"
    nv, books, calls = lib.aura_replay_values(rp), [c_void_p() for _ in range(4)], 0
    rng = np.random.default_rng(sum(len(t[1]) for t in tops))
    clock10 = np.arange(len(rep["group_rows"]), dtype=np.int64) * 10
    try:
        for bk in books:
            assert lib.aura_replay_book_open(rp, byref(bk)) == 0
        for b, blk in enumerate(rep["blocks"]):
            o = lib.aura_replay_block(rp, b).contents
            (start, want), ends = tops[b], np.cumsum(blk["groups_rows"]).tolist()
            prev, e = _eager_rows(blk, rows[b], tops[b])
            # once per message
            out, re_, got = _Outs(o.groups, nv, _size_type(o)), np.zeros(o.groups, np.int64), 0
            while got < o.groups:
                n = min(CALL_SIZES[calls % len(CALL_SIZES)], o.groups - got)
                calls += 1
                k = lib.aura_replay_book_messages(books[0], n, out.at(got), re_[got:].ctypes.data_as(c_void_p))
                assert k == n, f"{what} block {b}: aura_replay_book_messages gave {k} of {n} at message {got}"
                got += k
            have = out.tops(0, o.groups)
            bad = next((m for m in range(o.groups) if have[m] != want[m]), None)
            assert bad is None, f"{what} block {b} message {bad}: per-message top {have[bad]} vs replay {want[bad]}"
            assert re_.tolist() == ends, f"{what} block {b}: row_end differs"
            out.check_sources(blk, 0, o.groups, f"{what} block {b} messages")
            # the rows that changed the top
            for bk, levels_only in ((books[1], False), (books[2], True)):
                row = 0
                while row < o.rows:
                    n = min(CALL_SIZES[calls % len(CALL_SIZES)], o.rows - row)
                    calls += 1
                    _check_changes_call(lib, bk, o, blk, prev, e, row, n, nv, levels_only, not levels_only or calls % 2 == 0,
                                        f"{what} block {b} changes")
                    row += n
            # mixed: rows, changed rows and messages in turn on one book; a rows-type call leaves the position
            # after every message that ends at its last row, a message call steps whole messages
            bk, row, g, stale = books[3], 0, 0, False
            while True:
                kind, n = int(rng.integers(0, 4)), int(rng.choice(CALL_SIZES[:5]))
                if kind == 3:   # an ask before the next message: the top as the book stands (also inside a message)
                    gn = int(np.searchsorted(ends, row, side="right")) if stale else g
                    if gn < o.groups:
                        now = (e[row - 1] if row else prev) if stale else (want[g - 1] if g else start)
                        out, bc = _Outs(1, nv, np.int64), c_int64(-1)
                        ask = np.array([10 * (int(blk["group0"]) + gn) - 5], np.int64)
                        assert lib.aura_replay_book_at(bk, clock10.ctypes.data_as(c_void_p), ask.ctypes.data_as(c_void_p), 1,
                                                       out.at(0), byref(bc)) == 1 and bc.value == b
                        assert out.tops(0, 1) == [now], \
                            f"{what} block {b}: mixed calls, the top at row {row} before message {gn}: {out.tops(0, 1)} vs {now}"
                    continue    # the position is the same: inside a message it stays there
                if stale and kind == 2:
                    g, stale = int(np.searchsorted(ends, row, side="right")), False
                if kind == 2 or row == o.rows:
                    if stale:
                        g, stale = int(np.searchsorted(ends, row, side="right")), False
                    n = o.groups - g if row == o.rows else min(n, o.groups - g)
                    if n == 0:
                        break
                    out, re_ = _Outs(n, nv, _size_type(o)), np.zeros(n, np.int64)
                    assert lib.aura_replay_book_messages(bk, n, out.at(0), re_.ctypes.data_as(c_void_p)) == n
                    assert out.tops(0, n) == want[g:g + n] and re_.tolist() == ends[g:g + n], \
                        f"{what} block {b}: mixed calls, messages {g}..{g + n} differ"
                    g, row = g + n, ends[g + n - 1]
                    continue
                n = min(n, o.rows - row)
                if kind == 0:
                    out = _Outs(n, 1, _size_type(o))
                    assert lib.aura_replay_book_rows(bk, n, *(x.ctypes.data_as(c_void_p) for x in out.a)) == n
                    assert out.tops(0, n) == rows[b][row:row + n], f"{what} block {b}: mixed calls, rows {row}..{row + n} differ"
                else:
                    _check_changes_call(lib, bk, o, blk, prev, e, row, n, nv, False, True, f"{what} block {b} mixed")
                row, stale = row + n, True
        assert lib.aura_replay_book_messages(books[0], 5, None, None) == 0, f"{what}: messages past the end of the read"
        ch = c_int64(-1)
        o1 = _Outs(4, nv, np.int64)
        assert lib.aura_replay_book_changes(books[1], 4, 0, o1.at(0), o1.a[0].ctypes.data_as(c_void_p), None, byref(ch)) == 0 \
            and ch.value == 0, f"{what}: changes past the end of the read"
        # the top at a list of times: the message number as the clock, and the first message column the file has
        ng = len(rep["group_rows"])
        if rep["blocks"] and ng:
            clocks = [np.arange(ng, dtype=np.int64) * 10]
            clocks += [np.ascontiguousarray(c, np.int64) for c in rep["columns"].values() if c.dtype == np.int64][:1]
            for ci, clock in enumerate(clocks):
                lo, hi, n = int(clock.min()), int(clock.max()), min(3 * ng + 16, 6000)
                span = max(hi - lo, 1)
                asks = np.concatenate([clock[rng.integers(0, ng, n // 2)], clock[rng.integers(0, ng, n // 8)] + 1,
                                       lo + (rng.random(n // 4) * span).astype(np.int64),
                                       np.array([lo - 9, lo - 9, lo - 1, lo, hi, hi + 1, hi + 7, hi + 7], np.int64)])
                asks = np.sort(asks if lo > -(1 << 62) and hi < (1 << 62) else clock[rng.integers(0, ng, n)])
                for skip in (0, 3):
                    _check_at(lib, rp, rep, tops, nv, clock, asks, skip, f"{what} clock {ci} skip {skip}")
                dense = np.sort(np.repeat(asks[: n // 16], 40))   # many asks per message: the fills
                _check_at(lib, rp, rep, tops, nv, clock, dense, 0, f"{what} clock {ci} dense")
                for step in (5, 23, 211):                          # few asks per message: the search per ask
                    _check_at(lib, rp, rep, tops, nv, clock, asks[step // 2::step], step % 4, f"{what} clock {ci} one ask in {step}")
    finally:
        for bk in books:
            if bk:
                lib.aura_replay_book_close(bk)
        lib.aura_replay_free(rp)


def check_backtest_file(path: Path, what: str) -> None:
    """check_backtest for any book file (the replay arrays replayed by loop_replay, no naive book)"""
    rep = aura.read(path, replay=True)
    with CoreFile(path) as f:
        for b, o in enumerate(rep["blocks"]):
            o["groups_rows"] = rep["group_rows"][int(o["group0"]):int(o["group0"]) + f.block_rows[b][1]]
        tops: list = []
        rows, _ = loop_replay(rep, lambda book: None, tops)
        check_backtest(f, rep, tops, rows, what)


_STEP_CHECKERS: dict[str, list] = {}


def step_checkers(lib: Any) -> list[tuple[str, Any]]:
    """book_step_check.c (the inline one-by-one step of aura.h on every row of a file) built as C11 and as C++17
    into shared libraries linked to the core under test, once per process: [(language, step_check function)]. A
    language whose compiler is missing is left out; C must build. Empty when no aura.h is found."""
    import subprocess
    import tempfile
    lib_path = os.path.abspath(lib._name)
    if lib_path in _STEP_CHECKERS:
        return _STEP_CHECKERS[lib_path]
    here = Path(__file__).resolve().parent
    src, out = here / "book_step_check.c", []
    # the header of a source checkout (an installed package without one, tests copied elsewhere, or Windows: no C check)
    inc = None if os.name == "nt" else next(
        (c for c in (here.parent.parent / "csrc", C._find_csrc()) if c and (c / "aura.h").is_file()), None
    )
    if inc is None:
        _STEP_CHECKERS[lib_path] = out
        return out
    d = Path(tempfile.mkdtemp(prefix="aura_step_check_"))
    for lang, cc, std in (("c11", os.environ.get("CC", "cc"), ["-std=c11", "-x", "c"]),
                          ("c++17", os.environ.get("CXX", "c++"), ["-std=c++17", "-x", "c++"])):
        so = d / f"step_check_{lang.replace('+', 'p')}.so"
        cmd = [cc, "-O2", "-Wall", "-Wextra", "-Werror", "-shared", "-fPIC", f"-I{inc}", *std, str(src), "-x", "none",
               lib_path, f"-Wl,-rpath,{os.path.dirname(lib_path)}", "-o", str(so)]
        try:
            r = subprocess.run(cmd, capture_output=True, text=True)
        except FileNotFoundError:
            assert lang != "c11", f"no C compiler {cc!r} for book_step_check.c"
            continue
        assert r.returncode == 0, f"{lang} build of book_step_check.c failed: {' '.join(cmd)}\n{r.stderr}"
        fn = ctypes.CDLL(str(so)).step_check
        fn.argtypes = [ctypes.c_char_p, POINTER(c_int64)]
        fn.restype = c_int64
        out.append((lang, fn))
    _STEP_CHECKERS[lib_path] = out
    return out


def check_step(f: CoreFile, path: Path, what: str) -> int:
    """The inline step (both forms, every width) against the batched call and a plain scan on every row of the file,
    in C and C++; returns the rows compared (None without a header to build the check with)"""
    rows = None
    for lang, fn in step_checkers(f.lib):
        res = (c_int64 * 5)()
        rc = fn(str(path).encode(), res)
        assert rc == 0, f"{what}: step_check ({lang}) failed with {rc}"
        assert res[1] == res[2] == res[3] == 0, (f"{what}: rows that differ from the batched call ({lang}): aura_step "
                                                 f"{res[1]}, aura_step_levels {res[2]}, plain scan {res[3]} of {res[0]}")
        rows = res[0]
    return rows


def check_replay(case: G.Case, path: Path, f: CoreFile, messages: list | None = None) -> None:
    """The replay arrays (aura.read(replay=True)) replayed by the core's helper and by an independent loop: the
    same best bid and ask after every row, and the loop's book after every message equals the naive book"""
    msgs = case.messages if messages is None else messages
    rep = aura.read(path, replay=True)
    for b, o in enumerate(rep["blocks"]):
        o["groups_rows"] = rep["group_rows"][int(o["group0"]):int(o["group0"]) + f.block_rows[b][1]]
    # the loop's book after every message against the naive book, one message at a time (neither list is kept)
    fp, fq = 10 ** (case.scale_px - f.px_scale), 10 ** (case.scale_q - f.q_scale)
    nb_ = N.NaiveBook()
    seen = [0]

    def same_book(book: tuple) -> None:
        m = seen[0]
        assert m < len(msgs), f"seed {case.seed}: more groups than the {len(msgs)} messages"
        nb_.apply_message(*msgs[m])
        nbids, nasks = nb_.levels()
        got = ([(p * fp, q * fq) for p, q in book[0]], [(p * fp, q * fq) for p, q in book[1]])
        want = ([x for x in nbids if x[1] > 0], [x for x in nasks if x[1] > 0])
        assert got == want, f"seed {case.seed} message {m}: replay arrays {got[0][:3]}|{got[1][:3]} vs naive {want[0][:3]}|{want[1][:3]}"
        seen[0] = m + 1

    tops: list = []
    rows, _ = loop_replay(rep, same_book, tops)
    assert seen[0] == len(msgs), f"seed {case.seed}: {seen[0]} groups vs {len(msgs)} messages"
    check_backtest(f, rep, tops, rows, f"seed {case.seed}")
    for step in (1, 37, 1 << 20):
        core = helper_rows(f, step)
        for b, (got, want) in enumerate(zip(core, rows)):
            w = np.array(want, dtype=np.int64).reshape(-1, 4)
            for j, name in enumerate(("bid index", "ask index", "bid size", "ask size")):
                bad = np.nonzero(got[j].astype(np.int64) != w[:, j])[0]
                assert not bad.size, (f"seed {case.seed} block {b} row {bad[0]} (step {step}): helper {name} "
                                      f"{got[j][bad[0]]} vs loop {w[bad[0], j]}")


def run_case(case: G.Case, d: Path, *, window: bool = True) -> dict[str, Any]:
    path = d / f"book_{case.seed}.aura"
    write_case(case, path)
    check_rows(case, path)
    with CoreFile(path) as f:
        check_depth(case, path, f)
        check_replay(case, path, f)
        check_step(f, path, f"seed {case.seed}")
        literal = check_blocks(case, f)
        if window:
            check_window(case, path, f, np.random.default_rng(abs(case.seed)))
        check_float_view(case, f)
        nblocks = f.nblocks
    return {"blocks": nblocks, "literal_boundaries": literal, "real_depth": real_depth(case),
            "messages": len(case.messages)}


# --------------------------------------------------------------------------------------- ISA digests

def digest_file(path: Path, case: G.Case) -> dict[str, str]:
    """Hashes of the file bytes and of everything read back from it."""
    out = {"file": hashlib.sha256(path.read_bytes()).hexdigest()}
    h = hashlib.sha256()
    for n, v in aura.read(path).items():
        h.update(n.encode())
        h.update(_bits(np.asarray(v)).tobytes())
    out["rows"] = h.hexdigest()
    with CoreFile(path) as f:
        for k in depths_for(case):
            for fl in (False, True):
                h = hashlib.sha256()
                for b in range(f.nblocks):
                    for n, v in f.depth(b, b + 1, k, fl).items():
                        h.update(_bits(v).tobytes())
                for n, v in f.depth(0, f.nblocks, k, fl).items():
                    h.update(_bits(v).tobytes())
                out[f"depth{k}{'f' if fl else ''}"] = h.hexdigest()
    return out


def isa_digests(seeds: list[int], d: Path, read_from: Path | None) -> dict[int, dict[str, str]]:
    """With read_from None: write each seed's file into d and digest it. Else digest the files in read_from."""
    out = {}
    for s in seeds:
        case = G.make_case(s)
        if read_from is None:
            path = d / f"book_{s}.aura"
            write_case(case, path)
        else:
            path = read_from / f"book_{s}.aura"
        out[s] = digest_file(path, case)
    return out


# ------------------------------------------------------------------------------- read results across versions

def read_digest(case: G.Case, path: Path) -> dict[str, Any]:
    """Hashes of what reads give back (not the file bytes): the table, its Arrow form, every column alone, and the
    depth views; for comparing two versions of the writer on the same case"""
    out: dict[str, Any] = {"bytes": path.stat().st_size}
    h = hashlib.sha256()
    for n, v in aura.read(path).items():
        h.update(n.encode())
        a = np.asarray(v)
        h.update(_bits(a).tobytes() if a.dtype != object else repr(a.tolist()).encode())
        if np.ma.isMaskedArray(v):
            h.update(np.ma.getmaskarray(v).tobytes())
    out["rows"] = h.hexdigest()
    t = aura.read(path, as_arrow=True)
    out["arrow"] = hashlib.sha256(repr([(f.name, str(f.type)) for f in t.schema]).encode() +
                                  b"".join(c.combine_chunks().to_string().encode() for c in t.columns)).hexdigest()
    for k in sorted(set(depths_for(case)) | {1}):
        for fl in (False, True):
            h = hashlib.sha256()
            for n, v in aura.read(path, depth=k, as_float=fl).items():
                h.update(n.encode())
                h.update(_bits(np.asarray(v)).tobytes())
            out[f"depth{k}{'f' if fl else ''}"] = h.hexdigest()
    return out


def read_digests(first: int, count: int, d: Path) -> dict[int, dict[str, Any]]:
    d.mkdir(parents=True, exist_ok=True)
    out = {}
    for s in range(first, first + count):
        case = G.make_case(s)
        path = d / f"book_{s}.aura"
        write_case(case, path)
        out[s] = read_digest(case, path)
    return out


# ---------------------------------------------------------------------- rename and shuffle (docs/SPEC.md 7.9)

def _roles_of(path: Path) -> dict[str, Any]:
    """The roles a file holds: time, side, price, quantity, snapshot flag (names), and the layout"""
    i = aura.info(path)
    roles: dict[str, Any] = {"layout": i.get("book_layout"), "time": i.get("time_column")}
    for c in i.get("stored_columns", []) + i["columns"]:
        if c.get("role") in ("side", "price", "quantity", "snapshot"):
            roles.setdefault(c["role"], c["name"])
    return roles


def rename_case(case: G.Case, d: Path) -> dict[str, Any]:
    """A flat case written as given, then with its columns renamed c0..cN and shuffled, roles stated (same size up to
    the name bytes, same plans), and with nothing stated (the core finds the roles, or refuses naming what to state)."""
    import random
    names = list(case.table)
    order = list(range(len(names)))
    random.Random(case.seed).shuffle(order)
    new = {names[i]: f"c{j}" for j, i in enumerate(order)}
    t2 = {new[names[i]]: case.table[names[i]] for i in order}
    a, b, c = d / f"r{case.seed}a.aura", d / f"r{case.seed}b.aura", d / f"r{case.seed}c.aura"
    write_case(case, a)
    kw = dict(case.kw)
    for k in ("ts", "side", "price", "qty"):
        kw[k] = new[kw[k]]
    if isinstance(kw.get("snapshot"), str):
        kw["snapshot"] = new[kw["snapshot"]]
    if kw.get("message_columns"):
        kw["message_columns"] = [new[x] for x in kw["message_columns"]]
    aura.write_book(b, t2, **kw)
    dn = sum(len(n.encode()) for n in names) - sum(len(n) for n in t2)
    ia, ib = aura.info(a), aura.info(b)
    pa_ = sorted((x["predictor"], x["context"], x["compressed_bytes"]) for x in ia["stored_columns"])
    pb_ = sorted((x["predictor"], x["context"], x["compressed_bytes"]) for x in ib["stored_columns"])
    stated = {"size_beyond_names": a.stat().st_size - b.stat().st_size - dn, "same_plans": pa_ == pb_}
    # nothing stated: only the block size and the profile; a book, or an error naming what to state
    want = _roles_of(b)
    try:
        aura.write_book(c, t2, block_size=kw["block_size"], profile=kw["profile"])
    except (aura.AuraError, ValueError, TypeError) as e:
        msg = str(e)
        sug = aura.suggest_book(t2)
        assert sug["message"] and sug["message"] in msg, (msg, sug)
        undecided = sorted(k for k, v in sug["roles"].items() if v["evidence"] is None)
        if "disagree" in msg:
            undecided = ["side direction"]
        return {**stated, "unstated": "error", "exact": True, "want": want, "got": {}, "error": msg,
                "undecided": ",".join(undecided)}
    try:
        compare_tables(aura.read(c), t2, "unstated")
        exact = True
    except AssertionError:
        exact = False
    got = _roles_of(c)
    found = "plain" if not aura.info(c)["order_book"] else ("same" if got == want else "other")
    if found == "other":  # other roles; the same book when every message's depth view is the same
        k = min(depths_for(case))
        dw, dg = aura.read(b, depth=k), aura.read(c, depth=k)
        if all(n in dg and np.array_equal(_bits(np.asarray(dw[n])), _bits(np.asarray(dg[n])))
               for n in ("bid_px", "bid_qty", "ask_px", "ask_qty")):
            found = "same view"
    return {**stated, "unstated": found, "exact": exact, "want": want, "got": got}


def rename_sweep(first: int, count: int, d: Path) -> dict[str, Any]:
    d.mkdir(parents=True, exist_ok=True)
    res: dict[str, Any] = {"cases": 0, "size_differs": [], "plans_differ": [], "not_exact": [], "classes": {}}
    for s in range(first, first + count):
        case = G.make_case(s)
        if case.kind != "flat":
            continue
        r = rename_case(case, d)
        res["cases"] += 1
        if r["size_beyond_names"]:
            res["size_differs"].append((s, r["size_beyond_names"]))
        if not r["same_plans"]:
            res["plans_differ"].append(s)
        if not r["exact"]:
            res["not_exact"].append(s)
        p = case.desc
        cls = (f"cross={p['cross']} snap={'yes' if 'f' in case.table else 'no'} extra={p['extra']} "
               f"seq={bool(p['seq'])} decimal={p['decimal']}")
        c = res["classes"].setdefault(cls, {"same": 0, "same view": 0, "other": 0, "plain": 0, "error": 0})
        c[r["unstated"]] += 1
        if r["unstated"] == "error":  # which roles the values and names left open
            errs = res.setdefault("errors", {})
            errs[r["undecided"]] = errs.get(r["undecided"], 0) + 1
        if r["unstated"] in ("other", "same view"):  # which roles differ from the stated write
            cause = ",".join(sorted(k for k in set(r["want"]) | set(r["got"]) if r["want"].get(k) != r["got"].get(k)))
            causes = res.setdefault("causes", {}).setdefault(r["unstated"], {})
            causes[cause] = causes.get(cause, 0) + 1
            if r["unstated"] == "other" and len(res.setdefault("other_examples", [])) < 20:
                res["other_examples"].append((s, r["want"], r["got"]))
    return res


# ------------------------------------------------------------------------------------------------ sweep

def _sweep_one(args: tuple[int, str]) -> tuple[int, str | None, dict[str, Any]]:
    seed, d = args
    try:
        case = G.make_case(seed, big=True)
        info = run_case(case, Path(d))
        return seed, None, info
    except AssertionError as e:
        return seed, str(e)[:500], {}
    except Exception as e:  # a crash or a refused write is a finding too
        return seed, f"{type(e).__name__}: {str(e)[:500]}", {}


def sweep(first: int, count: int, d: Path, procs: int) -> list[tuple[int, str]]:
    d.mkdir(parents=True, exist_ok=True)
    fails: list[tuple[int, str]] = []
    stats = {"blocks": 0, "literal_boundaries": 0, "messages": 0}
    work = [(s, str(d / f"w{s % procs}")) for s in range(first, first + count)]
    for _, wd in work[:procs]:
        Path(wd).mkdir(parents=True, exist_ok=True)
    rerun = f"PYTHONPATH=python python python/tests/{Path(__file__).name} sweep {{seed}} 1 <scratch dir> 1"
    for seed, err, info in sweep_guard.results(_sweep_one, work, procs, rerun, d, "book sweep"):
        for k in stats:
            stats[k] += info.get(k, 0)
        if err is not None:
            fails.append((seed, err))
    print(f"[book sweep] {count} seeds, {len(fails)} failing, {stats}", flush=True)
    return sorted(fails)


def main() -> None:
    cmd = sys.argv[1]
    if cmd == "isa-digest":   # isa-digest <write-dir> <read-dir or -> <seed,...>
        d, src = Path(sys.argv[2]), sys.argv[3]
        seeds = [int(x) for x in sys.argv[4].split(",")]
        d.mkdir(parents=True, exist_ok=True)
        res = isa_digests(seeds, d, None if src == "-" else Path(src))
        print(json.dumps({"isa": os.environ.get("AURA_ISA", ""), "digests": res}))
    elif cmd == "read-digest":  # read-digest <dir> <first-seed> <count>: what reads give back, per seed
        print(json.dumps(read_digests(int(sys.argv[3]), int(sys.argv[4]), Path(sys.argv[2]))))
    elif cmd == "rename":     # rename <dir> <first-seed> <count>
        print(json.dumps(rename_sweep(int(sys.argv[3]), int(sys.argv[4]), Path(sys.argv[2])), default=str))
    elif cmd == "sweep":      # sweep <first-seed> <count> <scratch dir> [procs]
        procs = int(sys.argv[5]) if len(sys.argv) > 5 else 4
        fails = sweep(int(sys.argv[2]), int(sys.argv[3]), Path(sys.argv[4]), procs)
        print(json.dumps({"failing": fails}))
        sys.exit(1 if fails else 0)
    else:
        raise SystemExit(f"unknown command {cmd!r}")


if __name__ == "__main__":
    main()
