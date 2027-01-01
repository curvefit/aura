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
        /* Extract bit 0 of 16 int64 flips directly in AVX2 registers -> 16-bit mask (zero stack bounce) */
        __m256i v0 = _mm256_slli_epi64(_mm256_loadu_si256((const __m256i *)(flips + i + 0)), 63);
        __m256i v1 = _mm256_slli_epi64(_mm256_loadu_si256((const __m256i *)(flips + i + 4)), 63);
        __m256i v2 = _mm256_slli_epi64(_mm256_loadu_si256((const __m256i *)(flips + i + 8)), 63);
        __m256i v3 = _mm256_slli_epi64(_mm256_loadu_si256((const __m256i *)(flips + i + 12)), 63);
        uint32_t m = (uint32_t)_mm256_movemask_pd(_mm256_castsi256_pd(v0))
                   | ((uint32_t)_mm256_movemask_pd(_mm256_castsi256_pd(v1)) << 4)
                   | ((uint32_t)_mm256_movemask_pd(_mm256_castsi256_pd(v2)) << 8)
                   | ((uint32_t)_mm256_movemask_pd(_mm256_castsi256_pd(v3)) << 12);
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
        __m256i v0 = _mm256_slli_epi64(_mm256_loadu_si256((const __m256i *)(flips + i + 0)), 63);
        __m256i v1 = _mm256_slli_epi64(_mm256_loadu_si256((const __m256i *)(flips + i + 4)), 63);
        __m256i v2 = _mm256_slli_epi64(_mm256_loadu_si256((const __m256i *)(flips + i + 8)), 63);
        __m256i v3 = _mm256_slli_epi64(_mm256_loadu_si256((const __m256i *)(flips + i + 12)), 63);
        uint32_t m = (uint32_t)_mm256_movemask_pd(_mm256_castsi256_pd(v0))
                   | ((uint32_t)_mm256_movemask_pd(_mm256_castsi256_pd(v1)) << 4)
                   | ((uint32_t)_mm256_movemask_pd(_mm256_castsi256_pd(v2)) << 8)
                   | ((uint32_t)_mm256_movemask_pd(_mm256_castsi256_pd(v3)) << 12);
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

#if defined(AURA_ARM64) && !defined(AURA_VARIANT)
/* 16 flips at a time into 2 bitmap bytes on ARM64 NEON */
static int64_t prefix_xor_bitmap_neon(const int64_t *restrict flips, uint8_t *restrict dst_bits,
                                      int64_t n, uint32_t *carry_io) {
    static const int8_t sh_arr[16] = {0, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 4, 5, 6, 7};
    const uint8x16_t z = vdupq_n_u8(0), one = vdupq_n_u8(1);
    const int8x16_t sh = vld1q_s8(sh_arr);
    uint8x16_t carry = vdupq_n_u8((uint8_t)(*carry_io & 1u));
    int64_t i = 0;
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
        carry = vdupq_laneq_u8(v, 15);
        uint8x16_t b = vshlq_u8(v, sh);
        dst_bits[(i >> 3) + 0] = vaddv_u8(vget_low_u8(b));
        dst_bits[(i >> 3) + 1] = vaddv_u8(vget_high_u8(b));
    }
    *carry_io = vgetq_lane_u8(carry, 0);
    return i;
}

/* 64 flags at a time into 8 bitmap bytes on ARM64 NEON via vpaddq tree (invert: bit = flag == 0) */
static int64_t pack_bitmap_neon(const uint8_t *restrict src, int64_t n, uint8_t *restrict dst_bits, int invert) {
    static const uint8_t w_arr[16] = {1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128};
    const uint8x16_t w = vld1q_u8(w_arr);
    int64_t i = 0;
    if (invert) {
        for (; i + 64 <= n; i += 64) {
            uint8x16_t b0 = vandq_u8(vceqzq_u8(vld1q_u8(src + i + 0)), w);
            uint8x16_t b1 = vandq_u8(vceqzq_u8(vld1q_u8(src + i + 16)), w);
            uint8x16_t b2 = vandq_u8(vceqzq_u8(vld1q_u8(src + i + 32)), w);
            uint8x16_t b3 = vandq_u8(vceqzq_u8(vld1q_u8(src + i + 48)), w);
            uint8x16_t q0 = vpaddq_u8(vpaddq_u8(b0, b1), vpaddq_u8(b2, b3));
            uint64_t bits = vgetq_lane_u64(vreinterpretq_u64_u8(vpaddq_u8(q0, q0)), 0);
            memcpy(dst_bits + (i >> 3), &bits, 8);
        }
        for (; i + 16 <= n; i += 16) {
            uint8x16_t b = vandq_u8(vceqzq_u8(vld1q_u8(src + i)), w);
            dst_bits[(i >> 3) + 0] = vaddv_u8(vget_low_u8(b));
            dst_bits[(i >> 3) + 1] = vaddv_u8(vget_high_u8(b));
        }
    } else {
        for (; i + 64 <= n; i += 64) {
            uint8x16_t v0 = vld1q_u8(src + i + 0),  v1 = vld1q_u8(src + i + 16);
            uint8x16_t v2 = vld1q_u8(src + i + 32), v3 = vld1q_u8(src + i + 48);
            uint8x16_t b0 = vandq_u8(vtstq_u8(v0, v0), w);
            uint8x16_t b1 = vandq_u8(vtstq_u8(v1, v1), w);
            uint8x16_t b2 = vandq_u8(vtstq_u8(v2, v2), w);
            uint8x16_t b3 = vandq_u8(vtstq_u8(v3, v3), w);
            uint8x16_t q0 = vpaddq_u8(vpaddq_u8(b0, b1), vpaddq_u8(b2, b3));
            uint64_t bits = vgetq_lane_u64(vreinterpretq_u64_u8(vpaddq_u8(q0, q0)), 0);
            memcpy(dst_bits + (i >> 3), &bits, 8);
        }
        for (; i + 16 <= n; i += 16) {
            uint8x16_t v0 = vld1q_u8(src + i);
            uint8x16_t b = vandq_u8(vtstq_u8(v0, v0), w);
            dst_bits[(i >> 3) + 0] = vaddv_u8(vget_low_u8(b));
            dst_bits[(i >> 3) + 1] = vaddv_u8(vget_high_u8(b));
        }
    }
    return i;
}

