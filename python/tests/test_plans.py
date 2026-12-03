"""The notes area, saved plans, stated relations and writing without discovery (docs/SPEC.md 3.1.1, 3.1.2, 5.5).

The safety net: a wrong plan or a wrong relation may only cost size, never data. Every kind of wrong statement is
written here and read back bit for bit."""
from __future__ import annotations

import ctypes
import hashlib
import json
import re
import zlib

import numpy as np
import pyarrow as pa
import pytest

import aura
from aura import _core as C
from aura._core import load_lib
from conftest import assert_tables_identical
from test_typed import MATRIX_HASHES, cross_binding_table, relations_table

NOTES = slice(16, 16 + 512)


# ------------------------------------------------------------------ tables shaped like market data
def lcg(n: int, seed: int) -> np.ndarray:
    """n numbers 0 .. 2^31 - 1 from one linear congruential generator (tests/type_matrix.rs has the same)"""
    out = np.empty(n, np.int64)
    x = seed
    for k in range(n):
        x = (x * 6364136223846793005 + 1442695040888963407) % (1 << 64)
        out[k] = x >> 33
    return out


def trades_table(n: int = 6000, seed: int = 1) -> dict:
    """Trades: a clock in microseconds with bursts, a price walk at 2 decimals, sizes at 3, the aggressor's side, a
    rising id, a venue code"""
    r = lcg(4 * n, seed).reshape(4, n)
    ts = 1_700_000_000_000_000 + np.cumsum(np.where(r[0] % 5 == 0, 0, r[0] % 1000))
    price = (2_000_000 + np.cumsum(r[1] % 5 - 2)) / 100.0
    return {
        "ts": ts,
        "price": price,
        "qty": (r[2] % 5000 + 1) / 1000.0,
        "buy": (r[1] % 5 - 2) > 0,
        "id": 900_000 + np.cumsum(r[3] % 3 + 1),
        "venue": np.array([("XA", "XB", "XC")[x % 3] for x in (r[3] >> 8).tolist()], dtype=object),
    }


def quotes_table(n: int = 6000, seed: int = 2) -> dict:
    """Quotes: the best bid and ask one or a few ticks apart, their sizes, the mid price"""
    r = lcg(4 * n, seed).reshape(4, n)
    bid_t = 500_000 + np.cumsum(r[0] % 3 - 1)
    ask_t = bid_t + 1 + r[1] % 3
    return {
        "ts": 1_700_000_000_000 + np.cumsum(r[2] % 50),
        "bid": bid_t / 1000.0,
        "ask": ask_t / 1000.0,
        "bid_size": (r[3] % 400) * 25,
        "ask_size": (r[1] % 400) * 25,
        "mid": (bid_t / 1000.0 + ask_t / 1000.0) / 2,
    }


TABLES = {"trades": trades_table, "quotes": quotes_table, "bars": relations_table, "types": cross_binding_table}


def table(name: str, **kw) -> pa.Table:
    return aura.read_table(aura.write_bytes(TABLES[name](**kw)))  # as Arrow, the types the file gives back


def roundtrip(t: pa.Table, **kw) -> bytes:
    b = aura.write_bytes(t, **kw)
    assert_tables_identical(aura.read_table(b), t)
    return b


def parse(text: str) -> bytes:
    lib = load_lib()
    p, n = ctypes.c_void_p(), ctypes.c_int64()
    rc = lib.aura_plan_parse(text.encode(), ctypes.byref(p), ctypes.byref(n))
    if rc != 0:
        raise aura.AuraError(lib.aura_last_error().decode())
    try:
        return ctypes.string_at(p, n.value)
    finally:
        lib.aura_free(p)


def text_of(plan: bytes) -> str:
    lib = load_lib()
    t = ctypes.c_void_p()
    assert lib.aura_plan_text(plan, len(plan), ctypes.byref(t)) == 0
    try:
        return ctypes.string_at(t).decode()
    finally:
        lib.aura_free(t)


# ------------------------------------------------------------------ the notes area
def notes_crc_ok(b: bytes) -> bool:
    n = b[NOTES]
    return n[496:] == b"crc32: %08x\n" % zlib.crc32(n[:496])


def stamped(t: dict) -> dict:
    return {**t, "ts": t["ts"].astype("datetime64[us]")}


def test_the_notes_area_says_what_the_file_is():
    b = aura.write_bytes(stamped(trades_table()), description="trades of one day, synthetic")
    n = b[NOTES].decode("utf-8")
    lines = dict(ln.split(": ", 1) for ln in n.split("\n") if ": " in ln)
    assert lines["file"] == "Aura columnar market data, format 1.0 (v11)"
    assert lines["about"] == "https://github.com/curvefit/aura"
    assert "aura.read" in lines["read"] and "aura head" in lines["read"]
    assert lines["description"] == "trades of one day, synthetic"
    assert lines["rows"] == "6000" and lines["columns"] == "6"
    assert lines["time"].startswith("2023-11-14T22:13:20.") and lines["time"].endswith("(column ts)")
    assert lines["plan"].endswith("(its text follows this block)")
    assert notes_crc_ok(b) and len(n.encode()) == 512
    i = aura.info(b)
    assert i["notes_ok"] and i["description"] == "trades of one day, synthetic" and i["notes"] == n
    # the plan text follows the block, as the plan export gives it
    plan = aura.plan(b)
    assert b[528:].find(plan.encode()) in (1, 2)
    # without a description the line is there and empty; a small-profile file stores no plan text
    plain = aura.write_bytes(trades_table())
    assert aura.info(plain)["description"] == ""
    assert re.search(r"\ntime: 1700000000\d{6} \.\. 17000000\d{8} \(column ts\)\n", plain[NOTES].decode())  # an integer time column: its numbers
    small = aura.write_bytes(stamped(trades_table()), profile="small")
    assert small.find(b"aura-plan") < 0 and "aura plan export" in small[NOTES].decode()
    assert aura.plan(small).startswith("aura-plan version=11 block_rows=65536 profile=small time=ts\n")


def test_a_book_has_notes_too():
    from test_typed import book_table
    b = aura.write_book(None, book_table())
    assert notes_crc_ok(b)
    assert "rows: 1500 messages, 3000 level rows (an order book)\n" in b[NOTES].decode()


@pytest.mark.parametrize("bad, why", [("x" * 161, "longer than 160"), ("two\nlines", "one line"),
                                       ("tab\there", "one line")])
def test_a_description_that_does_not_fit_is_refused(bad, why, tmp_path):
    with pytest.raises(ValueError, match=why):
        aura.write_bytes({"a": [1, 2]}, description=bad)
    p = tmp_path / "f.aura"
    aura.write(p, {"a": [1, 2]})
    before = p.read_bytes()
    with pytest.raises(ValueError, match=why):
        aura.edit_notes(p, description=bad)
    assert p.read_bytes() == before


