"""Builds the C core (csrc/aura.c) into the shared library the Python package loads with ctypes."""

import platform

from setuptools import Extension, setup

machine = platform.machine().lower()
if machine not in ("x86_64", "amd64"):
    raise SystemExit(
        f"aura: unsupported CPU architecture {machine!r}. The codec core is written for x86-64 with AVX2."
    )

setup(
    ext_modules=[
        Extension(
            "aura._libaura",
            sources=["csrc/aura.c"],
            depends=["csrc/aura.h"],
            include_dirs=["csrc"],
            extra_compile_args=["-O3", "-std=c11", "-mavx2", "-mbmi2", "-mpopcnt", "-mpclmul"],
            libraries=["m", "pthread"],
        )
    ]
)
