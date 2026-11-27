"""Aura — Fast, compact, 2-axis columnar & stateful event format for Python.

Everyday API:
    import aura

    aura.write("trades.aura", df)
    cols  = aura.read("trades.aura", columns=["ts", "price"], start=t0, end=t1)
    top10 = aura.read("book.aura", start=t0, end=t1, depth=10)
    for blk in aura.scan("trades.aura"):
        ...
"""

from __future__ import annotations

import ctypes
import re
from ctypes import POINTER, byref, c_char_p, c_int64, c_uint8, c_uint32, c_void_p
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Iterable, Iterator, Mapping

import numpy as np

from ._core import (
    AURA_CTX_AUTO,
    AURA_CTX_DEPTH8,
    AURA_CTX_DT6,
    AURA_CTX_DT_FLIP4,
    AURA_CTX_NONE,
    AURA_DEFAULT_BLOCK,
    AURA_KEY_GROUP_PRICE,
    AURA_KIND_BOOL,
    AURA_KIND_BYTES16,
    AURA_KIND_FLOAT64,
    AURA_KIND_INT64,
    AURA_KIND_STR,
    AURA_MAX_SLOTS,
    AURA_OP_AUTO,
    AURA_OP_CLAMP_HI,
    AURA_OP_CLAMP_LO,
    AURA_OP_DIFF,
    AURA_OP_FLIP,
    AURA_OP_GRID,
    AURA_OP_LADDER,
    AURA_OP_RAW,
    AURA_OP_SIGNED_STEP,
    AURA_OP_STATE,
    AURA_OP_STEP,
    AURA_PROFILE_DEFAULT,
    AURA_PROFILE_FAST,
    AURA_PROFILE_SMALL,
    AURA_SF_NULLABLE,
    AURA_SF_SNAP_CLEAR,
    AURA_SF_UNSIGNED,
    AuraColInC,
    AuraColOutC,
    AuraMaskC,
    AuraSchemaC,
    load_lib,
)

__all__ = [
    "AuraError",
    "Schema",
    "Writer",
    "book",
    "candles",
    "info",
    "quotes",
    "read",
    "scan",
    "trades",
    "write",
    "write_bytes",
]

_PROFILES = {
    "fast": AURA_PROFILE_FAST,
    "default": AURA_PROFILE_DEFAULT,
    "small": AURA_PROFILE_SMALL,
}

_OP_NAMES = {
    0: "raw", 1: "step", 2: "grid", 3: "signed_step", 4: "flip",
    5: "diff", 6: "diff_prev", 7: "clamp_hi", 8: "clamp_lo",
    9: "product", 10: "ladder", 11: "state", 255: "auto",
}

_CTX_NAMES = {
    0: "none", 1: "zero2", 2: "dt6", 3: "dt_flip4",
    4: "sign3", 5: "depth8", 6: "price_path5", 255: "auto",
}

_KIND_NAMES = {0: "int64", 1: "float64", 2: "bool", 3: "bytes16", 4: "str"}


class AuraError(RuntimeError):
    """Raised on corrupt `.aura` files, schema errors, or I/O failures."""


def _check(rc: int) -> None:
    if rc != 0:
        lib = load_lib()
        msg = lib.aura_strerror(rc)
        text = msg.decode("utf-8", errors="replace") if msg else f"error {rc}"
        raise AuraError(text)


def _parse_ts(val: int | str | datetime | None) -> int | None:
    if val is None:
        return None
    if isinstance(val, (int, np.integer)):
        return int(val)
    if isinstance(val, datetime):
        dt = val if val.tzinfo else val.replace(tzinfo=timezone.utc)
        return int(dt.timestamp() * 1000)
    if isinstance(val, str):
        s = val.strip()
        if s.endswith("Z"):
            s = s[:-1] + "+00:00"
        dt = datetime.fromisoformat(s)
        if dt.tzinfo is None:
            dt = dt.replace(tzinfo=timezone.utc)
        return int(dt.timestamp() * 1000)
    raise TypeError(f"Unsupported timestamp filter: {val!r}")


def _parse_type_spec(spec: str) -> tuple[int, int, int, int]:
    """Parse plain-English column type string -> (phys_kind, scale, flags, domain)."""
    s = spec.strip().lower()
    nullable = AURA_SF_NULLABLE if s.endswith("?") else 0
    if nullable:
        s = s[:-1].strip()
    m = re.match(r"^([a-z0-9_]+)(?:\((\d+)\))?$", s)
    if not m:
        raise ValueError(f"Invalid Aura column type spec: {spec!r}")
    base, arg = m.group(1), m.group(2)
    dec = int(arg) if arg is not None else None

    if base in ("ts", "timestamp", "time"):
        return AURA_KIND_INT64, dec or 0, nullable, 1
    if base in ("side", "bool", "flag"):
        return AURA_KIND_BOOL, 0, nullable, 0
    if base == "snapshot":
        return AURA_KIND_BOOL, 0, nullable | AURA_SF_SNAP_CLEAR, 0
    if base in ("price", "px"):
        return AURA_KIND_INT64, 2 if dec is None else dec, nullable, 2
    if base in ("qty", "size", "volume", "vol"):
        return AURA_KIND_INT64, 4 if dec is None else dec, nullable | AURA_SF_UNSIGNED, 3
    if base in ("uint", "count", "cnt"):
        return AURA_KIND_INT64, dec or 0, nullable | AURA_SF_UNSIGNED, 5
    if base in ("seq", "id"):
        return AURA_KIND_INT64, 0, nullable, 4
    if base in ("int", "int64", "i64"):
        return AURA_KIND_INT64, dec or 0, nullable, 0
    if base in ("float", "float64", "f64"):
        return AURA_KIND_FLOAT64, (255 if dec is None else dec), nullable, 0
    if base in ("uuid", "bytes16"):
        return AURA_KIND_BYTES16, 0, nullable, 0
    if base in ("str", "string", "symbol"):
        return AURA_KIND_STR, 0, nullable, 0
    raise ValueError(f"Unknown Aura column type: {spec!r}")


