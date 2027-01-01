/* internal.h: what every module of the core shares: feature macros, system and SIMD headers, the instruction-set
   target attributes, constants, the types used by more than one module, and the declarations a module needs
   before the module that defines them. Included once, first, by the unity file csrc/aura.c. */
#ifndef AURA_CORE_INTERNAL_H
#define AURA_CORE_INTERNAL_H

#if defined(_WIN32)
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#ifndef _CRT_NONSTDC_NO_DEPRECATE
#define _CRT_NONSTDC_NO_DEPRECATE
#endif
#endif
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1 /* sysconf(_SC_NPROCESSORS_ONLN) is outside POSIX */
#endif

#include "../aura.h"
#include "os.h"

/* Instruction sets. One build holds every variant of its CPU family and picks one when the library is first
   used (isa_init): on x86-64 scalar, avx2 (AVX2 with BMI1/2, POPCNT, PCLMUL, SSE4.1 and FMA) and avx512 (avx2
   plus AVX512F/BW/DQ/VL/VBMI); on little-endian AArch64 scalar and neon (NEON is part of the base
   architecture), with the CRC32 and PMULL instructions where the CPU has them. The kernels of a variant carry
   target attributes, so a plain `cc -O2 csrc/aura.c` needs no -m flags. The best variant the CPU has is used;
   AURA_ISA=scalar|avx2|avx512|neon forces one, and a name that is unknown or that this CPU or build lacks makes
   every file and writer open fail with AURA_ERR_ISA. A variant never changes a byte or a decoded bit: every
   kernel must give exactly the result of the scalar C code (python/tests/test_isa.py). */
#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define AURA_X86 1
#define AURA_TGT_AVX2   __attribute__((target("avx2,bmi,bmi2,popcnt,pclmul,sse4.1,fma")))
/* The target of the second (AVX2) pass over the decode modules (csrc/aura.c, which spells the same set in its
   pragmas): no FMA, so nothing rounds differently from the baseline pass */
#define AURA_TGT_AVX2_PASS __attribute__((target("avx2,bmi,bmi2,popcnt")))
#define AURA_TGT_AVX512 __attribute__((target("avx512f,avx512bw,avx512dq,avx512vl,avx512vbmi,avx2,bmi,bmi2,popcnt," \
                                              "pclmul,sse4.1,fma")))
#elif (defined(__aarch64__) || defined(_M_ARM64)) && !defined(__ARM_BIG_ENDIAN)
#include <arm_neon.h>
#define AURA_ARM64 1
/* CRC32 and PMULL: compiled as they are where the compiler targets them (__ARM_FEATURE_CRC32, __ARM_FEATURE_AES,
   both on by default for Apple Silicon), else from functions with target attributes (gcc >= 10, clang >= 18).
   Either way they run only when the CPU reports them (getauxval on Linux, sysctlbyname on macOS). */
#if defined(__ARM_FEATURE_CRC32) || defined(__ARM_FEATURE_AES) || defined(__ARM_FEATURE_CRYPTO) || \
    (defined(__clang__) && __clang_major__ >= 18) || (!defined(__clang__) && defined(__GNUC__) && __GNUC__ >= 10)
#include <arm_acle.h>
#endif
#if defined(__ARM_FEATURE_CRC32)
#define AURA_CRC_FN
#elif (defined(__clang__) && __clang_major__ >= 18) || (!defined(__clang__) && defined(__GNUC__) && __GNUC__ >= 10)
#define AURA_CRC_FN __attribute__((target("+crc")))
#endif
#if defined(__ARM_FEATURE_AES) || defined(__ARM_FEATURE_CRYPTO)
#define AURA_PMULL_FN
#elif (defined(__clang__) && __clang_major__ >= 18) || (!defined(__clang__) && defined(__GNUC__) && __GNUC__ >= 10)
#define AURA_PMULL_FN __attribute__((target("+crypto")))
#endif
#if defined(__linux__)
#include <sys/auxv.h>
#elif defined(__APPLE__)
#include <sys/sysctl.h>
#endif
#endif

