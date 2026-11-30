#ifndef AURA_H
#define AURA_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AURA_VERSION          8
/* Most child rows (levels) one parent row (message) may have; a reader refuses blocks beyond it */
#define AURA_MAX_MSG_LEVELS   (1LL << 26)
/* Column numbers are two bytes in the file (0 .. 65,534; 0xFFFF means "no column"). AURA_MAX_COLUMNS is the
   most columns this build holds in memory (AuraSchema, AuraMask and the decoder's per-column arrays are sized by
   it); a file with more is refused with AURA_ERR_CORRUPT. */
#define AURA_MAX_COLUMNS      1024
#define AURA_NO_COLUMN        0xFFFFu
#define AURA_MASK_WORDS       (AURA_MAX_COLUMNS / 64)
#define AURA_TS_AUTO        (-1)
#define AURA_TS_NONE        (-2)
#define AURA_MAX_GROUPS       8
#define AURA_MAX_NAME        64
#define AURA_MAX_META        32
#define AURA_MAX_TZ          63  /* bytes of a time zone name */
#define AURA_DEFAULT_BLOCK 65536

/* Container header flags */
enum {
    AURA_F_CHILD_AXIS  = 0x01,
    AURA_F_HAS_META    = 0x02
};

/* Physical value kinds */
enum {
    AURA_KIND_INT64   = 0,  /* Exact int64 or fixed-point int64 scaled by 10^-scale */
    AURA_KIND_FLOAT64 = 1,  /* Scaled fixed-point int64 (scale 0..18) or raw IEEE bits (scale=255) */
    AURA_KIND_BOOL    = 2,  /* uint8 0/1 */
    AURA_KIND_BYTES16 = 3,  /* 16-byte UUID / fixed binary ID */
    AURA_KIND_STR     = 4   /* Dictionary-coded byte string (any bytes; UTF-8 by convention) */
};

/* Column flags */
enum {
    AURA_COL_UNSIGNED       = 0x01, /* Non-negative hint */
    AURA_COL_NULLABLE       = 0x02, /* Out-of-band NULL via sentinel */
    AURA_COL_OMIT_WHEN_ZERO = 0x04, /* Present only when cond_column != 0 */
    AURA_COL_SHIFT_M1       = 0x08, /* Store v - 1 >= 0 when present */
    AURA_COL_SNAP_CLEAR     = 0x10, /* Parent flag != 0 triggers snapshot eviction on HT */
    AURA_COL_EXCEPTIONS     = 0x20, /* Per-block exceptions for the rare value the column's lane cannot hold.
                                      FLOAT64 at a decimal scale: values off the grid (binary rounding
                                      noise, extra decimals, -0.0, +-inf, NaN), read only as doubles.
                                      INT64: 128-bit values beyond int64 (see AuraColIn.hi / AuraColOut.hi) */
    AURA_COL_F32            = 0x40  /* INT64 column holding float32 bit patterns (unsigned 32-bit values); predictors
                                      that read values as numbers (FLOAT_EXPR) treat them as float32 */
};

/* Causal predictor opcodes */
enum {
    AURA_OP_RAW         = 0,
    AURA_OP_STEP        = 1,
    AURA_OP_GRID        = 2,
    AURA_OP_SIGNED_STEP = 3,
    AURA_OP_FLIP        = 4,
    AURA_OP_DIFF        = 5,
    AURA_OP_DIFF_PREV   = 6,
    AURA_OP_CLAMP_HI    = 7,
    AURA_OP_CLAMP_LO    = 8,
    AURA_OP_PRODUCT     = 9,
    AURA_OP_LADDER      = 10,
    AURA_OP_STATE       = 11,
    AURA_OP_KEY_STEP    = 12,  /* x from the last value of the same key (ref_a) earlier in the block */
    AURA_OP_KEY_STATE   = 13,  /* STATE transitions per key (ref_a), kept per block */
    AURA_OP_DELTA_DIFF  = 14,  /* the step of x from the step of ref_a */
    AURA_OP_FLOAT_EXPR  = 15,  /* a float as an elementary expression of ref_a (and ref_b), coded in ULPs */
    AURA_OP_FOLLOW      = 16,  /* a column of two values: as changes, or from the sign of ref_a's change plus exceptions */
    AURA_OP_AUTO        = 255
};

/* Structural context modes */
enum {
    AURA_CTX_NONE        = 0,
    AURA_CTX_ZERO2       = 1,
    AURA_CTX_DT6         = 2,
    AURA_CTX_DT_FLIP4    = 3,
    AURA_CTX_SIGN3       = 4,
    AURA_CTX_DEPTH8      = 5,
    AURA_CTX_PRICE_PATH5 = 6,
    AURA_CTX_AUTO        = 255
};

/* Book type (AuraSchema.key_mode): what the LADDER and STATE columns describe (docs/SPEC.md section 7) */
enum {
    AURA_KEY_NONE        = 0, /* no book: a schema without LADDER and STATE columns */
    AURA_KEY_GROUP_PRICE = 1  /* L2 order book: per group (side) the quantity resting at each price level */
};

/* Encoder profiles */
enum {
    AURA_PROFILE_FAST    = 0,
    AURA_PROFILE_DEFAULT = 1,
    AURA_PROFILE_SMALL   = 2
};

/* Error codes */
enum {
    AURA_OK            =  0,
    AURA_ERR_ARGS      = -1,
    AURA_ERR_NOMEM     = -2,
    AURA_ERR_IO        = -3,
    AURA_ERR_CORRUPT   = -4,
    AURA_ERR_CRC       = -5,
    AURA_ERR_VERSION   = -6,
    AURA_ERR_SCHEMA    = -7,
    AURA_ERR_OVERFLOW  = -8,
    AURA_ERR_ISA       = -9, /* AURA_ISA names an instruction set this CPU or build does not have */
    AURA_ERR_TYPE      = -10, /* a batch whose buffers do not fit the column types given at aura_writer_open */
    AURA_ERR_NOT_FOUND = -11  /* a read names a column the file does not have */
};

/* Logical types: what the caller's column was. Stored in every column description (docs/SPEC.md 3.3), so a
   reader gives back the same type; the physical kind below is how the writer chose to store it. */
typedef enum {
    AURA_T_NULL = 0,     /* every row null; no buffers */
    AURA_T_BOOL,         /* values: Arrow bitmap, or 1 byte per row with AURA_IN_BOOL_BYTES */
    AURA_T_INT8, AURA_T_INT16, AURA_T_INT32, AURA_T_INT64,       /* native little-endian, own width */
    AURA_T_UINT8, AURA_T_UINT16, AURA_T_UINT32, AURA_T_UINT64,
    AURA_T_FLOAT16, AURA_T_FLOAT32, AURA_T_FLOAT64,              /* IEEE bits kept exactly, NaN payloads too */
    AURA_T_DECIMAL,      /* dec_width bytes per value, two's complement LE; dec_precision, dec_scale */
    AURA_T_TIMESTAMP,    /* int64 in `unit` since the Unix epoch; tz names the zone ("" = none) */
    AURA_T_DATE32,       /* int32 days */
    AURA_T_DATE64,       /* int64 ms */
    AURA_T_TIME32,       /* int32 in unit s or ms */
    AURA_T_TIME64,       /* int64 in unit us or ns */
    AURA_T_DURATION,     /* int64 in unit */
    AURA_T_STRING,       /* UTF-8 text: offsets + bytes, or dictionary indices + dictionary */
    AURA_T_BINARY,       /* bytes: same layouts */
    AURA_T_FIXED_BINARY, /* fixed_width bytes per value */
    AURA_T_UUID,         /* 16 bytes per value */
    AURA_T_COUNT
} AuraType;

enum { AURA_UNIT_S = 0, AURA_UNIT_MS = 1, AURA_UNIT_US = 2, AURA_UNIT_NS = 3 };

/* How the caller's Arrow array held the column. The type is exact without it; it only lets a reader give
   back the same Arrow container. */
enum {
    AURA_HOLD_PLAIN = 0,
    AURA_HOLD_LARGE = 1,  /* 64-bit offsets (large_string, large_binary) */
    AURA_HOLD_VIEW  = 2,  /* string_view / binary_view */
    AURA_HOLD_DICT  = 3   /* dictionary-encoded (any value type); dict_index and dict_ordered say how */
};

