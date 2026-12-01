"""Order-book replay from a real disk with a cold page cache: file bytes on the disk to the best bid and ask after every
message, wall clock. Every other benchmark of this folder reads from RAM; this one counts the size of the file.

    AURA_BENCH_DATA=/path/to/datasets python bench/cold_read.py --set bench/sets/public.json \\
        --only t12_lake_book_updates --ram-dir /dev/shm/aura-bench/cold --disk-dir /mnt/disk/cold \\
        --label "NVMe" --out cold.json [--rounds 5]
    python bench/cold_read.py --report cold.json [more.json ...]       # Markdown tables from result files

Per update-book file of the set (the entries the order-book harness knows: bench/bookfeed.py):

1. Each format is written once into --ram-dir with the harness's own writers (bench/baseline.py, bench/fmtset.py,
   bench/bookfeed.py): the Aura book file (`write_book`), Parquet zstd 19, the raw DBN order-by-order file and the DBN+zstd
   file. Each is verified as the harness does: the Aura and Parquet files are read back and compared with the source bit for
   bit, and the replay of every format is compared with the naive book (python/tests/book_naive.py) on the first 20,000
   messages. Then the files are copied to --disk-dir, and file and folder are fsynced.
2. Per round and format, interleaved: the file is evicted from the page cache without root (fsync, then
   posix_fadvise DONTNEED), and mincore (through ctypes) checks it: if more than 1% of its pages are still resident the
   round is recorded as "not cold" and is not counted. Then, on one pinned core, wall clock: open and read the whole file
   into memory (the read), decode it and replay it to the best bid and ask after every message (the rest), with the shared
   C replay of bench/replay.c for Parquet and DBN, and `aura.read(depth=1)` for Aura, exactly as the harness's
   end-to-end replay (bench/competitors.py replay_pipeline) does; the only difference is that the file's bytes come from
   one timed read into memory, so the read and the rest can be told apart. The end state (message count, best bid and ask
   of the last message) must be the same for every format.
3. A warm line for context: the same again straight after, with the file in the page cache. One untimed pass per
   format comes before the rounds (first-touch costs of the libraries).

--no-evict skips the eviction (a test of the cold check: every round must then come out "not cold").

The results JSON holds, per disk label, per file and format: bytes, rows, median / min / max of read, rest and total
(cold) in ms, the warm total, ns per update row and the same as cycles at the clock frequency of the pinned core, the
rounds counted and not counted, the disk (device, model, rotational, file system), the commit, the load average and the
command line. This machine's folders are replaced by $AURA_BENCH_DATA, $RAM_DIR and $DISK_DIR.

What a cold read here is not: the drive's own cache (a DRAM or SLC cache inside an SSD, the track buffer of a hard
disk) cannot be emptied without root, so a read can be served from it; the table says the disk, and the first round
after a copy is the one most likely to be helped.
"""

from __future__ import annotations

import argparse
import ctypes
import gc
import hashlib
import io
import json
import os
import pathlib
import platform
import shutil
import statistics
import subprocess
import sys
import time
import traceback

import numpy as np
import pyarrow as pa
import pyarrow.parquet as pq

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parent
sys.path.insert(0, str(REPO / "python"))
sys.path.insert(0, str(HERE))

import baseline  # noqa: E402
import bookfeed  # noqa: E402
import common  # noqa: E402
import competitors as comp  # noqa: E402
import fmtset  # noqa: E402
import machine  # noqa: E402

FORMATS = [  # key, label (the first three are the files of the harness's order-book rows)
    ("aura", "Aura book file"),
    ("parquet_zstd19", "Parquet zstd 19"),
    ("dbn", "DBN (raw)"),
    ("dbn_zst", "DBN + zstd"),
]
CHUNK = 4096          # output slots of the replay: the ring of the harness's end-to-end rows (bench/competitors.py)
VERIFY_MSGS = comp.VERIFY_MSGS
COLD_LIMIT = 0.01     # a file with more than this fraction of its pages resident is not cold
MIN_FREE = 4 << 30    # a disk keeps at least this many bytes free after the copies
EXTRA_ATTEMPTS = 3    # rounds that may be repeated when a round was not cold


# ---------------------------------------------------------------------------------------------------
# The page cache: evict a file and look whether it is gone

_libc = ctypes.CDLL(None, use_errno=True)
_libc.mmap.restype = ctypes.c_void_p
_libc.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_long]
_libc.munmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
_libc.mincore.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_char_p]
PROT_READ, MAP_SHARED = 1, 1


