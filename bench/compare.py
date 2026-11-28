#!/usr/bin/env python3
"""Size, write time and read time of Aura against Parquet, Arrow IPC (Feather), DBN and CSV.gz.

Every format stores the same table (bench/datasets.py builds it from the downloaded files), and every
file is read back once and compared with the source before anything is timed. See bench/README.md for
the commands that produced the published tables.

    python -I bench/compare.py --dataset trades --threads 1 --cpus 4 --json results.json
    python -I bench/compare.py --report results.json          # Markdown tables
"""

from __future__ import annotations

import argparse
import gc
import gzip
import io
import json
import os
import platform
import statistics
import sys
import time
from pathlib import Path
from typing import Any, Callable

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import numpy as np  # noqa: E402
import pyarrow as pa  # noqa: E402
import pyarrow.csv as pacsv  # noqa: E402
import pyarrow.ipc as ipc  # noqa: E402
import pyarrow.parquet as pq  # noqa: E402

import datasets  # noqa: E402
import dbn  # noqa: E402

ROW_GROUP = 1 << 20  # Parquet row group: 1,048,576 rows (pyarrow's default)
FEATHER_CHUNK = 1 << 16  # Arrow IPC (Feather V2) record batches of 65,536 rows (pyarrow's Feather default)
GZIP_LEVEL = 6  # gzip's default
ZSTD_LEVEL = 3  # zstd's default, for .dbn.zst
ONE_COLUMN = {"trades": "price", "quotes": "best_bid_price", "l2": "price", "power": "Voltage"}


class Fmt:
    def __init__(self, name: str, ext: str, write: Callable[[pa.Table, str], None], read: Callable[[str], Any],
                 read_col: Callable[[str, str], Any], table: str = "full", note: str = ""):
        self.name, self.ext, self.write, self.read, self.read_col = name, ext, write, read, read_col
        self.table, self.note = table, note


