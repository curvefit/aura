"""Order-book feeds for the competitor benchmark: column roles, the integer price and quantity grid, the
DBN order-by-order mapping, and the naive reference replay used to verify every replay.

Two kinds of book files:

- update books (`kind: "flat"`): one row per price-level update (time, side, price, quantity, optional
  snapshot flag). A message is what python/tests/book_naive.py calls one: a new message starts where the
  time changes, where the side goes from ask back to bid, or where the snapshot flag changes; a snapshot
  message that does not continue a run of snapshot rows with the same time clears the book first.
- snapshot books (`kind: "wide"`): one row per message, K bid and K ask level columns; every row is a
  clearing snapshot, levels best first, a missing level is null.

DBN mapping (what the format can hold): one MBO record (56 bytes) per level update. The record has no
"set this price level to a quantity" action, so `size` carries the level quantity (u32, in the smallest
exact power of ten of the file) and the action is 'M' for a quantity above zero and 'C' for zero; the
order id is 0. A clearing snapshot message starts with an 'R' (clear book) record, every snapshot record has
F_SNAPSHOT, and the last record of each message has F_LAST, which is how DBN marks the end of an event.
Prices are i64 in 1e-9 units, exactly as in the other DBN files of the benchmark. ts_event is the message
time, ts_recv the receive time where the file has one, and `sequence` the file's sequence number modulo
2^32 where it has one. Not stored: every other column (exchange, symbol, 64-bit update ids beyond 32 bits).
MBP-10 would hold at most 10 levels per message, the files have 20 to 500, so it is not used.
"""

from __future__ import annotations

import math

import numpy as np
import pyarrow as pa
import pyarrow.compute as pc

F_LAST, F_SNAPSHOT = 0x80, 0x20
UNDEF_PRICE = np.iinfo(np.int64).max
UNDEF_TS = np.iinfo(np.uint64).max
MBO = np.dtype([("length", "u1"), ("rtype", "u1"), ("publisher_id", "<u2"), ("instrument_id", "<u4"),
                ("ts_event", "<u8"), ("order_id", "<u8"), ("price", "<i8"), ("size", "<u4"), ("flags", "u1"),
                ("channel_id", "u1"), ("action", "u1"), ("side", "u1"), ("ts_recv", "<u8"),
                ("ts_in_delta", "<i4"), ("sequence", "<u4")])
assert MBO.itemsize == 56

# Column roles of the public book files (the file's own names; nothing here is used by Aura).
BOOKS = {
    "t03_pub_l2": {"kind": "flat", "ts": "ts", "recv": "cts", "seq": "seq", "side": ("str", "side", "ask"),
                   "snap": "is_snapshot", "price": "price", "qty": "qty", "levels": 25,
                   "dbn_dropped": ["u", "seq (kept modulo 2^32)"]},
    "t12_lake_book_updates": {"kind": "flat", "ts": "timestamp", "recv": "receipt_timestamp",
                              "seq": "sequence_number", "side": ("bool_bid", "side_is_bid"), "snap": None,
                              "price": "price", "qty": "size", "levels": 25,
                              "dbn_dropped": ["sequence_number (kept modulo 2^32)"]},
    "t19_bybit_book_updates": {"kind": "flat", "ts": "timestamp", "recv": "local_timestamp", "seq": None,
                               "side": ("str", "side", "ask"), "snap": "is_snapshot", "price": "price",
                               "qty": "amount", "levels": 25, "dbn_dropped": ["exchange", "symbol"]},
    "t07_tardis_book25": {"kind": "wide", "ts": "timestamp", "recv": "local_timestamp", "seq": None, "K": 25,
                          "names": ("bids[{i}].price", "bids[{i}].amount", "asks[{i}].price", "asks[{i}].amount"),
                          "levels": 25, "dbn_dropped": ["exchange", "symbol"]},
    "t11_lake_book20": {"kind": "wide", "ts": "timestamp", "recv": "receipt_timestamp", "seq": "sequence_number",
                        "K": 20, "names": ("bid_{i}_price", "bid_{i}_size", "ask_{i}_price", "ask_{i}_size"),
                        "levels": 20, "dbn_dropped": ["sequence_number (kept modulo 2^32)"]},
    "t20_bybit_book25": {"kind": "wide", "ts": "timestamp", "recv": "local_timestamp", "seq": None, "K": 25,
                         "names": ("bids[{i}].price", "bids[{i}].amount", "asks[{i}].price", "asks[{i}].amount"),
                         "levels": 25, "dbn_dropped": ["exchange", "symbol"]},
}


