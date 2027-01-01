"""One-shot `aura.port()` and byte-exact `aura.revert()` with SHA-256 verification.

Implements the exact binary `source.revert` attachment format documented in
`docs/port-revert.md` (wire-compatible with the Rust `aura port` / `aura revert` CLI).
"""

from __future__ import annotations

import gzip
import hashlib
import io
import json
import math
import os
import struct
import zipfile
from pathlib import Path
from typing import Any

import numpy as np

REVERT_ATTACHMENT = "source.revert"
_SRVT_MAGIC = b"SRVT"
_SRVT_VERSION = 1
_FLAG_HAS_OUTER = 0x01
_FLAG_CANONICAL_ONLY = 0x02
_NOTICE = "ported by a later release of aura: revert this file with that one"

KIND_CSV = 1
KIND_JSON_FLAT = 2
KIND_JSON_BOOK = 3
KIND_DBN = 4
KIND_ARROW_IPC = 5
KIND_COLUMNAR = 6

OUTER_NONE = 0
OUTER_GZIP = 1
OUTER_ZSTD = 2
OUTER_ZIP = 3

_KIND_LABELS = {
    KIND_CSV: "csv",
    KIND_JSON_FLAT: "ndjson",
    KIND_JSON_BOOK: "book-ndjson",
    KIND_DBN: "dbn",
    KIND_ARROW_IPC: "arrow-ipc",
    KIND_COLUMNAR: "columnar",
}
_OUTER_LABELS = {OUTER_GZIP: "gzip", OUTER_ZSTD: "zstd", OUTER_ZIP: "zip"}


def _zstd_decompress(raw: bytes) -> bytes:
    try:
        from compression import zstd as _std_zstd  # Python 3.14+
        return _std_zstd.decompress(raw)
    except ImportError:
        pass
    try:
        import zstandard  # type: ignore
        return zstandard.ZstdDecompressor().stream_reader(io.BytesIO(raw)).read()
    except ImportError:
        raise RuntimeError(
            "zstd decompression requires Python 3.14+ (compression.zstd) or `pip install zstandard`"
        ) from None


def _write_uv(out: bytearray, v: int) -> None:
    while True:
        b = v & 0x7F
        v >>= 7
        if v:
            b |= 0x80
        out.append(b)
        if not v:
            break


def _read_uv(buf: memoryview, pos: int) -> tuple[int, int]:
    v = 0
    shift = 0
    n = len(buf)
    while True:
        if pos >= n:
            raise ValueError("truncated varint in source.revert")
        b = buf[pos]
        pos += 1
        v |= (b & 0x7F) << shift
        if not (b & 0x80):
            return v, pos
        shift += 7


def _write_bytes(out: bytearray, b: bytes) -> None:
    _write_uv(out, len(b))
    out.extend(b)


def _read_bytes(buf: memoryview, pos: int) -> tuple[bytes, int]:
    ln, pos = _read_uv(buf, pos)
    if pos + ln > len(buf):
        raise ValueError("truncated byte slice in source.revert")
    return bytes(buf[pos : pos + ln]), pos + ln


def _encode_envelope(
    *,
    source_kind: int,
    outer_kind: int,
    canonical_only: bool,
    payload_sha256: bytes,
    payload_bytes: int,
    outer_sha256: bytes | None,
    outer_bytes: int | None,
    inner_name: str | None,
    recipe: bytes,
    exceptions: bytes,
) -> bytes:
    out = bytearray()
    out.extend(_SRVT_MAGIC)
    out.append(_SRVT_VERSION)
    out.append(source_kind)
    out.append(outer_kind)
    flags = (
        (_FLAG_HAS_OUTER if outer_kind != OUTER_NONE else 0)
        | (_FLAG_CANONICAL_ONLY if canonical_only else 0)
    )
    out.append(flags)
    out.extend(payload_sha256)
    out.extend(struct.pack("<Q", payload_bytes))
    if flags & _FLAG_HAS_OUTER:
        out.extend(outer_sha256 or (b"\x00" * 32))
        out.extend(struct.pack("<Q", outer_bytes or 0))
        _write_bytes(out, (inner_name or "").encode("utf-8"))
    _write_bytes(out, recipe)
    _write_bytes(out, exceptions)
    return bytes(out)


def _decode_envelope(data: bytes) -> dict[str, Any]:
    mv = memoryview(data)
    if len(mv) < 48 or bytes(mv[:4]) != _SRVT_MAGIC:
        raise ValueError("invalid source.revert magic")
    if mv[4] != _SRVT_VERSION:
        raise ValueError(f"unsupported source.revert version {mv[4]}")
    source_kind, outer_kind, flags = mv[5], mv[6], mv[7]
    payload_sha256 = bytes(mv[8:40])
    payload_bytes = struct.unpack_from("<Q", mv, 40)[0]
    pos = 48
    outer_sha256 = None
    outer_bytes = None
    inner_name = None
    if flags & _FLAG_HAS_OUTER:
        outer_sha256 = bytes(mv[pos : pos + 32])
        pos += 32
        outer_bytes = struct.unpack_from("<Q", mv, pos)[0]
        pos += 8
        inb, pos = _read_bytes(mv, pos)
        inner_name = inb.decode("utf-8") or None
    recipe, pos = _read_bytes(mv, pos)
    exceptions, pos = _read_bytes(mv, pos)
    if pos != len(mv):
        raise ValueError("trailing bytes in source.revert")
    return {
        "source_kind": source_kind,
        "outer_kind": outer_kind,
        "canonical_only": bool(flags & _FLAG_CANONICAL_ONLY),
        "payload_sha256": payload_sha256,
        "payload_bytes": payload_bytes,
        "outer_sha256": outer_sha256,
        "outer_bytes": outer_bytes,
        "inner_name": inner_name,
        "recipe": recipe,
        "exceptions": exceptions,
    }


def _unwrap_outer(raw: bytes, name_hint: str | None, entry: str | None) -> dict[str, Any]:
    low = (name_hint or "").lower()
    if raw[:2] == b"\x1f\x8b" or low.endswith(".gz"):
        base = os.path.basename(name_hint or "")
        inner = base[:-3] if base.lower().endswith(".gz") else base or None
        return {
            "outer_kind": OUTER_GZIP,
            "outer_sha256": hashlib.sha256(raw).digest(),
            "outer_bytes": len(raw),
            "inner_name": inner,
            "payload": gzip.decompress(raw),
        }
    if raw[:4] == b"\x28\xb5\x2f\xfd" or low.endswith((".zst", ".zstd")):
        base = os.path.basename(name_hint or "")
        inner = base[:-4] if base.lower().endswith(".zst") else (base[:-5] if base.lower().endswith(".zstd") else base or None)
        return {
            "outer_kind": OUTER_ZSTD,
            "outer_sha256": hashlib.sha256(raw).digest(),
            "outer_bytes": len(raw),
            "inner_name": inner,
            "payload": _zstd_decompress(raw),
        }
    if raw[:4] == b"PK\x03\x04" or low.endswith(".zip"):
        with zipfile.ZipFile(io.BytesIO(raw), "r") as zf:
            names = [n for n in zf.namelist() if not n.endswith("/")]
            if entry is not None:
                if entry not in names:
                    raise ValueError(f"zip archive does not contain entry {entry!r}")
                chosen = entry
            elif len(names) == 1:
                chosen = names[0]
            elif not names:
                raise ValueError("zip archive has no files")
            else:
                raise ValueError(f"zip archive has {len(names)} entries ({', '.join(names[:6])}); specify entry=")
            payload = zf.read(chosen)
        return {
            "outer_kind": OUTER_ZIP,
            "outer_sha256": hashlib.sha256(raw).digest(),
            "outer_bytes": len(raw),
            "inner_name": chosen,
            "payload": payload,
        }
    return {
        "outer_kind": OUTER_NONE,
        "outer_sha256": None,
        "outer_bytes": None,
        "inner_name": os.path.basename(name_hint) if name_hint else None,
        "payload": raw,
    }


