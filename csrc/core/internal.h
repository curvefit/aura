/* internal.h: what every module of the core shares: feature macros, system and SIMD headers, the instruction-set
   target attributes, constants, the types used by more than one module, and the declarations a module needs
   before the module that defines them. Included once, first, by the unity file csrc/aura.c. */
#ifndef AURA_CORE_INTERNAL_H
#define AURA_CORE_INTERNAL_H

#define _POSIX_C_SOURCE 200809L
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1 /* sysconf(_SC_NPROCESSORS_ONLN) is outside POSIX */
#endif

#include "../aura.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

/* Instruction sets. One build holds every variant of its CPU family and picks one when the library is first
   used (isa_init): on x86-64 scalar, avx2 (AVX2 with BMI1/2, POPCNT, PCLMUL, SSE4.1 and FMA) and avx512 (avx2
   plus AVX512F/BW/DQ/VL/VBMI); on little-endian AArch64 scalar and neon (NEON is part of the base
   architecture), with the CRC32 and PMULL instructions where the CPU has them. The kernels of a variant carry
   target attributes, so a plain `cc -O2 csrc/aura.c` needs no -m flags. The best variant the CPU has is used;
   AURA_ISA=scalar|avx2|avx512|neon forces one, and a name that is unknown or that this CPU or build lacks makes
   every file and writer open fail with AURA_ERR_ISA. A variant never changes a byte or a decoded bit: every
   kernel must give exactly the result of the scalar C code (python/tests/test_isa.py). */
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define AURA_X86 1
#define AURA_TGT_AVX2   __attribute__((target("avx2,bmi,bmi2,popcnt,pclmul,sse4.1,fma")))
/* The target of the second (AVX2) pass over the decode modules (csrc/aura.c, which spells the same set in its
   pragmas): no FMA, so nothing rounds differently from the baseline pass */
#define AURA_TGT_AVX2_PASS __attribute__((target("avx2,bmi,bmi2,popcnt")))
#define AURA_TGT_AVX512 __attribute__((target("avx512f,avx512bw,avx512dq,avx512vl,avx512vbmi,avx2,bmi,bmi2,popcnt," \
                                              "pclmul,sse4.1,fma")))
#elif defined(__aarch64__) && !defined(__ARM_BIG_ENDIAN)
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
#ifndef LADDER_LEAD_FACTOR
#define LADDER_LEAD_FACTOR 1.25 /* AURA_LADDER_LEAD_AUTO: mode 2 while its price residuals cost at most this many
                                   times those of the better book mode (estimate of encode_block) */
#endif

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

static const uint64_t P10U[20] = {
    1ULL, 10ULL, 100ULL, 1000ULL, 10000ULL, 100000ULL, 1000000ULL,
    10000000ULL, 100000000ULL, 1000000000ULL, 10000000000ULL,
    100000000000ULL, 1000000000000ULL, 10000000000000ULL,
    100000000000000ULL, 1000000000000000ULL, 10000000000000000ULL,
    100000000000000000ULL, 1000000000000000000ULL, 10000000000000000000ULL
};

static const double P10D[23] = {
    1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10,
    1e11, 1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22
};

#if defined(AURA_X86)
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
    uint32_t *slots;
    int64_t   nslots;
    int64_t   slotcap;
} HistHT;

/* Per-column encoding decisions discovered on the first block and reused on later blocks (outside PROFILE_SMALL) */
typedef struct {
    uint8_t lane_ready;
    uint8_t lane_mode;
    uint8_t use_copy;
    uint8_t use_dec;
    uint8_t shift_ready;
    int8_t  ref_shift;
    uint8_t ladder_mode;
    uint8_t ladder_used; /* bit m: a block written so far uses ladder mode m (the writer's prefix flags of modes 2, 3) */
    uint8_t ladder_deny; /* bit m: no later block may use ladder mode m (2, 3): the header is out without its flag */
} ColumnHint;
static int enc_lane_base(BufW *out_w, const int64_t *vals, const uint8_t *spec, int n_spec,
                         const uint8_t *ext, int nctx, int64_t n, int allow_copy, int profile, int level,
                         const ColumnHint *in_hint, ColumnHint *out_hint);

/* Decode length-prefixed integer/special lane into vals[0..n) and optional spec[0..n).
   Includes AVX2 16-wide VPSHUFB dictionary resolution fast path when symbols are hot!
   Accepts optional pre-allocated sym_scratch (size >= n + IL_W) to avoid per-lane malloc/mmap.
   Sets *out_is_const = 1 if lane was L_CONST (allowing SIMD ramp fast path on OP_STEP!). */

