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
    uint64_t           row_hi[MAX_STATE_COLS]; /* bitwise OR of every emitted size per column (pass 1 width check) */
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
   Markstein FMA) on x86-64, 4x-unrolled branch-free hardware vdivq_f64 on ARM64 NEON (bit-exact for every int64_t
   and 1 <= scale <= 22, >2x faster than Markstein FMA on Apple Silicon), and exact division on scalar.
   src and dst must not alias. */
static inline void book_f64_from_i64_isa(const int64_t *restrict src, int64_t n, uint8_t scale, double *restrict dst,
                                         int use_neon) {
    if (n <= 0) return;
#if defined(AURA_X86)
    (void)use_neon;
    emit_f64_strip(src, n, scale, dst, 0, 0);
#elif defined(AURA_ARM64)
    if (use_neon) {
        if (scale == 0) {
            int64_t i = 0;
            for (; i + 8 <= n; i += 8) {
                vst1q_f64(dst + i,     vcvtq_f64_s64(vld1q_s64(src + i)));
                vst1q_f64(dst + i + 2, vcvtq_f64_s64(vld1q_s64(src + i + 2)));
                vst1q_f64(dst + i + 4, vcvtq_f64_s64(vld1q_s64(src + i + 4)));
                vst1q_f64(dst + i + 6, vcvtq_f64_s64(vld1q_s64(src + i + 6)));
            }
            for (; i + 2 <= n; i += 2) vst1q_f64(dst + i, vcvtq_f64_s64(vld1q_s64(src + i)));
            for (; i < n; i++) dst[i] = (double)src[i];
            return;
        }
        const double p10 = P10D[scale <= 22 ? scale : 0];
        const float64x2_t vp10 = vdupq_n_f64(p10);
        int64_t i = 0;
        for (; i + 8 <= n; i += 8) {
            vst1q_f64(dst + i,     vdivq_f64(vcvtq_f64_s64(vld1q_s64(src + i)),     vp10));
            vst1q_f64(dst + i + 2, vdivq_f64(vcvtq_f64_s64(vld1q_s64(src + i + 2)), vp10));
            vst1q_f64(dst + i + 4, vdivq_f64(vcvtq_f64_s64(vld1q_s64(src + i + 4)), vp10));
            vst1q_f64(dst + i + 6, vdivq_f64(vcvtq_f64_s64(vld1q_s64(src + i + 6)), vp10));
        }
        for (; i + 2 <= n; i += 2) vst1q_f64(dst + i, vdivq_f64(vcvtq_f64_s64(vld1q_s64(src + i)), vp10));
        for (; i < n; i++) dst[i] = (double)src[i] / p10;
        return;
    }
    if (scale == 0) {
        for (int64_t i = 0; i < n; i++) dst[i] = (double)src[i];
    } else {
        const double p10 = P10D[scale <= 22 ? scale : 0];
        for (int64_t i = 0; i < n; i++) dst[i] = (double)src[i] / p10;
    }
#else
    (void)use_neon;
    emit_f64_strip(src, n, scale, dst, 0, 0);
#endif
}

static void book_f64_from_i64(const int64_t *restrict src, int64_t n, uint8_t scale, double *restrict dst) {
#if defined(AURA_ARM64)
    book_f64_from_i64_isa(src, n, scale, dst, isa() == ISA_NEON);
#else
    book_f64_from_i64_isa(src, n, scale, dst, 0);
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
   into the level's slots and one into the output, fusing the 32-bit-fit OR into *hi_io. rr and out may alias when
   sout == NULL, so only idx, s0, s1, cp, and hi_io are restrict. */
static inline __attribute__((always_inline)) void book_sizes_rows(const void *restrict idx, const int wide, int64_t i0,
                                                                   int64_t i1, const int64_t *rr,
                                                                   const uint8_t *restrict s0,
                                                                   const uint8_t *restrict s1, int64_t *restrict cp,
                                                                   int64_t *out, uint64_t *restrict hi_io) {
    uint64_t hi = *hi_io;
    for (int64_t i = i0; i < i1; i++) {
        const int64_t n4 = BOOK_SLOTS * BOOK_IDX(idx, wide, i);
        const int64_t nv = (int64_t)((uint64_t)cp[n4 + s0[i]] + (uint64_t)rr[i]);
        const int64_t pv = cp[n4 + s1[i]];
        cp[n4 + 1] = pv;
        cp[n4] = nv;
        out[i] = nv;
        hi |= (uint64_t)nv;
    }
    *hi_io = hi;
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
        J->row_hi[sc] = 0;
        if (J->sres[sc]) book_kind_slots(s0[sc], s1[sc], J->n_child);
    }
    if (!J->snap) {
        for (int sc = 0; sc < J->S; sc++)
            if (J->sres[sc])
                book_sizes_rows(J->idx, wide, 0, J->n_child, J->sres[sc], s0[sc], s1[sc], cp[sc], out[sc], &J->row_hi[sc]);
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
                if (J->sres[sc])
                    book_sizes_rows(J->idx, wide, pos, pos + run, J->sres[sc], s0[sc], s1[sc], cp[sc], out[sc], &J->row_hi[sc]);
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
            if (J->sres[sc])
                book_sizes_rows(J->idx, wide, pos, pos + cm, J->sres[sc], s0[sc], s1[sc], cp[sc], out[sc], &J->row_hi[sc]);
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

/* Emit the top dcap resting levels of one side [start, end) directly into px_dst/qty_dst (int64 ticks or directly as
   double when as_float, avoiding a second pass over the output). Uses the L1 occupancy bitset when present (64 empty
   levels per load via ctzll). Returns the cutoff index `last`: index of the dcap-th resting level, or end - 1 if fewer
   than dcap levels rest (so any update at n <= last on that side marks the side dirty). */
static inline __attribute__((always_inline)) int64_t
book_emit_side(const int64_t *tab, const double *tab_f64, const int64_t *cur, const uint64_t *occ, int64_t start,
               int64_t end, int64_t end0, int32_t dcap, const int is_bid, const int as_float, uint8_t qty_scale,
               const int use_neon, void *px_dst, void *qty_dst) {
    int64_t last_idx = end - 1;
    int32_t d = 0;
    if (!as_float) {
        int64_t *restrict px = (int64_t *)px_dst, *restrict qy = (int64_t *)qty_dst;
        const int64_t *t0 = tab + end0 - 1;
        if (occ) {
            if (start < end) {
                int64_t w = start >> 6;
                const int64_t wend = (end + 63) >> 6;
                uint64_t bits = occ[w] & (~0ULL << (start & 63));
                for (;;) {
                    while (bits) {
                        const int64_t idx = (w << 6) + __builtin_ctzll(bits);
                        if (idx >= end) goto done_i64;
                        bits &= bits - 1;
                        px[d] = is_bid ? t0[-idx] : tab[idx];
                        qy[d] = cur[idx];
                        last_idx = idx;
                        if (++d == dcap) goto done_i64;
                    }
                    if (++w >= wend) break;
                    bits = occ[w];
                }
            }
        done_i64:;
        } else {
            for (int64_t k = start; d < dcap && k < end;) {
                px[d] = is_bid ? t0[-k] : tab[k];
                qy[d] = cur[k];
                last_idx = k;
                d++;
                if (d < dcap) k = book_rest_above_isa(cur, k, end, use_neon);
            }
        }
        for (int32_t j = d; j < dcap; j++) { px[j] = INT64_MIN; qy[j] = 0; }
    } else {
        double *restrict px = (double *)px_dst, *restrict qy = (double *)qty_dst;
        const double *t0 = tab_f64 + end0 - 1;
        int64_t qt[64];
        if (occ) {
            if (start < end) {
                int64_t w = start >> 6;
                const int64_t wend = (end + 63) >> 6;
                uint64_t bits = occ[w] & (~0ULL << (start & 63));
                for (;;) {
                    while (bits) {
                        const int64_t idx = (w << 6) + __builtin_ctzll(bits);
                        if (idx >= end) goto done_f64;
                        bits &= bits - 1;
                        px[d] = is_bid ? t0[-idx] : tab_f64[idx];
                        qt[d] = cur[idx];
                        last_idx = idx;
                        if (++d == dcap) goto done_f64;
                    }
                    if (++w >= wend) break;
                    bits = occ[w];
                }
            }
        done_f64:;
        } else {
            for (int64_t k = start; d < dcap && k < end;) {
                px[d] = is_bid ? t0[-k] : tab_f64[k];
                qt[d] = cur[k];
                last_idx = k;
                d++;
                if (d < dcap) k = book_rest_above_isa(cur, k, end, use_neon);
            }
        }
        if (d > 0) book_f64_from_i64_isa(qt, d, qty_scale, qy, use_neon);
        for (int32_t j = d; j < dcap; j++) { px[j] = NAN; qy[j] = 0.0; }
    }
    return (d == dcap) ? last_idx : (end - 1);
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
    const uint32x4_t iota4 = {0u, 1u, 2u, 3u};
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
                const uint32x4_t live = vcgtq_u32(vdupq_n_u32((uint32_t)cn), iota4);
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
static inline __attribute__((always_inline)) int64_t rarr_above_isa(const RArr *A, const int vw, int64_t k,
                                                                     int64_t end, const int use_neon) {
#if defined(AURA_X86) && defined(AURA_VARIANT)
    (void)use_neon;
    if (vw == 32) { /* 8 levels per load; the loop goes round only across 8 empty levels */
        const uint32_t *bk = (const uint32_t *)A->bk;
        if (k + 1 < end && bk[k + 1] != 0) return k + 1;
        k++;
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
    return book_rest_above_isa((const int64_t *)A->bk, k, end, 0);
#elif defined(AURA_ARM64)
    if (use_neon) {
        if (vw == 32) {
            const uint32_t *bk = (const uint32_t *)A->bk;
            if (k + 1 < end && bk[k + 1] != 0) return k + 1;
            k++;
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
    (void)use_neon;
    if (vw == 64) return book_rest_above_isa((const int64_t *)A->bk, k, end, 0);
    do k++; while (k < end && RA_BK(A, vw, k) <= 0);
    return k < end ? k : end;
#endif
}

static inline __attribute__((always_inline)) int64_t rarr_above(const RArr *A, const int vw, int64_t k, int64_t end) {
#if defined(AURA_ARM64)
    return rarr_above_isa(A, vw, k, end, isa() == ISA_NEON);
#else
    return rarr_above_isa(A, vw, k, end, 0);
#endif
}

/* Non-inline entry for reader.c's aura_replay_book_top to walk with the active SIMD variant */
static int64_t rarr_above_call(const RArr *A, int vw, int64_t k, int64_t end, int use_neon) {
    return vw == 32 ? rarr_above_isa(A, 32, k, end, use_neon) : rarr_above_isa(A, 64, k, end, use_neon);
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
/* Rows [i0, i1) of a block with 16-bit indexes, 32- or 64-bit sizes and fewer than 65,536 levels, 8 rows per step.
   Carries complemented vb_inv = ~vb so running min is plain max_epu16 without XOR on the bv/em critical path.
   In noout mode (out == 0) skips pos/vq computation completely and reads A->q0/q1 once from bk at loop exit. */
static inline __attribute__((always_inline)) int64_t
rarr_rare_avx2_t(RArr *A, int64_t i, unsigned em, __m256i bv_inv, uint32_t *ob, uint32_t *oa, void *oq0, void *oq1,
                 const int vw) {
    const uint16_t *ix = (const uint16_t *)A->idx + i;
    const int64_t nb = A->nb, nt = A->nt;
    const int f = __builtin_ctz((em | (em >> 16)) & 0xFFFFu) >> 1;
    _Alignas(32) uint16_t tb[16];
    _mm256_store_si256((__m256i *)tb, _mm256_xor_si256(bv_inv, _mm256_set1_epi16(-1)));
    int64_t n0 = tb[f] == 0xFFFF ? nb : tb[f], n1 = tb[8 + f];
    if (vw == 32) {
        const uint32_t *sz = (const uint32_t *)A->size + i;
        uint32_t *bk = (uint32_t *)A->bk;
        for (int j = 0; j < 8; j++) bk[j <= f ? ix[j] : nt] = sz[j];
        bk[nt] = 0;
        if ((em >> 16 >> (2 * f)) & 1) n1 = rarr_above_isa(A, 32, n1, nt, 0);
        else n0 = rarr_above_isa(A, 32, n0, nb, 0);
        uint32_t m0 = bk[n0 < nb ? n0 : nt], m1 = bk[n1];
        uint32_t *p0 = (uint32_t *)oq0, *p1 = (uint32_t *)oq1;
        if (ob) { ob[f] = (uint32_t)n0; oa[f] = (uint32_t)n1; p0[f] = m0; p1[f] = m1; }
        int k = f + 1;
        for (; k < 8; k++) {
            const int64_t x = ix[k];
            if (sz[k] != 0 || (x != n0 && x != n1)) break;
            bk[x] = 0;
            if (x == n1) { n1 = rarr_above_isa(A, 32, x, nt, 0); m1 = bk[n1]; }
            else { n0 = rarr_above_isa(A, 32, x, nb, 0); m0 = bk[n0 < nb ? n0 : nt]; }
            if (ob) { ob[k] = (uint32_t)n0; oa[k] = (uint32_t)n1; p0[k] = m0; p1[k] = m1; }
        }
        A->b0 = n0; A->b1 = n1; A->q0 = m0; A->q1 = m1;
        return k;
    } else {
        const int64_t *sz = (const int64_t *)A->size + i;
        int64_t *bk = (int64_t *)A->bk;
        for (int j = 0; j < 8; j++) bk[j <= f ? ix[j] : nt] = sz[j];
        bk[nt] = 0;
        if ((em >> 16 >> (2 * f)) & 1) n1 = rarr_above_isa(A, 64, n1, nt, 0);
        else n0 = rarr_above_isa(A, 64, n0, nb, 0);
        int64_t m0 = bk[n0 < nb ? n0 : nt], m1 = bk[n1];
        int64_t *p0 = (int64_t *)oq0, *p1 = (int64_t *)oq1;
        if (ob) { ob[f] = (uint32_t)n0; oa[f] = (uint32_t)n1; p0[f] = m0; p1[f] = m1; }
        int k = f + 1;
        for (; k < 8; k++) {
            const int64_t x = ix[k];
            if (sz[k] > 0 || (x != n0 && x != n1)) break;
            bk[x] = sz[k];
            if (x == n1) { n1 = rarr_above_isa(A, 64, x, nt, 0); m1 = bk[n1]; }
            else { n0 = rarr_above_isa(A, 64, x, nb, 0); m0 = bk[n0 < nb ? n0 : nt]; }
            if (ob) { ob[k] = (uint32_t)n0; oa[k] = (uint32_t)n1; p0[k] = m0; p1[k] = m1; }
        }
        A->b0 = n0; A->b1 = n1; A->q0 = m0; A->q1 = m1;
        return k;
    }
}
__attribute__((noinline, cold)) static int64_t rarr_rare_avx2_32(RArr *A, int64_t i, unsigned em, __m256i bv_inv,
                                                                 uint32_t *ob, uint32_t *oa, void *oq0, void *oq1) {
    return rarr_rare_avx2_t(A, i, em, bv_inv, ob, oa, oq0, oq1, 32);
}
__attribute__((noinline, cold)) static int64_t rarr_rare_avx2_64(RArr *A, int64_t i, unsigned em, __m256i bv_inv,
                                                                 uint32_t *ob, uint32_t *oa, void *oq0, void *oq1) {
    return rarr_rare_avx2_t(A, i, em, bv_inv, ob, oa, oq0, oq1, 64);
}

static inline __attribute__((always_inline)) void rarr_rows_avx2_t(RArr *A, int64_t i0, int64_t i1, uint32_t *ob,
                                                                    uint32_t *oa, void *oq0, void *oq1, const int vw,
                                                                    const int out) {
    const uint16_t *ix = (const uint16_t *)A->idx + i0;
    const uint32_t *sz32 = (const uint32_t *)A->size + i0;
    const int64_t *sz64 = (const int64_t *)A->size + i0;
    uint32_t *bk32 = (uint32_t *)A->bk;
    int64_t *bk64 = (int64_t *)A->bk;
    uint32_t *p0_32 = (uint32_t *)oq0, *p1_32 = (uint32_t *)oq1;
    int64_t *p0_64 = (int64_t *)oq0, *p1_64 = (int64_t *)oq1;
    const int64_t nb = A->nb, nt = A->nt, n = i1 - i0;
    const __m256i ones = _mm256_set1_epi16(-1), zero = _mm256_setzero_si256();
    const __m256i lo_ones = _mm256_setr_epi64x(-1, -1, 0, 0);
    const __m256i vnb16 = _mm256_set1_epi16((short)nb);
    const __m256i posm = _mm256_setr_epi16(-32768, -32767, -32766, -32765, -32764, -32763, -32762, -32761, -32768,
                                           -32767, -32766, -32765, -32764, -32763, -32762, -32761);
    const __m256i last16 = _mm256_setr_epi8(14, 15, 14, 15, 14, 15, 14, 15, 14, 15, 14, 15, 14, 15, 14, 15, 14, 15,
                                            14, 15, 14, 15, 14, 15, 14, 15, 14, 15, 14, 15, 14, 15);
    const __m256i seven = _mm256_set1_epi32(7);
    const __m256i vnb32 = _mm256_set1_epi32((int)nb);
#define RA_VBEST_INV()                                                                                                 \
    _mm256_blend_epi32(_mm256_set1_epi16((short)(~(uint16_t)A->b1)),                                                   \
                       _mm256_set1_epi16((short)(~(uint16_t)(A->b0 < nb ? A->b0 : 0xFFFF))), 0x0F)
    __m256i vb_inv = RA_VBEST_INV();
    __m256i vq0_lo = _mm256_set1_epi32((int)(uint32_t)(uint64_t)A->q0);
    __m256i vq1_lo = _mm256_set1_epi32((int)(uint32_t)(uint64_t)A->q1);
    __m256i vq0_hi = _mm256_set1_epi32((int)(uint32_t)((uint64_t)A->q0 >> 32));
    __m256i vq1_hi = _mm256_set1_epi32((int)(uint32_t)((uint64_t)A->q1 >> 32));
    int64_t o = 0;
    while (o + 8 <= n) {
        const __m256i xi = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)(ix + o)));
        const __m256i xi_inv = _mm256_xor_si256(xi, ones);
        __m256i z16, sv_lo = zero, sv_hi = zero;
        if (vw == 32) {
            sv_lo = _mm256_loadu_si256((const __m256i *)(sz32 + o));
            const __m256i z32 = _mm256_cmpeq_epi32(sv_lo, zero);
            z16 = _mm256_permute4x64_epi64(_mm256_packs_epi32(z32, z32), 0x88);
        } else {
            const __m256i sa = _mm256_loadu_si256((const __m256i *)(sz64 + o));
            const __m256i sb = _mm256_loadu_si256((const __m256i *)(sz64 + o + 4));
            const __m256i ga = _mm256_cmpgt_epi64(sa, zero), gb = _mm256_cmpgt_epi64(sb, zero);
            const __m256i gt32 = _mm256_permute4x64_epi64(
                _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(ga), _mm256_castsi256_ps(gb), 0x88)), 0xD8);
            z16 = _mm256_xor_si256(_mm256_permute4x64_epi64(_mm256_packs_epi32(gt32, gt32), 0x88), ones);
            if (out) {
                sv_lo = _mm256_permute4x64_epi64(
                    _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(sa), _mm256_castsi256_ps(sb), 0x88)), 0xD8);
                sv_hi = _mm256_permute4x64_epi64(
                    _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(sa), _mm256_castsi256_ps(sb), 0xDD)), 0xD8);
            }
        }
        const __m256i isask = _mm256_cmpeq_epi16(_mm256_subs_epu16(vnb16, xi), zero);
        const __m256i side = _mm256_xor_si256(isask, lo_ones);
        __m256i y = _mm256_andnot_si256(_mm256_or_si256(xi, z16), side);
        y = _mm256_max_epu16(y, _mm256_slli_si256(y, 2));
        y = _mm256_max_epu16(y, _mm256_slli_si256(y, 4));
        y = _mm256_max_epu16(y, _mm256_slli_si256(y, 8));
        const __m256i bv_inv = _mm256_max_epu16(y, vb_inv);
        const __m256i eqv = _mm256_cmpeq_epi16(xi_inv, bv_inv);
        const unsigned em = (unsigned)_mm256_movemask_epi8(_mm256_and_si256(z16, eqv));
        if (out) {
            __m256i pos = _mm256_and_si256(eqv, posm);
            pos = _mm256_max_epu16(pos, _mm256_slli_si256(pos, 2));
            pos = _mm256_max_epu16(pos, _mm256_slli_si256(pos, 4));
            pos = _mm256_max_epu16(pos, _mm256_slli_si256(pos, 8));
            const __m256i p0 = _mm256_cvtepi16_epi32(_mm256_castsi256_si128(pos));
            const __m256i p1 = _mm256_cvtepi16_epi32(_mm256_extracti128_si256(pos, 1));
            const __m256i bv = _mm256_xor_si256(bv_inv, ones);
            vq0_lo = _mm256_castps_si256(_mm256_blendv_ps(_mm256_castsi256_ps(vq0_lo),
                                                          _mm256_castsi256_ps(_mm256_permutevar8x32_epi32(sv_lo, p0)),
                                                          _mm256_castsi256_ps(p0)));
            vq1_lo = _mm256_castps_si256(_mm256_blendv_ps(_mm256_castsi256_ps(vq1_lo),
                                                          _mm256_castsi256_ps(_mm256_permutevar8x32_epi32(sv_lo, p1)),
                                                          _mm256_castsi256_ps(p1)));
            if (vw == 32) {
                _mm256_storeu_si256((__m256i *)(p0_32 + o), vq0_lo);
                _mm256_storeu_si256((__m256i *)(p1_32 + o), vq1_lo);
            } else {
                vq0_hi = _mm256_castps_si256(_mm256_blendv_ps(_mm256_castsi256_ps(vq0_hi),
                                                              _mm256_castsi256_ps(_mm256_permutevar8x32_epi32(sv_hi, p0)),
                                                              _mm256_castsi256_ps(p0)));
                vq1_hi = _mm256_castps_si256(_mm256_blendv_ps(_mm256_castsi256_ps(vq1_hi),
                                                              _mm256_castsi256_ps(_mm256_permutevar8x32_epi32(sv_hi, p1)),
                                                              _mm256_castsi256_ps(p1)));
                const __m256i l0p = _mm256_permute4x64_epi64(vq0_lo, 0xD8), h0p = _mm256_permute4x64_epi64(vq0_hi, 0xD8);
                _mm256_storeu_si256((__m256i *)(p0_64 + o), _mm256_unpacklo_epi32(l0p, h0p));
                _mm256_storeu_si256((__m256i *)(p0_64 + o + 4), _mm256_unpackhi_epi32(l0p, h0p));
                const __m256i l1p = _mm256_permute4x64_epi64(vq1_lo, 0xD8), h1p = _mm256_permute4x64_epi64(vq1_hi, 0xD8);
                _mm256_storeu_si256((__m256i *)(p1_64 + o), _mm256_unpacklo_epi32(l1p, h1p));
                _mm256_storeu_si256((__m256i *)(p1_64 + o + 4), _mm256_unpackhi_epi32(l1p, h1p));
            }
            _mm256_storeu_si256((__m256i *)(ob + o), _mm256_min_epu32(_mm256_cvtepu16_epi32(_mm256_castsi256_si128(bv)), vnb32));
            _mm256_storeu_si256((__m256i *)(oa + o), _mm256_cvtepu16_epi32(_mm256_extracti128_si256(bv, 1)));
        }
        if (__builtin_expect(em == 0, 1)) {
            if (vw == 32) { for (int j = 0; j < 8; j++) bk32[ix[o + j]] = sz32[o + j]; }
            else { for (int j = 0; j < 8; j++) bk64[ix[o + j]] = sz64[o + j]; }
            vb_inv = _mm256_shuffle_epi8(bv_inv, last16);
            if (out) {
                vq0_lo = _mm256_permutevar8x32_epi32(vq0_lo, seven);
                vq1_lo = _mm256_permutevar8x32_epi32(vq1_lo, seven);
                if (vw == 64) {
                    vq0_hi = _mm256_permutevar8x32_epi32(vq0_hi, seven);
                    vq1_hi = _mm256_permutevar8x32_epi32(vq1_hi, seven);
                }
            }
            o += 8;
        } else {
            o += (vw == 32)
                     ? rarr_rare_avx2_32(A, i0 + o, em, bv_inv, out ? ob + o : NULL, out ? oa + o : NULL,
                                         out ? p0_32 + o : NULL, out ? p1_32 + o : NULL)
                     : rarr_rare_avx2_64(A, i0 + o, em, bv_inv, out ? ob + o : NULL, out ? oa + o : NULL,
                                         out ? p0_64 + o : NULL, out ? p1_64 + o : NULL);
            vb_inv = RA_VBEST_INV();
            if (out) {
                vq0_lo = _mm256_set1_epi32((int)(uint32_t)(uint64_t)A->q0);
                vq1_lo = _mm256_set1_epi32((int)(uint32_t)(uint64_t)A->q1);
                if (vw == 64) {
                    vq0_hi = _mm256_set1_epi32((int)(uint32_t)((uint64_t)A->q0 >> 32));
                    vq1_hi = _mm256_set1_epi32((int)(uint32_t)((uint64_t)A->q1 >> 32));
                }
            }
        }
    }
