"""Logical column types: Python and Arrow objects to the core's typed columns, and back.

A column is described by an Arrow-style type string such as ``int32``, ``timestamp[ns, tz=UTC]`` or
``decimal128(18, 4)``; ``spec`` turns it into the core's ``AuraLogical`` (stored in the file's column
descriptions) and ``logical_of`` turns a stored ``AuraLogical`` back into the string. How a column is stored
is the core's decision.
"""

from __future__ import annotations

import functools
import re
from dataclasses import dataclass
from typing import Any

import numpy as np

from ._core import AuraLogicalC


_INT_TYPES = {"int8", "int16", "int32", "int64", "uint8", "uint16", "uint32", "uint64"}
_STRINGY = {"string", "large_string", "binary", "large_binary"}
_UNIT_SECONDS = {"s": 1, "ms": 10**3, "us": 10**6, "ns": 10**9}

try:  # pyarrow is optional
    import pyarrow as pa
    import pyarrow.compute as pc
except ImportError:  # pragma: no cover - exercised only without pyarrow
    pa = None  # type: ignore[assignment]
    pc = None  # type: ignore[assignment]


class AuraTypeError(TypeError):
    """A column has a type Aura cannot store without losing information."""


# --------------------------------------------------------------------------------------------------
# Type strings
# --------------------------------------------------------------------------------------------------

_RE_PARAM = re.compile(r"^([a-z0-9_]+)\[(.*)\]$")
_RE_DECIMAL = re.compile(r"^decimal(32|64|128|256)?\((\d+),\s*(-?\d+)\)$")
_RE_DICT = re.compile(r"^dictionary<values=(.+), indices=([a-z0-9]+), ordered=([01])>$")


def _memo(fn: Any) -> Any:
    """Cache a pure function of a type string: reads parse the same few strings for every column of
    every call (a measurable share of the latency of small reads)."""
    cached = functools.lru_cache(maxsize=4096)(fn)

    @functools.wraps(fn)
    def call(logical: Any) -> Any:
        return cached(logical) if type(logical) is str else fn(logical)

    return call


@_memo
def base_type(logical: str) -> str:
    """`timestamp[ns, tz=UTC]` -> `timestamp`, `decimal128(18, 4)` -> `decimal`, `int32` -> `int32`."""
    if logical.startswith("decimal"):
        return "decimal"
    if logical.startswith("dictionary<"):
        return "dictionary"
    m = _RE_PARAM.match(logical)
    return m.group(1) if m else logical


@_memo
def time_unit(logical: str) -> str | None:
    """Unit of a timestamp / duration / time type string, else None."""
    m = _RE_PARAM.match(logical)
    if not m or m.group(1) not in ("timestamp", "duration", "time32", "time64"):
        return None
    return m.group(2).split(",")[0].strip()


@_memo
def decimal_params(logical: str) -> tuple[int, int, int]:
    """(bit width, precision, scale) of a decimal type string."""
    m = _RE_DECIMAL.match(logical)
    if not m:
        raise ValueError(f"not a decimal type: {logical!r}")
    return int(m.group(1) or 128), int(m.group(2)), int(m.group(3))


@_memo
def dict_value_type(logical: str) -> str:
    m = _RE_DICT.match(logical)
    return m.group(1) if m else logical


@_memo
def numpy_dtype(logical: str) -> np.dtype | None:
    """NumPy dtype a column of this logical type is returned as (None = object array)."""
    b = base_type(logical)
    if b in _INT_TYPES:
        return np.dtype(b)
    if b == "bool":
        return np.dtype(np.bool_)
    if b == "halffloat":
        return np.dtype(np.float16)
    if b == "float":
        return np.dtype(np.float32)
    if b in ("double", "decimal"):
        return np.dtype(np.float64)
    if b == "timestamp":
        return np.dtype(f"datetime64[{time_unit(logical)}]")
    if b == "duration":
        return np.dtype(f"timedelta64[{time_unit(logical)}]")
    if b == "date32":
        return np.dtype("datetime64[D]")
    if b == "date64":
        return np.dtype("datetime64[ms]")
    if b in ("time32", "time64"):
        return np.dtype(np.int64)
    if b == "fixed_size_binary" and logical == "fixed_size_binary[16]":
        return np.dtype(np.uint8)  # shape (n, 16)
    return None


