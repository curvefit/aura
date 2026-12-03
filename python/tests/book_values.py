"""Order books with several values per level (docs/replay.md, "Several values per level"): a generator, a writer
through the C API's explicit schema (every value column a STATE column, which is what the replay arrays carry), a
naive book that keeps every value of every level, and the checks of the replay arrays against it after every row:
a plain Python loop over the arrays, the core's batched call with sources (aura_replay_book_rows_src, changing call
sizes) and, in C and C++, the inline step aura_stepv against the batched call and a plain scan
(book_values_check.c).

    python book_values.py sweep <first seed> <count> [processes]
"""
from __future__ import annotations

import ctypes
import os
import sys
from ctypes import POINTER, byref, c_int32, c_int64, c_void_p
from pathlib import Path
from typing import Any

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))

import aura  # noqa: E402
from aura import _core as C  # noqa: E402

import book_rig  # noqa: E402
import capi  # noqa: E402
import sweep_guard  # noqa: E402

FIRST_VALUE = C.AURA_REPLAY_FIRST_VALUE
COL_VALUE, COL_SKIPPED, COL_PER_ROW = 1, 2, 3  # AURA_REPLAY_COL_*


# ---------------------------------------------------------------------------------------------- the naive book

class NaiveValues:
    """One dict per side, price -> the level's values; a level rests while its first value is above 0. Slow and
    plain: the best of a side is a scan of its prices."""

    def __init__(self) -> None:
        self.sides: tuple[dict[int, tuple[int, ...]], dict[int, tuple[int, ...]]] = ({}, {})

    def apply(self, side: int, price: int, values: tuple[int, ...]) -> None:
        if values[0] <= 0:
            self.sides[side].pop(price, None)
        else:
            self.sides[side][price] = tuple(values)

    def clear_but(self, touched: set[tuple[int, int]]) -> None:
        for side in (0, 1):
            for price in [p for p in self.sides[side] if (side, p) not in touched]:
                del self.sides[side][price]

    def best(self, side: int) -> tuple[int, tuple[int, ...]] | None:
        d = self.sides[side]
        if not d:
            return None
        p = max(d) if side == 0 else min(d)
        return p, d[p]

    def book(self) -> tuple[list, list]:
        return (sorted(self.sides[0].items(), reverse=True), sorted(self.sides[1].items()))


def naive_replay(messages: list) -> tuple[list, list]:
    """messages: [(clears, [(side, price, values)])]. The best of both sides after every row (a clearing message's
    clears come after its last row), and the whole book after every message."""
    nb, rows, books = NaiveValues(), [], []
    for clear, events in messages:
        touched = set()
        for side, price, values in events:
            nb.apply(side, price, values)
            touched.add((side, price))
            rows.append((nb.best(0), nb.best(1)))
        if clear:
            nb.clear_but(touched)
        books.append(nb.book())
    return rows, books


# -------------------------------------------------------------------------------------------------- generator

KINDS = ("small", "count", "u32", "big", "neg", "zero")


def _value(rng: np.random.Generator, kind: str) -> int:
    if kind == "small":
        return int(rng.integers(0, 4))          # often 0 while the level rests
    if kind == "count":
        return int(rng.integers(1, 60))
    if kind == "u32":
        return int(rng.integers(0, 1 << 32))
    if kind == "big":
        return int(rng.integers(0, 1 << 62))    # a 64-bit value among 32-bit ones
    if kind == "neg":
        return int(rng.integers(-(1 << 40), 1 << 40))
    return 0


