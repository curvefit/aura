"""Tests for the Aura Polars IO plugin (``aura.scan_polars`` / ``aura.read_polars``).

Runs both against real ``polars`` (if installed) and via a lightweight Polars mock that
exercises the exact ``register_io_source`` contract (projection pushdown, ``n_rows`` early
block stopping, predicate evaluation, multi-file globs, zero-column count fast path,
and ``depth=N`` order-book snapshots).
"""

from __future__ import annotations

import glob
import importlib
from pathlib import Path
from typing import Any

import numpy as np
import pyarrow as pa
import pyarrow.compute as pc
import pytest

import aura
from aura import polars as aura_pl


# ---------------------------------------------------------------------------
# Lightweight Polars mock for exercising the IO plugin contract without Polars
# ---------------------------------------------------------------------------

class _MockDType:
    def __init__(self, name: str, *args: Any, **kwargs: Any) -> None:
        self.name = name
        self.args = args
        self.kwargs = kwargs

    def __eq__(self, other: object) -> bool:
        return isinstance(other, _MockDType) and (self.name, self.args, self.kwargs) == (
            other.name, other.args, other.kwargs
        )

    def __repr__(self) -> str:
        return f"MockDType({self.name!r}, {self.args!r}, {self.kwargs!r})"


class _MockMeta:
    def __init__(self, cols: list[str]) -> None:
        self._cols = cols

    def root_names(self) -> list[str]:
        return list(self._cols)


class _MockExpr:
    def __init__(self, cols: list[str], fn: Any) -> None:
        self.meta = _MockMeta(cols)
        self._fn = fn


class _MockDF:
    def __init__(self, table: pa.Table | None = None, *, height: int | None = None) -> None:
        if table is None:
            self._table = pa.table({})
            self._height = 0 if height is None else height
        else:
            self._table = table
            self._height = table.num_rows

    def __len__(self) -> int:
        return self._height

    @property
    def columns(self) -> list[str]:
        return list(self._table.column_names)

    def slice(self, offset: int, length: int) -> _MockDF:
        if self._table.num_columns == 0:
            return _MockDF(height=max(0, min(length, self._height - offset)))
        return _MockDF(self._table.slice(offset, length))

    def select(self, cols: list[str]) -> _MockDF:
        if not cols:
            return _MockDF(height=self._height)
        return _MockDF(self._table.select(cols))

    def filter(self, expr: _MockExpr) -> _MockDF:
        mask = expr._fn(self._table)
        return _MockDF(self._table.filter(mask))

    def to_pydict(self) -> dict[str, list[Any]]:
        return self._table.to_pydict()


class _MockPolars:
    Boolean = _MockDType("Boolean")
    Int8 = _MockDType("Int8")
    Int16 = _MockDType("Int16")
    Int32 = _MockDType("Int32")
    Int64 = _MockDType("Int64")
    UInt8 = _MockDType("UInt8")
    UInt16 = _MockDType("UInt16")
    UInt32 = _MockDType("UInt32")
    UInt64 = _MockDType("UInt64")
    Float32 = _MockDType("Float32")
    Float64 = _MockDType("Float64")
    String = _MockDType("String")
    Binary = _MockDType("Binary")
    Date = _MockDType("Date")
    Time = _MockDType("Time")
    Null = _MockDType("Null")
    Categorical = _MockDType("Categorical")

    @staticmethod
    def Decimal(precision: int, scale: int) -> _MockDType:
        return _MockDType("Decimal", precision=precision, scale=scale)

    @staticmethod
    def Datetime(time_unit: str = "us", time_zone: str | None = None) -> _MockDType:
        return _MockDType("Datetime", time_unit=time_unit, time_zone=time_zone)

    @staticmethod
    def Duration(time_unit: str = "us") -> _MockDType:
        return _MockDType("Duration", time_unit=time_unit)

    @staticmethod
    def Array(inner: Any, shape: int) -> _MockDType:
        return _MockDType("Array", inner, shape)

    @staticmethod
    def from_arrow(obj: pa.Table | pa.RecordBatch) -> _MockDF:
        tbl = pa.Table.from_batches([obj]) if isinstance(obj, pa.RecordBatch) else obj
        return _MockDF(tbl)

    @staticmethod
    def DataFrame(data: Any = None, *, height: int | None = None) -> _MockDF:
        if data is None:
            return _MockDF(height=0 if height is None else height)
        return _MockDF(pa.table(data))


def _concat_mock(dfs: list[_MockDF]) -> _MockDF:
    if not dfs:
        return _MockDF(height=0)
    if dfs[0]._table.num_columns == 0:
        return _MockDF(height=sum(len(d) for d in dfs))
    return _MockDF(pa.concat_tables([d._table for d in dfs]))


# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------

def test_schema_inference_types(tmp_path: Path) -> None:
    p = tmp_path / "types.aura"
    tbl = pa.table({
        "ts": pa.array([1_700_000_000_000_000_000, 1_700_000_001_000_000_000], type=pa.timestamp("ns", tz="UTC")),
        "sym": pa.array(["AAPL", "MSFT"], type=pa.string()),
        "px": pa.array([100.25, 200.50], type=pa.float64()),
        "qty": pa.array([10, 20], type=pa.int32()),
        "ok": pa.array([True, False], type=pa.bool_()),
        "raw": pa.array([b"ab", b"cd"], type=pa.binary()),
    })
    aura.write(p, tbl)
    schema = aura_pl._infer_schema(aura.info(p), depth=None, as_float=True, pl=_MockPolars)
    assert schema == {
        "ts": _MockPolars.Datetime(time_unit="ns", time_zone="UTC"),
        "sym": _MockPolars.String,
        "px": _MockPolars.Float64,
        "qty": _MockPolars.Int32,
        "ok": _MockPolars.Boolean,
        "raw": _MockPolars.Binary,
    }


