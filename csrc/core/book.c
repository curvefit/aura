/* book.c: order books by price level number, the writer's and the planner's side (docs/SPEC.md section 7): the
   level table of a block (the sorted distinct prices its rows and its starting book use, per group), the level
   numbers of its rows, their two codings (mode 2: against the lead level and the row before; mode 3: against the
   group's previous run), the state items (delta, undo, same, wipe) replayed in arrays indexed by level number, and
   the writer's book between blocks. Nothing here keeps a window in ticks; the only hashing is the writer's set of
   a block's distinct prices (book_levels), which the reader never needs.
   May call: util, lane_encode.
   Included once by the unity file csrc/aura.c (the decode side is book_replay.c). */

/* The direction of group g (7.3): -1 when its prices fall along a message's rows (bids), +1 when they rise */
static inline int book_dir(const AuraSchema *s, int g) {
    int dir = s->group_dirs[g];
    return dir ? dir : ((g == 0 && s->num_groups >= 2) ? -1 : 1);
}

/* The level number a group's lead starts from in every block (7.4): the best end of its range, where the first
   row of a message usually is (the highest level number for a falling group, the lowest for a rising one) */
static inline int64_t book_lead0(const LevelLayout *L, int g, int dir) {
    return dir < 0 ? L->off[g] + L->cnt[g] - 1 : L->off[g];
}

static int cmp_i64_asc(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return x < y ? -1 : (x > y ? 1 : 0);
}

static void wbook_free(WBook *b) {
    for (int g = 0; g < AURA_MAX_GROUPS; g++) { free(b->px[g]); free(b->val[g]); }
    memset(b, 0, sizeof(*b));
}

/* The index of v in the strictly increasing t[0..n) (v is there), starting the search at `hint` and galloping
   outward from it: rows of a message sit near each other in the table, so most searches take a few steps */
static inline int64_t rank_of(const int64_t *t, int64_t n, int64_t v, int64_t hint) {
    int64_t lo = 0, hi = n; /* t[lo - 1] < v <= t[hi - 1] */
    if (hint >= 0 && hint < n) {
        if (t[hint] == v) return hint;
        int64_t step = 1;
        if (t[hint] < v) {
            lo = hint + 1;
            while (lo + step - 1 < n && t[lo + step - 1] < v) { lo += step; step <<= 1; }
            hi = lo + step - 1 < n ? lo + step : n;
        } else {
            hi = hint;
            while (hi - step >= 0 && t[hi - step] >= v) { hi -= step; step <<= 1; }
            lo = hi - step >= 0 ? hi - step + 1 : 0;
            hi = hi < n ? hi + 1 : n;
        }
    }
    while (lo < hi) {
        int64_t mid = lo + (hi - lo) / 2;
        if (t[mid] < v) lo = mid + 1; else hi = mid;
    }
    return lo;
}

/* The level table of one block (7.4) and the level number of every child row. px: the rows' prices, per message
   the groups in order (gc); start: the book before the block (NULL: empty). tab gets T prices (group 0 ascending,
   then group 1, ...), lvl one level number per row. Per group, one hash pass assigns dense ids 0..u-1 into lvl[],
   byte-skipping LSD radix sort orders the unique (price, orig_id) pairs without qsort callbacks, and an L1-hot
   rank[orig_id] remap fills final level numbers with zero second-pass hash probes.
   When es != NULL, tab_out receives es->tab (owned by es); when es == NULL, tab_out receives a malloc'd array. */
typedef struct {
    uint64_t key;
    uint32_t orig;
    uint32_t pad;
} BookPair;

