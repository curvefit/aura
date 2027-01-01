#ifndef AURA_H
#define AURA_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Export public symbols when building a Windows DLL (-DAURA_BUILD_DLL). */
#ifndef AURA_API
#if defined(_WIN32) && defined(AURA_BUILD_DLL)
#define AURA_API __declspec(dllexport)
#else
#define AURA_API
#endif
#endif

#define AURA_VERSION          11   /* Format 1.0: the version byte of every file that uses no feature of Format 1.1 */
#define AURA_FORMAT_MAJOR     1
#define AURA_FORMAT_MINOR     0
#define AURA_FORMAT_STR       "1.0"
#define AURA_MIN_COMPAT_VERSION 11
/* Format 1.1 (wire version 12), 1.2 (13) and 1.3 (14): features used only when the file needs them
   (docs/SPEC.md 10); this build reads versions 11 to 14 and writes the lowest version the file allows, so older
   readers keep reading files that do not use newer features */
#define AURA_VERSION_11       12
#define AURA_VERSION_12       13
#define AURA_VERSION_MAX      14
#define AURA_FORMAT_MAX_STR   "1.3"
/* The notes area: a fixed block of plain text at byte 16 of every file (docs/SPEC.md 3.1.1) */
#define AURA_NOTES_OFFSET     16
#define AURA_NOTES_BYTES      512
#define AURA_MAX_DESCRIPTION  160  /* bytes of UTF-8 of a file's description line */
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
#define AURA_MAX_ATTACHMENTS 64
#define AURA_MAX_KEY_COLS     8  /* Format 1.2: most columns with per-block key statistics per file */
#define AURA_KEY_SET_MAX     32  /* Format 1.2: distinct non-null values stored as an exact sorted set per block */
#define AURA_MAX_TZ          63  /* bytes of a time zone name */
#define AURA_DEFAULT_BLOCK 65536

/* Optional named attachment codecs (docs/SPEC.md 3.8). Unknown codecs are skipped by normal readers. */
enum {
    AURA_ATTACH_RAW  = 0,  /* stored verbatim (stored_len == raw_len) */
    AURA_ATTACH_RANS = 1,  /* chunked Aura lane/rANS compression */
    AURA_ATTACH_AUTO = 255 /* writer hint: pick smaller of RAW and RANS */
};

typedef struct {
    char     name[AURA_MAX_NAME];
    uint8_t  codec;
    uint8_t  flags;
    uint32_t crc32;        /* CRC-32 of the stored payload bytes */
    uint64_t offset;       /* absolute byte offset of the payload in the file */
    uint64_t stored_len;   /* payload bytes on disk */
    uint64_t raw_len;      /* uncompressed byte length */
} AuraAttachmentInfo;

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
    AURA_COL_F32            = 0x40, /* INT64 column holding float32 bit patterns (unsigned 32-bit values); predictors
                                      that read values as numbers (FLOAT_EXPR) treat them as float32 */
    AURA_COL_KEY_STATS      = 0x80  /* Format 1.2: block directory stores per-block key statistics (exact sorted set
                                      when <= AURA_KEY_SET_MAX distinct values, else [min, max] range, plus has_null)
                                      for where= block pruning (docs/SPEC.md 3.7, 11.7) */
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
    AURA_ERR_NOT_FOUND = -11, /* a read names a column the file does not have */
    AURA_ERR_PLAN      = -12  /* a saved plan or a stated relation does not fit the table (aura_last_error says where) */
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
    uint8_t  dec_scale;     /* DECIMAL: 0 .. 76 (above 18: a places column only, AuraColumn.scale) */
    uint32_t fixed_width;   /* FIXED_BINARY: 1 .. 2^24 */
    char     tz[AURA_MAX_TZ + 1]; /* TIMESTAMP zone, NUL-terminated */
    uint8_t  not_null;      /* Format 1.1: 1 when the caller declared that the column holds no null (an Arrow field
                               with nullable=False): the writer refuses a null and a reader gives the field back
                               non-nullable; stored as bit 0x80 of the hold byte (docs/SPEC.md 3.3) */
} AuraLogical;

typedef struct {
    char    name[AURA_MAX_NAME];
    AuraLogical logical;   /* the caller's type (aura_schema_add_column sets the plain type of phys_kind) */
    uint32_t position;     /* the column's place in the caller's table (a permutation of 0 .. num_columns-1) */
    uint8_t phys_kind;
    uint8_t axis;          /* 0 = Parent, 1 = Child */
    uint8_t scale;         /* 0..18 decimal places, or 255 = raw IEEE-754 bits. Below the type's dec_scale (Format 1.3):
                              a places column, whose every block states the places of its ticks (docs/SPEC.md 4.7);
                              it carries AURA_COL_EXCEPTIONS, and scale is the places the planner sees */
    uint8_t column_flags;
    uint8_t pred_op;       /* AURA_OP_* or AURA_OP_AUTO */
    uint8_t ctx_mode;      /* AURA_CTX_* or AURA_CTX_AUTO */
    uint16_t ref_a;        /* AURA_NO_COLUMN if none */
    uint16_t ref_b;        /* AURA_NO_COLUMN if none */
    uint16_t ctx_column;   /* AURA_NO_COLUMN if none */
    uint16_t cond_column;  /* AURA_NO_COLUMN if none (for AURA_COL_OMIT_WHEN_ZERO) */
    uint8_t unit_domain;   /* Optional domain tag for AUTO (0=generic, 1=time, 2=price, 3=qty, 4=seq, 5=count, 6=none:
                              the name says nothing) */
    uint8_t pred_param;    /* FLOAT_EXPR: the expression (0..11) the writer codes with; files store it per block.
                              Not stored. */
    /* Text stored as numbers (docs/SPEC.md 1.6): AURA_TEXT_*; 0 = a dictionary (STR). Set by the typed writer
       only; the explicit-schema writer refuses a column with a text form. */
    uint8_t text_form;
    uint8_t text_arg;      /* AURA_TEXT_UUID: the spelling (AURA_UUID_*); AURA_TEXT_TEMPLATE: width 1 .. 64 */
    uint8_t text_ndig;     /* AURA_TEXT_TEMPLATE: number of digit positions, 1 .. 18 */
    uint8_t text_pos[18];  /* AURA_TEXT_TEMPLATE: the digit positions, strictly increasing, < width */
    uint8_t text_lit[64];  /* AURA_TEXT_TEMPLATE: the layout's bytes ('0' at every digit position) */
    uint8_t role;          /* AURA_ROLE_* (book columns, docs/SPEC.md 7.9), with AURA_ROLE_HIDDEN for a column that is
                              not a column of the caller's table */
} AuraColumn;

/* Roles of the columns of a book (docs/SPEC.md 7.9). A caller states them (AURA_REL_ROLE); the core finds the ones
   nobody stated. Stored in every column description (AuraColumn.role) and every derived column (AuraDerived). */
enum {
    AURA_ROLE_NONE     = 0, /* a plain column: of a table, or a message or level column of a book */
    AURA_ROLE_SIDE     = 1, /* bid or ask of an update row: not stored, rebuilt from the row's group (AuraDerived) */
    AURA_ROLE_PRICE    = 2, /* the price of a level (the LADDER column) */
    AURA_ROLE_QTY      = 3, /* the quantity at a level (the first STATE column; a level rests while it is above 0) */
    AURA_ROLE_SNAPSHOT = 4, /* the caller's flag of messages that list whole sides (replace the book) */
    AURA_ROLE_MESSAGE  = 5, /* a column whose change starts a message (stated by the caller; the time is one) */
    AURA_ROLE_LEVEL    = 6, /* a level field: stored per level row even when it is constant within each message */
    AURA_ROLE_CLEAR    = 7, /* stored only: the SNAP_CLEAR column, non-zero on the messages that clear the book */
    AURA_ROLE_LEVEL_VALUE = 8, /* derived only: the price or quantity of one level of a wide snapshot table */
    AURA_ROLE_TIME     = 9, /* stored only: the book's time column (the header's ts_column) */
    AURA_ROLE_COUNT,        /* 10: the roles of AuraBookSuggestion (0 .. 9) */
    AURA_ROLE_GAP      = 10, /* Format 1.1: the caller's BOOL message column, true on the first message after a gap in
                                the recording (the book before it is lost): the book is cleared there and is unknown until
                                the next snapshot message (docs/SPEC.md 7.10) */
    AURA_ROLE_UNKNOWN  = 11, /* Format 1.1, stored only (hidden): per message, 1 while the book is unknown (from a gap to
                                the next snapshot message); the depth view and the replay honour it */
    AURA_ROLE_ALL           /* 12: every role value */
};
#define AURA_ROLE_HIDDEN 0x80 /* AuraColumn.role: stored for the book, not a column of the caller's table */
#define AURA_ROLE_FOUND  0x40 /* AuraColumn.role, AuraDerived.role: the writer found this role, nobody stated it (an
                                 information bit: reading does not depend on it) */
#define AURA_ROLE_MASK   0x3F /* the role without the two bits above */
/* AuraSchema.book_flags: what a book's caller stated there is none of, and (Format 1.1) that a message without
   levels is a row of the table (a row whose price is null in the caller's table, docs/SPEC.md 7.9) */
enum { AURA_BOOK_NO_SNAPSHOT = 0x01, AURA_BOOK_NO_TIME = 0x02, AURA_BOOK_EMPTY_ROWS = 0x04 };

/* A column of the caller's table that a book file does not store as a column but rebuilds from the book
   (docs/SPEC.md 7.9): the side of an update table (from each row's group), or one level column of a wide snapshot
   table (from the level rows of each message). Its position is in the same order as the stored columns'. */
