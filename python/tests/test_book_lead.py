"""Order books with prices coded without the book (write_book(price_coding="lead"), ladder mode 2).

Every read must give back exactly what was written and exactly what the book-coded file gives: whole
tables, single columns (the price column decodes without the replay, the quantity through the
direct-indexed replay or the BookHT), depth views, time windows and several threads."""

from __future__ import annotations

import numpy as np
import pytest

import aura
from aura._core import AURA_CTX_DEPTH8, AURA_LADDER_LEAD, AURA_OP_STATE
from conftest import assert_arrays_identical, assert_tables_identical
from test_book import check_depth, simulate


def runs_book(msgs: int, seed: int, *, max_run: int = 30, price0: int = 100_000, spread: int = 400,
              dtype=np.float64, scale: int = 2):
    """Messages whose sides hold 0..max_run levels each, so group runs cross the 8-row stores of the price
    rebuild at every length, and empty sides come at random."""
    r = np.random.default_rng(seed)
    ts, side, px, qty = [], [], [], []
    t = 1_700_000_000_000
    for m in range(msgs):
        t += int(r.integers(1, 9))
        for s, sign in ((0, -1), (1, 1)):
            n = int(r.integers(0, max_run + 1)) if r.random() < 0.8 else 0
            if n == 0:
                continue
            start = price0 + sign * int(r.integers(1, spread))
            gaps = r.integers(1, 6, n)
            ps = start + sign * np.cumsum(gaps)
            for p in ps:
                ts.append(t)
                side.append(s)
                px.append(int(p))
                qty.append(0 if r.random() < 0.2 else int(r.integers(1, 10_000)))
    price = np.array(px, dtype=np.int64)
    if dtype == np.float64:
        price = price / 10**scale
    return {"ts": np.array(ts, dtype=np.int64), "side": np.array(side, dtype=np.int8),
            "price": price.astype(dtype), "qty": np.array(qty, dtype=np.float64) / 1000}


def check_same(flat: dict, b: bytes, ref: bytes | None = None, threads: int = 1) -> None:
    got = aura.read(b, threads=threads)
    assert list(got) == list(flat)
    for k in flat:
        assert_arrays_identical(got[k], flat[k], k)
    for k in ("price", "qty"):
        one = aura.read(b, columns=[k], threads=threads)
        assert list(one) == [k]
        assert_arrays_identical(one[k], flat[k], k)
    if ref is not None:
        for k in ("price", "qty"):
            assert_arrays_identical(aura.read(b, columns=[k], as_float=False, threads=threads)[k],
                                    aura.read(ref, columns=[k], as_float=False, threads=threads)[k], k)
        assert aura.read(b, as_arrow=True, threads=threads).equals(aura.read(ref, as_arrow=True, threads=threads))
        for depth in (1, 7):  # the direct-indexed depth view against the BookHT one of the book-coded file
            for as_float in (True, False):
                dv = aura.read(b, depth=depth, as_float=as_float, threads=threads)
                dr = aura.read(ref, depth=depth, as_float=as_float, threads=threads)
                for k in dr:
                    assert_arrays_identical(dv[k], dr[k], f"depth {depth} {k}")


@pytest.mark.parametrize("block_size", [64, 1000, 65_536])
@pytest.mark.parametrize("threads", [1, 3])
def test_lead_coding_round_trip_and_depth(block_size: int, threads: int) -> None:
    flat, expect = simulate(4000, snap_every=700)
    b = aura.write_book(None, flat, block_size=block_size, price_coding="lead")
    ref = aura.write_book(None, flat, block_size=block_size)
    assert b[5] & 0x04 and not ref[5] & 0x04  # the prefix flag marks a file whose blocks use ladder mode 2
    check_same(flat, b, ref, threads)
    for depth in (1, 5, 20):
        check_depth(aura.read(b, depth=depth, threads=threads), expect, depth)
    lo, hi = expect[1200][0], expect[2500][0]
    w, wr = aura.read(b, start=lo, end=hi), aura.read(ref, start=lo, end=hi)
    for k in wr:
        assert_arrays_identical(w[k], wr[k], k)


