"""Text stored as numbers (docs/SPEC.md 1.6): integer, UUID and template text is stored as numbers chosen from
the shape of the plan sample, every value reads back byte for byte, a value that is not of the form is an
exception (in the first block or a later one) that costs only itself, and the reader refuses damaged text-form
descriptions and exception ids."""

from __future__ import annotations

import struct
import uuid
import zlib

import numpy as np
import pyarrow as pa
import pytest

import aura
import capi
from conftest import assert_tables_identical

N, BS = 5_000, 1_024  # five blocks


def _rng(name: str, seed: int = 0) -> np.random.Generator:
    """A new generator per call, seeded from the name of the data it makes: a test's values are the same in every
    run, whichever tests ran before it (one generator shared by the module made them depend on the selection,
    the order and the worker)."""
    return np.random.default_rng([61, zlib.crc32(name.encode()), seed])


def _ints(n: int = N, seed: int = 0) -> list[str]:
    rng = _rng("int", seed)
    return [str(x) for x in 6_000_000_000 + np.cumsum(rng.integers(1, 50, n))]


def _uuids(n: int = N, upper: bool = False, dashes: bool = True, seed: int = 0) -> list[str]:
    rng = _rng("uuid", seed)
    out = []
    for _ in range(n):
        h = rng.bytes(16).hex()
        h = h.upper() if upper else h
        out.append(f"{h[:8]}-{h[8:12]}-{h[12:16]}-{h[16:20]}-{h[20:]}" if dashes else h)
    return out


def _clock(n: int = N, seed: int = 0) -> list[str]:
    rng = _rng("clock", seed)
    ns = 9 * 3600 * 10**9 + np.cumsum(rng.integers(1, 10**6, n))
    return [f"{t // 3600 // 10**9:02d}:{t // 60 // 10**9 % 60:02d}:{t // 10**9 % 60:02d}.{t % 10**9:09d}" for t in ns]


FORMS = {  # values, the kind they are stored as, values that are not of the form
    "int": (_ints, "int64", ["007", "+5", "-0", "", "1e5", "9223372036854775808", " 12"]),
    "uuid": (_uuids, "bytes16", ["not a uuid", "", "{" + "0" * 34 + "}", str(uuid.UUID(int=7)).upper() + "x"]),
    "hex32": (lambda n=N, seed=0: _uuids(n, upper=True, dashes=False, seed=seed), "bytes16", ["a" * 32, "G" * 32, ""]),
    "clock": (_clock, "int64", ["09:61", "", "09:30:00,000000000", "xx:30:00.000000000"]),
}


def _col(b: bytes, name: str = "s") -> dict:
    return {c["name"]: c for c in aura.info(b)["columns"]}[name]


def _write(values: list, **kw) -> bytes:
    return aura.write_bytes({"k": np.arange(len(values), dtype=np.int64), "s": pa.array(values, pa.string())},
                            block_size=BS, **kw)


@pytest.mark.parametrize("form", sorted(FORMS))
def test_each_form_is_found_and_reads_back(form):
    make, storage, _ = FORMS[form]
    vals = make()
    b = _write(vals)
    c = _col(b)
    assert c["storage"] == storage and c["exceptions"], c
    assert aura.read(b)["s"].tolist() == vals
    assert aura.read(b, as_arrow=True)["s"].to_pylist() == vals
    # no larger than about the same text as a dictionary (0 to 2 bytes more per value, so not of any form)
    d = aura.write_bytes({"k": np.arange(len(vals), dtype=np.int64),
                          "s": pa.array([v + "~" * (k % 3) for k, v in enumerate(vals)])}, block_size=BS)
    assert _col(d)["storage"] == "str" and len(b) <= len(d), (len(b), len(d))


@pytest.mark.parametrize("where", ["first block", "later block"])
@pytest.mark.parametrize("form", sorted(FORMS))
def test_one_value_not_of_the_form_is_an_exception(form, where):
    make, storage, misses = FORMS[form]
    vals = make()
    clean = _write(vals)
    for bad in misses:
        v = list(vals)
        v[17 if where == "first block" else 3 * BS + 5] = bad
        b = _write(v)
        assert _col(b)["storage"] == storage, (bad, _col(b))
        assert aura.read(b)["s"].tolist() == v
        assert aura.read(b, as_arrow=True)["s"].to_pylist() == v
        assert len(b) - len(clean) < _ONE_EXCEPTION + len(bad), (bad, len(b), len(clean))


