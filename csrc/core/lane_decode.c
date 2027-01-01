/* lane_decode.c: lane decoder: reads every lane mode back into int64 values, including the L_CDE resolve
   kernels, and skips lanes.
   May call: util, isa, rans.
   docs/SPEC.md: 6.1-6.3, 6.5, 6.8-6.10.
   Included by the unity file csrc/aura.c twice on x86-64: the baseline pass and the AVX2 pass. */

#ifndef AURA_VARIANT
#define DEC_F_SUB           1 /* internal nested lane (disallows nested L_RLE / L_SPLIT) */
#define DEC_F_NO_CONST_FILL 2 /* L_CONST (!sp0): write only vals[0] = v0, skip filling vals[1..n) */
#endif

static int dec_lane_base(BufR *outer_r, int64_t *restrict vals, uint8_t *restrict spec, int n_spec,
                         const uint8_t *ext, int nctx, int64_t n, int *out_is_const, int *out_has_spec,
                         uint16_t *sym_scratch, int64_t sym_cap,
                         uint16_t *csym_scratch, int64_t csym_cap,
                         int64_t **rle_scratch, int64_t *rle_cap, int flags);

static int dec_lane_bytes16(BufR *r, uint8_t *out16, int64_t n) {
    uint8_t ltag = br_u8(r);
    if (r->err) return -1;
    if (ltag == L_EMPTY) return n == 0 ? 0 : -1; /* the caller checks what follows (an exception section) */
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

    const uint8_t *rb = r->p;
    r->p += need_bytes;

    int bmi2 = have_bmi2();
    int64_t bpos = 0, i = 0;
    /* Main loop: read directly from stream while 24 bytes remain (rb_bits reads at most +12 bytes per half) */
    for (; i < n && (bpos >> 3) + 24 <= need_bytes; i++) {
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
    if (i < n) {
        uint8_t tail[64] = {0};
        int64_t tail_off = need_bytes > 40 ? need_bytes - 40 : 0;
        memcpy(tail, rb + tail_off, (size_t)(need_bytes - tail_off));
        int64_t tbpos = bpos - (tail_off << 3);
        for (; i < n; i++) {
            uint64_t vlo = tmpl_lo, vhi = tmpl_hi;
            if (nb_lo) {
                uint64_t bits = rb_bits(tail, tbpos, nb_lo);
                tbpos += nb_lo;
                vlo |= pdep64(bits, diff_lo, bmi2);
            }
            if (nb_hi) {
                uint64_t bits = rb_bits(tail, tbpos, nb_hi);
                tbpos += nb_hi;
                vhi |= pdep64(bits, diff_hi, bmi2);
            }
            memcpy(out16 + 16 * i, &vlo, 8);
            memcpy(out16 + 16 * i + 8, &vhi, 8);
        }
    }
    return 0;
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
#ifndef AURA_VARIANT /* types and data: once, in the baseline pass (see csrc/aura.c) */
typedef struct {
    uint64_t base, mul, mask; /* mask = 2^nb - 1 */
    uint8_t  nb, spc;
} CdeSym;

typedef struct {
    const CdeSym   *t;
    const uint8_t  *rb;        /* escape bit stream, raw_len bytes */
    uint64_t        raw_len;
    int64_t         grp_lim;   /* a group of 16 starting at bit grp_lim or before reads only inside the stream with
                                  8-byte loads: (raw_len - 8) * 8 - 15 * (widest class); -1 if a class is wider than
                                  56 bits or the stream is too short */
    const uint8_t  *tail_rb;
    const uint16_t *csym;      /* cold symbols, readable (zero) up to IL_W entries past ncold */
    int64_t         ncold;
    int             hot;       /* H, or -1 */
    int             nsp, ncopy, K;
    int             nsym;      /* S_tot: entries of t */
} CdeRun;

static const uint16_t g_zero_csym[IL_W] = {0};

enum { CG_HOT = 1, CG_COPY = 2, CG_SPEC = 4 };

/* Position in a lane: escape bits and cold symbols read so far. Loops keep it in a local variable. */
typedef struct {
    int64_t bpos, ci;
    int     err;
} CdeCur;
#endif

/* Items [i, i + cnt) (cnt <= 16) as one batch, the same result as resolving them one at a time. One check for
   the whole group: a group that starts at bit grp_lim or before ends its last item's 8-byte load inside the
   escape stream (grp_lim leaves room for 15 items of the lane's widest class, at most 56 bits), so each item is
   one unaligned 64-bit load at its bit position, a shift and a mask, with no branch and no test per item; the
   positions are a running sum of the bit lengths, one add per item, and no load waits on the item before.
   Other groups (the last bytes of a stream, a lane with a class wider than 56 bits, or bit lengths that run past
   the end of a hostile lane) use the bounded reader rb_bits_safe, which reads zeros past the end; the length
   check after the lane rejects such a lane. The hot symbol H takes the next cold symbol (ci counts them,
   branch-free). Copies (rare) come last, in item order, so a copy of an item earlier in the group sees its final
   value; a copy symbol's table entry is (0, 0 bits, 0), so it takes no escape bits. fl: which of a hot symbol
   (CG_HOT), copies (CG_COPY) and special codes (CG_SPEC: spec is written) the lane has, a constant at every
   call, so the code for the others compiles away; without CG_SPEC the caller writes any special codes (a
   special code's value is 0 from its table entry). The caller
   checks c->ci <= R->ncold before the group, which keeps the unconditional csym[ci] reads inside the cold
   buffer (readable, zero, up to IL_W entries past ncold). */
/* One item of cde_group's fast path: symbol, hot merge, value from one 64-bit load at bit *bp */
static inline __attribute__((always_inline)) void cde_one(const CdeRun *R, const uint16_t *restrict sym,
                                                         int64_t *restrict vals, uint8_t *restrict spec, int64_t i,
                                                         int j, int64_t *bp, int64_t *ci, uint32_t *cpm,
                                                         uint16_t *se, const int fl) {
    int s = sym[i + j];
    if (fl & CG_HOT) {
        int h = (s == R->hot);
        int cold = (int)R->csym[*ci];
        s += (-h) & cold;
        *ci += h;
    }
    if (fl & CG_COPY) {
        *cpm |= (uint32_t)((unsigned)(s - R->nsp) < (unsigned)R->ncopy) << j;
        se[j] = (uint16_t)s;
    }
    const CdeSym *e = &R->t[s];
    uint64_t w;
    memcpy(&w, R->rb + (*bp >> 3), 8);
    vals[i + j] = (int64_t)((e->base | ((w >> (*bp & 7)) & e->mask)) * e->mul);
    if (fl & CG_SPEC) spec[i + j] = e->spc;
    *bp += e->nb;
}

static inline __attribute__((always_inline)) void cde_group(const CdeRun *R, CdeCur *c,
                                                           const uint16_t *restrict sym, int64_t *restrict vals,
                                                           uint8_t *restrict spec, int64_t i, int cnt,
                                                           const int fl) {
    uint16_t se[16];
    int64_t ci = c->ci, bp = c->bpos;
    uint32_t cpm = 0;
    if (bp <= R->grp_lim) {
        /* a whole group written out (cnt is a constant at the kernels' calls): no loop counter, constant offsets */
#define CDE_ONE(j) cde_one(R, sym, vals, spec, i, (j), &bp, &ci, &cpm, se, fl)
        if (cnt == 16) {
            CDE_ONE(0); CDE_ONE(1); CDE_ONE(2); CDE_ONE(3); CDE_ONE(4); CDE_ONE(5); CDE_ONE(6); CDE_ONE(7);
            CDE_ONE(8); CDE_ONE(9); CDE_ONE(10); CDE_ONE(11); CDE_ONE(12); CDE_ONE(13); CDE_ONE(14); CDE_ONE(15);
        } else if (cnt == 8) {
            CDE_ONE(0); CDE_ONE(1); CDE_ONE(2); CDE_ONE(3); CDE_ONE(4); CDE_ONE(5); CDE_ONE(6); CDE_ONE(7);
        } else {
            for (int j = 0; j < cnt; j++) CDE_ONE(j);
        }
#undef CDE_ONE
    } else {
        for (int j = 0; j < cnt; j++) {
            int s = sym[i + j];
            if (fl & CG_HOT) {
                int h = (s == R->hot);
                int cold = (int)R->csym[ci];
                s += (-h) & cold;
                ci += h;
            }
            if (fl & CG_COPY) {
                cpm |= (uint32_t)((unsigned)(s - R->nsp) < (unsigned)R->ncopy) << j;
                se[j] = (uint16_t)s;
            }
            const CdeSym *e = &R->t[s];
            uint64_t bits = e->nb ? rb_bits_safe(R->rb, R->raw_len, R->tail_rb, bp, e->nb) : 0;
            vals[i + j] = (int64_t)((e->base | bits) * e->mul);
            if (fl & CG_SPEC) spec[i + j] = e->spc;
            bp += e->nb;
        }
    }
    while ((fl & CG_COPY) && cpm) {
        int j = __builtin_ctz(cpm);
        int64_t k = i + j, d = (int64_t)(se[j] - R->nsp) + 1;
        if (d > k) { c->err = 1; vals[k] = 0; }
        else vals[k] = vals[k - d];
        if (fl & CG_SPEC) spec[k] = 0;
        cpm &= cpm - 1;
    }
    c->ci = ci;
    c->bpos = bp;
}

/* The CG_* flags of a lane: what cde_group has to handle */
static inline int cde_flags(const CdeRun *R, const uint8_t *spec) {
    return (R->hot >= 0 ? CG_HOT : 0) | (R->ncopy ? CG_COPY : 0) | (spec ? CG_SPEC : 0);
}

/* cde_group with the flags known at run time: the common combinations get their own copy */
static inline void cde_group_rt(const CdeRun *R, CdeCur *c, const uint16_t *restrict sym, int64_t *restrict vals,
                                uint8_t *restrict spec, int64_t i, int cnt, int fl) {
    if (fl == 0) cde_group(R, c, sym, vals, spec, i, cnt, 0);
    else if (fl == CG_SPEC) cde_group(R, c, sym, vals, spec, i, cnt, CG_SPEC);
    else if (fl == CG_HOT) cde_group(R, c, sym, vals, spec, i, cnt, CG_HOT);
    else if (fl == (CG_HOT | CG_SPEC)) cde_group(R, c, sym, vals, spec, i, cnt, CG_HOT | CG_SPEC);
    else if (fl & CG_SPEC) cde_group(R, c, sym, vals, spec, i, cnt, CG_HOT | CG_COPY | CG_SPEC);
    else cde_group(R, c, sym, vals, spec, i, cnt, CG_HOT | CG_COPY);
}

#if !defined(AURA_VARIANT) && (defined(AURA_X86) || defined(AURA_ARM64)) /* for the kernels, baseline pass */
/* A group with at most this many items that are neither register hits nor copies takes the register lookups and
   then those items one by one (cde_patch); with more, the whole group is a batch (cde_group). Not a property of
   any data: the crossover of the two costs on this reader, measured on synthetic one-column lanes with 1/16 to
   16/16 escapes, with special codes or with copies (whole reads, instructions per item, Ryzen 5800X, gcc -O3):
   0 and 2 lose up to 50% on lanes with few escapes, 12 and 16 lose up to 30% on lanes with many, 6 to 8 are
   within 1% of the best on every lane. */
#define CDE_PATCH_MAX 4
/* cde_group in a lane without copies or special codes (the plain SIMD kernels): two copies, not the four of
   cde_group_rt, so the compiler keeps every copy unrolled inside the kernel */
static inline __attribute__((always_inline)) void cde_group_plain(const CdeRun *R, CdeCur *c,
                                                                 const uint16_t *restrict sym,
                                                                 int64_t *restrict vals, int64_t i, int cnt) {
    if (R->hot >= 0) cde_group(R, c, sym, vals, NULL, i, cnt, CG_HOT);
    else cde_group(R, c, sym, vals, NULL, i, cnt, 0);
}

/* cde_group in a lane with a hot symbol or copies next to special codes (the prefix SIMD kernels) */
static inline __attribute__((always_inline)) void cde_group_full(const CdeRun *R, CdeCur *c,
                                                                const uint16_t *restrict sym, int64_t *restrict vals,
                                                                uint8_t *restrict spec, int64_t i, int cnt) {
    if (!R->ncopy) cde_group(R, c, sym, vals, spec, i, cnt, spec ? CG_HOT | CG_SPEC : CG_HOT);
    else if (spec) cde_group(R, c, sym, vals, spec, i, cnt, CG_HOT | CG_COPY | CG_SPEC);
    else cde_group(R, c, sym, vals, NULL, i, cnt, CG_HOT | CG_COPY);
}

#if defined(AURA_X86)
/* The items of the group at i listed in m (two bits per item, as VPMOVMSKB of 16-bit lanes gives them), in item
   order, the other items of the group being register hits or copies, which take no escape bits: the running bit
   position and the cold-symbol count advance only here. When the group starts at grp_lim or before, every load
   lies inside the escape stream (as in cde_group); else the bounded reader. One item per set pair of m. */
static inline __attribute__((always_inline)) void cde_patch(const CdeRun *R, CdeCur *c, const uint16_t *restrict sym,
                                                           int64_t *restrict vals, int64_t i, uint32_t m,
                                                           const int fl) {
    int64_t ci = c->ci, bp = c->bpos;
    const int fast = bp <= R->grp_lim;
    while (m) {
        int j = __builtin_ctz(m) >> 1;
        m &= m - 1;
        int s = sym[i + j];
        if (fl & CG_HOT) {
            int h = (s == R->hot);
            int cold = (int)R->csym[ci];
            s += (-h) & cold;
            ci += h;
        }
        const CdeSym *e = &R->t[s];
        uint64_t bits;
        if (fast) {
            uint64_t w;
            memcpy(&w, R->rb + (bp >> 3), 8);
            bits = (w >> (bp & 7)) & e->mask;
        } else {
            bits = e->nb ? rb_bits_safe(R->rb, R->raw_len, R->tail_rb, bp, e->nb) : 0;
        }
        vals[i + j] = (int64_t)((e->base | bits) * e->mul);
        bp += e->nb;
    }
    c->ci = ci;
    c->bpos = bp;
}

/* Same as cde_patch, with 1 bit per item in m (as AVX-512 compare masks give them). */
static inline __attribute__((always_inline)) void cde_patch1(const CdeRun *R, CdeCur *c, const uint16_t *restrict sym,
                                                             int64_t *restrict vals, int64_t i, uint32_t m,
                                                             const int fl) {
    int64_t ci = c->ci, bp = c->bpos;
    const int fast = bp <= R->grp_lim;
    while (m) {
        int j = __builtin_ctz(m);
        m &= m - 1;
        int s = sym[i + j];
        if (fl & CG_HOT) {
            int h = (s == R->hot);
            int cold = (int)R->csym[ci];
            s += (-h) & cold;
            ci += h;
        }
        const CdeSym *e = &R->t[s];
        uint64_t bits;
        if (fast) {
            uint64_t w;
            memcpy(&w, R->rb + (bp >> 3), 8);
            bits = (w >> (bp & 7)) & e->mask;
        } else {
            bits = e->nb ? rb_bits_safe(R->rb, R->raw_len, R->tail_rb, bp, e->nb) : 0;
        }
        vals[i + j] = (int64_t)((e->base | bits) * e->mul);
        bp += e->nb;
    }
    c->ci = ci;
    c->bpos = bp;
}
#endif
#endif

/* Portable reconstruction of items [i, n), a group of 16 at a time */
static void cde_resolve_scalar(const CdeRun *R, CdeCur *cur, const uint16_t *restrict sym, int64_t *restrict vals,
                               uint8_t *restrict spec, int64_t i, int64_t n) {
    CdeCur c = *cur;
    const int fl = cde_flags(R, spec);
    while (i < n && !c.err) {
        if (c.ci > R->ncold) { c.err = 1; break; }
        int cnt = (n - i > 16) ? 16 : (int)(n - i);
        cde_group_rt(R, &c, sym, vals, spec, i, cnt, fl);
        i += cnt;
    }
    *cur = c;
}

#if defined(AURA_X86) && !defined(AURA_VARIANT) /* hand-written kernels: once, in the baseline pass */
/* AVX-512BW/F 32-wide int16 & 16-wide int32 constant-symbol reconstruction for lanes without special/copy symbols:
   covers both dictionary entries and nb==0 constant escape classes, patches groups with few escapes via cde_patch1,
   and returns 0 to let cde_resolve_vec fall back to cde_resolve_avx2 when no contiguous prefix qualifies. */
static AURA_TGT_AVX512 int64_t cde_resolve_avx512(const CdeRun *R, CdeCur *cur, const uint16_t *restrict sym,
                                                     int64_t *restrict vals, uint8_t *restrict spec, int64_t n,
                                                     const int64_t *dict) {
    (void)spec; (void)dict;
    int64_t v[32] = {0};
    int npre16 = 0, npre32 = 0, ok16 = 1, ok32 = 1;
    int lim = R->nsym < 32 ? R->nsym : 32;
    for (int s = 0; s < lim && (ok16 || ok32); s++) {
        const CdeSym *e = &R->t[s];
        if (s == R->hot || e->nb) { ok16 = ok32 = 0; break; }
        int64_t val = (int64_t)(e->base * e->mul);
        v[s] = val;
        if (ok16 && val >= -32768 && val <= 32767) npre16 = s + 1;
        else ok16 = 0;
        if (ok32 && s < 16 && val >= INT32_MIN && val <= INT32_MAX) npre32 = s + 1;
        else ok32 = 0;
    }
    if (npre16 <= 0 && npre32 <= 0) return 0;
    /* Prefer 32-wide int16 unless a wider int32 prefix among 0..15 covers strictly more symbols */
    int use16 = npre16 > 0 && !(npre16 < 16 && npre32 > npre16);
    int64_t i = 0;
    CdeCur c = *cur;
    if (use16) {
        int16_t d16_arr[32] = {0};
        for (int j = 0; j < npre16; j++) d16_arr[j] = (int16_t)v[j];
        const __m512i lut16 = _mm512_loadu_si512((const void *)d16_arr);
        const __m512i max_d = _mm512_set1_epi16((short)(npre16 - 1));
        for (; i + 32 <= n; i += 32) {
            if (c.ci > R->ncold) { *cur = c; return -1; }
            __m512i sv = _mm512_loadu_si512((const void *)(sym + i));
            uint32_t miss = (uint32_t)_mm512_cmpgt_epi16_mask(sv, max_d);
            if (__builtin_expect(miss == 0 || __builtin_popcount(miss) <= 2 * CDE_PATCH_MAX, 1)) {
                __m512i d16  = _mm512_permutexvar_epi16(sv, lut16);
                __m256i lo16 = _mm512_castsi512_si256(d16);
                __m256i hi16 = _mm512_extracti64x4_epi64(d16, 1);
                _mm512_storeu_si512((void *)(vals + i + 0),  _mm512_cvtepi16_epi64(_mm256_castsi256_si128(lo16)));
                _mm512_storeu_si512((void *)(vals + i + 8),  _mm512_cvtepi16_epi64(_mm256_extracti128_si256(lo16, 1)));
                _mm512_storeu_si512((void *)(vals + i + 16), _mm512_cvtepi16_epi64(_mm256_castsi256_si128(hi16)));
                _mm512_storeu_si512((void *)(vals + i + 24), _mm512_cvtepi16_epi64(_mm256_extracti128_si256(hi16, 1)));
                if (miss) {
                    uint32_t mlo = miss & 0xFFFFu, mhi = miss >> 16;
                    if (mlo) {
                        if (R->hot >= 0) cde_patch1(R, &c, sym, vals, i, mlo, CG_HOT);
                        else cde_patch1(R, &c, sym, vals, i, mlo, 0);
                    }
                    if (mhi) {
                        if (c.ci > R->ncold) { *cur = c; return -1; }
                        if (R->hot >= 0) cde_patch1(R, &c, sym, vals, i + 16, mhi, CG_HOT);
                        else cde_patch1(R, &c, sym, vals, i + 16, mhi, 0);
                    }
                }
            } else {
                cde_group_plain(R, &c, sym, vals, i, 16);
                if (c.ci > R->ncold) { *cur = c; return -1; }
                cde_group_plain(R, &c, sym, vals, i + 16, 16);
            }
        }
    } else {
        int32_t d32_arr[16] = {0};
        for (int j = 0; j < npre32; j++) d32_arr[j] = (int32_t)v[j];
        const __m512i lut32 = _mm512_loadu_si512((const void *)d32_arr);
        const __m256i max_d = _mm256_set1_epi16((short)(npre32 - 1));
        for (; i + 16 <= n; i += 16) {
            if (c.ci > R->ncold) { *cur = c; return -1; }
            __m256i sv = _mm256_loadu_si256((const __m256i *)(sym + i));
            uint32_t miss = (uint32_t)_mm256_cmpgt_epi16_mask(sv, max_d);
            if (__builtin_expect(miss == 0 || __builtin_popcount(miss) <= CDE_PATCH_MAX, 1)) {
                __m512i d32 = _mm512_permutexvar_epi32(_mm512_cvtepu16_epi32(sv), lut32);
                _mm512_storeu_si512((void *)(vals + i + 0), _mm512_cvtepi32_epi64(_mm512_castsi512_si256(d32)));
                _mm512_storeu_si512((void *)(vals + i + 8), _mm512_cvtepi32_epi64(_mm512_extracti64x4_epi64(d32, 1)));
                if (miss) {
                    if (R->hot >= 0) cde_patch1(R, &c, sym, vals, i, miss, CG_HOT);
                    else cde_patch1(R, &c, sym, vals, i, miss, 0);
                }
            } else {
                cde_group_plain(R, &c, sym, vals, i, 16);
            }
        }
    }
    *cur = c;
    return i;
}
#endif

#if defined(AURA_X86) && !defined(AURA_VARIANT) /* hand-written kernels: once, in the baseline pass */
/* The constant symbols among 0..15 of a lane, for the register lookups of the AVX2 kernels: table entries with
   no escape bits (dictionary entries, special codes, escape classes of bit length 0 to 2), other than the hot
   symbol and the copies. v: their values, sp: their special codes, ok: 0xFF where the kernel looks a symbol up.
   Width 16 (VPSHUFB over int16 values) takes every constant that fits int16; width 8 (VPERMD over int32 values,
   symbols 0..7) is used instead when one of the symbols 0..7 fits int32 and not int16. Returns the width, or 0
   when no symbol qualifies. */
static int cde_consts(const CdeRun *R, int64_t v[16], uint8_t sp[16], uint8_t ok[16]) {
    uint8_t is_c[16] = {0};
    int wide8 = 0, any = 0;
    for (int s = 0; s < 16 && s < R->nsym; s++) {
        const CdeSym *e = &R->t[s];
        if (s == R->hot || e->nb || (s >= R->nsp && s < R->nsp + R->ncopy)) continue;
        v[s] = (int64_t)(e->base * e->mul);
        sp[s] = e->spc;
        is_c[s] = 1;
        if ((v[s] < -32768 || v[s] > 32767) && s < 8 && v[s] >= INT32_MIN && v[s] <= INT32_MAX) wide8 = 1;
    }
    for (int s = 0; s < 16; s++) {
        int fits = wide8 ? (s < 8 && v[s] >= INT32_MIN && v[s] <= INT32_MAX) : (v[s] >= -32768 && v[s] <= 32767);
        ok[s] = (is_c[s] && fits) ? 0xFF : 0;
        any |= ok[s];
    }
    return any ? (wide8 ? 8 : 16) : 0;
}

/* The 16-wide loop of cde_resolve_avx2; pre: the constant symbols are exactly 0 .. npre - 1 (a constant at both
   calls, so each copy of the loop has one group test) */
static AURA_TGT_AVX2 inline __attribute__((always_inline)) int64_t cde_avx2_loop16(
    const CdeRun *R, CdeCur *cc, const uint16_t *restrict sym, int64_t *restrict vals, int64_t n, __m256i okv,
    __m256i lut_lo, __m256i lut_hi, __m256i vlast, const int pre) {
    const __m256i m_odd  = _mm256_set1_epi16((short)0x8000);
    const __m256i m_even = _mm256_set1_epi16(0x0080);
    const __m256i v15    = _mm256_set1_epi16(15);
    int64_t i = 0;
    CdeCur c = *cc;
        for (; i + 16 <= n; i += 16) {
            if (c.ci > R->ncold) { *cc = c; return -1; }
            __m256i sv  = _mm256_loadu_si256((const __m256i *)(sym + i));
            __m256i ilo = _mm256_or_si256(sv, m_odd);         /* low byte: symbol, high byte: zero result */
            uint32_t out;
            if (pre) {
                out = (uint32_t)_mm256_movemask_epi8(_mm256_cmpgt_epi16(sv, vlast));
            } else {
                __m256i inw = _mm256_cmpeq_epi16(_mm256_min_epu16(sv, v15), sv);
                __m256i okb = _mm256_shuffle_epi8(okv, ilo);
                __m256i ok  = _mm256_and_si256(inw, _mm256_or_si256(okb, _mm256_slli_epi16(okb, 8)));
                out = ~(uint32_t)_mm256_movemask_epi8(ok);
            }
            uint32_t out1 = out & 0x55555555u;
            if (__builtin_expect(out1 == 0 || __builtin_popcount(out1) <= CDE_PATCH_MAX, 1)) {
                __m256i ihi = _mm256_or_si256(_mm256_slli_epi16(sv, 8), m_even);
                __m256i d16 = _mm256_or_si256(_mm256_shuffle_epi8(lut_lo, ilo), _mm256_shuffle_epi8(lut_hi, ihi));
                __m128i lo8 = _mm256_castsi256_si128(d16);
                __m128i hi8 = _mm256_extracti128_si256(d16, 1);
                _mm256_storeu_si256((__m256i *)(vals + i + 0),  _mm256_cvtepi16_epi64(lo8));
                _mm256_storeu_si256((__m256i *)(vals + i + 4),  _mm256_cvtepi16_epi64(_mm_srli_si128(lo8, 8)));
                _mm256_storeu_si256((__m256i *)(vals + i + 8),  _mm256_cvtepi16_epi64(hi8));
                _mm256_storeu_si256((__m256i *)(vals + i + 12), _mm256_cvtepi16_epi64(_mm_srli_si128(hi8, 8)));
                if (out1) {
                    if (R->hot >= 0) cde_patch(R, &c, sym, vals, i, out1, CG_HOT);
                    else cde_patch(R, &c, sym, vals, i, out1, 0);
                }
            } else {
                cde_group_plain(R, &c, sym, vals, i, 16);
            }
        }
    *cc = c;
    return i;
}

/* AVX2 reconstruction of a prefix of the items of a lane without special or copy symbols: a group of 16
   (or 8) items whose symbols are all constant symbols of cde_consts is looked up in registers (VPSHUFB over
   16 int16 values, else VPERMD over 8 int32 values); any other group is resolved as a batch by cde_group.
   Returns the items done (the rest is left to the portable loop), or -1 for a corrupt item. */
static AURA_TGT_AVX2 int64_t cde_resolve_avx2(const CdeRun *R, CdeCur *cur, const uint16_t *restrict sym,
                                             int64_t *restrict vals, int64_t n) {
    int64_t v[16] = {0};
    uint8_t sp16[16] = {0}, ok16[16] = {0};
    const int width = cde_consts(R, v, sp16, ok16);
    if (!width) return 0;
    int64_t i = 0;
    CdeCur c = *cur;
    const __m128i okv8 = _mm_loadu_si128((const __m128i *)ok16);
    const __m256i okv  = _mm256_broadcastsi128_si256(okv8);
    if (width == 16) {
        uint8_t dlo[16] = {0}, dhi[16] = {0};
        for (int j = 0; j < 16; j++) {
            uint16_t dv = (uint16_t)(int16_t)v[j];
            dlo[j] = (uint8_t)dv;
            dhi[j] = (uint8_t)(dv >> 8);
        }
        const __m256i lut_lo = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)dlo));
        const __m256i lut_hi = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)dhi));
        /* when the constant symbols are exactly 0 .. npre - 1 (a dictionary and nothing else, the common
           case), one compare tests a group; else a VPSHUFB of the ok table */
        int npre = 0, nok = 0;
        while (npre < 16 && ok16[npre]) npre++;
        for (int s = 0; s < 16; s++) nok += ok16[s] != 0;
        const int pre = npre == nok;
        const __m256i vlast = _mm256_set1_epi16((short)(npre - 1));
        i = pre ? cde_avx2_loop16(R, &c, sym, vals, n, okv, lut_lo, lut_hi, vlast, 1)
                : cde_avx2_loop16(R, &c, sym, vals, n, okv, lut_lo, lut_hi, vlast, 0);
        if (i < 0) { *cur = c; return -1; }
    } else {
        int32_t d32[8] = {0};
        for (int j = 0; j < 8; j++) d32[j] = (int32_t)v[j];
        const __m256i lut32  = _mm256_loadu_si256((const __m256i *)d32);
        const __m128i v7     = _mm_set1_epi16(7);
        const __m128i m_odd8 = _mm_set1_epi16((short)0x8000);
        for (; i + 8 <= n; i += 8) {
            if (c.ci > R->ncold) { *cur = c; return -1; }
            __m128i sv8 = _mm_loadu_si128((const __m128i *)(sym + i));
            __m128i inw = _mm_cmpeq_epi16(_mm_min_epu16(sv8, v7), sv8);
            __m128i okb = _mm_shuffle_epi8(okv8, _mm_or_si128(sv8, m_odd8));
            __m128i ok  = _mm_and_si128(inw, _mm_or_si128(okb, _mm_slli_epi16(okb, 8)));
            uint32_t out1 = (~(uint32_t)_mm_movemask_epi8(ok)) & 0x5555u;
            if (__builtin_expect(out1 == 0 || __builtin_popcount(out1) <= 2, 1)) {
                __m256i d32v = _mm256_permutevar8x32_epi32(lut32, _mm256_cvtepu16_epi32(sv8));
                _mm256_storeu_si256((__m256i *)(vals + i + 0), _mm256_cvtepi32_epi64(_mm256_castsi256_si128(d32v)));
                _mm256_storeu_si256((__m256i *)(vals + i + 4), _mm256_cvtepi32_epi64(_mm256_extracti128_si256(d32v, 1)));
                if (out1) {
                    if (R->hot >= 0) cde_patch(R, &c, sym, vals, i, out1, CG_HOT);
                    else cde_patch(R, &c, sym, vals, i, out1, 0);
                }
            } else {
                cde_group_plain(R, &c, sym, vals, i, 8);
            }
        }
    }
    *cur = c;
    return i;
}
#endif

