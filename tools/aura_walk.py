"""Walk the bytes of an .aura file as docs/SPEC.md describes them and list the format features it holds.

This is the coverage tool of the reference files (tests/reference/README.md): it reads a file with nothing but the
spec (no call into the core), checks that every length, lane and section is consumed exactly and that every
checksum holds, and returns the set of numbered format items the file contains: predictors, contexts, column
flags, lane modes, CDE flags, symbol coders, exceptions, the omit flag byte, dictionary chunks, logical types,
text forms, book pieces, the notes area and the plan text. A file it cannot walk raises WalkError naming the
place; that is either a damaged file or a place where this walker (that is, the spec) and the core disagree.

    python3 tools/aura_walk.py FILE...      # prints the features of each file
"""
from __future__ import annotations

import struct
import sys
import zlib
from typing import Any

PRED = ["raw", "step", "grid", "signed_step", "flip", "diff", "diff_prev", "clamp_hi", "clamp_lo", "product",
        "ladder", "state", "key_step", "key_state", "delta_diff", "float_expr", "follow"]
CTX = ["none", "zero2", "dt6", "dt_flip4", "sign3", "depth8", "price_path5"]
CTX_CLASSES = [1, 2, 6, 4, 3, 8, 5]
KIND = ["int64", "float64", "bool", "bytes16", "str"]
TYPES = ["null", "bool", "int8", "int16", "int32", "int64", "uint8", "uint16", "uint32", "uint64", "float16",
         "float32", "float64", "decimal", "timestamp", "date32", "date64", "time32", "time64", "duration", "string",
         "binary", "fixed_binary", "uuid"]
FLAGS = [(0x01, "unsigned"), (0x02, "nullable"), (0x04, "omit_when_zero"), (0x08, "shift_m1"), (0x10, "snap_clear"),
         (0x20, "exceptions"), (0x40, "f32"), (0x80, "key_stats")]
LANE_MODES = ["L_EMPTY", "L_CONST", "L_SPARSE", "L_BYTES16", "L_RAW64", "L_CDE", "L_RLE", "L_SPLIT"]
CODERS = ["CODER_SHUF32", "CODER_IL32", "CODER_STATIC", "single symbol"]
CF = [(0x01, "CF_UNSIGNED"), (0x02, "CF_SENTINEL"), (0x04, "CF_DECIMAL"), (0x08, "CF_SUB2"), (0x10, "CF_COPY")]
ROLES = {1: "side", 2: "price", 3: "quantity", 4: "snapshot flag", 5: "message column", 6: "level field",
         7: "clear flag", 8: "level value", 9: "time", 10: "gap flag", 11: "unknown flag"}
NULL_LANE_PREDS = {1, 2, 3, 4, 6, 7, 8, 9, 12, 13, 14, 15, 16}
SEED_SV = {1, 3, 6, 14}            # STEP, SIGNED_STEP, DIFF_PREV, DELTA_DIFF
SHIFT_PREDS = {5, 6, 7, 8, 9, 14}  # carry the reference shift k (5.1)
NO_COL = 0xFFFF


class WalkError(Exception):
    pass


class R:
    """A byte reader over one range that must be consumed exactly."""

    def __init__(self, b: bytes, p: int = 0, end: int | None = None, what: str = "") -> None:
        self.b, self.p, self.end, self.what = b, p, len(b) if end is None else end, what

    def need(self, n: int) -> None:
        if n < 0 or self.p + n > self.end:
            raise WalkError(f"{self.what}: {n} bytes needed at {self.p}, the range ends at {self.end}")

    def u8(self) -> int:
        self.need(1)
        self.p += 1
        return self.b[self.p - 1]

    def u16(self) -> int:
        self.need(2)
        self.p += 2
        return struct.unpack_from("<H", self.b, self.p - 2)[0]

    def u32(self) -> int:
        self.need(4)
        self.p += 4
        return struct.unpack_from("<I", self.b, self.p - 4)[0]

    def u64(self) -> int:
        self.need(8)
        self.p += 8
        return struct.unpack_from("<Q", self.b, self.p - 8)[0]

    def uv(self) -> int:
        v = s = 0
        for k in range(10):
            c = self.u8()
            v |= (c & 0x7F) << s
            s += 7
            if not c & 0x80:
                return v & 0xFFFFFFFFFFFFFFFF
        raise WalkError(f"{self.what}: a varint of more than 10 bytes at {self.p}")

    def sv(self) -> int:
        u = self.uv()
        v = (u >> 1) ^ -(u & 1)
        return v

    def take(self, n: int) -> bytes:
        self.need(n)
        self.p += n
        return self.b[self.p - n:self.p]

    def sub(self, n: int, what: str) -> "R":
        self.need(n)
        r = R(self.b, self.p, self.p + n, what)
        self.p += n
        return r

    def done(self) -> None:
        if self.p != self.end:
            raise WalkError(f"{self.what}: {self.end - self.p} bytes left over at {self.p}")


