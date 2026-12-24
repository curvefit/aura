"""The README.md of tests/reference/: its layout, the case list and the coverage table, written from the manifest by
tools/make_reference.py. The coverage table lists every numbered item of docs/SPEC.md that a reader must implement
against the cases whose files contain it, as tools/aura_walk.py found it in the bytes (or, for read paths, the cases
whose manifest entry holds that read)."""
from __future__ import annotations

import json
from pathlib import Path
from typing import Any

TYPES = ["null", "bool", "int8", "int16", "int32", "int64", "uint8", "uint16", "uint32", "uint64", "float16",
         "float32", "float64", "decimal", "timestamp", "date32", "date64", "time32", "time64", "duration", "string",
         "binary", "fixed_binary", "uuid"]
PREDS = ["raw", "step", "grid", "signed_step", "flip", "diff", "diff_prev", "clamp_hi", "clamp_lo", "product",
         "ladder", "state", "key_step", "key_state", "delta_diff", "float_expr", "follow"]
CTXS = ["none", "zero2", "dt6", "dt_flip4", "sign3", "depth8", "price_path5"]

# (spec section, item, walker feature or "read:<kind>" / "book:replay")
REQUIRED: list[tuple[str, str, str]] = []
REQUIRED += [("1.1", f"kind {k}", f"kind {k}") for k in ("int64", "float64", "bool", "bytes16", "str")]
REQUIRED += [("1.1", "float64 at a decimal scale", "float64 decimal scale"),
             ("1.1", "float64 raw bits (scale 255)", "float64 raw bits (scale 255)"),
             ("1.1", "int64 at a decimal scale", "int64 decimal scale")]
REQUIRED += [("1.3", f"time column order {o}", f"time order {o}") for o in ("INT64", "F64", "F32", "UINT64", "F16")]
REQUIRED += [("1.5, 3.3", f"logical type {t}", f"type {t}") for t in TYPES]
REQUIRED += [("3.3", f"timestamp unit {u}", f"timestamp unit {k}") for k, u in enumerate(("s", "ms", "us", "ns"))]
REQUIRED += [("3.3", "timestamp zone", "timestamp zone")]
REQUIRED += [("3.3", f"time32 unit {u}", f"time32 unit {k}") for k, u in ((0, "s"), (1, "ms"))]
REQUIRED += [("3.3", f"time64 unit {u}", f"time64 unit {k}") for k, u in ((2, "us"), (3, "ns"))]
REQUIRED += [("3.3", f"duration unit {u}", f"duration unit {k}") for k, u in enumerate(("s", "ms", "us", "ns"))]
REQUIRED += [("3.3", f"decimal of {w} bytes", f"decimal width {w}") for w in (4, 8, 16, 32)]
REQUIRED += [("3.3", f"hold {h}", f"hold {h}") for h in ("large", "view", "dict")]
REQUIRED += [("1.6", f"text form {f}", f"text form {f}") for f in ("integer", "template", "uuid")]
REQUIRED += [("1.6", f"UUID spelling {s}", f"text form uuid spelling {k}")
             for k, s in enumerate(("lower", "upper", "hex_lower", "hex_upper"))]
REQUIRED += [("3.1", "prefix flag 0x01 (child axis)", "prefix flag child axis"),
             ("3.1", "prefix flag 0x02 (metadata)", "prefix flag metadata"),
             ("3.1.1", "notes area", "notes area"),
             ("3.1.1", "notes line time", "notes line time"),
             ("3.1.1", "notes line book", "notes line book"),
             ("3.1.2", "plan text", "plan text"),
             ("3.1.2", "plan text empty (L = 0, small profile)", "plan text empty (L = 0)")]
REQUIRED += [("3.2", f"profile {p}", f"profile {p}") for p in ("fast", "default", "small")]
REQUIRED += [("3.2", "metadata entries", "metadata entries"),
             ("3.2, 7.9", "book_flags no snapshot", "book_flags no snapshot"),
             ("3.2, 7.9", "book_flags no time", "book_flags no time"),
             ("3.7", "several blocks", "blocks several")]
