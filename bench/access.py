"""Access patterns the other lines do not have, because Vortex states them as its strength: random access (take 1,000 random
rows) and a filtered scan (one equality filter), for Parquet, Vortex, Lance and Aura. One thread, files in RAM.

    random   1,000 distinct rows at random positions (a fixed seed), returned in file order.
             Parquet: the row groups that hold them are read, then the rows are taken (the best pyarrow does without an index).
             Vortex: `to_arrow(indices=...)`. Lance: `dataset.take`. Aura has no read by row number: it reads by time, so the
             rows are fetched one by one with a point read (`start=end=` the row's time), every one decoding the block
             that holds it; this is what the API offers and the table says so. Not available where the file has no time column.
    filter   one equality filter on a column and a value chosen by the data (the value whose share of rows is nearest 1%
             among integer, text and boolean columns): `filters=` (Parquet), an expression (Vortex), `filter=` (Lance), `where=` (Aura).
             The row counts of all lines must agree, else the line is not timed.
"""

from __future__ import annotations

import pathlib

import numpy as np
import pyarrow as pa
import pyarrow.compute as pc
import pyarrow.parquet as pq

import baseline
import fmtset
import common

N_RANDOM = 1000
SEED = 20261130


def choose_filter(t: pa.Table, ts: str | None) -> tuple[str, object, int] | None:
    """(column, value, rows) with the share nearest 1% (but at least 0.05%) among integer, text and boolean columns."""
    best = None
    n = t.num_rows
    for f in t.schema:
        if f.name == ts or not (pa.types.is_integer(f.type) or pa.types.is_string(f.type) or pa.types.is_boolean(f.type)):
            continue
        vc = pc.value_counts(t[f.name])
        if len(vc) > 200000:
            continue
        vals = vc.field("values").to_pylist()
        cnts = vc.field("counts").to_numpy()
        for v, c in zip(vals, cnts):
            if v is None or c < 0.0005 * n:
                continue
            score = abs(np.log(c / (0.01 * n)))
            if best is None or score < best[0]:
                best = (score, f.name, v, int(c))
    return None if best is None else best[1:]


def vortex_eq(col: str, value, ftype: pa.DataType):
    import vortex as vx
    import vortex.expr as ve
    if pa.types.is_boolean(ftype):
        dt = vx.bool_(nullable=True)
    elif pa.types.is_integer(ftype):
        dt = vx.int_(ftype.bit_width, nullable=True) if pa.types.is_signed_integer(ftype) else vx.uint(ftype.bit_width, nullable=True)
    else:
        dt = vx.utf8(nullable=True)
    return ve.eq(ve.column(col), ve.literal(dt, value))


