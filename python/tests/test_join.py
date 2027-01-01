"""Files joined block by block (aura.join, aura.append; docs/SPEC.md 3.12): every read of the joined file gives the
rows of the files one after the other, its blocks are the files' blocks byte for byte except where a text column's
merged dictionary renumbers a value."""

from __future__ import annotations

import os

import numpy as np
import pyarrow as pa
import pytest

import aura
from conftest import assert_tables_identical
from test_book_stream import ROLES, flat_book


def day(k: int, first: str, n: int = 40000) -> pa.Table:
    """A day of trades: a text side whose first value decides its dictionary's order, and a code column of numbers
    as text with a few words (a text form with exceptions, whose dictionary also depends on the order)"""
    rng = np.random.default_rng(k)
    side = np.where(rng.random(n) < 0.5, "buy", "sell").astype(object)
    side[0] = first
    code = [str(int(x)) for x in rng.integers(1000, 9000, n)]
    words = ["halt", "auction"] if first == "buy" else ["auction", "halt"]
    for j, w in zip((5, 9, 77), words + words):
        code[j] = w
    return pa.table({"ts": np.arange(n, dtype=np.int64) + k * 10**6, "px": np.round(100 + rng.random(n), 2),
                     "side": side.tolist(), "code": code})


def test_join_reads_as_the_files_one_after_the_other(tmp_path):
    days = [day(0, "buy"), day(1, "sell"), day(2, "buy")]
    first = str(tmp_path / "d0.aura")
    aura.write(first, days[0], block_size=8192)
    plan = aura.plan(first)
    assert "text=int" in plan  # the code column has a text form: its exceptions are mapped too
    paths = [first]
    for k in (1, 2):
        paths.append(str(tmp_path / f"d{k}.aura"))
        aura.write(paths[-1], days[k], block_size=8192, plan=plan)
    out = str(tmp_path / "month.aura")
    aura.join(out, paths)
    want = pa.concat_tables(days)
    assert_tables_identical(aura.read_table(out), want)
    assert_tables_identical(aura.read_table(aura.join(None, paths)), want)
    assert aura.read_table(out, start=10**6, end=10**6 + 9)["ts"].to_pylist() == list(range(10**6, 10**6 + 10))
    # a file whose dictionaries need no new numbers keeps its blocks: joining a file with itself is its blocks twice
    one = open(first, "rb").read()
    twice = aura.join(None, [first, first])
    assert one[528 + 1000:528 + 2000] in twice


def test_append_replaces_the_file_in_one_step(tmp_path):
    a, b = day(0, "buy"), day(1, "buy")
    pa_, pb = str(tmp_path / "a.aura"), str(tmp_path / "b.aura")
    aura.write(pa_, a, block_size=8192)
    aura.write(pb, b, block_size=8192, plan=aura.plan(pa_))
    aura.append(pa_, pb)
    assert_tables_identical(aura.read_table(pa_), pa.concat_tables([a, b]))
    assert not [f for f in os.listdir(tmp_path) if ".aura-tmp-" in f]


def test_join_books(tmp_path):
    t1, t2 = flat_book(3000, 1), flat_book(3000, 2)
    p1, p2 = str(tmp_path / "b1.aura"), str(tmp_path / "b2.aura")
    aura.write_book(p1, t1, **ROLES, block_size=512)
    aura.write(p2, t2, plan=aura.plan(p1))
    j = aura.join(None, [p1, p2])
    assert_tables_identical(aura.read_table(j), pa.concat_tables([t1, t2]))
    dj, d1, d2 = aura.read(j, depth=3), aura.read(p1, depth=3), aura.read(p2, depth=3)
    for k in ("bid_px", "bid_qty", "ask_px", "ask_qty"):
        assert np.array_equal(np.asarray(dj[k]), np.concatenate([np.asarray(d1[k]), np.asarray(d2[k])]), equal_nan=True)