def _fmt_float_fixed(v: float, dec: int) -> str:
    if not math.isfinite(v):
        return str(v)
    return f"{v:.{dec}f}"


def _fmt_float_trimmed(v: float, max_dec: int, keep_dot0: bool) -> str:
    if not math.isfinite(v):
        return str(v)
    s = f"{v:.{max_dec}f}"
    if max_dec > 0 and "." in s:
        s = s.rstrip("0")
        if s.endswith("."):
            s = s + "0" if keep_dot0 else s[:-1]
    return s


def _infer_float_fmt(samples: list[tuple[bytes, float]]) -> tuple[int, int, int]:
    if not samples:
        return (4, 0, 0)
    dec_counts = [0] * 19
    max_dec = 0
    dot0_yes = dot0_no = 0
    sub = samples[:4096]
    for raw, _ in sub:
        s = raw.decode("utf-8", errors="ignore")
        if "e" not in s and "E" not in s:
            if "." in s:
                frac = len(s) - s.index(".") - 1
                if frac <= 18:
                    dec_counts[frac] += 1
                    max_dec = max(max_dec, frac)
                    if s.endswith(".0"):
                        dot0_yes += 1
            else:
                dec_counts[0] += 1
                dot0_no += 1
    best_d = max(range(19), key=lambda d: dec_counts[d])
    kd = 1 if dot0_yes > dot0_no else 0
    cands = [(2, best_d, 0), (3, min(max_dec, 15), kd), (3, min(max_dec, 15), 1 - kd), (4, 0, 0)]
    best = (4, 0, 0)
    best_hits = -1
    for fk, a0, a1 in cands:
        hits = 0
        for raw, val in sub:
            if fk == 2:
                em = _fmt_float_fixed(val, a0)
            elif fk == 3:
                em = _fmt_float_trimmed(val, a0, bool(a1))
            else:
                em = repr(val)
            if em.encode("utf-8") == raw:
                hits += 1
        if hits > best_hits:
            best_hits = hits
            best = (fk, a0, a1)
    return best


# ================================================================================================
# Canonical ACAN1 content hash (matches docs/port-revert.md and Rust parquet_io.rs byte-for-byte)
# ================================================================================================


def _canonical_arrow_type_str(t: Any) -> str:
    import pyarrow as pa

    if pa.types.is_dictionary(t):
        t = t.value_type
    if pa.types.is_null(t):
        return "null"
    if pa.types.is_boolean(t):
        return "bool"
    if pa.types.is_int8(t):
        return "int8"
    if pa.types.is_int16(t):
        return "int16"
    if pa.types.is_int32(t):
        return "int32"
    if pa.types.is_int64(t):
        return "int64"
    if pa.types.is_uint8(t):
        return "uint8"
    if pa.types.is_uint16(t):
        return "uint16"
    if pa.types.is_uint32(t):
        return "uint32"
    if pa.types.is_uint64(t):
        return "uint64"
    if pa.types.is_float16(t):
        return "halffloat"
    if pa.types.is_float32(t):
        return "float"
    if pa.types.is_float64(t):
        return "double"
    if pa.types.is_string(t) or pa.types.is_string_view(t):
        return "utf8"
    if pa.types.is_large_string(t):
        return "large_utf8"
    if pa.types.is_binary(t) or pa.types.is_binary_view(t):
        return "binary"
    if pa.types.is_large_binary(t):
        return "large_binary"
    if pa.types.is_fixed_size_binary(t):
        return f"fixed_size_binary[{t.byte_width}]"
    if pa.types.is_date32(t):
        return "date32"
    if pa.types.is_date64(t):
        return "date64"
    if pa.types.is_time32(t):
        return f"time32[{t.unit}]"
    if pa.types.is_time64(t):
        return f"time64[{t.unit}]"
    if pa.types.is_timestamp(t):
        return f"timestamp[{t.unit}, tz={t.tz}]" if t.tz else f"timestamp[{t.unit}]"
    if pa.types.is_duration(t):
        return f"duration[{t.unit}]"
    if pa.types.is_decimal128(t):
        return f"decimal128({t.precision}, {t.scale})"
    if pa.types.is_decimal256(t):
        return f"decimal256({t.precision}, {t.scale})"
    return str(t)


def _hash_kv_meta(h: Any, meta: dict[bytes, bytes] | None) -> None:
    pairs = sorted((bytes(k), bytes(v)) for k, v in (meta or {}).items())
    h.update(struct.pack("<I", len(pairs)))
    for k, v in pairs:
        h.update(struct.pack("<I", len(k)))
        h.update(k)
        h.update(struct.pack("<I", len(v)))
        h.update(v)


def canonical_content_hash(table: Any) -> bytes:
    """Compute the `ACAN1` SHA-256 canonical content hash of a PyArrow Table: what files with a recipe of version 1
    record. `aura.content_hash` is the one of version 2."""
    import pyarrow as pa

    schema = table.schema
    nrows = table.num_rows
    ncols = table.num_columns
    h = hashlib.sha256()
    h.update(b"ACAN1")
    h.update(struct.pack("<IQ", ncols, nrows))
    _hash_kv_meta(h, schema.metadata)

    for ci in range(ncols):
        field = schema.field(ci)
        nb = field.name.encode("utf-8")
        h.update(struct.pack("<I", len(nb)))
        h.update(nb)
        ts = _canonical_arrow_type_str(field.type).encode("utf-8")
        h.update(struct.pack("<I", len(ts)))
        h.update(ts)
        h.update(bytes([1 if field.nullable else 0]))
        _hash_kv_meta(h, field.metadata)

        arr = table.column(ci).combine_chunks()
        if pa.types.is_dictionary(arr.type):
            arr = arr.dictionary_decode()
        if isinstance(arr.type, pa.BaseExtensionType):
            arr = arr.storage
        t = arr.type

        # Validity bitmap (LSB-first, 1 = valid, trailing bits 0).
        nbytes = (nrows + 7) // 8
        if arr.null_count == 0:
            bm = bytearray(b"\xff" * nbytes)
            rem = nrows & 7
            if rem and nbytes:
                bm[-1] = (1 << rem) - 1
            h.update(bm)
        else:
            valid = np.asarray(arr.is_valid().to_numpy(zero_copy_only=False), dtype=np.uint8)
            bm = np.packbits(valid, bitorder="little").tobytes()
            h.update(bm)

        if pa.types.is_null(t) or nrows == 0:
            continue
        if pa.types.is_boolean(t):
            for v in arr:
                if v.is_valid:
                    h.update(b"\x01" if v.as_py() else b"\x00")
        elif (
            pa.types.is_string(t)
            or pa.types.is_large_string(t)
            or pa.types.is_string_view(t)
        ):
            for v in arr:
                if v.is_valid:
                    b = v.as_py().encode("utf-8")
                    h.update(struct.pack("<Q", len(b)))
                    h.update(b)
        elif (
            pa.types.is_binary(t)
            or pa.types.is_large_binary(t)
            or pa.types.is_binary_view(t)
        ):
            for v in arr:
                if v.is_valid:
                    b = bytes(v.as_py())
                    h.update(struct.pack("<Q", len(b)))
                    h.update(b)
        elif pa.types.is_fixed_size_binary(t):
            for v in arr:
                if v.is_valid:
                    h.update(bytes(v.as_py()))
        elif pa.types.is_decimal128(t) or pa.types.is_decimal256(t):
            w = 16 if pa.types.is_decimal128(t) else 32
            buf = arr.buffers()[1]
            mv = memoryview(buf)
            off = arr.offset
            for r in range(nrows):
                if arr[r].is_valid:
                    s = (off + r) * w
                    h.update(mv[s : s + w])
        else:
            # Fixed-width numeric / temporal primitives: hash raw little-endian bytes from value buffer.
            bw = t.bit_width // 8
            buf = arr.buffers()[1]
            mv = memoryview(buf)
            off = arr.offset
            if arr.null_count == 0:
                h.update(mv[off * bw : (off + nrows) * bw])
            else:
                valid = np.asarray(arr.is_valid().to_numpy(zero_copy_only=False), dtype=bool)
                raw_np = np.frombuffer(mv, dtype=np.uint8, count=nrows * bw, offset=off * bw).reshape(nrows, bw)
                h.update(raw_np[valid].tobytes())
    return h.digest()