#undef RA_VBEST_INV
    const uint16_t l0 = (uint16_t)(~(uint16_t)_mm256_extract_epi16(vb_inv, 0));
    const uint16_t l1 = (uint16_t)(~(uint16_t)_mm256_extract_epi16(vb_inv, 8));
    A->b0 = l0 == 0xFFFF ? nb : l0;
    A->b1 = l1;
    A->q0 = A->b0 < nb ? RA_BK(A, vw, A->b0) : 0;
    A->q1 = A->b1 < nt ? RA_BK(A, vw, A->b1) : 0;
    if (o < n)
        rarr_rows_scalar(A, 16, vw, i0 + o, i1, out ? ob + o : NULL, out ? oa + o : NULL,
                         out ? (void *)(vw == 32 ? (uint8_t *)(p0_32 + o) : (uint8_t *)(p0_64 + o)) : NULL,
                         out ? (void *)(vw == 32 ? (uint8_t *)(p1_32 + o) : (uint8_t *)(p1_64 + o)) : NULL, out);
}
__attribute__((noinline)) static void rarr_rows_avx2_out32(RArr *A, int64_t i0, int64_t i1, uint32_t *ob, uint32_t *oa,
                                                            void *oq0, void *oq1) {
    rarr_rows_avx2_t(A, i0, i1, ob, oa, oq0, oq1, 32, 1);
}
__attribute__((noinline)) static void rarr_rows_avx2_noout32(RArr *A, int64_t i0, int64_t i1) {
    rarr_rows_avx2_t(A, i0, i1, NULL, NULL, NULL, NULL, 32, 0);
}
__attribute__((noinline)) static void rarr_rows_avx2_out64(RArr *A, int64_t i0, int64_t i1, uint32_t *ob, uint32_t *oa,
                                                            void *oq0, void *oq1) {
    rarr_rows_avx2_t(A, i0, i1, ob, oa, oq0, oq1, 64, 1);
}
__attribute__((noinline)) static void rarr_rows_avx2_noout64(RArr *A, int64_t i0, int64_t i1) {
    rarr_rows_avx2_t(A, i0, i1, NULL, NULL, NULL, NULL, 64, 0);
}
#elif defined(AURA_ARM64)
/* ARM64 NEON 8-row-per-step apply for iw == 16, nt < 65536 (both vw == 32 and vw == 64).
   Bids and asks each occupy one full uint16x8_t register (8 rows/step, matching AVX2), halving carry latency
   and loop/em-check overhead relative to 4-row-per-step. */
static inline __attribute__((always_inline)) int64_t
rarr_rare_neon_t(RArr *A, int64_t i, uint16x8_t em0, uint16x8_t em1, uint16x8_t bv0_inv, uint16x8_t bv1_inv,
                 uint32_t *ob, uint32_t *oa, void *oq0, void *oq1, const int vw) {
    const uint16_t *ix = (const uint16_t *)A->idx + i;
    const int64_t nb = A->nb, nt = A->nt;
    const uint64_t m0 = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(em0, 8)), 0);
    const uint64_t m1 = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(em1, 8)), 0);
    const int f = __builtin_ctzll(m0 | m1) >> 3;
    const int is_ask = (int)((m1 >> (8 * f)) & 1ULL);
    uint16_t tb0[8], tb1[8];
    vst1q_u16(tb0, vmvnq_u16(bv0_inv));
    vst1q_u16(tb1, vmvnq_u16(bv1_inv));
    int64_t n0 = tb0[f] == 0xFFFF ? nb : tb0[f], n1 = tb1[f];
    if (vw == 32) {
        const uint32_t *sz = (const uint32_t *)A->size + i;
        uint32_t *bk = (uint32_t *)A->bk;
        for (int j = 0; j < 8; j++) bk[j <= f ? ix[j] : nt] = sz[j];
        bk[nt] = 0;
        if (is_ask) n1 = rarr_above_isa(A, 32, n1, nt, 1);
        else n0 = rarr_above_isa(A, 32, n0, nb, 1);
        uint32_t q0 = bk[n0 < nb ? n0 : nt], q1 = bk[n1];
        uint32_t *p0 = (uint32_t *)oq0, *p1 = (uint32_t *)oq1;
        if (ob) { ob[f] = (uint32_t)n0; oa[f] = (uint32_t)n1; p0[f] = q0; p1[f] = q1; }
        int k = f + 1;
        for (; k < 8; k++) {
            const int64_t x = ix[k];
            if (sz[k] != 0 || (x != n0 && x != n1)) break;
            bk[x] = 0;
            if (x == n1) { n1 = rarr_above_isa(A, 32, x, nt, 1); q1 = bk[n1]; }
            else { n0 = rarr_above_isa(A, 32, x, nb, 1); q0 = bk[n0 < nb ? n0 : nt]; }
            if (ob) { ob[k] = (uint32_t)n0; oa[k] = (uint32_t)n1; p0[k] = q0; p1[k] = q1; }
        }
        A->b0 = n0; A->b1 = n1; A->q0 = q0; A->q1 = q1;
        return k;
    } else {
        const int64_t *sz = (const int64_t *)A->size + i;
        int64_t *bk = (int64_t *)A->bk;
        for (int j = 0; j < 8; j++) bk[j <= f ? ix[j] : nt] = sz[j];
        bk[nt] = 0;
        if (is_ask) n1 = rarr_above_isa(A, 64, n1, nt, 1);
        else n0 = rarr_above_isa(A, 64, n0, nb, 1);
        int64_t q0 = bk[n0 < nb ? n0 : nt], q1 = bk[n1];
        int64_t *p0 = (int64_t *)oq0, *p1 = (int64_t *)oq1;
        if (ob) { ob[f] = (uint32_t)n0; oa[f] = (uint32_t)n1; p0[f] = q0; p1[f] = q1; }
        int k = f + 1;
        for (; k < 8; k++) {
            const int64_t x = ix[k];
            if (sz[k] > 0 || (x != n0 && x != n1)) break;
            bk[x] = sz[k];
            if (x == n1) { n1 = rarr_above_isa(A, 64, x, nt, 1); q1 = bk[n1]; }
            else { n0 = rarr_above_isa(A, 64, x, nb, 1); q0 = bk[n0 < nb ? n0 : nt]; }
            if (ob) { ob[k] = (uint32_t)n0; oa[k] = (uint32_t)n1; p0[k] = q0; p1[k] = q1; }
        }
        A->b0 = n0; A->b1 = n1; A->q0 = q0; A->q1 = q1;
        return k;
    }
}
__attribute__((noinline, cold)) static int64_t rarr_rare_neon_32(RArr *A, int64_t i, uint16x8_t em0, uint16x8_t em1,
                                                                 uint16x8_t bv0_inv, uint16x8_t bv1_inv, uint32_t *ob,
                                                                 uint32_t *oa, void *oq0, void *oq1) {
    return rarr_rare_neon_t(A, i, em0, em1, bv0_inv, bv1_inv, ob, oa, oq0, oq1, 32);
}
__attribute__((noinline, cold)) static int64_t rarr_rare_neon_64(RArr *A, int64_t i, uint16x8_t em0, uint16x8_t em1,
                                                                 uint16x8_t bv0_inv, uint16x8_t bv1_inv, uint32_t *ob,
                                                                 uint32_t *oa, void *oq0, void *oq1) {
    return rarr_rare_neon_t(A, i, em0, em1, bv0_inv, bv1_inv, ob, oa, oq0, oq1, 64);
}

