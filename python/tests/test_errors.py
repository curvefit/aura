"""Mistakes must fail loudly with a message that says what to do; corrupt input must never crash."""

from __future__ import annotations

from pathlib import Path

import pickle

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
        (lambda: aura.write_bytes({"a": np.arange(3)}, ts="b"), ValueError, "no such column 'b'"),
        (lambda: aura.write_bytes({"a": np.array(["x"])}, ts="a"), ValueError, "time column 'a' must be"),
        (lambda: aura.write_bytes(pa.table({"a": pa.array([1], pa.decimal128(38, 20))})), aura.AuraTypeError,
         "scale outside 0..18"),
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
    positions = list(range(0, min(1000, len(raw)))) + r.integers(0, len(raw), 1200).tolist() \
        + list(range(len(raw) - 64, len(raw)))
    notes = 0
    for pos in positions:
        bad = bytearray(raw)
        bad[pos] ^= 1 << int(r.integers(0, 8))
        in_notes = 16 <= pos < 528  # the notes area: for people, under its own checksum, never a reason to refuse
        notes += in_notes
        try:
            got = aura.read(bytes(bad), as_arrow=True)
        except aura.AuraError:
            assert not in_notes, f"byte {pos}: a damaged notes area stopped the read"
            detected += 1
            continue
        assert got.equals(want), f"byte {pos}: silent corruption"
        if in_notes:
            assert aura.info(bytes(bad))["notes_ok"] is False
    assert detected > (len(positions) - notes) * 0.9 and notes >= 512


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


def test_integers_and_floats_keep_their_own_type(tmp_path):
    p = tmp_path / "f.aura"
    for v in (np.array([1, 2, 300]), np.array([2**53 + 1]), np.array([0.5, 1.25]), np.array([125, 250], np.int16)):
        aura.write(p, {"a": v})
        assert_same = aura.read(p)["a"]
        assert assert_same.dtype == v.dtype and assert_same.tolist() == v.tolist()


def _rewrite_header(data: bytes, fn) -> bytes:
    """Apply fn(header bytearray, ts offset, column field offsets) and rebuild the file with valid CRCs."""
    import capi
    info = aura.info(data)
    c = capi.parse(data, 2 if info["order_book"] else 0)
    ts_at, cols = capi.header_columns(c["header"], struct_ncols(data))
    fn(c["header"], ts_at, cols)
    return capi.build(c)


def struct_ncols(data: bytes) -> int:
    return int.from_bytes(data[6:8], "little")


def test_damaged_column_descriptions_are_refused():
    """The reader checks every field of the column descriptions (docs/SPEC.md 3.4): a type outside the table, a
    type that does not fit how the column is stored, parameters out of range, positions that are not a
    permutation, a holding hint on the wrong type. Each mutant has valid checksums."""
    t = pa.table({"ts": pa.array(np.arange(300), pa.timestamp("ns", tz="UTC")),
                  "u8": pa.array(np.arange(300) % 200, pa.uint8()),
                  "px": np.round(np.arange(300) * 0.25, 2),
                  "s": pa.array([f"x{i % 7}" for i in range(300)]),
                  "d": pa.array([i for i in range(300)], pa.decimal128(9, 2)),
                  "f32": pa.array(np.arange(300, dtype=np.float32) / 7)})
    good = aura.write_bytes(t)
    assert aura.read(_rewrite_header(good, lambda h, ts, cols: None), as_arrow=True).equals(t)  # the editor is neutral
    names = [c["name"] for c in aura.info(good)["columns"]]
    stored = {nm: k for k, nm in enumerate(aura._File(good, True).names)}

    def set_byte(col, field, value, extra=0):
        def fn(h, ts, cols):
            h[cols[stored[col]][field] + extra] = value
        return fn

    mutants = {
        "type outside the table": set_byte("u8", "type", 24),
        "a uint8 type on a double column": set_byte("px", "type", 6),
        "a string type on an int column": set_byte("u8", "type", 20),
        "a float column called bool": set_byte("px", "type", 1),
        "timestamp unit 4": set_byte("ts", "params", 4),
        "decimal width 3": set_byte("d", "params", 3),
        "decimal precision 0": set_byte("d", "params", 0, 1),
        "decimal precision 77": set_byte("d", "params", 77, 1),
        "hold 4": set_byte("u8", "hold", 4),
        "large hold on an int": set_byte("u8", "hold", 1),
        "position out of range": set_byte("u8", "position", 40),
        "two columns at one position": set_byte("u8", "position", stored["ts"] and 0 or 1),
        "the F32 flag on a uint8 column": set_byte("u8", "flags", 0x40 | 0x01),
        "a decimal scale beyond 18": set_byte("d", "scale", 19),
        "a decimal stored raw": set_byte("d", "scale", 255),
        "ref_a past the column count": lambda h, ts, cols: h.__setitem__(slice(cols[-1]["ref_a"], cols[-1]["ref_a"] + 2),
                                                                         (900).to_bytes(2, "little")),
        "the time column number past the columns": lambda h, ts, cols: h.__setitem__(slice(ts, ts + 2),
                                                                                    (77).to_bytes(2, "little")),
    }
    # the position mutant must really collide
    pos = {nm: aura._File(good, True).sc.columns[k].position for nm, k in stored.items()}
    other = next(nm for nm in names if nm != "u8")
    mutants["two columns at one position"] = set_byte("u8", "position", pos[other])
    for what, fn in mutants.items():
        bad = _rewrite_header(good, fn)
        for call in (aura.info, aura.read, lambda b: aura.read(b, verify_crc=False)):
            with pytest.raises(aura.AuraError, match="damaged"):
                call(bad)
                print(what)  # names the mutant that was accepted


