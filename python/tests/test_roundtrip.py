"""Every supported type must come back exactly as written: names, order, dtypes, nulls, bits."""

from __future__ import annotations

import datetime as dt
import decimal
from pathlib import Path

import numpy as np
import pyarrow as pa
import pytest

import aura
from conftest import assert_arrays_identical, assert_tables_identical

N = 20_000
SIZES = [0, 1, 2, 15, 16, 17, 4095, 4096, 4097, 65_535, 65_536, 65_537, 140_000]


def roundtrip(tbl: pa.Table, **kw) -> pa.Table:
    got = aura.read(aura.write_bytes(tbl, **kw), as_arrow=True)
    assert_tables_identical(got, tbl)
    return got


def rng(seed: int = 0) -> np.random.Generator:
    return np.random.default_rng(seed)


def mask(n: int, frac: float, seed: int = 9) -> np.ndarray:
    return rng(seed).random(n) < frac


# ---------------------------------------------------------------------------------------------- integers

@pytest.mark.parametrize("dtype", ["int8", "int16", "int32", "int64", "uint8", "uint16", "uint32", "uint64"])
def test_integer_widths_full_range(dtype: str) -> None:
    info = np.iinfo(dtype)
    r = rng(1)
    vals = r.integers(info.min, info.max, size=N, dtype=dtype, endpoint=True)
    vals[:4] = [info.min, info.max, 0, info.max]
    roundtrip(pa.table({"v": pa.array(vals)}))
    roundtrip(pa.table({"v": pa.array(vals, mask=mask(N, 0.2))}))
    got = aura.read(aura.write_bytes({"v": vals}))["v"]
    assert_arrays_identical(got, vals, dtype)


@pytest.mark.parametrize("n", SIZES)
def test_row_counts_across_block_boundaries(n: int) -> None:
    r = rng(n)
    tbl = pa.table({
        "ts": pa.array(np.cumsum(r.integers(0, 50, n)) + 1_700_000_000_000, type=pa.timestamp("ms")),
        "i": pa.array(r.integers(-5, 5, n).astype(np.int32)),
        "f": pa.array(np.round(r.normal(100, 3, n), 2)),
        "b": pa.array(r.random(n) < 0.5),
        "s": pa.array(r.choice(["alpha", "beta", "gamma", ""], n)),
    })
    roundtrip(tbl)
    roundtrip(tbl, block_size=1024)


