"""Output buffers of reads: where they come from, and that every result owns its memory."""

from __future__ import annotations

import gc

import numpy as np
import pyarrow as pa
import pytest

import aura
import capi


def _table(n: int) -> pa.Table:
    rng = np.random.default_rng(7)
    ts = np.cumsum(rng.integers(1, 1000, n)).astype(np.int64)
    price = np.round(100 + np.cumsum(rng.normal(0, 0.01, n)), 2)
    qty = rng.integers(1, 500, n).astype(np.float64) / 100
    side = np.where(rng.random(n) < 0.5, "buy", "sell")
    nullable = pa.array(rng.integers(0, 9, n), mask=rng.random(n) < 0.1)
    return pa.table({"ts": pa.array(ts, pa.timestamp("ns")), "price": price, "qty": qty, "side": side,
                     "n": nullable})


def test_outputs_are_the_cores_buffers_without_a_copy(tmp_path):
    # the core's result owns the buffers; NumPy and Arrow arrays wrap them (same address) and keep it alive
    p = tmp_path / "t.aura"
    t = _table(200_000)
    aura.write(p, t)
    with aura._File(p, True) as f:
        r = aura._core_read(f, ["ts", "price", "side"], None, None, flags=aura._flags(True, True))
        cols = {o.name.decode(): o for o in r.cols}
        px = aura._to_arrow(r, cols["price"], "double", None)
        assert px.buffers()[1].address == cols["price"].values
        side = aura._to_arrow(r, cols["side"], "string", None)
        assert side.buffers()[1].address == cols["side"].offsets and side.buffers()[2].address == cols["side"].values
        r2 = aura._core_read(f, ["price"], None, None, flags=aura._flags(False, True))
        arr = aura._to_numpy(r2, r2.cols[0], "double")
        assert arr.ctypes.data == r2.cols[0].values and arr.ctypes.data % 64 == 0
    del r, r2, cols
    gc.collect()
    np.testing.assert_array_equal(px.to_numpy(), t["price"].to_numpy())  # the arrays still own the result
    np.testing.assert_array_equal(arr, t["price"].to_numpy())


def test_results_are_writable_and_independent(tmp_path):
    p = tmp_path / "t.aura"
    t = _table(150_000)
    aura.write(p, t)
    a = aura.read(p, threads=2)
    b = aura.read(p, threads=1)
    for name in ("ts", "price", "qty"):
        assert a[name].flags.writeable and a[name].flags.c_contiguous, name
        assert a[name].ctypes.data % 8 == 0
    a["price"][:] = -1.0
    a["qty"].fill(0)
    assert not np.shares_memory(a["price"], b["price"])
    np.testing.assert_array_equal(b["price"], t["price"].to_numpy())
    del a
    gc.collect()
    c = aura.read(p, threads=1)  # may reuse a's memory: b must not change, c must be right
    np.testing.assert_array_equal(b["qty"], t["qty"].to_numpy())
    np.testing.assert_array_equal(c["price"], t["price"].to_numpy())
    np.testing.assert_array_equal(np.ma.getmaskarray(c["n"]), t["n"].is_null().to_numpy())
    assert aura.read(p, as_arrow=True).equals(t)


def test_depth_and_wide_reads(tmp_path):
    n = 4000
    rng = np.random.default_rng(3)
    cols = {"timestamp": pa.array(np.arange(n, dtype=np.int64) * 1000, pa.timestamp("us"))}
    for side, sign in (("bids", -1), ("asks", 1)):
        for k in range(5):
            cols[f"{side}[{k}].price"] = np.round(100 + sign * (0.01 * (k + 1)) + rng.integers(0, 3, n) * 0.01, 2)
            cols[f"{side}[{k}].amount"] = rng.integers(1, 100, n).astype(np.float64)
    t = pa.table(cols)
    p = tmp_path / "w.aura"
    aura.write(p, t)
    assert aura.read(p, as_arrow=True).equals(t)
    got = aura.read(p, threads=1)
    for name in t.column_names:
        np.testing.assert_array_equal(np.asarray(got[name]).view(np.int64), t[name].to_numpy().view(np.int64))


