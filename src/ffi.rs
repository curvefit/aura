#![allow(non_camel_case_types, dead_code)]

use std::os::raw::{c_char, c_int, c_void};

pub const AURA_MAX_COLUMNS: usize = 1024;
pub const AURA_MASK_WORDS: usize = AURA_MAX_COLUMNS / 64;
pub const AURA_NO_COLUMN: u16 = 0xFFFF;
pub const AURA_MAX_TZ: usize = 63;
pub const AURA_TS_AUTO: i32 = -1;
pub const AURA_TS_NONE: i32 = -2;
pub const AURA_MAX_GROUPS: usize = 8;
pub const AURA_MAX_NAME: usize = 64;
pub const AURA_MAX_META: usize = 32;
pub const AURA_MAX_ATTACHMENTS: usize = 64;
pub const AURA_DEFAULT_BLOCK: u32 = 65536;

pub const AURA_ATTACH_RAW: u8 = 0;
pub const AURA_ATTACH_RANS: u8 = 1;
pub const AURA_ATTACH_AUTO: u8 = 255;

#[repr(C)]
#[derive(Clone, Copy)]
pub struct AuraAttachmentInfo {
    pub name: [c_char; AURA_MAX_NAME],
    pub codec: u8,
    pub flags: u8,
    pub crc32: u32,
    pub offset: u64,
    pub stored_len: u64,
    pub raw_len: u64,
}

pub const AURA_KIND_INT64: u8 = 0;
pub const AURA_KIND_FLOAT64: u8 = 1;
pub const AURA_KIND_BOOL: u8 = 2;
pub const AURA_KIND_BYTES16: u8 = 3;
pub const AURA_KIND_STR: u8 = 4;
/// `AuraColumn::text_form`: text stored as numbers (0 = a dictionary).
pub const AURA_TEXT_DICT: u8 = 0;

pub const AURA_COL_UNSIGNED: u8 = 0x01;
pub const AURA_COL_NULLABLE: u8 = 0x02;
pub const AURA_COL_OMIT_WHEN_ZERO: u8 = 0x04;
pub const AURA_COL_SHIFT_M1: u8 = 0x08;
pub const AURA_COL_SNAP_CLEAR: u8 = 0x10;
pub const AURA_COL_EXCEPTIONS: u8 = 0x20;
pub const AURA_COL_F32: u8 = 0x40;
pub const AURA_COL_KEY_STATS: u8 = 0x80;

pub const AURA_OP_RAW: u8 = 0;
pub const AURA_OP_STEP: u8 = 1;
pub const AURA_OP_GRID: u8 = 2;
pub const AURA_OP_SIGNED_STEP: u8 = 3;
pub const AURA_OP_FLIP: u8 = 4;
pub const AURA_OP_DIFF: u8 = 5;
pub const AURA_OP_DIFF_PREV: u8 = 6;
pub const AURA_OP_CLAMP_HI: u8 = 7;
pub const AURA_OP_CLAMP_LO: u8 = 8;
pub const AURA_OP_PRODUCT: u8 = 9;
pub const AURA_OP_LADDER: u8 = 10;
pub const AURA_OP_STATE: u8 = 11;
pub const AURA_OP_KEY_STEP: u8 = 12;
pub const AURA_OP_KEY_STATE: u8 = 13;
pub const AURA_OP_DELTA_DIFF: u8 = 14;
pub const AURA_OP_FLOAT_EXPR: u8 = 15;
pub const AURA_OP_FOLLOW: u8 = 16;
pub const AURA_OP_AUTO: u8 = 255;

pub const AURA_CTX_NONE: u8 = 0;
pub const AURA_CTX_ZERO2: u8 = 1;
pub const AURA_CTX_DT6: u8 = 2;
pub const AURA_CTX_DT_FLIP4: u8 = 3;
pub const AURA_CTX_SIGN3: u8 = 4;
pub const AURA_CTX_DEPTH8: u8 = 5;
pub const AURA_CTX_PRICE_PATH5: u8 = 6;
pub const AURA_CTX_AUTO: u8 = 255;

pub const AURA_KEY_NONE: u8 = 0;
pub const AURA_KEY_GROUP_PRICE: u8 = 1;

pub const AURA_PROFILE_FAST: u8 = 0;
pub const AURA_PROFILE_DEFAULT: u8 = 1;
pub const AURA_PROFILE_SMALL: u8 = 2;

