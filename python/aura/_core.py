"""ctypes bindings to the C core, and the loader that finds or builds its shared library."""

from __future__ import annotations

import ctypes
import hashlib
import os
import platform
import shlex
import shutil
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
AURA_NO_COLUMN = 0xFFFF
AURA_MAX_TZ = 63
AURA_TS_AUTO = -1
AURA_TS_NONE = -2
AURA_MAX_GROUPS = 8
AURA_REPLAY_GROUP_COLUMNS = 0x1  # aura_file_read_replay: decode the message columns too
AURA_REPLAY_FIRST_VALUE = 0xFE00  # ... and only the first value per level (the quantity)
AURA_MAX_NAME = 64
AURA_MAX_ATTACHMENTS = 64
AURA_DEFAULT_BLOCK = 65536

AURA_ATTACH_RAW = 0
AURA_ATTACH_RANS = 1
AURA_ATTACH_AUTO = 255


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
AURA_COL_KEY_STATS = 0x80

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
AURA_OP_FOLLOW = 16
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

AURA_V_NONE, AURA_V_INT, AURA_V_UINT, AURA_V_FLOAT, AURA_V_TEXT, AURA_V_TIME, AURA_V_DATE, AURA_V_NULL, AURA_V_BOOL, \
    AURA_V_BYTES, AURA_V_DECIMAL = range(11)
AURA_REL_TIME, AURA_REL_SCALE, AURA_REL_ROLE, AURA_REL_PREDICT, AURA_REL_PLAIN, AURA_REL_KEY = 1, 2, 3, 4, 5, 6
AURA_W_NO_TIME, AURA_W_BOOK, AURA_W_FOLD_SNAPSHOTS, AURA_W_NO_DISCOVER, AURA_W_DISCOVER, AURA_W_ONE_BATCH = (
    0x01, 0x04, 0x08, 0x10, 0x20, 0x40
)
AURA_NOTES_BYTES = 512
# book roles (docs/SPEC.md 7.9)
ROLE_NONE, ROLE_SIDE, ROLE_PRICE, ROLE_QTY, ROLE_SNAPSHOT, ROLE_MESSAGE, ROLE_LEVEL, ROLE_CLEAR, ROLE_LEVEL_VALUE, \
    ROLE_TIME = range(10)
ROLE_COUNT = 10
ROLE_GAP, ROLE_UNKNOWN = 10, 11  # Format 1.1: a book's gap flag, and its hidden unknown flag (docs/SPEC.md 7.10)
ROLE_HIDDEN, ROLE_FOUND, ROLE_MASK = 0x80, 0x40, 0x3F
BOOK_NO_SNAPSHOT, BOOK_NO_TIME = 0x01, 0x02
EVIDENCE_NONE, EVIDENCE_STATED, EVIDENCE_VALUES, EVIDENCE_NAME = range(4)
LAYOUT_NONE, LAYOUT_FLAT, LAYOUT_WIDE = range(3)
SUGGEST_CANDIDATES = 8
AURA_MISSING_NULL, AURA_MISSING_NAN, AURA_MISSING_NONE = range(3)
AURA_VIEW_TABLE, AURA_VIEW_LEVELS, AURA_VIEW_DEPTH = range(3)
AURA_OUT_BOOL_BYTES = 0x100
AURA_OUT_NULL_BYTES = 0x200
AURA_OUT_TICKS = 0x400
AURA_OUT_DEC_F64 = 0x800
AURA_OUT_TEXT_DICT = 0x1000
AURA_OUT_TEXT_DICT_HELD = 0x2000



class AuraRepairReportC(Structure):
    _fields_ = [("blocks_kept", c_int64), ("blocks_dropped", c_int64), ("rows_kept", c_int64), ("rows_dropped", c_int64),
                ("level_rows_kept", c_int64), ("level_rows_dropped", c_int64), ("bytes_unread", c_int64),
                ("scanned", ctypes.c_int32), ("attachments_dropped", ctypes.c_int32)]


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
        ("not_null", c_uint8),  # Format 1.1: declared not null (an Arrow field with nullable=False)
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
        ("text_form", c_uint8),
        ("text_arg", c_uint8),
        ("text_ndig", c_uint8),
        ("text_pos", c_uint8 * 18),
        ("text_lit", c_uint8 * 64),
        ("role", c_uint8),
    ]


