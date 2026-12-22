"""End-to-end tests for Tier 1, Tier 2, Tier 3 aura.port / aura.revert & Rust CLI interop."""

from __future__ import annotations

import gzip
import hashlib
import io
import subprocess
import zipfile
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
    expected_can = aura.canonical_content_hash(tbl).hex()
    assert rep["payload_sha256"] == expected_can
    assert aura.info(aura_path)["metadata"]["source.canonical_sha256"] == expected_can.encode()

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


def test_python_export_without_a_recorded_hash_is_not_verified(tmp_path: Path) -> None:
    plain = tmp_path / "plain.aura"
    aura.write(plain, pa.table({"ts": [1, 2], "x": [2.5, None]}))
    out = tmp_path / "out.parquet"
    assert aura.revert(plain, out, to="parquet")["verified"] is False
    assert pq.read_table(out).num_rows == 2


def test_cross_language_parquet_dictionaries_and_metadata(tmp_path: Path) -> None:
    aura_bin = Path(__file__).resolve().parents[2] / "target" / "release" / "aura"
    if not aura_bin.is_file():
        pytest.skip("Rust release CLI not built yet")
    n = 3000
    side = pa.array([None if i % 11 == 0 else ("bid", "ask")[i % 2] for i in range(n)])
    level = pa.DictionaryArray.from_arrays(pa.array([i % 3 for i in range(n)], pa.int32()), ["a", "b", "c"], ordered=True)
    tbl = pa.table(
        {"ts": pa.array(range(n), pa.timestamp("us", tz="UTC")), "side": side.dictionary_encode(), "level": level,
         "raw": side.cast(pa.binary()).dictionary_encode(), "x": [i * 0.5 for i in range(n)]},
        metadata={b"origin": b"synthetic", b"note": b'{"v": 1}'},
    )
    src = tmp_path / "src.parquet"
    pq.write_table(tbl, src, row_group_size=700)
    want = pq.read_table(src)
    rust_aura, py_aura = tmp_path / "rust.aura", tmp_path / "py.aura"
    r = subprocess.run([str(aura_bin), "port", str(src), str(rust_aura)], capture_output=True, text=True)
    if "--features parquet" in r.stderr:
        pytest.skip("Rust release CLI built without the parquet feature")
    assert r.returncode == 0, r.stderr
    rep = aura.port(src, py_aura)
    assert rep["payload_sha256"] in r.stdout  # one hash in both languages
    rust_back, py_back = tmp_path / "rust.parquet", tmp_path / "py.parquet"
    subprocess.run([str(aura_bin), "revert", str(py_aura), str(rust_back), "--to", "parquet"], check=True)
    assert aura.revert(rust_aura, py_back, to="parquet")["verified"]
    for back in (rust_back, py_back):
        got = pq.read_table(back)
        assert got.schema.equals(want.schema, check_metadata=True)
        assert got.equals(want)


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
