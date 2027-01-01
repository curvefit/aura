/* book_replay.c: the reader's side of order books (docs/SPEC.md section 7): the block's level table and starting
   book, the level numbers of mode 2 (mode 3 is book.c's book_lvl_prev), their validation and narrowing to 16 or 32
   bits, the prices of a price read (one table lookup per row), and the replay: plain stores into arrays indexed by
   level number, the best bid and ask level numbers kept as numbers, and the depth view walked from them. No hash
   table, no bitmap, nothing indexed by ticks: what a block costs depends on its rows and its own table.
   May call: util, isa, lane_decode, book.
   Included by the unity file csrc/aura.c twice on x86-64: the baseline pass and the AVX2 pass. */

/* The book section of a block (7.4) up to its starting book: the level coding mode, the index width, and the level
   table. The table is decoded into ws->lvl_tab only when `load` (a reader that needs neither prices nor the
   replay steps over its lanes). The reader never trusts the file: the table is strictly increasing in every group,
   its size is at most the block's rows plus the levels that can rest from earlier blocks, and the width byte is
   the one its size implies. -1: damaged, -2: no memory. */
static int book_parse(BufR *r, WorkerScratch *ws, int ng, int64_t n_child, int64_t child_before, int load,
                      LevelLayout *L) {
    uint8_t mode = br_u8(r), width = br_u8(r);
    if (r->err || (mode != 2 && mode != 3)) return -1;
    L->mode = mode;
    int64_t carry = child_before < (1LL << 24) ? child_before : (1LL << 24); /* levels resting from before */
    if (carry < 0) return -1;
    const int64_t lim = n_child + carry;
    int64_t T = 0;
    BufR start = *r;
    for (int g = 0; g < ng; g++) { /* the counts first, to size the table before any lane is decoded */
        uint64_t c = br_uv(r);
        if (r->err || c > (uint64_t)(lim - T)) return -1;
        L->off[g] = T;
        L->cnt[g] = (int64_t)c;
        T += (int64_t)c;
        if (c == 0) continue;
        (void)br_sv(r);
        if (r->err || skip_lane(r) < 0) return -1;
    }
    L->T = T;
    L->wide = T > 65536;
    if (width != (L->wide ? 32 : 16)) return -1;
    if (!load) return 0;
    if (ws->tab_cap < T + 1) {
        int64_t *nb = (int64_t *)realloc(ws->lvl_tab, sizeof(int64_t) * (size_t)(T + 1));
        if (!nb) return -2;
        ws->lvl_tab = nb;
        ws->tab_cap = T + 1;
    }
    *r = start;
    for (int g = 0; g < ng; g++) {
        int64_t c = (int64_t)br_uv(r);
        if (c == 0) continue;
        int64_t *t = ws->lvl_tab + L->off[g];
        t[0] = br_sv(r);
        if (r->err || dec_lane_int(r, t + 1, NULL, 0, NULL, 1, c - 1, NULL) < 0) return -1;
        /* p[j] = p[j-1] + gap + 1, strictly increasing without passing INT64_MAX: in the order-preserving
           unsigned form u = p + 2^63 the sum must not wrap */
        uint64_t u = (uint64_t)t[0] ^ (1ULL << 63), bad = 0;
        for (int64_t j = 1; j < c; j++) {
            uint64_t step = (uint64_t)t[j] + 1;
            bad |= (uint64_t)(step == 0) | (uint64_t)(step > ~u);
            u += step;
            t[j] = (int64_t)(u ^ (1ULL << 63));
        }
        if (bad) return -1;
    }
    return r->err ? -1 : 0;
}

/* Pass 1's state per level and state column: BOOK_SLOTS values, [current, previous, 0, 0]. A row's new value is the
   slot its kind selects plus its item, its previous value the slot its second selector picks (book_sizes_rows):
   two loads at addresses from the row, no select. Slot 2 stays 0 (a wipe); slot 3 pads a level to 32 bytes so one
   lea makes each address. */
#define BOOK_SLOTS 4

/* The starting book (7.4): one lane of T values per state column, into the current values of the replay arrays
   (the previous values start at 0). load == 0 steps over the lanes. -1: damaged, -2: no memory. */
static int book_seed(BufR *r, WorkerScratch *ws, const LevelLayout *L, int S, int load) {
    if (!load) {
        for (int sc = 0; sc < S; sc++) if (skip_lane(r) < 0) return -1;
        return 0;
    }
    const int64_t T = L->T;
    int64_t need = BOOK_SLOTS * (int64_t)S * (T ? T : 1);
    if (ws->bk_cap < need) {
        int64_t *nb = (int64_t *)realloc(ws->bk_val, sizeof(int64_t) * (size_t)need);
        if (!nb) return -2;
        ws->bk_val = nb;
        ws->bk_cap = need;
    }
    for (int sc = 0; sc < S; sc++) /* the current values first; book_replay spreads them to BOOK_SLOTS per level */
        if (dec_lane_int(r, ws->bk_val + BOOK_SLOTS * sc * T, NULL, 0, NULL, 1, T, NULL) < 0) return -1;
    return 0;
}

/* Validation of a block's level numbers, once (R6), fused with mirroring & narrowing to 16 or 32 bits in a single
   pass directly over each group's runs (no lvl_grp scratch buffer): every row's number lies in its group's range.
   Group 0 (the bids, whose best is their highest price) is mirrored, j -> cnt[0] - 1 - j, so that on both sides of
   a book the best level is the lowest number of the side's range and "better" points the same way; the other groups
   keep their numbers. Every loop after this one indexes the arrays without a bounds test. */
static int book_lvl_check(int ng, const LevelLayout *L, const int64_t *lvl, int64_t *const *gc, int64_t n_parent,
                          void *idx) {
    uint64_t bad = 0;
    const uint64_t top0 = (uint64_t)(L->cnt[0] - 1);
    int64_t pos = 0;
    if (ng == 2) {
        const int64_t *g0 = gc[0], *g1 = gc[1];
        const uint64_t l0 = (uint64_t)L->cnt[0], l1 = (uint64_t)L->cnt[1];
        const uint64_t o1 = (uint64_t)L->off[1];
        if (!idx) {
            for (int64_t m = 0; m < n_parent; m++) {
                const int64_t c0 = g0[m], c1 = g1[m];
                for (int64_t k = 0; k < c0; k++) bad |= (uint64_t)((uint64_t)lvl[pos + k] >= l0);
                pos += c0;
                for (int64_t k = 0; k < c1; k++) bad |= (uint64_t)(((uint64_t)lvl[pos + k] - o1) >= l1);
                pos += c1;
            }
        } else if (!L->wide) {
            uint16_t *restrict o = (uint16_t *)idx;
            for (int64_t m = 0; m < n_parent; m++) {
                const int64_t c0 = g0[m], c1 = g1[m];
                for (int64_t k = 0; k < c0; k++) {
                    const uint64_t lv = (uint64_t)lvl[pos + k];
                    bad |= (uint64_t)(lv >= l0);
                    o[pos + k] = (uint16_t)(top0 - lv);
                }
                pos += c0;
                for (int64_t k = 0; k < c1; k++) {
                    const uint64_t lv = (uint64_t)lvl[pos + k];
                    bad |= (uint64_t)((lv - o1) >= l1);
                    o[pos + k] = (uint16_t)lv;
                }
                pos += c1;
            }
        } else {
            uint32_t *restrict o = (uint32_t *)idx;
            for (int64_t m = 0; m < n_parent; m++) {
                const int64_t c0 = g0[m], c1 = g1[m];
                for (int64_t k = 0; k < c0; k++) {
                    const uint64_t lv = (uint64_t)lvl[pos + k];
                    bad |= (uint64_t)(lv >= l0);
                    o[pos + k] = (uint32_t)(top0 - lv);
                }
                pos += c0;
                for (int64_t k = 0; k < c1; k++) {
                    const uint64_t lv = (uint64_t)lvl[pos + k];
                    bad |= (uint64_t)((lv - o1) >= l1);
                    o[pos + k] = (uint32_t)lv;
                }
                pos += c1;
            }
        }
        return bad ? -1 : 0;
    }
    uint64_t off[AURA_MAX_GROUPS] = {0}, lim[AURA_MAX_GROUPS] = {0};
    for (int g = 0; g < ng; g++) { off[g] = (uint64_t)L->off[g]; lim[g] = (uint64_t)L->cnt[g]; }
    for (int64_t m = 0; m < n_parent; m++) {
        for (int g = 0; g < ng; g++) {
            const int64_t cnt = gc[g][m];
            const uint64_t og = off[g], lg = lim[g];
            if (!idx) {
                for (int64_t k = 0; k < cnt; k++) bad |= (uint64_t)(((uint64_t)lvl[pos + k] - og) >= lg);
            } else if (!L->wide) {
                uint16_t *restrict o = (uint16_t *)idx + pos;
                if (g == 0) {
                    for (int64_t k = 0; k < cnt; k++) {
                        const uint64_t lv = (uint64_t)lvl[pos + k];
                        bad |= (uint64_t)((lv - og) >= lg);
                        o[k] = (uint16_t)(top0 - lv);
                    }
                } else {
                    for (int64_t k = 0; k < cnt; k++) {
                        const uint64_t lv = (uint64_t)lvl[pos + k];
                        bad |= (uint64_t)((lv - og) >= lg);
                        o[k] = (uint16_t)lv;
                    }
                }
            } else {
                uint32_t *restrict o = (uint32_t *)idx + pos;
                if (g == 0) {
                    for (int64_t k = 0; k < cnt; k++) {
                        const uint64_t lv = (uint64_t)lvl[pos + k];
                        bad |= (uint64_t)((lv - og) >= lg);
                        o[k] = (uint32_t)(top0 - lv);
                    }
                } else {
                    for (int64_t k = 0; k < cnt; k++) {
                        const uint64_t lv = (uint64_t)lvl[pos + k];
                        bad |= (uint64_t)((lv - og) >= lg);
                        o[k] = (uint32_t)lv;
                    }
                }
            }
            pos += cnt;
        }
    }
    return bad ? -1 : 0;
}

/* The starting book in the replay's numbering: group 0 of every state column's current values mirrored in place */
static void book_seed_mirror(int64_t *val, int S, const LevelLayout *L) {
    const int64_t T = L->T, end0 = L->cnt[0];
    for (int sc = 0; sc < S; sc++) {
        int64_t *c = val + BOOK_SLOTS * sc * T;
        for (int64_t a = 0, b = end0 - 1; a < b; a++, b--) { int64_t t = c[a]; c[a] = c[b]; c[b] = t; }
    }
}

/* A price read: one table lookup per row, on validated level numbers (int64 or narrow mirrored replay indices) */
static void book_prices(const int64_t *tab, const int64_t *lvl, int64_t n, int64_t *px) {
    for (int64_t k = 0; k < n; k++) px[k] = tab[lvl[k]];
}

static void book_prices_f64(const double *tab, const int64_t *lvl, int64_t n, double *px) {
    for (int64_t k = 0; k < n; k++) px[k] = tab[lvl[k]];
}

static void book_prices_idx(const int64_t *restrict tab, const void *restrict idx, int wide, int64_t n,
                            int64_t *restrict px) {
    if (wide) {
        const uint32_t *restrict ix = (const uint32_t *)idx;
        for (int64_t k = 0; k < n; k++) px[k] = tab[ix[k]];
    } else {
        const uint16_t *restrict ix = (const uint16_t *)idx;
        for (int64_t k = 0; k < n; k++) px[k] = tab[ix[k]];
    }
}

static void book_prices_f64_idx(const double *restrict tab, const void *restrict idx, int wide, int64_t n,
                                double *restrict px) {
    if (wide) {
        const uint32_t *restrict ix = (const uint32_t *)idx;
        for (int64_t k = 0; k < n; k++) px[k] = tab[ix[k]];
    } else {
        const uint16_t *restrict ix = (const uint16_t *)idx;
        for (int64_t k = 0; k < n; k++) px[k] = tab[ix[k]];
    }
}

/* ---- Replay (7.6) ----------------------------------------------------------------------------------------
   Two passes over a block, both on the replay arrays (docs/replay.md): an index per row (the price level number in
   the replay's numbering, book_lvl_check) and a size per row.
   1. book_sizes: the size of every row from the state lane's items (delta, wipe, undo, same), which needs the
      current and previous value of each level, and the clearing of snapshot messages. It does only that; it writes
      the cleared levels to a list (message, level) so that nothing after it needs to know about snapshots.
   2. book_apply_view (a depth view only): the arrays applied to a book of sizes by level number, the best bid and
      ask kept as level numbers, the clears of the list applied at the end of their message, the view written. */
#ifndef AURA_VARIANT /* types and data: once, in the baseline pass (see csrc/aura.c) */
/* Lane masks for 0..8 live lanes: FUSED_MASK8 + 8 - rem has `rem` all-ones followed by zeros */
static const uint32_t FUSED_MASK8[16] = {
    ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u,
    0u,  0u,  0u,  0u,  0u,  0u,  0u,  0u
};
#if defined(AURA_ARM64)
/* Rounded-to-nearest IEEE-754 reciprocals 1 / 10^s for 0 <= s <= 18 (Markstein exact FMA sequence on NEON) */
static const double BOOK_INV_P10D[19] = {
    1.0 / 1e0,  1.0 / 1e1,  1.0 / 1e2,  1.0 / 1e3,  1.0 / 1e4,
    1.0 / 1e5,  1.0 / 1e6,  1.0 / 1e7,  1.0 / 1e8,  1.0 / 1e9,
    1.0 / 1e10, 1.0 / 1e11, 1.0 / 1e12, 1.0 / 1e13, 1.0 / 1e14,
    1.0 / 1e15, 1.0 / 1e16, 1.0 / 1e17, 1.0 / 1e18
};
#endif
typedef struct {
    const LevelLayout *L;
    const int64_t     *tab;
    const double      *tab_f64; /* when view && view->as_float: T pre-converted prices (unmirrored) */
    const void        *idx;     /* the rows' level numbers in the replay's numbering (book_lvl_check), 16 or 32 bits */
    int64_t            n_parent, n_child;
    const int64_t     *mrows;   /* rows of every message (all groups) */
    int                S;
    const int64_t     *snap;    /* the parent rows' snapshot flags, NULL when the block has no snapshot message */
    int64_t           *sres[MAX_STATE_COLS]; /* items; NULL: column sc > 0 not wanted (column 0 always runs) */
    uint8_t           *sspc[MAX_STATE_COLS]; /* the kinds (pass 1 writes its first selector over them) */
    uint8_t           *sspc1[MAX_STATE_COLS]; /* room for pass 1's second selector */
    int64_t           *sout[MAX_STATE_COLS]; /* sizes per row, or NULL (they are then written over sres) */
    int64_t           *val;     /* ws->bk_val: BOOK_SLOTS values per level and state column (mirrored group 0) */
    uint32_t          *stamp;   /* T stamps, when snap */
    uint32_t          *rest;    /* when snap: T + rows, a list holding every resting level (and maybe others) */
    uint32_t          *clr;     /* when snap: room for 2 (T + rows): the cleared (message, level) pairs */
    int64_t            n_clr;
    int64_t           *bk;      /* the view's book (T + 10 sizes of column 0, index T a spare nothing reads) */
    void              *sz32;    /* the depth-1 view: room for the rows' sizes narrowed to 32 bits */
    ReplayOutT        *rep;     /* aura_file_read_replay: where the block's arrays go (block blk), else NULL */
    int64_t           *vstart;  /* with rep and several values: the starting book of value j at vstart + j * T */
    int64_t            blk, c_row0;
    const DepthSink   *view;    /* the depth view, or NULL */
    int64_t            p_row0;
    uint8_t            qty_scale; /* when view && view->as_float: scale (0..22) of state column 0 */
} BookJob;
#endif

/* Exact int64 -> double / 10^scale conversion (scale in 0..22) for depth views: uses emit_f64_strip (AVX-512/AVX2
   Markstein FMA) on x86-64, bit-exact NEON Markstein FMA on ARM64 when ISA_NEON, and exact division on scalar.
   src and dst must not alias. */
static void book_f64_from_i64(const int64_t *restrict src, int64_t n, uint8_t scale, double *restrict dst) {
    if (n <= 0) return;
#if defined(AURA_X86)
    emit_f64_strip(src, n, scale, dst, 0, 0);
#elif defined(AURA_ARM64)
    if (isa() == ISA_NEON) {
        if (scale == 0) {
            int64_t i = 0;
            for (; i + 2 <= n; i += 2) vst1q_f64(dst + i, vcvtq_f64_s64(vld1q_s64(src + i)));
            for (; i < n; i++) dst[i] = (double)src[i];
            return;
        }
        if (scale <= 18) {
            const double p10 = P10D[scale], inv = BOOK_INV_P10D[scale];
            const float64x2_t vp10 = vdupq_n_f64(p10), vinv = vdupq_n_f64(inv);
            const int64x2_t vlim = vdupq_n_s64(1LL << 51), vnlim = vdupq_n_s64(-(1LL << 51));
            int64_t i = 0;
            for (; i + 2 <= n; i += 2) {
                const int64x2_t vx = vld1q_s64(src + i);
                const uint64x2_t bad = vorrq_u64(vcgtq_s64(vx, vlim), vcgtq_s64(vnlim, vx));
                if (__builtin_expect((vgetq_lane_u64(bad, 0) | vgetq_lane_u64(bad, 1)) == 0, 1)) {
                    const float64x2_t vd = vcvtq_f64_s64(vx);
                    const float64x2_t q0 = vmulq_f64(vd, vinv);
                    const float64x2_t rem = vfmsq_f64(vd, q0, vp10);
                    vst1q_f64(dst + i, vfmaq_f64(q0, rem, vinv));
                } else {
                    dst[i] = (double)src[i] / p10;
                    dst[i + 1] = (double)src[i + 1] / p10;
                }
            }
            for (; i < n; i++) dst[i] = (double)src[i] / p10;
            return;
        }
    }
    if (scale == 0) {
        for (int64_t i = 0; i < n; i++) dst[i] = (double)src[i];
    } else {
        const double p10 = P10D[scale <= 22 ? scale : 0];
        for (int64_t i = 0; i < n; i++) dst[i] = (double)src[i] / p10;
    }
#else
    emit_f64_strip(src, n, scale, dst, 0, 0);
#endif
}

/* The walk of the array from a level number to the next one that rests (value above 0), toward worse levels: in
   the replay's numbering that is upward on every side (end if none, also when k is end already). In the AVX2 pass
   four levels at a time (16 across empty runs); on ARM64 NEON two at a time (8 across empty runs). */
static inline int64_t book_rest_above_isa(const int64_t *cur, int64_t k, int64_t end, int use_neon) {
#if defined(AURA_X86) && defined(AURA_VARIANT)
    (void)use_neon;
    if (k + 1 < end && cur[k + 1] > 0) return k + 1;
    k++;
    const __m256i z = _mm256_setzero_si256();
    while (k + 1 + 4 <= end) {
        __m256i v = _mm256_loadu_si256((const __m256i *)(cur + k + 1));
        int msk = _mm256_movemask_pd(_mm256_castsi256_pd(_mm256_cmpgt_epi64(v, z)));
        if (msk) return k + 1 + __builtin_ctz((unsigned)msk);
        k += 4;
        /* a long run of empty levels: 16 at a time */
        while (k + 1 + 16 <= end) {
            const int64_t *q = cur + k + 1;
            __m256i a = _mm256_cmpgt_epi64(_mm256_loadu_si256((const __m256i *)q), z);
            __m256i b = _mm256_cmpgt_epi64(_mm256_loadu_si256((const __m256i *)(q + 4)), z);
            __m256i c = _mm256_cmpgt_epi64(_mm256_loadu_si256((const __m256i *)(q + 8)), z);
            __m256i d = _mm256_cmpgt_epi64(_mm256_loadu_si256((const __m256i *)(q + 12)), z);
            if (!_mm256_testz_si256(_mm256_or_si256(_mm256_or_si256(a, b), _mm256_or_si256(c, d)),
                                    _mm256_set1_epi8(-1)))
                break; /* the next level that rests is in these 16: the 4-wide step finds it */
            k += 16;
        }
    }
    while (++k < end && cur[k] <= 0) {}
    return k < end ? k : end;
#elif defined(AURA_ARM64)
    if (use_neon) {
        if (k + 1 < end && cur[k + 1] > 0) return k + 1;
        k++;
        const int64x2_t z = vdupq_n_s64(0);
        while (k + 1 + 2 <= end) {
            const uint64x2_t gt = vcgtq_s64(vld1q_s64(cur + k + 1), z);
            if (vgetq_lane_u64(gt, 0) | vgetq_lane_u64(gt, 1))
                return k + 1 + (vgetq_lane_u64(gt, 0) ? 0 : 1);
            k += 2;
            while (k + 1 + 8 <= end) {
                const int64_t *q = cur + k + 1;
                const uint64x2_t a = vcgtq_s64(vld1q_s64(q), z);
                const uint64x2_t b = vcgtq_s64(vld1q_s64(q + 2), z);
                const uint64x2_t c = vcgtq_s64(vld1q_s64(q + 4), z);
                const uint64x2_t d = vcgtq_s64(vld1q_s64(q + 6), z);
                const uint64x2_t any = vorrq_u64(vorrq_u64(a, b), vorrq_u64(c, d));
                if (vmaxvq_u32(vreinterpretq_u32_u64(any))) break;
                k += 8;
            }
        }
        while (++k < end && cur[k] <= 0) {}
        return k < end ? k : end;
    }
    do k++; while (k < end && cur[k] <= 0);
    return k < end ? k : end;
#else
    (void)use_neon;
    do k++; while (k < end && cur[k] <= 0);
    return k < end ? k : end;
#endif
}