#if defined(AURA_X86) && !defined(AURA_VARIANT) /* hand-written kernels: once, in the baseline pass */
/* AVX2 reconstruction of a prefix of the items of a lane with special or copy symbols, 16 at a time.
   A group whose symbols are all constant symbols of cde_consts is looked up in registers: values with VPSHUFB
   (int16) or VPERMD (int32, symbols 0..7), spec codes with VPSHUFB. A group with any other item (an escape, a rarer entry, a cold symbol, a copy) is resolved as a
   batch by cde_group (without the copies: they are rewritten after the group from a vector compare of its
   symbols, so a group without copies runs no copy code, and a group of register hits and copies stays on the
   register path); its special codes still come from the register lookup (a special code is a symbol below
   nsp <= 3) and cde_group computes only the values. Returns the items done (the rest is left to the portable
   loop), or -1 for a corrupt item. */
static AURA_TGT_AVX2 int64_t cde_resolve_avx2_prefix(const CdeRun *R, CdeCur *cur, const uint16_t *restrict sym,
                                       int64_t *restrict vals, uint8_t *restrict spec, int64_t n) {
    int64_t v[16] = {0};
    int16_t v16[16] = {0};
    int32_t v32[8] = {0};
    uint8_t sp16[16] = {0}, ok16[16] = {0};
    int width = cde_consts(R, v, sp16, ok16);
    if (!width) width = 16; /* no register hits: every group is a batch, the copies still from the vector mask */
    for (int s = 0; s < 16; s++) {
        v16[s] = (int16_t)v[s];
        if (s < 8) v32[s] = (int32_t)v[s];
    }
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
    const __m256i m_odd  = _mm256_set1_epi16((short)0x8000), m_even = _mm256_set1_epi16(0x0080);
    /* Copies are known from the hot-stream symbols when no cold symbol can be one (no hot symbol, or one above
       the copy range): then the copy mask of a group is one vector compare, a group without copies runs no copy
       code, and the copies of a group are done after its other items, in item order, from the items before
       them. The special codes come from the register lookup unless a cold symbol can be one (hot < nsp). */
    const int nsp = R->nsp, hot = R->hot;
    const int split = hot < 0 || hot >= nsp + R->ncopy;
    const int vspec = spec != NULL; /* with split, no cold symbol is a special code either (hot >= nsp) */
    const __m256i vnsp   = _mm256_set1_epi16((short)nsp);
    const __m256i vcpmax = _mm256_set1_epi16((short)(R->ncopy ? R->ncopy - 1 : 0));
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
        if (out && !split) {
            cde_group_full(R, &c, sym, vals, spec, i, 16);
            continue;
        }
        if (out && R->ncopy) {
            __m256i cp = _mm256_sub_epi16(sv, vnsp);
            cpm = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi16(_mm256_min_epu16(cp, vcpmax), cp)) & out;
            out &= ~cpm;
        }
        uint32_t out1 = out & 0x55555555u;
        int nout = out1 ? __builtin_popcount(out1) : 0;
        if (nout > CDE_PATCH_MAX) {
            /* many other items than register hits and copies: the whole group as a batch, copies below */
            if (hot >= 0) cde_group(R, &c, sym, vals, NULL, i, 16, CG_HOT);
            else cde_group(R, &c, sym, vals, NULL, i, 16, 0);
        } else {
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
            if (out1) {
                /* a few other items: register lookups for the group, then those items one by one */
                if (hot >= 0) cde_patch(R, &c, sym, vals, i, out1, CG_HOT);
                else cde_patch(R, &c, sym, vals, i, out1, 0);
            }
        }
        if (vspec) {
            __m256i sp = _mm256_and_si256(_mm256_shuffle_epi8(spv, b16), inw);  /* spec code in the low byte */
            sp = _mm256_and_si256(sp, _mm256_set1_epi16(0xFF));
            _mm_storeu_si128((__m128i *)(spec + i),
                             _mm_packus_epi16(_mm256_castsi256_si128(sp), _mm256_extracti128_si256(sp, 1)));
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
   is resolved as a batch by cde_group. Returns the items done (the rest is left to the portable loop), or -1 for a corrupt item. */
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
    (void)spec; /* no special codes in a plain lane */
    int64_t i = 0;
    CdeCur c = *cur;
    for (; i + 16 <= n; i += 16) {
        if (c.ci > R->ncold) { *cur = c; return -1; }
        uint16x8_t s0 = vld1q_u16(sym + i), s1 = vld1q_u16(sym + i + 8);
        if (__builtin_expect(vmaxvq_u16(vmaxq_u16(s0, s1)) < (unsigned)lim, 1)) {
            neon_dict16_store(vals + i, s0, s1, fits16, t16, tlo, thi);
        } else {
            cde_group_plain(R, &c, sym, vals, i, 16);
        }
    }
    *cur = c;
    return i;
}