/* out_is_f64 of AuraColOut: any of its low six bits asks for doubles (it was a 0 / 1 flag), the top two
   for bitmaps (AURA_OUT_BITMAP_VALS, AURA_OUT_BITMAP_NULLS) */
#define OUT_F64_BITS 0x3Fu
#define OUT_BITMAPS  (AURA_OUT_BITMAP_VALS | AURA_OUT_BITMAP_NULLS)
#define MAX_STATE_COLS 8

typedef struct {
    int64_t  key;
    uint8_t  group;
    uint8_t  used;
    uint16_t _pad;
    uint32_t gen;
    uint32_t live_pos;  /* 1 + index in BookHT.live while the level rests (curr[0] > 0), else 0 */
    uint32_t _pad2;
    int64_t  curr[MAX_STATE_COLS];
    int64_t  prev[MAX_STATE_COLS];
} BookEnt;

typedef struct {
    BookEnt  *t;
    uint64_t  cap;
    uint64_t  mask;
    uint32_t *slots;    /* table index of every entry ever inserted (dead ones keep `prev` for the block) */
    int64_t   nslots;
    int64_t   slotcap;
    uint32_t *live;     /* table index of every resting level; all whole-book passes walk this, so their
                           cost follows the size of the book rather than every price ever seen */
    int64_t   nlive;
    uint32_t  gen;
    /* Live BBO + 256-tick occupancy bitmap for group 0 (bids, descending) & group 1 (asks, ascending) */
    uint8_t   has_best[2];
    int64_t   best_px[2];
    uint64_t  bbo_bits[2][4];
    int64_t   prev_lead_px[AURA_MAX_GROUPS];
    uint8_t   has_lead_px[AURA_MAX_GROUPS];
} BookHT;

/* Both text builders work in chunks of TEXT_CHUNK rows on the decoder pool: the bytes of every chunk
   (validating dictionary ids), then where each chunk starts, then the offsets and bytes of every chunk */
static void run_pool_job(void *(*worker)(void *), void *arg, int64_t nitems, int32_t nthreads);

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

/* ---- Ladder mode 3 (7.5) ------------------------------------------------------------------------------
   The first price of a group's run against the group's lead price, as mode 2; each later price against the
   nearest price strictly beyond the row before it among the rows of the same group in the block's previous
   message that had any (the walk of mode 1, over that message's own level list instead of the book). Prices
   then decode from the price lane and the group counts alone, and a snapshot that lists the levels it listed
   before costs residual 0 per level, as in mode 1. */
typedef struct {
    const int64_t *r;    /* the previous run's prices, in the group's direction (falling if dir < 0) */
    int64_t        n;
    int64_t        j;    /* first index of r strictly beyond the last q */
    int64_t        lastq;
    int            dir, started;
    int64_t       *tmp;  /* a sorted copy when the previous run was not in the group's direction */
    int64_t        tcap;
} PrevWalk;

/* Reader state of mode 3 across a block: per group its lead price and where its previous run is */
typedef struct {
    int64_t  lead[AURA_MAX_GROUPS], prev_pos[AURA_MAX_GROUPS], prev_cnt[AURA_MAX_GROUPS];
    uint8_t  has[AURA_MAX_GROUPS], known[AURA_MAX_GROUPS], rsorted[AURA_MAX_GROUPS], rstrict[AURA_MAX_GROUPS];
    PrevWalk w;
} PrevState;

/* Decode one block:
   - Supports arbitrary column projection via `exec_mask` & `want_mask` (`skip_lane` on unset bits!)
   - Supports optional materialized `depth_k > 0` top-K L2 orderbook view emission per parent message! */
typedef struct {
    int32_t  depth_k;
    int      as_float;
    int64_t *out_ts;
    uint8_t *out_ts_nulls;
    void    *bid_px;
    void    *bid_qty;
    void    *ask_px;
    void    *ask_qty;
    /* aura_file_read_wide: level column i goes to wide_out[i][column][message] (NULL: not wanted) */
    int32_t   wide_cols[2];
    void    **wide_out[AURA_MAX_COLUMNS];
    uint8_t **wide_absent[AURA_MAX_COLUMNS];
    uint8_t   wide_f64[AURA_MAX_COLUMNS];
} DepthSink;