static inline int64_t book_rest_above(const int64_t *cur, int64_t k, int64_t end) {
#if defined(AURA_ARM64)
    return book_rest_above_isa(cur, k, end, isa() == ISA_NEON);
#else
    return book_rest_above_isa(cur, k, end, 0);
#endif
}

/* First resting index >= k and < end from an L1-resident occupancy bitset (64 levels per load), or end if none */
static inline int64_t book_occ_next(const uint64_t *occ, int64_t k, int64_t end) {
    if (k >= end) return end;
    int64_t w = k >> 6;
    const int64_t wend = (end + 63) >> 6;
    uint64_t bits = occ[w] & (~0ULL << (k & 63));
    if (bits) {
        const int64_t idx = (w << 6) + __builtin_ctzll(bits);
        return idx < end ? idx : end;
    }
    for (w++; w < wend; w++) {
        bits = occ[w];
        if (bits) {
            const int64_t idx = (w << 6) + __builtin_ctzll(bits);
            return idx < end ? idx : end;
        }
    }
    return end;
}

#define BOOK_IDX(idx, wide, k) ((wide) ? (int64_t)((const uint32_t *)(idx))[k] : (int64_t)((const uint16_t *)(idx))[k])

/* Pass 1's selectors from the kinds (7.6: 0 delta, 1 wipe, 2 undo, 3 same; the lane gives item 0 for every kind but
   a delta): s0 = the slot the new value starts from (delta and same: current; wipe: the zero slot; undo: previous),
   written over the kinds; s1 = the slot the previous value is taken from (same: previous, else current). One pass
   of byte compares that vectorizes. */
static void book_kind_slots(uint8_t *k, uint8_t *s1, int64_t n) {
    for (int64_t i = 0; i < n; i++) {
        const uint8_t v = k[i];
        s1[i] = (uint8_t)(v == 3);
        k[i] = (uint8_t)(((v == 1) << 1) | (v == 2));
    }
}

/* Pass 1 for rows [i0, i1) of one state column: per row two loads at slots the row selects, the item added, two stores
   into the level's slots and one into the output. No branch and no select on the kind (mixed row by row); a level
   listed twice is still right, since the core commits stores in order. */
static inline __attribute__((always_inline)) void book_sizes_rows(const void *idx, const int wide, int64_t i0,
                                                                   int64_t i1, const int64_t *rr, const uint8_t *s0,
                                                                   const uint8_t *s1, int64_t *cp, int64_t *out) {
    for (int64_t i = i0; i < i1; i++) {
        const int64_t n4 = BOOK_SLOTS * BOOK_IDX(idx, wide, i);
        const int64_t nv = (int64_t)((uint64_t)cp[n4 + s0[i]] + (uint64_t)rr[i]);
        const int64_t pv = cp[n4 + s1[i]];
        cp[n4 + 1] = pv;
        cp[n4] = nv;
        out[i] = nv;
    }
}

/* Pass 1 of a block: sizes of every wanted state column; with snapshot messages, message by message, and after a
   clearing message every level that rests and that the message did not list is cleared in every state column
   (7.7) and written to J->clr. A clearing message that lists exactly the levels of the clearing message before it
   clears nothing (every resting level is one of them): its rows are replayed with no stamps and no search. */
static inline __attribute__((always_inline)) void book_sizes_t(BookJob *J, const int wide) {
    const int64_t T = J->L->T;
    int64_t *cp[MAX_STATE_COLS], *out[MAX_STATE_COLS];
    uint8_t *s0[MAX_STATE_COLS], *s1[MAX_STATE_COLS];
    for (int sc = 0; sc < J->S; sc++) {
        cp[sc] = J->val + BOOK_SLOTS * sc * T;
        out[sc] = J->sout[sc] ? J->sout[sc] : J->sres[sc];
        s0[sc] = J->sspc[sc];
        s1[sc] = J->sspc1[sc];
        if (J->sres[sc]) book_kind_slots(s0[sc], s1[sc], J->n_child);
    }
    if (!J->snap) {
        for (int sc = 0; sc < J->S; sc++)
            if (J->sres[sc]) book_sizes_rows(J->idx, wide, 0, J->n_child, J->sres[sc], s0[sc], s1[sc], cp[sc], out[sc]);
        return;
    }
    int64_t nrest = 0;
    int all_rest = 0; /* 1 when candidate resting set grew past T: scan 0..T once instead of tracking duplicates */
    for (int64_t n = 0; n < T; n++) if (cp[0][BOOK_SLOTS * n] > 0) J->rest[nrest++] = (uint32_t)n;
    memset(J->stamp, 0, sizeof(uint32_t) * (size_t)(T ? T : 1));
    int64_t pos = 0, nclr = 0, last_s = 0, last_c = -1; /* last_c >= 0: rest equals the list of the clearing message
                                                           before, rows [last_s, last_s + last_c) */
    for (int64_t m = 0; m < J->n_parent; m++) {
        /* the run of messages up to the next clearing one: their rows in one pass, and into the list of levels
           that may rest */
        int64_t run = 0, mc = m;
        for (; mc < J->n_parent && J->snap[mc] == 0; mc++) run += J->mrows[mc];
        if (run > 0) {
            for (int sc = 0; sc < J->S; sc++)
                if (J->sres[sc]) book_sizes_rows(J->idx, wide, pos, pos + run, J->sres[sc], s0[sc], s1[sc], cp[sc], out[sc]);
            if (!all_rest) {
                if (!J->rep && nrest + run >= T) all_rest = 1;
                else for (int64_t i = pos; i < pos + run; i++) J->rest[nrest++] = (uint32_t)BOOK_IDX(J->idx, wide, i);
            }
            pos += run;
            last_c = -1;
        }
        if (mc == J->n_parent) break;
        m = mc;
        const int64_t cm = J->mrows[m];
        for (int sc = 0; sc < J->S; sc++)
            if (J->sres[sc]) book_sizes_rows(J->idx, wide, pos, pos + cm, J->sres[sc], s0[sc], s1[sc], cp[sc], out[sc]);
        if (cm == last_c &&
                   !memcmp((const uint8_t *)J->idx + (wide ? 4 : 2) * pos, (const uint8_t *)J->idx + (wide ? 4 : 2) * last_s,
                           (size_t)cm * (wide ? 4 : 2))) {
            last_s = pos; /* the same levels as the clearing message before: nothing to clear, the list stays */
        } else {
            const uint32_t tag = (uint32_t)(m + 1); /* a block has at most 2^24 messages */
            for (int64_t i = pos; i < pos + cm; i++) J->stamp[BOOK_IDX(J->idx, wide, i)] = tag;
            if (all_rest) {
                for (int64_t n = 0; n < T; n++) {
                    if (J->stamp[n] == tag || cp[0][BOOK_SLOTS * n] <= 0) continue;
                    for (int sc = 0; sc < J->S; sc++) {
                        if (sc > 0 && !J->sres[sc]) continue;
                        cp[sc][BOOK_SLOTS * n + 1] = cp[sc][BOOK_SLOTS * n];
                        cp[sc][BOOK_SLOTS * n] = 0;
                    }
                    J->clr[2 * nclr] = (uint32_t)m;
                    J->clr[2 * nclr + 1] = (uint32_t)n;
                    nclr++;
                }
            } else {
                for (int64_t j = 0; j < nrest; j++) {
                    const uint32_t n = J->rest[j];
                    if (J->stamp[n] == tag || cp[0][BOOK_SLOTS * (int64_t)n] <= 0) continue;
                    for (int sc = 0; sc < J->S; sc++) {
                        if (sc > 0 && !J->sres[sc]) continue;
                        cp[sc][BOOK_SLOTS * (int64_t)n + 1] = cp[sc][BOOK_SLOTS * (int64_t)n];
                        cp[sc][BOOK_SLOTS * (int64_t)n] = 0;
                    }
                    J->clr[2 * nclr] = (uint32_t)m;
                    J->clr[2 * nclr + 1] = n;
                    nclr++;
                }
            }
            nrest = 0; /* the levels that rest now are among the message's own */
            all_rest = !J->rep && cm >= T;
            if (!all_rest)
                for (int64_t i = pos; i < pos + cm; i++) J->rest[nrest++] = (uint32_t)BOOK_IDX(J->idx, wide, i);
            last_s = pos;
            last_c = cm;
        }
        pos += cm;
    }
    J->n_clr = nclr;
}

/* Emit the top dcap resting levels of one side [start, end) into px_dst/qty_dst (int64 ticks or directly as double
   when as_float, avoiding a second pass over the output). Uses the L1 occupancy bitset when present (64 empty levels
   per load via ctzll). Returns the cutoff index `last`: index of the dcap-th resting level, or end - 1 if fewer than
   dcap levels rest (so any update at n <= last on that side marks the side dirty). */
static inline __attribute__((always_inline)) int64_t
book_emit_side(const int64_t *tab, const double *tab_f64, const int64_t *cur, const uint64_t *occ, int64_t start,
               int64_t end, int64_t end0, int32_t dcap, const int is_bid, const int as_float, uint8_t qty_scale,
               const int use_neon, void *px_dst, void *qty_dst) {
    int64_t lv[64], qt[64];
    int32_t d = 0;
    if (occ) {
        if (start < end) {
            int64_t w = start >> 6;
            const int64_t wend = (end + 63) >> 6;
            uint64_t bits = occ[w] & (~0ULL << (start & 63));
            for (;;) {
                while (bits) {
                    const int64_t idx = (w << 6) + __builtin_ctzll(bits);
                    if (idx >= end) goto collected;
                    bits &= bits - 1;
                    lv[d] = idx;
                    qt[d] = cur[idx];
                    if (++d == dcap) goto collected;
                }
                if (++w >= wend) break;
                bits = occ[w];
            }
        }
    collected:;
    } else {
        for (int64_t k = start; d < dcap && k < end;) {
            lv[d] = k;
            qt[d] = cur[k];
            d++;
            if (d < dcap) k = book_rest_above_isa(cur, k, end, use_neon);
        }
    }
    if (!as_float) {
        int64_t *px = (int64_t *)px_dst, *qy = (int64_t *)qty_dst;
        if (d > 0) {
            if (is_bid) {
                const int64_t *t0 = tab + end0 - 1;
                for (int32_t j = 0; j < d; j++) { px[j] = t0[-lv[j]]; qy[j] = qt[j]; }
            } else {
                for (int32_t j = 0; j < d; j++) { px[j] = tab[lv[j]]; qy[j] = qt[j]; }
            }
        }
        for (int32_t j = d; j < dcap; j++) { px[j] = INT64_MIN; qy[j] = 0; }
    } else {
        double *px = (double *)px_dst, *qy = (double *)qty_dst;
        if (d > 0) {
            if (is_bid) {
                const double *t0 = tab_f64 + end0 - 1;
                for (int32_t j = 0; j < d; j++) px[j] = t0[-lv[j]];
            } else {
                for (int32_t j = 0; j < d; j++) px[j] = tab_f64[lv[j]];
            }
            book_f64_from_i64(qt, d, qty_scale, qy);
        }
        for (int32_t j = d; j < dcap; j++) { px[j] = NAN; qy[j] = 0.0; }
    }
    return (d == dcap) ? lv[dcap - 1] : (end - 1);
}

#define BOOK_OCC_SET(occ, n, r_)                                                                                       \
    do {                                                                                                               \
        if (occ) {                                                                                                     \
            const uint64_t bit_ = 1ULL << ((n) & 63);                                                                  \
            uint64_t *ow_ = &(occ)[(n) >> 6];                                                                          \
            *ow_ = (*ow_ & ~bit_) | ((r_) ? bit_ : 0ULL);                                                              \
        }                                                                                                              \
    } while (0)

/* One row of pass 2: the store, occupancy bit, dirty cutoff flags, best of each side by select, and rare best walk. */
#define BOOK_STEP_V(bk, occ, n, v, b0, b1, end0, off1, end1, last0, last1, bd, ad, use_neon)                           \
    do {                                                                                                               \
        (bk)[n] = (v);                                                                                                 \
        const int r_ = (v) > 0;                                                                                        \
        BOOK_OCC_SET(occ, n, r_);                                                                                      \
        (bd) |= ((n) <= (last0));                                                                                      \
        (ad) |= ((n) >= (off1)) & ((n) <= (last1));                                                                    \
        b0 = (r_ & ((n) < b0)) ? (n) : b0; /* b0 <= end0 <= any number of group 1 */                                   \
        b1 = (r_ & ((n) >= (off1)) & ((n) < b1)) ? (n) : b1;                                                           \
        if (__builtin_expect((!r_) & (((n) == b0) | ((n) == b1)), 0)) {                                                \
            if ((n) == b0 && (n) < (end0))                                                                             \
                b0 = (occ) ? book_occ_next((occ), b0 + 1, end0) : book_rest_above_isa((bk), b0, end0, (use_neon));     \
            if ((n) == b1 && (n) < (end1))                                                                             \
                b1 = (occ) ? book_occ_next((occ), b1 + 1, end1) : book_rest_above_isa((bk), b1, end1, (use_neon));     \
        }                                                                                                              \
    } while (0)

/* Pass 2: the arrays applied message by message with dirty-side cutoff tracking (untouched sides memcpy from m - 1),
   L1 occupancy bitset for sparse/deep walks, direct float64 emission when as_float, and AVX2/NEON batch checks
   (skipping batch setup and dummy stores for short messages cm < 4). */
static inline __attribute__((always_inline)) void book_apply_view_t(BookJob *J, const int wide) {
    const LevelLayout *L = J->L;
    const DepthSink *v = J->view;
    const int32_t dk = v->depth_k, dcap = dk <= 64 ? dk : 64;
    const int as_float = v->as_float != 0;
    const uint8_t qty_scale = J->qty_scale;
    const int64_t T = L->T, end0 = L->cnt[0];
    const int64_t off1 = L->off[1], end1 = L->off[1] + L->cnt[1];
    const int64_t *sz = J->sout[0] ? J->sout[0] : J->sres[0];
    int64_t *bk = J->bk;
    bk[T] = 0;
    const int use_neon = isa() == ISA_NEON;
    (void)use_neon;
    uint64_t occ_stack[1025];
    uint64_t *occ_heap = NULL, *occ = NULL;
    if (T > 0 && (dcap >= 8 || T > 2 * (int64_t)dcap)) {
        const int64_t nwords = (T + 63) >> 6;
        if (nwords <= 1024) {
            occ = occ_stack;
            memset(occ, 0, (size_t)nwords * sizeof(uint64_t));
        } else {
            occ_heap = (uint64_t *)calloc((size_t)nwords, sizeof(uint64_t));
            occ = occ_heap;
        }
        if (occ) {
            for (int64_t n = 0; n < T; n++)
                if (bk[n] > 0) occ[n >> 6] |= 1ULL << (n & 63);
        }
    }
    int64_t b0 = occ ? book_occ_next(occ, 0, end0)
                     : (end0 > 0 && bk[0] > 0 ? 0 : (end0 > 0 ? book_rest_above_isa(bk, 0, end0, use_neon) : 0));
    int64_t b1 = occ ? book_occ_next(occ, off1, end1)
                     : (off1 < end1 && bk[off1] > 0 ? off1 : book_rest_above_isa(bk, off1, end1, use_neon));
    int64_t last0 = end0 - 1, last1 = end1 - 1;
    int bid_dirty = 1, ask_dirty = 1; /* message 0 always writes both sides */
    int64_t pos = 0, ci = 0;
#if defined(AURA_X86) && defined(AURA_VARIANT)
    const __m256i iota = _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7), z = _mm256_setzero_si256();
    const __m256i vend0 = _mm256_set1_epi32((int)(end0 - 1));
#elif defined(AURA_ARM64)
    const int64x2_t z64 = vdupq_n_s64(0);
    const uint32x4_t vend0_u32 = vdupq_n_u32((uint32_t)end0);
#endif
    for (int64_t m = 0; m < J->n_parent; m++) {
        const int64_t cm = J->mrows[m];
#if defined(AURA_X86) && defined(AURA_VARIANT)
        if (cm < 4) {
            for (int64_t i = pos; i < pos + cm; i++) {
                const int64_t n = BOOK_IDX(J->idx, wide, i), vv = sz[i];
                BOOK_STEP_V(bk, occ, n, vv, b0, b1, end0, off1, end1, last0, last1, bid_dirty, ask_dirty, use_neon);
            }
        } else {
            for (int64_t c0 = pos; c0 < pos + cm; c0 += 8) {
                const int64_t cn = pos + cm - c0 < 8 ? pos + cm - c0 : 8;
                if (__builtin_expect(c0 + 8 > J->n_child, 0)) {
                    for (int64_t i = c0; i < c0 + cn; i++) {
                        const int64_t n = BOOK_IDX(J->idx, wide, i), vv = sz[i];
                        BOOK_STEP_V(bk, occ, n, vv, b0, b1, end0, off1, end1, last0, last1, bid_dirty, ask_dirty, use_neon);
                    }
                    continue;
                }
                __m256i x = wide ? _mm256_loadu_si256((const __m256i *)((const uint32_t *)J->idx + c0))
                                 : _mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)((const uint16_t *)J->idx + c0)));
                __m256i ra = _mm256_cmpgt_epi64(_mm256_loadu_si256((const __m256i *)(sz + c0)), z);
                __m256i rb = _mm256_cmpgt_epi64(_mm256_loadu_si256((const __m256i *)(sz + c0 + 4)), z);
                __m256i rs = _mm256_permute4x64_epi64(_mm256_packs_epi32(ra, rb), 0xD8);
                __m256i live = _mm256_cmpgt_epi32(_mm256_set1_epi32((int)cn), iota);
                __m256i cur = _mm256_blendv_epi8(_mm256_set1_epi32((int)b0), _mm256_set1_epi32((int)b1),
                                                 _mm256_cmpgt_epi32(x, vend0));
                __m256i hit = _mm256_or_si256(_mm256_and_si256(rs, _mm256_cmpgt_epi32(cur, x)),
                                              _mm256_andnot_si256(rs, _mm256_cmpeq_epi32(cur, x)));
                if (__builtin_expect(_mm256_testz_si256(hit, live), 1)) {
                    for (int64_t j = 0; j < cn; j++) {
                        const int64_t n = BOOK_IDX(J->idx, wide, c0 + j), vv = sz[c0 + j];
                        bk[n] = vv;
                        BOOK_OCC_SET(occ, n, vv > 0);
                        bid_dirty |= (n <= last0);
                        ask_dirty |= (n >= off1) & (n <= last1);
                    }
                } else {
                    for (int64_t i = c0; i < c0 + cn; i++) {
                        const int64_t n = BOOK_IDX(J->idx, wide, i), vv = sz[i];
                        BOOK_STEP_V(bk, occ, n, vv, b0, b1, end0, off1, end1, last0, last1, bid_dirty, ask_dirty, use_neon);
                    }
                }
            }
        }
#elif defined(AURA_ARM64)
        if (!use_neon || cm < 4) {
            for (int64_t i = pos; i < pos + cm; i++) {
                const int64_t n = BOOK_IDX(J->idx, wide, i), vv = sz[i];
                BOOK_STEP_V(bk, occ, n, vv, b0, b1, end0, off1, end1, last0, last1, bid_dirty, ask_dirty, use_neon);
            }
        } else {
            for (int64_t c0 = pos; c0 < pos + cm; c0 += 4) {
                const int64_t cn = pos + cm - c0 < 4 ? pos + cm - c0 : 4;
                if (__builtin_expect(c0 + 4 > J->n_child, 0)) {
                    for (int64_t i = c0; i < c0 + cn; i++) {
                        const int64_t n = BOOK_IDX(J->idx, wide, i), vv = sz[i];
                        BOOK_STEP_V(bk, occ, n, vv, b0, b1, end0, off1, end1, last0, last1, bid_dirty, ask_dirty, use_neon);
                    }
                    continue;
                }
                const uint32x4_t x = wide ? vld1q_u32((const uint32_t *)J->idx + c0)
                                          : vmovl_u16(vld1_u16((const uint16_t *)J->idx + c0));
                const uint64x2_t ra = vcgtq_s64(vld1q_s64(sz + c0), z64);
                const uint64x2_t rb = vcgtq_s64(vld1q_s64(sz + c0 + 2), z64);
                const uint32x4_t rs = vmovn_high_u64(vmovn_u64(ra), rb);
                const uint32x4_t live = vld1q_u32(FUSED_MASK8 + 8 - (int)cn);
                const uint32x4_t cur = vbslq_u32(vcgeq_u32(x, vend0_u32), vdupq_n_u32((uint32_t)b1), vdupq_n_u32((uint32_t)b0));
                const uint32x4_t hit = vorrq_u32(vandq_u32(rs, vcltq_u32(x, cur)), vbicq_u32(vceqq_u32(x, cur), rs));
                if (__builtin_expect(vmaxvq_u32(vandq_u32(hit, live)) == 0, 1)) {
                    for (int64_t j = 0; j < cn; j++) {
                        const int64_t n = BOOK_IDX(J->idx, wide, c0 + j), vv = sz[c0 + j];
                        bk[n] = vv;
                        BOOK_OCC_SET(occ, n, vv > 0);
                        bid_dirty |= (n <= last0);
                        ask_dirty |= (n >= off1) & (n <= last1);
                    }
                } else {
                    for (int64_t i = c0; i < c0 + cn; i++) {
                        const int64_t n = BOOK_IDX(J->idx, wide, i), vv = sz[i];
                        BOOK_STEP_V(bk, occ, n, vv, b0, b1, end0, off1, end1, last0, last1, bid_dirty, ask_dirty, use_neon);
                    }
                }
            }
        }
