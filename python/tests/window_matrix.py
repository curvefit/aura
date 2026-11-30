"""The window matrix: time columns of every time type, bounds of every kind, and the rows each window keeps, worked
out here with exact fractions (no Aura code). `python window_matrix.py` writes tests/window_matrix.json, which the
Python test (test_read_core.py) and the Rust test (tests/window_matrix.rs) check the core's reads against.

A row is in [start, end] when its time t, an exact number in the column's unit, has start <= t <= end, where a
number bound is itself, a moment is its nanoseconds over the unit's, and a date as the end is everything before the
next midnight. Null and NaN times are in no window."""
from __future__ import annotations

import datetime as dt
import json
import pathlib
from fractions import Fraction

import numpy as np

NS = {"s": 10**9, "ms": 10**6, "us": 10**3, "ns": 1, "D": 86400 * 10**9}
EPOCH = dt.datetime(1970, 1, 1, tzinfo=dt.timezone.utc)


def _moment_ns(b: dict) -> tuple[int, bool]:
    """(nanoseconds since the epoch, is a date alone) of a moment bound"""
    if b["kind"] == "date":
        return b["days"] * 86400 * 10**9, True
    if b["kind"] == "time":
        return b["secs"] * 10**9 + b["nanos"], False
    s = b["text"]
    if len(s) == 10:
        d = dt.date.fromisoformat(s)
        return (d - dt.date(1970, 1, 1)).days * 86400 * 10**9, True
    frac = 0
    if "." in s:
        head, rest = s.split(".", 1)
        digits = rest[:len(rest) - len(rest.lstrip("0123456789"))]
        tail = rest[len(digits):]
        frac = int((digits + "000000000")[:9])
        s = head + tail
    t = dt.datetime.fromisoformat(s.replace("Z", "+00:00"))
    if t.tzinfo is None:
        t = t.replace(tzinfo=dt.timezone.utc)
    d = t - EPOCH
    return (d.days * 86400 + d.seconds) * 10**9 + frac, False


def bound(b: dict | None, unit: str, up: bool) -> Fraction | None:
    """A bound in the column's unit; None for no bound. `up`: a start."""
    if b is None:
        return None
    if b["kind"] in ("int", "uint", "float"):
        return Fraction(b["value"])
    ns, date_only = _moment_ns(b)
    if date_only and not up:  # the whole day: before the next midnight (exclusive: see `keep`)
        return Fraction(ns + 86400 * 10**9, NS[unit]) - Fraction(1, 10**30)
    return Fraction(ns, NS[unit])


def keep(values: list, unit: str, lo: dict | None, hi: dict | None) -> list[int]:
    a, z = bound(lo, unit, True), bound(hi, unit, False)
    out = []
    for i, v in enumerate(values):
        if v is None or (isinstance(v, float) and v != v):
            continue
        x = Fraction(v)
        if (a is None or x >= a) and (z is None or x <= z):
            out.append(i)
    return out