static inline __attribute__((always_inline)) void rarr_rows_neon_t(RArr *A, int64_t i0, int64_t i1, uint32_t *ob,
                                                                    uint32_t *oa, void *oq0, void *oq1, const int vw,
                                                                    const int out) {
    const uint16_t *ix = (const uint16_t *)A->idx + i0;
    const uint32_t *sz32 = (const uint32_t *)A->size + i0;
    const int64_t *sz64 = (const int64_t *)A->size + i0;
    uint32_t *bk32 = (uint32_t *)A->bk;
    int64_t *bk64 = (int64_t *)A->bk;
    uint32_t *p0_32 = (uint32_t *)oq0, *p1_32 = (uint32_t *)oq1;
    int64_t *p0_64 = (int64_t *)oq0, *p1_64 = (int64_t *)oq1;
    const int64_t nb = A->nb, nt = A->nt, n = i1 - i0;
    const uint16x8_t zero16 = vdupq_n_u16(0);
    const uint32x4_t zero32 = vdupq_n_u32(0);
    const int64x2_t zero64 = vdupq_n_s64(0);
    const uint16x8_t vnb16 = vdupq_n_u16((uint16_t)nb);
    const uint32x4_t vnb32 = vdupq_n_u32((uint32_t)nb);
    const uint16x8_t posm8 = {0x8000u, 0x8004u, 0x8008u, 0x800Cu, 0x8010u, 0x8014u, 0x8018u, 0x801Cu};
    const uint8x16_t dup_lo = {0, 0, 0, 0, 2, 2, 2, 2, 4, 4, 4, 4, 6, 6, 6, 6};
    const uint8x16_t dup_hi = {8, 8, 8, 8, 10, 10, 10, 10, 12, 12, 12, 12, 14, 14, 14, 14};
    const uint8x16_t b32_off = {0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3};
    uint16x8_t vb0 = vdupq_n_u16((uint16_t)(A->b0 < nb ? A->b0 : 0xFFFF));
    uint16x8_t vb1 = vdupq_n_u16((uint16_t)A->b1);
    uint16x8_t vb0_inv = vmvnq_u16(vb0), vb1_inv = vmvnq_u16(vb1);
    uint32x4_t vob = vdupq_n_u32((uint32_t)A->b0), voa = vdupq_n_u32((uint32_t)A->b1);
    uint32x4_t vq0_lo = vdupq_n_u32((uint32_t)(uint64_t)A->q0), vq1_lo = vdupq_n_u32((uint32_t)(uint64_t)A->q1);
    uint32x4_t vq0_hi = vdupq_n_u32((uint32_t)((uint64_t)A->q0 >> 32));
    uint32x4_t vq1_hi = vdupq_n_u32((uint32_t)((uint64_t)A->q1 >> 32));
    int64x2_t vq0_64 = vdupq_n_s64(A->q0), vq1_64 = vdupq_n_s64(A->q1);
    int64_t o = 0;
    while (o + 8 <= n) {
        const uint16x8_t xi = vld1q_u16(ix + o);
        const uint16x8_t isask = vcgeq_u16(xi, vnb16);
        const uint16x8_t cur = vbslq_u16(isask, vb1, vb0);
        if (__builtin_expect(vmaxvq_u32(vreinterpretq_u32_u16(vcleq_u16(xi, cur))) == 0, 1)) {
            /* Fast path (~96% of 8-row steps on typical L2 books): no row touches or beats either best.
               Zero size compares, zero prefix max, zero permute, zero loop-carried dependency! */
            if (vw == 32) { for (int j = 0; j < 8; j++) bk32[ix[o + j]] = sz32[o + j]; }
            else { for (int j = 0; j < 8; j++) bk64[ix[o + j]] = sz64[o + j]; }
            if (out) {
                vst1q_u32(ob + o, vob); vst1q_u32(ob + o + 4, vob);
                vst1q_u32(oa + o, voa); vst1q_u32(oa + o + 4, voa);
                if (vw == 32) {
                    vst1q_u32(p0_32 + o, vq0_lo); vst1q_u32(p0_32 + o + 4, vq0_lo);
                    vst1q_u32(p1_32 + o, vq1_lo); vst1q_u32(p1_32 + o + 4, vq1_lo);
                } else {
                    vst1q_s64(p0_64 + o,     vq0_64); vst1q_s64(p0_64 + o + 2, vq0_64);
                    vst1q_s64(p0_64 + o + 4, vq0_64); vst1q_s64(p0_64 + o + 6, vq0_64);
                    vst1q_s64(p1_64 + o,     vq1_64); vst1q_s64(p1_64 + o + 2, vq1_64);
                    vst1q_s64(p1_64 + o + 4, vq1_64); vst1q_s64(p1_64 + o + 6, vq1_64);
                }
            }
            o += 8;
            continue;
        }
        const uint16x8_t xi_inv = vmvnq_u16(xi);
        uint16x8_t z16;
        uint32x4_t sv_lo_a = zero32, sv_lo_b = zero32, sv_hi_a = zero32, sv_hi_b = zero32;
        if (vw == 32) {
            sv_lo_a = vld1q_u32(sz32 + o);
            sv_lo_b = vld1q_u32(sz32 + o + 4);
            z16 = vcombine_u16(vmovn_u32(vceqq_u32(sv_lo_a, zero32)), vmovn_u32(vceqq_u32(sv_lo_b, zero32)));
        } else {
            const int64x2_t s0 = vld1q_s64(sz64 + o), s1 = vld1q_s64(sz64 + o + 2);
            const int64x2_t s2 = vld1q_s64(sz64 + o + 4), s3 = vld1q_s64(sz64 + o + 6);
            const uint32x4_t la = vmovn_high_u64(vmovn_u64(vcleq_s64(s0, zero64)), vcleq_s64(s1, zero64));
            const uint32x4_t lb = vmovn_high_u64(vmovn_u64(vcleq_s64(s2, zero64)), vcleq_s64(s3, zero64));
            z16 = vcombine_u16(vmovn_u32(la), vmovn_u32(lb));
            if (out) {
                sv_lo_a = vuzp1q_u32(vreinterpretq_u32_s64(s0), vreinterpretq_u32_s64(s1));
                sv_hi_a = vuzp2q_u32(vreinterpretq_u32_s64(s0), vreinterpretq_u32_s64(s1));
                sv_lo_b = vuzp1q_u32(vreinterpretq_u32_s64(s2), vreinterpretq_u32_s64(s3));
                sv_hi_b = vuzp2q_u32(vreinterpretq_u32_s64(s2), vreinterpretq_u32_s64(s3));
            }
        }
        const uint16x8_t nz_inv = vbicq_u16(xi_inv, z16);
        uint16x8_t y0 = vbicq_u16(nz_inv, isask);
        uint16x8_t y1 = vandq_u16(nz_inv, isask);
        y0 = vmaxq_u16(y0, vextq_u16(zero16, y0, 7)); y1 = vmaxq_u16(y1, vextq_u16(zero16, y1, 7));
        y0 = vmaxq_u16(y0, vextq_u16(zero16, y0, 6)); y1 = vmaxq_u16(y1, vextq_u16(zero16, y1, 6));
        y0 = vmaxq_u16(y0, vextq_u16(zero16, y0, 4)); y1 = vmaxq_u16(y1, vextq_u16(zero16, y1, 4));
        const uint16x8_t bv0_inv = vmaxq_u16(y0, vb0_inv);
        const uint16x8_t bv1_inv = vmaxq_u16(y1, vb1_inv);
        const uint16x8_t eq0 = vceqq_u16(xi_inv, bv0_inv);
        const uint16x8_t eq1 = vceqq_u16(xi_inv, bv1_inv);
        const uint16x8_t em0 = vandq_u16(z16, eq0);
        const uint16x8_t em1 = vandq_u16(z16, eq1);
        const uint32_t em_any = vmaxvq_u32(vreinterpretq_u32_u16(vorrq_u16(em0, em1)));
        if (out) {
            uint16x8_t pos0 = vandq_u16(eq0, posm8), pos1 = vandq_u16(eq1, posm8);
            pos0 = vmaxq_u16(pos0, vextq_u16(zero16, pos0, 7)); pos1 = vmaxq_u16(pos1, vextq_u16(zero16, pos1, 7));
            pos0 = vmaxq_u16(pos0, vextq_u16(zero16, pos0, 6)); pos1 = vmaxq_u16(pos1, vextq_u16(zero16, pos1, 6));
            pos0 = vmaxq_u16(pos0, vextq_u16(zero16, pos0, 4)); pos1 = vmaxq_u16(pos1, vextq_u16(zero16, pos1, 4));
            const uint32x4_t m0a = vcltzq_s32(vmovl_s16(vget_low_s16(vreinterpretq_s16_u16(pos0))));
            const uint32x4_t m0b = vcltzq_s32(vmovl_s16(vget_high_s16(vreinterpretq_s16_u16(pos0))));
            const uint32x4_t m1a = vcltzq_s32(vmovl_s16(vget_low_s16(vreinterpretq_s16_u16(pos1))));
            const uint32x4_t m1b = vcltzq_s32(vmovl_s16(vget_high_s16(vreinterpretq_s16_u16(pos1))));
            const uint8x16_t p0b_u8 = vreinterpretq_u8_u16(pos0), p1b_u8 = vreinterpretq_u8_u16(pos1);
            const uint8x16_t t0a = vaddq_u8(vqtbl1q_u8(p0b_u8, dup_lo), b32_off);
            const uint8x16_t t0b = vaddq_u8(vqtbl1q_u8(p0b_u8, dup_hi), b32_off);
            const uint8x16_t t1a = vaddq_u8(vqtbl1q_u8(p1b_u8, dup_lo), b32_off);
            const uint8x16_t t1b = vaddq_u8(vqtbl1q_u8(p1b_u8, dup_hi), b32_off);
            const uint8x16x2_t svt_lo = {{vreinterpretq_u8_u32(sv_lo_a), vreinterpretq_u8_u32(sv_lo_b)}};
            const uint32x4_t q0a_lo = vbslq_u32(m0a, vreinterpretq_u32_u8(vqtbl2q_u8(svt_lo, t0a)), vq0_lo);
            const uint32x4_t q0b_lo = vbslq_u32(m0b, vreinterpretq_u32_u8(vqtbl2q_u8(svt_lo, t0b)), vq0_lo);
            const uint32x4_t q1a_lo = vbslq_u32(m1a, vreinterpretq_u32_u8(vqtbl2q_u8(svt_lo, t1a)), vq1_lo);
            const uint32x4_t q1b_lo = vbslq_u32(m1b, vreinterpretq_u32_u8(vqtbl2q_u8(svt_lo, t1b)), vq1_lo);
            if (vw == 32) {
                vst1q_u32(p0_32 + o, q0a_lo); vst1q_u32(p0_32 + o + 4, q0b_lo);
                vst1q_u32(p1_32 + o, q1a_lo); vst1q_u32(p1_32 + o + 4, q1b_lo);
            } else {
                const uint8x16x2_t svt_hi = {{vreinterpretq_u8_u32(sv_hi_a), vreinterpretq_u8_u32(sv_hi_b)}};
                const uint32x4_t q0a_hi = vbslq_u32(m0a, vreinterpretq_u32_u8(vqtbl2q_u8(svt_hi, t0a)), vq0_hi);
                const uint32x4_t q0b_hi = vbslq_u32(m0b, vreinterpretq_u32_u8(vqtbl2q_u8(svt_hi, t0b)), vq0_hi);
                const uint32x4_t q1a_hi = vbslq_u32(m1a, vreinterpretq_u32_u8(vqtbl2q_u8(svt_hi, t1a)), vq1_hi);
                const uint32x4_t q1b_hi = vbslq_u32(m1b, vreinterpretq_u32_u8(vqtbl2q_u8(svt_hi, t1b)), vq1_hi);
                vst1q_u32((uint32_t *)(p0_64 + o),     vzip1q_u32(q0a_lo, q0a_hi));
                vst1q_u32((uint32_t *)(p0_64 + o + 2), vzip2q_u32(q0a_lo, q0a_hi));
                vst1q_u32((uint32_t *)(p0_64 + o + 4), vzip1q_u32(q0b_lo, q0b_hi));
                vst1q_u32((uint32_t *)(p0_64 + o + 6), vzip2q_u32(q0b_lo, q0b_hi));
                vst1q_u32((uint32_t *)(p1_64 + o),     vzip1q_u32(q1a_lo, q1a_hi));
                vst1q_u32((uint32_t *)(p1_64 + o + 2), vzip2q_u32(q1a_lo, q1a_hi));
                vst1q_u32((uint32_t *)(p1_64 + o + 4), vzip1q_u32(q1b_lo, q1b_hi));
                vst1q_u32((uint32_t *)(p1_64 + o + 6), vzip2q_u32(q1b_lo, q1b_hi));
                vq0_hi = vdupq_laneq_u32(q0b_hi, 3);
                vq1_hi = vdupq_laneq_u32(q1b_hi, 3);
            }
            vq0_lo = vdupq_laneq_u32(q0b_lo, 3);
            vq1_lo = vdupq_laneq_u32(q1b_lo, 3);
            if (vw == 64) {
                vq0_64 = vreinterpretq_s64_u32(vzip1q_u32(vq0_lo, vq0_hi));
                vq1_64 = vreinterpretq_s64_u32(vzip1q_u32(vq1_lo, vq1_hi));
            }
            const uint16x8_t bv0 = vmvnq_u16(bv0_inv), bv1 = vmvnq_u16(bv1_inv);
            vst1q_u32(ob + o,     vminq_u32(vmovl_u16(vget_low_u16(bv0)), vnb32));
            vst1q_u32(ob + o + 4, vminq_u32(vmovl_u16(vget_high_u16(bv0)), vnb32));
            vst1q_u32(oa + o,     vmovl_u16(vget_low_u16(bv1)));
            vst1q_u32(oa + o + 4, vmovl_u16(vget_high_u16(bv1)));
        }
        if (__builtin_expect(em_any == 0, 1)) {
            if (vw == 32) { for (int j = 0; j < 8; j++) bk32[ix[o + j]] = sz32[o + j]; }
            else { for (int j = 0; j < 8; j++) bk64[ix[o + j]] = sz64[o + j]; }
            vb0_inv = vdupq_laneq_u16(bv0_inv, 7);
            vb1_inv = vdupq_laneq_u16(bv1_inv, 7);
            vb0 = vmvnq_u16(vb0_inv);
            vb1 = vmvnq_u16(vb1_inv);
            if (out) {
                vob = vminq_u32(vmovl_u16(vget_low_u16(vb0)), vnb32);
                voa = vmovl_u16(vget_low_u16(vb1));
            }
            o += 8;
        } else {
            o += (vw == 32)
                     ? rarr_rare_neon_32(A, i0 + o, em0, em1, bv0_inv, bv1_inv, out ? ob + o : NULL,
                                         out ? oa + o : NULL, out ? p0_32 + o : NULL, out ? p1_32 + o : NULL)
                     : rarr_rare_neon_64(A, i0 + o, em0, em1, bv0_inv, bv1_inv, out ? ob + o : NULL,
                                         out ? oa + o : NULL, out ? p0_64 + o : NULL, out ? p1_64 + o : NULL);
            vb0 = vdupq_n_u16((uint16_t)(A->b0 < nb ? A->b0 : 0xFFFF));
            vb1 = vdupq_n_u16((uint16_t)A->b1);
            vb0_inv = vmvnq_u16(vb0);
            vb1_inv = vmvnq_u16(vb1);
            if (out) {
                vob = vdupq_n_u32((uint32_t)A->b0);
                voa = vdupq_n_u32((uint32_t)A->b1);
                vq0_lo = vdupq_n_u32((uint32_t)(uint64_t)A->q0);
                vq1_lo = vdupq_n_u32((uint32_t)(uint64_t)A->q1);
                if (vw == 64) {
                    vq0_hi = vdupq_n_u32((uint32_t)((uint64_t)A->q0 >> 32));
                    vq1_hi = vdupq_n_u32((uint32_t)((uint64_t)A->q1 >> 32));
                    vq0_64 = vdupq_n_s64(A->q0);
                    vq1_64 = vdupq_n_s64(A->q1);
                }
            }
        }
    }
    const uint16_t l0 = (uint16_t)(~vgetq_lane_u16(vb0_inv, 0));
    const uint16_t l1 = (uint16_t)(~vgetq_lane_u16(vb1_inv, 0));
    A->b0 = l0 == 0xFFFF ? nb : l0;
    A->b1 = l1;
    A->q0 = A->b0 < nb ? RA_BK(A, vw, A->b0) : 0;
    A->q1 = A->b1 < nt ? RA_BK(A, vw, A->b1) : 0;
    if (o < n)
        rarr_rows_scalar(A, 16, vw, i0 + o, i1, out ? ob + o : NULL, out ? oa + o : NULL,
                         out ? (void *)(vw == 32 ? (uint8_t *)(p0_32 + o) : (uint8_t *)(p0_64 + o)) : NULL,
                         out ? (void *)(vw == 32 ? (uint8_t *)(p1_32 + o) : (uint8_t *)(p1_64 + o)) : NULL, out);
}
__attribute__((noinline)) static void rarr_rows_neon_out32(RArr *A, int64_t i0, int64_t i1, uint32_t *ob, uint32_t *oa,
                                                            void *oq0, void *oq1) {
    rarr_rows_neon_t(A, i0, i1, ob, oa, oq0, oq1, 32, 1);
}
__attribute__((noinline)) static void rarr_rows_neon_noout32(RArr *A, int64_t i0, int64_t i1) {
    rarr_rows_neon_t(A, i0, i1, NULL, NULL, NULL, NULL, 32, 0);
}
__attribute__((noinline)) static void rarr_rows_neon_out64(RArr *A, int64_t i0, int64_t i1, uint32_t *ob, uint32_t *oa,
                                                            void *oq0, void *oq1) {
    rarr_rows_neon_t(A, i0, i1, ob, oa, oq0, oq1, 64, 1);
}
__attribute__((noinline)) static void rarr_rows_neon_noout64(RArr *A, int64_t i0, int64_t i1) {
    rarr_rows_neon_t(A, i0, i1, NULL, NULL, NULL, NULL, 64, 0);
}
#endif

/* Rows [i0, i1) of the arrays applied to the book; with ob (then oa, oq0, oq1 too, i1 - i0 entries each, the sizes in
   the block's width) the best bid and ask level and their sizes after every row. Index outputs equal nb (no bid)
   or nt (no ask) on an empty side; the matching size is 0. */
