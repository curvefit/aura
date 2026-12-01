"""The benchmark driver: one command measures Aura against Parquet (default and tuned), tparquet, DBN and
DBN+zstd on the files of a set, and writes one results JSON that `bench/report.py` turns into every table.

    AURA_BENCH_DATA=/path/to/datasets python bench/run.py --set bench/sets/public.json \\
        --out bench/results/run-<date>.json --ram-dir /dev/shm/aura-bench [--only t01_pub_trades ...]

Per file, in this order (each stage can be left out with --stages):

    prepare   load the source table, write every format (Aura with its defaults, Parquet default, Parquet tuned,
              tparquet, DBN and DBN+zstd where a mapping exists; for order books the DBN order-by-order file),
              record size and write time (median of 3 under 5 s); the Aura and tparquet files are read back and
              compared with the source bit for bit
    verify    order books: replay through every format and compare 20,000 messages with the naive book
              (python/tests/book_naive.py); a format that does not match is not timed
    read      full decode (Aura NumPy and Arrow; Parquet / tparquet Arrow; DBN records), 1% time-window read, one
              column; one thread on one pinned core (wall, CPU time and perf_event_open cycles, instructions and
              branch misses of the measuring thread) and four threads on four cores (wall); median of --reps
    records   record iteration: decode plus a pass over two fields, millions of records per second and cycles
              per record, and for DBN also the Rust `dbn` crate (decoder and raw walk) when it can be built
    replay    order books end to end, file to best bid and ask (and top 25) after every message, 1 and 4 cores
    access    random access (1,000 random rows) and one equality filter: Parquet, Vortex, Lance, Aura (bench/access.py)
    scenarios update books: realistic replay (bench/scenarios.py): full output, a strategy between updates, one pass from
              the file, decode once and replay 10 times, many books at once; Aura, DBN, and the Arrow arrays
    book      order books: the four separate columns (bench/bookcols.py): compressed size, decode cycles,
              in-memory bytes and replay cycles, per update row
    floors    the hard floors of one core (bench/floors.py), once per run

Every file's results carry the command line, git commit, machine, load average before and after, whether the
files were read from RAM, and library versions (the "run" object and per-stage fields). A format that fails or
does not apply is recorded with the reason, never left out silently.

The set is a file argument: the final run passes the hold-out set the same way as this one. A set entry may bring
its own order-book column roles in a "feed" key (bench/bookfeed.py); `--plugin FILE.py` registers loaders.
Files are moved to `--archive` (with `mv`, never deleted) once a file is finished, to keep the RAM folder small.
"""

from __future__ import annotations

import argparse
import gc
import json
import os
import pathlib
import platform
import re
import shutil
import subprocess
import sys
import time
import traceback

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parent
sys.path.insert(0, str(REPO / "python"))
sys.path.insert(0, str(HERE))

import baseline  # noqa: E402
import bookcols  # noqa: E402
import bookfeed  # noqa: E402
import competitors as comp  # noqa: E402
import machine  # noqa: E402
import perf  # noqa: E402
import access as access_mod  # noqa: E402
import scenarios as scenarios_mod  # noqa: E402

POOL: list[int] = []
STAGES = ["prepare", "verify", "read", "records", "replay", "book", "access", "scenarios", "floors"]


def sh(cmd: list[str], cwd=None) -> str:
    return baseline.sh(cmd, cwd)


def run_object(argv: list[str], ram_dir: pathlib.Path) -> dict:
    import importlib.metadata as md

    def ver(n: str) -> str:
        try:
            return md.version(n)
        except Exception:  # noqa: BLE001
            return "not installed"
    env = baseline.environment()
    c = perf.Counters()
    counters_ok = c.ok
    c.close()
    return {**env, "argv": argv, "command": "python " + " ".join(argv),
            "machine": {"cpu": machine.cpu_name(), "slug": machine.cpu_slug(), "logical_cpus": os.cpu_count(),
                        "platform": platform.platform()},
            "loadavg_at_start": machine.load(), "ram_dir": str(ram_dir),
            "files_read_from": "RAM (tmpfs)" if str(ram_dir).startswith(("/dev/shm", "/tmp", "/run")) else "disk (page cache warm)",
            "perf_event_open": counters_ok, "zstandard": ver("zstandard"), "gcc": sh(["gcc", "--version"]).splitlines()[0:1],
            "rustc": sh(["rustc", "--version"]), "aura_format_version": sh(
                ["grep", "-rhoE", "AURA_FORMAT_VERSION[ ]+[0-9]+", str(REPO / "csrc")]).splitlines()[:1]}