@pytest.mark.parametrize("seed", range(4))
@pytest.mark.parametrize("block_size", [16, 100, 65_536])
def test_lead_coding_runs_of_every_length(seed: int, block_size: int) -> None:
    """Runs of 0..30 levels per side, empty sides at random, blocks ending inside the last 8 rows."""
    flat = runs_book(900, seed)
    b = aura.write_book(None, flat, block_size=block_size, price_coding="lead")
    check_same(flat, b, aura.write_book(None, flat, block_size=block_size))


def test_lead_coding_far_apart_prices_and_int64_limits() -> None:
    """Prices too far apart for the direct-indexed replay (it falls back to the BookHT), and int64 ticks
    near both ends, where the residuals of the lead coding wrap."""
    flat = runs_book(400, 7, max_run=12)
    far = flat["price"].copy()
    far[::97] *= 1e7  # a few levels nine decimal orders away
    flat["price"] = far
    b = aura.write_book(None, flat, block_size=50, price_coding="lead")
    check_same(flat, b, aura.write_book(None, flat, block_size=50))

    edge = runs_book(300, 8, max_run=10, dtype=np.int64)
    p = edge["price"]
    p = np.where(np.arange(len(p)) % 3 == 0, np.iinfo(np.int64).max - (p % 1000), np.iinfo(np.int64).min + 1 + p % 1000)
    # keep each side ordered within a message as feeds list it: bids falling, asks rising
    out = p.copy()
    for s, desc in ((0, True), (1, False)):
        idx = np.flatnonzero(edge["side"] == s)
        msg = edge["ts"][idx]
        for t in np.unique(msg):
            j = idx[msg == t]
            v = np.unique(p[j])
            if len(v) < len(j):
                v = np.concatenate([v, np.iinfo(np.int64).min + 2000 + np.arange(len(j) - len(v))])
                v = np.unique(v)
            out[j] = np.sort(v)[::-1] if desc else np.sort(v)
    edge["price"] = out
    b = aura.write_book(None, edge, block_size=40, price_coding="lead")
    check_same(edge, b, aura.write_book(None, edge, block_size=40))


def test_lead_coding_with_snapshots_in_some_blocks() -> None:
    """Blocks with snapshot messages replay with the BookHT, the others with direct-indexed arrays."""
    flat, expect = simulate(3000, snap_every=450, levels=20)
    for bs in (32, 300):
        b = aura.write_book(None, flat, block_size=bs, price_coding="lead")
        check_same(flat, b, aura.write_book(None, flat, block_size=bs))
        check_depth(aura.read(b, depth=7), expect, 7)


def two_state_book(msgs: int = 1500, seed: int = 5):
    """Messages with an order count per level that keeps its value from one update of the level to the next."""
    r = np.random.default_rng(seed)
    resting: dict[tuple[int, int], tuple[int, int]] = {}
    ts, nb, na, px, qty, orders = [], [], [], [], [], []
    t = 1_000
    for _ in range(msgs):
        t += 1
        counts = []
        for g, sign in ((0, -1), (1, 1)):
            lv = sorted({int(x) for x in r.integers(1, 40, int(r.integers(0, 6)))})
            for d in lv:
                p = 50_000 + sign * d
                q = 0 if r.random() < 0.25 else int(r.integers(1, 900))
                old = resting.get((g, p), (0, int(r.integers(1, 9))))
                o = old[1] if r.random() < 0.8 else int(r.integers(1, 9))
                resting[(g, p)] = (q, o)
                px.append(p / 10)
                qty.append(float(q))
                orders.append(o)
            counts.append(len(lv))
        ts.append(t)
        nb.append(counts[0])
        na.append(counts[1])
    par = {"ts": np.array(ts, np.int64), "is_snapshot": np.zeros(msgs, bool)}
    child = {"price": np.array(px), "qty": np.array(qty), "orders": np.array(orders, np.int64)}
    return par, [("bids", -1, np.array(nb, np.int64)), ("asks", 1, np.array(na, np.int64))], child