/* 64 null bytes at a time into Arrow validity bitmap (bit = byte == 0), accumulating non-zero (null) count */
static int64_t pack_bitmap_count_neon(const uint8_t *restrict src, int64_t n,
                                      uint8_t *restrict dst_bits, int64_t *out_nulls) {
    static const uint8_t w_arr[16] = {1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128};
    const uint8x16_t w = vld1q_u8(w_arr);
    int64_t i = 0, cnt = 0;
    for (; i + 64 <= n; i += 64) {
        uint8x16_t b0 = vandq_u8(vceqzq_u8(vld1q_u8(src + i + 0)), w);
        uint8x16_t b1 = vandq_u8(vceqzq_u8(vld1q_u8(src + i + 16)), w);
        uint8x16_t b2 = vandq_u8(vceqzq_u8(vld1q_u8(src + i + 32)), w);
        uint8x16_t b3 = vandq_u8(vceqzq_u8(vld1q_u8(src + i + 48)), w);
        uint8x16_t q0 = vpaddq_u8(vpaddq_u8(b0, b1), vpaddq_u8(b2, b3));
        uint64_t bits = vgetq_lane_u64(vreinterpretq_u64_u8(vpaddq_u8(q0, q0)), 0);
        memcpy(dst_bits + (i >> 3), &bits, 8);
        cnt += __builtin_popcountll(~bits);
    }
    for (; i + 16 <= n; i += 16) {
        uint8x16_t b = vandq_u8(vceqzq_u8(vld1q_u8(src + i)), w);
        uint8_t b0 = vaddv_u8(vget_low_u8(b));
        uint8_t b1 = vaddv_u8(vget_high_u8(b));
        dst_bits[(i >> 3) + 0] = b0;
        dst_bits[(i >> 3) + 1] = b1;
        uint32_t bits16 = (uint32_t)b0 | ((uint32_t)b1 << 8);
        cnt += __builtin_popcount((~bits16) & 0xFFFFu);
    }
    *out_nulls = cnt;
    return i;
}
#endif

