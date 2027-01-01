/* rans.c: symbol coders: frequency quantization, the compact frequency table, the 32-way interleaved rANS
   (CODER_SHUF32 / CODER_IL32, scalar and SIMD decoders) and byte-wise rANS (CODER_STATIC).
   May call: util, isa.
   docs/SPEC.md: 6.4, 6.6, 6.7. Included by the unity file csrc/aura.c. */

#if defined(AURA_X86)
/* g_il_lut[m][j]: how many of the lanes before j are set in the 8-lane mask m (the rANS refill permutation) */
static uint32_t g_il_lut[256][8];
static void il_lut_init(void) {
    for (int m = 0; m < 256; m++)
        for (int j = 0; j < 8; j++)
            g_il_lut[m][j] = (uint32_t)__builtin_popcount((unsigned)m & ((1u << j) - 1));
}
#endif
/* The decoders' table entry is one 32-bit word: symbol << 2tl | (frequency - 1) << tl | (slot - cumulative), so a
   stream of table log tl has 32 - 2 tl bits for the symbol: up to 256 symbols at tl = 12, CDE_SMAX (1024) at
   tl <= 11 (docs/SPEC.md 6.6) */
static inline int il32_smax(int tl) { return 32 - 2 * tl >= 10 ? CDE_SMAX : 1 << (32 - 2 * tl); }

static inline void qf_heap_sift(uint64_t *h, int m, int j, uint64_t v) {
    for (;;) {
        int l = 2 * j + 1;
        if (l >= m) break;
        if (l + 1 < m && h[l + 1] > h[l]) l++;
        if (v >= h[l]) break;
        h[j] = h[l];
        j = l;
    }
    h[j] = v;
}