def make_case(seed: int, big: bool = False) -> dict[str, Any]:
    """A book of V = 1 .. 8 value columns: updates and snapshot messages on a few dozen prices around a moving mid;
    removals, the same level twice in a message, values that change while the quantity stays, quantities past
    2^32 in some cases, empty and crossed books."""
    rng = np.random.default_rng([seed, 7])
    nv = int(rng.choice([1, 2, 2, 3, 3, 3, 4, 5, 8]))
    kinds = [str(rng.choice(KINDS[:2] if j < 2 and rng.random() < 0.5 else KINDS)) for j in range(nv - 1)]
    if nv >= 3 and rng.random() < 0.5:
        kinds[int(rng.integers(0, nv - 1))] = "big"
    qmax = int(rng.choice([4, 4, 1000, 1 << 31, 1 << 40]))
    n_msgs = int(rng.choice([30, 200, 600])) * (8 if big else 1)
    depth = int(rng.choice([2, 5, 12, 40, 150 if big else 40]))
    p_snap = float(rng.choice([0, 0, 0.02, 0.2, 0.9, 1.0]))   # 1.0: every message a clearing snapshot
    p_zero = float(rng.choice([0.15, 0.4, 0.7]))
    burst = int(rng.choice([1, 3, 9, 30]))
    block = int(rng.choice([16, 33, 100, 700, 65536]))
    mid, t, messages = 1_000_000, 0, []
    book = NaiveValues()
    for _ in range(n_msgs):
        t += int(rng.integers(1, 5))
        mid += int(rng.integers(-2, 3))
        clear = bool(rng.random() < p_snap)
        events = []
        for side in (0, 1):
            for _ in range(int(rng.integers(0, burst + 1)) if not clear else int(rng.integers(0, depth + 1))):
                off = int(rng.integers(0, depth)) - (1 if rng.random() < 0.1 else 0)   # sometimes crossed
                price = mid - 1 - off if side == 0 else mid + 1 + off
                cur = book.sides[side].get(price)
                if cur is not None and rng.random() < 0.25:
                    q = cur[0]                    # the quantity stays, the other values change
                elif rng.random() < p_zero and not clear:
                    q = 0
                else:
                    q = int(rng.integers(1, qmax + 1))
                values = (q, *(_value(rng, k) for k in kinds))
                events.append((side, price, values))
                book.apply(side, price, values)
        if clear:
            book.clear_but({(s, p) for s, p, _ in events})
        messages.append((t, clear, events))
    return {"seed": seed, "nv": nv, "kinds": kinds, "messages": messages, "block": block,
            "per_row": bool(rng.random() < 0.3)}


# ----------------------------------------------------------------------------------------------------- writer

def case_bytes(case: dict[str, Any]) -> tuple[bytes, list[str]]:
    """The case as a book file whose value columns are all STATE columns (the explicit-schema writer of the C API;
    aura.write_book lets the planner choose each column's coding). With case["per_row"] one more level column `tag`
    is left to the planner as a plain column: the arrays must report it and not carry it. Returns the file and the
    value column names."""
    msgs = case["messages"]
    par = {"ts": np.array([m[0] for m in msgs], np.int64), "is_snapshot": np.array([m[1] for m in msgs], np.bool_)}
    ev = [e for m in msgs for side in (0, 1) for e in m[2] if e[0] == side]
    counts = [np.array([sum(1 for e in m[2] if e[0] == side) for m in msgs], np.int64) for side in (0, 1)]
    names = ["qty"] + [f"v{j}" for j in range(1, case["nv"])]
    child: dict[str, np.ndarray] = {"price": np.array([e[1] for e in ev], np.float64),
                                    "qty": np.array([e[2][0] for e in ev], np.float64)}
    for j in range(1, case["nv"]):
        child[names[j]] = np.array([e[2][j] for e in ev], np.int64)
    if case.get("per_row"):
        child["tag"] = (np.arange(len(ev), dtype=np.int64) * 7919) % 1000

    def configure(S: Any, idx: dict[str, int]) -> None:
        for n in names[1:]:
            c = S.columns[idx[n]]
            c.pred_op, c.ref_a, c.ctx_mode = C.AURA_OP_STATE, idx["price"], C.AURA_CTX_DEPTH8

    data = capi.nested_write(par, [("bids", -1, counts[0]), ("asks", 1, counts[1])], child, block_size=case["block"],
                             book=(0, 0), configure=configure)
    return data, names


def write_case(case: dict[str, Any], path: Path) -> list[str]:
    data, names = case_bytes(case)
    Path(path).write_bytes(data)
    return names


def case_messages(case: dict[str, Any]) -> list:
    """The messages as the file holds them: a message's bid rows, then its ask rows"""
    return [(m[1], [e for side in (0, 1) for e in m[2] if e[0] == side]) for m in case["messages"]]


# ---------------------------------------------------------------------------- the arrays in a plain Python loop

