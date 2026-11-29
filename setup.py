"""Builds the C core (csrc/aura.c) into the shared library the Python package loads with ctypes.

No instruction-set flags: the library holds every variant of its CPU family (x86-64: scalar, AVX2, AVX-512;
arm64/aarch64: scalar, NEON) and picks the best one when it is loaded, or the one AURA_ISA names. Every
variant reads and writes the same bytes.
"""

import os
import platform
import re
import sysconfig
from pathlib import Path

from setuptools import Extension, setup


def _norm_arch(a: str) -> str:
    a = a.lower()
    return {"amd64": "x86_64", "x64": "x86_64", "arm64": "aarch64", "arm64e": "aarch64"}.get(a, a)


def _target_archs() -> set:
    """CPU architectures the extension is compiled for. On macOS that can be several at once (universal2):
    the -arch flags come from ARCHFLAGS (as cibuildwheel sets it) or from the flags Python was built with."""
    if platform.system() == "Darwin":
        flags = os.environ.get("ARCHFLAGS") or sysconfig.get_config_var("CFLAGS") or ""
        archs = {_norm_arch(a) for a in re.findall(r"-arch\s+(\S+)", flags)}
        if archs:
            return archs
    return {_norm_arch(platform.machine())}


def _compile_args() -> list:
    archs = _target_archs()
    bad = sorted(archs - {"x86_64", "aarch64"})
    if bad:
        raise SystemExit(
            f"aura: unsupported CPU architecture {', '.join(bad)!r}; the codec core is built and tested only "
            "on x86-64 and arm64/aarch64."
        )
    return ["-O3", "-std=c11"]


setup(
    ext_modules=[
        Extension(
            "aura._libaura",
            sources=["csrc/aura.c"],
            depends=["csrc/aura.h", *sorted(str(p) for p in Path("csrc/core").glob("*.[ch]"))],
            include_dirs=["csrc"],
            extra_compile_args=_compile_args(),
            libraries=["m", "pthread"],
        )
    ]
)