/* Direct VPCLMULQDQ / NEON prefix-XOR into LSB-first 1-bit Arrow boolean bitmap (flips[0] holds seed & 1) */
static void simd_prefix_xor_bitmap(const int64_t *restrict flips, uint8_t *restrict dst_bits, int64_t n) {
    if (n <= 0) return;
    uint32_t carry_bit = 0;
    int64_t i = 0;
#if defined(AURA_X86)
    if (isa() >= ISA_AVX2) i = prefix_xor_bitmap_avx2(flips, dst_bits, n, &carry_bit);
#elif defined(AURA_ARM64)
    if (isa() == ISA_NEON) i = prefix_xor_bitmap_neon(flips, dst_bits, n, &carry_bit);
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
#elif defined(AURA_ARM64)
    if (isa() == ISA_NEON) i = pack_bitmap_neon(src, n, dst_bits, invert);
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
#elif defined(AURA_ARM64)
    if (isa() == ISA_NEON) i = pack_bitmap_count_neon(src, n, dst_bits, &cnt);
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

#if defined(AURA_ARM64) && !defined(AURA_VARIANT)
/* Bit-exact ARM64 NEON Markstein FMA ticks / 10^scale -> double: identical to (double)t / P10D[scale]
   for all |t| <= 2^51 and 1 <= scale <= 18; larger ticks fall back to scalar division. */
static void emit_f64_neon(const int64_t *restrict src, int64_t n, uint8_t scale, double *restrict dst) {
    int64_t i = 0;
    if (scale == 0) {
        for (; i + 4 <= n; i += 4) {
            vst1q_f64(dst + i + 0, vcvtq_f64_s64(vld1q_s64(src + i + 0)));
            vst1q_f64(dst + i + 2, vcvtq_f64_s64(vld1q_s64(src + i + 2)));
        }
        for (; i < n; i++) dst[i] = (double)src[i];
        return;
    }
    if (scale <= 18) {
        const double p10 = P10D[scale];
        const double inv = INV_P10D[scale];
        const float64x2_t vp10 = vdupq_n_f64(p10);
        const float64x2_t vinv = vdupq_n_f64(inv);
        const int64x2_t lim    = vdupq_n_s64(1LL << 51);
        const int64x2_t nlim   = vdupq_n_s64(-(1LL << 51));
        for (; i + 4 <= n; i += 4) {
            int64x2_t vx0 = vld1q_s64(src + i + 0);
            int64x2_t vx1 = vld1q_s64(src + i + 2);
            uint64x2_t b0 = vorrq_u64(vcgtq_s64(vx0, lim), vcltq_s64(vx0, nlim));
            uint64x2_t b1 = vorrq_u64(vcgtq_s64(vx1, lim), vcltq_s64(vx1, nlim));
            uint64x2_t bad = vorrq_u64(b0, b1);
            if (__builtin_expect(vmaxvq_u32(vreinterpretq_u32_u64(bad)) == 0, 1)) {
                float64x2_t vd0 = vcvtq_f64_s64(vx0), vd1 = vcvtq_f64_s64(vx1);
                float64x2_t q00 = vmulq_f64(vd0, vinv), q01 = vmulq_f64(vd1, vinv);
                float64x2_t r0  = vfmsq_f64(vd0, q00, vp10), r1 = vfmsq_f64(vd1, q01, vp10);
                vst1q_f64(dst + i + 0, vfmaq_f64(q00, r0, vinv));
                vst1q_f64(dst + i + 2, vfmaq_f64(q01, r1, vinv));
            } else {
                for (int j = 0; j < 4; j++) dst[i + j] = (double)src[i + j] / p10;
            }
        }
        for (; i < n; i++) dst[i] = (double)src[i] / p10;
        return;
    }
    const double p10 = P10D[scale <= 22 ? scale : 0];
    for (; i < n; i++) dst[i] = (double)src[i] / p10;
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
#elif defined(AURA_ARM64)
    if (isa() == ISA_NEON) { emit_f64_neon(src, n, scale, dst); return; }
#endif
    (void)use_nt; (void)do_fence;
    if (scale == 0) {
        for (int64_t i = 0; i < n; i++) dst[i] = (double)src[i];
    } else {
        double p10 = P10D[scale <= 22 ? scale : 0];
        for (int64_t i = 0; i < n; i++) dst[i] = (double)src[i] / p10;
    }
}

/* Write int64 or scaled float64 column to caller output buffer (with AVX-512/FMA/NEON & optional NT stream) */
static void emit_numeric_col(const int64_t *restrict src, const uint8_t *restrict nulls, int64_t n,
                             uint8_t scale, uint8_t out_flags, void *dst_base, uint8_t *dst_nulls_base,
                             int64_t dst_offset, int use_nt, int do_fence) {
    AuraColOut tmp_o = {dst_base, dst_nulls_base, out_flags, NULL};
    emit_nulls_col(nulls, n, &tmp_o, dst_offset);
    if (!dst_base || n <= 0) return;

    int want_f64 = (out_flags & OUT_F64_BITS) != 0;
    if (!want_f64) {
        emit_i64_strip(src, n, (int64_t *)dst_base + dst_offset, use_nt, do_fence);
        return;
    }

    double *dst = (double *)dst_base + dst_offset;
    emit_f64_strip(src, n, scale, dst, use_nt && !nulls, do_fence);
    if (nulls) {
        for (int64_t k = 0; k < n; k++) if (nulls[k]) dst[k] = NAN;
    }
}

#ifndef AURA_VARIANT
/* float32 bit pattern from double, keeping NaN payloads bit-exact (matches read_surface.c f64_to_f32_bits). */
static inline uint32_t simd_f64_to_f32_bits(double d) {
    uint64_t u;
    memcpy(&u, &d, 8);
    if ((u & 0x7FF0000000000000ULL) == 0x7FF0000000000000ULL && (u & 0x000FFFFFFFFFFFFFULL))
        return (uint32_t)((u >> 32) & 0x80000000u) | 0x7F800000u | (uint32_t)((u >> 29) & 0x7FFFFFu);
    float f = (float)d;
    uint32_t b;
    memcpy(&b, &f, 4);
    return b;
}
#endif

#if defined(AURA_X86) && !defined(AURA_VARIANT)
static AURA_TGT_AVX512 void emit_f32_avx512(const int64_t *restrict src, int64_t n, uint8_t scale,
                                            uint32_t *restrict dst, int use_nt, int do_fence) {
    double p10 = P10D[scale <= 18 ? scale : 0];
    double inv = INV_P10D[scale <= 18 ? scale : 0];
    int64_t i = 0;
    if (use_nt && n >= 16 && (((uintptr_t)dst & 3u) == 0)) {
        while (i < n && (((uintptr_t)(dst + i) & 31u) != 0)) {
            float f = (float)((scale == 0) ? (double)src[i] : ((double)src[i] / p10));
            memcpy(dst + i, &f, 4);
            i++;
        }
    }
    int aligned_nt = use_nt && (((uintptr_t)(dst + i) & 31u) == 0);
    if (scale == 0) {
        for (; i + 8 <= n; i += 8) {
            __m512d vd = _mm512_cvtepi64_pd(_mm512_loadu_si512((const void *)(src + i)));
            __m256 vf  = _mm512_cvtpd_ps(vd);
            if (aligned_nt) _mm256_stream_ps((float *)(dst + i), vf);
            else _mm256_storeu_ps((float *)(dst + i), vf);
        }
        for (; i < n; i++) { float f = (float)(double)src[i]; memcpy(dst + i, &f, 4); }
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
                __m256 vf   = _mm512_cvtpd_ps(q);
                if (aligned_nt) _mm256_stream_ps((float *)(dst + i), vf);
                else _mm256_storeu_ps((float *)(dst + i), vf);
            } else {
                for (int j = 0; j < 8; j++) {
                    float f = (float)((double)src[i + j] / p10);
                    memcpy(dst + i + j, &f, 4);
                }
            }
        }
        for (; i < n; i++) { float f = (float)((double)src[i] / p10); memcpy(dst + i, &f, 4); }
    } else {
        double d = P10D[scale <= 22 ? scale : 0];
        for (; i < n; i++) { float f = (float)((double)src[i] / d); memcpy(dst + i, &f, 4); }
    }
    if (aligned_nt && do_fence) nt_fence();
}