def test_join_a_book_with_messages_without_levels(tmp_path):
    tab = flat_book(500, 3)
    cols = {c: tab[c].to_pylist() for c in tab.column_names}
    for c in ("side", "price", "qty", "orders"):
        cols[c].insert(7, None)
    cols["ts"].insert(7, cols["ts"][7])
    cols["is_snapshot"].insert(7, False)
    cols["seq"].insert(7, -1)
    empty = pa.table({c: pa.array(v, tab[c].type) for c, v in cols.items()})
    p1, p2 = str(tmp_path / "plain.aura"), str(tmp_path / "empty.aura")
    aura.write_book(p1, tab, **ROLES)
    aura.write_book(p2, empty, **ROLES)
    assert open(p1, "rb").read()[4] == 11 and open(p2, "rb").read()[4] == 12
    j = aura.join(None, [p1, p2])
    assert j[4] == 12
    assert_tables_identical(aura.read_table(j), pa.concat_tables([tab, empty]))


def _book_with_text(n_msgs: int, seed: int, *, feeds: tuple[str, ...], tags: tuple[str | None, ...],
                    ts0: int = 0, snap_every: int = 200, gap_at: set[int] | None = None,
                    oc_all_null: bool = False, px_scale: int = 1, code_words: bool = False) -> pa.Table:
    rng = np.random.default_rng(seed)
    ts, side, px, qty, snap, gap, seq, feed, kind, code, oc, tag = [], [], [], [], [], [], [], [], [], [], [], []
    gap_set = gap_at or set()
    step = 0.1 if px_scale == 1 else 0.05
    for m in range(n_msgs):
        is_snap = (m % snap_every == 0)
        is_gap = (m in gap_set)
        f = feeds[0] if m == 0 else feeds[int(rng.integers(0, len(feeds)))]
        k = "snap" if is_snap else "delta"
        c = f"word_{m % 3}" if (code_words and m % 7 == 0) else str(1000 + m)
        levels = [(0, round(100.0 - j * step, px_scale), int(rng.integers(1, 20))) for j in range(4)] + \
                 [(1, round(101.0 + j * step, px_scale), int(rng.integers(1, 20))) for j in range(4)] if is_snap else \
                 [(0, round(100.0 - int(rng.integers(0, 6)) * step, px_scale), int(rng.integers(0, 20))),
                  (1, round(101.0 + int(rng.integers(0, 6)) * step, px_scale), int(rng.integers(0, 20)))]
        for idx, (s, p, q) in enumerate(levels):
            ts.append(ts0 + m * 10)
            side.append(s)
            px.append(p)
            qty.append(q)
            snap.append(is_snap)
            gap.append(is_gap)
            seq.append(ts0 + m)
            feed.append(f)
            kind.append(k)
            code.append(c)
            oc.append(None if (oc_all_null or (m + idx) % 3 == 0) else int(idx + 1))
            tag.append(tags[(m + idx) % len(tags)])
    return pa.table({
        "ts": pa.array(ts, pa.int64()),
        "side": pa.array(side, pa.int8()),
        "price": pa.array(px, pa.float64()),
        "qty": pa.array(qty, pa.int64()),
        "is_snapshot": pa.array(snap, pa.bool_()),
        "gap": pa.array(gap, pa.bool_()),
        "seq": pa.array(seq, pa.int64()),
        "feed": pa.array(feed, pa.string()),
        "kind": pa.array(kind, pa.string()),
        "code": pa.array(code, pa.string()),
        "order_count": pa.array(oc, pa.int64()),
        "tag": pa.array(tag, pa.string()),
    })


