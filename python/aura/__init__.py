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
import mmap as _mmap
import os
import sys
import uuid as _uuid
from ctypes import POINTER, byref, c_char_p, c_int64, c_uint8, c_uint32, c_void_p
from typing import Any, Iterable, Iterator, Mapping, Sequence

import numpy as np

from . import _types as T
from ._core import (
    AURA_ATTACH_AUTO,
    AURA_ATTACH_RANS,
    AURA_ATTACH_RAW,
    AURA_DEFAULT_BLOCK,
    AURA_KIND_BOOL,
    AURA_KIND_BYTES16,
    AURA_KIND_FLOAT64,
    AURA_KIND_INT64,
    AURA_KIND_STR,
    AURA_KEY_GROUP_PRICE,
    AURA_MISSING_NULL,
    AURA_NOTES_BYTES,
    AURA_REL_KEY,
    AURA_REL_PLAIN,
    AURA_REL_PREDICT,
    AURA_REL_ROLE,
    AURA_REL_SCALE,
    AURA_REL_TIME,
    AURA_REPLAY_GROUP_COLUMNS,
    AURA_PROFILE_DEFAULT,
    AURA_PROFILE_FAST,
    AURA_PROFILE_SMALL,
    AURA_COL_KEY_STATS,
    AURA_COL_NULLABLE,
    AURA_COL_EXCEPTIONS,
    AURA_OUT_BOOL_BYTES,
    AURA_OUT_DEC_F64,
    AURA_OUT_NULL_BYTES,
    AURA_OUT_TEXT_DICT,
    AURA_OUT_TEXT_DICT_HELD,
    AURA_OUT_TICKS,
    AURA_V_BOOL,
    AURA_V_BYTES,
    AURA_V_DATE,
    AURA_V_DECIMAL,
    AURA_V_FLOAT,
    AURA_V_NULL,
    AURA_V_INT,
    AURA_V_TEXT,
    AURA_V_TIME,
    AURA_V_UINT,
    AURA_VIEW_DEPTH,
    AURA_VIEW_LEVELS,
    AURA_VIEW_TABLE,
    AURA_W_BOOK,
    AURA_W_FOLD_SNAPSHOTS,
    AURA_W_DISCOVER,
    AURA_W_NO_DISCOVER,
    AURA_W_NO_TIME,
    AURA_W_ONE_BATCH,
    BOOK_NO_SNAPSHOT,
    BOOK_NO_TIME,
    EVIDENCE_NAME,
    EVIDENCE_STATED,
    EVIDENCE_VALUES,
    LAYOUT_FLAT,
    LAYOUT_WIDE,
    ROLE_CLEAR,
    ROLE_FOUND,
    ROLE_HIDDEN,
    ROLE_MASK,
    ROLE_GAP,
    ROLE_UNKNOWN,
    ROLE_TIME,
    AuraBookSuggestionC,
    ROLE_LEVEL,
    ROLE_LEVEL_VALUE,
    ROLE_MESSAGE,
    ROLE_PRICE,
    ROLE_QTY,
    ROLE_SIDE,
    ROLE_SNAPSHOT,
    AuraArrayInC,
    AuraAttachmentInfoC,
    AuraFileInfoC,
    ALLOC_FN,
    FREE_FN,
    AuraAllocatorC,
    AuraOhlcvC,
    AuraOhlcvOptionsC,
    AuraReadOptionsC,
    AuraValueC,
    AuraPredicateC,
    AuraColumnSpecC,
    AuraMetaC,
    AuraRelationC,
    AuraTopsC,
    AuraWriteOptionsC,
    load_lib,
)
from ._types import AuraTypeError, Column

__version__ = "1.0.0"

__all__ = [
    "AuraError",
    "AuraTypeError",
    "BookWriter",
    "ReplayBook",
    "Writer",
    "attachments",
    "canonical_content_hash",
    "content_hash",
    "append",
    "edit_notes",
    "info",
    "join",
    "ohlcv",
    "plan",
    "port",
    "read",
    "read_attachment",
    "read_pandas",
    "read_polars",
    "repair",
    "read_table",
    "revert",
    "scan",
    "scan_polars",
    "write",
    "write_book",
    "write_book_grouped",
    "suggest",
    "suggest_book",
    "write_bytes",
]

pa = T.pa
pc = T.pc

_PROFILES = {"fast": AURA_PROFILE_FAST, "default": AURA_PROFILE_DEFAULT, "small": AURA_PROFILE_SMALL}
_ATTACH_CODECS = {"raw": AURA_ATTACH_RAW, "rans": AURA_ATTACH_RANS, "auto": AURA_ATTACH_AUTO}
_ATTACH_CODEC_NAMES = {AURA_ATTACH_RAW: "raw", AURA_ATTACH_RANS: "rans"}

class AuraError(RuntimeError):
    """A file is corrupt or not an Aura file, a schema is invalid, or an I/O call failed."""


AURA_VERSION = 11  # Format 1.0 (wire version 11; AURA_VERSION in csrc/aura.h)
AURA_VERSION_MAX = 14  # Format 1.3: a file that uses Format 1.1 to 1.3 features (AURA_VERSION_MAX in csrc/aura.h)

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
        return _os_error(msg)
    if rc == -2:
        return MemoryError(msg)
    if rc in (-1, -7):
        return ValueError(msg)
    if rc in _ERR_CLASS:
        return AuraTypeError(msg)
    return AuraError(msg)


def _os_error(msg: str) -> OSError:
    """The OSError subclass the core's I/O error text names."""
    cls = FileNotFoundError if ("no such file" in msg or "does not exist" in msg) else \
        IsADirectoryError if "is a directory" in msg else OSError
    return cls(msg)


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
    if t == T.T_NULL:  # an all-null batch column: the core fills it in the file column's type
        return a
    v = col.values
    if t in (T.T_STRING, T.T_BINARY) and isinstance(v, T.Text):  # an Arrow array's own offsets and bytes
        keep += [v.offs, v.data]
        a.offsets = v.offs.ctypes.data
        a.values = v.data.ctypes.data if v.data.size else None
        if v.offs.dtype == np.int64:
            a.flags |= 0x04  # AURA_IN_OFFSETS64
        return a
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


def _land(lib: Any, ptr: Any, in_memory: bool) -> bytes | None:
    """After aura_writer_finish (which renamed a file into place): the bytes of an in-memory file."""
    out = None
    if in_memory:
        length = c_int64()
        p = lib.aura_writer_buf_data(ptr, byref(length))
        out = ctypes.string_at(p, length.value)
    lib.aura_writer_close(ptr)
    return out


def _take_text(lib: Any, p: c_void_p) -> str:
    """A NUL-terminated text the core allocated: copy it and give the memory back."""
    try:
        return ctypes.string_at(p).decode("utf-8", errors="replace")
    finally:
        lib.aura_free(p)


def _plan_bytes(lib: Any, plan: Any) -> bytes:
    """``plan=``: a plan text (what :func:`plan` and :func:`suggest` return), parsed by the core."""
    if not isinstance(plan, str):
        raise TypeError("plan is the text of a saved plan (aura.plan(file) or aura.suggest(table))")
    p, n = c_void_p(), c_int64()
    rc = lib.aura_plan_parse(plan.encode("utf-8"), byref(p), byref(n))
    if rc != 0:
        raise _core_error(rc)
    try:
        return ctypes.string_at(p, n.value)
    finally:
        lib.aura_free(p)


def _relations(lib: Any, relations: Mapping[str, Any]) -> list[tuple[int, int, str | None, Any, Any, Any]]:
    """``relations=``: ``{column: "plain" | "time" | ("scale", decimals) | predictor | (predictor, ref[, ref])}``,
    or a list of those for one column; the predictor names are the core's (aura_code_name)."""
    out: list[tuple[int, int, str | None, Any, Any, Any]] = []
    preds = {lib.aura_code_name(2, k).decode(): k for k in range(64)}
    each = [(col, one) for col, how in relations.items() for one in (how if isinstance(how, list) else [how])]
    for col, how in each:
        parts = (how,) if isinstance(how, str) else tuple(how)
        head = parts[0] if parts else None
        if head == "plain" and len(parts) == 1:
            out.append((AURA_REL_PLAIN, 0, col, None, None, None))
        elif head == "key" and len(parts) == 1:
            out.append((AURA_REL_KEY, 0, col, None, None, None))
        elif head == "time" and len(parts) == 1:
            out.append((AURA_REL_TIME, 0, col, None, None, None))
        elif head == "scale" and len(parts) == 2 and isinstance(parts[1], int) and 0 <= parts[1] <= 18:
            out.append((AURA_REL_SCALE, parts[1], col, None, None, None))
        elif head in preds and head not in ("?", "auto") and len(parts) <= 3 and all(
                isinstance(x, str) for x in parts):
            out.append((AURA_REL_PREDICT, preds[head], col, None, *(list(parts[1:]) + [None, None])[:2]))
        else:
            names = ", ".join(sorted(k for k in preds if k not in ("?", "auto")))
            raise ValueError(
                f"relations[{col!r}] = {how!r}: expected \"plain\", \"key\", \"time\", (\"scale\", decimals) or a predictor "
                f"with the columns it reads, like (\"diff\", \"other_column\"); the predictors are {names}")
    return out


def _key_columns(key: str | Sequence[str] | None) -> list[str]:
    if key is None:
        return []
    if isinstance(key, str):
        return [key]
    if isinstance(key, (bytes, bytearray)):
        raise TypeError(f"key must be a column name or sequence of column names, got {type(key).__name__}")
    cols = list(key)
    for c in cols:
        if not isinstance(c, str):
            raise TypeError(f"key column names must be strings, got {type(c).__name__}")
    return cols


