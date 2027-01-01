"""End-to-end tests for Tier 1, Tier 2, Tier 3 aura.port / aura.revert & Rust CLI interop."""

from __future__ import annotations

import gzip
import hashlib
import importlib
import io
import os
import subprocess
import zipfile
from decimal import Decimal
from pathlib import Path

import pyarrow as pa
import pyarrow.parquet as pq
import pytest

import aura


def test_python_tier1_csv_and_tsv_byte_exact(tmp_path: Path) -> None:
    raw = (
        b"\xef\xbb\xbfts,symbol,price,qty,side\r\n"
        b"1000,BTCUSDT,42150.50,0.01500,true\r\n"
        b"1001,BTCUSDT,42151.00,1e-5,false\r\n"
        b'1002,"ETH,USD",,0.25000,True'
    )
    src = tmp_path / "trades.csv"
    src.write_bytes(raw)
    out = tmp_path / "trades.aura"
    rep = aura.port(src, out)
    assert rep["verified"]
    assert rep["payload_sha256"] == hashlib.sha256(raw).hexdigest()

    restored = tmp_path / "restored.csv"
    rrep = aura.revert(out, restored)
    assert rrep["verified"]
    assert restored.read_bytes() == raw

    # Verify table is normally readable without touching attachment
    tbl = aura.read(out, as_arrow=True)
    assert tbl.num_rows == 3
    assert tbl.column("symbol").to_pylist() == ["BTCUSDT", "BTCUSDT", "ETH,USD"]


def test_python_tier2_arrow_ipc_file_and_stream_byte_exact(tmp_path: Path) -> None:
    tbl = pa.table(
        {
            "ts": pa.array([1704067200000000000 + i * 1000 for i in range(64)], type=pa.timestamp("ns", tz="UTC")),
            "i8": pa.array([i - 32 if i % 7 else None for i in range(64)], type=pa.int8()),
            "u32": pa.array([i * 10 for i in range(64)], type=pa.uint32()),
            "f32": pa.array([float(i) * 0.5 for i in range(64)], type=pa.float32()),
            "f64": pa.array([42150.0 + i * 0.25 if i % 5 else None for i in range(64)], type=pa.float64()),
            "flag": pa.array([bool(i % 2) if i % 9 else None for i in range(64)], type=pa.bool_()),
            "sym": pa.array([f"SYM{i % 4}" if i % 11 else None for i in range(64)], type=pa.string()),
            "raw": pa.array([bytes([i & 0xFF, 0xAA, 0xBB]) for i in range(64)], type=pa.binary()),
        }
    )

    # 1. Arrow IPC File format (2 batches)
    buf_file = pa.BufferOutputStream()
    with pa.ipc.new_file(buf_file, tbl.schema) as w:
        w.write_table(tbl.slice(0, 30))
        w.write_table(tbl.slice(30, 34))
    ipc_file_bytes = buf_file.getvalue().to_pybytes()

    aura_f = tmp_path / "ipc_file.aura"
    rep_f = aura.port(ipc_file_bytes, aura_f, name_hint="data.arrow")
    assert rep_f["source_kind"] == "arrow-ipc"
    assert rep_f["verified"]
    restored_f = tmp_path / "restored.arrow"
    rrep_f = aura.revert(aura_f, restored_f)
    assert rrep_f["verified"]
    assert restored_f.read_bytes() == ipc_file_bytes

    # 2. Arrow IPC Stream format (2 batches)
    buf_stream = pa.BufferOutputStream()
    with pa.ipc.new_stream(buf_stream, tbl.schema) as w:
        w.write_table(tbl.slice(0, 25))
        w.write_table(tbl.slice(25, 39))
    ipc_stream_bytes = buf_stream.getvalue().to_pybytes()

    aura_s = tmp_path / "ipc_stream.aura"
    rep_s = aura.port(ipc_stream_bytes, aura_s, name_hint="stream.ipc")
    assert rep_s["source_kind"] == "arrow-ipc"
    assert rep_s["verified"]
    restored_s = tmp_path / "restored.ipc"
    aura.revert(aura_s, restored_s)
    assert restored_s.read_bytes() == ipc_stream_bytes


