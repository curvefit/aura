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

/* The starting book (7.4): one lane of T values per state column, into the current values of the replay arrays
   (the previous values start at 0). load == 0 steps over the lanes. -1: damaged, -2: no memory. */
static int book_seed(BufR *r, WorkerScratch *ws, const LevelLayout *L, int S, int load) {
    if (!load) {
        for (int sc = 0; sc < S; sc++) if (skip_lane(r) < 0) return -1;
        return 0;
    }
    const int64_t T = L->T;
    int64_t need = 2 * (int64_t)S * (T ? T : 1);
    if (ws->bk_cap < need) {
        int64_t *nb = (int64_t *)realloc(ws->bk_val, sizeof(int64_t) * (size_t)need);
        if (!nb) return -2;
        ws->bk_val = nb;
        ws->bk_cap = need;
    }
    for (int sc = 0; sc < S; sc++) {
        int64_t *cur = ws->bk_val + 2 * sc * T;
        if (dec_lane_int(r, cur, NULL, 0, NULL, 1, T, NULL) < 0) return -1;
        memset(cur + T, 0, sizeof(int64_t) * (size_t)T);
    }
    return 0;
}

/* Validation of a block's level numbers, once (R6): every row's number lies in its group's range. Then they are
   narrowed to the block's index width (16 bits when the table has at most 65,536 levels, else 32) for the replay,
   in the replay's own numbering: group 0 (the bids, whose best is their highest price) is mirrored, j ->
   cnt[0] - 1 - j, so that on both sides of a book the best level is the lowest number of the side's range and
   "better" points the same way; the other groups keep their numbers. Every loop after this one indexes the arrays
   without a bounds test. */
static int book_lvl_check(int ng, const LevelLayout *L, const int64_t *lvl, int64_t *const *gc, int64_t n_parent,
                          uint8_t *grp, void *idx) {
    /* the group of every row, 8 bytes per run whatever its length (the next run overwrites the spill), so the check
       below is one loop over the rows with no branch per run */
    int64_t pos = 0;
    for (int64_t m = 0; m < n_parent; m++)
        for (int g = 0; g < ng; g++) {
            const int64_t cnt = gc[g][m];
            uint64_t v = 0x0101010101010101ULL * (uint64_t)g;
            memcpy(grp + pos, &v, 8);
            if (__builtin_expect(cnt > 8, 0)) memset(grp + pos + 8, g, (size_t)(cnt - 8));
            pos += cnt;
        }
    int64_t off[AURA_MAX_GROUPS] = {0};
    uint64_t lim[AURA_MAX_GROUPS] = {0};
    for (int g = 0; g < ng; g++) { off[g] = L->off[g]; lim[g] = (uint64_t)L->cnt[g]; }
    uint64_t bad = 0;
    if (ng == 2) { /* a book's two sides: selects, which vectorize */
        const int64_t o1 = off[1];
        const uint64_t l0 = lim[0], l1 = lim[1];
        for (int64_t k = 0; k < pos; k++) {
            const int g1 = grp[k] != 0;
            bad |= (uint64_t)((uint64_t)(lvl[k] - (g1 ? o1 : 0)) >= (g1 ? l1 : l0));
        }
    } else {
        for (int64_t k = 0; k < pos; k++) {
            const int g = grp[k];
            bad |= (uint64_t)((uint64_t)(lvl[k] - off[g]) >= lim[g]);
        }
    }
    if (bad) return -1;
    if (!idx) return 0; /* no replay: the numbers serve the prices only */
    const int64_t end0 = L->cnt[0], top0 = end0 - 1;
    if (L->wide) {
        uint32_t *o = (uint32_t *)idx;
        for (int64_t k = 0; k < pos; k++) o[k] = (uint32_t)(lvl[k] < end0 ? top0 - lvl[k] : lvl[k]);
    } else {
        uint16_t *o = (uint16_t *)idx;
        for (int64_t k = 0; k < pos; k++) o[k] = (uint16_t)(lvl[k] < end0 ? top0 - lvl[k] : lvl[k]);
    }
    return 0;
}

/* The starting book in the replay's numbering: group 0 of every state column's current values mirrored in place */
static void book_seed_mirror(int64_t *val, int S, const LevelLayout *L) {
    const int64_t T = L->T, end0 = L->cnt[0];
    for (int sc = 0; sc < S; sc++) {
        int64_t *c = val + 2 * sc * T;
        for (int64_t a = 0, b = end0 - 1; a < b; a++, b--) { int64_t t = c[a]; c[a] = c[b]; c[b] = t; }
    }
}