/* NEON counterpart of cde_resolve_avx2_prefix (same contract and results), 16 items at a time: symbols 0..15
   that are special codes or dictionary entries are looked up with TBL (values from int16 entries when those
   fit, else from the int64 entries' 32-bit halves; spec codes from a byte table). A group with any other item
   is resolved as a batch by cde_group. Returns the items done (the rest is left to the portable loop), or -1 for
   a corrupt item. */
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
    int64_t i = 0;
    CdeCur c = *cur;
    for (; i + 16 <= n; i += 16) {
        if (c.ci > R->ncold) { *cur = c; return -1; }
        uint16x8_t s0 = vld1q_u16(sym + i), s1 = vld1q_u16(sym + i + 8);
        uint8x16_t sb = vqmovn_high_u16(vqmovn_u16(s0), s1); /* symbols >= 255 saturate: TBL gives 0 for them */
        uint8x16_t ok = vqtbl1q_u8(okv, sb);
        if (neon_nibble_mask(vmvnq_u8(ok))) {
            cde_group_full(R, &c, sym, vals, spec, i, 16);
            continue;
        }
        neon_dict16_store(vals + i, s0, s1, fits16, t16, tlo, thi);
        if (spec) vst1q_u8(spec + i, vandq_u8(vqtbl1q_u8(spv, sb), ok));
    }
    *cur = c;
    return i;
}
#endif