static AURA_TGT_AVX2 void emit_f32_fma(const int64_t *restrict src, int64_t n, uint8_t scale,
                                       uint32_t *restrict dst, int use_nt, int do_fence) {
    double p10 = P10D[scale <= 18 ? scale : 0];
    double inv = INV_P10D[scale <= 18 ? scale : 0];
    const __m256i magic_i = _mm256_set1_epi64x(0x4338000000000000LL);
    const __m256d magic_d = _mm256_set1_pd(6755399441055744.0);
    const __m256i lim     = _mm256_set1_epi64x(1LL << 51);
    const __m256i nlim    = _mm256_set1_epi64x(-(1LL << 51));
    int64_t i = 0;
    if (use_nt && n >= 16 && (((uintptr_t)dst & 3u) == 0)) {
        while (i < n && (((uintptr_t)(dst + i) & 31u) != 0)) {
            float f = (float)((scale == 0) ? (double)src[i] : ((double)src[i] / p10));
            memcpy(dst + i, &f, 4);
            i++;
        }
    }
    int aligned_nt = use_nt && (((uintptr_t)(dst + i) & 31u) == 0);
    if (scale == 0) {
        for (; i + 8 <= n; i += 8) {
            __m256i vx0 = _mm256_loadu_si256((const __m256i *)(src + i + 0));
            __m256i vx1 = _mm256_loadu_si256((const __m256i *)(src + i + 4));
            __m256i b0 = _mm256_or_si256(_mm256_cmpgt_epi64(vx0, lim), _mm256_cmpgt_epi64(nlim, vx0));
            __m256i b1 = _mm256_or_si256(_mm256_cmpgt_epi64(vx1, lim), _mm256_cmpgt_epi64(nlim, vx1));
            __m256i bad = _mm256_or_si256(b0, b1);
            if (__builtin_expect(_mm256_testz_si256(bad, bad), 1)) {
                __m256d vd0 = _mm256_sub_pd(_mm256_castsi256_pd(_mm256_add_epi64(vx0, magic_i)), magic_d);
                __m256d vd1 = _mm256_sub_pd(_mm256_castsi256_pd(_mm256_add_epi64(vx1, magic_i)), magic_d);
                __m128 f0 = _mm256_cvtpd_ps(vd0), f1 = _mm256_cvtpd_ps(vd1);
                __m256 vf = _mm256_insertf128_ps(_mm256_castps128_ps256(f0), f1, 1);
                if (aligned_nt) _mm256_stream_ps((float *)(dst + i), vf);
                else _mm256_storeu_ps((float *)(dst + i), vf);
            } else {
                for (int j = 0; j < 8; j++) { float f = (float)(double)src[i + j]; memcpy(dst + i + j, &f, 4); }
            }
        }
        for (; i < n; i++) { float f = (float)(double)src[i]; memcpy(dst + i, &f, 4); }
    } else if (scale <= 18) {
        const __m256d vp10 = _mm256_set1_pd(p10);
        const __m256d vinv = _mm256_set1_pd(inv);
        for (; i + 8 <= n; i += 8) {
            __m256i vx0 = _mm256_loadu_si256((const __m256i *)(src + i + 0));
            __m256i vx1 = _mm256_loadu_si256((const __m256i *)(src + i + 4));
            __m256i b0 = _mm256_or_si256(_mm256_cmpgt_epi64(vx0, lim), _mm256_cmpgt_epi64(nlim, vx0));
            __m256i b1 = _mm256_or_si256(_mm256_cmpgt_epi64(vx1, lim), _mm256_cmpgt_epi64(nlim, vx1));
            __m256i bad = _mm256_or_si256(b0, b1);
            if (__builtin_expect(_mm256_testz_si256(bad, bad), 1)) {
                __m256d vd0 = _mm256_sub_pd(_mm256_castsi256_pd(_mm256_add_epi64(vx0, magic_i)), magic_d);
                __m256d vd1 = _mm256_sub_pd(_mm256_castsi256_pd(_mm256_add_epi64(vx1, magic_i)), magic_d);
                __m256d q00 = _mm256_mul_pd(vd0, vinv), q01 = _mm256_mul_pd(vd1, vinv);
                __m256d r0  = _mm256_fnmadd_pd(q00, vp10, vd0), r1 = _mm256_fnmadd_pd(q01, vp10, vd1);
                __m128 f0   = _mm256_cvtpd_ps(_mm256_fmadd_pd(r0, vinv, q00));
                __m128 f1   = _mm256_cvtpd_ps(_mm256_fmadd_pd(r1, vinv, q01));
                __m256 vf   = _mm256_insertf128_ps(_mm256_castps128_ps256(f0), f1, 1);
                if (aligned_nt) _mm256_stream_ps((float *)(dst + i), vf);
                else _mm256_storeu_ps((float *)(dst + i), vf);
            } else {
                for (int j = 0; j < 8; j++) {
                    float f = (float)((double)src[i + j] / p10);
                    memcpy(dst + i + j, &f, 4);
                }
            }
        }
        for (; i < n; i++) { float f = (float)((double)src[i] / p10); memcpy(dst + i, &f, 4); }
    } else {
        double d = P10D[scale <= 22 ? scale : 0];
        for (; i < n; i++) { float f = (float)((double)src[i] / d); memcpy(dst + i, &f, 4); }
    }
    if (aligned_nt && do_fence) nt_fence();
}

