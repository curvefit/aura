"""Optional named attachments (docs/SPEC.md 3.8): raw, rANS, auto, multi-chunk, streaming, unknown codecs,
CRC verification, hostile trailer/directory bounds, and zero overhead when absent."""
from __future__ import annotations

import struct
import zlib

import numpy as np
import pytest

import aura


def _sample_table(n: int = 200) -> dict[str, np.ndarray]:
    return {
        "ts": np.arange(1_700_000_000_000, 1_700_000_000_000 + n * 100, 100, dtype=np.int64),
        "price": np.round(100.0 + (np.arange(n) % 17) * 0.25, 2),
        "qty": (np.arange(n, dtype=np.int64) % 9) + 1,
    }


def test_attachments_roundtrip_raw_rans_auto_and_empty(tmp_path) -> None:
    t = _sample_table()
    # Multi-chunk compressible payload (> 65536 bytes) + incompressible bytes + empty payload
    big = (b'{"ts":1700000000000,"side":"bid","px":"100.25","qty":"5"}\n' * 1500)
    rng = np.random.default_rng(7)
    noise = rng.bytes(1024)
    p = tmp_path / "att.aura"
    aura.write(p, t, attachments={
        "empty": (b"", "raw"),
        "empty_rans": (b"", "rans"),
        "meta.json": (b'{"v":1}', "raw"),
        "source.revert": (big, "rans"),
        "auto_comp": (big, "auto"),
        "auto_noise": (noise, "auto"),
    })
    # Normal table read skips attachments completely and returns exact data
    got = aura.read(p)
    for k in t:
        assert np.array_equal(got[k], t[k])

    atts = aura.attachments(p)
    by = {a["name"]: a for a in atts}
    assert set(by) == {"empty", "empty_rans", "meta.json", "source.revert", "auto_comp", "auto_noise"}
    assert by["empty"]["codec"] == "raw" and by["empty"]["stored_bytes"] == 0 and by["empty"]["raw_bytes"] == 0
    assert by["empty_rans"]["codec"] == "rans" and by["empty_rans"]["stored_bytes"] == 0
    assert by["meta.json"]["codec"] == "raw" and by["meta.json"]["stored_bytes"] == 7
    assert by["source.revert"]["codec"] == "rans" and by["source.revert"]["stored_bytes"] < len(big) // 2
    assert by["auto_comp"]["codec"] == "rans" and by["auto_comp"]["stored_bytes"] == by["source.revert"]["stored_bytes"]
    assert by["auto_noise"]["codec"] == "raw" and by["auto_noise"]["stored_bytes"] == len(noise)

    assert aura.read_attachment(p, "empty") == b""
    assert aura.read_attachment(p, "empty_rans") == b""
    assert aura.read_attachment(p, "meta.json") == b'{"v":1}'
    assert aura.read_attachment(p, "source.revert") == big
    assert aura.read_attachment(p, "auto_comp") == big
    assert aura.read_attachment(p, "auto_noise") == noise
    assert len(aura.read_attachment(p, "source.revert", raw=True)) == by["source.revert"]["stored_bytes"]

    inf = aura.info(p)
    assert "attachments" in inf and len(inf["attachments"]) == 6


def test_streaming_writer_add_attachment_after_batches() -> None:
    t1 = _sample_table(100)
    t2 = _sample_table(100)
    t2["ts"] = t2["ts"] + 10_000
    w = aura.Writer(None)
    w.write(t1)
    w.write(t2)
    # Attachments can be added AFTER writing all batches, right before finish()
    w.add_attachment("post.recipe", b"recipe-after-batches" * 50, codec="rans")
    data = w.finish()
    assert data is not None
    assert aura.read_attachment(data, "post.recipe") == b"recipe-after-batches" * 50
    back = aura.read(data)
    assert len(back["ts"]) == 200


def test_zero_attachments_has_zero_overhead_in_trailer() -> None:
    data = aura.write_bytes(_sample_table())
    # Trailer offset 24..28 is attach_dir_len == 0
    adir_len = struct.unpack_from("<I", data, len(data) - 8)[0]
    assert adir_len == 0
    assert aura.attachments(data) == []
    assert "attachments" not in aura.info(data)


def test_attachment_crc_mismatch_and_unknown_codec_skipped_by_normal_readers() -> None:
    data = bytearray(aura.write_bytes(_sample_table(), attachments={"payload": (b"abcdefghij" * 20, "raw")}))
    att = aura.attachments(bytes(data))[0]
    # Flip a byte inside the attachment payload: normal read still succeeds (never touches attachment bytes),
    # while reading the attachment with verify_crc=True raises AuraError (CRC mismatch).
    bad_crc = bytearray(data)
    bad_crc[att["offset"]] ^= 0xFF
    got = aura.read(bytes(bad_crc), verify_crc=True)
    assert len(got["ts"]) == 200
    with pytest.raises(aura.AuraError, match="CRC"):
        aura.read_attachment(bytes(bad_crc), "payload", verify_crc=True)
    assert len(aura.read_attachment(bytes(bad_crc), "payload", verify_crc=False)) == 200

    # Mutate codec byte in attachment directory to unknown codec 99 and recompute footer CRC:
    # normal reader must accept the file and read all rows; attachment_stored works; read_attachment refuses codec 99.
    foot_end = len(data) - 32
    idx_off, dict_off, nblocks, _fcrc, adir_len = struct.unpack_from("<QQIII", data, foot_end)
    adir_off = foot_end - adir_len
    # Entry 0: uv(1) + uv(7) + b"payload" + u8(codec)
    codec_pos = adir_off + 1 + 1 + len(b"payload")
    assert data[codec_pos] == 0
    data[codec_pos] = 99
    new_fcrc = zlib.crc32(data[dict_off:foot_end]) & 0xFFFFFFFF
    struct.pack_into("<I", data, foot_end + 20, new_fcrc)

    assert len(aura.read(bytes(data))["ts"]) == 200
    assert aura.attachments(bytes(data))[0]["codec"] == 99
    assert aura.read_attachment(bytes(data), "payload", raw=True) == b"abcdefghij" * 20
    with pytest.raises(aura.AuraError, match="unknown codec"):
        aura.read_attachment(bytes(data), "payload")


def test_attachment_validation_errors() -> None:
    t = _sample_table(20)
    with pytest.raises((ValueError, aura.AuraError)):
        aura.write_bytes(t, attachments={"": b"x"})
    with pytest.raises((ValueError, aura.AuraError)):
        aura.write_bytes(t, attachments={"a" * 64: b"x"})
    with pytest.raises((ValueError, aura.AuraError)):
        aura.write_bytes(t, attachments={"bad": (b"x", "lz99")})
    w = aura.Writer(None)
    w.add_attachment("dup", b"1")
    with pytest.raises((ValueError, aura.AuraError)):
        w.add_attachment("dup", b"2")
    w.close()
    data = aura.write_bytes(t)
    with pytest.raises(KeyError):
        aura.read_attachment(data, "missing")
