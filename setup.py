"""Builds the C core (csrc/aura.c) into the shared library the Python package loads with ctypes.

The SIMD kernels are chosen for the CPU the library is built for: AVX2 (with BMI2, POPCNT and PCLMUL) on
x86-64, NEON on arm64/aarch64 (Apple Silicon, Linux arm64). Set AURA_NO_SIMD=1 to build the portable C code
instead, for example for an x86-64 CPU without AVX2. Every build reads and writes the same bytes.
"""

import os
import platform
import re
import sysconfig

from setuptools import Extension, setup

X86_SIMD = ["-mavx2", "-mbmi2", "-mpopcnt", "-mpclmul"]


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
    args = ["-O3", "-std=c11"]
    if os.environ.get("AURA_NO_SIMD", "") not in ("", "0"):
        return args + ["-DAURA_NO_SIMD"]
    if "x86_64" in archs:
        if len(archs) == 1:
            args += X86_SIMD
        else:  # one compiler call for several architectures: the x86 flags go to the x86-64 slice only
            for flag in X86_SIMD:
                args += ["-Xarch_x86_64", flag]
    return args  # arm64/aarch64: NEON is part of the base architecture, no flag needed


setup(
    ext_modules=[
        Extension(
            "aura._libaura",
            sources=["csrc/aura.c"],
            depends=["csrc/aura.h"],
            include_dirs=["csrc"],
            extra_compile_args=_compile_args(),
            libraries=["m", "pthread"],
        )
    ]
)