REQUIRED += [("4.4", "null lane", "null lane"), ("4.4", "nulls in-band (special code 1)", "nulls in-band (special code)")]
REQUIRED += [("4.5", f"omit flags byte {v}", f"omit_flags {v}") for v in (0, 1, 2)]
REQUIRED += [("4.6", "exception section (m = 0)", "exception section"),
             ("4.6", "exceptions of a FLOAT64 column", "exceptions float64"),
             ("4.6", "exceptions of an INT64 column (high words)", "exceptions int64"),
             ("4.6", "exceptions of a text form (dictionary ids)", "exceptions text"),
             ("4.7", "places of a decimal column", "places of a decimal column"),
             ("4.7", "places that differ between blocks", "places that differ between blocks"),
             ("4.7", "exceptions of a places column", "exceptions places")]
REQUIRED += [("4.3, 5.1", f"FOLLOW block form {f}", f"follow block form {f}") for f in range(4)]
REQUIRED += [("4.3, 5.1", "reference shift 0", "reference shift 0"),
             ("4.3, 5.1", "reference shift not 0", "reference shift not 0")]
REQUIRED += [("4.3, 5.1", f"FLOAT_EXPR expression {e}", f"float_expr expression {e}") for e in range(12)]
REQUIRED += [("5.1", f"pred_op {k} {p.upper()}", f"pred {p}") for k, p in enumerate(PREDS)]
REQUIRED += [("5.2", f"ctx_mode {k} {c.upper()}", f"ctx {c}") for k, c in enumerate(CTXS)]
REQUIRED += [("5.2, 6.6", f"{c.upper()} classes in a coded lane", f"context classes in a lane: {c}") for c in CTXS[1:]]
REQUIRED += [("5.3", f"column flag {f}", f"flag {f}") for f in ("unsigned", "nullable", "omit_when_zero", "shift_m1",
                                                               "snap_clear", "exceptions", "f32", "key_stats")]
REQUIRED += [("3.7", "block key stats (set)", "key stats (set)"),
             ("3.7", "block key stats (range)", "key stats (range)"),
             ("3.7", "block key stats (nulls)", "key stats (nulls)"),
             ("3.7", "block key stats (all null)", "key stats (all null)")]
REQUIRED += [("6.1", f"lane mode {m}", f"lane {m}") for m in ("L_EMPTY", "L_CONST", "L_SPARSE", "L_RAW64", "L_CDE",
                                                             "L_RLE", "L_SPLIT")]
REQUIRED += [("6.2", "L_SPARSE with contexts (nc > 1)", "L_SPARSE with contexts"),
             ("6.5", "L_BYTES16 raw", "L_BYTES16 mode raw"), ("6.5", "L_BYTES16 masked", "L_BYTES16 mode masked"),
             ("6.9", "L_SPLIT B = 23", "L_SPLIT B=23"), ("6.9", "L_SPLIT B = 52", "L_SPLIT B=52"),
             ("6.10", "L_RAW64 with special codes", "L_RAW64 with special codes")]
REQUIRED += [("6.3", f"CDE flag {f}", f) for f in ("CF_UNSIGNED", "CF_SENTINEL", "CF_DECIMAL", "CF_SUB2", "CF_COPY")]
REQUIRED += [("6.3", "CDE common divisor g > 1", "CDE common divisor > 1"),
             ("6.3", "CDE escape with a decimal exponent", "CDE escape with decimal exponent")]
REQUIRED += [("6.4", f"coder {c}", c) for c in ("CODER_SHUF32", "CODER_IL32", "CODER_STATIC", "single symbol")]
REQUIRED += [("6.4", f"CODER_SHUF32 cold stream {c}", f"CODER_SHUF32 cold coder {c}")
             for c in ("CODER_IL32", "CODER_STATIC", "single symbol")]
REQUIRED += [("6.6", "CODER_IL32 with contexts", "CODER_IL32 with contexts"),
             ("6.6", "CODER_IL32 over more than 256 symbols", "il32 more than 256 symbols")]
REQUIRED += [("7.1", "book type 1 (key_mode)", "key_mode 1"), ("7.1", "two groups", "groups 2"),
             ("7.4", "starting book not empty", "book starting book not empty"),
             ("7.4", "level_width 16", "book level_width 16"), ("7.4", "level_width 32", "book level_width 32"),
             ("7.5", "level_mode 2", "book level_mode 2"), ("7.5", "level_mode 3", "book level_mode 3"),
             ("7.6", "several STATE columns", "book several STATE columns")]