def _derived_at(header: bytes, ncols: int) -> list[dict[str, int]]:
    """Byte offsets of the derived columns of a header (docs/SPEC.md 7.9): name, position, type, role, values"""
    import capi
    h = bytes(header)
    _, cols = capi.header_columns(h, ncols)
    p = cols[-1]["role"] + 1
    nd, p = capi.uv(h, p)
    out = []
    for _ in range(nd):
        d = {}
        ln, p = capi.uv(h, p); d["name"] = p; p += ln
        d["position"] = p; _, p = capi.uv(h, p)
        d["type"] = p; p += 1  # the books here: bool, int64, double or text (no type parameters)
        d["hold"] = p; p += 1
        d["role"] = p; role = h[p] & 0x3F; p += 1
        if role == 1:
            d["bid"] = p; ln, p = capi.uv(h, p); p += ln
            d["ask"] = p; ln, p = capi.uv(h, p); p += ln
        else:
            d["column"] = p; p += 2
            d["group"] = p; p += 1
            d["level"] = p; _, p = capi.uv(h, p)
            d["missing"] = p; p += 1
        out.append(d)
    return out


def test_damaged_book_roles_are_reported_as_damage():
    """The roles and derived columns of a book (docs/SPEC.md 7.9) are checked before use: a file whose roles lie is
    refused as damaged, on every read path (each mutant has valid checksums)."""
    book = aura.write_book(None, {"ts": np.repeat(np.arange(50), 2), "side": np.array(["bid", "ask"] * 50, dtype=object),
                                  "price": np.tile([99.0, 101.0], 50), "qty": np.ones(100), "n": np.arange(100)})
    wide = aura.write_bytes({"ts": np.arange(40), **{f"{s}_{k}_{w}": np.full(40, (100 - k if s == "bid" else 101 + k) if w == "price" else 1.0)
                                                    for s in ("bid", "ask") for k in range(3) for w in ("price", "size")}}, fold=True)
    assert aura.info(wide)["book_layout"] == "wide"
    names = aura._File(book, True).names

    def mutate(data, fn):
        def edit(h, ts, cols):
            fn(h, cols, _derived_at(h, struct_ncols(data)))
        return _rewrite_header(data, edit)

    def setb(at, v):
        def fn(h, cols, der):
            h[at(cols, der)] = v
        return fn

    mutants = {
        "the side's two values made one": (book, lambda h, c, d: h.__setitem__(slice(d[0]["bid"] + 1, d[0]["bid"] + 4),
                                                                              b"ask")),
        "the side's type made a float": (book, setb(lambda c, d: d[0]["type"], 12)),
        "the side made a level value": (book, setb(lambda c, d: d[0]["role"], 8)),
        "a price role on the quantity": (book, setb(lambda c, d: c[names.index("qty")]["role"], 2)),
        "a hidden plain column": (book, setb(lambda c, d: c[names.index("n")]["role"], 0x80)),
        "a role value past the table": (book, setb(lambda c, d: c[names.index("n")]["role"], 10)),
        "a time role off the time column": (book, setb(lambda c, d: c[names.index("n")]["role"], 9)),
        "a found bit without a role": (book, setb(lambda c, d: c[names.index("n")]["role"], 0x40)),
        "the side at a column's position": (book, setb(lambda c, d: d[0]["position"], 0)),
        "a level value of another side": (wide, setb(lambda c, d: d[0]["group"], 1)),
        "a level value past the table": (wide, setb(lambda c, d: d[0]["level"], 7)),
        "a level value from a message column": (wide, setb(lambda c, d: d[0]["column"], 0)),
        "a level value missing as 3": (wide, setb(lambda c, d: d[0]["missing"], 3)),
    }
    for what, (data, fn) in mutants.items():
        bad = mutate(data, fn)
        for call in (aura.info, aura.read, lambda b: aura.read(b, verify_crc=False), lambda b: list(aura.scan(b))):
            with pytest.raises(aura.AuraError, match="damaged"):
                call(bad)
                print(what)  # names the mutant that was accepted


