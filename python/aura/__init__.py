"""Aura - a compact columnar file format for time series, market data and order books.

    import aura

    aura.write("trades.aura", table)                      # dict of arrays, Arrow table, pandas, polars
    cols = aura.read("trades.aura")                       # dict of NumPy arrays, same dtypes as written
    tbl  = aura.read("trades.aura", as_arrow=True)        # pyarrow.Table, same schema as written
    part = aura.read("trades.aura", columns=["ts", "price"],
                     start="2026-01-07T14:30:00Z", end="2026-01-07T15:00:00Z")

    for block in aura.scan("trades.aura", columns=["price", "qty"]):
        ...                                               # bounded memory, one block at a time

    with aura.Writer("stream.aura") as w:                 # append batches
        for batch in batches:
            w.write(batch)

    aura.write_book("book.aura", updates)                 # flat (ts, side, price, qty) order-book updates
    top10 = aura.read("book.aura", start=t0, end=t1, depth=10)

Reading returns exactly what was written: same column names and order, same dtypes, same values bit for
bit (floats included), same nulls. See ``help(aura.write)`` and ``help(aura.read)``.
"""

from __future__ import annotations

import ctypes
import datetime as _dt
import decimal as _decimal
import json
import math as _math
import os
import re
import uuid as _uuid
from ctypes import POINTER, byref, c_char_p, c_int64, c_uint8, c_uint32, c_void_p
from dataclasses import dataclass
from typing import Any, Iterable, Iterator, Mapping, Sequence

import numpy as np

from . import _types as T
from ._core import (
    AURA_CTX_AUTO,
    AURA_CTX_DEPTH8,
    AURA_CTX_NONE,
    AURA_DEFAULT_BLOCK,
    AURA_KEY_GROUP_PRICE,
    AURA_KIND_BOOL,
    AURA_KIND_BYTES16,
    AURA_KIND_FLOAT64,
    AURA_KIND_INT64,
    AURA_KIND_STR,
    AURA_MAX_COLUMNS,
    AURA_REPLAY_GROUP_COLUMNS,
    AURA_OP_AUTO,
    AURA_OP_LADDER,
    AURA_OP_STATE,
    AURA_OP_STEP,
    AURA_PROFILE_DEFAULT,
    AURA_PROFILE_FAST,
    AURA_PROFILE_SMALL,
    AURA_COL_NULLABLE,
    AURA_COL_SNAP_CLEAR,
    AURA_COL_EXCEPTIONS,
    AURA_COL_F32,
    AURA_COL_UNSIGNED,
    AURA_TS_NONE,
    AURA_NO_COLUMN,
    AURA_OUT_BOOL_BYTES,
    AURA_OUT_DEC_F64,
    AURA_OUT_NULL_BYTES,
    AURA_OUT_TEXT_DICT,
    AURA_OUT_TEXT_DICT_HELD,
    AURA_OUT_TICKS,
    AURA_V_DATE,
    AURA_V_FLOAT,
    AURA_V_INT,
    AURA_V_TEXT,
    AURA_V_TIME,
    AURA_V_UINT,
    AURA_VIEW_DEPTH,
    AURA_VIEW_LEVELS,
    AURA_VIEW_TABLE,
    AuraArrayInC,
    AuraFileInfoC,
    AuraReadOptionsC,
    AuraValueC,
    AuraColInC,
    AuraColumnSpecC,
    AuraMetaC,
    AuraRelationC,
    AuraWriteOptionsC,
    AuraSchemaC,
    load_lib,
)
from ._types import AuraTypeError, Column

__version__ = "0.3.0"

__all__ = [
    "AuraError",
    "AuraTypeError",
    "Writer",
    "info",
    "read",
    "read_pandas",
    "read_table",
    "scan",
    "write",
    "write_book",
    "write_bytes",
]

pa = T.pa
pc = T.pc

_PROFILES = {"fast": AURA_PROFILE_FAST, "default": AURA_PROFILE_DEFAULT, "small": AURA_PROFILE_SMALL}

class AuraError(RuntimeError):
    """A file is corrupt or not an Aura file, a schema is invalid, or an I/O call failed."""


AURA_VERSION = 8  # the format version this release reads and writes (AURA_VERSION in csrc/aura.h)

_ERR_HINTS = {
    -1: "invalid argument",
    -2: "out of memory",
    -3: "I/O error",
    -4: "the data is not a valid Aura file (corrupt, truncated, or a different format)",
    -5: "checksum mismatch: the file is corrupt",
    -6: "the file was written by an unsupported version of the Aura format",
    -7: "invalid schema",
    -8: "value out of range",
}


def _check(rc: int, what: str = "") -> None:
    if rc == 0:
        return
    msg = _ERR_HINTS.get(rc)
    if msg is None:
        raw = load_lib().aura_strerror(rc)
        msg = raw.decode("utf-8", errors="replace") if raw else f"error {rc}"
    raise AuraError(f"{what}: {msg}" if what else msg)


# ======================================================================================================
# Writing: typed columns to the core
# ======================================================================================================

_ERR_CLASS = {-10: "type", -8: "type"}


def _core_error(rc: int, what: str = "") -> Exception:
    """The exception for a failed typed-writer call, with the core's message (aura_last_error)."""
    raw = load_lib().aura_last_error()
    msg = raw.decode("utf-8", errors="replace") if raw else ""
    if not msg:
        msg = _ERR_HINTS.get(rc) or f"error {rc}"
    msg = f"{what}: {msg}" if what else msg
    if rc == -3:
        return OSError(msg)
    if rc == -2:
        return MemoryError(msg)
    if rc in (-1, -7):
        return ValueError(msg)
    if rc in _ERR_CLASS:
        return AuraTypeError(msg)
    return AuraError(msg)


def _column_name(sl: Any) -> str:
    return sl.name.decode("utf-8", errors="replace")


def _check_block_size(block_size: int) -> int:
    b = int(block_size)
    if not 16 <= b <= 1 << 24:
        raise ValueError(f"block_size must be between 16 and {1 << 24} rows, got {block_size}")
    return b


def _profile_code(profile: str) -> int:
    if profile not in _PROFILES:
        raise ValueError(f"unknown profile {profile!r}; choose one of {sorted(_PROFILES)}")
    return _PROFILES[profile]


def _u8_ptr(a: np.ndarray | None) -> Any:
    return a.ctypes.data_as(c_void_p) if a is not None else None


def _array_in(col: Column, lg: Any, keep: list[Any]) -> AuraArrayInC:
    """One batch column as the core's AuraArrayIn (Arrow layouts; NumPy buffers passed as they are)."""
    a = AuraArrayInC()
    t = int(lg.type)
    n = len(col)
    if col.nulls is not None:
        nb = np.ascontiguousarray(col.nulls, dtype=np.bool_).view(np.uint8)
        keep.append(nb)
        a.validity = nb.ctypes.data
        a.flags |= 0x02  # AURA_IN_NULL_BYTES
    if t == T.T_NULL or T.base_type(col.logical) == "null":
        # an all-null batch (or column): every row null, the values zero
        nb = np.ones(n, np.uint8)
        keep.append(nb)
        a.validity, a.flags = nb.ctypes.data, 0x02
        if t == T.T_NULL:
            return a
        width = {T.T_BOOL: 1, T.T_DECIMAL: int(lg.dec_width), T.T_FIXED_BINARY: int(lg.fixed_width),
                 T.T_UUID: 16}.get(t, 8 if t not in (T.T_STRING, T.T_BINARY) else 0)
        if t in (T.T_INT8, T.T_UINT8):
            width = 1
        elif t in (T.T_INT16, T.T_UINT16, T.T_FLOAT16):
            width = 2
        elif t in (T.T_INT32, T.T_UINT32, T.T_FLOAT32, T.T_DATE32, T.T_TIME32):
            width = 4
        if t in (T.T_STRING, T.T_BINARY):
            offs = np.zeros(n + 1, np.int64)
            keep.append(offs)
            a.offsets, a.values, a.flags = offs.ctypes.data, None, 0x02 | 0x04
        else:
            z = np.zeros(max(n * width, 1), np.uint8)
            keep.append(z)
            a.values = z.ctypes.data
            a.flags |= 0x01 if t == T.T_BOOL else 0
        return a
    v = col.values
    if t in (T.T_STRING, T.T_BINARY):
        ids, offs, data = v
        ids = np.ascontiguousarray(ids, dtype=np.int32)
        offs = np.ascontiguousarray(offs, dtype=np.int64)
        data = np.ascontiguousarray(data, dtype=np.uint8)
        keep += [ids, offs, data]
        a.values, a.dict_offsets, a.dict_len = ids.ctypes.data, offs.ctypes.data, len(offs) - 1
        a.dict_bytes = data.ctypes.data if data.size else None
        a.flags |= 0x04 | 0x08  # AURA_IN_OFFSETS64 | AURA_IN_DICT
        return a
    if t == T.T_FIXED_BINARY and isinstance(v, tuple):  # fixed binary held as a dictionary: rows of bytes
        ids, offs, data = v
        w = int(lg.fixed_width)
        grid = np.asarray(data[:(len(offs) - 1) * w], dtype=np.uint8).reshape(-1, w)
        buf = np.ascontiguousarray(grid[ids] if len(grid) else np.zeros((n, w), np.uint8))
    elif t == T.T_DECIMAL:
        lo = np.asarray(v, dtype=np.int64)
        hi = col.hi if col.hi is not None else lo >> 63
        words = int(lg.dec_width) // 8
        if words <= 1:
            buf = np.ascontiguousarray(lo, dtype=np.int32 if int(lg.dec_width) == 4 else np.int64)
        else:
            buf = np.empty((n, words), np.int64)
            buf[:, 0], buf[:, 1:] = lo, (hi >> 63)[:, None]
            buf[:, 1] = hi
    elif t == T.T_BOOL:
        buf = np.ascontiguousarray(v, dtype=np.uint8)
        a.flags |= 0x01  # AURA_IN_BOOL_BYTES
    elif t in (T.T_DATE32, T.T_TIME32):
        buf = np.ascontiguousarray(v, dtype=np.int32)
    else:
        buf = np.ascontiguousarray(v)
    keep.append(buf)
    a.values = buf.ctypes.data
    return a


def _land(lib: Any, ptr: Any, path: str | None, tmp: str | None) -> bytes | None:
    """After aura_writer_finish: the bytes of an in-memory file, or the temporary file renamed to its target."""
    out = None
    if path is None:
        length = c_int64()
        p = lib.aura_writer_buf_data(ptr, byref(length))
        out = ctypes.string_at(p, length.value)
    lib.aura_writer_close(ptr)
    if tmp is not None:
        try:
            os.replace(tmp, path)  # type: ignore[arg-type]
        except OSError as e:
            try:
                os.unlink(tmp)
            except OSError:
                pass
            raise OSError(e.errno, f"cannot replace {path!r}: {e.strerror}") from None
    return out


def _abandon(lib: Any, ptr: Any, tmp: str | None) -> None:
    if ptr:
        lib.aura_writer_close(ptr)
    if tmp is not None:
        try:
            os.unlink(tmp)
        except OSError:
            pass


class Writer:
    """Streaming writer: append batches, then finish.

    ::

        with aura.Writer("ticks.aura") as w:
            for batch in source:          # dict of arrays, Arrow table/batch, pandas or polars frame
                w.write(batch)

    The file's column names and types come from the first batch; later batches must have the same columns
    and types, and may add new strings and nulls freely. How each column is stored is decided by the core
    from the first ``block_size`` rows, however they were split into batches; a later value that does not
    fit that choice is stored exactly as well (it only costs space). Data is written to a temporary file and
    renamed into place by :meth:`finish`, so a crash never leaves a half-written file under the target name.
    Pass ``path=None`` to build the file in memory; ``finish()`` then returns bytes.
    """

    def __init__(
        self,
        path: str | os.PathLike[str] | None,
        *,
        metadata: Mapping[str, bytes | str] | None = None,
        ts: str | None | bool = None,
        block_size: int = AURA_DEFAULT_BLOCK,
        profile: str = "default",
    ) -> None:
        self._lib = load_lib()
        self._path = None if path is None else os.fspath(path)
        self._tmp: str | None = None
        self._meta: list[tuple[bytes, bytes]] = []
        for k, v in (metadata or {}).items():
            if not isinstance(v, (str, bytes, bytearray, memoryview)):
                raise TypeError(
                    f"metadata value for {k!r} is a {type(v).__name__}; values are str or bytes "
                    f"(for example str({v!r}) or json.dumps(...))"
                )
            if not isinstance(k, str):
                raise ValueError(f"invalid metadata key {k!r}: keys are non-empty strings not starting with 'aura:'")
            self._meta.append((k.encode("utf-8"), v.encode("utf-8") if isinstance(v, str) else bytes(v)))
        self._ts = ts
        self._block_size = _check_block_size(block_size)
        self._profile = _profile_code(profile)
        self._ptr = c_void_p()
        self._names: list[str] | None = None
        self._types: list[Any] = []
        self._closed = False
        self._finished = False
        self.rows = 0
        if self._path is not None:
            d = os.path.dirname(self._path) or "."
            if not os.path.isdir(d):
                raise FileNotFoundError(f"cannot write {self._path!r}: directory {d!r} does not exist")
            if os.path.isdir(self._path):
                raise IsADirectoryError(f"cannot write {self._path!r}: it is a directory")

    def _open(self, cols: list[Column]) -> None:
        n = len(cols)
        specs = (AuraColumnSpecC * n)()
        names = [c.name.encode("utf-8") for c in cols]
        for i, c in enumerate(cols):
            specs[i].name = names[i]
            specs[i].type = T.spec(c.logical, c.outer)
        opt = AuraWriteOptionsC()
        opt.block_rows = self._block_size
        opt.profile = self._profile
        meta = (AuraMetaC * max(len(self._meta), 1))()
        bufs = []
        for i, (k, v) in enumerate(self._meta):
            b = ctypes.create_string_buffer(v, len(v))
            bufs.append(b)
            meta[i].key, meta[i].value, meta[i].value_len = k, ctypes.cast(b, c_void_p), len(v)
        opt.meta, opt.nmeta = meta, len(self._meta)
        rel = (AuraRelationC * 1)()
        if self._ts is False:
            opt.flags |= 0x01  # AURA_W_NO_TIME
        elif isinstance(self._ts, str):
            tsb = self._ts.encode("utf-8")
            rel[0].kind, rel[0].column = 1, tsb  # AURA_REL_TIME
            opt.relations, opt.nrelations = rel, 1
        target = self._path
        if target is not None:
            self._tmp = f"{target}.tmp-{os.getpid()}-{id(self) & 0xFFFF:04x}"
        rc = self._lib.aura_writer_open(byref(self._ptr), None if self._tmp is None else os.fsencode(self._tmp),
                                        specs, n, byref(opt))
        if rc != 0:
            self._tmp = None
            raise _core_error(rc, f"cannot create {target!r}" if target is not None else "")
        self._names = [c.name for c in cols]
        self._types = [specs[i].type for i in range(n)]

    def write(self, data: Any) -> None:
        """Append one batch: any table-like object (see :func:`aura.write`)."""
        if self._closed or self._finished:
            raise AuraError("this Writer is already finished or closed")
        cmap = T.table_columns(data)
        cols = [T.normalize(n, c) for n, c in cmap.items()]
        if not cols:
            raise AuraTypeError("cannot write a table with no columns")
        rows = len(cols[0])
        for c in cols:
            if len(c) != rows:
                raise AuraTypeError(
                    f"columns have different lengths: {cols[0].name!r} has {rows} rows, {c.name!r} has {len(c)}")
        if self._names is None:
            self._open(cols)
        assert self._names is not None
        by = {c.name: c for c in cols}
        if set(by) != set(self._names):
            missing, extra = sorted(set(self._names) - set(by)), sorted(set(by) - set(self._names))
            raise AuraTypeError(
                "every batch must have the same columns as the file"
                + (f"; missing: {missing}" if missing else "") + (f"; unexpected: {extra}" if extra else ""))
        arr = (AuraArrayInC * len(self._names))()
        keep: list[Any] = []
        for i, nm in enumerate(self._names):
            c = by[nm]
            lg = self._types[i]
            if T.base_type(c.logical) != "null":
                got = T.spec(c.logical, c.outer)
                if (got.type, got.unit, got.dec_width, got.dec_precision, got.dec_scale, got.fixed_width, got.tz) != \
                        (lg.type, lg.unit, lg.dec_width, lg.dec_precision, lg.dec_scale, lg.fixed_width, lg.tz):
                    want = T.logical_of(lg)[0]
                    raise AuraTypeError(
                        f"column {nm!r}: this batch has type {c.logical} but the file was created with {want}; "
                        "every batch must use the same column types")
            arr[i] = _array_in(c, lg, keep)
        rc = self._lib.aura_writer_write(self._ptr, arr, rows)
        if rc != 0:
            raise _core_error(rc, "write failed")
        self.rows += rows

    def finish(self) -> bytes | None:
        """Write the footer and close. Returns the file bytes for an in-memory writer, else None."""
        if self._finished:
            return None
        if self._closed:
            raise AuraError("this Writer was closed without finishing")
        if self._names is None:
            self.close()
            raise AuraError("nothing was written: call write() with at least one batch (an empty one is fine)")
        rc = self._lib.aura_writer_finish(self._ptr)
        if rc != 0:
            err = _core_error(rc, "cannot finish file")
            self.close()
            raise err
        return self._done()

    def _done(self) -> bytes | None:
        out = _land(self._lib, self._ptr, self._path, self._tmp)
        self._ptr, self._tmp = c_void_p(), None
        self._closed = self._finished = True
        return out

    def close(self) -> None:
        """Abandon the file without finishing it (the target path is left untouched)."""
        if self._closed:
            return
        self._closed = True
        _abandon(self._lib, self._ptr, self._tmp)
        self._ptr, self._tmp = c_void_p(), None

    def __enter__(self) -> Writer:
        return self

    def __exit__(self, exc_type: Any, *exc: Any) -> None:
        if exc_type is None and not self._closed:
            self.finish()
        else:
            self.close()

    def __del__(self) -> None:  # pragma: no cover - safety net
        try:
            self.close()
        except Exception:
            pass