static void quantize_freqs(const uint32_t *cnt, int S, uint32_t *f, uint32_t total) {
    uint64_t N = 0;
    for (int s = 0; s < S; s++) N += cnt[s];
    if (!N) { memset(f, 0, sizeof(uint32_t) * (size_t)S); return; }
    int64_t tot = 0;
    int big = 0;
    uint32_t max_f = 0;
    for (int s = 0; s < S; s++) {
        if (!cnt[s]) { f[s] = 0; continue; }
        uint64_t q = (uint64_t)cnt[s] * total / N;
        uint32_t fv = q ? (uint32_t)q : 1u;
        f[s] = fv;
        tot += fv;
        if (fv > max_f) { max_f = fv; big = s; }
    }
    int64_t diff = (int64_t)total - tot;
    if (diff == 0) return;
    if (diff > 0) {
        f[big] += (uint32_t)diff;
        return;
    }
    /* diff < 0: fast path when the single largest symbol absorbs -diff without dropping below 1 */
    if ((int64_t)f[big] - 1 >= -diff) {
        f[big] -= (uint32_t)(-diff);
        return;
    }
    /* General case: each symbol with f[s] > 1 is reduced at most once, in descending (f[s], -s) order. */
    uint64_t heap[CDE_SMAX];
    int m = 0;
    for (int s = 0; s < S; s++) {
        if (f[s] > 1) heap[m++] = ((uint64_t)f[s] << 16) | (uint64_t)(uint16_t)(S - 1 - s);
    }
    for (int i = m / 2 - 1; i >= 0; i--) qf_heap_sift(heap, m, i, heap[i]);
    while (diff < 0 && m > 0) {
        uint64_t top = heap[0];
        m--;
        if (m > 0) qf_heap_sift(heap, m, 0, heap[m]);
        int s = (S - 1) - (int)(top & 0xFFFFu);
        int64_t take = (int64_t)f[s] - 1;
        if (take > -diff) take = -diff;
        f[s] -= (uint32_t)take;
        diff += take;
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
    uint32_t f, st, xmax;
} RansEncSym;

/* 32-way Interleaved rANS Encoder (used by both CODER_SHUF32 and CODER_IL32) */
static int enc_rans_il32(BufW *w, const uint16_t *sym, int64_t n, int S,
                         const uint8_t *ext, int nctx_in, int fixed_tl) {
    if (S < 1 || S > CDE_SMAX || (fixed_tl && S > il32_smax(fixed_tl))) return -1;
    int nct = (ext && nctx_in > 1) ? nctx_in : 1;
    int64_t n2 = (n + IL_W - 1) / IL_W * IL_W;
    size_t ns = (size_t)nct * (size_t)S;
    uint32_t cnt_stk[2048], F_row[CDE_SMAX];
    RansEncSym et_stk[2048];
    uint32_t *cnt = (ns <= 2048) ? cnt_stk : (uint32_t *)calloc(ns, sizeof(uint32_t));
    RansEncSym *et = (ns <= 2048) ? et_stk : (RansEncSym *)malloc(ns * sizeof(RansEncSym));
    if (ns <= 2048) memset(cnt_stk, 0, ns * sizeof(uint32_t));
    EncodeScratch *es_pool = tls_es_get();
    int use_pool = es_pool && !es_pool->rans_busy;
    if (use_pool) es_pool->rans_busy = 1;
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
        while (S > il32_smax(tl_cap)) tl_cap--;
    }
    int tl = fixed_tl ? fixed_tl : tl_cap;
    if (!fixed_tl) {
        aura_log2_ensure();
        int max_used = 0;
        for (int c = 0; c < nct; c++) {
            int used = 0;
            const uint32_t *cc = cnt + c * S;
            for (int s = 0; s < S; s++) used += (cc[s] != 0);
            if (used > max_used) max_used = used;
        }
        uint32_t qt[CDE_SMAX];
        double best = -1.0;
        for (int L2 = tl_cap; L2 >= IL_LMIN; L2--) {
            if (max_used > (1 << L2)) break;
            double bt = 0.0;
            for (int c = 0; c < nct; c++) {
                const uint32_t *cc = cnt + c * S;
                quantize_freqs(cc, S, qt, 1u << L2);
                for (int s = 0; s < S; s++)
                    if (cc[s]) bt += (double)cc[s] * ((double)L2 - g_log2_tab[qt[s]]);
            }
            if (best < 0.0) best = bt;
            if (bt <= best * 1.005 + 64.0) tl = L2;
            else break;
        }
    }

    const int renorm_sh = 32 - tl;
    const uint32_t tot_tl = 1u << tl;
    bw_u8(w, (uint8_t)tl);
    for (int c = 0; c < nct; c++) {
        const uint32_t *cc = cnt + c * S;
        quantize_freqs(cc, S, F_row, tot_tl);
        uint32_t acc = 0;
        RansEncSym *ec = et + c * S;
        for (int s = 0; s < S; s++) {
            uint32_t f = F_row[s];
            if (cc[s] && !f) goto out;
            ec[s].f    = f;
            ec[s].st   = acc;
            ec[s].rcp  = f ? (UINT64_MAX / (uint64_t)f) : 0ULL;
            ec[s].xmax = (f == tot_tl) ? UINT32_MAX : (f ? ((f << renorm_sh) - 1u) : 0u);
            acc += f;
        }
        write_freq_table(w, F_row, S);
    }
    if (n2 > n && !et[pad].f) goto out;

    int64_t wcap = n2 / 4 + 16;
    if (use_pool) {
        if (es_pool->rans_wb_cap < wcap) {
            int64_t ncap = wcap < 2048 ? 2048 : wcap;
            for (int k = 0; k < 4; k++) {
                uint16_t *nb = (uint16_t *)realloc(es_pool->rans_wb[k], 2 * (size_t)ncap);
                if (!nb) goto out;
                es_pool->rans_wb[k] = nb;
            }
            es_pool->rans_wb_cap = ncap;
        }
        for (int k = 0; k < 4; k++) {
            wb[k] = es_pool->rans_wb[k];
            wp[k] = wb[k] + wcap;
        }
    } else {
        for (int k = 0; k < 4; k++) {
            wb[k] = (uint16_t *)malloc(2 * (size_t)wcap);
            if (!wb[k]) goto out;
            wp[k] = wb[k] + wcap;
        }
    }

    uint32_t X[IL_W];
    for (int k = 0; k < IL_W; k++) X[k] = 1u << 16;
    for (int64_t i = n2 - 1; i >= n; i--) {
        int k = (int)(i & 31);
        const RansEncSym *es = &et[pad];
        uint32_t x = X[k];
        if (x > es->xmax) { *--wp[k >> 3] = (uint16_t)x; x >>= 16; }
        uint32_t q = (uint32_t)(((unsigned __int128)((uint64_t)x + 1ULL) * es->rcp) >> 64);
        X[k] = (q << tl) + (x - q * es->f) + es->st;
    }
    int64_t n_full = n & ~INT64_C(31);
    if (nct == 1) {
        for (int64_t i = n - 1; i >= n_full; i--) {
            int k = (int)(i & 31);
            const RansEncSym *es = &et[sym[i]];
            uint32_t x = X[k];
            if (x > es->xmax) { *--wp[k >> 3] = (uint16_t)x; x >>= 16; }
            uint32_t q = (uint32_t)(((unsigned __int128)((uint64_t)x + 1ULL) * es->rcp) >> 64);
            X[k] = (q << tl) + (x - q * es->f) + es->st;
        }
        uint16_t *p0 = wp[0], *p1 = wp[1], *p2 = wp[2], *p3 = wp[3];
        for (int64_t base = n_full - 32; base >= 0; base -= 32) {
            const uint16_t *sp = sym + base;
            for (int j = 7; j >= 0; j--) {
                {
                    const RansEncSym *es = &et[sp[24 + j]];
                    uint32_t x = X[24 + j];
                    if (x > es->xmax) { *--p3 = (uint16_t)x; x >>= 16; }
                    uint32_t q = (uint32_t)(((unsigned __int128)((uint64_t)x + 1ULL) * es->rcp) >> 64);
                    X[24 + j] = (q << tl) + (x - q * es->f) + es->st;
                }
                {
                    const RansEncSym *es = &et[sp[16 + j]];
                    uint32_t x = X[16 + j];
                    if (x > es->xmax) { *--p2 = (uint16_t)x; x >>= 16; }
                    uint32_t q = (uint32_t)(((unsigned __int128)((uint64_t)x + 1ULL) * es->rcp) >> 64);
                    X[16 + j] = (q << tl) + (x - q * es->f) + es->st;
                }
                {
                    const RansEncSym *es = &et[sp[8 + j]];
                    uint32_t x = X[8 + j];
                    if (x > es->xmax) { *--p1 = (uint16_t)x; x >>= 16; }
                    uint32_t q = (uint32_t)(((unsigned __int128)((uint64_t)x + 1ULL) * es->rcp) >> 64);
                    X[8 + j] = (q << tl) + (x - q * es->f) + es->st;
                }
                {
                    const RansEncSym *es = &et[sp[j]];
                    uint32_t x = X[j];
                    if (x > es->xmax) { *--p0 = (uint16_t)x; x >>= 16; }
                    uint32_t q = (uint32_t)(((unsigned __int128)((uint64_t)x + 1ULL) * es->rcp) >> 64);
                    X[j] = (q << tl) + (x - q * es->f) + es->st;
                }
            }
        }
        wp[0] = p0; wp[1] = p1; wp[2] = p2; wp[3] = p3;
    } else {
        for (int64_t i = n - 1; i >= n_full; i--) {
            int k = (int)(i & 31);
            const RansEncSym *es = &et[ext[i] * S + sym[i]];
            uint32_t x = X[k];
            if (x > es->xmax) { *--wp[k >> 3] = (uint16_t)x; x >>= 16; }
            uint32_t q = (uint32_t)(((unsigned __int128)((uint64_t)x + 1ULL) * es->rcp) >> 64);
            X[k] = (q << tl) + (x - q * es->f) + es->st;
        }
        uint16_t *p0 = wp[0], *p1 = wp[1], *p2 = wp[2], *p3 = wp[3];
        for (int64_t base = n_full - 32; base >= 0; base -= 32) {
            const uint16_t *sp = sym + base;
            const uint8_t  *ep = ext + base;
            for (int j = 7; j >= 0; j--) {
                {
                    const RansEncSym *es = &et[ep[24 + j] * S + sp[24 + j]];
                    uint32_t x = X[24 + j];
                    if (x > es->xmax) { *--p3 = (uint16_t)x; x >>= 16; }
                    uint32_t q = (uint32_t)(((unsigned __int128)((uint64_t)x + 1ULL) * es->rcp) >> 64);
                    X[24 + j] = (q << tl) + (x - q * es->f) + es->st;
                }
                {
                    const RansEncSym *es = &et[ep[16 + j] * S + sp[16 + j]];
                    uint32_t x = X[16 + j];
                    if (x > es->xmax) { *--p2 = (uint16_t)x; x >>= 16; }
                    uint32_t q = (uint32_t)(((unsigned __int128)((uint64_t)x + 1ULL) * es->rcp) >> 64);
                    X[16 + j] = (q << tl) + (x - q * es->f) + es->st;
                }
                {
                    const RansEncSym *es = &et[ep[8 + j] * S + sp[8 + j]];
                    uint32_t x = X[8 + j];
                    if (x > es->xmax) { *--p1 = (uint16_t)x; x >>= 16; }
                    uint32_t q = (uint32_t)(((unsigned __int128)((uint64_t)x + 1ULL) * es->rcp) >> 64);
                    X[8 + j] = (q << tl) + (x - q * es->f) + es->st;
                }
                {
                    const RansEncSym *es = &et[ep[j] * S + sp[j]];
                    uint32_t x = X[j];
                    if (x > es->xmax) { *--p0 = (uint16_t)x; x >>= 16; }
                    uint32_t q = (uint32_t)(((unsigned __int128)((uint64_t)x + 1ULL) * es->rcp) >> 64);
                    X[j] = (q << tl) + (x - q * es->f) + es->st;
                }
            }
        }
        wp[0] = p0; wp[1] = p1; wp[2] = p2; wp[3] = p3;
    }

    for (int k = 0; k < IL_W; k++) bw_u32le(w, X[k]);
    for (int k = 0; k < 4; k++) bw_uv(w, (uint64_t)((wb[k] + wcap) - wp[k]));
    for (int k = 0; k < 4; k++) {
        int64_t nw = (wb[k] + wcap) - wp[k];
        bw_bytes(w, wp[k], 2 * nw); /* x86/ARM little-endian uint16 words */
    }
    rc = w->err ? -1 : 0;
out:
    if (cnt != cnt_stk) free(cnt);
    if (et != et_stk) free(et);
    if (use_pool) {
        es_pool->rans_busy = 0;
    } else {
        for (int k = 0; k < 4; k++) free(wb[k]);
    }
    return rc;
}