def _book_table(n_msgs: int, seed: int = 5) -> pa.Table:
    """A flat book with message columns of every output width (int64, float, bool, text, nulls)."""
    rng = np.random.default_rng(seed)
    nb, na = rng.integers(0, 4, n_msgs), rng.integers(0, 4, n_msgs)
    nb[0], na[0] = 3, 3
    rows = nb + na
    ts, seq, venue, flag, note, side, price, qty = [], [], [], [], [], [], [], []
    for m in range(n_msgs):
        for s_name, cnt, sign in (("bid", nb[m], -1), ("ask", na[m], 1)):
            for k in range(cnt):
                ts.append(1_700_000_000_000 + 10 * m)
                seq.append(m * 7 + 1)
                venue.append("XNAS" if m % 3 else "ARCX")
                flag.append(bool(m % 2))
                note.append(None if m % 5 == 0 else float(m % 11))
                side.append(s_name)
                price.append(round(100 + sign * (0.01 * (k + 1)) + 0.01 * (m % 7), 2))
                qty.append(float(1 + (m + k) % 9))
    assert len(ts) == int(rows.sum())
    return pa.table({"ts": pa.array(ts, pa.timestamp("ms")), "seq": pa.array(seq, pa.int64()),
                     "venue": venue, "flag": flag, "note": pa.array(note, pa.float64()), "side": side,
                     "price": price, "qty": qty})


def test_flat_book_reads_repeat_message_columns_in_the_core(tmp_path):
    t = _book_table(3000)
    p = tmp_path / "b.aura"
    aura.write_book(p, t, block_size=256, snapshot=False)  # 'flag' is no snapshot flag
    assert aura.read(p, as_arrow=True).equals(t)
    for threads in (1, 3):
        got = aura.read(p, threads=threads)
        for name in t.column_names:
            want = t[name].to_numpy(zero_copy_only=False)
            g = got[name]
            if isinstance(g, np.ma.MaskedArray):
                np.testing.assert_array_equal(np.ma.getmaskarray(g), t[name].is_null().to_numpy())
                g = g.filled(np.nan)
            if want.dtype == object:
                assert g.tolist() == want.tolist(), name
            else:
                np.testing.assert_array_equal(g, want, err_msg=name)
    # a time window, a projection and filters on the side: the repeated columns line up with their rows
    lo, hi = t["ts"][500].as_py(), t["ts"][4000].as_py()
    mask = (pa.compute.greater_equal(t["ts"], pa.scalar(lo, t["ts"].type)).to_numpy(zero_copy_only=False) &
            pa.compute.less_equal(t["ts"], pa.scalar(hi, t["ts"].type)).to_numpy(zero_copy_only=False))
    win = aura.read(p, start=lo, end=hi, as_arrow=True)
    assert win.equals(t.filter(mask))
    sub = aura.read(p, columns=["side", "venue", "ts"], where={"side": "ask"}, as_arrow=True)
    assert sub.equals(t.select(["side", "venue", "ts"]).filter(pa.compute.equal(t["side"], "ask")))