class Schema:
    """User-friendly schema wrapper around `AuraSchemaC`."""

    def __init__(
        self,
        columns: Mapping[str, str] | None = None,
        *,
        child_columns: Mapping[str, str] | None = None,
        groups: Iterable[tuple[str, int]] | None = None,
        block_size: int = AURA_DEFAULT_BLOCK,
        profile: str = "default",
        _raw: AuraSchemaC | None = None,
    ) -> None:
        lib = load_lib()
        if _raw is not None:
            self._raw = AuraSchemaC()
            ctypes.memmove(byref(self._raw), byref(_raw), ctypes.sizeof(AuraSchemaC))
            return

        self._raw = AuraSchemaC()
        lib.aura_schema_init(byref(self._raw))
        self._raw.block_target = int(block_size)
        self._raw.profile = _PROFILES.get(profile, AURA_PROFILE_DEFAULT)

        if groups is not None:
            glist = list(groups)
            self._raw.num_groups = len(glist)
            for i, (gname, gdir) in enumerate(glist):
                self._raw.group_names[i].value = gname.encode("utf-8")
                self._raw.group_dirs[i] = int(gdir)

        if columns:
            for name, spec in columns.items():
                self.add_column(name, spec, axis=0)
        if child_columns:
            for name, spec in child_columns.items():
                self.add_column(name, spec, axis=1)

    def add_column(
        self,
        name: str,
        spec: str,
        *,
        axis: int = 0,
        pred_op: int = AURA_OP_AUTO,
        ref_a: int = 0xFF,
        ref_b: int = 0xFF,
        ctx_mode: int = AURA_CTX_AUTO,
        ctx_slot: int = 0xFF,
    ) -> int:
        lib = load_lib()
        pk, sc, fl, dom = _parse_type_spec(spec)
        idx = lib.aura_schema_add_slot(
            byref(self._raw),
            name.encode("utf-8"),
            pk,
            axis,
            sc,
            fl,
            pred_op,
            ref_a,
            ref_b,
            ctx_mode,
            ctx_slot,
        )
        _check(0 if idx >= 0 else idx)
        self._raw.slots[idx].unit_domain = dom
        if self._raw.ts_slot < 0 and axis == 0 and dom == 1:
            self._raw.ts_slot = idx
        return idx

    @property
    def names(self) -> list[str]:
        return [
            self._raw.slots[i].name.decode("utf-8", errors="replace")
            for i in range(self._raw.num_slots)
        ]


def trades(price_decimals: int = 2, qty_decimals: int = 4, *, with_seq: bool = False) -> Schema:
    """Preset schema for trade ticks (`ts`, `side`, `price`, `qty`, optional `seq`)."""
    s = Schema()
    s.add_column("ts", "timestamp", pred_op=AURA_OP_STEP, ctx_mode=AURA_CTX_NONE)
    s.add_column("side", "side", pred_op=AURA_OP_FLIP, ctx_mode=AURA_CTX_DT6, ctx_slot=0)
    s.add_column(
        "price", f"price({price_decimals})",
        pred_op=AURA_OP_SIGNED_STEP, ref_a=1, ctx_mode=AURA_CTX_DT_FLIP4, ctx_slot=0,
    )
    s.add_column("qty", f"qty({qty_decimals})", pred_op=AURA_OP_RAW, ctx_mode=AURA_CTX_NONE)
    if with_seq:
        s.add_column("seq", "seq", pred_op=AURA_OP_STEP, ctx_mode=AURA_CTX_DT6, ctx_slot=0)
    return s


def candles(price_decimals: int = 2, qty_decimals: int = 4) -> Schema:
    """Preset schema for OHLCV bars (`ts`, `open`, `close`, `high`, `low`, `volume`)."""
    s = Schema()
    s.add_column("ts", "timestamp", pred_op=AURA_OP_GRID, ctx_mode=AURA_CTX_NONE)
    s.add_column("open", f"price({price_decimals})", pred_op=AURA_OP_STEP, ctx_mode=AURA_CTX_NONE)
    s.add_column("close", f"price({price_decimals})", pred_op=AURA_OP_DIFF, ref_a=1, ctx_mode=AURA_CTX_NONE)
    s.add_column("high", f"price({price_decimals})", pred_op=AURA_OP_CLAMP_HI, ref_a=1, ref_b=2, ctx_mode=AURA_CTX_NONE)
    s.add_column("low", f"price({price_decimals})", pred_op=AURA_OP_CLAMP_LO, ref_a=1, ref_b=2, ctx_mode=AURA_CTX_NONE)
    s.add_column("volume", f"qty({qty_decimals})", pred_op=AURA_OP_RAW, ctx_mode=AURA_CTX_NONE)
    return s


def quotes(price_decimals: int = 2, qty_decimals: int = 4) -> Schema:
    """Preset schema for top-of-book BBO quotes (`ts`, `bid_px`, `ask_px`, `bid_qty`, `ask_qty`)."""
    s = Schema()
    s.add_column("ts", "timestamp", pred_op=AURA_OP_STEP, ctx_mode=AURA_CTX_NONE)
    s.add_column("bid_px", f"price({price_decimals})", pred_op=AURA_OP_STEP, ctx_mode=AURA_CTX_NONE)
    s.add_column("ask_px", f"price({price_decimals})", pred_op=AURA_OP_DIFF, ref_a=1, ctx_mode=AURA_CTX_NONE)
    s.add_column("bid_qty", f"qty({qty_decimals})", pred_op=AURA_OP_RAW, ctx_mode=AURA_CTX_NONE)
    s.add_column("ask_qty", f"qty({qty_decimals})", pred_op=AURA_OP_RAW, ctx_mode=AURA_CTX_NONE)
    return s