/* A price read: one table lookup per row, on validated level numbers */
static void book_prices(const int64_t *tab, const int64_t *lvl, int64_t n, int64_t *px) {
    for (int64_t k = 0; k < n; k++) px[k] = tab[lvl[k]];
}

/* ---- Replay (7.6) ---------------------------------------------------------------------------------------- */
#ifndef AURA_VARIANT /* types and data: once, in the baseline pass (see csrc/aura.c) */
typedef struct {
    const LevelLayout *L;
    const int64_t     *tab;
    const void        *idx;     /* the rows' level numbers in the replay's numbering (book_lvl_check), 16 or 32 bits */
    int64_t            n_parent;
    int64_t *const    *gc;
    int                ng, S;
    const int64_t     *snap;    /* the parent rows' snapshot flags, NULL when the block has no snapshot message */
    int64_t           *sres[MAX_STATE_COLS]; /* items; NULL: column sc > 0 not wanted (column 0 always runs) */
    const uint8_t     *sspc[MAX_STATE_COLS];
    int64_t           *sout[MAX_STATE_COLS]; /* values per row, or NULL (they are then written over sres) */
    int64_t           *val;     /* ws->bk_val: current and previous values per state column (mirrored group 0) */
    uint32_t          *stamp;   /* T stamps, when snap */
    uint32_t          *rest;    /* when snap: a list holding every resting level (and some that no longer rest) */
    uint8_t           *inrest;  /* T flags: the level is in that list */
    const DepthSink   *view;    /* the depth view, or NULL */
    int64_t            p_row0;
} BookJob;
#endif

/* The walk of the array from a level number to the next one that rests (current value of the first state column
   above 0), toward worse levels: in the replay's numbering that is upward on every side (end if none, also when k
   is end already). In the AVX2 pass four levels at a time, and sixteen across a long run of empty levels. */
static inline int64_t book_rest_above(const int64_t *cur, int64_t k, int64_t end) {
#if defined(AURA_X86) && defined(AURA_VARIANT)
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
#else
    do k++; while (k < end && cur[k] <= 0);
    return k < end ? k : end;
#endif
}

#define BOOK_IDX(idx, wide, k) ((wide) ? (int64_t)((const uint32_t *)(idx))[k] : (int64_t)((const uint16_t *)(idx))[k])

/* Rows [i0, i1) of one state column: the transitions of 7.6 as selects (the kinds are mixed row by row, so a
   branch would mispredict), plain stores into the arrays; a level listed twice is still right, since the core
   commits stores in order. Column 0 with `track` keeps the best level of each side: the lowest resting number of
   group 0's range [0, end0) and of group 1's [off1, end1). There is no branch on the side: the side is the range a
   level number lies in, and a level that rests lowers its side's best by a select; the one branch is the rare
   "this update empties a tracked best", which walks the array upward. With `stamps` the level is stamped and, when
   it rests and is not in the list of resting levels yet, appended to it (without a branch). */
static inline __attribute__((always_inline)) void
book_rows(const void *idx, const int wide, int64_t i0, int64_t i1, int64_t *rr, const uint8_t *cc, int64_t *cur,
          int64_t *prv, int64_t *oo, const int track, const int stamps, int64_t *best0, int64_t *best1, int64_t end0,
          int64_t off1, int64_t end1, uint32_t *stamp, uint32_t tag, uint32_t *rest, uint8_t *inrest,
          int64_t *nrest) {
    int64_t *out = oo ? oo : rr;
    int64_t b0 = track ? *best0 : 0, b1 = track ? *best1 : 0, nr = stamps ? *nrest : 0;
    for (int64_t i = i0; i < i1; i++) {
        int64_t n = BOOK_IDX(idx, wide, i);
        uint8_t spc = cc[i];
        int64_t c = cur[n], p = prv[n];
        int64_t nv = wadd(c, rr[i]);
        nv = spc == 1 ? 0 : nv;
        nv = spc == 2 ? p : nv;
        nv = spc == 3 ? c : nv;
        prv[n] = spc == 3 ? p : c;
        cur[n] = nv;
        out[i] = nv;
        if (stamps) {
            stamp[n] = tag;
            const int r = nv > 0;
            rest[nr] = (uint32_t)n;
            nr += r & !inrest[n];
            inrest[n] |= (uint8_t)r;
        }
        if (track) {
            const int rest = nv > 0;
            b0 = (rest & (n < b0)) ? n : b0;                 /* b0 <= end0 <= any number of group 1 */
            b1 = (rest & (n >= off1) & (n < b1)) ? n : b1;
            if (__builtin_expect((!rest) & ((n == b0) | (n == b1)), 0)) {
                if (n == b0 && n < end0) b0 = book_rest_above(cur, b0, end0);
                if (n == b1 && n < end1) b1 = book_rest_above(cur, b1, end1);
            }
        }
    }
    if (track) { *best0 = b0; *best1 = b1; }
    if (stamps) *nrest = nr;
}