# ------------------------------------------------------------------------------------------------------
# Order books: the explicit two-level schema path (until the core's book mode replaces it)
# ------------------------------------------------------------------------------------------------------

@dataclass
class _BookPlan:
    """How one column of a book file is stored."""

    name: str
    logical: str
    kind: int
    scale: int = 0
    flags: int = 0
    outer: str | None = None
    bits: bool = False  # float16/float32 IEEE bit pattern stored in an integer lane


def _add_column(raw: AuraSchemaC, col: Column, kind: int, axis: int, scale: int, flags: int,
                pred_op: int = AURA_OP_AUTO, ref_a: int = AURA_NO_COLUMN, ref_b: int = AURA_NO_COLUMN,
                ctx_mode: int = AURA_CTX_AUTO, ctx_column: int = AURA_NO_COLUMN) -> int:
    nb = col.name.encode("utf-8")
    if len(nb) > 63 or not nb or b"\x00" in nb:
        raise AuraTypeError(f"column name {col.name!r} must be 1 .. 63 bytes of UTF-8 without NUL")
    if raw.num_columns >= AURA_MAX_COLUMNS:
        raise AuraTypeError(f"too many columns: this build stores at most {AURA_MAX_COLUMNS} columns per file")
    idx = load_lib().aura_schema_add_column(byref(raw), nb, kind, axis, scale, flags,
                                            pred_op, ref_a, ref_b, ctx_mode, ctx_column)
    if idx < 0:
        _check(idx, f"column {col.name!r}")
    raw.columns[idx].logical = T.spec(col.logical, col.outer)
    return idx


def _probe_scale(arr: np.ndarray, skip: np.ndarray | None) -> int:
    lib = load_lib()
    sk = np.ascontiguousarray(skip, dtype=np.uint8) if skip is not None else None
    fn = lib.aura_f64_decimal_scale if arr.dtype == np.float64 else lib.aura_f32_decimal_scale
    return int(fn(arr.ctypes.data_as(c_void_p), _u8_ptr(sk), len(arr)))


def _plan_column(col: Column, *, exceptions: bool = True) -> _BookPlan:
    """How a column of a book file is stored (the whole column is known: books are written in one go).

    exceptions=False: never AURA_COL_EXCEPTIONS (the time column, book prices and quantities)."""
    b = T.base_type(col.logical)
    p = _BookPlan(col.name, col.logical, AURA_KIND_INT64, 0, AURA_COL_NULLABLE if col.nulls is not None else 0)
    p.outer = col.outer
    if b in ("bool", "null"):
        p.kind = AURA_KIND_BOOL
        if b == "null":
            p.flags |= AURA_COL_NULLABLE
    elif b in T._INT_TYPES:
        if b in ("uint8", "uint16", "uint32"):
            p.flags |= AURA_COL_UNSIGNED
    elif b == "halffloat":
        p.flags |= AURA_COL_UNSIGNED
        p.bits = True
    elif b in ("float", "double"):
        arr = col.values
        skip = np.isnan(arr)
        has_nan = bool((skip & ~col.nulls).any() if col.nulls is not None else skip.any())
        if col.nulls is not None:
            skip |= col.nulls
        scale, miss = 255, 0
        if b == "double" and exceptions:
            m = c_int64(0)
            a = np.ascontiguousarray(arr, dtype=np.float64)
            scale = int(load_lib().aura_f64_plan_scale(a.ctypes.data_as(c_void_p), _u8_ptr(skip.view(np.uint8)),
                                                        len(a), byref(m)))
            miss = int(m.value)
        elif not has_nan or exceptions:
            scale = _probe_scale(arr, skip)
        if scale != 255:
            p.kind, p.scale = AURA_KIND_FLOAT64, scale
            if exceptions and (miss or has_nan):
                p.flags |= AURA_COL_EXCEPTIONS  # NaN and values off the grid, bit for bit
        elif b == "double":
            p.kind, p.scale = AURA_KIND_FLOAT64, 255
        else:
            p.flags |= AURA_COL_UNSIGNED | AURA_COL_F32  # float32 bit pattern in an int64 lane
            p.bits = True
    elif b == "decimal":
        _, _prec, p.scale = T.decimal_params(col.logical)
        if exceptions and col.hi is not None:
            p.flags |= AURA_COL_EXCEPTIONS
    elif col.logical == "fixed_size_binary[16]":
        p.kind = AURA_KIND_BYTES16
    elif b in T._STRINGY or b in ("dictionary", "fixed_size_binary"):
        p.kind = AURA_KIND_STR
    elif b not in ("timestamp", "date32", "date64", "duration", "time32", "time64"):
        raise AuraTypeError(f"column {col.name!r}: unsupported type {col.logical}")
    return p


def _physical(col: Column, plan: _BookPlan) -> tuple[np.ndarray, int, np.ndarray | None]:
    """A book column -> (contiguous buffer for the core, input_is_f64, null mask uint8 or None)."""
    name = plan.name
    nulls = col.nulls
    v = col.values
    is_f64 = 0
    if plan.kind == AURA_KIND_BOOL:
        buf = np.ascontiguousarray(np.asarray(v) != 0, dtype=np.uint8)
    elif plan.kind == AURA_KIND_BYTES16:
        buf = v
    else:
        arr = np.asarray(v)
        kind = arr.dtype.kind
        if kind == "f" and plan.kind == AURA_KIND_FLOAT64 and plan.scale == 255:
            buf = np.ascontiguousarray(arr, dtype=np.float64).view(np.int64)
        elif kind == "f" and plan.bits:
            buf = arr.view(np.uint32 if arr.dtype == np.float32 else np.uint16).astype(np.int64)
        elif kind == "f":
            buf = np.ascontiguousarray(arr, dtype=np.float64)
            is_f64 = 1
            if arr.dtype == np.float32:
                # on-grid float32 values become the exact double ticks / 10^scale, so only values off the
                # float32 decimal grid (and -0.0, inf, NaN) are exceptions
                p10 = np.float64(10 ** int(plan.scale))
                with np.errstate(invalid="ignore", over="ignore"):
                    ticks = np.rint(buf * p10)
                    back = ticks / p10
                    on_grid = np.isfinite(back) & (np.abs(ticks) <= 4503599627370496.0) & (
                        back.astype(np.float32).view(np.uint32) == arr.view(np.uint32))
                buf = np.where(on_grid, back, buf)
                nan = np.isnan(arr)
                if (buf[nan].astype(np.float32).view(np.uint32) != arr[nan].view(np.uint32)).any():
                    raise AuraTypeError(f"column {name!r} holds a signaling NaN payload that a book column cannot keep")
        elif arr.dtype == np.uint64:
            buf = np.ascontiguousarray(arr).view(np.int64)
        else:
            buf = np.ascontiguousarray(arr, dtype=np.int64)
    n8 = np.ascontiguousarray(nulls, dtype=np.uint8) if nulls is not None else None
    return np.ascontiguousarray(buf), is_f64, n8


class _BookWriter:
    """One book file through an explicit two-level schema: write once, then finish."""

    def __init__(self, path: Any, raw: AuraSchemaC, plans: list[_BookPlan], metadata: Any,
                 book_meta: dict[str, Any]) -> None:
        self._lib = load_lib()
        self._path = None if path is None else os.fspath(path)
        self._tmp: str | None = None
        self._raw = raw
        self._plans = plans
        self._ptr = c_void_p()
        meta = {T.META_BOOK: json.dumps(book_meta, separators=(",", ":")).encode("utf-8")}
        for k, v in (metadata or {}).items():
            if not isinstance(k, str) or not k or k.startswith("aura:"):
                raise ValueError(f"invalid metadata key {k!r}: keys are non-empty strings not starting with 'aura:'")
            if not isinstance(v, (str, bytes, bytearray, memoryview)):
                raise TypeError(f"metadata value for {k!r} is a {type(v).__name__}; values are str or bytes")
            meta[k] = v.encode("utf-8") if isinstance(v, str) else bytes(v)
        if len(meta) > 32:
            raise ValueError("too many metadata entries (at most 31 user keys)")
        if self._path is not None:
            d = os.path.dirname(self._path) or "."
            if not os.path.isdir(d):
                raise FileNotFoundError(f"cannot write {self._path!r}: directory {d!r} does not exist")
            if os.path.isdir(self._path):
                raise IsADirectoryError(f"cannot write {self._path!r}: it is a directory")
            self._tmp = f"{self._path}.tmp-{os.getpid()}-{id(self) & 0xFFFF:04x}"
            rc = self._lib.aura_writer_open_file(byref(self._ptr), os.fsencode(self._tmp), byref(raw))
            if rc != 0:
                self._tmp = None
            _check(rc, f"cannot create {self._path!r}")
        else:
            _check(self._lib.aura_writer_open_buf(byref(self._ptr), byref(raw)), "cannot create writer")
        for k, vb in meta.items():
            arr = (c_uint8 * len(vb)).from_buffer_copy(vb) if vb else None
            _check(self._lib.aura_writer_set_meta(self._ptr, k.encode("utf-8"), arr, len(vb)), f"metadata key {k!r}")

    def write(self, parent: list[Column], groups: Any, child: list[Column]) -> None:
        raw = self._raw
        by = {c.name: c for c in parent + child}
        p_rows = len(parent[0])
        c_rows = len(child[0]) if child else 0
        cin = (AuraColInC * raw.num_columns)()
        keep: list[Any] = []
        for i, plan in enumerate(self._plans):
            col = by[plan.name]
            if plan.kind == AURA_KIND_STR:
                buf, n8 = self._intern(i, col)
                is_f64 = 0
            else:
                buf, is_f64, n8 = _physical(col, plan)
            keep.append(buf)
            cin[i].data = buf.ctypes.data_as(c_void_p)
            cin[i].input_is_f64 = is_f64
            if col.hi is not None:
                hiw = np.ascontiguousarray(col.hi, dtype=np.int64)
                keep.append(hiw)
                cin[i].hi = hiw.ctypes.data_as(c_void_p)
            if n8 is not None:
                keep.append(n8)
                cin[i].nulls = n8.ctypes.data_as(POINTER(c_uint8))
        garrs = [np.ascontiguousarray(g, dtype=np.int64) for _, _, g in groups]
        gp = (POINTER(c_int64) * len(garrs))()
        for g, ga in enumerate(garrs):
            gp[g] = ga.ctypes.data_as(POINTER(c_int64))
        _check(self._lib.aura_writer_write_batch(self._ptr, p_rows, c_rows, gp, cin), "write failed")

    def _intern(self, column: int, col: Column) -> tuple[np.ndarray, np.ndarray | None]:
        ids, offs, data = col.values
        n8 = np.ascontiguousarray(col.nulls, dtype=np.uint8) if col.nulls is not None else None
        n_dict = len(offs) - 1
        if n_dict == 0:
            return np.zeros(len(ids), dtype=np.int32), n8
        gids = np.empty(n_dict, dtype=np.int32)
        offs = np.ascontiguousarray(offs, dtype=np.int64)
        data = np.ascontiguousarray(data, dtype=np.uint8)
        dptr = data.ctypes.data_as(c_void_p) if data.size else ctypes.cast(ctypes.create_string_buffer(1), c_void_p)
        _check(self._lib.aura_writer_intern(self._ptr, column, dptr, offs.ctypes.data_as(c_void_p),
                                            n_dict, gids.ctypes.data_as(c_void_p)),
               f"column {col.name!r}: cannot add strings")
        return np.ascontiguousarray(gids[ids]), n8

    def finish(self) -> bytes | None:
        _check(self._lib.aura_writer_finish(self._ptr), "cannot finish file")
        out = _land(self._lib, self._ptr, self._path, self._tmp)
        self._ptr, self._tmp = c_void_p(), None
        return out

    def close(self) -> None:
        _abandon(self._lib, self._ptr, self._tmp)
        self._ptr, self._tmp = c_void_p(), None


def _write_book_columns(path: Any, raw: AuraSchemaC, plans: list[_BookPlan], parent: list[Column], groups: Any,
                        child: list[Column], metadata: Any, book_meta: dict[str, Any]) -> bytes | None:
    w = _BookWriter(path, raw, plans, metadata, book_meta)
    try:
        w.write(parent, groups, child)
        return w.finish()
    except BaseException:
        w.close()
        raise


# ------------------------------------------------------------------------------------------------------
# Order-book tables
# ------------------------------------------------------------------------------------------------------

_BOOK_TS_WORDS = ("ts", "timestamp", "time", "ts_event", "event_time", "exchange_ts", "origin_time")
_BID_WORDS = {"bid", "bids", "b", "buy", "buys"}
_ASK_WORDS = {"ask", "asks", "a", "sell", "sells", "s", "offer", "offers"}


def _first_name(names: Sequence[str], candidates: Sequence[str]) -> str | None:
    low = {n.lower(): n for n in names}
    for c in candidates:
        if c in low:
            return low[c]
    return None


def _side_is_ask(col: Column) -> tuple[np.ndarray, dict[str, Any]]:
    """Side column -> (bool array True = ask, description needed to rebuild the original column)."""
    if col.nulls is not None and col.nulls.any():
        raise AuraTypeError(f"side column {col.name!r} contains nulls")
    b = T.base_type(col.logical)
    if len(col) == 0:
        lg = col.logical if b not in ("null",) else "string"
        if T.base_type(lg) == "bool":
            return np.zeros(0, np.bool_), {"type": lg, "bid": False, "ask": True}
        if T.base_type(lg) in T._INT_TYPES:
            return np.zeros(0, np.bool_), {"type": lg, "bid": 0, "ask": 1}
        return np.zeros(0, np.bool_), {"type": lg, "bid": "bid", "ask": "ask"}
    name = col.name.lower()
    if b == "bool":
        vals = np.asarray(col.values) != 0
        if "ask" in name or "sell" in name:
            return vals, {"type": col.logical, "bid": False, "ask": True}
        if "bid" in name or "buy" in name:
            return ~vals, {"type": col.logical, "bid": True, "ask": False}
        raise AuraTypeError(
            f"side column {col.name!r} is boolean, so it is unclear whether True means bid or ask; "
            "pass side_values=(bid_value, ask_value), e.g. side_values=(True, False)"
        )
    if b in T._INT_TYPES:
        vals = np.asarray(col.values)
        u = set(np.unique(vals).tolist())
        if u <= {0, 1}:
            return vals != 0, {"type": col.logical, "bid": 0, "ask": 1}
        raise AuraTypeError(
            f"side column {col.name!r} holds integers {sorted(u)[:6]}; only 0 = bid / 1 = ask is assumed. "
            "Pass side_values=(bid_value, ask_value)."
        )
    if isinstance(col.values, tuple):
        ids, offs, data = col.values
        raw = data.tobytes()
        try:
            words = [raw[int(offs[i]):int(offs[i + 1])].decode("utf-8") for i in range(len(offs) - 1)]
        except UnicodeDecodeError:
            raise AuraTypeError(
                f"side column {col.name!r} holds bytes that are not text; pass side_values=(bid_value, ask_value)"
            ) from None
        bid_ids = [i for i, w in enumerate(words) if w.lower() in _BID_WORDS]
        ask_ids = [i for i, w in enumerate(words) if w.lower() in _ASK_WORDS]
        used = set(np.unique(ids).tolist()) if len(ids) else set()
        if len(set(bid_ids) & used) > 1 or len(set(ask_ids) & used) > 1 or not used <= set(bid_ids) | set(ask_ids):
            raise AuraTypeError(
                f"side column {col.name!r} has values {[words[i] for i in sorted(used)][:6]}; expected one "
                "bid word (bid/buy/b) and one ask word (ask/sell/a/s). Pass side_values=(bid_value, ask_value)."
            )
        is_ask = np.isin(ids, ask_ids)
        bw = next((words[i] for i in bid_ids if i in used), "bid")
        aw = next((words[i] for i in ask_ids if i in used), "ask")
        return is_ask, {"type": col.logical, "bid": bw, "ask": aw}
    raise AuraTypeError(f"side column {col.name!r} has unsupported type {col.logical}")