def book(
    price_decimals: int = 2,
    qty_decimals: int = 4,
    *,
    extra_parent: Mapping[str, str] | None = None,
    extra_child: Mapping[str, str] | None = None,
) -> Schema:
    """Preset 2-axis schema for L2 Order Books (with arbitrary extra parent/level columns!)."""
    s = Schema(groups=[("bids", -1), ("asks", 1)])
    s._raw.key_mode = AURA_KEY_GROUP_PRICE
    s.add_column("ts", "timestamp", pred_op=AURA_OP_STEP, ctx_mode=AURA_CTX_NONE)
    s.add_column("is_snapshot", "snapshot", pred_op=AURA_OP_FLIP, ctx_mode=AURA_CTX_NONE)
    if extra_parent:
        for k, spec in extra_parent.items():
            s.add_column(k, spec, axis=0)
    px_idx = s.add_column("price", f"price({price_decimals})", axis=1, pred_op=AURA_OP_LADDER, ctx_mode=AURA_CTX_DEPTH8)
    s.add_column("qty", f"qty({qty_decimals})", axis=1, pred_op=AURA_OP_STATE, ref_a=px_idx, ctx_mode=AURA_CTX_DEPTH8)
    if extra_child:
        for k, spec in extra_child.items():
            s.add_column(k, spec, axis=1)
    return s


def _detect_float_scale(arr: np.ndarray) -> int:
    """Detect exact decimal scale 0..8 on a float64 sample if values sit cleanly on a decimal grid."""
    if arr.size == 0:
        return 0
    sub = arr[: min(arr.size, 1024)]
    finite = sub[np.isfinite(sub)]
    if finite.size == 0:
        return 255
    if np.max(np.abs(finite)) > 4e15:
        return 255
    for sc in range(0, 9):
        mul = 10.0 ** sc
        scaled = finite * mul
        if np.max(np.abs(scaled)) > 4e17:
            return 255
        if np.all(np.abs(scaled - np.rint(scaled)) <= 1e-9 * np.maximum(1.0, np.abs(scaled))):
            return sc
    return 255


def _normalize_column(col: Any) -> tuple[np.ndarray, np.ndarray | None, int, int, list[str] | None]:
    """Convert NumPy array / PyArrow Array / list -> (contiguous_buf, nulls_u8, phys_kind, scale, str_dict)."""
    try:
        import pyarrow as pa
        import pyarrow.compute as pc
    except ImportError:
        pa = None  # type: ignore

    nulls: np.ndarray | None = None
    if pa is not None and isinstance(col, (pa.Array, pa.ChunkedArray)):
        if isinstance(col, pa.ChunkedArray):
            col = col.combine_chunks()
        if col.null_count > 0:
            nulls = np.asarray(pc.is_null(col).to_numpy(zero_copy_only=False), dtype=np.uint8)
            # Fill nulls with benign zero/empty for value extraction
        t = col.type
        if pa.types.is_boolean(t):
            arr = np.asarray(col.fill_null(False).to_numpy(zero_copy_only=False), dtype=np.uint8)
            return np.ascontiguousarray(arr), nulls, AURA_KIND_BOOL, 0, None
        if pa.types.is_timestamp(t):
            arr = np.asarray(col.fill_null(0).cast(pa.int64()).to_numpy(zero_copy_only=False), dtype=np.int64)
            return np.ascontiguousarray(arr), nulls, AURA_KIND_INT64, 0, None
        if pa.types.is_integer(t):
            arr = np.asarray(col.fill_null(0).to_numpy(zero_copy_only=False), dtype=np.int64)
            return np.ascontiguousarray(arr), nulls, AURA_KIND_INT64, 0, None
        if pa.types.is_decimal(t):
            # Extract unscaled int64 directly from Decimal128 little-endian 16-byte buffer when it fits in int64!
            scale = t.scale
            filled = col.fill_null(0) if col.null_count > 0 else col
            buf = filled.buffers()[1]
            raw16 = np.frombuffer(buf, dtype=np.int64).reshape(-1, 2)[col.offset : col.offset + len(col)]
            hi = raw16[:, 1]
            lo = raw16[:, 0]
            # Sign-extended int64 fits iff hi == (lo >> 63)
            if np.all(hi == (lo >> 63)):
                return np.ascontiguousarray(lo), nulls, AURA_KIND_FLOAT64, scale, None
            arr = np.asarray(filled.cast(pa.float64()).to_numpy(zero_copy_only=False), dtype=np.float64)
            return np.ascontiguousarray(arr), nulls, AURA_KIND_FLOAT64, _detect_float_scale(arr), None
        if pa.types.is_floating(t):
            arr = np.asarray(col.to_numpy(zero_copy_only=False), dtype=np.float64)
            if nulls is None and np.any(np.isnan(arr)):
                pass  # NaN preserved via scale=255 or nullable
            return np.ascontiguousarray(arr), nulls, AURA_KIND_FLOAT64, _detect_float_scale(arr), None
        if pa.types.is_fixed_size_binary(t) and t.byte_width == 16:
            filled = col.fill_null(b"\x00" * 16) if col.null_count > 0 else col
            buf = filled.buffers()[1]
            raw = np.frombuffer(buf, dtype=np.uint8)[col.offset * 16 : (col.offset + len(col)) * 16]
            return np.ascontiguousarray(raw), nulls, AURA_KIND_BYTES16, 0, None
        if pa.types.is_string(t) or pa.types.is_large_string(t) or pa.types.is_dictionary(t):
            enc = col.dictionary_encode() if not pa.types.is_dictionary(t) else col
            dvals = [s or "" for s in enc.dictionary.to_pylist()]
            ids = np.asarray(enc.indices.fill_null(0).to_numpy(zero_copy_only=False), dtype=np.int32)
            return np.ascontiguousarray(ids), nulls, AURA_KIND_STR, 0, dvals

    arr = np.asarray(col)
    if arr.dtype == np.bool_:
        return np.ascontiguousarray(arr.astype(np.uint8)), None, AURA_KIND_BOOL, 0, None
    if np.issubdtype(arr.dtype, np.datetime64):
        return np.ascontiguousarray(arr.astype("int64")), None, AURA_KIND_INT64, 0, None
    if np.issubdtype(arr.dtype, np.integer):
        return np.ascontiguousarray(arr.astype(np.int64)), None, AURA_KIND_INT64, 0, None
    if np.issubdtype(arr.dtype, np.floating):
        f64 = np.ascontiguousarray(arr.astype(np.float64))
        return f64, None, AURA_KIND_FLOAT64, _detect_float_scale(f64), None
    if arr.dtype == np.dtype("V16") or (arr.dtype == np.uint8 and arr.ndim == 2 and arr.shape[1] == 16):
        return np.ascontiguousarray(arr.view(np.uint8).reshape(-1)), None, AURA_KIND_BYTES16, 0, None
    if arr.dtype.kind in ("U", "S", "O"):
        uniq, inv = np.unique(np.asarray(arr, dtype=str), return_inverse=True)
        return np.ascontiguousarray(inv.astype(np.int32)), None, AURA_KIND_STR, 0, uniq.tolist()

    raise TypeError(f"Unsupported column dtype: {arr.dtype}")