def test_python_tier3_compressed_gz_zst_zip(tmp_path: Path) -> None:
    csv = b"ts,price,qty\n100,10.50,1\n200,10.75,2\n300,11.00,3\n"
    inner_sha = hashlib.sha256(csv).hexdigest()

    # .csv.gz
    gz_path = tmp_path / "feed.csv.gz"
    gz_bytes = gzip.compress(csv)
    gz_path.write_bytes(gz_bytes)
    out_gz = tmp_path / "feed_gz.aura"
    rep = aura.port(gz_path, out_gz)
    assert rep["outer_kind"] == "gzip"
    assert rep["payload_sha256"] == inner_sha
    assert rep["outer_sha256"] == hashlib.sha256(gz_bytes).hexdigest()
    assert rep["inner_name"] == "feed.csv"
    assert aura.info(out_gz)["metadata"]["source.outer_sha256"] == hashlib.sha256(gz_bytes).hexdigest().encode()
    rev = aura.revert(out_gz)
    assert rev["verified"] and rev["bytes"] == csv

    # .csv.zst (Python 3.14 stdlib compression.zstd)
    try:
        from compression import zstd as std_zstd
        zst_bytes = std_zstd.compress(csv)
    except ImportError:
        pytest.skip("no zstd compressor in Python environment")
    zst_path = tmp_path / "feed.csv.zst"
    zst_path.write_bytes(zst_bytes)
    out_zst = tmp_path / "feed_zst.aura"
    rep_z = aura.port(zst_path, out_zst)
    assert rep_z["outer_kind"] == "zstd"
    assert rep_z["outer_sha256"] == hashlib.sha256(zst_bytes).hexdigest()
    assert aura.revert(out_zst)["bytes"] == csv

    # .zip
    zip_path = tmp_path / "feed.zip"
    with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("nested/feed.csv", csv)
    out_zip = tmp_path / "feed_zip.aura"
    rep_zip = aura.port(zip_path, out_zip)
    assert rep_zip["outer_kind"] == "zip"
    assert rep_zip["inner_name"] == "nested/feed.csv"
    assert aura.revert(out_zip)["bytes"] == csv


def test_python_tier3_parquet_lossless_schema_and_metadata(tmp_path: Path) -> None:
    schema = pa.schema(
        [
            pa.field("ts", pa.timestamp("ns", tz="UTC"), nullable=False, metadata={b"unit": b"ns", b"clock": b"ptp"}),
            pa.field("price", pa.float64(), nullable=True, metadata={b"venue": b"CME"}),
            pa.field("qty", pa.int64(), nullable=False),
            pa.field("sym", pa.string(), nullable=True),
        ],
        metadata={b"dataset": b"GLBX.MDP3", b"producer": b"aura-test"},
    )
    tbl = pa.table(
        {
            "ts": pa.array([1704067200000000000 + i * 500 for i in range(100)], type=pa.timestamp("ns", tz="UTC")),
            "price": pa.array([4500.25 + i * 0.25 if i % 10 else None for i in range(100)], type=pa.float64()),
            "qty": pa.array([i + 1 for i in range(100)], type=pa.int64()),
            "sym": pa.array(["ESH4" if i % 2 == 0 else "NQH4" for i in range(100)], type=pa.string()),
        },
        schema=schema,
    )
    pq_path = tmp_path / "quotes.parquet"
    pq.write_table(tbl, pq_path)

    aura_path = tmp_path / "quotes.aura"
    rep = aura.port(pq_path, aura_path)
    assert rep["verified"]
    expected_can = aura.content_hash(tbl).hex()
    assert rep["payload_sha256"] == expected_can
    assert aura.info(aura_path)["metadata"]["source.acan2_sha256"] == expected_can.encode()

    # Revert without --to on columnar source fails cleanly with guidance
    with pytest.raises(ValueError, match="to='parquet'"):
        aura.revert(aura_path)

    out_pq = tmp_path / "restored.parquet"
    rrep = aura.revert(aura_path, out_pq, to="parquet")
    assert rrep["verified"]
    assert rrep["sha256"] == expected_can
    got = pq.read_table(out_pq)
    assert got.schema.equals(schema, check_metadata=True)
    assert got.equals(tbl)