@_memo
def arrow_type(logical: str) -> Any:
    """pyarrow DataType for a logical type string."""
    simple = {
        "bool": pa.bool_, "int8": pa.int8, "int16": pa.int16, "int32": pa.int32, "int64": pa.int64,
        "uint8": pa.uint8, "uint16": pa.uint16, "uint32": pa.uint32, "uint64": pa.uint64,
        "halffloat": pa.float16, "float": pa.float32, "double": pa.float64,
        "string": pa.string, "large_string": pa.large_string,
        "binary": pa.binary, "large_binary": pa.large_binary, "null": pa.null,
    }
    if logical in simple:
        return simple[logical]()
    m = _RE_DECIMAL.match(logical)
    if m:
        bits, prec, scale = decimal_params(logical)
        if bits in (32, 64) and hasattr(pa, f"decimal{bits}"):
            return getattr(pa, f"decimal{bits}")(prec, scale)
        return pa.decimal256(prec, scale) if bits == 256 else pa.decimal128(prec, scale)
    m = _RE_DICT.match(logical)
    if m:
        return pa.dictionary(arrow_type(m.group(2)), arrow_type(m.group(1)), ordered=m.group(3) == "1")
    m = _RE_PARAM.match(logical)
    if m:
        name, arg = m.group(1), m.group(2)
        if name == "timestamp":
            parts = [p.strip() for p in arg.split(",", 1)]
            tz = parts[1][3:] if len(parts) > 1 and parts[1].startswith("tz=") else None
            return pa.timestamp(parts[0], tz=tz)
        if name == "duration":
            return pa.duration(arg)
        if name == "date32":
            return pa.date32()
        if name == "date64":
            return pa.date64()
        if name == "time32":
            return pa.time32(arg)
        if name == "time64":
            return pa.time64(arg)
        if name == "fixed_size_binary":
            return pa.binary(int(arg))
    raise ValueError(f"unknown Aura logical type {logical!r}")


@_memo
def outer_type(s: str) -> Any:
    """Arrow type for an `outer` type string."""
    if s == "uuid":
        return pa.uuid()
    if s == "string_view":
        return pa.string_view()
    if s == "binary_view":
        return pa.binary_view()
    return arrow_type(s)


def _arrow_type_string(t: Any) -> str:
    """Canonical type string for a pyarrow type (views are stored as their plain equivalents)."""
    if pa.types.is_dictionary(t):
        return (f"dictionary<values={_arrow_type_string(t.value_type)}, "
                f"indices={t.index_type}, ordered={int(bool(t.ordered))}>")
    s = str(t)
    return {"string_view": "string", "binary_view": "binary", "float16": "halffloat"}.get(s, s)


# --------------------------------------------------------------------------------------------------
# Normalised input column
# --------------------------------------------------------------------------------------------------

@dataclass
class Column:
    """One input column reduced to plain NumPy plus its logical type.

    values: ndarray in the column's natural dtype (nulls hold arbitrary filler), or for strings a tuple
            (ids int32, dict_offsets int64[count + 1], dict_bytes uint8) with ids local to this batch.
    nulls:  bool ndarray (True = null) or None when the column has no nulls.
    """

    name: str
    logical: str
    values: Any
    nulls: np.ndarray | None
    outer: str | None = None  # Arrow type to cast back to on read when `logical` is its plain equivalent
    hi: np.ndarray | None = None  # decimals: high 64-bit words when some value does not fit int64

    def __len__(self) -> int:
        v = self.values
        if isinstance(v, Text):
            return len(v.offs) - 1
        if isinstance(v, tuple):
            return len(v[0])
        return len(v) // 16 if self.logical == "fixed_size_binary[16]" and v.ndim == 1 else len(v)


class Text:
    """An Arrow string or binary array as it is: its offsets (int32 or int64, rows + 1 of them) and its bytes,
    which the core takes directly. The core finds the distinct values itself, with one compare for a row that
    repeats the row before; Arrow's dictionary_encode of the same column cost about 170 instructions a row."""

    __slots__ = ("offs", "data")

    def __init__(self, offs: np.ndarray, data: np.ndarray) -> None:
        self.offs, self.data = offs, data