class Writer:
    """Streaming writer: append batches, then finish.

    ::

        with aura.Writer("ticks.aura") as w:
            for batch in source:          # dict of arrays, Arrow table/batch, pandas or polars frame
                w.write(batch)

    The file's column names and types come from the first batch; later batches must have the same columns
    and types, and may add new strings and nulls freely. How each column is stored is decided by the core
    from the first ``block_size`` rows, however they were split into batches; a later value that does not
    fit that choice is stored exactly as well (it only costs space). The core writes a hidden temporary file
    beside the target and :meth:`finish` syncs it and renames it into place, so the target name holds the old
    file or the complete new one, never a part, even after a crash; :meth:`close` removes the temporary file.
    Pass ``path=None`` to build the file in memory; ``finish()`` then returns bytes. A table whose columns lay
    out a wide snapshot table (see :func:`write`) is stored as plain columns; ``fold=True`` holds it until
    :meth:`finish` and stores it as an order book.
    """

    def __init__(
        self,
        path: str | os.PathLike[str] | None,
        *,
        metadata: Mapping[str, bytes | str] | None = None,
        attachments: Mapping[str, bytes | bytearray | memoryview | str | tuple[bytes | bytearray | memoryview | str, str]] | None = None,
        ts: str | None | bool = None,
        key: str | Sequence[str] | None = None,
        block_size: int = AURA_DEFAULT_BLOCK,
        profile: str = "default",
        fold: bool = False,
        description: str | None = None,
        plan: str | None = None,
        relations: Mapping[str, Any] | None = None,
        discover: bool | None = None,
        _roles: Sequence[tuple[int, str | None, Any]] | None = None,
        _one_batch: bool = False,
    ) -> None:
        self._lib = load_lib()
        self.report: dict[str, Any] | None = None
        self._path = None if path is None else os.fspath(path)
        items: list[tuple[bytes, bytes]] = []
        for k, v in (metadata or {}).items():
            if not isinstance(v, (str, bytes, bytearray, memoryview)):
                raise TypeError(
                    f"metadata value for {k!r} is a {type(v).__name__}; values are str or bytes "
                    f"(for example str({v!r}) or json.dumps(...))"
                )
            if not isinstance(k, str):
                raise ValueError(f"invalid metadata key {k!r}: keys are non-empty strings not starting with 'aura:'")
            items.append((k.encode("utf-8"), v.encode("utf-8") if isinstance(v, str) else bytes(v)))
        self._ptr = c_void_p()
        self._closed = self._finished = self._started = False
        self.rows = 0
        opt = AuraWriteOptionsC()
        opt.block_rows = _check_block_size(block_size)
        opt.profile = _profile_code(profile)
        meta = (AuraMetaC * max(len(items), 1))()
        keep: list[Any] = [meta]
        for i, (k, v) in enumerate(items):
            b = ctypes.create_string_buffer(v, len(v))
            keep.append(b)
            meta[i].key, meta[i].value, meta[i].value_len = k, ctypes.cast(b, c_void_p), len(v)
        opt.meta, opt.nmeta = meta, len(items)
        rels: list[tuple[int, int, str | None, Any, Any, Any]] = []
        if ts is False:
            opt.flags |= AURA_W_NO_TIME
        elif isinstance(ts, str):
            rels.append((AURA_REL_TIME, 0, ts, None, None, None))
        for kcol in _key_columns(key):
            rels.append((AURA_REL_KEY, 0, kcol, None, None, None))
        if fold:
            opt.flags |= AURA_W_FOLD_SNAPSHOTS
        if discover is not None:  # None: the core's default (AURA_W_DEFAULT_FLAGS in aura.h, discovery on)
            opt.flags |= AURA_W_DISCOVER if discover else AURA_W_NO_DISCOVER
        if description is not None:
            opt.description = description.encode("utf-8")
        if plan is not None:
            pb = _plan_bytes(self._lib, plan)
            buf = ctypes.create_string_buffer(pb, len(pb))
            keep.append(buf)
            opt.plan, opt.plan_len = ctypes.cast(buf, c_void_p), len(pb)
        if _roles is not None:  # write_book: a book, with the roles the caller stated
            opt.flags |= AURA_W_BOOK
            rels += [(AURA_REL_ROLE, code, col, vals, None, None) for code, col, vals in _roles]
        elif _one_batch and not fold:
            opt.flags |= AURA_W_ONE_BATCH
        if relations:
            rels += _relations(self._lib, relations)
        rel = (AuraRelationC * max(len(rels), 1))()
        for q, (kind, code, col, vals, ra, rb) in zip(rel, rels):
            q.kind, q.code, q.column = kind, code, None if col is None else col.encode("utf-8")
            q.ref_a = None if ra is None else ra.encode("utf-8")
            q.ref_b = None if rb is None else rb.encode("utf-8")
            if vals is not None:
                arr = (AuraValueC * 2)(*[_where_value("side_values", x, keep) for x in vals])
                keep.append(arr)
                q.values, q.nvalues = arr, 2
        opt.relations, opt.nrelations = rel, len(rels)
        # the columns come from the first batch; a file on a path is created now (hidden, beside the target)
        rc = self._lib.aura_writer_open(byref(self._ptr), None if self._path is None else os.fsencode(self._path),
                                        None, 0, byref(opt))
        if rc != 0:
            raise _core_error(rc)
        if attachments:
            try:
                for aname, aval in attachments.items():
                    if isinstance(aval, tuple) and len(aval) == 2:
                        self.add_attachment(aname, aval[0], codec=aval[1])
                    else:
                        self.add_attachment(aname, aval)
            except BaseException:
                self.close()
                raise

    def add_attachment(self, name: str, data: bytes | bytearray | memoryview | str, *, codec: str = "auto") -> None:
        """Attach a named optional payload (skipped by normal readers) before :meth:`finish`."""
        if self._closed or self._finished:
            raise AuraError("this Writer is already finished or closed")
        if not isinstance(name, str) or not name:
            raise ValueError("attachment name must be a non-empty string")
        code = _ATTACH_CODECS.get(codec)
        if code is None:
            raise ValueError(f"unknown attachment codec {codec!r}; expected 'auto', 'raw' or 'rans'")
        raw = data.encode("utf-8") if isinstance(data, str) else bytes(data)
        buf = np.frombuffer(raw, dtype=np.uint8)
        ptr = buf.ctypes.data_as(POINTER(c_uint8)) if buf.size else None
        rc = self._lib.aura_writer_add_attachment(self._ptr, name.encode("utf-8"), code, ptr, buf.size)
        if rc != 0:
            raise _core_error(rc)

    def _write_normalized(self, cols: list[T.Column], not_null: set[str]) -> None:
        rows = len(cols[0]) if cols else 0
        for c in cols:
            if len(c) != rows:
                raise AuraTypeError(
                    f"columns have different lengths: {cols[0].name!r} has {rows} rows, {c.name!r} has {len(c)}")
        n = len(cols)
        specs, arr = (AuraColumnSpecC * max(n, 1))(), (AuraArrayInC * max(n, 1))()
        keep: list[Any] = []
        for i, c in enumerate(cols):
            name = c.name.encode("utf-8")
            keep.append(name)
            specs[i].name, specs[i].type = name, T.spec(c.logical, c.outer)
            specs[i].type.not_null = c.name in not_null
            arr[i] = _array_in(c, specs[i].type, keep)
        rc = self._lib.aura_writer_write_named(self._ptr, specs, arr, n, rows)
        if rc != 0:
            raise _core_error(rc)
        self._started = True
        self.rows += rows

    def write(self, data: Any) -> None:
        """Append one batch: any table-like object (see :func:`aura.write`)."""
        if self._closed or self._finished:
            raise AuraError("this Writer is already finished or closed")
        arrow = T.arrow_batch_info(data)
        if arrow is not None:
            names, types, not_null, rows, chunks = arrow
            n = len(names)
            specs = (AuraColumnSpecC * max(n, 1))()
            keep: list[bytes] = []
            for i, (nm, lg) in enumerate(zip(names, types)):
                b = nm.encode("utf-8")
                keep.append(b)
                specs[i].name, specs[i].type = b, lg
                specs[i].type.not_null = nm in not_null
            rc = self._lib.aura_writer_check_batch(self._ptr, specs, n, rows)
            if rc != 0:
                raise _core_error(rc)
            if chunks is not None:
                for batch in chunks:
                    self._write_normalized([T.normalize(n, c) for n, c in T.table_columns(batch).items()], not_null)
                return
        cols = [T.normalize(n, c) for n, c in T.table_columns(data).items()]
        self._write_normalized(cols, T.not_null_names(data))

    def finish(self) -> bytes | None:
        """Write the footer and close. Returns the file bytes for an in-memory writer, else None."""
        if self._finished:
            return None
        if self._closed:
            raise AuraError("this Writer was closed without finishing")
        rc = self._lib.aura_writer_finish(self._ptr)
        if rc != 0 and not self._started:
            self.close()
            raise AuraError(load_lib().aura_last_error().decode("utf-8", errors="replace"))
        if rc != 0:
            err = _core_error(rc, "cannot finish file")
            self.close()
            raise err
        p = c_void_p()
        if self._lib.aura_writer_suggest(self._ptr, byref(p)) == 0:  # what the core chose, with what it priced
            text = _take_text(self._lib, p)
            self.report = {"plan": "".join(ln + "\n" for ln in text.splitlines() if not ln.startswith("#")),
                           "text": text}
        return self._done()

    def _done(self) -> bytes | None:
        out = _land(self._lib, self._ptr, self._path is None)
        self._ptr = c_void_p()
        self._closed = self._finished = True
        return out

    def close(self) -> None:
        """Abandon the file without finishing it (the target path is left untouched)."""
        if self._closed:
            return
        self._closed = True
        if self._ptr:
            self._lib.aura_writer_close(self._ptr)  # the core removes its temporary file
        self._ptr = c_void_p()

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


