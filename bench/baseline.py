"""Writers, loaders, readers and timers of the benchmark: Aura against Parquet, DBN and tparquet on the files of a
JSON set. bench/run.py is the driver; this module is its library (no command line of its own).

A set file is {"files": [entry, ...]} (see bench/sets/public.json). Entry keys: id, type, path (relative to
$AURA_BENCH_DATA unless absolute), loader, limit_rows, row_groups, aura_api ("write" | "write_book"), book
({"depth_full": K} for order books), feed (order-book column roles, bench/bookfeed.py), dbn (a field mapping,
below) and `rows` (informational). Loaders: public:<name> (bench/datasets.py), tardis, parquet, nyse_trades,
nyse_bbo; `--plugin FILE.py` of run.py registers more (a dict named LOADERS: name -> function(entry, root) -> Table).

DBN mapping: {"kind": "trades" | "mbp1", "ts", "ts_recv", "price", "size", "side", "buy_value", "seq",
"symbol", "bid_px", "ask_px", "bid_sz", "ask_sz", "ts_unit", "price_mul"}. Float columns are stored as
fixed-point integers (prices at 1e-9, sizes at the smallest power of ten that is exact), integer columns
as they are; a value that does not fit is an error recorded for that file. Columns without a DBN field
are listed as dropped; a 32-bit sequence that overflows keeps its low 32 bits (recorded as lossy).
"""

from __future__ import annotations

import gc
import gzip
import json
import os
import pathlib
import platform
import statistics
import subprocess
import sys
import time
import traceback

import numpy as np
import pyarrow as pa
import pyarrow.compute as pc
import pyarrow.csv as pacsv
import pyarrow.parquet as pq

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parent
sys.path.insert(0, str(REPO / "python"))
sys.path.insert(0, str(HERE))

import aura  # noqa: E402
import bookfeed  # noqa: E402
import fmtset  # noqa: E402
import common  # noqa: E402
import machine  # noqa: E402
import perf  # noqa: E402  (same_table, load_nyse, window helpers)

DATA_ROOT = pathlib.Path(os.environ.get("AURA_BENCH_DATA", "./data"))  # the datasets folder, read-only
REPS = 5

# ------------------------------------------------------------------------------------------------
# Loaders


def _resolve(entry: dict, root: pathlib.Path) -> pathlib.Path:
    p = pathlib.Path(entry["path"])
    return p if p.is_absolute() else root / p


def load_tardis(entry: dict, root: pathlib.Path) -> pa.Table:
    """Tardis.dev CSV: `*timestamp` columns are microseconds since the epoch, exchange/symbol/id/side are
    text, is_snapshot is boolean text, every other column a number. Optional limit on the first rows."""
    path = _resolve(entry, root)
    with gzip.open(path, "rt") as f:
        names = f.readline().strip().split(",")
    text = {"exchange", "symbol", "id", "side"}

    def typ(n: str) -> pa.DataType:
        if n in text:
            return pa.string()
        if n == "is_snapshot":
            return pa.bool_()
        return pa.int64() if n.endswith("timestamp") else pa.float64()

    opts = pacsv.ConvertOptions(column_types={n: typ(n) for n in names})
    limit = entry.get("limit_rows")
    if limit is None:
        t = pacsv.read_csv(path, convert_options=opts)
    else:
        rd = pacsv.open_csv(path, convert_options=opts, read_options=pacsv.ReadOptions(block_size=8 << 20))
        batches, n = [], 0
        for b in rd:
            batches.append(b)
            n += b.num_rows
            if n >= limit:
                break
        rd.close()
        t = pa.Table.from_batches(batches).slice(0, limit)
    cols = [t[n].cast(pa.timestamp("us", tz="UTC")) if n.endswith("timestamp") else t[n] for n in names]
    return pa.table(cols, names=names).combine_chunks()


def load_parquet(entry: dict, root: pathlib.Path) -> pa.Table:
    f = pq.ParquetFile(_resolve(entry, root))
    rgs = entry.get("row_groups")
    t = f.read_row_groups(rgs) if rgs is not None else f.read()
    if entry.get("limit_rows"):
        t = t.slice(0, entry["limit_rows"])
    return t.combine_chunks()


def load_public(entry: dict, root: pathlib.Path) -> pa.Table:
    sys.path.insert(0, str(HERE))
    import datasets
    name = entry["loader"].split(":", 1)[1]
    return datasets.LOADERS[name](root).combine_chunks()  # not datasets.load(): it writes a cache into root


LOADERS = {
    "tardis": load_tardis,
    "parquet": load_parquet,
    "nyse_trades": lambda e, r: common.load_nyse(_resolve(e, r), "220", common.NYSE_TRADES).combine_chunks(),
    "nyse_bbo": lambda e, r: common.load_nyse(_resolve(e, r), "140", common.NYSE_BBO).combine_chunks(),
}


def load_source(entry: dict, root: pathlib.Path) -> pa.Table:
    name = entry["loader"]
    fn = load_public if name.startswith("public:") else LOADERS[name]
    t = fn(entry, root)
    if entry.get("limit_rows") and t.num_rows > entry["limit_rows"]:
        t = t.slice(0, entry["limit_rows"]).combine_chunks()
    return t


