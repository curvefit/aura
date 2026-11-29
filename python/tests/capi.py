"""Thin ctypes harness over the C API, for tests that need schemas and files the Python layer never produces:
explicit predictors and contexts, two-axis layouts, bad arguments, and files rebuilt by hand with valid CRCs."""
import ctypes
import struct
import zlib
from ctypes import POINTER, byref, c_int64, c_uint8, c_void_p

import numpy as np

from aura import _core as C

L = C.load_lib()
L.aura_writer_schema.argtypes = [c_void_p]
L.aura_writer_schema.restype = POINTER(C.AuraSchemaC)
L.aura_crc32.argtypes = [POINTER(c_uint8), c_int64, ctypes.c_uint32]
L.aura_crc32.restype = ctypes.c_uint32
I64MIN, I64MAX = -(1 << 63), (1 << 63) - 1


def schema(columns, num_groups=0, block_target=65536, ts_column=-1, key_mode=0, profile=1, group_dirs=None):
    """columns: list of dict(name, kind, axis=0, scale=0, flags=0, op=0, ra=255, rb=255, cm=0, cs=255, cond=255)"""
    S = C.AuraSchemaC()
    L.aura_schema_init(byref(S))
    S.num_groups = num_groups
    S.block_target = block_target
    S.key_mode = key_mode
    S.profile = profile
    for g in range(num_groups):
        S.group_names[g].value = f"g{g}".encode()
        S.group_dirs[g] = (group_dirs or [0] * 8)[g]
    for d in columns:
        i = L.aura_schema_add_column(byref(S), d["name"].encode(), d["kind"], d.get("axis", 0), d.get("scale", 0),
                                   d.get("flags", 0), d.get("op", 0), d.get("ra", 255), d.get("rb", 255),
                                   d.get("cm", 0), d.get("cs", 255))
        assert i >= 0
        S.columns[i].cond_column = d.get("cond", 255)
    S.ts_column = ts_column
    return S


class BookCounts(ctypes.Structure):
    """AuraBookCounts of aura.h"""
    _fields_ = [(n, c_int64) for n in ("blocks", "blocks_mode2", "blocks_mode3", "blocks_wide", "max_levels",
                                       "messages", "messages_repeat", "runs_unsorted")]


def write(S, batches, dicts=None, counts=None):
    """batches: list of (parent_rows, child_rows, group_counts(list of np arrays)|None, cols(list of (np array, nulls|None, is_f64)))
    counts: a dict that receives the writer's book counts (aura_writer_book_counts) after finish"""
    w = c_void_p()
    rc = L.aura_writer_open_buf(byref(w), byref(S))
    if rc != 0:
        return rc, None, None
    keep = []
    for column, strs in (dicts or {}).items():
        bs = [x.encode() for x in strs]
        offs = np.zeros(len(bs) + 1, np.int64); offs[1:] = np.cumsum([len(x) for x in bs])
        blob = np.frombuffer(b"".join(bs) or b"\0", np.uint8)
        ids = np.zeros(len(bs), np.int32)
        assert L.aura_writer_intern(w, column, blob.ctypes.data, offs.ctypes.data, len(bs), ids.ctypes.data) == 0
    for (npar, nch, gcs, cols) in batches:
        cin = (C.AuraColInC * 255)()
        for i, (arr, nulls, is_f64) in enumerate(cols):
            arr = np.ascontiguousarray(arr); keep.append(arr)
            cin[i].data = arr.ctypes.data
            cin[i].input_is_f64 = 1 if is_f64 else 0
            if nulls is not None:
                nb = np.ascontiguousarray(nulls, dtype=np.uint8); keep.append(nb)
                cin[i].nulls = nb.ctypes.data_as(POINTER(c_uint8))
        gcp = None
        if gcs is not None:
            gcp = (POINTER(c_int64) * 8)()
            for g, a in enumerate(gcs):
                a = np.ascontiguousarray(a, dtype=np.int64); keep.append(a)
                gcp[g] = a.ctypes.data_as(POINTER(c_int64))
        rc = L.aura_writer_write_batch(w, npar, nch, gcp, cin)
        if rc != 0:
            L.aura_writer_close(w)
            return rc, None, None
    rc = L.aura_writer_finish(w)
    assert rc == 0, rc
    if counts is not None:
        bc = BookCounts()
        assert L.aura_writer_book_counts(w, byref(bc)) == 0
        counts.update({n: getattr(bc, n) for n, _ in BookCounts._fields_})
    n = c_int64()
    p = L.aura_writer_buf_data(w, byref(n))
    data = ctypes.string_at(p, n.value)
    sch = L.aura_writer_schema(w).contents
    final = [(sch.columns[i].pred_op, sch.columns[i].ref_a, sch.columns[i].ctx_mode, sch.columns[i].ctx_column,
              sch.columns[i].column_flags, sch.columns[i].cond_column) for i in range(sch.num_columns)]
    L.aura_writer_close(w)
    return 0, data, final