def _side_with_values(col: Column, side_values: tuple[Any, Any]) -> tuple[np.ndarray, dict[str, Any]]:
    if isinstance(side_values, (str, bytes)) or len(side_values) != 2:
        raise ValueError(f"side_values must be a pair (bid_value, ask_value), got {side_values!r}")
    bid_v, ask_v = side_values
    if col.nulls is not None:
        raise AuraTypeError(f"side column {col.name!r} contains nulls")
    if isinstance(col.values, tuple):
        # compare the column's own bytes with the side values as bytes (str as UTF-8), so that str and bytes
        # values both work on string and binary columns alike
        pair = []
        for v in (bid_v, ask_v):
            if not isinstance(v, (str, bytes, bytearray, memoryview)):
                raise AuraTypeError(f"side column {col.name!r} holds text; side_values must be str or bytes, got {v!r}")
            pair.append(v.encode("utf-8") if isinstance(v, str) else bytes(v))
        ids, offs, data = col.values
        raw = data.tobytes()
        words = [raw[int(offs[i]):int(offs[i + 1])] for i in range(len(offs) - 1)]
        if set(words[i] for i in np.unique(ids).tolist()) - set(pair):
            raise AuraTypeError(f"side column {col.name!r} has values other than {bid_v!r} / {ask_v!r}")
        try:
            bid_s, ask_s = pair[0].decode("utf-8"), pair[1].decode("utf-8")  # the file records them as text
        except UnicodeDecodeError:
            raise AuraTypeError(
                f"side column {col.name!r}: side values {bid_v!r} / {ask_v!r} are not UTF-8 text, which an order "
                "book file records them as; store this table with aura.write() instead"
            ) from None
        ask_ids = [i for i, w in enumerate(words) if w == pair[1]]
        return np.isin(ids, ask_ids), {"type": col.logical, "bid": bid_s, "ask": ask_s}
    vals = np.asarray(col.values)
    if T.base_type(col.logical) == "bool":
        vals = vals != 0
    is_ask = vals == ask_v
    if not (is_ask | (vals == bid_v)).all():
        raise AuraTypeError(f"side column {col.name!r} has values other than {bid_v!r} / {ask_v!r}")
    conv = bool if T.base_type(col.logical) == "bool" else int
    return is_ask, {"type": col.logical, "bid": conv(bid_v), "ask": conv(ask_v)}


def _changes(col: Column) -> np.ndarray:
    """Bool array of length n - 1: True where row i + 1 differs from row i (bit patterns, nulls included)."""
    v = col.values
    if isinstance(v, tuple):
        v = v[0]
    elif col.logical == "fixed_size_binary[16]":
        v = v.reshape(-1, 16)
    elif v.dtype.kind == "f":
        v = v.view(f"u{v.dtype.itemsize}")  # -0.0 != 0.0, NaN == the same NaN
    d = v[1:] != v[:-1]
    if d.ndim == 2:
        d = d.any(axis=1)
    if col.hi is not None:  # a decimal beyond int64: the high words are part of the value
        d |= col.hi[1:] != col.hi[:-1]
    if col.nulls is not None:
        d = d & ~(col.nulls[1:] & col.nulls[:-1]) | (col.nulls[1:] != col.nulls[:-1])
    return d


def _take(col: Column, idx: np.ndarray) -> Column:
    """The rows `idx` of a column: values, nulls, high words and outer type travel together."""
    v = col.values
    if isinstance(v, tuple):
        nv: Any = (np.ascontiguousarray(v[0][idx]), v[1], v[2])
    elif col.logical == "fixed_size_binary[16]":
        nv = np.ascontiguousarray(v.reshape(-1, 16)[idx]).reshape(-1)
    else:
        nv = np.ascontiguousarray(v[idx])
    hi = None
    if col.hi is not None:
        hi = np.ascontiguousarray(col.hi[idx])
        if (hi == (nv >> 63)).all():
            hi = None  # every value taken fits int64
    return Column(col.name, col.logical, nv, None if col.nulls is None else np.ascontiguousarray(col.nulls[idx]),
                  col.outer, hi=hi)


def _split_book(
    cols: dict[str, Column],
    ts: str,
    side: str,
    snapshot: str | None,
    parent_extra: Sequence[str],
    side_values: tuple[Any, Any] | None,
    level_only: Sequence[str] | None = None,
) -> tuple[list[Column], list[tuple[str, int, np.ndarray]], list[Column], dict[str, Any]]:
    """Flat update rows -> (message columns, group counts, level columns, metadata to rebuild the table).

    A new message starts wherever a message column changes or the side goes from ask back to bid, so the
    rows of a message are always "bids then asks" and the flat row order is reproduced exactly on read.
    With `level_only` given, every other column that turns out to be constant within each message (a
    sequence number, a receive time, a symbol) is stored once per message as well.
    """
    names = list(cols)
    pkeys = [ts] + ([snapshot] if snapshot else []) + [p for p in parent_extra if p not in (ts, snapshot)]
    for k in pkeys + [side]:
        if k not in cols:
            raise ValueError(f"no column named {k!r}; available: {names}")
    scol = cols[side]
    is_ask, side_meta = _side_with_values(scol, side_values) if side_values is not None else _side_is_ask(scol)
    if side_meta["bid"] == side_meta["ask"]:  # one value for both sides: the file could not tell them apart
        raise ValueError(f"side_values must be two different values, got {side_values!r}")
    if scol.outer is not None:
        side_meta["outer"] = scol.outer  # string_view, a numeric dictionary: given back on read
    n = len(scol)
    change = np.zeros(n, dtype=np.bool_)
    if n:
        change[0] = True
        change[1:] |= is_ask[:-1] & ~is_ask[1:]
        for k in pkeys:
            change[1:] |= _changes(cols[k])
    starts = np.flatnonzero(change)
    if level_only is not None and n > 1:
        inside = ~change[1:]
        for k in names:
            if k in pkeys or k == side or k in level_only:
                continue
            if not (_changes(cols[k]) & inside).any():
                pkeys.append(k)
    m = len(starts)
    ends = np.append(starts[1:], n)
    n_ask = np.add.reduceat(is_ask.astype(np.int64), starts) if m else np.zeros(0, np.int64)
    n_bid = (ends - starts) - n_ask
    parent = [_take(cols[k], starts) for k in pkeys]
    child = [cols[k] for k in names if k not in pkeys and k != side]
    meta = {"version": 1, "layout": "flat", "side": side, "side_meta": side_meta, "order": names, "message": pkeys}
    return parent, [("bids", -1, n_bid), ("asks", 1, n_ask)], child, meta


def _near_decimal_scale(arr: np.ndarray, max_ulps: int = 4) -> int:
    """Smallest scale s <= 18 where every finite value is within `max_ulps` ULPs of an integer tick / 10^s
    (such as `ticks * 0.01`, which lands 1 ULP off `ticks / 100.0`), or 255 when no decimal grid fits."""
    v = np.asarray(arr)
    if v.dtype not in (np.float32, np.float64) or v.size == 0:
        return 255
    lib = load_lib()
    a = np.ascontiguousarray(v)
    fn = lib.aura_f64_round_scale if a.dtype == np.float64 else lib.aura_f32_round_scale
    return int(fn(a.ctypes.data_as(c_void_p), None, len(a), max_ulps))


def _book_schema(parent: list[Column], child: list[Column], ts: str | None, price: str, qty: str,
                 snapshot: str | None, block_size: int, profile: str, nullable_ts: bool = False,
                 ) -> tuple[Any, list[_BookPlan], list[Column]]:
    """Two-level schema for an order book: message columns, then price (ladder) and quantity (resting state)."""
    lib = load_lib()
    raw = AuraSchemaC()
    lib.aura_schema_init(byref(raw))
    raw.block_target = _check_block_size(block_size)
    raw.profile = _profile_code(profile)
    raw.ts_column = AURA_TS_NONE
    raw.num_groups = 2
    raw.group_names[0].value, raw.group_names[1].value = b"bids", b"asks"
    raw.group_dirs[0], raw.group_dirs[1] = -1, 1
    raw.key_mode = AURA_KEY_GROUP_PRICE
    plans: list[_BookPlan] = []
    for col in parent:
        p = _plan_column(col, exceptions=not (ts is not None and col.name == ts))
        fl = p.flags | (AURA_COL_SNAP_CLEAR if col.name == snapshot else 0)
        if ts is not None and col.name == ts:
            if p.kind not in (AURA_KIND_INT64, AURA_KIND_FLOAT64) or (fl & AURA_COL_NULLABLE and not nullable_ts) \
                    or T.base_type(col.logical) in ("decimal", "duration", "time32", "time64"):
                raise AuraTypeError(f"time column {ts!r} must be a non-null number or timestamp, is {col.logical}")
            idx = _add_column(raw, col, p.kind, 0, p.scale, fl, AURA_OP_STEP, AURA_NO_COLUMN, AURA_NO_COLUMN,
                              AURA_CTX_NONE)
            raw.ts_column = idx
            raw.columns[idx].unit_domain = 1
        else:
            _add_column(raw, col, p.kind, 0, p.scale, fl)
        plans.append(p)
    by = {c.name: c for c in child}
    for nm in (price, qty):
        v = by[nm].values
        if isinstance(v, np.ndarray) and v.dtype == np.uint64 and len(v) and (v > np.uint64(2**63 - 1)).any():
            raise AuraTypeError(
                f"{nm!r} holds uint64 values of 2**63 or more; order-book prices and quantities must fit int64. "
                "Store this table with aura.write() instead."
            )
        if isinstance(v, np.ndarray) and v.dtype.kind == "f" and len(v) and (np.signbit(v) & (v == 0)).any():
            r = int(np.flatnonzero(np.signbit(v) & (v == 0))[0])
            raise AuraTypeError(
                f"{nm!r} holds -0.0 at row {r}; an order-book column stores exact decimals, which have no "
                "negative zero. Replace it with 0.0, or store the table with aura.write() to keep it."
            )
        p = _plan_column(by[nm], exceptions=False)
        if p.kind not in (AURA_KIND_INT64, AURA_KIND_FLOAT64) or p.scale == 255 or p.flags & AURA_COL_NULLABLE \
                or p.bits:
            near_s = 255
            if by[nm].nulls is None and isinstance(v, np.ndarray) and v.dtype in (np.float32, np.float64):
                near_s = _near_decimal_scale(v)
            if near_s != 255:
                a_c = np.ascontiguousarray(v)
                fn_bad = lib.aura_f32_first_inexact if v.dtype == np.float32 else lib.aura_f64_first_inexact
                bad = int(fn_bad(a_c.ctypes.data_as(c_void_p), None, len(a_c), near_s))
                row_info = f"{v[bad]!r} at row {bad} is off the {near_s}-decimal grid by floating-point rounding; " \
                    if bad >= 0 else ""
                raise AuraTypeError(
                    f"{nm!r} must be a non-null integer or exact decimal column to build an order book "
                    f"({row_info}round with np.round(..., {near_s}), or store this table with aura.write() instead)."
                )
            raise AuraTypeError(
                f"{nm!r} must be a non-null integer or exact decimal column to build an order book "
                f"(it is {by[nm].logical} with values that are not exact decimals, or it has nulls/NaN). "
                "Store this table with aura.write() instead."
            )
        if nm == price:
            px_idx = _add_column(raw, by[nm], p.kind, 1, p.scale, p.flags, AURA_OP_LADDER, AURA_NO_COLUMN,
                                 AURA_NO_COLUMN, AURA_CTX_DEPTH8)
            raw.columns[px_idx].unit_domain = 2
        else:
            neg = (np.asarray(by[nm].values) < 0).any()
            if neg:
                raise AuraTypeError(f"{nm!r} has negative values; an order book needs quantities >= 0")
            qi = _add_column(raw, by[nm], p.kind, 1, p.scale, p.flags, AURA_OP_STATE, px_idx, AURA_NO_COLUMN,
                             AURA_CTX_DEPTH8)
            raw.columns[qi].unit_domain = 3
        plans.append(p)
    rest = [c for c in child if c.name not in (price, qty)]
    for col in rest:
        p = _plan_column(col)
        _add_column(raw, col, p.kind, 1, p.scale, p.flags)
        plans.append(p)
    return raw, plans, [by[price], by[qty]] + rest


def _book_writer(path: Any, data: Any, *, ts: str | None, side: str | None, price: str | None, qty: str | None,
                 snapshot: str | None | bool, message_columns: Sequence[str], side_values: tuple[Any, Any] | None,
                 metadata: Mapping[str, bytes | str] | None, block_size: int, profile: str) -> bytes | None:
    raw_cols = T.table_columns(data)
    names = list(raw_cols)
    cols = {n: T.normalize(n, c) for n, c in raw_cols.items()}
    lens = {len(c) for c in cols.values()}
    if len(lens) > 1:
        raise AuraTypeError("columns have different lengths")
    ts = ts or _first_name(names, _BOOK_TS_WORDS)
    side = side or _first_name(names, ("side", "is_bid", "side_is_bid", "is_buy", "is_ask", "bid_ask"))
    price = price or _first_name(names, ("price", "px"))
    qty = qty or _first_name(names, ("qty", "size", "amount", "quantity", "volume", "sz"))
    if snapshot is None:
        snapshot = _first_name(names, ("is_snapshot", "snapshot"))
    elif snapshot is False:
        snapshot = None
    missing = [w for w, v in (("ts", ts), ("side", side), ("price", price), ("qty", qty)) if v is None]
    if missing:
        raise ValueError(
            f"could not find the {'/'.join(missing)} column(s) by name among {names}; "
            f"pass {', '.join(m + '=...' for m in missing)}"
        )
    assert ts and side and price and qty
    if snapshot and T.base_type(cols[snapshot].logical) != "bool":
        raise AuraTypeError(f"snapshot column {snapshot!r} must be boolean, is {cols[snapshot].logical}")
    for k in message_columns:
        if k in (price, qty, side):
            raise ValueError(f"message_columns: {k!r} is the {'side' if k == side else 'price/quantity'} column")
    parent, groups, child, meta = _split_book(cols, ts, side, snapshot, list(message_columns), side_values,
                                              level_only=(price, qty))
    meta.update({"price": price, "qty": qty, "snapshot": snapshot, "ts": ts})
    clear = None
    if snapshot:
        # A snapshot can span several messages (a side that goes back from ask to bid starts a new one).
        # Only the first message of a run of snapshot messages with the same time replaces the book; the
        # rest add to it. That flag is stored in an internal column; the user's column (nulls included)
        # is stored as it is, and a null flag is not a snapshot.
        sc = next(c for c in parent if c.name == snapshot)
        tc = next(c for c in parent if c.name == ts)
        snap = np.asarray(sc.values) != 0
        if sc.nulls is not None:
            snap &= ~np.asarray(sc.nulls, dtype=np.bool_)
        first = snap.copy()
        if len(snap) > 1:
            first[1:] &= ~(snap[:-1] & ~_changes(tc))
        clear = _unique_name("_snapshot_start", names)
        parent = parent + [Column(clear, "bool", first, None)]
        meta["clear"] = clear

    raw, plans, child = _book_schema(parent, child, ts, price, qty, clear, block_size, profile)
    return _write_book_columns(path, raw, plans, parent, groups, child, metadata, meta)


# ----------------------------------------------------------------------------------------------------------
# Wide snapshot tables: one row per snapshot, one price and one quantity column per level and side
# ----------------------------------------------------------------------------------------------------------

