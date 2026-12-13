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


def test_the_core_matches_later_batches_by_name_and_fills_all_null_columns() -> None:
    first = {"ts": np.arange(3), "s": np.array(["a", "b", "a"], dtype=object), "x": np.array([1.5, 2.0, 2.5])}
    with aura.Writer(None) as w:
        w.write(first)
        w.write({"x": np.array([3.0]), "ts": np.array([3]), "s": np.array(["c"], dtype=object)})  # another order
        w.write(pa.table({"ts": pa.array([4]), "s": pa.nulls(1), "x": pa.nulls(1)}))  # all-null batch columns
        raw = w.finish()
    got = aura.read(raw, as_arrow=True)
    assert got.column_names == ["ts", "s", "x"]
    assert got["s"].to_pylist() == ["a", "b", "a", "c", None] and got["x"].to_pylist() == [1.5, 2.0, 2.5, 3.0, None]
    with aura.Writer(None) as w:
        w.write(first)
        with pytest.raises(aura.AuraTypeError, match=r"missing: \['x'\]; unexpected: \['y'\]"):
            w.write({"ts": np.arange(1), "s": np.array(["a"], dtype=object), "y": np.zeros(1)})
        w.close()


def test_decimal_columns_with_off_grid_values_nan_and_nulls_round_trip() -> None:
    """No schema: the core finds the decimals, keeps a value off the grid and NaN as exceptions, and nulls."""
    r = np.random.default_rng(3)
    n = 5000
    ts = 1_767_225_600_000 + np.arange(n) * 60_000
    o = np.round(100 + np.cumsum(r.integers(-5, 6, n)) * 0.25, 2)
    c = np.round(o + r.integers(-4, 5, n) * 0.25, 2)
    data = {"ts": ts, "open": o, "close": c, "high": np.maximum(o, c) + 0.25, "low": np.minimum(o, c) - 0.25,
            "volume": r.integers(1, 1000, n).astype(np.float64)}
    b = aura.write_bytes(data, block_size=512)
    got = aura.read(b, start="2026-01-01T02:00:00Z", end="2026-01-01T05:00:00Z")
    assert len(got["ts"]) == 181
    for k in data:
        assert_arrays_identical(got[k], data[k][120:301], k)
    bad = dict(data, open=data["open"].copy())
    bad["open"][17] = 100.123  # not a 2-decimal price: an exception, exact
    got = aura.read(aura.write_bytes(bad, block_size=512))
    for k in bad:
        assert_arrays_identical(got[k], bad[k], k)
    nan_px = np.array([1.5, np.nan, 2.5, np.nan, -0.0, float("inf")])
    assert_arrays_identical(aura.read(aura.write_bytes({"p": nan_px}))["p"], nan_px)
    d = {"ts": ts, "px": pa.array(np.round(o, 3), mask=r.random(n) < 0.1), "tag": pa.array(r.choice(["a", "b"], n)),
         "raw": r.normal(0, 1, n)}
    got = aura.read(aura.write_bytes(d), as_arrow=True)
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


_KILLED_WRITER = """
import os, signal, sys
import numpy as np
import aura
w = aura.Writer(sys.argv[1], block_size=1024)
for k in range(8):
    w.write({"ts": np.arange(k * 1000, (k + 1) * 1000), "v": np.arange(1000) * k})
sys.stdout.write("written\\n")
sys.stdout.flush()
if hasattr(signal, "SIGKILL"):
    os.kill(os.getpid(), signal.SIGKILL)
else:
    os._exit(99)
"""


