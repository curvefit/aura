"""Smoke tests of the standard-library parts of the benchmark tools: the llvm-mca loop picker and the table report."""

import pathlib
import sys

import pytest

BENCH = pathlib.Path(__file__).resolve().parents[2] / "bench"
if not (BENCH / "mca.py").exists():  # the wheel tests run from a copy of python/tests, without the repository's bench folder
    pytest.skip("bench/ is not next to the tests", allow_module_level=True)
sys.path.insert(0, str(BENCH))

import mca  # noqa: E402
import report  # noqa: E402

ASM = """f:
\tmovl $0, %eax
.L2:
\taddl $1, %eax
.L3:
\tvpaddd %ymm0, %ymm1, %ymm1
\tcmpl $8, %eax
\tjne .L3
\tcmpl $100, %eax
\tjne .L2
\tret
\t.size f, .-f
"""


def test_innermost_loop_is_the_inner_one():
    fn = mca.function_lines(ASM.splitlines(), "f")
    loops = mca.innermost_loops(fn)
    assert len(loops) == 1
    body = mca.body(fn, *loops[0])
    assert any("vpaddd" in x for x in body) and not any("ret" in x for x in body)


def _file(rows):
    fm = {"aura": {"bytes": 100, "write_s": 0.2}, "parquet_zstd19": {"bytes": 400, "write_s": 0.1}}
    return {"id": "t", "type": "trades", "rows": rows, "arrow_bytes": 8 * rows, "formats": fm,
            "timing_1t": {"full": {"aura": {"median_s": 1.0, "cpu_median_s": 1.0, "wall_median_s": 1.0},
                                   "parquet_zstd19": {"median_s": 2.0, "cpu_median_s": 2.0, "wall_median_s": 2.0}}}}


def test_tables_have_ratios_and_losses():
    text = report.tables({"t01": _file(1000)}, {"x.json": ({}, [], None)})
    assert "**0.250x**" in text  # Aura / Parquet size
    assert "| t01 | write |" in text  # Parquet writes faster: listed under "Where Aura loses"


def test_every_competitor_line_round_trips_a_small_table(tmp_path):
    """The writer and the reader of every line of bench/fmtset.py give a small market-data-like table back exactly."""
    pa = pytest.importorskip("pyarrow")
    pytest.importorskip("pyarrow.parquet")
    import numpy as np
    import common
    import fmtset

    n = 5000
    rng = np.random.default_rng(1)
    t = pa.table({
        "time": pa.array(1_700_000_000_000 + np.arange(n) * 3, pa.timestamp("ms", tz="UTC")),
        "price": pa.array(np.round(100 + np.cumsum(rng.normal(0, 0.01, n)), 2)),
        "qty": pa.array(rng.integers(1, 1000, n).astype(np.int64)),
        "side": pa.array(rng.choice(["buy", "sell"], n)),
        "flag": pa.array(rng.random(n) > 0.5),
    })
    done = []
    for f in fmtset.FORMATS:
        if f.requires and not fmtset.available(f.requires):
            continue
        if f.key == "tparquet" or f.isolate:  # tparquet and the runtime-thread libraries are covered by the benchmark run itself
            continue
        p = tmp_path / ("x" + f.ext)
        f.writer(t, p)
        fmtset.set_csv_schema(str(p), t.schema)
        back = fmtset.fix_types(f.read(str(p), False), t.schema)
        assert not common.same_table(t, back), f.key
        ty = t.schema.field("time").type
        win = f.read(str(p), False, window=("time", 1_700_000_000_300, 1_700_000_000_600, ty, f.stored_time_type(str(p), "time", ty)))
        assert win.num_rows == 101, f.key  # the rows with 300 <= time offset <= 600 at a step of 3
        col = f.read(str(p), False, columns=["price"])
        assert col.num_columns == 1 and col.num_rows == n, f.key
        done.append(f.key)
    assert {"parquet_zstd19", "parquet_zstd19_tuned", "csv_gz9", "ipc_zstd19", "orc_zstd"} <= set(done)
    fmtset.drop_buffers()