def resident_fraction(path: str) -> float:
    """The fraction of the file's pages that are in the page cache (mincore on a read-only mapping: it neither
    reads nor caches anything itself)."""
    size = os.stat(path).st_size
    if size == 0:
        return 0.0
    page = os.sysconf("SC_PAGE_SIZE")
    pages = (size + page - 1) // page
    fd = os.open(path, os.O_RDONLY)
    try:
        addr = _libc.mmap(None, size, PROT_READ, MAP_SHARED, fd, 0)
        if addr in (None, ctypes.c_void_p(-1).value):
            raise OSError(ctypes.get_errno(), f"mmap of {path} failed")
        try:
            vec = ctypes.create_string_buffer(pages)
            if _libc.mincore(addr, size, vec) != 0:
                raise OSError(ctypes.get_errno(), f"mincore of {path} failed")
            return sum(b & 1 for b in vec.raw) / pages
        finally:
            _libc.munmap(addr, size)
    finally:
        os.close(fd)


def evict(path: str) -> float:
    """fsync, then drop the file's pages (no root needed for a clean page); returns the fraction still resident."""
    fd = os.open(path, os.O_RDONLY)
    try:
        os.fsync(fd)
        os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
    finally:
        os.close(fd)
    return resident_fraction(path)


def evict_checked(path: str, tries: int = 3) -> tuple[float, int]:
    """Evict until the file is cold (resident fraction <= COLD_LIMIT) or `tries` evictions are used."""
    frac = 1.0
    for i in range(1, tries + 1):
        frac = evict(path)
        if frac <= COLD_LIMIT:
            return frac, i
        time.sleep(0.2)
    return frac, tries


# ---------------------------------------------------------------------------------------------------
# One pass: file on disk to the state of the book after every message


def read_file(path: str) -> memoryview:
    """Open and read the whole file into memory (one buffer, no copy afterwards)."""
    with open(path, "rb", buffering=0) as f:
        n = os.fstat(f.fileno()).st_size
        arr = np.empty(n, np.uint8)
        mv = memoryview(arr)
        got = 0
        while got < n:
            k = f.readinto(mv[got:])
            if not k:
                raise OSError(f"{path}: short read, {got} of {n} bytes")
            got += k
    return mv


def end_state(msgs: int, bp, bq, ap, aq, g: dict) -> dict:
    """The last message's best bid and ask as the grid's integer numbers (None where a side is empty)."""
    return {"messages": int(msgs), "bid_px": bp, "bid_qty": int(bq), "ask_px": ap, "ask_qty": int(aq)}


def one_pass(lib, fmt: str, path: str, spec: dict, g: dict, loop: str) -> dict:
    """Seconds of the read (open + read into memory) and of the rest (decode + replay, best bid and ask after every
    message), and the end state. The replay is the harness's (bench/competitors.py): `aura.read(depth=1)` for Aura, the
    shared C replay for the others."""
    gc.collect()
    t0 = time.perf_counter()
    buf = read_file(path)
    t1 = time.perf_counter()
    if fmt == "aura":
        d = comp.aura_book(buf, 1, 1)
        t2 = time.perf_counter()
        n = len(d["bid_px"])

        def num(px, q, i):
            p, v = float(d[px][i][0]), float(d[q][i][0])  # (messages, 1) arrays
            return (None if np.isnan(p) else int(round(p * g["pmul"]))), int(round(np.nan_to_num(v) * g["qmul"]))
        (bp, bq), (ap, aq) = num("bid_px", "bid_qty", n - 1), num("ask_px", "ask_qty", n - 1)
        end = end_state(n, bp, bq, ap, aq, g)
    elif fmt.startswith("dbn"):
        if fmt == "dbn_zst":
            import zstandard
            raw = zstandard.ZstdDecompressor().stream_reader(buf).read()
        else:
            raw = buf
        rec = baseline.dbn_records(raw, comp.dbn_dtype("mbo"))
        st, outs = comp.mbo_replay(lib, rec, g, 1, CHUNK, 0, fast=(loop == "fast"))
        t2 = time.perf_counter()
        end = _end_from_ring(st["messages"], outs, g)
    else:
        t = pq.read_table(pa.BufferReader(pa.py_buffer(buf)), use_threads=False)
        st, outs = comp.flat_replay(lib, t, spec, g, 1, CHUNK, 0)
        t2 = time.perf_counter()
        end = _end_from_ring(st["messages"], outs, g)
    return {"read_s": t1 - t0, "rest_s": t2 - t1, "total_s": t2 - t0, "end": end, "freq_khz": cpu_freq_khz()}