typedef struct {
    uint8_t  type;          /* AuraType */
    uint8_t  unit;          /* AURA_UNIT_* for TIMESTAMP, TIME32, TIME64, DURATION; else 0 */
    uint8_t  hold;          /* AURA_HOLD_* */
    uint8_t  dict_index;    /* HOLD_DICT: AuraType of the indices (INT8 .. UINT64) */
    uint8_t  dict_ordered;  /* HOLD_DICT: 0 or 1 */
    uint8_t  dec_width;     /* DECIMAL: 4, 8, 16 or 32 bytes */
    uint8_t  dec_precision; /* DECIMAL: 1 .. 76 */
    uint8_t  dec_scale;     /* DECIMAL: 0 .. 18 */
    uint32_t fixed_width;   /* FIXED_BINARY: 1 .. 2^24 */
    char     tz[AURA_MAX_TZ + 1]; /* TIMESTAMP zone, NUL-terminated */
} AuraLogical;

typedef struct {
    char    name[AURA_MAX_NAME];
    AuraLogical logical;   /* the caller's type (aura_schema_add_column sets the plain type of phys_kind) */
    uint32_t position;     /* the column's place in the caller's table (a permutation of 0 .. num_columns-1) */
    uint8_t phys_kind;
    uint8_t axis;          /* 0 = Parent, 1 = Child */
    uint8_t scale;         /* 0..18 decimal places, or 255 = raw IEEE-754 bits */
    uint8_t column_flags;
    uint8_t pred_op;       /* AURA_OP_* or AURA_OP_AUTO */
    uint8_t ctx_mode;      /* AURA_CTX_* or AURA_CTX_AUTO */
    uint16_t ref_a;        /* AURA_NO_COLUMN if none */
    uint16_t ref_b;        /* AURA_NO_COLUMN if none */
    uint16_t ctx_column;   /* AURA_NO_COLUMN if none */
    uint16_t cond_column;  /* AURA_NO_COLUMN if none (for AURA_COL_OMIT_WHEN_ZERO) */
    uint8_t unit_domain;   /* Optional domain tag for AUTO (0=generic, 1=time, 2=price, 3=qty, 4=seq, 5=count) */
    uint8_t pred_param;    /* FLOAT_EXPR: the expression (0..11) the writer codes with; files store it per block.
                              Not stored. */
    /* Text stored as numbers (docs/SPEC.md 1.6): AURA_TEXT_*; 0 = a dictionary (STR). Set by the typed writer
       only; the explicit-schema writer refuses a column with a text form. */
    uint8_t text_form;
    uint8_t text_arg;      /* AURA_TEXT_UUID: the spelling (AURA_UUID_*); AURA_TEXT_TEMPLATE: width 1 .. 64 */
    uint8_t text_ndig;     /* AURA_TEXT_TEMPLATE: number of digit positions, 1 .. 18 */
    uint8_t text_pos[18];  /* AURA_TEXT_TEMPLATE: the digit positions, strictly increasing, < width */
    uint8_t text_lit[64];  /* AURA_TEXT_TEMPLATE: the layout's bytes ('0' at every digit position) */
    uint8_t _pad[1];
} AuraColumn;

/* Text forms (AuraColumn.text_form): a STRING, BINARY or FIXED_BINARY column whose values are numbers spelled
   one way is stored as those numbers; a value that is not is an exception kept in the column's dictionary */
enum {
    AURA_TEXT_DICT     = 0, /* plain dictionary text */
    AURA_TEXT_INT      = 1, /* canonical base-10 int64 ("-17", "0"): INT64 */
    AURA_TEXT_TEMPLATE = 2, /* fixed-width text that differs only in digits ("09:30:00.123"): INT64 of the digits */
    AURA_TEXT_UUID     = 3  /* UUID text: BYTES16 */
};
/* UUID spellings (AuraColumn.text_arg) */
enum {
    AURA_UUID_LOWER     = 0, /* 36 characters with dashes, lower-case hex */
    AURA_UUID_UPPER     = 1,
    AURA_UUID_HEX_LOWER = 2, /* 32 hex digits */
    AURA_UUID_HEX_UPPER = 3
};

typedef struct {
    uint32_t num_columns;
    uint32_t block_target; /* Default 65536 */
    uint8_t  num_groups;   /* 0 for 1-axis, >= 1 for 2-axis */
    int32_t  ts_column;      /* Column index of the time column that time-range reads filter on, AURA_TS_AUTO
                              (writer picks an integer column named like a time) or AURA_TS_NONE. A file
                              that was read back reports -1 when it has none. */
    uint8_t  key_mode;     /* book type, AURA_KEY_* */
    uint8_t  profile;      /* AURA_PROFILE_* */
    char     group_names[AURA_MAX_GROUPS][AURA_MAX_NAME];
    int8_t   group_dirs[AURA_MAX_GROUPS]; /* -1 descending (bids), +1 ascending (asks), 0 unordered */
    AuraColumn columns[AURA_MAX_COLUMNS];
} AuraSchema;

typedef struct {
    uint64_t offset;
    uint64_t len;
    int64_t  parent_rows;
    int64_t  child_rows;
    int64_t  parent_row0;
    int64_t  child_row0;
    int64_t  min_ts;
    int64_t  max_ts;
    uint32_t crc32;
} AuraBlockInfo;

/* Input column slice for writing a batch/block:
   - INT64 / scaled FLOAT64: data points to int64_t[N] (or double[N] if input_is_f64 != 0)
   - BOOL: data points to uint8_t[N]
   - BYTES16: data points to uint8_t[16 * N]
   - STR: data points to int32_t[N] dictionary ids returned by aura_writer_intern (on a NULL row the id is ignored)
   - nulls: optional uint8_t[N] where 1 = NULL, 0 = valid (NULL pointer if non-null)
   - hi: INT64 column with AURA_COL_EXCEPTIONS and int64 data: optional int64_t[N] high words, so that row r is
     the 128-bit value hi[r]:data[r]; a row whose hi[r] is not the sign of data[r] becomes an exception.
     NULL: every value is data[r]. A column with a text form (the typed writer's): hi[r] = id + 1 marks row r
     as an exception whose text is entry id of the column's dictionary, 0 a row of the form. Ignored for other
     columns. */
typedef struct {
    const void    *data;
    const uint8_t *nulls;
    uint8_t        input_is_f64;
    const int64_t *hi;
} AuraColIn;

/* Flags for AuraColOut.out_is_f64 (aura_file_read_blocks):
   - 0: native values (int64_t[N] for INT64 and as ticks for scaled FLOAT64, uint8_t[N] for BOOL)
   - AURA_OUT_F64 (0x01; any of the low six bits): double[N] for INT64 / FLOAT64
   - AURA_OUT_BITMAP_VALS (0x40): BOOL column as an LSB-first 1-bit bitmap (ceil(N/8) bytes, Arrow layout)
   - AURA_OUT_BITMAP_NULLS (0x80): nulls as an LSB-first validity bitmap (1 = valid, 0 = null; the unused bits
     of the last byte are 1)
   Bitmaps need every block of the range but the last to hold a multiple of 8 rows on the column's axis
   (aura_file_blocks_aligned), else the read fails with AURA_ERR_ARGS; aura_file_read_flat refuses them. */
enum {
    AURA_OUT_F64          = 0x01,
    AURA_OUT_BITMAP_VALS  = 0x40,
    AURA_OUT_BITMAP_NULLS = 0x80
};

/* Output column slice for reading:
   - data points to caller buffer:
       * int64_t[N] for INT64 (unless (out_is_f64 & 0x3F) != 0, then double[N])
       * double[N] for FLOAT64 (unless (out_is_f64 & 0x3F) == 0 and raw ticks requested, then int64_t[N])
       * uint8_t[N] for BOOL (or ceil(N/8) bytes LSB-first bitmap when AURA_OUT_BITMAP_VALS is set)
       * uint8_t[16 * N] for BYTES16
       * int32_t[N] dict IDs for STR
   - nulls: optional uint8_t[N] (1 = NULL, 0 = valid), or ceil(N/8) bytes Arrow validity bitmap (1 = valid, 0 = NULL)
            when AURA_OUT_BITMAP_NULLS is set
   - hi: INT64 column with AURA_COL_EXCEPTIONS read as int64: optional int64_t[N] that receives the high word of
     every row (the sign of data[r] where the value fits 64 bits). Without it, reading a block that holds
     a value beyond int64 fails with AURA_ERR_OVERFLOW. Read as doubles, such values are converted.
     A column with a text form (INT64 or BYTES16): hi receives 0 for a row of the form and id + 1 for a row
     whose text is dictionary entry id (aura_file_text turns both into text); without hi a block holding such
     a row fails with AURA_ERR_ARGS. */