#else
        for (int64_t i = pos; i < pos + cm; i++) {
            const int64_t n = BOOK_IDX(J->idx, wide, i), vv = sz[i];
            BOOK_STEP_V(bk, occ, n, vv, b0, b1, end0, off1, end1, last0, last1, bid_dirty, ask_dirty, use_neon);
        }
#endif
        if (__builtin_expect(ci < J->n_clr && J->clr[2 * ci] == (uint32_t)m, 0)) {
            /* the levels this snapshot message cleared (pass 1's list) */
            for (; ci < J->n_clr && J->clr[2 * ci] == (uint32_t)m; ci++) {
                const int64_t c = (int64_t)J->clr[2 * ci + 1];
                bk[c] = 0;
                if (occ) occ[c >> 6] &= ~(1ULL << (c & 63));
                bid_dirty |= (c <= last0);
                ask_dirty |= (c >= off1) & (c <= last1);
            }
            if (b0 < end0 && bk[b0] <= 0)
                b0 = occ ? book_occ_next(occ, b0 + 1, end0) : book_rest_above_isa(bk, b0, end0, use_neon);
            if (b1 < end1 && bk[b1] <= 0)
                b1 = occ ? book_occ_next(occ, b1 + 1, end1) : book_rest_above_isa(bk, b1, end1, use_neon);
        }
        const int64_t base = (J->p_row0 + m) * dk;
        uint8_t *bp = (uint8_t *)v->bid_px + 8 * base, *bq = (uint8_t *)v->bid_qty + 8 * base;
        uint8_t *ap = (uint8_t *)v->ask_px + 8 * base, *aq = (uint8_t *)v->ask_qty + 8 * base;
        if (bid_dirty) {
            last0 = book_emit_side(J->tab, J->tab_f64, bk, occ, b0, end0, end0, dcap, 1, as_float, qty_scale, use_neon, bp, bq);
        } else {
            memcpy(bp, bp - 8 * dk, (size_t)dcap * 8);
            memcpy(bq, bq - 8 * dk, (size_t)dcap * 8);
        }
        if (ask_dirty) {
            last1 = book_emit_side(J->tab, J->tab_f64, bk, occ, b1, end1, end0, dcap, 0, as_float, qty_scale, use_neon, ap, aq);
        } else {
            memcpy(ap, ap - 8 * dk, (size_t)dcap * 8);
            memcpy(aq, aq - 8 * dk, (size_t)dcap * 8);
        }
        bid_dirty = 0;
        ask_dirty = 0;
        pos += cm;
    }
    free(occ_heap);
}
#undef BOOK_OCC_SET
#undef BOOK_STEP_V

/* ---- Replay arrays: the apply with the best bid and ask after every row (docs/replay.md) ---------------------
   A block's arrays: per row an index (the price level number in the replay's numbering, 16 or 32 bits) and a size
   (32 bits when every size of the block fits, else 64); index < nb is a bid, nb <= index < nt an ask; on both sides
   the best is the lowest resting index. The book is an array of nt + 9 sizes: index nt is a spare level that only
   rows past a batch's end write, and 8 readable entries follow it. b0 == nb means no bid, b1 == nt no ask. */
#ifndef AURA_VARIANT /* types and data: once, in the baseline pass (see csrc/aura.c) */
typedef struct {
    const void *idx, *size;
    int         iw, vw;    /* 16 or 32; 32 or 64 */
    int64_t     nb, nt;
    void       *bk;
    int64_t     b0, b1;    /* best levels */
    int64_t     q0, q1;    /* sizes at them (0 when the side is empty) */
} RArr;
#endif

#define RA_IDX(A, iw, i) ((iw) == 16 ? (int64_t)((const uint16_t *)(A)->idx)[i] : (int64_t)((const uint32_t *)(A)->idx)[i])
#define RA_SZ(A, vw, i) ((vw) == 32 ? (int64_t)((const uint32_t *)(A)->size)[i] : ((const int64_t *)(A)->size)[i])
#define RA_BK(A, vw, n) ((vw) == 32 ? (int64_t)((const uint32_t *)(A)->bk)[n] : ((const int64_t *)(A)->bk)[n])
#define RA_SET(A, vw, n, v)                                                                                         \
    do {                                                                                                            \
        if ((vw) == 32) ((uint32_t *)(A)->bk)[n] = (uint32_t)(v);                                                   \
        else ((int64_t *)(A)->bk)[n] = (v);                                                                         \
    } while (0)

/* the next resting level above k and below end (end if none) */
static inline __attribute__((always_inline)) int64_t rarr_above(const RArr *A, const int vw, int64_t k, int64_t end) {
#if defined(AURA_X86) && defined(AURA_VARIANT)
    if (vw == 32) { /* 8 levels per load; the loop goes round only across 8 empty levels */
        const uint32_t *bk = (const uint32_t *)A->bk;
        for (;;) {
            const int64_t lim = end - k - 1;
            if (lim <= 0) return end;
            __m256i w = _mm256_loadu_si256((const __m256i *)(bk + k + 1)); /* readable: nt + 9 entries */
            unsigned msk = ~(unsigned)_mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(w, _mm256_setzero_si256()))) & 0xFFu;
            msk &= lim >= 8 ? 0xFFu : ((1u << lim) - 1);
            if (__builtin_expect(msk != 0, 1)) return k + 1 + __builtin_ctz(msk);
            k += 8;
        }
    }
    return book_rest_above((const int64_t *)A->bk, k, end);
#elif defined(AURA_ARM64)
    if (isa() == ISA_NEON) {
        if (vw == 32) {
            const uint32_t *bk = (const uint32_t *)A->bk;
            const uint32x4_t zero = vdupq_n_u32(0);
            const uint32x4_t w4 = {1u, 2u, 4u, 8u};
            for (;;) {
                const int64_t lim = end - k - 1;
                if (lim <= 0) return end;
                const uint32x4_t nz = vcgtq_u32(vld1q_u32(bk + k + 1), zero);
                unsigned msk = (unsigned)vaddvq_u32(vandq_u32(nz, w4));
                msk &= lim >= 4 ? 0xFu : ((1u << lim) - 1u);
                if (__builtin_expect(msk != 0, 1)) return k + 1 + __builtin_ctz(msk);
                k += 4;
                while (k + 1 + 16 <= end) {
                    const uint32_t *q = bk + k + 1;
                    const uint32x4_t any = vorrq_u32(vorrq_u32(vld1q_u32(q), vld1q_u32(q + 4)),
                                                     vorrq_u32(vld1q_u32(q + 8), vld1q_u32(q + 12)));
                    if (vmaxvq_u32(any)) break;
                    k += 16;
                }
            }
        }
        return book_rest_above_isa((const int64_t *)A->bk, k, end, 1);
    }
    if (vw == 64) return book_rest_above_isa((const int64_t *)A->bk, k, end, 0);
    do k++; while (k < end && RA_BK(A, vw, k) <= 0);
    return k < end ? k : end;
#else
    if (vw == 64) return book_rest_above((const int64_t *)A->bk, k, end);
    do k++; while (k < end && RA_BK(A, vw, k) <= 0);
    return k < end ? k : end;
#endif
}

/* Non-inline entry for reader.c's aura_replay_book_top to walk with the active SIMD variant */
static int64_t rarr_above_call(const RArr *A, int vw, int64_t k, int64_t end) {
    return vw == 32 ? rarr_above(A, 32, k, end) : rarr_above(A, 64, k, end);
}

/* After clears (which only empty levels): a best that emptied walks upward from where it was */
static inline __attribute__((always_inline)) void rarr_refix(RArr *A, const int vw) {
    if (A->b0 < A->nb && RA_BK(A, vw, A->b0) <= 0) A->b0 = rarr_above(A, vw, A->b0, A->nb);
    if (A->b1 < A->nt && RA_BK(A, vw, A->b1) <= 0) A->b1 = rarr_above(A, vw, A->b1, A->nt);
    A->q0 = A->b0 < A->nb ? RA_BK(A, vw, A->b0) : 0;
    A->q1 = A->b1 < A->nt ? RA_BK(A, vw, A->b1) : 0;
}

/* The best levels and their sizes from the book as it stands (after loading a starting book) */
static inline __attribute__((always_inline)) void rarr_rebest(RArr *A, const int vw) {
    A->b0 = A->nb > 0 && RA_BK(A, vw, 0) > 0 ? 0 : (A->nb > 0 ? rarr_above(A, vw, 0, A->nb) : 0);
    A->b1 = A->nb < A->nt && RA_BK(A, vw, A->nb) > 0 ? A->nb : rarr_above(A, vw, A->nb, A->nt);
    A->q0 = A->b0 < A->nb ? RA_BK(A, vw, A->b0) : 0;
    A->q1 = A->b1 < A->nt ? RA_BK(A, vw, A->b1) : 0;
}

/* One row at a time (the one-by-one apply: a caller stepping a row, the scalar pass, the rows a batch cannot take):
   the public inline step of aura.h (aura_step, aura_step64), so the library's one-by-one loop and a caller's own
   loop are the same code. Its state marks an empty bid side with nt; the outputs and RArr use nb. With outputs,
   the best of each side after every row. */
static inline __attribute__((always_inline)) void rarr_rows_scalar(RArr *A, const int iw, const int vw, int64_t i0,
                                                                    int64_t i1, uint32_t *ob, uint32_t *oa, void *oq0,
                                                                    void *oq1, const int out) {
    const int64_t nb = A->nb, nt = A->nt, len = i1 - i0;
    const uint16_t *ix16 = (const uint16_t *)A->idx + i0;
    const uint32_t *ix32 = (const uint32_t *)A->idx + i0;
    if (vw == 32) {
        AuraStep s = {(uint32_t *)A->bk, A->b0 < nb ? A->b0 : nt, A->b1, A->q0, A->q1, nb, nt};
        const uint32_t *sz = (const uint32_t *)A->size + i0;
        uint32_t *p0 = (uint32_t *)oq0, *p1 = (uint32_t *)oq1;
        for (int64_t k = 0; k < len; k++) {
            aura_step(&s, iw == 16 ? (uint32_t)ix16[k] : ix32[k], sz[k]);
            if (out) {
                ob[k] = (uint32_t)(s.bid < nb ? s.bid : nb);
                oa[k] = (uint32_t)s.ask;
                p0[k] = (uint32_t)s.bid_size;
                p1[k] = (uint32_t)s.ask_size;
            }
        }
        A->b0 = s.bid < nb ? s.bid : nb; A->b1 = s.ask; A->q0 = s.bid_size; A->q1 = s.ask_size;
    } else {
        AuraStep64 s = {(int64_t *)A->bk, A->b0 < nb ? A->b0 : nt, A->b1, A->q0, A->q1, nb, nt};
        const int64_t *sz = (const int64_t *)A->size + i0;
        int64_t *p0 = (int64_t *)oq0, *p1 = (int64_t *)oq1;
        for (int64_t k = 0; k < len; k++) {
            aura_step64(&s, iw == 16 ? (uint32_t)ix16[k] : ix32[k], sz[k]);
            if (out) {
                ob[k] = (uint32_t)(s.bid < nb ? s.bid : nb);
                oa[k] = (uint32_t)s.ask;
                p0[k] = s.bid_size;
                p1[k] = s.ask_size;
            }
        }
        A->b0 = s.bid < nb ? s.bid : nb; A->b1 = s.ask; A->q0 = s.bid_size; A->q1 = s.ask_size;
    }
}

#if defined(AURA_X86) && defined(AURA_VARIANT)
/* Rows [i0, i1) of a block with 16-bit indexes, 32-bit sizes and fewer than 65,536 levels, 8 rows per step. Both
   sides sit in one register of 16 x 16 bits (bids in the low 128 bits, asks in the high 128; the step's 8 indexes
   in both halves). A row with size on its side below the running best lowers it: a running minimum over the lanes,
   no branch. The size at the best after row j is the size of the last row k <= j that wrote the best of its own
   moment (that is also the last row that wrote the best after row j: a row that lowers the best writes that level
   itself), else the size before the step. The one branch is a row that empties the running best (a few percent of
   steps): its path is out of line (rarr_rare_avx2), so the loop keeps its values in registers. */
/* The rare step: row f is the first of the step at i whose size is 0 at its side's running best (em: the emptying
   mask, 2 bits per row and half; bv: the bests after each row as if no row emptied one). Rows 0 .. f are stored
   (the later ones write the spare level nt, which is reset: no loop on f), the side's best walks upward from the
   emptied level on the book after row f, and row f's outputs are written. The rows after f that each empty their
   side's new best (a message that takes several best levels away, one after the other) are applied here too, one
   by one. The bests and their sizes after the last row applied go to A; returns the rows applied (the step
   restarts after them). */
__attribute__((noinline, cold)) static int64_t rarr_rare_avx2(RArr *A, int64_t i, unsigned em, __m256i bv, uint32_t *ob,
                                                             uint32_t *oa, uint32_t *oq0, uint32_t *oq1) {
    const uint16_t *ix = (const uint16_t *)A->idx + i;
    const uint32_t *sz = (const uint32_t *)A->size + i;
    uint32_t *bk = (uint32_t *)A->bk;
    const int64_t nb = A->nb, nt = A->nt;
    const int f = __builtin_ctz((em | (em >> 16)) & 0xFFFFu) >> 1;
    for (int j = 0; j < 8; j++) bk[j <= f ? ix[j] : nt] = sz[j];
    bk[nt] = 0;
    _Alignas(32) uint16_t tb[16];
    _mm256_store_si256((__m256i *)tb, bv);
    int64_t n0 = tb[f] == 0xFFFF ? nb : tb[f], n1 = tb[8 + f];
    if ((em >> 16 >> (2 * f)) & 1) n1 = rarr_above(A, 32, n1, nt);
    else n0 = rarr_above(A, 32, n0, nb);
    uint32_t m0 = bk[n0 < nb ? n0 : nt], m1 = bk[n1];
    if (ob) { ob[f] = (uint32_t)n0; oa[f] = (uint32_t)n1; oq0[f] = m0; oq1[f] = m1; }
    int k = f + 1;
    for (; k < 8; k++) {
        const int64_t x = ix[k];
        if (sz[k] != 0 || (x != n0 && x != n1)) break;
        bk[x] = 0;
        if (x == n1) { n1 = rarr_above(A, 32, x, nt); m1 = bk[n1]; }
        else { n0 = rarr_above(A, 32, x, nb); m0 = bk[n0 < nb ? n0 : nt]; }
        if (ob) { ob[k] = (uint32_t)n0; oa[k] = (uint32_t)n1; oq0[k] = m0; oq1[k] = m1; }
    }
    A->b0 = n0; A->b1 = n1; A->q0 = m0; A->q1 = m1;
    return k;
}

static inline __attribute__((always_inline)) void rarr_rows_avx2(RArr *A, int64_t i0, int64_t i1, uint32_t *ob,
                                                                  uint32_t *oa, uint32_t *oq0, uint32_t *oq1,
                                                                  const int out) {
    const uint16_t *ix = (const uint16_t *)A->idx + i0; /* row i0 + o at offset o, as the outputs */
    const uint32_t *sz = (const uint32_t *)A->size + i0;
    uint32_t *bk = (uint32_t *)A->bk;
    const int64_t nb = A->nb, n = i1 - i0;
    const __m256i ones = _mm256_set1_epi16(-1), zero = _mm256_setzero_si256();
    const __m256i lo_ones = _mm256_setr_epi64x(-1, -1, 0, 0); /* the bid half */
    const __m256i vnb16 = _mm256_set1_epi16((short)nb);
    /* row j's position mark 0x8000 | j: sign-extended to 32 bits it is the vpermd index (low 3 bits) and the blend
       mask (bit 31) at once */
    const __m256i posm = _mm256_setr_epi16(-32768, -32767, -32766, -32765, -32764, -32763, -32762, -32761, -32768,
                                           -32767, -32766, -32765, -32764, -32763, -32762, -32761);
    const __m256i last16 = _mm256_setr_epi8(14, 15, 14, 15, 14, 15, 14, 15, 14, 15, 14, 15, 14, 15, 14, 15, 14, 15,
                                            14, 15, 14, 15, 14, 15, 14, 15, 14, 15, 14, 15, 14, 15);
    const __m256i seven = _mm256_set1_epi32(7);
    const __m256i vnb32 = _mm256_set1_epi32((int)nb); /* no bid (0xFFFF in the lanes) is written as nb */
    /* the best of each side as 16-bit lanes; an empty bid side is 0xFFFF (above every index: nt < 65536) */
#define RA_VBEST() _mm256_blend_epi32(_mm256_set1_epi16((short)A->b1), _mm256_set1_epi16((short)(A->b0 < nb ? A->b0 : 0xFFFF)), 0x0F)
    __m256i vb = RA_VBEST();
    __m256i vq0 = _mm256_set1_epi32((int)A->q0), vq1 = _mm256_set1_epi32((int)A->q1);
    int64_t o = 0;
    while (o + 8 <= n) {
        const __m256i xi = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)(ix + o)));
        const __m256i sv = _mm256_loadu_si256((const __m256i *)(sz + o));
        const __m256i z32 = _mm256_cmpeq_epi32(sv, zero);
        const __m256i z16 = _mm256_permute4x64_epi64(_mm256_packs_epi32(z32, z32), 0x88); /* size 0, both halves */
        const __m256i isask = _mm256_cmpeq_epi16(_mm256_subs_epu16(vnb16, xi), zero);  /* index >= nb (any nb) */
        const __m256i side = _mm256_xor_si256(isask, lo_ones); /* low half: bid rows; high half: ask rows */
        /* candidates: rows that rest on the half's side; the running minimum as a running maximum of ~index */
        __m256i y = _mm256_andnot_si256(_mm256_or_si256(xi, z16), side);
        y = _mm256_max_epu16(y, _mm256_slli_si256(y, 2));
        y = _mm256_max_epu16(y, _mm256_slli_si256(y, 4));
        y = _mm256_max_epu16(y, _mm256_slli_si256(y, 8));
        const __m256i bv = _mm256_min_epu16(_mm256_xor_si256(y, ones), vb); /* best after each row */
        /* a row of size 0 is no candidate, so the best after it is the best before it: the row empties the best
           when its index equals the best after it. The same compare marks the rows that wrote the best. */
        const __m256i eqv = _mm256_cmpeq_epi16(xi, bv);
        const unsigned em = (unsigned)_mm256_movemask_epi8(_mm256_and_si256(z16, eqv));
        __m256i pos = _mm256_and_si256(eqv, posm);
        pos = _mm256_max_epu16(pos, _mm256_slli_si256(pos, 2));
        pos = _mm256_max_epu16(pos, _mm256_slli_si256(pos, 4));
        pos = _mm256_max_epu16(pos, _mm256_slli_si256(pos, 8));
        const __m256i p0 = _mm256_cvtepi16_epi32(_mm256_castsi256_si128(pos)); /* 0xFFFF8000 | k, or 0: none */
        const __m256i p1 = _mm256_cvtepi16_epi32(_mm256_extracti128_si256(pos, 1));
        vq0 = _mm256_castps_si256(_mm256_blendv_ps(_mm256_castsi256_ps(vq0),
                                                   _mm256_castsi256_ps(_mm256_permutevar8x32_epi32(sv, p0)),
                                                   _mm256_castsi256_ps(p0)));
        vq1 = _mm256_castps_si256(_mm256_blendv_ps(_mm256_castsi256_ps(vq1),
                                                   _mm256_castsi256_ps(_mm256_permutevar8x32_epi32(sv, p1)),
                                                   _mm256_castsi256_ps(p1)));
        if (out) {
            _mm256_storeu_si256((__m256i *)(oq0 + o), vq0);
            _mm256_storeu_si256((__m256i *)(oq1 + o), vq1);
            _mm256_storeu_si256((__m256i *)(ob + o), _mm256_min_epu32(_mm256_cvtepu16_epi32(_mm256_castsi256_si128(bv)), vnb32));
            _mm256_storeu_si256((__m256i *)(oa + o), _mm256_cvtepu16_epi32(_mm256_extracti128_si256(bv, 1)));
        }
        if (__builtin_expect(em == 0, 1)) {
            for (int j = 0; j < 8; j++) bk[ix[o + j]] = sz[o + j];
            vb = _mm256_shuffle_epi8(bv, last16);
            vq0 = _mm256_permutevar8x32_epi32(vq0, seven);
            vq1 = _mm256_permutevar8x32_epi32(vq1, seven);
            o += 8;
        } else {
            o += rarr_rare_avx2(A, i0 + o, em, bv, out ? ob + o : NULL, out ? oa + o : NULL, out ? oq0 + o : NULL,
                                out ? oq1 + o : NULL);
            vb = RA_VBEST();
            vq0 = _mm256_set1_epi32((int)A->q0);
            vq1 = _mm256_set1_epi32((int)A->q1);
        }
    }