typedef struct {
    char        name[AURA_MAX_NAME];
    AuraLogical logical;     /* the caller's type */
    uint32_t    position;
    uint8_t     role;        /* AURA_ROLE_SIDE or AURA_ROLE_LEVEL_VALUE, with AURA_ROLE_FOUND */
    uint8_t     group;       /* LEVEL_VALUE: the side, 0 bids, 1 asks */
    uint8_t     missing;     /* LEVEL_VALUE: a level the message does not have reads as AURA_MISSING_* */
    uint16_t    column;      /* LEVEL_VALUE: the stored level column it comes from (the price or the quantity) */
    uint32_t    level;       /* LEVEL_VALUE: the level's number on its side, 0 = the best */
    uint8_t     value_len[2]; /* SIDE: bytes of the bid value and of the ask value */
    uint8_t     value[2][AURA_MAX_NAME]; /* SIDE: the values that mean bid and ask, in the column's type: BOOL one
                                            byte 0 / 1, integers 8 bytes little-endian (int64, or uint64's bits),
                                            STRING / BINARY their bytes (at most 63) */
} AuraDerived;
enum {
    AURA_MISSING_NULL = 0, /* a null (in price and quantity together) */
    AURA_MISSING_NAN  = 1, /* NaN (float columns; as ticks: a null) */
    AURA_MISSING_NONE = 2  /* the table had every level: a message with fewer levels is damaged */
};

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
    uint16_t num_derived;  /* columns of the caller's table that are rebuilt from the book (AuraDerived): the column
                              positions are a permutation of 0 .. num_columns + num_derived - 1 */
    uint8_t  book_flags;   /* a book's AURA_BOOK_*: stated, no column of that role (stored when num_derived > 0) */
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
   Bitmaps need every block of the range but the last to hold a multiple of 8 rows on the column's axis, else the
   read fails with AURA_ERR_ARGS. */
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
     a value beyond int64 fails with AURA_ERR_OVERFLOW. Read as doubles, such values are converted
     as AURA_OUT_DEC_F64 says.
     A column with a text form (INT64 or BYTES16): hi receives 0 for a row of the form and id + 1 for a row
     whose text is dictionary entry id (aura_read turns both into text); without hi a block holding such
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

/* Schema helpers */
AURA_API void aura_schema_init(AuraSchema *s);
/* Adds a column with the plain logical type of its kind (INT64, or DECIMAL(8 bytes, 18) at a scale above 0; FLOAT64,
   BOOL, FIXED_BINARY(16), STRING) at
   position num_columns; set AuraColumn.logical (and .position) afterwards for another type. */
AURA_API int  aura_schema_add_column(AuraSchema *s, const char *name, uint8_t phys_kind, uint8_t axis,
                          uint8_t scale, uint8_t column_flags, uint8_t pred_op,
                          uint16_t ref_a, uint16_t ref_b, uint8_t ctx_mode, uint16_t ctx_column);
/* Resolve every AUTO predictor and context of s by trying the candidates on a sample batch */
AURA_API int  aura_plan_auto(AuraSchema *s, int64_t parent_rows, int64_t child_rows,
                    const int64_t *const *group_counts, const AuraColIn *cols);
/* The planner's work on this thread since it started, in counted units (out[0] candidates screened on the column
   sketches, out[1] candidates estimated on the whole sample, out[2] lanes priced with the lane coder, out[3] the
   rows those estimates and priced lanes passed over, with the rows the typed writer coded to price a column's
   representation): a measure of planning cost that does not depend on the machine or its load */
AURA_API void aura_plan_work(uint64_t out[4]);
/* The planner's decode-work table (planner.c): the instructions per row a predictor form (pred_param: FOLLOW's form)
   and a context mode add to a read, as measured; with pred_op AURA_OP_AUTO, those of a reference of physical kind
   pred_param read for a column read alone. The planner charges them at one rate of bits per row (docs/SPEC.md 5.4). */
AURA_API double aura_plan_decode_ins(uint8_t pred_op, uint8_t pred_param, uint8_t ctx_mode);

/* Exact decimal-scale probes for float columns.
   A float column can be stored as fixed-point ticks at scale s only if every value survives
   ticks = llround(x * 10^s), x' = (double)ticks / 10^s bit for bit (so NaN, +-inf and -0.0 never qualify).
   - aura_f64_decimal_scale / aura_f32_decimal_scale: smallest such s in 0..18 over the non-null values,
     or 255 when no scale is exact (store the raw IEEE bits instead). The f32 variant checks
     (float)((double)ticks / 10^s) == x, i.e. exactness after narrowing back to float.
   - aura_f64_first_inexact / aura_f32_first_inexact: index of the first non-null value that is NOT
     exact at `scale`, or -1 when the whole column is. */
AURA_API uint8_t aura_f64_decimal_scale(const double *x, const uint8_t *nulls, int64_t n);
AURA_API uint8_t aura_f32_decimal_scale(const float *x, const uint8_t *nulls, int64_t n);
AURA_API int64_t aura_f64_first_inexact(const double *x, const uint8_t *nulls, int64_t n, uint8_t scale);
AURA_API int64_t aura_f32_first_inexact(const float *x, const uint8_t *nulls, int64_t n, uint8_t scale);
/* Smallest decimal scale s (0..18 for double, 0..7 for float) where every non-null value is finite,
   not -0.0, within the decimal precision window, and within `max_ulps` IEEE ULPs of ticks / 10^s
   (e.g. values computed as `ticks * 0.01`), or 255 when no decimal grid fits. */
AURA_API uint8_t aura_f64_round_scale(const double *x, const uint8_t *nulls, int64_t n, uint32_t max_ulps);
AURA_API uint8_t aura_f32_round_scale(const float *x, const uint8_t *nulls, int64_t n, uint32_t max_ulps);

/* Scale for a double column whose column may carry AURA_COL_EXCEPTIONS: the decimal scale (0..18), or 255
   for raw bits, with the smallest estimated size when the few values that miss the grid are stored as
   exceptions. Never larger than aura_f64_decimal_scale of the same data. Estimated on the first 65536
   rows. *out_exceptions (optional) receives how many of the n non-null values miss the returned scale;
   0 means the column is exact there and needs no exceptions. */
AURA_API uint8_t aura_f64_plan_scale(const double *x, const uint8_t *nulls, int64_t n, int64_t *out_exceptions);
/* Number of non-null values that are not exact at `scale` (0..18), or -1 for bad arguments */
AURA_API int64_t aura_f64_count_inexact(const double *x, const uint8_t *nulls, int64_t n, uint8_t scale);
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

/* A stated relationship; it wins over what the core would find. Columns are named. Precedence: a saved plan
   (AuraWriteOptions.plan) > a stated relation > discovery. A relation that does not fit the table (an unknown
   column, a predictor its column kind cannot take) fails the open or the first batch with AURA_ERR_PLAN and the
   first mismatch in aura_last_error(); one that fits but is wrong for the data costs size only. */
enum {
    AURA_REL_TIME  = 1,  /* `column` is the time column time-range reads filter on */
    AURA_REL_SCALE = 2,  /* `column` (FLOAT32 / FLOAT64) is stored at `code` decimals (0 .. 18), values off that
                            grid kept exactly as exceptions; 255 = raw IEEE bits */
    AURA_REL_ROLE  = 3,  /* `column` has book role `code` (AURA_ROLE_SIDE, _PRICE, _QTY, _SNAPSHOT, _MESSAGE, _LEVEL);
                            needs AURA_W_BOOK. AURA_ROLE_SIDE may give the bid and the ask value in `values` (2), with
                            column NULL for the side the core finds; AURA_ROLE_SNAPSHOT with column NULL: the book has
                            no snapshot flag */
    AURA_REL_PREDICT = 4, /* `column` is predicted with predictor `code` (AURA_OP_*; not LADDER, STATE or AUTO) from
                            `ref_a` (and `ref_b`), named columns of the table: the core stores them before it and
                            takes the predictor as given (it still chooses the context) */
    AURA_REL_PLAIN = 5,  /* `column` is stored as it is: no decimal scale search (a float keeps its IEEE bits), no
                            text form (text keeps its dictionary), predictor RAW, no context */
    AURA_REL_KEY   = 6   /* Format 1.2: `column` (integer, date/time, or dictionary text/binary on axis 0) stores
                            per-block key statistics in the block directory so where= can skip non-matching blocks */
};
typedef struct AuraValue AuraValue;
typedef struct {
    uint8_t          kind;    /* AURA_REL_* */
    uint8_t          code;
    const char      *column;
    const AuraValue *values;  /* AURA_REL_ROLE with AURA_ROLE_SIDE: the bid value, then the ask value, or NULL */
    uint32_t         nvalues; /* 0 or 2 */
    const char      *ref_a;   /* AURA_REL_PREDICT: the columns the predictor reads, NULL for none */
    const char      *ref_b;
} AuraRelation;

typedef struct { const char *key; const uint8_t *value; uint32_t value_len; } AuraMeta;

enum {
    AURA_W_BOOK     = 0x04, /* the table is a book of level updates (one row per level; docs/SPEC.md 7.9). With every
                               role stated (time or AURA_W_NO_TIME, side, price, quantity, snapshot flag or none, and
                               each other column MESSAGE or LEVEL), or with a saved plan of a flat book, its messages
                               are coded as they complete, in bounded memory; otherwise every row (at most 2^30 values)
                               is held until aura_writer_finish, which finds the roles nobody stated, groups the rows
                               into messages and codes the book; roles that cannot be decided are an error naming them */
    AURA_W_FOLD_SNAPSHOTS = 0x08, /* opt-in: the table is a wide snapshot table (one price and one quantity column
                               per level and side, laid out by its names; 7.9), stored as a book coded against the
                               previous snapshot: smaller files, slower reads (every read replays the book). An error
                               when the layout or its values do not fit. Without it (the default) the level columns
                               are stored as ordinary columns and read directly */
    AURA_W_NO_TIME  = 0x01, /* no time column (no guess) */
    AURA_W_NO_FSYNC = 0x02, /* a writer on a path: finish renames without syncing the file and its folder to the disk
                               (the target is still replaced in one step, but a power cut may lose the new file) */
    AURA_W_NO_DISCOVER = 0x10, /* no discovery: only what is stated. Every column without a stated relation is stored
                               as AURA_REL_PLAIN stores it, in the caller's order; the time column is still the stated
                               one or the first timestamp column */
    AURA_W_DISCOVER = 0x20,    /* discovery, whatever the default is (not together with AURA_W_NO_DISCOVER) */
    AURA_W_ONE_BATCH = 0x40    /* caller passes a single batch before finish (enables zero-copy planning without staging) */
};
/* What a writer does when its caller gives neither AURA_W_DISCOVER nor AURA_W_NO_DISCOVER (and with opt == NULL):
   0 = discover, AURA_W_NO_DISCOVER = do not. The default of the core and of every binding is this one line: the
   bindings pass a flag only when their caller chose (Python discover=True / False, Rust WriteOptions::discover /
   no_discover, CLI --discover / --no-discover). */