typedef struct {
    void    *data;
    uint8_t *nulls;
    uint8_t  out_is_f64;
    int64_t *hi;
} AuraColOut;

/* Set of columns: bit (i % 64) of w[i / 64] selects column i */
typedef struct {
    uint64_t w[AURA_MASK_WORDS];
} AuraMask;

typedef struct AuraWriter  AuraWriter;
typedef struct AuraFile    AuraFile;
typedef struct AuraScanner AuraScanner;

/* Reusable L2-resident block buffer for zero-allocation aura_scan_block() */
typedef struct AuraBlockBuf {
    int64_t  parent_rows;
    int64_t  child_rows;
    int64_t  cap_parent;
    int64_t  cap_child;
    int64_t *group_counts[AURA_MAX_GROUPS];
    void    *cols[AURA_MAX_COLUMNS];
    uint8_t *nulls[AURA_MAX_COLUMNS];
    uint8_t  col_is_f64[AURA_MAX_COLUMNS];
    int64_t *hi[AURA_MAX_COLUMNS];  /* high words of INT64 columns with AURA_COL_EXCEPTIONS read as int64, the
                                       exception words of text-form columns, else NULL */
} AuraBlockBuf;

/* Schema helpers */
void aura_schema_init(AuraSchema *s);
/* Adds a column with the plain logical type of its kind (INT64, or DECIMAL(8 bytes, 18) at a scale above 0; FLOAT64,
   BOOL, FIXED_BINARY(16), STRING) at
   position num_columns; set AuraColumn.logical (and .position) afterwards for another type. */
int  aura_schema_add_column(AuraSchema *s, const char *name, uint8_t phys_kind, uint8_t axis,
                          uint8_t scale, uint8_t column_flags, uint8_t pred_op,
                          uint16_t ref_a, uint16_t ref_b, uint8_t ctx_mode, uint16_t ctx_column);
/* Resolve every AUTO predictor and context of s by trying the candidates on a sample batch */
int  aura_plan_auto(AuraSchema *s, int64_t parent_rows, int64_t child_rows,
                    const int64_t *const *group_counts, const AuraColIn *cols);

/* Exact decimal-scale probes for float columns.
   A float column can be stored as fixed-point ticks at scale s only if every value survives
   ticks = llround(x * 10^s), x' = (double)ticks / 10^s bit for bit (so NaN, +-inf and -0.0 never qualify).
   - aura_f64_decimal_scale / aura_f32_decimal_scale: smallest such s in 0..18 over the non-null values,
     or 255 when no scale is exact (store the raw IEEE bits instead). The f32 variant checks
     (float)((double)ticks / 10^s) == x, i.e. exactness after narrowing back to float.
   - aura_f64_first_inexact / aura_f32_first_inexact: index of the first non-null value that is NOT
     exact at `scale`, or -1 when the whole column is. */
uint8_t aura_f64_decimal_scale(const double *x, const uint8_t *nulls, int64_t n);
uint8_t aura_f32_decimal_scale(const float *x, const uint8_t *nulls, int64_t n);
int64_t aura_f64_first_inexact(const double *x, const uint8_t *nulls, int64_t n, uint8_t scale);
int64_t aura_f32_first_inexact(const float *x, const uint8_t *nulls, int64_t n, uint8_t scale);
/* Smallest decimal scale s (0..18 for double, 0..7 for float) where every non-null value is finite,
   not -0.0, within the decimal precision window, and within `max_ulps` IEEE ULPs of ticks / 10^s
   (e.g. values computed as `ticks * 0.01`), or 255 when no decimal grid fits. */
uint8_t aura_f64_round_scale(const double *x, const uint8_t *nulls, int64_t n, uint32_t max_ulps);
uint8_t aura_f32_round_scale(const float *x, const uint8_t *nulls, int64_t n, uint32_t max_ulps);

/* Scale for a double column whose column may carry AURA_COL_EXCEPTIONS: the decimal scale (0..18), or 255
   for raw bits, with the smallest estimated size when the few values that miss the grid are stored as
   exceptions. Never larger than aura_f64_decimal_scale of the same data. Estimated on the first 65536
   rows. *out_exceptions (optional) receives how many of the n non-null values miss the returned scale;
   0 means the column is exact there and needs no exceptions. */
uint8_t aura_f64_plan_scale(const double *x, const uint8_t *nulls, int64_t n, int64_t *out_exceptions);
/* Number of non-null values that are not exact at `scale` (0..18), or -1 for bad arguments */
int64_t aura_f64_count_inexact(const double *x, const uint8_t *nulls, int64_t n, uint8_t scale);
/* ---- Typed writer: columns by name and logical type, Arrow-layout buffers -------------------------------
   A binding passes each column's name and logical type at aura_writer_open and Arrow-layout buffers to
   aura_writer_write; the core decides how every column is stored (kind, decimal scale, exceptions, nulls, the
   time column, the column order) from the first block_rows rows, so a one-shot write and a streamed write of
   the same rows give the same file. aura_writer_finish and aura_writer_close below end it. After a failed call
   aura_last_error() names the column, the row and what to do. */
enum {
    AURA_IN_BOOL_BYTES  = 0x01, /* BOOL values are one byte per row (0 / non-zero), as NumPy holds them */
    AURA_IN_NULL_BYTES  = 0x02, /* `validity` is one byte per row with 1 = null (a NumPy mask), not a bitmap */
    AURA_IN_OFFSETS64   = 0x04, /* STRING/BINARY offsets (or dict_offsets) are int64, else int32 */
    AURA_IN_DICT        = 0x08  /* STRING/BINARY given as int32 indices (values) into a dictionary
                                   (dict_offsets + dict_bytes, dict_len entries, no nulls) */
};

typedef struct {
    const void    *values;   /* fixed-width values (own width; BOOL: Arrow bits unless AURA_IN_BOOL_BYTES;
                                FIXED_BINARY / UUID: fixed_width / 16 bytes per row; DECIMAL: dec_width bytes);
                                STRING/BINARY: the bytes, or the int32 indices with AURA_IN_DICT */
    const void    *offsets;  /* STRING/BINARY without AURA_IN_DICT: offsets [offset .. offset + rows] */
    const uint8_t *validity; /* NULL: no nulls. Arrow bitmap (bit r & 7 of byte r >> 3, 1 = valid), or bytes */
    int64_t        offset;   /* Arrow array offset in rows (also the bit offset into bitmaps) */
    uint32_t       flags;    /* AURA_IN_* */
    const void    *dict_offsets; /* AURA_IN_DICT: dict_len + 1 offsets */
    const uint8_t *dict_bytes;
    int64_t        dict_len;
} AuraArrayIn;

typedef struct {
    const char *name;        /* UTF-8, 1 .. AURA_MAX_NAME - 1 bytes; unique */
    AuraLogical type;
} AuraColumnSpec;

/* A stated relationship; it wins over the core's guesses. Columns are named. */
enum {
    AURA_REL_TIME  = 1,  /* `column` is the time column time-range reads filter on */
    AURA_REL_SCALE = 2   /* `column` (FLOAT32 / FLOAT64) is stored at `code` decimals (0 .. 18), values off that
                            grid kept exactly as exceptions; 255 = raw IEEE bits */
};
typedef struct {
    uint8_t     kind;    /* AURA_REL_* */
    uint8_t     code;
    const char *column;
} AuraRelation;

typedef struct { const char *key; const uint8_t *value; uint32_t value_len; } AuraMeta;

enum {
    AURA_W_NO_TIME = 0x01  /* no time column (no guess) */
};

typedef struct {
    uint32_t            flags;        /* AURA_W_* */
    uint32_t            block_rows;   /* 0 = AURA_DEFAULT_BLOCK; else 16 .. 2^24 */
    uint8_t             profile;      /* AURA_PROFILE_* */
    const AuraMeta     *meta;         /* user metadata; keys must not start with "aura:" */
    uint32_t            nmeta;        /* <= AURA_MAX_META */
    const AuraRelation *relations;
    uint32_t            nrelations;
} AuraWriteOptions;

/* path NULL: the file is built in memory (aura_writer_buf_data after finish). opt NULL: defaults. */
int  aura_writer_open(AuraWriter **out, const char *path, const AuraColumnSpec *columns, uint32_t ncolumns,
                      const AuraWriteOptions *opt);
/* Append `rows` rows: one AuraArrayIn per column, in the order of the specs. A refused batch writes nothing. */
int  aura_writer_write(AuraWriter *w, const AuraArrayIn *columns, int64_t rows);
/* Text of the last failure on the calling thread ("" when the last call succeeded) */
const char *aura_last_error(void);

