"""Seed files for the hostile-file fuzzer (tests/fuzz/fuzz_hostile.c): small valid files that together use every
part of the format the reader has code for. The fuzzer mutates them.

    python tests/fuzz/make_seeds.py OUT_DIR

Everything is generated here from fixed random seeds with the Python package and the generators of the test
suite (python/tests): no file is copied from anywhere, and no market data of any provider is involved. The same
checkout writes the same bytes every time. Every seed is under 200 KB so that a mutation has a fair chance of
landing on something that matters.
"""
from __future__ import annotations

import sys
from pathlib import Path

import numpy as np
import pyarrow as pa

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "python"))
sys.path.insert(0, str(ROOT / "python" / "tests"))

import aura  # noqa: E402
import book_gen  # noqa: E402
import book_values  # noqa: E402
import isa_cases as K  # noqa: E402
from test_book_grouped import write_plain  # noqa: E402
from test_typed import relations_table  # noqa: E402

MAX_BYTES = 200_000

# book_values.make_case seeds: books with several values per level (2, 3 with 64-bit ones, 5 and 8 values, one
# with a level column the arrays cannot carry; snapshot clears; blocks of 16 rows up), every value column stored
# per level so the replay arrays carry all of them
VALUE_SEEDS = (9, 15, 22, 28, 43, 44)

# book_gen.make_case seeds, chosen for what they are (the script prints it): update feeds with few and with many
# snapshot messages, with message columns, 64-bit sizes, tiny blocks, and top-N snapshot tables
BOOK_SEEDS = (1, 2, 3, 4, 5, 6, 7, 9, 11, 12, 16, 21)


def _every_type(n: int, seed: int) -> pa.Table:
    """One column of every logical type the writer takes, each with nulls"""
    from decimal import Decimal

    rng = np.random.default_rng(seed)
    mask = rng.random(n) < 0.1
    i = rng.integers(-100, 100, n)
    cols: dict[str, pa.Array] = {"ts": pa.array(1_700_000_000_000_000 + np.cumsum(rng.integers(0, 5000, n)),
                                                pa.timestamp("us", tz="UTC"))}
    for name, t in (("int8", pa.int8()), ("int16", pa.int16()), ("int32", pa.int32()), ("int64", pa.int64()),
                    ("uint8", pa.uint8()), ("uint16", pa.uint16()), ("uint32", pa.uint32()), ("uint64", pa.uint64())):
        v = np.abs(i) if name[0] == "u" else i
        cols[name] = pa.array(v.astype(name), t, mask=np.roll(mask, len(cols)))
    cols["u64_big"] = pa.array((rng.integers(0, 1 << 62, n).astype(np.uint64) * 4 + 3), pa.uint64())
    cols["f16"] = pa.array((i * 0.25).astype(np.float16), pa.float16(), mask=np.roll(mask, 1))
    cols["f32"] = pa.array(rng.standard_normal(n).astype(np.float32), pa.float32(), mask=np.roll(mask, 2))
    cols["f64"] = pa.array(np.round(100 + i * 0.01, 2), pa.float64(), mask=np.roll(mask, 3))
    cols["f64_raw"] = pa.array(rng.standard_normal(n), pa.float64())
    cols["flag"] = pa.array(rng.random(n) < 0.3, pa.bool_(), mask=np.roll(mask, 4))
    cols["dec"] = pa.array([None if m else Decimal(int(x)) / 100 for x, m in zip(i.tolist(), mask.tolist())],
                           pa.decimal128(20, 2))
    cols["dec_small"] = pa.array([Decimal(int(x)) / 10 for x in i.tolist()], pa.decimal128(9, 1))
    cols["date32"] = pa.array((19_000 + i).astype(np.int32), pa.date32(), mask=np.roll(mask, 5))
    cols["date64"] = pa.array((19_000 + i).astype(np.int64) * 86_400_000, pa.date64())
    cols["time32"] = pa.array((np.abs(i) * 100).astype(np.int32), pa.time32("ms"))
    cols["time64"] = pa.array(np.abs(i).astype(np.int64) * 1_000_003, pa.time64("ns"), mask=np.roll(mask, 6))
    cols["dur"] = pa.array(i.astype(np.int64) * 1000, pa.duration("ns"))
    cols["ts_naive"] = pa.array(1_700_000_000 + np.cumsum(rng.integers(0, 3, n)), pa.timestamp("s"))
    words = ["", "a", "bb", "ES", "NQ", "a much longer string value", "été"]
    picked = [words[k] for k in rng.integers(0, len(words), n)]
    cols["s"] = pa.array(picked, pa.string(), mask=np.roll(mask, 7))
    cols["s_large"] = pa.array(picked, pa.large_string())
    cols["s_dict"] = pa.array(picked, pa.string()).dictionary_encode()
    cols["bin"] = pa.array([w.encode() + bytes([k % 251]) for k, w in enumerate(picked)], pa.binary(),
                           mask=np.roll(mask, 8))
    cols["fixed5"] = pa.array([bytes([k % 7, 1, 2, 3, k % 3]) for k in range(n)], pa.binary(5))
    cols["fixed16"] = pa.array([bytes(range(16)) if k % 5 else rng.bytes(16) for k in range(n)], pa.binary(16),
                               mask=np.roll(mask, 9))
    cols["nothing"] = pa.nulls(n)
    return pa.table(cols)