# ------------------------------------------------------------------------------------------------
# DBN (generic field mapping, see the module doc)

HD = [("length", "u1"), ("rtype", "u1"), ("publisher_id", "<u2"), ("instrument_id", "<u4"), ("ts_event", "<u8")]
BODY = [("price", "<i8"), ("size", "<u4"), ("action", "u1"), ("side", "u1"), ("flags", "u1"), ("depth", "u1"),
        ("ts_recv", "<u8"), ("ts_in_delta", "<i4"), ("sequence", "<u4")]
DBN_DTYPE = {
    "trades": np.dtype(HD + BODY),
    "mbp1": np.dtype(HD + BODY + [("bid_px_00", "<i8"), ("ask_px_00", "<i8"), ("bid_sz_00", "<u4"),
                                  ("ask_sz_00", "<u4"), ("bid_ct_00", "<u4"), ("ask_ct_00", "<u4")]),
}
DBN_DTYPE["mbo"] = bookfeed.MBO  # order-by-order records of the book files (bench/bookfeed.py)
UNDEF_PRICE = np.iinfo(np.int64).max
UNDEF_TS = np.iinfo(np.uint64).max


def _np(col, dtype=None) -> np.ndarray:
    a = col.combine_chunks() if isinstance(col, pa.ChunkedArray) else col
    v = a.to_numpy(zero_copy_only=False)
    return v if dtype is None else v.astype(dtype)


def _ts_ns(col, unit_name: str | None) -> np.ndarray:
    a = col.combine_chunks() if isinstance(col, pa.ChunkedArray) else col
    if pa.types.is_timestamp(a.type):
        unit = a.type.unit
    else:
        unit = unit_name or "ms"
    v = a.cast(pa.int64()).to_numpy(zero_copy_only=False).astype(np.int64)
    return (v * {"s": 10 ** 9, "ms": 10 ** 6, "us": 10 ** 3, "ns": 1}[unit]).astype(np.uint64)


def _fixed(col, scale: float | None, what: str, bits: str) -> np.ndarray:
    """Column as exact integers. scale None: smallest power of ten that is exact (floats), ints as they are."""
    a = col.combine_chunks() if isinstance(col, pa.ChunkedArray) else col
    if pa.types.is_integer(a.type):
        v = a.fill_null(0).to_numpy(zero_copy_only=False).astype(np.int64)
        q = v if scale is None else v * int(scale)
    else:
        v = a.fill_null(0).to_numpy(zero_copy_only=False).astype(np.float64)
        if scale is None:
            for k in range(0, 10):
                if np.array_equal(np.round(v * 10.0 ** k) / 10.0 ** k, v):
                    scale = 10.0 ** k
                    break
            else:
                raise ValueError(f"{what}: not an exact decimal up to 9 places")
        q = np.round(v * scale)
        if not np.array_equal(q / scale, v):
            raise ValueError(f"{what}: not exact at scale {scale}")
        q = q.astype(np.int64)
    info = np.iinfo(bits)
    if q.size and (q.min() < info.min or q.max() > info.max):
        raise ValueError(f"{what}: does not fit {bits}")
    return q.astype(bits)


def to_dbn(t: pa.Table, spec: dict) -> tuple[np.ndarray, list[str], list[str]]:
    kind = spec["kind"]
    if kind == "passthrough":  # the table is DBN records already: one column per record field
        rec = np.zeros(t.num_rows, DBN_DTYPE["mbp1"])
        for name in rec.dtype.names:
            rec[name] = _np(t[name])
        return rec, [], []
    rec = np.zeros(t.num_rows, DBN_DTYPE[kind])
    rec["length"] = DBN_DTYPE[kind].itemsize // 4
    rec["rtype"] = 0 if kind == "trades" else 1
    rec["publisher_id"] = 1
    rec["instrument_id"] = 1
    rec["price"] = UNDEF_PRICE
    rec["ts_recv"] = UNDEF_TS
    rec["side"] = ord("N")
    rec["action"] = ord("T" if kind == "trades" else "A")
    used: set[str] = set()
    lossy: list[str] = []
    rec["ts_event"] = _ts_ns(t[spec["ts"]], spec.get("ts_unit"))
    used.add(spec["ts"])
    if spec.get("ts_recv"):
        rec["ts_recv"] = _ts_ns(t[spec["ts_recv"]], spec.get("ts_unit"))
        used.add(spec["ts_recv"])
    if spec.get("symbol"):
        sym = t[spec["symbol"]].combine_chunks()
        if pa.types.is_dictionary(sym.type):
            sym = sym.cast(sym.type.value_type)
        uniq = pc.unique(sym).sort()
        rec["instrument_id"] = pc.index_in(sym, value_set=uniq).to_numpy() + 1
        used.add(spec["symbol"])
    if spec.get("seq"):
        col = t[spec["seq"]]
        if pa.types.is_string(col.type):
            col = pc.cast(col, pa.int64())
        v = _np(col, np.int64)
        v = v - v.min() if v.min() > 0 else v
        if v.min() < 0 or v.max() > np.iinfo(np.uint32).max:
            lossy.append(f"{spec['seq']} (kept modulo 2^32)")
            v = v.astype(np.uint64) & np.uint64(0xFFFFFFFF)
        rec["sequence"] = v
        used.add(spec["seq"])
    if kind == "trades":
        rec["price"] = _fixed(t[spec["price"]], spec.get("price_mul", 1e9) if not pa.types.is_integer(
            t.schema.field(spec["price"]).type) else spec.get("price_mul", 1), spec["price"], "<i8")
        rec["size"] = _fixed(t[spec["size"]], spec.get("size_mul"), spec["size"], "<u4")
        used |= {spec["price"], spec["size"]}
        if spec.get("side"):
            sc = t[spec["side"]].combine_chunks()
            if pa.types.is_boolean(sc.type):
                buy = sc.to_numpy(zero_copy_only=False)
                if not spec.get("buy_value", True):
                    buy = ~buy
            else:
                buy = pc.equal(sc, spec["buy_value"]).to_numpy(zero_copy_only=False)
            rec["side"] = np.where(buy, ord("B"), ord("A"))
            used.add(spec["side"])
    else:
        for s in ("bid", "ask"):
            ptype = t.schema.field(spec[f"{s}_px"]).type
            pmul = spec.get("price_mul", 1 if pa.types.is_integer(ptype) else 1e9)
            rec[f"{s}_px_00"] = _fixed(t[spec[f"{s}_px"]], pmul, spec[f"{s}_px"], "<i8")
            rec[f"{s}_sz_00"] = _fixed(t[spec[f"{s}_sz"]], spec.get("size_mul"), spec[f"{s}_sz"], "<u4")
            used |= {spec[f"{s}_px"], spec[f"{s}_sz"]}
    return rec, [c for c in t.column_names if c not in used], lossy