static void rarr_rows(RArr *A, int64_t i0, int64_t i1, uint32_t *ob, uint32_t *oa, void *oq0, void *oq1) {
#if defined(AURA_X86) && defined(AURA_VARIANT)
    if (A->iw == 16 && A->nt < 65536 && i1 - i0 >= 8) {
        if (A->vw == 32) {
            if (ob) rarr_rows_avx2_out32(A, i0, i1, ob, oa, oq0, oq1);
            else rarr_rows_avx2_noout32(A, i0, i1);
        } else {
            if (ob) rarr_rows_avx2_out64(A, i0, i1, ob, oa, oq0, oq1);
            else rarr_rows_avx2_noout64(A, i0, i1);
        }
        return;
    }
#elif defined(AURA_ARM64)
    if (isa() == ISA_NEON && A->iw == 16 && A->nt < 65536 && i1 - i0 >= 8) {
        if (A->vw == 32) {
            if (ob) rarr_rows_neon_out32(A, i0, i1, ob, oa, oq0, oq1);
            else rarr_rows_neon_noout32(A, i0, i1);
        } else {
            if (ob) rarr_rows_neon_out64(A, i0, i1, ob, oa, oq0, oq1);
            else rarr_rows_neon_noout64(A, i0, i1);
        }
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
/* The 8-row step on the book of sources (16-bit indexes, 32- or 64-bit value 0, nt < 65536).
   Uses complemented vb_inv = ~vb; skips pos/vq/vs/vrow when out == 0 and vs/vrow when out == 1. */
static inline __attribute__((always_inline)) int64_t
rsrc_rare_avx2_t(RSrc *A, int64_t i, unsigned em, __m256i bv_inv, uint32_t *ob, uint32_t *oa, void *oq0, void *oq1,
                 int32_t *os0, int32_t *os1, const int vw) {
    const uint16_t *ix = (const uint16_t *)A->idx + i;
    const uint32_t *v0_32 = (const uint32_t *)A->v0;
    const int64_t *v0_64 = (const int64_t *)A->v0;
    int32_t *src = A->src;
    const int64_t nb = A->nb, nt = A->nt;
    const int f = __builtin_ctz((em | (em >> 16)) & 0xFFFFu) >> 1;
    for (int j = 0; j < 8; j++) src[j <= f ? ix[j] : nt] = (int32_t)(i + j);
    src[nt] = -1;
    _Alignas(32) uint16_t tb[16];
    _mm256_store_si256((__m256i *)tb, _mm256_xor_si256(bv_inv, _mm256_set1_epi16(-1)));
    int64_t n0 = tb[f] == 0xFFFF ? nb : tb[f], n1 = tb[8 + f];
    if ((em >> 16 >> (2 * f)) & 1) n1 = rsrc_above(A, vw, n1, nt);
    else n0 = rsrc_above(A, vw, n0, nb);
    int32_t m0 = src[n0 < nb ? n0 : nt], m1 = src[n1];
    int k = f;
    for (;;) {
        if (ob) {
            ob[k] = (uint32_t)n0; oa[k] = (uint32_t)n1;
            if (vw == 32) { ((uint32_t *)oq0)[k] = v0_32[m0]; ((uint32_t *)oq1)[k] = v0_32[m1]; }
            else { ((int64_t *)oq0)[k] = v0_64[m0]; ((int64_t *)oq1)[k] = v0_64[m1]; }
        }
        if (os0) { os0[k] = m0; os1[k] = m1; }
        if (++k == 8) break;
        const int64_t x = ix[k];
        if ((vw == 32 ? v0_32[i + k] != 0 : v0_64[i + k] > 0) || (x != n0 && x != n1)) break;
        src[x] = (int32_t)(i + k);
        if (x == n1) { n1 = rsrc_above(A, vw, x, nt); m1 = src[n1]; }
        else { n0 = rsrc_above(A, vw, x, nb); m0 = src[n0 < nb ? n0 : nt]; }
    }
    A->b0 = n0; A->b1 = n1; A->s0 = m0; A->s1 = m1;
    return k;
}
__attribute__((noinline, cold)) static int64_t rsrc_rare_avx2_32(RSrc *A, int64_t i, unsigned em, __m256i bv_inv,
                                                                 uint32_t *ob, uint32_t *oa, void *oq0, void *oq1,
                                                                 int32_t *os0, int32_t *os1) {
    return rsrc_rare_avx2_t(A, i, em, bv_inv, ob, oa, oq0, oq1, os0, os1, 32);
}
__attribute__((noinline, cold)) static int64_t rsrc_rare_avx2_64(RSrc *A, int64_t i, unsigned em, __m256i bv_inv,
                                                                 uint32_t *ob, uint32_t *oa, void *oq0, void *oq1,
                                                                 int32_t *os0, int32_t *os1) {
    return rsrc_rare_avx2_t(A, i, em, bv_inv, ob, oa, oq0, oq1, os0, os1, 64);
}

static inline __attribute__((always_inline)) void rsrc_rows_avx2_t(RSrc *A, int64_t i0, int64_t i1, uint32_t *ob,
                                                                    uint32_t *oa, void *oq0, void *oq1, int32_t *os0,
                                                                    int32_t *os1, const RSrcX *X, const int nx,
                                                                    const int vw, const int out) {
    const uint32_t *xv[MAX_STATE_COLS];
    uint32_t *x0[MAX_STATE_COLS], *x1[MAX_STATE_COLS];
    for (int j = 0; j < nx; j++) { xv[j] = X->v[j]; x0[j] = X->o0[j]; x1[j] = X->o1[j]; }
    int64_t c0 = A->s0, c1 = A->s1;
    const uint16_t *ix = (const uint16_t *)A->idx + i0;
    const uint32_t *v0_32 = (const uint32_t *)A->v0, *sz32 = v0_32 + i0;
    const int64_t *v0_64 = (const int64_t *)A->v0, *sz64 = v0_64 + i0;
    uint32_t *p0_32 = (uint32_t *)oq0, *p1_32 = (uint32_t *)oq1;
    int64_t *p0_64 = (int64_t *)oq0, *p1_64 = (int64_t *)oq1;
    int32_t *src = A->src;
    const int64_t nb = A->nb, nt = A->nt, n = i1 - i0;
    const __m256i ones = _mm256_set1_epi16(-1), zero = _mm256_setzero_si256();
    const __m256i lo_ones = _mm256_setr_epi64x(-1, -1, 0, 0);
    const __m256i vnb16 = _mm256_set1_epi16((short)nb);
    const __m256i posm = _mm256_setr_epi16(-32768, -32767, -32766, -32765, -32764, -32763, -32762, -32761, -32768,
                                           -32767, -32766, -32765, -32764, -32763, -32762, -32761);
    const __m256i last16 = _mm256_setr_epi8(14, 15, 14, 15, 14, 15, 14, 15, 14, 15, 14, 15, 14, 15, 14, 15, 14, 15,
                                            14, 15, 14, 15, 14, 15, 14, 15, 14, 15, 14, 15, 14, 15);
    const __m256i seven = _mm256_set1_epi32(7), eight = _mm256_set1_epi32(8);
    const __m256i vnb32 = _mm256_set1_epi32((int)nb);
#define RS_VBEST_INV()                                                                                                 \
    _mm256_blend_epi32(_mm256_set1_epi16((short)(~(uint16_t)A->b1)),                                                   \
                       _mm256_set1_epi16((short)(~(uint16_t)(A->b0 < nb ? A->b0 : 0xFFFF))), 0x0F)
    __m256i vb_inv = RS_VBEST_INV();
    const int64_t iq0 = vw == 32 ? (int64_t)v0_32[A->s0] : v0_64[A->s0];
    const int64_t iq1 = vw == 32 ? (int64_t)v0_32[A->s1] : v0_64[A->s1];
    __m256i vq0_lo = _mm256_set1_epi32((int)(uint32_t)(uint64_t)iq0);
    __m256i vq1_lo = _mm256_set1_epi32((int)(uint32_t)(uint64_t)iq1);
    __m256i vq0_hi = _mm256_set1_epi32((int)(uint32_t)((uint64_t)iq0 >> 32));
    __m256i vq1_hi = _mm256_set1_epi32((int)(uint32_t)((uint64_t)iq1 >> 32));
    __m256i vs0 = _mm256_set1_epi32((int)A->s0), vs1 = _mm256_set1_epi32((int)A->s1);
    __m256i vrow = _mm256_set1_epi32((int)i0);
    int64_t o = 0;
    while (o + 8 <= n) {
        const __m256i xi = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)(ix + o)));
        const __m256i xi_inv = _mm256_xor_si256(xi, ones);
        __m256i z16, sv_lo = zero, sv_hi = zero;
        if (vw == 32) {
            sv_lo = _mm256_loadu_si256((const __m256i *)(sz32 + o));
            const __m256i z32 = _mm256_cmpeq_epi32(sv_lo, zero);
            z16 = _mm256_permute4x64_epi64(_mm256_packs_epi32(z32, z32), 0x88);
        } else {
            const __m256i sa = _mm256_loadu_si256((const __m256i *)(sz64 + o));
            const __m256i sb = _mm256_loadu_si256((const __m256i *)(sz64 + o + 4));
            const __m256i ga = _mm256_cmpgt_epi64(sa, zero), gb = _mm256_cmpgt_epi64(sb, zero);
            const __m256i gt32 = _mm256_permute4x64_epi64(
                _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(ga), _mm256_castsi256_ps(gb), 0x88)), 0xD8);
            z16 = _mm256_xor_si256(_mm256_permute4x64_epi64(_mm256_packs_epi32(gt32, gt32), 0x88), ones);
            if (out) {
                sv_lo = _mm256_permute4x64_epi64(
                    _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(sa), _mm256_castsi256_ps(sb), 0x88)), 0xD8);
                sv_hi = _mm256_permute4x64_epi64(
                    _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(sa), _mm256_castsi256_ps(sb), 0xDD)), 0xD8);
            }
        }
        const __m256i isask = _mm256_cmpeq_epi16(_mm256_subs_epu16(vnb16, xi), zero);
        const __m256i side = _mm256_xor_si256(isask, lo_ones);
        __m256i y = _mm256_andnot_si256(_mm256_or_si256(xi, z16), side);
        y = _mm256_max_epu16(y, _mm256_slli_si256(y, 2));
        y = _mm256_max_epu16(y, _mm256_slli_si256(y, 4));
        y = _mm256_max_epu16(y, _mm256_slli_si256(y, 8));
        const __m256i bv_inv = _mm256_max_epu16(y, vb_inv);
        const __m256i eqv = _mm256_cmpeq_epi16(xi_inv, bv_inv);
        const unsigned em = (unsigned)_mm256_movemask_epi8(_mm256_and_si256(z16, eqv));
        if (out) {
            __m256i pos = _mm256_and_si256(eqv, posm);
            pos = _mm256_max_epu16(pos, _mm256_slli_si256(pos, 2));
            pos = _mm256_max_epu16(pos, _mm256_slli_si256(pos, 4));
            pos = _mm256_max_epu16(pos, _mm256_slli_si256(pos, 8));
            const __m256i p0 = _mm256_cvtepi16_epi32(_mm256_castsi256_si128(pos));
            const __m256i p1 = _mm256_cvtepi16_epi32(_mm256_extracti128_si256(pos, 1));
            const __m256i bv = _mm256_xor_si256(bv_inv, ones);
            vq0_lo = _mm256_castps_si256(_mm256_blendv_ps(_mm256_castsi256_ps(vq0_lo),
                                                          _mm256_castsi256_ps(_mm256_permutevar8x32_epi32(sv_lo, p0)),
                                                          _mm256_castsi256_ps(p0)));
            vq1_lo = _mm256_castps_si256(_mm256_blendv_ps(_mm256_castsi256_ps(vq1_lo),
                                                          _mm256_castsi256_ps(_mm256_permutevar8x32_epi32(sv_lo, p1)),
                                                          _mm256_castsi256_ps(p1)));
            if (vw == 32) {
                _mm256_storeu_si256((__m256i *)(p0_32 + o), vq0_lo);
                _mm256_storeu_si256((__m256i *)(p1_32 + o), vq1_lo);
            } else {
                vq0_hi = _mm256_castps_si256(_mm256_blendv_ps(_mm256_castsi256_ps(vq0_hi),
                                                              _mm256_castsi256_ps(_mm256_permutevar8x32_epi32(sv_hi, p0)),
                                                              _mm256_castsi256_ps(p0)));
                vq1_hi = _mm256_castps_si256(_mm256_blendv_ps(_mm256_castsi256_ps(vq1_hi),
                                                              _mm256_castsi256_ps(_mm256_permutevar8x32_epi32(sv_hi, p1)),
                                                              _mm256_castsi256_ps(p1)));
                const __m256i l0p = _mm256_permute4x64_epi64(vq0_lo, 0xD8), h0p = _mm256_permute4x64_epi64(vq0_hi, 0xD8);
                _mm256_storeu_si256((__m256i *)(p0_64 + o), _mm256_unpacklo_epi32(l0p, h0p));
                _mm256_storeu_si256((__m256i *)(p0_64 + o + 4), _mm256_unpackhi_epi32(l0p, h0p));
                const __m256i l1p = _mm256_permute4x64_epi64(vq1_lo, 0xD8), h1p = _mm256_permute4x64_epi64(vq1_hi, 0xD8);
                _mm256_storeu_si256((__m256i *)(p1_64 + o), _mm256_unpacklo_epi32(l1p, h1p));
                _mm256_storeu_si256((__m256i *)(p1_64 + o + 4), _mm256_unpackhi_epi32(l1p, h1p));
            }
            _mm256_storeu_si256((__m256i *)(ob + o), _mm256_min_epu32(_mm256_cvtepu16_epi32(_mm256_castsi256_si128(bv)), vnb32));
            _mm256_storeu_si256((__m256i *)(oa + o), _mm256_cvtepu16_epi32(_mm256_extracti128_si256(bv, 1)));
            if (out >= 2) {
                vs0 = _mm256_castps_si256(_mm256_blendv_ps(_mm256_castsi256_ps(vs0),
                                                           _mm256_castsi256_ps(_mm256_add_epi32(vrow, _mm256_and_si256(p0, seven))),
                                                           _mm256_castsi256_ps(p0)));
                vs1 = _mm256_castps_si256(_mm256_blendv_ps(_mm256_castsi256_ps(vs1),
                                                           _mm256_castsi256_ps(_mm256_add_epi32(vrow, _mm256_and_si256(p1, seven))),
                                                           _mm256_castsi256_ps(p1)));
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
        }
        if (__builtin_expect(em == 0, 1)) {
            const int32_t rs = (int32_t)(i0 + o);
            for (int j = 0; j < 8; j++) src[ix[o + j]] = rs + j;
            vb_inv = _mm256_shuffle_epi8(bv_inv, last16);
            if (out >= 2) {
                vs0 = _mm256_permutevar8x32_epi32(vs0, seven);
                vs1 = _mm256_permutevar8x32_epi32(vs1, seven);
                if (nx) { c0 = _mm256_cvtsi256_si32(vs0); c1 = _mm256_cvtsi256_si32(vs1); }
                vrow = _mm256_add_epi32(vrow, eight);
            }
            if (out) {
                vq0_lo = _mm256_permutevar8x32_epi32(vq0_lo, seven);
                vq1_lo = _mm256_permutevar8x32_epi32(vq1_lo, seven);
                if (vw == 64) {
                    vq0_hi = _mm256_permutevar8x32_epi32(vq0_hi, seven);
                    vq1_hi = _mm256_permutevar8x32_epi32(vq1_hi, seven);
                }
            }
            o += 8;
        } else {
            const int64_t k = (vw == 32)
                                  ? rsrc_rare_avx2_32(A, i0 + o, em, bv_inv, out ? ob + o : NULL, out ? oa + o : NULL,
                                                      out ? p0_32 + o : NULL, out ? p1_32 + o : NULL,
                                                      out >= 2 ? os0 + o : NULL, out >= 2 ? os1 + o : NULL)
                                  : rsrc_rare_avx2_64(A, i0 + o, em, bv_inv, out ? ob + o : NULL, out ? oa + o : NULL,
                                                      out ? p0_64 + o : NULL, out ? p1_64 + o : NULL,
                                                      out >= 2 ? os0 + o : NULL, out >= 2 ? os1 + o : NULL);
            for (int j = 0; j < nx; j++)
                for (int64_t r = o; r < o + k; r++) { x0[j][r] = xv[j][os0[r]]; x1[j][r] = xv[j][os1[r]]; }
            o += k;
            vb_inv = RS_VBEST_INV();
            if (out >= 2) {
                c0 = A->s0; c1 = A->s1;
                vs0 = _mm256_set1_epi32((int)A->s0);
                vs1 = _mm256_set1_epi32((int)A->s1);
                vrow = _mm256_set1_epi32((int)(i0 + o));
            }
            if (out) {
                const int64_t rq0 = vw == 32 ? (int64_t)v0_32[A->s0] : v0_64[A->s0];
                const int64_t rq1 = vw == 32 ? (int64_t)v0_32[A->s1] : v0_64[A->s1];
                vq0_lo = _mm256_set1_epi32((int)(uint32_t)(uint64_t)rq0);
                vq1_lo = _mm256_set1_epi32((int)(uint32_t)(uint64_t)rq1);
                if (vw == 64) {
                    vq0_hi = _mm256_set1_epi32((int)(uint32_t)((uint64_t)rq0 >> 32));
                    vq1_hi = _mm256_set1_epi32((int)(uint32_t)((uint64_t)rq1 >> 32));
                }
            }
        }
    }