def spec_for(entry: dict) -> dict | None:
    """The column roles of an order-book file: the set entry's own "feed" key (the roles above, so a new set
    can bring its own books), else the table for the public tuning files by id; None for a file that is not a
    book feed."""
    return entry.get("feed") or BOOKS.get(entry["id"])


def _np(col) -> np.ndarray:
    a = col.combine_chunks() if isinstance(col, pa.ChunkedArray) else col
    return a.to_numpy(zero_copy_only=False)


def ts_ns(col) -> np.ndarray:
    a = col.combine_chunks() if isinstance(col, pa.ChunkedArray) else col
    if pa.types.is_timestamp(a.type):
        mult = {"s": 10 ** 9, "ms": 10 ** 6, "us": 10 ** 3, "ns": 1}[a.type.unit]
    else:
        mult = 1  # integer nanoseconds
    return (a.cast(pa.int64()).to_numpy(zero_copy_only=False).astype(np.int64) * mult).astype(np.uint64)


def flat_columns(t: pa.Table, spec: dict) -> dict:
    """ts (int64, the file's own unit), side (u8, 0 bid), snap (u8 or None), price, qty (float64)."""
    kind, name, *rest = spec["side"]
    s = t[name].combine_chunks()
    side = (pc.equal(s, rest[0]) if kind == "str" else pc.invert(s)).cast(pa.uint8()).to_numpy(zero_copy_only=False)
    snap = None
    if spec["snap"]:
        snap = t[spec["snap"]].combine_chunks().fill_null(False).cast(pa.uint8()).to_numpy(zero_copy_only=False)
    ts = t[spec["ts"]].combine_chunks().cast(pa.int64()).to_numpy(zero_copy_only=False)
    return {"ts": ts, "side": side, "snap": snap, "price": _np(t[spec["price"]]).astype(np.float64, copy=False),
            "qty": _np(t[spec["qty"]]).astype(np.float64, copy=False)}


def wide_columns(t: pa.Table, spec: dict) -> dict:
    nb, nq, na, naq = spec["names"]
    cols = {"ts": t[spec["ts"]].combine_chunks().cast(pa.int64()).to_numpy(zero_copy_only=False)}
    for key, fmt in (("bpx", nb), ("bq", nq), ("apx", na), ("aq", naq)):
        cols[key] = [_np(t[fmt.format(i=i)]).astype(np.float64, copy=False) for i in range(spec["K"])]
    return cols


def _exact_scale(vals: np.ndarray, what: str) -> int:
    v = vals[np.isfinite(vals)]
    for k in range(0, 10):
        m = 10 ** k
        if np.array_equal(np.round(v * m) / m, v):
            return m
    raise ValueError(f"{what}: not an exact decimal up to 9 places")


def grid(prices: np.ndarray, qtys: np.ndarray) -> dict:
    """The integer grid of a file: price number = round(price * pmul), tick = gcd of the differences,
    quantity number = round(qty * qmul)."""
    pmul = _exact_scale(prices, "price")
    qmul = _exact_scale(qtys, "quantity")
    n = np.round(prices[np.isfinite(prices)] * pmul).astype(np.int64)
    lo = int(n.min())
    tick = int(np.gcd.reduce(n - lo)) or 1
    return {"pmul": pmul, "qmul": qmul, "pmin_n": lo, "tick": tick, "span": int((int(n.max()) - lo) // tick + 1),
            "qmax": int(np.round(qtys[np.isfinite(qtys)] * qmul).max())}


def file_grid(t: pa.Table, spec: dict) -> dict:
    if spec["kind"] == "flat":
        c = flat_columns(t, spec)
        return grid(c["price"], c["qty"])
    c = wide_columns(t, spec)
    return grid(np.concatenate(c["bpx"] + c["apx"]), np.concatenate(c["bq"] + c["aq"]))


# ---------------------------------------------------------------------------------------------------
# Messages, naive reference


def flat_messages(c: dict, g: dict, rows: int) -> tuple[list, int]:
    """Messages (clear, [(side, price number, qty number)]) of the first `rows` rows, from the rules in
    book_naive.messages_from_rows (the reference file itself is used for the replay, see naive_top)."""
    import sys
    import pathlib
    sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent / "python" / "tests"))
    import book_naive
    pn = np.round(c["price"][:rows] * g["pmul"]).astype(np.int64).tolist()
    qn = np.round(c["qty"][:rows] * g["qmul"]).astype(np.int64).tolist()
    snaps = [bool(x) for x in c["snap"][:rows]] if c["snap"] is not None else None
    msgs, _ = book_naive.messages_from_rows(c["ts"][:rows].tolist(), c["side"][:rows].tolist(), pn, qn, snaps)
    return msgs, len(msgs)


