"""Builds the C core (csrc/aura.c) into the shared library the Python package loads with ctypes.

No instruction-set flags: the library holds every variant of its CPU family (x86-64: scalar, AVX2, AVX-512;
arm64/aarch64: scalar, NEON) and picks the best one when it is loaded, or the one AURA_ISA names. Every
variant reads and writes the same bytes.
"""

import os
import platform
import re
import shutil
import subprocess
import sysconfig
from pathlib import Path

from setuptools import Extension, setup
from setuptools.command.build_ext import build_ext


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


def _find_win_cc() -> str:
    cc = os.environ.get("CC")
    if cc:
        return cc
    for cand in ("clang", "clang-cl", "gcc"):
        found = shutil.which(cand)
        if found:
            return found
    for extra in (
        r"C:\Program Files\LLVM\bin\clang.exe",
        r"C:\Program Files\LLVM\bin\clang-cl.exe",
    ):
        if Path(extra).is_file():
            return extra
    raise SystemExit(
        "aura: building from source on Windows requires clang / clang-cl (LLVM or Visual Studio Clang) "
        "or MinGW-w64 gcc on PATH (or set CC)."
    )


class _AuraBuildExt(build_ext):
    def build_extension(self, ext):
        if platform.system() != "Windows":
            return super().build_extension(ext)
        _compile_args()  # validate architecture
        cc = _find_win_cc()
        out = Path(self.get_ext_fullpath(ext.name))
        out.parent.mkdir(parents=True, exist_ok=True)
        src = str(Path("csrc/aura.c").resolve())
        inc = str(Path("csrc").resolve())
        if "clang-cl" in Path(cc).stem.lower():
            cmd = [cc, "/nologo", "/O2", "/std:c11", "/DAURA_BUILD_DLL", "/LD", f"/I{inc}", src, f"/Fe:{out}"]
        else:
            extra = ["-static-libgcc"] if "gcc" in Path(cc).stem.lower() else []
            cmd = [cc, "-O3", "-std=c11", "-DAURA_BUILD_DLL", "-shared", *extra, f"-I{inc}", src, "-o", str(out)]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            raise SystemExit(f"aura: compiling C core failed ({' '.join(cmd)}):\n{res.stdout}\n{res.stderr}")
        for sidecar in (out.with_suffix(".lib"), out.with_suffix(".exp")):
            if sidecar.is_file():
                sidecar.unlink()


def _compile_args() -> list:
    archs = _target_archs()
    bad = sorted(archs - {"x86_64", "aarch64"})
    if bad:
        raise SystemExit(
            f"aura: unsupported CPU architecture {', '.join(bad)!r}; the codec core is built and tested only "
            "on x86-64 and arm64/aarch64."
        )
    return ["-O3", "-std=c11"]


_IS_WIN = platform.system() == "Windows"

setup(
    cmdclass={"build_ext": _AuraBuildExt},
    ext_modules=[
        Extension(
            "aura._libaura",
            sources=["csrc/aura.c"],
            depends=["csrc/aura.h", *sorted(str(p) for p in Path("csrc/core").glob("*.[ch]"))],
            include_dirs=["csrc"],
            extra_compile_args=[] if _IS_WIN else _compile_args(),
            libraries=[] if _IS_WIN else ["m", "pthread"],
        )
    ],
)