def _extract_input_dict(data: Any) -> dict[str, Any]:
    if isinstance(data, Mapping):
        return dict(data)
    # PyArrow Table / RecordBatch
    if hasattr(data, "column_names") and hasattr(data, "column"):
        return {name: data.column(name) for name in data.column_names}
    # Polars DataFrame
    if hasattr(data, "to_arrow") and callable(data.to_arrow):
        tbl = data.to_arrow()
        return {name: tbl.column(name) for name in tbl.column_names}
    # Pandas DataFrame
    if hasattr(data, "columns") and hasattr(data, "__getitem__"):
        return {str(c): data[c].to_numpy() for c in data.columns}
    raise TypeError(f"Unsupported input table type: {type(data)!r}")


def _group_flat_book(
    cols: dict[str, Any],
    parent_keys: Iterable[str],
    side_col: str,
) -> tuple[dict[str, Any], list[tuple[str, int, np.ndarray]], dict[str, Any]]:
    """Auto-group flat `(ts, side, price, qty, ...)` orderbook arrays into 2-axis Parent + Child."""
    pkeys = list(parent_keys)
    ts_arr = np.asarray(cols[pkeys[0]])
    side_raw = np.asarray(cols[side_col]).astype(np.uint8)
    n = len(ts_arr)
    if n == 0:
        return ({k: cols[k] for k in pkeys}, [("bids", -1, np.zeros(0, np.int64)), ("asks", 1, np.zeros(0, np.int64))],
                {k: v for k, v in cols.items() if k not in pkeys and k != side_col})

    # Message boundary wherever any parent key changes or side switches from ask(1) back to bid(0)
    msg_chg = np.zeros(n, dtype=bool)
    msg_chg[0] = True
    for pk in pkeys:
        a = np.asarray(cols[pk])
        msg_chg[1:] |= a[1:] != a[:-1]
    msg_starts = np.flatnonzero(msg_chg)
    msg_ends = np.empty_like(msg_starts)
    msg_ends[:-1] = msg_starts[1:]
    msg_ends[-1] = n
    m_rows = len(msg_starts)

    # Ensure within each message bids(0) precede asks(1)
    order = np.arange(n, dtype=np.int64)
    nbids = np.zeros(m_rows, dtype=np.int64)
    nasks = np.zeros(m_rows, dtype=np.int64)
    for m in range(m_rows):
        s0, s1 = int(msg_starts[m]), int(msg_ends[m])
        seg_s = side_raw[s0:s1]
        n1 = int(np.sum(seg_s != 0))
        n0 = (s1 - s0) - n1
        nbids[m] = n0
        nasks[m] = n1
        if n0 > 0 and n1 > 0 and np.any(seg_s[:n0] != 0):
            order[s0:s1] = s0 + np.argsort(seg_s, kind="stable")

    p_dict = {pk: np.asarray(cols[pk])[msg_starts] for pk in pkeys}
    c_dict = {
        k: np.asarray(v)[order]
        for k, v in cols.items()
        if k not in pkeys and k != side_col
    }
    return p_dict, [("bids", -1, nbids), ("asks", 1, nasks)], c_dict


