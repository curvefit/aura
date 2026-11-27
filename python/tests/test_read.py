"""Time-range reads, block scans and streaming writes."""

from __future__ import annotations

import datetime as dt
from pathlib import Path

import numpy as np
import pyarrow as pa
import pytest

import aura
from conftest import assert_arrays_identical, assert_tables_identical

N = 50_000
T0 = dt.datetime(2026, 1, 7, 14, 30, tzinfo=dt.timezone.utc)
STEP = {"s": 1, "ms": 10**3, "us": 10**6, "ns": 10**9}


def make(unit: str, typed: bool, n: int = N) -> tuple[bytes, np.ndarray]:
    """n rows, one every 100 ms (1 s for unit 's') from T0."""
    base = int(T0.timestamp()) * STEP[unit]
    ts = base + np.arange(n, dtype=np.int64) * (STEP[unit] // 10 or 1)
    col = pa.array(ts, type=pa.timestamp(unit, tz="UTC")) if typed else pa.array(ts)
    return aura.write_bytes(pa.table({"ts": col, "x": np.arange(n)}), block_size=4096), ts


@pytest.mark.parametrize("unit", ["s", "ms", "us", "ns"])
@pytest.mark.parametrize("typed", [True, False])
def test_time_window_in_every_unit(unit: str, typed: bool) -> None:
    b, ts = make(unit, typed)
    lo, hi = 12_345, 23_456
    want = np.arange(lo, hi + 1)
    got = aura.read(b, start=int(ts[lo]), end=int(ts[hi]))
    assert_arrays_identical(got["x"], want)
    # The same instants as datetime, numpy datetime64 and ISO text must select the same rows
    as_np = [np.datetime64(int(ts[i]), unit) for i in (lo, hi)]
    assert_arrays_identical(aura.read(b, start=as_np[0], end=as_np[1])["x"], want)
    iso = [str(np.datetime_as_string(v)) + "Z" for v in as_np]
    assert_arrays_identical(aura.read(b, start=iso[0], end=iso[1])["x"], want)
    if unit in ("s", "ms", "us"):
        as_dt = [dt.datetime.fromtimestamp(int(ts[i]) // STEP[unit], dt.timezone.utc)
                 + dt.timedelta(microseconds=(int(ts[i]) % STEP[unit]) * 10**6 // STEP[unit]) for i in (lo, hi)]
        assert_arrays_identical(aura.read(b, start=as_dt[0], end=as_dt[1])["x"], want)


def test_window_edges() -> None:
    b, ts = make("ms", True)
    assert_arrays_identical(aura.read(b, start=int(ts[100]))["x"], np.arange(100, N))
    assert_arrays_identical(aura.read(b, end=int(ts[100]))["x"], np.arange(0, 101))
    assert len(aura.read(b, start=int(ts[-1]) + 1)["x"]) == 0
    assert len(aura.read(b, end=int(ts[0]) - 1)["x"]) == 0
    assert len(aura.read(b, start=int(ts[500]), end=int(ts[400]))["x"]) == 0
    assert_arrays_identical(aura.read(b, start=int(ts[7]), end=int(ts[7]))["x"], np.array([7]))
    assert_arrays_identical(aura.read(b, start="2026-01-07", end="2026-01-07T14:30:01")["x"], np.arange(0, 11))
    assert_arrays_identical(aura.read(b, start=dt.date(2026, 1, 8))["x"], np.arange(0, 0))
    # a column that is not the time column can still be read alone with a window
    assert_arrays_identical(aura.read(b, columns=["x"], start=int(ts[10]), end=int(ts[12]))["x"], np.arange(10, 13))


def test_window_with_duplicate_and_unsorted_times() -> None:
    r = np.random.default_rng(0)
    ts = np.sort(r.integers(0, 5000, N)) + 1_700_000_000_000
    b = aura.write_bytes({"ts": ts, "x": np.arange(N)}, block_size=1000)
    lo, hi = int(ts[20_000]), int(ts[30_000])
    assert_arrays_identical(aura.read(b, start=lo, end=hi)["x"], np.flatnonzero((ts >= lo) & (ts <= hi)))
    shuffled = r.permutation(ts)
    b = aura.write_bytes({"ts": shuffled, "x": np.arange(N)}, block_size=1000)
    assert_arrays_identical(aura.read(b, start=lo, end=hi)["x"], np.flatnonzero((shuffled >= lo) & (shuffled <= hi)))


def test_time_column_choice() -> None:
    t = 1_700_000_000_000 + np.arange(100)
    assert aura.info(aura.write_bytes({"a": np.arange(100), "event_time": t}))["time_column"] == "event_time"
    assert aura.info(aura.write_bytes({"a": np.arange(100), "when": t}))["time_column"] is None
    assert aura.info(aura.write_bytes({"a": np.arange(100), "when": t}, ts="when"))["time_column"] == "when"
    assert aura.info(aura.write_bytes({"ts": t, "a": np.arange(100)}, ts=False))["time_column"] is None
    typed = pa.table({"id": np.arange(100), "created": pa.array(t, type=pa.timestamp("ms"))})
    assert aura.info(aura.write_bytes(typed))["time_column"] == "created"
    with pytest.raises(aura.AuraError, match="no time column"):
        aura.read(aura.write_bytes({"a": np.arange(100)}), start=5)
    with pytest.raises(ValueError, match="no such column"):
        aura.write_bytes({"a": np.arange(3)}, ts="nope")
    with pytest.raises(ValueError, match="cannot parse 'yesterday'"):
        aura.read(aura.write_bytes({"ts": t}), start="yesterday")


def test_scan_blocks_are_independent_copies() -> None:
    r = np.random.default_rng(1)
    tbl = pa.table({"ts": np.arange(N) + 1_700_000_000_000, "px": np.round(r.normal(9, 1, N), 2),
                    "sym": pa.array(r.choice(["ES", "NQ"], N)), "f": r.normal(0, 1, N).astype(np.float32)})
    b = aura.write_bytes(tbl, block_size=8192)
    blocks = list(aura.scan(b))  # keeping every block must be safe
    assert len(blocks) == 7 and sum(len(x["ts"]) for x in blocks) == N
    for name in tbl.column_names:
        joined = np.concatenate([x[name] for x in blocks])
        assert_arrays_identical(joined, aura.read(b)[name], name)
    batches = list(aura.scan(b, columns=["sym", "px"], as_arrow=True))
    assert_tables_identical(pa.Table.from_batches(batches), tbl.select(["sym", "px"]))
    with pytest.raises(KeyError, match="available"):
        next(aura.scan(b, columns=["prcie"]))


def test_as_float_false_returns_integer_ticks() -> None:
    px = np.round(np.random.default_rng(2).normal(100, 1, 1000), 2)
    b = aura.write_bytes({"px": px})
    ticks = aura.read(b, as_float=False)["px"]
    assert ticks.dtype == np.int64
    assert_arrays_identical(ticks / 100, px)


# ------------------------------------------------------------------------------------------------ Writer

def batches(n_batches: int, rows: int, seed: int = 0) -> list[pa.Table]:
    r = np.random.default_rng(seed)
    out, t = [], 1_700_000_000_000
    for k in range(n_batches):
        ts = t + np.cumsum(r.integers(1, 20, rows))
        t = int(ts[-1]) if rows else t
        out.append(pa.table({
            "ts": pa.array(ts, type=pa.timestamp("ms")),
            "px": np.round(r.normal(100, 1, rows), 2),
            "sym": pa.array(r.choice([f"S{k}", f"S{k + 1}", "ALL"], rows)),
            "id": pa.array([f"id-{k}-{i}" for i in range(rows)]),
            "note": pa.array([None if (i + k) % 3 else "x" for i in range(rows)], type=pa.string()),
            "qty": pa.array(r.integers(1, 100, rows).astype(np.int32)),
        }))
    return out


@pytest.mark.parametrize("rows", [1, 777, 70_000])
def test_writer_appends_batches(tmp_path: Path, rows: int) -> None:
    parts = batches(6, rows)
    p = tmp_path / "s.aura"
    with aura.Writer(p) as w:
        for part in parts:
            w.write(part)
        assert w.rows == 6 * rows
    assert_tables_identical(aura.read(p, as_arrow=True), pa.concat_tables(parts))
    assert not list(tmp_path.glob("*.tmp*"))


def test_writer_later_batches_may_introduce_nulls_nan_and_new_strings() -> None:
    first = pa.table({"a": pa.array([1, 2, 3]), "f": pa.array([1.5, 2.25, 3.0]), "s": pa.array(["x", "y", "x"])})
    second = pa.table({"a": pa.array([None, 5, None]), "f": pa.array([float("nan"), None, 0.5]),
                       "s": pa.array([None, "brand new", "x"])})
    w = aura.Writer(None)
    w.write(first)
    w.write(second)
    w.write(first.slice(0, 0))
    raw = w.finish()
    assert_tables_identical(aura.read(raw, as_arrow=True), pa.concat_tables([first, second]))
    assert aura.info(raw)["columns"][1]["decimals"] == 2  # still stored as a decimal, NaN and nulls intact
    f = aura.read(raw)["f"]
    assert isinstance(f, np.ma.MaskedArray) and np.isnan(f.data[3]) and f.mask.tolist() == [0, 0, 0, 0, 1, 0]


def test_writer_rejects_inconsistent_batches(tmp_path: Path) -> None:
    p = tmp_path / "bad.aura"
    with pytest.raises(aura.AuraTypeError, match="same columns"):
        with aura.Writer(p) as w:
            w.write({"a": np.arange(3)})
            w.write({"b": np.arange(3)})
    assert not p.exists() and not list(tmp_path.iterdir())  # nothing half-written is left behind
    with pytest.raises(aura.AuraTypeError, match="same column types"):
        with aura.Writer(None) as w:
            w.write({"a": np.arange(3, dtype=np.int32)})
            w.write({"a": np.arange(3, dtype=np.float64)})
    # a full block plans the column with 2 decimals; a later value off that grid is kept as an exception
    w = aura.Writer(None, block_size=16)
    w.write({"p": np.full(16, 1.25)})
    w.write({"p": np.array([1.123456789, -0.0, np.inf])})
    raw = w.finish()
    got = aura.read(raw)["p"]
    assert got.tolist()[-3:] == [1.123456789, 0.0, np.inf] and np.signbit(got[-2])
    assert aura.info(raw)["columns"][0]["decimals"] == 2 and aura.info(raw)["columns"][0]["exceptions"]
    w = aura.Writer(None)
    with pytest.raises(aura.AuraError, match="nothing was written"):
        w.finish()


def test_writer_with_explicit_schema_and_presets() -> None:
    r = np.random.default_rng(3)
    n = 5000
    ts = 1_767_225_600_000 + np.arange(n) * 60_000
    o = np.round(100 + np.cumsum(r.integers(-5, 6, n)) * 0.25, 2)
    c = np.round(o + r.integers(-4, 5, n) * 0.25, 2)
    data = {"ts": ts, "open": o, "close": c, "high": np.maximum(o, c) + 0.25, "low": np.minimum(o, c) - 0.25,
            "volume": r.integers(1, 1000, n).astype(np.float64)}
    b = aura.write_bytes(data, schema=aura.candles(2, 0), block_size=512)
    got = aura.read(b, start="2026-01-01T02:00:00Z", end="2026-01-01T05:00:00Z")
    assert len(got["ts"]) == 181
    for k in data:
        assert_arrays_identical(got[k], data[k][120:301], k)
    bad = dict(data, open=data["open"].copy())
    bad["open"][17] = 100.123  # not a 2-decimal price
    with pytest.raises(aura.AuraTypeError, match=r"'open'.*row 17.*2 decimal places"):
        aura.write_bytes(bad, schema=aura.candles(2, 0))
    lossy = aura.read(aura.write_bytes(bad, schema=aura.candles(2, 0), lossy=True))
    assert lossy["open"][17] == 100.12

    tr = {"ts": ts, "side": r.random(n) < 0.5, "price": o, "qty": np.round(r.integers(1, 9999, n) / 10_000, 4)}
    got = aura.read(aura.write_bytes(tr, schema=aura.trades(2, 4)))
    for k in tr:
        assert_arrays_identical(got[k], tr[k], k)
    nan_px = np.array([1.5, np.nan, 2.5, np.nan])
    assert_arrays_identical(aura.read(aura.write_bytes({"p": nan_px}, schema=aura.Schema({"p": "price(1)"})))["p"], nan_px)
    custom = aura.Schema({"ts": "timestamp", "px": "price(3)?", "tag": "str", "raw": "float"})
    d = {"ts": ts, "px": pa.array(np.round(o, 3), mask=r.random(n) < 0.1), "tag": pa.array(r.choice(["a", "b"], n)),
         "raw": r.normal(0, 1, n)}
    got = aura.read(aura.write_bytes(d, schema=custom), as_arrow=True)
    assert got["px"].equals(pa.chunked_array([d["px"]])) and got["tag"].to_pylist() == d["tag"].to_pylist()
    assert_arrays_identical(got["raw"].to_numpy(), d["raw"])


def test_write_replaces_file_atomically(tmp_path: Path) -> None:
    p = tmp_path / "a.aura"
    aura.write(p, {"a": np.arange(5)})
    with pytest.raises(aura.AuraTypeError):
        aura.write(p, {"a": np.arange(5), "b": np.arange(4)})
    assert aura.read(p)["a"].tolist() == [0, 1, 2, 3, 4]  # the failed write left the old file intact
    aura.write(p, {"a": np.arange(2)})
    assert aura.read(p)["a"].tolist() == [0, 1]
    assert [x.name for x in tmp_path.iterdir()] == ["a.aura"]


def test_small_batches_fill_whole_blocks():
    """Block boundaries depend on the row count, not on how the rows were sliced into batches."""
    g = np.random.default_rng(11)
    n = 150_000
    t = pa.table({
        "ts": pa.array(1_700_000_000_000 + np.cumsum(g.integers(0, 50, n)), pa.timestamp("ms")),
        "price": np.round(100 + np.cumsum(g.integers(-3, 4, n)) * 0.01, 2),
        "size": pa.array(np.where(g.random(n) < 0.02, None, g.integers(1, 500, n).astype(object)), pa.int32()),
        "venue": pa.array(g.choice(["XNAS", "ARCX", "BATS", None], n).tolist()),
        "flag": g.random(n) < 0.3,
    })
    whole = aura.write_bytes(t)
    for step in (1_000, 7, 65_536, 70_001):
        if step == 7:
            sub = t.slice(0, 20_000)
        else:
            sub = t
        w = aura.Writer(None)
        for a in range(0, sub.num_rows, step):
            w.write(sub.slice(a, step))
        raw = w.finish()
        assert_tables_identical(aura.read(raw, as_arrow=True), sub)
        info = aura.info(raw)
        assert info["blocks"] == -(-sub.num_rows // 65_536), (step, info["blocks"])
        if step != 7:
            assert len(raw) < len(whole) * 1.10, (step, len(raw), len(whole))


def test_scan_time_window_matches_read():
    n = 200_000
    ts = 1_700_000_000_000 + np.cumsum(np.random.default_rng(4).integers(0, 5, n))
    t = {"ts": ts, "v": np.arange(n), "s": np.array(["a", "b", "c"], dtype=object)[np.arange(n) % 3]}
    raw = aura.write_bytes(t)
    for lo, hi in ((int(ts[70_000]), int(ts[140_010])), (None, int(ts[5])), (int(ts[-3]), None), (int(ts[-1]) + 1, None)):
        want = aura.read(raw, start=lo, end=hi)
        parts = list(aura.scan(raw, start=lo, end=hi, columns=["v", "s"]))
        got_v = np.concatenate([p["v"] for p in parts]) if parts else np.zeros(0, np.int64)
        assert np.array_equal(got_v, want["v"])
        assert all(len(p["v"]) > 0 and list(p) == ["v", "s"] for p in parts)
    assert len(list(aura.scan(raw, start=int(ts[70_000]), end=int(ts[70_100])))) == 1   # other blocks are skipped


def test_scan_reports_bad_arguments_before_the_first_block(tmp_path):
    p = tmp_path / "a.aura"
    aura.write(p, {"ts": np.arange(10) + 10**12, "v": np.arange(10)})
    with pytest.raises(FileNotFoundError):
        aura.scan(tmp_path / "missing.aura")
    with pytest.raises(KeyError):
        aura.scan(p, columns=["nope"])
    with pytest.raises(KeyError):
        aura.read(p, columns=["nope"])
    with pytest.raises(ValueError):
        aura.read(p, threads=1.5)
    nots = tmp_path / "b.aura"
    aura.write(nots, {"v": np.arange(10)}, ts=False)
    with pytest.raises(aura.AuraError):
        aura.scan(nots, start=3)


def test_writer_plans_from_the_first_block_not_the_first_batch(tmp_path: Path) -> None:
    xs = [1.0, 2.5, 3.125, 4.0, 5.5, 6.0625]
    for cuts in ([1], [2], [0], [0, 0, 3], []):
        with aura.Writer(None) as w:
            edges = [0] + cuts + [len(xs)]
            for a, b in zip(edges, edges[1:]):
                w.write({"ts": np.arange(a, b), "x": np.array(xs[a:b], dtype=np.float64)})
            assert w.rows == len(xs)
            raw = w.finish()
        got = aura.read(raw)
        assert got["x"].tolist() == xs and got["ts"].tolist() == list(range(6)), cuts
        assert aura.info(raw)["columns"][1]["decimals"] == 4
    # an empty Arrow first batch fixes nothing
    with aura.Writer(None) as w:
        w.write(pa.table({"ts": pa.array([], pa.int64()), "x": pa.array([], pa.float64())}))
        w.write({"ts": [1], "x": [1.5]})
        raw = w.finish()
    assert aura.read(raw)["x"].tolist() == [1.5]
    # the same values and plan however the rows were split
    n = 70_000
    rng = np.random.default_rng(5)
    t = {"ts": np.cumsum(rng.integers(0, 9, n)), "px": np.round(rng.integers(1, 10**6, n) * 0.001, 3)}
    one = aura.write_bytes(t)
    with aura.Writer(None) as w:
        for a in range(0, n, 999):
            w.write({k: v[a:a + 999] for k, v in t.items()})
        streamed = w.finish()
    for k in t:
        assert np.array_equal(aura.read(streamed)[k], aura.read(one)[k])
    assert [c["decimals"] for c in aura.info(streamed)["columns"]] == [c["decimals"] for c in aura.info(one)["columns"]]


def test_metadata_values_must_be_text_or_bytes_and_directories_are_refused(tmp_path: Path) -> None:
    with pytest.raises(TypeError, match="str or bytes"):
        aura.write(tmp_path / "m.aura", {"a": [1]}, metadata={"rows": 12345})
    aura.write(tmp_path / "m.aura", {"a": [1]}, metadata={"rows": "12345", "raw": b"\x00\x01"})
    assert aura.info(tmp_path / "m.aura")["metadata"] == {"rows": b"12345", "raw": b"\x00\x01"}
    (tmp_path / "outdir").mkdir()
    with pytest.raises(IsADirectoryError):
        aura.write(tmp_path / "outdir", {"a": [1, 2, 3]})
    assert sorted(x.name for x in tmp_path.iterdir()) == ["m.aura", "outdir"]


def test_time_bounds_round_toward_the_range_and_days_cover_the_day() -> None:
    T = 1_748_736_000_000_000   # 2025-06-01T00:00:00Z in us
    raw = aura.write_bytes({"ts": np.array([T, T + 1, T + 2]), "v": [1, 2, 3]})
    assert (aura.read(raw, start="2025-06-01T00:00:00.0000009Z")["ts"] - T).tolist() == [1, 2]
    assert (aura.read(raw, end="2025-06-01T00:00:00.0000019Z")["ts"] - T).tolist() == [0, 1]
    assert (aura.read(raw, start=np.datetime64(T * 1000 + 1, "ns"))["ts"] - T).tolist() == [1, 2]
    base = 1_748_736_000_000   # ms
    day = aura.write_bytes({"ts": base + np.arange(-60_000, 86_400_000 + 60_000, 60_000)})
    import datetime as dt
    d = dt.date(2025, 6, 1)
    for start, end in ((d, d), ("2025-06-01", "2025-06-01")):
        got = aura.read(day, start=start, end=end)["ts"]
        assert len(got) == 1440 and got[0] == base and got[-1] == base + 86_340_000
    with pytest.raises(ValueError, match="start=nan"):
        aura.read(raw, start=float("nan"))
    f = aura.write_bytes({"price": [1.5, 2.5, 3.5], "q": [1, 2, 3]}, ts="price")
    assert aura.info(f)["time_range"] == (1.5, 3.5)


def test_unreadable_files_say_why(tmp_path: Path) -> None:
    good = aura.write_bytes({"v": np.arange(1000)})
    cases = {"truncated": good[: len(good) // 2], "damaged": good[:20] + b"\xff" * 8 + good[28:]}
    for name, data in cases.items():
        p = tmp_path / f"{name}.aura"
        p.write_bytes(data)
        with pytest.raises(aura.AuraError, match=name):
            aura.read(p)
        with pytest.raises(aura.AuraError, match=name):
            aura.read(data, verify_crc=False)
    old = bytearray(good)
    old[4] = 1
    with pytest.raises(aura.AuraError, match="version 1.*reads version 2"):
        aura.read(bytes(old))


def test_digit_templates_format_like_floor_division() -> None:
    """Clock-time and zero-padded id columns are formatted back in the core; any stored integer (negative
    ones from a damaged file included) and any layout give what Python's floor division gives."""
    from aura import _template_format

    def reference(vals, layout):
        out = np.tile(np.frombuffer(bytes.fromhex(layout["lit"]), dtype=np.uint8), (len(vals), 1))
        v = np.array(vals, dtype=np.int64)
        for pos in reversed(layout["digits"]):
            out[:, pos] = 0x30 + (v % 10)
            v //= 10
        return out

    g = np.random.default_rng(0)
    clock = {"lit": b"09:30:00.000000000".hex(), "digits": [0, 1, 3, 4, 6, 7] + list(range(9, 18))}
    for vals in (g.integers(0, 10**15, 5_000), g.integers(-2**63, 2**63 - 1, 5_000, dtype=np.int64),
                 np.array([0, -1, -10, -11, 2**63 - 1, -2**63], dtype=np.int64)):
        for layout in (clock, {"lit": "41424344", "digits": [1, 1, 3]}, {"lit": "4142434445", "digits": [0, 1, 2, 3, 4]}):
            assert np.array_equal(_template_format(vals, layout), reference(vals, layout))


def _stream(batches, **kw):
    w = aura.Writer(None, **kw)
    for b in batches:
        w.write(b)
    return w.finish()


def test_streamed_text_of_integers_uuids_and_clock_times_is_stored_as_numbers() -> None:
    """A streaming Writer judges text columns on every batch held before the plan (not the first batch
    alone), and converts later batches against the layout it chose."""
    g = np.random.default_rng(4)
    n, step = 30_000, 1_000
    ids = np.array([str(x) for x in 6_000_000_000 + np.cumsum(g.integers(1, 50, n))])
    hex32 = [g.bytes(16).hex() for _ in range(n)]
    uu = np.array([f"{h[:8]}-{h[8:12]}-{h[12:16]}-{h[16:20]}-{h[20:]}" for h in hex32])
    uu[25_000:26_000] = [f"{k:08d}-0000-0000-0000-{k:012d}" for k in range(1000)]  # no letters at all
    ns = 9 * 3600 * 10**9 + np.cumsum(g.integers(1, 10**6, n))
    clock = np.array([f"{t // 3600 // 10**9:02d}:{t // 60 // 10**9 % 60:02d}:{t // 10**9 % 60:02d}.{t % 10**9:09d}" for t in ns])
    clock[20_000:] = [f"09:59:{k % 60:02d}.{k:09d}" for k in range(n - 20_000)]  # the hour stays put here
    t = {"id": ids, "uuid": uu, "clock": clock}
    b = _stream([{k: v[i:i + step] for k, v in t.items()} for i in range(0, n, step)], block_size=8192)
    got = aura.read(b)
    assert all(got[k].tolist() == v.tolist() for k, v in t.items())
    storage = {c["name"]: c["storage"] for c in aura.info(b)["columns"]}
    assert storage == {"id": "int64", "uuid": "bytes16", "clock": "int64"}, storage


def test_streamed_batch_that_breaks_the_text_layout_is_refused_clearly() -> None:
    w = aura.Writer(None, block_size=4096)
    w.write({"id": np.array([str(x) for x in range(10_000, 15_000)])})
    with pytest.raises(aura.AuraTypeError, match="declare it"):
        w.write({"id": np.array(["A7"] * 10)})
    w.close()