def test_glob_projection_predicate_and_early_nrows(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    # Write 2 files, 3 blocks each (block_size=100, 300 rows per file = 600 rows total).
    for idx in range(2):
        base = idx * 300
        ts = np.arange(base, base + 300, dtype=np.int64) * 1_000_000
        sym = np.array(["AAPL" if i % 2 == 0 else "MSFT" for i in range(300)])
        px = np.linspace(100.0 + idx, 102.99 + idx, 300)
        qty = np.arange(1, 301, dtype=np.int64)
        aura.write(tmp_path / f"part_{idx}.aura", {"ts": ts, "sym": sym, "px": px, "qty": qty}, block_size=100)

    paths = aura_pl._resolve_paths(str(tmp_path / "part_*.aura"))
    assert len(paths) == 2

    # 1. Projection pushdown + early n_rows stopping: count how many aura.scan blocks are actually yielded.
    blocks_decoded = 0
    orig_scan = aura.scan

    def counting_scan(*args: Any, **kwargs: Any) -> Any:
        nonlocal blocks_decoded
        for b in orig_scan(*args, **kwargs):
            blocks_decoded += 1
            yield b

    monkeypatch.setattr(aura, "scan", counting_scan)
    gen = aura_pl._build_io_source(
        paths,
        ["ts", "sym", "px", "qty"],
        start=None,
        end=None,
        where=None,
        threads=1,
        verify_crc=True,
        depth=None,
        as_float=True,
        pl=_MockPolars,
    )
    out = _concat_mock(list(gen(["ts", "px"], None, 50, None)))
    assert out.columns == ["ts", "px"]
    assert len(out) == 50
    assert blocks_decoded == 1  # Stopped after first 100-row block; remaining 5 blocks never decoded!
    assert out.to_pydict()["ts"][0] == 0
    assert out.to_pydict()["ts"][-1] == 49_000_000

    # 2. Predicate needing an extra column not in with_columns + post-select pruning.
    pred = _MockExpr(["sym"], lambda t: pc.equal(t["sym"], "AAPL"))
    out2 = _concat_mock(list(gen(["ts"], pred, None, 64)))
    assert out2.columns == ["ts"]
    assert len(out2) == 300  # Half of 600 rows across both files
    assert out2.to_pydict()["ts"][0] == 0
    assert out2.to_pydict()["ts"][-1] == 598_000_000

    # 3. Zero-column fast path (e.g. ``lf.select(pl.len())``): decodes 0 blocks!
    blocks_decoded = 0
    out3 = _concat_mock(list(gen([], None, None, None)))
    assert out3.columns == []
    assert len(out3) == 600
    assert blocks_decoded == 0

    # 4. Time-range (start/end) + where pushdown to Aura C core.
    gen_filtered = aura_pl._build_io_source(
        paths,
        ["ts", "sym", "px", "qty"],
        start=150_000_000,
        end=450_000_000,
        where={"sym": "MSFT"},
        threads=1,
        verify_crc=True,
        depth=None,
        as_float=True,
        pl=_MockPolars,
    )
    out4 = _concat_mock(list(gen_filtered(["ts", "qty"], None, None, None)))
    d4 = out4.to_pydict()
    assert len(d4["ts"]) == 150
    assert min(d4["ts"]) >= 150_000_000
    assert max(d4["ts"]) <= 450_000_000


def test_order_book_depth_plugin(tmp_path: Path) -> None:
    p = tmp_path / "book.aura"
    # 2 messages, each setting bids and asks.
    updates = {
        "ts": np.array([1000, 1000, 1000, 1000, 2000, 2000], dtype=np.int64),
        "side": np.array(["B", "B", "A", "A", "B", "A"]),
        "price": np.array([100.0, 99.5, 100.5, 101.0, 100.25, 100.75], dtype=np.float64),
        "qty": np.array([10.0, 20.0, 15.0, 25.0, 5.0, 8.0], dtype=np.float64),
    }
    aura.write_book(p, updates)
    info = aura.info(p)
    schema = aura_pl._infer_schema(info, depth=2, as_float=True, pl=_MockPolars)
    assert schema["ts"] == _MockPolars.Int64
    assert schema["bid_px"] == _MockPolars.Array(_MockPolars.Float64, 2)
    assert schema["ask_qty"] == _MockPolars.Array(_MockPolars.Float64, 2)

    gen = aura_pl._build_io_source(
        [str(p)],
        list(schema.keys()),
        start=None,
        end=None,
        where=None,
        threads=1,
        verify_crc=True,
        depth=2,
        as_float=True,
        pl=_MockPolars,
    )
    out = _concat_mock(list(gen(["ts", "bid_px", "ask_px"], None, None, None)))
    d = out.to_pydict()
    assert out.columns == ["ts", "bid_px", "ask_px"]
    assert d["ts"] == [1000, 2000]
    assert d["bid_px"] == [[100.0, 99.5], [100.25, 100.0]]
    assert d["ask_px"] == [[100.5, 101.0], [100.5, 100.75]]


def test_real_polars_if_installed(tmp_path: Path) -> None:
    if importlib.util.find_spec("polars") is None:
        pytest.skip("polars not installed in test environment")
    import polars as pl

    p = tmp_path / "real.aura"
    aura.write(p, {"ts": np.arange(200, dtype=np.int64), "v": np.arange(200, dtype=np.float64)}, block_size=50)
    df = aura.scan_polars(p).filter(pl.col("ts") >= 100).select(["ts"]).head(10).collect()
    assert df.columns == ["ts"]
    assert df["ts"].to_list() == list(range(100, 110))
