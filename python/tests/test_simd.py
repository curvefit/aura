"""The SIMD kernels (AVX2 on x86-64, NEON on arm64/aarch64) must give exactly the result of the portable C code.

The core is built twice from csrc/, with its SIMD kernels and with AURA_NO_SIMD. Each build writes the tables
of simd_cases.py and reads them back in several ways, in a child process of its own (AURA_LIB). The two builds
must write the same bytes, and read the same values bit for bit, also from damaged files.

AURA_SIMD_LIB and AURA_PORTABLE_LIB name prebuilt libraries to compare instead (for example sanitizer builds).
"""
from __future__ import annotations

import os
import pickle
import subprocess
import sys
from pathlib import Path

import pytest

import aura
from aura import _core

CASES = Path(__file__).resolve().parent / "simd_cases.py"


def _lib(env_name: str, simd: bool) -> str:
    given = os.environ.get(env_name)
    if given:
        return given
    csrc = _core._find_csrc()
    if csrc is None:
        pytest.skip("needs the C sources (csrc/) to build the core with and without SIMD")
    try:
        return str(_core._build_from_source(csrc, simd=simd))
    except RuntimeError as e:
        pytest.skip(f"cannot build the core here: {e}")


@pytest.fixture(scope="module")
def libs() -> dict[str, str]:
    return {"simd": _lib("AURA_SIMD_LIB", True), "portable": _lib("AURA_PORTABLE_LIB", False)}


def _child(lib: str, *args: str) -> str:
    env = dict(os.environ, AURA_LIB=lib)
    pkg = str(Path(aura.__file__).resolve().parent.parent)
    env["PYTHONPATH"] = pkg + os.pathsep + env.get("PYTHONPATH", "")
    res = subprocess.run([sys.executable, str(CASES), *args], env=env, capture_output=True, text=True)
    assert res.returncode == 0, f"{' '.join(args)} with {lib} failed:\n{res.stdout}\n{res.stderr}"
    return res.stdout.strip()


def _results(lib: str, mode: str, files: Path, out: Path) -> dict:
    _child(lib, mode, str(files), str(out))
    with open(out, "rb") as fh:
        return pickle.load(fh)


def _compare(simd: dict, portable: dict) -> None:
    assert simd.keys() == portable.keys()
    diffs = []
    for name in simd:
        for how in simd[name].keys() | portable[name].keys():
            a, b = simd[name].get(how), portable[name].get(how)
            if a != b:
                diffs.append(f"{name} / {how}: SIMD {str(a)[:200]} vs portable {str(b)[:200]}")
    assert not diffs, f"{len(diffs)} reads differ:\n" + "\n".join(diffs[:20])


@pytest.fixture(scope="module")
def written(libs: dict[str, str], tmp_path_factory: pytest.TempPathFactory) -> dict[str, Path]:
    out = {}
    for kind, lib in libs.items():
        d = tmp_path_factory.mktemp(f"files_{kind}")
        _child(lib, "write", str(d))
        out[kind] = d
    return out


def test_the_portable_build_has_no_simd_kernels(libs: dict[str, str]) -> None:
    assert _child(libs["portable"], "simd") == "none"
    print(f"SIMD build: {_child(libs['simd'], 'simd')}")


def test_simd_and_portable_builds_write_the_same_bytes(written: dict[str, Path]) -> None:
    a = {p.name: p.read_bytes() for p in written["simd"].glob("*.aura")}
    b = {p.name: p.read_bytes() for p in written["portable"].glob("*.aura")}
    assert a.keys() == b.keys() and len(a) > 20
    assert [n for n in a if a[n] != b[n]] == []


def test_simd_and_portable_builds_read_the_same_values(libs: dict[str, str], written: dict[str, Path],
                                                       tmp_path: Path) -> None:
    simd = _results(libs["simd"], "read", written["simd"], tmp_path / "s.pkl")
    plain = _results(libs["portable"], "read", written["simd"], tmp_path / "p.pkl")
    assert not any(isinstance(r, tuple) for res in simd.values() for r in res.values()), "a good file failed"
    _compare(simd, plain)


def test_simd_and_portable_builds_agree_on_damaged_files(libs: dict[str, str], written: dict[str, Path],
                                                         tmp_path: Path) -> None:
    simd = _results(libs["simd"], "mutants", written["simd"], tmp_path / "s.pkl")
    plain = _results(libs["portable"], "mutants", written["simd"], tmp_path / "p.pkl")
    assert len(simd) > 50
    _compare(simd, plain)


def test_crc32_of_both_builds_is_zlib_crc32(libs: dict[str, str]) -> None:
    """aura_crc32 has PCLMUL, PMULL and CRC32-instruction paths for long inputs and short tails."""
    import ctypes
    import random
    import zlib

    rnd = random.Random(7)
    buf = rnd.randbytes(1 << 17)
    cases = [(n, rnd.randrange(64), 0) for n in range(300)]
    cases += [(rnd.randrange(1 << 16), rnd.randrange(64), rnd.randrange(1 << 32)) for _ in range(300)]
    for lib in libs.values():
        L = ctypes.CDLL(lib)
        L.aura_crc32.argtypes = [ctypes.c_char_p, ctypes.c_int64, ctypes.c_uint32]
        L.aura_crc32.restype = ctypes.c_uint32
        bad = [(n, off, seed) for n, off, seed in cases
               if L.aura_crc32(buf[off:off + n], n, seed) != zlib.crc32(buf[off:off + n], seed)]
        assert bad == [], f"{lib}: {bad[:5]}"