pub const AURA_OK: c_int = 0;
pub const AURA_ERR_ARGS: c_int = -1;
pub const AURA_ERR_NOMEM: c_int = -2;
pub const AURA_ERR_IO: c_int = -3;
pub const AURA_ERR_CORRUPT: c_int = -4;
pub const AURA_ERR_CRC: c_int = -5;
pub const AURA_ERR_VERSION: c_int = -6;
pub const AURA_ERR_SCHEMA: c_int = -7;
pub const AURA_ERR_OVERFLOW: c_int = -8;
pub const AURA_ERR_ISA: c_int = -9;
pub const AURA_ERR_TYPE: c_int = -10;
pub const AURA_ERR_NOT_FOUND: c_int = -11;
pub const AURA_ERR_PLAN: c_int = -12;

/* Logical types (AuraType) */
pub const AURA_T_NULL: u8 = 0;
pub const AURA_T_BOOL: u8 = 1;
pub const AURA_T_INT8: u8 = 2;
pub const AURA_T_INT16: u8 = 3;
pub const AURA_T_INT32: u8 = 4;
pub const AURA_T_INT64: u8 = 5;
pub const AURA_T_UINT8: u8 = 6;
pub const AURA_T_UINT16: u8 = 7;
pub const AURA_T_UINT32: u8 = 8;
pub const AURA_T_UINT64: u8 = 9;
pub const AURA_T_FLOAT16: u8 = 10;
pub const AURA_T_FLOAT32: u8 = 11;
pub const AURA_T_FLOAT64: u8 = 12;
pub const AURA_T_DECIMAL: u8 = 13;
pub const AURA_T_TIMESTAMP: u8 = 14;
pub const AURA_T_DATE32: u8 = 15;
pub const AURA_T_DATE64: u8 = 16;
pub const AURA_T_TIME32: u8 = 17;
pub const AURA_T_TIME64: u8 = 18;
pub const AURA_T_DURATION: u8 = 19;
pub const AURA_T_STRING: u8 = 20;
pub const AURA_T_BINARY: u8 = 21;
pub const AURA_T_FIXED_BINARY: u8 = 22;
pub const AURA_T_UUID: u8 = 23;

pub const AURA_HOLD_PLAIN: u8 = 0;
pub const AURA_HOLD_LARGE: u8 = 1;
pub const AURA_HOLD_DICT: u8 = 3;

pub const AURA_IN_BOOL_BYTES: u32 = 0x01;
pub const AURA_IN_NULL_BYTES: u32 = 0x02;
pub const AURA_IN_OFFSETS64: u32 = 0x04;
pub const AURA_IN_DICT: u32 = 0x08;

pub const AURA_REL_TIME: u8 = 1;
pub const AURA_REL_SCALE: u8 = 2;
pub const AURA_REL_ROLE: u8 = 3;
pub const AURA_REL_PREDICT: u8 = 4;
pub const AURA_REL_PLAIN: u8 = 5;
pub const AURA_REL_KEY: u8 = 6;
pub const AURA_W_NO_TIME: u32 = 0x01;
pub const AURA_W_BOOK: u32 = 0x04;
pub const AURA_W_FOLD_SNAPSHOTS: u32 = 0x08;
pub const AURA_W_NO_DISCOVER: u32 = 0x10;
pub const AURA_W_DISCOVER: u32 = 0x20;
pub const AURA_W_ONE_BATCH: u32 = 0x40;
pub const AURA_NOTES_BYTES: usize = 512;

/// Book roles (`AURA_ROLE_*` of aura.h, docs/SPEC.md 7.9).
pub const AURA_ROLE_SIDE: u8 = 1;
pub const AURA_ROLE_PRICE: u8 = 2;
pub const AURA_ROLE_QTY: u8 = 3;
pub const AURA_ROLE_SNAPSHOT: u8 = 4;
pub const AURA_ROLE_MESSAGE: u8 = 5;
pub const AURA_ROLE_LEVEL: u8 = 6;
pub const AURA_ROLE_TIME: u8 = 9;
/// Format 1.1: a book's gap flag (stated), and the hidden flag of the messages whose book is unknown (docs/SPEC.md 7.10).
pub const AURA_ROLE_GAP: u8 = 10;
pub const AURA_ROLE_UNKNOWN: u8 = 11;
/// AuraSchema.book_flags of Format 1.1: a message without levels is a row of the table (docs/SPEC.md 7.9).
pub const AURA_BOOK_EMPTY_ROWS: u8 = 0x04;
/// Role bits: a column the writer added for the book, and a role the writer found (nobody stated it).
pub const AURA_ROLE_HIDDEN: u8 = 0x80;
pub const AURA_ROLE_FOUND: u8 = 0x40;
pub const AURA_ROLE_MASK: u8 = 0x3F;
/// `AuraSchema::book_flags`: the caller stated the book has no snapshot flag / no time column.
pub const AURA_BOOK_NO_SNAPSHOT: u8 = 0x01;
pub const AURA_BOOK_NO_TIME: u8 = 0x02;

