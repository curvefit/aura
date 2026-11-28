"""Load the public benchmark datasets (see bench/datasets.md) into pyarrow Tables.

Each loader reads the file exactly as downloaded (a zip archive) and returns a Table with the logical
types a user would give the data: integers as int64, decimal text as float64, epoch times as timestamps,
flags as bool, labels as strings, missing values as nulls. The prepared Table is cached as an
uncompressed Arrow IPC file next to the downloads so that later runs do not parse text again.

Downloaded files are untrusted input: they are parsed as CSV / JSON data only.
"""

from __future__ import annotations

import io
import json
import os
import zipfile
from pathlib import Path

import numpy as np
import pyarrow as pa
import pyarrow.compute as pc
import pyarrow.csv as pacsv
import pyarrow.ipc as ipc

DATA_ROOT = Path(os.environ.get("AURA_BENCH_DATA", "/media/anton/shared/aura-datasets"))


def _zip_member(path: Path) -> bytes:
    with zipfile.ZipFile(path) as z:
        names = [n for n in z.namelist() if not n.endswith("/")]
        if len(names) != 1:
            raise ValueError(f"{path}: expected one file in the archive, found {names}")
        return z.read(names[0])


def _ms(a: pa.Array) -> pa.Array:
    return pc.cast(a, pa.timestamp("ms", tz="UTC"))


def binance_spot_trades(root: Path) -> pa.Table:
    """Binance spot trades CSV (no header): id, price, qty, quote_qty, time (ms), is_buyer_maker, is_best_match."""
    raw = _zip_member(root / "binance-spot-trades-btcusdt-2024-03-01" / "BTCUSDT-trades-2024-03-01.zip")
    names = ["id", "price", "qty", "quote_qty", "time", "is_buyer_maker", "is_best_match"]
    types = {"id": pa.int64(), "price": pa.float64(), "qty": pa.float64(), "quote_qty": pa.float64(),
             "time": pa.int64(), "is_buyer_maker": pa.bool_(), "is_best_match": pa.bool_()}
    t = pacsv.read_csv(io.BytesIO(raw), read_options=pacsv.ReadOptions(column_names=names),
                       convert_options=pacsv.ConvertOptions(column_types=types))
    return t.set_column(4, "time", _ms(t.column("time")))


def binance_um_bookticker(root: Path) -> pa.Table:
    """Binance USD-M futures bookTicker CSV (header): best bid / ask after every book change."""
    raw = _zip_member(root / "binance-um-bookticker-bchusdt-2024-03-01" / "BCHUSDT-bookTicker-2024-03-01.zip")
    types = {"update_id": pa.int64(), "best_bid_price": pa.float64(), "best_bid_qty": pa.float64(),
             "best_ask_price": pa.float64(), "best_ask_qty": pa.float64(),
             "transaction_time": pa.int64(), "event_time": pa.int64()}
    t = pacsv.read_csv(io.BytesIO(raw), convert_options=pacsv.ConvertOptions(column_types=types))
    for name in ("transaction_time", "event_time"):
        i = t.schema.get_field_index(name)
        t = t.set_column(i, name, _ms(t.column(name)))
    return t


