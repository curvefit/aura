"""Fast read paths must give exactly what the general ones give."""
from __future__ import annotations

import numpy as np
import pyarrow as pa
import pytest

import aura
from conftest import assert_tables_identical
from test_book import wide_snapshots


@pytest.mark.parametrize("missing,ints", [(None, False), ("nan", False), ("null", False), ("null", True), (None, True)])
def test_wide_levels_come_back_in_every_read_form(missing, ints):
    t = wide_snapshots(n=9000, depth=7, seed=11, missing=missing, ints=ints)
    raw = aura.write_bytes(t, fold=True, block_size=1024)
    assert aura.info(raw)["book_layout"] == "wide"
    ts = t["timestamp"].to_numpy()
    lo, hi = int(ts[3000]), int(ts[5200])
    level = [c for c in t.column_names if c not in ("timestamp", "seq")]
    assert_tables_identical(aura.read(raw, as_arrow=True), t)
    assert_tables_identical(aura.read(raw, as_arrow=True, threads=3), t)
    win = pa.compute.and_(pa.compute.greater_equal(t["timestamp"], pa.scalar(lo, t["timestamp"].type)),
                          pa.compute.less_equal(t["timestamp"], pa.scalar(hi, t["timestamp"].type)))
    assert_tables_identical(aura.read(raw, start=lo, end=hi, as_arrow=True), t.filter(win))
    cols = [level[5], "seq", level[0]]
    assert_tables_identical(aura.read(raw, columns=cols, as_arrow=True), t.select(cols))
    got = aura.read(raw, columns=[level[-1]], start=lo, end=hi)
    want = t.filter(win)[level[-1]]
    _same({"x": got[level[-1]]}, {"x": aura.read(raw, start=lo, end=hi)[level[-1]]})
    assert np.ma.getdata(got[level[-1]]).tolist()[:5] == np.ma.getdata(
        aura.read(raw, start=lo, end=hi)[level[-1]]).tolist()[:5] and len(got[level[-1]]) == len(want)


def _same(a, b):
    assert list(a) == list(b)
    for k in a:
        x, y = a[k], b[k]
        assert type(x) is type(y) and x.dtype == y.dtype, k
        if isinstance(x, np.ma.MaskedArray):
            assert np.array_equal(np.ma.getmaskarray(x), np.ma.getmaskarray(y)), k
            x, y = x.data, y.data
        assert np.array_equal(x, y, equal_nan=x.dtype.kind == "f"), k


def test_integer_text_is_python_str_of_every_value():
    import capi
    rng = np.random.default_rng(4)
    v = np.concatenate([np.array([0, 1, -1, 9, 10, -10, 99, 100, 2**63 - 1, -2**63, 10**18, -10**18 + 1], np.int64),
                        rng.integers(-2**63, 2**63 - 1, 5000, dtype=np.int64),
                        rng.integers(-1000, 1000, 5000).astype(np.int64)])
    for threads in (1, 3):
        assert capi.int_text(v, threads) == [str(int(x)) for x in v]


def test_dictionary_text_takes_entries_and_refuses_ids_outside_the_dictionary():
    import capi
    words = [b"", b"a", b"bid", b"\x00\xff", "€uro".encode()]
    ids = [1, 0, 4, 3, 2, 2, 0, 4]
    t = pa.table({"b": pa.array([None if k == 4 else words[i] for k, i in enumerate(ids)], pa.binary())})
    raw = aura.write_bytes(t, ts=False)
    assert_tables_identical(aura.read(raw, as_arrow=True), t)
    assert aura.read(raw)["b"].tolist() == t["b"].to_pylist()
    f = capi.text_file(words, binary=True)
    try:
        assert capi.form_text(f, np.array([-1], np.int32)) == -4  # AURA_ERR_CORRUPT
        assert capi.form_text(f, np.array([0, 5], np.int32)) == -4
    finally:
        f.close()


