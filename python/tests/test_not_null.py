"""Columns declared not null (Arrow fields with nullable=False) read back as such (docs/SPEC.md 3.3, Format 1.1):
the writer refuses a null in them and never marks them nullable, a reader gives the field back non-nullable, and a
file without such a column stays version 11."""

from __future__ import annotations

import pyarrow as pa
import pytest

import aura
from conftest import assert_tables_identical


def declared(**cols: tuple[pa.Array, bool]) -> pa.Table:
    return pa.table({k: v for k, (v, _) in cols.items()},
                    schema=pa.schema([pa.field(k, v.type, nullable=n) for k, (v, n) in cols.items()]))


def test_not_null_fields_read_back_with_their_schema():
    t = declared(ts=(pa.array([1, 2, 3], pa.int64()), False), px=(pa.array([1.5, 2.5, 3.5]), False),
                 note=(pa.array(["a", None, "c"]), True), sym=(pa.array(["X", "X", "Y"]), False))
    b = aura.write_bytes(t)
    assert b[4] == 12
    got = aura.read_table(b)
    assert got.schema == t.schema and got.equals(t)
    assert [ln for ln in aura.plan(b).splitlines() if ln.startswith("ts:")][0].endswith("null=never pos=0")
    assert aura.write_bytes(t, plan=aura.plan(b)) == b
    # a plain table without the declaration is Format 1.0 and reads back nullable
    plain = pa.table({"ts": [1, 2, 3]})
    assert aura.write_bytes(plain)[4] == 11
    assert aura.read_table(aura.write_bytes(plain)).schema.field("ts").nullable


def test_a_null_in_a_not_null_column_is_refused():
    bad = declared(x=(pa.array([1, None, 3], pa.int64()), False))
    with pytest.raises(aura.AuraTypeError, match="declared not null"):
        aura.write_bytes(bad)


def test_streamed_not_null_column_is_not_nullable():
    w = aura.Writer(None, block_size=16)
    for i in range(6):
        w.write(declared(a=(pa.array(range(10 * i, 10 * i + 10), pa.int64()), False)))
    b = w.finish()
    assert not aura.read_table(b).schema.field("a").nullable
    assert not aura.info(b)["columns"][0]["nullable"]


def test_a_book_keeps_its_not_null_fields():
    t = declared(ts=(pa.array([1, 1, 2, 2], pa.int64()), False), side=(pa.array(["bid", "ask", "bid", "ask"]), False),
                 price=(pa.array([9.0, 11.0, 8.5, 11.5]), False), qty=(pa.array([1, 2, 3, 0], pa.int64()), False),
                 seq=(pa.array([7, 7, 8, 8], pa.int64()), True))
    for roles in (dict(message_columns=["seq"]), {}):
        b = aura.write_book(None, t, ts="ts", side="side", price="price", qty="qty", snapshot=False, **roles)
        got = aura.read_table(b)
        assert got.schema == t.schema
        assert_tables_identical(got, t)


def test_scan_keeps_not_null_flags_like_read():
    t = declared(
        ts=(pa.array(range(100), pa.int64()), False),
        px=(pa.array([float(i) * 0.5 for i in range(100)]), False),
        note=(pa.array([None if i % 5 == 0 else f"n{i}" for i in range(100)]), True),
        sym=(pa.array(["X" if i < 50 else "Y" for i in range(100)]), False),
    )
    b = aura.write_bytes(t, block_size=25)
    want_schema = aura.read_table(b).schema
    assert want_schema == t.schema

    batches = list(aura.scan(b, as_arrow=True))
    assert len(batches) == 4
    for batch in batches:
        assert batch.schema == want_schema
    assert pa.Table.from_batches(batches).equals(t)

    # Projection and where= filter preserve not_null on selected columns
    proj_batches = list(aura.scan(b, columns=["sym", "note"], where={"sym": "Y"}, as_arrow=True))
    assert len(proj_batches) == 2
    want_proj = aura.read_table(b, columns=["sym", "note"], where={"sym": "Y"})
    for batch in proj_batches:
        assert batch.schema == want_proj.schema
        assert not batch.schema.field("sym").nullable
        assert batch.schema.field("note").nullable

    # Format 1.0 file without not_null declarations keeps fields nullable
    plain = pa.table({"ts": list(range(40)), "v": list(range(40))})
    bp = aura.write_bytes(plain, block_size=20)
    for batch in aura.scan(bp, as_arrow=True):
        assert batch.schema.field("ts").nullable
        assert batch.schema.field("v").nullable