def bybit_ob500(root: Path) -> pa.Table:
    """Bybit linear-perpetual order book (500 levels), one JSON message per line, flattened to one row per
    price-level update: message time `ts`, matching-engine time `cts`, update id `u`, cross sequence `seq`,
    `is_snapshot`, then per level `side` ("bid"/"ask"), `price`, `qty` (qty 0 removes the level). Bids of a
    message come before its asks, in the order the message lists them."""
    raw = _zip_member(root / "bybit-linear-ob500-ltcusdt-2025-06-01" / "2025-06-01_LTCUSDT_ob500.data.zip")
    ts, cts, u, seq, snap, side, px, qt = [], [], [], [], [], [], [], []
    for line in raw.splitlines():
        if not line.strip():
            continue
        m = json.loads(line)
        d = m["data"]
        b, a = d.get("b", []), d.get("a", [])
        k = len(b) + len(a)
        if k == 0:
            continue
        is_snap = m["type"] == "snapshot"
        ts.extend([int(m["ts"])] * k)
        cts.extend([int(m.get("cts", m["ts"]))] * k)
        u.extend([int(d["u"])] * k)
        seq.extend([int(d["seq"])] * k)
        snap.extend([is_snap] * k)
        side.extend(["bid"] * len(b) + ["ask"] * len(a))
        for p, q in b:
            px.append(p)
            qt.append(q)
        for p, q in a:
            px.append(p)
            qt.append(q)
    return pa.table({
        "ts": _ms(pa.array(ts, pa.int64())),
        "cts": _ms(pa.array(cts, pa.int64())),
        "u": pa.array(u, pa.int64()),
        "seq": pa.array(seq, pa.int64()),
        "is_snapshot": pa.array(snap, pa.bool_()),
        "side": pa.array(side, pa.string()),
        "price": pc.cast(pa.array(px, pa.string()), pa.float64()),
        "qty": pc.cast(pa.array(qt, pa.string()), pa.float64()),
    })


def uci_household_power(root: Path) -> pa.Table:
    """UCI 'Individual household electric power consumption': one row per minute, ';' separated, '?' for a
    missing reading. Date (d/m/Y) and Time are combined into one timestamp column."""
    raw = _zip_member(root / "uci-household-power" / "household_power_consumption.zip")
    t = pacsv.read_csv(
        io.BytesIO(raw),
        parse_options=pacsv.ParseOptions(delimiter=";"),
        convert_options=pacsv.ConvertOptions(
            null_values=["?", ""], strings_can_be_null=True,
            column_types={"Date": pa.string(), "Time": pa.string(), "Global_active_power": pa.float64(),
                          "Global_reactive_power": pa.float64(), "Voltage": pa.float64(),
                          "Global_intensity": pa.float64(), "Sub_metering_1": pa.float64(),
                          "Sub_metering_2": pa.float64(), "Sub_metering_3": pa.float64()}),
    )
    stamp = pc.binary_join_element_wise(t.column("Date"), t.column("Time"), " ")
    ts = pc.strptime(stamp, format="%d/%m/%Y %H:%M:%S", unit="s")
    cols = {"ts": ts}
    for name in t.column_names[2:]:
        cols[name] = t.column(name)
    return pa.table(cols)


LOADERS = {
    "trades": binance_spot_trades,
    "quotes": binance_um_bookticker,
    "l2": bybit_ob500,
    "power": uci_household_power,
}

DESCRIPTION = {
    "trades": "Binance spot BTCUSDT trades, 2024-03-01",
    "quotes": "Binance USD-M BCHUSDT bookTicker (BBO), 2024-03-01",
    "l2": "Bybit linear LTCUSDT order book (500 levels) updates, 2025-06-01",
    "power": "UCI household electric power, 2006-12 to 2010-11, one row per minute",
}


def load(name: str, root: Path = DATA_ROOT) -> pa.Table:
    """Prepared Table for dataset `name`, from the cache when present."""
    cache = root / "prepared" / f"{name}.arrow"
    if cache.is_file():
        with pa.memory_map(str(cache)) as src:
            return ipc.open_file(src).read_all()
    t = LOADERS[name](root)
    t = t.combine_chunks()
    cache.parent.mkdir(parents=True, exist_ok=True)
    tmp = cache.with_suffix(".tmp")
    with ipc.new_file(str(tmp), t.schema) as w:
        w.write_table(t)
    os.replace(tmp, cache)
    return t


def dbn_subset(name: str, t: pa.Table) -> pa.Table | None:
    """The columns of dataset `name` that a DBN schema can hold, or None when no DBN schema fits."""
    if name == "trades":
        return t.select(["id", "price", "qty", "time", "is_buyer_maker"])
    if name == "quotes":
        return t
    return None


if __name__ == "__main__":
    import sys
    for nm in sys.argv[1:] or list(LOADERS):
        tb = load(nm)
        print(nm, tb.num_rows, tb.schema)
        sample = {c: tb.column(c).slice(0, 3).to_pylist() for c in tb.column_names}
        print(sample)
        _ = np  # numpy is used by callers that import this module
