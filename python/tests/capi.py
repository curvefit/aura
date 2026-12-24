"""Thin ctypes harness over the C API, for tests that need schemas and files the Python layer never produces:
explicit predictors and contexts, two-axis layouts, bad arguments, and files rebuilt by hand with valid CRCs."""
import ctypes
import struct
import zlib
from ctypes import POINTER, byref, c_int64, c_uint8, c_void_p

import numpy as np

from aura import _core as C

L = C.load_lib()


# ---------------------------------------------------------------- the container read API under the core's read surface
# (aura_file_read_blocks and its kin: what aura_read is built on; the tests reach the decoder through them)
from ctypes import Structure, c_char_p, c_int, c_int32, c_uint32, c_uint64  # noqa: E402
AURA_MAX_COLUMNS, AURA_MAX_GROUPS = C.AURA_MAX_COLUMNS, C.AURA_MAX_GROUPS
AURA_MASK_WORDS = C.AURA_MAX_COLUMNS // 64
AURA_TEXT_UUID = 3  # AuraColumn.text_form of UUID text (csrc/aura.h)
AURA_OUT_F64 = 0x01
AURA_OUT_BITMAP_VALS = 0x40
AURA_OUT_BITMAP_NULLS = 0x80


class AuraMaskC(Structure):
    """Set of columns: bit i of w[i // 64] selects column i."""

    _fields_ = [("w", c_uint64 * AURA_MASK_WORDS)]

    @classmethod
    def of(cls, columns) -> "AuraMaskC":
        m = cls()
        for i in columns:
            m.w[i >> 6] |= 1 << (i & 63)
        return m




class AuraBlockInfoC(Structure):
    _fields_ = [
        ("offset", c_uint64),
        ("len", c_uint64),
        ("parent_rows", c_int64),
        ("child_rows", c_int64),
        ("parent_row0", c_int64),
        ("child_row0", c_int64),
        ("min_ts", c_int64),
        ("max_ts", c_int64),
        ("crc32", c_uint32),
    ]




class AuraColOutC(Structure):
    _fields_ = [
        ("data", c_void_p),
        ("nulls", POINTER(c_uint8)),
        ("out_is_f64", c_uint8),
        ("hi", c_void_p),
    ]







def _declare(lib):
    lib.aura_file_parent_rows.argtypes = [c_void_p]
    lib.aura_file_parent_rows.restype = c_int64
    lib.aura_file_child_rows.argtypes = [c_void_p]
    lib.aura_file_child_rows.restype = c_int64
    lib.aura_file_block_info.argtypes = [c_void_p, c_int64]
    lib.aura_file_block_info.restype = POINTER(AuraBlockInfoC)
    lib.aura_file_str_count.argtypes = [c_void_p, c_uint32]
    lib.aura_file_str_count.restype = c_uint32
    if hasattr(lib, "aura_file_str_dict"):
        lib.aura_file_str_dict.argtypes = [
            c_void_p, c_uint32, POINTER(c_int64), POINTER(POINTER(c_int64)), POINTER(POINTER(c_uint8)),
        ]
        lib.aura_file_str_dict.restype = c_int
    lib.aura_file_read_blocks.argtypes = [
        c_void_p, c_int64, c_int64, POINTER(AuraMaskC),
        POINTER(AuraColOutC), POINTER(POINTER(c_int64)), c_int32, c_int,
    ]
    lib.aura_file_read_blocks.restype = c_int
    lib.aura_file_deps_mask.argtypes = [c_void_p, POINTER(AuraMaskC), POINTER(AuraMaskC)]
    lib.aura_file_deps_mask.restype = None
    lib.aura_file_read_depth_ex.argtypes = [
        c_void_p, c_int64, c_int64, c_int32, c_int,
        POINTER(c_int64), POINTER(c_uint8), c_void_p, c_void_p, c_void_p, c_void_p, c_int32, c_int,
    ]
    lib.aura_file_read_depth_ex.restype = c_int
    lib.aura_file_text.argtypes = [c_void_p, c_uint32, c_void_p, c_void_p, c_void_p, c_int64, c_void_p, c_void_p,
                                   c_void_p, c_int32]
    lib.aura_file_text.restype = c_int64