#if defined(AURA_ARM64)
/* NEON 32-way rANS decoding, the counterpart of the AVX2 paths in dec_rans_shuf32_body: the 32 states live in
   8 vectors of 4 lanes; states 8v..8v+7 (vectors 2v and 2v+1) share word stream v, and consume its 16-bit words
   in lane order, exactly as the scalar loop does. */
static uint8_t g_neon_rn_idx[16][16]; /* lane mask m -> TBL byte indices that spread the next words to its lanes */
static uint8_t g_neon_rn_len[16];     /* lane mask m -> bytes consumed (2 per renormalizing lane) */
static aura_once_t g_neon_rn_once = AURA_ONCE_INIT;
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
    aura_once(&g_neon_rn_once, neon_rn_init);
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

/* Any alphabet: T[(c << tl) | slot] = symbol << 2tl | (frequency - 1) << tl | (slot - cumulative), as built by
   dec_rans_shuf32_body; NEON has no gather, so the four lookups of a vector are scalar loads. */
static int dec_rans_neon_table(int tl, const uint32_t *T, const uint8_t *ctx, int64_t n2, uint32_t *X,
                               const uint8_t **p, const uint8_t *const *pend, uint16_t *sym) {
    aura_once(&g_neon_rn_once, neon_rn_init);
    const uint32x4_t mk = vdupq_n_u32((1u << tl) - 1), one = vdupq_n_u32(1);
    const int32x4_t shr = vdupq_n_s32(-tl), shl = vdupq_n_s32(tl), shs = vdupq_n_s32(-2 * tl);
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
                vst1_u16(sym + row + 4 * h, vmovn_u32(vshlq_u32(e, shs)));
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
        wd0 = _mm256_maskz_expand_epi32((__mmask8)m0, _mm256_cvtepu16_epi32(raw0)); \
        p[s0] += 2 * __builtin_popcount(m0); \
    } else if (m0) { \
        int need0 = 2 * __builtin_popcount(m0); \
        if (pend[s0] - p[s0] < need0) return -1; \
        uint8_t tmp0[16] = {0}; \
        memcpy(tmp0, p[s0], (size_t)(pend[s0] - p[s0] < 16 ? pend[s0] - p[s0] : 16)); \
        wd0 = _mm256_maskz_expand_epi32((__mmask8)m0, _mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)tmp0))); \
        p[s0] += need0; \
    } \
    if (__builtin_expect(pend[s1] - p[s1] >= 16, 1)) { \
        __m128i raw1 = _mm_loadu_si128((const __m128i *)p[s1]); \
        wd1 = _mm256_maskz_expand_epi32((__mmask8)m1, _mm256_cvtepu16_epi32(raw1)); \
        p[s1] += 2 * __builtin_popcount(m1); \
    } else if (m1) { \
        int need1 = 2 * __builtin_popcount(m1); \
        if (pend[s1] - p[s1] < need1) return -1; \
        uint8_t tmp1[16] = {0}; \
        memcpy(tmp1, p[s1], (size_t)(pend[s1] - p[s1] < 16 ? pend[s1] - p[s1] : 16)); \
        wd1 = _mm256_maskz_expand_epi32((__mmask8)m1, _mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)tmp1))); \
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
    const __m128i sh   = _mm_cvtsi32_si128(tl), shs = _mm_cvtsi32_si128(2 * tl);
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
            _mm512_packus_epi32(_mm512_srl_epi32(e0, shs), _mm512_srl_epi32(e1, shs)));
        _mm512_storeu_si512((void *)(sym + s), sy16);

        for (int z = 0; z < 2; z++) {
            __m512i Z = z ? Z1 : Z0;
            __mmask16 m01 = _mm512_cmple_epu32_mask(Z, lo16);
            unsigned m0 = (unsigned)m01 & 0xFFu, m1 = ((unsigned)m01 >> 8) & 0xFFu;
            int s0 = 2 * z, s1 = 2 * z + 1;
            __m256i wd0 = _mm256_setzero_si256(), wd1 = _mm256_setzero_si256();
            if (__builtin_expect(pend[s0] - p[s0] >= 16, 1)) {
                wd0 = _mm256_maskz_expand_epi32((__mmask8)m0, _mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)p[s0])));
                p[s0] += 2 * __builtin_popcount(m0);
            } else if (m0) {
                int need0 = 2 * __builtin_popcount(m0);
                if (pend[s0] - p[s0] < need0) return -1;
                uint8_t tmp0[16] = {0};
                memcpy(tmp0, p[s0], (size_t)(pend[s0] - p[s0] < 16 ? pend[s0] - p[s0] : 16));
                wd0 = _mm256_maskz_expand_epi32((__mmask8)m0, _mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)tmp0)));
                p[s0] += need0;
            }
            if (__builtin_expect(pend[s1] - p[s1] >= 16, 1)) {
                wd1 = _mm256_maskz_expand_epi32((__mmask8)m1, _mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)p[s1])));
                p[s1] += 2 * __builtin_popcount(m1);
            } else if (m1) {
                int need1 = 2 * __builtin_popcount(m1);
                if (pend[s1] - p[s1] < need1) return -1;
                uint8_t tmp1[16] = {0};
                memcpy(tmp1, p[s1], (size_t)(pend[s1] - p[s1] < 16 ? pend[s1] - p[s1] : 16));
                wd1 = _mm256_maskz_expand_epi32((__mmask8)m1, _mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)tmp1)));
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