/* ---- Container writer on an explicit schema (order books; the typed writer above uses it underneath) ---- */
/* Writer API (file or in-memory buffer) */
int  aura_writer_open_file(AuraWriter **out, const char *path, const AuraSchema *schema);
int  aura_writer_open_buf(AuraWriter **out, const AuraSchema *schema);
int  aura_writer_set_meta(AuraWriter *w, const char *key, const uint8_t *val, uint32_t len);
/* Intern `count` byte strings into the dictionary of STR column `column_idx`. String i is bytes[offsets[i] .. offsets[i+1]).
   out_ids[i] receives its dictionary id: the existing id if an equal string was interned before, else the next free id
   (ids are dense, assigned in first-seen order). Any bytes are allowed, including NUL and the empty string.
   May be called any number of times, before or between batches, until aura_writer_finish. The dictionaries are
   written at finish. Errors: AURA_ERR_ARGS (not a STR column, offsets negative or decreasing, writer finished),
   AURA_ERR_OVERFLOW (more than INT32_MAX distinct strings), AURA_ERR_NOMEM. On an error, strings before the
   offending one may already be interned. */
int  aura_writer_intern(AuraWriter *w, uint32_t column_idx, const uint8_t *bytes, const int64_t *offsets,
                        int64_t count, int32_t *out_ids);
/* Append rows. Batches may be of any size: rows are gathered into blocks of block_target messages, so block
   boundaries (and the AUTO plan, made when the first block is complete or at finish) do not depend on how
   the input was sliced. The arrays are copied or coded before the call returns. Because rows may be coded
   during a later call, a value that cannot be stored (AURA_ERR_OVERFLOW) can be reported by a later
   write_batch or by finish; after such an error the writer only returns that error.
   AURA_ERR_ARGS: group counts negative or not adding up to child_rows, child rows in a 1-axis schema, a
   null on a column without AURA_COL_NULLABLE, or, in a book keyed by price (AURA_KEY_GROUP_PRICE), a LADDER
   price of INT64_MIN (the depth view's mark for a missing level) or a negative value in the first STATE
   column (the quantity; a level whose quantity is 0 is not resting), and, given as doubles, a price or
   quantity that is NaN or infinite. AURA_ERR_SCHEMA problems are reported when the writer is opened. */
/* Rejects (AURA_ERR_ARGS, nothing written) a batch whose STR column holds an id outside [0, dictionary size)
   on a row that is neither NULL nor omitted (AURA_COL_OMIT_WHEN_ZERO with a zero condition). */
int  aura_writer_write_batch(AuraWriter *w, int64_t parent_rows, int64_t child_rows,
                             const int64_t *const *group_counts, const AuraColIn *cols);
/* Writes the string dictionaries, the block directory and the trailer. AURA_ERR_OVERFLOW if a dictionary breaks
   the decoder's memory bound (docs/SPEC.md section 2.2; needs a > 64 MiB dictionary compressing > ~4000x). */
int  aura_writer_finish(AuraWriter *w);
/* For in-memory buffer writers: retrieve owned bytes (valid until aura_writer_close) */
const uint8_t *aura_writer_buf_data(const AuraWriter *w, int64_t *out_len);
const AuraSchema *aura_writer_schema(const AuraWriter *w);
/* What left the common path of book mode in the blocks written so far (all of them after aura_writer_finish) */
typedef struct {
    int64_t blocks;          /* blocks with a level table (docs/SPEC.md 7.4) */
    int64_t blocks_mode2;    /* ... whose level numbers are coded against the row before (mode 2) */
    int64_t blocks_mode3;    /* ... against the group's previous run (mode 3) */
    int64_t blocks_wide;     /* ... whose table needs 32-bit level numbers (more than 65,536 levels) */
    int64_t max_levels;      /* the largest level table of a block */
    int64_t messages;        /* messages of those blocks */
    int64_t messages_repeat; /* ... that list one level twice (a batch of the message's rows must be cut) */
    int64_t runs_unsorted;   /* mode 3 runs whose previous run is not in book order (the reader sorts a copy) */
} AuraBookCounts;
int  aura_writer_book_counts(const AuraWriter *w, AuraBookCounts *out);
void aura_writer_close(AuraWriter *w);

/* Reader API */
int  aura_file_open_path(AuraFile **out, const char *path, int verify_crc);
int  aura_file_open_mem(AuraFile **out, const uint8_t *data, int64_t len, int verify_crc);
void aura_file_close(AuraFile *f);

const AuraSchema    *aura_file_schema(const AuraFile *f);
int64_t              aura_file_num_blocks(const AuraFile *f);
int64_t              aura_file_parent_rows(const AuraFile *f);
int64_t              aura_file_child_rows(const AuraFile *f);
const AuraBlockInfo *aura_file_block_info(const AuraFile *f, int64_t block_idx);
/* out = want plus every column the wanted columns are predicted from (what the decoder must execute) */
void                 aura_file_deps_mask(const AuraFile *f, const AuraMask *want, AuraMask *out);

/* String dictionaries.
   aura_file_str_count: number of entries of STR column `column_idx` (or of the exception dictionary of a column with
   a text form; 0 for other columns); read from the dictionary
   section header at open, never decodes. */
uint32_t aura_file_str_count(const AuraFile *f, uint32_t column_idx);
/* Stored (compressed) size of every column, summed over all blocks, without decoding values.
   out -> int64_t[num_columns + 1]: out[i] = bytes of column i's lanes (plus its dictionary record for a STR
   column); out[num_columns] = block overhead that belongs to no single column (row and group counts, seeds,
   order-book seeds). Header, directory and trailer are not included. */
int aura_file_column_bytes(const AuraFile *f, int64_t *out);

/* Whole dictionary of STR column `column_idx`; pointers stay valid until aura_file_close.
   *out_offsets -> int64_t[count + 1] (out_offsets[0] == 0), *out_bytes -> concatenated entry bytes.
   Entry i is (*out_bytes)[(*out_offsets)[i] .. (*out_offsets)[i+1]) and is not NUL-terminated.
   The dictionary is decoded on first use (thread-safe; later calls are a lookup) and its record CRC32 is always
   checked, whatever verify_crc was at open. Errors: AURA_ERR_ARGS (not a STR column), AURA_ERR_CORRUPT,
   AURA_ERR_CRC, AURA_ERR_NOMEM; an error is sticky for that column. A column with a text form has the
   dictionary of its exceptions. */
int aura_file_str_dict(const AuraFile *f, uint32_t column_idx, int64_t *out_count,
                       const int64_t **out_offsets, const uint8_t **out_bytes);

/* Text of a text column (STRING, BINARY, FIXED_BINARY stored as STR, or stored with a text form) as Arrow
   offsets + bytes, from what aura_file_read_blocks or the scanner gave for rows [0, n) of the column:
   - values: int32 ids (STR), int64 (AURA_TEXT_INT, AURA_TEXT_TEMPLATE), or 16 bytes per row (AURA_TEXT_UUID);
   - exc: the column's AuraColOut.hi (text form: 0 on a row of the form, id + 1 on a row whose text is entry id
     of the column's dictionary); NULL when the rows hold no exception; ignored for STR;
   - nulls: optional uint8_t[n], 1 = null (the row is empty).
   With out == NULL returns the number of bytes; otherwise writes offsets to offs32 (int32_t[n + 1]) or offs64
   (int64_t[n + 1]), exactly one of them, and the bytes to out, and returns the bytes written. nthreads: threads
   of the decoder pool (0 = automatic, 1 = the calling thread). Negative: an error code (AURA_ERR_ARGS for bad
   arguments or a column that is not text; AURA_ERR_CORRUPT for an id outside the dictionary). */
int64_t aura_file_text(const AuraFile *f, uint32_t column_idx, const void *values, const int64_t *exc,
                       const uint8_t *nulls, int64_t n, int32_t *offs32, int64_t *offs64, uint8_t *out,
                       int32_t nthreads);
/* The stored value a text (bytes s[0 .. len)) has in text-form column column_idx, for row filters: 1 with
   *value (AURA_TEXT_INT, AURA_TEXT_TEMPLATE) or b16 (AURA_TEXT_UUID, 16 bytes) set and *exc = 0 when the text
   has the column's form (it formats back to exactly these bytes); 1 with *exc = id + 1 when it is entry id of
   the column's dictionary; 0 when no row can hold it. AURA_ERR_ARGS for a column without a text form. */
