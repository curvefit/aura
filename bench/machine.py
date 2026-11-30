"""Machine helpers shared by the benchmark scripts: quiet-core choice, CPU name, load average."""

from __future__ import annotations

import os
import time


def cpu_name() -> str:
    with open("/proc/cpuinfo") as f:
        for line in f:
            if line.startswith("model name"):
                return line.split(":", 1)[1].strip()
    return "unknown"


def cpu_slug() -> str:
    """Short file-name form of the CPU name, e.g. 'ryzen-7-5800x'."""
    name = cpu_name().lower()
    for junk in ("amd ", "intel(r) ", "core(tm) ", "processor", "8-core", "cpu"):
        name = name.replace(junk, "")
    return "-".join(name.replace("(r)", "").replace("(tm)", "").split())


def _busy(seconds: float) -> dict[int, float]:
    def snap() -> dict[int, tuple[int, int]]:
        out = {}
        with open("/proc/stat") as f:
            for line in f:
                if line.startswith("cpu") and line[3].isdigit():
                    p = line.split()
                    v = [int(x) for x in p[1:]]
                    out[int(p[0][3:])] = (sum(v), v[3] + v[4])
        return out

    a = snap()
    time.sleep(seconds)
    b = snap()
    return {c: 1.0 - (b[c][1] - a[c][1]) / max(1, b[c][0] - a[c][0]) for c in a}


def siblings(cpu: int) -> list[int]:
    with open(f"/sys/devices/system/cpu/cpu{cpu}/topology/thread_siblings_list") as f:
        txt = f.read().strip()
    out = []
    for part in txt.split(","):
        lo, _, hi = part.partition("-")
        out += list(range(int(lo), int(hi or lo) + 1))
    return out


def pick_cores(n: int = 1, seconds: float = 2.0, exclude: tuple[int, ...] = ()) -> tuple[list[int], dict]:
    """The `n` physical cores whose busiest SMT sibling was least busy over `seconds`; returns the first
    logical CPU of each pair and the busy fractions of both siblings."""
    busy = _busy(seconds)
    pairs = {}
    for c in busy:
        s = tuple(sorted(siblings(c)))
        if not set(s) & set(exclude):
            pairs[s] = max(busy[x] for x in s)
    best = sorted(pairs.items(), key=lambda kv: kv[1])[:n]
    return [s[0] for s, _ in best], {str(s): round(v, 2) for s, v in best}


def load() -> list[float]:
    return [round(x, 2) for x in os.getloadavg()]


HOME: set[int] = set()  # the CPUs a driver keeps the run on (bench/run.py); empty: every CPU


def home_cores() -> set[int]:
    return set(HOME) or set(range(os.cpu_count() or 1))