def test_join_books_with_different_text_dictionaries_and_separate_plans(tmp_path):
    """Daily book files written separately (no shared plan, different text dictionary orderings,
    different nullability, different text_form, different decimal scale, gaps, multi-block resting
    books) join cleanly and read back bit-exact to writing the whole input at once."""
    roles = dict(ts="ts", side="side", price="price", qty="qty", snapshot="is_snapshot",
                 gap="gap", side_values=(0, 1),
                 message_columns=["seq", "feed", "kind", "code"],
                 level_columns=["order_count", "tag"])
    t1 = _book_with_text(300, 1, feeds=("direct", "depth"), tags=(None, "a", "b"),
                         ts0=0, snap_every=150, gap_at={75}, oc_all_null=True, px_scale=1, code_words=False)
    t2 = _book_with_text(300, 2, feeds=("depth", "direct", "rpi"), tags=("c", "a", None),
                         ts0=10_000, snap_every=150, gap_at={50}, oc_all_null=False, px_scale=2, code_words=True)
    t3 = _book_with_text(200, 3, feeds=("direct", "depth"), tags=("b", "a", None),
                         ts0=20_000, snap_every=200, gap_at=set(), oc_all_null=False, px_scale=2, code_words=True)
    p1, p2, p3 = (str(tmp_path / f"day{k}.aura") for k in (1, 2, 3))
    aura.write_book(p1, t1, **roles, block_size=32)
    aura.write_book(p2, t2, **roles, block_size=48)
    aura.write_book(p3, t3, **roles, block_size=32)

    joined = aura.join(None, [p1, p2, p3])
    whole_tab = pa.concat_tables([t1, t2, t3])
    whole = aura.write_book(None, whole_tab, **roles, block_size=32)

    # Bit-exact content compared to writing the whole input at once
    assert_tables_identical(aura.read_table(joined), whole_tab)
    assert_tables_identical(aura.read_table(joined), aura.read_table(whole))

    # Multi-block resting book state & gap unknown flags match both file-by-file and whole write
    dj = aura.read(joined, depth=4)
    dw = aura.read(whole, depth=4)
    d_parts = [aura.read(p, depth=4) for p in (p1, p2, p3)]
    for col in ("ts", "bid_px", "bid_qty", "ask_px", "ask_qty", "book_unknown"):
        got = np.asarray(dj[col])
        assert np.array_equal(got, np.asarray(dw[col]), equal_nan=True), col
        assert np.array_equal(got, np.concatenate([np.asarray(d[col]) for d in d_parts]), equal_nan=True), col

    # Replay arrays match block by block
    rep = aura.read(joined, replay=True)
    assert rep["unknown"].tolist() == np.asarray(dw["book_unknown"]).astype(np.uint8).tolist()

    # Appending day 2 onto day 1 in place works identically
    p1_copy = str(tmp_path / "day1_append.aura")
    aura.write_book(p1_copy, t1, **roles, block_size=32)
    aura.append(p1_copy, p2)
    assert_tables_identical(aura.read_table(p1_copy), pa.concat_tables([t1, t2]))


def test_join_books_shared_plan_with_differing_text_dictionaries(tmp_path):
    """Even with a shared saved plan, files whose text columns see values in different orders join
    cleanly while files whose dictionaries are prefixes keep their blocks byte-for-byte."""
    roles = dict(ts="ts", side="side", price="price", qty="qty", snapshot="is_snapshot",
                 gap="gap", side_values=(0, 1),
                 message_columns=["seq", "feed", "kind", "code"],
                 level_columns=["order_count", "tag"])
    t1 = _book_with_text(250, 11, feeds=("direct", "depth"), tags=("x", "y"), ts0=0, px_scale=2, code_words=True)
    t2 = _book_with_text(250, 12, feeds=("depth", "direct", "rpi"), tags=("z", "x"), ts0=5_000, px_scale=2, code_words=True)
    p1, p2 = str(tmp_path / "s1.aura"), str(tmp_path / "s2.aura")
    aura.write_book(p1, t1, **roles, block_size=64)
    aura.write(p2, t2, plan=aura.plan(p1))
    j = aura.join(None, [p1, p2])
    assert_tables_identical(aura.read_table(j), pa.concat_tables([t1, t2]))
    # First file's blocks had identity dictionary maps and matching schema: copied byte-for-byte
    raw1 = open(p1, "rb").read()
    assert raw1[528 + 200:528 + 600] in j