#undef RA_VBEST
    const uint16_t l0 = (uint16_t)_mm256_extract_epi16(vb, 0), l1 = (uint16_t)_mm256_extract_epi16(vb, 8);
    A->b0 = l0 == 0xFFFF ? nb : l0;
    A->b1 = l1;
    A->q0 = (uint32_t)_mm256_cvtsi256_si32(vq0);
    A->q1 = (uint32_t)_mm256_cvtsi256_si32(vq1);
    if (o < n) rarr_rows_scalar(A, 16, 32, i0 + o, i1, ob ? ob + o : NULL, oa ? oa + o : NULL, oq0 ? oq0 + o : NULL,
                                oq1 ? oq1 + o : NULL, out);
}
/* With and without the per-row outputs, each a function of its own: inlined into rarr_rows (with the scalar loops
   of every width) gcc ran out of registers and kept the output pointers and the emptying mask on the stack */
__attribute__((noinline)) static void rarr_rows_avx2_out(RArr *A, int64_t i0, int64_t i1, uint32_t *ob, uint32_t *oa,
                                                          uint32_t *oq0, uint32_t *oq1) {
    rarr_rows_avx2(A, i0, i1, ob, oa, oq0, oq1, 1);
}
__attribute__((noinline)) static void rarr_rows_avx2_noout(RArr *A, int64_t i0, int64_t i1) {
    rarr_rows_avx2(A, i0, i1, NULL, NULL, NULL, NULL, 0);
}
#endif

/* Rows [i0, i1) of the arrays applied to the book; with ob (then oa, oq0, oq1 too, i1 - i0 entries each, the sizes in
   the block's width) the best bid and ask level and their sizes after every row. Index outputs equal nb (no bid)
   or nt (no ask) on an empty side; the matching size is 0. */
static void rarr_rows(RArr *A, int64_t i0, int64_t i1, uint32_t *ob, uint32_t *oa, void *oq0, void *oq1) {
#if defined(AURA_X86) && defined(AURA_VARIANT)
    if (A->iw == 16 && A->vw == 32 && A->nt < 65536 && i1 - i0 >= 8) {
        if (ob) rarr_rows_avx2_out(A, i0, i1, ob, oa, (uint32_t *)oq0, (uint32_t *)oq1);
        else rarr_rows_avx2_noout(A, i0, i1);
        return;
    }
#endif
    const int w = (A->iw == 32) * 2 + (A->vw == 64);
    if (ob) {
        if (w == 0) rarr_rows_scalar(A, 16, 32, i0, i1, ob, oa, oq0, oq1, 1);
        else if (w == 1) rarr_rows_scalar(A, 16, 64, i0, i1, ob, oa, oq0, oq1, 1);
        else if (w == 2) rarr_rows_scalar(A, 32, 32, i0, i1, ob, oa, oq0, oq1, 1);
        else rarr_rows_scalar(A, 32, 64, i0, i1, ob, oa, oq0, oq1, 1);
    } else {
        if (w == 0) rarr_rows_scalar(A, 16, 32, i0, i1, NULL, NULL, NULL, NULL, 0);
        else if (w == 1) rarr_rows_scalar(A, 16, 64, i0, i1, NULL, NULL, NULL, NULL, 0);
        else if (w == 2) rarr_rows_scalar(A, 32, 32, i0, i1, NULL, NULL, NULL, NULL, 0);
        else rarr_rows_scalar(A, 32, 64, i0, i1, NULL, NULL, NULL, NULL, 0);
    }
}

#ifndef AURA_VARIANT /* used by the stepping helper (reader.c) only: once, in the baseline pass */
/* Load a starting book (nt sizes in the block's width) and find the best levels */
static void rarr_load(RArr *A, const void *start) {
    const size_t es = A->vw == 32 ? 4 : 8;
    memcpy(A->bk, start, es * (size_t)A->nt);
    memset((uint8_t *)A->bk + es * (size_t)A->nt, 0, es * 9);
    if (A->vw == 32) rarr_rebest(A, 32);
    else rarr_rebest(A, 64);
}

/* The levels a snapshot message cleared (the arrays' clear list) */
static void rarr_clear(RArr *A, const uint32_t *lv, int64_t n) {
    for (int64_t k = 0; k < n; k++) {
        if (A->vw == 32) ((uint32_t *)A->bk)[lv[k]] = 0;
        else ((int64_t *)A->bk)[lv[k]] = 0;
    }
    if (A->vw == 32) rarr_refix(A, 32);
    else rarr_refix(A, 64);
}
#endif

/* ---- Replay arrays with several values per level: the apply on a book of sources ------------------------------
   A block with values >= 2 (aura.h, AuraReplayBlock): every value array has the starting book in front of its
   rows, and the book is one source per index: the entry of the value arrays that holds the level's values (a row
   number, k - nt - 1 for the starting value of index k, -1 for nothing). A row is one store whatever the number of
   values. A level rests while value 0 at its source is above 0. src has nt + 9 entries: index nt is the spare
   level (-1 between steps), 8 readable entries follow it. */
#ifndef AURA_VARIANT /* types and data: once, in the baseline pass (see csrc/aura.c) */
typedef struct {
    const void *idx, *v0;  /* the rows' indexes; value 0 (v0[source]) */
    int         iw, vw;    /* 16 or 32; 32 or 64 */
    int64_t     nb, nt;
    int32_t    *src;
    int64_t     b0, b1;    /* best levels (nb: no bid, nt: no ask) */
    int64_t     s0, s1;    /* their sources (-1 on an empty side) */
} RSrc;
/* Further values wanted as arrays at both bests after every row of a call (32-bit values): value j's rows v[j]
   (v[j][source]), and where its values at the best bid (o0) and ask (o1) go, row for row with the call's outputs */
typedef struct {
    int             n;
    const uint32_t *v[MAX_STATE_COLS];
    uint32_t       *o0[MAX_STATE_COLS], *o1[MAX_STATE_COLS];
} RSrcX;
#endif

#define RS_V0(A, vw, s) ((vw) == 32 ? (int64_t)((const uint32_t *)(A)->v0)[s] : ((const int64_t *)(A)->v0)[s])

/* the next resting level above k and below end (end if none) */
static inline __attribute__((always_inline)) int64_t rsrc_above(const RSrc *A, const int vw, int64_t k, int64_t end) {
    do k++; while (k < end && RS_V0(A, vw, A->src[k]) <= 0);
    return k < end ? k : end;
}

/* One row at a time: the public inline step of aura.h (aura_stepv). out: 0 nothing, 1 the bests and their sizes,
   2 their sources too. */
static inline __attribute__((always_inline)) void rsrc_rows_scalar(RSrc *A, const int iw, const int vw, int64_t i0,
                                                                    int64_t i1, uint32_t *ob, uint32_t *oa, void *oq0,
                                                                    void *oq1, int32_t *os0, int32_t *os1, const int out) {
    const int64_t nb = A->nb, nt = A->nt;
    const uint16_t *ix16 = (const uint16_t *)A->idx;
    const uint32_t *ix32 = (const uint32_t *)A->idx;
    const uint32_t *z32 = (const uint32_t *)A->v0;
    const int64_t *z64 = (const int64_t *)A->v0;
    AuraStepV s = {A->src, A->v0, A->b0 < nb ? A->b0 : nt, A->b1, A->s0, A->s1, nb, nt, vw == 64};
    for (int64_t i = i0; i < i1; i++) {
        aura_stepv(&s, iw == 16 ? (uint32_t)ix16[i] : ix32[i], vw == 32 ? z32[i] != 0 : z64[i] > 0, i);
        if (out) {
            const int64_t k = i - i0;
            ob[k] = (uint32_t)(s.bid < nb ? s.bid : nb);
            oa[k] = (uint32_t)s.ask;
            if (vw == 32) { ((uint32_t *)oq0)[k] = z32[s.bid_src]; ((uint32_t *)oq1)[k] = z32[s.ask_src]; }
            else { ((int64_t *)oq0)[k] = z64[s.bid_src]; ((int64_t *)oq1)[k] = z64[s.ask_src]; }
            if (out == 2) { os0[k] = (int32_t)s.bid_src; os1[k] = (int32_t)s.ask_src; }
        }
    }
    A->b0 = s.bid < nb ? s.bid : nb; A->b1 = s.ask; A->s0 = s.bid_src; A->s1 = s.ask_src;
}

#if defined(AURA_X86) && defined(AURA_VARIANT)
/* The 8-row step of rarr_rows_avx2 (16-bit indexes, 32-bit value 0, fewer than 65,536 levels) on the book of
   sources: the levels, the emptying test and the sizes at the bests exactly as there; the source at each best after
   every row comes from the same position vector (the step's first row number plus the position: an add and a
   blend per side), and the 8 stores write row numbers. The rare step (rsrc_rare_avx2) is rarr_rare_avx2 with the
   walk on value 0 at each level's source. */
__attribute__((noinline, cold)) static int64_t rsrc_rare_avx2(RSrc *A, int64_t i, unsigned em, __m256i bv, uint32_t *ob,
                                                             uint32_t *oa, uint32_t *oq0, uint32_t *oq1, int32_t *os0,
                                                             int32_t *os1) {
    const uint16_t *ix = (const uint16_t *)A->idx + i;
    const uint32_t *v0 = (const uint32_t *)A->v0;
    int32_t *src = A->src;
    const int64_t nb = A->nb, nt = A->nt;
    const int f = __builtin_ctz((em | (em >> 16)) & 0xFFFFu) >> 1;
    for (int j = 0; j < 8; j++) src[j <= f ? ix[j] : nt] = (int32_t)(i + j);
    src[nt] = -1;
    _Alignas(32) uint16_t tb[16];
    _mm256_store_si256((__m256i *)tb, bv);
    int64_t n0 = tb[f] == 0xFFFF ? nb : tb[f], n1 = tb[8 + f];
    if ((em >> 16 >> (2 * f)) & 1) n1 = rsrc_above(A, 32, n1, nt);
    else n0 = rsrc_above(A, 32, n0, nb);
    int32_t m0 = src[n0 < nb ? n0 : nt], m1 = src[n1];
    int k = f;
    for (;;) {
        if (ob) { ob[k] = (uint32_t)n0; oa[k] = (uint32_t)n1; oq0[k] = v0[m0]; oq1[k] = v0[m1]; }
        if (os0) { os0[k] = m0; os1[k] = m1; }
        if (++k == 8) break;
        const int64_t x = ix[k];
        if (v0[i + k] != 0 || (x != n0 && x != n1)) break;
        src[x] = (int32_t)(i + k);
        if (x == n1) { n1 = rsrc_above(A, 32, x, nt); m1 = src[n1]; }
        else { n0 = rsrc_above(A, 32, x, nb); m0 = src[n0 < nb ? n0 : nt]; }
    }
    A->b0 = n0; A->b1 = n1; A->s0 = m0; A->s1 = m1;
    return k;
}

static inline __attribute__((always_inline)) void rsrc_rows_avx2(RSrc *A, int64_t i0, int64_t i1, uint32_t *ob,
                                                                  uint32_t *oa, uint32_t *oq0, uint32_t *oq1,
                                                                  int32_t *os0, int32_t *os1, const RSrcX *X,
                                                                  const int nx, const int out) {
    /* out: 0 nothing, 1 levels and sizes, 2 and sources, 3 and nx further values (X) at both bests. A further
       value costs no state: after a row its value at a best is the row's own (the best was set in this step: the
       step's 8 values permuted by position) or the one at the source the step started with (one load). */
    const uint32_t *xv[MAX_STATE_COLS];
    uint32_t *x0[MAX_STATE_COLS], *x1[MAX_STATE_COLS];
    for (int j = 0; j < nx; j++) { xv[j] = X->v[j]; x0[j] = X->o0[j]; x1[j] = X->o1[j]; }
    int64_t c0 = A->s0, c1 = A->s1; /* the sources at the step's start */
    const uint16_t *ix = (const uint16_t *)A->idx + i0; /* row i0 + o at offset o, as the outputs */
    const uint32_t *v0 = (const uint32_t *)A->v0, *sz = v0 + i0;
    int32_t *src = A->src;
    const int64_t nb = A->nb, n = i1 - i0;
    const __m256i ones = _mm256_set1_epi16(-1), zero = _mm256_setzero_si256();
    const __m256i lo_ones = _mm256_setr_epi64x(-1, -1, 0, 0); /* the bid half */
    const __m256i vnb16 = _mm256_set1_epi16((short)nb);
    const __m256i posm = _mm256_setr_epi16(-32768, -32767, -32766, -32765, -32764, -32763, -32762, -32761, -32768,
                                           -32767, -32766, -32765, -32764, -32763, -32762, -32761);
    const __m256i last16 = _mm256_setr_epi8(14, 15, 14, 15, 14, 15, 14, 15, 14, 15, 14, 15, 14, 15, 14, 15, 14, 15,
                                            14, 15, 14, 15, 14, 15, 14, 15, 14, 15, 14, 15, 14, 15);
    const __m256i seven = _mm256_set1_epi32(7), eight = _mm256_set1_epi32(8);
    const __m256i vnb32 = _mm256_set1_epi32((int)nb);
#define RS_VBEST() _mm256_blend_epi32(_mm256_set1_epi16((short)A->b1), _mm256_set1_epi16((short)(A->b0 < nb ? A->b0 : 0xFFFF)), 0x0F)
    __m256i vb = RS_VBEST();
    __m256i vq0 = _mm256_set1_epi32((int)v0[A->s0]), vq1 = _mm256_set1_epi32((int)v0[A->s1]);
    __m256i vs0 = _mm256_set1_epi32((int)A->s0), vs1 = _mm256_set1_epi32((int)A->s1);
    __m256i vrow = _mm256_set1_epi32((int)i0); /* the row number of the step's first row */
    int64_t o = 0;
    while (o + 8 <= n) {
        const __m256i xi = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)(ix + o)));
        const __m256i sv = _mm256_loadu_si256((const __m256i *)(sz + o));
        const __m256i z32 = _mm256_cmpeq_epi32(sv, zero);
        const __m256i z16 = _mm256_permute4x64_epi64(_mm256_packs_epi32(z32, z32), 0x88);
        const __m256i isask = _mm256_cmpeq_epi16(_mm256_subs_epu16(vnb16, xi), zero);
        const __m256i side = _mm256_xor_si256(isask, lo_ones);
        __m256i y = _mm256_andnot_si256(_mm256_or_si256(xi, z16), side);
        y = _mm256_max_epu16(y, _mm256_slli_si256(y, 2));
        y = _mm256_max_epu16(y, _mm256_slli_si256(y, 4));
        y = _mm256_max_epu16(y, _mm256_slli_si256(y, 8));
        const __m256i bv = _mm256_min_epu16(_mm256_xor_si256(y, ones), vb);
        const __m256i eqv = _mm256_cmpeq_epi16(xi, bv);
        const unsigned em = (unsigned)_mm256_movemask_epi8(_mm256_and_si256(z16, eqv));
        __m256i pos = _mm256_and_si256(eqv, posm);
        pos = _mm256_max_epu16(pos, _mm256_slli_si256(pos, 2));
        pos = _mm256_max_epu16(pos, _mm256_slli_si256(pos, 4));
        pos = _mm256_max_epu16(pos, _mm256_slli_si256(pos, 8));
        const __m256i p0 = _mm256_cvtepi16_epi32(_mm256_castsi256_si128(pos)); /* 0xFFFF8000 | k, or 0: none */
        const __m256i p1 = _mm256_cvtepi16_epi32(_mm256_extracti128_si256(pos, 1));
        vs0 = _mm256_castps_si256(_mm256_blendv_ps(_mm256_castsi256_ps(vs0),
                                                   _mm256_castsi256_ps(_mm256_add_epi32(vrow, _mm256_and_si256(p0, seven))),
                                                   _mm256_castsi256_ps(p0)));
        vs1 = _mm256_castps_si256(_mm256_blendv_ps(_mm256_castsi256_ps(vs1),
                                                   _mm256_castsi256_ps(_mm256_add_epi32(vrow, _mm256_and_si256(p1, seven))),
                                                   _mm256_castsi256_ps(p1)));
        if (out) {
            vq0 = _mm256_castps_si256(_mm256_blendv_ps(_mm256_castsi256_ps(vq0),
                                                       _mm256_castsi256_ps(_mm256_permutevar8x32_epi32(sv, p0)),
                                                       _mm256_castsi256_ps(p0)));
            vq1 = _mm256_castps_si256(_mm256_blendv_ps(_mm256_castsi256_ps(vq1),
                                                       _mm256_castsi256_ps(_mm256_permutevar8x32_epi32(sv, p1)),
                                                       _mm256_castsi256_ps(p1)));
            _mm256_storeu_si256((__m256i *)(oq0 + o), vq0);
            _mm256_storeu_si256((__m256i *)(oq1 + o), vq1);
            _mm256_storeu_si256((__m256i *)(ob + o), _mm256_min_epu32(_mm256_cvtepu16_epi32(_mm256_castsi256_si128(bv)), vnb32));
            _mm256_storeu_si256((__m256i *)(oa + o), _mm256_cvtepu16_epi32(_mm256_extracti128_si256(bv, 1)));
        }
        if (out >= 2) {
            _mm256_storeu_si256((__m256i *)(os0 + o), vs0);
            _mm256_storeu_si256((__m256i *)(os1 + o), vs1);
        }
        for (int j = 0; j < nx; j++) {
            const __m256 xr = _mm256_castsi256_ps(_mm256_loadu_si256((const __m256i *)(xv[j] + i0 + o)));
            const __m256 q0 = _mm256_blendv_ps(_mm256_castsi256_ps(_mm256_set1_epi32((int)xv[j][c0])),
                                               _mm256_permutevar8x32_ps(xr, p0), _mm256_castsi256_ps(p0));
            const __m256 q1 = _mm256_blendv_ps(_mm256_castsi256_ps(_mm256_set1_epi32((int)xv[j][c1])),
                                               _mm256_permutevar8x32_ps(xr, p1), _mm256_castsi256_ps(p1));
            _mm256_storeu_ps((float *)(x0[j] + o), q0);
            _mm256_storeu_ps((float *)(x1[j] + o), q1);
        }
        if (__builtin_expect(em == 0, 1)) {
            const int32_t rs = (int32_t)(i0 + o);
            for (int j = 0; j < 8; j++) src[ix[o + j]] = rs + j;
            vb = _mm256_shuffle_epi8(bv, last16);
            vs0 = _mm256_permutevar8x32_epi32(vs0, seven);
            vs1 = _mm256_permutevar8x32_epi32(vs1, seven);
            if (nx) {
                c0 = _mm256_cvtsi256_si32(vs0);
                c1 = _mm256_cvtsi256_si32(vs1);
            }
            if (out) {
                vq0 = _mm256_permutevar8x32_epi32(vq0, seven);
                vq1 = _mm256_permutevar8x32_epi32(vq1, seven);
            }
            vrow = _mm256_add_epi32(vrow, eight);
            o += 8;
        } else {
            const int64_t k = rsrc_rare_avx2(A, i0 + o, em, bv, out ? ob + o : NULL, out ? oa + o : NULL, out ? oq0 + o : NULL,
                                             out ? oq1 + o : NULL, out >= 2 ? os0 + o : NULL, out >= 2 ? os1 + o : NULL);
            for (int j = 0; j < nx; j++) /* the rows it applied: the values at their sources */
                for (int64_t r = o; r < o + k; r++) { x0[j][r] = xv[j][os0[r]]; x1[j][r] = xv[j][os1[r]]; }
            o += k;
            c0 = A->s0;
            c1 = A->s1;
            vb = RS_VBEST();
            vs0 = _mm256_set1_epi32((int)A->s0);
            vs1 = _mm256_set1_epi32((int)A->s1);
            vq0 = _mm256_set1_epi32((int)v0[A->s0]);
            vq1 = _mm256_set1_epi32((int)v0[A->s1]);
            vrow = _mm256_set1_epi32((int)(i0 + o));
        }
    }
#undef RS_VBEST
    const uint16_t l0 = (uint16_t)_mm256_extract_epi16(vb, 0), l1 = (uint16_t)_mm256_extract_epi16(vb, 8);
    A->b0 = l0 == 0xFFFF ? nb : l0;
    A->b1 = l1;
    A->s0 = _mm256_cvtsi256_si32(vs0);
    A->s1 = _mm256_cvtsi256_si32(vs1);
    if (o < n) rsrc_rows_scalar(A, 16, 32, i0 + o, i1, out ? ob + o : NULL, out ? oa + o : NULL, out ? oq0 + o : NULL,
                                out ? oq1 + o : NULL, out >= 2 ? os0 + o : NULL, out >= 2 ? os1 + o : NULL, out > 2 ? 2 : out);
    for (int j = 0; j < nx; j++)
        for (int64_t r = o; r < n; r++) { x0[j][r] = xv[j][os0[r]]; x1[j][r] = xv[j][os1[r]]; }
}
/* One function per output form, as rarr_rows_avx2_out / _noout */
__attribute__((noinline)) static void rsrc_rows_avx2_src(RSrc *A, int64_t i0, int64_t i1, uint32_t *ob, uint32_t *oa,
                                                          uint32_t *oq0, uint32_t *oq1, int32_t *os0, int32_t *os1) {
    rsrc_rows_avx2(A, i0, i1, ob, oa, oq0, oq1, os0, os1, NULL, 0, 2);
}
/* ... and with further values: one and two of them as constants (the loops over them unroll), any number */
__attribute__((noinline)) static void rsrc_rows_avx2_vals(RSrc *A, int64_t i0, int64_t i1, uint32_t *ob, uint32_t *oa,
                                                           uint32_t *oq0, uint32_t *oq1, int32_t *os0, int32_t *os1,
                                                           const RSrcX *X) {
    if (X->n == 1) rsrc_rows_avx2(A, i0, i1, ob, oa, oq0, oq1, os0, os1, X, 1, 3);
    else if (X->n == 2) rsrc_rows_avx2(A, i0, i1, ob, oa, oq0, oq1, os0, os1, X, 2, 3);
    else rsrc_rows_avx2(A, i0, i1, ob, oa, oq0, oq1, os0, os1, X, X->n, 3);
}
__attribute__((noinline)) static void rsrc_rows_avx2_out(RSrc *A, int64_t i0, int64_t i1, uint32_t *ob, uint32_t *oa,
                                                          uint32_t *oq0, uint32_t *oq1) {
    rsrc_rows_avx2(A, i0, i1, ob, oa, oq0, oq1, NULL, NULL, NULL, 0, 1);
}
__attribute__((noinline)) static void rsrc_rows_avx2_noout(RSrc *A, int64_t i0, int64_t i1) {
    rsrc_rows_avx2(A, i0, i1, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0, 0);
}
#endif