def test_book_views_of_the_core():
    # the table view of a book: its level rows with the message columns repeated and each row's group, the
    # same rows as the levels view; a window and a row selection keep whole rows
    t = _book_table(400, seed=9)
    buf = aura.write_book(None, t, block_size=64, snapshot=False)
    with aura._File(buf, True) as f:
        # the message columns of the caller's table (not the book's own hidden clear flag)
        msg = [nm for nm in f.names if f.sc.columns[f.names.index(nm)].axis == 0 and
               not f.sc.columns[f.names.index(nm)].role & aura.ROLE_HIDDEN]
        flags = aura._flags(False, True)
        flat = aura._core_read(f, msg + ["price"], None, None, view=aura.AURA_VIEW_TABLE, flags=flags)
        lev = aura._core_read(f, msg + ["price"], None, None, view=aura.AURA_VIEW_LEVELS, flags=flags)
        per = lev.counts(0) + lev.counts(1)
        assert flat.rows == int(per.sum()) == t.num_rows and lev.rows == len(per)
        a, b = aura._wrap(f, flat, False), aura._wrap(f, lev, False)
        for nm in msg:
            np.testing.assert_array_equal(np.ma.getdata(a[nm]), np.repeat(np.ma.getdata(b[nm]), per), err_msg=nm)
        np.testing.assert_array_equal(a["price"], b["price"])
        want = np.concatenate([np.repeat([0, 1], [x, y]) for x, y in zip(lev.counts(0), lev.counts(1))])
        np.testing.assert_array_equal(flat.groups(), want)
        # the core's filter in the table view: a message column and the side (a derived column, docs/SPEC.md 7.9)
        seqs = np.unique(np.ma.getdata(a["seq"]))[::3]
        keep = np.isin(np.ma.getdata(a["seq"]), seqs) & (want == 1)
        k: list = []
        preds = aura._predicates({"seq": seqs.tolist(), "side": "ask"}, k)
        sel = aura._core_read(f, ["seq", "price"], None, None, view=aura.AURA_VIEW_TABLE, flags=flags, where=preds)
        c = aura._wrap(f, sel, False)
        assert keep.any() and not keep.all()
        np.testing.assert_array_equal(c["price"], a["price"][keep])
        np.testing.assert_array_equal(c["seq"], a["seq"][keep])
        np.testing.assert_array_equal(sel.groups(), want[keep])
        with pytest.raises(KeyError, match="side"):  # the levels view has no side column
            aura._core_read(f, ["seq"], None, None, view=aura.AURA_VIEW_LEVELS, where=preds)
    with aura._File(aura.write_bytes(_table(1000)), True) as g:
        with pytest.raises(aura.AuraError, match="levels view"):
            aura._core_read(g, ["ts"], None, None, view=aura.AURA_VIEW_LEVELS)
        with pytest.raises(aura.AuraError, match="order-book"):
            aura._core_read(g, None, None, None, view=aura.AURA_VIEW_DEPTH, depth=1)


def test_text_builders_in_chunks_and_threads():
    # the text of a column is built in chunks of 65,536 rows on the decoder pool, dictionary entries of
    # up to 16 bytes with one fixed-size store: every thread count and chunk boundary gives the same bytes
    import capi
    rng = np.random.default_rng(11)
    short = [b"", b"a", b"bid", b"ask", b"\x00\xff", "€uro".encode(), b"x" * 15, b"y" * 16]
    long_ = short + [b"z" * 17, b"w" * 40]
    files = {k: capi.text_file(w, binary=True) for k, w in
             (("short", short), ("long", long_), ("many", [b"q%d" % k for k in range(70_000)]))}
    try:
        for n in (1, 65_535, 65_536, 65_537, 3 * 65_536 + 7):
            for key, f in files.items():
                words = short if key == "short" else long_ if key == "long" else [b"q%d" % k for k in range(70_000)]
                assert f.sc.columns[0].text_form == 0 and capi.L.aura_file_str_count(f.ptr, 0) == len(words)
                ids = rng.integers(0, len(words), n).astype(np.int32)
                nb = (rng.random(n) < 0.2).astype(np.uint8)
                for nulls in (None, nb):
                    want = [None if (nulls is not None and nulls[k]) else words[i] for k, i in enumerate(ids)]
                    for threads in (1, 3, 0):
                        assert capi.form_text(f, ids, nulls=nulls, threads=threads) == want, (n, len(words), threads)
                bad = ids.copy()
                bad[-1] = len(words)
                for threads in (1, 3):
                    assert capi.form_text(f, bad, threads=threads) == -4  # AURA_ERR_CORRUPT
            v = rng.integers(-2**63, 2**63 - 1, n, dtype=np.int64)
            v[:: 7] = rng.integers(-99, 99, len(v[:: 7]))
            for threads in (1, 3):
                assert capi.int_text(v, threads) == [str(int(x)) for x in v]
        assert capi.form_text(files["short"], np.zeros(0, np.int32), threads=3) == []
    finally:
        for f in files.values():
            f.close()