static int book_levels_ex(const AuraSchema *s, int64_t n_parent, int64_t n_child, int64_t *const *gc,
                          const int64_t *px, const WBook *start, EncodeScratch *es,
                          LevelLayout *L, int64_t **tab_out, int64_t *lvl) {
    const int ng = s->num_groups;
    int64_t rows[AURA_MAX_GROUPS] = {0}, most = 1, tot = 0;
    for (int g = 0; g < ng; g++) {
        for (int64_t m = 0; m < n_parent; m++) rows[g] += gc[g][m];
        if (start) rows[g] += start->n[g];
        most = rows[g] > most ? rows[g] : most;
        tot += rows[g];
    }
    (void)n_child;

    int use_es = (es != NULL);
    HistHT ht_local = {0};
    HistHT *ht = use_es ? &es->ht : &ht_local;
    BookPair *pa = NULL, *pb = NULL;
    uint32_t *rank = NULL;
    int64_t u_cap = 0;
    int64_t *tab = NULL;

    if (use_es) {
        if (hht_reserve(ht, most) < 0) return -1;
        if (es->book_u_cap < 4096) {
            int64_t ncap = 4096;
            BookPair *na = (BookPair *)realloc(es->book_pairs_a, sizeof(BookPair) * (size_t)ncap);
            if (!na) return -1;
            es->book_pairs_a = na;
            BookPair *nb = (BookPair *)realloc(es->book_pairs_b, sizeof(BookPair) * (size_t)ncap);
            if (!nb) return -1;
            es->book_pairs_b = nb;
            uint32_t *nr = (uint32_t *)realloc(es->book_rank, sizeof(uint32_t) * (size_t)ncap);
            if (!nr) return -1;
            es->book_rank = nr;
            es->book_u_cap = ncap;
        }
        pa = (BookPair *)es->book_pairs_a;
        pb = (BookPair *)es->book_pairs_b;
        rank = es->book_rank;
        u_cap = es->book_u_cap;
    } else {
        tab = (int64_t *)malloc(sizeof(int64_t) * (size_t)(tot ? tot : 1));
        u_cap = most < 4096 ? (most > 64 ? most : 64) : 4096;
        pa = (BookPair *)malloc(sizeof(BookPair) * (size_t)u_cap);
        pb = (BookPair *)malloc(sizeof(BookPair) * (size_t)u_cap);
        rank = (uint32_t *)malloc(sizeof(uint32_t) * (size_t)u_cap);
        if (!tab || !pa || !pb || !rank || hht_reserve(ht, most) < 0) {
            free(tab); free(pa); free(pb); free(rank); hht_free(&ht_local);
            return -1;
        }
    }

    int64_t T = 0;
    for (int g = 0; g < ng; g++) {
        int64_t u = 0, pos = 0;
        hht_clear(ht);
        for (int64_t m = 0; m < n_parent; m++) {
            for (int h = 0; h < ng; h++) {
                int64_t c = gc[h][m];
                if (h == g) {
                    for (int64_t k = pos; k < pos + c; k++) {
                        int64_t p = px[k];
                        HistEnt *e = hht_insert(ht, (uint64_t)p);
                        if (!e) goto fail;
                        if (e->cnt == 0) {
                            if (__builtin_expect(u >= u_cap, 0)) {
                                int64_t ncap = u_cap * 2;
                                BookPair *na = (BookPair *)realloc(pa, sizeof(BookPair) * (size_t)ncap);
                                if (!na) goto fail;
                                pa = na; if (use_es) es->book_pairs_a = na;
                                BookPair *nb = (BookPair *)realloc(pb, sizeof(BookPair) * (size_t)ncap);
                                if (!nb) goto fail;
                                pb = nb; if (use_es) es->book_pairs_b = nb;
                                uint32_t *nr = (uint32_t *)realloc(rank, sizeof(uint32_t) * (size_t)ncap);
                                if (!nr) goto fail;
                                rank = nr; if (use_es) es->book_rank = nr;
                                u_cap = ncap; if (use_es) es->book_u_cap = ncap;
                            }
                            e->cnt = 1;
                            e->sym = (uint32_t)u;
                            pa[u].key = (uint64_t)p ^ (1ULL << 63);
                            pa[u].orig = (uint32_t)u;
                            pa[u].pad = 0;
                            u++;
                        }
                        lvl[k] = (int64_t)e->sym;
                    }
                }
                pos += c;
            }
        }
        for (int64_t j = 0; start && j < start->n[g]; j++) {
            int64_t p = start->px[g][j];
            HistEnt *e = hht_insert(ht, (uint64_t)p);
            if (!e) goto fail;
            if (e->cnt == 0) {
                if (__builtin_expect(u >= u_cap, 0)) {
                    int64_t ncap = u_cap * 2;
                    BookPair *na = (BookPair *)realloc(pa, sizeof(BookPair) * (size_t)ncap);
                    if (!na) goto fail;
                    pa = na; if (use_es) es->book_pairs_a = na;
                    BookPair *nb = (BookPair *)realloc(pb, sizeof(BookPair) * (size_t)ncap);
                    if (!nb) goto fail;
                    pb = nb; if (use_es) es->book_pairs_b = nb;
                    uint32_t *nr = (uint32_t *)realloc(rank, sizeof(uint32_t) * (size_t)ncap);
                    if (!nr) goto fail;
                    rank = nr; if (use_es) es->book_rank = nr;
                    u_cap = ncap; if (use_es) es->book_u_cap = ncap;
                }
                e->cnt = 1;
                e->sym = (uint32_t)u;
                pa[u].key = (uint64_t)p ^ (1ULL << 63);
                pa[u].orig = (uint32_t)u;
                pa[u].pad = 0;
                u++;
            }
        }

        BookPair *sorted = pa;
        if (u > 1) {
            if (u <= 32) {
                for (int64_t i = 1; i < u; i++) {
                    BookPair v = pa[i];
                    int64_t j = i - 1;
                    while (j >= 0 && pa[j].key > v.key) { pa[j + 1] = pa[j]; j--; }
                    pa[j + 1] = v;
                }
            } else {
                uint32_t cnt[8][256];
                memset(cnt, 0, sizeof(cnt));
                uint64_t first_k = pa[0].key, diff = 0;
                for (int64_t i = 0; i < u; i++) {
                    uint64_t k = pa[i].key;
                    diff |= k ^ first_k;
                    cnt[0][(k >>  0) & 0xFFu]++;
                    cnt[1][(k >>  8) & 0xFFu]++;
                    cnt[2][(k >> 16) & 0xFFu]++;
                    cnt[3][(k >> 24) & 0xFFu]++;
                    cnt[4][(k >> 32) & 0xFFu]++;
                    cnt[5][(k >> 40) & 0xFFu]++;
                    cnt[6][(k >> 48) & 0xFFu]++;
                    cnt[7][(k >> 56) & 0xFFu]++;
                }
                BookPair *src = pa, *dst = pb;
                for (int b = 0; b < 8; b++) {
                    if (((diff >> (b * 8)) & 0xFFu) == 0) continue;
                    uint32_t off[256], acc = 0;
                    for (int d = 0; d < 256; d++) { off[d] = acc; acc += cnt[b][d]; }
                    int sh = b * 8;
                    for (int64_t i = 0; i < u; i++) {
                        uint32_t byte = (uint32_t)((src[i].key >> sh) & 0xFFu);
                        dst[off[byte]++] = src[i];
                    }
                    BookPair *tmp = src; src = dst; dst = tmp;
                }
                sorted = src;
            }
        }

        if (use_es) {
            int64_t need = T + u;
            if (need < 1) need = 1;
            if (es->tab_cap < need) {
                int64_t ncap = es->tab_cap ? es->tab_cap : 4096;
                while (ncap < need) ncap *= 2;
                int64_t *nt = (int64_t *)realloc(es->tab, sizeof(int64_t) * (size_t)ncap);
                if (!nt) goto fail;
                es->tab = nt;
                es->tab_cap = ncap;
            }
            tab = es->tab;
        }
        int64_t *seg = tab + T;
        for (int64_t j = 0; j < u; j++) {
            seg[j] = (int64_t)(sorted[j].key ^ (1ULL << 63));
            rank[sorted[j].orig] = (uint32_t)j;
        }
        L->off[g] = T;
        L->cnt[g] = u;
        pos = 0;
        for (int64_t m = 0; m < n_parent; m++) {
            for (int h = 0; h < ng; h++) {
                int64_t c = gc[h][m];
                if (h == g) {
                    for (int64_t k = pos; k < pos + c; k++) lvl[k] = T + (int64_t)rank[lvl[k]];
                }
                pos += c;
            }
        }
        T += u;
    }
    if (use_es && !tab) {
        if (es->tab_cap < 1) {
            int64_t *nt = (int64_t *)realloc(es->tab, sizeof(int64_t));
            if (!nt) goto fail;
            es->tab = nt; es->tab_cap = 1;
        }
        tab = es->tab;
    }
    if (!use_es) { free(pa); free(pb); free(rank); hht_free(&ht_local); }
    L->T = T;
    L->wide = T > 65536;
    *tab_out = tab;
    return 0;

fail:
    if (!use_es) { free(tab); free(pa); free(pb); free(rank); hht_free(&ht_local); }
    return -1;
}