def test_join_unjoinable_errors_are_exact(tmp_path):
    """Verify exact refusal messages for every un-joinable shape mismatch."""
    roles = dict(ts="ts", side="side", price="price", qty="qty", snapshot="is_snapshot",
                 gap="gap", side_values=(0, 1),
                 message_columns=["seq", "feed", "kind", "code"],
                 level_columns=["order_count", "tag"])
    t1 = _book_with_text(20, 1, feeds=("direct", "depth"), tags=("a", "b"), px_scale=2)
    p1 = str(tmp_path / "base.aura")
    aura.write_book(p1, t1, **roles)

    # 1. Book vs plain table
    p_plain = str(tmp_path / "plain.aura")
    aura.write(p_plain, t1)
    with pytest.raises(aura.AuraError, match="order-book groups"):
        aura.join(None, [p1, p_plain])

    # 2. Different column type (int64 vs float64)
    t_type = t1.set_column(t1.schema.get_field_index("seq"), "seq", t1["seq"].cast(pa.float64()))
    p_type = str(tmp_path / "type.aura")
    aura.write_book(p_type, t_type, **roles)
    with pytest.raises(aura.AuraError, match="column 'seq' is float64"):
        aura.join(None, [p1, p_type])

    # 3. Different axis (message column vs level column)
    p_axis = str(tmp_path / "axis.aura")
    roles_axis = dict(roles, message_columns=["seq", "feed", "kind", "code", "order_count"], level_columns=["tag"])
    t_const_oc = _book_with_text(20, 1, feeds=("direct", "depth"), tags=("a", "b"), px_scale=2, oc_all_null=True)
    aura.write_book(p_axis, t_const_oc, **roles_axis)
    with pytest.raises(aura.AuraError, match="message column.*level column|level column.*message column"):
        aura.join(None, [p1, p_axis])

    # 4. Different side bid/ask values
    p_sv = str(tmp_path / "sv.aura")
    roles_sv = dict(roles, side_values=(1, 0))
    aura.write_book(p_sv, t1, **roles_sv)
    with pytest.raises(aura.AuraError, match="different bid/ask values"):
        aura.join(None, [p1, p_sv])

    # 5. Declared not-null mismatch
    p_nn = str(tmp_path / "nn.aura")
    t_nn = t1.cast(pa.schema([pa.field(f.name, f.type, nullable=(f.name != "seq")) for f in t1.schema]))
    aura.write_book(p_nn, t_nn, **roles)
    with pytest.raises(aura.AuraError, match="declared not null"):
        aura.join(None, [p1, p_nn])

    # 6. Attachments refused
    p_att = str(tmp_path / "att.aura")
    aura.write_book(p_att, t1, **roles, attachments={"note": b"hi"})
    with pytest.raises(ValueError, match="attachments"):
        aura.join(None, [p1, p_att])