def loop_replay(rep: dict[str, Any]) -> tuple[list, list]:
    """docs/replay.md's pseudo code for several values: a source per index, a value read through it. The best of
    both sides (price, values) after every row and the whole book after every group."""
    names, gr, rows, books, blocks = rep["value_columns"], rep["group_rows"].tolist(), [], [], rep["blocks"]
    for bi, o in enumerate(blocks):
        nb, nt, px = int(o["bid_levels"]), len(o["price"]), o["price"].tolist()
        vals = [o["values"][n].tolist() for n in names]
        start = [o["value_start"][n].tolist() for n in names]
        idx, cg, cx = o["index"].tolist(), o["clear_group"].tolist(), o["clear_index"].tolist()

        def at(s: int) -> tuple[int, ...]:
            if s == -1:
                return tuple(0 for _ in names)
            return tuple(v[s] for v in vals) if s >= 0 else tuple(x[s + nt + 1] for x in start)

        def best(lo: int, hi: int) -> tuple[int, tuple[int, ...]] | None:
            k = next((k for k in range(lo, hi) if at(src[k])[0] > 0), None)
            return None if k is None else (px[k], at(src[k]))

        src, r, ci, g0 = [k - nt - 1 for k in range(nt)], 0, 0, int(o["group0"])
        for g in range(g0, int(blocks[bi + 1]["group0"]) if bi + 1 < len(blocks) else len(gr)):
            for _ in range(gr[g]):
                src[idx[r]] = r
                r += 1
                rows.append((best(0, nb), best(nb, nt)))
            while ci < len(cg) and cg[ci] == g - g0:
                src[cx[ci]] = -1
                ci += 1
            book = [(px[k], at(src[k])) for k in range(nt)]
            books.append(([x for x in book[:nb] if x[1][0] > 0], [x for x in book[nb:] if x[1][0] > 0]))
    return rows, books


# ----------------------------------------------------------------------------------------- the core's own apply

def _api(lib: Any) -> None:
    if getattr(lib, "_values_api", False):
        return
    lib.aura_replay_book_open.argtypes = [c_void_p, POINTER(c_void_p)]
    lib.aura_replay_book_close.argtypes = [c_void_p]
    lib.aura_replay_book_close.restype = None
    lib.aura_replay_book_rows.argtypes = [c_void_p, c_int64] + [c_void_p] * 4
    lib.aura_replay_book_rows.restype = c_int64
    lib.aura_replay_book_rows_src.argtypes = [c_void_p, c_int64] + [c_void_p] * 6
    lib.aura_replay_book_rows_src.restype = c_int64
    lib.aura_replay_book_groups.argtypes = [c_void_p, c_int64]
    lib.aura_replay_book_groups.restype = c_int64
    lib.aura_replay_book_best_values.argtypes = [c_void_p, c_void_p, c_void_p]
    lib.aura_replay_book_best.argtypes = [c_void_p, c_void_p]
    lib.aura_replay_book_top.argtypes = [c_void_p, c_int32] + [c_void_p] * 4
    lib.aura_replay_values_at.argtypes = [c_void_p, c_int32, c_void_p, c_int64, c_void_p]
    lib.aura_replay_values_at.restype = None
    lib._values_api = True


