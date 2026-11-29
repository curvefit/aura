#!/usr/bin/env python3
"""Read-speed benchmark: Aura against Parquet, Arrow IPC (Feather) and Databento DBN on real market data.

    python bench/read_speed.py prepare [--data DIR] [--datasets a,b]   # convert the sources once
    taskset -c 3 python bench/read_speed.py run --threads 1             # one pinned core
    taskset -c 3,5,7 python bench/read_speed.py run --threads 3         # three cores
    taskset -c 3 python bench/read_speed.py core --lib A.so --lib B.so   # interleaved A/B of two C cores
    taskset -c 3 python bench/read_speed.py columns --lib A.so           # C decode time per column

Sources are the public samples under /tmp/tpq_subagents (``--src``); any of them that is missing is
skipped. ``prepare`` writes every format of every dataset into ``--data`` (default ``build/bench-data``,
which git ignores) with a ``manifest.json`` of rows, Arrow bytes, sizes and the time window used by
range reads.

What is timed (one thread: process CPU time, which on a busy machine is much steadier than wall time;
several threads: wall time, since CPU time adds the threads up; page cache
warm; glibc malloc set to keep freed memory, as pyarrow's pool does; median of ``--repeat`` runs after a
warm-up, the measurements interleaved and their order rotated every run; wall medians are in the JSON):

- ``full_np``    whole file to NumPy columns (strings as object arrays, as each library returns them)
- ``full_arrow`` whole file to a ``pyarrow.Table`` (Aura ``as_arrow=True``)
- ``col``        one numeric column (``price``-like) to NumPy
- ``range``      the rows of a 1% time window in the middle of the day, all columns, to NumPy
- ``c_decode``   Aura only: one ``aura_file_read_blocks`` call into preallocated buffers (no Python work)
- ``c_scan``     Aura only: ``aura_file_scan_block`` over every block into one reused buffer

DBN files hold Databento's fixed records (``TradeMsg``, ``MBP1Msg``, ``MBOMsg``) built from the same
rows: prices as 1e-9 fixed point, sizes as integers at the column's decimal scale, symbols as instrument
ids. Columns a record has no field for (trade conditions, string ids) are not stored, so DBN decodes a
subset of the columns; its ``full_np`` copies every record field into its own NumPy column, the way
``DBNStore.to_ndarray()`` followed by column access does.

Throughput is reported as rows/s and as MB/s of the Arrow table the sources load into (the same bytes
for every format), so the numbers compare across formats.
"""

from __future__ import annotations

import argparse
import ctypes
import datetime as dt
import gc
import json
import os
import pathlib
import re
import statistics
import subprocess
import sys
import time
import zoneinfo
from ctypes import POINTER, byref, c_int64, c_uint8, c_void_p
from typing import Any, Callable

import numpy as np
import pyarrow as pa
import pyarrow.compute as pc
import pyarrow.csv as pcsv
import pyarrow.feather as feather
import pyarrow.parquet as pq

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "python"))

import aura  # noqa: E402
from aura import _core as C  # noqa: E402

DEFAULT_SRC = pathlib.Path("/tmp/tpq_subagents")
# glibc malloc keeps freed memory (as pyarrow's pool does), so no reader faults in fresh output pages on
# every run; the timed commands re-exec themselves with these set
WARM_MALLOC = {"MALLOC_MMAP_THRESHOLD_": "4294967296", "MALLOC_TRIM_THRESHOLD_": "68719476736"}
DEFAULT_DATA = ROOT / "build" / "bench-data"

# ----------------------------------------------------------------------------------------------------
# Sources
# ----------------------------------------------------------------------------------------------------

_TARDIS_STR = {"exchange", "symbol", "id", "side", "type"}


def _num(col: Any, t: pa.DataType) -> Any:
    return pc.cast(pc.if_else(pc.equal(col, ""), None, col), t)


def load_tardis(path: pathlib.Path) -> pa.Table:
    """Tardis.dev CSV: strings as documented, `*timestamp` as us since the epoch, the rest float64."""
    names = pa.input_stream(str(path)).read(1 << 20).partition(b"\n")[0].decode().strip().split(",")
    tbl = pcsv.read_csv(path, convert_options=pcsv.ConvertOptions(column_types={n: pa.string() for n in names}))
    cols = []
    for n in names:
        c = tbl[n]
        if n in _TARDIS_STR:
            cols.append(c)
        elif n.endswith("timestamp"):
            cols.append(pc.cast(_num(c, pa.int64()), pa.timestamp("us", tz="UTC")))
        else:
            cols.append(_num(c, pa.float64()))
    return pa.table(cols, names=names).combine_chunks()


_NY = "America/New_York"
_NYSE_FIELDS = {
    "220": (("msg", None), ("seq", pa.int64()), ("time", "t"), ("symbol", pa.string()),
            ("symbol_seq", pa.int64()), ("trade_id", pa.int64()), ("price", pa.float64()),
            ("volume", pa.int64()), ("cond1", pa.string()), ("cond2", pa.string()),
            ("cond3", pa.string()), ("cond4", pa.string())),
    "140": (("msg", None), ("seq", pa.int64()), ("time", "t"), ("symbol", pa.string()),
            ("symbol_seq", pa.int64()), ("ask_price", pa.float64()), ("ask_volume", pa.int64()),
            ("bid_price", pa.float64()), ("bid_volume", pa.int64()), ("quote_condition", pa.string()),
            ("rpi_indicator", pa.string())),
}


