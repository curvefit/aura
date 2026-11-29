"""Mistakes must fail loudly with a message that says what to do; corrupt input must never crash."""

from __future__ import annotations

from pathlib import Path

import numpy as np
import pyarrow as pa
import pytest

import aura


def test_bad_inputs_are_explained(tmp_path: Path) -> None:
    cases = [
        (lambda: aura.write_bytes({"a": [1, 2, 3], "b": [1, 2]}), aura.AuraTypeError, "different lengths"),
        (lambda: aura.write_bytes({}), aura.AuraTypeError, "no columns"),
        (lambda: aura.write_bytes(42), aura.AuraTypeError, "dict of arrays"),
        (lambda: aura.write_bytes({"a": np.zeros((3, 2))}), aura.AuraTypeError, "1-dimensional"),
        (lambda: aura.write_bytes(pa.table({"l": pa.array([[1], [2, 3]])})), aura.AuraTypeError, "flat scalar"),
        (lambda: aura.write_bytes(pa.table({"s": pa.array([{"x": 1}])})), aura.AuraTypeError, "flatten"),
        (lambda: aura.write_bytes({"m": np.array([1, "a", 3.5], dtype=object)}), aura.AuraTypeError, "one type"),
        (lambda: aura.write_bytes({"": np.arange(3)}), aura.AuraTypeError, "non-empty"),
        (lambda: aura.write_bytes({"x" * 64: np.arange(3)}), aura.AuraTypeError, "too long"),
        (lambda: aura.write_bytes({1: np.arange(3)}), aura.AuraTypeError, "must be str"),
        (lambda: aura.write_bytes(pa.table([pa.array([1]), pa.array([2])], names=["a", "a"])),
         aura.AuraTypeError, "duplicate column name"),
        (lambda: aura.write_bytes({"a": np.arange(3)}, profile="best"), ValueError, "fast"),
        (lambda: aura.write_bytes({"a": np.arange(3)}, block_size=0), ValueError, "block_size"),
        (lambda: aura.write_bytes({"a": np.arange(3)}, metadata={"aura:x": "y"}), ValueError, "metadata key"),
        (lambda: aura.write(5, {"a": np.arange(3)}), TypeError, "PathLike"),
        (lambda: aura.write(tmp_path / "no" / "dir.aura", {"a": np.arange(3)}), FileNotFoundError, "does not exist"),
        (lambda: aura.Schema({"a": "decimal(2)"}), ValueError, "known types"),
        (lambda: aura.Schema({"a": "price(19)"}), ValueError, "18 decimal"),
        (lambda: aura.write_bytes(pa.table({"a": pa.array([1, None])}), schema=aura.Schema({"a": "int"})),
         aura.AuraTypeError, "not nullable"),
        (lambda: aura.write_bytes({"a": np.arange(3)}, schema=aura.Schema({"b": "int"})), aura.AuraTypeError, "missing"),
        (lambda: aura.read(aura.write_bytes({"a": np.arange(3)}), columns=["b"]), KeyError, "available"),
        (lambda: aura.read(aura.write_bytes({"a": np.arange(3)}), depth=5), aura.AuraError, "order-book"),
        (lambda: aura.read(tmp_path / "missing.aura"), FileNotFoundError, "missing.aura"),
        (lambda: aura.read(tmp_path), IsADirectoryError, "directory"),
        (lambda: aura.read(12345), TypeError, "path or bytes"),
        (lambda: aura.read(b"not an aura file at all"), aura.AuraError, "not an Aura file"),
        (lambda: aura.read(b""), aura.AuraError, "not an Aura file"),
    ]
    for fn, exc, text in cases:
        with pytest.raises(exc, match=text):
            fn()
    assert not Path("5").exists()


def test_foreign_files_are_named(tmp_path: Path) -> None:
    csv = tmp_path / "data.csv"
    csv.write_text("a,b\n1,2\n")
    with pytest.raises(aura.AuraError, match=r"data\.csv.*not an Aura file.*aura\.write"):
        aura.read(csv)
    empty = tmp_path / "e.aura"
    empty.write_bytes(b"")
    with pytest.raises(aura.AuraError, match="empty"):
        aura.info(empty)


def sample() -> bytes:
    r = np.random.default_rng(0)
    n = 3000
    return aura.write_bytes(pa.table({
        "ts": pa.array(np.cumsum(r.integers(1, 9, n)), type=pa.timestamp("ms")),
        "px": np.round(r.normal(100, 1, n), 2),
        "s": pa.array(r.choice(["a", "bb", "ccc"], n)),
        "n": pa.array(r.integers(0, 9, n), mask=r.random(n) < 0.2),
        "f": r.normal(0, 1, n),
    }), block_size=512)