def write_dbn(rec: np.ndarray, kind: str, path: pathlib.Path, zst: pathlib.Path) -> None:
    import databento_dbn as dbn
    meta = dbn.Metadata(dataset="BENCH.SET", start=int(rec["ts_event"].min()), end=int(rec["ts_event"].max()) + 1,
                        stype_in=dbn.SType.INSTRUMENT_ID, stype_out=dbn.SType.INSTRUMENT_ID,
                        schema=dbn.Schema.TRADES if kind == "trades" else dbn.Schema.MBP_1)
    raw = bytes(meta.encode()) + rec.tobytes()
    path.write_bytes(raw)
    with open(zst, "wb") as f:
        tc = dbn.Transcoder(f, dbn.Encoding.DBN, dbn.Compression.ZSTD, has_metadata=True)
        tc.write(raw)
        tc.finish()
    dec = dbn.DBNDecoder()
    dec.write(raw[: len(raw) - rec.nbytes + 1000 * rec.itemsize])
    got = [r for r in dec.decode() if not isinstance(r, dbn.Metadata)]
    assert len(got) == min(1000, len(rec)) and got[-1].ts_event == int(rec["ts_event"][len(got) - 1])


def dbn_records(buf, dtype: np.dtype) -> np.ndarray:
    assert bytes(buf[:3]) == b"DBN"
    return np.frombuffer(buf, dtype, offset=8 + int.from_bytes(bytes(buf[4:8]), "little"))


def read_dbn_zst(path, dtype) -> np.ndarray:
    with pa.input_stream(str(path), compression="zstd") as f:
        return dbn_records(f.read(), dtype)


def read_dbn(path, dtype) -> np.ndarray:
    with open(path, "rb") as f:
        return dbn_records(f.read(), dtype)


# ------------------------------------------------------------------------------------------------
# Writers


def write_aura(api: str, path, table: pa.Table, entry: dict | None = None) -> None:
    """THE one place the harness writes an Aura file: `api` is the set entry's "aura_api" ("write" or
    "write_book"), always with the library's defaults (a wide snapshot table: plain level columns, no fold
    opt-in). An update book written with write_book states its roles
    (time, side, price, quantity, snapshot flag) from the entry's feed roles (bench/bookfeed.py), so the depth
    and replay views never rest on what the writer would find. When the order-book write call changes (its name
    or its arguments), this is the only function to edit."""
    import bookfeed

    spec = bookfeed.spec_for(entry) if entry is not None and api == "write_book" else None
    if spec is None:
        getattr(aura, api)(path, table)
    elif spec["kind"] == "wide":  # a wide snapshot table: the default (plain level columns), the line shown
        aura.write(path, table)
    else:
        side_kind, side_col = spec["side"][0], spec["side"][1]
        kw = {"ts": spec["ts"], "side": side_col, "price": spec["price"], "qty": spec["qty"],
              "snapshot": spec["snap"] if spec.get("snap") else False}
        if side_kind == "bool_bid":  # True = bid
            kw["side_values"] = (True, False)
        aura.write_book(path, table, **kw)


def write_aura_folded(path, table: pa.Table, entry: dict) -> None:
    """The opt-in book form of a wide snapshot table (Python fold=True): smaller, slower to read; the replay and depth views need it."""
    import bookfeed

    spec = bookfeed.spec_for(entry)
    assert spec is not None and spec["kind"] == "wide"
    aura.write(path, table, fold=True)