# ---------------------------------------------------------------- the explicit-schema writer (C users; no binding uses it)
class AuraColInC(Structure):
    _fields_ = [
        ("data", c_void_p),
        ("nulls", POINTER(c_uint8)),
        ("input_is_f64", c_uint8),
        ("hi", c_void_p),
    ]


def _declare_writer(lib):
    from ctypes import c_uint16
    AuraSchemaC = C.AuraSchemaC
    lib.aura_schema_init.argtypes = [POINTER(AuraSchemaC)]
    lib.aura_schema_init.restype = None

    lib.aura_schema_add_column.argtypes = [
        POINTER(AuraSchemaC), c_char_p, c_uint8, c_uint8, c_uint8,
        c_uint8, c_uint8, c_uint16, c_uint16, c_uint8, c_uint16,
    ]
    lib.aura_schema_add_column.restype = c_int

    lib.aura_writer_open_file.argtypes = [POINTER(c_void_p), c_char_p, POINTER(AuraSchemaC)]
    lib.aura_writer_open_file.restype = c_int
    lib.aura_writer_open_buf.argtypes = [POINTER(c_void_p), POINTER(AuraSchemaC)]
    lib.aura_writer_open_buf.restype = c_int
    lib.aura_writer_set_meta.argtypes = [c_void_p, c_char_p, POINTER(c_uint8), c_uint32]
    lib.aura_writer_set_meta.restype = c_int
    if hasattr(lib, "aura_writer_intern"):
        lib.aura_writer_intern.argtypes = [c_void_p, c_uint32, c_void_p, c_void_p, c_int64, c_void_p]
        lib.aura_writer_intern.restype = c_int
    lib.aura_writer_write_batch.argtypes = [
        c_void_p, c_int64, c_int64, POINTER(POINTER(c_int64)), POINTER(AuraColInC),
    ]
    lib.aura_writer_write_batch.restype = c_int
    lib.aura_f64_decimal_scale.argtypes = [c_void_p, c_void_p, c_int64]
    lib.aura_f64_decimal_scale.restype = c_uint8
    lib.aura_f32_decimal_scale.argtypes = [c_void_p, c_void_p, c_int64]
    lib.aura_f32_decimal_scale.restype = c_uint8
    lib.aura_f64_first_inexact.argtypes = [c_void_p, c_void_p, c_int64, c_uint8]
    lib.aura_f64_first_inexact.restype = c_int64
    lib.aura_f32_first_inexact.argtypes = [c_void_p, c_void_p, c_int64, c_uint8]
    lib.aura_f32_first_inexact.restype = c_int64
    lib.aura_f64_round_scale.argtypes = [c_void_p, c_void_p, c_int64, c_uint32]
    lib.aura_f64_round_scale.restype = c_uint8
    lib.aura_f32_round_scale.argtypes = [c_void_p, c_void_p, c_int64, c_uint32]
    lib.aura_f32_round_scale.restype = c_uint8
    lib.aura_f64_plan_scale.argtypes = [c_void_p, c_void_p, c_int64, POINTER(c_int64)]
    lib.aura_f64_plan_scale.restype = c_uint8
    lib.aura_f64_count_inexact.argtypes = [c_void_p, c_void_p, c_int64, c_uint8]
    lib.aura_f64_count_inexact.restype = c_int64


_declare_writer(L)
C.AuraColInC = AuraColInC  # tests refer to it as aura._core.AuraColInC

_declare(L)
for _name in ("AuraMaskC", "AuraBlockInfoC", "AuraColOutC", "AURA_MASK_WORDS",
              "AURA_TEXT_UUID", "AURA_OUT_F64", "AURA_OUT_BITMAP_VALS", "AURA_OUT_BITMAP_NULLS"):
    setattr(C, _name, globals()[_name])  # tests refer to them as aura._core.<name>