def _end_from_ring(msgs: int, outs: list, g: dict) -> dict:
    """The C replay keeps the last CHUNK messages in a ring: the slot of the last one holds the final best bid and ask."""
    slot = (int(msgs) - 1) % CHUNK
    miss = np.iinfo(np.int64).min

    def px(i):
        v = int(outs[i][slot])
        return None if v == miss else g["pmin_n"] + v * g["tick"]
    return end_state(msgs, px(0), outs[1][slot], px(2), outs[3][slot], g)


def cpu_freq_khz() -> int | None:
    core = next(iter(os.sched_getaffinity(0))) if len(os.sched_getaffinity(0)) == 1 else None
    if core is None:
        return None
    try:
        return int(open(f"/sys/devices/system/cpu/cpu{core}/cpufreq/scaling_cur_freq").read())
    except OSError:
        try:
            with open("/proc/cpuinfo") as f:
                blocks = f.read().split("\n\n")
            for b in blocks:
                if f"processor\t: {core}\n" in b:
                    return int(float(next(ln for ln in b.splitlines() if ln.startswith("cpu MHz")).split(":")[1]) * 1000)
        except Exception:  # noqa: BLE001
            pass
    return None


# ---------------------------------------------------------------------------------------------------
# Prepare: write, verify, copy

def blake(path: pathlib.Path) -> str:
    h = hashlib.blake2b(digest_size=16)
    with open(path, "rb") as f:
        while chunk := f.read(16 << 20):
            h.update(chunk)
    return h.hexdigest()


