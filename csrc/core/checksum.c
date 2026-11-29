/* checksum.c: CRC-32 (zlib polynomial): table code, PCLMUL folding on x86-64, the CRC32 and PMULL instructions
   on AArch64.
   May call: util, isa.
   docs/SPEC.md: 2.4. Included by the unity file csrc/aura.c. */

static uint32_t g_crc_tab[8][256];
static pthread_once_t g_crc_once = PTHREAD_ONCE_INIT;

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