#ifndef AURA_W_DEFAULT_FLAGS
#define AURA_W_DEFAULT_FLAGS 0u
#endif

typedef struct {
    uint32_t            flags;        /* AURA_W_* */
    uint32_t            block_rows;   /* 0 = AURA_DEFAULT_BLOCK; else 16 .. 2^24 */
    uint8_t             profile;      /* AURA_PROFILE_* */
    const AuraMeta     *meta;         /* user metadata; keys must not start with "aura:" */
    uint32_t            nmeta;        /* <= AURA_MAX_META */
    const AuraRelation *relations;
    uint32_t            nrelations;
    const char         *description;  /* one line of UTF-8 for the notes area (at most AURA_MAX_DESCRIPTION bytes, no
                                         control characters); NULL = none */
    const uint8_t      *plan;         /* a saved plan (aura_file_plan, aura_plan_parse, aura_writer_plan): the file is
                                         written with it and nothing is discovered. Its block rows and profile replace
                                         the two fields above, and the relations are not used. A book's plan gives the
                                         book decision (the roles, the side values, a folded wide table: AURA_W_BOOK,
                                         AURA_W_FOLD_SNAPSHOTS and AURA_W_NO_TIME come from it) and the coding of the
                                         book's columns is planned again (docs/SPEC.md 5.5). NULL = none */
    int64_t             plan_len;
} AuraWriteOptions;

/* path NULL: the file is built in memory (aura_writer_buf_data after finish). opt NULL: defaults. columns NULL with
   ncolumns 0: the columns come from the first aura_writer_write_named.
   A path: the file is written as a hidden temporary file beside it (`.<name>.aura-tmp-<16 hex digits>`, created
   here) that aura_writer_finish syncs to the disk and renames over `path` in one step, so `path` holds the old
   file or the complete new one, never a part. aura_writer_close before a successful finish removes the
   temporary file and leaves `path` as it was. Errors: AURA_ERR_IO with the path and the system's reason ("it is
   a directory", "directory '...' does not exist", ...). The same holds for aura_writer_open_file. */
AURA_API int  aura_writer_open(AuraWriter **out, const char *path, const AuraColumnSpec *columns, uint32_t ncolumns,
                      const AuraWriteOptions *opt);
/* Append `rows` rows: one AuraArrayIn per column, in the order of the specs. A refused batch writes nothing. */
AURA_API int  aura_writer_write(AuraWriter *w, const AuraArrayIn *columns, int64_t rows);
/* Append a batch as a binding gets it: its columns by name and type, in any order. A writer opened without columns
   (columns NULL, ncolumns 0) takes the file's columns from its first batch (the stated relations apply then); every
   later batch must have the same names and types (AURA_ERR_TYPE: "every batch must have the same columns as the
   file; missing: [...]; unexpected: [...]", "column 'x': this batch has type ... but the file was created with
   ..."), except that a batch column of type NULL (every row null, no buffers) fits a column of any type. Rows are
   held until a block is full, so the file does not depend on how the rows were cut into batches; text is interned
   across batches. aura_writer_finish of a writer that never got a batch fails ("nothing was written"). */
AURA_API int  aura_writer_write_named(AuraWriter *w, const AuraColumnSpec *columns, const AuraArrayIn *arrays,
                             uint32_t ncolumns, int64_t rows);
/* Check whether a batch of `rows` rows with `columns[0 .. ncolumns)` can be accepted before materialising or
   combining its buffers (e.g. a chunked Arrow table that would pass the held-book 2^30 value limit). On the first
   call of a writer opened without columns, learns the columns and checks the hold bound; returns AURA_OK if the
   batch can proceed, or the same error aura_writer_write_named would return. */
AURA_API int  aura_writer_check_batch(AuraWriter *w, const AuraColumnSpec *columns, uint32_t ncolumns, int64_t rows);
/* Append a grouped order-book batch to a writer opened with aura_writer_open without columns (with AURA_W_BOOK, or
   a saved plan of an order book): `n_msgs` messages (msg_cols / msg_arr, axis 0), `bids[m]` and `asks[m]` level
   counts per message (non-negative, summing to `n_lvls`), and `n_lvls` level rows (lvl_cols / lvl_arr, axis 1;
   for message m, its bids[m] bid rows followed by its asks[m] ask rows). Streams in bounded memory without repeating
   message columns per level row. If AURA_ROLE_SIDE (or a flat-book saved plan) was given, stores that derived side
   column; otherwise writes a grouped book (num_derived == 0). Cannot be mixed with flat writes on the same writer.
   Without AURA_W_BOOK the same call writes a plain table of parent rows that own child rows (docs/SPEC.md 1.2), for
   level rows that are no order book: no column has a role or a rule to keep, the time column is found as in a flat
   table, and `asks` may be NULL (from the first batch on): one group, named "items", with bids[m] rows per parent. */
AURA_API int  aura_writer_write_book_grouped(AuraWriter *w, const AuraColumnSpec *msg_cols, const AuraArrayIn *msg_arr,
                                             uint32_t n_msg, int64_t n_msgs, const int64_t *bids, const int64_t *asks,
                                             const AuraColumnSpec *lvl_cols, const AuraArrayIn *lvl_arr, uint32_t n_lvl,
                                             int64_t n_lvls);
/* The roles the book input would use (docs/SPEC.md 7.9), without writing: on a writer opened with AURA_W_BOOK after its
   batches and before aura_writer_finish (which may still follow). Per role the caller's column, how it was decided
   and, for a role that could not be decided, the columns it could be. AURA_OK when every role is decided; otherwise
   the error aura_writer_finish would give, whose text (aura_last_error, and `message`) names what is ambiguous and
   what to state. */
enum {
    AURA_EVIDENCE_NONE   = 0, /* not decided */
    AURA_EVIDENCE_STATED = 1, /* stated by the caller (a column, or that there is none) */
    AURA_EVIDENCE_VALUES = 2, /* found from the types and values (also: no column could have the role) */
    AURA_EVIDENCE_NAME   = 3  /* found by a name when the values did not decide */
};
enum { AURA_LAYOUT_NONE = 0, AURA_LAYOUT_FLAT = 1, AURA_LAYOUT_WIDE = 2 };
#define AURA_SUGGEST_CANDIDATES 8
typedef struct {
    uint8_t  layout;                       /* AURA_LAYOUT_*: a wide snapshot table is laid out by its names */
    int32_t  column[AURA_ROLE_COUNT];      /* by role (AURA_ROLE_TIME, _SIDE, _PRICE, _QTY, _SNAPSHOT): the caller's
                                              column number, -1 none */
    uint8_t  evidence[AURA_ROLE_COUNT];    /* AURA_EVIDENCE_* */
    uint32_t ncandidates[AURA_ROLE_COUNT]; /* a role not decided: the columns it could be (at most 8 listed) */
    int32_t  candidates[AURA_ROLE_COUNT][AURA_SUGGEST_CANDIDATES];
    char     message[512];                 /* what to state when a role is not decided; when all
                                              are: a note on the rows (no row removes a level), else "" */
} AuraBookSuggestion;
AURA_API int aura_writer_book_suggest(AuraWriter *w, AuraBookSuggestion *out);
/* Text of the last failure on the calling thread ("" when the last call succeeded) */
AURA_API const char *aura_last_error(void);

/* ---- Container writer on an explicit schema (order books; the typed writer above uses it underneath) ---- */
/* Writer API (file or in-memory buffer) */
AURA_API int  aura_writer_open_file(AuraWriter **out, const char *path, const AuraSchema *schema);
AURA_API int  aura_writer_open_buf(AuraWriter **out, const AuraSchema *schema);
AURA_API int  aura_writer_set_meta(AuraWriter *w, const char *key, const uint8_t *val, uint32_t len);
/* Replace the value of a metadata entry the writer was given (aura_writer_set_meta, AuraWriterOptions.meta) by one of the
   same length, any time before aura_writer_finish: for a value that is known only when the rows are written, such as a
   hash of them. Finish then writes the header once more; a file whose writer was killed has the value given first.
   AURA_ERR_ARGS: no entry with that key, another length, or a finished writer. */
AURA_API int  aura_writer_update_meta(AuraWriter *w, const char *key, const uint8_t *val, uint32_t len);
/* Attach a named optional payload (docs/SPEC.md 3.8). Skipped by normal readers. May be called before or after
   writing batches, any time before aura_writer_finish (at most AURA_MAX_ATTACHMENTS entries, unique names of
   1..63 UTF-8 bytes without NUL). codec: AURA_ATTACH_RAW, AURA_ATTACH_RANS, or AURA_ATTACH_AUTO. */
AURA_API int  aura_writer_add_attachment(AuraWriter *w, const char *name, uint8_t codec,
                                const uint8_t *data, int64_t len);
/* Intern `count` byte strings into the dictionary of STR column `column_idx`. String i is bytes[offsets[i] .. offsets[i+1]).
   out_ids[i] receives its dictionary id: the existing id if an equal string was interned before, else the next free id
   (ids are dense, assigned in first-seen order). Any bytes are allowed, including NUL and the empty string.
   May be called any number of times, before or between batches, until aura_writer_finish. The dictionaries are
   written at finish. Errors: AURA_ERR_ARGS (not a STR column, offsets negative or decreasing, writer finished),
   AURA_ERR_OVERFLOW (more than INT32_MAX distinct strings), AURA_ERR_NOMEM. On an error, strings before the
   offending one may already be interned. */