class Writer:
    """Streaming `.aura` writer for files or in-memory bytes."""

    def __init__(
        self,
        path: str | Path | None,
        schema: Schema,
        *,
        metadata: Mapping[str, bytes | str] | None = None,
    ) -> None:
        self._lib = load_lib()
        self._schema = schema
        self._ptr = c_void_p()
        self._in_mem = path is None
        self._closed = False
        if path is None:
            _check(self._lib.aura_writer_open_buf(byref(self._ptr), byref(schema._raw)))
        else:
            _check(self._lib.aura_writer_open_file(byref(self._ptr), str(path).encode("utf-8"), byref(schema._raw)))
        if metadata:
            for k, v in metadata.items():
                vb = v.encode("utf-8") if isinstance(v, str) else bytes(v)
                arr = (c_uint8 * len(vb)).from_buffer_copy(vb) if vb else None
                _check(self._lib.aura_writer_set_meta(self._ptr, k.encode("utf-8"), arr, len(vb)))

    def write_batch(
        self,
        parent_cols: Mapping[str, Any],
        *,
        groups: list[tuple[str, int, np.ndarray]] | None = None,
        child_cols: Mapping[str, Any] | None = None,
    ) -> None:
        nslots = self._schema._raw.num_slots
        cin = (AuraColInC * nslots)()
        keep_alive: list[Any] = []
        p_rows = 0
        c_rows = 0

        for idx in range(nslots):
            sl = self._schema._raw.slots[idx]
            nm = sl.name.decode("utf-8")
            src_map = parent_cols if sl.axis == 0 else (child_cols or parent_cols)
            buf, nulls, pk, _sc, sdict = _normalize_column(src_map[nm])
            if sl.axis == 0:
                p_rows = len(buf) // (16 if pk == AURA_KIND_BYTES16 else 1)
            else:
                c_rows = len(buf) // (16 if pk == AURA_KIND_BYTES16 else 1)

            if sdict is not None:
                c_strs = (c_char_p * len(sdict))(*[s.encode("utf-8") for s in sdict])
                keep_alive.append(c_strs)
                self._lib.aura_writer_set_str_dict(self._ptr, idx, c_strs, len(sdict))

            # Match float vs int64 expectation of schema slot
            is_f64 = 1 if buf.dtype == np.float64 else 0
            if is_f64 and sl.scale == 255:
                buf = buf.view(np.int64)
                is_f64 = 0
            keep_alive.append(buf)
            cin[idx].data = buf.ctypes.data_as(c_void_p)
            cin[idx].input_is_f64 = is_f64
            if nulls is not None:
                keep_alive.append(nulls)
                cin[idx].nulls = nulls.ctypes.data_as(POINTER(c_uint8))
            else:
                cin[idx].nulls = None

        gp = None
        if groups:
            ng = len(groups)
            gp = (POINTER(c_int64) * ng)()
            for g, (_gn, _gd, garr) in enumerate(groups):
                gc = np.ascontiguousarray(garr, dtype=np.int64)
                keep_alive.append(gc)
                gp[g] = gc.ctypes.data_as(POINTER(c_int64))
            c_rows = int(sum(int(np.sum(g[2])) for g in groups))

        _check(self._lib.aura_writer_write_batch(self._ptr, p_rows, c_rows, gp, cin))

    def finish(self) -> bytes | None:
        if self._closed:
            return None
        _check(self._lib.aura_writer_finish(self._ptr))
        out = None
        if self._in_mem:
            length = c_int64()
            ptr = self._lib.aura_writer_buf_data(self._ptr, byref(length))
            out = ctypes.string_at(ptr, length.value)
        self.close()
        return out

    def close(self) -> None:
        if not self._closed and self._ptr:
            self._lib.aura_writer_close(self._ptr)
            self._ptr = c_void_p()
            self._closed = True

    def __enter__(self) -> Writer:
        return self

    def __exit__(self, *exc: Any) -> None:
        if not self._closed:
            try:
                self.finish()
            finally:
                self.close()


def _prepare_write(
    data: Any,
    *,
    schema: Schema | None,
    child_data: Mapping[str, Any] | None,
    groups: list[tuple[str, int, np.ndarray]] | None,
    group_by: tuple[Iterable[str] | str, str] | None,
    profile: str,
    block_size: int,
) -> tuple[Schema, dict[str, Any], list[tuple[str, int, np.ndarray]] | None, dict[str, Any] | None]:
    p_cols = _extract_input_dict(data)
    c_cols = dict(child_data) if child_data is not None else None
    grps = groups

    if group_by is not None:
        pkeys, side_col = group_by
        if isinstance(pkeys, str):
            pkeys = [pkeys]
        p_cols, grps, c_cols = _group_flat_book(p_cols, pkeys, side_col)

    if schema is None:
        lib = load_lib()
        raw = AuraSchemaC()
        lib.aura_schema_init(byref(raw))
        raw.block_target = int(block_size)
        raw.profile = _PROFILES.get(profile, AURA_PROFILE_DEFAULT)
        if grps:
            raw.num_groups = len(grps)
            for i, (gn, gd, _) in enumerate(grps):
                raw.group_names[i].value = gn.encode("utf-8")
                raw.group_dirs[i] = int(gd)

        for nm, col in p_cols.items():
            _b, nulls, pk, sc, _sd = _normalize_column(col)
            fl = AURA_SF_NULLABLE if nulls is not None else 0
            if nm.lower() in ("is_snapshot", "snapshot") and pk == AURA_KIND_BOOL:
                fl |= AURA_SF_SNAP_CLEAR
            idx = lib.aura_schema_add_slot(
                byref(raw), nm.encode("utf-8"), pk, 0, sc, fl, AURA_OP_AUTO, 0xFF, 0xFF, AURA_CTX_AUTO, 0xFF
            )
            _check(0 if idx >= 0 else idx)

        if c_cols:
            for nm, col in c_cols.items():
                _b, nulls, pk, sc, _sd = _normalize_column(col)
                fl = AURA_SF_NULLABLE if nulls is not None else 0
                idx = lib.aura_schema_add_slot(
                    byref(raw), nm.encode("utf-8"), pk, 1, sc, fl, AURA_OP_AUTO, 0xFF, 0xFF, AURA_CTX_AUTO, 0xFF
                )
                _check(0 if idx >= 0 else idx)

        schema = Schema(_raw=raw)

    return schema, p_cols, grps, c_cols


def write(
    path: str | Path,
    data: Any,
    *,
    schema: Schema | None = None,
    child_data: Mapping[str, Any] | None = None,
    groups: list[tuple[str, int, np.ndarray]] | None = None,
    group_by: tuple[Iterable[str] | str, str] | None = None,
    profile: str = "default",
    block_size: int = AURA_DEFAULT_BLOCK,
    metadata: Mapping[str, bytes | str] | None = None,
) -> None:
    """Write a table/dict of columns to `.aura` with zero-config `AUTO` schema discovery."""
    sch, p_cols, grps, c_cols = _prepare_write(
        data, schema=schema, child_data=child_data, groups=groups,
        group_by=group_by, profile=profile, block_size=block_size,
    )
    with Writer(path, sch, metadata=metadata) as w:
        w.write_batch(p_cols, groups=grps, child_cols=c_cols)