#[repr(C)]
#[derive(Clone, Copy)]
pub struct AuraLogical {
    pub type_: u8,
    pub unit: u8,
    pub hold: u8,
    pub dict_index: u8,
    pub dict_ordered: u8,
    pub dec_width: u8,
    pub dec_precision: u8,
    pub dec_scale: u8,
    pub fixed_width: u32,
    pub tz: [c_char; AURA_MAX_TZ + 1],
    /// Format 1.1: the column was declared not null (an Arrow field with nullable=false).
    pub not_null: u8,
}

/// `AuraRepairReport` of aura.h: what `aura_repair` kept and dropped.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct AuraRepairReport {
    pub blocks_kept: i64,
    pub blocks_dropped: i64,
    pub rows_kept: i64,
    pub rows_dropped: i64,
    pub level_rows_kept: i64,
    pub level_rows_dropped: i64,
    pub bytes_unread: i64,
    pub scanned: i32,
    pub attachments_dropped: i32,
}

/// A column of the caller's table that a book rebuilds (`AuraDerived` of aura.h).
#[repr(C)]
pub struct AuraDerived {
    pub name: [c_char; AURA_MAX_NAME],
    pub logical: AuraLogical,
    pub position: u32,
    pub role: u8,
    pub group: u8,
    pub missing: u8,
    pub column: u16,
    pub level: u32,
    pub value_len: [u8; 2],
    pub value: [[u8; AURA_MAX_NAME]; 2],
}