def make_formats(name: str, aura: Any, threads: int) -> list[Fmt]:
    mt = threads > 1
    out: list[Fmt] = []

    def aura_read(p: str) -> Any:
        return aura.read(p, as_arrow=True, threads=threads)

    def aura_col(p: str, c: str) -> Any:
        return aura.read(p, columns=[c], as_arrow=True, threads=threads)

    if name == "l2":
        out.append(Fmt("Aura write_book", "book.aura", lambda t, p: aura.write_book(p, t), aura_read, aura_col))
    out.append(Fmt("Aura", "aura", lambda t, p: aura.write(p, t), aura_read, aura_col))
    for codec in ("zstd", "snappy"):
        out.append(Fmt(f"Parquet {codec}", f"{codec}.parquet",
                       (lambda c: lambda t, p: pq.write_table(t, p, compression=c, row_group_size=ROW_GROUP))(codec),
                       lambda p: pq.read_table(p, use_threads=mt),
                       lambda p, c: pq.read_table(p, columns=[c], use_threads=mt)))
    def ipc_write(t: pa.Table, p: str, codec: str) -> None:
        opts = ipc.IpcWriteOptions(compression=codec, use_threads=mt)
        with pa.OSFile(p, "wb") as sink, ipc.new_file(sink, t.schema, options=opts) as w:
            w.write_table(t, max_chunksize=FEATHER_CHUNK)

    def ipc_read(p: str, col: str | None = None) -> pa.Table:
        with pa.OSFile(p, "rb") as src:
            fields = None
            if col is not None:
                fields = [ipc.open_file(src).schema.get_field_index(col)]
                src.seek(0)
            r = ipc.open_file(src, options=ipc.IpcReadOptions(use_threads=mt, included_fields=fields))
            return r.read_all()

    for codec in ("lz4", "zstd"):
        out.append(Fmt(f"Arrow IPC {codec}", f"{codec}.arrow",
                       (lambda c: lambda t, p: ipc_write(t, p, c))(codec), ipc_read, ipc_read))
    if name in dbn.LOTS:  # the datasets that map to a DBN schema
        sub = datasets.dbn_subset(name, SCHEMA[0].empty_table())
        same = sub is not None and sub.column_names == SCHEMA[0].names
        import zstandard

        def dbn_write(t: pa.Table, p: str, z: bool) -> None:
            buf = dbn.encode(name, t)
            if z:
                buf = zstandard.ZstdCompressor(level=ZSTD_LEVEL, threads=threads if mt else 0).compress(buf)
            with open(p, "wb") as f:
                f.write(buf)

        def dbn_read(p: str, z: bool, cols: list[str] | None = None) -> Any:
            with open(p, "rb") as f:
                buf = f.read()
            if z:
                buf = zstandard.ZstdDecompressor().decompress(buf)
            return dbn.to_columns(name, dbn.records(name, buf), cols)

        if not same:  # the same columns in Aura and Parquet, for a like-for-like comparison with DBN
            out.append(Fmt("Aura", "sub.aura", lambda t, p: aura.write(p, t), aura_read, aura_col, table="dbn"))
            out.append(Fmt("Parquet zstd", "sub.zstd.parquet",
                           lambda t, p: pq.write_table(t, p, compression="zstd", row_group_size=ROW_GROUP),
                           lambda p: pq.read_table(p, use_threads=mt),
                           lambda p, c: pq.read_table(p, columns=[c], use_threads=mt), table="dbn"))
        for z in (False, True):
            out.append(Fmt("DBN" + (" zstd" if z else ""), "dbn" + (".zst" if z else ""),
                           (lambda z: lambda t, p: dbn_write(t, p, z))(z),
                           (lambda z: lambda p: dbn_read(p, z))(z),
                           (lambda z: lambda p, c: dbn_read(p, z, [c]))(z), table="full" if same else "dbn"))

    def csv_write(t: pa.Table, p: str) -> None:
        b = io.BytesIO()
        pacsv.write_csv(t, b)
        with open(p, "wb") as f:
            f.write(gzip.compress(b.getvalue(), compresslevel=GZIP_LEVEL))

    def csv_opts(schema: pa.Schema, cols: list[str] | None = None) -> dict[str, Any]:
        return {"read_options": pacsv.ReadOptions(use_threads=mt),
                "convert_options": pacsv.ConvertOptions(column_types={f.name: f.type for f in schema},
                                                        include_columns=cols, strings_can_be_null=False)}

    out.append(Fmt("CSV gzip", "csv.gz", csv_write,
                   lambda p: pacsv.read_csv(p, **csv_opts(SCHEMA[0])),
                   lambda p, c: pacsv.read_csv(p, **csv_opts(SCHEMA[0], [c]))))
    return out


SCHEMA: list[pa.Schema] = []


def same_table(got: Any, want: pa.Table) -> str:
    """'yes' when `got` is `want` (names, order, types, values, nulls); otherwise what differs."""
    if not isinstance(got, pa.Table) or got.column_names != want.column_names:
        return "NO: columns differ"
    if got.schema.equals(want.schema):
        return "yes" if got.equals(want) else "NO: values differ"
    changed = [f"{a.name} {a.type} -> {b.type}" for a, b in zip(want.schema, got.schema) if a.type != b.type]
    try:
        same = got.cast(want.schema).equals(want)
    except pa.ArrowInvalid:
        same = False
    return ("values yes; type " if same else "NO: values differ; type ") + ", ".join(changed)


def median(xs: list[float]) -> float:
    return statistics.median(xs) if xs else float("nan")


def timed(fn: Callable[[], Any]) -> tuple[float, Any]:
    gc.collect()
    t0 = time.perf_counter()
    r = fn()
    return time.perf_counter() - t0, r


def column_bytes(fmt: Fmt, path: str, aura: Any) -> dict[str, int] | None:
    if fmt.name.startswith("Aura"):
        inf = aura.info(path)
        cols = inf.get("stored_columns", inf["columns"])
        d = {c["name"]: int(c["compressed_bytes"]) for c in cols if c["compressed_bytes"] is not None}
        d["(overhead)"] = int(inf["overhead_bytes"])
        return d
    if fmt.name.startswith("Parquet"):
        md = pq.ParquetFile(path).metadata
        return {md.schema.column(j).name: sum(md.row_group(r).column(j).total_compressed_size
                                              for r in range(md.num_row_groups)) for j in range(md.num_columns)}
    return None