/* No fused multiply-add the source does not ask for: a contracted a * b + c rounds once instead of twice, and
   the FMA-enabled variants must compute exactly what the scalar code computes */
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#elif defined(__GNUC__)
#pragma GCC optimize("fp-contract=off")
#endif
#define IL_W       32
#define SHUF_TL    11
#define SHUF_TOT   (1u << SHUF_TL)
#define IL_LMIN    9
#define IL_LMAX    12
#define STATIC_L   15
#define STATIC_TOT (1u << STATIC_L)
#define CDE_COPY   8
#define CDE_SMAX   1024
#define NT_THRESH  (16LL << 20) /* Use non-temporal stores above 16 MB total output */

/* The exchange rate between size and decode work, the writer's one knob between the two (docs/SPEC.md 5.4): the bits
   per row that one instruction per row of decode work is worth. 0.02 by default: a number reference (25.3
   instructions per row on a read of the column alone, planner.c) costs half a bit per row, the charge the planner made
   by hand before. The small profile values size four times more. The planner charges its candidates at this rate
   (planner.c), and the lane coder its choice of rANS coder for a lane of more than 256 symbols (lane_encode.c). */
#define AURA_RATE_DEFAULT 0.02
#define AURA_RATE_SMALL   0.005
static inline double work_rate(int profile) { return profile == AURA_PROFILE_SMALL ? AURA_RATE_SMALL : AURA_RATE_DEFAULT; }

enum {
    L_EMPTY   = 0,
    L_CONST   = 1,
    L_SPARSE  = 2,
    L_BYTES16 = 3,
    L_RAW64   = 4, /* verbatim 64-bit items + optional special byte array (6.10) */
    L_CDE     = 5,
    L_RLE     = 6, /* runs: a value lane and a length lane, each of modes 0..5 (6.8) */
    L_SPLIT   = 7  /* IEEE bit patterns: a lane of the top bits, the low B bits packed raw (6.9) */
};

enum {
    CF_UNSIGNED = 0x01,
    CF_SENTINEL = 0x02,
    CF_DECIMAL  = 0x04,
    CF_SUB2     = 0x08,
    CF_COPY     = 0x10
};

enum {
    CODER_SHUF32 = 0,
    CODER_IL32   = 1,
    CODER_STATIC = 2
};

#define AURA_DEC_PLACES 0x80 /* in the width byte of a stored DECIMAL type: a places column, its type's scale follows (4.7) */

static const uint64_t P10U[20] = {
    1ULL, 10ULL, 100ULL, 1000ULL, 10000ULL, 100000ULL, 1000000ULL,
    10000000ULL, 100000000ULL, 1000000000ULL, 10000000000ULL,
    100000000000ULL, 1000000000000ULL, 10000000000000ULL,
    100000000000000ULL, 1000000000000000ULL, 10000000000000000ULL,
    100000000000000000ULL, 1000000000000000000ULL, 10000000000000000000ULL
};

static const double P10D[77] = {
    1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10,
    1e11, 1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22,
    1e23, 1e24, 1e25, 1e26, 1e27, 1e28, 1e29, 1e30, 1e31,
    1e32, 1e33, 1e34, 1e35, 1e36, 1e37, 1e38, 1e39, 1e40,
    1e41, 1e42, 1e43, 1e44, 1e45, 1e46, 1e47, 1e48, 1e49,
    1e50, 1e51, 1e52, 1e53, 1e54, 1e55, 1e56, 1e57, 1e58,
    1e59, 1e60, 1e61, 1e62, 1e63, 1e64, 1e65, 1e66, 1e67,
    1e68, 1e69, 1e70, 1e71, 1e72, 1e73, 1e74, 1e75, 1e76
};

#if defined(AURA_X86) || defined(AURA_ARM64)
/* Rounded-to-nearest IEEE-754 reciprocals 1 / 10^s for 0 <= s <= 18.
   Used with Markstein's exact 3-instruction FMA sequence (q0 = x * inv; rem = x - q0 * 10^s; q = q0 + rem * inv),
   which is bit-for-bit identical to x / 10^s for all integers |x| <= 2^53 and 0 <= s <= 18. */