/* Rows [i0, i1) applied to the book of sources; with ob (then oa, oq0, oq1) the best bid and ask level and their
   sizes after every row, as rarr_rows gives them; with os0 (then os1, and the four before) their sources too; with
   X (then all of these) further values at both bests. */
static void rsrc_rows(RSrc *A, int64_t i0, int64_t i1, uint32_t *ob, uint32_t *oa, void *oq0, void *oq1, int32_t *os0,
                      int32_t *os1, const RSrcX *X) {
    const int out = os0 ? 2 : ob ? 1 : 0;
#if defined(AURA_X86) && defined(AURA_VARIANT)
    if (A->iw == 16 && A->vw == 32 && A->nt < 65536 && i1 - i0 >= 8) {
        if (out == 2 && X && X->n) rsrc_rows_avx2_vals(A, i0, i1, ob, oa, (uint32_t *)oq0, (uint32_t *)oq1, os0, os1, X);
        else if (out == 2) rsrc_rows_avx2_src(A, i0, i1, ob, oa, (uint32_t *)oq0, (uint32_t *)oq1, os0, os1);
        else if (out == 1) rsrc_rows_avx2_out(A, i0, i1, ob, oa, (uint32_t *)oq0, (uint32_t *)oq1);
        else rsrc_rows_avx2_noout(A, i0, i1);
        return;
    }
#endif
    const int w = (A->iw == 32) * 2 + (A->vw == 64);
    if (w == 0) rsrc_rows_scalar(A, 16, 32, i0, i1, ob, oa, oq0, oq1, os0, os1, out);
    else if (w == 1) rsrc_rows_scalar(A, 16, 64, i0, i1, ob, oa, oq0, oq1, os0, os1, out);
    else if (w == 2) rsrc_rows_scalar(A, 32, 32, i0, i1, ob, oa, oq0, oq1, os0, os1, out);
    else rsrc_rows_scalar(A, 32, 64, i0, i1, ob, oa, oq0, oq1, os0, os1, out);
    for (int j = 0; X && j < X->n; j++) /* the values at the rows' sources */
        for (int64_t r = 0; r < i1 - i0; r++) { X->o0[j][r] = X->v[j][os0[r]]; X->o1[j][r] = X->v[j][os1[r]]; }
}

#ifndef AURA_VARIANT /* used by the stepping helper (reader.c) only: once, in the baseline pass */
/* The best levels and their sources from the book as it stands */
static void rsrc_rebest(RSrc *A, int from_best) {
    const int64_t k0 = from_best ? A->b0 - 1 : -1, k1 = from_best ? A->b1 - 1 : A->nb - 1;
    if (A->vw == 32) { A->b0 = rsrc_above(A, 32, k0, A->nb); A->b1 = rsrc_above(A, 32, k1, A->nt); }
    else { A->b0 = rsrc_above(A, 64, k0, A->nb); A->b1 = rsrc_above(A, 64, k1, A->nt); }
    A->s0 = A->b0 < A->nb ? A->src[A->b0] : -1;
    A->s1 = A->src[A->b1];
}

/* The starting book: every index at its own starting value */
static void rsrc_load(RSrc *A) {
    for (int64_t k = 0; k < A->nt; k++) A->src[k] = (int32_t)(k - A->nt - 1);
    for (int k = 0; k < 9; k++) A->src[A->nt + k] = -1;
    rsrc_rebest(A, 0);
}

/* The levels a snapshot message cleared: nothing rests there (clears only empty levels: a best walks upward) */
static void rsrc_clear(RSrc *A, const uint32_t *lv, int64_t n) {
    for (int64_t k = 0; k < n; k++) A->src[lv[k]] = -1;
    rsrc_rebest(A, 1);
}
#endif

/* The scratch of the calls for backtest logic (reader.c, AuraReplayBook): RB_CHUNK rows of per-row tops and the
   arrays of a run of messages, at fixed offsets from one base (RB_SN entries per array; the arrays of tops have 16
   entries in front of entry 0, entry -1 being the top before a step's first row). 1,024 rows are 16 KB of tops for a
   book with one value (4 arrays of 4 bytes), half of a 32 KB L1 data cache: the pass that reads them back (a
   message's end row, the rows that changed) finds them there. The offsets are in bytes. */
#ifndef RB_CHUNK
#define RB_CHUNK 1024
#define RB_SN (RB_CHUNK + 16)
#define RB_OFF_Q0 64                 /* bid size (8 bytes an entry: room for either width) */
#define RB_OFF_Q1 (8 * RB_SN + 64)   /* ask size */
#define RB_OFF_B (16 * RB_SN + 64)   /* best bid index */
#define RB_OFF_A (20 * RB_SN + 64)   /* best ask index */
#define RB_OFF_S0 (24 * RB_SN + 64)  /* bid source (several values) */
#define RB_OFF_S1 (28 * RB_SN + 64)  /* ask source */
#define RB_OFF_E (32 * RB_SN)        /* se */
#define RB_OFF_G (36 * RB_SN)        /* sg */
#define RB_OFF_C (40 * RB_SN)        /* sc */
#define RB_OFF_O (44 * RB_SN)        /* so */
#define RB_OFF_P (48 * RB_SN)        /* sp (8 bytes an entry) */
#define RB_OFF_M (56 * RB_SN)        /* sm: a byte per row, 1 at a message's first row (RB_SN + 8 bytes) */
#define RB_SMEM (58 * RB_SN)
#endif
#if defined(AURA_X86)
#ifndef AURA_VARIANT /* data: once, in the baseline pass */
/* RTOP_PERM[m]: the positions of the set bits of m, lowest first, then the others, one per byte: the permutation
   that moves the rows a mask marks to the front of a register of 8 */
static const uint64_t RTOP_PERM[256] = {
    0x0706050403020100ull, 0x0706050403020100ull, 0x0706050403020001ull, 0x0706050403020100ull,
    0x0706050403010002ull, 0x0706050403010200ull, 0x0706050403000201ull, 0x0706050403020100ull,
    0x0706050402010003ull, 0x0706050402010300ull, 0x0706050402000301ull, 0x0706050402030100ull,
    0x0706050401000302ull, 0x0706050401030200ull, 0x0706050400030201ull, 0x0706050403020100ull,
    0x0706050302010004ull, 0x0706050302010400ull, 0x0706050302000401ull, 0x0706050302040100ull,
    0x0706050301000402ull, 0x0706050301040200ull, 0x0706050300040201ull, 0x0706050304020100ull,
    0x0706050201000403ull, 0x0706050201040300ull, 0x0706050200040301ull, 0x0706050204030100ull,
    0x0706050100040302ull, 0x0706050104030200ull, 0x0706050004030201ull, 0x0706050403020100ull,
    0x0706040302010005ull, 0x0706040302010500ull, 0x0706040302000501ull, 0x0706040302050100ull,
    0x0706040301000502ull, 0x0706040301050200ull, 0x0706040300050201ull, 0x0706040305020100ull,
    0x0706040201000503ull, 0x0706040201050300ull, 0x0706040200050301ull, 0x0706040205030100ull,
    0x0706040100050302ull, 0x0706040105030200ull, 0x0706040005030201ull, 0x0706040503020100ull,
    0x0706030201000504ull, 0x0706030201050400ull, 0x0706030200050401ull, 0x0706030205040100ull,
    0x0706030100050402ull, 0x0706030105040200ull, 0x0706030005040201ull, 0x0706030504020100ull,
    0x0706020100050403ull, 0x0706020105040300ull, 0x0706020005040301ull, 0x0706020504030100ull,
    0x0706010005040302ull, 0x0706010504030200ull, 0x0706000504030201ull, 0x0706050403020100ull,
    0x0705040302010006ull, 0x0705040302010600ull, 0x0705040302000601ull, 0x0705040302060100ull,
    0x0705040301000602ull, 0x0705040301060200ull, 0x0705040300060201ull, 0x0705040306020100ull,
    0x0705040201000603ull, 0x0705040201060300ull, 0x0705040200060301ull, 0x0705040206030100ull,
    0x0705040100060302ull, 0x0705040106030200ull, 0x0705040006030201ull, 0x0705040603020100ull,
    0x0705030201000604ull, 0x0705030201060400ull, 0x0705030200060401ull, 0x0705030206040100ull,
    0x0705030100060402ull, 0x0705030106040200ull, 0x0705030006040201ull, 0x0705030604020100ull,
    0x0705020100060403ull, 0x0705020106040300ull, 0x0705020006040301ull, 0x0705020604030100ull,
    0x0705010006040302ull, 0x0705010604030200ull, 0x0705000604030201ull, 0x0705060403020100ull,
    0x0704030201000605ull, 0x0704030201060500ull, 0x0704030200060501ull, 0x0704030206050100ull,
    0x0704030100060502ull, 0x0704030106050200ull, 0x0704030006050201ull, 0x0704030605020100ull,
    0x0704020100060503ull, 0x0704020106050300ull, 0x0704020006050301ull, 0x0704020605030100ull,
    0x0704010006050302ull, 0x0704010605030200ull, 0x0704000605030201ull, 0x0704060503020100ull,
    0x0703020100060504ull, 0x0703020106050400ull, 0x0703020006050401ull, 0x0703020605040100ull,
    0x0703010006050402ull, 0x0703010605040200ull, 0x0703000605040201ull, 0x0703060504020100ull,
    0x0702010006050403ull, 0x0702010605040300ull, 0x0702000605040301ull, 0x0702060504030100ull,
    0x0701000605040302ull, 0x0701060504030200ull, 0x0700060504030201ull, 0x0706050403020100ull,
    0x0605040302010007ull, 0x0605040302010700ull, 0x0605040302000701ull, 0x0605040302070100ull,
    0x0605040301000702ull, 0x0605040301070200ull, 0x0605040300070201ull, 0x0605040307020100ull,
    0x0605040201000703ull, 0x0605040201070300ull, 0x0605040200070301ull, 0x0605040207030100ull,
    0x0605040100070302ull, 0x0605040107030200ull, 0x0605040007030201ull, 0x0605040703020100ull,
    0x0605030201000704ull, 0x0605030201070400ull, 0x0605030200070401ull, 0x0605030207040100ull,
    0x0605030100070402ull, 0x0605030107040200ull, 0x0605030007040201ull, 0x0605030704020100ull,
    0x0605020100070403ull, 0x0605020107040300ull, 0x0605020007040301ull, 0x0605020704030100ull,
    0x0605010007040302ull, 0x0605010704030200ull, 0x0605000704030201ull, 0x0605070403020100ull,
    0x0604030201000705ull, 0x0604030201070500ull, 0x0604030200070501ull, 0x0604030207050100ull,
    0x0604030100070502ull, 0x0604030107050200ull, 0x0604030007050201ull, 0x0604030705020100ull,
    0x0604020100070503ull, 0x0604020107050300ull, 0x0604020007050301ull, 0x0604020705030100ull,
    0x0604010007050302ull, 0x0604010705030200ull, 0x0604000705030201ull, 0x0604070503020100ull,
    0x0603020100070504ull, 0x0603020107050400ull, 0x0603020007050401ull, 0x0603020705040100ull,
    0x0603010007050402ull, 0x0603010705040200ull, 0x0603000705040201ull, 0x0603070504020100ull,
    0x0602010007050403ull, 0x0602010705040300ull, 0x0602000705040301ull, 0x0602070504030100ull,
    0x0601000705040302ull, 0x0601070504030200ull, 0x0600070504030201ull, 0x0607050403020100ull,
    0x0504030201000706ull, 0x0504030201070600ull, 0x0504030200070601ull, 0x0504030207060100ull,
    0x0504030100070602ull, 0x0504030107060200ull, 0x0504030007060201ull, 0x0504030706020100ull,
    0x0504020100070603ull, 0x0504020107060300ull, 0x0504020007060301ull, 0x0504020706030100ull,
    0x0504010007060302ull, 0x0504010706030200ull, 0x0504000706030201ull, 0x0504070603020100ull,
    0x0503020100070604ull, 0x0503020107060400ull, 0x0503020007060401ull, 0x0503020706040100ull,
    0x0503010007060402ull, 0x0503010706040200ull, 0x0503000706040201ull, 0x0503070604020100ull,
    0x0502010007060403ull, 0x0502010706040300ull, 0x0502000706040301ull, 0x0502070604030100ull,
    0x0501000706040302ull, 0x0501070604030200ull, 0x0500070604030201ull, 0x0507060403020100ull,
    0x0403020100070605ull, 0x0403020107060500ull, 0x0403020007060501ull, 0x0403020706050100ull,
    0x0403010007060502ull, 0x0403010706050200ull, 0x0403000706050201ull, 0x0403070605020100ull,
    0x0402010007060503ull, 0x0402010706050300ull, 0x0402000706050301ull, 0x0402070605030100ull,
    0x0401000706050302ull, 0x0401070605030200ull, 0x0400070605030201ull, 0x0407060503020100ull,
    0x0302010007060504ull, 0x0302010706050400ull, 0x0302000706050401ull, 0x0302070605040100ull,
    0x0301000706050402ull, 0x0301070605040200ull, 0x0300070605040201ull, 0x0307060504020100ull,
    0x0201000706050403ull, 0x0201070605040300ull, 0x0200070605040301ull, 0x0207060504030100ull,
    0x0100070605040302ull, 0x0107060504030200ull, 0x0007060504030201ull, 0x0706050403020100ull
};
/* RTOP_PCNT[m]: byte j is the number of set bits of m at positions 0 .. j (the messages that start at or before
   row j of a step of 8, from the step's mark mask) */
static const uint64_t RTOP_PCNT[256] = {
    0x0000000000000000ull, 0x0101010101010101ull, 0x0101010101010100ull, 0x0202020202020201ull,
    0x0101010101010000ull, 0x0202020202020101ull, 0x0202020202020100ull, 0x0303030303030201ull,
    0x0101010101000000ull, 0x0202020202010101ull, 0x0202020202010100ull, 0x0303030303020201ull,
    0x0202020202010000ull, 0x0303030303020101ull, 0x0303030303020100ull, 0x0404040404030201ull,
    0x0101010100000000ull, 0x0202020201010101ull, 0x0202020201010100ull, 0x0303030302020201ull,
    0x0202020201010000ull, 0x0303030302020101ull, 0x0303030302020100ull, 0x0404040403030201ull,
    0x0202020201000000ull, 0x0303030302010101ull, 0x0303030302010100ull, 0x0404040403020201ull,
    0x0303030302010000ull, 0x0404040403020101ull, 0x0404040403020100ull, 0x0505050504030201ull,
    0x0101010000000000ull, 0x0202020101010101ull, 0x0202020101010100ull, 0x0303030202020201ull,
    0x0202020101010000ull, 0x0303030202020101ull, 0x0303030202020100ull, 0x0404040303030201ull,
    0x0202020101000000ull, 0x0303030202010101ull, 0x0303030202010100ull, 0x0404040303020201ull,
    0x0303030202010000ull, 0x0404040303020101ull, 0x0404040303020100ull, 0x0505050404030201ull,
    0x0202020100000000ull, 0x0303030201010101ull, 0x0303030201010100ull, 0x0404040302020201ull,
    0x0303030201010000ull, 0x0404040302020101ull, 0x0404040302020100ull, 0x0505050403030201ull,
    0x0303030201000000ull, 0x0404040302010101ull, 0x0404040302010100ull, 0x0505050403020201ull,
    0x0404040302010000ull, 0x0505050403020101ull, 0x0505050403020100ull, 0x0606060504030201ull,
    0x0101000000000000ull, 0x0202010101010101ull, 0x0202010101010100ull, 0x0303020202020201ull,
    0x0202010101010000ull, 0x0303020202020101ull, 0x0303020202020100ull, 0x0404030303030201ull,
    0x0202010101000000ull, 0x0303020202010101ull, 0x0303020202010100ull, 0x0404030303020201ull,
    0x0303020202010000ull, 0x0404030303020101ull, 0x0404030303020100ull, 0x0505040404030201ull,
    0x0202010100000000ull, 0x0303020201010101ull, 0x0303020201010100ull, 0x0404030302020201ull,
    0x0303020201010000ull, 0x0404030302020101ull, 0x0404030302020100ull, 0x0505040403030201ull,
    0x0303020201000000ull, 0x0404030302010101ull, 0x0404030302010100ull, 0x0505040403020201ull,
    0x0404030302010000ull, 0x0505040403020101ull, 0x0505040403020100ull, 0x0606050504030201ull,
    0x0202010000000000ull, 0x0303020101010101ull, 0x0303020101010100ull, 0x0404030202020201ull,
    0x0303020101010000ull, 0x0404030202020101ull, 0x0404030202020100ull, 0x0505040303030201ull,
    0x0303020101000000ull, 0x0404030202010101ull, 0x0404030202010100ull, 0x0505040303020201ull,
    0x0404030202010000ull, 0x0505040303020101ull, 0x0505040303020100ull, 0x0606050404030201ull,
    0x0303020100000000ull, 0x0404030201010101ull, 0x0404030201010100ull, 0x0505040302020201ull,
    0x0404030201010000ull, 0x0505040302020101ull, 0x0505040302020100ull, 0x0606050403030201ull,
    0x0404030201000000ull, 0x0505040302010101ull, 0x0505040302010100ull, 0x0606050403020201ull,
    0x0505040302010000ull, 0x0606050403020101ull, 0x0606050403020100ull, 0x0707060504030201ull,
    0x0100000000000000ull, 0x0201010101010101ull, 0x0201010101010100ull, 0x0302020202020201ull,
    0x0201010101010000ull, 0x0302020202020101ull, 0x0302020202020100ull, 0x0403030303030201ull,
    0x0201010101000000ull, 0x0302020202010101ull, 0x0302020202010100ull, 0x0403030303020201ull,
    0x0302020202010000ull, 0x0403030303020101ull, 0x0403030303020100ull, 0x0504040404030201ull,
    0x0201010100000000ull, 0x0302020201010101ull, 0x0302020201010100ull, 0x0403030302020201ull,
    0x0302020201010000ull, 0x0403030302020101ull, 0x0403030302020100ull, 0x0504040403030201ull,
    0x0302020201000000ull, 0x0403030302010101ull, 0x0403030302010100ull, 0x0504040403020201ull,
    0x0403030302010000ull, 0x0504040403020101ull, 0x0504040403020100ull, 0x0605050504030201ull,
    0x0201010000000000ull, 0x0302020101010101ull, 0x0302020101010100ull, 0x0403030202020201ull,
    0x0302020101010000ull, 0x0403030202020101ull, 0x0403030202020100ull, 0x0504040303030201ull,
    0x0302020101000000ull, 0x0403030202010101ull, 0x0403030202010100ull, 0x0504040303020201ull,
    0x0403030202010000ull, 0x0504040303020101ull, 0x0504040303020100ull, 0x0605050404030201ull,
    0x0302020100000000ull, 0x0403030201010101ull, 0x0403030201010100ull, 0x0504040302020201ull,
    0x0403030201010000ull, 0x0504040302020101ull, 0x0504040302020100ull, 0x0605050403030201ull,
    0x0403030201000000ull, 0x0504040302010101ull, 0x0504040302010100ull, 0x0605050403020201ull,
    0x0504040302010000ull, 0x0605050403020101ull, 0x0605050403020100ull, 0x0706060504030201ull,
    0x0201000000000000ull, 0x0302010101010101ull, 0x0302010101010100ull, 0x0403020202020201ull,
    0x0302010101010000ull, 0x0403020202020101ull, 0x0403020202020100ull, 0x0504030303030201ull,
    0x0302010101000000ull, 0x0403020202010101ull, 0x0403020202010100ull, 0x0504030303020201ull,
    0x0403020202010000ull, 0x0504030303020101ull, 0x0504030303020100ull, 0x0605040404030201ull,
    0x0302010100000000ull, 0x0403020201010101ull, 0x0403020201010100ull, 0x0504030302020201ull,
    0x0403020201010000ull, 0x0504030302020101ull, 0x0504030302020100ull, 0x0605040403030201ull,
    0x0403020201000000ull, 0x0504030302010101ull, 0x0504030302010100ull, 0x0605040403020201ull,
    0x0504030302010000ull, 0x0605040403020101ull, 0x0605040403020100ull, 0x0706050504030201ull,
    0x0302010000000000ull, 0x0403020101010101ull, 0x0403020101010100ull, 0x0504030202020201ull,
    0x0403020101010000ull, 0x0504030202020101ull, 0x0504030202020100ull, 0x0605040303030201ull,
    0x0403020101000000ull, 0x0504030202010101ull, 0x0504030202010100ull, 0x0605040303020201ull,
    0x0504030202010000ull, 0x0605040303020101ull, 0x0605040303020100ull, 0x0706050404030201ull,
    0x0403020100000000ull, 0x0504030201010101ull, 0x0504030201010100ull, 0x0605040302020201ull,
    0x0504030201010000ull, 0x0605040302020101ull, 0x0605040302020100ull, 0x0706050403030201ull,
    0x0504030201000000ull, 0x0605040302010101ull, 0x0605040302010100ull, 0x0706050403020201ull,
    0x0605040302010000ull, 0x0706050403020101ull, 0x0706050403020100ull, 0x0807060504030201ull
};
#endif
#if defined(AURA_VARIANT)
/* The rows that changed the top (aura_replay_book_changes), 8 rows per step, from the book's scratch at sm (the layout
   is RB_OFF_*, reader.c): of rows 0 .. n - 1 the ones where a compared array differs from the row before (entry -1
   is the row before row 0) are packed to the front: row0 + the row into orow, the top (ob, oa, oq0, oq1), with ns the
   sources (os0, os1), with ng the message of the row (og): *gm (the message of row 0) plus the marks at or before
   the row (the scratch's byte marks, 1 at a message's first row; per step 8 marks to a mask, the count up to each
   row from RTOP_PCNT; *gm moves by the step's marks). Compared: the indexes, and with
   nc == 4 the sizes (srccmp 0) or the sources (srccmp 1). Each array is loaded once a step and compared with the
   row before by a load at an offset; one mask, a permutation from the table, one store per output; the row numbers
   are the permutation plus the step's first row (no permute). The count moves by a population count, so no branch
   depends on a row. Every array address is the scratch's base plus a constant and every output pointer is an
   argument, so the loop keeps them in registers (an earlier form took arrays of pointers and loaded 12 to 15 of
   them again every step, since its stores could alias them). Every output has room for n entries (a step writes 8
   at the count, which is at most the rows before the step). Returns the rows packed; the caller takes the rows
   after the last full step (the return in *done). */
