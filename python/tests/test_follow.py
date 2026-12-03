"""FOLLOW (docs/SPEC.md 5.1): a column of two values coded as its changes, or from the sign of another column's
move with the rows where that fails listed (gaps) or flagged; found by the planner from values only, the stored
order set by pricing both directions (5.4). Round trips for every form and exception rate, nulls, one-row and
three-value blocks, reads of the dependent column alone and of a time window, the rename-and-shuffle rule, and
damaged blocks refused."""
from __future__ import annotations

import random

import numpy as np
import pyarrow as pa
import pytest

import aura
import capi
from capi import enc_uv, schema, write, zz

FOLLOW, RAW, STEP = 16, 0, 1
PRODUCT_SHA = "9af33692afde739e0959be717bf798bb45b54207fda991c1e3084873e2b4cd01"  # notional_bars(5000), format 1.0 (v11)
CORRUPT = -4
L_CONST = 1


def trades(n, exc, seed=1, side_kind="str"):
    """A price walk and a side that follows its moves (up: buy, down: sell, flat: as before), `exc` of rows wrong"""
    rng = np.random.default_rng(seed)
    move = rng.choice([-1, 0, 0, 1], n)
    price = 10_000 + np.cumsum(move * rng.integers(1, 4, n))
    side = np.zeros(n, np.int64)
    for k in range(1, n):
        side[k] = 1 if price[k] > price[k - 1] else 0 if price[k] < price[k - 1] else side[k - 1]
    flip = rng.random(n) < exc
    side = np.where(flip, 1 - side, side)
    if side_kind == "str":
        s = pa.array(np.where(side == 1, "buy", "sell"))
    elif side_kind == "bool":
        s = pa.array(side.astype(bool))
    else:
        s = pa.array(np.where(side == 1, 7, -3).astype(np.int64))
    return pa.table({"ts": pa.array(np.arange(n, dtype=np.int64) * 1000, pa.timestamp("us")), "side": s,
                     "price": pa.array(price / 100.0), "qty": pa.array(rng.integers(1, 500, n) / 1000.0)})


def plan(data, name):
    return {c["name"]: c for c in aura.info(data)["columns"]}[name]


@pytest.mark.parametrize("kind", ["str", "bool", "int"])
@pytest.mark.parametrize("exc", [0.0, 0.01, 0.10])
def test_the_side_follows_the_price(kind, exc):
    t = trades(20_000, exc, side_kind=kind)
    data = aura.write_bytes(t, block_size=4096)
    assert aura.read(data, as_arrow=True).equals(t)
    c = plan(data, "side")
    if exc <= 0.01:  # at 10% the rule saves less than the decode work of its reference is charged (5.4)
        assert c["predictor"] == "follow" and c["refers_to"] == ["price"], c
    # the dependent column alone (its reference is decoded for it) and a time window
    assert aura.read(data, columns=["side"], as_arrow=True).column("side").equals(t.column("side"))
    w = aura.read(data, start=5_000_000, end=9_000_000, as_arrow=True)
    assert w.equals(t.slice(5000, 4001))


def test_half_the_rows_wrong_is_coded_on_its_own():
    """at 50% exceptions the rule says nothing: the side is coded on its own (its changes) and not moved"""
    t = trades(20_000, 0.5)
    data = aura.write_bytes(t, block_size=4096)
    assert aura.read(data, as_arrow=True).equals(t)
    c = plan(data, "side")
    assert c["refers_to"] == [], c


def test_holds_in_one_block_and_not_the_next():
    a, b = trades(4096, 0.0, seed=2), trades(4096, 0.5, seed=3)
    t = pa.concat_tables([a, b.set_column(0, "ts", pa.array(np.arange(4096, 8192) * 1000, pa.timestamp("us")))])
    data = aura.write_bytes(t, block_size=4096)
    assert aura.read(data, as_arrow=True).equals(t)
    assert plan(data, "side")["predictor"] == "follow"


def test_nulls_in_either_column_and_tiny_blocks():
    t = trades(3000, 0.02)
    rng = np.random.default_rng(5)
    side = pa.array([None if rng.random() < 0.05 else v for v in t.column("side").to_pylist()])
    price = pa.array([None if rng.random() < 0.05 else v for v in t.column("price").to_pylist()])
    u = t.set_column(1, "side", side).set_column(2, "price", price)
    for bs in (16, 17, 1000, 65536):
        data = aura.write_bytes(u, block_size=bs)
        assert aura.read(data, as_arrow=True).equals(u), bs
    for v in (u.slice(0, 161), u.slice(0, 1)):  # a last block of one row; a file of one row
        assert aura.read(aura.write_bytes(v, block_size=16), as_arrow=True).equals(v)