static const double INV_P10D[19] = {
    1.0 / 1e0,  1.0 / 1e1,  1.0 / 1e2,  1.0 / 1e3,  1.0 / 1e4,
    1.0 / 1e5,  1.0 / 1e6,  1.0 / 1e7,  1.0 / 1e8,  1.0 / 1e9,
    1.0 / 1e10, 1.0 / 1e11, 1.0 / 1e12, 1.0 / 1e13, 1.0 / 1e14,
    1.0 / 1e15, 1.0 / 1e16, 1.0 / 1e17, 1.0 / 1e18
};
#endif
typedef struct {
    uint8_t *data;
    int64_t  len;
    int64_t  cap;
    int      err;
} BufW;

typedef struct {
    const uint8_t *p;
    const uint8_t *end;
    int            err;
} BufR;

/* LSB-first Bit Writer & Reader */
typedef struct {
    BufW    *w;
    uint64_t acc;
    int      n;
} BitW;

#if defined(AURA_X86)
static void il_lut_init(void);
#endif

/* Instruction-set variant in use (see the top of the file), chosen once by isa_init */
enum { ISA_SCALAR = 0, ISA_AVX2 = 1, ISA_AVX512 = 2, ISA_NEON = 3, ISA_COUNT = 4 };
static int g_arm_crc32 = 0, g_arm_pmull = 0; /* neon variant: the CPU has the CRC32 / PMULL instructions */
typedef struct {
    uint64_t key;
    uint32_t cnt;
    uint32_t sym;
} HistEnt;

typedef struct {
    HistEnt  *t;
    uint64_t  cap;
    uint64_t  mask;
    uint64_t  seed;
    uint32_t *slots;
    int64_t   nslots;
    int64_t   slotcap;
} HistHT;

/* Per-column encoding decisions discovered on the first block and reused on later blocks (outside PROFILE_SMALL) */
typedef struct {
    uint8_t lane_ready;
    uint8_t lane_mode;
    uint8_t use_copy;
    uint8_t use_dec; /* 2: too many escape classes with all decimal exponents: choose them per block */
    uint8_t shift_ready;
    int8_t  ref_shift;
} ColumnHint;
static int enc_lane_base(BufW *out_w, const int64_t *vals, const uint8_t *spec, int n_spec,
                         const uint8_t *ext, int nctx, int64_t n, int allow_copy, int profile, int level,
                         const ColumnHint *in_hint, ColumnHint *out_hint);

/* Decode length-prefixed integer/special lane into vals[0..n) and optional spec[0..n).
   Includes AVX2 16-wide VPSHUFB dictionary resolution fast path when symbols are hot!
   Accepts optional pre-allocated sym_scratch (size >= n + IL_W) to avoid per-lane malloc/mmap.
   Sets *out_is_const = 1 if lane was L_CONST (allowing SIMD ramp fast path on OP_STEP!). */

/* out_is_f64 of AuraColOut: bits 0..4 ask for doubles (AURA_OUT_F64 = 0x01), bit 5 (OUT_NARROW, internal to
   read_surface.c) emits directly in the column's 1/2/4-byte logical width (or 4-byte float32 with AURA_OUT_F64),
   and bits 6..7 ask for bitmaps (AURA_OUT_BITMAP_VALS, AURA_OUT_BITMAP_NULLS). */
#define OUT_F64_BITS 0x1Fu
#define OUT_NARROW   0x20u
#define OUT_BITMAPS  (AURA_OUT_BITMAP_VALS | AURA_OUT_BITMAP_NULLS)
/* Internal-only AuraReadOptions.out_flags bit(s), stripped at public API boundaries:
   AURA_OUT_TEXT_IDS_ONLY emits int32 dict ids for dictionary STR/SIDE columns without copying the dictionary
   (used by RowFilter, which already pre-built P->lut from aura_file_str_dict). */
#define AURA_OUT_TEXT_IDS_ONLY 0x10000000u
#define AURA_OUT_INTERNAL_MASK AURA_OUT_TEXT_IDS_ONLY
#define MAX_STATE_COLS 8

