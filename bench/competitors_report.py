"""Markdown tables from competitors-iteration-replay.json (and floors-<cpu>.json).

    python bench/competitors_report.py bench/results/competitors-iteration-replay.json [floors.json] > report.md
"""

from __future__ import annotations

import json
import sys

ITER = [("aura_read", "Aura read"), ("aura_scan", "Aura scan"), ("parquet_default", "PQ default"),
        ("parquet_tuned", "PQ tuned"), ("tparquet", "tparquet"), ("dbn_rust_decoder", "DBN dbn crate"),
        ("dbn_rust_raw", "DBN raw walk"), ("dbn_zst_rust_decoder", "DBN.zst dbn crate"),
        ("dbn_numpy", "DBN NumPy"), ("dbn_zst_numpy", "DBN.zst NumPy")]
FMT = [("aura", "Aura"), ("parquet_default", "PQ default"), ("parquet_tuned", "PQ tuned"), ("tparquet", "tparquet"),
       ("dbn", "DBN"), ("dbn_zst", "DBN.zst")]


def m(v: float | None, d: int = 1) -> str:
    return "-" if v is None else f"{v:,.{d}f}"


def cell(r: dict | None, what: str) -> str:
    if not r:
        return "-"
    if "error" in r:
        return "err"
    flag = "*" if r.get("spread", 0) > 0.10 else ""
    if what == "rate":
        return m(r["per_s"] / 1e6) + flag
    if what == "cyc":
        c = r.get("cycles_per_unit")
        return m(c, 1) + flag if c else "-"
    return "-"


def decode_rate(r: dict | None) -> str:
    if not r or "error" in r or "stages" not in r or "decode_s" not in r["stages"]:
        return "-"
    return m(r["_rows"] / r["stages"]["decode_s"] / 1e6)