def _text_plain(arr: Any) -> Text | None:
    bufs = arr.buffers()
    if len(arr) == 0 or bufs[1] is None:
        return None
    big = pa.types.is_large_string(arr.type) or pa.types.is_large_binary(arr.type)
    dt = np.dtype(np.int64 if big else np.int32)
    offs = np.frombuffer(bufs[1], dtype=dt, count=len(arr) + 1, offset=arr.offset * dt.itemsize)
    data = np.frombuffer(bufs[2], dtype=np.uint8) if bufs[2] is not None and bufs[2].size else np.zeros(0, np.uint8)
    return Text(offs, data)


def _string_parts(arr: Any) -> tuple[np.ndarray, np.ndarray, np.ndarray]:
    """Arrow string/binary array -> (ids int32, dict offsets int64, dict bytes uint8), batch-local ids."""
    t = arr.type
    if pa.types.is_dictionary(t):
        enc = arr
        vt = t.value_type
    else:
        if pa.types.is_string_view(t) or pa.types.is_binary_view(t):
            arr = arr.cast(pa.large_string() if pa.types.is_string_view(t) else pa.large_binary())
        enc = arr.dictionary_encode()
        vt = arr.type
    d = enc.dictionary
    if pa.types.is_string_view(vt) or pa.types.is_binary_view(vt):
        d = d.cast(pa.large_binary())
    if d.null_count:
        raise AuraTypeError("dictionary with null entries is not supported; use null indices instead")
    is_large = pa.types.is_large_string(d.type) or pa.types.is_large_binary(d.type)
    bufs = d.buffers()
    off_dt = np.int64 if is_large else np.int32
    offs = np.frombuffer(bufs[1], dtype=off_dt, count=len(d) + 1, offset=d.offset * np.dtype(off_dt).itemsize) \
        if len(d) or bufs[1] is not None else np.zeros(1, dtype=off_dt)
    offs = offs.astype(np.int64)
    data = np.frombuffer(bufs[2], dtype=np.uint8) if bufs[2] is not None else np.zeros(0, np.uint8)
    data = np.ascontiguousarray(data[int(offs[0]):int(offs[-1])])
    offs = np.ascontiguousarray(offs - offs[0])
    idx = enc.indices
    ids = np.asarray(idx.fill_null(0) if idx.null_count else idx).astype(np.int32, copy=False)
    return np.ascontiguousarray(ids), offs, data