@pytest.mark.parametrize("lead", [False, True])
def test_two_state_columns(lead: bool) -> None:
    par, groups, child = two_state_book()
    schema = aura.book(1, 0, extra_child={"orders": "int64"})
    raw = schema._raw
    idx = {raw.columns[i].name.decode(): i for i in range(raw.num_columns)}
    sl = raw.columns[idx["orders"]]
    sl.pred_op, sl.ref_a, sl.ctx_mode = AURA_OP_STATE, idx["price"], AURA_CTX_DEPTH8
    if lead:
        raw.columns[idx["price"]].pred_param = AURA_LADDER_LEAD
    b = aura.write_bytes(par, schema=schema, child_data=child, groups=groups, block_size=200)
    assert bool(b[5] & 0x04) == lead
    by = {c["name"]: c for c in aura.info(b)["columns"]}
    assert by["orders"]["predictor"] == "state"
    back = aura.read(b, nested=True)
    for k, v in {**par, **child}.items():
        assert_arrays_identical(back[k], v, k)
    for k in ("price", "qty", "orders"):
        assert_arrays_identical(aura.read(b, columns=[k], nested=True)[k], child[k], k)


def test_ladder_mode_2_needs_the_prefix_flag() -> None:
    """A block in ladder mode 2 is refused unless the prefix says the file uses it; a flag this reader does not
    know is refused as a file from a newer release."""
    flat, _ = simulate(500)
    b = bytearray(aura.write_book(None, flat, price_coding="lead"))
    assert b[5] & 0x04
    b[5] &= ~0x04
    with pytest.raises(aura.AuraError, match="damaged"):
        aura.read(bytes(b))
    b[5] |= 0x04 | 0x10  # (0x08 marks ladder mode 3)
    with pytest.raises(aura.AuraError, match="newer release"):
        aura.read(bytes(b))
    flat2 = {k: v for k, v in flat.items()}
    with pytest.raises(ValueError, match="price_coding"):
        aura.write_book(None, flat2, price_coding="best")


def test_lead_coding_costs_little_on_a_feed_like_book() -> None:
    flat, _ = simulate(6000, snap_every=3000, levels=30)
    a, b = aura.write_book(None, flat), aura.write_book(None, flat, price_coding="lead")
    assert len(b) < 1.15 * len(a)


@pytest.mark.parametrize("price_coding", ["book", "lead"])
@pytest.mark.parametrize("block_size", [16, 61, 4096])
def test_flat_reads_repeat_message_columns_exactly(price_coding: str, block_size: int) -> None:
    """Whole flat reads repeat each message column (8-, 4- and 1-byte values) on the message's level rows and
    rebuild the side; messages of 0..60 levels, block ends at every offset, three decoder threads."""
    flat = runs_book(700, 11)
    _, msg = np.unique(flat["ts"], return_inverse=True)
    flat["seq"] = msg.astype(np.int32) * 7 + 1
    flat["flag"] = (msg % 3 == 0)
    flat["ts2"] = flat["ts"] * 1000 + 5
    flat["venue"] = np.array(["x", "yy", "zzz", "w"], dtype=object)[msg % 4]  # string ids: 4-byte repeats
    b = aura.write_book(None, flat, block_size=block_size, price_coding=price_coding,
                        message_columns=["seq", "flag", "ts2", "venue"])
    for threads in (1, 3):
        got = aura.read(b, threads=threads)
        assert list(got) == list(flat)
        for k in flat:
            assert_arrays_identical(got[k], flat[k], k)
        t = aura.read(b, threads=threads, as_arrow=True)
        for k in flat:
            assert_arrays_identical(t[k].to_numpy(zero_copy_only=False), flat[k], k)