static int book_levels(const AuraSchema *s, int64_t n_parent, int64_t n_child, int64_t *const *gc, const int64_t *px,
                       const WBook *start, LevelLayout *L, int64_t **tab_out, int64_t *lvl) {
    return book_levels_ex(s, n_parent, n_child, gc, px, start, NULL, L, tab_out, lvl);
}

/* Mode 2 (7.5): a run's first level number against the group's lead (the run before's first, book_lead0 at the
   start of the block), every later one as the step from the row before in the group's direction, minus one */
static void book_res_lead(const AuraSchema *s, const LevelLayout *L, const int64_t *lvl, int64_t *const *gc,
                          int64_t n_parent, int64_t *res) {
    int64_t lead[AURA_MAX_GROUPS];
    int dirs[AURA_MAX_GROUPS];
    for (int g = 0; g < s->num_groups; g++) { dirs[g] = book_dir(s, g); lead[g] = book_lead0(L, g, dirs[g]); }
    int64_t pos = 0;
    for (int64_t m = 0; m < n_parent; m++)
        for (int g = 0; g < s->num_groups; g++) {
            int64_t cnt = gc[g][m];
            if (cnt <= 0) continue;
            const int64_t *p = lvl + pos;
            int down = dirs[g] < 0;
            res[pos] = down ? lead[g] - p[0] : p[0] - lead[g];
            for (int64_t k = 1; k < cnt; k++) res[pos + k] = (down ? p[k - 1] - p[k] : p[k] - p[k - 1]) - 1;
            lead[g] = p[0];
            pos += cnt;
        }
}