def timed_once(fn) -> float:
    gc.collect()
    t0 = time.perf_counter()
    fn()
    return time.perf_counter() - t0


def write_timed(fn) -> tuple[float, list[float]]:
    """Seconds of a write: median of 3 when the first run is under 5 s, else that single run."""
    runs = [timed_once(fn)]
    if runs[0] < 5:
        runs += [timed_once(fn) for _ in range(2)]
    return statistics.median(runs), runs


# ------------------------------------------------------------------------------------------------
# Environment


def sh(cmd: list[str], cwd=None) -> str:
    try:
        return subprocess.run(cmd, capture_output=True, text=True, cwd=cwd, timeout=60).stdout.strip()
    except Exception as e:  # noqa: BLE001
        return f"n/a ({e})"


def environment() -> dict:
    import importlib.metadata as md

    def ver(name: str) -> str:
        try:
            return md.version(name)
        except Exception:  # noqa: BLE001
            return "not installed"

    tp_commit = os.environ.get("TPARQUET_COMMIT", "n/a")
    cpu = next((line.split(":", 1)[1].strip() for line in open("/proc/cpuinfo") if line.startswith("model name")), "?")
    mem = next((line.split(":", 1)[1].strip() for line in open("/proc/meminfo") if line.startswith("MemTotal")), "?")
    return {"git_commit": sh(["git", "rev-parse", "HEAD"], REPO), "git_dirty": bool(sh(["git", "status", "--short", "--", "python", "csrc", "src"], REPO)),
            "cpu": cpu, "cores": os.cpu_count(), "mem_total": mem, "kernel": platform.release(),
            "python": sys.version.split()[0], "pyarrow": pa.__version__, "numpy": np.__version__,
            "databento_dbn": ver("databento-dbn"), "tparquet": ver("tparquet"), "tparquet_commit": tp_commit,
            "aura_data_root": str(DATA_ROOT), "files_on": "tmpfs (/dev/shm, RAM); page cache warm",
            "loadavg_start": os.getloadavg(), "date": time.strftime("%Y-%m-%d %H:%M:%S"), "argv": sys.argv}


# ------------------------------------------------------------------------------------------------
# Prepare


def single_column(t: pa.Table, ts: str | None) -> str:
    """The column used for single-column reads: the first float64 column, else the first integer column that is not the time column, else the first column."""
    for f in t.schema:
        if f.name != ts and pa.types.is_float64(f.type):
            return f.name
    for f in t.schema:
        if f.name != ts and pa.types.is_integer(f.type):
            return f.name
    return t.column_names[0]