def test_integer_text_at_every_digit_count():
    # 10^k - 1, 10^k and 10^k + 1 of both signs: where the digit count changes, and the 8-digit groups
    from aura import _core as C
    v = [0, 2**63 - 1, -2**63]
    for k in range(20):
        for x in (10**k - 1, 10**k, 10**k + 1):
            v += [x, -x]
    v = np.array([x for x in v if -2**63 <= x < 2**63], np.int64)
    for threads in (1, 3):
        assert capi.int_text(v, threads) == [str(int(x)) for x in v]


def test_scan_blocks_share_one_dictionary_and_own_their_rows(tmp_path):
    # a scan builds a text column's strings once per file, and each block's arrays are its own
    rng = np.random.default_rng(2)
    n = 5000
    words = np.array(["XNAS", "ARCX", "", "€uro", None], dtype=object)
    t = pa.table({"ts": np.arange(n, dtype=np.int64), "venue": pa.array(words[rng.integers(0, 5, n)].tolist()),
                  "px": rng.integers(0, 100, n).astype(np.float64)})
    p = tmp_path / "s.aura"
    aura.write(p, t, block_size=512)
    blocks = list(aura.scan(p))
    assert len(blocks) == 10
    got = np.concatenate([np.ma.getdata(b["venue"]) for b in blocks])
    want = t["venue"].to_numpy(zero_copy_only=False)
    assert got.tolist() == want.tolist()
    blocks[0]["px"][:] = -1  # writable and not shared with the next block
    assert blocks[1]["px"].min() >= 0
    assert pa.Table.from_batches(list(aura.scan(p, as_arrow=True))).equals(t)


def test_flat_books_with_long_messages_repeat_their_message_columns(tmp_path):
    # messages of many levels (snapshots) take the core's run-repeat path for the message columns, short ones the
    # gather by row index: both give the source table, also with nulls in a message column and a time window
    rng = np.random.default_rng(4)
    rows = []
    for m in range(300):
        note = None if m % 7 == 0 else float(m)
        for s_name, sign in (("bid", -1), ("ask", 1)):
            for k in range(12 + m % 5):
                rows.append((1_700_000_000_000 + m, m * 3, note, m % 2 == 0, s_name,
                             round(100 + sign * 0.01 * (k + 1), 2), float(rng.integers(1, 9))))
    ts, seq, note, flag, side, price, qty = map(list, zip(*rows))
    t = pa.table({"ts": pa.array(ts, pa.timestamp("ms")), "seq": pa.array(seq, pa.int64()),
                  "note": pa.array(note, pa.float64()), "flag": flag, "side": side, "price": price, "qty": qty})
    raw = aura.write_book(None, t, block_size=64, snapshot=False)  # "flag" is no snapshot flag
    assert aura.read(raw, as_arrow=True).equals(t)
    lo, hi = 1_700_000_000_050, 1_700_000_000_120
    tv = np.array(ts, np.int64)
    want = t.filter(pa.array((tv >= lo) & (tv <= hi)))
    assert aura.read(raw, start=lo, end=hi, as_arrow=True).equals(want)
    got = aura.read(raw, start=lo, end=hi)
    np.testing.assert_array_equal(np.ma.getmaskarray(got["note"]), want["note"].is_null().to_numpy())
    np.testing.assert_array_equal(got["seq"], want["seq"].to_numpy())