/* ---- Mode 3: later rows against the group's previous run (7.5) -----------------------------------------
   The writer side; the reader rebuilds with prev_rebuild_run (below, shared). */

/* Point w at the previous run (n level numbers at r), sorted in the group's direction; -2 without memory */
static int prev_walk_set(PrevWalk *w, const int64_t *r, int64_t n, int dir) {
    w->dir = dir;
    w->started = 0;
    w->j = 0;
    int sorted = 1;
    for (int64_t k = 1; k < n && sorted; k++) sorted = dir < 0 ? r[k] <= r[k - 1] : r[k] >= r[k - 1];
    if (sorted) {
        w->r = r;
        w->n = n;
        return 0;
    }
    if (w->tcap < n) {
        int64_t *t = (int64_t *)realloc(w->tmp, sizeof(int64_t) * (size_t)n);
        if (!t) return -2;
        w->tmp = t;
        w->tcap = n;
    }
    memcpy(w->tmp, r, sizeof(int64_t) * (size_t)n);
    qsort(w->tmp, (size_t)n, sizeof(int64_t), cmp_i64_asc);
    if (dir < 0)
        for (int64_t a = 0, b = n - 1; a < b; a++, b--) { int64_t t = w->tmp[a]; w->tmp[a] = w->tmp[b]; w->tmp[b] = t; }
    w->r = w->tmp;
    w->n = n;
    return 1;
}

/* Smallest j in [0, n] with j == n or (down ? R[j] < q : R[j] > q), galloping from index 0: in mode 3, runs
   usually start at or right next to R[0], so galloping avoids O(log n) cold binary-search probes. */
static inline int64_t prev_find_beyond(const int64_t *R, int64_t n, int64_t q, const int down) {
    if (n <= 0 || (down ? R[0] < q : R[0] > q)) return 0;
    int64_t lo = 0, step = 1;
    while (lo + step < n && !(down ? R[lo + step] < q : R[lo + step] > q)) {
        lo += step;
        step <<= 1;
    }
    int64_t hi = lo + step < n ? lo + step : n;
    lo++;
    while (lo < hi) {
        int64_t mid = lo + ((hi - lo) >> 1);
        if (down ? R[mid] < q : R[mid] > q) hi = mid; else lo = mid + 1;
    }
    return lo;
}

