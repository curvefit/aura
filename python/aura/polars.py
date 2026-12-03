"""Polars IO plugin for Aura files (``polars.io.plugins.register_io_source``).

Exposes :func:`scan_polars` (lazy ``pl.LazyFrame`` with projection pushdown, block-level
time-range/predicate pushdown, early ``n_rows`` block termination, multi-file globs, and
order-book ``depth=N`` snapshots) and :func:`read_polars` (eager ``pl.DataFrame``).

Example::

    import aura
    import polars as pl

    lf = aura.scan_polars("data/2026-*.aura", start="2026-01-07T14:30:00Z")
    df = (
        lf.filter(pl.col("symbol") == "AAPL")
          .select(["ts", "price", "qty"])
          .head(1000)
          .collect()
    )

    # Top-10 L2 order book snapshots as fixed-size Polars Array columns
    book_df = aura.scan_polars("book.aura", depth=10).collect()
"""

from __future__ import annotations

import glob as _glob
import os
from collections.abc import Iterator, Mapping, Sequence
from typing import Any

from . import _types as T

_GLOB_CHARS = frozenset("*?[")


def _resolve_paths(path_or_glob: str | os.PathLike[str] | Sequence[str | os.PathLike[str]]) -> list[str]:
    """Expand a single path, glob pattern, or sequence of paths/globs into sorted file paths."""
    if isinstance(path_or_glob, (str, os.PathLike)):
        items: Sequence[str | os.PathLike[str]] = [path_or_glob]
    elif isinstance(path_or_glob, Sequence):
        items = path_or_glob
    else:
        raise TypeError(f"path_or_glob must be a path, glob string, or sequence of paths, got {type(path_or_glob)!r}")

    out: list[str] = []
    for item in items:
        s = os.fspath(item)
        if any(c in s for c in _GLOB_CHARS):
            matches = sorted(_glob.glob(s, recursive=True))
            if not matches:
                raise FileNotFoundError(f"no Aura files matched pattern {s!r}")
            out.extend(matches)
        else:
            out.append(s)
    if not out:
        raise FileNotFoundError("no Aura files specified")
    return out


def _aura_type_to_polars(logical: str, pl: Any) -> Any:
    """Map an Aura logical type string to a Polars DataType."""
    simple = {
        "bool": pl.Boolean,
        "int8": pl.Int8,
        "int16": pl.Int16,
        "int32": pl.Int32,
        "int64": pl.Int64,
        "uint8": pl.UInt8,
        "uint16": pl.UInt16,
        "uint32": pl.UInt32,
        "uint64": pl.UInt64,
        "halffloat": pl.Float32,  # Polars upcasts float16 from Arrow to Float32 unless Float16 exists
        "float": pl.Float32,
        "double": pl.Float64,
        "string": pl.String,
        "large_string": pl.String,
        "binary": pl.Binary,
        "large_binary": pl.Binary,
        "null": pl.Null,
        "date32": pl.Date,
        "date64": pl.Date,
    }
    if logical in simple:
        if logical == "halffloat" and hasattr(pl, "Float16"):
            return pl.Float16
        return simple[logical]

    base = T.base_type(logical)
    if base == "decimal":
        _bits, prec, scale = T.decimal_params(logical)
        return pl.Decimal(precision=prec, scale=scale)
    if base == "timestamp":
        unit = T.time_unit(logical) or "ns"
        # Polars Datetime supports ms, us, ns (seconds upcast to ms in Polars from_arrow)
        pl_unit = "ms" if unit == "s" else unit
        tz = None
        if "tz=" in logical:
            tz = logical.split("tz=", 1)[1].rstrip("]").strip()
        return pl.Datetime(time_unit=pl_unit, time_zone=tz)
    if base == "duration":
        unit = T.time_unit(logical) or "ns"
        pl_unit = "ms" if unit == "s" else unit
        return pl.Duration(time_unit=pl_unit)
    if base in ("time32", "time64"):
        return pl.Time
    if base == "date32" or base == "date64":
        return pl.Date
    if base == "fixed_size_binary":
        return pl.Binary
    if base == "dictionary":
        val_t = T.dict_value_type(logical)
        if val_t in ("string", "large_string"):
            return pl.Categorical
        return _aura_type_to_polars(val_t, pl)
    return pl.String