class File:
    def __init__(self, data, verify=1):
        self.buf = (c_uint8 * len(data)).from_buffer_copy(data)
        self.f = c_void_p()
        self.rc = L.aura_file_open_mem(byref(self.f), self.buf, len(data), verify)

    def close(self):
        if self.rc == 0:
            L.aura_file_close(self.f)

    def read(self, specs, b0=0, b1=None, nthreads=1, verify=1, with_gc=0):
        """specs: {column: (dtype, n, out_is_f64)} -> rc, {column: (data, nulls)}"""
        if b1 is None:
            b1 = L.aura_file_num_blocks(self.f)
        outs = (C.AuraColOutC * 255)()
        res = {}
        mask = C.AuraMaskC()
        for i, (dt, n, f64) in specs.items():
            a = np.full(max(n, 1) * (16 if dt == "b16" else 1), 0x55, np.uint8) if dt == "b16" else np.zeros(max(n, 1), dt)
            nb = np.full(max(n, 1), 0xEE, np.uint8)
            outs[i].data = a.ctypes.data
            outs[i].nulls = nb.ctypes.data_as(POINTER(c_uint8))
            outs[i].out_is_f64 = 1 if f64 else 0
            res[i] = (a, nb)
            mask.w[i >> 6] |= 1 << (i & 63)
        gcp = None
        gcs = []
        if with_gc:
            gcp = (POINTER(c_int64) * 8)()
            for g in range(with_gc):
                a = np.zeros(max(L.aura_file_parent_rows(self.f), 1), np.int64); gcs.append(a)
                gcp[g] = a.ctypes.data_as(POINTER(c_int64))
        rc = L.aura_file_read_blocks(self.f, b0, b1, byref(mask), outs, gcp, nthreads, verify)
        return rc, res


# ---------------------------------------------------------------- container surgery (for CRC-correct mutants)
def uv(b, p):
    v = s = 0
    while True:
        c = b[p]; p += 1
        v |= (c & 0x7F) << s; s += 7
        if not c & 0x80:
            return v, p


def enc_uv(v):
    out = bytearray()
    v &= (1 << 64) - 1
    while v >= 0x80:
        out.append((v & 0x7F) | 0x80); v >>= 7
    out.append(v)
    return bytes(out)


def zz(v):
    return ((v << 1) ^ (v >> 63)) & ((1 << 64) - 1)


def unzz(u):
    return (u >> 1) ^ -(u & 1)