def load_nyse(path: pathlib.Path, msg: str) -> pa.Table:
    """NYSE TAQ client CSV: one message type per file, times are New York clock times of the file's day."""
    day = dt.datetime.strptime(re.search(r"_(\d{8})\.gz$", path.name).group(1), "%Y%m%d").date()
    midnight = int(dt.datetime.combine(day, dt.time(0), zoneinfo.ZoneInfo(_NY)).timestamp()) * 10**9
    fields = _NYSE_FIELDS[msg]
    names = [n for n, _ in fields]
    tbl = pcsv.read_csv(
        path,
        read_options=pcsv.ReadOptions(column_names=names),
        parse_options=pcsv.ParseOptions(invalid_row_handler=lambda row: "skip"),
        convert_options=pcsv.ConvertOptions(column_types={n: pa.string() for n in names}),
    )
    tbl = tbl.filter(pc.equal(tbl["msg"], msg))
    cols, out_names = [], []
    for n, t in fields:
        if t is None:
            continue
        c = tbl[n]
        if t == "t":
            def part(a: int, b: int) -> Any:
                return pc.cast(pc.utf8_slice_codeunits(c, a, b), pa.int64())
            secs = pc.add(pc.multiply(pc.add(pc.multiply(part(0, 2), 60), part(3, 5)), 60), part(6, 8))
            ns = pc.add(pc.add(pc.multiply(secs, 10**9), part(9, 18)), midnight)
            c = pc.cast(ns, pa.timestamp("ns", tz=_NY))
        elif t != pa.string():
            c = _num(c, t)
        cols.append(c)
        out_names.append(n)
    return pa.table(cols, names=out_names).combine_chunks()


def load_parquet(path: pathlib.Path) -> pa.Table:
    return pq.read_table(path).combine_chunks()


# name: (loader, path under --src, time column, single column, DBN record kind, book writer)
DATASETS: dict[str, dict[str, Any]] = {
    "tardis_trades": dict(load="tardis", path="trades/data/tardis.dev/binance-futures_trades_2025-06-01_BTCUSDT.csv.gz",
                           ts="timestamp", col="price", dbn="trade"),
    "lake_trades": dict(load="parquet", path="trades/data/cryptolake/trades_BINANCE_BTC-USDT_2022-10-01.parquet",
                        ts="timestamp", col="price", dbn="trade"),
    "nyse_trades": dict(load="nyse220", path="trades/data/nyse/EQY_US_TAQ_NYSE_1_TRADES_20260701.gz",
                      ts="time", col="price", dbn="trade"),
    "tardis_quotes": dict(load="tardis", path="quotes/data/tardis.dev/binance-futures_quotes_2025-06-01_BTCUSDT.csv.gz",
                           ts="timestamp", col="bid_price", dbn="mbp1"),
    "lake_l1": dict(load="parquet", path="quotes/data/cryptolake/level_1_BINANCE_BTC-USDT_2022-10-01.parquet",
                     ts="receipt_timestamp", col="bid_0_price", dbn="mbp1"),
    "nyse_bbo": dict(load="nyse140", path="quotes/data/nyse/EQY_US_TAQ_NYSE_1_BBO_20260701.gz",
                      ts="time", col="bid_price", dbn="mbp1"),
    "lake_book_updates": dict(load="parquet", path="l2/data/cryptolake/book_delta_v2_BINANCE_AVAX-USDT_2024-04-01.parquet",
                         ts="timestamp", col="price", dbn="mbo", book=True),
    "lake_book20": dict(load="parquet", path="l2/data/cryptolake/book_BINANCE_DOGE-USDT_2024-09-24.parquet",
                        ts="timestamp", col="bid_0_price", dbn=None),
    "tardis_book25": dict(load="tardis", path="l2/data/tardis.dev/binance-futures_book_snapshot_25_2025-06-01_BTCUSDT.csv.gz",
                          ts="timestamp", col="bids[0].price", dbn=None),
}
DEFAULT_SETS = list(DATASETS)


def load_source(src: pathlib.Path, d: dict[str, Any]) -> pa.Table:
    p = src / d["path"]
    if d["load"] == "tardis":
        return load_tardis(p)
    if d["load"].startswith("nyse"):
        return load_nyse(p, d["load"][4:])
    return load_parquet(p)


# ----------------------------------------------------------------------------------------------------
# DBN records (layouts of DBN version 3; checked against databento_dbn when it is installed)
# ----------------------------------------------------------------------------------------------------