def test_python_reverts_files_of_version_1(tmp_path: Path) -> None:
    """A file whose `source.revert` holds the older hash, ACAN1; a version this package does not know is refused."""
    here = Path(__file__).resolve().parent
    places = [d / "ported-parquet-b5d1695.aura" for d in (here / "data", here.parents[1] / "tests" / "data")]
    old = next((p for p in places if p.is_file()), None)
    if old is None:
        pytest.skip("tests/data/ not found (CI copies it beside the tests)")
    rep = aura.revert(old, tmp_path / "back.parquet", to="parquet")
    assert rep["verified"] and rep["sha256"].encode() == aura.info(old)["metadata"]["source.canonical_sha256"]
    table = pq.read_table(tmp_path / "back.parquet")
    assert rep["sha256"] == aura.canonical_content_hash(table).hex() != aura.content_hash(table).hex()
    said = aura.read_attachment(old, "source.revert")
    newer = tmp_path / "newer.aura"
    aura.write(newer, table, attachments={"source.revert": said[:4] + b"\x02" + said[5:]})
    with pytest.raises(ValueError, match="unsupported source.revert version 2"):
        aura.revert(newer, to="parquet")


def test_older_releases_meet_a_notice_in_the_recipe_they_know(tmp_path: Path) -> None:
    """They take the attachment for version 1, and the one type in its schema has the notice as a name."""
    src, out = tmp_path / "t.parquet", tmp_path / "t.aura"
    pq.write_table(pa.table({"ts": [1, 2], "x": [2.5, None]}), src)
    aura.port(src, out)
    port_mod = importlib.import_module("aura.port")  # aura.port is the function
    env = port_mod._decode_envelope(aura.read_attachment(out, "source.revert"))
    _, pos = port_mod._read_bytes(memoryview(env["recipe"]), 0)
    ipc, end = port_mod._read_bytes(memoryview(env["recipe"]), pos + 40)
    assert end == len(env["recipe"])
    schema = pa.ipc.open_stream(ipc).schema
    assert len(schema) == 1 and "revert this file with that one" in str(schema.field(0).type)


def test_a_file_is_not_replaced_by_its_own_port(tmp_path: Path) -> None:
    src = tmp_path / "t.parquet"
    pq.write_table(pa.table({"ts": [1, 2]}), src)
    before = src.read_bytes()
    with pytest.raises(ValueError, match="is the input itself"):
        aura.port(src, src)
    aura.port(src, tmp_path / "t.aura")
    with pytest.raises(ValueError, match="is the input itself"):
        aura.revert(tmp_path / "t.aura", str(tmp_path / "t.aura"), to="parquet")
    assert src.read_bytes() == before


def test_python_export_without_a_recorded_hash_is_not_verified(tmp_path: Path) -> None:
    plain = tmp_path / "plain.aura"
    aura.write(plain, pa.table({"ts": [1, 2], "x": [2.5, None]}))
    out = tmp_path / "out.parquet"
    assert aura.revert(plain, out, to="parquet")["verified"] is False
    assert pq.read_table(out).num_rows == 2


def _parquet_cli() -> str:
    """The Rust CLI with the parquet feature. A run that must have it sets AURA_EXPECT_CLI: no skipping there."""
    aura_bin = Path(__file__).resolve().parents[2] / "target" / "release" / "aura"
    why = "Rust release CLI not built yet"
    if aura_bin.is_file():
        why = "Rust release CLI built without the parquet feature"
        probe = Path(aura_bin).with_name("probe.parquet")
        pq.write_table(pa.table({"a": [1]}), probe)
        r = subprocess.run([str(aura_bin), "port", str(probe), str(probe) + ".aura"], capture_output=True, text=True)
        probe.unlink()
        if r.returncode == 0:
            Path(str(probe) + ".aura").unlink()
            return str(aura_bin)
    assert not os.environ.get("AURA_EXPECT_CLI"), why
    pytest.skip(why)


def _values(n: int, typ: pa.DataType) -> pa.Array:
    return pa.array([None if i % 5 == 2 else i for i in range(n)], pa.int64()).cast(typ)


def _uuids(n: int) -> pa.Array:
    return pa.array([None if i % 5 == 2 else i.to_bytes(16, "big") for i in range(n)], pa.uuid())