/* Per-thread reusable write-path scratch arena (eliminates per-block/per-lane malloc/free and 4 MiB mmap churn) */
typedef struct {
    /* block_encode buffers (guarded by block_busy) */
    int       block_busy;
    int64_t  *res_buf;
    uint8_t  *spc_buf;
    uint8_t  *ctx_buf;
    int64_t   row_cap;
    int64_t  *col_slab;
    int64_t   col_slab_cap;
    int64_t  *lvl;
    int64_t  *res2;
    int64_t  *res3;
    int64_t   book_row_cap;
    int64_t  *tab;
    int64_t   tab_cap;
    int64_t  *bk_cur;
    int64_t  *bk_prv;
    int64_t   bk_cells_cap;
    uint32_t *stamp;
    int64_t   stamp_cap;
    int64_t  *state_res[MAX_STATE_COLS];
    uint8_t  *state_spc[MAX_STATE_COLS];
    int64_t   state_cap[MAX_STATE_COLS];
    BufW      lane2, lane3, b16w;
    int64_t  *book_gap;
    int64_t   book_gap_cap;
    void     *book_pairs_a;
    void     *book_pairs_b;
    uint32_t *book_rank;
    int64_t   book_u_cap;
    /* lane_encode buffers (guarded by lane_busy for recursive L_RLE/L_SPLIT sub-lanes) */
    int       lane_busy;
    BufW      lane_lw;
    BufW      lane_raw;
    int64_t  *lane_x;
    int16_t  *lane_dist;
    uint16_t *lane_sym;
    uint16_t *lane_hsym;
    uint16_t *lane_csym;
    int64_t   lane_cap;
    int16_t  *lane_cls_map;
    HistHT    ht;
    /* rANS encoder buffers (guarded by rans_busy) */
    int       rans_busy;
    uint16_t *rans_wb[4];
    int64_t   rans_wb_cap;
    uint8_t  *rans_sbuf;
    int64_t   rans_sbuf_cap;
} EncodeScratch;

/* Order books (docs/SPEC.md 7): the price level numbers of a block. Group g's levels are the numbers
   off[g] .. off[g] + cnt[g] - 1, in ascending price order, and the groups follow one another, so the two sides of
   a book never share a number; T is the size of the block's level table. */
typedef struct {
    int64_t off[AURA_MAX_GROUPS], cnt[AURA_MAX_GROUPS];
    int64_t T;
    int     mode;  /* level coding of the block: 2 (lead) or 3 (previous run) */
    int     wide;  /* 32-bit level numbers (T > 65536), else 16-bit */
} LevelLayout;

/* The writer's book between blocks: per group the resting levels in ascending price order, S values each */
typedef struct {
    int64_t *px[AURA_MAX_GROUPS];
    int64_t *val[AURA_MAX_GROUPS];  /* level j: val[g][j * S + sc] */
    int64_t  n[AURA_MAX_GROUPS], cap[AURA_MAX_GROUPS];
} WBook;

/* Both text builders work in chunks of TEXT_CHUNK rows on the decoder pool: the bytes of every chunk
   (validating dictionary ids), then where each chunk starts, then the offsets and bytes of every chunk */
/* Reusable block buffer for pick_worker (read_row_list) */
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


/* How the stored int64 values of a time column compare (container.c). Float orders treat +0.0 and -0.0 as equal. */
enum {
    AURA_ORDER_AUTO   = 0, /* from the column (docs/SPEC.md 1.3) */
    AURA_ORDER_INT64  = 1, /* signed integers (ticks) */
    AURA_ORDER_UINT64 = 2, /* unsigned 64-bit integers stored as their bits */
    AURA_ORDER_F64    = 3, /* IEEE-754 double bit patterns */
    AURA_ORDER_F32    = 4, /* float32 bit patterns, 0 .. 2^32 - 1 */
    AURA_ORDER_F16    = 5  /* float16 bit patterns, 0 .. 2^16 - 1 */
};

#define POOL_MIN_WORK_BYTES (256LL << 10) /* waking sleeping worker threads costs ~30-80 us; keep small jobs inline */
static void run_pool_job(void *(*worker)(void *), void *arg, int64_t nitems, int32_t nthreads);
static void run_pool_job_work(void *(*worker)(void *), void *arg, int64_t nitems, int64_t work_bytes,
                              int64_t min_per_thread, int32_t nthreads);

/* ---- Reference shift (docs/SPEC.md 5.1) ------------------------------------------------------------------
   Columns are related up to a power of ten more often than not: a notional is price * size at whatever tick
   sizes the venue uses, one timestamp is in ms and the next in us, a bid has 2 decimals and the ask 4. Every
   predictor that combines reference values therefore moves them into the column's units by a per-block decimal
   shift k first: the reference is multiplied by 10^k (k > 0, wrapping) or divided by 10^-k with rounding half
   away from zero (k < 0); a PRODUCT shifts its single rounding instead. k = 0 is the plain predictor. */
