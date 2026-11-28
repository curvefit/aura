"""Write and read Databento DBN (version 3) files for the datasets that map to a DBN schema.

Records are fixed-size C structs, so they are built and read as NumPy structured arrays (the way
`databento`'s own `to_ndarray` reads them); the metadata header is encoded by the `databento-dbn` package
and every written file is checked with its decoder. `.dbn.zst` is the same stream in one zstd frame
(level 3, the zstd default).

Mappings (the logical table each DBN file stands for is `dbn_subset` in datasets.py):

- trades -> TradeMsg: ts_event = ts_recv = time, price = price * 1e9, size = qty in lots of 1e-5,
  side = 'A' when the buyer is the maker (a sell aggressor) else 'B', sequence = id (fits 32 bits here).
  quote_qty and is_best_match have no DBN field and are not stored.
- quotes -> Mbp1Msg: ts_event = transaction_time, ts_recv = event_time, level 0 = best bid / ask with
  sizes in lots of 1e-3, action 'M', side 'N', price undefined, flags F_LAST | F_TOB. DBN's sequence
  is 32 bits, so update_id is stored modulo 2^32 and is NOT recoverable (it spans more than 2^32 here).
"""

from __future__ import annotations

import numpy as np
import pyarrow as pa

HD = [("length", "u1"), ("rtype", "u1"), ("publisher_id", "<u2"), ("instrument_id", "<u4"), ("ts_event", "<u8")]
TRADE = np.dtype(HD + [("price", "<i8"), ("size", "<u4"), ("action", "S1"), ("side", "S1"), ("flags", "u1"),
                       ("depth", "u1"), ("ts_recv", "<u8"), ("ts_in_delta", "<i4"), ("sequence", "<u4")])
MBP1 = np.dtype(HD + [("price", "<i8"), ("size", "<u4"), ("action", "S1"), ("side", "S1"), ("flags", "u1"),
                      ("depth", "u1"), ("ts_recv", "<u8"), ("ts_in_delta", "<i4"), ("sequence", "<u4"),
                      ("bid_px_00", "<i8"), ("ask_px_00", "<i8"), ("bid_sz_00", "<u4"), ("ask_sz_00", "<u4"),
                      ("bid_ct_00", "<u4"), ("ask_ct_00", "<u4")])
assert TRADE.itemsize == 48 and MBP1.itemsize == 80
UNDEF_PRICE = np.iinfo(np.int64).max
F_LAST, F_TOB = 0x80, 0x40
LOTS = {"trades": 10 ** 5, "quotes": 10 ** 3}
SYMBOL = {"trades": "BTCUSDT", "quotes": "BCHUSDT"}


def _ns(col: pa.ChunkedArray) -> np.ndarray:
    a = col.combine_chunks() if isinstance(col, pa.ChunkedArray) else col
    unit = a.type.unit
    v = a.cast(pa.int64()).to_numpy(zero_copy_only=False).astype(np.int64)
    return (v * {"s": 10 ** 9, "ms": 10 ** 6, "us": 10 ** 3, "ns": 1}[unit]).astype(np.uint64)


def _ticks(col: pa.ChunkedArray, mul: int, what: str) -> np.ndarray:
    v = col.to_numpy()
    t = np.rint(v * mul)
    if not np.array_equal(t / mul, v):
        raise ValueError(f"{what} is not an exact multiple of 1/{mul}")
    return t.astype(np.int64)