class Walk:
    """The features of one file: `features` maps a feature name to how many times the file holds it."""

    def __init__(self) -> None:
        self.features: dict[str, int] = {}

    def add(self, name: str, k: int = 1) -> None:
        self.features[name] = self.features.get(name, 0) + k

    # ---------------------------------------------------------------- lanes (section 6)
    def freq_table(self, r: R, S: int, T: int, what: str) -> None:
        kind = r.u8()
        if kind == 0:
            return
        if kind == 1:
            tot = sum(r.uv() for _ in range(S))
        elif kind == 2:
            nz = r.uv()
            if not 1 <= nz <= S:
                raise WalkError(f"{what}: sparse table with {nz} symbols of {S}")
            tot, s = 0, -1
            for _ in range(nz):
                s += 1 + r.uv()
                tot += r.uv()
            if s >= S:
                raise WalkError(f"{what}: symbol {s} >= {S}")
        else:
            raise WalkError(f"{what}: frequency table kind {kind}")
        if tot != T:
            raise WalkError(f"{what}: frequencies sum to {tot}, not {T}")

    def il32(self, r: R, S: int, nct: int, what: str) -> None:
        tl = r.u8()
        if not 9 <= tl <= 12:
            raise WalkError(f"{what}: table log {tl}")
        if S > min(1024, 1 << (32 - 2 * tl)):
            raise WalkError(f"{what}: {S} symbols at table log {tl}")
        self.add(f"il32 table log {tl}")
        if S > 256:
            self.add("il32 more than 256 symbols")
        for _ in range(nct):
            self.freq_table(r, S, 1 << tl, what)
        r.take(32 * 4)
        nw = [r.uv() for _ in range(4)]
        for q in range(4):
            r.take(2 * nw[q])

    def static(self, r: R, S: int, what: str) -> None:
        self.freq_table(r, S, 1 << 15, what)
        blen = r.uv()
        if blen < 4:
            raise WalkError(f"{what}: static stream of {blen} bytes")
        r.take(blen)

    def lane(self, r: R, nct: int, what: str, inner: bool = False) -> int:
        """One integer lane (6.1); returns its mode."""
        n = r.uv()
        p = r.sub(n, what)
        mode = p.u8()
        if mode >= len(LANE_MODES):
            raise WalkError(f"{what}: lane mode {mode}")
        self.add(f"lane {LANE_MODES[mode]}")
        if mode == 0:
            pass
        elif mode == 1:
            if p.u8() == 0:
                p.sv()
        elif mode == 2:
            nc = p.u8()
            if not 1 <= nc <= 8:
                raise WalkError(f"{what}: L_SPARSE with {nc} defaults")
            if nc > 1:
                self.add("L_SPARSE with contexts")
            for _ in range(nc):
                p.sv()
            for _ in range(p.uv()):
                p.uv()
                p.sv()
        elif mode == 3:
            raise WalkError(f"{what}: L_BYTES16 outside a BYTES16 payload")
        elif mode == 4:
            has = p.u8()
            left = p.end - p.p
            if has not in (0, 1) or left % (9 if has else 8):
                raise WalkError(f"{what}: L_RAW64 has_spec {has} with {left} bytes")
            if has:
                self.add("L_RAW64 with special codes")
            p.take(left)
        elif mode == 5:
            self.cde(p, nct, what)
        elif mode == 6:
            if inner:
                raise WalkError(f"{what}: L_RLE inside another lane")
            R_ = p.uv()
            if R_ < 1:
                raise WalkError(f"{what}: L_RLE with no runs")
            for k, m in enumerate((self.lane(p, 1, what + " run values", True), self.lane(p, 1, what + " run lengths", True))):
                if m in (6, 7):
                    raise WalkError(f"{what}: L_RLE inner lane of mode {m}")
        elif mode == 7:
            if inner:
                raise WalkError(f"{what}: L_SPLIT inside another lane")
            B = p.u8()
            if B not in (23, 52):
                raise WalkError(f"{what}: L_SPLIT with B {B}")
            self.add(f"L_SPLIT B={B}")
            m = self.lane(p, nct, what + " high bits", True)
            if m in (6, 7):
                raise WalkError(f"{what}: L_SPLIT inner lane of mode {m}")
            p.take(p.end - p.p)
        p.done()
        return mode

    def cde(self, p: R, nct: int, what: str) -> None:
        cf = p.u8()
        if cf & ~0x1F:
            raise WalkError(f"{what}: CDE flags {cf:#x}")
        for bit, name in CF:
            if cf & bit:
                self.add(name)
        nsp = p.u8() if cf & 0x02 else 0
        g = p.uv()
        if g == 0:
            raise WalkError(f"{what}: CDE divisor 0")
        if g > 1:
            self.add("CDE common divisor > 1")
        K = p.uv()
        if K > 256:
            raise WalkError(f"{what}: {K} dictionary entries")
        for _ in range(K):
            p.uv()
        E = p.uv()
        if E > 512:
            raise WalkError(f"{what}: {E} escape classes")
        for _ in range(E):
            c = p.u16()
            if (c & 0x7F) > 64 or ((c >> 10) & 0x1F) > 18 or (cf & 1 and c & 0x80):
                raise WalkError(f"{what}: escape class {c:#x}")
            if (c >> 10) & 0x1F:
                self.add("CDE escape with decimal exponent")
        S = nsp + (8 if cf & 0x10 else 0) + K + E
        if not 1 <= S <= 1024:
            raise WalkError(f"{what}: {S} symbols")
        coder = p.u8()
        if coder > 3:
            raise WalkError(f"{what}: coder {coder}")
        self.add(CODERS[coder])
        if coder == 0:
            H = p.u8()
            if not (1 <= H <= 15 and H < S):
                raise WalkError(f"{what}: SHUF32 with H {H} of {S} symbols")
            self.add(f"CODER_SHUF32 hot table log {p.b[p.p]}")
            self.il32(p, H + 1, nct, what + " hot")
            ncold = p.uv()
            if ncold:
                cc = p.u8()
                self.add(f"CODER_SHUF32 cold coder {CODERS[cc] if cc < 4 else cc}")
                if cc == 3:
                    if S - H != 1:
                        raise WalkError(f"{what}: single-symbol cold stream over {S - H} symbols")
                elif cc == 1:
                    self.il32(p, S - H, 1, what + " cold")
                elif cc == 2:
                    self.static(p, S - H, what + " cold")
                else:
                    raise WalkError(f"{what}: cold coder {cc}")
        elif coder == 1:
            self.il32(p, S, nct, what)
            if nct > 1:
                self.add("CODER_IL32 with contexts")
        elif coder == 2:
            self.static(p, S, what)
        elif S != 1:
            raise WalkError(f"{what}: single-symbol coder over {S} symbols")
        raw_len = p.uv()
        if raw_len != p.end - p.p:
            raise WalkError(f"{what}: raw_len {raw_len}, {p.end - p.p} bytes left")
        p.take(raw_len)


