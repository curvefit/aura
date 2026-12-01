"""The competitor set of the benchmark: one writer and one set of readers per format, in one place.

Every line is written by one function, read back with its own reader and compared with the source table bit for bit
(`check`) before anything is timed; a format that cannot hold a table, or does not give it back exactly, is recorded
with the reason and is never left out silently. The readers take the file's bytes from RAM where the library allows
it (a `pyarrow.BufferReader`) and otherwise the path of a file that already lives in RAM (`/dev/shm`).

Lines (key: what it is)

    parquet_default       pyarrow's default: snappy, dictionary, 1,048,576 row groups (what people have on disk)
    parquet_zstd19        zstd level 19, otherwise the defaults: the headline Parquet line, the one every "x Parquet" uses
    parquet_zstd19_tuned  zstd 19, 65,536-row groups, byte-stream-split on float columns, dictionary on the others:
                          the best Parquet we found to write with pyarrow: for every column the encoding (dictionary, plain, byte-stream-split for
                          floats, delta for integers and times, delta byte array for text) that gives the smallest zstd-19 file on the first
                          262,144 rows, the trial writes counted in the write time; 65,536-row groups
    parquet_tuned         the same tuning at zstd 3: write-time context, never a headline
    tparquet              tparquet at its strongest documented setting (pcodec level 12, zstd 22 for the other columns)
    csv_gz6, csv_gz9      pyarrow.csv text, gzip level 6 (the default) and 9; read with pyarrow.csv with the types given
    csv_zst19             the same text, zstd level 19
    ipc_zstd19, ipc_none  Arrow IPC (Feather v2) with zstd level 19, and uncompressed (Arrow's in-memory form on disk)
    vortex, vortex_compact  Vortex (`vortex-data`, optional): VortexWriteOptions.default() and .compact()
    orc_zstd              ORC with zstd (pyarrow.orc)
    lance                 Lance (`pylance`, optional) dataset, default settings

DBN lines (dbn, dbn_zst, dbn_zst19) are made in bench/baseline.py where a record mapping exists.
"""

from __future__ import annotations

import gzip
import importlib
import io
import os
import pathlib
import threading
from dataclasses import dataclass, field
from typing import Callable

import numpy as np
import pyarrow as pa
import pyarrow.compute as pc
import pyarrow.csv as pacsv
import pyarrow.parquet as pq

# ---------------------------------------------------------------------------------------------------------------------
# file bytes in RAM

_RAM: dict[str, pa.Buffer] = {}


def ram_buffer(path: str) -> pa.Buffer:
    """The file's bytes, read once (a file that already lives in RAM, so this is a copy, not a disk read)."""
    if path not in _RAM:
        _RAM[path] = pa.py_buffer(pathlib.Path(path).read_bytes())
    return _RAM[path]


def drop_buffers() -> None:
    _RAM.clear()


def file_size(path: pathlib.Path) -> int:
    """Bytes of a file, or of every file below a folder (a Lance dataset is a folder)."""
    if path.is_dir():
        return sum(f.stat().st_size for f in path.rglob("*") if f.is_file())
    return path.stat().st_size


def isolated(fn: Callable) -> Callable:
    """Run `fn` in a forked child and give back its (picklable) result. A library that starts its own runtime threads (Vortex,
    Lance) must never start them in the benchmark process: the timing loops fork, and a child does not inherit threads."""
    import pickle

    def run(*a, **k):
        r, w = os.pipe()
        pid = os.fork()
        if pid == 0:
            os.close(r)
            try:
                msg = ("ok", fn(*a, **k))
            except BaseException as e:  # noqa: BLE001
                msg = ("err", f"{type(e).__name__}: {str(e)[:300]}")
            data = pickle.dumps(msg)
            with os.fdopen(w, "wb") as f:
                f.write(data)
            os._exit(0)
        os.close(w)
        with os.fdopen(r, "rb") as f:
            data = f.read()
        os.waitpid(pid, 0)
        if not data:
            raise RuntimeError("the child process died without a result")
        kind, val = pickle.loads(data)
        if kind == "err":
            raise RuntimeError(val)
        return val
    return run