def _snapshot_book(n: int, seed: int) -> bytes:
    """An update book in which a run of snapshot rows replaces the book every 40 messages (clears in the replay
    arrays), a per-message sequence number and a per-level order count"""
    rng = np.random.default_rng(seed)
    ts, side, px, qty, seq, orders, snap = [], [], [], [], [], [], []
    mid, t = 5000, 1_700_000_000_000
    for m in range(n):
        t += int(rng.integers(1, 50))
        mid += int(rng.integers(-2, 3))
        is_snap = m % 40 == 0
        k = 12 if is_snap else int(rng.integers(1, 5))
        sides = np.sort(rng.integers(0, 2, k))  # bids before asks
        for sd in sides.tolist():
            off = int(rng.integers(1, 9))
            ts.append(t)
            side.append("ask" if sd else "bid")
            px.append((mid + off if sd else mid - off) * 0.5)
            qty.append(0.0 if (not is_snap and rng.random() < 0.3) else int(rng.integers(1, 500)) * 0.25)
            seq.append(m)
            orders.append(int(rng.integers(0, 9)))
            snap.append(is_snap)
    t_ = pa.table({"ts": ts, "side": side, "price": px, "qty": qty, "seq": seq, "orders": orders, "is_snapshot": snap})
    return aura.write_book(None, t_, ts="ts", side="side", price="price", qty="qty", snapshot="is_snapshot",
                           message_columns=["seq"], block_size=64)


def _child_rows(n: int, seed: int, groups: int) -> bytes:
    """Parent rows with child rows that are no order book: a price, a side that follows its moves (FOLLOW), nulls,
    text, a flag and floats, with whole blocks of 64 parent rows that have no child rows"""
    rng = np.random.default_rng(seed)
    busy = np.arange(n) // 64 % 3 != 1
    counts = [np.where(busy, rng.integers(0, 6, n), 0) for _ in range(groups)]
    c = int(sum(counts).sum())
    price = 10_000 + np.cumsum(rng.choice([-1, 0, 0, 1], c))
    side, last = [], "sell"
    for m in np.diff(price, prepend=10_000).tolist():
        last = "buy" if m > 0 else "sell" if m < 0 else last
        side.append(last)
    msgs = pa.table({"ts": np.cumsum(rng.integers(0, 9, n)), "seq": np.arange(n)})
    rows = pa.table({"price": price, "side": side, "size": pa.array(rng.integers(-3, 90, c), mask=rng.random(c) < 0.1),
                     "maker": rng.random(c) < 0.4, "fee": np.round(rng.random(c), 3)})
    return write_plain(msgs, rows, counts, [n], block_size=64)


def _book_case(seed: int) -> tuple[bytes, str]:
    """A book of the test suite's generator: an update feed (roles stated in case.kw) or a wide snapshot table
    stored as a book (the opt-in)"""
    case = book_gen.make_case(seed)
    if case.kind == "flat":
        data = aura.write_book(None, case.table, **case.kw)
    else:
        data = aura.write_bytes(case.table, fold=True, **case.kw)
    d_ = case.desc
    what = f"{case.kind} depth={d_.get('depth')} snap={d_.get('snap')} block={d_.get('block')} qty={d_.get('qty')}"
    return data, what