def test_rename_and_shuffle_gives_the_same_file():
    """nothing about a column's name or place in the caller's table changes its plan or the size"""
    t = trades(30_000, 0.01)
    t = t.append_column("notional", pa.array((np.asarray(t.column("price")) * np.asarray(t.column("qty"))).round(5)))
    a = aura.write_bytes(t, ts="ts")
    names = t.schema.names
    for seed in range(4):
        order = list(range(len(names)))
        random.Random(seed).shuffle(order)
        new = {names[i]: f"c{j}" for j, i in enumerate(order)}
        s = pa.table({new[names[i]]: t.column(i) for i in order})
        b = aura.write_bytes(s, ts=new["ts"])
        names_bytes = sum(len(n) for n in names) - sum(len(new[n]) for n in names)
        # (without the plan text after the notes area, which spells every name again where a column refers to it)
        assert (len(a) - len(aura.plan(a))) - (len(b) - len(aura.plan(b))) == names_bytes
        pa_ = {c["name"]: c for c in aura.info(a)["columns"]}
        pb = {c["name"]: c for c in aura.info(b)["columns"]}
        for n in names:
            x, y = pa_[n], pb[new[n]]
            assert (x["predictor"], [new[r] for r in x["refers_to"]], x["context"], x["compressed_bytes"]) == \
                   (y["predictor"], y["refers_to"], y["context"], y["compressed_bytes"]), n


# ---- the explicit schema: every form, blocks of more than two values, damaged blocks


def explicit(x, p, form, block=64, ref=True):
    S = schema([dict(name="p", kind=0, op=RAW), dict(name="x", kind=0, op=FOLLOW, ra=0 if ref else capi.NO)],
               block_target=block)
    S.columns[1].pred_param = form
    rc, data, _ = write(S, [(len(x), 0, None, [(np.asarray(p, np.int64), None, False), (np.asarray(x, np.int64), None, False)])])
    assert rc == 0
    return data


def read_x(data, n):
    f = capi.File(data)
    if f.rc:
        return f.rc, None
    rc, res = f.read({1: (np.int64, n, False)})
    f.close()
    return rc, res[1][0][:n]


@pytest.mark.parametrize("form", [1, 2, 3])
@pytest.mark.parametrize("values", [(0, 1), (5, -9), (2, 2), (0, 1, 2)])
@pytest.mark.parametrize("block", [1, 2, 64])
def test_explicit_forms_round_trip(form, values, block):
    """every planned form, with blocks of one value, two, three (steps), and blocks of one and two rows"""
    rng = np.random.default_rng(form)
    n = 1000
    p = np.cumsum(rng.integers(-2, 3, n))
    x = np.asarray(values)[rng.integers(0, len(values), n)]
    data = explicit(x, p, form, block=block)
    rc, got = read_x(data, n)
    assert rc == 0 and np.array_equal(got, x)


def gap_block(m, gaps, n=64):
    """A file whose one block holds p (RAW) and x (FOLLOW, gaps form) with the given m and gap lane"""
    p = np.arange(n) % 3  # moves up, up, down
    x = np.where(np.diff(np.concatenate([[0], p])) > 0, 1, 0)
    x[0] = 0
    good = explicit(x, p, 2, block=n)
    c = capi.parse(good, 0)
    b = bytes(c["blocks"][0]["bytes"])
    # block: uv n | x seeds: u8 form, sv up, sv down, sv x0, uv m | p lane | x lane
    _, q = capi.uv(b, 0)
    assert b[q] == 2
    q += 1
    for _ in range(3):
        _, q = capi.uv(b, q)
    m0, q2 = capi.uv(b, q)
    assert m0 == 0
    p_end = capi.lane_end(b, q2)
    lane = bytes([L_CONST, 0]) + enc_uv(zz(gaps))  # a constant lane: every gap is `gaps`
    lane = enc_uv(len(lane)) + lane
    c["blocks"][0]["bytes"] = bytearray(b[:q] + enc_uv(m) + b[q2:p_end] + lane)
    return capi.build(c), n


def test_a_good_gap_lane_reads():
    data, n = gap_block(2, 3)
    rc, x = read_x(data, n)
    assert rc == 0


@pytest.mark.parametrize("m,gap", [(63, 0), (64, 0), (2, 40), (1, 63), (1, 62)])
def test_a_gap_past_the_block_end_is_refused(m, gap):
    data, n = gap_block(m, gap)
    rc, _ = read_x(data, n)
    room_ok = m * (gap + 1) <= n - 1
    assert (rc == 0) == room_ok, (m, gap, rc)
    if not room_ok:
        assert rc == CORRUPT


def test_a_form_without_its_reference_and_an_unknown_form_are_refused():
    n = 64
    x = np.arange(n) % 2
    data = explicit(x, np.arange(n), 1, block=n, ref=False)
    c = capi.parse(data, 0)
    b = bytes(c["blocks"][0]["bytes"])
    _, q = capi.uv(b, 0)
    assert b[q] == 1
    for bad in (2, 3, 4, 255):
        c["blocks"][0]["bytes"] = bytearray(b[:q] + bytes([bad]) + b[q + 1:])
        rc, _ = read_x(capi.build(c), n)
        assert rc == CORRUPT, bad


