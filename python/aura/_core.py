"""Low-level ctypes bindings and automatic C11/AVX2 shared library builder for Aura."""

from __future__ import annotations

import ctypes
import hashlib
import os
import platform
import subprocess
import tempfile
from ctypes import (
    POINTER,
    Structure,
    c_char,
    c_char_p,
    c_int,
    c_int8,
    c_int16,
    c_int32,
    c_int64,
    c_uint8,
    c_uint32,
    c_uint64,
    c_void_p,
)
from pathlib import Path

AURA_MAX_SLOTS = 255
AURA_MASK_WORDS = 4
AURA_MAX_GROUPS = 8
AURA_MAX_NAME = 64
AURA_DEFAULT_BLOCK = 65536

AURA_KIND_INT64 = 0
AURA_KIND_FLOAT64 = 1
AURA_KIND_BOOL = 2
AURA_KIND_BYTES16 = 3
AURA_KIND_STR = 4

AURA_SF_UNSIGNED = 0x01
AURA_SF_NULLABLE = 0x02
AURA_SF_OMIT_WHEN_ZERO = 0x04
AURA_SF_SHIFT_M1 = 0x08
AURA_SF_SNAP_CLEAR = 0x10

AURA_OP_RAW = 0
AURA_OP_STEP = 1
AURA_OP_GRID = 2
AURA_OP_SIGNED_STEP = 3
AURA_OP_FLIP = 4
AURA_OP_DIFF = 5
AURA_OP_DIFF_PREV = 6
AURA_OP_CLAMP_HI = 7
AURA_OP_CLAMP_LO = 8
AURA_OP_PRODUCT = 9
AURA_OP_LADDER = 10
AURA_OP_STATE = 11
AURA_OP_AUTO = 255

AURA_CTX_NONE = 0
AURA_CTX_ZERO2 = 1
AURA_CTX_DT6 = 2
AURA_CTX_DT_FLIP4 = 3
AURA_CTX_SIGN3 = 4
AURA_CTX_DEPTH8 = 5
AURA_CTX_PRICE_PATH5 = 6
AURA_CTX_AUTO = 255

AURA_KEY_NONE = 0
AURA_KEY_GROUP_PRICE = 1
AURA_KEY_DIRECT = 2

AURA_PROFILE_FAST = 0
AURA_PROFILE_DEFAULT = 1
AURA_PROFILE_SMALL = 2


class AuraSlotC(Structure):
    _fields_ = [
        ("name", c_char * AURA_MAX_NAME),
        ("phys_kind", c_uint8),
        ("axis", c_uint8),
        ("scale", c_uint8),
        ("slot_flags", c_uint8),
        ("pred_op", c_uint8),
        ("ref_a", c_uint8),
        ("ref_b", c_uint8),
        ("ctx_mode", c_uint8),
        ("ctx_slot", c_uint8),
        ("cond_slot", c_uint8),
        ("unit_domain", c_uint8),
        ("_pad", c_uint8 * 5),
    ]


class AuraSchemaC(Structure):
    _fields_ = [
        ("num_slots", c_uint32),
        ("block_target", c_uint32),
        ("num_groups", c_uint8),
        ("ts_slot", c_int16),
        ("key_mode", c_uint8),
        ("profile", c_uint8),
        ("group_names", (c_char * AURA_MAX_NAME) * AURA_MAX_GROUPS),
        ("group_dirs", c_int8 * AURA_MAX_GROUPS),
        ("slots", AuraSlotC * AURA_MAX_SLOTS),
    ]


class AuraMaskC(Structure):
    """Set of slots: bit i of w[i // 64] selects slot i."""

    _fields_ = [("w", c_uint64 * AURA_MASK_WORDS)]

    @classmethod
    def of(cls, slots) -> "AuraMaskC":
        m = cls()
        for i in slots:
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


class AuraColInC(Structure):
    _fields_ = [
        ("data", c_void_p),
        ("nulls", POINTER(c_uint8)),
        ("input_is_f64", c_uint8),
    ]


class AuraColOutC(Structure):
    _fields_ = [
        ("data", c_void_p),
        ("nulls", POINTER(c_uint8)),
        ("out_is_f64", c_uint8),
    ]