def _uvb(b: bytes, p: int) -> tuple[int, int]:
    r = R(b, p)
    v = r.uv()
    return v, r.p


def walk(data: bytes) -> dict[str, Any]:
    """-> {"features": {name: count}, "columns": [...], "blocks": n, ...}; raises WalkError."""
    w = Walk()
    if len(data) < 560:
        raise WalkError("shorter than 560 bytes")
    top = R(data, 0, len(data), "prefix")
    if top.take(4) != b"AURA":
        raise WalkError("magic")
    ver = top.u8()
    if ver not in (11, 12, 13, 14):  # Format 1.0, 1.1, 1.2 and 1.3 (docs/SPEC.md 10)
        raise WalkError(f"version {ver}")
    if ver >= 12:
        w.add(f"version {ver}")
    flags, ncol, hlen, hcrc = top.u8(), top.u16(), top.u32(), top.u32()
    if flags & ~0x03:
        raise WalkError(f"prefix flags {flags:#x}")
    if flags & 1:
        w.add("prefix flag child axis")
    if flags & 2:
        w.add("prefix flag metadata")
    if zlib.crc32(data[528:528 + hlen], zlib.crc32(data[:12])) != hcrc:
        raise WalkError("header_crc32")
    # notes area (3.1.1)
    notes = data[16:528]
    w.add("notes area")
    if notes[495] != 0x0A or notes[496:503] != b"crc32: " or notes[511] != 0x0A:
        w.add("notes area damaged")
    elif int(notes[503:511], 16) != zlib.crc32(notes[:496]):
        w.add("notes area checksum wrong")
    for line in notes[:496].rstrip(b" \n").split(b"\n"):
        if b": " in line:
            w.add(f"notes line {line.split(b': ', 1)[0].decode()}")
    h = R(data, 528, 528 + hlen, "header")
    L = h.uv()
    plan_text = h.take(L).decode("utf-8")
    w.add("plan text" if L else "plan text empty (L = 0)")
    block_target = h.uv()
    G = h.u8()
    groups = []
    for _ in range(G):
        n = h.uv()
        groups.append((h.take(n).decode(), struct.unpack("b", bytes([h.u8()]))[0]))
    if G:
        w.add(f"groups {G}")
    ts = h.u16()
    key_mode = h.u8()
    profile = h.u8()
    w.add(f"profile {['fast', 'default', 'small'][profile]}")
    if key_mode:
        w.add(f"key_mode {key_mode}")
    nmeta = h.uv()
    if nmeta:
        w.add("metadata entries")
    for _ in range(nmeta):
        h.take(h.uv())
        h.take(h.uv())
    cols = []
    for i in range(ncol):
        c: dict[str, Any] = {"i": i}
        c["name"] = h.take(h.uv()).decode("utf-8", "replace")
        c["position"] = h.uv()
        c["type"] = t = h.u8()
        _type_params(h, t, c)
        raw_hold = h.u8()
        c["hold"] = raw_hold & 0x7F
        c["not_null"] = bool(raw_hold & 0x80)
        if c["not_null"] and ver < 12:
            raise WalkError(f"column {c['name']}: not_null requires version >= 12")
        if c["hold"] == 3:
            c["dict_index"], c["ordered"] = h.u8(), h.u8()
        c["text_form"] = tf = h.u8()
        if tf == 2:
            wd = h.u8()
            h.take(wd)
            nd = h.u8()
            h.take(nd)
            c["text_width"] = wd
        elif tf == 3:
            c["uuid_spelling"] = h.u8()
        c["kind"], c["axis"], c["scale"], c["flags"], c["pred"] = h.u8(), h.u8(), h.u8(), h.u8(), h.u8()
        if (c["flags"] & 0x80) and ver < 13:
            raise WalkError(f"column {c['name']}: key_stats requires version >= 13")
        if "dec_scale" in c:
            if ver < 14:
                raise WalkError(f"column {c['name']}: a places column requires version >= 14")
            if not c["scale"] < c["dec_scale"] <= 76 or not c["flags"] & 0x20:
                raise WalkError(f"column {c['name']}: a places column of scale {c['scale']}, type scale "
                                f"{c['dec_scale']}, flags {c['flags']:#x}")
        c["param"] = h.u8() if c["pred"] in (15, 16) else None
        c["ref_a"], c["ref_b"], c["ctx"], c["ctx_column"], c["cond"], c["role"] = \
            h.u16(), h.u16(), h.u8(), h.u16(), h.u16(), h.u8()
        cols.append(c)
    nder = h.uv()
    derived = []
    for _ in range(nder):
        d: dict[str, Any] = {"name": h.take(h.uv()).decode("utf-8", "replace"), "position": h.uv()}
        d["type"] = t = h.u8()
        _type_params(h, t, d)
        if "dec_scale" in d:
            raise WalkError(f"derived {d['name']}: a places column")
        raw_dhold = h.u8()
        d["hold"] = raw_dhold & 0x7F
        d["not_null"] = bool(raw_dhold & 0x80)
        if d["not_null"] and ver < 12:
            raise WalkError(f"derived {d['name']}: not_null requires version >= 12")
        if d["hold"] == 3:
            h.u8()
            h.u8()
        d["role"] = h.u8()
        if d["role"] & 0x3F == 1:
            d["values"] = [h.take(h.uv()) for _ in range(2)]
        else:
            d["column"], d["group"], d["level"], d["missing"] = h.u16(), h.u8(), h.uv(), h.u8()
        derived.append(d)
    if nder:
        bf = h.u8()
        w.add(f"book_flags {bf}")
        for bit, name in ((1, "no snapshot"), (2, "no time"), (4, "empty rows")):
            if bf & bit:
                w.add(f"book_flags {name}")
    h.done()
    # features of the header
    for c in cols:
        w.add(f"type {TYPES[c['type']]}")
        w.add(f"kind {KIND[c['kind']]}")
        w.add(f"pred {PRED[c['pred']]}")
        w.add(f"ctx {CTX[c['ctx']]}")
        for bit, name in FLAGS:
            if c["flags"] & bit:
                w.add(f"flag {name}")
        if c["hold"]:
            w.add(f"hold {['plain', 'large', 'view', 'dict'][c['hold']]}")
        if c["text_form"]:
            w.add(f"text form {['', 'integer', 'template', 'uuid'][c['text_form']]}")
            if c["text_form"] == 3:
                w.add(f"text form uuid spelling {c['uuid_spelling']}")
        if c["type"] == 14:
            w.add(f"timestamp unit {c['unit']}")
            if c.get("tz"):
                w.add("timestamp zone")
        if c["type"] in (17, 18, 19):
            w.add(f"{TYPES[c['type']]} unit {c['unit']}")
        if c["type"] == 13:
            w.add(f"decimal width {c['dec_width']}")
        if c["kind"] == 1:
            w.add("float64 raw bits (scale 255)" if c["scale"] == 255 else "float64 decimal scale")
        if c["kind"] == 0 and c["scale"]:
            w.add("int64 decimal scale")
        if c["axis"]:
            w.add("child axis column")
        if c["role"]:
            w.add(f"role {ROLES.get(c['role'] & 0x3F, c['role'] & 0x3F)}")
            if c["role"] & 0x80:
                w.add("role hidden")
            if c["role"] & 0x40:
                w.add("role found")
        if c["pred"] == 16:
            w.add(f"follow planned form {c['param']}")
    for d in derived:
        r_ = d["role"] & 0x3F
        w.add(f"derived {ROLES.get(r_, r_)}")
        if r_ == 8:
            w.add(f"derived level value missing {['null', 'nan', 'none'][d['missing']]}")
        if d["role"] & 0x40:
            w.add("derived role found")
    if ts != NO_COL:
        w.add("time column")
        tc = cols[ts]
        order = "UINT64" if tc["type"] == 9 else "F16" if tc["type"] == 10 else \
            "F32" if tc["flags"] & 0x40 else "F64" if tc["kind"] == 1 and tc["scale"] == 255 else "INT64"
        w.add(f"time order {order}")
    # trailer, directory, optional attachment directory, dictionaries
    tr = R(data, len(data) - 32, len(data), "trailer")
    idx_off, dict_off, nblocks, fcrc, adir_len = tr.u64(), tr.u64(), tr.u32(), tr.u32(), tr.u32()
    if tr.take(4) != b"AIX1":
        raise WalkError("trailer")
    foot_end = len(data) - 32
    if not 528 + hlen <= dict_off <= idx_off <= foot_end or adir_len > foot_end - idx_off:
        raise WalkError("trailer offsets")
    if zlib.crc32(data[dict_off:foot_end]) != fcrc:
        raise WalkError("footer_crc32")
    attach_dir_off = foot_end - adir_len
    d = R(data, idx_off, attach_dir_off, "directory")
    key_cols = [c for c in cols if c["flags"] & 0x80]
    if len(key_cols) > 8:
        raise WalkError(f"too many key_stats columns ({len(key_cols)} > 8)")
    str_key_max: dict[int, int] = {}
    blocks, off, mts = [], 0, 0
    blocks_end = 528 + hlen
    for bi_idx in range(nblocks):
        off += d.uv()
        ln, pr = d.uv(), d.uv()
        cr = d.uv() if G else 0
        mts += d.sv()
        span = d.uv()
        crc = d.u32()
        if zlib.crc32(data[off:off + ln]) != crc:
            raise WalkError(f"block_crc32 of block {len(blocks)}")
        for kc in key_cols:
            tag = d.u8()
            has_null = bool(tag & 1)
            is_range = bool(tag & 2)
            cnt = tag >> 2
            if has_null and not (kc["flags"] & 0x02):
                raise WalkError(f"block {bi_idx} key_stats {kc['name']}: has_null on non-nullable column")
            if is_range and cnt != 0:
                raise WalkError(f"block {bi_idx} key_stats {kc['name']}: range with count {cnt}")
            if not is_range and cnt > 32:
                raise WalkError(f"block {bi_idx} key_stats {kc['name']}: set count {cnt} > 32")
            if pr == 0 and tag != 0:
                raise WalkError(f"block {bi_idx} key_stats {kc['name']}: non-zero tag on empty block")
            if pr > 0 and tag == 0:
                raise WalkError(f"block {bi_idx} key_stats {kc['name']}: empty stats on non-empty block")
            is_str = kc["kind"] == 4
            is_u = is_str or kc["type"] == 9
            bias = 0 if is_u else (1 << 63)
            max_u = (1 << 64) - 1
            if has_null:
                w.add("key stats (nulls)")
            if is_range:
                w.add("key stats (range)")
                lo_raw = d.uv() if is_u else (d.sv() & max_u)
                kspan = d.uv()
                lo_u = lo_raw ^ bias
                if kspan > max_u - lo_u:
                    raise WalkError(f"block {bi_idx} key_stats {kc['name']}: range overflow")
                hi_u = lo_u + kspan
                if is_str:
                    str_key_max[kc["i"]] = max(str_key_max.get(kc["i"], -1), hi_u)
            elif cnt > 0:
                w.add("key stats (set)")
                first_raw = d.uv() if is_u else (d.sv() & max_u)
                prev_u = first_raw ^ bias
                for _ in range(cnt - 1):
                    gap = d.uv()
                    if gap == max_u or gap + 1 > max_u - prev_u:
                        raise WalkError(f"block {bi_idx} key_stats {kc['name']}: set overflow")
                    prev_u += gap + 1
                if is_str:
                    str_key_max[kc["i"]] = max(str_key_max.get(kc["i"], -1), prev_u)
            elif has_null:
                w.add("key stats (all null)")
        blocks_end = max(blocks_end, off + ln)
        blocks.append((off, ln, pr, cr))
    d.done()
    w.add(f"blocks {'1' if nblocks == 1 else 'several'}" if nblocks else "no blocks")
    attachments = []
    if adir_len > 0:
        ar = R(data, attach_dir_off, foot_end, "attachment directory")
        na = ar.uv()
        if not 1 <= na <= 64:
            raise WalkError(f"attachment count {na}")
        seen_names: set[str] = set()
        prev_end = blocks_end
        for _ in range(na):
            nl = ar.uv()
            if not 1 <= nl <= 63:
                raise WalkError(f"attachment name length {nl}")
            raw_name = ar.take(nl)
            if b"\x00" in raw_name:
                raise WalkError("attachment name contains NUL")
            name = raw_name.decode("utf-8")
            if name in seen_names:
                raise WalkError(f"duplicate attachment {name!r}")
            seen_names.add(name)
            codec, aflags = ar.u8(), ar.u8()
            aoff, slen, rlen, acrc = ar.uv(), ar.uv(), ar.uv(), ar.u32()
            if aoff < prev_end or aoff + slen > dict_off:
                raise WalkError(f"attachment {name!r} range out of bounds")
            if zlib.crc32(data[aoff:aoff + slen]) != acrc:
                raise WalkError(f"attachment {name!r} crc32")
            w.add(f"attachment codec {codec}")
            if codec == 0:
                if slen != rlen:
                    raise WalkError(f"raw attachment {name!r} len mismatch")
            elif codec == 1:
                pr_att = R(data, aoff, aoff + slen, f"attachment {name!r}")
                done = 0
                while done < rlen:
                    cn = pr_att.uv()
                    if not 1 <= cn <= 65536 or done + cn > rlen:
                        raise WalkError(f"attachment {name!r} chunk length {cn}")
                    w.lane(pr_att, 1, f"attachment {name!r} chunk")
                    done += cn
                pr_att.done()
            prev_end = aoff + slen
            attachments.append({"name": name, "codec": codec, "flags": aflags,
                                "offset": aoff, "stored_len": slen, "raw_len": rlen, "crc32": acrc})
        ar.done()
        w.add("attachments")
    # dictionaries (8.2, 8.3): one record per STR or text-form column, in column order
    dr = R(data, dict_off, idx_off, "dictionary section")
    for c in cols:
        if c["kind"] != 4 and not c["text_form"]:
            continue
        rec0 = dr.p
        cnt = dr.uv()
        if c["i"] in str_key_max and str_key_max[c["i"]] >= cnt:
            raise WalkError(f"key_stats of {c['name']}: id {str_key_max[c['i']]} >= dict count {cnt}")
        if cnt == 0:
            w.add("dictionary empty record")
            continue
        dr.uv()
        body = dr.sub(dr.uv(), f"dictionary of {c['name']}")
        rec_end = body.end
        if zlib.crc32(data[rec0:rec_end]) != dr.u32():
            raise WalkError(f"rec_crc32 of {c['name']}")
        nchunks, seen = 0, 0
        while body.p < body.end:
            n = body.uv()
            bm = body.u8()
            if not 1 <= n <= 65536 or bm > (2 if ver >= 12 else 1):
                raise WalkError(f"dictionary chunk n {n} byte_mode {bm}")
            w.add(f"dictionary byte_mode {bm}")
            if bm == 2:  # Format 1.1: LZ sequences (8.3)
                for what in ("prefix", "len_delta"):
                    w.lane(body, 1, f"dictionary {what} of {c['name']}")
                body.uv()  # nseq
                for what in ("ll", "ml", "of", "lit"):
                    w.lane(body, 1, f"dictionary lz {what} of {c['name']}")
            else:
                for what in ("prefix", "len_delta", "suffix"):
                    w.lane(body, 1, f"dictionary {what} of {c['name']}")
            nchunks += 1
            seen += n
        if seen != cnt:
            raise WalkError(f"dictionary of {c['name']}: chunks hold {seen} of {cnt}")
        w.add("dictionary record")
        if nchunks > 1:
            w.add("dictionary several chunks")
        if c["text_form"]:
            w.add("dictionary of text-form exceptions")
    dr.done()
    # blocks (section 4)
    sc = {"cols": cols, "G": G}
    ladder = next((c["i"] for c in cols if c["pred"] == 10), None)
    states = [c["i"] for c in cols if c["pred"] == 11][:8]
    for bi, (off, ln, pr, cr) in enumerate(blocks):
        _block(w, R(data, off, off + ln, f"block {bi}"), sc, ladder, states, pr, cr)
    return {"features": w.features, "columns": cols, "derived": derived, "blocks": nblocks, "plan_text": plan_text,
            "ts_column": ts, "groups": groups, "block_target": block_target}