def sparse_snapshots(msgs: int = 1500, levels: int = 25, seed: int = 9):
    """Snapshot messages of 25 levels per side on sparse ticks that mostly persist from one snapshot to the
    next: the walk (gap to the next level resting in the book) codes their prices nearly for free."""
    r = np.random.default_rng(seed)
    ts, side, px, qty, snap = [], [], [], [], []
    bids = sorted(set(int(x) for x in 100_000 - np.cumsum(r.integers(2, 11, levels))), reverse=True)
    asks = sorted(set(int(x) for x in 100_050 + np.cumsum(r.integers(2, 11, levels))))
    for m in range(msgs):
        if r.random() < 0.1:  # the deepest level moves
            bids = sorted(set(bids[:-1] + [bids[-1] - int(r.integers(2, 11))]), reverse=True)
        if r.random() < 0.1:
            asks = sorted(set(asks[:-1] + [asks[-1] + int(r.integers(2, 11))]))
        for s_, lv in ((0, bids), (1, asks)):
            for p in lv:
                ts.append(1_000 + m)
                side.append(s_)
                px.append(p / 10)
                qty.append(float(r.integers(1, 50)))
                snap.append(True)
    return {"ts": np.array(ts, np.int64), "side": np.array(side, np.int8), "price": np.array(px),
            "qty": np.array(qty), "is_snapshot": np.array(snap)}


def test_auto_price_coding_picks_the_lead_only_where_it_is_cheap() -> None:
    """auto: an update feed gets ladder mode 2 (the same bytes as "lead" but for nothing); sparse snapshots,
    whose prices the walk codes almost for free, keep the book coding (the same blocks as "book") or take
    mode 3, the walk over the previous snapshot, at about the book coding's size (then only mode 3's flag)."""
    flat, expect = simulate(3000, snap_every=1500)
    auto, lead = aura.write_book(None, flat, price_coding="auto"), aura.write_book(None, flat, price_coding="lead")
    assert auto == lead  # no block uses mode 3, so no flag for it
    check_same(flat, auto)
    check_depth(aura.read(auto, depth=5), expect, 5)
    snaps = sparse_snapshots()
    a, b = aura.write_book(None, snaps, price_coding="auto"), aura.write_book(None, snaps)
    assert not a[5] & 0x04  # no block uses mode 2
    if not a[5] & 0x08:
        assert a == b  # no prefix flag: the very file "book" writes
    def price_bytes(f: bytes) -> int:
        return next(c["compressed_bytes"] for c in aura.info(f)["columns"] if c["name"] == "price")
    assert price_bytes(aura.write_book(None, snaps, price_coding="lead")) > 1.5 * price_bytes(b)
    assert price_bytes(a) <= 1.25 * price_bytes(b)
    check_same(snaps, a, b)


@pytest.mark.parametrize("missing,ints", [(None, False), ("nan", False), ("null", True)])
def test_wide_snapshot_reads_of_lead_coded_books(missing, ints) -> None:
    """A wide snapshot table whose book prices are lead-coded (aura.write(..., price_coding="lead")): each level
    column alone, the whole table and depth views read back
    exactly and as from the book-coded file. A price-only read goes through aura_file_read_wide, which must not
    take its level sink for a depth view."""
    from test_book import wide_snapshots
    t = wide_snapshots(n=2500, depth=6, seed=4, missing=missing, ints=ints)
    ref = aura.write_bytes(t, block_size=300)
    b = aura.write_bytes(t, block_size=300, price_coding="lead")  # the wide writer passes it to the core
    assert b[5] & 0x04 and aura.info(b)["book_layout"] == "wide"
    for threads in (1, 3):
        assert_tables_identical(aura.read(b, as_arrow=True, threads=threads), t)
        for nm in ("bid_0_price", "ask_3_price", "bid_5_size", "ask_0_size"):
            for as_float in (True, False):
                got = aura.read(b, columns=[nm], as_float=as_float, threads=threads)[nm]
                want = aura.read(ref, columns=[nm], as_float=as_float, threads=threads)[nm]
                assert_arrays_identical(np.ma.getdata(got), np.ma.getdata(want), nm)
                assert np.array_equal(np.ma.getmaskarray(got), np.ma.getmaskarray(want)), nm
    for depth in (1, 4):
        dv, dr = aura.read(b, depth=depth), aura.read(ref, depth=depth)
        for k in dr:
            assert_arrays_identical(dv[k], dr[k], k)