def prepare_one(entry: dict, root: pathlib.Path, scratch: pathlib.Path, plugin_loaders: dict) -> dict:
    fid = entry["id"]
    LOADERS.update(plugin_loaders)
    d = scratch / fid
    d.mkdir(parents=True, exist_ok=True)
    res: dict = {"id": fid, "type": entry["type"], "path": entry["path"], "limit_rows": entry.get("limit_rows"),
                 "row_groups": entry.get("row_groups"), "formats": {}}
    print(f"[{fid}] loading", flush=True)
    t0 = time.perf_counter()
    t = load_source(entry, root)
    res["load_s"] = time.perf_counter() - t0
    res.update(rows=t.num_rows, columns=t.num_columns, arrow_bytes=t.nbytes,
               schema={f.name: str(f.type) for f in t.schema})
    print(f"[{fid}] {t.num_rows:,} rows x {t.num_columns} cols, arrow {t.nbytes:,} B, loaded in {res['load_s']:.1f} s", flush=True)

    def fmt(name: str, path: pathlib.Path, writer, extra_check=None) -> None:
        r: dict = {"file": str(path)}
        res["formats"][name] = r
        try:
            med, runs = write_timed(lambda: writer(t, path))
            r.update(bytes=fmtset.file_size(path), write_s=med, write_runs_s=runs)
            if extra_check:
                bad = extra_check()
                r["exact"] = not bad
                if bad:
                    r["mismatch"] = bad
            print(f"[{fid}] {name}: {r['bytes']:,} B, write {med:.2f} s" + ("" if r.get("exact", True) else f"  ROUND TRIP DIFFERS {r['mismatch']}"), flush=True)
        except Exception as e:  # noqa: BLE001
            r["error"] = f"{type(e).__name__}: {e}"
            r["traceback"] = traceback.format_exc()[-1500:]
            print(f"[{fid}] {name}: FAILED {r['error']}", flush=True)

    # Aura
    api = entry.get("aura_api", "write")
    ap = d / f"{fid}.aura"
    res["aura_api"] = f"aura.{api}(path, table)"
    fmt("aura", ap, lambda tb, p: write_aura(api, p, tb, entry),
        lambda: common.same_table(t, aura.read(ap, as_arrow=True, threads=1)))
    import bookfeed as _bf
    _spec = _bf.spec_for(entry)
    if _spec is not None and _spec["kind"] == "wide" and "bytes" in res["formats"]["aura"]:
        # the opt-in book form of a snapshot table: a second, labelled Aura line (the default line above stays the main one)
        fp_ = d / f"{fid}.fold.aura"
        fmt("aura_fold", fp_, lambda tb, p: write_aura_folded(p, tb, entry),
            lambda: common.same_table(t, aura.read(fp_, as_arrow=True, threads=1)))
        if "bytes" in res["formats"]["aura_fold"]:
            res["formats"]["aura_fold"]["label"] = "Aura, book form (opt-in)"
    ts = None
    if "bytes" in res["formats"]["aura"]:
        info = aura.info(ap)
        ts = info.get("time_column")
        res["aura_info"] = {k: info[k] for k in ("rows", "time_column") if k in info}
    res["time_column"] = ts
    res["column"] = single_column(t, ts)
    if ts is not None:
        lo, hi, n = common.window(t, ts)
        res["window"] = {"column": ts, "lo": lo, "hi": hi, "rows": n}
    # the competitor set (bench/fmtset.py): every line written by its own function and read back exactly before it is timed
    res["arrow_schema_ipc"] = t.schema.serialize().to_pybytes().hex()
    for f in fmtset.FORMATS:
        if f.requires and not fmtset.available(f.requires):
            res["formats"][f.key] = {"na": f"{f.requires} is not installed"}
            print(f"[{fid}] {f.key}: skipped, {f.requires} is not installed", flush=True)
            continue
        fp = d / f"{fid}{f.ext}"
        fmtset.set_csv_schema(str(fp), t.schema)

        def chk(f=f, fp=fp) -> list[str]:
            back = f.read(str(fp), False)
            try:
                back = fmtset.fix_types(back, t.schema)
            except Exception as ex:  # noqa: BLE001  a cast that would lose data is a difference, not an error
                return [f"types ({type(ex).__name__}: {str(ex)[:80]})"]
            return common.same_table(t, back) if back.column_names == t.column_names else [f"column order {back.column_names}"]
        fmt(f.key, fp, fmtset.isolated(f.writer) if f.isolate else f.writer, fmtset.isolated(chk) if f.isolate else chk)
        if "bytes" in res["formats"][f.key]:
            res["formats"][f.key]["label"] = f.label
    # DBN
    spec = entry.get("dbn")
    if spec:
        try:
            rec, dropped, lossy = to_dbn(t, spec)
            dp, dz = d / f"{fid}.dbn", d / f"{fid}.dbn.zst"
            t1 = time.perf_counter()
            write_dbn(rec, "mbp1" if spec["kind"] == "passthrough" else spec["kind"], dp, dz)
            wt = time.perf_counter() - t1
            note = {"dbn_kind": "mbp1" if spec["kind"] == "passthrough" else spec["kind"], "dropped_columns": dropped, "lossy": lossy}
            res["dbn_note"] = note
            res["formats"]["dbn"] = {"file": str(dp), "bytes": dp.stat().st_size, "write_s": wt}
            res["formats"]["dbn_zst"] = {"file": str(dz), "bytes": dz.stat().st_size, "write_s": wt,
                                         "note": "write time covers both files (records + zstd transcode)"}
            import zstandard
            d19 = d / f"{fid}.dbn.19.zst"
            t2 = time.perf_counter()
            with open(d19, "wb") as raw19, zstandard.ZstdCompressor(level=19, threads=2).stream_writer(raw19) as zf:
                zf.write(dp.read_bytes())  # the same bytes as the .dbn file: metadata header and records
            w19 = time.perf_counter() - t2
            res["formats"]["dbn_zst19"] = {"file": str(d19), "bytes": d19.stat().st_size, "write_s": w19,
                                            "note": "zstd level 19 by the zstandard library over the raw DBN bytes; databento's encoder uses the zstd library's default level"}
            print(f"[{fid}] dbn: {dp.stat().st_size:,} B, dbn.zst {dz.stat().st_size:,} B, zst19 {d19.stat().st_size:,} B, dropped {dropped}, lossy {lossy}", flush=True)
            del rec
        except Exception as e:  # noqa: BLE001
            res["formats"]["dbn"] = {"error": f"{type(e).__name__}: {e}"}
            print(f"[{fid}] dbn: FAILED {e}", flush=True)
    else:
        res["formats"]["dbn"] = {"na": "no DBN schema for this data"}
    if entry.get("book"):
        res["book"] = entry["book"]
    return res


# ------------------------------------------------------------------------------------------------
# Timing


READ_LIMIT_S = 900  # no single timed read may block the run: it is killed after this long