_TEXT = pa.array([None if i % 5 == 2 else str(i % 4) for i in range(40)])
_COLUMNS = {
    "seconds with a zone": lambda: _values(40, pa.timestamp("s", "Europe/Berlin")),
    "nanoseconds with a zone": lambda: _values(40, pa.timestamp("ns", "UTC")),
    "duration": lambda: _values(40, pa.duration("us")),
    "date64": lambda: pa.array(range(40), pa.date32()).cast(pa.date64()),
    "null": lambda: pa.nulls(40),
    "uuid": lambda: _uuids(40),
    "dictionary": lambda: _TEXT.dictionary_encode(),
    "ordered dictionary": lambda: pa.DictionaryArray.from_arrays(
        pa.array([i % 3 for i in range(40)], pa.int32()), ["a", "b", "c"], ordered=True),
    "dictionary of binary": lambda: _TEXT.cast(pa.binary()).dictionary_encode(),
    "dictionary of large text": lambda: _TEXT.cast(pa.large_string()).dictionary_encode(),
    "dictionary of large binary": lambda: _TEXT.cast(pa.large_binary()).dictionary_encode(),
    "dictionary of numbers": lambda: _values(40, pa.int64()).dictionary_encode(),
    "dictionary of date64": lambda: pa.array(range(40), pa.date32()).cast(pa.date64()).dictionary_encode(),
    "dictionary of nanoseconds": lambda: _values(40, pa.timestamp("ns", "UTC")).dictionary_encode(),
    "dictionary of times in a zone": lambda: _values(40, pa.timestamp("ms", "Europe/Berlin")).dictionary_encode(),
    "dictionary of durations": lambda: _values(40, pa.duration("ms")).dictionary_encode(),
}


@pytest.mark.parametrize("name", _COLUMNS)
@pytest.mark.parametrize("options", [{}, {"store_schema": False}, {"use_deprecated_int96_timestamps": True}],
                         ids=["schema", "no schema", "int96"])