# ================================================================================================
# Tier 1 / Tier 2 / Tier 3 format handlers
# ================================================================================================


def _detect_kind(payload: bytes, inner_name: str | None) -> int:
    if len(payload) >= 8 and payload[:3] == b"DBN":
        return KIND_DBN
    if (len(payload) >= 14 and payload[:6] == b"ARROW1" and payload[-6:] == b"ARROW1") or (
        len(payload) >= 16 and payload[:4] == b"\xff\xff\xff\xff"
    ):
        return KIND_ARROW_IPC
    if len(payload) >= 4 and payload[:4] in (b"PAR1", b"VTXF"):
        return KIND_COLUMNAR
    low = (inner_name or "").lower()
    if low.endswith(".dbn"):
        return KIND_DBN
    if low.endswith((".arrow", ".ipc", ".feather")):
        return KIND_ARROW_IPC
    if low.endswith((".parquet", ".pq", ".tparquet", ".vortex")):
        return KIND_COLUMNAR
    trimmed = payload[3:] if payload.startswith(b"\xef\xbb\xbf") else payload
    trimmed = trimmed.lstrip(b" \t\r\n")
    if trimmed.startswith((b"{", b"[")):
        if _looks_like_book_ndjson(trimmed):
            return KIND_JSON_BOOK
        return KIND_JSON_FLAT
    return KIND_CSV


def _is_level_pair_arr(v: Any) -> bool:
    if not isinstance(v, list):
        return False
    if not v:
        return True
    p = v[0]
    if not isinstance(p, list) or len(p) != 2:
        return False
    try:
        float(p[0])
        float(p[1])
        return True
    except (TypeError, ValueError):
        return False


def _looks_like_book_ndjson(trimmed: bytes) -> bool:
    if not trimmed.startswith(b"{"):
        return False
    first = trimmed.split(b"\n", 1)[0]
    try:
        obj = json.loads(first.decode("utf-8"))
    except Exception:
        return False
    if not isinstance(obj, dict):
        return False

    def has_ba(d: dict[str, Any]) -> bool:
        hb = any(k in d and _is_level_pair_arr(d[k]) for k in ("b", "bids"))
        ha = any(k in d and _is_level_pair_arr(d[k]) for k in ("a", "asks"))
        return hb and ha

    if has_ba(obj):
        return True
    return any(isinstance(v, dict) and has_ba(v) for v in obj.values())


# ---- CSV / TSV (Kind 1) ----


def _detect_delim(body: bytes) -> int:
    lines = [ln for ln in body.split(b"\n") if ln and ln != b"\r"][:16]
    best, best_score = ord(","), 0
    for d in (ord(","), ord("\t"), ord(";"), ord("|")):
        counts = []
        for ln in lines:
            inq = False
            c = 0
            for b in ln:
                if b == ord('"'):
                    inq = not inq
                elif b == d and not inq:
                    c += 1
            counts.append(c)
        if counts and counts[0] > 0:
            sc = counts[0] * 100 + (10000 if all(x == counts[0] for x in counts) else 0)
            if sc > best_score:
                best, best_score = d, sc
    return best


def _parse_csv_rows(body: bytes, delim: int, quote: int) -> list[tuple[bytes, bytes, list[tuple[bytes, str, bool]]]]:
    rows = []
    n = len(body)
    i = 0
    while i < n:
        ls = i
        cells = []
        while True:
            cs = i
            quoted = False
            unesc = bytearray()
            if quote and i < n and body[i] == quote:
                quoted = True
                i += 1
                while i < n:
                    if body[i] == quote:
                        i += 1
                        if i < n and body[i] == quote:
                            unesc.append(quote)
                            i += 1
                        else:
                            break
                    else:
                        unesc.append(body[i])
                        i += 1
                while i < n and body[i] not in (delim, 10, 13):
                    unesc.append(body[i])
                    i += 1
            else:
                while i < n and body[i] not in (delim, 10, 13):
                    i += 1
                unesc.extend(body[cs:i])
            cells.append((body[cs:i], unesc.decode("utf-8", errors="replace"), quoted))
            if i < n and body[i] == delim:
                i += 1
                continue
            ts = i
            if i < n and body[i] == 13:
                i += 1
                if i < n and body[i] == 10:
                    i += 1
            elif i < n and body[i] == 10:
                i += 1
            rows.append((body[ls:i], body[ts:i], cells))
            break
    return rows


def _quote_csv(raw: bytes, delim: int, quote: int, policy: int) -> bytes:
    if not quote or policy == 0:
        return raw
    needs = policy == 2 or any(b in (delim, quote, 10, 13) for b in raw)
    if not needs:
        return raw
    q = bytes([quote])
    return q + raw.replace(q, q + q) + q