def _child_clock(reads: dict, names: list, reps: int, wall_main: bool, post, wfd: int, counters: bool) -> None:
    """Body of the forked child: the interleaved timing loop, one progress message per read."""
    def send(msg: str) -> None:
        os.write(wfd, (msg + "\n").encode())

    out: dict = {}
    live = []
    for n in names:  # warm-up
        send(f"S {n}")
        try:
            x = reads[n]()
            out[n] = {"post": post(x)} if post and not isinstance(x, BaseException) else {}
            del x
            live.append(n)
        except Exception as e:  # noqa: BLE001
            out[n] = {"error": f"{type(e).__name__}: {e}"}
        send("E")
    cpu = {n: [] for n in live}
    wall = {n: [] for n in live}
    ctr = perf.Counters() if counters else None
    hw = {n: [] for n in live}
    th = {n: [] for n in live}
    for r in range(reps):
        for n in live[r % max(1, len(live)):] + live[: r % max(1, len(live))]:
            gc.collect()
            send(f"S {n}")
            c0, t0, h0 = time.process_time(), time.perf_counter(), time.thread_time()
            if ctr and ctr.ok:
                ctr.start()
            x = reads[n]()
            if ctr and ctr.ok:
                hw[n].append(ctr.stop())
            wall[n].append(time.perf_counter() - t0)
            cpu[n].append(time.process_time() - c0)
            th[n].append(time.thread_time() - h0)
            send("E")
            del x
    for n in live:
        out[n].update({"median_s": statistics.median(wall[n] if wall_main else cpu[n]),
                       "clock": "wall" if wall_main else "cpu", "cpu_median_s": statistics.median(cpu[n]),
                       "wall_median_s": statistics.median(wall[n]), "cpu_s": cpu[n], "wall_s": wall[n]})
        if hw[n] and all(hw[n]):  # user-space counters of the measuring thread (single-thread rows only)
            out[n]["counters"] = {k: statistics.median(h[k] for h in hw[n]) for k in hw[n][0]}
            # the counters see the calling thread only: complete when it did (nearly) all of the process's CPU work
            out[n]["counters"]["complete"] = statistics.median(th[n]) >= 0.9 * statistics.median(cpu[n])
    send("R " + json.dumps(out))


def _run_child(reads: dict, names: list, reps: int, wall_main: bool, post, limit: float, counters: bool):
    """Run the timing loop in a forked child. Returns (result, None) or (None, name of the read that
    did not finish within `limit` seconds; the child is killed)."""
    import select
    rfd, wfd = os.pipe()
    sys.stdout.flush()
    pid = os.fork()
    if pid == 0:  # child
        code = 0
        try:
            os.close(rfd)
            _child_clock(reads, names, reps, wall_main, post, wfd, counters)
        except BaseException:  # noqa: BLE001
            traceback.print_exc()
            code = 1
        os._exit(code)
    os.close(wfd)
    buf, current, result = b"", None, None
    while result is None:
        ready, _, _ = select.select([rfd], [], [], limit)
        if not ready:
            os.kill(pid, 9)
            os.waitpid(pid, 0)
            os.close(rfd)
            return None, current
        chunk = os.read(rfd, 1 << 20)
        if not chunk:
            break
        buf += chunk
        while b"\n" in buf:
            line, buf = buf.split(b"\n", 1)
            msg = line.decode()
            if msg.startswith("S "):
                current = msg[2:]
            elif msg == "E":
                current = None
            elif msg.startswith("R "):
                result = json.loads(msg[2:])
    os.close(rfd)
    os.waitpid(pid, 0)
    if result is None:
        raise RuntimeError(f"timing child exited without a result (last read: {current})")
    return result, None


def clock_reads(reads: dict, reps: int, wall_main: bool, post=None, limit: float = READ_LIMIT_S) -> dict:
    counters = not wall_main  # one thread: wall_main is False
    """Interleaved, rotating order; warm-up first. Keeps CPU and wall seconds of every run. The loop runs in
    a child process; a read that takes longer than `limit` seconds is killed and recorded as an error and
    the other formats are timed again without it."""
    dead: dict = {}
    names = list(reads)
    while names:
        res, bad = _run_child(reads, names, reps, wall_main, post, limit, counters)
        if bad is None:
            res.update(dead)
            return res
        dead[bad] = {"error": f"did not finish in {int(limit)} s"}
        print(f"      TIMEOUT: {bad} did not finish in {int(limit)} s, killed; continuing without it", flush=True)
        names = [n for n in names if n != bad]
    return dead


