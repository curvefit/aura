"""CPU counters of the calling thread from Linux perf_event_open: user-space cycles, instructions and branch
misses. `perf` itself is not needed, only the system call (kernel.perf_event_paranoid <= 2 allows user-space
counting of one's own thread).

    c = Counters()
    if c.ok:
        c.start(); work(); n = c.stop()     # {"cycles": ..., "instructions": ..., "branch_misses": ...}

The counters count the thread that opened them, so use them for single-thread rows only. Where the system call
is refused (not Linux, a container, a virtual machine without counters) `ok` is False and `stop` gives None:
callers keep their wall and CPU times and record that cycle counts are missing.
"""

from __future__ import annotations

import ctypes
import os
import struct
import sys

_NR_PERF_EVENT_OPEN = {"x86_64": 298, "aarch64": 241}.get(os.uname().machine if hasattr(os, "uname") else "", 0)
_PERF_TYPE_HARDWARE = 0
_HW_CYCLES, _HW_INSTRUCTIONS, _HW_BRANCH_MISSES = 0, 1, 5
_IOC_ENABLE, _IOC_DISABLE, _IOC_RESET = 0x2400, 0x2401, 0x2403  # PERF_EVENT_IOC_* (_IO('$', n))
_FLAG_GROUP = 1


def _open(config: int, group: int) -> int:
    attr = bytearray(128)  # struct perf_event_attr, version 5 layout (size 112 is enough, 128 is accepted)
    flags = (1 if group < 0 else 0) | (1 << 5) | (1 << 6)  # disabled (group leader), exclude_kernel, exclude_hv
    struct.pack_into("<IIQQQQQ", attr, 0, _PERF_TYPE_HARDWARE, 112, config, 0, 0, 8, flags)  # read_format = GROUP
    buf = (ctypes.c_char * 128).from_buffer(attr)
    libc = ctypes.CDLL(None, use_errno=True)
    libc.syscall.restype = ctypes.c_long
    return int(libc.syscall(_NR_PERF_EVENT_OPEN, buf, 0, -1, group, 0))


class Counters:
    def __init__(self) -> None:
        self.fds: list[int] = []
        self.ok = False
        if not sys.platform.startswith("linux") or not _NR_PERF_EVENT_OPEN:
            return
        try:
            lead = _open(_HW_CYCLES, -1)
            if lead < 0:
                return
            self.fds = [lead]
            for cfg in (_HW_INSTRUCTIONS, _HW_BRANCH_MISSES):
                fd = _open(cfg, lead)
                if fd < 0:
                    self.close()
                    return
                self.fds.append(fd)
            self.ok = True
        except OSError:
            self.close()

    def start(self) -> None:
        import fcntl
        fcntl.ioctl(self.fds[0], _IOC_RESET, _FLAG_GROUP)
        fcntl.ioctl(self.fds[0], _IOC_ENABLE, _FLAG_GROUP)

    def stop(self) -> dict | None:
        import fcntl
        fcntl.ioctl(self.fds[0], _IOC_DISABLE, _FLAG_GROUP)
        raw = os.read(self.fds[0], 32)
        nr, c, i, b = struct.unpack("<QQQQ", raw[:32])
        return {"cycles": c, "instructions": i, "branch_misses": b} if nr == 3 else None

    def close(self) -> None:
        for fd in self.fds:
            os.close(fd)
        self.fds = []
        self.ok = False