_HDR = [("length", "u1"), ("rtype", "u1"), ("publisher_id", "<u2"), ("instrument_id", "<u4"), ("ts_event", "<u8")]
DBN_DTYPES = {
    "trade": np.dtype(_HDR + [("price", "<i8"), ("size", "<u4"), ("action", "S1"), ("side", "S1"),
                              ("flags", "u1"), ("depth", "u1"), ("ts_recv", "<u8"), ("ts_in_delta", "<i4"),
                              ("sequence", "<u4")]),
    "mbp1": np.dtype(_HDR + [("price", "<i8"), ("size", "<u4"), ("action", "S1"), ("side", "S1"),
                             ("flags", "u1"), ("depth", "u1"), ("ts_recv", "<u8"), ("ts_in_delta", "<i4"),
                             ("sequence", "<u4"), ("bid_px_00", "<i8"), ("ask_px_00", "<i8"),
                             ("bid_sz_00", "<u4"), ("ask_sz_00", "<u4"), ("bid_ct_00", "<u4"),
                             ("ask_ct_00", "<u4")]),
    "mbo": np.dtype(_HDR + [("order_id", "<u8"), ("price", "<i8"), ("size", "<u4"), ("flags", "u1"),
                            ("channel_id", "u1"), ("action", "S1"), ("side", "S1"), ("ts_recv", "<u8"),
                            ("ts_in_delta", "<i4"), ("sequence", "<u4")]),
}
DBN_RTYPE = {"trade": 0x00, "mbp1": 0x01, "mbo": 0xA0}
DBN_SCHEMA = {"trade": "TRADES", "mbp1": "MBP_1", "mbo": "MBO"}


def _ns(col: Any) -> np.ndarray:
    a = col.combine_chunks() if isinstance(col, pa.ChunkedArray) else col
    if pa.types.is_timestamp(a.type):
        unit = a.type.unit
        v = a.cast(pa.int64()).to_numpy(zero_copy_only=False)
        return v * {"s": 10**9, "ms": 10**6, "us": 10**3, "ns": 1}[unit]
    return a.to_numpy(zero_copy_only=False).astype(np.int64)


def _fixed(col: Any, scale: int) -> np.ndarray:
    v = col.to_numpy(zero_copy_only=False).astype(np.float64)
    return np.rint(np.nan_to_num(v) * 10.0**scale).astype(np.int64)


def _decimals(col: Any) -> int:
    v = col.to_numpy(zero_copy_only=False).astype(np.float64)
    v = v[np.isfinite(v)][:200_000]
    for s in range(10):
        if np.all(np.abs(v * 10.0**s - np.rint(v * 10.0**s)) < 1e-6):
            return s
    return 9


def dbn_records(name: str, tbl: pa.Table) -> np.ndarray:
    kind = DATASETS[name]["dbn"]
    dtp = DBN_DTYPES[kind]
    n = tbl.num_rows
    rec = np.zeros(n, dtype=dtp)
    rec["length"] = dtp.itemsize // 4
    rec["rtype"] = DBN_RTYPE[kind]
    rec["publisher_id"] = 1
    names = tbl.column_names
    if "symbol" in names:
        rec["instrument_id"] = pc.dictionary_encode(tbl["symbol"]).combine_chunks().indices.to_numpy().astype(np.uint32)
    ts = DATASETS[name]["ts"]
    rec["ts_event"] = _ns(tbl[ts]).astype(np.uint64)
    recv = next((c for c in ("local_timestamp", "receipt_timestamp") if c in names and c != ts), None)
    rec["ts_recv"] = _ns(tbl[recv]).astype(np.uint64) if recv else rec["ts_event"]
    seq = next((c for c in ("seq", "id", "sequence_number") if c in names), None)
    if seq:
        s = tbl[seq]
        if pa.types.is_string(s.type):
            s = pc.cast(s, pa.int64())
        rec["sequence"] = (s.to_numpy(zero_copy_only=False).astype(np.int64) & 0xFFFFFFFF).astype(np.uint32)
    if kind in ("trade", "mbo"):
        px = "price"
        sz = next(c for c in ("amount", "volume", "size") if c in names)
        rec["price"] = _fixed(tbl[px], 9)
        rec["size"] = _fixed(tbl[sz], _decimals(tbl[sz])).astype(np.uint32)
        if kind == "trade":
            rec["action"] = b"T"
            rec["side"] = np.where(pc.equal(tbl["side"], "sell").to_numpy(zero_copy_only=False), b"A", b"B") \
                if "side" in names else b"N"
        else:
            rec["action"] = b"M"
            rec["side"] = np.where(tbl["side_is_bid"].to_numpy(zero_copy_only=False), b"B", b"A")
    else:
        bp = next(c for c in ("bid_price", "bid_0_price") if c in names)
        ap = next(c for c in ("ask_price", "ask_0_price") if c in names)
        bs = next(c for c in ("bid_amount", "bid_volume", "bid_0_size") if c in names)
        as_ = next(c for c in ("ask_amount", "ask_volume", "ask_0_size") if c in names)
        sc = max(_decimals(tbl[bs]), _decimals(tbl[as_]))
        rec["bid_px_00"] = _fixed(tbl[bp], 9)
        rec["ask_px_00"] = _fixed(tbl[ap], 9)
        rec["bid_sz_00"] = _fixed(tbl[bs], sc).astype(np.uint32)
        rec["ask_sz_00"] = _fixed(tbl[as_], sc).astype(np.uint32)
        rec["action"] = b"A"
        rec["side"] = b"N"
        rec["price"] = rec["bid_px_00"]
    return rec


