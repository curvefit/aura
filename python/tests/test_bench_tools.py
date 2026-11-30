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
    fm = {"aura": {"bytes": 100, "write_s": 0.2}, "parquet_default": {"bytes": 400, "write_s": 0.1}}
    return {"id": "t", "type": "trades", "rows": rows, "arrow_bytes": 8 * rows, "formats": fm,
            "timing_1t": {"full": {"aura": {"median_s": 1.0, "cpu_median_s": 1.0, "wall_median_s": 1.0},
                                   "parquet_default": {"median_s": 2.0, "cpu_median_s": 2.0, "wall_median_s": 2.0}}}}


def test_tables_have_ratios_and_losses():
    text = report.tables({"t01": _file(1000)}, {"x.json": ({}, [], None)})
    assert "**0.250x**" in text  # Aura / Parquet size
    assert "| t01 | write |" in text  # Parquet writes faster: listed under "Where Aura loses"