AURA_API int  aura_writer_intern(AuraWriter *w, uint32_t column_idx, const uint8_t *bytes, const int64_t *offsets,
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
AURA_API int  aura_writer_write_batch(AuraWriter *w, int64_t parent_rows, int64_t child_rows,
                             const int64_t *const *group_counts, const AuraColIn *cols);
/* Writes the string dictionaries, the block directory and the trailer; a writer on a path then syncs its temporary
   file and renames it over the target (see aura_writer_open). AURA_ERR_OVERFLOW if a dictionary breaks the decoder's
   memory bound (docs/SPEC.md section 2.2; needs a > 64 MiB dictionary compressing > ~4000x); AURA_ERR_IO with the
   reason when the file cannot be written, synced or renamed (the target is then left as it was). */
AURA_API int  aura_writer_finish(AuraWriter *w);
/* For in-memory buffer writers: retrieve owned bytes (valid until aura_writer_close) */
AURA_API const uint8_t *aura_writer_buf_data(const AuraWriter *w, int64_t *out_len);
AURA_API const AuraSchema *aura_writer_schema(const AuraWriter *w);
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
AURA_API int  aura_writer_book_counts(const AuraWriter *w, AuraBookCounts *out);
AURA_API void aura_writer_close(AuraWriter *w);

/* Reader API */
AURA_API int  aura_file_open_path(AuraFile **out, const char *path, int verify_crc);
AURA_API int  aura_file_open_mem(AuraFile **out, const uint8_t *data, int64_t len, int verify_crc);
AURA_API void aura_file_close(AuraFile *f);

AURA_API const AuraSchema    *aura_file_schema(const AuraFile *f);
AURA_API int64_t              aura_file_num_blocks(const AuraFile *f);
AURA_API int64_t              aura_file_parent_rows(const AuraFile *f);
AURA_API int64_t              aura_file_child_rows(const AuraFile *f);
AURA_API const AuraBlockInfo *aura_file_block_info(const AuraFile *f, int64_t block_idx);
/* out = want plus every column the wanted columns are predicted from (what the decoder must execute) */
AURA_API void                 aura_file_deps_mask(const AuraFile *f, const AuraMask *want, AuraMask *out);

/* String dictionaries.
   aura_file_str_count: number of entries of STR column `column_idx` (or of the exception dictionary of a column with
   a text form; 0 for other columns); read from the dictionary
   section header at open, never decodes. */
AURA_API uint32_t aura_file_str_count(const AuraFile *f, uint32_t column_idx);
/* Stored (compressed) size of every column, summed over all blocks, without decoding values.
   out -> int64_t[num_columns + 1]: out[i] = bytes of column i's lanes (plus its dictionary record for a STR
   column); out[num_columns] = block overhead that belongs to no single column (row and group counts, seeds,
   order-book seeds). Header, directory and trailer are not included. */
AURA_API int aura_file_column_bytes(const AuraFile *f, int64_t *out);

/* From here on a dictionary of more bytes than the text memory (aura_set_text_memory) is decoded into a scratch file in
   the folder of the path `beside`, mapped, instead of into memory. The file has no name and is gone with the AuraFile.
   Before the first read. A system without such files (Windows) keeps the dictionaries in memory. */
AURA_API int aura_file_spill(AuraFile *f, const char *beside);

/* Whole dictionary of STR column `column_idx`; pointers stay valid until aura_file_close.
   *out_offsets -> int64_t[count + 1] (out_offsets[0] == 0), *out_bytes -> concatenated entry bytes.
   Entry i is (*out_bytes)[(*out_offsets)[i] .. (*out_offsets)[i+1]) and is not NUL-terminated.
   The dictionary is decoded on first use (thread-safe; later calls are a lookup) and its record CRC32 is always
   checked, whatever verify_crc was at open. Errors: AURA_ERR_ARGS (not a STR column), AURA_ERR_CORRUPT,
   AURA_ERR_CRC, AURA_ERR_NOMEM; an error is sticky for that column. A column with a text form has the
   dictionary of its exceptions. */
AURA_API int aura_file_str_dict(const AuraFile *f, uint32_t column_idx, int64_t *out_count,
                       const int64_t **out_offsets, const uint8_t **out_bytes);

/* Text of a text column (STRING, BINARY, FIXED_BINARY stored as STR, or stored with a text form) as Arrow
   offsets + bytes, from what aura_file_read_blocks gave for rows [0, n) of the column (aura_read does this for
   bindings; this is its formatter for stored-form reads):
   - values: int32 ids (STR), int64 (AURA_TEXT_INT, AURA_TEXT_TEMPLATE), or 16 bytes per row (AURA_TEXT_UUID);
   - exc: the column's AuraColOut.hi (text form: 0 on a row of the form, id + 1 on a row whose text is entry id
     of the column's dictionary); NULL when the rows hold no exception; ignored for STR;
   - nulls: optional uint8_t[n], 1 = null (the row is empty).
   With out == NULL returns the number of bytes; otherwise writes offsets to offs32 (int32_t[n + 1]) or offs64
   (int64_t[n + 1]), exactly one of them, and the bytes to out, and returns the bytes written. nthreads: threads
   of the decoder pool (0 = automatic, 1 = the calling thread). Negative: an error code (AURA_ERR_ARGS for bad
   arguments or a column that is not text; AURA_ERR_CORRUPT for an id outside the dictionary). */
AURA_API int64_t aura_file_text(const AuraFile *f, uint32_t column_idx, const void *values, const int64_t *exc,
                       const uint8_t *nulls, int64_t n, int32_t *offs32, int64_t *offs64, uint8_t *out,
                       int32_t nthreads);

/* Metadata inspection */
AURA_API uint32_t       aura_file_meta_count(const AuraFile *f);
AURA_API const char    *aura_file_meta_key(const AuraFile *f, uint32_t idx);
AURA_API const uint8_t *aura_file_meta_val(const AuraFile *f, uint32_t idx, uint32_t *out_len);

/* Named attachments (docs/SPEC.md 3.8). Skipped by normal table reads; decoded lazily on request. */
AURA_API uint32_t aura_file_num_attachments(const AuraFile *f);
AURA_API int      aura_file_attachment_info(const AuraFile *f, uint32_t idx, AuraAttachmentInfo *out);
AURA_API int      aura_file_find_attachment(const AuraFile *f, const char *name, AuraAttachmentInfo *out);
/* Zero-copy pointer to stored bytes (valid until aura_file_close); checks crc32 when verify_crc != 0. */
AURA_API int      aura_file_attachment_stored(const AuraFile *f, const char *name, int verify_crc,
                                     const uint8_t **out_data, int64_t *out_len);
/* Decode attachment into a freshly allocated buffer (release with aura_free); checks crc32 when verify_crc != 0. */
AURA_API int      aura_file_read_attachment(const AuraFile *f, const char *name, int verify_crc,
                                   uint8_t **out_data, int64_t *out_len);

/* Parallel block-range decode into caller buffers (columns with bit=0 in want_mask may be NULL): the container
   decode under aura_read, in stored form (docs/SPEC.md 11.1); bindings read with aura_read */
AURA_API int aura_file_read_blocks(const AuraFile *f, int64_t b0, int64_t b1,
                          const AuraMask *want_mask, AuraColOut *out_cols,
                          int64_t **out_group_counts, int32_t nthreads, int verify_crc);

/* The depth view of blocks [b0, b1) of an order book (aura_read's AURA_VIEW_DEPTH reads it for a time window; book
   tools that work on block ranges call it directly): per message the time column's stored value (out_ts, optional)
   and its null byte (out_ts_nulls, optional), and the top `depth` (1 .. 64) levels of each side, best first, into
   double[messages * depth] when as_float (a level that is not there: NaN price, 0 quantity) or int64 ticks
   (INT64_MIN price, 0 quantity). AURA_ERR_SCHEMA for a file that is not a two-sided book. */
AURA_API int aura_file_read_depth_ex(const AuraFile *f, int64_t b0, int64_t b1, int32_t depth,
                            int as_float, int64_t *out_ts, uint8_t *out_ts_nulls,
                            void *out_bid_px, void *out_bid_qty,
                            void *out_ask_px, void *out_ask_qty,
                            int32_t nthreads, int verify_crc);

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
    /* Several values per level (docs/replay.md, "Several values per level"): value 0 is the size; the others are
       the book's further per-level value columns, carried and never interpreted. With values >= 2 every value
       array has the block's starting book in front of its rows, in one piece of memory: value[j][-1] is 0 and
       value[j][k - levels - 1] is the starting value of index k (the same entry as value_start[j][k]). An entry
       number of that piece is a *source*: a row number (0 .. rows - 1), k - levels - 1 for the starting value of
       index k, or -1 (nothing: an empty side, a cleared level). value[j][source] is value j there. */
    int32_t         values;          /* V, 1 .. 8; the same for every block of a read */
    int32_t         value_width[8];  /* 32 or 64: value[j] and value_start[j] are uint32_t or int64_t */
    const void     *value[8];        /* rows entries each; value[0] == size */
    const void     *value_start[8];  /* levels entries each; value_start[0] == start */
} AuraReplayBlock;
typedef struct AuraReplay AuraReplay;
/* Blocks [b0, b1) of a two-sided book (AURA_KEY_GROUP_PRICE) as replay arrays, decoded by nthreads threads (0:
   automatic). With AURA_REPLAY_GROUP_COLUMNS in flags the message columns (parent axis) are decoded too, as
   aura_file_read_blocks writes them with out_is_f64 = 0 (else aura_replay_group_column gives NULL). Every buffer
   belongs to the result, 64-byte aligned, valid until aura_replay_free.
   Values: every per-level value column the file stores per level (the STATE columns, docs/SPEC.md 7.1) becomes a
   value of the arrays, in column order; value 0 is the quantity. AURA_REPLAY_SKIP_VALUE(c) leaves out the c-th of
   them (c = 1 .. 7; the quantity cannot be left out), AURA_REPLAY_FIRST_VALUE all but the quantity: the arrays and
   the work are then exactly those of a book with one value. aura_replay_column_state says for every column why
   it is or is not a value. AURA_ERR_ARGS for a read with several values and a block of 2^30 rows or more. */