int aura_file_text_value(const AuraFile *f, uint32_t column_idx, const uint8_t *s, int64_t len, int64_t *value,
                         uint8_t *b16, int64_t *exc);

/* Metadata inspection */
uint32_t       aura_file_meta_count(const AuraFile *f);
const char    *aura_file_meta_key(const AuraFile *f, uint32_t idx);
const uint8_t *aura_file_meta_val(const AuraFile *f, uint32_t idx, uint32_t *out_len);

/* Query block range [b_start, b_end) overlapping [start_ts, end_ts] (inclusive).
   Pass has_start=0 / has_end=0 for unbounded ends. Also outputs total parent/child rows in those blocks.
   The bounds are stored values of the time column, compared in the column's order (AURA_ORDER_AUTO below):
   ticks or integers as int64, a raw FLOAT64 column as doubles (bounds are double bit patterns), an INT64
   column with AURA_COL_F32 as floats (bounds are float32 bit patterns). A block whose times are all null
   (directory min_ts > max_ts) never matches a bound. Blocks in between that hold no row of the range may
   be part of the span; the caller filters rows (a null time is in no range). */
int aura_file_select_blocks(const AuraFile *f, int has_start, int64_t start_ts,
                            int has_end, int64_t end_ts,
                            int64_t *out_b0, int64_t *out_b1,
                            int64_t *out_parent_rows, int64_t *out_child_rows);

/* How the stored int64 values of a time column compare, for aura_file_select_blocks_by. Float orders treat
   +0.0 and -0.0 as equal. */
enum {
    AURA_ORDER_AUTO   = 0, /* from the column, as aura_file_select_blocks does */
    AURA_ORDER_INT64  = 1, /* signed integers (ticks) */
    AURA_ORDER_UINT64 = 2, /* unsigned 64-bit integers stored as their bits */
    AURA_ORDER_F64    = 3, /* IEEE-754 double bit patterns */
    AURA_ORDER_F32    = 4, /* float32 bit patterns, 0 .. 2^32 - 1 */
    AURA_ORDER_F16    = 5  /* float16 bit patterns, 0 .. 2^16 - 1 */
};

/* aura_file_select_blocks with the order of the time column given by the caller (a binding that knows the
   column holds unsigned or float16 values the column does not describe). AURA_ERR_ARGS for an unknown order
   or a bound that is not a stored value of it. */
int aura_file_select_blocks_by(const AuraFile *f, int order, int has_start, int64_t start_ts,
                               int has_end, int64_t end_ts,
                               int64_t *out_b0, int64_t *out_b1,
                               int64_t *out_parent_rows, int64_t *out_child_rows);

/* Smallest and largest non-null, non-NaN time of block block_idx in `order` (AURA_ORDER_*), as stored values
   (+0.0 for a zero): from the block directory, or from the decoded time column where the directory cannot
   tell (times on both sides of the order's sign). Returns 1, 0 when the block holds no such time, or an
   error (AURA_ERR_ARGS: no time column, a bad order or block). */
int aura_file_block_time_range(const AuraFile *f, int order, int64_t block_idx,
                               int64_t *out_min, int64_t *out_max);

/* Bit 0 (parent axis) / bit 1 (child axis) set when every block of [b0, b1) but the last has a row count
   divisible by 8 on that axis: then bitmap output (AURA_OUT_BITMAP_*) is allowed, also on many threads. */
int aura_file_blocks_aligned(const AuraFile *f, int64_t b0, int64_t b1);

/* Parallel block-range decode into caller buffers (columns with bit=0 in want_mask may be NULL) */
int aura_file_read_blocks(const AuraFile *f, int64_t b0, int64_t b1,
                          const AuraMask *want_mask, AuraColOut *out_cols,
                          int64_t **out_group_counts, int32_t nthreads, int verify_crc);

/* aura_file_read_blocks for a file with groups (an order book) read as one flat table of child rows:
   besides what aura_file_read_blocks writes into out_cols and out_group_counts (every group required),
   - every parent column i of want_mask with flat_cols[i].data (.nulls, .hi) set gets the values of
     out_cols[i].data (.nulls, .hi) repeated on each child row of their parent row: child-row-length
     buffers of the element type of out_cols[i] (flat_cols[i].out_is_f64 must equal out_cols[i]'s, and
     out_cols[i] must have the buffer that is repeated). flat_cols may be NULL; a column whose flat_cols
     entry has no buffer is not repeated.
   - out_group (optional, uint8_t[child rows]) receives the group of each child row: the child rows of a
     parent row are its group 0 rows, then its group 1 rows, and so on.
   The repeating runs in the decoder threads, block by block. AURA_ERR_ARGS for a file without groups. */
int aura_file_read_flat(const AuraFile *f, int64_t b0, int64_t b1, const AuraMask *want_mask,
                        AuraColOut *out_cols, const AuraColOut *flat_cols, uint8_t *out_group,
                        int64_t **out_group_counts, int32_t nthreads, int verify_crc);

/* Materialized L2 Order Book Top-K View (depth >= 1, e.g. 1=BBO, 10=Top-10):
   Outputs dense arrays of length (M_rows * depth) per parent event in [b0, b1):
   - out_ts: int64_t[M_rows] (optional, NULL to skip)
   - out_bid_px, out_bid_qty, out_ask_px, out_ask_qty:
       double[M_rows * depth] if as_float != 0 (empty levels = NAN px, 0.0 qty),
       or int64_t[M_rows * depth] if as_float == 0 (empty levels = INT64_MIN px, 0 qty). */
int aura_file_read_depth(const AuraFile *f, int64_t b0, int64_t b1, int32_t depth,
                         int as_float, int64_t *out_ts,
                         void *out_bid_px, void *out_bid_qty,
                         void *out_ask_px, void *out_ask_qty,
                         int32_t nthreads, int verify_crc);
/* aura_file_read_depth that also outputs out_ts_nulls: uint8_t[M_rows] (optional, NULL to skip) with the
   null mask of the time column (1 = null; all 0 when the time column is not nullable or there is none). On
   a null row out_ts holds the column's stored fill value, not a time. */
int aura_file_read_depth_ex(const AuraFile *f, int64_t b0, int64_t b1, int32_t depth,
                            int as_float, int64_t *out_ts, uint8_t *out_ts_nulls,
                            void *out_bid_px, void *out_bid_qty,
                            void *out_ask_px, void *out_ask_qty,
                            int32_t nthreads, int verify_crc);

/* Wide view of the level columns of a book with two groups (bids, asks), one column per level, for the
   messages of blocks [b0, b1) (row 0 = first message of b0): column k of a column is bid level k for
   k < cols[0], and ask level k - cols[0] after that; out[i][column] -> int64_t[rows] ticks, or double[rows]
   when out_is_f64[i] (always for raw IEEE bits, scale 255), for every column i in want_mask (level columns of
   kind INT64 or FLOAT64, not nullable, without exceptions; else AURA_ERR_ARGS). A level a message lacks is 0 (NaN as a
   double), with out_absent[i][column][row] = 1 (0 where it exists) when out_absent and out_absent[i] are
   given. A NULL column pointer (or absent pointer) skips that column. A message with more bid or ask
   levels than cols[] is AURA_ERR_CORRUPT. */
int aura_file_read_wide(const AuraFile *f, int64_t b0, int64_t b1, const AuraMask *want_mask,
                        const int32_t *cols, const uint8_t *out_is_f64, void **const *out,
                        uint8_t **const *out_absent, int32_t nthreads, int verify_crc);

/* Replay arrays (docs/replay.md): the in-memory form of an order book for replay. A book's blocks decoded into, per
   update row, an index (the price level number of the block, bids mirrored so that on both sides the best is the
   lowest resting index) and the level's size after the row, plus per block the price of every index and the book
   at the block's start in the same numbering. Nothing about the file is in it: it exists only in memory.
   The widths are chosen per block from the block's own values: 16-bit indexes when the block has at most 65,536
   levels (else 32), 32-bit sizes when every size and starting size of the block lies in 0 .. 2^32 - 1 (else 64,
   int64_t). A size above 0 rests. A snapshot message clears the levels it does not list: those clears are listed
   per block (group within the block, index), to be applied after the group's rows. */