# What one exception adds to a file besides its own bytes, on the draws of this file (seed 0 of every form):
#   - the column's dictionary record goes from 1 byte (empty) to one entry: count, total, body length, a chunk of
#     three lanes (prefix, length, suffix bytes with their coder table) and the CRC, 37 bytes for a 3-byte text;
#   - the block's exception lanes (count, row gaps, ids): 8 bytes more;
#   - the block's value lane: the row repeats the value before it, so its difference 0 and the next row's
#     difference (two steps in one) can each be a new escape class, 2 bytes each plus their symbols.
# This is not a bound the format gives for every input: see _COLD_CODER_STEP below.
_ONE_EXCEPTION = 64

# The reference writer codes a lane's rare symbols as a cold stream, with the 32-way coder from 64 cold symbols on
# and the single-stream coder below (docs/SPEC.md 6.4). The 32-way coder has a fixed cost of over 100 bytes (32
# states and its tables), so a block whose cold count crosses 64 is that much larger: blocks of 1,024 rows of the
# integer form's distribution (about 63 cold symbols) come out near 935 or near 1,050 bytes, 129 bytes apart at
# most over 100 draws. An exception adds a cold symbol or two, so it can push its block across: up to 166 bytes
# beyond its own length for one in a later block (100 draws). In the first block, which is the planner's sample,
# the same step can make another predictor look smaller for the whole column, which then costs about that much
# in every block: up to 401 bytes on these five blocks. Keeping the smaller coder for the cold stream removes the
# step (61 bytes at most on the same draws) but changes sample prices and with them other plans; it is not done.
_COLD_CODER_STEP = 136