#define AURA_MAX_REF_SHIFT 18

/* ---- Float expressions (FLOAT_EXPR; docs/SPEC.md 5.1) ----------------------------------------------------
   Derived metrics are often an elementary function of other columns to the last bit or two: a ratio of two
   volumes, a share, a percentage change. The predictor evaluates one of 12 expressions in double (narrowed
   to float for a float32 column) and stores the distance to the actual value in ULPs: ord() maps IEEE bit
   patterns to integers in numeric order, so ord(x) - ord(pred) is exact for every pattern (signs, zeros,
   infinities, NaN payloads). A NaN prediction counts as 0.0 so every platform predicts the same bits. */
#define FEXPR_KERNELS 12

/* ---- Unified relationship discovery ---------------------------------------------------------------
   Every column gets the same candidates and the same rule, whatever it is called:
   - its own history: RAW, STEP, GRID (FLIP for flags);
   - every earlier column on its axis as a reference: DIFF, DIFF_PREV, and SIGNED_STEP when that column
     holds only 0 and 1;
   - pairs of the best references: CLAMP_HI, CLAMP_LO; pairs of earlier decimal columns: PRODUCT (screened
     on the first rows: the product must land within 1/16 of the value on 3 rows in 4);
   - for the winner, every context mode against every earlier column.
   The order-0 estimate (score_residuals) ranks the candidates, the real lane coder (enc_lane_int) prices
   the best few, and a candidate replaces the current choice only when it is at least 1% smaller, trying
   simpler predictors first. Column names play no part. */
static void build_column_ctx(const AuraSchema *s, uint32_t column_idx, int64_t n_parent, int64_t n_child,
                           int64_t *const *col_i64, int64_t *const *group_counts,
                           int snap_column, uint8_t *out_ctx, int *out_nctx);

/* ---- Level coding mode 3 (7.5) ------------------------------------------------------------------------
   The first level number of a group's run against the group's lead, as mode 2; each later one against the
   nearest level number strictly beyond the row before it among the rows of the same group in the block's previous
   message that had any. A snapshot that lists the levels it listed before then costs residual 0 per level. */
typedef struct {
    const int64_t *r;    /* the previous run's level numbers, in the group's direction (falling if dir < 0) */
    int64_t        n;
    int64_t        j;    /* first index of r strictly beyond the last q */
    int64_t        lastq;
    int            dir, started;
    int64_t       *tmp;  /* a sorted copy when the previous run was not in the group's direction */
    int64_t        tcap;
} PrevWalk;

/* Reader state of mode 3 across a block: per group its lead level and where its previous run is */
typedef struct {
    int64_t  lead[AURA_MAX_GROUPS], prev_pos[AURA_MAX_GROUPS], prev_cnt[AURA_MAX_GROUPS];
    uint8_t  known[AURA_MAX_GROUPS], rsorted[AURA_MAX_GROUPS], rstrict[AURA_MAX_GROUPS];
    PrevWalk w;
} PrevState;

/* Decode one block:
   - Supports arbitrary column projection via `exec_mask` & `want_mask` (`skip_lane` on unset bits!)
   - Supports optional materialized `depth_k > 0` top-K L2 orderbook view emission per parent message! */
/* aura_file_read_replay: the arrays of every block of the read (book_replay writes block ws->cur_block) */
typedef struct ReplayOutT {
    AuraReplayBlock *blk;
    void           **mem;        /* per block: the one allocation that holds its arrays */
    int64_t         *group_rows; /* rows of every group of the read */
    int              nv;         /* values of the arrays (1: the first STATE column only) */
    uint8_t          vsc[MAX_STATE_COLS]; /* the STATE column (by its order among them) of every value; vsc[0] = 0 */
} ReplayOutT;

typedef struct {
    int32_t  depth_k;
    int      as_float;
    int64_t *out_ts;
    uint8_t *out_ts_nulls;
    void    *bid_px;
    void    *bid_qty;
    void    *ask_px;
    void    *ask_qty;
    ReplayOutT *replay;          /* aura_file_read_replay, else NULL */
} DepthSink;