/* The items at the start of a lane that the SIMD variant in use resolves (the rest go through
   cde_resolve_scalar), or -1 for a corrupt item. prefix: the lane has special or copy symbols. */
static int64_t cde_resolve_vec(const CdeRun *R, CdeCur *cur, const uint16_t *restrict sym, int64_t *restrict vals,
                               uint8_t *restrict spec, int64_t n, const int64_t *dict, int prefix) {
    int v = isa();
    (void)v;
#if defined(AURA_X86)
    if (v >= ISA_AVX2) {
        if (prefix) return cde_resolve_avx2_prefix(R, cur, sym, vals, spec, n);
        if (v == ISA_AVX512 && n >= 32) {
            int64_t done = cde_resolve_avx512(R, cur, sym, vals, spec, n, dict);
            if (done != 0) return done;
        }
        return cde_resolve_avx2(R, cur, sym, vals, n);
    }
#elif defined(AURA_ARM64)
    if (v == ISA_NEON)
        return prefix ? cde_resolve_neon_prefix(R, cur, sym, vals, spec, n, dict)
                      : cde_resolve_neon(R, cur, sym, vals, spec, n, dict);
#endif
    (void)R; (void)cur; (void)sym; (void)vals; (void)spec; (void)n; (void)dict; (void)prefix;
    return 0;
}