def check_same_rows(results: dict, what: str, per_row: dict | None = None, source_rows: int | None = None) -> dict:
    """Every format's read of the same selection must return as many rows as Aura's. Aura's count is the
    reference; an Aura count that differs from the source's (source_rows) stops the run, because then the reference
    itself is wrong. Another format with a different count is marked invalid for this cell: a time for a read that
    returned other rows (a filter built in the wrong unit returns none, quickly; a slice of an unsorted time column
    returns too many) is not a result. Its timing moves to "dropped_timing", so no table shows it, both counts are
    kept and a line is printed; the run goes on. Returns {format: entry} of the formats marked invalid.
    per_row: formats whose unit is not the table's row, with their records per table row (DBN of a wide snapshot
    table holds one record per level, 51 for 25 levels a side and the clear): such a format must return that
    multiple. None for a format: its records per row are not constant, so only a lower bound holds (every row is
    at least one record): fewer records than Aura's rows is invalid."""
    per_row = per_row or {}
    rows = {k: v["rows"] for k, v in results.items() if isinstance(v, dict) and "rows" in v}
    ref = next((rows[k] for k in ("aura", "aura_fold") if k in rows), None)
    if ref is None:
        return {}
    for k in ("aura", "aura_fold"):
        if k in rows and source_rows is not None and rows[k] != source_rows:
            raise SystemExit(f"bench: the {what}: {k} returned {rows[k]:,} rows, the source holds {source_rows:,} in that "
                             "selection. Aura's read is the reference and is wrong; the run stops here.")
    bad: dict = {}
    for k, n in rows.items():
        if k in ("aura", "aura_fold"):
            continue
        if k in per_row and per_row[k] is None:
            if n >= ref:
                continue
            expected = f"at least {ref:,}: one record or more per row"
        elif n == ref * per_row.get(k, 1):
            continue
        else:
            expected = f"{ref * per_row.get(k, 1):,}" + (f": {per_row[k]} records per row" if k in per_row else "")
        v = results[k]
        timing = {t: v.pop(t) for t in ("median_s", "clock", "cpu_median_s", "wall_median_s", "cpu_s", "wall_s") if t in v}
        v["invalid"] = {"rows": n, "aura_rows": ref, "expected": expected}
        v["dropped_timing"] = timing
        v["error"] = f"invalid: returned {n:,} rows, expected {expected}"
        bad[k] = v
        print(f"      INVALID: {what}: {k} returned {n:,} rows, Aura {ref:,} (expected {expected}); its time is "
              "dropped from every table, the run goes on", flush=True)
    return bad


def dbn_records_per_row(res: dict) -> dict:
    """The records a DBN file holds per table row, for check_same_rows: {} when it is one (trades, quotes, update
    books), the whole number when every row became the same number of records, None when the number varies."""
    nrec, nrow = res.get("dbn_records"), res.get("rows")
    if not nrec or not nrow or nrec == nrow:
        return {}
    per = nrec // nrow if nrec % nrow == 0 else None
    return {k: per for k in ("dbn", "dbn_zst", "dbn_zst19")}


def window_rows_tparquet(path: str, ts: str, lo: int, hi: int) -> pa.Table:
    """tparquet has no predicate pushdown: read the time column, pick the row groups that hold the window,
    read those, filter."""
    import tparquet
    pf = tparquet.ParquetFile(path)
    tcol = tparquet.read_table(path, columns=[ts])[ts].combine_chunks()
    v = tcol.cast(pa.int64()).to_numpy(zero_copy_only=False) if pa.types.is_timestamp(tcol.type) else tcol.to_numpy(zero_copy_only=False)
    idx = np.nonzero((v >= lo) & (v <= hi))[0]
    if len(idx) == 0:
        return pa.table({})
    sizes = [pf.metadata.row_group(i).num_rows for i in range(pf.num_row_groups)] if hasattr(pf.metadata, "row_group") else None
    if sizes is None:
        t = tparquet.read_table(path)
        return t.slice(int(idx[0]), int(idx[-1] - idx[0] + 1))
    starts = np.concatenate([[0], np.cumsum(sizes)])
    g0 = int(np.searchsorted(starts, idx[0], side="right") - 1)
    g1 = int(np.searchsorted(starts, idx[-1], side="right") - 1)
    t = tparquet.read_table(path, row_groups=list(range(g0, g1 + 1)))
    return t.slice(int(idx[0] - starts[g0]), int(idx[-1] - idx[0] + 1))


