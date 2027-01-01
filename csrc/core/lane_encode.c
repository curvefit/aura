/* lane_encode.c: lane encoder: chooses and writes a lane's mode (L_EMPTY, L_CONST, L_SPARSE, L_BYTES16,
   L_RAW64, L_CDE with its escape classes, L_RLE, L_SPLIT).
   May call: util, isa, rans.
   docs/SPEC.md: 6.1-6.3, 6.5, 6.8-6.10. Included by the unity file csrc/aura.c. */

/* Escape class with 2 sub-MSB mantissa bits (CF_SUB2) and optional 10^e (CF_DECIMAL):
   Class u16 layout:
     bits 0..6  : bl (0..64)
     bit  7     : sign (0=pos, 1=neg; always 0 when CF_UNSIGNED)
     bits 8..9  : mant2 (0..3, sub-MSB bits for bl >= 2)
     bits 10..14: dec_exp e (0..18)
   Total possible classes = 19 * 1024 = 19456 < 20480! */
#define MAX_ECLS 20480

/* dec[z] is the exponent of a value with z trailing decimal zeros, at most z; NULL: always 0 */
static const uint8_t DEC_EXP_ALL[19] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18};

static inline uint16_t cde_class(int64_t x, int is_unsigned, const uint8_t *dec, uint64_t *out_raw, int *out_nbits) {
    uint64_t u = is_unsigned ? (uint64_t)x : uabs64(x);
    int sgn = is_unsigned ? 0 : (x < 0 ? 1 : 0);
    int e = 0;
    if (dec && u > 0) {
        int z = 0;
        if ((u & 1ULL) == 0) {
            /* Granlund-Montgomery exact divisibility by 10: rotr64(u, 1) * 5^-1 mod 2^64 <= floor((2^64-1)/10) */
            while (z < 18) {
                uint64_t q = ((u >> 1) | (u << 63)) * 0xcccccccccccccccdULL;
                if (q > 0x1999999999999999ULL) break;
                u = q;
                z++;
            }
        }
        e = dec[z];
        if (e != z) u *= P10U[z - e];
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

/* Classify the m values of c with the exponents dec -> the estimated bits of their classes, the class and frequency
   tables (of nc contexts) and raw bits. cnt: MAX_ECLS zeros, and again on return. *E: the number of classes */
static double cde_classify(DictCand *c, int64_t m, int is_unsigned, const uint8_t *dec, int nc, uint32_t *cnt, int *E) {
    aura_log2_ensure();
    int64_t raw = 0, rows = 0;
    double h = 0.0;
    int ne = 0;
    for (int64_t j = 0; j < m; j++) {
        uint64_t rb; int nb;
        c[j].cls = cde_class(c[j].x, is_unsigned, dec, &rb, &nb);
        c[j].nbits = (uint8_t)nb;
        cnt[c[j].cls] += c[j].cnt;
        raw += (int64_t)nb * c[j].cnt;
        rows += c[j].cnt;
    }
    for (int64_t j = 0; j < m; j++) {
        const uint32_t k = cnt[c[j].cls];
        if (!k) continue;
        h += (double)k * aura_log2_u32(k);
        cnt[c[j].cls] = 0;
        ne++;
    }
    *E = ne;
    return (double)raw + (rows ? (double)rows * log2((double)rows) - h : 0.0) + (16.0 + 10.0 * nc) * ne;
}

/* The decimal exponents of a lane's distinct values c (m of them): all, fewer or none (dec all 0 on return). Values of
   many different numbers of trailing zeros, and of many sizes, make more classes than fit. A value can take any
   exponent up to its zeros, so the exponents that save the least go first: the values of e take the next lower one
   kept, at log2(10) raw bits a zero and row, until the classes fit. By estimate the smallest is taken of no exponents,
   those that fit CDE_DEC_MAX classes and, when it saves 3%, those that fit CDE_DEC_WIDE. c is classified by dec on
   return. -1: out of memory */
#define CDE_DEC_CLS  192 /* a lane of more classes than this with all exponents has them chosen */
#define CDE_DEC_MAX  240 /* the classes then: with the special codes and copies one table of 256 symbols */
#define CDE_DEC_WIDE 496 /* or a table of more symbols, which is slower to read */
static int cde_choose_exps(DictCand *c, int64_t m, int is_unsigned, int nc, uint8_t *dec) {
    uint32_t *cnt = (uint32_t *)calloc(MAX_ECLS, sizeof(uint32_t));
    uint8_t *seen = (uint8_t *)malloc(MAX_ECLS);
    if (!cnt || !seen) { free(cnt); free(seen); return -1; }
    int kept = 19, E;
    uint8_t cur[19], wide[19];
    memcpy(cur, DEC_EXP_ALL, 19);
    double bits = cde_classify(c, m, is_unsigned, cur, nc, cnt, &E), wide_bits = 0.0;
    for (;;) {
        if (E <= CDE_DEC_WIDE && wide_bits == 0.0) { wide_bits = bits; memcpy(wide, cur, 19); }
        if (E <= CDE_DEC_MAX || kept == 1) break;
        const int fit = wide_bits == 0.0 ? CDE_DEC_WIDE : CDE_DEC_MAX;
        int64_t rows[19] = {0};
        int ncls[19] = {0};
        memset(seen, 0, MAX_ECLS);
        for (int64_t j = 0; j < m; j++) {
            const int e = c[j].cls >> 10;
            rows[e] += c[j].cnt;
            if (!seen[c[j].cls]) { seen[c[j].cls] = 1; ncls[e]++; }
        }
        do {
            int64_t least = INT64_MAX;
            int at = 0, to = 0;
            for (int e = 1, p = 0; e < 19; e++) {
                if (cur[e] != e) continue;
                const int64_t cost = rows[e] * (e - p);
                if (cost < least) { least = cost; at = e; to = p; }
                p = e;
            }
            for (int z = at; z < 19 && cur[z] == at; z++) cur[z] = (uint8_t)to;
            rows[to] += rows[at];
            E -= ncls[at];
            kept--;
        } while (E > fit && kept > 1);
        bits = cde_classify(c, m, is_unsigned, cur, nc, cnt, &E);
    }
    memset(dec, 0, 19);
    double best = cde_classify(c, m, is_unsigned, NULL, nc, cnt, &E);
    if (kept > 1 && bits < best) { best = bits; memcpy(dec, cur, 19); }
    if (wide_bits != 0.0 && wide_bits < 0.97 * best) memcpy(dec, wide, 19);
    if (dec[18] != 0) cde_classify(c, m, is_unsigned, dec, nc, cnt, &E);
    free(cnt); free(seen);
    return 0;
}

/* Dictionary order: the count down, then the value up */
static inline int cand_before(const DictCand *p, const DictCand *q) {
    return p->cnt != q->cnt ? p->cnt > q->cnt : p->x < q->x;
}

/* The first k of c[0..U) in dictionary order at the front, sorted; the others behind them in any order. A lane's
   dictionary holds at most 128 values, so sorting every distinct value of a lane (most of a block's rows, for a
   column of prices or sizes) was most of the coder's time: the k best are kept in a heap whose root is the last
   of them, a value enters only when it comes before that root, and the heap is then sorted in place. */
static inline void cand_sift(DictCand *c, int k, int j, DictCand v) {
    for (;;) {
        int l = 2 * j + 1;
        if (l >= k) break;
        if (l + 1 < k && cand_before(&c[l], &c[l + 1])) l++;
        if (!cand_before(&v, &c[l])) break;
        c[j] = c[l];
        j = l;
    }
    c[j] = v;
}

static void cand_select(DictCand *c, int64_t U, int k) {
    if (k > U) k = (int)U;
    for (int i = k / 2 - 1; i >= 0; i--) cand_sift(c, k, i, c[i]);
    for (int64_t m = k; m < U && k > 0; m++) {
        if (!cand_before(&c[m], &c[0])) continue;
        DictCand v = c[m];
        c[m] = c[0];
        cand_sift(c, k, 0, v);
    }
    for (int e = k - 1; e > 0; e--) { /* the last of the heap moves behind it */
        DictCand v = c[e];
        c[e] = c[0];
        cand_sift(c, e, 0, v);
    }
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

/* Encode an integer/special lane into length-prefixed block bytes.
   - vals[0..n): residual values (ignored when spec[i] != 0)
   - spec[0..n): NULL if no special sentinels; else 0 = normal, 1..n_spec = special code 0..n_spec-1
   - ext[0..n): optional structural context 0..nctx-1 */
/* level: LANE_TOP may also try the modes made of sub-lanes (L_RLE, L_SPLIT), LANE_SUB writes modes 0..5 only (a
   sub-lane, so hostile files cannot nest lanes), LANE_CDE skips straight to L_CDE (the constant and sparse
   checks already failed). */
enum { LANE_TOP = 0, LANE_SUB = 1, LANE_CDE = 2 };

/* Symbols of an alphabet wider than 256 (docs/SPEC.md 6.4): either coder may hold them. Both are written and
   the smaller is kept (CODER_IL32 on a tie: it decodes about five times faster and takes the lane's contexts).
   The coder byte and the stream go to lw; -1 when neither could be written (lw->err set when out of memory). */
/* The single-stream coder decodes 25.6 more instructions per item than the 32-way coder (measured on x86-64, AVX2
   pass: t08's three lanes of more than 256 symbols, 171,509 items, whole read 292.2 -> 255.2 instructions per row
   when they are coded 32 ways, for 732 bytes more). It is chosen only where it saves more than that work is worth at
   the writer's rate (work_rate, internal.h). */
#define CODER_STATIC_EXTRA_INS 25.6

static int enc_syms_wide(BufW *lw, const uint16_t *sym, int64_t n, int S, const uint8_t *ext, int nct, int profile) {
    BufW a = {0}, b = {0};
    int ra = enc_rans_il32(&a, sym, n, S, ext, nct, 0);
    double work_bytes = work_rate(profile) * CODER_STATIC_EXTRA_INS * (double)n / 8.0;
    if (ra == 0 && S <= CDE_SMAX && n > 0) {
        /* Sound lower bound on enc_rans_static output length:
           header >= (nz*2+1 < S ? 2+2*nz : 1+S), blen >= (H_exact - n*log2(257/256))/8 + 3, plus >= 1 byte uv(blen).
           If a.len <= b_lb + work_bytes, CODER_IL32 is guaranteed to win without running enc_rans_static. */
        aura_log2_ensure();
        uint32_t cnt[CDE_SMAX] = {0};
        for (int64_t i = 0; i < n; i++) cnt[sym[i]]++;
        int nz = 0;
        double hsum = 0.0;
        for (int s = 0; s < S; s++) {
            uint32_t k = cnt[s];
            if (k) {
                nz++;
                hsum += (double)k * aura_log2_u32(k);
            }
        }
        int64_t hdr_min = (nz * 2 + 1 < S) ? (2 + 2 * (int64_t)nz) : (1 + (int64_t)S);
        double h_exact = (double)n * log2((double)n) - hsum;
        double b_lb = (double)hdr_min + 3.0 + (h_exact - 0.006 * (double)n) / 8.0;
        if ((double)a.len <= b_lb + work_bytes) {
            bw_u8(lw, CODER_IL32);
            bw_bytes(lw, a.data, a.len);
            free(a.data);
            return 0;
        }
    }
    int rb = enc_rans_static(&b, sym, n, S);
    int rc = 0;
    if (ra == 0 && (rb < 0 || (double)a.len <= (double)b.len + work_bytes)) { bw_u8(lw, CODER_IL32); bw_bytes(lw, a.data, a.len); }
    else if (rb == 0) { bw_u8(lw, CODER_STATIC); bw_bytes(lw, b.data, b.len); }
    else {
        if (a.err || b.err) lw->err = a.err ? a.err : b.err;
        rc = -1;
    }
    free(a.data);
    free(b.data);
    return rc;
}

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
                           const ColumnHint *in_hint, ColumnHint *out_hint) {
    return enc_lane_base(out_w, vals, spec, n_spec, ext, nctx, n, allow_copy, profile, LANE_TOP, in_hint, out_hint);
}

static int enc_lane_base(BufW *out_w, const int64_t *vals, const uint8_t *spec, int n_spec,
                         const uint8_t *ext, int nctx, int64_t n, int allow_copy, int profile, int level,
                         const ColumnHint *in_hint, ColumnHint *out_hint) {
    const ColumnHint *ih = (profile == AURA_PROFILE_SMALL) ? NULL : in_hint;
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
            uint8_t cbuf[16];
            int clen = 0;
            cbuf[clen++] = L_CONST;
            cbuf[clen++] = sp0;
            if (!sp0) {
                uint64_t u = zz(v0);
                while (u >= 0x80) { cbuf[clen++] = (uint8_t)(u | 0x80); u >>= 7; }
                cbuf[clen++] = (uint8_t)u;
            }
            bw_uv(out_w, (uint64_t)clen);
            bw_bytes(out_w, cbuf, clen);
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
            BufW slw = {0};
            bw_u8(&slw, L_SPARSE);
            bw_u8(&slw, (uint8_t)nc);
            for (int c = 0; c < nc; c++) bw_sv(&slw, def[c]);
            bw_uv(&slw, (uint64_t)nexc);
            int64_t prev = -1;
            for (int64_t i = 0; i < n; i++) {
                int c = nc > 1 ? ext[i] : 0;
                if (vals[i] != def[c]) {
                    bw_uv(&slw, (uint64_t)(i - prev - 1));
                    bw_sv(&slw, vals[i]);
                    prev = i;
                }
            }
            bw_uv(out_w, (uint64_t)slw.len);
            bw_bytes(out_w, slw.data, slw.len);
            free(slw.data);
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
                /* Exact lower bound on L_SPLIT: outer uv (>=1) + L_SPLIT (1) + B (1) + hi lane (>=2) + raw bits */
                if (B && 5 + (n * B + 7) / 8 < pick->len &&
                    enc_lane_split(&sw, vals, ext, nctx, n, B, allow_copy, profile) == 0 && !sw.err &&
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

    EncodeScratch *es = tls_es_get();
    int use_pool = es && !es->lane_busy;
    if (use_pool) es->lane_busy = 1;
    BufW lw_local = {0}, raw_local = {0};
    BufW *lw = use_pool ? &es->lane_lw : &lw_local;
    BufW *raw_w = use_pool ? &es->lane_raw : &raw_local;
    lw->len = 0; lw->err = 0;
    raw_w->len = 0; raw_w->err = 0;
    int64_t  *x_own = NULL;
    int16_t  *dist = NULL;
    uint16_t *sym = NULL;
    uint16_t *hsym_local = NULL, *csym_local = NULL;
    int16_t  *cls_map = NULL;
    HistHT    ht_local = {0};
    HistHT   *ht = use_pool ? &es->ht : &ht_local;
    DictCand *cand = NULL, *cand_copy = NULL;
    int rc = -1;

    /* Prepare L_CDE:
       1. Determine CF_UNSIGNED, GCD g & range across normal rows (special == 0) */
    int is_unsigned = 1;
    uint64_t g = 0;
    int64_t n_norm = 0, min_v = INT64_MAX, max_v = INT64_MIN;
    if (!spec) {
        n_norm = n;
        for (int64_t i = 0; i < n; i++) {
            int64_t v = vals[i];
            if (v < min_v) min_v = v;
            if (v > max_v) max_v = v;
            if (v < 0) is_unsigned = 0;
            if (v == INT64_MIN) { is_unsigned = 0; g = 1; }
            else if (g != 1) g = gcd64(g, uabs64(v));
        }
    } else {
        for (int64_t i = 0; i < n; i++) {
            if (spec[i]) continue;
            int64_t v = vals[i];
            n_norm++;
            if (v < min_v) min_v = v;
            if (v > max_v) max_v = v;
            if (v < 0) is_unsigned = 0;
            if (v == INT64_MIN) { is_unsigned = 0; g = 1; }
            else if (g != 1) g = gcd64(g, uabs64(v));
        }
    }
    if (g == 0 || g > (uint64_t)INT64_MAX) g = 1;

    int hint_has_cde = (ih && ih->lane_ready);
    /* Copies refer only to normal items, so a lane with special codes (nulls, book transitions) gets them too */
    int try_copy = allow_copy && n >= 128 && profile != AURA_PROFILE_FAST &&
                   (!hint_has_cde || ih->use_copy);
    int need_x_own = !(g == 1 && !spec);
    if (use_pool) {
        if (es->lane_cap < n) {
            int64_t ncap = n < 1024 ? 1024 : n;
            uint16_t *nsym = (uint16_t *)realloc(es->lane_sym, sizeof(uint16_t) * (size_t)ncap);
            if (!nsym) { out_w->err = AURA_ERR_NOMEM; goto out; }
            es->lane_sym = nsym;
            if (es->lane_x) {
                int64_t *nx = (int64_t *)realloc(es->lane_x, sizeof(int64_t) * (size_t)ncap);
                if (!nx) { out_w->err = AURA_ERR_NOMEM; goto out; }
                es->lane_x = nx;
            }
            if (es->lane_dist) {
                int16_t *nd = (int16_t *)realloc(es->lane_dist, sizeof(int16_t) * (size_t)ncap);
                if (!nd) { out_w->err = AURA_ERR_NOMEM; goto out; }
                es->lane_dist = nd;
            }
            if (es->lane_hsym) {
                uint16_t *nh = (uint16_t *)realloc(es->lane_hsym, sizeof(uint16_t) * (size_t)ncap);
                if (!nh) { out_w->err = AURA_ERR_NOMEM; goto out; }
                es->lane_hsym = nh;
            }
            if (es->lane_csym) {
                uint16_t *nc = (uint16_t *)realloc(es->lane_csym, sizeof(uint16_t) * (size_t)ncap);
                if (!nc) { out_w->err = AURA_ERR_NOMEM; goto out; }
                es->lane_csym = nc;
            }
            es->lane_cap = ncap;
        }
        sym = es->lane_sym;
        if (need_x_own) {
            if (!es->lane_x && !(es->lane_x = (int64_t *)malloc(sizeof(int64_t) * (size_t)es->lane_cap))) {
                out_w->err = AURA_ERR_NOMEM; goto out;
            }
            x_own = es->lane_x;
        }
        if (try_copy) {
            if (!es->lane_dist && !(es->lane_dist = (int16_t *)malloc(sizeof(int16_t) * (size_t)es->lane_cap))) {
                out_w->err = AURA_ERR_NOMEM; goto out;
            }
            dist = es->lane_dist;
        }
    } else {
        x_own = need_x_own ? (int64_t *)malloc(sizeof(int64_t) * (size_t)n) : NULL;
        dist = try_copy ? (int16_t *)malloc(sizeof(int16_t) * (size_t)n) : NULL;
        sym  = (uint16_t *)malloc(sizeof(uint16_t) * (size_t)n);
        if ((need_x_own && !x_own) || (try_copy && !dist) || !sym) { out_w->err = AURA_ERR_NOMEM; goto out; }
    }
    const int64_t *x = x_own ? (const int64_t *)x_own : vals;

    int64_t min_x = INT64_MAX, max_x = INT64_MIN;
    if (x_own) {
        if (g == 1) {
            for (int64_t i = 0; i < n; i++) {
                if (spec && spec[i]) { x_own[i] = 0; continue; }
                int64_t xv = vals[i];
                x_own[i] = xv;
                if (xv < min_x) min_x = xv;
                if (xv > max_x) max_x = xv;
            }
        } else {
            ExactDiv64 ed = exact_div64_init(g);
            if (!spec) {
                for (int64_t i = 0; i < n; i++) {
                    int64_t xv = exact_div64(vals[i], ed);
                    x_own[i] = xv;
                    if (xv < min_x) min_x = xv;
                    if (xv > max_x) max_x = xv;
                }
            } else {
                for (int64_t i = 0; i < n; i++) {
                    if (spec[i]) { x_own[i] = 0; continue; }
                    int64_t xv = exact_div64(vals[i], ed);
                    x_own[i] = xv;
                    if (xv < min_x) min_x = xv;
                    if (xv > max_x) max_x = xv;
                }
            }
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
    uint8_t dec_exp[19]; /* the exponents in use, see cde_class */
    const uint8_t *dec = use_dec ? memcpy(dec_exp, DEC_EXP_ALL, 19) : NULL;

    int flat_ok = (n_norm > 0 && min_x <= max_x && (uint64_t)max_x - (uint64_t)min_x <= 1024);

    int use_copy = 0;
    int64_t copy_hits = 0;
    if (try_copy) {
        /* Exact 8-element sliding copy window (CDE_COPY == 8): L1-hot, zero hash probes or random writes */
        int64_t lim0 = n < CDE_COPY ? n : CDE_COPY;
        if (!spec) {
            for (int64_t i = 0; i < lim0; i++) {
                int64_t xv = x[i];
                int16_t found = 0;
                for (int64_t d = 1; d <= i; d++) {
                    if (x[i - d] == xv) { found = (int16_t)d; break; }
                }
                dist[i] = found;
                copy_hits += (found != 0);
            }
            for (int64_t i = lim0; i < n; i++) {
                int64_t xv = x[i];
                uint32_t m = ((uint32_t)(x[i - 1] == xv) << 0) |
                             ((uint32_t)(x[i - 2] == xv) << 1) |
                             ((uint32_t)(x[i - 3] == xv) << 2) |
                             ((uint32_t)(x[i - 4] == xv) << 3) |
                             ((uint32_t)(x[i - 5] == xv) << 4) |
                             ((uint32_t)(x[i - 6] == xv) << 5) |
                             ((uint32_t)(x[i - 7] == xv) << 6) |
                             ((uint32_t)(x[i - 8] == xv) << 7);
                int16_t found = m ? (int16_t)(1 + __builtin_ctz(m)) : 0;
                dist[i] = found;
                copy_hits += (m != 0);
            }
        } else {
            for (int64_t i = 0; i < lim0; i++) {
                if (spec[i]) { dist[i] = 0; continue; }
                int64_t xv = x[i];
                int16_t found = 0;
                for (int64_t d = 1; d <= i; d++) {
                    if (!spec[i - d] && x[i - d] == xv) { found = (int16_t)d; break; }
                }
                dist[i] = found;
                copy_hits += (found != 0);
            }
            for (int64_t i = lim0; i < n; i++) {
                if (spec[i]) { dist[i] = 0; continue; }
                int64_t xv = x[i];
                uint32_t m = ((uint32_t)((spec[i - 1] == 0) & (x[i - 1] == xv)) << 0) |
                             ((uint32_t)((spec[i - 2] == 0) & (x[i - 2] == xv)) << 1) |
                             ((uint32_t)((spec[i - 3] == 0) & (x[i - 3] == xv)) << 2) |
                             ((uint32_t)((spec[i - 4] == 0) & (x[i - 4] == xv)) << 3) |
                             ((uint32_t)((spec[i - 5] == 0) & (x[i - 5] == xv)) << 4) |
                             ((uint32_t)((spec[i - 6] == 0) & (x[i - 6] == xv)) << 5) |
                             ((uint32_t)((spec[i - 7] == 0) & (x[i - 7] == xv)) << 6) |
                             ((uint32_t)((spec[i - 8] == 0) & (x[i - 8] == xv)) << 7);
                int16_t found = m ? (int16_t)(1 + __builtin_ctz(m)) : 0;
                dist[i] = found;
                copy_hits += (m != 0);
            }
        }
        if (copy_hits * 20 >= n) use_copy = 1; /* >= 5% copy rate: worth costing */
    }
    if (!flat_ok && hht_reserve(ht, n) < 0) { out_w->err = AURA_ERR_NOMEM; goto out; }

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
        if (!spec && !use_copy) {
            for (int64_t i = 0; i < n; i++)
                flat_cnt[(uint64_t)x[i] - (uint64_t)min_x]++;
        } else {
            for (int64_t i = 0; i < n; i++) {
                if (spec && spec[i]) { spec_cnt[spec[i] - 1]++; continue; }
                if (use_copy && dist[i]) { copy_cnt[dist[i]]++; continue; }
                flat_cnt[(uint64_t)x[i] - (uint64_t)min_x]++;
            }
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
            cand[k].cls = cde_class(cand[k].x, is_unsigned, dec, &rb, &nb);
            cand[k].nbits = (uint8_t)nb;
            k++;
        }
    } else {
        hht_clear(ht);
        if (!spec && !use_copy) {
            for (int64_t i = 0; i < n; i++) {
                uint64_t key = is_unsigned ? (uint64_t)x[i] : zz(x[i]);
                HistEnt *e = hht_insert(ht, key);
                if (!e) { out_w->err = AURA_ERR_NOMEM; goto out; }
                e->cnt++;
            }
        } else {
            for (int64_t i = 0; i < n; i++) {
                if (spec && spec[i]) { spec_cnt[spec[i] - 1]++; continue; }
                if (use_copy && dist[i]) { copy_cnt[dist[i]]++; continue; }
                uint64_t key = is_unsigned ? (uint64_t)x[i] : zz(x[i]);
                HistEnt *e = hht_insert(ht, key);
                if (!e) { out_w->err = AURA_ERR_NOMEM; goto out; }
                e->cnt++;
            }
        }
        U = ht->nslots;
        cand = (DictCand *)malloc(sizeof(DictCand) * (size_t)(U ? U : 1));
        if (!cand) { out_w->err = AURA_ERR_NOMEM; goto out; }
        for (int64_t k = 0; k < U; k++) {
            HistEnt *e = &ht->t[ht->slots[k]];
            cand[k].x = is_unsigned ? (int64_t)e->key : unzz(e->key);
            cand[k].cnt = e->cnt;
            uint64_t rb; int nb;
            cand[k].cls = cde_class(cand[k].x, is_unsigned, dec, &rb, &nb);
            cand[k].nbits = (uint8_t)nb;
        }
    }
    if (use_dec > 1) { /* an earlier block had too many classes */
choose_exps:
        if (cde_choose_exps(cand, U, is_unsigned, ext && nctx > 1 ? nctx : 1, dec_exp) < 0) { out_w->err = AURA_ERR_NOMEM; goto out; }
        if (dec_exp[18] == 0) dec = NULL;
    }
    /* Choose dictionary size K by fast analytic order-0 bit cost. Only the maxK most frequent values can be in
       the dictionary: they are put first in dictionary order, the other values stay behind them unsorted (their
       rows and raw bits are sums; the order of the escape classes is rebuilt from them below) */
    C_nsym = use_copy ? CDE_COPY : 0;
    S_pre  = (spec ? n_spec : 0) + C_nsym;
    maxK   = 128 - S_pre;
    if (maxK < 0) maxK = 0;
    if (maxK > (int)U) maxK = (int)U;
    cand_select(cand, U, maxK);

    bestK = 0;
    best_bits = 1e300;
    {
        static const int k_grid[] = {0, 1, 2, 4, 7, 8, 12, 14, 15, 24, 32, 48, 64, 96, 128};
        aura_log2_ensure();
        int nc_eff = (ext && nctx > 1) ? nctx : 1;
        int64_t all_rows = 0, all_raw = 0, top_rows = 0, top_raw = 0;
        for (int64_t j = 0; j < U; j++) {
            all_rows += cand[j].cnt;
            all_raw += (int64_t)cand[j].nbits * cand[j].cnt;
        }
        /* the sum of count x log2(count) over the special codes, the copies and cand[0..top_k), added in that
           order: the grid rises, so each size continues the sum of the one before */
        double top_sum = 0.0;
        for (int sp = 0; sp < (spec ? n_spec : 0); sp++)
            if (spec_cnt[sp]) top_sum += (double)spec_cnt[sp] * ((uint64_t)spec_cnt[sp] <= 4096ULL ? g_log2_tab[spec_cnt[sp]] : log2((double)spec_cnt[sp]));
        for (int d = 1; d <= C_nsym; d++)
            if (copy_cnt[d]) top_sum += (double)copy_cnt[d] * ((uint64_t)copy_cnt[d] <= 4096ULL ? g_log2_tab[copy_cnt[d]] : log2((double)copy_cnt[d]));
        double n_log2_n = (double)n * ((uint64_t)n <= 4096ULL ? g_log2_tab[n] : log2((double)n));
        int top_k = 0; /* cand[0..top_k) are summed in top_sum / top_rows / top_raw */
        for (size_t gi = 0; gi < sizeof(k_grid) / sizeof(k_grid[0]); gi++) {
            int K = k_grid[gi] > maxK ? maxK : k_grid[gi];
            for (; top_k < K; top_k++) {
                top_sum += (double)cand[top_k].cnt * aura_log2_u32(cand[top_k].cnt);
                top_rows += cand[top_k].cnt;
                top_raw += (int64_t)cand[top_k].nbits * cand[top_k].cnt;
            }
            double sym_sum = top_sum;
            int64_t raw_bits = all_raw - top_raw, esc_rows = all_rows - top_rows;
            /* Approximate escape class entropy (~3.5 bits per escaped row beyond class frequency) */
            if (esc_rows > 0) sym_sum += (double)esc_rows * (((uint64_t)esc_rows <= 4096ULL ? g_log2_tab[esc_rows] : log2((double)esc_rows)) - 3.2);
            double bits = n_log2_n - sym_sum + (double)raw_bits;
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
            use_copy = 0;
        }
        plan_pass = 3;
    }

    /* Build dictionary in FREQUENCY order (so symbols 0..14 are automatically the hottest for VPSHUFB!).
       For !flat_ok, K <= 128 fits in a tiny L1-resident stack hash table (<= 512 slots, load <= 0.25). */
    int K = bestK;
    uint64_t dkey[512];
    int16_t  dsym[512];
    uint32_t dmask = 0;
    uint64_t dseed = (!flat_ok && ht->seed) ? ht->seed : 0x9e3779b97f4a7c15ULL;
    if (K > 0) {
        if (flat_ok) {
            int span = (int)((uint64_t)max_x - (uint64_t)min_x) + 1;
            memset(flat_sym, -1, sizeof(int16_t) * (size_t)span);
            for (int j = 0; j < K; j++)
                flat_sym[(uint64_t)cand[j].x - (uint64_t)min_x] = (int16_t)(S_pre + j);
        } else {
            uint32_t dcap = 32;
            while (dcap < (uint32_t)K * 4u) dcap <<= 1;
            if (dcap > 512) dcap = 512;
            dmask = dcap - 1;
            memset(dsym, -1, sizeof(int16_t) * dcap);
            for (int j = 0; j < K; j++) {
                uint64_t key = is_unsigned ? (uint64_t)cand[j].x : zz(cand[j].x);
                uint32_t p = (uint32_t)(hmix64(key ^ dseed) & dmask);
                while (dsym[p] >= 0) p = (p + 1) & dmask;
                dkey[p] = key;
                dsym[p] = (int16_t)(S_pre + j);
            }
        }
    }

    /* Collect the escape classes used by rows j >= K; when decimal exponents make too many, use fewer of them */
    if (use_pool) {
        if (!es->lane_cls_map) {
            es->lane_cls_map = (int16_t *)malloc(sizeof(int16_t) * MAX_ECLS);
            if (!es->lane_cls_map) { out_w->err = AURA_ERR_NOMEM; goto out; }
            memset(es->lane_cls_map, -1, sizeof(int16_t) * MAX_ECLS);
        }
        cls_map = es->lane_cls_map;
    } else {
        cls_map = (int16_t *)malloc(sizeof(int16_t) * MAX_ECLS);
        if (!cls_map) { out_w->err = AURA_ERR_NOMEM; goto out; }
        memset(cls_map, -1, sizeof(int16_t) * MAX_ECLS);
    }
    uint16_t clist[520];
    int E = 0;
    {
        /* The classes are numbered in the order their first value has in dictionary order (as if the values
           behind the dictionary were sorted): per class the first of its values, then those sorted */
        DictCand first[513];
        int e_max = CDE_SMAX - S_pre - K < 512 ? CDE_SMAX - S_pre - K : 512;
        for (int64_t j = K; j < U; j++) {
            uint16_t c = cand[j].cls;
            int16_t e = cls_map[c];
            if (e < 0) {
                if (E >= e_max || (use_dec == 1 && E >= CDE_DEC_CLS)) {
                    /* more classes than fit: fewer decimal exponents, or none (at most 507 classes) */
                    for (int ri = 0; ri < E; ri++) cls_map[first[ri].cls] = -1;
                    if (!use_pool) { free(cls_map); cls_map = NULL; }
                    if (use_dec != 1) goto fallback_raw64;
                    use_dec = 2;
                    goto choose_exps;
                }
                cls_map[c] = (int16_t)E;
                first[E++] = cand[j];
            } else if (cand_before(&cand[j], &first[e])) {
                first[e] = cand[j];
            }
        }
        cand_select(first, E, E);
        for (int e = 0; e < E; e++) {
            cls_map[first[e].cls] = (int16_t)e;
            clist[e] = first[e].cls;
        }
    }

    if (out_hint && !out_hint->lane_ready) {
        out_hint->lane_mode  = L_CDE;
        out_hint->use_copy   = (uint8_t)use_copy;
        out_hint->use_dec    = (uint8_t)use_dec;
        out_hint->lane_ready = 1;
    }

    int S_tot = S_pre + K + E;
    raw_w->len = 0; raw_w->err = 0;
    BitW rbw = {raw_w, 0, 0};

    if (K == 0 && !spec && !use_copy) {
        for (int64_t i = 0; i < n; i++) {
            uint64_t rb; int nb;
            uint16_t c = cde_class(x[i], is_unsigned, dec, &rb, &nb);
            sym[i] = (uint16_t)(S_pre + cls_map[c]);
            if (nb > 0) bitw_put(&rbw, rb, nb);
        }
    } else if (flat_ok && !spec && !use_copy) {
        for (int64_t i = 0; i < n; i++) {
            int16_t ds = flat_sym[(uint64_t)x[i] - (uint64_t)min_x];
            if (ds >= 0) { sym[i] = (uint16_t)ds; continue; }
            uint64_t rb; int nb;
            uint16_t c = cde_class(x[i], is_unsigned, dec, &rb, &nb);
            sym[i] = (uint16_t)(S_pre + K + cls_map[c]);
            if (nb > 0) bitw_put(&rbw, rb, nb);
        }
    } else if (!flat_ok && !spec && !use_copy) {
        for (int64_t i = 0; i < n; i++) {
            uint64_t key = is_unsigned ? (uint64_t)x[i] : zz(x[i]);
            uint32_t p = (uint32_t)(hmix64(key ^ dseed) & dmask);
            int16_t hit = -1;
            for (;;) {
                int16_t ds = dsym[p];
                if (ds < 0) break;
                if (dkey[p] == key) { hit = ds; break; }
                p = (p + 1) & dmask;
            }
            if (hit >= 0) { sym[i] = (uint16_t)hit; continue; }
            uint64_t rb; int nb;
            uint16_t c = cde_class(x[i], is_unsigned, dec, &rb, &nb);
            sym[i] = (uint16_t)(S_pre + K + cls_map[c]);
            if (nb > 0) bitw_put(&rbw, rb, nb);
        }
    } else {
        for (int64_t i = 0; i < n; i++) {
            if (spec && spec[i]) { sym[i] = (uint16_t)(spec[i] - 1); continue; }
            if (use_copy && dist[i]) { sym[i] = (uint16_t)((spec ? n_spec : 0) + dist[i] - 1); continue; }
            if (K > 0) {
                if (flat_ok) {
                    int16_t ds = flat_sym[(uint64_t)x[i] - (uint64_t)min_x];
                    if (ds >= 0) { sym[i] = (uint16_t)ds; continue; }
                } else {
                    uint64_t key = is_unsigned ? (uint64_t)x[i] : zz(x[i]);
                    uint32_t p = (uint32_t)(hmix64(key ^ dseed) & dmask);
                    int16_t hit = -1;
                    for (;;) {
                        int16_t ds = dsym[p];
                        if (ds < 0) break;
                        if (dkey[p] == key) { hit = ds; break; }
                        p = (p + 1) & dmask;
                    }
                    if (hit >= 0) { sym[i] = (uint16_t)hit; continue; }
                }
            }
            uint64_t rb; int nb;
            uint16_t c = cde_class(x[i], is_unsigned, dec, &rb, &nb);
            sym[i] = (uint16_t)(S_pre + K + cls_map[c]);
            if (nb > 0) bitw_put(&rbw, rb, nb);
        }
    }
    bitw_flush(&rbw);
    for (int e = 0; e < E; e++) cls_map[clist[e]] = -1;
    if (!use_pool) { free(cls_map); cls_map = NULL; }
    if (raw_w->err) { out_w->err = raw_w->err; goto out; }

    uint8_t cflags = CF_SUB2 |
                     (is_unsigned ? CF_UNSIGNED : 0) |
                     (spec ? CF_SENTINEL : 0) |
                     (dec ? CF_DECIMAL : 0) |
                     (use_copy ? CF_COPY : 0);

    bw_u8(lw, L_CDE);
    bw_u8(lw, cflags);
    if (spec) bw_u8(lw, (uint8_t)n_spec);
    bw_uv(lw, g);
    bw_uv(lw, (uint64_t)K);
    for (int j = 0; j < K; j++) {
        if (is_unsigned) bw_uv(lw, (uint64_t)cand[j].x);
        else bw_sv(lw, cand[j].x);
    }
    bw_uv(lw, (uint64_t)E);
    for (int e = 0; e < E; e++) bw_u16le(lw, clist[e]);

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
        bw_u8(lw, CODER_SHUF32);
        bw_u8(lw, (uint8_t)H_hot);
        uint16_t *hsym, *csym;
        if (use_pool) {
            if (!es->lane_hsym && !(es->lane_hsym = (uint16_t *)malloc(sizeof(uint16_t) * (size_t)es->lane_cap))) {
                out_w->err = AURA_ERR_NOMEM; goto out;
            }
            if (!es->lane_csym && !(es->lane_csym = (uint16_t *)malloc(sizeof(uint16_t) * (size_t)es->lane_cap))) {
                out_w->err = AURA_ERR_NOMEM; goto out;
            }
            hsym = es->lane_hsym;
            csym = es->lane_csym;
        } else {
            hsym_local = (uint16_t *)malloc(sizeof(uint16_t) * (size_t)n);
            csym_local = (uint16_t *)malloc(sizeof(uint16_t) * (size_t)n);
            if (!hsym_local || !csym_local) { out_w->err = AURA_ERR_NOMEM; goto out; }
            hsym = hsym_local;
            csym = csym_local;
        }
        int64_t ncold = 0;
        for (int64_t i = 0; i < n; i++) {
            if (sym[i] < H_hot) hsym[i] = sym[i];
            else {
                hsym[i] = (uint16_t)H_hot;
                csym[ncold++] = (uint16_t)(sym[i] - H_hot);
            }
        }
        if (enc_rans_il32(lw, hsym, n, H_hot + 1, nc_eff > 1 ? ext : NULL, nc_eff, SHUF_TL) < 0) {
            if (lw->err) { out_w->err = lw->err; goto out; }
            goto fallback_raw64;
        }
        bw_uv(lw, (uint64_t)ncold);
        if (ncold > 0) {
            int S_cold = S_tot - H_hot;
            if (S_cold == 1) {
                bw_u8(lw, 3); /* single cold symbol = 0 */
            } else if (ncold >= 64 && S_cold > 256) {
                if (enc_syms_wide(lw, csym, ncold, S_cold, NULL, 1, profile) < 0) {
                    if (lw->err) { out_w->err = lw->err; goto out; }
                    goto fallback_raw64;
                }
            } else if (ncold >= 64) {
                bw_u8(lw, CODER_IL32);
                if (enc_rans_il32(lw, csym, ncold, S_cold, NULL, 1, 0) < 0) {
                    if (lw->err) { out_w->err = lw->err; goto out; }
                    goto fallback_raw64;
                }
            } else {
                bw_u8(lw, CODER_STATIC);
                if (enc_rans_static(lw, csym, ncold, S_cold) < 0) {
                    if (lw->err) { out_w->err = lw->err; goto out; }
                    goto fallback_raw64;
                }
            }
        }
    } else if (S_tot == 1) {
        bw_u8(lw, 3); /* single symbol = 0 */
    } else if (n >= 64 && S_tot > 256 && nc_eff <= 64) {
        if (enc_syms_wide(lw, sym, n, S_tot, nc_eff > 1 ? ext : NULL, nc_eff, profile) < 0) {
            if (lw->err) { out_w->err = lw->err; goto out; }
            goto fallback_raw64;
        }
    } else if (n >= 64 && nc_eff <= 64) {
        bw_u8(lw, CODER_IL32);
        if (enc_rans_il32(lw, sym, n, S_tot, nc_eff > 1 ? ext : NULL, nc_eff, 0) < 0) {
            if (lw->err) { out_w->err = lw->err; goto out; }
            goto fallback_raw64;
        }
    } else {
        bw_u8(lw, CODER_STATIC); /* context-free fallback for tiny blocks or wide S_tot */
        if (enc_rans_static(lw, sym, n, S_tot) < 0) {
            if (lw->err) { out_w->err = lw->err; goto out; }
            goto fallback_raw64;
        }
    }

    bw_uv(lw, (uint64_t)raw_w->len);
    bw_bytes(lw, raw_w->data, raw_w->len);
    if (lw->err) { out_w->err = lw->err; goto out; }

    /* Cap incompressible expansion: if L_CDE exceeds verbatim L_RAW64, emit L_RAW64 instead! */
    if (lw->len > 2 + 8 * n + (spec ? n : 0)) goto fallback_raw64;

    bw_uv(out_w, (uint64_t)lw->len);
    bw_bytes(out_w, lw->data, lw->len);
    rc = out_w->err ? -1 : 0;
    goto out;

fallback_raw64:
    rc = enc_lane_raw64(out_w, vals, spec, n_spec, n);

out:
    free(cand);
    free(cand_copy);
    if (use_pool) {
        es->lane_busy = 0;
    } else {
        free(lw_local.data);
        free(raw_local.data);
        free(x_own);
        free(dist);
        free(sym);
        free(hsym_local);
        free(csym_local);
        free(cls_map);
        hht_free(&ht_local);
    }
    return rc;
}
