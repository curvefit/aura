"""The reference files (tests/reference/, see its README.md) hold the core to the bytes and results a second
implementation must reproduce: (a) writing each case's input with its call gives the committed .aura file byte for
byte; (b) reading the committed file gives the committed expected tables, replay arrays and books; (c) the refused
files are refused with their error. Run under every instruction set like the rest of the suite (AURA_ISA)."""
from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
from typing import Any

import numpy as np
import pyarrow as pa
import pytest

import aura
import capi
import reference_io as rio


def _folder() -> Path | None:
    here = Path(__file__).resolve().parent
    env = os.environ.get("AURA_REFERENCE_DIR")
    for p in ([Path(env)] if env else []) + [here / "reference", here.parents[1] / "tests" / "reference"]:
        if (p / "manifest.json").is_file():
            return p
    return None


REF = _folder()
MANIFEST: dict[str, Any] = json.loads((REF / "manifest.json").read_text(encoding="utf-8")) if REF else {"cases": [], "refused": []}
CASES = {c["name"]: c for c in MANIFEST["cases"]}
pytestmark = pytest.mark.skipif(REF is None, reason="tests/reference/ not found (CI copies it beside the tests)")

REGENERATE = ("if the format or the writer's choices changed on purpose, regenerate with tools/make_reference.py "
              "and commit (a format change also bumps AURA_VERSION and updates docs/SPEC.md); if not, this is a bug")
ERRORS = {"AURA_ERR_CORRUPT": -4, "AURA_ERR_CRC": -5, "AURA_ERR_VERSION": -6}


def _blob(path: str) -> bytes:
    assert REF is not None
    return (REF / path).read_bytes()


def _input_table(c: dict[str, Any]) -> pa.Table:
    t = c["input"]
    blob = _blob(t["blob"])
    return pa.table({col["name"]: rio.arrow_from_canon(col, t["rows"], blob) for col in t["columns"]})


def _write(c: dict[str, Any]) -> bytes:
    """The case's call through the Python binding, with its options as the manifest records them."""
    kw = dict(c["python_options"])
    if "plan" in kw:
        kw["plan"] = _blob(f"{c['name']}/{kw['plan']}").decode("utf-8")
    if "relations" in kw:
        kw["relations"] = {k: tuple(v) if isinstance(v, list) and v and isinstance(v[0], str) else v
                           for k, v in kw["relations"].items()}
    if "side_values" in kw:
        kw["side_values"] = tuple(kw["side_values"])
    if c["call"] == "write_book":
        return aura.write_book(None, _input_table(c), **kw)
    return aura.write_bytes(_input_table(c), **kw)


def _first_difference(a: bytes, b: bytes) -> str:
    k = next((i for i in range(min(len(a), len(b))) if a[i] != b[i]), min(len(a), len(b)))
    return f"{len(a)} bytes written, {len(b)} committed, first difference at byte {k}"


def _canon_columns(tab: dict[str, Any]) -> list[tuple[str, Any, Any, Any, int]]:
    blob = _blob(tab["blob"])
    out = []
    for col in tab["columns"]:
        validity, values, offsets = rio.column_bytes(col, blob)
        out.append((col["name"], validity, values, offsets, col["null_count"]))
    return out


def _read_columns(data: bytes, types: dict[str, Any], **kw: Any) -> tuple[list[tuple[str, Any, Any, Any, int]], int]:
    got = aura.read(data, as_arrow=True, **kw)
    out = []
    for name in got.column_names:
        c = rio.canon_from_arrow(got.column(name), types[name])
        out.append((name, c["validity"], c["values"], c["offsets"], c["null_count"]))
    return out, got.num_rows


def _compare_tables(case: str, what: str, got: list[Any], rows: int, want: list[Any], want_rows: int) -> None:
    where = f"the reader's {what} of case {case}"
    assert [g[0] for g in got] == [w[0] for w in want], f"{where}: columns {[g[0] for g in got]}, expected {[w[0] for w in want]}; {REGENERATE}"
    assert rows == want_rows, f"{where}: {rows} rows, expected {want_rows}; {REGENERATE}"
    for g, w in zip(got, want):
        for k, part in ((4, "null count"), (1, "validity"), (2, "values"), (3, "offsets")):
            assert g[k] == w[k], f"{where} changed in column {w[0]!r} ({part}); {REGENERATE}"


def test_the_files_are_the_ones_the_manifest_lists() -> None:
    for c in MANIFEST["cases"]:
        for path, f in c["files"].items():
            b = _blob(path)
            assert len(b) == f["bytes"] and hashlib.sha256(b).hexdigest() == f["sha256"], \
                f"{path} is not the file the manifest lists; regenerate with tools/make_reference.py"
    for r in MANIFEST["refused"]:
        assert hashlib.sha256(_blob(r["file"])).hexdigest() == r["sha256"], r["file"]