/* Persistent per-worker L2-resident scratch arena (eliminates malloc/free/mmap/munmap per block!) */
typedef struct {
    BookHT    bht;
    uint16_t *sym_buf;
    uint16_t *csym_buf;
    int64_t   sym_cap;
    int64_t  *res_buf;
    uint8_t  *spc_buf;
    uint8_t  *ctx_buf;
    int64_t   row_cap;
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
    int64_t  *exc_buf[AURA_MAX_COLUMNS]; /* exceptions of the block being decoded: rows, then deltas */
    int64_t   exc_cap[AURA_MAX_COLUMNS];
    int64_t   exc_n[AURA_MAX_COLUMNS];
    int64_t  *column_bytes; /* when set: add the stored size of every skipped column ([num_columns] = block overhead) */
    int64_t  *snap_buf;   /* snap_replay: the resting levels of both sides, two generations (SnapSide) */
    int64_t   snap_cap;   /* levels per array */
    int64_t  *seed_buf;   /* parsed book seed: per group its keys, then its values of each state column */
    int64_t   seed_cap;
    int64_t   seed_off[AURA_MAX_GROUPS];
    int64_t   seed_cnt[AURA_MAX_GROUPS];
    int64_t  *dense_buf;  /* direct-indexed book (dense_replay): per group curr and prev of each state column */
    int64_t   dense_cap;
    uint64_t *occ_buf;    /* dense_replay with a depth view: which levels of groups 0 and 1 rest (curr[0] > 0) */
    void     *flat_buf;   /* flat_replay: the book of the block (FlatBook) */
    size_t    flat_cap;
    int64_t   occ_cap;
    uint8_t  *grp_buf;    /* dense_replay: the group of every child row */
    int64_t   grp_cap;
} WorkerScratch;
typedef struct {
    char    *key;
    uint8_t *val;
    uint32_t len;
} MetaKV;

/* ---- String dictionaries ------------------------------------------------------------------------
   Layout of one STR column's dictionary record in the dictionary section (docs/SPEC.md 2.2):
     uv count | uv total_bytes | uv body_len | body | u32 rec_crc32 (CRC-32 of everything before it)
     body = chunks, each: uv n (1..DICT_CHUNK_MAX) | u8 byte_mode (0/1) |
                          lane prefix_len[n] | lane len_delta[n] | lane suffix_bytes[sum of suffix lengths]
   Entries are front-coded against the previous entry of the same chunk (the first one against "");
   wdict_encode below defines the lanes. */

#define DICT_CHUNK_MAX   65536          /* entries per chunk */
#define DICT_MIN_CHUNK   8              /* smallest possible chunk: uv n + mode + three 2-byte lanes */
#define DICT_SLACK       (1ULL << 26)   /* decoder memory bound: total_bytes + 8 * count <= */
#define DICT_RATIO       4096ULL        /*   DICT_SLACK + DICT_RATIO * body_len */
#define AURA_TRAILER_LEN 32
#define AURA_MIN_FILE    (16 + AURA_TRAILER_LEN)

/* Reader side: located at open, decoded lazily by file_dict_load */
typedef struct {
    const uint8_t *rec;       /* record start */
    int64_t        rec_len;   /* bytes covered by rec_crc */
    const uint8_t *body;
    int64_t        body_len;
    int64_t        count;
    int64_t        total;
    uint32_t       rec_crc;
    int            state;     /* 0 = not decoded, 1 = ready, < 0 = sticky error code (atomic) */
    int64_t       *offs;
    uint8_t       *bytes;
} RDict;

struct AuraFile {
    const uint8_t *data;
    int64_t        len;
    int            is_mmap;
    AuraSchema     schema;
    AuraMask       deps_mask[AURA_MAX_COLUMNS];
    AuraBlockInfo *blocks;
    int64_t        nblocks;
    int64_t        tot_parent;
    int64_t        tot_child;
    MetaKV         meta[AURA_MAX_META];
    uint32_t       nmeta;
    int64_t        str_count[AURA_MAX_COLUMNS];
    RDict          dicts[AURA_MAX_COLUMNS];
    pthread_mutex_t dict_mu;
};

static void run_pool_job(void *(*worker)(void *), void *arg, int64_t nitems, int32_t nthreads);

/* The typed writer (typed_writer.c) in front of an AuraWriter: aura_writer_finish plans and codes the rows it
   still holds, aura_writer_close frees it */
typedef struct TypedIn TypedIn;
static int  typed_finish(AuraWriter *w);
static void typed_free(TypedIn *t);

#endif /* AURA_CORE_INTERNAL_H */
