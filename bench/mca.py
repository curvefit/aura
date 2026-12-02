"""llvm-mca reports for the hot loops of the core and of a caller's replay loop.

    python bench/mca.py --scratch DIR [--cpu znver3] [--out bench/results/mca] [--cc gcc]

The loops (docs/replay.md, "Where the cycles go in a replay", and the lane decoder):

    batched step      rarr_rows_avx2_out_avx2_pass, rarr_rows_avx2_noout_avx2_pass   the 8-row AVX2 step of
                                            aura_replay_book_rows (with and without per-row outputs), csrc/core/book_replay.c
    batched apply     rarr_rows_avx2_pass   the AVX2 pass's dispatch: the one-row loops of the other widths
    batched, scalar   rarr_rows             the one-row-at-a-time pass (AURA_ISA=scalar, 32-bit indexes, 64-bit sizes)
    inline step       loop_step_16_32       a caller's loop around the inline aura_step (bench/book_step.c, 16-bit
                                            indexes, 32-bit sizes), compiled as a caller compiles it (-O2 -march=native)
    lane decoder      dec_lane_base_avx2_pass  the AVX2 lane decoder, csrc/core/lane_decode.c (mostly its header parsing)
    rANS, table       dec_rans_lut_avx2     the 32-way rANS symbol decode with a table and contexts, csrc/core/rans.c
    rANS, shuffle     dec_rans_shuf32_avx2  the 32-way rANS symbol decode for small alphabets (VPSHUFB), csrc/core/rans.c
    resolve           cde_resolve_avx2      symbols to values a group of 16 at a time, csrc/core/lane_decode.c
    backtest calls    rtop_pack32_avx2_pass, rtop_groups_avx2_pass, rtop_merge4_avx2_pass, aura_replay_book_messages,
                      aura_replay_book_at
                                            (csrc/core/reader.c; the per-message gather and the two ways the at-times
                                            call places its asks are inlined into the public calls, so the public
                                            symbol is cut out); `--only LABEL ...` runs some targets

How: the C is compiled to assembly (the core as the Python package builds it: -O3 -std=c11, no instruction-set
flags: the AVX2 passes carry their own target attribute), the function's assembly is cut out, every innermost
loop (a label that a later jump goes back to, with no other loop inside) is extracted without its labels and
given to `llvm-mca -mcpu=<cpu> --iterations=200`. One report per loop is written next to a summary table
(instructions, micro-ops, block reciprocal throughput in cycles per iteration, the bottleneck resource and the
per-resource pressure). llvm-mca takes the loop body as straight-line code: branches are not predicted and memory
is assumed to hit the L1 cache, so the number is the core's throughput bound for the loop, not a measurement.

What the numbers mean and what they do not: a loop whose measured cycles (bench/book_step.c) are above this bound
is limited by something the model leaves out (cache misses, mispredicted branches, the rare slow path); a loop at
the bound is limited by the instructions themselves. Loops with fewer than MIN_INSNS instructions are the compiler's
set-up and clean-up code and are skipped.

Status of this script: run on this machine with LLVM 23 `llvm-mca` (the reports are in bench/results/mca/); the
loop picker is a text heuristic over the compiler's assembly, so another compiler version can pick other loops;
the summary lists every loop it ran with its line range, so the choice can be checked by eye.
"""

from __future__ import annotations

import argparse
import json
import pathlib
import re
import shutil
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent
MIN_INSNS = 6