def available(module: str) -> bool:
    import importlib.util
    return importlib.util.find_spec(module) is not None


# ---------------------------------------------------------------------------------------------------------------------
# writers


def w_parquet_default(t: pa.Table, path) -> None:
    pq.write_table(t, path)


def w_parquet_zstd19(t: pa.Table, path) -> None:
    pq.write_table(t, path, compression="zstd", compression_level=19)


def _trial_size(col: pa.Array, name: str, level: int, dictionary: bool, encoding: str | None) -> int:
    sink = io.BytesIO()
    kw: dict = {"compression": "zstd", "compression_level": level, "use_dictionary": dictionary}
    if encoding:
        kw["column_encoding"] = {name: encoding}
        kw["use_dictionary"] = False
    pq.write_table(pa.table({name: col}), sink, **kw)
    return sink.tell()


TUNE_ROWS = 262144  # the first rows of a table decide each column's encoding: a trial write per candidate, the smallest wins
ROW_GROUP = 65536


def tune_parquet(t: pa.Table, level: int) -> tuple[list[str], dict[str, str], dict[str, str]]:
    """Per column, the encoding that gives the smallest zstd-`level` file on the first TUNE_ROWS rows. Returns the columns that
    keep the dictionary, the explicit encodings of the others, and what each column chose (for the record)."""
    head = t.slice(0, min(t.num_rows, TUNE_ROWS))
    dict_cols: list[str] = []
    enc: dict[str, str] = {}
    chosen: dict[str, str] = {}
    for f in t.schema:
        col = head[f.name].combine_chunks()
        cands: list[tuple[str, bool, str | None]] = [("DICTIONARY", True, None), ("PLAIN", False, "PLAIN")]
        ty = f.type
        if pa.types.is_floating(ty):
            cands.append(("BYTE_STREAM_SPLIT", False, "BYTE_STREAM_SPLIT"))
        elif pa.types.is_integer(ty) or pa.types.is_timestamp(ty) or pa.types.is_date(ty) or pa.types.is_time(ty):
            cands.append(("DELTA_BINARY_PACKED", False, "DELTA_BINARY_PACKED"))
        elif pa.types.is_string(ty) or pa.types.is_large_string(ty) or pa.types.is_binary(ty):
            cands.append(("DELTA_BYTE_ARRAY", False, "DELTA_BYTE_ARRAY"))
        elif pa.types.is_boolean(ty):
            cands = [("DICTIONARY", True, None)]
        best = None
        for name, d, e in cands:
            try:
                size = _trial_size(col, f.name, level, d, e)
            except Exception:  # noqa: BLE001  an encoding the type does not take
                continue
            if best is None or size < best[0]:
                best = (size, name, d, e)
        _, name, d, e = best
        chosen[f.name] = name
        if d:
            dict_cols.append(f.name)
        else:
            enc[f.name] = e
    return dict_cols, enc, chosen


def _tuned(t: pa.Table, path, level: int) -> None:
    dict_cols, enc, _ = tune_parquet(t, level)
    pq.write_table(t, path, compression="zstd", compression_level=level, row_group_size=ROW_GROUP,
                   use_dictionary=dict_cols, column_encoding=enc or None)


def w_parquet_zstd19_tuned(t: pa.Table, path) -> None:
    _tuned(t, path, 19)


def w_parquet_tuned(t: pa.Table, path) -> None:
    _tuned(t, path, 3)


TPARQUET_OPTIONS = {"level": 12, "base": "zstd(22)"}  # pcodec level 0-12 (12 is the strongest); zstd's strongest level


def w_tparquet(t: pa.Table, path) -> None:
    import tparquet
    tparquet.write_table(t, str(path), **TPARQUET_OPTIONS)