/* L_RLE body (6.8) after the mode byte: run values and run lengths, expanded into vals / spec.
   The R run values (and their special codes) are decoded straight into the last R items of vals (and
   spec) and expanded from the front: run j ends at most at item n - R + j (each later run holds at
   least one item), the place of its own value, which is read before the run is written. Short runs are
   written four items at a time while those stores stay below the next run value. */
static int dec_lane_rle(BufR *r, int64_t *restrict vals, uint8_t *restrict spec, int n_spec, int64_t n,
                        int *out_has_spec, uint16_t *sym_scratch, int64_t sym_cap,
                        uint16_t *csym_scratch, int64_t csym_cap,
                        int64_t **rle_scratch, int64_t *rle_cap) {
    uint64_t R = br_uv(r);
    if (r->err || R < 1 || R > (uint64_t)n) return -1;
    int64_t tail = n - (int64_t)R;
    int64_t rl_stk[512];
    int64_t *rl = NULL;
    int own_rl = 0;
    int rc = -1;
    if (R <= 512) {
        rl = rl_stk;
    } else if (rle_scratch && rle_cap) {
        if (*rle_cap < (int64_t)R) {
            int64_t need = (int64_t)R < 65536 ? 65536 : (int64_t)R;
            int64_t *p = (int64_t *)realloc(*rle_scratch, sizeof(int64_t) * (size_t)need);
            if (!p) goto out;
            *rle_scratch = p;
            *rle_cap = need;
        }
        rl = *rle_scratch;
    } else {
        rl = (int64_t *)malloc(sizeof(int64_t) * (size_t)R);
        if (!rl) goto out;
        own_rl = 1;
    }
    int rle_hs = 0;
    if (dec_lane_base(r, vals + tail, spec ? spec + tail : NULL, n_spec, NULL, 1, (int64_t)R, NULL,
                      (spec && out_has_spec) ? &rle_hs : NULL,
                      sym_scratch, sym_cap, csym_scratch, csym_cap, NULL, NULL, DEC_F_SUB) < 0 ||
        dec_lane_base(r, rl, NULL, 0, NULL, 1, (int64_t)R, NULL, NULL,
                      sym_scratch, sym_cap, csym_scratch, csym_cap, NULL, NULL, DEC_F_SUB) < 0)
        goto out;
    if (spec && out_has_spec) {
        if (rle_hs) *out_has_spec = 1;
        else spec = NULL; /* zero specials in any run: skip expanding spec[] */
    }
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
    if (own_rl) free(rl);
    return rc;
}