TARGETS = [
    # (label, symbol, source, compile flags)
    # The 8-row AVX2 step of aura_replay_book_rows is rarr_rows_avx2 in book_replay.c, compiled into two noinline
    # functions of the AVX2 pass (with and without the per-row outputs); rarr_rows_avx2_pass itself holds only the
    # one-row loops of the other widths, which it calls when a block cannot take the 8-row step.
    ("batched_step_avx2_out", "rarr_rows_avx2_out_avx2_pass", "core", ["-O3", "-std=c11"]),
    ("batched_step_avx2_noout", "rarr_rows_avx2_noout_avx2_pass", "core", ["-O3", "-std=c11"]),
    ("batched_apply_avx2", "rarr_rows_avx2_pass", "core", ["-O3", "-std=c11"]),
    ("batched_apply_scalar", "rarr_rows", "core", ["-O3", "-std=c11"]),
    ("inline_step_16_32", "loop_step_16_32", "step", ["-O2", "-march=native"]),
    ("lane_decoder_avx2", "dec_lane_base_avx2_pass", "core", ["-O3", "-std=c11"]),
    # The per-item kernels the lane decoder calls (rans.c, lane_decode.c): dec_lane_base's own innermost loops are
    # mostly its header parsing, so the symbol decode and the resolve are named here directly.
    ("rans_table_avx2", "dec_rans_lut_avx2", "core", ["-O3", "-std=c11"]),
    ("rans_shuffle_avx2", "dec_rans_shuf32_avx2", "core", ["-O3", "-std=c11"]),
    ("resolve_avx2", "cde_resolve_avx2", "core", ["-O3", "-std=c11"]),
    # the calls for backtest logic (docs/replay.md): the pack of the changed rows (with the message of each row
    # from the marks), the per-message fill behind the message of each row on the other paths, the merge of asks
    # and messages in 4 lanes, the per-message call (its gather rbook_gather is inlined) and the at-times call (its
    # merge rbook_merge and per-ask search rbook_rank are inlined)
    ("top_pack_avx2", "rtop_pack32_avx2_pass", "core", ["-O3", "-std=c11"]),
    ("top_groups_avx2", "rtop_groups_avx2_pass", "core", ["-O3", "-std=c11"]),
    ("at_lanes_avx2", "rtop_merge4_avx2_pass", "core", ["-O3", "-std=c11"]),
    ("per_message", "aura_replay_book_messages", "core", ["-O3", "-std=c11"]),
    ("at_times", "aura_replay_book_at", "core", ["-O3", "-std=c11"]),
]


def function_lines(asm: list[str], sym: str) -> list[str]:
    """The assembly of `sym`, or of the compiler's clone of it (`sym.constprop.0`, `sym.isra.0`, `sym.part.0`)."""
    head = re.compile(re.escape(sym) + r"(\.(constprop|isra|part)\.\d+)*:")
    start = next((i for i, x in enumerate(asm) if head.match(x)), None)
    if start is None:
        return []
    out = []
    for x in asm[start + 1:]:
        if x.startswith(".size") or re.match(r"^\s*\.size\s", x):
            break
        out.append(x)
    return out


def innermost_loops(fn: list[str]) -> list[tuple[int, int]]:
    """(first line, last line) of every innermost loop: a label followed later by a jump back to it."""
    label_at = {m.group(1): i for i, x in enumerate(fn) if (m := re.match(r"^(\.?[A-Za-z0-9_$.]+):", x))}
    loops = []
    for i, x in enumerate(fn):
        m = re.match(r"^\s*j\w+\s+(\.?[A-Za-z0-9_$.]+)\s*$", x)
        if m and m.group(1) in label_at and label_at[m.group(1)] <= i:
            loops.append((label_at[m.group(1)], i))
    inner = [lp for lp in loops if not any(o != lp and lp[0] <= o[0] and o[1] <= lp[1] for o in loops)]
    return sorted(set(inner))