def test_truncated_files_raise() -> None:
    raw = sample()
    for cut in list(range(0, 64)) + [len(raw) // 3, len(raw) // 2, len(raw) - 40, len(raw) - 21, len(raw) - 1]:
        with pytest.raises(aura.AuraError):
            aura.read(raw[:cut])


def test_bit_flips_never_crash_and_are_detected() -> None:
    """Flip bytes everywhere in a file: every read must either raise AuraError or return the original data."""
    raw = sample()
    want = aura.read(raw, as_arrow=True)
    r = np.random.default_rng(1)
    detected = 0
    positions = list(range(0, min(400, len(raw)))) + r.integers(0, len(raw), 1200).tolist() \
        + list(range(len(raw) - 64, len(raw)))
    for pos in positions:
        bad = bytearray(raw)
        bad[pos] ^= 1 << int(r.integers(0, 8))
        try:
            got = aura.read(bytes(bad), as_arrow=True)
        except aura.AuraError:
            detected += 1
            continue
        assert got.equals(want), f"byte {pos}: silent corruption"
    assert detected > len(positions) * 0.9


def test_garbage_after_valid_prefix_never_crashes() -> None:
    raw = sample()
    r = np.random.default_rng(2)
    for _ in range(300):
        bad = bytearray(raw)
        a = int(r.integers(16, len(raw) - 1))
        ln = int(r.integers(1, 64))
        bad[a:a + ln] = r.integers(0, 256, len(bad[a:a + ln]), dtype=np.uint8).tobytes()
        for verify in (True, False):
            try:
                aura.read(bytes(bad), verify_crc=verify)
            except (aura.AuraError, MemoryError):
                pass


def test_integers_given_for_a_float_column_are_values(tmp_path):
    p = tmp_path / "f.aura"
    for spec in ("float(2)", "float"):
        with aura.Writer(p, aura.Schema({"a": spec})) as w:
            w.write({"a": np.array([1, 2, 300])})
        assert aura.read(p)["a"].tolist() == [1.0, 2.0, 300.0]
    with pytest.raises(aura.AuraTypeError, match="not exactly representable"):
        with aura.Writer(p, aura.Schema({"a": "float"})) as w:
            w.write({"a": np.array([2**53 + 1])})
    # price(d) columns hold ticks: integers go in and come out as they are
    with aura.Writer(p, aura.Schema({"a": "price(2)"})) as w:
        w.write({"a": np.array([125, 250])})
    assert aura.read(p)["a"].tolist() == [125, 250]
    with pytest.raises(aura.AuraTypeError, match="too large for 17 decimal places"):
        aura.write(p, {"x": np.array([0.5])}, schema=aura.Schema({"x": "float(17)"}))





def _rewrite_meta(data: bytes, key: str, fn) -> bytes:
    """Apply fn to one JSON metadata value of a file and rebuild it with valid offsets and CRCs."""
    import json

    import capi
    c = capi.parse(data, aura.info(data)["blocks"] and (2 if aura.info(data)["order_book"] else 0))
    h = bytes(c["header"])
    kb = key.encode()
    at = h.index(kb) + len(kb)
    vlen, p = capi.uv(h, at)
    new = json.dumps(fn(json.loads(h[p:p + vlen])), separators=(",", ":")).encode()
    c["header"] = bytearray(h[:at] + capi.enc_uv(len(new)) + new + h[p + vlen:])
    return capi.build(c)


def test_damaged_type_and_book_metadata_is_reported_as_damage():
    t = pa.table({"id": [str(10_000 + i) for i in range(500)],
                  "clock": [f"09:30:{i % 60:02d}.{i:03d}" for i in range(500)],
                  "f": [0.5 * i for i in range(500)]})
    good = aura.write_bytes(t)
    assert aura.read(_rewrite_meta(good, "aura:types", lambda d: d))["id"][0] == "10000"  # the editor is neutral

    def edit(name, **fields):
        def fn(doc):
            col = next(c for c in doc["columns"] if c["name"] == name)
            for k, v in fields.items():
                if isinstance(v, dict) and isinstance(col.get(k), dict):
                    col[k].update(v)
                else:
                    col[k] = v
            return doc
        return fn

    edits = [
        edit("f", type="timestamp[zz]"),                 # a type that does not parse
        edit("clock", tmpl={"digits": [0, 99]}),         # digit positions outside the layout
        edit("f", nan="sometimes"),                      # unknown NaN mode
        edit("id", uuid="lower"),                        # UUID text on an integer column, and two storage flags
        edit("f", type="string"),                        # text on a float column
    ]
    # a description that names no stored column is ignored
    odd = _rewrite_meta(good, "aura:types", lambda d: {**d, "columns": d["columns"] + [{"name": {"x": 1}, "type": "int64"}]})
    assert aura.read(odd, as_arrow=True).equals(t)
    for fn in edits:
        bad = _rewrite_meta(good, "aura:types", fn)
        for call in (aura.info, aura.read, lambda b: list(aura.scan(b))):
            with pytest.raises(aura.AuraError, match="damaged"):
                call(bad)

    book = aura.write_book(None, {"ts": np.repeat(np.arange(50), 2), "side": np.array(["bid", "ask"] * 50, dtype=object),
                                  "price": np.tile([99.0, 101.0], 50), "qty": np.ones(100)})
    for fn in (lambda d: {**d, "side_meta": {"type": "int8", "bid": 0, "ask": 1000}},
               lambda d: {**d, "layout": "sideways"},
               lambda d: {**d, "order": 5}):
        with pytest.raises(aura.AuraError, match="damaged"):
            aura.read(_rewrite_meta(book, "aura:book", fn))


def test_damaged_metadata_is_refused_after_a_good_file_of_the_same_columns():
    # an accepted header is remembered (it is not checked again); a damaged one never is
    t = pa.table({"id": [str(10_000 + i) for i in range(300)], "f": [0.25 * i for i in range(300)]})
    good = aura.write_bytes(t)
    bad = _rewrite_meta(good, "aura:types", lambda d: {**d, "columns": [
        {**c, "type": "timestamp[zz]"} if c["name"] == "f" else c for c in d["columns"]]})
    for _ in range(2):
        assert aura.read(good, as_arrow=True).equals(t)
        with pytest.raises(aura.AuraError, match="damaged"):
            aura.read(bad)
        with pytest.raises(aura.AuraError, match="damaged"):
            aura.info(bad)