def test_a_reference_to_itself_or_a_later_column_is_refused():
    for ra in (1, 2):
        S = schema([dict(name="p", kind=0), dict(name="x", kind=0, op=FOLLOW, ra=ra), dict(name="q", kind=0)])
        rc, _, _ = write(S, [(4, 0, None, [(np.arange(4), None, False)] * 3)])
        assert rc != 0


# ---- relation B: a bar's open from the previous close, whatever order the columns come in


def bars(n=20_000, seed=4):
    rng = np.random.default_rng(seed)
    close = 100_000 + np.cumsum(rng.integers(-20, 21, n))
    close[256:] += 5000  # one large move early on: on its own, the open's history looks cheaper than the close's
    open_ = np.concatenate([[close[0]], close[:-1]]) + (rng.random(n) < 0.3) * rng.integers(-1, 2, n)
    hi = np.maximum(open_, close) + rng.integers(0, 10, n)
    lo = np.minimum(open_, close) - rng.integers(0, 10, n)
    return pa.table({"t": pa.array(np.arange(n) * 60, pa.timestamp("s")), "open": open_ / 100, "high": hi / 100,
                     "low": lo / 100, "close": close / 100})


def test_the_open_is_coded_from_the_previous_close():
    t = bars()
    data = aura.write_bytes(t)
    assert aura.read(data, as_arrow=True).equals(t)
    c = plan(data, "open")
    assert c["predictor"] == "diff_prev" and c["refers_to"] == ["close"], c
    assert aura.read(data, columns=["open"], as_arrow=True).column("open").equals(t.column("open"))
    names = t.schema.names
    s = pa.table({n: t.column(n) for n in reversed(names)})
    assert len(aura.write_bytes(s)) == len(data)


# ---- relation C: a notional from a volume and a price of the bar, with a wide residual


def notional_bars(n=20_000):
    t = bars(n)
    rng = np.random.default_rng(9)
    vol = rng.integers(1, 100_000, n) / 1000.0
    hi, lo = np.asarray(t.column("high")), np.asarray(t.column("low"))
    vwap = lo + (hi - lo) * rng.random(n)  # the bar's average price lies in [low, high]
    return pa.table({"notional": pa.array((vol * vwap).astype(np.float32)), "volume": vol, **{c: t.column(c) for c in t.schema.names}})


def test_the_notional_is_a_product_of_the_volume_and_a_price():
    t = notional_bars()
    data = aura.write_bytes(t)
    assert aura.read(data, as_arrow=True).equals(t)
    c = plan(data, "notional")
    assert c["predictor"] == "float_expr" and "volume" in c["refers_to"], c
    assert aura.read(data, columns=["notional"], as_arrow=True).column("notional").equals(t.column("notional"))


def test_the_product_gives_the_same_bytes_everywhere():
    """FLOAT_EXPR a*b is one IEEE multiply (no fused multiply-add can apply): every platform, instruction set and
    compiler of CI writes these bytes"""
    import hashlib
    data = aura.write_bytes(notional_bars(5000))
    assert hashlib.sha256(data).hexdigest() == PRODUCT_SHA


# ---- the moved order: the file keeps each column's caller position; positions that are not a permutation


def test_a_moved_order_with_damaged_positions_is_refused():
    from test_errors import _rewrite_header
    t = trades(5000, 0.0, side_kind="bool")
    good = aura.write_bytes(t, block_size=1024)
    f = aura._File(good, True)
    stored = list(f.names)
    pos = [int(f.sc.columns[k].position) for k in range(len(stored))]
    f.close()
    assert stored != list(t.schema.names)  # the planner moved the side behind the price
    assert aura.read(good, as_arrow=True).equals(t)
    k = stored.index("side")

    def set_pos(value):
        return lambda h, ts, cols: h.__setitem__(cols[k]["position"], value)

    mutants = {"a repeated position": set_pos(pos[(k + 1) % len(pos)]), "a position out of range": set_pos(len(pos)),
               "a position far out of range": set_pos(127)}
    for what, fn in mutants.items():
        bad = _rewrite_header(good, fn)
        for call in (aura.info, aura.read, lambda b: aura.read(b, verify_crc=False)):
            with pytest.raises(aura.AuraError, match="damaged"):
                call(bad)
                print(what)
    # a valid other permutation is a different table order, read back as stored: still the same columns
    j = (k + 1) % len(pos)

    def swap(h, ts, cols):
        h[cols[k]["position"]], h[cols[j]["position"]] = pos[j], pos[k]
    other = aura.read(_rewrite_header(good, swap), as_arrow=True)
    assert sorted(other.schema.names) == sorted(t.schema.names)
    for n in t.schema.names:
        assert other.column(n).equals(t.column(n))