typedef struct {
    int64_t         row0, rows;      /* the block's update rows: rows [row0, row0 + rows) of the read */
    int64_t         group0, groups;  /* its groups (messages): groups [group0, group0 + groups) of the read */
    int32_t         index_width;     /* 16 or 32: index is uint16_t[rows] or uint32_t[rows] */
    int32_t         size_width;      /* 32 or 64: size and start are uint32_t or int64_t */
    int64_t         bid_levels;      /* index < bid_levels: a bid; bid_levels <= index < levels: an ask */
    int64_t         levels;
    const void     *index;
    const void     *size;
    const int64_t  *price;           /* levels: the price (stored ticks) of every index */
    const void     *start;           /* levels: the size of every index at the block's start (0: not resting) */
    int64_t         clears;          /* entries of the two lists below, in group order */
    const uint32_t *clear_group;     /* the group (0-based within the block) after whose rows ... */
    const uint32_t *clear_index;     /* ... this index is cleared (its size becomes 0) */
} AuraReplayBlock;
typedef struct AuraReplay AuraReplay;
/* Blocks [b0, b1) of a two-sided book (AURA_KEY_GROUP_PRICE) as replay arrays, decoded by nthreads threads (0:
   automatic). With AURA_REPLAY_GROUP_COLUMNS in flags the message columns (parent axis) are decoded too, as
   aura_file_read_blocks writes them with out_is_f64 = 0 (else aura_replay_group_column gives NULL). Every buffer
   belongs to the result, 64-byte aligned, valid until aura_replay_free. */
#define AURA_REPLAY_GROUP_COLUMNS 0x1u
int aura_file_read_replay(const AuraFile *f, int64_t b0, int64_t b1, int32_t nthreads, int verify_crc,
                          uint32_t flags, AuraReplay **out);
int64_t                aura_replay_num_blocks(const AuraReplay *r);
const AuraReplayBlock *aura_replay_block(const AuraReplay *r, int64_t i);
int64_t                aura_replay_groups(const AuraReplay *r);
const int64_t         *aura_replay_group_rows(const AuraReplay *r); /* rows of every group of the read */
/* A message column of the read (NULL for a column of the level axis); *nulls gets its null bytes or NULL */
const void            *aura_replay_group_column(const AuraReplay *r, uint32_t column, const uint8_t **nulls);
void                   aura_replay_free(AuraReplay *r);

/* Stepping through replay arrays with the core's apply: a book positioned before the first row of block 0. */
typedef struct AuraReplayBook AuraReplayBook;
typedef struct {
    int64_t block, row, group;      /* the position: the next row and group to apply (within the block) */
    int64_t bid_index, ask_index;   /* bid_levels / levels when the side is empty */
    int64_t bid_price, bid_size;    /* INT64_MIN and 0 when the side is empty */
    int64_t ask_price, ask_size;
} AuraBest;
int  aura_replay_book_open(const AuraReplay *r, AuraReplayBook **out);
/* Apply up to n rows of the current block (a step stops at the block's end; the next step loads the next
   block's starting book). With bid_index (then all four), the best bid and ask after every applied row: indexes as
   uint32_t, sizes in the block's size width. A group's clears are applied after its last row (and an empty
   group's when the position passes it). Returns the rows applied, 0 at the end of the read, or an error. */
int64_t aura_replay_book_rows(AuraReplayBook *b, int64_t n, uint32_t *bid_index, uint32_t *ask_index,
                              void *bid_size, void *ask_size);
/* Apply the next n groups of the current block (to its end at most); returns the groups applied */
int64_t aura_replay_book_groups(AuraReplayBook *b, int64_t n);
int  aura_replay_book_best(const AuraReplayBook *b, AuraBest *out);
/* The top depth levels of each side (prices and sizes; INT64_MIN and 0 past the side's last level) */
int  aura_replay_book_top(const AuraReplayBook *b, int32_t depth, int64_t *bid_price, int64_t *bid_size,
                          int64_t *ask_price, int64_t *ask_size);
void aura_replay_book_close(AuraReplayBook *b);

/* One row at a time in the caller's own loop (docs/replay.md, "One row at a time"): the state of a block's book as
   a small struct the caller keeps as a local variable, and an inline step that applies one row of the block's
   arrays and keeps the best of both sides. Per row: one store, the row's side from its index, the sizes at the
   bests by two selects, and one rare branch for a row that beats or empties its side's best. The struct is a value:
   the calls between blocks and groups take it and return it, so its fields stay in registers across the caller's
   loop. An empty side has index `levels` on both sides, and book[levels] is always 0, so book[bid] and book[ask]
   are the sizes at the bests in every case.
   The step does no checks: the arrays of aura_file_read_replay hold only indexes below the block's levels (the
   reader refuses a file before handing out any other), and the book must have room for levels + 1 sizes.
   AuraStep is for blocks with size_width 32, AuraStep64 for size_width 64. */
typedef struct {
    uint32_t *book;               /* levels + 1 sizes by index; book[levels] stays 0 */
    int64_t   bid, ask;           /* the best indexes: bid < bid_levels <= ask < levels, or levels for an empty side */
    int64_t   bid_size, ask_size; /* the sizes at them (0 for an empty side); kept by aura_step, not aura_step_levels */
    int64_t   bid_levels, levels; /* index < bid_levels: a bid; bid_levels <= index < levels: an ask */
} AuraStep;
typedef struct {
    int64_t *book;
    int64_t  bid, ask;
    int64_t  bid_size, ask_size;
    int64_t  bid_levels, levels;
} AuraStep64;
#if defined(__GNUC__) || defined(__clang__)
#define AURA_STEP_RARE_(x) __builtin_expect(!!(x), 0)
#define AURA_STEP_COLD_ static __attribute__((noinline, cold, unused)) /* the rare walk out of the loop */
#define AURA_STEP_FN_ static inline __attribute__((unused)) /* unused is no warning in a single-file build */
#else
#define AURA_STEP_RARE_(x) (x)
#define AURA_STEP_COLD_ static inline
#define AURA_STEP_FN_ static inline
#endif
/* The next resting level above k on its side (end: the side's end), or none. Eight levels per step across a run of
   empty ones (a book whose table holds prices far from the touch has long runs) */
AURA_STEP_COLD_ int64_t aura_step_walk_(const uint32_t *book, int64_t k, int64_t end, int64_t none) {
    k++;
    while (k + 8 <= end && !(book[k] | book[k + 1] | book[k + 2] | book[k + 3] | book[k + 4] | book[k + 5] |
                             book[k + 6] | book[k + 7]))
        k += 8;
    while (k < end && book[k] == 0) k++;
    return k < end ? k : none;
}
AURA_STEP_COLD_ int64_t aura_step64_walk_(const int64_t *book, int64_t k, int64_t end, int64_t none) {
    k++;
    while (k + 4 <= end && book[k] <= 0 && book[k + 1] <= 0 && book[k + 2] <= 0 && book[k + 3] <= 0) k += 4;
    while (k < end && book[k] <= 0) k++;
    return k < end ? k : none;
}
/* The state at the start of block o: book (room for o->levels + 1 sizes) loaded with o->start, the bests found.
   A NULL argument or a block of the other size width gives a state with book NULL. Inline like the step, so the
   state never leaves the caller's registers (a call that returned it through memory would keep it there). */
AURA_STEP_FN_ AuraStep aura_step_start(const AuraReplayBlock *o, uint32_t *book) {
    AuraStep s = {0, 0, 0, 0, 0, 0, 0};
    if (!o || !book || o->size_width != 32) return s;
    const uint32_t *st = (const uint32_t *)o->start;
    const int64_t nb = o->bid_levels, nt = o->levels;
    for (int64_t k = 0; k < nt; k++) book[k] = st[k];
    book[nt] = 0;
    s.book = book;
    s.bid_levels = nb;
    s.levels = nt;
    s.bid = nb > 0 && book[0] ? 0 : aura_step_walk_(book, 0, nb, nt);
    s.ask = nb < nt && book[nb] ? nb : aura_step_walk_(book, nb, nt, nt);
    s.bid_size = (int64_t)book[s.bid];
    s.ask_size = (int64_t)book[s.ask];
    return s;
}
AURA_STEP_FN_ AuraStep64 aura_step64_start(const AuraReplayBlock *o, int64_t *book) {
    AuraStep64 s = {0, 0, 0, 0, 0, 0, 0};
    if (!o || !book || o->size_width != 64) return s;
    const int64_t *st = (const int64_t *)o->start;
    const int64_t nb = o->bid_levels, nt = o->levels;
    for (int64_t k = 0; k < nt; k++) book[k] = st[k];
    book[nt] = 0;
    s.book = book;
    s.bid_levels = nb;
    s.levels = nt;
    s.bid = nb > 0 && book[0] > 0 ? 0 : aura_step64_walk_(book, 0, nb, nt);
    s.ask = nb < nt && book[nb] > 0 ? nb : aura_step64_walk_(book, nb, nt, nt);
    s.bid_size = book[s.bid];
    s.ask_size = book[s.ask];
    return s;
}
/* After the rows of a group with clears: the n indexes of its clears (o->clear_index[k] for the group's entries) set
   to 0. Clears only empty levels, so a best stays, or (emptied) walks upward from where it was. */