#define AURA_REPLAY_GROUP_COLUMNS 0x1u
#define AURA_REPLAY_SKIP_VALUE(c) (1u << (8 + (c)))
#define AURA_REPLAY_FIRST_VALUE   0xFE00u
AURA_API int aura_file_read_replay(const AuraFile *f, int64_t b0, int64_t b1, int32_t nthreads, int verify_crc,
                          uint32_t flags, AuraReplay **out);
AURA_API int64_t                aura_replay_num_blocks(const AuraReplay *r);
AURA_API const AuraReplayBlock *aura_replay_block(const AuraReplay *r, int64_t i);
AURA_API int64_t                aura_replay_groups(const AuraReplay *r);
AURA_API const int64_t         *aura_replay_group_rows(const AuraReplay *r); /* rows of every group of the read */
/* A message column of the read (NULL for a column of the level axis); *nulls gets its null bytes or NULL */
AURA_API const void            *aura_replay_group_column(const AuraReplay *r, uint32_t column, const uint8_t **nulls);
/* The values of the read: how many (every block's `values`), and the file column of value j (-1 past the last) */
AURA_API int32_t                aura_replay_values(const AuraReplay *r);
AURA_API int32_t                aura_replay_value_column(const AuraReplay *r, int32_t j);
/* Why a column is or is not a value of the arrays */
enum {
    AURA_REPLAY_COL_OTHER      = 0, /* not a level value: a message column, the price */
    AURA_REPLAY_COL_VALUE      = 1, /* a value of the arrays (aura_replay_value_column gives its number) */
    AURA_REPLAY_COL_SKIPPED    = 2, /* could be one; the call's flags left it out */
    AURA_REPLAY_COL_PER_ROW    = 3  /* a level column the file stores per update row, not per level (any nullable or
                                       text column, and a number the writer coded another way): the file has no
                                       starting value for it, so the arrays cannot carry it; the table read has it */
};
AURA_API int                    aura_replay_column_state(const AuraReplay *r, uint32_t column);
/* Value `value` of block o at n sources (the outputs of aura_replay_book_rows_src, or a step's bid_src / ask_src),
   into out in the value's width (uint32_t or int64_t). The block must have values >= 2. */
AURA_API void                   aura_replay_values_at(const AuraReplayBlock *o, int32_t value, const int32_t *src, int64_t n,
                                             void *out);
AURA_API void                   aura_replay_free(AuraReplay *r);

/* Stepping through replay arrays with the core's apply: a book positioned before the first row of block 0. */
typedef struct AuraReplayBook AuraReplayBook;
typedef struct {
    int64_t block, row, group;      /* the position: the next row and group to apply (within the block) */
    int64_t bid_index, ask_index;   /* bid_levels / levels when the side is empty */
    int64_t bid_price, bid_size;    /* INT64_MIN and 0 when the side is empty */
    int64_t ask_price, ask_size;
} AuraBest;
AURA_API int  aura_replay_book_open(const AuraReplay *r, AuraReplayBook **out);
/* Apply up to n rows of the current block (a step stops at the block's end; the next step loads the next
   block's starting book). With bid_index (then all four), the best bid and ask after every applied row: indexes as
   uint32_t, sizes in the block's size width. A group's clears are applied after its last row (and an empty
   group's when the position passes it). Returns the rows applied, 0 at the end of the read, or an error. Called with
   many rows (thousands) per call this is the fastest way to the bests after every row (8 rows per step under
   AVX2); a caller that acts between single rows uses the inline step below instead (one call per row costs about
   225 instructions). */
AURA_API int64_t aura_replay_book_rows(AuraReplayBook *b, int64_t n, uint32_t *bid_index, uint32_t *ask_index,
                              void *bid_size, void *ask_size);
/* The same for a read with several values (aura_replay_values >= 2, else AURA_ERR_ARGS), with the source of each
   best after every applied row (all six outputs): value j at the best bid after row i of the call is
   value[j][bid_src[i]] of the block (0 through source -1 on an empty side), one load for each value a caller
   wants; aura_replay_values_at fills an array of them. The cost of the call does not depend on the number of
   values: a level's values stay where the arrays have them, and the book is one source per level. */
AURA_API int64_t aura_replay_book_rows_src(AuraReplayBook *b, int64_t n, uint32_t *bid_index, uint32_t *ask_index,
                                  void *bid_size, void *ask_size, int32_t *bid_src, int32_t *ask_src);
/* Apply the next n groups of the current block (to its end at most); returns the groups applied */
AURA_API int64_t aura_replay_book_groups(AuraReplayBook *b, int64_t n);
AURA_API int  aura_replay_book_best(const AuraReplayBook *b, AuraBest *out);
/* The same with the values themselves as arrays: after every applied row, value j at the best bid into
   bid_values[j] and at the best ask into ask_values[j] (j < aura_replay_values; entry 0, the sizes, is required, a
   NULL pair leaves that value out), each in the block's width of that value (value_width[j]). A 32-bit value is
   written by the apply itself, 8 rows per step under AVX2, without a second pass over the sources. */
AURA_API int64_t aura_replay_book_rows_values(AuraReplayBook *b, int64_t n, uint32_t *bid_index, uint32_t *ask_index,
                                     int32_t *bid_src, int32_t *ask_src, void *const *bid_values, void *const *ask_values);
/* Every value at the best bid and at the best ask (aura_replay_values entries each, as int64_t; 0 on an empty side) */
AURA_API int  aura_replay_book_best_values(const AuraReplayBook *b, int64_t *bid_values, int64_t *ask_values);
/* The top depth levels of each side (prices and sizes; INT64_MIN and 0 past the side's last level) */
AURA_API int  aura_replay_book_top(const AuraReplayBook *b, int32_t depth, int64_t *bid_price, int64_t *bid_size,
                          int64_t *ask_price, int64_t *ask_size);
AURA_API void aura_replay_book_close(AuraReplayBook *b);

/* Calls for backtest logic (docs/replay.md, "Calls for backtest logic"): the top of the book where a strategy
   wants it, written into arrays the caller owns, on the same book object as the calls above (they can be mixed in
   one pass). A top is the index of the best bid and of the best ask (bid_levels / levels on an empty side) and
   the size at each (0 on an empty side), in the block's size width; for a read with several values also the
   source of each best (value j there is value[j][source]; aura_replay_values_at fills an array). */
typedef struct {
    uint32_t *bid_index, *ask_index; /* required */
    void     *bid_size, *ask_size;   /* required: uint32_t or int64_t entries (the block's size_width);
                                        aura_replay_book_at writes int64_t in every block */
    int32_t  *bid_src, *ask_src;     /* both or neither, and only for a read with several values */
} AuraTops;
/* Once per message: apply the next n messages (groups) of the current block, to its end at most, and write the top
   after each message's last row and clears: entry i is the block's message g + i, g being the position's message
   (AuraBest.group before the call; the messages of a block are counted by the calls' return values when only
   this call moves the book), so its time is entry group0 + g + i of a message column. A message without rows is
   an entry of its own (the top before it, or after its clears). row_end (or NULL) gets the block's rows applied
   after each message. out may be NULL (the messages are applied, nothing is written). Returns the messages
   applied, 0 at the end of the read, or an error.
   The rows calls above step by rows: they leave the position after every message that ends at their last row,
   messages without rows included; this call and aura_replay_book_at step by whole messages. A position inside a
   message (after a rows call) makes the rest of that message the first entry. */
AURA_API int64_t aura_replay_book_messages(AuraReplayBook *b, int64_t n, const AuraTops *out, int64_t *row_end);
/* The rows that changed the top: apply up to n rows of the current block (as aura_replay_book_rows does) and write,
   packed, the rows after which the top differs from the top before the row: the row's number in the block into
   row, the new top into out, and with group (or NULL) the block's message the row belongs to (its time is entry
   group0 + group of a message column). A top differs when a best index or a size at a best does; for a read with
   several values when a best index or the source at a best does (every row that moved a best or wrote a best
   level: a value may then be the same as before, and none that changed is missed). levels_only != 0: the best
   indexes alone. The top after a message's last row is the top after its clears. Every output needs room for n
   entries. *changes gets the rows written; returns the rows applied, 0 at the end of the read, or an error. */
AURA_API int64_t aura_replay_book_changes(AuraReplayBook *b, int64_t n, int levels_only, const AuraTops *out, uint32_t *row,
                                 uint32_t *group, int64_t *changes);
/* The top at a list of times. message_time: one time per message of the read (aura_replay_groups entries: a message
   column from aura_replay_group_column, or any int64 clock of the caller's); times: the n asks, sorted upward. The
   answer to an ask is the top after the last message whose time is at or before it: messages are applied from the
   position while their time is not above the ask. An ask before the first message gets the top at the position
   (the read's starting book for a new book object), an ask after the last message the read's last top.
   Indexes belong to a block, so a call answers the asks that are settled inside the current block and stops at
   its end: it returns the asks answered (entries 0 .. return - 1 of out; the sizes are int64_t here, whatever
   the block's width, because the caller cannot know the block before the call) and *block (or NULL) gets their block;
   the caller goes on with times + return until all are answered (a return of 0 with n > 0 means the block held no
   answer, the next call starts the next block). The position ends after the last message applied. A read without
   blocks is AURA_ERR_ARGS. */