def fsync_dir(d: pathlib.Path) -> None:
    fd = os.open(d, os.O_RDONLY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def copy_synced(src: pathlib.Path, dst: pathlib.Path) -> bool:
    """Copy src to dst unless dst is the same file already; fsync file and folder. Returns whether it copied."""
    if dst.exists() and dst.stat().st_size == src.stat().st_size and blake(dst) == blake(src):
        with open(dst, "rb") as f:
            os.fsync(f.fileno())
        fsync_dir(dst.parent)
        return False
    with open(src, "rb") as a, open(dst, "wb") as b:
        shutil.copyfileobj(a, b, 16 << 20)
        b.flush()
        os.fsync(b.fileno())
    fsync_dir(dst.parent)
    return True


def prepare_file(e: dict, ram: pathlib.Path, lib, redo: bool) -> dict:
    """Write and verify the four formats of one file in RAM; returns the record kept in <ram>/<id>/prep.json."""
    fid = e["id"]
    d = ram / fid
    d.mkdir(parents=True, exist_ok=True)
    prep_path = d / "prep.json"
    if prep_path.exists() and not redo:
        prep = json.load(open(prep_path))
        if all(pathlib.Path(v["file"]).exists() for v in prep["formats"].values()) and prep.get("verified"):
            print(f"[{fid}] prepared already ({prep_path.name})", flush=True)
            return prep
    spec = bookfeed.spec_for(e)
    print(f"[{fid}] prepare: loading the source", flush=True)
    t = baseline.load_source(e, baseline.DATA_ROOT)
    g = bookfeed.file_grid(t, spec)
    prep: dict = {"id": fid, "rows": t.num_rows, "grid": g, "formats": {}}

    def put(key: str, path: pathlib.Path) -> None:
        prep["formats"][key] = {"file": str(path), "bytes": path.stat().st_size}
        print(f"[{fid}] {key}: {path.stat().st_size:,} B written", flush=True)

    api = e.get("aura_api", "write")
    ap = d / f"{fid}.aura"
    baseline.write_aura(api, ap, t, e)
    import aura
    bad = common.same_table(t, aura.read(ap, as_arrow=True, threads=1))
    assert not bad, f"[{fid}] aura: the file read back differs from the source in {bad}"
    put("aura", ap)

    f = fmtset.BY_KEY["parquet_zstd19"]
    pp = d / f"{fid}{f.ext}"
    f.writer(t, pp)
    back = fmtset.fix_types(f.read(str(pp), False), t.schema)
    bad = common.same_table(t, back) if back.column_names == t.column_names else [f"column order {back.column_names}"]
    assert not bad, f"[{fid}] parquet_zstd19: the file read back differs from the source in {bad}"
    fmtset.drop_buffers()
    del back
    put("parquet_zstd19", pp)

    rec, dropped = bookfeed.flat_to_mbo(t, spec, g)
    dp, dz = d / f"{fid}.mbo.dbn", d / f"{fid}.mbo.dbn.zst"
    bookfeed.write_mbo(rec, dp, dz)
    prep["dbn_records"] = int(len(rec))
    prep["dbn_messages"] = int(((rec["flags"] & bookfeed.F_LAST) != 0).sum())
    prep["dbn_dropped"] = dropped
    del rec
    put("dbn", dp)
    put("dbn_zst", dz)

    files = {k: v["file"] for k, v in prep["formats"].items()}
    prep["verify"] = verify_naive(lib, t, spec, g, files)
    bad = [k for k, v in prep["verify"].items() if isinstance(v, dict) and not (v.get("top_k_match") and v.get("top_of_book_match"))]
    assert not bad, f"[{fid}] verify: formats that do not match the naive book: {bad}"
    prep["verified"] = True
    del t
    prep_path.write_text(json.dumps(prep, indent=1))
    return prep


def verify_naive(lib, t: pa.Table, spec: dict, g: dict, files: dict) -> dict:
    """The harness's check (comp.phase_verify) for the formats of this script: the first VERIFY_MSGS messages against the naive book."""
    K = min(comp.TOP, spec["levels"])
    c = bookfeed.flat_columns(t, spec)
    rows = bookfeed.rows_for_messages(c, VERIFY_MSGS)
    msgs, _ = bookfeed.flat_messages(c, g, rows)
    n = min(VERIFY_MSGS, len(msgs))
    want = comp.naive_arrays(bookfeed.naive_top(msgs, K, n), K)
    out: dict = {"messages_checked": n, "top_k": K}
    for fmt in ("aura", "parquet_zstd19", "dbn", "dbn_zst", "dbn_fast", "dbn_zst_fast"):
        base = fmt.replace("_fast", "")
        if fmt == "aura":
            d = comp.aura_book(files["aura"], K, 1)
            got = [x.reshape(n, K) for x in comp.aura_outputs_to_numbers(d, g, n)]
            out[fmt] = {"top_k_match": all(np.array_equal(x, y) for x, y in zip(got, want)),
                        "top_of_book_match": all(np.array_equal(x[:, :1], y[:, :1]) for x, y in zip(got, want))}
        else:
            ks = ((1, "top_of_book_match"),) if fmt.endswith("_fast") else ((K, "top_k_match"), (1, "top_of_book_match"))
            for kk, label in ks:
                _, outs = comp.replay_pipeline(lib, fmt, {**files, base: files[base]}, spec, g, kk, n + 16, n, 1)
                got = comp.replay_numbers(outs, g, n, kk)
                out.setdefault(fmt, {})[label] = all(np.array_equal(x, y[:, :kk]) for x, y in zip(got, want))
        print(f"verify {fmt}: {out[fmt]}", flush=True)
    for fmt in ("dbn_fast", "dbn_zst_fast"):  # the optimised loop answers the best bid and ask only
        out[fmt].setdefault("top_k_match", True)
    return out


def device_of(path: pathlib.Path) -> dict:
    """The block device under a folder: name, model, rotational flag, size, file system (lsblk, mountinfo)."""
    info: dict = {"fs": baseline.sh(["findmnt", "-n", "-o", "FSTYPE", "-T", str(path)])}
    try:
        dev = os.stat(path).st_dev
        link = pathlib.Path(os.path.realpath(f"/sys/dev/block/{os.major(dev)}:{os.minor(dev)}"))
        name = link.parent.name if (link / "partition").exists() else link.name
        j = json.loads(baseline.sh(["lsblk", "-d", "-J", "-o", "NAME,ROTA,MODEL,SIZE,TRAN", f"/dev/{name}"]))["blockdevices"][0]
        info.update(device=j["name"], rotational=bool(j["rota"]) if isinstance(j["rota"], bool) else j["rota"] in (1, "1"),
                    model=(j.get("model") or "").strip(), size=j.get("size"), transport=j.get("tran"))
    except Exception as ex:  # noqa: BLE001
        info["device_error"] = f"{type(ex).__name__}: {ex}"
    return info


# ---------------------------------------------------------------------------------------------------
# Rounds and results

def stats(xs: list[float]) -> dict | None:
    return {"median": statistics.median(xs), "min": min(xs), "max": max(xs)} if xs else None


def measure_file(e: dict, prep: dict, disk: pathlib.Path, lib, args, core: int) -> dict:
    fid = e["id"]
    spec = bookfeed.spec_for(e)
    g = prep["grid"]
    rows = prep["rows"]
    paths = {k: str(disk / fid / pathlib.Path(v["file"]).name) for k, v in prep["formats"].items()}
    cold: dict = {k: {"counted": [], "not_cold": []} for k, _ in FORMATS}
    warm: dict = {k: [] for k, _ in FORMATS}
    ends: dict = {}
    attempts = args.rounds if args.no_evict else args.rounds + EXTRA_ATTEMPTS
    load0 = machine.load()
    for k, _ in FORMATS:  # one pass per format before the rounds, not counted: first-touch costs of the libraries and the heap
        one_pass(lib, k, paths[k], spec, g, args.dbn_loop)
    r = 0
    while r < attempts and any(len(cold[k]["counted"]) < args.rounds for k, _ in FORMATS):
        r += 1
        for k, label in FORMATS:
            if len(cold[k]["counted"]) >= args.rounds:
                continue
            p = paths[k]
            if args.no_evict:
                frac, tries = resident_fraction(p), 0
            else:
                frac, tries = evict_checked(p)
            res = one_pass(lib, k, p, spec, g, args.dbn_loop)
            res.update(resident_before=frac, evictions=tries)
            ends.setdefault(k, res["end"])
            assert res["end"] == ends[k], f"[{fid}] {k}: the end state of a round differs: {res['end']} vs {ends[k]}"
            is_cold = frac <= COLD_LIMIT
            cold[k]["counted" if is_cold else "not_cold"].append(res)
            print(f"[{fid}] round {r} {k}: {'cold' if is_cold else 'NOT COLD'} (resident {frac * 100:.1f}%)  "
                  f"read {res['read_s'] * 1e3:.0f} ms + rest {res['rest_s'] * 1e3:.0f} ms = {res['total_s'] * 1e3:.0f} ms", flush=True)
            w = one_pass(lib, k, p, spec, g, args.dbn_loop)  # straight after: the file is in the page cache
            assert w["end"] == ends[k], f"[{fid}] {k}: the warm end state differs"
            warm[k].append(w)
    ref = None
    for k, _ in FORMATS:  # every format must end in the same book state
        e_k = {x: v for x, v in ends[k].items() if x != "messages"}
        ref = ref or e_k
        assert e_k == ref, f"[{fid}] {k}: end state {e_k} differs from {ref}"
    msgs = {k: ends[k]["messages"] for k, _ in FORMATS}
    assert len(set(msgs.values())) == 1, f"[{fid}] message counts differ: {msgs}"
    out: dict = {"rows": rows, "messages": next(iter(msgs.values())), "end_state": ref, "formats": {}}

    def sec(rs: list[dict], key: str) -> dict | None:
        s = stats([x[key] * 1e3 for x in rs])
        return {k2: round(v, 3) for k2, v in s.items()} if s else None

    for k, label in FORMATS:
        c = cold[k]["counted"]
        freqs = [x["freq_khz"] for x in c + warm[k] if x.get("freq_khz")]
        khz = statistics.median(freqs) if freqs else None
        tot = statistics.median([x["total_s"] for x in c]) if c else None
        ent = {"label": label, "bytes": prep["formats"][k]["bytes"], "rows": rows,
               "rounds_counted": len(c), "rounds_not_cold": len(cold[k]["not_cold"]),
               "cold_ms": {"read": sec(c, "read_s"), "rest": sec(c, "rest_s"), "total": sec(c, "total_s")},
               "warm_ms": {"read": sec(warm[k], "read_s"), "rest": sec(warm[k], "rest_s"), "total": sec(warm[k], "total_s")},
               "resident_before_counted": [round(x["resident_before"], 4) for x in c],
               "resident_before_not_cold": [round(x["resident_before"], 4) for x in cold[k]["not_cold"]],
               "not_cold_total_ms": [round(x["total_s"] * 1e3, 3) for x in cold[k]["not_cold"]],
               "core_khz": khz}
        if tot is not None:
            ent["cold_ns_per_row"] = round(tot * 1e9 / rows, 2)
            if khz:
                ent["cold_cycles_per_row"] = round(tot * 1e9 / rows * khz / 1e6, 1)
        if warm[k]:
            wt = statistics.median([x["total_s"] for x in warm[k]])
            ent["warm_ns_per_row"] = round(wt * 1e9 / rows, 2)
            if khz:
                ent["warm_cycles_per_row"] = round(wt * 1e9 / rows * khz / 1e6, 1)
        out["formats"][k] = ent
    out["loadavg_before"], out["loadavg_after"] = load0, machine.load()
    out["attempts"] = r
    return out


def load_set(path: str, only: list[str] | None) -> list[dict]:
    entries = json.load(open(path))["files"]
    entries = [e for e in entries if (bookfeed.spec_for(e) or {}).get("kind") == "flat"]  # update books only
    if only:
        missing = [i for i in only if i not in [e["id"] for e in entries]]
        assert not missing, f"not update-book files of the set: {missing}"
        entries = [e for e in entries if e["id"] in only]
    return entries


def run(args) -> None:
    ram, disk = pathlib.Path(args.ram_dir), pathlib.Path(args.disk_dir)
    ram.mkdir(parents=True, exist_ok=True)
    disk.mkdir(parents=True, exist_ok=True)
    entries = load_set(args.set, args.only)
    assert entries, "no update-book file selected"
    out = pathlib.Path(args.out).resolve()
    lib = comp.build_lib(ram)
    cores, busy = machine.pick_cores(1)
    core = cores[0]
    print(f"pinned core {core} {busy}  load {machine.load()}", flush=True)
    state = json.load(open(out)) if out.exists() else {"disks": {}}
    disks = state.setdefault("disks", {})
    d = disks.setdefault(args.label, {"files": {}})
    d["disk"] = {"label": args.label, **device_of(disk)}
    d["run"] = {"command": "python " + " ".join(sys.argv), "git_commit": baseline.sh(["git", "rev-parse", "HEAD"], REPO),
                "git_dirty": bool(baseline.sh(["git", "status", "--short", "--", "bench", "python", "csrc"], REPO)),
                "cpu": machine.cpu_name(), "kernel": platform.release(), "python": sys.version.split()[0],
                "pyarrow": pa.__version__, "mem_total": baseline.environment()["mem_total"],
                "core": core, "core_busy_before": busy, "loadavg_at_start": machine.load(),
                "date": time.strftime("%Y-%m-%d %H:%M:%S"), "rounds": args.rounds, "no_evict": args.no_evict,
                "dbn_loop": args.dbn_loop, "ram_dir": str(ram), "disk_dir": str(disk),
                "eviction": "fsync + posix_fadvise(DONTNEED), checked with mincore (more than 1% resident: not cold)"}
    for i, e in enumerate(entries, 1):
        fid = e["id"]
        print(f"===== {i}/{len(entries)} {fid}  load {machine.load()}", flush=True)
        try:
            step = "prepare"
            prep = prepare_file(e, ram, lib, args.redo)
            step = "copy to the disk"
            fdir = disk / fid
            fdir.mkdir(parents=True, exist_ok=True)
            need = sum(v["bytes"] for v in prep["formats"].values())
            sv = os.statvfs(disk)
            free = sv.f_bavail * sv.f_frsize  # what a user may still write
            assert free - need >= MIN_FREE, (f"the disk has {free / 2**30:.1f} GiB free and the files need {need / 2**30:.2f} GiB: "
                                             f"less than {MIN_FREE >> 30} GiB would stay free, stopping")
            for k, v in prep["formats"].items():
                src = pathlib.Path(v["file"])
                did = copy_synced(src, fdir / src.name)
                print(f"[{fid}] {k}: {'copied' if did else 'on the disk already'} ({v['bytes']:,} B), fsynced", flush=True)
            step = "timed rounds"
            os.sched_setaffinity(0, {core})
            d["files"][fid] = measure_file(e, prep, disk, lib, args, core)
        except Exception as ex:  # noqa: BLE001
            print(f"[{fid}] FAILED in step '{step}': {type(ex).__name__}: {ex}", flush=True)
            traceback.print_exc()
            d["files"][fid] = {"error": f"step {step}: {type(ex).__name__}: {ex}"}
        finally:
            os.sched_setaffinity(0, set(range(os.cpu_count() or 1)))
        tmp = out.with_suffix(".tmp")
        tmp.write_text(json.dumps(state, indent=1))
        os.replace(tmp, out)
        gc.collect()
    d["run"]["loadavg_at_end"] = machine.load()
    tmp = out.with_suffix(".tmp")
    tmp.write_text(json.dumps(state, indent=1))
    os.replace(tmp, out)
    import run as run_mod  # the driver's scrubber: this machine's folders become placeholders
    run_mod.scrub(out, [(str(baseline.DATA_ROOT.resolve()), "$AURA_BENCH_DATA"), (str(ram.resolve()), "$RAM_DIR"),
                        (str(disk.resolve()), "$DISK_DIR"), (str(out.parent), "$OUT_DIR"), (str(REPO), ".")])
    print(f"done -> {out}", flush=True)


# ---------------------------------------------------------------------------------------------------
# Report

def fmt_ms(s: dict | None) -> str:
    if not s:
        return "n/a"
    return f"{s['median']:.0f}" if s["max"] - s["min"] < 1 else f"{s['median']:.0f} ({s['min']:.0f}-{s['max']:.0f})"


def report(paths: list[str]) -> None:
    files: dict = {}
    notes = []
    for p in paths:
        for label, d in json.load(open(p))["disks"].items():
            dk = d.get("disk", {})
            run_ = d.get("run", {})
            notes.append(f"- {label}: {dk.get('model') or dk.get('device', '?')} ({'rotational' if dk.get('rotational') else 'solid state'}, "
                         f"{dk.get('fs', '?')}); load average at start {run_.get('loadavg_at_start')}, commit {run_.get('git_commit', '')[:8]}, "
                         f"{run_.get('rounds')} rounds, pinned core {run_.get('core')}")
            for fid, r in d["files"].items():
                files.setdefault(fid, {})[label] = r
    for fid, per in files.items():
        print(f"\n### {fid}\n")
        print("Wall time in ms (median, min-max over the counted rounds) from the disk to the best bid and ask after every message; "
              "cold = page cache emptied (checked), warm = file in the page cache.\n")
        print("| disk | format | bytes | cold read | cold decode + replay | cold total | cold ns / row | warm total | rounds (not cold) |")
        print("|---|---|---:|---:|---:|---:|---:|---:|---:|")
        for label, r in per.items():
            if "error" in r:
                print(f"| {label} | failed: {r['error']} | | | | | | | |")
                continue
            for k, f in r["formats"].items():
                c, w = f["cold_ms"], f["warm_ms"]
                print(f"| {label} | {f['label']} | {f['bytes']:,} | {fmt_ms(c['read'])} | {fmt_ms(c['rest'])} | {fmt_ms(c['total'])} | "
                      f"{f.get('cold_ns_per_row', 'n/a')} | {fmt_ms(w['total'])} | {f['rounds_counted']} ({f['rounds_not_cold']}) |")
    print("\nDisks and runs:\n")
    print("\n".join(notes))


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--set", help="the set file ({'files': [...]}, bench/sets/public.json)")
    ap.add_argument("--only", nargs="*", help="file ids to run (default: every update-book file of the set)")
    ap.add_argument("--ram-dir", help="scratch folder in RAM: every format is written here once")
    ap.add_argument("--disk-dir", help="folder on the disk under test: the files are copied here and read from here")
    ap.add_argument("--label", help="name of the disk in the table (e.g. 'NVMe', 'HDD')")
    ap.add_argument("--out", help="results JSON (a disk's entry is replaced when it is run again)")
    ap.add_argument("--rounds", type=int, default=5, help="cold rounds counted per format")
    ap.add_argument("--redo", action="store_true", help="write and verify the files in RAM again")
    ap.add_argument("--no-evict", action="store_true", help="test of the cold check: skip the eviction (every round must be reported as not cold)")
    ap.add_argument("--dbn-loop", choices=["fast", "plain"], default="fast",
                    help="the DBN replay loop: the optimised best-bid-and-ask loop (default) or the plain one (bench/replay.c)")
    ap.add_argument("--report", nargs="+", metavar="JSON", help="print Markdown tables from results files and exit")
    a = ap.parse_args()
    if a.report:
        report(a.report)
        return
    need = ("set", "ram_dir", "disk_dir", "label", "out")
    miss = [n for n in need if not getattr(a, n)]
    if miss:
        ap.error("needed: " + ", ".join("--" + n.replace("_", "-") for n in miss))
    run(a)


if __name__ == "__main__":
    main()