def test_text_offsets_are_64_bits_for_large_text_and_past_two_gigabytes():
    """Arrow string arrays index bytes with int32: a column held with 64-bit offsets (or of more bytes) gets them"""
    import capi
    for typ, width in ((pa.string(), 4), (pa.large_string(), 8), (pa.large_binary(), 8)):
        t = pa.table({"s": pa.array(["x%d" % (k % 7) for k in range(50)], typ)})
        raw = aura.write_bytes(t, ts=False)
        with aura._File(raw, True) as f:
            r = aura._core_read(f, None, None, None, flags=aura._flags(True, True))
            assert r.cols[0].offsets_width == width
        assert_tables_identical(aura.read(raw, as_arrow=True), t)
    words = [str(x) for x in range(10)]
    f = capi.text_file(words)
    try:
        assert f.sc.columns[0].text_form == 1  # integer text
        v = np.arange(10, dtype=np.int64)
        off64 = np.empty(11, np.int64)
        data = np.empty(10, np.uint8)
        assert capi.L.aura_file_text(f.ptr, 0, v.ctypes.data, None, None, 10, None, off64.ctypes.data,
                                     data.ctypes.data, 1) == 10
        assert off64.tolist() == list(range(11)) and bytes(data) == b"0123456789"
    finally:
        f.close()