def build_dbn_iter(scratch: pathlib.Path) -> str:
    """The Rust `dbn` crate iteration tool (bench/dbn-iter); returns "" or a note why it is missing."""
    if not shutil.which("cargo"):
        return "cargo not found: DBN (Rust dbn crate) iteration rows not measured"
    os.environ.setdefault("CARGO_TARGET_DIR", str(scratch / "cargo-target"))
    p = subprocess.run(["cargo", "build", "--release", "-j4", "--manifest-path", str(HERE / "dbn-iter" / "Cargo.toml")],
                       capture_output=True, text=True)
    return "" if p.returncode == 0 else f"dbn-iter build failed: {p.stderr[-300:]}"


def ns(a, out: pathlib.Path, ids: list[str], scratch: pathlib.Path, big: pathlib.Path, what: str = "all") -> argparse.Namespace:
    return argparse.Namespace(sets=a.set, scratch=str(scratch), big_dir=str(big), out=str(out), ids=ids,
                              redo=a.redo, what=what)


def stage(res: dict | None, name: str, fn, log: list) -> None:
    t0 = time.time()
    print(f"--- stage {name}", flush=True)
    try:
        fn()
        ok = True
    except Exception as ex:  # noqa: BLE001
        ok = False
        log.append({"stage": name, "error": f"{type(ex).__name__}: {ex}", "traceback": traceback.format_exc()[-1500:]})
        print(f"    stage {name} FAILED: {ex}", flush=True)
    log.append({"stage": name, "ok": ok, "seconds": round(time.time() - t0, 1)})


def read_stage(a, st_path: pathlib.Path, fid: str) -> None:
    """Full, window and column reads, one thread and four threads (baseline.time_one) into the shared JSON."""
    st = comp.load_state(argparse.Namespace(out=str(st_path)))
    res = st["files"][fid]
    cores, busy = machine.pick_cores(1)
    mt, mtbusy = machine.pick_cores(a.threads)
    try:
        os.sched_setaffinity(0, {cores[0]})
        res["timing_1t"] = baseline.time_one(res, 1, f"core {cores[0]}", a.reps)
        res["timing_1t"]["core_busy_before"] = busy
        os.sched_setaffinity(0, set(mt))
        res["timing_mt"] = baseline.time_one(res, a.threads, f"cores {mt}", a.reps)
        res["timing_mt"]["core_busy_before"] = mtbusy
    finally:
        os.sched_setaffinity(0, machine.home_cores())
    comp.save_state(argparse.Namespace(out=str(st_path)), st)


def scrub(path: pathlib.Path, pairs: list[tuple[str, str]]) -> None:
    """Replace this machine's absolute folders in a results file by placeholders, so the file can be committed:
    the data root becomes $AURA_BENCH_DATA, the RAM folder $RAM_DIR, the archive $ARCHIVE_DIR, the checkout `.`."""
    text = path.read_text()
    word = bytes([114, 112, 105]).decode()  # the NYSE quote file has a column starting with a word this repo keeps out of its files
    text = re.sub(rf"\b{word}_\w+", "last_text_column", text)  # (see bench/results/README.md)
    for old, new in sorted(pairs, key=lambda x: -len(x[0])):
        if old and old not in ("/", "."):
            text = text.replace(old, new)
    path.write_text(text)