/* Fused range check + SIMD narrow packing (width 1, 2, or 4 bytes) on AVX-512. */
static AURA_TGT_AVX512 int emit_narrow_int_avx512(const int64_t *restrict src, int64_t n, void *restrict dst,
                                                  int width, int64_t lo, int bits, int use_nt, int do_fence) {
    const uint64_t ulo = (uint64_t)lo;
    uint64_t sacc = 0;
    int64_t i = 0;
    uint8_t *db = (uint8_t *)dst;
    if (use_nt && n >= 64 && (((uintptr_t)db & (size_t)(width - 1)) == 0)) {
        while (i < n && (((uintptr_t)(db + (size_t)i * (size_t)width) & 31u) != 0)) {
            uint64_t v = (uint64_t)src[i];
            sacc |= v - ulo;
            if (width == 1) db[i] = (uint8_t)v;
            else if (width == 2) ((uint16_t *)dst)[i] = (uint16_t)v;
            else ((uint32_t *)dst)[i] = (uint32_t)v;
            i++;
        }
    }
    const int aligned_nt = use_nt && (((uintptr_t)(db + (size_t)i * (size_t)width) & 31u) == 0);
    const __m512i vlo = _mm512_set1_epi64(lo);
    __m512i vacc = _mm512_setzero_si512();
    if (width == 4) {
        uint32_t *d32 = (uint32_t *)dst;
        for (; i + 8 <= n; i += 8) {
            __m512i v = _mm512_loadu_si512((const void *)(src + i));
            if (bits) vacc = _mm512_or_si512(vacc, _mm512_sub_epi64(v, vlo));
            __m256i p = _mm512_cvtepi64_epi32(v);
            if (aligned_nt) _mm256_stream_si256((__m256i *)(d32 + i), p);
            else _mm256_storeu_si256((__m256i *)(d32 + i), p);
        }
        for (; i < n; i++) { uint64_t v = (uint64_t)src[i]; sacc |= v - ulo; d32[i] = (uint32_t)v; }
    } else if (width == 2) {
        uint16_t *d16 = (uint16_t *)dst;
        for (; i + 16 <= n; i += 16) {
            __m512i v0 = _mm512_loadu_si512((const void *)(src + i + 0));
            __m512i v1 = _mm512_loadu_si512((const void *)(src + i + 8));
            vacc = _mm512_or_si512(vacc, _mm512_or_si512(_mm512_sub_epi64(v0, vlo), _mm512_sub_epi64(v1, vlo)));
            __m128i p0 = _mm512_cvtepi64_epi16(v0), p1 = _mm512_cvtepi64_epi16(v1);
            __m256i p  = _mm256_inserti128_si256(_mm256_castsi128_si256(p0), p1, 1);
            if (aligned_nt) _mm256_stream_si256((__m256i *)(d16 + i), p);
            else _mm256_storeu_si256((__m256i *)(d16 + i), p);
        }
        for (; i < n; i++) { uint64_t v = (uint64_t)src[i]; sacc |= v - ulo; d16[i] = (uint16_t)v; }
    } else {
        for (; i + 32 <= n; i += 32) {
            __m512i v0 = _mm512_loadu_si512((const void *)(src + i + 0));
            __m512i v1 = _mm512_loadu_si512((const void *)(src + i + 8));
            __m512i v2 = _mm512_loadu_si512((const void *)(src + i + 16));
            __m512i v3 = _mm512_loadu_si512((const void *)(src + i + 24));
            __m512i d0 = _mm512_or_si512(_mm512_sub_epi64(v0, vlo), _mm512_sub_epi64(v1, vlo));
            __m512i d1 = _mm512_or_si512(_mm512_sub_epi64(v2, vlo), _mm512_sub_epi64(v3, vlo));
            vacc = _mm512_or_si512(vacc, _mm512_or_si512(d0, d1));
            __m128i lo16 = _mm_unpacklo_epi64(_mm512_cvtepi64_epi8(v0), _mm512_cvtepi64_epi8(v1));
            __m128i hi16 = _mm_unpacklo_epi64(_mm512_cvtepi64_epi8(v2), _mm512_cvtepi64_epi8(v3));
            __m256i p    = _mm256_inserti128_si256(_mm256_castsi128_si256(lo16), hi16, 1);
            if (aligned_nt) _mm256_stream_si256((__m256i *)(db + i), p);
            else _mm256_storeu_si256((__m256i *)(db + i), p);
        }
        for (; i < n; i++) { uint64_t v = (uint64_t)src[i]; sacc |= v - ulo; db[i] = (uint8_t)v; }
    }
    if (aligned_nt && do_fence) nt_fence();
    if (bits) {
        __m256i a256 = _mm256_or_si256(_mm512_castsi512_si256(vacc), _mm512_extracti64x4_epi64(vacc, 1));
        __m128i a128 = _mm_or_si128(_mm256_castsi256_si128(a256), _mm256_extracti128_si256(a256, 1));
        sacc |= (uint64_t)_mm_cvtsi128_si64(a128) | (uint64_t)_mm_extract_epi64(a128, 1);
        if (sacc >> bits) return -1;
    }
    return 0;
}