def _csv_to(t: pa.Table, sink) -> None:
    pacsv.write_csv(t, sink)


def w_csv_gz(level: int) -> Callable:
    def w(t: pa.Table, path) -> None:
        with gzip.open(path, "wb", compresslevel=level) as f:
            _csv_to(t, f)
    return w


def w_csv_zst19(t: pa.Table, path) -> None:
    import zstandard
    with open(path, "wb") as raw, zstandard.ZstdCompressor(level=19, threads=2).stream_writer(raw) as f:
        _csv_to(t, f)


def w_ipc(compression: str | None, level: int | None = None) -> Callable:
    def w(t: pa.Table, path) -> None:
        codec = pa.Codec(compression, compression_level=level) if compression else None
        opts = pa.ipc.IpcWriteOptions(compression=codec)
        with pa.OSFile(str(path), "wb") as sink, pa.ipc.new_file(sink, t.schema, options=opts) as w_:
            w_.write_table(t)
    return w


def w_vortex(compact: bool) -> Callable:
    def w(t: pa.Table, path) -> None:
        import vortex.io as vio
        opts = vio.VortexWriteOptions.compact() if compact else vio.VortexWriteOptions.default()
        opts.write(t, str(path))
    return w


def w_orc(t: pa.Table, path) -> None:
    import pyarrow.orc as orc
    orc.write_table(t, str(path), compression="zstd")


def w_lance(t: pa.Table, path) -> None:
    import lance
    lance.write_dataset(t, str(path), mode="overwrite")


# ---------------------------------------------------------------------------------------------------------------------
# readers: full(path, mt) -> table; column(path, mt, col) -> table; window(path, mt, ts, lo, hi, ts_type) -> table

def window_bounds(lo, hi, ts_type: pa.DataType, stored: pa.DataType | None = None) -> tuple:
    """The window's bounds as the scalars a filter on the stored time column takes. lo and hi are integers in the
    unit of the source column (ts_type); a format may store the column in another unit (Parquet has no seconds:
    timestamp[s] is stored as timestamp[ms]), and a bound of the wrong unit selects the wrong rows without an
    error, so the bounds are cast to the type the file holds."""
    if not pa.types.is_timestamp(ts_type):
        return lo, hi
    lo_s, hi_s = pa.scalar(lo, ts_type), pa.scalar(hi, ts_type)
    if stored is not None and stored != ts_type:
        lo_s, hi_s = lo_s.cast(stored), hi_s.cast(stored)
    return lo_s, hi_s


def _filter_window(t: pa.Table, ts: str, lo, hi, ts_type: pa.DataType) -> pa.Table:
    """Rows with lo <= ts <= hi, the way a user of a format without pushdown does it: read everything, then filter."""
    col = t[ts]
    lo_s, hi_s = window_bounds(lo, hi, ts_type, col.type)
    return t.filter(pc.and_(pc.greater_equal(col, lo_s), pc.less_equal(col, hi_s)))


def parquet_filters(ts: str, lo: int, hi: int, ts_type: pa.DataType, stored: pa.DataType | None = None) -> list:
    lo_s, hi_s = window_bounds(lo, hi, ts_type, stored)
    return [(ts, ">=", lo_s), (ts, "<=", hi_s)]


def r_parquet(path: str, mt: bool, columns=None, filters=None) -> pa.Table:
    return pq.read_table(pa.BufferReader(ram_buffer(path)), columns=columns, filters=filters, use_threads=mt)


def r_tparquet(path: str, mt: bool, columns=None, filters=None) -> pa.Table:
    import tparquet
    return tparquet.read_table(pa.BufferReader(ram_buffer(path)), columns=columns)


def r_ipc(path: str, mt: bool, columns=None, filters=None) -> pa.Table:
    t = pa.ipc.open_file(pa.BufferReader(ram_buffer(path)), options=pa.ipc.IpcReadOptions(use_threads=mt)).read_all()
    return t.select(columns) if columns else t


