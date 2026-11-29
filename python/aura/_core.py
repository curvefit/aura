"""ctypes bindings to the C core, and the loader that finds or builds its shared library."""

from __future__ import annotations

import ctypes
import hashlib
import os
import platform
import shlex
import subprocess
from ctypes import (
    POINTER,
    Structure,
    c_char,
    c_char_p,
    c_int,
    c_int8,
    c_uint16,
    c_int32,
    c_int64,
    c_uint8,
    c_uint32,
    c_uint64,
    c_void_p,
)
from pathlib import Path

AURA_MAX_COLUMNS = 1024
AURA_MASK_WORDS = AURA_MAX_COLUMNS // 64
AURA_NO_COLUMN = 0xFFFF
AURA_MAX_TZ = 63
AURA_TS_AUTO = -1
AURA_TS_NONE = -2
AURA_MAX_GROUPS = 8
AURA_MAX_NAME = 64
AURA_DEFAULT_BLOCK = 65536

AURA_ORDER_AUTO = 0
AURA_ORDER_INT64 = 1
AURA_ORDER_UINT64 = 2
AURA_ORDER_F64 = 3
AURA_ORDER_F32 = 4
AURA_ORDER_F16 = 5

AURA_KIND_INT64 = 0
AURA_KIND_FLOAT64 = 1
AURA_KIND_BOOL = 2
AURA_KIND_BYTES16 = 3
AURA_KIND_STR = 4

AURA_COL_UNSIGNED = 0x01
AURA_COL_NULLABLE = 0x02
AURA_COL_OMIT_WHEN_ZERO = 0x04
AURA_COL_SHIFT_M1 = 0x08
AURA_COL_SNAP_CLEAR = 0x10
AURA_COL_EXCEPTIONS = 0x20
AURA_COL_F32 = 0x40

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
AURA_OP_KEY_STEP = 12
AURA_OP_KEY_STATE = 13
AURA_OP_DELTA_DIFF = 14
AURA_OP_FLOAT_EXPR = 15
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

AURA_PROFILE_FAST = 0
AURA_PROFILE_DEFAULT = 1
AURA_PROFILE_SMALL = 2

AURA_OUT_F64 = 0x01
AURA_OUT_BITMAP_VALS = 0x40
AURA_OUT_BITMAP_NULLS = 0x80


class AuraLogicalC(Structure):
    _fields_ = [
        ("type", c_uint8),
        ("unit", c_uint8),
        ("hold", c_uint8),
        ("dict_index", c_uint8),
        ("dict_ordered", c_uint8),
        ("dec_width", c_uint8),
        ("dec_precision", c_uint8),
        ("dec_scale", c_uint8),
        ("fixed_width", c_uint32),
        ("tz", c_char * (AURA_MAX_TZ + 1)),
    ]


class AuraColumnC(Structure):
    _fields_ = [
        ("name", c_char * AURA_MAX_NAME),
        ("logical", AuraLogicalC),
        ("position", c_uint32),
        ("phys_kind", c_uint8),
        ("axis", c_uint8),
        ("scale", c_uint8),
        ("column_flags", c_uint8),
        ("pred_op", c_uint8),
        ("ctx_mode", c_uint8),
        ("ref_a", c_uint16),
        ("ref_b", c_uint16),
        ("ctx_column", c_uint16),
        ("cond_column", c_uint16),
        ("unit_domain", c_uint8),
        ("pred_param", c_uint8),
        ("_pad", c_uint8 * 2),
    ]


class AuraSchemaC(Structure):
    _fields_ = [
        ("num_columns", c_uint32),
        ("block_target", c_uint32),
        ("num_groups", c_uint8),
        ("ts_column", c_int32),
        ("key_mode", c_uint8),
        ("profile", c_uint8),
        ("group_names", (c_char * AURA_MAX_NAME) * AURA_MAX_GROUPS),
        ("group_dirs", c_int8 * AURA_MAX_GROUPS),
        ("columns", AuraColumnC * AURA_MAX_COLUMNS),
    ]


class AuraMaskC(Structure):
    """Set of columns: bit i of w[i // 64] selects column i."""

    _fields_ = [("w", c_uint64 * AURA_MASK_WORDS)]

    @classmethod
    def of(cls, columns) -> "AuraMaskC":
        m = cls()
        for i in columns:
            m.w[i >> 6] |= 1 << (i & 63)
        return m


class AuraArrayInC(Structure):
    _fields_ = [
        ("values", c_void_p),
        ("offsets", c_void_p),
        ("validity", c_void_p),
        ("offset", c_int64),
        ("flags", c_uint32),
        ("dict_offsets", c_void_p),
        ("dict_bytes", c_void_p),
        ("dict_len", c_int64),
    ]