/* G of mode 3 for the row after q: q's distance to the nearest previous level number strictly beyond it, else 1 */
static inline int64_t prev_walk_gap(PrevWalk *w, int64_t q) {
    const int64_t *r = w->r;
    const int64_t n = w->n;
    const int down = w->dir < 0;
    int64_t j;
    if (w->started && (down ? q <= w->lastq : q >= w->lastq)) {
        j = w->j; /* q moved away from the best: the first number beyond it is not before the last one */
        if (j < n && !(down ? r[j] < q : r[j] > q)) {
            j++;
            if (j < n && !(down ? r[j] < q : r[j] > q)) j += prev_find_beyond(r + j, n - j, q, down);
        }
    } else {
        j = prev_find_beyond(r, n, q, down);
    }
    w->j = j;
    w->lastq = q;
    w->started = 1;
    if (j >= n) return 1;
    return (int64_t)(down ? (uint64_t)q - (uint64_t)r[j] : (uint64_t)r[j] - (uint64_t)q);
}

/* Writer: mode 3 residuals of a block's level numbers. *unsorted counts the runs whose previous run was not in
   the group's direction (the walk then sorts a copy: the slow path of the reader). */
static int book_res_prev(const AuraSchema *s, const LevelLayout *L, const int64_t *lvl, int64_t *const *gc,
                         int64_t n_parent, int64_t *res, int64_t *unsorted) {
    int64_t lead[AURA_MAX_GROUPS], prev_pos[AURA_MAX_GROUPS] = {0}, prev_cnt[AURA_MAX_GROUPS] = {0};
    int dirs[AURA_MAX_GROUPS];
    for (int g = 0; g < s->num_groups; g++) { dirs[g] = book_dir(s, g); lead[g] = book_lead0(L, g, dirs[g]); }
    PrevWalk w = {0};
    int64_t pos = 0;
    for (int64_t m = 0; m < n_parent; m++) {
        for (int g = 0; g < s->num_groups; g++) {
            int64_t cnt = gc[g][m];
            if (cnt <= 0) continue;
            int dir = dirs[g];
            const int64_t *p = lvl + pos;
            res[pos] = dir < 0 ? lead[g] - p[0] : p[0] - lead[g];
            if (cnt > 1) {
                int wr = prev_walk_set(&w, lvl + prev_pos[g], prev_cnt[g], dir);
                if (wr < 0) { free(w.tmp); return -2; }
                *unsorted += wr;
            }
            for (int64_t k = 1; k < cnt; k++) {
                int64_t gap = dir < 0 ? p[k - 1] - p[k] : p[k] - p[k - 1];
                res[pos + k] = gap - prev_walk_gap(&w, p[k - 1]);
            }
            lead[g] = p[0];
            prev_pos[g] = pos;
            prev_cnt[g] = cnt;
            pos += cnt;
        }
    }
    free(w.tmp);
    return 0;
}

/* One run of a mode 3 block: p[0] is set; the later level numbers from residuals r against the previous run R (in
   the group's direction, falling when `down`). A run that lists the previous run's levels again (the common
   snapshot) is R itself: with R strictly ordered, p[0] == R[0] and every residual 0, each walk lands on the next
   level of R. Otherwise a cursor walks R, moving back by binary search when a number moves back. Arithmetic wraps:
   a damaged file gives numbers that the block's validation pass refuses. */
static inline __attribute__((always_inline)) void prev_run(const int64_t *R, int64_t nR, int strict, const int64_t *r,
                                                           int64_t *p, int64_t cnt, const int down,
                                                           uint8_t *out_sorted, uint8_t *out_strict) {
    if (strict && cnt <= nR && p[0] == R[0]) {
        int64_t acc = 0;
        for (int64_t k = 1; k < cnt; k++) acc |= r[k];
        if (!acc) {
            memcpy(p + 1, R + 1, sizeof(int64_t) * (size_t)(cnt - 1));
            *out_sorted = 1;
            *out_strict = 1;
            return;
        }
    }
    int64_t j = 0;
    int64_t lastq = p[0];
    int started = 0;
    int os = 1, ost = 1;
    for (int64_t k = 1; k < cnt; k++) {
        int64_t q = p[k - 1];
        if (!started || (down ? q > lastq : q < lastq)) {
            j = prev_find_beyond(R, nR, q, down);
            started = 1;
        } else if (j < nR && (down ? R[j] >= q : R[j] <= q)) {
            j++;
            if (j < nR && (down ? R[j] >= q : R[j] <= q)) j += prev_find_beyond(R + j, nR - j, q, down);
        }
        if (strict && j < nR && r[k] == 0) {
            /* With R strictly ordered and zero residuals, each step lands on the next entry of R: copy the run. */
            int64_t rem = cnt - k < nR - j ? cnt - k : nR - j;
            int64_t run = 1;
            while (run + 4 <= rem && (r[k + run] | r[k + run + 1] | r[k + run + 2] | r[k + run + 3]) == 0) run += 4;
            while (run < rem && r[k + run] == 0) run++;
            memcpy(p + k, R + j, sizeof(int64_t) * (size_t)run);
            j += run;
            k += run - 1;
            lastq = p[k];
            continue;
        }
        lastq = q;
        int64_t G = j < nR ? (int64_t)(down ? (uint64_t)q - (uint64_t)R[j] : (uint64_t)R[j] - (uint64_t)q) : 1;
        int64_t step = wadd(r[k], G);
        int64_t pk = down ? wdiff(q, step) : wadd(q, step);
        p[k] = pk;
        os &= down ? pk <= q : pk >= q;
        ost &= pk != q;
    }
    *out_sorted = (uint8_t)os;
    *out_strict = (uint8_t)(os && ost);
}