def write_bytes(
    data: Any,
    *,
    schema: Schema | None = None,
    child_data: Mapping[str, Any] | None = None,
    groups: list[tuple[str, int, np.ndarray]] | None = None,
    group_by: tuple[Iterable[str] | str, str] | None = None,
    profile: str = "default",
    block_size: int = AURA_DEFAULT_BLOCK,
    metadata: Mapping[str, bytes | str] | None = None,
) -> bytes:
    """Encode a table/dict of columns into `.aura` bytes in memory."""
    sch, p_cols, grps, c_cols = _prepare_write(
        data, schema=schema, child_data=child_data, groups=groups,
        group_by=group_by, profile=profile, block_size=block_size,
    )
    w = Writer(None, sch, metadata=metadata)
    w.write_batch(p_cols, groups=grps, child_cols=c_cols)
    res = w.finish()
    assert res is not None
    return res


def info(source: str | Path | bytes | memoryview) -> dict[str, Any]:
    """Return container metadata, block counts, and resolved slot descriptors."""
    lib = load_lib()
    fptr = c_void_p()
    keep = None
    if isinstance(source, (bytes, bytearray, memoryview)):
        keep = np.frombuffer(source, dtype=np.uint8)
        _check(lib.aura_file_open_mem(byref(fptr), keep.ctypes.data_as(POINTER(c_uint8)), keep.size, 1))
    else:
        _check(lib.aura_file_open_path(byref(fptr), str(source).encode("utf-8"), 1))
    try:
        sc = lib.aura_file_schema(fptr).contents
        slots = []
        for i in range(sc.num_slots):
            sl = sc.slots[i]
            slots.append({
                "index": i,
                "name": sl.name.decode("utf-8", errors="replace"),
                "axis": "parent" if sl.axis == 0 else "child",
                "kind": _KIND_NAMES.get(sl.phys_kind, str(sl.phys_kind)),
                "scale": int(sl.scale),
                "predictor": _OP_NAMES.get(sl.pred_op, str(sl.pred_op)),
                "ref_a": None if sl.ref_a == 0xFF else int(sl.ref_a),
                "ref_b": None if sl.ref_b == 0xFF else int(sl.ref_b),
                "context": _CTX_NAMES.get(sl.ctx_mode, str(sl.ctx_mode)),
            })
        meta = {}
        for m in range(lib.aura_file_meta_count(fptr)):
            k = lib.aura_file_meta_key(fptr, m).decode("utf-8", errors="replace")
            vlen = c_uint32()
            vp = lib.aura_file_meta_val(fptr, m, byref(vlen))
            meta[k] = ctypes.string_at(vp, vlen.value) if vlen.value else b""
        return {
            "parent_rows": int(lib.aura_file_parent_rows(fptr)),
            "child_rows": int(lib.aura_file_child_rows(fptr)),
            "num_blocks": int(lib.aura_file_num_blocks(fptr)),
            "block_target": int(sc.block_target),
            "num_groups": int(sc.num_groups),
            "slots": slots,
            "metadata": meta,
        }
    finally:
        lib.aura_file_close(fptr)


