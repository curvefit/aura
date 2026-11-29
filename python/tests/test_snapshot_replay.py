"""Order books whose blocks hold only snapshots are replayed by merging each snapshot with the previous one
(snap_replay in the core). It must give exactly what the other replays give, which the test builds into a
second copy of the core (AURA_NO_SNAP_REPLAY: flat_replay, and the BookHT for keys too far apart) and runs on
the same files, with the instruction set AURA_ISA picks for both: books whose levels shift, appear,
disappear and come back, quantities of zero, levels far apart (beyond the 256-tick window of the ladder),
sides that run empty, more levels than fit the replay's first arrays, and snapshots whose rows are not in
book order (the merge then hands the block back to the generic replay).
"""
from __future__ import annotations

import contextlib
import os
import shutil
import subprocess
from pathlib import Path

import numpy as np
import pyarrow as pa
import pytest

import aura
from aura import _core as C
from conftest import assert_tables_identical

CSRC = Path(__file__).resolve().parents[2] / "csrc"


@pytest.fixture(scope="module")
def generic_core(tmp_path_factory):
    cc = os.environ.get("CC", "cc")
    if not (CSRC / "aura.c").is_file() or shutil.which(cc) is None:
        pytest.skip("needs the C sources and a C compiler")
    out = tmp_path_factory.mktemp("generic") / "libaura_generic.so"
    cmd = [cc, "-O2", "-std=c11", "-fPIC", "-shared", "-DAURA_NO_SNAP_REPLAY", f"-I{CSRC}",
           str(CSRC / "aura.c"), "-o", str(out), "-lpthread", "-lm"]
    res = subprocess.run(cmd, capture_output=True, text=True)
    assert res.returncode == 0, res.stderr
    return str(out)


@contextlib.contextmanager
def _core(path):
    """Run the whole package on another build of the core"""
    old_lib, old_env = C._LIB, os.environ.get("AURA_LIB")
    os.environ["AURA_LIB"] = path
    C._LIB = None
    try:
        C.load_lib()
        yield
    finally:
        C._LIB = old_lib
        if old_env is None:
            os.environ.pop("AURA_LIB", None)
        else:
            os.environ["AURA_LIB"] = old_env