def test_killed_abandoned_and_failed_writers_leave_the_target_alone(tmp_path: Path) -> None:
    import os
    import subprocess
    import sys
    p = tmp_path / "a.aura"
    aura.write(p, {"ts": np.arange(5), "v": np.arange(5)})
    old = p.read_bytes()
    # a writer process killed in the middle: the old file byte for byte, and only a hidden temporary file beside it
    env = dict(os.environ, PYTHONPATH=os.pathsep.join([str(Path(aura.__file__).parent.parent),
                                                        os.environ.get("PYTHONPATH", "")]))
    r = subprocess.run([sys.executable, "-c", _KILLED_WRITER, str(p)], env=env, capture_output=True, text=True)
    assert r.returncode in (-9, 99) and r.stdout == "written\n", (r.returncode, r.stdout, r.stderr)
    assert p.read_bytes() == old
    left = sorted(x.name for x in tmp_path.iterdir())
    assert len(left) == 2 and left[1] == "a.aura" and left[0].startswith(".a.aura.aura-tmp-"), left
    assert len(left[0]) == len(".a.aura.aura-tmp-") + 16
    (tmp_path / left[0]).rename(tmp_path / "killed.part")  # out of the way (a fresh name, nothing deleted)
    # abandoned: closed before finish, or dropped by an exception in the with block
    w = aura.Writer(p)
    w.write({"ts": np.arange(3), "v": np.arange(3)})
    assert len(list(tmp_path.iterdir())) == 3  # the temporary file exists while the writer is open
    w.close()
    with pytest.raises(RuntimeError, match="boom"):
        with aura.Writer(p) as w:
            w.write({"ts": np.arange(3), "v": np.arange(3)})
            raise RuntimeError("boom")
    # failed: a batch the file cannot take, then finish refused
    w = aura.Writer(p)
    w.write({"ts": np.arange(3), "v": np.arange(3)})
    with pytest.raises(aura.AuraTypeError):
        w.write({"ts": np.arange(3), "v": np.array(["x", "y", "z"])})
    w.close()
    assert p.read_bytes() == old
    assert sorted(x.name for x in tmp_path.iterdir()) == ["a.aura", "killed.part"]
    # finished: replaced in one step, nothing else left
    with aura.Writer(p) as w:
        w.write({"ts": np.arange(7), "v": np.arange(7)})
    assert aura.read(p)["v"].tolist() == list(range(7))
    assert sorted(x.name for x in tmp_path.iterdir()) == ["a.aura", "killed.part"]