def _port_csv_py(payload: bytes, payload_sha: bytes, unwrap: dict[str, Any], aura_mod: Any, write_kw: dict[str, Any]) -> tuple[bytes, int]:
    import pyarrow as pa

    has_bom = payload.startswith(b"\xef\xbb\xbf")
    body = payload[3:] if has_bom else payload
    delim = _detect_delim(body)
    quote = ord('"')
    rows = _parse_csv_rows(body, delim, quote)
    if not rows:
        raise ValueError("cannot port an empty CSV/TSV file")

    def is_num_bool(s: str) -> bool:
        t = s.strip()
        if not t:
            return False
        if t.lower() in ("true", "false"):
            return True
        try:
            float(t)
            return True
        except ValueError:
            return False

    has_header = (
        len(rows) >= 2
        and all(c[1] and not is_num_bool(c[1]) for c in rows[0][2])
        and len({c[1] for c in rows[0][2]}) == len(rows[0][2])
    )
    header_line = rows[0][0][: len(rows[0][0]) - len(rows[0][1])] if has_header else b""
    data_rows = rows[1:] if has_header else rows
    ncols = len(rows[0][2]) if has_header else len(data_rows[0][2])
    nrows = len(data_rows)

    used: set[str] = set()
    names = []
    for c in range(ncols):
        base = (rows[0][2][c][1].strip() if has_header else "")[:55] or f"c{c}"
        nm = base
        k = 1
        while nm in used:
            nm = f"{base}_{k}"
            k += 1
        used.add(nm)
        names.append(nm)

    crlf = sum(1 for r in rows if r[1] == b"\r\n")
    lf = sum(1 for r in rows if r[1] == b"\n")
    line_ending = 1 if crlf > lf else 0
    exp_term = b"\r\n" if line_ending else b"\n"
    trailing_nl = 1 if rows[-1][1] else 0
    null_set = {"", "NULL", "null", "None", "NA", "N/A", "\\N"}

    pa_cols = []
    col_vals_py: list[list[Any]] = []
    recipes = []
    for c in range(ncols):
        all_i = all_f = all_b = True
        non_null = qcnt = 0
        null_cnts: dict[bytes, int] = {}
        t_cnts: dict[bytes, int] = {}
        f_cnts: dict[bytes, int] = {}
        for _, _, cells in data_rows:
            if len(cells) != ncols:
                continue
            raw, s, q = cells[c]
            if q:
                qcnt += 1
            if s in null_set:
                null_cnts[raw] = null_cnts.get(raw, 0) + 1
                continue
            non_null += 1
            if all_i:
                try:
                    int(s)
                except ValueError:
                    all_i = False
            if all_f:
                try:
                    fv = float(s)
                    if not math.isfinite(fv):
                        all_f = False
                except ValueError:
                    all_f = False
            if all_b:
                sl = s.lower()
                if sl == "true":
                    t_cnts[s.encode()] = t_cnts.get(s.encode(), 0) + 1
                elif sl == "false":
                    f_cnts[s.encode()] = f_cnts.get(s.encode(), 0) + 1
                else:
                    all_b = False

        qp = 2 if qcnt == nrows else (0 if qcnt == 0 else 1)
        ntok = max(null_cnts.items(), key=lambda kv: kv[1])[0] if null_cnts else b""
        if non_null and all_i:
            vals = [None if (len(r[2]) != ncols or r[2][c][1] in null_set) else int(r[2][c][1]) for r in data_rows]
            pa_cols.append(pa.array(vals, type=pa.int64()))
            col_vals_py.append(vals)
            recipes.append((1, 0, 0, qp, ntok, b"", b""))
        elif non_null and all_f:
            vals = []
            samps = []
            for r in data_rows:
                if len(r[2]) != ncols or r[2][c][1] in null_set:
                    vals.append(None)
                else:
                    fv = float(r[2][c][1])
                    vals.append(fv)
                    if len(samps) < 4096:
                        samps.append((r[2][c][1].encode(), fv))
            fk, a0, a1 = _infer_float_fmt(samps)
            pa_cols.append(pa.array(vals, type=pa.float64()))
            col_vals_py.append(vals)
            recipes.append((fk, a0, a1, qp, ntok, b"", b""))
        elif non_null and all_b:
            vals = [None if (len(r[2]) != ncols or r[2][c][1] in null_set) else (r[2][c][1].lower() == "true") for r in data_rows]
            tt = max(t_cnts.items(), key=lambda kv: kv[1])[0] if t_cnts else b"true"
            ft = max(f_cnts.items(), key=lambda kv: kv[1])[0] if f_cnts else b"false"
            pa_cols.append(pa.array(vals, type=pa.bool_()))
            col_vals_py.append(vals)
            recipes.append((5, 0, 0, qp, ntok, tt, ft))
        else:
            vals = [r[2][c][1] if len(r[2]) == ncols else "" for r in data_rows]
            pa_cols.append(pa.array(vals, type=pa.string()))
            col_vals_py.append(vals)
            recipes.append((0, 0, 0, qp, b"", b"", b""))

    def fmt_cell(ci: int, ri: int) -> bytes:
        fk, a0, a1, qp, ntok, tt, ft = recipes[ci]
        v = col_vals_py[ci][ri]
        if v is None:
            return ntok
        if fk == 1:
            u = str(v).encode()
        elif fk == 2:
            u = _fmt_float_fixed(v, a0).encode()
        elif fk == 3:
            u = _fmt_float_trimmed(v, a0, bool(a1)).encode()
        elif fk == 4:
            u = repr(v).encode()
        elif fk == 5:
            u = tt if v else ft
        else:
            u = v.encode("utf-8")
        return _quote_csv(u, delim, quote, qp)

    cell_exc = []
    row_exc = []
    for ri, (raw_line, term, cells) in enumerate(data_rows):
        want_t = b"" if (ri + 1 == nrows and not trailing_nl) else exp_term
        if len(cells) != ncols or term != want_t:
            row_exc.append((ri, raw_line))
            continue
        for ci in range(ncols):
            if fmt_cell(ci, ri) != cells[ci][0]:
                cell_exc.append((ri, ci, cells[ci][0]))

    rec = bytearray([delim, quote, int(has_bom), line_ending, trailing_nl, int(has_header)])
    if has_header:
        _write_bytes(rec, header_line)
    _write_uv(rec, ncols)
    for fk, a0, a1, qp, ntok, tt, ft in recipes:
        rec.extend([fk, a0, a1, qp])
        _write_bytes(rec, ntok)
        if fk == 5:
            _write_bytes(rec, tt)
            _write_bytes(rec, ft)

    exc = bytearray()
    _write_uv(exc, len(cell_exc))
    pr = 0
    for ri, ci, rb in cell_exc:
        _write_uv(exc, ri - pr)
        pr = ri
        _write_uv(exc, ci)
        _write_bytes(exc, rb)
    _write_uv(exc, len(row_exc))
    pr = 0
    for ri, rl in row_exc:
        _write_uv(exc, ri - pr)
        pr = ri
        _write_bytes(exc, rl)

    att = _encode_envelope(
        source_kind=KIND_CSV,
        outer_kind=unwrap["outer_kind"],
        canonical_only=False,
        payload_sha256=payload_sha,
        payload_bytes=len(payload),
        outer_sha256=unwrap["outer_sha256"],
        outer_bytes=unwrap["outer_bytes"],
        inner_name=unwrap["inner_name"],
        recipe=bytes(rec),
        exceptions=bytes(exc),
    )
    meta = _source_meta("tsv" if delim == ord("\t") else "csv", payload_sha, unwrap)
    tbl = pa.table(dict(zip(names, pa_cols)))
    aura_bytes = aura_mod.write_bytes(
        tbl,
        metadata={**(write_kw.get("metadata") or {}), **meta},
        attachments={REVERT_ATTACHMENT: (att, "auto")},
        **{k: v for k, v in write_kw.items() if k != "metadata"},
    )
    return aura_bytes, len(cell_exc) + len(row_exc)


