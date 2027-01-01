/* isa.c: instruction-set dispatch: picks the variant once (isa_init, AURA_ISA), reports it (aura_simd,
   aura_isa_list), and the BMI2 bit scatter / gather used by L_BYTES16.
   May call: rans (il_lut_init, its lookup table).
   docs/SPEC.md: 11.3. Included by the unity file csrc/aura.c. */

static const char *const g_isa_names[ISA_COUNT] = {"scalar", "avx2", "avx512", "neon"};
static int g_isa = ISA_SCALAR;  /* the variant the kernels run */
static int g_isa_avail = 1;     /* bit v: variant v runs on this CPU and build */
static int g_isa_bad = 0;       /* AURA_ISA names no available variant: every open fails with AURA_ERR_ISA */
static aura_once_t g_isa_once = AURA_ONCE_INIT;

#if defined(AURA_X86) && defined(_WIN32)
static void aura_x86_cpuid(uint32_t leaf, uint32_t subleaf, uint32_t out[4]) {
    __asm__ volatile("cpuid"
                     : "=a"(out[0]), "=b"(out[1]), "=c"(out[2]), "=d"(out[3])
                     : "a"(leaf), "c"(subleaf));
}
static uint64_t aura_x86_xgetbv0(void) {
    uint32_t lo = 0, hi = 0;
    __asm__ volatile(".byte 0x0f, 0x01, 0xd0" : "=a"(lo), "=d"(hi) : "c"(0));
    return ((uint64_t)hi << 32) | lo;
}
#endif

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
#if defined(_WIN32)
    int avx2 = 0, avx512 = 0;
    uint32_t r[4] = {0};
    aura_x86_cpuid(0, 0, r);
    if (r[0] >= 7) {
        aura_x86_cpuid(1, 0, r);
        int osxsave = (r[2] >> 27) & 1;
        int sse41   = (r[2] >> 19) & 1;
        int pclmul  = (r[2] >> 1)  & 1;
        int popcnt  = (r[2] >> 23) & 1;
        int fma     = (r[2] >> 12) & 1;
        int avx     = (r[2] >> 28) & 1;
        if (osxsave && avx) {
            uint64_t xcr0 = aura_x86_xgetbv0();
            int os_avx    = (xcr0 & 0x6u) == 0x6u;
            int os_avx512 = os_avx && ((xcr0 & 0xE0u) == 0xE0u);
            aura_x86_cpuid(7, 0, r);
            int bmi1 = (r[1] >> 3)  & 1;
            int has_avx2 = (r[1] >> 5) & 1;
            int bmi2 = (r[1] >> 8)  & 1;
            int f512 = (r[1] >> 16) & 1;
            int dq   = (r[1] >> 17) & 1;
            int bw   = (r[1] >> 30) & 1;
            int vl   = (r[1] >> 31) & 1;
            int vbmi = (r[2] >> 1)  & 1;
            avx2   = os_avx && sse41 && pclmul && popcnt && fma && bmi1 && has_avx2 && bmi2;
            avx512 = avx2 && os_avx512 && f512 && bw && dq && vl && vbmi;
        }
    }
#else
    __builtin_cpu_init();
    int avx2 = __builtin_cpu_supports("avx2") && __builtin_cpu_supports("bmi") && __builtin_cpu_supports("bmi2") &&
               __builtin_cpu_supports("popcnt") && __builtin_cpu_supports("pclmul") &&
               __builtin_cpu_supports("sse4.1") && __builtin_cpu_supports("fma");
    int avx512 = avx2 && __builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512bw") &&
                 __builtin_cpu_supports("avx512dq") && __builtin_cpu_supports("avx512vl") &&
                 __builtin_cpu_supports("avx512vbmi");
#endif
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
#elif defined(_WIN32)
    int crc = IsProcessorFeaturePresent(31) != 0;   /* PF_ARM_V8_CRC32_INSTRUCTIONS_AVAILABLE */
    int pmull = IsProcessorFeaturePresent(30) != 0; /* PF_ARM_V8_CRYPTO_INSTRUCTIONS_AVAILABLE */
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
    aura_once(&g_isa_once, isa_init);
    return g_isa;
}

/* AURA_ERR_ISA when AURA_ISA asks for a variant that is not there, else AURA_OK (checked by every open) */
static int isa_check(void) {
    isa();
    return g_isa_bad ? AURA_ERR_ISA : AURA_OK;
}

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

/* L_BYTES16: Fixed 16-byte shared-bitmask packer */
/* Bit scatter / gather of the 16-byte lanes: BMI2 PDEP / PEXT in the x86 SIMD variants, else one bit at a time */
#if defined(AURA_X86)
static AURA_TGT_AVX2_PASS uint64_t pdep_bmi2(uint64_t a, uint64_t m) { return _pdep_u64(a, m); }
static AURA_TGT_AVX2_PASS uint64_t pext_bmi2(uint64_t a, uint64_t m) { return _pext_u64(a, m); }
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