def read(
    source: str | Path | bytes | memoryview,
    *,
    columns: Iterable[str] | None = None,
    start: int | str | datetime | None = None,
    end: int | str | datetime | None = None,
    depth: int | None = None,
    as_arrow: bool = False,
    as_float: bool = True,
    threads: int = 0,
    verify_crc: bool = True,
) -> Any:
    """Read an `.aura` file or buffer (full, projected columns, time slice, or `depth=K` book view)."""
    lib = load_lib()
    fptr = c_void_p()
    keep_buf = None
    if isinstance(source, (bytes, bytearray, memoryview)):
        keep_buf = np.frombuffer(source, dtype=np.uint8)
        _check(lib.aura_file_open_mem(byref(fptr), keep_buf.ctypes.data_as(POINTER(c_uint8)), keep_buf.size, int(verify_crc)))
    else:
        _check(lib.aura_file_open_path(byref(fptr), str(source).encode("utf-8"), int(verify_crc)))

    try:
        sc = lib.aura_file_schema(fptr).contents
        nslots = int(sc.num_slots)
        t_lo = _parse_ts(start)
        t_hi = _parse_ts(end)

        b0, b1, pr, cr = c_int64(), c_int64(), c_int64(), c_int64()
        _check(lib.aura_file_select_blocks(
            fptr,
            int(t_lo is not None), int(t_lo or 0),
            int(t_hi is not None), int(t_hi or 0),
            byref(b0), byref(b1), byref(pr), byref(cr),
        ))
        p_rows, c_rows = int(pr.value), int(cr.value)

        # Materialized Top-K L2 Order Book Snapshot Mode (`depth=1` BBO or `depth=10` Top-10)
        if depth is not None:
            k = int(depth)
            ts_arr = np.empty(p_rows, dtype=np.int64)
            dt = np.float64 if as_float else np.int64
            bid_px = np.empty((p_rows, k), dtype=dt)
            bid_qty = np.empty((p_rows, k), dtype=dt)
            ask_px = np.empty((p_rows, k), dtype=dt)
            ask_qty = np.empty((p_rows, k), dtype=dt)
            if p_rows > 0:
                _check(lib.aura_file_read_depth(
                    fptr, b0.value, b1.value, k, int(as_float),
                    ts_arr.ctypes.data_as(POINTER(c_int64)),
                    bid_px.ctypes.data_as(c_void_p),
                    bid_qty.ctypes.data_as(c_void_p),
                    ask_px.ctypes.data_as(c_void_p),
                    ask_qty.ctypes.data_as(c_void_p),
                    int(threads), int(verify_crc),
                ))
            if (t_lo is not None or t_hi is not None) and p_rows > 0:
                mask = np.ones(p_rows, dtype=bool)
                if t_lo is not None:
                    mask &= ts_arr >= t_lo
                if t_hi is not None:
                    mask &= ts_arr <= t_hi
                if not np.all(mask):
                    ts_arr = ts_arr[mask]
                    bid_px, bid_qty = bid_px[mask], bid_qty[mask]
                    ask_px, ask_qty = ask_px[mask], ask_qty[mask]
            return {
                "ts": ts_arr,
                "bid_px": bid_px,
                "bid_qty": bid_qty,
                "ask_px": ask_px,
                "ask_qty": ask_qty,
            }

        slot_names = [sc.slots[i].name.decode("utf-8", errors="replace") for i in range(nslots)]
        if columns is not None:
            req_names = list(columns)
            name_to_idx = {nm: i for i, nm in enumerate(slot_names)}
            order = []
            want_mask = 0
            for nm in req_names:
                if nm not in name_to_idx:
                    raise ValueError(f"Unknown column {nm!r}; available: {slot_names}")
                idx = name_to_idx[nm]
                order.append(idx)
                want_mask |= 1 << idx
        else:
            order = list(range(nslots))
            want_mask = (1 << nslots) - 1

        decode_mask = want_mask
        ts_idx = int(sc.ts_slot) if sc.ts_slot >= 0 else None
        if (t_lo is not None or t_hi is not None) and ts_idx is not None:
            decode_mask |= 1 << ts_idx

        outs_c = (AuraColOutC * AURA_MAX_SLOTS)()
        arrays: dict[int, np.ndarray] = {}
        pa_bufs: dict[int, Any] = {}
        null_arrays: dict[int, np.ndarray] = {}
        pa_mod = None
        if as_arrow:
            import pyarrow as pa_mod

        for i in range(nslots):
            if not (decode_mask & (1 << i)):
                continue
            sl = sc.slots[i]
            nrows = p_rows if sl.axis == 0 else c_rows
            if sl.slot_flags & AURA_SF_NULLABLE:
                nb = np.empty(nrows, dtype=np.uint8)
                null_arrays[i] = nb
                outs_c[i].nulls = nb.ctypes.data_as(POINTER(c_uint8))

            use_f64 = (
                sl.phys_kind == AURA_KIND_FLOAT64
                or (as_float and sl.phys_kind == AURA_KIND_INT64 and sl.scale > 0)
            ) and not (i == ts_idx and not (want_mask & (1 << i)))
            if not as_float and sl.phys_kind == AURA_KIND_FLOAT64 and sl.scale != 255:
                use_f64 = False

            if pa_mod is not None and p_rows > 0:
                if sl.phys_kind in (AURA_KIND_INT64, AURA_KIND_FLOAT64):
                    dt = np.dtype(np.float64 if use_f64 else np.int64)
                    outs_c[i].out_is_f64 = int(use_f64)
                    pbuf = pa_mod.allocate_buffer(nrows * 8)
                    pa_bufs[i] = pbuf
                    arr = np.frombuffer(pbuf, dtype=dt, count=nrows)
                    arrays[i] = arr
                    outs_c[i].data = c_void_p(pbuf.address)
                    continue
                if sl.phys_kind == AURA_KIND_BOOL:
                    pbuf = pa_mod.allocate_buffer(nrows)
                    pa_bufs[i] = pbuf
                    arr = np.frombuffer(pbuf, dtype=np.bool_, count=nrows)
                    arrays[i] = arr
                    outs_c[i].data = c_void_p(pbuf.address)
                    continue

            if sl.phys_kind in (AURA_KIND_INT64, AURA_KIND_FLOAT64):
                arr = np.empty(nrows, dtype=np.float64 if use_f64 else np.int64)
                outs_c[i].out_is_f64 = int(use_f64)
            elif sl.phys_kind == AURA_KIND_BOOL:
                arr = np.empty(nrows, dtype=np.bool_)
            elif sl.phys_kind == AURA_KIND_BYTES16:
                arr = np.empty((nrows, 16), dtype=np.uint8)
            elif sl.phys_kind == AURA_KIND_STR:
                arr = np.empty(nrows, dtype=np.int32)
            else:
                raise AuraError(f"Unsupported phys_kind {sl.phys_kind}")

            arrays[i] = arr
            outs_c[i].data = arr.ctypes.data_as(c_void_p)

        ng = int(sc.num_groups)
        group_arrs: list[np.ndarray] = []
        gp = None
        if ng > 0:
            gp = (POINTER(c_int64) * ng)()
            for g in range(ng):
                ga = np.empty(p_rows, dtype=np.int64)
                group_arrs.append(ga)
                gp[g] = ga.ctypes.data_as(POINTER(c_int64))

        if p_rows > 0:
            _check(lib.aura_file_read_blocks(
                fptr, b0.value, b1.value,
                byref(AuraMaskC.of(i for i in range(nslots) if decode_mask >> i & 1)),
                outs_c, gp, int(threads), int(verify_crc),
            ))

        # Exact row-level timestamp filtering if start/end given on 1-axis (or 2-axis parent+child!)
        p_mask = None
        c_mask = None
        if (t_lo is not None or t_hi is not None) and ts_idx is not None and p_rows > 0:
            t_vals = arrays[ts_idx]
            pm = np.ones(p_rows, dtype=bool)
            if t_lo is not None:
                pm &= t_vals >= t_lo
            if t_hi is not None:
                pm &= t_vals <= t_hi
            if not np.all(pm):
                p_mask = pm
                if ng > 0 and c_rows > 0:
                    msg_totals = sum(group_arrs)
                    c_mask = np.repeat(pm, msg_totals)
                group_arrs = [ga[pm] for ga in group_arrs]

        result: dict[str, Any] = {}
        for idx in order:
            sl = sc.slots[idx]
            nm = slot_names[idx]
            arr = arrays[idx]
            nb = null_arrays.get(idx)
            m = p_mask if sl.axis == 0 else c_mask
            if m is not None:
                arr = arr[m]
                if nb is not None:
                    nb = nb[m]

            if sl.phys_kind == AURA_KIND_STR:
                scnt = lib.aura_file_str_count(fptr, idx)
                sdict = np.array(
                    [lib.aura_file_str_get(fptr, idx, sid, None).decode("utf-8", errors="replace") for sid in range(scnt)],
                    dtype=object,
                )
                arr = sdict[arr] if scnt > 0 else np.empty(len(arr), dtype=object)
                if nb is not None and np.any(nb):
                    arr = arr.copy()
                    arr[nb != 0] = None
            elif nb is not None and np.any(nb) and arr.dtype != np.float64 and as_arrow:
                pass  # handled below in PyArrow conversion

            result[nm] = (arr, nb) if as_arrow else arr

        if ng > 0 and not as_arrow:
            for g in range(ng):
                gn = sc.group_names[g].value.decode("utf-8", errors="replace")
                result[f"_{gn}_count"] = group_arrs[g]

        if as_arrow:
            import pyarrow as pa
            pa_cols = {}
            for idx in order:
                nm = slot_names[idx]
                arr, nb = result[nm]
                has_nulls = nb is not None and np.any(nb)
                if not has_nulls and p_mask is None and idx in pa_bufs and arr.dtype in (np.int64, np.float64):
                    pa_t = pa.float64() if arr.dtype == np.float64 else pa.int64()
                    pa_cols[nm] = pa.Array.from_buffers(pa_t, len(arr), [None, pa_bufs[idx]])
                elif arr.ndim == 2 and arr.shape[1] == 16 and arr.dtype == np.uint8:
                    buf = pa.py_buffer(np.ascontiguousarray(arr))
                    pa_cols[nm] = pa.FixedSizeBinaryArray.from_buffers(pa.binary(16), len(arr), [None, buf])
                else:
                    mask = (nb != 0) if has_nulls else None
                    pa_cols[nm] = pa.array(arr, mask=mask)
            return pa.table(pa_cols)

        return result
    finally:
        lib.aura_file_close(fptr)