_PX_WORDS = ("price", "px", "p")
_QT_WORDS = ("size", "qty", "amount", "quantity", "volume", "vol", "sz", "q", "s", "v")
_WIDE_PATTERNS = (
    # bid_0_price, bids[0].price, bid0px, ask.3.size
    re.compile(r"^(?P<side>bid|ask|b|a)s?[\[._]?(?P<idx>\d+)[\]._]*(?P<what>[a-z]+)$"),
    # bid_price_0, bid_px1, ask_size_03, bp1 / av1
    re.compile(r"^(?P<side>bid|ask|b|a)s?[._]?(?P<what>[a-z]+?)[._]?(?P<idx>\d+)$"),
)


def _wide_layout(names: Sequence[str]) -> dict[str, Any] | None:
    """Recognise a per-level snapshot layout from the column names alone.

    Returns the level columns of each side in depth order, or None. Every level of both sides must have
    one price and one quantity column, the level numbers must be consecutive, and one naming pattern
    must cover all of them; anything less regular is not treated as a book.
    """
    for pat in _WIDE_PATTERNS:
        found: dict[tuple[int, int], dict[str, str]] = {}
        ok = True
        for nm in names:
            m = pat.match(nm.lower())
            if not m:
                continue
            what = m.group("what")
            kind = "px" if what in _PX_WORDS else "qt" if what in _QT_WORDS else None
            if kind is None:
                continue
            key = (0 if m.group("side").startswith("b") else 1, int(m.group("idx")))
            if kind in found.setdefault(key, {}):
                ok = False
                break
            found[key][kind] = nm
        if not ok or not found:
            continue
        sides = []
        for sd in (0, 1):
            idx = sorted(i for (g, i) in found if g == sd)
            if len(idx) < 2 or idx != list(range(idx[0], idx[0] + len(idx))):
                break
            lv = [found[(sd, i)] for i in idx]
            if any("px" not in d or "qt" not in d for d in lv):
                break
            sides.append(lv)
        if len(sides) == 2:
            return {"bids": sides[0], "asks": sides[1]}
    return None


def _unique_name(base: str, taken: Iterable[str]) -> str:
    taken = set(taken)
    name = base
    k = 2
    while name in taken:
        name = f"{base}_{k}"
        k += 1
    return name


def _fold_wide(cols: dict[str, Column], layout: dict[str, Any]) \
        -> tuple[list[Column], list[tuple[str, int, np.ndarray]], list[Column], dict[str, Any]] | None:
    """Wide snapshot columns -> message columns, level counts and (price, quantity) level columns.

    Returns None when the table cannot be rebuilt exactly from that form; the caller then stores it as it is.
    A level may be missing (NaN, or null) only together in price and quantity and only at the deep end of
    its side, which is how feeds pad a book that has fewer levels than the table has columns.
    """
    lv = layout["bids"] + layout["asks"]
    db = len(layout["bids"])
    pxn, qtn = [d["px"] for d in lv], [d["qt"] for d in lv]
    kinds = []
    for group in (pxn, qtn):
        logical = {cols[n].logical for n in group}
        if len(logical) != 1 or next(iter(logical)) not in ("double", "int64") \
                or any(cols[n].outer is not None for n in group):  # a dictionary of numbers: kept as it is
            return None
        kinds.append(next(iter(logical)))
    n = len(cols[pxn[0]].values)
    if n == 0:
        return None
    has_null = any(cols[x].nulls is not None and cols[x].nulls.any() for x in pxn + qtn)

    def stack(group: list[str], logical: str) -> tuple[np.ndarray, np.ndarray | None, np.ndarray | None]:
        v = np.stack([np.asarray(cols[x].values) for x in group], axis=1)
        nl = None
        if has_null:
            nl = np.stack([cols[x].nulls if cols[x].nulls is not None else np.zeros(n, np.bool_) for x in group],
                          axis=1).astype(np.bool_)
        nan = np.isnan(v) if logical == "double" else None
        if nan is not None and nl is not None:
            nan &= ~nl
        return v, nl, (nan if nan is not None and nan.any() else None)

    P, pnull, pnan = stack(pxn, kinds[0])
    Q, qnull, qnan = stack(qtn, kinds[1])
    missing_kind = None
    miss = None
    if has_null:
        if pnan is not None or qnan is not None or not np.array_equal(pnull, qnull):
            return None
        missing_kind, miss = "null", pnull
    elif pnan is not None or qnan is not None:
        if pnan is None or qnan is None or not np.array_equal(pnan, qnan):
            return None
        canon = np.float64("nan").view(np.uint64)
        if (P.view(np.uint64)[pnan] != canon).any() or (Q.view(np.uint64)[pnan] != canon).any():
            return None
        missing_kind, miss = "nan", pnan
    if miss is not None:
        for blk in (miss[:, :db], miss[:, db:]):
            if (blk[:, 1:] < blk[:, :-1]).any():   # a present level below a missing one
                return None
        nb = (db - miss[:, :db].sum(axis=1)).astype(np.int64)
        na = (len(lv) - db - miss[:, db:].sum(axis=1)).astype(np.int64)
        px, qt = P[~miss], Q[~miss]
    else:
        nb = np.full(n, db, np.int64)
        na = np.full(n, len(lv) - db, np.int64)
        px, qt = P.reshape(-1), Q.reshape(-1)
    if (qt < 0).any():
        return None

    level_names = set(pxn + qtn)
    parent = [c for nm, c in cols.items() if nm not in level_names]
    taken = [c.name for c in parent]
    price = _unique_name("price", taken)
    qty = _unique_name("qty", taken + [price])
    snap = _unique_name("is_snapshot", taken + [price, qty])
    parent.append(Column(snap, "bool", np.ones(n, np.bool_), None))
    child = [Column(price, kinds[0], np.ascontiguousarray(px), None), Column(qty, kinds[1], np.ascontiguousarray(qt), None)]
    meta = {"version": 1, "layout": "wide", "order": list(cols), "bids": layout["bids"], "asks": layout["asks"],
            "price": price, "qty": qty, "snapshot": snap, "missing": missing_kind}
    return parent, [("bids", -1, nb), ("asks", 1, na)], child, meta


def _write_wide_book(path: Any, data: Any, *, ts: Any, metadata: Any, block_size: int, profile: str,
                     ) -> Any:
    """Store a wide snapshot table as an order book. Returns NotImplemented when the table is not one."""
    try:
        raw_cols = T.table_columns(data)
    except Exception:
        return NotImplemented
    names = list(raw_cols)
    layout = _wide_layout(names)
    if layout is None:
        return NotImplemented
    cols = {nm: T.normalize(nm, c) for nm, c in raw_cols.items()}
    if len({len(c.values[0]) if isinstance(c.values, tuple) else len(c.values) for c in cols.values()}) > 1:
        return NotImplemented  # the plain writer reports unequal lengths
    folded = _fold_wide(cols, layout)
    if folded is None:
        return NotImplemented
    parent, groups, child, meta = folded
    msg_cols = [c for c in parent if c.name != meta["snapshot"]]
    if ts is False:
        tname = None
    elif isinstance(ts, str):
        if ts not in {c.name for c in msg_cols}:
            return NotImplemented  # the plain writer reports a bad ts= argument
        tname = ts
    else:  # the first timestamp column, else one named like a time
        stamps = [c.name for c in msg_cols if T.base_type(c.logical) == "timestamp"]
        tname = stamps[0] if stamps else _first_name([c.name for c in msg_cols if T.base_type(c.logical) in
                                                      T._INT_TYPES | {"date32", "date64"}], _BOOK_TS_WORDS)
    try:
        raw, plans, child = _book_schema(parent, child, tname, meta["price"], meta["qty"], meta["snapshot"],
                                         block_size, profile, nullable_ts=True)
    except AuraTypeError:
        return NotImplemented  # e.g. prices that are not exact decimals: keep the table as plain columns
    meta["ts"] = tname
    return _write_book_columns(path, raw, plans, parent, groups, child, metadata, meta)


def _unfold_wide(meta: dict[str, Any], want: Sequence[str], px: np.ndarray | None, qt: np.ndarray | None,
                 nb: np.ndarray, na: np.ndarray, as_arrow: bool) -> dict[str, Any]:
    """Level columns of a wide snapshot table from the stored level rows (bids then asks per message)."""
    lv = meta["bids"] + meta["asks"]
    db, d = len(meta["bids"]), len(meta["bids"]) + len(meta["asks"])
    n = len(nb)
    if n and (nb.max() > db or na.max() > d - db):
        raise AuraError("the file is damaged: a snapshot holds more levels than its table has columns")
    full = bool((nb == db).all() and (na == d - db).all())
    where = None
    if not full:
        # position of every stored level inside its message's row of d columns
        tot = nb + na
        start = np.cumsum(tot) - tot
        within = np.arange(int(tot.sum()), dtype=np.int64) - np.repeat(start, tot)
        column = within + np.repeat(db - nb, tot) * (within >= np.repeat(nb, tot))
        where = (np.repeat(np.arange(n, dtype=np.int64), tot), column)
    out: dict[str, Any] = {}
    grids: dict[str, tuple[np.ndarray, np.ndarray | None]] = {}
    for key, flat in (("px", px), ("qt", qt)):
        if flat is None:
            continue
        if full:
            grids[key] = (flat.reshape(n, d), None)
        else:
            if flat.dtype.kind == "f":
                g = np.full((n, d), np.nan, dtype=flat.dtype)
            else:
                g = np.zeros((n, d), dtype=flat.dtype)
            g[where] = flat
            absent = np.ones((n, d), np.bool_)
            absent[where] = False
            grids[key] = (g, absent)
    col_of = {}
    for j, names in enumerate(lv):
        col_of[names["px"]] = ("px", j)
        col_of[names["qt"]] = ("qt", j)
    counts_by_key = {"px": 0, "qt": 0}
    for nm in want:
        counts_by_key[col_of[nm][0]] += 1
    transposed: dict[str, tuple[np.ndarray, np.ndarray | None]] = {}
    for key, (g, absent) in grids.items():
        if counts_by_key[key] > 4 and n > 0:
            transposed[key] = (
                np.ascontiguousarray(g.T),
                np.ascontiguousarray(absent.T) if absent is not None else None,
            )
    as_null = meta.get("missing") == "null"
    for nm in want:
        key, j = col_of[nm]
        if key in transposed:
            gt, at = transposed[key]
            v = gt[j]
            absent_j = at[j] if at is not None else None
        else:
            g, absent = grids[key]
            v = np.ascontiguousarray(g[:, j])
            absent_j = absent[:, j] if absent is not None else None
        out[nm] = _wide_value(v, absent_j, as_null, as_arrow)
    return out


def _wide_value(v: np.ndarray, absent: np.ndarray | None, as_null: bool, as_arrow: bool) -> Any:
    """One level column of a wide snapshot table, from its values and where the level is missing."""
    # a missing level is a null, or a NaN; integer ticks (as_float=False) have no NaN, so they get a mask
    mask = absent if (absent is not None and (as_null or v.dtype.kind != "f")) else None
    if mask is not None and not mask.any():
        mask = None
    if as_arrow:
        return pa.Array.from_buffers(pa.from_numpy_dtype(v.dtype), len(v), [_bitmap(None if mask is None else mask.view(np.uint8)), pa.py_buffer(v)])
    return np.ma.MaskedArray(v, mask=mask) if mask is not None else v


def write_book(
    path: str | os.PathLike[str] | None,
    data: Any,
    *,
    ts: str | None = None,
    side: str | None = None,
    price: str | None = None,
    qty: str | None = None,
    snapshot: str | None | bool = None,
    side_values: tuple[Any, Any] | None = None,
    message_columns: Sequence[str] = (),
    metadata: Mapping[str, bytes | str] | None = None,
    block_size: int = AURA_DEFAULT_BLOCK,
    profile: str = "default",
) -> bytes | None:
    """Store a table of level-2 order-book updates as an order book.

    ``data`` is a flat table with one row per price-level update: a time column, a side column, a price
    and a quantity (quantity 0 removes the level), plus any other columns. The file keeps the resting
    book, so besides getting the same table back with ``aura.read(path)`` you can ask for the top of
    the book at any time without replaying the day::

        aura.write_book("book.aura", updates)
        same = aura.read("book.aura")                         # identical to `updates`
        top5 = aura.read("book.aura", start=t0, end=t1, depth=5)
        # {"ts": (n,), "bid_px": (n, 5), "bid_qty": (n, 5), "ask_px": (n, 5), "ask_qty": (n, 5)}

    Columns are found by name (``ts``/``timestamp``, ``side``/``is_bid``, ``price``, ``qty``/``size``/
    ``amount``, optional boolean ``is_snapshot``) or given explicitly. The side column may hold
    ``"bid"``/``"ask"`` (or buy/sell, b/a), ``0``/``1`` (0 = bid), or a boolean whose name says which side
    is True (``is_bid``, ``is_ask``); for anything else pass ``side_values=(bid_value, ask_value)``.
    Rows are grouped into messages: a message is a run of rows with the same time (and the same values
    in ``message_columns``) in which bids come before asks; a row that goes from ask back to bid starts a
    new message. ``depth=`` gives the book after every message. Rows with ``is_snapshot`` true replace
    the book: the first message of a run of snapshot messages with the same time clears it, and the
    rest of the run adds to it, so a snapshot may list its levels in any side order. A null
    ``is_snapshot`` is not a snapshot. ``message_columns`` lists extra columns that are constant within a
    message (e.g. a sequence number) to store once per message.

    Prices and quantities must be integers or exact decimals that fit int64 (no NaN, nulls or -0.0), and
    quantities must not be negative; a price cannot be ``INT64_MIN``, which ``depth=`` reads with
    ``as_float=False`` use to mark a missing level. For anything else store the table with ``aura.write``.

    Returns None, or the file bytes when ``path`` is None.
    """
    return _book_writer(path, data, ts=ts, side=side, price=price, qty=qty, snapshot=snapshot,
                        message_columns=message_columns, side_values=side_values, metadata=metadata,
                        block_size=block_size, profile=profile)


# ======================================================================================================
# One-shot write
# ======================================================================================================

def _write_impl(path: Any, data: Any, *, ts: Any, metadata: Any, block_size: int, profile: str, fold: bool) -> bytes | None:
    if fold:
        out = _write_wide_book(path, data, ts=ts, metadata=metadata, block_size=block_size, profile=profile)
        if out is not NotImplemented:
            return out
    w = Writer(path, metadata=metadata, ts=ts, block_size=block_size, profile=profile)
    try:
        w.write(data)
        return w.finish()
    except BaseException:
        w.close()
        raise


def write(
    path: str | os.PathLike[str],
    data: Any,
    *,
    ts: str | None | bool = None,
    metadata: Mapping[str, bytes | str] | None = None,
    block_size: int = AURA_DEFAULT_BLOCK,
    profile: str = "default",
    fold: bool = True,
) -> None:
    """Write a table to ``path``. No configuration is needed.

    ``data`` may be a dict of NumPy arrays or lists, a ``pyarrow`` Table or RecordBatch, a pandas or
    polars DataFrame, a NumPy structured array, or a list of row dicts. Supported column types: all
    integer widths, float16/32/64, bool, text, bytes, fixed-size binary, UUIDs, timestamps (any unit and
    time zone), dates, times, durations and decimals up to 128 bits. Nulls are supported in every type
    (Arrow nulls, NumPy masked arrays, ``None`` in object arrays, ``NaT``). Nested (list/struct) columns are
    rejected with an explanation.

    The round trip is exact: ``aura.read`` returns the same column names and order, dtypes, values
    (floats bit for bit, including NaN and -0.0) and nulls. How each column is stored is the core's choice,
    made from the first ``block_size`` rows: float columns of exact decimals (prices, sizes) are stored as
    integers, a value off that grid as an exception; nothing is ever rounded.

    Parameters
    ----------
    ts:          name of the time column that ``start=``/``end=`` filter on. Default: the first timestamp
                 column in the table's column order (so the order of the columns can choose it), else an
                 integer column named like ``ts``/``time``/``timestamp``. ``False`` = none. ``aura.info``
                 names the column a file has.
    metadata:    ``{str: str | bytes}`` stored in the file and returned by ``aura.info``.
    block_size:  rows per independently decodable block (default 65536). Smaller blocks make narrow
                 time-range reads cheaper and files slightly larger.
    profile:     ``"fast"``, ``"default"`` or ``"small"`` - encoder effort.
    fold:        a table of order-book snapshots with one price and one quantity column per level
                 (``bid_0_price``, ``bid_0_size``, ... or ``bids[0].price``, ``bids[0].amount``, ...) is stored
                 as an order book, which is usually much smaller; ``aura.read`` still returns the same
                 table, and ``depth=K`` reads work on it. With ``as_float=False`` its level columns come
                 back as ticks of the book's price and quantity scale (``aura.info`` lists it), with
                 missing levels masked. ``False`` stores the columns as they are.

    For order-book updates see :func:`write_book`. To append batches see :class:`Writer`.
    The file is written to a temporary name and renamed into place, replacing any existing file.
    """
    _write_impl(path, data, ts=ts, metadata=metadata, block_size=block_size, profile=profile, fold=fold)


