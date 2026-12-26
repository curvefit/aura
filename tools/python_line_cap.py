#!/usr/bin/env python3
"""Line count of the Python package (python/aura/*.py, tests not counted) against the soft cap.

Warns above WARN_LINES and fails above FAIL_LINES, but only when enforcement is on. Today it is OFF: the check
prints the count and both thresholds and always exits 0. To turn the failure on, set ENFORCE = True below.
"""
from __future__ import annotations

import sys
from pathlib import Path

WARN_LINES = 6000
FAIL_LINES = 6500
ENFORCE = False  # the one line that turns the failure on

root = Path(__file__).resolve().parent.parent / "python" / "aura"
counts = {p.name: len(p.read_text(encoding="utf-8").splitlines()) for p in sorted(root.glob("*.py"))}
total = sum(counts.values())
for name, n in counts.items():
    print(f"  python/aura/{name}: {n} lines")
print(f"python/aura/*.py total: {total} lines (warn above {WARN_LINES}, fail above {FAIL_LINES}; "
      f"failure is {'ON' if ENFORCE else 'OFF, warn only'})")
if total > FAIL_LINES:
    print(f"::warning title=Python line cap::{total} lines is above the fail threshold of {FAIL_LINES}")
    sys.exit(1 if ENFORCE else 0)
if total > WARN_LINES:
    print(f"::warning title=Python line cap::{total} lines is above the warn threshold of {WARN_LINES}")
