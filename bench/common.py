"""Helpers shared by the benchmark scripts: the NYSE TAQ client file loader, the bit-exact table comparison and the 1% time window."""

from __future__ import annotations

import datetime as dt
import pathlib
import re
import zoneinfo

import numpy as np
import pyarrow as pa
import pyarrow.compute as pc
import pyarrow.csv as pacsv


NYSE_TRADES = [("seq", pa.int64()), ("time", None), ("symbol", pa.string()), ("symbol_seq", pa.int64()),
               ("trade_id", pa.int64()), ("price", pa.float64()), ("volume", pa.int64()),
               ("cond1", pa.string()), ("cond2", pa.string()), ("cond3", pa.string()), ("cond4", pa.string())]
NYSE_BBO = [("seq", pa.int64()), ("time", None), ("symbol", pa.string()), ("symbol_seq", pa.int64()),
            ("ask_price", pa.float64()), ("ask_volume", pa.int64()), ("bid_price", pa.float64()),
            ("bid_volume", pa.int64()), ("quote_condition", pa.string()), ("last_text_column", pa.string())]


def load_nyse(path: pathlib.Path, msg_type: str, fields: list) -> pa.Table:
    """NYSE TAQ client CSV: one line per message, its type first (220 = trade, 140 = BBO quote). Times
    are New York wall-clock HH:MM:SS.nnnnnnnnn on the day in the file name."""
    day = dt.datetime.strptime(re.search(r"_(\d{8})\.gz$", path.name).group(1), "%Y%m%d")
    tz = zoneinfo.ZoneInfo("America/New_York")
    midnight_ns = int(day.replace(tzinfo=tz).timestamp()) * 10**9
    names = ["msg_type"] + [n for n, _ in fields]
    t = pacsv.read_csv(
        path,
        read_options=pacsv.ReadOptions(column_names=names),
        parse_options=pacsv.ParseOptions(invalid_row_handler=lambda row: "skip"),  # other message types
        convert_options=pacsv.ConvertOptions(column_types={n: pa.string() for n in names}),
    )
    t = t.filter(pc.equal(t["msg_type"], msg_type))
    cols = []
    for name, typ in fields:
        c = t[name]
        if name == "time":
            def part(a: int, b: int) -> pa.ChunkedArray:
                return pc.cast(pc.utf8_slice_codeunits(c, a, b), pa.int64())
            secs = pc.add(pc.add(pc.multiply(part(0, 2), 3600), pc.multiply(part(3, 5), 60)), part(6, 8))
            ns = pc.add(pc.add(pc.multiply(secs, 10**9), part(9, 18)), midnight_ns)
            c = pc.cast(ns, pa.timestamp("ns", tz="America/New_York"))
        elif typ != pa.string():
            c = pc.cast(pc.if_else(pc.equal(c, ""), None, c), typ)
        cols.append(c)
    return pa.table(cols, names=[n for n, _ in fields])


def same_table(a: pa.Table, b: pa.Table) -> list[str]:
    """Names of the columns whose type, values or nulls differ (floats compared bit for bit)."""
    bad = []
    for name in a.column_names:
        if name not in b.column_names:
            bad.append(f"{name} (missing)")
            continue
        x, y = a[name].combine_chunks(), b[name].combine_chunks()
        if x.type != y.type or x.null_count != y.null_count:
            bad.append(f"{name} ({x.type} -> {y.type})")
        elif pa.types.is_floating(x.type):
            bits = {2: np.uint16, 4: np.uint32, 8: np.uint64}[x.type.byte_width]
            xv = x.fill_null(0).to_numpy(zero_copy_only=False).view(bits)
            yv = y.fill_null(0).to_numpy(zero_copy_only=False).view(bits)
            if not np.array_equal(xv, yv) or not pc.all(pc.equal(pc.is_null(x), pc.is_null(y))).as_py():
                bad.append(name)
        elif not x.equals(y):
            bad.append(name)
    if a.column_names != b.column_names:
        bad.append(f"column order {b.column_names}")
    return bad


def window(t: pa.Table, ts: str) -> tuple[int, int, int]:
    """Bounds (in the time column's own unit) of the 1% of rows in the middle by time, and its row count."""
    col = t[ts].combine_chunks()
    v = (col.cast(pa.int64()) if pa.types.is_timestamp(col.type) else col).to_numpy(zero_copy_only=False)
    o = np.sort(v)
    lo, hi = int(o[int(len(o) * 0.495)]), int(o[int(len(o) * 0.505)])
    return lo, hi, int(np.count_nonzero((v >= lo) & (v <= hi)))