def run(args: argparse.Namespace) -> dict[str, Any]:
    if args.aura_src:
        sys.path.insert(0, str(Path(args.aura_src).resolve() / "python"))
    else:
        sys.path.insert(0, str(HERE.parent / "python"))
    import aura

    if args.cpus:
        os.sched_setaffinity(0, {int(c) for c in args.cpus.split(",")})
    pa.set_cpu_count(max(1, args.threads))
    pa.set_io_thread_count(max(1, args.threads))

    name = args.dataset
    t = datasets.load(name)
    SCHEMA[:] = [t.schema]
    sub = datasets.dbn_subset(name, t)
    work = Path(args.work) / f"{name}-{os.getpid()}"
    work.mkdir(parents=True, exist_ok=True)
    fmts = make_formats(name, aura, args.threads)
    if args.formats:
        keep = [s.strip().lower() for s in args.formats.split(",")]
        fmts = [f for f in fmts if f.name.lower() in keep]
    tables = {"full": t, "dbn": sub}
    one = ONE_COLUMN[name]
    res: dict[str, Any] = {
        "dataset": name, "description": datasets.DESCRIPTION[name], "rows": t.num_rows,
        "columns": t.num_columns, "threads": args.threads, "cpus": args.cpus, "runs": args.runs,
        "aura_src": str(Path(args.aura_src).resolve()) if args.aura_src else str(HERE.parent),
        "aura_lib": os.environ.get("AURA_LIB", ""), "label": args.label,
        "machine": f"{platform.node()} {platform.machine()} {os.cpu_count()} cpus, load {os.getloadavg()[0]:.1f}",
        "one_column": one, "formats": {},
    }
    if sub is not None:
        res["dbn_columns"] = sub.column_names
    for f in fmts:
        if f.table == "dbn" and sub is not None and sub.column_names != t.column_names:
            f.name += " (DBN fields)"
    paths = {f.name: str(work / f"data.{f.ext}") for f in fmts}
    # write once, verify the round trip, record sizes
    for f in fmts:
        src = tables[f.table]
        p = paths[f.name]
        f.write(src, p)
        if f.name.startswith("DBN"):
            with open(p, "rb") as fh:
                buf = fh.read()
            if f.ext.endswith(".zst"):
                import zstandard
                buf = zstandard.ZstdDecompressor().decompress(buf)
            lossy = dbn.check(name, buf, src)
            exact = "yes" if not lossy else "no: " + ", ".join(lossy)
        else:
            exact = same_table(f.read(p), src)
        res["formats"][f.name] = {"bytes": os.path.getsize(p), "exact": exact, "table": f.table,
                                  "column_bytes": column_bytes(f, p, aura), "write_s": [], "read_s": [],
                                  "read_col_s": []}
        if f.ext == "dbn":
            res["dbn_lossy"] = lossy
    # timings: round robin over formats so that drift of the busy machine hits all of them alike
    for r in range(args.runs + 1):  # run 0 warms the page cache and allocator; it is not counted
        for f in fmts:
            src = tables[f.table]
            p = paths[f.name]
            os.unlink(p)
            dt, _ = timed(lambda: f.write(src, p))
            if r:
                res["formats"][f.name]["write_s"].append(dt)
        for f in fmts:
            p = paths[f.name]
            dt, got = timed(lambda: f.read(p))
            del got
            if r:
                res["formats"][f.name]["read_s"].append(dt)
            col = one if one in tables[f.table].column_names else tables[f.table].column_names[0]
            dt, got = timed(lambda: f.read_col(p, col))
            del got
            if r:
                res["formats"][f.name]["read_col_s"].append(dt)
    for f in fmts:
        os.unlink(paths[f.name])
    work.rmdir()
    return res