/* Fused range check + SIMD narrow packing (width 1, 2, or 4 bytes) on AVX2. */
static AURA_TGT_AVX2 int emit_narrow_int_avx2(const int64_t *restrict src, int64_t n, void *restrict dst,
                                              int width, int64_t lo, int bits, int use_nt, int do_fence) {
    const uint64_t ulo = (uint64_t)lo;
    uint64_t sacc = 0;
    int64_t i = 0;
    uint8_t *db = (uint8_t *)dst;
    if (use_nt && n >= 64 && (((uintptr_t)db & (size_t)(width - 1)) == 0)) {
        while (i < n && (((uintptr_t)(db + (size_t)i * (size_t)width) & 31u) != 0)) {
            uint64_t v = (uint64_t)src[i];
            sacc |= v - ulo;
            if (width == 1) db[i] = (uint8_t)v;
            else if (width == 2) ((uint16_t *)dst)[i] = (uint16_t)v;
            else ((uint32_t *)dst)[i] = (uint32_t)v;
            i++;
        }
    }
    const int aligned_nt = use_nt && (((uintptr_t)(db + (size_t)i * (size_t)width) & 31u) == 0);
    const __m256i vlo = _mm256_set1_epi64x(lo);
    __m256i vacc = _mm256_setzero_si256();
    if (width == 4) {
        uint32_t *d32 = (uint32_t *)dst;
        for (; i + 8 <= n; i += 8) {
            __m256i v0 = _mm256_loadu_si256((const __m256i *)(src + i + 0));
            __m256i v1 = _mm256_loadu_si256((const __m256i *)(src + i + 4));
            if (bits) vacc = _mm256_or_si256(vacc, _mm256_or_si256(_mm256_sub_epi64(v0, vlo), _mm256_sub_epi64(v1, vlo)));
            __m256i p = _mm256_permute4x64_epi64(
                _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(v0), _mm256_castsi256_ps(v1), 0x88)), 0xD8);
            if (aligned_nt) _mm256_stream_si256((__m256i *)(d32 + i), p);
            else _mm256_storeu_si256((__m256i *)(d32 + i), p);
        }
        for (; i < n; i++) { uint64_t v = (uint64_t)src[i]; sacc |= v - ulo; d32[i] = (uint32_t)v; }
    } else if (width == 2) {
        uint16_t *d16 = (uint16_t *)dst;
        const __m256i m16 = _mm256_set1_epi32(0xFFFF);
        for (; i + 16 <= n; i += 16) {
            __m256i v0 = _mm256_loadu_si256((const __m256i *)(src + i + 0));
            __m256i v1 = _mm256_loadu_si256((const __m256i *)(src + i + 4));
            __m256i v2 = _mm256_loadu_si256((const __m256i *)(src + i + 8));
            __m256i v3 = _mm256_loadu_si256((const __m256i *)(src + i + 12));
            __m256i d0 = _mm256_or_si256(_mm256_sub_epi64(v0, vlo), _mm256_sub_epi64(v1, vlo));
            __m256i d1 = _mm256_or_si256(_mm256_sub_epi64(v2, vlo), _mm256_sub_epi64(v3, vlo));
            vacc = _mm256_or_si256(vacc, _mm256_or_si256(d0, d1));
            __m256i w0 = _mm256_and_si256(_mm256_permute4x64_epi64(
                _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(v0), _mm256_castsi256_ps(v1), 0x88)), 0xD8), m16);
            __m256i w1 = _mm256_and_si256(_mm256_permute4x64_epi64(
                _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(v2), _mm256_castsi256_ps(v3), 0x88)), 0xD8), m16);
            __m256i p = _mm256_permute4x64_epi64(_mm256_packus_epi32(w0, w1), 0xD8);
            if (aligned_nt) _mm256_stream_si256((__m256i *)(d16 + i), p);
            else _mm256_storeu_si256((__m256i *)(d16 + i), p);
        }
        for (; i < n; i++) { uint64_t v = (uint64_t)src[i]; sacc |= v - ulo; d16[i] = (uint16_t)v; }
    } else {
        const __m256i m16 = _mm256_set1_epi32(0xFF);
        for (; i + 16 <= n; i += 16) {
            __m256i v0 = _mm256_loadu_si256((const __m256i *)(src + i + 0));
            __m256i v1 = _mm256_loadu_si256((const __m256i *)(src + i + 4));
            __m256i v2 = _mm256_loadu_si256((const __m256i *)(src + i + 8));
            __m256i v3 = _mm256_loadu_si256((const __m256i *)(src + i + 12));
            __m256i d0 = _mm256_or_si256(_mm256_sub_epi64(v0, vlo), _mm256_sub_epi64(v1, vlo));
            __m256i d1 = _mm256_or_si256(_mm256_sub_epi64(v2, vlo), _mm256_sub_epi64(v3, vlo));
            vacc = _mm256_or_si256(vacc, _mm256_or_si256(d0, d1));
            __m256i w0 = _mm256_and_si256(_mm256_permute4x64_epi64(
                _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(v0), _mm256_castsi256_ps(v1), 0x88)), 0xD8), m16);
            __m256i w1 = _mm256_and_si256(_mm256_permute4x64_epi64(
                _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(v2), _mm256_castsi256_ps(v3), 0x88)), 0xD8), m16);
            __m256i u16 = _mm256_permute4x64_epi64(_mm256_packus_epi32(w0, w1), 0xD8);
            __m128i b16 = _mm_packus_epi16(_mm256_castsi256_si128(u16), _mm256_extracti128_si256(u16, 1));
            _mm_storeu_si128((__m128i *)(db + i), b16);
        }
        for (; i < n; i++) { uint64_t v = (uint64_t)src[i]; sacc |= v - ulo; db[i] = (uint8_t)v; }
    }
    if (aligned_nt && do_fence) nt_fence();
    if (bits) {
        __m128i a128 = _mm_or_si128(_mm256_castsi256_si128(vacc), _mm256_extracti128_si256(vacc, 1));
        sacc |= (uint64_t)_mm_cvtsi128_si64(a128) | (uint64_t)_mm_extract_epi64(a128, 1);
        if (sacc >> bits) return -1;
    }
    return 0;
}
#endif