def test_cross_language_parquet(tmp_path: Path, name: str, options: dict) -> None:
    """Both languages port to one hash, revert each other's files, and give back what pyarrow reads of the source."""
    cli = _parquet_cli()
    if name == "uuid" and not hasattr(pa, "uuid"):
        pytest.skip("a pyarrow without uuid")
    col = _COLUMNS[name]()
    tbl = pa.table({"ts": pa.array(range(40), pa.timestamp("us", tz="UTC")), "c": col, "x": [i * 0.5 for i in range(40)]},
                   metadata={b"origin": b"synthetic", b"note": b'{"v": 1}'})
    src = tmp_path / "src.parquet"
    pq.write_table(tbl, src, row_group_size=15, **options)
    want = pq.read_table(src)
    rust_aura, py_aura = tmp_path / "rust.aura", tmp_path / "py.aura"
    r = subprocess.run([cli, "port", str(src), str(rust_aura)], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    assert aura.port(src, py_aura)["payload_sha256"] == aura.content_hash(src).hex()
    assert aura.content_hash(src).hex() in r.stdout
    for ported in (rust_aura, py_aura):
        rust_back, py_back = tmp_path / "rust.parquet", tmp_path / "py.parquet"
        r = subprocess.run([cli, "revert", str(ported), str(rust_back), "--to", "parquet"], capture_output=True, text=True)
        assert "verified=true" in r.stdout, r.stderr
        assert aura.revert(ported, py_back, to="parquet")["verified"]
        for back in (rust_back, py_back):
            got = pq.read_table(back)
            assert got.schema.equals(want.schema, check_metadata=True)
            assert got.equals(want)


@pytest.mark.parametrize("name", _COLUMNS)
@pytest.mark.parametrize("options", [{}, {"store_schema": False}, {"use_deprecated_int96_timestamps": True}],
                         ids=["schema", "no schema", "int96"])
def test_cli_list_items_have_the_types_of_columns(tmp_path: Path, name: str, options: dict) -> None:
    """What pyarrow makes of a type in a column it makes of it in a list, and in a struct in a list: so does the port."""
    cli = _parquet_cli()
    if name == "uuid" and not hasattr(pa, "uuid"):
        pytest.skip("a pyarrow without uuid")
    col = _COLUMNS[name]()
    ends = [min(k * (k + 1) // 2, 40) for k in range(10)]  # an empty list too
    structs = pa.StructArray.from_arrays([col, pa.array(range(40))], names=["v", "n"])
    src, out, back = tmp_path / "src.parquet", tmp_path / "out.aura", tmp_path / "back.parquet"
    pq.write_table(pa.table({"v": pa.ListArray.from_arrays([0, *ends], col),
                             "s": pa.ListArray.from_arrays([0, *ends], structs)}), src, row_group_size=7, **options)
    r = subprocess.run([cli, "port", str(src), str(out)], capture_output=True, text=True)
    assert "verified=true" in r.stdout, r.stderr
    assert aura.content_hash(src).hex() in r.stdout  # both languages, two Parquet readers
    r = subprocess.run([cli, "revert", str(out), str(back), "--to", "parquet"], capture_output=True, text=True)
    assert "verified=true" in r.stdout, r.stderr
    got, want = pq.read_table(back), pq.read_table(src)
    assert got.schema.equals(want.schema, check_metadata=True)
    if not got.equals(want):
        assert "dictionary" in name  # pyarrow compares the entries of dictionaries in a list, not the rows
        assert got.to_pylist() == want.to_pylist()


@pytest.mark.parametrize("lists", [False, True])
def test_cli_puts_footer_keys_back_in_the_footer(tmp_path: Path, lists: bool) -> None:
    cli = _parquet_cli()
    src, out, back = tmp_path / "src.parquet", tmp_path / "out.aura", tmp_path / "back.parquet"
    tbl = pa.table({"a": [1, 2], **({"l": [[1], []]} if lists else {})}, metadata={"both": "1"})
    with pq.ParquetWriter(src, tbl.schema) as w:
        w.write_table(tbl)
        w.add_key_value_metadata({"footer": "2"})
    subprocess.run([cli, "port", str(src), str(out)], check=True)
    subprocess.run([cli, "revert", str(out), str(back), "--to", "parquet"], check=True)
    assert pq.read_schema(src).metadata == {b"both": b"1"}  # all that Arrow says of the source
    assert pq.read_table(back).schema.equals(pq.read_table(src).schema, check_metadata=True)
    assert pq.ParquetFile(back).metadata.metadata[b"footer"] == b"2"
    assert aura.content_hash(back) == aura.content_hash(src) != aura.content_hash(pq.read_table(src))
    assert aura.content_hash(src).hex().encode() == aura.info(out)["metadata"]["source.acan2_sha256"]
    if not lists:  # the Python revert takes the file too, and has the keys in both places
        assert aura.revert(out, back, to="parquet")["verified"]
        assert pq.read_schema(back).metadata == {b"both": b"1", b"footer": b"2"}


def test_cli_reverts_a_very_long_value_for_pyarrow(tmp_path: Path) -> None:
    """The largest value of a page was in its header too, and pyarrow reads page headers of up to 16 MiB: it could not
    open what `verified=true` was printed for. Columns of short values keep their statistics."""
    cli = _parquet_cli()
    long = b"0123456789abcdef" * (20 << 16)
    table = pa.table({"i": [1, 2, 3], "s": ["a", None, "c"], "b": pa.array([b"abc", long, b"xy"], pa.binary()),
                      "l": pa.array([["a"], [long.decode(), None], []], pa.list_(pa.string()))})
    src, out, back = (str(tmp_path / n) for n in ("a.parquet", "a.aura", "b.parquet"))
    for cols in (["i", "s", "b"], ["i", "s", "b", "l"]):
        t = table.select(cols)
        pq.write_table(t, src, use_dictionary=False)
        subprocess.run([cli, "port", src, out, "--no-ts"], check=True, capture_output=True)
        r = subprocess.run([cli, "revert", out, back, "--to", "parquet"], check=True, capture_output=True, text=True)
        assert "verified=true" in r.stdout
        assert pq.read_table(back).equals(pq.read_table(src), check_metadata=True)
        group = pq.ParquetFile(back).metadata.row_group(0)
        assert [group.column(c).is_stats_set for c in range(len(cols))] == [True, True, False, False][: len(cols)]


@pytest.mark.parametrize("name", ["decimal32", "decimal64", "string_view", "list of lists"])
def test_cli_refuses_parquet_types_it_does_not_know(tmp_path: Path, name: str) -> None:
    cli = _parquet_cli()
    if name.startswith("decimal"):
        if not hasattr(pa, name):
            pytest.skip(f"a pyarrow without {name}")
        col = pa.array([Decimal(1), None], getattr(pa, name)(7, 0))
    else:
        col = pa.array(["a", "b"], pa.string_view()) if name == "string_view" else pa.array([[[1]], [[2]]])
    src = tmp_path / "src.parquet"
    pq.write_table(pa.table({"c": col}), src)
    r = subprocess.run([cli, "port", str(src), str(tmp_path / "out.aura")], capture_output=True, text=True)
    assert r.returncode == 1 and r.stderr.startswith("error: column 'c'"), r.stderr
    assert [p.name for p in tmp_path.iterdir()] == ["src.parquet"]


def test_cross_language_rust_python_interop(tmp_path: Path) -> None:
    import sys
    repo = Path(__file__).resolve().parents[2]
    aura_bin = repo / "target" / "release" / ("aura.exe" if sys.platform == "win32" else "aura")
    if not aura_bin.is_file():
        pytest.skip("Rust release CLI not built yet")

    # 1. Rust CLI ports CSV -> Python reverts & verifies SHA-256!
    csv_raw = b"ts,sym,px,qty\n100,BTC,42000.50,1.25\n101,BTC,42001.00,0.50\n"
    src_csv = tmp_path / "in.csv"
    src_csv.write_bytes(csv_raw)
    rust_aura = tmp_path / "from_rust.aura"
    subprocess.run([str(aura_bin), "port", str(src_csv), str(rust_aura)], check=True)
    py_rev = aura.revert(rust_aura)
    assert py_rev["verified"]
    assert py_rev["bytes"] == csv_raw

    # 2. Python ports Arrow IPC -> Rust CLI reverts & verifies SHA-256!
    tbl = pa.table({"ts": pa.array([10, 20, 30], type=pa.int64()), "val": pa.array([1.5, None, 3.5], type=pa.float64()), "s": pa.array(["a", "bb", None], type=pa.string())})
    buf = pa.BufferOutputStream()
    with pa.ipc.new_file(buf, tbl.schema) as w:
        w.write_table(tbl)
    ipc_bytes = buf.getvalue().to_pybytes()
    py_aura = tmp_path / "from_py_ipc.aura"
    aura.port(ipc_bytes, py_aura, name_hint="x.arrow")
    rust_rev = tmp_path / "rust_reverted.arrow"
    subprocess.run([str(aura_bin), "revert", str(py_aura), str(rust_rev)], check=True)
    assert rust_rev.read_bytes() == ipc_bytes

    # 3. Rust CLI ports Arrow IPC directly -> Python reverts & verifies SHA-256!
    src_ipc = tmp_path / "src.arrow"
    src_ipc.write_bytes(ipc_bytes)
    rust_ipc_aura = tmp_path / "rust_ipc.aura"
    subprocess.run([str(aura_bin), "port", str(src_ipc), str(rust_ipc_aura)], check=True)
    py_ipc_rev = aura.revert(rust_ipc_aura)
    assert py_ipc_rev["verified"]
    assert py_ipc_rev["bytes"] == ipc_bytes


def test_list_columns_are_left_to_the_command_line(tmp_path: Path) -> None:
    src = tmp_path / "lists.parquet"
    pq.write_table(pa.table({"id": [1, 2], "items": [[1, None], []]}), src)
    with pytest.raises(NotImplementedError, match="'items' is list.*aura port"):
        aura.port(src, tmp_path / "no.aura")
    aura_bin = _parquet_cli()
    out, back = tmp_path / "lists.aura", tmp_path / "rust.parquet"
    subprocess.run([aura_bin, "port", str(src), str(out)], check=True)
    with pytest.raises(NotImplementedError, match="aura revert"):
        aura.revert(out, tmp_path / "back.parquet", to="parquet")
    subprocess.run([aura_bin, "revert", str(out), str(back), "--to", "parquet"], check=True)
    assert pq.read_table(back).equals(pq.read_table(src))