def cases() -> list[dict]:
    T0 = 1_748_736_000  # 2025-06-01T00:00:00Z
    I = lambda v: {"kind": "int", "value": v}  # noqa: E731
    F = lambda v: {"kind": "float", "value": v}  # noqa: E731
    X = lambda s: {"kind": "text", "text": s}  # noqa: E731
    M = lambda s, n: {"kind": "time", "secs": s, "nanos": n}  # noqa: E731
    D = lambda d: {"kind": "date", "days": d}  # noqa: E731
    day = T0 // 86400
    out = []
    # plain int64 milliseconds (the unit guessed from the values), with a null
    ms = [T0 * 1000 + 37_000 * k for k in range(60)] + [None] + [T0 * 1000 + 86_400_000 + 1000 * k for k in range(19)]
    out.append({"name": "int64_ms", "type": "int64", "unit": "ms", "values": ms, "bounds": [
        [I(ms[5]), I(ms[40])], [F(ms[5] + 0.5), F(ms[40] - 0.5)], [X("2025-06-01T00:03:05Z"), X("2025-06-01T00:20:00.5+00:00")],
        [X("2025-06-01"), X("2025-06-01")], [None, X("2025-06-02T00:00:00.0019999Z")], [M(T0 + 10, 999_999_999), None],
        [D(day + 1), None], [None, D(day)], [I(-(2**63)), I(2**63 - 1)], [X("2025-06-01T02:00:00+02:00"), None]]})
    # timestamp[ns] around a second, with a null
    ns = [T0 * 10**9 + 333_333_333 * k for k in range(50)] + [None]
    out.append({"name": "timestamp_ns", "type": "timestamp[ns]", "unit": "ns", "values": ns, "bounds": [
        [X("2025-06-01T00:00:01.0000000005Z"), X("2025-06-01T00:00:05.333333333Z")], [M(T0 + 2, 1), M(T0 + 9, 0)],
        [I(ns[3]), I(ns[3])], [D(day), D(day)], [X("2025-05-31T20:00:03-04:00"), None]]})
    # timestamp[s]
    sec = [T0 - 5 + 7 * k for k in range(40)]
    out.append({"name": "timestamp_s", "type": "timestamp[s]", "unit": "s", "values": sec, "bounds": [
        [M(T0, 500_000_000), M(T0 + 30, 0)], [X("2025-06-01T00:00:02.000000001Z"), X("2025-06-01T00:01:00")],
        [F(T0 + 0.5), F(T0 + 100.25)], [None, D(day - 1)]]})
    # date32 days
    days = [day - 20 + k for k in range(40)]
    out.append({"name": "date32", "type": "date32", "unit": "D", "values": days, "bounds": [
        [D(day - 3), D(day + 2)], [X("2025-05-30T12:00:00Z"), X("2025-06-03T00:00:00Z")], [I(day), I(day + 1)],
        [X("2025-06-01"), X("2025-06-01")]]})
    # date64 milliseconds (whole days)
    d64 = [(day - 10 + k) * 86_400_000 for k in range(20)]
    out.append({"name": "date64", "type": "date64", "unit": "ms", "values": d64, "bounds": [
        [D(day - 2), D(day)], [X("2025-05-29T00:00:00.001Z"), None]]})
    # uint64 values on both sides of 2^63
    u = [2**63 - 1000 + 100 * k for k in range(30)]
    out.append({"name": "uint64", "type": "uint64", "unit": "ns", "values": u, "bounds": [
        [{"kind": "uint", "value": 2**63}, {"kind": "uint", "value": 2**63 + 900}], [I(2**63 - 1), None],
        [None, {"kind": "uint", "value": 2**64 - 1}], [F(9.223372036854776e18), None]]})
    # raw float64 seconds (unit guessed: s), with NaN, signed zeros and a null
    f = [-5.5 + 0.75 * k for k in range(30)] + [float("nan"), -0.0, 0.0, None] + \
        [float(T0) + 0.25 * k for k in range(20)]
    out.append({"name": "float64", "type": "double", "unit": "s", "values": f, "bounds": [
        [F(-1.0), F(3.0)], [F(-0.0), F(0.0)], [I(-3), I(2)], [X("2025-06-01T00:00:01.1Z"), X("2025-06-01T00:00:03.75Z")],
        [D(day), D(day)], [None, F(-4.0)], [M(T0 + 2, 250_000_001), None]]})
    # float32 and float16 bit lanes (values off a decimal grid)
    f32 = [float(np.float32(-10.0 + k / 3.0)) for k in range(40)]
    out.append({"name": "float32", "type": "float", "unit": "s", "values": f32, "bounds": [
        [F(-7.3), F(0.1)], [I(-9), I(1)], [F(float(np.float32(-5.0 + 1 / 3.0))), None]]})
    f16 = [float(np.float16(-10.0 + k / 3.0)) for k in range(40)]
    out.append({"name": "float16", "type": "halffloat", "unit": "s", "values": f16, "bounds": [
        [F(-7.3), F(0.1)], [I(-9), I(1)], [None, F(float(np.float16(-6.0)))]]})
    for c in out:
        c["expect"] = [keep(c["values"], c["unit"], lo, hi) for lo, hi in c["bounds"]]
        c["values"] = [None if v is None else ("nan" if isinstance(v, float) and v != v else v) for v in c["values"]]
    return out


if __name__ == "__main__":
    p = pathlib.Path(__file__).resolve().parents[2] / "tests" / "window_matrix.json"
    p.write_text(json.dumps({"cases": cases()}, indent=1) + "\n")
    print("wrote", p)
