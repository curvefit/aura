"""Output buffers of reads: where they come from, and that every result owns its memory."""

from __future__ import annotations

import gc

import numpy as np
import pyarrow as pa

import aura


def _table(n: int) -> pa.Table:
    rng = np.random.default_rng(7)
    ts = np.cumsum(rng.integers(1, 1000, n)).astype(np.int64)
    price = np.round(100 + np.cumsum(rng.normal(0, 0.01, n)), 2)
    qty = rng.integers(1, 500, n).astype(np.float64) / 100
    side = np.where(rng.random(n) < 0.5, "buy", "sell")
    nullable = pa.array(rng.integers(0, 9, n), mask=rng.random(n) < 0.1)
    return pa.table({"ts": pa.array(ts, pa.timestamp("ns")), "price": price, "qty": qty, "side": side,
                     "n": nullable})


def test_large_outputs_come_from_the_arrow_pool(tmp_path):
    # big decode outputs are pyarrow pool buffers (the pool keeps freed memory for the next read, so the
    # kernel does not fault in and zero fresh pages every time); the arrays own them and release them
    p = tmp_path / "t.aura"
    aura.write(p, _table(200_000))
    gc.collect()
    before = pa.total_allocated_bytes()
    got = aura.read(p, columns=["price", "qty"], threads=1)
    held = pa.total_allocated_bytes() - before
    assert held >= 2 * 8 * 200_000
    owner = got["price"]
    while isinstance(owner, np.ndarray) and owner.base is not None:
        owner = owner.base
    assert isinstance(owner, pa.Buffer)
    del got
    gc.collect()
    assert pa.total_allocated_bytes() - before < held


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


def test_depth_and_wide_reads_with_pool_buffers(tmp_path):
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
    aura.write_book(p, t, block_size=256)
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


def test_read_flat_c_api():
    from ctypes import POINTER, byref, c_int64, c_uint8
    from aura import _core as C
    lib = C.load_lib()
    t = _book_table(400, seed=9)
    buf = aura.write_book(None, t, block_size=64)
    f = aura._File(buf, True)
    try:
        names = f.names
        np_, nc = int(lib.aura_file_parent_rows(f.ptr)), int(lib.aura_file_child_rows(f.ptr))
        nb_ = int(lib.aura_file_num_blocks(f.ptr))
        par = [i for i in range(f.ncolumns) if f.sc.columns[i].axis == 0]
        outs, bufs, nulls, _ = aura._alloc_column_outs(f, par, np_, 0, True)
        flat, fbufs, fnulls, _ = aura._alloc_column_outs(f, par, nc, nc, True)
        gcs = [np.zeros(np_, np.int64) for _ in range(2)]
        gp = (POINTER(c_int64) * 2)(*[g.ctypes.data_as(POINTER(c_int64)) for g in gcs])
        grp = np.full(nc, 7, np.uint8)
        mask = C.AuraMaskC.of(par)
        assert lib.aura_file_read_flat(f.ptr, 0, nb_, byref(mask), outs, flat, grp.ctypes.data_as(POINTER(c_uint8)),
                                       gp, 3, 1) == 0
        per = gcs[0] + gcs[1]
        for i in par:
            np.testing.assert_array_equal(fbufs[i], np.repeat(bufs[i], per, axis=0), err_msg=names[i])
            if i in nulls:
                np.testing.assert_array_equal(fnulls[i], np.repeat(nulls[i], per), err_msg=names[i])
        want_grp = np.concatenate([np.repeat([0, 1], [a, b]) for a, b in zip(gcs[0], gcs[1])])
        np.testing.assert_array_equal(grp, want_grp)
        # bad arguments: a level column, a flat copy of another width, missing group counts, a plain file
        lvl = next(i for i in range(f.ncolumns) if f.sc.columns[i].axis == 1)
        bad = (C.AuraColOutC * C.AURA_MAX_COLUMNS)()
        bad[lvl].data = fbufs[par[0]].ctypes.data
        assert lib.aura_file_read_flat(f.ptr, 0, nb_, byref(C.AuraMaskC.of(par + [lvl])), outs, bad, None, gp,
                                       1, 1) == -1  # AURA_ERR_ARGS
        ts = names.index("ts")
        bad = (C.AuraColOutC * C.AURA_MAX_COLUMNS)()
        bad[ts].data = fbufs[ts].ctypes.data
        bad[ts].out_is_f64 = 1 - outs[ts].out_is_f64
        assert lib.aura_file_read_flat(f.ptr, 0, nb_, byref(mask), outs, bad, None, gp, 1, 1) == -1
        gp_missing = (POINTER(c_int64) * 2)(gcs[0].ctypes.data_as(POINTER(c_int64)), None)
        assert lib.aura_file_read_flat(f.ptr, 0, nb_, byref(mask), outs, None, None, gp_missing, 1, 1) == -1
    finally:
        f.close()
    g = aura._File(aura.write_bytes(_table(1000)), True)
    try:
        o = (C.AuraColOutC * C.AURA_MAX_COLUMNS)()
        assert lib.aura_file_read_flat(g.ptr, 0, 1, byref(C.AuraMaskC.of([0])), o, None, None, None, 1, 1) == -1
    finally:
        g.close()