def test_a_long_description_and_long_names_still_fit_the_block():
    t = {"t" * 60: np.arange(5).astype("datetime64[ns]"), **{f"c{k}" * 12: [1.5] * 5 for k in range(40)}}
    b = aura.write_bytes(t, description="é" * 80)
    assert notes_crc_ok(b) and aura.info(b)["description"] == "é" * 80
    b[NOTES].decode("utf-8")  # cut lines end at a character boundary


def test_editing_the_notes_changes_only_the_notes_area(tmp_path):
    p = tmp_path / "t.aura"
    t = table("quotes")
    aura.write(p, t, description="before")
    a = p.read_bytes()
    aura.edit_notes(p, description="after the edit: ünïcode")
    b = p.read_bytes()
    assert len(a) == len(b) and a[:16] == b[:16] and a[528:] == b[528:] and a[NOTES] != b[NOTES]
    assert notes_crc_ok(b) and aura.info(p)["description"] == "after the edit: ünïcode"
    # every other checksum still holds (read verifies header, footer and block checksums) and the data is the same
    assert_tables_identical(aura.read_table(p, verify_crc=True), t)
    assert aura.plan(p) == aura.plan(a)
    # only the description line differs inside the block
    la, lb = a[NOTES].decode().split("\n"), b[NOTES].decode().split("\n")
    assert [x for x, y in zip(la, lb) if x != y and not x.startswith(("description", "crc32", " "))] == []
    aura.edit_notes(p, description=None)
    c = p.read_bytes()
    assert c[528:] == a[528:] and aura.info(p)["description"] == "" and notes_crc_ok(c)
    aura.edit_notes(p, description="before")
    assert p.read_bytes() == a  # the notes are a function of the file and the description


@pytest.mark.parametrize("damage", ["flip", "zero", "binary", "crc_line"])
def test_a_damaged_notes_area_never_stops_a_read_and_is_reported(damage, tmp_path):
    t = table("trades")
    good = aura.write_bytes(t, description="kept")
    b = bytearray(good)
    if damage == "flip":
        b[100] ^= 0x20
    elif damage == "zero":
        b[NOTES] = bytes(512)
    elif damage == "binary":
        b[NOTES] = bytes((k * 151 + 7) % 256 for k in range(512))
    else:
        b[16 + 500] = ord("z")
    b = bytes(b)
    assert_tables_identical(aura.read_table(b, verify_crc=True), t)  # the data reads, checksums verified
    i = aura.info(b)
    assert i["notes_ok"] is False and i["description"] is None and i["rows"] == t.num_rows
    assert aura.plan(b) == aura.plan(good)
    p = tmp_path / "d.aura"
    p.write_bytes(b)
    aura.edit_notes(p, description="kept")  # an edit writes the block again from the file's facts
    assert p.read_bytes() == good


# ------------------------------------------------------------------ plan text
@pytest.mark.parametrize("name", list(TABLES))
@pytest.mark.parametrize("profile", ["default", "fast", "small"])
def test_plan_text_round_trips_and_a_saved_plan_gives_the_same_bytes(name, profile):
    data = TABLES[name]()
    b = aura.write_bytes(data, profile=profile)
    text = aura.plan(b)
    assert text_of(parse(text)) == text
    # comments, blank lines and Windows line ends are accepted
    assert parse("# a comment\r\n\r\n" + text.replace("\n", "\r\n") + "# end") == parse(text)
    # the same table written with the plan: the same file, and the planner did no work
    out, rep = aura._write_impl(None, data, report=True, plan=text)
    assert out == b
    assert rep["work"] == {"screened": 0, "priced": 0, "values": 0}, rep["work"]
    assert rep["plan"] == text
    # streamed in pieces with the plan: the same file again
    w = aura.Writer(None, plan=text)
    t = pa.table(aura.read_table(b))
    for lo in range(0, t.num_rows, 997):
        w.write(t.slice(lo, 997))
    assert w.finish() == b