def test_join_mixed_float_scales_text_forms_and_empty_book(tmp_path):
    """Test mixed non-book float64/float32 scales (with NaN and -0.0), reversed text_form/STR order,
    empty book + non-empty book, and wide snapshot books with text columns."""
    # 1. Mixed float64/float32 scales + mixed text_form (STR first, text=int second, and reverse)
    a = pa.table({
        "ts": pa.array([1, 2, 3, 4], pa.int64()),
        "f64": pa.array([1.1, 2.2, 3.3, 4.4], pa.float64()),
        "f32": pa.array([np.float32(1.5), np.float32(2.5), np.float32(3.5), np.float32(4.5)], pa.float32()),
        "txt": pa.array(["100", "200", "300", "400"], pa.string()),
    })
    b = pa.table({
        "ts": pa.array([5, 6, 7, 8], pa.int64()),
        "f64": pa.array([5.1234, -0.0, float("nan"), 8.5678], pa.float64()),
        "f32": pa.array([np.float32(5.125), np.float32(-0.0), np.float32("nan"), np.float32(8.75)], pa.float32()),
        "txt": pa.array(["alpha", "beta", "gamma", "delta"], pa.string()),
    })
    pa_path, pb_path = str(tmp_path / "mf_a.aura"), str(tmp_path / "mf_b.aura")
    aura.write(pa_path, a)
    aura.write(pb_path, b)
    # text=int first, STR second
    j_ab = aura.join(None, [pa_path, pb_path])
    assert_tables_identical(aura.read_table(j_ab), pa.concat_tables([a, b]))
    # STR first, text=int second
    j_ba = aura.join(None, [pb_path, pa_path])
    assert_tables_identical(aura.read_table(j_ba), pa.concat_tables([b, a]))

    # 2. Empty book joined with non-empty book (and reverse)
    roles = dict(ts="ts", side="side", price="price", qty="qty", snapshot="is_snapshot",
                 gap="gap", side_values=(0, 1),
                 message_columns=["seq", "feed", "kind", "code"],
                 level_columns=["order_count", "tag"])
    t_nonempty = _book_with_text(40, 7, feeds=("depth", "direct"), tags=("t1", None), px_scale=2, code_words=True)
    t_empty = t_nonempty.slice(0, 0)
    pe, pne = str(tmp_path / "empty_b.aura"), str(tmp_path / "nonempty_b.aura")
    aura.write_book(pe, t_empty, **roles)
    aura.write_book(pne, t_nonempty, **roles)
    assert_tables_identical(aura.read_table(aura.join(None, [pe, pne])), t_nonempty)
    assert_tables_identical(aura.read_table(aura.join(None, [pne, pe])), t_nonempty)

    # 3. Wide snapshot books (fold=True) with text message column and differing missing-level markers
    w1 = pa.table({
        "ts": pa.array([1, 2, 3], pa.int64()),
        "feed": pa.array(["f1", "f2", "f1"], pa.string()),
        "bid_0_price": pa.array([100.0, 100.0, 100.5], pa.float64()),
        "bid_0_qty": pa.array([1.0, 2.0, 3.0], pa.float64()),
        "bid_1_price": pa.array([99.0, 99.0, 99.5], pa.float64()),
        "bid_1_qty": pa.array([4.0, 5.0, 6.0], pa.float64()),
        "ask_0_price": pa.array([101.0, 101.0, 101.5], pa.float64()),
        "ask_0_qty": pa.array([1.0, 2.0, 3.0], pa.float64()),
        "ask_1_price": pa.array([102.0, 102.0, 102.5], pa.float64()),
        "ask_1_qty": pa.array([4.0, 5.0, 6.0], pa.float64()),
    })
    w2 = pa.table({
        "ts": pa.array([4, 5, 6], pa.int64()),
        "feed": pa.array(["f2", "f3", "f1"], pa.string()),
        "bid_0_price": pa.array([100.0, 100.0, 100.5], pa.float64()),
        "bid_0_qty": pa.array([1.0, 2.0, 3.0], pa.float64()),
        "bid_1_price": pa.array([None, 99.0, 99.5], pa.float64()),
        "bid_1_qty": pa.array([None, 5.0, 6.0], pa.float64()),
        "ask_0_price": pa.array([101.0, 101.0, 101.5], pa.float64()),
        "ask_0_qty": pa.array([1.0, 2.0, 3.0], pa.float64()),
        "ask_1_price": pa.array([102.0, None, 102.5], pa.float64()),
        "ask_1_qty": pa.array([4.0, None, 6.0], pa.float64()),
    })
    pw1, pw2 = str(tmp_path / "w1.aura"), str(tmp_path / "w2.aura")
    aura.write(pw1, w1, fold=True)
    aura.write(pw2, w2, fold=True)
    jw = aura.join(None, [pw1, pw2])
    assert_tables_identical(aura.read_table(jw), pa.concat_tables([w1, w2]))