def _revert_csv_py(tbl: Any, env: dict[str, Any]) -> bytes:
    mv = memoryview(env["recipe"])
    delim, quote, has_bom, line_ending, trailing_nl, has_header = mv[0], mv[1], mv[2], mv[3], mv[4], mv[5]
    pos = 6
    header_line = b""
    if has_header:
        header_line, pos = _read_bytes(mv, pos)
    ncols, pos = _read_uv(mv, pos)
    recipes = []
    for _ in range(ncols):
        fk, a0, a1, qp = mv[pos], mv[pos + 1], mv[pos + 2], mv[pos + 3]
        pos += 4
        ntok, pos = _read_bytes(mv, pos)
        tt = ft = b""
        if fk == 5:
            tt, pos = _read_bytes(mv, pos)
            ft, pos = _read_bytes(mv, pos)
        recipes.append((fk, a0, a1, qp, ntok, tt, ft))

    emv = memoryview(env["exceptions"])
    epos = 0
    nce, epos = _read_uv(emv, epos)
    cell_exc = []
    cr = 0
    for _ in range(nce):
        dr, epos = _read_uv(emv, epos)
        cr += dr
        ci, epos = _read_uv(emv, epos)
        rb, epos = _read_bytes(emv, epos)
        cell_exc.append((cr, ci, rb))
    nre, epos = _read_uv(emv, epos)
    row_exc = []
    cr = 0
    for _ in range(nre):
        dr, epos = _read_uv(emv, epos)
        cr += dr
        rl, epos = _read_bytes(emv, epos)
        row_exc.append((cr, rl))

    cols = [tbl.column(i).to_pylist() for i in range(ncols)]
    nrows = tbl.num_rows
    term = b"\r\n" if line_ending else b"\n"
    out = bytearray()
    if has_bom:
        out.extend(b"\xef\xbb\xbf")
    if has_header:
        out.extend(header_line)
        out.extend(term)
    ce_i = re_i = 0
    for ri in range(nrows):
        if re_i < len(row_exc) and row_exc[re_i][0] == ri:
            out.extend(row_exc[re_i][1])
            re_i += 1
            while ce_i < len(cell_exc) and cell_exc[ce_i][0] == ri:
                ce_i += 1
            continue
        for ci in range(ncols):
            if ci > 0:
                out.append(delim)
            if ce_i < len(cell_exc) and cell_exc[ce_i][0] == ri and cell_exc[ce_i][1] == ci:
                out.extend(cell_exc[ce_i][2])
                ce_i += 1
            else:
                fk, a0, a1, qp, ntok, tt, ft = recipes[ci]
                v = cols[ci][ri]
                if v is None:
                    out.extend(ntok)
                else:
                    if fk == 1:
                        u = str(v).encode()
                    elif fk == 2:
                        u = _fmt_float_fixed(float(v), a0).encode()
                    elif fk == 3:
                        u = _fmt_float_trimmed(float(v), a0, bool(a1)).encode()
                    elif fk == 4:
                        u = repr(float(v)).encode()
                    elif fk == 5:
                        u = tt if v else ft
                    else:
                        u = v.encode("utf-8") if isinstance(v, str) else bytes(v)
                    out.extend(_quote_csv(u, delim, quote, qp))
        if ri + 1 < nrows or trailing_nl:
            out.extend(term)
    return bytes(out)


# ---- Columnar Tier 3b (Parquet / tparquet / Vortex) ----


def _port_columnar_py(
    payload: bytes,
    inner_name: str | None,
    aura_mod: Any,
    write_kw: dict[str, Any],
) -> tuple[bytes, bytes]:
    import pyarrow as pa
    import pyarrow.parquet as pq

    orig_sha = hashlib.sha256(payload).digest()
    low = (inner_name or "").lower()
    if payload[:4] == b"VTXF" or low.endswith(".vortex"):
        try:
            import vortex  # type: ignore
        except ImportError:
            raise RuntimeError("porting .vortex files requires `pip install vortex-data`") from None
        orig_fmt = "vortex"
        tbl = vortex.open(io.BytesIO(payload)).to_arrow()
        if not isinstance(tbl, pa.Table):
            tbl = tbl.read_all()
    else:
        orig_fmt = "tparquet" if low.endswith(".tparquet") else "parquet"
        tbl = pq.read_table(io.BytesIO(payload))

    for f in tbl.schema:
        if pa.types.is_nested(f.type):
            raise NotImplementedError(f"column {f.name!r} is {f.type}: aura.port() takes no nested columns; the `aura port` "
                                      "command takes lists of values and of structs of values")
    from .content_hash import content_hash

    acan = content_hash(tbl)
    # the releases before this one decode the recipe of version 1, and refuse the type in its schema by name
    notice = pa.schema([("notice", pa.struct([(_NOTICE, pa.null())]))])
    recipes = []
    for schema in (notice, tbl.schema):
        sink = pa.BufferOutputStream()
        with pa.ipc.new_stream(sink, schema):
            pass
        rec = bytearray()
        _write_bytes(rec, orig_fmt.encode("utf-8"))
        rec.extend(orig_sha)
        rec.extend(struct.pack("<Q", len(payload)))
        _write_bytes(rec, sink.getvalue().to_pybytes())
        recipes.append(bytes(rec))

    att = _encode_envelope(
        source_kind=KIND_COLUMNAR,
        outer_kind=OUTER_NONE,
        canonical_only=True,
        payload_sha256=acan,
        payload_bytes=0,
        outer_sha256=None,
        outer_bytes=None,
        inner_name=None,
        recipe=recipes[0],
        exceptions=recipes[1],
    )
    meta = {
        "source.kind": orig_fmt.encode("utf-8"),
        "source.acan2_sha256": acan.hex().encode("ascii"),
        "source.orig_sha256": orig_sha.hex().encode("ascii"),
    }
    aura_bytes = aura_mod.write_bytes(
        tbl,
        metadata={**(write_kw.get("metadata") or {}), **meta},
        attachments={REVERT_ATTACHMENT: (att, "auto")},
        **{k: v for k, v in write_kw.items() if k != "metadata"},
    )
    # Verify write-side canonical hash via read-back!
    back = aura_mod.read(aura_bytes, as_arrow=True)
    back = _restore_arrow_schema(back, tbl.schema)
    if content_hash(back) != acan:
        raise RuntimeError("columnar port write-side content hash mismatch")
    return aura_bytes, acan


def _restore_arrow_schema(tbl: Any, target_schema: Any) -> Any:
    import pyarrow as pa

    cols = []
    for i, field in enumerate(target_schema):
        col = tbl.column(i)
        if col.type != field.type:
            col = col.cast(field.type)
        cols.append(col)
    return pa.Table.from_arrays(cols, schema=target_schema)