impl AuraLogical {
    /// A type without parameters.
    pub fn of(type_: u8) -> Self {
        Self {
            type_,
            unit: 0,
            hold: 0,
            dict_index: 0,
            dict_ordered: 0,
            dec_width: 0,
            dec_precision: 0,
            dec_scale: 0,
            fixed_width: 0,
            tz: [0; AURA_MAX_TZ + 1],
            not_null: 0,
        }
    }
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct AuraArrayIn {
    pub values: *const c_void,
    pub offsets: *const c_void,
    pub validity: *const u8,
    pub offset: i64,
    pub flags: u32,
    pub dict_offsets: *const c_void,
    pub dict_bytes: *const u8,
    pub dict_len: i64,
}

impl AuraArrayIn {
    /// No buffers at all.
    pub const EMPTY: Self = Self {
        values: std::ptr::null(),
        offsets: std::ptr::null(),
        validity: std::ptr::null(),
        offset: 0,
        flags: 0,
        dict_offsets: std::ptr::null(),
        dict_bytes: std::ptr::null(),
        dict_len: 0,
    };
}

#[repr(C)]
pub struct AuraColumnSpec {
    pub name: *const c_char,
    pub type_: AuraLogical,
}

#[repr(C)]
pub struct AuraRelation {
    pub kind: u8,
    pub code: u8,
    pub column: *const c_char,
    pub values: *const AuraValue,
    pub nvalues: u32,
    pub ref_a: *const c_char,
    pub ref_b: *const c_char,
}

#[repr(C)]
pub struct AuraMeta {
    pub key: *const c_char,
    pub value: *const u8,
    pub value_len: u32,
}

#[repr(C)]
pub struct AuraWriteOptions {
    pub flags: u32,
    pub block_rows: u32,
    pub profile: u8,
    pub meta: *const AuraMeta,
    pub nmeta: u32,
    pub relations: *const AuraRelation,
    pub nrelations: u32,
    pub description: *const c_char,
    pub plan: *const u8,
    pub plan_len: i64,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct AuraColumn {
    pub name: [c_char; AURA_MAX_NAME],
    pub logical: AuraLogical,
    pub position: u32,
    pub phys_kind: u8,
    pub axis: u8,
    pub scale: u8,
    pub column_flags: u8,
    pub pred_op: u8,
    pub ctx_mode: u8,
    pub ref_a: u16,
    pub ref_b: u16,
    pub ctx_column: u16,
    pub cond_column: u16,
    pub unit_domain: u8,
    pub pred_param: u8,
    pub text_form: u8,
    pub text_arg: u8,
    pub text_ndig: u8,
    pub text_pos: [u8; 18],
    pub text_lit: [u8; 64],
    pub role: u8,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct AuraSchema {
    pub num_columns: u32,
    pub block_target: u32,
    pub num_groups: u8,
    pub ts_column: i32,
    pub key_mode: u8,
    pub profile: u8,
    pub num_derived: u16,
    pub book_flags: u8,
    pub group_names: [[c_char; AURA_MAX_NAME]; AURA_MAX_GROUPS],
    pub group_dirs: [i8; AURA_MAX_GROUPS],
    pub columns: [AuraColumn; AURA_MAX_COLUMNS],
}

#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct AuraBlockInfo {
    pub offset: u64,
    pub len: u64,
    pub parent_rows: i64,
    pub child_rows: i64,
    pub parent_row0: i64,
    pub child_row0: i64,
    pub min_ts: i64,
    pub max_ts: i64,
    pub crc32: u32,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct AuraColIn {
    pub data: *const c_void,
    pub nulls: *const u8,
    pub input_is_f64: u8,
    /// High words of 128-bit values (INT64 column with exceptions), or null.
    pub hi: *const i64,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct AuraColOut {
    pub data: *mut c_void,
    pub nulls: *mut u8,
    pub out_is_f64: u8,
    /// Receives the high words of an INT64 column with exceptions, or null.
    pub hi: *mut i64,
}

impl AuraSchema {
    /// A zeroed schema on the heap: the struct holds `AURA_MAX_COLUMNS` columns (about 170 KB), too much
    /// to move around on a thread's stack.
    pub fn boxed() -> Box<Self> {
        let layout = std::alloc::Layout::new::<Self>();
        // SAFETY: the layout is non-zero; every field of AuraSchema is valid when all bits are zero
        unsafe {
            let p = std::alloc::alloc_zeroed(layout) as *mut Self;
            if p.is_null() {
                std::alloc::handle_alloc_error(layout);
            }
            Box::from_raw(p)
        }
    }
}

/// Set of columns: bit `i` of `w[i / 64]` selects column `i`.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct AuraMask {
    pub w: [u64; AURA_MASK_WORDS],
}

impl AuraMask {
    /// Mask with the first `n` columns set.
    pub fn first(n: usize) -> Self {
        let mut m = Self::default();
        for i in 0..n {
            m.set(i);
        }
        m
    }
    pub fn set(&mut self, i: usize) {
        self.w[i >> 6] |= 1u64 << (i & 63);
    }
    pub fn has(&self, i: usize) -> bool {
        (self.w[i >> 6] >> (i & 63)) & 1 == 1
    }
}

pub enum AuraWriter {}
pub enum AuraFile {}

/// One block of replay arrays (`AuraReplayBlock` of aura.h, docs/replay.md).
#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct AuraReplayBlock {
    pub row0: i64,
    pub rows: i64,
    pub group0: i64,
    pub groups: i64,
    pub index_width: i32,
    pub size_width: i32,
    pub bid_levels: i64,
    pub levels: i64,
    pub index: *const c_void,
    pub size: *const c_void,
    pub price: *const i64,
    pub start: *const c_void,
    pub clears: i64,
    pub clear_group: *const u32,
    pub clear_index: *const u32,
    pub values: i32,
    pub value_width: [i32; 8],
    pub value: [*const c_void; 8],
    pub value_start: [*const c_void; 8],
}

/// A value given to the core (`AuraValue` of aura.h): a time bound or a row filter value.
#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct AuraValue {
    pub kind: u8,
    pub nanos: u32,
    pub i: i64,
    pub u: u64,
    pub f: f64,
    pub text: *const c_char,
    pub len: i64,
}
pub const AURA_V_NONE: u8 = 0;
pub const AURA_V_INT: u8 = 1;
pub const AURA_V_UINT: u8 = 2;
pub const AURA_V_FLOAT: u8 = 3;
pub const AURA_V_TEXT: u8 = 4;
pub const AURA_V_TIME: u8 = 5;
pub const AURA_V_DATE: u8 = 6;
pub const AURA_V_NULL: u8 = 7;
pub const AURA_V_BOOL: u8 = 8;
pub const AURA_V_BYTES: u8 = 9;
pub const AURA_V_DECIMAL: u8 = 10;

/// One predicate of a row filter (`AuraPredicate` of aura.h).
#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct AuraPredicate {
    pub column: *const c_char,
    pub values: *const AuraValue,
    pub nvalues: u32,
}