def _type_params(h: R, t: int, c: dict[str, Any]) -> None:
    if t == 14:
        c["unit"] = h.u8()
        c["tz"] = h.take(h.uv()).decode()
    elif t in (17, 18, 19):
        c["unit"] = h.u8()
    elif t == 13:
        c["dec_width"], c["dec_precision"] = h.u8(), h.u8()
        if c["dec_width"] & 0x80:  # a places column (4.7)
            c["dec_width"] &= 0x7F
            c["dec_scale"] = h.u8()
    elif t == 22:
        c["fixed_width"] = h.uv()


def _nct(c: dict[str, Any], items: int) -> int:
    """The context count of a column's value lane (5.2)."""
    mode = c["ctx"]
    if mode == 0 or items == 0:
        return 1
    if mode == 5:
        return 8 if c["axis"] == 1 else 1
    if c["ctx_column"] == NO_COL:
        return 1
    if mode == 3 and c["ref_a"] == NO_COL:
        return 1
    return CTX_CLASSES[mode]


def _block(w: Walk, r: R, sc: dict[str, Any], ladder: int | None, states: list[int], pr: int, cr: int) -> None:
    cols, G = sc["cols"], sc["G"]
    P = r.uv()
    if P != pr:
        raise WalkError(f"{r.what}: {P} parent rows, the directory says {pr}")
    if P == 0:
        r.done()
        return
    C = 0
    if G:
        C = r.uv()
        if C != cr:
            raise WalkError(f"{r.what}: {C} child rows, the directory says {cr}")
        for g in range(G):
            w.lane(r, 1, f"{r.what} group {g} counts")
    if ladder is not None:
        lm, lw = r.u8(), r.u8()
        if lm not in (2, 3) or lw not in (16, 32):
            raise WalkError(f"{r.what}: level_mode {lm} level_width {lw}")
        w.add(f"book level_mode {lm}")
        w.add(f"book level_width {lw}")
        T = 0
        for g in range(G):
            cnt = r.uv()
            T += cnt
            if cnt:
                r.sv()
                w.lane(r, 1, f"{r.what} level gaps")
        if lw != (16 if T <= 65536 else 32):
            raise WalkError(f"{r.what}: level_width {lw} for {T} levels")
        for sc_ in states:
            m = w.lane(r, 1, f"{r.what} starting book")
            if m != 0 and m != 1:
                w.add("book starting book not empty")
            elif m == 1:
                w.add("book starting book (constant lane)")
        if len(states) > 1:
            w.add("book several STATE columns")
    follow_form: dict[int, int] = {}
    places: dict[int, set[int]] = sc.setdefault("places", {})
    n_of = [C if c["axis"] else P for c in cols]
    for c in cols:
        i, n, op = c["i"], n_of[c["i"]], c["pred"]
        if c["kind"] == 3 or n == 0:
            continue
        if "dec_scale" in c:
            p = r.u8()
            if p > c["dec_scale"] or c["dec_scale"] - p > 38:
                raise WalkError(f"{r.what}: {p} places of {c['name']}")
            places.setdefault(i, set()).add(p)
            w.add("places of a decimal column")
            if len(places[i]) == 2:
                w.add("places that differ between blocks")
        if c["flags"] & 0x04:
            of = r.u8()
            if of > 2 or (of & 1 and not c["flags"] & 0x08):
                raise WalkError(f"{r.what}: omit_flags {of} of {c['name']}")
            w.add(f"omit_flags {of}")
        if op in SEED_SV:
            r.sv()
        elif op == 4:
            if r.u8() > 1:
                raise WalkError(f"{r.what}: FLIP seed")
        elif op == 2:
            r.sv()
            if n >= 2:
                r.sv()
        elif op == 16:
            form = r.u8()
            if form > 3:
                raise WalkError(f"{r.what}: FOLLOW form {form}")
            follow_form[i] = form
            w.add(f"follow block form {form}")
            if form == 0:
                r.sv()
            elif form == 1:
                r.sv(); r.sv()
            else:
                r.sv(); r.sv(); r.sv()
                if form == 2:
                    r.uv()
        if op in SHIFT_PREDS:
            k = r.sv()
            if not -18 <= k <= 18:
                raise WalkError(f"{r.what}: reference shift {k}")
            w.add("reference shift 0" if k == 0 else "reference shift not 0")
            if op == 9:
                w.add("product with reference shift 0" if k == 0 else "product with reference shift not 0")
        if op == 15:
            e = r.u8()
            if e > 11 or (c["ref_b"] == NO_COL and e > 3):
                raise WalkError(f"{r.what}: FLOAT_EXPR expression {e}")
            w.add(f"float_expr expression {e}")
    for c in cols:
        i, n, op, fl = c["i"], n_of[c["i"]], c["pred"], c["flags"]
        what = f"{r.what} column {c['name']}"
        if c["kind"] == 3:
            p = r.sub(r.uv(), what)
            if fl & 0x02:
                hn = p.u8()
                if hn:
                    w.lane(p, 1, what + " nulls")
                    w.add("null lane")
            tag = p.u8()
            if tag == 3:
                mode = p.u8()
                w.add(f"L_BYTES16 mode {['raw', 'masked'][mode]}")
                if mode == 0:
                    p.take(16 * n)
                else:
                    masks = [p.u64() for _ in range(4)]
                    F = 128 - bin(masks[0]).count("1") - bin(masks[1]).count("1")
                    p.take((n * F + 7) // 8)
            elif tag != 0:
                raise WalkError(f"{what}: BYTES16 tag {tag}")
            if c["text_form"] == 3:
                _exceptions(w, p, 2, what)
            p.done()
            continue
        if op in (10, 11):
            nct = _nct(c, n)
            if nct > 1:
                w.add(f"context classes in a lane: {CTX[c['ctx']]}")
            w.lane(r, nct, what)
            continue
        if fl & 0x04:
            w.lane(r, 1, what + " omit lane")
            continue
        if fl & 0x02 and op in NULL_LANE_PREDS:
            w.lane(r, 1, what + " nulls")
            w.add("null lane")
        if fl & 0x02 and op in (0, 5):
            w.add("nulls in-band (special code)")
        nct = 1 if follow_form.get(i) == 2 else _nct(c, n)
        if nct > 1:
            w.add(f"context classes in a lane: {CTX[c['ctx']]}")
        w.lane(r, nct, what)
        if fl & 0x20:
            _exceptions(w, r, 2 if (c["kind"] == 1 or c["text_form"]) else 3, what,
                        "float64" if c["kind"] == 1 else ("text" if c["text_form"] else
                                                          "places" if "dec_scale" in c else "int64"))
    r.done()


def _exceptions(w: Walk, r: R, lanes: int, what: str, kind: str = "text") -> None:
    m = r.uv()
    w.add("exception section")
    if m:
        w.add(f"exceptions {kind}")
        for k in range(lanes):
            w.lane(r, 1, f"{what} exceptions lane {k}")


if __name__ == "__main__":
    for path in sys.argv[1:]:
        with open(path, "rb") as fh:
            res = walk(fh.read())
        print(path)
        for k in sorted(res["features"]):
            print(f"  {k}: {res['features'][k]}")
