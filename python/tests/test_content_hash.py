"""ACAN2, the content hash of a ported table (docs/port-revert.md), against an implementation of its own: the layout
spelled out over plain Python values, which is where the test vectors in the document come from."""

import hashlib
import random
import struct

import pyarrow as pa
import pyarrow.parquet as pq
import pytest

import aura


def _sha(b):
    return hashlib.sha256(b).digest()


def _text(s):
    b = s.encode()
    return struct.pack("<I", len(b)) + b


def _kv(meta):
    pairs = sorted((k.encode(), v.encode()) for k, v in meta.items())
    return struct.pack("<I", len(pairs)) + b"".join(struct.pack("<I", len(x)) + x for kv in pairs for x in kv)


def _node(kind, rows):
    """`kind`: None (type null), a function to the bytes of a fixed-width value, "text", [item kind], (field kinds)."""
    there = [r for r in rows if r is not None]
    bits = bytearray((len(rows) + 7) // 8)
    for i, r in enumerate(rows):
        bits[i // 8] |= (r is not None) << (i % 8)
    head = struct.pack("<QQ", len(rows), len(there)) + _sha(bits)
    if kind is None:
        return b"\0" + head
    if kind == "text":
        lengths = b"".join(struct.pack("<Q", len(r)) for r in there)
        return b"\2" + head + _sha(lengths) + struct.pack("<Q", sum(map(len, there))) + _sha(b"".join(there))
    if isinstance(kind, list):
        lengths = b"".join(struct.pack("<Q", len(r)) for r in there)
        return b"\3" + head + _sha(lengths) + _node(kind[0], [v for r in there for v in r])
    if isinstance(kind, tuple):
        fields = [_node(k, [r[i] for r in there]) for i, k in enumerate(kind)]
        return b"\4" + head + struct.pack("<I", len(kind)) + b"".join(fields)
    width = len(kind(0))
    return b"\1" + head + struct.pack("<I", width) + _sha(b"".join(map(kind, there)))


def _field(name, of, nullable, meta, *inside):
    fields = b"".join(_field(*f) for f in inside)
    return _text(name) + _text(of) + bytes([nullable]) + _kv(meta) + struct.pack("<I", len(inside)) + fields


def by_the_book(rows, meta, columns):
    """`columns`: (field, kind of its values, values); a field: (name, type, nullable, metadata, the fields inside...)"""
    out = b"ACAN2" + struct.pack("<IQ", len(columns), rows) + _kv(meta)
    for field, kind, values in columns:
        out += _field(*field) + _node(kind, values)
    return hashlib.sha256(out).hexdigest()


def _int(code):
    return lambda v: struct.pack("<" + code, v)


NAN = bytes.fromhex("010000000000f87f")
VECTORS = {
    "empty": (0, {}, [(("x", "int64", 1, {}), _int("q"), [])]),
    "flat": (
        3,
        {"b": "\u00e9", "a": "1"},
        [
            (("id", "int64", 0, {}), _int("q"), [1, -2, 3]),
            (("s", "utf8", 1, {"unit": "px"}), "text", [b"ab", None, b""]),
            (("f", "double", 1, {}), lambda v: v or bytes(8), [struct.pack("<d", -0.0), NAN, None]),
            (("b", "bool", 1, {}), _int("B"), [1, None, 0]),
            (("n", "null", 1, {}), None, [None, None, None]),
        ],
    ),
    "lists": (
        3,
        {},
        [
            (("l", "list", 1, {}, ("item", "int32", 1, {"m": "2"})), [_int("i")], [[7, None], None, []]),
            (
                ("s", "large_list", 0, {}, ("item", "struct", 1, {}, ("x", "int64", 0, {}), ("y", "utf8", 1, {}))),
                [(_int("q"), "text")],
                [[(1, b"a"), None], [], [(2, None)]],
            ),
        ],
    ),
}

HASHES = {
    "empty": "1b9062626dcc58054699d8ef8fd6fc18ac5f07f425fcac6c8c94eef20bbe4bcc",
    "flat": "d0a7c74beb3588d0867951a9e5209663d964dabbe02eac4ea21eb3fb591ecf34",
    "lists": "503e7a702e1a0973946768e0ef6199061fec90e680dd10970c487577936b1407",
}
PAIR = pa.struct([pa.field("x", pa.int64(), nullable=False), pa.field("y", pa.string())])


def _tables():
    yield "empty", pa.table({"x": pa.array([], pa.int64())})
    nan = struct.unpack("<d", NAN)[0]
    flat = pa.schema([pa.field("id", pa.int64(), nullable=False), pa.field("s", pa.string(), metadata={"unit": "px"}),
                      pa.field("f", pa.float64()), pa.field("b", pa.bool_()), pa.field("n", pa.null())],
                     metadata={"b": "\u00e9", "a": "1"})
    yield "flat", pa.table([[1, -2, 3], ["ab", None, ""], pa.array([-0.0, nan, None]), [True, None, False], pa.nulls(3)],
                           schema=flat)
    lists = pa.schema([pa.field("l", pa.list_(pa.field("item", pa.int32(), metadata={"m": "2"}))),
                       pa.field("s", pa.large_list(pa.field("item", PAIR)), nullable=False)])
    yield "lists", pa.table([[[7, None], None, []], [[{"x": 1, "y": "a"}, None], [], [{"x": 2, "y": None}]]],
                            schema=lists)


def test_the_vectors_of_the_document() -> None:
    tables = dict(_tables())
    assert tables.keys() == VECTORS.keys()
    for name, want in HASHES.items():
        assert by_the_book(*VECTORS[name]) == want
        assert aura.content_hash(tables[name]).hex() == want


def _random(rows: int) -> tuple[pa.Table, tuple]:
    """A table with nulls everywhere, and the same as the book wants it."""
    rng = random.Random(rows)

    def some(make, rows=rows):
        return [None if rng.random() < 0.2 else make() for _ in range(rows)]

    number = lambda: rng.randrange(-2**40, 2**40)  # noqa: E731
    text = lambda: rng.choice(["", "a", "bc", "\u00e9" * 3])  # noqa: E731
    pair = lambda: {"x": number(), "y": rng.choice([None, text()])}  # noqa: E731
    ints, texts, flags = some(number), some(text), some(lambda: rng.random() < 0.5)
    lists = some(lambda: some(number, rng.randrange(4)))
    pairs = some(lambda: some(pair, rng.randrange(3)))
    words = pa.array(texts).dictionary_encode()
    table = pa.table({"i": pa.array(ints, pa.int64()), "t": pa.array(texts, pa.string()), "w": words, "b": flags,
                      "l": pa.array(lists, pa.list_(pa.int64())), "p": pa.array(pairs, pa.list_(PAIR))})
    raw = [t if t is None else t.encode() for t in texts]
    inner = [None if ps is None else [None if p is None else (p["x"], None if p["y"] is None else p["y"].encode())
                                      for p in ps] for ps in pairs]
    field = lambda name, of, *inside: (name, of, 1, {}, *inside)  # noqa: E731
    of_pairs = field("item", "struct", ("x", "int64", 0, {}), field("y", "utf8"))
    return table, (rows, {}, [
        (field("i", "int64"), _int("q"), ints), (field("t", "utf8"), "text", raw), (field("w", "utf8"), "text", raw),
        (field("b", "bool"), _int("B"), flags), (field("l", "list", field("item", "int64")), [_int("q")], lists),
        (field("p", "list", of_pairs), [(_int("q"), "text")], inner)])


@pytest.mark.parametrize("rows", [1, 8, 1000])
def test_any_batches_give_the_hash_of_the_book(tmp_path, rows: int) -> None:
    table, book = _random(rows)
    want = by_the_book(*book)
    for size in (1, 7, 8191):
        pieces = [table.slice(at, size) for at in range(0, rows, size)]  # bitmaps that start between bytes
        batches = [b for p in pieces for b in p.to_batches()]
        assert aura.content_hash(pa.Table.from_batches(batches)).hex() == want
        reader = pa.RecordBatchReader.from_batches(table.schema, batches)
        assert aura.content_hash(reader).hex() == want
    for group in (3, 1000):
        pq.write_table(table, tmp_path / "t.parquet", row_group_size=group, use_compliant_nested_type=False)
        assert aura.content_hash(tmp_path / "t.parquet").hex() == want


def test_types_without_a_hash_are_refused() -> None:
    for t in (pa.map_(pa.string(), pa.int64()), pa.list_(pa.int64(), 2)):
        with pytest.raises(NotImplementedError, match="no content hash"):
            aura.content_hash(pa.table({"c": pa.array([None], t)}))


if __name__ == "__main__":
    for name, v in VECTORS.items():
        print(name, by_the_book(*v))