_CSV_SCHEMA: dict[str, pa.Schema] = {}


def set_csv_schema(path: str, schema: pa.Schema) -> None:
    _CSV_SCHEMA[path] = schema


def r_csv(codec: str) -> Callable:
    def r(path: str, mt: bool, columns=None, filters=None) -> pa.Table:
        sch = _CSV_SCHEMA[path]
        stream = pa.CompressedInputStream(pa.BufferReader(ram_buffer(path)), codec)
        conv = pacsv.ConvertOptions(column_types=sch, include_columns=columns)
        return pacsv.read_csv(stream, read_options=pacsv.ReadOptions(use_threads=mt), convert_options=conv)
    return r


def r_orc(path: str, mt: bool, columns=None, filters=None) -> pa.Table:
    import pyarrow.orc as orc
    return orc.ORCFile(pa.BufferReader(ram_buffer(path))).read(columns=columns)


_VX_THREADS = {"n": None}


def _vx_threads(mt: bool, n: int) -> None:
    """Vortex's worker threads are process-wide: one for the single-thread rows, `n` for the others."""
    import vortex
    want = n if mt else 1
    if _VX_THREADS["n"] != want:
        vortex.set_worker_threads(want)
        _VX_THREADS["n"] = want


VX_MT = 4


def r_vortex(path: str, mt: bool, columns=None, filters=None) -> pa.Table:
    import vortex
    _vx_threads(mt, VX_MT)
    f = vortex.open(path, memory_map=True)
    kw: dict = {}
    if columns:
        kw["projection"] = list(columns)
    if filters is not None:
        kw["expr"] = filters
    return f.to_arrow(**kw).read_all()


def vortex_range_expr(ts: str, lo: int, hi: int, ts_type: pa.DataType):
    import vortex as vx
    import vortex.expr as ve
    dt = vx.int_(64, nullable=True)
    c = ve.column(ts)
    if pa.types.is_timestamp(ts_type):
        c = ve.ext_storage(c)  # a timestamp is an extension over int64: compare the stored integers
    return ve.and_(ve.gt_eq(c, ve.literal(dt, lo)), ve.lt_eq(c, ve.literal(dt, hi)))


def r_lance(path: str, mt: bool, columns=None, filters=None) -> pa.Table:
    import lance
    return lance.dataset(path).to_table(columns=columns, filter=filters)


@dataclass
class Fmt:
    key: str
    label: str
    ext: str
    writer: Callable
    reader: Callable
    group: str = "table"                   # table: a table format written from the Arrow table
    requires: str | None = None            # module that must import, else the line is skipped with a note
    pushdown: str = "none"                 # window read: "parquet" filters, "vortex" expression, "lance" filter, or "none"
    threads_note: str = ""                 # said in the table notes where the thread count cannot be set
    headline_note: str = ""
    isolate: bool = False                  # run the writer and the exactness read in a child (the library starts runtime threads)
    cast_back: bool = True                 # cast the read table back to the source schema before the exactness check
    tags: list = field(default_factory=list)

    def stored_time_type(self, path, ts: str, ts_type: pa.DataType) -> pa.DataType:
        """The type the file at path holds for time column ts (looked up once, outside the timed read): the
        window's bounds are built in it. Formats that filter after the read take it from the table they read."""
        if not pa.types.is_timestamp(ts_type):
            return ts_type
        if self.pushdown == "parquet":
            return pq.read_schema(path).field(ts).type
        if self.pushdown == "lance":
            import lance
            return lance.dataset(path).schema.field(ts).type
        return ts_type

    def read(self, path, mt: bool, columns=None, window=None):
        """window: (ts, lo, hi, ts_type, stored_type) or None; stored_type from stored_time_type."""
        if window is None:
            return self.reader(path, mt, columns=columns)
        ts, lo, hi, ts_type, stored = window
        if self.pushdown == "parquet":
            return self.reader(path, mt, columns=columns, filters=parquet_filters(ts, lo, hi, ts_type, stored))
        if self.pushdown == "vortex":
            return self.reader(path, mt, columns=columns, filters=vortex_range_expr(ts, lo, hi, ts_type))
        if self.pushdown == "lance":
            lo_s, hi_s = window_bounds(lo, hi, ts_type, stored)
            return self.reader(path, mt, columns=columns, filters=(pc.field(ts) >= lo_s) & (pc.field(ts) <= hi_s))
        return _filter_window(self.reader(path, mt, columns=columns), ts, lo, hi, ts_type)