pub const AURA_VIEW_TABLE: u8 = 0;
pub const AURA_VIEW_LEVELS: u8 = 1;
pub const AURA_VIEW_DEPTH: u8 = 2;
pub const AURA_OUT_BOOL_BYTES: u32 = 0x100;
pub const AURA_OUT_NULL_BYTES: u32 = 0x200;
pub const AURA_OUT_TICKS: u32 = 0x400;
pub const AURA_OUT_DEC_F64: u32 = 0x800;
pub const AURA_OUT_TEXT_DICT: u32 = 0x1000;
pub const AURA_OUT_TEXT_DICT_HELD: u32 = 0x2000;
pub const AURA_OUT_WIDE: u32 = 0x4000;

/// Options of `aura_read` / `aura_scan_open`.
#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct AuraReadOptions {
    pub columns: *const *const c_char,
    pub ncolumns: u32,
    pub start: *const AuraValue,
    pub end: *const AuraValue,
    pub where_: *const AuraPredicate,
    pub nwhere: u32,
    pub view: u8,
    pub depth: u32,
    pub out_flags: u32,
    pub nthreads: i32,
    pub verify_crc: u8,
    /// `AuraAllocator` of the result's buffers; null = the C library's.
    pub allocator: *const c_void,
    /// Row numbers to read (`nrows` of them); null = every row.
    pub rows: *const u64,
    pub nrows: u64,
}

/// One output column of a result (`AuraArrayOut`).
#[repr(C)]
#[derive(Clone, Copy)]
pub struct AuraArrayOut {
    pub name: *const c_char,
    pub column: u32,
    pub type_: AuraLogical,
    pub values_type: u8,
    pub offsets_width: u8,
    pub dict_offsets_width: u8,
    pub list_size: u32,
    pub value_bytes: u32,
    pub length: i64,
    pub null_count: i64,
    pub values: *const c_void,
    pub offsets: *const c_void,
    pub validity: *const u8,
    pub dict_offsets: *const c_void,
    pub dict_bytes: *const u8,
    pub dict_len: i64,
}

/// `aura_file_info`.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct AuraFileInfo {
    pub ncolumns: u32,
    pub rows: i64,
    pub level_rows: i64,
    pub blocks: i64,
    pub groups: i32,
    pub file_bytes: i64,
    pub block_rows: u32,
    pub time_column: i32,
    pub time_unit: u8,
    pub has_time_range: u8,
    pub time_min: AuraValue,
    pub time_max: AuraValue,
}

pub enum AuraResult {}
pub enum AuraScan {}

/// The outputs of the replay calls for backtest logic (`AuraTops` of aura.h).
#[repr(C)]
pub struct AuraTops {
    pub bid_index: *mut u32,
    pub ask_index: *mut u32,
    pub bid_size: *mut c_void,
    pub ask_size: *mut c_void,
    pub bid_src: *mut i32,
    pub ask_src: *mut i32,
}

/// The position and best of a stepped replay book (`AuraBest` of aura.h).
#[repr(C)]
#[derive(Default)]
pub struct AuraBest {
    pub block: i64,
    pub row: i64,
    pub group: i64,
    pub bid_index: i64,
    pub ask_index: i64,
    pub bid_price: i64,
    pub bid_size: i64,
    pub ask_price: i64,
    pub ask_size: i64,
}

/// `aura_file_read_replay` flag: decode the message columns too.
pub const AURA_REPLAY_GROUP_COLUMNS: u32 = 0x1;
/// `aura_file_read_replay` flag: only the first value per level (the quantity).
pub const AURA_REPLAY_FIRST_VALUE: u32 = 0xFE00;
/// `aura_replay_column_state`: a level column the file stores per update row; the arrays cannot carry it.
pub const AURA_REPLAY_COL_PER_ROW: c_int = 3;