def _from_arrow(name: str, col: Any) -> Column:
    if isinstance(col, pa.ChunkedArray):
        col = col.combine_chunks() if col.num_chunks != 1 else col.chunk(0)
    t = col.type
    if isinstance(t, pa.BaseExtensionType):
        if t.extension_name == "arrow.uuid":  # uuid.UUID objects: their 16 bytes, read back as UUIDs with Arrow
            inner = _from_arrow(name, col.storage)
            inner.outer = "uuid"
            return inner
        raise AuraTypeError(
            f"column {name!r} has the Arrow extension type {t.extension_name!r}; store its storage array "
            f"({t.storage_type}) instead"
        )
    nulls = None
    if col.null_count:
        nulls = np.asarray(pc.is_null(col).to_numpy(zero_copy_only=False), dtype=np.bool_)
    logical = _arrow_type_string(t)
    types = pa.types

    if types.is_null(t):
        return Column(name, "null", np.zeros(len(col), np.uint8), np.ones(len(col), np.bool_))
    if types.is_boolean(t):
        v = col.fill_null(False) if nulls is not None else col
        return Column(name, logical, np.asarray(v.to_numpy(zero_copy_only=False), dtype=np.uint8), nulls)
    if types.is_integer(t) or types.is_floating(t):
        v = col.fill_null(0) if nulls is not None else col
        return Column(name, logical, np.ascontiguousarray(v.to_numpy(zero_copy_only=False)), nulls)
    if types.is_timestamp(t) or types.is_duration(t) or types.is_time64(t) or types.is_date64(t):
        v = col.cast(pa.int64())
        v = v.fill_null(0) if nulls is not None else v
        return Column(name, logical, np.ascontiguousarray(v.to_numpy(zero_copy_only=False)), nulls)
    if types.is_date32(t) or types.is_time32(t):
        v = col.cast(pa.int32())
        v = v.fill_null(0) if nulls is not None else v
        return Column(name, logical, np.ascontiguousarray(v.to_numpy(zero_copy_only=False)).astype(np.int64), nulls)
    if types.is_decimal(t):
        if t.scale < 0 or t.scale > 18:
            raise AuraTypeError(f"column {name!r}: {t} has a scale outside 0..18, which Aura cannot store")
        if t.byte_width < 16:  # decimal32 / decimal64: widen, the logical type keeps the original width
            col = col.cast(pa.decimal128(t.precision, t.scale))
        width = col.type.byte_width // 8
        raw = np.frombuffer(col.buffers()[1], dtype=np.int64).reshape(-1, width)[col.offset:col.offset + len(col)]
        lo = np.ascontiguousarray(raw[:, 0])
        hi = np.ascontiguousarray(raw[:, 1]) if width > 1 else lo >> 63
        fits128 = np.ones(len(col), np.bool_)
        for w in range(2, width):  # decimal256: the words above the second must be its sign
            fits128 &= raw[:, w] == (hi >> 63)
        if nulls is not None:
            fits128 |= nulls
            lo = np.where(nulls, 0, lo)
            hi = np.where(nulls, 0, hi)
        if not fits128.all():
            bad = int(np.flatnonzero(~fits128)[0])
            raise AuraTypeError(
                f"column {name!r}: {t} value at row {bad} does not fit in 128 bits; "
                "cast the column to a narrower decimal or string first"
            )
        # values beyond int64 are kept exactly as exceptions (AURA_COL_EXCEPTIONS) with their high words
        wide = bool((hi != (lo >> 63)).any())
        return Column(name, logical, lo, nulls, hi=hi if wide else None)
    if types.is_fixed_size_binary(t) and t.byte_width == 16:
        v = col.fill_null(b"\x00" * 16) if nulls is not None else col
        raw = np.frombuffer(v.buffers()[1], dtype=np.uint8)[v.offset * 16:(v.offset + len(v)) * 16]
        return Column(name, logical, np.ascontiguousarray(raw), nulls)
    if types.is_fixed_size_binary(t):
        return Column(name, logical, _string_parts(col.cast(pa.binary())), nulls)
    if (types.is_string(t) or types.is_large_string(t) or types.is_binary(t) or types.is_large_binary(t)
            or types.is_string_view(t) or types.is_binary_view(t)):
        view = str(t) if (types.is_string_view(t) or types.is_binary_view(t)) else None
        plain = None if view else _text_plain(col)
        return Column(name, logical, plain if plain is not None else _string_parts(col), nulls, view)
    if types.is_dictionary(t):
        vt = t.value_type
        if not (types.is_string(vt) or types.is_large_string(vt) or types.is_binary(vt) or types.is_large_binary(vt)):
            dec = _from_arrow(name, col.dictionary_decode())  # numeric dictionaries are stored decoded
            dec.outer = _arrow_type_string(t)
            return dec
        return Column(name, logical, _string_parts(col), nulls)
    hint = "flatten it first (pyarrow: table.flatten())" if types.is_struct(t) else \
        "store it as separate columns or serialise it to a string/binary column"
    raise AuraTypeError(f"column {name!r} has type {t}; Aura stores flat scalar columns only - {hint}")