#define RT_LD(OFF, i) _mm256_loadu_si256((const __m256i *)(sm + (OFF) + 4 * (i)))
static inline __attribute__((always_inline)) int64_t
rtop_pack32_t(const uint8_t *sm, const int nc, const int srccmp, const int ns, const int ng, uint32_t *restrict ob,
              uint32_t *restrict oa, uint32_t *restrict oq0, uint32_t *restrict oq1, uint32_t *restrict os0,
              uint32_t *restrict os1, uint32_t *restrict og, uint32_t *restrict orow, uint32_t row0, int64_t n,
              int64_t *done, uint32_t *gm) {
    int64_t k = 0, i = 0;
    uint32_t gc = *gm;
    __m256i base = _mm256_set1_epi32((int)row0);
    const __m256i eight = _mm256_set1_epi32(8);
    for (; i + 8 <= n; i += 8) {
        const __m256i vb = RT_LD(RB_OFF_B, i), va = RT_LD(RB_OFF_A, i);
        const __m256i v0 = RT_LD(RB_OFF_Q0, i), v1 = RT_LD(RB_OFF_Q1, i);
        __m256i eq = _mm256_and_si256(_mm256_cmpeq_epi32(vb, RT_LD(RB_OFF_B, i - 1)),
                                      _mm256_cmpeq_epi32(va, RT_LD(RB_OFF_A, i - 1)));
        __m256i s0 = eight, s1 = eight;
        if (srccmp || ns) { s0 = RT_LD(RB_OFF_S0, i); s1 = RT_LD(RB_OFF_S1, i); }
        if (nc == 4 && srccmp)
            eq = _mm256_and_si256(eq, _mm256_and_si256(_mm256_cmpeq_epi32(s0, RT_LD(RB_OFF_S0, i - 1)),
                                                       _mm256_cmpeq_epi32(s1, RT_LD(RB_OFF_S1, i - 1))));
        else if (nc == 4)
            eq = _mm256_and_si256(eq, _mm256_and_si256(_mm256_cmpeq_epi32(v0, RT_LD(RB_OFF_Q0, i - 1)),
                                                       _mm256_cmpeq_epi32(v1, RT_LD(RB_OFF_Q1, i - 1))));
        const unsigned m = ~(unsigned)_mm256_movemask_ps(_mm256_castsi256_ps(eq)) & 0xFFu;
        const __m256i perm = _mm256_cvtepu8_epi32(_mm_loadl_epi64((const __m128i *)&RTOP_PERM[m]));
        _mm256_storeu_si256((__m256i *)(orow + k), _mm256_add_epi32(perm, base));
        _mm256_storeu_si256((__m256i *)(ob + k), _mm256_permutevar8x32_epi32(vb, perm));
        _mm256_storeu_si256((__m256i *)(oa + k), _mm256_permutevar8x32_epi32(va, perm));
        _mm256_storeu_si256((__m256i *)(oq0 + k), _mm256_permutevar8x32_epi32(v0, perm));
        _mm256_storeu_si256((__m256i *)(oq1 + k), _mm256_permutevar8x32_epi32(v1, perm));
        if (ns) {
            _mm256_storeu_si256((__m256i *)(os0 + k), _mm256_permutevar8x32_epi32(s0, perm));
            _mm256_storeu_si256((__m256i *)(os1 + k), _mm256_permutevar8x32_epi32(s1, perm));
        }
        if (ng) {
            uint64_t w;
            memcpy(&w, sm + RB_OFF_M + i, 8);
            const unsigned mk = (unsigned)_pext_u64(w, 0x0101010101010101ull);
            const __m256i up = _mm256_cvtepu8_epi32(_mm_loadl_epi64((const __m128i *)&RTOP_PCNT[mk]));
            _mm256_storeu_si256((__m256i *)(og + k),
                                _mm256_permutevar8x32_epi32(_mm256_add_epi32(up, _mm256_set1_epi32((int)gc)), perm));
            gc += (uint32_t)__builtin_popcount(mk);
        }
        k += __builtin_popcount(m);
        base = _mm256_add_epi32(base, eight);
    }
    *done = i;
    *gm = gc;
    return k;
}
#undef RT_LD
/* The asks of a run of messages placed in 4 lanes (aura_replay_book_at, when the asks are about as many as the
   messages): the plain merge (rbook_merge, reader.c) walks the messages and the asks together, one chain whose every
   step waits for the last (load the next ask, compare, add: about 10 cycles a message). Here the run's mm messages
   are cut into 4 lanes, lane k starts at the first ask not below the time of the message before it (a search), and
   the 4 lanes take a message each per step, so 4 chains run side by side. A step compares the next 4 asks with the
   message's time in one register and adds their count. ta: the asks from the first one of the call on (ta[0 ..
   cap + 3] readable); se: the run's message ends (rbook_run); so[x + 4 * k] = se[j] for ask x of lane k, j being the
   first message after the ask: the end of the scratch rows before the ask's top (the lanes' entries 4 apart, so the
   4 entries a step writes past its lane's end never reach the next lane's; lx relative to ta). No count of asks per
   message (sc of the plain merge): the per-message fills that need it are for runs with more asks. The lanes are
   exact only when every lane starts where the one before ends, which holds when the message times rise (an earlier
   time later in the run would make the search start a lane at a different ask): that is checked, and 0 is returned
   (the caller takes the plain merge) when it fails, or when the asks are more than twice the messages (the plain
   merge's 8-ask steps and the per-message fills are better there). When the asks end inside the run, the lanes take
   the run's messages up to the time of the last ask they may read only (the rest is the next run's). Returns the
   messages placed against (every ask before the last one's time placed, lx[k] lane k's first ask, lx[4] the asks
   placed), or 0. */
#define RT_RANK(A, N, T, LE, OUT)                                                                                     \
    do { /* OUT = the entries of A[0 .. N) below T (LE: at or below), N > 0; a search with a fixed number of steps */ \
        int64_t lo_ = 0;                                                                                               \
        for (int64_t len_ = (N); len_ > 1;) { /* the count is in lo_ .. lo_ + len_ */                                  \
            const int64_t half_ = len_ >> 1;                                                                           \
            lo_ += ((LE) ? (A)[lo_ + half_ - 1] <= (T) : (A)[lo_ + half_ - 1] < (T)) ? half_ : 0;                      \
            len_ -= half_;                                                                                             \
        }                                                                                                              \
        (OUT) = lo_ + ((LE) ? (A)[lo_] <= (T) : (A)[lo_] < (T));                                                       \
    } while (0)
static int64_t rtop_merge4(const int64_t *tm, int64_t mm, const int64_t *ta, int64_t cap, const uint32_t *se,
                           uint32_t *so, int64_t *lx) {
    if (mm < 32) return 0;
    /* a step of fewer than 4 asks adds at most 3 to its lane's position, so lanes that start below lim stay at or
       below cap without a check per step; the steps of 4 or more (rare here) check lim themselves */
    const int64_t lim = cap - 3 * (mm - 3 * (mm >> 2));
    if (lim < 8) return 0;
    int64_t x[5];
    RT_RANK(ta, lim, tm[mm - 1], 0, x[4]);
    if (x[4] >= lim) { /* the asks end inside the run: only its messages up to the time of the ask at lim usable */
        RT_RANK(tm, mm, ta[lim - 1], 1, mm);
        if (mm < 32) return 0;
        RT_RANK(ta, lim, tm[mm - 1], 0, x[4]);
    }
    const int64_t q = mm >> 2, m3 = 3 * q;
    for (int k = 1; k < 4; k++) RT_RANK(ta, lim, tm[k * q - 1], 0, x[k]); /* lane k: the first ask not below the time
                                                                              of the message before it */
    x[0] = 0;
    if (x[4] >= lim || x[1] >= lim || x[2] >= lim || x[3] >= lim || x[4] > 2 * mm) return 0;
    for (int k = 0; k <= 4; k++) lx[k] = x[k];
    int64_t x0 = 0, x1 = x[1], x2 = x[2], x3 = x[3];
    int bad = 0;
#define RT_LANE(X, K, J)                                                                                               \
    do {                                                                                                               \
        const __m256i t_ = _mm256_set1_epi64x(tm[J]);                                                                  \
        const __m128i e_ = _mm_set1_epi32((int)se[J]);                                                                 \
        _mm_storeu_si128((__m128i *)(so + (X) + 4 * (K)), e_);                                                         \
        int c_ = __builtin_popcount((unsigned)_mm256_movemask_pd(                                                      \
            _mm256_castsi256_pd(_mm256_cmpgt_epi64(t_, _mm256_loadu_si256((const __m256i *)(ta + (X)))))));           \
        while (__builtin_expect(c_ == 4, 0)) { /* 4 or more asks before the message */                                 \
            if ((X) + 4 > lim) { bad = 1; break; }                                                                     \
            (X) += 4;                                                                                                  \
            _mm_storeu_si128((__m128i *)(so + (X) + 4 * (K)), e_);                                                     \
            c_ = __builtin_popcount((unsigned)_mm256_movemask_pd(                                                      \
                _mm256_castsi256_pd(_mm256_cmpgt_epi64(t_, _mm256_loadu_si256((const __m256i *)(ta + (X)))))));       \
        }                                                                                                              \
        (X) += c_ & 3;                                                                                                 \
    } while (0)
    for (int64_t j = 0; j < q; j++) {
        RT_LANE(x0, 0, j);
        RT_LANE(x1, 1, q + j);
        RT_LANE(x2, 2, 2 * q + j);
        RT_LANE(x3, 3, m3 + j);
    }
    for (int64_t j = m3 + q; j < mm; j++) RT_LANE(x3, 3, j);
#undef RT_LANE
    return !bad && x0 == x[1] && x1 == x[2] && x2 == x[3] && x3 == x[4] ? mm : 0;
}
#undef RT_RANK
/* The message ends of a run (rbook_run, reader.c), 8 messages a step: se[k + 1 + i] = e + gr[k + 1] + .. + gr[k + i]
   (the end of message k + i, from the run's first row) for i = 0 .. 7, while every one of them is at most RB_CHUNK
   and k + 8 <= lim; the first end above RB_CHUNK stops it (a mask, not a branch per message). The counts are below
   2^30 (a block has fewer rows), so they are exact in 32 bits, and each is capped at RB_CHUNK + 1 before the sums
   (8 of them cannot overflow). *k and *e: the messages done and the end of message *k, as the scalar loop keeps
   them; returns 1 when the run stopped at RB_CHUNK (the scalar loop takes the rest otherwise). */
static int rtop_run(const int64_t *gr, int64_t lim, uint32_t *se, int64_t *kp, int64_t *ep) {
    int64_t k = *kp, e = *ep;
    const __m256i cap1 = _mm256_set1_epi32(RB_CHUNK + 1), chunk = _mm256_set1_epi32(RB_CHUNK);
    while (k + 8 <= lim) {
        const __m256 lo = _mm256_castsi256_ps(_mm256_loadu_si256((const __m256i *)(gr + k)));
        const __m256 hi = _mm256_castsi256_ps(_mm256_loadu_si256((const __m256i *)(gr + k + 4)));
        /* the low 32 bits of the 8 counts in order, message k's own (already in e) as 0 */
        __m256i v = _mm256_permute4x64_epi64(_mm256_castps_si256(_mm256_shuffle_ps(lo, hi, 0x88)), 0xD8);
        v = _mm256_blend_epi32(_mm256_min_epu32(v, cap1), _mm256_setzero_si256(), 0x01);
        v = _mm256_add_epi32(v, _mm256_slli_si256(v, 4));
        v = _mm256_add_epi32(v, _mm256_slli_si256(v, 8));
        v = _mm256_add_epi32(v, _mm256_shuffle_epi32(_mm256_permute2x128_si256(v, v, 0x08), 0xFF));
        v = _mm256_add_epi32(v, _mm256_set1_epi32((int)e));
        _mm256_storeu_si256((__m256i *)(se + k + 1), v);
        const unsigned over = (unsigned)_mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpgt_epi32(v, chunk)));
        if (over) { *kp = k + __builtin_ctz(over); return 1; }
        k += 8;
        e = (int64_t)(uint32_t)_mm256_extract_epi32(v, 7) + (k < lim ? gr[k] : 0);
    }
    *kp = k;
    *ep = e;
    return 0;
}
/* The forms the call has, each with its flags as constants: one value (indexes, or indexes and sizes compared), or
   several (indexes, or indexes and sources compared; the sources packed or not); the message of the row or not */
__attribute__((noinline)) static int64_t rtop_pack32(const uint8_t *sm, int nc, int vals, int ns, int ng, uint32_t *ob,
                                                     uint32_t *oa, uint32_t *oq0, uint32_t *oq1, uint32_t *os0,
                                                     uint32_t *os1, uint32_t *og, uint32_t *orow, uint32_t row0,
                                                     int64_t n, int64_t *done, uint32_t *gm) {
#define RT_FORM(NC, SC, NS, NG)                                                                                        \
    return rtop_pack32_t(sm, NC, SC, NS, NG, ob, oa, oq0, oq1, os0, os1, og, orow, row0, n, done, gm)
    if (vals < 2) {
        if (nc == 4) { if (ng) RT_FORM(4, 0, 0, 1); RT_FORM(4, 0, 0, 0); }
        if (ng) RT_FORM(2, 0, 0, 1);
        RT_FORM(2, 0, 0, 0);
    }
    if (nc == 4) {
        if (ns) { if (ng) RT_FORM(4, 1, 1, 1); RT_FORM(4, 1, 1, 0); }
        if (ng) RT_FORM(4, 1, 0, 1);
        RT_FORM(4, 1, 0, 0);
    }
    if (ns) { if (ng) RT_FORM(2, 0, 1, 1); RT_FORM(2, 0, 1, 0); }
    if (ng) RT_FORM(2, 0, 0, 1);
    RT_FORM(2, 0, 0, 0);
#undef RT_FORM
}
#endif
#endif

/* The message of every row of rows [r0, e) of a block into sg[0 .. e - r0) (aura_replay_book_changes with the message
   of each row, on the paths without the AVX2 marks: AURA_ISA=scalar, 64-bit sizes, a step with messages without
   rows): per message, the 16 entries from its first row and the 16 up to its end (or from its first row again: a
   select, not a branch) get its number; the next message's fill overwrites what lies past a message's end. Only a
   message of more than 32 rows takes a branch (fills the rest 8 entries a store); update books have few (0.8% of
   the messages of t12 and 3.2% of t03 in docs/replay.md). The step's last message fills to the step's end. *grp and
   *gend: the message of row r0 or one before it, and its end row; on return the message of row e - 1 and its end.
   last: the block's last message. sg has room for e - r0 + 16 entries. Compiled in both passes: the AVX2 one stores
   8 entries a store. */
#if defined(AURA_X86) && defined(AURA_VARIANT)
#define RT_G8_T __m256i
#define RT_G8_SET(g) _mm256_set1_epi32((int)(g))
#define RT_G8_INC(v) _mm256_add_epi32((v), _mm256_set1_epi32(1))
#define RT_G8_PUT(p, v) _mm256_storeu_si256((__m256i *)(p), (v))
#else
#define RT_G8_T uint32_t
#define RT_G8_SET(g) ((uint32_t)(g))
#define RT_G8_INC(v) ((v) + 1)
#define RT_G8_PUT(p, v)                                                                                                \
    do {                                                                                                               \
        for (int j_ = 0; j_ < 8; j_++) (p)[j_] = (v);                                                                  \
    } while (0)
#endif
static void rtop_groups(uint32_t *sg, const int64_t *gr, int64_t r0, int64_t e, int64_t last, int64_t *grp,
                        int64_t *gend) {
    const int64_t n = e - r0;
    int64_t g = *grp, ge = *gend;
    while (ge <= r0 && g < last) ge += gr[++g]; /* messages that end at or before row r0 */
    int64_t end = ge - r0;                      /* message g's end, from r0 */
    uint32_t *pa = sg;                          /* its first row's entry */
    RT_G8_T v = RT_G8_SET(g);
    for (;;) {
        RT_G8_PUT(pa, v);
        RT_G8_PUT(pa + 8, v);
        if (end >= n || g >= last) { /* the step's last message */
            for (uint32_t *p = pa + 16; p < sg + n; p += 8) RT_G8_PUT(p, v);
            break;
        }
        uint32_t *pe = sg + end, *p2 = pe - 16;
        __asm__("" : "+r"(p2)); /* opaque to gcc: else it turns the select below into a branch on the length */
        p2 = p2 > pa ? p2 : pa;
        RT_G8_PUT(p2, v);
        RT_G8_PUT(p2 + 8, v);
        if (__builtin_expect(pe - pa > 32, 0))
            for (uint32_t *p = pa + 16; p < pe - 16; p += 8) RT_G8_PUT(p, v);
        pa = pe;
        end += gr[++g];
        v = RT_G8_INC(v);
    }
    *grp = g;
    *gend = end + r0;
}
#undef RT_G8_T
#undef RT_G8_SET
#undef RT_G8_INC
#undef RT_G8_PUT

/* Narrow a block's sizes to 32 bits when every one fits: 1, else 0 (nothing written) */
static int rarr_narrow(const int64_t *v, int64_t n, uint32_t *o) {
    uint64_t hi = 0;
    for (int64_t k = 0; k < n; k++) hi |= (uint64_t)v[k];
    if (hi >> 32) return 0;
    for (int64_t k = 0; k < n; k++) o[k] = (uint32_t)v[k];
    return 1;
}

/* The depth-1 view on the replay arrays: the rows applied a strip at a time with the best after every row, and each
   message's view taken from its last row (or from the book itself for a message with no rows, and after the
   clears of a snapshot message). A strip ends early at a message with clears (cm/cend cached across strips: O(n_parent)).
   When v->as_float, emits double prices directly from J->tab_f64 and converts quantities per strip in L1 via
   book_f64_from_i64, eliminating the second full-output pass. */