def parse(data, num_groups):
    """-> dict(prefix, header, blocks=[dict(off,len,pr,cr,min_ts,max_ts,crc,bytes)], trailer)"""
    hlen = struct.unpack_from("<I", data, 8)[0]
    idx_off, dict_off, nb, icrc, _r = struct.unpack_from("<QQIII", data, len(data) - 32)
    p = idx_off
    blocks = []
    off = 0; ts = 0
    for _ in range(nb):
        d, p = uv(data, p); off += d
        ln, p = uv(data, p)
        pr, p = uv(data, p)
        cr = 0
        if num_groups:
            cr, p = uv(data, p)
        dts, p = uv(data, p); ts += unzz(dts)
        span, p = uv(data, p)
        crc = struct.unpack_from("<I", data, p)[0]; p += 4
        blocks.append(dict(off=off, len=ln, pr=pr, cr=cr, min_ts=ts, span=span, crc=crc, bytes=bytearray(data[off:off + ln])))
    return dict(prefix=bytearray(data[:16]), header=bytearray(data[16:16 + hlen]), blocks=blocks, num_groups=num_groups,
                dicts=bytes(data[dict_off:idx_off]))


def build(c, fix_block_crc=True, override=None):
    """Re-serialize with all CRCs recomputed (zlib.crc32 == aura_crc32). override(entry)->entry fields for the index."""
    pre = bytearray(c["prefix"])
    hdr = bytes(c["header"])
    struct.pack_into("<I", pre, 8, len(hdr))
    hcrc = zlib.crc32(hdr, zlib.crc32(bytes(pre[:12])))
    struct.pack_into("<I", pre, 12, hcrc)
    out = bytearray(pre + hdr)
    idx = bytearray()
    prev_off = 0; prev_ts = 0
    for b in c["blocks"]:
        off = len(out)
        out += b["bytes"]
        e = dict(off=off, len=len(b["bytes"]), pr=b["pr"], cr=b["cr"], min_ts=b["min_ts"], span=b["span"],
                 crc=zlib.crc32(bytes(b["bytes"])) if fix_block_crc else b["crc"])
        if override:
            e = override(b, e)
        idx += enc_uv(e["off"] - prev_off) + enc_uv(e["len"]) + enc_uv(e["pr"])
        if c["num_groups"]:
            idx += enc_uv(e["cr"])
        idx += enc_uv(zz(e["min_ts"] - prev_ts)) + enc_uv(e["span"]) + struct.pack("<I", e["crc"] & 0xFFFFFFFF)
        prev_off = e["off"]; prev_ts = e["min_ts"]
    dict_off = len(out)
    out += c.get("dicts", b"")
    idx_off = len(out)
    out += idx
    out += struct.pack("<QQIII", idx_off, dict_off, len(c["blocks"]), zlib.crc32(bytes(out[dict_off:])), 0) + b"AIX1"
    return bytes(out)


def open_rc(data, verify=1):
    """Return code of opening `data` (0 means the hand-built file passed every check, CRCs included)."""
    f = File(data, verify=verify)
    rc = f.rc
    f.close()
    return rc


def lane_end(b, p):
    """The end of the integer lane at p (uv byte_len, then the payload)"""
    n, p = uv(b, p)
    return p + n


def book_section(block, num_groups, n_state):
    """The book section of a block of a book (SPEC 7.4): offsets and values of its fields.
    -> dict(mode_at, width_at, mode, width, groups=[dict(cnt_at, cnt, first_at, lane_at, lane_end)], seeds=[(at, end)],
            end)"""
    p = 0
    P, p = uv(block, p)
    C_, p = uv(block, p)
    for _ in range(num_groups):
        p = lane_end(block, p)
    out = dict(mode_at=p, mode=block[p], width_at=p + 1, width=block[p + 1], groups=[], seeds=[])
    p += 2
    for _ in range(num_groups):
        g = dict(cnt_at=p)
        g["cnt"], p = uv(block, p)
        if g["cnt"]:
            g["first_at"] = p
            _, p = uv(block, p)
            g["lane_at"] = p
            p = lane_end(block, p)
            g["lane_end"] = p
        out["groups"].append(g)
    for _ in range(n_state):
        e = lane_end(block, p)
        out["seeds"].append((p, e))
        p = e
    out["end"] = p
    return out