def dbn_metadata(name: str, rec: np.ndarray) -> bytes:
    import databento_dbn as d
    kind = DATASETS[name]["dbn"]
    md = d.Metadata(dataset="AURA.BENCH", schema=getattr(d.Schema, DBN_SCHEMA[kind]), start=int(rec["ts_event"][0]),
                    stype_in=d.SType.RAW_SYMBOL, stype_out=d.SType.INSTRUMENT_ID, end=int(rec["ts_event"][-1]) + 1,
                    symbols=["ALL"], partial=[], not_found=[], mappings=[])
    return bytes(md.encode())


def dbn_check(path: pathlib.Path, rec: np.ndarray) -> None:
    """Decode the first records with databento_dbn and compare them with the structured array."""
    import databento_dbn as d
    dec = d.DBNDecoder()
    dec.write(path.read_bytes()[: 4096])
    out = dec.decode()
    recs = [r for r in out if not isinstance(r, d.Metadata)][:5]
    for r, ref in zip(recs, rec[: len(recs)]):
        assert r.ts_event == int(ref["ts_event"]) and r.price == int(ref["price"]), (r, ref)


def dbn_header_len(buf: bytes | memoryview) -> int:
    assert bytes(buf[:3]) == b"DBN"
    return 8 + int.from_bytes(bytes(buf[4:8]), "little")


# ----------------------------------------------------------------------------------------------------
# prepare
# ----------------------------------------------------------------------------------------------------

def prepare(args: argparse.Namespace) -> None:
    data = pathlib.Path(args.data)
    data.mkdir(parents=True, exist_ok=True)
    mpath = data / "manifest.json"
    manifest = json.loads(mpath.read_text()) if mpath.exists() else {}
    for name in args.datasets:
        d = DATASETS[name]
        src = pathlib.Path(args.src) / d["path"]
        if not src.exists():
            print(f"{name}: source {src} missing, skipped")
            continue
        t0 = time.perf_counter()
        tbl = load_source(pathlib.Path(args.src), d)
        print(f"{name}: {tbl.num_rows:,} rows x {tbl.num_columns} columns, {tbl.nbytes / 1e6:.1f} MB Arrow "
              f"(loaded in {time.perf_counter() - t0:.1f}s)", flush=True)
        files: dict[str, str] = {}
        p = data / f"{name}.aura"
        t0 = time.perf_counter()
        (aura.write_book if d.get("book") else aura.write)(p, tbl)
        print(f"  aura written in {time.perf_counter() - t0:.1f}s", flush=True)
        files["aura"] = p.name
        back = aura.read(p, as_arrow=True)
        if not back.equals(tbl):
            raise SystemExit(f"{name}: Aura round trip differs")
        for comp in ("zstd", "snappy"):
            p = data / f"{name}.{comp}.parquet"
            pq.write_table(tbl, p, compression=comp)
            files[f"parquet_{comp}"] = p.name
        for comp in ("lz4", "uncompressed"):
            p = data / f"{name}.{comp}.feather"
            feather.write_feather(tbl, p, compression=comp)
            files[f"feather_{comp}"] = p.name
        dbn_cols = 0
        if d.get("dbn"):
            rec = dbn_records(name, tbl)
            raw = dbn_metadata(name, rec) + rec.tobytes()
            p = data / f"{name}.dbn"
            p.write_bytes(raw)
            dbn_check(p, rec)
            files["dbn"] = p.name
            import zstandard
            p = data / f"{name}.dbn.zst"
            p.write_bytes(zstandard.ZstdCompressor(level=3, write_content_size=True).compress(raw))
            files["dbn_zst"] = p.name
            dbn_cols = len(rec.dtype.names) - 2  # length and rtype are framing
        ts = _ns(tbl[d["ts"]])
        order = np.sort(ts)
        lo, hi = int(order[int(len(order) * 0.495)]), int(order[int(len(order) * 0.505)])
        manifest[name] = {
            "rows": tbl.num_rows,
            "columns": tbl.num_columns,
            "dbn_columns": dbn_cols,
            "arrow_bytes": tbl.nbytes,
            "ts": d["ts"],
            "col": d["col"],
            "range_ns": [lo, hi],
            "range_rows": int(np.count_nonzero((ts >= lo) & (ts <= hi))),
            "files": files,
            "bytes": {k: (data / v).stat().st_size for k, v in files.items()},
        }
        mpath.write_text(json.dumps(manifest, indent=1))
        del tbl, back
        gc.collect()
        print("  sizes: " + ", ".join(f"{k}={v:,}" for k, v in manifest[name]["bytes"].items()), flush=True)


# ----------------------------------------------------------------------------------------------------
# readers
# ----------------------------------------------------------------------------------------------------

def _arrow_np(tbl: pa.Table) -> dict[str, np.ndarray]:
    return {n: tbl[n].to_numpy() for n in tbl.column_names}