class AuraColumnSpecC(Structure):
    _fields_ = [("name", c_char_p), ("type", AuraLogicalC)]


class AuraRelationC(Structure):
    _fields_ = [("kind", c_uint8), ("code", c_uint8), ("column", c_char_p)]


class AuraMetaC(Structure):
    _fields_ = [("key", c_char_p), ("value", c_void_p), ("value_len", c_uint32)]


class AuraWriteOptionsC(Structure):
    _fields_ = [
        ("flags", c_uint32),
        ("block_rows", c_uint32),
        ("profile", c_uint8),
        ("meta", POINTER(AuraMetaC)),
        ("nmeta", c_uint32),
        ("relations", POINTER(AuraRelationC)),
        ("nrelations", c_uint32),
    ]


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
        ("hi", c_void_p),
    ]


class AuraColOutC(Structure):
    _fields_ = [
        ("data", c_void_p),
        ("nulls", POINTER(c_uint8)),
        ("out_is_f64", c_uint8),
        ("hi", c_void_p),
    ]


class AuraReplayBlockC(Structure):
    _fields_ = [("row0", c_int64), ("rows", c_int64), ("group0", c_int64), ("groups", c_int64),
                ("index_width", c_int32), ("size_width", c_int32), ("bid_levels", c_int64), ("levels", c_int64),
                ("index", c_void_p), ("size", c_void_p), ("price", c_void_p), ("start", c_void_p),
                ("clears", c_int64), ("clear_group", c_void_p), ("clear_index", c_void_p)]


class AuraBlockBufC(Structure):
    _fields_ = [
        ("parent_rows", c_int64),
        ("child_rows", c_int64),
        ("cap_parent", c_int64),
        ("cap_child", c_int64),
        ("group_counts", POINTER(c_int64) * AURA_MAX_GROUPS),
        ("cols", c_void_p * AURA_MAX_COLUMNS),
        ("nulls", POINTER(c_uint8) * AURA_MAX_COLUMNS),
        ("col_is_f64", c_uint8 * AURA_MAX_COLUMNS),
        ("hi", c_void_p * AURA_MAX_COLUMNS),
    ]


_LIB: ctypes.CDLL | None = None


def _find_csrc() -> Path | None:
    here = Path(__file__).resolve().parent
    for cand in (here / "csrc", here.parent.parent / "csrc"):
        if (cand / "aura.c").is_file() and (cand / "aura.h").is_file():
            return cand
    return None


def _cache_dir() -> Path:
    """Private per-user directory for a library built from a source checkout."""
    env = os.environ.get("AURA_CACHE")
    if env:
        d = Path(env)
    else:
        base = os.environ.get("XDG_CACHE_HOME") or os.path.join(os.path.expanduser("~"), ".cache")
        d = Path(base) / "aura"
    d.mkdir(parents=True, exist_ok=True, mode=0o700)
    st = d.stat()
    if hasattr(os, "getuid") and (st.st_uid != os.getuid() or st.st_mode & 0o022):
        raise RuntimeError(
            f"aura: refusing to load a native library from {d}: the directory must be owned by you and "
            "not writable by others (fix its permissions or set AURA_CACHE to a private directory)"
        )
    return d


def _build_from_source(csrc: Path) -> Path:
    """Compile csrc/aura.c (the unity file of csrc/core/) for this machine into the cache (once per source, CPU
    and flags) and return its path.

    No instruction-set flags: the library holds every variant of its CPU family and picks one when it is
    loaded (AURA_ISA forces one). CC and CFLAGS are honoured."""
    arch = platform.machine().lower()
    arch = {"amd64": "x86_64", "arm64": "aarch64"}.get(arch, arch)
    if arch not in ("x86_64", "aarch64"):
        raise RuntimeError(
            f"aura: unsupported CPU architecture {arch!r}; the codec core is built and tested only on x86-64 and "
            "arm64/aarch64"
        )
    flags = shlex.split(os.environ.get("CFLAGS", ""))
    cc = os.environ.get("CC", "cc")
    # the unity file aura.c includes the modules under core/: every source byte is part of the key
    sources = [csrc / "aura.h", csrc / "aura.c", *sorted((csrc / "core").glob("*.[ch]"))]
    key = b"\0".join(p.read_bytes() for p in sources) + b"\0" + "\0".join([arch, cc, *flags]).encode()
    digest = hashlib.sha256(key).hexdigest()[:16]
    cache_dir = _cache_dir()
    ext = ".dylib" if platform.system() == "Darwin" else ".so"
    so_path = cache_dir / f"libaura_{digest}{ext}"
    if so_path.is_file():
        return so_path
    cmd = [cc, "-O3", "-std=c11", "-fPIC", "-shared", f"-I{csrc}", *flags,
           str(csrc / "aura.c"), "-o", "", "-lpthread", "-lm"]
    tmp_so = cache_dir / f".tmp_{os.getpid()}_{so_path.name}"
    cmd[cmd.index("")] = str(tmp_so)
    try:
        res = subprocess.run(cmd, capture_output=True, text=True)
    except FileNotFoundError:
        raise RuntimeError(
            f"aura: cannot build the native library: C compiler {cc!r} not found. Install gcc or clang "
            "(or set CC), or install a prebuilt package with `pip install .` from the repository root, "
            "or set AURA_LIB=/path/to/libaura.so."
        ) from None
    if res.returncode != 0:
        raise RuntimeError(f"aura: compiling the C core failed ({' '.join(cmd)}):\n{res.stderr}")
    os.replace(tmp_so, so_path)
    return so_path