def _infer_schema(
    file_info: Mapping[str, Any],
    *,
    depth: int | None,
    as_float: bool,
    pl: Any,
) -> dict[str, Any]:
    """Build a Polars schema dict from ``aura.info()`` without decoding data blocks."""
    if depth is not None:
        if isinstance(depth, bool) or not isinstance(depth, int) or not (1 <= depth <= 64):
            raise ValueError(f"depth must be an integer between 1 and 64, got {depth!r}")
        if not file_info.get("order_book"):
            raise ValueError("depth= requires an Aura order-book file (written with aura.write_book)")
        schema: dict[str, Any] = {}
        ts_col = file_info.get("time_column")
        if ts_col is not None:
            ts_type = next((c["type"] for c in file_info["columns"] if c["name"] == ts_col), "int64")
            schema[ts_col] = _aura_type_to_polars(ts_type, pl)
        elem_dt = pl.Float64 if as_float else pl.Int64
        arr_dt = pl.Array(elem_dt, depth)
        schema["bid_px"] = arr_dt
        schema["bid_qty"] = arr_dt
        schema["ask_px"] = arr_dt
        schema["ask_qty"] = arr_dt
        return schema

    schema = {}
    for col in file_info["columns"]:
        col_type = col["type"]
        if not as_float and T.base_type(col_type) == "decimal":
            schema[col["name"]] = pl.Int64
        else:
            schema[col["name"]] = _aura_type_to_polars(col_type, pl)
    return schema


def _predicate_root_columns(predicate: Any) -> list[str]:
    """Extract column names referenced by a Polars Expr, if available."""
    if predicate is None:
        return []
    meta = getattr(predicate, "meta", None)
    if meta is not None and hasattr(meta, "root_names"):
        try:
            return list(meta.root_names())
        except Exception:
            return []
    return []


def _slice_df(df: Any, remaining: int) -> Any:
    if len(df) <= remaining:
        return df
    return df.slice(0, remaining) if hasattr(df, "slice") else df[:remaining]


def _depth_dict_to_df(data: Mapping[str, Any], depth: int, pl: Any) -> Any:
    """Convert ``aura.read(..., depth=N)`` NumPy dict into a Polars DataFrame with fixed-size Array columns."""
    pa = T.pa
    if pa is not None:
        arrays = []
        names = []
        for name, arr in data.items():
            names.append(name)
            if getattr(arr, "ndim", 1) == 2:
                flat = pa.array(arr.reshape(-1))
                arrays.append(pa.FixedSizeListArray.from_arrays(flat, depth))
            else:
                arrays.append(pa.array(arr))
        return pl.from_arrow(pa.table(arrays, names=names))
    cols = {k: (v.tolist() if getattr(v, "ndim", 1) == 2 else v) for k, v in data.items()}
    return pl.DataFrame(cols)


def _chunk_df(df: Any, batch_size: int | None) -> Iterator[Any]:
    if batch_size is None or batch_size <= 0 or len(df) <= batch_size:
        yield df
        return
    n = len(df)
    for start in range(0, n, batch_size):
        yield df.slice(start, min(batch_size, n - start)) if hasattr(df, "slice") else df[start : start + batch_size]


def _build_io_source(
    paths: list[str],
    schema_names: list[str],
    *,
    start: Any,
    end: Any,
    where: Mapping[str, Any] | None,
    threads: int,
    verify_crc: bool,
    depth: int | None,
    as_float: bool,
    pl: Any,
) -> Any:
    """Return the Polars ``io_source(with_columns, predicate, n_rows, batch_size)`` generator."""
    import aura as _aura

    def _source_generator(
        with_columns: list[str] | None,
        predicate: Any | None,
        n_rows: int | None,
        batch_size: int | None,
    ) -> Iterator[Any]:
        if n_rows is not None and n_rows <= 0:
            return

        # Compute minimal column set to decode from Aura (projection pushdown).
        if with_columns is None:
            decode_cols: list[str] | None = None
            need_post_select = False
        else:
            pred_cols = _predicate_root_columns(predicate)
            wanted = list(with_columns)
            for c in pred_cols:
                if c not in wanted:
                    wanted.append(c)
            decode_cols = wanted
            need_post_select = len(wanted) != len(with_columns)

        # Fast path: zero-column count query (e.g. ``lf.select(pl.len())``) without filters.
        if (
            depth is None
            and decode_cols == []
            and predicate is None
            and start is None
            and end is None
            and not where
        ):
            total = sum(int(_aura.info(p)["rows"]) for p in paths)
            if n_rows is not None:
                total = min(total, n_rows)
            yield pl.DataFrame(height=total)
            return

        # If 0 columns requested with a filter/time range, decode 1 column to get exact row counts.
        zero_col_select = decode_cols == []
        if zero_col_select and schema_names:
            decode_cols = [schema_names[0]]

        rows_seen = 0

        for path in paths:
            if n_rows is not None and rows_seen >= n_rows:
                break

            if depth is not None:
                raw = _aura.read(
                    path,
                    start=start,
                    end=end,
                    depth=depth,
                    as_float=as_float,
                    threads=threads,
                    verify_crc=verify_crc,
                )
                df = _depth_dict_to_df(raw, depth, pl)
                if n_rows is not None:
                    df = _slice_df(df, n_rows - rows_seen)
                rows_seen += len(df)
                if predicate is not None:
                    df = df.filter(predicate)
                if with_columns is not None:
                    df = df.select(with_columns)
                if len(df) > 0:
                    yield from _chunk_df(df, batch_size)
                continue

            finfo = _aura.info(path)
            is_flat_book = bool(finfo.get("order_book")) and finfo.get("book_layout") == "flat"

            if is_flat_book:
                # Flat order-book files reconstruct the flat table via read(..., as_arrow=True).
                tbl = _aura.read(
                    path,
                    columns=decode_cols,
                    start=start,
                    end=end,
                    where=where,
                    as_arrow=True,
                    as_float=as_float,
                    threads=threads,
                    verify_crc=verify_crc,
                )
                df = pl.from_arrow(tbl)
                if n_rows is not None:
                    df = _slice_df(df, n_rows - rows_seen)
                rows_seen += len(df)
                if predicate is not None:
                    df = df.filter(predicate)
                if zero_col_select:
                    df = df.select([])
                elif need_post_select and with_columns is not None:
                    df = df.select(with_columns)
                if len(df) > 0:
                    yield from _chunk_df(df, batch_size)
                continue

            # Standard columnar / wide-book files: stream one compressed block at a time.
            # Stopping early when ``rows_seen >= n_rows`` skips decoding all remaining blocks.
            for batch in _aura.scan(
                path,
                columns=decode_cols,
                start=start,
                end=end,
                where=where,
                as_arrow=True,
                as_float=as_float,
                threads=threads,
                verify_crc=verify_crc,
            ):
                df = pl.from_arrow(batch)
                if n_rows is not None:
                    remaining = n_rows - rows_seen
                    if remaining <= 0:
                        break
                    df = _slice_df(df, remaining)
                rows_seen += len(df)
                if predicate is not None:
                    df = df.filter(predicate)
                if zero_col_select:
                    df = df.select([])
                elif need_post_select and with_columns is not None:
                    df = df.select(with_columns)
                if len(df) > 0:
                    yield from _chunk_df(df, batch_size)
                if n_rows is not None and rows_seen >= n_rows:
                    break

    return _source_generator