/* L_SPLIT body (6.9) after the mode byte: the top-bits lane, then exactly ceil(n * B / 8) bytes of low bits */
static int dec_lane_split(BufR *r, int64_t *restrict vals, uint8_t *restrict spec, const uint8_t *ext, int nctx,
                          int64_t n, uint16_t *sym_scratch, int64_t sym_cap,
                          uint16_t *csym_scratch, int64_t csym_cap) {
    int B = br_u8(r);
    if (r->err || (B != 23 && B != 52)) return -1;
    if (dec_lane_base(r, vals, NULL, 0, ext, nctx, n, NULL, NULL,
                      sym_scratch, sym_cap, csym_scratch, csym_cap, NULL, NULL, DEC_F_SUB) < 0) return -1;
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
                           uint16_t *csym_scratch, int64_t csym_cap,
                           int64_t **rle_scratch, int64_t *rle_cap) {
    return dec_lane_base(outer_r, vals, spec, n_spec, ext, nctx, n, out_is_const, NULL, sym_scratch, sym_cap,
                         csym_scratch, csym_cap, rle_scratch, rle_cap, 0);
}

static int dec_lane_base(BufR *outer_r, int64_t *restrict vals, uint8_t *restrict spec, int n_spec,
                         const uint8_t *ext, int nctx, int64_t n, int *out_is_const, int *out_has_spec,
                         uint16_t *sym_scratch, int64_t sym_cap,
                         uint16_t *csym_scratch, int64_t csym_cap,
                         int64_t **rle_scratch, int64_t *rle_cap, int flags) {
    if (out_is_const) *out_is_const = 0;
    if (out_has_spec) *out_has_spec = 0;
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
        if (!sp0) {
            if (spec && !out_has_spec) memset(spec, 0, (size_t)n);
            if (flags & DEC_F_NO_CONST_FILL) vals[0] = v0;
            else for (int64_t i = 0; i < n; i++) vals[i] = v0;
            if (out_is_const) *out_is_const = 1;
        } else {
            if (out_has_spec) *out_has_spec = 1;
            if (spec) memset(spec, sp0, (size_t)n);
            memset(vals, 0, sizeof(int64_t) * (size_t)n);
            if (out_is_const) *out_is_const = 2;
        }
        return 0;
    }

    if (mode == L_SPARSE) {
        if (spec && !out_has_spec) memset(spec, 0, (size_t)n);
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

    if (mode == L_RLE) return (flags & DEC_F_SUB) ? -1 : dec_lane_rle(&r, vals, spec, n_spec, n, out_has_spec,
                                                                      sym_scratch, sym_cap, csym_scratch, csym_cap,
                                                                      rle_scratch, rle_cap);
    if (mode == L_SPLIT) return (flags & DEC_F_SUB) ? -1 : dec_lane_split(&r, vals, out_has_spec ? NULL : spec,
                                                                          ext, nctx, n, sym_scratch, sym_cap,
                                                                          csym_scratch, csym_cap);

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
            uint8_t any_sc = 0;
            for (int64_t k = 0; k < n; k++) {
                uint8_t sc = sp_p[k];
                if (sc > (uint8_t)n_spec) return -1;
                spec[k] = sc;
                any_sc |= sc;
                if (sc) vals[k] = 0;
            }
            if (out_has_spec) *out_has_spec = (any_sc != 0);
        } else if (spec && !out_has_spec) {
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
        if (out_has_spec) *out_has_spec = 1;
    } else if (spec && !out_has_spec) {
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
    int wide_bits = 0, max_nb = 0;
    for (int s = 0; s < S_pre; s++) {
        tab[s].base = 0; tab[s].mul = 0; tab[s].mask = 0; tab[s].nb = 0;
        tab[s].spc = (uint8_t)(s < nsp ? s + 1 : 0);
    }
    for (uint64_t j = 0; j < K; j++) {
        CdeSym *t = &tab[S_pre + (int)j];
        t->base = (uint64_t)dict[j]; t->mul = 1; t->mask = 0; t->nb = 0; t->spc = 0;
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
        t->mask = nb >= 64 ? ~0ULL : (1ULL << nb) - 1ULL;
        t->spc = 0;
        if (nb > 56) wide_bits = 1;
        if (nb > max_nb) max_nb = nb;
    }

    uint8_t coder = br_u8(&r);
    if (r.err) return -1;

    int own_sym = 0;
    uint16_t *sym = (sym_scratch && sym_cap >= n + IL_W)
        ? sym_scratch
        : (uint16_t *)malloc(sizeof(uint16_t) * (size_t)(n + IL_W));
    if (!sym) return -1;
    if (sym != sym_scratch) own_sym = 1;

    /* Symbols; with CODER_SHUF32 the hot stream (H = cold) and the cold stream, merged by cde_group */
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
        .grp_lim  = (raw_len >= 8 && !wide_bits) ? (int64_t)(raw_len - 8) * 8 - 15 * max_nb : -1,
        .tail_rb  = tail_rb,
        .csym     = csym ? csym : g_zero_csym,
        .ncold    = (int64_t)ncold,
        .hot      = hot,
        .nsp      = nsp,
        .ncopy    = C_nsym,
        .K        = (int)K,
        .nsym     = S_tot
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
    return dec_lane_int_ex(outer_r, vals, spec, n_spec, ext, nctx, n, out_is_const, NULL, 0, NULL, 0, NULL, NULL);
}