def _locate_lib() -> Path:
    """AURA_LIB, else the library built at install time, else build once from a source checkout."""
    env_lib = os.environ.get("AURA_LIB")
    if env_lib:
        if not os.path.isfile(env_lib):
            raise RuntimeError(f"aura: AURA_LIB is set to {env_lib!r}, which does not exist")
        return Path(env_lib)
    here = Path(__file__).resolve().parent
    built = sorted(here.glob("_libaura*.so")) + sorted(here.glob("_libaura*.dylib"))
    if built:
        return built[0]
    csrc = _find_csrc()
    if csrc is None:
        raise RuntimeError(
            "aura: the native library is missing from this installation. Reinstall with `pip install .` "
            "from the repository root (needs a C compiler), or set AURA_LIB=/path/to/libaura.so."
        )
    return _build_from_source(csrc)


def load_lib() -> ctypes.CDLL:
    global _LIB
    if _LIB is not None:
        return _LIB
    so_path = _locate_lib()

    lib = ctypes.CDLL(str(so_path))

    lib.aura_schema_init.argtypes = [POINTER(AuraSchemaC)]
    lib.aura_schema_init.restype = None

    lib.aura_schema_add_column.argtypes = [
        POINTER(AuraSchemaC), c_char_p, c_uint8, c_uint8, c_uint8,
        c_uint8, c_uint8, c_uint16, c_uint16, c_uint8, c_uint16,
    ]
    lib.aura_schema_add_column.restype = c_int

    lib.aura_writer_open.argtypes = [
        POINTER(c_void_p), c_char_p, POINTER(AuraColumnSpecC), c_uint32, POINTER(AuraWriteOptionsC),
    ]
    lib.aura_writer_open.restype = c_int
    lib.aura_writer_write.argtypes = [c_void_p, POINTER(AuraArrayInC), c_int64]
    lib.aura_writer_write.restype = c_int
    lib.aura_last_error.argtypes = []
    lib.aura_last_error.restype = c_char_p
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
    if hasattr(lib, "aura_file_column_bytes"):
        lib.aura_file_column_bytes.argtypes = [c_void_p, POINTER(c_int64)]
        lib.aura_file_column_bytes.restype = c_int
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
    if hasattr(lib, "aura_file_str_dict"):
        lib.aura_file_str_dict.argtypes = [
            c_void_p, c_uint32, POINTER(c_int64), POINTER(POINTER(c_int64)), POINTER(POINTER(c_uint8)),
        ]
        lib.aura_file_str_dict.restype = c_int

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
    lib.aura_file_select_blocks_by.argtypes = [
        c_void_p, c_int, c_int, c_int64, c_int, c_int64,
        POINTER(c_int64), POINTER(c_int64), POINTER(c_int64), POINTER(c_int64),
    ]
    lib.aura_file_select_blocks_by.restype = c_int
    lib.aura_file_block_time_range.argtypes = [c_void_p, c_int, c_int64, POINTER(c_int64), POINTER(c_int64)]
    lib.aura_file_block_time_range.restype = c_int
    lib.aura_file_blocks_aligned.argtypes = [c_void_p, c_int64, c_int64]
    lib.aura_file_blocks_aligned.restype = c_int

    lib.aura_file_read_blocks.argtypes = [
        c_void_p, c_int64, c_int64, POINTER(AuraMaskC),
        POINTER(AuraColOutC), POINTER(POINTER(c_int64)), c_int32, c_int,
    ]
    lib.aura_file_read_blocks.restype = c_int

    if hasattr(lib, "aura_file_read_flat"):
        lib.aura_file_read_flat.argtypes = [
            c_void_p, c_int64, c_int64, POINTER(AuraMaskC), POINTER(AuraColOutC), POINTER(AuraColOutC),
            POINTER(c_uint8), POINTER(POINTER(c_int64)), c_int32, c_int,
        ]
        lib.aura_file_read_flat.restype = c_int

    lib.aura_file_deps_mask.argtypes = [c_void_p, POINTER(AuraMaskC), POINTER(AuraMaskC)]
    lib.aura_file_deps_mask.restype = None

    lib.aura_file_read_depth.argtypes = [
        c_void_p, c_int64, c_int64, c_int32, c_int,
        POINTER(c_int64), c_void_p, c_void_p, c_void_p, c_void_p, c_int32, c_int,
    ]
    lib.aura_file_read_depth.restype = c_int
    lib.aura_file_read_depth_ex.argtypes = [
        c_void_p, c_int64, c_int64, c_int32, c_int,
        POINTER(c_int64), POINTER(c_uint8), c_void_p, c_void_p, c_void_p, c_void_p, c_int32, c_int,
    ]
    lib.aura_file_read_depth_ex.restype = c_int
    if hasattr(lib, "aura_file_read_wide"):
        lib.aura_file_read_wide.argtypes = [
            c_void_p, c_int64, c_int64, POINTER(AuraMaskC), POINTER(c_int32), POINTER(c_uint8),
            POINTER(POINTER(c_void_p)), POINTER(POINTER(POINTER(c_uint8))), c_int32, c_int,
        ]
        lib.aura_file_read_wide.restype = c_int

    lib.aura_file_read_replay.argtypes = [c_void_p, c_int64, c_int64, c_int32, c_int, POINTER(c_void_p)]
    lib.aura_file_read_replay.restype = c_int
    lib.aura_replay_num_blocks.argtypes = lib.aura_replay_groups.argtypes = [c_void_p]
    lib.aura_replay_num_blocks.restype = lib.aura_replay_groups.restype = c_int64
    lib.aura_replay_block.argtypes = [c_void_p, c_int64]
    lib.aura_replay_block.restype = POINTER(AuraReplayBlockC)
    lib.aura_replay_group_rows.argtypes = [c_void_p]
    lib.aura_replay_group_rows.restype = c_void_p
    lib.aura_replay_group_column.argtypes = [c_void_p, c_uint32, c_void_p]
    lib.aura_replay_group_column.restype = c_void_p
    lib.aura_replay_free.argtypes = [c_void_p]
    lib.aura_replay_free.restype = None

    lib.aura_block_buf_create.argtypes = [POINTER(AuraSchemaC), POINTER(AuraMaskC)]
    lib.aura_block_buf_create.restype = POINTER(AuraBlockBufC)
    lib.aura_block_buf_destroy.argtypes = [POINTER(AuraBlockBufC)]
    lib.aura_block_buf_destroy.restype = None
    lib.aura_file_scan_block.argtypes = [
        c_void_p, c_int64, POINTER(AuraMaskC), POINTER(AuraBlockBufC), c_int,
    ]
    lib.aura_file_scan_block.restype = c_int
    lib.aura_scanner_open.argtypes = [
        POINTER(c_void_p), c_void_p, c_int64, c_int64, POINTER(AuraMaskC), POINTER(AuraMaskC), c_int32, c_int,
    ]
    lib.aura_scanner_open.restype = c_int
    lib.aura_scanner_next.argtypes = [c_void_p, POINTER(POINTER(AuraBlockBufC)), POINTER(c_int64)]
    lib.aura_scanner_next.restype = c_int
    lib.aura_scanner_close.argtypes = [c_void_p]
    lib.aura_scanner_close.restype = None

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
    lib.aura_template_format.argtypes = [c_void_p, c_int64, c_void_p, c_int32, c_void_p, c_int32, c_void_p]
    lib.aura_template_format.restype = c_int
    if hasattr(lib, "aura_int64_text"):
        lib.aura_int64_text.argtypes = [c_void_p, c_void_p, c_int64, c_void_p, c_void_p, c_void_p]
        lib.aura_int64_text.restype = c_int64
        lib.aura_dict_text.argtypes = [c_void_p, c_void_p, c_int64, c_void_p, c_void_p, c_int64, c_void_p, c_void_p,
                                       c_void_p]
        lib.aura_dict_text.restype = c_int64
    if hasattr(lib, "aura_int64_text_mt"):
        lib.aura_int64_text_mt.argtypes = [c_void_p, c_void_p, c_int64, c_void_p, c_void_p, c_void_p, c_int32]
        lib.aura_int64_text_mt.restype = c_int64
        lib.aura_dict_text_mt.argtypes = [c_void_p, c_void_p, c_int64, c_void_p, c_void_p, c_int64, c_void_p,
                                          c_void_p, c_void_p, c_int32]
        lib.aura_dict_text_mt.restype = c_int64

    lib.aura_strerror.argtypes = [c_int]
    lib.aura_strerror.restype = c_char_p

    _LIB = lib
    return lib