def test_text_builders_in_chunks_and_threads():
    # the text of a column is built in chunks of 65,536 rows on the decoder pool, dictionary entries of
    # up to 16 bytes with one fixed-size store: every thread count and chunk boundary gives the same bytes
    from aura import _core as C
    lib = C.load_lib()
    rng = np.random.default_rng(11)
    short = [b"", b"a", b"bid", b"ask", b"\x00\xff", "€uro".encode(), b"x" * 15, b"y" * 16]
    long_ = short + [b"z" * 17, b"w" * 40]
    for n in (1, 65_535, 65_536, 65_537, 3 * 65_536 + 7):
        for words in (short, long_, [b"q%d" % k for k in range(70_000)]):
            offs = np.concatenate([[0], np.cumsum([len(w) for w in words])]).astype(np.int64)
            data = np.frombuffer(b"".join(words) or b"\0", np.uint8)
            ids = rng.integers(0, len(words), n).astype(np.int32)
            nb = (rng.random(n) < 0.2).astype(np.uint8)
            for nulls in (None, nb):
                valid = None if nulls is None else pa.py_buffer(np.packbits(nulls == 0, bitorder="little"))
                want = [None if (nulls is not None and nulls[k]) else words[i] for k, i in enumerate(ids)]
                for threads in (1, 3, 0):
                    got = aura._dict_text(lib, offs, data, ids, nulls, valid, True, threads)
                    assert got.to_pylist() == want, (n, len(words), threads)
            bad = ids.copy()
            bad[-1] = len(words)
            for threads in (1, 3):
                assert lib.aura_dict_text_mt(offs.ctypes.data, data.ctypes.data, len(words), bad.ctypes.data, None,
                                             n, None, None, None, threads) == -1
        v = rng.integers(-2**63, 2**63 - 1, n, dtype=np.int64)
        v[:: 7] = rng.integers(-99, 99, len(v[:: 7]))
        for threads in (1, 3):
            assert aura._int_text(lib, v, None, None, threads).to_pylist() == [str(int(x)) for x in v]
    z = np.zeros(1, np.int64)
    assert lib.aura_dict_text_mt(z.ctypes.data, None, 0, None, None, 0, z.ctypes.data, None, z.ctypes.data, 3) == 0


def test_integer_text_at_every_digit_count():
    # 10^k - 1, 10^k and 10^k + 1 of both signs: where the digit count changes, and the 8-digit groups
    from aura import _core as C
    v = [0, 2**63 - 1, -2**63]
    for k in range(20):
        for x in (10**k - 1, 10**k, 10**k + 1):
            v += [x, -x]
    v = np.array([x for x in v if -2**63 <= x < 2**63], np.int64)
    for threads in (1, 3):
        assert aura._int_text(C.load_lib(), v, None, None, threads).to_pylist() == [str(int(x)) for x in v]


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
    f = aura._File(p, True)
    try:
        i = f.names.index("venue")
        o1, d1 = f.str_dict(i)
        o2, _ = f.str_dict(i)
        assert o1 is o2 and not o1.flags.writeable and not d1.flags.writeable
    finally:
        f.close()