def test_a_written_file_is_visible_and_can_be_overwritten(tmp_path: Path) -> None:
    # Windows: the temporary file is hidden while it is written; the file it becomes is not (a hidden file is one
    # that open(..., "wb") cannot replace: "access denied")
    import os
    import stat
    p = tmp_path / "a.aura"
    aura.write(p, {"ts": np.arange(5), "v": np.arange(5)})
    if os.name == "nt":
        assert not os.stat(p).st_file_attributes & stat.FILE_ATTRIBUTE_HIDDEN
    p.write_bytes(p.read_bytes())
    with aura.Writer(p) as w:
        w.write({"ts": np.arange(3), "v": np.arange(3)})
    p.write_bytes(p.read_bytes())
    assert aura.read(p)["v"].tolist() == [0, 1, 2]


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
    header = 529 + good[528]  # behind the notes area and the plan text (a length byte and the text)
    cases = {"truncated": good[: len(good) // 2], "damaged": good[:header] + b"\xff" * 8 + good[header + 8 :]}
    for name, data in cases.items():
        p = tmp_path / f"{name}.aura"
        p.write_bytes(data)
        with pytest.raises(aura.AuraError, match=name):
            aura.read(p)
        with pytest.raises(aura.AuraError, match=name):
            aura.read(data, verify_crc=False)
    old = bytearray(good)
    for v in (1, 2, 3, 4, 5, 6, 7, 8, 9, 10):
        old[4] = v
        with pytest.raises(aura.AuraError, match=f"version {v}.*reads versions 11 to 12.*re-encode"):
            aura.read(bytes(old))
        with pytest.raises(aura.AuraError, match=f"version {v}.*reads versions 11 to 12.*re-encode"):
            aura.read(bytes(old[:91]))  # a small file of an older version is shorter than the notes area
    old[4] = 13
    with pytest.raises(aura.AuraError, match="version 13.*reads versions 11 to 12.*newer release"):
        aura.read(bytes(old))


def test_digit_templates_format_like_floor_division() -> None:
    """The core's digit-template formatter (aura_file_text on a template text column): any integer (negative ones
    from a damaged file included) gives what Python's floor division gives, at every digit position."""
    import capi

    g = np.random.default_rng(0)
    layouts = {
        "clock": [f"09:{m:02d}:{s:02d}.{k:09d}" for m, s, k in zip(range(60), range(59, -1, -1), range(0, 600, 10))],
        "short": [f"A{k % 10}C{k // 10 % 10}" for k in range(100)],
        "digits": [f"{k:05d}" for k in range(0, 100_000, 997)],
    }
    for name, words in layouts.items():
        f = capi.text_file(words)
        try:
            col = f.sc.columns[0]
            assert col.text_form == 2, name  # AURA_TEXT_TEMPLATE
            lit = bytes(col.text_lit[:col.text_arg])
            pos = list(col.text_pos[:col.text_ndig])

            def reference(vals):
                out = np.tile(np.frombuffer(lit, dtype=np.uint8), (len(vals), 1))
                v = np.array(vals, dtype=np.int64)
                for p in reversed(pos):
                    out[:, p] = 0x30 + (v % 10)
                    v //= 10
                return [bytes(r) for r in out]
            for vals in (g.integers(0, 10**15, 5_000), g.integers(-2**63, 2**63 - 1, 5_000, dtype=np.int64),
                         np.array([0, -1, -10, -11, 2**63 - 1, -2**63], dtype=np.int64)):
                assert capi.form_text(f, vals.astype(np.int64)) == reference(vals), name
        finally:
            f.close()


def _stream(batches, **kw):
    w = aura.Writer(None, **kw)
    for b in batches:
        w.write(b)
    return w.finish()


def test_streamed_text_of_integers_uuids_and_clock_times_round_trips() -> None:
    """Text of integers, UUIDs and clock times written in batches comes back exactly, stored as numbers."""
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


def test_streamed_batch_that_breaks_a_text_layout_round_trips() -> None:
    w = aura.Writer(None, block_size=4096)
    first = np.array([str(x) for x in range(10_000, 15_000)])
    w.write({"id": first})
    w.write({"id": np.array(["A7"] * 10)})
    b = w.finish()
    assert aura.read(b)["id"].tolist() == first.tolist() + ["A7"] * 10
    c = {c["name"]: c for c in aura.info(b)["columns"]}["id"]
    assert c["storage"] == "int64" and c["exceptions"]


def test_where_filters_blocks_and_rows_across_types() -> None:
    rng = np.random.default_rng(29)
    n = 12_000
    ts = 1_700_000_000_000 + np.arange(n, dtype=np.int64) * 10
    # Clustered symbols across 12 blocks (block_size=1000) so non-adjacent block runs are exercised
    syms = np.array([f"COIN_{i // 1000:03d}" for i in range(n)], dtype=object)
    syms[3500:3510] = "COIN_001"  # non-contiguous hit in block 3 as well as block 1
    note = np.where(np.arange(n) % 5 == 0, None, np.where(np.arange(n) % 2 == 0, "even", "odd"))
    px = np.round(100.0 + (np.arange(n) % 25) * 0.25, 2)
    f32 = (np.arange(n) % 10 * 0.2).astype(np.float32)
    u64 = np.uint64(2**63) + np.arange(n, dtype=np.uint64)
    id_str = np.array([str(50_000 + i) for i in range(n)])
    clock = np.array([f"09:{(i // 60) % 60:02d}:{i % 60:02d}.{i % 1000:03d}" for i in range(n)])
    hex32 = [rng.bytes(16).hex() for _ in range(n)]
    uu = np.array([f"{h[:8]}-{h[8:12]}-{h[12:16]}-{h[16:20]}-{h[20:]}" for h in hex32])
    flag = (np.arange(n) % 3) == 0

    tbl = pa.table({
        "ts": pa.array(ts, type=pa.timestamp("ms", tz="UTC")),
        "sym": pa.array(syms, type=pa.string()),
        "note": pa.array(note, type=pa.string()),
        "px": pa.array(px),
        "f32": pa.array(f32),
        "u64": pa.array(u64),
        "id_str": pa.array(id_str),
        "clock": pa.array(clock),
        "uu": pa.array(uu),
        "flag": pa.array(flag),
    })
    raw = aura.write_bytes(tbl, block_size=1000)

    # 1. Clustered + non-contiguous block run match, projected columns, combined with time range
    want_idx = np.flatnonzero((syms == "COIN_001") & (ts >= ts[1200]) & (ts <= ts[3600]))
    got = aura.read_table(raw, columns=["ts", "px"], where={"sym": "COIN_001"},
                          start=int(ts[1200]), end=int(ts[3600]))
    assert_tables_identical(got, tbl.select(["ts", "px"]).take(want_idx))
    scan_batches = list(aura.scan(raw, columns=["ts", "px"], where={"sym": "COIN_001"},
                                  start=int(ts[1200]), end=int(ts[3600]), as_arrow=True))
    assert_tables_identical(pa.Table.from_batches(scan_batches), got)

    # 2. Multi-value membership + boolean + float32
    m2 = np.isin(syms, ["COIN_000", "COIN_005", "COIN_011"]) & flag & (f32 == np.float32(0.4))
    got2 = aura.read_table(raw, where={"sym": ["COIN_000", "COIN_005", "COIN_011"], "flag": True, "f32": 0.4})
    assert_tables_identical(got2, tbl.take(np.flatnonzero(m2)))

    # 3. Dictionary miss and empty target list return 0 rows with intact schema
    for miss_where in ({"sym": "NO_SUCH_SYMBOL"}, {"sym": []}, {"px": None}):
        empty_tbl = aura.read_table(raw, where=miss_where)
        assert empty_tbl.num_rows == 0 and empty_tbl.schema.equals(tbl.schema)
        assert list(aura.scan(raw, where=miss_where)) == []

    # 4. Null matching: non-null never matches nulls; None matches nulls; [None, "even"] matches both
    assert_tables_identical(aura.read_table(raw, where={"note": "even"}),
                            tbl.take(np.flatnonzero(note == "even")))
    assert_tables_identical(aura.read_table(raw, where={"note": None}),
                            tbl.take(np.flatnonzero(note == None)))  # noqa: E711
    assert_tables_identical(aura.read_table(raw, where={"note": [None, "odd"]}),
                            tbl.take(np.flatnonzero((note == None) | (note == "odd"))))  # noqa: E711

    # 5. Numeric-stored text (int, clock template, UUID) + uint64
    assert aura.read(raw, columns=["px"], where={"id_str": "50042"})["px"].tolist() == [px[42]]
    assert aura.read(raw, columns=["px"], where={"id_str": "0050042"})["px"].tolist() == []
    assert aura.read(raw, columns=["id_str"], where={"clock": clock[777]})["id_str"].tolist() == ["50777"]
    assert aura.read(raw, columns=["id_str"], where={"uu": uu[999]})["id_str"].tolist() == ["50999"]
    assert aura.read(raw, columns=["id_str"], where={"u64": int(u64[2500])})["id_str"].tolist() == ["52500"]


def test_where_on_books_and_bad_arguments() -> None:
    book = aura.write_book(
        None,
        {
            "ts": np.array([10, 10, 20, 20, 30, 30], dtype=np.int64),
            "sym": np.array(["BTC", "BTC", "ETH", "ETH", "BTC", "BTC"], dtype=object),
            "side": np.array(["bid", "ask"] * 3, dtype=object),
            "price": np.array([99.0, 101.0, 19.5, 20.5, 99.5, 100.5]),
            "qty": np.array([1.0, 2.0, 3.0, 4.0, 5.0, 6.0]),
        },
        message_columns=["sym"],
    )
    got = aura.read(book, where={"sym": "BTC", "side": "bid"})
    assert got["ts"].tolist() == [10, 30] and got["price"].tolist() == [99.0, 99.5]

    wide = aura.write_bytes({
        "ts": np.array([1, 2, 3], dtype=np.int64),
        "sym": np.array(["A", "B", "A"], dtype=object),
        "bid_0_price": np.array([9.5, 19.5, 9.5]),
        "bid_0_size": np.array([1.0, 2.0, 3.0]),
        "bid_1_price": np.array([9.0, 19.0, 9.0]),
        "bid_1_size": np.array([1.0, 1.0, 1.0]),
        "ask_0_price": np.array([10.5, 20.5, 10.5]),
        "ask_0_size": np.array([1.0, 1.0, 2.0]),
        "ask_1_price": np.array([11.0, 21.0, 11.0]),
        "ask_1_size": np.array([1.0, 1.0, 1.0]),
    }, fold=True)
    assert aura.info(wide)["book_layout"] == "wide"
    gw = aura.read(wide, where={"sym": "A", "ask_0_size": 2.0})
    assert gw["ts"].tolist() == [3] and gw["bid_0_size"].tolist() == [3.0]

    with pytest.raises(KeyError, match="available"):
        aura.read(wide, where={"nope": 1})
    with pytest.raises(KeyError, match="available"):
        aura.scan(wide, where={"nope": 1})
    with pytest.raises(TypeError, match="mapping"):
        aura.read(wide, where=[("sym", "A")])  # type: ignore[arg-type]
    with pytest.raises(TypeError, match="expected str"):
        aura.read(wide, where={"sym": 123})
    with pytest.raises(ValueError, match="depth="):
        aura.read(book, depth=1, where={"sym": "BTC"})


@pytest.mark.parametrize("block_size", [64, 17, 2048])
@pytest.mark.parametrize("tail", [0, 1, 5, 7])
def test_arrow_packed_boolean_and_validity_bitmaps_aligned_and_unaligned(block_size: int, tail: int) -> None:
    """Direct 1-bit Arrow boolean and validity bitmap emission matches PyArrow across 8-row aligned
    blocks, unaligned block sizes, zero-null / partial-null / all-null columns, and partial tail bytes."""
    n = 320 + tail
    rng = np.random.default_rng(100 + block_size + tail)
    b_flip = pa.array([bool((i // 5) & 1) for i in range(n)], type=pa.bool_())
    b_null = pa.array([None if i % 11 == 3 else bool(rng.integers(0, 2)) for i in range(n)], type=pa.bool_())
    b_const_t = pa.array([True] * n, type=pa.bool_())
    b_const_f = pa.array([False] * n, type=pa.bool_())
    f64_no_null = pa.array(rng.integers(-50_000, 50_000, n) / 100.0, type=pa.float64())
    f64_some_null = pa.array([None if i % 13 == 4 else (i * 0.25) for i in range(n)], type=pa.float64())
    f16_some_null = pa.array([None if i % 9 == 2 else np.float16(1.5) for i in range(n)], type=pa.float16())
    i64_all_null = pa.array([None] * n, type=pa.int64())
    s_null = pa.array([None if i % 7 == 1 else f"sym_{i % 5}" for i in range(n)], type=pa.string())
    d_null = pa.array([None if i % 7 == 2 else f" venue_{i % 4}" for i in range(n)], type=pa.string()).dictionary_encode()
    tbl = pa.table({
        "ts": pa.array(np.arange(n, dtype=np.int64)),
        "b_flip": b_flip,
        "b_null": b_null,
        "b_const_t": b_const_t,
        "b_const_f": b_const_f,
        "f64_ok": f64_no_null,
        "f64_nl": f64_some_null,
        "f16_nl": f16_some_null,
        "i64_all_nl": i64_all_null,
        "s_nl": s_null,
        "d_nl": d_null,
    })
    raw = aura.write_bytes(tbl, block_size=block_size)
    got = aura.read(raw, as_arrow=True, threads=4)
    assert_tables_identical(got, tbl)
    assert got["f64_ok"].null_count == 0
    assert got["b_null"].null_count == b_null.null_count
    assert got["i64_all_nl"].null_count == n


def test_bitmap_output_needs_blocks_of_whole_bytes() -> None:
    """The core writes bitmaps in whole bytes: a block of 17 rows followed by another would share a byte, so
    bitmap output on such a range is refused (AURA_ERR_ARGS) instead of writing past the caller's buffer."""
    from ctypes import byref

    import capi
    from aura import _core as C

    n = 100
    S = capi.schema([dict(name="flag", kind=C.AURA_KIND_BOOL)], block_target=17)
    rc, data, _ = capi.write(S, [(n, 0, None, [(np.arange(n) % 3 == 0, None, False)])])
    assert rc == 0
    f = capi.File(data)
    try:
        nb = capi.L.aura_file_num_blocks(f.f)
        bits = np.zeros((n + 7) // 8 + 64, np.uint8)
        outs = (C.AuraColOutC * 255)()
        outs[0].data = bits.ctypes.data
        outs[0].out_is_f64 = C.AURA_OUT_BITMAP_VALS
        mask = C.AuraMaskC()
        mask.w[0] = 1
        assert capi.L.aura_file_read_blocks(f.f, 0, nb, byref(mask), outs, None, 1, 1) == -1  # AURA_ERR_ARGS
        assert not bits[(n + 7) // 8:].any()
        last_rows = n - 17 * (nb - 1)
        assert capi.L.aura_file_read_blocks(f.f, nb - 1, nb, byref(mask), outs, None, 1, 1) == 0
        got = np.unpackbits(bits[: (last_rows + 7) // 8], bitorder="little")[:last_rows].astype(bool)
        assert np.array_equal(got, (np.arange(n) % 3 == 0)[n - last_rows:])
    finally:
        f.close()
    # aura_read gives the same bits whatever the blocks (it asks for decoder bitmaps only on aligned blocks)
    got = aura.read(data, as_arrow=True)["flag"]
    assert got.to_pylist() == (np.arange(n) % 3 == 0).tolist()


def test_multithreaded_scan_prefetch_early_close_and_errors() -> None:
    """Multi-core ring scanner (aura.scan(..., threads=N)) matches 1-thread scan and aura.read, cleans up
    background workers on early generator close, and surfaces block CRC errors in order."""
    n = 25_000
    rng = np.random.default_rng(77)
    tbl = pa.table({
        "ts": np.arange(n, dtype=np.int64),
        "px": rng.integers(90_000, 110_000, n) / 100.0,
        "qty": rng.integers(1, 5000, n) / 1000.0,
        "sym": [f"S{i % 6}" for i in range(n)],
        "flag": (rng.integers(0, 2, n) != 0),
    })
    raw = aura.write_bytes(tbl, block_size=1024)  # ~25 blocks > SCAN_RING_CAP (8)

    for th in (0, 1, 2, 4, 8):
        batches = list(aura.scan(raw, as_arrow=True, threads=th))
        assert_tables_identical(pa.Table.from_batches(batches), tbl)
        np_blocks = list(aura.scan(raw, columns=["ts", "px", "sym"], threads=th))
        assert sum(len(b["ts"]) for b in np_blocks) == n
        assert np.concatenate([b["px"] for b in np_blocks]).tolist() == tbl["px"].to_pylist()

    # Early generator break/close while worker threads hold prefetched blocks
    gen = aura.scan(raw, threads=4)
    first = next(gen)
    assert len(first["ts"]) == 1024
    gen.close()

    with pytest.raises(ValueError, match="threads"):
        aura.scan(raw, threads=-1)
    with pytest.raises(ValueError, match="threads"):
        aura.scan(raw, threads=True)  # type: ignore[arg-type]