def write_bytes(
    data: Any,
    *,
    ts: str | None | bool = None,
    metadata: Mapping[str, bytes | str] | None = None,
    block_size: int = AURA_DEFAULT_BLOCK,
    profile: str = "default",
    fold: bool = True,
) -> bytes:
    """Like :func:`write` but returns the encoded file as ``bytes`` (readable with ``aura.read(bytes)``)."""
    out = _write_impl(None, data, ts=ts, metadata=metadata, block_size=block_size, profile=profile, fold=fold)
    assert out is not None
    return out


# ======================================================================================================
# Reading
# ======================================================================================================

_TEXT_BASES = T._STRINGY | {"dictionary", "fixed_size_binary", "null"}


def _check_metadata(f: _File) -> None:
    """Refuse order-book metadata (the JSON this binding stores in the header) that does not fit the file's
    columns. The core checks the column descriptions; this keeps a damaged or hand-edited header from
    reaching the code that rebuilds books from that metadata."""

    def bad(key: str, why: str) -> None:
        raise AuraError(f"the file's {key} metadata is damaged: {why}")

    if f.book is None:
        if T.META_BOOK in f.meta:
            bad(T.META_BOOK, "not valid JSON")
        return
    bk = f.book
    names = set(f.names)
    axis = {f.names[i]: int(f.sc.columns[i].axis) for i in range(f.ncolumns)}

    def strlist(v: Any) -> bool:
        return isinstance(v, list) and all(isinstance(x, str) for x in v) and len(set(v)) == len(v)

    if not isinstance(bk, dict) or bk.get("layout") not in ("flat", "wide") or f.ngroups != 2:
        bad(T.META_BOOK, "unknown layout, or the file is not a two-sided book")
    if not strlist(bk.get("order")):
        bad(T.META_BOOK, "the column order is missing")
    need = ("price", "qty") if bk["layout"] == "wide" else ()
    for k in ("price", "qty", "clear"):
        if (k in need or bk.get(k) is not None) and not (isinstance(bk.get(k), str) and bk[k] in names):
            bad(T.META_BOOK, f"its {k} column is not a stored column")
    if bk["layout"] == "flat":
        sm = bk.get("side_meta")
        if not isinstance(bk.get("side"), str) or bk["side"] in names or not strlist(bk.get("message")) \
                or not isinstance(sm, dict) or not isinstance(sm.get("type"), str):
            bad(T.META_BOOK, "side column description missing")
        if "outer" in sm and not isinstance(sm["outer"], str):
            bad(T.META_BOOK, "the side column's outer type is not a string")
        sb = T.base_type(sm["type"])
        vals = (sm.get("bid"), sm.get("ask"))
        if sb == "bool":
            good = all(isinstance(v, bool) for v in vals)
        elif sb in T._INT_TYPES:
            info = np.iinfo(np.dtype(sb))
            good = all(type(v) is int and info.min <= v <= info.max for v in vals)
        else:
            good = sb in _TEXT_BASES and all(isinstance(v, str) for v in vals)
        if not good or vals[0] == vals[1]:
            bad(T.META_BOOK, "the side values do not fit the side column's type")
        if not all(n in names or n == bk["side"] for n in bk["order"]):
            bad(T.META_BOOK, "the column order names columns the file does not store")
    else:
        sides = (bk.get("bids"), bk.get("asks"))
        good = all(isinstance(v, list) and 0 < len(v) <= 4096 and all(
            isinstance(d, dict) and isinstance(d.get("px"), str) and isinstance(d.get("qt"), str) for d in v)
            for v in sides)
        if not good:
            bad(T.META_BOOK, "the level columns are not described")
        levels = [d[k] for v in sides for d in v for k in ("px", "qt")]
        snap = bk.get("snapshot")
        msg = [n for n in f.names if axis[n] == 0 and n != snap]
        if len(set(levels)) != len(levels) or set(levels) & names or not isinstance(snap, str) \
                or snap not in names or sorted(bk["order"]) != sorted(msg + levels) \
                or bk.get("missing") not in (None, "nan", "null"):
            bad(T.META_BOOK, "the level columns do not match the stored columns")


_METADATA_OK: set[Any] = set()  # header metadata (and stored columns) that _check_metadata accepted


def _read_error(rc: int, what: str = "") -> Exception:
    """The exception for a failed read call, with the core's message."""
    raw = load_lib().aura_last_error()
    msg = (raw.decode("utf-8", errors="replace") if raw else "") or _ERR_HINTS.get(rc) or f"error {rc}"
    msg = f"{what}: {msg}" if what else msg
    cls = {-1: ValueError, -2: MemoryError, -11: KeyError}.get(rc, AuraError)
    if rc == -3:
        cls = FileNotFoundError if msg.startswith("no such file") else \
            IsADirectoryError if "is a directory" in msg else OSError
    return cls(msg)


class _File:
    """An open Aura file: the core's handle, its column descriptions and metadata."""

    def __init__(self, source: Any, verify_crc: bool) -> None:
        self.lib = load_lib()
        self.ptr = c_void_p()
        self._keep = None
        if isinstance(source, (bytes, bytearray, memoryview)):
            buf = np.frombuffer(source, dtype=np.uint8)
            self._keep = buf
            rc = self.lib.aura_file_open_mem(byref(self.ptr), buf.ctypes.data_as(POINTER(c_uint8)), buf.size,
                                             int(verify_crc))
        else:
            try:
                path = os.fsencode(source)
            except TypeError:
                raise TypeError(f"aura.read expects a file path or bytes, got {type(source).__name__}") from None
            rc = self.lib.aura_file_open_path(byref(self.ptr), path, int(verify_crc))
        if rc != 0:
            raise _read_error(rc)
        self.sc = self.lib.aura_file_schema(self.ptr).contents
        self.ncolumns = int(self.sc.num_columns)
        self.names = [_column_name(self.sc.columns[i]) for i in range(self.ncolumns)]
        self.ngroups = int(self.sc.num_groups)
        self.meta: dict[str, bytes] = {}
        for m in range(self.lib.aura_file_meta_count(self.ptr)):
            k = self.lib.aura_file_meta_key(self.ptr, m).decode("utf-8", errors="replace")
            vlen = c_uint32()
            vp = self.lib.aura_file_meta_val(self.ptr, m, byref(vlen))
            self.meta[k] = ctypes.string_at(vp, vlen.value) if vlen.value else b""
        self.ts_idx = int(self.sc.ts_column) if self.sc.ts_column >= 0 else None
        self.book: dict[str, Any] | None = None
        mb = self.meta.get(T.META_BOOK)
        if mb is not None:
            try:
                self.book = json.loads(mb.decode("utf-8"))
            except ValueError:
                self.book = None
            key = (mb, self.ngroups, tuple((self.names[i], self.sc.columns[i].axis) for i in range(self.ncolumns)))
            if key not in _METADATA_OK:
                try:
                    _check_metadata(self)
                except BaseException:
                    self.close()
                    raise
                if len(mb) <= 1 << 16:  # keep the remembered headers small
                    if len(_METADATA_OK) >= 256:
                        _METADATA_OK.clear()
                    _METADATA_OK.add(key)

    def close(self) -> None:
        if self.ptr:
            self.lib.aura_file_close(self.ptr)
            self.ptr = c_void_p()

    def __enter__(self) -> _File:
        return self

    def __exit__(self, *exc: Any) -> None:
        self.close()

    def logical(self, i: int) -> tuple[str, str | None]:
        return T.logical_of(self.sc.columns[i].logical)

    def order(self) -> list[int]:
        """Stored columns in the order they were written."""
        out = (c_uint32 * max(self.ncolumns, 1))()
        self.lib.aura_file_order(self.ptr, out)
        return list(out[:self.ncolumns])

    def natural(self) -> list[str]:
        """The names a read returns by default, in order."""
        if self.book is not None and self.ngroups == 2:
            if self.book.get("layout") == "wide":
                return list(self.book["order"])
            if self.book.get("layout") == "flat":
                return [n for n in self.book["order"] if n == self.book["side"] or n in self.names]
        return [self.names[i] for i in self.order()]


# ------------------------------------------------------------------------------------------------------
# Results of the core: arrays that wrap its buffers
# ------------------------------------------------------------------------------------------------------

class _Result:
    """Owner of a core result (aura_read, or one block of aura_scan): arrays handed out are views of its buffers."""

    def __init__(self, lib: Any, ptr: c_void_p, flags: int, owned: bool = True) -> None:
        self.lib, self.ptr, self.flags, self.owned = lib, ptr, flags, owned
        self.rows = int(lib.aura_result_rows(ptr))
        self.cols = [lib.aura_result_column(ptr, k).contents for k in range(lib.aura_result_ncolumns(ptr))]

    def __del__(self) -> None:
        if self.owned and self.ptr:
            self.lib.aura_result_free(self.ptr)

    def view(self, addr: int | None, n: int, dt: Any) -> np.ndarray:
        """n items of dtype dt at addr, kept alive by this result (a copy for a scan's block result)."""
        dt = np.dtype(dt)
        if not n or not addr:
            return np.zeros(n, dt)
        buf = (ctypes.c_uint8 * (n * dt.itemsize)).from_address(addr)
        if not self.owned:  # a scan's result lives until the next block: copy
            return np.frombuffer(bytes(buf), dtype=dt).copy()
        buf._owner = self  # type: ignore[attr-defined]
        return np.frombuffer(buf, dtype=dt)

    def buffer(self, addr: int | None, nbytes: int) -> Any:
        if not addr or not nbytes:
            return pa.py_buffer(b"")
        if not self.owned:
            return pa.py_buffer(ctypes.string_at(addr, nbytes))
        return pa.foreign_buffer(addr, nbytes, base=self)

    def counts(self, g: int) -> np.ndarray:
        return self.view(self.lib.aura_result_level_counts(self.ptr, g), self.rows, np.int64)

    def groups(self) -> np.ndarray:
        return self.view(self.lib.aura_result_groups(self.ptr), self.rows, np.uint8)


_NP_TYPE = {T.T_BOOL: np.bool_, T.T_INT8: np.int8, T.T_INT16: np.int16, T.T_INT32: np.int32, T.T_INT64: np.int64,
            T.T_UINT8: np.uint8, T.T_UINT16: np.uint16, T.T_UINT32: np.uint32, T.T_UINT64: np.uint64,
            T.T_FLOAT16: np.float16, T.T_FLOAT32: np.float32, T.T_FLOAT64: np.float64, T.T_DATE32: np.int32,
            T.T_TIME32: np.int32}