def body(fn: list[str], lo: int, hi: int) -> list[str]:
    keep = []
    for x in fn[lo:hi + 1]:
        s = x.strip()
        if not s or s.startswith(".") or re.match(r"^\.?[A-Za-z0-9_$.]+:", s) or s.startswith("#"):
            continue
        keep.append("\t" + s)
    return keep


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--scratch", required=True)
    ap.add_argument("--cpu", default="znver3", help="llvm-mca -mcpu (this machine: Ryzen 7 5800X is Zen 3)")
    ap.add_argument("--out", default=str(HERE / "results" / "mca"))
    ap.add_argument("--cc", default="gcc")
    ap.add_argument("--only", nargs="*")  # labels of TARGETS to run (default: all)
    a = ap.parse_args()
    mca = shutil.which("llvm-mca")
    if not mca:
        sys.exit("llvm-mca is not installed (package llvm); nothing was run")
    scratch, out = pathlib.Path(a.scratch), pathlib.Path(a.out)
    scratch.mkdir(parents=True, exist_ok=True)
    out.mkdir(parents=True, exist_ok=True)
    sources = {"core": (ROOT / "csrc" / "aura.c", []), "step": (HERE / "book_step.c", [f"-I{ROOT / 'csrc'}"])}
    commit = subprocess.run(["git", "rev-parse", "--short", "HEAD"], cwd=ROOT, capture_output=True, text=True).stdout.strip()
    ver = subprocess.run([mca, "--version"], capture_output=True, text=True).stdout.splitlines()[1].strip()
    summary = []
    cache: dict = {}
    for label, sym, src, flags in TARGETS:
        if a.only and label not in a.only:
            continue
        key = (src, tuple(flags))
        if key not in cache:
            path, extra = sources[src]
            s = scratch / f"{src}_{'_'.join(f.strip('-') for f in flags)}.s"
            cmd = [a.cc, *flags, *extra, "-S", str(path), "-o", str(s)]
            print(" ".join(cmd), flush=True)
            subprocess.run(cmd, check=True)
            cache[key] = s.read_text().splitlines()
        fn = function_lines(cache[key], sym)
        if not fn:
            summary.append({"target": label, "symbol": sym, "error": "symbol not found in the assembly"})
            print(f"{label}: symbol {sym} not found", flush=True)
            continue
        for n, (lo, hi) in enumerate(innermost_loops(fn)):
            insns = body(fn, lo, hi)
            if len(insns) < MIN_INSNS:
                continue
            asm = scratch / f"{label}_{n}.s"
            asm.write_text("\n".join(insns) + "\n")
            p = subprocess.run([mca, f"-mcpu={a.cpu}", "--iterations=200", "--all-views=false", "--summary-view", "--resource-pressure",
                                "--bottleneck-analysis", str(asm)], capture_output=True, text=True)
            rep = out / f"{label}_loop{n}.txt"
            rep.write_text(f"# {label}: symbol {sym}, loop {n} (lines {lo}-{hi} of the function), {len(insns)} instructions\n"
                           f"# {ver}, -mcpu={a.cpu}, commit {commit}, compiled with: {a.cc} {' '.join(flags)}\n"
                           f"# llvm-mca model: straight-line loop body, L1 hits, branches not predicted\n\n" + p.stdout + p.stderr)
            m = {k: re.search(pat, p.stdout) for k, pat in (("iterations", r"Iterations:\s+(\d+)"), ("instructions", r"Instructions:\s+(\d+)"),
                                                           ("cycles", r"Total Cycles:\s+(\d+)"), ("uops_per_cycle", r"uOps Per Cycle:\s+([\d.]+)"),
                                                           ("ipc", r"IPC:\s+([\d.]+)"), ("rthroughput", r"Block RThroughput:\s+([\d.]+)"))}
            row = {"target": label, "symbol": sym, "loop": n, "lines": [lo, hi], "body_instructions": len(insns),
                   "report": str(rep.relative_to(ROOT)) if rep.is_relative_to(ROOT) else str(rep),
                   **{k: (float(v.group(1)) if v else None) for k, v in m.items()}}
            if row["cycles"] and row["iterations"]:
                row["cycles_per_iteration"] = row["cycles"] / row["iterations"]
            summary.append(row)
            print(f"{label} loop {n}: {len(insns)} insns, {row.get('cycles_per_iteration')} cycles/iteration, rthroughput {row['rthroughput']}", flush=True)
    (out / "summary.json").write_text(json.dumps({"llvm_mca": ver, "cpu": a.cpu, "commit": commit, "command": "python bench/mca.py " + " ".join(sys.argv[1:]),
                                                  "loops": summary}, indent=1))
    print("wrote", out / "summary.json")


if __name__ == "__main__":
    main()