#define RA_STRIP 2048 /* the strip length of the reader (rows): the per-row outputs of a strip stay in L1 */
static void book_view1_arrays(BookJob *J, RArr *A) {
    const DepthSink *v = J->view;
    const int as_float = v->as_float != 0;
    const int64_t nb = A->nb, nt = A->nt;
    const int64_t *tab0 = nb > 0 ? J->tab + nb - 1 : NULL;
    const double *tab_f64 = J->tab_f64;
    const double *tab0_f64 = (tab_f64 && nb > 0) ? tab_f64 + nb - 1 : NULL;
    int64_t *bp64 = (int64_t *)v->bid_px + J->p_row0, *bq64 = (int64_t *)v->bid_qty + J->p_row0;
    int64_t *ap64 = (int64_t *)v->ask_px + J->p_row0, *aq64 = (int64_t *)v->ask_qty + J->p_row0;
    double *bp_f = (double *)v->bid_px + J->p_row0, *bq_f = (double *)v->bid_qty + J->p_row0;
    double *ap_f = (double *)v->ask_px + J->p_row0, *aq_f = (double *)v->ask_qty + J->p_row0;
    uint32_t ob[RA_STRIP], oa[RA_STRIP];
    int64_t oq0[RA_STRIP], oq1[RA_STRIP]; /* room for either width */
    int64_t tbq[RA_STRIP], taq[RA_STRIP]; /* L1-resident batch for as_float quantity conversion */
    int64_t batch_m0 = 0, batch_n = 0;
    int64_t s = 0, m = 0, ci = 0, mend = 0;
    int64_t cm = -1, cend = 0, ck = 0;
    if (ci < J->n_clr) {
        cm = J->clr[2 * ci];
        while (ck <= cm) cend += J->mrows[ck++];
    }
#define BV1_EMIT(M, B0, B1, Q0, Q1)                                                                                    \
    do {                                                                                                               \
        if (!as_float) {                                                                                               \
            bp64[M] = (B0) < nb ? tab0[-(B0)] : INT64_MIN;                                                             \
            bq64[M] = (B0) < nb ? (Q0) : 0;                                                                            \
            ap64[M] = (B1) < nt ? J->tab[B1] : INT64_MIN;                                                              \
            aq64[M] = (B1) < nt ? (Q1) : 0;                                                                            \
        } else {                                                                                                       \
            bp_f[M] = (B0) < nb ? tab0_f64[-(B0)] : NAN;                                                               \
            ap_f[M] = (B1) < nt ? tab_f64[B1] : NAN;                                                                   \
            tbq[batch_n] = (B0) < nb ? (Q0) : 0;                                                                       \
            taq[batch_n] = (B1) < nt ? (Q1) : 0;                                                                       \
            if (++batch_n == RA_STRIP) {                                                                               \
                book_f64_from_i64(tbq, batch_n, J->qty_scale, bq_f + batch_m0);                                        \
                book_f64_from_i64(taq, batch_n, J->qty_scale, aq_f + batch_m0);                                        \
                batch_m0 += batch_n;                                                                                   \
                batch_n = 0;                                                                                           \
            }                                                                                                          \
        }                                                                                                              \
    } while (0)
    while (m < J->n_parent) {
        /* the strip [s, e): to the end of the next message with clears, at most RA_STRIP rows */
        int64_t e = s + RA_STRIP < J->n_child ? s + RA_STRIP : J->n_child;
        if (cm >= 0 && cend < e) e = cend;
        const int64_t sb0 = A->b0, sb1 = A->b1, sq0 = A->q0, sq1 = A->q1; /* the book at s */
        if (e > s) rarr_rows(A, s, e, ob, oa, oq0, oq1);
        /* the messages that end in (s, e], or at s with no rows */
        while (m < J->n_parent && mend + J->mrows[m] <= e) {
            if (m == cm) break;
            mend += J->mrows[m];
            int64_t b0, b1, q0, q1;
            if (mend > s) {
                const int64_t k = mend - 1 - s;
                b0 = ob[k]; b1 = oa[k];
                q0 = A->vw == 32 ? (int64_t)((uint32_t *)oq0)[k] : oq0[k];
                q1 = A->vw == 32 ? (int64_t)((uint32_t *)oq1)[k] : oq1[k];
            } else { b0 = sb0; b1 = sb1; q0 = sq0; q1 = sq1; }
            BV1_EMIT(m, b0, b1, q0, q1);
            m++;
        }
        if (m == cm && mend + J->mrows[m] == e) {
            /* the snapshot message's clears, then its view from the book */
            int64_t k0 = ci;
            while (ci < J->n_clr && J->clr[2 * ci] == (uint32_t)cm) ci++;
            for (int64_t k = k0; k < ci; k++) {
                if (A->vw == 32) ((uint32_t *)A->bk)[J->clr[2 * k + 1]] = 0;
                else ((int64_t *)A->bk)[J->clr[2 * k + 1]] = 0;
            }
            if (A->vw == 32) rarr_refix(A, 32);
            else rarr_refix(A, 64);
            mend += J->mrows[m];
            BV1_EMIT(m, A->b0, A->b1, A->q0, A->q1);
            m++;
            if (ci < J->n_clr) {
                cm = J->clr[2 * ci];
                while (ck <= cm) cend += J->mrows[ck++];
            } else {
                cm = -1;
            }
        }
        s = e;
    }
    if (as_float && batch_n > 0) {
        book_f64_from_i64(tbq, batch_n, J->qty_scale, bq_f + batch_m0);
        book_f64_from_i64(taq, batch_n, J->qty_scale, aq_f + batch_m0);
    }
#undef BV1_EMIT
}

/* The block's replay arrays into the read's result (aura_file_read_replay): one allocation per block, the sizes and
   the starting book (J->bk) in 32 bits when every one of them fits */
static int book_replay_out(BookJob *J) {
    const LevelLayout *L = J->L;
    const int64_t T = L->T, R = J->n_child, nb = L->cnt[0];
    const int64_t *sz = J->sout[0] ? J->sout[0] : J->sres[0];
    uint64_t hi = 0;
    for (int64_t k = 0; k < R; k++) hi |= (uint64_t)sz[k];
    for (int64_t n = 0; n < T; n++) hi |= (uint64_t)J->bk[n];
    const int vw = (hi >> 32) ? 64 : 32, iw = L->wide ? 32 : 16;
    const size_t a_idx = ((size_t)R * (size_t)(iw / 8) + 63) & ~(size_t)63;
    const size_t a_sz = ((size_t)R * (size_t)(vw / 8) + 63) & ~(size_t)63;
    const size_t a_px = ((size_t)T * 8 + 63) & ~(size_t)63;
    const size_t a_st = ((size_t)T * (size_t)(vw / 8) + 63) & ~(size_t)63;
    const size_t a_cl = ((size_t)J->n_clr * 4 + 63) & ~(size_t)63;
    uint8_t *mem = (uint8_t *)aura_aligned_alloc(64, a_idx + a_sz + a_px + a_st + 2 * a_cl + 64);
    if (!mem) return -2;
    J->rep->mem[J->blk] = mem;
    AuraReplayBlock *o = &J->rep->blk[J->blk];
    o->row0 = J->c_row0;
    o->rows = R;
    o->group0 = J->p_row0;
    o->groups = J->n_parent;
    o->index_width = iw;
    o->size_width = vw;
    o->bid_levels = nb;
    o->levels = T;
    uint8_t *p = mem;
    memcpy(p, J->idx, (size_t)R * (size_t)(iw / 8));
    o->index = p; p += a_idx;
    if (vw == 32) { uint32_t *q = (uint32_t *)p; for (int64_t k = 0; k < R; k++) q[k] = (uint32_t)sz[k]; }
    else memcpy(p, sz, (size_t)R * 8);
    o->size = p; p += a_sz;
    int64_t *px = (int64_t *)p;
    for (int64_t n = 0; n < T; n++) px[n] = n < nb ? J->tab[nb - 1 - n] : J->tab[n];
    o->price = px; p += a_px;
    if (vw == 32) { uint32_t *q = (uint32_t *)p; for (int64_t n = 0; n < T; n++) q[n] = (uint32_t)J->bk[n]; }
    else memcpy(p, J->bk, (size_t)T * 8);
    o->start = p; p += a_st;
    uint32_t *cg = (uint32_t *)p, *cx = (uint32_t *)(p + a_cl);
    for (int64_t k = 0; k < J->n_clr; k++) { cg[k] = J->clr[2 * k]; cx[k] = J->clr[2 * k + 1]; }
    o->clears = J->n_clr;
    o->clear_group = cg;
    o->clear_index = cx;
    o->values = 1;
    o->value_width[0] = vw;
    o->value[0] = o->size;
    o->value_start[0] = o->start;
    for (int64_t m = 0; m < J->n_parent; m++) J->rep->group_rows[J->p_row0 + m] = J->mrows[m];
    return 0;
}

/* A read with several values: the starting book of each value, before pass 1 moves the slots */
__attribute__((noinline)) static void book_values_start(BookJob *J) {
    const int64_t T = J->L->T;
    for (int j = 0; j < J->rep->nv; j++) {
        const int64_t *v = J->val + BOOK_SLOTS * (int64_t)J->rep->vsc[j] * T;
        int64_t *st = J->vstart + (int64_t)j * T;
        for (int64_t n = 0; n < T; n++) st[n] = v[BOOK_SLOTS * n];
    }
}

/* The same for a read with several values (docs/replay.md): per value the starting book (J->vstart), a zero and the
   rows in one piece, each in 32 bits when every one of its values fits; the rows of every value start 64-byte
   aligned */
__attribute__((noinline)) static int book_replay_values_out(BookJob *J) {
    const LevelLayout *L = J->L;
    const int64_t T = L->T, R = J->n_child, nb = L->cnt[0];
    const int nv = J->rep->nv, iw = L->wide ? 32 : 16;
    const int64_t *rows[MAX_STATE_COLS];
    int vw[MAX_STATE_COLS];
    size_t a_front[MAX_STATE_COLS], a_rows[MAX_STATE_COLS], total = 0;
    for (int j = 0; j < nv; j++) {
        const int sc = J->rep->vsc[j];
        rows[j] = J->sout[sc] ? J->sout[sc] : J->sres[sc];
        const int64_t *st = J->vstart + (int64_t)j * T;
        uint64_t hi = 0;
        for (int64_t k = 0; k < R; k++) hi |= (uint64_t)rows[j][k];
        for (int64_t n = 0; n < T; n++) hi |= (uint64_t)st[n];
        vw[j] = (hi >> 32) ? 64 : 32;
        a_front[j] = ((size_t)(T + 1) * (size_t)(vw[j] / 8) + 63) & ~(size_t)63;
        a_rows[j] = ((size_t)R * (size_t)(vw[j] / 8) + 63) & ~(size_t)63;
        total += a_front[j] + a_rows[j];
    }
    const size_t a_idx = ((size_t)R * (size_t)(iw / 8) + 63) & ~(size_t)63;
    const size_t a_px = ((size_t)T * 8 + 63) & ~(size_t)63;
    const size_t a_cl = ((size_t)J->n_clr * 4 + 63) & ~(size_t)63;
    uint8_t *mem = (uint8_t *)aura_aligned_alloc(64, a_idx + total + a_px + 2 * a_cl + 64);
    if (!mem) return -2;
    J->rep->mem[J->blk] = mem;
    AuraReplayBlock *o = &J->rep->blk[J->blk];
    o->row0 = J->c_row0;
    o->rows = R;
    o->group0 = J->p_row0;
    o->groups = J->n_parent;
    o->index_width = iw;
    o->size_width = vw[0];
    o->bid_levels = nb;
    o->levels = T;
    o->values = nv;
    uint8_t *p = mem;
    memcpy(p, J->idx, (size_t)R * (size_t)(iw / 8));
    o->index = p; p += a_idx;
    for (int j = 0; j < nv; j++) {
        const int64_t *st = J->vstart + (int64_t)j * T;
        uint8_t *rw = p + a_front[j]; /* the rows; the zero and the starting book end right before them */
        if (vw[j] == 32) {
            uint32_t *q = (uint32_t *)rw;
            for (int64_t k = 0; k < R; k++) q[k] = (uint32_t)rows[j][k];
            q[-1] = 0;
            for (int64_t n = 0; n < T; n++) q[n - T - 1] = (uint32_t)st[n];
        } else {
            int64_t *q = (int64_t *)rw;
            memcpy(q, rows[j], (size_t)R * 8);
            q[-1] = 0;
            memcpy(q - T - 1, st, (size_t)T * 8);
        }
        o->value_width[j] = vw[j];
        o->value[j] = rw;
        o->value_start[j] = rw - (size_t)(T + 1) * (size_t)(vw[j] / 8);
        p = rw + a_rows[j];
    }
    o->size = o->value[0];
    o->start = o->value_start[0];
    int64_t *px = (int64_t *)p;
    for (int64_t n = 0; n < T; n++) px[n] = n < nb ? J->tab[nb - 1 - n] : J->tab[n];
    o->price = px; p += a_px;
    uint32_t *cg = (uint32_t *)p, *cx = (uint32_t *)(p + a_cl);
    for (int64_t k = 0; k < J->n_clr; k++) { cg[k] = J->clr[2 * k]; cx[k] = J->clr[2 * k + 1]; }
    o->clears = J->n_clr;
    o->clear_group = cg;
    o->clear_index = cx;
    for (int64_t m = 0; m < J->n_parent; m++) J->rep->group_rows[J->p_row0 + m] = J->mrows[m];
    return 0;
}

/* -2: no memory */
static int book_replay(BookJob *J) {
    const LevelLayout *L = J->L;
    const int64_t T = L->T;
    book_seed_mirror(J->val, J->S, L);
    /* each level's slots of each state column side by side (pass 1 reads two of them for every row) */
    for (int sc = 0; sc < J->S; sc++) {
        int64_t *v = J->val + BOOK_SLOTS * sc * T;
        for (int64_t n = T - 1; n >= 0; n--) { /* in place, top down */
            const int64_t c = v[n];
            v[BOOK_SLOTS * n] = c; v[BOOK_SLOTS * n + 1] = 0; v[BOOK_SLOTS * n + 2] = 0; v[BOOK_SLOTS * n + 3] = 0;
        }
    }
    if (J->view || J->rep) /* the starting book of column 0 (the arrays' start; the view's book) */
        for (int64_t n = 0; n < T; n++) J->bk[n] = J->val[BOOK_SLOTS * n];
    if (J->rep && J->rep->nv > 1) book_values_start(J); /* ... and of every value of the arrays */
    if (L->wide) book_sizes_t(J, 1);
    else book_sizes_t(J, 0);
    if (J->rep) return J->rep->nv > 1 ? book_replay_values_out(J) : book_replay_out(J);
    if (J->view && J->view->depth_k == 1) {
        /* the depth-1 view on the replay arrays: sizes narrowed to 32 bits where the block's sizes fit */
        RArr A;
        memset(&A, 0, sizeof(A));
        A.idx = J->idx;
        A.iw = L->wide ? 32 : 16;
        A.nb = L->cnt[0];
        A.nt = T;
        A.bk = J->bk;
        const int64_t *sz = J->sout[0] ? J->sout[0] : J->sres[0];
        uint32_t *s32 = (uint32_t *)J->sz32;
        int fits = rarr_narrow(sz, J->n_child, s32);
        for (int64_t n = 0; fits && n < T; n++) fits = (uint64_t)J->bk[n] >> 32 == 0; /* the starting book */
        A.vw = fits ? 32 : 64;
        A.size = fits ? (const void *)s32 : (const void *)sz;
        if (fits) {
            uint32_t *b = (uint32_t *)J->bk;
            for (int64_t n = 0; n < T; n++) b[n] = (uint32_t)J->bk[n];
            memset(b + T, 0, 9 * sizeof(uint32_t));
            rarr_rebest(&A, 32);
        } else {
            memset(J->bk + T, 0, 9 * sizeof(int64_t));
            rarr_rebest(&A, 64);
        }
        book_view1_arrays(J, &A);
    } else if (J->view) {
        if (L->wide) book_apply_view_t(J, 1);
        else book_apply_view_t(J, 0);
    }
    return 0;
}

/* One group run of mode 2 (lead_run8): level number p0 on row 0, then each row one plus its residual past the one
   before, negated by nm (all ones) for a falling side. Writes 8 rows whatever cnt is (the caller has
   room) and loops past 8; r has 8 readable items. */