class AuraSchemaC(Structure):
    _fields_ = [
        ("num_columns", c_uint32),
        ("block_target", c_uint32),
        ("num_groups", c_uint8),
        ("ts_column", c_int32),
        ("key_mode", c_uint8),
        ("profile", c_uint8),
        ("num_derived", c_uint16),
        ("book_flags", c_uint8),
        ("group_names", (c_char * AURA_MAX_NAME) * AURA_MAX_GROUPS),
        ("group_dirs", c_int8 * AURA_MAX_GROUPS),
        ("columns", AuraColumnC * AURA_MAX_COLUMNS),
    ]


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


class AuraDerivedC(Structure):
    _fields_ = [("name", c_char * AURA_MAX_NAME), ("logical", AuraLogicalC), ("position", c_uint32), ("role", c_uint8),
                ("group", c_uint8), ("missing", c_uint8), ("column", c_uint16), ("level", c_uint32),
                ("value_len", c_uint8 * 2), ("value", (c_uint8 * AURA_MAX_NAME) * 2)]


class AuraValueC(Structure):
    _fields_ = [("kind", c_uint8), ("nanos", c_uint32), ("i", c_int64), ("u", c_uint64), ("f", ctypes.c_double),
                ("text", c_char_p), ("len", c_int64)]


class AuraRelationC(Structure):
    _fields_ = [("kind", c_uint8), ("code", c_uint8), ("column", c_char_p), ("values", POINTER(AuraValueC)),
                ("nvalues", c_uint32), ("ref_a", c_char_p), ("ref_b", c_char_p)]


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
        ("description", c_char_p),
        ("plan", c_void_p),
        ("plan_len", c_int64),
    ]


class AuraReplayBlockC(Structure):
    _fields_ = [("row0", c_int64), ("rows", c_int64), ("group0", c_int64), ("groups", c_int64),
                ("index_width", c_int32), ("size_width", c_int32), ("bid_levels", c_int64), ("levels", c_int64),
                ("index", c_void_p), ("size", c_void_p), ("price", c_void_p), ("start", c_void_p),
                ("clears", c_int64), ("clear_group", c_void_p), ("clear_index", c_void_p),
                ("values", c_int32), ("value_width", c_int32 * 8), ("value", c_void_p * 8),
                ("value_start", c_void_p * 8)]




class AuraTopsC(Structure):  # the outputs of the calls for backtest logic (docs/replay.md)
    _fields_ = [(n, c_void_p) for n in ("bid_index", "ask_index", "bid_size", "ask_size", "bid_src", "ask_src")]


class AuraPredicateC(Structure):
    _fields_ = [("column", c_char_p), ("values", POINTER(AuraValueC)), ("nvalues", c_uint32)]


ALLOC_FN = ctypes.CFUNCTYPE(c_void_p, c_void_p, ctypes.c_size_t)
FREE_FN = ctypes.CFUNCTYPE(None, c_void_p, c_void_p)


class AuraAllocatorC(Structure):
    _fields_ = [("alloc", ALLOC_FN), ("free", FREE_FN), ("ctx", c_void_p)]


class AuraReadOptionsC(Structure):
    _fields_ = [("columns", POINTER(c_char_p)), ("ncolumns", c_uint32), ("start", POINTER(AuraValueC)),
                ("end", POINTER(AuraValueC)), ("where", POINTER(AuraPredicateC)), ("nwhere", c_uint32), ("view", c_uint8),
                ("depth", c_uint32), ("out_flags", c_uint32), ("nthreads", c_int32), ("verify_crc", c_uint8),
                ("allocator", POINTER(AuraAllocatorC)), ("rows", POINTER(ctypes.c_uint64)), ("nrows", ctypes.c_uint64)]