def _revert_columnar_py(aura_src: Any, target: str, verify: bool, aura_mod: Any) -> tuple[bytes, dict[str, Any]]:
    import pyarrow as pa
    import pyarrow.parquet as pq

    from .content_hash import content_hash

    saved_schema = saved_acan = None
    of = content_hash
    try:
        raw_att = aura_mod.read_attachment(aura_src, REVERT_ATTACHMENT)
        env = _decode_envelope(raw_att)
        if env["source_kind"] == KIND_COLUMNAR:
            # version 2 has its recipe behind that of version 1, which holds only the notice, and another hash
            mv = memoryview(env["exceptions"] or env["recipe"])
            _, pos = _read_bytes(mv, 0)
            pos += 32 + 8
            schema_ipc, pos = _read_bytes(mv, pos)
            if pos < len(mv) and _read_uv(mv, pos)[0]:  # the number of list columns
                raise NotImplementedError("this file was ported from a table with list columns; restore it with the "
                                          "`aura revert` command")
            saved_schema = pa.ipc.open_stream(io.BytesIO(schema_ipc)).schema
            saved_acan = env["payload_sha256"]
            of = content_hash if env["exceptions"] else canonical_content_hash
    except KeyError:
        pass
    tbl = aura_mod.read(aura_src, as_arrow=True)
    if saved_schema is not None:
        tbl = _restore_arrow_schema(tbl, saved_schema)

    tgt = target.lower()
    if tgt in ("parquet", "tparquet"):
        buf = io.BytesIO()
        pq.write_table(tbl, buf)
        out_bytes = buf.getvalue()
        check_tbl = pq.read_table(io.BytesIO(out_bytes))
    elif tgt == "vortex":
        try:
            import vortex  # type: ignore
        except ImportError:
            raise RuntimeError("`aura.revert(..., to='vortex')` requires `pip install vortex-data`") from None
        import tempfile
        with tempfile.NamedTemporaryFile(suffix=".vortex", delete=False) as tf:
            tmp_p = tf.name
        try:
            vortex.io.write(tbl, tmp_p)
            out_bytes = Path(tmp_p).read_bytes()
            check_tbl = vortex.open(tmp_p).to_arrow()
            if not isinstance(check_tbl, pa.Table):
                check_tbl = check_tbl.read_all()
        finally:
            Path(tmp_p).unlink(missing_ok=True)
    else:
        raise ValueError(f"unsupported target format {target!r} (expected 'parquet' or 'vortex')")

    got_acan = of(check_tbl)
    if verify and saved_acan is not None and got_acan != saved_acan:
        raise RuntimeError(
            f"content hash mismatch on revert to {tgt}: "
            f"expected {saved_acan.hex()}, got {got_acan.hex()}"
        )
    return out_bytes, {
        "source_kind": tgt,
        "outer_kind": None,
        "sha256": got_acan.hex(),
        "bytes_written": len(out_bytes),
        "outer_sha256": None,
        "verified": got_acan == saved_acan,  # False without a saved hash: nothing was checked
    }


def _source_meta(kind_label: str, payload_sha: bytes, unwrap: dict[str, Any]) -> dict[str, bytes]:
    m: dict[str, bytes] = {"source.kind": kind_label.encode("utf-8")}
    m["source.sha256"] = payload_sha.hex().encode("ascii")
    if unwrap["outer_kind"] != OUTER_NONE:
        m["source.outer"] = _OUTER_LABELS[unwrap["outer_kind"]].encode("ascii")
        if unwrap["outer_sha256"] is not None:
            m["source.outer_sha256"] = unwrap["outer_sha256"].hex().encode("ascii")
        if unwrap["inner_name"]:
            m["source.inner_name"] = unwrap["inner_name"].encode("utf-8")
    return m


# ---- Tier 2 Arrow IPC (Kind 5) & DBN (Kind 4) & JSON (Kind 2/3) revert/port ----
# For JSON, DBN, and Arrow IPC in Python, we implement native encoders/decoders sharing the exact same
# binary `source.revert` format (or delegate cleanly where identical).


def _port_arrow_ipc_py(payload: bytes, payload_sha: bytes, unwrap: dict[str, Any], aura_mod: Any, write_kw: dict[str, Any]) -> tuple[bytes, int]:
    """Port uncompressed Arrow IPC File or Stream via PyArrow + exact framing recipe (Kind 5)."""
    import pyarrow as pa

    is_file = len(payload) >= 14 and payload[:6] == b"ARROW1" and payload[-6:] == b"ARROW1"
    if is_file:
        reader = pa.ipc.open_file(io.BytesIO(payload))
        batches = [reader.get_batch(i) for i in range(reader.num_record_batches)]
        tbl = pa.Table.from_batches(batches, schema=reader.schema)
    else:
        reader = pa.ipc.open_stream(io.BytesIO(payload))
        tbl = reader.read_all()

    # Parse IPC message frames to record raw framing segments & RecordBatch body descriptors
    # matching the exact Rust Kind 5 specification.
    # For simplicity and 100% compatibility, locate each RecordBatch body via Flatbuffers message header.
    segments, patches = _ipc_build_recipe_py(payload, is_file, tbl, aura_mod, write_kw)
    rec = bytearray([int(is_file)])
    _write_uv(rec, len(segments))
    for seg in segments:
        if seg[0] == 0:
            rec.append(0)
            _write_bytes(rec, seg[1])
        else:
            _, brows, blen, bufs = seg
            rec.append(1)
            _write_uv(rec, brows)
            _write_uv(rec, blen)
            _write_uv(rec, len(bufs))
            for col_idx, role, off, ln, verb in bufs:
                _write_uv(rec, col_idx)
                rec.append(role)
                _write_uv(rec, off)
                _write_uv(rec, ln)
                if role == 5:
                    _write_bytes(rec, verb)

    exc = bytearray()
    _write_uv(exc, len(patches))
    for bi, off, pb in patches:
        _write_uv(exc, bi)
        _write_uv(exc, off)
        _write_bytes(exc, pb)

    att = _encode_envelope(
        source_kind=KIND_ARROW_IPC,
        outer_kind=unwrap["outer_kind"],
        canonical_only=False,
        payload_sha256=payload_sha,
        payload_bytes=len(payload),
        outer_sha256=unwrap["outer_sha256"],
        outer_bytes=unwrap["outer_bytes"],
        inner_name=unwrap["inner_name"],
        recipe=bytes(rec),
        exceptions=bytes(exc),
    )
    meta = _source_meta("arrow-ipc", payload_sha, unwrap)
    aura_bytes = aura_mod.write_bytes(
        tbl,
        metadata={**(write_kw.get("metadata") or {}), **meta},
        attachments={REVERT_ATTACHMENT: (att, "auto")},
        **{k: v for k, v in write_kw.items() if k != "metadata"},
    )
    return aura_bytes, len(patches)


def _fb_u16(b: bytes, o: int) -> int:
    return struct.unpack_from("<H", b, o)[0]


def _fb_i32(b: bytes, o: int) -> int:
    return struct.unpack_from("<i", b, o)[0]


def _fb_u32(b: bytes, o: int) -> int:
    return struct.unpack_from("<I", b, o)[0]


def _fb_i64(b: bytes, o: int) -> int:
    return struct.unpack_from("<q", b, o)[0]


def _fb_field(b: bytes, tbl: int, slot: int) -> int | None:
    vt = tbl - _fb_i32(b, tbl)
    vlen = _fb_u16(b, vt)
    fs = 4 + slot * 2
    if fs + 2 > vlen:
        return None
    rel = _fb_u16(b, vt + fs)
    return tbl + rel if rel else None