/* Combined epoch-tagged direct & hash slots for KEY_STEP / KEY_STATE decode (predictors.c) */
typedef struct { uint32_t epoch; uint32_t pad; int64_t curr; } KeyDirStep;
typedef struct { uint32_t epoch; uint32_t pad; int64_t curr, prev; } KeyDirState;
typedef struct { int64_t key, curr; uint32_t epoch; uint32_t pad; } KeyStepHTSlot;
typedef struct { int64_t key, curr, prev; uint32_t epoch; uint32_t pad; } KeyStateHTSlot;

/* Persistent per-worker L2-resident scratch arena (eliminates malloc/free/mmap/munmap per block!) */
typedef struct {
    uint16_t *sym_buf;
    uint16_t *csym_buf;
    int64_t   sym_cap;
    int64_t  *res_buf;
    uint8_t  *spc_buf;
    uint8_t  *ctx_buf;
    int64_t   row_cap;
    int64_t  *rle_buf;
    int64_t   rle_cap;
    KeyDirStep     *key_dir_step;
    uint64_t        key_dir_step_cap;
    uint32_t        key_dir_step_epoch;
    KeyDirState    *key_dir_state;
    uint64_t        key_dir_state_cap;
    uint32_t        key_dir_state_epoch;
    KeyStepHTSlot  *key_ht_step;
    uint64_t        key_ht_step_cap;
    uint32_t        key_ht_step_epoch;
    KeyStateHTSlot *key_ht_state;
    uint64_t        key_ht_state_cap;
    uint32_t        key_ht_state_epoch;
    uint64_t        key_hash_seed;
    int64_t  *ladder_res;
    int64_t   ladder_cap;
    int64_t  *state_res[MAX_STATE_COLS];
    uint8_t  *state_spc[MAX_STATE_COLS];
    int64_t   state_cap[MAX_STATE_COLS];
    int64_t  *gc_buf[AURA_MAX_GROUPS];
    int64_t   gc_cap;
    int64_t  *col_buf[AURA_MAX_COLUMNS];
    int64_t   col_cap[AURA_MAX_COLUMNS];
    uint8_t  *null_buf[AURA_MAX_COLUMNS];
    int64_t   null_cap[AURA_MAX_COLUMNS];
    int64_t  *exc_buf; /* exceptions of the column being decoded: rows, then deltas [, high words] */
    int64_t   exc_cap;
    int64_t   exc_n;
    AuraSchema *bschema;  /* the block's schema of a file with places columns: their scale is the block's (4.7) */
    int64_t  *column_bytes; /* when set: add the stored size of every skipped column ([num_columns] = block overhead) */
    /* the book of the block being decoded (book_replay.c) */
    int64_t  *lvl_tab;    /* the level table: T prices */
    int64_t   tab_cap;
    double   *lvl_tab_f64; /* level table converted to double once per block for direct float64 price gather */
    int64_t   tab_f64_cap;
    int64_t  *lvl64;      /* level numbers of the rows, rebuilt from the level lane */
    int64_t   lvl64_cap;
    void     *lvl_idx;    /* the same, narrowed to 16 or 32 bits after validation */
    uint8_t  *lvl_grp;    /* the group of every row (book_lvl_check) */
    int64_t   idx_cap;    /* bytes */
    int64_t  *bk_val;     /* per state column sc: current values at bk_val + 2 * sc * T, previous at + (2 * sc + 1) * T */
    int64_t   bk_cap;
    uint32_t *bk_stamp;   /* per level: the last message (+1) that listed it, in a block with snapshot messages */
    int64_t   stamp_cap;
    uint32_t *bk_rest;    /* ... a list holding every resting level (T + rows) */
    uint32_t *bk_clr;     /* ... the levels its snapshot messages cleared: (message, level) pairs */
    int64_t   rest_cap;   /* entries of bk_rest; bk_clr has twice as many */
    int64_t  *bk_view;    /* the depth view's book: T + 1 sizes by level number; a replay read with several values:
                             their starting books after it */
    int64_t   view_cap;
    int64_t  *msg_rows;   /* rows of every message of the block (all groups) */
    int64_t   mrows_cap;
    uint32_t *sz32;       /* the rows' sizes narrowed to 32 bits (the depth-1 view on the replay arrays) */
    int64_t   sz32_cap;
    int64_t   cur_block;  /* the block being decoded, counted from the read's first block (aura_file_read_replay) */
    int       scan;       /* aura_repair: the block's length is not known; decode_block gives it in scan_len instead
                             of refusing bytes after the block */
    int64_t   scan_len;
} WorkerScratch;
typedef struct {
    char    *key;
    uint8_t *val;
    uint32_t len;
} MetaKV;