class AuraBlockBufC(Structure):
    _fields_ = [
        ("parent_rows", c_int64),
        ("child_rows", c_int64),
        ("cap_parent", c_int64),
        ("cap_child", c_int64),
        ("group_counts", POINTER(c_int64) * AURA_MAX_GROUPS),
        ("cols", c_void_p * AURA_MAX_SLOTS),
        ("nulls", POINTER(c_uint8) * AURA_MAX_SLOTS),
        ("col_is_f64", c_uint8 * AURA_MAX_SLOTS),
    ]


_LIB: ctypes.CDLL | None = None


def _find_csrc() -> Path:
    here = Path(__file__).resolve().parent
    for cand in [here / "csrc", here.parent.parent / "csrc"]:
        if (cand / "aura.c").is_file() and (cand / "aura.h").is_file():
            return cand
    raise RuntimeError("Could not locate csrc/aura.c and csrc/aura.h")


def load_lib() -> ctypes.CDLL:
    global _LIB
    if _LIB is not None:
        return _LIB

    env_lib = os.environ.get("AURA_LIB")
    if env_lib and os.path.isfile(env_lib):
        so_path = Path(env_lib)
    else:
        csrc = _find_csrc()
        h_bytes = (csrc / "aura.h").read_bytes()
        c_bytes = (csrc / "aura.c").read_bytes()
        arch = platform.machine().lower()
        digest = hashlib.sha256(h_bytes + b"\0" + c_bytes + arch.encode()).hexdigest()[:16]
        cache_dir = Path(os.environ.get("AURA_CACHE", Path(tempfile.gettempdir()) / f"aura_cache_{os.getuid()}"))
        cache_dir.mkdir(parents=True, exist_ok=True)
        ext = ".dylib" if platform.system() == "Darwin" else ".so"
        so_path = cache_dir / f"libaura_{digest}{ext}"

        if not so_path.is_file():
            cc = os.environ.get("CC", "cc")
            flags = ["-O3", "-std=c11", "-fPIC", "-shared", f"-I{csrc}"]
            if arch in ("x86_64", "amd64"):
                flags += ["-mavx2", "-mbmi2", "-mpopcnt", "-mpclmul"]
            tmp_so = cache_dir / f".tmp_{os.getpid()}_{so_path.name}"
            cmd = [cc, *flags, str(csrc / "aura.c"), "-o", str(tmp_so), "-lpthread", "-lm"]
            res = subprocess.run(cmd, capture_output=True, text=True)
            if res.returncode != 0:
                raise RuntimeError(f"Failed to compile Aura C core:\n{res.stderr}")
            os.replace(tmp_so, so_path)

    lib = ctypes.CDLL(str(so_path))

    lib.aura_schema_init.argtypes = [POINTER(AuraSchemaC)]
    lib.aura_schema_init.restype = None

    lib.aura_schema_add_slot.argtypes = [
        POINTER(AuraSchemaC), c_char_p, c_uint8, c_uint8, c_uint8,
        c_uint8, c_uint8, c_uint8, c_uint8, c_uint8, c_uint8,
    ]
    lib.aura_schema_add_slot.restype = c_int

    lib.aura_writer_open_file.argtypes = [POINTER(c_void_p), c_char_p, POINTER(AuraSchemaC)]
    lib.aura_writer_open_file.restype = c_int
    lib.aura_writer_open_buf.argtypes = [POINTER(c_void_p), POINTER(AuraSchemaC)]
    lib.aura_writer_open_buf.restype = c_int
    lib.aura_writer_set_meta.argtypes = [c_void_p, c_char_p, POINTER(c_uint8), c_uint32]
    lib.aura_writer_set_meta.restype = c_int
    lib.aura_writer_set_str_dict.argtypes = [c_void_p, c_uint32, POINTER(c_char_p), c_uint32]
    lib.aura_writer_set_str_dict.restype = c_int
    lib.aura_writer_write_batch.argtypes = [
        c_void_p, c_int64, c_int64, POINTER(POINTER(c_int64)), POINTER(AuraColInC),
    ]
    lib.aura_writer_write_batch.restype = c_int
    lib.aura_writer_finish.argtypes = [c_void_p]
    lib.aura_writer_finish.restype = c_int
    lib.aura_writer_buf_data.argtypes = [c_void_p, POINTER(c_int64)]
    lib.aura_writer_buf_data.restype = POINTER(c_uint8)
    lib.aura_writer_close.argtypes = [c_void_p]
    lib.aura_writer_close.restype = None

    lib.aura_file_open_path.argtypes = [POINTER(c_void_p), c_char_p, c_int]
    lib.aura_file_open_path.restype = c_int
    lib.aura_file_open_mem.argtypes = [POINTER(c_void_p), POINTER(c_uint8), c_int64, c_int]
    lib.aura_file_open_mem.restype = c_int
    lib.aura_file_close.argtypes = [c_void_p]
    lib.aura_file_close.restype = None

    lib.aura_file_schema.argtypes = [c_void_p]
    lib.aura_file_schema.restype = POINTER(AuraSchemaC)
    lib.aura_file_num_blocks.argtypes = [c_void_p]
    lib.aura_file_num_blocks.restype = c_int64
    lib.aura_file_parent_rows.argtypes = [c_void_p]
    lib.aura_file_parent_rows.restype = c_int64
    lib.aura_file_child_rows.argtypes = [c_void_p]
    lib.aura_file_child_rows.restype = c_int64
    lib.aura_file_block_info.argtypes = [c_void_p, c_int64]
    lib.aura_file_block_info.restype = POINTER(AuraBlockInfoC)

    lib.aura_file_str_count.argtypes = [c_void_p, c_uint32]
    lib.aura_file_str_count.restype = c_uint32
    lib.aura_file_str_get.argtypes = [c_void_p, c_uint32, c_uint32, POINTER(c_uint32)]
    lib.aura_file_str_get.restype = c_char_p

    lib.aura_file_meta_count.argtypes = [c_void_p]
    lib.aura_file_meta_count.restype = c_uint32
    lib.aura_file_meta_key.argtypes = [c_void_p, c_uint32]
    lib.aura_file_meta_key.restype = c_char_p
    lib.aura_file_meta_val.argtypes = [c_void_p, c_uint32, POINTER(c_uint32)]
    lib.aura_file_meta_val.restype = POINTER(c_uint8)

    lib.aura_file_select_blocks.argtypes = [
        c_void_p, c_int, c_int64, c_int, c_int64,
        POINTER(c_int64), POINTER(c_int64), POINTER(c_int64), POINTER(c_int64),
    ]
    lib.aura_file_select_blocks.restype = c_int

    lib.aura_file_read_blocks.argtypes = [
        c_void_p, c_int64, c_int64, POINTER(AuraMaskC),
        POINTER(AuraColOutC), POINTER(POINTER(c_int64)), c_int32, c_int,
    ]
    lib.aura_file_read_blocks.restype = c_int

    lib.aura_file_read_depth.argtypes = [
        c_void_p, c_int64, c_int64, c_int32, c_int,
        POINTER(c_int64), c_void_p, c_void_p, c_void_p, c_void_p, c_int32, c_int,
    ]
    lib.aura_file_read_depth.restype = c_int

    lib.aura_block_buf_create.argtypes = [POINTER(AuraSchemaC), POINTER(AuraMaskC)]
    lib.aura_block_buf_create.restype = POINTER(AuraBlockBufC)
    lib.aura_block_buf_destroy.argtypes = [POINTER(AuraBlockBufC)]
    lib.aura_block_buf_destroy.restype = None
    lib.aura_file_scan_block.argtypes = [
        c_void_p, c_int64, POINTER(AuraMaskC), POINTER(AuraBlockBufC), c_int,
    ]
    lib.aura_file_scan_block.restype = c_int

    lib.aura_f64_decimal_scale.argtypes = [c_void_p, c_void_p, c_int64]
    lib.aura_f64_decimal_scale.restype = c_uint8
    lib.aura_f32_decimal_scale.argtypes = [c_void_p, c_void_p, c_int64]
    lib.aura_f32_decimal_scale.restype = c_uint8
    lib.aura_f64_first_inexact.argtypes = [c_void_p, c_void_p, c_int64, c_uint8]
    lib.aura_f64_first_inexact.restype = c_int64

    lib.aura_strerror.argtypes = [c_int]
    lib.aura_strerror.restype = c_char_p

    _LIB = lib
    return lib