AURA_API int64_t aura_replay_book_at(AuraReplayBook *b, const int64_t *message_time, const int64_t *times, int64_t n,
                            const AuraTops *out, int64_t *block);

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
    /* a row that rests below its side's best, or that empties it. Checking `size` / `n == cur` inside the rare
       branch adds zero instructions on the hot path and prevents empty-side (cur == levels) and below-best wipes
       from scanning the whole side. */
    if (AURA_STEP_RARE_(n < cur + (size == 0))) {
        if (size) {
            if (ask) { s->ask = n; s->ask_size = (int64_t)size; }
            else { s->bid = n; s->bid_size = (int64_t)size; }
        } else if (n == cur) {
            const int64_t b = aura_step_walk_(s->book, n, ask ? s->levels : s->bid_levels, s->levels);
            const int64_t q = (int64_t)s->book[b];
            if (ask) { s->ask = b; s->ask_size = q; }
            else { s->bid = b; s->bid_size = q; }
        }
    }
}
/* The same without the sizes: bid_size and ask_size are not kept; the sizes at the bests are book[bid], book[ask] */
AURA_STEP_FN_ void aura_step_levels(AuraStep *s, uint32_t index, uint32_t size) {
    const int64_t n = (int64_t)index;
    const int ask = n >= s->bid_levels;
    const int64_t cur = ask ? s->ask : s->bid;
    s->book[n] = size;
    if (AURA_STEP_RARE_(n < cur + (size == 0))) {
        if (size) {
            if (ask) s->ask = n;
            else s->bid = n;
        } else if (n == cur) {
            const int64_t b = aura_step_walk_(s->book, n, ask ? s->levels : s->bid_levels, s->levels);
            if (ask) s->ask = b;
            else s->bid = b;
        }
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
        if (size > 0) {
            if (ask) { s->ask = n; s->ask_size = size; }
            else { s->bid = n; s->bid_size = size; }
        } else if (n == cur) {
            const int64_t b = aura_step64_walk_(s->book, n, ask ? s->levels : s->bid_levels, s->levels);
            const int64_t q = s->book[b];
            if (ask) { s->ask = b; s->ask_size = q; }
            else { s->bid = b; s->bid_size = q; }
        }
    }
}
AURA_STEP_FN_ void aura_step64_levels(AuraStep64 *s, uint32_t index, int64_t size) {
    const int64_t n = (int64_t)index;
    const int ask = n >= s->bid_levels;
    const int64_t cur = ask ? s->ask : s->bid;
    s->book[n] = size;
    if (AURA_STEP_RARE_(n < cur + (size <= 0))) {
        if (size > 0) {
            if (ask) s->ask = n;
            else s->bid = n;
        } else if (n == cur) {
            const int64_t b = aura_step64_walk_(s->book, n, ask ? s->levels : s->bid_levels, s->levels);
            if (ask) s->ask = b;
            else s->bid = b;
        }
    }
}

/* One row at a time over a block with several values per level (values >= 2; docs/replay.md, "Several values per
   level"). The book is one source per index (see AuraReplayBlock): a row's step is one store (the row's number at
   its index), the row's side, two selects (the source at each best) and the one rare branch of aura_step, whatever
   the number of values and their widths. Value j at the best bid is then value[j][s.bid_src], at the best ask
   value[j][s.ask_src]: one load each, 0 on an empty side (source -1). A level rests while its value 0 is above 0. */
typedef struct {
    int32_t    *src;              /* levels + 1 sources by index; src[levels] stays -1 */
    const void *size;             /* the block's value[0]: what rests (read by the rare walk only) */
    int64_t     bid, ask;         /* the best indexes, or levels for an empty side */
    int64_t     bid_src, ask_src; /* their sources: value[j][bid_src], value[j][ask_src] */
    int64_t     bid_levels, levels;
    int64_t     wide;             /* value 0 is int64_t (value_width[0] == 64) */
} AuraStepV;
AURA_STEP_COLD_ int64_t aura_stepv_walk_(const int32_t *src, const void *size, int64_t wide, int64_t k, int64_t end,
                                         int64_t none) {
    k++;
    if (wide) while (k < end && ((const int64_t *)size)[src[k]] <= 0) k++;
    else while (k < end && ((const uint32_t *)size)[src[k]] == 0) k++;
    return k < end ? k : none;
}
/* The state at the start of block o (values >= 2): src (room for o->levels + 1 sources) set to the starting book,
   the bests found. A NULL argument or a block with one value gives a state with src NULL. */
AURA_STEP_FN_ AuraStepV aura_stepv_start(const AuraReplayBlock *o, int32_t *src) {
    AuraStepV s = {0, 0, 0, 0, 0, 0, 0, 0, 0};
    if (!o || !src || o->values < 2) return s;
    const int64_t nb = o->bid_levels, nt = o->levels;
    for (int64_t k = 0; k < nt; k++) src[k] = (int32_t)(k - nt - 1);
    src[nt] = -1;
    s.src = src;
    s.size = o->value[0];
    s.wide = o->value_width[0] == 64;
    s.bid_levels = nb;
    s.levels = nt;
    s.bid = aura_stepv_walk_(src, s.size, s.wide, -1, nb, nt);
    s.ask = aura_stepv_walk_(src, s.size, s.wide, nb - 1, nt, nt);
    s.bid_src = src[s.bid];
    s.ask_src = src[s.ask];
    return s;
}
/* After the rows of a group with clears: its clear indexes hold nothing (every value 0) */
AURA_STEP_FN_ AuraStepV aura_stepv_clear(AuraStepV s, const uint32_t *index, int64_t n) {
    for (int64_t k = 0; k < n; k++) s.src[index[k]] = -1;
    if (s.bid < s.levels && s.src[s.bid] == -1) s.bid = aura_stepv_walk_(s.src, s.size, s.wide, s.bid, s.bid_levels, s.levels);
    if (s.ask < s.levels && s.src[s.ask] == -1) s.ask = aura_stepv_walk_(s.src, s.size, s.wide, s.ask, s.levels, s.levels);
    s.bid_src = s.src[s.bid];
    s.ask_src = s.src[s.ask];
    return s;
}
/* Apply row `row` of the block: its index, and whether its value 0 rests (size != 0, or size > 0 for int64_t) */
AURA_STEP_FN_ void aura_stepv(AuraStepV *s, uint32_t index, int rests, int64_t row) {
    const int64_t n = (int64_t)index;
    const int ask = n >= s->bid_levels;
    const int64_t cur = ask ? s->ask : s->bid;
    s->src[n] = (int32_t)row;
    s->bid_src = n == s->bid ? row : s->bid_src;
    s->ask_src = n == s->ask ? row : s->ask_src;
    if (AURA_STEP_RARE_(n < cur + !rests)) {
        if (rests) {
            if (ask) { s->ask = n; s->ask_src = row; }
            else { s->bid = n; s->bid_src = row; }
        } else if (n == cur) {
            const int64_t b = aura_stepv_walk_(s->src, s->size, s->wide, n, ask ? s->levels : s->bid_levels, s->levels);
            const int64_t q = (int64_t)s->src[b];
            if (ask) { s->ask = b; s->ask_src = q; }
            else { s->bid = b; s->bid_src = q; }
        }
    }
}
/* Value j of block o at a source, widened (for code that does not know the block's widths; a loop that does reads
   ((const uint32_t *)o->value[j])[source] itself) */
AURA_STEP_FN_ int64_t aura_value_at(const AuraReplayBlock *o, int32_t j, int64_t source) {
    return o->value_width[j] == 32 ? (int64_t)((const uint32_t *)o->value[j])[source] : ((const int64_t *)o->value[j])[source];
}

/* ---- Reading into typed results ---------------------------------------------------------------------------
   aura_read decodes what a binding asks for and hands it back as one array per column in the column's own type and
   width (Arrow layouts by default), in buffers the result owns: a binding wraps them without a copy and keeps the
   result alive as their owner. aura_scan_* gives the same, one block at a time. After a failed call
   aura_last_error() says why. */

/* A value given by the caller in its own type: a time bound (start, end; kinds INT .. DATE), or a value of a row
   filter (any kind). The core converts it to the column's own domain. */
enum {
    AURA_V_NONE  = 0, /* no bound */
    AURA_V_INT   = 1, /* i: a number in the time column's own unit (a float column: its value) */
    AURA_V_UINT  = 2, /* u: the same, unsigned */
    AURA_V_FLOAT = 3, /* f: the same as a double (finite) */
    AURA_V_TEXT  = 4, /* text/len: ISO 8601 ("2026-01-07T14:30:00Z", "2026-01-07T14:30:00.25+01:00"; no zone = UTC;
                         "2026-01-07" alone is that day: midnight as a start, the whole day as an end) */
    AURA_V_TIME  = 5, /* i seconds and nanos since the Unix epoch (a datetime of the binding) */
    AURA_V_DATE  = 6, /* i days since the Unix epoch: midnight as a start, the whole day as an end */
    /* row filter values only */
    AURA_V_NULL    = 7,  /* matches the rows whose value is null */
    AURA_V_BOOL    = 8,  /* i: 0 or 1 */
    AURA_V_BYTES   = 9,  /* text/len: bytes (BINARY, FIXED_BINARY, UUID columns) */
    AURA_V_DECIMAL = 10  /* text/len: an exact number as decimal text ("12.50", "-3e-2"; a binding's decimals and
                            integers beyond 64 bits) */
};
struct AuraValue {
    uint8_t     kind;  /* AURA_V_* */
    uint32_t    nanos; /* AURA_V_TIME: 0 .. 999,999,999 */
    int64_t     i;
    uint64_t    u;
    double      f;
    const char *text;
    int64_t     len;
};