@pytest.mark.parametrize("where", ["first block", "later block"])
def test_one_exception_cost_over_many_draws(where):
    """The bound the writer really gives today for one value not of the form, over 30 draws of the integer form:
    its own cost and one step of the cold stream's coder, in its block (a later block) or in every block (the
    first block, where the planner may take another predictor)."""
    at = 17 if where == "first block" else 3 * BS + 5
    blocks = 1 if where == "later block" else -(-N // BS)
    for seed in range(30):
        vals = _ints(seed=seed)
        clean = _write(vals)
        v = list(vals)
        v[at] = "1e5"
        b = _write(v)
        assert aura.read(b)["s"].tolist() == v
        assert len(b) - len(clean) < _ONE_EXCEPTION + 3 + blocks * _COLD_CODER_STEP, (seed, len(b), len(clean))


@pytest.mark.parametrize("form", sorted(FORMS))
def test_every_later_value_misses(form):
    """The plan holds for the first block only: every later row is an exception, the data stays exact."""
    make, storage, _ = FORMS[form]
    vals = make(BS) + [f"row {k} of something else" for k in range(3 * BS)]
    w = aura.Writer(None, block_size=BS)
    for i in range(0, len(vals), 700):
        w.write({"s": pa.array(vals[i:i + 700])})
    b = w.finish()
    assert _col(b)["storage"] == storage
    assert aura.read(b)["s"].tolist() == vals
    assert pa.Table.from_batches(list(aura.scan(b, as_arrow=True)))["s"].to_pylist() == vals
    # the same rows as plain dictionary text: the exceptions cost about what the dictionary does
    d = aura.write_bytes({"s": pa.array(["~" + v for v in vals])}, block_size=BS)
    assert len(b) < 2 * len(d), (len(b), len(d))


def test_one_shot_and_streamed_writes_are_identical():
    t = {"i": _ints(), "u": _uuids(), "c": _clock()}
    for k in t:
        t[k][123] = "odd one"
        t[k][4000] = None
    # and 16-byte ids with a null: a block's null lane is there only when the block holds a null, however the
    # batches cut it (a block once got one when an earlier batch of it had a null)
    ids_rng = _rng("ids")
    ids = [ids_rng.bytes(16) for _ in range(N)]
    ids[4000] = None

    def tables(i, j):
        d = {k: pa.array(v[i:j], pa.string()) for k, v in t.items()}
        d["id"] = pa.array(ids[i:j], pa.binary(16))
        return d
    one = aura.write_bytes(tables(0, N), block_size=BS)
    for step in (1, 333, BS, 4999):
        w = aura.Writer(None, block_size=BS)
        for i in range(0, N, step):
            w.write(tables(i, i + step))
        assert w.finish() == one, step
    got = aura.read(one, as_arrow=True)
    assert {k: got[k].to_pylist() for k in t} == t


def test_exact_bytes_at_the_edges():
    ints = ["0", "-1", "9223372036854775807", "-9223372036854775808", "10", "-10", "123456789012345678"]
    ints += [str(x) for x in _rng("edges").integers(-2**63, 2**63 - 1, 300, dtype=np.int64)]
    ints += ["9223372036854775808", "-9223372036854775809", "00", "-", "٣"]  # beyond int64, not canonical, not ASCII
    b = _write(ints)
    assert _col(b)["storage"] == "int64" and aura.read(b)["s"].tolist() == ints
    # digits only: either case fits, the spelling is chosen by the letters
    uu = _uuids(300) + [f"{k:08d}-0000-0000-0000-{k:012d}" for k in range(20)] + [_uuids(1, seed=1)[0].upper()]
    b = _write(uu)
    assert _col(b)["storage"] == "bytes16" and aura.read(b)["s"].tolist() == uu
    up = _uuids(300, upper=True, seed=2)
    b = _write(up)
    assert aura.read(b)["s"].tolist() == up


def test_nulls_binary_and_fixed_width_columns():
    vals = _ints(3000)
    m = np.zeros(3000, bool)
    m[::7] = True
    arr = pa.array(vals, pa.string(), mask=m)
    big = pa.array(vals, pa.large_string(), mask=m)
    binv = pa.array([v.encode() for v in vals], pa.binary(), mask=m)
    cl = [c.encode() for c in _clock(3000)]
    cl[5] = b"09:30:00,000000000"
    fixed = pa.array(cl, pa.binary(len(cl[0])))
    t = pa.table({"a": arr, "b": big, "c": binv, "f": fixed})
    b = aura.write_bytes(t, block_size=BS)
    assert_tables_identical(aura.read(b, as_arrow=True), t)
    got = aura.read(b)
    assert got["c"].tolist() == [None if x else v.encode() for x, v in zip(m, vals)]
    assert list(got["f"]) == cl
    assert {c["name"]: c["storage"] for c in aura.info(b)["columns"]} == \
        {"a": "int64", "b": "int64", "c": "int64", "f": "int64"}


def test_low_cardinality_text_stays_a_dictionary():
    vals = [str(k % 10) for k in range(N)]
    b = _write(vals)
    assert _col(b)["storage"] == "str" and aura.read(b)["s"].tolist() == vals


def test_where_and_scan_on_text_forms():
    t = {"i": _ints(), "u": _uuids(), "c": _clock()}
    for k in t:
        t[k][77] = "odd"
        t[k][4321] = None
    b = aura.write_bytes({k: pa.array(v) for k, v in t.items()}, block_size=BS)
    for k, v in t.items():
        keys = [v[0], v[2500], "odd", "absent", v[2500] + "x"]
        got = aura.read(b, where={k: keys}, as_arrow=True)
        want = [x for x in v if x in keys]
        assert got[k].to_pylist() == want, k
        got = aura.read(b, where={k: [None, v[9]]}, as_arrow=True)
        assert got[k].to_pylist() == [x for x in v if x is None or x == v[9]], k
        sc = [x for blk in aura.scan(b, where={k: ["odd"]}, as_arrow=True) for x in blk[k].to_pylist()]
        assert sc == ["odd"], k
    assert aura.read(b, where={"u": [t["u"][3].upper()]}, as_arrow=True).num_rows == 0  # other spelling


# ------------------------------------------------------------------ hostile files

def _text_file(values: list) -> tuple[bytes, dict, dict]:
    b = aura.write_bytes({"s": pa.array(values)}, block_size=BS)
    c = capi.parse(b, 0)
    _, cols = capi.header_columns(c["header"], 1)
    return b, c, cols[0]


def _refused(c: dict) -> None:
    data = capi.build(c)
    assert capi.open_rc(data) == -4, "the reader opened a damaged text-form description"
    with pytest.raises(aura.AuraError):
        aura.read(data)


def test_damaged_text_form_descriptions_are_refused():
    clock = _clock(2000)
    b, c, col = _text_file(clock)
    h = c["header"]
    at = col["text_form"]
    assert h[at] == 2  # a template: width, layout, digit count, positions
    width = h[at + 1]
    nd_at = at + 2 + width
    nd = h[nd_at]
    pos = list(h[nd_at + 1:nd_at + 1 + nd])
    assert capi.open_rc(capi.build(c)) == 0 and pos == sorted(pos)

    def mutate(fn):
        m = dict(c, header=bytearray(h))
        fn(m["header"])
        return m
    # positions out of order, repeated, outside the width
    _refused(mutate(lambda x: x.__setitem__(slice(nd_at + 1, nd_at + 3), bytes([pos[1], pos[0]]))))
    _refused(mutate(lambda x: x.__setitem__(nd_at + 2, pos[0])))
    _refused(mutate(lambda x: x.__setitem__(nd_at + nd, width)))
    # a digit position whose layout byte is not '0'
    _refused(mutate(lambda x: x.__setitem__(at + 2 + pos[0], ord("7"))))
    # digit counts 0 and 19, widths 0 and 65 (the bytes that follow then no longer parse as the header)
    for v in (0, 19):
        _refused(mutate(lambda x, v=v: x.__setitem__(nd_at, v)))
    for v in (0, 65):
        _refused(mutate(lambda x, v=v: x.__setitem__(at + 1, v)))
    # an unknown form; a form on a column that is not text; a UUID spelling beyond 3
    _refused(mutate(lambda x: x.__setitem__(at, 4)))
    b2, c2, col2 = _text_file(_uuids(500))
    assert c2["header"][col2["text_form"]] == 3
    m = dict(c2, header=bytearray(c2["header"]))
    m["header"][col2["text_form"] + 1] = 4
    _refused(m)
    m = dict(c2, header=bytearray(c2["header"]))
    m["header"][col2["flags"]] &= ~0x20  # a text form without exceptions
    _refused(m)
    ib = aura.write_bytes({"v": np.arange(100, dtype=np.int64)})
    ci = capi.parse(ib, 0)
    _, cols = capi.header_columns(ci["header"], 1)
    m = dict(ci, header=bytearray(ci["header"]))
    m["header"][cols[0]["text_form"]] = 1  # integer text on an int64 column
    _refused(m)


def test_exception_ids_outside_the_dictionary_are_refused():
    vals = _ints(3000)
    vals[10] = "n/a"
    b, c, _ = _text_file(vals)
    clean, cc, _ = _text_file(_ints(3000))
    f = capi.File(b)
    assert capi.L.aura_file_str_count(f.f, 0) == 1
    f.close()
    m = dict(c, dicts=cc["dicts"])  # the record of an empty dictionary: the exception's id 0 is outside it
    data = capi.build(m)
    assert capi.open_rc(data) == 0  # the header and dictionary are well formed; the block is not
    with pytest.raises(aura.AuraError, match="not a valid Aura file|damaged"):
        aura.read(data)
    for blk in (aura.scan(data),):
        with pytest.raises(aura.AuraError):
            list(blk)
    f = capi.File(data)
    try:
        rc, _ = f.read({0: (np.int64, 3000, 0)})
        assert rc == -4  # AURA_ERR_CORRUPT
    finally:
        f.close()


def test_a_read_without_exception_words_is_refused_only_when_a_block_has_exceptions():
    vals = _ints(3000)
    vals[2900] = "n/a"  # in the third block
    b = aura.write_bytes({"s": pa.array(vals)}, block_size=BS)
    f = capi.File(b)
    try:
        rc, res = f.read({0: (np.int64, 2 * BS, 0)}, b0=0, b1=2)
        assert rc == 0 and res[0][0][:BS].tolist() == [int(v) for v in vals[:BS]]
        rc, _ = f.read({0: (np.int64, 3000, 0)})
        assert rc == -1  # AURA_ERR_ARGS: no buffer for the exception words
    finally:
        f.close()


def test_the_explicit_schema_writer_refuses_text_forms():
    S = capi.schema([dict(name="s", kind=0, flags=0x20)])
    S.columns[0].logical.type = 20  # STRING
    S.columns[0].text_form = 1
    rc, _, _ = capi.write(S, [])
    assert rc == -7  # AURA_ERR_SCHEMA


def test_an_empty_dictionary_is_one_byte():
    """A text-form column without exceptions (and an all-null text column) has an empty dictionary: its record
    is the count 0 alone (SPEC 8.2)."""
    for vals in (_ints(3000), [None] * 100):
        b = aura.write_bytes({"s": pa.array(vals, pa.string())})
        idx_off, dict_off = struct.unpack_from("<QQ", b, len(b) - 32)
        assert idx_off - dict_off == 1 and b[dict_off] == 0
        assert aura.read(b)["s"].tolist() == vals