L.aura_writer_schema.argtypes = [c_void_p]
L.aura_writer_schema.restype = POINTER(C.AuraSchemaC)
L.aura_crc32.argtypes = [POINTER(c_uint8), c_int64, ctypes.c_uint32]
L.aura_crc32.restype = ctypes.c_uint32
I64MIN, I64MAX = -(1 << 63), (1 << 63) - 1
NO = C.AURA_NO_COLUMN  # "no column" in a column reference


def schema(columns, num_groups=0, block_target=65536, ts_column=-1, key_mode=0, profile=1, group_dirs=None):
    """columns: list of dict(name, kind, axis=0, scale=0, flags=0, op=0, ra=NO, rb=NO, cm=0, cs=NO, cond=NO)"""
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
                                   d.get("flags", 0), d.get("op", 0), d.get("ra", NO), d.get("rb", NO),
                                   d.get("cm", 0), d.get("cs", NO))
        assert i >= 0
        S.columns[i].cond_column = d.get("cond", NO)
        if "lt" in d:  # a logical type other than the plain one of the kind
            S.columns[i].logical.type = d["lt"]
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
        cin = (C.AuraColInC * C.AURA_MAX_COLUMNS)()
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
        outs = (C.AuraColOutC * C.AURA_MAX_COLUMNS)()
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


HEADER = 16 + 512  # after the prefix and the notes area (docs/SPEC.md 3)


def parse(data, num_groups):
    """-> dict(prefix, notes, plan, header, blocks=[dict(off,len,pr,cr,min_ts,max_ts,crc,bytes)], trailer); plan is the
    plan text with its length field, header the fields after it (docs/SPEC.md 3.1.2, 3.2)"""
    hlen = struct.unpack_from("<I", data, 8)[0]
    tlen, tp = uv(data, HEADER)
    tp += tlen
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
    return dict(prefix=bytearray(data[:16]), notes=bytearray(data[16:HEADER]), plan=bytes(data[HEADER:tp]),
                header=bytearray(data[tp:HEADER + hlen]), blocks=blocks, num_groups=num_groups,
                dicts=bytes(data[dict_off:idx_off]))


def build(c, fix_block_crc=True, override=None):
    """Re-serialize with all CRCs recomputed (zlib.crc32 == aura_crc32). override(entry)->entry fields for the index."""
    pre = bytearray(c["prefix"])
    hdr = bytes(c["plan"]) + bytes(c["header"])
    struct.pack_into("<I", pre, 8, len(hdr))
    hcrc = zlib.crc32(hdr, zlib.crc32(bytes(pre[:12])))
    struct.pack_into("<I", pre, 12, hcrc)
    out = bytearray(pre + bytes(c["notes"]) + hdr)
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