def test_join_refuses_files_coded_differently_or_damaged(tmp_path):
    p1, p2, p3 = (str(tmp_path / f"{n}.aura") for n in ("a", "b", "c"))
    aura.write(p1, day(0, "buy"), block_size=8192)
    aura.write(p2, pa.table({"x": [1, 2, 3]}))
    with pytest.raises(aura.AuraError, match="coded differently"):
        aura.join(None, [p1, p2])
    aura.write(p3, day(1, "buy"), block_size=8192, plan=aura.plan(p1), metadata={"k": "v"})
    with pytest.raises(ValueError, match="metadata differ"):
        aura.join(None, [p1, p3])
    raw = bytearray(open(p1, "rb").read())
    raw[600] ^= 0xFF  # a byte of the first block
    bad = str(tmp_path / "bad.aura")
    open(bad, "wb").write(bytes(raw))
    with pytest.raises(aura.AuraError, match="damaged") as e:
        aura.join(None, [p1, bad])
    assert str(e.value).count("cannot join") == 1  # the reason is quoted once, not the prefix again


def test_a_long_path_keeps_the_reason(tmp_path):
    # the message quotes the open's own error: with a long path the reason still ends it
    d = tmp_path / ("d" * 120) / ("e" * 120)
    d.mkdir(parents=True)
    p1, bad = str(d / "a.aura"), str(d / "bad.aura")
    aura.write(p1, day(0, "buy"), block_size=8192)
    raw = bytearray(open(p1, "rb").read())
    raw[600] ^= 0xFF
    open(bad, "wb").write(bytes(raw))
    with pytest.raises(aura.AuraError) as e:
        aura.join(None, [p1, bad])
    assert str(e.value).count("cannot join") == 1 and str(e.value).endswith("damaged"), str(e.value)


def test_join_key_stats_only_mismatch_copies_blocks_verbatim(tmp_path):
    """Files differing ONLY in AURA_COL_KEY_STATS decode only the missing key column(s) and copy block bytes verbatim."""
    rng = np.random.default_rng(42)
    n = 40_000
    syms = ["BTC", "ETH", "SOL", "DOGE"]
    t0 = pa.table({
        "ts": np.arange(n, dtype=np.int64),
        "sym": pa.array([syms[i % 4] for i in range(n)]),
        "px": np.round(100.0 + rng.random(n), 2),
        "qty": rng.integers(1, 500, size=n, dtype=np.int64),
    })
    t1 = pa.table({
        "ts": np.arange(n, 2 * n, dtype=np.int64),
        "sym": pa.array([syms[i % 4] for i in range(n)]),
        "px": np.round(100.0 + rng.random(n), 2),
        "qty": rng.integers(1, 500, size=n, dtype=np.int64),
    })
    import capi
    p_ks2 = str(tmp_path / "with_ks2.aura")
    p_plain = str(tmp_path / "plain.aura")
    aura.write(p_ks2, t0, block_size=8192, key=["sym"])
    plain_plan = aura.plan(p_ks2).replace("version=13", "version=11").replace(",key_stats", "").replace("flags=key_stats ", "")
    aura.write(p_plain, t1, plan=plain_plan)
    assert aura.info(p_ks2).get("key_columns") == ["sym"]
    assert aura.info(p_plain).get("key_columns", []) == []

    for order, tabs in (([p_ks2, p_plain], [t0, t1]), ([p_plain, p_ks2], [t1, t0])):
        out_p = str(tmp_path / f"joined_{len(order)}_{os.path.basename(order[0])}")
        aura.join(out_p, order)
        want = pa.concat_tables(tabs)
        assert_tables_identical(aura.read_table(out_p), want)
        assert_tables_identical(aura.read_table(aura.join(None, order)), want)
        # Format 1.2 key_stats pruning works across all blocks of the joined file
        sub = aura.read_table(out_p, where={"sym": "SOL"})
        want_sub = want.filter(pa.compute.equal(want["sym"], "SOL"))
        assert_tables_identical(sub, want_sub)

    # Raw block bytes from the non-key_stats file are copied verbatim into the joined output
    raw_plain = open(p_plain, "rb").read()
    fp = capi.File(raw_plain)
    assert fp.rc == 0
    bi0 = capi.L.aura_file_block_info(fp.f, 0).contents
    blk0_bytes = raw_plain[bi0.offset:bi0.offset + bi0.len]
    fp.close()
    j_bytes = aura.join(None, [p_ks2, p_plain])
    assert blk0_bytes in j_bytes