static aura_tls_t g_rans_lut_key;
static aura_once_t g_rans_lut_once = AURA_ONCE_INIT;
static void AURA_TLS_CC rans_lut_free(void *p) { free(p); }
static void rans_lut_key_init(void) { aura_tls_create(&g_rans_lut_key, rans_lut_free); }
static uint32_t *get_tls_rans_lut(void) {
    aura_once(&g_rans_lut_once, rans_lut_key_init);
    uint32_t *p = (uint32_t *)aura_tls_get(g_rans_lut_key);
    if (!p) {
        p = (uint32_t *)malloc(sizeof(uint32_t) * 65536);
        if (p) aura_tls_set(g_rans_lut_key, p);
    }
    return p;
}

#if defined(AURA_X86)
/* AVX2 32-way rANS decoder for small alphabets, without vpgatherdd: S == 2 with up to 8 contexts, S <= 16 with
   one context (or up to 8 contexts when ctx_uniform), S <= 4 with up to 4. Returns 1 if handled, 0 to fall back,
   -1 on a corrupt stream. */
static AURA_TGT_AVX2 int dec_rans_shuf32_avx2(int tl, const uint32_t *F, const uint32_t *C, int S,
                                              const uint8_t *ctx, int nct, int ctx_uniform, int64_t n2, uint32_t *X,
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

    /* Fast Path D: Multi-context S <= 16 (e.g. depth8 on deep books where most 16-row groups share one context):
       L1-resident per-context VPSHUFB tables, zero 64 KB LUT build and zero gathers. */
    if (ctx_uniform && ctx && nct > 1 && nct <= 8 && S <= 16 && tl <= 14) {
        uint8_t clo[8][16], chi[8][16], tlo[8][16], thi[8][16], flo[8][16], fhi[8][16];
        uint16_t c16[8][16], f16[8][16];
        int16_t thr7_arr[8];
        memset(clo, 0, sizeof clo); memset(chi, 0, sizeof chi);
        memset(flo, 0, sizeof flo); memset(fhi, 0, sizeof fhi);
        memset(tlo, 0xFF, sizeof tlo); memset(thi, 0x7F, sizeof thi);
        memset(c16, 0xFF, sizeof c16); memset(f16, 0, sizeof f16);
        for (int c = 0; c < nct; c++) {
            thr7_arr[c] = (8 < S) ? (int16_t)(C[c * S + 8] - 1) : 0x7FFF;
            for (int s = 0; s < S; s++) {
                uint16_t cs = (uint16_t)C[c * S + s], fq = (uint16_t)F[c * S + s];
                uint16_t th = (s + 1 < S) ? (uint16_t)(C[c * S + s + 1] - 1) : 0x7FFF;
                clo[c][s] = (uint8_t)cs; chi[c][s] = (uint8_t)(cs >> 8);
                flo[c][s] = (uint8_t)fq; fhi[c][s] = (uint8_t)(fq >> 8);
                tlo[c][s] = (uint8_t)th; thi[c][s] = (uint8_t)(th >> 8);
                c16[c][s] = cs; f16[c][s] = fq;
            }
        }
        const __m256i b_hi = _mm256_set1_epi16((short)0xFF00);
        const __m256i mk32 = _mm256_set1_epi32((int)mask), lo16 = _mm256_set1_epi32(0xffff);
        const __m128i sh = _mm_cvtsi32_si128(tl);
        const __m256i b8 = _mm256_set1_epi16(0x0808), b4 = _mm256_set1_epi16(0x0404);
        const __m256i b2 = _mm256_set1_epi16(0x0202), b1 = _mm256_set1_epi16(0x0101), b3 = _mm256_set1_epi16(0x0303);
        const __m256i m_lo = _mm256_set1_epi16(0x00FF);

        __m256i V0 = _mm256_loadu_si256((const __m256i *)(X + 0));
        __m256i V1 = _mm256_loadu_si256((const __m256i *)(X + 8));
        __m256i V2 = _mm256_loadu_si256((const __m256i *)(X + 16));
        __m256i V3 = _mm256_loadu_si256((const __m256i *)(X + 24));
        const uint8_t *p0 = p[0], *p1 = p[1], *p2 = p[2], *p3 = p[3];
        const uint8_t *pe0 = pend[0], *pe1 = pend[1], *pe2 = pend[2], *pe3 = pend[3];

#define REFILL_YMM(Vr, pp, pe) do { \
    __m256i lt_ = _mm256_cmpeq_epi32(_mm256_min_epu32((Vr), lo16), (Vr)); \
    int m_ = _mm256_movemask_ps(_mm256_castsi256_ps(lt_)); \
    if (__builtin_expect((pe) - (pp) >= 16, 1)) { \
        __m128i raw_ = _mm_loadu_si128((const __m128i *)(pp)); \
        __m256i wd_ = _mm256_permutevar8x32_epi32(_mm256_cvtepu16_epi32(raw_), _mm256_loadu_si256((const __m256i *)g_il_lut[m_])); \
        (Vr) = _mm256_blendv_epi8((Vr), _mm256_or_si256(_mm256_slli_epi32((Vr), 16), wd_), lt_); \
        (pp) += 2 * __builtin_popcount((unsigned)m_); \
    } else if (m_) { \
        int need_ = 2 * __builtin_popcount((unsigned)m_); \
        if ((pe) - (pp) < need_) return -1; \
        uint8_t tmp_[16] = {0}; \
        memcpy(tmp_, (pp), (size_t)((pe) - (pp) < 16 ? (pe) - (pp) : 16)); \
        __m256i wd_ = _mm256_permutevar8x32_epi32(_mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)tmp_)), _mm256_loadu_si256((const __m256i *)g_il_lut[m_])); \
        (Vr) = _mm256_blendv_epi8((Vr), _mm256_or_si256(_mm256_slli_epi32((Vr), 16), wd_), lt_); \
        (pp) += need_; \
    } \
} while (0)