/* ---- String dictionaries ------------------------------------------------------------------------
   Layout of one STR column's dictionary record in the dictionary section (docs/SPEC.md 2.2):
     uv count | uv total_bytes | uv body_len | body | u32 rec_crc32 (CRC-32 of everything before it)
     body = chunks, each: uv n (1..DICT_CHUNK_MAX) | u8 byte_mode (0/1, Format 1.1: 2) |
                          lane prefix_len[n] | lane len_delta[n] | lane suffix_bytes[sum of suffix lengths]
                          (byte_mode 2: prefix_len all 0, and the chunk's bytes as LZ sequences instead of the
                          suffix lane: uv nseq | lane ll[nseq + 1] | lane ml[nseq] | lane of[nseq] | lane lit)
   Entries are front-coded against the previous entry of the same chunk (the first one against "");
   wdict_encode below defines the lanes. */

#define DICT_CHUNK_MAX   65536          /* entries per chunk */
#define DICT_MIN_CHUNK   8              /* smallest possible chunk: uv n + mode + three 2-byte lanes */
#define DICT_SLACK       (1ULL << 26)   /* decoder memory bound: total_bytes + 8 * count <= */
#define DICT_RATIO       4096ULL        /*   DICT_SLACK + DICT_RATIO * body_len */
#define DICT_LZ_MIN      4              /* byte_mode 2: the shortest match (shorter ones cost more than literals) */
#define ATTACH_CHUNK_MAX 65536          /* raw bytes per AURA_ATTACH_RANS chunk */
#define AURA_TRAILER_LEN 32
/* the plan text and the header start after the prefix and the notes area (docs/SPEC.md 3) */
#define AURA_HEADER_OFFSET (AURA_NOTES_OFFSET + AURA_NOTES_BYTES)
/* Format 1.1: the hold byte of a column description (3.3) with this bit is a column declared not null */
#define AURA_HOLD_NOT_NULL 0x80
#define AURA_MIN_FILE    (AURA_HEADER_OFFSET + AURA_TRAILER_LEN)

/* Reader side: located at open, decoded lazily by file_dict_load */
typedef struct {
    const uint8_t *rec;       /* record start */
    int64_t        rec_len;   /* bytes covered by rec_crc */
    const uint8_t *body;
    int64_t        body_len;
    int64_t        count;
    int64_t        total;
    uint32_t       rec_crc;
    int            state;     /* 0 = not decoded, 1 = ready, 2 = decoding, < 0 = sticky error code (atomic) */
    int64_t       *offs;
    uint8_t       *bytes;
    uint8_t        scratch;   /* bytes is a scratch file's mapping of total bytes (aura_file_spill), not memory */
    uint8_t        lz_ok;     /* the file is of version >= 12: its chunks may use byte_mode 2 (LZ, Format 1.1) */
} RDict;

/* Format 1.2 per-block key statistics (docs/SPEC.md 3.7): exact sorted set of <= AURA_KEY_SET_MAX distinct non-null
   values, or inclusive [lo, hi] range (stored as raw uint64_t bits of int64/uint64/dict-id), plus has_null. */
typedef struct {
    uint8_t  has_null;
    uint8_t  is_range;    /* 0 = sorted set in key_set_vals[set_off .. set_off + count), 1 = [lo, hi] range */
    uint8_t  count;       /* 0 .. AURA_KEY_SET_MAX when !is_range */
    uint64_t lo, hi;      /* inclusive bounds when is_range (also set to vals[0], vals[count-1] when count > 0) */
    uint64_t set_off;     /* starting index in key_set_vals when !is_range && count > 0 */
} KeyBlkStat;

typedef struct {
    uint8_t  has_null;
    uint8_t  is_range;
    uint8_t  count;
    uint64_t vals[AURA_KEY_SET_MAX]; /* !is_range: sorted vals[0..count); is_range: vals[0]=min, vals[1]=max */
} KeyStatTmp;