/* The depth view of one message (7.8), as whole numbers: the k best levels of each side, walked from its best level
   number over the array (cost: the depth and the empty levels crossed in the block's own table). Group 0's
   numbers are mirrored, so its price is tab[end0 - 1 - k]. */
static inline void book_view(const BookJob *J, const int64_t *cur, int64_t best0, int64_t best1, int64_t end0,
                             int64_t end1, int64_t m) {
    const DepthSink *v = J->view;
    const int32_t dk = v->depth_k, dcap = dk <= 64 ? dk : 64;
    const int64_t base = (J->p_row0 + m) * dk;
    int64_t *bp = (int64_t *)v->bid_px + base, *bq = (int64_t *)v->bid_qty + base;
    int64_t *ap = (int64_t *)v->ask_px + base, *aq = (int64_t *)v->ask_qty + base;
    const int64_t *tab0 = J->tab + end0 - 1; /* tab0[-k]: the price of mirrored level k of group 0 */
    int64_t k = best0;
    int32_t d = 0;
    for (; d < dcap && k < end0; d++) {
        bp[d] = tab0[-k];
        bq[d] = cur[k];
        if (d + 1 < dcap) k = book_rest_above(cur, k, end0);
    }
    for (; d < dcap; d++) { bp[d] = INT64_MIN; bq[d] = 0; }
    k = best1;
    for (d = 0; d < dcap && k < end1; d++) {
        ap[d] = J->tab[k];
        aq[d] = cur[k];
        if (d + 1 < dcap) k = book_rest_above(cur, k, end1);
    }
    for (; d < dcap; d++) { ap[d] = INT64_MIN; aq[d] = 0; }
}

static inline __attribute__((always_inline)) void book_replay_t(BookJob *J, const int wide) {
    const LevelLayout *L = J->L;
    const int64_t T = L->T;
    const int ng = J->ng;
    const int64_t end0 = L->cnt[0];
    const int64_t off1 = ng >= 2 ? L->off[1] : end0, end1 = ng >= 2 ? L->off[1] + L->cnt[1] : end0;
    int64_t *cur0 = J->val, *prv0 = J->val + T;
    int64_t n_child = 0;
    for (int g = 0; g < ng; g++)
        for (int64_t m = 0; m < J->n_parent; m++) n_child += J->gc[g][m];
    if (!J->snap && !J->view) {
        /* no snapshot and no view: the state columns are independent, one pass over the rows each */
        for (int sc = 0; sc < J->S; sc++) {
            if (!J->sres[sc]) continue;
            int64_t *cur = J->val + 2 * sc * T;
            book_rows(J->idx, wide, 0, n_child, J->sres[sc], J->sspc[sc], cur, cur + T, J->sout[sc], 0, 0, NULL, NULL,
                      0, 0, 0, NULL, 0, NULL, NULL, NULL);
        }
        return;
    }
    /* Message by message: the best level of each side after every message (a view), and the clearing of a snapshot
       (7.7). The best levels are known at every message boundary, so a check of a batch of messages against them
       can go in front of this loop. */
    int64_t best0 = cur0[0] > 0 ? 0 : book_rest_above(cur0, 0, end0);
    int64_t best1 = off1 < end1 && cur0[off1] > 0 ? off1 : book_rest_above(cur0, off1, end1);
    if (end0 == 0) best0 = 0;
    int64_t nrest = 0;
    if (J->snap) {
        memset(J->stamp, 0, sizeof(uint32_t) * (size_t)(T ? T : 1));
        for (int64_t n = 0; n < T; n++) {
            J->inrest[n] = cur0[n] > 0;
            if (cur0[n] > 0) J->rest[nrest++] = (uint32_t)n;
        }
    }
    const int track = J->view != NULL;
    int64_t pos = 0;
    for (int64_t m = 0; m < J->n_parent; m++) {
        int64_t cm = 0;
        for (int g = 0; g < ng; g++) cm += J->gc[g][m];
        const uint32_t tag = (uint32_t)(m + 1); /* a block has at most 2^24 messages */
        if (J->snap)
            book_rows(J->idx, wide, pos, pos + cm, J->sres[0], J->sspc[0], cur0, prv0, J->sout[0], track, 1, &best0,
                      &best1, end0, off1, end1, J->stamp, tag, J->rest, J->inrest, &nrest);
        else
            book_rows(J->idx, wide, pos, pos + cm, J->sres[0], J->sspc[0], cur0, prv0, J->sout[0], 1, 0, &best0,
                      &best1, end0, off1, end1, NULL, 0, NULL, NULL, NULL);
        if (J->snap) {
            for (int sc = 1; sc < J->S; sc++) {
                if (!J->sres[sc]) continue;
                int64_t *cur = J->val + 2 * sc * T;
                book_rows(J->idx, wide, pos, pos + cm, J->sres[sc], J->sspc[sc], cur, cur + T, J->sout[sc], 0, 0, NULL,
                          NULL, 0, 0, 0, NULL, 0, NULL, NULL, NULL);
            }
            if (J->snap[m] != 0) {
                /* the levels that rest and that this message did not list are cleared, in every state column; the
                   list keeps the ones that still rest (its cost follows the book's size, not the table's) */
                int64_t keep = 0;
                for (int64_t j = 0; j < nrest; j++) {
                    const uint32_t n = J->rest[j];
                    if (cur0[n] > 0 && J->stamp[n] == tag) { J->rest[keep++] = n; continue; }
                    if (cur0[n] > 0)
                        for (int sc = 0; sc < J->S; sc++) {
                            if (sc > 0 && !J->sres[sc]) continue;
                            int64_t *cur = J->val + 2 * sc * T;
                            cur[T + n] = cur[n];
                            cur[n] = 0;
                        }
                    J->inrest[n] = 0;
                }
                nrest = keep;
                if (best0 < end0 && cur0[best0] <= 0) best0 = book_rest_above(cur0, best0, end0);
                if (best1 < end1 && cur0[best1] <= 0) best1 = book_rest_above(cur0, best1, end1);
            }
        }
        if (J->view) book_view(J, cur0, best0, best1, end0, end1, m);
        pos += cm;
    }
    if (!J->snap) /* with a view only: the other state columns, one pass each */
        for (int sc = 1; sc < J->S; sc++) {
            if (!J->sres[sc]) continue;
            int64_t *cur = J->val + 2 * sc * T;
            book_rows(J->idx, wide, 0, n_child, J->sres[sc], J->sspc[sc], cur, cur + T, J->sout[sc], 0, 0, NULL, NULL,
                      0, 0, 0, NULL, 0, NULL, NULL, NULL);
        }
}