def wide_messages(c: dict, g: dict, rows: int) -> list:
    import sys
    import pathlib
    sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent / "python" / "tests"))
    import book_naive
    K = len(c["bpx"])

    def side(px, q):
        out = []
        for i in range(rows):
            lv = []
            for k in range(K):
                p = px[k][i]
                lv.append(None if p != p else (int(round(p * g["pmul"])), int(round(q[k][i] * g["qmul"]))))
            out.append(lv)
        return out

    return book_naive.messages_from_wide(side(c["bpx"], c["bq"]), side(c["apx"], c["aq"]))


def naive_top(msgs: list, k: int, limit: int):
    """Naive depth-k view (bids, asks) after each of the first `limit` messages."""
    import sys
    import pathlib
    sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent / "python" / "tests"))
    import book_naive
    return book_naive.replay(msgs[:limit], k)


def rows_for_messages(c: dict, limit_msgs: int) -> int:
    """Number of leading rows that hold at least `limit_msgs` complete messages (flat feeds)."""
    ts, side, snap = c["ts"], c["side"], c["snap"]
    start = np.r_[True, (ts[1:] != ts[:-1]) | ((side[:-1] == 1) & (side[1:] == 0))]
    if snap is not None:
        start |= np.r_[False, snap[1:] != snap[:-1]]
    idx = np.flatnonzero(start)
    return int(idx[limit_msgs]) if len(idx) > limit_msgs else len(ts)


# ---------------------------------------------------------------------------------------------------
# DBN mapping


def _base_records(n: int) -> np.ndarray:
    rec = np.zeros(n, MBO)
    rec["length"], rec["rtype"], rec["publisher_id"], rec["instrument_id"] = MBO.itemsize // 4, 0xA0, 1, 1
    return rec


def flat_to_mbo(t: pa.Table, spec: dict, g: dict) -> tuple[np.ndarray, list[str]]:
    c = flat_columns(t, spec)
    n = len(c["ts"])
    ts, side, snap = c["ts"], c["side"], c["snap"]
    start = np.r_[True, (ts[1:] != ts[:-1]) | ((side[:-1] == 1) & (side[1:] == 0))]
    if snap is not None:
        start |= np.r_[False, snap[1:] != snap[:-1]]
        run = np.r_[False, (snap[:-1] == 1) & (ts[1:] == ts[:-1])]
        clear = start & (snap == 1) & ~run
    else:
        clear = np.zeros(n, bool)
    pos = np.arange(n) + np.cumsum(clear)  # output position of each row; its R record sits just before
    rec = _base_records(n + int(clear.sum()))
    tsn, recv = ts_ns(t[spec["ts"]]), ts_ns(t[spec["recv"]]) if spec["recv"] else None
    mul10 = 10 ** 9 // g["pmul"]
    pn = np.round(c["price"] * g["pmul"]).astype(np.int64)
    qn = np.round(c["qty"] * g["qmul"]).astype(np.int64)
    if qn.max() > np.iinfo(np.uint32).max:
        raise ValueError("quantity does not fit DBN's 32-bit size")
    rec["ts_event"][pos] = tsn
    rec["ts_recv"][pos] = recv if recv is not None else UNDEF_TS
    rec["price"][pos] = pn * mul10
    rec["size"][pos] = qn
    rec["action"][pos] = np.where(qn > 0, ord("M"), ord("C"))
    rec["side"][pos] = np.where(side == 0, ord("B"), ord("A"))
    if spec["seq"]:
        rec["sequence"][pos] = (t[spec["seq"]].combine_chunks().to_numpy(zero_copy_only=False).astype(np.int64)
                                & 0xFFFFFFFF).astype(np.uint32)
    if snap is not None:
        rec["flags"][pos] |= np.where(snap == 1, F_SNAPSHOT, 0).astype(np.uint8)
        cp = pos[clear] - 1
        rec["ts_event"][cp] = tsn[clear]
        rec["ts_recv"][cp] = recv[clear] if recv is not None else UNDEF_TS
        rec["price"][cp] = UNDEF_PRICE
        rec["action"][cp] = ord("R")
        rec["side"][cp] = ord("N")
        rec["flags"][cp] = F_SNAPSHOT
    last = np.r_[start[1:], True]
    rec["flags"][pos[last]] |= F_LAST
    return rec, spec["dbn_dropped"]