#define HALF_STEP(Va, Vb, pa, pea, pb, peb, row_off) do { \
    const int64_t r_ = (row_off); \
    const uint8_t c0_ = ctx[r_]; \
    __m128i cv_ = _mm_loadu_si128((const __m128i *)(ctx + r_)); \
    if (__builtin_expect(_mm_movemask_epi8(_mm_cmpeq_epi8(cv_, _mm_set1_epi8((char)c0_))) == 0xFFFF, 1)) { \
        __m256i slot16_ = _mm256_permute4x64_epi64( \
            _mm256_packs_epi32(_mm256_and_si256((Va), mk32), _mm256_and_si256((Vb), mk32)), 0xD8); \
        __m256i tlo_ = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)tlo[c0_])); \
        __m256i thi_ = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)thi[c0_])); \
        __m256i idx_ = S > 8 ? _mm256_and_si256(_mm256_cmpgt_epi16(slot16_, _mm256_set1_epi16(thr7_arr[c0_])), b8) \
                             : _mm256_setzero_si256(); \
        __m256i q4_ = _mm256_or_si256(idx_, b3); \
        __m256i t4_ = _mm256_blendv_epi8(_mm256_shuffle_epi8(tlo_, q4_), _mm256_shuffle_epi8(thi_, q4_), b_hi); \
        idx_ = _mm256_or_si256(idx_, _mm256_and_si256(_mm256_cmpgt_epi16(slot16_, t4_), b4)); \
        __m256i q2_ = _mm256_or_si256(idx_, b1); \
        __m256i t2_ = _mm256_blendv_epi8(_mm256_shuffle_epi8(tlo_, q2_), _mm256_shuffle_epi8(thi_, q2_), b_hi); \
        idx_ = _mm256_or_si256(idx_, _mm256_and_si256(_mm256_cmpgt_epi16(slot16_, t2_), b2)); \
        __m256i t1_ = _mm256_blendv_epi8(_mm256_shuffle_epi8(tlo_, idx_), _mm256_shuffle_epi8(thi_, idx_), b_hi); \
        idx_ = _mm256_or_si256(idx_, _mm256_and_si256(_mm256_cmpgt_epi16(slot16_, t1_), b1)); \
        _mm256_storeu_si256((__m256i *)(sym + r_), _mm256_and_si256(idx_, m_lo)); \
        __m256i flo_ = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)flo[c0_])); \
        __m256i fhi_ = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)fhi[c0_])); \
        __m256i clo_ = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)clo[c0_])); \
        __m256i chi_ = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)chi[c0_])); \
        __m256i fq16_ = _mm256_blendv_epi8(_mm256_shuffle_epi8(flo_, idx_), _mm256_shuffle_epi8(fhi_, idx_), b_hi); \
        __m256i cm16_ = _mm256_blendv_epi8(_mm256_shuffle_epi8(clo_, idx_), _mm256_shuffle_epi8(chi_, idx_), b_hi); \
        __m256i rm16_ = _mm256_sub_epi16(slot16_, cm16_); \
        (Va) = _mm256_add_epi32(_mm256_mullo_epi32(_mm256_cvtepu16_epi32(_mm256_castsi256_si128(fq16_)), _mm256_srl_epi32((Va), sh)), \
                                _mm256_cvtepu16_epi32(_mm256_castsi256_si128(rm16_))); \
        (Vb) = _mm256_add_epi32(_mm256_mullo_epi32(_mm256_cvtepu16_epi32(_mm256_extracti128_si256(fq16_, 1)), _mm256_srl_epi32((Vb), sh)), \
                                _mm256_cvtepu16_epi32(_mm256_extracti128_si256(rm16_, 1))); \
    } else { \
        uint32_t xv_[16]; \
        _mm256_storeu_si256((__m256i *)(xv_ + 0), (Va)); \
        _mm256_storeu_si256((__m256i *)(xv_ + 8), (Vb)); \
        for (int j_ = 0; j_ < 16; j_++) { \
            uint32_t x_ = xv_[j_], sl_ = x_ & mask; \
            int c_ = ctx[r_ + j_]; \
            const uint16_t *Cc_ = c16[c_], *Fc_ = f16[c_]; \
            int sy_ = (sl_ >= Cc_[8]) ? 8 : 0; \
            sy_ += (sl_ >= Cc_[sy_ + 4]) ? 4 : 0; \
            sy_ += (sl_ >= Cc_[sy_ + 2]) ? 2 : 0; \
            sy_ += (sl_ >= Cc_[sy_ + 1]) ? 1 : 0; \
            sym[r_ + j_] = (uint16_t)sy_; \
            xv_[j_] = (uint32_t)Fc_[sy_] * (x_ >> tl) + (sl_ - (uint32_t)Cc_[sy_]); \
        } \
        (Va) = _mm256_loadu_si256((const __m256i *)(xv_ + 0)); \
        (Vb) = _mm256_loadu_si256((const __m256i *)(xv_ + 8)); \
    } \
    REFILL_YMM((Va), (pa), (pea)); \
    REFILL_YMM((Vb), (pb), (peb)); \
} while (0)

        for (int64_t s = 0; s < n2; s += IL_W) {
            HALF_STEP(V0, V1, p0, pe0, p1, pe1, s);
            HALF_STEP(V2, V3, p2, pe2, p3, pe3, s + 16);
        }
