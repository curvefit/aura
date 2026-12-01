"""What a write costs follows the size of the table and of its lanes.

Two costs a small or a high-cardinality table used to pay in full:
- the planner sampled 4,096 rows whatever the table's size, so 9,000 rows paid the search of a full block. Its sample
  is now one row in 16 of the rows it plans for (at least 512, at most the 4,096 of a full block), counted by the core
  as the rows its estimates and priced lanes pass over (aura_plan_work, out[3]);
- the lane coder sorted every distinct value of a lane to pick a dictionary of at most 128. It now selects them,
  so a column of distinct values costs about what a walk of the same length costs (instructions of the thread; the
  test is skipped where the counter is not available).
Counts, not seconds: seconds flake on a loaded machine.
"""
from __future__ import annotations

import numpy as np
import pytest

import aura
from conftest import assert_tables_identical
from test_decode_cost import _Counter
from test_planner_work import _mixed, _planned

# A full block's plan passes over about one row per table cell (4,096 sample rows x the candidates of a column,
# against 65,536 rows); the sample keeps that proportion for a smaller table. Measured 1.9 at 9,000 rows and 1.1 at
# 36,000 (6.9 and 1.9 with the fixed sample); the bound of the design is in planner.c (plan_sample_rows).
ROW_PASSES_PER_CELL = 4


def test_the_planners_work_follows_the_size_of_the_table() -> None:
    work = {}
    for rows in (9_000, 36_000):
        t = _mixed(24, rows, 5)
        b, w = _planned(t)
        assert_tables_identical(aura.read(b, as_arrow=True), t)
        work[rows] = int(w[3])
        assert w[3] <= ROW_PASSES_PER_CELL * rows * t.num_columns, (rows, w)
    # four times the rows: the fixed sample gave both tables the same work (measured x1.09), the share gives x2.4
    assert work[36_000] >= 1.5 * work[9_000], work


def test_a_table_of_a_block_or_more_keeps_the_full_sample() -> None:
    """Rows beyond the first block do not change the plan's work: the sample is the full one from 65,536 rows on"""
    work = {}
    for rows in (65_536, 140_000):
        _, w = _planned(_mixed(8, rows, 6))
        work[rows] = w
    assert abs(int(work[140_000][3]) - int(work[65_536][3])) <= 0.25 * work[65_536][3], work


def test_a_column_of_distinct_values_costs_about_what_a_walk_costs() -> None:
    cnt = _Counter()
    if cnt.fd < 0:
        pytest.skip("no instruction counter here (Linux x86-64 with perf_event_open)")
    rng = np.random.default_rng(3)
    n = 200_000
    distinct = {"x": rng.integers(0, 1 << 40, n)}
    walk = {"x": np.cumsum(rng.integers(-500, 501, n))}
    cost = {}
    for name, d in (("distinct", distinct), ("walk", walk)):
        b = aura.write_bytes(d)
        assert np.array_equal(aura.read(b)["x"], d["x"])
        cost[name] = min(cnt.count(lambda d=d: aura.write_bytes(d)) for _ in range(3))
    # measured: 413 against 269 instructions per row (x1.5); with the sort of every distinct value 1,233 against 293 (x4.2)
    assert cost["distinct"] <= 2.5 * cost["walk"], cost