/* What a read returns. A file written as an order book has message rows and level rows. */
enum {
    AURA_VIEW_TABLE  = 0, /* the caller's table as written: one row per row. A book of level updates: its level rows,
                             with its message columns repeated on them and the side rebuilt (aura_result_groups: the
                             group of every row); a wide snapshot table: one row per message, its level columns
                             unfolded; columns the writer added for the book (AURA_ROLE_HIDDEN) are not in it */
    AURA_VIEW_LEVELS = 1, /* a book's stored message columns (one row per message) and level columns (one row per
                             level), with the levels of every message per group (aura_result_level_counts) */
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
    AURA_OUT_DEC_F64        = 0x800,  /* DECIMAL as a double (values_type FLOAT64): its unscaled integer over 10^scale,
                                         each rounded to the nearest double first (docs/SPEC.md 4.6). An integer
                                         beyond 2^53 can give the double next to the one nearest to the decimal */
    AURA_OUT_TEXT_DICT      = 0x1000, /* dictionary text (STRING, BINARY, FIXED_BINARY) as int32 ids + the file's
                                         dictionary (a column with a text form: offsets + bytes all the same) */
    AURA_OUT_TEXT_DICT_HELD = 0x2000, /* the same, only for the columns the caller held as a dictionary */
    AURA_OUT_WIDE           = 0x4000  /* for bindings with wide value types only: every integer, date, time and
                                         duration as int64 (uint64 as its bits), float16 and float32 as the equal
                                         double, a DECIMAL of up to 8 bytes as int64 */
};

/* Row filter: every predicate must hold on a row (AND); a predicate holds when the row's value equals one of its
   values (OR). Values are converted per the column's logical type, once per read:
   - integers: INT, UINT, an integral FLOAT or DECIMAL in the column's range (others match nothing)
   - float16/32/64: INT, UINT, FLOAT, DECIMAL, cast to the column's width (a value that overflows it matches
     nothing); a NaN value matches NaN rows (-0.0 equals 0.0)
   - decimal: INT, UINT, FLOAT (its shortest decimal text), DECIMAL or TEXT, exact at the column's scale (more
     decimals, or beyond 2^127 unscaled, match nothing)
   - timestamp, date, time, duration: INT (the column's own value), TEXT / TIME / DATE (the moment, or for time
     and duration columns the duration, the column's value equals exactly)
   - string: TEXT; binary and fixed binary: BYTES; uuid and 16-byte fixed binary: BYTES of 16 bytes; bool: BOOL
   A value of a kind the column cannot take is an error (AURA_ERR_TYPE, "where['col']: expected ..."). AURA_V_NULL
   matches null rows; a null row matches nothing else. Blocks without a matching row are not decoded for the other
   columns. A book's table view filters on its derived columns too (the side of an update table, the level columns
   of a wide snapshot table, docs/SPEC.md 7.9), with the same rules on their types. */
typedef struct {
    const char      *column;
    const AuraValue *values;
    uint32_t         nvalues;  /* 0: no row matches */
} AuraPredicate;

/* Where the buffers of a result come from (AuraReadOptions.allocator; NULL: the C library, aligned_alloc / free).
   A caller that keeps a memory pool passes its functions (the Python binding: Arrow's pool), so a result reuses
   the pool's memory instead of fresh pages from the system on every read: touching 166 MB of fresh pages was more
   than half of a full read of a 104-column table. alloc returns at least `bytes` bytes aligned to 64, or NULL;
   free takes a pointer alloc returned. Both are called only on the thread that calls aura_read (alloc, free) or
   aura_result_free (free), and the three fields are copied into the result. A scan (aura_scan_open) does not use it. */
typedef struct {
    void *(*alloc)(void *ctx, size_t bytes);
    void  (*free)(void *ctx, void *p);
    void   *ctx;
} AuraAllocator;

typedef struct {
    const char *const *columns;   /* names in the order wanted; NULL = every column in the caller's order */
    uint32_t           ncolumns;
    const AuraValue   *start;     /* inclusive window on the time column; NULL (or AURA_V_NONE) = open */
    const AuraValue   *end;
    const AuraPredicate *where;   /* row filter (see above); not with the depth view */
    uint32_t           nwhere;
    uint8_t            view;      /* AURA_VIEW_* */
    uint32_t           depth;     /* AURA_VIEW_DEPTH: 1 .. 64 */
    uint32_t           out_flags; /* AURA_OUT_* above */
    int32_t            nthreads;  /* decoder threads; 0 = automatic */
    uint8_t            verify_crc;
    const AuraAllocator *allocator; /* the result's buffers; NULL = the C library's */
    const uint64_t    *rows;      /* read by row numbers (below); NULL = every row. An empty list is a pointer */
    uint64_t           nrows;     /* with nrows 0 */
} AuraReadOptions;

/* Read by row numbers (AuraReadOptions.rows): the result holds exactly the rows rows[0 .. nrows) of the table the
   same read gives without the list, in the order asked. A number may repeat and the order is free. Row numbers
   count from 0 in the rows of the view: the rows of a table, the level rows of a book of level updates read as
   its table, the messages of the levels view. A number at or past the end is AURA_ERR_ARGS and the message names
   it. Only the blocks that hold an asked row are decoded, each once, for the asked columns and the columns they
   are predicted from, on the reader's threads; a block is decoded whole (a column of a block is one entropy
   stream, and a book block is replayed from its first message), so the cost of a read is the blocks it touches.
   `columns` combines with it. Refused with AURA_ERR_ARGS:
   - `start` / `end` and `where`: the row numbers would count the rows those keep, which only a read of the time
     or filter column of every block of the range can tell. Read the numbers of the kept rows first, or filter
     the result;
   - the depth view: its rows are messages, not rows of the table, and every block is replayed whole for it;
   - a scan (aura_scan_open), which hands out blocks. */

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
   (a column name), AURA_ERR_ARGS (options, an unparsable bound, a row number past the end), AURA_ERR_SCHEMA (a window on a file without a time
   column, a book view of a plain table), AURA_ERR_CORRUPT, AURA_ERR_CRC, AURA_ERR_NOMEM. */
AURA_API int  aura_read(const AuraFile *f, const AuraReadOptions *opt, AuraResult **out);
AURA_API int64_t             aura_result_rows(const AuraResult *r);       /* rows of the view (messages for LEVELS, DEPTH) */
AURA_API uint32_t            aura_result_ncolumns(const AuraResult *r);
AURA_API const AuraArrayOut *aura_result_column(const AuraResult *r, uint32_t i);
AURA_API const int64_t      *aura_result_level_counts(const AuraResult *r, uint32_t g); /* per message, group g; NULL: none */
AURA_API const uint8_t      *aura_result_groups(const AuraResult *r);     /* TABLE view of a book: the group of every row */
AURA_API void                aura_result_blocks(const AuraResult *r, int64_t *b0, int64_t *b1); /* the blocks it read */
AURA_API void                aura_result_free(AuraResult *r);
/* Blocks decoded by the reads and scans of this process since it started, on every thread (a test's check of how
   much a read touched) */
AURA_API uint64_t            aura_blocks_decoded(void);

/* One result per block that has rows in the window, decoded ahead on worker threads (nthreads); aura_scan_next
   keeps ownership of the result until the next call or aura_scan_close, while aura_scan_take hands ownership
   to the caller (free with aura_result_free). A book is scanned in the levels view. A block without a row in the
   window or without a row the filter keeps is skipped. */
typedef struct AuraScan AuraScan;
AURA_API int  aura_scan_open(AuraScan **out, const AuraFile *f, const AuraReadOptions *opt);
AURA_API int  aura_scan_next(AuraScan *s, const AuraResult **out, int64_t *out_block); /* 1 a block, 0 done, < 0 error */
AURA_API int  aura_scan_take(AuraScan *s, AuraResult **out, int64_t *out_block);       /* 1 a block (caller frees), 0 done, < 0 error */
AURA_API void aura_scan_close(AuraScan *s);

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
AURA_API int aura_file_info(const AuraFile *f, AuraFileInfo *out);
/* The value of time column `column` (TIMESTAMP, DATE32/64, TIME32/64, DURATION) the moment v is exactly (for TIME and
   DURATION columns v is a duration, AURA_V_TIME): 1 with *out; 0 when no value of the column equals it */
AURA_API int aura_file_time_ticks(const AuraFile *f, uint32_t column, const AuraValue *v, int64_t *out);
/* out -> uint32_t[num_columns]: the stored columns in the caller's order */
AURA_API int aura_file_order(const AuraFile *f, uint32_t *out);
/* Derived column k (k < aura_file_schema(f)->num_derived) of a book: a column of the caller's table the file rebuilds
   from the book (docs/SPEC.md 7.9); NULL for another k */
AURA_API const AuraDerived *aura_file_derived(const AuraFile *f, uint32_t k);
enum { AURA_NAME_TYPE = 0, AURA_NAME_KIND = 1, AURA_NAME_PRED = 2, AURA_NAME_CTX = 3, AURA_NAME_TEXT_FORM = 4 };
/* "timestamp", "int64", "step", "dt6", "template"; "?" for a code it does not know */
AURA_API const char *aura_code_name(int what, int code);

/* ---- Notes area and saved plans (docs/SPEC.md 3.1.1, 5.5) ------------------------------------------------------
   The notes area is AURA_NOTES_BYTES bytes of plain UTF-8 at byte AURA_NOTES_OFFSET of every file: `key: value`
   lines that tell a reader of a hex dump what the file is, where the format lives, how to read it, the writer's
   description, the rows, the time range and a summary of the plan, padded with spaces, ending in a line
   `crc32: xxxxxxxx` (the CRC-32 of the block's first 496 bytes). No other checksum covers the block and nothing a
   reader needs is in it: a damaged block never stops a read. */
/* *text -> the AURA_NOTES_BYTES bytes as they are in the file (not NUL-terminated; valid until aura_file_close).
   AURA_OK, or AURA_ERR_CRC when the block's own checksum line is missing or wrong (the bytes are still given). */
AURA_API int aura_file_notes(const AuraFile *f, const char **text, uint32_t *len);