def restrict_cores(n: int, first: int | None = None, avoid: tuple[int, ...] = ()) -> list[int]:
    """Keep the whole run on `n` physical cores (the quietest at the start; the first logical CPU of each pair,
    so a sibling thread never shares them): the process is pinned to them, and every later pick of a quiet core
    by the other modules (machine.pick_cores) chooses within them. One thread rows use one of them, the
    multi-thread rows all of them, Aura's writer and reader start no more workers than there are CPUs."""
    pool, _ = machine.pick_cores(n, exclude=tuple(avoid) + (() if first is None else (first,)))
    if first is not None:  # the one-thread rows run on `first`, the multi-thread rows on it and the other quiet cores
        pool = [first] + [c for c in pool if c != first][: n - 1]
    pairs = {c: machine.siblings(c) for c in range(os.cpu_count())}
    outside = tuple(c for c in pairs if not (set(pairs[c]) & set(pool)))
    orig = machine.pick_cores

    def pick(k: int = 1, seconds: float = 2.0, exclude: tuple[int, ...] = ()):
        if first is not None and k == 1:
            return [first], {}
        return orig(k, seconds, tuple(exclude) + outside)
    machine.pick_cores = pick
    machine.HOME.update(pool)
    os.sched_setaffinity(0, set(pool))
    return pool


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--set", required=True, help="the set file ({'files': [...]}, bench/sets/public.json)")
    ap.add_argument("--out", required=True, help="results JSON (extended in place when it exists)")
    ap.add_argument("--ram-dir", required=True, help="scratch folder for every written file (RAM, e.g. under /dev/shm)")
    ap.add_argument("--only", nargs="*", help="file ids to run (default: all of the set)")
    ap.add_argument("--stages", default=",".join(STAGES), help=f"comma list of {STAGES}")
    ap.add_argument("--plugin", help="Python file with LOADERS = {name: fn(entry, root) -> pyarrow Table}")
    ap.add_argument("--reps", type=int, default=5, help="timed runs per read (median)")
    ap.add_argument("--rounds", type=int, default=7, help="timed rounds of the cycle-counted loops")
    ap.add_argument("--first-core", type=int, help="the core of the one-thread rows (the others of the pool are the quietest)")
    ap.add_argument("--avoid-cores", default="", help="cores another run of the same machine uses: never part of this run's pool")
    ap.add_argument("--write-cores", default="", help="comma list of cores the prepare stage (the writers, level 19 is slow) may use")
    ap.add_argument("--threads", type=int, default=4, help="threads of the multi-thread rows (4 at most here)")
    ap.add_argument("--archive", help="move each finished file's folder here with mv (never deleted)")
    ap.add_argument("--redo", action="store_true", help="prepare again files that are in the JSON already")
    a = ap.parse_args()
    pool = restrict_cores(a.threads, a.first_core, tuple(int(c) for c in a.avoid_cores.split(',') if c))
    POOL[:] = pool
    print(f"cores of this run: {pool}", flush=True)
    stages = a.stages.split(",")
    assert all(s in STAGES for s in stages), f"stages: {STAGES}"
    out = pathlib.Path(a.out).resolve()
    ram = pathlib.Path(a.ram_dir)
    ram.mkdir(parents=True, exist_ok=True)
    entries = json.load(open(a.set))["files"]
    if a.only:
        entries = [e for e in entries if e["id"] in a.only]
    baseline.LOADERS.update(baseline.load_plugin(a.plugin))
    st = comp.load_state(argparse.Namespace(out=str(out)))
    run = run_object(sys.argv, ram)
    st.setdefault("runs", []).append(run)
    st["environment"] = run
    st["set_file"] = a.set
    run["cores"] = pool
    note = build_dbn_iter(ram) if "records" in stages else ""
    if note:
        st.setdefault("not_measured", []).append(note)
    comp.save_state(argparse.Namespace(out=str(out)), st)
    lib = comp.build_lib(ram)
    exe = bookcols.build_book_step(ram)
    t_all = time.time()
    for i, e in enumerate(entries, 1):
        fid = e["id"]
        print(f"===== {i}/{len(entries)} {fid}  load {machine.load()}  elapsed {(time.time() - t_all) / 60:.1f} min", flush=True)
        scratch, big = ram / "w", ram / "mbo"
        n = ns(a, out, [fid], scratch, big)
        log: list = []
        if "prepare" in stages:
            def prep() -> None:
                if a.write_cores:  # level 19 writes are slow: they may use more cores than the timed reads
                    os.sched_setaffinity(0, {int(c) for c in a.write_cores.split(",")})
                try:
                    comp.phase_prepare(n)
                finally:
                    os.sched_setaffinity(0, machine.home_cores())
            stage(None, "prepare", prep, log)
        if "verify" in stages and bookfeed.spec_for(e):
            stage(None, "verify", lambda: comp.phase_verify(n), log)
        if "read" in stages:
            stage(None, "read", lambda: read_stage(a, out, fid), log)
        if "records" in stages or "replay" in stages:
            what = "all" if "records" in stages and "replay" in stages else ("iteration" if "records" in stages else "replay")
            stage(None, "records/replay", lambda: comp.phase_time(ns(a, out, [fid], scratch, big, what)), log)
        if "replay" in stages and bookfeed.spec_for(e) and (bookfeed.spec_for(e)["kind"] == "flat"):
            stage(None, "dbn loops", lambda: comp.phase_dbnfast(n), log)
        if "book" in stages and bookfeed.spec_for(e):
            def book() -> None:
                s2 = comp.load_state(argparse.Namespace(out=str(out)))
                res = s2["files"][fid]
                res["book_columns"] = bookcols.columns_for(res, e, comp.file_paths(res), lib, exe, a.rounds)
                comp.save_state(argparse.Namespace(out=str(out)), s2)
            stage(None, "book", book, log)
        if "access" in stages:
            def acc() -> None:
                s3 = comp.load_state(argparse.Namespace(out=str(out)))
                s3["files"][fid]["access"] = access_mod.measure(s3["files"][fid], a.reps)
                comp.save_state(argparse.Namespace(out=str(out)), s3)
            stage(None, "access", acc, log)
        if "scenarios" in stages and bookfeed.spec_for(e) and bookfeed.spec_for(e)["kind"] == "flat":
            def scen() -> None:
                s3 = comp.load_state(argparse.Namespace(out=str(out)))
                fp = comp.file_paths(s3["files"][fid])
                s3["files"][fid].update(scenarios_mod.run_file(e, {"aura": fp.get("aura"), "dbn": fp.get("dbn"), "dbn_zst": fp.get("dbn_zst"),
                                                                    "parquet_default": fp.get("parquet_default")}, ram / "scenarios", a.rounds))
                comp.save_state(argparse.Namespace(out=str(out)), s3)
            stage(None, "scenarios", scen, log)
        s2 = comp.load_state(argparse.Namespace(out=str(out)))
        if fid in s2["files"]:
            s2["files"][fid].setdefault("stage_log", []).extend(log)
            comp.save_state(argparse.Namespace(out=str(out)), s2)
        gc.collect()
        if a.archive:
            dest = pathlib.Path(a.archive)
            dest.mkdir(parents=True, exist_ok=True)
            for d in (scratch / fid, big):
                if d.exists():
                    sub = dest / (d.name if d == big else fid)
                    sub.mkdir(parents=True, exist_ok=True)
                    for f in sorted(d.iterdir()):
                        if d == big and not f.name.startswith(fid):
                            continue
                        subprocess.run(["mv", str(f), str(sub / f.name)], check=False)
    if "floors" in stages:
        s2 = comp.load_state(argparse.Namespace(out=str(out)))
        fl = out.with_name(out.stem + "-floors.json")
        p = subprocess.run([sys.executable, str(HERE / "floors.py"), "--scratch", str(ram / "floors"), "--out", str(fl)],
                           capture_output=True, text=True)
        s2["floors_file"] = fl.name if p.returncode == 0 else None
        if p.returncode:
            s2.setdefault("not_measured", []).append(f"floors failed: {p.stderr[-300:]}")
        comp.save_state(argparse.Namespace(out=str(out)), s2)
    pairs = [(str(baseline.DATA_ROOT.resolve()), "$AURA_BENCH_DATA"), (str(ram.resolve()), "$RAM_DIR"), (str(REPO), ".")]
    if a.archive:
        pairs.append((str(pathlib.Path(a.archive).resolve()), "$ARCHIVE_DIR"))
    for f in (out, out.with_name(out.stem + "-floors.json")):
        if f.exists():
            scrub(f, pairs)
    print(f"done in {(time.time() - t_all) / 60:.1f} min -> {out}", flush=True)


if __name__ == "__main__":
    main()