#[repr(C)]
#[derive(Clone, Copy)]
pub struct AuraOhlcvOptions {
    pub ts_column: *const c_char,
    pub price_column: *const c_char,
    pub qty_column: *const c_char,
    pub interval: i64,
    pub interval_text: *const c_char,
    pub start: *const AuraValue,
    pub end: *const AuraValue,
    pub where_: *const AuraPredicate,
    pub nwhere: u32,
    pub out_flags: u32,
    pub nthreads: i32,
    pub verify_crc: u8,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct AuraOhlcv {
    pub bars: i64,
    pub rows_scanned: i64,
    pub interval: i64,
    pub time_unit: u8,
    pub ts_type: AuraLogical,
    pub is_ticks: u8,
    pub price_scale: u8,
    pub qty_scale: u8,
    pub ts: *mut i64,
    pub open: *mut c_void,
    pub high: *mut c_void,
    pub low: *mut c_void,
    pub close: *mut c_void,
    pub volume: *mut c_void,
    pub count: *mut i64,
}

extern "C" {
    pub fn aura_schema_init(s: *mut AuraSchema);
    pub fn aura_schema_add_column(
        s: *mut AuraSchema,
        name: *const c_char,
        phys_kind: u8,
        axis: u8,
        scale: u8,
        column_flags: u8,
        pred_op: u8,
        ref_a: u16,
        ref_b: u16,
        ctx_mode: u8,
        ctx_column: u16,
    ) -> c_int;
    pub fn aura_plan_auto(
        s: *mut AuraSchema,
        parent_rows: i64,
        child_rows: i64,
        group_counts: *const *const i64,
        cols: *const AuraColIn,
    ) -> c_int;

    pub fn aura_writer_open(
        out: *mut *mut AuraWriter,
        path: *const c_char,
        columns: *const AuraColumnSpec,
        ncolumns: u32,
        opt: *const AuraWriteOptions,
    ) -> c_int;
    pub fn aura_writer_write(w: *mut AuraWriter, columns: *const AuraArrayIn, rows: i64) -> c_int;
    pub fn aura_writer_write_named(
        w: *mut AuraWriter,
        columns: *const AuraColumnSpec,
        arrays: *const AuraArrayIn,
        ncolumns: u32,
        rows: i64,
    ) -> c_int;
    pub fn aura_writer_write_book_grouped(
        w: *mut AuraWriter,
        msg_cols: *const AuraColumnSpec,
        msg_arr: *const AuraArrayIn,
        n_msg: u32,
        n_msgs: i64,
        bids: *const i64,
        asks: *const i64,
        lvl_cols: *const AuraColumnSpec,
        lvl_arr: *const AuraArrayIn,
        n_lvl: u32,
        n_lvls: i64,
    ) -> c_int;
    pub fn aura_last_error() -> *const c_char;
    pub fn aura_set_threads(n: i32) -> i32;
    pub fn aura_set_text_memory(bytes: i64) -> i64;

    pub fn aura_writer_open_file(
        out: *mut *mut AuraWriter,
        path: *const c_char,
        schema: *const AuraSchema,
    ) -> c_int;
    pub fn aura_writer_open_buf(out: *mut *mut AuraWriter, schema: *const AuraSchema) -> c_int;
    pub fn aura_writer_set_meta(
        w: *mut AuraWriter,
        key: *const c_char,
        val: *const u8,
        len: u32,
    ) -> c_int;
    /// Replace the value of a metadata entry by one of the same length, any time before `aura_writer_finish`.
    pub fn aura_writer_update_meta(
        w: *mut AuraWriter,
        key: *const c_char,
        val: *const u8,
        len: u32,
    ) -> c_int;
    /// Intern `count` byte strings (string `i` is `bytes[offsets[i]..offsets[i+1]]`) into the dictionary of
    /// STR column `column_idx`; `out_ids[i]` receives each string's dense, first-seen-order id.
    pub fn aura_writer_intern(
        w: *mut AuraWriter,
        column_idx: u32,
        bytes: *const u8,
        offsets: *const i64,
        count: i64,
        out_ids: *mut i32,
    ) -> c_int;
    pub fn aura_writer_write_batch(
        w: *mut AuraWriter,
        parent_rows: i64,
        child_rows: i64,
        group_counts: *const *const i64,
        cols: *const AuraColIn,
    ) -> c_int;
    pub fn aura_writer_finish(w: *mut AuraWriter) -> c_int;
    pub fn aura_writer_buf_data(w: *const AuraWriter, out_len: *mut i64) -> *const u8;
    pub fn aura_writer_schema(w: *const AuraWriter) -> *const AuraSchema;
    pub fn aura_writer_close(w: *mut AuraWriter);

    pub fn aura_file_open_path(
        out: *mut *mut AuraFile,
        path: *const c_char,
        verify_crc: c_int,
    ) -> c_int;
    pub fn aura_file_open_mem(
        out: *mut *mut AuraFile,
        data: *const u8,
        len: i64,
        verify_crc: c_int,
    ) -> c_int;
    pub fn aura_file_close(f: *mut AuraFile);
    pub fn aura_file_spill(f: *mut AuraFile, beside: *const c_char) -> c_int;

    pub fn aura_file_schema(f: *const AuraFile) -> *const AuraSchema;
    pub fn aura_file_derived(f: *const AuraFile, k: u32) -> *const AuraDerived;
    pub fn aura_file_num_blocks(f: *const AuraFile) -> i64;
    pub fn aura_file_column_bytes(f: *const AuraFile, out: *mut i64) -> c_int;
    pub fn aura_file_parent_rows(f: *const AuraFile) -> i64;
    pub fn aura_file_child_rows(f: *const AuraFile) -> i64;
    pub fn aura_file_block_info(f: *const AuraFile, block_idx: i64) -> *const AuraBlockInfo;
    pub fn aura_file_deps_mask(f: *const AuraFile, want: *const AuraMask, out: *mut AuraMask);

    pub fn aura_file_str_count(f: *const AuraFile, column_idx: u32) -> u32;
    /// Whole dictionary of STR column `column_idx` (decoded once, thread-safe): `*out_offsets` points to
    /// `count + 1` offsets starting at 0, `*out_bytes` to the concatenated entries. Valid until close.
    pub fn aura_file_str_dict(
        f: *const AuraFile,
        column_idx: u32,
        out_count: *mut i64,
        out_offsets: *mut *const i64,
        out_bytes: *mut *const u8,
    ) -> c_int;

    #[allow(clippy::too_many_arguments)]
    pub fn aura_file_meta_count(f: *const AuraFile) -> u32;
    pub fn aura_file_meta_key(f: *const AuraFile, idx: u32) -> *const c_char;
    pub fn aura_file_meta_val(f: *const AuraFile, idx: u32, out_len: *mut u32) -> *const u8;

    pub fn aura_writer_add_attachment(
        w: *mut AuraWriter,
        name: *const c_char,
        codec: u8,
        data: *const u8,
        len: i64,
    ) -> c_int;
    pub fn aura_file_num_attachments(f: *const AuraFile) -> u32;
    pub fn aura_file_attachment_info(
        f: *const AuraFile,
        idx: u32,
        out: *mut AuraAttachmentInfo,
    ) -> c_int;
    pub fn aura_file_find_attachment(
        f: *const AuraFile,
        name: *const c_char,
        out: *mut AuraAttachmentInfo,
    ) -> c_int;
    pub fn aura_file_attachment_stored(
        f: *const AuraFile,
        name: *const c_char,
        verify_crc: c_int,
        out_data: *mut *const u8,
        out_len: *mut i64,
    ) -> c_int;
    pub fn aura_file_read_attachment(
        f: *const AuraFile,
        name: *const c_char,
        verify_crc: c_int,
        out_data: *mut *mut u8,
        out_len: *mut i64,
    ) -> c_int;

    pub fn aura_file_read_blocks(
        f: *const AuraFile,
        b0: i64,
        b1: i64,
        want_mask: *const AuraMask,
        out_cols: *mut AuraColOut,
        out_group_counts: *mut *mut i64,
        nthreads: i32,
        verify_crc: c_int,
    ) -> c_int;

    pub fn aura_file_read_replay(
        f: *const AuraFile,
        b0: i64,
        b1: i64,
        nthreads: i32,
        verify_crc: c_int,
        flags: u32,
        out: *mut *mut c_void,
    ) -> c_int;
    pub fn aura_replay_num_blocks(r: *const c_void) -> i64;
    pub fn aura_replay_block(r: *const c_void, i: i64) -> *const AuraReplayBlock;
    pub fn aura_replay_groups(r: *const c_void) -> i64;
    pub fn aura_replay_group_rows(r: *const c_void) -> *const i64;
    pub fn aura_replay_values(r: *const c_void) -> i32;
    pub fn aura_replay_value_column(r: *const c_void, j: i32) -> i32;
    pub fn aura_replay_column_state(r: *const c_void, column: u32) -> c_int;
    pub fn aura_replay_free(r: *mut c_void);
    pub fn aura_replay_book_open(r: *const c_void, out: *mut *mut c_void) -> c_int;
    pub fn aura_replay_book_close(b: *mut c_void);
    pub fn aura_replay_book_best(b: *const c_void, out: *mut AuraBest) -> c_int;
    pub fn aura_replay_book_messages(
        b: *mut c_void,
        n: i64,
        out: *const AuraTops,
        row_end: *mut i64,
    ) -> i64;
    pub fn aura_replay_book_changes(
        b: *mut c_void,
        n: i64,
        levels_only: c_int,
        out: *const AuraTops,
        row: *mut u32,
        group: *mut u32,
        changes: *mut i64,
    ) -> i64;
    pub fn aura_replay_book_at(
        b: *mut c_void,
        message_time: *const i64,
        times: *const i64,
        n: i64,
        out: *const AuraTops,
        block: *mut i64,
    ) -> i64;

    pub fn aura_f64_decimal_scale(x: *const f64, nulls: *const u8, n: i64) -> u8;
    pub fn aura_f32_decimal_scale(x: *const f32, nulls: *const u8, n: i64) -> u8;
    pub fn aura_f64_first_inexact(x: *const f64, nulls: *const u8, n: i64, scale: u8) -> i64;
    pub fn aura_f64_plan_scale(
        x: *const f64,
        nulls: *const u8,
        n: i64,
        out_exceptions: *mut i64,
    ) -> u8;

    pub fn aura_crc32(p: *const u8, n: i64, seed: u32) -> u32;
    pub fn aura_strerror(err: c_int) -> *const c_char;

    pub fn aura_read(
        f: *const AuraFile,
        opt: *const AuraReadOptions,
        out: *mut *mut AuraResult,
    ) -> c_int;
    pub fn aura_result_rows(r: *const AuraResult) -> i64;
    pub fn aura_result_ncolumns(r: *const AuraResult) -> u32;
    pub fn aura_result_column(r: *const AuraResult, i: u32) -> *const AuraArrayOut;
    pub fn aura_result_level_counts(r: *const AuraResult, g: u32) -> *const i64;
    pub fn aura_result_groups(r: *const AuraResult) -> *const u8;
    pub fn aura_result_free(r: *mut AuraResult);
    pub fn aura_scan_open(
        out: *mut *mut AuraScan,
        f: *const AuraFile,
        opt: *const AuraReadOptions,
    ) -> c_int;
    pub fn aura_scan_next(
        s: *mut AuraScan,
        out: *mut *const AuraResult,
        out_block: *mut i64,
    ) -> c_int;
    pub fn aura_scan_take(
        s: *mut AuraScan,
        out: *mut *mut AuraResult,
        out_block: *mut i64,
    ) -> c_int;
    pub fn aura_scan_close(s: *mut AuraScan);
    pub fn aura_file_info(f: *const AuraFile, out: *mut AuraFileInfo) -> c_int;
    pub fn aura_file_order(f: *const AuraFile, out: *mut u32) -> c_int;
    pub fn aura_code_name(what: c_int, code: c_int) -> *const c_char;
    pub fn aura_file_notes(f: *const AuraFile, text: *mut *const c_char, len: *mut u32) -> c_int;
    pub fn aura_file_note(
        f: *const AuraFile,
        key: *const c_char,
        value: *mut *const c_char,
        len: *mut u32,
    ) -> c_int;
    pub fn aura_notes_edit(path: *const c_char, description: *const c_char) -> c_int;
    pub fn aura_repair(
        out_path: *const c_char,
        in_path: *const c_char,
        report: *mut AuraRepairReport,
        out_buf: *mut *mut u8,
        out_len: *mut i64,
    ) -> c_int;
    pub fn aura_join(
        out_path: *const c_char,
        in_paths: *const *const c_char,
        n_in: u32,
        out_buf: *mut *mut u8,
        out_len: *mut i64,
    ) -> c_int;
    pub fn aura_file_plan(f: *const AuraFile, plan: *mut *mut u8, len: *mut i64) -> c_int;
    pub fn aura_writer_plan(w: *const AuraWriter, plan: *mut *mut u8, len: *mut i64) -> c_int;
    pub fn aura_plan_text(plan: *const u8, len: i64, text: *mut *mut c_char) -> c_int;
    pub fn aura_plan_parse(text: *const c_char, plan: *mut *mut u8, len: *mut i64) -> c_int;
    pub fn aura_writer_suggest(w: *const AuraWriter, text: *mut *mut c_char) -> c_int;
    pub fn aura_plan_work(out: *mut u64);
    pub fn aura_free(p: *mut std::ffi::c_void);
    pub fn aura_ohlcv(
        f: *const AuraFile,
        opt: *const AuraOhlcvOptions,
        out: *mut *mut AuraOhlcv,
    ) -> c_int;
    pub fn aura_ohlcv_free(r: *mut AuraOhlcv);
    pub fn aura_simd() -> *const c_char;
    pub fn aura_isa_list() -> *const c_char;
}