def seeds() -> dict[str, tuple[bytes, str]]:
    out: dict[str, tuple[bytes, str]] = {}

    def add(name: str, data: bytes, what: str) -> None:
        out[name] = (data, what)

    # plain tables
    add("ints", aura.write_bytes(K._ints(1500, 1)), "integer walks, alphabets of 2 to 1000 values, runs")
    add("ints_small_profile", aura.write_bytes(K._ints(1200, 2), profile="small"), "the same, profile small")
    add("ints_fast_profile", aura.write_bytes(K._ints(1200, 3), profile="fast"), "the same, profile fast")
    add("ints_blocks", aura.write_bytes(K._ints(2000, 4), block_size=128), "16 blocks of 128 rows")
    for m in (1, 2, 33):
        add(f"ints_n{m}", aura.write_bytes(K._ints(m, 5 + m)), f"{m} row(s)")
    add("empty", aura.write_bytes({"ts": np.zeros(0, np.int64), "x": np.zeros(0, np.float64),
                                   "s": np.array([], dtype=object)}), "no rows")
    add("one_column", aura.write_bytes({"x": np.arange(40, dtype=np.int64)}, ts=False), "one column, no time column")
    add("floats", aura.write_bytes(K._floats(3000, 6)), "decimal floats, exceptions, NaN, raw floats, f32, f16")
    add("floats_blocks", aura.write_bytes(K._floats(2500, 7), block_size=256, profile="small"), "the same in 10 blocks")
    add("nullable", aura.write_bytes(K._nullable(4000, 8)), "nulls in int, uint8, float, bool and text columns")
    add("nullable_blocks", aura.write_bytes(K._nullable(3000, 9), block_size=512), "the same in 6 blocks")
    add("ids", aura.write_bytes(K._ids(3000, 10)), "16-byte ids, masked and random")
    add("bools", aura.write_bytes(K._bools(6000, 11)), "bool columns: coin, rare, runs, flips")
    add("texts", aura.write_bytes(K._texts(1500, 12), block_size=512), "text stored as numbers: integer, UUID, clock text, exceptions")
    add("every_type", aura.write_bytes(_every_type(1200, 13)), "one column of every logical type, with nulls")
    add("every_type_blocks", aura.write_bytes(_every_type(900, 14), block_size=100, metadata={"note": "seed", "raw": b"\x00\x01\xff"}),
        "the same in 9 blocks, with user metadata")
    add("trades", aura.write_bytes(K._trades(5000, 15)), "trades: timestamp, id, price, quantity, flag, symbol")
    add("quotes", aura.write_bytes(K._quotes(4000, 16), block_size=1024), "quotes: two prices, two quantities")
    add("relations", aura.write_bytes(relations_table(3000)), "columns the planner relates: FOLLOW, DIFF_PREV, a product")
    add("many_columns", aura.write_bytes(K._many_columns(1200, 17)), "48 columns: walks, sums, products, ratios, flags")
    add("contexts", K._contexts(3000, 18), "explicit context modes, alphabets under 2 to 8 contexts")
    add("scales", K._scales(600, 19), "decimal columns at every scale 0..18")
    add("decimal_places", aura.write_bytes(K._places(3000, 38), block_size=512), "decimals at the places of each block")
    for name in K.LANES:
        add(f"lane_{name}", K.lane_case(name, 4000)[0], "one RAW column: dictionary items, escapes, copies")
    add("runs_plain", K.run_case(False, 20_000)[0], "run-length lanes")
    add("runs_nulls", K.run_case(True, 20_000)[0], "run-length lanes with null runs")
    for kind in ("all_bits", "copies", "nulls"):
        add(f"bitlen_{kind}", K.bitlen_case(kind, 3000)[0], "escapes of every bit length")

    # the notes area and stated plans: a description, a file written with a saved plan made from other rows, with
    # stated relations (a predictor per kind of reference), and with nothing discovered
    quotes = K._quotes(3000, 31)
    plan = aura.plan(aura.write_bytes(K._quotes(500, 32)))
    add("notes_description", aura.write_bytes(quotes, description="quotes for the fuzzer: a description line, ünïcode"),
        "a description in the notes area")
    add("saved_plan", aura.write_bytes(quotes, plan=plan, description="written with a saved plan"),
        "written with the plan of another file")
    rel = relations_table(2000)
    add("stated_relations", aura.write_bytes(rel, relations={"open": ("diff_prev", "close"), "side": ("follow", "close"),
                                                           "notional": ("float_expr", "vol", "close"), "vol": "plain"},
                                             block_size=512),
        "stated relations: DIFF_PREV, FOLLOW, FLOAT_EXPR, a plain column")
    add("no_discovery", aura.write_bytes(K._trades(2000, 33), discover=False), "nothing discovered: plain columns")
    add("attachments", aura.write_bytes(K._trades(500, 34), attachments={
        "empty": (b"", "raw"),
        "note.txt": (b"hello attachment world", "raw"),
        "source.revert": (b'{"kind":"csv","sep":","}\n' * 80, "rans"),
    }), "optional named attachments (empty, raw, rANS)")

    # Format 1.2 key statistics (version 13): exact sets, ranges past 32 values, nulls, all-null and integer extremes
    rng = np.random.default_rng(35)
    nk = 3000
    syms = [f"S{k:03d}" for k in range(300)]
    kt = pa.table({
        "ts": np.arange(nk, dtype=np.int64) * 10,
        "sym": pa.array([syms[k] if k % 17 else None for k in rng.integers(0, 300, nk).tolist()], pa.string()),
        "few": pa.array([["a", "b", "c"][k] for k in (np.arange(nk) // 400 % 3).tolist()]),
        "i8": pa.array(rng.integers(-128, 128, nk).astype(np.int8)),
        "u64": pa.array(np.where(rng.random(nk) < 0.5, np.uint64(2**64 - 1), rng.integers(0, 40, nk).astype(np.uint64))),
        "d": pa.array((19_000 + np.arange(nk) // 100).astype(np.int32), pa.date32()),
        "allnull": pa.array([None] * nk, pa.int64()),
        "bin": pa.array([bytes([k % 50]) for k in range(nk)], pa.binary()),
        "x": rng.standard_normal(nk),
    })
    add("key_stats", aura.write_bytes(kt, block_size=128, key=["sym", "few", "i8", "u64", "d", "allnull", "bin"]),
        "key statistics on 7 columns: text, binary, int8, uint64 extremes, date32, all null; 24 blocks")
    kb = dict(K._book(2000, 36))
    kb["venue"] = [f"V{k // 300}" for k in range(len(kb["ts"]))]
    add("key_stats_book", aura.write_book(None, kb, ts="ts", side="side", price="price", qty="qty", snapshot=False,
        message_columns=["venue"], key="venue", block_size=64), "an update book with key statistics on a message column")

    # parent rows with child rows that are no book
    for g in (1, 2):
        add(f"child_rows_{g}", _child_rows(900, 40 + g, g), f"child rows in {g} group(s), no book, blocks without any")

    # order books
    add("book_updates", aura.write_book(None, K._book(6000, 20), ts="ts", side="side", price="price", qty="qty",
                                        snapshot=False), "an update book, roles stated, text sides, decimal prices")
    add("book_found_roles", aura.write_book(None, K._book(2000, 24), block_size=256),
        "an update book whose roles the core finds, 8 or more blocks")
    add("book_snapshots", _snapshot_book(600, 21), "an update book with snapshot messages, clears, a message column")
    add("book_wide", aura.write_bytes(K._wide(1500, 22), block_size=256, fold=True),
        "a wide snapshot table of 5 levels per side, stored as a book (the opt-in)")
    add("wide_plain", aura.write_bytes(K._wide(800, 23)), "the same kind of table stored as plain columns (the default)")
    for s in BOOK_SEEDS:
        data, what = _book_case(s)
        add(f"book_gen_{s:02d}", data, f"book_gen.make_case({s}): {what}")
    for s in VALUE_SEEDS:
        case = book_values.make_case(s)
        data, names = book_values.case_bytes(case)
        add(f"book_values_{s:02d}", data, f"book_values.make_case({s}): {len(names)} values per level "
            f"({', '.join(case['kinds'])}), block={case['block']}")
    return out


def main(argv: list[str]) -> int:
    if len(argv) != 2:
        print(__doc__)
        return 2
    out_dir = Path(argv[1])
    out_dir.mkdir(parents=True, exist_ok=True)
    made = seeds()
    total = 0
    for name, (data, what) in sorted(made.items()):
        info = aura.info(data)  # every seed is a file the reader accepts
        if len(data) > MAX_BYTES:
            print(f"SKIPPED {name}: {len(data)} bytes is over {MAX_BYTES}")
            continue
        (out_dir / f"{name}.aura").write_bytes(data)
        total += len(data)
        print(f"{name:28s} {len(data):7d} bytes  {info['rows']:6d} rows  {len(info['columns']):3d} columns  {what}")
    print(f"{len(made)} seeds, {total} bytes, in {out_dir}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
