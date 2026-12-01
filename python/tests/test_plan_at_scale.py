"""The planner's second stage: decisions priced on real blocks, not only on the sample.

The sample (at most 4,096 rows of the first block) screens the candidates; the choice, the choice on a sample of a
later block, the best keyed candidate, the contexts and the order of a related pair are priced again with the lane
coder on the first block and on the last full block the writer holds (planner.c, "The second stage"), for tables of
8 blocks or more (the stage's work bound). These tables are built so that the sample alone decides wrongly; each
test fails with a planner that decides on the sample alone.
"""
from __future__ import annotations

import numpy as np

import aura
from conftest import assert_arrays_identical


def _plan(raw: bytes) -> dict[str, tuple[str, tuple[str, ...], str]]:
    info = aura.info(raw)
    return {c["name"]: (c["predictor"], tuple(c["refers_to"]), c["context"])
            for c in info.get("stored_columns", info["columns"])}


def _levels(g: np.random.Generator, n: int, half: int, change: float, top: int) -> dict[str, np.ndarray]:
    """Updates of price levels around a walking mid: a level keeps its quantity until it changes (probability
    `change` per update), the quantities are `top` values far apart (so the quantity is stored after the price)"""
    mid = 1_000_000 + np.cumsum(g.integers(-1, 2, n))
    px = mid + g.integers(-half, half + 1, n)
    redraw = g.random(n) < change
    fresh = g.integers(0, top, n) * 1_000_003
    level: dict[int, int] = {}
    q = np.empty(n, np.int64)
    for k in range(n):
        p = int(px[k])
        if redraw[k] or p not in level:
            level[p] = int(fresh[k])
        q[k] = level[p]
    return {"ts": 1_700_000_000_000 + np.cumsum(g.integers(0, 3, n)), "price": px, "qty": q}


def test_a_table_that_opens_with_a_snapshot_gets_the_plan_of_the_rest() -> None:
    """50,000 rows of an opening snapshot (one time, prices one tick apart, one update id), then 600,000 updates
    whose quantity persists per price level: the first block is mostly snapshot, its sample sees no repeated level"""
    g = np.random.default_rng(1)
    snap, upd = 50_000, 600_000
    rest = _levels(g, upd, 40, 0.3, 1000)
    t = {
        "ts": np.concatenate([np.full(snap, 1_700_000_000_000), rest["ts"]]),
        "price": np.concatenate([1_000_000 - snap // 2 + np.arange(snap), rest["price"]]) / 100.0,
        "qty": np.concatenate([g.integers(0, 1000, snap) * 1_000_003, rest["qty"]]) / 1000.0,
        "update_id": np.concatenate([np.full(snap, 5_000_000), 5_000_001 + np.arange(upd)]),
    }
    rest = {k: v[snap:] for k, v in t.items()}
    whole, alone = aura.write_bytes(t), aura.write_bytes(rest)
    for k, v in t.items():
        assert_arrays_identical(aura.read(whole)[k], v, k)
    pw, pr = _plan(whole), _plan(alone)
    assert pr["qty"][0].startswith("key_"), pr  # the rest's own plan reads the quantity by its price level
    assert pw["qty"] == pr["qty"], (pw, pr)


def test_a_keyed_column_that_pays_only_at_block_scale_is_taken() -> None:
    """2,001 price levels: a window of 1,024 rows sees a level about once, a block about 30 times, so the quantity
    by its level (KEY_STATE) loses on the sample and wins on the block"""
    t = _levels(np.random.default_rng(2), 600_000, 1000, 0.3, 64)
    raw = aura.write_bytes(t)
    for k, v in t.items():
        assert_arrays_identical(aura.read(raw)[k], v, k)
    plan = _plan(raw)
    assert plan["qty"][0] in ("key_state", "key_step") and plan["qty"][1] == ("price",), plan
    plain = aura.write_bytes(t, plan=aura.plan(raw).replace("pred=key_state(price)", "pred=raw")
                            .replace("pred=key_step(price)", "pred=raw"))
    assert len(raw) < 0.95 * len(plain), (len(raw), len(plain))


def test_a_keyed_reference_that_wins_on_the_sample_and_loses_on_the_blocks_is_refused() -> None:
    """The first block's levels keep their quantities (the sample takes the quantity by its level); the 600,000
    rows after it draw a new quantity on every update, where the key only adds decode work"""
    g = np.random.default_rng(4)
    a = _levels(g, 65_536, 300, 0.3, 64)
    b = _levels(np.random.default_rng(5), 600_000, 300, 1.0, 64)
    t = {k: np.concatenate([a[k], b[k]]) for k in a}
    t["ts"] = 1_700_000_000_000 + 2 * np.arange(len(t["ts"]))
    raw = aura.write_bytes(t)
    for k, v in t.items():
        assert_arrays_identical(aura.read(raw)[k], v, k)
    plan = _plan(raw)
    assert not plan["qty"][0].startswith("key_"), plan


def test_the_held_rows_give_the_same_file_however_the_batches_split_them() -> None:
    """The typed writer holds about 2^23 values before it plans (8 columns: 1,048,576 rows), so the second stage
    prices a later block; the rows held do not depend on the batches"""
    g = np.random.default_rng(7)
    n = 1_100_000
    t = {"ts": 1_700_000_000_000 + np.cumsum(g.integers(0, 4, n))}
    for j in range(7):
        t[f"c{j}"] = np.cumsum(g.integers(-3, 4, n)) + 1000 * j
    one = aura.write_bytes(t)
    for cuts in ([100_003], [1_048_575, 1_048_577], [1_048_576], [65_536, 700_000, 1_090_000]):
        with aura.Writer(None) as w:
            edges = [0] + cuts + [n]
            for lo, hi in zip(edges, edges[1:]):
                w.write({k: v[lo:hi] for k, v in t.items()})
            raw = w.finish()
        assert raw == one, cuts