struct AuraFile {
    const uint8_t *data;
    int64_t        len;
    int            is_mmap;
    uint8_t        version;    /* the prefix's version byte: AURA_VERSION .. AURA_VERSION_MAX */
    AuraSchema     schema;
    AuraMask      *deps_mask;  /* num_columns entries each (the file's own column count, not the build's limit) */
    AuraBlockInfo *blocks;
    int64_t        nblocks;
    int64_t        tot_parent;
    int64_t        tot_child;
    MetaKV         meta[AURA_MAX_META];
    uint32_t       nmeta;
    int64_t       *str_count;
    RDict         *dicts;
    aura_mutex_t   dict_mu;
    aura_cond_t    dict_cv;
    char          *spill_beside; /* aura_file_spill: a dictionary of more than spill_over bytes goes to a scratch file */
    int64_t        spill_over;
    AuraDerived   *derived;    /* schema.num_derived columns rebuilt from the book (docs/SPEC.md 7.9) */
    const uint8_t *plan_text;  /* the plan text stored after the notes area (5.5); may be empty */
    int64_t        plan_text_len;
    AuraAttachmentInfo *attachments; /* optional named attachments (docs/SPEC.md 3.8); NULL when none */
    uint32_t            nattachments;
    /* Format 1.2 per-block key statistics (nblocks * nkey_cols entries when nkey_cols > 0) */
    uint32_t            nkey_cols;
    uint32_t            key_cols[AURA_MAX_KEY_COLS];
    int8_t              key_slot[AURA_MAX_COLUMNS];
    KeyBlkStat         *key_stats;
    uint64_t           *key_set_vals;
    uint64_t            key_set_len;
};

/* The typed writer (typed_writer.c) in front of an AuraWriter: aura_writer_finish plans and codes the rows it
   still holds, aura_writer_close frees it */
typedef struct TypedIn TypedIn;
static int  typed_finish(AuraWriter *w);
static int  typed_update_meta(AuraWriter *w, const char *key, const uint8_t *val, uint32_t len);
static int  typed_is_book(const TypedIn *t);
static void typed_free(TypedIn *t);
/* The text of the last failure on this thread (aura_last_error, typed_writer.c): sets it, returns rc */
static int  terr(int rc, const char *fmt, ...);
static int64_t utf8_bad(const uint8_t *s, int64_t n);

/* Saved plans and the notes area (plan.c, after the reader; the writer calls these) */
typedef struct {
    double own_bytes;    /* lane bytes of the column on the planner's sample, coded from its own history (the best of
                            RAW, STEP / FLIP, GRID, no context); < 0: the planner did not price the column */
    double plan_bytes;   /* ... with the predictor and context the planner chose */
    int64_t rows;        /* rows of that sample */
} PlanGain;
static void plan_text_write(const AuraSchema *s, const AuraDerived *derived, BufW *out);
static int  plan_bytes_read(const uint8_t *plan, int64_t len, AuraSchema **s, AuraDerived **derived);
static const char *description_check(const char *d);
static void notes_build(uint8_t *out, int version, const AuraSchema *s, const AuraBlockInfo *blocks, int64_t nblocks,
                        int64_t rows, int64_t level_rows, const char *description, const char *book_note);

/* The row filter of a read (row_filter.c, after read_surface.c, which runs it) */
typedef struct RowFilter RowFilter;
static int  filter_open(const AuraFile *f, const AuraReadOptions *o, RowFilter **out);
static void filter_set_nthreads(RowFilter *F, int32_t nthreads);
static int  filter_is_empty(const RowFilter *F);
static int  filter_is_all(const RowFilter *F);
static int  filter_block_may_match(const RowFilter *F, int64_t b);
static int  cmp_i64(const void *a, const void *b);
static int  filter_rows(RowFilter *F, int64_t lo, int64_t hi, const uint8_t *blk_allow, uint8_t **mask, int64_t *n,
                        int64_t *kept);
static int  filter_read_streaming(const AuraFile *f, const AuraReadOptions *opt, AuraResult **out);
static int  filter_scan_block(const AuraScan *s, int64_t b, AuraResult **out);
static void filter_free(RowFilter *F);

#endif /* AURA_CORE_INTERNAL_H */