def main() -> None:
    d = json.load(open(sys.argv[1]))
    out = []
    env = d["environment"]
    out.append(f"Machine: {env['cpu']}, kernel {env['kernel']}, {env['mem_total']}; python {env['python']}, pyarrow {env['pyarrow']}, "
               f"databento-dbn {env['databento_dbn']}, tparquet {env['tparquet']}. Aura: {d.get('aura_label', '?')}. "
               f"Harness commit {env['git_commit'][:8]}.\n")
    out.append("### Record iteration, one pinned core, data in RAM\n")
    out.append("Millions of records per second, decode plus a pass that folds two fields (`*` = spread of the 7 rounds above 10%). "
               "Parquet, tparquet, Aura: records are the file's rows; DBN: DBN records (for snapshot books several per row).\n")
    out.append("| id | " + " | ".join(n for _, n in ITER) + " |")
    out.append("|---|" + "---:|" * len(ITER))
    for fid, f in d["files"].items():
        it = f.get("iteration", {}).get("results")
        if not it:
            continue
        out.append(f"| {fid} | " + " | ".join(cell(it.get(k), "rate") for k, _ in ITER) + " |")
    out.append("\nCycles per record (user space, same runs):\n")
    out.append("| id | " + " | ".join(n for _, n in ITER) + " |")
    out.append("|---|" + "---:|" * len(ITER))
    for fid, f in d["files"].items():
        it = f.get("iteration", {}).get("results")
        if it:
            out.append(f"| {fid} | " + " | ".join(cell(it.get(k), "cyc") for k, _ in ITER) + " |")
    out.append("\nDecode alone (millions of rows per second, Parquet, tparquet, Aura read; DBN NumPy = file to record array):\n")
    cols = [("aura_read", "Aura read"), ("parquet_default", "PQ default"), ("parquet_tuned", "PQ tuned"), ("tparquet", "tparquet"),
            ("dbn_numpy", "DBN NumPy"), ("dbn_zst_numpy", "DBN.zst NumPy")]
    out.append("| id | " + " | ".join(n for _, n in cols) + " |")
    out.append("|---|" + "---:|" * len(cols))
    for fid, f in d["files"].items():
        it = f.get("iteration", {}).get("results")
        if not it:
            continue
        row = []
        for k, _ in cols:
            r = it.get(k)
            if r and "stages" in r and "decode_s" in r["stages"]:
                n = f["rows"] if not k.startswith("dbn") else f["dbn_records"]
                row.append(m(n / r["stages"]["decode_s"] / 1e6))
            else:
                row.append("-")
        out.append(f"| {fid} | " + " | ".join(row) + " |")
    out.append("\n### End-to-end book replay\n")
    out.append("File to book state after every message. Messages per second; cycles per level update on one core "
               "(user space, all threads of the process). `best` = best bid and ask (price, size); `top` = top 25 levels "
               "per side (20 for t11). `*` = spread above 10%.\n")
    for fid, f in d["files"].items():
        rp = f.get("replay")
        if not rp:
            continue
        v = f.get("verify", {})
        out.append(f"**{fid}** ({f['rows']:,} rows; verified against the naive book on {v.get('messages_checked', '?')} messages)\n")
        out.append("| format | best 1c M msg/s | best 1c cyc/update | best 4c M msg/s | top 1c M msg/s | top 1c cyc/update | top 4c M msg/s | stages top 1c (decode / prep / replay ms) |")
        out.append("|---|---:|---:|---:|---:|---:|---:|---|")
        for k, n in FMT:
            def g(label, name, field):
                r = rp.get(label, {}).get(name, {}).get(k)
                if not r or "error" in r:
                    return "-"
                val = r.get(field)
                return m(val / 1e6 if field == "messages_per_s" else val, 2 if field == "messages_per_s" else 1) + ("*" if r["spread"] > 0.1 else "") if val else "-"
            st = rp.get("1t", {}).get("top", {}).get(k, {}).get("stages")
            sts = " / ".join(m(st.get(x, 0) * 1e3, 0) for x in ("decode_s", "prep_s", "replay_s")) if st else "-"
            out.append(f"| {n} | {g('1t', 'best', 'messages_per_s')} | {g('1t', 'best', 'cycles_per_level_update')} | {g('4t', 'best', 'messages_per_s')} | "
                       f"{g('1t', 'top', 'messages_per_s')} | {g('1t', 'top', 'cycles_per_level_update')} | {g('4t', 'top', 'messages_per_s')} | {sts} |")
        out.append("")
    rows = [(fid, f["dbn_fast"]) for fid, f in d["files"].items() if "dbn_fast" in f]
    if rows:
        out.append("### DBN replay of the best bid and ask: plain and optimised loop, from RAM and end to end\n")
        out.append("One pinned core. `RAM` = records already in memory (replay only). `zstd end to end` = what a user of the shipped "
                   "compressed file pays: read the file, decompress, replay. Plain = the shared replay of `replay.c`; optimised = "
                   "`replay_mbo_fast` (no side branch, one rare branch for a record that beats or empties the best, 8-record AVX2 check "
                   "against the best at the start of the batch, one multiply for the price slot). Both write best price and size per "
                   "message. A message holds several DBN records, so cycles per record is the figure to set against a per-record loop.\n")
        out.append("| id | records / message | RAM plain cyc/msg | RAM plain cyc/rec | RAM fast cyc/msg | RAM fast cyc/rec | RAM fast M msg/s | zstd e2e plain cyc/msg | zstd e2e fast cyc/msg | zstd e2e fast M msg/s |")
        out.append("|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|")
        for fid, x in rows:
            def c(k, f, dd=1):
                r = x.get(k, {})
                return "-" if "median" not in r else m(r[f] / (1e6 if f == "messages_per_s" else 1), dd) + ("*" if r["spread"] > 0.1 else "")
            out.append(f"| {fid} | {x['records'] / x['messages']:.1f} | {c('dbn_ram_plain', 'cycles_per_message')} | {c('dbn_ram_plain', 'cycles_per_record')} | "
                       f"{c('dbn_ram_fast', 'cycles_per_message')} | {c('dbn_ram_fast', 'cycles_per_record')} | {c('dbn_ram_fast', 'messages_per_s', 2)} | "
                       f"{c('dbn_zst_end_to_end_plain', 'cycles_per_message')} | {c('dbn_zst_end_to_end_fast', 'cycles_per_message')} | {c('dbn_zst_end_to_end_fast', 'messages_per_s', 2)} |")
        out.append("")
    if len(sys.argv) > 2:
        fl = json.load(open(sys.argv[2]))
        out.append("### Hard floors of one core\n")
        out.append(f"{fl['cpu']}, core {fl['core']}; user-space cycles, median of {fl['rounds']} rounds.\n")
        out.append("| test | cycles per op | ops per cycle | spread % |")
        out.append("|---|---:|---:|---:|")
        for t in fl["tests"]:
            out.append(f"| {t['name']} | {t['cycles_per_op']:.3f} | {m(t.get('ops_per_cycle'), 3)} | {t['spread_pct']:.1f} |")
    print("\n".join(out))


if __name__ == "__main__":
    main()