def test_found_and_stated_bits_do_not_change_what_is_read():
    """The found bit of a role (AURA_ROLE_FOUND, docs/SPEC.md 3.3) only informs: a file with every found bit flipped
    reads the same table, levels and depth; only `info`'s book_roles says stated for found and found for stated."""
    rng = np.random.default_rng(3)
    n = 3000
    s = rng.integers(0, 2, n)
    flat = {"ts": np.cumsum(rng.integers(0, 2, n)).astype(np.int64), "side": np.where(s == 0, "bid", "ask").astype(object),
            "price": np.where(s == 0, 1000 - rng.integers(1, 20, n), 1000 + rng.integers(1, 20, n)).astype(np.int64),
            "qty": rng.integers(0, 50, n).astype(np.int64)}
    wide = aura.write_bytes({"ts": np.arange(40), **{f"{sd}_{k}_{w}": np.full(40, (100 - k if sd == "bid" else 101 + k) if w == "price" else 1.0)
                                                    for sd in ("bid", "ask") for k in range(3) for w in ("price", "size")}}, fold=True)
    files = [aura.write_book(None, flat), aura.write_book(None, flat, ts="ts", side="side", price="price", qty="qty"), wide]

    def flip(h, ts, cols):
        for c in cols:
            if h[c["role"]]:
                h[c["role"]] ^= 0x40
        for d in _derived_at(bytes(h), len(cols)):
            h[d["role"]] ^= 0x40

    for f in files:
        g = _rewrite_header(f, flip)
        assert g != f
        a, b = aura.info(f), aura.info(g)
        assert set(a["book_roles"]) == set(b["book_roles"])
        for k, v in a["book_roles"].items():
            if not v.startswith("none"):
                assert b["book_roles"][k] != v
        for kw in ({}, {"depth": 3}, {"nested": True}, {"replay": True}):
            ra, rb = aura.read(f, **kw), aura.read(g, **kw)
            assert pickle.dumps(ra) == pickle.dumps(rb), kw
        assert pickle.dumps(list(aura.scan(f))) == pickle.dumps(list(aura.scan(g)))


def test_values_outside_a_narrow_type_are_refused():
    """A uint8 (int8, int16, ..., float16 bits) column holding a value its type cannot (a hand-patched file:
    an int16 column relabelled uint8, checksums valid) is damaged; every read path says so."""
    good = aura.write_bytes({"v": np.array([1, 300, 7] * 100, np.int16), "w": np.arange(300)})
    assert aura.read(good)["v"].max() == 300

    def relabel(to):
        def fn(h, ts, cols):
            k = aura._File(good, True).names.index("v")
            h[cols[k]["type"]] = to
        return fn

    for to in (6, 2):  # uint8, int8
        bad = _rewrite_header(good, relabel(to))
        assert aura.info(bad)["columns"][0]["type"] in ("uint8", "int8")  # the header itself is valid
        for call in (aura.read, lambda b: aura.read(b, columns=["v"]), lambda b: list(aura.scan(b))):
            with pytest.raises(aura.AuraError, match="corrupt|damaged"):
                call(bad)
        assert aura.read(bad, columns=["w"])["w"].tolist() == list(range(300))  # other columns still read
    ok = _rewrite_header(good, relabel(4))  # int32 holds 300
    assert aura.read(ok)["v"].dtype == np.int32


def test_open_checks_regular_file_and_truncation(tmp_path: Path) -> None:
    import os
    import sys

    raw = sample()
    good = tmp_path / "good.aura"
    good.write_bytes(raw)
    if sys.platform != "win32":
        link = tmp_path / "link.aura"
        link.symlink_to(good)
        assert aura.read(link, as_arrow=True).equals(aura.read(raw, as_arrow=True))  # a symlink to a file is fine

    if hasattr(os, "mkfifo"):
        fifo = tmp_path / "pipe.aura"
        os.mkfifo(fifo)  # opening a FIFO for reading would block forever without the type check
        for path in (fifo, Path("/dev/null")):
            with pytest.raises(OSError, match="not a regular file"):
                aura.read(path)
            with pytest.raises(OSError, match="not a regular file"):
                aura.info(path)

    # a zero-length file, one shorter than prefix + trailer, and cuts everywhere: each fails, never crashes
    n = len(raw)
    cuts = sorted({0, 1, 3, 4, 15, 16, 47, 48, 527, 528, 559, 560, *(n * k // 64 for k in range(64)), n - 1, n - 8, n - 32, n - 33})
    for cut in cuts:
        t = tmp_path / f"cut{cut}.aura"
        t.write_bytes(raw[:cut])
        with pytest.raises(aura.AuraError) as ei:
            aura.read(t)
        msg = str(ei.value)
        assert "truncated" in msg or "empty" in msg or "not an Aura file" in msg, (cut, msg)
        if 4 <= cut < 48 and cut != 0:
            assert "truncated" in msg, (cut, msg)
        if cut >= 48:
            assert "truncated" in msg, (cut, msg)
        with pytest.raises(aura.AuraError):
            aura.read(raw[:cut])
