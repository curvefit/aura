/* simd.c: SIMD kernels of the reader's output: prefix sums and prefix XOR, bitmap packing, null bitmaps, and
   the int64 / float64 output strips (bias-magic conversion, streaming stores).
   May call: util, isa.
   docs/SPEC.md: 11.1.
   Included by the unity file csrc/aura.c twice on x86-64: the baseline pass and the AVX2 pass. */

#if defined(AURA_X86) && !defined(AURA_VARIANT) /* hand-written kernels: once, in the baseline pass */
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

#if defined(AURA_X86) && !defined(AURA_VARIANT) /* hand-written kernels: once, in the baseline pass */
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

#if defined(AURA_X86) && !defined(AURA_VARIANT) /* hand-written kernels: once, in the baseline pass */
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

/* 32 null bytes at a time into Arrow validity bitmap (bit = byte == 0), accumulating non-zero (null) count */
static AURA_TGT_AVX2 int64_t pack_bitmap_count_avx2(const uint8_t *restrict src, int64_t n,
                                                    uint8_t *restrict dst_bits, int64_t *out_nulls) {
    int64_t i = 0, cnt = 0;
    const __m256i zero = _mm256_setzero_si256();
    for (; i + 32 <= n; i += 32) {
        __m256i v = _mm256_loadu_si256((const __m256i *)(src + i));
        uint32_t eq0 = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(v, zero));
        memcpy(dst_bits + (i >> 3), &eq0, 4);
        cnt += __builtin_popcount(~eq0);
    }
    *out_nulls = cnt;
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

#ifndef AURA_VARIANT
/* Pack uint8_t[n] null flags into LSB-first Arrow validity bitmap (bit = src[k] == 0, trailing unused bits 0)
   and return the number of null (non-zero) rows in one pass. */
static int64_t pack_u8_to_bitmap_count(const uint8_t *restrict src, int64_t n, uint8_t *restrict dst_bits) {
    if (n <= 0) return 0;
    int64_t i = 0, cnt = 0;
#if defined(AURA_X86)
    if (isa() >= ISA_AVX2) i = pack_bitmap_count_avx2(src, n, dst_bits, &cnt);
#endif
    for (; i + 8 <= n; i += 8) {
        uint8_t b = 0;
        for (int j = 0; j < 8; j++) {
            uint8_t nz = src[i + j] != 0;
            cnt += nz;
            b |= (uint8_t)((nz ^ 1u) << j);
        }
        dst_bits[i >> 3] = b;
    }
    if (i < n) {
        uint8_t b = 0;
        for (int j = 0; i + j < n; j++) {
            uint8_t nz = src[i + j] != 0;
            cnt += nz;
            b |= (uint8_t)((nz ^ 1u) << j);
        }
        dst_bits[i >> 3] = b;
    }
    return cnt;
}
#endif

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

/* Fast path for all-null blocks (L_CONST special): validity bitmap 0 (trailing unused bits 1), else all 1 bytes. */
static inline void emit_all_nulls_col(int64_t n, const AuraColOut *o, int64_t off) {
    if (!o || !o->nulls || n <= 0) return;
    if ((o->out_is_f64 & AURA_OUT_BITMAP_NULLS) && ((off & 7) == 0)) {
        int64_t nb = (n + 7) >> 3;
        uint8_t *dst = o->nulls + (off >> 3);
        memset(dst, 0, (size_t)nb);
        if (n & 7) dst[nb - 1] = (uint8_t)(0xFFu << (n & 7));
    } else {
        memset(o->nulls + off, 1, (size_t)n);
    }
}

#if defined(AURA_X86) && !defined(AURA_VARIANT) /* hand-written kernels: once, in the baseline pass */
/* int64 copy with streaming stores (the output is too large to stay in cache) */
static AURA_TGT_AVX2 void stream_i64_avx2(const int64_t *restrict src, int64_t n, int64_t *restrict dst) {
    int64_t i = 0;
    while (i < n && (((uintptr_t)(dst + i) & 31u) != 0)) { dst[i] = src[i]; i++; }
    for (; i + 4 <= n; i += 4)
        _mm256_stream_si256((__m256i *)(dst + i), _mm256_loadu_si256((const __m256i *)(src + i)));
    for (; i < n; i++) dst[i] = src[i];
}
#endif

#if defined(AURA_X86) && !defined(AURA_VARIANT) /* hand-written kernels: once, in the baseline pass */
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

#if defined(AURA_X86) && !defined(AURA_VARIANT) /* hand-written kernels: once, in the baseline pass */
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