def test_join_many_files_over_mmap_cap_and_parallel_recode(tmp_path):
    """Joining >32 files exercises lazy Pass-2 reopen (bounded mmaps & O(D) dict RAM) and parallel recode waves."""
    rng = np.random.default_rng(77)
    n_files = 38  # > JOIN_MMAP_CAP (32)
    n_rows = 2048
    vocab = [f"v{i}" for i in range(16)]
    paths = []
    tabs = []
    base_plan = None
    for k in range(n_files):
        # Alternate dictionary order on odd files to exercise parallel multi-block recode too
        order = vocab if k % 2 == 0 else list(reversed(vocab))
        sym = order + [order[int(x)] for x in rng.integers(0, len(order), size=n_rows - len(order))]
        tbl = pa.table({
            "ts": np.arange(n_rows, dtype=np.int64) + k * 100_000,
            "sym": pa.array(sym, type=pa.string()),
            "px": np.round(50.0 + rng.random(n_rows), 2),
        })
        p = str(tmp_path / f"f{k:02d}.aura")
        if k == 0:
            aura.write(p, tbl, block_size=512, key=["sym"])
            base_plan = aura.plan(p)
        else:
            aura.write(p, tbl, block_size=512, plan=base_plan)
        paths.append(p)
        tabs.append(tbl)

    out_p = str(tmp_path / "joined38.aura")
    aura.join(out_p, paths)
    want = pa.concat_tables(tabs)
    assert_tables_identical(aura.read_table(out_p), want)
    assert_tables_identical(aura.read_table(aura.join(None, paths)), want)
    sub = aura.read_table(out_p, where={"sym": "v7"})
    assert_tables_identical(sub, want.filter(pa.compute.equal(want["sym"], "v7")))


def test_join_identical_dict_fast_path_rejects_corrupt_dict(tmp_path):
    """Identical raw dict fast path matches exact bytes and still rejects a corrupted dict record."""
    import struct, zlib
    n = 1024
    vocab = [f"acct-venue{i % 7}-strat{i % 5}-{i:x}-{(i * 2654435761) & 0xFFFF:x}" for i in range(n)]
    t0 = pa.table({"ts": np.arange(n, dtype=np.int64), "s": pa.array(vocab, type=pa.string())})
    t1 = pa.table({"ts": np.arange(n, 2 * n, dtype=np.int64), "s": pa.array(vocab, type=pa.string())})
    p0, p1 = str(tmp_path / "d0.aura"), str(tmp_path / "d1.aura")
    aura.write(p0, t0, block_size=512)
    aura.write(p1, t1, block_size=512, plan=aura.plan(p0))
    assert aura.info(p0)["columns"][1]["storage"] == "str"

    # Happy path: identical raw dictionaries join cleanly
    assert_tables_identical(aura.read_table(aura.join(None, [p0, p1])), pa.concat_tables([t0, t1]))

    # Corrupt 1 byte inside p1's dictionary section and recompute the footer CRC so open() passes
    # and the dictionary record validation inside aura_join must catch the corruption.
    raw = bytearray(open(p1, "rb").read())
    idx_off, dict_off, _nblk, _fcrc, _alen, magic = struct.unpack_from("<QQIII4s", raw, len(raw) - 32)
    assert magic == b"AIX1" and dict_off + 16 < idx_off
    raw[dict_off + 12] ^= 0x01
    foot_end = len(raw) - 32
    new_fcrc = zlib.crc32(raw[dict_off:foot_end]) & 0xFFFFFFFF
    struct.pack_into("<I", raw, len(raw) - 12, new_fcrc)
    bad = str(tmp_path / "d1_bad_dict.aura")
    open(bad, "wb").write(bytes(raw))
    with pytest.raises(aura.AuraError, match="dictionary.*damaged"):
        aura.join(None, [p0, bad])