#undef HALF_STEP
#undef REFILL_YMM
        _mm256_storeu_si256((__m256i *)(X + 0), V0);
        _mm256_storeu_si256((__m256i *)(X + 8), V1);
        _mm256_storeu_si256((__m256i *)(X + 16), V2);
        _mm256_storeu_si256((__m256i *)(X + 24), V3);
        p[0] = p0; p[1] = p1; p[2] = p2; p[3] = p3;
        return 1;
    }
    return 0;
}

/* AVX2 32-way rANS decoder over a full table T (symbol << 2tl | (freq - 1) << tl | offset): 0, or -1 on a
   corrupt stream. Keeps all 4 state vectors and stream pointers in registers and uses scalar table loads instead
   of slow microcoded vpgatherdd. */
static AURA_TGT_AVX2 int dec_rans_lut_avx2(int tl, const uint32_t *T, const uint8_t *ctx, int64_t n2, uint32_t *X,
                                           const uint8_t **p, const uint8_t *const *pend, uint16_t *sym) {
    const uint32_t mask = (1u << tl) - 1;
    __m256i V0 = _mm256_loadu_si256((const __m256i *)(X + 0));
    __m256i V1 = _mm256_loadu_si256((const __m256i *)(X + 8));
    __m256i V2 = _mm256_loadu_si256((const __m256i *)(X + 16));
    __m256i V3 = _mm256_loadu_si256((const __m256i *)(X + 24));
    const uint8_t *p0 = p[0], *p1 = p[1], *p2 = p[2], *p3 = p[3];
    const uint8_t *pe0 = pend[0], *pe1 = pend[1], *pe2 = pend[2], *pe3 = pend[3];
    const __m256i mk_ = _mm256_set1_epi32((int)mask), one = _mm256_set1_epi32(1), lo16 = _mm256_set1_epi32(0xffff);
    const __m128i sh = _mm_cvtsi32_si128(tl), shs = _mm_cvtsi32_si128(2 * tl);

#define LUT_STEP(Vr, pp, pe, row_off, USE_CTX) do { \
    const int64_t row_ = (row_off); \
    __m256i idx_v = _mm256_and_si256((Vr), mk_); \
    if (USE_CTX) { \
        __m256i cv = _mm256_cvtepu8_epi32(_mm_loadl_epi64((const __m128i *)(ctx + row_))); \
        idx_v = _mm256_or_si256(idx_v, _mm256_sll_epi32(cv, sh)); \
    } \
    __m256i e_ = _mm256_i32gather_epi32((const int *)T, idx_v, 4); \
    __m256i fq_ = _mm256_add_epi32(_mm256_and_si256(_mm256_srl_epi32(e_, sh), mk_), one); \
    (Vr) = _mm256_add_epi32(_mm256_mullo_epi32(fq_, _mm256_srl_epi32((Vr), sh)), _mm256_and_si256(e_, mk_)); \
    __m256i sy_ = _mm256_srl_epi32(e_, shs); \
    _mm_storeu_si128((__m128i *)(sym + row_), _mm_packus_epi32(_mm256_castsi256_si128(sy_), _mm256_extracti128_si256(sy_, 1))); \
    __m256i lt_ = _mm256_cmpeq_epi32(_mm256_min_epu32((Vr), lo16), (Vr)); \
    int m_ = _mm256_movemask_ps(_mm256_castsi256_ps(lt_)); \
    if (__builtin_expect((pe) - (pp) >= 16, 1)) { \
        __m128i raw_ = _mm_loadu_si128((const __m128i *)(pp)); \
        __m256i wd_ = _mm256_permutevar8x32_epi32(_mm256_cvtepu16_epi32(raw_), _mm256_loadu_si256((const __m256i *)g_il_lut[m_])); \
        (Vr) = _mm256_blendv_epi8((Vr), _mm256_or_si256(_mm256_slli_epi32((Vr), 16), wd_), lt_); \
        (pp) += 2 * __builtin_popcount((unsigned)m_); \
    } else if (m_) { \
        int need_ = 2 * __builtin_popcount((unsigned)m_); \
        if ((pe) - (pp) < need_) return -1; \
        uint8_t tmp_[16] = {0}; \
        memcpy(tmp_, (pp), (size_t)((pe) - (pp) < 16 ? (pe) - (pp) : 16)); \
        __m256i wd_ = _mm256_permutevar8x32_epi32(_mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)tmp_)), _mm256_loadu_si256((const __m256i *)g_il_lut[m_])); \
        (Vr) = _mm256_blendv_epi8((Vr), _mm256_or_si256(_mm256_slli_epi32((Vr), 16), wd_), lt_); \
        (pp) += need_; \
    } \
} while (0)

    if (ctx) {
        for (int64_t s = 0; s < n2; s += IL_W) {
            LUT_STEP(V0, p0, pe0, s + 0,  1);
            LUT_STEP(V1, p1, pe1, s + 8,  1);
            LUT_STEP(V2, p2, pe2, s + 16, 1);
            LUT_STEP(V3, p3, pe3, s + 24, 1);
        }
    } else {
        for (int64_t s = 0; s < n2; s += IL_W) {
            LUT_STEP(V0, p0, pe0, s + 0,  0);
            LUT_STEP(V1, p1, pe1, s + 8,  0);
            LUT_STEP(V2, p2, pe2, s + 16, 0);
            LUT_STEP(V3, p3, pe3, s + 24, 0);
        }
    }