def evolving_book(n=1500, depth=8, seed=0, gaps=(1, 4), far=False, zeros=False, missing=False, empty_side=False,
                  unordered=False, duplicates=False, shift_only=False):
    """Snapshots of a book that changes a little at a time: quantities change, levels are added and removed
    anywhere (with shift_only only the whole side moves), the best price moves, deeper levels come into view,
    and quantities often go back to an earlier value. Returns a wide table (one row per snapshot, a price and a size column per level and side)."""
    g = np.random.default_rng(seed)
    deep = depth * 2 + 4
    sides = []
    for sgn in (-1, 1):
        px = list(10_000 + sgn * (1 + np.cumsum(g.integers(gaps[0], gaps[1] + 1, deep))))
        sides.append({"px": px, "qt": {p: int(g.integers(1, 9)) * 10 for p in px}, "sgn": sgn})
    rows = {f"{sd}_{i}_{w}": np.full(n, np.nan) for sd in ("bid", "ask") for i in range(depth) for w in ("price", "size")}
    ts = 1_700_000_000_000 + np.cumsum(g.integers(1, 40, n))
    for t in range(n):
        for s_i, s in enumerate(sides):
            sgn, px, qt = s["sgn"], s["px"], s["qt"]
            for _ in range(int(g.integers(0, 3))):
                p = px[int(g.integers(0, min(len(px), depth + 2)))]
                old = qt[p]
                qt[p] = old if g.random() < 0.3 else int(g.integers(1, 9)) * 10
            r = g.random()
            if shift_only and r < 0.30:
                r = 1.0
            if r < 0.15 and len(px) > depth + 1:      # a level goes
                del px[int(g.integers(0, depth + 1))]
            elif r < 0.30:                             # a level comes, between two or in front
                k = int(g.integers(0, depth))
                lo = px[k - 1] if k else px[0] - sgn * int(g.integers(1, 3))
                hi = px[k]
                if abs(hi - lo) > 1 or not k:
                    p = (lo + hi) // 2 if k else lo
                    if p not in qt or p not in px:
                        px.insert(k, p)
                        qt.setdefault(p, int(g.integers(1, 9)) * 10)
            elif r < 0.34:                             # the whole side moves
                step = int(g.integers(1, 3)) * (1 if g.random() < 0.5 else -1)
                if far:
                    step *= 300
                moved = [p + step for p in px]
                if not set(moved) & set(px) or True:
                    px[:] = moved
                    for p in moved:
                        qt.setdefault(p, int(g.integers(1, 9)) * 10)
            if far and g.random() < 0.02:              # a level far behind the others
                p = px[-1] + sgn * 400
                px.append(p)
                qt.setdefault(p, 50)
            px.sort(key=lambda p: sgn * p)
            px[:] = list(dict.fromkeys(px))
            while len(px) < deep:
                p = px[-1] + sgn * int(g.integers(gaps[0], gaps[1] + 1))
                px.append(p)
                qt.setdefault(p, int(g.integers(1, 9)) * 10)
            del px[deep * 2:]
            have = depth
            if missing and t > n // 3:
                have = int(g.integers(0 if empty_side else 1, depth + 1))
            if empty_side and s_i == 1 and (t // 50) % 4 == 1:
                have = 0
            sd = "bid" if sgn < 0 else "ask"
            vis = px[:have]
            if unordered and t % 97 == 5 and have > 2:
                vis = [vis[1], vis[0]] + vis[2:]
            if duplicates and t % 89 == 7 and have > 2:
                vis = [vis[0], vis[0]] + vis[2:]
            for i, p in enumerate(vis):
                rows[f"{sd}_{i}_price"][t] = p / 100
                q = qt[p]
                if zeros and g.random() < 0.05:
                    q = 0
                rows[f"{sd}_{i}_size"][t] = q
    cols = {"timestamp": ts}
    for i in range(depth):
        for sd in ("bid", "ask"):
            cols[f"{sd}_{i}_price"] = np.round(rows[f"{sd}_{i}_price"], 2)
            cols[f"{sd}_{i}_size"] = rows[f"{sd}_{i}_size"]
    if not missing and not empty_side:
        assert not any(np.isnan(v).any() for k, v in cols.items() if k != "timestamp")
    return pa.table(cols)


CASES = {
    "plain": {},
    "contiguous": {"gaps": (1, 1), "shift_only": True},
    "walk_far": {"far": True, "gaps": (1, 40)},
    "zeros": {"zeros": True},
    "missing": {"missing": True},
    "empty_side": {"missing": True, "empty_side": True},
    "many_levels": {"depth": 70, "n": 300},
    "unordered": {"unordered": True},
    "duplicates": {"duplicates": True},
}


def _reads(raw, depth):
    out = {"full": aura.read(raw), "ticks": aura.read(raw, as_float=False), "arrow": aura.read(raw, as_arrow=True),
           "three": aura.read(raw, threads=3)}
    for k in sorted({1, 3, min(depth, 64), 64}):
        out[f"depth{k}"] = aura.read(raw, depth=k)
    out["one"] = aura.read(raw, columns=["bid_0_price", f"ask_{depth - 1}_size"])
    return out


def _same(a, b, what):
    if isinstance(a, pa.Table):
        assert_tables_identical(a, b)
        return
    assert list(a) == list(b), what
    for k in a:
        x, y = np.asarray(a[k]), np.asarray(b[k])
        assert x.dtype == y.dtype, (what, k)
        if isinstance(a[k], np.ma.MaskedArray):
            assert np.array_equal(np.ma.getmaskarray(a[k]), np.ma.getmaskarray(b[k])), (what, k)
        if x.dtype.kind == "f":
            x, y = x.view(np.uint64), y.view(np.uint64)
        assert np.array_equal(x, y), (what, k)


@pytest.mark.parametrize("case", list(CASES))
@pytest.mark.parametrize("block_size", [64, 65536])
def test_snapshot_replay_matches_the_generic_replay(generic_core, case, block_size):
    kw = CASES[case]
    t = evolving_book(seed=len(case) + block_size, **kw)
    raw = aura.write_bytes(t, block_size=block_size)
    assert aura.info(raw)["order_book"], "the wide table must be stored as a book"
    assert_tables_identical(aura.read(raw, as_arrow=True), t)
    depth = kw.get("depth", 8)
    fast = _reads(raw, depth)
    with _core(generic_core):
        slow = _reads(raw, depth)
    for k in fast:
        _same(fast[k], slow[k], f"{case}/{k}")


def test_snapshot_books_written_as_updates_match_the_generic_replay(generic_core):
    """write_book rows that are all snapshots, with a level count column the writer keeps with the book"""
    t = evolving_book(n=800, seed=7)
    rows = []
    for r in t.to_pylist():
        for sd in ("bid", "ask"):
            for i in range(8):
                rows.append((r["timestamp"], sd, r[f"{sd}_{i}_price"], r[f"{sd}_{i}_size"],
                             int(r[f"{sd}_{i}_size"] // 10) if i % 3 else 0, True))
    ts, side, px, qt, cnt, snap = map(list, zip(*rows))
    flat = pa.table({"ts": ts, "side": side, "price": px, "qty": qt, "orders": cnt, "is_snapshot": snap})
    raw = aura.write_book(None, flat, block_size=50)
    preds = {c["name"]: c["predictor"] for c in aura.info(raw)["stored_columns"]}
    assert preds["qty"] == "state" and preds["price"] == "ladder"
    assert_tables_identical(aura.read(raw, as_arrow=True), flat)
    fast = {"full": aura.read(raw), "d5": aura.read(raw, depth=5)}
    with _core(generic_core):
        slow = {"full": aura.read(raw), "d5": aura.read(raw, depth=5)}
    for k in fast:
        _same(fast[k], slow[k], k)


# ---- ladder mode 3: prices walked over the previous message's levels --------------------------------------

def _flags(raw):
    return raw[5] & 0x0C  # AURA_F_LADDER_LEAD 0x04 (a block uses mode 2), AURA_F_LADDER_PREV 0x08 (mode 3)


@pytest.mark.parametrize("case", list(CASES))
def test_previous_price_coding_round_trips_like_the_book(generic_core, case):
    kw = CASES[case]
    t = evolving_book(seed=21 + len(case), **{**kw, **({} if "n" in kw else {"n": 900})})
    book = aura.write_bytes(t, block_size=128)
    prev = aura.write_bytes(t, block_size=128, price_coding="previous")
    # the first block takes the cheaper of modes 2 and 3 and every later block the same; the flag says which
    assert _flags(prev) in (0x04, 0x08) and not _flags(book)
    if _flags(prev) == 0x04:
        assert prev == aura.write_bytes(t, block_size=128, price_coding="lead")
    assert_tables_identical(aura.read(prev, as_arrow=True), t)
    depth = kw.get("depth", 8)
    fast, ref = _reads(prev, depth), _reads(book, depth)
    with _core(generic_core):
        slow = _reads(prev, depth)
    for k in fast:
        _same(fast[k], slow[k], f"{case}/{k} generic")
        _same(fast[k], ref[k], f"{case}/{k} book")
    # a price column alone, and a quantity alone
    for nm in ("bid_1_price", f"ask_{depth - 1}_price", "bid_2_size"):
        assert_tables_identical(aura.read(prev, columns=[nm], as_arrow=True), t.select([nm]))


def test_previous_price_coding_of_update_books():
    """write_book: the previous message of a side need not be a snapshot; its rows are what the walk uses"""
    from test_book import simulate
    flat, _ = simulate(3000, snap_every=700, levels=12)
    a = aura.write_book(None, flat, block_size=300)
    b = aura.write_book(None, flat, block_size=300, price_coding="previous")
    assert _flags(b) in (0x04, 0x08)
    ra, rb = aura.read(a), aura.read(b)
    for k in ra:
        assert np.array_equal(np.asarray(ra[k]), np.asarray(rb[k])), k
    for k in (1, 4):
        da, db = aura.read(a, depth=k), aura.read(b, depth=k)
        for key in da:
            assert np.array_equal(np.asarray(da[key]), np.asarray(db[key]), equal_nan=True), key
    assert np.array_equal(aura.read(b, columns=["price"])["price"], np.asarray(ra["price"]))


def test_ladder_mode_3_needs_its_prefix_flag():
    """Blocks in ladder mode 3 are refused unless the prefix says the file uses it; with the flag a reader
    that does not know it refuses the file as one from a newer release (as for every unknown flag)"""
    import capi

    def with_flags(data, flags):
        c = capi.parse(data, 2)
        c["prefix"][5] = flags
        return capi.build(c)  # checksums recomputed: only the flag differs

    t = evolving_book(n=300, seed=3)
    b = aura.write_bytes(t, price_coding="previous", block_size=100)
    assert _flags(b) == 0x08
    assert aura.read(with_flags(b, b[5]), as_arrow=True).equals(t)
    with pytest.raises(aura.AuraError, match="corrupt"):  # a block in mode 3 without the flag
        aura.read(with_flags(b, b[5] & ~0x08))
    with pytest.raises(aura.AuraError, match="newer release"):
        aura.read(with_flags(b, b[5] | 0x20))
    book = aura.write_bytes(t, block_size=100)
    assert aura.read(with_flags(book, book[5] | 0x08), as_arrow=True).equals(t)  # the flag only allows mode 3
    with pytest.raises(ValueError, match="price_coding"):
        aura.write_bytes(t, price_coding="walk")


# ---- the prefix flag of mode 3 says what the blocks use ---------------------------------------------------

def _sparse_then_dense(first_sparse, n=600):
    """A snapshot book whose first part sits on sparse ticks (mode 3 is much cheaper than mode 2 there) and whose
    second part sits on adjacent ticks (mode 2 costs no more), or the other way round"""
    a = evolving_book(n=n, seed=31, **CASES["walk_far"])
    b = evolving_book(n=n, seed=32, **CASES["contiguous"])
    first, second = (a, b) if first_sparse else (b, a)
    ts = second["timestamp"].to_numpy() - second["timestamp"].to_numpy()[0] + first["timestamp"].to_numpy()[-1] + 1
    second = second.set_column(0, "timestamp", pa.array(ts))
    return pa.concat_tables([first, second])


def test_ladder_mode_3_flag_only_when_a_block_uses_it():
    """AURA_F_LADDER_PREV is set only when a block really uses mode 3 (and AURA_F_LADDER_LEAD only for mode 2):
    the writer holds the blocks back until the first one with a ladder mode byte has chosen, and no later block
    takes a mode whose flag the header lacks, so a file that never uses mode 3 is the file without the option"""
    sparse, dense = evolving_book(n=600, seed=41, **CASES["walk_far"]), evolving_book(n=600, seed=42, **CASES["contiguous"])
    # "previous" on adjacent ticks takes mode 2: the very file "lead" writes
    p = aura.write_bytes(dense, block_size=128, price_coding="previous")
    assert _flags(p) == 0x04 and p == aura.write_bytes(dense, block_size=128, price_coding="lead")
    # on sparse ticks it takes mode 3, and only that flag is set
    p = aura.write_bytes(sparse, block_size=128, price_coding="previous")
    assert _flags(p) == 0x08
    assert_tables_identical(aura.read(p, as_arrow=True), sparse)
    # "auto": no flag where it keeps a book mode (the file "book" writes), mode 3's flag alone where it takes it
    from test_book import simulate
    flat, _ = simulate(3000, snap_every=700, levels=12)
    for bs in (300, 65536):
        a = aura.write_book(None, flat, block_size=bs, price_coding="auto")
        assert not a[5] & 0x08
        if not _flags(a):
            assert a == aura.write_book(None, flat, block_size=bs)
    a = aura.write_bytes(sparse, block_size=128, price_coding="auto")
    assert _flags(a) in (0, 0x08)
    if not _flags(a):
        assert a == aura.write_bytes(sparse, block_size=128)
    assert_tables_identical(aura.read(a, as_arrow=True), sparse)


@pytest.mark.parametrize("first_sparse", [True, False])
def test_later_blocks_keep_to_the_modes_the_prefix_allows(generic_core, first_sparse):
    """A later block that would be cheaper in the other mode keeps the first block's: a reader refuses a block
    in a mode whose flag the prefix lacks"""
    t = _sparse_then_dense(first_sparse)
    p = aura.write_bytes(t, block_size=128, price_coding="previous")
    assert _flags(p) == (0x08 if first_sparse else 0x04)
    if not first_sparse:
        assert p == aura.write_bytes(t, block_size=128, price_coding="lead")
    assert_tables_identical(aura.read(p, as_arrow=True), t)
    fast = _reads(p, 8)
    with _core(generic_core):
        slow = _reads(p, 8)
    for k in fast:
        _same(fast[k], slow[k], k)
