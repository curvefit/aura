/* Aura (.aura, format version 2) core
   - Two-axis relational model (Parent + optional Child groups)
   - Causal Column DAG (256-bit deps_mask) + Seeded Block-Local Keyed State (BookHT + 256-tick TZCNT BBO)
   - VPSHUFB (15+1 Hot/Cold 32-way ANS) + VPCLMULQDQ Prefix-XOR + Bias-Magic Float64 + Streaming Stores
   - Zero external dependencies (standard C11 + pthreads + optional x86_64 AVX2/BMI2/PCLMUL or AArch64 NEON
     intrinsics)
*/
#define _POSIX_C_SOURCE 200809L
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1 /* sysconf(_SC_NPROCESSORS_ONLN) is outside POSIX */
#endif

#include "aura.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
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

/* =========================================================================
   1. Constants, Powers of 10, Wrapping Math & Bit Primitives
   ========================================================================= */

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

static inline int mask_has(const AuraMask *m, uint32_t i) { return (int)((m->w[i >> 6] >> (i & 63)) & 1ULL); }
static inline void mask_set(AuraMask *m, uint32_t i) { m->w[i >> 6] |= 1ULL << (i & 63); }
static inline void mask_or(AuraMask *d, const AuraMask *a) { for (int k = 0; k < AURA_MASK_WORDS; k++) d->w[k] |= a->w[k]; }
static inline int mask_any_and(const AuraMask *a, const AuraMask *b) {
    for (int k = 0; k < AURA_MASK_WORDS; k++) if (a->w[k] & b->w[k]) return 1;
    return 0;
}
static inline int mask_count(const AuraMask *m) {
    int c = 0;
    for (int k = 0; k < AURA_MASK_WORDS; k++) c += __builtin_popcountll(m->w[k]);
    return c;
}

static inline int64_t wadd(int64_t a, int64_t b) { return (int64_t)((uint64_t)a + (uint64_t)b); }
static inline int64_t wdiff(int64_t a, int64_t b) { return (int64_t)((uint64_t)a - (uint64_t)b); }
static inline uint64_t zz(int64_t v) { return ((uint64_t)v << 1) ^ (uint64_t)(v >> 63); }
static inline int64_t unzz(uint64_t u) { return (int64_t)(u >> 1) ^ -(int64_t)(u & 1); }
static inline uint64_t uabs64(int64_t x) { return x < 0 ? 0ULL - (uint64_t)x : (uint64_t)x; }
static inline int bitlen64(uint64_t v) { return v ? 64 - __builtin_clzll(v) : 0; }

/* Decimal fixed-point conversion. The encoder and the exactness probes below share these two helpers so
   they can never disagree. Ticks are accepted only while |ticks| <= 2^53: every such integer is an exact
   double, so (double)ticks / 10^scale is a single correctly-rounded IEEE division on every platform. */
#define AURA_TICK_LIMIT 9007199254740992.0
static inline int f64_to_ticks(double d, double p10, int64_t *out) {
    double r = d * p10;
    if (!(r >= -AURA_TICK_LIMIT && r <= AURA_TICK_LIMIT)) { *out = 0; return 0; } /* NaN, inf, out of range */
    /* llround without a libm call, the same on every CPU: truncate (exact, |r| <= 2^53), then the fraction
       r - t is exact and decides; halves go away from zero */
    int64_t t = (int64_t)r;
    double fr = r - (double)t;
    if (fr >= 0.5) t++;
    else if (fr <= -0.5) t--;
    *out = t;
    return 1;
}
static inline int f64_ticks_exact(double d, double p10) {
    int64_t t;
    if (!f64_to_ticks(d, p10, &t)) return 0;
    double back = (double)t / p10;
    return memcmp(&back, &d, sizeof(double)) == 0; /* bit compare: rejects -0.0 */
}
static inline int f32_ticks_exact(float f, double p10) {
    int64_t t;
    if (!f64_to_ticks((double)f, p10, &t)) return 0;
    float back = (float)((double)t / p10);
    return memcmp(&back, &f, sizeof(float)) == 0;
}
static inline int f64_ticks_near(double d, double p10, uint32_t max_ulps) {
    uint64_t ud, ub;
    memcpy(&ud, &d, 8);
    if (((ud >> 52) & 0x7FFULL) == 0x7FFULL || ud == (1ULL << 63)) return 0;
    if (fabs(d) * p10 > 1e14) return 0;
    int64_t t;
    if (!f64_to_ticks(d, p10, &t)) return 0;
    if (fabs(d * p10 - (double)t) > 1e-2) return 0;
    double back = (double)t / p10;
    memcpy(&ub, &back, 8);
    if ((ud >> 63) != (ub >> 63)) return 0;
    uint64_t diff = ud >= ub ? (ud - ub) : (ub - ud);
    return diff <= (uint64_t)max_ulps;
}
static inline int f32_ticks_near(float f, double p10, uint32_t max_ulps) {
    uint32_t uf, ub;
    memcpy(&uf, &f, 4);
    if (((uf >> 23) & 0xFFu) == 0xFFu || uf == 0x80000000u) return 0;
    double d = (double)f;
    if (fabs(d) * p10 > 1e6) return 0;
    int64_t t;
    if (!f64_to_ticks(d, p10, &t)) return 0;
    if (fabs(d * p10 - (double)t) > 0.0625) return 0;
    float back = (float)((double)t / p10);
    memcpy(&ub, &back, 4);
    if ((uf >> 31) != (ub >> 31)) return 0;
    uint32_t diff = uf >= ub ? (uf - ub) : (ub - uf);
    return diff <= max_ulps;
}
/* Exact unsigned 64-bit division by 10^s (1 <= s <= 18) via 128-bit multiply + 1-step correction */
static inline uint64_t u64_div_p10(uint64_t v, int s) {
    static const uint64_t rcp[19] = {
        0ULL,
        1844674407370955161ULL, 184467440737095516ULL, 18446744073709551ULL,
        1844674407370955ULL,    184467440737095ULL,    18446744073709ULL,
        1844674407370ULL,       184467440737ULL,       18446744073ULL,
        1844674407ULL,          184467440ULL,          18446744ULL,
        1844674ULL,             184467ULL,             18446ULL,
        1844ULL,                184ULL,                18ULL
    };
    if (s <= 0) return v;
    if (s >= 19) return v / P10U[19];
    uint64_t d = P10U[s];
    uint64_t q = (uint64_t)(((unsigned __int128)v * rcp[s]) >> 64);
    return q + (v - q * d >= d);
}

static uint64_t gcd64(uint64_t a, uint64_t b) {
    if (!a) return b;
    if (!b) return a;
    int shift = __builtin_ctzll(a | b);
    a >>= __builtin_ctzll(a);
    do {
        b >>= __builtin_ctzll(b);
        if (a > b) { uint64_t t = a; a = b; b = t; }
        b -= a;
    } while (b);
    return a << shift;
}

/* 0 -> 0, 1 -> 1, 2..3 -> 2, 4..15 -> 3, 16..127 -> 4, anything else (negative included) -> 5, by bit length */
static inline uint8_t dt_class(int64_t dt) {
    static const uint8_t by_len[65] = {0, 1, 2, 3, 3, 4, 4, 4, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5,
                                       5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5,
                                       5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5};
    return by_len[bitlen64((uint64_t)dt)];
}

static inline uint32_t td_step(int64_t a, int64_t b, uint32_t *last) {
    uint32_t up = b > a, dn = b < a, mv = 0u - (up | dn);
    *last = ((dn << 1) & mv) | (*last & ~mv);
    return *last + (~mv & (uint32_t)(*last < 4));
}

const char *aura_strerror(int err) {
    switch (err) {
        case AURA_OK:           return "ok";
        case AURA_ERR_ARGS:     return "invalid arguments";
        case AURA_ERR_NOMEM:    return "out of memory";
        case AURA_ERR_IO:       return "I/O error";
        case AURA_ERR_CORRUPT:  return "corrupt aura data";
        case AURA_ERR_CRC:      return "CRC32 checksum mismatch";
        case AURA_ERR_VERSION:  return "unsupported Aura format version or feature: a file of another format version must be written again from its source (re-encoded) with this release";
        case AURA_ERR_SCHEMA:   return "invalid aura schema";
        case AURA_ERR_OVERFLOW: return "value out of range for the column";
        case AURA_ERR_ISA:      return "AURA_ISA names an instruction set that this CPU or build does not have "
                                       "(x86-64: scalar, avx2, avx512; arm64: scalar, neon)";
        default:                return "unknown error";
    }
}

/* =========================================================================
   2. Growable Byte Writer (BufW) & Bounds-Checked Reader (BufR)
   ========================================================================= */

typedef struct {
    uint8_t *data;
    int64_t  len;
    int64_t  cap;
    int      err;
} BufW;

static int bw_reserve(BufW *w, int64_t extra) {
    if (w->err) return -1;
    if (w->len + extra <= w->cap) return 0;
    int64_t ncap = w->cap ? w->cap * 2 : 4096;
    while (ncap < w->len + extra) ncap *= 2;
    uint8_t *nb = (uint8_t *)realloc(w->data, (size_t)ncap);
    if (!nb) { w->err = AURA_ERR_NOMEM; return -1; }
    w->data = nb;
    w->cap = ncap;
    return 0;
}

static inline void bw_u8(BufW *w, uint8_t b) {
    if (w->len == w->cap && bw_reserve(w, 1) < 0) return;
    w->data[w->len++] = b;
}

static inline void bw_u16le(BufW *w, uint16_t v) {
    if (bw_reserve(w, 2) < 0) return;
    w->data[w->len++] = (uint8_t)v;
    w->data[w->len++] = (uint8_t)(v >> 8);
}

static inline void bw_u32le(BufW *w, uint32_t v) {
    if (bw_reserve(w, 4) < 0) return;
    w->data[w->len++] = (uint8_t)v;
    w->data[w->len++] = (uint8_t)(v >> 8);
    w->data[w->len++] = (uint8_t)(v >> 16);
    w->data[w->len++] = (uint8_t)(v >> 24);
}

static inline void bw_u64le(BufW *w, uint64_t v) {
    if (bw_reserve(w, 8) < 0) return;
    for (int i = 0; i < 8; i++) w->data[w->len++] = (uint8_t)(v >> (8 * i));
}

static inline void bw_uv(BufW *w, uint64_t v) {
    if (bw_reserve(w, 10) < 0) return;
    while (v >= 0x80) { w->data[w->len++] = (uint8_t)(v | 0x80); v >>= 7; }
    w->data[w->len++] = (uint8_t)v;
}

static inline void bw_sv(BufW *w, int64_t v) { bw_uv(w, zz(v)); }

static inline void bw_bytes(BufW *w, const void *src, int64_t n) {
    if (n <= 0) return;
    if (bw_reserve(w, n) < 0) return;
    memcpy(w->data + w->len, src, (size_t)n);
    w->len += n;
}

static inline void bw_str(BufW *w, const char *s) {
    size_t n = strlen(s);
    bw_uv(w, (uint64_t)n);
    bw_bytes(w, s, (int64_t)n);
}

typedef struct {
    const uint8_t *p;
    const uint8_t *end;
    int            err;
} BufR;

static inline uint8_t br_u8(BufR *r) {
    if (r->p < r->end) return *r->p++;
    r->err = 1;
    return 0;
}

static inline uint16_t rd16le(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static inline uint32_t rd32le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline uint64_t rd64le(const uint8_t *p) {
    return (uint64_t)rd32le(p) | ((uint64_t)rd32le(p + 4) << 32);
}

static inline uint32_t br_u32le(BufR *r) {
    if (r->end - r->p < 4) { r->err = 1; return 0; }
    uint32_t v = rd32le(r->p);
    r->p += 4;
    return v;
}

static inline uint64_t br_uv(BufR *r) {
    uint64_t v = 0;
    for (int s = 0; s < 70; s += 7) {
        if (r->p >= r->end) { r->err = 1; return 0; }
        uint8_t b = *r->p++;
        v |= (uint64_t)(b & 0x7f) << s;
        if (!(b & 0x80)) return v;
    }
    r->err = 1;
    return 0;
}

static inline int64_t br_sv(BufR *r) { return unzz(br_uv(r)); }

/* LSB-first Bit Writer & Reader */
typedef struct {
    BufW    *w;
    uint64_t acc;
    int      n;
} BitW;

static inline void bitw_put32(BitW *b, uint64_t v, int nb) {
    b->acc |= v << b->n;
    b->n += nb;
    if (b->n >= 32) {
        bw_u32le(b->w, (uint32_t)b->acc);
        b->acc >>= 32;
        b->n -= 32;
    }
}

static inline void bitw_put(BitW *b, uint64_t v, int nb) {
    if (nb <= 0) return;
    if (nb > 32) {
        bitw_put32(b, v & 0xffffffffULL, 32);
        v >>= 32;
        nb -= 32;
    }
    if (nb) bitw_put32(b, v & ((1ULL << nb) - 1), nb);
}

static inline void bitw_flush(BitW *b) {
    while (b->n > 0) {
        bw_u8(b->w, (uint8_t)b->acc);
        b->acc >>= 8;
        b->n -= 8;
    }
    b->n = 0;
    b->acc = 0;
}

static inline uint64_t rb_bits(const uint8_t *rb, int64_t bit_pos, int nb) {
    if (nb <= 0) return 0;
    uint64_t w8;
    memcpy(&w8, rb + (bit_pos >> 3), 8);
    int sh = (int)(bit_pos & 7);
    if (__builtin_expect(nb <= 56, 1)) {
        return (w8 >> sh) & ((1ULL << nb) - 1);
    }
    uint64_t lo = (w8 >> sh) & 0xffffffffULL, w2;
    int64_t p2 = bit_pos + 32;
    memcpy(&w2, rb + (p2 >> 3), 8);
    int nb2 = nb - 32;
    uint64_t hi = (nb2 == 32) ? (w2 >> (p2 & 7)) & 0xffffffffULL : ((w2 >> (p2 & 7)) & ((1ULL << nb2) - 1));
    return lo | (hi << 32);
}

/* =========================================================================
   3. PCLMUL-Accelerated CRC32 (zlib-compatible)
   ========================================================================= */

static uint32_t g_crc_tab[8][256];
static pthread_once_t g_crc_once = PTHREAD_ONCE_INIT;

#if defined(AURA_X86)
static void il_lut_init(void);
#endif

/* Instruction-set variant in use (see the top of the file), chosen once by isa_init */
enum { ISA_SCALAR = 0, ISA_AVX2 = 1, ISA_AVX512 = 2, ISA_NEON = 3, ISA_COUNT = 4 };
static const char *const g_isa_names[ISA_COUNT] = {"scalar", "avx2", "avx512", "neon"};
static int g_isa = ISA_SCALAR;  /* the variant the kernels run */
static int g_isa_avail = 1;     /* bit v: variant v runs on this CPU and build */
static int g_isa_bad = 0;       /* AURA_ISA names no available variant: every open fails with AURA_ERR_ISA */
static int g_arm_crc32 = 0, g_arm_pmull = 0; /* neon variant: the CPU has the CRC32 / PMULL instructions */
static pthread_once_t g_isa_once = PTHREAD_ONCE_INIT;

#if defined(AURA_ARM64) && defined(__APPLE__)
static int sysctl_flag(const char *name) {
    int v = 0;
    size_t len = sizeof(v);
    return sysctlbyname(name, &v, &len, NULL, 0) == 0 && v != 0;
}
#endif

static void isa_init(void) {
    int avail = 1 << ISA_SCALAR, best = ISA_SCALAR;
#if defined(AURA_X86)
    __builtin_cpu_init();
    int avx2 = __builtin_cpu_supports("avx2") && __builtin_cpu_supports("bmi") && __builtin_cpu_supports("bmi2") &&
               __builtin_cpu_supports("popcnt") && __builtin_cpu_supports("pclmul") &&
               __builtin_cpu_supports("sse4.1") && __builtin_cpu_supports("fma");
    int avx512 = avx2 && __builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512bw") &&
                 __builtin_cpu_supports("avx512dq") && __builtin_cpu_supports("avx512vl") &&
                 __builtin_cpu_supports("avx512vbmi");
    if (avx2) { avail |= 1 << ISA_AVX2; best = ISA_AVX2; }
    if (avx512) { avail |= 1 << ISA_AVX512; best = ISA_AVX512; }
    il_lut_init();
#elif defined(AURA_ARM64)
    avail |= 1 << ISA_NEON;
    best = ISA_NEON;
#if defined(__linux__)
    unsigned long hw = getauxval(AT_HWCAP); /* HWCAP_PMULL (1 << 4), HWCAP_CRC32 (1 << 7) */
    int crc = (hw >> 7) & 1, pmull = (hw >> 4) & 1;
#elif defined(__APPLE__)
    int crc = sysctl_flag("hw.optional.armv8_crc32"), pmull = sysctl_flag("hw.optional.arm.FEAT_PMULL");
#else
    int crc = 0, pmull = 0;
#endif
#if defined(AURA_CRC_FN)
    g_arm_crc32 = crc;
#endif
#if defined(AURA_PMULL_FN)
    g_arm_pmull = pmull;
#endif
    (void)crc; (void)pmull;
#endif
    g_isa_avail = avail;
    g_isa = best;
    const char *want = getenv("AURA_ISA");
    if (want && *want) {
        int v = -1;
        for (int k = 0; k < ISA_COUNT; k++)
            if (strcmp(want, g_isa_names[k]) == 0) v = k;
        if (v < 0 || !((avail >> v) & 1)) {
            g_isa_bad = 1;
            g_isa = ISA_SCALAR;
        } else {
            g_isa = v;
        }
    }
    if (g_isa != ISA_NEON) g_arm_crc32 = g_arm_pmull = 0;
}

static inline int isa(void) {
    pthread_once(&g_isa_once, isa_init);
    return g_isa;
}

/* AURA_ERR_ISA when AURA_ISA asks for a variant that is not there, else AURA_OK (checked by every open) */
static int isa_check(void) {
    isa();
    return g_isa_bad ? AURA_ERR_ISA : AURA_OK;
}

static void crc_init(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        g_crc_tab[0][i] = c;
    }
    for (uint32_t i = 0; i < 256; i++)
        for (int t = 1; t < 8; t++)
            g_crc_tab[t][i] = (g_crc_tab[t - 1][i] >> 8) ^ g_crc_tab[0][g_crc_tab[t - 1][i] & 0xff];
}

static uint32_t crc_tables(uint32_t c, const uint8_t *p, int64_t n) {
    for (; n >= 8; n -= 8, p += 8) {
        uint32_t a = rd32le(p) ^ c, b = rd32le(p + 4);
        c = g_crc_tab[7][a & 0xff] ^ g_crc_tab[6][(a >> 8) & 0xff] ^
            g_crc_tab[5][(a >> 16) & 0xff] ^ g_crc_tab[4][a >> 24] ^
            g_crc_tab[3][b & 0xff] ^ g_crc_tab[2][(b >> 8) & 0xff] ^
            g_crc_tab[1][(b >> 16) & 0xff] ^ g_crc_tab[0][b >> 24];
    }
    while (n-- > 0) c = (c >> 8) ^ g_crc_tab[0][(c ^ *p++) & 0xff];
    return c;
}

#if defined(AURA_X86)
static AURA_TGT_AVX2 uint32_t crc_fold(uint32_t c, const uint8_t *p, int64_t n) {
    const __m128i k1k2 = _mm_set_epi64x(0x01c6e41596LL, 0x0154442bd4LL);
    const __m128i k3k4 = _mm_set_epi64x(0x00ccaa009eLL, 0x01751997d0LL);
    const __m128i k5   = _mm_set_epi64x(0LL, 0x0163cd6124LL);
    const __m128i poly = _mm_set_epi64x(0x01f7011641LL, 0x01db710641LL);
    const __m128i m32  = _mm_setr_epi32(~0, 0, ~0, 0);
    __m128i x1 = _mm_loadu_si128((const __m128i *)p);
    __m128i x2 = _mm_loadu_si128((const __m128i *)(p + 16));
    __m128i x3 = _mm_loadu_si128((const __m128i *)(p + 32));
    __m128i x4 = _mm_loadu_si128((const __m128i *)(p + 48));
    x1 = _mm_xor_si128(x1, _mm_cvtsi32_si128((int)c));
    p += 64; n -= 64;
    for (; n >= 64; p += 64, n -= 64) {
        __m128i x5 = _mm_clmulepi64_si128(x1, k1k2, 0x00), x6 = _mm_clmulepi64_si128(x2, k1k2, 0x00);
        __m128i x7 = _mm_clmulepi64_si128(x3, k1k2, 0x00), x8 = _mm_clmulepi64_si128(x4, k1k2, 0x00);
        x1 = _mm_clmulepi64_si128(x1, k1k2, 0x11); x2 = _mm_clmulepi64_si128(x2, k1k2, 0x11);
        x3 = _mm_clmulepi64_si128(x3, k1k2, 0x11); x4 = _mm_clmulepi64_si128(x4, k1k2, 0x11);
        x1 = _mm_xor_si128(_mm_xor_si128(x1, x5), _mm_loadu_si128((const __m128i *)p));
        x2 = _mm_xor_si128(_mm_xor_si128(x2, x6), _mm_loadu_si128((const __m128i *)(p + 16)));
        x3 = _mm_xor_si128(_mm_xor_si128(x3, x7), _mm_loadu_si128((const __m128i *)(p + 32)));
        x4 = _mm_xor_si128(_mm_xor_si128(x4, x8), _mm_loadu_si128((const __m128i *)(p + 48)));
    }
    __m128i x5;
    x5 = _mm_clmulepi64_si128(x1, k3k4, 0x00); x1 = _mm_clmulepi64_si128(x1, k3k4, 0x11); x1 = _mm_xor_si128(_mm_xor_si128(x1, x2), x5);
    x5 = _mm_clmulepi64_si128(x1, k3k4, 0x00); x1 = _mm_clmulepi64_si128(x1, k3k4, 0x11); x1 = _mm_xor_si128(_mm_xor_si128(x1, x3), x5);
    x5 = _mm_clmulepi64_si128(x1, k3k4, 0x00); x1 = _mm_clmulepi64_si128(x1, k3k4, 0x11); x1 = _mm_xor_si128(_mm_xor_si128(x1, x4), x5);
    for (; n >= 16; p += 16, n -= 16) {
        x5 = _mm_clmulepi64_si128(x1, k3k4, 0x00); x1 = _mm_clmulepi64_si128(x1, k3k4, 0x11);
        x1 = _mm_xor_si128(_mm_xor_si128(x1, _mm_loadu_si128((const __m128i *)p)), x5);
    }
    x2 = _mm_clmulepi64_si128(x1, k3k4, 0x10);
    x1 = _mm_xor_si128(_mm_srli_si128(x1, 8), x2);
    x2 = _mm_srli_si128(x1, 4);
    x1 = _mm_xor_si128(_mm_clmulepi64_si128(_mm_and_si128(x1, m32), k5, 0x00), x2);
    x2 = _mm_clmulepi64_si128(_mm_and_si128(x1, m32), poly, 0x10);
    x2 = _mm_clmulepi64_si128(_mm_and_si128(x2, m32), poly, 0x00);
    x1 = _mm_xor_si128(x1, x2);
    return (uint32_t)_mm_extract_epi32(x1, 1);
}
#endif

#if defined(AURA_PMULL_FN)
/* crc_fold with PMULL: the same constants and steps, _mm_clmulepi64_si128(a, b, imm) taking the low or high
   64 bits of a (imm bit 0) and of b (imm bit 4) */
AURA_PMULL_FN static inline uint64x2_t pmull_sel(uint64x2_t a, int ah, uint64x2_t b, int bh) {
    poly64_t x = (poly64_t)(ah ? vgetq_lane_u64(a, 1) : vgetq_lane_u64(a, 0));
    poly64_t y = (poly64_t)(bh ? vgetq_lane_u64(b, 1) : vgetq_lane_u64(b, 0));
    return vreinterpretq_u64_p128(vmull_p64(x, y));
}
AURA_PMULL_FN static inline uint64x2_t ld128(const uint8_t *p) { return vreinterpretq_u64_u8(vld1q_u8(p)); }
AURA_PMULL_FN static inline uint64x2_t shr_bytes(uint64x2_t x, int n) { /* _mm_srli_si128 for n = 4, 8 */
    uint8x16_t z = vdupq_n_u8(0), v = vreinterpretq_u8_u64(x);
    return vreinterpretq_u64_u8(n == 8 ? vextq_u8(v, z, 8) : vextq_u8(v, z, 4));
}
AURA_PMULL_FN static uint32_t crc_fold_neon(uint32_t c, const uint8_t *p, int64_t n) {
    static const uint64_t K[10] = {0x0154442bd4ULL, 0x01c6e41596ULL, 0x01751997d0ULL, 0x00ccaa009eULL,
                                   0x0163cd6124ULL, 0, 0x01db710641ULL, 0x01f7011641ULL,
                                   0xffffffffULL, 0xffffffffULL};
    const uint64x2_t k1k2 = vld1q_u64(K), k3k4 = vld1q_u64(K + 2), k5 = vld1q_u64(K + 4);
    const uint64x2_t poly = vld1q_u64(K + 6), m32 = vld1q_u64(K + 8);
    uint64x2_t x1 = ld128(p), x2 = ld128(p + 16), x3 = ld128(p + 32), x4 = ld128(p + 48), x5;
    x1 = veorq_u64(x1, vsetq_lane_u64((uint64_t)c, vdupq_n_u64(0), 0));
    p += 64; n -= 64;
    for (; n >= 64; p += 64, n -= 64) {
        uint64x2_t x6, x7, x8;
        x5 = pmull_sel(x1, 0, k1k2, 0); x6 = pmull_sel(x2, 0, k1k2, 0);
        x7 = pmull_sel(x3, 0, k1k2, 0); x8 = pmull_sel(x4, 0, k1k2, 0);
        x1 = pmull_sel(x1, 1, k1k2, 1); x2 = pmull_sel(x2, 1, k1k2, 1);
        x3 = pmull_sel(x3, 1, k1k2, 1); x4 = pmull_sel(x4, 1, k1k2, 1);
        x1 = veorq_u64(veorq_u64(x1, x5), ld128(p));
        x2 = veorq_u64(veorq_u64(x2, x6), ld128(p + 16));
        x3 = veorq_u64(veorq_u64(x3, x7), ld128(p + 32));
        x4 = veorq_u64(veorq_u64(x4, x8), ld128(p + 48));
    }
    x5 = pmull_sel(x1, 0, k3k4, 0); x1 = pmull_sel(x1, 1, k3k4, 1); x1 = veorq_u64(veorq_u64(x1, x2), x5);
    x5 = pmull_sel(x1, 0, k3k4, 0); x1 = pmull_sel(x1, 1, k3k4, 1); x1 = veorq_u64(veorq_u64(x1, x3), x5);
    x5 = pmull_sel(x1, 0, k3k4, 0); x1 = pmull_sel(x1, 1, k3k4, 1); x1 = veorq_u64(veorq_u64(x1, x4), x5);
    for (; n >= 16; p += 16, n -= 16) {
        x5 = pmull_sel(x1, 0, k3k4, 0); x1 = pmull_sel(x1, 1, k3k4, 1);
        x1 = veorq_u64(veorq_u64(x1, ld128(p)), x5);
    }
    x2 = pmull_sel(x1, 0, k3k4, 1);
    x1 = veorq_u64(shr_bytes(x1, 8), x2);
    x2 = shr_bytes(x1, 4);
    x1 = veorq_u64(pmull_sel(vandq_u64(x1, m32), 0, k5, 0), x2);
    x2 = pmull_sel(vandq_u64(x1, m32), 0, poly, 1);
    x2 = pmull_sel(vandq_u64(x2, m32), 0, poly, 0);
    x1 = veorq_u64(x1, x2);
    return vgetq_lane_u32(vreinterpretq_u32_u64(x1), 1);
}
#endif

#if defined(AURA_CRC_FN)
/* The ARMv8 CRC32 instructions compute this very CRC (reflected 0xEDB88320, no inversion inside) */
AURA_CRC_FN static uint32_t crc_arm(uint32_t c, const uint8_t *p, int64_t n) {
    for (; n >= 8; n -= 8, p += 8) { uint64_t v; memcpy(&v, p, 8); c = __crc32d(c, v); }
    if (n >= 4) { uint32_t v; memcpy(&v, p, 4); c = __crc32w(c, v); p += 4; n -= 4; }
    while (n-- > 0) c = __crc32b(c, *p++);
    return c;
}
#endif

uint32_t aura_crc32(const uint8_t *p, int64_t n, uint32_t seed) {
    pthread_once(&g_crc_once, crc_init);
    int v = isa();
    uint32_t c = ~seed;
    (void)v;
#if defined(AURA_X86)
    if (n >= 64 && v >= ISA_AVX2) {
        int64_t k = n & ~(int64_t)15;
        c = crc_fold(c, p, k);
        p += k;
        n -= k;
    }
#endif
#if defined(AURA_PMULL_FN)
    if (n >= 64 && g_arm_pmull) {
        int64_t k = n & ~(int64_t)15;
        c = crc_fold_neon(c, p, k);
        p += k;
        n -= k;
    }
#endif
#if defined(AURA_CRC_FN)
    if (g_arm_crc32) {
        c = crc_arm(c, p, n);
        n = 0;
    }
#endif
    return ~crc_tables(c, p, n);
}

#if defined(AURA_X86)
/* g_il_lut[m][j]: how many of the lanes before j are set in the 8-lane mask m (the rANS refill permutation) */
static uint32_t g_il_lut[256][8];
static void il_lut_init(void) {
    for (int m = 0; m < 256; m++)
        for (int j = 0; j < 8; j++)
            g_il_lut[m][j] = (uint32_t)__builtin_popcount((unsigned)m & ((1u << j) - 1));
}
#endif

const char *aura_simd(void) {
    int v = isa();
    if (g_isa_bad) return "invalid AURA_ISA";
    if (v == ISA_NEON) {
        static const char *const names[4] = {"neon", "neon+crc32", "neon+pmull", "neon+crc32+pmull"};
        return names[(g_arm_crc32 ? 1 : 0) | (g_arm_pmull ? 2 : 0)];
    }
    return g_isa_names[v];
}

const char *aura_isa_list(void) {
    isa();
    static const char *const lists[] = {"scalar", "scalar,avx2", "scalar,avx2,avx512", "scalar,neon"};
    if ((g_isa_avail >> ISA_AVX512) & 1) return lists[2];
    if ((g_isa_avail >> ISA_AVX2) & 1) return lists[1];
    if ((g_isa_avail >> ISA_NEON) & 1) return lists[3];
    return lists[0];
}

/* =========================================================================
   4. Slot-Cleared Open-Addressed Histogram Hash Table (O(touched) reset)
   ========================================================================= */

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

static inline uint64_t hmix64(uint64_t x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return x;
}

static int hht_reserve(HistHT *h, int64_t n) {
    uint64_t cap = 32;
    while (cap < (uint64_t)n * 2 + 4) cap <<= 1;
    if (h->cap < cap) {
        free(h->t);
        h->t = (HistEnt *)calloc((size_t)cap, sizeof(HistEnt));
        if (!h->t) { h->cap = 0; return -1; }
        h->cap = cap;
    }
    if (h->slotcap < n + 2) {
        free(h->slots);
        h->slots = (uint32_t *)malloc(sizeof(uint32_t) * (size_t)(n + 2));
        if (!h->slots) { h->slotcap = 0; return -1; }
        h->slotcap = n + 2;
    }
    h->mask = h->cap - 1;
    h->nslots = 0;
    return 0;
}

static inline void hht_clear(HistHT *h) {
    for (int64_t i = 0; i < h->nslots; i++) {
        HistEnt *e = &h->t[h->slots[i]];
        e->cnt = 0;
        e->key = 0;
        e->sym = 0;
    }
    h->nslots = 0;
}

static void hht_free(HistHT *h) {
    free(h->t);
    free(h->slots);
    memset(h, 0, sizeof(*h));
}

static inline HistEnt *hht_insert(HistHT *h, uint64_t k) {
    uint64_t i = hmix64(k) & h->mask;
    for (;;) {
        HistEnt *e = &h->t[i];
        if (e->cnt == 0) {
            e->key = k;
            h->slots[h->nslots++] = (uint32_t)i;
            return e;
        }
        if (e->key == k) return e;
        i = (i + 1) & h->mask;
    }
}

static inline HistEnt *hht_find(HistHT *h, uint64_t k) {
    uint64_t i = hmix64(k) & h->mask;
    for (;;) {
        HistEnt *e = &h->t[i];
        if (e->cnt == 0 || e->key == k) return e;
        i = (i + 1) & h->mask;
    }
}

/* =========================================================================
   5. Frequency Quantization, Compact Table I/O & VPSHUFB / IL32 ANS Coders
   ========================================================================= */

static void quantize_freqs(const uint32_t *cnt, int S, uint32_t *f, uint32_t total) {
    uint64_t N = 0;
    for (int s = 0; s < S; s++) N += cnt[s];
    if (!N) { memset(f, 0, sizeof(uint32_t) * (size_t)S); return; }
    int64_t tot = 0;
    for (int s = 0; s < S; s++) {
        if (!cnt[s]) { f[s] = 0; continue; }
        uint64_t q = (uint64_t)cnt[s] * total / N;
        f[s] = q ? (uint32_t)q : 1;
        tot += f[s];
    }
    int64_t diff = (int64_t)total - tot;
    while (diff != 0) {
        int big = 0;
        for (int s = 1; s < S; s++) if (f[s] > f[big]) big = s;
        if (diff > 0) { f[big] += (uint32_t)diff; diff = 0; }
        else {
            int64_t take = (int64_t)f[big] - 1;
            if (take > -diff) take = -diff;
            if (take <= 0) break;
            f[big] -= (uint32_t)take;
            diff += take;
        }
    }
}

/* Compact sparse/dense frequency table encoding:
   - mode 0: unused context (sum == 0)
   - mode 1: dense (uv f[0..S-1])
   - mode 2: sparse (uv count_nz, then delta-coded symbol index + uv freq) */
static void write_freq_table(BufW *w, const uint32_t *f, int S) {
    int nz = 0;
    for (int s = 0; s < S; s++) nz += (f[s] != 0);
    if (nz == 0) { bw_u8(w, 0); return; }
    if (nz * 2 + 1 < S) {
        bw_u8(w, 2);
        bw_uv(w, (uint64_t)nz);
        int prev = -1;
        for (int s = 0; s < S; s++) {
            if (f[s]) {
                bw_uv(w, (uint64_t)(s - prev - 1));
                bw_uv(w, f[s]);
                prev = s;
            }
        }
    } else {
        bw_u8(w, 1);
        for (int s = 0; s < S; s++) bw_uv(w, f[s]);
    }
}

static int read_freq_table(BufR *r, uint32_t *f, uint32_t *cum, int S, uint32_t total) {
    uint8_t mode = br_u8(r);
    if (r->err) return -1;
    memset(f, 0, sizeof(uint32_t) * (size_t)S);
    if (mode == 0) { memset(cum, 0, sizeof(uint32_t) * (size_t)S); return 0; }
    uint64_t sum = 0;
    if (mode == 1) {
        for (int s = 0; s < S; s++) {
            uint64_t v = br_uv(r);
            if (v > total) return -1;
            cum[s] = (uint32_t)sum;
            f[s] = (uint32_t)v;
            sum += v;
        }
    } else if (mode == 2) {
        uint64_t nz = br_uv(r);
        if (r->err || nz > (uint64_t)S || nz == 0) return -1;
        int prev = -1;
        for (uint64_t j = 0; j < nz; j++) {
            uint64_t gap = br_uv(r), v = br_uv(r);
            if (r->err || v == 0 || v > total || gap >= (uint64_t)(S - 1 - prev)) return -1;
            int s = prev + 1 + (int)gap;
            f[s] = (uint32_t)v;
            prev = s;
        }
        for (int s = 0; s < S; s++) { cum[s] = (uint32_t)sum; sum += f[s]; }
    } else {
        return -1;
    }
    if (r->err || sum != total) return -1;
    return 1;
}

typedef struct {
    uint64_t rcp;
    uint32_t f, st;
} RansEncSym;

/* 32-way Interleaved rANS Encoder (used by both CODER_SHUF32 and CODER_IL32) */
static int enc_rans_il32(BufW *w, const uint16_t *sym, int64_t n, int S,
                         const uint8_t *ext, int nctx_in, int fixed_tl) {
    if (S < 1 || S > 256) return -1;
    int nct = (ext && nctx_in > 1) ? nctx_in : 1;
    int64_t n2 = (n + IL_W - 1) / IL_W * IL_W;
    size_t ns = (size_t)nct * (size_t)S;
    uint32_t cnt_stk[2048], F_row[256];
    RansEncSym et_stk[2048];
    uint32_t *cnt = (ns <= 2048) ? cnt_stk : (uint32_t *)calloc(ns, sizeof(uint32_t));
    RansEncSym *et = (ns <= 2048) ? et_stk : (RansEncSym *)malloc(ns * sizeof(RansEncSym));
    if (cnt == cnt_stk) memset(cnt, 0, ns * sizeof(uint32_t));
    uint16_t *wb[4] = {0}, *wp[4];
    int rc = -1;
    if (!cnt || !et) goto out;

    if (nct == 1) {
        for (int64_t i = 0; i < n; i++) cnt[sym[i]]++;
    } else {
        for (int64_t i = 0; i < n; i++) cnt[ext[i] * S + sym[i]]++;
    }
    int pad = 0;
    for (int s = 1; s < S; s++) if (cnt[s] > cnt[pad]) pad = s;
    if (n2 > n) {
        if (cnt[pad] == 0) cnt[0] += (uint32_t)(n2 - n);
        else cnt[pad] += (uint32_t)(n2 - n);
        if (cnt[pad] == 0) pad = 0;
    }

    int tl_cap = IL_LMAX;
    if (!fixed_tl) {
        if (nct > 4) tl_cap = 10;
        else if (nct > 1 && S > 4) tl_cap = 11;
        else if (S > 16) tl_cap = 11;
    }
    int tl = fixed_tl ? fixed_tl : tl_cap;
    if (!fixed_tl) {
        uint32_t qt[256];
        double best = -1.0;
        for (int L2 = tl_cap; L2 >= IL_LMIN; L2--) {
            double bt = 0.0;
            int fits = 1;
            for (int c = 0; c < nct; c++) {
                int used = 0;
                for (int s = 0; s < S; s++) used += (cnt[c * S + s] != 0);
                if (used > (1 << L2)) { fits = 0; break; }
                quantize_freqs(cnt + c * S, S, qt, 1u << L2);
                for (int s = 0; s < S; s++)
                    if (cnt[c * S + s]) bt += (double)cnt[c * S + s] * ((double)L2 - log2((double)qt[s]));
            }
            if (!fits) break;
            if (best < 0.0) best = bt;
            if (bt <= best * 1.005 + 64.0) tl = L2;
            else break;
        }
    }

    bw_u8(w, (uint8_t)tl);
    for (int c = 0; c < nct; c++) {
        quantize_freqs(cnt + c * S, S, F_row, 1u << tl);
        uint32_t acc = 0;
        RansEncSym *ec = et + c * S;
        for (int s = 0; s < S; s++) {
            uint32_t f = F_row[s];
            ec[s].f   = f;
            ec[s].st  = acc;
            ec[s].rcp = f ? (UINT64_MAX / (uint64_t)f) : 0ULL;
            acc += f;
        }
        write_freq_table(w, F_row, S);
    }

    for (int k = 0; k < 4; k++) {
        int64_t wcap = n2 / 4 + 16;
        wb[k] = (uint16_t *)malloc(2 * (size_t)wcap);
        if (!wb[k]) goto out;
        wp[k] = wb[k] + wcap;
    }

    uint32_t X[IL_W];
    for (int k = 0; k < IL_W; k++) X[k] = 1u << 16;
    const int renorm_sh = 32 - tl;
    for (int64_t i = n2 - 1; i >= n; i--) {
        int k = (int)(i & 31);
        const RansEncSym *es = &et[pad];
        if (!es->f) goto out;
        uint32_t x = X[k];
        if ((uint64_t)x >= ((uint64_t)es->f << renorm_sh)) { *--wp[k >> 3] = (uint16_t)x; x >>= 16; }
        uint32_t q = (uint32_t)(((unsigned __int128)((uint64_t)x + 1ULL) * es->rcp) >> 64);
        X[k] = (q << tl) + (x - q * es->f) + es->st;
    }
    if (nct == 1) {
        for (int64_t i = n - 1; i >= 0; i--) {
            int k = (int)(i & 31);
            const RansEncSym *es = &et[sym[i]];
            if (!es->f) goto out;
            uint32_t x = X[k];
            if ((uint64_t)x >= ((uint64_t)es->f << renorm_sh)) { *--wp[k >> 3] = (uint16_t)x; x >>= 16; }
            uint32_t q = (uint32_t)(((unsigned __int128)((uint64_t)x + 1ULL) * es->rcp) >> 64);
            X[k] = (q << tl) + (x - q * es->f) + es->st;
        }
    } else {
        for (int64_t i = n - 1; i >= 0; i--) {
            int k = (int)(i & 31);
            const RansEncSym *es = &et[ext[i] * S + sym[i]];
            if (!es->f) goto out;
            uint32_t x = X[k];
            if ((uint64_t)x >= ((uint64_t)es->f << renorm_sh)) { *--wp[k >> 3] = (uint16_t)x; x >>= 16; }
            uint32_t q = (uint32_t)(((unsigned __int128)((uint64_t)x + 1ULL) * es->rcp) >> 64);
            X[k] = (q << tl) + (x - q * es->f) + es->st;
        }
    }

    for (int k = 0; k < IL_W; k++) bw_u32le(w, X[k]);
    int64_t wcap = n2 / 4 + 16;
    for (int k = 0; k < 4; k++) bw_uv(w, (uint64_t)((wb[k] + wcap) - wp[k]));
    for (int k = 0; k < 4; k++) {
        int64_t nw = (wb[k] + wcap) - wp[k];
        bw_bytes(w, wp[k], 2 * nw); /* x86/ARM little-endian uint16 words */
    }
    rc = w->err ? -1 : 0;
out:
    if (cnt != cnt_stk) free(cnt);
    if (et != et_stk) free(et);
    for (int k = 0; k < 4; k++) free(wb[k]);
    return rc;
}

#if defined(AURA_ARM64)
/* NEON 32-way rANS decoding, the counterpart of the AVX2 paths in dec_rans_shuf32_body: the 32 states live in
   8 vectors of 4 lanes; states 8v..8v+7 (vectors 2v and 2v+1) share word stream v, and consume its 16-bit words
   in lane order, exactly as the scalar loop does. */
static uint8_t g_neon_rn_idx[16][16]; /* lane mask m -> TBL byte indices that spread the next words to its lanes */
static uint8_t g_neon_rn_len[16];     /* lane mask m -> bytes consumed (2 per renormalizing lane) */
static pthread_once_t g_neon_rn_once = PTHREAD_ONCE_INIT;
static void neon_rn_init(void) {
    for (int m = 0; m < 16; m++) {
        int w = 0;
        for (int j = 0; j < 4; j++) {
            int on = (m >> j) & 1;
            g_neon_rn_idx[m][4 * j + 0] = on ? (uint8_t)(2 * w) : 0x80; /* TBL gives 0 for indices >= 16 */
            g_neon_rn_idx[m][4 * j + 1] = on ? (uint8_t)(2 * w + 1) : 0x80;
            g_neon_rn_idx[m][4 * j + 2] = 0x80;
            g_neon_rn_idx[m][4 * j + 3] = 0x80;
            w += on;
        }
        g_neon_rn_len[m] = (uint8_t)(2 * w);
    }
}

/* Renormalize 4 states: every lane below 2^16 takes the next little-endian 16-bit word of the stream. */
static inline int neon_renorm4(uint32x4_t *xv, const uint8_t **pp, const uint8_t *pend) {
    static const uint32_t lane_bit[4] = {1, 2, 4, 8};
    uint32x4_t x = *xv;
    uint32x4_t lt = vcltq_u32(x, vdupq_n_u32(1u << 16));
    unsigned m = vaddvq_u32(vandq_u32(lt, vld1q_u32(lane_bit)));
    const uint8_t *p = *pp;
    uint8x16_t raw;
    if (__builtin_expect(pend - p >= 8, 1)) {
        raw = vcombine_u8(vld1_u8(p), vdup_n_u8(0));
    } else {
        if (!m) return 0;
        if (pend - p < g_neon_rn_len[m]) return -1;
        uint8_t tmp[16] = {0};
        memcpy(tmp, p, (size_t)(pend - p));
        raw = vld1q_u8(tmp);
    }
    uint32x4_t wd = vreinterpretq_u32_u8(vqtbl1q_u8(raw, vld1q_u8(g_neon_rn_idx[m])));
    int32x4_t sh = vandq_s32(vreinterpretq_s32_u32(lt), vdupq_n_s32(16));
    *xv = vorrq_u32(vshlq_u32(x, sh), wd);
    *pp = p + g_neon_rn_len[m];
    return 0;
}

/* 16-bit table lookup: lane value s (0..15) -> tab[s], tab given as 32 bytes in two registers */
static inline uint16x8_t neon_lookup16(uint8x16x2_t tab, uint16x8_t s) {
    uint16x8_t idx = vmlaq_n_u16(vdupq_n_u16(0x0100), s, 0x0202); /* bytes 2s, 2s + 1 */
    return vreinterpretq_u16_u8(vqtbl2q_u8(tab, vreinterpretq_u8_u16(idx)));
}

static inline uint8x16x2_t neon_tab16(const uint16_t *t) {
    uint8x16x2_t r;
    r.val[0] = vreinterpretq_u8_u16(vld1q_u16(t));
    r.val[1] = vreinterpretq_u8_u16(vld1q_u16(t + 8));
    return r;
}

/* Small alphabets without a gather (tl <= 12, so slots, frequencies and cumulative counts fit 16 bits):
   - S == 2, nct <= 8: symbol 1 iff slot >= F[c][0];
   - nct == 1, S <= 16: symbol = number of k in 1..S-1 with slot >= C[k];
   - nct <= 4, S <= 4: the same per context, C[c][k] looked up by the row's context c. */
static int dec_rans_neon_small(int tl, const uint32_t *F, const uint32_t *C, int S, const uint8_t *ctx, int nct,
                               int64_t n2, uint32_t *X, const uint8_t **p, const uint8_t *const *pend,
                               uint16_t *sym) {
    pthread_once(&g_neon_rn_once, neon_rn_init);
    const int binary = (S == 2 && nct <= 8), single = !binary && nct == 1;
    uint16_t f0_t[16] = {0}, fq_t[16] = {0}, cum_t[16] = {0}, th_t[3][16];
    uint16x8_t thr[15];
    memset(th_t, 0xFF, sizeof th_t); /* never reached by a slot (< 2^12) */
    if (binary) {
        for (int c = 0; c < nct; c++) f0_t[c] = (uint16_t)F[2 * c];
    } else if (single) {
        for (int s = 0; s < S; s++) { fq_t[s] = (uint16_t)F[s]; cum_t[s] = (uint16_t)C[s]; }
        for (int k = 1; k < S; k++) thr[k - 1] = vdupq_n_u16((uint16_t)C[k]);
    } else {
        for (int c = 0; c < nct; c++)
            for (int s = 0; s < S; s++) {
                fq_t[4 * c + s] = (uint16_t)F[c * S + s];
                cum_t[4 * c + s] = (uint16_t)C[c * S + s];
                if (s > 0) th_t[s - 1][c] = (uint16_t)C[c * S + s];
            }
    }
    const uint8x16x2_t f0_tab = neon_tab16(f0_t), fq_tab = neon_tab16(fq_t), cum_tab = neon_tab16(cum_t);
    const uint8x16x2_t th_tab0 = neon_tab16(th_t[0]), th_tab1 = neon_tab16(th_t[1]), th_tab2 = neon_tab16(th_t[2]);
    const uint32x4_t mk = vdupq_n_u32((1u << tl) - 1);
    const int32x4_t shr = vdupq_n_s32(-tl);
    const uint16x8_t tot = vdupq_n_u16((uint16_t)(1u << tl)), one = vdupq_n_u16(1);

    uint32x4_t V[8];
    for (int q = 0; q < 8; q++) V[q] = vld1q_u32(X + 4 * q);
    for (int64_t s = 0; s < n2; s += IL_W) {
        for (int v = 0; v < 4; v++) {
            const int64_t row = s + 8 * v;
            uint16x8_t slot = vcombine_u16(vmovn_u32(vandq_u32(V[2 * v], mk)), vmovn_u32(vandq_u32(V[2 * v + 1], mk)));
            uint16x8_t cv = ctx ? vmovl_u8(vld1_u8(ctx + row)) : vdupq_n_u16(0);
            uint16x8_t sy, fq, cum;
            if (binary) {
                uint16x8_t f0 = neon_lookup16(f0_tab, cv);
                uint16x8_t is0 = vcgtq_u16(f0, slot);
                sy  = vbicq_u16(one, is0);
                fq  = vbslq_u16(is0, f0, vsubq_u16(tot, f0));
                cum = vbicq_u16(f0, is0);
            } else {
                uint16x8_t e;
                if (single) {
                    sy = vdupq_n_u16(0);
                    for (int k = 0; k + 1 < S; k++) sy = vsubq_u16(sy, vcgeq_u16(slot, thr[k]));
                    e = sy;
                } else {
                    sy = vsubq_u16(vdupq_n_u16(0), vcgeq_u16(slot, neon_lookup16(th_tab0, cv)));
                    sy = vsubq_u16(sy, vcgeq_u16(slot, neon_lookup16(th_tab1, cv)));
                    sy = vsubq_u16(sy, vcgeq_u16(slot, neon_lookup16(th_tab2, cv)));
                    e = vaddq_u16(vshlq_n_u16(cv, 2), sy);
                }
                fq  = neon_lookup16(fq_tab, e);
                cum = neon_lookup16(cum_tab, e);
            }
            vst1q_u16(sym + row, sy);
            uint16x8_t rem = vsubq_u16(slot, cum);
            V[2 * v]     = vmlaq_u32(vmovl_u16(vget_low_u16(rem)), vmovl_u16(vget_low_u16(fq)), vshlq_u32(V[2 * v], shr));
            V[2 * v + 1] = vmlaq_u32(vmovl_high_u16(rem), vmovl_high_u16(fq), vshlq_u32(V[2 * v + 1], shr));
            if (neon_renorm4(&V[2 * v], &p[v], pend[v]) < 0 || neon_renorm4(&V[2 * v + 1], &p[v], pend[v]) < 0)
                return -1;
        }
    }
    for (int q = 0; q < 8; q++) vst1q_u32(X + 4 * q, V[q]);
    return 0;
}

/* Any alphabet: T[(c << tl) | slot] = symbol << 24 | (frequency - 1) << tl | (slot - cumulative), as built by
   dec_rans_shuf32_body; NEON has no gather, so the four lookups of a vector are scalar loads. */
static int dec_rans_neon_table(int tl, const uint32_t *T, const uint8_t *ctx, int64_t n2, uint32_t *X,
                               const uint8_t **p, const uint8_t *const *pend, uint16_t *sym) {
    pthread_once(&g_neon_rn_once, neon_rn_init);
    const uint32x4_t mk = vdupq_n_u32((1u << tl) - 1), one = vdupq_n_u32(1);
    const int32x4_t shr = vdupq_n_s32(-tl), shl = vdupq_n_s32(tl);
    uint32x4_t V[8];
    for (int q = 0; q < 8; q++) V[q] = vld1q_u32(X + 4 * q);
    for (int64_t s = 0; s < n2; s += IL_W) {
        for (int v = 0; v < 4; v++) {
            const int64_t row = s + 8 * v;
            uint16x8_t cv = ctx ? vmovl_u8(vld1_u8(ctx + row)) : vdupq_n_u16(0);
            for (int h = 0; h < 2; h++) {
                uint32x4_t x = V[2 * v + h];
                uint32x4_t c32 = h ? vmovl_high_u16(cv) : vmovl_u16(vget_low_u16(cv));
                uint32x4_t iv = vorrq_u32(vandq_u32(x, mk), vshlq_u32(c32, shl));
                uint32x4_t e = vdupq_n_u32(T[vgetq_lane_u32(iv, 0)]);
                e = vsetq_lane_u32(T[vgetq_lane_u32(iv, 1)], e, 1);
                e = vsetq_lane_u32(T[vgetq_lane_u32(iv, 2)], e, 2);
                e = vsetq_lane_u32(T[vgetq_lane_u32(iv, 3)], e, 3);
                uint32x4_t fq = vaddq_u32(vandq_u32(vshlq_u32(e, shr), mk), one);
                x = vmlaq_u32(vandq_u32(e, mk), fq, vshlq_u32(x, shr));
                vst1_u16(sym + row + 4 * h, vmovn_u32(vshrq_n_u32(e, 24)));
                if (neon_renorm4(&x, &p[v], pend[v]) < 0) return -1;
                V[2 * v + h] = x;
            }
        }
    }
    for (int q = 0; q < 8; q++) vst1q_u32(X + 4 * q, V[q]);
    return 0;
}
#endif

#if defined(AURA_X86)
/* AVX-512 32-way ANS Decoder:
   Holds all 32 interleaved rANS states in two ZMM registers (Z0, Z1) and resolves all 32 symbols +
   (freq, cum) pairs in one 512-bit pass via 1-cycle in-lane VPSHUFB (S <= 32) or VPERMT2W (S <= 64,
   8x8, 4x16), eliminating byte-lane splitting and vpgatherdd.
   Returns 1 if handled, 0 to fall back, -1 on corrupt stream. */
static AURA_TGT_AVX512 int dec_rans_shuf32_avx512(int tl, const uint32_t *F, const uint32_t *C, int S,
                                                     const uint8_t *ctx, int nct, int64_t n2, uint32_t *X,
                                                     const uint8_t **p, const uint8_t *const *pend, uint16_t *sym) {
    const uint32_t mask = (1u << tl) - 1;
    const __m512i mk32 = _mm512_set1_epi32((int)mask);
    const __m512i lo16 = _mm512_set1_epi32(0xffff);
    const __m128i sh   = _mm_cvtsi32_si128(tl);

#define REFILL_ZMM(Zreg, s0, s1) do { \
    __mmask16 m01 = _mm512_cmple_epu32_mask((Zreg), lo16); \
    unsigned m0 = (unsigned)m01 & 0xFFu, m1 = ((unsigned)m01 >> 8) & 0xFFu; \
    __m256i wd0 = _mm256_setzero_si256(), wd1 = _mm256_setzero_si256(); \
    if (__builtin_expect(pend[s0] - p[s0] >= 16, 1)) { \
        __m128i raw0 = _mm_loadu_si128((const __m128i *)p[s0]); \
        wd0 = _mm256_permutevar8x32_epi32(_mm256_cvtepu16_epi32(raw0), _mm256_loadu_si256((const __m256i *)g_il_lut[m0])); \
        p[s0] += 2 * __builtin_popcount(m0); \
    } else if (m0) { \
        int need0 = 2 * __builtin_popcount(m0); \
        if (pend[s0] - p[s0] < need0) return -1; \
        uint8_t tmp0[16] = {0}; \
        memcpy(tmp0, p[s0], (size_t)(pend[s0] - p[s0] < 16 ? pend[s0] - p[s0] : 16)); \
        wd0 = _mm256_permutevar8x32_epi32(_mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)tmp0)), _mm256_loadu_si256((const __m256i *)g_il_lut[m0])); \
        p[s0] += need0; \
    } \
    if (__builtin_expect(pend[s1] - p[s1] >= 16, 1)) { \
        __m128i raw1 = _mm_loadu_si128((const __m128i *)p[s1]); \
        wd1 = _mm256_permutevar8x32_epi32(_mm256_cvtepu16_epi32(raw1), _mm256_loadu_si256((const __m256i *)g_il_lut[m1])); \
        p[s1] += 2 * __builtin_popcount(m1); \
    } else if (m1) { \
        int need1 = 2 * __builtin_popcount(m1); \
        if (pend[s1] - p[s1] < need1) return -1; \
        uint8_t tmp1[16] = {0}; \
        memcpy(tmp1, p[s1], (size_t)(pend[s1] - p[s1] < 16 ? pend[s1] - p[s1] : 16)); \
        wd1 = _mm256_permutevar8x32_epi32(_mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)tmp1)), _mm256_loadu_si256((const __m256i *)g_il_lut[m1])); \
        p[s1] += need1; \
    } \
    __m512i wd01 = _mm512_inserti64x4(_mm512_castsi256_si512(wd0), wd1, 1); \
    (Zreg) = _mm512_mask_mov_epi32((Zreg), m01, _mm512_or_si512(_mm512_slli_epi32((Zreg), 16), wd01)); \
} while (0)

    /* Fast Path A: Binary alphabet (S == 2, nct <= 8) across 2 ZMM registers */
    if (S == 2 && nct <= 8) {
        uint32_t f0_arr[16] = {0};
        for (int c = 0; c < nct; c++) f0_arr[c] = F[c * 2 + 0];
        const __m512i f0v  = _mm512_loadu_si512((const void *)f0_arr);
        const __m512i mtot = _mm512_set1_epi32((int)(1u << tl));
        __m512i Z0 = _mm512_loadu_si512((const void *)(X + 0));
        __m512i Z1 = _mm512_loadu_si512((const void *)(X + 16));
        for (int64_t s = 0; s < n2; s += IL_W) {
            __m512i c0 = ctx ? _mm512_cvtepu8_epi32(_mm_loadu_si128((const __m128i *)(ctx + s))) : _mm512_setzero_si512();
            __m512i c1 = ctx ? _mm512_cvtepu8_epi32(_mm_loadu_si128((const __m128i *)(ctx + s + 16))) : _mm512_setzero_si512();
            __m512i fz0 = _mm512_permutexvar_epi32(c0, f0v);
            __m512i fz1 = _mm512_permutexvar_epi32(c1, f0v);
            __m512i sl0 = _mm512_and_si512(Z0, mk32);
            __m512i sl1 = _mm512_and_si512(Z1, mk32);
            __mmask16 is0_0 = _mm512_cmpgt_epi32_mask(fz0, sl0);
            __mmask16 is0_1 = _mm512_cmpgt_epi32_mask(fz1, sl1);
            __m512i fq0 = _mm512_mask_mov_epi32(_mm512_sub_epi32(mtot, fz0), is0_0, fz0);
            __m512i fq1 = _mm512_mask_mov_epi32(_mm512_sub_epi32(mtot, fz1), is0_1, fz1);
            __m512i st0 = _mm512_maskz_mov_epi32((__mmask16)~is0_0, fz0);
            __m512i st1 = _mm512_maskz_mov_epi32((__mmask16)~is0_1, fz1);
            Z0 = _mm512_add_epi32(_mm512_mullo_epi32(fq0, _mm512_srl_epi32(Z0, sh)), _mm512_sub_epi32(sl0, st0));
            Z1 = _mm512_add_epi32(_mm512_mullo_epi32(fq1, _mm512_srl_epi32(Z1, sh)), _mm512_sub_epi32(sl1, st1));
            __mmask32 m_is1 = (__mmask32)(~((uint32_t)is0_0 | ((uint32_t)is0_1 << 16)));
            _mm512_storeu_si512((void *)(sym + s), _mm512_maskz_set1_epi16(m_is1, 1));
            REFILL_ZMM(Z0, 0, 1);
            REFILL_ZMM(Z1, 2, 3);
        }
        _mm512_storeu_si512((void *)(X + 0), Z0);
        _mm512_storeu_si512((void *)(X + 16), Z1);
        return 1;
    }

    const __m512i perm_deint = _mm512_setr_epi64(0, 2, 4, 6, 1, 3, 5, 7);
    const __mmask64 odd_bytes = 0xAAAAAAAAAAAAAAAAULL;

    /* Fast Path B1: Single-context S <= 16 via 1-cycle in-lane 512-bit VPSHUFB (2x wider than AVX2, 0 VPERMW!) */
    if (nct == 1 && S <= 16 && tl <= 14) {
        uint8_t clo[16] = {0}, chi[16] = {0}, flo[16] = {0}, fhi[16] = {0}, tlo[16], thi[16];
        memset(tlo, 0xFF, 16); memset(thi, 0x7F, 16);
        for (int k = 0; k < S; k++) {
            uint16_t cs = (uint16_t)C[k], fq = (uint16_t)F[k];
            uint16_t th = (k + 1 < S) ? (uint16_t)(C[k + 1] - 1) : 0x7FFF;
            clo[k] = (uint8_t)cs; chi[k] = (uint8_t)(cs >> 8);
            flo[k] = (uint8_t)fq; fhi[k] = (uint8_t)(fq >> 8);
            tlo[k] = (uint8_t)th; thi[k] = (uint8_t)(th >> 8);
        }
        const __m512i cum_lo = _mm512_broadcast_i32x4(_mm_loadu_si128((const __m128i *)clo));
        const __m512i cum_hi = _mm512_broadcast_i32x4(_mm_loadu_si128((const __m128i *)chi));
        const __m512i fq_lo  = _mm512_broadcast_i32x4(_mm_loadu_si128((const __m128i *)flo));
        const __m512i fq_hi  = _mm512_broadcast_i32x4(_mm_loadu_si128((const __m128i *)fhi));
        const __m512i thr_lo = _mm512_broadcast_i32x4(_mm_loadu_si128((const __m128i *)tlo));
        const __m512i thr_hi = _mm512_broadcast_i32x4(_mm_loadu_si128((const __m128i *)thi));
        const __m512i thr7   = _mm512_set1_epi16((8 < S) ? (int16_t)(C[8] - 1) : 0x7FFF);
        const __m512i b4 = _mm512_set1_epi16(0x0404), b3 = _mm512_set1_epi16(0x0303);
        const __m512i b2 = _mm512_set1_epi16(0x0202), b1 = _mm512_set1_epi16(0x0101);
        const __m512i c1 = _mm512_set1_epi16(1);
        __m512i thr_cmp[7];
        if (S <= 8) {
            for (int k = 0; k < 7; k++)
                thr_cmp[k] = _mm512_set1_epi16((k + 1 < S) ? (int16_t)(C[k + 1] - 1) : 0x7FFF);
        }

        __m512i Z0 = _mm512_loadu_si512((const void *)(X + 0));
        __m512i Z1 = _mm512_loadu_si512((const void *)(X + 16));
        for (int64_t s = 0; s < n2; s += IL_W) {
            __m512i slot16 = _mm512_permutexvar_epi64(perm_deint,
                _mm512_packs_epi32(_mm512_and_si512(Z0, mk32), _mm512_and_si512(Z1, mk32)));
            __m512i sy16, idx;
            if (S <= 8) {
                sy16 = _mm512_maskz_set1_epi16(_mm512_cmpgt_epi16_mask(slot16, thr_cmp[0]), 1);
                if (S > 2) sy16 = _mm512_mask_add_epi16(sy16, _mm512_cmpgt_epi16_mask(slot16, thr_cmp[1]), sy16, c1);
                if (S > 3) sy16 = _mm512_mask_add_epi16(sy16, _mm512_cmpgt_epi16_mask(slot16, thr_cmp[2]), sy16, c1);
                if (S > 4) sy16 = _mm512_mask_add_epi16(sy16, _mm512_cmpgt_epi16_mask(slot16, thr_cmp[3]), sy16, c1);
                if (S > 5) sy16 = _mm512_mask_add_epi16(sy16, _mm512_cmpgt_epi16_mask(slot16, thr_cmp[4]), sy16, c1);
                if (S > 6) sy16 = _mm512_mask_add_epi16(sy16, _mm512_cmpgt_epi16_mask(slot16, thr_cmp[5]), sy16, c1);
                if (S > 7) sy16 = _mm512_mask_add_epi16(sy16, _mm512_cmpgt_epi16_mask(slot16, thr_cmp[6]), sy16, c1);
                idx = _mm512_or_si512(sy16, _mm512_slli_epi16(sy16, 8));
            } else {
                idx = _mm512_maskz_set1_epi16(_mm512_cmpgt_epi16_mask(slot16, thr7), 0x0808);
                __m512i q4 = _mm512_or_si512(idx, b3);
                __m512i t4 = _mm512_mask_mov_epi8(_mm512_shuffle_epi8(thr_lo, q4), odd_bytes, _mm512_shuffle_epi8(thr_hi, q4));
                idx = _mm512_mask_add_epi16(idx, _mm512_cmpgt_epi16_mask(slot16, t4), idx, b4);
                __m512i q2 = _mm512_or_si512(idx, b1);
                __m512i t2 = _mm512_mask_mov_epi8(_mm512_shuffle_epi8(thr_lo, q2), odd_bytes, _mm512_shuffle_epi8(thr_hi, q2));
                idx = _mm512_mask_add_epi16(idx, _mm512_cmpgt_epi16_mask(slot16, t2), idx, b2);
                __m512i t1 = _mm512_mask_mov_epi8(_mm512_shuffle_epi8(thr_lo, idx), odd_bytes, _mm512_shuffle_epi8(thr_hi, idx));
                idx = _mm512_mask_add_epi16(idx, _mm512_cmpgt_epi16_mask(slot16, t1), idx, b1);
                sy16 = _mm512_and_si512(idx, _mm512_set1_epi16(0x00FF));
            }
            _mm512_storeu_si512((void *)(sym + s), sy16);

            __m512i fq16  = _mm512_mask_mov_epi8(_mm512_shuffle_epi8(fq_lo, idx),  odd_bytes, _mm512_shuffle_epi8(fq_hi, idx));
            __m512i cum16 = _mm512_mask_mov_epi8(_mm512_shuffle_epi8(cum_lo, idx), odd_bytes, _mm512_shuffle_epi8(cum_hi, idx));
            __m512i rem16 = _mm512_sub_epi16(slot16, cum16);

            Z0 = _mm512_add_epi32(_mm512_mullo_epi32(_mm512_cvtepu16_epi32(_mm512_castsi512_si256(fq16)), _mm512_srl_epi32(Z0, sh)),
                                  _mm512_cvtepu16_epi32(_mm512_castsi512_si256(rem16)));
            Z1 = _mm512_add_epi32(_mm512_mullo_epi32(_mm512_cvtepu16_epi32(_mm512_extracti64x4_epi64(fq16, 1)), _mm512_srl_epi32(Z1, sh)),
                                  _mm512_cvtepu16_epi32(_mm512_extracti64x4_epi64(rem16, 1)));
            REFILL_ZMM(Z0, 0, 1);
            REFILL_ZMM(Z1, 2, 3);
        }
        _mm512_storeu_si512((void *)(X + 0), Z0);
        _mm512_storeu_si512((void *)(X + 16), Z1);
        return 1;
    }

    /* Fast Path B2: Single-context 17 <= S <= 32 via parallel 2-window in-lane VPSHUFB (2 cycles/step!) */
    if (nct == 1 && S <= 32 && tl <= 14) {
        uint8_t clo0[16] = {0}, chi0[16] = {0}, flo0[16] = {0}, fhi0[16] = {0}, tlo0[16], thi0[16];
        uint8_t clo1[16] = {0}, chi1[16] = {0}, flo1[16] = {0}, fhi1[16] = {0}, tlo1[16], thi1[16];
        memset(tlo0, 0xFF, 16); memset(thi0, 0x7F, 16);
        memset(tlo1, 0xFF, 16); memset(thi1, 0x7F, 16);
        for (int k = 0; k < 16; k++) {
            uint16_t cs0 = (uint16_t)C[k], fq0 = (uint16_t)F[k], th0 = (uint16_t)(C[k + 1] - 1);
            clo0[k] = (uint8_t)cs0; chi0[k] = (uint8_t)(cs0 >> 8);
            flo0[k] = (uint8_t)fq0; fhi0[k] = (uint8_t)(fq0 >> 8);
            tlo0[k] = (uint8_t)th0; thi0[k] = (uint8_t)(th0 >> 8);
            if (16 + k < S) {
                uint16_t cs1 = (uint16_t)C[16 + k], fq1 = (uint16_t)F[16 + k];
                uint16_t th1 = (17 + k < S) ? (uint16_t)(C[17 + k] - 1) : 0x7FFF;
                clo1[k] = (uint8_t)cs1; chi1[k] = (uint8_t)(cs1 >> 8);
                flo1[k] = (uint8_t)fq1; fhi1[k] = (uint8_t)(fq1 >> 8);
                tlo1[k] = (uint8_t)th1; thi1[k] = (uint8_t)(th1 >> 8);
            }
        }
        const __m512i cum0_lo = _mm512_broadcast_i32x4(_mm_loadu_si128((const __m128i *)clo0));
        const __m512i cum0_hi = _mm512_broadcast_i32x4(_mm_loadu_si128((const __m128i *)chi0));
        const __m512i cum1_lo = _mm512_broadcast_i32x4(_mm_loadu_si128((const __m128i *)clo1));
        const __m512i cum1_hi = _mm512_broadcast_i32x4(_mm_loadu_si128((const __m128i *)chi1));
        const __m512i fq0_lo  = _mm512_broadcast_i32x4(_mm_loadu_si128((const __m128i *)flo0));
        const __m512i fq0_hi  = _mm512_broadcast_i32x4(_mm_loadu_si128((const __m128i *)fhi0));
        const __m512i fq1_lo  = _mm512_broadcast_i32x4(_mm_loadu_si128((const __m128i *)flo1));
        const __m512i fq1_hi  = _mm512_broadcast_i32x4(_mm_loadu_si128((const __m128i *)fhi1));
        const __m512i thr0_lo = _mm512_broadcast_i32x4(_mm_loadu_si128((const __m128i *)tlo0));
        const __m512i thr0_hi = _mm512_broadcast_i32x4(_mm_loadu_si128((const __m128i *)thi0));
        const __m512i thr1_lo = _mm512_broadcast_i32x4(_mm_loadu_si128((const __m128i *)tlo1));
        const __m512i thr1_hi = _mm512_broadcast_i32x4(_mm_loadu_si128((const __m128i *)thi1));
        const __m512i thr15   = _mm512_set1_epi16((int16_t)(C[16] - 1));
        const __m512i thr7    = _mm512_set1_epi16((int16_t)(C[8] - 1));
        const __m512i thr23   = _mm512_set1_epi16((24 < S) ? (int16_t)(C[24] - 1) : 0x7FFF);
        const __m512i b4 = _mm512_set1_epi16(0x0404), b3 = _mm512_set1_epi16(0x0303);
        const __m512i b2 = _mm512_set1_epi16(0x0202), b1 = _mm512_set1_epi16(0x0101);
        const __m512i c16 = _mm512_set1_epi16(16);

        __m512i Z0 = _mm512_loadu_si512((const void *)(X + 0));
        __m512i Z1 = _mm512_loadu_si512((const void *)(X + 16));
        for (int64_t s = 0; s < n2; s += IL_W) {
            __m512i slot16 = _mm512_permutexvar_epi64(perm_deint,
                _mm512_packs_epi32(_mm512_and_si512(Z0, mk32), _mm512_and_si512(Z1, mk32)));
            __mmask32 is_hi = _mm512_cmpgt_epi16_mask(slot16, thr15);
            __m512i t8 = _mm512_mask_mov_epi16(thr7, is_hi, thr23);
            __m512i idx = _mm512_maskz_set1_epi16(_mm512_cmpgt_epi16_mask(slot16, t8), 0x0808);

            __m512i q4 = _mm512_or_si512(idx, b3);
            __m512i t4_0 = _mm512_mask_mov_epi8(_mm512_shuffle_epi8(thr0_lo, q4), odd_bytes, _mm512_shuffle_epi8(thr0_hi, q4));
            __m512i t4_1 = _mm512_mask_mov_epi8(_mm512_shuffle_epi8(thr1_lo, q4), odd_bytes, _mm512_shuffle_epi8(thr1_hi, q4));
            idx = _mm512_mask_add_epi16(idx, _mm512_cmpgt_epi16_mask(slot16, _mm512_mask_mov_epi16(t4_0, is_hi, t4_1)), idx, b4);

            __m512i q2 = _mm512_or_si512(idx, b1);
            __m512i t2_0 = _mm512_mask_mov_epi8(_mm512_shuffle_epi8(thr0_lo, q2), odd_bytes, _mm512_shuffle_epi8(thr0_hi, q2));
            __m512i t2_1 = _mm512_mask_mov_epi8(_mm512_shuffle_epi8(thr1_lo, q2), odd_bytes, _mm512_shuffle_epi8(thr1_hi, q2));
            idx = _mm512_mask_add_epi16(idx, _mm512_cmpgt_epi16_mask(slot16, _mm512_mask_mov_epi16(t2_0, is_hi, t2_1)), idx, b2);

            __m512i t1_0 = _mm512_mask_mov_epi8(_mm512_shuffle_epi8(thr0_lo, idx), odd_bytes, _mm512_shuffle_epi8(thr0_hi, idx));
            __m512i t1_1 = _mm512_mask_mov_epi8(_mm512_shuffle_epi8(thr1_lo, idx), odd_bytes, _mm512_shuffle_epi8(thr1_hi, idx));
            idx = _mm512_mask_add_epi16(idx, _mm512_cmpgt_epi16_mask(slot16, _mm512_mask_mov_epi16(t1_0, is_hi, t1_1)), idx, b1);

            __m512i sy16 = _mm512_and_si512(idx, _mm512_set1_epi16(0x00FF));
            sy16 = _mm512_mask_add_epi16(sy16, is_hi, sy16, c16);
            _mm512_storeu_si512((void *)(sym + s), sy16);

            __m512i fq_0  = _mm512_mask_mov_epi8(_mm512_shuffle_epi8(fq0_lo, idx),  odd_bytes, _mm512_shuffle_epi8(fq0_hi, idx));
            __m512i fq_1  = _mm512_mask_mov_epi8(_mm512_shuffle_epi8(fq1_lo, idx),  odd_bytes, _mm512_shuffle_epi8(fq1_hi, idx));
            __m512i fq16  = _mm512_mask_mov_epi16(fq_0, is_hi, fq_1);
            __m512i cm_0  = _mm512_mask_mov_epi8(_mm512_shuffle_epi8(cum0_lo, idx), odd_bytes, _mm512_shuffle_epi8(cum0_hi, idx));
            __m512i cm_1  = _mm512_mask_mov_epi8(_mm512_shuffle_epi8(cum1_lo, idx), odd_bytes, _mm512_shuffle_epi8(cum1_hi, idx));
            __m512i cum16 = _mm512_mask_mov_epi16(cm_0, is_hi, cm_1);
            __m512i rem16 = _mm512_sub_epi16(slot16, cum16);

            Z0 = _mm512_add_epi32(_mm512_mullo_epi32(_mm512_cvtepu16_epi32(_mm512_castsi512_si256(fq16)), _mm512_srl_epi32(Z0, sh)),
                                  _mm512_cvtepu16_epi32(_mm512_castsi512_si256(rem16)));
            Z1 = _mm512_add_epi32(_mm512_mullo_epi32(_mm512_cvtepu16_epi32(_mm512_extracti64x4_epi64(fq16, 1)), _mm512_srl_epi32(Z1, sh)),
                                  _mm512_cvtepu16_epi32(_mm512_extracti64x4_epi64(rem16, 1)));
            REFILL_ZMM(Z0, 0, 1);
            REFILL_ZMM(Z1, 2, 3);
        }
        _mm512_storeu_si512((void *)(X + 0), Z0);
        _mm512_storeu_si512((void *)(X + 16), Z1);
        return 1;
    }

    /* Fast Path B3: Single-context 33 <= S <= 64 via parallel 8-ary compare + VPERMT2W (0 LUT build, 0 gather!) */
    if (nct == 1 && S <= 64 && tl <= 14) {
        uint16_t cum_arr[64] = {0}, fq_arr[64] = {0}, thr_arr[64];
        for (int k = 0; k < 64; k++) {
            cum_arr[k] = (k < S) ? (uint16_t)C[k] : 0;
            fq_arr[k]  = (k < S) ? (uint16_t)F[k] : 0;
            thr_arr[k] = (k + 1 < S) ? (uint16_t)(C[k + 1] - 1) : 0x7FFF;
        }
        const __m512i cum_lo = _mm512_loadu_si512((const void *)(cum_arr + 0));
        const __m512i cum_hi = _mm512_loadu_si512((const void *)(cum_arr + 32));
        const __m512i fq_lo  = _mm512_loadu_si512((const void *)(fq_arr + 0));
        const __m512i fq_hi  = _mm512_loadu_si512((const void *)(fq_arr + 32));
        const __m512i thr_lo = _mm512_loadu_si512((const void *)(thr_arr + 0));
        const __m512i thr_hi = _mm512_loadu_si512((const void *)(thr_arr + 32));
        __m512i grp_thr[7];
        for (int g = 0; g < 7; g++) grp_thr[g] = _mm512_set1_epi16((int16_t)thr_arr[g * 8 + 7]);
        const __m512i c8 = _mm512_set1_epi16(8), c4 = _mm512_set1_epi16(4), c3 = _mm512_set1_epi16(3);
        const __m512i c2 = _mm512_set1_epi16(2), c1 = _mm512_set1_epi16(1);

        __m512i Z0 = _mm512_loadu_si512((const void *)(X + 0));
        __m512i Z1 = _mm512_loadu_si512((const void *)(X + 16));
        for (int64_t s = 0; s < n2; s += IL_W) {
            __m512i slot16 = _mm512_permutexvar_epi64(perm_deint,
                _mm512_packs_epi32(_mm512_and_si512(Z0, mk32), _mm512_and_si512(Z1, mk32)));
            __m512i sy16 = _mm512_maskz_set1_epi16(_mm512_cmpgt_epi16_mask(slot16, grp_thr[0]), 8);
            sy16 = _mm512_mask_add_epi16(sy16, _mm512_cmpgt_epi16_mask(slot16, grp_thr[1]), sy16, c8);
            sy16 = _mm512_mask_add_epi16(sy16, _mm512_cmpgt_epi16_mask(slot16, grp_thr[2]), sy16, c8);
            sy16 = _mm512_mask_add_epi16(sy16, _mm512_cmpgt_epi16_mask(slot16, grp_thr[3]), sy16, c8);
            if (S > 40) sy16 = _mm512_mask_add_epi16(sy16, _mm512_cmpgt_epi16_mask(slot16, grp_thr[4]), sy16, c8);
            if (S > 48) sy16 = _mm512_mask_add_epi16(sy16, _mm512_cmpgt_epi16_mask(slot16, grp_thr[5]), sy16, c8);
            if (S > 56) sy16 = _mm512_mask_add_epi16(sy16, _mm512_cmpgt_epi16_mask(slot16, grp_thr[6]), sy16, c8);

            __m512i t4 = _mm512_permutex2var_epi16(thr_lo, _mm512_or_si512(sy16, c3), thr_hi);
            sy16 = _mm512_mask_add_epi16(sy16, _mm512_cmpgt_epi16_mask(slot16, t4), sy16, c4);
            __m512i t2 = _mm512_permutex2var_epi16(thr_lo, _mm512_or_si512(sy16, c1), thr_hi);
            sy16 = _mm512_mask_add_epi16(sy16, _mm512_cmpgt_epi16_mask(slot16, t2), sy16, c2);
            __m512i t1 = _mm512_permutex2var_epi16(thr_lo, sy16, thr_hi);
            sy16 = _mm512_mask_add_epi16(sy16, _mm512_cmpgt_epi16_mask(slot16, t1), sy16, c1);
            _mm512_storeu_si512((void *)(sym + s), sy16);

            __m512i fq16  = _mm512_permutex2var_epi16(fq_lo, sy16, fq_hi);
            __m512i cum16 = _mm512_permutex2var_epi16(cum_lo, sy16, cum_hi);
            __m512i rem16 = _mm512_sub_epi16(slot16, cum16);

            Z0 = _mm512_add_epi32(_mm512_mullo_epi32(_mm512_cvtepu16_epi32(_mm512_castsi512_si256(fq16)), _mm512_srl_epi32(Z0, sh)),
                                  _mm512_cvtepu16_epi32(_mm512_castsi512_si256(rem16)));
            Z1 = _mm512_add_epi32(_mm512_mullo_epi32(_mm512_cvtepu16_epi32(_mm512_extracti64x4_epi64(fq16, 1)), _mm512_srl_epi32(Z1, sh)),
                                  _mm512_cvtepu16_epi32(_mm512_extracti64x4_epi64(rem16, 1)));
            REFILL_ZMM(Z0, 0, 1);
            REFILL_ZMM(Z1, 2, 3);
        }
        _mm512_storeu_si512((void *)(X + 0), Z0);
        _mm512_storeu_si512((void *)(X + 16), Z1);
        return 1;
    }

    /* Fast Path C: Multi-context 8x8 or 4x16 in TWO ZMM registers via VPERMT2W (64 entries, 0 gather!) */
    if (tl <= 14 && ((nct <= 8 && S <= 8) || (nct <= 4 && S <= 16))) {
        int stride_sh = (S <= 4) ? 2 : ((S <= 8) ? 3 : 4);
        int stride = 1 << stride_sh;
        uint16_t cum_arr[64] = {0}, fq_arr[64] = {0}, thr_arr[64];
        for (int k = 0; k < 64; k++) thr_arr[k] = 0x7FFF;
        for (int c = 0; c < nct; c++) {
            for (int s = 0; s < S; s++) {
                int idx = c * stride + s;
                cum_arr[idx] = (uint16_t)C[c * S + s];
                fq_arr[idx]  = (uint16_t)F[c * S + s];
                thr_arr[idx] = (s + 1 < S) ? (uint16_t)(C[c * S + s + 1] - 1) : 0x7FFF;
            }
        }
        const __m512i cum_lo = _mm512_loadu_si512((const void *)(cum_arr + 0));
        const __m512i cum_hi = _mm512_loadu_si512((const void *)(cum_arr + 32));
        const __m512i fq_lo  = _mm512_loadu_si512((const void *)(fq_arr + 0));
        const __m512i fq_hi  = _mm512_loadu_si512((const void *)(fq_arr + 32));
        const __m512i thr_lo = _mm512_loadu_si512((const void *)(thr_arr + 0));
        const __m512i thr_hi = _mm512_loadu_si512((const void *)(thr_arr + 32));
        const __m512i c7 = _mm512_set1_epi16(7), c4 = _mm512_set1_epi16(4), c3 = _mm512_set1_epi16(3);
        const __m512i c2 = _mm512_set1_epi16(2), c1 = _mm512_set1_epi16(1);

        __m512i Z0 = _mm512_loadu_si512((const void *)(X + 0));
        __m512i Z1 = _mm512_loadu_si512((const void *)(X + 16));
        for (int64_t s = 0; s < n2; s += IL_W) {
            __m512i slot16 = _mm512_permutexvar_epi64(perm_deint,
                _mm512_packs_epi32(_mm512_and_si512(Z0, mk32), _mm512_and_si512(Z1, mk32)));
            __m512i cbase = ctx ? _mm512_slli_epi16(_mm512_cvtepu8_epi16(_mm256_loadu_si256((const __m256i *)(ctx + s))), stride_sh)
                                : _mm512_setzero_si512();
            __m512i sy16 = _mm512_setzero_si512();
            if (stride == 16) {
                __m512i t8 = _mm512_permutex2var_epi16(thr_lo, _mm512_or_si512(cbase, c7), thr_hi);
                sy16 = _mm512_maskz_set1_epi16(_mm512_cmpgt_epi16_mask(slot16, t8), 8);
            }
            if (stride >= 8) {
                __m512i t4 = _mm512_permutex2var_epi16(thr_lo, _mm512_or_si512(_mm512_or_si512(cbase, sy16), c3), thr_hi);
                sy16 = _mm512_mask_add_epi16(sy16, _mm512_cmpgt_epi16_mask(slot16, t4), sy16, c4);
            }
            __m512i idx = _mm512_or_si512(cbase, sy16);
            __m512i t2 = _mm512_permutex2var_epi16(thr_lo, _mm512_or_si512(idx, c1), thr_hi);
            sy16 = _mm512_mask_add_epi16(sy16, _mm512_cmpgt_epi16_mask(slot16, t2), sy16, c2);
            idx = _mm512_or_si512(cbase, sy16);
            __m512i t1 = _mm512_permutex2var_epi16(thr_lo, idx, thr_hi);
            sy16 = _mm512_mask_add_epi16(sy16, _mm512_cmpgt_epi16_mask(slot16, t1), sy16, c1);
            _mm512_storeu_si512((void *)(sym + s), sy16);

            idx = _mm512_or_si512(cbase, sy16);
            __m512i fq16  = _mm512_permutex2var_epi16(fq_lo, idx, fq_hi);
            __m512i cum16 = _mm512_permutex2var_epi16(cum_lo, idx, cum_hi);
            __m512i rem16 = _mm512_sub_epi16(slot16, cum16);

            Z0 = _mm512_add_epi32(_mm512_mullo_epi32(_mm512_cvtepu16_epi32(_mm512_castsi512_si256(fq16)), _mm512_srl_epi32(Z0, sh)),
                                  _mm512_cvtepu16_epi32(_mm512_castsi512_si256(rem16)));
            Z1 = _mm512_add_epi32(_mm512_mullo_epi32(_mm512_cvtepu16_epi32(_mm512_extracti64x4_epi64(fq16, 1)), _mm512_srl_epi32(Z1, sh)),
                                  _mm512_cvtepu16_epi32(_mm512_extracti64x4_epi64(rem16, 1)));
            REFILL_ZMM(Z0, 0, 1);
            REFILL_ZMM(Z1, 2, 3);
        }
        _mm512_storeu_si512((void *)(X + 0), Z0);
        _mm512_storeu_si512((void *)(X + 16), Z1);
        return 1;
    }

#undef REFILL_ZMM
    return 0;
}

static AURA_TGT_AVX512 int dec_rans_lut_avx512(int tl, const uint32_t *T, const uint8_t *ctx,
                                                  int64_t n2, uint32_t *X, const uint8_t **p,
                                                  const uint8_t *const *pend, uint16_t *sym) {
    const uint32_t mask = (1u << tl) - 1;
    const __m512i mk32 = _mm512_set1_epi32((int)mask);
    const __m512i one  = _mm512_set1_epi32(1);
    const __m512i lo16 = _mm512_set1_epi32(0xffff);
    const __m128i sh   = _mm_cvtsi32_si128(tl);
    const __m512i perm_deint = _mm512_setr_epi64(0, 2, 4, 6, 1, 3, 5, 7);
    __m512i Z0 = _mm512_loadu_si512((const void *)(X + 0));
    __m512i Z1 = _mm512_loadu_si512((const void *)(X + 16));

    for (int64_t s = 0; s < n2; s += IL_W) {
        __m512i idx0 = _mm512_and_si512(Z0, mk32);
        __m512i idx1 = _mm512_and_si512(Z1, mk32);
        if (ctx) {
            __m512i c0 = _mm512_cvtepu8_epi32(_mm_loadu_si128((const __m128i *)(ctx + s)));
            __m512i c1 = _mm512_cvtepu8_epi32(_mm_loadu_si128((const __m128i *)(ctx + s + 16)));
            idx0 = _mm512_or_si512(idx0, _mm512_sll_epi32(c0, sh));
            idx1 = _mm512_or_si512(idx1, _mm512_sll_epi32(c1, sh));
        }
        __m512i e0 = _mm512_i32gather_epi32(idx0, (const void *)T, 4);
        __m512i e1 = _mm512_i32gather_epi32(idx1, (const void *)T, 4);
        __m512i fq0 = _mm512_add_epi32(_mm512_and_si512(_mm512_srl_epi32(e0, sh), mk32), one);
        __m512i fq1 = _mm512_add_epi32(_mm512_and_si512(_mm512_srl_epi32(e1, sh), mk32), one);
        Z0 = _mm512_add_epi32(_mm512_mullo_epi32(fq0, _mm512_srl_epi32(Z0, sh)), _mm512_and_si512(e0, mk32));
        Z1 = _mm512_add_epi32(_mm512_mullo_epi32(fq1, _mm512_srl_epi32(Z1, sh)), _mm512_and_si512(e1, mk32));
        __m512i sy16 = _mm512_permutexvar_epi64(perm_deint,
            _mm512_packus_epi32(_mm512_srli_epi32(e0, 24), _mm512_srli_epi32(e1, 24)));
        _mm512_storeu_si512((void *)(sym + s), sy16);

        for (int z = 0; z < 2; z++) {
            __m512i Z = z ? Z1 : Z0;
            __mmask16 m01 = _mm512_cmple_epu32_mask(Z, lo16);
            unsigned m0 = (unsigned)m01 & 0xFFu, m1 = ((unsigned)m01 >> 8) & 0xFFu;
            int s0 = 2 * z, s1 = 2 * z + 1;
            __m256i wd0 = _mm256_setzero_si256(), wd1 = _mm256_setzero_si256();
            if (__builtin_expect(pend[s0] - p[s0] >= 16, 1)) {
                wd0 = _mm256_permutevar8x32_epi32(_mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)p[s0])),
                                                  _mm256_loadu_si256((const __m256i *)g_il_lut[m0]));
                p[s0] += 2 * __builtin_popcount(m0);
            } else if (m0) {
                int need0 = 2 * __builtin_popcount(m0);
                if (pend[s0] - p[s0] < need0) return -1;
                uint8_t tmp0[16] = {0};
                memcpy(tmp0, p[s0], (size_t)(pend[s0] - p[s0] < 16 ? pend[s0] - p[s0] : 16));
                wd0 = _mm256_permutevar8x32_epi32(_mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)tmp0)),
                                                  _mm256_loadu_si256((const __m256i *)g_il_lut[m0]));
                p[s0] += need0;
            }
            if (__builtin_expect(pend[s1] - p[s1] >= 16, 1)) {
                wd1 = _mm256_permutevar8x32_epi32(_mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)p[s1])),
                                                  _mm256_loadu_si256((const __m256i *)g_il_lut[m1]));
                p[s1] += 2 * __builtin_popcount(m1);
            } else if (m1) {
                int need1 = 2 * __builtin_popcount(m1);
                if (pend[s1] - p[s1] < need1) return -1;
                uint8_t tmp1[16] = {0};
                memcpy(tmp1, p[s1], (size_t)(pend[s1] - p[s1] < 16 ? pend[s1] - p[s1] : 16));
                wd1 = _mm256_permutevar8x32_epi32(_mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)tmp1)),
                                                  _mm256_loadu_si256((const __m256i *)g_il_lut[m1]));
                p[s1] += need1;
            }
            __m512i wd01 = _mm512_inserti64x4(_mm512_castsi256_si512(wd0), wd1, 1);
            Z = _mm512_mask_mov_epi32(Z, m01, _mm512_or_si512(_mm512_slli_epi32(Z, 16), wd01));
            if (z) Z1 = Z; else Z0 = Z;
        }
    }
    _mm512_storeu_si512((void *)(X + 0), Z0);
    _mm512_storeu_si512((void *)(X + 16), Z1);
    return 0;
}
#endif

static pthread_key_t g_rans_lut_key;
static pthread_once_t g_rans_lut_once = PTHREAD_ONCE_INIT;
static void rans_lut_key_init(void) { pthread_key_create(&g_rans_lut_key, free); }
static uint32_t *get_tls_rans_lut(void) {
    pthread_once(&g_rans_lut_once, rans_lut_key_init);
    uint32_t *p = (uint32_t *)pthread_getspecific(g_rans_lut_key);
    if (!p) {
        p = (uint32_t *)malloc(sizeof(uint32_t) * 65536);
        if (p) pthread_setspecific(g_rans_lut_key, p);
    }
    return p;
}

#if defined(AURA_X86)
/* AVX2 32-way rANS decoder for small alphabets, without vpgatherdd: S == 2 with up to 8 contexts, S <= 16 with
   one context, S <= 4 with up to 4. Returns 1 if handled, 0 to fall back, -1 on a corrupt stream. */
static AURA_TGT_AVX2 int dec_rans_shuf32_avx2(int tl, const uint32_t *F, const uint32_t *C, int S,
                                              const uint8_t *ctx, int nct, int64_t n2, uint32_t *X,
                                              const uint8_t **p, const uint8_t *const *pend, uint16_t *sym) {
    const uint32_t mask = (1u << tl) - 1;
    /* Fast Path A: Binary alphabet (S == 2, nct <= 8) via vpermd threshold compare */
    if (S == 2 && nct <= 8) {
        uint32_t f0_arr[8] = {0};
        for (int c = 0; c < nct; c++) f0_arr[c] = F[c * 2 + 0];
        __m256i f0v = _mm256_loadu_si256((const __m256i *)f0_arr);
        __m256i V[4];
        for (int v = 0; v < 4; v++) V[v] = _mm256_loadu_si256((const __m256i *)(X + 8 * v));
        const __m256i mk_ = _mm256_set1_epi32((int)mask), one = _mm256_set1_epi32(1), lo16 = _mm256_set1_epi32(0xffff);
        const __m256i mtot = _mm256_set1_epi32((int)(1u << tl));
        const __m128i sh = _mm_cvtsi32_si128(tl);
        for (int64_t s = 0; s < n2; s += IL_W) {
            for (int v = 0; v < 4; v++) {
                int64_t row = s + 8 * v;
                __m256i c8 = ctx ? _mm256_cvtepu8_epi32(_mm_loadl_epi64((const __m128i *)(ctx + row))) : _mm256_setzero_si256();
                __m256i fz = _mm256_permutevar8x32_epi32(f0v, c8);
                __m256i slot = _mm256_and_si256(V[v], mk_);
                __m256i is0 = _mm256_cmpgt_epi32(fz, slot);
                __m256i fq = _mm256_blendv_epi8(_mm256_sub_epi32(mtot, fz), fz, is0);
                __m256i st = _mm256_andnot_si256(is0, fz);
                V[v] = _mm256_add_epi32(_mm256_mullo_epi32(fq, _mm256_srl_epi32(V[v], sh)), _mm256_sub_epi32(slot, st));
                __m256i sy = _mm256_andnot_si256(is0, one);
                _mm_storeu_si128((__m128i *)(sym + row), _mm_packus_epi32(_mm256_castsi256_si128(sy), _mm256_extracti128_si256(sy, 1)));
                __m256i lt = _mm256_cmpeq_epi32(_mm256_min_epu32(V[v], lo16), V[v]);
                int m = _mm256_movemask_ps(_mm256_castsi256_ps(lt));
                if (__builtin_expect(pend[v] - p[v] >= 16, 1)) {
                    __m128i raw = _mm_loadu_si128((const __m128i *)p[v]);
                    __m256i wd = _mm256_permutevar8x32_epi32(_mm256_cvtepu16_epi32(raw), _mm256_loadu_si256((const __m256i *)g_il_lut[m]));
                    V[v] = _mm256_blendv_epi8(V[v], _mm256_or_si256(_mm256_slli_epi32(V[v], 16), wd), lt);
                    p[v] += 2 * __builtin_popcount((unsigned)m);
                } else if (m) {
                    int need = 2 * __builtin_popcount((unsigned)m);
                    if (pend[v] - p[v] < need) return -1;
                    uint8_t tmp[16] = {0};
                    memcpy(tmp, p[v], (size_t)(pend[v] - p[v] < 16 ? pend[v] - p[v] : 16));
                    __m256i wd = _mm256_permutevar8x32_epi32(_mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)tmp)), _mm256_loadu_si256((const __m256i *)g_il_lut[m]));
                    V[v] = _mm256_blendv_epi8(V[v], _mm256_or_si256(_mm256_slli_epi32(V[v], 16), wd), lt);
                    p[v] += need;
                }
            }
        }
        for (int v = 0; v < 4; v++) _mm256_storeu_si256((__m256i *)(X + 8 * v), V[v]);
        return 1;
    }

    /* Fast Path B: Single-context S <= 16 via VPSHUFB (parallel compare for S <= 8, 4-step VPSHUFB for S <= 16) */
    if (nct == 1 && S <= 16 && tl <= 14) {
        uint8_t clo[16] = {0}, chi[16] = {0}, tlo[16], thi[16], flo[16] = {0}, fhi[16] = {0};
        memset(tlo, 0xFF, 16); memset(thi, 0x7F, 16);
        for (int s = 0; s < S; s++) {
            uint16_t cs = (uint16_t)C[s], fq = (uint16_t)F[s];
            uint16_t th = (s + 1 < S) ? (uint16_t)(C[s + 1] - 1) : 0x7FFF;
            clo[s] = (uint8_t)cs; chi[s] = (uint8_t)(cs >> 8);
            flo[s] = (uint8_t)fq; fhi[s] = (uint8_t)(fq >> 8);
            tlo[s] = (uint8_t)th; thi[s] = (uint8_t)(th >> 8);
        }
        const __m256i cum_lo = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)clo));
        const __m256i cum_hi = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)chi));
        const __m256i fq_lo  = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)flo));
        const __m256i fq_hi  = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)fhi));
        const __m256i thr_lo = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)tlo));
        const __m256i thr_hi = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)thi));
        const __m256i b_hi   = _mm256_set1_epi16((short)0xFF00);
        const __m256i mk32   = _mm256_set1_epi32((int)mask), lo16 = _mm256_set1_epi32(0xffff);
        const __m128i sh     = _mm_cvtsi32_si128(tl);

        __m256i thr_cmp[7];
        if (S <= 8) {
            for (int k = 0; k < 7; k++)
                thr_cmp[k] = _mm256_set1_epi16((k + 1 < S) ? (int16_t)(C[k + 1] - 1) : 0x7FFF);
        }
        const __m256i thr7 = _mm256_set1_epi16((8 < S) ? (int16_t)(C[8] - 1) : 0x7FFF);
        const __m256i b8 = _mm256_set1_epi16(0x0808), b4 = _mm256_set1_epi16(0x0404);
        const __m256i b2 = _mm256_set1_epi16(0x0202), b1 = _mm256_set1_epi16(0x0101), b3 = _mm256_set1_epi16(0x0303);

        __m256i V[4];
        for (int v = 0; v < 4; v++) V[v] = _mm256_loadu_si256((const __m256i *)(X + 8 * v));

        for (int64_t s = 0; s < n2; s += IL_W) {
            for (int h = 0; h < 2; h++) {
                int v0 = 2 * h, v1 = 2 * h + 1;
                __m256i slot16 = _mm256_permute4x64_epi64(
                    _mm256_packs_epi32(_mm256_and_si256(V[v0], mk32), _mm256_and_si256(V[v1], mk32)), 0xD8);
                __m256i sy16, idx;
                if (S <= 8) {
                    __m256i neg_s = _mm256_cmpgt_epi16(slot16, thr_cmp[0]);
                    if (S > 2) neg_s = _mm256_add_epi16(neg_s, _mm256_cmpgt_epi16(slot16, thr_cmp[1]));
                    if (S > 3) neg_s = _mm256_add_epi16(neg_s, _mm256_cmpgt_epi16(slot16, thr_cmp[2]));
                    if (S > 4) neg_s = _mm256_add_epi16(neg_s, _mm256_cmpgt_epi16(slot16, thr_cmp[3]));
                    if (S > 5) neg_s = _mm256_add_epi16(neg_s, _mm256_cmpgt_epi16(slot16, thr_cmp[4]));
                    if (S > 6) neg_s = _mm256_add_epi16(neg_s, _mm256_cmpgt_epi16(slot16, thr_cmp[5]));
                    if (S > 7) neg_s = _mm256_add_epi16(neg_s, _mm256_cmpgt_epi16(slot16, thr_cmp[6]));
                    sy16 = _mm256_sub_epi16(_mm256_setzero_si256(), neg_s);
                    idx  = _mm256_or_si256(sy16, _mm256_slli_epi16(sy16, 8));
                } else {
                    idx = _mm256_and_si256(_mm256_cmpgt_epi16(slot16, thr7), b8);
                    __m256i q4 = _mm256_or_si256(idx, b3);
                    __m256i t4 = _mm256_blendv_epi8(_mm256_shuffle_epi8(thr_lo, q4), _mm256_shuffle_epi8(thr_hi, q4), b_hi);
                    idx = _mm256_or_si256(idx, _mm256_and_si256(_mm256_cmpgt_epi16(slot16, t4), b4));
                    __m256i q2 = _mm256_or_si256(idx, b1);
                    __m256i t2 = _mm256_blendv_epi8(_mm256_shuffle_epi8(thr_lo, q2), _mm256_shuffle_epi8(thr_hi, q2), b_hi);
                    idx = _mm256_or_si256(idx, _mm256_and_si256(_mm256_cmpgt_epi16(slot16, t2), b2));
                    __m256i t1 = _mm256_blendv_epi8(_mm256_shuffle_epi8(thr_lo, idx), _mm256_shuffle_epi8(thr_hi, idx), b_hi);
                    idx = _mm256_or_si256(idx, _mm256_and_si256(_mm256_cmpgt_epi16(slot16, t1), b1));
                    sy16 = _mm256_and_si256(idx, _mm256_set1_epi16(0x00FF));
                }
                _mm256_storeu_si256((__m256i *)(sym + s + 16 * h), sy16);

                __m256i fq16  = _mm256_blendv_epi8(_mm256_shuffle_epi8(fq_lo, idx),  _mm256_shuffle_epi8(fq_hi, idx),  b_hi);
                __m256i cum16 = _mm256_blendv_epi8(_mm256_shuffle_epi8(cum_lo, idx), _mm256_shuffle_epi8(cum_hi, idx), b_hi);
                __m256i rem16 = _mm256_sub_epi16(slot16, cum16);

                V[v0] = _mm256_add_epi32(_mm256_mullo_epi32(_mm256_cvtepu16_epi32(_mm256_castsi256_si128(fq16)), _mm256_srl_epi32(V[v0], sh)),
                                         _mm256_cvtepu16_epi32(_mm256_castsi256_si128(rem16)));
                V[v1] = _mm256_add_epi32(_mm256_mullo_epi32(_mm256_cvtepu16_epi32(_mm256_extracti128_si256(fq16, 1)), _mm256_srl_epi32(V[v1], sh)),
                                         _mm256_cvtepu16_epi32(_mm256_extracti128_si256(rem16, 1)));

                for (int vv = v0; vv <= v1; vv++) {
                    __m256i lt = _mm256_cmpeq_epi32(_mm256_min_epu32(V[vv], lo16), V[vv]);
                    int m = _mm256_movemask_ps(_mm256_castsi256_ps(lt));
                    if (__builtin_expect(pend[vv] - p[vv] >= 16, 1)) {
                        __m128i raw = _mm_loadu_si128((const __m128i *)p[vv]);
                        __m256i wd = _mm256_permutevar8x32_epi32(_mm256_cvtepu16_epi32(raw), _mm256_loadu_si256((const __m256i *)g_il_lut[m]));
                        V[vv] = _mm256_blendv_epi8(V[vv], _mm256_or_si256(_mm256_slli_epi32(V[vv], 16), wd), lt);
                        p[vv] += 2 * __builtin_popcount((unsigned)m);
                    } else if (m) {
                        int need = 2 * __builtin_popcount((unsigned)m);
                        if (pend[vv] - p[vv] < need) return -1;
                        uint8_t tmp[16] = {0};
                        memcpy(tmp, p[vv], (size_t)(pend[vv] - p[vv] < 16 ? pend[vv] - p[vv] : 16));
                        __m256i wd = _mm256_permutevar8x32_epi32(_mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)tmp)), _mm256_loadu_si256((const __m256i *)g_il_lut[m]));
                        V[vv] = _mm256_blendv_epi8(V[vv], _mm256_or_si256(_mm256_slli_epi32(V[vv], 16), wd), lt);
                        p[vv] += need;
                    }
                }
            }
        }
        for (int v = 0; v < 4; v++) _mm256_storeu_si256((__m256i *)(X + 8 * v), V[v]);
        return 1;
    }

    /* Fast Path C: Multi-context 4x4 (nct <= 4, S <= 4 -> 16 entries in ONE VPSHUFB!) */
    if (nct <= 4 && S <= 4 && tl <= 14) {
        uint8_t clo[16] = {0}, chi[16] = {0}, tlo[16], thi[16], flo[16] = {0}, fhi[16] = {0};
        memset(tlo, 0xFF, 16); memset(thi, 0x7F, 16);
        for (int c = 0; c < nct; c++) {
            for (int s = 0; s < S; s++) {
                int idx = c * 4 + s;
                uint16_t cs = (uint16_t)C[c * S + s], fq = (uint16_t)F[c * S + s];
                uint16_t th = (s + 1 < S) ? (uint16_t)(C[c * S + s + 1] - 1) : 0x7FFF;
                clo[idx] = (uint8_t)cs; chi[idx] = (uint8_t)(cs >> 8);
                flo[idx] = (uint8_t)fq; fhi[idx] = (uint8_t)(fq >> 8);
                tlo[idx] = (uint8_t)th; thi[idx] = (uint8_t)(th >> 8);
            }
        }
        const __m256i cum_lo = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)clo));
        const __m256i cum_hi = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)chi));
        const __m256i fq_lo  = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)flo));
        const __m256i fq_hi  = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)fhi));
        const __m256i thr_lo = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)tlo));
        const __m256i thr_hi = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)thi));
        const __m256i m_odd  = _mm256_set1_epi16((short)0x8000), m_even = _mm256_set1_epi16(0x0080);
        const __m256i b2 = _mm256_set1_epi16(2), b1 = _mm256_set1_epi16(1);
        const __m256i mk32 = _mm256_set1_epi32((int)mask), lo16 = _mm256_set1_epi32(0xffff);
        const __m128i sh = _mm_cvtsi32_si128(tl);

        __m256i V[4];
        for (int v = 0; v < 4; v++) V[v] = _mm256_loadu_si256((const __m256i *)(X + 8 * v));
        for (int64_t s = 0; s < n2; s += IL_W) {
            for (int h = 0; h < 2; h++) {
                int v0 = 2 * h, v1 = 2 * h + 1;
                __m256i slot16 = _mm256_permute4x64_epi64(
                    _mm256_packs_epi32(_mm256_and_si256(V[v0], mk32), _mm256_and_si256(V[v1], mk32)), 0xD8);
                __m256i cbase = ctx ? _mm256_slli_epi16(_mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i *)(ctx + s + 16 * h))), 2)
                                    : _mm256_setzero_si256();
                __m256i q2 = _mm256_add_epi16(cbase, b1);
                __m256i t2 = _mm256_or_si256(_mm256_shuffle_epi8(thr_lo, _mm256_or_si256(q2, m_odd)),
                                             _mm256_shuffle_epi8(thr_hi, _mm256_or_si256(_mm256_slli_epi16(q2, 8), m_even)));
                __m256i sy = _mm256_and_si256(_mm256_cmpgt_epi16(slot16, t2), b2);
                __m256i q1 = _mm256_add_epi16(cbase, sy);
                __m256i t1 = _mm256_or_si256(_mm256_shuffle_epi8(thr_lo, _mm256_or_si256(q1, m_odd)),
                                             _mm256_shuffle_epi8(thr_hi, _mm256_or_si256(_mm256_slli_epi16(q1, 8), m_even)));
                sy = _mm256_add_epi16(sy, _mm256_and_si256(_mm256_cmpgt_epi16(slot16, t1), b1));
                _mm256_storeu_si256((__m256i *)(sym + s + 16 * h), sy);

                __m256i idx = _mm256_add_epi16(cbase, sy);
                __m256i ilo = _mm256_or_si256(idx, m_odd), ihi = _mm256_or_si256(_mm256_slli_epi16(idx, 8), m_even);
                __m256i fq16  = _mm256_or_si256(_mm256_shuffle_epi8(fq_lo, ilo),  _mm256_shuffle_epi8(fq_hi, ihi));
                __m256i cum16 = _mm256_or_si256(_mm256_shuffle_epi8(cum_lo, ilo), _mm256_shuffle_epi8(cum_hi, ihi));
                __m256i rem16 = _mm256_sub_epi16(slot16, cum16);

                V[v0] = _mm256_add_epi32(_mm256_mullo_epi32(_mm256_cvtepu16_epi32(_mm256_castsi256_si128(fq16)), _mm256_srl_epi32(V[v0], sh)),
                                         _mm256_cvtepu16_epi32(_mm256_castsi256_si128(rem16)));
                V[v1] = _mm256_add_epi32(_mm256_mullo_epi32(_mm256_cvtepu16_epi32(_mm256_extracti128_si256(fq16, 1)), _mm256_srl_epi32(V[v1], sh)),
                                         _mm256_cvtepu16_epi32(_mm256_extracti128_si256(rem16, 1)));
                for (int vv = v0; vv <= v1; vv++) {
                    __m256i lt = _mm256_cmpeq_epi32(_mm256_min_epu32(V[vv], lo16), V[vv]);
                    int m = _mm256_movemask_ps(_mm256_castsi256_ps(lt));
                    if (__builtin_expect(pend[vv] - p[vv] >= 16, 1)) {
                        __m128i raw = _mm_loadu_si128((const __m128i *)p[vv]);
                        __m256i wd = _mm256_permutevar8x32_epi32(_mm256_cvtepu16_epi32(raw), _mm256_loadu_si256((const __m256i *)g_il_lut[m]));
                        V[vv] = _mm256_blendv_epi8(V[vv], _mm256_or_si256(_mm256_slli_epi32(V[vv], 16), wd), lt);
                        p[vv] += 2 * __builtin_popcount((unsigned)m);
                    } else if (m) {
                        int need = 2 * __builtin_popcount((unsigned)m);
                        if (pend[vv] - p[vv] < need) return -1;
                        uint8_t tmp[16] = {0};
                        memcpy(tmp, p[vv], (size_t)(pend[vv] - p[vv] < 16 ? pend[vv] - p[vv] : 16));
                        __m256i wd = _mm256_permutevar8x32_epi32(_mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)tmp)), _mm256_loadu_si256((const __m256i *)g_il_lut[m]));
                        V[vv] = _mm256_blendv_epi8(V[vv], _mm256_or_si256(_mm256_slli_epi32(V[vv], 16), wd), lt);
                        p[vv] += need;
                    }
                }
            }
        }
        for (int v = 0; v < 4; v++) _mm256_storeu_si256((__m256i *)(X + 8 * v), V[v]);
        return 1;
    }
    return 0;
}

/* AVX2 32-way rANS decoder over a full table T (symbol << 24 | (freq - 1) << tl | offset): 0, or -1 on a
   corrupt stream */
static AURA_TGT_AVX2 int dec_rans_lut_avx2(int tl, const uint32_t *T, const uint8_t *ctx, int64_t n2, uint32_t *X,
                                           const uint8_t **p, const uint8_t *const *pend, uint16_t *sym) {
    const uint32_t mask = (1u << tl) - 1;
    __m256i V[4];
    for (int v = 0; v < 4; v++) V[v] = _mm256_loadu_si256((const __m256i *)(X + 8 * v));
    const __m256i mk_ = _mm256_set1_epi32((int)mask), one = _mm256_set1_epi32(1), lo16 = _mm256_set1_epi32(0xffff);
    const __m128i sh = _mm_cvtsi32_si128(tl);
    for (int64_t s = 0; s < n2; s += IL_W) {
        for (int v = 0; v < 4; v++) {
            int64_t row = s + 8 * v;
            __m256i idx_v = _mm256_and_si256(V[v], mk_);
            if (ctx) {
                __m256i cv = _mm256_cvtepu8_epi32(_mm_loadl_epi64((const __m128i *)(ctx + row)));
                idx_v = _mm256_or_si256(idx_v, _mm256_slli_epi32(cv, tl));
            }
            __m256i e = _mm256_i32gather_epi32((const int *)T, idx_v, 4);
            __m256i fq = _mm256_add_epi32(_mm256_and_si256(_mm256_srl_epi32(e, sh), mk_), one);
            V[v] = _mm256_add_epi32(_mm256_mullo_epi32(fq, _mm256_srl_epi32(V[v], sh)), _mm256_and_si256(e, mk_));
            __m256i sy = _mm256_srli_epi32(e, 24);
            _mm_storeu_si128((__m128i *)(sym + row), _mm_packus_epi32(_mm256_castsi256_si128(sy), _mm256_extracti128_si256(sy, 1)));
            __m256i lt = _mm256_cmpeq_epi32(_mm256_min_epu32(V[v], lo16), V[v]);
            int m = _mm256_movemask_ps(_mm256_castsi256_ps(lt));
            if (__builtin_expect(pend[v] - p[v] >= 16, 1)) {
                __m128i raw = _mm_loadu_si128((const __m128i *)p[v]);
                __m256i wd = _mm256_permutevar8x32_epi32(_mm256_cvtepu16_epi32(raw), _mm256_loadu_si256((const __m256i *)g_il_lut[m]));
                V[v] = _mm256_blendv_epi8(V[v], _mm256_or_si256(_mm256_slli_epi32(V[v], 16), wd), lt);
                p[v] += 2 * __builtin_popcount((unsigned)m);
            } else if (m) {
                int need = 2 * __builtin_popcount((unsigned)m);
                if (pend[v] - p[v] < need) return -1;
                uint8_t tmp[16] = {0};
                memcpy(tmp, p[v], (size_t)(pend[v] - p[v] < 16 ? pend[v] - p[v] : 16));
                __m256i wd = _mm256_permutevar8x32_epi32(_mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)tmp)), _mm256_loadu_si256((const __m256i *)g_il_lut[m]));
                V[v] = _mm256_blendv_epi8(V[v], _mm256_or_si256(_mm256_slli_epi32(V[v], 16), wd), lt);
                p[v] += need;
            }
        }
    }
    for (int v = 0; v < 4; v++) _mm256_storeu_si256((__m256i *)(X + 8 * v), V[v]);
    return 0;
}
#endif

/* Portable 32-way rANS decoder over a full table T: 0, or -1 on a corrupt stream */
static int dec_rans_lut_scalar(int tl, const uint32_t *T, const uint8_t *ctx, int64_t n2, uint32_t *X,
                               const uint8_t **p, const uint8_t *const *pend, uint16_t *sym) {
    const uint32_t mask = (1u << tl) - 1;
    for (int64_t s = 0; s < n2; s += IL_W) {
        for (int v = 0; v < 4; v++) {
            const uint8_t *q = p[v];
            for (int j = 0; j < 8; j++) {
                int k = 8 * v + j;
                int64_t row = s + k;
                uint32_t x = X[k];
                uint32_t c = ctx ? ctx[row] : 0;
                uint32_t e = T[(c << tl) | (x & mask)];
                x = (((e >> tl) & mask) + 1) * (x >> tl) + (e & mask);
                sym[row] = (uint16_t)(e >> 24);
                if (x < (1u << 16)) {
                    if (pend[v] - q < 2) return -1;
                    x = (x << 16) | (uint32_t)q[0] | ((uint32_t)q[1] << 8);
                    q += 2;
                }
                X[k] = x;
            }
            p[v] = q;
        }
    }
    return 0;
}

/* VPSHUFB-Native 32-way ANS Decoder (S <= 16 when nctx==1, or S <= 4 when nctx <= 4, or S==2 when nctx <= 8).
   Zero vpgatherdd! Decodes symbols 0..S-1 across 32 interleaved states in registers. */
static int dec_rans_shuf32_body(int tl, const uint32_t *F, const uint32_t *C, int S,
                                const uint8_t *ctx, int nct, int64_t n2, uint32_t *X,
                                const uint8_t **p, const uint8_t *const *pend, uint16_t *sym) {
    int v = isa();
#if defined(AURA_X86)
    if (v == ISA_AVX512) {
        int r512 = dec_rans_shuf32_avx512(tl, F, C, S, ctx, nct, n2, X, p, pend, sym);
        if (r512 != 0) return r512 > 0 ? 0 : -1;
    }
    if (v >= ISA_AVX2) {
        int r2 = dec_rans_shuf32_avx2(tl, F, C, S, ctx, nct, n2, X, p, pend, sym);
        if (r2 != 0) return r2 > 0 ? 0 : -1;
    }
#elif defined(AURA_ARM64)
    if (v == ISA_NEON && ((S == 2 && nct <= 8) || (tl <= 14 && ((nct == 1 && S <= 16) || (nct <= 4 && S <= 4)))))
        return dec_rans_neon_small(tl, F, C, S, ctx, nct, n2, X, p, pend, sym);
#endif

    /* General L1/L2 table path (per-thread cached heap buffer when <= 256 KB for zero per-block malloc/mmap!) */
    size_t t_entries = (size_t)nct << tl;
    uint32_t *tls_lut = (t_entries <= 65536) ? get_tls_rans_lut() : NULL;
    uint32_t *T = tls_lut ? tls_lut : (uint32_t *)malloc(sizeof(uint32_t) * t_entries);
    if (!T) return -1;
    for (int c = 0; c < nct; c++) {
        uint32_t *Tc = T + ((size_t)c << tl);
        int any_sym = 0;
        for (int s = 0; s < S; s++) {
            uint32_t fs = F[c * S + s];
            if (!fs) continue;
            any_sym = 1;
            uint32_t cs = C[c * S + s];
            uint32_t base = ((uint32_t)s << 24) | ((fs - 1) << tl);
            for (uint32_t k = 0; k < fs; k++) Tc[cs + k] = base | k;
        }
        if (!any_sym) memset(Tc, 0, sizeof(uint32_t) << tl);
    }

    int rc;
#if defined(AURA_X86)
    if (v == ISA_AVX512) rc = dec_rans_lut_avx512(tl, T, ctx, n2, X, p, pend, sym);
    else if (v >= ISA_AVX2) rc = dec_rans_lut_avx2(tl, T, ctx, n2, X, p, pend, sym);
    else
#elif defined(AURA_ARM64)
    if (v == ISA_NEON) rc = dec_rans_neon_table(tl, T, ctx, n2, X, p, pend, sym);
    else
#endif
        rc = dec_rans_lut_scalar(tl, T, ctx, n2, X, p, pend, sym);
    if (T != tls_lut) free(T);
    return rc < 0 ? -1 : 0;
}

#if defined(AURA_X86)
/* Whether every context of ext[0, n) (n >= 32) is below nct (<= 16) and in use: the items checked (a multiple
   of 32), or -1 if one is not */
static AURA_TGT_AVX2 int64_t ctx_bad_avx2(const uint8_t *ext, int64_t n, int nct, const uint8_t *usedc) {
    int64_t i = 0;
    uint8_t bad_lut[16];
    for (int c = 0; c < 16; c++) bad_lut[c] = (c < nct && usedc[c]) ? 0 : 0xFF;
    const __m256i lut_v   = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)bad_lut));
    const __m256i hi_mask = _mm256_set1_epi8((char)0xF0);
    __m256i acc_bad = _mm256_setzero_si256();
    for (; i + 32 <= n; i += 32) {
        __m256i ev = _mm256_loadu_si256((const __m256i *)(ext + i));
        acc_bad = _mm256_or_si256(acc_bad, _mm256_or_si256(_mm256_and_si256(ev, hi_mask), _mm256_shuffle_epi8(lut_v, ev)));
    }
    return _mm256_testz_si256(acc_bad, acc_bad) ? i : -1;
}
#endif

static int dec_rans_il32(BufR *r, uint16_t *sym, int64_t n, int S, const uint8_t *ext, int nctx_in) {
    int tl = br_u8(r);
    if (r->err || tl < IL_LMIN || tl > IL_LMAX || S < 1 || S > 256) return -1;
    int nct = (ext && nctx_in > 1) ? nctx_in : 1;
    if (nct > 64) return -1;
    uint32_t F_stk[2048], C_stk[2048];
    uint32_t *F = ((size_t)nct * (size_t)S <= 2048) ? F_stk : (uint32_t *)calloc((size_t)nct * (size_t)S, sizeof(uint32_t));
    uint32_t *C = ((size_t)nct * (size_t)S <= 2048) ? C_stk : (uint32_t *)calloc((size_t)nct * (size_t)S, sizeof(uint32_t));
    if (F == F_stk) {
        memset(F, 0, (size_t)nct * (size_t)S * sizeof(uint32_t));
        memset(C, 0, (size_t)nct * (size_t)S * sizeof(uint32_t));
    }
    uint8_t usedc[64] = {0};
    if (!F || !C) { if (F != F_stk) free(F); if (C != C_stk) free(C); return -1; }

    for (int c = 0; c < nct; c++) {
        int ok = read_freq_table(r, F + c * S, C + c * S, S, 1u << tl);
        if (ok < 0) { if (F != F_stk) free(F); if (C != C_stk) free(C); return -1; }
        usedc[c] = (uint8_t)ok;
    }
    if (nct > 1) {
        int64_t i = 0;
        int v = isa();
        (void)v;
#if defined(AURA_X86)
        if (v >= ISA_AVX2 && nct <= 16 && n >= 32) {
            i = ctx_bad_avx2(ext, n, nct, usedc);
            if (i < 0) {
                if (F != F_stk) free(F);
                if (C != C_stk) free(C);
                return -1;
            }
        }
#elif defined(AURA_ARM64)
        if (v == ISA_NEON) {
            if (nct <= 16 && n >= 16) {
                uint8_t ok_lut[16]; /* 0xFF for a context in use; TBL gives 0 for any value >= 16 */
                for (int c = 0; c < 16; c++) ok_lut[c] = (c < nct && usedc[c]) ? 0xFF : 0;
                const uint8x16_t lut = vld1q_u8(ok_lut);
                uint8x16_t ok = vdupq_n_u8(0xFF);
                for (; i + 16 <= n; i += 16) ok = vandq_u8(ok, vqtbl1q_u8(lut, vld1q_u8(ext + i)));
                if (vminvq_u8(ok) == 0) {
                    if (F != F_stk) free(F);
                    if (C != C_stk) free(C);
                    return -1;
                }
            }
        }
#endif
        for (; i < n; i++) {
            if (ext[i] >= nct || !usedc[ext[i]]) { if (F != F_stk) free(F); if (C != C_stk) free(C); return -1; }
        }
    } else if (n > 0 && !usedc[0]) { if (F != F_stk) free(F); if (C != C_stk) free(C); return -1; }
    if ((n % IL_W) && !usedc[0]) { if (F != F_stk) free(F); if (C != C_stk) free(C); return -1; }

    if (r->end - r->p < 4 * IL_W) { if (F != F_stk) free(F); if (C != C_stk) free(C); return -1; }
    uint32_t X[IL_W];
    for (int k = 0; k < IL_W; k++) { X[k] = rd32le(r->p); r->p += 4; }
    uint64_t nw[4];
    for (int k = 0; k < 4; k++) nw[k] = br_uv(r);
    if (r->err) { if (F != F_stk) free(F); if (C != C_stk) free(C); return -1; }
    const uint8_t *p[4], *pend[4];
    for (int k = 0; k < 4; k++) {
        if (nw[k] > (uint64_t)(r->end - r->p) / 2) { if (F != F_stk) free(F); if (C != C_stk) free(C); return -1; }
        p[k] = r->p;
        pend[k] = r->p + 2 * nw[k];
        r->p = pend[k];
    }

    int64_t n2 = (n + IL_W - 1) / IL_W * IL_W;
    int64_t full = n / IL_W * IL_W;
    int rc = 0;
    if (full > 0)
        rc = dec_rans_shuf32_body(tl, F, C, S, nct > 1 ? ext : NULL, nct, full, X, p, pend, sym);
    if (rc == 0 && n2 > full) {
        uint8_t cpad[IL_W] = {0};
        uint16_t spad[IL_W];
        if (nct > 1) memcpy(cpad, ext + full, (size_t)(n - full));
        rc = dec_rans_shuf32_body(tl, F, C, S, nct > 1 ? cpad : NULL, nct, IL_W, X, p, pend, spad);
        if (rc == 0) memcpy(sym + full, spad, sizeof(uint16_t) * (size_t)(n - full));
    }
    if (F != F_stk) free(F);
    if (C != C_stk) free(C);
    if (rc < 0) return -1;
    for (int k = 0; k < 4; k++) if (p[k] != pend[k]) return -1;
    for (int k = 0; k < IL_W; k++) if (X[k] != (1u << 16)) return -1;
    return 0;
}

/* Single-stream 8-bit renormalizing rANS fallback for wide alphabets (S > 256) or tiny cold streams (n < 64) */
static int enc_rans_static(BufW *w, const uint16_t *sym, int64_t n, int S) {
    if (S < 1 || S > CDE_SMAX) return -1;
    uint32_t cnt[CDE_SMAX] = {0}, F[CDE_SMAX] = {0};
    RansEncSym et[CDE_SMAX];
    int64_t cap = n * 4 + 64;
    uint8_t *buf = (uint8_t *)malloc((size_t)cap);
    if (!buf) return -1;
    for (int64_t i = 0; i < n; i++) cnt[sym[i]]++;
    quantize_freqs(cnt, S, F, STATIC_TOT);
    uint32_t acc = 0;
    for (int s = 0; s < S; s++) {
        uint32_t f = F[s];
        et[s].f   = f;
        et[s].st  = acc;
        et[s].rcp = f ? (UINT64_MAX / (uint64_t)f) : 0ULL;
        acc += f;
    }
    write_freq_table(w, F, S);

    uint32_t x = 1u << 23;
    uint8_t *p = buf + cap;
    for (int64_t i = n - 1; i >= 0; i--) {
        const RansEncSym *es = &et[sym[i]];
        uint32_t xmax = ((1u << (23 - STATIC_L)) << 8) * es->f;
        while (x >= xmax) { *--p = (uint8_t)x; x >>= 8; }
        uint32_t q = (uint32_t)(((unsigned __int128)((uint64_t)x + 1ULL) * es->rcp) >> 64);
        x = (q << STATIC_L) + (x - q * es->f) + es->st;
    }
    p -= 4;
    p[0] = (uint8_t)x; p[1] = (uint8_t)(x >> 8); p[2] = (uint8_t)(x >> 16); p[3] = (uint8_t)(x >> 24);
    int64_t blen = (buf + cap) - p;
    bw_uv(w, (uint64_t)blen);
    bw_bytes(w, p, blen);
    free(buf);
    return w->err ? -1 : 0;
}

static int dec_rans_static(BufR *r, uint16_t *sym, int64_t n, int S) {
    if (S < 1 || S > CDE_SMAX) return -1;
    uint32_t F[CDE_SMAX + 1] = {0};
    uint32_t C[CDE_SMAX + 2] = {0};
    if (read_freq_table(r, F, C, S, STATIC_TOT) <= 0) return -1;
    C[S] = STATIC_TOT;
    uint64_t blen = br_uv(r);
    if (r->err || blen < 4 || blen > (uint64_t)(r->end - r->p)) return -1;

    /* Build 1024-entry bucket lookup for fast decode */
    uint16_t bkt[1024];
    int cur = 0;
    for (uint32_t b = 0; b < 1024; b++) {
        uint32_t sl = b << 5;
        while (cur + 1 < S && C[cur + 1] <= sl) cur++;
        bkt[b] = (uint16_t)cur;
    }

    const uint8_t *p = r->p, *end = r->p + blen;
    r->p = end;
    uint32_t x = rd32le(p);
    p += 4;
    for (int64_t i = 0; i < n; i++) {
        uint32_t slot = x & (STATIC_TOT - 1);
        int s = bkt[slot >> 5];
        while (C[s + 1] <= slot) s++;
        x = F[s] * (x >> STATIC_L) + slot - C[s];
        while (x < (1u << 23)) {
            if (p >= end) return -1;
            x = (x << 8) | *p++;
        }
        sym[i] = (uint16_t)s;
    }
    return (p == end && x == (1u << 23)) ? 0 : -1;
}

/* =========================================================================
   6. Universal Lane Encoder & Decoder
      Modes: L_EMPTY, L_CONST, L_SPARSE, L_BYTES16, L_RAW64, L_CDE (with Sub2 + Hot/Cold VPSHUFB), L_RLE, L_SPLIT
   ========================================================================= */

/* Escape class with 2 sub-MSB mantissa bits (CF_SUB2) and optional 10^e (CF_DECIMAL):
   Class u16 layout:
     bits 0..6  : bl (0..64)
     bit  7     : sign (0=pos, 1=neg; always 0 when CF_UNSIGNED)
     bits 8..9  : mant2 (0..3, sub-MSB bits for bl >= 2)
     bits 10..14: dec_exp e (0..18)
   Total possible classes = 19 * 1024 = 19456 < 20480! */
#define MAX_ECLS 20480

static inline uint16_t cde_class(int64_t x, int is_unsigned, int use_dec, uint64_t *out_raw, int *out_nbits) {
    uint64_t u = is_unsigned ? (uint64_t)x : uabs64(x);
    int sgn = is_unsigned ? 0 : (x < 0 ? 1 : 0);
    int e = 0;
    if (use_dec && u > 0) {
        while (e < 18 && (u % 10ULL) == 0) { u /= 10ULL; e++; }
    }
    int bl = bitlen64(u);
    int mant = 0, nb = 0;
    uint64_t rb = 0;
    if (bl == 2) {
        mant = (int)(u & 1ULL);
    } else if (bl >= 3) {
        nb = bl - 3;
        mant = (int)((u >> nb) & 3ULL);
        rb = (nb == 64) ? u : (u & ((1ULL << nb) - 1ULL));
    }
    *out_raw = rb;
    *out_nbits = nb;
    return (uint16_t)(bl | (sgn << 7) | (mant << 8) | (e << 10));
}

typedef struct {
    int64_t  x;
    uint32_t cnt;
    uint16_t cls;
    uint8_t  nbits;
} DictCand;

static int cmp_cand_cnt(const void *a, const void *b) {
    const DictCand *p = (const DictCand *)a, *q = (const DictCand *)b;
    if (p->cnt != q->cnt) return p->cnt > q->cnt ? -1 : 1;
    return p->x < q->x ? -1 : (p->x > q->x ? 1 : 0);
}

/* L_BYTES16: Fixed 16-byte shared-bitmask packer */
/* Bit scatter / gather of the 16-byte lanes: BMI2 PDEP / PEXT in the x86 SIMD variants, else one bit at a time */
#if defined(AURA_X86)
static AURA_TGT_AVX2 uint64_t pdep_bmi2(uint64_t a, uint64_t m) { return _pdep_u64(a, m); }
static AURA_TGT_AVX2 uint64_t pext_bmi2(uint64_t a, uint64_t m) { return _pext_u64(a, m); }
#endif
static inline int have_bmi2(void) { int v = isa(); return v == ISA_AVX2 || v == ISA_AVX512; }
static inline uint64_t pdep64(uint64_t bits, uint64_t m, int bmi2) {
#if defined(AURA_X86)
    if (bmi2) return pdep_bmi2(bits, m);
#endif
    (void)bmi2;
    uint64_t v = 0;
    while (m) { int bit = __builtin_ctzll(m); v |= (bits & 1ULL) << bit; bits >>= 1; m &= m - 1; }
    return v;
}
static inline uint64_t pext64(uint64_t v, uint64_t m, int bmi2) {
#if defined(AURA_X86)
    if (bmi2) return pext_bmi2(v, m);
#endif
    (void)bmi2;
    uint64_t out = 0;
    int k = 0;
    while (m) { int bit = __builtin_ctzll(m); out |= ((v >> bit) & 1ULL) << k++; m &= m - 1; }
    return out;
}

static int enc_lane_bytes16(BufW *w, const uint8_t *b16, int64_t n) {
    if (n == 0) { bw_u8(w, L_EMPTY); return 0; }
    bw_u8(w, L_BYTES16);
    uint64_t lo0 = rd64le(b16), hi0 = rd64le(b16 + 8);
    uint64_t diff_lo = 0, diff_hi = 0;
    for (int64_t i = 1; i < n; i++) {
        diff_lo |= rd64le(b16 + 16 * i) ^ lo0;
        diff_hi |= rd64le(b16 + 16 * i + 8) ^ hi0;
    }
    uint64_t mask_lo = ~diff_lo, mask_hi = ~diff_hi;
    int shared = __builtin_popcountll(mask_lo) + __builtin_popcountll(mask_hi);
    int free_b = 128 - shared;
    int64_t packed_bytes = 33 + (n * free_b + 7) / 8;
    if (shared < 6 || packed_bytes >= 16 * n + 1) {
        bw_u8(w, 0); /* raw */
        bw_bytes(w, b16, 16 * n);
        return w->err ? -1 : 0;
    }
    bw_u8(w, 1); /* masked */
    int bmi2 = have_bmi2();
    bw_u64le(w, mask_lo); bw_u64le(w, mask_hi);
    bw_u64le(w, lo0 & mask_lo); bw_u64le(w, hi0 & mask_hi);
    BitW bw = {w, 0, 0};
    for (int64_t i = 0; i < n; i++) {
        uint64_t vlo = rd64le(b16 + 16 * i), vhi = rd64le(b16 + 16 * i + 8);
        if (diff_lo) bitw_put(&bw, pext64(vlo, diff_lo, bmi2), __builtin_popcountll(diff_lo));
        if (diff_hi) bitw_put(&bw, pext64(vhi, diff_hi, bmi2), __builtin_popcountll(diff_hi));
    }
    bitw_flush(&bw);
    return w->err ? -1 : 0;
}

static int dec_lane_bytes16(BufR *r, uint8_t *out16, int64_t n) {
    uint8_t ltag = br_u8(r);
    if (r->err) return -1;
    if (ltag == L_EMPTY) return (n == 0 && r->p == r->end) ? 0 : -1;
    if (ltag != L_BYTES16 || n == 0) return -1;
    uint8_t mode = br_u8(r);
    if (r->err) return -1;
    if (mode == 0) {
        if (r->end - r->p < 16 * n) return -1;
        memcpy(out16, r->p, (size_t)(16 * n));
        r->p += 16 * n;
        return 0;
    }
    if (mode != 1 || r->end - r->p < 32) return -1;
    uint64_t mask_lo = rd64le(r->p), mask_hi = rd64le(r->p + 8);
    uint64_t tmpl_lo = rd64le(r->p + 16), tmpl_hi = rd64le(r->p + 24);
    r->p += 32;
    uint64_t diff_lo = ~mask_lo, diff_hi = ~mask_hi;
    int nb_lo = __builtin_popcountll(diff_lo), nb_hi = __builtin_popcountll(diff_hi);
    int free_b = nb_lo + nb_hi;
    int64_t need_bytes = (n * free_b + 7) / 8;
    if (r->end - r->p < need_bytes) return -1;

    uint8_t *pad = NULL;
    const uint8_t *rb = r->p;
    if (r->end - r->p < need_bytes + 16) {
        pad = (uint8_t *)calloc((size_t)(need_bytes + 24), 1);
        if (!pad) return -1;
        memcpy(pad, r->p, (size_t)need_bytes);
        rb = pad;
    }
    r->p += need_bytes;

    int bmi2 = have_bmi2();
    int64_t bpos = 0;
    for (int64_t i = 0; i < n; i++) {
        uint64_t vlo = tmpl_lo, vhi = tmpl_hi;
        if (nb_lo) {
            uint64_t bits = rb_bits(rb, bpos, nb_lo);
            bpos += nb_lo;
            vlo |= pdep64(bits, diff_lo, bmi2);
        }
        if (nb_hi) {
            uint64_t bits = rb_bits(rb, bpos, nb_hi);
            bpos += nb_hi;
            vhi |= pdep64(bits, diff_hi, bmi2);
        }
        memcpy(out16 + 16 * i, &vlo, 8);
        memcpy(out16 + 16 * i + 8, &vhi, 8);
    }
    free(pad);
    return 0;
}

/* Per-slot encoding decisions discovered on the first block and reused on later blocks (outside PROFILE_SMALL) */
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
} SlotHint;

/* Encode an integer/special lane into length-prefixed block bytes.
   - vals[0..n): residual values (ignored when spec[i] != 0)
   - spec[0..n): NULL if no special sentinels; else 0 = normal, 1..n_spec = special code 0..n_spec-1
   - ext[0..n): optional structural context 0..nctx-1 */
/* level: LANE_TOP may also try the modes made of sub-lanes (L_RLE, L_SPLIT), LANE_SUB writes modes 0..5 only (a
   sub-lane, so hostile files cannot nest lanes), LANE_CDE skips straight to L_CDE (the constant and sparse
   checks already failed). */
enum { LANE_TOP = 0, LANE_SUB = 1, LANE_CDE = 2 };
static int enc_lane_base(BufW *out_w, const int64_t *vals, const uint8_t *spec, int n_spec,
                         const uint8_t *ext, int nctx, int64_t n, int allow_copy, int profile, int level,
                         const SlotHint *in_hint, SlotHint *out_hint);

/* Verbatim 64-bit fallback lane (L_RAW64, docs/SPEC.md 6.10) */
static int enc_lane_raw64(BufW *out_w, const int64_t *vals, const uint8_t *spec, int n_spec, int64_t n) {
    int hs = 0;
    if (spec && n_spec > 0) {
        for (int64_t i = 0; i < n; i++) {
            if (spec[i] > (uint8_t)n_spec) return -1;
            if (spec[i]) hs = 1;
        }
    }
    int64_t body_len = 2 + 8 * n + (hs ? n : 0);
    bw_uv(out_w, (uint64_t)body_len);
    bw_u8(out_w, L_RAW64);
    bw_u8(out_w, (uint8_t)hs);
    if (bw_reserve(out_w, 8 * n + (hs ? n : 0)) < 0) return -1;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    if (!hs) {
        memcpy(out_w->data + out_w->len, vals, 8 * (size_t)n);
        out_w->len += 8 * n;
    } else
#endif
    {
        uint8_t *dst = out_w->data + out_w->len;
        for (int64_t i = 0; i < n; i++) {
            uint64_t u = (hs && spec[i]) ? 0ULL : (uint64_t)vals[i];
            for (int b = 0; b < 8; b++) dst[8 * i + b] = (uint8_t)(u >> (8 * b));
        }
        out_w->len += 8 * n;
    }
    if (hs) {
        memcpy(out_w->data + out_w->len, spec, (size_t)n);
        out_w->len += n;
    }
    return out_w->err ? -1 : 0;
}

/* Items i and j are the same: the same special code, or both normal with the same value */
static inline int lane_item_eq(const int64_t *vals, const uint8_t *spec, int64_t i, int64_t j) {
    uint8_t a = spec ? spec[i] : 0, b = spec ? spec[j] : 0;
    return a == b && (a || vals[i] == vals[j]);
}

/* L_RLE body into w (framed like any lane): uv R, the R run values (with the lane's specials), the R run
   lengths minus one. Neither sub-lane has contexts: a context belongs to a row, not to a run. */
static int enc_lane_rle(BufW *w, const int64_t *vals, const uint8_t *spec, int n_spec, int64_t n, int64_t R,
                        int allow_copy, int profile) {
    int64_t *rv = (int64_t *)malloc(sizeof(int64_t) * (size_t)R);
    int64_t *rl = (int64_t *)malloc(sizeof(int64_t) * (size_t)R);
    uint8_t *rs = spec ? (uint8_t *)malloc((size_t)R) : NULL;
    BufW lw = {0};
    int rc = -1;
    if (!rv || !rl || (spec && !rs)) goto out;
    int64_t j = -1;
    for (int64_t i = 0; i < n; i++) {
        if (i == 0 || !lane_item_eq(vals, spec, i, i - 1)) {
            j++;
            rv[j] = (spec && spec[i]) ? 0 : vals[i];
            if (rs) rs[j] = spec[i];
            rl[j] = 0;
        } else {
            rl[j]++;
        }
    }
    if (j + 1 != R) goto out;
    bw_u8(&lw, L_RLE);
    bw_uv(&lw, (uint64_t)R);
    if (enc_lane_base(&lw, rv, rs, n_spec, NULL, 1, R, allow_copy, profile, LANE_SUB, NULL, NULL) < 0 ||
        enc_lane_base(&lw, rl, NULL, 0, NULL, 1, R, 0, profile, LANE_SUB, NULL, NULL) < 0 || lw.err) goto out;
    bw_uv(w, (uint64_t)lw.len);
    bw_bytes(w, lw.data, lw.len);
    rc = w->err ? -1 : 0;
out:
    free(rv); free(rl); free(rs); free(lw.data);
    return rc;
}

/* Mantissa width B of the lane if its items look like IEEE bit patterns: float32 patterns (stored unsigned)
   reach bit 29 or above, float64 patterns bit 60 or above; 0 otherwise */
static int split_bits(const int64_t *vals, int64_t n) {
    uint64_t any = 0;
    int neg = 0;
    for (int64_t i = 0; i < n; i++) { any |= (uint64_t)vals[i]; neg |= vals[i] < 0; }
    int bl = bitlen64(any);
    if (!neg && bl >= 30 && bl <= 32) return 23;
    if (bl >= 61) return 52;
    return 0;
}

/* L_SPLIT body into w (framed like any lane): u8 B, a lane of the items shifted right by B (sign and
   exponent, with the lane's contexts), then the low B bits of every item packed LSB-first */
static int enc_lane_split(BufW *w, const int64_t *vals, const uint8_t *ext, int nctx, int64_t n, int B,
                          int allow_copy, int profile) {
    int64_t *hi = (int64_t *)malloc(sizeof(int64_t) * (size_t)n);
    BufW lw = {0};
    int rc = -1;
    if (!hi) return -1;
    for (int64_t i = 0; i < n; i++) hi[i] = (int64_t)((uint64_t)vals[i] >> B);
    bw_u8(&lw, L_SPLIT);
    bw_u8(&lw, (uint8_t)B);
    if (enc_lane_base(&lw, hi, NULL, 0, ext, nctx, n, allow_copy, profile, LANE_SUB, NULL, NULL) < 0) goto out;
    uint64_t mask = (1ULL << B) - 1;
    BitW bits = {&lw, 0, 0};
    for (int64_t i = 0; i < n; i++) bitw_put(&bits, (uint64_t)vals[i] & mask, B);
    bitw_flush(&bits);
    if (lw.err) goto out;
    bw_uv(w, (uint64_t)lw.len);
    bw_bytes(w, lw.data, lw.len);
    rc = w->err ? -1 : 0;
out:
    free(hi); free(lw.data);
    return rc;
}

static int enc_lane_int(BufW *out_w, const int64_t *vals, const uint8_t *spec, int n_spec,
                        const uint8_t *ext, int nctx, int64_t n, int allow_copy, int profile) {
    return enc_lane_base(out_w, vals, spec, n_spec, ext, nctx, n, allow_copy, profile, LANE_TOP, NULL, NULL);
}

static int enc_lane_hinted(BufW *out_w, const int64_t *vals, const uint8_t *spec, int n_spec,
                           const uint8_t *ext, int nctx, int64_t n, int allow_copy, int profile,
                           const SlotHint *in_hint, SlotHint *out_hint) {
    return enc_lane_base(out_w, vals, spec, n_spec, ext, nctx, n, allow_copy, profile, LANE_TOP, in_hint, out_hint);
}

static int enc_lane_base(BufW *out_w, const int64_t *vals, const uint8_t *spec, int n_spec,
                         const uint8_t *ext, int nctx, int64_t n, int allow_copy, int profile, int level,
                         const SlotHint *in_hint, SlotHint *out_hint) {
    const SlotHint *ih = (profile == AURA_PROFILE_SMALL) ? NULL : in_hint;
    BufW lw = {0};
    int64_t  *x_own = NULL;
    int16_t  *dist = NULL;
    uint16_t *sym = NULL;
    HistHT    ht = {0};
    DictCand *cand = NULL, *cand_copy = NULL;
    int rc = -1;

    if (n == 0) {
        bw_uv(out_w, 1);
        bw_u8(out_w, L_EMPTY);
        return out_w->err ? -1 : 0;
    }

    /* Check constant lane (only when no mixed special/normal values) */
    if (level != LANE_CDE) {
        uint8_t sp0 = spec ? spec[0] : 0;
        int64_t v0  = sp0 ? 0 : vals[0];
        int all_same = 1;
        for (int64_t i = 1; i < n; i++) {
            uint8_t spi = spec ? spec[i] : 0;
            if (spi != sp0 || (!spi && vals[i] != v0)) { all_same = 0; break; }
        }
        if (all_same) {
            bw_u8(&lw, L_CONST);
            bw_u8(&lw, sp0);
            if (!sp0) bw_sv(&lw, v0);
            bw_uv(out_w, (uint64_t)lw.len);
            bw_bytes(out_w, lw.data, lw.len);
            free(lw.data);
            return out_w->err ? -1 : 0;
        }
    }

    /* Check L_SPARSE when >= 98.5% of rows match per-context mode (and no specials).
       Uses stack-only Boyer-Moore majority vote + early exit so non-sparse lanes reject in ~50 ns with 0 allocs! */
    if (level != LANE_CDE && !spec && n >= 64) {
        int nc = (ext && nctx > 1 && nctx <= 8) ? nctx : 1;
        int64_t def[8] = {0}, lead[8] = {0};
        int64_t step = n > 512 ? (n / 512) : 1;
        for (int64_t i = 0; i < n; i += step) {
            int c = nc > 1 ? ext[i] : 0;
            int64_t v = vals[i];
            if (lead[c] == 0) { def[c] = v; lead[c] = 1; }
            else if (def[c] == v) lead[c]++;
            else lead[c]--;
        }
        int64_t max_exc = (n - 1) >> 6; /* nexc * 64 < n  <=>  nexc <= (n - 1) / 64 */
        int64_t nexc = 0;
        if (nc == 1) {
            int64_t d0 = def[0];
            for (int64_t i = 0; i < n; i++) {
                if (vals[i] != d0 && ++nexc > max_exc) break;
            }
        } else {
            for (int64_t i = 0; i < n; i++) {
                if (vals[i] != def[ext[i]] && ++nexc > max_exc) break;
            }
        }
        if (nexc <= max_exc) {
            bw_u8(&lw, L_SPARSE);
            bw_u8(&lw, (uint8_t)nc);
            for (int c = 0; c < nc; c++) bw_sv(&lw, def[c]);
            bw_uv(&lw, (uint64_t)nexc);
            int64_t prev = -1;
            for (int64_t i = 0; i < n; i++) {
                int c = nc > 1 ? ext[i] : 0;
                if (vals[i] != def[c]) {
                    bw_uv(&lw, (uint64_t)(i - prev - 1));
                    bw_sv(&lw, vals[i]);
                    prev = i;
                }
            }
            bw_uv(out_w, (uint64_t)lw.len);
            bw_bytes(out_w, lw.data, lw.len);
            free(lw.data);
            return out_w->err ? -1 : 0;
        }
    }

    /* Runs (R * 2 <= n: a value held for two rows on average) may be smaller as L_RLE, IEEE bit patterns as L_SPLIT.
       When a sticky hint from Block 0 is present (outside PROFILE_SMALL), use the learned mode directly! */
    if (level == LANE_TOP && n >= 32) {
        if (ih && ih->lane_ready) {
            if (ih->lane_mode == L_SPLIT && !spec && n >= 64) {
                int B = split_bits(vals, n);
                if (B && enc_lane_split(out_w, vals, ext, nctx, n, B, allow_copy, profile) == 0 && !out_w->err)
                    return 0;
                if (out_w->err) return -1;
            } else if (ih->lane_mode == L_RLE) {
                int64_t R = 1, rmax = n / 2;
                for (int64_t i = 1; i < n; i++) {
                    if (!lane_item_eq(vals, spec, i, i - 1) && ++R > rmax) break;
                }
                if (R <= rmax && enc_lane_rle(out_w, vals, spec, n_spec, n, R, allow_copy, profile) == 0 && !out_w->err)
                    return 0;
                if (out_w->err) return -1;
            }
            /* Otherwise fall straight through to L_CDE without re-running RLE / SPLIT trial encodes! */
        } else {
            int64_t R = 1, rmax = n / 2;
            for (int64_t i = 1; i < n; i++) {
                if (!lane_item_eq(vals, spec, i, i - 1) && ++R > rmax) break;
            }
            int B = (!spec && n >= 64) ? split_bits(vals, n) : 0;
            if (R <= rmax || B) {
                BufW cw = {0}, rw = {0}, sw = {0};
                if (enc_lane_base(&cw, vals, spec, n_spec, ext, nctx, n, allow_copy, profile, LANE_CDE,
                                  ih, out_hint) < 0 || cw.err) {
                    if (cw.err) out_w->err = cw.err;
                    free(cw.data);
                    return -1;
                }
                const BufW *pick = &cw;
                uint8_t picked_mode = L_CDE;
                if (R <= rmax && enc_lane_rle(&rw, vals, spec, n_spec, n, R, allow_copy, profile) == 0 && !rw.err &&
                    rw.len < pick->len) { pick = &rw; picked_mode = L_RLE; }
                if (B && enc_lane_split(&sw, vals, ext, nctx, n, B, allow_copy, profile) == 0 && !sw.err &&
                    sw.len < pick->len) { pick = &sw; picked_mode = L_SPLIT; }
                if (out_hint) {
                    out_hint->lane_mode = picked_mode;
                    out_hint->lane_ready = 1;
                }
                bw_bytes(out_w, pick->data, pick->len);
                free(cw.data); free(rw.data); free(sw.data);
                return out_w->err ? -1 : 0;
            }
        }
    }

    /* Prepare L_CDE:
       1. Determine CF_UNSIGNED, GCD g & range across normal rows (special == 0) */
    int is_unsigned = 1;
    uint64_t g = 0;
    int64_t n_norm = 0, min_v = INT64_MAX, max_v = INT64_MIN;
    for (int64_t i = 0; i < n; i++) {
        if (spec && spec[i]) continue;
        int64_t v = vals[i];
        n_norm++;
        if (v < min_v) min_v = v;
        if (v > max_v) max_v = v;
        if (v < 0) is_unsigned = 0;
        if (v == INT64_MIN) { is_unsigned = 0; g = 1; }
        else if (g != 1) g = gcd64(g, uabs64(v));
    }
    if (g == 0 || g > (uint64_t)INT64_MAX) g = 1;

    int hint_has_cde = (ih && ih->lane_ready);
    /* Copies refer only to normal items, so a lane with special codes (nulls, book transitions) gets them too */
    int try_copy = allow_copy && n >= 128 && profile != AURA_PROFILE_FAST &&
                   (!hint_has_cde || ih->use_copy);
    x_own = (g == 1 && !spec) ? NULL : (int64_t *)malloc(sizeof(int64_t) * (size_t)n);
    const int64_t *x = x_own ? (const int64_t *)x_own : vals;
    dist = try_copy ? (int16_t *)calloc((size_t)n, sizeof(int16_t)) : NULL;
    sym  = (uint16_t *)malloc(sizeof(uint16_t) * (size_t)n);
    if ((!x_own && !(g == 1 && !spec)) || (try_copy && !dist) || !sym) { out_w->err = AURA_ERR_NOMEM; goto out; }

    int64_t min_x = INT64_MAX, max_x = INT64_MIN;
    if (x_own) {
        for (int64_t i = 0; i < n; i++) {
            if (spec && spec[i]) { x_own[i] = 0; continue; }
            int64_t xv = (g == 1) ? vals[i] : (vals[i] / (int64_t)g);
            x_own[i] = xv;
            if (xv < min_x) min_x = xv;
            if (xv > max_x) max_x = xv;
        }
    } else {
        min_x = min_v;
        max_x = max_v;
    }

    int use_dec = 0;
    if (hint_has_cde) {
        use_dec = ih->use_dec;
    } else if (n_norm > 0) {
        int64_t dstep = n > 256 ? (n / 256) : 1;
        int64_t dsamp = 0, dec_hits = 0;
        for (int64_t i = 0; i < n; i += dstep) {
            if (spec && spec[i]) continue;
            dsamp++;
            uint64_t ua = is_unsigned ? (uint64_t)x[i] : uabs64(x[i]);
            if (ua >= 10 && (ua % 10ULL) == 0) dec_hits++;
        }
        use_dec = (dsamp > 0 && dec_hits * 8 >= dsamp) ? 1 : 0;
    }

    int flat_ok = (n_norm > 0 && min_x <= max_x && (uint64_t)max_x - (uint64_t)min_x <= 1024);
    if (!flat_ok && hht_reserve(&ht, n) < 0) { out_w->err = AURA_ERR_NOMEM; goto out; }

    int use_copy = 0;
    int64_t copy_hits = 0;
    if (try_copy) {
        if (flat_ok) {
            int32_t last_pos[1025];
            memset(last_pos, -1, sizeof(last_pos));
            for (int64_t i = 0; i < n; i++) {
                if (spec && spec[i]) continue;
                uint32_t idx = (uint32_t)((uint64_t)x[i] - (uint64_t)min_x);
                if (last_pos[idx] >= 0 && (i - (int64_t)last_pos[idx]) <= CDE_COPY) {
                    dist[i] = (int16_t)(i - (int64_t)last_pos[idx]);
                    copy_hits++;
                }
                last_pos[idx] = (int32_t)i;
            }
        } else {
            hht_clear(&ht);
            for (int64_t i = 0; i < n; i++) {
                if (spec && spec[i]) continue;
                uint64_t key = is_unsigned ? (uint64_t)x[i] : zz(x[i]);
                HistEnt *e = hht_insert(&ht, key);
                if (e->cnt && (i - (int64_t)e->sym) <= CDE_COPY) {
                    dist[i] = (int16_t)(i - (int64_t)e->sym);
                    copy_hits++;
                }
                e->cnt = 1;
                e->sym = (uint32_t)i;
            }
        }
        if (copy_hits * 20 >= n) use_copy = 1; /* >= 5% copy rate: worth costing */
        else memset(dist, 0, sizeof(int16_t) * (size_t)n);
    }

    /* When discovering on Block 0 (or PROFILE_SMALL), cost both with-copy (pass 0) and without-copy (pass 1),
       keeping `cand_copy` from pass 0 so we never run a 3rd histogram pass, and require >= 3% savings outside
       PROFILE_SMALL so dictionary lanes stay on the 16-wide AVX2 decode fast path! */
    int    plan_pass = (use_copy && !hint_has_cde) ? 0 : 3;
    double copy_plan_bits = 0.0, best_bits = 1e300;
    int64_t U = 0, U_copy = 0;
    int bestK = 0, bestK_copy = 0;
    int64_t spec_cnt[8];
    int64_t copy_cnt[CDE_COPY + 1];
    uint32_t flat_cnt[1025];
    int16_t  flat_sym[1025];
    int C_nsym, S_pre, maxK;
replan:
    /* Count distinct normal non-copy values */
    memset(spec_cnt, 0, sizeof(spec_cnt));
    memset(copy_cnt, 0, sizeof(copy_cnt));
    free(cand);
    cand = NULL;
    if (flat_ok) {
        int span = (int)((uint64_t)max_x - (uint64_t)min_x) + 1;
        memset(flat_cnt, 0, sizeof(uint32_t) * (size_t)span);
        for (int64_t i = 0; i < n; i++) {
            if (spec && spec[i]) { spec_cnt[spec[i] - 1]++; continue; }
            if (use_copy && dist[i]) { copy_cnt[dist[i]]++; continue; }
            flat_cnt[(uint64_t)x[i] - (uint64_t)min_x]++;
        }
        U = 0;
        for (int s = 0; s < span; s++) if (flat_cnt[s]) U++;
        cand = (DictCand *)malloc(sizeof(DictCand) * (size_t)(U ? U : 1));
        if (!cand) { out_w->err = AURA_ERR_NOMEM; goto out; }
        int64_t k = 0;
        for (int s = 0; s < span; s++) {
            if (!flat_cnt[s]) continue;
            cand[k].x = (int64_t)((uint64_t)min_x + (uint64_t)s);
            cand[k].cnt = flat_cnt[s];
            uint64_t rb; int nb;
            cand[k].cls = cde_class(cand[k].x, is_unsigned, use_dec, &rb, &nb);
            cand[k].nbits = (uint8_t)nb;
            k++;
        }
    } else {
        hht_clear(&ht);
        for (int64_t i = 0; i < n; i++) {
            if (spec && spec[i]) { spec_cnt[spec[i] - 1]++; continue; }
            if (use_copy && dist[i]) { copy_cnt[dist[i]]++; continue; }
            uint64_t key = is_unsigned ? (uint64_t)x[i] : zz(x[i]);
            hht_insert(&ht, key)->cnt++;
        }
        U = ht.nslots;
        cand = (DictCand *)malloc(sizeof(DictCand) * (size_t)(U ? U : 1));
        if (!cand) { out_w->err = AURA_ERR_NOMEM; goto out; }
        for (int64_t k = 0; k < U; k++) {
            HistEnt *e = &ht.t[ht.slots[k]];
            cand[k].x = is_unsigned ? (int64_t)e->key : unzz(e->key);
            cand[k].cnt = e->cnt;
            uint64_t rb; int nb;
            cand[k].cls = cde_class(cand[k].x, is_unsigned, use_dec, &rb, &nb);
            cand[k].nbits = (uint8_t)nb;
        }
    }
    qsort(cand, (size_t)U, sizeof(DictCand), cmp_cand_cnt);

    /* Choose dictionary size K by fast analytic order-0 bit cost */
    C_nsym = use_copy ? CDE_COPY : 0;
    S_pre  = (spec ? n_spec : 0) + C_nsym;
    maxK   = 128 - S_pre;
    if (maxK < 0) maxK = 0;
    if (maxK > (int)U) maxK = (int)U;

    bestK = 0;
    best_bits = 1e300;
    {
        static const int k_grid[] = {0, 1, 2, 4, 7, 8, 12, 14, 15, 24, 32, 48, 64, 96, 128};
        int nc_eff = (ext && nctx > 1) ? nctx : 1;
        for (size_t gi = 0; gi < sizeof(k_grid) / sizeof(k_grid[0]); gi++) {
            int K = k_grid[gi] > maxK ? maxK : k_grid[gi];
            double sym_sum = 0.0;
            for (int sp = 0; sp < (spec ? n_spec : 0); sp++)
                if (spec_cnt[sp]) sym_sum += (double)spec_cnt[sp] * log2((double)spec_cnt[sp]);
            for (int d = 1; d <= C_nsym; d++)
                if (copy_cnt[d]) sym_sum += (double)copy_cnt[d] * log2((double)copy_cnt[d]);
            for (int j = 0; j < K; j++)
                sym_sum += (double)cand[j].cnt * log2((double)cand[j].cnt);

            int64_t raw_bits = 0, esc_rows = 0;
            for (int64_t j = K; j < U; j++) {
                esc_rows += cand[j].cnt;
                raw_bits += (int64_t)cand[j].nbits * cand[j].cnt;
            }
            /* Approximate escape class entropy (~3.5 bits per escaped row beyond class frequency) */
            if (esc_rows > 0) sym_sum += (double)esc_rows * (log2((double)esc_rows) - 3.2);
            double bits = (double)n * log2((double)n) - sym_sum + (double)raw_bits;
            bits += 14.0 * K + 10.0 * (S_pre + K + (esc_rows ? 12 : 0)) * nc_eff;
            /* Slight preference for K fitting inside 15+1 VPSHUFB hot tier when within 0.8% */
            if (S_pre + K + (esc_rows ? 1 : 0) <= 16) bits *= 0.992;
            if (bits < best_bits) { best_bits = bits; bestK = K; }
            if (K == maxK) break;
        }
    }
    if (plan_pass == 0) {            /* costed with copy; stash cand and cost without */
        copy_plan_bits = best_bits;
        cand_copy  = cand;
        cand       = NULL;
        U_copy     = U;
        bestK_copy = bestK;
        use_copy   = 0;
        plan_pass  = 1;
        goto replan;
    }
    if (plan_pass == 1) {
        double copy_req = (profile == AURA_PROFILE_SMALL) ? 1.0 : 0.97;
        if (copy_plan_bits < best_bits * copy_req) {
            free(cand);
            cand       = cand_copy;
            cand_copy  = NULL;
            U          = U_copy;
            bestK      = bestK_copy;
            use_copy   = 1;
            C_nsym     = CDE_COPY;
            S_pre      = (spec ? n_spec : 0) + C_nsym;
        } else {
            free(cand_copy);
            cand_copy = NULL;
            memset(dist, 0, sizeof(int16_t) * (size_t)n);
            use_copy = 0;
        }
        plan_pass = 3;
    }

    /* Build dictionary in FREQUENCY order (so symbols 0..14 are automatically the hottest for VPSHUFB!) */
    int K = bestK;
    if (flat_ok) {
        int span = (int)((uint64_t)max_x - (uint64_t)min_x) + 1;
        memset(flat_sym, -1, sizeof(int16_t) * (size_t)span);
        for (int j = 0; j < K; j++)
            flat_sym[(uint64_t)cand[j].x - (uint64_t)min_x] = (int16_t)(S_pre + j);
    } else {
        hht_clear(&ht);
        for (int j = 0; j < K; j++) {
            uint64_t key = is_unsigned ? (uint64_t)cand[j].x : zz(cand[j].x);
            HistEnt *e = hht_insert(&ht, key);
            e->cnt = 1;
            e->sym = (uint32_t)(S_pre + j);
        }
    }

    /* Collect escape classes actually used by rows j >= K (if decimal exponents fragment >192 classes, disable use_dec!) */
    int16_t *cls_map = (int16_t *)malloc(sizeof(int16_t) * MAX_ECLS);
    if (!cls_map) { out_w->err = AURA_ERR_NOMEM; goto out; }
    memset(cls_map, -1, sizeof(int16_t) * MAX_ECLS);
    uint16_t clist[520];
    int E = 0;
    for (int64_t j = K; j < U; j++) {
        uint16_t c = cand[j].cls;
        if (cls_map[c] < 0) {
            if (use_dec && E >= 192) {
                /* Re-classify without decimal exponent splitting -> guaranteed E <= 507! */
                use_dec = 0;
                for (int64_t m = K; m < U; m++) {
                    uint64_t rb; int nb;
                    cand[m].cls = cde_class(cand[m].x, is_unsigned, 0, &rb, &nb);
                    cand[m].nbits = (uint8_t)nb;
                }
                memset(cls_map, -1, sizeof(int16_t) * MAX_ECLS);
                E = 0;
                j = K - 1;
                continue;
            }
            if (E >= 512 || S_pre + K + E >= CDE_SMAX) { free(cls_map); goto fallback_raw64; }
            cls_map[c] = (int16_t)E;
            clist[E++] = c;
        }
    }

    if (out_hint && !out_hint->lane_ready) {
        out_hint->lane_mode  = L_CDE;
        out_hint->use_copy   = (uint8_t)use_copy;
        out_hint->use_dec    = (uint8_t)use_dec;
        out_hint->lane_ready = 1;
    }

    int S_tot = S_pre + K + E;
    BufW raw_w = {0};
    BitW rbw = {&raw_w, 0, 0};

    if (flat_ok && !spec && !use_copy) {
        for (int64_t i = 0; i < n; i++) {
            int16_t ds = flat_sym[(uint64_t)x[i] - (uint64_t)min_x];
            if (ds >= 0) { sym[i] = (uint16_t)ds; continue; }
            uint64_t rb; int nb;
            uint16_t c = cde_class(x[i], is_unsigned, use_dec, &rb, &nb);
            sym[i] = (uint16_t)(S_pre + K + cls_map[c]);
            if (nb > 0) bitw_put(&rbw, rb, nb);
        }
    } else {
        for (int64_t i = 0; i < n; i++) {
            if (spec && spec[i]) { sym[i] = (uint16_t)(spec[i] - 1); continue; }
            if (use_copy && dist[i]) { sym[i] = (uint16_t)((spec ? n_spec : 0) + dist[i] - 1); continue; }
            if (flat_ok) {
                int16_t ds = flat_sym[(uint64_t)x[i] - (uint64_t)min_x];
                if (ds >= 0) { sym[i] = (uint16_t)ds; continue; }
            } else {
                uint64_t key = is_unsigned ? (uint64_t)x[i] : zz(x[i]);
                HistEnt *e = hht_find(&ht, key);
                if (e && e->cnt) { sym[i] = (uint16_t)e->sym; continue; }
            }
            uint64_t rb; int nb;
            uint16_t c = cde_class(x[i], is_unsigned, use_dec, &rb, &nb);
            sym[i] = (uint16_t)(S_pre + K + cls_map[c]);
            if (nb > 0) bitw_put(&rbw, rb, nb);
        }
    }
    bitw_flush(&rbw);
    free(cls_map);
    if (raw_w.err) { free(raw_w.data); out_w->err = raw_w.err; goto out; }

    uint8_t cflags = CF_SUB2 |
                     (is_unsigned ? CF_UNSIGNED : 0) |
                     (spec ? CF_SENTINEL : 0) |
                     (use_dec ? CF_DECIMAL : 0) |
                     (use_copy ? CF_COPY : 0);

    bw_u8(&lw, L_CDE);
    bw_u8(&lw, cflags);
    if (spec) bw_u8(&lw, (uint8_t)n_spec);
    bw_uv(&lw, g);
    bw_uv(&lw, (uint64_t)K);
    for (int j = 0; j < K; j++) {
        if (is_unsigned) bw_uv(&lw, (uint64_t)cand[j].x);
        else bw_sv(&lw, cand[j].x);
    }
    bw_uv(&lw, (uint64_t)E);
    for (int e = 0; e < E; e++) bw_u16le(&lw, clist[e]);

    int nc_eff = (ext && nctx > 1) ? nctx : 1;
    int use_hot_cold = 0;
    int H_hot = 0;
    if (n >= 64 && S_tot > 16 && (nc_eff == 1 || nc_eff <= 4)) {
        H_hot = (nc_eff == 1) ? 15 : 3;
        int64_t cold_cnt = 0;
        for (int64_t i = 0; i < n; i++) cold_cnt += (sym[i] >= H_hot);
        if (cold_cnt * 4 <= n) use_hot_cold = 1; /* <= 25% cold rate -> VPSHUFB hot/cold wins big! */
    }

    if (use_hot_cold) {
        bw_u8(&lw, CODER_SHUF32);
        bw_u8(&lw, (uint8_t)H_hot);
        uint16_t *hsym = (uint16_t *)malloc(sizeof(uint16_t) * (size_t)n);
        uint16_t *csym = (uint16_t *)malloc(sizeof(uint16_t) * (size_t)n);
        if (!hsym || !csym) { free(hsym); free(csym); free(raw_w.data); out_w->err = AURA_ERR_NOMEM; goto out; }
        int64_t ncold = 0;
        for (int64_t i = 0; i < n; i++) {
            if (sym[i] < H_hot) hsym[i] = sym[i];
            else {
                hsym[i] = (uint16_t)H_hot;
                csym[ncold++] = (uint16_t)(sym[i] - H_hot);
            }
        }
        if (enc_rans_il32(&lw, hsym, n, H_hot + 1, nc_eff > 1 ? ext : NULL, nc_eff, SHUF_TL) < 0) {
            free(hsym); free(csym); free(raw_w.data);
            if (lw.err) { out_w->err = lw.err; goto out; }
            goto fallback_raw64;
        }
        bw_uv(&lw, (uint64_t)ncold);
        if (ncold > 0) {
            int S_cold = S_tot - H_hot;
            if (S_cold == 1) {
                bw_u8(&lw, 3); /* single cold symbol = 0 */
            } else if (ncold >= 64 && S_cold <= 256) {
                bw_u8(&lw, CODER_IL32);
                if (enc_rans_il32(&lw, csym, ncold, S_cold, NULL, 1, 0) < 0) {
                    free(hsym); free(csym); free(raw_w.data);
                    if (lw.err) { out_w->err = lw.err; goto out; }
                    goto fallback_raw64;
                }
            } else {
                bw_u8(&lw, CODER_STATIC);
                if (enc_rans_static(&lw, csym, ncold, S_cold) < 0) {
                    free(hsym); free(csym); free(raw_w.data);
                    if (lw.err) { out_w->err = lw.err; goto out; }
                    goto fallback_raw64;
                }
            }
        }
        free(hsym); free(csym);
    } else if (S_tot == 1) {
        bw_u8(&lw, 3); /* single symbol = 0 */
    } else if (n >= 64 && S_tot <= 256 && nc_eff <= 64) {
        bw_u8(&lw, CODER_IL32);
        if (enc_rans_il32(&lw, sym, n, S_tot, nc_eff > 1 ? ext : NULL, nc_eff, 0) < 0) {
            free(raw_w.data);
            if (lw.err) { out_w->err = lw.err; goto out; }
            goto fallback_raw64;
        }
    } else {
        bw_u8(&lw, CODER_STATIC); /* context-free fallback for tiny blocks or wide S_tot */
        if (enc_rans_static(&lw, sym, n, S_tot) < 0) {
            free(raw_w.data);
            if (lw.err) { out_w->err = lw.err; goto out; }
            goto fallback_raw64;
        }
    }

    bw_uv(&lw, (uint64_t)raw_w.len);
    bw_bytes(&lw, raw_w.data, raw_w.len);
    free(raw_w.data);
    if (lw.err) { out_w->err = lw.err; goto out; }

    /* Cap incompressible expansion: if L_CDE exceeds verbatim L_RAW64, emit L_RAW64 instead! */
    if (lw.len > 2 + 8 * n + (spec ? n : 0)) goto fallback_raw64;

    bw_uv(out_w, (uint64_t)lw.len);
    bw_bytes(out_w, lw.data, lw.len);
    rc = out_w->err ? -1 : 0;
    goto out;

fallback_raw64:
    rc = enc_lane_raw64(out_w, vals, spec, n_spec, n);

out:
    free(lw.data);
    free(x_own); free(dist); free(sym); free(cand); free(cand_copy);
    hht_free(&ht);
    return rc;
}

/* O(1) 2-instruction lane skip via length prefix */
static inline int skip_lane(BufR *r) {
    uint64_t blen = br_uv(r);
    if (r->err || blen > (uint64_t)(r->end - r->p)) return -1;
    r->p += blen;
    return 0;
}

static inline uint64_t rb_bits_safe(const uint8_t *rb, uint64_t raw_len, const uint8_t tail_rb[64], int64_t bpos, int nb) {
    if (__builtin_expect(raw_len > 40 && (uint64_t)(bpos >> 3) < raw_len - 32, 1))
        return rb_bits(rb, bpos, nb);
    /* A lane that claims more escape bits than it holds: read zeros; the length check after the loop rejects it */
    if ((uint64_t)bpos + (uint64_t)nb > raw_len * 8) return 0;
    int64_t tail_off = (raw_len > 40) ? (int64_t)(raw_len - 40) : 0;
    return rb_bits(tail_rb, bpos - (tail_off << 3), nb);
}

/* L_CDE item reconstruction (6.3). Every symbol s >= nsp outside the copy range is
       item = (base[s] | the next nb[s] bits of the escape stream) * mul[s]   (mod 2^64)
   a dictionary entry being (dict_value * g, 0 bits, 1), an escape class its leading bits (0, 1, 2 | mant or
   (4 | mant) << nb), its nb = bl - 3 raw bits and 10^e * g (negated for a negative class): the low 64 bits of
   u * 10^e * g are those of u times the low 64 bits of 10^e * g. A special code s < nsp is (0, 0 bits, 0)
   with spc[s] = s + 1. Copies (nsp <= s < S_pre) repeat item i - d. In a CODER_SHUF32 lane the hot symbol H
   stands for H plus the next cold symbol, merged here rather than in a pass of its own. */
typedef struct {
    uint64_t base, mul;
    uint8_t  nb, spc;
} CdeSym;

typedef struct {
    const CdeSym   *t;
    const uint8_t  *rb;        /* escape bit stream, raw_len bytes */
    uint64_t        raw_len;
    int64_t         fast_lim;  /* bpos <= fast_lim: the 8 bytes at rb + bpos / 8 lie in the stream; -1 if no class
                                  fits one load (more than 56 bits) or the stream is shorter than 8 bytes */
    const uint8_t  *tail_rb;
    const uint16_t *csym;      /* cold symbols, readable (zero) up to IL_W entries past ncold */
    int64_t         ncold;
    int             hot;       /* H, or -1 */
    int             nsp, ncopy, K;
} CdeRun;

static const uint16_t g_zero_csym[IL_W] = {0};

/* Position in a lane: escape bits and cold symbols read so far. Loops keep it in a local variable. */
typedef struct {
    int64_t bpos, ci;
    int     err;
} CdeCur;

static inline uint64_t cde_bits(const CdeRun *R, CdeCur *c, unsigned nb) {
    uint64_t bits;
    if (__builtin_expect(c->bpos <= R->fast_lim, 1)) {
        uint64_t w;
        memcpy(&w, R->rb + (c->bpos >> 3), 8);
        w >>= (c->bpos & 7);
        bits = w & ((1ULL << nb) - 1ULL);
    } else {
        bits = nb ? rb_bits_safe(R->rb, R->raw_len, R->tail_rb, c->bpos, (int)nb) : 0;
    }
    c->bpos += nb;
    return bits;
}

/* Item i of symbol s as it appears in the hot (or only) stream. Callers check c->ci <= R->ncold at least every
   16 items, which keeps the unconditional csym[ci] read inside the padded cold buffer. */
static inline void cde_item(const CdeRun *R, CdeCur *c, int64_t *restrict vals, uint8_t *restrict spec, int64_t i,
                            int s) {
    int h = (s == R->hot);
    s += h ? (int)R->csym[c->ci] : 0;
    c->ci += h;
    unsigned cp = (unsigned)(s - R->nsp);
    if (__builtin_expect(cp < (unsigned)R->ncopy, 0)) {
        int64_t d = (int64_t)cp + 1;
        if (d > i) { c->err = 1; vals[i] = 0; }
        else vals[i] = vals[i - d];
        if (spec) spec[i] = 0;
        return;
    }
    const CdeSym *e = &R->t[s];
    uint64_t bits = cde_bits(R, c, e->nb);
    vals[i] = (int64_t)((e->base | bits) * e->mul);
    if (spec) spec[i] = e->spc;
}

/* cde_item for a lane without a hot/cold split, copies or special codes (the common case: every symbol is a
   table entry), without the tests for them */
static inline void cde_item_plain(const CdeRun *R, CdeCur *c, int64_t *restrict vals, int64_t i, int s) {
    const CdeSym *e = &R->t[s];
    uint64_t bits = cde_bits(R, c, e->nb);
    vals[i] = (int64_t)((e->base | bits) * e->mul);
}

static inline int cde_is_plain(const CdeRun *R, const uint8_t *spec) {
    return R->hot < 0 && R->ncopy == 0 && !spec;
}

/* Portable reconstruction of items [i, n) */
static void cde_resolve_scalar(const CdeRun *R, CdeCur *cur, const uint16_t *restrict sym, int64_t *restrict vals,
                               uint8_t *restrict spec, int64_t i, int64_t n) {
    CdeCur c = *cur;
    if (cde_is_plain(R, spec)) {
        for (; i < n; i++) cde_item_plain(R, &c, vals, i, sym[i]);
        *cur = c;
        return;
    }
    while (i < n && !c.err) {
        if (c.ci > R->ncold) { c.err = 1; break; }
        int64_t end = (n - i > 16) ? i + 16 : n;
        for (; i < end; i++) cde_item(R, &c, vals, spec, i, sym[i]);
    }
    *cur = c;
}

#if defined(AURA_X86)
/* AVX-512BW/F 32-wide int16 & 16-wide int32 dictionary reconstruction for lanes without special/copy symbols */
static AURA_TGT_AVX512 int64_t cde_resolve_avx512(const CdeRun *R, CdeCur *cur, const uint16_t *restrict sym,
                                                     int64_t *restrict vals, uint8_t *restrict spec, int64_t n,
                                                     const int64_t *dict) {
    int lim32 = R->K < 32 ? R->K : 32;
    if (R->hot >= 0 && R->hot < lim32) lim32 = R->hot;
    if (lim32 <= 0) return 0;
    int lim16 = lim32 < 16 ? lim32 : 16;
    int fits16 = 1, fits32 = 1;
    for (int j = 0; j < lim32; j++) {
        if (dict[j] < -32768 || dict[j] > 32767) fits16 = 0;
        if (j < lim16 && (dict[j] < INT32_MIN || dict[j] > INT32_MAX)) fits32 = 0;
    }
    int64_t i = 0;
    CdeCur c = *cur;
    const int plain = cde_is_plain(R, spec);
    if (fits16) {
        int16_t d16_arr[32] = {0};
        for (int j = 0; j < lim32; j++) d16_arr[j] = (int16_t)dict[j];
        const __m512i lut16 = _mm512_loadu_si512((const void *)d16_arr);
        const __m512i max_d = _mm512_set1_epi16((short)(lim32 - 1));
        for (; i + 32 <= n; i += 32) {
            if (c.ci > R->ncold) { *cur = c; return -1; }
            __m512i sv = _mm512_loadu_si512((const void *)(sym + i));
            if (__builtin_expect(_mm512_cmpgt_epi16_mask(sv, max_d) == 0, 1)) {
                __m512i d16  = _mm512_permutexvar_epi16(sv, lut16);
                __m256i lo16 = _mm512_castsi512_si256(d16);
                __m256i hi16 = _mm512_extracti64x4_epi64(d16, 1);
                _mm512_storeu_si512((void *)(vals + i + 0),  _mm512_cvtepi16_epi64(_mm256_castsi256_si128(lo16)));
                _mm512_storeu_si512((void *)(vals + i + 8),  _mm512_cvtepi16_epi64(_mm256_extracti128_si256(lo16, 1)));
                _mm512_storeu_si512((void *)(vals + i + 16), _mm512_cvtepi16_epi64(_mm256_castsi256_si128(hi16)));
                _mm512_storeu_si512((void *)(vals + i + 24), _mm512_cvtepi16_epi64(_mm256_extracti128_si256(hi16, 1)));
            } else if (plain) {
                for (int j = 0; j < 32; j++) cde_item_plain(R, &c, vals, i + j, sym[i + j]);
            } else {
                for (int j = 0; j < 16; j++) cde_item(R, &c, vals, spec, i + j, sym[i + j]);
                if (c.ci > R->ncold) { *cur = c; return -1; }
                for (int j = 16; j < 32; j++) cde_item(R, &c, vals, spec, i + j, sym[i + j]);
            }
        }
    } else if (fits32) {
        int32_t d32_arr[16] = {0};
        for (int j = 0; j < lim16; j++) d32_arr[j] = (int32_t)dict[j];
        const __m512i lut32 = _mm512_loadu_si512((const void *)d32_arr);
        const __m256i max_d = _mm256_set1_epi16((short)(lim16 - 1));
        for (; i + 16 <= n; i += 16) {
            if (c.ci > R->ncold) { *cur = c; return -1; }
            __m256i sv = _mm256_loadu_si256((const __m256i *)(sym + i));
            if (__builtin_expect(_mm256_cmpgt_epi16_mask(sv, max_d) == 0, 1)) {
                __m512i d32 = _mm512_permutexvar_epi32(_mm512_cvtepu16_epi32(sv), lut32);
                _mm512_storeu_si512((void *)(vals + i + 0), _mm512_cvtepi32_epi64(_mm512_castsi512_si256(d32)));
                _mm512_storeu_si512((void *)(vals + i + 8), _mm512_cvtepi32_epi64(_mm512_extracti64x4_epi64(d32, 1)));
            } else if (plain) {
                for (int j = 0; j < 16; j++) cde_item_plain(R, &c, vals, i + j, sym[i + j]);
            } else {
                for (int j = 0; j < 16; j++) cde_item(R, &c, vals, spec, i + j, sym[i + j]);
            }
        }
    }
    *cur = c;
    return i;
}
#endif

#if defined(AURA_X86)
/* AVX2 reconstruction of a prefix of the items of a lane without special or copy symbols: a group of 16
   (or 8) items whose symbols are all among the first dictionary entries is looked up in registers (VPSHUFB
   over 16 entries that fit int16, else VPERMD over 8 that fit int32); any other group goes item by item.
   Returns the items done (the rest is left to the portable loop), or -1 for a corrupt item. */
static AURA_TGT_AVX2 int64_t cde_resolve_avx2(const CdeRun *R, CdeCur *cur, const uint16_t *restrict sym,
                                             int64_t *restrict vals, uint8_t *restrict spec, int64_t n,
                                             const int64_t *dict) {
    int lim = R->K < 16 ? R->K : 16;
    if (R->hot >= 0 && R->hot < lim) lim = R->hot;
    if (lim <= 0) return 0;
    int fits16 = 1, lim8 = lim < 8 ? lim : 8, fits32 = 1;
    for (int j = 0; j < lim; j++) {
        if (dict[j] < -32768 || dict[j] > 32767) fits16 = 0;
        if (j < lim8 && (dict[j] < INT32_MIN || dict[j] > INT32_MAX)) fits32 = 0;
    }
    int64_t i = 0;
    CdeCur c = *cur;
    const int plain = cde_is_plain(R, spec);
    if (fits16) {
        uint8_t dlo[16] = {0}, dhi[16] = {0};
        for (int j = 0; j < lim; j++) {
            uint16_t dv = (uint16_t)(int16_t)dict[j];
            dlo[j] = (uint8_t)dv;
            dhi[j] = (uint8_t)(dv >> 8);
        }
        const __m256i lut_lo = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)dlo));
        const __m256i lut_hi = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)dhi));
        const __m256i m_odd  = _mm256_set1_epi16((short)0x8000);
        const __m256i m_even = _mm256_set1_epi16(0x0080);
        const __m256i max_d  = _mm256_set1_epi16((short)(lim - 1));
        for (; i + 16 <= n; i += 16) {
            if (c.ci > R->ncold) { *cur = c; return -1; }
            __m256i sv = _mm256_loadu_si256((const __m256i *)(sym + i));
            if (__builtin_expect(_mm256_movemask_epi8(_mm256_cmpgt_epi16(sv, max_d)) == 0, 1)) {
                __m256i ilo = _mm256_or_si256(sv, m_odd);
                __m256i ihi = _mm256_or_si256(_mm256_slli_epi16(sv, 8), m_even);
                __m256i d16 = _mm256_or_si256(_mm256_shuffle_epi8(lut_lo, ilo), _mm256_shuffle_epi8(lut_hi, ihi));
                __m128i lo8 = _mm256_castsi256_si128(d16);
                __m128i hi8 = _mm256_extracti128_si256(d16, 1);
                _mm256_storeu_si256((__m256i *)(vals + i + 0),  _mm256_cvtepi16_epi64(lo8));
                _mm256_storeu_si256((__m256i *)(vals + i + 4),  _mm256_cvtepi16_epi64(_mm_srli_si128(lo8, 8)));
                _mm256_storeu_si256((__m256i *)(vals + i + 8),  _mm256_cvtepi16_epi64(hi8));
                _mm256_storeu_si256((__m256i *)(vals + i + 12), _mm256_cvtepi16_epi64(_mm_srli_si128(hi8, 8)));
            } else if (plain) {
                for (int j = 0; j < 16; j++) cde_item_plain(R, &c, vals, i + j, sym[i + j]);
            } else {
                for (int j = 0; j < 16; j++) cde_item(R, &c, vals, spec, i + j, sym[i + j]);
            }
        }
    } else if (fits32) {
        int32_t d32[8] = {0};
        for (int j = 0; j < lim8; j++) d32[j] = (int32_t)dict[j];
        const __m256i lut32  = _mm256_loadu_si256((const __m256i *)d32);
        const __m128i max_d8 = _mm_set1_epi16((short)(lim8 - 1));
        for (; i + 8 <= n; i += 8) {
            if (c.ci > R->ncold) { *cur = c; return -1; }
            __m128i sv8 = _mm_loadu_si128((const __m128i *)(sym + i));
            if (__builtin_expect(_mm_movemask_epi8(_mm_cmpgt_epi16(sv8, max_d8)) == 0, 1)) {
                __m256i d32v = _mm256_permutevar8x32_epi32(lut32, _mm256_cvtepu16_epi32(sv8));
                _mm256_storeu_si256((__m256i *)(vals + i + 0), _mm256_cvtepi32_epi64(_mm256_castsi256_si128(d32v)));
                _mm256_storeu_si256((__m256i *)(vals + i + 4), _mm256_cvtepi32_epi64(_mm256_extracti128_si256(d32v, 1)));
            } else if (plain) {
                for (int j = 0; j < 8; j++) cde_item_plain(R, &c, vals, i + j, sym[i + j]);
            } else {
                for (int j = 0; j < 8; j++) cde_item(R, &c, vals, spec, i + j, sym[i + j]);
            }
        }
    }
    *cur = c;
    return i;
}
#endif

#if defined(AURA_X86)
/* AVX2 reconstruction of a prefix of the items of a lane with special or copy symbols, 16 at a time.
   Symbols 0..15 that are special codes or dictionary entries are looked up in registers: values with
   VPSHUFB when those entries fit int16 (else symbols 0..7 with VPERMD when they fit int32), spec codes with
   VPSHUFB. The other items of the group (escapes, rarer entries, cold symbols) are then patched in item
   order by cde_item, and copies last, in item order, from the items before them (when a cold symbol may be
   a copy, cde_item does the copies too). A group with more than 8 items to patch goes item by item instead.
   Returns the items done (the rest is left to the portable loop), or -1 for a corrupt item. */
static AURA_TGT_AVX2 int64_t cde_resolve_avx2_prefix(const CdeRun *R, CdeCur *cur, const uint16_t *restrict sym,
                                       int64_t *restrict vals, uint8_t *restrict spec, int64_t n,
                                       const int64_t *dict) {
    const int nsp = R->nsp, S_pre = R->nsp + R->ncopy, K = R->K, hot = R->hot;
    int16_t v16[16] = {0};
    int32_t v32[8] = {0};
    uint8_t sp16[16] = {0}, ok16[16] = {0};
    int fit16 = 1, fit32 = 1, any = 0;
    for (int s = 0; s < 16; s++) {
        if (s == hot) continue;
        if (s < nsp) {
            ok16[s] = 0xFF; sp16[s] = (uint8_t)(s + 1); any = 1;
        } else if (s >= S_pre && s < S_pre + K) {
            int64_t d = dict[s - S_pre];
            ok16[s] = 0xFF; any = 1;
            if (d < -32768 || d > 32767) fit16 = 0;
            if (s < 8 && (d < INT32_MIN || d > INT32_MAX)) fit32 = 0;
            v16[s] = (int16_t)d;
            if (s < 8) v32[s] = (int32_t)d;
        }
    }
    if (!any || (!fit16 && !fit32)) return 0;
    const int width = fit16 ? 16 : 8;
    const __m256i okv    = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)ok16));
    const __m256i spv    = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)sp16));
    const __m256i v16lut = _mm256_loadu_si256((const __m256i *)v16);
    const __m256i lut_lo = _mm256_broadcastsi128_si256(_mm_packus_epi16(
        _mm_and_si128(_mm256_castsi256_si128(v16lut), _mm_set1_epi16(0xFF)),
        _mm_and_si128(_mm256_extracti128_si256(v16lut, 1), _mm_set1_epi16(0xFF))));
    const __m256i lut_hi = _mm256_broadcastsi128_si256(_mm_packus_epi16(
        _mm_srli_epi16(_mm256_castsi256_si128(v16lut), 8), _mm_srli_epi16(_mm256_extracti128_si256(v16lut, 1), 8)));
    const __m256i lut32  = _mm256_loadu_si256((const __m256i *)v32);
    const __m256i vmax   = _mm256_set1_epi16((short)(width - 1));
    const __m256i vnsp   = _mm256_set1_epi16((short)nsp);
    const __m256i vcpmax = _mm256_set1_epi16((short)(R->ncopy - 1));
    const __m256i m_odd  = _mm256_set1_epi16((short)0x8000), m_even = _mm256_set1_epi16(0x0080);
    const int split_copies = R->ncopy > 0 && (R->hot < 0 || R->hot >= S_pre);
    int64_t i = 0;
    CdeCur c = *cur;
    for (; i + 16 <= n; i += 16) {
        if (c.ci > R->ncold) { *cur = c; return -1; }
        __m256i sv  = _mm256_loadu_si256((const __m256i *)(sym + i));
        __m256i inw = _mm256_cmpeq_epi16(_mm256_min_epu16(sv, vmax), sv);
        __m256i b16 = _mm256_or_si256(sv, m_odd);             /* low byte: symbol, high byte: zero result */
        __m256i okb = _mm256_shuffle_epi8(okv, b16);
        __m256i ok  = _mm256_and_si256(inw, _mm256_or_si256(okb, _mm256_slli_epi16(okb, 8)));
        uint32_t out = ~(uint32_t)_mm256_movemask_epi8(ok), cpm = 0;   /* two bits per item */
        if (out && split_copies) {
            __m256i cp = _mm256_sub_epi16(sv, vnsp);
            cpm = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi16(_mm256_min_epu16(cp, vcpmax), cp)) & out;
            out &= ~cpm;
        }
        if (__builtin_popcount(out) > 16) {
            /* more than half of the group to patch: item by item is cheaper */
            for (int j = 0; j < 16; j++) cde_item(R, &c, vals, spec, i + j, sym[i + j]);
            continue;
        }
        if (width == 16) {
            __m256i ihi = _mm256_or_si256(_mm256_slli_epi16(sv, 8), m_even);
            __m256i d16 = _mm256_or_si256(_mm256_shuffle_epi8(lut_lo, b16), _mm256_shuffle_epi8(lut_hi, ihi));
            __m128i lo8 = _mm256_castsi256_si128(d16);
            __m128i hi8 = _mm256_extracti128_si256(d16, 1);
            _mm256_storeu_si256((__m256i *)(vals + i + 0),  _mm256_cvtepi16_epi64(lo8));
            _mm256_storeu_si256((__m256i *)(vals + i + 4),  _mm256_cvtepi16_epi64(_mm_srli_si128(lo8, 8)));
            _mm256_storeu_si256((__m256i *)(vals + i + 8),  _mm256_cvtepi16_epi64(hi8));
            _mm256_storeu_si256((__m256i *)(vals + i + 12), _mm256_cvtepi16_epi64(_mm_srli_si128(hi8, 8)));
        } else {
            __m256i lo = _mm256_permutevar8x32_epi32(lut32, _mm256_cvtepu16_epi32(_mm256_castsi256_si128(sv)));
            __m256i hi = _mm256_permutevar8x32_epi32(lut32, _mm256_cvtepu16_epi32(_mm256_extracti128_si256(sv, 1)));
            _mm256_storeu_si256((__m256i *)(vals + i + 0),  _mm256_cvtepi32_epi64(_mm256_castsi256_si128(lo)));
            _mm256_storeu_si256((__m256i *)(vals + i + 4),  _mm256_cvtepi32_epi64(_mm256_extracti128_si256(lo, 1)));
            _mm256_storeu_si256((__m256i *)(vals + i + 8),  _mm256_cvtepi32_epi64(_mm256_castsi256_si128(hi)));
            _mm256_storeu_si256((__m256i *)(vals + i + 12), _mm256_cvtepi32_epi64(_mm256_extracti128_si256(hi, 1)));
        }
        if (spec) {
            __m256i sp = _mm256_and_si256(_mm256_shuffle_epi8(spv, b16), ok);   /* spec code in the low byte */
            sp = _mm256_and_si256(sp, _mm256_set1_epi16(0xFF));
            _mm_storeu_si128((__m128i *)(spec + i),
                             _mm_packus_epi16(_mm256_castsi256_si128(sp), _mm256_extracti128_si256(sp, 1)));
        }
        while (out) {
            int j = __builtin_ctz(out) >> 1;
            cde_item(R, &c, vals, spec, i + j, sym[i + j]);
            out &= ~(3u << (2 * j));
        }
        while (cpm) {
            int j = __builtin_ctz(cpm) >> 1;
            int64_t k = i + j, d = (int64_t)(sym[k] - nsp) + 1;
            if (d > k) { *cur = c; return -1; }
            vals[k] = vals[k - d];
            if (spec) spec[k] = 0;
            cpm &= ~(3u << (2 * j));
        }
    }
    *cur = c;
    return i;
}
#endif

#if defined(AURA_ARM64)
/* Dictionary values of 16 items from symbol lanes s0, s1 (each 0..15 where it matters): TBL over int16 entries
   (t16, when all fit), else over the low and high 32-bit halves of the int64 entries (tlo, thi). */
static inline void neon_dict16_store(int64_t *dst, uint16x8_t s0, uint16x8_t s1, int fits16, uint8x16x2_t t16,
                                     uint8x16x4_t tlo, uint8x16x4_t thi) {
    for (int h = 0; h < 2; h++) {
        uint16x8_t sv = h ? s1 : s0;
        int64_t *d = dst + 8 * h;
        if (fits16) {
            int16x8_t v = vreinterpretq_s16_u16(neon_lookup16(t16, sv));
            int32x4_t lo = vmovl_s16(vget_low_s16(v)), hi = vmovl_high_s16(v);
            vst1q_s64(d + 0, vmovl_s32(vget_low_s32(lo)));
            vst1q_s64(d + 2, vmovl_high_s32(lo));
            vst1q_s64(d + 4, vmovl_s32(vget_low_s32(hi)));
            vst1q_s64(d + 6, vmovl_high_s32(hi));
        } else {
            for (int q = 0; q < 2; q++) {
                uint32x4_t s4 = q ? vmovl_high_u16(sv) : vmovl_u16(vget_low_u16(sv));
                uint8x16_t idx = vreinterpretq_u8_u32(vmlaq_n_u32(vdupq_n_u32(0x03020100u), s4, 0x04040404u));
                uint32x4_t lo = vreinterpretq_u32_u8(vqtbl4q_u8(tlo, idx));
                uint32x4_t hi = vreinterpretq_u32_u8(vqtbl4q_u8(thi, idx));
                vst1q_s64(d + 4 * q + 0, vreinterpretq_s64_u32(vzip1q_u32(lo, hi)));
                vst1q_s64(d + 4 * q + 2, vreinterpretq_s64_u32(vzip2q_u32(lo, hi)));
            }
        }
    }
}

/* The int16 table and the low/high 32-bit tables of 16 int64 values */
static inline void neon_dict16_tables(const int64_t v[16], int *fits16, uint8x16x2_t *t16, uint8x16x4_t *tlo,
                                      uint8x16x4_t *thi) {
    uint16_t d16[16];
    uint32_t dlo[16], dhi[16];
    *fits16 = 1;
    for (int j = 0; j < 16; j++) {
        if (v[j] < -32768 || v[j] > 32767) *fits16 = 0;
        d16[j] = (uint16_t)(uint64_t)v[j];
        dlo[j] = (uint32_t)(uint64_t)v[j];
        dhi[j] = (uint32_t)((uint64_t)v[j] >> 32);
    }
    *t16 = neon_tab16(d16);
    for (int q = 0; q < 4; q++) {
        tlo->val[q] = vreinterpretq_u8_u32(vld1q_u32(dlo + 4 * q));
        thi->val[q] = vreinterpretq_u8_u32(vld1q_u32(dhi + 4 * q));
    }
}

/* Bit 4j of the result set for each byte j of v that is non-zero (v holds 0x00 or 0xFF per byte) */
static inline uint64_t neon_nibble_mask(uint8x16_t v) {
    return vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(v), 4)), 0) & 0x1111111111111111ULL;
}

/* NEON counterpart of cde_resolve_avx2 (same contract and results): a group of 16 items whose symbols are all
   among the first dictionary entries (and below the hot symbol) is looked up with TBL, from int16 entries when
   those fit, else from the int64 entries' 32-bit halves, so dictionaries of any width qualify; any other group
   goes item by item. Returns the items done (the rest is left to the portable loop), or -1 for a corrupt item. */
static int64_t cde_resolve_neon(const CdeRun *R, CdeCur *cur, const uint16_t *restrict sym, int64_t *restrict vals,
                                uint8_t *restrict spec, int64_t n, const int64_t *dict) {
    int lim = R->K < 16 ? R->K : 16;
    if (R->hot >= 0 && R->hot < lim) lim = R->hot;
    if (lim <= 0) return 0;
    int64_t v[16] = {0};
    for (int j = 0; j < lim; j++) v[j] = dict[j];
    int fits16;
    uint8x16x2_t t16;
    uint8x16x4_t tlo, thi;
    neon_dict16_tables(v, &fits16, &t16, &tlo, &thi);
    const int plain = cde_is_plain(R, spec);
    int64_t i = 0;
    CdeCur c = *cur;
    for (; i + 16 <= n; i += 16) {
        if (c.ci > R->ncold) { *cur = c; return -1; }
        uint16x8_t s0 = vld1q_u16(sym + i), s1 = vld1q_u16(sym + i + 8);
        if (__builtin_expect(vmaxvq_u16(vmaxq_u16(s0, s1)) < (unsigned)lim, 1)) {
            neon_dict16_store(vals + i, s0, s1, fits16, t16, tlo, thi);
        } else if (plain) {
            for (int j = 0; j < 16; j++) cde_item_plain(R, &c, vals, i + j, sym[i + j]);
        } else {
            for (int j = 0; j < 16; j++) cde_item(R, &c, vals, spec, i + j, sym[i + j]);
        }
    }
    *cur = c;
    return i;
}

/* NEON counterpart of cde_resolve_avx2_prefix (same contract and results), 16 items at a time: symbols 0..15
   that are special codes or dictionary entries are looked up with TBL (values from int16 entries when those
   fit, else from the int64 entries' 32-bit halves; spec codes from a byte table). The other items of the group
   are then patched in item order by cde_item, and copies last, in item order, from the items before them (when
   a cold symbol may be a copy, cde_item does the copies too). A group with more than 8 items to patch goes item
   by item. Returns the items done (the rest is left to the portable loop), or -1 for a corrupt item. */
static int64_t cde_resolve_neon_prefix(const CdeRun *R, CdeCur *cur, const uint16_t *restrict sym,
                                       int64_t *restrict vals, uint8_t *restrict spec, int64_t n,
                                       const int64_t *dict) {
    const int nsp = R->nsp, S_pre = R->nsp + R->ncopy, K = R->K, hot = R->hot;
    int64_t v[16] = {0};
    uint8_t sp16[16] = {0}, ok16[16] = {0};
    int any = 0;
    for (int s = 0; s < 16; s++) {
        if (s == hot) continue;
        if (s < nsp) {
            ok16[s] = 0xFF; sp16[s] = (uint8_t)(s + 1); any = 1;
        } else if (s >= S_pre && s < S_pre + K) {
            ok16[s] = 0xFF; v[s] = dict[s - S_pre]; any = 1;
        }
    }
    if (!any) return 0;
    int fits16;
    uint8x16x2_t t16;
    uint8x16x4_t tlo, thi;
    neon_dict16_tables(v, &fits16, &t16, &tlo, &thi);
    const uint8x16_t okv = vld1q_u8(ok16), spv = vld1q_u8(sp16);
    const uint16x8_t vnsp = vdupq_n_u16((uint16_t)nsp), vncopy = vdupq_n_u16((uint16_t)R->ncopy);
    const int split_copies = R->ncopy > 0 && (R->hot < 0 || R->hot >= S_pre);
    int64_t i = 0;
    CdeCur c = *cur;
    for (; i + 16 <= n; i += 16) {
        if (c.ci > R->ncold) { *cur = c; return -1; }
        uint16x8_t s0 = vld1q_u16(sym + i), s1 = vld1q_u16(sym + i + 8);
        uint8x16_t sb = vqmovn_high_u16(vqmovn_u16(s0), s1); /* symbols >= 255 saturate: TBL gives 0 for them */
        uint8x16_t ok = vqtbl1q_u8(okv, sb);
        uint64_t out = neon_nibble_mask(vmvnq_u8(ok)), cpm = 0;  /* one bit (4j) per item */
        if (out && split_copies) {
            uint16x8_t c0 = vcltq_u16(vsubq_u16(s0, vnsp), vncopy), c1 = vcltq_u16(vsubq_u16(s1, vnsp), vncopy);
            cpm = neon_nibble_mask(vmovn_high_u16(vmovn_u16(c0), c1)) & out;
            out &= ~cpm;
        }
        if (__builtin_popcountll(out) > 8) {
            /* more than half of the group to patch: item by item is cheaper */
            for (int j = 0; j < 16; j++) cde_item(R, &c, vals, spec, i + j, sym[i + j]);
            continue;
        }
        neon_dict16_store(vals + i, s0, s1, fits16, t16, tlo, thi); /* items not ok are rewritten below */
        if (spec) vst1q_u8(spec + i, vandq_u8(vqtbl1q_u8(spv, sb), ok));
        while (out) {
            int j = __builtin_ctzll(out) >> 2;
            cde_item(R, &c, vals, spec, i + j, sym[i + j]);
            out &= out - 1;
        }
        while (cpm) {
            int j = __builtin_ctzll(cpm) >> 2;
            int64_t k = i + j, d = (int64_t)(sym[k] - nsp) + 1;
            if (d > k) { *cur = c; return -1; }
            vals[k] = vals[k - d];
            if (spec) spec[k] = 0;
            cpm &= cpm - 1;
        }
    }
    *cur = c;
    return i;
}
#endif

/* The items at the start of a lane that the SIMD variant in use resolves (the rest go item by item through
   cde_resolve_scalar), or -1 for a corrupt item. prefix: the lane has special or copy symbols. */
static int64_t cde_resolve_vec(const CdeRun *R, CdeCur *cur, const uint16_t *restrict sym, int64_t *restrict vals,
                               uint8_t *restrict spec, int64_t n, const int64_t *dict, int prefix) {
    int v = isa();
    (void)v;
#if defined(AURA_X86)
    if (v >= ISA_AVX2) {
        if (prefix) return cde_resolve_avx2_prefix(R, cur, sym, vals, spec, n, dict);
        if (v == ISA_AVX512 && n >= 32) return cde_resolve_avx512(R, cur, sym, vals, spec, n, dict);
        return cde_resolve_avx2(R, cur, sym, vals, spec, n, dict);
    }
#elif defined(AURA_ARM64)
    if (v == ISA_NEON)
        return prefix ? cde_resolve_neon_prefix(R, cur, sym, vals, spec, n, dict)
                      : cde_resolve_neon(R, cur, sym, vals, spec, n, dict);
#endif
    (void)R; (void)cur; (void)sym; (void)vals; (void)spec; (void)n; (void)dict; (void)prefix;
    return 0;
}

/* Decode length-prefixed integer/special lane into vals[0..n) and optional spec[0..n).
   Includes AVX2 16-wide VPSHUFB dictionary resolution fast path when symbols are hot!
   Accepts optional pre-allocated sym_scratch (size >= n + IL_W) to avoid per-lane malloc/mmap.
   Sets *out_is_const = 1 if lane was L_CONST (allowing SIMD ramp fast path on OP_STEP!). */
static int dec_lane_base(BufR *outer_r, int64_t *restrict vals, uint8_t *restrict spec, int n_spec,
                         const uint8_t *ext, int nctx, int64_t n, int *out_is_const,
                         uint16_t *sym_scratch, int64_t sym_cap,
                         uint16_t *csym_scratch, int64_t csym_cap, int sub);

/* L_RLE body (6.8) after the mode byte: run values and run lengths, expanded into vals / spec.
   The R run values (and their special codes) are decoded straight into the last R items of vals (and
   spec) and expanded from the front: run j ends at most at item n - R + j (each later run holds at
   least one item), the place of its own value, which is read before the run is written. Short runs are
   written four items at a time while those stores stay below the next run value. */
static int dec_lane_rle(BufR *r, int64_t *restrict vals, uint8_t *restrict spec, int n_spec, int64_t n,
                        uint16_t *sym_scratch, int64_t sym_cap, uint16_t *csym_scratch, int64_t csym_cap) {
    uint64_t R = br_uv(r);
    if (r->err || R < 1 || R > (uint64_t)n) return -1;
    int64_t tail = n - (int64_t)R;
    int64_t *rl = (int64_t *)malloc(sizeof(int64_t) * (size_t)R);
    int rc = -1;
    if (!rl) goto out;
    if (dec_lane_base(r, vals + tail, spec ? spec + tail : NULL, n_spec, NULL, 1, (int64_t)R, NULL,
                      sym_scratch, sym_cap, csym_scratch, csym_cap, 1) < 0 ||
        dec_lane_base(r, rl, NULL, 0, NULL, 1, (int64_t)R, NULL, sym_scratch, sym_cap, csym_scratch, csym_cap, 1) < 0)
        goto out;
    int64_t pos = 0;
    for (int64_t j = 0; j < (int64_t)R; j++) {
        int64_t l = rl[j];
        if (l < 0 || l >= n - pos) goto out;
        uint8_t sp = spec ? spec[tail + j] : 0;
        int64_t v = sp ? 0 : vals[tail + j];
        int64_t len = l + 1, i = pos, si = pos;
        if (pos + 3 <= tail + j) {
            vals[pos] = v; vals[pos + 1] = v; vals[pos + 2] = v; vals[pos + 3] = v;
            if (spec) { uint32_t s4 = 0x01010101u * sp; memcpy(spec + pos, &s4, 4); }
            i = si = pos + 4;
        }
        for (int64_t e = pos + len; i < e; i++) vals[i] = v;
        if (spec && pos + len > si) memset(spec + si, sp, (size_t)(pos + len - si));
        pos += len;
    }
    rc = (pos == n && r->p == r->end) ? 0 : -1;
out:
    free(rl);
    return rc;
}

/* L_SPLIT body (6.9) after the mode byte: the top-bits lane, then exactly ceil(n * B / 8) bytes of low bits */
static int dec_lane_split(BufR *r, int64_t *restrict vals, uint8_t *restrict spec, const uint8_t *ext, int nctx,
                          int64_t n) {
    int B = br_u8(r);
    if (r->err || (B != 23 && B != 52)) return -1;
    if (dec_lane_base(r, vals, NULL, 0, ext, nctx, n, NULL, NULL, 0, NULL, 0, 1) < 0) return -1;
    uint64_t len = (uint64_t)(r->end - r->p);
    if (len != ((uint64_t)n * (uint64_t)B + 7) / 8) return -1;
    const uint8_t *rb = r->p;
    for (int64_t i = 0; i < n; i++) {
        uint64_t h = (uint64_t)vals[i];
        if (h >> (64 - B)) return -1;
        int64_t bpos = i * B;
        uint64_t byte = (uint64_t)(bpos >> 3), lo;
        if (byte + 8 <= len) {
            lo = rb_bits(rb, bpos, B);
        } else {
            uint8_t tail[16] = {0};
            memcpy(tail, rb + byte, (size_t)(len - byte));
            lo = rb_bits(tail, bpos & 7, B);
        }
        vals[i] = (int64_t)((h << B) | lo);
    }
    if (spec) memset(spec, 0, (size_t)n);
    r->p = r->end;
    return 0;
}

static int dec_lane_int_ex(BufR *outer_r, int64_t *restrict vals, uint8_t *restrict spec, int n_spec,
                           const uint8_t *ext, int nctx, int64_t n, int *out_is_const,
                           uint16_t *sym_scratch, int64_t sym_cap,
                           uint16_t *csym_scratch, int64_t csym_cap) {
    return dec_lane_base(outer_r, vals, spec, n_spec, ext, nctx, n, out_is_const, sym_scratch, sym_cap,
                         csym_scratch, csym_cap, 0);
}

static int dec_lane_base(BufR *outer_r, int64_t *restrict vals, uint8_t *restrict spec, int n_spec,
                         const uint8_t *ext, int nctx, int64_t n, int *out_is_const,
                         uint16_t *sym_scratch, int64_t sym_cap,
                         uint16_t *csym_scratch, int64_t csym_cap, int sub) {
    if (out_is_const) *out_is_const = 0;
    uint64_t lane_len = br_uv(outer_r);
    if (outer_r->err || lane_len > (uint64_t)(outer_r->end - outer_r->p)) return -1;
    BufR r = {outer_r->p, outer_r->p + lane_len, 0};
    outer_r->p += lane_len;

    uint8_t mode = br_u8(&r);
    if (r.err) return -1;

    if (mode == L_EMPTY) {
        return (n == 0 && r.p == r.end) ? 0 : -1;
    }
    if (n == 0) return -1;

    if (mode == L_CONST) {
        uint8_t sp0 = br_u8(&r);
        int64_t v0  = sp0 ? 0 : br_sv(&r);
        if (r.err || r.p != r.end || (sp0 && (!spec || sp0 > n_spec))) return -1;
        if (spec) memset(spec, sp0, (size_t)n);
        if (!sp0) {
            for (int64_t i = 0; i < n; i++) vals[i] = v0;
            if (out_is_const) *out_is_const = 1;
        } else {
            memset(vals, 0, sizeof(int64_t) * (size_t)n);
        }
        return 0;
    }

    if (mode == L_SPARSE) {
        if (spec) memset(spec, 0, (size_t)n);
        int nc = br_u8(&r);
        if (r.err || nc < 1 || nc > 8) return -1;
        int64_t def[8];
        for (int c = 0; c < nc; c++) def[c] = br_sv(&r);
        uint64_t nexc = br_uv(&r);
        if (r.err || nexc > (uint64_t)n) return -1;
        if (nc == 1) {
            int64_t d0 = def[0];
            for (int64_t i = 0; i < n; i++) vals[i] = d0;
        } else {
            if (!ext) return -1;
            for (int64_t i = 0; i < n; i++) {
                if (ext[i] >= nc) return -1;
                vals[i] = def[ext[i]];
            }
        }
        int64_t prev = -1;
        for (uint64_t j = 0; j < nexc; j++) {
            uint64_t gap = br_uv(&r);
            int64_t  ev  = br_sv(&r);
            if (r.err || gap >= (uint64_t)(n - 1 - prev)) return -1;
            prev += 1 + (int64_t)gap;
            vals[prev] = ev;
        }
        return (r.p == r.end) ? 0 : -1;
    }

    if (mode == L_RLE) return sub ? -1 : dec_lane_rle(&r, vals, spec, n_spec, n, sym_scratch, sym_cap, csym_scratch,
                                                     csym_cap);
    if (mode == L_SPLIT) return sub ? -1 : dec_lane_split(&r, vals, spec, ext, nctx, n);

    if (mode == L_RAW64) {
        uint8_t hs = br_u8(&r);
        if (r.err || hs > 1 || (hs && (!spec || n_spec < 1))) return -1;
        if ((uint64_t)n > (UINT64_MAX - 1) / 9) return -1;
        uint64_t need = 8ULL * (uint64_t)n + (hs ? (uint64_t)n : 0ULL);
        if ((uint64_t)(r.end - r.p) != need) return -1;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        memcpy(vals, r.p, 8 * (size_t)n);
#else
        for (int64_t k = 0; k < n; k++) vals[k] = (int64_t)rd64le(r.p + 8 * k);
#endif
        if (hs) {
            const uint8_t *sp_p = r.p + 8 * (size_t)n;
            for (int64_t k = 0; k < n; k++) {
                uint8_t sc = sp_p[k];
                if (sc > (uint8_t)n_spec) return -1;
                spec[k] = sc;
                if (sc) vals[k] = 0;
            }
        } else if (spec) {
            memset(spec, 0, (size_t)n);
        }
        r.p = r.end;
        return 0;
    }

    if (mode != L_CDE) return -1;

    uint8_t cflags = br_u8(&r);
    int is_unsigned = (cflags & CF_UNSIGNED) != 0;
    int has_spec    = (cflags & CF_SENTINEL) != 0;
    int has_copy    = (cflags & CF_COPY) != 0;
    int nsp = 0;
    if (has_spec) {
        nsp = br_u8(&r);
        if (!spec || nsp < 1 || nsp > n_spec) return -1;
    } else if (spec) {
        memset(spec, 0, (size_t)n);
    }

    uint64_t g = br_uv(&r);
    uint64_t K = br_uv(&r);
    if (r.err || g == 0 || g > (uint64_t)INT64_MAX || K > 256) return -1;
    int64_t dict[256];
    for (uint64_t j = 0; j < K; j++) {
        int64_t dx = is_unsigned ? (int64_t)br_uv(&r) : br_sv(&r);
        dict[j] = (int64_t)((uint64_t)dx * g);
    }
    uint64_t E = br_uv(&r);
    if (r.err || E > 512) return -1;

    int C_nsym = has_copy ? CDE_COPY : 0;
    int S_pre  = nsp + C_nsym;
    int S_tot  = S_pre + (int)K + (int)E;
    if (S_tot < 1 || S_tot > CDE_SMAX) return -1;

    /* Symbol table (see CdeSym). An invalid escape class fails the lane whether or not an item uses it. */
    CdeSym tab[CDE_SMAX];
    int wide_bits = 0;
    for (int s = 0; s < S_pre; s++) {
        tab[s].base = 0; tab[s].mul = 0; tab[s].nb = 0;
        tab[s].spc = (uint8_t)(s < nsp ? s + 1 : 0);
    }
    for (uint64_t j = 0; j < K; j++) {
        CdeSym *t = &tab[S_pre + (int)j];
        t->base = (uint64_t)dict[j]; t->mul = 1; t->nb = 0; t->spc = 0;
    }
    for (uint64_t e = 0; e < E; e++) {
        if (r.end - r.p < 2) return -1;
        uint16_t cls = rd16le(r.p);
        r.p += 2;
        int bl = cls & 0x7F, sgn = (cls >> 7) & 1, mant = (cls >> 8) & 3, de = (cls >> 10) & 0x1F;
        if (bl > 64 || de > 18 || (is_unsigned && sgn)) return -1;
        int nb = bl >= 3 ? bl - 3 : 0;
        uint64_t m = P10U[de] * g;
        CdeSym *t = &tab[S_pre + (int)K + (int)e];
        t->base = bl == 0 ? 0ULL : bl == 1 ? 1ULL : bl == 2 ? (2ULL | (uint64_t)mant)
                : ((4ULL | (uint64_t)mant) << nb);
        t->mul = (!is_unsigned && sgn) ? 0ULL - m : m;
        t->nb = (uint8_t)nb;
        t->spc = 0;
        if (nb > 56) wide_bits = 1;
    }

    uint8_t coder = br_u8(&r);
    if (r.err) return -1;

    int own_sym = 0;
    uint16_t *sym = (sym_scratch && sym_cap >= n + IL_W)
        ? sym_scratch
        : (uint16_t *)malloc(sizeof(uint16_t) * (size_t)(n + IL_W));
    if (!sym) return -1;
    if (sym != sym_scratch) own_sym = 1;

    /* Symbols; with CODER_SHUF32 the hot stream (H = cold) and the cold stream, merged by cde_item */
    int nc_eff = (ext && nctx > 1) ? nctx : 1;
    int sym_rc = -1;
    int hot = -1;
    uint64_t ncold = 0;
    uint16_t *csym = NULL;
    int own_csym = 0;
    if (coder == CODER_SHUF32) {
        int H_hot = br_u8(&r);
        if (!r.err && H_hot >= 1 && H_hot <= 15 && H_hot < S_tot &&
            dec_rans_il32(&r, sym, n, H_hot + 1, nc_eff > 1 ? ext : NULL, nc_eff) == 0) {
            hot = H_hot;
            ncold = br_uv(&r);
            if (!r.err && ncold <= (uint64_t)n) {
                if (ncold == 0) {
                    sym_rc = 0;
                } else {
                    uint8_t ccoder = br_u8(&r);
                    int S_cold = S_tot - H_hot;
                    csym = (csym_scratch && csym_cap >= (int64_t)ncold + IL_W)
                        ? csym_scratch
                        : (uint16_t *)malloc(sizeof(uint16_t) * (size_t)(ncold + IL_W));
                    if (csym) {
                        if (csym != csym_scratch) own_csym = 1;
                        if (ccoder == 3 && S_cold == 1) { memset(csym, 0, sizeof(uint16_t) * (size_t)ncold); sym_rc = 0; }
                        else if (ccoder == CODER_IL32) sym_rc = dec_rans_il32(&r, csym, (int64_t)ncold, S_cold, NULL, 1);
                        else if (ccoder == CODER_STATIC) sym_rc = dec_rans_static(&r, csym, (int64_t)ncold, S_cold);
                        if (sym_rc == 0) memset(csym + ncold, 0, sizeof(uint16_t) * IL_W);
                    }
                }
            }
        }
    } else if (coder == 3 && S_tot == 1) {
        memset(sym, 0, sizeof(uint16_t) * (size_t)n);
        sym_rc = 0;
    } else if (coder == CODER_IL32) {
        sym_rc = dec_rans_il32(&r, sym, n, S_tot, nc_eff > 1 ? ext : NULL, nc_eff);
    } else if (coder == CODER_STATIC) {
        sym_rc = dec_rans_static(&r, sym, n, S_tot);
    }

    uint64_t raw_len = 0;
    if (sym_rc == 0) {
        raw_len = br_uv(&r);
        if (r.err || raw_len != (uint64_t)(r.end - r.p)) sym_rc = -1;
    }
    if (sym_rc < 0) {
        if (own_sym) free(sym);
        if (own_csym) free(csym);
        return -1;
    }

    uint8_t tail_rb[64] = {0};
    if (raw_len > 0) {
        size_t tcopy = raw_len > 40 ? 40 : (size_t)raw_len;
        memcpy(tail_rb, r.p + (raw_len - tcopy), tcopy);
    }
    CdeRun R = {
        .t        = tab,
        .rb       = r.p,
        .raw_len  = raw_len,
        .fast_lim = (raw_len >= 8 && !wide_bits) ? (int64_t)(raw_len - 8) * 8 : -1,
        .tail_rb  = tail_rb,
        .csym     = csym ? csym : g_zero_csym,
        .ncold    = (int64_t)ncold,
        .hot      = hot,
        .nsp      = nsp,
        .ncopy    = C_nsym,
        .K        = (int)K
    };
    CdeCur cur = {0, 0, 0};
    /* Without specials a caller's spec buffer was cleared above and every item leaves it 0 */
    uint8_t *rspec = has_spec ? spec : NULL;
    int64_t i = 0;
    i = cde_resolve_vec(&R, &cur, sym, vals, rspec, n, dict, nsp || C_nsym);
    if (i < 0) cur.err = 1;
    if (!cur.err) cde_resolve_scalar(&R, &cur, sym, vals, rspec, i, n);

    if (own_sym) free(sym);
    if (own_csym) free(csym);
    if (cur.err || cur.ci != R.ncold) return -1;
    return (((cur.bpos + 7) >> 3) == (int64_t)raw_len) ? 0 : -1;
}

static int dec_lane_int(BufR *outer_r, int64_t *restrict vals, uint8_t *restrict spec, int n_spec,
                        const uint8_t *ext, int nctx, int64_t n, int *out_is_const) {
    return dec_lane_int_ex(outer_r, vals, spec, n_spec, ext, nctx, n, out_is_const, NULL, 0, NULL, 0);
}

/* =========================================================================
   7. SIMD Prefix Scans, VPCLMULQDQ XOR, Bias-Magic Float64 & NT Stores
   ========================================================================= */

#if defined(AURA_X86)
/* simd_prefix_sum_i64 for n >= 2 (x[0] = seed already) */
static AURA_TGT_AVX2 void prefix_sum_avx2(int64_t *restrict x, int64_t n, int64_t seed, int is_const_step) {
    if (is_const_step) {
        int64_t step = x[1];
        __m256i cur = _mm256_setr_epi64x(
            wadd(seed, step), wadd(seed, (int64_t)(2ULL * (uint64_t)step)),
            wadd(seed, (int64_t)(3ULL * (uint64_t)step)), wadd(seed, (int64_t)(4ULL * (uint64_t)step)));
        __m256i st4 = _mm256_set1_epi64x((int64_t)(4ULL * (uint64_t)step));
        int64_t i = 1;
        for (; i + 4 <= n; i += 4) {
            _mm256_storeu_si256((__m256i *)(x + i), cur);
            cur = _mm256_add_epi64(cur, st4);
        }
        for (; i < n; i++) x[i] = wadd(x[i - 1], step);
        return;
    }
    __m256i acc = _mm256_set1_epi64x(seed);
    const __m256i mask_hi = _mm256_set_epi64x(-1, -1, 0, 0);
    int64_t i = 1;
    for (; i + 4 <= n; i += 4) {
        __m256i v  = _mm256_loadu_si256((const __m256i *)(x + i));
        __m256i s1 = _mm256_add_epi64(v, _mm256_slli_si256(v, 8));
        __m256i c2 = _mm256_permute4x64_epi64(s1, 0x55);
        __m256i s2 = _mm256_add_epi64(s1, _mm256_and_si256(c2, mask_hi));
        __m256i r  = _mm256_add_epi64(s2, acc);
        _mm256_storeu_si256((__m256i *)(x + i), r);
        acc = _mm256_permute4x64_epi64(r, 0xFF);
    }
    int64_t last = x[i - 1];
    for (; i < n; i++) { last = wadd(last, x[i]); x[i] = last; }
}
#endif

static void simd_prefix_sum_i64(int64_t *restrict x, int64_t n, int64_t seed, int is_const_step) {
    if (n <= 0) return;
    x[0] = seed;
    if (n == 1) return;
    int v = isa();
    (void)v;
#if defined(AURA_X86)
    if (v >= ISA_AVX2) { prefix_sum_avx2(x, n, seed, is_const_step); return; }
#elif defined(AURA_ARM64)
    if (v == ISA_NEON) {
        /* Wrapping int64 sums in two-lane vectors: the running sums of each 4 values are formed without the
           carry from the left, which then needs one add per 4 values (the scalar loop: one per value) */
        if (is_const_step) {
            uint64_t step = (uint64_t)x[1], c[8];
            for (int k = 0; k < 8; k++) c[k] = (uint64_t)seed + (uint64_t)(k + 1) * step;
            uint64x2_t c0 = vld1q_u64(c), c1 = vld1q_u64(c + 2), c2 = vld1q_u64(c + 4), c3 = vld1q_u64(c + 6);
            const uint64x2_t st8 = vdupq_n_u64(8 * step);
            uint64_t *u = (uint64_t *)x;
            int64_t i = 1;
            for (; i + 8 <= n; i += 8) {
                vst1q_u64(u + i, c0);
                vst1q_u64(u + i + 2, c1);
                vst1q_u64(u + i + 4, c2);
                vst1q_u64(u + i + 6, c3);
                c0 = vaddq_u64(c0, st8);
                c1 = vaddq_u64(c1, st8);
                c2 = vaddq_u64(c2, st8);
                c3 = vaddq_u64(c3, st8);
            }
            for (; i < n; i++) x[i] = wadd(x[i - 1], (int64_t)step);
            return;
        }
        /* unsigned lanes: the sums wrap, and GCC's vaddq_s64 is a signed (overflow is undefined) vector add */
        const uint64x2_t z = vdupq_n_u64(0);
        uint64x2_t acc = vdupq_n_u64((uint64_t)seed);
        uint64_t *u = (uint64_t *)x;
        int64_t i = 1;
        for (; i + 4 <= n; i += 4) {
            uint64x2_t a = vld1q_u64(u + i), b = vld1q_u64(u + i + 2);
            a = vaddq_u64(a, vextq_u64(z, a, 1));    /* x0, x0 + x1 */
            b = vaddq_u64(b, vextq_u64(z, b, 1));    /* x2, x2 + x3 */
            b = vaddq_u64(b, vdupq_laneq_u64(a, 1)); /* x0 + x1 + x2, x0 + ... + x3 */
            vst1q_u64(u + i, vaddq_u64(a, acc));
            vst1q_u64(u + i + 2, vaddq_u64(b, acc));
            acc = vaddq_u64(acc, vdupq_laneq_u64(b, 1));
        }
        int64_t last = x[i - 1];
        for (; i < n; i++) { last = wadd(last, x[i]); x[i] = last; }
        return;
    }
#endif
    /* With a constant step only x[1] holds a value; the rest of the buffer is not initialised */
    int64_t acc = seed, cst = x[1];
    for (int64_t i = 1; i < n; i++) { acc = wadd(acc, is_const_step ? cst : x[i]); x[i] = acc; }
}

#if defined(AURA_X86)
static AURA_TGT_AVX2 void prefix_xor_avx2(const int64_t *restrict flips, uint8_t *restrict out, int64_t n, uint8_t seed) {
    const __m128i ones = _mm_set1_epi8(-1);
    const __m128i bit_lut = _mm_set_epi8(
        (char)0x80, 0x40, 0x20, 0x10, 0x08, 0x04, 0x02, 0x01,
        (char)0x80, 0x40, 0x20, 0x10, 0x08, 0x04, 0x02, 0x01);
    const __m128i shuf_b = _mm_set_epi8(1,1,1,1,1,1,1,1, 0,0,0,0,0,0,0,0);
    __m128i carry = _mm_set1_epi8((char)(seed & 1));
    int64_t i = 1;
    for (; i + 16 <= n; i += 16) {
        /* Pack 16 int64 0/1 flips -> 16 bytes -> 16-bit mask */
        uint8_t tmp[16];
        for (int j = 0; j < 16; j++) tmp[j] = (uint8_t)(flips[i + j] & 1);
        __m128i pk = _mm_loadu_si128((const __m128i *)tmp);
        uint32_t m = (uint32_t)_mm_movemask_epi8(_mm_slli_epi16(pk, 7));
        uint32_t px = (uint32_t)_mm_cvtsi128_si32(_mm_clmulepi64_si128(_mm_cvtsi32_si128((int)m), ones, 0));
        __m128i bvec = _mm_shuffle_epi8(_mm_cvtsi32_si128((int)px), shuf_b);
        __m128i res  = _mm_and_si128(_mm_cmpeq_epi8(_mm_and_si128(bvec, bit_lut), bit_lut), _mm_set1_epi8(1));
        res = _mm_xor_si128(res, carry);
        _mm_storeu_si128((__m128i *)(out + i), res);
        carry = _mm_shuffle_epi8(res, _mm_set1_epi8(15));
    }
    uint8_t cur = out[i - 1];
    for (; i < n; i++) { cur ^= (uint8_t)(flips[i] & 1); out[i] = cur; }
}
#endif

/* VPCLMULQDQ + VPSHUFB 1-instruction parallel prefix-XOR for boolean/side flip lanes */
static void simd_prefix_xor_u8(const int64_t *restrict flips, uint8_t *restrict out, int64_t n, uint8_t seed) {
    if (n <= 0) return;
    out[0] = seed & 1;
    if (n == 1) return;
    int v = isa();
    (void)v;
#if defined(AURA_X86)
    if (v >= ISA_AVX2) { prefix_xor_avx2(flips, out, n, seed); return; }
#elif defined(AURA_ARM64)
    if (v == ISA_NEON) {
        /* 16 flips per step: their low bytes narrowed to one vector, a log-step prefix XOR across the 16 bytes, then
           the previous output bit XOR-ed in */
        const uint8x16_t z = vdupq_n_u8(0), one = vdupq_n_u8(1);
        uint8x16_t carry = vdupq_n_u8((uint8_t)(seed & 1));
        int64_t i = 1;
        for (; i + 16 <= n; i += 16) {
            const uint64_t *f = (const uint64_t *)(flips + i);
            uint32x4_t w0 = vmovn_high_u64(vmovn_u64(vld1q_u64(f + 0)), vld1q_u64(f + 2));
            uint32x4_t w1 = vmovn_high_u64(vmovn_u64(vld1q_u64(f + 4)), vld1q_u64(f + 6));
            uint32x4_t w2 = vmovn_high_u64(vmovn_u64(vld1q_u64(f + 8)), vld1q_u64(f + 10));
            uint32x4_t w3 = vmovn_high_u64(vmovn_u64(vld1q_u64(f + 12)), vld1q_u64(f + 14));
            uint16x8_t h0 = vmovn_high_u32(vmovn_u32(w0), w1), h1 = vmovn_high_u32(vmovn_u32(w2), w3);
            uint8x16_t v = vandq_u8(vmovn_high_u16(vmovn_u16(h0), h1), one);
            v = veorq_u8(v, vextq_u8(z, v, 15));
            v = veorq_u8(v, vextq_u8(z, v, 14));
            v = veorq_u8(v, vextq_u8(z, v, 12));
            v = veorq_u8(v, vextq_u8(z, v, 8));
            v = veorq_u8(v, carry);
            vst1q_u8(out + i, v);
            carry = vdupq_laneq_u8(v, 15);
        }
        uint8_t cur = out[i - 1];
        for (; i < n; i++) { cur ^= (uint8_t)(flips[i] & 1); out[i] = cur; }
        return;
    }
#endif
    uint8_t cur = seed & 1;
    for (int64_t i = 1; i < n; i++) { cur ^= (uint8_t)(flips[i] & 1); out[i] = cur; }
}

#if defined(AURA_X86)
/* 16 flips at a time: their running XOR as 16 bitmap bits (carry: the last bit so far); the flips done */
static AURA_TGT_AVX2 int64_t prefix_xor_bitmap_avx2(const int64_t *restrict flips, uint8_t *restrict dst_bits,
                                                    int64_t n, uint32_t *carry_io) {
    uint32_t carry_bit = *carry_io;
    int64_t i = 0;
    const __m128i ones = _mm_set1_epi8(-1);
    for (; i + 16 <= n; i += 16) {
        uint8_t tmp[16];
        for (int j = 0; j < 16; j++) tmp[j] = (uint8_t)(flips[i + j] & 1);
        __m128i pk = _mm_loadu_si128((const __m128i *)tmp);
        uint32_t m = (uint32_t)_mm_movemask_epi8(_mm_slli_epi16(pk, 7));
        uint32_t px = (uint32_t)_mm_cvtsi128_si32(_mm_clmulepi64_si128(_mm_cvtsi32_si128((int)m), ones, 0));
        uint16_t out16 = (uint16_t)((px ^ (0u - carry_bit)) & 0xFFFFu);
        memcpy(dst_bits + (i >> 3), &out16, 2);
        carry_bit = (uint32_t)(out16 >> 15);
    }
    *carry_io = carry_bit;
    return i;
}

/* 32 flags at a time into bitmap bits (invert: bit = flag == 0); the flags done */
static AURA_TGT_AVX2 int64_t pack_bitmap_avx2(const uint8_t *restrict src, int64_t n, uint8_t *restrict dst_bits,
                                              int invert) {
    int64_t i = 0;
    const __m256i zero = _mm256_setzero_si256();
    for (; i + 32 <= n; i += 32) {
        __m256i v = _mm256_loadu_si256((const __m256i *)(src + i));
        uint32_t eq0 = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(v, zero));
        uint32_t bits = invert ? eq0 : ~eq0;
        memcpy(dst_bits + (i >> 3), &bits, 4);
    }
    return i;
}
#endif

/* Direct VPCLMULQDQ prefix-XOR into LSB-first 1-bit Arrow boolean bitmap (flips[0] holds seed & 1) */
static void simd_prefix_xor_bitmap(const int64_t *restrict flips, uint8_t *restrict dst_bits, int64_t n) {
    if (n <= 0) return;
    uint32_t carry_bit = 0;
    int64_t i = 0;
#if defined(AURA_X86)
    if (isa() >= ISA_AVX2) i = prefix_xor_bitmap_avx2(flips, dst_bits, n, &carry_bit);
#endif
    uint8_t cur = (uint8_t)carry_bit;
    for (; i + 8 <= n; i += 8) {
        uint8_t b = 0;
        for (int j = 0; j < 8; j++) {
            cur ^= (uint8_t)(flips[i + j] & 1);
            b |= (uint8_t)(cur << j);
        }
        dst_bits[i >> 3] = b;
    }
    if (i < n) {
        uint8_t b = 0;
        for (int j = 0; i + j < n; j++) {
            cur ^= (uint8_t)(flips[i + j] & 1);
            b |= (uint8_t)(cur << j);
        }
        dst_bits[i >> 3] = b;
    }
}

/* Pack uint8_t[n] flags into LSB-first 1-bit Arrow bitmap:
   - invert == 0: bit = (src[k] != 0)
   - invert == 1: bit = (src[k] == 0)  (Arrow validity bitmap: 1 = valid, 0 = null)
   - pad_ones != 0: set trailing unused bits in the final partial byte to 1 */
static void pack_u8_to_bitmap(const uint8_t *restrict src, int64_t n, uint8_t *restrict dst_bits,
                              int invert, int pad_ones) {
    if (n <= 0) return;
    int64_t nbytes = (n + 7) >> 3;
    if (!src) {
        memset(dst_bits, invert ? 0xFF : 0x00, (size_t)nbytes);
        if (!invert && pad_ones && (n & 7)) dst_bits[nbytes - 1] |= (uint8_t)(0xFFu << (n & 7));
        if (invert && !pad_ones && (n & 7)) dst_bits[nbytes - 1] &= (uint8_t)((1u << (n & 7)) - 1u);
        return;
    }
    int64_t i = 0;
#if defined(AURA_X86)
    if (isa() >= ISA_AVX2) i = pack_bitmap_avx2(src, n, dst_bits, invert);
#endif
    for (; i + 8 <= n; i += 8) {
        uint8_t b = 0;
        for (int j = 0; j < 8; j++) {
            uint8_t bit = invert ? (uint8_t)(src[i + j] == 0) : (uint8_t)(src[i + j] != 0);
            b |= (uint8_t)(bit << j);
        }
        dst_bits[i >> 3] = b;
    }
    if (i < n) {
        uint8_t b = pad_ones ? (uint8_t)(0xFFu << (n & 7)) : 0;
        for (int j = 0; i + j < n; j++) {
            uint8_t bit = invert ? (uint8_t)(src[i + j] == 0) : (uint8_t)(src[i + j] != 0);
            b |= (uint8_t)(bit << j);
        }
        dst_bits[i >> 3] = b;
    }
}

/* out_is_f64 of AuraColOut: any of its low six bits asks for doubles (it was a 0 / 1 flag), the top two
   for bitmaps (AURA_OUT_BITMAP_VALS, AURA_OUT_BITMAP_NULLS) */
#define OUT_F64_BITS 0x3Fu
#define OUT_BITMAPS  (AURA_OUT_BITMAP_VALS | AURA_OUT_BITMAP_NULLS)

static inline void emit_nulls_col(const uint8_t *col_null, int64_t n, const AuraColOut *o, int64_t off) {
    if (!o || !o->nulls || n <= 0) return;
    if ((o->out_is_f64 & AURA_OUT_BITMAP_NULLS) && ((off & 7) == 0)) {
        pack_u8_to_bitmap(col_null, n, o->nulls + (off >> 3), 1, 1);
    } else if (col_null) {
        memcpy(o->nulls + off, col_null, (size_t)n);
    } else {
        memset(o->nulls + off, 0, (size_t)n);
    }
}

#if defined(AURA_X86)
/* int64 copy with streaming stores (the output is too large to stay in cache) */
static AURA_TGT_AVX2 void stream_i64_avx2(const int64_t *restrict src, int64_t n, int64_t *restrict dst) {
    int64_t i = 0;
    while (i < n && (((uintptr_t)(dst + i) & 31u) != 0)) { dst[i] = src[i]; i++; }
    for (; i + 4 <= n; i += 4)
        _mm256_stream_si256((__m256i *)(dst + i), _mm256_loadu_si256((const __m256i *)(src + i)));
    for (; i < n; i++) dst[i] = src[i];
}
#endif

#if defined(AURA_X86)
/* Orders earlier streaming stores before later stores */
static inline void nt_fence(void) { _mm_sfence(); }
#endif

static void emit_i64_strip(const int64_t *restrict src, int64_t n, int64_t *restrict dst, int use_nt, int do_fence) {
    if (n <= 0) return;
#if defined(AURA_X86)
    if (use_nt && n >= 8 && (((uintptr_t)dst & 7u) == 0) && isa() >= ISA_AVX2) {
        stream_i64_avx2(src, n, dst);
        if (do_fence) nt_fence();
        return;
    }
#endif
    (void)use_nt; (void)do_fence;
    memcpy(dst, src, sizeof(int64_t) * (size_t)n);
}

#if defined(AURA_X86)
static AURA_TGT_AVX512 void emit_f64_avx512(const int64_t *restrict src, int64_t n, uint8_t scale,
                                               double *restrict dst, int use_nt, int do_fence) {
    double p10 = P10D[scale <= 18 ? scale : 0];
    double inv = INV_P10D[scale <= 18 ? scale : 0];
    int64_t i = 0;
    if (use_nt && n >= 16 && (((uintptr_t)dst & 7u) == 0)) {
        while (i < n && (((uintptr_t)(dst + i) & 63u) != 0)) {
            dst[i] = (scale == 0) ? (double)src[i] : ((double)src[i] / p10);
            i++;
        }
    }
    int aligned_nt = use_nt && (((uintptr_t)(dst + i) & 63u) == 0);
    if (scale == 0) {
        for (; i + 8 <= n; i += 8) {
            __m512d vd = _mm512_cvtepi64_pd(_mm512_loadu_si512((const void *)(src + i)));
            if (aligned_nt) _mm512_stream_pd(dst + i, vd);
            else _mm512_storeu_pd(dst + i, vd);
        }
        for (; i < n; i++) dst[i] = (double)src[i];
    } else if (scale <= 18) {
        const __m512d vp10 = _mm512_set1_pd(p10);
        const __m512d vinv = _mm512_set1_pd(inv);
        const __m512i lim  = _mm512_set1_epi64(1LL << 52);
        const __m512i nlim = _mm512_set1_epi64(-(1LL << 52));
        for (; i + 8 <= n; i += 8) {
            __m512i vx = _mm512_loadu_si512((const void *)(src + i));
            __mmask8 bad = _mm512_cmpgt_epi64_mask(vx, lim) | _mm512_cmplt_epi64_mask(vx, nlim);
            if (__builtin_expect(bad == 0, 1)) {
                __m512d vd  = _mm512_cvtepi64_pd(vx);
                __m512d q0  = _mm512_mul_pd(vd, vinv);
                __m512d rem = _mm512_fnmadd_pd(q0, vp10, vd);
                __m512d q   = _mm512_fmadd_pd(rem, vinv, q0);
                if (aligned_nt) _mm512_stream_pd(dst + i, q);
                else _mm512_storeu_pd(dst + i, q);
            } else {
                for (int j = 0; j < 8; j++) dst[i + j] = (double)src[i + j] / p10;
            }
        }
        for (; i < n; i++) dst[i] = (double)src[i] / p10;
    } else {
        for (; i < n; i++) dst[i] = (double)src[i] / P10D[scale <= 22 ? scale : 0];
    }
    if (aligned_nt && do_fence) nt_fence();
}

/* ticks / 10^scale as doubles. True division, never a plain multiplication by the reciprocal: t / 10^s is
   correctly rounded, t * (1 / 10^s) is off by one ULP for roughly a third of decimal values. The FMA sequence
   below (see INV_P10D) gives exactly the quotient of the division for |t| <= 2^51; larger ticks divide. */
static AURA_TGT_AVX2 void emit_f64_fma(const int64_t *restrict src, int64_t n, uint8_t scale,
                                         double *restrict dst, int use_nt, int do_fence) {
    double p10 = P10D[scale <= 18 ? scale : 0];
    double inv = INV_P10D[scale <= 18 ? scale : 0];
    const __m256i magic_i = _mm256_set1_epi64x(0x4338000000000000LL);
    const __m256d magic_d = _mm256_set1_pd(6755399441055744.0);
    const __m256i lim     = _mm256_set1_epi64x(1LL << 51);
    const __m256i nlim    = _mm256_set1_epi64x(-(1LL << 51));
    int64_t i = 0;
    if (use_nt && n >= 8 && (((uintptr_t)dst & 7u) == 0)) {
        while (i < n && (((uintptr_t)(dst + i) & 31u) != 0)) {
            dst[i] = (scale == 0) ? (double)src[i] : ((double)src[i] / p10);
            i++;
        }
    }
    int aligned_nt = use_nt && (((uintptr_t)(dst + i) & 31u) == 0);
    if (scale == 0) {
        for (; i + 4 <= n; i += 4) {
            __m256i vx = _mm256_loadu_si256((const __m256i *)(src + i));
            __m256i bad = _mm256_or_si256(_mm256_cmpgt_epi64(vx, lim), _mm256_cmpgt_epi64(nlim, vx));
            if (__builtin_expect(_mm256_testz_si256(bad, bad), 1)) {
                __m256d vd = _mm256_sub_pd(_mm256_castsi256_pd(_mm256_add_epi64(vx, magic_i)), magic_d);
                if (aligned_nt) _mm256_stream_pd(dst + i, vd);
                else _mm256_storeu_pd(dst + i, vd);
            } else {
                for (int j = 0; j < 4; j++) dst[i + j] = (double)src[i + j];
            }
        }
        for (; i < n; i++) dst[i] = (double)src[i];
    } else if (scale <= 18) {
        const __m256d vp10 = _mm256_set1_pd(p10);
        const __m256d vinv = _mm256_set1_pd(inv);
        for (; i + 4 <= n; i += 4) {
            __m256i vx = _mm256_loadu_si256((const __m256i *)(src + i));
            __m256i bad = _mm256_or_si256(_mm256_cmpgt_epi64(vx, lim), _mm256_cmpgt_epi64(nlim, vx));
            if (__builtin_expect(_mm256_testz_si256(bad, bad), 1)) {
                __m256d vd  = _mm256_sub_pd(_mm256_castsi256_pd(_mm256_add_epi64(vx, magic_i)), magic_d);
                __m256d q0  = _mm256_mul_pd(vd, vinv);
                __m256d rem = _mm256_fnmadd_pd(q0, vp10, vd);
                __m256d q   = _mm256_fmadd_pd(rem, vinv, q0);
                if (aligned_nt) _mm256_stream_pd(dst + i, q);
                else _mm256_storeu_pd(dst + i, q);
            } else {
                for (int j = 0; j < 4; j++) dst[i + j] = (double)src[i + j] / p10;
            }
        }
        for (; i < n; i++) dst[i] = (double)src[i] / p10;
    } else {
        for (; i < n; i++) dst[i] = (double)src[i] / P10D[scale <= 22 ? scale : 0];
    }
    if (aligned_nt && do_fence) nt_fence();
}
#endif

static void emit_f64_strip(const int64_t *restrict src, int64_t n, uint8_t scale,
                           double *restrict dst, int use_nt, int do_fence) {
    if (n <= 0) return;
    if (scale == 255) {
        emit_i64_strip(src, n, (int64_t *)dst, use_nt, do_fence);
        return;
    }
#if defined(AURA_X86)
    int v = isa();
    if (v == ISA_AVX512) { emit_f64_avx512(src, n, scale, dst, use_nt, do_fence); return; }
    if (v == ISA_AVX2) { emit_f64_fma(src, n, scale, dst, use_nt, do_fence); return; }
#endif
    (void)use_nt; (void)do_fence;
    if (scale == 0) {
        for (int64_t i = 0; i < n; i++) dst[i] = (double)src[i];
    } else {
        double p10 = P10D[scale <= 22 ? scale : 0];
        for (int64_t i = 0; i < n; i++) dst[i] = (double)src[i] / p10;
    }
}

/* Write int64 or scaled float64 column to caller output buffer (with AVX-512/FMA & optional NT stream) */
static void emit_numeric_col(const int64_t *restrict src, const uint8_t *restrict nulls, int64_t n,
                             uint8_t scale, uint8_t out_flags, void *dst_base, uint8_t *dst_nulls_base,
                             int64_t dst_offset, int use_nt) {
    AuraColOut tmp_o = {dst_base, dst_nulls_base, out_flags, NULL};
    emit_nulls_col(nulls, n, &tmp_o, dst_offset);
    if (!dst_base || n <= 0) return;

    int want_f64 = (out_flags & OUT_F64_BITS) != 0;
    if (!want_f64) {
        emit_i64_strip(src, n, (int64_t *)dst_base + dst_offset, use_nt, 1);
        return;
    }

    double *dst = (double *)dst_base + dst_offset;
    emit_f64_strip(src, n, scale, dst, use_nt && !nulls, 1);
    if (nulls) {
        for (int64_t k = 0; k < n; k++) if (nulls[k]) dst[k] = NAN;
    }
}

/* =========================================================================
   8. Seeded Orderbook / Keyed State Engine (BookHT + 256-Tick TZCNT BBO)
   ========================================================================= */

#define MAX_STATE_COLS 8

/* Null handling for nullable slots (BYTES16 carries its own null lane; LADDER/STATE reject NULLABLE):
   - Both sides forward-fill the value under a null (0 before the first valid row of a block), so a
     nullable column is a well-defined reference/context for later columns.
   - RAW and DIFF mark nulls in-band with a special symbol in the value lane.
   - Every other predictor stores a separate 0/1 null lane immediately before its value lane and predicts
     over the forward-filled values, so e.g. STEP costs nothing extra on a null row. */
static inline int slot_null_lane(const AuraSlot *sl) {
    if (!(sl->slot_flags & AURA_SF_NULLABLE) || (sl->slot_flags & AURA_SF_OMIT_WHEN_ZERO)) return 0;
    if (sl->phys_kind == AURA_KIND_BYTES16) return 0;
    switch (sl->pred_op) {
        case AURA_OP_STEP: case AURA_OP_GRID: case AURA_OP_SIGNED_STEP: case AURA_OP_FLIP:
        case AURA_OP_DIFF_PREV: case AURA_OP_CLAMP_HI: case AURA_OP_CLAMP_LO: case AURA_OP_PRODUCT:
        case AURA_OP_KEY_STEP: case AURA_OP_KEY_STATE: case AURA_OP_DELTA_DIFF: case AURA_OP_FLOAT_EXPR:
            return 1;
        default:
            return 0;
    }
}
static inline void null_fill(int64_t *x, const uint8_t *nl, int64_t n, int forward) {
    int64_t last = 0;
    if (forward) { for (int64_t k = 0; k < n; k++) { if (nl[k]) x[k] = last; else last = x[k]; } }
    else         { for (int64_t k = 0; k < n; k++) if (nl[k]) x[k] = 0; }
}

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

static inline uint64_t book_hash(uint8_t grp, int64_t key) {
    return hmix64(((uint64_t)grp * 0x9e3779b97f4a7c15ULL) ^ (uint64_t)key);
}

static int bht_init(BookHT *b, int64_t est_keys) {
    uint64_t cap = 1024;
    while (cap < (uint64_t)est_keys * 2 + 64) cap <<= 1;
    if (b->cap < cap) {
        free(b->t);
        b->t = (BookEnt *)calloc((size_t)cap, sizeof(BookEnt));
        if (!b->t) { b->cap = 0; return -1; }
        b->cap = cap;
    }
    int64_t scap = (int64_t)cap;
    if (b->slotcap < scap) {
        free(b->slots);
        free(b->live);
        b->slots = (uint32_t *)malloc(sizeof(uint32_t) * (size_t)scap);
        b->live  = (uint32_t *)malloc(sizeof(uint32_t) * (size_t)scap);
        if (!b->slots || !b->live) { free(b->slots); free(b->live); b->slots = b->live = NULL; b->slotcap = 0; return -1; }
        b->slotcap = scap;
    }
    b->mask = b->cap - 1;
    b->nslots = 0;
    b->nlive = 0;
    b->gen = 1;
    memset(b->has_best, 0, sizeof(b->has_best));
    memset(b->best_px, 0, sizeof(b->best_px));
    memset(b->bbo_bits, 0, sizeof(b->bbo_bits));
    memset(b->prev_lead_px, 0, sizeof(b->prev_lead_px));
    memset(b->has_lead_px, 0, sizeof(b->has_lead_px));
    return 0;
}

static void bht_reset(BookHT *b) {
    for (int64_t i = 0; i < b->nslots; i++) {
        b->t[b->slots[i]].used = 0;
    }
    b->nslots = 0;
    b->nlive = 0;
    b->gen = 1;
    memset(b->has_best, 0, sizeof(b->has_best));
    memset(b->best_px, 0, sizeof(b->best_px));
    memset(b->bbo_bits, 0, sizeof(b->bbo_bits));
    memset(b->prev_lead_px, 0, sizeof(b->prev_lead_px));
    memset(b->has_lead_px, 0, sizeof(b->has_lead_px));
}

static void bht_free(BookHT *b) {
    free(b->t);
    free(b->slots);
    free(b->live);
    memset(b, 0, sizeof(*b));
}

static int bht_grow(BookHT *b) {
    uint64_t ncap = b->cap * 2;
    BookEnt *nt = (BookEnt *)calloc((size_t)ncap, sizeof(BookEnt));
    uint32_t *ns = (uint32_t *)malloc(sizeof(uint32_t) * (size_t)ncap);
    uint32_t *nl = (uint32_t *)malloc(sizeof(uint32_t) * (size_t)ncap);
    if (!nt || !ns || !nl) { free(nt); free(ns); free(nl); return -1; }
    uint64_t nmask = ncap - 1;
    int64_t cnt = 0, live = 0;
    for (int64_t i = 0; i < b->nslots; i++) {
        BookEnt old = b->t[b->slots[i]];
        if (!old.used) continue;
        uint64_t idx = book_hash(old.group, old.key) & nmask;
        while (nt[idx].used) idx = (idx + 1) & nmask;
        nt[idx] = old;
        ns[cnt++] = (uint32_t)idx;
        if (old.live_pos) { nl[live] = (uint32_t)idx; nt[idx].live_pos = (uint32_t)(++live); }
    }
    free(b->t);
    free(b->slots);
    free(b->live);
    b->t = nt; b->slots = ns; b->live = nl;
    b->cap = ncap; b->slotcap = (int64_t)ncap;
    b->mask = nmask; b->nslots = cnt; b->nlive = live;
    return 0;
}

/* Call after an entry's primary value changed: keeps the list of resting levels in step with it. */
static inline void bht_sync_live(BookHT *b, BookEnt *e) {
    if (e->curr[0] > 0) {
        if (!e->live_pos) {
            b->live[b->nlive] = (uint32_t)(e - b->t);
            e->live_pos = (uint32_t)(++b->nlive);
        }
    } else if (e->live_pos) {
        uint32_t pos = e->live_pos - 1, last = b->live[--b->nlive];
        b->live[pos] = last;
        b->t[last].live_pos = pos + 1;
        e->live_pos = 0;
    }
}

static inline BookEnt *bht_find(const BookHT *b, uint8_t grp, int64_t key) {
    uint64_t idx = book_hash(grp, key) & b->mask;
    for (;;) {
        BookEnt *e = &b->t[idx];
        if (!e->used) return NULL;
        if (e->group == grp && e->key == key) return e;
        idx = (idx + 1) & b->mask;
    }
}

static inline BookEnt *bht_get_or_insert(BookHT *b, uint8_t grp, int64_t key) {
    if ((uint64_t)(b->nslots + 1) * 2 >= b->cap) {
        if (bht_grow(b) < 0) return NULL;
    }
    uint64_t idx = book_hash(grp, key) & b->mask;
    for (;;) {
        BookEnt *e = &b->t[idx];
        if (!e->used) {
            memset(e, 0, sizeof(*e));
            e->key = key;
            e->group = grp;
            e->used = 1;
            b->slots[b->nslots++] = (uint32_t)idx;
            return e;
        }
        if (e->group == grp && e->key == key) return e;
        idx = (idx + 1) & b->mask;
    }
}

/* Block boundary in the writer: a reader starts every block from the seed alone (resting levels, no
   history), so the writer drops everything else too. Removing dead entries here is what keeps a day of
   snapshots from dragging every price ever seen through each later pass. */
static int bht_compact(BookHT *b, int n_state_cols) {
    int64_t n = b->nlive;
    BookEnt *keep = (BookEnt *)malloc(sizeof(BookEnt) * (size_t)(n ? n : 1));
    if (!keep) return -1;
    for (int64_t i = 0; i < n; i++) keep[i] = b->t[b->live[i]];
    for (int64_t i = 0; i < b->nslots; i++) b->t[b->slots[i]].used = 0;
    b->nslots = 0;
    b->nlive = 0;
    for (int64_t i = 0; i < n; i++) {
        BookEnt *e = bht_get_or_insert(b, keep[i].group, keep[i].key);
        if (!e) { free(keep); return -1; }
        for (int sc = 0; sc < n_state_cols; sc++) e->curr[sc] = keep[i].curr[sc];
        e->gen = keep[i].gen;
        bht_sync_live(b, e);
    }
    free(keep);
    return 0;
}

/* Shift 256-bit mask left by sh (1..255): bit d moves to d + sh */
static inline void bbo_shl256(uint64_t m[4], int sh) {
    int w = sh >> 6, b = sh & 63;
    uint64_t out[4] = {0, 0, 0, 0};
    for (int i = 3; i >= w; i--) {
        out[i] = m[i - w] << b;
        if (b && i - w > 0) out[i] |= m[i - w - 1] >> (64 - b);
    }
    memcpy(m, out, 32);
}

/* Shift 256-bit mask right by sh (1..255): bit d + sh moves to d */
static inline void bbo_shr256(uint64_t m[4], int sh) {
    int w = sh >> 6, b = sh & 63;
    uint64_t out[4] = {0, 0, 0, 0};
    for (int i = 0; i + w < 4; i++) {
        out[i] = m[i + w] >> b;
        if (b && i + w + 1 < 4) out[i] |= m[i + w + 1] << (64 - b);
    }
    memcpy(m, out, 32);
}

/* Exact full rebuild of side g's BBO & 256-tick bitset from active BookHT slots (used on snapshots or >255-tick air pockets) */
static void bht_rebuild_side_bbo(BookHT *b, int g) {
    int found = 0;
    int64_t best = 0;
    for (int64_t i = 0; i < b->nlive; i++) {
        const BookEnt *e = &b->t[b->live[i]];
        if (e->group != (uint8_t)g) continue;
        if (!found || (g == 0 ? e->key > best : e->key < best)) {
            best = e->key;
            found = 1;
        }
    }
    b->has_best[g] = (uint8_t)found;
    b->best_px[g]  = best;
    memset(b->bbo_bits[g], 0, 32);
    if (!found) return;
    for (int64_t i = 0; i < b->nlive; i++) {
        const BookEnt *e = &b->t[b->live[i]];
        if (e->group != (uint8_t)g) continue;
        uint64_t d = (g == 0) ? (uint64_t)best - (uint64_t)e->key : (uint64_t)e->key - (uint64_t)best;
        if (d < 256) b->bbo_bits[g][d >> 6] |= 1ULL << (d & 63);
    }
}

/* Fused snapshot eviction + BBO rebuild across both sides in two compact passes over b->live. Bids and asks
   are interleaved in the live list, so both passes pick the side with selects rather than branches. */
static void bht_finish_snapshot(BookHT *b, int n_state_cols, int rebuild_bbo, int num_groups) {
    int64_t best0 = INT64_MIN, best1 = INT64_MAX; /* highest bid, lowest ask */
    int64_t n0 = 0, n1 = 0;
    const int has1 = num_groups > 1;
    for (int64_t i = b->nlive - 1; i >= 0; i--) {
        BookEnt *e = &b->t[b->live[i]];
        if (e->gen != b->gen) {
            for (int sc = 0; sc < n_state_cols; sc++) { e->prev[sc] = e->curr[sc]; e->curr[sc] = 0; }
            bht_sync_live(b, e);
            continue;
        }
        int64_t k = e->key;
        int is0 = e->group == 0, is1 = has1 && e->group == 1;
        best0 = (is0 && k > best0) ? k : best0;
        best1 = (is1 && k < best1) ? k : best1;
        n0 += is0;
        n1 += is1;
    }
    if (!rebuild_bbo) return;
    int found[2] = {n0 > 0 && num_groups > 0, n1 > 0};
    int64_t best[2] = {found[0] ? best0 : 0, found[1] ? best1 : 0};
    for (int g = 0; g < 2 && g < num_groups; g++) {
        b->has_best[g] = (uint8_t)found[g];
        b->best_px[g]  = best[g];
        memset(b->bbo_bits[g], 0, 32);
    }
    if (!found[0] && !found[1]) return;
    uint64_t bits[2][4] = {{0}};
    for (int64_t i = 0; i < b->nlive; i++) {
        const BookEnt *e = &b->t[b->live[i]];
        int g = e->group;
        int ok = g < 2 && g < num_groups && found[g & 1];
        uint64_t d = (g == 0) ? (uint64_t)best[0] - (uint64_t)e->key : (uint64_t)e->key - (uint64_t)best[1];
        uint64_t m = (ok && d < 256) ? 1ULL << (d & 63) : 0;
        bits[g & 1][(d >> 6) & 3] |= m;
    }
    for (int g = 0; g < 2 && g < num_groups; g++)
        if (found[g]) memcpy(b->bbo_bits[g], bits[g], 32);
}

/* a - b, saturated to the int64 range: prices may be any int64, and anything 256 or more ticks away is "far" */
static inline int64_t sdist(int64_t a, int64_t b) {
    __int128 d = (__int128)a - (__int128)b;
    return d > INT64_MAX ? INT64_MAX : (d < INT64_MIN ? INT64_MIN : (int64_t)d);
}

/* Ladder walk: ticks from `px_prev`, moving away from the best price of side g, to the next resting level.
   Returns 1 (the neighbouring tick) when the side is empty or no level rests within the 256-tick window.
   A message that lists the levels it already has, in order, then costs nothing for its prices. */
static inline int64_t bht_next_gap(const BookHT *b, int g, int64_t px_prev) {
    if (!b->has_best[g]) return 1;
    int64_t d; /* a difference beyond int64 is far away either way: the neighbouring tick */
    if ((g == 0) ? __builtin_sub_overflow(b->best_px[0], px_prev, &d) : __builtin_sub_overflow(px_prev, b->best_px[1], &d))
        return 1;
    if (d >= 255 || d < -(1LL << 40)) return 1;
    int from = d < 0 ? 0 : (int)d + 1;
    int w = from >> 6;
    uint64_t m = b->bbo_bits[g][w] & (~0ULL << (from & 63));
    while (!m) {
        if (++w == 4) return 1;
        m = b->bbo_bits[g][w];
    }
    return (int64_t)((w << 6) + __builtin_ctzll(m)) - d;
}

/* Incremental O(1) TZCNT BBO update after setting primary resting size `new_qty` at `(g, px)` */
static inline void bht_update_bbo(BookHT *b, int g, int64_t px, int64_t new_qty) {
    if (g < 0 || g > 1) return;
    if (new_qty > 0) {
        if (!b->has_best[g]) {
            b->has_best[g] = 1;
            b->best_px[g]  = px;
            memset(b->bbo_bits[g], 0, 32);
            b->bbo_bits[g][0] = 1ULL;
            return;
        }
        int64_t d = (g == 0) ? sdist(b->best_px[g], px) : sdist(px, b->best_px[g]);
        if (d < 0) {
            /* Price improves BBO by -d ticks! */
            int64_t imp = d == INT64_MIN ? INT64_MAX : -d;
            b->best_px[g] = px;
            if (imp < 256) {
                bbo_shl256(b->bbo_bits[g], (int)imp);
                b->bbo_bits[g][0] |= 1ULL;
            } else {
                bht_rebuild_side_bbo(b, g);
            }
        } else if (d < 256) {
            b->bbo_bits[g][d >> 6] |= 1ULL << (d & 63);
        }
    } else if (b->has_best[g]) {
        int64_t d = (g == 0) ? sdist(b->best_px[g], px) : sdist(px, b->best_px[g]);
        if (d >= 0 && d < 256) {
            b->bbo_bits[g][d >> 6] &= ~(1ULL << (d & 63));
            if (d == 0) {
                /* Top-of-book wiped! Find next resting level via TZCNT in 1 cycle! */
                int next_d = -1;
                for (int w = 0; w < 4; w++) {
                    if (b->bbo_bits[g][w]) {
                        next_d = (w << 6) + __builtin_ctzll(b->bbo_bits[g][w]);
                        break;
                    }
                }
                if (next_d > 0) {
                    int64_t new_best = (g == 0) ? wdiff(b->best_px[g], next_d) : wadd(b->best_px[g], next_d);
                    bbo_shr256(b->bbo_bits[g], next_d);
                    b->best_px[g] = new_best;
                    /* Populate newly exposed tail ticks [256 - next_d .. 255] via direct BookHT probes */
                    for (int k = 256 - next_d; k < 256; k++) {
                        int64_t probe_px = (g == 0) ? wdiff(new_best, k) : wadd(new_best, k);
                        BookEnt *pe = bht_find(b, (uint8_t)g, probe_px);
                        if (pe && pe->curr[0] > 0) b->bbo_bits[g][k >> 6] |= 1ULL << (k & 63);
                    }
                } else {
                    bht_rebuild_side_bbo(b, g);
                }
            }
        }
    }
}

typedef struct {
    int64_t key;
    int64_t vals[MAX_STATE_COLS];
} SeedItem;

static int cmp_seed_key(const void *a, const void *b) {
    int64_t x = ((const SeedItem *)a)->key, y = ((const SeedItem *)b)->key;
    return x < y ? -1 : (x > y ? 1 : 0);
}

/* Write active resting BookHT snapshot seed at start of a block */
static int bht_write_seed(BufW *w, const BookHT *b, int n_groups, int n_state_cols, int profile) {
    for (int g = 0; g < n_groups; g++) {
        int64_t cnt = 0;
        for (int64_t i = 0; i < b->nlive; i++)
            if (b->t[b->live[i]].group == (uint8_t)g) cnt++;
        bw_uv(w, (uint64_t)cnt);
        if (cnt == 0) continue;
        SeedItem *items = (SeedItem *)malloc(sizeof(SeedItem) * (size_t)cnt);
        int64_t  *col   = (int64_t *)malloc(sizeof(int64_t) * (size_t)cnt);
        if (!items || !col) { free(items); free(col); return -1; }
        int64_t k = 0;
        for (int64_t i = 0; i < b->nlive; i++) {
            const BookEnt *e = &b->t[b->live[i]];
            if (e->group == (uint8_t)g) {
                items[k].key = e->key;
                for (int sc = 0; sc < n_state_cols; sc++) items[k].vals[sc] = e->curr[sc];
                k++;
            }
        }
        qsort(items, (size_t)cnt, sizeof(SeedItem), cmp_seed_key);
        /* Keys stored as first key + monotonic gaps (lane-coded!) */
        bw_sv(w, items[0].key);
        for (int64_t j = 0; j + 1 < cnt; j++) col[j] = wdiff(wdiff(items[j + 1].key, items[j].key), 1);
        if (enc_lane_int(w, col, NULL, 0, NULL, 1, cnt - 1, 0, profile) < 0) {
            free(items); free(col); return -1;
        }
        for (int sc = 0; sc < n_state_cols; sc++) {
            for (int64_t j = 0; j < cnt; j++) col[j] = items[j].vals[sc];
            if (enc_lane_int(w, col, NULL, 0, NULL, 1, cnt, 1, profile) < 0) {
                free(items); free(col); return -1;
            }
        }
        free(items);
        free(col);
    }
    return w->err ? -1 : 0;
}

/* Read block-start BookHT snapshot seed and populate BookHT + BBO bitsets.
   Every resting level was set by a child row of an earlier block, so the seed holds at most
   `child_before` levels in all; a larger count is damage (and would cost memory out of all proportion
   to the bytes that claim it). */
static int bht_read_seed(BufR *r, BookHT *b, int n_groups, int n_state_cols, int skip_only, int64_t child_before) {
    if (!skip_only) bht_reset(b);
    uint64_t total = 0;
    for (int g = 0; g < n_groups; g++) {
        uint64_t cnt = br_uv(r);
        if (r->err || cnt > (1ULL << 24)) return -1;
        total += cnt;
        if (child_before < 0 || total > (uint64_t)child_before) return -1;
        if (cnt == 0) continue;
        int64_t k0 = br_sv(r);
        if (r->err) return -1;
        if (skip_only) {
            if (skip_lane(r) < 0) return -1;
            for (int sc = 0; sc < n_state_cols; sc++) if (skip_lane(r) < 0) return -1;
            continue;
        }
        int64_t *keys = (int64_t *)malloc(sizeof(int64_t) * (size_t)cnt);
        int64_t *vals = (int64_t *)malloc(sizeof(int64_t) * (size_t)cnt * (size_t)n_state_cols);
        if (!keys || !vals) { free(keys); free(vals); return -1; }
        keys[0] = k0;
        if (cnt > 1) {
            if (dec_lane_int(r, keys + 1, NULL, 0, NULL, 1, (int64_t)cnt - 1, NULL) < 0) {
                free(keys); free(vals); return -1;
            }
            for (uint64_t j = 1; j < cnt; j++) keys[j] = wadd(keys[j - 1], wadd(keys[j], 1));
        } else {
            if (skip_lane(r) < 0) { free(keys); free(vals); return -1; }
        }
        for (int sc = 0; sc < n_state_cols; sc++) {
            if (dec_lane_int(r, vals + (size_t)sc * cnt, NULL, 0, NULL, 1, (int64_t)cnt, NULL) < 0) {
                free(keys); free(vals); return -1;
            }
        }
        for (uint64_t j = 0; j < cnt; j++) {
            BookEnt *e = bht_get_or_insert(b, (uint8_t)g, keys[j]);
            if (!e) { free(keys); free(vals); return -1; }
            for (int sc = 0; sc < n_state_cols; sc++) {
                e->curr[sc] = vals[(size_t)sc * cnt + j];
                e->prev[sc] = 0;
            }
            bht_sync_live(b, e);
        }
        if (g < 2) bht_rebuild_side_bbo(b, g);
        free(keys);
        free(vals);
    }
    return 0;
}

/* Extract top `depth` resting (px, qty) pairs for side `g` (0=bid, 1=ask) using TZCNT on bbo_bits first! */
static void bht_extract_top_k(const BookHT *b, int g, int depth, int64_t *out_px, int64_t *out_qty) {
    int got = 0;
    if (b->has_best[g]) {
        for (int w = 0; w < 4 && got < depth; w++) {
            uint64_t m = b->bbo_bits[g][w];
            while (m && got < depth) {
                int bit = __builtin_ctzll(m);
                int d = (w << 6) + bit;
                int64_t px = (g == 0) ? wdiff(b->best_px[g], d) : wadd(b->best_px[g], d);
                BookEnt *e = bht_find(b, (uint8_t)g, px);
                if (e && e->curr[0] > 0) {
                    out_px[got]  = px;
                    out_qty[got] = e->curr[0];
                    got++;
                }
                m &= m - 1;
            }
        }
        /* Rare fallback if top-K extends beyond 256 ticks from best_px */
        if (got < depth) {
            /* One pass over the resting levels, keeping the best (depth - got) that lie beyond the window
               in a small sorted buffer. Distances are unsigned so prices near the int64 limits are safe. */
            int base = got;
            for (int64_t i = 0; i < b->nlive; i++) {
                const BookEnt *e = &b->t[b->live[i]];
                if (e->group != (uint8_t)g) continue;
                uint64_t d = (g == 0) ? (uint64_t)b->best_px[g] - (uint64_t)e->key
                                      : (uint64_t)e->key - (uint64_t)b->best_px[g];
                if (d < 256) continue; /* inside the window: already emitted above */
                int j = got;
                if (got == depth) {
                    int64_t worst = out_px[depth - 1];
                    if (g == 0 ? e->key <= worst : e->key >= worst) continue;
                    j = depth - 1;
                } else {
                    got++;
                }
                while (j > base && (g == 0 ? out_px[j - 1] < e->key : out_px[j - 1] > e->key)) {
                    out_px[j] = out_px[j - 1]; out_qty[j] = out_qty[j - 1]; j--;
                }
                out_px[j] = e->key; out_qty[j] = e->curr[0];
            }
        }
    }
    for (; got < depth; got++) {
        out_px[got]  = INT64_MIN;
        out_qty[got] = 0;
    }
}

/* =========================================================================
   9. Schema Initialization, DAG Dependency Mask & <0.3ms AUTO Discovery
   ========================================================================= */

/* ---- Exact decimal-scale probes (used by bindings to choose a lossless fixed-point scale) ---- */

uint8_t aura_f64_decimal_scale(const double *x, const uint8_t *nulls, int64_t n) {
    if (!x || n <= 0) return 0;
    int s = 0;
    for (int64_t i = 0; i < n;) {
        if ((nulls && nulls[i]) || f64_ticks_exact(x[i], P10D[s])) { i++; continue; }
        do { s++; } while (s <= 18 && !f64_ticks_exact(x[i], P10D[s]));
        if (s > 18) return 255;
        i = 0; /* every earlier value must also hold at the larger scale */
    }
    return (uint8_t)s;
}

uint8_t aura_f32_decimal_scale(const float *x, const uint8_t *nulls, int64_t n) {
    if (!x || n <= 0) return 0;
    int s = 0;
    for (int64_t i = 0; i < n;) {
        if ((nulls && nulls[i]) || f32_ticks_exact(x[i], P10D[s])) { i++; continue; }
        do { s++; } while (s <= 18 && !f32_ticks_exact(x[i], P10D[s]));
        if (s > 18) return 255;
        i = 0;
    }
    return (uint8_t)s;
}

int64_t aura_f32_first_inexact(const float *x, const uint8_t *nulls, int64_t n, uint8_t scale) {
    if (!x || scale > 18) return 0;
    double p10 = P10D[scale];
    for (int64_t i = 0; i < n; i++)
        if (!(nulls && nulls[i]) && !f32_ticks_exact(x[i], p10)) return i;
    return -1;
}

int64_t aura_f64_first_inexact(const double *x, const uint8_t *nulls, int64_t n, uint8_t scale) {
    if (!x || scale > 18) return 0;
    double p10 = P10D[scale];
    for (int64_t i = 0; i < n; i++)
        if (!(nulls && nulls[i]) && !f64_ticks_exact(x[i], p10)) return i;
    return -1;
}

uint8_t aura_f64_round_scale(const double *x, const uint8_t *nulls, int64_t n, uint32_t max_ulps) {
    if (!x || n <= 0) return 0;
    int s = 0;
    for (int64_t i = 0; i < n;) {
        if ((nulls && nulls[i]) || f64_ticks_near(x[i], P10D[s], max_ulps)) { i++; continue; }
        do { s++; } while (s <= 18 && !f64_ticks_near(x[i], P10D[s], max_ulps));
        if (s > 18) return 255;
        i = 0;
    }
    return (uint8_t)s;
}

uint8_t aura_f32_round_scale(const float *x, const uint8_t *nulls, int64_t n, uint32_t max_ulps) {
    if (!x || n <= 0) return 0;
    int s = 0;
    for (int64_t i = 0; i < n;) {
        if ((nulls && nulls[i]) || f32_ticks_near(x[i], P10D[s], max_ulps)) { i++; continue; }
        do { s++; } while (s <= 7 && !f32_ticks_near(x[i], P10D[s], max_ulps));
        if (s > 7) return 255;
        i = 0;
    }
    return (uint8_t)s;
}

int64_t aura_f64_count_inexact(const double *x, const uint8_t *nulls, int64_t n, uint8_t scale) {
    if (!x || scale > 18) return -1;
    double p10 = P10D[scale];
    int64_t miss = 0;
    for (int64_t i = 0; i < n; i++)
        if (!(nulls && nulls[i]) && !f64_ticks_exact(x[i], p10)) miss++;
    return miss;
}

int aura_template_format(const int64_t *v, int64_t n, const uint8_t *lit, int32_t width, const int32_t *pos,
                         int32_t ndig, uint8_t *out) {
    if (n < 0 || width < 1 || width > 64 || ndig < 0 || ndig > width || (n && (!v || !lit || !out)) || (ndig && !pos))
        return -1;
    for (int k = 0; k < ndig; k++)
        if (pos[k] < 0 || pos[k] >= width) return -1;
    for (int64_t i = 0; i < n; i++) {
        uint8_t *o = out + i * (int64_t)width;
        memcpy(o, lit, (size_t)width);
        int64_t x = v[i];
        int k = ndig - 1;
        if (x >= 0) {
            uint64_t u = (uint64_t)x;
            for (; k >= 1; k -= 2) {
                unsigned d = (unsigned)(u % 100);
                u /= 100;
                o[pos[k]] = (uint8_t)('0' + d % 10);
                o[pos[k - 1]] = (uint8_t)('0' + d / 10);
            }
            if (k == 0) o[pos[0]] = (uint8_t)('0' + u % 10);
        } else {
            for (; k >= 0; k--) {
                int64_t q = x / 10, r = x % 10;
                if (r < 0) { r += 10; q -= 1; }
                o[pos[k]] = (uint8_t)('0' + r);
                x = q;
            }
        }
    }
    return 0;
}

/* ---- Text materialization for bindings: integers as decimal text, dictionary ids as their strings ---- */

static inline int dec_len_i64(int64_t x) {
    uint64_t u = x < 0 ? 0ULL - (uint64_t)x : (uint64_t)x;
    int n = 1;
    while (u >= 10000) { u /= 10000; n += 4; }
    n += (u >= 10) + (u >= 100) + (u >= 1000);
    return n + (x < 0);
}

/* Both text builders work in chunks of TEXT_CHUNK rows on the decoder pool: the bytes of every chunk
   (validating dictionary ids), then where each chunk starts, then the offsets and bytes of every chunk */
static void run_pool_job(void *(*worker)(void *), void *arg, int64_t nitems, int32_t nthreads);
#define TEXT_CHUNK 65536
#define TEXT_TAB_W 16      /* dictionary entries up to this long are copied with one fixed-size store */
#define TEXT_TAB_MAX 65536 /* ... when the dictionary has at most this many entries */

typedef struct {
    const int64_t *v;           /* aura_int64_text values, or NULL for dictionary text */
    const int64_t *dict_offs;
    const uint8_t *dict_bytes;
    int64_t        ndict;
    const int32_t *ids;
    const uint8_t *nulls;
    int64_t        n;
    int32_t       *offs32;
    int64_t       *offs64;
    uint8_t       *out;
    const uint8_t *tab;         /* entries padded to TEXT_TAB_W bytes, or NULL */
    int64_t       *chunk;       /* bytes of every chunk, then (write pass) where it starts; nchunks + 1 */
    int64_t        nchunks;
    int            write;       /* 0: count bytes, 1: write */
    int64_t        next;
    int            err;
} TextJob;

static const char D2_DIGITS[201] =
    "00010203040506070809101112131415161718192021222324252627282930313233343536373839"
    "40414243444546474849505152535455565758596061626364656667686970717273747576777879"
    "8081828384858687888990919293949596979899";

static int64_t text_chunk_bytes(const TextJob *J, int64_t r0, int64_t r1, int *bad) {
    int64_t pos = 0;
    if (J->v) {
        for (int64_t i = r0; i < r1; i++) pos += (J->nulls && J->nulls[i]) ? 0 : dec_len_i64(J->v[i]);
        return pos;
    }
    uint64_t lim = (uint64_t)J->ndict;
    for (int64_t i = r0; i < r1; i++) {
        if (J->nulls && J->nulls[i]) continue;
        uint64_t k = (uint64_t)(int64_t)J->ids[i];
        if (k >= lim) { *bad = 1; return 0; }
        pos += J->dict_offs[k + 1] - J->dict_offs[k];
    }
    return pos;
}

static void text_chunk_write(const TextJob *J, int64_t r0, int64_t r1, int64_t pos, int64_t end) {
    int32_t *o32 = J->offs32;
    int64_t *o64 = J->offs64;
    uint8_t *out = J->out;
    if (J->v) {
        for (int64_t i = r0; i < r1; i++) {
            int64_t x = J->v[i];
            int null = J->nulls && J->nulls[i];
            if (o32) o32[i] = (int32_t)pos; else o64[i] = pos;
            if (null) continue;
            int len = dec_len_i64(x);
            uint8_t *o = out + pos + len;
            uint64_t u = x < 0 ? 0ULL - (uint64_t)x : (uint64_t)x;
            while (u >= 100) {
                unsigned r = (unsigned)(u % 100);
                u /= 100;
                o -= 2;
                memcpy(o, D2_DIGITS + 2 * r, 2);
            }
            if (u >= 10) { o -= 2; memcpy(o, D2_DIGITS + 2 * u, 2); }
            else *--o = (uint8_t)('0' + u);
            if (x < 0) *--o = '-';
            pos += len;
        }
        return;
    }
    const int64_t *doff = J->dict_offs;
    for (int64_t i = r0; i < r1; i++) {
        /* load the row's id before storing its offset: page-aligned buffers put ids[i] and offs32[i] at the
           same 4 KiB offset, and a load behind a store that seems to alias it waits for the store */
        int64_t k = J->ids[i];
        int null = J->nulls && J->nulls[i];
        if (o32) o32[i] = (int32_t)pos; else o64[i] = pos;
        if (null) continue;
        int64_t a = doff[k], len = doff[k + 1] - a;
        /* a fixed-size store may run past the row into the rows after it, which overwrite it; never
           past the chunk's bytes, which another thread writes */
        if (J->tab && end - pos >= TEXT_TAB_W) memcpy(out + pos, J->tab + TEXT_TAB_W * k, TEXT_TAB_W);
        else memcpy(out + pos, J->dict_bytes + a, (size_t)len);
        pos += len;
    }
}

static void *text_worker(void *arg) {
    TextJob *J = (TextJob *)arg;
    for (;;) {
        if (__atomic_load_n(&J->err, __ATOMIC_RELAXED)) break;
        int64_t c = __atomic_fetch_add(&J->next, 1, __ATOMIC_RELAXED);
        if (c >= J->nchunks) break;
        int64_t r0 = c * TEXT_CHUNK, r1 = r0 + TEXT_CHUNK < J->n ? r0 + TEXT_CHUNK : J->n;
        if (!J->write) {
            int bad = 0;
            J->chunk[c] = text_chunk_bytes(J, r0, r1, &bad);
            if (bad) __atomic_store_n(&J->err, 1, __ATOMIC_RELAXED);
        } else {
            text_chunk_write(J, r0, r1, J->chunk[c], J->chunk[c + 1]);
        }
    }
    return NULL;
}

static int64_t text_build(TextJob *J, int32_t nthreads) {
    if (J->n < 0 || (J->n && !J->v && !J->ids) || (J->offs32 && J->offs64)) return -1;
    if (J->out && !J->offs32 && !J->offs64) return -1;
    int64_t one = 0, total = 0;
    J->nchunks = (J->n + TEXT_CHUNK - 1) / TEXT_CHUNK;
    J->chunk = J->nchunks > 1 ? (int64_t *)malloc(sizeof(int64_t) * (size_t)(J->nchunks + 1)) : &one;
    if (!J->chunk) return -1;
    uint8_t *tab = NULL;
    J->next = 0;
    J->err = 0;
    J->write = 0;
    if (J->nchunks > 1) run_pool_job(text_worker, J, J->nchunks, nthreads);
    else if (J->nchunks == 1) text_worker(J);
    if (J->err) { total = -1; goto done; }
    for (int64_t c = 0; c < J->nchunks; c++) { int64_t b = J->chunk[c]; J->chunk[c] = total; total += b; }
    if (J->nchunks > 1) J->chunk[J->nchunks] = total;
    if (!J->out || J->n == 0) {
        if (J->out) { if (J->offs32) J->offs32[0] = 0; else J->offs64[0] = 0; }
        goto done;
    }
    if (!J->v && J->ndict > 0 && J->ndict <= TEXT_TAB_MAX && J->n >= 4 * J->ndict) {
        int64_t maxlen = 0;
        for (int64_t k = 0; k < J->ndict; k++) {
            int64_t len = J->dict_offs[k + 1] - J->dict_offs[k];
            if (len > maxlen) maxlen = len;
        }
        if (maxlen <= TEXT_TAB_W && (tab = (uint8_t *)calloc((size_t)J->ndict, TEXT_TAB_W)) != NULL)
            for (int64_t k = 0; k < J->ndict; k++)
                memcpy(tab + TEXT_TAB_W * k, J->dict_bytes + J->dict_offs[k],
                       (size_t)(J->dict_offs[k + 1] - J->dict_offs[k]));
    }
    J->tab = tab;
    J->next = 0;
    J->write = 1;
    if (J->nchunks > 1) {
        run_pool_job(text_worker, J, J->nchunks, nthreads);
    } else {
        int64_t ends[2] = {0, total};
        J->chunk = ends;
        text_worker(J);
        J->chunk = &one;
    }
    if (J->offs32) J->offs32[J->n] = (int32_t)total; else J->offs64[J->n] = total;
done:
    free(tab);
    if (J->chunk != &one) free(J->chunk);
    return total;
}

int64_t aura_int64_text_mt(const int64_t *v, const uint8_t *nulls, int64_t n, int32_t *offs32, int64_t *offs64,
                           uint8_t *out, int32_t nthreads) {
    if (n && !v) return -1;
    TextJob J = {.v = v, .nulls = nulls, .n = n, .offs32 = offs32, .offs64 = offs64, .out = out};
    return text_build(&J, nthreads);
}

int64_t aura_dict_text_mt(const int64_t *dict_offs, const uint8_t *dict_bytes, int64_t ndict, const int32_t *ids,
                          const uint8_t *nulls, int64_t n, int32_t *offs32, int64_t *offs64, uint8_t *out,
                          int32_t nthreads) {
    if (n < 0 || ndict < 0 || (n && !ids) || !dict_offs) return -1;
    TextJob J = {.dict_offs = dict_offs, .dict_bytes = dict_bytes, .ndict = ndict, .ids = ids, .nulls = nulls,
                 .n = n, .offs32 = offs32, .offs64 = offs64, .out = out};
    return text_build(&J, nthreads);
}

int64_t aura_int64_text(const int64_t *v, const uint8_t *nulls, int64_t n, int32_t *offs32, int64_t *offs64,
                        uint8_t *out) {
    return aura_int64_text_mt(v, nulls, n, offs32, offs64, out, 1);
}

int64_t aura_dict_text(const int64_t *dict_offs, const uint8_t *dict_bytes, int64_t ndict, const int32_t *ids,
                       const uint8_t *nulls, int64_t n, int32_t *offs32, int64_t *offs64, uint8_t *out) {
    return aura_dict_text_mt(dict_offs, dict_bytes, ndict, ids, nulls, n, offs32, offs64, out, 1);
}

void aura_schema_init(AuraSchema *s) {
    memset(s, 0, sizeof(*s));
    s->block_target = AURA_DEFAULT_BLOCK;
    s->ts_slot      = -1;
    s->profile      = AURA_PROFILE_DEFAULT;
}

int aura_schema_add_slot(AuraSchema *s, const char *name, uint8_t phys_kind, uint8_t axis,
                         uint8_t scale, uint8_t slot_flags, uint8_t pred_op,
                         uint8_t ref_a, uint8_t ref_b, uint8_t ctx_mode, uint8_t ctx_slot) {
    if (!s || !name || s->num_slots >= AURA_MAX_SLOTS) return AURA_ERR_SCHEMA;
    size_t nlen = strlen(name);
    if (nlen == 0 || nlen >= AURA_MAX_NAME) return AURA_ERR_SCHEMA;
    int idx = (int)s->num_slots++;
    AuraSlot *sl = &s->slots[idx];
    memset(sl, 0, sizeof(*sl));
    memcpy(sl->name, name, nlen + 1);
    sl->phys_kind  = phys_kind;
    sl->axis       = axis;
    sl->scale      = scale;
    sl->slot_flags = slot_flags;
    sl->pred_op    = pred_op;
    sl->ref_a      = ref_a;
    sl->ref_b      = ref_b;
    sl->ctx_mode   = ctx_mode;
    sl->ctx_slot   = ctx_slot;
    sl->cond_slot  = 0xFF;
    return idx;
}

/* The LADDER slot of a book whose blocks carry a ladder mode byte (4.2): LADDER, a STATE slot, groups and
   price keys; -1 when there is none. Ladder mode 2 (AURA_LADDER_LEAD, prefix flag AURA_F_LADDER_LEAD)
   exists only there. */
static int schema_book_ladder(const AuraSchema *s) {
    int lad = -1, st = 0;
    for (uint32_t i = 0; i < s->num_slots; i++) {
        if (s->slots[i].pred_op == AURA_OP_LADDER && lad < 0) lad = (int)i;
        st |= s->slots[i].pred_op == AURA_OP_STATE;
    }
    return (lad >= 0 && st && s->num_groups > 0 && s->key_mode == AURA_KEY_GROUP_PRICE) ? lad : -1;
}

static int validate_schema(const AuraSchema *s) {
    if (!s || s->num_slots == 0 || s->num_slots > AURA_MAX_SLOTS) return AURA_ERR_SCHEMA;
    if (s->num_groups > AURA_MAX_GROUPS) return AURA_ERR_SCHEMA;
    int has_child = 0;
    for (uint32_t i = 0; i < s->num_slots; i++) {
        const AuraSlot *sl = &s->slots[i];
        if (sl->phys_kind > AURA_KIND_STR) return AURA_ERR_SCHEMA;
        if (sl->axis > 1) return AURA_ERR_SCHEMA;
        if (sl->axis == 1) has_child = 1;
        if (sl->scale > 18 && sl->scale != 255) return AURA_ERR_SCHEMA;
        if (sl->pred_op > AURA_OP_FLOAT_EXPR && sl->pred_op != AURA_OP_AUTO) return AURA_ERR_SCHEMA;
        if (sl->ref_a != 0xFF && sl->ref_a >= i) return AURA_ERR_SCHEMA;
        if (sl->ref_b != 0xFF && sl->ref_b >= i) return AURA_ERR_SCHEMA;
        if (sl->ctx_slot != 0xFF && sl->ctx_slot >= i) return AURA_ERR_SCHEMA;
        if (sl->cond_slot != 0xFF && sl->cond_slot >= i) return AURA_ERR_SCHEMA;
        if ((sl->slot_flags & AURA_SF_NULLABLE) && (sl->pred_op == AURA_OP_LADDER || sl->pred_op == AURA_OP_STATE))
            return AURA_ERR_SCHEMA;
        if (sl->slot_flags & ~(AURA_SF_UNSIGNED | AURA_SF_NULLABLE | AURA_SF_OMIT_WHEN_ZERO | AURA_SF_SHIFT_M1 |
                               AURA_SF_SNAP_CLEAR | AURA_SF_EXCEPTIONS | AURA_SF_F32))
            return AURA_ERR_SCHEMA;
        if ((sl->slot_flags & AURA_SF_F32) && sl->phys_kind != AURA_KIND_INT64) return AURA_ERR_SCHEMA;
        if (sl->pred_op == AURA_OP_FLOAT_EXPR &&  /* a raw double, or float32 bits */
            !((sl->phys_kind == AURA_KIND_FLOAT64 && sl->scale == 255) ||
              (sl->phys_kind == AURA_KIND_INT64 && (sl->slot_flags & AURA_SF_F32))))
            return AURA_ERR_SCHEMA;
        /* Exceptions patch the values of a decimal float or an integer column; a book, omit or time column
           reads ticks */
        if ((sl->slot_flags & AURA_SF_EXCEPTIONS) &&
            (!(sl->phys_kind == AURA_KIND_INT64 || (sl->phys_kind == AURA_KIND_FLOAT64 && sl->scale <= 18)) ||
             (sl->slot_flags & AURA_SF_OMIT_WHEN_ZERO) ||
             sl->pred_op == AURA_OP_LADDER || sl->pred_op == AURA_OP_STATE || s->ts_slot == (int16_t)i))
            return AURA_ERR_SCHEMA;
        if (sl->ctx_mode > AURA_CTX_PRICE_PATH5 && sl->ctx_mode != AURA_CTX_AUTO) return AURA_ERR_SCHEMA;
    }
    if (has_child && s->num_groups == 0) return AURA_ERR_SCHEMA;
    if (s->key_mode > AURA_KEY_DIRECT || s->profile > AURA_PROFILE_SMALL) return AURA_ERR_SCHEMA;
    if (s->block_target == 0 || s->block_target > (1u << 24)) return AURA_ERR_SCHEMA;

    /* Everything a predictor, context or condition reads must exist, lie on the same axis and hold integers:
       the encoder and decoder index these columns row by row without further checks. */
    int snap = -1, first_child = -1;
    for (uint32_t i = 0; i < s->num_slots; i++) {
        if (s->slots[i].axis == 1 && first_child < 0) first_child = (int)i;
        if (s->slots[i].slot_flags & AURA_SF_SNAP_CLEAR) {
            if (snap >= 0) return AURA_ERR_SCHEMA;
            snap = (int)i;
        }
    }
    if (snap >= 0) {
        /* The snapshot flag is read while the child columns are coded, so it is a parent column before them */
        const AuraSlot *sn = &s->slots[snap];
        if (sn->axis != 0 || (sn->phys_kind != AURA_KIND_BOOL && sn->phys_kind != AURA_KIND_INT64)) return AURA_ERR_SCHEMA;
        if (first_child >= 0 && snap > first_child) return AURA_ERR_SCHEMA;
    }
    for (uint32_t i = 0; i < s->num_slots; i++) {
        const AuraSlot *sl = &s->slots[i];
        uint8_t op = sl->pred_op, cm = sl->ctx_mode;
#define AURA_REF_OK(r) ((r) != 0xFF && s->slots[(r)].axis == sl->axis && s->slots[(r)].phys_kind != AURA_KIND_BYTES16)
        int need_a = (op == AURA_OP_SIGNED_STEP || op == AURA_OP_DIFF || op == AURA_OP_DIFF_PREV ||
                      op == AURA_OP_CLAMP_HI || op == AURA_OP_CLAMP_LO || op == AURA_OP_PRODUCT || op == AURA_OP_STATE ||
                      op == AURA_OP_KEY_STEP || op == AURA_OP_KEY_STATE || op == AURA_OP_DELTA_DIFF ||
                      op == AURA_OP_FLOAT_EXPR);
        int need_b = (op == AURA_OP_CLAMP_HI || op == AURA_OP_CLAMP_LO || op == AURA_OP_PRODUCT);
        if (need_a && !AURA_REF_OK(sl->ref_a)) return AURA_ERR_SCHEMA;
        if (need_b && !AURA_REF_OK(sl->ref_b)) return AURA_ERR_SCHEMA;
        if (op == AURA_OP_FLOAT_EXPR && sl->ref_b != 0xFF && !AURA_REF_OK(sl->ref_b)) return AURA_ERR_SCHEMA;
        if ((op == AURA_OP_LADDER || op == AURA_OP_STATE) && (sl->axis != 1 || s->num_groups == 0)) return AURA_ERR_SCHEMA;
        if (sl->phys_kind == AURA_KIND_BYTES16 && op != AURA_OP_RAW && op != AURA_OP_AUTO) return AURA_ERR_SCHEMA;
        if (op == AURA_OP_FLIP && sl->phys_kind != AURA_KIND_BOOL) return AURA_ERR_SCHEMA; /* FLIP keeps one bit */
        if (cm != AURA_CTX_NONE && cm != AURA_CTX_AUTO && cm != AURA_CTX_DEPTH8 && sl->ctx_slot != 0xFF &&
            !AURA_REF_OK(sl->ctx_slot))
            return AURA_ERR_SCHEMA;
        if (cm == AURA_CTX_DT_FLIP4 && sl->ref_a != 0xFF && !AURA_REF_OK(sl->ref_a)) return AURA_ERR_SCHEMA;
        if (sl->slot_flags & AURA_SF_OMIT_WHEN_ZERO) {
            if (!AURA_REF_OK(sl->cond_slot)) return AURA_ERR_SCHEMA;
            if (op != AURA_OP_RAW && op != AURA_OP_DIFF && op != AURA_OP_AUTO) return AURA_ERR_SCHEMA;
            if (sl->phys_kind == AURA_KIND_BYTES16) return AURA_ERR_SCHEMA;
        }
#undef AURA_REF_OK
    }
    /* Book columns: one LADDER slot, at most MAX_STATE_COLS STATE slots, and nothing between the first and the
       last of them. The book is replayed once, at the last of these slots, so a column in between could not
       read the prices or quantities it would be predicted from. */
    {
        int first_book = -1, last_book = -1, n_ladder = 0, n_state = 0;
        for (uint32_t i = 0; i < s->num_slots; i++) {
            uint8_t op = s->slots[i].pred_op;
            if (op != AURA_OP_LADDER && op != AURA_OP_STATE) continue;
            if (op == AURA_OP_LADDER) n_ladder++; else n_state++;
            if (first_book < 0) first_book = (int)i;
            last_book = (int)i;
        }
        if (n_ladder > 1 || n_state > MAX_STATE_COLS) return AURA_ERR_SCHEMA;
        for (int i = first_book; i >= 0 && i <= last_book; i++) {
            uint8_t op = s->slots[i].pred_op;
            if (op != AURA_OP_LADDER && op != AURA_OP_STATE) return AURA_ERR_SCHEMA;
        }
    }
    if (s->ts_slot >= 0) {
        if ((uint32_t)s->ts_slot >= s->num_slots) return AURA_ERR_SCHEMA;
        const AuraSlot *ts = &s->slots[s->ts_slot];
        if (ts->axis != 0 || (ts->phys_kind != AURA_KIND_INT64 && ts->phys_kind != AURA_KIND_FLOAT64))
            return AURA_ERR_SCHEMA;
    }
    return AURA_OK;
}

static void compute_deps_masks(const AuraSchema *s, AuraMask deps[AURA_MAX_SLOTS]) {
    int ladder_slot = -1, primary_state_slot = -1, snap_slot = -1;
    for (uint32_t i = 0; i < s->num_slots; i++) {
        const AuraSlot *sl = &s->slots[i];
        if (sl->pred_op == AURA_OP_LADDER && ladder_slot < 0) ladder_slot = (int)i;
        if (sl->pred_op == AURA_OP_STATE && primary_state_slot < 0) primary_state_slot = (int)i;
        if (sl->slot_flags & AURA_SF_SNAP_CLEAR) snap_slot = (int)i;
    }

    for (uint32_t i = 0; i < s->num_slots; i++) {
        const AuraSlot *sl = &s->slots[i];
        AuraMask m = {{0}};
        mask_set(&m, i);
        if (sl->ref_a != 0xFF && sl->ref_a < i) mask_or(&m, &deps[sl->ref_a]);
        if (sl->ref_b != 0xFF && sl->ref_b < i) mask_or(&m, &deps[sl->ref_b]);
        if (sl->ctx_slot != 0xFF && sl->ctx_slot < i) mask_or(&m, &deps[sl->ctx_slot]);
        if ((sl->slot_flags & AURA_SF_OMIT_WHEN_ZERO) && sl->cond_slot != 0xFF && sl->cond_slot < i)
            mask_or(&m, &deps[sl->cond_slot]);
        if ((sl->pred_op == AURA_OP_LADDER || (sl->ctx_mode == AURA_CTX_DEPTH8 && sl->axis == 1)) &&
            snap_slot >= 0 && (uint32_t)snap_slot < i)
            mask_or(&m, &deps[snap_slot]);
        if (sl->pred_op == AURA_OP_STATE) {
            if (ladder_slot >= 0 && (uint32_t)ladder_slot < i) mask_or(&m, &deps[ladder_slot]);
            if (snap_slot >= 0 && (uint32_t)snap_slot < i) mask_or(&m, &deps[snap_slot]);
        }
        deps[i] = m;
    }
    /* The STATE columns share one keyed table (an entry is made, emptied and evicted for all of them at once),
       so none of them can be replayed without the others. With price keys the LADDER slot reads the best
       prices kept in that table and joins the set. */
    if (primary_state_slot >= 0) {
        AuraMask set = {{0}}, joint = {{0}};
        for (uint32_t i = 0; i < s->num_slots; i++) {
            if (s->slots[i].pred_op != AURA_OP_STATE) continue;
            mask_set(&set, i);
            mask_or(&joint, &deps[i]);
        }
        if (ladder_slot >= 0 && s->key_mode == AURA_KEY_GROUP_PRICE) {
            mask_set(&set, (uint32_t)ladder_slot);
            mask_or(&joint, &deps[ladder_slot]);
        }
        /* Propagate to every slot that depends on a member (including the members themselves) */
        for (uint32_t i = 0; i < s->num_slots; i++)
            if (mask_any_and(&deps[i], &set)) mask_or(&deps[i], &joint);
    }
}

/* Deterministic integer product prediction: round(a * b / 10^shift), or 0 on overflow */
static inline int64_t eval_product_pred(int64_t a, int64_t b, int shift) {
    int64_t p64;
    if (__builtin_expect(!__builtin_mul_overflow(a, b, &p64), 1)) {
        if (shift == 0) {
            if (p64 < (INT64_MIN / 2) || p64 > (INT64_MAX / 2)) return 0;
            return p64;
        }
        if (shift > 0 && shift <= 19) {
            uint64_t half = P10U[shift] >> 1;
            if (p64 >= 0) {
                uint64_t u = (uint64_t)p64;
                if (u <= UINT64_MAX - half) return (int64_t)u64_div_p10(u + half, shift);
            } else {
                uint64_t u = uabs64(p64);
                if (u <= UINT64_MAX - half) return (int64_t)(0ULL - u64_div_p10(u + half, shift));
            }
        }
    }
    __int128 prod = (__int128)a * (__int128)b;
    if (shift > 0) {
        if (shift > 19) return 0;
        __int128 div = (__int128)P10U[shift];
        __int128 half = div / 2;
        prod = (prod >= 0) ? ((prod + half) / div) : ((prod - half) / div);
    } else if (shift < 0) {
        int up = -shift;
        if (up > 19) return 0;
        if (__builtin_mul_overflow(prod, (__int128)P10U[up], &prod)) return 0;
    }
    if (prod < (__int128)(INT64_MIN / 2) || prod > (__int128)(INT64_MAX / 2)) return 0;
    return (int64_t)prod;
}

/* ---- Reference shift (docs/SPEC.md 5.1) ------------------------------------------------------------------
   Columns are related up to a power of ten more often than not: a notional is price * size at whatever tick
   sizes the venue uses, one timestamp is in ms and the next in us, a bid has 2 decimals and the ask 4. Every
   predictor that combines reference values therefore moves them into the slot's units by a per-block decimal
   shift k first: the reference is multiplied by 10^k (k > 0, wrapping) or divided by 10^-k with rounding half
   away from zero (k < 0); a PRODUCT shifts its single rounding instead. k = 0 is the plain predictor. */
#define AURA_MAX_REF_SHIFT 18

static inline int op_has_ref_shift(uint8_t op) {
    return op == AURA_OP_DIFF || op == AURA_OP_DIFF_PREV || op == AURA_OP_CLAMP_HI || op == AURA_OP_CLAMP_LO ||
           op == AURA_OP_PRODUCT || op == AURA_OP_DELTA_DIFF;
}

static inline int64_t scale10(int64_t v, int k) {
    if (k == 0) return v;
    if (k > 0) return (int64_t)((uint64_t)v * P10U[k]);
    uint64_t h = P10U[-k] >> 1;
    return v >= 0 ? (int64_t)u64_div_p10((uint64_t)v + h, -k) : (int64_t)(0ULL - u64_div_p10(uabs64(v) + h, -k));
}

/* The prediction of row t of a reference predictor (CLAMP_LO stores prediction - x, the others x - prediction) */
static inline int64_t ref_pred(uint8_t op, int k, int shift0, const int64_t *va, const int64_t *vb, int64_t t) {
    switch (op) {
    case AURA_OP_DIFF:      return scale10(va[t], k);
    case AURA_OP_DIFF_PREV: return scale10(va[t - 1], k);
    case AURA_OP_CLAMP_HI:  return scale10(va[t] > vb[t] ? va[t] : vb[t], k);
    case AURA_OP_CLAMP_LO:  return scale10(va[t] < vb[t] ? va[t] : vb[t], k);
    default:                return eval_product_pred(va[t], vb[t], shift0 - k);
    }
}

static inline int dec_digits(uint64_t u) {
    int d = 1;
    while (d < 20 && u >= P10U[d]) d++;
    return d;
}

/* What a reference predictor predicts on row t, and the prediction with shift k: the value itself, or for
   DELTA_DIFF the step of the value from the step of the reference */
static inline int64_t shift_target(uint8_t op, const int64_t *x, int64_t t) {
    return op == AURA_OP_DELTA_DIFF ? wdiff(x[t], x[t - 1]) : x[t];
}
static inline int64_t shift_pred(uint8_t op, int k, int shift0, const int64_t *va, const int64_t *vb, int64_t t) {
    if (op == AURA_OP_DELTA_DIFF) return wdiff(scale10(va[t], k), scale10(va[t - 1], k));
    return ref_pred(op, k, shift0, va, vb, t);
}

/* Writer: the shift for this block, by the summed bit length of the residuals on up to 1024 rows. The
   candidates are 0 and the typical digit-count gap between value and prediction, +-1. */
static int choose_ref_shift(uint8_t op, int shift0, const int64_t *x, const int64_t *va, const int64_t *vb, int64_t n) {
    int64_t t0 = (op == AURA_OP_DIFF_PREV || op == AURA_OP_DELTA_DIFF) ? 1 : 0;
    if (n - t0 <= 0) return 0;
    int64_t step = (n - t0) / 1024 + 1;
    int hist[41] = {0}, cnt = 0;
    for (int64_t t = t0; t < n; t += step) {
        int64_t y = shift_target(op, x, t), p = shift_pred(op, 0, shift0, va, vb, t);
        if (y == 0 || p == 0) continue;
        int d = dec_digits(uabs64(y)) - dec_digits(uabs64(p));
        hist[d + 20]++;
        cnt++;
    }
    int cand[4] = {0, 0, 0, 0}, nc = 1;
    if (cnt > 0) {
        int mode = 0;
        for (int d = 1; d < 41; d++) if (hist[d] > hist[mode]) mode = d;
        for (int dk = -1; dk <= 1; dk++) {
            int k = mode - 20 + dk;
            if (k != 0 && k >= -AURA_MAX_REF_SHIFT && k <= AURA_MAX_REF_SHIFT) cand[nc++] = k;
        }
    }
    /* A unit change preserves a relation tightly (price * qty -> notional, ms -> us): a shift counts only if
       the shifted reference lands within 1/16 of the value on 3 rows in 4, as for the PRODUCT screen. Scaled
       far enough, any column matches another's magnitude, which on its own is only an offset. */
    int best = 0;
    uint64_t best_cost = UINT64_MAX;
    for (int c = 0; c < nc; c++) {
        uint64_t cost = 0;
        int64_t rows = 0, near = 0;
        for (int64_t t = t0; t < n; t += step) {
            int64_t y = shift_target(op, x, t);
            uint64_t d = uabs64(wdiff(y, shift_pred(op, cand[c], shift0, va, vb, t)));
            cost += (uint64_t)bitlen64(d) + 1;
            near += d <= uabs64(y) / 16;
            rows++;
        }
        if (c > 0 && near * 4 < rows * 3) continue;
        if (cost < best_cost) { best_cost = cost; best = cand[c]; }
    }
    return best;
}

/* Quick 8-row check that a sticky reference shift k from Block 0 still matches this block's units */
static int check_ref_shift(uint8_t op, int shift0, int k, const int64_t *x, const int64_t *va,
                           const int64_t *vb, int64_t n) {
    int64_t t0 = (op == AURA_OP_DIFF_PREV || op == AURA_OP_DELTA_DIFF) ? 1 : 0;
    if (n - t0 <= 0) return 1;
    int64_t step = (n - t0) / 8 + 1;
    int near = 0, nz = 0;
    for (int64_t t = t0; t < n; t += step) {
        int64_t y = shift_target(op, x, t), p = shift_pred(op, k, shift0, va, vb, t);
        if (y == 0 && p == 0) continue;
        nz++;
        if (uabs64(wdiff(y, p)) <= uabs64(y) / 16) near++;
    }
    if (nz == 0) return 1;
    if (near * 4 >= nz * 3) return 1;
    if (k == 0) {
        int64_t p0 = shift_pred(op, 0, shift0, va, vb, t0), y0 = shift_target(op, x, t0);
        if (y0 != 0 && p0 != 0 && dec_digits(uabs64(y0)) == dec_digits(uabs64(p0))) return 1;
    }
    return 0;
}

/* ---- Per-key state (KEY_STEP, KEY_STATE; docs/SPEC.md 5.1) ----------------------------------------------
   Interleaved series (many symbols in one table) are predicted from the same key's last row, not from the
   previous row of the table. The table lives for one block, so blocks still decode on their own. */
typedef struct { int64_t key, curr, prev; uint8_t used; } KeyEnt;
typedef struct { KeyEnt *t; uint64_t cap, n; } KeyHT;

static void kht_free(KeyHT *h) { free(h->t); h->t = NULL; h->cap = h->n = 0; }

static int kht_grow(KeyHT *h) {
    uint64_t ncap = h->cap ? h->cap * 2 : 256;
    KeyEnt *nt = (KeyEnt *)calloc((size_t)ncap, sizeof(KeyEnt));
    if (!nt) return -1;
    for (uint64_t j = 0; j < h->cap; j++) {
        if (!h->t[j].used) continue;
        uint64_t q = hmix64((uint64_t)h->t[j].key) & (ncap - 1);
        while (nt[q].used) q = (q + 1) & (ncap - 1);
        nt[q] = h->t[j];
    }
    free(h->t);
    h->t = nt;
    h->cap = ncap;
    return 0;
}

/* The entry of key (*fresh = 1 when it was just made, with curr and prev 0), or NULL without memory */
static KeyEnt *kht_get(KeyHT *h, int64_t key, int *fresh) {
    if ((h->n + 1) * 2 > h->cap && kht_grow(h) < 0) return NULL;
    uint64_t q = hmix64((uint64_t)key) & (h->cap - 1);
    while (h->t[q].used && h->t[q].key != key) q = (q + 1) & (h->cap - 1);
    *fresh = !h->t[q].used;
    if (*fresh) { h->t[q].used = 1; h->t[q].key = key; h->t[q].curr = h->t[q].prev = 0; h->n++; }
    return &h->t[q];
}

/* Keys of a block that fit a short range (dictionary ids of a string column, small integer codes) index a
   flat array from the smallest one instead of the hash table: one load a row, no probing. The array is no
   larger than a hash table of the block would be, so the choice changes speed only, never the result. */
#define KEY_DIRECT_SPAN 65536
static KeyEnt *key_direct(const int64_t *key, int64_t n, int64_t *base) {
    if (n <= 0) return NULL;
    int64_t lo = key[0], hi = key[0];
    for (int64_t t = 1; t < n; t++) {
        lo = key[t] < lo ? key[t] : lo;
        hi = key[t] > hi ? key[t] : hi;
    }
    uint64_t span = (uint64_t)hi - (uint64_t)lo + 1;
    if (span == 0 || span > KEY_DIRECT_SPAN || span > 2 * (uint64_t)n + 256) return NULL;
    *base = lo;
    return (KeyEnt *)calloc((size_t)span, sizeof(KeyEnt));
}

static inline void key_res_row(uint8_t op, KeyEnt *e, int fresh, const int64_t *x, int64_t t, int64_t *r,
                               uint8_t *spc) {
    if (fresh) e->curr = t ? x[t - 1] : 0;
    int64_t v = x[t];
    if (op == AURA_OP_KEY_STEP) {
        r[t] = wdiff(v, e->curr);
        e->curr = v;
        return;
    }
    if (v == 0) { spc[t] = 1; r[t] = 0; e->prev = e->curr; e->curr = 0; }           /* wipe */
    else if (v == e->curr) { spc[t] = 3; r[t] = 0; }                                /* same */
    else if (e->prev != 0 && v == e->prev) { spc[t] = 2; r[t] = 0; e->prev = e->curr; e->curr = v; } /* undo */
    else { spc[t] = 0; r[t] = wdiff(v, e->curr); e->prev = e->curr; e->curr = v; }  /* delta */
}

static inline void key_rebuild_row(uint8_t op, KeyEnt *e, int fresh, int64_t *x, int64_t t, const int64_t *r,
                                   const uint8_t *spc) {
    if (fresh) e->curr = t ? x[t - 1] : 0;
    if (op == AURA_OP_KEY_STEP) {
        x[t] = wadd(e->curr, r[t]);
        e->curr = x[t];
        return;
    }
    /* 1: wipe, 3: same, 2: undo, else delta; selects rather than a switch, since the codes are mixed row by
       row (the same transitions as key_res_row) */
    uint8_t c = spc[t];
    int64_t cur = e->curr, prv = e->prev;
    int64_t v = wadd(cur, r[t]);
    v = c == 1 ? 0 : v;
    v = c == 2 ? prv : v;
    v = c == 3 ? cur : v;
    x[t] = v;
    e->prev = c == 3 ? prv : cur;
    e->curr = v;
}

/* Writer side of KEY_STEP / KEY_STATE over rows [0, n): residuals in r, special codes in spc (KEY_STATE).
   A key met for the first time in the block starts from the previous row's value (0 on row 0). */
static int key_residuals(uint8_t op, const int64_t *x, const int64_t *key, int64_t n, int64_t *r, uint8_t *spc) {
    int64_t base = 0;
    KeyEnt *dir = key_direct(key, n, &base);
    if (dir) {
        for (int64_t t = 0; t < n; t++) {
            KeyEnt *e = &dir[(uint64_t)key[t] - (uint64_t)base];
            int fresh = !e->used;
            e->used = 1;
            key_res_row(op, e, fresh, x, t, r, spc);
        }
        free(dir);
        return 0;
    }
    KeyHT h = {0};
    for (int64_t t = 0; t < n; t++) {
        int fresh;
        KeyEnt *e = kht_get(&h, key[t], &fresh);
        if (!e) { kht_free(&h); return -1; }
        key_res_row(op, e, fresh, x, t, r, spc);
    }
    kht_free(&h);
    return 0;
}

/* Reader side: rebuild x[0, n) from residuals r and special codes spc */
static int key_rebuild(uint8_t op, int64_t *x, const int64_t *key, int64_t n, const int64_t *r, const uint8_t *spc) {
    int64_t base = 0;
    KeyEnt *dir = key_direct(key, n, &base);
    if (dir) {
        for (int64_t t = 0; t < n; t++) {
            KeyEnt *e = &dir[(uint64_t)key[t] - (uint64_t)base];
            int fresh = !e->used;
            e->used = 1;
            key_rebuild_row(op, e, fresh, x, t, r, spc);
        }
        free(dir);
        return 0;
    }
    KeyHT h = {0};
    for (int64_t t = 0; t < n; t++) {
        int fresh;
        KeyEnt *e = kht_get(&h, key[t], &fresh);
        if (!e) { kht_free(&h); return -2; }
        key_rebuild_row(op, e, fresh, x, t, r, spc);
    }
    kht_free(&h);
    return 0;
}

/* ---- Float expressions (FLOAT_EXPR; docs/SPEC.md 5.1) ----------------------------------------------------
   Derived metrics are often an elementary function of other columns to the last bit or two: a ratio of two
   volumes, a share, a percentage change. The predictor evaluates one of 12 expressions in double (narrowed
   to float for a float32 column) and stores the distance to the actual value in ULPs: ord() maps IEEE bit
   patterns to integers in numeric order, so ord(x) - ord(pred) is exact for every pattern (signs, zeros,
   infinities, NaN payloads). A NaN prediction counts as 0.0 so every platform predicts the same bits. */
#define FEXPR_KERNELS 12
static inline uint64_t ord64(uint64_t u) { return (u >> 63) ? ~u : (u ^ (1ULL << 63)); }
static inline uint64_t unord64(uint64_t o) { return (o >> 63) ? (o ^ (1ULL << 63)) : ~o; }
static inline uint32_t ord32(uint32_t u) { return (u >> 31) ? ~u : (u ^ 0x80000000u); }
static inline uint32_t unord32(uint32_t o) { return (o >> 31) ? (o ^ 0x80000000u) : ~o; }

static inline int fexpr_target_ok(const AuraSlot *sl) {
    return (sl->phys_kind == AURA_KIND_FLOAT64 && sl->scale == 255) ||
           (sl->phys_kind == AURA_KIND_INT64 && (sl->slot_flags & AURA_SF_F32));
}

/* A column's stored value as a number: raw double bits, float32 bits, or ticks / 10^scale */
static inline double fexpr_value(const AuraSlot *sl, int64_t v) {
    if (sl->phys_kind == AURA_KIND_FLOAT64 && sl->scale == 255) { double d; memcpy(&d, &v, 8); return d; }
    if (sl->phys_kind == AURA_KIND_INT64 && (sl->slot_flags & AURA_SF_F32)) {
        uint32_t u = (uint32_t)v; float f; memcpy(&f, &u, 4); return (double)f;
    }
    double d = (double)v;
    return (sl->scale >= 1 && sl->scale <= 18) ? d / P10D[sl->scale] : d;
}

/* Expression e of a (this row), ap (a on the previous row) and b. No multiply-add pattern, so no compiler
   can fuse one into an FMA and change the bits. */
static inline double fexpr_eval(int e, double a, double ap, double b) {
    switch (e) {
    case 0:  return a;
    case 1:  return (a - ap) / ap;
    case 2:  return ((a - ap) / ap) * 100.0;
    case 3:  return ((a - ap) / ap) * 10000.0;
    case 4:  return a + b;
    case 5:  return a - b;
    case 6:  return 0.5 * (a + b);
    case 7:  return a * b;
    case 8:  return a / b;
    case 9:  return b / a;
    case 10: return a / (a + b);
    default: return (a - b) / (a + b);
    }
}

static inline int64_t fexpr_pred_ord(const AuraSlot *tsl, double p) {
    if (p != p) p = 0.0;
    if (tsl->phys_kind == AURA_KIND_INT64) {
        float f = (float)p;
        uint32_t u;
        memcpy(&u, &f, 4);
        return (int64_t)ord32(u);
    }
    uint64_t u;
    memcpy(&u, &p, 8);
    return (int64_t)ord64(u);
}
static inline int64_t fexpr_ord(const AuraSlot *tsl, int64_t x) {
    return tsl->phys_kind == AURA_KIND_INT64 ? (int64_t)ord32((uint32_t)x) : (int64_t)ord64((uint64_t)x);
}
static inline int64_t fexpr_unord(const AuraSlot *tsl, int64_t o) {
    return tsl->phys_kind == AURA_KIND_INT64 ? (int64_t)unord32((uint32_t)o) : (int64_t)unord64((uint64_t)o);
}

/* The ordinal prediction of row t for slot sl with expression e over references va (slot sa), vb (slot sb) */
static inline int64_t fexpr_row(const AuraSlot *sl, int e, const AuraSlot *sa, const int64_t *va,
                                const AuraSlot *sb, const int64_t *vb, int64_t t) {
    double a = fexpr_value(sa, va[t]);
    double ap = t ? fexpr_value(sa, va[t - 1]) : NAN;
    double b = vb ? fexpr_value(sb, vb[t]) : 0.0;
    return fexpr_pred_ord(sl, fexpr_eval(e, a, ap, b));
}

static int ctx_count_for_mode(uint8_t ctx_mode) {
    switch (ctx_mode) {
        case AURA_CTX_ZERO2:       return 2;
        case AURA_CTX_DT6:         return 6;
        case AURA_CTX_DT_FLIP4:    return 4;
        case AURA_CTX_SIGN3:       return 3;
        case AURA_CTX_DEPTH8:      return 8;
        case AURA_CTX_PRICE_PATH5: return 5;
        default:                   return 1;
    }
}

/* Convert input column slice to int64 ticks for sample/block processing.
   Returns 0, or -1 when a non-null double cannot be expressed as fixed-point ticks at the slot's scale
   (NaN, infinity, or beyond +-2^53 ticks). Rounding to the declared scale is the caller's choice; storing
   0 in place of NaN is not, so such input is refused. */
static int extract_col_i64(const AuraSlot *sl, const AuraColIn *in, int64_t offset, int64_t n, int64_t *out) {
    if (!in || !in->data || n <= 0) { memset(out, 0, sizeof(int64_t) * (size_t)(n > 0 ? n : 0)); return 0; }
    if (sl->phys_kind == AURA_KIND_BOOL) {
        const uint8_t *b = (const uint8_t *)in->data + offset;
        for (int64_t i = 0; i < n; i++) out[i] = b[i] ? 1 : 0;
        return 0;
    }
    if (sl->phys_kind == AURA_KIND_STR) {
        const int32_t *s = (const int32_t *)in->data + offset;
        for (int64_t i = 0; i < n; i++) out[i] = s[i];
        return 0;
    }
    if (in->input_is_f64) {
        const double *d = (const double *)in->data + offset;
        if (sl->scale == 255) {
            memcpy(out, d, sizeof(int64_t) * (size_t)n);
        } else {
            const uint8_t *nl = (in->nulls && (sl->slot_flags & AURA_SF_NULLABLE)) ? in->nulls + offset : NULL;
            double mul = P10D[sl->scale];
            int bad = 0, exc = (sl->slot_flags & AURA_SF_EXCEPTIONS) != 0;
            int64_t prev = 0;
            for (int64_t i = 0; i < n; i++) {
                if (f64_to_ticks(d[i], mul, &out[i])) prev = out[i];
                else if (exc) out[i] = prev; /* NaN, inf, out of range: an exception on the previous tick */
                else if (!(nl && nl[i])) bad = 1;
            }
            if (bad) return -1;
        }
    } else {
        const int64_t *src = (const int64_t *)in->data + offset;
        memcpy(out, src, sizeof(int64_t) * (size_t)n);
        if ((sl->slot_flags & AURA_SF_EXCEPTIONS) && sl->phys_kind == AURA_KIND_INT64 && in->hi) {
            /* a 128-bit value beyond int64 is an exception; its tick repeats the previous one */
            const int64_t *hi = in->hi + offset;
            int64_t prev = 0;
            for (int64_t i = 0; i < n; i++) {
                if (hi[i] != (src[i] >> 63)) out[i] = prev;
                else prev = src[i];
            }
        }
    }
    return 0;
}

/* Score order-0 bit cost (entropy + escape bits) of residual array r[0..n) in <20 us! */
/* Order-0 estimate of an L_CDE lane in bits: values seen more than twice are symbols of their own, rarer
   ones are coded like the lane coder's escapes, as their class (6.3: bit length, sign, two bits below the
   top one) plus the raw bits below it */
static double score_residuals(HistHT *ht, const int64_t *r, int64_t n) {
    if (n <= 0) return 0.0;
    hht_clear(ht);
    int64_t raw_bits = 0;
    for (int64_t i = 0; i < n; i++) {
        uint64_t u = zz(r[i]);
        HistEnt *e = hht_insert(ht, u);
        e->cnt++;
    }
    static _Thread_local uint32_t cls_cnt[1024];
    uint16_t used[1024];
    int nused = 0;
    double hsum = 0.0;
    for (int64_t k = 0; k < ht->nslots; k++) {
        HistEnt *e = &ht->t[ht->slots[k]];
        if (e->cnt > 2) {
            double c = (double)e->cnt;
            hsum += c * log2(c);
            continue;
        }
        uint64_t rb;
        int nb;
        uint16_t cls = cde_class(unzz(e->key), 0, 0, &rb, &nb) & 1023;
        if (!cls_cnt[cls]) used[nused++] = cls;
        cls_cnt[cls] += e->cnt;
        raw_bits += (int64_t)nb * e->cnt;
    }
    for (int k = 0; k < nused; k++) {
        double c = (double)cls_cnt[used[k]];
        hsum += c * log2(c);
        cls_cnt[used[k]] = 0;
    }
    int64_t nsym = ht->nslots < 64 ? ht->nslots : 64;
    return (double)n * log2((double)n) - hsum + (double)raw_bits + 12.0 * (double)nsym;
}

/* ---- Decimal scale with exceptions (aura_f64_plan_scale) ---------------------------------------------
   A column whose values almost all sit on a decimal grid used to fall back to raw bits (or a needlessly
   fine scale) because of a handful of values that do not: an average of two prices that lands one ULP off
   x.x5, a few sub-penny prints, a -0.0. With AURA_SF_EXCEPTIONS those values are stored as exceptions and
   the rest as ticks; this picks the scale by estimated size instead of "the smallest scale that fits all". */
#define PLAN_SCALE_SAMPLE 65536

/* Estimated bits of an integer lane: the cheaper of the values and their steps, after dividing out the
   common factor that L_CDE divides out (6.3). */
static double plan_lane_bits(HistHT *ht, const int64_t *x, int64_t n, int64_t *tmp) {
    double best = 0.0;
    for (int pass = 0; pass < 2; pass++) {
        int64_t m = pass ? n - 1 : n;
        if (m <= 0) continue;
        uint64_t g = 0;
        for (int64_t k = 0; k < m; k++) {
            tmp[k] = pass ? wdiff(x[k + 1], x[k]) : x[k];
            if (g != 1) g = gcd64(g, uabs64(tmp[k]));
        }
        if (g > 1 && g <= (uint64_t)INT64_MAX)
            for (int64_t k = 0; k < m; k++) tmp[k] /= (int64_t)g;
        double c = score_residuals(ht, tmp, m);
        if (pass == 0 || c < best) best = c;
    }
    return best;
}

uint8_t aura_f64_plan_scale(const double *x, const uint8_t *nulls, int64_t n, int64_t *out_exceptions) {
    if (out_exceptions) *out_exceptions = 0;
    if (!x || n <= 0) return 0;
    uint8_t exact = aura_f64_decimal_scale(x, nulls, n);
    if (exact == 0) return 0;
    int64_t cap = n < PLAN_SCALE_SAMPLE ? n : PLAN_SCALE_SAMPLE, m = 0, valid = 0;
    double  *v   = (double *)malloc(sizeof(double) * (size_t)cap);
    int64_t *t   = (int64_t *)malloc(sizeof(int64_t) * (size_t)cap);
    int64_t *tmp = (int64_t *)malloc(sizeof(int64_t) * (size_t)cap);
    HistHT ht = {0};
    uint8_t best_s = exact;
    double best = 0.0;
    int have = 0;
    int smax = (exact == 255) ? 18 : (int)exact - 1; /* a scale finer than the exact one never helps */
    if (!v || !t || !tmp || hht_reserve(&ht, cap) < 0) goto done;
    for (int64_t k = 0; k < n && m < cap; k++)
        if (!(nulls && nulls[k])) v[m++] = x[k];
    if (m < 2) goto done;

    for (int s = 0; s <= smax; s++) {
        double p10 = P10D[s], exbits = 0.0;
        int64_t ex = 0, prev = 0, k;
        for (k = 0; k < m; k++) {
            int64_t tk;
            if (f64_to_ticks(v[k], p10, &tk)) prev = tk; else tk = prev;
            t[k] = tk;
            double back = (double)tk / p10;
            if (memcmp(&back, &v[k], sizeof(double)) != 0) {
                if (++ex * 16 > m) break; /* exceptions are for the rare value off the grid */
                uint64_t a, b;
                memcpy(&a, &v[k], 8);
                memcpy(&b, &back, 8);
                exbits += (double)bitlen64(zz((int64_t)(a - b)));
            }
        }
        if (k < m) continue;
        double c = plan_lane_bits(&ht, t, m, tmp) + exbits +
                   (double)ex * (2.0 + (ex ? log2((double)m / (double)ex) : 0.0));
        if (!have || c < best) { best = c; best_s = (uint8_t)s; have = 1; }
    }
    if (have) {
        /* the option without exceptions: the exact scale, or raw bits */
        if (exact == 255) memcpy(t, v, sizeof(int64_t) * (size_t)m);
        else for (int64_t k = 0; k < m; k++) (void)f64_to_ticks(v[k], P10D[exact], &t[k]);
        if (best > plan_lane_bits(&ht, t, m, tmp) * 0.98) best_s = exact; /* must save at least 2% */
    }
    if (best_s != exact) {
        int64_t miss = 0;
        for (int64_t k = 0; k < n; k++) {
            if (nulls && nulls[k]) continue;
            valid++;
            if (!f64_ticks_exact(x[k], P10D[best_s])) miss++;
        }
        if (miss * 16 > valid) best_s = exact; /* the rows after the sample do not fit the grid */
        else if (out_exceptions) *out_exceptions = miss;
    }
done:
    free(v); free(t); free(tmp);
    hht_free(&ht);
    return best_s;
}

/* Column-name hints for the planner. The name is split into lower-case words at '_', other punctuation,
   digits and camelCase boundaries ("bidPx_1" -> "bid", "px"), and whole words are matched, so "points" is
   not a time column and "width" is not an id. A hint only orders the planner's candidates; it never
   changes what can be stored. */
static int name_words(const char *name, char words[8][AURA_MAX_NAME]) {
    int nw = 0; size_t len = 0;
    for (size_t i = 0; name[i] && nw < 8; i++) {
        unsigned char c = (unsigned char)name[i];
        int up = c >= 'A' && c <= 'Z', lo = c >= 'a' && c <= 'z';
        if (!up && !lo) { if (len) { words[nw++][len] = 0; len = 0; } continue; }
        unsigned char prev = i ? (unsigned char)name[i - 1] : 0, next = (unsigned char)name[i + 1];
        int brk = up && ((prev >= 'a' && prev <= 'z') || (prev >= 'A' && prev <= 'Z' && next >= 'a' && next <= 'z'));
        if (brk && len) { words[nw++][len] = 0; len = 0; if (nw == 8) break; }
        words[nw][len++] = (char)(up ? c + 32 : c);
    }
    if (len && nw < 8) words[nw++][len] = 0;
    return nw;
}

static int word_in(const char *w, const char *const *list) {
    for (; *list; list++) if (!strcmp(w, *list)) return 1;
    return 0;
}

static int word_ends(const char *w, const char *suffix) {
    size_t a = strlen(w), b = strlen(suffix);
    return a > b && !strcmp(w + a - b, suffix);
}

static uint8_t infer_domain(const AuraSlot *sl) {
    static const char *const W_TIME[]  = {"ts", "time", "timestamp", "datetime", "date", NULL};
    static const char *const W_PRICE[] = {"px", "price", "open", "high", "low", "close", "bid", "ask", "vwap", "mid", NULL};
    static const char *const W_QTY[]   = {"sz", "qty", "vol", "volume", "size", "amount", "quantity", "notional",
                                          "turnover", NULL};
    static const char *const W_SEQ[]   = {"seq", "sequence", "id", "idx", "index", "nonce", NULL};
    static const char *const W_COUNT[] = {"cnt", "count", "trades", "orders", "num", NULL};
    if (sl->unit_domain) return sl->unit_domain;
    if (sl->phys_kind == AURA_KIND_BOOL || sl->phys_kind == AURA_KIND_BYTES16 || sl->phys_kind == AURA_KIND_STR)
        return 0;
    char words[8][AURA_MAX_NAME];
    int nw = name_words(sl->name, words);
    int t = 0, p = 0, q = 0, sq = 0, c = 0;
    for (int i = 0; i < nw; i++) {
        const char *w = words[i];
        t  |= word_in(w, W_TIME) || word_ends(w, "time") || word_ends(w, "timestamp");
        p  |= word_in(w, W_PRICE) || word_ends(w, "price") || word_ends(w, "px");
        q  |= word_in(w, W_QTY) || word_ends(w, "qty") || word_ends(w, "size") || word_ends(w, "volume");
        sq |= word_in(w, W_SEQ);
        c  |= word_in(w, W_COUNT);
    }
    if (t) return 1;
    if (q) return 3;   /* "bid_size" is a quantity, not a price */
    if (p) return 2;
    if (sq) return 4;
    if (c) return 5;
    return 0;
}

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
static void build_slot_ctx(const AuraSchema *s, uint32_t slot_idx, int64_t n_parent, int64_t n_child,
                           int64_t *const *col_i64, int64_t *const *group_counts,
                           int snap_slot, uint8_t *out_ctx, int *out_nctx);

#define PLAN_TOPK     6 /* candidates priced with the real coder, besides the own-history ones */
#define PLAN_REFS     6 /* references whose pairs are tried as CLAMP_HI / CLAMP_LO */
#define PLAN_SCREEN  64 /* rows a PRODUCT pair is screened on */
#define PLAN_CTX_TOPK 6 /* context candidates priced with the real coder */

typedef struct { double proxy; int64_t bytes; uint8_t op, a, b, e; } PlanCand;
#define PLAN_FEXPR_MAX 64 /* FLOAT_EXPR candidates kept per column after the screen */

static inline AuraMask cand_deps_mask(uint32_t i, uint8_t a, uint8_t b, uint8_t cs,
                                      const AuraMask slot_deps[AURA_MAX_SLOTS]) {
    AuraMask m = {{0}};
    mask_set(&m, i);
    if (a != 0xFF && a < i) mask_or(&m, &slot_deps[a]);
    if (b != 0xFF && b < i) mask_or(&m, &slot_deps[b]);
    if (cs != 0xFF && cs < i) mask_or(&m, &slot_deps[cs]);
    return m;
}

static inline int64_t plan_res_len(uint8_t op, int64_t n) {
    if (op == AURA_OP_GRID) return n > 2 ? n - 2 : 0;
    if (op == AURA_OP_STEP || op == AURA_OP_FLIP || op == AURA_OP_SIGNED_STEP ||
        op == AURA_OP_DIFF_PREV || op == AURA_OP_DELTA_DIFF)
        return n > 1 ? n - 1 : 0;
    return n;
}

/* MDL decode-work cost (in bits over `m` rows) of upstream causal dependencies, per-row key hash tables,
   and multi-context rANS state tables. Naturally bounds DAG depth into shallow trees without hard cutoffs! */
static inline double plan_work_bits(const AuraSchema *s, uint8_t op, uint8_t a, int nd, int nctx,
                                    int is_bool, int64_t m) {
    double dep_w = (s->profile == AURA_PROFILE_SMALL) ? 0.125 : 0.5;
    int upstream = nd > 1 ? (nd - 1) : 0;
    double bits = dep_w * (double)upstream * (double)m;
    if (s->profile != AURA_PROFILE_SMALL) {
        if (op == AURA_OP_KEY_STEP || op == AURA_OP_KEY_STATE) {
            int dense_key = (a < s->num_slots && s->slots[a].phys_kind == AURA_KIND_STR);
            bits += (dense_key ? 0.25 : 1.0) * (double)m;
        }
        if (nctx > 1) {
            bits += ((nctx <= 4 || is_bool) ? 0.25 : 0.5) * (double)m;
        }
    }
    return bits;
}

static int plan_rank(uint8_t op) {
    switch (op) {
    case AURA_OP_RAW: return 0;
    case AURA_OP_STEP: case AURA_OP_FLIP: return 1;
    case AURA_OP_GRID: return 2;
    case AURA_OP_DIFF: case AURA_OP_KEY_STEP: return 3;
    case AURA_OP_DIFF_PREV: case AURA_OP_DELTA_DIFF: case AURA_OP_KEY_STATE: return 4;
    case AURA_OP_SIGNED_STEP: return 5;
    case AURA_OP_CLAMP_HI: case AURA_OP_CLAMP_LO: return 6;
    default: return 7; /* PRODUCT, FLOAT_EXPR */
    }
}

/* Residuals of predictor (op, a, b) for slot i on the sample, exactly as encode_block forms them; KEY_STATE
   also fills its special codes into spc. When `win_len > 0` (multi-window sample across the first block),
   step-based predictors overwrite the 3 seam jumps between windows with the next in-window step. */
static int64_t plan_residuals(const AuraSchema *s, uint32_t i, uint8_t op, uint8_t a, uint8_t b, uint8_t e,
                              int64_t *const *sample, int64_t n, int64_t win_len, int64_t *r, uint8_t *spc) {
    const int64_t *x = sample[i];
    const int64_t *va = (a != 0xFF) ? sample[a] : NULL, *vb = (b != 0xFF) ? sample[b] : NULL;
    switch (op) {
    case AURA_OP_RAW:
        memcpy(r, x, sizeof(int64_t) * (size_t)n);
        return n;
    case AURA_OP_STEP:
        for (int64_t k = 1; k < n; k++) r[k - 1] = wdiff(x[k], x[k - 1]);
        if (win_len > 0) for (int64_t k = win_len; k + 1 < n; k += win_len) r[k - 1] = r[k];
        return n - 1;
    case AURA_OP_FLIP:
        for (int64_t k = 1; k < n; k++) r[k - 1] = (x[k] != 0) ^ (x[k - 1] != 0);
        if (win_len > 0) for (int64_t k = win_len; k + 1 < n; k += win_len) r[k - 1] = r[k];
        return n - 1;
    case AURA_OP_GRID:
        for (int64_t k = 2; k < n; k++) r[k - 2] = wdiff(wdiff(x[k], x[k - 1]), wdiff(x[k - 1], x[k - 2]));
        if (win_len > 0) for (int64_t k = win_len; k + 2 < n; k += win_len) r[k - 2] = r[k - 1] = r[k];
        return n - 2;
    case AURA_OP_DIFF: case AURA_OP_DIFF_PREV: case AURA_OP_CLAMP_HI: case AURA_OP_CLAMP_LO: case AURA_OP_PRODUCT:
    case AURA_OP_DELTA_DIFF: {
        /* the reference shift the writer would pick on this sample (choose_ref_shift) */
        int shift0 = (op == AURA_OP_PRODUCT)
            ? (int)s->slots[a].scale + (int)s->slots[b].scale - (int)s->slots[i].scale : 0;
        int64_t ns_shift = (win_len > 0 && (op == AURA_OP_DIFF_PREV || op == AURA_OP_DELTA_DIFF)) ? win_len : n;
        int k = choose_ref_shift(op, shift0, x, va, vb, ns_shift);
        int t0 = (op == AURA_OP_DIFF_PREV || op == AURA_OP_DELTA_DIFF) ? 1 : 0;
        for (int64_t t = t0; t < n; t++) {
            int64_t p = shift_pred(op, k, shift0, va, vb, t), y = shift_target(op, x, t);
            r[t - t0] = (op == AURA_OP_CLAMP_LO) ? wdiff(p, y) : wdiff(y, p);
        }
        if (t0 && win_len > 0) for (int64_t w = win_len; w + 1 < n; w += win_len) r[w - 1] = r[w];
        return n - t0;
    }
    case AURA_OP_FLOAT_EXPR: {
        const AuraSlot *sl = &s->slots[i], *sa = &s->slots[a], *sb = b != 0xFF ? &s->slots[b] : NULL;
        for (int64_t t = 0; t < n; t++) r[t] = wdiff(fexpr_ord(sl, x[t]), fexpr_row(sl, e, sa, va, sb, vb, t));
        if (win_len > 0 && e >= 1 && e <= 3)
            for (int64_t w = win_len; w + 1 < n; w += win_len) r[w] = r[w + 1];
        return n;
    }
    case AURA_OP_KEY_STEP: case AURA_OP_KEY_STATE:
        memset(spc, 0, (size_t)n);
        if (key_residuals(op, x, va, n, r, spc) < 0) memcpy(r, x, sizeof(int64_t) * (size_t)n); /* priced as RAW */
        return n;
    case AURA_OP_SIGNED_STEP:
        for (int64_t k = 1; k < n; k++) {
            int64_t d = wdiff(x[k], x[k - 1]);
            r[k - 1] = va[k] ? (int64_t)(0ULL - (uint64_t)d) : d;
        }
        if (win_len > 0) for (int64_t k = win_len; k + 1 < n; k += win_len) r[k - 1] = r[k];
        return n - 1;
    default:
        return 0;
    }
}

/* Bytes the real lane coder spends on r (with contexts when given). Pricing on fewer rows or in the fast
   profile was tried and misjudges columns that matter: on NYSE quotes a per-symbol counter looked cheaper
   raw than stepped on 1024 rows and then cost twice as much over the day. */
static int64_t plan_lane_bytes(const int64_t *r, const uint8_t *spc, int nsp, int64_t m, const uint8_t *ctx, int nctx,
                               int profile) {
    BufW w = {0};
    int64_t len = INT64_MAX;
    if (enc_lane_int(&w, r, nsp ? spc : NULL, nsp, nctx > 1 ? ctx : NULL, nctx, m, 1, profile) == 0 && !w.err) len = w.len;
    free(w.data);
    return len;
}

/* Order-0 estimate of a lane coded with contexts: the estimate of each context's items on their own */
static double plan_ctx_proxy(HistHT *ht, const int64_t *r, int64_t m, const uint8_t *ctx, int nctx, int64_t *tmp) {
    int64_t start[257] = {0};
    for (int64_t k = 0; k < m; k++) start[ctx[k] + 1]++;
    for (int c = 0; c < nctx; c++) start[c + 1] += start[c];
    int64_t pos[256];
    for (int c = 0; c < nctx; c++) pos[c] = start[c];
    for (int64_t k = 0; k < m; k++) tmp[pos[ctx[k]]++] = r[k];
    double bits = 0.0;
    for (int c = 0; c < nctx; c++)
        if (start[c + 1] > start[c]) bits += score_residuals(ht, tmp + start[c], start[c + 1] - start[c]);
    return bits;
}

/* The order-0 estimate of a lane; special codes (KEY_STATE) count as symbols of their own. A lane of IEEE
   bit patterns may be coded as L_SPLIT (6.9), so it is also estimated as its top bits plus B raw bits. */
static double plan_proxy(HistHT *ht, const int64_t *r, const uint8_t *spc, int64_t m, int64_t *tmp) {
    if (!spc) {
        double est = score_residuals(ht, r, m);
        int B = m >= 64 ? split_bits(r, m) : 0;
        if (B) {
            for (int64_t t = 0; t < m; t++) tmp[t] = (int64_t)((uint64_t)r[t] >> B);
            double sp = score_residuals(ht, tmp, m) + (double)m * B;
            if (sp < est) est = sp;
        }
        return est;
    }
    for (int64_t t = 0; t < m; t++) tmp[t] = spc[t] ? (int64_t)(0x7FFFFFFFFFFFFF00ULL + spc[t]) : r[t];
    return score_residuals(ht, tmp, m);
}

static int plan_cmp_proxy(const void *p, const void *q) {
    double a = ((const PlanCand *)p)->proxy, b = ((const PlanCand *)q)->proxy;
    return (a > b) - (a < b);
}

static int plan_cmp_rank(const void *p, const void *q) {
    const PlanCand *a = (const PlanCand *)p, *b = (const PlanCand *)q;
    int ra = plan_rank(a->op), rb = plan_rank(b->op);
    if (ra != rb) return ra - rb;
    return (a->a != b->a) ? (int)a->a - (int)b->a : (int)a->b - (int)b->b;
}

static int plan_slot_unified(AuraSchema *s, uint32_t i, int64_t mp, int64_t mc, int64_t win_p,
                             int64_t *const *sample, int64_t *const *group_counts, int snap_slot,
                             const uint8_t *is_flag, const uint8_t *is_key,
                             const AuraMask slot_deps[AURA_MAX_SLOTS],
                             HistHT *ht, int64_t *r, uint8_t *ctx, int64_t *out_bytes) {
    AuraSlot *sl = &s->slots[i];
    if (out_bytes) *out_bytes = INT64_MAX; /* lane bytes of the choice on the sample, contexts included */
    int64_t n = (sl->axis == 0) ? mp : mc;
    int64_t win_len = (sl->axis == 0) ? win_p : 0;
    const int64_t *x = sample[i];
    int is_bool = sl->phys_kind == AURA_KIND_BOOL;
    int64_t cap = 16 + 5 * (int64_t)i + PLAN_REFS * PLAN_REFS + (int64_t)i * ((int64_t)i + 1) / 2 + PLAN_FEXPR_MAX;
    PlanCand *c = (PlanCand *)malloc(sizeof(PlanCand) * (size_t)cap);
    uint8_t *spc = (uint8_t *)malloc((size_t)(n > 0 ? n : 1));
    int64_t *tmp = (int64_t *)malloc(sizeof(int64_t) * (size_t)(n > 0 ? n : 1));
    PlanCand *cc = (PlanCand *)malloc(sizeof(PlanCand) * (6 * (size_t)(i + 1) + 1));
    int rc = AURA_ERR_NOMEM;
    if (!c || !spc || !tmp || !cc) goto done;
    int64_t nc = 0;
#define PLAN_ADDE(OP, A, B, E) do { \
        AuraMask dm_ = cand_deps_mask(i, (A), (B), 0xFF, slot_deps); \
        int nd_ = mask_count(&dm_); \
        int64_t m_ = plan_residuals(s, i, (OP), (A), (B), (E), sample, n, win_len, r, spc); \
        c[nc].proxy = plan_proxy(ht, r, (OP) == AURA_OP_KEY_STATE ? spc : NULL, m_, tmp) \
                    + plan_work_bits(s, (OP), (A), nd_, 1, is_bool, m_); \
        c[nc].bytes = -1; \
        c[nc].op = (OP); c[nc].a = (A); c[nc].b = (B); c[nc].e = (E); nc++; \
    } while (0)
#define PLAN_ADD(OP, A, B) PLAN_ADDE(OP, A, B, 0)
#define PLAN_REF_OK(A) ((A) < i && sample[(A)] && s->slots[(A)].axis == sl->axis && \
                        s->slots[(A)].phys_kind != AURA_KIND_BYTES16)
/* a value reference: dictionary ids are labels in first-seen order, so a number column never takes one as a
   value to subtract, clamp or multiply (as a flag, a key, a context or between two string columns it may) */
#define PLAN_VALUE_REF_OK(A) (PLAN_REF_OK(A) && (sl->phys_kind == AURA_KIND_STR || \
                              s->slots[(A)].phys_kind != AURA_KIND_STR))

    PLAN_ADD(AURA_OP_RAW, 0xFF, 0xFF);
    if (is_bool) {
        PLAN_ADD(AURA_OP_FLIP, 0xFF, 0xFF);
    } else {
        PLAN_ADD(AURA_OP_STEP, 0xFF, 0xFF);
        if (n >= 3) PLAN_ADD(AURA_OP_GRID, 0xFF, 0xFF);
        int64_t n_own = nc;
        double own_best_proxy = c[0].proxy;
        for (int64_t k = 1; k < n_own; k++) if (c[k].proxy < own_best_proxy) own_best_proxy = c[k].proxy;
        for (uint32_t a = 0; a < i; a++) {
            if (!PLAN_REF_OK(a)) continue;
            if (PLAN_VALUE_REF_OK(a)) {
                int64_t diff_idx = nc;
                PLAN_ADD(AURA_OP_DIFF, (uint8_t)a, 0xFF);
                /* On wide tables (i >= 16), only run lagged/delta-diff when DIFF wasn't orders of magnitude off
                   or on the most recent few columns */
                int try_lag = (i < 16) || (a + 4 >= i) ||
                              (diff_idx < nc && c[diff_idx].proxy <= own_best_proxy * 2.5);
                if (try_lag) {
                    PLAN_ADD(AURA_OP_DIFF_PREV, (uint8_t)a, 0xFF);
                    if (s->slots[a].phys_kind != AURA_KIND_BOOL) PLAN_ADD(AURA_OP_DELTA_DIFF, (uint8_t)a, 0xFF);
                } else if (s->slots[a].phys_kind != AURA_KIND_BOOL && s->slots[a].scale != sl->scale) {
                    /* Different scales (e.g. exch_ms -> recv_ns): DELTA_DIFF can relate steps where DIFF cannot */
                    PLAN_ADD(AURA_OP_DELTA_DIFF, (uint8_t)a, 0xFF);
                }
            }
            if (is_flag[a]) PLAN_ADD(AURA_OP_SIGNED_STEP, (uint8_t)a, 0xFF);
        }
        /* Keys: any earlier column with between 2 and n/2 distinct values on the sample, by value only. The
           two keys whose KEY_STEP estimate is best are also tried with KEY_STATE. */
        int64_t key_lo = nc;
        for (uint32_t a = 0; a < i; a++) {
            if (!PLAN_REF_OK(a)) continue;
            if (is_key[a]) PLAN_ADD(AURA_OP_KEY_STEP, (uint8_t)a, 0xFF);
        }
        if (nc > key_lo) {
            qsort(c + key_lo, (size_t)(nc - key_lo), sizeof(PlanCand), plan_cmp_proxy);
            int64_t key_hi = nc;
            for (int64_t k = key_lo; k < key_hi && k < key_lo + 2; k++) PLAN_ADD(AURA_OP_KEY_STATE, c[k].a, 0xFF);
        }
        /* the references that predict the value best, for the pair predictors */
        int refs[PLAN_REFS], nref = 0;
        {
            int64_t m0 = nc;
            PlanCand *srt = (PlanCand *)malloc(sizeof(PlanCand) * (size_t)(m0 - n_own + 1));
            if (!srt) goto done;
            int64_t t = 0;
            for (int64_t k = n_own; k < m0; k++) if (c[k].op == AURA_OP_DIFF) srt[t++] = c[k];
            qsort(srt, (size_t)t, sizeof(PlanCand), plan_cmp_proxy);
            for (int64_t k = 0; k < t && nref < PLAN_REFS; k++) refs[nref++] = srt[k].a;
            free(srt);
        }
        for (int p = 0; p < nref; p++)
            for (int q = p + 1; q < nref; q++) {
                uint8_t a = (uint8_t)(refs[p] < refs[q] ? refs[p] : refs[q]);
                uint8_t b = (uint8_t)(refs[p] < refs[q] ? refs[q] : refs[p]);
                PLAN_ADD(AURA_OP_CLAMP_HI, a, b);
                PLAN_ADD(AURA_OP_CLAMP_LO, a, b);
            }
        if (sl->scale != 255) {
            int64_t ns = n < PLAN_SCREEN ? n : PLAN_SCREEN;
            int64_t ns_quick = (i >= 16 && ns > 8) ? 8 : ns;
            for (uint32_t a = 0; a < i; a++) {
                if (!PLAN_REF_OK(a) || s->slots[a].scale == 255 || s->slots[a].phys_kind == AURA_KIND_STR) continue;
                for (uint32_t b = a; b < i; b++) {
                    if (!PLAN_REF_OK(b) || s->slots[b].scale == 255 || s->slots[b].phys_kind == AURA_KIND_STR) continue;
                    int shift = (int)s->slots[a].scale + (int)s->slots[b].scale - (int)sl->scale;
                    if (shift < -18 || shift > 18) continue;
                    int ks = choose_ref_shift(AURA_OP_PRODUCT, shift, x, sample[a], sample[b], ns_quick);
                    if (ns_quick < ns) {
                        int64_t qnear = 0;
                        for (int64_t k = 0; k < ns_quick; k++) {
                            uint64_t d = uabs64(wdiff(x[k], eval_product_pred(sample[a][k], sample[b][k], shift - ks)));
                            if (d <= uabs64(x[k]) / 16) qnear++;
                        }
                        if (qnear * 2 < ns_quick) continue;
                        ks = choose_ref_shift(AURA_OP_PRODUCT, shift, x, sample[a], sample[b], ns);
                    }
                    int64_t near = 0;
                    for (int64_t k = 0; k < ns; k++) {
                        uint64_t d = uabs64(wdiff(x[k], eval_product_pred(sample[a][k], sample[b][k], shift - ks)));
                        if (d <= uabs64(x[k]) / 16) near++;
                    }
                    if (near * 4 >= ns * 3) PLAN_ADD(AURA_OP_PRODUCT, (uint8_t)a, (uint8_t)b);
                }
            }
        }
        /* Float expressions: each of the 12 over every earlier number column (or ordered pair), screened on
           8 rows spread over the sample: a candidate stays when its median distance there is <= 64 ULP */
        if (fexpr_target_ok(sl)) {
            int64_t rows8[8];
            int nr = 0;
            for (int j = 0; j < 8 && n > 1; j++) {
                int64_t rpos = 1 + (int64_t)j * (n - 1) / 8;
                if (win_len > 0 && (rpos % win_len) == 0 && rpos + 1 < n) rpos++;
                rows8[nr++] = rpos;
            }
            int kept_fx = 0;
            for (uint32_t a = 0; a < i && nr == 8 && kept_fx < PLAN_FEXPR_MAX; a++) {
                const AuraSlot *sa = &s->slots[a];
                if (!PLAN_REF_OK(a) || (sa->phys_kind != AURA_KIND_INT64 && sa->phys_kind != AURA_KIND_FLOAT64)) continue;
                for (uint32_t b = 0xFF; ; b = (b == 0xFF) ? 0 : b + 1) {
                    if (b != 0xFF && b >= i) break;
                    const AuraSlot *sb = (b != 0xFF) ? &s->slots[b] : NULL;
                    if (sb && (b == a || !PLAN_REF_OK(b) ||
                               (sb->phys_kind != AURA_KIND_INT64 && sb->phys_kind != AURA_KIND_FLOAT64))) continue;
                    int e0 = sb ? 4 : 0, e1 = sb ? FEXPR_KERNELS : 4;
                    for (int e = e0; e < e1 && kept_fx < PLAN_FEXPR_MAX; e++) {
                        if (sb && (e == 4 || e == 6 || e == 7) && b < a) continue; /* symmetric: one order */
                        uint64_t d[8];
                        for (int j = 0; j < 8; j++)
                            d[j] = uabs64(wdiff(fexpr_ord(sl, x[rows8[j]]),
                                                fexpr_row(sl, e, sa, sample[a], sb, sb ? sample[b] : NULL, rows8[j])));
                        int small = 0;
                        for (int j = 0; j < 8; j++) small += d[j] <= 64;
                        if (small >= 4) { PLAN_ADDE(AURA_OP_FLOAT_EXPR, (uint8_t)a, (uint8_t)b, (uint8_t)e); kept_fx++; }
                    }
                }
            }
        }
    }
#undef PLAN_ADD
#undef PLAN_ADDE

    /* Price the own-history candidates (always: the estimate cannot see the runs and copies the coder finds)
       and the best of the rest with the real coder, skipping any of those whose estimate is more than 15%
       above the best estimate */
    {
        int64_t n_base = is_bool ? 2 : (n >= 3 ? 3 : 2);
        if (nc > n_base) qsort(c + n_base, (size_t)(nc - n_base), sizeof(PlanCand), plan_cmp_proxy);
        int64_t npriced = nc < n_base + PLAN_TOPK ? nc : n_base + PLAN_TOPK;
        double best_proxy = c[0].proxy;
        for (int64_t k = 1; k < npriced; k++) if (c[k].proxy < best_proxy) best_proxy = c[k].proxy;
        int64_t kept = 0;
        for (int64_t k = 0; k < npriced; k++) {
            if (k >= n_base && c[k].proxy > best_proxy * 1.15 + 64.0) continue;
            int64_t m = plan_residuals(s, i, c[k].op, c[k].a, c[k].b, c[k].e, sample, n, win_len, r, spc);
            int ks = c[k].op == AURA_OP_KEY_STATE;
            c[k].bytes = plan_lane_bytes(r, spc, ks ? 3 : 0, m, NULL, 1, s->profile);
            c[kept++] = c[k];
        }
        qsort(c, (size_t)kept, sizeof(PlanCand), plan_cmp_rank);
        PlanCand best = c[0];
        AuraMask best_dm = cand_deps_mask(i, best.a, best.b, 0xFF, slot_deps);
        int best_nd = mask_count(&best_dm);
        double best_eff = (double)best.bytes +
                          plan_work_bits(s, best.op, best.a, best_nd, 1, is_bool, plan_res_len(best.op, n)) / 8.0;
        for (int64_t k = 1; k < kept; k++) {
            AuraMask dm = cand_deps_mask(i, c[k].a, c[k].b, 0xFF, slot_deps);
            int nd = mask_count(&dm);
            double eff = (double)c[k].bytes +
                         plan_work_bits(s, c[k].op, c[k].a, nd, 1, is_bool, plan_res_len(c[k].op, n)) / 8.0;
            if (eff < best_eff * 0.99) {
                best = c[k];
                best_dm = dm;
                best_nd = nd;
                best_eff = eff;
            }
        }
        sl->pred_op = best.op;
        sl->ref_a = best.a;
        sl->ref_b = best.b;
        sl->pred_param = best.op == AURA_OP_FLOAT_EXPR ? best.e : 0;
        rc = AURA_OK;
        if (out_bytes) *out_bytes = best.bytes;
        if (sl->ctx_mode != AURA_CTX_AUTO) goto done;

        /* Contexts for the winner: every mode against every earlier column on the axis, ranked by the
           per-context estimate; the best few are priced with the real coder like the predictors were */
        int kst = best.op == AURA_OP_KEY_STATE;
        int64_t m = plan_residuals(s, i, best.op, best.a, best.b, best.e, sample, n, win_len, r, spc);
        uint8_t best_cm = AURA_CTX_NONE, best_cs = 0xFF;
        double best_ctx_eff = (double)best.bytes + plan_work_bits(s, best.op, best.a, best_nd, 1, is_bool, m) / 8.0;
        static const uint8_t modes[] = {AURA_CTX_ZERO2, AURA_CTX_DT6, AURA_CTX_SIGN3, AURA_CTX_PRICE_PATH5,
                                        AURA_CTX_DT_FLIP4, AURA_CTX_DEPTH8};
        /* the estimates see special codes as symbols of their own; pricing gets them as codes */
        int64_t *rp = (int64_t *)malloc(sizeof(int64_t) * (size_t)(m > 0 ? m : 1));
        if (!rp) { rc = AURA_ERR_NOMEM; goto done; }
        for (int64_t t = 0; t < m; t++) rp[t] = (kst && spc[t]) ? (int64_t)(0x7FFFFFFFFFFFFF00ULL + spc[t]) : r[t];
        int64_t ncc = 0;
        int64_t m_est = (i >= 16 && m > 512) ? 512 : m;
        int64_t mp_est = (i >= 16 && sl->axis == 0 && mp > 514) ? (m_est + (mp - m)) : mp;
        double base = score_residuals(ht, rp, m_est) +
                      plan_work_bits(s, best.op, best.a, best_nd, 1, is_bool, m_est);
        for (size_t mi = 0; mi < sizeof(modes); mi++) {
            uint8_t cm = modes[mi];
            if (cm == AURA_CTX_DEPTH8 && (sl->axis != 1 || s->num_groups == 0 || !group_counts)) continue;
            if (cm == AURA_CTX_DT_FLIP4 && best.op != AURA_OP_SIGNED_STEP) continue;
            for (uint32_t cs = 0; cs < i; cs++) {
                if (cm == AURA_CTX_DEPTH8 && cs > 0) break; /* DEPTH8 reads no context column */
                if (cm != AURA_CTX_DEPTH8 && !PLAN_REF_OK(cs)) continue;
                uint8_t cslot = (cm == AURA_CTX_DEPTH8) ? 0xFF : (uint8_t)cs;
                AuraMask cdm = cand_deps_mask(i, best.a, best.b, cslot, slot_deps);
                int nd = mask_count(&cdm);
                sl->ctx_mode = cm;
                sl->ctx_slot = cslot;
                int nctx = 1;
                build_slot_ctx(s, i, mp_est, mc, sample, group_counts, snap_slot, ctx, &nctx);
                if (nctx <= 1) continue;
                double px = plan_ctx_proxy(ht, rp, m_est, ctx, nctx, tmp) +
                            plan_work_bits(s, best.op, best.a, nd, nctx, is_bool, m_est);
                if (px >= base) continue;
                cc[ncc].proxy = px; cc[ncc].op = cm; cc[ncc].a = cslot; cc[ncc].b = 0xFF; ncc++;
            }
        }
        free(rp);
        qsort(cc, (size_t)ncc, sizeof(PlanCand), plan_cmp_proxy);
        for (int64_t k = 0; k < ncc && k < PLAN_CTX_TOPK && cc[k].proxy <= cc[0].proxy * 1.15 + 64.0; k++) {
            sl->ctx_mode = cc[k].op;
            sl->ctx_slot = cc[k].a;
            AuraMask cdm = cand_deps_mask(i, best.a, best.b, cc[k].a, slot_deps);
            int nd = mask_count(&cdm);
            int nctx = 1;
            build_slot_ctx(s, i, mp, mc, sample, group_counts, snap_slot, ctx, &nctx);
            int64_t bb = plan_lane_bytes(r, spc, kst ? 3 : 0, m, ctx, nctx, s->profile);
            double eff = (double)bb + plan_work_bits(s, best.op, best.a, nd, nctx, is_bool, m) / 8.0;
            if (eff < best_ctx_eff * 0.99) {
                best_ctx_eff = eff;
                if (out_bytes) *out_bytes = bb;
                best_cm = cc[k].op;
                best_cs = cc[k].a;
            }
        }
        sl->ctx_mode = best_cm;
        sl->ctx_slot = best_cs;
    }
#undef PLAN_REF_OK
#undef PLAN_VALUE_REF_OK
done:
    free(c); free(spc); free(tmp); free(cc);
    return rc;
}

/* ---- Further level columns of an order book --------------------------------------------------------
   A level column planned after the book's price (LADDER) and quantity (STATE) - a second quantity, an order
   count - can have structure that plan_slot_unified does not look for, and each kind is a property of the
   data, not of the column's name:
   - it is 0 wherever the book quantity is 0 (a removed level), so only the other rows need storing
     (OMIT_WHEN_ZERO), as they are or as their difference from the book quantity, whichever sign it has;
   - its value persists at a price level from one update of that level to the next, so it is coded against
     the book like the quantity is (one more STATE column, 7.3; the book holds up to MAX_STATE_COLS). The
     book keys a level by its group and price, where KEY_STATE has the price alone: two groups (two venues'
     bids) resting at one price stay apart, and the levels carry over from block to block in the seed.
   Each candidate is priced with the real lane coder on the sample against the generic plan, and replaces
   it only when at least 1% cheaper, as everywhere in the planner, whatever the column is called. */

/* STATE items of slot i on the sample, exactly as encode_block forms them in the first block: the book is
   keyed like the planned state columns (by the key slot of the primary one, per group under GROUP_PRICE)
   and replays the primary column, which decides what a snapshot clears, next to slot i. */
static int64_t plan_state_residuals(const AuraSchema *s, uint32_t i, int prim, int snap_slot, int64_t mp,
                                    int64_t mc, int64_t *const *sample, const int64_t *const *group_counts,
                                    int64_t *r, uint8_t *spc) {
    int key_slot = s->slots[prim].ref_a;
    if (key_slot < 0 || key_slot >= (int)s->num_slots || !sample[key_slot]) return -1;
    BookHT b = {0};
    if (bht_init(&b, 1024) < 0) return -1;
    const int64_t *pq = sample[prim], *x = sample[i], *keys = sample[key_slot];
    const int64_t *snap = (snap_slot >= 0) ? sample[snap_slot] : NULL;
    int64_t pos = 0;
    for (int64_t m = 0; m < mp && pos < mc; m++) {
        int is_snap = snap && snap[m] != 0;
        if (is_snap) b.gen++;
        for (int g = 0; g < s->num_groups; g++) {
            uint8_t kg = (s->key_mode == AURA_KEY_GROUP_PRICE) ? (uint8_t)g : 0;
            for (int64_t k = 0; k < group_counts[g][m] && pos < mc; k++, pos++) {
                BookEnt *e = bht_get_or_insert(&b, kg, keys[pos]);
                if (!e) { bht_free(&b); return -1; }
                if (is_snap) e->gen = b.gen;
                for (int sc = 0; sc < 2; sc++) {
                    int64_t v = sc ? x[pos] : pq[pos], cur = e->curr[sc], prv = e->prev[sc], res = 0;
                    uint8_t code;
                    if (v == 0) code = 1;                       /* wipe */
                    else if (v == cur) code = 3;                /* same */
                    else if (prv != 0 && v == prv) code = 2;    /* undo */
                    else { code = 0; res = wdiff(v, cur); }     /* delta */
                    if (code != 3) { e->prev[sc] = cur; e->curr[sc] = v; }
                    if (sc) { spc[pos] = code; r[pos] = res; }
                }
                bht_sync_live(&b, e);
            }
        }
        if (is_snap) bht_finish_snapshot(&b, 2, 0, s->num_groups);
    }
    bht_free(&b);
    return pos;
}

static int plan_child_level(AuraSchema *s, uint32_t i, int prim, int px_slot, int state_ok, int64_t mp,
                            int64_t mc, int64_t *const *sample, int64_t *const *group_counts, int snap_slot,
                            const uint8_t *is_flag, const uint8_t *is_key, const AuraMask slot_deps[AURA_MAX_SLOTS],
                            HistHT *ht, int64_t *r, uint8_t *ctx) {
    AuraSlot *sl = &s->slots[i];
    const AuraSlot orig = *sl;
    int64_t gen_bytes = INT64_MAX;
    int rc = plan_slot_unified(s, i, mp, mc, 0, sample, group_counts, snap_slot, is_flag, is_key, slot_deps, ht,
                               r, ctx, &gen_bytes);
    if (rc != AURA_OK || orig.ctx_mode != AURA_CTX_AUTO || mc < 4) return rc;
    int64_t n = mc;
    const int64_t *x = sample[i], *pq = sample[prim];
    int64_t *items = (int64_t *)malloc(sizeof(int64_t) * (size_t)n);
    int64_t *rd = (int64_t *)malloc(sizeof(int64_t) * (size_t)n);
    uint8_t *spc = (uint8_t *)malloc((size_t)n);
    if (!items || !rd || !spc) { free(items); free(rd); free(spc); return AURA_ERR_NOMEM; }
    /* Candidates are compared on the bytes the lane coder spends on the sample. Decode work matters only where
       a choice slows the reads of other columns: a state column is replayed with the book, so every read of
       the book's quantity (a depth view too) decodes it as well; it is charged that work (plan_work_bits, one
       dependency plus its contexts). The generic plan and the omitted rows add no work to other columns. */
    double best = gen_bytes == INT64_MAX ? INFINITY : (double)gen_bytes;
    int omit_ok = 1, shift_ok = 1, choice = 0;
    int64_t nz = 0;
    for (int64_t k = 0; k < n; k++) {
        if (pq[k] == 0) { if (x[k] != 0) omit_ok = 0; }
        else { nz++; if (x[k] < 1) shift_ok = 0; }
    }
    if (omit_ok && nz > 0 && nz < n) {
        for (int pass = 0; pass < 2; pass++) { /* 0: the values (minus one when all >= 1), 1: minus the quantity */
            if (pass == 1) plan_residuals(s, i, AURA_OP_DIFF, (uint8_t)prim, 0xFF, 0, sample, n, 0, rd, spc);
            int64_t m = 0;
            for (int64_t k = 0; k < n; k++)
                if (pq[k] != 0) items[m++] = pass ? rd[k] : (shift_ok ? x[k] - 1 : x[k]);
            int64_t bytes = plan_lane_bytes(items, NULL, 0, m, NULL, 1, s->profile);
            if (bytes != INT64_MAX && (double)bytes < best * 0.99) { best = (double)bytes; choice = 1 + pass; }
        }
    }
    if (state_ok && plan_state_residuals(s, i, prim, snap_slot, mp, mc, sample,
                                         (const int64_t *const *)group_counts, rd, spc) == n) {
        AuraSlot keep = *sl;
        sl->pred_op = AURA_OP_STATE;
        sl->ctx_mode = AURA_CTX_DEPTH8;
        int nctx = 1;
        build_slot_ctx(s, i, mp, mc, sample, group_counts, snap_slot, ctx, &nctx);
        *sl = keep;
        int64_t bytes = plan_lane_bytes(rd, spc, 3, n, ctx, nctx, s->profile);
        double eff = (double)bytes + plan_work_bits(s, AURA_OP_STATE, (uint8_t)px_slot, 2, nctx, 0, n) / 8.0;
        if (bytes != INT64_MAX && eff < best * 0.99) { best = eff; choice = 3; }
    }
    if (choice) {
        *sl = orig;
        sl->ref_b = 0xFF;
        sl->ctx_slot = 0xFF;
        sl->pred_param = 0;
        if (choice == 3) {
            sl->pred_op = AURA_OP_STATE;
            sl->ref_a = (uint8_t)px_slot;
            sl->ctx_mode = AURA_CTX_DEPTH8;
        } else {
            sl->pred_op = choice == 2 ? AURA_OP_DIFF : AURA_OP_RAW;
            sl->ref_a = choice == 2 ? (uint8_t)prim : 0xFF;
            sl->ctx_mode = AURA_CTX_NONE;
            sl->slot_flags |= AURA_SF_OMIT_WHEN_ZERO;
            if (choice == 1 && shift_ok) sl->slot_flags |= AURA_SF_SHIFT_M1;
            sl->cond_slot = (uint8_t)prim;
        }
    }
    free(items); free(rd); free(spc);
    return AURA_OK;
}

int aura_plan_auto(AuraSchema *s, int64_t parent_rows, int64_t child_rows,
                   const int64_t *const *group_counts, const AuraColIn *cols) {
    if (!s || !cols) return AURA_ERR_ARGS;
    int64_t span_p = parent_rows < (int64_t)s->block_target ? parent_rows : (int64_t)s->block_target;
    int64_t mp = span_p < 4096 ? span_p : 4096;
    int64_t win_p = (s->num_groups == 0 && span_p >= 8192) ? 1024 : 0;
    int64_t mc = 0;
    if (s->num_groups > 0 && group_counts) {
        for (int64_t m = 0; m < mp; m++)
            for (int g = 0; g < s->num_groups; g++) mc += group_counts[g][m];
        if (mc > child_rows) mc = child_rows;
    } else {
        mc = child_rows < 8192 ? child_rows : 8192;
    }

    int64_t max_n = (mp > mc ? mp : mc) + 8;
    int64_t *sample[AURA_MAX_SLOTS] = {0};
    int64_t *cand_r = (int64_t *)malloc(sizeof(int64_t) * (size_t)max_n);
    uint8_t *ctx_s  = (uint8_t *)malloc((size_t)max_n);
    HistHT   ht     = {0};
    uint8_t  dom[AURA_MAX_SLOTS];
    uint8_t  is_flag[AURA_MAX_SLOTS] = {0};
    uint8_t  is_key[AURA_MAX_SLOTS]  = {0};
    AuraMask slot_deps[AURA_MAX_SLOTS] = {{{0}}};
    int      snap_slot = -1, prc = AURA_OK;
    for (uint32_t i = 0; i < s->num_slots; i++) if (s->slots[i].slot_flags & AURA_SF_SNAP_CLEAR) snap_slot = (int)i;
    if (!cand_r || !ctx_s || hht_reserve(&ht, max_n) < 0) { free(cand_r); free(ctx_s); hht_free(&ht); return AURA_ERR_NOMEM; }

    for (uint32_t i = 0; i < s->num_slots; i++) {
        AuraSlot *sl = &s->slots[i];
        dom[i] = infer_domain(sl);
        if (s->ts_slot == AURA_TS_AUTO && sl->axis == 0 && dom[i] == 1 && !(sl->slot_flags & AURA_SF_EXCEPTIONS) &&
            (sl->phys_kind == AURA_KIND_INT64 || sl->phys_kind == AURA_KIND_FLOAT64))
            s->ts_slot = (int16_t)i;
        int64_t n = (sl->axis == 0) ? mp : mc;
        if (sl->phys_kind != AURA_KIND_BYTES16 && n > 0) {
            sample[i] = (int64_t *)malloc(sizeof(int64_t) * (size_t)n);
            if (!sample[i]) {
                for (uint32_t k = 0; k < i; k++) free(sample[k]);
                free(cand_r); free(ctx_s); hht_free(&ht); return AURA_ERR_NOMEM;
            }
            if (sl->axis == 0 && win_p > 0) {
                for (int w = 0; w < 4; w++) {
                    int64_t off = (int64_t)w * (span_p - win_p) / 3;
                    (void)extract_col_i64(sl, &cols[i], off, win_p, sample[i] + w * win_p);
                    if ((sl->slot_flags & AURA_SF_NULLABLE) && cols[i].nulls)
                        null_fill(sample[i] + w * win_p, cols[i].nulls + off, win_p, 1);
                }
            } else {
                (void)extract_col_i64(sl, &cols[i], 0, n, sample[i]); /* the planner only samples; the encoder validates */
                if ((sl->slot_flags & AURA_SF_NULLABLE) && cols[i].nulls) null_fill(sample[i], cols[i].nulls, n, 1);
            }
            int flg = 1;
            for (int64_t k = 0; k < n && flg; k++) flg = (uint64_t)sample[i][k] <= 1;
            is_flag[i] = (uint8_t)flg;
            hht_clear(&ht);
            int64_t distinct = 0;
            for (int64_t k = 0; k < n && distinct * 2 <= n; k++) {
                HistEnt *e = hht_insert(&ht, (uint64_t)sample[i][k]);
                if (e->cnt++ == 0) distinct++;
            }
            hht_clear(&ht);
            is_key[i] = (uint8_t)(distinct >= 2 && distinct * 2 <= n);
        }
    }

    int child_px_idx = -1;
    int primary_child_qty = -1;

    for (uint32_t i = 0; i < s->num_slots; i++) {
        AuraSlot *sl = &s->slots[i];

        int64_t n = (sl->axis == 0) ? mp : mc;
        if (sl->phys_kind == AURA_KIND_BYTES16) {
            sl->pred_op = AURA_OP_RAW;
            sl->ctx_mode = AURA_CTX_NONE;
            mask_set(&slot_deps[i], i);
            continue;
        }
        if (n < 4) {
            if (sl->pred_op == AURA_OP_AUTO) sl->pred_op = (sl->phys_kind == AURA_KIND_BOOL) ? AURA_OP_FLIP : AURA_OP_RAW;
            if (sl->ctx_mode == AURA_CTX_AUTO) sl->ctx_mode = AURA_CTX_NONE;
            slot_deps[i] = cand_deps_mask(i, sl->ref_a, sl->ref_b, sl->ctx_slot, slot_deps);
            continue;
        }

        if (sl->pred_op != AURA_OP_AUTO) {
            if (sl->axis == 1 && sl->pred_op == AURA_OP_LADDER && child_px_idx < 0) child_px_idx = (int)i;
            if (sl->axis == 1 && sl->pred_op == AURA_OP_STATE && primary_child_qty < 0) primary_child_qty = (int)i;
            if (sl->ctx_mode == AURA_CTX_AUTO) sl->ctx_mode = AURA_CTX_NONE;
            slot_deps[i] = cand_deps_mask(i, sl->ref_a, sl->ref_b, sl->ctx_slot, slot_deps);
            continue;
        }

        if (sl->phys_kind == AURA_KIND_BOOL) {
            if (prc == AURA_OK) prc = plan_slot_unified(s, i, mp, mc, win_p, sample, (int64_t *const *)group_counts,
                                                         snap_slot, is_flag, is_key, slot_deps, &ht, cand_r, ctx_s, NULL);
            slot_deps[i] = cand_deps_mask(i, sl->ref_a, sl->ref_b, sl->ctx_slot, slot_deps);
            continue;
        }

        /* Axis 1 (Child) discovery: LADDER on the price, STATE on the quantity, then the further level columns
           by cost (plan_child_level). A column with exceptions is never a book or omit column (validate_schema). */
        if (sl->axis == 1 && !(sl->slot_flags & AURA_SF_EXCEPTIONS)) {
            int nullable_child = (sl->slot_flags & AURA_SF_NULLABLE) != 0;
            if (dom[i] == 2 && child_px_idx < 0 && s->num_groups > 0 && group_counts && !nullable_child) {
                sl->pred_op  = AURA_OP_LADDER;
                sl->ctx_mode = AURA_CTX_DEPTH8;
                child_px_idx = (int)i;
                if (s->key_mode == AURA_KEY_NONE) s->key_mode = AURA_KEY_GROUP_PRICE;
                mask_set(&slot_deps[i], i);
                continue;
            }
            if (child_px_idx >= 0 && primary_child_qty >= 0 && s->num_groups > 0 && group_counts &&
                (sl->phys_kind == AURA_KIND_INT64 || sl->phys_kind == AURA_KIND_FLOAT64)) {
                /* One more state column keeps the book's slots contiguous (3.4 rule 16) only right after them */
                int n_state = 0;
                for (uint32_t j = 0; j < s->num_slots; j++) n_state += s->slots[j].pred_op == AURA_OP_STATE;
                int state_ok = !nullable_child && n_state < MAX_STATE_COLS &&
                               (s->slots[i - 1].pred_op == AURA_OP_STATE || s->slots[i - 1].pred_op == AURA_OP_LADDER);
                if (prc == AURA_OK)
                    prc = plan_child_level(s, i, primary_child_qty, child_px_idx, state_ok, mp, mc, sample,
                                           (int64_t *const *)group_counts, snap_slot, is_flag, is_key, slot_deps,
                                           &ht, cand_r, ctx_s);
                uint8_t dep = (sl->slot_flags & AURA_SF_OMIT_WHEN_ZERO) ? sl->cond_slot : 0xFF;
                slot_deps[i] = cand_deps_mask(i, sl->ref_a, sl->ref_b == 0xFF ? dep : sl->ref_b, sl->ctx_slot, slot_deps);
                continue;
            }
            if (child_px_idx >= 0 && primary_child_qty < 0 && dom[i] == 3 && !nullable_child) {
                sl->pred_op  = AURA_OP_STATE;
                sl->ref_a    = (uint8_t)child_px_idx;
                sl->ctx_mode = AURA_CTX_DEPTH8;
                primary_child_qty = (int)i;
                if (s->key_mode == AURA_KEY_NONE) s->key_mode = AURA_KEY_GROUP_PRICE;
                slot_deps[i] = cand_deps_mask(i, sl->ref_a, 0xFF, 0xFF, slot_deps);
                continue;
            }
        }

        if (prc == AURA_OK) prc = plan_slot_unified(s, i, mp, mc, win_p, sample, (int64_t *const *)group_counts,
                                                     snap_slot, is_flag, is_key, slot_deps, &ht, cand_r, ctx_s, NULL);
        slot_deps[i] = cand_deps_mask(i, sl->ref_a, sl->ref_b, sl->ctx_slot, slot_deps);
    }

    for (uint32_t i = 0; i < s->num_slots; i++) free(sample[i]);
    free(cand_r);
    free(ctx_s);
    hht_free(&ht);
    return prc;
}

/* =========================================================================
   10. Block Context Builder, Block Encoder & Block Decoder
   ========================================================================= */

static void build_slot_ctx(const AuraSchema *s, uint32_t slot_idx, int64_t n_parent, int64_t n_child,
                           int64_t *const *col_i64, int64_t *const *group_counts,
                           int snap_slot, uint8_t *out_ctx, int *out_nctx) {
    const AuraSlot *sl = &s->slots[slot_idx];
    uint8_t cm = sl->ctx_mode;
    int nctx = ctx_count_for_mode(cm);
    *out_nctx = nctx;
    if (nctx <= 1) return;

    if (sl->axis == 1 && cm == AURA_CTX_DEPTH8 && s->num_groups > 0 && group_counts) {
        /* level k of a group: 0 for k = 0, 1 for 1..2, 2 for 3..7, 3 from 8 on; plus 4 in a snapshot message */
        static const uint8_t lead[2][8] = {{0, 1, 1, 2, 2, 2, 2, 2}, {4, 5, 5, 6, 6, 6, 6, 6}};
        int64_t pos = 0;
        for (int64_t m = 0; m < n_parent; m++) {
            int is_snap = (snap_slot >= 0 && col_i64[snap_slot][m] != 0);
            for (int g = 0; g < s->num_groups; g++) {
                /* without branches on the count (groups are empty or not at random in update feeds): one
                   8-byte store while 8 bytes remain, which the next group overwrites where it spills */
                int64_t cnt = group_counts[g][m];
                cnt = cnt < 0 ? 0 : cnt;
                cnt = cnt > n_child - pos ? n_child - pos : cnt;
                if (pos + 8 <= n_child) memcpy(out_ctx + pos, lead[is_snap], 8);
                else memcpy(out_ctx + pos, lead[is_snap], (size_t)(cnt < 8 ? cnt : 8));
                if (__builtin_expect(cnt > 8, 0)) memset(out_ctx + pos + 8, is_snap ? 7 : 3, (size_t)(cnt - 8));
                pos += cnt;
            }
        }
        if (pos < n_child) memset(out_ctx + pos, 0, (size_t)(n_child - pos));
        return;
    }

    int64_t n = (sl->axis == 0) ? n_parent : n_child;
    if (sl->ctx_slot >= s->num_slots || !col_i64[sl->ctx_slot]) {
        *out_nctx = 1;
        return;
    }
    const int64_t *cv = col_i64[sl->ctx_slot];
    int seeded = (sl->pred_op == AURA_OP_STEP || sl->pred_op == AURA_OP_SIGNED_STEP ||
                  sl->pred_op == AURA_OP_FLIP || sl->pred_op == AURA_OP_DIFF_PREV ||
                  sl->pred_op == AURA_OP_DELTA_DIFF) ? 1
               : (sl->pred_op == AURA_OP_GRID ? 2 : 0);
    int64_t mlen = n - seeded;
    if (mlen <= 0) { *out_nctx = 1; return; }

    if (cm == AURA_CTX_ZERO2) {
        /* row 0 (only when nothing is seeded) compares with 0; the rest with the row before, a loop the
           compiler vectorizes once that test is out of it */
        int64_t i = 0;
        if (seeded == 0 && mlen > 0) { out_ctx[0] = (uint8_t)(cv[0] != 0); i = 1; }
        for (; i < mlen; i++) out_ctx[i] = (uint8_t)(cv[i + seeded] != cv[i + seeded - 1]);
    } else if (cm == AURA_CTX_DT6) {
        int64_t i = 0;
        if (seeded == 0 && mlen > 0) { out_ctx[0] = dt_class(0); i = 1; }
        for (; i < mlen; i++) out_ctx[i] = dt_class(wdiff(cv[i + seeded], cv[i + seeded - 1]));
    } else if (cm == AURA_CTX_DT_FLIP4 && sl->ref_a < s->num_slots && col_i64[sl->ref_a]) {
        const int64_t *sd = col_i64[sl->ref_a];
        for (int64_t i = 0; i < mlen; i++) {
            int64_t idx = i + seeded;
            int dt0  = (idx > 0 && cv[idx] == cv[idx - 1]) ? 1 : 0;
            int flip = (idx > 0) ? ((sd[idx] != 0) ^ (sd[idx - 1] != 0)) : 0;
            out_ctx[i] = (uint8_t)(dt0 * 2 + flip);
        }
    } else if (cm == AURA_CTX_SIGN3) {
        for (int64_t i = 0; i < mlen; i++) {
            int64_t v = cv[i + seeded];
            out_ctx[i] = (uint8_t)(v < 0 ? 0 : (v == 0 ? 1 : 2));
        }
    } else if (cm == AURA_CTX_PRICE_PATH5) {
        uint32_t last = 4;
        for (int64_t i = 0; i < n; i++) {
            uint8_t code = (i == 0) ? 4 : (uint8_t)td_step(cv[i - 1], cv[i], &last);
            if (i >= seeded) out_ctx[i - seeded] = code;
        }
    } else {
        *out_nctx = 1;
    }
}

/* Encode one self-contained block (advancing writer's persistent BookHT state if 2-axis OP_STATE is used) */
/* The exception section that ends the payload of an AURA_SF_EXCEPTIONS slot (docs/SPEC.md 4.6).
   FLOAT64: the rows whose double is not bit for bit (double)tick / 10^scale, the value every reader
   computes from the tick. INT64: the rows whose 128-bit value does not fit int64.
     uv m; if m > 0: lane of m row gaps (row = previous row + 1 + gap, starting from -1),
                     lane of m deltas (FLOAT64: bits(value) - bits(grid value); INT64: low word - tick),
                     INT64 only: lane of m high words
   The tick lane keeps the nearest tick (the previous one when there is none), so predictors stay smooth. */
static int enc_int_exceptions(BufW *out, const AuraColIn *in, int64_t off, int64_t n, const int64_t *ticks,
                              const uint8_t *nulls, int profile) {
    const int64_t *lo = (in && in->data && !in->input_is_f64 && in->hi) ? (const int64_t *)in->data + off : NULL;
    const int64_t *hi = lo ? in->hi + off : NULL;
    int64_t m = 0;
    for (int64_t k = 0; lo && k < n; k++)
        if (!(nulls && nulls[k]) && hi[k] != (lo[k] >> 63)) m++;
    bw_uv(out, (uint64_t)m);
    if (m == 0) return out->err ? -1 : 0;
    int64_t *buf = (int64_t *)malloc(sizeof(int64_t) * 3 * (size_t)m);
    if (!buf) return -1;
    int64_t *gap = buf, *dlt = buf + m, *hw = buf + 2 * m, j = 0, prev = -1;
    for (int64_t k = 0; k < n; k++) {
        if ((nulls && nulls[k]) || hi[k] == (lo[k] >> 63)) continue;
        gap[j] = k - prev - 1;
        dlt[j] = wdiff(lo[k], ticks[k]);
        hw[j] = hi[k];
        prev = k;
        j++;
    }
    int rc = (enc_lane_int(out, gap, NULL, 0, NULL, 1, m, 0, profile) == 0 &&
              enc_lane_int(out, dlt, NULL, 0, NULL, 1, m, 0, profile) == 0 &&
              enc_lane_int(out, hw, NULL, 0, NULL, 1, m, 0, profile) == 0) ? 0 : -1;
    free(buf);
    return rc;
}

static int enc_exceptions(BufW *out, const AuraSlot *sl, const AuraColIn *in, int64_t off, int64_t n,
                          const int64_t *ticks, const uint8_t *nulls, int profile) {
    if (sl->phys_kind == AURA_KIND_INT64) return enc_int_exceptions(out, in, off, n, ticks, nulls, profile);
    int64_t m = 0;
    int64_t *gap = NULL, *dlt = NULL;
    const double *d = (in && in->data && in->input_is_f64) ? (const double *)in->data + off : NULL;
    double p10 = P10D[sl->scale <= 18 ? sl->scale : 0];
    for (int64_t k = 0; d && k < n; k++) {
        double back = (double)ticks[k] / p10;
        if (!(nulls && nulls[k]) && memcmp(&back, &d[k], sizeof(double)) != 0) m++;
    }
    bw_uv(out, (uint64_t)m);
    if (m == 0) return out->err ? -1 : 0;
    gap = (int64_t *)malloc(sizeof(int64_t) * (size_t)m);
    dlt = (int64_t *)malloc(sizeof(int64_t) * (size_t)m);
    int rc = -1;
    if (gap && dlt) {
        int64_t j = 0, prev = -1;
        for (int64_t k = 0; k < n; k++) {
            double back = (double)ticks[k] / p10;
            if ((nulls && nulls[k]) || memcmp(&back, &d[k], sizeof(double)) == 0) continue;
            uint64_t a, b;
            memcpy(&a, &d[k], 8);
            memcpy(&b, &back, 8);
            gap[j] = k - prev - 1;
            dlt[j] = (int64_t)(a - b);
            prev = k;
            j++;
        }
        if (enc_lane_int(out, gap, NULL, 0, NULL, 1, m, 0, profile) == 0 &&
            enc_lane_int(out, dlt, NULL, 0, NULL, 1, m, 0, profile) == 0) rc = 0;
    }
    free(gap);
    free(dlt);
    return rc;
}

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

static int cmp_i64_asc(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return x < y ? -1 : (x > y ? 1 : 0);
}

/* Point w at the previous run (n prices at r), sorted in the group's direction; -2 without memory */
static int prev_walk_set(PrevWalk *w, const int64_t *r, int64_t n, int dir) {
    w->dir = dir;
    w->started = 0;
    w->j = 0;
    int sorted = 1;
    for (int64_t k = 1; k < n && sorted; k++) sorted = dir < 0 ? r[k] <= r[k - 1] : r[k] >= r[k - 1];
    if (sorted) {
        w->r = r;
        w->n = n;
        return 0;
    }
    if (w->tcap < n) {
        int64_t *t = (int64_t *)realloc(w->tmp, sizeof(int64_t) * (size_t)n);
        if (!t) return -2;
        w->tmp = t;
        w->tcap = n;
    }
    memcpy(w->tmp, r, sizeof(int64_t) * (size_t)n);
    qsort(w->tmp, (size_t)n, sizeof(int64_t), cmp_i64_asc);
    if (dir < 0)
        for (int64_t a = 0, b = n - 1; a < b; a++, b--) { int64_t t = w->tmp[a]; w->tmp[a] = w->tmp[b]; w->tmp[b] = t; }
    w->r = w->tmp;
    w->n = n;
    return 0;
}

/* G of mode 3 for the row after q: q's distance to the nearest previous price strictly beyond it, else 1 */
static inline int64_t prev_walk_gap(PrevWalk *w, int64_t q) {
    const int64_t *r = w->r;
    const int64_t n = w->n;
    const int down = w->dir < 0;
    int64_t j;
    if (w->started && (down ? q <= w->lastq : q >= w->lastq)) {
        j = w->j; /* q moved away from the best: the first price beyond it is not before the last one */
    } else {
        int64_t lo = 0, hi = n; /* the prices beyond q are a suffix of r */
        while (lo < hi) {
            int64_t mid = lo + (hi - lo) / 2;
            if (down ? r[mid] < q : r[mid] > q) hi = mid; else lo = mid + 1;
        }
        j = lo;
    }
    while (j < n && !(down ? r[j] < q : r[j] > q)) j++;
    w->j = j;
    w->lastq = q;
    w->started = 1;
    if (j >= n) return 1;
    return (int64_t)(down ? (uint64_t)q - (uint64_t)r[j] : (uint64_t)r[j] - (uint64_t)q);
}

/* Writer: mode 3 residuals of a block's prices px (child rows, per message the groups in order) */
static int ladder_prev_residuals(const AuraSchema *s, const int64_t *px, int64_t *const *gc, const int64_t *init_px,
                                 int64_t n_parent, int64_t *res) {
    int64_t lead[AURA_MAX_GROUPS] = {0}, prev_pos[AURA_MAX_GROUPS] = {0}, prev_cnt[AURA_MAX_GROUPS] = {0};
    uint8_t has[AURA_MAX_GROUPS] = {0};
    PrevWalk w = {0};
    int64_t pos = 0;
    for (int64_t m = 0; m < n_parent; m++) {
        for (int g = 0; g < s->num_groups; g++) {
            int64_t cnt = gc[g][m];
            if (cnt <= 0) continue;
            int dir = s->group_dirs[g];
            if (dir == 0) dir = (g == 0 && s->num_groups >= 2) ? -1 : 1;
            const int64_t *p = px + pos;
            res[pos] = has[g] ? (dir < 0 ? wdiff(lead[g], p[0]) : wdiff(p[0], lead[g])) : wdiff(p[0], init_px[g]);
            if (cnt > 1 && prev_walk_set(&w, px + prev_pos[g], prev_cnt[g], dir) < 0) { free(w.tmp); return -2; }
            for (int64_t k = 1; k < cnt; k++) {
                int64_t gap = dir < 0 ? wdiff(p[k - 1], p[k]) : wdiff(p[k], p[k - 1]);
                res[pos + k] = wdiff(gap, prev_walk_gap(&w, p[k - 1]));
            }
            lead[g] = p[0];
            has[g] = 1;
            prev_pos[g] = pos;
            prev_cnt[g] = cnt;
            pos += cnt;
        }
    }
    free(w.tmp);
    return 0;
}

/* One run of a mode 3 block: p[0] is set; the later prices from residuals r against the previous run R (in
   the group's direction, falling when `down`). A run that lists the previous run's levels again (the common
   snapshot) is R itself: with R strictly ordered, p[0] == R[0] and every residual 0, each walk lands on the
   next level of R. Otherwise a cursor walks R, moving back by binary search when a price moves back. */
static inline __attribute__((always_inline)) int prev_run(const int64_t *R, int64_t nR, int strict, const int64_t *r,
                                                         int64_t *p, int64_t cnt, const int down) {
    if (strict && cnt <= nR && p[0] == R[0]) {
        int64_t acc = 0;
        for (int64_t k = 1; k < cnt; k++) acc |= r[k];
        if (!acc) { memcpy(p + 1, R + 1, sizeof(int64_t) * (size_t)(cnt - 1)); return 1; }
    }
    int64_t j = 0; /* the first row starts the cursor at the top of R (rows usually start near its best) */
    int64_t lastq = p[0];
    int started = 1;
    for (int64_t k = 1; k < cnt; k++) {
        int64_t q = p[k - 1];
        if (k == 1) lastq = q;
        if (!started || (down ? q > lastq : q < lastq)) {
            int64_t lo = 0, hi = nR;
            while (lo < hi) {
                int64_t mid = lo + (hi - lo) / 2;
                if (down ? R[mid] < q : R[mid] > q) hi = mid; else lo = mid + 1;
            }
            j = lo;
            started = 1;
        }
        while (j < nR && (down ? R[j] >= q : R[j] <= q)) j++;
        lastq = q;
        int64_t G = j < nR ? (int64_t)(down ? (uint64_t)q - (uint64_t)R[j] : (uint64_t)R[j] - (uint64_t)q) : 1;
        int64_t step = wadd(r[k], G);
        p[k] = down ? wdiff(q, step) : wadd(q, step);
    }
    return 0;
}

/* Reader state of mode 3 across a block: per group its lead price and where its previous run is */
typedef struct {
    int64_t  lead[AURA_MAX_GROUPS], prev_pos[AURA_MAX_GROUPS], prev_cnt[AURA_MAX_GROUPS];
    uint8_t  has[AURA_MAX_GROUPS], known[AURA_MAX_GROUPS], rsorted[AURA_MAX_GROUPS], rstrict[AURA_MAX_GROUPS];
    PrevWalk w;
} PrevState;

/* The prices of one run of group g (cnt rows at px + pos) from its residuals */
static inline int prev_rebuild_run(PrevState *st, int g, int dir, const int64_t *res, int64_t *px, int64_t pos,
                                   int64_t cnt, int64_t init_px_g) {
    const int64_t *r = res + pos;
    int64_t *p = px + pos;
    p[0] = st->has[g] ? (dir < 0 ? wdiff(st->lead[g], r[0]) : wadd(st->lead[g], r[0])) : wadd(init_px_g, r[0]);
    int copied = 0;
    if (cnt > 1) {
        const int64_t *R = px + st->prev_pos[g];
        int64_t nR = st->prev_cnt[g];
        if (!st->known[g]) { /* is the previous run in the group's direction (strictly)? */
            int sorted = 1, strict = 1;
            for (int64_t k = 1; k < nR; k++) {
                int64_t a = R[k - 1], b = R[k];
                sorted &= dir < 0 ? b <= a : b >= a;
                strict &= a != b;
            }
            st->rsorted[g] = (uint8_t)sorted;
            st->rstrict[g] = (uint8_t)(sorted && strict);
        }
        int strict = st->rstrict[g];
        if (!st->rsorted[g]) {
            if (prev_walk_set(&st->w, R, nR, dir) < 0) return -2;
            R = st->w.r;
            strict = 0;
        }
        copied = dir < 0 ? prev_run(R, nR, strict, r, p, cnt, 1) : prev_run(R, nR, strict, r, p, cnt, 0);
    }
    st->known[g] = (uint8_t)copied; /* a copy of a strictly ordered run is one too */
    st->lead[g] = p[0];
    st->has[g] = 1;
    st->prev_pos[g] = pos;
    st->prev_cnt[g] = cnt;
    return 0;
}

/* Reader: the prices of a mode 3 block from its residuals (the inverse of ladder_prev_residuals) */
static int ladder_prev_prices(const AuraSchema *s, const int64_t *res, int64_t *px, int64_t *const *gc,
                              const int64_t *init_px, int64_t n_parent) {
    PrevState st;
    memset(&st, 0, sizeof(st));
    int dirs[AURA_MAX_GROUPS];
    for (int g = 0; g < s->num_groups; g++) {
        int dir = s->group_dirs[g];
        dirs[g] = dir ? dir : ((g == 0 && s->num_groups >= 2) ? -1 : 1);
    }
    int64_t pos = 0;
    for (int64_t m = 0; m < n_parent; m++) {
        for (int g = 0; g < s->num_groups; g++) {
            int64_t cnt = gc[g][m];
            if (cnt <= 0) continue;
            if (prev_rebuild_run(&st, g, dirs[g], res, px, pos, cnt, init_px[g]) < 0) { free(st.w.tmp); return -2; }
            pos += cnt;
        }
    }
    free(st.w.tmp);
    return 0;
}

static int encode_block(const AuraSchema *s, BookHT *bht,
                        const SlotHint *in_hints, SlotHint *out_hints,
                        int64_t n_parent, int64_t n_child,
                        const int64_t *const *group_counts,
                        const AuraColIn *cols, int64_t p_off, int64_t c_off,
                        BufW *out_block, int64_t *out_min_ts, int64_t *out_max_ts) {
    out_block->len = 0;
    out_block->err = 0;
    bw_uv(out_block, (uint64_t)n_parent);
    if (n_parent == 0) {
        *out_min_ts = 0; *out_max_ts = 0;
        return 0;
    }

    /* Identify special structural slots */
    int ladder_slot = -1, snap_slot = -1, n_state_cols = 0;
    int state_slots[MAX_STATE_COLS];
    int state_ord[AURA_MAX_SLOTS];
    memset(state_ord, -1, sizeof(state_ord));
    for (uint32_t i = 0; i < s->num_slots; i++) {
        const AuraSlot *sl = &s->slots[i];
        if (sl->pred_op == AURA_OP_LADDER && ladder_slot < 0) ladder_slot = (int)i;
        if (sl->slot_flags & AURA_SF_SNAP_CLEAR) snap_slot = (int)i;
        if (sl->pred_op == AURA_OP_STATE && n_state_cols < MAX_STATE_COLS) {
            state_ord[i] = n_state_cols;
            state_slots[n_state_cols++] = (int)i;
        }
    }

    int64_t max_rows = (n_parent > n_child ? n_parent : n_child) + 8;
    int64_t *col_i64[AURA_MAX_SLOTS] = {0};
    int64_t *res_buf = (int64_t *)malloc(sizeof(int64_t) * (size_t)max_rows);
    uint8_t *spc_buf = (uint8_t *)malloc((size_t)max_rows);
    uint8_t *ctx_buf = (uint8_t *)malloc((size_t)max_rows);
    int64_t *gc_local[AURA_MAX_GROUPS] = {0};
    int64_t *ladder_res = NULL, *ladder_walk = NULL;
    int64_t *lead_r0 = NULL;  /* LEAD_AUTO deciding: the first rows' mode-2 residuals (others unused) */
    int64_t *prev_res = NULL; /* LEAD_AUTO deciding: the mode-3 residuals */
    uint8_t *is_first = NULL;
    int ladder_mode = 0; /* 0: gap to the previous level minus one tick; 1: gap minus the walk prediction */
    int64_t *state_res[MAX_STATE_COLS] = {0};
    uint8_t *state_spc[MAX_STATE_COLS] = {0};
    int rc = AURA_ERR_NOMEM;
    if (!res_buf || !spc_buf || !ctx_buf) goto fail;

    /* Extract integer representations of all non-BYTES16 columns for this block */
    for (uint32_t i = 0; i < s->num_slots; i++) {
        const AuraSlot *sl = &s->slots[i];
        int64_t n = (sl->axis == 0) ? n_parent : n_child;
        int64_t off = (sl->axis == 0) ? p_off : c_off;
        if (sl->phys_kind != AURA_KIND_BYTES16 && n > 0) {
            col_i64[i] = (int64_t *)malloc(sizeof(int64_t) * (size_t)n);
            if (!col_i64[i]) goto fail;
            if (extract_col_i64(sl, &cols[i], off, n, col_i64[i]) < 0) { rc = AURA_ERR_OVERFLOW; goto fail; }
            if ((sl->slot_flags & AURA_SF_NULLABLE) && cols[i].nulls)
                null_fill(col_i64[i], cols[i].nulls + off, n, !(sl->slot_flags & AURA_SF_OMIT_WHEN_ZERO));
            if (sl->phys_kind == AURA_KIND_STR && (sl->slot_flags & AURA_SF_OMIT_WHEN_ZERO) && sl->cond_slot < i &&
                col_i64[sl->cond_slot]) {
                /* A string id on an absent row is ignored by contract (aura.h): code it as the 0 the reader
                   rebuilds there, so slots predicted from this one and a dense block see what the reader sees */
                const int64_t *cv = col_i64[sl->cond_slot];
                int64_t off_c = (s->slots[sl->cond_slot].axis == 0) ? p_off : c_off;
                const uint8_t *cn = (cols[sl->cond_slot].nulls && (s->slots[sl->cond_slot].slot_flags & AURA_SF_NULLABLE))
                                  ? (cols[sl->cond_slot].nulls + off_c) : NULL;
                for (int64_t k = 0; k < n; k++)
                    if ((cn && cn[k]) || cv[k] == 0) col_i64[i][k] = 0;
            }
        }
    }

    /* Compute min_ts / max_ts for AIX1 index: over the rows whose time is not null. A block without one
       gets min > max (INT64_MAX, INT64_MIN), which no time bound matches. */
    if (s->ts_slot >= 0 && s->ts_slot < (int)s->num_slots && col_i64[s->ts_slot]) {
        const int64_t *tv = col_i64[s->ts_slot];
        const uint8_t *tn = (cols[s->ts_slot].nulls && (s->slots[s->ts_slot].slot_flags & AURA_SF_NULLABLE))
                          ? cols[s->ts_slot].nulls + p_off : NULL;
        int64_t mn = INT64_MAX, mx = INT64_MIN;
        for (int64_t i = 0; i < n_parent; i++) {
            if (tn && tn[i]) continue;
            if (tv[i] < mn) mn = tv[i];
            if (tv[i] > mx) mx = tv[i];
        }
        *out_min_ts = mn; *out_max_ts = mx;
    } else {
        *out_min_ts = 0; *out_max_ts = 0; /* no time column: the directory carries no range */
    }

    /* Child axis header: child_rows, group count lanes, BookHT seed, initial group prices */
    int64_t init_px[AURA_MAX_GROUPS] = {0};
    if (s->num_groups > 0) {
        bw_uv(out_block, (uint64_t)n_child);
        for (int g = 0; g < s->num_groups; g++) {
            gc_local[g] = (int64_t *)malloc(sizeof(int64_t) * (size_t)n_parent);
            if (!gc_local[g]) goto fail;
            memcpy(gc_local[g], group_counts[g] + p_off, sizeof(int64_t) * (size_t)n_parent);
            if (enc_lane_int(out_block, gc_local[g], NULL, 0, NULL, 1, n_parent, 0, s->profile) < 0) goto fail;
        }
        if (n_state_cols > 0) {
            int seed_groups = (s->key_mode == AURA_KEY_GROUP_PRICE) ? s->num_groups : 1;
            if (bht_write_seed(out_block, bht, seed_groups, n_state_cols, s->profile) < 0) goto fail;
            /* Normalize BookHT at block boundary so encoder state matches decoder's bht_read_seed! */
            if (bht_compact(bht, n_state_cols) < 0) goto fail;
            if (s->key_mode == AURA_KEY_GROUP_PRICE) {
                if (s->num_groups >= 1) bht_rebuild_side_bbo(bht, 0);
                if (s->num_groups >= 2) bht_rebuild_side_bbo(bht, 1);
            }
        }
        /* Blocks decode on their own: the lead price of each group starts fresh in every block */
        memset(bht->prev_lead_px, 0, sizeof(bht->prev_lead_px));
        memset(bht->has_lead_px, 0, sizeof(bht->has_lead_px));
        if (ladder_slot >= 0 && n_child > 0) {
            /* Find each group's very first price in this block as fallback anchor when HT side is empty */
            int64_t pos = 0;
            uint8_t got_init[AURA_MAX_GROUPS] = {0};
            for (int64_t m = 0; m < n_parent; m++) {
                for (int g = 0; g < s->num_groups; g++) {
                    int64_t cnt = gc_local[g][m];
                    if (cnt > 0 && !got_init[g]) { init_px[g] = col_i64[ladder_slot][pos]; got_init[g] = 1; }
                    pos += cnt;
                }
            }
            for (int g = 0; g < s->num_groups; g++) bw_sv(out_block, init_px[g]);
        }
    }

    /* Pre-compute coupled OP_LADDER & OP_STATE residuals in one pass over messages! */
    int ladder_can_walk = s->num_groups > 0 && ladder_slot >= 0 && n_state_cols > 0 &&
                          s->key_mode == AURA_KEY_GROUP_PRICE && n_child > 0;
    /* Mode 2 (lead): prices coded without the book, so that they decode without the replay. LEAD: every block;
       LEAD_AUTO: the first block chooses it when its price residuals cost at most LADDER_LEAD_FACTOR times those
       of the better book mode, by the estimate below (later blocks keep the first block's mode, as for modes 0
       and 1). Mode 3 (PREV): mode 2 or 3, the cheaper; LEAD_AUTO prices mode 3 too and takes it when an eighth
       cheaper than mode 2 under the same rule (a hint of 3 then fixes it). A block that uses mode 2 or 3 sets its
       prefix flag (writer_write_header, after the first block with a ladder mode byte); once the header is out, a
       mode whose flag it lacks is denied, so PREV then keeps the first block's mode in every block. */
    /* Once the header is written, a mode whose prefix flag it lacks is denied (writer_write_header) */
    const uint8_t ladder_deny = (out_hints && ladder_slot >= 0) ? out_hints[ladder_slot].ladder_deny : 0;
    const int may2 = !(ladder_deny & (1u << 2)), may3 = !(ladder_deny & (1u << 3));
    int ladder_prev = ladder_can_walk && (s->slots[ladder_slot].pred_param & AURA_LADDER_PREV);
    int ladder_auto = ladder_can_walk && !ladder_prev && (s->slots[ladder_slot].pred_param & AURA_LADDER_LEAD_AUTO) &&
                      !(s->slots[ladder_slot].pred_param & AURA_LADDER_LEAD);
    int ladder_fixed = ladder_prev ? (!may3 ? 2 : !may2 ? 3 : -2) /* mode 2 or 3, whichever costs less */
                     : (ladder_can_walk && (s->slots[ladder_slot].pred_param & AURA_LADDER_LEAD)) ? 2
                     : (ladder_can_walk && in_hints && in_hints[ladder_slot].shift_ready &&
                        s->profile != AURA_PROFILE_SMALL)
                     ? (int)in_hints[ladder_slot].ladder_mode : -1;
    int ladder_lead = ladder_fixed == 2;
    if (s->num_groups > 0 && (ladder_slot >= 0 || n_state_cols > 0) && n_child > 0) {
        if (ladder_slot >= 0) {
            ladder_res = (int64_t *)malloc(sizeof(int64_t) * (size_t)n_child);
            if (!ladder_res) goto fail;
            if (ladder_can_walk && ladder_fixed < 0) {
                ladder_walk = (int64_t *)malloc(sizeof(int64_t) * (size_t)n_child);
                if (!ladder_walk) goto fail;
                if (ladder_auto && may2) { /* mode 2 priced next to the book modes */
                    lead_r0 = (int64_t *)malloc(sizeof(int64_t) * (size_t)n_child);
                    is_first = (uint8_t *)calloc((size_t)n_child, 1);
                    if (!lead_r0 || !is_first) goto fail;
                }
                if (ladder_auto && may3) { /* and mode 3 */
                    prev_res = (int64_t *)malloc(sizeof(int64_t) * (size_t)n_child);
                    if (!prev_res) goto fail;
                }
            }
        }
        for (int sc = 0; sc < n_state_cols; sc++) {
            state_res[sc] = (int64_t *)malloc(sizeof(int64_t) * (size_t)n_child);
            state_spc[sc] = (uint8_t *)calloc((size_t)n_child, 1);
            if (!state_res[sc] || !state_spc[sc]) goto fail;
        }

        int64_t pos = 0;
        for (int64_t m = 0; m < n_parent; m++) {
            int is_snap = (snap_slot >= 0 && col_i64[snap_slot][m] != 0);
            if (is_snap) bht->gen++;
            for (int g = 0; g < s->num_groups; g++) {
                int64_t cnt = gc_local[g][m];
                if (cnt <= 0) continue;
                int dir = s->group_dirs[g];
                if (dir == 0) dir = (g == 0 && s->num_groups >= 2) ? -1 : 1;

                /* 1. OP_LADDER residuals relative to live BBO (before this side's updates) */
                if (ladder_slot >= 0) {
                    const int64_t *px = col_i64[ladder_slot] + pos;
                    int64_t r0;
                    if (!ladder_lead && !ladder_prev && ladder_fixed != 3 && n_state_cols > 0 &&
                        s->key_mode == AURA_KEY_GROUP_PRICE && g < 2 && bht->has_best[g]) {
                        r0 = (g == 0) ? wdiff(bht->best_px[0], px[0]) : wdiff(px[0], bht->best_px[1]);
                    } else if (bht->has_lead_px[g]) {
                        r0 = (dir < 0) ? wdiff(bht->prev_lead_px[g], px[0]) : wdiff(px[0], bht->prev_lead_px[g]);
                    } else {
                        r0 = wdiff(px[0], init_px[g]);
                    }
                    ladder_res[pos] = r0;
                    if (lead_r0) {
                        lead_r0[pos] = bht->has_lead_px[g]
                            ? ((dir < 0) ? wdiff(bht->prev_lead_px[g], px[0]) : wdiff(px[0], bht->prev_lead_px[g]))
                            : wdiff(px[0], init_px[g]);
                        is_first[pos] = 1;
                    }
                    bht->prev_lead_px[g] = px[0];
                    bht->has_lead_px[g]  = 1;
                    if (ladder_fixed == 1) {
                        for (int64_t k = 1; k < cnt; k++) {
                            int64_t pg = (g < 2) ? bht_next_gap(bht, g, px[k - 1]) : 1;
                            int64_t gap = (dir < 0) ? wdiff(px[k - 1], px[k]) : wdiff(px[k], px[k - 1]);
                            ladder_res[pos + k] = wdiff(gap, pg);
                        }
                    } else {
                        for (int64_t k = 1; k < cnt; k++) {
                            ladder_res[pos + k] = (dir < 0)
                                ? wdiff(wdiff(px[k - 1], px[k]), 1)
                                : wdiff(wdiff(px[k], px[k - 1]), 1);
                        }
                        if (ladder_walk && !ladder_prev) {
                            ladder_walk[pos] = r0;
                            for (int64_t k = 1; k < cnt; k++) {
                                int64_t pg = (g < 2) ? bht_next_gap(bht, g, px[k - 1]) : 1;
                                ladder_walk[pos + k] = wdiff(wadd(ladder_res[pos + k], 1), pg);
                            }
                        }
                    }
                }

                /* 2. OP_STATE transitions on BookHT + live BBO update */
                if (n_state_cols > 0) {
                    uint8_t kg = (s->key_mode == AURA_KEY_GROUP_PRICE) ? (uint8_t)g : 0;
                    int key_slot = s->slots[state_slots[0]].ref_a;
                    const int64_t *keys = col_i64[key_slot] + pos;
                    for (int64_t k = 0; k < cnt; k++) {
                        BookEnt *e = bht_get_or_insert(bht, kg, keys[k]);
                        if (!e) goto fail;
                        if (is_snap) e->gen = bht->gen;
                        for (int sc = 0; sc < n_state_cols; sc++) {
                            int sidx = state_slots[sc];
                            int64_t v = col_i64[sidx][pos + k];
                            int64_t cur = e->curr[sc], prv = e->prev[sc];
                            if (v == 0) {
                                state_spc[sc][pos + k] = 1; /* Wipe */
                                state_res[sc][pos + k] = 0;
                                e->prev[sc] = cur;
                                e->curr[sc] = 0;
                            } else if (v == cur) {
                                state_spc[sc][pos + k] = 3; /* Same */
                                state_res[sc][pos + k] = 0;
                            } else if (prv != 0 && v == prv) {
                                state_spc[sc][pos + k] = 2; /* Undo */
                                state_res[sc][pos + k] = 0;
                                e->prev[sc] = cur;
                                e->curr[sc] = v;
                            } else {
                                state_spc[sc][pos + k] = 0; /* Delta */
                                state_res[sc][pos + k] = wdiff(v, cur);
                                e->prev[sc] = cur;
                                e->curr[sc] = v;
                            }
                        }
                        bht_sync_live(bht, e);
                        if (!is_snap && s->key_mode == AURA_KEY_GROUP_PRICE && g < 2)
                            bht_update_bbo(bht, g, keys[k], e->curr[0]);
                    }
                }
                pos += cnt;
            }
            if (is_snap && n_state_cols > 0)
                bht_finish_snapshot(bht, n_state_cols, s->key_mode == AURA_KEY_GROUP_PRICE, s->num_groups);
        }
    } else if (s->num_groups > 0 && n_state_cols > 0 && snap_slot >= 0 && col_i64[snap_slot]) {
        /* A block whose messages carry no levels at all can still hold snapshots, and an empty snapshot
           clears the book. Skipping it would hand stale levels to the next block's seed. */
        for (int64_t m = 0; m < n_parent; m++) {
            if (col_i64[snap_slot][m] == 0) continue;
            bht->gen++;
            bht_finish_snapshot(bht, n_state_cols, s->key_mode == AURA_KEY_GROUP_PRICE, s->num_groups);
        }
    }

    /* Prices coded without the book: ladder_res holds mode 2 (lead, then gaps), ladder_walk mode 3; under AUTO,
       prev_res holds mode 3 next to modes 0, 1 and 2; a block fixed to mode 3 by the first block's choice codes
       it in ladder_res */
    if (ladder_prev && ladder_walk &&
        ladder_prev_residuals(s, col_i64[ladder_slot], gc_local, init_px, n_parent, ladder_walk) < 0)
        goto fail;
    if (prev_res && ladder_prev_residuals(s, col_i64[ladder_slot], gc_local, init_px, n_parent, prev_res) < 0)
        goto fail;
    if (ladder_fixed == 3 && ladder_res &&
        ladder_prev_residuals(s, col_i64[ladder_slot], gc_local, init_px, n_parent, ladder_res) < 0)
        goto fail;
    if (ladder_can_walk) {
        if (ladder_fixed >= 0) {
            ladder_mode = ladder_fixed;
        } else if (ladder_prev) {
            uint64_t cost_gap = 0, cost_walk = 0;
            for (int64_t k = 0; k < n_child; k++) {
                uint64_t a = (uint64_t)(ladder_res[k] < 0 ? ~ladder_res[k] : ladder_res[k]);
                uint64_t b = (uint64_t)(ladder_walk[k] < 0 ? ~ladder_walk[k] : ladder_walk[k]);
                cost_gap  += a ? (uint64_t)(66 - __builtin_clzll(a)) : (ladder_res[k] != 0);
                cost_walk += b ? (uint64_t)(66 - __builtin_clzll(b)) : (ladder_walk[k] != 0);
            }
            ladder_mode = 2;
            if (cost_walk < cost_gap) {
                ladder_mode = 3;
                int64_t *t = ladder_res; ladder_res = ladder_walk; ladder_walk = t;
            }
        } else {
            /* Keep whichever residual set is cheaper for this block; one byte tells the reader which */
            uint64_t cost_gap = 0, cost_walk = 0;
            for (int64_t k = 0; k < n_child; k++) {
                uint64_t a = (uint64_t)(ladder_res[k] < 0 ? ~ladder_res[k] : ladder_res[k]);
                uint64_t b = (uint64_t)(ladder_walk[k] < 0 ? ~ladder_walk[k] : ladder_walk[k]);
                cost_gap  += a ? (uint64_t)(66 - __builtin_clzll(a)) : (ladder_res[k] != 0);
                cost_walk += b ? (uint64_t)(66 - __builtin_clzll(b)) : (ladder_walk[k] != 0);
            }
            uint64_t cost_lead = cost_gap;
            if (lead_r0) { /* mode 2 = mode 0 with the first rows against the lead price */
                for (int64_t k = 0; k < n_child; k++) {
                    if (!is_first[k]) continue;
                    uint64_t a = (uint64_t)(ladder_res[k] < 0 ? ~ladder_res[k] : ladder_res[k]);
                    uint64_t b = (uint64_t)(lead_r0[k] < 0 ? ~lead_r0[k] : lead_r0[k]);
                    cost_lead -= a ? (uint64_t)(66 - __builtin_clzll(a)) : (ladder_res[k] != 0);
                    cost_lead += b ? (uint64_t)(66 - __builtin_clzll(b)) : (lead_r0[k] != 0);
                }
            }
            uint64_t cost_prev = UINT64_MAX;
            if (prev_res) {
                cost_prev = 0;
                for (int64_t k = 0; k < n_child; k++) {
                    uint64_t a = (uint64_t)(prev_res[k] < 0 ? ~prev_res[k] : prev_res[k]);
                    cost_prev += a ? (uint64_t)(66 - __builtin_clzll(a)) : (prev_res[k] != 0);
                }
            }
            uint64_t cost_best = cost_walk < cost_gap ? cost_walk : cost_gap;
            /* mode 3 only when clearly cheaper than mode 2 (whose prices rebuild faster): an eighth less */
            if (prev_res && cost_prev * 8 < cost_lead * 7 &&
                (double)cost_prev <= LADDER_LEAD_FACTOR * (double)cost_best) {
                ladder_mode = 3;
                memcpy(ladder_res, prev_res, sizeof(int64_t) * (size_t)n_child);
            } else if (lead_r0 && (double)cost_lead <= LADDER_LEAD_FACTOR * (double)cost_best) {
                ladder_mode = 2;
                for (int64_t k = 0; k < n_child; k++)
                    if (is_first[k]) ladder_res[k] = lead_r0[k];
            } else if (cost_walk < cost_gap) {
                ladder_mode = 1;
                int64_t *t = ladder_res; ladder_res = ladder_walk; ladder_walk = t;
            }
            if (out_hints && !out_hints[ladder_slot].shift_ready) {
                out_hints[ladder_slot].ladder_mode = (uint8_t)ladder_mode;
                out_hints[ladder_slot].shift_ready = 1;
            }
        }
        bw_u8(out_block, (uint8_t)ladder_mode);
        if (out_hints) out_hints[ladder_slot].ladder_used |= (uint8_t)(1u << ladder_mode);
    }

    /* Write scalar seeds + per-block slot flags.
       An OMIT_WHEN_ZERO slot stores one flag byte per block: bit 0 = values are stored minus one (SHIFT_M1 holds
       on every present row), bit 1 = dense, i.e. this block breaks the "zero and not null wherever the condition
       is zero" rule, so every row is stored. The rule is a property of the data, checked here for every block. */
    uint8_t shift_active[AURA_MAX_SLOTS] = {0}, omit_dense[AURA_MAX_SLOTS] = {0};
    int8_t  ref_shift[AURA_MAX_SLOTS] = {0}; /* per-block decimal shift of the references */
    uint8_t fexpr_k[AURA_MAX_SLOTS] = {0};   /* per-block FLOAT_EXPR expression */
    for (uint32_t i = 0; i < s->num_slots; i++) {
        const AuraSlot *sl = &s->slots[i];
        int64_t n = (sl->axis == 0) ? n_parent : n_child;
        if (sl->phys_kind == AURA_KIND_BYTES16 || n == 0) continue;

        if ((sl->slot_flags & AURA_SF_OMIT_WHEN_ZERO) && sl->cond_slot < i && col_i64[sl->cond_slot]) {
            const int64_t *cv = col_i64[sl->cond_slot];
            int64_t off_c = (s->slots[sl->cond_slot].axis == 0) ? p_off : c_off;
            const uint8_t *cn = (cols[sl->cond_slot].nulls && (s->slots[sl->cond_slot].slot_flags & AURA_SF_NULLABLE))
                              ? (cols[sl->cond_slot].nulls + off_c) : NULL;
            const uint8_t *xn = (cols[i].nulls && (sl->slot_flags & AURA_SF_NULLABLE))
                              ? (cols[i].nulls + ((sl->axis == 0) ? p_off : c_off)) : NULL;
            int dense = 0, shift = (sl->slot_flags & AURA_SF_SHIFT_M1) != 0;
            /* (string ids on absent rows were set to 0 above, so only a null there makes a string block dense) */
            for (int64_t k = 0; k < n; k++) {
                if (((cn && cn[k]) || cv[k] == 0) && (col_i64[i][k] != 0 || (xn && xn[k]))) { dense = 1; break; }
            }
            if (dense) shift = 0;
            for (int64_t k = 0; shift && k < n; k++) {
                if ((!cn || !cn[k]) && cv[k] != 0 && col_i64[i][k] < 1) shift = 0;
            }
            shift_active[i] = (uint8_t)shift;
            omit_dense[i]   = (uint8_t)dense;
            bw_u8(out_block, (uint8_t)(shift | (dense << 1)));
        }

        uint8_t op = sl->pred_op;
        if (op == AURA_OP_STEP || op == AURA_OP_SIGNED_STEP || op == AURA_OP_DIFF_PREV || op == AURA_OP_DELTA_DIFF) {
            bw_sv(out_block, col_i64[i][0]);
        } else if (op == AURA_OP_FLIP) {
            bw_u8(out_block, (uint8_t)(col_i64[i][0] != 0));
        } else if (op == AURA_OP_GRID) {
            bw_sv(out_block, col_i64[i][0]);
            if (n >= 2) bw_sv(out_block, col_i64[i][1]);
        }
        if (op_has_ref_shift(op)) {
            int shift0 = (op == AURA_OP_PRODUCT)
                ? (int)s->slots[sl->ref_a].scale + (int)s->slots[sl->ref_b].scale - (int)sl->scale : 0;
            const int64_t *vb = sl->ref_b != 0xFF ? col_i64[sl->ref_b] : NULL;
            if (in_hints && in_hints[i].shift_ready && s->profile != AURA_PROFILE_SMALL &&
                check_ref_shift(op, shift0, in_hints[i].ref_shift, col_i64[i], col_i64[sl->ref_a], vb, n)) {
                ref_shift[i] = in_hints[i].ref_shift;
            } else {
                ref_shift[i] = (int8_t)choose_ref_shift(op, shift0, col_i64[i], col_i64[sl->ref_a], vb, n);
                if (out_hints && !out_hints[i].shift_ready) {
                    out_hints[i].ref_shift   = ref_shift[i];
                    out_hints[i].shift_ready = 1;
                }
            }
            bw_sv(out_block, ref_shift[i]);
        }
        if (op == AURA_OP_FLOAT_EXPR) {
            uint8_t e = sl->pred_param < FEXPR_KERNELS ? sl->pred_param : 0;
            if (e >= 4 && sl->ref_b == 0xFF) e = 0; /* a two-column expression needs ref_b */
            fexpr_k[i] = e;
            bw_u8(out_block, e);
        }
    }

    /* Encode each slot lane in order */
    for (uint32_t i = 0; i < s->num_slots; i++) {
        const AuraSlot *sl = &s->slots[i];
        int64_t n   = (sl->axis == 0) ? n_parent : n_child;
        int64_t off = (sl->axis == 0) ? p_off : c_off;
        /* A null mask is honoured only on slots declared NULLABLE (the decoder has no null lane otherwise) */
        const uint8_t *in_nulls = (cols[i].nulls && (sl->slot_flags & AURA_SF_NULLABLE)) ? (cols[i].nulls + off) : NULL;

        if (sl->phys_kind == AURA_KIND_BYTES16) {
            BufW b16w = {0};
            if (in_nulls && (sl->slot_flags & AURA_SF_NULLABLE)) {
                bw_u8(&b16w, 1); /* has nulllane */
                for (int64_t k = 0; k < n; k++) res_buf[k] = in_nulls[k] ? 1 : 0;
                if (enc_lane_int(&b16w, res_buf, NULL, 0, NULL, 1, n, 0, s->profile) < 0) { free(b16w.data); goto fail; }
            } else if (sl->slot_flags & AURA_SF_NULLABLE) {
                bw_u8(&b16w, 0);
            }
            const uint8_t *src16 = (const uint8_t *)cols[i].data + 16 * off;
            if (enc_lane_bytes16(&b16w, src16, n) < 0) { free(b16w.data); goto fail; }
            bw_uv(out_block, (uint64_t)b16w.len);
            bw_bytes(out_block, b16w.data, b16w.len);
            free(b16w.data);
            continue;
        }

        const SlotHint *ih = in_hints ? &in_hints[i] : NULL;
        SlotHint *oh = out_hints ? &out_hints[i] : NULL;
        int nctx = 1;
        build_slot_ctx(s, i, n_parent, n_child, col_i64, gc_local, snap_slot, ctx_buf, &nctx);

        if ((int)i == ladder_slot && ladder_res) {
            if (enc_lane_hinted(out_block, ladder_res, NULL, 0, nctx > 1 ? ctx_buf : NULL, nctx, n, 0, s->profile,
                                ih, oh) < 0) goto fail;
            continue;
        }
        if (state_ord[i] >= 0) {
            int sc = state_ord[i];
            if (enc_lane_hinted(out_block, state_res[sc], state_spc[sc], 3, nctx > 1 ? ctx_buf : NULL, nctx, n, 1,
                                s->profile, ih, oh) < 0) goto fail;
            continue;
        }

        /* Handle OMIT_WHEN_ZERO filtering */
        if ((sl->slot_flags & AURA_SF_OMIT_WHEN_ZERO) && sl->cond_slot < i && col_i64[sl->cond_slot]) {
            const int64_t *cv = col_i64[sl->cond_slot];
            int64_t off_c = (s->slots[sl->cond_slot].axis == 0) ? p_off : c_off;
            const uint8_t *cn = (cols[sl->cond_slot].nulls && (s->slots[sl->cond_slot].slot_flags & AURA_SF_NULLABLE))
                              ? (cols[sl->cond_slot].nulls + off_c) : NULL;
            const int64_t *xv = col_i64[i];
            int64_t act = 0;
            int has_null = 0;
            for (int64_t k = 0; k < n; k++) {
                if (!omit_dense[i] && ((cn && cn[k]) || cv[k] == 0)) continue;
                if (in_nulls && in_nulls[k]) {
                    spc_buf[act] = 1;
                    res_buf[act] = 0;
                    has_null = 1;
                } else {
                    spc_buf[act] = 0;
                    int64_t val = xv[k];
                    if (sl->pred_op == AURA_OP_DIFF && sl->ref_a < i && col_i64[sl->ref_a])
                        val = wdiff(val, scale10(col_i64[sl->ref_a][k], ref_shift[i]));
                    else if (shift_active[i])
                        val -= 1;
                    res_buf[act] = val;
                }
                act++;
            }
            if (enc_lane_hinted(out_block, res_buf, has_null ? spc_buf : NULL, has_null ? 1 : 0,
                                NULL, 1, act, 1, s->profile, ih, oh) < 0) goto fail;
            continue;
        }

        /* Standard causal predictors */
        const int64_t *xv = col_i64[i];
        int64_t lane_n = n;
        int has_null = 0;
        uint8_t op = sl->pred_op;

        if (slot_null_lane(sl)) {
            for (int64_t k = 0; k < n; k++) res_buf[k] = (in_nulls && in_nulls[k]) ? 1 : 0;
            if (enc_lane_int(out_block, res_buf, NULL, 0, NULL, 1, n, 0, s->profile) < 0) goto fail;
        }

        if (op == AURA_OP_RAW) {
            if (!in_nulls) {
                memcpy(res_buf, xv, sizeof(int64_t) * (size_t)n);
            } else {
                for (int64_t k = 0; k < n; k++) {
                    if (in_nulls[k]) { spc_buf[k] = 1; res_buf[k] = 0; has_null = 1; }
                    else { spc_buf[k] = 0; res_buf[k] = xv[k]; }
                }
            }
        } else if (op == AURA_OP_STEP) {
            lane_n = n > 0 ? n - 1 : 0;
            for (int64_t k = 1; k < n; k++) res_buf[k - 1] = wdiff(xv[k], xv[k - 1]);
        } else if (op == AURA_OP_GRID) {
            lane_n = n > 2 ? n - 2 : 0;
            for (int64_t k = 2; k < n; k++)
                res_buf[k - 2] = wdiff(wdiff(xv[k], xv[k - 1]), wdiff(xv[k - 1], xv[k - 2]));
        } else if (op == AURA_OP_SIGNED_STEP) {
            lane_n = n > 0 ? n - 1 : 0;
            const int64_t *sd = col_i64[sl->ref_a];
            for (int64_t k = 1; k < n; k++) {
                int64_t d = wdiff(xv[k], xv[k - 1]);
                res_buf[k - 1] = sd[k] ? (int64_t)(0ULL - (uint64_t)d) : d;
            }
        } else if (op == AURA_OP_FLIP) {
            lane_n = n > 0 ? n - 1 : 0;
            for (int64_t k = 1; k < n; k++) res_buf[k - 1] = (xv[k] != 0) ^ (xv[k - 1] != 0);
        } else if (op == AURA_OP_DIFF) {
            const int64_t *va = col_i64[sl->ref_a];
            if (!in_nulls && ref_shift[i] == 0) {
                for (int64_t k = 0; k < n; k++) res_buf[k] = wdiff(xv[k], va[k]);
            } else {
                int ks = ref_shift[i];
                for (int64_t k = 0; k < n; k++) {
                    if (in_nulls && in_nulls[k]) { spc_buf[k] = 1; res_buf[k] = 0; has_null = 1; }
                    else { spc_buf[k] = 0; res_buf[k] = wdiff(xv[k], scale10(va[k], ks)); }
                }
            }
        } else if (op == AURA_OP_DIFF_PREV) {
            lane_n = n > 0 ? n - 1 : 0;
            const int64_t *va = col_i64[sl->ref_a];
            if (ref_shift[i] == 0) {
                for (int64_t k = 1; k < n; k++) res_buf[k - 1] = wdiff(xv[k], va[k - 1]);
            } else {
                int ks = ref_shift[i];
                for (int64_t k = 1; k < n; k++) res_buf[k - 1] = wdiff(xv[k], scale10(va[k - 1], ks));
            }
        } else if (op == AURA_OP_CLAMP_HI) {
            const int64_t *va = col_i64[sl->ref_a], *vb = col_i64[sl->ref_b];
            if (ref_shift[i] == 0) {
                for (int64_t k = 0; k < n; k++) res_buf[k] = wdiff(xv[k], va[k] > vb[k] ? va[k] : vb[k]);
            } else {
                int ks = ref_shift[i];
                for (int64_t k = 0; k < n; k++) res_buf[k] = wdiff(xv[k], scale10(va[k] > vb[k] ? va[k] : vb[k], ks));
            }
        } else if (op == AURA_OP_CLAMP_LO) {
            const int64_t *va = col_i64[sl->ref_a], *vb = col_i64[sl->ref_b];
            if (ref_shift[i] == 0) {
                for (int64_t k = 0; k < n; k++) res_buf[k] = wdiff(va[k] < vb[k] ? va[k] : vb[k], xv[k]);
            } else {
                int ks = ref_shift[i];
                for (int64_t k = 0; k < n; k++) res_buf[k] = wdiff(scale10(va[k] < vb[k] ? va[k] : vb[k], ks), xv[k]);
            }
        } else if (op == AURA_OP_PRODUCT) {
            const int64_t *va = col_i64[sl->ref_a], *vb = col_i64[sl->ref_b];
            int eff_shift = (int)s->slots[sl->ref_a].scale + (int)s->slots[sl->ref_b].scale - (int)sl->scale - ref_shift[i];
            for (int64_t k = 0; k < n; k++)
                res_buf[k] = wdiff(xv[k], eval_product_pred(va[k], vb[k], eff_shift));
        } else if (op == AURA_OP_KEY_STEP || op == AURA_OP_KEY_STATE) {
            memset(spc_buf, 0, (size_t)n);
            if (key_residuals(op, xv, col_i64[sl->ref_a], n, res_buf, spc_buf) < 0) goto fail;
        } else if (op == AURA_OP_DELTA_DIFF) {
            lane_n = n > 0 ? n - 1 : 0;
            const int64_t *va = col_i64[sl->ref_a];
            int ks = ref_shift[i];
            if (ks == 0) {
                for (int64_t k = 1; k < n; k++) res_buf[k - 1] = wdiff(wdiff(xv[k], xv[k - 1]), wdiff(va[k], va[k - 1]));
            } else {
                for (int64_t k = 1; k < n; k++)
                    res_buf[k - 1] = wdiff(wdiff(xv[k], xv[k - 1]), wdiff(scale10(va[k], ks), scale10(va[k - 1], ks)));
            }
        } else if (op == AURA_OP_FLOAT_EXPR) {
            const AuraSlot *sa = &s->slots[sl->ref_a], *sb = sl->ref_b != 0xFF ? &s->slots[sl->ref_b] : NULL;
            const int64_t *va = col_i64[sl->ref_a], *vb = sb ? col_i64[sl->ref_b] : NULL;
            for (int64_t k = 0; k < n; k++)
                res_buf[k] = wdiff(fexpr_ord(sl, xv[k]), fexpr_row(sl, fexpr_k[i], sa, va, sb, vb, k));
        }

        int allow_cp = 1; /* the lane coder keeps copy symbols only where they are cheaper */
        const uint8_t *lane_spc = has_null ? spc_buf : NULL;
        int lane_nsp = has_null ? 1 : 0;
        if (op == AURA_OP_KEY_STATE) { lane_spc = spc_buf; lane_nsp = 3; } /* wipe, undo, same (as STATE) */
        if (enc_lane_hinted(out_block, res_buf, lane_spc, lane_nsp,
                            nctx > 1 ? ctx_buf : NULL, nctx, lane_n, allow_cp, s->profile, ih, oh) < 0) goto fail;
        if ((sl->slot_flags & AURA_SF_EXCEPTIONS) &&
            enc_exceptions(out_block, sl, &cols[i], off, n, xv, in_nulls, s->profile) < 0) goto fail;
    }

    rc = out_block->err ? out_block->err : AURA_OK;

fail:
    for (uint32_t i = 0; i < s->num_slots; i++) free(col_i64[i]);
    for (int g = 0; g < AURA_MAX_GROUPS; g++) free(gc_local[g]);
    free(ladder_res);
    free(ladder_walk);
    free(lead_r0);
    free(prev_res);
    free(is_first);
    for (int sc = 0; sc < MAX_STATE_COLS; sc++) { free(state_res[sc]); free(state_spc[sc]); }
    free(res_buf); free(spc_buf); free(ctx_buf);
    return rc;
}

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
    /* aura_file_read_wide: level slot i goes to wide_out[i][column][message] (NULL: not wanted) */
    int32_t   wide_cols[2];
    void    **wide_out[AURA_MAX_SLOTS];
    uint8_t **wide_absent[AURA_MAX_SLOTS];
    uint8_t   wide_f64[AURA_MAX_SLOTS];
} DepthSink;

/* One block of level slot values x (block order: per message, the bids then the asks) as one column per
   level: level k of group g of message m goes to column (g ? cols[0] : 0) + k at row row0 + m, and the
   columns of levels a message lacks get `empty` (and absent 1). Done 64 messages at a time, so the
   reads of x stay in L1 and every column is written in runs. */
static int wide_scatter(const uint64_t *x, int64_t n_parent, int64_t n_child, int64_t *const *gc,
                        const int32_t cols[2], void *const *out, uint8_t *const *absent, int64_t row0,
                        uint64_t empty) {
    enum { CH = 64 };
    int64_t pos = 0;
    for (int64_t m0 = 0; m0 < n_parent; m0 += CH) {
        int64_t nm = n_parent - m0 < CH ? n_parent - m0 : CH;
        int64_t start[2][CH], cnt[2][CH];
        for (int64_t j = 0; j < nm; j++) {
            for (int g = 0; g < 2; g++) {
                int64_t c = gc[g][m0 + j];
                if (c < 0 || c > cols[g] || c > n_child - pos) return AURA_ERR_CORRUPT;
                start[g][j] = pos;
                cnt[g][j] = c;
                pos += c;
            }
        }
        for (int g = 0; g < 2; g++) {
            for (int32_t k = 0; k < cols[g]; k++) {
                int32_t col = (g ? cols[0] : 0) + k;
                if (!out[col]) continue;
                uint64_t *dst = (uint64_t *)out[col] + row0 + m0;
                uint8_t *ab = (absent && absent[col]) ? absent[col] + row0 + m0 : NULL;
                for (int64_t j = 0; j < nm; j++) {
                    int have = k < cnt[g][j];
                    dst[j] = have ? x[start[g][j] + k] : empty;
                    if (ab) ab[j] = (uint8_t)!have;
                }
            }
        }
    }
    return pos == n_child ? AURA_OK : AURA_ERR_CORRUPT;
}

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
    int64_t  *col_buf[AURA_MAX_SLOTS];
    int64_t   col_cap[AURA_MAX_SLOTS];
    uint8_t  *null_buf[AURA_MAX_SLOTS];
    int64_t   null_cap[AURA_MAX_SLOTS];
    int64_t  *exc_buf[AURA_MAX_SLOTS]; /* exceptions of the block being decoded: rows, then deltas */
    int64_t   exc_cap[AURA_MAX_SLOTS];
    int64_t   exc_n[AURA_MAX_SLOTS];
    int64_t  *slot_bytes; /* when set: add the stored size of every skipped slot ([num_slots] = block overhead) */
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

static void ws_free(WorkerScratch *ws) {
    if (!ws) return;
    bht_free(&ws->bht);
    free(ws->sym_buf); free(ws->csym_buf);
    free(ws->res_buf); free(ws->spc_buf); free(ws->ctx_buf);
    free(ws->ladder_res);
    for (int sc = 0; sc < MAX_STATE_COLS; sc++) { free(ws->state_res[sc]); free(ws->state_spc[sc]); }
    for (int g = 0; g < AURA_MAX_GROUPS; g++) free(ws->gc_buf[g]);
    for (int i = 0; i < AURA_MAX_SLOTS; i++) { free(ws->col_buf[i]); free(ws->null_buf[i]); free(ws->exc_buf[i]); }
    free(ws->snap_buf);
    free(ws->seed_buf);
    free(ws->dense_buf);
    free(ws->grp_buf);
    free(ws->occ_buf);
    free(ws->flat_buf);
}

static int ws_ensure_rows(WorkerScratch *ws, int64_t need) {
    if (need < 65568) need = 65568;
    if (ws->row_cap < need) {
        int64_t *nr = (int64_t *)realloc(ws->res_buf, sizeof(int64_t) * (size_t)need);
        uint8_t *ns = (uint8_t *)realloc(ws->spc_buf, (size_t)need);
        uint8_t *nc = (uint8_t *)realloc(ws->ctx_buf, (size_t)need);
        if (!nr || !ns || !nc) {
            if (nr) ws->res_buf = nr;
            if (ns) ws->spc_buf = ns;
            if (nc) ws->ctx_buf = nc;
            return -1;
        }
        ws->res_buf = nr; ws->spc_buf = ns; ws->ctx_buf = nc;
        ws->row_cap = need;
    }
    int64_t s_need = need + IL_W;
    if (ws->sym_cap < s_need) {
        uint16_t *ns  = (uint16_t *)realloc(ws->sym_buf, sizeof(uint16_t) * (size_t)s_need);
        uint16_t *ncs = (uint16_t *)realloc(ws->csym_buf, sizeof(uint16_t) * (size_t)s_need);
        if (!ns || !ncs) {
            if (ns) ws->sym_buf = ns;
            if (ncs) ws->csym_buf = ncs;
            return -1;
        }
        ws->sym_buf = ns; ws->csym_buf = ncs;
        ws->sym_cap = s_need;
    }
    return 0;
}

static int64_t *ws_get_col(WorkerScratch *ws, uint32_t slot, int64_t n) {
    int64_t need = n < 65536 ? 65536 : n;
    if (ws->col_cap[slot] < need) {
        int64_t *p = (int64_t *)realloc(ws->col_buf[slot], sizeof(int64_t) * (size_t)need);
        if (!p) return NULL;
        ws->col_buf[slot] = p;
        ws->col_cap[slot] = need;
    }
    return ws->col_buf[slot];
}

static uint8_t *ws_get_null(WorkerScratch *ws, uint32_t slot, int64_t n) {
    int64_t need = n < 65536 ? 65536 : n;
    if (ws->null_cap[slot] < need) {
        uint8_t *p = (uint8_t *)realloc(ws->null_buf[slot], (size_t)need);
        if (!p) return NULL;
        ws->null_buf[slot] = p;
        ws->null_cap[slot] = need;
    }
    memset(ws->null_buf[slot], 0, (size_t)(n ? n : 1));
    return ws->null_buf[slot];
}

#define DEC_LANE(r_ptr, vals, spc, nsp, ctxp, nct, len, pconst) \
    dec_lane_int_ex((r_ptr), (vals), (spc), (nsp), (ctxp), (nct), (len), (pconst), \
                    ws->sym_buf, ws->sym_cap, ws->csym_buf, ws->sym_cap)

/* Exception section of slot i (enc_exceptions): rows are checked to rise, stay inside the block and avoid
   null rows; they are kept in ws until the slot is emitted. skip_only: validate the count and step over. */
static int dec_exceptions(BufR *r, WorkerScratch *ws, uint32_t i, int64_t n, const uint8_t *nulls, int skip_only,
                          int wide) {
    uint64_t m = br_uv(r);
    if (r->err || m > (uint64_t)n) return -1;
    ws->exc_n[i] = 0;
    if (m == 0) return 0;
    int lanes = wide ? 3 : 2;
    if (skip_only) {
        for (int l = 0; l < lanes; l++) if (skip_lane(r) < 0) return -1;
        return 0;
    }
    if (ws->exc_cap[i] < lanes * (int64_t)m) {
        int64_t *p = (int64_t *)realloc(ws->exc_buf[i], sizeof(int64_t) * (size_t)lanes * (size_t)m);
        if (!p) return -2;
        ws->exc_buf[i] = p;
        ws->exc_cap[i] = lanes * (int64_t)m;
    }
    int64_t *rows = ws->exc_buf[i], *dlt = rows + m;
    if (DEC_LANE(r, rows, NULL, 0, NULL, 1, (int64_t)m, NULL) < 0) return -1;
    if (DEC_LANE(r, dlt, NULL, 0, NULL, 1, (int64_t)m, NULL) < 0) return -1;
    if (wide && DEC_LANE(r, dlt + m, NULL, 0, NULL, 1, (int64_t)m, NULL) < 0) return -1;
    int64_t prev = -1;
    for (uint64_t j = 0; j < m; j++) {
        if (rows[j] < 0 || rows[j] >= n - 1 - prev) return -1;
        prev += 1 + rows[j];
        rows[j] = prev;
        if (nulls && nulls[prev]) return -1;
    }
    ws->exc_n[i] = (int64_t)m;
    return 0;
}

/* INT64 slot: the exception rows hold hi:(tick + delta). Read as doubles they are converted; read as int64
   the high words go to o->hi (every row gets one), and without o->hi a value beyond int64 is an error. */
static int apply_int_exceptions(const WorkerScratch *ws, uint32_t i, const int64_t *ticks, uint8_t scale,
                                const AuraColOut *o, int64_t off, int64_t n) {
    int64_t m = ws->exc_n[i];
    const int64_t *rows = ws->exc_buf[i], *dlt = rows + m, *hw = dlt + m;
    if (o->out_is_f64 & OUT_F64_BITS) {
        double *dst = (double *)o->data + off, p10 = P10D[scale <= 18 ? scale : 0];
        for (int64_t j = 0; j < m; j++) {
            uint64_t lo = (uint64_t)ticks[rows[j]] + (uint64_t)dlt[j];
            dst[rows[j]] = (ldexp((double)hw[j], 64) + (double)lo) / p10;
        }
        return AURA_OK;
    }
    int64_t *dst = (int64_t *)o->data + off;
    if (o->hi)
        for (int64_t k = 0; k < n; k++) o->hi[off + k] = dst[k] >> 63;
    for (int64_t j = 0; j < m; j++) {
        int64_t lo = wadd(ticks[rows[j]], dlt[j]);
        if (!o->hi && hw[j] != (lo >> 63)) return AURA_ERR_OVERFLOW;
        dst[rows[j]] = lo;
        if (o->hi) o->hi[off + rows[j]] = hw[j];
    }
    return AURA_OK;
}

/* Overwrite the exception rows of an emitted double column: grid value of the tick plus the stored delta */
static void apply_exceptions(const WorkerScratch *ws, uint32_t i, const int64_t *ticks, uint8_t scale,
                             double *dst) {
    int64_t m = ws->exc_n[i];
    const int64_t *rows = ws->exc_buf[i], *dlt = rows + m;
    double p10 = P10D[scale <= 18 ? scale : 0];
    for (int64_t j = 0; j < m; j++) {
        double g = (double)ticks[rows[j]] / p10;
        uint64_t u;
        memcpy(&u, &g, 8);
        u += (uint64_t)dlt[j];
        memcpy(&dst[rows[j]], &u, 8);
    }
}

/* The book seed of 7.4, checked as bht_read_seed checks it, into ws->seed_buf (keys and values per group) */
static int seed_parse(BufR *r, WorkerScratch *ws, int n_groups, int n_state_cols, int64_t child_before) {
    uint64_t total = 0;
    int64_t used = 0;
    for (int g = 0; g < n_groups; g++) {
        uint64_t cnt = br_uv(r);
        if (r->err || cnt > (1ULL << 24)) return -1;
        total += cnt;
        if (child_before < 0 || total > (uint64_t)child_before) return -1;
        ws->seed_off[g] = used;
        ws->seed_cnt[g] = (int64_t)cnt;
        if (cnt == 0) continue;
        int64_t need = used + (int64_t)cnt * (1 + n_state_cols);
        if (ws->seed_cap < need) {
            int64_t ncap = need < 4096 ? 4096 : need + need / 2;
            int64_t *nb = (int64_t *)realloc(ws->seed_buf, sizeof(int64_t) * (size_t)ncap);
            if (!nb) return -2;
            ws->seed_buf = nb;
            ws->seed_cap = ncap;
        }
        int64_t *keys = ws->seed_buf + used;
        keys[0] = br_sv(r);
        if (r->err) return -1;
        if (cnt > 1) {
            if (dec_lane_int(r, keys + 1, NULL, 0, NULL, 1, (int64_t)cnt - 1, NULL) < 0) return -1;
            for (uint64_t j = 1; j < cnt; j++) keys[j] = wadd(keys[j - 1], wadd(keys[j], 1));
        } else if (skip_lane(r) < 0) {
            return -1;
        }
        for (int sc = 0; sc < n_state_cols; sc++)
            if (dec_lane_int(r, keys + (size_t)cnt * (1 + sc), NULL, 0, NULL, 1, (int64_t)cnt, NULL) < 0) return -1;
        used = need;
    }
    return 0;
}

/* A parsed seed into the BookHT, as bht_read_seed loads it */
static int seed_to_bht(const WorkerScratch *ws, BookHT *b, int n_groups, int n_state_cols) {
    bht_reset(b);
    for (int g = 0; g < n_groups; g++) {
        int64_t cnt = ws->seed_cnt[g];
        if (cnt == 0) continue;
        const int64_t *keys = ws->seed_buf + ws->seed_off[g];
        for (int64_t j = 0; j < cnt; j++) {
            BookEnt *e = bht_get_or_insert(b, (uint8_t)g, keys[j]);
            if (!e) return -1;
            for (int sc = 0; sc < n_state_cols; sc++) {
                e->curr[sc] = keys[cnt * (1 + sc) + j];
                e->prev[sc] = 0;
            }
            bht_sync_live(b, e);
        }
        if (g < 2) bht_rebuild_side_bbo(b, g);
    }
    return 0;
}

/* STATE replay (7.2, 7.3) of a block without snapshot messages into direct-indexed arrays: entry (g, key) is
   index g * span + key - lo of one array per state column for `curr` and one for `prev`, so there is no
   hashing and no table to grow, and the rows go by in one loop (each row's group from a byte per row, built
   without a branch per group run). Used when the keys of the block and its seed span a narrow range (the
   work to clear the arrays stays proportional to the rows); otherwise the caller replays with the BookHT. A
   block with snapshots also goes to the BookHT, which keeps the list of resting levels that clearing needs.
   Returns 1 when done, 0 when the block does not qualify, -2 when out of memory. */
/* How wide (in ticks) the flat-array books of dense_replay and flat_replay may get before a block replays with
   the BookHT. A window costs its bytes to clear (and in flat_replay to copy when it grows): per tick and group
   two 8-byte values per state column, a 4-byte generation stamp in a block with snapshot messages and a bit of
   the resting bitmap. The limits are bytes, set by the hardware and the block's rows, not by any data:
   - FLAT_ROW_BYTES per row of the block and its seed: 128 bytes are four 32-byte (AVX2-wide) stores, about 4
     cycles on a core that stores 32 bytes per cycle (Zen 3, Skylake), against the 40 or more cycles a row costs
     in the BookHT, so clearing the window never costs more than the rows it saves;
   - at least FLAT_L2_BYTES whatever the rows: a window the size of the per-core L2 cache (512 KiB on Zen 3; 256
     KiB to 2 MiB on current x86-64 and arm64 cores) clears at L2 speed, about 16,000 cycles a block;
   - at most FLAT_L3_BYTES, the shared last-level cache of the target CPU (32 MiB on the Ryzen 7 5800X): past it
     a level not touched lately is a DRAM miss and the BookHT, whose memory follows the levels in use and not
     the price range, does better. It also caps what a hostile file can make a worker allocate. */
#define FLAT_ROW_BYTES 128
#define FLAT_L2_BYTES  (512LL << 10)
#define FLAT_L3_BYTES  (32LL << 20)
static int64_t flat_max_span(int ng, int n_state_cols, int stamps, int64_t rows) {
    int64_t bits = (int64_t)ng * (128 * n_state_cols + 32 * stamps + 1); /* per tick of the window */
    int64_t budget = rows < FLAT_L3_BYTES / FLAT_ROW_BYTES ? rows * FLAT_ROW_BYTES : FLAT_L3_BYTES;
    if (budget < FLAT_L2_BYTES) budget = FLAT_L2_BYTES;
    return budget * 8 / bits;
}

/* The highest set bit below k (-1 if none) and the lowest set bit above k (sp if none) of a level bitmap */
static inline int64_t occ_prev(const uint64_t *bm, int64_t k) {
    int64_t w = k >> 6;
    uint64_t m = bm[w] & ((1ULL << (k & 63)) - 1);
    while (!m) {
        if (w == 0) return -1;
        m = bm[--w];
    }
    return (w << 6) + 63 - __builtin_clzll(m);
}
static inline int64_t occ_next(const uint64_t *bm, int64_t k, int64_t sp) {
    int64_t k1 = k + 1, nw = (sp + 63) >> 6;
    if (k1 >= sp) return sp;
    int64_t w = k1 >> 6;
    uint64_t m = bm[w] & (~0ULL << (k1 & 63));
    while (!m) {
        if (++w >= nw) return sp;
        m = bm[w];
    }
    return (w << 6) + __builtin_ctzll(m);
}

static int dense_replay(const AuraSchema *s, WorkerScratch *ws, int64_t n_parent, int64_t n_child,
                        int64_t *const *gc, const int64_t *keys, int n_state_cols, int64_t *const *sres,
                        uint8_t *const *sspc, int64_t *const *sout,
                        const DepthSink *view, int64_t p_row0, double p10_px, double p10_qt) {
    const int ng = s->num_groups;
    if (n_child <= 0 || n_state_cols < 1) return 0;
    int64_t lo = keys[0], hi = keys[0];
    for (int64_t i = 1; i < n_child; i++) {
        lo = keys[i] < lo ? keys[i] : lo;
        hi = keys[i] > hi ? keys[i] : hi;
    }
    int64_t seed_total = 0;
    for (int g = 0; g < ng; g++) {
        const int64_t *sk = ws->seed_buf + ws->seed_off[g];
        for (int64_t j = 0; j < ws->seed_cnt[g]; j++) {
            lo = sk[j] < lo ? sk[j] : lo;
            hi = sk[j] > hi ? sk[j] : hi;
        }
        seed_total += ws->seed_cnt[g];
    }
    uint64_t span = (uint64_t)hi - (uint64_t)lo + 1; /* exact: lo <= hi */
    if (span == 0 || span > (uint64_t)flat_max_span(ng, n_state_cols, 0, n_child + seed_total)) return 0;
    const int64_t sp = (int64_t)span, len = sp * ng; /* one column's entries of all groups */
    int64_t need = len * 2 * n_state_cols;
    if (ws->dense_cap < need) {
        int64_t *nb = (int64_t *)realloc(ws->dense_buf, sizeof(int64_t) * (size_t)need);
        if (!nb) return -2;
        ws->dense_buf = nb;
        ws->dense_cap = need;
    }
    if (ws->grp_cap < n_child + 8) {
        uint8_t *nb = (uint8_t *)realloc(ws->grp_buf, (size_t)n_child + 8);
        if (!nb) return -2;
        ws->grp_buf = nb;
        ws->grp_cap = n_child + 8;
    }
    memset(ws->dense_buf, 0, sizeof(int64_t) * (size_t)need);
    for (int g = 0; g < ng; g++) {
        const int64_t *sk = ws->seed_buf + ws->seed_off[g];
        int64_t cnt = ws->seed_cnt[g];
        for (int64_t j = 0; j < cnt; j++) {
            int64_t idx = g * sp + (int64_t)((uint64_t)sk[j] - (uint64_t)lo);
            for (int sc = 0; sc < n_state_cols; sc++) ws->dense_buf[2 * len * sc + idx] = sk[cnt * (1 + sc) + j];
        }
    }
    /* the group of every row: 8 bytes per group run whatever its length (the next run overwrites the spill) */
    uint8_t *grp = ws->grp_buf;
    int64_t pos = 0;
    for (int64_t m = 0; m < n_parent; m++)
        for (int g = 0; g < ng; g++) {
            int64_t cnt = gc[g][m];
            uint64_t v = 0x0101010101010101ULL * (uint64_t)g;
            memcpy(grp + pos, &v, 8);
            if (cnt > 8) memset(grp + pos + 8, g, (size_t)(cnt - 8));
            pos += cnt;
        }
    if (view) {
        /* The depth view (7.7) after every message: groups 0 and 1 keep a bitmap of their resting levels and
           their best one, and the k best levels are the next set bits from there. State column 0 goes
           message by message for it; the others below as without a view. */
        const int64_t nw = ((sp + 63) >> 6) + 1; /* one spare word: occ_prev(., sp) reads word sp / 64 */
        if (ws->occ_cap < 2 * nw) {
            uint64_t *nb = (uint64_t *)realloc(ws->occ_buf, sizeof(uint64_t) * (size_t)(2 * nw));
            if (!nb) return -2;
            ws->occ_buf = nb;
            ws->occ_cap = 2 * nw;
        }
        uint64_t *occ[2] = {ws->occ_buf, ws->occ_buf + nw};
        memset(ws->occ_buf, 0, sizeof(uint64_t) * (size_t)(2 * nw));
        int64_t *curr = ws->dense_buf, *prev = curr + len;
        for (int g = 0; g < 2 && g < ng; g++) {
            const int64_t *sk = ws->seed_buf + ws->seed_off[g];
            for (int64_t j = 0; j < ws->seed_cnt[g]; j++) {
                int64_t k = (int64_t)((uint64_t)sk[j] - (uint64_t)lo);
                uint64_t bit = 1ULL << (k & 63);
                occ[g][k >> 6] = curr[g * sp + k] > 0 ? (occ[g][k >> 6] | bit) : (occ[g][k >> 6] & ~bit);
            }
        }
        int64_t best0 = occ_prev(occ[0], sp), best1 = occ_next(occ[1], -1, sp); /* -1 / sp: side empty */
        const int32_t dk = view->depth_k, dcap = dk <= 64 ? dk : 64;
        const int64_t *rr = sres[0];
        const uint8_t *cc = sspc[0];
        int64_t *oo = sout[0];
        int64_t row = 0;
        for (int64_t m = 0; m < n_parent; m++) {
            int64_t cm = 0;
            for (int g = 0; g < ng; g++) cm += gc[g][m];
            for (int64_t i = row; i < row + cm; i++) {
                int g = grp[i];
                int64_t k = (int64_t)((uint64_t)keys[i] - (uint64_t)lo), idx = (int64_t)g * sp + k;
                uint8_t spc = cc[i];
                int64_t cur = curr[idx], prv = prev[idx];
                int64_t nv = wadd(cur, rr[i]);
                nv = spc == 1 ? 0 : nv;
                nv = spc == 2 ? prv : nv;
                nv = spc == 3 ? cur : nv;
                prev[idx] = spc == 3 ? prv : cur;
                curr[idx] = nv;
                if (oo) oo[i] = nv;
                if (g < 2) {
                    uint64_t bit = 1ULL << (k & 63), *w = &occ[g][k >> 6];
                    if (nv > 0) {
                        *w |= bit;
                        if (g == 0 && k > best0) best0 = k;
                        if (g == 1 && k < best1) best1 = k;
                    } else {
                        *w &= ~bit;
                        if (g == 0 && k == best0) best0 = occ_prev(occ[0], k);
                        if (g == 1 && k == best1) best1 = occ_next(occ[1], k, sp);
                    }
                }
            }
            row += cm;
            int64_t base = (p_row0 + m) * dk;
            for (int g = 0; g < 2; g++) {
                int64_t k = g == 0 ? best0 : best1;
                void *opx = g == 0 ? view->bid_px : view->ask_px, *oqt = g == 0 ? view->bid_qty : view->ask_qty;
                for (int32_t d = 0; d < dcap; d++) {
                    int have = g == 0 ? k >= 0 : k < sp;
                    int64_t pv = have ? (int64_t)((uint64_t)lo + (uint64_t)k) : INT64_MIN;
                    int64_t qv = have ? curr[(int64_t)g * sp + k] : 0;
                    if (view->as_float) {
                        ((double *)opx)[base + d] = pv == INT64_MIN ? NAN : (double)pv / p10_px;
                        ((double *)oqt)[base + d] = (double)qv / p10_qt;
                    } else {
                        ((int64_t *)opx)[base + d] = pv;
                        ((int64_t *)oqt)[base + d] = qv;
                    }
                    if (have) k = g == 0 ? occ_prev(occ[0], k) : occ_next(occ[1], k, sp);
                }
            }
        }
    }
    for (int sc = view ? 1 : 0; sc < n_state_cols; sc++) {
        if (sc > 0 && !sres[sc]) continue;
        /* state columns are independent of each other given the keys: one pass per column */
        int64_t *curr = ws->dense_buf + 2 * len * sc, *prev = curr + len;
        const int64_t *rr = sres[sc];
        const uint8_t *cc = sspc[sc];
        int64_t *oo = sout[sc];
        for (int64_t i = 0; i < n_child; i++) {
            int64_t idx = (int64_t)grp[i] * sp + (int64_t)((uint64_t)keys[i] - (uint64_t)lo);
            uint8_t spc = cc[i];
            int64_t cur = curr[idx], prv = prev[idx];
            int64_t nv = wadd(cur, rr[i]);
            nv = spc == 1 ? 0 : nv;
            nv = spc == 2 ? prv : nv;
            nv = spc == 3 ? cur : nv;
            prev[idx] = spc == 3 ? prv : cur;
            curr[idx] = nv;
            if (oo) oo[i] = nv;
        }
    }
    return 1;
}

/* The flat-array book of flat_replay: per group g and state column sc the current and the previous value of
   the level at key lo + idx, at g * sp + idx; per group a bitmap of the resting levels (curr[0] > 0) and their
   number; the best (highest resting) index of group 0 and the best (lowest) of group 1; and, in a block with
   snapshot messages, the snapshot generation that last touched each level. lo is a multiple of 64 and so is
   sp, so the window grows by whole bitmap words. */
typedef struct {
    int64_t   lo, sp, nw, len;   /* window [lo, lo + sp); nw bitmap words per group (one spare); len = ng * sp */
    int       ng, S;
    int64_t  *v;                 /* column sc: curr at v + 2 * sc * len, prev at v + (2 * sc + 1) * len */
    uint64_t *occ;               /* group g at occ + g * nw */
    uint32_t *gen;               /* ng * sp stamps, or NULL; a block has at most 2^24 messages (block_target is
                                    checked when the file opens), so 32-bit generations never wrap in a block */
    int64_t   rest[AURA_MAX_GROUPS];
    int64_t   best0, best1;      /* -1 / sp: the side has no resting level */
} FlatBook;

static size_t flat_bytes(int ng, int S, int64_t sp, int64_t nw, int stamps) {
    return sizeof(int64_t) * (size_t)(2 * S) * (size_t)ng * (size_t)sp + sizeof(uint64_t) * (size_t)ng * (size_t)nw +
           (stamps ? sizeof(uint32_t) * (size_t)ng * (size_t)sp : 0);
}

/* (Re)lay the book over [lo, lo + sp) (lo, sp multiples of 64, covering the old window), keeping its levels.
   The book always lives in ws->flat_buf. -2 when out of memory. */
static int flat_place(FlatBook *b, WorkerScratch *ws, int64_t lo, int64_t sp, int stamps) {
    int64_t nw = (sp >> 6) + 1, len = (int64_t)b->ng * sp;
    size_t need = flat_bytes(b->ng, b->S, sp, nw, stamps);
    int fresh = b->v == NULL;
    void *buf;
    if (fresh && ws->flat_cap >= need) {
        buf = ws->flat_buf;
    } else if (fresh) {
        buf = realloc(ws->flat_buf, need);
        if (!buf) return -2;
        ws->flat_buf = buf;
        ws->flat_cap = need;
    } else {
        buf = malloc(need);
        if (!buf) return -2;
    }
    memset(buf, 0, need);
    int64_t *v = (int64_t *)buf;
    uint64_t *occ = (uint64_t *)(void *)(v + (size_t)(2 * b->S) * (size_t)len);
    uint32_t *gen = stamps ? (uint32_t *)(void *)(occ + (size_t)b->ng * (size_t)nw) : NULL;
    if (fresh) {
        b->best0 = -1;
        b->best1 = sp;
    } else {
        int64_t off = (int64_t)((uint64_t)b->lo - (uint64_t)lo); /* >= 0, a multiple of 64 */
        for (int a = 0; a < 2 * b->S; a++)
            for (int g = 0; g < b->ng; g++)
                memcpy(v + (size_t)a * len + (size_t)g * sp + off, b->v + (size_t)a * b->len + (size_t)g * b->sp,
                       sizeof(int64_t) * (size_t)b->sp);
        for (int g = 0; g < b->ng; g++) {
            memcpy(occ + (size_t)g * nw + (off >> 6), b->occ + (size_t)g * b->nw, sizeof(uint64_t) * (size_t)(b->sp >> 6));
            if (gen) memcpy(gen + (size_t)g * sp + off, b->gen + (size_t)g * b->sp, sizeof(uint32_t) * (size_t)b->sp);
        }
        b->best0 = b->best0 >= 0 ? b->best0 + off : -1;
        b->best1 = b->best1 < b->sp ? b->best1 + off : sp;
        free(ws->flat_buf); /* the old window */
        ws->flat_buf = buf;
        ws->flat_cap = need;
    }
    b->lo = lo; b->sp = sp; b->nw = nw; b->len = len;
    b->v = v; b->occ = occ; b->gen = gen;
    return 0;
}

/* Window [lo, lo + sp) around [kmin, kmax] with `margin` on both sides, lo and sp multiples of 64 (whole bitmap
   words); 0 when it does not fit int64 or max_sp ticks. */
static int flat_window(int64_t kmin, int64_t kmax, int64_t margin, int64_t max_sp, int64_t *lo, int64_t *sp) {
    __int128 l = (__int128)kmin - margin, h = (__int128)kmax + margin;
    l -= ((l % 64) + 64) % 64;                         /* down to a multiple of 64 */
    __int128 n = h - l + 1;
    n += (64 - n % 64) % 64;
    if (l < INT64_MIN || l + n - 1 > INT64_MAX || n > max_sp) return 0;
    *lo = (int64_t)l;
    *sp = (int64_t)n;
    return 1;
}

/* The window grown to hold key k, with half the old width again on both sides (so it at least doubles and the
   copies of all grows together cost about the last window), less where that would pass max_sp; 0 when k
   itself does not fit, -2 when out of memory */
static int flat_grow(FlatBook *b, WorkerScratch *ws, int64_t k, int64_t max_sp) {
    int64_t top = b->lo + (b->sp - 1); /* the window fits int64, lo + sp may not */
    int64_t kmin = k < b->lo ? k : b->lo, kmax = k > top ? k : top;
    int64_t lo, sp, lo2, sp2;
    if (!flat_window(kmin, kmax, 0, max_sp, &lo, &sp)) return 0;
    int64_t more = (max_sp - sp) / 2 < b->sp / 2 ? (max_sp - sp) / 2 : b->sp / 2;
    if (more >= 64 && flat_window(kmin, kmax, more - 64, max_sp, &lo2, &sp2)) { /* - 64: room for the rounding */
        lo = lo2;
        sp = sp2;
    }
    int rc = flat_place(b, ws, lo, sp, b->gen != NULL);
    return rc < 0 ? rc : 1;
}

/* next_gap of 7.5 (bht_next_gap) on the flat book: from price p of side g, moving away from the best, the
   distance to the next resting level within 255 ticks of the best, else 1 */
static inline int64_t flat_next_gap(const FlatBook *b, int g, int64_t p) {
    int64_t best = g == 0 ? b->best0 : b->best1;
    if (g == 0 ? best < 0 : best >= b->sp) return 1;
    int64_t bp = (int64_t)((uint64_t)b->lo + (uint64_t)best), d;
    if ((g == 0) ? __builtin_sub_overflow(bp, p, &d) : __builtin_sub_overflow(p, bp, &d)) return 1;
    if (d >= 255 || d < -(1LL << 40)) return 1;
    int64_t from = d < 0 ? 0 : d + 1;
    const uint64_t *bm = b->occ + (size_t)g * b->nw;
    if (g == 0) {
        int64_t top = best - from;            /* the highest index a next level can have */
        if (top < 0) return 1;
        int64_t r = occ_prev(bm, top + 1);
        return (r >= 0 && best - r <= 255) ? (best - r) - d : 1;
    }
    int64_t r = occ_next(bm, best + from - 1, b->sp);
    return (r < b->sp && r - best <= 255) ? (r - best) - d : 1;
}

/* The whole replay of 7.2 on the flat book, for the blocks dense_replay does not take: ladder modes 0 and 1
   (prices rebuilt here, from the flat book's best prices and next_gap) and blocks with snapshot messages (each
   touched level stamped with the snapshot's generation, and clearing walks only the resting levels). Writes
   the prices (modes 0 and 1), the state columns asked for (sout) and the depth view (view). The window starts
   at the block's keys (when known) or the seed and first prices, and grows as keys come; a block whose keys
   would need more than flat_max_span ticks returns 0 and the caller replays it with the BookHT from the start
   (outputs written so far are written again there). Returns 1 when done, 0 to fall back, -2 when out of memory. */
static int flat_replay(const AuraSchema *s, WorkerScratch *ws, int64_t n_parent, int64_t n_child,
                       int64_t *const *gc, int rebuild_px, int ladder_mode, int64_t *px, const int64_t *lres,
                       const int64_t *init_px, const int64_t *keys, const int64_t *snapv, int n_state_cols,
                       int64_t *const *sres, uint8_t *const *sspc, int64_t *const *sout,
                       const DepthSink *view, int64_t p_row0, double p10_px, double p10_qt) {
    const int ng = s->num_groups, S = n_state_cols;
    if (n_child <= 0 || S < 1 || ng < 1) return 0;
    int has_snap = 0;
    if (snapv) for (int64_t m = 0; m < n_parent && !has_snap; m++) has_snap = snapv[m] != 0;
    int64_t seed_total = 0, kmin = INT64_MAX, kmax = INT64_MIN;
    for (int g = 0; g < ng; g++) {
        const int64_t *sk = ws->seed_buf + ws->seed_off[g];
        for (int64_t j = 0; j < ws->seed_cnt[g]; j++) {
            kmin = sk[j] < kmin ? sk[j] : kmin;
            kmax = sk[j] > kmax ? sk[j] : kmax;
        }
        seed_total += ws->seed_cnt[g];
    }
    if (!rebuild_px) { /* keys known: the exact window */
        for (int64_t i = 0; i < n_child; i++) {
            kmin = keys[i] < kmin ? keys[i] : kmin;
            kmax = keys[i] > kmax ? keys[i] : kmax;
        }
    } else {
        for (int g = 0; g < ng; g++) { /* each group's first price of the block (init_px), if it has rows */
            int any = 0;
            for (int64_t m = 0; m < n_parent && !any; m++) any = gc[g][m] > 0;
            if (!any) continue;
            kmin = init_px[g] < kmin ? init_px[g] : kmin;
            kmax = init_px[g] > kmax ? init_px[g] : kmax;
        }
    }
    if (kmin > kmax) return 0;
    const int64_t max_sp = flat_max_span(ng, S, has_snap, n_child + seed_total);
    FlatBook B = {0};
    B.ng = ng; B.S = S;
    int64_t lo, sp;
    if (!flat_window(kmin, kmax, 0, max_sp, &lo, &sp)) return 0;
    if (flat_place(&B, ws, lo, sp, has_snap) < 0) return -2;
    int rc = 1;

    /* the seed: values, resting bitmap and counts, best of groups 0 and 1 */
    for (int g = 0; g < ng; g++) {
        const int64_t *sk = ws->seed_buf + ws->seed_off[g];
        int64_t cnt = ws->seed_cnt[g];
        for (int64_t j = 0; j < cnt; j++) {
            int64_t idx = (int64_t)((uint64_t)sk[j] - (uint64_t)B.lo), e = (int64_t)g * B.sp + idx;
            for (int sc = 0; sc < S; sc++) B.v[(size_t)(2 * sc) * B.len + e] = sk[cnt * (1 + sc) + j];
        }
        for (int64_t j = 0; j < cnt; j++) {
            int64_t idx = (int64_t)((uint64_t)sk[j] - (uint64_t)B.lo);
            uint64_t *w = &B.occ[(size_t)g * B.nw + (idx >> 6)], bit = 1ULL << (idx & 63);
            int r = B.v[(int64_t)g * B.sp + idx] > 0;
            if (r && !(*w & bit)) { *w |= bit; B.rest[g]++; }
            if (!r && (*w & bit)) { *w &= ~bit; B.rest[g]--; }
        }
    }
    B.best0 = occ_prev(B.occ, B.sp);
    B.best1 = ng > 1 ? occ_next(B.occ + B.nw, -1, B.sp) : B.sp;

    int64_t lead[AURA_MAX_GROUPS] = {0};
    uint8_t has_lead[AURA_MAX_GROUPS] = {0};
    int dirs[AURA_MAX_GROUPS];
    for (int g = 0; g < ng; g++) {
        dirs[g] = s->group_dirs[g];
        if (dirs[g] == 0) dirs[g] = (g == 0 && ng >= 2) ? -1 : 1;
    }
    uint32_t genv = 0;
    const int32_t dk = view ? view->depth_k : 0, dcap = dk <= 64 ? dk : 64;
    int64_t pos = 0;
    for (int64_t m = 0; m < n_parent; m++) {
        int is_snap = snapv && snapv[m] != 0;
        genv += (uint32_t)is_snap;
        /* a snapshot's stale levels per group: resting at its start and not touched by it */
        int64_t stale[AURA_MAX_GROUPS];
        if (is_snap)
            for (int g = 0; g < ng; g++) stale[g] = B.rest[g];
        for (int g = 0; g < ng; g++) {
            int64_t cnt = gc[g][m];
            if (cnt <= 0) continue;
            if (rebuild_px) {
                int64_t *p = px + pos, r0 = lres[pos];
                int hb = g == 0 ? B.best0 >= 0 : (g == 1 && B.best1 < B.sp);
                if (g < 2 && hb) {
                    int64_t bp = (int64_t)((uint64_t)B.lo + (uint64_t)(g == 0 ? B.best0 : B.best1));
                    p[0] = g == 0 ? wdiff(bp, r0) : wadd(bp, r0);
                } else if (has_lead[g]) {
                    p[0] = dirs[g] < 0 ? wdiff(lead[g], r0) : wadd(lead[g], r0);
                } else {
                    p[0] = wadd(init_px[g], r0);
                }
                lead[g] = p[0];
                has_lead[g] = 1;
                for (int64_t k = 1; k < cnt; k++) {
                    int64_t pg = (ladder_mode == 1 && g < 2) ? flat_next_gap(&B, g, p[k - 1]) : 1;
                    p[k] = dirs[g] < 0 ? wdiff(p[k - 1], wadd(lres[pos + k], pg)) : wadd(p[k - 1], wadd(lres[pos + k], pg));
                }
            }
            for (int64_t k = 0; k < cnt; k++) {
                int64_t i = pos + k;
                uint64_t ui = (uint64_t)keys[i] - (uint64_t)B.lo;
                if (ui >= (uint64_t)B.sp) {
                    int grc = flat_grow(&B, ws, keys[i], max_sp);
                    if (grc <= 0) { rc = grc; goto done; }
                    ui = (uint64_t)keys[i] - (uint64_t)B.lo;
                }
                int64_t idx = (int64_t)ui, e = (int64_t)g * B.sp + idx;
                uint64_t *w = &B.occ[(size_t)g * B.nw + (idx >> 6)], bit = 1ULL << (idx & 63);
                if (is_snap) { /* first touch: the level is as it was when the message began */
                    stale[g] -= B.gen[e] != genv && (*w & bit);
                    B.gen[e] = genv;
                }
                int64_t nv0 = 0;
                for (int sc = 0; sc < S; sc++) {
                    if (sc > 0 && !sres[sc]) continue;
                    int64_t *cp = B.v + (size_t)(2 * sc) * B.len + e, *pp = cp + B.len;
                    uint8_t spc = sspc[sc][i];
                    int64_t cur = *cp, prv = *pp;
                    int64_t nv = wadd(cur, sres[sc][i]);
                    nv = spc == 1 ? 0 : nv;
                    nv = spc == 2 ? prv : nv;
                    nv = spc == 3 ? cur : nv;
                    *pp = spc == 3 ? prv : cur;
                    *cp = nv;
                    if (sout[sc]) sout[sc][i] = nv;
                    if (sc == 0) nv0 = nv;
                }
                if (nv0 > 0) {
                    B.rest[g] += !(*w & bit);
                    *w |= bit;
                    if (g == 0 && idx > B.best0) B.best0 = idx;
                    if (g == 1 && idx < B.best1) B.best1 = idx;
                } else {
                    B.rest[g] -= (*w & bit) != 0;
                    *w &= ~bit;
                    if (g == 0 && idx == B.best0) B.best0 = occ_prev(B.occ, idx);
                    if (g == 1 && idx == B.best1) B.best1 = occ_next(B.occ + B.nw, idx, B.sp);
                }
            }
            pos += cnt;
        }
        if (is_snap) {
            /* 7.6: every resting level not touched by this message, in any group, is cleared; walk the resting
               levels only (from the best outward on the two sides), and only until the group's stale levels are
               gone: a snapshot that lists the whole book has none, and its best prices are already exact */
            for (int g = 0; g < ng; g++) {
                if (stale[g] <= 0) continue;
                uint64_t *bm = B.occ + (size_t)g * B.nw;
                int64_t k, nb = g == 1 ? B.sp : -1;
                if (g == 0) k = B.best0;
                else if (g == 1) k = B.best1;
                else k = occ_next(bm, -1, B.sp);
                while (stale[g] > 0 && k >= 0 && k < B.sp) {
                    int64_t e = (int64_t)g * B.sp + k, nxt = g == 0 ? occ_prev(bm, k) : occ_next(bm, k, B.sp);
                    if (B.gen[e] != genv) {
                        for (int sc = 0; sc < S; sc++) {
                            int64_t *cp = B.v + (size_t)(2 * sc) * B.len + e;
                            cp[B.len] = *cp;
                            *cp = 0;
                        }
                        bm[k >> 6] &= ~(1ULL << (k & 63));
                        B.rest[g]--;
                        stale[g]--;
                    } else if (g == 0 && nb < 0) {
                        nb = k;   /* the first survivor from the top: the new best bid */
                    } else if (g == 1 && nb == B.sp) {
                        nb = k;   /* from the bottom: the new best ask */
                    }
                    k = nxt;
                }
                /* no survivor seen yet: the next resting level (all that remain survive), or none */
                if (g == 0) B.best0 = nb >= 0 ? nb : (k >= 0 && k < B.sp ? k : -1);
                if (g == 1) B.best1 = nb < B.sp ? nb : (k >= 0 && k < B.sp ? k : B.sp);
            }
        }
        if (dk > 0) {
            int64_t base = (p_row0 + m) * dk;
            for (int g = 0; g < 2; g++) {
                int64_t k = g == 0 ? B.best0 : (ng > 1 ? B.best1 : B.sp);
                const uint64_t *bm = B.occ + (size_t)(g < ng ? g : 0) * B.nw;
                void *opx = g == 0 ? view->bid_px : view->ask_px, *oqt = g == 0 ? view->bid_qty : view->ask_qty;
                for (int32_t d = 0; d < dcap; d++) {
                    int have = g == 0 ? k >= 0 : (ng > 1 && k < B.sp);
                    int64_t pv = have ? (int64_t)((uint64_t)B.lo + (uint64_t)k) : INT64_MIN;
                    int64_t qv = have ? B.v[(int64_t)g * B.sp + k] : 0;
                    if (view->as_float) {
                        ((double *)opx)[base + d] = pv == INT64_MIN ? NAN : (double)pv / p10_px;
                        ((double *)oqt)[base + d] = (double)qv / p10_qt;
                    } else {
                        ((int64_t *)opx)[base + d] = pv;
                        ((int64_t *)oqt)[base + d] = qv;
                    }
                    if (have) k = g == 0 ? occ_prev(bm, k) : occ_next(bm, k, B.sp);
                }
            }
        }
    }
done:
    return rc;
}

#ifndef AURA_NO_SNAP_REPLAY
/* ---- Snapshot replay -----------------------------------------------------------------------------------
   In a block of a two-sided price book (GROUP_PRICE) whose messages are all snapshots, the book after each
   message holds exactly that message's resting levels (7.6). snap_replay keeps those levels of each side as
   arrays in book order (best first) and merges every snapshot against them, instead of a hash lookup per
   level and a bitmap search per ladder step. What no longer rests is parked in a flat window (SnapPark: the
   FlatBook of flat_replay, indexed by price - lo, without stamps): an entry is written when its level stops
   resting (evicted, wiped or never positive) and read when a snapshot lists a price that does not rest, so
   later rows of that price see the same curr/prev as in the generic replay. Results are identical to the
   generic replay (7.2-7.6). It needs each side's rows strictly in book order (bids falling, asks rising),
   which snapshots have, and the parked prices inside flat_max_span; otherwise it returns 1 and the caller
   replays the block with flat_replay (or the BookHT) from its seed. */
typedef struct {
    int64_t *p, *c[MAX_STATE_COLS], *v[MAX_STATE_COLS]; /* price, curr and prev of each state column */
    int64_t  n;
} SnapSide;

typedef struct {
    WorkerScratch *ws;
    int            nsc;
    SnapSide       sd[2][2]; /* [side][generation] */
} SnapBook;

static void snap_point(SnapBook *b, int64_t *buf, int64_t cap) {
    int nf = 1 + 2 * b->nsc;
    for (int g = 0; g < 2; g++)
        for (int h = 0; h < 2; h++) {
            int64_t *base = buf + (size_t)((g * 2 + h) * nf) * (size_t)cap;
            SnapSide *s = &b->sd[g][h];
            s->p = base;
            for (int sc = 0; sc < b->nsc; sc++) {
                s->c[sc] = base + (size_t)(1 + sc) * (size_t)cap;
                s->v[sc] = base + (size_t)(1 + b->nsc + sc) * (size_t)cap;
            }
        }
}

/* Room for `need` levels in every array, keeping what they hold */
static int snap_reserve(SnapBook *b, int64_t need) {
    WorkerScratch *ws = b->ws;
    if (need <= ws->snap_cap) return 0;
    int64_t cap = ws->snap_cap < 64 ? 64 : ws->snap_cap;
    while (cap < need) cap *= 2;
    int nf = 1 + 2 * b->nsc;
    int64_t *nb = (int64_t *)malloc(sizeof(int64_t) * (size_t)(4 * nf) * (size_t)cap);
    if (!nb) return -1;
    SnapBook old = *b;
    snap_point(b, nb, cap);
    for (int g = 0; g < 2; g++)
        for (int h = 0; h < 2; h++) {
            SnapSide *o = &old.sd[g][h], *s = &b->sd[g][h];
            s->n = o->n;
            if (!o->n) continue;
            memcpy(s->p, o->p, sizeof(int64_t) * (size_t)o->n);
            for (int sc = 0; sc < b->nsc; sc++) {
                memcpy(s->c[sc], o->c[sc], sizeof(int64_t) * (size_t)o->n);
                memcpy(s->v[sc], o->v[sc], sizeof(int64_t) * (size_t)o->n);
            }
        }
    free(ws->snap_buf);
    ws->snap_buf = nb;
    ws->snap_cap = cap;
    return 0;
}

/* The levels that do not rest, by price: the flat window of flat_replay (both groups, curr and prev of every
   state column; its bitmap is not used), laid out at the first level parked and grown as prices come, up to
   max_sp ticks (flat_max_span). A price outside the window was never parked: curr = prev = 0. */
typedef struct {
    FlatBook       fb;
    WorkerScratch *ws;
    int64_t        max_sp;
} SnapPark;

/* A level that stops resting: its values go to the window, where a later row of that price finds them.
   1 when the window would pass max_sp (the caller falls back), -2 when out of memory. */
static int snap_park(SnapPark *pk, int g, int64_t px, int nsc, const int64_t *curr, const int64_t *prev) {
    FlatBook *b = &pk->fb;
    if (!b->v) {
        int64_t lo, sp;
        if (!flat_window(px, px, 0, pk->max_sp, &lo, &sp)) return 1;
        if (flat_place(b, pk->ws, lo, sp, 0) < 0) return -2;
    }
    uint64_t ui = (uint64_t)px - (uint64_t)b->lo;
    if (ui >= (uint64_t)b->sp) {
        int grc = flat_grow(b, pk->ws, px, pk->max_sp);
        if (grc <= 0) return grc < 0 ? -2 : 1;
        ui = (uint64_t)px - (uint64_t)b->lo;
    }
    int64_t e = (int64_t)g * b->sp + (int64_t)ui;
    for (int sc = 0; sc < nsc; sc++) {
        b->v[(size_t)(2 * sc) * b->len + e] = curr[sc];
        b->v[(size_t)(2 * sc + 1) * b->len + e] = prev[sc];
    }
    return 0;
}

static inline void snap_find(const SnapPark *pk, int g, int64_t px, int nsc, int64_t *curr, int64_t *prev) {
    const FlatBook *b = &pk->fb;
    uint64_t ui = (uint64_t)px - (uint64_t)b->lo;
    if (!b->v || ui >= (uint64_t)b->sp) {
        for (int sc = 0; sc < nsc; sc++) curr[sc] = prev[sc] = 0;
        return;
    }
    int64_t e = (int64_t)g * b->sp + (int64_t)ui;
    for (int sc = 0; sc < nsc; sc++) {
        curr[sc] = b->v[(size_t)(2 * sc) * b->len + e];
        prev[sc] = b->v[(size_t)(2 * sc + 1) * b->len + e];
    }
}

static inline int snap_evict(SnapPark *pk, int g, const SnapSide *o, int64_t j, int nsc) {
    int64_t z[MAX_STATE_COLS] = {0}, pv[MAX_STATE_COLS];
    for (int sc = 0; sc < nsc; sc++) pv[sc] = o->c[sc][j];
    return snap_park(pk, g, o->p[j], nsc, z, pv);
}

typedef struct {
    const AuraSchema *s;
    int64_t           n_parent, n_child;
    int64_t *const   *gc;            /* group counts of the block */
    const int64_t    *ladder_res;
    int               ladder_mode;
    const int64_t    *init_px;
    int               nsc;
    int64_t *const   *state_res;
    uint8_t *const   *state_spc;
    int64_t          *px_out;        /* the ladder slot's column */
    int64_t          *st_out[MAX_STATE_COLS]; /* the state columns that are kept (else NULL) */
    const DepthSink  *dsink;
    int64_t           p_row0;
    double            p10_px, p10_qt;
    int               rebuild3;      /* mode 3 prices not rebuilt yet: rebuild each run before merging it */
} SnapJob;

/* better(a, b): a is nearer the best price than b on side g (bids: higher, asks: lower) */
#define SNAP_BETTER(g, a, b) ((g) == 0 ? (a) > (b) : (a) < (b))

/* One side of one snapshot message: rebuild its prices (7.5) and merge its rows with the old side o into w.
   The merge pointer j is the first old level not nearer the best than the current price, so before row k it is
   the first old level strictly beyond row k-1: the next resting level that next_gap looks for. Returns 1 when
   the rows are not strictly in book order. */
static inline __attribute__((always_inline)) int snap_side(SnapPark *pk, const SnapJob *J, const int g,
                                                          const SnapSide *o, SnapSide *w, int64_t pos,
                                                          int64_t cnt, int64_t px0, const int walk3) {
    const int nsc = J->nsc, dir = J->s->group_dirs[g] ? J->s->group_dirs[g] : (g == 0 ? -1 : 1);
    const int walk = J->ladder_mode == 1 && o->n > 0;
    /* modes 2 and 3: the prices were rebuilt without the book; walk3: mode 3 prices rebuilt here, against the
       old side o, which then holds exactly the side's previous run (all of it rested) */
    const int ready = J->ladder_mode >= 2 && !walk3;
    const int64_t no = o->n, *op = o->p, best = no ? o->p[0] : 0;
    int64_t *px = J->px_out + pos;
    const int64_t *lr = J->ladder_res + pos;
    int64_t j = 0, nn = 0, p = px0;
    if (nsc == 1) {
        const int64_t *oc = o->c[0], *ov = o->v[0];
        int64_t *wpx = w->p, *wc = w->c[0], *wv = w->v[0];
        const uint8_t *sp = J->state_spc[0] + pos;
        const int64_t *sr = J->state_res[0] + pos;
        int64_t *so = J->st_out[0] ? J->st_out[0] + pos : NULL;
        if (no == cnt && (ready || (g == 0) == (dir < 0))) {
            /* The common snapshot: the same levels as before (prices rebuilt already, or every residual 0: in
               walk mode all inside the window, in gap mode one tick apart), and all still resting. Then the
               prices are the old ones and every row matches its old level. */
            int same;
            if (walk3) {
                int64_t acc = 0;
                for (int64_t k = 1; k < cnt; k++) acc |= lr[k];
                same = acc == 0 && px0 == op[0];
            } else if (ready) {
                same = !memcmp(px, op, sizeof(int64_t) * (size_t)cnt);
            } else {
                int64_t acc = 0;
                for (int64_t k = 0; k < cnt; k++) acc |= lr[k];
                uint64_t far = g == 0 ? (uint64_t)best - (uint64_t)op[cnt - 1] : (uint64_t)op[cnt - 1] - (uint64_t)best;
                same = acc == 0 && (walk ? far <= 255 : far == (uint64_t)(cnt - 1));
            }
            if (same) {
                int64_t bad = 0;
                for (int64_t k = 0; k < cnt; k++) {
                    uint8_t spc = sp[k];
                    int64_t c = oc[k], v = ov[k];
                    int64_t nv = wadd(c, sr[k]);
                    nv = spc == 1 ? 0 : nv;
                    nv = spc == 2 ? v : nv;
                    nv = spc == 3 ? c : nv;
                    wc[k] = nv;
                    wv[k] = spc == 3 ? v : c;
                    bad |= nv <= 0;
                }
                if (!bad) {
                    memcpy(px, op, sizeof(int64_t) * (size_t)cnt);
                    memcpy(wpx, op, sizeof(int64_t) * (size_t)cnt);
                    if (so) memcpy(so, wc, sizeof(int64_t) * (size_t)cnt);
                    w->n = cnt;
                    return 0;
                }
            }
        }
        for (int64_t k = 0; k < cnt; k++) {
            if (k > 0) {
                int64_t q = p;
                if (ready) {
                    p = px[k];
                } else if (walk3) { /* j: the first old level strictly beyond q */
                    int64_t G = j < no ? (int64_t)(dir < 0 ? (uint64_t)q - (uint64_t)op[j] : (uint64_t)op[j] - (uint64_t)q) : 1;
                    p = dir < 0 ? wdiff(q, wadd(lr[k], G)) : wadd(q, wadd(lr[k], G));
                } else {
                    int64_t pg = 1, d;
                    if (walk && j < no &&
                        !((g == 0) ? __builtin_sub_overflow(best, q, &d) : __builtin_sub_overflow(q, best, &d)) &&
                        d < 255 && d >= -(1LL << 40)) {
                        uint64_t dist = g == 0 ? (uint64_t)best - (uint64_t)op[j] : (uint64_t)op[j] - (uint64_t)best;
                        if (dist <= 255) pg = (int64_t)dist - d;
                    }
                    p = dir < 0 ? wdiff(q, wadd(lr[k], pg)) : wadd(q, wadd(lr[k], pg));
                }
                if (!SNAP_BETTER(g, q, p)) return 1;
            }
            px[k] = p;
            while (j < no && SNAP_BETTER(g, op[j], p)) {
                int erc = snap_evict(pk, g, o, j, 1);
                if (erc) return erc;
                j++;
            }
            int64_t c, v;
            if (j < no && op[j] == p) {
                c = oc[j]; v = ov[j]; j++;
            } else {
                snap_find(pk, g, p, 1, &c, &v);
            }
            uint8_t spc = sp[k];
            int64_t nv = wadd(c, sr[k]);
            nv = spc == 1 ? 0 : nv;
            nv = spc == 2 ? v : nv;
            nv = spc == 3 ? c : nv;
            int64_t np = spc == 3 ? v : c;
            if (so) so[k] = nv;
            if (nv > 0) {
                wpx[nn] = p; wc[nn] = nv; wv[nn] = np; nn++;
            } else {
                int prc = snap_park(pk, g, p, 1, &nv, &np);
                if (prc) return prc;
            }
        }
    } else {
        for (int64_t k = 0; k < cnt; k++) {
            if (k > 0) {
                int64_t q = p;
                if (ready) {
                    p = px[k];
                } else if (walk3) { /* j: the first old level strictly beyond q */
                    int64_t G = j < no ? (int64_t)(dir < 0 ? (uint64_t)q - (uint64_t)op[j] : (uint64_t)op[j] - (uint64_t)q) : 1;
                    p = dir < 0 ? wdiff(q, wadd(lr[k], G)) : wadd(q, wadd(lr[k], G));
                } else {
                    int64_t pg = 1, d;
                    if (walk && j < no &&
                        !((g == 0) ? __builtin_sub_overflow(best, q, &d) : __builtin_sub_overflow(q, best, &d)) &&
                        d < 255 && d >= -(1LL << 40)) {
                        uint64_t dist = g == 0 ? (uint64_t)best - (uint64_t)op[j] : (uint64_t)op[j] - (uint64_t)best;
                        if (dist <= 255) pg = (int64_t)dist - d;
                    }
                    p = dir < 0 ? wdiff(q, wadd(lr[k], pg)) : wadd(q, wadd(lr[k], pg));
                }
                if (!SNAP_BETTER(g, q, p)) return 1;
            }
            px[k] = p;
            while (j < no && SNAP_BETTER(g, op[j], p)) {
                int erc = snap_evict(pk, g, o, j, nsc);
                if (erc) return erc;
                j++;
            }
            int64_t cv[MAX_STATE_COLS], pv[MAX_STATE_COLS];
            cv[0] = pv[0] = 0;
            if (j < no && op[j] == p) {
                for (int sc = 0; sc < nsc; sc++) { cv[sc] = o->c[sc][j]; pv[sc] = o->v[sc][j]; }
                j++;
            } else {
                snap_find(pk, g, p, nsc, cv, pv);
            }
            for (int sc = 0; sc < nsc; sc++) {
                uint8_t spc = J->state_spc[sc][pos + k];
                int64_t c = cv[sc], v = pv[sc];
                int64_t nv = wadd(c, J->state_res[sc][pos + k]);
                nv = spc == 1 ? 0 : nv;
                nv = spc == 2 ? v : nv;
                nv = spc == 3 ? c : nv;
                pv[sc] = spc == 3 ? v : c;
                cv[sc] = nv;
                if (J->st_out[sc]) J->st_out[sc][pos + k] = nv;
            }
            if (cv[0] > 0) {
                w->p[nn] = p;
                for (int sc = 0; sc < nsc; sc++) { w->c[sc][nn] = cv[sc]; w->v[sc][nn] = pv[sc]; }
                nn++;
            } else {
                int prc = snap_park(pk, g, p, nsc, cv, pv);
                if (prc) return prc;
            }
        }
    }
    for (; j < no; j++) {
        int erc = snap_evict(pk, g, o, j, nsc);
        if (erc) return erc;
    }
    w->n = nn;
    return 0;
}

static int snap_replay_runs(WorkerScratch *ws, const SnapJob *J, PrevState *st);

static int snap_replay(WorkerScratch *ws, const SnapJob *J) {
    PrevState st;
    memset(&st, 0, sizeof(st));
    int rc = snap_replay_runs(ws, J, &st);
    free(st.w.tmp);
    return rc;
}

static int snap_replay_runs(WorkerScratch *ws, const SnapJob *J, PrevState *st) {
    const int nsc = J->nsc;
    SnapBook B;
    B.ws = ws;
    B.nsc = nsc;
    memset(B.sd, 0, sizeof(B.sd));
    /* The seed (7.4, parsed by seed_parse: keys ascending, curr per state column, prev 0): every entry goes to
       the parked window, as the generic replay holds it, and its resting levels (curr > 0) to the sides */
    int64_t nlive[2] = {0, 0}, seed_total = 0, kmin = INT64_MAX, kmax = INT64_MIN;
    for (int g = 0; g < 2; g++) {
        const int64_t *sk = ws->seed_buf + ws->seed_off[g];
        int64_t cnt = ws->seed_cnt[g];
        for (int64_t j = 0; j < cnt; j++) {
            if (j > 0 && sk[j] <= sk[j - 1]) return 1; /* not strictly ascending (wrapped keys): not a book order */
            nlive[g] += sk[cnt + j] > 0;
            kmin = sk[j] < kmin ? sk[j] : kmin;
            kmax = sk[j] > kmax ? sk[j] : kmax;
        }
        seed_total += cnt;
    }
    SnapPark pk;
    memset(&pk, 0, sizeof(pk));
    pk.fb.ng = 2;
    pk.fb.S = nsc;
    pk.ws = ws;
    pk.max_sp = flat_max_span(2, nsc, 0, J->n_child + seed_total);
    if (seed_total > 0) {
        int64_t lo, sp;
        if (!flat_window(kmin, kmax, 0, pk.max_sp, &lo, &sp)) return 1;
        if (flat_place(&pk.fb, ws, lo, sp, 0) < 0) return -2;
    }
    int64_t need = nlive[0] > nlive[1] ? nlive[0] : nlive[1];
    if (ws->snap_cap < 64 || ws->snap_cap < need) {
        if (snap_reserve(&B, need < 64 ? 64 : need) < 0) return -2;
    } else {
        snap_point(&B, ws->snap_buf, ws->snap_cap);
    }
    int cur[2] = {0, 0};
    for (int g = 0; g < 2; g++) {
        const int64_t *sk = ws->seed_buf + ws->seed_off[g];
        int64_t cnt = ws->seed_cnt[g], q = 0;
        SnapSide *o = &B.sd[g][0];
        for (int64_t i = 0; i < cnt; i++) {
            int64_t j = g == 0 ? cnt - 1 - i : i; /* book order: bids highest first, asks lowest first */
            int64_t e = (int64_t)g * pk.fb.sp + (int64_t)((uint64_t)sk[j] - (uint64_t)pk.fb.lo);
            for (int sc = 0; sc < nsc; sc++) pk.fb.v[(size_t)(2 * sc) * pk.fb.len + e] = sk[cnt * (1 + sc) + j];
            if (sk[cnt + j] <= 0) continue;
            o->p[q] = sk[j];
            for (int sc = 0; sc < nsc; sc++) { o->c[sc][q] = sk[cnt * (1 + sc) + j]; o->v[sc][q] = 0; }
            q++;
        }
        o->n = q;
    }

    int64_t lead[2] = {0, 0};
    int has_lead[2] = {0, 0};
    int fresh[2] = {0, 0}; /* mode 3: the side's arrays hold exactly its previous run in this block */
    const int32_t dk = J->dsink ? J->dsink->depth_k : 0;
    int64_t pos = 0;
    for (int64_t m = 0; m < J->n_parent; m++) {
        for (int g = 0; g < 2; g++) {
            int64_t cnt = J->gc[g][m];
            SnapSide *o = &B.sd[g][cur[g]];
            if (cnt > 0) {
                if (cnt > ws->snap_cap) {
                    if (snap_reserve(&B, cnt) < 0) return -2;
                    o = &B.sd[g][cur[g]];
                }
                int dir = J->s->group_dirs[g] ? J->s->group_dirs[g] : (g == 0 ? -1 : 1);
                int64_t r0 = J->ladder_res[pos], px0;
                /* mode 3 rebuilt here: inside the merge when the old side is the previous run (fresh), else first */
                int w3 = J->rebuild3 && fresh[g];
                if (J->rebuild3 && !w3 &&
                    prev_rebuild_run(st, g, dir, J->ladder_res, J->px_out, pos, cnt, J->init_px[g]) < 0)
                    return -2;
                if (w3) px0 = st->has[g] ? (dir < 0 ? wdiff(st->lead[g], r0) : wadd(st->lead[g], r0))
                                         : wadd(J->init_px[g], r0);
                else if (J->ladder_mode >= 2) px0 = J->px_out[pos];
                else if (o->n > 0) px0 = g == 0 ? wdiff(o->p[0], r0) : wadd(o->p[0], r0);
                else if (has_lead[g]) px0 = dir < 0 ? wdiff(lead[g], r0) : wadd(lead[g], r0);
                else px0 = wadd(J->init_px[g], r0);
                lead[g] = px0;
                has_lead[g] = 1;
                int rc = w3 ? (g == 0 ? snap_side(&pk, J, 0, o, &B.sd[g][cur[g] ^ 1], pos, cnt, px0, 1)
                                      : snap_side(&pk, J, 1, o, &B.sd[g][cur[g] ^ 1], pos, cnt, px0, 1))
                            : (g == 0 ? snap_side(&pk, J, 0, o, &B.sd[g][cur[g] ^ 1], pos, cnt, px0, 0)
                                      : snap_side(&pk, J, 1, o, &B.sd[g][cur[g] ^ 1], pos, cnt, px0, 0));
                if (rc) return rc;
                if (w3) { /* what prev_rebuild_run would have left: this run, strictly ordered (checked) */
                    st->lead[g] = J->px_out[pos];
                    st->has[g] = 1;
                    st->prev_pos[g] = pos;
                    st->prev_cnt[g] = cnt;
                    st->known[g] = st->rsorted[g] = st->rstrict[g] = 1;
                }
                fresh[g] = B.sd[g][cur[g] ^ 1].n == cnt; /* every row rests: the new side is this run */
                cur[g] ^= 1;
                pos += cnt;
            } else {
                for (int64_t j = 0; j < o->n; j++) {
                    int erc = snap_evict(&pk, g, o, j, nsc);
                    if (erc) return erc;
                }
                o->n = 0;
                fresh[g] = 0;
            }
        }
        if (dk > 0) {
            const DepthSink *ds = J->dsink;
            int32_t dcap = dk <= 64 ? dk : 64;
            int64_t base = (J->p_row0 + m) * dk;
            for (int g = 0; g < 2; g++) {
                const SnapSide *o = &B.sd[g][cur[g]];
                void *opx = g ? ds->ask_px : ds->bid_px, *oqt = g ? ds->ask_qty : ds->bid_qty;
                for (int32_t d = 0; d < dcap; d++) {
                    int have = d < o->n;
                    int64_t ppx = have ? o->p[d] : INT64_MIN, pq = have ? o->c[0][d] : 0;
                    if (ds->as_float) {
                        ((double *)opx)[base + d] = have ? (double)ppx / J->p10_px : NAN;
                        ((double *)oqt)[base + d] = (double)pq / J->p10_qt;
                    } else {
                        ((int64_t *)opx)[base + d] = ppx;
                        ((int64_t *)oqt)[base + d] = pq;
                    }
                }
            }
        }
    }
    return 0;
}

#endif /* AURA_NO_SNAP_REPLAY */

/* One group run of ladder mode 2 (lead_run8): price p0 on row 0, then each row one tick plus its residual past
   the one before, negated by nm (all ones) for a falling side. Writes 8 rows whatever cnt is (the caller has
   room) and loops past 8; r has 8 readable items. */
#if defined(AURA_X86)
static AURA_TGT_AVX2 inline __m256i pfx_add4_i64(__m256i x) { /* running sums of the 4 lanes */
    const __m256i z = _mm256_setzero_si256();
    x = _mm256_add_epi64(x, _mm256_blend_epi32(_mm256_permute4x64_epi64(x, 0x90), z, 0x03));
    return _mm256_add_epi64(x, _mm256_blend_epi32(_mm256_permute4x64_epi64(x, 0x40), z, 0x0F));
}
static AURA_TGT_AVX2 inline void lead_run8_avx2(const int64_t *restrict r, uint64_t *restrict o, int64_t cnt,
                                                uint64_t p0, uint64_t nm) {
    const __m256i one = _mm256_set1_epi64x(1), vm = _mm256_set1_epi64x((long long)nm);
    __m256i a = _mm256_add_epi64(_mm256_loadu_si256((const __m256i *)r), one);
    __m256i b = _mm256_add_epi64(_mm256_loadu_si256((const __m256i *)(r + 4)), one);
    a = pfx_add4_i64(_mm256_blend_epi32(a, _mm256_setzero_si256(), 0x03)); /* row 0 adds nothing */
    b = _mm256_add_epi64(pfx_add4_i64(b), _mm256_permute4x64_epi64(a, 0xFF));
    const __m256i vp = _mm256_set1_epi64x((long long)p0);
    _mm256_storeu_si256((__m256i *)o, _mm256_add_epi64(vp, _mm256_sub_epi64(_mm256_xor_si256(a, vm), vm)));
    _mm256_storeu_si256((__m256i *)(o + 4), _mm256_add_epi64(vp, _mm256_sub_epi64(_mm256_xor_si256(b, vm), vm)));
    if (__builtin_expect(cnt > 8, 0)) {
        uint64_t c = 0;
        for (int k = 1; k < 8; k++) c += (uint64_t)r[k] + 1;
        for (int64_t k = 8; k < cnt; k++) { c += (uint64_t)r[k] + 1; o[k] = p0 + ((c ^ nm) - nm); }
    }
}
#endif
static inline void lead_run8_scalar(const int64_t *restrict r, uint64_t *restrict o, int64_t cnt, uint64_t p0,
                                    uint64_t nm) {
    uint64_t c = 0;
    o[0] = p0;
    for (int k = 1; k < 8; k++) { c += (uint64_t)r[k] + 1; o[k] = p0 + ((c ^ nm) - nm); }
    for (int64_t k = 8; k < cnt; k++) { c += (uint64_t)r[k] + 1; o[k] = p0 + ((c ^ nm) - nm); }
}
typedef void (*LeadRun8Fn)(const int64_t *restrict, uint64_t *restrict, int64_t, uint64_t, uint64_t);

/* Ladder mode 2 (7.5): every group run's first price against the group's lead price (init_px before the
   group's first row), the later rows one tick plus their residual past the row before; no book involved.
   Runs are short and groups empty at random, so each run writes 8 prices without a branch on its count
   (the next run overwrites the spill) and only longer runs loop. `res` must have 8 readable items past
   n_child; `px` is written only below n_child. */
static inline __attribute__((always_inline)) void
ladder_lead_prices_t(const AuraSchema *s, const int64_t *res, int64_t *px, int64_t *const *gc, const int64_t *init_px,
                     int64_t n_parent, int64_t n_child, LeadRun8Fn lead_run8) {
    uint64_t lead[AURA_MAX_GROUPS], neg[AURA_MAX_GROUPS];
    uint8_t has[AURA_MAX_GROUPS] = {0};
    const int ng = s->num_groups;
    for (int g = 0; g < ng; g++) {
        int dir = s->group_dirs[g];
        if (dir == 0) dir = (g == 0 && ng >= 2) ? -1 : 1;
        neg[g] = dir < 0 ? ~0ULL : 0; /* x -> (x ^ neg) - neg negates for falling prices */
        lead[g] = (uint64_t)init_px[g];
    }
    int64_t pos = 0, m = 0;
    if (ng == 2) {
        /* a book's two sides: leads in registers, one message per step while both runs have room */
        uint64_t l0 = lead[0], l1 = lead[1], f0 = 0, f1 = 0; /* f: the side's negate mask once it has a lead */
        const uint64_t m0 = neg[0], m1 = neg[1];
        const int64_t *g0 = gc[0], *g1 = gc[1];
        uint8_t h0 = 0, h1 = 0;
        for (; m < n_parent; m++) {
            int64_t c0 = g0[m], c1 = g1[m];
            if (pos + c0 + 16 > n_child) break; /* the rest row by row, below */
            uint64_t p = l0 + (((uint64_t)res[pos] ^ f0) - f0);
            lead_run8(res + pos, (uint64_t *)px + pos, c0, p, m0);
            l0 = c0 > 0 ? p : l0;
            h0 |= (uint8_t)(c0 > 0);
            f0 = h0 ? m0 : 0;
            pos += c0;
            p = l1 + (((uint64_t)res[pos] ^ f1) - f1);
            lead_run8(res + pos, (uint64_t *)px + pos, c1, p, m1);
            l1 = c1 > 0 ? p : l1;
            h1 |= (uint8_t)(c1 > 0);
            f1 = h1 ? m1 : 0;
            pos += c1;
        }
        lead[0] = l0;
        lead[1] = l1;
        has[0] = h0;
        has[1] = h1;
    }
    for (; m < n_parent; m++) {
        for (int g = 0; g < ng; g++) {
            int64_t cnt = gc[g][m];
            const int64_t *r = res + pos;
            uint64_t ng_ = has[g] ? neg[g] : 0; /* before the first lead: init_px + r[0] */
            uint64_t p0 = lead[g] + (((uint64_t)r[0] ^ ng_) - ng_);
            uint64_t nm = neg[g];
            if (pos + 8 <= n_child) {
                lead_run8(r, (uint64_t *)px + pos, cnt, p0, nm);
            } else if (cnt > 0) {
                uint64_t *o = (uint64_t *)px + pos, c = 0;
                o[0] = p0;
                for (int64_t k = 1; k < cnt; k++) { c += (uint64_t)r[k] + 1; o[k] = p0 + ((c ^ nm) - nm); }
            }
            lead[g] = cnt > 0 ? p0 : lead[g];
            has[g] |= (uint8_t)(cnt > 0);
            pos += cnt;
        }
    }
}

/* ladder_lead_prices_t compiled for each variant (lead_run8 is a constant there, so it inlines) */
#if defined(AURA_X86)
static AURA_TGT_AVX2 void ladder_lead_prices_avx2(const AuraSchema *s, const int64_t *res, int64_t *px,
                                                  int64_t *const *gc, const int64_t *init_px, int64_t n_parent,
                                                  int64_t n_child) {
    ladder_lead_prices_t(s, res, px, gc, init_px, n_parent, n_child, lead_run8_avx2);
}
#endif
static void ladder_lead_prices(const AuraSchema *s, const int64_t *res, int64_t *px, int64_t *const *gc,
                               const int64_t *init_px, int64_t n_parent, int64_t n_child) {
#if defined(AURA_X86)
    if (isa() >= ISA_AVX2) { ladder_lead_prices_avx2(s, res, px, gc, init_px, n_parent, n_child); return; }
#endif
    ladder_lead_prices_t(s, res, px, gc, init_px, n_parent, n_child, lead_run8_scalar);
}

/* str_counts[i]: dictionary size of STR slot i (ids on emitted rows are validated against it) */
static int decode_block(const AuraSchema *s, const int64_t *str_counts, WorkerScratch *ws,
                        const uint8_t *buf, int64_t len,
                        int64_t exp_parent, int64_t exp_child, int64_t child_before,
                        int64_t p_row0, int64_t c_row0,
                        const AuraMask *exec_mask, const AuraMask *want_mask,
                        AuraColOut *out_cols, int64_t **out_group_counts,
                        const DepthSink *dsink, int use_nt) {
    BookHT *bht = &ws->bht;
    BufR r = {buf, buf + len, 0};
    /* a depth view needs the book after every message; a wide read (aura_file_read_wide) only the level values */
    const int depth_view = dsink != NULL && dsink->depth_k > 0;
    uint64_t stored_p = br_uv(&r);
    if (r.err || (int64_t)stored_p != exp_parent) return AURA_ERR_CORRUPT;
    if (exp_parent == 0) return (r.p == r.end) ? AURA_OK : AURA_ERR_CORRUPT;

    int ladder_slot = -1, snap_slot = -1, n_state_cols = 0;
    int state_slots[MAX_STATE_COLS];
    int state_ord[AURA_MAX_SLOTS];
    memset(state_ord, -1, sizeof(state_ord));
    for (uint32_t i = 0; i < s->num_slots; i++) {
        const AuraSlot *sl = &s->slots[i];
        if (sl->pred_op == AURA_OP_LADDER && ladder_slot < 0) ladder_slot = (int)i;
        if (sl->slot_flags & AURA_SF_SNAP_CLEAR) snap_slot = (int)i;
        if (sl->pred_op == AURA_OP_STATE && n_state_cols < MAX_STATE_COLS) {
            state_ord[i] = n_state_cols;
            state_slots[n_state_cols++] = (int)i;
        }
    }

    int64_t n_parent = exp_parent;
    int64_t n_child  = exp_child;
    int64_t max_rows = (n_parent > n_child ? n_parent : n_child) + 8;
    if (ws_ensure_rows(ws, max_rows) < 0) return AURA_ERR_NOMEM;

    /* State columns whose values are needed: requested, or read by another slot that runs */
    uint8_t keep_state_col[MAX_STATE_COLS] = {0};
    for (int sc = 0; sc < n_state_cols; sc++) {
        uint32_t sidx = (uint32_t)state_slots[sc];
        if (mask_has(want_mask, sidx) && (!out_cols || out_cols[sidx].data)) keep_state_col[sc] = 1;
        for (uint32_t j = sidx + 1; j < s->num_slots && !keep_state_col[sc]; j++) {
            if (!mask_has(exec_mask, j)) continue;
            const AuraSlot *sj = &s->slots[j];
            if (sj->ref_a == sidx || sj->ref_b == sidx || sj->ctx_slot == sidx || sj->cond_slot == sidx)
                keep_state_col[sc] = 1;
        }
    }
    int skip_state = 0; /* ladder mode 2 and no state column needed: the state lanes are skipped, no replay */

    int64_t *col_i64[AURA_MAX_SLOTS]   = {0};
    uint8_t *col_null[AURA_MAX_SLOTS]  = {0};
    uint8_t  col_direct[AURA_MAX_SLOTS] = {0};
    uint8_t  col_emitted[AURA_MAX_SLOTS] = {0};
    uint8_t  slot_needed_later[AURA_MAX_SLOTS] = {0};
    int64_t *gc_local[AURA_MAX_GROUPS] = {0};
    int64_t *res_buf = ws->res_buf;
    uint8_t *spc_buf = ws->spc_buf;
    uint8_t *ctx_buf = ws->ctx_buf;
    int64_t *ladder_res = NULL;
    int ladder_mode = 0;
    int64_t *state_res[MAX_STATE_COLS] = {0};
    uint8_t *state_spc[MAX_STATE_COLS] = {0};
    int rc = AURA_ERR_CORRUPT;

    {
        int any_axis1_exec = (dsink != NULL);
        for (uint32_t j = 0; j < s->num_slots; j++) {
            if (!mask_has(exec_mask, j)) continue;
            const AuraSlot *sj = &s->slots[j];
            if (sj->axis == 1) any_axis1_exec = 1;
            if (sj->ref_a < j) slot_needed_later[sj->ref_a] = 1;
            if (sj->ref_b < j) slot_needed_later[sj->ref_b] = 1;
            if (sj->ctx_slot < j) slot_needed_later[sj->ctx_slot] = 1;
            if ((sj->slot_flags & AURA_SF_OMIT_WHEN_ZERO) && sj->cond_slot < j)
                slot_needed_later[sj->cond_slot] = 1;
        }
        if (any_axis1_exec && snap_slot >= 0) slot_needed_later[snap_slot] = 1;
        if (dsink && dsink->out_ts && s->ts_slot >= 0) slot_needed_later[s->ts_slot] = 1;
    }

    /* Child axis header */
    int64_t init_px[AURA_MAX_GROUPS] = {0};
    int need_child_replay = 0;
    BufR seed_r = r;
    const int seed_groups = (s->key_mode == AURA_KEY_GROUP_PRICE) ? s->num_groups : 1;
    if (s->num_groups > 0) {
        uint64_t stored_c = br_uv(&r);
        if (r.err || (int64_t)stored_c != exp_child) goto fail;
        n_child = (int64_t)stored_c;

        int any_child_exec = (dsink != NULL);
        for (uint32_t i = 0; i < s->num_slots; i++)
            if (s->slots[i].axis == 1 && mask_has(exec_mask, (uint32_t)i)) any_child_exec = 1;

        int gc_missing = 0; /* scratch is per thread and outlives a file: the last one may have had fewer groups */
        for (int g = 0; g < s->num_groups; g++) if (!ws->gc_buf[g]) gc_missing = 1;
        if (any_child_exec && (ws->gc_cap < n_parent || gc_missing)) {
            int64_t gneed = n_parent < 65536 ? 65536 : n_parent;
            if (gneed < ws->gc_cap) gneed = ws->gc_cap;
            for (int g = 0; g < s->num_groups; g++) {
                int64_t *gp = (int64_t *)realloc(ws->gc_buf[g], sizeof(int64_t) * (size_t)gneed);
                if (!gp) { rc = AURA_ERR_NOMEM; goto fail; }
                ws->gc_buf[g] = gp;
            }
            ws->gc_cap = gneed;
        }

        int gc_decoded = 0;
        for (int g = 0; g < s->num_groups; g++) {
            int want_gc = (out_group_counts && out_group_counts[g] != NULL);
            if (any_child_exec || want_gc) {
                gc_decoded = 1;
                gc_local[g] = want_gc ? (out_group_counts[g] + p_row0) : ws->gc_buf[g];
                if (DEC_LANE(&r, gc_local[g], NULL, 0, NULL, 1, n_parent, NULL) < 0) goto fail;
            } else {
                if (skip_lane(&r) < 0) goto fail;
            }
        }

        if (gc_decoded) {
            /* Counts handed to the caller are trusted to add up to the block's child rows (callers repeat
               message values by them), so check them whenever they are decoded, not only for child columns */
            /* every count in 0 ..= C and all of them adding up to C: the same as no running total ever above C
               (the counts are then non-negative), in loops that vectorize */
            uint64_t bad = 0, sum_c = 0;
            for (int g = 0; g < s->num_groups; g++) {
                const int64_t *gcg = gc_local[g];
                if (!gcg) continue;
                for (int64_t m = 0; m < n_parent; m++) {
                    bad |= (uint64_t)(gcg[m] < 0 || gcg[m] > n_child);
                    sum_c += (uint64_t)gcg[m];
                }
            }
            if (bad || sum_c != (uint64_t)n_child) goto fail;
        }

        need_child_replay = depth_view ||
                            (ladder_slot >= 0 && mask_has(exec_mask, (uint32_t)ladder_slot)) ||
                            (n_state_cols > 0 && mask_has(exec_mask, (uint32_t)state_slots[0]));

        /* The seed is checked and stepped over here, and loaded once the ladder mode says whether the replay
           runs (in mode 2 a read of the prices alone does not need the book) */
        seed_r = r;
        if (n_state_cols > 0 && bht_read_seed(&r, bht, seed_groups, n_state_cols, 1, child_before) < 0) goto fail;
        memset(bht->prev_lead_px, 0, sizeof(bht->prev_lead_px));
        memset(bht->has_lead_px, 0, sizeof(bht->has_lead_px));
        if (ladder_slot >= 0 && n_child > 0) {
            for (int g = 0; g < s->num_groups; g++) init_px[g] = br_sv(&r);
            if (r.err) goto fail;
        }
    }

    if (s->num_groups > 0 && ladder_slot >= 0 && n_state_cols > 0 && s->key_mode == AURA_KEY_GROUP_PRICE && n_child > 0) {
        ladder_mode = br_u8(&r);
        if (r.err || ladder_mode > 3 || (ladder_mode == 2 && !(s->slots[ladder_slot].pred_param & AURA_LADDER_LEAD)) ||
            (ladder_mode == 3 && !(s->slots[ladder_slot].pred_param & AURA_LADDER_PREV)))
            goto fail;
    }
    if (ladder_mode >= 2 && need_child_replay && !depth_view) {
        int any = 0;
        for (int sc = 0; sc < n_state_cols; sc++) any |= keep_state_col[sc];
        if (!any) { skip_state = 1; need_child_replay = 0; }
    }
    /* Mode 2 without the depth view: a block that fits replays into direct-indexed arrays (dense_replay), so
       the seed goes to the BookHT only when the replay needs it there */
    int seed_parsed = 0;
    if (s->num_groups > 0 && n_state_cols > 0 && need_child_replay) {
        int prc = seed_parse(&seed_r, ws, seed_groups, n_state_cols, child_before);
        if (prc == -2) { rc = AURA_ERR_NOMEM; goto fail; }
        if (prc < 0) goto fail;
        seed_parsed = 1; /* loaded into the BookHT only if the block replays there (below) */
    }

    /* Read scalar seeds + per-block shift_m1 flags (must read for ALL slots so stream pointer advances!) */
    uint8_t shift_active[AURA_MAX_SLOTS] = {0}, omit_dense[AURA_MAX_SLOTS] = {0};
    int8_t  ref_shift[AURA_MAX_SLOTS] = {0};
    uint8_t fexpr_k[AURA_MAX_SLOTS] = {0};
    int64_t seed0[AURA_MAX_SLOTS] = {0}, seed1[AURA_MAX_SLOTS] = {0};
    for (uint32_t i = 0; i < s->num_slots; i++) {
        const AuraSlot *sl = &s->slots[i];
        int64_t n = (sl->axis == 0) ? n_parent : n_child;
        if (sl->phys_kind == AURA_KIND_BYTES16 || n == 0) continue;

        if ((sl->slot_flags & AURA_SF_OMIT_WHEN_ZERO) && sl->cond_slot < i) {
            uint8_t fb = br_u8(&r);
            if (r.err || fb > 2 || ((fb & 1) && !(sl->slot_flags & AURA_SF_SHIFT_M1))) goto fail;
            shift_active[i] = fb & 1;
            omit_dense[i]   = fb >> 1;
        }

        uint8_t op = sl->pred_op;
        if (op == AURA_OP_STEP || op == AURA_OP_SIGNED_STEP || op == AURA_OP_DIFF_PREV || op == AURA_OP_DELTA_DIFF) {
            seed0[i] = br_sv(&r);
        } else if (op == AURA_OP_FLIP) {
            seed0[i] = br_u8(&r);
            if (seed0[i] > 1) goto fail;
        } else if (op == AURA_OP_GRID) {
            seed0[i] = br_sv(&r);
            if (n >= 2) seed1[i] = br_sv(&r);
        }
        if (op_has_ref_shift(op)) {
            int64_t k = br_sv(&r);
            if (k < -AURA_MAX_REF_SHIFT || k > AURA_MAX_REF_SHIFT) goto fail;
            ref_shift[i] = (int8_t)k;
        }
        if (op == AURA_OP_FLOAT_EXPR) {
            uint8_t e = br_u8(&r);
            if (r.err || e >= FEXPR_KERNELS || (e >= 4 && sl->ref_b == 0xFF)) goto fail;
            fexpr_k[i] = e;
        }
        if (r.err) goto fail;
    }

    /* Phase 1 & 2: Unpack wanted/ancestor lanes; skip unused lanes in 2 instructions! */
    int child_replayed = 0;
    int prices_pending = 0; /* mode 3: the ladder slot's prices are rebuilt by the snapshot replay */
    int last_needed_state = -1;
    for (int sc = 0; sc < n_state_cols; sc++)
        if (mask_has(exec_mask, (uint32_t)state_slots[sc])) last_needed_state = state_slots[sc];
    int lad_needed = (ladder_slot >= 0 && mask_has(exec_mask, (uint32_t)ladder_slot)) ? ladder_slot : -1;
    int replay_trigger_slot = last_needed_state > lad_needed ? last_needed_state : lad_needed;

    for (uint32_t i = 0; i < s->num_slots; i++) {
        const AuraSlot *sl = &s->slots[i];
        int64_t n   = (sl->axis == 0) ? n_parent : n_child;
        int64_t off = (sl->axis == 0) ? p_row0 : c_row0;

        if (!mask_has(exec_mask, i) || (skip_state && state_ord[i] >= 0)) {
            const uint8_t *lane0 = r.p;
            if (i == 0 && ws->slot_bytes) ws->slot_bytes[s->num_slots] += r.p - buf;
            if (skip_lane(&r) < 0) goto fail;
            if (slot_null_lane(sl) && state_ord[i] < 0 && (int)i != ladder_slot && skip_lane(&r) < 0) goto fail;
            if ((sl->slot_flags & AURA_SF_EXCEPTIONS) &&
                dec_exceptions(&r, ws, i, n, NULL, 1, sl->phys_kind == AURA_KIND_INT64) < 0) goto fail;
            if (ws->slot_bytes) ws->slot_bytes[i] += r.p - lane0;
            continue;
        }

        if (sl->phys_kind == AURA_KIND_BYTES16) {
            uint64_t blen = br_uv(&r);
            if (r.err || blen > (uint64_t)(r.end - r.p)) goto fail;
            BufR sub = {r.p, r.p + blen, 0};
            r.p += blen;
            if (sl->slot_flags & AURA_SF_NULLABLE) {
                uint8_t hn = br_u8(&sub);
                if (sub.err || hn > 1) goto fail;
                if (hn) {
                    if (DEC_LANE(&sub, res_buf, NULL, 0, NULL, 1, n, NULL) < 0) goto fail;
                    if (out_cols && mask_has(want_mask, (uint32_t)i) && out_cols[i].nulls) {
                        for (int64_t k = 0; k < n; k++) spc_buf[k] = (uint8_t)(res_buf[k] != 0);
                        emit_nulls_col(spc_buf, n, &out_cols[i], off);
                    }
                } else if (out_cols && mask_has(want_mask, (uint32_t)i)) {
                    emit_nulls_col(NULL, n, &out_cols[i], off);
                }
            } else if (out_cols && mask_has(want_mask, (uint32_t)i)) {
                emit_nulls_col(NULL, n, &out_cols[i], off);
            }
            if (out_cols && mask_has(want_mask, (uint32_t)i) && out_cols[i].data) {
                uint8_t *dst16 = (uint8_t *)out_cols[i].data + 16 * off;
                if (dec_lane_bytes16(&sub, dst16, n) < 0 || sub.p != sub.end) goto fail;
            }
            continue;
        }

        int want_this = (out_cols && mask_has(want_mask, (uint32_t)i) && out_cols[i].data != NULL);
        int want_f64  = want_this ? ((out_cols[i].out_is_f64 & OUT_F64_BITS) != 0) : 0;

        /* Zero-copy direct decode into caller's int64 buffer when eligible! */
        if (want_this && !want_f64 && sl->phys_kind == AURA_KIND_INT64 && n > 0) {
            col_i64[i] = (int64_t *)out_cols[i].data + off;
            col_direct[i] = 1;
        }
        if (sl->slot_flags & AURA_SF_NULLABLE) {
            col_null[i] = ws_get_null(ws, i, n);
            if (!col_null[i]) { rc = AURA_ERR_NOMEM; goto fail; }
        }

        int nctx = 1;
        build_slot_ctx(s, i, n_parent, n_child, col_i64, gc_local, snap_slot, ctx_buf, &nctx);

        if (!col_i64[i] && !(want_this && sl->phys_kind == AURA_KIND_BOOL && !slot_needed_later[i] &&
                             sl->pred_op == AURA_OP_FLIP && !(sl->slot_flags & (AURA_SF_OMIT_WHEN_ZERO | AURA_SF_EXCEPTIONS)))) {
            col_i64[i] = ws_get_col(ws, i, n);
            if (!col_i64[i]) { rc = AURA_ERR_NOMEM; goto fail; }
        }

        /* Coupled OP_LADDER & OP_STATE: batch-decode SIMD residual lanes first, then replay once! */
        if ((int)i == ladder_slot) {
            /* 8 items past the end for ladder_lead_prices, and 4 KiB of room to place the residuals half a
               page away from the prices: they are read right after prices are stored a few rows back, and
               two buffers at the same page offset would make every such load wait on the stores */
            int64_t lneed = (n < 262144 ? 262144 : n) + 8 + 512;
            if (ws->ladder_cap < lneed) {
                int64_t *lp = (int64_t *)realloc(ws->ladder_res, sizeof(int64_t) * (size_t)lneed);
                if (!lp) { rc = AURA_ERR_NOMEM; goto fail; }
                ws->ladder_res = lp;
                ws->ladder_cap = lneed;
            }
            {
                uintptr_t want = ((uintptr_t)col_i64[i] + 2048 - (uintptr_t)ws->ladder_res) & 4095;
                ladder_res = ws->ladder_res + (want >> 3);
            }
            if (DEC_LANE(&r, ladder_res, NULL, 0, nctx > 1 ? ctx_buf : NULL, nctx, n, NULL) < 0) goto fail;
            if (ladder_mode == 2) {
                memset(ladder_res + n, 0, 8 * sizeof(int64_t));
                ladder_lead_prices(s, ladder_res, col_i64[i], gc_local, init_px, n_parent, n);
            } else if (ladder_mode == 3) {
#ifndef AURA_NO_SNAP_REPLAY
                /* a block of snapshots whose quantities are replayed: the merge replay rebuilds each run's prices
                   as it goes (snap_replay), else here */
                int all_snap = need_child_replay && snap_slot >= 0 && col_i64[snap_slot] && s->num_groups == 2 &&
                               n_state_cols > 0 && s->slots[state_slots[0]].ref_a == ladder_slot;
                for (int64_t m = 0; m < n_parent && all_snap; m++) all_snap = col_i64[snap_slot][m] != 0;
                prices_pending = all_snap;
#endif
                if (!prices_pending && ladder_prev_prices(s, ladder_res, col_i64[i], gc_local, init_px, n_parent) < 0) {
                    rc = AURA_ERR_NOMEM; goto fail;
                }
            }
        } else if (state_ord[i] >= 0) {
            int sc = state_ord[i];
            int64_t sneed = n < 262144 ? 262144 : n;
            if (ws->state_cap[sc] < sneed) {
                int64_t *sr = (int64_t *)realloc(ws->state_res[sc], sizeof(int64_t) * (size_t)sneed);
                uint8_t *ss = (uint8_t *)realloc(ws->state_spc[sc], (size_t)sneed);
                if (!sr || !ss) {
                    if (sr) ws->state_res[sc] = sr;
                    if (ss) ws->state_spc[sc] = ss;
                    rc = AURA_ERR_NOMEM; goto fail;
                }
                ws->state_res[sc] = sr; ws->state_spc[sc] = ss;
                ws->state_cap[sc] = sneed;
            }
            state_res[sc] = ws->state_res[sc];
            state_spc[sc] = ws->state_spc[sc];
            memset(state_spc[sc], 0, (size_t)(n ? n : 1));
            if (DEC_LANE(&r, state_res[sc], state_spc[sc], 3, nctx > 1 ? ctx_buf : NULL, nctx, n, NULL) < 0) goto fail;
        } else if ((sl->slot_flags & AURA_SF_OMIT_WHEN_ZERO) && sl->cond_slot < i && col_i64[sl->cond_slot]) {
            const int64_t *cv = col_i64[sl->cond_slot];
            const uint8_t *cn = col_null[sl->cond_slot];
            int64_t act = 0;
            if (omit_dense[i]) act = n;
            else for (int64_t k = 0; k < n; k++)
                if ((!cn || !cn[k]) && cv[k] != 0) act++;
            if (DEC_LANE(&r, res_buf, spc_buf, 1, NULL, 1, act, NULL) < 0) goto fail;
            int64_t p = 0;
            int64_t *xv = col_i64[i];
            for (int64_t k = 0; k < n; k++) {
                if (!omit_dense[i] && ((cn && cn[k]) || cv[k] == 0)) {
                    xv[k] = 0;
                } else {
                    if (spc_buf[p]) {
                        if (col_null[i]) col_null[i][k] = 1;
                        xv[k] = 0;
                    } else {
                        int64_t val = res_buf[p];
                        if (sl->pred_op == AURA_OP_DIFF && sl->ref_a < i && col_i64[sl->ref_a])
                            val = wadd(scale10(col_i64[sl->ref_a][k], ref_shift[i]), val);
                        else if (shift_active[i])
                            val = wadd(val, 1);
                        xv[k] = val;
                    }
                    p++;
                }
            }
        } else {
            /* Standard causal predictors */
            uint8_t op = sl->pred_op;
            int64_t *xv = col_i64[i];
            int is_const = 0;

            if (slot_null_lane(sl)) {
                if (DEC_LANE(&r, res_buf, NULL, 0, NULL, 1, n, NULL) < 0) goto fail;
                for (int64_t k = 0; k < n; k++) {
                    if ((uint64_t)res_buf[k] > 1) goto fail;
                    col_null[i][k] = (uint8_t)res_buf[k];
                }
            }

            if (op == AURA_OP_RAW) {
                if (DEC_LANE(&r, xv, spc_buf, 1, nctx > 1 ? ctx_buf : NULL, nctx, n, NULL) < 0) goto fail;
                if (col_null[i]) { memcpy(col_null[i], spc_buf, (size_t)n); null_fill(xv, col_null[i], n, 1); }
            } else if (op == AURA_OP_STEP) {
                if (n > 1 && DEC_LANE(&r, xv + 1, NULL, 0, nctx > 1 ? ctx_buf : NULL, nctx, n - 1, &is_const) < 0) goto fail;
                else if (n <= 1 && skip_lane(&r) < 0) goto fail; /* the encoder writes a lane even for 0 rows */
                if (n > 0) simd_prefix_sum_i64(xv, n, seed0[i], is_const);
            } else if (op == AURA_OP_GRID) {
                if (n > 2 && DEC_LANE(&r, res_buf, NULL, 0, nctx > 1 ? ctx_buf : NULL, nctx, n - 2, &is_const) < 0) goto fail;
                else if (n <= 2 && skip_lane(&r) < 0) goto fail;
                if (n >= 1) xv[0] = seed0[i];
                if (n >= 2) xv[1] = seed1[i];
                if (n > 2 && is_const && res_buf[0] == 0) {
                    /* Fixed-interval grid (d2 == 0): pure constant step ramp! */
                    int64_t step = wdiff(seed1[i], seed0[i]);
                    xv[1] = step;
                    simd_prefix_sum_i64(xv, n, seed0[i], 1);
                } else {
                    int64_t d1 = n >= 2 ? wdiff(seed1[i], seed0[i]) : 0;
                    for (int64_t k = 2; k < n; k++) {
                        d1 = wadd(d1, res_buf[k - 2]);
                        xv[k] = wadd(xv[k - 1], d1);
                    }
                }
            } else if (op == AURA_OP_SIGNED_STEP) {
                if (n > 1 && DEC_LANE(&r, res_buf, NULL, 0, nctx > 1 ? ctx_buf : NULL, nctx, n - 1, NULL) < 0) goto fail;
                else if (n <= 1 && skip_lane(&r) < 0) goto fail;
                if (n > 0) xv[0] = seed0[i];
                const int64_t *restrict sd = col_i64[sl->ref_a];
                int64_t acc = seed0[i];
                for (int64_t k = 1; k < n; k++) {
                    uint64_t neg = 0ULL - (uint64_t)(sd[k] != 0);
                    int64_t d = (int64_t)(((uint64_t)res_buf[k - 1] ^ neg) - neg);
                    acc = wadd(acc, d);
                    xv[k] = acc;
                }
            } else if (op == AURA_OP_FLIP) {
                if (n > 1 && DEC_LANE(&r, res_buf, NULL, 0, nctx > 1 ? ctx_buf : NULL, nctx, n - 1, &is_const) < 0) goto fail;
                else if (n <= 1 && skip_lane(&r) < 0) goto fail;
                if (want_this && sl->phys_kind == AURA_KIND_BOOL && !slot_needed_later[i] &&
                    !(sl->slot_flags & (AURA_SF_OMIT_WHEN_ZERO | AURA_SF_EXCEPTIONS))) {
                    /* straight into the caller's buffer, as bytes or as a bitmap */
                    int want_bmap = (out_cols[i].out_is_f64 & AURA_OUT_BITMAP_VALS) && ((off & 7) == 0);
                    if (n == 0) {
                        /* nothing to produce */
                    } else if (is_const && n > 1 && res_buf[0] == 0) {
                        int v0 = (int)(seed0[i] & 1);
                        if (want_bmap) pack_u8_to_bitmap(NULL, n, (uint8_t *)out_cols[i].data + (off >> 3), v0, 0);
                        else memset((uint8_t *)out_cols[i].data + off, v0, (size_t)n);
                    } else if (n == 1) {
                        uint8_t v0 = (uint8_t)(seed0[i] & 1);
                        if (want_bmap) ((uint8_t *)out_cols[i].data)[off >> 3] = v0;
                        else ((uint8_t *)out_cols[i].data)[off] = v0;
                    } else {
                        memmove(res_buf + 1, res_buf, sizeof(int64_t) * (size_t)(n - 1));
                        if (want_bmap) {
                            res_buf[0] = seed0[i] & 1;
                            simd_prefix_xor_bitmap(res_buf, (uint8_t *)out_cols[i].data + (off >> 3), n);
                        } else {
                            simd_prefix_xor_u8(res_buf, (uint8_t *)out_cols[i].data + off, n, (uint8_t)seed0[i]);
                        }
                    }
                    emit_nulls_col(col_null[i], n, &out_cols[i], off);
                    col_emitted[i] = 1;
                } else if (n == 0) {
                    /* nothing to produce */
                } else if (is_const && n > 1 && res_buf[0] == 0) {
                    int64_t v0 = seed0[i] & 1;
                    for (int64_t k = 0; k < n; k++) xv[k] = v0;
                } else {
                    /* Fast VPCLMULQDQ + VPSHUFB prefix-XOR into spc_buf, then widen/emit */
                    memmove(res_buf + 1, res_buf, sizeof(int64_t) * (size_t)(n - 1));
                    simd_prefix_xor_u8(res_buf, spc_buf, n, (uint8_t)seed0[i]);
                    for (int64_t k = 0; k < n; k++) xv[k] = spc_buf[k];
                }
            } else if (op == AURA_OP_DIFF) {
                if (DEC_LANE(&r, res_buf, spc_buf, 1, nctx > 1 ? ctx_buf : NULL, nctx, n, &is_const) < 0) goto fail;
                const int64_t *restrict va = col_i64[sl->ref_a];
                if (ref_shift[i] == 0) {
                    if (is_const && res_buf[0] == 0 && !col_null[i])
                        memcpy(xv, va, sizeof(int64_t) * (size_t)n);
                    else
                        for (int64_t k = 0; k < n; k++) xv[k] = wadd(va[k], res_buf[k]);
                } else {
                    int ks = ref_shift[i];
                    for (int64_t k = 0; k < n; k++) xv[k] = wadd(scale10(va[k], ks), res_buf[k]);
                }
                if (col_null[i]) { memcpy(col_null[i], spc_buf, (size_t)n); null_fill(xv, col_null[i], n, 1); }
            } else if (op == AURA_OP_DIFF_PREV) {
                if (n > 1 && DEC_LANE(&r, res_buf, NULL, 0, nctx > 1 ? ctx_buf : NULL, nctx, n - 1, NULL) < 0) goto fail;
                else if (n <= 1 && skip_lane(&r) < 0) goto fail;
                if (n > 0) xv[0] = seed0[i];
                const int64_t *restrict va = col_i64[sl->ref_a];
                if (ref_shift[i] == 0) {
                    for (int64_t k = 1; k < n; k++) xv[k] = wadd(va[k - 1], res_buf[k - 1]);
                } else {
                    int ks = ref_shift[i];
                    for (int64_t k = 1; k < n; k++) xv[k] = wadd(scale10(va[k - 1], ks), res_buf[k - 1]);
                }
            } else if (op == AURA_OP_CLAMP_HI) {
                if (DEC_LANE(&r, res_buf, NULL, 0, nctx > 1 ? ctx_buf : NULL, nctx, n, NULL) < 0) goto fail;
                const int64_t *restrict va = col_i64[sl->ref_a], *restrict vb = col_i64[sl->ref_b];
                if (ref_shift[i] == 0) {
                    for (int64_t k = 0; k < n; k++) xv[k] = wadd(va[k] > vb[k] ? va[k] : vb[k], res_buf[k]);
                } else {
                    int ks = ref_shift[i];
                    for (int64_t k = 0; k < n; k++) xv[k] = wadd(scale10(va[k] > vb[k] ? va[k] : vb[k], ks), res_buf[k]);
                }
            } else if (op == AURA_OP_CLAMP_LO) {
                if (DEC_LANE(&r, res_buf, NULL, 0, nctx > 1 ? ctx_buf : NULL, nctx, n, NULL) < 0) goto fail;
                const int64_t *restrict va = col_i64[sl->ref_a], *restrict vb = col_i64[sl->ref_b];
                if (ref_shift[i] == 0) {
                    for (int64_t k = 0; k < n; k++) xv[k] = wdiff(va[k] < vb[k] ? va[k] : vb[k], res_buf[k]);
                } else {
                    int ks = ref_shift[i];
                    for (int64_t k = 0; k < n; k++) xv[k] = wdiff(scale10(va[k] < vb[k] ? va[k] : vb[k], ks), res_buf[k]);
                }
            } else if (op == AURA_OP_PRODUCT) {
                if (DEC_LANE(&r, res_buf, NULL, 0, nctx > 1 ? ctx_buf : NULL, nctx, n, &is_const) < 0) goto fail;
                const int64_t *restrict va = col_i64[sl->ref_a], *restrict vb = col_i64[sl->ref_b];
                int eff_shift = (int)s->slots[sl->ref_a].scale + (int)s->slots[sl->ref_b].scale - (int)sl->scale - ref_shift[i];
                if (is_const && res_buf[0] == 0) {
                    for (int64_t k = 0; k < n; k++) xv[k] = eval_product_pred(va[k], vb[k], eff_shift);
                } else {
                    for (int64_t k = 0; k < n; k++)
                        xv[k] = wadd(eval_product_pred(va[k], vb[k], eff_shift), res_buf[k]);
                }
            } else if (op == AURA_OP_KEY_STEP || op == AURA_OP_KEY_STATE) {
                int kst = op == AURA_OP_KEY_STATE;
                if (kst) memset(spc_buf, 0, (size_t)(n ? n : 1));
                if (DEC_LANE(&r, res_buf, kst ? spc_buf : NULL, kst ? 3 : 0, nctx > 1 ? ctx_buf : NULL, nctx, n, NULL) < 0)
                    goto fail;
                int krc = key_rebuild(op, xv, col_i64[sl->ref_a], n, res_buf, spc_buf);
                if (krc == -2) { rc = AURA_ERR_NOMEM; goto fail; }
            } else if (op == AURA_OP_DELTA_DIFF) {
                if (n > 1 && DEC_LANE(&r, xv + 1, NULL, 0, nctx > 1 ? ctx_buf : NULL, nctx, n - 1, &is_const) < 0) goto fail;
                else if (n <= 1 && skip_lane(&r) < 0) goto fail;
                if (n == 1) {
                    xv[0] = seed0[i];
                } else if (n > 1) {
                    const int64_t *restrict va = col_i64[sl->ref_a];
                    int ks = ref_shift[i];
                    simd_prefix_sum_i64(xv, n, wdiff(seed0[i], scale10(va[0], ks)), is_const);
                    if (ks == 0) {
                        for (int64_t k = 0; k < n; k++) xv[k] = wadd(xv[k], va[k]);
                    } else if (ks > 0) {
                        uint64_t mul = P10U[ks];
                        for (int64_t k = 0; k < n; k++) xv[k] = wadd(xv[k], (int64_t)((uint64_t)va[k] * mul));
                    } else {
                        for (int64_t k = 0; k < n; k++) xv[k] = wadd(xv[k], scale10(va[k], ks));
                    }
                }
            } else if (op == AURA_OP_FLOAT_EXPR) {
                if (DEC_LANE(&r, res_buf, NULL, 0, nctx > 1 ? ctx_buf : NULL, nctx, n, NULL) < 0) goto fail;
                const AuraSlot *sa = &s->slots[sl->ref_a], *sb = sl->ref_b != 0xFF ? &s->slots[sl->ref_b] : NULL;
                const int64_t *va = col_i64[sl->ref_a], *vb = sb ? col_i64[sl->ref_b] : NULL;
                for (int64_t k = 0; k < n; k++)
                    xv[k] = fexpr_unord(sl, wadd(fexpr_row(sl, fexpr_k[i], sa, va, sb, vb, k), res_buf[k]));
            }
            if (sl->slot_flags & AURA_SF_EXCEPTIONS) {
                int erc = dec_exceptions(&r, ws, i, n, col_null[i], 0, sl->phys_kind == AURA_KIND_INT64);
                if (erc == -2) { rc = AURA_ERR_NOMEM; goto fail; }
                if (erc < 0) goto fail;
            }
        }

        /* Execute fused L2-cache replay once all needed OP_LADDER + OP_STATE lanes are unpacked! */
        if (!child_replayed && need_child_replay && (int)i == replay_trigger_slot) {
            child_replayed = 1;
            int px_scale  = (ladder_slot >= 0) ? s->slots[ladder_slot].scale : 0;
            int qty_scale = (n_state_cols > 0) ? s->slots[state_slots[0]].scale : 0;
            double p10_px = P10D[px_scale <= 22 ? px_scale : 0];
            double p10_qt = P10D[qty_scale <= 22 ? qty_scale : 0];
            int32_t dk = dsink ? dsink->depth_k : 0;
            int64_t top_bpx[64], top_bqt[64], top_apx[64], top_aqt[64];

            if (dsink && dsink->out_ts && s->ts_slot >= 0 && col_i64[s->ts_slot])
                memcpy(dsink->out_ts + p_row0, col_i64[s->ts_slot], sizeof(int64_t) * (size_t)n_parent);
            if (dsink && dsink->out_ts_nulls) {
                if (s->ts_slot >= 0 && col_null[s->ts_slot])
                    memcpy(dsink->out_ts_nulls + p_row0, col_null[s->ts_slot], (size_t)n_parent);
                else
                    memset(dsink->out_ts_nulls + p_row0, 0, (size_t)n_parent);
            }

            /* Replay dispatch (no hashing where it can be avoided):
               - a block made only of snapshots: the merge replay (snap_replay, two-sided price books);
               - any other narrow block, or a snapshot block the merge replay hands back: dense_replay for
                 blocks in modes 2 and 3 without snapshots (prices known, one row loop), flat_replay for the
                 rest (prices of modes 0 and 1 rebuilt in the pass, snapshots by generation);
               - a block whose keys spread too wide: the BookHT (generic replay below). */
            int dense_done = 0, snap_done = 0;
            const int64_t *snapv = (snap_slot >= 0 && col_i64[snap_slot]) ? col_i64[snap_slot] : NULL;
            int has_snap = 0, all_snap = snapv != NULL && n_parent > 0;
            if (snapv)
                for (int64_t m = 0; m < n_parent; m++) { int z = snapv[m] != 0; has_snap |= z; all_snap &= z; }
#ifndef AURA_NO_SNAP_REPLAY /* builds without the merge replay (the tests compare the replays) */
            if (all_snap && seed_parsed && s->num_groups == 2 && s->key_mode == AURA_KEY_GROUP_PRICE &&
                ladder_slot >= 0 && ladder_res && n_state_cols > 0 && s->slots[state_slots[0]].ref_a == ladder_slot) {
                int ok = 1;
                for (int sc = 0; sc < n_state_cols && ok; sc++) ok = state_res[sc] != NULL;
                if (ok) {
                    SnapJob SJ = {
                        .s = s, .n_parent = n_parent, .n_child = n_child, .gc = gc_local, .ladder_res = ladder_res,
                        .ladder_mode = ladder_mode, .init_px = init_px, .nsc = n_state_cols,
                        .state_res = state_res, .state_spc = state_spc, .px_out = col_i64[ladder_slot],
                        .dsink = dsink, .p_row0 = p_row0, .p10_px = p10_px, .p10_qt = p10_qt,
                        .rebuild3 = prices_pending
                    };
                    for (int sc = 0; sc < n_state_cols; sc++)
                        SJ.st_out[sc] = keep_state_col[sc] ? col_i64[state_slots[sc]] : NULL;
                    int src = snap_replay(ws, &SJ);
                    if (src == -2) { rc = AURA_ERR_NOMEM; goto fail; }
                    /* else (1: not in book order, or parked prices too wide) the replays below start again from
                       the seed; the outputs are all written again there */
                    snap_done = src == 0;
                }
            }
#endif
            /* mode-3 prices left to the merge replay that it did not take: rebuilt now */
            if (!snap_done && prices_pending &&
                ladder_prev_prices(s, ladder_res, col_i64[ladder_slot], gc_local, init_px, n_parent) < 0) {
                rc = AURA_ERR_NOMEM; goto fail;
            }
            if (!snap_done && seed_parsed && n_state_cols > 0 && state_res[0] && s->key_mode == AURA_KEY_GROUP_PRICE &&
                n_child > 0) {
                int64_t *sout[MAX_STATE_COLS] = {0};
                for (int sc = 0; sc < n_state_cols; sc++)
                    if (keep_state_col[sc]) sout[sc] = col_i64[state_slots[sc]];
                const int64_t *keys = col_i64[s->slots[state_slots[0]].ref_a];
                int drc;
                if (ladder_mode >= 2 && !has_snap)
                    drc = dense_replay(s, ws, n_parent, n_child, gc_local, keys, n_state_cols, state_res, state_spc,
                                       sout, depth_view ? dsink : NULL, p_row0, p10_px, p10_qt);
                else
                    drc = flat_replay(s, ws, n_parent, n_child, gc_local,
                                      ladder_slot >= 0 && ladder_res && ladder_mode < 2, ladder_mode,
                                      ladder_slot >= 0 ? col_i64[ladder_slot] : NULL, ladder_res, init_px, keys, snapv,
                                      n_state_cols, state_res, state_spc, sout, depth_view ? dsink : NULL, p_row0,
                                      p10_px, p10_qt);
                if (drc == -2) { rc = AURA_ERR_NOMEM; goto fail; }
                dense_done = drc == 1;
            }
            if (seed_parsed && !dense_done && !snap_done && seed_to_bht(ws, bht, seed_groups, n_state_cols) < 0) {
                rc = AURA_ERR_NOMEM; goto fail;
            }

            int64_t pos = 0;
            /* best prices and their window serve the ladder (modes 0 and 1) and the depth view */
            const int group_price = s->key_mode == AURA_KEY_GROUP_PRICE && (ladder_mode < 2 || depth_view);
            const int rebuild_px = ladder_mode < 2;
            for (int64_t m = 0; m < ((dense_done || snap_done) ? 0 : n_parent); m++) {
                int is_snap = (snap_slot >= 0 && col_i64[snap_slot] && col_i64[snap_slot][m] != 0);
                if (is_snap) bht->gen++;
                /* Snapshot message: what bht_finish_snapshot would find, gathered while the levels go by (see
                   below); valid while no level is touched twice and resting prices come best first */
                int64_t snap_live0 = bht->nlive, snap_touched_live = 0;
                int snap_slow = !(n_state_cols > 0 && state_res[0]);
                int64_t snap_best[2] = {0, 0};
                int snap_have[2] = {0, 0};
                uint64_t snap_bits[2][4] = {{0}};
                for (int g = 0; g < s->num_groups; g++) {
                    int64_t cnt = gc_local[g][m];
                    if (cnt > 0) {
                        int dir = s->group_dirs[g];
                        if (dir == 0) dir = (g == 0 && s->num_groups >= 2) ? -1 : 1;

                        if (rebuild_px && ladder_slot >= 0 && ladder_res) {
                            int64_t *px = col_i64[ladder_slot] + pos;
                            int64_t r0  = ladder_res[pos];
                            if (n_state_cols > 0 && s->key_mode == AURA_KEY_GROUP_PRICE && g < 2 && bht->has_best[g]) {
                                px[0] = (g == 0) ? wdiff(bht->best_px[0], r0) : wadd(bht->best_px[1], r0);
                            } else if (bht->has_lead_px[g]) {
                                px[0] = (dir < 0) ? wdiff(bht->prev_lead_px[g], r0) : wadd(bht->prev_lead_px[g], r0);
                            } else {
                                px[0] = wadd(init_px[g], r0);
                            }
                            bht->prev_lead_px[g] = px[0];
                            bht->has_lead_px[g]  = 1;
                            for (int64_t k = 1; k < cnt; k++) {
                                int64_t pg = (ladder_mode && g < 2) ? bht_next_gap(bht, g, px[k - 1]) : 1;
                                px[k] = (dir < 0)
                                    ? wdiff(px[k - 1], wadd(ladder_res[pos + k], pg))
                                    : wadd(px[k - 1], wadd(ladder_res[pos + k], pg));
                            }
                        }

                        if (n_state_cols > 0 && state_res[0]) {
                            uint8_t kg = (s->key_mode == AURA_KEY_GROUP_PRICE) ? (uint8_t)g : 0;
                            int key_slot = s->slots[state_slots[0]].ref_a;
                            const int64_t *keys = col_i64[key_slot] + pos;
                            for (int64_t k = 0; k < cnt; k++) {
                                BookEnt *e = bht_get_or_insert(bht, kg, keys[k]);
                                if (!e) { rc = AURA_ERR_NOMEM; goto fail; }
                                if (is_snap) {
                                    snap_slow |= e->gen == bht->gen;           /* touched twice */
                                    snap_touched_live += e->live_pos != 0;     /* resting before the message */
                                    e->gen = bht->gen;
                                }
                                for (int sc = 0; sc < n_state_cols; sc++) {
                                    int sidx = state_slots[sc];
                                    if (!state_res[sc]) continue;
                                    /* 0: cur + residual, 1: zero, 2: previous value, 3: unchanged (selects:
                                       the codes are mixed item by item) */
                                    uint8_t spc = state_spc[sc][pos + k];
                                    int64_t cur = e->curr[sc], prv = e->prev[sc];
                                    int64_t nv = wadd(cur, state_res[sc][pos + k]);
                                    nv = spc == 1 ? 0 : nv;
                                    nv = spc == 2 ? prv : nv;
                                    nv = spc == 3 ? cur : nv;
                                    e->prev[sc] = spc == 3 ? prv : cur;
                                    e->curr[sc] = nv;
                                    if (keep_state_col[sc]) col_i64[sidx][pos + k] = nv;
                                }
                                bht_sync_live(bht, e);
                                if (!is_snap && group_price && g < 2)
                                    bht_update_bbo(bht, g, keys[k], e->curr[0]);
                                if (is_snap && group_price && g < 2 && e->curr[0] > 0) {
                                    int64_t key = keys[k];
                                    if (!snap_have[g]) { snap_best[g] = key; snap_have[g] = 1; }
                                    else if (g == 0 ? key > snap_best[0] : key < snap_best[1]) snap_slow = 1;
                                    uint64_t d = (g == 0) ? (uint64_t)snap_best[0] - (uint64_t)key
                                                          : (uint64_t)key - (uint64_t)snap_best[1];
                                    if (d < 256) snap_bits[g][d >> 6] |= 1ULL << (d & 63);
                                }
                            }
                        }
                        pos += cnt;
                    }
                }
                if (is_snap && n_state_cols > 0 && snap_slow) {
                    bht_finish_snapshot(bht, n_state_cols, group_price, s->num_groups);
                } else if (is_snap && n_state_cols > 0) {
                    /* Every level of the message was touched once, so the resting levels the snapshot did not
                       list are the snap_live0 - snap_touched_live untouched ones: evict them as
                       bht_finish_snapshot does (from the end of the live list, so the list ends up the same) and
                       stop there. The resting levels are then exactly the ones gathered above, and their best
                       price came first on each side, so the masks gathered against it are the full rebuild. */
                    int64_t stale = snap_live0 - snap_touched_live;
                    for (int64_t q = bht->nlive - 1; q >= 0 && stale > 0; q--) {
                        BookEnt *e = &bht->t[bht->live[q]];
                        if (e->gen == bht->gen) continue;
                        for (int sc = 0; sc < n_state_cols; sc++) { e->prev[sc] = e->curr[sc]; e->curr[sc] = 0; }
                        bht_sync_live(bht, e);
                        stale--;
                    }
                    if (group_price) {
                        for (int g = 0; g < 2 && g < s->num_groups; g++) {
                            bht->has_best[g] = (uint8_t)snap_have[g];
                            bht->best_px[g]  = snap_have[g] ? snap_best[g] : 0;
                            memcpy(bht->bbo_bits[g], snap_bits[g], 32);
                        }
                    }
                }

                /* Emit materialized Top-K BBO / Depth snapshot for parent message m */
                if (dk > 0) {
                    int32_t dcap = dk <= 64 ? dk : 64;
                    bht_extract_top_k(bht, 0, dcap, top_bpx, top_bqt);
                    bht_extract_top_k(bht, 1, dcap, top_apx, top_aqt);
                    int64_t base = (p_row0 + m) * dk;
                    if (dsink->as_float) {
                        double *obp = (double *)dsink->bid_px + base, *obq = (double *)dsink->bid_qty + base;
                        double *oap = (double *)dsink->ask_px + base, *oaq = (double *)dsink->ask_qty + base;
                        for (int32_t d = 0; d < dcap; d++) {
                            obp[d] = (top_bpx[d] == INT64_MIN) ? NAN : ((double)top_bpx[d] / p10_px);
                            obq[d] = (double)top_bqt[d] / p10_qt;
                            oap[d] = (top_apx[d] == INT64_MIN) ? NAN : ((double)top_apx[d] / p10_px);
                            oaq[d] = (double)top_aqt[d] / p10_qt;
                        }
                    } else {
                        memcpy((int64_t *)dsink->bid_px + base, top_bpx, sizeof(int64_t) * (size_t)dcap);
                        memcpy((int64_t *)dsink->bid_qty + base, top_bqt, sizeof(int64_t) * (size_t)dcap);
                        memcpy((int64_t *)dsink->ask_px + base, top_apx, sizeof(int64_t) * (size_t)dcap);
                        memcpy((int64_t *)dsink->ask_qty + base, top_aqt, sizeof(int64_t) * (size_t)dcap);
                    }
                }
            }
        }
    }

    if (r.err || r.p != r.end) goto fail;

    /* Emit requested columns into caller buffers */
    if (out_cols) {
        for (uint32_t i = 0; i < s->num_slots; i++) {
            if (!mask_has(want_mask, (uint32_t)i) || col_emitted[i]) continue;
            const AuraSlot *sl = &s->slots[i];
            if (sl->phys_kind == AURA_KIND_BYTES16 || !out_cols[i].data) continue;
            int64_t n   = (sl->axis == 0) ? n_parent : n_child;
            int64_t off = (sl->axis == 0) ? p_row0 : c_row0;
            if (sl->phys_kind == AURA_KIND_BOOL) {
                const int64_t *xv = col_i64[i];
                if ((out_cols[i].out_is_f64 & AURA_OUT_BITMAP_VALS) && ((off & 7) == 0)) {
                    for (int64_t k = 0; k < n; k++) spc_buf[k] = (uint8_t)(xv[k] != 0);
                    pack_u8_to_bitmap(spc_buf, n, (uint8_t *)out_cols[i].data + (off >> 3), 0, 0);
                } else {
                    uint8_t *dst = (uint8_t *)out_cols[i].data + off;
                    for (int64_t k = 0; k < n; k++) dst[k] = (uint8_t)(xv[k] != 0);
                }
                emit_nulls_col(col_null[i], n, &out_cols[i], off);
            } else if (sl->phys_kind == AURA_KIND_STR) {
                /* A present row must hold a valid id; NULL / omitted rows carry a forward-filled (or 0) value,
                   so they may also be 0 in an empty dictionary. */
                int32_t *dst = (int32_t *)out_cols[i].data + off;
                const int64_t *xv = col_i64[i];
                uint64_t lim = (uint64_t)str_counts[i], lim_absent = lim ? lim : 1;
                const uint8_t *nl = col_null[i];
                const int64_t *cv = NULL;
                const uint8_t *cn = NULL;
                if ((sl->slot_flags & AURA_SF_OMIT_WHEN_ZERO) && sl->cond_slot < i && col_i64[sl->cond_slot]) {
                    cv = col_i64[sl->cond_slot];
                    cn = col_null[sl->cond_slot];
                }
                for (int64_t k = 0; k < n; k++) {
                    int absent = (nl && nl[k]) || (cv && ((cn && cn[k]) || cv[k] == 0));
                    if ((uint64_t)xv[k] >= (absent ? lim_absent : lim)) { rc = AURA_ERR_CORRUPT; goto fail; }
                    dst[k] = (int32_t)xv[k];
                }
                emit_nulls_col(col_null[i], n, &out_cols[i], off);
            } else if (col_direct[i]) {
                emit_nulls_col(col_null[i], n, &out_cols[i], off);
                if (sl->slot_flags & AURA_SF_EXCEPTIONS) {
                    rc = apply_int_exceptions(ws, i, col_i64[i], sl->scale, &out_cols[i], off, n);
                    if (rc != AURA_OK) goto fail;
                }
            } else {
                int exc = (sl->slot_flags & AURA_SF_EXCEPTIONS) != 0;
                int wide = exc && sl->phys_kind == AURA_KIND_INT64;
                /* a double's exceptions cannot be ticks: such a FLOAT64 slot is only handed out as doubles */
                if (exc && !wide && !(out_cols[i].out_is_f64 & OUT_F64_BITS)) { rc = AURA_ERR_ARGS; goto fail; }
                emit_numeric_col(col_i64[i], col_null[i], n, sl->scale, out_cols[i].out_is_f64,
                                 out_cols[i].data, out_cols[i].nulls, off, use_nt);
                if (wide) {
                    rc = apply_int_exceptions(ws, i, col_i64[i], sl->scale, &out_cols[i], off, n);
                    if (rc != AURA_OK) goto fail;
                } else if (exc && ws->exc_n[i] > 0) {
                    apply_exceptions(ws, i, col_i64[i], sl->scale, (double *)out_cols[i].data + off);
                }
            }
        }
    }

    /* Wide view: level slots as one column per level, converted in place first */
    if (dsink && dsink->wide_cols[0] + dsink->wide_cols[1] > 0) {
        for (uint32_t i = 0; i < s->num_slots; i++) {
            if (!dsink->wide_out[i] || s->slots[i].axis != 1 || !col_i64[i]) continue;
            const AuraSlot *sl = &s->slots[i];
            const uint64_t *x = (const uint64_t *)col_i64[i];
            uint64_t empty = 0;
            if (dsink->wide_f64[i]) {
                emit_numeric_col(col_i64[i], NULL, n_child, sl->scale, 1, res_buf, NULL, 0, 0);
                x = (const uint64_t *)res_buf;
                double nan = NAN;
                memcpy(&empty, &nan, 8);
            }
            rc = wide_scatter(x, n_parent, n_child, gc_local, dsink->wide_cols, dsink->wide_out[i],
                              dsink->wide_absent[i], p_row0, empty);
            if (rc != AURA_OK) goto fail;
        }
    }

    rc = AURA_OK;

fail:
    return rc;
}
#undef DEC_LANE

/* =========================================================================
   11. Container Writer (AuraWriter) & Reader (AuraFile) + Persistent Thread Pool
   ========================================================================= */

typedef struct {
    char    *key;
    uint8_t *val;
    uint32_t len;
} MetaKV;

/* ---- String dictionaries ------------------------------------------------------------------------
   Layout of one STR slot's dictionary record in the dictionary section (docs/SPEC.md 2.2):
     uv count | uv total_bytes | uv body_len | body | u32 rec_crc32 (CRC-32 of everything before it)
     body = chunks, each: uv n (1..DICT_CHUNK_MAX) | u8 byte_mode (0/1) |
                          lane prefix_len[n] | lane len_delta[n] | lane suffix_bytes[sum of suffix lengths]
   Entries are front-coded against the previous entry of the same chunk (the first one against "");
   wdict_encode below defines the lanes. */

#define DICT_CHUNK_MAX   65536          /* entries per chunk */
#define DICT_CHUNK_BYTES (1LL << 20)    /* a chunk also ends once its suffix bytes reach 1 MiB */
#define DICT_MIN_CHUNK   8              /* smallest possible chunk: uv n + mode + three 2-byte lanes */
#define DICT_SLACK       (1ULL << 26)   /* decoder memory bound: total_bytes + 8 * count <= */
#define DICT_RATIO       4096ULL        /*   DICT_SLACK + DICT_RATIO * body_len */
#define AURA_TRAILER_LEN 32
#define AURA_MIN_FILE    (16 + AURA_TRAILER_LEN)

/* Writer side: entries in one byte arena + int64 offsets (Arrow layout), open-addressing hash table. */
typedef struct {
    uint8_t  *bytes;
    int64_t   nbytes, cap_bytes;
    int64_t  *offs;       /* count + 1 entries, offs[0] = 0 */
    int64_t   count, cap_offs;
    uint64_t *table;      /* (hash32 << 32) | (id + 1); 0 = empty slot */
    uint64_t  tmask;      /* table size - 1 */
} WDict;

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

static uint64_t dict_hash(const uint8_t *p, int64_t n) {
    uint64_t h = 0x9E3779B97F4A7C15ULL ^ ((uint64_t)n * 0xC2B2AE3D27D4EB4FULL);
    while (n >= 8) {
        uint64_t v;
        memcpy(&v, p, 8);
        h ^= v * 0x87C37B91114253D5ULL;
        h = ((h << 31) | (h >> 33)) * 0x4CF5AD432745937FULL;
        p += 8;
        n -= 8;
    }
    if (n > 0) {
        uint64_t v = 0;
        memcpy(&v, p, (size_t)n);
        h ^= v * 0x87C37B91114253D5ULL;
    }
    h ^= h >> 33; h *= 0xFF51AFD7ED558CCDULL;
    h ^= h >> 33; h *= 0xC4CEB9FE1A85EC53ULL;
    h ^= h >> 33;
    return h;
}

static void wdict_free(WDict *d) {
    free(d->bytes);
    free(d->offs);
    free(d->table);
    memset(d, 0, sizeof(*d));
}

static int wdict_grow_table(WDict *d) {
    uint64_t ncap = d->table ? (d->tmask + 1) * 2 : 1024;
    uint64_t *nt = (uint64_t *)calloc((size_t)ncap, sizeof(uint64_t));
    if (!nt) return AURA_ERR_NOMEM;
    uint64_t nm = ncap - 1;
    if (d->table) {
        for (uint64_t j = 0; j <= d->tmask; j++) {
            uint64_t e = d->table[j];
            if (!e) continue;
            uint64_t k = (e >> 32) & nm;
            while (nt[k]) k = (k + 1) & nm;
            nt[k] = e;
        }
    }
    free(d->table);
    d->table = nt;
    d->tmask = nm;
    return AURA_OK;
}

static int wdict_reserve(WDict *d, int64_t add_bytes) {
    if (d->count + 2 > d->cap_offs) {
        int64_t nc = d->cap_offs ? d->cap_offs * 2 : 1024;
        int64_t *no = (int64_t *)realloc(d->offs, sizeof(int64_t) * (size_t)nc);
        if (!no) return AURA_ERR_NOMEM;
        if (!d->offs) no[0] = 0;
        d->offs = no;
        d->cap_offs = nc;
    }
    if (add_bytes > INT64_MAX / 4 - d->nbytes) return AURA_ERR_OVERFLOW;
    if (!d->bytes || d->nbytes + add_bytes > d->cap_bytes) {
        int64_t nc = d->cap_bytes ? d->cap_bytes : 4096;
        while (nc < d->nbytes + add_bytes) nc *= 2;
        uint8_t *nb = (uint8_t *)realloc(d->bytes, (size_t)nc);
        if (!nb) return AURA_ERR_NOMEM;
        d->bytes = nb;
        d->cap_bytes = nc;
    }
    return AURA_OK;
}

/* Encode one dictionary record (see layout above) and append it to out.
   Per chunk: P[j] = prefix shared with entry j-1, D[j] = len(j) - len(j-1) (entry -1 = ""), and the suffix
   bytes either raw (mode 0) or as byte - previous entry's byte at the same position, 0 past its end (mode 1).
   The encoder codes both byte lanes and keeps the smaller. No CF_COPY anywhere: in text, short-distance
   repeats are frequent enough to switch copies on and the copy symbols then cost more than they save. */
static int wdict_encode(const WDict *d, BufW *out, int profile) {
    BufW body = {0}, lw0 = {0}, lw1 = {0};
    int64_t *pre = NULL, *dlen = NULL, *bv0 = NULL, *bv1 = NULL;
    int64_t bv_cap = 0;
    int rc = AURA_OK;
    if (d->count > 0) {
        int64_t cmax = d->count < DICT_CHUNK_MAX ? d->count : DICT_CHUNK_MAX;
        pre  = (int64_t *)malloc(sizeof(int64_t) * (size_t)cmax);
        dlen = (int64_t *)malloc(sizeof(int64_t) * (size_t)cmax);
        if (!pre || !dlen) { rc = AURA_ERR_NOMEM; goto out; }
    }
    for (int64_t i = 0; i < d->count;) {
        int64_t n = 0, sb = 0, prev_len = 0;
        while (i + n < d->count && n < DICT_CHUNK_MAX && sb < DICT_CHUNK_BYTES) {
            int64_t id = i + n;
            const uint8_t *e = d->bytes + d->offs[id];
            int64_t len = d->offs[id + 1] - d->offs[id], p = 0;
            if (n > 0) {
                const uint8_t *pv = d->bytes + d->offs[id - 1];
                int64_t m = len < prev_len ? len : prev_len;
                while (p < m && pv[p] == e[p]) p++;
            }
            pre[n]  = p;
            dlen[n] = len - prev_len;
            sb += len - p;
            prev_len = len;
            n++;
        }
        if (sb > bv_cap) {
            int64_t *n0 = (int64_t *)realloc(bv0, sizeof(int64_t) * (size_t)sb);
            if (n0) bv0 = n0;
            int64_t *n1 = (int64_t *)realloc(bv1, sizeof(int64_t) * (size_t)sb);
            if (n1) bv1 = n1;
            if (!n0 || !n1) { rc = AURA_ERR_NOMEM; goto out; }
            bv_cap = sb;
        }
        uint32_t cnt0[256] = {0}, cnt1[512] = {0};
        int64_t k = 0;
        for (int64_t j = 0; j < n; j++) {
            const uint8_t *e  = d->bytes + d->offs[i + j];
            const uint8_t *pv = j ? d->bytes + d->offs[i + j - 1] : NULL;
            int64_t len = d->offs[i + j + 1] - d->offs[i + j];
            int64_t pl  = j ? d->offs[i + j] - d->offs[i + j - 1] : 0;
            for (int64_t q = pre[j]; q < len; q++, k++) {
                uint8_t b0 = e[q];
                int64_t d1 = (int64_t)b0 - (q < pl ? (int64_t)pv[q] : 0);
                bv0[k] = b0;
                bv1[k] = d1;
                cnt0[b0]++;
                cnt1[d1 + 255]++;
            }
        }
        lw0.len = lw1.len = 0;
        int try0 = 1, try1 = 1;
        if (sb >= 4096 && profile != AURA_PROFILE_SMALL) {
            double s0 = 0.0, s1 = 0.0, tot = (double)sb * log2((double)sb);
            for (int b = 0; b < 256; b++) if (cnt0[b]) s0 += (double)cnt0[b] * log2((double)cnt0[b]);
            for (int b = 0; b < 511; b++) if (cnt1[b]) s1 += (double)cnt1[b] * log2((double)cnt1[b]);
            double h0 = tot - s0, h1 = tot - s1;
            if (h0 < h1 * 0.97) try1 = 0;
            else if (h1 < h0 * 0.97) try0 = 0;
        }
        if ((try0 && enc_lane_int(&lw0, bv0, NULL, 0, NULL, 1, sb, 0, profile) < 0) ||
            (try1 && enc_lane_int(&lw1, bv1, NULL, 0, NULL, 1, sb, 0, profile) < 0)) {
            rc = lw0.err ? lw0.err : lw1.err ? lw1.err : AURA_ERR_NOMEM;
            goto out;
        }
        int mode = !try0 ? 1 : (!try1 ? 0 : (lw1.len < lw0.len));
        bw_uv(&body, (uint64_t)n);
        bw_u8(&body, (uint8_t)mode);
        if (enc_lane_int(&body, pre, NULL, 0, NULL, 1, n, 0, profile) < 0 ||
            enc_lane_int(&body, dlen, NULL, 0, NULL, 1, n, 0, profile) < 0) {
            rc = body.err ? body.err : AURA_ERR_NOMEM;
            goto out;
        }
        bw_bytes(&body, mode ? lw1.data : lw0.data, mode ? lw1.len : lw0.len);
        i += n;
    }
    if (body.err) { rc = body.err; goto out; }

    /* The writer refuses what the reader would refuse (memory bound, docs/SPEC.md 2.2) */
    {
        uint64_t blen = (uint64_t)body.len;
        uint64_t budget = blen > (UINT64_MAX - DICT_SLACK) / DICT_RATIO ? UINT64_MAX : DICT_SLACK + DICT_RATIO * blen;
        uint64_t need = (uint64_t)d->nbytes + 8ULL * (uint64_t)d->count;
        if (need > budget) { rc = AURA_ERR_OVERFLOW; goto out; }
    }

    int64_t rec0 = out->len;
    bw_uv(out, (uint64_t)d->count);
    bw_uv(out, (uint64_t)d->nbytes);
    bw_uv(out, (uint64_t)body.len);
    bw_bytes(out, body.data, body.len);
    if (out->err) { rc = out->err; goto out; }
    bw_u32le(out, aura_crc32(out->data + rec0, out->len - rec0, 0));
    if (out->err) rc = out->err;

out:
    free(body.data); free(lw0.data); free(lw1.data);
    free(pre); free(dlen); free(bv0); free(bv1);
    return rc;
}

/* Decode a located record into flat buffers. count / total / body_len were bounds-checked at open. */
static int rdict_decode(RDict *d) {
    int64_t count = d->count, total = d->total;
    int64_t *offs = (int64_t *)malloc(sizeof(int64_t) * (size_t)(count + 1));
    uint8_t *arena = (uint8_t *)malloc((size_t)(total ? total : 1));
    int64_t *pre = NULL, *len = NULL, *bv = NULL;
    int64_t bv_cap = 0;
    int rc = AURA_ERR_NOMEM;
    if (!offs || !arena) goto fail;
    if (count > 0) {
        int64_t cmax = count < DICT_CHUNK_MAX ? count : DICT_CHUNK_MAX;
        pre = (int64_t *)malloc(sizeof(int64_t) * (size_t)cmax);
        len = (int64_t *)malloc(sizeof(int64_t) * (size_t)cmax);
        if (!pre || !len) goto fail;
    }
    rc = AURA_ERR_CORRUPT;
    offs[0] = 0;
    BufR r = {d->body, d->body + d->body_len, 0};
    int64_t done = 0, used = 0;
    while (done < count) {
        uint64_t n = br_uv(&r);
        uint8_t mode = br_u8(&r);
        if (r.err || n == 0 || n > DICT_CHUNK_MAX || n > (uint64_t)(count - done) || mode > 1) goto fail;
        if (dec_lane_int(&r, pre, NULL, 0, NULL, 1, (int64_t)n, NULL) < 0) goto fail;
        if (dec_lane_int(&r, len, NULL, 0, NULL, 1, (int64_t)n, NULL) < 0) goto fail;
        /* Resolve lengths and check them all before touching the arena:
           0 <= len, prefix <= min(previous len, len), the chunk fits in what is left of total_bytes */
        int64_t room = total - used, clen = 0, sb = 0, prev_len = 0;
        for (uint64_t j = 0; j < n; j++) {
            int64_t p = pre[j], dl = len[j];
            if (dl < -prev_len || dl > room) goto fail;
            int64_t el = prev_len + dl;
            if (p < 0 || p > prev_len || p > el || el > room - clen) goto fail;
            len[j] = el;
            clen += el;
            sb += el - p;
            prev_len = el;
        }
        if (sb > bv_cap) {
            int64_t *nb = (int64_t *)realloc(bv, sizeof(int64_t) * (size_t)sb);
            if (!nb) { rc = AURA_ERR_NOMEM; goto fail; }
            bv = nb;
            bv_cap = sb;
        }
        if (dec_lane_int(&r, bv, NULL, 0, NULL, 1, sb, NULL) < 0) goto fail;
        int64_t pos = used, k = 0, pl = 0;
        const uint8_t *pv = NULL;
        for (uint64_t j = 0; j < n; j++) {
            int64_t p = pre[j], el = len[j];
            uint8_t *dst = arena + pos;
            if (p > 0) memcpy(dst, pv, (size_t)p);
            for (int64_t q = p; q < el; q++) {
                int64_t v = bv[k++];
                if (mode && q < pl) v += pv[q];
                if ((uint64_t)v > 255) goto fail;
                dst[q] = (uint8_t)v;
            }
            pv = dst;
            pl = el;
            pos += el;
            offs[done + (int64_t)j + 1] = pos;
        }
        used = pos;
        done += (int64_t)n;
    }
    if (r.err || r.p != r.end || used != total) goto fail;
    free(pre); free(len); free(bv);
    d->offs  = offs;
    d->bytes = arena;
    return AURA_OK;

fail:
    free(offs); free(arena);
    free(pre); free(len); free(bv);
    return rc;
}

typedef struct {
    uint8_t *data;   /* values in the caller's layout: 8, 1, 16 or 4 bytes per row by kind */
    uint8_t *nulls;  /* allocated once a batch brings a null mask for the column */
    int64_t *hi;     /* allocated once a batch brings high words (INT64 slot with exceptions) */
    uint8_t  is_f64;
} StageCol;

#define WRITE_WAVE_MAX 16

struct AuraWriter {
    AuraSchema     schema;
    int            header_written;
    int            finished;
    FILE          *fp;
    uint64_t       file_pos;
    BufW           mem_out;
    BufW           blk_buf;
    BufW           pending;    /* blocks coded before the header (see writer_emit), written right after it */
    BufW           wave_bufs[WRITE_WAVE_MAX];
    BookHT         bht;
    SlotHint       hints[AURA_MAX_SLOTS];
    int            hints_ready;
    AuraBlockInfo *blocks;
    int64_t        nblocks;
    int64_t        cap_blocks;
    int64_t        tot_parent;
    int64_t        tot_child;
    MetaKV         meta[AURA_MAX_META];
    uint32_t       nmeta;
    WDict          dicts[AURA_MAX_SLOTS];
    /* Rows that do not fill a block yet. Batches of any size are gathered here so that block boundaries, and
       the AUTO plan made on the first block, do not depend on how the caller sliced the input. */
    StageCol       st_col[AURA_MAX_SLOTS];
    int64_t       *st_gc[AURA_MAX_GROUPS];
    int64_t        st_p, st_c, st_cap_p, st_cap_c;
    int            failed;     /* first error from coding staged rows; the writer is unusable after it */
};

struct AuraFile {
    const uint8_t *data;
    int64_t        len;
    int            is_mmap;
    AuraSchema     schema;
    AuraMask       deps_mask[AURA_MAX_SLOTS];
    AuraBlockInfo *blocks;
    int64_t        nblocks;
    int64_t        tot_parent;
    int64_t        tot_child;
    MetaKV         meta[AURA_MAX_META];
    uint32_t       nmeta;
    int64_t        str_count[AURA_MAX_SLOTS];
    RDict          dicts[AURA_MAX_SLOTS];
    pthread_mutex_t dict_mu;
};

static int writer_emit_bytes(AuraWriter *w, const void *p, int64_t n) {
    if (n <= 0) return AURA_OK;
    if (w->fp) {
        if (fwrite(p, 1, (size_t)n, w->fp) != (size_t)n) return AURA_ERR_IO;
    } else {
        bw_bytes(&w->mem_out, p, n);
        if (w->mem_out.err) return w->mem_out.err;
    }
    w->file_pos += (uint64_t)n;
    return AURA_OK;
}

static int writer_write_header(AuraWriter *w) {
    int rc = validate_schema(&w->schema);
    if (rc != AURA_OK) return rc;

    BufW hw = {0};
    bw_uv(&hw, w->schema.block_target ? w->schema.block_target : AURA_DEFAULT_BLOCK);
    bw_u8(&hw, w->schema.num_groups);
    for (int g = 0; g < w->schema.num_groups; g++) {
        bw_str(&hw, w->schema.group_names[g]);
        bw_u8(&hw, (uint8_t)w->schema.group_dirs[g]);
    }
    bw_u8(&hw, w->schema.ts_slot < 0 ? 0xFF : (uint8_t)w->schema.ts_slot);
    bw_u8(&hw, w->schema.key_mode);
    bw_uv(&hw, w->nmeta);
    for (uint32_t m = 0; m < w->nmeta; m++) {
        bw_str(&hw, w->meta[m].key);
        bw_uv(&hw, w->meta[m].len);
        bw_bytes(&hw, w->meta[m].val, w->meta[m].len);
    }
    for (uint32_t i = 0; i < w->schema.num_slots; i++) {
        const AuraSlot *sl = &w->schema.slots[i];
        bw_str(&hw, sl->name);
        bw_u8(&hw, sl->phys_kind);
        bw_u8(&hw, sl->axis);
        bw_u8(&hw, sl->scale);
        bw_u8(&hw, sl->slot_flags);
        bw_u8(&hw, sl->pred_op);
        bw_u8(&hw, sl->ref_a);
        bw_u8(&hw, sl->ref_b);
        bw_u8(&hw, sl->ctx_mode);
        bw_u8(&hw, sl->ctx_slot);
        bw_u8(&hw, sl->cond_slot);
    }
    if (hw.err) { free(hw.data); return hw.err; }

    uint8_t prefix[16];
    memcpy(prefix, "AURA", 4);
    prefix[4] = AURA_VERSION;
    int lad = schema_book_ladder(&w->schema);
    /* AURA_F_LADDER_LEAD says that a block uses ladder mode 2 and AURA_F_LADDER_PREV that one uses mode 3: the
       header follows the first block that has a ladder mode byte (writer_emit), and no later block may use a mode
       whose flag the header lacks (SlotHint.ladder_deny) */
    int lead = lad >= 0 && (w->hints[lad].ladder_used & (1u << 2));
    int prev = lad >= 0 && (w->hints[lad].ladder_used & (1u << 3));
    if (lad >= 0 && !lead) w->schema.slots[lad].pred_param &= (uint8_t)~(AURA_LADDER_LEAD | AURA_LADDER_LEAD_AUTO);
    if (lad >= 0) w->hints[lad].ladder_deny = (uint8_t)((lead ? 0 : 1u << 2) | (prev ? 0 : 1u << 3));
    prefix[5] = (uint8_t)((w->schema.num_groups > 0 ? AURA_F_CHILD_AXIS : 0) | (w->nmeta > 0 ? AURA_F_HAS_META : 0) |
                          (lead ? AURA_F_LADDER_LEAD : 0) | (prev ? AURA_F_LADDER_PREV : 0));
    uint16_t ns = (uint16_t)w->schema.num_slots;
    prefix[6] = (uint8_t)ns; prefix[7] = (uint8_t)(ns >> 8);
    uint32_t hlen = (uint32_t)hw.len;
    prefix[8] = (uint8_t)hlen; prefix[9] = (uint8_t)(hlen >> 8);
    prefix[10] = (uint8_t)(hlen >> 16); prefix[11] = (uint8_t)(hlen >> 24);
    uint32_t hcrc = aura_crc32(prefix, 12, 0);
    hcrc = aura_crc32(hw.data, hw.len, hcrc);
    prefix[12] = (uint8_t)hcrc; prefix[13] = (uint8_t)(hcrc >> 8);
    prefix[14] = (uint8_t)(hcrc >> 16); prefix[15] = (uint8_t)(hcrc >> 24);

    rc = writer_emit_bytes(w, prefix, 16);
    if (rc == AURA_OK) rc = writer_emit_bytes(w, hw.data, hw.len);
    free(hw.data);
    if (rc == AURA_OK) w->header_written = 1;
    /* blocks held back for the flag: their offsets were relative to the first of them */
    for (int64_t b = 0; rc == AURA_OK && b < w->nblocks; b++) w->blocks[b].offset += w->file_pos;
    if (rc == AURA_OK) rc = writer_emit_bytes(w, w->pending.data, (int64_t)w->pending.len);
    w->pending.len = 0;
    return rc;
}

static int writer_init_common(AuraWriter **out, const AuraSchema *schema) {
    if (!out || !schema || schema->num_slots == 0 || schema->num_slots > AURA_MAX_SLOTS)
        return AURA_ERR_ARGS;
    AuraWriter *w = (AuraWriter *)calloc(1, sizeof(AuraWriter));
    if (!w) return AURA_ERR_NOMEM;
    w->schema = *schema;
    if (w->schema.block_target == 0) w->schema.block_target = AURA_DEFAULT_BLOCK;
    /* Refuse a schema the coder cannot run before any row is accepted (the header itself is written later) */
    { int rc = validate_schema(&w->schema); if (rc != AURA_OK) { free(w); return rc; } }
    if (bht_init(&w->bht, 4096) < 0) { free(w); return AURA_ERR_NOMEM; }
    *out = w;
    return AURA_OK;
}

int aura_writer_open_file(AuraWriter **out, const char *path, const AuraSchema *schema) {
    if (!path) return AURA_ERR_ARGS;
    if (isa_check() != AURA_OK) return AURA_ERR_ISA;
    AuraWriter *w = NULL;
    int rc = writer_init_common(&w, schema);
    if (rc != AURA_OK) return rc;
    w->fp = fopen(path, "wb");
    if (!w->fp) { bht_free(&w->bht); free(w); return AURA_ERR_IO; }
    *out = w;
    return AURA_OK;
}

int aura_writer_open_buf(AuraWriter **out, const AuraSchema *schema) {
    if (isa_check() != AURA_OK) return AURA_ERR_ISA;
    return writer_init_common(out, schema);
}

int aura_writer_set_meta(AuraWriter *w, const char *key, const uint8_t *val, uint32_t len) {
    if (!w || !key || w->header_written || w->nblocks > 0 || w->nmeta >= AURA_MAX_META) return AURA_ERR_ARGS;
    if (strlen(key) > 4096 || len > (1u << 26) || (len && !val)) return AURA_ERR_ARGS; /* the reader's limits */
    uint32_t idx = w->nmeta;
    w->meta[idx].key = strdup(key);
    w->meta[idx].val = len ? (uint8_t *)malloc(len) : NULL;
    if (!w->meta[idx].key || (len && !w->meta[idx].val)) return AURA_ERR_NOMEM;
    if (len) memcpy(w->meta[idx].val, val, len);
    w->meta[idx].len = len;
    w->nmeta++;
    return AURA_OK;
}

int aura_writer_intern(AuraWriter *w, uint32_t slot_idx, const uint8_t *bytes, const int64_t *offsets,
                       int64_t count, int32_t *out_ids) {
    if (!w || w->finished || slot_idx >= w->schema.num_slots ||
        w->schema.slots[slot_idx].phys_kind != AURA_KIND_STR || count < 0)
        return AURA_ERR_ARGS;
    if (count == 0) return AURA_OK;
    if (!offsets || !out_ids || offsets[0] < 0) return AURA_ERR_ARGS;
    for (int64_t i = 0; i < count; i++)
        if (offsets[i + 1] < offsets[i]) return AURA_ERR_ARGS;
    if (!bytes && offsets[count] != offsets[0]) return AURA_ERR_ARGS;

    /* Memory-bound on the random table probe: hash INTERN_PF strings ahead and prefetch their table slot,
       and at half that distance prefetch the offsets of a hash hit (needed for the compare). */
    enum { INTERN_PF = 16 };
    uint64_t hring[INTERN_PF];
    WDict *d = &w->dicts[slot_idx];
    for (int64_t i = 0; i < count && i < INTERN_PF; i++) {
        int64_t len = offsets[i + 1] - offsets[i];
        hring[i] = dict_hash(len ? bytes + offsets[i] : NULL, len) >> 32;
        if (d->table) __builtin_prefetch(&d->table[hring[i] & d->tmask]);
    }
    for (int64_t i = 0; i < count; i++) {
        int64_t len = offsets[i + 1] - offsets[i];
        const uint8_t *str = len ? bytes + offsets[i] : NULL;
        uint64_t h32 = hring[i % INTERN_PF];
        if (i + INTERN_PF < count) {
            int64_t a = i + INTERN_PF, alen = offsets[a + 1] - offsets[a];
            uint64_t ha = dict_hash(alen ? bytes + offsets[a] : NULL, alen) >> 32;
            hring[a % INTERN_PF] = ha;
            if (d->table) __builtin_prefetch(&d->table[ha & d->tmask]);
        }
        if (d->table && i + INTERN_PF / 2 < count) {
            uint64_t hb = hring[(i + INTERN_PF / 2) % INTERN_PF];
            uint64_t e = d->table[hb & d->tmask];
            if (e && (e >> 32) == hb) __builtin_prefetch(&d->offs[(uint32_t)e - 1]);
        }
        if (!d->table || (uint64_t)(d->count + 1) * 2 > d->tmask + 1) {
            int rc = wdict_grow_table(d);
            if (rc != AURA_OK) return rc;
        }
        uint64_t j = h32 & d->tmask;
        for (;;) {
            uint64_t e = d->table[j];
            if (!e) {
                if (d->count >= INT32_MAX) return AURA_ERR_OVERFLOW;
                int rc = wdict_reserve(d, len);
                if (rc != AURA_OK) return rc;
                if (len) memcpy(d->bytes + d->nbytes, str, (size_t)len);
                d->nbytes += len;
                d->offs[d->count + 1] = d->nbytes;
                d->table[j] = (h32 << 32) | (uint64_t)(d->count + 1);
                out_ids[i] = (int32_t)d->count;
                d->count++;
                break;
            }
            if ((e >> 32) == h32) {
                int64_t id = (int64_t)(uint32_t)e - 1;
                int64_t elen = d->offs[id + 1] - d->offs[id];
                if (elen == len && (len == 0 || memcmp(d->bytes + d->offs[id], str, (size_t)len) == 0)) {
                    out_ids[i] = (int32_t)id;
                    break;
                }
            }
            j = (j + 1) & d->tmask;
        }
    }
    return AURA_OK;
}

static int memchr_nonzero(const uint8_t *p, int64_t n) {
    int64_t k = 0;
    for (; k + 8 <= n; k += 8) { uint64_t v; memcpy(&v, p + k, 8); if (v) return 1; }
    for (; k < n; k++) if (p[k]) return 1;
    return 0;
}

/* Every STR id on a present (non-NULL, non-omitted) row must be a valid dictionary id */
static int writer_check_str_ids(const AuraWriter *w, int64_t parent_rows, int64_t child_rows, const AuraColIn *cols) {
    const AuraSchema *s = &w->schema;
    for (uint32_t i = 0; i < s->num_slots; i++) {
        const AuraSlot *sl = &s->slots[i];
        if (sl->phys_kind != AURA_KIND_STR) continue;
        int64_t n = (sl->axis == 0) ? parent_rows : child_rows;
        if (n <= 0) continue;
        uint64_t lim = (uint64_t)w->dicts[i].count;
        const int32_t *ids = (const int32_t *)cols[i].data;
        const uint8_t *nl = ((sl->slot_flags & AURA_SF_NULLABLE) && cols[i].nulls) ? cols[i].nulls : NULL;
        int64_t *cv = NULL;
        const uint8_t *cn = NULL;
        if ((sl->slot_flags & AURA_SF_OMIT_WHEN_ZERO) && sl->cond_slot < i && s->slots[sl->cond_slot].axis == sl->axis) {
            const AuraSlot *cs = &s->slots[sl->cond_slot];
            cv = (int64_t *)malloc(sizeof(int64_t) * (size_t)n);
            if (!cv) return AURA_ERR_NOMEM;
            extract_col_i64(cs, &cols[sl->cond_slot], 0, n, cv);
            if (cols[sl->cond_slot].nulls && (cs->slot_flags & AURA_SF_NULLABLE)) cn = cols[sl->cond_slot].nulls;
        }
        int bad = 0;
        for (int64_t k = 0; k < n && !bad; k++) {
            if (nl && nl[k]) continue;
            if (cv && ((cn && cn[k]) || cv[k] == 0)) continue;
            int64_t v = ids ? ids[k] : 0;
            if (v < 0 || (uint64_t)v >= lim) bad = 1;
        }
        free(cv);
        if (bad) return AURA_ERR_ARGS;
    }
    return AURA_OK;
}

static inline size_t stage_esz(const AuraSlot *sl) {
    return sl->phys_kind == AURA_KIND_BOOL ? 1 : sl->phys_kind == AURA_KIND_BYTES16 ? 16
         : sl->phys_kind == AURA_KIND_STR ? 4 : 8;
}

static void run_pool_job(void *(*worker)(void *), void *arg, int64_t nitems, int32_t nthreads);

typedef struct {
    const AuraSchema *schema;
    const SlotHint   *hints;
    const AuraColIn  *cols;
    int64_t           base_p0;
    int64_t           parent_rows;
    int64_t           target_p;
    int64_t           nb;
    BufW             *bufs;
    int64_t           bps[WRITE_WAVE_MAX];
    int64_t           min_ts[WRITE_WAVE_MAX];
    int64_t           max_ts[WRITE_WAVE_MAX];
    uint32_t          crcs[WRITE_WAVE_MAX];
    int64_t           next_idx;
    int               rc;
} WriteJob;

static void *write_worker(void *arg) {
    WriteJob *W = (WriteJob *)arg;
    for (;;) {
        if (__atomic_load_n(&W->rc, __ATOMIC_RELAXED) != 0) break;
        int64_t k = __atomic_fetch_add(&W->next_idx, 1, __ATOMIC_RELAXED);
        if (k >= W->nb) break;
        int64_t blk_p0 = W->base_p0 + k * W->target_p;
        int64_t bp = W->parent_rows - blk_p0;
        if (bp > W->target_p) bp = W->target_p;
        W->bps[k] = bp;
        int rc = encode_block(W->schema, NULL, W->hints, NULL, bp, 0, NULL, W->cols,
                              blk_p0, 0, &W->bufs[k], &W->min_ts[k], &W->max_ts[k]);
        if (rc != AURA_OK) {
            int z = 0;
            __atomic_compare_exchange_n(&W->rc, &z, rc, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            break;
        }
        W->crcs[k] = aura_crc32(W->bufs[k].data, W->bufs[k].len, 0);
    }
    return NULL;
}

static int writer_reserve_blocks(AuraWriter *w, int64_t extra) {
    if (w->nblocks + extra <= w->cap_blocks) return AURA_OK;
    int64_t ncap = w->cap_blocks ? w->cap_blocks * 2 : 64;
    while (ncap < w->nblocks + extra) ncap *= 2;
    AuraBlockInfo *nb = (AuraBlockInfo *)realloc(w->blocks, sizeof(AuraBlockInfo) * (size_t)ncap);
    if (!nb) return AURA_ERR_NOMEM;
    w->blocks = nb;
    w->cap_blocks = ncap;
    return AURA_OK;
}

/* Code blocks from rows [p0, parent_rows) / [c0, child_rows) of the given arrays. A block is complete when it
   holds block_target messages or the next message would overflow the level budget. With final == 0 the last,
   incomplete block is left alone; *p_end / *c_end report where coding stopped. The first block triggers the
   AUTO plan (on these arrays, which start at row 0 in that case) and the header. */
static int writer_emit(AuraWriter *w, int64_t parent_rows, int64_t child_rows,
                       const int64_t *const *group_counts, const AuraColIn *cols,
                       int64_t p0, int64_t c0, int final, int64_t *p_end, int64_t *c_end) {
    int64_t target_p = (int64_t)w->schema.block_target;
    int64_t target_c = target_p * 4 > 262144 ? target_p * 4 : 262144;

    while (p0 < parent_rows) {
        if (w->schema.num_groups == 0 && w->header_written && w->hints_ready) {
            int64_t rem = parent_rows - p0;
            int64_t avail = final ? ((rem + target_p - 1) / target_p) : (rem / target_p);
            if (avail >= 2) {
                int64_t wave = avail < WRITE_WAVE_MAX ? avail : WRITE_WAVE_MAX;
                int rc = writer_reserve_blocks(w, wave);
                if (rc != AURA_OK) return rc;
                WriteJob W = {
                    .schema      = &w->schema,
                    .hints       = w->hints,
                    .cols        = cols,
                    .base_p0     = p0,
                    .parent_rows = parent_rows,
                    .target_p    = target_p,
                    .nb          = wave,
                    .bufs        = w->wave_bufs,
                    .next_idx    = 0,
                    .rc          = AURA_OK
                };
                run_pool_job(write_worker, &W, wave, 0);
                if (W.rc != AURA_OK) return W.rc;
                for (int64_t k = 0; k < wave; k++) {
                    AuraBlockInfo *bi = &w->blocks[w->nblocks++];
                    bi->offset      = w->file_pos;
                    bi->len         = (uint64_t)w->wave_bufs[k].len;
                    bi->parent_rows = W.bps[k];
                    bi->child_rows  = 0;
                    bi->parent_row0 = w->tot_parent;
                    bi->child_row0  = 0;
                    bi->min_ts      = W.min_ts[k];
                    bi->max_ts      = W.max_ts[k];
                    bi->crc32       = W.crcs[k];
                    rc = writer_emit_bytes(w, w->wave_bufs[k].data, w->wave_bufs[k].len);
                    if (rc != AURA_OK) return rc;
                    w->tot_parent += W.bps[k];
                    p0 += W.bps[k];
                }
                continue;
            }
        }

        int64_t bp = 0, bc = 0;
        if (w->schema.num_groups == 0) {
            bp = (parent_rows - p0 < target_p) ? (parent_rows - p0) : target_p;
        } else {
            while (p0 + bp < parent_rows && bp < target_p) {
                int64_t msg_c = 0;
                for (int g = 0; g < w->schema.num_groups; g++) msg_c += group_counts[g][p0 + bp];
                if (bp > 0 && bc + msg_c > target_c) break;
                bp++;
                bc += msg_c;
            }
        }
        if (!final && bp < target_p && p0 + bp == parent_rows) break;

        /* A book asked for ladder mode 2 or 3 (AURA_LADDER_LEAD, _AUTO or AURA_LADDER_PREV) codes its blocks before
           the header until one has a ladder mode byte, so that the prefix flags AURA_F_LADDER_LEAD and
           AURA_F_LADDER_PREV say whether a block uses mode 2 or 3 */
        int hold = 0;
        int lad = -1;
        if (!w->header_written) {
            int need_auto = 0;
            for (uint32_t i = 0; i < w->schema.num_slots; i++)
                if (w->schema.slots[i].pred_op == AURA_OP_AUTO || w->schema.slots[i].ctx_mode == AURA_CTX_AUTO)
                    need_auto = 1;
            if (need_auto) {
                int rc = aura_plan_auto(&w->schema, parent_rows, child_rows, group_counts, cols);
                if (rc != AURA_OK) return rc;
            }
            lad = schema_book_ladder(&w->schema);
            hold = lad >= 0 &&
                   (w->schema.slots[lad].pred_param & (AURA_LADDER_LEAD | AURA_LADDER_LEAD_AUTO | AURA_LADDER_PREV));
            if (!hold) {
                int rc = writer_write_header(w);
                if (rc != AURA_OK) return rc;
            }
        }

        int64_t min_ts = 0, max_ts = 0;
        int rc = encode_block(&w->schema, &w->bht, w->hints_ready ? w->hints : NULL, w->hints,
                              bp, bc, group_counts, cols, p0, c0, &w->blk_buf, &min_ts, &max_ts);
        if (rc != AURA_OK) return rc;
        w->hints_ready = 1;

        rc = writer_reserve_blocks(w, 1);
        if (rc != AURA_OK) return rc;

        AuraBlockInfo *bi = &w->blocks[w->nblocks++];
        bi->offset      = hold ? (uint64_t)w->pending.len : w->file_pos;
        bi->len         = (uint64_t)w->blk_buf.len;
        bi->parent_rows = bp;
        bi->child_rows  = bc;
        bi->parent_row0 = w->tot_parent;
        bi->child_row0  = w->tot_child;
        bi->min_ts      = min_ts;
        bi->max_ts      = max_ts;
        bi->crc32       = aura_crc32(w->blk_buf.data, w->blk_buf.len, 0);

        if (hold) {
            bw_bytes(&w->pending, w->blk_buf.data, w->blk_buf.len);
            if (w->pending.err) return w->pending.err;
            rc = w->hints[lad].ladder_used ? writer_write_header(w) : AURA_OK;
        } else {
            rc = writer_emit_bytes(w, w->blk_buf.data, w->blk_buf.len);
        }
        if (rc != AURA_OK) return rc;

        w->tot_parent += bp;
        w->tot_child  += bc;
        p0 += bp;
        c0 += bc;
    }
    *p_end = p0;
    *c_end = c0;
    return AURA_OK;
}

static int stage_reserve(AuraWriter *w, int64_t need_p, int64_t need_c) {
    const AuraSchema *s = &w->schema;
    for (int axis = 0; axis < 2; axis++) {
        int64_t need = axis ? need_c : need_p, cap = axis ? w->st_cap_c : w->st_cap_p;
        if (need <= cap) continue;
        int64_t ncap = cap ? cap : 1024;
        while (ncap < need) ncap *= 2;
        for (uint32_t i = 0; i < s->num_slots; i++) {
            if (s->slots[i].axis != axis) continue;
            StageCol *sc = &w->st_col[i];
            uint8_t *d = (uint8_t *)realloc(sc->data, stage_esz(&s->slots[i]) * (size_t)ncap);
            if (!d) return AURA_ERR_NOMEM;
            sc->data = d;
            if (sc->nulls) {
                uint8_t *nl = (uint8_t *)realloc(sc->nulls, (size_t)ncap);
                if (!nl) return AURA_ERR_NOMEM;
                sc->nulls = nl;
            }
            if (sc->hi) {
                int64_t *hp = (int64_t *)realloc(sc->hi, sizeof(int64_t) * (size_t)ncap);
                if (!hp) return AURA_ERR_NOMEM;
                sc->hi = hp;
            }
        }
        if (axis == 0) {
            for (int g = 0; g < s->num_groups; g++) {
                int64_t *gp = (int64_t *)realloc(w->st_gc[g], sizeof(int64_t) * (size_t)ncap);
                if (!gp) return AURA_ERR_NOMEM;
                w->st_gc[g] = gp;
            }
            w->st_cap_p = ncap;
        } else {
            w->st_cap_c = ncap;
        }
    }
    return AURA_OK;
}

/* Copy messages [p0, p0 + np) and their levels [c0, c0 + nc) behind the rows already staged */
static int stage_append(AuraWriter *w, int64_t p0, int64_t np, int64_t c0, int64_t nc,
                        const int64_t *const *group_counts, const AuraColIn *cols) {
    if (np <= 0) return AURA_OK;
    const AuraSchema *s = &w->schema;
    int rc = stage_reserve(w, w->st_p + np, w->st_c + nc);
    if (rc != AURA_OK) return rc;
    for (uint32_t i = 0; i < s->num_slots; i++) {
        const AuraSlot *sl = &s->slots[i];
        StageCol *sc = &w->st_col[i];
        int64_t have = sl->axis ? w->st_c : w->st_p, off = sl->axis ? c0 : p0, n = sl->axis ? nc : np;
        int64_t cap = sl->axis ? w->st_cap_c : w->st_cap_p;
        size_t esz = stage_esz(sl);
        if (have == 0) sc->is_f64 = cols[i].input_is_f64;
        if (n > 0) memcpy(sc->data + esz * (size_t)have, (const uint8_t *)cols[i].data + esz * (size_t)off, esz * (size_t)n);
        const uint8_t *nl = (sl->slot_flags & AURA_SF_NULLABLE) ? cols[i].nulls : NULL;
        if (nl && !sc->nulls) {
            sc->nulls = (uint8_t *)calloc((size_t)(cap ? cap : 1), 1);
            if (!sc->nulls) return AURA_ERR_NOMEM;
        }
        if (sc->nulls && n > 0) {
            if (nl) memcpy(sc->nulls + have, nl + off, (size_t)n);
            else memset(sc->nulls + have, 0, (size_t)n);
        }
        /* high words: staged once any batch has them; rows without them are the sign of their value */
        const int64_t *hi = (sl->slot_flags & AURA_SF_EXCEPTIONS) && sl->phys_kind == AURA_KIND_INT64 &&
                            !cols[i].input_is_f64 ? cols[i].hi : NULL;
        if (hi && !sc->hi) {
            sc->hi = (int64_t *)malloc(sizeof(int64_t) * (size_t)(cap ? cap : 1));
            if (!sc->hi) return AURA_ERR_NOMEM;
            const int64_t *lo = (const int64_t *)sc->data;
            for (int64_t k = 0; k < have; k++) sc->hi[k] = lo[k] >> 63;
        }
        if (sc->hi && n > 0) {
            if (hi) memcpy(sc->hi + have, hi + off, sizeof(int64_t) * (size_t)n);
            else {
                const int64_t *lo = (const int64_t *)sc->data + have;
                for (int64_t k = 0; k < n; k++) sc->hi[have + k] = lo[k] >> 63;
            }
        }
    }
    for (int g = 0; g < s->num_groups; g++)
        memcpy(w->st_gc[g] + w->st_p, group_counts[g] + p0, sizeof(int64_t) * (size_t)np);
    w->st_p += np;
    w->st_c += nc;
    return AURA_OK;
}

/* Code the complete blocks among the staged rows (all of them when final) and move the rest to the front */
static int writer_flush_stage(AuraWriter *w, int final) {
    if (w->st_p == 0) return AURA_OK;
    const AuraSchema *s = &w->schema;
    AuraColIn *cin = (AuraColIn *)calloc(s->num_slots, sizeof(AuraColIn));
    if (!cin) return AURA_ERR_NOMEM;
    const int64_t *gc[AURA_MAX_GROUPS] = {0};
    for (uint32_t i = 0; i < s->num_slots; i++) {
        cin[i].data = w->st_col[i].data;
        cin[i].nulls = w->st_col[i].nulls;
        cin[i].input_is_f64 = w->st_col[i].is_f64;
        cin[i].hi = w->st_col[i].hi;
    }
    for (int g = 0; g < s->num_groups; g++) gc[g] = w->st_gc[g];
    int64_t pe = 0, ce = 0;
    int rc = writer_emit(w, w->st_p, w->st_c, s->num_groups ? gc : NULL, cin, 0, 0, final, &pe, &ce);
    free(cin);
    if (rc != AURA_OK) return rc;
    if (pe > 0) {
        int64_t rp = w->st_p - pe, rcn = w->st_c - ce;
        for (uint32_t i = 0; i < s->num_slots; i++) {
            const AuraSlot *sl = &s->slots[i];
            StageCol *sc = &w->st_col[i];
            int64_t done = sl->axis ? ce : pe, rest = sl->axis ? rcn : rp;
            size_t esz = stage_esz(sl);
            if (rest > 0) {
                memmove(sc->data, sc->data + esz * (size_t)done, esz * (size_t)rest);
                if (sc->nulls) memmove(sc->nulls, sc->nulls + done, (size_t)rest);
                if (sc->hi) memmove(sc->hi, sc->hi + done, sizeof(int64_t) * (size_t)rest);
            }
        }
        for (int g = 0; g < s->num_groups; g++)
            if (rp > 0) memmove(w->st_gc[g], w->st_gc[g] + pe, sizeof(int64_t) * (size_t)rp);
        w->st_p = rp;
        w->st_c = rcn;
    }
    return AURA_OK;
}

int aura_writer_write_batch(AuraWriter *w, int64_t parent_rows, int64_t child_rows,
                            const int64_t *const *group_counts, const AuraColIn *cols) {
    if (!w || w->finished || parent_rows < 0 || child_rows < 0 || !cols) return AURA_ERR_ARGS;
    if (parent_rows == 0) return child_rows == 0 ? AURA_OK : AURA_ERR_ARGS;
    {
        /* The block splitter walks group_counts and the encoder reads child_rows values per child column:
           the counts must be non-negative and add up to child_rows exactly. */
        const AuraSchema *cs = &w->schema;
        if (cs->num_groups == 0) {
            if (child_rows != 0) return AURA_ERR_ARGS;
        } else {
            if (!group_counts) return AURA_ERR_ARGS;
            for (int g = 0; g < cs->num_groups; g++)
                if (!group_counts[g]) return AURA_ERR_ARGS;
            int64_t sum = 0;
            for (int64_t m = 0; m < parent_rows; m++) {
                int64_t msg = 0;
                for (int g = 0; g < cs->num_groups; g++) {
                    int64_t c = group_counts[g][m];
                    if (c < 0 || c > child_rows - sum) return AURA_ERR_ARGS;
                    sum += c;
                    msg += c;
                }
                if (msg > AURA_MAX_MSG_LEVELS) return AURA_ERR_ARGS; /* a block cannot hold such a message */
            }
            if (sum != child_rows) return AURA_ERR_ARGS;
        }
        /* A null on a column that was not declared nullable cannot be stored; refuse it instead of writing 0 */
        for (uint32_t i = 0; i < cs->num_slots; i++) {
            const AuraSlot *sl = &cs->slots[i];
            int64_t n = (sl->axis == 0) ? parent_rows : child_rows;
            if (!cols[i].nulls || (sl->slot_flags & AURA_SF_NULLABLE) || n <= 0) continue;
            if (memchr_nonzero(cols[i].nulls, n)) return AURA_ERR_ARGS;
        }
        /* A price-keyed book: the depth view marks a missing level with INT64_MIN, and a level whose
           quantity (the first STATE column) is not positive is not resting. Refuse a price of INT64_MIN
           and a negative quantity instead of storing values that the depth view would misread. */
        if (cs->key_mode == AURA_KEY_GROUP_PRICE && cs->num_groups > 0 && child_rows > 0) {
            int seen_state = 0;
            for (uint32_t i = 0; i < cs->num_slots; i++) {
                const AuraSlot *sl = &cs->slots[i];
                if (sl->axis != 1 || !cols[i].data) continue;
                int is_px = sl->pred_op == AURA_OP_LADDER;
                int is_qty = sl->pred_op == AURA_OP_STATE && !seen_state;
                if (sl->pred_op == AURA_OP_STATE) seen_state = 1;
                if (!is_px && !is_qty) continue;
                if (cols[i].input_is_f64) {
                    /* a double that is not finite never becomes a price or quantity (it fails at coding, maybe
                       only at finish): refuse it here, with this batch */
                    const double *v = (const double *)cols[i].data;
                    for (int64_t r = 0; r < child_rows; r++)
                        if (!isfinite(v[r]) || (is_qty && v[r] < 0)) return AURA_ERR_ARGS;
                } else {
                    const int64_t *v = (const int64_t *)cols[i].data;
                    for (int64_t r = 0; r < child_rows; r++)
                        if (is_px ? v[r] == INT64_MIN : v[r] < 0) return AURA_ERR_ARGS;
                }
            }
        }
    }

    if (w->failed) return w->failed;
    {
        int rc = writer_check_str_ids(w, parent_rows, child_rows, cols);
        if (rc != AURA_OK) return rc;
    }
    /* an F32 slot holds float32 bit patterns, so its values are unsigned 32-bit */
    for (uint32_t i = 0; i < w->schema.num_slots; i++) {
        const AuraSlot *sl = &w->schema.slots[i];
        if (!(sl->slot_flags & AURA_SF_F32) || !cols[i].data || cols[i].input_is_f64) continue;
        const int64_t *v = (const int64_t *)cols[i].data;
        int64_t n = sl->axis ? child_rows : parent_rows;
        for (int64_t r = 0; r < n; r++)
            if ((uint64_t)v[r] > 0xFFFFFFFFull) return AURA_ERR_ARGS;
    }
    const AuraSchema *s = &w->schema;
    int64_t target_p = (int64_t)s->block_target;

    /* Staged rows were copied in one input representation; a batch in the other one closes the open block */
    if (w->st_p > 0) {
        int same = 1;
        for (uint32_t i = 0; i < s->num_slots; i++)
            if ((w->st_col[i].is_f64 != 0) != (cols[i].input_is_f64 != 0)) same = 0;
        if (!same) {
            int rc = writer_flush_stage(w, 1);
            if (rc != AURA_OK) return (w->failed = rc);
        }
    }

    int64_t p = 0, c = 0;
    while (p < parent_rows) {
        if (w->st_p == 0) {
            /* Nothing pending: code whole blocks straight from the caller's arrays, keep the tail */
            int64_t pe = p, ce = c;
            int rc = writer_emit(w, parent_rows, child_rows, group_counts, cols, p, c, 0, &pe, &ce);
            if (rc != AURA_OK) return (w->failed = rc);
            rc = stage_append(w, pe, parent_rows - pe, ce, child_rows - ce, group_counts, cols);
            if (rc != AURA_OK) return (w->failed = rc);
            break;
        }
        int64_t take = parent_rows - p, tc = 0;
        if (take > target_p - w->st_p) take = target_p - w->st_p;
        if (take < 1) take = 1;
        for (int g = 0; g < s->num_groups; g++)
            for (int64_t m = 0; m < take; m++) tc += group_counts[g][p + m];
        int rc = stage_append(w, p, take, c, tc, group_counts, cols);
        if (rc != AURA_OK) return (w->failed = rc);
        p += take;
        c += tc;
        rc = writer_flush_stage(w, 0);
        if (rc != AURA_OK) return (w->failed = rc);
    }
    return AURA_OK;
}

int aura_writer_finish(AuraWriter *w) {
    if (!w || w->finished) return AURA_ERR_ARGS;
    if (w->failed) return w->failed;
    {
        int rc = writer_flush_stage(w, 1);
        if (rc != AURA_OK) return (w->failed = rc);
    }
    if (!w->header_written) {
        for (uint32_t i = 0; i < w->schema.num_slots; i++) {
            if (w->schema.slots[i].pred_op == AURA_OP_AUTO) w->schema.slots[i].pred_op = AURA_OP_RAW;
            if (w->schema.slots[i].ctx_mode == AURA_CTX_AUTO) w->schema.slots[i].ctx_mode = AURA_CTX_NONE;
        }
        int rc = writer_write_header(w);
        if (rc != AURA_OK) return rc;
    }

    if (w->nblocks > (int64_t)UINT32_MAX) return AURA_ERR_OVERFLOW;

    /* Dictionary section: one record per STR slot, in slot order */
    uint64_t dict_offset = w->file_pos;
    BufW dw = {0};
    for (uint32_t i = 0; i < w->schema.num_slots; i++) {
        if (w->schema.slots[i].phys_kind != AURA_KIND_STR) continue;
        int rc = wdict_encode(&w->dicts[i], &dw, w->schema.profile);
        if (rc != AURA_OK) { free(dw.data); return rc; }
    }
    if (dw.err) { free(dw.data); return dw.err; }
    uint32_t fcrc = aura_crc32(dw.data, dw.len, 0);
    {
        int rc = writer_emit_bytes(w, dw.data, dw.len);
        free(dw.data);
        if (rc != AURA_OK) return rc;
    }

    uint64_t index_offset = w->file_pos;
    BufW iw = {0};
    uint64_t prev_off = 0;
    int64_t  prev_ts  = 0;
    for (int64_t b = 0; b < w->nblocks; b++) {
        const AuraBlockInfo *bi = &w->blocks[b];
        bw_uv(&iw, bi->offset - prev_off);
        bw_uv(&iw, bi->len);
        bw_uv(&iw, (uint64_t)bi->parent_rows);
        if (w->schema.num_groups > 0) bw_uv(&iw, (uint64_t)bi->child_rows);
        bw_sv(&iw, wdiff(bi->min_ts, prev_ts));
        bw_uv(&iw, (uint64_t)wdiff(bi->max_ts, bi->min_ts));
        bw_u32le(&iw, bi->crc32);
        prev_off = bi->offset;
        prev_ts  = bi->min_ts;
    }
    if (iw.err) { free(iw.data); return iw.err; }
    fcrc = aura_crc32(iw.data, iw.len, fcrc);
    int rc = writer_emit_bytes(w, iw.data, iw.len);
    free(iw.data);
    if (rc != AURA_OK) return rc;

    /* Trailer: index_offset | dict_offset | num_blocks | footer_crc32 | reserved = 0 | "AIX1" */
    uint8_t trailer[AURA_TRAILER_LEN] = {0};
    for (int i = 0; i < 8; i++) trailer[i] = (uint8_t)(index_offset >> (8 * i));
    for (int i = 0; i < 8; i++) trailer[8 + i] = (uint8_t)(dict_offset >> (8 * i));
    uint32_t nb = (uint32_t)w->nblocks;
    for (int i = 0; i < 4; i++) trailer[16 + i] = (uint8_t)(nb >> (8 * i));
    for (int i = 0; i < 4; i++) trailer[20 + i] = (uint8_t)(fcrc >> (8 * i));
    memcpy(trailer + 28, "AIX1", 4);

    rc = writer_emit_bytes(w, trailer, AURA_TRAILER_LEN);
    if (rc != AURA_OK) return rc;
    if (w->fp && fflush(w->fp) != 0) return AURA_ERR_IO;
    w->finished = 1;
    return AURA_OK;
}

const uint8_t *aura_writer_buf_data(const AuraWriter *w, int64_t *out_len) {
    if (!w || w->fp) return NULL;
    if (out_len) *out_len = w->mem_out.len;
    return w->mem_out.data;
}

const AuraSchema *aura_writer_schema(const AuraWriter *w) { return w ? &w->schema : NULL; }

void aura_writer_close(AuraWriter *w) {
    if (!w) return;
    if (w->fp) fclose(w->fp);
    free(w->mem_out.data);
    free(w->blk_buf.data);
    free(w->pending.data);
    for (int k = 0; k < WRITE_WAVE_MAX; k++) free(w->wave_bufs[k].data);
    free(w->blocks);
    bht_free(&w->bht);
    for (uint32_t m = 0; m < w->nmeta; m++) { free(w->meta[m].key); free(w->meta[m].val); }
    for (uint32_t i = 0; i < AURA_MAX_SLOTS; i++) wdict_free(&w->dicts[i]);
    for (uint32_t i = 0; i < AURA_MAX_SLOTS; i++) { free(w->st_col[i].data); free(w->st_col[i].nulls); free(w->st_col[i].hi); }
    for (int g = 0; g < AURA_MAX_GROUPS; g++) free(w->st_gc[g]);
    free(w);
}

/* Parse container from memory slice */
static int parse_aura_container(AuraFile *f, int verify_crc) {
    if (f->len < AURA_MIN_FILE) return AURA_ERR_CORRUPT;
    const uint8_t *p = f->data;
    if (memcmp(p, "AURA", 4) != 0) return AURA_ERR_CORRUPT;
    if (p[4] != AURA_VERSION) return AURA_ERR_VERSION;
    if (p[5] & ~(AURA_F_CHILD_AXIS | AURA_F_HAS_META | AURA_F_LADDER_LEAD | AURA_F_LADDER_PREV))
        return AURA_ERR_VERSION; /* a feature this reader lacks */
    uint16_t nslots = rd16le(p + 6);
    uint32_t hlen   = rd32le(p + 8);
    uint32_t hcrc   = rd32le(p + 12);
    if (nslots == 0 || nslots > AURA_MAX_SLOTS || 16LL + (int64_t)hlen + AURA_TRAILER_LEN > f->len)
        return AURA_ERR_CORRUPT;

    if (verify_crc) {
        uint32_t calc = aura_crc32(p, 12, 0);
        calc = aura_crc32(p + 16, hlen, calc);
        if (calc != hcrc) return AURA_ERR_CRC;
    }

    /* Trailer: index_offset | dict_offset | num_blocks | footer_crc32 | reserved | "AIX1".
       Footer = dictionary section [dict_off, idx_off) + block directory [idx_off, foot_end). */
    const uint8_t *tr = p + f->len - AURA_TRAILER_LEN;
    if (memcmp(tr + 28, "AIX1", 4) != 0) return AURA_ERR_CORRUPT;
    uint64_t idx_off  = rd64le(tr);
    uint64_t dict_off = rd64le(tr + 8);
    uint32_t nblocks  = rd32le(tr + 16);
    uint32_t fcrc     = rd32le(tr + 20);
    uint64_t data0    = 16ULL + hlen;
    uint64_t foot_end = (uint64_t)(f->len - AURA_TRAILER_LEN);
    if (rd32le(tr + 24) != 0 || dict_off < data0 || dict_off > idx_off || idx_off > foot_end)
        return AURA_ERR_CORRUPT;
    int64_t idx_len = (int64_t)(foot_end - idx_off);
    if (verify_crc && aura_crc32(p + dict_off, (int64_t)(foot_end - dict_off), 0) != fcrc)
        return AURA_ERR_CRC;

    /* Parse Schema Header */
    BufR hr = {p + 16, p + 16 + hlen, 0};
    aura_schema_init(&f->schema);
    f->schema.num_slots    = nslots;
    { uint64_t bt = br_uv(&hr);
      if (hr.err || bt == 0 || bt > (1u << 24)) return AURA_ERR_CORRUPT;
      f->schema.block_target = (uint32_t)bt; }
    f->schema.num_groups   = br_u8(&hr);
    if (hr.err || f->schema.num_groups > AURA_MAX_GROUPS) return AURA_ERR_CORRUPT;
    for (int g = 0; g < f->schema.num_groups; g++) {
        uint64_t gl = br_uv(&hr);
        if (hr.err || gl >= AURA_MAX_NAME || hr.end - hr.p < (int64_t)gl) return AURA_ERR_CORRUPT;
        memcpy(f->schema.group_names[g], hr.p, (size_t)gl);
        f->schema.group_names[g][gl] = '\0';
        hr.p += gl;
        f->schema.group_dirs[g] = (int8_t)br_u8(&hr);
    }
    { uint8_t tsb = br_u8(&hr); f->schema.ts_slot = (tsb == 0xFF) ? -1 : (int16_t)tsb; }
    f->schema.key_mode = br_u8(&hr);
    uint64_t nmeta     = br_uv(&hr);
    if (hr.err || nmeta > AURA_MAX_META) return AURA_ERR_CORRUPT;
    f->nmeta = (uint32_t)nmeta;
    for (uint32_t m = 0; m < f->nmeta; m++) {
        uint64_t kl = br_uv(&hr);
        if (hr.err || kl > 4096 || hr.end - hr.p < (int64_t)kl) return AURA_ERR_CORRUPT;
        f->meta[m].key = (char *)malloc((size_t)kl + 1);
        if (!f->meta[m].key) return AURA_ERR_NOMEM;
        memcpy(f->meta[m].key, hr.p, (size_t)kl);
        f->meta[m].key[kl] = '\0';
        hr.p += kl;
        uint64_t vl = br_uv(&hr);
        if (hr.err || vl > (1ULL << 26) || hr.end - hr.p < (int64_t)vl) return AURA_ERR_CORRUPT;
        f->meta[m].len = (uint32_t)vl;
        if (vl) {
            f->meta[m].val = (uint8_t *)malloc((size_t)vl);
            if (!f->meta[m].val) return AURA_ERR_NOMEM;
            memcpy(f->meta[m].val, hr.p, (size_t)vl);
            hr.p += vl;
        }
    }

    for (uint32_t i = 0; i < nslots; i++) {
        AuraSlot *sl = &f->schema.slots[i];
        uint64_t nl = br_uv(&hr);
        if (hr.err || nl == 0 || nl >= AURA_MAX_NAME || hr.end - hr.p < (int64_t)nl) return AURA_ERR_CORRUPT;
        memcpy(sl->name, hr.p, (size_t)nl);
        sl->name[nl] = '\0';
        hr.p += nl;
        sl->phys_kind  = br_u8(&hr);
        sl->axis       = br_u8(&hr);
        sl->scale      = br_u8(&hr);
        sl->slot_flags = br_u8(&hr);
        sl->pred_op    = br_u8(&hr);
        sl->ref_a      = br_u8(&hr);
        sl->ref_b      = br_u8(&hr);
        sl->ctx_mode   = br_u8(&hr);
        sl->ctx_slot   = br_u8(&hr);
        sl->cond_slot  = br_u8(&hr);
        if (hr.err) return AURA_ERR_CORRUPT;
    }

    if (hr.err || hr.p != hr.end) return AURA_ERR_CORRUPT;
    if (validate_schema(&f->schema) != AURA_OK) return AURA_ERR_CORRUPT;
    if (p[5] & AURA_F_LADDER_LEAD) { /* only a book with a ladder mode byte can use mode 2 */
        int lad = schema_book_ladder(&f->schema);
        if (lad < 0) return AURA_ERR_CORRUPT;
        f->schema.slots[lad].pred_param |= AURA_LADDER_LEAD;
    }
    if (p[5] & AURA_F_LADDER_PREV) { /* likewise mode 3 */
        int lad = schema_book_ladder(&f->schema);
        if (lad < 0) return AURA_ERR_CORRUPT;
        f->schema.slots[lad].pred_param |= AURA_LADDER_PREV;
    }
    for (uint32_t i = 0; i < nslots; i++) /* a file stores the plan the writer chose, never "choose for me" */
        if (f->schema.slots[i].pred_op == AURA_OP_AUTO || f->schema.slots[i].ctx_mode == AURA_CTX_AUTO)
            return AURA_ERR_CORRUPT;
    compute_deps_masks(&f->schema, f->deps_mask);

    /* Locate the dictionary records (one per STR slot, slot order); bodies are decoded on first use */
    BufR dr = {p + dict_off, p + idx_off, 0};
    for (uint32_t i = 0; i < nslots; i++) {
        if (f->schema.slots[i].phys_kind != AURA_KIND_STR) continue;
        RDict *d = &f->dicts[i];
        const uint8_t *rec = dr.p;
        uint64_t cnt  = br_uv(&dr);
        uint64_t tot  = br_uv(&dr);
        uint64_t blen = br_uv(&dr);
        if (dr.err || blen > (uint64_t)(dr.end - dr.p)) return AURA_ERR_CORRUPT;
        d->body     = dr.p;
        d->body_len = (int64_t)blen;
        dr.p += blen;
        d->rec      = rec;
        d->rec_len  = dr.p - rec;
        d->rec_crc  = br_u32le(&dr);
        if (dr.err) return AURA_ERR_CORRUPT;
        /* Bounds: ids are int32; every chunk takes >= DICT_MIN_CHUNK bytes and holds <= DICT_CHUNK_MAX entries;
           decoded memory (bytes + 8 B per offset) stays within DICT_SLACK + DICT_RATIO * body_len. */
        uint64_t budget = blen > (UINT64_MAX - DICT_SLACK) / DICT_RATIO ? UINT64_MAX : DICT_SLACK + DICT_RATIO * blen;
        if (cnt > INT32_MAX || cnt > (blen / DICT_MIN_CHUNK) * DICT_CHUNK_MAX ||
            tot > budget || 8 * cnt > budget - tot || (cnt == 0 && (tot != 0 || blen != 0)))
            return AURA_ERR_CORRUPT;
        d->count = (int64_t)cnt;
        d->total = (int64_t)tot;
        f->str_count[i] = (int64_t)cnt;
    }
    if (dr.err || dr.p != dr.end) return AURA_ERR_CORRUPT;

    /* Parse Block Directory (an entry takes >= 9 bytes, 10 with child rows) */
    if ((uint64_t)nblocks > (uint64_t)idx_len / (f->schema.num_groups > 0 ? 10 : 9)) return AURA_ERR_CORRUPT;
    f->nblocks = nblocks;
    if (nblocks > 0) {
        f->blocks = (AuraBlockInfo *)calloc(nblocks, sizeof(AuraBlockInfo));
        if (!f->blocks) return AURA_ERR_NOMEM;
    }
    BufR ir = {p + idx_off, p + idx_off + idx_len, 0};
    uint64_t cur_off = 0;
    int64_t  cur_ts = 0, p_acc = 0, c_acc = 0;
    for (uint32_t b = 0; b < nblocks; b++) {
        AuraBlockInfo *bi = &f->blocks[b];
        cur_off += br_uv(&ir);
        bi->offset      = cur_off;
        bi->len         = br_uv(&ir);
        bi->parent_rows = (int64_t)br_uv(&ir);
        bi->child_rows  = (f->schema.num_groups > 0) ? (int64_t)br_uv(&ir) : 0;
        cur_ts          = wadd(cur_ts, br_sv(&ir));
        bi->min_ts      = cur_ts;
        bi->max_ts      = wadd(cur_ts, (int64_t)br_uv(&ir));
        bi->crc32       = br_u32le(&ir);
        bi->parent_row0 = p_acc;
        bi->child_row0  = c_acc;
        /* Blocks lie in [data0, dict_off); written blocks never exceed block_target parent rows, nor the
           writer's level budget (one message may exceed it on its own, up to AURA_MAX_MSG_LEVELS) */
        int64_t c_cap = 4 * (int64_t)f->schema.block_target > 262144 ? 4 * (int64_t)f->schema.block_target : 262144;
        if (bi->parent_rows <= 1) c_cap = AURA_MAX_MSG_LEVELS;
        if (ir.err || bi->parent_rows < 0 || bi->child_rows < 0 ||
            (uint64_t)bi->parent_rows > f->schema.block_target || bi->child_rows > c_cap ||
            (bi->parent_rows == 0 && bi->child_rows != 0) ||
            bi->parent_rows > INT64_MAX - p_acc || bi->child_rows > INT64_MAX - c_acc ||
            bi->offset < data0 || bi->len > dict_off || bi->offset > dict_off - bi->len)
            return AURA_ERR_CORRUPT;
        p_acc += bi->parent_rows;
        c_acc += bi->child_rows;
    }
    if (ir.err || ir.p != ir.end) return AURA_ERR_CORRUPT;
    f->tot_parent = p_acc;
    f->tot_child  = c_acc;
    return AURA_OK;
}

static AuraFile *file_alloc(void) {
    AuraFile *f = (AuraFile *)calloc(1, sizeof(AuraFile));
    if (f && pthread_mutex_init(&f->dict_mu, NULL) != 0) { free(f); return NULL; }
    return f;
}

int aura_file_open_mem(AuraFile **out, const uint8_t *data, int64_t len, int verify_crc) {
    if (!out || !data || len < 0) return AURA_ERR_ARGS;
    if (isa_check() != AURA_OK) return AURA_ERR_ISA;
    if (len < AURA_MIN_FILE) return AURA_ERR_CORRUPT;
    AuraFile *f = file_alloc();
    if (!f) return AURA_ERR_NOMEM;
    f->data = data;
    f->len  = len;
    int rc = parse_aura_container(f, verify_crc);
    if (rc != AURA_OK) { aura_file_close(f); return rc; }
    *out = f;
    return AURA_OK;
}

int aura_file_open_path(AuraFile **out, const char *path, int verify_crc) {
    if (!out || !path) return AURA_ERR_ARGS;
    if (isa_check() != AURA_OK) return AURA_ERR_ISA;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return AURA_ERR_IO;
    struct stat st;
    if (fstat(fd, &st) != 0) { close(fd); return AURA_ERR_IO; }
    if (st.st_size < AURA_MIN_FILE) { close(fd); return AURA_ERR_CORRUPT; }
    void *map = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) return AURA_ERR_IO;

    AuraFile *f = file_alloc();
    if (!f) { munmap(map, (size_t)st.st_size); return AURA_ERR_NOMEM; }
    f->data    = (const uint8_t *)map;
    f->len     = (int64_t)st.st_size;
    f->is_mmap = 1;
    int rc = parse_aura_container(f, verify_crc);
    if (rc != AURA_OK) { aura_file_close(f); return rc; }
    *out = f;
    return AURA_OK;
}

void aura_file_close(AuraFile *f) {
    if (!f) return;
    if (f->is_mmap && f->data) munmap((void *)f->data, (size_t)f->len);
    free(f->blocks);
    for (uint32_t m = 0; m < f->nmeta; m++) { free(f->meta[m].key); free(f->meta[m].val); }
    for (uint32_t i = 0; i < AURA_MAX_SLOTS; i++) { free(f->dicts[i].offs); free(f->dicts[i].bytes); }
    pthread_mutex_destroy(&f->dict_mu);
    free(f);
}

const AuraSchema    *aura_file_schema(const AuraFile *f) { return f ? &f->schema : NULL; }
int64_t              aura_file_num_blocks(const AuraFile *f) { return f ? f->nblocks : 0; }
int64_t              aura_file_parent_rows(const AuraFile *f) { return f ? f->tot_parent : 0; }
int64_t              aura_file_child_rows(const AuraFile *f) { return f ? f->tot_child : 0; }
const AuraBlockInfo *aura_file_block_info(const AuraFile *f, int64_t b) {
    return (f && b >= 0 && b < f->nblocks) ? &f->blocks[b] : NULL;
}

void aura_file_deps_mask(const AuraFile *f, const AuraMask *want_mask, AuraMask *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!f || !want_mask) return;
    for (uint32_t i = 0; i < f->schema.num_slots; i++)
        if (mask_has(want_mask, i)) mask_or(out, &f->deps_mask[i]);
}

uint32_t aura_file_str_count(const AuraFile *f, uint32_t slot_idx) {
    return (f && slot_idx < f->schema.num_slots) ? (uint32_t)f->dicts[slot_idx].count : 0;
}

/* Decode a dictionary once; double-checked under the file's mutex so concurrent readers share one decode.
   The AuraFile is logically const: only this lazily filled cache is written. */
static int file_dict_load(const AuraFile *cf, uint32_t slot_idx) {
    AuraFile *f = (AuraFile *)cf;
    RDict *d = &f->dicts[slot_idx];
    int st = __atomic_load_n(&d->state, __ATOMIC_ACQUIRE);
    if (st == 0) {
        pthread_mutex_lock(&f->dict_mu);
        st = __atomic_load_n(&d->state, __ATOMIC_RELAXED);
        if (st == 0) {
            int rc = (aura_crc32(d->rec, d->rec_len, 0) != d->rec_crc) ? AURA_ERR_CRC : rdict_decode(d);
            st = (rc == AURA_OK) ? 1 : rc;
            __atomic_store_n(&d->state, st, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&f->dict_mu);
    }
    return st > 0 ? AURA_OK : st;
}

int aura_file_str_dict(const AuraFile *f, uint32_t slot_idx, int64_t *out_count,
                       const int64_t **out_offsets, const uint8_t **out_bytes) {
    if (!f || slot_idx >= f->schema.num_slots || f->schema.slots[slot_idx].phys_kind != AURA_KIND_STR ||
        !out_count || !out_offsets || !out_bytes)
        return AURA_ERR_ARGS;
    int rc = file_dict_load(f, slot_idx);
    if (rc != AURA_OK) return rc;
    const RDict *d = &f->dicts[slot_idx];
    *out_count   = d->count;
    *out_offsets = d->offs;
    *out_bytes   = d->bytes;
    return AURA_OK;
}

uint32_t       aura_file_meta_count(const AuraFile *f) { return f ? f->nmeta : 0; }
const char    *aura_file_meta_key(const AuraFile *f, uint32_t idx) { return (f && idx < f->nmeta) ? f->meta[idx].key : NULL; }
const uint8_t *aura_file_meta_val(const AuraFile *f, uint32_t idx, uint32_t *out_len) {
    if (!f || idx >= f->nmeta) return NULL;
    if (out_len) *out_len = f->meta[idx].len;
    return f->meta[idx].val;
}

/* Key of a stored time value that compares as the value does in `order` (AURA_ORDER_*): +0.0 and -0.0 get
   the same key, NaNs sort beyond the infinities. Returns 0 for a value that is not a bit pattern of the
   order (a float32 / float16 order holds 0 .. 2^32 - 1 / 2^16 - 1). */
static int ts_key(int order, int64_t v, int64_t *key) {
    if (order == AURA_ORDER_UINT64) { *key = (int64_t)((uint64_t)v ^ (1ULL << 63)); return 1; }
    if (order == AURA_ORDER_F64) { *key = v < 0 ? -(v & INT64_MAX) : v; return 1; }
    if (order == AURA_ORDER_F32 || order == AURA_ORDER_F16) {
        int64_t sign = (order == AURA_ORDER_F32) ? (1LL << 31) : (1LL << 15);
        if (v < 0 || v >= 2 * sign) return 0;
        *key = v >= sign ? -(v - sign) : v;
        return 1;
    }
    *key = v;
    return 1;
}

/* The stored value of a key of ts_key (+0.0 for the key of both zeros) */
static int64_t ts_unkey(int order, int64_t key) {
    if (order == AURA_ORDER_UINT64) return (int64_t)((uint64_t)key ^ (1ULL << 63));
    if (order == AURA_ORDER_F64) return key < 0 ? (int64_t)((uint64_t)-key | (1ULL << 63)) : key;
    if (order == AURA_ORDER_F32) return key < 0 ? -key + (1LL << 31) : key;
    if (order == AURA_ORDER_F16) return key < 0 ? -key + (1LL << 15) : key;
    return key;
}

/* A NaN of a float order (magnitude bits above the infinity's) */
static int ts_is_nan(int order, int64_t v) {
    if (order == AURA_ORDER_F64) return (uint64_t)(v & INT64_MAX) > 0x7FF0000000000000ULL;
    if (order == AURA_ORDER_F32) return (v & 0x7FFFFFFF) > 0x7F800000;
    if (order == AURA_ORDER_F16) return (v & 0x7FFF) > 0x7C00;
    return 0;
}

/* Keys [*lo, *hi] that hold every non-NaN time of a block whose stored times lie in [mn, mx] as int64
   (the block directory; mn <= mx). Where the int64 order and `order` disagree (values of both signs of a
   float, both halves of uint64) or an end is a NaN, that end is open: the result has bit 0 set when *lo
   may lie far below the block's smallest key, bit 1 when *hi may lie far above its largest. */
static int ts_key_range(int order, int64_t mn, int64_t mx, int64_t *lo, int64_t *hi) {
    int64_t a, b;
    *lo = INT64_MIN;
    *hi = INT64_MAX;
    if (!ts_key(order, mn, &a) || !ts_key(order, mx, &b)) return 3; /* not bit patterns of the order */
    int64_t sign = order == AURA_ORDER_F32 ? (1LL << 31) : order == AURA_ORDER_F16 ? (1LL << 15)
                 : order == AURA_ORDER_F64 ? 0 : -1;
    if (order == AURA_ORDER_UINT64 && mn < 0 && mx >= 0) return 3;
    if (sign >= 0 && mn < sign && mx >= sign) {
        /* both signs: the positive part ends at the largest int64 (F64), the negative part at it (F32/F16) */
        if (sign == 0) { *hi = b; return ts_is_nan(order, mx) ? 3 : 1; }
        *lo = b;
        return ts_is_nan(order, mx) ? 3 : 2;
    }
    int neg = (sign == 0 && mx < 0) || (sign > 0 && mn >= sign);
    int64_t vlo = neg ? mx : mn, vhi = neg ? mn : mx;
    int open = 0;
    if (ts_is_nan(order, vlo)) open |= 1; else *lo = neg ? b : a;
    if (ts_is_nan(order, vhi)) open |= 2; else *hi = neg ? a : b;
    return open;
}

/* Keys of block b's times: from the directory, and from the decoded time slot for the open ends of
   ts_key_range that `need` asks for (bit 0: the low end, bit 1: the high end). Null and NaN times are left
   out. 1 with [*lo, *hi], 0 when the block holds no such time, < 0 when it does not decode. */
static int ts_block_keys(const AuraFile *f, int order, int64_t b, int need, int64_t *lo, int64_t *hi) {
    const AuraBlockInfo *bi = &f->blocks[b];
    if (bi->parent_rows <= 0 || bi->min_ts > bi->max_ts) return 0; /* min > max: no time in the block */
    if (!(ts_key_range(order, bi->min_ts, bi->max_ts, lo, hi) & need)) return 1;
    int ts = f->schema.ts_slot;
    int64_t n = bi->parent_rows;
    int64_t *v = (int64_t *)malloc(sizeof(int64_t) * (size_t)n);
    uint8_t *nl = (uint8_t *)malloc((size_t)n);
    AuraColOut *outs = (AuraColOut *)calloc(AURA_MAX_SLOTS, sizeof(AuraColOut));
    int rc = AURA_ERR_NOMEM, got = 0;
    if (v && nl && outs) {
        AuraMask m = {{0}};
        mask_set(&m, (uint32_t)ts);
        outs[ts].data = v;   /* as stored: ticks, or the bits of a raw double */
        outs[ts].nulls = nl;
        rc = aura_file_read_blocks(f, b, b + 1, &m, outs, NULL, 1, 1);
    }
    for (int64_t i = 0; rc == AURA_OK && i < n; i++) {
        int64_t k;
        if (nl[i] || ts_is_nan(order, v[i]) || !ts_key(order, v[i], &k)) continue;
        if (!got || k < *lo) *lo = k;
        if (!got || k > *hi) *hi = k;
        got = 1;
    }
    free(v);
    free(nl);
    free(outs);
    return rc != AURA_OK ? rc : got;
}

static int ts_resolve_order(const AuraFile *f, int order) {
    if (order != AURA_ORDER_AUTO) return order;
    const AuraSlot *ts = f->schema.ts_slot >= 0 ? &f->schema.slots[f->schema.ts_slot] : NULL;
    if (ts && ts->phys_kind == AURA_KIND_FLOAT64 && ts->scale == 255) return AURA_ORDER_F64;
    if (ts && ts->phys_kind == AURA_KIND_INT64 && (ts->slot_flags & AURA_SF_F32)) return AURA_ORDER_F32;
    return AURA_ORDER_INT64;
}

int aura_file_block_time_range(const AuraFile *f, int order, int64_t block_idx, int64_t *out_min, int64_t *out_max) {
    if (!f || !out_min || !out_max || order < AURA_ORDER_AUTO || order > AURA_ORDER_F16 || f->schema.ts_slot < 0 ||
        block_idx < 0 || block_idx >= f->nblocks)
        return AURA_ERR_ARGS;
    order = ts_resolve_order(f, order);
    int64_t lo, hi;
    int r = ts_block_keys(f, order, block_idx, 3, &lo, &hi);
    if (r > 0) { *out_min = ts_unkey(order, lo); *out_max = ts_unkey(order, hi); }
    return r;
}

int aura_file_select_blocks(const AuraFile *f, int has_start, int64_t start_ts,
                            int has_end, int64_t end_ts,
                            int64_t *out_b0, int64_t *out_b1,
                            int64_t *out_parent_rows, int64_t *out_child_rows) {
    return aura_file_select_blocks_by(f, AURA_ORDER_AUTO, has_start, start_ts, has_end, end_ts,
                                      out_b0, out_b1, out_parent_rows, out_child_rows);
}

int aura_file_select_blocks_by(const AuraFile *f, int order, int has_start, int64_t start_ts,
                               int has_end, int64_t end_ts,
                               int64_t *out_b0, int64_t *out_b1,
                               int64_t *out_parent_rows, int64_t *out_child_rows) {
    if (!f || !out_b0 || !out_b1 || order < AURA_ORDER_AUTO || order > AURA_ORDER_F16) return AURA_ERR_ARGS;
    if ((has_start || has_end) && f->schema.ts_slot < 0) return AURA_ERR_ARGS; /* nothing to select on */
    order = ts_resolve_order(f, order);
    int64_t ks = 0, ke = 0;
    if ((has_start && !ts_key(order, start_ts, &ks)) || (has_end && !ts_key(order, end_ts, &ke)))
        return AURA_ERR_ARGS;
    int64_t b0 = 0, b1 = f->nblocks;
    if (has_start || has_end) {
        b0 = f->nblocks;
        b1 = 0;
        for (int64_t b = 0; b < f->nblocks; b++) {
            const AuraBlockInfo *bi = &f->blocks[b];
            int64_t lo, hi;
            if (bi->min_ts > bi->max_ts) continue; /* no time in the block (every time null) */
            int open = ts_key_range(order, bi->min_ts, bi->max_ts, &lo, &hi);
            if (has_start && hi < ks) continue;
            if (has_end && lo > ke) continue;
            int need = (has_end ? 1 : 0) | (has_start ? 2 : 0);
            if (open & need) {
                /* the directory cannot tell (times on both sides of the order's sign): look at the times */
                int r = ts_block_keys(f, order, b, need, &lo, &hi);
                if (r == 0 || (r > 0 && ((has_start && hi < ks) || (has_end && lo > ke)))) continue;
            }
            if (b < b0) b0 = b;
            if (b + 1 > b1) b1 = b + 1;
        }
        if (b0 >= b1) { b0 = 0; b1 = 0; }
    }
    *out_b0 = b0;
    *out_b1 = b1;
    int64_t pr = 0, cr = 0;
    for (int64_t b = b0; b < b1; b++) {
        pr += f->blocks[b].parent_rows;
        cr += f->blocks[b].child_rows;
    }
    if (out_parent_rows) *out_parent_rows = pr;
    if (out_child_rows)  *out_child_rows  = cr;
    return AURA_OK;
}

/* Persistent Thread Pool (fork-safe, thread-local WorkerScratch reuse) */
static pthread_key_t g_ws_key;
static pthread_once_t g_ws_once = PTHREAD_ONCE_INIT;
static void tls_ws_free(void *p) { if (p) { ws_free((WorkerScratch *)p); free(p); } }
static void tls_ws_init(void) { pthread_key_create(&g_ws_key, tls_ws_free); }

static WorkerScratch *tls_ws_take(void) {
    pthread_once(&g_ws_once, tls_ws_init);
    WorkerScratch *ws = (WorkerScratch *)pthread_getspecific(g_ws_key);
    if (ws) { pthread_setspecific(g_ws_key, NULL); return ws; }
    ws = (WorkerScratch *)calloc(1, sizeof(WorkerScratch));
    if (!ws || bht_init(&ws->bht, 4096) < 0) { ws_free(ws); free(ws); return NULL; }
    return ws;
}

static void tls_ws_give(WorkerScratch *ws) {
    if (!ws) return;
    if (ws->bht.cap > (1ULL << 18) || ws->row_cap > (1LL << 21)) { ws_free(ws); free(ws); return; }
    if (pthread_getspecific(g_ws_key) || pthread_setspecific(g_ws_key, ws) != 0) {
        ws_free(ws); free(ws);
    }
}

typedef struct {
    const AuraFile  *file;
    int64_t          b0, b1;
    int64_t          base_p0, base_c0;
    AuraMask         exec_mask;
    AuraMask         want_mask;
    AuraColOut      *out_cols;
    int64_t        **out_gc;
    const DepthSink *dsink;
    const AuraColOut *flat_cols;  /* aura_file_read_flat: parent slots repeated on their child rows */
    uint8_t         *flat_group;  /* aura_file_read_flat: group of every child row */
    int              verify_crc;
    int              use_nt;
    int64_t          next_idx;
    int              rc;
} ReadJob;

/* Repeat every value of src (n_parent items of esz bytes) on the cnt[m] = sum of the group counts of its
   row, into dst. The counts were checked by decode_block to add up to the block's child rows. */
/* Message values repeated on their level rows, and each level row's group. Messages hold a few levels each
   (and groups are empty at random), so a branch on every count mispredicts: each message (or group run)
   writes 8 items without one, the next overwrites the spill, and only longer ones loop. The last 8 rows of
   the block are written exactly, since the rows after them belong to a block another thread may write. */
static void flat_repeat(const void *src, void *dst, size_t esz, int64_t n_parent, int n_groups,
                        const int64_t *const *gc, int64_t n_child) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *sp = (const uint8_t *)src;
    int64_t pos = 0;
    for (int64_t m = 0; m < n_parent; m++) {
        int64_t c = 0;
        for (int g = 0; g < n_groups; g++) c += gc[g][m];
        switch (esz) {
            case 8: {
                uint64_t v; memcpy(&v, sp + 8 * m, 8);
                uint64_t *o = (uint64_t *)(d + 8 * (size_t)pos);
                if (pos + 8 <= n_child) {
                    for (int k = 0; k < 8; k++) o[k] = v;
                    for (int64_t k = 8; k < c; k++) o[k] = v;
                } else {
                    for (int64_t k = 0; k < c; k++) o[k] = v;
                }
                break;
            }
            case 4: {
                uint32_t v; memcpy(&v, sp + 4 * m, 4);
                uint32_t *o = (uint32_t *)(d + 4 * (size_t)pos);
                if (pos + 8 <= n_child) {
                    for (int k = 0; k < 8; k++) o[k] = v;
                    for (int64_t k = 8; k < c; k++) o[k] = v;
                } else {
                    for (int64_t k = 0; k < c; k++) o[k] = v;
                }
                break;
            }
            case 1:
                if (pos + 8 <= n_child) {
                    uint64_t v = 0x0101010101010101ULL * sp[m];
                    memcpy(d + pos, &v, 8);
                    if (c > 8) memset(d + pos + 8, sp[m], (size_t)(c - 8));
                } else {
                    memset(d + pos, sp[m], (size_t)c);
                }
                break;
            default:
                for (int64_t k = 0; k < c; k++) memcpy(d + esz * (size_t)(pos + k), sp + esz * (size_t)m, esz);
                break;
        }
        pos += c;
    }
}

static size_t out_elem_size(const AuraSlot *sl) {
    switch (sl->phys_kind) {
        case AURA_KIND_BOOL:    return 1;
        case AURA_KIND_STR:     return 4;
        case AURA_KIND_BYTES16: return 16;
        default:                return 8;
    }
}

/* aura_file_read_flat, after block b was decoded: its parent slots repeated on its child rows */
static void flat_expand(const ReadJob *J, const AuraBlockInfo *bi) {
    const AuraSchema *s = &J->file->schema;
    int64_t p0 = bi->parent_row0 - J->base_p0, c0 = bi->child_row0 - J->base_c0, np = bi->parent_rows;
    const int64_t *gc[AURA_MAX_GROUPS];
    for (int g = 0; g < s->num_groups; g++) gc[g] = J->out_gc[g] + p0;
    const int64_t nc = bi->child_rows;
    if (J->flat_group) { /* as flat_repeat: 8 bytes per group run without a branch on its length */
        uint8_t *d = J->flat_group + c0;
        int64_t pos = 0;
        for (int64_t m = 0; m < np; m++)
            for (int g = 0; g < s->num_groups; g++) {
                int64_t c = gc[g][m];
                if (pos + 8 <= nc) {
                    uint64_t v = 0x0101010101010101ULL * (uint64_t)g;
                    memcpy(d + pos, &v, 8);
                    if (c > 8) memset(d + pos + 8, g, (size_t)(c - 8));
                } else {
                    memset(d + pos, g, (size_t)c);
                }
                pos += c;
            }
    }
    if (!J->flat_cols) return;
    for (uint32_t i = 0; i < s->num_slots; i++) {
        const AuraSlot *sl = &s->slots[i];
        const AuraColOut *o = &J->out_cols[i], *fo = &J->flat_cols[i];
        if (sl->axis != 0 || !mask_has(&J->want_mask, i)) continue;
        size_t esz = out_elem_size(sl);
        if (fo->data && o->data)
            flat_repeat((const uint8_t *)o->data + esz * (size_t)p0, (uint8_t *)fo->data + esz * (size_t)c0,
                        esz, np, s->num_groups, gc, nc);
        if (fo->nulls && o->nulls)
            flat_repeat(o->nulls + p0, fo->nulls + c0, 1, np, s->num_groups, gc, nc);
        if (fo->hi && o->hi)
            flat_repeat(o->hi + p0, fo->hi + c0, 8, np, s->num_groups, gc, nc);
    }
}

static void *read_worker(void *arg) {
    ReadJob *J = (ReadJob *)arg;
    WorkerScratch *ws = tls_ws_take();
    if (!ws) {
        int z = 0;
        __atomic_compare_exchange_n(&J->rc, &z, AURA_ERR_NOMEM, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        return NULL;
    }
    const AuraFile *f = J->file;
    for (;;) {
        if (__atomic_load_n(&J->rc, __ATOMIC_RELAXED) != 0) break;
        int64_t b = __atomic_fetch_add(&J->next_idx, 1, __ATOMIC_RELAXED);
        if (b >= J->b1) break;
        const AuraBlockInfo *bi = &f->blocks[b];
        const uint8_t *bptr = f->data + bi->offset;
        if (J->verify_crc && aura_crc32(bptr, (int64_t)bi->len, 0) != bi->crc32) {
            int z = 0;
            __atomic_compare_exchange_n(&J->rc, &z, AURA_ERR_CRC, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            break;
        }
        int rc = decode_block(&f->schema, f->str_count, ws, bptr, (int64_t)bi->len,
                              bi->parent_rows, bi->child_rows, bi->child_row0,
                              bi->parent_row0 - J->base_p0, bi->child_row0 - J->base_c0,
                              &J->exec_mask, &J->want_mask, J->out_cols, J->out_gc,
                              J->dsink, J->use_nt);
        if (rc == AURA_OK && (J->flat_cols || J->flat_group)) flat_expand(J, bi);
        if (rc != AURA_OK) {
            int z = 0;
            __atomic_compare_exchange_n(&J->rc, &z, rc, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            break;
        }
    }
    tls_ws_give(ws);
    return NULL;
}

static struct {
    pthread_mutex_t mu;
    pthread_cond_t  go, done;
    int             n, want, active, busy;
    int64_t         gen;
    void           *(*worker)(void *);
    void           *arg;
} g_pool = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0, 0, 0, 0, NULL, NULL};

static pthread_once_t g_pool_once = PTHREAD_ONCE_INIT;
static void pool_fork_child(void) {
    pthread_mutex_init(&g_pool.mu, NULL);
    pthread_cond_init(&g_pool.go, NULL);
    pthread_cond_init(&g_pool.done, NULL);
    g_pool.n = g_pool.want = g_pool.active = g_pool.busy = 0;
    g_pool.gen = 0; g_pool.worker = NULL; g_pool.arg = NULL;
}
static void pool_init_once(void) { pthread_atfork(NULL, NULL, pool_fork_child); }

static void *pool_thread_main(void *unused) {
    (void)unused;
    int64_t seen = 0;
    pthread_mutex_lock(&g_pool.mu);
    for (;;) {
        while (!(g_pool.want > 0 && g_pool.gen != seen))
            pthread_cond_wait(&g_pool.go, &g_pool.mu);
        seen = g_pool.gen;
        g_pool.want--;
        g_pool.active++;
        void *(*fn)(void *) = g_pool.worker;
        void *arg = g_pool.arg;
        pthread_mutex_unlock(&g_pool.mu);
        fn(arg);
        pthread_mutex_lock(&g_pool.mu);
        if (--g_pool.active == 0) pthread_cond_signal(&g_pool.done);
    }
    return NULL;
}

static void run_pool_job(void *(*worker)(void *), void *arg, int64_t nitems, int32_t nthreads) {
    if (nitems <= 0) return;
    if (nthreads <= 0) {
        long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
        nthreads = ncpu > 0 ? (int32_t)ncpu : 4;
    }
    if (nthreads > nitems) nthreads = (int32_t)nitems;
    if (nthreads > 64) nthreads = 64;
    if (nthreads <= 1) {
        worker(arg);
        return;
    }

    pthread_once(&g_pool_once, pool_init_once);
    int helpers = nthreads - 1;
    pthread_mutex_lock(&g_pool.mu);
    if (!g_pool.busy) {
        g_pool.busy = 1;
        while (g_pool.n < helpers) {
            pthread_t th;
            if (pthread_create(&th, NULL, pool_thread_main, NULL) != 0) break;
            pthread_detach(th);
            g_pool.n++;
        }
        g_pool.worker = worker;
        g_pool.arg    = arg;
        g_pool.want   = helpers < g_pool.n ? helpers : g_pool.n;
        g_pool.gen++;
        pthread_cond_broadcast(&g_pool.go);
        pthread_mutex_unlock(&g_pool.mu);

        worker(arg);

        pthread_mutex_lock(&g_pool.mu);
        g_pool.want = 0;
        while (g_pool.active > 0) pthread_cond_wait(&g_pool.done, &g_pool.mu);
        g_pool.worker = NULL;
        g_pool.arg    = NULL;
        g_pool.busy   = 0;
        pthread_mutex_unlock(&g_pool.mu);
        return;
    }
    pthread_mutex_unlock(&g_pool.mu);

    /* Fallback if pool is busy on another thread */
    pthread_t th[64];
    int started = 0;
    for (int i = 0; i < helpers; i++)
        if (pthread_create(&th[i], NULL, worker, arg) == 0) started++;
    worker(arg);
    for (int i = 0; i < started; i++) pthread_join(th[i], NULL);
}

static int run_read_job(ReadJob *J, int32_t nthreads) {
    run_pool_job(read_worker, J, J->b1 - J->b0, nthreads);
    return J->rc;
}

/* Bitmap output writes whole bytes, so every block but the last of the range must hold a multiple of 8 rows
   on the axis of a slot read as a bitmap (else two blocks would share a byte) */
int aura_file_blocks_aligned(const AuraFile *f, int64_t b0, int64_t b1) {
    if (!f || b0 < 0 || b1 < b0 || b1 > f->nblocks) return 0;
    int mask = 3; /* bit 0 = parent 8-row aligned, bit 1 = child 8-row aligned */
    for (int64_t b = b0; b + 1 < b1 && mask; b++) {
        if (f->blocks[b].parent_rows & 7) mask &= ~1;
        if (f->blocks[b].child_rows & 7)  mask &= ~2;
    }
    return mask;
}

int aura_file_read_blocks(const AuraFile *f, int64_t b0, int64_t b1,
                          const AuraMask *want_mask, AuraColOut *out_cols,
                          int64_t **out_group_counts, int32_t nthreads, int verify_crc) {
    if (!f || !want_mask || b0 < 0 || b1 < b0 || b1 > f->nblocks) return AURA_ERR_ARGS;
    if (out_cols) {
        int aligned = aura_file_blocks_aligned(f, b0, b1);
        for (uint32_t i = 0; i < f->schema.num_slots; i++)
            if (mask_has(want_mask, i) && (out_cols[i].out_is_f64 & OUT_BITMAPS) &&
                !((aligned >> f->schema.slots[i].axis) & 1))
                return AURA_ERR_ARGS;
    }
    if (b0 == b1) return AURA_OK;

    AuraMask exec_mask;
    aura_file_deps_mask(f, want_mask, &exec_mask);
    int64_t tot_p = 0, tot_c = 0;
    for (int64_t b = b0; b < b1; b++) { tot_p += f->blocks[b].parent_rows; tot_c += f->blocks[b].child_rows; }
    int n_out_cols = mask_count(want_mask);
    int use_nt = ((tot_p + tot_c) * 8LL * (n_out_cols ? n_out_cols : 1)) >= NT_THRESH;

    ReadJob J = {
        .file       = f,
        .b0         = b0,
        .b1         = b1,
        .base_p0    = f->blocks[b0].parent_row0,
        .base_c0    = f->blocks[b0].child_row0,
        .exec_mask  = exec_mask,
        .want_mask  = *want_mask,
        .out_cols   = out_cols,
        .out_gc     = out_group_counts,
        .dsink      = NULL,
        .verify_crc = verify_crc,
        .use_nt     = use_nt,
        .next_idx   = b0,
        .rc         = AURA_OK
    };
    return run_read_job(&J, nthreads);
}

int aura_file_read_flat(const AuraFile *f, int64_t b0, int64_t b1, const AuraMask *want_mask,
                        AuraColOut *out_cols, const AuraColOut *flat_cols, uint8_t *out_group,
                        int64_t **out_group_counts, int32_t nthreads, int verify_crc) {
    if (!f || !want_mask || !out_cols || b0 < 0 || b1 < b0 || b1 > f->nblocks) return AURA_ERR_ARGS;
    if (f->schema.num_groups == 0 || !out_group_counts) return AURA_ERR_ARGS;
    for (int g = 0; g < f->schema.num_groups; g++)
        if (!out_group_counts[g]) return AURA_ERR_ARGS;
    for (uint32_t i = 0; i < f->schema.num_slots; i++) /* bitmaps only through aura_file_read_blocks */
        if (mask_has(want_mask, i) && (out_cols[i].out_is_f64 & OUT_BITMAPS)) return AURA_ERR_ARGS;
    if (flat_cols)
        for (uint32_t i = 0; i < f->schema.num_slots; i++) {
            const AuraColOut *o = &out_cols[i], *fo = &flat_cols[i];
            if (!fo->data && !fo->nulls && !fo->hi) continue;
            /* a flat copy repeats what the parent buffers hold: same slots, same element type */
            if (f->schema.slots[i].axis != 0 || !mask_has(want_mask, i) || (fo->data && !o->data) ||
                (fo->nulls && !o->nulls) || (fo->hi && !o->hi) || fo->out_is_f64 != o->out_is_f64)
                return AURA_ERR_ARGS;
        }
    if (b0 == b1) return AURA_OK;

    AuraMask exec_mask;
    aura_file_deps_mask(f, want_mask, &exec_mask);
    int64_t tot_p = 0, tot_c = 0;
    for (int64_t b = b0; b < b1; b++) { tot_p += f->blocks[b].parent_rows; tot_c += f->blocks[b].child_rows; }
    int n_out_cols = mask_count(want_mask);
    int use_nt = ((tot_p + tot_c) * 8LL * (n_out_cols ? n_out_cols : 1)) >= NT_THRESH;
    ReadJob J = {
        .file       = f,
        .b0         = b0,
        .b1         = b1,
        .base_p0    = f->blocks[b0].parent_row0,
        .base_c0    = f->blocks[b0].child_row0,
        .exec_mask  = exec_mask,
        .want_mask  = *want_mask,
        .out_cols   = out_cols,
        .out_gc     = out_group_counts,
        .dsink      = NULL,
        .flat_cols  = flat_cols,
        .flat_group = out_group,
        .verify_crc = verify_crc,
        .use_nt     = use_nt,
        .next_idx   = b0,
        .rc         = AURA_OK
    };
    return run_read_job(&J, nthreads);
}

int aura_file_read_depth(const AuraFile *f, int64_t b0, int64_t b1, int32_t depth,
                         int as_float, int64_t *out_ts,
                         void *out_bid_px, void *out_bid_qty,
                         void *out_ask_px, void *out_ask_qty,
                         int32_t nthreads, int verify_crc) {
    return aura_file_read_depth_ex(f, b0, b1, depth, as_float, out_ts, NULL, out_bid_px, out_bid_qty,
                                   out_ask_px, out_ask_qty, nthreads, verify_crc);
}

int aura_file_read_depth_ex(const AuraFile *f, int64_t b0, int64_t b1, int32_t depth,
                            int as_float, int64_t *out_ts, uint8_t *out_ts_nulls,
                            void *out_bid_px, void *out_bid_qty,
                            void *out_ask_px, void *out_ask_qty,
                            int32_t nthreads, int verify_crc) {
    if (!f || b0 < 0 || b1 < b0 || b1 > f->nblocks || depth < 1 || depth > 64) return AURA_ERR_ARGS;
    if (!out_bid_px || !out_bid_qty || !out_ask_px || !out_ask_qty) return AURA_ERR_ARGS;
    {
        int has_px = 0, has_qty = 0;
        for (uint32_t i = 0; i < f->schema.num_slots; i++) {
            if (f->schema.slots[i].pred_op == AURA_OP_LADDER) has_px = 1;
            if (f->schema.slots[i].pred_op == AURA_OP_STATE) has_qty = 1;
        }
        if (!has_px || !has_qty || f->schema.key_mode != AURA_KEY_GROUP_PRICE) return AURA_ERR_SCHEMA;
    }
    if (b0 == b1) return AURA_OK;

    /* Needs the ladder (price) slot, the primary state (quantity) slot and optionally the timestamp */
    AuraMask want = {{0}}, exec = {{0}}, none = {{0}};
    for (uint32_t i = 0; i < f->schema.num_slots; i++) {
        if (f->schema.slots[i].pred_op == AURA_OP_LADDER) mask_set(&want, i);
        if (f->schema.slots[i].pred_op == AURA_OP_STATE) { mask_set(&want, i); break; }
    }
    if ((out_ts || out_ts_nulls) && f->schema.ts_slot >= 0) mask_set(&want, (uint32_t)f->schema.ts_slot);
    aura_file_deps_mask(f, &want, &exec);

    DepthSink ds = {
        .depth_k  = depth,
        .as_float = as_float,
        .out_ts   = out_ts,
        .out_ts_nulls = out_ts_nulls,
        .bid_px   = out_bid_px,
        .bid_qty  = out_bid_qty,
        .ask_px   = out_ask_px,
        .ask_qty  = out_ask_qty
    };
    ReadJob J = {
        .file       = f,
        .b0         = b0,
        .b1         = b1,
        .base_p0    = f->blocks[b0].parent_row0,
        .base_c0    = f->blocks[b0].child_row0,
        .exec_mask  = exec,
        .want_mask  = none,
        .out_cols   = NULL,
        .out_gc     = NULL,
        .dsink      = &ds,
        .verify_crc = verify_crc,
        .use_nt     = 0,
        .next_idx   = b0,
        .rc         = AURA_OK
    };
    return run_read_job(&J, nthreads);
}

int aura_file_read_wide(const AuraFile *f, int64_t b0, int64_t b1, const AuraMask *want_mask,
                        const int32_t *cols, const uint8_t *out_is_f64, void **const *out,
                        uint8_t **const *out_absent, int32_t nthreads, int verify_crc) {
    if (!f || !want_mask || !cols || !out || b0 < 0 || b1 < b0 || b1 > f->nblocks) return AURA_ERR_ARGS;
    if (cols[0] < 0 || cols[1] < 0 || cols[0] + cols[1] < 1) return AURA_ERR_ARGS;
    const AuraSchema *s = &f->schema;
    if (s->num_groups != 2) return AURA_ERR_SCHEMA;
    DepthSink *ds = (DepthSink *)calloc(1, sizeof(DepthSink));
    if (!ds) return AURA_ERR_NOMEM;
    ds->wide_cols[0] = cols[0];
    ds->wide_cols[1] = cols[1];
    int any = 0, rc = AURA_OK;
    for (uint32_t i = 0; i < s->num_slots; i++) {
        if (!mask_has(want_mask, i)) continue;
        const AuraSlot *sl = &s->slots[i];
        int f64 = out_is_f64 && out_is_f64[i];
        /* plain numbers only: no nulls, no exceptions; raw IEEE bits (scale 255) only as doubles */
        if (sl->axis != 1 || !out[i] || (sl->phys_kind != AURA_KIND_INT64 && sl->phys_kind != AURA_KIND_FLOAT64) ||
            (sl->slot_flags & (AURA_SF_NULLABLE | AURA_SF_EXCEPTIONS)) || (sl->scale == 255 && !f64)) {
            rc = AURA_ERR_ARGS;
            break;
        }
        ds->wide_out[i] = out[i];
        ds->wide_absent[i] = out_absent ? out_absent[i] : NULL;
        ds->wide_f64[i] = (uint8_t)f64;
        any = 1;
    }
    if (rc == AURA_OK && any && b0 < b1) {
        AuraMask exec_mask;
        aura_file_deps_mask(f, want_mask, &exec_mask);
        ReadJob J = {
            .file       = f,
            .b0         = b0,
            .b1         = b1,
            .base_p0    = f->blocks[b0].parent_row0,
            .base_c0    = f->blocks[b0].child_row0,
            .exec_mask  = exec_mask,
            .want_mask  = *want_mask,
            .out_cols   = NULL,
            .out_gc     = NULL,
            .dsink      = ds,
            .verify_crc = verify_crc,
            .use_nt     = 0,
            .next_idx   = b0,
            .rc         = AURA_OK
        };
        rc = run_read_job(&J, nthreads);
    }
    free(ds);
    return rc;
}

/* =========================================================================
   12. Zero-Allocation L2-Resident Block Scanner (AuraBlockBuf)
   ========================================================================= */

AuraBlockBuf *aura_block_buf_create(const AuraSchema *s, const AuraMask *float_mask) {
    if (!s) return NULL;
    AuraBlockBuf *b = (AuraBlockBuf *)calloc(1, sizeof(AuraBlockBuf));
    if (!b) return NULL;
    for (uint32_t i = 0; i < s->num_slots; i++)
        b->col_is_f64[i] = (uint8_t)(float_mask ? mask_has(float_mask, i) : 0);
    return b;
}

static int block_buf_ensure(AuraBlockBuf *b, const AuraSchema *s, int64_t np, int64_t nc) {
    if (np > b->cap_parent) {
        int64_t ncap = np < 65536 ? 65536 : np;
        for (int g = 0; g < s->num_groups; g++) {
            free(b->group_counts[g]);
            b->group_counts[g] = (int64_t *)malloc(sizeof(int64_t) * (size_t)ncap);
            if (!b->group_counts[g]) return AURA_ERR_NOMEM;
        }
        for (uint32_t i = 0; i < s->num_slots; i++) {
            if (s->slots[i].axis != 0) continue;
            size_t esz = (s->slots[i].phys_kind == AURA_KIND_BOOL) ? 1
                       : (s->slots[i].phys_kind == AURA_KIND_STR)  ? 4
                       : (s->slots[i].phys_kind == AURA_KIND_BYTES16) ? 16 : 8;
            free(b->cols[i]);
            b->cols[i] = malloc(esz * (size_t)ncap);
            if (!b->cols[i]) return AURA_ERR_NOMEM;
            if (s->slots[i].slot_flags & AURA_SF_NULLABLE) {
                free(b->nulls[i]);
                b->nulls[i] = (uint8_t *)malloc((size_t)ncap);
                if (!b->nulls[i]) return AURA_ERR_NOMEM;
            }
            if ((s->slots[i].slot_flags & AURA_SF_EXCEPTIONS) && s->slots[i].phys_kind == AURA_KIND_INT64 &&
                !b->col_is_f64[i]) {
                free(b->hi[i]);
                b->hi[i] = (int64_t *)malloc(sizeof(int64_t) * (size_t)ncap);
                if (!b->hi[i]) return AURA_ERR_NOMEM;
            }
        }
        b->cap_parent = ncap;
    }
    if (nc > b->cap_child) {
        int64_t ncap = nc < 262144 ? 262144 : nc;
        for (uint32_t i = 0; i < s->num_slots; i++) {
            if (s->slots[i].axis != 1) continue;
            size_t esz = (s->slots[i].phys_kind == AURA_KIND_BOOL) ? 1
                       : (s->slots[i].phys_kind == AURA_KIND_STR)  ? 4
                       : (s->slots[i].phys_kind == AURA_KIND_BYTES16) ? 16 : 8;
            free(b->cols[i]);
            b->cols[i] = malloc(esz * (size_t)ncap);
            if (!b->cols[i]) return AURA_ERR_NOMEM;
            if (s->slots[i].slot_flags & AURA_SF_NULLABLE) {
                free(b->nulls[i]);
                b->nulls[i] = (uint8_t *)malloc((size_t)ncap);
                if (!b->nulls[i]) return AURA_ERR_NOMEM;
            }
            if ((s->slots[i].slot_flags & AURA_SF_EXCEPTIONS) && s->slots[i].phys_kind == AURA_KIND_INT64 &&
                !b->col_is_f64[i]) {
                free(b->hi[i]);
                b->hi[i] = (int64_t *)malloc(sizeof(int64_t) * (size_t)ncap);
                if (!b->hi[i]) return AURA_ERR_NOMEM;
            }
        }
        b->cap_child = ncap;
    }
    return AURA_OK;
}

int aura_file_slot_bytes(const AuraFile *f, int64_t *out) {
    if (!f || !out) return AURA_ERR_ARGS;
    uint32_t ns = f->schema.num_slots;
    memset(out, 0, sizeof(int64_t) * (ns + 1));
    WorkerScratch *ws = tls_ws_take();
    if (!ws) return AURA_ERR_NOMEM;
    AuraMask none = {{0}};
    int rc = AURA_OK;
    ws->slot_bytes = out;
    for (int64_t b = 0; b < f->nblocks && rc == AURA_OK; b++) {
        const AuraBlockInfo *bi = &f->blocks[b];
        rc = decode_block(&f->schema, f->str_count, ws, f->data + bi->offset, (int64_t)bi->len,
                          bi->parent_rows, bi->child_rows, bi->child_row0, 0, 0, &none, &none, NULL, NULL, NULL, 0);
    }
    ws->slot_bytes = NULL;
    tls_ws_give(ws);
    if (rc != AURA_OK) return rc;
    for (uint32_t i = 0; i < ns; i++) out[i] += (int64_t)f->dicts[i].rec_len;
    return AURA_OK;
}

int aura_file_scan_block(const AuraFile *f, int64_t block_idx, const AuraMask *want_mask,
                         AuraBlockBuf *buf, int verify_crc) {
    if (!f || !buf || !want_mask || block_idx < 0 || block_idx >= f->nblocks) return AURA_ERR_ARGS;
    const AuraBlockInfo *bi = &f->blocks[block_idx];
    int rc = block_buf_ensure(buf, &f->schema, bi->parent_rows, bi->child_rows);
    if (rc != AURA_OK) return rc;

    const uint8_t *bptr = f->data + bi->offset;
    if (verify_crc && aura_crc32(bptr, (int64_t)bi->len, 0) != bi->crc32)
        return AURA_ERR_CRC;

    AuraColOut outs[AURA_MAX_SLOTS] = {0};
    for (uint32_t i = 0; i < f->schema.num_slots; i++) {
        outs[i].data       = buf->cols[i];
        outs[i].nulls      = buf->nulls[i];
        outs[i].out_is_f64 = buf->col_is_f64[i];
        outs[i].hi         = buf->hi[i];
    }

    AuraMask exec_mask;
    aura_file_deps_mask(f, want_mask, &exec_mask);
    WorkerScratch *ws = tls_ws_take();
    if (!ws) return AURA_ERR_NOMEM;
    rc = decode_block(&f->schema, f->str_count, ws, bptr, (int64_t)bi->len,
                      bi->parent_rows, bi->child_rows, bi->child_row0, 0, 0,
                      &exec_mask, want_mask,
                      outs, buf->group_counts, NULL, 0);
    tls_ws_give(ws);
    if (rc == AURA_OK) {
        buf->parent_rows = bi->parent_rows;
        buf->child_rows  = bi->child_rows;
    }
    return rc;
}

void aura_block_buf_destroy(AuraBlockBuf *b) {
    if (!b) return;
    for (int g = 0; g < AURA_MAX_GROUPS; g++) free(b->group_counts[g]);
    for (int i = 0; i < AURA_MAX_SLOTS; i++) { free(b->cols[i]); free(b->nulls[i]); free(b->hi[i]); }
    free(b);
}

/* Prefetching scanner: worker threads decode the blocks ahead of the caller into a ring of block buffers.
   The ring holds one buffer per worker, the one the caller is reading and one decoded block waiting, so no
   worker waits for a free buffer while the caller keeps up; at most SCAN_MAX_WORKERS workers, the cap of the
   read pool (run_pool_job). */
enum { SCAN_MAX_WORKERS = 64, SCAN_MAX_RING = SCAN_MAX_WORKERS + 2 };

struct AuraScanner {
    const AuraFile *file;
    int64_t         b0, b1;
    int64_t         next_submit;
    int64_t         next_yield;
    int64_t         released_up_to;
    AuraMask        want_mask;
    AuraMask        exec_mask;
    int             verify_crc;
    int             ring_cap;
    int             nworkers;
    int             has_prev;
    int             stop;
    int             err;                  /* a block failed: every later call returns this */
    AuraBlockBuf   *ring[SCAN_MAX_RING];
    int             state[SCAN_MAX_RING]; /* 0 = free, 1 = decoding, 2 = ready */
    int             slot_rc[SCAN_MAX_RING];
    pthread_t       workers[SCAN_MAX_WORKERS];
    pthread_mutex_t mu;
    pthread_cond_t  cv_work;
    pthread_cond_t  cv_ready;
};

static int scanner_decode_into(const AuraScanner *sc, int64_t block_idx, AuraBlockBuf *buf, WorkerScratch *ws) {
    const AuraFile *f = sc->file;
    const AuraBlockInfo *bi = &f->blocks[block_idx];
    int rc = block_buf_ensure(buf, &f->schema, bi->parent_rows, bi->child_rows);
    if (rc != AURA_OK) return rc;
    const uint8_t *bptr = f->data + bi->offset;
    if (sc->verify_crc && aura_crc32(bptr, (int64_t)bi->len, 0) != bi->crc32)
        return AURA_ERR_CRC;

    AuraColOut outs[AURA_MAX_SLOTS] = {0};
    for (uint32_t i = 0; i < f->schema.num_slots; i++) {
        outs[i].data       = buf->cols[i];
        outs[i].nulls      = buf->nulls[i];
        outs[i].out_is_f64 = buf->col_is_f64[i];
        outs[i].hi         = buf->hi[i];
    }
    rc = decode_block(&f->schema, f->str_count, ws, bptr, (int64_t)bi->len,
                      bi->parent_rows, bi->child_rows, bi->child_row0, 0, 0,
                      &sc->exec_mask, &sc->want_mask, outs, buf->group_counts, NULL, 0);
    if (rc == AURA_OK) {
        buf->parent_rows = bi->parent_rows;
        buf->child_rows  = bi->child_rows;
    }
    return rc;
}

static void *scanner_worker_main(void *arg) {
    AuraScanner *sc = (AuraScanner *)arg;
    WorkerScratch *ws = tls_ws_take();
    for (;;) {
        pthread_mutex_lock(&sc->mu);
        while (!sc->stop && !(sc->next_submit < sc->b1 && sc->next_submit < sc->released_up_to))
            pthread_cond_wait(&sc->cv_work, &sc->mu);
        if (sc->stop || sc->next_submit >= sc->b1) {
            pthread_mutex_unlock(&sc->mu);
            break;
        }
        int64_t b = sc->next_submit++;
        int s = (int)((b - sc->b0) % sc->ring_cap);
        sc->state[s] = 1;
        pthread_mutex_unlock(&sc->mu);

        int rc = ws ? scanner_decode_into(sc, b, sc->ring[s], ws) : AURA_ERR_NOMEM;

        pthread_mutex_lock(&sc->mu);
        sc->slot_rc[s] = rc;
        sc->state[s]   = 2;
        if (b == sc->next_yield) pthread_cond_signal(&sc->cv_ready);
        pthread_mutex_unlock(&sc->mu);
    }
    if (ws) tls_ws_give(ws);
    return NULL;
}

int aura_scanner_open(AuraScanner **out, const AuraFile *f, int64_t b0, int64_t b1,
                      const AuraMask *want_mask, const AuraMask *float_mask,
                      int32_t nthreads, int verify_crc) {
    if (!out || !f || !want_mask || b0 < 0 || b1 < b0 || b1 > f->nblocks) return AURA_ERR_ARGS;
    *out = NULL;
    AuraScanner *sc = (AuraScanner *)calloc(1, sizeof(AuraScanner));
    if (!sc) return AURA_ERR_NOMEM;

    sc->file        = f;
    sc->b0          = b0;
    sc->b1          = b1;
    sc->next_submit = b0;
    sc->next_yield  = b0;
    sc->want_mask   = *want_mask;
    sc->verify_crc  = verify_crc;
    aura_file_deps_mask(f, want_mask, &sc->exec_mask);

    int64_t nblocks = b1 - b0;
    if (nthreads <= 0) { /* as the parallel reads choose: one per CPU */
        long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
        nthreads = ncpu > 0 ? (int32_t)ncpu : 4;
    }

    if (nblocks <= 1 || nthreads == 1) {
        sc->ring_cap = 1;
        sc->nworkers = 0;
        sc->ring[0] = aura_block_buf_create(&f->schema, float_mask);
        if (!sc->ring[0]) { free(sc); return AURA_ERR_NOMEM; }
        *out = sc;
        return AURA_OK;
    }

    int nw = nthreads < SCAN_MAX_WORKERS ? (int)nthreads : SCAN_MAX_WORKERS;
    if ((int64_t)nw > nblocks) nw = (int)nblocks;
    int rcap = nw + 2;
    if ((int64_t)rcap > nblocks) rcap = (int)nblocks;

    sc->ring_cap       = rcap;
    sc->released_up_to = b0 + rcap;
    pthread_mutex_init(&sc->mu, NULL);
    pthread_cond_init(&sc->cv_work, NULL);
    pthread_cond_init(&sc->cv_ready, NULL);

    for (int i = 0; i < rcap; i++) {
        sc->ring[i] = aura_block_buf_create(&f->schema, float_mask);
        if (!sc->ring[i]) {
            for (int j = 0; j < i; j++) aura_block_buf_destroy(sc->ring[j]);
            pthread_mutex_destroy(&sc->mu);
            pthread_cond_destroy(&sc->cv_work);
            pthread_cond_destroy(&sc->cv_ready);
            free(sc);
            return AURA_ERR_NOMEM;
        }
    }

    int started = 0;
    for (int i = 0; i < nw; i++) {
        if (pthread_create(&sc->workers[started], NULL, scanner_worker_main, sc) == 0)
            started++;
    }
    if (started == 0) {
        for (int j = 1; j < rcap; j++) { aura_block_buf_destroy(sc->ring[j]); sc->ring[j] = NULL; }
        sc->ring_cap = 1;
        pthread_mutex_destroy(&sc->mu);
        pthread_cond_destroy(&sc->cv_work);
        pthread_cond_destroy(&sc->cv_ready);
    } else {
        sc->nworkers = started;
    }
    *out = sc;
    return AURA_OK;
}

int aura_scanner_next(AuraScanner *sc, const AuraBlockBuf **out_buf, int64_t *out_block_idx) {
    if (!sc || !out_buf) return AURA_ERR_ARGS;
    *out_buf = NULL;
    if (sc->err) return sc->err;
    if (sc->nworkers == 0) {
        if (sc->next_yield >= sc->b1) { *out_buf = NULL; return 0; }
        int64_t b = sc->next_yield++;
        WorkerScratch *ws = tls_ws_take();
        if (!ws) return AURA_ERR_NOMEM;
        int rc = scanner_decode_into(sc, b, sc->ring[0], ws);
        tls_ws_give(ws);
        if (rc != AURA_OK) return sc->err = rc;
        *out_buf = sc->ring[0];
        if (out_block_idx) *out_block_idx = b;
        return 1;
    }

    pthread_mutex_lock(&sc->mu);
    if (sc->has_prev) {
        int prev_s = (int)((sc->next_yield - 1 - sc->b0) % sc->ring_cap);
        sc->state[prev_s] = 0;
        sc->released_up_to++;
        sc->has_prev = 0;
        pthread_cond_signal(&sc->cv_work);
    }
    if (sc->next_yield >= sc->b1) {
        pthread_mutex_unlock(&sc->mu);
        *out_buf = NULL;
        return 0;
    }
    int s = (int)((sc->next_yield - sc->b0) % sc->ring_cap);
    while (sc->state[s] != 2)
        pthread_cond_wait(&sc->cv_ready, &sc->mu);
    int rc = sc->slot_rc[s];
    int64_t b = sc->next_yield++;
    if (rc != AURA_OK) {
        sc->stop = 1;
        sc->err = rc;
        pthread_cond_broadcast(&sc->cv_work);
        pthread_mutex_unlock(&sc->mu);
        return rc;
    }
    sc->has_prev = 1;
    pthread_mutex_unlock(&sc->mu);

    *out_buf = sc->ring[s];
    if (out_block_idx) *out_block_idx = b;
    return 1;
}

void aura_scanner_close(AuraScanner *sc) {
    if (!sc) return;
    if (sc->nworkers > 0) {
        pthread_mutex_lock(&sc->mu);
        sc->stop = 1;
        pthread_cond_broadcast(&sc->cv_work);
        pthread_mutex_unlock(&sc->mu);
        for (int i = 0; i < sc->nworkers; i++)
            pthread_join(sc->workers[i], NULL);
        pthread_mutex_destroy(&sc->mu);
        pthread_cond_destroy(&sc->cv_work);
        pthread_cond_destroy(&sc->cv_ready);
    }
    for (int i = 0; i < sc->ring_cap; i++)
        aura_block_buf_destroy(sc->ring[i]);
    free(sc);
}