class AuraOhlcvOptionsC(Structure):
    _fields_ = [("ts_column", c_char_p), ("price_column", c_char_p), ("qty_column", c_char_p),
                ("interval", c_int64), ("interval_text", c_char_p), ("start", POINTER(AuraValueC)),
                ("end", POINTER(AuraValueC)), ("where", POINTER(AuraPredicateC)), ("nwhere", c_uint32),
                ("out_flags", c_uint32), ("nthreads", c_int32), ("verify_crc", c_uint8)]


class AuraOhlcvC(Structure):
    _fields_ = [("bars", c_int64), ("rows_scanned", c_int64), ("interval", c_int64),
                ("time_unit", c_uint8), ("ts_type", AuraLogicalC), ("is_ticks", c_uint8),
                ("price_scale", c_uint8), ("qty_scale", c_uint8), ("ts", POINTER(c_int64)),
                ("open", c_void_p), ("high", c_void_p), ("low", c_void_p), ("close", c_void_p),
                ("volume", c_void_p), ("count", POINTER(c_int64))]


class AuraArrayOutC(Structure):
    _fields_ = [("name", c_char_p), ("column", c_uint32), ("type", AuraLogicalC), ("values_type", c_uint8),
                ("offsets_width", c_uint8), ("dict_offsets_width", c_uint8), ("list_size", c_uint32), ("value_bytes", c_uint32),
                ("length", c_int64), ("null_count", c_int64), ("values", c_void_p), ("offsets", c_void_p),
                ("validity", c_void_p), ("dict_offsets", c_void_p), ("dict_bytes", c_void_p), ("dict_len", c_int64)]


class AuraFileInfoC(Structure):
    _fields_ = [("ncolumns", c_uint32), ("rows", c_int64), ("level_rows", c_int64), ("blocks", c_int64),
                ("groups", c_int32), ("file_bytes", c_int64), ("block_rows", c_uint32), ("time_column", c_int32),
                ("time_unit", c_uint8), ("has_time_range", c_uint8), ("time_min", AuraValueC),
                ("time_max", AuraValueC)]


