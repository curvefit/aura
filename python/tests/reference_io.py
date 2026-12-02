"""The table layout of the reference files (tests/reference/README.md): a JSON description and raw little-endian
buffers, so that any implementation can read a case with a JSON parser and read_exact. Used by
tools/make_reference.py (which writes the files) and test_reference.py (which holds the core to them).

A table is ``{"rows": n, "blob": "<case>/<name>.bin", "columns": [column, ...]}``; a column is
``{"name", "type": {...}, "null_count", "values": [offset, length], "validity": [offset, length] | null,
"offsets": [offset, length] | null, "offset_width": 4 | 8 | null}``, with offsets and lengths in bytes into the blob.

Canonical form (what is stored, and what a read is reduced to before it is compared): validity is an LSB-first
bitmap (1 = valid) whose unused bits are 0, absent when the column has no null; a BOOL column's values are such a
bitmap too; fixed-width values (FIXED_BINARY and UUID included) are the type's own width, all zero bytes under a
null; text is offsets (int32, or int64 for a column held with large offsets) and bytes, a null row empty; a column
held as a dictionary or a view is given as its plain values.
"""
from __future__ import annotations

import struct
from typing import Any

import numpy as np
import pyarrow as pa

WIDTH = {"int8": 1, "int16": 2, "int32": 4, "int64": 8, "uint8": 1, "uint16": 2, "uint32": 4, "uint64": 8,
         "float16": 2, "float32": 4, "float64": 8, "date32": 4, "date64": 8, "time32": 4, "time64": 8,
         "timestamp": 8, "duration": 8, "uuid": 16}
UNITS = ["s", "ms", "us", "ns"]
_PA_INT = {"int8": pa.int8, "int16": pa.int16, "int32": pa.int32, "int64": pa.int64, "uint8": pa.uint8,
           "uint16": pa.uint16, "uint32": pa.uint32, "uint64": pa.uint64}


def value_width(t: dict[str, Any]) -> int | None:
    """Bytes per row of a fixed-width type, None for null, bool and text."""
    n = t["type"]
    if n == "decimal":
        return int(t["width"])
    if n == "fixed_binary":
        return int(t["fixed_width"])
    return WIDTH.get(n)


def is_text(t: dict[str, Any]) -> bool:
    return t["type"] in ("string", "binary")


def arrow_type(t: dict[str, Any]) -> Any:
    """The plain Arrow type of a reference type (without its hold)."""
    n = t["type"]
    if n in _PA_INT:
        return _PA_INT[n]()
    simple = {"null": pa.null, "bool": pa.bool_, "float16": pa.float16, "float32": pa.float32, "float64": pa.float64,
              "date32": pa.date32, "date64": pa.date64}
    if n in simple:
        return simple[n]()
    if n == "decimal":
        mk = {4: pa.decimal32, 8: pa.decimal64, 16: pa.decimal128, 32: pa.decimal256}[int(t["width"])]
        return mk(int(t["precision"]), int(t["scale"]))
    if n == "timestamp":
        return pa.timestamp(t["unit"], tz=t.get("tz") or None)
    if n in ("time32", "time64", "duration"):
        return getattr(pa, n)(t["unit"])
    if n in ("string", "binary"):
        large = t.get("hold") == "large"
        return (pa.large_string() if large else pa.string()) if n == "string" else \
            (pa.large_binary() if large else pa.binary())
    if n == "fixed_binary":
        return pa.binary(int(t["fixed_width"]))
    if n == "uuid":
        return pa.binary(16)
    raise ValueError(f"unknown reference type {t!r}")


# ------------------------------------------------------------------------------------------------ canonical buffers
def _bitmap(bits: np.ndarray) -> bytes:
    return np.packbits(np.asarray(bits, dtype=bool), bitorder="little").tobytes()


def _bits(buf: bytes, n: int) -> np.ndarray:
    return np.unpackbits(np.frombuffer(buf, np.uint8), bitorder="little", count=n).astype(bool)