REQUIRED += [("3.3, 7.9", f"role {r}", f"role {r}") for r in ("price", "quantity", "snapshot flag", "message column",
                                                            "level field", "clear flag", "time")]
REQUIRED += [("3.3, 7.9", "role bit hidden (0x80)", "role hidden"), ("3.3, 7.9", "role bit found (0x40)", "role found"),
             ("7.9", "derived column: side", "derived side"), ("7.9", "derived column: level value", "derived level value"),
             ("7.9", "derived side or level found (0x40)", "derived role found")]
REQUIRED += [("7.9", f"level value missing {m}", f"derived level value missing {m}") for m in ("null", "nan", "none")]
REQUIRED += [("8.2", "dictionary record", "dictionary record"), ("8.2", "empty dictionary record", "dictionary empty record"),
             ("8.3", "dictionary byte_mode 0", "dictionary byte_mode 0"),
             ("8.3", "dictionary byte_mode 1", "dictionary byte_mode 1"),
             ("8.3", "dictionary of several chunks", "dictionary several chunks"),
             ("1.6, 3.6", "dictionary of text-form exceptions", "dictionary of text-form exceptions")]
REQUIRED += [("11.3", "replay arrays of a book", "read:book"), ("11.6", "time-window read", "read:window"),
             ("11.5", "read by row numbers", "read:rows"), ("3.10, 10", "refused files", "read:refused")]

NOT_COVERED_WHY = {
    "CODER_SHUF32 cold coder single symbol":
        "the reference writer never makes it: it uses CODER_SHUF32 only when S_tot > 16, with H = 15 (one context) or "
        "H = 3 (2..4 contexts), so S_tot - H is never 1 (6.4). A reader must still accept it.",
    "book level_width 32":
        "needs more than 65,536 distinct prices in one block's level table, so more than 65,536 level rows "
        "(several MB of input); over the size limit of this folder.",
}


def coverage(manifest: dict[str, Any]) -> list[tuple[str, str, list[str]]]:
    rows = []
    for sec, item, feat in REQUIRED:
        if feat.startswith("read:"):
            kind = feat[5:]
            if kind == "book":
                cases = [c["name"] for c in manifest["cases"] if "book" in c]
            elif kind == "refused":
                cases = [r["file"] for r in manifest["refused"]]
            else:
                cases = [c["name"] for c in manifest["cases"] if any(r["name"] == kind for r in c.get("reads", []))]
        else:
            cases = [c["name"] for c in manifest["cases"] if feat in c["features"]]
        rows.append((sec, item, cases))
    return rows


def _hex(b: bytes) -> str:
    return " ".join(f"{x:02x}" for x in b)