@pytest.mark.parametrize("price_coding,flag", [("lead", True), ("auto", False), ("book", False)])
def test_lead_flag_says_what_the_blocks_use_after_blocks_without_levels(price_coding, flag) -> None:
    """The prefix flag AURA_F_LADDER_LEAD is set only when a block uses ladder mode 2. The writer holds blocks
    without a ladder mode byte (no levels) back from the header until one decides: here the first two blocks
    have no levels at all. "auto" does not take mode 2 on these snapshots, so its file has no mode-2 flag (it
    may take mode 3 and set only that flag; without it, it is the file "book" writes); "lead" sets it, and
    every file reads back exactly."""
    from conftest import assert_tables_identical
    from test_book import wide_snapshots
    import pyarrow as pa
    t = wide_snapshots(n=2500, depth=4, seed=4, missing="nan")
    cols = {}
    for nm in t.column_names:
        a = t[nm].to_numpy().copy()
        if nm.endswith("_price") or nm.endswith("_size"):
            a = a.astype(float)
            a[:700] = np.nan
        cols[nm] = a
    t = pa.table(cols)
    ref = aura.write_bytes(t, block_size=300)
    b = aura.write_bytes(t, block_size=300, price_coding=price_coding)
    assert aura.info(b)["book_layout"] == "wide"
    assert bool(b[5] & 0x04) == flag
    if not b[5] & 0x0C:
        assert b == ref
    for threads in (1, 3):
        assert_tables_identical(aura.read(b, as_arrow=True, threads=threads), t)
    for depth in (1, 3):
        dv, dr = aura.read(b, depth=depth), aura.read(ref, depth=depth)
        for k in dr:
            assert_arrays_identical(dv[k], dr[k], k)


@pytest.mark.parametrize("block_size", [1024, 65_536])
def test_books_whose_prices_drift_far_within_a_block(block_size: int) -> None:
    """Prices that drift by thousands of ticks inside a block: the flat-array replay of book-coded files starts
    its window at the seed and first prices and must grow it as the keys come (with snapshots in some blocks)."""
    flat = runs_book(4000, 41, max_run=8, spread=60)
    m = np.unique(flat["ts"], return_inverse=True)[1]
    drift = (m * 7).astype(np.int64)  # 7 ticks per message: 28,000 ticks over the file
    flat["price"] = np.round(flat["price"] + drift / 100, 2)
    snap = np.zeros(len(m), bool)
    snap[m % 1500 == 3] = True
    flat["is_snapshot"] = snap
    b = aura.write_book(None, flat, block_size=block_size)
    check_same(flat, b, aura.write_book(None, flat, block_size=block_size, price_coding="lead"))