def _strings_from_numpy(name: str, arr: np.ndarray, nulls: np.ndarray | None) -> Column:
    """Object / unicode / bytes NumPy array -> string column without pyarrow."""
    items = arr.tolist()
    if nulls is None and any(x is None for x in items):
        nulls = np.fromiter((x is None for x in items), dtype=np.bool_, count=len(items))
    is_bytes = any(isinstance(x, (bytes, bytearray)) for x in items)
    table: dict[Any, int] = {}
    ids = np.empty(len(items), dtype=np.int32)
    parts: list[bytes] = []
    for i, x in enumerate(items):
        if x is None:
            ids[i] = 0
            continue
        if not isinstance(x, (str, bytes, bytearray)):
            raise AuraTypeError(
                f"column {name!r} mixes {type(x).__name__} with text at row {i}; "
                "convert the column to one type (e.g. all str) before writing"
            )
        if isinstance(x, (bytes, bytearray)) != is_bytes:
            raise AuraTypeError(f"column {name!r} mixes str and bytes values (row {i})")
        j = table.get(x)
        if j is None:
            j = table[x] = len(parts)
            parts.append(bytes(x) if is_bytes else x.encode("utf-8"))
        ids[i] = j
    offs = np.zeros(len(parts) + 1, dtype=np.int64)
    np.cumsum([len(p) for p in parts], out=offs[1:])
    data = np.frombuffer(b"".join(parts), dtype=np.uint8)
    return Column(name, "binary" if is_bytes else "string", (ids, offs, np.ascontiguousarray(data)), nulls)


def _from_numpy(name: str, col: Any) -> Column:
    nulls = None
    if isinstance(col, np.ma.MaskedArray):
        m = np.ma.getmaskarray(col)
        nulls = np.ascontiguousarray(m) if m.any() else None
        col = np.ma.getdata(col)
    arr = np.asarray(col)
    k = arr.dtype.kind
    if arr.ndim == 2 and arr.dtype == np.uint8 and arr.shape[1] == 16:
        return Column(name, "fixed_size_binary[16]", np.ascontiguousarray(arr).reshape(-1), nulls)
    if arr.ndim != 1:
        raise AuraTypeError(
            f"column {name!r} has shape {arr.shape}; a column must be 1-dimensional "
            "(only an (n, 16) uint8 array is accepted, as 16-byte ids)"
        )
    if arr.dtype == np.dtype("V16"):
        return Column(name, "fixed_size_binary[16]", np.ascontiguousarray(arr).view(np.uint8), nulls)
    if k == "b":
        return Column(name, "bool", np.ascontiguousarray(arr).view(np.uint8), nulls)
    if k in "iu":
        return Column(name, arr.dtype.name, np.ascontiguousarray(arr), nulls)
    if k == "f":
        if arr.dtype.itemsize > 8:
            raise AuraTypeError(f"column {name!r}: {arr.dtype} (extended precision) is not supported; cast to float64")
        names = {2: "halffloat", 4: "float", 8: "double"}
        return Column(name, names[arr.dtype.itemsize], np.ascontiguousarray(arr), nulls)
    if k in "Mm":
        unit = np.datetime_data(arr.dtype)[0]
        nat = np.isnat(arr)
        if nat.any():
            nulls = nat if nulls is None else (nulls | nat)
        ints = np.ascontiguousarray(arr).view(np.int64)
        if nulls is not None:
            ints = np.where(nulls, 0, ints)
        if k == "M" and unit == "D":
            return Column(name, "date32[day]", ints, nulls)
        if unit not in _UNIT_SECONDS:
            raise AuraTypeError(
                f"column {name!r}: {arr.dtype} is not supported; use a unit of s, ms, us or ns "
                f"(e.g. arr.astype('{'datetime64' if k == 'M' else 'timedelta64'}[s]'))"
            )
        return Column(name, f"{'timestamp' if k == 'M' else 'duration'}[{unit}]", ints, nulls)
    if k in "USO":
        if pa is not None:
            try:
                a = pa.array(arr.tolist() if k != "O" else arr, mask=nulls)
            except (pa.ArrowInvalid, pa.ArrowTypeError) as e:
                raise AuraTypeError(
                    f"column {name!r} holds mixed or unsupported Python objects ({e}); "
                    "convert it to one type (e.g. all str) before writing"
                ) from None
            return _from_arrow(name, a)  # text, bytes, or an object array of numbers / datetimes / decimals
        return _strings_from_numpy(name, arr, nulls)
    raise AuraTypeError(f"column {name!r} has unsupported dtype {arr.dtype}")