/* ---- Joining files block by block (docs/SPEC.md 3.12) ----------------------------------------------------------
   aura_join writes the files in_paths[0 .. n_in) one after the other as one file: every read of it gives the rows of
   the files' reads one after the other (an order book: each block starts from its own starting book, so each file's
   book starts where it started). The files must be coded alike (the same saved plan, aura_file_plan, and the same
   metadata) and hold no attachments. Their blocks are copied byte for byte with their checksums, nothing re-encoded,
   except where a text column's dictionary of a later file numbers its values differently from the merged dictionary
   (the entries of the first file, then the new entries of each later file in its order): such a file's blocks are
   decoded and coded again with the same plan (a table; an order book is refused). A damaged block (its checksum)
   is an error. out_path: the joined file, written like any file of the writer (a hidden temporary file renamed over
   the path at the end, so out_path may be one of the inputs: an append); NULL: in memory, *out_buf (free it with
   aura_free) and *out_len. The notes area takes the first file's description. */
AURA_API int aura_join(const char *out_path, const char *const *in_paths, uint32_t n_in, uint8_t **out_buf,
                       int64_t *out_len);

/* ---- Repair (docs/SPEC.md 3.13) ------------------------------------------------------------------------------
   aura_repair writes what can be read of a damaged file in_path as a new file (out_path, or in memory when NULL as
   aura_join does): when its directory holds (the file opens and the checksums of its header and footer hold), every
   block whose checksum holds and that decodes whole is copied byte for byte and the others are dropped; else (an
   unfinished file a killed writer left, or a cut one) its blocks are found one after the other from the header on,
   each decoded whole, until one does not decode. Nothing is invented: a file whose header is damaged cannot be
   repaired, nor the text columns of a file whose dictionaries (written last) are lost, which is then an error naming
   them. The report counts what was kept and dropped. */
typedef struct {
    int64_t blocks_kept, blocks_dropped;
    int64_t rows_kept, rows_dropped;             /* rows (messages of an order book) */
    int64_t level_rows_kept, level_rows_dropped; /* level rows of an order book */
    int64_t bytes_unread;                        /* a file without its directory: the bytes after the last block found */
    int32_t scanned;                             /* 1: the directory was lost and the blocks were found by reading */
    int32_t attachments_dropped;                 /* attachments whose checksum did not hold */
} AuraRepairReport;
AURA_API int aura_repair(const char *out_path, const char *in_path, AuraRepairReport *report, uint8_t **out_buf,
                         int64_t *out_len);
/* The value of the notes line `key: value` ("description", "rows", "time", "plan", ...; not NUL-terminated, without
   the line break), or AURA_ERR_NOT_FOUND. The notes are for people: nothing in the core reads them. */
AURA_API int aura_file_note(const AuraFile *f, const char *key, const char **value, uint32_t *len);
/* Rewrite the notes area of the file at `path` in place with a new description (NULL or "": none): the block is
   built again from the file's own facts, so this also repairs a damaged block. Only the AURA_NOTES_BYTES bytes
   change; every other checksum of the file stays valid. AURA_ERR_ARGS for a description that is too long or holds
   a control character, AURA_ERR_IO when the file cannot be opened for writing, the open errors of a file that is
   not a readable Aura file. */
AURA_API int aura_notes_edit(const char *path, const char *description);

/* A saved plan: everything the writer decided about how a table is stored (block rows, profile, the time column,
   per column the stored order, kind, scale, flags, text form, predictor with its references, context, and for a
   book its roles, groups and derived columns), as bytes: the file's own column descriptions. A plan is read from
   a file, printed as text and parsed back; AuraWriteOptions.plan writes new data with it (the columns must have
   the plan's names and types, in any order; AURA_ERR_PLAN names the first that does not). A plan that fits but is
   wrong for the data costs size only: every value is still stored exactly.
   aura_file_plan / aura_plan_parse / aura_writer_plan allocate *plan, aura_plan_text allocates *text
   (NUL-terminated): release each with aura_free. */
AURA_API int aura_file_plan(const AuraFile *f, uint8_t **plan, int64_t *len);
/* The plan as text: a first line `aura-plan ...` with block rows, profile and the time column, then one line per
   stored column in stored order (`name: type kind=... pred=...(refs by name) ctx=... flags=... text=... pos=N`).
   Lines starting with '#' and empty lines are comments. aura_plan_parse accepts exactly what aura_plan_text writes
   (and comments); a text it cannot take is AURA_ERR_PLAN with the line and the reason in aura_last_error(). */
AURA_API int aura_plan_text(const uint8_t *plan, int64_t len, char **text);
/* The plan text the writer stored after the notes area (not NUL-terminated; empty in a file of the small profile):
   what aura_plan_text gives for aura_file_plan, as bytes a hex dump shows. A reader never parses it. */
AURA_API int aura_file_plan_text(const AuraFile *f, const char **text, int64_t *len);
AURA_API int aura_plan_parse(const char *text, uint8_t **plan, int64_t *len);
/* The plan a finished writer chose (what a later aura_file_plan of its file gives) */
AURA_API int aura_writer_plan(const AuraWriter *w, uint8_t **plan, int64_t *len);
/* What discovery found, for a person to read and reuse: the plan text of a finished writer, followed by comment
   lines: per column its predictor and context with its bytes per row on the planner's sample (with a relation or a
   context: what it saves against the column coded from its own history) and what it adds to a read (instructions
   per row from the planner's decode-work table). The text is a valid plan text. */
AURA_API int aura_writer_suggest(const AuraWriter *w, char **text);
AURA_API void aura_free(void *p);

/* ---- Parallel OHLCV bar synthesis (docs/ohlcv.md) --------------------------------------------------------
   Synthesizes OHLCV bars (ts, open, high, low, close, volume, count) directly from any trade/event file at
   any arbitrary timeframe, decoding and folding contiguous block ranges in parallel across Aura's worker
   pool with block-level time-window and `where` key-stats pruning. Does not modify the file format. */
typedef struct {
    const char          *ts_column;     /* time column name; NULL = the file's indexed time column */
    const char          *price_column;  /* price column name (required, non-NULL) */
    const char          *qty_column;    /* quantity/volume column name (NULL or "" = volume is all 0) */
    int64_t              interval;      /* bar width in the time column's unit (> 0); ignored if interval_text is set */
    const char          *interval_text; /* human duration e.g. "100ms", "1s", "5s", "1m", "7m", "4h", "1d", "1w" */
    const AuraValue     *start;         /* inclusive window start on the time column (NULL or AURA_V_NONE = open) */
    const AuraValue     *end;           /* inclusive window end on the time column (NULL or AURA_V_NONE = open) */
    const AuraPredicate *where;         /* optional row equality/membership filters (same rules as aura_read) */
    uint32_t             nwhere;
    uint32_t             out_flags;     /* 0 = double OHLCV; AURA_OUT_TICKS = int64 ticks when price (& qty) allow */
    int32_t              nthreads;      /* worker threads; 0 = automatic */
    uint8_t              verify_crc;    /* 1 = verify every decoded block's CRC-32 */
} AuraOhlcvOptions;

typedef struct {
    int64_t      bars;         /* number of output bars (ascending by ts) */
    int64_t      rows_scanned; /* matching valid trade rows folded into the bars */
    int64_t      interval;     /* resolved bar width in the time column's native unit */
    uint8_t      time_unit;    /* AURA_UNIT_* (0=s, 1=ms, 2=us, 3=ns, 4=days) */
    AuraLogical  ts_type;      /* logical type of the time column */
    uint8_t      is_ticks;     /* 1 = open..volume are int64_t ticks; 0 = double */
    uint8_t      price_scale;  /* decimal places of open/high/low/close when is_ticks == 1 (else 0) */
    uint8_t      qty_scale;    /* decimal places of volume when is_ticks == 1 (else 0) */
    int64_t     *ts;           /* bars: aligned bucket start timestamps (time column's native unit) */
    void        *open;         /* bars: double[bars] (is_ticks == 0) or int64_t[bars] (is_ticks == 1) */
    void        *high;
    void        *low;
    void        *close;
    void        *volume;
    int64_t     *count;        /* bars: number of trades folded into each bar */
} AuraOhlcv;

AURA_API int  aura_ohlcv(const AuraFile *f, const AuraOhlcvOptions *opt, AuraOhlcv **out);
AURA_API void aura_ohlcv_free(AuraOhlcv *r);
/* The most threads a call made on the calling thread uses where it chooses the number itself (nthreads 0, and the
   writer, which takes no number): n, or every CPU the process may run on with n <= 0 (the default). Other threads of
   the process keep theirs. Returns the number it replaces, for a caller that puts it back. Files do not depend on it. */
AURA_API int32_t aura_set_threads(int32_t n);
/* About how many bytes of text the writers and spilled readers (aura_file_spill) made on the calling thread hold in
   memory, 256 MiB with bytes <= 0 (the default): the values held for the plan, and those of a column's dictionary that
   a writer on a path keeps beside the journal it has of them. A block ends when its rows hold a quarter of it, so a
   file of long texts depends on the number. Returns the number it replaces, 0 for the default. */
AURA_API int64_t aura_set_text_memory(int64_t bytes);

/* Utility: CRC32 (zlib-compatible; PCLMUL, PMULL or CRC32 instructions where the variant has them) & error string */
AURA_API uint32_t    aura_crc32(const uint8_t *p, int64_t n, uint32_t seed);
AURA_API const char *aura_strerror(int err);
/* Instruction sets. One build holds every variant of its CPU family and uses the best the CPU has, or the one the
   AURA_ISA environment variable names (scalar, avx2, avx512 on x86-64; scalar, neon on arm64), chosen at the
   first call into the library. Every variant writes and reads the same bytes. An AURA_ISA value that is unknown
   or not available makes every file and writer open fail with AURA_ERR_ISA.
   aura_simd: the variant in use ("scalar", "avx2", "avx512", "neon", "neon+crc32+pmull", ...), or
   "invalid AURA_ISA". aura_isa_list: the variants this CPU and build can run, comma separated. */
AURA_API const char *aura_simd(void);
AURA_API const char *aura_isa_list(void);

#ifdef __cplusplus
}
#endif

#endif /* AURA_H */