def measure(res: dict, reps: int, log=print) -> dict:
    """Needs res from prepare (files in place). Returns the `access` object."""
    fm = res["formats"]
    schema = pa.ipc.read_schema(pa.py_buffer(bytes.fromhex(res["arrow_schema_ipc"])))
    ts = res.get("time_column")
    src_path = fm["parquet_default"]["file"]
    t = pq.read_table(src_path)  # exact copy of the source (checked at prepare)
    out: dict = {"random": {"rows": N_RANDOM}, "filter": {}, "note": "one thread, files in RAM"}
    rng = np.random.default_rng(SEED)
    n = t.num_rows
    idx = np.sort(rng.choice(n, size=min(N_RANDOM, n), replace=False)).astype(np.uint64)
    want = t.take(pa.array(idx.astype(np.int64)))
    ok = {k: v["file"] for k, v in fm.items() if "bytes" in v}
    pa.set_cpu_count(1)
    pa.set_io_thread_count(1)
    fmtset.VX_MT = 1

    # ---- random rows
    reads: dict = {}
    for k in ("parquet_zstd19", "parquet_zstd19_tuned"):
        if k in ok:
            def rd(p=ok[k]) -> pa.Table:
                pf = pq.ParquetFile(pa.BufferReader(fmtset.ram_buffer(p)))
                sizes = [pf.metadata.row_group(i).num_rows for i in range(pf.num_row_groups)]
                starts = np.concatenate([[0], np.cumsum(sizes)])
                groups = np.unique(np.searchsorted(starts, idx, side="right") - 1)
                tab = pf.read_row_groups(list(groups), use_threads=False)
                base = np.concatenate([[0], np.cumsum([sizes[g] for g in groups])])
                pos = np.searchsorted(starts[groups], idx, side="right") - 1
                local = base[pos] + (idx.astype(np.int64) - starts[groups][pos])
                return tab.take(pa.array(local))
            reads[k] = rd
    for k in ("vortex", "vortex_compact"):
        if k in ok:
            def rv(p=ok[k]) -> pa.Table:
                import vortex as vx
                fmtset._vx_threads(False, 1)
                f = vx.open(p, memory_map=True)
                return f.to_arrow(indices=vx.array(pa.array(idx))).read_all()
            reads[k] = rv
    if "lance" in ok:
        def rl(p=ok["lance"]) -> pa.Table:
            import lance
            return lance.dataset(p).take([int(i) for i in idx])
        reads["lance"] = rl
    if "aura" in ok and ts:
        tv = want[ts].cast(pa.int64()) if pa.types.is_timestamp(want.schema.field(ts).type) else want[ts]
        tvals = [int(x) for x in tv.to_pylist() if x is not None] if not pa.types.is_timestamp(want.schema.field(ts).type) else tv.to_pylist()
        import aura
        ab = memoryview(fmtset.ram_buffer(ok["aura"]))
        tt = want.schema.field(ts).type

        def ra() -> int:
            rows = 0
            for v in tvals:
                x = pa.scalar(v, tt).as_py() if pa.types.is_timestamp(tt) else v
                rows += aura.read(ab, start=x, end=x, as_arrow=True, threads=1).num_rows
            return rows
        reads["aura"] = ra
    out["random"]["note_aura"] = "Aura has no read by row number: one point read by time per row, each decoding the block that holds it" if ts else "no time column: not available"
    # check before timing: every line returns the rows asked for
    good = {}
    for k, fn in reads.items():
        try:
            if k == "aura":
                good[k] = fn() >= len(idx)
            else:
                r = fmtset.fix_types(fn(), schema) if k != "lance" else fmtset.fix_types(fn(), schema)
                good[k] = r.num_rows == len(idx) and not common.same_table(want, r)
        except Exception as e:  # noqa: BLE001
            good[k] = False
            out["random"].setdefault("errors", {})[k] = f"{type(e).__name__}: {str(e)[:200]}"
    out["random"]["exact"] = good
    reads = {k: v for k, v in reads.items() if good.get(k)}
    if reads:
        log(f"    random {N_RANDOM} rows: {', '.join(reads)}")
        out["random"]["results"] = baseline.clock_reads(reads, reps, False)

    # ---- one equality filter
    cf = choose_filter(t, ts)
    if cf:
        col, val, cnt = cf
        ftype = schema.field(col).type
        out["filter"] = {"column": col, "value": val if isinstance(val, (int, str, bool)) else str(val), "rows": cnt, "share": cnt / n}
        reads = {}
        for k in ("parquet_zstd19", "parquet_zstd19_tuned"):
            if k in ok:
                reads[k] = lambda p=ok[k]: pq.read_table(pa.BufferReader(fmtset.ram_buffer(p)), filters=[(col, "==", val)], use_threads=False)
        for k in ("vortex", "vortex_compact"):
            if k in ok:
                def fv(p=ok[k]) -> pa.Table:
                    import vortex as vx
                    fmtset._vx_threads(False, 1)
                    return vx.open(p, memory_map=True).to_arrow(expr=vortex_eq(col, val, ftype)).read_all()
                reads[k] = fv
        if "lance" in ok:
            def fl(p=ok["lance"]) -> pa.Table:
                import lance
                return lance.dataset(p).to_table(filter=(pc.field(col) == pa.scalar(val, ftype)))
            reads["lance"] = fl
        if "aura" in ok:
            import aura
            ab2 = memoryview(fmtset.ram_buffer(ok["aura"]))
            reads["aura"] = lambda: aura.read(ab2, where={col: val}, as_arrow=True, threads=1)
        good = {}
        for k, fn in reads.items():
            try:
                good[k] = fn().num_rows == cnt
            except Exception as e:  # noqa: BLE001
                good[k] = False
                out["filter"].setdefault("errors", {})[k] = f"{type(e).__name__}: {str(e)[:200]}"
        out["filter"]["exact_rows"] = good
        wrong = sorted(k for k, g in good.items() if not g and k not in out["filter"].get("errors", {}))
        if wrong:  # a read that raised is recorded above; one that returned other rows stops the run
            raise SystemExit(f"bench: the filter read {col} == {val!r} of {res.get('id', '?')} must return {cnt:,} "
                             f"rows and does not in: {', '.join(wrong)} (a value of another type or unit?)")
        reads = {k: v for k, v in reads.items() if good.get(k)}
        if reads:
            log(f"    filter {col} == {val!r} ({cnt:,} rows): {', '.join(reads)}")
            out["filter"]["results"] = baseline.clock_reads(reads, reps, False)
    fmtset.drop_buffers()
    return out