class AuraAttachmentInfoC(Structure):
    _fields_ = [("name", c_char * AURA_MAX_NAME), ("codec", c_uint8), ("flags", c_uint8),
                ("crc32", c_uint32), ("offset", c_uint64), ("stored_len", c_uint64), ("raw_len", c_uint64)]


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
    is_win = platform.system() == "Windows"
    cc = os.environ.get("CC")
    if not cc:
        if is_win:
            cc = next(
                (p for p in (shutil.which("clang"), shutil.which("clang-cl"), shutil.which("gcc"),
                             r"C:\Program Files\LLVM\bin\clang.exe", r"C:\Program Files\LLVM\bin\clang-cl.exe")
                 if p and os.path.isfile(p)),
                "clang",
            )
        else:
            cc = "cc"
    # the unity file aura.c includes the modules under core/: every source byte is part of the key
    sources = [csrc / "aura.h", csrc / "aura.c", *sorted((csrc / "core").glob("*.[ch]"))]
    key = b"\0".join(p.read_bytes() for p in sources) + b"\0" + "\0".join([arch, cc, *flags]).encode()
    digest = hashlib.sha256(key).hexdigest()[:16]
    cache_dir = _cache_dir()
    ext = ".dll" if is_win else (".dylib" if platform.system() == "Darwin" else ".so")
    so_path = cache_dir / f"libaura_{digest}{ext}"
    if so_path.is_file():
        return so_path
    tmp_so = cache_dir / f".tmp_{os.getpid()}_{so_path.name}"
    if is_win and "clang-cl" in Path(cc).stem.lower():
        cmd = [cc, "/nologo", "/O2", "/std:c11", "/DAURA_BUILD_DLL", "/LD", f"/I{csrc}", *flags,
               str(csrc / "aura.c"), f"/Fe:{tmp_so}"]
    elif is_win:
        extra = ["-static-libgcc"] if "gcc" in Path(cc).stem.lower() else []
        cmd = [cc, "-O3", "-std=c11", "-DAURA_BUILD_DLL", "-shared", *extra, f"-I{csrc}", *flags,
               str(csrc / "aura.c"), "-o", str(tmp_so)]
    else:
        cmd = [cc, "-O3", "-std=c11", "-fPIC", "-shared", f"-I{csrc}", *flags,
               str(csrc / "aura.c"), "-o", str(tmp_so), "-lpthread", "-lm"]
    try:
        res = subprocess.run(cmd, capture_output=True, text=True)
    except FileNotFoundError:
        raise RuntimeError(
            f"aura: cannot build the native library: C compiler {cc!r} not found. Install gcc or clang "
            "(or set CC), or install a prebuilt package with `pip install .` from the repository root, "
            "or set AURA_LIB=/path/to/libaura."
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
    built = (
        sorted(here.glob("_libaura*.so"))
        + sorted(here.glob("_libaura*.dylib"))
        + sorted(here.glob("_libaura*.pyd"))
        + sorted(here.glob("_libaura*.dll"))
    )
    if built:
        return built[0]
    csrc = _find_csrc()
    if csrc is None:
        raise RuntimeError(
            "aura: the native library is missing from this installation. Reinstall with `pip install .` "
            "from the repository root (needs a C compiler), or set AURA_LIB=/path/to/libaura.so."
        )
    return _build_from_source(csrc)


class AuraBookSuggestionC(Structure):
    _fields_ = [
        ("layout", c_uint8),
        ("column", c_int32 * ROLE_COUNT),
        ("evidence", c_uint8 * ROLE_COUNT),
        ("ncandidates", c_uint32 * ROLE_COUNT),
        ("candidates", (c_int32 * SUGGEST_CANDIDATES) * ROLE_COUNT),
        ("message", c_char * 512),
    ]


def load_lib() -> ctypes.CDLL:
    global _LIB
    if _LIB is not None:
        return _LIB
    so_path = _locate_lib()

    lib = ctypes.CDLL(str(so_path))

    lib.aura_writer_open.argtypes = [
        POINTER(c_void_p), c_char_p, POINTER(AuraColumnSpecC), c_uint32, POINTER(AuraWriteOptionsC),
    ]
    lib.aura_writer_open.restype = c_int
    lib.aura_writer_write.argtypes = [c_void_p, POINTER(AuraArrayInC), c_int64]
    lib.aura_writer_write.restype = c_int
    lib.aura_writer_write_named.argtypes = [
        c_void_p, POINTER(AuraColumnSpecC), POINTER(AuraArrayInC), c_uint32, c_int64,
    ]
    lib.aura_writer_write_named.restype = c_int
    lib.aura_writer_check_batch.argtypes = [
        c_void_p, POINTER(AuraColumnSpecC), c_uint32, c_int64,
    ]
    lib.aura_writer_check_batch.restype = c_int
    lib.aura_writer_write_book_grouped.argtypes = [
        c_void_p,
        POINTER(AuraColumnSpecC), POINTER(AuraArrayInC), c_uint32, c_int64,
        POINTER(c_int64), POINTER(c_int64),
        POINTER(AuraColumnSpecC), POINTER(AuraArrayInC), c_uint32, c_int64,
    ]
    lib.aura_writer_write_book_grouped.restype = c_int
    lib.aura_last_error.argtypes = []
    lib.aura_last_error.restype = c_char_p
    lib.aura_writer_book_suggest.argtypes = [c_void_p, POINTER(AuraBookSuggestionC)]
    lib.aura_writer_book_suggest.restype = c_int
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
    lib.aura_file_derived.argtypes = [c_void_p, c_uint32]
    lib.aura_file_derived.restype = POINTER(AuraDerivedC)
    if hasattr(lib, "aura_file_column_bytes"):
        lib.aura_file_column_bytes.argtypes = [c_void_p, POINTER(c_int64)]
        lib.aura_file_column_bytes.restype = c_int
    lib.aura_file_num_blocks.argtypes = [c_void_p]
    lib.aura_file_num_blocks.restype = c_int64
    lib.aura_file_parent_rows.argtypes = [c_void_p]
    lib.aura_file_parent_rows.restype = c_int64
    lib.aura_file_child_rows.argtypes = [c_void_p]
    lib.aura_file_child_rows.restype = c_int64


    lib.aura_file_meta_count.argtypes = [c_void_p]
    lib.aura_file_meta_count.restype = c_uint32
    lib.aura_file_meta_key.argtypes = [c_void_p, c_uint32]
    lib.aura_file_meta_key.restype = c_char_p
    lib.aura_file_meta_val.argtypes = [c_void_p, c_uint32, POINTER(c_uint32)]
    lib.aura_file_meta_val.restype = POINTER(c_uint8)

    lib.aura_writer_add_attachment.argtypes = [c_void_p, c_char_p, c_uint8, POINTER(c_uint8), c_int64]
    lib.aura_writer_add_attachment.restype = c_int
    lib.aura_file_num_attachments.argtypes = [c_void_p]
    lib.aura_file_num_attachments.restype = c_uint32
    lib.aura_file_attachment_info.argtypes = [c_void_p, c_uint32, POINTER(AuraAttachmentInfoC)]
    lib.aura_file_attachment_info.restype = c_int
    lib.aura_file_find_attachment.argtypes = [c_void_p, c_char_p, POINTER(AuraAttachmentInfoC)]
    lib.aura_file_find_attachment.restype = c_int
    lib.aura_file_attachment_stored.argtypes = [c_void_p, c_char_p, c_int, POINTER(c_void_p), POINTER(c_int64)]
    lib.aura_file_attachment_stored.restype = c_int
    lib.aura_file_read_attachment.argtypes = [c_void_p, c_char_p, c_int, POINTER(c_void_p), POINTER(c_int64)]
    lib.aura_file_read_attachment.restype = c_int






    lib.aura_file_read_replay.argtypes = [c_void_p, c_int64, c_int64, c_int32, c_int, ctypes.c_uint32, POINTER(c_void_p)]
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
    lib.aura_replay_values.argtypes = [c_void_p]
    lib.aura_replay_values.restype = c_int32
    lib.aura_replay_value_column.argtypes = [c_void_p, c_int32]
    lib.aura_replay_value_column.restype = c_int32
    lib.aura_replay_column_state.argtypes = [c_void_p, c_uint32]
    lib.aura_replay_book_open.argtypes = [c_void_p, POINTER(c_void_p)]
    lib.aura_replay_book_close.argtypes, lib.aura_replay_book_close.restype = [c_void_p], None
    lib.aura_replay_book_messages.argtypes = [c_void_p, c_int64, POINTER(AuraTopsC), c_void_p]
    lib.aura_replay_book_messages.restype = lib.aura_replay_book_changes.restype = lib.aura_replay_book_at.restype = c_int64
    lib.aura_replay_book_changes.argtypes = [c_void_p, c_int64, c_int, POINTER(AuraTopsC)] + [c_void_p] * 3
    lib.aura_replay_book_at.argtypes = [c_void_p, c_void_p, c_void_p, c_int64, POINTER(AuraTopsC), c_void_p]
    lib.aura_replay_book_best.argtypes = [c_void_p, c_void_p]
    lib.aura_replay_column_state.restype = c_int



    lib.aura_read.argtypes = [c_void_p, POINTER(AuraReadOptionsC), POINTER(c_void_p)]
    lib.aura_read.restype = c_int
    lib.aura_result_rows.argtypes = [c_void_p]
    lib.aura_result_rows.restype = c_int64
    lib.aura_result_ncolumns.argtypes = [c_void_p]
    lib.aura_result_ncolumns.restype = c_uint32
    lib.aura_result_column.argtypes = [c_void_p, c_uint32]
    lib.aura_result_column.restype = POINTER(AuraArrayOutC)
    lib.aura_result_level_counts.argtypes = [c_void_p, c_uint32]
    lib.aura_result_level_counts.restype = c_void_p
    lib.aura_result_groups.argtypes = [c_void_p]
    lib.aura_result_groups.restype = c_void_p
    lib.aura_result_blocks.argtypes = [c_void_p, POINTER(c_int64), POINTER(c_int64)]
    lib.aura_result_blocks.restype = None
    lib.aura_result_free.argtypes = [c_void_p]
    lib.aura_result_free.restype = None
    lib.aura_scan_open.argtypes = [POINTER(c_void_p), c_void_p, POINTER(AuraReadOptionsC)]
    lib.aura_scan_open.restype = c_int
    lib.aura_scan_next.argtypes = [c_void_p, POINTER(c_void_p), POINTER(c_int64)]
    lib.aura_scan_next.restype = c_int
    lib.aura_scan_take.argtypes = [c_void_p, POINTER(c_void_p), POINTER(c_int64)]
    lib.aura_scan_take.restype = c_int
    lib.aura_scan_close.argtypes = [c_void_p]
    lib.aura_scan_close.restype = None
    lib.aura_file_info.argtypes = [c_void_p, POINTER(AuraFileInfoC)]
    lib.aura_file_info.restype = c_int
    lib.aura_file_time_ticks.argtypes = [c_void_p, c_uint32, POINTER(AuraValueC), POINTER(c_int64)]
    lib.aura_file_time_ticks.restype = c_int
    lib.aura_file_order.argtypes = [c_void_p, POINTER(c_uint32)]
    lib.aura_file_order.restype = c_int
    lib.aura_code_name.argtypes = [c_int, c_int]
    lib.aura_code_name.restype = c_char_p

    # notes, saved plans, what discovery found (docs/SPEC.md 3.1a, 5.5)
    lib.aura_file_notes.argtypes = [c_void_p, POINTER(c_void_p), POINTER(c_uint32)]
    lib.aura_file_notes.restype = c_int
    lib.aura_file_note.argtypes = [c_void_p, c_char_p, POINTER(c_void_p), POINTER(c_uint32)]
    lib.aura_file_note.restype = c_int
    lib.aura_notes_edit.argtypes = [c_char_p, c_char_p]
    lib.aura_notes_edit.restype = c_int
    lib.aura_file_plan.argtypes = lib.aura_writer_plan.argtypes = [c_void_p, POINTER(c_void_p), POINTER(c_int64)]
    lib.aura_file_plan.restype = lib.aura_writer_plan.restype = c_int
    lib.aura_plan_text.argtypes = [c_void_p, c_int64, POINTER(c_void_p)]
    lib.aura_plan_text.restype = c_int
    lib.aura_plan_parse.argtypes = [c_char_p, POINTER(c_void_p), POINTER(c_int64)]
    lib.aura_plan_parse.restype = c_int
    lib.aura_writer_suggest.argtypes = [c_void_p, POINTER(c_void_p)]
    lib.aura_writer_suggest.restype = c_int
    lib.aura_plan_work.argtypes = [POINTER(ctypes.c_uint64)]
    lib.aura_plan_work.restype = None
    lib.aura_free.argtypes = [c_void_p]
    lib.aura_join.argtypes = [c_char_p, POINTER(c_char_p), c_uint32, POINTER(c_void_p), POINTER(c_int64)]
    lib.aura_join.restype = c_int
    lib.aura_repair.argtypes = [c_char_p, c_char_p, POINTER(AuraRepairReportC), POINTER(c_void_p), POINTER(c_int64)]
    lib.aura_repair.restype = c_int
    lib.aura_ohlcv.argtypes = [c_void_p, POINTER(AuraOhlcvOptionsC), POINTER(POINTER(AuraOhlcvC))]
    lib.aura_ohlcv.restype = c_int
    lib.aura_ohlcv_free.argtypes = [POINTER(AuraOhlcvC)]
    lib.aura_ohlcv_free.restype = None
    lib.aura_free.restype = None

    lib.aura_strerror.argtypes = [c_int]
    lib.aura_strerror.restype = c_char_p

    _LIB = lib
    return lib
