"""The loop of a seed sweep (book_rig.sweep, book_values.sweep): one seed per task in worker processes, a progress
line every 100 seeds (with the memory the machine has left and the seeds whose worker held the most), and a time
limit per seed, so a sweep that hangs or loses a worker says which seed it was on
and how to run that seed alone instead of ending without a word.

A worker that passes the limit prints the seed, the command that reruns it and the stack of every thread, then
exits; the stack is printed a second time by a watchdog that needs no interpreter lock, in case the hang holds it.
The parent stops when no seed has come back for the limit plus a margin (a worker that died takes its seed with
it: the pool starts another worker but never reports the lost task) and names the seeds still out."""

from __future__ import annotations

import faulthandler
import multiprocessing as mp
import os
import shutil
import sys
import threading
import time
from collections.abc import Callable, Iterator
from pathlib import Path
from typing import Any

# Seconds one seed may take. The seeds of both sweeps take well under ten seconds each on a CI runner (3,000 in
# about six minutes on four processes); two minutes is a hang, not a slow seed.
SEED_SECONDS = float(os.environ.get("AURA_SWEEP_SEED_SECONDS", "120"))
PROGRESS_EVERY = 100


def _over(seed: int, rerun: str) -> None:
    sys.stderr.write(f"\n[sweep] seed {seed} is over its limit of {SEED_SECONDS:.0f} s in process {os.getpid()} "
                     f"(AURA_ISA={os.environ.get('AURA_ISA', 'auto')}); run it alone with: {rerun.format(seed=seed)}\n")
    faulthandler.dump_traceback(file=sys.stderr, all_threads=True)
    sys.stderr.flush()
    os._exit(3)


class _Guarded:
    """fn(job) under the limit; job[0] is the seed. A class so that it pickles to a spawned worker."""

    def __init__(self, fn: Callable[[tuple], tuple], rerun: str) -> None:
        self.fn, self.rerun = fn, rerun

    def __call__(self, job: tuple) -> tuple:
        timer = threading.Timer(SEED_SECONDS, _over, (job[0], self.rerun))
        timer.daemon = True
        timer.start()
        # the backstop: a C thread that needs no interpreter lock prints the stacks and exits a little later
        faulthandler.dump_traceback_later(SEED_SECONDS + 15, exit=True, file=sys.stderr)
        _peak_reset()
        try:
            return (*self.fn(job), _peak_mib())
        finally:
            timer.cancel()
            faulthandler.cancel_dump_traceback_later()


def _peak_reset() -> None:
    """Start this process's peak of resident memory again (Linux), so the next reading is one seed's own"""
    try:
        Path("/proc/self/clear_refs").write_text("5")
    except OSError:
        pass


def _peak_mib() -> int:
    """The peak of this process's resident memory since the last reset, in MiB (0 where /proc does not say)"""
    try:
        for line in Path("/proc/self/status").read_text().splitlines():
            if line.startswith("VmHWM:"):
                return int(line.split()[1]) // 1024
    except OSError:
        pass
    return 0


def _machine(d: Path) -> str:
    """Free memory and free space under d: what a runner that ends without a log most likely ran out of"""
    out = []
    try:
        for line in Path("/proc/meminfo").read_text().splitlines():
            if line.startswith("MemAvailable:"):
                out.append(f"{int(line.split()[1]) // 1024} MiB of memory available")
    except OSError:
        pass
    try:
        out.append(f"{shutil.disk_usage(d).free // 2**20} MiB free in the work folder")
    except OSError:
        pass
    return ", ".join(out)


def results(fn: Callable[[tuple], tuple], jobs: list[tuple], procs: int, rerun: str, d: Path,
            name: str) -> Iterator[tuple[int, str | None, dict[str, Any]]]:
    """(seed, error or None, info) of fn over jobs, in the order they finish. rerun is the command that runs one
    seed, with {seed} in it. A seed that fails is printed with that command; a seed over the limit, or seeds that
    never come back, end the sweep with SystemExit after saying which."""
    t0 = time.time()
    left = {j[0] for j in jobs}
    done = failing = 0
    heavy: list[tuple[int, int]] = []  # (peak MiB, seed) of the seeds whose worker held the most memory
    print(f"[{name}] {len(jobs)} seeds from {jobs[0][0] if jobs else '-'} on {procs} processes, "
          f"AURA_ISA={os.environ.get('AURA_ISA', 'auto')}, limit {SEED_SECONDS:.0f} s per seed, {_machine(d)}", flush=True)
    guarded = _Guarded(fn, rerun)
    with mp.get_context("spawn").Pool(procs) as pool:
        it = pool.imap_unordered(guarded, jobs, chunksize=1)
        while left:
            try:
                seed, err, info, peak = it.next(timeout=SEED_SECONDS + 45)
            except mp.TimeoutError:
                out = sorted(left)
                msg = (f"[{name}] no seed finished for {SEED_SECONDS + 45:.0f} s after {done}/{len(jobs)} seeds and "
                       f"{time.time() - t0:.0f} s ({_machine(d)}): a worker hangs or died. The seeds that were being "
                       f"run are among the first of those still out: {out[:4 * procs]}. Run one alone with: "
                       f"{rerun.format(seed=out[0])}")
                print(msg, flush=True)
                pool.terminate()
                raise SystemExit(msg) from None
            left.discard(seed)
            done += 1
            heavy = sorted(heavy + [(peak, seed)], reverse=True)[:5]
            if err is not None:
                failing += 1
                print(f"[{name}] FAIL seed {seed}: {err}\n[{name}]   run it alone with: {rerun.format(seed=seed)}",
                      flush=True)
            yield seed, err, info
            if done % PROGRESS_EVERY == 0 or done == len(jobs):
                print(f"[{name}] {done}/{len(jobs)} seeds, {failing} failing, {time.time() - t0:.0f} s elapsed, "
                      f"{_machine(d)}; most memory in one worker: "
                      + ", ".join(f"seed {s_} {p_} MiB" for p_, s_ in heavy), flush=True)