def time_one(res: dict, threads: int, ncores_label: str, reps: int, only: list | None = None) -> dict:
    """All timings for one file at one thread setting. threads=1: single-threaded readers, CPU time is the
    headline; threads>1: default thread counts of every reader on the cores the process may use, wall time."""
    mt = threads > 1
    fmtset.VX_MT = threads
    schema = pa.ipc.read_schema(pa.py_buffer(bytes.fromhex(res["arrow_schema_ipc"])))
    for f in fmtset.FORMATS:  # the CSV readers are given the source's types
        if f.key in res["formats"] and "file" in res["formats"][f.key]:
            fmtset.set_csv_schema(res["formats"][f.key]["file"], schema)
    pa.set_cpu_count(threads)
    pa.set_io_thread_count(threads)
    fm = res["formats"]
    ok = {k: dict(v, file=v["file"] if pathlib.Path(v["file"]).exists() else v.get("archived_to", v["file"]))
          for k, v in fm.items() if "bytes" in v}
    col = res["column"]
    w = res.get("window")
    ts = res.get("time_column")
    athr = 0 if mt else 1
    src = fmtset.ram_buffer  # the file's bytes in RAM, read once: no file or I/O thread in the timed read
    out: dict = {"threads": threads, "cores": ncores_label, "loadavg_before": os.getloadavg()}

    def reads_for(op: str) -> dict:
        r: dict = {}
        for ak in ("aura", "aura_fold"):
            if ak not in ok:
                continue
            ap = ok[ak]["file"]
            if op == "full":
                ab = memoryview(src(ap))
                r[ak] = lambda ab=ab: aura.read(ab, as_arrow=True, threads=athr)
            elif op == "window" and w:
                ab = memoryview(src(ap))
                r[ak] = lambda ab=ab: aura.read(ab, start=w["lo"], end=w["hi"], as_arrow=True, threads=athr)
            elif op == "column":
                ab = memoryview(src(ap))
                r[ak] = lambda ab=ab: aura.read(ab, columns=[col], as_arrow=True, threads=athr)
        for f in fmtset.FORMATS:
            if f.key not in ok:
                continue
            p = ok[f.key]["file"]
            if f.key == "tparquet" and op == "window" and w:  # no pushdown in tparquet: read the time column, then the row groups that hold the window
                r[f.key] = lambda p=p: window_rows_tparquet(p, ts, w["lo"], w["hi"])
            elif op == "full":
                r[f.key] = lambda f=f, p=p: f.read(p, mt)
            elif op == "window" and w:
                win = (ts, w["lo"], w["hi"], schema.field(ts).type, f.stored_time_type(p, ts, schema.field(ts).type))
                r[f.key] = lambda f=f, p=p, win=win: f.read(p, mt, window=win)
            elif op == "column":
                r[f.key] = lambda f=f, p=p: f.read(p, mt, columns=[col])
        spec_kind = res.get("dbn_note", {}).get("dbn_kind")
        for k, rd in (("dbn", read_dbn), ("dbn_zst", read_dbn_zst), ("dbn_zst19", read_dbn_zst)):
            if k in ok and spec_kind:
                p, dt = ok[k]["file"], DBN_DTYPE[spec_kind]
                if op == "full":
                    r[k] = lambda p=p, dt=dt, rd=rd: rd(p, dt)
                elif op == "column":
                    r[k] = lambda p=p, dt=dt, rd=rd: np.ascontiguousarray(rd(p, dt)["price"])
        return {k: v for k, v in r.items() if v is not None and (not only or k in only)}

    # DBN window needs the window in ns of the DBN time column: the window columns' unit is the table's own,
    # so convert the same bounds through the table's time type.
    dbn_win = None
    if w and res.get("dbn_note") and res.get("time_column") and w.get("lo") is not None:
        unit = res["schema"][ts]
        mult = {"s": 10 ** 9, "ms": 10 ** 6, "us": 10 ** 3, "ns": 1}
        u = next((x for x in mult if f"[{x}" in unit), None)
        if u:
            dbn_win = (w["lo"] * mult[u], w["hi"] * mult[u])

    for op in ("full", "window", "column"):
        reads = reads_for(op)
        if op == "window" and dbn_win:
            for k, rd in (("dbn", read_dbn), ("dbn_zst", read_dbn_zst), ("dbn_zst19", read_dbn_zst)):
                if k in ok and res.get("dbn_note"):
                    p, dt = ok[k]["file"], DBN_DTYPE[res["dbn_note"]["dbn_kind"]]

                    def f(p=p, dt=dt, rd=rd):
                        rec = rd(p, dt)
                        a = np.searchsorted(rec["ts_event"], np.uint64(dbn_win[0]), side="left")
                        b = np.searchsorted(rec["ts_event"], np.uint64(dbn_win[1]), side="right")
                        return rec[a:b]
                    reads[k] = f
        if not reads:
            continue
        print(f"    {op} x{threads} threads: {', '.join(reads)}", flush=True)
        out[op] = clock_reads(reads, reps, mt, post=len if op == "window" else None)
        for k, v in out[op].items():
            if "post" in v:
                v["rows"] = v.pop("post")
            print(f"      {k}: " + (v["error"] if "error" in v else f"{v['median_s'] * 1e3:.1f} ms ({v['clock']})")
                  + (f", {v['rows']:,} rows" if "rows" in v else ""), flush=True)
        if op == "window":
            check_same_rows(out[op], f"window read of {res.get('id', '?')} ({ts} in [{w['lo']}, {w['hi']}])",
                            dbn_records_per_row(res), w.get("rows"))
    if res.get("book") and "aura" in ok and not only:
        ap = ok["aura_fold" if "aura_fold" in ok else "aura"]["file"]  # a snapshot table has depth views in its opt-in book form only
        k = res["book"]["depth_full"]
        rep: dict = {}
        for name, depth in (("top_of_book", 1), ("full_depth", k)):
            reads = {name: (lambda depth=depth: aura.read(ap, depth=depth, threads=athr))}
            rep[name] = clock_reads(reads, reps, mt, post=lambda x: len(next(iter(x.values()))))[name]
            rep[name]["depth"] = depth
            rep[name]["messages"] = rep[name].pop("post", None)
            if "median_s" in rep[name]:
                rep[name]["rows_per_s"] = res["rows"] / rep[name]["median_s"]
                print(f"      replay depth={depth}: {rep[name]['median_s'] * 1e3:.1f} ms, {rep[name]['rows_per_s'] / 1e6:.1f} M rows/s", flush=True)
            else:
                print(f"      replay depth={depth}: {rep[name].get('error')}", flush=True)
        out["replay"] = rep
    out["loadavg_after"] = os.getloadavg()
    return out


def load_plugin(path: str | None) -> dict:
    if not path:
        return {}
    import importlib.util
    spec = importlib.util.spec_from_file_location("bench_plugin", path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return dict(mod.LOADERS)