@pytest.mark.parametrize("pattern", ["constant", "sorted", "alternating", "random_walk", "sparse", "wide"])
def test_integer_shapes(pattern: str) -> None:
    r = rng(5)
    v = {
        "constant": np.full(N, 123_456_789, np.int64),
        "sorted": np.sort(r.integers(0, 2**40, N)),
        "alternating": np.tile([1, -1], N // 2).astype(np.int64),
        "random_walk": np.cumsum(r.integers(-3, 4, N)),
        "sparse": np.where(r.random(N) < 0.001, r.integers(-2**62, 2**62, N), 0),
        "wide": r.integers(-2**63, 2**63 - 1, N),
    }[pattern]
    roundtrip(pa.table({"v": v}))
    roundtrip(pa.table({"v": pa.array(v, mask=mask(N, 0.5))}))


# ------------------------------------------------------------------------------------------------ floats

SPECIAL = [0.0, -0.0, np.inf, -np.inf, np.nan, 5e-324, -5e-324, 2.2250738585072014e-308, 1.7976931348623157e308,
           0.1, 0.2, 0.1 + 0.2, 1e15 + 0.5, 2.0**53, 2.0**53 + 2, 1e-12, 1 / 3, 104544.7, 0.009, 94225.93065217]


def test_float64_special_values_are_bit_exact() -> None:
    v = np.array(SPECIAL * 50, dtype=np.float64)
    roundtrip(pa.table({"v": v}))
    assert_arrays_identical(aura.read(aura.write_bytes({"v": v}))["v"], v)


def test_float64_nan_payloads_survive() -> None:
    raw = np.array([0x7FF8000000000001, 0xFFF8000000000000, 0x7FF0000000000001, 0x7FF8000000000000] * 10, np.uint64)
    v = raw.view(np.float64)
    assert_arrays_identical(aura.read(aura.write_bytes({"v": v}))["v"], v)


@pytest.mark.parametrize("decimals", [0, 1, 2, 3, 5, 8, 10, 12])
def test_decimal_looking_floats_are_exact_and_compact(decimals: int) -> None:
    r = rng(decimals)
    v = np.round(1000 + np.cumsum(r.integers(-20, 21, N)) / 10**decimals, decimals)
    b = aura.write_bytes({"v": v})
    assert_arrays_identical(aura.read(b)["v"], v)
    col = aura.info(b)["columns"][0]
    assert col["decimals"] == decimals or decimals == 0
    assert len(b) < N * 4  # stored as small integer steps, not 8-byte doubles


def test_scale_is_decided_from_the_whole_column() -> None:
    v = np.round(rng(3).normal(100, 1, N), 2)
    v[-1] = 100.123456789  # only the last row breaks the 2-decimal pattern
    assert_arrays_identical(aura.read(aura.write_bytes({"v": v}))["v"], v)
    v[-1] = 3.3103308288984223e-11
    assert_arrays_identical(aura.read(aura.write_bytes({"v": v}))["v"], v)


def test_decimal_floats_with_nan_and_nulls() -> None:
    v = np.round(rng(4).normal(50, 1, N), 3)
    v[::7] = np.nan
    assert_arrays_identical(aura.read(aura.write_bytes({"v": v}))["v"], v)
    roundtrip(pa.table({"v": pa.array(v)}))
    roundtrip(pa.table({"v": pa.array(v, mask=mask(N, 0.1))}))  # NaN and null are different things
    clean = np.round(rng(4).normal(50, 1, N), 3)
    roundtrip(pa.table({"v": pa.array(clean, mask=mask(N, 0.1))}))


@pytest.mark.parametrize("dtype", ["float16", "float32"])
def test_narrow_floats_keep_dtype_and_bits(dtype: str) -> None:
    r = rng(6)
    for v in (r.normal(0, 1, N).astype(dtype), np.round(r.normal(100, 2, N), 2).astype(dtype)):
        v[:5] = [np.nan, np.inf, -np.inf, -0.0, 0.0]
        assert_arrays_identical(aura.read(aura.write_bytes({"v": v}))["v"], v)
        roundtrip(pa.table({"v": pa.array(v)}))
        roundtrip(pa.table({"v": pa.array(v, mask=mask(N, 0.3))}))


def test_float32_decimals_are_compact() -> None:
    v = np.round(100 + np.cumsum(rng(8).integers(-5, 6, N)) / 100, 2).astype(np.float32)
    b = aura.write_bytes({"v": v})
    assert_arrays_identical(aura.read(b)["v"], v)
    assert len(b) < N * 2


# ------------------------------------------------------------------------------------ time, bool, decimal

@pytest.mark.parametrize("unit", ["s", "ms", "us", "ns"])
@pytest.mark.parametrize("tz", [None, "UTC", "America/New_York"])
def test_timestamps_keep_unit_and_zone(unit: str, tz: str | None) -> None:
    step = {"s": 1, "ms": 10**3, "us": 10**6, "ns": 10**9}[unit]
    v = 1_700_000_000 * step + np.cumsum(rng(2).integers(0, 5 * step, N))
    roundtrip(pa.table({"t": pa.array(v, type=pa.timestamp(unit, tz=tz))}))
    roundtrip(pa.table({"t": pa.array(v, type=pa.timestamp(unit, tz=tz), mask=mask(N, 0.1))}))


def test_dates_times_durations() -> None:
    r = rng(7)
    roundtrip(pa.table({
        "d32": pa.array(r.integers(0, 30_000, N).astype(np.int32), type=pa.date32()),
        "d64": pa.array(r.integers(0, 30_000, N) * 86_400_000, type=pa.date64()),
        "t32s": pa.array(r.integers(0, 86_400, N).astype(np.int32), type=pa.time32("s")),
        "t32ms": pa.array(r.integers(0, 86_400_000, N).astype(np.int32), type=pa.time32("ms")),
        "t64us": pa.array(r.integers(0, 86_400_000_000, N), type=pa.time64("us")),
        "t64ns": pa.array(r.integers(0, 86_400_000_000_000, N), type=pa.time64("ns")),
        "dur": pa.array(r.integers(-10**12, 10**12, N), type=pa.duration("us"), mask=mask(N, 0.05)),
    }))


def test_numpy_datetimes_and_nat() -> None:
    v = (1_700_000_000_000_000 + np.arange(N) * 1000).astype("datetime64[us]")
    assert_arrays_identical(aura.read(aura.write_bytes({"t": v}))["t"], v)
    v[::9] = np.datetime64("NaT", "us")
    assert_arrays_identical(aura.read(aura.write_bytes({"t": v}))["t"], v)
    d = np.arange(N).astype("timedelta64[ms]")
    assert_arrays_identical(aura.read(aura.write_bytes({"d": d}))["d"], d)
    days = np.arange(N).astype("datetime64[D]")
    assert_arrays_identical(aura.read(aura.write_bytes({"d": days}))["d"], days)


def test_bool_with_and_without_nulls() -> None:
    v = rng(1).random(N) < 0.3
    roundtrip(pa.table({"b": pa.array(v), "n": pa.array(v, mask=mask(N, 0.4))}))
    assert_arrays_identical(aura.read(aura.write_bytes({"b": v}))["b"], v)


@pytest.mark.parametrize("typ", [pa.decimal128(10, 2), pa.decimal128(38, 0), pa.decimal128(20, 18), pa.decimal256(40, 6)])
def test_decimals(typ: pa.DataType) -> None:
    r = rng(11)
    ints = r.integers(-10**9, 10**9, N)
    q = decimal.Decimal(1).scaleb(-typ.scale)
    vals = [decimal.Decimal(int(x)).scaleb(-typ.scale).quantize(q) for x in ints]
    roundtrip(pa.table({"d": pa.array(vals, type=typ)}))
    roundtrip(pa.table({"d": pa.array(vals, type=typ, mask=mask(N, 0.2))}))


def test_decimals_beyond_64_bits_are_exceptions() -> None:
    # notional values with 9 decimals: most fit int64, a few big trades do not
    vals = [decimal.Decimal(55599999999999990 + 7 * k).scaleb(-9) for k in range(5000)]
    vals[17] = decimal.Decimal(2136822320000123456789).scaleb(-9)
    vals[4000] = -decimal.Decimal(2**100).scaleb(-9)
    vals[4001] = None
    t = pa.table({"d": pa.array(vals, type=pa.decimal128(38, 9))})
    b = aura.write_bytes(t)
    assert_tables_identical(aura.read(b, as_arrow=True), t)
    col = aura.info(b)["columns"][0]
    assert col["decimals"] == 9 and col["exceptions"]
    small = aura.write_bytes(pa.table({"d": pa.array(vals[:17] + vals[18:4000] + vals[4002:], type=pa.decimal128(38, 9))}))
    assert len(b) < len(small) + 200  # two exceptions cost bytes, not a wider column
    # only the requested column is decoded; scans and raw ticks see the same values
    assert aura.read(b, columns=["d"], as_arrow=True)["d"].combine_chunks().equals(t["d"].combine_chunks())
    assert pa.concat_arrays([blk["d"] for blk in aura.scan(b, as_arrow=True)]).equals(t["d"].combine_chunks())
    ticks = aura.read(b, as_float=False)["d"]
    assert ticks[17] == 2136822320000123456789 and ticks[4000] == t["d"][4000].as_py().scaleb(9)
    # beyond 128 bits there is nothing to keep it in
    big = pa.array([decimal.Decimal(2**130)], type=pa.decimal256(76, 0))
    with pytest.raises(aura.AuraTypeError, match="does not fit in 128 bits"):
        aura.write_bytes(pa.table({"d": big}))


# ----------------------------------------------------------------------------------------- strings, bytes

WORDS = ["", "a", "BTC-USDT", "Ünïcödé ✓", "日本語", "x" * 300, "tab\there", "nul\x00inside", " leading", "trailing "]


@pytest.mark.parametrize("typ", [pa.string(), pa.large_string(), pa.dictionary(pa.int32(), pa.string()),
                                 pa.dictionary(pa.int8(), pa.string())])
def test_strings(typ: pa.DataType) -> None:
    v = rng(2).choice(WORDS, N).tolist()
    roundtrip(pa.table({"s": pa.array(v, type=pa.string()).cast(typ)}))
    v2 = [None if i % 5 == 0 else x for i, x in enumerate(v)]
    roundtrip(pa.table({"s": pa.array(v2, type=pa.string()).cast(typ)}))


def test_high_cardinality_strings() -> None:
    v = [f"order-{i:09d}-{(i * 2654435761) % 997}" for i in range(150_000)]
    roundtrip(pa.table({"s": pa.array(v)}))
    r = rng(3)
    rnd = ["".join(map(chr, r.integers(33, 127, r.integers(0, 40)))) for _ in range(30_000)]
    roundtrip(pa.table({"s": pa.array(rnd)}))


def test_numeric_id_strings_are_stored_as_integers() -> None:
    ids = (6_360_000_000 + np.cumsum(rng(1).integers(1, 9, N))).astype(str)
    tbl = pa.table({"id": pa.array(ids)})
    b = aura.write_bytes(tbl)
    assert_tables_identical(aura.read(b, as_arrow=True), tbl)
    assert aura.info(b)["columns"][0]["storage"] == "int64"
    assert len(b) < N * 2
    assert aura.read(b)["id"].tolist() == ids.tolist()
    # Anything that would not print back identically stays a string
    for odd in (["007", "8"], ["+5", "6"], ["-0", "1"], ["1.0", "2"], ["99999999999999999999", "1"], ["", "1"]):
        t = pa.table({"id": pa.array(odd * 50)})
        roundtrip(t)


def test_binary_and_fixed_binary() -> None:
    r = rng(4)
    blobs = [bytes(r.integers(0, 256, r.integers(0, 24), dtype=np.uint8)) for _ in range(5000)]
    roundtrip(pa.table({"b": pa.array(blobs, type=pa.binary())}))
    roundtrip(pa.table({"b": pa.array(blobs, type=pa.large_binary(), mask=mask(5000, 0.1))}))
    fixed = [bytes(r.integers(0, 256, 6, dtype=np.uint8)) for _ in range(5000)]
    roundtrip(pa.table({"mac": pa.array(fixed, type=pa.binary(6))}))


def test_uuids_bytes16() -> None:
    r = rng(5)
    raw = r.integers(0, 256, (N, 16), dtype=np.uint8)
    got = aura.read(aura.write_bytes({"id": raw}))["id"]
    assert_arrays_identical(got, raw)
    arr = pa.array([bytes(x) for x in raw[:3000]], type=pa.binary(16))
    roundtrip(pa.table({"id": arr}))
    roundtrip(pa.table({"id": pa.array([None if i % 4 == 0 else bytes(x) for i, x in enumerate(raw[:3000])],
                                       type=pa.binary(16))}))


def test_numpy_strings_and_none() -> None:
    v = np.array(["x", None, "yy", "", None, "x"] * 100, dtype=object)
    got = aura.read(aura.write_bytes({"s": v}))["s"]
    assert got.tolist() == v.tolist()
    u = np.array(["aa", "b", ""] * 100)
    assert aura.read(aura.write_bytes({"s": u}))["s"].tolist() == u.tolist()


# -------------------------------------------------------------------------------------- nulls, wide, misc

def test_all_null_columns() -> None:
    roundtrip(pa.table({"a": pa.array(np.arange(50)), "z": pa.nulls(50)}))
    for typ in (pa.int32(), pa.float64(), pa.string(), pa.bool_(), pa.timestamp("ns"), pa.binary(16)):
        roundtrip(pa.table({"z": pa.nulls(1000).cast(typ)}))


def test_numpy_masked_arrays() -> None:
    v = np.ma.masked_array(np.arange(N, dtype=np.int32), mask=mask(N, 0.25))
    got = aura.read(aura.write_bytes({"v": v}))["v"]
    assert isinstance(got, np.ma.MaskedArray) and got.dtype == np.int32
    assert np.array_equal(np.ma.getmaskarray(got), np.ma.getmaskarray(v))
    assert np.array_equal(got.compressed(), v.compressed())


def test_255_columns_and_one_more() -> None:
    r = rng(0)
    cols = {f"c{i:03d}": r.integers(0, 100, 500).astype(np.int16) for i in range(255)}
    got = aura.read(aura.write_bytes(cols))
    assert list(got) == list(cols)
    for k in cols:
        assert_arrays_identical(got[k], cols[k], k)
    cols["one_too_many"] = np.zeros(500, np.int16)
    with pytest.raises(aura.AuraTypeError, match="at most 255 columns"):
        aura.write_bytes(cols)


def test_column_order_and_projection() -> None:
    r = rng(1)
    tbl = pa.table({
        "zeta": r.integers(0, 9, N), "price": np.round(r.normal(10, 1, N), 2), "alpha": r.random(N) < 0.5,
        "ts": np.cumsum(r.integers(1, 9, N)), "sym": pa.array(r.choice(["A", "B"], N)),
    })
    b = aura.write_bytes(tbl)
    assert aura.read(b, as_arrow=True).column_names == tbl.column_names
    assert aura.read(b, columns=[]) == {}
    for cols in (["sym"], ["price", "zeta"], ["ts", "alpha", "sym"]):
        got = aura.read(b, columns=cols, as_arrow=True)
        assert_tables_identical(got, tbl.select(cols))
    assert_tables_identical(aura.read(b, columns="price", as_arrow=True), tbl.select(["price"]))


def test_inputs_other_than_arrow(tmp_path: Path) -> None:
    rows = [{"a": 1, "b": "x", "t": dt.datetime(2026, 1, 1, tzinfo=dt.timezone.utc)},
            {"a": None, "b": None, "t": dt.datetime(2026, 1, 2, tzinfo=dt.timezone.utc)}]
    got = aura.read(aura.write_bytes(rows), as_arrow=True)
    assert_tables_identical(got, pa.Table.from_pylist(rows))
    rec = np.zeros(10, dtype=[("x", "i4"), ("y", "f4")])
    rec["x"] = np.arange(10)
    out = aura.read(aura.write_bytes(rec))
    assert_arrays_identical(out["x"], rec["x"]) and assert_arrays_identical(out["y"], rec["y"]) is None
    lists = {"a": [1, 2, 3], "b": [1.5, None, 2.5], "c": ["p", "q", None]}
    assert_tables_identical(aura.read(aura.write_bytes(lists), as_arrow=True), pa.table(lists))
    p = tmp_path / "t.aura"
    aura.write(p, pa.RecordBatch.from_pydict({"a": [1, 2]}))
    assert aura.read_table(str(p)).to_pydict() == {"a": [1, 2]}


def test_metadata_and_info(tmp_path: Path) -> None:
    p = tmp_path / "m.aura"
    ts = pa.array(1_700_000_000_000 + np.arange(N), type=pa.timestamp("ms", tz="UTC"))
    aura.write(p, pa.table({"ts": ts, "px": np.round(rng(1).normal(5, 1, N), 2)}),
               metadata={"symbol": "ES", "blob": b"\x00\x01"}, block_size=4096)
    i = aura.info(p)
    assert i["rows"] == N and i["blocks"] == 5 and i["time_column"] == "ts"
    assert i["metadata"] == {"symbol": b"ES", "blob": b"\x00\x01"}
    assert [c["name"] for c in i["columns"]] == ["ts", "px"]
    assert i["columns"][0]["type"] == "timestamp[ms, tz=UTC]" and i["columns"][1]["decimals"] == 2
    assert i["time_range"] == (1_700_000_000_000, 1_700_000_000_000 + N - 1)


@pytest.mark.parametrize("profile", ["fast", "default", "small"])
def test_profiles(profile: str) -> None:
    r = rng(2)
    roundtrip(pa.table({"a": np.cumsum(r.integers(-9, 9, N)), "f": r.normal(0, 1, N),
                        "s": pa.array(r.choice(["u", "v", "w"], N))}), profile=profile)


def test_random_tables() -> None:
    """Many small random schemas: any mix of types, null rates and sizes must round-trip."""
    makers = [
        lambda r, n: pa.array(r.integers(-1000, 1000, n).astype(r.choice(["int8", "int16", "int32", "int64"]))),
        lambda r, n: pa.array(np.cumsum(r.integers(0, 100, n)), type=pa.timestamp(str(r.choice(["ms", "us", "ns"])))),
        lambda r, n: pa.array(np.round(r.normal(0, 100, n), int(r.integers(0, 6)))),
        lambda r, n: pa.array(r.normal(0, 1, n)),
        lambda r, n: pa.array(r.normal(0, 1, n).astype(np.float32)),
        lambda r, n: pa.array(r.random(n) < r.random()),
        lambda r, n: pa.array(r.choice(["a", "bb", "ccc", "", "dddd"], n)),
        lambda r, n: pa.array([f"k{int(x)}" for x in r.integers(0, max(n, 1), n)], type=pa.string()),
        lambda r, n: pa.array(r.integers(0, 2**63, n, dtype=np.uint64) * 2),
    ]
    for seed in range(60):
        r = rng(1000 + seed)
        n = int(r.choice([0, 1, 3, 100, 5000, 70_000]))
        cols = {}
        for c in range(int(r.integers(1, 12))):
            arr = makers[int(r.integers(0, len(makers)))](r, n)
            if n and r.random() < 0.4:
                m = pa.array(r.random(n) < r.choice([0.01, 0.5, 0.99]))
                arr = pa.compute.if_else(m, pa.nulls(n, arr.type), arr)
            cols[f"c{c}"] = arr
        roundtrip(pa.table(cols), block_size=int(r.choice([64, 1000, 65_536])))


def test_fixed_layout_digit_strings():
    """Clock times, dates and padded ids are stored as integers and formatted back byte for byte."""
    g = np.random.default_rng(21)
    n = 30_000
    ns = np.sort(g.integers(0, 86_400 * 10**9, n))
    clock = [f"{x // 3_600_000_000_000:02d}:{x // 60_000_000_000 % 60:02d}:{x // 10**9 % 60:02d}.{x % 10**9:09d}" for x in ns.tolist()]
    dates = [f"2025-{m:02d}-{d:02d}" for m, d in zip(g.integers(1, 13, n).tolist(), g.integers(1, 29, n).tolist())]
    ids = [f"ORD-{x:010d}-X" for x in g.permutation(n).tolist()]
    wide = [f"{x:018d}{y:04d}" for x, y in zip(g.integers(0, 10**17, n).tolist(), g.integers(0, 10**4, n).tolist())]  # 22 digits
    hexy = [f"{x:08x}" for x in g.integers(0, 2**32, n).tolist()]     # letters vary: stays a dictionary
    t = pa.table({
        "clock": clock,
        "date": dates,                       # few distinct values: stays a dictionary
        "id": pa.array(ids, pa.large_string()),
        "wide": wide,
        "hex": hexy,
        "clock_null": pa.array([None if i % 7 == 0 else c for i, c in enumerate(clock)]),
        "utf8": [f"é{x:06d}€" for x in g.permutation(n).tolist()],
    })
    raw = aura.write_bytes(t)
    assert_tables_identical(aura.read(raw, as_arrow=True), t)
    got = aura.read(raw)
    assert got["clock"].tolist() == clock and got["id"].tolist() == ids and got["utf8"].tolist() == t["utf8"].to_pylist()
    assert got["clock_null"][0] is None or np.ma.is_masked(got["clock_null"][0])
    by = {c["name"]: c for c in aura.info(raw)["columns"]}
    assert by["clock"]["storage"] == "int64" and by["id"]["storage"] == "int64" and by["utf8"]["storage"] == "int64"
    assert by["date"]["storage"] == "str" and by["hex"]["storage"] == "str" and by["wide"]["storage"] == "str"
    assert by["clock"]["compressed_bytes"] < n * 5       # a sorted clock column: a few bytes per row
    assert by["clock"]["type"] == "string" and by["id"]["type"] == "large_string"


def test_uuid_text_is_stored_as_16_bytes():
    import uuid
    g = np.random.default_rng(8)
    n = 20_000
    us = [str(uuid.UUID(bytes=g.bytes(16))) for _ in range(n)]
    t = pa.table({
        "lower": us,
        "upper": pa.array([u.upper() for u in us], pa.large_string()),
        "hex": [u.replace("-", "") for u in us],
        "with_nulls": [None if i % 5 == 0 else u for i, u in enumerate(us)],
        "mixed_case": [u.upper() if i % 2 else u for i, u in enumerate(us)],            # stays text
        "not_hex": [u[:-1] + "g" if i == 77 else u for i, u in enumerate(us)],          # stays text
        "repeated": [us[i % 50] for i in range(n)],                                      # few values: dictionary
    })
    raw = aura.write_bytes(t)
    assert_tables_identical(aura.read(raw, as_arrow=True), t)
    got = aura.read(raw)
    assert got["lower"].tolist() == us and got["hex"][3] == us[3].replace("-", "")
    by = {c["name"]: c for c in aura.info(raw)["columns"]}
    for nm in ("lower", "upper", "hex", "with_nulls"):
        assert by[nm]["storage"] == "bytes16", nm
        assert by[nm]["compressed_bytes"] < n * 16.2, nm
    for nm in ("mixed_case", "not_hex", "repeated"):
        assert by[nm]["storage"] == "str", nm
    assert by["mixed_case"]["compressed_bytes"] > n * 17
    assert_tables_identical(pa.Table.from_batches(list(aura.scan(raw, as_arrow=True))), t)


def test_text_stored_as_numbers_is_never_the_time_column():
    n = 5000
    t = pa.table({"time": [f"09:{i // 60 % 60:02d}:{i % 60:02d}.{i:06d}" for i in range(n)],
                  "timestamp": [str(1_700_000_000_000 + i) for i in range(n)], "v": list(range(n))})
    raw = aura.write_bytes(t)
    assert aura.info(raw)["time_column"] is None
    assert_tables_identical(aura.read(raw, as_arrow=True), t)
    with pytest.raises(aura.AuraTypeError):
        aura.write_bytes(t, ts="time")


def test_narrow_decimals_views_and_numeric_dictionaries_keep_their_type():
    import decimal
    D = decimal.Decimal
    cols = {
        "d128": pa.array([D("1.25"), None, D("-7.00")], pa.decimal128(10, 2)),
        "dict_int": pa.array([5, 7, 5, None]).slice(0, 3).dictionary_encode(),
        "dict_f": pa.array([0.5, 0.25, 0.5]).dictionary_encode().cast(pa.dictionary(pa.int8(), pa.float64())),
    }
    if hasattr(pa, "decimal32"):
        cols["d32"] = pa.array([D("1.25"), None, D("-7.00")], pa.decimal32(8, 2))
        cols["d64"] = pa.array([D("1.2500"), D("0"), None], pa.decimal64(15, 4))
    if hasattr(pa, "string_view"):
        cols["sv"] = pa.array(["a", None, "a much longer string than the inline twelve bytes"], pa.string_view())
        cols["bv"] = pa.array([b"\x00\x01", b"", None], pa.binary_view())
    t = pa.table(cols)
    raw = aura.write_bytes(t)
    got = aura.read(raw, as_arrow=True)
    assert got.schema.equals(t.schema), (got.schema, t.schema)
    for nm in t.column_names:
        assert got[nm].to_pylist() == t[nm].to_pylist(), nm
    # NumPy has no decimal type: exact Decimal objects by default, integer ticks with as_float=False
    assert aura.read(raw)["d128"].tolist() == [D("1.25"), None, D("-7.00")]
    ticks = aura.read(raw, as_float=False)["d128"]
    assert ticks[0] == 125 and ticks[2] == -700 and np.ma.is_masked(ticks[1])
    assert_tables_identical(pa.Table.from_batches(list(aura.scan(raw, as_arrow=True))).cast(t.schema), t)


def test_row_dicts_keep_every_key_and_big_python_ints():
    rows = [{"ts": 1, "px": 10.5}, {"ts": 2, "px": 11.5, "venue": "X"}, {"ts": 3, "venue": "Y"}]
    got = aura.read(aura.write_bytes(rows))
    assert list(got) == ["ts", "px", "venue"]
    assert got["venue"][0] is None or np.ma.is_masked(got["venue"][0])
    assert got["venue"][1:].tolist() == ["X", "Y"] and np.ma.is_masked(got["px"][2])
    big = aura.read(aura.write_bytes({"id": [2**63, 5, 2**64 - 1]}))["id"]
    assert big.dtype == np.uint64 and big.tolist() == [2**63, 5, 2**64 - 1]
    for bad in ([2**64, 5], [-1, 2**63]):
        with pytest.raises(aura.AuraTypeError, match="'id'.*64-bit"):
            aura.write_bytes({"id": bad})


@pytest.mark.skipif(not hasattr(pa, "uuid"), reason="pyarrow without the uuid type")
def test_uuid_objects_round_trip():
    import uuid
    us = [uuid.UUID(int=i * 7919 + 1) for i in range(100)] + [None]
    raw = aura.write_bytes({"u": us})
    got = aura.read(raw, as_arrow=True)["u"]
    assert got.type == pa.uuid() and got.to_pylist() == us
    assert aura.info(raw)["columns"][0]["storage"] == "bytes16"


def test_float32_columns_keep_decimals_only_where_they_are_short():
    g = np.random.default_rng(17)
    n = 5000
    ratios = (g.standard_normal(n) / 3).astype(np.float32)               # computed in float32: ~8+ digits
    prices = (np.round(g.integers(1000, 2000, n) * 0.25, 2)).astype(np.float32)  # short decimals
    t = pa.table({"ratio": ratios, "price": prices})
    raw = aura.write_bytes(t)
    by = {c["name"]: c for c in aura.info(raw)["columns"]}
    assert by["ratio"]["decimals"] is None and by["price"]["decimals"] == 2
    got = aura.read(raw, as_arrow=True)
    assert got.schema == t.schema
    assert np.array_equal(got["ratio"].to_numpy().view(np.uint32), ratios.view(np.uint32))
    assert np.array_equal(got["price"].to_numpy(), prices)
    assert by["ratio"]["compressed_bytes"] < n * 4.2


def test_held_values_with_null_stretches_are_stored_as_runs() -> None:
    """A state held for tens to hundreds of rows (and nulls that come in stretches) costs about its runs."""
    g = rng(3)
    lens = g.integers(20, 200, 2_500)
    v = np.repeat(g.integers(-10**12, 10**12, len(lens)), lens)[:N]
    m = np.repeat(g.random(len(lens)) < 0.1, lens)[:N]
    tbl = pa.table({"x": pa.array(v, mask=m)})
    b = aura.write_bytes(tbl)
    assert_tables_identical(aura.read(b, as_arrow=True), tbl)
    runs = int(np.count_nonzero(np.diff(v) != 0)) + 1
    assert aura.info(b)["columns"][0]["compressed_bytes"] < 12 * runs


def test_values_held_for_two_rows_cost_about_the_values_once() -> None:
    """Runs as short as two rows are stored as runs (L_RLE) when that is smaller: the run lengths are then
    almost free. Runs were only tried with at least three rows per run on average."""
    u = rng(5).integers(0, 1 << 20, 30_000)
    once = aura.write_bytes(pa.table({"x": u}))
    twice = aura.write_bytes(pa.table({"x": np.repeat(u, 2)}))
    assert_tables_identical(aura.read(twice, as_arrow=True), pa.table({"x": np.repeat(u, 2)}))
    a, b = (aura.info(x)["columns"][0]["compressed_bytes"] for x in (once, twice))
    assert b <= a + 64, (a, b)  # was 82,882 B against 75,390 B


@pytest.mark.parametrize("order", [["ts", "high", "low", "open", "close", "side"],
                                   ["side", "close", "open", "low", "high", "ts"]])
def test_column_order_does_not_change_what_is_found(order: list[str]) -> None:
    """Columns are ordered from the data (time, flags and keys, series before their bounds), so a high and a
    low are coded against the open and close whatever order the caller gave; the caller's order comes back."""
    g = rng(1)
    n = 50_000
    close = 5_000_000 + np.cumsum(g.integers(-40, 41, n))
    open_ = np.r_[close[0], close[:-1]]
    cols = {"ts": 1_700_000_000_000 + np.arange(n) * 60_000, "open": open_, "close": close,
            "high": np.maximum(open_, close) + g.integers(0, 30, n),
            "low": np.minimum(open_, close) - g.integers(0, 30, n),
            "side": g.choice(np.array(["buy", "sell"]), n)}
    t = {k: cols[k] for k in order}
    b = aura.write_bytes(t)
    got = aura.read(b)
    assert list(got) == order and all(np.array_equal(got[k], t[k]) for k in order)
    info = {c["name"]: c for c in aura.info(b)["columns"]}
    assert info["high"]["predictor"] == "clamp_hi" and info["low"]["predictor"] == "clamp_lo"


@pytest.mark.parametrize("dtype", [np.float32, np.float64])
def test_noisy_floats_store_sign_and_exponent_apart(dtype: type) -> None:
    """Computed statistics with full mantissas: the sign and exponent are coded, the mantissa kept raw."""
    g = rng(5)
    lvl = np.cumsum(g.normal(0, 0.05, N))
    x = (np.exp(lvl + g.normal(0, 0.6, N)) * 3e-11 * np.where(g.random(N) < 0.2, -1, 1)).astype(dtype)
    x[7], x[11] = np.inf, -0.0
    tbl = pa.table({"x": x})
    b = aura.write_bytes(tbl)
    assert_tables_identical(aura.read(b, as_arrow=True), tbl)
    mant = 23 if dtype == np.float32 else 52
    col = aura.info(b)["columns"][0]
    assert col["compressed_bytes"] < N * (mant + 5) / 8
    if dtype == np.float32:  # the steps of noise are noisier than the values: the planner must price both
        assert col["predictor"] == "raw"
