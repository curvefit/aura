"""`ACAN2`, the content hash of a ported table (docs/port-revert.md), over the batches of a table as they come."""

from __future__ import annotations

import hashlib
import itertools
import os
import struct
from typing import Any

import numpy as np

from .port import _canonical_arrow_type_str, _hash_kv_meta


def _plain(arr: Any) -> Any:
    """The array whose values are hashed: a dictionary's rows, an extension type's storage."""
    import pyarrow as pa

    if pa.types.is_dictionary(arr.type):
        arr = arr.dictionary_decode()
    return arr.storage if isinstance(arr.type, pa.BaseExtensionType) else arr


class _Node:
    """The values of a column, of the items of its lists, or of a field of its structs."""

    def __init__(self, t: Any) -> None:
        import pyarrow as pa

        if pa.types.is_dictionary(t):
            t = t.value_type
        if isinstance(t, pa.BaseExtensionType):
            t = t.storage_type
        self.rows = self.valid = self.total = self.width = 0
        self.bits = np.zeros(0, bool)  # of the validity bitmap, those after the last whole byte
        self.bitmap, self.lengths, self.values = (hashlib.sha256() for _ in range(3))
        self.inside: list[_Node] = []
        if pa.types.is_null(t):
            self.tag = 0
        elif pa.types.is_list(t) or pa.types.is_large_list(t):
            self.tag, self.inside = 3, [_Node(t.value_type)]
        elif pa.types.is_struct(t):
            self.tag, self.inside = 4, [_Node(t.field(i).type) for i in range(t.num_fields)]
        elif any(f(t) for f in (pa.types.is_string, pa.types.is_large_string, pa.types.is_string_view,
                                pa.types.is_binary, pa.types.is_large_binary, pa.types.is_binary_view)):
            self.tag = 2
        elif pa.types.is_boolean(t) or not pa.types.is_nested(t):
            self.tag, self.width = 1, 1 if pa.types.is_boolean(t) else t.bit_width // 8
        else:
            raise NotImplementedError(f"no content hash for values of type {t}")

    def add(self, arr: Any) -> None:
        import pyarrow as pa

        arr = _plain(arr)
        bits = np.concatenate([self.bits, np.asarray(arr.is_valid(), dtype=bool)])
        whole = len(bits) // 8 * 8
        self.bitmap.update(np.packbits(bits[:whole], bitorder="little"))
        self.bits = bits[whole:]
        self.rows += len(arr)
        if arr.null_count:
            arr = arr.drop_null()
        n, t = len(arr), arr.type
        if n == 0 or self.tag == 0:
            return
        self.valid += n
        if pa.types.is_boolean(t):
            arr = arr.cast(pa.uint8())
        elif pa.types.is_string_view(t) or pa.types.is_binary_view(t):
            arr = arr.cast(pa.large_binary())
        buffers, at = arr.buffers(), arr.offset
        if self.tag == 1:
            self.values.update(memoryview(buffers[1])[at * self.width : (at + n) * self.width])
        elif self.tag == 4:
            for node, field in zip(self.inside, arr.flatten()):
                node.add(field)
        else:
            wide = any(f(arr.type) for f in (pa.types.is_large_string, pa.types.is_large_binary, pa.types.is_large_list))
            ends = np.frombuffer(buffers[1], "<i8" if wide else "<i4", n + 1, at * (8 if wide else 4))
            self.lengths.update(np.diff(ends).astype("<u8"))
            if self.tag == 3:
                self.inside[0].add(arr.flatten())
            elif ends[-1] > ends[0]:
                self.values.update(memoryview(buffers[2])[int(ends[0]) : int(ends[-1])])
                self.total += int(ends[-1] - ends[0])

    def digest(self) -> bytes:
        self.bitmap.update(np.packbits(self.bits, bitorder="little"))
        out = struct.pack("<BQQ", self.tag, self.rows, self.valid) + self.bitmap.digest()
        if self.tag == 1:
            out += struct.pack("<I", self.width) + self.values.digest()
        elif self.tag == 2:
            out += self.lengths.digest() + struct.pack("<Q", self.total) + self.values.digest()
        elif self.tag == 3:
            out += self.lengths.digest()
        elif self.tag == 4:
            out += struct.pack("<I", len(self.inside))
        return out + b"".join(node.digest() for node in self.inside)


def _hash_field(h: Any, field: Any) -> None:
    """What a field says, and then the fields inside its type."""
    import pyarrow as pa

    t, inside = field.type, []
    if pa.types.is_list(t) or pa.types.is_large_list(t):
        name, inside = "large_list" if pa.types.is_large_list(t) else "list", [t.value_field]
    elif pa.types.is_struct(t):
        name, inside = "struct", [t.field(i) for i in range(t.num_fields)]
    else:
        name = _canonical_arrow_type_str(t)
    for text in (field.name.encode(), name.encode()):
        h.update(struct.pack("<I", len(text)) + text)
    h.update(bytes([field.nullable]))
    _hash_kv_meta(h, field.metadata)
    h.update(struct.pack("<I", len(inside)))
    for f in inside:
        _hash_field(h, f)


def content_hash(source: Any) -> bytes:
    """The `ACAN2` hash of a table: SHA-256 over its schema, metadata, nulls and values (docs/port-revert.md).

    `source` is the path of a Parquet file, a `pyarrow.Table` or a `pyarrow.RecordBatchReader`. A file and a reader are
    read once, a batch at a time. `aura port` records the hash of its source in the file's metadata as
    `source.acan2_sha256`; pyarrow reads the source here, so this is a check of a port by another reader than the
    command's own.
    """
    if isinstance(source, (str, os.PathLike)):
        import pyarrow.parquet as pq

        with pq.ParquetFile(source) as file:
            schema = file.schema_arrow
            # pyarrow passes over keys that only the footer has; the port keeps them, and the footer's value of a key
            footer = {k: v for k, v in (file.metadata.metadata or {}).items() if k != b"ARROW:schema"}
            schema = schema.with_metadata({**(schema.metadata or {}), **footer})
            # by row group: a batch of more than one is an error with dictionaries inside lists
            groups = (file.iter_batches(row_groups=[g]) for g in range(file.num_row_groups))
            return _hash(schema, itertools.chain.from_iterable(groups))
    batches = source.to_batches() if hasattr(source, "to_batches") else source
    return _hash(source.schema, batches)


def _hash(schema: Any, batches: Any) -> bytes:
    columns, rows = [_Node(t) for t in schema.types], 0
    for batch in batches:
        rows += batch.num_rows
        for node, arr in zip(columns, batch.columns):
            node.add(arr)
    h = hashlib.sha256(b"ACAN2" + struct.pack("<IQ", len(columns), rows))
    _hash_kv_meta(h, schema.metadata)
    for field, node in zip(schema, columns):
        _hash_field(h, field)
        h.update(node.digest())
    return h.digest()