def merge(path: str, res: dict[str, Any]) -> None:
    allr: list[dict[str, Any]] = []
    if os.path.exists(path):
        with open(path) as f:
            allr = json.load(f)
        if not isinstance(allr, list):
            raise SystemExit(f"{path} is not a results file written by this script")
    key = (res["dataset"], res["threads"], res.get("label", ""))
    allr = [r for r in allr if (r["dataset"], r["threads"], r.get("label", "")) != key] + [res]
    with open(path, "w") as f:
        json.dump(allr, f, indent=1)


def fmt_ms(xs: list[float]) -> str:
    return f"{median(xs) * 1000:,.0f}" if xs else "-"


def report(path: str, label: str | None) -> str:
    with open(path) as f:
        allr = json.load(f)
    out = []
    order = {"trades": 0, "quotes": 1, "l2": 2, "power": 3}
    allr.sort(key=lambda r: (r.get("label", ""), order.get(r["dataset"], 9), r["threads"]))
    for r in allr:
        if label is not None and r.get("label", "") != label:
            continue
        thr = "1 thread" if r["threads"] == 1 else f"{r['threads']} threads"
        out.append(f"#### {r['description']} - {r['rows']:,} rows, {r['columns']} columns, {thr}"
                   + (f" ({r['label']})" if r.get("label") else ""))
        out.append("")
        out.append("| Format | Bytes | vs Aura | Write ms | Read ms | Read `%s` ms | Exact |" % r["one_column"])
        out.append("| :--- | ---: | ---: | ---: | ---: | ---: | :--- |")
        base: dict[str, int] = {}
        for nm, v in r["formats"].items():
            if nm.startswith("Aura") and v["table"] not in base:
                base[v["table"]] = v["bytes"]
        for nm, v in r["formats"].items():
            tag = ""
            b = base.get(v["table"])
            rel = f"{v['bytes'] / b:.2f}x" if b else "-"
            out.append(f"| {nm}{tag} | {v['bytes']:,} | {rel} | {fmt_ms(v['write_s'])} | {fmt_ms(v['read_s'])} | "
                       f"{fmt_ms(v['read_col_s'])} | {v['exact']} |")
        out.append("")
    return "\n".join(out)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--dataset", choices=sorted(datasets.LOADERS))
    ap.add_argument("--formats", help="comma-separated format names to run (default: all)")
    ap.add_argument("--runs", type=int, default=5, help="timed runs per format (median reported); default 5")
    ap.add_argument("--threads", type=int, default=1, help="threads for every library (1 = single-threaded)")
    ap.add_argument("--cpus", help="pin the process to these CPUs, e.g. 4 or 4,5,6")
    ap.add_argument("--work", default=os.environ.get("AURA_BENCH_WORK", str(datasets.DATA_ROOT / "_work")),
                    help="directory for the files written (not RAM-backed /tmp)")
    ap.add_argument("--aura-src", help="checkout whose python/ package to benchmark (default: this one)")
    ap.add_argument("--label", default="", help="label stored with the results (e.g. baseline)")
    ap.add_argument("--json", help="merge results into this JSON file")
    ap.add_argument("--report", metavar="JSON", help="print Markdown tables from a results file and exit")
    ap.add_argument("--only-label", help="with --report: only results with this label")
    args = ap.parse_args()
    if args.report:
        print(report(args.report, args.only_label))
        return
    if not args.dataset:
        ap.error("--dataset is required")
    res = run(args)
    if args.json:
        merge(args.json, res)
    print(json.dumps({k: v for k, v in res.items() if k != "formats"}))
    for nm, v in res["formats"].items():
        print(f"{nm:22s} {v['bytes']:>12,}  write {fmt_ms(v['write_s']):>7} ms  read {fmt_ms(v['read_s']):>7} ms"
              f"  col {fmt_ms(v['read_col_s']):>7} ms  exact={v['exact']}")


if __name__ == "__main__":
    np.seterr(all="ignore")
    main()