#undef LUT_STEP
    _mm256_storeu_si256((__m256i *)(X + 0), V0);
    _mm256_storeu_si256((__m256i *)(X + 8), V1);
    _mm256_storeu_si256((__m256i *)(X + 16), V2);
    _mm256_storeu_si256((__m256i *)(X + 24), V3);
    p[0] = p0; p[1] = p1; p[2] = p2; p[3] = p3;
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
                sym[row] = (uint16_t)(e >> (2 * tl));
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
   Zero vpgatherdd! Decodes symbols 0..S-1 across 32 interleaved states in registers.
   Rows 0 .. n2 - 1 (a multiple of 32) with contexts ctx into sym, then, when tsym is not NULL, one more group of
   32 rows with contexts tctx into tsym (the padded last group of a stream): the general path builds its table
   once for both. */
static int dec_rans_shuf32_body(int tl, const uint32_t *F, const uint32_t *C, int S,
                                const uint8_t *ctx, int nct, int64_t n2, uint32_t *X,
                                const uint8_t **p, const uint8_t *const *pend, uint16_t *sym,
                                const uint8_t *tctx, uint16_t *tsym) {
    int v = isa();
#if defined(AURA_X86)
    if (v == ISA_AVX512) {
        int r512 = n2 > 0 ? dec_rans_shuf32_avx512(tl, F, C, S, ctx, nct, n2, X, p, pend, sym) : 1;
        if (r512 > 0 && tsym) r512 = dec_rans_shuf32_avx512(tl, F, C, S, tctx, nct, IL_W, X, p, pend, tsym);
        if (r512 != 0) return r512 > 0 ? 0 : -1;
    }
    if (v >= ISA_AVX2) {
        int ctx_unif = 0;
        if (ctx && nct > 1 && nct <= 8 && S <= 16 && tl <= 14 && n2 >= 256) {
            int hits = 0;
            int64_t step = (n2 / 16) & ~15LL;
            if (step < 16) step = 16;
            for (int64_t pos = 0, k = 0; k < 16 && pos + 16 <= n2; k++, pos += step) {
                uint8_t c0 = ctx[pos];
                int eq = 1;
                for (int j = 1; j < 16; j++) eq &= (ctx[pos + j] == c0);
                hits += eq;
            }
            ctx_unif = hits >= 13;
        }
        int r2 = n2 > 0 ? dec_rans_shuf32_avx2(tl, F, C, S, ctx, nct, ctx_unif, n2, X, p, pend, sym) : 1;
        if (r2 > 0 && tsym) r2 = dec_rans_shuf32_avx2(tl, F, C, S, tctx, nct, ctx_unif, IL_W, X, p, pend, tsym);
        if (r2 != 0) return r2 > 0 ? 0 : -1;
    }
#elif defined(AURA_ARM64)
    if (v == ISA_NEON && ((S == 2 && nct <= 8) || (tl <= 14 && ((nct == 1 && S <= 16) || (nct <= 4 && S <= 4))))) {
        int rn = n2 > 0 ? dec_rans_neon_small(tl, F, C, S, ctx, nct, n2, X, p, pend, sym) : 0;
        if (rn == 0 && tsym) rn = dec_rans_neon_small(tl, F, C, S, tctx, nct, IL_W, X, p, pend, tsym);
        return rn;
    }
#endif

    /* General L1/L2 table path (per-thread cached heap buffer when <= 256 KB for zero per-block malloc/mmap!) */
    size_t t_entries = (size_t)nct << tl;
    uint32_t *tls_lut = (t_entries <= 65536) ? get_tls_rans_lut() : NULL;
    uint32_t *T = tls_lut ? tls_lut : (uint32_t *)malloc(sizeof(uint32_t) * t_entries);
    if (!T) return -1;
    for (int c = 0; c < nct; c++) {
        uint32_t *Tc = T + ((size_t)c << tl);
        for (int s = 0; s < S; s++) {
            uint32_t fs = F[c * S + s];
            if (!fs) continue;
            uint32_t cs = C[c * S + s];
            uint32_t base = ((uint32_t)s << (2 * tl)) | ((fs - 1) << tl);
            for (uint32_t k = 0; k < fs; k++) Tc[cs + k] = base | k;
        }
    }

    int rc = 0;
    for (int part = 0; part < 2 && rc == 0; part++) {
        const uint8_t *c = part ? tctx : ctx;
        int64_t rows = part ? (tsym ? IL_W : 0) : n2;
        uint16_t *out = part ? tsym : sym;
        if (rows == 0) continue;
#if defined(AURA_X86)
        if (v == ISA_AVX512) rc = dec_rans_lut_avx512(tl, T, c, rows, X, p, pend, out);
        else if (v >= ISA_AVX2) rc = dec_rans_lut_avx2(tl, T, c, rows, X, p, pend, out);
        else
#elif defined(AURA_ARM64)
        if (v == ISA_NEON) rc = dec_rans_neon_table(tl, T, c, rows, X, p, pend, out);
        else
#endif
            rc = dec_rans_lut_scalar(tl, T, c, rows, X, p, pend, out);
    }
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
    if (r->err || tl < IL_LMIN || tl > IL_LMAX || S < 1 || S > il32_smax(tl)) return -1;
    int nct = (ext && nctx_in > 1) ? nctx_in : 1;
    if (nct > 64) return -1;
    uint32_t F_stk[2048], C_stk[2048];
    uint32_t *F = ((size_t)nct * (size_t)S <= 2048) ? F_stk : (uint32_t *)malloc((size_t)nct * (size_t)S * sizeof(uint32_t));
    uint32_t *C = ((size_t)nct * (size_t)S <= 2048) ? C_stk : (uint32_t *)malloc((size_t)nct * (size_t)S * sizeof(uint32_t));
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
    uint8_t cpad[IL_W] = {0};
    uint16_t spad[IL_W];
    if (nct > 1 && n2 > full) memcpy(cpad, ext + full, (size_t)(n - full));
    if (n2 > 0)
        rc = dec_rans_shuf32_body(tl, F, C, S, nct > 1 ? ext : NULL, nct, full, X, p, pend, sym,
                                  nct > 1 ? cpad : NULL, n2 > full ? spad : NULL);
    if (rc == 0 && n2 > full) memcpy(sym + full, spad, sizeof(uint16_t) * (size_t)(n - full));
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
    EncodeScratch *es_pool = tls_es_get();
    int use_pool = es_pool && !es_pool->rans_busy;
    uint8_t *buf = NULL;
    if (use_pool) {
        es_pool->rans_busy = 1;
        if (es_pool->rans_sbuf_cap < cap) {
            int64_t ncap = cap < 4096 ? 4096 : cap;
            uint8_t *nb = (uint8_t *)realloc(es_pool->rans_sbuf, (size_t)ncap);
            if (!nb) { es_pool->rans_busy = 0; return -1; }
            es_pool->rans_sbuf = nb;
            es_pool->rans_sbuf_cap = ncap;
        }
        buf = es_pool->rans_sbuf;
    } else {
        buf = (uint8_t *)malloc((size_t)cap);
        if (!buf) return -1;
    }
    for (int64_t i = 0; i < n; i++) cnt[sym[i]]++;
    quantize_freqs(cnt, S, F, STATIC_TOT);
    uint32_t acc = 0;
    for (int s = 0; s < S; s++) {
        uint32_t f = F[s];
        et[s].f    = f;
        et[s].st   = acc;
        et[s].rcp  = f ? (UINT64_MAX / (uint64_t)f) : 0ULL;
        et[s].xmax = ((1u << (23 - STATIC_L)) << 8) * f;
        acc += f;
    }
    write_freq_table(w, F, S);

    uint32_t x = 1u << 23;
    uint8_t *p = buf + cap;
    for (int64_t i = n - 1; i >= 0; i--) {
        const RansEncSym *es = &et[sym[i]];
        uint32_t xmax = es->xmax;
        while (x >= xmax) { *--p = (uint8_t)x; x >>= 8; }
        uint32_t q = (uint32_t)(((unsigned __int128)((uint64_t)x + 1ULL) * es->rcp) >> 64);
        x = (q << STATIC_L) + (x - q * es->f) + es->st;
    }
    p -= 4;
    p[0] = (uint8_t)x; p[1] = (uint8_t)(x >> 8); p[2] = (uint8_t)(x >> 16); p[3] = (uint8_t)(x >> 24);
    int64_t blen = (buf + cap) - p;
    bw_uv(w, (uint64_t)blen);
    bw_bytes(w, p, blen);
    if (use_pool) es_pool->rans_busy = 0;
    else free(buf);
    return w->err ? -1 : 0;
}