/* The level numbers of one run of group g (cnt rows at lvl + pos) from its residuals, mode 3 */
static inline int prev_rebuild_run(PrevState *st, int g, int dir, const int64_t *res, int64_t *lvl, int64_t pos,
                                   int64_t cnt) {
    const int64_t *r = res + pos;
    int64_t *p = lvl + pos;
    p[0] = dir < 0 ? wdiff(st->lead[g], r[0]) : wadd(st->lead[g], r[0]);
    uint8_t os = 1, ost = 1;
    if (cnt > 1) {
        const int64_t *R = lvl + st->prev_pos[g];
        int64_t nR = st->prev_cnt[g];
        if (!st->known[g]) { /* is the previous run in the group's direction (strictly)? */
            int sorted = 1, strict = 1;
            for (int64_t k = 1; k < nR; k++) {
                int64_t a = R[k - 1], b = R[k];
                sorted &= dir < 0 ? b <= a : b >= a;
                strict &= a != b;
            }
            st->rsorted[g] = (uint8_t)sorted;
            st->rstrict[g] = (uint8_t)(sorted && strict);
        }
        int strict = st->rstrict[g];
        if (!st->rsorted[g]) {
            if (prev_walk_set(&st->w, R, nR, dir) < 0) return -2;
            R = st->w.r;
            strict = 0;
        }
        if (dir < 0) prev_run(R, nR, strict, r, p, cnt, 1, &os, &ost);
        else prev_run(R, nR, strict, r, p, cnt, 0, &os, &ost);
    }
    st->known[g] = 1;
    st->rsorted[g] = os;
    st->rstrict[g] = ost;
    st->lead[g] = p[0];
    st->prev_pos[g] = pos;
    st->prev_cnt[g] = cnt;
    return 0;
}

/* Reader: the level numbers of a mode 3 block from its residuals (the inverse of book_res_prev); -2 without memory.
   Uses caller-provided scratch when large enough for any run in the block (>= n_child) to avoid per-block malloc. */
static int book_lvl_prev(const AuraSchema *s, const LevelLayout *L, const int64_t *res, int64_t *lvl,
                         int64_t *const *gc, int64_t n_parent, int64_t n_child,
                         int64_t *scratch, int64_t scratch_cap) {
    PrevState st;
    memset(&st, 0, sizeof(st));
    const int use_scratch = scratch != NULL && scratch_cap >= n_child;
    if (use_scratch) {
        st.w.tmp = scratch;
        st.w.tcap = scratch_cap;
    }
    int dirs[AURA_MAX_GROUPS];
    for (int g = 0; g < s->num_groups; g++) { dirs[g] = book_dir(s, g); st.lead[g] = book_lead0(L, g, dirs[g]); }
    int64_t pos = 0;
    for (int64_t m = 0; m < n_parent; m++)
        for (int g = 0; g < s->num_groups; g++) {
            int64_t cnt = gc[g][m];
            if (cnt <= 0) continue;
            if (prev_rebuild_run(&st, g, dirs[g], res, lvl, pos, cnt) < 0) {
                if (!use_scratch) free(st.w.tmp);
                return -2;
            }
            pos += cnt;
        }
    if (!use_scratch) free(st.w.tmp);
    return 0;
}