def write_readme(out: Path, manifest: dict[str, Any]) -> None:
    cov = coverage(manifest)
    covered = sum(1 for _, _, c in cov if c)
    lines: list[str] = []
    a = lines.append
    a("# Reference files")
    a("")
    a("Small `.aura` files, the inputs they were written from and what a read of them gives, one case per format "
      "feature. A new implementation of the format (a reader, a writer, or both) must reproduce them exactly; "
      "`python/tests/test_reference.py` and `tests/reference.rs` hold this implementation to them. Everything here "
      "is synthetic, made by `tools/make_reference.py` from fixed seeds; this file is written by it too.")
    a("")
    a(f"Format version {manifest['format_version']}: {len(manifest['cases'])} cases, {len(manifest['refused'])} "
      f"files that must be refused, {covered} of {len(cov)} format items covered (table below).")
    a("")
    a("## Folder")
    a("")
    a("| Path | What it is |")
    a("| :--- | :--- |")
    a("| `manifest.json` | Every case: what it covers, the write call and its options, the tables and their buffers, "
      "the SHA-256 of every file, the format features its file holds. |")
    a("| `index.txt` | The same facts as lines of words, for a reader without a JSON parser (the Rust test). |")
    a("| `<case>/input.bin` | The input table's buffers (layout below). |")
    a("| `<case>/file.aura` | The file the writer makes from the input with the case's call. |")
    a("| `<case>/expected.bin` | Buffers of expected read results that are not the input itself (time windows, row "
      "lists). |")
    a("| `<case>/book.bin` | Order books: the replay arrays, the best bid and ask after every message, the book after "
      "the last message. |")
    a("| `<case>/plan.txt` | The saved plan the case is written with (docs/SPEC.md 5.5). |")
    a("| `<case>/notes.bin` | The 512 bytes of the notes area as written (3.1.1). |")
    a("| `refused/*.aura` | Files a reader must refuse, with the error class in the manifest. |")
    a("")
    a("## Tables: JSON and raw buffers")
    a("")
    a("A table in the manifest is `{\"rows\", \"blob\", \"columns\"}`; `blob` is a file of this folder and every buffer "
      "is `[offset, length]` in bytes into it. All numbers are little-endian. Per column:")
    a("")
    a("| Field | Meaning |")
    a("| :--- | :--- |")
    a("| `name` | the column name |")
    a("| `type` | `{\"type\": t, ...}`: `t` is a logical type of docs/SPEC.md 1.5 in lower case (`int8`, `float32`, "
      "`timestamp`, `fixed_binary`, ...), with `unit` (`s`, `ms`, `us`, `ns`) and `tz` for timestamps, `unit` for "
      "`time32`, `time64` and `duration`, `width` (bytes), `precision` and `scale` for `decimal`, `fixed_width` for "
      "`fixed_binary`, and `hold` (`large`, `view`, `dict` with `index_type` and `ordered`; absent: plain) |")
    a("| `null_count` | rows that are null |")
    a("| `validity` | absent (`null`) when no row is null, else a bitmap of `ceil(rows / 8)` bytes, row `r` in bit "
      "`r % 8` of byte `r / 8`, 1 = valid, unused bits 0 |")
    a("| `values` | fixed-width types: `rows * width` bytes in the type's own width (`bool`: a bitmap like "
      "`validity`, 1 = true; `float16`/`float32`/`float64`: the IEEE bits; `decimal`: `width` bytes of two's "
      "complement; `fixed_binary`, `uuid`: the bytes); text (`string`, `binary`): the bytes of all rows back to back; "
      "`null`: no buffer |")
    a("| `offsets` | text only: `rows + 1` offsets of `offset_width` bytes (8 for `hold: large`, else 4) into "
      "`values` |")
    a("")
    a("Canonical form: a null row has zero bytes in `values` (an empty string for text), so the buffers say nothing "
      "a reader is free to choose. A column held as a dictionary or a view is given as its plain values; the hold "
      "only goes into the file's column description. A read is reduced to this form before it is compared.")
    a("")
    ex = _example(out, manifest)
    if ex:
        a("Example: " + ex)
        a("")
    a("## A case")
    a("")
    a("`manifest.json` holds `cases` and `refused`. A case has `name`, `covers` (docs/SPEC.md sections), `why`, "
      "`call` (`write` or `write_book`), `python_options` (the keyword arguments of `aura.write_bytes` / "
      "`aura.write_book`; `plan` names `plan.txt`), `core_options` (the same call as the core's `AuraWriteOptions`: "
      "`flags`, `block_rows`, `profile`, `description`, `meta`, `relations` with `kind`, `code`, `column`, `ref_a`, "
      "`ref_b` and side `values`, `plan`), `rows`, `columns`, `blocks`, `input` (a table), `expected` (`\"input\"`: a "
      "full read gives the input table exactly, bit for bit; it does for every case, since the core's read gives every "
      "logical type back as written and in the caller's column order), `reads` (further reads: `window` with inclusive "
      "`start` and `end` in the time column's own values, `rows` with row numbers; each with its expected `table`), "
      "`book` (order books), `files` (bytes and SHA-256 of every file of the case) and `features` (what "
      "`tools/aura_walk.py` found in the file, with counts).")
    a("")
    a("Checks for an implementation: (a) writing `input` with the case's call gives `file.aura` byte for byte; (b) "
      "reading `file.aura` (every column, the caller's order, no window) gives `expected`, and each of `reads` gives "
      "its table; (c) each file of `refused` is refused with its `error` at its `stage` (`open`, or `read` with "
      "checksum verification).")
    a("")
    a("Order books (`book`): `best_after_each_message` holds `bid_px`, `bid_qty`, `ask_px`, `ask_qty` (int64, prices "
      "in ticks of the price column, quantities in ticks of the quantity column; an empty side is price `INT64_MIN` and "
      "quantity 0) after every message; `book_after_last_message` holds `side` (0 bid, 1 ask), `price` and `qty` of every "
      "resting level, each side best first; `replay_blocks` holds per block the replay arrays of docs/replay.md "
      "(`index`, `size`, `price`, `start`, `clear_group`, `clear_index`, and `value:<column>`, `value_start:<column>` "
      "for a book with several values per level) with their NumPy dtype, and `group_rows` the rows of every message. "
      "All three were checked against `python/tests/book_naive.py` (the slow, obviously correct book) when the files "
      "were made: the best prices after every message from the replay arrays applied as docs/replay.md says, the "
      "core's depth-1 view, and the book after the last message from its depth-64 view.")
    a("")
    a("## Cases")
    a("")
    a("| Case | Rows | Blocks | Bytes | What it reaches |")
    a("| :--- | ---: | ---: | ---: | :--- |")
    for c in manifest["cases"]:
        size = sum(f["bytes"] for f in c["files"].values())
        why = c["why"] + (f" *Large:* {c['large_because']}." if c.get("large_because") else "")
        a(f"| `{c['name']}` | {c['rows']} | {c['blocks']} | {size} | {why} |")
    for r in manifest["refused"]:
        a(f"| `{r['file']}` | | | {r['bytes']} | refused with `{r['error']}` at {r['stage']}: {r['why']} |")
    a("")
    a("## Coverage")
    a("")
    a(f"{covered} of {len(cov)} items covered. \"Contains\" is what `tools/aura_walk.py` found in each file's bytes "
      "(it walks a file by docs/SPEC.md alone, to the coder byte of every lane, and checks that every section is "
      "consumed exactly), or for the last rows the reads the manifest holds.")
    a("")
    a("| Section | Item | Cases |")
    a("| :--- | :--- | :--- |")
    for sec, item, cases in cov:
        shown = ", ".join(f"`{x}`" for x in cases[:4]) + (f" and {len(cases) - 4} more" if len(cases) > 4 else "")
        a(f"| {sec} | {item} | {shown if cases else '**not covered**'} |")
    a("")
    a("### Not covered")
    a("")
    missing = [(sec, item, feat) for (sec, item, feat), (_, _, cases) in zip(REQUIRED, cov) if not cases]
    if not missing:
        a("Nothing.")
    for sec, item, feat in missing:
        a(f"- {item} ({sec}): {NOT_COVERED_WHY.get(feat, 'no case reaches it yet.')}")
    a("")
    a("## Regenerating")
    a("")
    a("The files change when the format changes (bump `AURA_VERSION` and update `docs/SPEC.md` first) or when the "
      "writer makes other choices for the same input (a planner or coder change: no version bump). Then run "
      "`python3 tools/make_reference.py tests/reference` from the repository root and commit the folder. The output "
      "does not depend on the machine, the instruction set (`AURA_ISA`) or the number of threads.")
    (out / "README.md").write_text("\n".join(lines) + "\n")


def _example(out: Path, manifest: dict[str, Any]) -> str:
    for c in manifest["cases"]:
        for col in c["input"]["columns"]:
            if col["type"]["type"] == "int32" and col["validity"] is not None:
                blob = (out / c["input"]["blob"]).read_bytes()
                v0, vl = col["values"]
                b0, bl = col["validity"]
                return (f"column `{col['name']}` of case `{c['name']}` is `{json.dumps(col)}`: {c['input']['rows']} "
                        f"rows; its values start `{_hex(blob[v0:v0 + 12])}` (int32 "
                        f"{', '.join(str(int.from_bytes(blob[v0 + 4 * k:v0 + 4 * k + 4], 'little', signed=True)) for k in range(3))}, ...), "
                        f"its validity bitmap is `{_hex(blob[b0:b0 + bl])}` (rows "
                        f"{', '.join(str(r) for r in range(c['input']['rows']) if not blob[b0 + r // 8] >> (r % 8) & 1)} "
                        f"are null, their values 0).")
    return ""