#undef RS_VBEST_INV
    const uint16_t l0 = (uint16_t)(~(uint16_t)_mm256_extract_epi16(vb_inv, 0));
    const uint16_t l1 = (uint16_t)(~(uint16_t)_mm256_extract_epi16(vb_inv, 8));
    A->b0 = l0 == 0xFFFF ? nb : l0;
    A->b1 = l1;
    A->s0 = A->b0 < nb ? src[A->b0] : -1;
    A->s1 = A->b1 < nt ? src[A->b1] : -1;
    if (o < n)
        rsrc_rows_scalar(A, 16, vw, i0 + o, i1, out ? ob + o : NULL, out ? oa + o : NULL,
                         out ? (void *)(vw == 32 ? (uint8_t *)(p0_32 + o) : (uint8_t *)(p0_64 + o)) : NULL,
                         out ? (void *)(vw == 32 ? (uint8_t *)(p1_32 + o) : (uint8_t *)(p1_64 + o)) : NULL,
                         out >= 2 ? os0 + o : NULL, out >= 2 ? os1 + o : NULL, out > 2 ? 2 : out);
    for (int j = 0; j < nx; j++)
        for (int64_t r = o; r < n; r++) { x0[j][r] = xv[j][os0[r]]; x1[j][r] = xv[j][os1[r]]; }
}
__attribute__((noinline)) static void rsrc_rows_avx2_src32(RSrc *A, int64_t i0, int64_t i1, uint32_t *ob, uint32_t *oa,
                                                           void *oq0, void *oq1, int32_t *os0, int32_t *os1) {
    rsrc_rows_avx2_t(A, i0, i1, ob, oa, oq0, oq1, os0, os1, NULL, 0, 32, 2);
}
__attribute__((noinline)) static void rsrc_rows_avx2_vals32(RSrc *A, int64_t i0, int64_t i1, uint32_t *ob, uint32_t *oa,
                                                            void *oq0, void *oq1, int32_t *os0, int32_t *os1,
                                                            const RSrcX *X) {
    if (X->n == 1) rsrc_rows_avx2_t(A, i0, i1, ob, oa, oq0, oq1, os0, os1, X, 1, 32, 3);
    else if (X->n == 2) rsrc_rows_avx2_t(A, i0, i1, ob, oa, oq0, oq1, os0, os1, X, 2, 32, 3);
    else rsrc_rows_avx2_t(A, i0, i1, ob, oa, oq0, oq1, os0, os1, X, X->n, 32, 3);
}
__attribute__((noinline)) static void rsrc_rows_avx2_out32(RSrc *A, int64_t i0, int64_t i1, uint32_t *ob, uint32_t *oa,
                                                           void *oq0, void *oq1) {
    rsrc_rows_avx2_t(A, i0, i1, ob, oa, oq0, oq1, NULL, NULL, NULL, 0, 32, 1);
}
__attribute__((noinline)) static void rsrc_rows_avx2_noout32(RSrc *A, int64_t i0, int64_t i1) {
    rsrc_rows_avx2_t(A, i0, i1, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0, 32, 0);
}
__attribute__((noinline)) static void rsrc_rows_avx2_src64(RSrc *A, int64_t i0, int64_t i1, uint32_t *ob, uint32_t *oa,
                                                           void *oq0, void *oq1, int32_t *os0, int32_t *os1) {
    rsrc_rows_avx2_t(A, i0, i1, ob, oa, oq0, oq1, os0, os1, NULL, 0, 64, 2);
}
__attribute__((noinline)) static void rsrc_rows_avx2_vals64(RSrc *A, int64_t i0, int64_t i1, uint32_t *ob, uint32_t *oa,
                                                            void *oq0, void *oq1, int32_t *os0, int32_t *os1,
                                                            const RSrcX *X) {
    if (X->n == 1) rsrc_rows_avx2_t(A, i0, i1, ob, oa, oq0, oq1, os0, os1, X, 1, 64, 3);
    else rsrc_rows_avx2_t(A, i0, i1, ob, oa, oq0, oq1, os0, os1, X, X->n, 64, 3);
}
__attribute__((noinline)) static void rsrc_rows_avx2_out64(RSrc *A, int64_t i0, int64_t i1, uint32_t *ob, uint32_t *oa,
                                                           void *oq0, void *oq1) {
    rsrc_rows_avx2_t(A, i0, i1, ob, oa, oq0, oq1, NULL, NULL, NULL, 0, 64, 1);
}
__attribute__((noinline)) static void rsrc_rows_avx2_noout64(RSrc *A, int64_t i0, int64_t i1) {
    rsrc_rows_avx2_t(A, i0, i1, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0, 64, 0);
}
#elif defined(AURA_ARM64)
/* ARM64 NEON 4-row-per-step apply on the book of sources (iw == 16, nt < 65536, vw == 32 or 64) */
static inline __attribute__((always_inline)) int64_t
rsrc_rare_neon_t(RSrc *A, int64_t i, uint64_t em_lo, uint64_t em_hi, uint16x8_t bv_inv, uint32_t *ob, uint32_t *oa,
                 void *oq0, void *oq1, int32_t *os0, int32_t *os1, const int vw) {
    const uint16_t *ix = (const uint16_t *)A->idx + i;
    const uint32_t *v0_32 = (const uint32_t *)A->v0;
    const int64_t *v0_64 = (const int64_t *)A->v0;
    int32_t *src = A->src;
    const int64_t nb = A->nb, nt = A->nt;
    const int f = __builtin_ctzll(em_lo | em_hi) >> 4;
    const int is_ask = (int)((em_hi >> (16 * f)) & 1ULL);
    for (int j = 0; j < 4; j++) src[j <= f ? ix[j] : nt] = (int32_t)(i + j);
    src[nt] = -1;
    uint16_t tb[8];
    vst1q_u16(tb, vmvnq_u16(bv_inv));
    int64_t n0 = tb[f] == 0xFFFF ? nb : tb[f], n1 = tb[4 + f];
    if (is_ask) n1 = rsrc_above(A, vw, n1, nt);
    else n0 = rsrc_above(A, vw, n0, nb);
    int32_t m0 = src[n0 < nb ? n0 : nt], m1 = src[n1];
    int k = f;
    for (;;) {
        if (ob) {
            ob[k] = (uint32_t)n0; oa[k] = (uint32_t)n1;
            if (vw == 32) { ((uint32_t *)oq0)[k] = v0_32[m0]; ((uint32_t *)oq1)[k] = v0_32[m1]; }
            else { ((int64_t *)oq0)[k] = v0_64[m0]; ((int64_t *)oq1)[k] = v0_64[m1]; }
        }
        if (os0) { os0[k] = m0; os1[k] = m1; }
        if (++k == 4) break;
        const int64_t x = ix[k];
        if ((vw == 32 ? v0_32[i + k] != 0 : v0_64[i + k] > 0) || (x != n0 && x != n1)) break;
        src[x] = (int32_t)(i + k);
        if (x == n1) { n1 = rsrc_above(A, vw, x, nt); m1 = src[n1]; }
        else { n0 = rsrc_above(A, vw, x, nb); m0 = src[n0 < nb ? n0 : nt]; }
    }
    A->b0 = n0; A->b1 = n1; A->s0 = m0; A->s1 = m1;
    return k;
}
__attribute__((noinline, cold)) static int64_t rsrc_rare_neon_32(RSrc *A, int64_t i, uint64_t em_lo, uint64_t em_hi,
                                                                 uint16x8_t bv_inv, uint32_t *ob, uint32_t *oa,
                                                                 void *oq0, void *oq1, int32_t *os0, int32_t *os1) {
    return rsrc_rare_neon_t(A, i, em_lo, em_hi, bv_inv, ob, oa, oq0, oq1, os0, os1, 32);
}
__attribute__((noinline, cold)) static int64_t rsrc_rare_neon_64(RSrc *A, int64_t i, uint64_t em_lo, uint64_t em_hi,
                                                                 uint16x8_t bv_inv, uint32_t *ob, uint32_t *oa,
                                                                 void *oq0, void *oq1, int32_t *os0, int32_t *os1) {
    return rsrc_rare_neon_t(A, i, em_lo, em_hi, bv_inv, ob, oa, oq0, oq1, os0, os1, 64);
}

static inline __attribute__((always_inline)) void rsrc_rows_neon_t(RSrc *A, int64_t i0, int64_t i1, uint32_t *ob,
                                                                    uint32_t *oa, void *oq0, void *oq1, int32_t *os0,
                                                                    int32_t *os1, const RSrcX *X, const int nx,
                                                                    const int vw, const int out) {
    const uint32_t *xv[MAX_STATE_COLS];
    uint32_t *x0[MAX_STATE_COLS], *x1[MAX_STATE_COLS];
    for (int j = 0; j < nx; j++) { xv[j] = X->v[j]; x0[j] = X->o0[j]; x1[j] = X->o1[j]; }
    int64_t c0 = A->s0, c1 = A->s1;
    const uint16_t *ix = (const uint16_t *)A->idx + i0;
    const uint32_t *v0_32 = (const uint32_t *)A->v0, *sz32 = v0_32 + i0;
    const int64_t *v0_64 = (const int64_t *)A->v0, *sz64 = v0_64 + i0;
    uint32_t *p0_32 = (uint32_t *)oq0, *p1_32 = (uint32_t *)oq1;
    int64_t *p0_64 = (int64_t *)oq0, *p1_64 = (int64_t *)oq1;
    int32_t *src = A->src;
    const int64_t nb = A->nb, nt = A->nt, n = i1 - i0;
    const uint32x4_t zero32 = vdupq_n_u32(0);
    const int64x2_t zero64 = vdupq_n_s64(0);
    const uint16x8_t lo_ones = {0xFFFFu, 0xFFFFu, 0xFFFFu, 0xFFFFu, 0u, 0u, 0u, 0u};
    const uint16x8_t vnb16 = vdupq_n_u16((uint16_t)nb);
    const uint16x8_t posm4 = {0x8000u, 0x8004u, 0x8008u, 0x800Cu, 0x8000u, 0x8004u, 0x8008u, 0x800Cu};
    const uint8x16_t last4 = {6, 7, 6, 7, 6, 7, 6, 7, 14, 15, 14, 15, 14, 15, 14, 15};
    const uint32x4_t vnb32 = vdupq_n_u32((uint32_t)nb);
    const uint8x16_t dup_lo = {0, 0, 0, 0, 2, 2, 2, 2, 4, 4, 4, 4, 6, 6, 6, 6};
    const uint8x16_t dup_hi = {8, 8, 8, 8, 10, 10, 10, 10, 12, 12, 12, 12, 14, 14, 14, 14};
    const uint8x16_t b32_off = {0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3};
    const uint32x4_t mask12_32 = vdupq_n_u32(12u);
    const int32x4_t four = vdupq_n_s32(4);
#define RS_NEON_VBEST_INV()                                                                                            \
    vcombine_u16(vdup_n_u16((uint16_t)(~(uint16_t)(A->b0 < nb ? A->b0 : 0xFFFF))),                                     \
                 vdup_n_u16((uint16_t)(~(uint16_t)A->b1)))
    uint16x8_t vb_inv = RS_NEON_VBEST_INV();
    uint16x4_t vb0_4 = vdup_n_u16((uint16_t)(A->b0 < nb ? A->b0 : 0xFFFF)), vb1_4 = vdup_n_u16((uint16_t)A->b1);
    uint32x4_t vob = vdupq_n_u32((uint32_t)A->b0), voa = vdupq_n_u32((uint32_t)A->b1);
    const int64_t iq0 = vw == 32 ? (int64_t)v0_32[A->s0] : v0_64[A->s0];
    const int64_t iq1 = vw == 32 ? (int64_t)v0_32[A->s1] : v0_64[A->s1];
    uint32x4_t vq0_lo = vdupq_n_u32((uint32_t)(uint64_t)iq0), vq1_lo = vdupq_n_u32((uint32_t)(uint64_t)iq1);
    uint32x4_t vq0_hi = vdupq_n_u32((uint32_t)((uint64_t)iq0 >> 32));
    uint32x4_t vq1_hi = vdupq_n_u32((uint32_t)((uint64_t)iq1 >> 32));
    int64x2_t vq0_64 = vdupq_n_s64(iq0), vq1_64 = vdupq_n_s64(iq1);
    int32x4_t vs0 = vdupq_n_s32((int32_t)A->s0), vs1 = vdupq_n_s32((int32_t)A->s1);
    int32x4_t vrow = vdupq_n_s32((int32_t)i0);
    int64_t o = 0;
    while (o + 4 <= n) {
        const uint16x4_t x4 = vld1_u16(ix + o);
        const uint16x4_t ask4 = vcge_u16(x4, vget_low_u16(vnb16));
        if (__builtin_expect(vget_lane_u64(vreinterpret_u64_u16(vcle_u16(x4, vbsl_u16(ask4, vb1_4, vb0_4))), 0) == 0, 1)) {
            const int32_t rs = (int32_t)(i0 + o);
            for (int j = 0; j < 4; j++) src[ix[o + j]] = rs + j;
            if (out) {
                vst1q_u32(ob + o, vob); vst1q_u32(oa + o, voa);
                if (vw == 32) { vst1q_u32(p0_32 + o, vq0_lo); vst1q_u32(p1_32 + o, vq1_lo); }
                else {
                    vst1q_s64(p0_64 + o, vq0_64); vst1q_s64(p0_64 + o + 2, vq0_64);
                    vst1q_s64(p1_64 + o, vq1_64); vst1q_s64(p1_64 + o + 2, vq1_64);
                }
                if (out >= 2) {
                    vst1q_s32(os0 + o, vs0); vst1q_s32(os1 + o, vs1);
                    vrow = vaddq_s32(vrow, four);
                }
                for (int j = 0; j < nx; j++) {
                    vst1q_u32(x0[j] + o, vdupq_n_u32(xv[j][c0]));
                    vst1q_u32(x1[j] + o, vdupq_n_u32(xv[j][c1]));
                }
            }
            o += 4;
            continue;
        }
        const uint16x8_t xi = vcombine_u16(x4, x4);
        const uint16x8_t xi_inv = vmvnq_u16(xi);
        uint16x8_t z16;
        uint32x4_t sv_lo = zero32, sv_hi = zero32;
        if (vw == 32) {
            sv_lo = vld1q_u32(sz32 + o);
            const uint16x4_t z4 = vmovn_u32(vceqq_u32(sv_lo, zero32));
            z16 = vcombine_u16(z4, z4);
        } else {
            const int64x2_t sv64_a = vld1q_s64(sz64 + o), sv64_b = vld1q_s64(sz64 + o + 2);
            const uint32x4_t le32 = vmovn_high_u64(vmovn_u64(vcleq_s64(sv64_a, zero64)), vcleq_s64(sv64_b, zero64));
            const uint16x4_t z4 = vmovn_u32(le32);
            z16 = vcombine_u16(z4, z4);
            if (out) {
                sv_lo = vuzp1q_u32(vreinterpretq_u32_s64(sv64_a), vreinterpretq_u32_s64(sv64_b));
                sv_hi = vuzp2q_u32(vreinterpretq_u32_s64(sv64_a), vreinterpretq_u32_s64(sv64_b));
            }
        }
        const uint16x8_t side = veorq_u16(vcombine_u16(ask4, ask4), lo_ones);
        uint16x8_t y = vbicq_u16(side, vorrq_u16(xi, z16));
        y = vmaxq_u16(y, vreinterpretq_u16_u64(vshlq_n_u64(vreinterpretq_u64_u16(y), 16)));
        y = vmaxq_u16(y, vreinterpretq_u16_u64(vshlq_n_u64(vreinterpretq_u64_u16(y), 32)));
        const uint16x8_t bv_inv = vmaxq_u16(y, vb_inv);
        const uint16x8_t eqv = vceqq_u16(xi_inv, bv_inv);
        const uint64x2_t em64 = vreinterpretq_u64_u16(vandq_u16(z16, eqv));
        const uint64_t em_lo = vgetq_lane_u64(em64, 0), em_hi = vgetq_lane_u64(em64, 1);
        if (out) {
            uint16x8_t pos = vandq_u16(eqv, posm4);
            pos = vmaxq_u16(pos, vreinterpretq_u16_u64(vshlq_n_u64(vreinterpretq_u64_u16(pos), 16)));
            pos = vmaxq_u16(pos, vreinterpretq_u16_u64(vshlq_n_u64(vreinterpretq_u64_u16(pos), 32)));
            const int32x4_t p0s = vmovl_s16(vget_low_s16(vreinterpretq_s16_u16(pos)));
            const int32x4_t p1s = vmovl_s16(vget_high_s16(vreinterpretq_s16_u16(pos)));
            const uint32x4_t m0 = vcltzq_s32(p0s), m1 = vcltzq_s32(p1s);
            const uint8x16_t pb = vreinterpretq_u8_u16(pos);
            const uint8x16_t t0 = vaddq_u8(vqtbl1q_u8(pb, dup_lo), b32_off);
            const uint8x16_t t1 = vaddq_u8(vqtbl1q_u8(pb, dup_hi), b32_off);
            const uint16x8_t bv = vmvnq_u16(bv_inv);
            vq0_lo = vbslq_u32(m0, vreinterpretq_u32_u8(vqtbl1q_u8(vreinterpretq_u8_u32(sv_lo), t0)), vq0_lo);
            vq1_lo = vbslq_u32(m1, vreinterpretq_u32_u8(vqtbl1q_u8(vreinterpretq_u8_u32(sv_lo), t1)), vq1_lo);
            if (vw == 32) {
                vst1q_u32(p0_32 + o, vq0_lo);
                vst1q_u32(p1_32 + o, vq1_lo);
            } else {
                vq0_hi = vbslq_u32(m0, vreinterpretq_u32_u8(vqtbl1q_u8(vreinterpretq_u8_u32(sv_hi), t0)), vq0_hi);
                vq1_hi = vbslq_u32(m1, vreinterpretq_u32_u8(vqtbl1q_u8(vreinterpretq_u8_u32(sv_hi), t1)), vq1_hi);
                vst1q_u32((uint32_t *)(p0_64 + o),     vzip1q_u32(vq0_lo, vq0_hi));
                vst1q_u32((uint32_t *)(p0_64 + o + 2), vzip2q_u32(vq0_lo, vq0_hi));
                vst1q_u32((uint32_t *)(p1_64 + o),     vzip1q_u32(vq1_lo, vq1_hi));
                vst1q_u32((uint32_t *)(p1_64 + o + 2), vzip2q_u32(vq1_lo, vq1_hi));
            }
            vst1q_u32(ob + o, vminq_u32(vmovl_u16(vget_low_u16(bv)), vnb32));
            vst1q_u32(oa + o, vmovl_u16(vget_high_u16(bv)));
            if (out >= 2) {
                const uint32x4_t k0 = vshrq_n_u32(vandq_u32(vreinterpretq_u32_s32(p0s), mask12_32), 2);
                const uint32x4_t k1 = vshrq_n_u32(vandq_u32(vreinterpretq_u32_s32(p1s), mask12_32), 2);
                vs0 = vbslq_s32(m0, vaddq_s32(vrow, vreinterpretq_s32_u32(k0)), vs0);
                vs1 = vbslq_s32(m1, vaddq_s32(vrow, vreinterpretq_s32_u32(k1)), vs1);
                vst1q_s32(os0 + o, vs0);
                vst1q_s32(os1 + o, vs1);
            }
            for (int j = 0; j < nx; j++) {
                const uint8x16_t xr = vreinterpretq_u8_u32(vld1q_u32(xv[j] + i0 + o));
                const uint32x4_t r0 = vbslq_u32(m0, vreinterpretq_u32_u8(vqtbl1q_u8(xr, t0)), vdupq_n_u32(xv[j][c0]));
                const uint32x4_t r1 = vbslq_u32(m1, vreinterpretq_u32_u8(vqtbl1q_u8(xr, t1)), vdupq_n_u32(xv[j][c1]));
                vst1q_u32(x0[j] + o, r0);
                vst1q_u32(x1[j] + o, r1);
            }
        }
        if (__builtin_expect((em_lo | em_hi) == 0, 1)) {
            const int32_t rs = (int32_t)(i0 + o);
            for (int j = 0; j < 4; j++) src[ix[o + j]] = rs + j;
            vb_inv = vreinterpretq_u16_u8(vqtbl1q_u8(vreinterpretq_u8_u16(bv_inv), last4));
            const uint16x8_t vbn = vmvnq_u16(vb_inv);
            vb0_4 = vget_low_u16(vbn); vb1_4 = vget_high_u16(vbn);
            if (out >= 2) {
                vs0 = vdupq_laneq_s32(vs0, 3);
                vs1 = vdupq_laneq_s32(vs1, 3);
                if (nx) { c0 = vgetq_lane_s32(vs0, 0); c1 = vgetq_lane_s32(vs1, 0); }
                vrow = vaddq_s32(vrow, four);
            }
            if (out) {
                vob = vminq_u32(vmovl_u16(vb0_4), vnb32);
                voa = vmovl_u16(vb1_4);
                vq0_lo = vdupq_laneq_u32(vq0_lo, 3);
                vq1_lo = vdupq_laneq_u32(vq1_lo, 3);
                if (vw == 64) {
                    vq0_hi = vdupq_laneq_u32(vq0_hi, 3);
                    vq1_hi = vdupq_laneq_u32(vq1_hi, 3);
                    vq0_64 = vreinterpretq_s64_u32(vzip1q_u32(vq0_lo, vq0_hi));
                    vq1_64 = vreinterpretq_s64_u32(vzip1q_u32(vq1_lo, vq1_hi));
                }
            }
            o += 4;
        } else {
            const int64_t k = (vw == 32)
                                  ? rsrc_rare_neon_32(A, i0 + o, em_lo, em_hi, bv_inv, out ? ob + o : NULL,
                                                      out ? oa + o : NULL, out ? p0_32 + o : NULL,
                                                      out ? p1_32 + o : NULL, out >= 2 ? os0 + o : NULL,
                                                      out >= 2 ? os1 + o : NULL)
                                  : rsrc_rare_neon_64(A, i0 + o, em_lo, em_hi, bv_inv, out ? ob + o : NULL,
                                                      out ? oa + o : NULL, out ? p0_64 + o : NULL,
                                                      out ? p1_64 + o : NULL, out >= 2 ? os0 + o : NULL,
                                                      out >= 2 ? os1 + o : NULL);
            for (int j = 0; j < nx; j++)
                for (int64_t r = o; r < o + k; r++) { x0[j][r] = xv[j][os0[r]]; x1[j][r] = xv[j][os1[r]]; }
            o += k;
            vb_inv = RS_NEON_VBEST_INV();
            vb0_4 = vdup_n_u16((uint16_t)(A->b0 < nb ? A->b0 : 0xFFFF));
            vb1_4 = vdup_n_u16((uint16_t)A->b1);
            if (out >= 2) {
                c0 = A->s0; c1 = A->s1;
                vs0 = vdupq_n_s32((int32_t)A->s0);
                vs1 = vdupq_n_s32((int32_t)A->s1);
                vrow = vdupq_n_s32((int32_t)(i0 + o));
            }
            if (out) {
                vob = vdupq_n_u32((uint32_t)A->b0);
                voa = vdupq_n_u32((uint32_t)A->b1);
                const int64_t rq0 = vw == 32 ? (int64_t)v0_32[A->s0] : v0_64[A->s0];
                const int64_t rq1 = vw == 32 ? (int64_t)v0_32[A->s1] : v0_64[A->s1];
                vq0_lo = vdupq_n_u32((uint32_t)(uint64_t)rq0);
                vq1_lo = vdupq_n_u32((uint32_t)(uint64_t)rq1);
                if (vw == 64) {
                    vq0_hi = vdupq_n_u32((uint32_t)((uint64_t)rq0 >> 32));
                    vq1_hi = vdupq_n_u32((uint32_t)((uint64_t)rq1 >> 32));
                    vq0_64 = vdupq_n_s64(rq0);
                    vq1_64 = vdupq_n_s64(rq1);
                }
            }
        }
    }
#undef RS_NEON_VBEST_INV
    const uint16_t l0 = (uint16_t)(~vgetq_lane_u16(vb_inv, 0));
    const uint16_t l1 = (uint16_t)(~vgetq_lane_u16(vb_inv, 4));
    A->b0 = l0 == 0xFFFF ? nb : l0;
    A->b1 = l1;
    A->s0 = A->b0 < nb ? src[A->b0] : -1;
    A->s1 = A->b1 < nt ? src[A->b1] : -1;
    if (o < n)
        rsrc_rows_scalar(A, 16, vw, i0 + o, i1, out ? ob + o : NULL, out ? oa + o : NULL,
                         out ? (void *)(vw == 32 ? (uint8_t *)(p0_32 + o) : (uint8_t *)(p0_64 + o)) : NULL,
                         out ? (void *)(vw == 32 ? (uint8_t *)(p1_32 + o) : (uint8_t *)(p1_64 + o)) : NULL,
                         out >= 2 ? os0 + o : NULL, out >= 2 ? os1 + o : NULL, out > 2 ? 2 : out);
    for (int j = 0; j < nx; j++)
        for (int64_t r = o; r < n; r++) { x0[j][r] = xv[j][os0[r]]; x1[j][r] = xv[j][os1[r]]; }
}
__attribute__((noinline)) static void rsrc_rows_neon_src32(RSrc *A, int64_t i0, int64_t i1, uint32_t *ob, uint32_t *oa,
                                                           void *oq0, void *oq1, int32_t *os0, int32_t *os1) {
    rsrc_rows_neon_t(A, i0, i1, ob, oa, oq0, oq1, os0, os1, NULL, 0, 32, 2);
}
__attribute__((noinline)) static void rsrc_rows_neon_vals32(RSrc *A, int64_t i0, int64_t i1, uint32_t *ob, uint32_t *oa,
                                                            void *oq0, void *oq1, int32_t *os0, int32_t *os1,
                                                            const RSrcX *X) {
    if (X->n == 1) rsrc_rows_neon_t(A, i0, i1, ob, oa, oq0, oq1, os0, os1, X, 1, 32, 3);
    else if (X->n == 2) rsrc_rows_neon_t(A, i0, i1, ob, oa, oq0, oq1, os0, os1, X, 2, 32, 3);
    else rsrc_rows_neon_t(A, i0, i1, ob, oa, oq0, oq1, os0, os1, X, X->n, 32, 3);
}
__attribute__((noinline)) static void rsrc_rows_neon_out32(RSrc *A, int64_t i0, int64_t i1, uint32_t *ob, uint32_t *oa,
                                                           void *oq0, void *oq1) {
    rsrc_rows_neon_t(A, i0, i1, ob, oa, oq0, oq1, NULL, NULL, NULL, 0, 32, 1);
}
__attribute__((noinline)) static void rsrc_rows_neon_noout32(RSrc *A, int64_t i0, int64_t i1) {
    rsrc_rows_neon_t(A, i0, i1, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0, 32, 0);
}
__attribute__((noinline)) static void rsrc_rows_neon_src64(RSrc *A, int64_t i0, int64_t i1, uint32_t *ob, uint32_t *oa,
                                                           void *oq0, void *oq1, int32_t *os0, int32_t *os1) {
    rsrc_rows_neon_t(A, i0, i1, ob, oa, oq0, oq1, os0, os1, NULL, 0, 64, 2);
}
__attribute__((noinline)) static void rsrc_rows_neon_vals64(RSrc *A, int64_t i0, int64_t i1, uint32_t *ob, uint32_t *oa,
                                                            void *oq0, void *oq1, int32_t *os0, int32_t *os1,
                                                            const RSrcX *X) {
    if (X->n == 1) rsrc_rows_neon_t(A, i0, i1, ob, oa, oq0, oq1, os0, os1, X, 1, 64, 3);
    else rsrc_rows_neon_t(A, i0, i1, ob, oa, oq0, oq1, os0, os1, X, X->n, 64, 3);
}
__attribute__((noinline)) static void rsrc_rows_neon_out64(RSrc *A, int64_t i0, int64_t i1, uint32_t *ob, uint32_t *oa,
                                                           void *oq0, void *oq1) {
    rsrc_rows_neon_t(A, i0, i1, ob, oa, oq0, oq1, NULL, NULL, NULL, 0, 64, 1);
}
__attribute__((noinline)) static void rsrc_rows_neon_noout64(RSrc *A, int64_t i0, int64_t i1) {
    rsrc_rows_neon_t(A, i0, i1, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0, 64, 0);
}
#endif