def normalize(name: str, col: Any) -> Column:
    """Any supported column object -> Column."""
    if isinstance(col, Column):
        return col
    if pa is not None and isinstance(col, (pa.Array, pa.ChunkedArray)):
        return _from_arrow(name, col)
    if hasattr(col, "to_arrow") and callable(col.to_arrow) and pa is not None:  # polars Series
        return _from_arrow(name, col.to_arrow())
    if type(col).__module__.split(".")[0] == "pandas":
        if pa is not None:
            return _from_arrow(name, pa.Array.from_pandas(col))
        return _from_numpy(name, col.to_numpy())
    if isinstance(col, (list, tuple)):
        if pa is not None:
            try:
                return _from_arrow(name, pa.array(col))
            except OverflowError:
                ints = [v for v in col if v is not None]
                if ints and all(type(v) is int for v in ints) and 0 <= min(ints) and max(ints) < 2**64:
                    return _from_arrow(name, pa.array(col, type=pa.uint64()))
                raise AuraTypeError(
                    f"column {name!r} holds an integer outside the 64-bit range (int64, or uint64 when no value "
                    "is negative); store such numbers as text"
                ) from None
            except (pa.ArrowInvalid, pa.ArrowTypeError) as e:
                raise AuraTypeError(
                    f"column {name!r}: could not infer one type for the list ({e}); "
                    "pass a NumPy or Arrow array with an explicit type"
                ) from None
        return _from_numpy(name, np.asarray(col))
    return _from_numpy(name, col)


def table_columns(data: Any) -> dict[str, Any]:
    """Table-like object -> ordered {name: column object}."""
    if pa is not None and isinstance(data, (pa.Table, pa.RecordBatch)):
        names = data.schema.names
        _check_names(names)
        return {n: data.column(i) for i, n in enumerate(names)}
    if isinstance(data, dict) or hasattr(data, "keys") and hasattr(data, "__getitem__") \
            and not hasattr(data, "columns"):
        out = {}
        for k in data.keys():
            if not isinstance(k, str):
                raise AuraTypeError(f"column names must be str, got {type(k).__name__}: {k!r}")
            out[k] = data[k]
        return out
    mod = type(data).__module__.split(".")[0]
    if mod == "polars" and hasattr(data, "to_arrow"):
        return table_columns(data.to_arrow())
    if mod == "pandas" and hasattr(data, "columns"):
        names = [str(c) for c in data.columns]
        _check_names(names)
        if pa is not None:
            return table_columns(pa.Table.from_pandas(data, preserve_index=False))
        return {str(c): data[c] for c in data.columns}
    if isinstance(data, np.ndarray) and data.dtype.names:
        return {n: data[n] for n in data.dtype.names}
    if isinstance(data, (list, tuple)) and data and isinstance(data[0], dict):
        # every key of every row, in first-seen order; a row without a key has a null there
        keys: dict[Any, None] = {}
        for i, row in enumerate(data):
            if not isinstance(row, dict):
                raise AuraTypeError(f"row {i} is a {type(row).__name__}, not a dict; every row must be a dict")
            keys.update(dict.fromkeys(row))
        return {k: [row.get(k) for row in data] for k in keys}
    raise AuraTypeError(
        f"cannot write a {type(data).__module__}.{type(data).__name__}; pass a dict of arrays, "
        "a pyarrow Table/RecordBatch, a pandas or polars DataFrame, a NumPy structured array, "
        "or a list of row dicts"
    )


def not_null_names(data: Any) -> set[str]:
    """The columns of a table-like object that its schema declares not null (Arrow fields with nullable=False)."""
    if pa is not None and isinstance(data, (pa.Table, pa.RecordBatch)):
        return {f.name for f in data.schema if not f.nullable}
    return set()