class Arrays:
    """aura_file_read_replay through the C API"""

    def __init__(self, path: Path, flags: int = 0) -> None:
        self.lib = C.load_lib()
        _api(self.lib)
        self.f, self.rp = c_void_p(), c_void_p()
        assert self.lib.aura_file_open_path(byref(self.f), str(path).encode(), 1) == 0
        rc = self.lib.aura_file_read_replay(self.f, 0, self.lib.aura_file_num_blocks(self.f), 1, 1, flags, byref(self.rp))
        assert rc == 0, f"aura_file_read_replay failed: {rc}"
        self.nv = self.lib.aura_replay_values(self.rp)
        self.blocks = [self.lib.aura_replay_block(self.rp, b).contents for b in range(self.lib.aura_replay_num_blocks(self.rp))]

    def close(self) -> None:
        self.lib.aura_replay_free(self.rp)
        self.lib.aura_file_close(self.f)

    def __enter__(self) -> "Arrays":
        return self

    def __exit__(self, *a: Any) -> None:
        self.close()

    def block_bytes(self, b: int) -> tuple:
        """a block's arrays as bytes: index, clears, and per value the rows and the starting book"""
        o = self.blocks[b]
        vals = tuple((o.value_width[j], ctypes.string_at(o.value[j], o.rows * o.value_width[j] // 8),
                      ctypes.string_at(o.value_start[j], o.levels * o.value_width[j] // 8)) for j in range(o.values))
        return (o.rows, o.levels, o.bid_levels, o.index_width, ctypes.string_at(o.index, o.rows * o.index_width // 8),
                ctypes.string_at(o.price, o.levels * 8), o.clears,
                ctypes.string_at(o.clear_group, 4 * o.clears) if o.clears else b"",
                ctypes.string_at(o.clear_index, 4 * o.clears) if o.clears else b"", vals)

    def batched(self, sizes: list[int]) -> list:
        """The batched call with the given call sizes in turn: per row the best of both sides as (price, values),
        through the sources (several values) or the sizes (one value)"""
        lib, bk, out, calls = self.lib, c_void_p(), [], 0
        assert lib.aura_replay_book_open(self.rp, byref(bk)) == 0
        try:
            for bi, o in enumerate(self.blocks):
                n, nb, nt = o.rows, o.bid_levels, o.levels
                px = np.ctypeslib.as_array(ctypes.cast(o.price, POINTER(c_int64)), (max(nt, 1),))
                st = np.uint32 if o.size_width == 32 else np.int64
                ob, oa = np.zeros(n, np.uint32), np.zeros(n, np.uint32)
                q0, q1 = np.zeros(n, st), np.zeros(n, st)
                s0, s1 = np.zeros(n, np.int32), np.zeros(n, np.int32)
                got = 0
                while got < n:
                    want = min(sizes[calls % len(sizes)], n - got)
                    calls += 1
                    args = [a[got:].ctypes.data_as(c_void_p) for a in (ob, oa, q0, q1)]
                    if self.nv > 1:
                        k = lib.aura_replay_book_rows_src(bk, want, *args, s0[got:].ctypes.data_as(c_void_p),
                                                          s1[got:].ctypes.data_as(c_void_p))
                    else:
                        k = lib.aura_replay_book_rows(bk, want, *args)
                    assert k > 0, f"block {bi}: the batched call returned {k} at row {got} of {n}"
                    got += k
                cols = [[], []]
                for side, (srcs, sz) in enumerate(((s0, q0), (s1, q1))):
                    for j in range(self.nv):
                        if self.nv == 1:
                            cols[side].append(sz.astype(np.int64))
                            continue
                        v = np.zeros(n, np.uint32 if o.value_width[j] == 32 else np.int64)
                        lib.aura_replay_values_at(byref(o), j, srcs.ctypes.data_as(c_void_p), n, v.ctypes.data_as(c_void_p))
                        cols[side].append(v.astype(np.int64))
                        if j == 0:
                            assert np.array_equal(v.astype(np.int64), sz.astype(np.int64)), \
                                f"block {bi}: the size outputs differ from value 0 at the sources"
                vb, va = [c.tolist() for c in cols[0]], [c.tolist() for c in cols[1]]
                for i in range(n):
                    b = None if ob[i] >= nb else (int(px[ob[i]]), tuple(c[i] for c in vb))
                    a = None if oa[i] >= nt else (int(px[oa[i]]), tuple(c[i] for c in va))
                    assert ob[i] <= nb and oa[i] <= nt, f"block {bi} row {i}: index out of range"
                    if b is None:
                        assert not any(c[i] for c in vb), f"block {bi} row {i}: values on an empty bid side"
                    if a is None:
                        assert not any(c[i] for c in va), f"block {bi} row {i}: values on an empty ask side"
                    out.append((b, a))
        finally:
            lib.aura_replay_book_close(bk)
        return out

    def by_groups(self, per_call: int) -> list:
        """aura_replay_book_groups; after each call the message the position is behind, every value at both bests
        (aura_replay_book_best_values), the bests of aura_replay_book_best and the top 3 levels of each side"""
        lib, bk, out = self.lib, c_void_p(), []
        assert lib.aura_replay_book_open(self.rp, byref(bk)) == 0
        bv, av, best = (c_int64 * 8)(), (c_int64 * 8)(), (c_int64 * 9)()
        top = [(c_int64 * 3)() for _ in range(4)]
        try:
            while lib.aura_replay_book_groups(bk, per_call) > 0:
                assert lib.aura_replay_book_best_values(bk, bv, av) == 0
                assert lib.aura_replay_book_best(bk, best) == 0 and lib.aura_replay_book_top(bk, 3, *top) == 0
                out.append((self.blocks[best[0]].group0 + best[2] - 1, tuple(bv[:self.nv]), tuple(av[:self.nv]),
                            (best[5], best[6]), (best[7], best[8]), list(zip(top[0], top[1])), list(zip(top[2], top[3]))))
        finally:
            lib.aura_replay_book_close(bk)
        return out


# ------------------------------------------------------------------------------- the inline step, in C and C++

_CHECKERS: dict[str, list] = {}


def checkers(lib: Any) -> list[tuple[str, Any]]:
    """book_values_check.c built as C11 and C++17 against the core under test (as book_rig.step_checkers)"""
    import subprocess
    import tempfile
    lib_path = os.path.abspath(lib._name)
    if lib_path in _CHECKERS:
        return _CHECKERS[lib_path]
    here = Path(__file__).resolve().parent
    src, out = here / "book_values_check.c", []
    inc = None if os.name == "nt" else next(
        (c for c in (here.parent.parent / "csrc", C._find_csrc()) if c and (c / "aura.h").is_file()), None
    )
    if inc is None:
        _CHECKERS[lib_path] = out
        return out
    d = Path(tempfile.mkdtemp(prefix="aura_values_check_"))
    for lang, cc, std in (("c11", os.environ.get("CC", "cc"), ["-std=c11", "-x", "c"]),
                          ("c++17", os.environ.get("CXX", "c++"), ["-std=c++17", "-x", "c++"])):
        so = d / f"values_check_{lang.replace('+', 'p')}.so"
        cmd = [cc, "-O2", "-Wall", "-Wextra", "-Werror", "-shared", "-fPIC", f"-I{inc}", *std, str(src), "-x", "none",
               lib_path, f"-Wl,-rpath,{os.path.dirname(lib_path)}", "-o", str(so)]
        try:
            r = subprocess.run(cmd, capture_output=True, text=True)
        except FileNotFoundError:
            assert lang != "c11", f"no C compiler {cc!r} for book_values_check.c"
            continue
        assert r.returncode == 0, f"{lang} build of book_values_check.c failed: {' '.join(cmd)}\n{r.stderr}"
        fn = ctypes.CDLL(str(so)).values_check
        fn.argtypes = [ctypes.c_char_p, POINTER(c_int64)]
        fn.restype = c_int64
        out.append((lang, fn))
    _CHECKERS[lib_path] = out
    return out


def check_step(path: Path, what: str) -> int | None:
    """aura_stepv (several values) or aura_step (one) on every row against the batched call and a plain scan that
    keeps one book per value; returns the rows compared"""
    rows = None
    for lang, fn in checkers(C.load_lib()):
        res = (c_int64 * 6)()
        rc = fn(str(path).encode(), res)
        assert rc == 0, f"{what}: values_check ({lang}) failed with {rc}"
        assert res[1] == res[2] == res[3] == 0, (f"{what} ({lang}): rows that differ from the plain scan: the inline "
                                                 f"step {res[1]}, the batched call {res[2]}, gathered values {res[3]} "
                                                 f"of {res[0]} rows, {res[4]} values")
        rows = int(res[0])
    return rows


# ------------------------------------------------------------------------------------------------ one case

def check_case(case: dict[str, Any], path: Path) -> dict[str, Any]:
    names = write_case(case, path)
    msgs = case_messages(case)
    want_rows, want_books = naive_replay(msgs)
    rep = aura.read(path, replay=True)
    seed = case["seed"]
    assert rep["value_columns"] == names, f"seed {seed}: values {rep['value_columns']} vs {names}"
    assert ("tag" in rep["not_carried"]) == bool(case.get("per_row")), f"seed {seed}: {rep['not_carried']}"
    got_rows, got_books = loop_replay(rep)
    assert len(got_rows) == len(want_rows), f"seed {seed}: {len(got_rows)} rows vs {len(want_rows)}"
    for i, (g, w) in enumerate(zip(got_rows, want_rows)):
        assert g == w, f"seed {seed} row {i}: the arrays in a Python loop give {g}, the naive book {w}"
    for m, (g, w) in enumerate(zip(got_books, want_books)):
        assert g == w, f"seed {seed} message {m}: the arrays' book {g[0][:2]}|{g[1][:2]} vs naive {w[0][:2]}|{w[1][:2]}"
    with Arrays(path) as a:
        assert a.nv == case["nv"]
        for sizes in ([1 << 20], [1, 7, 8, 9, 15, 16, 17, 64, 1000, 3], [37]):
            got = a.batched(sizes)
            for i, (g, w) in enumerate(zip(got, want_rows)):
                assert g == w, f"seed {seed} row {i} (call sizes {sizes[:3]}): the batched call gives {g}, the naive book {w}"
        # whole groups, then every value at both bests and the top of the book: the naive book after that message
        none, last = (-(1 << 63), 0), -1
        for m, bv, av, b1, a1, tb, ta in a.by_groups(1):
            wb, wa = want_books[m]
            assert m > last and bv == (wb[0][1] if wb else (0,) * a.nv) and av == (wa[0][1] if wa else (0,) * a.nv), \
                f"seed {seed} after message {m}: best values {bv} | {av} vs naive {wb[:1]} | {wa[:1]}"
            for got, w in ((tb, wb), (ta, wa)):
                w3 = ([(p, v[0]) for p, v in w] + [none] * 3)[:3]
                assert got == w3 and (b1 if w is wb else a1) == w3[0], f"seed {seed} after message {m}: top {got} vs naive {w3}"
            last = m
        assert last == len(msgs) - 1 or not any(e for _, e in msgs[last + 1:]), f"seed {seed}: stepping stopped at message {last}"
        full = [a.block_bytes(b) for b in range(len(a.blocks))]
    # the first value alone: one value, and its arrays are those of the full read
    with Arrays(path, FIRST_VALUE) as a1:
        assert a1.nv == 1
        for b, o in enumerate(a1.blocks):
            assert o.values == 1
            one = a1.block_bytes(b)
            assert one[:9] == full[b][:9] and one[9][0] == full[b][9][0], f"seed {seed} block {b}: first-value arrays differ"
        got = a1.batched([1 << 20])
        for i, (g, w) in enumerate(zip(got, want_rows)):
            w1 = tuple(None if x is None else (x[0], x[1][:1]) for x in w)
            assert g == w1, f"seed {seed} row {i}: first value only gives {g}, the naive book {w1}"
    rows = check_step(path, f"seed {seed}")
    assert rows is None or rows == len(want_rows)
    book_rig.check_backtest_file(path, f"seed {seed}")   # the calls for backtest logic, tops with sources
    return {"rows": len(want_rows), "nv": case["nv"], "blocks": len(rep["blocks"]),
            "wide": sum(1 for o in rep["blocks"] for n in names if o["values"][n].dtype == np.int64),
            "clears": sum(len(o["clear_index"]) for o in rep["blocks"])}


def _one(args: tuple[int, str]) -> tuple[int, str | None, dict[str, Any]]:
    seed, d = args
    try:
        return seed, None, check_case(make_case(seed, big=seed % 50 == 0), Path(d) / f"v{seed}_{os.getpid()}.aura")
    except Exception as e:  # noqa: BLE001
        return seed, f"{type(e).__name__}: {str(e)[:600]}", {}


def sweep(first: int, count: int, d: Path, procs: int = 1) -> list[tuple[int, str]]:
    d.mkdir(parents=True, exist_ok=True)
    jobs = [(s, str(d)) for s in range(first, first + count)]
    bad, tot, by_v = [], {"rows": 0, "blocks": 0, "wide": 0, "clears": 0}, {}
    rerun = f"PYTHONPATH=python python python/tests/{Path(__file__).name} sweep {{seed}} 1 1"
    for seed, err, st in sweep_guard.results(_one, jobs, max(1, procs), rerun, d, "value book sweep"):
        if err:
            bad.append((seed, err))
        else:
            for k in tot:
                tot[k] += st[k]
            by_v[st["nv"]] = by_v.get(st["nv"], 0) + 1
    print(f"[value book sweep] {count} seeds, {len(bad)} failing, {tot}, cases by values {dict(sorted(by_v.items()))}",
          flush=True)
    return bad


if __name__ == "__main__":
    if len(sys.argv) >= 4 and sys.argv[1] == "sweep":
        import tempfile
        out = Path(tempfile.mkdtemp(prefix="aura_values_sweep_"))
        failed = sweep(int(sys.argv[2]), int(sys.argv[3]), out, int(sys.argv[4]) if len(sys.argv) > 4 else 1)
        print("isa", os.environ.get("AURA_ISA", "auto"), "failing seeds:", [s for s, _ in failed])
        sys.exit(1 if failed else 0)
    print(__doc__)
    sys.exit(2)