FORMATS: list[Fmt] = [
    Fmt("parquet_default", "Parquet (pyarrow default, snappy)", ".default.parquet", w_parquet_default, r_parquet, pushdown="parquet"),
    Fmt("parquet_zstd19", "Parquet zstd 19", ".zstd19.parquet", w_parquet_zstd19, r_parquet, pushdown="parquet"),
    Fmt("parquet_zstd19_tuned", "Parquet zstd 19 tuned (per-column encodings by trial, 65,536-row groups)", ".zstd19-tuned.parquet", w_parquet_zstd19_tuned, r_parquet, pushdown="parquet"),
    Fmt("parquet_tuned", "Parquet zstd 3 tuned (write-time context)", ".tuned.parquet", w_parquet_tuned, r_parquet, pushdown="parquet"),
    Fmt("tparquet", "tparquet (level 12, zstd 22)", ".tpq.parquet", w_tparquet, r_tparquet, requires="tparquet"),
    Fmt("csv_gz6", "CSV.gz (6)", ".csv6.gz", w_csv_gz(6), r_csv("gzip"), cast_back=False),
    Fmt("csv_gz9", "CSV.gz (9)", ".csv9.gz", w_csv_gz(9), r_csv("gzip"), cast_back=False),
    Fmt("csv_zst19", "CSV.zst (19)", ".csv.zst", w_csv_zst19, r_csv("zstd"), requires="zstandard", cast_back=False),
    Fmt("ipc_zstd19", "Arrow IPC zstd 19", ".zstd19.arrow", w_ipc("zstd", 19), r_ipc),
    Fmt("ipc_none", "Arrow IPC (uncompressed)", ".arrow", w_ipc(None), r_ipc),
    Fmt("vortex", "Vortex", ".vortex", w_vortex(False), r_vortex, requires="vortex", pushdown="vortex", isolate=True,
        threads_note="worker threads set with vortex.set_worker_threads (1 or 4)"),
    Fmt("vortex_compact", "Vortex compact", ".compact.vortex", w_vortex(True), r_vortex, requires="vortex", pushdown="vortex", isolate=True,
        threads_note="worker threads set with vortex.set_worker_threads (1 or 4)"),
    Fmt("orc_zstd", "ORC zstd", ".orc", w_orc, r_orc),
    Fmt("lance", "Lance", ".lance", w_lance, r_lance, requires="lance", pushdown="lance", isolate=True,
        threads_note="the thread count of Lance cannot be set: CPU time is the one-thread figure"),
]
BY_KEY = {f.key: f for f in FORMATS}


def fix_types(t: pa.Table, schema: pa.Schema) -> pa.Table:
    """Cast what a format returns back to the source's types where the types are equivalent (string views, timestamp units,
    nullable flags); a cast that would lose data raises, so it can never hide a difference."""
    cols = []
    for f in schema:
        a = t[f.name]
        cols.append(a if a.type == f.type else a.cast(f.type))
    return pa.table(cols, names=schema.names)


def csv_schema(t: pa.Table) -> pa.Schema:
    """Types handed to pyarrow.csv at read time (so the read is fair: no inference)."""
    return t.schema
