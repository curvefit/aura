"""Every instruction-set variant of the core must give exactly the result of the scalar code.

One build of the core holds every variant of its CPU family (x86-64: scalar, avx2, avx512; arm64: scalar, neon)
and AURA_ISA picks one per process. For every variant this machine runs, a child process writes the tables of
isa_cases.py (trades, quotes, flat and wide books, text, floats with exceptions, nulls, decimal scales, lane
mixes, ...). The files must be byte-identical across variants, and every file written by any variant must read
back identically under every variant (the cross product writer x reader), damaged files included.
"""
from __future__ import annotations

import ctypes
import os
import pickle
import subprocess
import sys
from pathlib import Path

import pytest

import aura

CASES = Path(__file__).resolve().parent / "isa_cases.py"


def _variants() -> list[str]:
    lib = aura._core.load_lib()
    lib.aura_isa_list.restype = ctypes.c_char_p
    return lib.aura_isa_list().decode().split(",")


VARIANTS = _variants()


def _child(isa: str | None, *args: str, ok: bool = True) -> subprocess.CompletedProcess:
    env = dict(os.environ)
    env.pop("AURA_ISA", None)
    if isa is not None:
        env["AURA_ISA"] = isa
    pkg = str(Path(aura.__file__).resolve().parent.parent)
    env["PYTHONPATH"] = pkg + os.pathsep + env.get("PYTHONPATH", "")
    res = subprocess.run([sys.executable, str(CASES), *args], env=env, capture_output=True, text=True)
    if ok:
        assert res.returncode == 0, f"AURA_ISA={isa} {' '.join(args)} failed:\n{res.stdout}\n{res.stderr}"
    return res


def _compare(ref: dict, got: dict, what: str) -> None:
    assert ref.keys() == got.keys()
    diffs = []
    for key in ref:
        for how in ref[key].keys() | got[key].keys():
            a, b = ref[key].get(how), got[key].get(how)
            if a != b:
                diffs.append(f"{key} / {how}: scalar {str(a)[:200]} vs {what} {str(b)[:200]}")
    assert not diffs, f"{len(diffs)} reads differ:\n" + "\n".join(diffs[:20])


@pytest.fixture(scope="module")
def written(tmp_path_factory: pytest.TempPathFactory) -> dict[str, Path]:
    out = {}
    for v in VARIANTS:
        d = tmp_path_factory.mktemp("isa") / v
        _child(v, "write", str(d))
        out[v] = d
    return out


def test_the_machine_has_its_simd_variant() -> None:
    """The variants are found from the CPU; a SIMD-capable CI runner must not end up scalar only."""
    print(f"variants: {VARIANTS}")
    assert VARIANTS[0] == "scalar"
    import platform

    arch = platform.machine().lower()
    if arch in ("aarch64", "arm64"):
        assert VARIANTS == ["scalar", "neon"]
    elif os.environ.get("AURA_EXPECT_ISA"):  # e.g. CI: AURA_EXPECT_ISA=avx2, the server: avx512
        assert os.environ["AURA_EXPECT_ISA"] in VARIANTS


def test_the_default_is_the_best_variant_and_aura_isa_forces_one() -> None:
    best = _child(None, "isa").stdout.split()[0]
    assert best.split("+")[0] == VARIANTS[-1]
    for v in VARIANTS:
        assert _child(v, "isa").stdout.split()[0].split("+")[0] == v


@pytest.mark.parametrize("bad", ["bogus", "AVX2", "sse2", "none"])
def test_an_unknown_variant_is_an_error_not_a_fallback(bad: str, tmp_path: Path) -> None:
    res = _child(bad, "write", str(tmp_path / "out"), ok=False)
    assert res.returncode != 0 and "AURA_ISA" in res.stderr


def test_a_variant_this_machine_lacks_is_an_error(tmp_path: Path) -> None:
    other = [v for v in ("avx2", "avx512", "neon") if v not in VARIANTS]
    assert other  # no CPU has both families
    for v in other:
        res = _child(v, "write", str(tmp_path / v), ok=False)
        assert res.returncode != 0 and "AURA_ISA" in res.stderr, v


def test_every_variant_writes_the_same_bytes(written: dict[str, Path]) -> None:
    ref = {p.name: p.read_bytes() for p in written["scalar"].glob("*.aura")}
    assert len(ref) > 30
    for v, d in written.items():
        got = {p.name: p.read_bytes() for p in d.glob("*.aura")}
        assert got.keys() == ref.keys(), v
        assert [n for n in ref if ref[n] != got[n]] == [], f"{v} writes different bytes"


def test_every_variant_reads_every_variants_files_alike(written: dict[str, Path], tmp_path: Path) -> None:
    dirs = [str(written[v]) for v in VARIANTS]
    res = {}
    for v in VARIANTS:
        _child(v, "read", str(tmp_path / f"{v}.pkl"), *dirs)
        with open(tmp_path / f"{v}.pkl", "rb") as fh:
            res[v] = pickle.load(fh)
    # the scalar reader's view of the scalar writer's files is the reference for every (writer, reader) pair
    ref = {name: r for (w, name), r in res["scalar"].items() if w == "scalar"}
    assert not any(isinstance(x, tuple) for r in ref.values() for x in r.values()), "a good file failed"
    for v in VARIANTS:
        for w in VARIANTS:
            got = {name: r for (ww, name), r in res[v].items() if ww == w}
            _compare(ref, got, f"written by {w}, read by {v}")


def test_every_variant_agrees_on_damaged_files(written: dict[str, Path], tmp_path: Path) -> None:
    res = {}
    for v in VARIANTS:
        _child(v, "mutants", str(tmp_path / f"{v}.pkl"), str(written["scalar"]))
        with open(tmp_path / f"{v}.pkl", "rb") as fh:
            res[v] = pickle.load(fh)
    assert len(res["scalar"]) > 100
    for v in VARIANTS:
        _compare(res["scalar"], res[v], v)


@pytest.mark.parametrize("isa", VARIANTS)
def test_crc32_is_zlib_crc32_under_every_variant(isa: str) -> None:
    assert _child(isa, "crc").stdout.strip() == "[]"