def _values(r: _Result, o: Any) -> np.ndarray:
    """The values of a fixed-width output column as NumPy (in the type's own width)."""
    t, vt, n = int(o.type.type), int(o.values_type), int(o.length)
    if vt == T.T_DECIMAL:  # a decimal's width, or 16 bytes of an int64 lane beyond 64 bits
        w = int(o.value_bytes)
        a = r.view(o.values, n * (w // 4 if w == 4 else w // 8), np.int32 if w == 4 else np.int64)
        return a if w <= 8 else a.reshape(n, w // 8)
    if t in (T.T_UUID, T.T_FIXED_BINARY):
        return r.view(o.values, n * int(o.type.fixed_width or 16), np.uint8).reshape(n, -1)
    return r.view(o.values, n * max(int(o.list_size), 1), _NP_TYPE.get(vt, np.int64))


def _text_objects(r: _Result, o: Any, binary: bool) -> np.ndarray:
    """A text column as a NumPy object array (str, or bytes when binary), None for nulls."""
    n, nulls = int(o.length), _null_bytes(r, o)
    if o.dict_offsets:  # ids + the dictionary: one object per entry
        nd = int(o.dict_len)
        words = _arrow_text(r, o.dict_offsets, o.dict_offsets_width, o.dict_bytes, nd, None, binary) \
            if pa is not None else None
        objs = np.empty(nd + 1, dtype=object)
        if words is not None:
            objs[:nd] = words.to_numpy(zero_copy_only=False)
        else:
            offs = r.view(o.dict_offsets, nd + 1, np.int32 if o.dict_offsets_width == 4 else np.int64)
            raw = r.view(o.dict_bytes, int(offs[-1]), np.uint8).tobytes()
            for k in range(nd):
                piece = raw[int(offs[k]):int(offs[k + 1])]
                objs[k] = piece if binary else piece.decode("utf-8", errors="replace")
        ids = r.view(o.values, n, np.int32)
        if nulls is not None:
            ids = np.where(nulls != 0, np.int32(nd), ids)
        return objs[ids]
    if pa is not None:
        return _arrow_text(r, o.offsets, o.offsets_width, o.values, n, _bitmap(nulls), binary) \
            .to_numpy(zero_copy_only=False)
    offs = r.view(o.offsets, n + 1, np.int32 if o.offsets_width == 4 else np.int64)
    raw = r.view(o.values, int(offs[-1]), np.uint8).tobytes()
    res = np.empty(n, dtype=object)
    for k in range(n):
        piece = raw[int(offs[k]):int(offs[k + 1])]
        res[k] = None if nulls is not None and nulls[k] else (piece if binary else piece.decode("utf-8"))
    return res


def _null_bytes(r: _Result, o: Any) -> np.ndarray | None:
    """1 per null row (None when there is none), from the bytes or the validity bitmap of the result"""
    if not o.null_count:
        return None
    n = int(o.length)
    if r.flags & AURA_OUT_NULL_BYTES:
        return r.view(o.validity, n, np.uint8)
    return (np.unpackbits(r.view(o.validity, (n + 7) // 8, np.uint8), bitorder="little")[:n] == 0).view(np.uint8)


def _bitmap(nulls: np.ndarray | None) -> Any:
    return None if nulls is None else pa.py_buffer(np.packbits(nulls == 0, bitorder="little"))


def _arrow_text(r: _Result, offs: int, width: int, data: int, n: int, valid: Any, binary: bool) -> Any:
    ow = np.int32 if width == 4 else np.int64
    o_buf = r.buffer(offs, (n + 1) * np.dtype(ow).itemsize)
    total = int(np.frombuffer(o_buf, ow)[-1]) if n else 0
    t = (pa.binary() if binary else pa.string()) if width == 4 else (pa.large_binary() if binary else pa.large_string())
    return pa.Array.from_buffers(t, n, [valid, o_buf, r.buffer(data, total)])


def _to_numpy(r: _Result, o: Any, lg: str) -> Any:
    """One output column as NumPy: the dtype of its type, a masked array when it holds nulls (NaT for times,
    None in object arrays)."""
    t, n = int(o.type.type), int(o.length)
    b = T.base_type(lg)
    if t == T.T_NULL:
        return np.ma.masked_all(n, dtype=np.bool_)
    if t in (T.T_STRING, T.T_BINARY) or (t == T.T_FIXED_BINARY and (o.offsets or o.dict_offsets)):
        return _text_objects(r, o, t != T.T_STRING or "binary" in T.dict_value_type(lg))
    nulls = _null_bytes(r, o)
    if t == T.T_FIXED_BINARY and int(o.type.fixed_width) != 16:
        rows = _values(r, o)
        out: Any = np.array([None if nulls is not None and nulls[k] else bytes(rows[k]) for k in range(n)], dtype=object)
        return out
    out = _values(r, o)
    if o.values_type == T.T_DECIMAL and out.ndim == 2:  # ticks of 128 / 256 bits
        lo, hi = out[:, 0], out[:, 1]
        if (hi == (lo >> 63)).all() and (out.shape[1] == 2 or (out[:, 2:] == (hi >> 63)[:, None]).all()):
            out = np.ascontiguousarray(lo)
        else:
            out = np.array([(int(h) << 64) | (int(x) & 0xFFFFFFFFFFFFFFFF) for x, h in zip(lo, hi)], dtype=object)
    elif t in (T.T_TIMESTAMP, T.T_DURATION, T.T_DATE32, T.T_DATE64):
        dt = T.numpy_dtype(lg)
        out = out.view(dt) if out.dtype.itemsize == 8 else out.astype(dt)
        if nulls is not None:
            out = out.copy()
            out[nulls != 0] = np.array("NaT", dtype=dt)
            return out
    elif t in (T.T_TIME32,):
        out = out.astype(np.int64)
    elif o.list_size:
        out = out.reshape(n, int(o.list_size))
    if b == "bool":
        out = out.view(np.bool_)
    if nulls is not None:
        mask = nulls != 0
        return np.ma.masked_array(out, mask=np.repeat(mask[:, None], out.shape[1], axis=1) if out.ndim == 2 else mask)
    return out


def _to_arrow(r: _Result, o: Any, lg: str, outer: str | None) -> Any:
    """One output column as a pyarrow Array of the type that was written (its buffers are the result's)."""
    t, vt, n = int(o.type.type), int(o.values_type), int(o.length)
    if t == T.T_NULL:
        return pa.nulls(n)
    valid = r.buffer(o.validity, (n + 7) // 8) if o.null_count else None
    target = T.arrow_type(lg)
    if t in (T.T_STRING, T.T_BINARY) or (t == T.T_FIXED_BINARY and (o.offsets or o.dict_offsets)):
        binary = t != T.T_STRING
        if o.dict_offsets:
            words = _arrow_text(r, o.dict_offsets, o.dict_offsets_width, o.dict_bytes, int(o.dict_len), None, binary)
            idx = pa.Array.from_buffers(pa.int32(), n, [valid, r.buffer(o.values, 4 * n)])
            out = pa.DictionaryArray.from_arrays(idx, words.cast(target.value_type)
                                                 if pa.types.is_dictionary(target) else words)
        else:
            out = _arrow_text(r, o.offsets, o.offsets_width, o.values, n, valid, binary)
    elif t == T.T_BOOL:
        out = pa.Array.from_buffers(pa.bool_(), n, [valid, r.buffer(o.values, (n + 7) // 8)])
    else:
        width = {T.T_DECIMAL: int(o.type.dec_width), T.T_FIXED_BINARY: int(o.type.fixed_width), T.T_UUID: 16}.get(
            t, np.dtype(_NP_TYPE.get(vt, np.int64)).itemsize)
        if vt == T.T_DECIMAL and int(o.value_bytes) != int(o.type.dec_width):
            # an int64 lane of an explicit-schema file with values beyond 64 bits: as a 128-bit decimal
            scale = int(o.type.dec_scale) if t == T.T_DECIMAL else 0
            return pa.Array.from_buffers(pa.decimal128(38, scale), n, [valid, r.buffer(o.values, 16 * n)])
        if vt != t:  # ticks or doubles of a decimal-stored column
            target = pa.int64() if vt == T.T_INT64 else pa.float64()
            width = 8
        if t == T.T_DECIMAL and vt == t and target.bit_width != 8 * width:  # a pyarrow without decimal32/64
            wide = _values(r, o).astype(np.int64)
            words = np.empty((n, 2), np.int64)
            words[:, 0], words[:, 1] = wide, wide >> 63
            out = pa.Array.from_buffers(pa.decimal128(target.precision, target.scale), n,
                                        [valid, pa.py_buffer(words)])
            return out.cast(target) if out.type != target else out
        out = pa.Array.from_buffers(target, n, [valid, r.buffer(o.values, width * n)])
    if out.type != target:
        out = out.cast(target)
    return _cast_outer(out, outer)


def _cast_outer(out: Any, outer: Any) -> Any:
    """An Arrow array of a column's plain stored type -> its `outer` type (string_view, a numeric dictionary)."""
    if isinstance(outer, str):
        try:
            target = T.outer_type(outer)
        except (ValueError, AttributeError):
            return out  # written with a pyarrow type this one does not have; the plain type is still right
        if pa.types.is_dictionary(target) and not pa.types.is_dictionary(out.type):
            out = out.dictionary_encode()
        if out.type != target:
            out = out.cast(target)
    return out


def _wrap(f: _File, r: _Result, as_arrow: bool) -> dict[str, Any]:
    """Every output column of a result, by name."""
    out = {}
    for o in r.cols:
        name = o.name.decode("utf-8", errors="replace")
        if o.column == AURA_NO_COLUMN:  # the depth view's lists
            out[name] = _to_numpy(r, o, "double" if o.values_type == T.T_FLOAT64 else "int64")
            continue
        lg, outer = f.logical(int(o.column))
        out[name] = _to_arrow(r, o, lg, outer) if as_arrow else _to_numpy(r, o, lg)
    return out


# ------------------------------------------------------------------------------------------------------
# Arguments to the core
# ------------------------------------------------------------------------------------------------------

def _time_value(val: Any, what: str, keep: list[Any]) -> Any:
    """A start=/end= value (or a where= value of a time column) as the core's AuraValue."""
    v = AuraValueC()
    if val is None:
        return None
    if isinstance(val, (bool, np.bool_)):
        raise TypeError(f"{what} must be a time, not a bool")
    if isinstance(val, (int, np.integer)):
        iv = int(val)
        if iv >= 2**63:
            v.kind, v.u = AURA_V_UINT, min(iv, 2**64 - 1) if iv < 2**64 else 2**64 - 1
            if iv >= 2**64:  # beyond every value: as a float, which the core rounds toward the range
                v.kind, v.f = AURA_V_FLOAT, float(iv)
        elif iv < -(2**63):
            v.kind, v.f = AURA_V_FLOAT, float(iv)
        else:
            v.kind, v.i = AURA_V_INT, iv
    elif isinstance(val, (float, np.floating)):
        v.kind, v.f = AURA_V_FLOAT, float(val)
    elif isinstance(val, str):
        raw = val.encode("utf-8")
        keep.append(raw)
        v.kind, v.text, v.len = AURA_V_TEXT, raw, len(raw)
    elif isinstance(val, np.datetime64):
        ns = int(val.astype("datetime64[ns]").astype(np.int64))
        v.kind, v.i, v.nanos = AURA_V_TIME, ns // 10**9, ns % 10**9
    elif isinstance(val, _dt.datetime):
        if val.tzinfo is not None:
            off = val.utcoffset() or _dt.timedelta(0)
            val = val.replace(tzinfo=None) - off
        days = (val.date() - _dt.date(1970, 1, 1)).days
        v.kind = AURA_V_TIME
        v.i = days * 86400 + val.hour * 3600 + val.minute * 60 + val.second
        v.nanos = val.microsecond * 1000 + int(getattr(val, "nanosecond", 0))
    elif isinstance(val, _dt.date):
        v.kind, v.i = AURA_V_DATE, (val - _dt.date(1970, 1, 1)).days
    else:
        raise TypeError(f"unsupported time value {val!r}")
    return v


def _check_threads(threads: Any) -> int:
    if isinstance(threads, bool) or not isinstance(threads, (int, np.integer)) or threads < 0:
        raise ValueError(f"threads must be a whole number of threads (0 = automatic), got {threads!r}")
    return int(threads)


def _options(names: Sequence[str] | None, start: Any, end: Any, view: int, flags: int, threads: int,
             verify_crc: bool, keep: list[Any], depth: int = 0, rows: np.ndarray | None = None) -> Any:
    o = AuraReadOptionsC()
    if names is not None:
        arr = (c_char_p * max(len(names), 1))(*[n.encode("utf-8") for n in names])
        keep.append(arr)
        o.columns, o.ncolumns = arr, len(names)
    for field, val in (("start", start), ("end", end)):
        v = _time_value(val, f"{field}=", keep)
        if v is not None:
            keep.append(v)
            setattr(o, field, ctypes.pointer(v))
    if rows is not None:
        rows = np.ascontiguousarray(rows, dtype=np.uint8)
        keep.append(rows)
        o.keep, o.nkeep = rows.ctypes.data, len(rows)
    o.view, o.depth, o.out_flags, o.nthreads, o.verify_crc = view, depth, flags, threads, int(verify_crc)
    return o


def _core_read(f: _File, names: Sequence[str] | None, start: Any, end: Any, *, view: int = 0, flags: int = 0,
               threads: int = 0, verify_crc: bool = True, depth: int = 0, rows: np.ndarray | None = None) -> _Result:
    keep: list[Any] = []
    o = _options(names, start, end, view, flags, threads, verify_crc, keep, depth, rows)
    ptr = c_void_p()
    rc = f.lib.aura_read(f.ptr, byref(o), byref(ptr))
    if rc != 0:
        raise _read_error(rc)
    return _Result(f.lib, ptr, flags)


def _flags(as_arrow: bool, as_float: bool) -> int:
    if as_arrow:
        return AURA_OUT_TEXT_DICT_HELD | (0 if as_float else AURA_OUT_TICKS)
    return AURA_OUT_BOOL_BYTES | AURA_OUT_NULL_BYTES | AURA_OUT_TEXT_DICT | \
        (AURA_OUT_DEC_F64 if as_float else AURA_OUT_TICKS)


# ------------------------------------------------------------------------------------------------------
# where=: equality and membership on the values a read returns (moves into the core with step P-C)
# ------------------------------------------------------------------------------------------------------

def _unpack_where_values(name: str, raw: Any) -> tuple[bool, list[Any]]:
    if isinstance(raw, np.ndarray):
        if raw.ndim == 0:
            items = [raw.item()]
        elif raw.ndim == 1:
            items = raw.tolist()
        else:
            raise ValueError(f"where[{name!r}] array must be 1-dimensional")
    elif isinstance(raw, (list, tuple, set, frozenset)):
        items = list(raw)
    else:
        items = [raw]
    return any(x is None for x in items), [x for x in items if x is not None]


def _where_column(f: _File, r: _Result, o: Any, raw: Any) -> np.ndarray:
    """Rows of output column o (NumPy layouts: bytes for bools and nulls, ids + dictionary for text) whose value
    is one of the values of where[name] (None: a null row)."""
    i = int(o.column)
    name = f.names[i]
    lg = f.logical(i)[0]
    t, n = int(o.type.type), int(o.length)
    want_null, vals = _unpack_where_values(name, raw)
    nulls = _null_bytes(r, o)
    if t == T.T_NULL:
        return np.full(n, want_null)
    m = np.zeros(n, np.bool_)
    text = t in (T.T_STRING, T.T_BINARY) or (t == T.T_FIXED_BINARY and int(o.type.fixed_width) != 16)
    if text:
        binary = t != T.T_STRING
        enc = set()
        for x in vals:
            if binary:
                if not isinstance(x, (bytes, bytearray, memoryview)):
                    raise TypeError(f"where[{name!r}]: expected bytes for binary column, got {type(x).__name__}")
                enc.add(bytes(x))
            else:
                if not isinstance(x, str):
                    raise TypeError(f"where[{name!r}]: expected str for text column, got {type(x).__name__}")
                enc.add(x.encode("utf-8"))
        if enc and o.dict_offsets:
            nd = int(o.dict_len)
            offs = r.view(o.dict_offsets, nd + 1, np.int32 if o.dict_offsets_width == 4 else np.int64)
            data = r.view(o.dict_bytes, int(offs[-1]) if nd else 0, np.uint8).tobytes()
            lut = np.array([data[int(offs[k]):int(offs[k + 1])] in enc for k in range(nd)] + [False], np.bool_)
            m = lut[r.view(o.values, n, np.int32)]
        elif enc:
            if t == T.T_FIXED_BINARY and not o.offsets:
                rows = _values(r, o)
                keys = np.frombuffer(b"".join(e for e in enc if len(e) == rows.shape[1]) or b"", f"V{rows.shape[1]}")
                m = np.isin(np.ascontiguousarray(rows).view(f"V{rows.shape[1]}").ravel(), keys)
            else:
                objs = _text_objects(r, o, binary)
                keys = enc if binary else {e.decode("utf-8") for e in enc}
                m = np.fromiter((x in keys for x in objs), np.bool_, n)
    elif t in (T.T_UUID, T.T_FIXED_BINARY):
        b16 = []
        for x in vals:
            if isinstance(x, _uuid.UUID):
                b16.append(x.bytes)
            elif isinstance(x, (bytes, bytearray, memoryview)):
                if len(bytes(x)) == 16:
                    b16.append(bytes(x))
            else:
                raise TypeError(f"where[{name!r}]: expected 16-byte bytes or UUID, got {type(x).__name__}")
        if b16:
            keys = np.frombuffer(b"".join(sorted(set(b16))), "V16")
            m = np.isin(np.ascontiguousarray(_values(r, o)).view("V16").ravel(), keys)
    elif t == T.T_BOOL:
        for x in vals:
            if not isinstance(x, (bool, np.bool_)):
                raise TypeError(f"where[{name!r}]: expected bool, got {type(x).__name__}")
        v = r.view(o.values, n, np.uint8) != 0 if r.flags & AURA_OUT_BOOL_BYTES else \
            np.unpackbits(r.view(o.values, (n + 7) // 8, np.uint8), bitorder="little")[:n].view(np.bool_)
        for x in set(bool(x) for x in vals):
            m |= v == x
    elif t in (T.T_TIMESTAMP, T.T_DATE32, T.T_DATE64, T.T_TIME32, T.T_TIME64, T.T_DURATION):
        targets = []
        for x in vals:
            if isinstance(x, (bool, np.bool_)):
                raise TypeError(f"where[{name!r}]: expected a time or an int, got bool")
            if isinstance(x, (int, np.integer)):
                targets.append(int(x))
                continue
            got = _exact_time(f, i, x, name)
            if got is not None:
                targets.append(got)
        targets = [x for x in targets if -(2**63) <= x < 2**63]
        if targets:
            m = np.isin(_values(r, o).astype(np.int64), np.array(sorted(set(targets)), np.int64))
    elif t in (T.T_FLOAT16, T.T_FLOAT32, T.T_FLOAT64):
        dt = _NP_TYPE[t]
        v = _values(r, o)
        if o.values_type == T.T_INT64:  # ticks (as_float=False)
            v = (v / 10.0 ** int(f.sc.columns[i].scale)).astype(dt)
        want_nan, cast = False, []
        for x in vals:
            if isinstance(x, (bool, np.bool_)) or not isinstance(x, (int, np.integer, float, np.floating, _decimal.Decimal)):
                raise TypeError(f"where[{name!r}]: expected number, got {type(x).__name__}")
            fx = float(x)
            if _math.isnan(fx):
                want_nan = True
                continue
            with np.errstate(over="ignore", invalid="ignore"):
                cx = dt(fx)
            if _math.isinf(fx) or not np.isinf(cx):
                cast.append(cx)
        if cast:
            m = np.isin(v, np.unique(np.array(cast, dtype=dt)))
        if want_nan:
            m |= np.isnan(v)
    elif t == T.T_DECIMAL:
        scale = int(o.type.dec_scale)
        pairs = []
        for x in vals:
            if isinstance(x, (bool, np.bool_)) or not isinstance(x, (int, np.integer, float, np.floating, _decimal.Decimal, str)):
                raise TypeError(f"where[{name!r}]: expected Decimal or number, got {type(x).__name__}")
            try:
                dx = _decimal.Decimal(str(x)) if isinstance(x, (float, np.floating)) else _decimal.Decimal(x)
            except _decimal.InvalidOperation:
                continue
            if not dx.is_finite():
                continue
            scaled = dx.scaleb(scale)
            if scaled == scaled.to_integral_value() and -(1 << 127) <= int(scaled) < (1 << 127):
                pairs.append(int(scaled))
        v = _values(r, o)
        if pairs and o.values_type == T.T_FLOAT64:  # decimals read as doubles (a NumPy scan): the nearest double
            m = np.isin(v, np.array([float(_decimal.Decimal(p).scaleb(-scale)) for p in set(pairs)], np.float64))
        elif pairs and v.ndim == 1:
            m = np.isin(v.astype(np.int64), np.array([p for p in set(pairs) if -(2**63) <= p < 2**63], np.int64))
        elif pairs:
            for p in set(pairs):
                lo = (p & 0xFFFFFFFFFFFFFFFF) - ((p & (1 << 63)) << 1)
                hi = ((p >> 64) & 0xFFFFFFFFFFFFFFFF) - (((p >> 64) & (1 << 63)) << 1)
                m |= (v[:, 0] == lo) & (v[:, 1] == hi)
    elif t in _NP_TYPE:  # integers
        u64 = t == T.T_UINT64
        targets = []
        for x in vals:
            if isinstance(x, (bool, np.bool_)) or not isinstance(x, (int, np.integer, float, np.floating)):
                raise TypeError(f"where[{name!r}]: expected number for integer column, got {type(x).__name__}")
            if isinstance(x, (float, np.floating)):
                if not _math.isfinite(float(x)) or float(x) != _math.trunc(float(x)):
                    continue
                x = int(x)
            info_ = np.iinfo(_NP_TYPE[t])
            if info_.min <= int(x) <= info_.max:
                targets.append(int(x))
        if targets:
            m = np.isin(_values(r, o), np.array(sorted(set(targets)), np.uint64 if u64 else np.int64))
    else:
        raise TypeError(f"where[{name!r}]: unsupported column type {lg!r}")
    if nulls is not None:
        m = np.where(nulls != 0, want_null, m)
    return m


def _exact_time(f: _File, i: int, x: Any, name: str) -> int | None:
    """The value of time column i that the moment (or duration) x is exactly, or None."""
    keep: list[Any] = []
    if isinstance(x, (np.timedelta64, _dt.timedelta)):
        ns = int(x.astype("timedelta64[ns]").astype(np.int64)) if isinstance(x, np.timedelta64) else \
            ((x.days * 86400 + x.seconds) * 10**6 + x.microseconds) * 1000
        v = AuraValueC(kind=AURA_V_TIME, i=ns // 10**9, nanos=ns % 10**9)
    else:
        if isinstance(x, (float, np.floating, str)) and not isinstance(x, str):
            raise TypeError(f"where[{name!r}]: expected a time or an int, got {type(x).__name__}")
        v = _time_value(x, f"where[{name!r}]", keep)
    out = c_int64()
    rc = f.lib.aura_file_time_ticks(f.ptr, i, byref(v), byref(out))
    if rc < 0:
        raise _read_error(rc, f"where[{name!r}]")
    return int(out.value) if rc == 1 else None


def _side_rows(name: str, book: dict[str, Any], raw: Any, groups: np.ndarray) -> np.ndarray:
    """where= on the side column of a flat book: rows whose group (0 bid, 1 ask) has one of the side values."""
    _, vals = _unpack_where_values(name, raw)
    sm = book["side_meta"]
    lg = sm["type"]
    if "binary" in T.dict_value_type(lg) or "binary" in lg:
        words, typ = (str(sm["bid"]).encode("utf-8"), str(sm["ask"]).encode("utf-8")), (bytes, bytearray, memoryview)
    elif T.base_type(lg) == "bool":
        words, typ = (bool(sm["bid"]), bool(sm["ask"])), (bool, np.bool_)
    elif isinstance(sm["bid"], str):
        words, typ = (sm["bid"], sm["ask"]), (str,)
    else:
        words, typ = (sm["bid"], sm["ask"]), (int, np.integer, float, np.floating)
    want = [False, False]
    for x in vals:
        if not isinstance(x, typ) or (typ[0] is int and isinstance(x, (bool, np.bool_))):
            raise TypeError(f"where[{name!r}]: expected {typ[0].__name__}, got {type(x).__name__}")
        x = bytes(x) if typ[0] is bytes else (bool(x) if typ[0] is bool else x)
        want[0] |= x == words[0]
        want[1] |= x == words[1]
    return np.array(want, np.bool_)[groups]


def _rebuild_side(meta: dict[str, Any], is_ask: np.ndarray, as_arrow: bool) -> Any:
    sm = meta["side_meta"]
    lg = sm["type"]
    b = T.base_type(lg)
    if b == "bool":
        vals = np.where(is_ask, bool(sm["ask"]), bool(sm["bid"]))
        return _cast_outer(pa.array(vals), sm.get("outer")) if as_arrow else vals
    if b in T._INT_TYPES:
        vals = np.where(is_ask, sm["ask"], sm["bid"]).astype(b)
        return _cast_outer(pa.array(vals), sm.get("outer")) if as_arrow else vals
    if "binary" in T.dict_value_type(lg) or "binary" in lg:
        words = np.array([str(sm["bid"]).encode("utf-8"), str(sm["ask"]).encode("utf-8")], dtype=object)
    else:
        words = np.array([sm["bid"], sm["ask"]], dtype=object)
    if as_arrow:
        d = pa.array([sm["bid"], sm["ask"]], type=pa.string())
        target = T.arrow_type(lg)
        if not pa.types.is_dictionary(target):
            out = d.take(pa.array(is_ask.astype(np.int8)))
            return _cast_outer(out.cast(target) if out.type != target else out, sm.get("outer"))
        out = pa.DictionaryArray.from_arrays(pa.array(is_ask.astype(np.int8)), d)
        out = out.cast(target) if pa.types.is_dictionary(target) else out.cast(pa.string()).cast(target)
        return _cast_outer(out, sm.get("outer"))
    return words.take(is_ask.view(np.uint8) if is_ask.dtype == np.bool_ else is_ask.astype(np.intp))


def _wide_level_names(meta: dict[str, Any]) -> set[str]:
    return {d[k] for d in meta["bids"] + meta["asks"] for k in ("px", "qt")}


def _requested(f: _File, natural: list[str], columns: Iterable[str] | None) -> list[str]:
    if columns is None:
        return natural
    req = list(columns)
    known = set(natural)
    for nm in req:
        if nm not in known:
            raise KeyError(f"no column named {nm!r}; available: {natural}")
    if len(set(req)) != len(req):
        raise ValueError("`columns` lists a name twice")
    return req


def _check_where(f: _File, natural: list[str], where: Mapping[str, Any] | None) -> None:
    for nm in where or ():
        if nm not in natural:
            raise KeyError(f"no column named {nm!r}; available: {natural}")


def _where_rows(f: _File, where: Mapping[str, Any], view: int, start: Any, end: Any, threads: int,
                verify_crc: bool) -> np.ndarray:
    """The rows of a read (view, window) that every where= entry matches."""
    side = f.book["side"] if (f.book and f.book.get("layout") == "flat" and view == AURA_VIEW_TABLE) else None
    stored = [nm for nm in where if nm != side]
    for nm in stored:
        if view == AURA_VIEW_LEVELS and f.sc.columns[f.names.index(nm)].axis == 1:
            raise ValueError(f"where cannot filter level column {nm!r} when reading a two-level book with nested=True")
    r = _core_read(f, stored, start, end, view=view, threads=threads, verify_crc=verify_crc,
                   flags=AURA_OUT_BOOL_BYTES | AURA_OUT_NULL_BYTES | AURA_OUT_TEXT_DICT | AURA_OUT_TICKS)
    m = np.ones(r.rows, np.bool_)
    for nm, o in zip(stored, r.cols):
        m &= _where_column(f, r, o, where[nm])
    if side is not None and side in where:
        m &= _side_rows(side, f.book, where[side], r.groups())  # type: ignore[arg-type]
    return m


def _wide_parts(f: _File, r: _Result, msg: list[str], lvl: list[str], as_arrow: bool) -> dict[str, Any]:
    """Message columns and the unfolded level columns of a wide book from a levels-view result."""
    meta = f.book
    assert meta is not None
    parts = {}
    by = {o.name.decode("utf-8"): o for o in r.cols}
    for nm in msg:
        lg, outer = f.logical(int(by[nm].column))
        parts[nm] = _to_arrow(r, by[nm], lg, outer) if as_arrow else _to_numpy(r, by[nm], lg)
    if lvl:
        px = _values(r, by[meta["price"]]) if meta["price"] in by else None
        qt = _values(r, by[meta["qty"]]) if meta["qty"] in by else None
        parts.update(_unfold_wide(meta, lvl, px, qt, r.counts(0), r.counts(1), as_arrow))
    return parts


def _wide_stored(meta: dict[str, Any], msg: list[str], lvl: list[str]) -> list[str]:
    levels = meta["bids"] + meta["asks"]
    return msg + [meta[k] for k, tag in (("price", "px"), ("qty", "qt")) if any(d[tag] in lvl for d in levels)]


def _wide_rows(f: _File, where: Mapping[str, Any], start: Any, end: Any, as_float: bool, threads: int,
               verify_crc: bool) -> np.ndarray:
    meta = f.book
    assert meta is not None
    levels = _wide_level_names(meta)
    msg = [nm for nm in where if nm not in levels]
    lvl = [nm for nm in where if nm in levels]
    r = _core_read(f, _wide_stored(meta, msg, lvl), start, end, view=AURA_VIEW_LEVELS, threads=threads,
                   verify_crc=verify_crc, flags=AURA_OUT_BOOL_BYTES | AURA_OUT_NULL_BYTES | AURA_OUT_TEXT_DICT |
                   AURA_OUT_TICKS)
    m = np.ones(r.rows, np.bool_)
    by = {o.name.decode("utf-8"): o for o in r.cols}
    for nm in msg:
        m &= _where_column(f, r, by[nm], where[nm])
    if lvl:
        # level values are compared in the columns' own units (floats, not ticks), whatever as_float is
        rf = _core_read(f, _wide_stored(meta, [], lvl), start, end, view=AURA_VIEW_LEVELS, threads=threads,
                        verify_crc=verify_crc, flags=AURA_OUT_NULL_BYTES)
        unfolded = _wide_parts(f, rf, [], lvl, False)
        for nm in lvl:
            m &= _match_unfolded(nm, where[nm], unfolded[nm], meta.get("missing") == "nan")
    return m


def _match_unfolded(name: str, raw: Any, col: Any, nan_missing: bool, scale: int | None = None) -> np.ndarray:
    """where= on a level column of a wide book (values in the column's own units; `scale`: col holds the ticks of a
    column stored at that scale)."""
    want_null, vals = _unpack_where_values(name, raw)
    want_nan, nums = False, []
    for x in vals:
        if isinstance(x, (bool, np.bool_)) or not isinstance(x, (int, np.integer, float, np.floating, _decimal.Decimal)):
            raise TypeError(f"where[{name!r}]: expected number, got {type(x).__name__}")
        if _math.isnan(float(x)):
            want_nan = True
        else:
            nums.append(float(x))
    is_masked = isinstance(col, np.ma.MaskedArray)
    data = np.asarray(col.data if is_masked else col)
    mask = np.asarray(np.ma.getmaskarray(col), dtype=np.bool_) if is_masked else None
    dv = data.astype(np.float64)
    if scale is not None and data.dtype.kind in "iu":
        dv = dv / 10.0 ** scale
    if nan_missing and mask is not None and (data.dtype.kind == "f" or scale is not None):
        dv, mask = np.where(mask, np.nan, dv), None
    m = np.isin(dv, np.array(nums, np.float64)) if nums else np.zeros(len(dv), np.bool_)
    if want_nan:
        m |= np.isnan(dv)
    if mask is not None:
        m = np.where(mask, want_null, m)
    return m


def read(
    source: str | os.PathLike[str] | bytes | bytearray | memoryview,
    *,
    columns: Iterable[str] | None = None,
    start: Any = None,
    end: Any = None,
    where: Mapping[str, Any] | None = None,
    depth: int | None = None,
    as_arrow: bool = False,
    as_float: bool = True,
    nested: bool = False,
    replay: bool = False,
    threads: int = 0,
    verify_crc: bool = True,
    _counts: bool = False,
) -> Any:
    """Read an Aura file (a path, or the bytes of a file).

    Returns ``{name: numpy array}`` with the dtypes that were written, or a ``pyarrow.Table`` with the
    original schema when ``as_arrow=True``.

    Parameters
    ----------
    columns:   names to read, in the order wanted (default: all, in the order written). Only the listed
               columns and the ones they are predicted from are decoded.
    start,end: inclusive time range on the file's time column. Accepts an integer in the column's own
               unit, an ISO 8601 string (``"2026-01-07T14:30:00Z"``; no zone means UTC), a ``datetime``,
               a ``date`` or a ``numpy.datetime64``. A ``date`` (or ``"YYYY-MM-DD"``) is midnight UTC as
               ``start`` and the end of that day as ``end``; a time between two ticks of the column is
               rounded toward the range. For a plain integer time column the unit (s, ms, us or ns) is
               guessed from the size of the stored values, which is reliable for dates after 1973. Rows
               whose time is null are never in a range.
    where:     row equality / membership filters ``{column_name: value_or_values}`` (ANDed across keys).
               A sequence, set or 1-D array matches any listed value; ``None`` matches nulls. Blocks
               without a matching row are not decoded for the other columns.
    depth:     for order-book files, return the top ``depth`` (1..64) resting levels after every message
               instead of the update rows: the time column (under its own name; absent when the file
               has none) and ``bid_px``, ``bid_qty``, ``ask_px``, ``ask_qty`` as ``(messages, depth)``
               arrays, best level first. Missing levels are NaN price / 0 quantity; with
               ``as_float=False`` (integer ticks) a missing level's price is ``INT64_MIN``
               (``np.iinfo(np.int64).min``, which no stored price can be, while 0 can) and its quantity
               0. A level whose quantity is 0 is not resting. Not combinable with ``columns``,
               ``where``, ``nested`` or ``as_arrow``. For tables written with ``write_book`` a message
               is a run of rows with the same time and message columns in which bids come before asks
               (a row that goes from ask back to bid starts a new one); for a wide snapshot table,
               every row.
    as_arrow:  return a ``pyarrow.Table`` (requires pyarrow).
    as_float:  ``False`` returns columns stored at a decimal scale as their integer ticks and decimal
               columns as their unscaled integers (see ``aura.info`` for scales). By default those come
               back as floats; a decimal column comes back to NumPy as the nearest double (NumPy has no
               decimal type) and exactly as a pyarrow decimal with ``as_arrow=True``.
    nested:    for order-book files, return message columns, level columns and ``_bids_count`` /
               ``_asks_count`` separately instead of the original flat table.
    replay:    for order-book files, return the replay arrays (docs/replay.md) of the blocks the time range
               touches: ``{"blocks": [per block: index, size, price, start, clear_group, clear_index arrays
               and row0, group0, bid_levels], "group_rows": ..., "columns": {message column: stored values}}``,
               NumPy views of the core's buffers. Not combinable with the other read options.
    threads:   decoder threads (0 = automatic).
    verify_crc: verify block checksums (default True).

    Nulls in NumPy results: a column that contains nulls comes back as a ``numpy.ma.MaskedArray``
    (object arrays use ``None``, datetimes use ``NaT``); columns without nulls are plain arrays.
    """
    if as_arrow and pa is None:
        raise ImportError("as_arrow=True needs pyarrow (pip install pyarrow)")
    if columns is not None and isinstance(columns, (str, bytes)):
        columns = [columns]  # type: ignore[list-item]
    if where is not None and not isinstance(where, Mapping):
        raise TypeError("where must be a mapping of {column_name: value_or_values}")
    threads = _check_threads(threads)
    with _File(source, verify_crc) as f:
        if replay:
            if depth is not None or columns is not None or where is not None or nested or as_arrow:
                raise ValueError("replay=True returns its own arrays and cannot be combined with other read options")
            return _read_replay(f, start, end, threads, verify_crc)
        if depth is not None:
            if isinstance(depth, bool) or not isinstance(depth, (int, np.integer)):
                raise TypeError(f"depth must be a whole number of levels (1..64), got {depth!r}")
            if columns is not None or where is not None or nested or as_arrow:
                raise ValueError(
                    "depth= returns its own arrays and cannot be combined with columns=, where=, nested= or as_arrow="
                )
            r = _core_read(f, None, start, end, view=AURA_VIEW_DEPTH, depth=int(depth), threads=threads,
                           verify_crc=verify_crc, flags=_flags(False, as_float))
            return _wrap(f, r, False)
        book = f.book if (f.book is not None and f.ngroups == 2 and not nested) else None
        layout = book.get("layout") if book else None
        natural = f.natural() if book else [f.names[i] for i in f.order()]
        req = _requested(f, natural, columns)
        _check_where(f, natural, where)
        flags = _flags(as_arrow, as_float)
        if layout == "wide":
            levels = _wide_level_names(book)  # type: ignore[arg-type]
            msg = [nm for nm in req if nm not in levels]
            lvl = [nm for nm in req if nm in levels]
            rows = _wide_rows(f, where, start, end, as_float, threads, verify_crc) if where else None
            r = _core_read(f, _wide_stored(book, msg, lvl), start, end, view=AURA_VIEW_LEVELS, flags=flags,  # type: ignore[arg-type]
                           threads=threads, verify_crc=verify_crc, rows=rows)
            parts = _wide_parts(f, r, msg, lvl, as_arrow)
            result = {nm: parts[nm] for nm in req}
            return (pa.table(result) if result else pa.table({})) if as_arrow else result
        side = book["side"] if layout == "flat" else None  # type: ignore[index]
        view = AURA_VIEW_TABLE if (layout == "flat" or f.ngroups == 0) else AURA_VIEW_LEVELS
        rows = _where_rows(f, where, view, start, end, threads, verify_crc) if where else None
        r = _core_read(f, [nm for nm in req if nm != side], start, end, view=view, flags=flags, threads=threads,
                       verify_crc=verify_crc, rows=rows)
        cols = _wrap(f, r, as_arrow)
        result = {nm: _rebuild_side(book, r.groups().view(np.bool_), as_arrow) if nm == side else cols[nm]  # type: ignore[arg-type]
                  for nm in req}
        if f.ngroups > 0 and layout != "flat" and (columns is None or _counts):
            for g in range(f.ngroups):
                gn = f.sc.group_names[g].value.decode("utf-8", errors="replace")
                result[f"_{gn}_count"] = pa.array(r.counts(g)) if as_arrow else r.counts(g)
        if as_arrow:
            if f.ngroups > 0 and layout != "flat" and len({len(v) for v in result.values()}) > 1:
                raise AuraError(
                    "a two-level file read with nested=True has message and level columns of different "
                    "lengths and cannot be one Arrow table; use as_arrow=False, or select columns of one level"
                )
            return pa.table(result) if result else pa.table({})
        return result


def read_table(source: Any, **kwargs: Any) -> Any:
    """``aura.read(source, as_arrow=True, ...)``: return a ``pyarrow.Table`` with the original schema."""
    kwargs["as_arrow"] = True
    return read(source, **kwargs)


def read_pandas(source: Any, **kwargs: Any) -> Any:
    """Read into a pandas DataFrame (requires pandas and pyarrow)."""
    try:
        import pandas  # noqa: F401
    except ImportError:
        raise ImportError("aura.read_pandas needs pandas (pip install pandas)") from None
    return read_table(source, **kwargs).to_pandas()


class _Replay:
    """Owner of the core's replay result: the arrays handed out are views of its buffers."""
    def __init__(self, lib: Any, ptr: c_void_p) -> None:
        self.lib, self.ptr = lib, ptr

    def __del__(self) -> None:
        self.lib.aura_replay_free(self.ptr)

    def view(self, addr: int | None, n: int, dt: Any) -> np.ndarray:
        if not n:
            return np.empty(0, dt)
        buf = (ctypes.c_uint8 * (n * np.dtype(dt).itemsize)).from_address(addr)
        buf._owner = self  # type: ignore[attr-defined]
        a = np.frombuffer(buf, dtype=dt)
        a.flags.writeable = False
        return a


def _read_replay(f: _File, start: Any, end: Any, threads: int, verify_crc: bool) -> dict[str, Any]:
    if f.ngroups != 2 or f.sc.key_mode != AURA_KEY_GROUP_PRICE:
        raise AuraError("replay=True needs an order-book file (written with aura.write_book)")
    b0, b1 = c_int64(0), c_int64(int(f.lib.aura_file_num_blocks(f.ptr)))
    if start is not None or end is not None:  # the blocks the window touches
        r = _core_read(f, [], start, end, view=AURA_VIEW_LEVELS, threads=threads, verify_crc=verify_crc)
        f.lib.aura_result_blocks(r.ptr, byref(b0), byref(b1))
    ptr = c_void_p()
    _check(f.lib.aura_file_read_replay(f.ptr, b0.value, b1.value, int(threads), int(verify_crc),
                                       AURA_REPLAY_GROUP_COLUMNS, byref(ptr)), "read failed")
    h, lib, blocks = _Replay(f.lib, ptr), f.lib, []
    for i in range(lib.aura_replay_num_blocks(ptr)):
        o = lib.aura_replay_block(ptr, i).contents
        it, st = np.dtype(f"uint{o.index_width}"), np.dtype(np.uint32 if o.size_width == 32 else np.int64)
        blocks.append({"row0": o.row0, "group0": o.group0, "bid_levels": o.bid_levels,
                       "index": h.view(o.index, o.rows, it), "size": h.view(o.size, o.rows, st),
                       "price": h.view(o.price, o.levels, np.int64), "start": h.view(o.start, o.levels, st),
                       "clear_group": h.view(o.clear_group, o.clears, np.uint32),
                       "clear_index": h.view(o.clear_index, o.clears, np.uint32)})
    ng, kinds = lib.aura_replay_groups(ptr), {AURA_KIND_BOOL: np.uint8, AURA_KIND_STR: np.int32}
    cols = {f.names[i]: h.view(lib.aura_replay_group_column(ptr, i, None), ng, kinds.get(c.phys_kind, np.int64))
            for i, c in enumerate(f.sc.columns[:f.ncolumns]) if c.axis == 0 and c.phys_kind != AURA_KIND_BYTES16}
    return {"blocks": blocks, "group_rows": h.view(lib.aura_replay_group_rows(ptr), ng, np.int64), "columns": cols}


def scan(
    source: str | os.PathLike[str] | bytes | bytearray | memoryview,
    *,
    columns: Iterable[str] | None = None,
    start: Any = None,
    end: Any = None,
    where: Mapping[str, Any] | None = None,
    as_arrow: bool = False,
    as_float: bool = True,
    threads: int = 0,
    verify_crc: bool = True,
) -> Iterator[Any]:
    """Iterate over a file one block at a time (about 65,536 rows) in bounded memory.

    Yields ``{name: numpy array}`` (or a ``pyarrow.RecordBatch`` with ``as_arrow=True``) per block, with
    the same dtypes ``aura.read`` returns. Arrays are fresh copies and safe to keep. ``columns``,
    ``start``, ``end``, ``where`` and ``threads`` mean what they mean for :func:`read`; blocks outside the
    time range or without matching rows are skipped. A missing file or an unknown column name is reported
    by this call, before the first block is asked for.

    For files written with ``write_book`` the message and level columns of a block have different lengths
    and ``_bids_count`` / ``_asks_count`` say how many levels belong to each message.
    """
    if as_arrow and pa is None:
        raise ImportError("as_arrow=True needs pyarrow (pip install pyarrow)")
    if columns is not None and isinstance(columns, (str, bytes)):
        columns = [columns]  # type: ignore[list-item]
    if where is not None and not isinstance(where, Mapping):
        raise TypeError("where must be a mapping of {column_name: value_or_values}")
    threads = _check_threads(threads)
    with _File(source, verify_crc) as f:  # fail now, not at the first next()
        plan = _scan_plan(f, list(columns) if columns is not None else None, dict(where) if where else None)
        keep: list[Any] = []
        o = _options(plan[0], start, end, AURA_VIEW_LEVELS if f.ngroups else AURA_VIEW_TABLE, 0, 1, verify_crc, keep)
        ptr = c_void_p()
        rc = f.lib.aura_scan_open(byref(ptr), f.ptr, byref(o))
        if rc != 0:
            raise _read_error(rc)
        f.lib.aura_scan_close(ptr)
    return _scan_blocks(source, plan, start, end, dict(where) if where else None, as_arrow, as_float, threads,
                        verify_crc)


def _scan_plan(f: _File, columns: list[str] | None, where: dict[str, Any] | None) \
        -> tuple[list[str], list[str], list[str], list[str]]:
    """(stored columns to decode, output names, message names, level names) of a scan."""
    wide = f.book if (f.book is not None and f.book.get("layout") == "wide" and f.ngroups == 2) else None
    natural = list(wide["order"]) if wide is not None else [f.names[i] for i in f.order()]
    req = _requested(f, natural, columns)
    _check_where(f, natural, where)
    levels = _wide_level_names(wide) if wide is not None else set()
    for nm in where or ():
        if nm not in levels and f.sc.columns[f.names.index(nm)].axis == 1:
            raise ValueError(f"where cannot filter level column {nm!r} in scan() of a two-level book")
    if wide is None:
        return list(dict.fromkeys(req + list(where or ()))), req, [], []
    msg = [nm for nm in req if nm not in levels]
    lvl = [nm for nm in req if nm in levels]
    wmsg = [nm for nm in where or () if nm not in levels]
    wlvl = [nm for nm in where or () if nm in levels]
    return _wide_stored(wide, list(dict.fromkeys(msg + wmsg)), lvl + wlvl), req, msg, lvl


def _scan_blocks(source: Any, plan: tuple[list[str], list[str], list[str], list[str]], start: Any, end: Any,
                 where: dict[str, Any] | None, as_arrow: bool, as_float: bool, threads: int,
                 verify_crc: bool) -> Iterator[Any]:
    stored, req, msg, lvl = plan
    f = _File(source, verify_crc)
    sc = c_void_p()
    try:
        keep: list[Any] = []
        wide = f.book if msg or lvl else None
        o = _options(stored, start, end, AURA_VIEW_LEVELS if f.ngroups else AURA_VIEW_TABLE, _flags(as_arrow, as_float),
                     threads, verify_crc, keep)
        rc = f.lib.aura_scan_open(byref(sc), f.ptr, byref(o))
        if rc != 0:
            raise _read_error(rc)
        res, blk = c_void_p(), c_int64()
        while True:
            rc = f.lib.aura_scan_next(sc, byref(res), byref(blk))
            if rc < 0:
                raise _read_error(rc)
            if rc == 0:
                break
            r = _Result(f.lib, res, o.out_flags, owned=False)
            counts = [r.counts(g) for g in range(f.ngroups)]
            if wide is not None:
                parts = _wide_parts(f, r, list(dict.fromkeys(msg + [n for n in where or () if n in stored])),
                                    list(dict.fromkeys(lvl + [n for n in where or () if n not in stored])), as_arrow)
            else:
                parts = _wrap(f, r, as_arrow)
            if where:
                m = np.ones(r.rows, np.bool_)
                by = {c.name.decode("utf-8"): c for c in r.cols}
                for nm, val in where.items():
                    if wide is not None and nm not in by:
                        col = parts[nm]
                        if as_arrow:
                            col = np.ma.masked_array(col.to_numpy(zero_copy_only=False), mask=col.is_null().to_numpy())
                        px = any(d["px"] == nm for d in wide["bids"] + wide["asks"])
                        src = by[wide["price"] if px else wide["qty"]]
                        ticks = src.values_type == T.T_INT64 and int(src.type.type) != T.T_INT64
                        m &= _match_unfolded(nm, val, col, wide.get("missing") == "nan",
                                             int(f.sc.columns[src.column].scale) if ticks else None)
                    else:
                        m &= _where_column(f, r, by[nm], val)
                if not m.any():
                    continue
                if not m.all():
                    cm = np.repeat(m, sum(counts)) if f.ngroups else None
                    for nm in list(parts):
                        lv = wide is None and f.ngroups and f.sc.columns[f.names.index(nm)].axis == 1
                        parts[nm] = parts[nm].filter(pa.array(cm if lv else m)) if as_arrow else \
                            parts[nm][cm if lv else m]
                    counts = [c[m] for c in counts]
            out = {nm: parts[nm] for nm in req}
            if wide is None:
                for g in range(f.ngroups):
                    gn = f.sc.group_names[g].value.decode("utf-8", errors="replace")
                    out[f"_{gn}_count"] = pa.array(counts[g]) if as_arrow else counts[g]
            if as_arrow and (f.ngroups == 0 or wide is not None):
                yield pa.RecordBatch.from_arrays(list(out.values()), names=list(out.keys()))
            else:
                yield out
    finally:
        if sc:
            f.lib.aura_scan_close(sc)
        f.close()


def _table_columns_info(f: _File, book: dict[str, Any], stored: list[dict[str, Any]]) -> list[dict[str, Any]]:
    """Column descriptions of the table ``read`` returns from a book file, in its order. Columns that exist
    only in the book's form (the side of a flat table, the level columns of a wide one) say what they are
    rebuilt from and have no ``compressed_bytes`` of their own; ``stored_columns`` has those."""
    by = {c["name"]: c for c in stored}
    out: list[dict[str, Any]] = []
    levels = {}
    if book.get("layout") == "wide":
        for g, side in (("bids", "bid"), ("asks", "ask")):
            for j, d in enumerate(book[g]):
                levels[d["px"]] = (book["price"], side, j)
                levels[d["qt"]] = (book["qty"], side, j)
    for nm in book["order"]:
        if nm in levels:
            src, side, j = levels[nm]
            s = by[src]
            out.append({**s, "name": nm, "stored_as": src, "side": side, "depth_index": j,
                        "compressed_bytes": None, "nullable": book.get("missing") is not None})
        elif book.get("layout") == "flat" and nm == book.get("side"):
            out.append({"name": nm, "type": book["side_meta"]["type"], "storage": "group", "decimals": None,
                        "nullable": False, "exceptions": False, "level": "level", "predictor": None, "refers_to": [],
                        "context": None, "stored_as": "group counts", "compressed_bytes": None})
        elif nm in by:
            out.append(by[nm])
    return out


def _value_of(v: Any) -> Any:
    return int(v.i) if v.kind == AURA_V_INT else int(v.u) if v.kind == AURA_V_UINT else float(v.f)


def info(source: str | os.PathLike[str] | bytes | bytearray | memoryview) -> dict[str, Any]:
    """Describe a file without decoding it.

    Returns ``rows``, ``columns`` (name, original ``type``, physical ``storage``, ``decimals``,
    ``nullable``, chosen ``predictor``, what it ``refers_to`` and its ``compressed_bytes``), ``blocks``,
    ``block_size``, the time column (the column ``start``/``end`` filter on: unless the writer was told,
    the first timestamp column) and its ``time_range``, user ``metadata`` and, for order books,
    ``levels``. ``file_bytes`` is the whole file; ``overhead_bytes`` is the part that belongs to no
    column (header, block directory, row counts, order-book seeds).

    For a file written with ``write_book`` or a wide snapshot table stored as a book, ``columns`` lists
    the table that ``read`` returns; columns rebuilt from the book (the side, the per-level columns) name
    the stored column they come from in ``stored_as`` and have ``compressed_bytes`` None.
    ``stored_columns`` lists what is stored, with sizes that add up to ``file_bytes - overhead_bytes``.
    """
    with _File(source, True) as f:
        lib = f.lib
        fi = AuraFileInfoC()
        _check(lib.aura_file_info(f.ptr, byref(fi)), "info")
        sizes = (c_int64 * (f.ncolumns + 1))()
        _check(lib.aura_file_column_bytes(f.ptr, sizes), "info")
        name = lib.aura_code_name
        cols = []
        for i in f.order():
            sl = f.sc.columns[i]
            refs = [f.names[r] for r in (sl.ref_a, sl.ref_b) if r < f.ncolumns]
            cols.append({
                "name": f.names[i],
                "type": f.logical(i)[0],
                "storage": name(1, int(sl.phys_kind)).decode(),
                "decimals": None if sl.scale == 255 or sl.phys_kind not in (AURA_KIND_INT64, AURA_KIND_FLOAT64)
                or (sl.phys_kind == AURA_KIND_INT64 and sl.scale == 0) else int(sl.scale),
                "nullable": bool(sl.column_flags & AURA_COL_NULLABLE),
                "exceptions": bool(sl.column_flags & AURA_COL_EXCEPTIONS),
                "level": "message" if sl.axis == 0 else "level",
                "predictor": name(2, int(sl.pred_op)).decode(),
                "refers_to": refs,
                "context": name(3, int(sl.ctx_mode)).decode(),
                "compressed_bytes": int(sizes[i]),
            })
        flat_book = f.book is not None and f.book.get("layout") == "flat"
        stored = cols
        if f.book is not None and f.book.get("layout") in ("flat", "wide") and f.ngroups == 2:
            cols = _table_columns_info(f, f.book, cols)
        out = {
            "rows": int(fi.level_rows) if flat_book else int(fi.rows),
            "columns": cols,
            "blocks": int(fi.blocks),
            "block_size": int(fi.block_rows),
            "time_column": f.names[fi.time_column] if fi.time_column >= 0 else None,
            "time_range": (_value_of(fi.time_min), _value_of(fi.time_max)) if fi.has_time_range else None,
            "metadata": {k: v for k, v in f.meta.items() if not k.startswith("aura:")},
            "order_book": f.ngroups > 0,
            "file_bytes": int(fi.file_bytes),
        }
        out["overhead_bytes"] = out["file_bytes"] - sum(int(sizes[i]) for i in range(f.ncolumns))
        if f.ngroups > 0:
            out["messages"] = int(fi.rows)
            out["levels"] = int(fi.level_rows)
            out["book_layout"] = (f.book or {}).get("layout", "nested")
            out["stored_columns"] = stored
        # Names kept for older callers
        out["parent_rows"], out["child_rows"], out["num_blocks"] = int(fi.rows), int(fi.level_rows), int(fi.blocks)
        return out