/* ---- State items (7.6) -------------------------------------------------------------------------------
   The writer's replay of one block: per level number and state column the current and the previous value (cur,
   prv: S arrays of T), set from the starting book, then updated row by row exactly as the reader does; a snapshot
   message clears the levels that rest (cur of column 0 above 0) and that it did not list (stamp). vals[sc]: the
   rows' values of state column sc; res / spc: its items (NULL: not wanted). *repeats counts the messages that
   list a level twice. */
static void book_state_items(int64_t n_parent, int ng, int64_t *const *gc, const int64_t *lvl, const int64_t *snap,
                             int S, const int64_t *const *vals, int64_t T, int64_t *cur, int64_t *prv,
                             uint32_t *stamp, int64_t *const *res, uint8_t *const *spc, int64_t *repeats) {
    memset(stamp, 0, sizeof(uint32_t) * (size_t)(T ? T : 1));
    /* Track resting levels in an amortized O(T + n_child) candidate list rest[0..nrest) instead of scanning
       [rlo, rhi] (~T) on every clearing snapshot. On OOM or >= T non-snapshot 0 -> + transitions between snapshots,
       all_rest falls back to a full [0, T) scan (paid for by >= T updates). */
    uint32_t *rest = (snap && T > 0) ? (uint32_t *)malloc(sizeof(uint32_t) * (size_t)T) : NULL;
    int64_t nrest = 0;
    int all_rest = (rest == NULL);
    if (snap && !all_rest) {
        for (int64_t n = 0; n < T; n++)
            if (cur[n] > 0) rest[nrest++] = (uint32_t)n;
    }
    int64_t pos = 0;
    for (int64_t m = 0; m < n_parent; m++) {
        uint32_t tag = (uint32_t)(m + 1); /* a block has at most 2^24 messages */
        int rep = 0;
        const int is_snap = snap && snap[m] != 0;
        int64_t cm = 0;
        for (int g = 0; g < ng; g++) cm += gc[g][m];
        const int64_t msg_pos = pos;
        for (int64_t i = msg_pos; i < msg_pos + cm; i++) {
            int64_t n = lvl[i];
            int64_t prev_c0 = cur[n];
            rep |= stamp[n] == tag;
            stamp[n] = tag;
            for (int sc = 0; sc < S; sc++) {
                int64_t *c = cur + (size_t)sc * (size_t)T, *p = prv + (size_t)sc * (size_t)T;
                int64_t v = vals[sc][i], cv = c[n], pv = p[n], r = 0;
                uint8_t code;
                if (v == 0) code = 1;                     /* wipe */
                else if (v == cv) code = 3;               /* same */
                else if (pv != 0 && v == pv) code = 2;    /* undo */
                else { code = 0; r = wdiff(v, cv); }      /* delta */
                if (code != 3) { p[n] = cv; c[n] = v; }
                if (res && res[sc]) { res[sc][i] = r; spc[sc][i] = code; }
            }
            if (snap && !is_snap && !all_rest && prev_c0 <= 0 && cur[n] > 0) {
                if (nrest < T) rest[nrest++] = (uint32_t)n;
                else all_rest = 1;
            }
        }
        *repeats += rep;
        pos = msg_pos + cm;
        if (is_snap) {
            if (all_rest) {
                for (int64_t n = 0; n < T; n++) {
                    if (cur[n] <= 0 || stamp[n] == tag) continue;
                    for (int sc = 0; sc < S; sc++) {
                        int64_t *c = cur + (size_t)sc * (size_t)T, *p = prv + (size_t)sc * (size_t)T;
                        p[n] = c[n];
                        c[n] = 0;
                    }
                }
            } else {
                for (int64_t k = 0; k < nrest; k++) {
                    int64_t n = rest[k];
                    if (cur[n] <= 0 || stamp[n] == tag) continue;
                    for (int sc = 0; sc < S; sc++) {
                        int64_t *c = cur + (size_t)sc * (size_t)T, *p = prv + (size_t)sc * (size_t)T;
                        p[n] = c[n];
                        c[n] = 0;
                    }
                }
            }
            nrest = 0;
            all_rest = (rest == NULL);
            if (!all_rest) {
                for (int64_t i = msg_pos; i < msg_pos + cm; i++) {
                    int64_t n = lvl[i];
                    if (stamp[n] == tag) {
                        stamp[n] = 0;
                        if (cur[n] > 0) rest[nrest++] = (uint32_t)n;
                    }
                }
            }
        }
    }
    free(rest);
}