def _pa_filter(m: dict[str, Any], tbl_schema: pa.Schema) -> Any:
    lo, hi = m["range_ns"]
    f = tbl_schema.field(m["ts"])
    if pa.types.is_timestamp(f.type):
        div = {"s": 10**9, "ms": 10**6, "us": 10**3, "ns": 1}[f.type.unit]
        lo_s, hi_s = pa.scalar(lo // div, f.type), pa.scalar(hi // div, f.type)
    else:
        lo_s, hi_s = lo, hi
    return [(m["ts"], ">=", lo_s), (m["ts"], "<=", hi_s)]


def _aura_bounds(m: dict[str, Any], schema: pa.Schema) -> tuple[Any, Any]:
    lo, hi = m["range_ns"]
    f = schema.field(m["ts"])
    if pa.types.is_timestamp(f.type):
        return np.datetime64(lo, "ns"), np.datetime64(hi, "ns")
    return lo, hi


class Lib:
    """A C core loaded on its own (several can live in one process for interleaved A/B runs)."""

    def __init__(self, path: str | None) -> None:
        if path is None:
            self.lib = C.load_lib()
            self.path = "python-default"
        else:
            self.lib = ctypes.CDLL(os.path.abspath(path))
            self.path = path
            L = self.lib
            L.aura_file_open_path.argtypes = [POINTER(c_void_p), ctypes.c_char_p, ctypes.c_int]
            L.aura_file_close.argtypes = [c_void_p]
            L.aura_file_schema.argtypes = [c_void_p]
            L.aura_file_schema.restype = POINTER(C.AuraSchemaC)
            L.aura_file_num_blocks.argtypes = [c_void_p]
            L.aura_file_num_blocks.restype = c_int64
            L.aura_file_parent_rows.argtypes = [c_void_p]
            L.aura_file_parent_rows.restype = c_int64
            L.aura_file_child_rows.argtypes = [c_void_p]
            L.aura_file_child_rows.restype = c_int64
            L.aura_file_read_blocks.argtypes = [c_void_p, c_int64, c_int64, POINTER(C.AuraMaskC),
                                                POINTER(C.AuraColOutC), POINTER(POINTER(c_int64)),
                                                ctypes.c_int32, ctypes.c_int]
            L.aura_file_deps_mask.argtypes = [c_void_p, POINTER(C.AuraMaskC), POINTER(C.AuraMaskC)]
            L.aura_block_buf_create.argtypes = [POINTER(C.AuraSchemaC), POINTER(C.AuraMaskC)]
            L.aura_block_buf_create.restype = POINTER(C.AuraBlockBufC)
            L.aura_block_buf_destroy.argtypes = [POINTER(C.AuraBlockBufC)]
            L.aura_file_scan_block.argtypes = [c_void_p, c_int64, POINTER(C.AuraMaskC),
                                               POINTER(C.AuraBlockBufC), ctypes.c_int]


class CoreFile:
    """Raw C-level decode of an Aura file: preallocated outputs, one read_blocks call per run."""

    def __init__(self, lib: Lib, path: pathlib.Path, columns: list[int] | None = None, as_float: bool = True) -> None:
        self.L = lib.lib
        self.ptr = c_void_p()
        rc = self.L.aura_file_open_path(byref(self.ptr), os.fsencode(path), 0)
        if rc != 0:
            raise RuntimeError(f"open {path}: {rc}")
        self.sc = self.L.aura_file_schema(self.ptr).contents
        ns = int(self.sc.num_columns)
        self.ncolumns = ns
        self.columns = list(range(ns)) if columns is None else columns
        self.np_ = int(self.L.aura_file_parent_rows(self.ptr))
        self.nc = int(self.L.aura_file_child_rows(self.ptr))
        self.nb = int(self.L.aura_file_num_blocks(self.ptr))
        self.outs = (C.AuraColOutC * C.AURA_MAX_COLUMNS)()
        self.keep: list[np.ndarray] = []
        self.out_bytes = 0
        self.float_mask = C.AuraMaskC()
        for i in self.columns:
            sl = self.sc.columns[i]
            n = self.np_ if sl.axis == 0 else self.nc
            k = int(sl.phys_kind)
            if sl.column_flags & C.AURA_COL_NULLABLE:
                nb = np.empty(n, np.uint8)
                self.keep.append(nb)
                self.outs[i].nulls = nb.ctypes.data_as(POINTER(c_uint8))
                self.out_bytes += n
            f64 = k == C.AURA_KIND_FLOAT64 and (as_float or sl.scale == 255 or sl.column_flags & C.AURA_COL_EXCEPTIONS)
            if f64:
                self.float_mask.w[i >> 6] |= 1 << (i & 63)
            esz = {C.AURA_KIND_BOOL: 1, C.AURA_KIND_STR: 4, C.AURA_KIND_BYTES16: 16}.get(k, 8)
            a = np.empty(n * esz, np.uint8)
            self.keep.append(a)
            self.outs[i].data = a.ctypes.data_as(c_void_p)
            self.outs[i].out_is_f64 = int(bool(f64))
            if k == C.AURA_KIND_INT64 and sl.column_flags & C.AURA_COL_EXCEPTIONS:
                hi = np.empty(n, np.int64)
                self.keep.append(hi)
                self.outs[i].hi = hi.ctypes.data_as(c_void_p)
                self.out_bytes += 8 * n
            self.out_bytes += n * esz
        self.gc = (POINTER(c_int64) * max(1, int(self.sc.num_groups)))()
        for g in range(int(self.sc.num_groups)):
            a = np.empty(self.np_, np.int64)
            self.keep.append(a)
            self.gc[g] = a.ctypes.data_as(POINTER(c_int64))
        self.mask = C.AuraMaskC.of(self.columns)
        self.bbuf = None

    def read(self, threads: int) -> None:
        rc = self.L.aura_file_read_blocks(self.ptr, 0, self.nb, byref(self.mask), self.outs,
                                          self.gc if self.sc.num_groups else None, threads, 0)
        if rc != 0:
            raise RuntimeError(f"read_blocks: {rc}")

    def scan(self) -> None:
        if self.bbuf is None:
            self.bbuf = self.L.aura_block_buf_create(byref(self.sc), byref(self.float_mask))
        for b in range(self.nb):
            rc = self.L.aura_file_scan_block(self.ptr, b, byref(self.mask), self.bbuf, 0)
            if rc != 0:
                raise RuntimeError(f"scan_block: {rc}")

    def close(self) -> None:
        if self.bbuf is not None:
            self.L.aura_block_buf_destroy(self.bbuf)
            self.bbuf = None
        self.L.aura_file_close(self.ptr)


def _read_dbn(path: pathlib.Path, kind: str, zst: bool) -> np.ndarray:
    raw = path.read_bytes()
    if zst:
        import zstandard
        raw = zstandard.ZstdDecompressor().decompress(raw)
    return np.frombuffer(raw, dtype=DBN_DTYPES[kind], offset=dbn_header_len(raw))


def _dbn_columns(rec: np.ndarray) -> dict[str, np.ndarray]:
    return {n: np.ascontiguousarray(rec[n]) for n in rec.dtype.names if n not in ("length", "rtype")}


def readers(data: pathlib.Path, name: str, m: dict[str, Any], threads: int) -> dict[str, dict[str, Callable[[], Any]]]:
    """{format: {measure: fn}} for one dataset."""
    out: dict[str, dict[str, Callable[[], Any]]] = {}
    f = {k: data / v for k, v in m["files"].items()}
    col = m["col"]
    schema = pq.read_schema(f["parquet_zstd"])
    a_lo, a_hi = _aura_bounds(m, schema)
    filt = _pa_filter(m, schema)

    def aura_range() -> Any:
        return aura.read(f["aura"], start=a_lo, end=a_hi, threads=threads)

    out["aura"] = {
        "full_np": lambda: aura.read(f["aura"], threads=threads),
        "full_arrow": lambda: aura.read(f["aura"], threads=threads, as_arrow=True),
        "col": lambda: aura.read(f["aura"], columns=[col], threads=threads),
        "range": aura_range,
    }
    for comp in ("zstd", "snappy"):
        p = f[f"parquet_{comp}"]
        out[f"parquet_{comp}"] = {
            "full_np": lambda p=p: _arrow_np(pq.read_table(p, use_threads=threads > 1)),
            "full_arrow": lambda p=p: pq.read_table(p, use_threads=threads > 1),
            "col": lambda p=p: pq.read_table(p, columns=[col], use_threads=threads > 1)[col].to_numpy(),
            "range": lambda p=p: _arrow_np(pq.read_table(p, filters=filt, use_threads=threads > 1)),
        }
    for comp in ("lz4", "uncompressed"):
        p = f[f"feather_{comp}"]
        out[f"feather_{comp}"] = {
            "full_np": lambda p=p: _arrow_np(feather.read_table(p, use_threads=threads > 1)),
            "full_arrow": lambda p=p: feather.read_table(p, use_threads=threads > 1),
            "col": lambda p=p: feather.read_table(p, columns=[col], use_threads=threads > 1)[col].to_numpy(),
            "range": lambda p=p: _arrow_np(feather.read_table(p, use_threads=threads > 1).filter(
                (pc.field(filt[0][0]) >= filt[0][2]) & (pc.field(filt[1][0]) <= filt[1][2]))),
        }
    kind = DATASETS[name]["dbn"]
    for key, zst in (("dbn", False), ("dbn_zst", True)):
        if key not in f:
            continue
        p = f[key]
        dcol = "bid_px_00" if kind == "mbp1" else "price"
        lo, hi = m["range_ns"]

        def dbn_range(p: pathlib.Path = p, zst: bool = zst) -> Any:
            rec = _read_dbn(p, kind, zst)
            ts = rec["ts_event"]
            i0, i1 = np.searchsorted(ts, lo, "left"), np.searchsorted(ts, hi, "right")
            return _dbn_columns(rec[i0:i1])

        out[key] = {
            "full_np": lambda p=p, zst=zst: _dbn_columns(_read_dbn(p, kind, zst)),
            "col": lambda p=p, zst=zst: np.ascontiguousarray(_read_dbn(p, kind, zst)[dcol]),
            "range": dbn_range,
        }
    return out


# ----------------------------------------------------------------------------------------------------
# run
# ----------------------------------------------------------------------------------------------------

def _time(fn: Callable[[], Any]) -> float:
    """Process CPU seconds of one call (all threads; steadier than wall time on a busy machine)"""
    c0 = time.process_time()
    r = fn()
    t = time.process_time() - c0
    del r
    return t


def _time2(fn: Callable[[], Any]) -> tuple[float, float]:
    """(process CPU seconds, wall seconds) of one call"""
    c0, t0 = time.process_time(), time.perf_counter()
    r = fn()
    c, t = time.process_time() - c0, time.perf_counter() - t0
    del r
    return c, t


def run(args: argparse.Namespace) -> None:
    data = pathlib.Path(args.data)
    manifest = json.loads((data / "manifest.json").read_text())
    pa.set_cpu_count(args.threads)
    pa.set_io_thread_count(args.threads)
    measures = args.measures
    results: dict[str, Any] = {"threads": args.threads, "repeat": args.repeat, "cpus": sorted(os.sched_getaffinity(0)),
                               "datasets": {}}
    lib = Lib(args.lib)
    for name in args.datasets:
        if name not in manifest:
            continue
        m = manifest[name]
        rd = readers(data, name, m, args.threads)
        core = CoreFile(lib, data / m["files"]["aura"])
        rd["aura"]["c_decode"] = lambda: core.read(args.threads)
        rd["aura"]["c_scan"] = core.scan
        jobs = [(fmt, ms) for fmt in rd for ms in measures + ["c_decode", "c_scan"]
                if ms in rd[fmt] and (ms in measures or (fmt == "aura" and ms.startswith("c_")))]
        if args.formats:
            jobs = [j for j in jobs if j[0] in args.formats]
        for fmt, ms in jobs:  # warm up page cache and lazily built state (dictionaries, thread pools)
            rd[fmt][ms]()
        times: dict[tuple[str, str], list[float]] = {j: [] for j in jobs}
        walls: dict[tuple[str, str], list[float]] = {j: [] for j in jobs}
        for r in range(args.repeat):
            for j in jobs[r % len(jobs):] + jobs[: r % len(jobs)]:
                gc.collect()
                c, w = _time2(rd[j[0]][j[1]])
                times[j].append(c)
                walls[j].append(w)
        core.close()
        res: dict[str, Any] = {}
        for (fmt, ms), ts in times.items():
            # one thread: process CPU time; several: wall time (CPU time adds up the threads)
            med = statistics.median(ts) if args.threads == 1 else statistics.median(walls[(fmt, ms)])
            rows = m["range_rows"] if ms == "range" else m["rows"]
            res.setdefault(fmt, {})[ms] = {"median_s": med, "min_s": min(ts), "cpu_s": ts,
                                           "wall_median_s": statistics.median(walls[(fmt, ms)]),
                                           "rows_per_s": rows / med,
                                           "arrow_mb_per_s": (m["arrow_bytes"] * (rows / m["rows"])) / 1e6 / med}
        results["datasets"][name] = {"rows": m["rows"], "bytes": m["bytes"], "results": res}
        _print_dataset(name, m, res)
    if args.json:
        pathlib.Path(args.json).write_text(json.dumps(results, indent=1))


def _print_dataset(name: str, m: dict[str, Any], res: dict[str, Any]) -> None:
    cols = ["full_np", "full_arrow", "col", "range", "c_decode", "c_scan"]
    print(f"\n## {name}: {m['rows']:,} rows, {m['columns']} columns, Arrow {m['arrow_bytes'] / 1e6:.1f} MB, "
          f"range {m['range_rows']:,} rows")
    print("| format | bytes | " + " | ".join(f"{c} ms (Mrows/s)" for c in cols) + " |")
    print("| :--- | ---: | " + " | ".join("---:" for _ in cols) + " |")
    for fmt, r in res.items():
        cells = []
        for c in cols:
            if c in r:
                cells.append(f"{r[c]['median_s'] * 1e3:.1f} ({r[c]['rows_per_s'] / 1e6:.1f})")
            else:
                cells.append("")
        print(f"| {fmt} | {m['bytes'].get(fmt, 0):,} | " + " | ".join(cells) + " |", flush=True)


def core_ab(args: argparse.Namespace) -> None:
    """Interleaved A/B of C cores: median ms of read_blocks (and scan) per dataset and library."""
    data = pathlib.Path(args.data)
    manifest = json.loads((data / "manifest.json").read_text())
    libs = [Lib(p) for p in args.lib]
    out: dict[str, Any] = {}
    print("| dataset | measure | " + " | ".join(pathlib.Path(L.path).name for L in libs) + " | ratio |")
    print("| :--- | :--- | " + " | ".join("---:" for _ in libs) + " | ---: |")
    for name in args.datasets:
        if name not in manifest:
            continue
        m = manifest[name]
        cfs = [CoreFile(L, data / m["files"]["aura"], as_float=not args.ticks) for L in libs]
        for ms in args.core_measures:
            fns = [(lambda cf=cf: cf.read(args.threads)) if ms == "decode" else cf.scan for cf in cfs]
            for fn in fns:
                fn()
            ts: list[list[float]] = [[] for _ in libs]
            for _ in range(args.repeat):
                for k, fn in enumerate(fns):
                    c, w = _time2(fn)
                    ts[k].append(c if args.threads == 1 else w)
            meds = [statistics.median(t) for t in ts]
            out.setdefault(name, {})[ms] = meds
            print(f"| {name} | {ms} | " + " | ".join(f"{x * 1e3:.2f}" for x in meds) +
                  f" | {meds[-1] / meds[0]:.3f} |", flush=True)
        for cf in cfs:
            cf.close()
    if args.json:
        pathlib.Path(args.json).write_text(json.dumps(out, indent=1))


def columns(args: argparse.Namespace) -> None:
    """C decode time of every column on its own (with what it is predicted from) and of the whole file."""
    data = pathlib.Path(args.data)
    manifest = json.loads((data / "manifest.json").read_text())
    libs = [Lib(p) for p in args.lib] if args.lib else [Lib(None)]
    for name in args.datasets:
        if name not in manifest:
            continue
        m = manifest[name]
        p = data / m["files"]["aura"]
        info = aura.info(p)
        stored = info.get("stored_columns", info["columns"])
        probe = CoreFile(libs[0], p)
        names = [C.AuraColumnC.from_buffer_copy(probe.sc.columns[i]).name.decode() for i in range(probe.ncolumns)]
        probe.close()
        byname = {c["name"]: c for c in stored}
        print(f"\n## {name} ({m['rows']:,} rows)")
        print("| column | predictor | refers_to | bytes | " + " | ".join(f"ms {pathlib.Path(L.path).name}" for L in libs)
              + " | ns/row |")
        print("| :--- | :--- | :--- | ---: | " + " | ".join("---:" for _ in libs) + " | ---: |")
        rows = []
        for i in [None] + list(range(len(names))):
            cfs = [CoreFile(L, p, None if i is None else [i], as_float=not args.ticks) for L in libs]
            for cf in cfs:
                cf.read(args.threads)
            ts: list[list[float]] = [[] for _ in libs]
            for _ in range(args.repeat):
                for k, cf in enumerate(cfs):
                    ts[k].append(_time(lambda cf=cf: cf.read(args.threads)))
            meds = [statistics.median(t) for t in ts]
            n = cfs[0].np_ if (i is None or cfs[0].sc.columns[i].axis == 0) else cfs[0].nc
            for cf in cfs:
                cf.close()
            c = byname.get(names[i], {}) if i is not None else {}
            label = "(all)" if i is None else names[i]
            rows.append(label)
            print(f"| {label} | {c.get('predictor', '')} | {','.join(c.get('refers_to', []))} | "
                  f"{c.get('compressed_bytes', '')} | " + " | ".join(f"{x * 1e3:.2f}" for x in meds) +
                  f" | {meds[-1] * 1e9 / max(n, 1):.2f} |", flush=True)


def rust_scan(args: argparse.Namespace) -> None:
    """The Rust crate's own timing (`aura bench`: ReadBuilder full read and Scanner) on every Aura file."""
    data = pathlib.Path(args.data)
    manifest = json.loads((data / "manifest.json").read_text())
    exe = ROOT / "target" / "release" / "aura"
    for name in args.datasets:
        if name in manifest:
            r = subprocess.run([str(exe), "bench", str(data / manifest[name]["files"]["aura"]), "--threads",
                                str(args.threads)], capture_output=True, text=True)
            print(f"## {name}\n{r.stdout.strip() or r.stderr.strip()}\n", flush=True)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("cmd", choices=["prepare", "run", "core", "columns", "rust"])
    ap.add_argument("--src", default=str(DEFAULT_SRC))
    ap.add_argument("--data", default=str(DEFAULT_DATA))
    ap.add_argument("--datasets", default=",".join(DEFAULT_SETS))
    ap.add_argument("--formats", default="")
    ap.add_argument("--measures", default="full_np,full_arrow,col,range")
    ap.add_argument("--core-measures", default="decode,scan")
    ap.add_argument("--threads", type=int, default=1)
    ap.add_argument("--repeat", type=int, default=7)
    ap.add_argument("--lib", action="append", default=None, help="C core shared library (repeat for A/B)")
    ap.add_argument("--ticks", action="store_true", help="C decode as integer ticks instead of doubles")
    ap.add_argument("--json", default="")
    args = ap.parse_args()
    if args.cmd != "prepare" and any(os.environ.get(k) != v for k, v in WARM_MALLOC.items()):
        os.execve(sys.executable, [sys.executable, *sys.argv], {**os.environ, **WARM_MALLOC})
    args.datasets = [d for d in args.datasets.split(",") if d]
    args.formats = [f for f in args.formats.split(",") if f]
    args.measures = [x for x in args.measures.split(",") if x]
    args.core_measures = [x for x in args.core_measures.split(",") if x]
    if args.cmd == "run" and args.lib:
        args.lib = args.lib[0]
    {"prepare": prepare, "run": run, "core": core_ab, "columns": columns, "rust": rust_scan}[args.cmd](args)


if __name__ == "__main__":
    main()