AURA_STEP_FN_ AuraStep aura_step_clear(AuraStep s, const uint32_t *index, int64_t n) {
    for (int64_t k = 0; k < n; k++) s.book[index[k]] = 0;
    if (s.bid < s.levels && !s.book[s.bid]) s.bid = aura_step_walk_(s.book, s.bid, s.bid_levels, s.levels);
    if (s.ask < s.levels && !s.book[s.ask]) s.ask = aura_step_walk_(s.book, s.ask, s.levels, s.levels);
    s.bid_size = (int64_t)s.book[s.bid];
    s.ask_size = (int64_t)s.book[s.ask];
    return s;
}
AURA_STEP_FN_ AuraStep64 aura_step64_clear(AuraStep64 s, const uint32_t *index, int64_t n) {
    for (int64_t k = 0; k < n; k++) s.book[index[k]] = 0;
    if (s.bid < s.levels && s.book[s.bid] <= 0) s.bid = aura_step64_walk_(s.book, s.bid, s.bid_levels, s.levels);
    if (s.ask < s.levels && s.book[s.ask] <= 0) s.ask = aura_step64_walk_(s.book, s.ask, s.levels, s.levels);
    s.bid_size = s.book[s.bid];
    s.ask_size = s.book[s.ask];
    return s;
}
/* Apply one row (index, size of a size_width 32 block) and keep both bests and their sizes */
AURA_STEP_FN_ void aura_step(AuraStep *s, uint32_t index, uint32_t size) {
    const int64_t n = (int64_t)index;
    const int ask = n >= s->bid_levels;
    const int64_t cur = ask ? s->ask : s->bid;
    s->book[n] = size;
    s->bid_size = n == s->bid ? (int64_t)size : s->bid_size;
    s->ask_size = n == s->ask ? (int64_t)size : s->ask_size;
    /* a row that rests below its side's best, or that empties it. The one compare also takes a row that empties a
       level below the best (one that was not resting): its walk finds the same best. Sending those back with a
       second test costs one more instruction on every row (measured), more than the walks it saves. */
    if (AURA_STEP_RARE_(n < cur + (size == 0))) {
        const int64_t b = size ? n : aura_step_walk_(s->book, n, ask ? s->levels : s->bid_levels, s->levels);
        const int64_t q = (int64_t)s->book[b];
        if (ask) { s->ask = b; s->ask_size = q; }
        else { s->bid = b; s->bid_size = q; }
    }
}
/* The same without the sizes: bid_size and ask_size are not kept; the sizes at the bests are book[bid], book[ask] */
AURA_STEP_FN_ void aura_step_levels(AuraStep *s, uint32_t index, uint32_t size) {
    const int64_t n = (int64_t)index;
    const int ask = n >= s->bid_levels;
    const int64_t cur = ask ? s->ask : s->bid;
    s->book[n] = size;
    if (AURA_STEP_RARE_(n < cur + (size == 0))) {
        const int64_t b = size ? n : aura_step_walk_(s->book, n, ask ? s->levels : s->bid_levels, s->levels);
        if (ask) s->ask = b;
        else s->bid = b;
    }
}
/* aura_step for a size_width 64 block (a size above 0 rests) */
AURA_STEP_FN_ void aura_step64(AuraStep64 *s, uint32_t index, int64_t size) {
    const int64_t n = (int64_t)index;
    const int ask = n >= s->bid_levels;
    const int64_t cur = ask ? s->ask : s->bid;
    s->book[n] = size;
    s->bid_size = n == s->bid ? size : s->bid_size;
    s->ask_size = n == s->ask ? size : s->ask_size;
    if (AURA_STEP_RARE_(n < cur + (size <= 0))) {
        const int64_t b = size > 0 ? n : aura_step64_walk_(s->book, n, ask ? s->levels : s->bid_levels, s->levels);
        const int64_t q = s->book[b];
        if (ask) { s->ask = b; s->ask_size = q; }
        else { s->bid = b; s->bid_size = q; }
    }
}
AURA_STEP_FN_ void aura_step64_levels(AuraStep64 *s, uint32_t index, int64_t size) {
    const int64_t n = (int64_t)index;
    const int ask = n >= s->bid_levels;
    const int64_t cur = ask ? s->ask : s->bid;
    s->book[n] = size;
    if (AURA_STEP_RARE_(n < cur + (size <= 0))) {
        const int64_t b = size > 0 ? n : aura_step64_walk_(s->book, n, ask ? s->levels : s->bid_levels, s->levels);
        if (ask) s->ask = b;
        else s->bid = b;
    }
}

/* Zero-allocation L2-resident block scan & multi-core prefetching ring scanner */
AuraBlockBuf *aura_block_buf_create(const AuraSchema *s, const AuraMask *float_mask);
void          aura_block_buf_destroy(AuraBlockBuf *b);
int           aura_file_scan_block(const AuraFile *f, int64_t block_idx, const AuraMask *want_mask,
                                   AuraBlockBuf *buf, int verify_crc);

/* Prefetching scan of blocks [b0, b1): nthreads worker threads (0: one per CPU, 1: decode on the caller's
   thread at each next) decode the blocks ahead into a ring of nthreads + 2 block buffers (float_mask as for
   aura_block_buf_create). aura_scanner_next returns 1 with the next block in order (valid until the next call
   or close), 0 after the last one, or an error code; after an error every later call returns it. */
int  aura_scanner_open(AuraScanner **out, const AuraFile *f, int64_t b0, int64_t b1,
                       const AuraMask *want_mask, const AuraMask *float_mask,
                       int32_t nthreads, int verify_crc);
int  aura_scanner_next(AuraScanner *sc, const AuraBlockBuf **out_buf, int64_t *out_block_idx);
void aura_scanner_close(AuraScanner *sc);

/* ---- Reading into typed results ---------------------------------------------------------------------------
   aura_read decodes what a binding asks for and hands it back as one array per column in the column's own type and
   width (Arrow layouts by default), in buffers the result owns: a binding wraps them without a copy and keeps the
   result alive as their owner. aura_scan_* gives the same, one block at a time. After a failed call
   aura_last_error() says why. */

/* A value given by the caller: a time bound (start, end). The core converts it to the time column's own domain. */
enum {
    AURA_V_NONE  = 0, /* no bound */
    AURA_V_INT   = 1, /* i: a number in the time column's own unit (a float column: its value) */
    AURA_V_UINT  = 2, /* u: the same, unsigned */
    AURA_V_FLOAT = 3, /* f: the same as a double (finite) */
    AURA_V_TEXT  = 4, /* text/len: ISO 8601 ("2026-01-07T14:30:00Z", "2026-01-07T14:30:00.25+01:00"; no zone = UTC;
                         "2026-01-07" alone is that day: midnight as a start, the whole day as an end) */
    AURA_V_TIME  = 5, /* i seconds and nanos since the Unix epoch (a datetime of the binding) */
    AURA_V_DATE  = 6  /* i days since the Unix epoch: midnight as a start, the whole day as an end */
};
typedef struct {
    uint8_t     kind;  /* AURA_V_* */
    uint32_t    nanos; /* AURA_V_TIME: 0 .. 999,999,999 */
    int64_t     i;
    uint64_t    u;
    double      f;
    const char *text;
    int64_t     len;
} AuraValue;

/* What a read returns. A file written as an order book has message rows and level rows. */
enum {
    AURA_VIEW_TABLE  = 0, /* one row per row: a book's level rows, with its message columns repeated on them
                             (aura_result_groups: the group of every row) */
    AURA_VIEW_LEVELS = 1, /* a book's message columns (one row per message) and level columns (one row per level),
                             with the levels of every message per group (aura_result_level_counts) */
    AURA_VIEW_DEPTH  = 2  /* a book's top `depth` levels after every message: the time column, then bid_px, bid_qty,
                             ask_px, ask_qty with `depth` values per message (list_size), best first; a level that
                             is not there has price NaN (INT64_MIN with AURA_OUT_TICKS) and quantity 0 */
};

