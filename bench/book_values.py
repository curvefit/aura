"""Build a book with several values per level from an update book, for bench/book_step.c (docs/replay.md, "Several
values per level"): the book's own messages, prices and quantities, plus generated value columns, written with
every value column stored per level (the explicit schema of the C API; `aura.write_book` lets the planner choose
each further column's coding, and the replay arrays carry only the ones it stores per level).

    python bench/book_values.py BOOK.aura OUT.aura --values 3 [--wide-value]

The generated columns (a pure function of the row number and the row's quantity, so the same input gives the same
file):
  orders     value 1: 0 where the quantity is 0, else 1 + (hash of the row) mod 24: changes with every row
  quantity2  value 2: the quantity's stored integer times (hash mod 5) / 4, rounded down: 0 at times while the
             level rests, at most the quantity
  value3 ..  hash mod 1000
--wide-value makes the last value a 64-bit one (hash below 2^40), so its array is int64 where the others are 32.
The message columns other than the time and the snapshot flag are left out: the replay does not read them.
"""
from __future__ import annotations

import argparse
import sys
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "python"))
sys.path.insert(0, str(ROOT / "python" / "tests"))

import aura  # noqa: E402
from aura import _core as C  # noqa: E402

import capi  # noqa: E402  (the explicit-schema write through the C API)


def _hash(n: int, salt: int) -> np.ndarray:
    x = (np.arange(n, dtype=np.uint64) + np.uint64(salt)) * np.uint64(0x9E3779B97F4A7C15)
    x ^= x >> np.uint64(29)
    x *= np.uint64(0xBF58476D1CE4E5B9)
    return x >> np.uint64(24)


def build(src: Path, out: Path, values: int, wide_value: bool) -> dict:
    info = aura.info(src)
    roles = {c.get("role"): c for c in info["stored_columns"]}
    tcol, pcol, qcol, clear = roles["time"], roles["price"], roles["quantity"], roles.get("clear")
    t = aura.read(src, nested=True)
    n = len(t[pcol["name"]])
    par = {"ts": np.asarray(t[tcol["name"]]).astype(np.int64)}
    if clear is not None:
        par["is_snapshot"] = np.asarray(t[clear["name"]]).astype(np.bool_)
    qty = np.asarray(t[qcol["name"]], np.float64)
    qd = int(qcol["decimals"] or 0)
    ticks = np.rint(qty * 10.0 ** qd).astype(np.int64)
    child = {"price": np.asarray(t[pcol["name"]], np.float64), "qty": qty}
    names = ["orders", "quantity2"] + [f"value{j}" for j in range(3, 8)]
    for j in range(1, values):
        h = _hash(n, j)
        if j == 1:
            v = np.where(ticks > 0, 1 + (h % np.uint64(24)).astype(np.int64), 0)
        elif j == 2:
            v = ticks * (h % np.uint64(5)).astype(np.int64) // 4
        else:
            v = (h % np.uint64(1000)).astype(np.int64)
        if wide_value and j == values - 1:
            v = (h % np.uint64(1 << 40)).astype(np.int64)
        child[names[j - 1]] = v

    def configure(S, idx):
        for nm in names[:values - 1]:
            c = S.columns[idx[nm]]
            c.pred_op, c.ref_a, c.ctx_mode = C.AURA_OP_STATE, idx["price"], C.AURA_CTX_DEPTH8

    data = capi.nested_write(par, [("bids", -1, np.asarray(t["_bids_count"], np.int64)),
                                   ("asks", 1, np.asarray(t["_asks_count"], np.int64))], child,
                             block_size=int(info["block_size"]), book=(int(pcol["decimals"] or 0), qd),
                             configure=configure)
    out.write_bytes(data)
    rep = aura.read(out, replay=True)
    assert len(rep["value_columns"]) == values and sum(len(b["index"]) for b in rep["blocks"]) == n
    return {"rows": n, "file_bytes": len(data), "source_bytes": info["file_bytes"], "values": rep["value_columns"]}


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("book", type=Path)
    ap.add_argument("out", type=Path)
    ap.add_argument("--values", type=int, default=3, help="values per level, 1 .. 8 (default 3)")
    ap.add_argument("--wide-value", action="store_true", help="the last value is a 64-bit one")
    a = ap.parse_args()
    if not 1 <= a.values <= 8:
        ap.error("--values is 1 .. 8")
    print(build(a.book, a.out, a.values, a.wide_value))
    return 0


if __name__ == "__main__":
    sys.exit(main())