#if defined(AURA_X86) && !defined(AURA_VARIANT) /* hand-written kernels: once, in the baseline pass */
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
        __m256i acc = _mm256_permute4x64_epi64(b, 0xFF); /* lane 3 of b already holds sum_{k=1..7}(r[k] + 1) */
        int64_t k = 8;
        for (; k + 4 <= cnt; k += 4) {
            __m256i x = _mm256_add_epi64(_mm256_loadu_si256((const __m256i *)(r + k)), one);
            x = _mm256_add_epi64(pfx_add4_i64(x), acc);
            _mm256_storeu_si256((__m256i *)(o + k), _mm256_add_epi64(vp, _mm256_sub_epi64(_mm256_xor_si256(x, vm), vm)));
            acc = _mm256_permute4x64_epi64(x, 0xFF);
        }
        uint64_t c = (uint64_t)_mm256_extract_epi64(acc, 0);
        for (; k < cnt; k++) { c += (uint64_t)r[k] + 1; o[k] = p0 + ((c ^ nm) - nm); }
    }
}
#elif defined(AURA_ARM64)
static inline void lead_run8_neon(const int64_t *restrict r, uint64_t *restrict o, int64_t cnt, uint64_t p0,
                                  uint64_t nm) {
    const uint64x2_t one = vdupq_n_u64(1), z = vdupq_n_u64(0);
    const uint64x2_t vm = vdupq_n_u64(nm), vp = vdupq_n_u64(p0);
    uint64x2_t a0 = vaddq_u64(vld1q_u64((const uint64_t *)r), one);
    uint64x2_t a1 = vaddq_u64(vld1q_u64((const uint64_t *)(r + 2)), one);
    uint64x2_t b0 = vaddq_u64(vld1q_u64((const uint64_t *)(r + 4)), one);
    uint64x2_t b1 = vaddq_u64(vld1q_u64((const uint64_t *)(r + 6)), one);
    a0 = vsetq_lane_u64(0, a0, 0); /* row 0 adds nothing */
    a1 = vaddq_u64(a1, vextq_u64(z, a1, 1));
    a1 = vaddq_u64(a1, vdupq_laneq_u64(a0, 1));
    b0 = vaddq_u64(b0, vextq_u64(z, b0, 1));
    b1 = vaddq_u64(b1, vextq_u64(z, b1, 1));
    b1 = vaddq_u64(b1, vdupq_laneq_u64(b0, 1));
    const uint64x2_t s3 = vdupq_laneq_u64(a1, 1);
    b0 = vaddq_u64(b0, s3);
    b1 = vaddq_u64(b1, s3);
    vst1q_u64(o + 0, vaddq_u64(vp, vsubq_u64(veorq_u64(a0, vm), vm)));
    vst1q_u64(o + 2, vaddq_u64(vp, vsubq_u64(veorq_u64(a1, vm), vm)));
    vst1q_u64(o + 4, vaddq_u64(vp, vsubq_u64(veorq_u64(b0, vm), vm)));
    vst1q_u64(o + 6, vaddq_u64(vp, vsubq_u64(veorq_u64(b1, vm), vm)));
    if (__builtin_expect(cnt > 8, 0)) {
        uint64x2_t acc = vdupq_laneq_u64(b1, 1);
        int64_t k = 8;
        for (; k + 4 <= cnt; k += 4) {
            uint64x2_t x0 = vaddq_u64(vld1q_u64((const uint64_t *)(r + k)), one);
            uint64x2_t x1 = vaddq_u64(vld1q_u64((const uint64_t *)(r + k + 2)), one);
            x0 = vaddq_u64(x0, vextq_u64(z, x0, 1));
            x1 = vaddq_u64(x1, vextq_u64(z, x1, 1));
            x1 = vaddq_u64(x1, vdupq_laneq_u64(x0, 1));
            x0 = vaddq_u64(x0, acc);
            x1 = vaddq_u64(x1, acc);
            vst1q_u64(o + k,     vaddq_u64(vp, vsubq_u64(veorq_u64(x0, vm), vm)));
            vst1q_u64(o + k + 2, vaddq_u64(vp, vsubq_u64(veorq_u64(x1, vm), vm)));
            acc = vdupq_laneq_u64(x1, 1);
        }
        uint64_t c = vgetq_lane_u64(acc, 0);
        for (; k < cnt; k++) { c += (uint64_t)r[k] + 1; o[k] = p0 + ((c ^ nm) - nm); }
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
#ifndef AURA_VARIANT /* types and data: once, in the baseline pass (see csrc/aura.c) */
typedef void (*LeadRun8Fn)(const int64_t *restrict, uint64_t *restrict, int64_t, uint64_t, uint64_t);
#endif

/* Mode 2 (7.5): every group run's first level number against the group's lead (book_lead0 at the start of the
   block), the later rows one plus their residual past the row before. Runs are short and groups empty at random,
   so each run writes 8 numbers without a branch on its count (the next run overwrites the spill) and only longer
   runs loop. `res` must have 8 readable items past n_child; `lvl` has room for 8 more. Arithmetic wraps: a
   damaged file gives numbers that book_lvl_check refuses. */
static inline __attribute__((always_inline)) void
book_lvl_lead_t(const AuraSchema *s, const LevelLayout *L, const int64_t *res, int64_t *lvl, int64_t *const *gc,
                int64_t n_parent, int64_t n_child, LeadRun8Fn lead_run8) {
    uint64_t lead[AURA_MAX_GROUPS], neg[AURA_MAX_GROUPS];
    const int ng = s->num_groups;
    for (int g = 0; g < ng; g++) {
        int dir = book_dir(s, g);
        neg[g] = dir < 0 ? ~0ULL : 0; /* x -> (x ^ neg) - neg negates for a falling group */
        lead[g] = (uint64_t)book_lead0(L, g, dir);
    }
    int64_t pos = 0, m = 0;
    if (ng == 2) {
        /* a book's two sides: leads in registers, one message per step while both runs have room */
        uint64_t l0 = lead[0], l1 = lead[1];
        const uint64_t m0 = neg[0], m1 = neg[1];
        const int64_t *g0 = gc[0], *g1 = gc[1];
        for (; m < n_parent; m++) {
            int64_t c0 = g0[m], c1 = g1[m];
            if (pos + c0 + 16 > n_child) break; /* the rest row by row, below */
            uint64_t p = l0 + (((uint64_t)res[pos] ^ m0) - m0);
            lead_run8(res + pos, (uint64_t *)lvl + pos, c0, p, m0);
            l0 = c0 > 0 ? p : l0;
            pos += c0;
            p = l1 + (((uint64_t)res[pos] ^ m1) - m1);
            lead_run8(res + pos, (uint64_t *)lvl + pos, c1, p, m1);
            l1 = c1 > 0 ? p : l1;
            pos += c1;
        }
        lead[0] = l0;
        lead[1] = l1;
    }
    for (; m < n_parent; m++) {
        for (int g = 0; g < ng; g++) {
            int64_t cnt = gc[g][m];
            const int64_t *r = res + pos;
            uint64_t nm = neg[g];
            uint64_t p0 = lead[g] + (((uint64_t)r[0] ^ nm) - nm);
            if (pos + 8 <= n_child) {
                lead_run8(r, (uint64_t *)lvl + pos, cnt, p0, nm);
            } else if (cnt > 0) {
                uint64_t *o = (uint64_t *)lvl + pos, c = 0;
                o[0] = p0;
                for (int64_t k = 1; k < cnt; k++) { c += (uint64_t)r[k] + 1; o[k] = p0 + ((c ^ nm) - nm); }
            }
            lead[g] = cnt > 0 ? p0 : lead[g];
            pos += cnt;
        }
    }
}

/* Mode 2 (7.5) straight to the replay's index, checked and narrowed to 16 or 32 bits in two passes over the block,
   in 32-bit arithmetic (no int64 level numbers, no lvl_grp buffer, no pass 3): for a book of two groups whose group
   0 falls and group 1 rises. In the replay's numbering (group 0 mirrored) a run's first index is the group's previous
   first index plus the run's first residual (a chain over runs, not rows), and each later row adds its residual + 1
   (wrapping: a run need not be sorted).
   1. per row: E[k] = the running sum of residual + 1 over the rows before k (E[0] = 0), the low 32 bits, into e;
      and the residual's range (every residual must lie in [-2^31, 2^31));
   2. per run: d = lead - 1 - E[first row]; every row's index is d + E[row + 1] (the first row's is the new lead),
      range-checked against the run's group bounds (masked to live lanes 0..c-1) and narrowed directly to uint16
      (or stored as uint32 when L->wide) in one pass!
   Exact as the 64-bit numbers would be: every residual lies in [-2^31, 2^31) (pass 1), so from an index in range
   [0, T), T < 2^31, the next one's true value is within 2^31 of it, and the 32-bit value in range is the true value.
   res has 8 readable items past n_child (0); e room for n_child + 9 uint32s; idx room for n_child + 16 entries.
   -1: damaged. */

static inline __attribute__((always_inline)) uint32_t book_fused_sel(uint32_t lead, int64_t c, uint32_t f) {
    /* a select, not a branch (groups empty at random); the compilers turn the plain form into a branch here */
#if defined(AURA_X86)
    __asm__("testq %[c], %[c]\n\tcmovg %[f], %[l]" : [l] "+r"(lead) : [c] "r"(c), [f] "r"(f) : "cc");
    return lead;
#else
    uint32_t keep = (uint32_t)(c > 0) - 1u;
    __asm__("" : "+r"(keep));
    return (f & ~keep) | (lead & keep);
#endif
}

#if defined(AURA_X86) && defined(AURA_VARIANT)
static inline __attribute__((always_inline)) int
book_fused_runs_avx2_t(int64_t *const *gc, int64_t n_parent, uint32_t cnt0, uint32_t cnt1,
                       const uint32_t *restrict e, void *restrict idx, const int wide) {
    const int64_t *g0 = gc[0], *g1 = gc[1];
    uint16_t *restrict o16 = (uint16_t *)idx;
    uint32_t *restrict o32 = (uint32_t *)idx;
    const __m256i sign = _mm256_set1_epi32((int)0x80000000u);
    const __m256i all1 = _mm256_set1_epi32(-1);
    const __m256i vcnt0 = _mm256_set1_epi32((int)cnt0);
    const __m256i vlim0 = _mm256_set1_epi32((int)(cnt0 ^ 0x80000000u));
    const __m256i vlim1 = _mm256_set1_epi32((int)(cnt1 ^ 0x80000000u));
    __m256i vbad = _mm256_setzero_si256();
    uint32_t l0 = 0, l1 = cnt0;
    int64_t pos = 0;
#define BF_PUT8(P, V)                                                                                                  \
    do {                                                                                                               \
        if (!wide) {                                                                                                   \
            const __m256i pk_ = _mm256_permute4x64_epi64(_mm256_packus_epi32((V), (V)), 0xD8);                         \
            _mm_storeu_si128((__m128i *)(o16 + (P)), _mm256_castsi256_si128(pk_));                                     \
        } else {                                                                                                       \
            _mm256_storeu_si256((__m256i *)(o32 + (P)), (V));                                                          \
        }                                                                                                              \
    } while (0)
#define BF_RUN_AVX2(LEAD, C, IS_ASK)                                                                                   \
    do {                                                                                                               \
        const int64_t c_ = (C);                                                                                        \
        const uint32_t d_ = (LEAD) - 1u - e[pos], f_ = d_ + e[pos + 1];                                                \
        const __m256i vd_ = _mm256_set1_epi32((int)d_);                                                                \
        const __m256i vlim_ = (IS_ASK) ? vlim1 : vlim0;                                                                \
        {                                                                                                              \
            const __m256i v_ = _mm256_add_epi32(_mm256_loadu_si256((const __m256i *)(e + pos + 1)), vd_);              \
            const __m256i u_ = (IS_ASK) ? _mm256_sub_epi32(v_, vcnt0) : v_;                                            \
            const __m256i ok_ = _mm256_cmpgt_epi32(vlim_, _mm256_xor_si256(u_, sign));                                 \
            const int rem_ = c_ < 8 ? (int)c_ : 8;                                                                     \
            const __m256i live_ = _mm256_loadu_si256((const __m256i *)(FUSED_MASK8 + 8 - rem_));                       \
            vbad = _mm256_or_si256(vbad, _mm256_andnot_si256(ok_, live_));                                             \
            BF_PUT8(pos, v_);                                                                                          \
        }                                                                                                              \
        if (__builtin_expect(c_ > 8, 0)) {                                                                             \
            int64_t j_ = 8;                                                                                            \
            for (; j_ + 8 <= c_; j_ += 8) {                                                                            \
                const __m256i v_ = _mm256_add_epi32(_mm256_loadu_si256((const __m256i *)(e + pos + j_ + 1)), vd_);     \
                const __m256i u_ = (IS_ASK) ? _mm256_sub_epi32(v_, vcnt0) : v_;                                        \
                const __m256i ok_ = _mm256_cmpgt_epi32(vlim_, _mm256_xor_si256(u_, sign));                             \
                vbad = _mm256_or_si256(vbad, _mm256_andnot_si256(ok_, all1));                                          \
                BF_PUT8(pos + j_, v_);                                                                                 \
            }                                                                                                          \
            if (j_ < c_) {                                                                                             \
                const __m256i v_ = _mm256_add_epi32(_mm256_loadu_si256((const __m256i *)(e + pos + j_ + 1)), vd_);     \
                const __m256i u_ = (IS_ASK) ? _mm256_sub_epi32(v_, vcnt0) : v_;                                        \
                const __m256i ok_ = _mm256_cmpgt_epi32(vlim_, _mm256_xor_si256(u_, sign));                             \
                const __m256i live_ = _mm256_loadu_si256((const __m256i *)(FUSED_MASK8 + 8 - (int)(c_ - j_)));         \
                vbad = _mm256_or_si256(vbad, _mm256_andnot_si256(ok_, live_));                                         \
                BF_PUT8(pos + j_, v_);                                                                                 \
            }                                                                                                          \
        }                                                                                                              \
        (LEAD) = book_fused_sel((LEAD), c_, f_);                                                                       \
        pos += c_;                                                                                                     \
    } while (0)
    for (int64_t m = 0; m < n_parent; m++) {
        BF_RUN_AVX2(l0, g0[m], 0);
        BF_RUN_AVX2(l1, g1[m], 1);
    }
#undef BF_RUN_AVX2
#undef BF_PUT8
    return !_mm256_testz_si256(vbad, vbad) ? -1 : 0;
}
#endif

#if defined(AURA_ARM64)
static inline __attribute__((always_inline)) int
book_fused_runs_neon_t(int64_t *const *gc, int64_t n_parent, uint32_t cnt0, uint32_t cnt1,
                       const uint32_t *restrict e, void *restrict idx, const int wide) {
    const int64_t *g0 = gc[0], *g1 = gc[1];
    uint16_t *restrict o16 = (uint16_t *)idx;
    uint32_t *restrict o32 = (uint32_t *)idx;
    const uint32x4_t vcnt0 = vdupq_n_u32(cnt0);
    const uint32x4_t vlim0 = vdupq_n_u32(cnt0);
    const uint32x4_t vlim1 = vdupq_n_u32(cnt1);
    uint32x4_t vbad = vdupq_n_u32(0);
    uint32_t l0 = 0, l1 = cnt0;
    int64_t pos = 0;
#define BF_PUT4(P, V)                                                                                                  \
    do {                                                                                                               \
        if (!wide) vst1_u16(o16 + (P), vmovn_u32(V));                                                                  \
        else vst1q_u32(o32 + (P), (V));                                                                                \
    } while (0)
#define BF_RUN_NEON(LEAD, C, IS_ASK)                                                                                   \
    do {                                                                                                               \
        const int64_t c_ = (C);                                                                                        \
        const uint32_t d_ = (LEAD) - 1u - e[pos], f_ = d_ + e[pos + 1];                                                \
        const uint32x4_t vd_ = vdupq_n_u32(d_);                                                                        \
        const uint32x4_t vlim_ = (IS_ASK) ? vlim1 : vlim0;                                                             \
        {                                                                                                              \
            const uint32x4_t v_ = vaddq_u32(vld1q_u32(e + pos + 1), vd_);                                              \
            const uint32x4_t u_ = (IS_ASK) ? vsubq_u32(v_, vcnt0) : v_;                                                \
            const uint32x4_t bad_ = vcgeq_u32(u_, vlim_);                                                              \
            const int rem_ = c_ < 4 ? (int)c_ : 4;                                                                     \
            const uint32x4_t live_ = vld1q_u32(FUSED_MASK8 + 8 - rem_);                                                \
            vbad = vorrq_u32(vbad, vandq_u32(bad_, live_));                                                            \
            BF_PUT4(pos, v_);                                                                                          \
        }                                                                                                              \
        if (__builtin_expect(c_ > 4, 0)) {                                                                             \
            int64_t j_ = 4;                                                                                            \
            for (; j_ + 4 <= c_; j_ += 4) {                                                                            \
                const uint32x4_t v_ = vaddq_u32(vld1q_u32(e + pos + j_ + 1), vd_);                                     \
                const uint32x4_t u_ = (IS_ASK) ? vsubq_u32(v_, vcnt0) : v_;                                            \
                vbad = vorrq_u32(vbad, vcgeq_u32(u_, vlim_));                                                          \
                BF_PUT4(pos + j_, v_);                                                                                 \
            }                                                                                                          \
            if (j_ < c_) {                                                                                             \
                const uint32x4_t v_ = vaddq_u32(vld1q_u32(e + pos + j_ + 1), vd_);                                     \
                const uint32x4_t u_ = (IS_ASK) ? vsubq_u32(v_, vcnt0) : v_;                                            \
                const uint32x4_t live_ = vld1q_u32(FUSED_MASK8 + 8 - (int)(c_ - j_));                                  \
                vbad = vorrq_u32(vbad, vandq_u32(vcgeq_u32(u_, vlim_), live_));                                        \
                BF_PUT4(pos + j_, v_);                                                                                 \
            }                                                                                                          \
        }                                                                                                              \
        (LEAD) = book_fused_sel((LEAD), c_, f_);                                                                       \
        pos += c_;                                                                                                     \
    } while (0)
    for (int64_t m = 0; m < n_parent; m++) {
        BF_RUN_NEON(l0, g0[m], 0);
        BF_RUN_NEON(l1, g1[m], 1);
    }
#undef BF_RUN_NEON
#undef BF_PUT4
    return vmaxvq_u32(vbad) ? -1 : 0;
}
#endif

static inline __attribute__((always_inline)) int
book_fused_runs_scalar_t(int64_t *const *gc, int64_t n_parent, uint32_t cnt0, uint32_t cnt1,
                         const uint32_t *restrict e, void *restrict idx, const int wide) {
    const int64_t *g0 = gc[0], *g1 = gc[1];
    uint16_t *restrict o16 = (uint16_t *)idx;
    uint32_t *restrict o32 = (uint32_t *)idx;
    uint32_t l0 = 0, l1 = cnt0, bad = 0;
    int64_t pos = 0;
    for (int64_t m = 0; m < n_parent; m++) {
        const int64_t c0 = g0[m], c1 = g1[m];
        {
            const uint32_t d = l0 - 1u - e[pos], f = d + e[pos + 1];
            for (int64_t j = 0; j < c0; j++) {
                const uint32_t v = d + e[pos + j + 1];
                bad |= (uint32_t)(v >= cnt0);
                if (!wide) o16[pos + j] = (uint16_t)v;
                else o32[pos + j] = v;
            }
            l0 = book_fused_sel(l0, c0, f);
            pos += c0;
        }
        {
            const uint32_t d = l1 - 1u - e[pos], f = d + e[pos + 1];
            for (int64_t j = 0; j < c1; j++) {
                const uint32_t v = d + e[pos + j + 1];
                bad |= (uint32_t)(v - cnt0 >= cnt1);
                if (!wide) o16[pos + j] = (uint16_t)v;
                else o32[pos + j] = v;
            }
            l1 = book_fused_sel(l1, c1, f);
            pos += c1;
        }
    }
    return bad ? -1 : 0;
}

static __attribute__((noinline)) int book_fused_runs(int64_t *const *gc, int64_t n_parent, uint32_t cnt0,
                                                     uint32_t cnt1, const uint32_t *e, void *idx, int wide,
                                                     int use_neon) {
#if defined(AURA_X86) && defined(AURA_VARIANT)
    (void)use_neon;
    if (!wide) return book_fused_runs_avx2_t(gc, n_parent, cnt0, cnt1, e, idx, 0);
    return book_fused_runs_avx2_t(gc, n_parent, cnt0, cnt1, e, idx, 1);
#elif defined(AURA_ARM64)
    if (use_neon) {
        if (!wide) return book_fused_runs_neon_t(gc, n_parent, cnt0, cnt1, e, idx, 0);
        return book_fused_runs_neon_t(gc, n_parent, cnt0, cnt1, e, idx, 1);
    }
#else
    (void)use_neon;
#endif
    if (!wide) return book_fused_runs_scalar_t(gc, n_parent, cnt0, cnt1, e, idx, 0);
    return book_fused_runs_scalar_t(gc, n_parent, cnt0, cnt1, e, idx, 1);
}

static __attribute__((noinline)) int book_lvl_fused(const LevelLayout *L, const int64_t *res, int64_t *const *gc,
                                                    int64_t n_parent, int64_t n_child, uint32_t *e, void *idx) {
    const uint32_t cnt0 = (uint32_t)L->cnt[0], cnt1 = (uint32_t)L->cnt[1];
    const int64_t nn = n_child + 8;
    const int use_neon = isa() == ISA_NEON;
    /* 1. the running sums (exclusive): e[k + 1] = e[k] + residual k + 1 */
    e[0] = 0;
    int64_t k = 0;
    uint32_t run = 0;
    uint64_t far = 0; /* the high half of residual + 2^31: every residual must lie in [-2^31, 2^31) */
#if defined(AURA_X86) && defined(AURA_VARIANT)
    {
        const __m256i one = _mm256_set1_epi64x(1), lo32 = _mm256_setr_epi32(0, 2, 4, 6, 1, 3, 5, 7);
        const __m256i seven = _mm256_set1_epi32(7), three = _mm256_set1_epi32(3);
        const __m256i bias = _mm256_set1_epi64x(1LL << 31);
        __m256i acc = _mm256_setzero_si256(), big = _mm256_setzero_si256();
        for (; k + 8 <= nn; k += 8) {
            const __m256i ra = _mm256_loadu_si256((const __m256i *)(res + k)), rb = _mm256_loadu_si256((const __m256i *)(res + k + 4));
            big = _mm256_or_si256(big, _mm256_or_si256(_mm256_add_epi64(ra, bias), _mm256_add_epi64(rb, bias)));
            const __m256i a = _mm256_add_epi64(ra, one), b = _mm256_add_epi64(rb, one);
            /* the low 32 bits of the 8 rows in order */
            __m256i x = _mm256_permutevar8x32_epi32(_mm256_blend_epi32(a, _mm256_slli_epi64(b, 32), 0xAA), lo32);
            x = _mm256_add_epi32(x, _mm256_slli_si256(x, 4));
            x = _mm256_add_epi32(x, _mm256_slli_si256(x, 8));
            x = _mm256_add_epi32(x, _mm256_blend_epi32(_mm256_setzero_si256(), _mm256_permutevar8x32_epi32(x, three), 0xF0));
            x = _mm256_add_epi32(x, acc);
            _mm256_storeu_si256((__m256i *)(e + k + 1), x);
            acc = _mm256_permutevar8x32_epi32(x, seven);
        }
        run = e[k];
        _Alignas(32) uint64_t b4[4];
        _mm256_store_si256((__m256i *)b4, big);
        far = b4[0] | b4[1] | b4[2] | b4[3];
    }
#elif defined(AURA_ARM64)
    if (use_neon) {
        const uint64x2_t one64 = vdupq_n_u64(1), bias64 = vdupq_n_u64(1ULL << 31);
        const uint32x4_t zero32 = vdupq_n_u32(0);
        uint32x4_t acc = zero32;
        uint64x2_t big0 = vdupq_n_u64(0), big1 = vdupq_n_u64(0);
        for (; k + 8 <= nn; k += 8) {
            const uint64x2_t ra0 = vld1q_u64((const uint64_t *)(res + k));
            const uint64x2_t rb0 = vld1q_u64((const uint64_t *)(res + k + 2));
            const uint64x2_t ra1 = vld1q_u64((const uint64_t *)(res + k + 4));
            const uint64x2_t rb1 = vld1q_u64((const uint64_t *)(res + k + 6));
            big0 = vorrq_u64(big0, vorrq_u64(vaddq_u64(ra0, bias64), vaddq_u64(rb0, bias64)));
            big1 = vorrq_u64(big1, vorrq_u64(vaddq_u64(ra1, bias64), vaddq_u64(rb1, bias64)));
            uint32x4_t x0 = vmovn_high_u64(vmovn_u64(vaddq_u64(ra0, one64)), vaddq_u64(rb0, one64));
            uint32x4_t x1 = vmovn_high_u64(vmovn_u64(vaddq_u64(ra1, one64)), vaddq_u64(rb1, one64));
            x0 = vaddq_u32(x0, vextq_u32(zero32, x0, 3));
            x0 = vaddq_u32(x0, vextq_u32(zero32, x0, 2));
            x1 = vaddq_u32(x1, vextq_u32(zero32, x1, 3));
            x1 = vaddq_u32(x1, vextq_u32(zero32, x1, 2));
            x1 = vaddq_u32(x1, vdupq_laneq_u32(x0, 3));
            vst1q_u32(e + k + 1, vaddq_u32(x0, acc));
            vst1q_u32(e + k + 5, vaddq_u32(x1, acc));
            acc = vaddq_u32(acc, vdupq_laneq_u32(x1, 3));
        }
        run = e[k];
        const uint64x2_t big = vorrq_u64(big0, big1);
        far = vgetq_lane_u64(big, 0) | vgetq_lane_u64(big, 1);
    }
#endif
    for (; k < nn; k++) {
        far |= (uint64_t)res[k] + (1ULL << 31);
        run += (uint32_t)res[k] + 1;
        e[k + 1] = run;
    }
    if (far >> 32) return -1;
    /* 2. indexes range-checked and narrowed directly to 16 or 32 bits, a run at a time */
    return book_fused_runs(gc, n_parent, cnt0, cnt1, e, idx, L->wide, use_neon);
}

/* book_lvl_lead_t compiled for each variant (lead_run8 is a constant there, so it inlines) */
#if defined(AURA_X86) && !defined(AURA_VARIANT) /* hand-written kernels: once, in the baseline pass */
static AURA_TGT_AVX2 void book_lvl_lead_avx2(const AuraSchema *s, const LevelLayout *L, const int64_t *res,
                                             int64_t *lvl, int64_t *const *gc, int64_t n_parent, int64_t n_child) {
    book_lvl_lead_t(s, L, res, lvl, gc, n_parent, n_child, lead_run8_avx2);
}
#elif defined(AURA_ARM64)
static void book_lvl_lead_neon(const AuraSchema *s, const LevelLayout *L, const int64_t *res,
                               int64_t *lvl, int64_t *const *gc, int64_t n_parent, int64_t n_child) {
    book_lvl_lead_t(s, L, res, lvl, gc, n_parent, n_child, lead_run8_neon);
}
#endif
static void book_lvl_lead(const AuraSchema *s, const LevelLayout *L, const int64_t *res, int64_t *lvl,
                          int64_t *const *gc, int64_t n_parent, int64_t n_child) {
#if defined(AURA_X86)
    if (isa() >= ISA_AVX2) { book_lvl_lead_avx2(s, L, res, lvl, gc, n_parent, n_child); return; }
#elif defined(AURA_ARM64)
    if (isa() == ISA_NEON) { book_lvl_lead_neon(s, L, res, lvl, gc, n_parent, n_child); return; }
#endif
    book_lvl_lead_t(s, L, res, lvl, gc, n_parent, n_child, lead_run8_scalar);
}
