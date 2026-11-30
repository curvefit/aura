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
import stat as _stat
import uuid as _uuid
from ctypes import POINTER, byref, c_int32, c_int64, c_uint8, c_uint32, c_void_p
from dataclasses import dataclass
from fractions import Fraction as _Fraction
from pathlib import Path
from typing import Any, Callable, Iterable, Iterator, Mapping, Sequence

import numpy as np

from . import _types as T
from ._core import (
    AURA_CTX_AUTO,
    AURA_CTX_DEPTH8,
    AURA_CTX_DT6,
    AURA_CTX_DT_FLIP4,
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
    AURA_TEXT_UUID,
    AURA_OP_AUTO,
    AURA_OP_CLAMP_HI,
    AURA_OP_CLAMP_LO,
    AURA_OP_DIFF,
    AURA_OP_FLIP,
    AURA_OP_GRID,
    AURA_OP_LADDER,
    AURA_OP_RAW,
    AURA_OP_SIGNED_STEP,
    AURA_OP_STATE,
    AURA_OP_STEP,
    AURA_ORDER_AUTO,
    AURA_ORDER_F16,
    AURA_ORDER_F32,
    AURA_ORDER_F64,
    AURA_ORDER_INT64,
    AURA_ORDER_UINT64,
    AURA_OUT_BITMAP_NULLS,
    AURA_OUT_BITMAP_VALS,
    AURA_OUT_F64,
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
    AuraArrayInC,
    AuraBlockBufC,
    AuraColInC,
    AuraColumnSpecC,
    AuraMetaC,
    AuraRelationC,
    AuraWriteOptionsC,
    AuraColOutC,
    AuraMaskC,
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

_OP_NAMES = {
    0: "raw", 1: "step", 2: "grid", 3: "signed_step", 4: "flip", 5: "diff", 6: "diff_prev",
    7: "clamp_hi", 8: "clamp_lo", 9: "product", 10: "ladder", 11: "state", 12: "key_step", 13: "key_state",
    14: "delta_diff", 15: "float_expr", 16: "follow", 255: "auto",
}
_CTX_NAMES = {0: "none", 1: "zero2", 2: "dt6", 3: "dt_flip4", 4: "sign3", 5: "depth8", 6: "price_path5", 255: "auto"}
_KIND_NAMES = {0: "int64", 1: "float64", 2: "bool", 3: "bytes16", 4: "str"}
_KIND_DEFAULT_LOGICAL = {0: "int64", 1: "double", 2: "bool", 3: "fixed_size_binary[16]", 4: "string"}

_TS_NAMES = ("ts", "time", "timestamp", "datetime", "date", "t")
_TS_NAME_RE = re.compile(r"(^|_)(ts|time|timestamp|datetime)(_|$)|time$|timestamp$", re.IGNORECASE)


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
        return pa.Array.from_buffers(pa.from_numpy_dtype(v.dtype), len(v), [_validity(mask), pa.py_buffer(v)])
    return np.ma.MaskedArray(v, mask=mask) if mask is not None else v


def _wide_direct_ok(f: _File, columns: Sequence[int]) -> bool:
    """Can the core write the level columns of this wide book straight into one array per column?"""
    if f.ngroups != 2 or not hasattr(f.lib, "aura_file_read_wide"):
        return False
    for i in columns:
        sl = f.sc.columns[i]
        if sl.axis != 1 or int(sl.phys_kind) not in (AURA_KIND_INT64, AURA_KIND_FLOAT64) or \
                sl.column_flags & (AURA_COL_NULLABLE | AURA_COL_EXCEPTIONS):
            return False
    return True


def _read_wide_direct(f: _File, want: Sequence[str], b0: int, b1: int, rows: int, p_mask: np.ndarray | None,
                      as_float: bool, as_arrow: bool, threads: int, verify_crc: bool) -> dict[str, Any]:
    """Level columns of a wide snapshot table, decoded by the core into one array per column."""
    meta = f.book
    assert meta is not None
    lv = meta["bids"] + meta["asks"]
    db, d = len(meta["bids"]), len(meta["bids"]) + len(meta["asks"])
    col_of: dict[str, tuple[str, int]] = {}
    for j, names in enumerate(lv):
        col_of[names["px"]] = ("price", j)
        col_of[names["qt"]] = ("qty", j)
    as_null = meta.get("missing") == "null"
    idx = {nm: i for i, nm in enumerate(f.names)}
    outs = (POINTER(c_void_p) * AURA_MAX_COLUMNS)()
    absents = (POINTER(POINTER(c_uint8)) * AURA_MAX_COLUMNS)()
    f64 = (c_uint8 * AURA_MAX_COLUMNS)()
    keep: list[Any] = []
    got: dict[str, tuple[int, np.ndarray, np.ndarray | None]] = {}
    columns = []
    for key in ("price", "qty"):
        names_here = [nm for nm in want if col_of[nm][0] == key]
        if not names_here:
            continue
        i = idx[meta[key]]
        is_f = _column_out_f64(f, i, as_float)
        f64[i] = int(is_f)
        vals = _empty((len(names_here), rows), np.float64 if is_f else np.int64)
        ab = _empty((len(names_here), rows), np.uint8) if (as_null or not is_f) else None
        ptrs = (c_void_p * d)()
        aptrs = (POINTER(c_uint8) * d)()
        for r, nm in enumerate(names_here):
            j = col_of[nm][1]
            ptrs[j] = vals[r].ctypes.data
            if ab is not None:
                aptrs[j] = ab[r].ctypes.data_as(POINTER(c_uint8))
            got[nm] = (i, vals[r], ab[r] if ab is not None else None)
        outs[i] = ctypes.cast(ptrs, POINTER(c_void_p))
        absents[i] = ctypes.cast(aptrs, POINTER(POINTER(c_uint8)))
        keep += [ptrs, aptrs]
        columns.append(i)
    cols = (c_int32 * 2)(db, d - db)
    _check(f.lib.aura_file_read_wide(f.ptr, b0, b1, byref(AuraMaskC.of(columns)), cols, f64, outs, absents,
                                     int(threads), int(verify_crc)), "read failed")
    out: dict[str, Any] = {}
    for nm in want:
        i, v, absent = got[nm]
        if p_mask is not None:
            v = v[p_mask]
            absent = absent[p_mask] if absent is not None else None
        v = np.asarray(_finish_numpy(f, i, v, None, as_float))
        out[nm] = _wide_value(v, absent, as_null, as_arrow)
    return out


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
                 column in the order given, else the first integer or date column named like ``ts``/``time``/
                 ``timestamp`` (``aura.info(path)["time_column"]`` and ``aura info`` name it). ``False`` = none.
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

_EPOCH = _dt.datetime(1970, 1, 1, tzinfo=_dt.timezone.utc)
_DATE_ONLY = re.compile(r"^\d{4}-\d{2}-\d{2}$")
_ISO_FRAC = re.compile(r"^(.*?[T ]\d{2}:\d{2}:\d{2})\.(\d+)(.*)$")


def _to_epoch(val: Any, unit: str, ceil: bool = False) -> int:
    """datetime / ISO string / numpy datetime64 / date -> integer count of `unit` since the Unix epoch.

    A time between two ticks of `unit` gives the tick before it, or with `ceil` the tick after it (so that
    a start bound never admits a row that is earlier than the bound)."""
    per_s = T._UNIT_SECONDS[unit]
    if isinstance(val, np.datetime64):
        ns64 = int(val.astype("datetime64[ns]").astype(np.int64))
        div = 10**9 // per_s
        return -((-ns64) // div) if ceil else ns64 // div
    extra_ns = 0
    if isinstance(val, str):
        s = val.strip()
        if s.endswith(("Z", "z")):
            s = s[:-1] + "+00:00"
        m = _ISO_FRAC.match(s)
        if m:
            frac = (m.group(2) + "000000000")[:9]
            extra_ns = int(frac)
            s = m.group(1) + m.group(3)
        try:
            val = _dt.datetime.fromisoformat(s)
        except ValueError:
            raise ValueError(
                f"cannot parse {val!r} as a time; use ISO 8601 such as '2026-01-07T14:30:00Z', "
                "a datetime, or an integer in the column's own unit"
            ) from None
    elif isinstance(val, _dt.datetime):
        extra_ns = getattr(val, "nanosecond", 0) + val.microsecond * 1000
        val = val.replace(microsecond=0)
    elif isinstance(val, _dt.date):
        val = _dt.datetime(val.year, val.month, val.day)
    else:
        raise TypeError(f"unsupported time value {val!r}")
    if val.tzinfo is None:
        val = val.replace(tzinfo=_dt.timezone.utc)
    delta = val - _EPOCH
    secs = delta.days * 86400 + delta.seconds
    ns = secs * 10**9 + delta.microseconds * 1000 + extra_ns
    div = 10**9 // per_s
    return -((-ns) // div) if ceil else ns // div


def _guess_int_unit(sample: int) -> str:
    a = abs(int(sample))
    if a < 10**11:
        return "s"
    if a < 10**14:
        return "ms"
    if a < 10**17:
        return "us"
    return "ns"


_TEXT_BASES = T._STRINGY | {"dictionary", "fixed_size_binary", "null"}


def _check_metadata(f: _File) -> None:
    """Refuse order-book metadata (the JSON this binding stores in the header) that does not fit the file's
    columns. The core checks the column descriptions; this keeps a damaged or hand-edited header from
    reaching the code that rebuilds books from that metadata."""

    def bad(key: str, why: str) -> None:
        raise AuraError(f"the file's {key} metadata is damaged: {why}")

    kinds = {f.names[i]: (int(f.sc.columns[i].phys_kind), int(f.sc.columns[i].scale), int(f.sc.columns[i].axis))
             for i in range(f.ncolumns)}
    if f.book is None:
        if T.META_BOOK in f.meta:
            bad(T.META_BOOK, "not valid JSON")
        return
    bk = f.book
    names = set(f.names)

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
        msg = [n for n in f.names if kinds[n][2] == 0 and n != snap]
        if len(set(levels)) != len(levels) or set(levels) & names or not isinstance(snap, str) \
                or snap not in names or sorted(bk["order"]) != sorted(msg + levels) \
                or bk.get("missing") not in (None, "nan", "null"):
            bad(T.META_BOOK, "the level columns do not match the stored columns")


def _open_failure(rc: int, head: bytes, tail: bytes, what: str) -> str:
    """Why the core refused to open a file that starts like an Aura file."""
    if rc == -6:  # AURA_ERR_VERSION
        v = head[4] if len(head) > 4 else None
        if v is not None and v != AURA_VERSION:
            hint = (" Files of an older format version cannot be read by this release: write the data again "
                    "from its source (re-encode)." if v < AURA_VERSION else
                    " It was written by a newer release of Aura: read it with that release or a later one.")
            return f"cannot read {what}: it is Aura format version {v}, this release reads version {AURA_VERSION}.{hint}"
        return (f"cannot read {what}: it uses a format feature this release does not know (prefix flags "
                f"{head[5]:#04x}); it was written by a newer release of Aura, read it with that release or a later one")
    if rc == -4:  # AURA_ERR_CORRUPT
        if tail != b"AIX1":
            return f"cannot read {what}: it is truncated or its end is damaged (no 'AIX1' trailer)"
        return f"cannot read {what}: it is damaged (its header, block directory or dictionaries do not check out)"
    if rc == -5:  # AURA_ERR_CRC
        return f"cannot read {what}: checksum mismatch, the file is damaged"
    return f"cannot read {what}: {_ERR_HINTS.get(rc) or rc}"


_METADATA_OK: set[Any] = set()  # header metadata (and stored columns) that _check_metadata accepted


class _File:
    """An open Aura file plus everything decoded from its header."""

    def __init__(self, source: Any, verify_crc: bool) -> None:
        self.lib = load_lib()
        self.ptr = c_void_p()
        self._keep = None
        self.threads = 1  # threads for work after the decode (text columns); read() sets its own
        if isinstance(source, (bytes, bytearray, memoryview)):
            buf = np.frombuffer(source, dtype=np.uint8)
            if buf.size < 16 or bytes(buf[:4]) != b"AURA":
                raise AuraError("the buffer is not an Aura file (it does not start with the magic bytes 'AURA')")
            self._keep = buf
            self.nbytes = int(buf.size)
            rc = self.lib.aura_file_open_mem(byref(self.ptr), buf.ctypes.data_as(POINTER(c_uint8)), buf.size,
                                             int(verify_crc))
            if rc != 0:
                raise AuraError(_open_failure(rc, bytes(buf[:16]), bytes(buf[-4:]), "the buffer"))
        else:
            try:
                path = os.fspath(source)
            except TypeError:
                raise TypeError(
                    f"aura.read expects a file path or bytes, got {type(source).__name__}"
                ) from None
            try:
                st = os.stat(path)
            except (OSError, ValueError):  # what os.path.exists reports as a missing file
                raise FileNotFoundError(f"no such file: {path!r}") from None
            if _stat.S_ISDIR(st.st_mode):
                raise IsADirectoryError(f"{path!r} is a directory, not an Aura file")
            size = st.st_size
            self.nbytes = int(size)
            # the core checks the magic bytes itself; they are read here only to explain a refusal
            rc = self.lib.aura_file_open_path(byref(self.ptr), os.fsencode(path), int(verify_crc)) \
                if size >= 16 else -4
            if rc != 0:
                with open(path, "rb") as fh:
                    magic = fh.read(4)
                if size < 16 or magic != b"AURA":
                    hint = ""
                    low = str(path).lower()
                    if low.endswith((".csv", ".csv.gz", ".parquet", ".pq", ".arrow", ".feather", ".json")):
                        hint = " - load it with pandas/pyarrow/polars and store it with aura.write(path, table)"
                    raise AuraError(f"{path!r} is not an Aura file{hint}" if size
                                    else f"{path!r} is empty, not an Aura file")
                with open(path, "rb") as fh:
                    head = fh.read(16)
                    fh.seek(-4, os.SEEK_END)
                    tail = fh.read(4)
                raise AuraError(_open_failure(rc, head, tail, repr(path)))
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
        self._lg = [T.logical_of(self.sc.columns[i].logical) for i in range(self.ncolumns)]
        self.book: dict[str, Any] | None = None
        if T.META_BOOK in self.meta:
            try:
                self.book = json.loads(self.meta[T.META_BOOK].decode("utf-8"))
            except ValueError:
                self.book = None
        self.ts_idx = int(self.sc.ts_column) if self.sc.ts_column >= 0 else None
        # the metadata check is a pure function of the metadata and the stored columns: a file whose
        # header passed it once (the usual case of reading the same file, or files of one layout, again)
        # is not checked again
        columns = self.sc.columns
        mb = self.meta.get(T.META_BOOK)
        key = (mb, self.ngroups,
               tuple((self.names[i], columns[i].phys_kind, columns[i].scale, columns[i].axis) for i in range(self.ncolumns)))
        if key not in _METADATA_OK:
            try:
                _check_metadata(self)
            except BaseException:
                self.close()
                raise
            if len(mb or b"") <= 1 << 16:  # keep the remembered headers small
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

    # -- column descriptions ------------------------------------------------------------------------

    def logical(self, i: int) -> str:
        return self._lg[i][0]

    def outer(self, i: int) -> str | None:
        """How Arrow held the column, when its plain type is not that (a view, a numeric dictionary, UUIDs)."""
        return self._lg[i][1]

    def bits(self, i: int) -> bool:
        """A float16 / float32 column stored as its IEEE bit patterns in an integer lane."""
        sl = self.sc.columns[i]
        return int(sl.phys_kind) == AURA_KIND_INT64 and int(sl.logical.type) in (T.T_FLOAT16, T.T_FLOAT32)

    def column_order(self) -> list[int]:
        """Column indices in the order the columns were originally written."""
        return sorted(range(self.ncolumns), key=lambda i: int(self.sc.columns[i].position))

    # -- time filters -------------------------------------------------------------------------------

    def ts_order(self) -> int:
        """How the time column's stored int64 values compare (AURA_ORDER_*): its ticks as integers, a raw
        double, float32 or float16 column by value, a uint64 column unsigned."""
        order = self.__dict__.get("_ts_order")
        if order is None:
            assert self.ts_idx is not None
            sl = self.sc.columns[self.ts_idx]
            b = T.base_type(self.logical(self.ts_idx))
            if sl.phys_kind == AURA_KIND_FLOAT64:
                order = AURA_ORDER_F64 if sl.scale == 255 else AURA_ORDER_INT64
            elif sl.column_flags & AURA_COL_F32:
                order = AURA_ORDER_F32
            elif b == "uint64":
                order = AURA_ORDER_UINT64
            elif b == "halffloat" and self.bits(self.ts_idx):
                order = AURA_ORDER_F16
            else:
                order = AURA_ORDER_INT64
            self._ts_order = order
        return order

    def ts_is_float(self) -> bool:
        """Is the time column compared as floats (bounds are floats) rather than as integer ticks?"""
        return self.ts_order() in (AURA_ORDER_F64, AURA_ORDER_F32, AURA_ORDER_F16) or \
            self.sc.columns[self.ts_idx].phys_kind == AURA_KIND_FLOAT64  # type: ignore[index]

    def ts_value(self, x: int) -> int | float:
        """A stored int64 of the time column as a value of the column's own domain."""
        order = self.ts_order()
        if order == AURA_ORDER_F64:
            return float(np.int64(x).view(np.float64))
        if order == AURA_ORDER_F32:
            return float(np.uint32(x & 0xFFFFFFFF).view(np.float32)) if 0 <= x < 2**32 else _math.nan
        if order == AURA_ORDER_F16:
            return float(np.uint16(x & 0xFFFF).view(np.float16)) if 0 <= x < 2**16 else _math.nan
        if order == AURA_ORDER_UINT64:
            return x & (2**64 - 1)
        sl = self.sc.columns[self.ts_idx]  # type: ignore[index]
        return x / 10 ** int(sl.scale) if sl.phys_kind == AURA_KIND_FLOAT64 else int(x)

    def block_time_range(self, b: int) -> tuple[Any, Any] | None:
        """Smallest and largest non-null, non-NaN time of block b in the column's own domain, or None."""
        mn, mx = c_int64(), c_int64()
        r = int(self.lib.aura_file_block_time_range(self.ptr, self.ts_order(), b, byref(mn), byref(mx)))
        _check(min(r, 0), "read failed")
        return (self.ts_value(int(mn.value)), self.ts_value(int(mx.value))) if r else None

    def time_range(self) -> tuple[Any, Any] | None:
        """Smallest and largest non-null time in the file, in the column's own domain (None without one)."""
        lo = hi = None
        for b in range(int(self.lib.aura_file_num_blocks(self.ptr))):
            r = self.block_time_range(b)
            if r is not None:
                lo = r[0] if lo is None else min(lo, r[0])
                hi = r[1] if hi is None else max(hi, r[1])
        return None if lo is None else (lo, hi)

    def ts_unit(self) -> str:
        assert self.ts_idx is not None
        lg = self.logical(self.ts_idx)
        b = T.base_type(lg)
        if b == "timestamp":
            return T.time_unit(lg) or "ns"
        if b == "date64":
            return "ms"
        if b == "date32":
            return "D"
        for blk in range(int(self.lib.aura_file_num_blocks(self.ptr))):
            r = self.block_time_range(blk)
            if r is not None and _math.isfinite(r[0]):
                return _guess_int_unit(int(r[0]))
        return "ms"

    def bound(self, val: Any, what: str) -> int | float | None:
        """A start=/end= value in the time column's own domain: stored ticks (an int) for an integer
        column, a float for a float column. A time between two of them is rounded toward the range."""
        if val is None:
            return None
        if self.ts_idx is None:
            raise AuraError(
                f"{what}= was given but this file has no time column to filter on "
                "(write it with ts='<column>' to enable time-range reads)"
            )
        sl = self.sc.columns[self.ts_idx]
        if isinstance(val, (bool, np.bool_)):
            raise TypeError(f"{what}= must be a time, not a bool")
        up = what == "start"
        flt = self.ts_is_float()
        if isinstance(val, (int, np.integer, float, np.floating)):
            if isinstance(val, (float, np.floating)):
                if not np.isfinite(val):
                    raise ValueError(f"{what}={val!r} is not a time")
                x = _Fraction(float(val)) * (1 if flt else 10 ** int(sl.scale))
            else:
                x = _Fraction(int(val))
            return _double_toward(x, up) if flt else (_math.ceil(x) if up else _math.floor(x))
        if isinstance(val, str) and _DATE_ONLY.match(val.strip()):
            val = _dt.date.fromisoformat(val.strip())
        if flt:  # a float time column counts its unit (guessed from its values) in fractions
            ns = 10**9 // T._UNIT_SECONDS[self.ts_unit()]
            if isinstance(val, _dt.date) and not isinstance(val, _dt.datetime) and what == "end":
                nxt = _Fraction(_to_epoch(val + _dt.timedelta(days=1), "ns"), ns)
                d = _double_toward(nxt, False)
                return d if d < nxt else _math.nextafter(d, -_math.inf)
            return _double_toward(_Fraction(_to_epoch(val, "ns", ceil=up), ns), up)
        if isinstance(val, _dt.date) and not isinstance(val, _dt.datetime) and what == "end":
            # a day as the end of a range means the whole day: up to the last tick before the next midnight
            nxt = val + _dt.timedelta(days=1)
            unit = self.ts_unit()
            return (_to_epoch(nxt, "s") // 86400 if unit == "D" else _to_epoch(nxt, unit)) - 1
        unit = self.ts_unit()
        if unit == "D":
            secs = _to_epoch(val, "s", ceil=what == "start")
            return -((-secs) // 86400) if what == "start" else secs // 86400
        return _to_epoch(val, unit, ceil=what == "start")

    def stored_bound(self, x: int | float, up: bool) -> tuple[Any, Any]:
        """(x, s) for a bound x of bound(): s is a stored int64 that bounds x on the safe side, for pruning
        blocks. (None, None) when x bounds nothing (a start below every value the column can hold); s is
        _EMPTY when no value can be in range."""
        order = self.ts_order()
        sl = self.sc.columns[self.ts_idx]  # type: ignore[index]
        if not self.ts_is_float():
            lo_d, hi_d = (0, 2**64 - 1) if order == AURA_ORDER_UINT64 else (-(2**63), 2**63 - 1)
            if (x < lo_d) if up else (x > hi_d):
                return None, None
            if (x > hi_d) if up else (x < lo_d):
                return x, _EMPTY
            return x, x - 2**64 if x >= 2**63 else x
        if order == AURA_ORDER_INT64:  # ticks of a decimal float column
            if not _math.isfinite(x):
                return (x, _EMPTY) if (x > 0) == up else (None, None)
            t = _Fraction(x) * 10 ** int(sl.scale)
            t = _math.floor(t) if up else _math.ceil(t)
            return x, min(max(t, -(2**63)), 2**63 - 1)
        if order == AURA_ORDER_F64:
            return x, int(np.float64(x).view(np.int64))
        dt, ut = (np.float32, np.uint32) if order == AURA_ORDER_F32 else (np.float16, np.uint16)
        with np.errstate(over="ignore"):
            y = dt(x)
        if up and float(y) > x:
            y = np.nextafter(y, dt(-np.inf))
        elif not up and float(y) < x:
            y = np.nextafter(y, dt(np.inf))
        return x, int(np.array(y, dt).view(ut))

    def select_time(self, start: Any, end: Any) -> tuple[Any, Any, int, int, int, int]:
        """start=/end= in the time column's own domain and the blocks that may hold rows between them:
        (t_lo, t_hi, b0, b1, parent_rows, child_rows). A bound that bounds nothing comes back as None."""
        lo, hi = self.bound(start, "start"), self.bound(end, "end")
        order, slo, shi = AURA_ORDER_AUTO, None, None
        if lo is not None:
            lo, slo = self.stored_bound(lo, True)
        if hi is not None:
            hi, shi = self.stored_bound(hi, False)
        if slo is _EMPTY or shi is _EMPTY:
            return lo, hi, 0, 0, 0, 0
        if self.ts_idx is not None:
            order = self.ts_order()
        b0, b1, pr, cr = c_int64(), c_int64(), c_int64(), c_int64()
        _check(self.lib.aura_file_select_blocks_by(
            self.ptr, order, int(slo is not None), slo or 0, int(shi is not None), shi or 0,
            byref(b0), byref(b1), byref(pr), byref(cr)))
        return lo, hi, int(b0.value), int(b1.value), int(pr.value), int(cr.value)

    # -- dictionary strings -------------------------------------------------------------------------

    def str_dict(self, i: int) -> tuple[np.ndarray, np.ndarray]:
        """(offsets int64[count + 1], bytes uint8) copies of column i's dictionary, read-only, made once per
        open file (a scan asks for them on every block)."""
        cache = self.__dict__.setdefault("_str_dicts", {})
        got = cache.get(i)
        if got is None:
            got = cache[i] = self._str_dict(i)
            for a in got:
                a.flags.writeable = False
        return got

    def arrow_dict(self, i: int, binary: bool) -> Any:
        """Column i's Arrow dictionary array, built once per open file."""
        cache = self.__dict__.setdefault("_arrow_dicts", {})
        arr = cache.get((i, binary))
        if arr is None:
            offs, data = self.str_dict(i)
            arr = cache[(i, binary)] = _dict_arrow(offs, data, binary)
        return arr

    def dict_objects(self, i: int, binary: bool) -> np.ndarray:
        """Column i's strings (bytes when binary) as an object array, then None for null rows; made once
        per open file."""
        cache = self.__dict__.setdefault("_dict_objects", {})
        vals = cache.get((i, binary))
        if vals is None:
            offs, data = self.str_dict(i)
            n_dict = len(offs) - 1
            vals = np.empty(n_dict + 1, dtype=object)
            if pa is not None and n_dict:
                vals[:n_dict] = self.arrow_dict(i, binary).to_numpy(zero_copy_only=False)
            else:
                raw = data.tobytes()
                for k in range(n_dict):
                    piece = raw[int(offs[k]):int(offs[k + 1])]
                    vals[k] = piece if binary else piece.decode("utf-8", errors="replace")
            vals[n_dict] = None
            vals.flags.writeable = False
            cache[(i, binary)] = vals
        return vals

    def _str_dict(self, i: int) -> tuple[np.ndarray, np.ndarray]:
        cnt = c_int64()
        offs = POINTER(c_int64)()
        data = POINTER(c_uint8)()
        _check(self.lib.aura_file_str_dict(self.ptr, i, byref(cnt), byref(offs), byref(data)),
               f"column {self.names[i]!r}: cannot read strings")
        n = int(cnt.value)
        if n == 0:
            return np.zeros(1, np.int64), np.zeros(0, np.uint8)
        o = np.ctypeslib.as_array(offs, shape=(n + 1,)).copy()
        total = int(o[-1])
        d = np.ctypeslib.as_array(data, shape=(total,)).copy() if total else np.zeros(0, np.uint8)
        return o, d


def _column_out_f64(f: _File, i: int, as_float: bool) -> bool:
    """Should the core emit column i as float64 (True) or int64 (False)?"""
    sl = f.sc.columns[i]
    if sl.phys_kind == AURA_KIND_FLOAT64:
        return True if sl.scale == 255 or sl.column_flags & AURA_COL_EXCEPTIONS else as_float
    if sl.phys_kind == AURA_KIND_INT64:
        if not as_float or f.bits(i):
            return False
        return T.base_type(f.logical(i)) in ("double", "float", "halffloat")
    return False


def _validity(nb: np.ndarray | None) -> Any:
    """Null mask (1 = null) -> Arrow validity bitmap buffer, or None when there are no nulls."""
    if nb is None or not nb.any():
        return None
    return pa.py_buffer(np.packbits(nb == 0, bitorder="little"))


def _text_buffers(call: Callable[[Any, Any, Any], int], n: int, total: int, valid: Any, binary: bool) -> Any:
    """Arrow string (or binary) array of n rows whose bytes the core writes: call(offs32, offs64, out)."""
    if total < 0:
        raise AuraError("the file is damaged: a text column refers to a string outside its dictionary")
    data = _empty(max(total, 1), np.uint8)
    if total < 2**31 - 1:
        offs = _empty(n + 1, np.int32)
        rc = call(offs.ctypes.data, None, data.ctypes.data)
        t = pa.binary() if binary else pa.string()
    else:
        offs = _empty(n + 1, np.int64)
        rc = call(None, offs.ctypes.data, data.ctypes.data)
        t = pa.large_binary() if binary else pa.large_string()
    if rc != total:
        raise AuraError("the file is damaged: a text column refers to a string outside its dictionary")
    return pa.Array.from_buffers(t, n, [valid, pa.py_buffer(offs), pa.py_buffer(data[:total])])


def _file_text(f: _File, i: int, arr: np.ndarray, nb: np.ndarray | None, valid: Any, binary: bool) -> Any:
    """Column i's text as a plain Arrow string (or binary) array, written by the core from the decoded rows: ids
    of a dictionary column, or the numbers and exception words of a column stored with a text form."""
    vals, exc = _text_parts(f, i, arr)
    nl = None if nb is None else np.ascontiguousarray(nb, dtype=np.uint8)
    np_ = nl.ctypes.data if nl is not None else None
    ep = exc.ctypes.data if exc is not None else None

    def call(o32: Any, o64: Any, out: Any) -> int:
        return f.lib.aura_file_text(f.ptr, i, vals.ctypes.data, ep, np_, len(vals), o32, o64, out, int(f.threads))
    return _text_buffers(call, len(vals), int(call(None, None, None)), valid, binary)


def _text_parts(f: _File, i: int, arr: np.ndarray) -> tuple[np.ndarray, np.ndarray | None]:
    """The values and exception words of a decoded text column (STR: int32 ids, no words)."""
    form = int(f.sc.columns[i].text_form)
    if not form:
        return np.ascontiguousarray(arr, dtype=np.int32), None
    if form == AURA_TEXT_UUID:  # (n, 3) int64: 16 bytes, then the word
        return np.ascontiguousarray(arr[:, :2]), np.ascontiguousarray(arr[:, 2])
    return np.ascontiguousarray(arr[:, 0]), np.ascontiguousarray(arr[:, 1])


def _dict_arrow(offs: np.ndarray, data: np.ndarray, binary: bool) -> Any:
    n = len(offs) - 1
    if int(offs[-1]) < 2**31 - 1:
        t = pa.binary() if binary else pa.string()
        return pa.Array.from_buffers(t, n, [None, pa.py_buffer(offs.astype(np.int32)), pa.py_buffer(data)])
    t = pa.large_binary() if binary else pa.large_string()
    return pa.Array.from_buffers(t, n, [None, pa.py_buffer(offs), pa.py_buffer(data)])


def _finish_numpy(f: _File, i: int, arr: np.ndarray, nb: np.ndarray | None, as_float: bool) -> Any:
    """Raw decoded buffer of column i -> NumPy array in the column's original dtype."""
    sl = f.sc.columns[i]
    lg = f.logical(i)
    b = T.base_type(lg)
    has_null = nb is not None and bool(nb.any())
    kind = int(sl.phys_kind)

    if int(sl.text_form):  # text stored as numbers: the core writes the text back
        return _text_objects(f, i, arr, nb, "binary" in T.dict_value_type(lg) or b == "fixed_size_binary")
    if b == "decimal" and as_float and pa is not None and arr.dtype == np.int64:
        # NumPy has no decimal type: exact decimal.Decimal objects (None for nulls); as_float=False gives ticks
        return _finish_arrow(f, i, arr, nb).to_numpy(zero_copy_only=False)
    if arr.ndim == 2 and kind == AURA_KIND_INT64:
        # ticks of a column with values beyond int64: plain int64 when they all fit, else exact Python ints
        lo, hi = arr[:, 0], arr[:, 1]
        if (hi == (lo >> 63)).all():
            arr = np.ascontiguousarray(lo)
        else:
            arr = np.array([(int(h) << 64) | (int(l) & 0xFFFFFFFFFFFFFFFF) for l, h in zip(lo, hi)], dtype=object)
            return np.ma.MaskedArray(arr, nb != 0) if has_null else arr
    if kind == AURA_KIND_STR:
        binary = "binary" in T.dict_value_type(lg)
        vals = f.dict_objects(i, binary)
        n_dict = len(vals) - 1
        if n_dict == 0:
            return vals[np.zeros(len(arr), dtype=np.intp)]
        # the int32 ids index the strings as they are (widening them first cost a copy and its fresh pages)
        ids = arr if arr.dtype == np.int32 else arr.astype(np.int64)
        if has_null:
            ids = np.where(nb != 0, ids.dtype.type(n_dict), ids)
        return vals[ids]
    if kind == AURA_KIND_BYTES16:
        out: Any = arr
    elif kind == AURA_KIND_BOOL:
        if b == "null":
            return np.ma.masked_all(len(arr), dtype=np.bool_)
        out = arr
    elif arr.dtype == np.int64 and sl.scale > 0 and not _column_out_f64(f, i, as_float):
        out = arr  # raw ticks requested (as_float=False), or an integer column declared with decimals
        if b in T._INT_TYPES and b != "int64":
            out = arr.astype(b) if b != "uint64" else arr.view(np.uint64)
    elif b in T._INT_TYPES:
        out = arr if b == "int64" else (arr.view(np.uint64) if b == "uint64" else arr.astype(b))
    elif f.bits(i):
        out = arr.astype(np.uint16).view(np.float16) if b == "halffloat" else arr.astype(np.uint32).view(np.float32)
    elif b in ("halffloat", "float") and arr.dtype == np.float64:
        out = arr.astype(np.float16 if b == "halffloat" else np.float32)  # exact: checked when written
    elif b in ("double", "decimal", "halffloat", "float"):
        out = arr
    elif b in ("timestamp", "duration", "date32", "date64"):
        dt = T.numpy_dtype(lg)
        out = arr.view(dt) if arr.dtype == np.int64 else arr
        if has_null:
            out = out.copy()
            out[nb != 0] = np.array("NaT", dtype=dt)
            return out
    else:
        out = arr
    if has_null:
        mask = nb != 0
        if out.ndim == 2:
            mask = np.repeat(mask[:, None], out.shape[1], axis=1)
        return np.ma.masked_array(out, mask=mask)
    return out


def _text_objects(f: _File, i: int, arr: np.ndarray, nb: np.ndarray | None, binary: bool) -> np.ndarray:
    """A text-form column as a NumPy object array of str (bytes when binary), None for nulls."""
    if pa is not None:
        out = _file_text(f, i, arr, nb, _validity(nb), binary).to_numpy(zero_copy_only=False)
        return out
    vals, exc = _text_parts(f, i, arr)
    n = len(vals)
    offs = np.empty(n + 1, np.int64)
    ep = exc.ctypes.data if exc is not None else None
    nl = None if nb is None else np.ascontiguousarray(nb, dtype=np.uint8)
    total = f.lib.aura_file_text(f.ptr, i, vals.ctypes.data, ep, nl.ctypes.data if nl is not None else None, n,
                                 None, None, None, int(f.threads))
    data = np.empty(max(int(total), 1), np.uint8)
    if total < 0 or f.lib.aura_file_text(f.ptr, i, vals.ctypes.data, ep, nl.ctypes.data if nl is not None else None,
                                         n, None, offs.ctypes.data, data.ctypes.data, int(f.threads)) != total:
        raise AuraError(f"column {f.names[i]!r}: the file is damaged: a text column refers to a string outside its "
                        "dictionary")
    raw = data.tobytes()
    res = np.empty(n, dtype=object)
    for k in range(n):
        piece = raw[int(offs[k]):int(offs[k + 1])]
        res[k] = None if (nl is not None and nl[k]) else (piece if binary else piece.decode("utf-8"))
    return res


def _finish_arrow(
    f: _File,
    i: int,
    arr: np.ndarray,
    nb: np.ndarray | None,
    *,
    nrows: int | None = None,
    arr_is_bitmap: bool = False,
    nb_is_bitmap: bool = False,
) -> Any:
    """Raw decoded buffer of column i -> Arrow array of the type that was written."""
    plain = _finish_arrow_plain(
        f, i, arr, nb, nrows=nrows, arr_is_bitmap=arr_is_bitmap, nb_is_bitmap=nb_is_bitmap
    )
    return _cast_outer(plain, f.outer(i))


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


def _finish_arrow_plain(
    f: _File,
    i: int,
    arr: np.ndarray,
    nb: np.ndarray | None,
    *,
    nrows: int | None = None,
    arr_is_bitmap: bool = False,
    nb_is_bitmap: bool = False,
) -> Any:
    """Raw decoded buffer of column i -> pyarrow Array of the column's original type."""
    sl = f.sc.columns[i]
    lg = f.logical(i)
    b = T.base_type(lg)
    kind = int(sl.phys_kind)
    n = len(arr) if nrows is None else nrows
    if nb_is_bitmap:
        valid = None if (nb is None or len(nb) == 0 or bool(np.all(nb == 0xFF))) else pa.py_buffer(nb)
        mask = None
    else:
        valid = _validity(nb)
        mask = (nb != 0) if valid is not None else None

    def prim(a: np.ndarray, t: Any) -> Any:
        return pa.Array.from_buffers(t, len(a), [valid, pa.py_buffer(np.ascontiguousarray(a))])

    if b == "null":
        return pa.nulls(n)
    if int(sl.text_form):  # text stored as numbers: the core writes the text back
        binary = "binary" in T.dict_value_type(lg) or b == "fixed_size_binary"
        out = _file_text(f, i, arr, nb if valid is not None else None, valid, binary)
        target = T.arrow_type(lg)
        return out.cast(target) if out.type != target else out
    if kind == AURA_KIND_STR:
        offs, data = f.str_dict(i)
        vt = T.dict_value_type(lg)
        binary = "binary" in vt
        ids = arr if len(offs) > 1 else np.zeros(n, dtype=np.int32)
        if len(offs) == 1:
            return pa.nulls(n).cast(T.arrow_type(lg) if b != "dictionary" else pa.string()) \
                if b != "dictionary" else pa.nulls(n).cast(T.arrow_type(vt)).dictionary_encode().cast(T.arrow_type(lg))
        if b == "dictionary":
            idx = pa.Array.from_buffers(pa.int32(), n, [valid, pa.py_buffer(np.ascontiguousarray(ids))])
            target = T.arrow_type(lg)
            da = pa.DictionaryArray.from_arrays(idx, f.arrow_dict(i, binary).cast(target.value_type))
            return da.cast(target) if da.type != target else da
        out = _file_text(f, i, ids, nb if valid is not None else None, valid, binary)
        target = T.arrow_type(lg)
        return out.cast(target) if out.type != target else out
    if kind == AURA_KIND_BYTES16:
        return pa.Array.from_buffers(pa.binary(16), n, [valid, pa.py_buffer(np.ascontiguousarray(arr))])
    if kind == AURA_KIND_BOOL:
        if arr_is_bitmap:
            return pa.Array.from_buffers(pa.bool_(), n, [valid, pa.py_buffer(arr)])
        if nb_is_bitmap:
            return pa.Array.from_buffers(
                pa.bool_(), n, [valid, pa.py_buffer(np.packbits(arr.view(np.bool_), bitorder="little"))]
            )
        return pa.array(arr.view(np.bool_), mask=mask)
    if b == "decimal":
        bits, prec, dscale = T.decimal_params(lg)
        words = max(bits, 128) // 64
        wide = np.empty((n, words), dtype=np.int64)
        if arr.ndim == 2:  # low and high words of a column with values beyond int64
            wide[:, 0], wide[:, 1] = arr[:, 0], arr[:, 1]
            wide[:, 2:] = (arr[:, 1] >> 63)[:, None]
        else:
            wide[:, 0] = arr
            wide[:, 1:] = (arr >> 63)[:, None]
        if bits < 128:
            return pa.Array.from_buffers(pa.decimal128(prec, dscale), n, [valid, pa.py_buffer(wide)]).cast(T.arrow_type(lg))
        return pa.Array.from_buffers(T.arrow_type(lg), n, [valid, pa.py_buffer(wide)])
    if b in T._INT_TYPES:
        if arr.dtype != np.int64:  # an integer column that was declared with decimals, read as floats
            return prim(arr, pa.float64())
        return prim(arr if b == "int64" else (arr.view(np.uint64) if b == "uint64" else arr.astype(b)), T.arrow_type(lg))
    if f.bits(i):
        if b == "halffloat":
            return prim(arr.astype(np.uint16).view(np.float16), pa.float16())
        return prim(arr.astype(np.uint32).view(np.float32), pa.float32())
    if b in ("halffloat", "float") and arr.dtype == np.float64:
        if b == "halffloat":
            return prim(arr.astype(np.float16), pa.float16())
        return prim(arr.astype(np.float32), pa.float32())
    if b in ("double", "halffloat", "float"):
        return prim(arr, pa.float64()) if arr.dtype == np.float64 else prim(arr, pa.int64())
    if b in ("timestamp", "duration", "date64", "time64"):
        return prim(arr, pa.int64()).view(T.arrow_type(lg))
    if b in ("date32", "time32"):
        return prim(arr.astype(np.int32), pa.int32()).view(T.arrow_type(lg))
    if nb_is_bitmap and valid is not None and nb is not None:
        mask = np.unpackbits(~nb, bitorder="little")[:n].astype(np.bool_)
    return pa.array(arr, mask=mask)


def _rebuild_side(meta: dict[str, Any], is_ask: np.ndarray, as_arrow: bool, f: _File | None = None) -> Any:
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
    want_null = any(x is None for x in items)
    vals = [x for x in items if x is not None]
    return want_null, vals


def _apply_null_where(m: np.ndarray, nb: np.ndarray | None, want_null: bool) -> np.ndarray:
    if nb is None:
        return m
    is_null = nb != 0
    return (m & ~is_null) | is_null if want_null else (m & ~is_null)


def _compile_where_text(f: _File, idx: int, enc: list[bytes], want_null: bool, finish_empty: Callable[[], Any]) -> Any:
    """`where` on a text-form column: each value as the core stores it (its number, or its exception entry)."""
    uuid = int(f.sc.columns[idx].text_form) == AURA_TEXT_UUID
    nums: set[Any] = set()
    excs: set[int] = set()
    v, e, b16 = c_int64(), c_int64(), (c_uint8 * 16)()
    for x in set(enc):
        rc = f.lib.aura_file_text_value(f.ptr, idx, x, len(x), byref(v), b16, byref(e))
        _check(min(rc, 0), f"where[{f.names[idx]!r}]")
        if rc == 1 and e.value:
            excs.add(int(e.value))
        elif rc == 1:
            nums.add(bytes(b16) if uuid else int(v.value))
    if not nums and not excs:
        return finish_empty()
    t_num = np.frombuffer(b"".join(sorted(nums)), "V16") if uuid else np.array(sorted(nums), np.int64)
    t_exc = np.array(sorted(excs), np.int64)

    def _match_text(arr: np.ndarray, nb: np.ndarray | None) -> np.ndarray:
        vals, exc = _text_parts(f, idx, arr)
        m = np.isin(exc, t_exc) if len(t_exc) else np.zeros(len(exc), np.bool_)
        if len(t_num):
            key = vals.view("V16").ravel() if uuid else vals
            m |= (exc == 0) & np.isin(key, t_num)
        return _apply_null_where(m, nb, want_null)
    return _match_text, False


def _compile_where_column(
    f: _File, idx: int, raw: Any
) -> tuple[Callable[[np.ndarray, np.ndarray | None], np.ndarray], bool]:
    """Compile a `where[col]` filter into `(pred_fn(arr, nb) -> bool_mask, is_impossible)`."""
    name = f.names[idx]
    sl = f.sc.columns[idx]
    kind = int(sl.phys_kind)
    lg = f.logical(idx)
    b = T.base_type(lg)
    real_nullable = bool(sl.column_flags & AURA_COL_NULLABLE)
    want_null, vals = _unpack_where_values(name, raw)

    def finish_empty() -> tuple[Callable[[np.ndarray, np.ndarray | None], np.ndarray], bool]:
        if want_null and real_nullable:
            return (lambda arr, nb: (nb != 0) if nb is not None else np.zeros(len(arr), np.bool_)), False
        return (lambda arr, nb: np.zeros(len(arr), np.bool_)), True

    if b == "null":
        if want_null:
            return (lambda arr, nb: np.ones(len(arr), np.bool_)), False
        return (lambda arr, nb: np.zeros(len(arr), np.bool_)), True

    if kind == AURA_KIND_STR or int(sl.text_form):
        binary = "binary" in T.dict_value_type(lg) or b == "fixed_size_binary"
        enc: list[bytes] = []
        for x in vals:
            if binary:
                if not isinstance(x, (bytes, bytearray, memoryview)):
                    raise TypeError(f"where[{name!r}]: expected bytes for binary column, got {type(x).__name__}")
                enc.append(bytes(x))
            else:
                if not isinstance(x, str):
                    raise TypeError(f"where[{name!r}]: expected str for text column, got {type(x).__name__}")
                enc.append(x.encode("utf-8"))
        if int(sl.text_form):
            return _compile_where_text(f, idx, enc, want_null, finish_empty)
        match_ids = np.zeros(0, dtype=np.int64)
        n_dict = 0
        if enc:
            offs, data = f.str_dict(idx)
            n_dict = len(offs) - 1
            if n_dict > 0:
                uniq = list(set(enc))
                if pa is not None:
                    d_arr = f.arrow_dict(idx, binary)
                    v_arr = pa.array(uniq, type=d_arr.type)
                    match_ids = np.flatnonzero(np.asarray(pc.is_in(d_arr, value_set=v_arr)))
                else:
                    mv = memoryview(data)
                    tset = set(uniq)
                    match_ids = np.array(
                        [k for k in range(n_dict) if bytes(mv[int(offs[k]):int(offs[k + 1])]) in tset],
                        dtype=np.int64,
                    )
        if len(match_ids) == 0:
            return finish_empty()
        if len(match_ids) == 1:
            mid = np.int32(match_ids[0])
            return (lambda arr, nb: _apply_null_where(arr == mid, nb, want_null)), False
        lut = np.zeros(max(n_dict, 1), dtype=np.bool_)
        lut[match_ids] = True
        return (lambda arr, nb: _apply_null_where(lut[arr], nb, want_null)), False

    if kind == AURA_KIND_BYTES16:
        b16_list: list[bytes] = []
        for x in vals:
            if isinstance(x, _uuid.UUID):
                b16_list.append(x.bytes)
            elif isinstance(x, (bytes, bytearray, memoryview)):
                bx = bytes(x)
                if len(bx) == 16:
                    b16_list.append(bx)
            else:
                raise TypeError(f"where[{name!r}]: expected 16-byte bytes or UUID, got {type(x).__name__}")
        if not b16_list:
            return finish_empty()
        uniq_b16 = sorted(set(b16_list))
        t_v16 = np.frombuffer(b"".join(uniq_b16), dtype="V16")

        def _match_b16(arr: np.ndarray, nb: np.ndarray | None, tv: np.ndarray = t_v16) -> np.ndarray:
            v = np.ascontiguousarray(arr).view("V16").ravel()
            m = (v == tv[0]) if len(tv) == 1 else np.isin(v, tv)
            return _apply_null_where(m, nb, want_null)

        return _match_b16, False

    if kind == AURA_KIND_BOOL:
        bset: set[bool] = set()
        for x in vals:
            if not isinstance(x, (bool, np.bool_)):
                raise TypeError(f"where[{name!r}]: expected bool, got {type(x).__name__}")
            bset.add(bool(x))
        if not bset:
            return finish_empty()
        if len(bset) == 2:
            return (lambda arr, nb: _apply_null_where(np.ones(len(arr), np.bool_), nb, want_null)), False
        only = next(iter(bset))
        return (lambda arr, nb, v0=only: _apply_null_where(arr.astype(np.bool_) == v0, nb, want_null)), False

    if b in ("timestamp", "date32", "date64"):
        unit = "ms" if b == "date64" else ("D" if b == "date32" else (T.time_unit(lg) or "ns"))
        ts_targets: list[int] = []
        for x in vals:
            if isinstance(x, (bool, np.bool_)):
                raise TypeError(f"where[{name!r}]: expected timestamp/date or int, got bool")
            if isinstance(x, (int, np.integer)):
                iv = int(x)
                if -(1 << 63) <= iv < (1 << 63):
                    ts_targets.append(iv)
            else:
                if unit == "D":
                    if isinstance(x, str) and _DATE_ONLY.match(x.strip()):
                        x = _dt.date.fromisoformat(x.strip())
                    lo_s = _to_epoch(x, "s", ceil=False)
                    hi_s = _to_epoch(x, "s", ceil=True)
                    if lo_s == hi_s and lo_s % 86400 == 0:
                        ts_targets.append(lo_s // 86400)
                else:
                    lo_t = _to_epoch(x, unit, ceil=False)
                    hi_t = _to_epoch(x, unit, ceil=True)
                    if lo_t == hi_t and -(1 << 63) <= lo_t < (1 << 63):
                        ts_targets.append(lo_t)
        if not ts_targets:
            return finish_empty()
        t_arr = np.array(sorted(set(ts_targets)), dtype=np.int64)
        fn = (lambda arr, nb, v0=t_arr[0]: _apply_null_where(arr == v0, nb, want_null)) if len(t_arr) == 1 \
            else (lambda arr, nb, ta=t_arr: _apply_null_where(np.isin(arr, ta), nb, want_null))
        return fn, False

    if b in ("time32", "time64", "duration"):
        t_unit = T.time_unit(lg) or "ns"
        step_ns = {"s": 10**9, "ms": 10**6, "us": 10**3, "ns": 1}[t_unit]
        dur_targets: list[int] = []
        for x in vals:
            if isinstance(x, (bool, np.bool_)):
                raise TypeError(f"where[{name!r}]: expected int or timedelta, got bool")
            if isinstance(x, (int, np.integer)):
                iv = int(x)
            elif isinstance(x, np.timedelta64):
                ns = int(x.astype("timedelta64[ns]").astype(np.int64))
                if ns % step_ns != 0:
                    continue
                iv = ns // step_ns
            elif isinstance(x, _dt.timedelta):
                us = (x.days * 86400 + x.seconds) * 10**6 + x.microseconds
                ns = us * 1000
                if ns % step_ns != 0:
                    continue
                iv = ns // step_ns
            else:
                raise TypeError(f"where[{name!r}]: expected int or timedelta, got {type(x).__name__}")
            if -(1 << 63) <= iv < (1 << 63):
                dur_targets.append(iv)
        if not dur_targets:
            return finish_empty()
        t_arr = np.array(sorted(set(dur_targets)), dtype=np.int64)
        fn = (lambda arr, nb, v0=t_arr[0]: _apply_null_where(arr == v0, nb, want_null)) if len(t_arr) == 1 \
            else (lambda arr, nb, ta=t_arr: _apply_null_where(np.isin(arr, ta), nb, want_null))
        return fn, False

    if b in T._INT_TYPES:
        u64_mode = b == "uint64"
        int_targets: list[int] = []
        for x in vals:
            if isinstance(x, (bool, np.bool_)) or not isinstance(x, (int, np.integer, float, np.floating)):
                raise TypeError(f"where[{name!r}]: expected number for integer column, got {type(x).__name__}")
            if isinstance(x, (float, np.floating)):
                fx = float(x)
                if not _math.isfinite(fx) or fx != _math.trunc(fx):
                    continue
                ix = int(fx)
            else:
                ix = int(x)
            if u64_mode:
                if 0 <= ix < (1 << 64):
                    int_targets.append(ix)
            else:
                if -(1 << 63) <= ix < (1 << 63):
                    int_targets.append(ix)
        if not int_targets:
            return finish_empty()
        dt_t = np.uint64 if u64_mode else np.int64
        t_arr = np.array(sorted(set(int_targets)), dtype=dt_t)
        t_f64 = t_arr.astype(np.float64)

        def _match_int(arr: np.ndarray, nb: np.ndarray | None, ta: np.ndarray = t_arr, tf: np.ndarray = t_f64) -> np.ndarray:
            if arr.dtype == np.float64:
                m = (arr == tf[0]) if len(tf) == 1 else np.isin(arr, tf)
            else:
                av = arr.view(np.uint64) if u64_mode else arr
                m = (av == ta[0]) if len(ta) == 1 else np.isin(av, ta)
            return _apply_null_where(m, nb, want_null)

        return _match_int, False

    if b == "decimal":
        _, _, dscale = T.decimal_params(lg)
        dec_pairs: list[tuple[int, int]] = []
        scale_dec = _decimal.Decimal(10) ** dscale
        for x in vals:
            if isinstance(x, (bool, np.bool_)) or not isinstance(
                x, (int, np.integer, float, np.floating, _decimal.Decimal, str)
            ):
                raise TypeError(f"where[{name!r}]: expected Decimal or number, got {type(x).__name__}")
            try:
                dx = _decimal.Decimal(str(x)) if isinstance(x, (float, np.floating)) else _decimal.Decimal(x)
            except _decimal.InvalidOperation:
                continue
            if not dx.is_finite():
                continue
            scaled = dx * scale_dec
            if scaled != scaled.to_integral_value():
                continue
            iv = int(scaled)
            if -(1 << 127) <= iv < (1 << 127):
                lo_u = iv & 0xFFFFFFFFFFFFFFFF
                hi_u = (iv >> 64) & 0xFFFFFFFFFFFFFFFF
                lo_i = lo_u - (1 << 64) if lo_u >= (1 << 63) else lo_u
                hi_i = hi_u - (1 << 64) if hi_u >= (1 << 63) else hi_u
                dec_pairs.append((lo_i, hi_i))
        if not dec_pairs:
            return finish_empty()
        uniq_pairs = sorted(set(dec_pairs))
        fit64 = [lo for lo, hi in uniq_pairs if hi == (lo >> 63)]
        fit64_arr = np.array(fit64, dtype=np.int64)

        def _match_dec(arr: np.ndarray, nb: np.ndarray | None) -> np.ndarray:
            if arr.ndim == 1:
                if len(fit64_arr) == 0:
                    m = np.zeros(len(arr), np.bool_)
                elif len(fit64_arr) == 1:
                    m = arr == fit64_arr[0]
                else:
                    m = np.isin(arr, fit64_arr)
            else:
                m = np.zeros(len(arr), np.bool_)
                for lo_i, hi_i in uniq_pairs:
                    m |= (arr[:, 0] == lo_i) & (arr[:, 1] == hi_i)
            return _apply_null_where(m, nb, want_null)

        return _match_dec, False

    if b in ("float", "double", "halffloat"):
        want_nan = False
        f_targets: list[float] = []
        for x in vals:
            if isinstance(x, (bool, np.bool_)) or not isinstance(x, (int, np.integer, float, np.floating, _decimal.Decimal)):
                raise TypeError(f"where[{name!r}]: expected number, got {type(x).__name__}")
            fx = float(x)
            if _math.isnan(fx):
                want_nan = True
            else:
                f_targets.append(fx)
        f_dtype = np.float16 if b == "halffloat" else (np.float32 if b == "float" else np.float64)
        cast_targets: list[Any] = []
        with np.errstate(over="ignore", invalid="ignore"):
            for fx in f_targets:
                cx = f_dtype(fx)
                if _math.isinf(fx) or not np.isinf(cx):
                    cast_targets.append(cx)
        if not cast_targets and not want_nan:
            return finish_empty()
        t_farr = np.unique(np.array(cast_targets, dtype=f_dtype)) if cast_targets else np.zeros(0, dtype=f_dtype)

        def _match_float(arr: np.ndarray, nb: np.ndarray | None) -> np.ndarray:
            if arr.dtype == np.int64:
                if f.bits(idx):
                    fv = arr.astype(np.uint16).view(np.float16) if b == "halffloat" else arr.astype(np.uint32).view(np.float32)
                else:
                    fv = arr.astype(np.float64) / (10.0 ** int(sl.scale))
                    if f_dtype != np.float64:
                        fv = fv.astype(f_dtype)
            else:
                fv = arr
                if f_dtype != np.float64:
                    fv = fv.astype(f_dtype)
            if len(t_farr) == 0:
                m = np.zeros(len(fv), np.bool_)
            elif len(t_farr) == 1:
                m = fv == t_farr[0]
            else:
                m = np.isin(fv, t_farr)
            if want_nan:
                m = m | np.isnan(fv)
            return _apply_null_where(m, nb, want_null)

        return _match_float, False

    raise TypeError(f"where[{name!r}]: unsupported column type {lg!r}")


def _compile_where_side(name: str, book: dict[str, Any], raw: Any) -> tuple[Callable[[np.ndarray], np.ndarray], bool]:
    want_null, vals = _unpack_where_values(name, raw)
    _ = want_null
    sm = book["side_meta"]
    lg = sm["type"]
    b = T.base_type(lg)
    bid_v = sm["bid"]
    ask_v = sm["ask"]
    if "binary" in T.dict_value_type(lg) or "binary" in lg:
        bid_cmp: Any = str(bid_v).encode("utf-8")
        ask_cmp: Any = str(ask_v).encode("utf-8")
    elif b == "bool":
        bid_cmp, ask_cmp = bool(bid_v), bool(ask_v)
    else:
        bid_cmp, ask_cmp = bid_v, ask_v
    want_bid = want_ask = False
    for x in vals:
        if isinstance(bid_cmp, bytes):
            if not isinstance(x, (bytes, bytearray, memoryview)):
                raise TypeError(f"where[{name!r}]: expected bytes, got {type(x).__name__}")
            bx = bytes(x)
            want_bid = want_bid or (bx == bid_cmp)
            want_ask = want_ask or (bx == ask_cmp)
        elif isinstance(bid_cmp, bool):
            if not isinstance(x, (bool, np.bool_)):
                raise TypeError(f"where[{name!r}]: expected bool, got {type(x).__name__}")
            want_bid = want_bid or (bool(x) == bid_cmp)
            want_ask = want_ask or (bool(x) == ask_cmp)
        elif isinstance(bid_cmp, str):
            if not isinstance(x, str):
                raise TypeError(f"where[{name!r}]: expected str, got {type(x).__name__}")
            want_bid = want_bid or (x == bid_cmp)
            want_ask = want_ask or (x == ask_cmp)
        else:
            if isinstance(x, (bool, np.bool_)) or not isinstance(x, (int, np.integer, float, np.floating)):
                raise TypeError(f"where[{name!r}]: expected number, got {type(x).__name__}")
            want_bid = want_bid or (x == bid_cmp)
            want_ask = want_ask or (x == ask_cmp)
    if not want_bid and not want_ask:
        return (lambda is_ask: np.zeros(len(is_ask), np.bool_)), True
    if want_bid and want_ask:
        return (lambda is_ask: np.ones(len(is_ask), np.bool_)), False
    if want_ask:
        return (lambda is_ask: is_ask), False
    return (lambda is_ask: ~is_ask), False


def _unfolded_ticks(f: _File, book: dict[str, Any], name: str, as_float: bool) -> tuple[int | None, bool]:
    """(scale, nan_missing) for a where= filter on a level column of a wide book: the decimal scale of the
    stored price or quantity when the column comes back as integer ticks of a float column (None when it
    comes back in its own units), and whether a missing level stands for a NaN the caller wrote."""
    px = any(d["px"] == name for d in book["bids"] + book["asks"])
    i = f.names.index(book["price"] if px else book["qty"])
    sl = f.sc.columns[i]
    ticks = not _column_out_f64(f, i, as_float) and T.base_type(f.logical(i)) in ("double", "float", "halffloat") \
        and sl.scale != 255
    return (int(sl.scale) if ticks else None), book.get("missing") == "nan"


def _compile_where_unfolded(name: str, raw: Any, scale: int | None = None,
                            nan_missing: bool = False) -> tuple[Callable[[Any], np.ndarray], bool]:
    """Filter on a level column of a wide book. Values are in the column's own units whatever `as_float`
    is: with `scale` (the column comes back as ticks) the ticks are compared as the floats that
    as_float=True returns, and a missing level as the NaN it stands for when `nan_missing`."""
    want_null, vals = _unpack_where_values(name, raw)
    want_nan = False
    nums: list[float] = []
    for x in vals:
        if isinstance(x, (bool, np.bool_)) or not isinstance(x, (int, np.integer, float, np.floating, _decimal.Decimal)):
            raise TypeError(f"where[{name!r}]: expected number, got {type(x).__name__}")
        fx = float(x)
        if _math.isnan(fx):
            want_nan = True
        else:
            nums.append(fx)
    if not nums and not want_nan and not want_null:
        return (lambda col: np.zeros(len(col), np.bool_)), True
    t_arr = np.unique(np.array(nums, dtype=np.float64)) if nums else np.zeros(0, dtype=np.float64)

    def _match_unfolded(col: Any) -> np.ndarray:
        is_masked = isinstance(col, np.ma.MaskedArray)
        data = np.asarray(col.data if is_masked else col)
        mask = np.asarray(np.ma.getmaskarray(col), dtype=np.bool_) if is_masked else None
        dv = data.astype(np.float64) if data.dtype != np.float64 else data
        if scale is not None and data.dtype.kind in "iu":
            dv = dv / 10.0 ** scale  # ticks -> values, the division the core does for as_float=True
            if nan_missing and mask is not None:
                dv, mask = np.where(mask, np.nan, dv), None
        m = np.zeros(len(dv), np.bool_) if len(t_arr) == 0 else (
            (dv == t_arr[0]) if len(t_arr) == 1 else np.isin(dv, t_arr)
        )
        if want_nan and dv.dtype.kind == "f":
            m = m | np.isnan(dv)
        if mask is not None:
            m = (m & ~mask) | mask if want_null else (m & ~mask)
        return m

    return _match_unfolded, False


_POOL_MIN = 1 << 18  # bytes; smaller arrays come from NumPy, whose allocator reuses them anyway


def _empty(shape: int | tuple[int, ...], dtype: Any) -> np.ndarray:
    """An uninitialised array for decoded values that the caller keeps.

    Large ones come from pyarrow's memory pool when pyarrow is installed. The pool keeps freed memory
    for the next allocation, while NumPy's (glibc's) large blocks go back to the kernel, which must then
    fault in and zero fresh pages on the next read: on a busy Linux box that took 30-60% of the CPU time
    of a read (most of it kernel time). The array owns its buffer (``.base``) and is writable."""
    dt = np.dtype(dtype)
    nbytes = (shape if isinstance(shape, int) else _math.prod(shape)) * dt.itemsize
    if pa is None or nbytes < _POOL_MIN:
        return np.empty(shape, dt)
    return np.frombuffer(pa.allocate_buffer(nbytes), dt).reshape(shape)


def _zeros(shape: int | tuple[int, ...], dtype: Any) -> np.ndarray:
    a = _empty(shape, dtype)
    a.fill(0)
    return a


def _alloc_column_outs(
    f: _File,
    columns: Iterable[int],
    p_rows: int,
    c_rows: int,
    as_float: bool,
    *,
    aligned_axes: int = 0,
    packed_vals: set[int] | None = None,
    packed_nulls: set[int] | None = None,
) -> tuple[Any, dict[int, np.ndarray], dict[int, np.ndarray], dict[int, np.ndarray]]:
    outs = (AuraColOutC * AURA_MAX_COLUMNS)()
    bufs: dict[int, np.ndarray] = {}
    nullbufs: dict[int, np.ndarray] = {}
    words_map: dict[int, np.ndarray] = {}
    for i in sorted(columns):
        sl = f.sc.columns[i]
        nrows = p_rows if sl.axis == 0 else c_rows
        kind = int(sl.phys_kind)
        axis_aligned = bool(aligned_axes & (1 << int(sl.axis)))
        out_flags = 0
        if sl.column_flags & AURA_COL_NULLABLE:
            text_needs_byte_nb = (kind == AURA_KIND_STR and T.base_type(f.logical(i)) != "dictionary") or \
                bool(sl.text_form)
            if axis_aligned and packed_nulls is not None and not text_needs_byte_nb:
                nbuf = _empty((nrows + 7) >> 3, np.uint8)
                nullbufs[i] = nbuf
                outs[i].nulls = nbuf.ctypes.data_as(POINTER(c_uint8))
                out_flags |= AURA_OUT_BITMAP_NULLS
                packed_nulls.add(i)
            else:
                nbuf = _zeros(nrows, np.uint8)
                nullbufs[i] = nbuf
                outs[i].nulls = nbuf.ctypes.data_as(POINTER(c_uint8))
        if kind in (AURA_KIND_INT64, AURA_KIND_FLOAT64):
            f64 = _column_out_f64(f, i, as_float)
            if f64:
                out_flags |= AURA_OUT_F64
            outs[i].out_is_f64 = out_flags
            if not f64 and kind == AURA_KIND_INT64 and sl.column_flags & AURA_COL_EXCEPTIONS:
                words = _empty((2, nrows), np.int64)
                outs[i].hi = words[1].ctypes.data_as(c_void_p)
                bufs[i] = words.T
                words_map[i] = words
                outs[i].data = words[0].ctypes.data_as(c_void_p)
                continue
            arr = _empty(nrows, np.float64 if f64 else np.int64)
        elif kind == AURA_KIND_BOOL:
            if axis_aligned and packed_vals is not None and T.base_type(f.logical(i)) != "null":
                arr = _empty((nrows + 7) >> 3, np.uint8)
                out_flags |= AURA_OUT_BITMAP_VALS
                packed_vals.add(i)
            else:
                arr = _empty(nrows, np.bool_)
            outs[i].out_is_f64 = out_flags
        elif kind == AURA_KIND_BYTES16 and sl.text_form:
            # UUID text: 16 bytes per row in words[0:2], the exception words in words[2] (_join_uuid_words)
            words = _empty((3, nrows), np.int64)
            outs[i].data = words.ctypes.data_as(c_void_p)
            outs[i].hi = words[2].ctypes.data_as(c_void_p)
            outs[i].out_is_f64 = out_flags
            words_map[i] = words
            bufs[i] = words
            continue
        elif kind == AURA_KIND_BYTES16:
            arr = _empty((nrows, 16), np.uint8)
            outs[i].out_is_f64 = out_flags
        elif kind == AURA_KIND_STR:
            arr = _empty(nrows, np.int32)
            outs[i].out_is_f64 = out_flags
        else:
            raise AuraError(f"column {f.names[i]!r} has an unknown physical kind {kind}")
        bufs[i] = arr
        outs[i].data = arr.ctypes.data_as(c_void_p)
    return outs, bufs, nullbufs, words_map


def _join_uuid_words(f: _File, bufs: dict[int, np.ndarray], words: dict[int, np.ndarray]) -> None:
    """UUID-text columns as (n, 3) int64 rows (16 bytes, then the exception word) once the core wrote them."""
    for i, w in words.items():
        if f.sc.columns[i].phys_kind == AURA_KIND_BYTES16:
            n = w.shape[1]
            bufs[i] = np.concatenate([w[:2].reshape(n, 2), w[2][:, None]], axis=1)


def _contiguous_runs(indices: list[int]) -> list[tuple[int, int]]:
    if not indices:
        return []
    runs: list[tuple[int, int]] = []
    s = e = indices[0]
    for b in indices[1:]:
        if b == e + 1:
            e = b
        else:
            runs.append((s, e + 1))
            s = e = b
    runs.append((s, e + 1))
    return runs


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
               A sequence, set or 1-D array matches any listed value; ``None`` matches nulls. String
               columns resolve against the file's dictionary before decoding blocks, and non-matching
               blocks are skipped before decoding the remaining columns.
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
    as_float:  ``False`` returns decimal columns as their integer ticks (see ``aura.info`` for scales).
               By default a float column comes back as floats and an Arrow decimal column as exact
               ``decimal.Decimal`` objects (NumPy has no decimal type; ``as_arrow=True`` is the fast way).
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
    if isinstance(threads, bool) or not isinstance(threads, (int, np.integer)) or threads < 0:
        raise ValueError(f"threads must be a whole number of threads (0 = automatic), got {threads!r}")
    with _File(source, verify_crc) as f:
        lib = f.lib
        f.threads = int(threads)
        t_lo, t_hi, b0_val, b1_val, p_rows, c_rows = f.select_time(start, end)

        if replay:
            if depth is not None or columns is not None or where is not None or nested or as_arrow:
                raise ValueError("replay=True returns its own arrays and cannot be combined with other read options")
            return _read_replay(f, b0_val, b1_val, threads, verify_crc)
        if depth is not None:
            if isinstance(depth, bool) or not isinstance(depth, (int, np.integer)):
                raise TypeError(f"depth must be a whole number of levels (1..64), got {depth!r}")
            if columns is not None or where is not None or nested or as_arrow:
                raise ValueError(
                    "depth= returns its own arrays and cannot be combined with columns=, where=, nested= or as_arrow="
                )
            return _read_depth(f, int(depth), b0_val, b1_val, p_rows, t_lo, t_hi, as_float, threads, verify_crc)

        wide_book = f.book is not None and f.book.get("layout") == "wide" and f.ngroups == 2 and not nested
        flat_book = f.book is not None and f.book.get("layout") == "flat" and f.ngroups == 2 and not nested
        side_name = f.book["side"] if flat_book else None  # type: ignore[index]
        name_to_idx = {nm: i for i, nm in enumerate(f.names)}
        wide_msg: list[str] = []
        wide_lvl: list[str] = []
        wide_need: list[str] = []
        if wide_book:
            natural = list(f.book["order"])  # type: ignore[index]
            req, wide_msg, wide_lvl = _wide_request(f.book, columns)  # type: ignore[arg-type]
        else:
            if flat_book:
                natural = [n for n in f.book["order"] if n == side_name or n in f.names]  # type: ignore[index]
            else:
                natural = [f.names[i] for i in f.column_order()]

            if columns is not None:
                req = list(columns)
                known = set(natural)
                for nm in req:
                    if nm not in known:
                        raise KeyError(f"no column named {nm!r}; available: {natural}")
                if len(set(req)) != len(req):
                    raise ValueError("`columns` lists a name twice")
            else:
                req = natural

        axis0_where: list[tuple[int, Callable[[np.ndarray, np.ndarray | None], np.ndarray]]] = []
        axis1_where: list[tuple[int, Callable[[np.ndarray, np.ndarray | None], np.ndarray]]] = []
        side_where: Callable[[np.ndarray], np.ndarray] | None = None
        wide_lvl_where: list[tuple[str, Callable[[Any], np.ndarray]]] = []
        impossible = False
        if where:
            known_set = set(natural)
            wide_levels = _wide_level_names(f.book) if wide_book else set()  # type: ignore[arg-type]
            for w_nm, w_val in where.items():
                if w_nm not in known_set:
                    raise KeyError(f"no column named {w_nm!r}; available: {natural}")
                if wide_book and w_nm in wide_levels:
                    tick = _unfolded_ticks(f, f.book, w_nm, as_float)  # type: ignore[arg-type]
                    u_fn, imp = _compile_where_unfolded(w_nm, w_val, *tick)
                    wide_lvl_where.append((w_nm, u_fn))
                    impossible = impossible or imp
                elif flat_book and w_nm == side_name:
                    s_fn, imp = _compile_where_side(w_nm, f.book, w_val)  # type: ignore[arg-type]
                    side_where = s_fn
                    impossible = impossible or imp
                else:
                    w_idx = name_to_idx[w_nm]
                    if f.sc.columns[w_idx].axis == 1:
                        if not flat_book:
                            raise ValueError(
                                f"where cannot filter level column {w_nm!r} when reading a two-level book with nested=True"
                            )
                        fn1, imp = _compile_where_column(f, w_idx, w_val)
                        axis1_where.append((w_idx, fn1))
                        impossible = impossible or imp
                    else:
                        fn0, imp = _compile_where_column(f, w_idx, w_val)
                        axis0_where.append((w_idx, fn0))
                        impossible = impossible or imp

        wide_unfold_cols = list(dict.fromkeys(wide_lvl + [nm for nm, _ in wide_lvl_where]))
        wide_direct = False
        if wide_book:
            if wide_unfold_cols:
                levels = f.book["bids"] + f.book["asks"]  # type: ignore[index]
                wide_need = [f.book[k] for k, tag in (("price", "px"), ("qty", "qt"))  # type: ignore[index]
                             if any(d[tag] in wide_unfold_cols for d in levels)]
                # without filters on level or message columns, the core writes the level columns itself
                wide_direct = not wide_lvl_where and not axis0_where and \
                    _wide_direct_ok(f, [name_to_idx[nm] for nm in wide_need])
            want = [name_to_idx[nm] for nm in wide_msg + ([] if wide_direct else wide_need)]
        else:
            want = [name_to_idx[nm] for nm in req if nm != side_name]

        decode = set(want) | {idx for idx, _ in axis0_where} | {idx for idx, _ in axis1_where}
        filtering = (t_lo is not None or t_hi is not None) and f.ts_idx is not None
        if filtering:
            decode.add(f.ts_idx)  # type: ignore[arg-type]

        if impossible:
            b1_val = b0_val
            p_rows = c_rows = 0

        p_mask: np.ndarray | None = None
        c_mask: np.ndarray | None = None
        packed_vals: set[int] = set()
        packed_nulls: set[int] = set()
        flat_bufs: dict[int, np.ndarray] = {}  # message columns already repeated on the level rows
        flat_nulls: dict[int, np.ndarray] = {}
        flat_group: np.ndarray | None = None  # group (0 bid, 1 ask) of each level row
        phase1_columns = sorted({idx for idx, _ in axis0_where} | ({f.ts_idx} if (filtering and axis0_where) else set()))
        other_columns = sorted(decode - set(phase1_columns))

        if p_rows > 0 and phase1_columns and (other_columns or f.ngroups > 0):
            # Two-phase block-pruned read: decode only axis-0 filter columns first, prune blocks with 0 matches,
            # then decode the remaining requested columns only on blocks that survived.
            outs1, bufs, nullbufs, words1 = _alloc_column_outs(f, phase1_columns, p_rows, 0, as_float)
            _check(lib.aura_file_read_blocks(
                f.ptr, b0_val, b1_val, byref(AuraMaskC.of(phase1_columns)), outs1, None, int(threads), int(verify_crc)
            ), "read failed")
            _join_uuid_words(f, bufs, words1)
            pm = np.ones(p_rows, dtype=np.bool_)
            if filtering:
                tm = _time_mask(f, bufs[f.ts_idx], nullbufs.get(f.ts_idx), t_lo, t_hi)  # type: ignore[index, arg-type]
                if tm is not None:
                    pm &= tm
            for w_idx, w_fn in axis0_where:
                pm &= w_fn(bufs[w_idx], nullbufs.get(w_idx))

            if not pm.any():
                p_rows = c_rows = 0
                _, bufs, nullbufs, words0 = _alloc_column_outs(f, decode, 0, 0, as_float)
                _join_uuid_words(f, bufs, words0)
                group_arrs = [np.zeros(0, dtype=np.int64) for _ in range(f.ngroups)]
            else:
                hit_blocks: list[int] = []
                p_slices: list[slice] = []
                p_off = 0
                kept_p = 0
                kept_c = 0
                for b_idx in range(b0_val, b1_val):
                    bi = lib.aura_file_block_info(f.ptr, b_idx).contents
                    pr_b, cr_b = int(bi.parent_rows), int(bi.child_rows)
                    slc = slice(p_off, p_off + pr_b)
                    if pm[slc].any():
                        hit_blocks.append(b_idx)
                        p_slices.append(slc)
                        kept_p += pr_b
                        kept_c += cr_b
                    p_off += pr_b

                if len(hit_blocks) < (b1_val - b0_val):
                    pm = np.concatenate([pm[s] for s in p_slices])
                    for s_i in phase1_columns:
                        bufs[s_i] = np.concatenate([bufs[s_i][s] for s in p_slices], axis=0)
                        if s_i in nullbufs:
                            nullbufs[s_i] = np.concatenate([nullbufs[s_i][s] for s in p_slices], axis=0)
                    p_rows, c_rows = kept_p, kept_c

                outs2, bufs2, nullbufs2, words2 = _alloc_column_outs(f, other_columns, p_rows, c_rows, as_float)
                group_arrs = [_zeros(p_rows, np.int64) for _ in range(f.ngroups)]
                runs = _contiguous_runs(hit_blocks)
                if len(runs) == 1:
                    rb0, rb1 = runs[0]
                    gp2 = None
                    if f.ngroups > 0:
                        gp2 = (POINTER(c_int64) * f.ngroups)()
                        for g in range(f.ngroups):
                            gp2[g] = group_arrs[g].ctypes.data_as(POINTER(c_int64))
                    _check(lib.aura_file_read_blocks(
                        f.ptr, rb0, rb1, byref(AuraMaskC.of(other_columns)), outs2, gp2, int(threads), 0
                    ), "read failed")
                else:
                    cur_p = cur_c = 0
                    wmask2 = AuraMaskC.of(other_columns)
                    for rb0, rb1 in runs:
                        run_p = run_c = 0
                        for b_idx in range(rb0, rb1):
                            bi = lib.aura_file_block_info(f.ptr, b_idx).contents
                            run_p += int(bi.parent_rows)
                            run_c += int(bi.child_rows)
                        run_outs = (AuraColOutC * AURA_MAX_COLUMNS)()
                        for s_i in other_columns:
                            sl = f.sc.columns[s_i]
                            off = cur_p if sl.axis == 0 else cur_c
                            run_outs[s_i].out_is_f64 = outs2[s_i].out_is_f64
                            if s_i in nullbufs2:
                                run_outs[s_i].nulls = nullbufs2[s_i][off:].ctypes.data_as(POINTER(c_uint8))
                            if s_i in words2 and sl.phys_kind == AURA_KIND_BYTES16:  # UUID text
                                w_arr = words2[s_i]
                                run_outs[s_i].data = w_arr.reshape(-1)[2 * off:].ctypes.data_as(c_void_p)
                                run_outs[s_i].hi = w_arr[2, off:].ctypes.data_as(c_void_p)
                            elif s_i in words2:
                                w_arr = words2[s_i]
                                run_outs[s_i].data = w_arr[0, off:].ctypes.data_as(c_void_p)
                                run_outs[s_i].hi = w_arr[1, off:].ctypes.data_as(c_void_p)
                            else:
                                run_outs[s_i].data = bufs2[s_i][off:].ctypes.data_as(c_void_p)
                        run_gp = None
                        if f.ngroups > 0:
                            run_gp = (POINTER(c_int64) * f.ngroups)()
                            for g in range(f.ngroups):
                                run_gp[g] = group_arrs[g][cur_p:].ctypes.data_as(POINTER(c_int64))
                        _check(lib.aura_file_read_blocks(
                            f.ptr, rb0, rb1, byref(wmask2), run_outs, run_gp, int(threads), 0
                        ), "read failed")
                        cur_p += run_p
                        cur_c += run_c

                _join_uuid_words(f, bufs2, words2)
                bufs.update(bufs2)
                nullbufs.update(nullbufs2)
                if not pm.all():
                    p_mask = pm
                    if f.ngroups > 0:
                        c_mask = np.repeat(pm, sum(group_arrs)) if c_rows > 0 else np.zeros(0, np.bool_)
                        group_arrs = [ga[pm] for ga in group_arrs]
        else:
            aligned_axes = (
                int(lib.aura_file_blocks_aligned(f.ptr, b0_val, b1_val))
                if as_arrow and p_rows > 0 and not filtering and not where and not flat_book
                else 0
            )
            outs, bufs, nullbufs, words_all = _alloc_column_outs(
                f, decode, p_rows, c_rows, as_float,
                aligned_axes=aligned_axes, packed_vals=packed_vals, packed_nulls=packed_nulls,
            )
            group_arrs = []
            gp = None
            if f.ngroups > 0:
                gp = (POINTER(c_int64) * f.ngroups)()
                for g in range(f.ngroups):
                    ga = _empty(p_rows, np.int64)  # the core writes the count of every message of the range
                    group_arrs.append(ga)
                    gp[g] = ga.ctypes.data_as(POINTER(c_int64))

            # a flat book read whole: the decoder threads repeat the message columns on the level rows
            # themselves and record each level row's side, block by block, instead of np.repeat over the
            # whole file afterwards (a time window repeats only the rows it keeps, below)
            flat_columns = [i for i in want if f.sc.columns[i].axis == 0] if flat_book else []
            if flat_book and p_rows > 0 and not filtering and not axis0_where and hasattr(lib, "aura_file_read_flat"):
                flat_outs, flat_bufs, flat_nulls, _ = _alloc_column_outs(f, flat_columns, c_rows, c_rows, as_float)
                need_side = side_where is not None or side_name in req
                flat_group = _empty(c_rows, np.uint8) if need_side else None
                _check(lib.aura_file_read_flat(
                    f.ptr, b0_val, b1_val, byref(AuraMaskC.of(decode)), outs, flat_outs,
                    flat_group.ctypes.data_as(POINTER(c_uint8)) if flat_group is not None else None, gp,
                    int(threads), int(verify_crc)
                ), "read failed")
            elif p_rows > 0:
                _check(lib.aura_file_read_blocks(
                    f.ptr, b0_val, b1_val, byref(AuraMaskC.of(decode)), outs, gp, int(threads), int(verify_crc)
                ), "read failed")
            _join_uuid_words(f, bufs, words_all)

            if p_rows > 0 and (filtering or axis0_where):
                pm_single: np.ndarray | None = None
                if filtering:
                    pm_single = _time_mask(f, bufs[f.ts_idx], nullbufs.get(f.ts_idx), t_lo, t_hi)  # type: ignore[index, arg-type]
                for w_idx, w_fn in axis0_where:
                    wm = w_fn(bufs[w_idx], nullbufs.get(w_idx))
                    pm_single = wm if pm_single is None else (pm_single & wm)
                if pm_single is not None and not pm_single.all():
                    p_mask = pm_single
                    if f.ngroups > 0:
                        c_mask = np.repeat(pm_single, sum(group_arrs)) if c_rows > 0 else np.zeros(0, np.bool_)
                        group_arrs = [ga[pm_single] for ga in group_arrs]

        if wide_book:
            parts: dict[str, Any] = {}
            lvl_unfolded_np: dict[str, Any] = {}
            if wide_direct:
                parts.update(_read_wide_direct(f, wide_lvl, b0_val, b1_val, p_rows, p_mask, as_float, as_arrow,
                                               threads, verify_crc))
            elif wide_unfold_cols:
                lvl_raw: dict[str, np.ndarray] = {}
                for nm in wide_need:
                    i = name_to_idx[nm]
                    arr = bufs[i]
                    nb = nullbufs.get(i)
                    if c_mask is not None:
                        arr = arr[c_mask]
                        nb = nb[c_mask] if nb is not None else None
                    lvl_raw[nm] = np.asarray(_finish_numpy(f, i, arr, nb, as_float))
                if wide_lvl_where:
                    lvl_unfolded_np = _unfold_wide(
                        f.book, wide_unfold_cols, lvl_raw.get(f.book["price"]), lvl_raw.get(f.book["qty"]),  # type: ignore[arg-type, index]
                        group_arrs[0], group_arrs[1], False,
                    )
                    w_mask = np.ones(len(group_arrs[0]), dtype=np.bool_)
                    for w_nm, u_fn in wide_lvl_where:
                        w_mask &= u_fn(lvl_unfolded_np[w_nm])
                    if not w_mask.all():
                        for nm in wide_lvl:
                            v_col = lvl_unfolded_np[nm][w_mask]
                            if as_arrow:
                                is_m = isinstance(v_col, np.ma.MaskedArray)
                                vd = np.ascontiguousarray(v_col.data if is_m else v_col)
                                vm = np.asarray(np.ma.getmaskarray(v_col), dtype=np.bool_) if is_m else None
                                parts[nm] = pa.Array.from_buffers(
                                    pa.from_numpy_dtype(vd.dtype), len(vd), [_validity(vm), pa.py_buffer(vd)]
                                )
                            else:
                                parts[nm] = v_col
                        if p_mask is None:
                            p_mask = w_mask
                        else:
                            full_pm = p_mask.copy()
                            full_pm[p_mask] = w_mask
                            p_mask = full_pm
                    else:
                        for nm in wide_lvl:
                            v_col = lvl_unfolded_np[nm]
                            if as_arrow:
                                is_m = isinstance(v_col, np.ma.MaskedArray)
                                vd = np.ascontiguousarray(v_col.data if is_m else v_col)
                                vm = np.asarray(np.ma.getmaskarray(v_col), dtype=np.bool_) if is_m else None
                                parts[nm] = pa.Array.from_buffers(
                                    pa.from_numpy_dtype(vd.dtype), len(vd), [_validity(vm), pa.py_buffer(vd)]
                                )
                            else:
                                parts[nm] = v_col
                else:
                    parts.update(_unfold_wide(
                        f.book, wide_lvl, lvl_raw.get(f.book["price"]), lvl_raw.get(f.book["qty"]),  # type: ignore[arg-type, index]
                        group_arrs[0], group_arrs[1], as_arrow,
                    ))
            for nm in wide_msg:
                i = name_to_idx[nm]
                arr = bufs[i]
                nb = nullbufs.get(i)
                if p_mask is not None:
                    arr = arr[p_mask]
                    nb = nb[p_mask] if nb is not None else None
                nrows_w = p_rows if p_mask is None else None
                parts[nm] = (
                    _finish_arrow(
                        f, i, arr, nb,
                        nrows=nrows_w,
                        arr_is_bitmap=(i in packed_vals),
                        nb_is_bitmap=(i in packed_nulls),
                    )
                    if as_arrow
                    else _finish_numpy(f, i, arr, nb, as_float)
                )
            result = {nm: parts[nm] for nm in req}
            return (pa.table(result) if result else pa.table({})) if as_arrow else result

        result = {}
        per_row: np.ndarray | None = None
        flat_cm: np.ndarray | None = None
        is_ask_cached: np.ndarray | None = None
        if flat_book:
            per_row = group_arrs[0] + group_arrs[1]
            if flat_group is not None:
                is_ask_cached = flat_group.view(np.bool_)
                if c_mask is not None:
                    is_ask_cached = is_ask_cached[c_mask]
            elif side_where is not None or (side_name is not None and side_name in req):
                nb_, na_ = group_arrs[0], group_arrs[1]
                reps = np.empty(2 * len(nb_), dtype=np.int64)
                reps[0::2], reps[1::2] = nb_, na_
                is_ask_cached = np.repeat(np.tile(np.array([False, True]), len(nb_)), reps)
            if side_where is not None or axis1_where:
                n_flat = int(per_row.sum())
                flat_cm = np.ones(n_flat, dtype=np.bool_)
                if side_where is not None and is_ask_cached is not None:
                    flat_cm &= side_where(is_ask_cached)
                for w_idx, w_fn in axis1_where:
                    arr1 = bufs[w_idx][c_mask] if c_mask is not None else bufs[w_idx]
                    nb1_raw = nullbufs.get(w_idx)
                    nb1 = (nb1_raw[c_mask] if c_mask is not None else nb1_raw) if nb1_raw is not None else None
                    flat_cm &= w_fn(arr1, nb1)
                if flat_cm.all():
                    flat_cm = None

        for nm in req:
            if nm == side_name:
                assert is_ask_cached is not None
                ia = is_ask_cached[flat_cm] if flat_cm is not None else is_ask_cached
                result[nm] = _rebuild_side(f.book, ia, as_arrow, f)  # type: ignore[arg-type]
                continue
            i = name_to_idx[nm]
            sl = f.sc.columns[i]
            if i in flat_bufs:
                arr, nb = flat_bufs[i], flat_nulls.get(i)
                m = c_mask
                if c_mask is not None:
                    arr = arr[c_mask]
                    nb = nb[c_mask] if nb is not None else None
            else:
                arr = bufs[i]
                nb = nullbufs.get(i)
                m = p_mask if sl.axis == 0 else c_mask
                if m is not None:
                    arr = arr[m]
                    nb = nb[m] if nb is not None else None
                if flat_book and sl.axis == 0:
                    arr = np.repeat(arr, per_row, axis=0)
                    nb = np.repeat(nb, per_row) if nb is not None else None
            if flat_cm is not None:
                arr = arr[flat_cm]
                nb = nb[flat_cm] if nb is not None else None
            nrows_i = (p_rows if sl.axis == 0 else c_rows) if (not flat_book and m is None and flat_cm is None) else None
            result[nm] = (
                _finish_arrow(
                    f, i, arr, nb,
                    nrows=nrows_i,
                    arr_is_bitmap=(i in packed_vals),
                    nb_is_bitmap=(i in packed_nulls),
                )
                if as_arrow
                else _finish_numpy(f, i, arr, nb, as_float)
            )

        if f.ngroups > 0 and not flat_book and (columns is None or _counts):
            for g in range(f.ngroups):
                gn = f.sc.group_names[g].value.decode("utf-8", errors="replace")
                result[f"_{gn}_count"] = pa.array(group_arrs[g]) if as_arrow else group_arrs[g]

        if as_arrow:
            if f.ngroups > 0 and not flat_book:
                lens = {len(v) for v in result.values()}
                if len(lens) > 1:
                    raise AuraError(
                        "a two-level file read with nested=True has message and level columns of different "
                        "lengths and cannot be one Arrow table; use as_arrow=False, or select columns of one level"
                    )
            return pa.table(result) if result else pa.table({})
        return result


_EMPTY = object()  # a time bound that leaves nothing in range


def _double_toward(x: Any, up: bool) -> float:
    """The double next to the exact number x on the side of the range: the smallest double >= x for a
    start (up), the largest double <= x for an end."""
    try:
        d = float(x)
    except OverflowError:
        d = _math.inf if x > 0 else -_math.inf
    if up and d < x:
        d = _math.nextafter(d, _math.inf)
    elif not up and d > x:
        d = _math.nextafter(d, -_math.inf)
    return d


def _ts_values(f: _File, tv: np.ndarray) -> np.ndarray:
    """A decoded time column in its own domain, ready to compare with bounds of _File.bound: floats for a
    float column (from raw double, float32 or float16 bits, or decimal ticks), unsigned for uint64."""
    order = f.ts_order()
    sl = f.sc.columns[f.ts_idx]  # type: ignore[index]
    if tv.dtype == np.float64:
        return tv
    if order == AURA_ORDER_F64:
        return tv.view(np.float64)
    if order == AURA_ORDER_F32:
        return tv.astype(np.uint32).view(np.float32).astype(np.float64)
    if order == AURA_ORDER_F16:
        return tv.astype(np.uint16).view(np.float16).astype(np.float64)
    if order == AURA_ORDER_UINT64:
        return tv.view(np.uint64)
    if sl.phys_kind == AURA_KIND_FLOAT64:
        return tv / float(10 ** int(sl.scale))
    return tv


def _time_mask(f: _File, tv: np.ndarray, tnull: np.ndarray | None, t_lo: Any, t_hi: Any) -> np.ndarray | None:
    """Rows whose time is inside [t_lo, t_hi] (bounds of _File.bound, in the column's own domain), compared
    in the column's order; never a null or NaN time. None when all rows are."""
    x = _ts_values(f, tv)
    lo, hi = t_lo, t_hi
    if x.dtype == np.float64 and not f.ts_is_float():  # integer ticks read as floats: compare floats
        k = 10 ** int(f.sc.columns[f.ts_idx].scale)  # type: ignore[index]
        lo = None if lo is None else lo / k
        hi = None if hi is None else hi / k
    cast = x.dtype.type
    pm = np.ones(len(x), dtype=np.bool_)
    if lo is not None:
        pm &= x >= cast(lo)
    if hi is not None:
        pm &= x <= cast(hi)
    if tnull is not None:
        pm &= tnull == 0
    return None if pm.all() else pm


def _c_view(ptr: Any, ct: Any, shape: tuple[int, ...]) -> np.ndarray:
    """A copy of `shape` items of C type `ct` at `ptr`; empty when there are none (the pointer may be NULL)."""
    if shape[0] == 0 or not ptr:
        return np.zeros(shape, dtype=np.dtype(ct))
    src = np.ctypeslib.as_array(ctypes.cast(ptr, POINTER(ct)), shape=shape)
    out = _empty(shape, src.dtype)  # a scan copies every block: reuse pool memory, not fresh pages
    np.copyto(out, src)
    return out


def _wide_request(meta: dict[str, Any], columns: Iterable[str] | None) -> tuple[list[str], list[str], list[str]]:
    """Requested names (in output order) split into message columns and level columns of a wide book."""
    natural = list(meta["order"])
    if columns is None:
        req = natural
    else:
        req = list(columns)
        for nm in req:
            if nm not in natural:
                raise KeyError(f"no column named {nm!r}; available: {natural}")
        if len(set(req)) != len(req):
            raise ValueError("`columns` lists a name twice")
    levels = _wide_level_names(meta)
    return req, [nm for nm in req if nm not in levels], [nm for nm in req if nm in levels]


def _wide_level_names(meta: dict[str, Any]) -> set[str]:
    return {d[k] for d in meta["bids"] + meta["asks"] for k in ("px", "qt")}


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


def _read_replay(f: _File, b0: int, b1: int, threads: int, verify_crc: bool) -> dict[str, Any]:
    if f.ngroups != 2 or f.sc.key_mode != AURA_KEY_GROUP_PRICE:
        raise AuraError("replay=True needs an order-book file (written with aura.write_book)")
    ptr = c_void_p()
    _check(f.lib.aura_file_read_replay(f.ptr, b0, b1, int(threads), int(verify_crc), AURA_REPLAY_GROUP_COLUMNS,
                                       byref(ptr)), "read failed")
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


def _read_depth(f: _File, k: int, b0: int, b1: int, p_rows: int, t_lo: int | None, t_hi: int | None,
                as_float: bool, threads: int, verify_crc: bool) -> dict[str, np.ndarray]:
    if f.ngroups < 2 or f.sc.key_mode != AURA_KEY_GROUP_PRICE:
        raise AuraError(
            "depth= needs an order-book file (written with aura.write_book); this file is a plain table"
        )
    if not 1 <= k <= 64:
        raise ValueError(f"depth must be between 1 and 64, got {k}")
    px_column = next((i for i in range(f.ncolumns) if f.sc.columns[i].pred_op == AURA_OP_LADDER), None)
    ts_arr = _zeros(p_rows, np.int64)
    ts_nulls = _zeros(p_rows, np.uint8)
    dt = np.float64 if as_float else np.int64
    bid_px, bid_qty = _empty((p_rows, k), dt), _empty((p_rows, k), dt)
    ask_px, ask_qty = _empty((p_rows, k), dt), _empty((p_rows, k), dt)
    if p_rows > 0:
        _check(f.lib.aura_file_read_depth_ex(
            f.ptr, b0, b1, k, int(as_float), ts_arr.ctypes.data_as(POINTER(c_int64)),
            ts_nulls.ctypes.data_as(POINTER(c_uint8)),
            bid_px.ctypes.data_as(c_void_p), bid_qty.ctypes.data_as(c_void_p),
            ask_px.ctypes.data_as(c_void_p), ask_qty.ctypes.data_as(c_void_p),
            int(threads), int(verify_crc)), "read failed")
    _ = px_column
    books = {"bid_px": bid_px, "bid_qty": bid_qty, "ask_px": ask_px, "ask_qty": ask_qty}
    if f.ts_idx is None:
        return books  # no time column: one row per message, no time key
    # The core hands out the time column's stored integers: ticks of a decimal float column, the bits of
    # a raw float column. Bring them into the column's own domain before filtering and returning them.
    sl = f.sc.columns[f.ts_idx]
    tv: np.ndarray = ts_arr
    if sl.phys_kind == AURA_KIND_FLOAT64:
        tv = ts_arr.view(np.float64) if sl.scale == 255 else ts_arr / 10.0 ** int(sl.scale)
    if (t_lo is not None or t_hi is not None) and p_rows > 0:
        mask = _time_mask(f, ts_arr, ts_nulls, t_lo, t_hi)  # a null time is never in a range
        if mask is not None:
            ts_arr, tv, ts_nulls = ts_arr[mask], tv[mask], ts_nulls[mask]
            books = {k: v[mask] for k, v in books.items()}
    out_f64 = sl.phys_kind == AURA_KIND_FLOAT64 and (as_float or sl.scale == 255)
    ts_out = _finish_numpy(f, f.ts_idx, tv if out_f64 else ts_arr, ts_nulls, as_float)
    return {f.names[f.ts_idx]: ts_out, **books}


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
    if isinstance(threads, bool) or not isinstance(threads, (int, np.integer)) or threads < 0:
        raise ValueError(f"threads must be a whole number of threads (0 = automatic), got {threads!r}")
    cols = list(columns) if columns is not None else None
    wdict = dict(where) if where else None
    with _File(source, verify_crc) as f:  # fail now, not at the first next()
        wide, _, _, _, _ = _scan_request(f, cols)
        f.bound(start, "start")
        f.bound(end, "end")
        if wdict is not None:
            _compile_scan_where(f, wide, wdict, as_float)
    return _scan_blocks(source, cols, start, end, wdict, as_arrow, as_float, int(threads), verify_crc)


def _compile_scan_where(
    f: _File, wide: dict[str, Any] | None, where: dict[str, Any], as_float: bool
) -> tuple[
    list[tuple[int, Callable[[np.ndarray, np.ndarray | None], np.ndarray]]],
    list[tuple[str, Callable[[Any], np.ndarray]]],
    bool,
]:
    natural = list(wide["order"]) if wide is not None else [f.names[i] for i in f.column_order()]
    known = set(natural)
    wide_levels = _wide_level_names(wide) if wide is not None else set()
    name_to_idx = {nm: i for i, nm in enumerate(f.names)}
    axis0_where: list[tuple[int, Callable[[np.ndarray, np.ndarray | None], np.ndarray]]] = []
    wide_lvl_where: list[tuple[str, Callable[[Any], np.ndarray]]] = []
    impossible = False
    for w_nm, w_val in where.items():
        if w_nm not in known:
            raise KeyError(f"no column named {w_nm!r}; available: {natural}")
        if wide is not None and w_nm in wide_levels:
            u_fn, imp = _compile_where_unfolded(w_nm, w_val, *_unfolded_ticks(f, wide, w_nm, as_float))
            wide_lvl_where.append((w_nm, u_fn))
            impossible = impossible or imp
        else:
            w_idx = name_to_idx[w_nm]
            if f.sc.columns[w_idx].axis == 1:
                raise ValueError(f"where cannot filter level column {w_nm!r} in scan() of a two-level book")
            fn0, imp = _compile_where_column(f, w_idx, w_val)
            axis0_where.append((w_idx, fn0))
            impossible = impossible or imp
    return axis0_where, wide_lvl_where, impossible


def _scan_request(f: _File, columns: list[str] | None) -> tuple[dict[str, Any] | None, list[str], list[str], list[str], list[str]]:
    """(wide-book metadata or None, stored columns to decode, output names, message names, level names)."""
    natural = [f.names[i] for i in f.column_order()]
    wide = f.book if (f.book is not None and f.book.get("layout") == "wide" and f.ngroups == 2) else None
    if wide is not None:
        # a wide snapshot table stored as an order book: decode its level rows, yield the wide columns
        final_req, msg, lvl = _wide_request(wide, columns)
        levels = wide["bids"] + wide["asks"]
        req = msg + [wide[k] for k, tag in (("price", "px"), ("qty", "qt")) if any(d[tag] in lvl for d in levels)]
        return wide, req, final_req, msg, lvl
    req = list(columns) if columns is not None else natural
    for nm in req:
        if nm not in natural:
            raise KeyError(f"no column named {nm!r}; available: {natural}")
    if len(set(req)) != len(req):
        raise ValueError("`columns` lists a name twice")
    return None, req, req, [], []


def _extract_block_column(f: _File, bc: Any, i: int, pr: int, cr: int) -> tuple[np.ndarray, np.ndarray | None]:
    sl = f.sc.columns[i]
    nr = pr if sl.axis == 0 else cr
    kind = int(sl.phys_kind)
    ptr = bc.cols[i]
    if kind in (AURA_KIND_INT64, AURA_KIND_FLOAT64):
        arr = _c_view(ptr, ctypes.c_double if bc.col_is_f64[i] else ctypes.c_int64, (nr,))
        if bc.hi[i]:  # low and high words of a column with values beyond int64
            arr = np.stack([arr, _c_view(bc.hi[i], ctypes.c_int64, (nr,))], axis=1)
    elif kind == AURA_KIND_BOOL:
        arr = _c_view(ptr, c_uint8, (nr,)).astype(np.bool_)
    elif kind == AURA_KIND_BYTES16 and sl.text_form:  # UUID text: 16 bytes and the exception word per row
        arr = np.concatenate([_c_view(ptr, ctypes.c_int64, (nr, 2)), _c_view(bc.hi[i], ctypes.c_int64, (nr, 1))],
                             axis=1)
    elif kind == AURA_KIND_BYTES16:
        arr = _c_view(ptr, c_uint8, (nr, 16))
    else:
        arr = _c_view(ptr, ctypes.c_int32, (nr,))
    nb = None
    if sl.column_flags & AURA_COL_NULLABLE and bc.nulls[i]:
        nb = _c_view(bc.nulls[i], c_uint8, (nr,))
    return arr, nb


def _scan_blocks(source: Any, columns: list[str] | None, start: Any, end: Any, where: dict[str, Any] | None,
                 as_arrow: bool, as_float: bool, threads: int, verify_crc: bool) -> Iterator[Any]:
    f = _File(source, verify_crc)
    f.threads = threads
    try:
        wide, req, final_req, msg, lvl = _scan_request(f, columns)
        axis0_where: list[tuple[int, Callable[[np.ndarray, np.ndarray | None], np.ndarray]]] = []
        wide_lvl_where: list[tuple[str, Callable[[Any], np.ndarray]]] = []
        if where is not None:
            axis0_where, wide_lvl_where, impossible = _compile_scan_where(f, wide, where, as_float)
            if impossible:
                return
        wide_unfold_cols = list(dict.fromkeys(lvl + [nm for nm, _ in wide_lvl_where]))
        if wide is not None and wide_unfold_cols and len(wide_unfold_cols) != len(lvl):
            levels = wide["bids"] + wide["asks"]
            req = msg + [wide[k] for k, tag in (("price", "px"), ("qty", "qt"))
                         if any(d[tag] in wide_unfold_cols for d in levels)]

        t_lo, t_hi, b0_val, b1_val, _, _ = f.select_time(start, end)
        if b0_val >= b1_val:
            return
        filtering = t_lo is not None or t_hi is not None
        name_to_idx = {nm: i for i, nm in enumerate(f.names)}
        want = [name_to_idx[nm] for nm in req]
        where_columns = {idx for idx, _ in axis0_where}
        decode = sorted(set(want) | where_columns | ({f.ts_idx} if filtering else set()))  # type: ignore[arg-type]
        phase1_columns = sorted(where_columns | ({f.ts_idx} if (filtering and axis0_where) else set()))
        other_columns = sorted(set(decode) - set(phase1_columns))

        fmask = AuraMaskC.of(i for i in decode if _column_out_f64(f, i, as_float))
        wmask = AuraMaskC.of(decode)
        wmask_p1 = AuraMaskC.of(phase1_columns) if phase1_columns else None
        wmask_p2 = AuraMaskC.of(other_columns) if other_columns else None
        use_ring_scanner = not phase1_columns
        sc_ptr = c_void_p()
        bbuf = None
        if use_ring_scanner:
            _check(f.lib.aura_scanner_open(
                byref(sc_ptr), f.ptr, b0_val, b1_val, byref(wmask), byref(fmask), int(threads), int(verify_crc)
            ), "scan failed")
        else:
            bbuf = f.lib.aura_block_buf_create(byref(f.sc), byref(fmask))
            if not bbuf:
                raise MemoryError("could not allocate a scan buffer")
        consecutive_hits = 0
        out_bbuf = POINTER(AuraBlockBufC)()
        out_bidx = c_int64()
        try:
            for b in range(b0_val, b1_val):
                raw: dict[int, tuple[np.ndarray, np.ndarray | None]] = {}
                pm: np.ndarray | None = None
                use_two_phase = bool(phase1_columns and (other_columns or f.ngroups > 0) and consecutive_hits < 2)

                if use_two_phase:
                    assert wmask_p1 is not None and bbuf is not None
                    _check(f.lib.aura_file_scan_block(f.ptr, b, byref(wmask_p1), bbuf, int(verify_crc)), "scan failed")
                    bc = bbuf.contents
                    pr, cr = int(bc.parent_rows), int(bc.child_rows)
                    for i in phase1_columns:
                        raw[i] = _extract_block_column(f, bc, i, pr, cr)
                    pm = np.ones(pr, dtype=np.bool_)
                    if filtering:
                        tm = _time_mask(f, raw[f.ts_idx][0], raw[f.ts_idx][1], t_lo, t_hi)  # type: ignore[index]
                        if tm is not None:
                            pm &= tm
                    for w_idx, w_fn in axis0_where:
                        pm &= w_fn(raw[w_idx][0], raw[w_idx][1])
                    if not pm.any():
                        consecutive_hits = 0
                        continue
                    consecutive_hits += 1
                    if other_columns or f.ngroups > 0:
                        m2 = wmask_p2 if wmask_p2 is not None else AuraMaskC()
                        _check(f.lib.aura_file_scan_block(f.ptr, b, byref(m2), bbuf, 0), "scan failed")
                        bc = bbuf.contents
                        for i in other_columns:
                            raw[i] = _extract_block_column(f, bc, i, pr, cr)
                    counts = [_c_view(bc.group_counts[g], c_int64, (pr,)) for g in range(f.ngroups)]
                    if pm.all():
                        pm = None
                else:
                    if use_ring_scanner:
                        s_rc = int(f.lib.aura_scanner_next(sc_ptr, byref(out_bbuf), byref(out_bidx)))
                        if s_rc < 0:
                            _check(s_rc, "scan failed")
                        if s_rc == 0:
                            break
                        bc = out_bbuf.contents
                    else:
                        assert bbuf is not None
                        _check(f.lib.aura_file_scan_block(f.ptr, b, byref(wmask), bbuf, int(verify_crc)), "scan failed")
                        bc = bbuf.contents
                    pr, cr = int(bc.parent_rows), int(bc.child_rows)
                    for i in decode:
                        raw[i] = _extract_block_column(f, bc, i, pr, cr)
                    counts = [_c_view(bc.group_counts[g], c_int64, (pr,)) for g in range(f.ngroups)]
                    if filtering or axis0_where:
                        pm_cur: np.ndarray | None = None
                        if filtering:
                            pm_cur = _time_mask(f, raw[f.ts_idx][0], raw[f.ts_idx][1], t_lo, t_hi)  # type: ignore[index]
                        for w_idx, w_fn in axis0_where:
                            wm = w_fn(raw[w_idx][0], raw[w_idx][1])
                            pm_cur = wm if pm_cur is None else (pm_cur & wm)
                        if pm_cur is not None:
                            if not pm_cur.any():
                                consecutive_hits = 0
                                continue
                            consecutive_hits += 1
                            if not pm_cur.all():
                                pm = pm_cur

                if pm is not None:
                    cm = np.repeat(pm, sum(counts)) if f.ngroups > 0 else None
                    for i in want:
                        arr, nb = raw[i]
                        m = pm if f.sc.columns[i].axis == 0 else cm
                        raw[i] = (arr[m], nb[m] if nb is not None else None)
                    counts = [ga[pm] for ga in counts]

                out: dict[str, Any] = {}
                msg_set = set(msg) if wide is not None else set()
                if wide is not None and wide_lvl_where:
                    lvl_np: dict[str, Any] = {}
                    for nm, i in zip(req, want):
                        if nm not in msg_set:
                            arr, nb = raw[i]
                            lvl_np[nm] = np.asarray(_finish_numpy(f, i, arr, nb, as_float))
                    unfolded = _unfold_wide(
                        wide, wide_unfold_cols, lvl_np.get(wide["price"]), lvl_np.get(wide["qty"]),
                        counts[0], counts[1], False,
                    )
                    w_mask = np.ones(len(counts[0]), dtype=np.bool_)
                    for w_nm, u_fn in wide_lvl_where:
                        w_mask &= u_fn(unfolded[w_nm])
                    if not w_mask.any():
                        continue
                    parts = {}
                    for nm in msg:
                        i = name_to_idx[nm]
                        arr, nb = raw[i]
                        if not w_mask.all():
                            arr = arr[w_mask]
                            nb = nb[w_mask] if nb is not None else None
                        parts[nm] = _finish_arrow(f, i, arr, nb) if as_arrow else _finish_numpy(f, i, arr, nb, as_float)
                    for nm in lvl:
                        v_col = unfolded[nm][w_mask] if not w_mask.all() else unfolded[nm]
                        if as_arrow:
                            is_m = isinstance(v_col, np.ma.MaskedArray)
                            vd = np.ascontiguousarray(v_col.data if is_m else v_col)
                            vm = np.asarray(np.ma.getmaskarray(v_col), dtype=np.bool_) if is_m else None
                            parts[nm] = pa.Array.from_buffers(
                                pa.from_numpy_dtype(vd.dtype), len(vd), [_validity(vm), pa.py_buffer(vd)]
                            )
                        else:
                            parts[nm] = v_col
                    final = {nm: parts[nm] for nm in final_req}
                    yield pa.RecordBatch.from_arrays(list(final.values()), names=list(final.keys())) if as_arrow else final
                    continue

                for nm, i in zip(req, want):
                    arr, nb = raw[i]
                    if wide is not None and nm not in msg_set:
                        out[nm] = np.asarray(_finish_numpy(f, i, arr, nb, as_float))
                    else:
                        out[nm] = _finish_arrow(f, i, arr, nb) if as_arrow else _finish_numpy(f, i, arr, nb, as_float)
                if wide is not None:
                    parts = {nm: out[nm] for nm in msg}
                    if lvl:
                        parts.update(_unfold_wide(wide, lvl, out.get(wide["price"]), out.get(wide["qty"]),
                                                  counts[0], counts[1], as_arrow))
                    final = {nm: parts[nm] for nm in final_req}
                    yield pa.RecordBatch.from_arrays(list(final.values()), names=list(final.keys())) if as_arrow else final
                    continue
                for g in range(f.ngroups):
                    gn = f.sc.group_names[g].value.decode("utf-8", errors="replace")
                    out[f"_{gn}_count"] = pa.array(counts[g]) if as_arrow else counts[g]
                if as_arrow and f.ngroups == 0:
                    yield pa.RecordBatch.from_arrays(list(out.values()), names=list(out.keys()))
                else:
                    yield out
        finally:
            if sc_ptr:
                f.lib.aura_scanner_close(sc_ptr)
            if bbuf is not None:
                f.lib.aura_block_buf_destroy(bbuf)
    finally:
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


def info(source: str | os.PathLike[str] | bytes | bytearray | memoryview) -> dict[str, Any]:
    """Describe a file without decoding it.

    Returns ``rows``, ``columns`` (name, original ``type``, physical ``storage``, ``decimals``,
    ``nullable``, chosen ``predictor``, what it ``refers_to`` and its ``compressed_bytes``), ``blocks``,
    ``block_size``, the time column and its ``time_range``, user ``metadata`` and, for order books,
    ``levels``. ``file_bytes`` is the whole file; ``overhead_bytes`` is the part that belongs to no
    column (header, block directory, row counts, order-book seeds).

    For a file written with ``write_book`` or a wide snapshot table stored as a book, ``columns`` lists
    the table that ``read`` returns; columns rebuilt from the book (the side, the per-level columns) name
    the stored column they come from in ``stored_as`` and have ``compressed_bytes`` None.
    ``stored_columns`` lists what is stored, with sizes that add up to ``file_bytes - overhead_bytes``.
    """
    with _File(source, True) as f:
        lib = f.lib
        cols = []
        sizes = (c_int64 * (f.ncolumns + 1))()
        _check(lib.aura_file_column_bytes(f.ptr, sizes), "info")
        for i in f.column_order():
            sl = f.sc.columns[i]
            refs = [f.names[r] for r in (sl.ref_a, sl.ref_b) if r != 0xFF and r < f.ncolumns]
            cols.append({
                "name": f.names[i],
                "type": f.logical(i),
                "storage": _KIND_NAMES.get(int(sl.phys_kind), str(sl.phys_kind)),
                "decimals": None if sl.scale == 255 or sl.phys_kind not in (AURA_KIND_INT64, AURA_KIND_FLOAT64)
                or (sl.phys_kind == AURA_KIND_INT64 and sl.scale == 0) else int(sl.scale),
                "nullable": bool(sl.column_flags & AURA_COL_NULLABLE),
                "exceptions": bool(sl.column_flags & AURA_COL_EXCEPTIONS),
                "level": "message" if sl.axis == 0 else "level",
                "predictor": _OP_NAMES.get(int(sl.pred_op), str(sl.pred_op)),
                "refers_to": refs,
                "context": _CTX_NAMES.get(int(sl.ctx_mode), str(sl.ctx_mode)),
                "compressed_bytes": int(sizes[i]),
            })
        nblocks = int(lib.aura_file_num_blocks(f.ptr))
        parent_rows = int(lib.aura_file_parent_rows(f.ptr))
        child_rows = int(lib.aura_file_child_rows(f.ptr))
        time_range = f.time_range() if f.ts_idx is not None else None
        flat_book = f.book is not None and f.book.get("layout") == "flat"
        stored = cols
        if f.book is not None and f.book.get("layout") in ("flat", "wide") and f.ngroups == 2:
            cols = _table_columns_info(f, f.book, cols)
        out = {
            "rows": child_rows if flat_book else parent_rows,
            "columns": cols,
            "blocks": nblocks,
            "block_size": int(f.sc.block_target),
            "time_column": f.names[f.ts_idx] if f.ts_idx is not None else None,
            "time_range": time_range,
            "metadata": {k: v for k, v in f.meta.items() if not k.startswith("aura:")},
            "order_book": f.ngroups > 0,
            "file_bytes": int(f.nbytes),
        }
        out["overhead_bytes"] = out["file_bytes"] - sum(int(sizes[i]) for i in range(f.ncolumns))
        if f.ngroups > 0:
            out["messages"] = parent_rows
            out["levels"] = child_rows
            out["book_layout"] = (f.book or {}).get("layout", "nested")
            out["stored_columns"] = stored
        # Names kept for older callers
        out["parent_rows"], out["child_rows"], out["num_blocks"] = parent_rows, child_rows, nblocks
        return out