#if defined(AURA_ARM64) && !defined(AURA_VARIANT)
/* Bit-exact ARM64 NEON Markstein FMA ticks / 10^scale -> double -> float32 (exact (float)((double)t / 10^s)). */
static void emit_f32_neon(const int64_t *restrict src, int64_t n, uint8_t scale, uint32_t *restrict dst) {
    int64_t i = 0;
    if (scale == 0) {
        for (; i + 4 <= n; i += 4) {
            float64x2_t vd0 = vcvtq_f64_s64(vld1q_s64(src + i + 0));
            float64x2_t vd1 = vcvtq_f64_s64(vld1q_s64(src + i + 2));
            float32x4_t f4  = vcvt_high_f32_f64(vcvt_f32_f64(vd0), vd1);
            vst1q_u32(dst + i, vreinterpretq_u32_f32(f4));
        }
        for (; i < n; i++) { float f = (float)(double)src[i]; memcpy(dst + i, &f, 4); }
        return;
    }
    if (scale <= 18) {
        const double p10 = P10D[scale];
        const double inv = INV_P10D[scale];
        const float64x2_t vp10 = vdupq_n_f64(p10);
        const float64x2_t vinv = vdupq_n_f64(inv);
        const int64x2_t lim    = vdupq_n_s64(1LL << 51);
        const int64x2_t nlim   = vdupq_n_s64(-(1LL << 51));
        for (; i + 4 <= n; i += 4) {
            int64x2_t vx0 = vld1q_s64(src + i + 0);
            int64x2_t vx1 = vld1q_s64(src + i + 2);
            uint64x2_t b0 = vorrq_u64(vcgtq_s64(vx0, lim), vcltq_s64(vx0, nlim));
            uint64x2_t b1 = vorrq_u64(vcgtq_s64(vx1, lim), vcltq_s64(vx1, nlim));
            uint64x2_t bad = vorrq_u64(b0, b1);
            if (__builtin_expect(vmaxvq_u32(vreinterpretq_u32_u64(bad)) == 0, 1)) {
                float64x2_t vd0 = vcvtq_f64_s64(vx0), vd1 = vcvtq_f64_s64(vx1);
                float64x2_t q00 = vmulq_f64(vd0, vinv), q01 = vmulq_f64(vd1, vinv);
                float64x2_t r0  = vfmsq_f64(vd0, q00, vp10), r1 = vfmsq_f64(vd1, q01, vp10);
                float64x2_t q0  = vfmaq_f64(q00, r0, vinv), q1 = vfmaq_f64(q01, r1, vinv);
                float32x4_t f4  = vcvt_high_f32_f64(vcvt_f32_f64(q0), q1);
                vst1q_u32(dst + i, vreinterpretq_u32_f32(f4));
            } else {
                for (int j = 0; j < 4; j++) {
                    float f = (float)((double)src[i + j] / p10);
                    memcpy(dst + i + j, &f, 4);
                }
            }
        }
        for (; i < n; i++) { float f = (float)((double)src[i] / p10); memcpy(dst + i, &f, 4); }
        return;
    }
    const double p10 = P10D[scale <= 22 ? scale : 0];
    for (; i < n; i++) { float f = (float)((double)src[i] / p10); memcpy(dst + i, &f, 4); }
}

/* Fused range check + SIMD narrow packing (width 1, 2, or 4 bytes) on ARM64 NEON. */
static int emit_narrow_int_neon(const int64_t *restrict src, int64_t n, void *restrict dst,
                                int width, int64_t lo, int bits) {
    const uint64_t *u = (const uint64_t *)src;
    const uint64_t ulo = (uint64_t)lo;
    const uint64x2_t vlo = vdupq_n_u64(ulo);
    uint64x2_t acc0 = vdupq_n_u64(0), acc1 = vdupq_n_u64(0);
    uint64_t sacc = 0;
    int64_t i = 0;
    if (width == 4) {
        uint32_t *d32 = (uint32_t *)dst;
        if (bits) {
            for (; i + 8 <= n; i += 8) {
                uint64x2_t v0 = vld1q_u64(u + i + 0), v1 = vld1q_u64(u + i + 2);
                uint64x2_t v2 = vld1q_u64(u + i + 4), v3 = vld1q_u64(u + i + 6);
                acc0 = vorrq_u64(acc0, vorrq_u64(vsubq_u64(v0, vlo), vsubq_u64(v1, vlo)));
                acc1 = vorrq_u64(acc1, vorrq_u64(vsubq_u64(v2, vlo), vsubq_u64(v3, vlo)));
                vst1q_u32(d32 + i + 0, vmovn_high_u64(vmovn_u64(v0), v1));
                vst1q_u32(d32 + i + 4, vmovn_high_u64(vmovn_u64(v2), v3));
            }
        } else {
            for (; i + 8 <= n; i += 8) {
                uint64x2_t v0 = vld1q_u64(u + i + 0), v1 = vld1q_u64(u + i + 2);
                uint64x2_t v2 = vld1q_u64(u + i + 4), v3 = vld1q_u64(u + i + 6);
                vst1q_u32(d32 + i + 0, vmovn_high_u64(vmovn_u64(v0), v1));
                vst1q_u32(d32 + i + 4, vmovn_high_u64(vmovn_u64(v2), v3));
            }
        }
        for (; i < n; i++) { uint64_t v = u[i]; sacc |= v - ulo; d32[i] = (uint32_t)v; }
    } else if (width == 2) {
        uint16_t *d16 = (uint16_t *)dst;
        for (; i + 8 <= n; i += 8) {
            uint64x2_t v0 = vld1q_u64(u + i + 0), v1 = vld1q_u64(u + i + 2);
            uint64x2_t v2 = vld1q_u64(u + i + 4), v3 = vld1q_u64(u + i + 6);
            acc0 = vorrq_u64(acc0, vorrq_u64(vsubq_u64(v0, vlo), vsubq_u64(v1, vlo)));
            acc1 = vorrq_u64(acc1, vorrq_u64(vsubq_u64(v2, vlo), vsubq_u64(v3, vlo)));
            uint32x4_t w0 = vmovn_high_u64(vmovn_u64(v0), v1);
            uint32x4_t w1 = vmovn_high_u64(vmovn_u64(v2), v3);
            vst1q_u16(d16 + i, vmovn_high_u32(vmovn_u32(w0), w1));
        }
        for (; i < n; i++) { uint64_t v = u[i]; sacc |= v - ulo; d16[i] = (uint16_t)v; }
    } else {
        uint8_t *d8 = (uint8_t *)dst;
        for (; i + 16 <= n; i += 16) {
            uint64x2_t v0 = vld1q_u64(u + i + 0),  v1 = vld1q_u64(u + i + 2);
            uint64x2_t v2 = vld1q_u64(u + i + 4),  v3 = vld1q_u64(u + i + 6);
            uint64x2_t v4 = vld1q_u64(u + i + 8),  v5 = vld1q_u64(u + i + 10);
            uint64x2_t v6 = vld1q_u64(u + i + 12), v7 = vld1q_u64(u + i + 14);
            acc0 = vorrq_u64(acc0, vorrq_u64(vorrq_u64(vsubq_u64(v0, vlo), vsubq_u64(v1, vlo)),
                                             vorrq_u64(vsubq_u64(v2, vlo), vsubq_u64(v3, vlo))));
            acc1 = vorrq_u64(acc1, vorrq_u64(vorrq_u64(vsubq_u64(v4, vlo), vsubq_u64(v5, vlo)),
                                             vorrq_u64(vsubq_u64(v6, vlo), vsubq_u64(v7, vlo))));
            uint32x4_t w0 = vmovn_high_u64(vmovn_u64(v0), v1), w1 = vmovn_high_u64(vmovn_u64(v2), v3);
            uint32x4_t w2 = vmovn_high_u64(vmovn_u64(v4), v5), w3 = vmovn_high_u64(vmovn_u64(v6), v7);
            uint16x8_t h0 = vmovn_high_u32(vmovn_u32(w0), w1), h1 = vmovn_high_u32(vmovn_u32(w2), w3);
            vst1q_u8(d8 + i, vmovn_high_u16(vmovn_u16(h0), h1));
        }
        for (; i < n; i++) { uint64_t v = u[i]; sacc |= v - ulo; d8[i] = (uint8_t)v; }
    }
    if (bits) {
        uint64x2_t a = vorrq_u64(acc0, acc1);
        sacc |= vgetq_lane_u64(a, 0) | vgetq_lane_u64(a, 1);
        if (sacc >> bits) return -1;
    }
    return 0;
}
#endif