def _updates(n: int, seed: int, side: str = "text") -> dict:
    """Level updates around a slowly moving mid: time, side, price, quantity"""
    x = lcg(4 * n, seed)
    is_ask = x[:n] % 2 == 1
    mid = 10_000 + np.cumsum(x[n : 2 * n] % 3 - 1)
    price = np.where(is_ask, mid + 1 + x[2 * n : 3 * n] % 6, mid - 1 - x[2 * n : 3 * n] % 6) / 100.0
    t = {"ts": 1_700_000_000_000 + np.cumsum(x[3 * n :] % 4), "side": np.where(is_ask, "ask", "bid").astype(object),
         "price": price, "qty": (x[2 * n : 3 * n] // 8 % 40) * 0.5}
    if side == "bool":
        t = {"ts": t["ts"], "is_ask": is_ask, "price": t["price"], "qty": t["qty"]}
    elif side == "int":
        t["side"] = is_ask.astype(np.int64)
    elif side == "xy":
        t["side"] = np.where(is_ask, "y", "x").astype(object)
    return t


def _with_snapshot(n: int, seed: int) -> dict:
    t = _updates(n, seed)
    t["is_snapshot"] = np.arange(n) < 40
    t["seq"] = np.repeat(np.arange(n // 4 + 1), 4)[:n]
    return t


def _no_time(n: int, seed: int) -> dict:
    t = _updates(n, seed)
    del t["ts"]
    return t


BOOK_PLANS = {
    "nothing stated": (lambda n, s: _updates(n, s), {}),
    "every role stated": (lambda n, s: _updates(n, s), dict(ts="ts", side="side", price="price", qty="qty", snapshot=False)),
    "a boolean side": (lambda n, s: _updates(n, s, "bool"), {}),
    "an integer side": (lambda n, s: _updates(n, s, "int"), {}),
    "stated side values": (lambda n, s: _updates(n, s, "xy"), dict(side_values=("x", "y"))),
    "a snapshot flag and a message column": (_with_snapshot, dict(message_columns=["seq"])),
    "no time column": (_no_time, dict(ts=False)),
}


@pytest.mark.parametrize("case", list(BOOK_PLANS))
def test_a_book_plan_carries_the_book_decision(case):
    """The plan of a book gives the same file for the same table, and a book with the plan's roles for other rows"""
    make, stated = BOOK_PLANS[case]
    t = make(5000, 1)
    b = aura.write_book(None, t, **stated)
    text = aura.plan(b)
    assert " book=price groups=bids:-1,asks:1" in text and "\nderived " in text and text_of(parse(text)) == text
    assert aura.write_bytes(t, plan=text) == b                       # a plain write call: the plan says it is a book
    assert aura.write_bytes(t, plan=text, fold=True, ts=False) == b  # what the call says about a book is not used
    other = make(3000, 2)
    o = aura.write_bytes(other, plan=text)
    assert o == aura.write_book(None, other, **stated)
    i, want = aura.info(o), aura.info(b)
    assert i["order_book"] and i["book_roles"] == want["book_roles"]
    assert_tables_identical(aura.read_table(o), aura.read_table(aura.write_bytes(other)))


def test_a_changed_book_plan_costs_size_or_is_refused_never_data():
    """Every line and word of a book's plan changed for another of its own: a plan the writer takes stores the
    table exactly (as a book or not), the others are errors"""
    t = _with_snapshot(600, 5)
    base = aura.plan(aura.write_book(None, t, message_columns=["seq"]))
    want = aura.read_table(aura.write_bytes(t))
    words = sorted({w for ln in base.splitlines() for w in ln.split(" ")[1:] if "=" in w})
    x = lcg(4000, 77)
    written = refused = 0
    for k in range(1000):
        lines = base.splitlines()
        for m in range(1 + int(x[4 * k]) % 2):
            li = int(x[4 * k + 1 + m]) % len(lines)
            parts = lines[li].split(" ")
            wi = int(x[4 * k + 2 + m]) % len(parts)
            new = words[int(x[4 * k + 3]) % len(words)]
            if wi == 0 or int(x[4 * k + 3]) % 7 == 0:
                parts.append(new)  # one more field
            elif int(x[4 * k + 3]) % 7 == 1:
                del parts[wi]
            else:
                parts[wi] = new
            lines[li] = " ".join(parts)
        try:
            out = aura.write_bytes(t, plan="\n".join(lines) + "\n")
        except Exception as e:
            assert isinstance(e, (aura.AuraError, ValueError, TypeError)), repr(e)
            refused += 1
            continue
        assert_tables_identical(aura.read_table(out), want)
        written += 1
    assert written > 20 and refused > 20, (written, refused)


def test_suggest_shows_the_roles_of_a_book():
    t = _with_snapshot(2000, 3)
    text = aura.suggest(t, book=True, message_columns=["seq"], price="price")
    plan = "".join(ln + "\n" for ln in text.splitlines() if not ln.startswith("#"))
    assert "price: float64 kind=float64 scale=2 pred=ladder ctx=depth8 axis=1 role=price pos=2\n" in plan  # stated
    assert "role=quantity,found" in plan and "role=snapshot,found" in plan and "seq: int64 kind=int64 pred=step role=message" in plan
    assert 'derived side: string role=side,found pos=1 values="bid","ask"' in plan
    assert "# qty: state(price) ctx=depth8 (stated, a book's own coding" in text
    for line in ("# time: ts (found)", "# price: price (stated)", "# quantity: qty (found)", "# snapshot: is_snapshot (found)",
                 "# message: seq (stated)", "# side: side (found)"):
        assert line + "\n" in text, line
    assert "# snapshot: none (stated)\n" in aura.suggest(_updates(500, 4), book=True, snapshot=False)
    # the text is a plan: the same book from it, comments and all
    assert aura.write_bytes(t, plan=text) == aura.write_book(None, t, message_columns=["seq"], price="price")


def test_a_wide_book_plan_folds_the_table():
    import isa_cases

    w = isa_cases._wide(3000, 21)
    for b in (aura.write_bytes(w, fold=True), aura.write_book(None, w)):
        text = aura.plan(b)
        assert "role=level_value" in text and aura.write_bytes(w, plan=text) == b
    # and the plan of the plain table keeps it plain, whatever the call says
    plain = aura.write_bytes(w)
    assert aura.write_bytes(w, plan=aura.plan(plain), fold=True) == plain
    other = isa_cases._wide(2000, 22)
    o = aura.write_bytes(other, plan=text)
    assert aura.info(o)["book_layout"] == "wide" and o == aura.write_bytes(other, fold=True)
    assert_tables_identical(aura.read_table(o), aura.read_table(aura.write_bytes(other)))


def test_a_book_plan_on_a_table_it_does_not_fit_is_refused():
    """The first mismatch is named; a table that breaks a book rule under the plan's roles is an error, never a file"""
    text = aura.plan(aura.write_book(None, _updates(5000, 1)))
    assert 'derived side: string role=side,found pos=1 values="bid","ask"' in text
    t = _updates(200, 3)
    cases = {
        "the plan's column 'qty' is not in the table": {k: v for k, v in t.items() if k != "qty"},
        "column 'x' of the table is not in the plan": dict(t, x=np.arange(200)),
        "column 'price' is int64 in the table and float64 in the plan": dict(t, price=np.arange(200)),
        "column 'side' is int64 in the table and string in the plan": dict(t, side=np.arange(200) % 2),
        "'qty' has negative values": dict(t, qty=-t["qty"] - 1),
        "side column 'side' has values other than the stated side values": dict(t, side=np.array(["bid", "ask", "mid", "bid"] * 50, object)),
    }
    for message, table in cases.items():
        with pytest.raises(Exception, match=re.escape(message)):
            aura.write_bytes(table, plan=text)
    # a table plan on the book's table, and a book plan cut down to a table plan with book columns
    with pytest.raises(aura.AuraError, match="is not in the plan"):
        aura.write_bytes(t, plan=aura.plan(aura.write_bytes({k: v for k, v in t.items() if k != "side"})))
    cut = "\n".join(ln for ln in text.replace(" book=price groups=bids:-1,asks:1", "").splitlines() if not ln.startswith("derived")) + "\n"
    with pytest.raises(aura.AuraError):
        aura.write_bytes({k: v for k, v in t.items() if k != "side"}, plan=cut)


def test_names_that_need_quotes_round_trip():
    t = {"a b": [1, 2, 3], 'q"uo\\te': [1.5, 2.5, 3.5], "-lead": ["x", "y", "x"], "#hash": [True, False, True],
         "ünï": [3, 2, 1], "pred=raw": [0, 0, 1], "time": np.arange(3).astype("datetime64[s]")}
    b = aura.write_bytes(t)
    text = aura.plan(b)
    assert '"a b": int64' in text and '"q\\"uo\\\\te": float64' in text and '"-lead": string' in text
    assert text_of(parse(text)) == text and aura.write_bytes(t, plan=text) == b


@pytest.mark.parametrize("text, why", [
    ("", "empty"),
    ("hello\n", "starts with the line"),
    ("aura-plan version=10 block_rows=16 profile=fast time=-\na: int64 kind=int64 pred=raw pos=0\n", "format version 10"),
    ("aura-plan version=11 block_rows=16 profile=fast\na: int64 kind=int64 pred=raw pos=0\n", "needs version="),
    ("aura-plan version=11 block_rows=16 profile=fast time=-\n", "no column"),
    ("aura-plan version=11 block_rows=16 profile=fast time=-\na: int64 kind=int64 pred=raw\n", "line 2.*pos="),
    ("aura-plan version=11 block_rows=16 profile=fast time=-\na: int65 kind=int64 pred=raw pos=0\n", "line 2.*unknown type"),
    ("aura-plan version=11 block_rows=16 profile=fast time=-\na: int64 kind=int64 pred=diff(b) pos=0\n"
     "b: int64 kind=int64 pred=raw pos=1\n", "line 2.*earlier lines"),
    ("aura-plan version=11 block_rows=16 profile=fast time=zz\na: int64 kind=int64 pred=raw pos=0\n", "time column 'zz'"),
    ("aura-plan version=11 block_rows=16 profile=fast time=-\na: int64 kind=int64 pred=raw pos=0\n"
     "a: int64 kind=int64 pred=raw pos=1\n", "line 3.*twice"),
    ("aura-plan version=11 block_rows=16 profile=fast time=-\na: int64 kind=int64 pred=raw pos=5\n", "valid plan"),
    ("aura-plan version=11 block_rows=16 profile=fast time=-\na: string kind=int64 pred=raw pos=0\n", "valid plan"),
    ("aura-plan version=11 block_rows=16 profile=fast time=-\na: int64 kind=int64 pred=raw pos=0 wat=1\n", "unknown field 'wat'"),
    ("aura-plan version=11 block_rows=16 profile=fast time=-\na: int64 kind=int64 pred=float_expr(a) pos=0\n", "line 2"),
    ("aura-plan version=11 block_rows=16 profile=fast time=-\n\"a: int64 kind=int64 pred=raw pos=0\n", "line 2"),
])
def test_a_plan_text_that_is_wrong_is_refused_with_its_line(text, why):
    with pytest.raises(aura.AuraError, match=why):
        aura.write_bytes({"a": [1, 2, 3]}, plan=text)


def test_a_plan_that_does_not_fit_the_table_names_the_first_mismatch():
    t = quotes_table()
    text = aura.plan(aura.write_bytes(t))
    less = {k: v for k, v in t.items() if k != "mid"}
    with pytest.raises(aura.AuraError, match="the plan's column 'mid' is not in the table"):
        aura.write_bytes(less, plan=text)
    with pytest.raises(aura.AuraError, match="column 'extra' of the table is not in the plan"):
        aura.write_bytes({**t, "extra": t["bid"]}, plan=text)
    with pytest.raises(aura.AuraError, match="column 'bid_size' is float64 in the table and int64 in the plan"):
        aura.write_bytes({**t, "bid_size": t["bid_size"].astype(float)}, plan=text)
    with pytest.raises(aura.AuraError, match=r"column 'ts' is timestamp\(ns\) in the table and int64 in the plan"):
        aura.write_bytes({**t, "ts": t["ts"].astype("datetime64[ns]")}, plan=text)
    with pytest.raises(TypeError, match="text of a saved plan"):
        aura.write_bytes(t, plan=b"APLN")
    # the caller's column order is free: the file keeps it, the stored order is the plan's
    back = dict(reversed(list(t.items())))
    b = aura.write_bytes(back, plan=text)
    assert aura.read_table(b).column_names == list(back)
    assert [ln.split(":")[0] for ln in aura.plan(b).splitlines()[1:]] == [ln.split(":")[0] for ln in text.splitlines()[1:]]


# ------------------------------------------------------------------ the safety net: wrong plans cost size only
def edit(plan: str, column: str, **fields: str | None) -> str:
    """Plan text with fields of one column line replaced (None removes the field)"""
    out = []
    for ln in plan.splitlines():
        if ln.startswith(column + ": "):
            head, rest = ln.split(": ", 1)
            parts = rest.split(" ")
            for k, v in fields.items():
                parts = [p for p in parts if not p.startswith(k + "=")]
                if v is not None:
                    parts.insert(-1, f"{k}={v}")
            ln = head + ": " + " ".join(parts)
        out.append(ln)
    return "\n".join(out) + "\n"


def noise_table(n: int = 5000) -> pa.Table:
    """Columns with nothing in common, of every kind a relation can name, with nulls and special floats"""
    r = lcg(8 * n, 99).reshape(8, n)
    f = (r[0] - (1 << 30)) / 7.0
    f[::501] = np.nan
    f[7] = -0.0
    f[9] = np.inf
    dec = (r[1] % 100_000) / 10_000.0
    dec[::333] += 1e-9  # off any decimal scale
    return pa.table({
        "t": pa.array(np.sort(r[2])),
        "u": pa.array(r[3] - (1 << 30)),                       # unsorted integers
        "i": pa.array(r[4] % 1000 - 500, mask=r[4] % 17 == 0),  # small integers with nulls
        "big": pa.array((r[5] << 32) - (r[6] << 31)),
        "f": pa.array(f),
        "g": pa.array((r[7] % 977) * 1.25e-3),
        "dec": pa.array(dec),
        "flag": pa.array(r[5] % 2 == 0),
        "coin": pa.array(r[6] % 2 == 0, mask=r[6] % 29 == 0),
        "word": pa.array([("alpha", "beta", "", "gamma delta", None)[x % 5] for x in r[7].tolist()]),
        "code": pa.array([f"{x % 100000:05d}" if x % 41 else "n/a" for x in r[3].tolist()]),
        "num": pa.array([str(x - 1000) if x % 53 else "+7" for x in r[4].tolist()]),
    })


WRONG_RELATIONS = {
    # a predictor from an unrelated column
    "diff from noise": {"u": ("diff", "big")},
    "diff of floats from noise": {"f": ("diff", "g")},
    "diff of decimals from an integer": {"dec": [("scale", 4), ("diff", "u")]},
    "diff_prev from noise": {"i": ("diff_prev", "u")},
    "signed_step from a noise flag": {"u": ("signed_step", "flag")},
    "key_step from noise": {"big": ("key_step", "i")},
    "key_state from noise": {"i": ("key_state", "word")},
    "delta_diff from noise": {"u": ("delta_diff", "t")},
    "clamp_hi of noise": {"i": ("clamp_hi", "u", "big")},
    "clamp_lo of noise": {"u": ("clamp_lo", "i", "big")},
    # a wrong scale
    "scale 0 on fractions": {"f": ("scale", 0), "g": ("scale", 1), "dec": ("scale", 2)},
    "scale 18 on small decimals": {"g": ("scale", 18), "dec": ("scale", 18)},
    # FOLLOW from noise
    "follow from noise": {"flag": ("follow", "u")},
    "follow of a nullable flag from noise floats": {"coin": ("follow", "f")},
    "follow without a reference": {"flag": "follow", "i": "follow"},
    "follow of numbers from noise": {"i": ("follow", "big")},
    # the product of unrelated columns
    "product of noise": {"u": ("product", "i", "big")},
    "product of noise into decimals": {"dec": [("scale", 4), ("product", "g", "i")]},
    "float_expr of noise": {"f": ("float_expr", "g", "dec")},
    "float_expr of one noise column": {"g": ("float_expr", "f")},
    "float_expr from integers": {"f": ("float_expr", "u", "big")},
    # a wrong time column
    "an unsorted time column": {"u": "time"},
    "a time column with nulls": {"i": "time"},
    "a float time column with NaN": {"f": "time"},
    # own-history predictors on columns that have no such history
    "step and grid on noise": {"u": "step", "big": "grid", "f": "step", "g": "grid"},
    "flip on a noise flag": {"flag": "flip", "coin": "flip"},
    "everything plain": {k: "plain" for k in ("t", "u", "i", "big", "f", "g", "dec", "flag", "coin", "word", "code", "num")},
    # text ids against numbers and numbers against text ids
    "text from noise numbers": {"word": ("diff", "u"), "code": ("diff_prev", "i")},
    "numbers from noise text": {"u": ("diff", "word"), "i": ("key_state", "code")},
    # predictors on kinds they were not made for
    "predictors across kinds": {"flag": ("diff", "u"), "coin": ("product", "u", "i"), "big": ("signed_step", "word"),
                                "word": ("follow", "u"), "f": ("follow", "big"), "i": ("clamp_hi", "f", "g"),
                                "g": "grid", "code": "step", "num": ("key_step", "dec")},
    # relations in a chain: the stored order has to follow them
    "a chain against the caller's order": {"t": ("diff", "u"), "u": ("diff", "big"), "big": ("diff", "i")},
}

SIZES: dict[str, tuple[int, int]] = {}  # case -> (bytes written wrongly, bytes automatic), printed by the last test


@pytest.mark.parametrize("case", list(WRONG_RELATIONS))
@pytest.mark.parametrize("discover", [True, False])
def test_a_wrong_stated_relation_costs_size_never_data(case, discover):
    t = noise_table()
    auto = len(aura.write_bytes(t))
    b = roundtrip(t, relations=WRONG_RELATIONS[case], discover=discover, block_size=1024)
    assert_tables_identical(aura.read_table(roundtrip(t, relations=WRONG_RELATIONS[case], discover=discover)), t)
    if discover:
        SIZES["relation: " + case] = (len(roundtrip(t, relations=WRONG_RELATIONS[case])), auto)
    # the stated predictor is in the file as stated
    cols = {c["name"]: c for c in aura.info(b)["columns"]}
    for name, how in WRONG_RELATIONS[case].items():
        for one in how if isinstance(how, list) else [how]:
            head = one if isinstance(one, str) else one[0]
            if head not in ("plain", "time", "scale"):
                assert cols[name]["predictor"] == head
                assert cols[name]["refers_to"] == ([] if isinstance(one, str) else list(one[1:]))
    if "time" in str(WRONG_RELATIONS[case]):
        assert aura.info(b)["time_column"] == next(iter(WRONG_RELATIONS[case]))


def test_stated_relations_that_cannot_be_stored_are_refused_at_the_first_batch():
    t = noise_table()
    for rel, why in [
        ({"u": ("diff", "nope")}, "its reference 'nope' is not a column"),
        ({"nope": "plain"}, "no such column 'nope'"),
        ({"u": ("diff", "u")}, "cannot be predicted from itself"),
        ({"u": ("diff", "big"), "big": ("diff", "u")}, "in a circle"),
        ({"u": "diff"}, "needs a reference column"),
        ({"u": ("product", "i")}, "needs two reference columns"),
        ({"u": ("step", "i")}, "takes no reference column"),
        ({"u": "ladder"}, "not a predictor a table column can be stated with"),
        ({"word": ("float_expr", "f")}, "float_expr is for float columns"),
        ({"u": "flip"}, "flip is for boolean columns"),
        ({"f": [("scale", 2), ("float_expr", "g")]}, "float_expr codes raw floats"),
        ({"f": [("scale", 2), "plain"]}, "stated plain and with a decimal scale"),
        ({"u": ["plain", "step"]}, "two stated relations"),
    ]:
        with pytest.raises(aura.AuraError, match=why):
            aura.write_bytes(t, relations=rel)
    with pytest.raises(ValueError, match="the predictors are"):
        aura.write_bytes(t, relations={"u": ("differ", "big")})
    with pytest.raises(ValueError, match="expected"):
        aura.write_bytes(t, relations={"u": ("scale", 99)})


def plan_cases() -> dict:
    """name -> (table to write, plan text): every kind of wrong saved plan"""
    noise = noise_table()
    base = aura.plan(aura.write_bytes(noise))
    cases = {}
    # a plan from a file of different data with the same schema
    for name in ("trades", "quotes", "bars"):
        good = aura.plan(aura.write_bytes(TABLES[name]()))
        other = table(name, seed=77) if name != "bars" else table(name, n=3000)
        # the same columns holding the noise table's kind of values: shuffle every column on its own
        rows = np.argsort(lcg(other.num_rows, 5))
        mixed = pa.table({c: other[c].take(rows if k % 2 else rows[::-1]) for k, c in enumerate(other.column_names)})
        cases[f"plan of other {name}"] = (other, good)
        cases[f"plan of {name} on shuffled columns"] = (mixed, good)
    # values the plan's file never had: nulls, NaN, values off the scale, strings not of the text form
    q = table("quotes")
    qplan = aura.plan(aura.write_bytes(q.slice(0, 100)))  # one block, no nulls: no nullable flag, no exceptions?
    holes = pa.table({c: pa.array(q[c].to_pylist()[:50] + [None] * 3 + q[c].to_pylist()[53:]) for c in q.column_names
                      if c != "ts"} | {"ts": q["ts"]}).select(q.column_names)
    cases["nulls where the plan has none"] = (holes, qplan)
    odd = q.set_column(1, "bid", pa.array(np.where(np.arange(q.num_rows) % 7 == 0, np.pi, q["bid"].to_numpy())))
    odd = odd.set_column(5, "mid", pa.array(np.where(np.arange(q.num_rows) % 5 == 0, np.nan, q["mid"].to_numpy())))
    cases["values off the plan's scale"] = (odd, aura.plan(aura.write_bytes(q)))
    # wrong text forms: a plan that says integer text, a template and UUID text for free text
    types = table("types")
    tplan = aura.plan(aura.write_bytes(types))
    swapped = types.set_column(types.column_names.index("itext"), "itext", types["sym"])
    swapped = swapped.set_column(types.column_names.index("utext"), "utext", types["ttext"])
    swapped = swapped.set_column(types.column_names.index("ttext"), "ttext", types["itext"])
    cases["text forms on other text"] = (swapped, tplan)
    exc = "nullable,exceptions"
    cases["text=int on words"] = (noise, edit(base, "word", text="int", kind="int64", pred="step", flags=exc))
    cases["text=uuid on words"] = (noise, edit(base, "word", text="uuid(lower)", kind="bytes16", flags=exc))
    cases["a template on words"] = (noise, edit(base, "word", text='template("00:00",0,1,3,4)', kind="int64", flags=exc))
    cases["text forms swapped"] = (noise, edit(edit(base, "code", text="int"), "num", text='template("0-0",0,2)'))
    cases["no text form where the plan found one"] = (noise, edit(edit(base, "code", text=None, kind="str", pred="raw", flags="nullable"),
                                                              "num", text=None, kind="str", pred="raw", flags="nullable"))
    # a wrong scale, a wrong time column, a wrong stored order, flags taken away
    cases["scale 0 everywhere"] = (noise, edit(edit(edit(base, "f", scale="0", flags="nullable,exceptions"), "g", scale="0"),
                                           "dec", scale="1"))
    cases["raw floats"] = (noise, edit(edit(base, "g", scale="raw", flags="nullable"), "dec", scale="raw", flags="nullable"))
    assert " time=-\n" in base
    cases["an unsorted time column"] = (noise, base.replace(" time=-\n", " time=u\n"))
    cases["a time column of raw floats with NaN"] = (noise, base.replace(" time=-\n", " time=f\n"))
    tr = table("trades")
    cases["no time column where there is one"] = (tr, aura.plan(aura.write_bytes(tr)).replace(" time=ts\n", " time=-\n"))
    cases["the price as the time column"] = (tr, aura.plan(aura.write_bytes(tr)).replace(" time=ts\n", " time=id\n"))
    lines = base.splitlines()
    refs = any("(" in ln.split(" pred=")[1].split(" ")[0] or " ctx=" in ln and "(" in ln.split(" ctx=")[1] for ln in lines[1:])
    if not refs:
        cases["the stored order reversed"] = (noise, "\n".join([lines[0]] + lines[:0:-1]) + "\n")
    cases["flags taken away"] = (noise, "\n".join(
        " ".join(p for p in ln.split(" ") if not p.startswith("flags=") or " text=" in ln)
        for ln in lines) + "\n")
    # predictors of the wrong shape, stated in the plan: every one the schema rules allow on these columns
    order = [ln.split(":")[0] for ln in lines[1:]]
    assert order.index("flag") < order.index("coin") < order.index("i") < order.index("t") < order.index("u") < \
        order.index("big") < order.index("f") < order.index("g"), order  # the cases below refer backwards
    cases["predictors from noise"] = (noise, edit(edit(edit(edit(edit(
        base, "u", pred="diff(t)"), "big", pred="product(t,u)"), "coin", pred="follow(flag)", form="gaps"),
        "g", pred="float_expr(f)", form="2"), "t", pred="clamp_hi(i,flag)"))
    cases["more predictors from noise"] = (noise, edit(edit(edit(edit(
        base, "u", pred="key_step(i)"), "big", pred="delta_diff(t)"), "g", pred="float_expr(dec,f)", form="9"),
        "dec", pred="diff_prev(i)"))
    cases["follow forms"] = (noise, edit(edit(edit(base, "flag", pred="follow", form="changes"),
                                              "coin", pred="follow(flag)", form="flags"), "u", pred="follow(i)", form="gaps"))
    cases["contexts from noise"] = (noise, edit(edit(edit(base, "u", ctx="zero2"), "big", ctx="sign3(u)"), "t", ctx="dt6"))
    # an omit column whose condition is noise: numbers stay exact
    cases["omit_when_zero on numbers"] = (noise, edit(base, "big", flags="nullable,omit_when_zero", cond="u"))
    cases["omit_when_zero and shift_m1 on numbers"] = (noise, edit(base, "big", flags="omit_when_zero,shift_m1", cond="i"))
    cases["omit_when_zero on decimals"] = (noise, edit(base, "dec", flags="omit_when_zero", cond="i"))
    return cases


PLAN_CASES = plan_cases()


@pytest.mark.parametrize("case", list(PLAN_CASES))
def test_a_wrong_saved_plan_costs_size_never_data(case):
    t, plan = PLAN_CASES[case]
    auto = len(aura.write_bytes(t))
    try:
        b = roundtrip(t, plan=plan)
    except aura.AuraError as e:  # a plan the writer cannot make safe is refused, with the reason; never written wrongly
        assert "plan" in str(e), e
        pytest.skip(f"refused: {e}")
    SIZES["plan: " + case] = (len(b), auto)
    # small blocks and streaming: the same rows again
    small = plan.replace("block_rows=65536", "block_rows=512")
    assert_tables_identical(aura.read_table(aura.write_bytes(t, plan=small)), t)
    w = aura.Writer(None, plan=small)
    for lo in range(0, t.num_rows, 300):
        w.write(t.slice(lo, 300))
    assert_tables_identical(aura.read_table(w.finish()), t)


def test_the_cases_the_brief_names_are_written_not_refused():
    """The refusals are few and named; the wrong plans of the safety net must be written and read back"""
    refused = []
    for case, (t, plan) in PLAN_CASES.items():
        try:
            aura.write_bytes(t, plan=plan)
        except aura.AuraError as e:
            refused.append((case, str(e)))
    assert refused == [], refused


def test_text_stored_only_where_a_condition_holds_is_refused_not_lost():
    """The text omit case: a plan that stores a text column only on the rows where another column is not 0 would
    lose the text of the other rows (the reader gives them the empty string). The writer refuses the plan."""
    t = noise_table()
    base = aura.plan(aura.write_bytes(t))
    with pytest.raises(aura.AuraError, match="column 'word' is text stored only where 'flag' is not 0"):
        aura.write_bytes(t, plan=edit(base, "word", flags="nullable,omit_when_zero", cond="flag"))
    # text stored as numbers takes exceptions, and an omit column cannot (3.4): such a plan is not a plan
    with pytest.raises(aura.AuraError, match="valid plan"):
        aura.write_bytes(t, plan=edit(base, "code", flags="omit_when_zero,exceptions", cond="flag"))
    with pytest.raises(aura.AuraError, match="valid plan"):  # a text column cannot be the time column
        aura.write_bytes(t, plan=base.replace(" time=-\n", " time=word\n"))
    # a float time column at a decimal scale could not keep a value off the scale: refused as well
    g = pa.table({"x": pa.array(np.arange(100) * 0.5), "y": pa.array(np.arange(100))})
    plan = aura.plan(aura.write_bytes(g, ts="x"))
    assert " time=x" in plan and "x: float64 kind=float64 scale=raw" in plan
    with pytest.raises(aura.AuraError, match="time column 'x' is a float at 1 decimals"):
        aura.write_bytes(g, plan=plan.replace("x: float64 kind=float64 scale=raw", "x: float64 kind=float64 scale=1"))


# ------------------------------------------------------------------ cross-binding byte identity
QUOTE_RELATIONS = {"bid": ("scale", 3), "ask": ("diff", "bid"), "mid": ("float_expr", "bid", "ask"), "bid_size": "plain"}


def cross_binding_files() -> dict:
    """The files tests/type_matrix.rs writes with the Rust crate and its command line tool from the same rows: the
    two tables above written as they are, with a description, with a saved plan made from other rows, with stated
    relations and without discovery"""
    q, tr = quotes_table(), trades_table()
    plan = aura.plan(aura.write_bytes(tr))
    return {
        "trades": aura.write_bytes(tr),
        "quotes": aura.write_bytes(q),
        "notes": aura.write_bytes(q, description="cross-binding quotes"),
        "plan_other_rows": aura.write_bytes(trades_table(seed=77), plan=plan),
        "stated": aura.write_bytes(q, relations=QUOTE_RELATIONS),
        "no_discover": aura.write_bytes(q, discover=False),
        "stated_no_discover": aura.write_bytes(q, relations=QUOTE_RELATIONS, discover=False),
    }


def test_cross_binding_plan_hashes():
    """Python here and Rust in tests/type_matrix.rs check the SHA-256 of these files against tests/type_matrix.json"""
    if not MATRIX_HASHES.is_file():
        pytest.skip("tests/type_matrix.json is in the repository checkout, not next to a copied test folder")
    files = cross_binding_files()
    got = {k: hashlib.sha256(v).hexdigest() for k, v in files.items()}
    assert got == json.loads(MATRIX_HASHES.read_text())["plans"], json.dumps(got, indent=1)
    # a saved plan of the same rows is the automatic file; the plan text is the same text in every binding
    assert aura.write_bytes(quotes_table(), plan=aura.plan(files["quotes"])) == files["quotes"]
    assert hashlib.sha256(aura.plan(files["trades"]).encode()).hexdigest() == \
        json.loads(MATRIX_HASHES.read_text())["texts"]["trades_plan"]


# ------------------------------------------------------------------ what the writer found; no discovery
def test_suggest_is_a_plan_and_names_the_relations_it_found():
    t = quotes_table()
    text = aura.suggest(t)
    b = aura.write_bytes(t)
    assert text.startswith(aura.plan(b)) and aura.write_bytes(t, plan=text) == b
    notes = [ln for ln in text.splitlines() if ln.startswith("# ")]
    rel = {ln[2:].split(":")[0]: ln for ln in notes if "bytes/row" in ln}
    assert "ask" in rel and "mid" in rel, text
    assert "saves" in rel["mid"] and "float_expr(bid,ask)" in rel["mid"] and "instructions/row" in rel["mid"]
    saved = float(rel["mid"].split("saves ")[1].split(" ")[0])
    assert saved > 0.5  # the mid price costs next to nothing once it is computed from the two sides
    assert "No relation between columns was found" in aura.suggest({"a": lcg(500, 3), "b": lcg(500, 4)})


def test_report_returns_the_plan_and_the_planners_work(tmp_path):
    t = quotes_table()
    rep = aura.write(tmp_path / "q.aura", t, report=True)
    assert rep["plan"] == aura.plan(tmp_path / "q.aura") and rep["text"].startswith(rep["plan"])
    assert rep["work"]["priced"] > 0 and rep["work"]["values"] > 0
    again = aura.write(tmp_path / "q2.aura", t, plan=rep["plan"], report=True)
    assert again["work"] == {"screened": 0, "priced": 0, "values": 0}
    assert (tmp_path / "q.aura").read_bytes() == (tmp_path / "q2.aura").read_bytes()
    assert aura.write(tmp_path / "q3.aura", t) is None


def test_no_discovery_stores_stated_relations_and_plain_columns():
    t = quotes_table()
    out, rep = aura._write_impl(None, t, report=True, discover=False)
    assert_tables_identical(aura.read_table(out), aura.read_table(aura.write_bytes(t)))
    cols = aura.info(out)["columns"]
    assert all(c["predictor"] == "raw" and c["refers_to"] == [] and c["context"] == "none" for c in cols)
    assert all(c["decimals"] is None for c in cols) and aura.info(out)["time_column"] == "ts"
    assert rep["work"] == {"screened": 0, "priced": 0, "values": 0}
    assert [ln.split(":")[0] for ln in rep["plan"].splitlines()[1:]] == list(t)  # the caller's order
    # with relations stated: those, and nothing else is looked for
    rel = {"bid": ("scale", 3), "ask": [("scale", 3), ("diff", "bid")], "mid": ("float_expr", "bid", "ask"), "ts": "step"}
    out2, rep2 = aura._write_impl(None, t, report=True, discover=False, relations=rel)
    assert_tables_identical(aura.read_table(out2), aura.read_table(out))
    got = {c["name"]: (c["predictor"], c["refers_to"], c["decimals"]) for c in aura.info(out2)["columns"]}
    assert got["ask"] == ("diff", ["bid"], 3) and got["mid"] == ("float_expr", ["bid", "ask"], None)
    assert got["ts"][0] == "step" and got["bid_size"] == ("raw", [], None)
    assert len(out2) < len(out) / 2
    assert 0 < rep2["work"]["priced"] < aura._write_impl(None, t, report=True)[1]["work"]["priced"]
    # a relation is used in place of discovery for its column, and the result can beat nothing stated
    auto = aura.write_bytes(t)
    stated = aura.write_bytes(t, relations={"mid": ("float_expr", "bid", "ask")})
    assert_tables_identical(aura.read_table(stated), aura.read_table(auto))
    assert len(stated) <= len(auto) * 1.02


def _plan_text_round_trip(data: bytes) -> tuple[int, str]:
    """The plan of a file opened without checksum verification, as text, parsed back: (return code, the error)"""
    lib = load_lib()
    buf = (ctypes.c_uint8 * len(data)).from_buffer_copy(data)
    f, p, n, t = ctypes.c_void_p(), ctypes.c_void_p(), ctypes.c_int64(), ctypes.c_void_p()
    assert lib.aura_file_open_mem(ctypes.byref(f), buf, len(data), 0) == 0
    assert lib.aura_file_plan(f, ctypes.byref(p), ctypes.byref(n)) == 0
    rc = lib.aura_plan_text(p, n, ctypes.byref(t))
    if rc != 0:
        return rc, lib.aura_last_error().decode()
    p2, n2 = ctypes.c_void_p(), ctypes.c_int64()
    rc = lib.aura_plan_parse(ctypes.string_at(t), ctypes.byref(p2), ctypes.byref(n2))
    if rc != 0:
        return rc, lib.aura_last_error().decode()
    assert ctypes.string_at(p, n.value) == ctypes.string_at(p2, n2.value)
    return 0, ""


def test_plan_text_of_files_no_writer_makes():
    """Two findings of the hostile-file fuzzer: files a reader takes whose plan had a text the parser refused"""
    book = aura.write_book(
        None,
        {"ts": np.repeat(np.arange(50) * 10, 4), "side": np.tile(np.array(["bid", "bid", "ask", "ask"], object), 50),
         "price": np.tile(np.array([99.5, 99.0, 100.5, 101.0]), 50), "qty": np.arange(200) % 7 + 1.0})
    text = aura.plan(book)
    assert " groups=bids:-1,asks:1" in text and "role=price,found" in text  # the book decision, found roles marked
    # a group direction is any int8 (docs/SPEC.md 7.3): the header says -2, the text says -2 and parses back
    at = book.index(b"\x04bids") + 5
    assert book[at] == 0xFF
    other = book[:at] + b"\xfe" + book[at + 1 :]
    assert _plan_text_round_trip(book) == (0, "") and _plan_text_round_trip(other) == (0, "")
    # two stored columns of one name: the reader takes the file; a plan text names every column once, so there is none
    plain = aura.write_bytes({"aa": np.arange(100), "ab": np.arange(100) * 3}, discover=False)
    header = 529 + plain[528]
    at = plain.index(b"\x02ab", header) + 2
    twice = plain[:at] + b"a" + plain[at + 1 :]
    rc, err = _plan_text_round_trip(twice)
    assert rc == -12 and "two columns named 'aa'" in err
    assert _plan_text_round_trip(plain) == (0, "")
    # a zero byte in a name (a third finding): the name every caller would see is not the stored one, and the
    # plan of the file did not read back; such a file is refused when it is opened
    for nul in (plain[:at] + b"\0" + plain[at + 1 :], plain[: at - 1] + b"\0" + plain[at:]):
        buf = (ctypes.c_uint8 * len(nul)).from_buffer_copy(nul)
        f = ctypes.c_void_p()
        assert load_lib().aura_file_open_mem(ctypes.byref(f), buf, len(nul), 0) != 0
    book_nul = book.replace(b"\x04bids", b"\x04b\0ds")
    buf = (ctypes.c_uint8 * len(book_nul)).from_buffer_copy(book_nul)
    f = ctypes.c_void_p()
    assert book_nul != book and load_lib().aura_file_open_mem(ctypes.byref(f), buf, len(book_nul), 0) != 0


def test_a_book_has_notes_and_a_description():
    t = {"ts": np.repeat(np.arange(50) * 10, 4), "side": np.tile(np.array(["bid", "bid", "ask", "ask"], object), 50),
         "price": np.tile(np.array([99.5, 99.0, 100.5, 101.0]), 50), "qty": np.arange(200) % 7 + 1.0}
    b = aura.write_book(None, t, description="a book for the notes test")
    i = aura.info(b)
    assert i["notes_ok"] and i["description"] == "a book for the notes test" and i["order_book"]
    assert "\nrows: 50 messages, 200 level rows (an order book)\n" in i["notes"]
    plain = aura.write_book(None, t)
    assert plain[:16] == b[:16] and plain[528:] == b[528:] and plain[16:528] != b[16:528]


def test_form_in_a_plan_text_goes_with_its_predictor():
    """A finding of the hostile-file fuzzer (seed numbers 4 and 5 of the 10-minute run): the parser took a follow
    column with a form number only float_expr has, and a form on a column that has none; the plan it gave then
    had no text and no writer took it. The texts are the fuzzer's."""
    head = "aura-plan version=11 block_rows=65536 profile=default time=ts\nts: int64 kind=int64 pred=grid pos=0\n"
    close = "close: float64 kind=float64 scale=2 pred=step pos=1\n"
    for line, message in (
        ("notional: float64 kind=float64 scale=raw pred=follow form=7 pos=2\n", "form=7 is not a form of follow"),
        ("side: bool kind=bool pred=follow(close) form=gaps form=11 pos=2\n", "form=11 is not a form of follow"),
        ("vol: float64 kind=float64 form=gaps pred=step pos=2\n", "form= goes with pred=follow or pred=float_expr, not with pred=step"),
    ):
        p, n = ctypes.c_void_p(), ctypes.c_int64()
        rc = load_lib().aura_plan_parse((head + close + line).encode(), ctypes.byref(p), ctypes.byref(n))
        assert rc == -12 and not p.value and message in load_lib().aura_last_error().decode(), load_lib().aura_last_error()
    # the forms a writer plans still parse and print back
    for line in ("side: bool kind=bool pred=follow(close) form=gaps pos=2\n", "side: bool kind=bool pred=follow(close) pos=2\n",
                 "mid: float64 kind=float64 scale=raw pred=float_expr(close) form=7 pos=2\n"):
        assert text_of(parse(head + close + line)) == head + close + line


def test_discovery_is_the_default_and_can_be_asked_for():
    """discover=None passes no flag (the core's default, AURA_W_DEFAULT_FLAGS: discovery); True asks for it"""
    t = quotes_table()
    assert aura.write_bytes(t) == aura.write_bytes(t, discover=True) == aura.write_bytes(t, discover=None)
    assert aura.write_bytes(t, discover=False) != aura.write_bytes(t)
    opt = C.AuraWriteOptionsC()
    opt.flags = C.AURA_W_DISCOVER | C.AURA_W_NO_DISCOVER
    w = ctypes.c_void_p()
    assert C.load_lib().aura_writer_open(ctypes.byref(w), None, None, 0, ctypes.byref(opt)) == -1  # AURA_ERR_ARGS
    assert b"both given" in C.load_lib().aura_last_error()


def test_zz_print_what_wrong_plans_cost(capsys):
    """Not a check: the size of every wrongly planned file against the automatic one (run with -s to see it)"""
    with capsys.disabled():
        print("\n  wrong plan or relation: bytes written, bytes automatic, ratio")
        for case, (wrong, auto) in SIZES.items():
            print(f"  {case:55s} {wrong:9d} {auto:9d} {wrong / auto:6.2f}x")