def scan_polars(
    path_or_glob: str | os.PathLike[str] | Sequence[str | os.PathLike[str]],
    *,
    start: Any = None,
    end: Any = None,
    where: Mapping[str, Any] | None = None,
    threads: int = 0,
    verify_crc: bool = True,
    depth: int | None = None,
    as_float: bool = True,
) -> Any:
    """Lazily scan one or more Aura files into a Polars ``LazyFrame``.

    Uses ``polars.io.plugins.register_io_source`` so Polars' query optimizer pushes down:

    * **Projection** (``with_columns``): only requested columns are decoded from Aura blocks.
    * **Row limits** (``n_rows``): block decoding stops as soon as ``n_rows`` are produced.
    * **Time-range & equality filters**: ``start``, ``end``, and ``where`` skip non-matching blocks
      inside Aura's C core before Arrow conversion; any Polars ``.filter(...)`` predicate is also
      evaluated per block.
    * **Order-book depth** (``depth=N``): materializes top-``N`` resting L2 levels as fixed-size
      Polars ``Array`` columns (``bid_px``, ``bid_qty``, ``ask_px``, ``ask_qty``).
    """
    try:
        import polars as pl
        from polars.io.plugins import register_io_source
    except ImportError:
        raise ImportError(
            "aura.scan_polars requires polars>=1.0 (pip install polars pyarrow)"
        ) from None
    if T.pa is None:
        raise ImportError("aura.scan_polars requires pyarrow (pip install pyarrow)")

    paths = _resolve_paths(path_or_glob)
    first_info = _info_of(paths[0])
    schema = _infer_schema(first_info, depth=depth, as_float=as_float, pl=pl)
    io_source = _build_io_source(
        paths,
        list(schema.keys()),
        start=start,
        end=end,
        where=where,
        threads=threads,
        verify_crc=verify_crc,
        depth=depth,
        as_float=as_float,
        pl=pl,
    )
    return register_io_source(io_source=io_source, schema=schema)


def read_polars(
    path_or_glob: str | os.PathLike[str] | Sequence[str | os.PathLike[str]],
    *,
    columns: Sequence[str] | None = None,
    start: Any = None,
    end: Any = None,
    where: Mapping[str, Any] | None = None,
    threads: int = 0,
    verify_crc: bool = True,
    depth: int | None = None,
    as_float: bool = True,
) -> Any:
    """Eagerly read one or more Aura files into a Polars ``DataFrame``."""
    lf = scan_polars(
        path_or_glob,
        start=start,
        end=end,
        where=where,
        threads=threads,
        verify_crc=verify_crc,
        depth=depth,
        as_float=as_float,
    )
    if columns is not None:
        lf = lf.select(list(columns))
    return lf.collect()


def _info_of(path: str) -> dict[str, Any]:
    import aura as _aura

    return _aura.info(path)