def _arrow_type_spec(name: str, t: Any) -> AuraLogicalC:
    """Arrow DataType -> AuraLogicalC without touching array buffers (matches _from_arrow)."""
    outer = None
    if isinstance(t, pa.BaseExtensionType):
        if t.extension_name != "arrow.uuid":
            raise AuraTypeError(
                f"column {name!r} has the Arrow extension type {t.extension_name!r}; store its storage array "
                f"({t.storage_type}) instead"
            )
        t, outer = t.storage_type, "uuid"
    elif pa.types.is_string_view(t) or pa.types.is_binary_view(t):
        outer = str(t)
    elif pa.types.is_dictionary(t):
        vt = t.value_type
        if not (pa.types.is_string(vt) or pa.types.is_large_string(vt) or pa.types.is_binary(vt) or pa.types.is_large_binary(vt)):
            outer, t = _arrow_type_string(t), vt
    if pa.types.is_decimal(t) and (t.scale < 0 or t.scale > 18):
        raise AuraTypeError(f"column {name!r}: {t} has a scale outside 0..18, which Aura cannot store")
    if isinstance(t, pa.BaseExtensionType) or pa.types.is_nested(t):
        hint = "flatten it first (pyarrow: table.flatten())" if pa.types.is_struct(t) else \
            "store it as separate columns or serialise it to a string/binary column"
        raise AuraTypeError(f"column {name!r} has type {t}; Aura stores flat scalar columns only - {hint}")
    try:
        return spec(_arrow_type_string(t), outer)
    except AuraTypeError:
        raise AuraTypeError(
            f"column {name!r} has type {t}; Aura stores flat scalar columns only - "
            "store it as separate columns or serialise it to a string/binary column"
        ) from None


def arrow_batch_info(data: Any) -> tuple[list[str], list[AuraLogicalC], set[str], int, Any] | None:
    """Zero-copy schema + row count for Arrow Table/RecordBatch (or dict of Arrow arrays), plus an optional batch
    iterator when any column has multiple chunks (so callers never combine a huge chunked table before checking)."""
    if pa is None:
        return None
    if isinstance(data, (pa.Table, pa.RecordBatch)):
        names = data.schema.names
        _check_names(names)
        types = [_arrow_type_spec(f.name, f.type) for f in data.schema]
        nn = {f.name for f in data.schema if not f.nullable}
        rows = data.num_rows
        multi = isinstance(data, pa.Table) and rows > 0 and any(data.column(i).num_chunks > 1 for i in range(data.num_columns))
        return names, types, nn, rows, data.to_batches() if multi else None
    if isinstance(data, dict) and data and all(isinstance(v, (pa.ChunkedArray, pa.Array)) for v in data.values()):
        names = list(data.keys())
        for k in names:
            if not isinstance(k, str):
                raise AuraTypeError(f"column names must be str, got {type(k).__name__}: {k!r}")
        vals = list(data.values())
        rows = len(vals[0])
        for k, v in zip(names, vals):
            if len(v) != rows:
                raise AuraTypeError(f"columns have different lengths: {names[0]!r} has {rows} rows, {k!r} has {len(v)}")
        types = [_arrow_type_spec(k, v.type) for k, v in zip(names, vals)]
        multi = rows > 0 and any(isinstance(v, pa.ChunkedArray) and v.num_chunks > 1 for v in vals)
        return names, types, set(), rows, pa.table(data).to_batches() if multi else None
    return None


def _check_names(names: list[str]) -> None:
    seen: set[str] = set()
    for n in names:
        if n in seen:
            raise AuraTypeError(f"duplicate column name {n!r}; column names must be unique")
        seen.add(n)


# --------------------------------------------------------------------------------------------------
# Type strings <-> the core's AuraLogical
# --------------------------------------------------------------------------------------------------

# AuraType codes (csrc/aura.h)
T_NULL, T_BOOL, T_INT8, T_INT16, T_INT32, T_INT64, T_UINT8, T_UINT16, T_UINT32, T_UINT64 = range(10)
T_FLOAT16, T_FLOAT32, T_FLOAT64, T_DECIMAL, T_TIMESTAMP, T_DATE32, T_DATE64, T_TIME32, T_TIME64 = range(10, 19)
T_DURATION, T_STRING, T_BINARY, T_FIXED_BINARY, T_UUID = range(19, 24)
HOLD_PLAIN, HOLD_LARGE, HOLD_VIEW, HOLD_DICT = range(4)
_UNITS = ("s", "ms", "us", "ns")
_PLAIN = {"null": T_NULL, "bool": T_BOOL, "int8": T_INT8, "int16": T_INT16, "int32": T_INT32, "int64": T_INT64,
          "uint8": T_UINT8, "uint16": T_UINT16, "uint32": T_UINT32, "uint64": T_UINT64, "halffloat": T_FLOAT16,
          "float": T_FLOAT32, "double": T_FLOAT64, "date32": T_DATE32, "date64": T_DATE64,
          "string": T_STRING, "large_string": T_STRING, "binary": T_BINARY, "large_binary": T_BINARY}
