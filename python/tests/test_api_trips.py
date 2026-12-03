"""What a first user tripped over: book roles with a float time, a book of events that never removes a level, plans
of a book, errors that name their column, what the writer's report shows. Generated data of the shapes met."""

from __future__ import annotations

import numpy as np
import pytest

import aura


def event_stream(n: int = 6000, seed: int = 1, names=("ts", "side", "action", "price", "qty", "update_id", "n")):
    """A book of events (set / make / take), quantity never 0: float seconds with one decimal, side 1 / 2, an id
    that rises by the row's count. Bids below asks on every row."""
    r = np.random.default_rng(seed)
    t = 1_700_000_000.0 + np.cumsum(r.integers(0, 3, n)) / 10.0
    side = r.integers(1, 3, n)
    mid = 50_000 + np.cumsum(r.integers(-1, 2, n))
    off = r.integers(1, 30, n)
    price = np.where(side == 2, mid - off, mid + off) / 10.0
    qty = r.integers(1, 5000, n) / 1000.0
    cnt = r.integers(0, 15, n)
    uid = 24_000_000_000 + np.concatenate([[0], np.cumsum(cnt[:-1])])
    action = np.array(["set", "make", "take"], dtype=object)[r.integers(0, 3, n)]
    return dict(zip(names, (t, side, action, price, qty, uid, cnt)))


def test_a_float_time_is_a_time_candidate_and_two_candidates_are_ambiguous():
    """A sorted float column of seconds is a time candidate next to a rising integer id: with neutral names nothing
    decides between them and the error names both; a time word as the whole name decides (docs/SPEC.md 7.9)."""
    neutral = event_stream(names=("c0", "side", "action", "price", "qty", "c5", "n"))
    s = aura.suggest_book(neutral)
    assert s["roles"]["time"]["column"] is None and s["roles"]["time"]["candidates"] == ["c0", "c5"]
    assert "the time could be 'c0' or 'c5'" in s["message"]
    with pytest.raises(ValueError, match="the time could be 'c0' or 'c5'"):
        aura.write_book(None, neutral)
    s = aura.suggest_book(event_stream())
    assert s["roles"]["time"] == {"column": "ts", "evidence": "by name", "candidates": []}
    b = aura.write_book(None, event_stream())
    assert aura.info(b)["time_column"] == "ts"


def test_a_plain_write_says_no_time_column_was_taken_and_which_would_qualify():
    """A plain table whose time is float seconds: the report says no time column was taken and names the columns
    that would qualify if stated."""
    t = event_stream()
    text = aura.suggest(t)
    line = [x for x in text.splitlines() if x.startswith("# time:")]
    assert len(line) == 1 and "would qualify if stated" in line[0], text
    assert "'ts'" in line[0] and "'update_id'" in line[0] and "'price'" not in line[0]
    assert not [x for x in aura.suggest(t, ts="ts").splitlines() if x.startswith("# time:")]


def test_a_book_that_never_removes_a_level_and_ends_crossed_says_so(tmp_path):
    """Quantity never 0: no level ever leaves the book, the replayed book ends crossed. suggest_book, the report and
    info say it in one sentence (a note, not an error); a book of levels gets no note."""
    t = event_stream()
    assert aura.suggest_book(t)["note"] == "no row removes a level (no quantity is 0)"
    p = tmp_path / "events.aura"
    aura.write_book(p, t)
    note = "no row removes a level (no quantity is 0); the book ends crossed (best bid above best ask)"
    assert aura.info(p)["book_note"] == note
    assert f"# book: {note}" in aura.suggest(t, book=True).splitlines()
    aura.edit_notes(p, description="kept")
    assert aura.info(p)["book_note"] == note and aura.info(p)["description"] == "kept"
    levels = dict(t, qty=np.where(np.arange(len(t["qty"])) % 7 == 0, 0.0, t["qty"]))
    assert aura.suggest_book(levels)["note"] is None
    assert "removes" not in aura.info(aura.write_book(None, levels)).get("book_note", "")
    book = {"t": np.repeat(np.arange(4), 4), "side": np.tile([0, 0, 1, 1], 4),
            "price": np.tile([99.0, 98.0, 101.0, 102.0], 4), "qty": np.array([1.0, 2, 3, 4] * 3 + [0, 2, 3, 0])}
    assert aura.suggest_book(book)["note"] is None
    assert "book_note" not in aura.info(aura.write_book(None, book))