def header_columns(header, ncolumns):
    """Byte offsets of every field of the column descriptions in a header (docs/SPEC.md 3.2, 3.3):
    -> (ts_column offset, [dict(name, position, type, params, hold, text_form, kind, axis, scale, flags, pred, ref_a,
    ref_b, ctx, ctx_column, cond_column)])"""
    h = bytes(header)
    _, p = uv(h, 0)
    ng = h[p]; p += 1
    for _ in range(ng):
        ln, p = uv(h, p); p += ln + 1
    ts_at = p; p += 4  # time column u16, key mode u8, profile u8
    nmeta, p = uv(h, p)
    for _ in range(nmeta):
        ln, p = uv(h, p); p += ln
        ln, p = uv(h, p); p += ln
    cols = []
    for _ in range(ncolumns):
        c = {}
        ln, p = uv(h, p); c["name"] = p; p += ln
        c["position"] = p; _, p = uv(h, p)
        c["type"] = p; t = h[p]; p += 1
        c["params"] = p
        if t == 14:  # timestamp: unit, zone
            p += 1; ln, p = uv(h, p); p += ln
        elif t in (17, 18, 19):
            p += 1
        elif t == 13:
            p += 3 if h[p] & 0x80 else 2  # a places column (4.7) also has its type's scale
        elif t == 22:
            _, p = uv(h, p)
        c["hold"] = p; hold = h[p]; p += 1
        if hold == 3:
            p += 2
        c["text_form"] = p; form = h[p]; p += 1
        if form == 2:  # template: width, the layout's bytes, digit count, positions
            p += 1 + h[p]
            p += 1 + h[p]
        elif form == 3:  # UUID: the spelling
            p += 1
        for k, w in (("kind", 1), ("axis", 1), ("scale", 1), ("flags", 1), ("pred", 1), ("form", 1), ("ref_a", 2),
                     ("ref_b", 2), ("ctx", 1), ("ctx_column", 2), ("cond_column", 2), ("role", 1)):
            if k == "form" and h[c["pred"]] not in (15, 16):  # only FLOAT_EXPR and FOLLOW store their form (3.3)
                continue
            c[k] = p; p += w
        cols.append(c)
    nd, p = uv(h, p)  # the derived columns of a book (docs/SPEC.md 7.9)
    for _ in range(nd):
        ln, p = uv(h, p); p += ln
        _, p = uv(h, p)
        t = h[p]; p += 1
        if t == 14:
            p += 1; ln, p = uv(h, p); p += ln
        elif t in (17, 18, 19):
            p += 1
        elif t == 13:
            p += 2
        elif t == 22:
            _, p = uv(h, p)
        hold = h[p]; p += 1
        if hold == 3:
            p += 2
        role = h[p] & 0x3F; p += 1  # without the found bit (0x40)
        if role == 1:  # the side: the bid and the ask value
            for _ in range(2):
                ln, p = uv(h, p); p += ln
        else:  # a level value: column, group, level, missing
            p += 3; _, p = uv(h, p); p += 1
    if nd:
        p += 1  # the book flags
    assert p == len(h), (p, len(h))
    return ts_at, cols


def nested_write(par, groups, child, *, block_size=65536, book=None, configure=None):
    """A two-level file through the C API (the generic nested write the bindings do not offer): message columns
    `par` and level columns `child` (dicts of NumPy arrays, in that order), groups [(name, direction, counts)].
    Floats are stored as decimals at their exact scale (raw when there is none), integers as int64, booleans as
    bools; `ts` is the time column and `is_snapshot` the snapshot flag. book=None: every predictor and context
    is AUTO (the core's planner decides); book=(price_decimals, qty_decimals): the explicit book layout (ts STEP,
    is_snapshot FLIP, price LADDER, qty STATE on price, keyed by group and price) with AUTO for the rest.
    configure(S, idx) may edit the schema before it is written (idx: name -> column)."""
    S = C.AuraSchemaC()
    L.aura_schema_init(byref(S))
    S.block_target = block_size
    S.num_groups = len(groups)
    for g, (gn, gd, _) in enumerate(groups):
        S.group_names[g].value = gn.encode()
        S.group_dirs[g] = gd
    if book is not None:
        S.key_mode = C.AURA_KEY_GROUP_PRICE
    cols, idx = [], {}
    for axis, table in ((0, par), (1, child)):
        for nm, v in table.items():
            v = np.asarray(v)
            kind, scale, flags, op, ra, cm = C.AURA_KIND_INT64, 0, 0, C.AURA_OP_AUTO, NO, C.AURA_CTX_AUTO
            data, f64 = v, False
            if v.dtype == np.bool_:
                kind, data = C.AURA_KIND_BOOL, v.astype(np.uint8)
            elif v.dtype.kind == "f":
                a = np.ascontiguousarray(v, np.float64)
                L.aura_f64_decimal_scale.restype = ctypes.c_uint8
                scale = int(L.aura_f64_decimal_scale(a.ctypes.data_as(c_void_p), None, len(a)))
                kind, data, f64 = C.AURA_KIND_FLOAT64, a, scale != 255
                if scale == 255:
                    data = a.view(np.int64)
            else:
                data = v.astype(np.int64)
            if nm == "is_snapshot":
                flags |= C.AURA_COL_SNAP_CLEAR
            if book is not None:
                if nm == "ts":
                    op, cm = C.AURA_OP_STEP, C.AURA_CTX_NONE
                elif nm == "is_snapshot":
                    op, cm = C.AURA_OP_FLIP, C.AURA_CTX_NONE
                elif nm in ("price", "qty"):
                    scale = book[0] if nm == "price" else book[1]
                    op, cm = (C.AURA_OP_LADDER, C.AURA_CTX_DEPTH8) if nm == "price" else (C.AURA_OP_STATE, C.AURA_CTX_DEPTH8)
                    ra = idx["price"] if nm == "qty" else NO
                    kind, data, f64 = C.AURA_KIND_FLOAT64, np.ascontiguousarray(v, np.float64), True
            i = L.aura_schema_add_column(byref(S), nm.encode(), kind, axis, scale, flags, op, ra, NO, cm, NO)
            assert i >= 0, nm
            if nm == "ts" and axis == 0:
                S.ts_column = i
                S.columns[i].unit_domain = 1
            idx[nm] = i
            cols.append((data, None, f64))
    if configure is not None:
        configure(S, idx)
    npar = len(next(iter(par.values())))
    nch = len(next(iter(child.values()))) if child else 0
    rc, data, _ = write(S, [(npar, nch, [g[2] for g in groups], cols)])
    assert rc == 0, rc
    return data


