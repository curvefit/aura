#ifndef AURA_H
#define AURA_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AURA_VERSION          3
/* Most child rows (levels) one parent row (message) may have; a reader refuses blocks beyond it */
#define AURA_MAX_MSG_LEVELS   (1LL << 26)
#define AURA_MAX_COLUMNS      255  /* column indices 0..254; 0xFF means "no column" */
#define AURA_MASK_WORDS       4
#define AURA_TS_AUTO        (-1)
#define AURA_TS_NONE        (-2)
#define AURA_MAX_GROUPS       8
#define AURA_MAX_NAME        64
#define AURA_MAX_META        32
#define AURA_DEFAULT_BLOCK 65536
#define AURA_LADDER_LEAD      0x01 /* AuraColumn.pred_param of a LADDER column: ladder mode 2 in every block */
#define AURA_LADDER_LEAD_AUTO 0x02 /* ... or mode 2 or 3 in the blocks where it costs little (writer's choice) */
#define AURA_LADDER_PREV      0x04 /* ... or mode 2 or 3, the cheaper in the first block, in every block */

/* Container header flags */
enum {
    AURA_F_CHILD_AXIS  = 0x01,
    AURA_F_HAS_META    = 0x02,
    AURA_F_LADDER_LEAD = 0x04, /* book prices coded without the book: a block uses ladder mode 2; only then may one */
    AURA_F_LADDER_PREV = 0x08  /* ... walked over the previous message's levels: a block uses ladder mode 3 */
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

/* Keying mode for AURA_OP_STATE */
enum {
    AURA_KEY_NONE        = 0,
    AURA_KEY_GROUP_PRICE = 1, /* L2 order book: key = (group_id, ref_a price) */
    AURA_KEY_DIRECT      = 2  /* L3 / entity state: key = ref_a id */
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
    AURA_ERR_ISA       = -9  /* AURA_ISA names an instruction set this CPU or build does not have */
};

typedef struct {
    char    name[AURA_MAX_NAME];
    uint8_t phys_kind;
    uint8_t axis;          /* 0 = Parent, 1 = Child */
    uint8_t scale;         /* 0..18 decimal places, or 255 = raw IEEE-754 bits */
    uint8_t column_flags;
    uint8_t pred_op;       /* AURA_OP_* or AURA_OP_AUTO */
    uint8_t ref_a;         /* 0xFF if none */
    uint8_t ref_b;         /* 0xFF if none */
    uint8_t ctx_mode;      /* AURA_CTX_* or AURA_CTX_AUTO */
    uint8_t ctx_column;      /* 0xFF if none */
    uint8_t cond_column;     /* 0xFF if none (for AURA_COL_OMIT_WHEN_ZERO) */
    uint8_t unit_domain;   /* Optional domain tag for AUTO (0=generic, 1=time, 2=price, 3=qty, 4=seq, 5=count) */
    uint8_t pred_param;    /* FLOAT_EXPR: the expression (0..11) the writer codes with; files store it per block.
                              LADDER: AURA_LADDER_LEAD to code prices without the book (ladder mode 2 in every
                              block), so a read of the prices alone skips the book replay; AURA_LADDER_LEAD_AUTO
                              to do so in the blocks where it costs little; AURA_LADDER_PREV (takes precedence)
                              for ladder mode 2 or 3, whichever the first block finds cheaper, in every block (mode 3
                              also codes them without the book but walks the levels of the side's previous message:
                              snapshot books). Not stored. */
    uint8_t _pad[4];
} AuraColumn;

typedef struct {
    uint32_t num_columns;
    uint32_t block_target; /* Default 65536 */
    uint8_t  num_groups;   /* 0 for 1-axis, >= 1 for 2-axis */
    int16_t  ts_column;      /* Column index of the time column that time-range reads filter on, AURA_TS_AUTO
                              (writer picks an integer column named like a time) or AURA_TS_NONE. A file
                              that was read back reports -1 when it has none. */
    uint8_t  key_mode;     /* AURA_KEY_* */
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
     NULL: every value is data[r]. Ignored for other columns. */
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
     a value beyond int64 fails with AURA_ERR_OVERFLOW. Read as doubles, such values are converted. */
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
    int64_t *hi[AURA_MAX_COLUMNS];  /* high words of INT64 columns with AURA_COL_EXCEPTIONS read as int64, else NULL */
} AuraBlockBuf;

/* Schema helpers */
void aura_schema_init(AuraSchema *s);
int  aura_schema_add_column(AuraSchema *s, const char *name, uint8_t phys_kind, uint8_t axis,
                          uint8_t scale, uint8_t column_flags, uint8_t pred_op,
                          uint8_t ref_a, uint8_t ref_b, uint8_t ctx_mode, uint8_t ctx_column);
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
/* Fixed-layout digit strings (the Python binding's "tmpl" columns, docs/SPEC.md 9.1): row i of out (width
   bytes, 1..64) is lit with the decimal digits of v[i] written into positions pos[ndig - 1], pos[ndig - 2],
   ... (least significant first), digits by floor division as in Python. 0, or -1 for bad arguments. */
int aura_template_format(const int64_t *v, int64_t n, const uint8_t *lit, int32_t width, const int32_t *pos,
                         int32_t ndig, uint8_t *out);

/* Text columns for bindings (Arrow string layout: offsets[0..n] then the bytes).
   aura_int64_text: v[i] as decimal text ("-12", "0"), as Python's str(int) writes it; aura_dict_text: entry
   ids[i] of a string dictionary (dict_offs[0..ndict], dict_bytes as aura_file_str_dict returns them).
   A row with nulls[i] != 0 is empty. With out == NULL both return the number of bytes the rows need;
   otherwise they write offsets to offs32 (int32_t[n + 1]) or offs64 (int64_t[n + 1]), exactly one of them,
   and the bytes to out, and return the bytes written. -1 for bad arguments or an id outside the dictionary. */
int64_t aura_int64_text(const int64_t *v, const uint8_t *nulls, int64_t n, int32_t *offs32, int64_t *offs64,
                        uint8_t *out);
int64_t aura_dict_text(const int64_t *dict_offs, const uint8_t *dict_bytes, int64_t ndict, const int32_t *ids,
                       const uint8_t *nulls, int64_t n, int32_t *offs32, int64_t *offs64, uint8_t *out);
/* The same with nthreads threads of the decoder pool (0 = automatic, 1 = the calling thread only) */
int64_t aura_int64_text_mt(const int64_t *v, const uint8_t *nulls, int64_t n, int32_t *offs32, int64_t *offs64,
                           uint8_t *out, int32_t nthreads);
int64_t aura_dict_text_mt(const int64_t *dict_offs, const uint8_t *dict_bytes, int64_t ndict, const int32_t *ids,
                          const uint8_t *nulls, int64_t n, int32_t *offs32, int64_t *offs64, uint8_t *out,
                          int32_t nthreads);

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
   aura_file_str_count: number of entries of STR column `column_idx` (0 for other columns); read from the dictionary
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
   AURA_ERR_CRC, AURA_ERR_NOMEM; an error is sticky for that column. */
int aura_file_str_dict(const AuraFile *f, uint32_t column_idx, int64_t *out_count,
                       const int64_t **out_offsets, const uint8_t **out_bytes);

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