def test_a_book_plan_takes_its_coding_or_says_why_not():
    """Edits of a book's saved plan are taken (a message or level column's predictor and context, a larger exact
    scale) or refused with an error; never silently planned again (docs/SPEC.md 5.5)."""
    t = event_stream()
    b = aura.write_book(None, t, ts="ts")
    text = aura.plan(b)
    assert aura.write_bytes(t, plan=text) == b  # the plan's own table: the plan's file
    edited = text.replace("n: int64 kind=int64 pred=raw axis=1", "n: int64 kind=int64 pred=step ctx=sign3(update_id) axis=1")
    assert edited != text
    cols = {c["name"]: c for c in aura.info(aura.write_bytes(t, plan=edited))["stored_columns"]}
    assert cols["n"]["predictor"] == "step" and cols["n"]["context"] == "sign3"
    wider = text.replace("qty: float64 kind=float64 scale=3", "qty: float64 kind=float64 scale=6")
    out = aura.write_bytes(t, plan=wider)
    assert {c["name"]: c for c in aura.info(out)["stored_columns"]}["qty"]["decimals"] == 6
    assert aura.read(out)["qty"].tobytes() == t["qty"].tobytes()
    with pytest.raises(aura.AuraError, match="column .qty. has kind=float64 scale=1 in the plan"):
        aura.write_bytes(t, plan=text.replace("qty: float64 kind=float64 scale=3", "qty: float64 kind=float64 scale=1"))
    with pytest.raises(aura.AuraError, match="a book codes its quantity as pred=state ctx=depth8"):
        aura.write_bytes(t, plan=text.replace("pred=state(price) ctx=depth8", "pred=state(price) ctx=price_path5"))


def test_an_invalid_plan_names_the_column_and_the_rule():
    """The plan-text error says which column breaks which rule (a plan's line order is its storage order)."""
    t = {"t": np.arange(100) / 10.0 + 1.0, "a": np.arange(100, dtype=np.int64), "b": np.arange(100) % 2 == 0}
    head = "aura-plan version=11 block_rows=65536 profile=default time=t\n"
    noref = (head + "t: float64 kind=float64 scale=raw pred=grid pos=0\n"
             "a: int64 kind=int64 pred=diff pos=1\nb: bool kind=bool pred=flip pos=2\n")
    with pytest.raises(aura.AuraError, match="column 'a': its predictor needs a reference"):
        aura.write_bytes(t, plan=noref)
    exc = (head + "t: float64 kind=float64 scale=1 pred=step flags=exceptions pos=0\n"
           "b: bool kind=bool pred=flip pos=2\na: int64 kind=int64 pred=step pos=1\n")
    with pytest.raises(aura.AuraError, match="column 't': exceptions are for"):
        aura.write_bytes(t, plan=exc)


def test_the_report_shows_every_column_with_its_predictor_context_and_bytes():
    """suggest / report=True: one line per column, the predictor and the context taken with their bytes per row,
    so a user sees what there is to state."""
    t = event_stream()
    lines = {ln[2:].split(":")[0]: ln for ln in aura.suggest(t).splitlines() if "bytes/row" in ln}
    assert set(lines) == set(t), lines
    for name, ln in lines.items():
        pred = next(x for x in aura.suggest(t).splitlines() if x.startswith(name + ":")).split("pred=")[1].split()[0]
        assert ln.startswith(f"# {name}: {pred}"), (ln, pred)