_NAME_OF = {v: k for k, v in _PLAIN.items() if not k.startswith("large")}
_NAME_OF.update({T_DATE32: "date32[day]", T_DATE64: "date64[ms]"})


def spec(logical: str, outer: str | None = None) -> AuraLogicalC:
    """The core's description of a column of type string ``logical`` (``outer``: how Arrow held it)."""
    lg = AuraLogicalC()
    inner = logical
    m = _RE_DICT.match(logical)
    if m:  # a dictionary of text: the value type, held as a dictionary
        inner = m.group(1)
        lg.hold, lg.dict_index, lg.dict_ordered = HOLD_DICT, _PLAIN[m.group(2)], int(m.group(3))
    b = base_type(inner)
    if b in _PLAIN:
        lg.type = _PLAIN[b]
        if inner.startswith("large_") and lg.hold == HOLD_PLAIN:
            lg.hold = HOLD_LARGE
    elif b == "decimal":
        bits, prec, scale = decimal_params(inner)
        lg.type, lg.dec_width, lg.dec_precision, lg.dec_scale = T_DECIMAL, bits // 8, prec, scale
    elif b in ("timestamp", "duration", "time32", "time64"):
        lg.type = {"timestamp": T_TIMESTAMP, "duration": T_DURATION, "time32": T_TIME32, "time64": T_TIME64}[b]
        lg.unit = _UNITS.index(time_unit(inner))
        if b == "timestamp":
            arg = _RE_PARAM.match(inner).group(2)  # type: ignore[union-attr]
            tz = arg.split(",", 1)[1].strip()[3:] if "," in arg else ""
            lg.tz = tz.encode("utf-8")
    elif b == "fixed_size_binary":
        lg.type, lg.fixed_width = T_FIXED_BINARY, int(_RE_PARAM.match(inner).group(2))  # type: ignore[union-attr]
    else:
        raise AuraTypeError(f"unsupported type {logical}")
    if outer == "uuid":
        lg.type, lg.fixed_width = T_UUID, 0
    elif outer in ("string_view", "binary_view"):
        lg.hold = HOLD_VIEW
    elif outer is not None:  # a numeric dictionary, stored decoded
        m = _RE_DICT.match(outer)
        if m:
            lg.hold, lg.dict_index, lg.dict_ordered = HOLD_DICT, _PLAIN[m.group(2)], int(m.group(3))
    return lg


def logical_of(lg: Any) -> tuple[str, str | None]:
    """(type string, outer type string or None) of a stored AuraLogical: the inverse of ``spec``."""
    t = int(lg.type)
    if t == T_UUID:
        return "fixed_size_binary[16]", "uuid"
    if t == T_DECIMAL:
        w = int(lg.dec_width) * 8
        s = f"decimal{w}({int(lg.dec_precision)}, {int(lg.dec_scale)})"
    elif t in (T_TIMESTAMP, T_DURATION, T_TIME32, T_TIME64):
        unit = _UNITS[int(lg.unit)]
        name = {T_TIMESTAMP: "timestamp", T_DURATION: "duration", T_TIME32: "time32", T_TIME64: "time64"}[t]
        tz = lg.tz.decode("utf-8", errors="replace")
        s = f"timestamp[{unit}, tz={tz}]" if tz else f"{name}[{unit}]"
    elif t == T_FIXED_BINARY:
        s = f"fixed_size_binary[{int(lg.fixed_width)}]"
    else:
        s = _NAME_OF[t]
    hold = int(lg.hold)
    if hold == HOLD_LARGE:
        return "large_" + s, None
    if hold == HOLD_VIEW:
        return s, ("string_view" if t == T_STRING else "binary_view")
    if hold == HOLD_DICT:
        d = f"dictionary<values={s}, indices={_NAME_OF[int(lg.dict_index)]}, ordered={int(lg.dict_ordered)}>"
        return (d, None) if t in (T_STRING, T_BINARY) else (s, d)
    return s, None