def canon_from_arrow(arr: Any, t: dict[str, Any]) -> dict[str, Any]:
    """An Arrow array (as written, or as a read returned it) -> canonical buffers
    {"null_count", "validity": bytes | None, "values": bytes, "offsets": bytes | None, "offset_width"}."""
    if isinstance(arr, pa.ChunkedArray):
        arr = arr.combine_chunks() if arr.num_chunks != 1 else arr.chunk(0)
    if isinstance(arr.type, pa.BaseExtensionType):
        arr = arr.storage
    if pa.types.is_dictionary(arr.type):
        arr = arr.dictionary_decode()
    if pa.types.is_string_view(arr.type):
        arr = arr.cast(pa.string())
    if pa.types.is_binary_view(arr.type):
        arr = arr.cast(pa.binary())
    n = len(arr)
    nulls = np.zeros(n, bool) if arr.null_count == 0 else \
        np.asarray(arr.is_null().to_numpy(zero_copy_only=False), dtype=bool)
    nn = int(nulls.sum())
    out: dict[str, Any] = {"null_count": nn, "validity": _bitmap(~nulls) if nn else None, "offsets": None,
                           "offset_width": None}
    name = t["type"]
    if name == "null":
        out.update(null_count=n, validity=None, values=b"")  # the NULL type: every row null, no buffers
        return out
    if name == "bool":
        bufs = arr.buffers()
        v = _bits(bufs[1], arr.offset + n)[arr.offset:] if n else np.zeros(0, bool)
        out["values"] = _bitmap(v & ~nulls)
        return out
    if is_text(t):
        wide = t.get("hold") == "large"
        items = arr.to_pylist()
        parts = [b"" if x is None else (x.encode("utf-8") if isinstance(x, str) else bytes(x)) for x in items]
        offs = np.zeros(n + 1, np.int64)
        np.cumsum([len(p) for p in parts], out=offs[1:])
        out["offsets"] = offs.astype(np.int64 if wide else np.int32).tobytes()
        out["offset_width"] = 8 if wide else 4
        out["values"] = b"".join(parts)
        return out
    w = value_width(t)
    assert w is not None, t
    if pa.types.is_fixed_size_binary(arr.type) or name in ("fixed_binary", "uuid"):
        if not pa.types.is_fixed_size_binary(arr.type):  # a fixed binary read back with offsets
            arr = arr.cast(pa.binary(w))
    raw = arr.buffers()[1]
    vals = np.frombuffer(raw, np.uint8)[arr.offset * w:(arr.offset + n) * w].copy().reshape(n, w) if n else \
        np.zeros((0, w), np.uint8)
    vals[nulls] = 0
    out["values"] = vals.tobytes()
    return out


def arrow_from_canon(col: dict[str, Any], n: int, blob: bytes) -> Any:
    """A column of a reference table of n rows -> the Arrow array a writer is given (with the column's hold)."""
    t = col["type"]

    def part(key: str) -> bytes | None:
        r = col.get(key)
        return None if r is None else blob[r[0]:r[0] + r[1]]

    validity = part("validity")
    vbuf = pa.py_buffer(validity) if validity is not None else None
    name = t["type"]
    if name == "null":
        return pa.nulls(n)
    typ = arrow_type(t)
    if is_text(t):
        arr = pa.Array.from_buffers(typ, n, [vbuf, pa.py_buffer(part("offsets")), pa.py_buffer(part("values"))])
    else:
        arr = pa.Array.from_buffers(typ, n, [vbuf, pa.py_buffer(part("values"))])
    hold = t.get("hold", "plain")
    if hold == "view":
        arr = arr.cast(pa.string_view() if name == "string" else pa.binary_view())
    elif hold == "dict":
        enc = arr.dictionary_encode()
        arr = enc.cast(pa.dictionary(_PA_INT[t["index_type"]](), enc.type.value_type, bool(t.get("ordered"))))
    if name == "uuid":
        arr = pa.ExtensionArray.from_storage(pa.uuid(), arr)
    return arr


class Blob:
    """Buffers appended back to back (8-byte aligned), addressed by [offset, length]."""

    def __init__(self) -> None:
        self.data = bytearray()

    def put(self, b: bytes | None) -> list[int] | None:
        if b is None:
            return None
        self.data += b"\0" * (-len(self.data) % 8)
        at = len(self.data)
        self.data += b
        return [at, len(b)]


def table_entry(name_type_canon: list[tuple[str, dict[str, Any], dict[str, Any]]], rows: int, blob: Blob,
                blob_path: str) -> dict[str, Any]:
    cols = []
    for name, t, c in name_type_canon:
        cols.append({"name": name, "type": t, "null_count": c["null_count"], "values": blob.put(c["values"]),
                     "validity": blob.put(c["validity"]), "offsets": blob.put(c["offsets"]),
                     "offset_width": c["offset_width"]})
    return {"rows": rows, "blob": blob_path, "columns": cols}


def column_bytes(col: dict[str, Any], blob: bytes) -> tuple[bytes | None, bytes, bytes | None]:
    """(validity, values, offsets) of a stored column."""
    def part(key: str) -> bytes | None:
        r = col.get(key)
        return None if r is None else blob[r[0]:r[0] + r[1]]
    return part("validity"), part("values") or b"", part("offsets")


def read_arrays(spec: dict[str, Any], blob: bytes) -> dict[str, np.ndarray]:
    """{name: array} of a list of plain arrays ``{"name", "dtype", "at": [offset, length]}`` (replay arrays, tops)."""
    return {a["name"]: np.frombuffer(blob[a["at"][0]:a["at"][0] + a["at"][1]], dtype=np.dtype(a["dtype"]).newbyteorder("<"))
            for a in spec}


def le(fmt: str, *v: Any) -> bytes:
    return struct.pack("<" + fmt, *v)