def wide_to_mbo(t: pa.Table, spec: dict, g: dict) -> tuple[np.ndarray, list[str]]:
    c = wide_columns(t, spec)
    K, n = spec["K"], len(c["ts"])
    cols_px = c["bpx"] + c["apx"]
    cols_q = c["bq"] + c["aq"]
    px = np.stack(cols_px, axis=1)  # (n, 2K)
    qy = np.stack(cols_q, axis=1)
    valid = np.concatenate([np.ones((n, 1), bool), np.isfinite(px)], axis=1)  # column 0 is the R record
    cnt = valid.sum(axis=1)
    total = int(cnt.sum())
    rec = _base_records(total)
    mul10 = 10 ** 9 // g["pmul"]
    pn = np.zeros((n, 2 * K + 1), np.int64)
    qn = np.zeros((n, 2 * K + 1), np.int64)
    pn[:, 1:] = np.where(np.isfinite(px), np.round(np.nan_to_num(px) * g["pmul"]), 0).astype(np.int64)
    qn[:, 1:] = np.where(np.isfinite(px), np.round(np.nan_to_num(qy) * g["qmul"]), 0).astype(np.int64)
    if qn.max() > np.iinfo(np.uint32).max:
        raise ValueError("quantity does not fit DBN's 32-bit size")
    sidecol = np.concatenate([[ord("N")], np.full(K, ord("B")), np.full(K, ord("A"))]).astype(np.uint8)
    is_r = np.zeros((n, 2 * K + 1), bool)
    is_r[:, 0] = True
    flat = valid.ravel()
    tsn = ts_ns(t[spec["ts"]])
    rec["ts_event"] = np.repeat(tsn, cnt)
    rec["ts_recv"] = np.repeat(ts_ns(t[spec["recv"]]), cnt) if spec["recv"] else UNDEF_TS
    rec["price"] = np.where(is_r, UNDEF_PRICE, pn * mul10).ravel()[flat]
    rec["size"] = qn.ravel()[flat]
    rec["action"] = np.where(is_r, ord("R"), np.where(qn > 0, ord("M"), ord("C"))).ravel()[flat]
    rec["side"] = np.broadcast_to(sidecol, (n, 2 * K + 1)).ravel()[flat]
    rec["flags"] = F_SNAPSHOT
    ends = np.cumsum(cnt) - 1
    rec["flags"][ends] |= F_LAST
    if spec["seq"]:
        rec["sequence"] = np.repeat((t[spec["seq"]].combine_chunks().to_numpy(zero_copy_only=False).astype(np.int64)
                                     & 0xFFFFFFFF).astype(np.uint32), cnt)
    return rec, spec["dbn_dropped"]


def write_mbo(rec: np.ndarray, path, zst_path) -> None:
    """DBN file with MBO schema (metadata by databento-dbn, records written as they are) and its zstd copy."""
    import databento_dbn as dbn
    ts = rec["ts_event"]
    meta = dbn.Metadata(dataset="BENCH.SET", start=int(ts.min()), end=int(ts.max()) + 1,
                        stype_in=dbn.SType.INSTRUMENT_ID, stype_out=dbn.SType.INSTRUMENT_ID, schema=dbn.Schema.MBO)
    head = bytes(meta.encode())
    with open(path, "wb") as f:
        f.write(head)
        f.write(rec.tobytes())
    with open(path, "rb") as src, open(zst_path, "wb") as f:
        tc = dbn.Transcoder(f, dbn.Encoding.DBN, dbn.Compression.ZSTD, has_metadata=True)
        while True:
            chunk = src.read(64 << 20)
            if not chunk:
                break
            tc.write(chunk)
        tc.finish()
    dec = dbn.DBNDecoder()
    dec.write(head + rec[:1000].tobytes())
    got = [r for r in dec.decode() if not isinstance(r, dbn.Metadata)]
    assert len(got) == min(1000, len(rec)) and got[-1].ts_event == int(rec["ts_event"][len(got) - 1])