/* The starting book of a block in its arrays: cur[sc * T + level] from the writer's book (prv is 0) */
static void wbook_to_levels(const WBook *b, int ng, int S, const LevelLayout *L, const int64_t *tab, int64_t *cur,
                            int64_t *prv) {
    memset(cur, 0, sizeof(int64_t) * (size_t)S * (size_t)(L->T ? L->T : 1));
    memset(prv, 0, sizeof(int64_t) * (size_t)S * (size_t)(L->T ? L->T : 1));
    for (int g = 0; g < ng; g++) {
        int64_t h = -1;
        for (int64_t j = 0; j < b->n[g]; j++) {
            h = rank_of(tab + L->off[g], L->cnt[g], b->px[g][j], h);
            int64_t n = L->off[g] + h;
            for (int sc = 0; sc < S; sc++) cur[(size_t)sc * (size_t)L->T + (size_t)n] = b->val[g][j * S + sc];
        }
    }
}

/* The writer's book after a block: the levels that rest (cur of column 0 above 0), by group in price order; the
   previous values are dropped, as the reader starts the next block from its starting book alone. -1 without
   memory. */
static int wbook_from_levels(WBook *b, int ng, int S, const LevelLayout *L, const int64_t *tab, const int64_t *cur) {
    for (int g = 0; g < ng; g++) {
        int64_t k = 0;
        for (int64_t j = 0; j < L->cnt[g]; j++) k += cur[L->off[g] + j] > 0;
        if (b->cap[g] < k) {
            int64_t *np = (int64_t *)realloc(b->px[g], sizeof(int64_t) * (size_t)k);
            if (!np) return -1;
            b->px[g] = np;
            int64_t *nv = (int64_t *)realloc(b->val[g], sizeof(int64_t) * (size_t)k * (size_t)(S ? S : 1));
            if (!nv) return -1;
            b->val[g] = nv;
            b->cap[g] = k;
        }
        k = 0;
        for (int64_t j = 0; j < L->cnt[g]; j++) {
            int64_t n = L->off[g] + j;
            if (cur[n] <= 0) continue;
            b->px[g][k] = tab[n];
            for (int sc = 0; sc < S; sc++) b->val[g][k * S + sc] = cur[(size_t)sc * (size_t)L->T + (size_t)n];
            k++;
        }
        b->n[g] = k;
    }
    return 0;
}

/* The level table section of a block (7.4): per group uv count, then sv first price and a lane of the gaps
   minus one */
static int book_write_table(BufW *w, int ng, const LevelLayout *L, const int64_t *tab, int profile) {
    int64_t mx = 1;
    for (int g = 0; g < ng; g++) mx = L->cnt[g] > mx ? L->cnt[g] : mx;
    EncodeScratch *es = tls_es_get();
    int64_t *gap = NULL;
    int own_gap = 0;
    if (es) {
        if (es->book_gap_cap < mx) {
            int64_t ncap = mx < 4096 ? 4096 : mx;
            int64_t *ngap = (int64_t *)realloc(es->book_gap, sizeof(int64_t) * (size_t)ncap);
            if (!ngap) return -1;
            es->book_gap = ngap;
            es->book_gap_cap = ncap;
        }
        gap = es->book_gap;
    } else {
        gap = (int64_t *)malloc(sizeof(int64_t) * (size_t)mx);
        if (!gap) return -1;
        own_gap = 1;
    }
    for (int g = 0; g < ng; g++) {
        int64_t c = L->cnt[g];
        const int64_t *t = tab + L->off[g];
        bw_uv(w, (uint64_t)c);
        if (c == 0) continue;
        bw_sv(w, t[0]);
        for (int64_t j = 1; j < c; j++) gap[j - 1] = (int64_t)((uint64_t)t[j] - (uint64_t)t[j - 1] - 1);
        if (enc_lane_int(w, gap, NULL, 0, NULL, 1, c - 1, 0, profile) < 0) {
            if (own_gap) free(gap);
            return -1;
        }
    }
    if (own_gap) free(gap);
    return w->err ? -1 : 0;
}