static void book_replay(BookJob *J) {
    book_seed_mirror(J->val, J->S, J->L);
    if (J->L->wide) book_replay_t(J, 1);
    else book_replay_t(J, 0);
}

/* The depth view's doubles (7.8), a column at a time after the replay: prices over 10^scale of the LADDER column
   (NaN for a missing level), quantities over 10^scale of the first STATE column; the division gives the exact
   double, in place of the whole numbers the replay wrote */
static void book_view_f64(const DepthSink *v, int64_t m0, int64_t nm, double p10_px, double p10_qt) {
    const int64_t a = m0 * v->depth_k, b = (m0 + nm) * v->depth_k;
    void *cols[4] = {v->bid_px, v->bid_qty, v->ask_px, v->ask_qty};
    for (int c = 0; c < 4; c++) {
        uint8_t *x = (uint8_t *)cols[c];
        const int is_px = (c & 1) == 0;
        const double d = is_px ? p10_px : p10_qt;
        for (int64_t k = a; k < b; k++) {
            int64_t t;
            memcpy(&t, x + 8 * k, 8);
            double y = (is_px && t == INT64_MIN) ? NAN : (double)t / d;
            memcpy(x + 8 * k, &y, 8);
        }
    }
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

/* book_lvl_lead_t compiled for each variant (lead_run8 is a constant there, so it inlines) */
#if defined(AURA_X86) && !defined(AURA_VARIANT) /* hand-written kernels: once, in the baseline pass */
static AURA_TGT_AVX2 void book_lvl_lead_avx2(const AuraSchema *s, const LevelLayout *L, const int64_t *res,
                                             int64_t *lvl, int64_t *const *gc, int64_t n_parent, int64_t n_child) {
    book_lvl_lead_t(s, L, res, lvl, gc, n_parent, n_child, lead_run8_avx2);
}
#endif
static void book_lvl_lead(const AuraSchema *s, const LevelLayout *L, const int64_t *res, int64_t *lvl,
                          int64_t *const *gc, int64_t n_parent, int64_t n_child) {
#if defined(AURA_X86)
    if (isa() >= ISA_AVX2) { book_lvl_lead_avx2(s, L, res, lvl, gc, n_parent, n_child); return; }
#endif
    book_lvl_lead_t(s, L, res, lvl, gc, n_parent, n_child, lead_run8_scalar);
}