static int dec_rans_static(BufR *r, uint16_t *sym, int64_t n, int S) {
    if (S < 1 || S > CDE_SMAX) return -1;
    uint32_t F[CDE_SMAX], C[CDE_SMAX];
    if (read_freq_table(r, F, C, S, STATIC_TOT) <= 0) return -1;
    uint64_t blen = br_uv(r);
    if (r->err || blen < 4 || blen > (uint64_t)(r->end - r->p)) return -1;

    /* Compact active symbols (F[s] > 0) so zero-frequency gaps never cause an O(N * S) scan cliff */
    uint16_t act_sym[CDE_SMAX];
    uint32_t act_f[CDE_SMAX], act_c[CDE_SMAX + 1];
    int m = 0;
    for (int s = 0; s < S; s++) {
        if (!F[s]) continue;
        act_sym[m] = (uint16_t)s;
        act_f[m]   = F[s];
        act_c[m]   = C[s];
        m++;
    }
    act_c[m] = STATIC_TOT;

    const uint8_t *p = r->p, *end = r->p + blen;
    r->p = end;
    uint32_t x = rd32le(p);
    p += 4;

    if (n < 64) {
        for (int64_t i = 0; i < n; i++) {
            uint32_t slot = x & (STATIC_TOT - 1);
            int lo = 0, hi = m;
            while (lo + 1 < hi) {
                int mid = (lo + hi) >> 1;
                if (act_c[mid] <= slot) lo = mid;
                else hi = mid;
            }
            x = act_f[lo] * (x >> STATIC_L) + slot - act_c[lo];
            while (x < (1u << 23)) {
                if (p >= end) return -1;
                x = (x << 8) | *p++;
            }
            sym[i] = act_sym[lo];
        }
        return (p == end && x == (1u << 23)) ? 0 : -1;
    }

    if (n >= 4096) {
        uint16_t *lut = (uint16_t *)get_tls_rans_lut();
        if (lut) {
            for (int k = 0; k < m; k++) {
                uint16_t sk = act_sym[k];
                uint32_t c0 = act_c[k], c1 = act_c[k + 1];
                for (uint32_t t = c0; t < c1; t++) lut[t] = sk;
            }
            for (int64_t i = 0; i < n; i++) {
                uint32_t slot = x & (STATIC_TOT - 1);
                int s = lut[slot];
                x = F[s] * (x >> STATIC_L) + slot - C[s];
                while (x < (1u << 23)) {
                    if (p >= end) return -1;
                    x = (x << 8) | *p++;
                }
                sym[i] = (uint16_t)s;
            }
            return (p == end && x == (1u << 23)) ? 0 : -1;
        }
    }

    /* Medium streams (64 <= n < 4096, or TLS fallback): 1024-entry bucket lookup over active symbols only */
    uint16_t bkt[1024];
    int cur = 0;
    for (uint32_t b = 0; b < 1024; b++) {
        uint32_t sl = b << 5;
        while (cur + 1 < m && act_c[cur + 1] <= sl) cur++;
        bkt[b] = (uint16_t)cur;
    }
    for (int64_t i = 0; i < n; i++) {
        uint32_t slot = x & (STATIC_TOT - 1);
        int k = bkt[slot >> 5];
        while (act_c[k + 1] <= slot) k++;
        x = act_f[k] * (x >> STATIC_L) + slot - act_c[k];
        while (x < (1u << 23)) {
            if (p >= end) return -1;
            x = (x << 8) | *p++;
        }
        sym[i] = act_sym[k];
    }
    return (p == end && x == (1u << 23)) ? 0 : -1;
}