def _reconstruct_ipc_body_py(tbl: Any, row0: int, brows: int, blen: int, bufs: list[tuple[int, int, int, int, bytes]]) -> bytes:
    import pyarrow as pa

    body = bytearray(blen)
    for col_idx, role, off, ln, verb in bufs:
        if role == 5:
            body[off : off + len(verb)] = verb[:ln]
            continue
        arr = tbl.column(col_idx).combine_chunks().slice(row0, brows)
        if role == 0:
            if ln == 0:
                continue
            if arr.null_count == 0:
                nb = (brows + 7) // 8
                bm = bytearray(b"\xff" * nb)
                rem = brows & 7
                if rem and nb:
                    bm[-1] = (1 << rem) - 1
                body[off : off + min(ln, nb)] = bm[:ln]
            else:
                valid = np.asarray(arr.is_valid().to_numpy(zero_copy_only=False), dtype=np.uint8)
                bm = np.packbits(valid, bitorder="little").tobytes()
                body[off : off + min(ln, len(bm))] = bm[:ln]
        elif role == 1:
            if ln == 0:
                continue
            if pa.types.is_boolean(arr.type):
                vals = np.asarray(arr.fill_null(False).to_numpy(zero_copy_only=False), dtype=np.uint8)
                bm = np.packbits(vals, bitorder="little").tobytes()
                body[off : off + min(ln, len(bm))] = bm[:ln]
            else:
                # Re-slice contiguous values buffer
                raw_buf = arr.buffers()[1]
                bw = arr.type.byte_width if pa.types.is_fixed_size_binary(arr.type) else arr.type.bit_width // 8
                s = arr.offset * bw
                src = memoryview(raw_buf)[s : s + brows * bw]
                body[off : off + min(ln, len(src))] = src[:ln]
        elif role in (2, 3):
            if ln == 0:
                continue
            fmt = "<i" if role == 2 else "<q"
            ow = 4 if role == 2 else 8
            cur = 0
            struct.pack_into(fmt, body, off, 0)
            for k in range(brows):
                v = arr[k]
                if v.is_valid:
                    pyv = v.as_py()
                    cur += len(pyv.encode("utf-8") if isinstance(pyv, str) else bytes(pyv))
                if (k + 1) * ow + ow <= ln:
                    struct.pack_into(fmt, body, off + (k + 1) * ow, cur)
        elif role == 4:
            if ln == 0:
                continue
            chunks = []
            for k in range(brows):
                v = arr[k]
                if v.is_valid:
                    pyv = v.as_py()
                    chunks.append(pyv.encode("utf-8") if isinstance(pyv, str) else bytes(pyv))
            joined = b"".join(chunks)
            body[off : off + min(ln, len(joined))] = joined[:ln]
    return bytes(body)


def _ipc_build_recipe_py(payload: bytes, is_file: bool, tbl: Any, aura_mod: Any, write_kw: dict[str, Any]) -> tuple[list[Any], list[tuple[int, int, bytes]]]:
    import pyarrow as pa

    # Round-trip table once through Aura so patches match read-back Aura buffers exactly.
    trial_aura = aura_mod.write_bytes(tbl, **{k: v for k, v in write_kw.items() if k != "metadata"})
    back_tbl = aura_mod.read(trial_aura, as_arrow=True)

    pos = 8 if is_file else 0
    end_limit = len(payload) - 10 - _fb_u32(payload, len(payload) - 10) if is_file else len(payload)
    segments: list[Any] = []
    patches: list[tuple[int, int, bytes]] = []
    raw_start = 0
    row0 = 0
    bi = 0

    while pos < end_limit and pos + 4 <= end_limit:
        w = _fb_u32(payload, pos)
        if w == 0xFFFFFFFF:
            ml = _fb_u32(payload, pos + 4)
            if ml == 0:
                break
            mstart = pos + 8
        elif w == 0:
            break
        else:
            ml = w
            mstart = pos + 4
        mend = mstart + ml
        mb = payload[mstart:mend]
        root = _fb_u32(mb, 0)
        htp = _fb_field(mb, root, 1)
        htype = mb[htp] if htp is not None else 0
        blp = _fb_field(mb, root, 3)
        blen = _fb_i64(mb, blp) if blp is not None else 0
        bstart, bend = mend, mend + blen
        if htype == 3:
            hp = _fb_field(mb, root, 2)
            rbt = hp + _fb_u32(mb, hp)
            if _fb_field(mb, rbt, 3) is not None:
                raise ValueError("Arrow IPC uses body compression; Tier 2 requires uncompressed IPC")
            rp = _fb_field(mb, rbt, 0)
            brows = _fb_i64(mb, rp) if rp is not None else 0
            bp = _fb_field(mb, rbt, 2)
            bvec = bp + _fb_u32(mb, bp)
            nbufs = _fb_u32(mb, bvec)
            bdata = bvec + 4
            if bstart > raw_start:
                segments.append((0, payload[raw_start:bstart]))
            orig_body = payload[bstart:bend]
            bufs = []
            k = 0
            for ci, field in enumerate(tbl.schema):
                t = field.type
                if pa.types.is_null(t):
                    continue
                vo, vl = _fb_i64(mb, bdata + k * 16), _fb_i64(mb, bdata + k * 16 + 8)
                k += 1
                bufs.append((ci, 0, vo, vl, b""))
                if pa.types.is_string(t) or pa.types.is_binary(t):
                    oo, ol = _fb_i64(mb, bdata + k * 16), _fb_i64(mb, bdata + k * 16 + 8)
                    k += 1
                    do, dl = _fb_i64(mb, bdata + k * 16), _fb_i64(mb, bdata + k * 16 + 8)
                    k += 1
                    bufs.append((ci, 2, oo, ol, b""))
                    bufs.append((ci, 4, do, dl, b""))
                elif pa.types.is_large_string(t) or pa.types.is_large_binary(t):
                    oo, ol = _fb_i64(mb, bdata + k * 16), _fb_i64(mb, bdata + k * 16 + 8)
                    k += 1
                    do, dl = _fb_i64(mb, bdata + k * 16), _fb_i64(mb, bdata + k * 16 + 8)
                    k += 1
                    bufs.append((ci, 3, oo, ol, b""))
                    bufs.append((ci, 4, do, dl, b""))
                else:
                    do, dl = _fb_i64(mb, bdata + k * 16), _fb_i64(mb, bdata + k * 16 + 8)
                    k += 1
                    bufs.append((ci, 1, do, dl, b""))
            while k < nbufs:
                oo, ol = _fb_i64(mb, bdata + k * 16), _fb_i64(mb, bdata + k * 16 + 8)
                k += 1
                bufs.append((0xFFFF, 5, oo, ol, orig_body[oo : oo + ol]))
            rebuilt = _reconstruct_ipc_body_py(back_tbl, row0, brows, blen, bufs)
            # Diff rebuilt vs orig_body
            j = 0
            while j < blen:
                if rebuilt[j] == orig_body[j]:
                    j += 1
                    continue
                s = j
                while j < blen and (rebuilt[j] != orig_body[j] or (j + 1 < blen and rebuilt[j + 1] != orig_body[j + 1])):
                    j += 1
                patches.append((bi, s, orig_body[s:j]))
            segments.append((1, brows, blen, bufs))
            raw_start = bend
            row0 += brows
            bi += 1
        pos = bend
    if raw_start < len(payload):
        segments.append((0, payload[raw_start:]))
    return segments, patches


def _revert_arrow_ipc_py(tbl: Any, env: dict[str, Any]) -> bytes:
    mv = memoryview(env["recipe"])
    pos = 1  # skip is_file
    nsegs, pos = _read_uv(mv, pos)
    segments = []
    for _ in range(nsegs):
        sk = mv[pos]
        pos += 1
        if sk == 0:
            raw, pos = _read_bytes(mv, pos)
            segments.append((0, raw))
        else:
            brows, pos = _read_uv(mv, pos)
            blen, pos = _read_uv(mv, pos)
            nbufs, pos = _read_uv(mv, pos)
            bufs = []
            for _ in range(nbufs):
                ci, pos = _read_uv(mv, pos)
                role = mv[pos]
                pos += 1
                off, pos = _read_uv(mv, pos)
                ln, pos = _read_uv(mv, pos)
                verb = b""
                if role == 5:
                    verb, pos = _read_bytes(mv, pos)
                bufs.append((ci, role, off, ln, verb))
            segments.append((1, brows, blen, bufs))

    emv = memoryview(env["exceptions"])
    epos = 0
    npatch, epos = _read_uv(emv, epos)
    patches = []
    for _ in range(npatch):
        bi, epos = _read_uv(emv, epos)
        off, epos = _read_uv(emv, epos)
        pb, epos = _read_bytes(emv, epos)
        patches.append((bi, off, pb))

    out = bytearray()
    row0 = bi = pi = 0
    for seg in segments:
        if seg[0] == 0:
            out.extend(seg[1])
        else:
            _, brows, blen, bufs = seg
            body = bytearray(_reconstruct_ipc_body_py(tbl, row0, brows, blen, bufs))
            while pi < len(patches) and patches[pi][0] == bi:
                _, off, pb = patches[pi]
                body[off : off + len(pb)] = pb
                pi += 1
            out.extend(body)
            row0 += brows
            bi += 1
    return bytes(out)