def test_window_bounds_take_the_unit_the_file_stores(tmp_path):
    """Parquet has no seconds: a timestamp[s] column is stored as timestamp[ms]. The window's bounds are integers in
    the source's unit; they are made scalars of the source type and cast to the type the file stores (an earlier
    harness built them from the same integers with the stored type, so the window was in January 1970 and the
    time was that of a read of no rows). The harness also stops when a format returns other rows than Aura."""
    pa = pytest.importorskip("pyarrow")
    import pyarrow.parquet as pq
    import baseline
    import fmtset
    ty = pa.timestamp("s")
    t = pa.table({"t": pa.array(range(1_000_000_000, 1_000_010_000), ty), "v": pa.array(range(10_000))})
    path = str(tmp_path / "s.parquet")
    pq.write_table(t, path)
    fmt = next(f for f in fmtset.FORMATS if f.key == "parquet_default")
    stored = fmt.stored_time_type(path, "t", ty)
    assert stored == pa.timestamp("ms")
    lo, hi = 1_000_002_000, 1_000_002_099
    assert fmt.read(path, False, window=("t", lo, hi, ty, stored)).num_rows == 100
    assert fmtset._filter_window(pq.read_table(path), "t", lo, hi, ty).num_rows == 100
    assert fmtset.window_bounds(5, 7, pa.int64()) == (5, 7)
    baseline.check_same_rows({"aura": {"rows": 100}, "parquet_default": {"rows": 100}, "x": {"error": "e"}}, "window")
    # a format that returns other rows is marked invalid for that cell, its time leaves the tables, the run goes on
    res = {"aura": {"rows": 100, "median_s": 0.1}, "parquet_default": {"rows": 0, "median_s": 0.001, "cpu_median_s": 0.001}}
    bad = baseline.check_same_rows(res, "window", None, 100)
    assert list(bad) == ["parquet_default"]
    cell = res["parquet_default"]
    assert "median_s" not in cell and "cpu_median_s" not in cell and cell["dropped_timing"]["median_s"] == 0.001
    assert cell["invalid"] == {"rows": 0, "aura_rows": 100, "expected": "100"} and cell["error"].startswith("invalid")
    assert "median_s" in res["aura"]
    # Aura is the reference: an Aura read that disagrees with the source still stops the run
    with pytest.raises(SystemExit, match="aura returned 99 rows, the source holds 100"):
        baseline.check_same_rows({"aura": {"rows": 99}, "parquet_default": {"rows": 99}}, "window", None, 100)
    # a DBN file of a wide snapshot table holds several records per table row: it must return that multiple
    per = baseline.dbn_records_per_row({"dbn_records": 5100, "rows": 100})
    assert per == {"dbn": 51, "dbn_zst": 51, "dbn_zst19": 51}
    baseline.check_same_rows({"aura": {"rows": 20}, "dbn": {"rows": 1020}, "dbn_zst": {"rows": 1020}}, "window", per)
    bad = baseline.check_same_rows({"aura": {"rows": 20}, "dbn": {"rows": 20}}, "window", per)
    assert bad["dbn"]["error"] == "invalid: returned 20 rows, expected 1,020: 51 records per row"
    assert baseline.dbn_records_per_row({"dbn_records": 100, "rows": 100}) == {}
    # records per row that vary (an update book's clears): only the lower bound of one record per row holds
    per = baseline.dbn_records_per_row({"dbn_records": 5103, "rows": 100})
    assert per["dbn"] is None
    assert baseline.check_same_rows({"aura": {"rows": 20}, "dbn": {"rows": 999}}, "window", per) == {}
    bad = baseline.check_same_rows({"aura": {"rows": 241_875}, "dbn": {"rows": 238_071}}, "window", per)
    assert bad["dbn"]["invalid"]["expected"] == "at least 241,875: one record or more per row"