/* Direct decimal/raw float32 emit: exact (float)((double)t / 10^scale) (or f64_to_f32_bits for scale=255). */
static void emit_f32_strip(const int64_t *restrict src, int64_t n, uint8_t scale,
                           uint32_t *restrict dst, int use_nt, int do_fence) {
    if (n <= 0) return;
    if (scale == 255) {
        for (int64_t i = 0; i < n; i++) {
            double d;
            memcpy(&d, &src[i], 8);
            dst[i] = simd_f64_to_f32_bits(d);
        }
        return;
    }
#if defined(AURA_X86)
    int v = isa();
    if (v == ISA_AVX512) { emit_f32_avx512(src, n, scale, dst, use_nt, do_fence); return; }
    if (v == ISA_AVX2) { emit_f32_fma(src, n, scale, dst, use_nt, do_fence); return; }
#elif defined(AURA_ARM64)
    if (isa() == ISA_NEON) { emit_f32_neon(src, n, scale, dst); return; }
#endif
    (void)use_nt; (void)do_fence;
    if (scale == 0) {
        for (int64_t i = 0; i < n; i++) { float f = (float)(double)src[i]; memcpy(dst + i, &f, 4); }
    } else {
        double p10 = P10D[scale <= 22 ? scale : 0];
        for (int64_t i = 0; i < n; i++) { float f = (float)((double)src[i] / p10); memcpy(dst + i, &f, 4); }
    }
}

/* Fused narrow-int range validation (every row, SPEC 10) + 1/2/4-byte pack. Returns 0 on ok, -1 on range error. */
static int emit_narrow_int_strip(const int64_t *restrict src, int64_t n, void *restrict dst,
                                 int width, int64_t lo, int bits, int use_nt, int do_fence) {
    if (n <= 0) return 0;
#if defined(AURA_X86)
    int v = isa();
    if (v == ISA_AVX512) return emit_narrow_int_avx512(src, n, dst, width, lo, bits, use_nt, do_fence);
    if (v == ISA_AVX2) return emit_narrow_int_avx2(src, n, dst, width, lo, bits, use_nt, do_fence);
#elif defined(AURA_ARM64)
    if (isa() == ISA_NEON) return emit_narrow_int_neon(src, n, dst, width, lo, bits);
#endif
    (void)use_nt; (void)do_fence;
    uint64_t acc = 0, ulo = (uint64_t)lo;
    if (width == 1) {
        uint8_t *d = (uint8_t *)dst;
        for (int64_t i = 0; i < n; i++) { uint64_t x = (uint64_t)src[i]; acc |= x - ulo; d[i] = (uint8_t)x; }
    } else if (width == 2) {
        uint16_t *d = (uint16_t *)dst;
        for (int64_t i = 0; i < n; i++) { uint64_t x = (uint64_t)src[i]; acc |= x - ulo; d[i] = (uint16_t)x; }
    } else {
        uint32_t *d = (uint32_t *)dst;
        for (int64_t i = 0; i < n; i++) { uint64_t x = (uint64_t)src[i]; acc |= x - ulo; d[i] = (uint32_t)x; }
    }
    return (bits && (acc >> bits)) ? -1 : 0;
}