def undo_book(msgs: int, seed: int, *, jump_at: int | None = None, jump: int = 0, snap_every: int = 0):
    """Messages over three state columns (qty, orders, age) where each column of a level, independently of the
    others, keeps its value, goes back to its value before the last update (STATE code 2), takes a new value or
    becomes 0, with snapshot messages every `snap_every` messages and the whole book moving `jump` ticks at
    message `jump_at`. Returns the message and level columns, the groups and the top of book after every
    message, from a plain dict book."""
    r = np.random.default_rng(seed)
    cur: dict[tuple[int, int], list[int]] = {}
    prev: dict[tuple[int, int], list[int]] = {}
    ts, snaps, nb, na, px, cols, expect = [], [], [], [], [], ([], [], []), []
    mid = 40_000
    for m in range(msgs):
        if jump_at is not None and m == jump_at:
            mid += jump
        snap = bool(snap_every) and m % snap_every == snap_every - 1
        counts, touched = [], set()
        for g, sign in ((0, -1), (1, 1)):
            lv = sorted({int(x) for x in r.integers(1, 30, int(r.integers(0, 7)))})
            if snap:
                lv = sorted({int(x) for x in r.integers(1, 30, 12)})
            for d in lv:
                key = (g, mid + sign * d)
                c, pv = cur.get(key, [0, 0, 0]), prev.get(key, [0, 0, 0])
                new = []
                for j in range(3):
                    u = r.random()
                    if u < 0.3:
                        new.append(pv[j])
                    elif u < 0.45:
                        new.append(c[j])
                    elif u < 0.55:
                        new.append(0)
                    else:
                        new.append(int(r.integers(1, 50)) * (10 if j == 0 else 1))
                prev[key], cur[key] = c, new
                touched.add(key)
                px.append(key[1])
                for j in range(3):
                    cols[j].append(new[j])
            counts.append(len(lv))
        if snap:  # 7.6: every resting level the snapshot did not list is cleared
            for key in [k for k, v in cur.items() if v[0] > 0 and k not in touched]:
                prev[key], cur[key] = cur[key], [0, 0, 0]
        ts.append(1_000 + m)
        snaps.append(snap)
        nb.append(counts[0])
        na.append(counts[1])
        bids = sorted(((p, v[0]) for (g, p), v in cur.items() if g == 0 and v[0] > 0), reverse=True)
        asks = sorted((p, v[0]) for (g, p), v in cur.items() if g == 1 and v[0] > 0)
        expect.append((1_000 + m, bids, asks))
    par = {"ts": np.array(ts, np.int64), "is_snapshot": np.array(snaps, bool)}
    child = {"price": np.array(px, np.int64) / 10, "qty": np.array(cols[0], np.float64),
             "orders": np.array(cols[1], np.int64), "age": np.array(cols[2], np.int64)}
    groups = [("bids", -1, np.array(nb, np.int64)), ("asks", 1, np.array(na, np.int64))]
    return par, groups, child, expect


def write_undo_book(par, groups, child, lead: bool, block_size: int) -> bytes:
    schema = aura.book(1, 0, extra_child={"orders": "int64", "age": "int64"})
    raw = schema._raw
    idx = {raw.columns[i].name.decode(): i for i in range(raw.num_columns)}
    for nm in ("orders", "age"):
        sl = raw.columns[idx[nm]]
        sl.pred_op, sl.ref_a, sl.ctx_mode = AURA_OP_STATE, idx["price"], AURA_CTX_DEPTH8
    if lead:
        raw.columns[idx["price"]].pred_param = AURA_LADDER_LEAD
    b = aura.write_bytes(par, schema=schema, child_data=child, groups=groups, block_size=block_size)
    by = {c["name"]: c for c in aura.info(b)["columns"]}
    assert all(by[k]["predictor"] == "state" for k in ("qty", "orders", "age"))
    return b


def check_undo_book(b: bytes, par, child, expect, threads: int) -> None:
    back = aura.read(b, nested=True, threads=threads)
    for k, v in {**par, **child}.items():
        assert_arrays_identical(back[k], v, k)
    for k in ("price", "qty", "orders", "age"):
        assert_arrays_identical(aura.read(b, columns=[k], nested=True, threads=threads)[k], child[k], k)
    for k in (1, 4):
        view = aura.read(b, depth=k, threads=threads)
        expect_px = [(t, [(p / 10, float(q)) for p, q in bd], [(p / 10, float(q)) for p, q in ak])
                     for t, bd, ak in expect]
        check_depth(view, expect_px, k)


@pytest.mark.parametrize("lead", [False, True])
@pytest.mark.parametrize("snap_every", [0, 37])
@pytest.mark.parametrize("block_size", [50, 4000])
def test_flat_book_keeps_current_and_previous_of_every_state_column(lead, snap_every, block_size) -> None:
    """The flat-array replays keep each level's current and previous value for every state column: a column
    that goes back to its previous value (STATE code 2) while another column of the same level takes a new
    one, in book-coded (ladder modes 0 and 1) and lead-coded blocks, with and without snapshot messages."""
    par, groups, child, expect = undo_book(2500, 17, snap_every=snap_every)
    b = write_undo_book(par, groups, child, lead, block_size)
    for threads in (1, 3):
        check_undo_book(b, par, child, expect, threads)