def _deep_book_table(n_msgs: int, depth_side: int, side_kind: str = "int8", snap_every: int = 8, seed: int = 7):
    rng = np.random.default_rng(seed)
    per = 2 * depth_side
    total = n_msgs * per
    m = np.repeat(np.arange(n_msgs, dtype=np.int64), per)
    ts = (1_700_000_000_000_000_000 + m * 1_000_000)
    snap = (m % snap_every) == 0
    lvl = np.tile(np.arange(per, dtype=np.int64), n_msgs)
    is_ask = lvl >= depth_side
    rank = np.where(is_ask, lvl - depth_side, lvl)
    mid = 50_000 + np.cumsum(rng.choice([-1, 0, 0, 1], size=n_msgs))[m]
    px = np.where(is_ask, mid + 1 + rank, mid - 1 - rank).astype(np.float64) / 100.0
    qty_i = rng.integers(100, 120_000, size=per, dtype=np.int64)[lvl]
    mut = rng.random(total) < 0.35
    qty_i = qty_i.copy()
    qty_i[mut] = rng.integers(0, 120_000, size=int(mut.sum()), dtype=np.int64)
    qty_i[snap & (qty_i == 0)] = 500
    qty = qty_i.astype(np.float64) / 1000.0

    feeds = np.array(["primary", "backup", "replay"], dtype=object)
    feed_arr = pa.array([None if (i % 11 == 0) else feeds[i % 3] for i in m], type=pa.string())
    kind_arr = pa.array(["snapshot" if s else "delta" for s in snap], type=pa.large_string())
    tag_vals = [b"AA01", b"BB02"]
    tag_arr = pa.array([None if (i % 13 == 0) else tag_vals[i & 1] for i in m], type=pa.binary(4))

    if side_kind == "int8":
        side, sv = pa.array(is_ask.astype(np.int8), pa.int8()), (0, 1)
    elif side_kind == "int16":
        side, sv = pa.array(np.where(is_ask, 200, -100), pa.int16()), (-100, 200)
    elif side_kind == "bool":
        side, sv = pa.array(is_ask, pa.bool_()), (False, True)
    elif side_kind == "str_eq":
        side, sv = pa.array(np.where(is_ask, "ask", "bid"), pa.string()), ("bid", "ask")
    elif side_kind == "str_var":
        side, sv = pa.array(np.where(is_ask, "SELL", "B"), pa.string()), ("B", "SELL")
    else:
        raise ValueError(side_kind)

    all_null_i64 = pa.nulls(total, type=pa.int64())
    all_null_f64 = pa.nulls(total, type=pa.float64())
    part_null_f64 = pa.array((qty_i // 2).astype(np.float64) / 1000.0, mask=(lvl % 3 == 0), type=pa.float64())
    tbl = pa.table({
        "ts": pa.array(ts, pa.timestamp("ns")),
        "seq": pa.array(m + 10, pa.int64()),
        "feed": feed_arr,
        "kind": kind_arr,
        "tag": tag_arr,
        "is_snapshot": pa.array(snap, pa.bool_()),
        "side": side,
        "price": pa.array(px, pa.float64()),
        "qty": pa.array(qty, pa.float64()),
        "order_count": all_null_i64,
        "extra_null_f": all_null_f64,
        "qty2": part_null_f64,
    })
    return tbl, sv


@pytest.mark.parametrize("side_kind", ["int8", "int16", "bool", "str_eq", "str_var"])
def test_deep_book_fast_paths_round_trip_exact(tmp_path, side_kind):
    """Deep books exercise repeated multi-value text, all-null RAW, direct float64 price gather,
    derived side variants, and zero-copy worker-side scan."""
    t, sv = _deep_book_table(n_msgs=120, depth_side=40, side_kind=side_kind, snap_every=8, seed=19)
    p = tmp_path / f"deep_{side_kind}.aura"
    with aura.BookWriter(
        p, ts="ts", side="side", side_values=sv, price="price", qty="qty", snapshot="is_snapshot",
        message_columns=["seq", "feed", "kind", "tag"],
        level_columns=["order_count", "extra_null_f", "qty2"],
        block_size=30,
    ) as w:
        w.write(t)

    for threads in (1, 3):
        assert_tables_identical(aura.read(p, as_arrow=True, threads=threads), t)
        # Keep every scanned batch alive across iterations to verify independent AuraResult ownership
        batches_pa = list(aura.scan(p, as_arrow=True, threads=threads))
        batches_np = list(aura.scan(p, as_arrow=False, threads=threads))
        assert len(batches_pa) >= 3 and len(batches_np) == len(batches_pa)
        assert sum(len(b["price"]) for b in batches_pa) == t.num_rows
        assert pa.concat_arrays([b["price"] for b in batches_pa]).equals(t["price"].combine_chunks())
        assert pa.concat_arrays([b["qty"] for b in batches_pa]).equals(t["qty"].combine_chunks())
        assert pa.concat_arrays([b["order_count"] for b in batches_pa]).equals(t["order_count"].combine_chunks())
        assert pa.concat_arrays([b["extra_null_f"] for b in batches_pa]).equals(t["extra_null_f"].combine_chunks())
        assert pa.concat_arrays([b["qty2"] for b in batches_pa]).equals(t["qty2"].combine_chunks())
        assert np.array_equal(
            np.concatenate([b["price"] for b in batches_np]).view(np.uint64),
            t["price"].combine_chunks().to_numpy(zero_copy_only=False).view(np.uint64),
        )

    # Time window + repeated nullable text + unaligned slice
    ts_np = t["ts"].to_numpy()
    lo, hi = int(ts_np[17 * 80]), int(ts_np[73 * 80])
    win = pa.compute.and_(
        pa.compute.greater_equal(t["ts"], pa.scalar(lo, t["ts"].type)),
        pa.compute.less_equal(t["ts"], pa.scalar(hi, t["ts"].type)),
    )
    assert_tables_identical(aura.read(p, start=lo, end=hi, as_arrow=True, threads=3), t.filter(win))


def test_deep_book_mode3_partial_runs_and_all_rest_clears(tmp_path):
    """Mode-3 partial zero-residual runs and clearing snapshots after runs exceeding T levels round-trip exactly."""
    t, sv = _deep_book_table(n_msgs=160, depth_side=60, side_kind="int8", snap_every=1, seed=23)
    p = tmp_path / "mode3_snap.aura"
    with aura.BookWriter(
        p, ts="ts", side="side", side_values=sv, price="price", qty="qty", snapshot="is_snapshot",
        message_columns=["seq", "feed", "kind", "tag"],
        level_columns=["order_count", "extra_null_f", "qty2"],
        block_size=3000,
    ) as w:
        w.write(t)
    assert_tables_identical(aura.read(p, as_arrow=True, threads=3), t)
    d1 = aura.read(p, depth=10, threads=1)
    d3 = aura.read(p, depth=10, threads=3)
    _same(d1, d3)

    # Long update run between snapshots (run > T) triggers book_sizes_t's all_rest scan path
    t2, sv2 = _deep_book_table(n_msgs=140, depth_side=50, side_kind="int8", snap_every=60, seed=29)
    p2 = tmp_path / "all_rest.aura"
    with aura.BookWriter(
        p2, ts="ts", side="side", side_values=sv2, price="price", qty="qty", snapshot="is_snapshot",
        message_columns=["seq", "feed", "kind", "tag"],
        level_columns=["order_count", "extra_null_f", "qty2"],
        block_size=8000,
    ) as w:
        w.write(t2)
    assert_tables_identical(aura.read(p2, as_arrow=True, threads=3), t2)
    _same(aura.read(p2, depth=5, threads=1), aura.read(p2, depth=5, threads=3))


@pytest.mark.parametrize("span", [500, 120_000, 600_000])
def test_key_predictors_direct_and_hash_spans(span):
    """KEY_STEP and KEY_STATE must be bit-exact across small direct, widened direct (<=262K), and hash-table spans."""
    rng = np.random.default_rng(100 + span)
    n = 12_000
    # Construct keys spanning `span` with repeats so planner picks KEY_STEP / KEY_STATE
    pool = np.unique(rng.integers(0, span, size=min(span, 2000), dtype=np.int64))
    pool = np.append(pool, [0, span - 1])
    keys = rng.choice(pool, size=n)
    # Build two series keyed by `keys`: smooth random walk (KEY_STEP) and wiping/undoing state (KEY_STATE)
    state_walk: dict[int, int] = {}
    state_st: dict[int, list[int]] = {}
    v_step = np.empty(n, dtype=np.int64)
    v_state = np.empty(n, dtype=np.int64)
    prev_step = 0
    for i in range(n):
        k = int(keys[i])
        cur = state_walk.get(k, prev_step)
        nv = cur + int(rng.integers(-5, 6))
        state_walk[k] = nv
        v_step[i] = nv
        prev_step = nv

        c, p_val = state_st.get(k, [0, 0])
        r = rng.random()
        if r < 0.45 and c != 0:
            ns = c  # same
        elif r < 0.65:
            ns = 0  # wipe
        elif r < 0.80 and p_val != 0:
            ns = p_val  # undo
        else:
            ns = int(rng.integers(1, 5000))
        if ns != c:
            p_val, c = c, ns
        state_st[k] = [c, p_val]
        v_state[i] = ns

    t = pa.table({
        "ts": pa.array(np.arange(n, dtype=np.int64), pa.timestamp("ns")),
        "k": pa.array(keys, pa.int64()),
        "v_step": pa.array(v_step, pa.int64()),
        "v_state": pa.array(v_state, pa.int64()),
    })
    raw = aura.write_bytes(t, block_size=6000)
    assert_tables_identical(aura.read(raw, as_arrow=True, threads=1), t)
    assert_tables_identical(aura.read(raw, as_arrow=True, threads=3), t)


def test_scan_worker_filter_skip_and_ownership(tmp_path):
    """Multi-threaded scan() evaluates text filters safely on workers, skips non-matching blocks,
    and yields owned batches that remain valid after the iterator advances or stops early."""
    n_blocks = 12
    per_blk = 400
    n = n_blocks * per_blk
    syms = np.array([f"SYM_{i // per_blk:02d}" for i in range(n)], dtype=object)
    t = pa.table({
        "ts": pa.array(np.arange(n, dtype=np.int64), pa.timestamp("ns")),
        "sym": pa.array(syms, pa.string()),
        "val": pa.array(np.arange(n, dtype=np.int64) * 3, pa.int64()),
        "opt": pa.array([None if i % 5 == 0 else i for i in range(n)], pa.int64()),
    })
    p = tmp_path / "scan_flt.aura"
    aura.write(p, t, block_size=per_blk)

    want = aura.read(p, where={"sym": ["SYM_02", "SYM_09"]}, as_arrow=True, threads=3)
    kept = list(aura.scan(p, where={"sym": ["SYM_02", "SYM_09"]}, as_arrow=True, threads=3))
    assert len(kept) == 2
    got = pa.Table.from_batches(kept)
    assert_tables_identical(got, want)

    # Also verify early break on multi-threaded scan leaves no leak or hang
    it = aura.scan(p, as_arrow=True, threads=3)
    first = next(it)
    it.close()
    assert first.num_rows == per_blk
    assert first["val"].to_pylist()[:5] == [0, 3, 6, 9, 12]


def test_raw_nullable_column_keeps_the_forward_filled_value_under_a_null():
    """docs/SPEC.md 4.4: under a null the stored value is the last non-null value earlier in the block (0 when
    there is none). The RAW decode left the lane's 0 there when no later column read the column."""
    rng = np.random.default_rng(3)
    n, block = 3000, 1024
    vals = rng.integers(1, 1000, n)
    mask = rng.random(n) < 0.4
    t = pa.table({"x": pa.array(vals, mask=mask, type=pa.int64())})
    plan = (f"aura-plan version=11 block_rows={block} profile=default time=-\n"
            "x: int64 kind=int64 pred=raw flags=nullable pos=0\n")
    raw = aura.write_bytes(t, plan=plan)
    assert "x: int64 kind=int64 pred=raw flags=nullable" in aura.plan(raw)
    want = np.zeros(n, np.int64)
    for s in range(0, n, block):
        last = 0
        for k in range(s, min(n, s + block)):
            if mask[k]:
                want[k] = last
            else:
                last = want[k] = vals[k]
    for threads in (1, 3):
        got = aura.read(raw, threads=threads)["x"]
        assert np.ma.getmaskarray(got).tolist() == mask.tolist()
        assert np.ma.getdata(got).tolist() == want.tolist()
    got = np.ma.concatenate([b["x"] for b in aura.scan(raw, threads=2)])
    assert np.ma.getdata(got).tolist() == want.tolist()


def test_bool_side_read_as_a_bitmap_says_so(tmp_path):
    """A bool side read as an Arrow bitmap has value_bytes 0, like every other bitmap (aura.h, AuraArrayOut);
    it said 1, one byte per row, of a buffer of (rows + 7) / 8 + 1 bytes."""
    n = 2000
    m = np.arange(n) // 20
    k = np.arange(n) % 20
    ask = k >= 10
    t = pa.table({
        "ts": pa.array(1_700_000_000_000_000_000 + m * 1000, pa.timestamp("ns")),
        "is_snapshot": pa.array(m % 10 == 0),
        "side": pa.array(ask),
        "price": pa.array(np.where(ask, 10_000 + (k - 10), 9_999 - k).astype(np.float64) / 100),
        "qty": pa.array((k + 1).astype(np.float64)),
    })
    p = tmp_path / "boolside.aura"
    with aura.BookWriter(p, ts="ts", side="side", side_values=(False, True), price="price", qty="qty",
                         snapshot="is_snapshot") as w:
        w.write(t)
    with aura._File(str(p), True) as f:
        for as_arrow, width in ((True, 0), (False, 1)):
            r = aura._core_read(f, None, None, None, flags=aura._flags(as_arrow, True))
            o = next(o for o in r.cols if o.name == b"side")
            assert o.values_type == o.type.type  # BOOL
            assert o.value_bytes == width
    assert aura.read(p, as_arrow=True)["side"].equals(t["side"])