# ================================================================================================
# Public Python entrypoints: aura.port(...) and aura.revert(...)
# ================================================================================================


def _refuse_itself(src: Any, dst: Any) -> None:
    if dst is None or isinstance(src, (bytes, bytearray, memoryview)) or not os.path.exists(dst):
        return
    if os.path.samefile(src, dst):
        raise ValueError(f"the output {os.fspath(dst)!r} is the input itself")


def port(
    src: str | os.PathLike[str] | bytes,
    dst: str | os.PathLike[str] | None = None,
    *,
    entry: str | None = None,
    name_hint: str | None = None,
    **write_kwargs: Any,
) -> dict[str, Any]:
    """One-shot lossless port into an `.aura` file with a verified `source.revert` attachment.

    Supports Tier 1 (CSV/TSV), Tier 2 (uncompressed Arrow IPC), Tier 3a (`.gz`/`.zst`/`.zip`
    wrappers with inner payload SHA-256 + outer archive SHA-256), and Tier 3b (Parquet / tparquet
    / Vortex with the `ACAN2` hash of the table's content). For JSON/NDJSON and raw DBN, uses the same
    `source.revert` binary specification shared with the Rust `aura port` CLI.
    """
    import aura as aura_mod

    if isinstance(src, (bytes, bytearray, memoryview)):
        raw = bytes(src)
        hint = name_hint
    else:
        p = Path(src)
        _refuse_itself(p, dst)
        raw = p.read_bytes()
        hint = name_hint or str(p)

    unwrap = _unwrap_outer(raw, hint, entry)
    payload = unwrap["payload"]
    kind = _detect_kind(payload, unwrap["inner_name"])
    payload_sha = hashlib.sha256(payload).digest()

    if kind == KIND_CSV:
        aura_bytes, nexc = _port_csv_py(payload, payload_sha, unwrap, aura_mod, write_kwargs)
        verify_sha = payload_sha
        canonical_only = False
    elif kind == KIND_ARROW_IPC:
        aura_bytes, nexc = _port_arrow_ipc_py(payload, payload_sha, unwrap, aura_mod, write_kwargs)
        verify_sha = payload_sha
        canonical_only = False
    elif kind == KIND_COLUMNAR:
        aura_bytes, verify_sha = _port_columnar_py(payload, unwrap["inner_name"], aura_mod, write_kwargs)
        nexc = 0
        canonical_only = True
    else:
        raise NotImplementedError(
            f"Python aura.port() handles CSV/TSV, Arrow IPC, .gz/.zst/.zip, Parquet/tparquet/Vortex directly; "
            f"use the `aura port` CLI for {_KIND_LABELS.get(kind, kind)} (or pass an Arrow/Parquet table)"
        )

    if not canonical_only:
        rebuilt, rev_rep = revert(aura_bytes, verify=True, _return_bytes=True)
        if hashlib.sha256(rebuilt).digest() != verify_sha or len(rebuilt) != len(payload):
            raise RuntimeError("write-side revert SHA-256 verification failed")
        assert rev_rep["verified"]

    if dst is not None:
        out_p = Path(dst)
        tmp_p = out_p.with_name(f".{out_p.name}.port-tmp-{os.getpid()}")
        tmp_p.write_bytes(aura_bytes)
        os.replace(tmp_p, out_p)

    return {
        "source_kind": _KIND_LABELS[kind],
        "outer_kind": _OUTER_LABELS.get(unwrap["outer_kind"]),
        "payload_sha256": verify_sha.hex(),
        "payload_bytes": 0 if canonical_only else len(payload),
        "outer_sha256": unwrap["outer_sha256"].hex() if unwrap["outer_sha256"] else None,
        "outer_bytes": unwrap["outer_bytes"],
        "inner_name": unwrap["inner_name"],
        "aura_bytes": len(aura_bytes),
        "exceptions": nexc,
        "verified": True,
        **({"bytes": aura_bytes} if dst is None else {}),
    }


def revert(
    src: str | os.PathLike[str] | bytes,
    dst: str | os.PathLike[str] | None = None,
    *,
    to: str | None = None,
    verify: bool = True,
    _return_bytes: bool = False,
) -> Any:
    """Restore an `.aura` file's original payload from its `source.revert` attachment and verify SHA-256.

    Pass `to='parquet'` or `to='vortex'` for Tier 3b lossless schema/metadata-preserving export
    verified via the recorded hash of the table's content.
    """
    import aura as aura_mod

    _refuse_itself(src, dst)
    if to is not None:
        out_bytes, rep = _revert_columnar_py(src, to, verify, aura_mod)
    else:
        raw_att = aura_mod.read_attachment(src, REVERT_ATTACHMENT)
        env = _decode_envelope(raw_att)
        if env["canonical_only"]:
            raise ValueError("this file was ported from Parquet/Vortex; pass to='parquet' or to='vortex'")
        tbl = aura_mod.read(src, as_arrow=True)
        sk = env["source_kind"]
        if sk == KIND_CSV:
            out_bytes = _revert_csv_py(tbl, env)
        elif sk == KIND_ARROW_IPC:
            out_bytes = _revert_arrow_ipc_py(tbl, env)
        else:
            raise NotImplementedError(
                f"Python aura.revert() currently reverts CSV/TSV, Arrow IPC, and Parquet/Vortex; "
                f"use `aura revert` CLI for {_KIND_LABELS.get(sk, sk)}"
            )
        got_sha = hashlib.sha256(out_bytes).digest()
        if verify and (got_sha != env["payload_sha256"] or len(out_bytes) != env["payload_bytes"]):
            raise RuntimeError(
                f"SHA-256 verification failed on revert: expected {env['payload_sha256'].hex()} "
                f"({env['payload_bytes']} B), got {got_sha.hex()} ({len(out_bytes)} B)"
            )
        rep = {
            "source_kind": _KIND_LABELS[sk],
            "outer_kind": _OUTER_LABELS.get(env["outer_kind"]),
            "sha256": got_sha.hex(),
            "bytes_written": len(out_bytes),
            "outer_sha256": env["outer_sha256"].hex() if env["outer_sha256"] else None,
            "inner_name": env["inner_name"],
            "verified": got_sha == env["payload_sha256"] and len(out_bytes) == env["payload_bytes"],
        }

    if dst is not None:
        out_p = Path(dst)
        tmp_p = out_p.with_name(f".{out_p.name}.revert-tmp-{os.getpid()}")
        tmp_p.write_bytes(out_bytes)
        os.replace(tmp_p, out_p)

    if _return_bytes:
        return out_bytes, rep
    if dst is None:
        rep["bytes"] = out_bytes
    return rep