@pytest.mark.parametrize("lead", [False, True])
@pytest.mark.parametrize("jump", [3_000, 400_000, -(1 << 50)])
def test_a_block_whose_prices_leave_the_flat_window_midway(lead, jump) -> None:
    """The book moves far in the middle of a block. A few thousand ticks: the flat window grows. Hundreds of
    thousands, or 2^50: the window would pass its limit after rows were already replayed, and the block is
    replayed again from its start with the BookHT; every value must come out the same."""
    par, groups, child, expect = undo_book(1200, 23, jump_at=700, jump=jump, snap_every=97)
    b = write_undo_book(par, groups, child, lead, 1000)
    check_undo_book(b, par, child, expect, 1)



@pytest.mark.parametrize("lead", [False, True])
def test_a_snapshot_that_lists_a_resting_level_twice_still_clears_the_others(lead) -> None:
    """The flat replay stops clearing a snapshot once its stale levels (resting before it, not listed) are
    gone. A level listed twice is one touched level, not two: counted twice, the walk would stop before the
    last stale levels and leave them in the book."""
    msgs = [(1, False, [(99.5, 5.0), (99.0, 2.0), (98.5, 3.0)], [(100.5, 4.0), (101.0, 1.0)])]
    msgs += [(2, True, [(99.5, 6.0), (99.5, 7.0)], [(100.5, 2.0), (100.5, 3.0)])]  # 99.0, 98.5, 101.0 are stale
    msgs += [(3, False, [(98.0, 1.0)], [])]
    msgs += [(4, True, [(98.0, 1.0), (98.0, 2.0), (99.5, 1.0)], [(102.0, 5.0), (100.5, 1.0)])]  # nothing stale
    msgs += [(5, True, [(97.0, 1.0)], [(103.0, 1.0)])]                         # every old level stale
    levels = [lv for m in msgs for lv in (m[2] + m[3])]
    schema = aura.book(1, 0)
    if lead:
        raw = schema._raw
        raw.columns[[raw.columns[i].name for i in range(raw.num_columns)].index(b"price")].pred_param = AURA_LADDER_LEAD
    b = aura.write_bytes({"ts": np.array([m[0] for m in msgs], np.int64),
                          "is_snapshot": np.array([m[1] for m in msgs], bool)}, schema=schema,
                         child_data={"price": np.array([lv[0] for lv in levels]),
                                     "qty": np.array([lv[1] for lv in levels])},
                         groups=[("bids", -1, np.array([len(m[2]) for m in msgs], np.int64)),
                                 ("asks", 1, np.array([len(m[3]) for m in msgs], np.int64))], block_size=64)
    assert bool(b[5] & 0x04) == lead
    top = aura.read(b, depth=4)
    nan = float("nan")
    want_bids = [[99.5, 99.0, 98.5, nan], [99.5, nan, nan, nan], [99.5, 98.0, nan, nan], [99.5, 98.0, nan, nan],
                 [97.0, nan, nan, nan]]
    want_asks = [[100.5, 101.0, nan, nan], [100.5, nan, nan, nan], [100.5, nan, nan, nan],
                 [100.5, 102.0, nan, nan], [103.0, nan, nan, nan]]
    assert_arrays_identical(top["bid_px"], np.array(want_bids), "bid_px")
    assert_arrays_identical(top["ask_px"], np.array(want_asks), "ask_px")
    assert top["bid_qty"][1, 0] == 7.0 and top["bid_qty"][3].tolist() == [1.0, 2.0, 0.0, 0.0]
    assert aura.read(b, nested=True)["qty"].tolist() == [lv[1] for lv in levels]