def text_file(values, binary=False):
    """An open aura._File over a one-column file of the text `values` (the core picks how it is stored)."""
    import aura
    import pyarrow as pa
    return aura._File(aura.write_bytes({"s": pa.array(values, type=pa.binary() if binary else pa.string())}), True)


def form_text(f, values, exc=None, nulls=None, threads=1):
    """aura_file_text on column 0 of f for any `values` (int32 ids, int64 numbers or (n, 16) bytes) and exception
    words: the text of every row as bytes (None for nulls), or the negative error code."""
    v = np.ascontiguousarray(values)
    n = len(v)
    ep = None if exc is None else np.ascontiguousarray(exc, dtype=np.int64)
    nl = None if nulls is None else np.ascontiguousarray(nulls, dtype=np.uint8)
    args = (f.ptr, 0, v.ctypes.data, None if ep is None else ep.ctypes.data, None if nl is None else nl.ctypes.data, n)
    total = L.aura_file_text(*args, None, None, None, int(threads))
    if total < 0:
        return total
    offs = np.zeros(n + 1, np.int64)
    out = np.zeros(max(total, 1), np.uint8)
    assert L.aura_file_text(*args, None, offs.ctypes.data, out.ctypes.data, int(threads)) == total
    b = out.tobytes()
    return [None if (nl is not None and nl[k]) else b[offs[k]:offs[k + 1]] for k in range(n)]


def int_text(v, threads=1):
    """The core's formatter for integer text (aura_file_text on a column stored as integer text) over any v."""
    f = text_file([str(x) for x in range(-500, 500)])
    try:
        assert f.sc.columns[0].text_form == 1  # AURA_TEXT_INT
        return [x.decode() for x in form_text(f, np.asarray(v, dtype=np.int64), threads=threads)]
    finally:
        f.close()


def window(data, start=None, end=None):
    """(b0, b1, rows): the blocks aura_read reads for a window on the time column of file `data`, and its rows"""
    import aura
    with aura._File(data, True) as f:
        r = aura._core_read(f, [], start, end)
        b0, b1 = c_int64(), c_int64()
        L.aura_result_blocks(r.ptr, byref(b0), byref(b1))
        return b0.value, b1.value, r.rows