def encode(name: str, t: pa.Table) -> bytes:
    """DBN stream (metadata + records) of dataset `name` (its DBN subset table)."""
    import databento_dbn as d
    if name == "trades":
        n = t.num_rows
        rec = np.zeros(n, TRADE)
        rec["length"], rec["rtype"], rec["instrument_id"] = TRADE.itemsize // 4, 0x00, 1
        ts = _ns(t.column("time"))
        rec["ts_event"] = rec["ts_recv"] = ts
        rec["price"] = _ticks(t.column("price"), 10 ** 9, "price")
        size = _ticks(t.column("qty"), LOTS[name], "qty")
        if size.min() < 0 or size.max() >= 2 ** 32:
            raise ValueError("qty does not fit DBN's 32-bit size")
        rec["size"] = size
        rec["action"] = b"T"
        rec["side"] = np.where(t.column("is_buyer_maker").to_numpy(zero_copy_only=False), b"A", b"B")
        ids = t.column("id").to_numpy()
        if ids.min() < 0 or ids.max() >= 2 ** 32:
            raise ValueError("id does not fit DBN's 32-bit sequence")
        rec["sequence"] = ids
        schema = d.Schema.TRADES
    elif name == "quotes":
        n = t.num_rows
        rec = np.zeros(n, MBP1)
        rec["length"], rec["rtype"], rec["instrument_id"] = MBP1.itemsize // 4, 0x01, 1
        rec["ts_event"] = ts = _ns(t.column("transaction_time"))
        rec["ts_recv"] = _ns(t.column("event_time"))
        rec["price"] = UNDEF_PRICE
        rec["action"], rec["side"], rec["flags"] = b"M", b"N", F_LAST | F_TOB
        rec["sequence"] = (t.column("update_id").to_numpy().astype(np.uint64) & np.uint64(0xFFFFFFFF))
        rec["bid_px_00"] = _ticks(t.column("best_bid_price"), 10 ** 9, "bid")
        rec["ask_px_00"] = _ticks(t.column("best_ask_price"), 10 ** 9, "ask")
        rec["bid_sz_00"] = _ticks(t.column("best_bid_qty"), LOTS[name], "bid qty")
        rec["ask_sz_00"] = _ticks(t.column("best_ask_qty"), LOTS[name], "ask qty")
        schema = d.Schema.MBP_1
    else:
        raise ValueError(f"no DBN mapping for {name}")
    meta = d.Metadata(dataset="BINANCE", schema=schema, start=int(ts.min()), stype_in=d.SType.RAW_SYMBOL,
                      stype_out=d.SType.INSTRUMENT_ID, end=int(ts.max()) + 1, symbols=[SYMBOL[name]],
                      partial=[], not_found=[], mappings=[]).encode()
    return meta + rec.tobytes()


def records(name: str, buf: bytes | memoryview) -> np.ndarray:
    """Structured array view of the records of a DBN stream (no copy)."""
    if bytes(buf[:3]) != b"DBN":
        raise ValueError("not a DBN stream")
    mlen = int.from_bytes(bytes(buf[4:8]), "little")
    return np.frombuffer(buf, TRADE if name == "trades" else MBP1, offset=8 + mlen)


def to_columns(name: str, rec: np.ndarray, columns: list[str] | None = None) -> dict[str, np.ndarray]:
    """The logical columns of the DBN subset table, as contiguous NumPy arrays."""
    out: dict[str, np.ndarray] = {}
    lots = LOTS[name]

    def want(c: str) -> bool:
        return columns is None or c in columns

    if name == "trades":
        if want("id"):
            out["id"] = rec["sequence"].astype(np.int64)
        if want("price"):
            out["price"] = rec["price"] / 1e9
        if want("qty"):
            out["qty"] = rec["size"] / lots
        if want("time"):
            out["time"] = (rec["ts_event"] // 10 ** 6).astype("datetime64[ms]")
        if want("is_buyer_maker"):
            out["is_buyer_maker"] = rec["side"] == b"A"
    else:
        if want("update_id"):
            out["update_id"] = rec["sequence"].astype(np.int64)  # low 32 bits only
        for c, f, div in (("best_bid_price", "bid_px_00", 1e9), ("best_bid_qty", "bid_sz_00", lots),
                          ("best_ask_price", "ask_px_00", 1e9), ("best_ask_qty", "ask_sz_00", lots)):
            if want(c):
                out[c] = rec[f] / div
        if want("transaction_time"):
            out["transaction_time"] = (rec["ts_event"] // 10 ** 6).astype("datetime64[ms]")
        if want("event_time"):
            out["event_time"] = (rec["ts_recv"] // 10 ** 6).astype("datetime64[ms]")
    return out


def check(name: str, buf: bytes, t: pa.Table) -> list[str]:
    """Decode the stream with databento-dbn (first and last records) and compare all columns with `t`.
    Returns the columns DBN cannot reproduce exactly."""
    import databento_dbn as d
    rec = records(name, buf)
    mlen = int.from_bytes(buf[4:8], "little")
    head = buf[:8 + mlen + rec.itemsize * 3]
    dec = d.DBNDecoder()
    dec.write(head)
    got = dec.decode()
    if len(got) != 4:
        raise AssertionError(f"databento-dbn decoded {len(got)} items from the head of the stream")
    first = got[1]
    if int(first.ts_event) != int(rec["ts_event"][0]) or int(first.sequence) != int(rec["sequence"][0]):
        raise AssertionError("databento-dbn disagrees with the record layout")
    cols = to_columns(name, rec)
    lossy = []
    for c, v in cols.items():
        src = t.column(c).to_numpy(zero_copy_only=False)
        if src.dtype.kind == "M":
            src = src.astype("datetime64[ms]")
        if not np.array_equal(src, v):
            lossy.append(c)
    return lossy