@pytest.mark.parametrize("name", sorted(CASES))
def test_the_writer_gives_the_reference_bytes(name: str) -> None:
    c = CASES[name]
    got = _write(c)
    want = _blob(f"{name}/file.aura")
    assert got == want, f"the writer's bytes for case {name} changed ({_first_difference(got, want)}): {REGENERATE}"


@pytest.mark.parametrize("name", sorted(CASES))
def test_the_reader_gives_the_expected_table(name: str) -> None:
    c = CASES[name]
    data = _blob(f"{name}/file.aura")
    types = {col["name"]: col["type"] for col in c["input"]["columns"]}
    got, rows = _read_columns(data, types)
    want_tab = c["input"] if c["expected"] == "input" else c["expected"]
    _compare_tables(name, "table", got, rows, _canon_columns(want_tab), want_tab["rows"])
    if c["expected"] == "input":  # the rule of most cases: a read gives the input back bit for bit
        _compare_tables(name, "table", _canon_columns(c["input"]), c["input"]["rows"], got, rows)
    for r in c.get("reads", []):
        kw = {"start": r["start"], "end": r["end"]} if "start" in r else {"rows": r["rows"]}
        got, rows = _read_columns(data, types, **kw)
        _compare_tables(name, f"{r['name']} read", got, rows, _canon_columns(r["table"]), r["table"]["rows"])


@pytest.mark.parametrize("name", sorted(n for n, c in CASES.items() if "book" in c))
def test_the_book_outputs_are_the_expected_ones(name: str) -> None:
    c = CASES[name]
    bk = c["book"]
    data = _blob(f"{name}/file.aura")
    blob = _blob(bk["blob"])
    rep = aura.read(data, replay=True)
    msg = f"the replay arrays of case {name} changed; {REGENERATE}"
    assert list(rep["value_columns"]) == bk["value_columns"], msg
    assert np.asarray(rep["group_rows"]).tobytes() == blob[bk["group_rows"][0]:sum(bk["group_rows"])], msg
    assert len(rep["blocks"]) == len(bk["replay_blocks"]), msg
    for got, want in zip(rep["blocks"], bk["replay_blocks"]):
        assert (int(got["row0"]), int(got["group0"]), int(got["bid_levels"]), len(got["price"])) == \
            (want["row0"], want["group0"], want["bid_levels"], want["levels"]), msg
        arrays = {**{k: got[k] for k in ("index", "size", "price", "start", "clear_group", "clear_index")},
                  **{f"value:{k}": v for k, v in got["values"].items()},
                  **{f"value_start:{k}": v for k, v in got["value_start"].items()}}
        assert sorted(arrays) == sorted(a["name"] for a in want["arrays"]), msg
        for a in want["arrays"]:
            g = np.ascontiguousarray(arrays[a["name"]])
            assert np.dtype(a["dtype"]) == g.dtype and g.tobytes() == blob[a["at"][0]:sum(a["at"])], \
                f"{msg} (block at row {want['row0']}, {a['name']})"
    tops = rio.read_arrays(bk["best_after_each_message"], blob)
    core = aura.read(data, depth=1, as_float=False)
    for k, v in tops.items():
        assert np.array_equal(np.asarray(core[k]).reshape(-1), v), \
            f"the best bid and ask of case {name} changed ({k}); {REGENERATE}"
    final = rio.read_arrays(bk["book_after_last_message"], blob)
    deep = aura.read(data, depth=64, as_float=False)
    for side, s in (("bid", 0), ("ask", 1)):
        want = [(int(p), int(q)) for p, q, sd in zip(final["price"], final["qty"], final["side"]) if sd == s]
        got = [(int(p), int(q)) for p, q in zip(deep[f"{side}_px"][-1], deep[f"{side}_qty"][-1]) if q]
        assert got == want, f"the book after the last message of case {name} changed ({side}); {REGENERATE}"


def test_the_notes_area_is_the_one_written() -> None:
    for c in MANIFEST["cases"]:
        if "notes" not in c:
            continue
        data = _blob(f"{c['name']}/file.aura")
        notes = _blob(f"{c['name']}/{c['notes']}")
        assert len(notes) == 512 and data[16:528] == notes
        info = aura.info(data)
        assert info["notes"].encode("utf-8") == notes and info["notes_ok"]
        assert info["description"] == c["python_options"]["description"]


@pytest.mark.parametrize("entry", MANIFEST["refused"], ids=lambda r: r["file"])
def test_the_refused_files_are_refused(entry: dict[str, Any]) -> None:
    data = _blob(entry["file"])
    f = capi.File(data, verify=1)
    try:
        if entry["stage"] == "open":
            rc = f.rc
        else:
            assert f.rc == 0, f"{entry['file']} should open and fail at the read, open gave {f.rc}"
            rc, _ = f.read({0: (np.int64, int(capi.L.aura_file_parent_rows(f.f)), False)})
    finally:
        f.close()
    assert rc == ERRORS[entry["error"]], f"{entry['file']}: the core returned {rc}, expected {entry['error']}"
    with pytest.raises(aura.AuraError):
        aura.read(data)