/* Rows [i0, i1) applied to the book of sources; with ob (then oa, oq0, oq1) the best bid and ask level and their
   sizes after every row, as rarr_rows gives them; with os0 (then os1, and the four before) their sources too; with
   X (then all of these) further values at both bests. */
static void rsrc_rows(RSrc *A, int64_t i0, int64_t i1, uint32_t *ob, uint32_t *oa, void *oq0, void *oq1, int32_t *os0,
                      int32_t *os1, const RSrcX *X) {
    const int out = os0 ? 2 : ob ? 1 : 0;
#if defined(AURA_X86) && defined(AURA_VARIANT)
    if (A->iw == 16 && A->nt < 65536 && i1 - i0 >= 8) {
        if (A->vw == 32) {
            if (out == 2 && X && X->n) rsrc_rows_avx2_vals32(A, i0, i1, ob, oa, oq0, oq1, os0, os1, X);
            else if (out == 2) rsrc_rows_avx2_src32(A, i0, i1, ob, oa, oq0, oq1, os0, os1);
            else if (out == 1) rsrc_rows_avx2_out32(A, i0, i1, ob, oa, oq0, oq1);
            else rsrc_rows_avx2_noout32(A, i0, i1);
        } else {
            if (out == 2 && X && X->n) rsrc_rows_avx2_vals64(A, i0, i1, ob, oa, oq0, oq1, os0, os1, X);
            else if (out == 2) rsrc_rows_avx2_src64(A, i0, i1, ob, oa, oq0, oq1, os0, os1);
            else if (out == 1) rsrc_rows_avx2_out64(A, i0, i1, ob, oa, oq0, oq1);
            else rsrc_rows_avx2_noout64(A, i0, i1);
        }
        return;
    }
#elif defined(AURA_ARM64)
    if (isa() == ISA_NEON && A->iw == 16 && A->nt < 65536 && i1 - i0 >= 4) {
        if (A->vw == 32) {
            if (out == 2 && X && X->n) rsrc_rows_neon_vals32(A, i0, i1, ob, oa, oq0, oq1, os0, os1, X);
            else if (out == 2) rsrc_rows_neon_src32(A, i0, i1, ob, oa, oq0, oq1, os0, os1);
            else if (out == 1) rsrc_rows_neon_out32(A, i0, i1, ob, oa, oq0, oq1);
            else rsrc_rows_neon_noout32(A, i0, i1);
        } else {
            if (out == 2 && X && X->n) rsrc_rows_neon_vals64(A, i0, i1, ob, oa, oq0, oq1, os0, os1, X);
            else if (out == 2) rsrc_rows_neon_src64(A, i0, i1, ob, oa, oq0, oq1, os0, os1);
            else if (out == 1) rsrc_rows_neon_out64(A, i0, i1, ob, oa, oq0, oq1);
            else rsrc_rows_neon_noout64(A, i0, i1);
        }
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
/* The rows that changed the top (aura_replay_book_changes), 8 rows per step on AVX2 (supports both w64 == 0 and w64 == 1). */
#define RT_LD(OFF, i) _mm256_loadu_si256((const __m256i *)(sm + (OFF) + 4 * (i)))
#define RT_LD64(OFF, i) _mm256_loadu_si256((const __m256i *)(sm + (OFF) + 8 * (i)))
static inline __attribute__((always_inline)) int64_t
rtop_pack_avx2_t(const uint8_t *sm, const int nc, const int srccmp, const int ns, const int ng, const int w64,
                 uint32_t *restrict ob, uint32_t *restrict oa, void *restrict oq0, void *restrict oq1,
                 uint32_t *restrict os0, uint32_t *restrict os1, uint32_t *restrict og, uint32_t *restrict orow,
                 uint32_t row0, int64_t n, int64_t *done, uint32_t *gm) {
    int64_t k = 0, i = 0;
    uint32_t gc = *gm;
    uint32_t *restrict q0_32 = (uint32_t *)oq0, *restrict q1_32 = (uint32_t *)oq1;
    int64_t *restrict q0_64 = (int64_t *)oq0, *restrict q1_64 = (int64_t *)oq1;
    __m256i base = _mm256_set1_epi32((int)row0);
    const __m256i eight = _mm256_set1_epi32(8);
    for (; i + 8 <= n; i += 8) {
        const __m256i vb = RT_LD(RB_OFF_B, i), va = RT_LD(RB_OFF_A, i);
        __m256i eq = _mm256_and_si256(_mm256_cmpeq_epi32(vb, RT_LD(RB_OFF_B, i - 1)),
                                      _mm256_cmpeq_epi32(va, RT_LD(RB_OFF_A, i - 1)));
        __m256i v0a = eight, v0b = eight, v1a = eight, v1b = eight;
        if (!w64) { v0a = RT_LD(RB_OFF_Q0, i); v1a = RT_LD(RB_OFF_Q1, i); }
        else { v0a = RT_LD64(RB_OFF_Q0, i); v0b = RT_LD64(RB_OFF_Q0, i + 4); v1a = RT_LD64(RB_OFF_Q1, i); v1b = RT_LD64(RB_OFF_Q1, i + 4); }
        __m256i s0 = eight, s1 = eight;
        if (srccmp || ns) { s0 = RT_LD(RB_OFF_S0, i); s1 = RT_LD(RB_OFF_S1, i); }
        if (nc == 4 && srccmp) {
            eq = _mm256_and_si256(eq, _mm256_and_si256(_mm256_cmpeq_epi32(s0, RT_LD(RB_OFF_S0, i - 1)),
                                                       _mm256_cmpeq_epi32(s1, RT_LD(RB_OFF_S1, i - 1))));
        } else if (nc == 4 && !w64) {
            eq = _mm256_and_si256(eq, _mm256_and_si256(_mm256_cmpeq_epi32(v0a, RT_LD(RB_OFF_Q0, i - 1)),
                                                       _mm256_cmpeq_epi32(v1a, RT_LD(RB_OFF_Q1, i - 1))));
        } else if (nc == 4) {
            const __m256i ea = _mm256_and_si256(_mm256_cmpeq_epi64(v0a, RT_LD64(RB_OFF_Q0, i - 1)),
                                                _mm256_cmpeq_epi64(v1a, RT_LD64(RB_OFF_Q1, i - 1)));
            const __m256i eb = _mm256_and_si256(_mm256_cmpeq_epi64(v0b, RT_LD64(RB_OFF_Q0, i + 3)),
                                                _mm256_cmpeq_epi64(v1b, RT_LD64(RB_OFF_Q1, i + 3)));
            const __m256i eq64 = _mm256_permute4x64_epi64(
                _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(ea), _mm256_castsi256_ps(eb), 0x88)), 0xD8);
            eq = _mm256_and_si256(eq, eq64);
        }
        const unsigned m = ~(unsigned)_mm256_movemask_ps(_mm256_castsi256_ps(eq)) & 0xFFu;
        const __m256i perm = _mm256_cvtepu8_epi32(_mm_loadl_epi64((const __m128i *)&RTOP_PERM[m]));
        _mm256_storeu_si256((__m256i *)(orow + k), _mm256_add_epi32(perm, base));
        _mm256_storeu_si256((__m256i *)(ob + k), _mm256_permutevar8x32_epi32(vb, perm));
        _mm256_storeu_si256((__m256i *)(oa + k), _mm256_permutevar8x32_epi32(va, perm));
        if (!w64) {
            _mm256_storeu_si256((__m256i *)(q0_32 + k), _mm256_permutevar8x32_epi32(v0a, perm));
            _mm256_storeu_si256((__m256i *)(q1_32 + k), _mm256_permutevar8x32_epi32(v1a, perm));
        } else {
            const __m256i lo0 = _mm256_permutevar8x32_epi32(_mm256_permute4x64_epi64(_mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(v0a), _mm256_castsi256_ps(v0b), 0x88)), 0xD8), perm);
            const __m256i hi0 = _mm256_permutevar8x32_epi32(_mm256_permute4x64_epi64(_mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(v0a), _mm256_castsi256_ps(v0b), 0xDD)), 0xD8), perm);
            const __m256i l0p = _mm256_permute4x64_epi64(lo0, 0xD8), h0p = _mm256_permute4x64_epi64(hi0, 0xD8);
            _mm256_storeu_si256((__m256i *)(q0_64 + k), _mm256_unpacklo_epi32(l0p, h0p));
            _mm256_storeu_si256((__m256i *)(q0_64 + k + 4), _mm256_unpackhi_epi32(l0p, h0p));
            const __m256i lo1 = _mm256_permutevar8x32_epi32(_mm256_permute4x64_epi64(_mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(v1a), _mm256_castsi256_ps(v1b), 0x88)), 0xD8), perm);
            const __m256i hi1 = _mm256_permutevar8x32_epi32(_mm256_permute4x64_epi64(_mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(v1a), _mm256_castsi256_ps(v1b), 0xDD)), 0xD8), perm);
            const __m256i l1p = _mm256_permute4x64_epi64(lo1, 0xD8), h1p = _mm256_permute4x64_epi64(hi1, 0xD8);
            _mm256_storeu_si256((__m256i *)(q1_64 + k), _mm256_unpacklo_epi32(l1p, h1p));
            _mm256_storeu_si256((__m256i *)(q1_64 + k + 4), _mm256_unpackhi_epi32(l1p, h1p));
        }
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
#undef RT_LD64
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
                           uint32_t se_base, uint32_t *so, int64_t *lx) {
    if (mm < 32) return 0;
    const int64_t lim = cap - 3 * (mm - 3 * (mm >> 2));
    if (lim < 8) return 0;
    int64_t x[5];
    RT_RANK(ta, lim, tm[mm - 1], 0, x[4]);
    if (x[4] >= lim) {
        RT_RANK(tm, mm, ta[lim - 1], 1, mm);
        if (mm < 32) return 0;
        RT_RANK(ta, lim, tm[mm - 1], 0, x[4]);
    }
    const int64_t q = mm >> 2, m3 = 3 * q;
    for (int k = 1; k < 4; k++) RT_RANK(ta, lim, tm[k * q - 1], 0, x[k]);
    x[0] = 0;
    if (x[4] >= lim || x[1] >= lim || x[2] >= lim || x[3] >= lim || x[4] > 2 * mm) return 0;
    for (int k = 0; k <= 4; k++) lx[k] = x[k];
    int64_t x0 = 0, x1 = x[1], x2 = x[2], x3 = x[3];
    int bad = 0;
#define RT_LANE(X, K, J)                                                                                               \
    do {                                                                                                               \
        const __m256i t_ = _mm256_set1_epi64x(tm[J]);                                                                  \
        const __m128i e_ = _mm_set1_epi32((int)(se[J] - se_base));                                                     \
        _mm_storeu_si128((__m128i *)(so + (X) + 4 * (K)), e_);                                                         \
        int c_ = __builtin_popcount((unsigned)_mm256_movemask_pd(                                                      \
            _mm256_castsi256_pd(_mm256_cmpgt_epi64(t_, _mm256_loadu_si256((const __m256i *)(ta + (X)))))));           \
        while (__builtin_expect(c_ == 4, 0)) {                                                                         \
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
/* Message ends of a run (rbook_run), 8 messages/step: emits se[1] = e before loop so ve stays 100% in YMM
   (vpermd(v, seven)) with zero YMM<->GPR ping-pong. */
static int rtop_run(const int64_t *gr, int64_t lim, uint32_t *se, int64_t *kp, int64_t *ep) {
    int64_t k = *kp, e = *ep;
    if (lim < 1 || e > RB_CHUNK) return 0;
    se[1] = (uint32_t)e;
    k = 1;
    const __m256i cap1 = _mm256_set1_epi32(RB_CHUNK + 1), chunk = _mm256_set1_epi32(RB_CHUNK);
    const __m256i seven = _mm256_set1_epi32(7);
    __m256i ve = _mm256_set1_epi32((int)e);
    while (k + 8 <= lim) {
        const __m256 lo = _mm256_castsi256_ps(_mm256_loadu_si256((const __m256i *)(gr + k)));
        const __m256 hi = _mm256_castsi256_ps(_mm256_loadu_si256((const __m256i *)(gr + k + 4)));
        __m256i v = _mm256_permute4x64_epi64(_mm256_castps_si256(_mm256_shuffle_ps(lo, hi, 0x88)), 0xD8);
        v = _mm256_min_epu32(v, cap1);
        v = _mm256_add_epi32(v, _mm256_slli_si256(v, 4));
        v = _mm256_add_epi32(v, _mm256_slli_si256(v, 8));
        v = _mm256_add_epi32(v, _mm256_shuffle_epi32(_mm256_permute2x128_si256(v, v, 0x08), 0xFF));
        v = _mm256_add_epi32(v, ve);
        _mm256_storeu_si256((__m256i *)(se + k + 1), v);
        const unsigned over = (unsigned)_mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpgt_epi32(v, chunk)));
        if (over) { *kp = k + __builtin_ctz(over); return 1; }
        ve = _mm256_permutevar8x32_epi32(v, seven);
        k += 8;
    }
    *kp = k;
    *ep = (int64_t)se[k] + (k < lim ? gr[k] : 0);
    return 0;
}
__attribute__((noinline)) static int64_t rtop_pack32(const uint8_t *sm, int nc, int vals, int ns, int ng, uint32_t *ob,
                                                     uint32_t *oa, void *oq0, void *oq1, uint32_t *os0,
                                                     uint32_t *os1, uint32_t *og, uint32_t *orow, uint32_t row0,
                                                     int64_t n, int64_t *done, uint32_t *gm) {
#define RT_FORM(NC, SC, NS, NG)                                                                                        \
    return rtop_pack_avx2_t(sm, NC, SC, NS, NG, 0, ob, oa, oq0, oq1, os0, os1, og, orow, row0, n, done, gm)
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
__attribute__((noinline)) static int64_t rtop_pack64(const uint8_t *sm, int nc, int vals, int ns, int ng, uint32_t *ob,
                                                     uint32_t *oa, void *oq0, void *oq1, uint32_t *os0,
                                                     uint32_t *os1, uint32_t *og, uint32_t *orow, uint32_t row0,
                                                     int64_t n, int64_t *done, uint32_t *gm) {
#define RT_FORM64(NC, SC, NS, NG)                                                                                      \
    return rtop_pack_avx2_t(sm, NC, SC, NS, NG, 1, ob, oa, oq0, oq1, os0, os1, og, orow, row0, n, done, gm)
    if (vals < 2) {
        if (nc == 4) { if (ng) RT_FORM64(4, 0, 0, 1); RT_FORM64(4, 0, 0, 0); }
        if (ng) RT_FORM64(2, 0, 0, 1);
        RT_FORM64(2, 0, 0, 0);
    }
    if (nc == 4) {
        if (ns) { if (ng) RT_FORM64(4, 1, 1, 1); RT_FORM64(4, 1, 1, 0); }
        if (ng) RT_FORM64(4, 1, 0, 1);
        RT_FORM64(4, 1, 0, 0);
    }
    if (ns) { if (ng) RT_FORM64(2, 0, 1, 1); RT_FORM64(2, 0, 1, 0); }
    if (ng) RT_FORM64(2, 0, 0, 1);
    RT_FORM64(2, 0, 0, 0);
#undef RT_FORM64
}
#endif
#elif defined(AURA_ARM64)
/* ARM64 NEON backtest kernels: rtop_pack_neon (both 32-bit and 64-bit sizes), rtop_merge4_neon, rtop_run_neon */
#define RT4_B32(p) (uint8_t)(4 * (p)), (uint8_t)(4 * (p) + 1), (uint8_t)(4 * (p) + 2), (uint8_t)(4 * (p) + 3)
#define RT4_U32(a, b, c, d) {RT4_B32(a), RT4_B32(b), RT4_B32(c), RT4_B32(d)}
#define RT4_B64(p) (uint8_t)(8 * (p)), (uint8_t)(8 * (p) + 1), (uint8_t)(8 * (p) + 2), (uint8_t)(8 * (p) + 3),         \
                   (uint8_t)(8 * (p) + 4), (uint8_t)(8 * (p) + 5), (uint8_t)(8 * (p) + 6), (uint8_t)(8 * (p) + 7)
#define RT4_U64(a, b) {RT4_B64(a), RT4_B64(b)}
static const uint8_t RTOP_PERM4_U32[16][16] = {
    RT4_U32(0, 1, 2, 3), RT4_U32(0, 0, 0, 0), RT4_U32(1, 0, 0, 0), RT4_U32(0, 1, 0, 0),
    RT4_U32(2, 0, 0, 0), RT4_U32(0, 2, 0, 0), RT4_U32(1, 2, 0, 0), RT4_U32(0, 1, 2, 0),
    RT4_U32(3, 0, 0, 0), RT4_U32(0, 3, 0, 0), RT4_U32(1, 3, 0, 0), RT4_U32(0, 1, 3, 0),
    RT4_U32(2, 3, 0, 0), RT4_U32(0, 2, 3, 0), RT4_U32(1, 2, 3, 0), RT4_U32(0, 1, 2, 3),
};
static const uint8_t RTOP_PERM4_U64_LO[16][16] = {
    RT4_U64(0, 1), RT4_U64(0, 0), RT4_U64(1, 0), RT4_U64(0, 1),
    RT4_U64(2, 0), RT4_U64(0, 2), RT4_U64(1, 2), RT4_U64(0, 1),
    RT4_U64(3, 0), RT4_U64(0, 3), RT4_U64(1, 3), RT4_U64(0, 1),
    RT4_U64(2, 3), RT4_U64(0, 2), RT4_U64(1, 2), RT4_U64(0, 1),
};
static const uint8_t RTOP_PERM4_U64_HI[16][16] = {
    RT4_U64(2, 3), RT4_U64(0, 0), RT4_U64(0, 0), RT4_U64(0, 0),
    RT4_U64(0, 0), RT4_U64(0, 0), RT4_U64(0, 0), RT4_U64(2, 0),
    RT4_U64(0, 0), RT4_U64(0, 0), RT4_U64(0, 0), RT4_U64(3, 0),
    RT4_U64(0, 0), RT4_U64(3, 0), RT4_U64(3, 0), RT4_U64(2, 3),
};
static const uint32_t RTOP_ROW4[16][4] = {
    {0, 1, 2, 3}, {0, 0, 0, 0}, {1, 0, 0, 0}, {0, 1, 0, 0},
    {2, 0, 0, 0}, {0, 2, 0, 0}, {1, 2, 0, 0}, {0, 1, 2, 0},
    {3, 0, 0, 0}, {0, 3, 0, 0}, {1, 3, 0, 0}, {0, 1, 3, 0},
    {2, 3, 0, 0}, {0, 2, 3, 0}, {1, 2, 3, 0}, {0, 1, 2, 3},
};
#undef RT4_B32
#undef RT4_U32
#undef RT4_B64
#undef RT4_U64

#define RT_NLD(OFF, i) vld1q_u32((const uint32_t *)(sm + (OFF) + 4 * (i)))
#define RT_NLD64(OFF, i) vld1q_u64((const uint64_t *)(sm + (OFF) + 8 * (i)))
static inline __attribute__((always_inline)) int64_t
rtop_pack_neon_t(const uint8_t *sm, const int nc, const int srccmp, const int ns, const int ng, const int w64,
                 uint32_t *restrict ob, uint32_t *restrict oa, void *restrict oq0, void *restrict oq1,
                 uint32_t *restrict os0, uint32_t *restrict os1, uint32_t *restrict og, uint32_t *restrict orow,
                 uint32_t row0, int64_t n, int64_t *done, uint32_t *gm) {
    int64_t k = 0, i = 0;
    uint32_t gc = *gm;
    uint32_t *restrict q0_32 = (uint32_t *)oq0, *restrict q1_32 = (uint32_t *)oq1;
    uint64_t *restrict q0_64 = (uint64_t *)oq0, *restrict q1_64 = (uint64_t *)oq1;
    uint32x4_t base = vdupq_n_u32(row0);
    const uint32x4_t four = vdupq_n_u32(4), zero32 = vdupq_n_u32(0);
    const uint32x4_t w4 = {1u, 2u, 4u, 8u};
    for (; i + 4 <= n; i += 4) {
        const uint32x4_t vb = RT_NLD(RB_OFF_B, i), va = RT_NLD(RB_OFF_A, i);
        uint32x4_t eq = vandq_u32(vceqq_u32(vb, RT_NLD(RB_OFF_B, i - 1)), vceqq_u32(va, RT_NLD(RB_OFF_A, i - 1)));
        uint32x4_t v0_32 = zero32, v1_32 = zero32;
        uint64x2_t v0a = vdupq_n_u64(0), v0b = vdupq_n_u64(0), v1a = vdupq_n_u64(0), v1b = vdupq_n_u64(0);
        if (!w64) { v0_32 = RT_NLD(RB_OFF_Q0, i); v1_32 = RT_NLD(RB_OFF_Q1, i); }
        else { v0a = RT_NLD64(RB_OFF_Q0, i); v0b = RT_NLD64(RB_OFF_Q0, i + 2); v1a = RT_NLD64(RB_OFF_Q1, i); v1b = RT_NLD64(RB_OFF_Q1, i + 2); }
        uint32x4_t s0 = zero32, s1 = zero32;
        if (srccmp || ns) { s0 = RT_NLD(RB_OFF_S0, i); s1 = RT_NLD(RB_OFF_S1, i); }
        if (nc == 4 && srccmp) {
            eq = vandq_u32(eq, vandq_u32(vceqq_u32(s0, RT_NLD(RB_OFF_S0, i - 1)), vceqq_u32(s1, RT_NLD(RB_OFF_S1, i - 1))));
        } else if (nc == 4 && !w64) {
            eq = vandq_u32(eq, vandq_u32(vceqq_u32(v0_32, RT_NLD(RB_OFF_Q0, i - 1)), vceqq_u32(v1_32, RT_NLD(RB_OFF_Q1, i - 1))));
        } else if (nc == 4) {
            const uint64x2_t ea = vandq_u64(vceqq_u64(v0a, RT_NLD64(RB_OFF_Q0, i - 1)), vceqq_u64(v1a, RT_NLD64(RB_OFF_Q1, i - 1)));
            const uint64x2_t eb = vandq_u64(vceqq_u64(v0b, RT_NLD64(RB_OFF_Q0, i + 1)), vceqq_u64(v1b, RT_NLD64(RB_OFF_Q1, i + 1)));
            eq = vandq_u32(eq, vmovn_high_u64(vmovn_u64(ea), eb));
        }
        const unsigned m = (unsigned)vaddvq_u32(vandq_u32(vmvnq_u32(eq), w4));
        const uint8x16_t p32 = vld1q_u8(RTOP_PERM4_U32[m]);
        vst1q_u32(orow + k, vaddq_u32(base, vld1q_u32(RTOP_ROW4[m])));
        vst1q_u32(ob + k, vreinterpretq_u32_u8(vqtbl1q_u8(vreinterpretq_u8_u32(vb), p32)));
        vst1q_u32(oa + k, vreinterpretq_u32_u8(vqtbl1q_u8(vreinterpretq_u8_u32(va), p32)));
        if (!w64) {
            vst1q_u32(q0_32 + k, vreinterpretq_u32_u8(vqtbl1q_u8(vreinterpretq_u8_u32(v0_32), p32)));
            vst1q_u32(q1_32 + k, vreinterpretq_u32_u8(vqtbl1q_u8(vreinterpretq_u8_u32(v1_32), p32)));
        } else {
            const uint8x16_t p64l = vld1q_u8(RTOP_PERM4_U64_LO[m]), p64h = vld1q_u8(RTOP_PERM4_U64_HI[m]);
            const uint8x16x2_t t0 = {{vreinterpretq_u8_u64(v0a), vreinterpretq_u8_u64(v0b)}};
            const uint8x16x2_t t1 = {{vreinterpretq_u8_u64(v1a), vreinterpretq_u8_u64(v1b)}};
            vst1q_u64(q0_64 + k, vreinterpretq_u64_u8(vqtbl2q_u8(t0, p64l)));
            vst1q_u64(q0_64 + k + 2, vreinterpretq_u64_u8(vqtbl2q_u8(t0, p64h)));
            vst1q_u64(q1_64 + k, vreinterpretq_u64_u8(vqtbl2q_u8(t1, p64l)));
            vst1q_u64(q1_64 + k + 2, vreinterpretq_u64_u8(vqtbl2q_u8(t1, p64h)));
        }
        if (ns) {
            vst1q_u32(os0 + k, vreinterpretq_u32_u8(vqtbl1q_u8(vreinterpretq_u8_u32(s0), p32)));
            vst1q_u32(os1 + k, vreinterpretq_u32_u8(vqtbl1q_u8(vreinterpretq_u8_u32(s1), p32)));
        }
        if (ng) {
            uint32_t mw;
            memcpy(&mw, sm + RB_OFF_M + i, 4);
            uint32x4_t mkv = vmovl_u16(vget_low_u16(vmovl_u8(vreinterpret_u8_u32(vdup_n_u32(mw)))));
            mkv = vaddq_u32(mkv, vextq_u32(zero32, mkv, 3));
            mkv = vaddq_u32(mkv, vextq_u32(zero32, mkv, 2));
            const uint32x4_t gv = vaddq_u32(mkv, vdupq_n_u32(gc));
            vst1q_u32(og + k, vreinterpretq_u32_u8(vqtbl1q_u8(vreinterpretq_u8_u32(gv), p32)));
            gc = vgetq_lane_u32(gv, 3);
        }
        k += __builtin_popcount(m);
        base = vaddq_u32(base, four);
    }
    *done = i;
    *gm = gc;
    return k;
}
#undef RT_NLD
#undef RT_NLD64
__attribute__((noinline)) static int64_t rtop_pack_neon(const uint8_t *sm, int nc, int vals, int ns, int ng, int w64,
                                                        uint32_t *ob, uint32_t *oa, void *oq0, void *oq1,
                                                        uint32_t *os0, uint32_t *os1, uint32_t *og, uint32_t *orow,
                                                        uint32_t row0, int64_t n, int64_t *done, uint32_t *gm) {
#define RT_NFORM(NC, SC, NS, NG, W)                                                                                    \
    return rtop_pack_neon_t(sm, NC, SC, NS, NG, W, ob, oa, oq0, oq1, os0, os1, og, orow, row0, n, done, gm)
    if (!w64) {
        if (vals < 2) {
            if (nc == 4) { if (ng) RT_NFORM(4, 0, 0, 1, 0); RT_NFORM(4, 0, 0, 0, 0); }
            if (ng) RT_NFORM(2, 0, 0, 1, 0);
            RT_NFORM(2, 0, 0, 0, 0);
        }
        if (nc == 4) {
            if (ns) { if (ng) RT_NFORM(4, 1, 1, 1, 0); RT_NFORM(4, 1, 1, 0, 0); }
            if (ng) RT_NFORM(4, 1, 0, 1, 0);
            RT_NFORM(4, 1, 0, 0, 0);
        }
        if (ns) { if (ng) RT_NFORM(2, 0, 1, 1, 0); RT_NFORM(2, 0, 1, 0, 0); }
        if (ng) RT_NFORM(2, 0, 0, 1, 0);
        RT_NFORM(2, 0, 0, 0, 0);
    } else {
        if (vals < 2) {
            if (nc == 4) { if (ng) RT_NFORM(4, 0, 0, 1, 1); RT_NFORM(4, 0, 0, 0, 1); }
            if (ng) RT_NFORM(2, 0, 0, 1, 1);
            RT_NFORM(2, 0, 0, 0, 1);
        }
        if (nc == 4) {
            if (ns) { if (ng) RT_NFORM(4, 1, 1, 1, 1); RT_NFORM(4, 1, 1, 0, 1); }
            if (ng) RT_NFORM(4, 1, 0, 1, 1);
            RT_NFORM(4, 1, 0, 0, 1);
        }
        if (ns) { if (ng) RT_NFORM(2, 0, 1, 1, 1); RT_NFORM(2, 0, 1, 0, 1); }
        if (ng) RT_NFORM(2, 0, 0, 1, 1);
        RT_NFORM(2, 0, 0, 0, 1);
    }
#undef RT_NFORM
}
#define RT_NRANK(A, N, T, LE, OUT)                                                                                     \
    do {                                                                                                               \
        int64_t lo_ = 0;                                                                                               \
        for (int64_t len_ = (N); len_ > 1;) {                                                                          \
            const int64_t half_ = len_ >> 1;                                                                           \
            lo_ += ((LE) ? (A)[lo_ + half_ - 1] <= (T) : (A)[lo_ + half_ - 1] < (T)) ? half_ : 0;                      \
            len_ -= half_;                                                                                             \
        }                                                                                                              \
        (OUT) = lo_ + ((LE) ? (A)[lo_] <= (T) : (A)[lo_] < (T));                                                       \
    } while (0)
static int64_t rtop_merge4_neon(const int64_t *tm, int64_t mm, const int64_t *ta, int64_t cap, const uint32_t *se,
                                uint32_t se_base, uint32_t *so, int64_t *lx) {
    if (mm < 32) return 0;
    const int64_t lim = cap - 3 * (mm - 3 * (mm >> 2));
    if (lim < 8) return 0;
    int64_t x[5];
    RT_NRANK(ta, lim, tm[mm - 1], 0, x[4]);
    if (x[4] >= lim) {
        RT_NRANK(tm, mm, ta[lim - 1], 1, mm);
        if (mm < 32) return 0;
        RT_NRANK(ta, lim, tm[mm - 1], 0, x[4]);
    }
    const int64_t q = mm >> 2, m3 = 3 * q;
    for (int k = 1; k < 4; k++) RT_NRANK(ta, lim, tm[k * q - 1], 0, x[k]);
    x[0] = 0;
    if (x[4] >= lim || x[1] >= lim || x[2] >= lim || x[3] >= lim || x[4] > 2 * mm) return 0;
    for (int k = 0; k <= 4; k++) lx[k] = x[k];
    int64_t x0 = 0, x1 = x[1], x2 = x[2], x3 = x[3];
    int bad = 0;
#define RT_NLANE(X, K, J)                                                                                              \
    do {                                                                                                               \
        const int64x2_t t_ = vdupq_n_s64(tm[J]);                                                                       \
        const uint32x4_t e_ = vdupq_n_u32(se[J] - se_base);                                                            \
        vst1q_u32(so + (X) + 4 * (K), e_);                                                                             \
        int64_t c_ = -vaddvq_s64(vaddq_s64(vreinterpretq_s64_u64(vcgtq_s64(t_, vld1q_s64(ta + (X)))),                  \
                                           vreinterpretq_s64_u64(vcgtq_s64(t_, vld1q_s64(ta + (X) + 2)))));            \
        while (__builtin_expect(c_ == 4, 0)) {                                                                         \
            if ((X) + 4 > lim) { bad = 1; break; }                                                                     \
            (X) += 4;                                                                                                  \
            vst1q_u32(so + (X) + 4 * (K), e_);                                                                         \
            c_ = -vaddvq_s64(vaddq_s64(vreinterpretq_s64_u64(vcgtq_s64(t_, vld1q_s64(ta + (X)))),                      \
                                       vreinterpretq_s64_u64(vcgtq_s64(t_, vld1q_s64(ta + (X) + 2)))));                \
        }                                                                                                              \
        (X) += c_ & 3;                                                                                                 \
    } while (0)
    for (int64_t j = 0; j < q; j++) {
        RT_NLANE(x0, 0, j);
        RT_NLANE(x1, 1, q + j);
        RT_NLANE(x2, 2, 2 * q + j);
        RT_NLANE(x3, 3, m3 + j);
    }
    for (int64_t j = m3 + q; j < mm; j++) RT_NLANE(x3, 3, j);
#undef RT_NLANE
    return !bad && x0 == x[1] && x1 == x[2] && x2 == x[3] && x3 == x[4] ? mm : 0;
}
#undef RT_NRANK
/* ARM64 NEON message-ends prefix sum (4 messages/step, ve stays 100% in V-reg) */
static int rtop_run_neon(const int64_t *gr, int64_t lim, uint32_t *se, int64_t *kp, int64_t *ep) {
    int64_t k = *kp, e = *ep;
    if (lim < 1 || e > RB_CHUNK) return 0;
    se[1] = (uint32_t)e;
    k = 1;
    const uint32x4_t cap1 = vdupq_n_u32(RB_CHUNK + 1), chunk = vdupq_n_u32(RB_CHUNK), zero = vdupq_n_u32(0);
    const uint32x4_t w4 = {1u, 2u, 4u, 8u};
    uint32x4_t ve = vdupq_n_u32((uint32_t)e);
    while (k + 4 <= lim) {
        const uint32x4_t raw = vmovn_high_u64(vmovn_u64(vld1q_u64((const uint64_t *)(gr + k))),
                                              vld1q_u64((const uint64_t *)(gr + k + 2)));
        uint32x4_t v = vminq_u32(raw, cap1);
        v = vaddq_u32(v, vextq_u32(zero, v, 3));
        v = vaddq_u32(v, vextq_u32(zero, v, 2));
        v = vaddq_u32(v, ve);
        vst1q_u32(se + k + 1, v);
        const uint32x4_t over = vcgtq_u32(v, chunk);
        if (__builtin_expect(vmaxvq_u32(over) != 0, 0)) {
            const unsigned m = (unsigned)vaddvq_u32(vandq_u32(over, w4));
            *kp = k + __builtin_ctz(m);
            return 1;
        }
        ve = vdupq_laneq_u32(v, 3);
        k += 4;
    }
    *kp = k;
    *ep = (int64_t)se[k] + (k < lim ? gr[k] : 0);
    return 0;
}
#endif

/* The message of every row of rows [r0, e) of a block into sg[0 .. e - r0) (aura_replay_book_changes with the message
   of each row). Compiled in both passes on x86-64 (AVX2 stores 8 entries); ARM64 uses NEON vst1q_u32 when ISA_NEON. */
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
#if defined(AURA_ARM64)
static void rtop_groups_neon(uint32_t *sg, const int64_t *gr, int64_t r0, int64_t e, int64_t last, int64_t *grp,
                             int64_t *gend) {
    const int64_t n = e - r0;
    int64_t g = *grp, ge = *gend;
    while (ge <= r0 && g < last) ge += gr[++g];
    int64_t end = ge - r0;
    uint32_t *pa = sg;
    uint32x4_t v = vdupq_n_u32((uint32_t)g);
    const uint32x4_t one = vdupq_n_u32(1);
    for (;;) {
        vst1q_u32(pa, v); vst1q_u32(pa + 4, v);
        vst1q_u32(pa + 8, v); vst1q_u32(pa + 12, v);
        if (end >= n || g >= last) {
            for (uint32_t *p = pa + 16; p < sg + n; p += 8) { vst1q_u32(p, v); vst1q_u32(p + 4, v); }
            break;
        }
        uint32_t *pe = sg + end, *p2 = pe - 16;
        __asm__("" : "+r"(p2));
        p2 = p2 > pa ? p2 : pa;
        vst1q_u32(p2, v); vst1q_u32(p2 + 4, v);
        vst1q_u32(p2 + 8, v); vst1q_u32(p2 + 12, v);
        if (__builtin_expect(pe - pa > 32, 0))
            for (uint32_t *p = pa + 16; p < pe - 16; p += 8) { vst1q_u32(p, v); vst1q_u32(p + 4, v); }
        pa = pe;
        end += gr[++g];
        v = vaddq_u32(v, one);
    }
    *grp = g;
    *gend = end + r0;
}
#endif
static void rtop_groups(uint32_t *sg, const int64_t *gr, int64_t r0, int64_t e, int64_t last, int64_t *grp,
                        int64_t *gend) {
#if defined(AURA_ARM64)
    if (isa() == ISA_NEON) { rtop_groups_neon(sg, gr, r0, e, last, grp, gend); return; }
#endif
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

/* The depth-1 view on the replay arrays: the rows applied a strip at a time with the best after every row, and each
   message's view taken from its last row (or from the book itself for a message with no rows, and after the
   clears of a snapshot message). A strip ends early at a message with clears (cm/cend cached across strips: O(n_parent)).
   When v->as_float, emits double prices directly from J->tab_f64 and converts quantities per strip in L1 via
   book_f64_from_i64, eliminating the second full-output pass. */
#define RA_STRIP 2048 /* the strip length of the reader (rows): the per-row outputs of a strip stay in L1 */
static void book_view1_arrays(BookJob *J, RArr *A) {
    const DepthSink *v = J->view;
    const int as_float = v->as_float != 0;
    const int use_neon = isa() == ISA_NEON;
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
                book_f64_from_i64_isa(tbq, batch_n, J->qty_scale, bq_f + batch_m0, use_neon);                          \
                book_f64_from_i64_isa(taq, batch_n, J->qty_scale, aq_f + batch_m0, use_neon);                          \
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
        book_f64_from_i64_isa(tbq, batch_n, J->qty_scale, bq_f + batch_m0, use_neon);
        book_f64_from_i64_isa(taq, batch_n, J->qty_scale, aq_f + batch_m0, use_neon);
    }
#undef BV1_EMIT
}

/* The block's replay arrays into the read's result (aura_file_read_replay): one allocation per block, the sizes and
   the starting book (J->bk) in 32 bits when every one of them fits (row width already computed in pass 1: J->row_hi) */
static int book_replay_out(BookJob *J) {
    const LevelLayout *L = J->L;
    const int64_t T = L->T, R = J->n_child, nb = L->cnt[0];
    const int64_t *sz = J->sout[0] ? J->sout[0] : J->sres[0];
    uint64_t hi = J->row_hi[0];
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
        uint64_t hi = J->row_hi[sc];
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
    /* Copy the contiguous starting books BEFORE spreading J->val to BOOK_SLOTS stride-4 */
    if (T > 0) {
        if (J->view || J->rep) memcpy(J->bk, J->val, sizeof(int64_t) * (size_t)T);
        if (J->rep && J->rep->nv > 1) {
            for (int j = 0; j < J->rep->nv; j++)
                memcpy(J->vstart + (int64_t)j * T, J->val + BOOK_SLOTS * (int64_t)J->rep->vsc[j] * T,
                       sizeof(int64_t) * (size_t)T);
        }
    }
    /* each level's slots of each state column side by side (pass 1 reads two of them for every row) */
    for (int sc = 0; sc < J->S; sc++) {
        int64_t *v = J->val + BOOK_SLOTS * sc * T;
        for (int64_t n = T - 1; n >= 0; n--) { /* in place, top down */
            const int64_t c = v[n];
            v[BOOK_SLOTS * n] = c; v[BOOK_SLOTS * n + 1] = 0; v[BOOK_SLOTS * n + 2] = 0; v[BOOK_SLOTS * n + 3] = 0;
        }
    }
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
        uint64_t hi = J->row_hi[0];
        for (int64_t n = 0; n < T; n++) hi |= (uint64_t)J->bk[n];
        const int fits = (hi >> 32) == 0;
        A.vw = fits ? 32 : 64;
        A.size = fits ? (const void *)s32 : (const void *)sz;
        if (fits) {
            for (int64_t k = 0; k < J->n_child; k++) s32[k] = (uint32_t)sz[k];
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
    const __m256i iota = _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7);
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
            const __m256i live_ = _mm256_cmpgt_epi32(_mm256_set1_epi32(rem_), iota);                                   \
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
                const __m256i live_ = _mm256_cmpgt_epi32(_mm256_set1_epi32((int)(c_ - j_)), iota);                     \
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
    const uint32x4_t iota0 = {0u, 1u, 2u, 3u}, iota1 = {4u, 5u, 6u, 7u};
    const uint32x4_t vcnt0 = vdupq_n_u32(cnt0);
    const uint32x4_t vlim0 = vdupq_n_u32(cnt0);
    const uint32x4_t vlim1 = vdupq_n_u32(cnt1);
    uint32x4_t vbad = vdupq_n_u32(0);
    uint32_t l0 = 0, l1 = cnt0;
    int64_t pos = 0;
#define BF_PUT8_NEON(P, V0, V1)                                                                                        \
    do {                                                                                                               \
        if (!wide) vst1q_u16(o16 + (P), vcombine_u16(vmovn_u32(V0), vmovn_u32(V1)));                                   \
        else { vst1q_u32(o32 + (P), (V0)); vst1q_u32(o32 + (P) + 4, (V1)); }                                           \
    } while (0)
#define BF_RUN_NEON(LEAD, C, IS_ASK)                                                                                   \
    do {                                                                                                               \
        const int64_t c_ = (C);                                                                                        \
        const uint32_t d_ = (LEAD) - 1u - e[pos], f_ = d_ + e[pos + 1];                                                \
        const uint32x4_t vd_ = vdupq_n_u32(d_);                                                                        \
        const uint32x4_t vlim_ = (IS_ASK) ? vlim1 : vlim0;                                                             \
        {                                                                                                              \
            const uint32x4_t v0_ = vaddq_u32(vld1q_u32(e + pos + 1), vd_);                                             \
            const uint32x4_t v1_ = vaddq_u32(vld1q_u32(e + pos + 5), vd_);                                             \
            const uint32x4_t u0_ = (IS_ASK) ? vsubq_u32(v0_, vcnt0) : v0_;                                             \
            const uint32x4_t u1_ = (IS_ASK) ? vsubq_u32(v1_, vcnt0) : v1_;                                             \
            const uint32x4_t vc_ = vdupq_n_u32((uint32_t)(c_ < 8 ? c_ : 8));                                           \
            vbad = vorrq_u32(vbad, vandq_u32(vcgeq_u32(u0_, vlim_), vcgtq_u32(vc_, iota0)));                           \
            vbad = vorrq_u32(vbad, vandq_u32(vcgeq_u32(u1_, vlim_), vcgtq_u32(vc_, iota1)));                           \
            BF_PUT8_NEON(pos, v0_, v1_);                                                                               \
        }                                                                                                              \
        if (__builtin_expect(c_ > 8, 0)) {                                                                             \
            int64_t j_ = 8;                                                                                            \
            for (; j_ + 8 <= c_; j_ += 8) {                                                                            \
                const uint32x4_t v0_ = vaddq_u32(vld1q_u32(e + pos + j_ + 1), vd_);                                    \
                const uint32x4_t v1_ = vaddq_u32(vld1q_u32(e + pos + j_ + 5), vd_);                                    \
                const uint32x4_t u0_ = (IS_ASK) ? vsubq_u32(v0_, vcnt0) : v0_;                                         \
                const uint32x4_t u1_ = (IS_ASK) ? vsubq_u32(v1_, vcnt0) : v1_;                                         \
                vbad = vorrq_u32(vbad, vorrq_u32(vcgeq_u32(u0_, vlim_), vcgeq_u32(u1_, vlim_)));                       \
                BF_PUT8_NEON(pos + j_, v0_, v1_);                                                                      \
            }                                                                                                          \
            if (j_ < c_) {                                                                                             \
                const uint32x4_t v0_ = vaddq_u32(vld1q_u32(e + pos + j_ + 1), vd_);                                    \
                const uint32x4_t v1_ = vaddq_u32(vld1q_u32(e + pos + j_ + 5), vd_);                                    \
                const uint32x4_t u0_ = (IS_ASK) ? vsubq_u32(v0_, vcnt0) : v0_;                                         \
                const uint32x4_t u1_ = (IS_ASK) ? vsubq_u32(v1_, vcnt0) : v1_;                                         \
                const uint32x4_t vc_ = vdupq_n_u32((uint32_t)(c_ - j_));                                               \
                vbad = vorrq_u32(vbad, vandq_u32(vcgeq_u32(u0_, vlim_), vcgtq_u32(vc_, iota0)));                       \
                vbad = vorrq_u32(vbad, vandq_u32(vcgeq_u32(u1_, vlim_), vcgtq_u32(vc_, iota1)));                       \
                BF_PUT8_NEON(pos + j_, v0_, v1_);                                                                      \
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
#undef BF_PUT8_NEON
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
            /* Unconditional 8-row fast path (zero branch on c0 in 0..8; next run overwrites spill) */
            for (int j = 0; j < 8; j++) {
                const uint32_t v = d + e[pos + j + 1];
                bad |= (uint32_t)((j < c0) & (v >= cnt0));
                if (!wide) o16[pos + j] = (uint16_t)v;
                else o32[pos + j] = v;
            }
            if (__builtin_expect(c0 > 8, 0)) {
                for (int64_t j = 8; j < c0; j++) {
                    const uint32_t v = d + e[pos + j + 1];
                    bad |= (uint32_t)(v >= cnt0);
                    if (!wide) o16[pos + j] = (uint16_t)v;
                    else o32[pos + j] = v;
                }
            }
            l0 = book_fused_sel(l0, c0, f);
            pos += c0;
        }
        {
            const uint32_t d = l1 - 1u - e[pos], f = d + e[pos + 1];
            for (int j = 0; j < 8; j++) {
                const uint32_t v = d + e[pos + j + 1];
                bad |= (uint32_t)((j < c1) & (v - cnt0 >= cnt1));
                if (!wide) o16[pos + j] = (uint16_t)v;
                else o32[pos + j] = v;
            }
            if (__builtin_expect(c1 > 8, 0)) {
                for (int64_t j = 8; j < c1; j++) {
                    const uint32_t v = d + e[pos + j + 1];
                    bad |= (uint32_t)(v - cnt0 >= cnt1);
                    if (!wide) o16[pos + j] = (uint16_t)v;
                    else o32[pos + j] = v;
                }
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