def write_book(
    path: str | os.PathLike[str] | None,
    data: Any,
    *,
    ts: str | None | bool = None,
    side: str | None = None,
    price: str | None = None,
    qty: str | None = None,
    snapshot: str | None | bool = None,
    side_values: tuple[Any, Any] | None = None,
    message_columns: Sequence[str] = (),
    level_columns: Sequence[str] = (),
    gap: str | None = None,
    key: str | Sequence[str] | None = None,
    metadata: Mapping[str, bytes | str] | None = None,
    attachments: Mapping[str, bytes | bytearray | memoryview | str | tuple[bytes | bytearray | memoryview | str, str]] | None = None,
    block_size: int = AURA_DEFAULT_BLOCK,
    profile: str = "default",
    description: str | None = None,
    relations: Mapping[str, Any] | None = None,
    plan: str | bytes | None = None,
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

    Roles you state (``ts``, ``side``, ``price``, ``qty``, ``snapshot``) are what guarantees the depth and
    replay views; roles you do not state are found from the data and listed by ``aura.info`` as "found".
    A role the values and names do not decide is an error that says what to state (``aura.suggest_book``
    shows the roles without writing); ``ts=False`` and ``snapshot=False`` state that there is none. The side column may hold
    ``"bid"``/``"ask"`` (or buy/sell, b/a), ``0``/``1`` (0 = bid), or a boolean whose name says which side
    is True (``is_bid``, ``is_ask``); for anything else pass ``side_values=(bid_value, ask_value)``.
    Rows are grouped into messages: a message is a run of rows with the same time (and the same values
    in ``message_columns``) in which bids come before asks; a row that goes from ask back to bid starts a
    new message. ``depth=`` gives the book after every message. Rows with ``is_snapshot`` true replace
    the book: the first message of a run of snapshot messages with the same time clears it, and the
    rest of the run adds to it, so a snapshot may list its levels in any side order. A null
    ``is_snapshot`` is not a snapshot. ``message_columns`` lists extra columns that are constant within a
    message (e.g. a sequence number) to store once per message; ``level_columns`` lists columns stored per
    level row (an order count, a second quantity) even when they happen to be constant within a message.

    **Messages without levels and gaps.** A row whose ``price``, ``side`` and ``qty`` are null (and its level
    columns too) is a message without levels: an update that changes nothing, or, flagged as a snapshot, an empty
    snapshot that empties the book; it reads back as that row. ``gap`` names a boolean column that is true on the
    first message after the recorder was down: the book is cleared there, nothing of the old book is carried, and
    until the next snapshot the book is unknown, so ``depth=`` gives no levels for those messages and a
    ``book_unknown`` flag per message, and ``read(path, replay=True)["unknown"]`` marks them. A file with such
    messages or a gap column is Aura Format 1.1 (version byte 12), which Aura 1.0 cannot read.

    **Memory.** When every column has a role (``ts``, ``side``, ``price``, ``qty``, ``snapshot`` and every
    other column in ``message_columns`` or ``level_columns``; ``ts=False`` and ``snapshot=False`` count),
    or when a saved ``plan`` of a flat book is given,
    nothing is found from the whole table: the book is written as its rows arrive, holding only its first
    rows (to plan how each column is stored) and then one message. Use :class:`BookWriter` to hand it the
    rows batch by batch. A float price or quantity is then stored at the decimals of its first rows; a later
    value with more decimals is an error unless its scale is stated
    (``relations={"price": ("scale", 8)}``) or given by ``plan``. Otherwise the whole table is held until the end, up to
    2**30 values (rows times columns), and a larger table is an error that says which roles to state.

    Prices and quantities must be integers or exact decimals that fit int64 (no NaN, nulls or -0.0), and
    quantities must not be negative; a price cannot be ``INT64_MIN``, which ``depth=`` reads with
    ``as_float=False`` use to mark a missing level. For anything else store the table with ``aura.write``.

    ``block_size`` counts messages, not rows: a block holds whole messages. ``description`` is one line for
    the file's notes area, as in :func:`write`.

    Returns None, or the file bytes when ``path`` is None.
    """
    roles = _stated_roles(side, price, qty, snapshot, side_values, message_columns, level_columns, gap)
    w = Writer(path, metadata=metadata, attachments=attachments, ts=ts, key=key, block_size=block_size, profile=profile,
               _roles=roles, description=description, relations=relations, plan=plan)
    try:
        w.write(data)
        return w.finish()
    except BaseException:
        w.close()
        raise


def _count_array(vals: Any, name: str) -> np.ndarray:
    """1-D non-null int64 array of per-message level counts (bids or asks)."""
    if pa is not None and isinstance(vals, (pa.Array, pa.ChunkedArray)):
        if vals.null_count:
            raise ValueError(f"{name} counts must not contain nulls")
        if not pa.types.is_integer(vals.type):
            raise TypeError(f"{name} counts must be whole numbers, got {vals.type}")
        a = vals.combine_chunks().to_numpy(zero_copy_only=False) if isinstance(vals, pa.ChunkedArray) else vals.to_numpy(zero_copy_only=False)
    elif hasattr(vals, "to_arrow"):  # Polars Series
        return _count_array(vals.to_arrow(), name)
    elif hasattr(vals, "isna") and hasattr(vals, "to_numpy"):  # pandas Series
        if vals.isna().any():
            raise ValueError(f"{name} counts must not contain nulls")
        a = vals.to_numpy()
    else:
        a = np.asarray(vals)
    if a.ndim != 1:
        raise ValueError(f"{name} counts must be 1-dimensional, got shape {a.shape}")
    if a.size == 0:
        return np.zeros(0, dtype=np.int64)
    if a.dtype.kind not in "iu":
        raise TypeError(f"{name} counts must be whole numbers, got dtype {a.dtype}")
    if a.dtype == np.uint64 and int(a.max()) >= (1 << 63):
        raise ValueError(f"{name} count {int(a.max())} exceeds int64")
    return np.ascontiguousarray(a, dtype=np.int64)


def _pack_table_arrays(data: Any, keep: list[Any], *, allow_empty: bool = False) -> tuple[Any, Any, int, int | None]:
    """Normalize a table-like input into (specs, arrays, ncolumns, nrows | None if 0 columns)."""
    if data is None and allow_empty:
        return None, None, 0, None
    cols = [T.normalize(n, c) for n, c in T.table_columns(data).items()]
    not_null = T.not_null_names(data)
    if not cols:
        return None, None, 0, None
    rows = len(cols[0])
    for c in cols:
        if len(c) != rows:
            raise AuraTypeError(
                f"columns have different lengths: {cols[0].name!r} has {rows} rows, {c.name!r} has {len(c)}")
    n = len(cols)
    specs, arr = (AuraColumnSpecC * n)(), (AuraArrayInC * n)()
    for i, c in enumerate(cols):
        name = c.name.encode("utf-8")
        keep.append(name)
        specs[i].name, specs[i].type = name, T.spec(c.logical, c.outer)
        specs[i].type.not_null = c.name in not_null
        arr[i] = _array_in(c, specs[i].type, keep)
    keep += [specs, arr]
    return specs, arr, n, rows


def write_book_grouped(
    path: str | os.PathLike[str] | None,
    messages: Any,
    levels: Any,
    bids: Any,
    asks: Any,
    *,
    ts: str | None | bool = None,
    price: str | None = None,
    qty: str | None = None,
    snapshot: str | None | bool = None,
    side: str | None = None,
    side_values: tuple[Any, Any] | None = None,
    message_columns: Sequence[str] = (),
    level_columns: Sequence[str] = (),
    gap: str | None = None,
    key: str | Sequence[str] | None = None,
    metadata: Mapping[str, bytes | str] | None = None,
    attachments: Mapping[str, bytes | bytearray | memoryview | str | tuple[bytes | bytearray | memoryview | str, str]] | None = None,
    block_size: int = AURA_DEFAULT_BLOCK,
    profile: str = "default",
    description: str | None = None,
    relations: Mapping[str, Any] | None = None,
    plan: str | bytes | None = None,
) -> bytes | None:
    """Store an order book from separate ``messages``, ``levels`` and per-message ``bids`` / ``asks`` counts.

    No message column needs to be repeated per level row: ``messages`` holds one row per message, ``bids`` and
    ``asks`` hold one non-negative level count per message, and ``levels`` holds ``sum(bids) + sum(asks)`` rows
    (for each message, its bid rows followed by its ask rows). Without ``side=`` (the default) the file is a
    grouped book read back as message columns, level columns and ``_bids_count`` / ``_asks_count``; with
    ``side=`` (or a flat-book ``plan=``) the side column is derived on read so :func:`read_table` returns the
    flat update table. See :meth:`BookWriter.write_grouped` for streaming batches.
    """
    w = BookWriter(path, ts=ts, side=side, price=price, qty=qty, snapshot=snapshot, side_values=side_values,
                   message_columns=message_columns, level_columns=level_columns, gap=gap, key=key,
                   metadata=metadata, attachments=attachments, block_size=block_size, profile=profile,
                   description=description, relations=relations, plan=plan)
    try:
        w.write_grouped(messages, levels, bids, asks)
        return w.finish()
    except BaseException:
        w.close()
        raise


class BookWriter(Writer):
    """Streaming order-book writer: flat rows via :meth:`write` or grouped messages plus level counts via
    :meth:`write_grouped`, batch by batch.

    ::

        with aura.BookWriter("book.aura", ts="ts", side="side", price="price", qty="qty",
                             snapshot="is_snapshot", message_columns=["seq"],
                             level_columns=["orders"]) as w:
            for batch in source:        # any table-like object, one row per level update
                w.write(batch)

        with aura.BookWriter("book.aura", ts="ts", price="price", qty="qty",
                             snapshot="is_snapshot") as w:
            for msgs, lvls, bids, asks in source:
                w.write_grouped(msgs, lvls, bids, asks)

    The arguments are :func:`write_book`'s. When every column has a role (as above), or when ``plan`` is
    a saved plan of a flat book, or when using :meth:`write_grouped`, the file is written as
    the rows arrive in bounded memory, and the bytes do not depend on how the batches were split.
    """

    def __init__(
        self,
        path: str | os.PathLike[str] | None,
        *,
        ts: str | None | bool = None,
        side: str | None = None,
        price: str | None = None,
        qty: str | None = None,
        snapshot: str | None | bool = None,
        side_values: tuple[Any, Any] | None = None,
        message_columns: Sequence[str] = (),
        level_columns: Sequence[str] = (),
        gap: str | None = None,
        key: str | Sequence[str] | None = None,
        metadata: Mapping[str, bytes | str] | None = None,
        attachments: Mapping[str, bytes | bytearray | memoryview | str | tuple[bytes | bytearray | memoryview | str, str]] | None = None,
        block_size: int = AURA_DEFAULT_BLOCK,
        profile: str = "default",
        description: str | None = None,
        relations: Mapping[str, Any] | None = None,
        plan: str | bytes | None = None,
    ) -> None:
        roles = _stated_roles(side, price, qty, snapshot, side_values, message_columns, level_columns, gap)
        super().__init__(path, metadata=metadata, attachments=attachments, ts=ts, key=key, block_size=block_size,
                         profile=profile, _roles=roles, description=description, relations=relations, plan=plan)
        self.messages = 0

    def write_grouped(self, messages: Any, levels: Any, bids: Any, asks: Any) -> None:
        """Append one grouped order-book batch: ``messages`` (one row per message), ``levels`` (one row per
        level update, bids then asks per message), and per-message level counts ``bids`` and ``asks``."""
        if self._closed or self._finished:
            raise AuraError("this Writer is already finished or closed")
        b = _count_array(bids, "bids")
        a = _count_array(asks, "asks")
        if len(b) != len(a):
            raise ValueError(f"bids has {len(b)} counts, asks has {len(a)}")
        keep: list[Any] = [b, a]
        mspecs, marr, n_msg, m_rows = _pack_table_arrays(messages, keep, allow_empty=True)
        if m_rows is not None and m_rows != len(b):
            raise ValueError(f"messages has {m_rows} rows, but bids/asks have {len(b)} counts")
        n_msgs = len(b)
        lspecs, larr, n_lvl, l_rows = _pack_table_arrays(levels, keep, allow_empty=False)
        n_lvls = l_rows if l_rows is not None else 0
        bp = b.ctypes.data_as(POINTER(c_int64)) if n_msgs else None
        ap = a.ctypes.data_as(POINTER(c_int64)) if n_msgs else None
        rc = self._lib.aura_writer_write_book_grouped(
            self._ptr, mspecs, marr, n_msg, n_msgs, bp, ap, lspecs, larr, n_lvl, n_lvls)
        if rc != 0:
            raise _core_error(rc)
        self._started = True
        self.messages += n_msgs
        self.rows += n_lvls


def _stated_roles(side: Any, price: Any, qty: Any, snapshot: Any, side_values: Any,
                  message_columns: Sequence[str], level_columns: Sequence[str] = (),
                  gap: str | None = None) -> list[tuple[int, str | None, Any]]:
    if side_values is not None and (isinstance(side_values, (str, bytes)) or len(side_values) != 2):
        raise ValueError(f"side_values must be a pair (bid_value, ask_value), got {side_values!r}")
    roles: list[tuple[int, str | None, Any]] = [(r, c, None) for r, c in ((ROLE_SIDE, side), (ROLE_PRICE, price),
                                                                       (ROLE_QTY, qty)) if c is not None]
    if side_values is not None:
        roles = [x for x in roles if x[0] != ROLE_SIDE] + [(ROLE_SIDE, side, tuple(side_values))]
    if snapshot is not None:
        roles.append((ROLE_SNAPSHOT, snapshot if snapshot is not False else None, None))
    for what, cols in (("message_columns", message_columns), ("level_columns", level_columns)):
        if isinstance(cols, (str, bytes)):
            raise TypeError(f"{what} is a list of column names, got {cols!r}")
    roles += [(ROLE_MESSAGE, c, None) for c in message_columns]
    roles += [(ROLE_LEVEL, c, None) for c in level_columns]
    if gap is not None:
        roles.append((ROLE_GAP, gap, None))
    return roles


_EVIDENCE = {EVIDENCE_STATED: "stated", EVIDENCE_VALUES: "by values", EVIDENCE_NAME: "by name"}


def suggest_book(
    data: Any,
    *,
    ts: str | None | bool = None,
    side: str | None = None,
    price: str | None = None,
    qty: str | None = None,
    snapshot: str | None | bool = None,
    side_values: tuple[Any, Any] | None = None,
    message_columns: Sequence[str] = (),
    level_columns: Sequence[str] = (),
) -> dict[str, Any]:
    """The roles ``write_book`` would use for ``data``, without writing anything.

    Returns ``{"layout": "flat" | "wide" | None, "roles": {role: {"column", "evidence", "candidates"}},
    "message": str | None}`` for the roles ``time``, ``side``, ``price``, ``quantity`` and ``snapshot``:
    ``column`` is the column (None: the book has none), ``evidence`` is ``"stated"``, ``"by values"``,
    ``"by name"`` or None when the role could not be decided, and ``candidates`` lists the columns it
    could be then. ``message`` is the error ``write_book`` would raise (what is ambiguous and what to
    state), None when every role is decided; ``note`` says when no row removes a level (a stream of events, not a
    book of levels), else None. The keyword arguments are ``write_book``'s.
    """
    roles = _stated_roles(side, price, qty, snapshot, side_values, message_columns, level_columns)
    w = Writer(None, ts=ts, _roles=roles)
    try:
        w.write(data)
        names = list(T.table_columns(data))
        res = AuraBookSuggestionC()
        rc = w._lib.aura_writer_book_suggest(w._ptr, byref(res))
    finally:
        w.close()
    out: dict[str, Any] = {"layout": {LAYOUT_FLAT: "flat", LAYOUT_WIDE: "wide"}.get(res.layout), "roles": {},
                           "message": res.message.decode("utf-8", errors="replace") if rc else None,
                           "note": res.message.decode("utf-8", errors="replace") if not rc and res.message else None}
    for r, k in ((ROLE_TIME, "time"), (ROLE_SIDE, "side"), (ROLE_PRICE, "price"), (ROLE_QTY, "quantity"),
                 (ROLE_SNAPSHOT, "snapshot")):
        if res.layout == LAYOUT_WIDE and r not in (ROLE_TIME, ROLE_PRICE, ROLE_QTY):
            continue
        c = int(res.column[r])
        nc = min(int(res.ncandidates[r]), 8)
        ev = _EVIDENCE.get(int(res.evidence[r]))
        out["roles"][k] = {"column": names[c] if c >= 0 else None, "evidence": ev,
                           "candidates": [names[int(res.candidates[r][j])] for j in range(nc)]}
        if res.layout == LAYOUT_WIDE and r != ROLE_TIME:
            out["roles"][k]["column"] = "levels"
    return out


# ======================================================================================================
# One-shot write
# ======================================================================================================

def _write_impl(path: Any, data: Any, report: bool = False, **options: Any) -> Any:
    lib = load_lib()
    work0 = (ctypes.c_uint64 * 4)()  # aura_plan_work fills four counters
    lib.aura_plan_work(work0)
    arrow = T.arrow_batch_info(data)
    one_batch = (arrow is None or arrow[4] is None) and not options.get("fold") and options.get("_roles") is None
    w = Writer(path, _one_batch=one_batch, **options)
    try:
        w.write(data)
        out = w.finish()
    except BaseException:
        w.close()
        raise
    if not report:
        return out
    work = (ctypes.c_uint64 * 4)()
    lib.aura_plan_work(work)
    rep = dict(w.report or {})
    # the planner's work for this file, counted by the core: candidates screened, candidates priced, values read
    rep["work"] = dict(zip(("screened", "priced", "values"), (int(b - a) for a, b in zip(work0, work))))
    return out, rep


def suggest(data: Any, *, book: bool = False, **options: Any) -> str:
    """What the writer would choose for ``data``, without writing a file: the plan text (pass it as ``plan=`` to
    write other tables with these columns and skip discovery), then one ``#`` line per relation between columns
    with the bytes per row it saves (the planner's own pricing of its sample) and the instructions per row it
    adds to a read (the planner's decode-work table). Takes the options of :func:`write`; with ``book=True`` those
    of :func:`write_book`, and the plan then shows the book's roles (``role=price,found``: found, not stated).
    :func:`suggest_book` explains a role that could not be decided."""
    if book:
        keys = ("side", "price", "qty", "snapshot", "side_values")
        roles = _stated_roles(*(options.pop(k, None) for k in keys), options.pop("message_columns", ()))
        options["_roles"] = roles
    return _write_impl(None, data, report=True, **options)[1]["text"]


def plan(source: str | os.PathLike[str] | bytes | bytearray | memoryview) -> str:
    """The plan of a file as text: one line for the file (block rows, profile, time column), then one line per
    stored column (type, kind, scale, predictor with the columns it reads by name, context, flags, text form,
    position). Pass it as ``plan=`` to write a table with the same columns the same way, without discovery."""
    with _File(source, True) as f:
        p, n, t = c_void_p(), c_int64(), c_void_p()
        _check(f.lib.aura_file_plan(f.ptr, byref(p), byref(n)), "plan")
        try:
            _check(f.lib.aura_plan_text(p, n, byref(t)), "plan")
        finally:
            f.lib.aura_free(p)
        return _take_text(f.lib, t)


def join(out: str | os.PathLike[str] | None, inputs: Sequence[str | os.PathLike[str]]) -> bytes | None:
    """Join Aura files into one, block by block: every read of the result gives the rows of the files one after
    the other (``aura.join("month.aura", sorted(daily_files))``).

    The files must be coded alike: the same saved plan (``aura.plan``) and metadata, as files written with
    ``plan=aura.plan(first)`` are; write the others that way first if they are not. Blocks are copied byte for byte,
    nothing is re-encoded, except the blocks of a later file whose text column numbers its values differently from
    the merged dictionary (a table; for an order book that is an error). The result is written like any file (a
    hidden temporary file renamed over ``out``), so ``out`` may be one of the inputs; ``out=None`` returns the bytes.
    Files with attachments are refused.
    """
    lib = load_lib()
    paths = [os.fsencode(os.fspath(p)) for p in inputs]
    if not paths:
        raise ValueError("join needs at least one file")
    arr = (c_char_p * len(paths))(*paths)
    buf, n = c_void_p(), ctypes.c_int64()
    rc = lib.aura_join(None if out is None else os.fsencode(os.fspath(out)), arr, len(paths), byref(buf), byref(n))
    if rc != 0:
        raise _core_error(rc)
    if out is not None:
        return None
    try:
        return ctypes.string_at(buf, n.value)
    finally:
        lib.aura_free(buf)


def repair(source: str | os.PathLike[str], out: str | os.PathLike[str] | None) -> dict[str, Any]:
    """Write what can be read of a damaged Aura file as a new file (``out``; ``None``: the bytes are in the result's
    ``"data"``) and say what was kept and dropped.

    When the file's directory holds, every block whose checksum holds and that decodes whole is copied byte for byte
    and the others are dropped. An unfinished file (the hidden ``.<name>.aura-tmp-...`` a killed writer leaves) or a
    cut one has no directory: its blocks are found one after the other from the header on, until one does not
    decode. Nothing is invented: a file whose header is damaged cannot be repaired, nor the text columns of a file
    whose dictionaries (written at the end) are lost, which is then an error naming them.

    Returns ``{"blocks_kept", "blocks_dropped", "rows_kept", "rows_dropped", "level_rows_kept",
    "level_rows_dropped", "bytes_unread", "scanned", "attachments_dropped"}`` (and ``"data"``).
    """
    from ._core import AuraRepairReportC
    lib = load_lib()
    rep, buf, n = AuraRepairReportC(), c_void_p(), ctypes.c_int64()
    rc = lib.aura_repair(None if out is None else os.fsencode(os.fspath(out)), os.fsencode(os.fspath(source)),
                         byref(rep), byref(buf), byref(n))
    if rc != 0:
        raise _core_error(rc)
    res: dict[str, Any] = {k: int(getattr(rep, k)) for k, _ in AuraRepairReportC._fields_}
    res["scanned"] = bool(res["scanned"])
    if out is None:
        try:
            res["data"] = ctypes.string_at(buf, n.value)
        finally:
            lib.aura_free(buf)
    return res


def append(path: str | os.PathLike[str], *more: str | os.PathLike[str]) -> None:
    """Append Aura files to the file at ``path`` block by block (``aura.join(path, [path, *more])``): the file is
    replaced by the joined one in one step, so a reader sees the old file or the whole new one."""
    join(path, [path, *more])


def edit_notes(path: str | os.PathLike[str], *, description: str | None) -> None:
    """Rewrite the notes area of the file at ``path`` in place with a new ``description`` (one line of at most
    160 bytes of UTF-8; ``None`` or "" removes it). Only the 512 bytes of the notes area change: the data, the
    plan and every other checksum stay as they are."""
    lib = load_lib()
    rc = lib.aura_notes_edit(os.fsencode(path), None if description is None else description.encode("utf-8"))
    if rc != 0:
        raise _core_error(rc)


def write(
    path: str | os.PathLike[str],
    data: Any,
    *,
    ts: str | None | bool = None,
    key: str | Sequence[str] | None = None,
    metadata: Mapping[str, bytes | str] | None = None,
    attachments: Mapping[str, bytes | bytearray | memoryview | str | tuple[bytes | bytearray | memoryview | str, str]] | None = None,
    block_size: int = AURA_DEFAULT_BLOCK,
    profile: str = "default",
    fold: bool = False,
    description: str | None = None,
    plan: str | None = None,
    relations: Mapping[str, Any] | None = None,
    discover: bool | None = None,
    report: bool = False,
) -> dict[str, Any] | None:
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
                 column in the table's column order (so the order of the columns can choose it), else the first
                 integer or date column named like ``ts``/``time``/``timestamp``. ``False`` = none. ``aura.info``
                 and ``aura info`` name the column a file has.
    metadata:    ``{str: str | bytes}`` stored in the file and returned by ``aura.info``.
    block_size:  rows per independently decodable block (default 65536). Smaller blocks make narrow
                 time-range reads cheaper and files slightly larger.
    profile:     ``"fast"``, ``"default"`` or ``"small"`` - encoder effort. Measured on six public files:
                 ``"small"`` took 1.4-1.9x the write time, 0.1-12% smaller on four, 0.9-1.5% larger on two;
                 ``"fast"`` within 2% of ``"default"``.
    fold:        opt-in for a table of order-book snapshots with one price and one quantity column per level
                 (``bid_0_price``, ``bid_0_size``, ... or ``bids[0].price``, ``bids[0].amount``, ...): stored as
                 an order book coded against the previous snapshot. Smaller files (plain ones measured 16-98% larger),
                 slower reads (2.5-5x a full read, 17-90x one column: every read replays the book). The
                 default (``False``) stores the level columns as they are and reads them directly; an error
                 when the columns do not lay out such a table. ``aura.read`` returns the same table either
                 way, and ``depth=K`` reads work on the book. With ``as_float=False`` its level columns come
                 back as ticks of the book's price and quantity scale (``aura.info`` lists it), with
                 missing levels masked.
    description: one line of text (at most 160 bytes of UTF-8) for the notes area at the start of the file,
                 which a hex dump shows; ``aura.info`` returns it and :func:`edit_notes` changes it in place.
    plan:        a saved plan as text (:func:`plan` of a file, or :func:`suggest`): the table is stored exactly
                 the way the plan says and nothing is discovered. The plan must name the table's columns with
                 their types (an error names the first that differs). Its line order is the storage order: a
                 column refers (``pred=``, ``ctx=``, ``cond=``) only to columns on earlier lines. A plan made for other data still stores
                 every value exactly; it only costs size. ``block_size`` and ``profile`` come from the plan.
                 The plan of an order book carries its roles (and a folded wide table): the file is that
                 book again, whatever this call says, coded as the plan says (an edit a book cannot take
                 is an error).
    relations:   what you know about columns, ``{column: relation}``, used instead of discovery for them:
                 ``"plain"`` (store as it is), ``"time"``, ``("scale", decimals)`` for a float column, or a
                 predictor with the columns it reads, like ``("diff", "bid")`` or ``("float_expr", "bid", "ask")``.
                 A list states several for one column (``[("scale", 2), ("diff", "bid")]``). A relation the
                 data does not follow costs size, never data. Ignored when ``plan`` is given.
    discover:    ``False`` skips discovery: only stated relations are used and every other column is stored
                 plain (the time column is still found). Fast writes, larger files. ``True`` asks for
                 discovery; ``None`` (the default) is the core's default, which is discovery.
    report:      ``True`` returns what the writer chose: ``{"plan": plan text, "text": the plan with one line
                 per relation, "work": the planner's work counted by the core}``.

    For order-book updates see :func:`write_book`. To append batches see :class:`Writer`.
    The file is written to a temporary name and renamed into place, replacing any existing file.
    """
    out = _write_impl(path, data, report=report, ts=ts, key=key, metadata=metadata, attachments=attachments,
                      block_size=block_size, profile=profile, fold=fold, description=description, plan=plan,
                      relations=relations, discover=discover)
    return out[1] if report else None


def write_bytes(
    data: Any,
    *,
    ts: str | None | bool = None,
    key: str | Sequence[str] | None = None,
    metadata: Mapping[str, bytes | str] | None = None,
    attachments: Mapping[str, bytes | bytearray | memoryview | str | tuple[bytes | bytearray | memoryview | str, str]] | None = None,
    block_size: int = AURA_DEFAULT_BLOCK,
    profile: str = "default",
    fold: bool = False,
    description: str | None = None,
    plan: str | None = None,
    relations: Mapping[str, Any] | None = None,
    discover: bool | None = None,
) -> bytes:
    """Like :func:`write` but returns the encoded file as ``bytes`` (readable with ``aura.read(bytes)``)."""
    out = _write_impl(None, data, ts=ts, key=key, metadata=metadata, attachments=attachments, block_size=block_size,
                      profile=profile, fold=fold, description=description, plan=plan, relations=relations,
                      discover=discover)
    assert out is not None
    return out


def _attachments_list(f: _File) -> list[dict[str, Any]]:
    out: list[dict[str, Any]] = []
    n = f.lib.aura_file_num_attachments(f.ptr)
    ai = AuraAttachmentInfoC()
    for k in range(n):
        _check(f.lib.aura_file_attachment_info(f.ptr, k, byref(ai)), "attachments")
        out.append({
            "name": ai.name.decode("utf-8", errors="replace"),
            "codec": _ATTACH_CODEC_NAMES.get(int(ai.codec), int(ai.codec)),
            "flags": int(ai.flags),
            "crc32": int(ai.crc32),
            "offset": int(ai.offset),
            "stored_bytes": int(ai.stored_len),
            "raw_bytes": int(ai.raw_len),
        })
    return out


def attachments(source: str | os.PathLike[str] | bytes | bytearray | memoryview, *, verify_crc: bool = True) -> list[dict[str, Any]]:
    """List the optional named attachments stored in an Aura file without decoding their payloads."""
    with _File(source, verify_crc) as f:
        return _attachments_list(f)


def read_attachment(source: str | os.PathLike[str] | bytes | bytearray | memoryview, name: str, *,
                    verify_crc: bool = True, raw: bool = False) -> bytes:
    """Read and decode a named attachment from an Aura file (or return its stored bytes when ``raw=True``)."""
    with _File(source, verify_crc) as f:
        p, n = c_void_p(), c_int64()
        bname = name.encode("utf-8")
        if raw:
            rc = f.lib.aura_file_attachment_stored(f.ptr, bname, int(verify_crc), byref(p), byref(n))
            if rc != 0:
                raise _read_error(rc)
            return ctypes.string_at(p, n.value) if n.value else b""
        rc = f.lib.aura_file_read_attachment(f.ptr, bname, int(verify_crc), byref(p), byref(n))
        if rc != 0:
            raise _read_error(rc)
        try:
            return ctypes.string_at(p, n.value) if n.value else b""
        finally:
            f.lib.aura_free(p)


# ======================================================================================================
# Reading
# ======================================================================================================

def _read_error(rc: int, what: str = "") -> Exception:
    """The exception for a failed read call, with the core's message."""
    raw = load_lib().aura_last_error()
    msg = (raw.decode("utf-8", errors="replace") if raw else "") or _ERR_HINTS.get(rc) or f"error {rc}"
    msg = f"{what}: {msg}" if what else msg
    cls = {-1: ValueError, -2: MemoryError, -10: TypeError, -11: KeyError}.get(rc, AuraError)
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
        # a book's columns rebuilt from the book (the side, a wide table's level columns: docs/SPEC.md 7.9)
        self.derived = [self.lib.aura_file_derived(self.ptr, k).contents for k in range(int(self.sc.num_derived))]
        self.layout = "nested" if self.ngroups else None
        if self.derived:
            self.layout = "flat" if self.derived[0].role & ROLE_MASK == ROLE_SIDE else "wide"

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


# ------------------------------------------------------------------------------------------------------
# Results of the core: arrays that wrap its buffers
# ------------------------------------------------------------------------------------------------------

class _Result:
    """Owner of a core result (aura_read, or one block of aura_scan): arrays handed out are views of its buffers."""

    def __init__(self, lib: Any, ptr: c_void_p, flags: int, owned: bool = True, pool: Any = None) -> None:
        self.lib, self.ptr, self.flags, self.owned = lib, ptr, flags, owned
        self.pool = pool  # the allocator its buffers came from: needed until the core frees them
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
        w = int(o.type.fixed_width or 16)
        return r.view(o.values, n * w, np.uint8).reshape(n, w)  # (n, w) also when n is 0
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
        if o.list_size:  # the depth view's lists
            out[name] = _to_numpy(r, o, "double" if o.values_type == T.T_FLOAT64 else "int64")
            continue
        lg, outer = T.logical_of(o.type)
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
             verify_crc: bool, keep: list[Any], depth: int = 0, where: Any = None, rows: Any = None) -> Any:
    o = AuraReadOptionsC()
    if rows is not None:
        keep.append(rows)
        buf = (ctypes.c_uint64 * max(len(rows), 1)).from_buffer(rows) if len(rows) else (ctypes.c_uint64 * 1)()
        keep.append(buf)
        o.rows, o.nrows = buf, len(rows)
    if names is not None:
        arr = (c_char_p * max(len(names), 1))(*[n.encode("utf-8") for n in names])
        keep.append(arr)
        o.columns, o.ncolumns = arr, len(names)
    for field, val in (("start", start), ("end", end)):
        v = _time_value(val, f"{field}=", keep)
        if v is not None:
            keep.append(v)
            setattr(o, field, ctypes.pointer(v))
    if where:
        o.where, o.nwhere = where, len(where)
    o.view, o.depth, o.out_flags, o.nthreads, o.verify_crc = view, depth, flags, threads, int(verify_crc)
    return o


# The pool is asked through two Python calls per buffer, about 10 microseconds measured: a fifth of the read of a
# 100-row table and 15% at 20,000 rows, where malloc's heap serves the buffers again anyway. From 1 MiB a column
# (131,072 values) the calls are under 3% of the read, and that is where fresh pages from the system cost.
_POOL_MIN_BYTES = 1 << 20
# Headroom in THP-sized buddy blocks kept untouched so concurrent allocations and zone watermarks do not push
# an MADV_HUGEPAGE fault into synchronous direct compaction (64 x 2 MiB = 128 MiB on 4 KiB-page Linux systems).
_THP_HEADROOM_PAGES = 64
_POOL: list[Any] = []


def _free_thp_pages(thp_order: int, path: str = "/proc/buddyinfo") -> int | None:
    """Count free contiguous buddy blocks of at least THP order in unprotected Linux zones (Normal/HighMem/Movable;
    falls back to DMA32 only on hosts without those zones, since DMA32 sits behind lowmem_reserve on >=4 GiB hosts)."""
    try:
        with open(path) as f:
            text = f.read()
    except OSError:
        return None
    normal = dma32 = 0
    has_normal = False
    for line in text.splitlines():
        if "zone" not in line:
            continue
        parts = line.split("zone", 1)[1].split()
        if len(parts) <= thp_order + 1:
            continue
        zone = parts[0]
        if zone not in ("Normal", "HighMem", "Movable", "DMA32"):
            continue
        cnt = 0
        for k in range(thp_order, len(parts) - 1):
            try:
                cnt += int(parts[1 + k]) << (k - thp_order)
            except ValueError:
                return None
        if zone == "DMA32":
            dma32 += cnt
        else:
            normal += cnt
            has_normal = True
    return normal if has_normal else dma32


def _pool_allocator() -> Any:
    """The core's allocator for a result's buffers, from pyarrow's memory pool: the pool hands back the memory of
    results that were dropped, where the C library asks the system for fresh pages on every read. One for the
    process: its two callbacks and the buffers it has given."""
    if not _POOL:
        held: dict[int, Any] = {}
        madvise = None
        nohuge, huge = getattr(_mmap, "MADV_NOHUGEPAGE", 0), getattr(_mmap, "MADV_HUGEPAGE", 0)
        pgmask, thp_size, thp_order = 0, 2 << 20, 9
        nohuge_used = False
        if sys.platform == "linux" and nohuge:
            enabled = defrag = ""
            try:
                with open("/sys/kernel/mm/transparent_hugepage/enabled") as _f:
                    enabled = _f.read()
                with open("/sys/kernel/mm/transparent_hugepage/defrag") as _f:
                    defrag = _f.read()
            except OSError:
                enabled = "[never]"
            if "[never]" not in enabled and "[never]" not in defrag and "[defer]" not in defrag:
                try:
                    _libc = ctypes.CDLL(None)
                    _libc.madvise.argtypes = [c_void_p, ctypes.c_size_t, ctypes.c_int]
                    _libc.madvise.restype = ctypes.c_int
                    page_size = os.sysconf("SC_PAGE_SIZE")
                    pgmask = page_size - 1
                    try:
                        with open("/sys/kernel/mm/transparent_hugepage/hpage_pmd_size") as _f:
                            thp_size = int(_f.read().strip())
                    except (OSError, ValueError):
                        thp_size = 2 << 20
                    if thp_size >= page_size and (thp_size & (thp_size - 1)) == 0:
                        thp_order = (thp_size // page_size).bit_length() - 1
                        madvise = _libc.madvise
                except (OSError, ValueError):
                    madvise = None

        def alloc(_ctx: Any, nbytes: int) -> int | None:
            nonlocal nohuge_used
            try:
                b = pa.allocate_buffer(nbytes)
            except Exception:  # out of memory: NULL to the core, which reports it
                return None
            # PyArrow's default mimalloc backend marks OS segments MADV_HUGEPAGE. On Linux with THP
            # defrag=madvise, faulting purged large buffers triggers synchronous compaction stalls only when
            # free order-9+ buddy blocks cannot cover the buffer; advising MADV_NOHUGEPAGE unconditionally
            # instead forces 512x as many 4 KiB minor faults on unfragmented RAM. Check /proc/buddyinfo and
            # advise MADV_NOHUGEPAGE only when free huge pages are short, restoring MADV_HUGEPAGE once RAM
            # recovers.
            if madvise is not None and nbytes >= (1 << 20) and pa.default_memory_pool().backend_name == "mimalloc":
                free_thp = _free_thp_pages(thp_order)
                if free_thp is not None:
                    a = b.address & ~pgmask
                    end = (b.address + nbytes + pgmask) & ~pgmask
                    need = ((end + thp_size - 1) // thp_size) - (a // thp_size)
                    safe = max(0, free_thp - _THP_HEADROOM_PAGES) * 3 // 4
                    if safe < need:
                        madvise(a, end - a, nohuge)
                        nohuge_used = True
                    elif nohuge_used and huge:
                        madvise(a, end - a, huge)
            held[b.address] = b
            return b.address

        def free(_ctx: Any, p: int) -> None:
            held.pop(p, None)

        _POOL.append(AuraAllocatorC(ALLOC_FN(alloc), FREE_FN(free), None))
    return _POOL[0]


def _core_read(f: _File, names: Sequence[str] | None, start: Any, end: Any, *, view: int = 0, flags: int = 0,
               threads: int = 0, verify_crc: bool = True, depth: int = 0, where: Any = None,
               rows: Any = None) -> _Result:
    keep: list[Any] = []
    o = _options(names, start, end, view, flags, threads, verify_crc, keep, depth, where, rows)
    pool = None
    if pa is not None:
        fi = AuraFileInfoC()
        if f.lib.aura_file_info(f.ptr, byref(fi)) == 0 and 8 * max(fi.rows, fi.level_rows) >= _POOL_MIN_BYTES:
            pool = _pool_allocator()
    if pool is not None:
        o.allocator = ctypes.pointer(pool)
    ptr = c_void_p()
    rc = f.lib.aura_read(f.ptr, byref(o), byref(ptr))
    if rc != 0:
        raise _read_error(rc)
    return _Result(f.lib, ptr, flags, pool=pool)


def _row_numbers(rows: Any) -> Any:
    """rows= as the core's list: a writable uint64 array (a copy unless it already is one)."""
    a = np.asarray(rows)
    if a.ndim != 1:
        raise TypeError("rows must be a 1-D sequence of row numbers")
    if a.size == 0:
        return np.zeros(0, dtype=np.uint64)
    if a.dtype.kind not in "iu":
        raise TypeError(f"rows must be whole numbers, got dtype {a.dtype}")
    if a.dtype.kind == "i" and int(a.min()) < 0:
        raise ValueError(f"rows must be 0 or more, got {int(a.min())} (row numbers do not count from the end)")
    return np.array(a, dtype=np.uint64, order="C")


def _flags(as_arrow: bool, as_float: bool) -> int:
    if as_arrow:
        return AURA_OUT_TEXT_DICT_HELD | (0 if as_float else AURA_OUT_TICKS)
    return AURA_OUT_BOOL_BYTES | AURA_OUT_NULL_BYTES | AURA_OUT_TEXT_DICT | \
        (AURA_OUT_DEC_F64 if as_float else AURA_OUT_TICKS)


# ------------------------------------------------------------------------------------------------------
# where=: the values in their Python types to the core, which converts and filters
# ------------------------------------------------------------------------------------------------------

def _unpack_where_values(name: str, raw: Any) -> list[Any]:
    if isinstance(raw, np.ndarray):
        if raw.ndim == 0:
            return [raw.item()]
        if raw.ndim == 1:
            return raw.tolist()
        raise ValueError(f"where[{name!r}] array must be 1-dimensional")
    if isinstance(raw, (list, tuple, set, frozenset)):
        return list(raw)
    return [raw]


def _where_value(name: str, x: Any, keep: list[Any]) -> Any:
    """One where= value as the core's AuraValue, in its own type (the core converts it to the column's)."""
    v = AuraValueC()
    if x is None:
        v.kind = AURA_V_NULL
    elif isinstance(x, (bool, np.bool_)):
        v.kind, v.i = AURA_V_BOOL, int(bool(x))
    elif isinstance(x, (int, np.integer)):
        iv = int(x)
        if -(2**63) <= iv < 2**63:
            v.kind, v.i = AURA_V_INT, iv
        elif 0 <= iv < 2**64:
            v.kind, v.u = AURA_V_UINT, iv
        else:  # beyond 64 bits: exact, as decimal text
            raw = str(iv).encode("ascii")
            keep.append(raw)
            v.kind, v.text, v.len = AURA_V_DECIMAL, raw, len(raw)
    elif isinstance(x, (float, np.floating)):
        v.kind, v.f = AURA_V_FLOAT, float(x)
    elif isinstance(x, (str, _decimal.Decimal, bytes, bytearray, memoryview, _uuid.UUID)):
        kind = AURA_V_TEXT if isinstance(x, str) else AURA_V_DECIMAL if isinstance(x, _decimal.Decimal) else AURA_V_BYTES
        raw = x.encode("utf-8") if isinstance(x, str) else str(x).encode("ascii") if kind == AURA_V_DECIMAL else \
            x.bytes if isinstance(x, _uuid.UUID) else bytes(x)
        keep.append(raw)
        v.kind, v.text, v.len = kind, raw, len(raw)
    elif isinstance(x, (np.timedelta64, _dt.timedelta)):
        ns = int(x.astype("timedelta64[ns]").astype(np.int64)) if isinstance(x, np.timedelta64) else \
            ((x.days * 86400 + x.seconds) * 10**6 + x.microseconds) * 1000
        v.kind, v.i, v.nanos = AURA_V_TIME, ns // 10**9, ns % 10**9
    elif isinstance(x, (np.datetime64, _dt.date)):
        v = _time_value(x, f"where[{name!r}]", keep)
    else:
        raise TypeError(f"where[{name!r}]: unsupported value {x!r} of type {type(x).__name__}")
    return v


def _predicates(where: Mapping[str, Any], keep: list[Any]) -> Any:
    """where= as the core's AuraPredicate list"""
    preds = (AuraPredicateC * max(len(where), 1))()
    for q, (name, raw) in zip(preds, where.items()):
        vals = _unpack_where_values(name, raw)
        q.column = name.encode("utf-8")
        arr = (AuraValueC * max(len(vals), 1))(*[_where_value(name, x, keep) for x in vals])
        keep += [arr, q.column]
        q.values, q.nvalues = arr, len(vals)
    keep.append(preds)
    return preds


def read(
    source: str | os.PathLike[str] | bytes | bytearray | memoryview,
    *,
    columns: Iterable[str] | None = None,
    start: Any = None,
    end: Any = None,
    where: Mapping[str, Any] | None = None,
    rows: Any = None,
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
    rows:      row numbers to read (a list or a NumPy integer array, counted from 0): the result holds
               exactly those rows of the table the same read returns without ``rows``, in the order asked;
               a number may repeat. Only the blocks that hold an asked row are decoded, each once and
               whole, so a read costs the blocks it touches (``block_size`` rows each, set at write time).
               A number past the end raises ``ValueError``. Combines with ``columns``, ``as_arrow``,
               ``as_float`` and ``nested`` (then the numbers count messages); not with ``start``/``end``,
               ``where``, ``depth`` or ``replay``, whose rows are not the rows of the table.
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
               back as floats. NumPy has no decimal type: a decimal column comes back as doubles, the
               unscaled integer over ``10**scale``, each rounded to a double first. Beyond 2**53 that
               can be the double next to the nearest one; ``as_arrow=True`` gives the exact decimals.
    nested:    for order-book files, return message columns, level columns and ``_bids_count`` /
               ``_asks_count`` separately instead of the original flat table.
    replay:    for order-book files, return the replay arrays (docs/replay.md) of the blocks the time range
               touches: ``{"blocks": [per block: index, size, price, start, clear_group, clear_index arrays
               and row0, group0, bid_levels], "group_rows": ..., "columns": {message column: stored values}}``,
               NumPy views of the core's buffers. Not combinable with the other read options. A book with
               several values per level: ``"value_columns"`` names them (the first is the quantity), each
               block has ``values[name]`` and ``value_start[name]``, and ``"not_carried"`` lists the level
               columns the file stores per row, which the arrays do not carry.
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
    if rows is not None:
        rows = _row_numbers(rows)
    with _File(source, verify_crc) as f:
        if replay:
            if depth is not None or columns is not None or where is not None or nested or as_arrow or rows is not None:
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
                           verify_crc=verify_crc, flags=_flags(False, as_float), rows=rows)
            return _wrap(f, r, False)
        # a book of updates or a wide snapshot table reads as the table it was (the core rebuilds it); a book's
        # messages and levels apart with nested=True, or for a book written as messages and levels
        levels = f.ngroups > 0 and (nested or f.layout == "nested")
        view = AURA_VIEW_LEVELS if levels else AURA_VIEW_TABLE
        keep: list[Any] = []
        preds = _predicates(where, keep) if where else None
        r = _core_read(f, list(columns) if columns is not None else None, start, end, view=view,
                       flags=_flags(as_arrow, as_float), threads=threads, verify_crc=verify_crc, where=preds,
                       rows=rows)
        result = _wrap(f, r, as_arrow)
        if levels and (columns is None or _counts):
            for g in range(f.ngroups):
                gn = f.sc.group_names[g].value.decode("utf-8", errors="replace")
                result[f"_{gn}_count"] = pa.array(r.counts(g)) if as_arrow else r.counts(g)
        if as_arrow:
            if levels and len({len(v) for v in result.values()}) > 1:
                raise AuraError(
                    "a two-level file read with nested=True has message and level columns of different "
                    "lengths and cannot be one Arrow table; use as_arrow=False, or select columns of one level"
                )
            if not result:
                return pa.table({})
            # a column declared not null (Format 1.1) is a non-nullable field
            nn = {o.name.decode("utf-8", errors="replace") for o in r.cols if o.type.not_null and not o.list_size}
            if nn:
                return pa.table(result, schema=pa.schema(
                    [pa.field(k, v.type, nullable=k not in nn) for k, v in result.items()]))
            return pa.table(result)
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
    vnames = [f.names[lib.aura_replay_value_column(ptr, j)] for j in range(lib.aura_replay_values(ptr))]
    for i in range(lib.aura_replay_num_blocks(ptr)):
        o = lib.aura_replay_block(ptr, i).contents
        it, st = np.dtype(f"uint{o.index_width}"), np.dtype(np.uint32 if o.size_width == 32 else np.int64)
        vt = [np.dtype(np.uint32 if o.value_width[j] == 32 else np.int64) for j in range(o.values)]
        blocks.append({"row0": o.row0, "group0": o.group0, "bid_levels": o.bid_levels,
                       "index": h.view(o.index, o.rows, it), "size": h.view(o.size, o.rows, st),
                       "price": h.view(o.price, o.levels, np.int64), "start": h.view(o.start, o.levels, st),
                       "clear_group": h.view(o.clear_group, o.clears, np.uint32),
                       "clear_index": h.view(o.clear_index, o.clears, np.uint32),
                       "values": {n: h.view(o.value[j], o.rows, vt[j]) for j, n in enumerate(vnames)},
                       "value_start": {n: h.view(o.value_start[j], o.levels, vt[j]) for j, n in enumerate(vnames)}})
    ng, kinds = lib.aura_replay_groups(ptr), {AURA_KIND_BOOL: np.uint8, AURA_KIND_STR: np.int32}
    cols = {f.names[i]: h.view(lib.aura_replay_group_column(ptr, i, None), ng, kinds.get(c.phys_kind, np.int64))
            for i, c in enumerate(f.sc.columns[:f.ncolumns]) if c.axis == 0 and c.phys_kind != AURA_KIND_BYTES16}
    left = [f.names[i] for i in range(f.ncolumns) if lib.aura_replay_column_state(ptr, i) == 3]  # .._COL_PER_ROW
    # a book with gaps (docs/SPEC.md 7.10): per message, whether the book is unknown (a gap without a snapshot since)
    unknown = next((cols[f.names[i]] for i, c in enumerate(f.sc.columns[:f.ncolumns])
                    if (c.role & 0x3F) == ROLE_UNKNOWN and f.names[i] in cols), None)
    return {"blocks": blocks, "group_rows": h.view(lib.aura_replay_group_rows(ptr), ng, np.int64), "columns": cols,
            "value_columns": vnames, "not_carried": left, "unknown": unknown}


class ReplayBook:
    """The book of ``rep = read(path, replay=True)`` stepped by the core's calls for backtest logic
    (docs/replay.md). A call works inside one block and returns ``block`` (index ``i`` is the price
    ``rep["blocks"][block]["price"][i]``), ``done`` (messages or rows applied, times answered; 0 at the end) and
    the tops as arrays: ``bid_index``, ``ask_index``, ``bid_size``, ``ask_size`` (several values: ``bid_src``, ``ask_src``)."""

    def __init__(self, rep: dict[str, Any]) -> None:
        self._h, self._bk = getattr(rep["group_rows"].base, "_owner", None), c_void_p()  # the arrays' owner
        if self._h is None:  # not the result of read(..., replay=True), or a book without messages
            raise ValueError("ReplayBook needs the result of read(..., replay=True) of a book with messages")
        _check(self._h.lib.aura_replay_book_open(self._h.ptr, byref(self._bk)), "the replay book could not be opened")

    def __del__(self) -> None:
        if self._h is not None:
            self._h.lib.aura_replay_book_close(self._bk)

    def _run(self, n: int, more: dict[str, Any], call: Any, wide: bool = False) -> dict[str, Any]:
        lib, a = self._h.lib, {"bid_index": np.empty(n, np.uint32), "ask_index": np.empty(n, np.uint32),
                               "bid_size": np.empty(n, np.int64), "ask_size": np.empty(n, np.int64)}
        if lib.aura_replay_values(self._h.ptr) > 1:
            a.update(bid_src=np.empty(n, np.int32), ask_src=np.empty(n, np.int32))
        tops = AuraTopsC(*[v.ctypes.data for v in a.values()])
        a.update(more)
        done, k = call(lib, byref(tops), a)
        _check(min(done, 0), "the replay call failed")
        pos = (c_int64 * 9)()  # AuraBest: the block comes first
        lib.aura_replay_book_best(self._bk, pos)
        w32 = k and not wide and lib.aura_replay_block(self._h.ptr, pos[0]).contents.size_width == 32
        out = {key: (v.view(np.uint32) if w32 and key.endswith("_size") else v)[:k] for key, v in a.items()}
        return {**out, "block": pos[0], "done": done}

    def messages(self, n: int) -> dict[str, Any]:
        """The top after each of the next ``n`` messages of the block, and ``row_end`` (the block's rows applied)."""
        return self._run(n, {"row_end": np.empty(n, np.int64)}, lambda lib, t, a: (
            lib.aura_replay_book_messages(self._bk, n, t, a["row_end"].ctypes.data),) * 2)

    def changes(self, n: int, levels_only: bool = False) -> dict[str, Any]:
        """The next ``n`` rows of the block: those that changed the top (``row``, their message ``group``, the new top)."""
        ch = c_int64()
        return self._run(n, {"row": np.empty(n, np.uint32), "group": np.empty(n, np.uint32)}, lambda lib, t, a: (
            lib.aura_replay_book_changes(self._bk, n, int(levels_only), t, a["row"].ctypes.data, a["group"].ctypes.data,
                                         byref(ch)), ch.value))

    def at(self, message_time: Any, times: Any) -> dict[str, Any]:
        """The top as of each of the sorted ``times`` that the block settles (go on with ``times[done:]``)."""
        mt, ts = np.ascontiguousarray(message_time, np.int64), np.ascontiguousarray(times, np.int64)
        if mt.shape != (self._h.lib.aura_replay_groups(self._h.ptr),) or ts.ndim != 1:
            raise ValueError("message_time needs one entry per message of the read, times one dimension")
        return self._run(len(ts), {}, lambda lib, t, a: (
            lib.aura_replay_book_at(self._bk, mt.ctypes.data, ts.ctypes.data, len(ts), t, None),) * 2, wide=True)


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
    where = dict(where) if where else None
    cols = list(columns) if columns is not None else None
    with _File(source, verify_crc) as f:  # fail now, not at the first next()
        f.lib.aura_scan_close(_scan_open(f, cols, start, end, where, 0, 1, verify_crc, []))
    return _scan_blocks(source, cols, start, end, where, as_arrow, as_float, threads, verify_crc)


def _scan_open(f: _File, cols: list[str] | None, start: Any, end: Any, where: dict[str, Any] | None, flags: int,
               threads: int, verify_crc: bool, keep: list[Any]) -> c_void_p:
    preds = _predicates(where, keep) if where else None
    o = _options(cols, start, end, AURA_VIEW_TABLE, flags, threads, verify_crc, keep, where=preds)
    sc = c_void_p()
    rc = f.lib.aura_scan_open(byref(sc), f.ptr, byref(o))
    if rc != 0:
        raise _read_error(rc)
    return sc


def _scan_blocks(source: Any, cols: list[str] | None, start: Any, end: Any, where: dict[str, Any] | None,
                 as_arrow: bool, as_float: bool, threads: int, verify_crc: bool) -> Iterator[Any]:
    f = _File(source, verify_crc)
    sc = c_void_p()
    try:
        keep: list[Any] = []
        flags = _flags(as_arrow, as_float)
        sc = _scan_open(f, cols, start, end, where, flags, threads, verify_crc, keep)
        levels = f.ngroups > 0 and f.layout != "wide"  # a book's blocks as messages and levels (the core's scan)
        blk = c_int64()
        while True:
            res = c_void_p()
            rc = f.lib.aura_scan_take(sc, byref(res), byref(blk))
            if rc < 0:
                raise _read_error(rc)
            if rc == 0:
                break
            r = _Result(f.lib, res, flags, owned=True)
            out = _wrap(f, r, as_arrow)
            if levels:
                for g in range(f.ngroups):
                    gn = f.sc.group_names[g].value.decode("utf-8", errors="replace")
                    if as_arrow:
                        cp = f.lib.aura_result_level_counts(r.ptr, g)
                        out[f"_{gn}_count"] = (
                            pa.Array.from_buffers(pa.int64(), r.rows, [None, r.buffer(cp, r.rows * 8)])
                            if r.rows else pa.array([], type=pa.int64())
                        )
                    else:
                        out[f"_{gn}_count"] = r.counts(g)
            if as_arrow and not levels:
                nn = {o.name.decode("utf-8", errors="replace") for o in r.cols if o.type.not_null and not o.list_size}
                if nn:
                    schema = pa.schema([pa.field(k, v.type, nullable=k not in nn) for k, v in out.items()])
                    yield pa.RecordBatch.from_arrays(list(out.values()), schema=schema)
                else:
                    yield pa.RecordBatch.from_arrays(list(out.values()), names=list(out.keys()))
            else:
                yield out
    finally:
        if sc:
            f.lib.aura_scan_close(sc)
        f.close()


_ROLE_NAMES = {ROLE_SIDE: "side", ROLE_PRICE: "price", ROLE_QTY: "quantity", ROLE_SNAPSHOT: "snapshot",
               ROLE_MESSAGE: "message", ROLE_LEVEL: "level", ROLE_CLEAR: "clear", ROLE_LEVEL_VALUE: "level value",
               ROLE_GAP: "gap", ROLE_UNKNOWN: "unknown",
               ROLE_TIME: "time"}


def _book_roles(f: _File) -> dict[str, str]:
    """Each role of a book with how it came to be: "'col' stated", "'col' found", "none stated", "none found"."""
    how = lambda role: "found" if role & ROLE_FOUND else "stated"  # noqa: E731
    flags = int(f.sc.book_flags)
    out: dict[str, str] = {}
    cols = [f.sc.columns[i] for i in range(f.ncolumns)]
    by_role = {c.role & ROLE_MASK: (i, c) for i, c in enumerate(cols) if c.role}
    if f.ts_idx is not None:
        out["time"] = f"'{f.names[f.ts_idx]}' {how(cols[f.ts_idx].role)}"
    else:
        out["time"] = "none stated" if flags & BOOK_NO_TIME else "none found"
    if f.layout == "flat":
        e = f.derived[0]
        out["side"] = f"'{e.name.decode('utf-8', errors='replace')}' {how(e.role)}"
        for r, k in ((ROLE_PRICE, "price"), (ROLE_QTY, "quantity")):
            i, c = by_role[r]
            out[k] = f"'{f.names[i]}' {how(c.role)}"
        if ROLE_SNAPSHOT in by_role:
            i, c = by_role[ROLE_SNAPSHOT]
            out["snapshot flag"] = f"'{f.names[i]}' {how(c.role)}"
        else:
            out["snapshot flag"] = "none stated" if flags & BOOK_NO_SNAPSHOT else "none found"
    else:  # a wide snapshot table: the level columns by their names
        out["levels"] = f"{len(f.derived)} level columns " + ("found" if f.derived[0].role & ROLE_FOUND else "stated")
    return out


def _table_columns_info(f: _File, stored: list[dict[str, Any]]) -> list[dict[str, Any]]:
    """Column descriptions of the table ``read`` returns from a book file, in its order. Columns rebuilt from the
    book (the side of an update table, the level columns of a wide one) say what they are rebuilt from and have no
    ``compressed_bytes`` of their own; ``stored_columns`` has those."""
    by = {c["name"]: c for c in stored}
    entries: list[tuple[int, dict[str, Any]]] = []
    for i in range(f.ncolumns):
        if not f.sc.columns[i].role & ROLE_HIDDEN:
            entries.append((int(f.sc.columns[i].position), by[f.names[i]]))
    for e in f.derived:
        name = e.name.decode("utf-8", errors="replace")
        if e.role & ROLE_MASK == ROLE_SIDE:
            d = {"name": name, "type": T.logical_of(e.logical)[0], "storage": "group", "decimals": None,
                 "nullable": False, "exceptions": False, "level": "level", "predictor": None, "refers_to": [],
                 "context": None, "stored_as": "group counts", "compressed_bytes": None, "role": "side"}
        else:
            src = by[f.names[e.column]]
            d = {**src, "name": name, "stored_as": src["name"], "side": "ask" if e.group else "bid",
                 "depth_index": int(e.level), "compressed_bytes": None, "nullable": e.missing == AURA_MISSING_NULL,
                 "role": "level value"}
        entries.append((int(e.position), d))
    return [d for _, d in sorted(entries, key=lambda x: x[0])]


def _value_of(v: Any) -> Any:
    return int(v.i) if v.kind == AURA_V_INT else int(v.u) if v.kind == AURA_V_UINT else float(v.f)


def info(source: str | os.PathLike[str] | bytes | bytearray | memoryview) -> dict[str, Any]:
    """Describe a file without decoding it.

    Returns ``rows``, ``columns`` (name, original ``type``, physical ``storage``, ``decimals`` (the scale of
    the integers ``read(as_float=False)`` gives), ``nullable``, chosen ``predictor``, what it ``refers_to``
    and its ``compressed_bytes``), ``blocks``, ``block_size``, the time column (the column ``start``/``end``
    filter on: unless the writer was told, the first timestamp column) and its ``time_range``, user
    ``metadata`` and, for order books, ``levels``. ``file_bytes`` is the whole file; ``overhead_bytes`` is
    the part that belongs to no column (header, block directory, row counts, order-book seeds).

    For a file written with ``write_book`` or a wide snapshot table stored as a book, ``columns`` lists
    the table that ``read`` returns; columns rebuilt from the book (the side, the per-level columns) name
    the stored column they come from in ``stored_as`` and have ``compressed_bytes`` None.
    ``stored_columns`` lists what is stored, with sizes that add up to ``file_bytes - overhead_bytes``.
    ``book_note`` (only when there is one) says when no row of a book removes a level or the book ends crossed.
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
            scale = int(sl.logical.dec_scale if sl.logical.type == T.T_DECIMAL else sl.scale)
            refs = [f.names[r] for r in (sl.ref_a, sl.ref_b) if r < f.ncolumns]
            cols.append({
                "name": f.names[i],
                "type": f.logical(i)[0],
                "storage": name(1, int(sl.phys_kind)).decode(),
                "decimals": None if scale == 255 or sl.phys_kind not in (AURA_KIND_INT64, AURA_KIND_FLOAT64)
                or (sl.phys_kind == AURA_KIND_INT64 and scale == 0) else scale,
                "nullable": bool(sl.column_flags & AURA_COL_NULLABLE),
                "exceptions": bool(sl.column_flags & AURA_COL_EXCEPTIONS),
                "level": "message" if sl.axis == 0 else "level",
                "predictor": name(2, int(sl.pred_op)).decode(),
                "refers_to": refs,
                "context": name(3, int(sl.ctx_mode)).decode(),
                "compressed_bytes": int(sizes[i]),
                "role": _ROLE_NAMES.get(sl.role & ROLE_MASK),
            })
        flat_book = f.layout == "flat"
        stored = cols
        if f.derived:
            cols = _table_columns_info(f, cols)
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
        p, n = c_void_p(), c_uint32()
        out["notes_ok"] = lib.aura_file_notes(f.ptr, byref(p), byref(n)) == 0  # False: the notes area is damaged
        out["notes"] = ctypes.string_at(p, n.value).decode("utf-8", errors="replace")
        out["description"] = None
        if out["notes_ok"] and lib.aura_file_note(f.ptr, b"description", byref(p), byref(n)) == 0:
            out["description"] = ctypes.string_at(p, n.value).decode("utf-8", errors="replace")
        if out["notes_ok"] and lib.aura_file_note(f.ptr, b"book", byref(p), byref(n)) == 0:
            out["book_note"] = ctypes.string_at(p, n.value).decode("utf-8", errors="replace")
        out["overhead_bytes"] = out["file_bytes"] - sum(int(sizes[i]) for i in range(f.ncolumns))
        if f.ngroups > 0:
            out["messages"] = int(fi.rows)
            out["levels"] = int(fi.level_rows)
            out["book_layout"] = f.layout
            out["stored_columns"] = stored
        if f.derived:
            out["book_roles"] = _book_roles(f)
        att = _attachments_list(f)
        if att:
            out["attachments"] = att
        kcols = [f.names[i] for i in f.order() if f.sc.columns[i].column_flags & AURA_COL_KEY_STATS]
        if kcols:
            out["key_columns"] = kcols
        # Names kept for older callers
        out["parent_rows"], out["child_rows"], out["num_blocks"] = int(fi.rows), int(fi.level_rows), int(fi.blocks)
        return out


def ohlcv(
    source: str | os.PathLike[str] | bytes | bytearray | memoryview,
    interval: int | str,
    *,
    price: str,
    qty: str | None = None,
    ts: str | None = None,
    start: Any = None,
    end: Any = None,
    where: Mapping[str, Any] | None = None,
    as_arrow: bool = False,
    as_float: bool = True,
    threads: int = 0,
    verify_crc: bool = True,
) -> Any:
    """Synthesize OHLCV bars directly from an Aura trade file at any arbitrary ``interval``.

    Only ``(ts, price[, qty])`` and any predictor/filter dependencies are decoded; blocks outside
    ``[start, end]`` or excluded by Format 1.2 key statistics are skipped, and surviving blocks are
    decoded and folded in parallel inside the C core.

    Parameters
    ----------
    interval:   bar width as a duration string (``"100ms"``, ``"1s"``, ``"5s"``, ``"1m"``, ``"7m"``,
                ``"4h"``, ``"1d"``, ``"1w"``) or a positive integer in the time column's native unit.
    price:      price column name (required).
    qty:        quantity/volume column name (optional; omitted => ``volume`` is all 0).
    ts:         override time column name (default: the file's indexed time column).
    start,end:  inclusive time window on the file's indexed time column (same types as :func:`read`).
    where:      row equality/membership filter dict (same syntax as :func:`read`).
    as_arrow:   return a ``pyarrow.Table`` instead of a dict of NumPy arrays.
    as_float:   ``True`` (default) returns ``float64`` OHLCV; ``False`` returns exact unscaled ``int64``
                ticks when the stored price (and quantity) columns support them (else ``float64``).
    threads:    worker threads (``0`` = automatic).
    verify_crc: verify every decoded block's CRC-32 checksum.
    """
    nthreads = _check_threads(threads)
    if not isinstance(price, str) or not price:
        raise ValueError("price must be a non-empty column name")
    if qty is not None and (not isinstance(qty, str) or not qty):
        raise ValueError("qty must be None or a non-empty column name")
    if ts is not None and (not isinstance(ts, str) or not ts):
        raise ValueError("ts must be None or a non-empty column name")
    if where is not None and not isinstance(where, Mapping):
        raise TypeError("where must be a mapping {column_name: value_or_values}")

    keep: list[Any] = []
    o = AuraOhlcvOptionsC()
    b_price = price.encode("utf-8")
    keep.append(b_price)
    o.price_column = b_price
    if qty is not None:
        b_qty = qty.encode("utf-8")
        keep.append(b_qty)
        o.qty_column = b_qty
    if ts is not None:
        b_ts = ts.encode("utf-8")
        keep.append(b_ts)
        o.ts_column = b_ts
    if isinstance(interval, bool):
        raise TypeError("interval must be an int or duration string, not bool")
    if isinstance(interval, (int, np.integer)):
        o.interval = int(interval)
    elif isinstance(interval, str):
        b_iv = interval.encode("utf-8")
        keep.append(b_iv)
        o.interval_text = b_iv
    else:
        raise TypeError(f"interval must be an int or duration string, got {type(interval).__name__}")
    for field, val in (("start", start), ("end", end)):
        v = _time_value(val, f"{field}=", keep)
        if v is not None:
            keep.append(v)
            setattr(o, field, ctypes.pointer(v))
    if where:
        preds = _predicates(where, keep)
        o.where, o.nwhere = preds, len(where)
    o.out_flags = 0 if as_float else AURA_OUT_TICKS
    o.nthreads = nthreads
    o.verify_crc = int(verify_crc)

    if as_arrow and pa is None:
        raise ImportError("pyarrow is required when as_arrow=True")

    with _File(source, False) as f:
        ptr = POINTER(AuraOhlcvC)()
        rc = f.lib.aura_ohlcv(f.ptr, byref(o), byref(ptr))
        if rc != 0:
            raise _read_error(rc)
        try:
            r = ptr.contents
            n = int(r.bars)
            ts_logical, _ = T.logical_of(r.ts_type)
            ts_raw = np.array(np.ctypeslib.as_array(r.ts, shape=(n,)), copy=True) if n else np.empty(0, dtype=np.int64)
            cnt_arr = np.array(np.ctypeslib.as_array(r.count, shape=(n,)), copy=True) if n else np.empty(0, dtype=np.int64)
            is_ticks = bool(r.is_ticks)
            c_vt = c_int64 if is_ticks else ctypes.c_double
            np_vt = np.int64 if is_ticks else np.float64

            def take(vp: int | None) -> np.ndarray:
                if n == 0 or not vp:
                    return np.empty(0, dtype=np_vt)
                return np.array(np.ctypeslib.as_array(ctypes.cast(vp, POINTER(c_vt)), shape=(n,)), copy=True)

            cols = {
                "open": take(r.open),
                "high": take(r.high),
                "low": take(r.low),
                "close": take(r.close),
                "volume": take(r.volume),
                "count": cnt_arr,
            }
        finally:
            f.lib.aura_ohlcv_free(ptr)

    if as_arrow:
        pa_ts_t = T.arrow_type(ts_logical)
        if pa.types.is_int32(pa_ts_t) or pa.types.is_date32(pa_ts_t) or pa.types.is_time32(pa_ts_t):
            ts_pa = pa.array(ts_raw.astype(np.int32), type=pa.int32()).cast(pa_ts_t)
        elif pa.types.is_int8(pa_ts_t) or pa.types.is_int16(pa_ts_t) or pa.types.is_unsigned_integer(pa_ts_t):
            ts_pa = pa.array(ts_raw.astype(T.numpy_dtype(ts_logical)), type=pa_ts_t)
        elif pa_ts_t == pa.int64():
            ts_pa = pa.array(ts_raw, type=pa.int64())
        else:
            ts_pa = pa.Array.from_buffers(pa_ts_t, len(ts_raw), [None, pa.py_buffer(ts_raw)])
        pa_vt = pa.int64() if is_ticks else pa.float64()
        return pa.table({
            "ts": ts_pa,
            "open": pa.array(cols["open"], type=pa_vt),
            "high": pa.array(cols["high"], type=pa_vt),
            "low": pa.array(cols["low"], type=pa_vt),
            "close": pa.array(cols["close"], type=pa_vt),
            "volume": pa.array(cols["volume"], type=pa_vt),
            "count": pa.array(cols["count"], type=pa.int64()),
        })

    np_ts_dt = T.numpy_dtype(ts_logical)
    if np_ts_dt is not None:
        if np_ts_dt.kind in ("M", "m"):
            ts_np = ts_raw.view(np_ts_dt)
        else:
            ts_np = ts_raw.astype(np_ts_dt, copy=False)
    else:
        ts_np = ts_raw
    return {"ts": ts_np, **cols}


from .polars import read_polars, scan_polars  # noqa: E402, F401
from .port import canonical_content_hash, port, revert  # noqa: E402, F401
from .content_hash import content_hash  # noqa: E402, F401