/* Output layouts (AuraReadOptions.out_flags); without them every column is in the Arrow layout of its type */
enum {
    AURA_OUT_BOOL_BYTES     = 0x100,  /* BOOL as one byte per row (0 / 1) instead of an LSB-first bitmap */
    AURA_OUT_NULL_BYTES     = 0x200,  /* validity as one byte per row, 1 = null, instead of a bitmap (1 = valid) */
    AURA_OUT_TICKS          = 0x400,  /* a double stored at a decimal scale (and without exceptions) as its int64
                                         ticks (values_type INT64, the scale in the column description); a DECIMAL
                                         stays its unscaled integer; the depth view's prices and quantities as ticks */
    AURA_OUT_DEC_F64        = 0x800,  /* DECIMAL as the double nearest ticks / 10^scale (values_type FLOAT64) */
    AURA_OUT_TEXT_DICT      = 0x1000, /* dictionary text (STRING, BINARY, FIXED_BINARY) as int32 ids + the file's
                                         dictionary (a column with a text form: offsets + bytes all the same) */
    AURA_OUT_TEXT_DICT_HELD = 0x2000, /* the same, only for the columns the caller held as a dictionary */
    AURA_OUT_WIDE           = 0x4000  /* for bindings with wide value types only: every integer, date, time and
                                         duration as int64 (uint64 as its bits), float16 and float32 as the equal
                                         double, a DECIMAL of up to 8 bytes as int64 */
};

typedef struct {
    const char *const *columns;   /* names in the order wanted; NULL = every column in the caller's order */
    uint32_t           ncolumns;
    const AuraValue   *start;     /* inclusive window on the time column; NULL (or AURA_V_NONE) = open */
    const AuraValue   *end;
    const uint8_t     *keep;      /* optional: the rows of this read (the same options without keep) to keep, one
                                     byte each (non-zero = keep): a selection the caller made from an earlier read.
                                     Blocks without a kept row are not decoded. */
    int64_t            nkeep;
    uint8_t            view;      /* AURA_VIEW_* */
    uint32_t           depth;     /* AURA_VIEW_DEPTH: 1 .. 64 */
    uint32_t           out_flags; /* AURA_OUT_* above */
    int32_t            nthreads;  /* decoder threads; 0 = automatic */
    uint8_t            verify_crc;
} AuraReadOptions;

/* One output column. Buffers belong to the AuraResult and stay valid until aura_result_free. */
typedef struct {
    const char    *name;
    uint32_t       column;        /* the stored column (aura_file_schema); AURA_NO_COLUMN for the depth view's lists */
    AuraLogical    type;          /* the column's type as written */
    uint8_t        values_type;   /* AuraType of `values`: type.type, or INT64 (ticks), FLOAT64 (DECIMAL as doubles),
                                     INT32 (dictionary ids); DECIMAL for an INT64 or DECIMAL(<= 8 bytes) column of
                                     an explicit-schema file whose values go beyond 64 bits: 16 bytes per row (low
                                     word, high word) */
    uint8_t        offsets_width; /* text: 4 when the bytes fit 2^31 - 1 and the column was not held with large
                                     offsets, else 8 */
    uint8_t        dict_offsets_width;
    uint32_t       list_size;     /* AURA_VIEW_DEPTH lists: values per row; else 0 */
    uint32_t       value_bytes;   /* bytes per value of a fixed-width output (a DECIMAL: its width, or 16 for an
                                     int64 lane beyond 64 bits); 0 for text, bitmaps and the NULL type */
    int64_t        length;
    int64_t        null_count;
    const void    *values;        /* fixed-width values in the type's own width (FIXED_BINARY: fixed_width bytes,
                                     DECIMAL: dec_width bytes, two's complement); BOOL: a bitmap or bytes; text: the
                                     bytes; NULL type: NULL */
    const void    *offsets;       /* text: length + 1 offsets */
    const uint8_t *validity;      /* NULL when null_count == 0; a bitmap, or bytes with AURA_OUT_NULL_BYTES */
    const void    *dict_offsets;  /* AURA_OUT_TEXT_DICT: the dictionary, dict_len + 1 offsets and the bytes */
    const uint8_t *dict_bytes;
    int64_t        dict_len;
} AuraArrayOut;

typedef struct AuraResult AuraResult;
/* opt NULL: every column, no window, the table view, 0 = automatic threads, no CRC check. Errors: AURA_ERR_NOT_FOUND
   (a column name), AURA_ERR_ARGS (options, an unparsable bound), AURA_ERR_SCHEMA (a window on a file without a time
   column, a book view of a plain table), AURA_ERR_CORRUPT, AURA_ERR_CRC, AURA_ERR_NOMEM. */
int  aura_read(const AuraFile *f, const AuraReadOptions *opt, AuraResult **out);
int64_t             aura_result_rows(const AuraResult *r);       /* rows of the view (messages for LEVELS, DEPTH) */
uint32_t            aura_result_ncolumns(const AuraResult *r);
const AuraArrayOut *aura_result_column(const AuraResult *r, uint32_t i);
const int64_t      *aura_result_level_counts(const AuraResult *r, uint32_t g); /* per message, group g; NULL: none */
const uint8_t      *aura_result_groups(const AuraResult *r);     /* TABLE view of a book: the group of every row */
void                aura_result_blocks(const AuraResult *r, int64_t *b0, int64_t *b1); /* the blocks it read */
void                aura_result_free(AuraResult *r);

/* One result per block that has rows in the window, decoded ahead on worker threads (nthreads); the result is
   valid until the next call or aura_scan_close. A book is scanned in the levels view. No keep. */
typedef struct AuraScan AuraScan;
int  aura_scan_open(AuraScan **out, const AuraFile *f, const AuraReadOptions *opt);
int  aura_scan_next(AuraScan *s, const AuraResult **out, int64_t *out_block); /* 1 a block, 0 done, < 0 error */
void aura_scan_close(AuraScan *s);

/* File facts */
typedef struct {
    uint32_t  ncolumns;
    int64_t   rows;           /* rows (a book: messages) */
    int64_t   level_rows;     /* a book's level rows, else 0 */
    int64_t   blocks;
    int32_t   groups;         /* a book's groups (sides), else 0 */
    int64_t   file_bytes;
    uint32_t  block_rows;     /* the writer's rows per block */
    int32_t   time_column;    /* the stored column time windows filter on (aura_file_schema), -1 none. Unless stated,
                                 the writer takes the first timestamp column in the caller's order. */
    uint8_t   time_unit;      /* AURA_UNIT_* the time column counts: its type's, or guessed from its values for a plain
                                 integer column; 4 = days (date32); 255 = none or a float column */
    uint8_t   has_time_range; /* 1: some row has a time that is not null or NaN */
    AuraValue time_min;       /* smallest and largest such time (AURA_V_INT, _UINT or _FLOAT in the column's domain) */
    AuraValue time_max;
} AuraFileInfo;
int aura_file_info(const AuraFile *f, AuraFileInfo *out);
/* The value of time column `column` (TIMESTAMP, DATE32/64, TIME32/64, DURATION) the moment v is exactly (for TIME and
   DURATION columns v is a duration, AURA_V_TIME): 1 with *out; 0 when no value of the column equals it */
int aura_file_time_ticks(const AuraFile *f, uint32_t column, const AuraValue *v, int64_t *out);
/* out -> uint32_t[num_columns]: the stored columns in the caller's order */
int aura_file_order(const AuraFile *f, uint32_t *out);
enum { AURA_NAME_TYPE = 0, AURA_NAME_KIND = 1, AURA_NAME_PRED = 2, AURA_NAME_CTX = 3, AURA_NAME_TEXT_FORM = 4 };
/* "timestamp", "int64", "step", "dt6", "template"; "?" for a code it does not know */
const char *aura_code_name(int what, int code);

/* Utility: CRC32 (zlib-compatible; PCLMUL, PMULL or CRC32 instructions where the variant has them) & error string */
uint32_t    aura_crc32(const uint8_t *p, int64_t n, uint32_t seed);
const char *aura_strerror(int err);
/* Instruction sets. One build holds every variant of its CPU family and uses the best the CPU has, or the one the
   AURA_ISA environment variable names (scalar, avx2, avx512 on x86-64; scalar, neon on arm64), chosen at the
   first call into the library. Every variant writes and reads the same bytes. An AURA_ISA value that is unknown
   or not available makes every file and writer open fail with AURA_ERR_ISA.
   aura_simd: the variant in use ("scalar", "avx2", "avx512", "neon", "neon+crc32+pmull", ...), or
   "invalid AURA_ISA". aura_isa_list: the variants this CPU and build can run, comma separated. */
const char *aura_simd(void);
const char *aura_isa_list(void);

#ifdef __cplusplus
}
#endif

#endif /* AURA_H */