def scan(
    source: str | Path,
    *,
    columns: Iterable[str] | None = None,
    as_float: bool = False,
    verify_crc: bool = False,
) -> Iterator[dict[str, np.ndarray]]:
    """Zero-allocation L2-resident block generator yielding NumPy views per block."""
    lib = load_lib()
    fptr = c_void_p()
    _check(lib.aura_file_open_path(byref(fptr), str(source).encode("utf-8"), int(verify_crc)))
    sc = lib.aura_file_schema(fptr).contents
    nslots = int(sc.num_slots)
    slot_names = [sc.slots[i].name.decode("utf-8", errors="replace") for i in range(nslots)]

    if columns is not None:
        name_to_idx = {nm: i for i, nm in enumerate(slot_names)}
        order = [name_to_idx[nm] for nm in columns]
        want_mask = sum(1 << i for i in order)
    else:
        order = list(range(nslots))
        want_mask = (1 << nslots) - 1

    fmask = 0
    for i in order:
        sl = sc.slots[i]
        if sl.phys_kind == AURA_KIND_FLOAT64 or (as_float and sl.phys_kind == AURA_KIND_INT64 and sl.scale > 0):
            fmask |= 1 << i

    fmask_c = AuraMaskC.of(i for i in range(nslots) if fmask >> i & 1)
    want_c = AuraMaskC.of(order)
    bbuf = lib.aura_block_buf_create(byref(sc), byref(fmask_c))
    if not bbuf:
        lib.aura_file_close(fptr)
        raise MemoryError("aura_block_buf_create failed")

    try:
        nblocks = int(lib.aura_file_num_blocks(fptr))
        for b in range(nblocks):
            _check(lib.aura_file_scan_block(fptr, b, byref(want_c), bbuf, int(verify_crc)))
            bc = bbuf.contents
            pr, cr = int(bc.parent_rows), int(bc.child_rows)
            views: dict[str, np.ndarray] = {}
            for idx in order:
                sl = sc.slots[idx]
                nr = pr if sl.axis == 0 else cr
                ptr = bc.cols[idx]
                if sl.phys_kind in (AURA_KIND_INT64, AURA_KIND_FLOAT64):
                    ctype = ctypes.c_double if bc.col_is_f64[idx] else ctypes.c_int64
                    views[slot_names[idx]] = np.ctypeslib.as_array(ctypes.cast(ptr, POINTER(ctype)), shape=(nr,))
                elif sl.phys_kind == AURA_KIND_BOOL:
                    views[slot_names[idx]] = np.ctypeslib.as_array(ctypes.cast(ptr, POINTER(c_uint8)), shape=(nr,)).view(np.bool_)
                elif sl.phys_kind == AURA_KIND_BYTES16:
                    views[slot_names[idx]] = np.ctypeslib.as_array(ctypes.cast(ptr, POINTER(c_uint8)), shape=(nr, 16))
                elif sl.phys_kind == AURA_KIND_STR:
                    views[slot_names[idx]] = np.ctypeslib.as_array(ctypes.cast(ptr, POINTER(ctypes.c_int32)), shape=(nr,))
            yield views
    finally:
        lib.aura_block_buf_destroy(bbuf)
        lib.aura_file_close(fptr)
