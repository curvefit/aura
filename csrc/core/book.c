/* book.c: order-book state: the book hash table (BookHT) with its 256-tick best bid / offer bitmaps, block
   seeds (write and read), snapshot finishing, and the ladder previous-message walk of mode 3.
   May call: util, lane_encode, lane_decode.
   docs/SPEC.md: 7.1, 7.3-7.5. Included by the unity file csrc/aura.c. */

static inline uint64_t book_hash(uint8_t grp, int64_t key) {
    return hmix64(((uint64_t)grp * 0x9e3779b97f4a7c15ULL) ^ (uint64_t)key);
}

static int bht_init(BookHT *b, int64_t est_keys) {
    uint64_t cap = 1024;
    while (cap < (uint64_t)est_keys * 2 + 64) cap <<= 1;
    if (b->cap < cap) {
        free(b->t);
        b->t = (BookEnt *)calloc((size_t)cap, sizeof(BookEnt));
        if (!b->t) { b->cap = 0; return -1; }
        b->cap = cap;
    }
    int64_t scap = (int64_t)cap;
    if (b->slotcap < scap) {
        free(b->slots);
        free(b->live);
        b->slots = (uint32_t *)malloc(sizeof(uint32_t) * (size_t)scap);
        b->live  = (uint32_t *)malloc(sizeof(uint32_t) * (size_t)scap);
        if (!b->slots || !b->live) { free(b->slots); free(b->live); b->slots = b->live = NULL; b->slotcap = 0; return -1; }
        b->slotcap = scap;
    }
    b->mask = b->cap - 1;
    b->nslots = 0;
    b->nlive = 0;
    b->gen = 1;
    memset(b->has_best, 0, sizeof(b->has_best));
    memset(b->best_px, 0, sizeof(b->best_px));
    memset(b->bbo_bits, 0, sizeof(b->bbo_bits));
    memset(b->prev_lead_px, 0, sizeof(b->prev_lead_px));
    memset(b->has_lead_px, 0, sizeof(b->has_lead_px));
    return 0;
}

static void bht_reset(BookHT *b) {
    for (int64_t i = 0; i < b->nslots; i++) {
        b->t[b->slots[i]].used = 0;
    }
    b->nslots = 0;
    b->nlive = 0;
    b->gen = 1;
    memset(b->has_best, 0, sizeof(b->has_best));
    memset(b->best_px, 0, sizeof(b->best_px));
    memset(b->bbo_bits, 0, sizeof(b->bbo_bits));
    memset(b->prev_lead_px, 0, sizeof(b->prev_lead_px));
    memset(b->has_lead_px, 0, sizeof(b->has_lead_px));
}

static void bht_free(BookHT *b) {
    free(b->t);
    free(b->slots);
    free(b->live);
    memset(b, 0, sizeof(*b));
}

static int bht_grow(BookHT *b) {
    uint64_t ncap = b->cap * 2;
    BookEnt *nt = (BookEnt *)calloc((size_t)ncap, sizeof(BookEnt));
    uint32_t *ns = (uint32_t *)malloc(sizeof(uint32_t) * (size_t)ncap);
    uint32_t *nl = (uint32_t *)malloc(sizeof(uint32_t) * (size_t)ncap);
    if (!nt || !ns || !nl) { free(nt); free(ns); free(nl); return -1; }
    uint64_t nmask = ncap - 1;
    int64_t cnt = 0, live = 0;
    for (int64_t i = 0; i < b->nslots; i++) {
        BookEnt old = b->t[b->slots[i]];
        if (!old.used) continue;
        uint64_t idx = book_hash(old.group, old.key) & nmask;
        while (nt[idx].used) idx = (idx + 1) & nmask;
        nt[idx] = old;
        ns[cnt++] = (uint32_t)idx;
        if (old.live_pos) { nl[live] = (uint32_t)idx; nt[idx].live_pos = (uint32_t)(++live); }
    }
    free(b->t);
    free(b->slots);
    free(b->live);
    b->t = nt; b->slots = ns; b->live = nl;
    b->cap = ncap; b->slotcap = (int64_t)ncap;
    b->mask = nmask; b->nslots = cnt; b->nlive = live;
    return 0;
}

/* Call after an entry's primary value changed: keeps the list of resting levels in step with it. */
static inline void bht_sync_live(BookHT *b, BookEnt *e) {
    if (e->curr[0] > 0) {
        if (!e->live_pos) {
            b->live[b->nlive] = (uint32_t)(e - b->t);
            e->live_pos = (uint32_t)(++b->nlive);
        }
    } else if (e->live_pos) {
        uint32_t pos = e->live_pos - 1, last = b->live[--b->nlive];
        b->live[pos] = last;
        b->t[last].live_pos = pos + 1;
        e->live_pos = 0;
    }
}

static inline BookEnt *bht_find(const BookHT *b, uint8_t grp, int64_t key) {
    uint64_t idx = book_hash(grp, key) & b->mask;
    for (;;) {
        BookEnt *e = &b->t[idx];
        if (!e->used) return NULL;
        if (e->group == grp && e->key == key) return e;
        idx = (idx + 1) & b->mask;
    }
}

static inline BookEnt *bht_get_or_insert(BookHT *b, uint8_t grp, int64_t key) {
    if ((uint64_t)(b->nslots + 1) * 2 >= b->cap) {
        if (bht_grow(b) < 0) return NULL;
    }
    uint64_t idx = book_hash(grp, key) & b->mask;
    for (;;) {
        BookEnt *e = &b->t[idx];
        if (!e->used) {
            memset(e, 0, sizeof(*e));
            e->key = key;
            e->group = grp;
            e->used = 1;
            b->slots[b->nslots++] = (uint32_t)idx;
            return e;
        }
        if (e->group == grp && e->key == key) return e;
        idx = (idx + 1) & b->mask;
    }
}

/* Block boundary in the writer: a reader starts every block from the seed alone (resting levels, no
   history), so the writer drops everything else too. Removing dead entries here is what keeps a day of
   snapshots from dragging every price ever seen through each later pass. */
static int bht_compact(BookHT *b, int n_state_cols) {
    int64_t n = b->nlive;
    BookEnt *keep = (BookEnt *)malloc(sizeof(BookEnt) * (size_t)(n ? n : 1));
    if (!keep) return -1;
    for (int64_t i = 0; i < n; i++) keep[i] = b->t[b->live[i]];
    for (int64_t i = 0; i < b->nslots; i++) b->t[b->slots[i]].used = 0;
    b->nslots = 0;
    b->nlive = 0;
    for (int64_t i = 0; i < n; i++) {
        BookEnt *e = bht_get_or_insert(b, keep[i].group, keep[i].key);
        if (!e) { free(keep); return -1; }
        for (int sc = 0; sc < n_state_cols; sc++) e->curr[sc] = keep[i].curr[sc];
        e->gen = keep[i].gen;
        bht_sync_live(b, e);
    }
    free(keep);
    return 0;
}

/* Shift 256-bit mask left by sh (1..255): bit d moves to d + sh */
static inline void bbo_shl256(uint64_t m[4], int sh) {
    int w = sh >> 6, b = sh & 63;
    uint64_t out[4] = {0, 0, 0, 0};
    for (int i = 3; i >= w; i--) {
        out[i] = m[i - w] << b;
        if (b && i - w > 0) out[i] |= m[i - w - 1] >> (64 - b);
    }
    memcpy(m, out, 32);
}

/* Shift 256-bit mask right by sh (1..255): bit d + sh moves to d */
static inline void bbo_shr256(uint64_t m[4], int sh) {
    int w = sh >> 6, b = sh & 63;
    uint64_t out[4] = {0, 0, 0, 0};
    for (int i = 0; i + w < 4; i++) {
        out[i] = m[i + w] >> b;
        if (b && i + w + 1 < 4) out[i] |= m[i + w + 1] << (64 - b);
    }
    memcpy(m, out, 32);
}

/* Exact full rebuild of side g's BBO & 256-tick bitset from active BookHT slots (used on snapshots or >255-tick air pockets) */
static void bht_rebuild_side_bbo(BookHT *b, int g) {
    int found = 0;
    int64_t best = 0;
    for (int64_t i = 0; i < b->nlive; i++) {
        const BookEnt *e = &b->t[b->live[i]];
        if (e->group != (uint8_t)g) continue;
        if (!found || (g == 0 ? e->key > best : e->key < best)) {
            best = e->key;
            found = 1;
        }
    }
    b->has_best[g] = (uint8_t)found;
    b->best_px[g]  = best;
    memset(b->bbo_bits[g], 0, 32);
    if (!found) return;
    for (int64_t i = 0; i < b->nlive; i++) {
        const BookEnt *e = &b->t[b->live[i]];
        if (e->group != (uint8_t)g) continue;
        uint64_t d = (g == 0) ? (uint64_t)best - (uint64_t)e->key : (uint64_t)e->key - (uint64_t)best;
        if (d < 256) b->bbo_bits[g][d >> 6] |= 1ULL << (d & 63);
    }
}

/* Fused snapshot eviction + BBO rebuild across both sides in two compact passes over b->live. Bids and asks
   are interleaved in the live list, so both passes pick the side with selects rather than branches. */
static void bht_finish_snapshot(BookHT *b, int n_state_cols, int rebuild_bbo, int num_groups) {
    int64_t best0 = INT64_MIN, best1 = INT64_MAX; /* highest bid, lowest ask */
    int64_t n0 = 0, n1 = 0;
    const int has1 = num_groups > 1;
    for (int64_t i = b->nlive - 1; i >= 0; i--) {
        BookEnt *e = &b->t[b->live[i]];
        if (e->gen != b->gen) {
            for (int sc = 0; sc < n_state_cols; sc++) { e->prev[sc] = e->curr[sc]; e->curr[sc] = 0; }
            bht_sync_live(b, e);
            continue;
        }
        int64_t k = e->key;
        int is0 = e->group == 0, is1 = has1 && e->group == 1;
        best0 = (is0 && k > best0) ? k : best0;
        best1 = (is1 && k < best1) ? k : best1;
        n0 += is0;
        n1 += is1;
    }
    if (!rebuild_bbo) return;
    int found[2] = {n0 > 0 && num_groups > 0, n1 > 0};
    int64_t best[2] = {found[0] ? best0 : 0, found[1] ? best1 : 0};
    for (int g = 0; g < 2 && g < num_groups; g++) {
        b->has_best[g] = (uint8_t)found[g];
        b->best_px[g]  = best[g];
        memset(b->bbo_bits[g], 0, 32);
    }
    if (!found[0] && !found[1]) return;
    uint64_t bits[2][4] = {{0}};
    for (int64_t i = 0; i < b->nlive; i++) {
        const BookEnt *e = &b->t[b->live[i]];
        int g = e->group;
        int ok = g < 2 && g < num_groups && found[g & 1];
        uint64_t d = (g == 0) ? (uint64_t)best[0] - (uint64_t)e->key : (uint64_t)e->key - (uint64_t)best[1];
        uint64_t m = (ok && d < 256) ? 1ULL << (d & 63) : 0;
        bits[g & 1][(d >> 6) & 3] |= m;
    }
    for (int g = 0; g < 2 && g < num_groups; g++)
        if (found[g]) memcpy(b->bbo_bits[g], bits[g], 32);
}

/* a - b, saturated to the int64 range: prices may be any int64, and anything 256 or more ticks away is "far" */
static inline int64_t sdist(int64_t a, int64_t b) {
    __int128 d = (__int128)a - (__int128)b;
    return d > INT64_MAX ? INT64_MAX : (d < INT64_MIN ? INT64_MIN : (int64_t)d);
}

/* Ladder walk: ticks from `px_prev`, moving away from the best price of side g, to the next resting level.
   Returns 1 (the neighbouring tick) when the side is empty or no level rests within the 256-tick window.
   A message that lists the levels it already has, in order, then costs nothing for its prices. */
static inline int64_t bht_next_gap(const BookHT *b, int g, int64_t px_prev) {
    if (!b->has_best[g]) return 1;
    int64_t d; /* a difference beyond int64 is far away either way: the neighbouring tick */
    if ((g == 0) ? __builtin_sub_overflow(b->best_px[0], px_prev, &d) : __builtin_sub_overflow(px_prev, b->best_px[1], &d))
        return 1;
    if (d >= 255 || d < -(1LL << 40)) return 1;
    int from = d < 0 ? 0 : (int)d + 1;
    int w = from >> 6;
    uint64_t m = b->bbo_bits[g][w] & (~0ULL << (from & 63));
    while (!m) {
        if (++w == 4) return 1;
        m = b->bbo_bits[g][w];
    }
    return (int64_t)((w << 6) + __builtin_ctzll(m)) - d;
}

/* Incremental O(1) TZCNT BBO update after setting primary resting size `new_qty` at `(g, px)` */
static inline void bht_update_bbo(BookHT *b, int g, int64_t px, int64_t new_qty) {
    if (g < 0 || g > 1) return;
    if (new_qty > 0) {
        if (!b->has_best[g]) {
            b->has_best[g] = 1;
            b->best_px[g]  = px;
            memset(b->bbo_bits[g], 0, 32);
            b->bbo_bits[g][0] = 1ULL;
            return;
        }
        int64_t d = (g == 0) ? sdist(b->best_px[g], px) : sdist(px, b->best_px[g]);
        if (d < 0) {
            /* Price improves BBO by -d ticks! */
            int64_t imp = d == INT64_MIN ? INT64_MAX : -d;
            b->best_px[g] = px;
            if (imp < 256) {
                bbo_shl256(b->bbo_bits[g], (int)imp);
                b->bbo_bits[g][0] |= 1ULL;
            } else {
                bht_rebuild_side_bbo(b, g);
            }
        } else if (d < 256) {
            b->bbo_bits[g][d >> 6] |= 1ULL << (d & 63);
        }
    } else if (b->has_best[g]) {
        int64_t d = (g == 0) ? sdist(b->best_px[g], px) : sdist(px, b->best_px[g]);
        if (d >= 0 && d < 256) {
            b->bbo_bits[g][d >> 6] &= ~(1ULL << (d & 63));
            if (d == 0) {
                /* Top-of-book wiped! Find next resting level via TZCNT in 1 cycle! */
                int next_d = -1;
                for (int w = 0; w < 4; w++) {
                    if (b->bbo_bits[g][w]) {
                        next_d = (w << 6) + __builtin_ctzll(b->bbo_bits[g][w]);
                        break;
                    }
                }
                if (next_d > 0) {
                    int64_t new_best = (g == 0) ? wdiff(b->best_px[g], next_d) : wadd(b->best_px[g], next_d);
                    bbo_shr256(b->bbo_bits[g], next_d);
                    b->best_px[g] = new_best;
                    /* Populate newly exposed tail ticks [256 - next_d .. 255] via direct BookHT probes */
                    for (int k = 256 - next_d; k < 256; k++) {
                        int64_t probe_px = (g == 0) ? wdiff(new_best, k) : wadd(new_best, k);
                        BookEnt *pe = bht_find(b, (uint8_t)g, probe_px);
                        if (pe && pe->curr[0] > 0) b->bbo_bits[g][k >> 6] |= 1ULL << (k & 63);
                    }
                } else {
                    bht_rebuild_side_bbo(b, g);
                }
            }
        }
    }
}

typedef struct {
    int64_t key;
    int64_t vals[MAX_STATE_COLS];
} SeedItem;

static int cmp_seed_key(const void *a, const void *b) {
    int64_t x = ((const SeedItem *)a)->key, y = ((const SeedItem *)b)->key;
    return x < y ? -1 : (x > y ? 1 : 0);
}

/* Write active resting BookHT snapshot seed at start of a block */
static int bht_write_seed(BufW *w, const BookHT *b, int n_groups, int n_state_cols, int profile) {
    for (int g = 0; g < n_groups; g++) {
        int64_t cnt = 0;
        for (int64_t i = 0; i < b->nlive; i++)
            if (b->t[b->live[i]].group == (uint8_t)g) cnt++;
        bw_uv(w, (uint64_t)cnt);
        if (cnt == 0) continue;
        SeedItem *items = (SeedItem *)malloc(sizeof(SeedItem) * (size_t)cnt);
        int64_t  *col   = (int64_t *)malloc(sizeof(int64_t) * (size_t)cnt);
        if (!items || !col) { free(items); free(col); return -1; }
        int64_t k = 0;
        for (int64_t i = 0; i < b->nlive; i++) {
            const BookEnt *e = &b->t[b->live[i]];
            if (e->group == (uint8_t)g) {
                items[k].key = e->key;
                for (int sc = 0; sc < n_state_cols; sc++) items[k].vals[sc] = e->curr[sc];
                k++;
            }
        }
        qsort(items, (size_t)cnt, sizeof(SeedItem), cmp_seed_key);
        /* Keys stored as first key + monotonic gaps (lane-coded!) */
        bw_sv(w, items[0].key);
        for (int64_t j = 0; j + 1 < cnt; j++) col[j] = wdiff(wdiff(items[j + 1].key, items[j].key), 1);
        if (enc_lane_int(w, col, NULL, 0, NULL, 1, cnt - 1, 0, profile) < 0) {
            free(items); free(col); return -1;
        }
        for (int sc = 0; sc < n_state_cols; sc++) {
            for (int64_t j = 0; j < cnt; j++) col[j] = items[j].vals[sc];
            if (enc_lane_int(w, col, NULL, 0, NULL, 1, cnt, 1, profile) < 0) {
                free(items); free(col); return -1;
            }
        }
        free(items);
        free(col);
    }
    return w->err ? -1 : 0;
}

/* Read block-start BookHT snapshot seed and populate BookHT + BBO bitsets.
   Every resting level was set by a child row of an earlier block, so the seed holds at most
   `child_before` levels in all; a larger count is damage (and would cost memory out of all proportion
   to the bytes that claim it). */
static int bht_read_seed(BufR *r, BookHT *b, int n_groups, int n_state_cols, int skip_only, int64_t child_before) {
    if (!skip_only) bht_reset(b);
    uint64_t total = 0;
    for (int g = 0; g < n_groups; g++) {
        uint64_t cnt = br_uv(r);
        if (r->err || cnt > (1ULL << 24)) return -1;
        total += cnt;
        if (child_before < 0 || total > (uint64_t)child_before) return -1;
        if (cnt == 0) continue;
        int64_t k0 = br_sv(r);
        if (r->err) return -1;
        if (skip_only) {
            if (skip_lane(r) < 0) return -1;
            for (int sc = 0; sc < n_state_cols; sc++) if (skip_lane(r) < 0) return -1;
            continue;
        }
        int64_t *keys = (int64_t *)malloc(sizeof(int64_t) * (size_t)cnt);
        int64_t *vals = (int64_t *)malloc(sizeof(int64_t) * (size_t)cnt * (size_t)n_state_cols);
        if (!keys || !vals) { free(keys); free(vals); return -1; }
        keys[0] = k0;
        if (cnt > 1) {
            if (dec_lane_int(r, keys + 1, NULL, 0, NULL, 1, (int64_t)cnt - 1, NULL) < 0) {
                free(keys); free(vals); return -1;
            }
            for (uint64_t j = 1; j < cnt; j++) keys[j] = wadd(keys[j - 1], wadd(keys[j], 1));
        } else {
            if (skip_lane(r) < 0) { free(keys); free(vals); return -1; }
        }
        for (int sc = 0; sc < n_state_cols; sc++) {
            if (dec_lane_int(r, vals + (size_t)sc * cnt, NULL, 0, NULL, 1, (int64_t)cnt, NULL) < 0) {
                free(keys); free(vals); return -1;
            }
        }
        for (uint64_t j = 0; j < cnt; j++) {
            BookEnt *e = bht_get_or_insert(b, (uint8_t)g, keys[j]);
            if (!e) { free(keys); free(vals); return -1; }
            for (int sc = 0; sc < n_state_cols; sc++) {
                e->curr[sc] = vals[(size_t)sc * cnt + j];
                e->prev[sc] = 0;
            }
            bht_sync_live(b, e);
        }
        if (g < 2) bht_rebuild_side_bbo(b, g);
        free(keys);
        free(vals);
    }
    return 0;
}

/* Extract top `depth` resting (px, qty) pairs for side `g` (0=bid, 1=ask) using TZCNT on bbo_bits first! */
static void bht_extract_top_k(const BookHT *b, int g, int depth, int64_t *out_px, int64_t *out_qty) {
    int got = 0;
    if (b->has_best[g]) {
        for (int w = 0; w < 4 && got < depth; w++) {
            uint64_t m = b->bbo_bits[g][w];
            while (m && got < depth) {
                int bit = __builtin_ctzll(m);
                int d = (w << 6) + bit;
                int64_t px = (g == 0) ? wdiff(b->best_px[g], d) : wadd(b->best_px[g], d);
                BookEnt *e = bht_find(b, (uint8_t)g, px);
                if (e && e->curr[0] > 0) {
                    out_px[got]  = px;
                    out_qty[got] = e->curr[0];
                    got++;
                }
                m &= m - 1;
            }
        }
        /* Rare fallback if top-K extends beyond 256 ticks from best_px */
        if (got < depth) {
            /* One pass over the resting levels, keeping the best (depth - got) that lie beyond the window
               in a small sorted buffer. Distances are unsigned so prices near the int64 limits are safe. */
            int base = got;
            for (int64_t i = 0; i < b->nlive; i++) {
                const BookEnt *e = &b->t[b->live[i]];
                if (e->group != (uint8_t)g) continue;
                uint64_t d = (g == 0) ? (uint64_t)b->best_px[g] - (uint64_t)e->key
                                      : (uint64_t)e->key - (uint64_t)b->best_px[g];
                if (d < 256) continue; /* inside the window: already emitted above */
                int j = got;
                if (got == depth) {
                    int64_t worst = out_px[depth - 1];
                    if (g == 0 ? e->key <= worst : e->key >= worst) continue;
                    j = depth - 1;
                } else {
                    got++;
                }
                while (j > base && (g == 0 ? out_px[j - 1] < e->key : out_px[j - 1] > e->key)) {
                    out_px[j] = out_px[j - 1]; out_qty[j] = out_qty[j - 1]; j--;
                }
                out_px[j] = e->key; out_qty[j] = e->curr[0];
            }
        }
    }
    for (; got < depth; got++) {
        out_px[got]  = INT64_MIN;
        out_qty[got] = 0;
    }
}

static int cmp_i64_asc(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return x < y ? -1 : (x > y ? 1 : 0);
}

/* Point w at the previous run (n prices at r), sorted in the group's direction; -2 without memory */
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
    return 0;
}

/* G of mode 3 for the row after q: q's distance to the nearest previous price strictly beyond it, else 1 */
static inline int64_t prev_walk_gap(PrevWalk *w, int64_t q) {
    const int64_t *r = w->r;
    const int64_t n = w->n;
    const int down = w->dir < 0;
    int64_t j;
    if (w->started && (down ? q <= w->lastq : q >= w->lastq)) {
        j = w->j; /* q moved away from the best: the first price beyond it is not before the last one */
    } else {
        int64_t lo = 0, hi = n; /* the prices beyond q are a suffix of r */
        while (lo < hi) {
            int64_t mid = lo + (hi - lo) / 2;
            if (down ? r[mid] < q : r[mid] > q) hi = mid; else lo = mid + 1;
        }
        j = lo;
    }
    while (j < n && !(down ? r[j] < q : r[j] > q)) j++;
    w->j = j;
    w->lastq = q;
    w->started = 1;
    if (j >= n) return 1;
    return (int64_t)(down ? (uint64_t)q - (uint64_t)r[j] : (uint64_t)r[j] - (uint64_t)q);
}

/* Writer: mode 3 residuals of a block's prices px (child rows, per message the groups in order) */
static int ladder_prev_residuals(const AuraSchema *s, const int64_t *px, int64_t *const *gc, const int64_t *init_px,
                                 int64_t n_parent, int64_t *res) {
    int64_t lead[AURA_MAX_GROUPS] = {0}, prev_pos[AURA_MAX_GROUPS] = {0}, prev_cnt[AURA_MAX_GROUPS] = {0};
    uint8_t has[AURA_MAX_GROUPS] = {0};
    PrevWalk w = {0};
    int64_t pos = 0;
    for (int64_t m = 0; m < n_parent; m++) {
        for (int g = 0; g < s->num_groups; g++) {
            int64_t cnt = gc[g][m];
            if (cnt <= 0) continue;
            int dir = s->group_dirs[g];
            if (dir == 0) dir = (g == 0 && s->num_groups >= 2) ? -1 : 1;
            const int64_t *p = px + pos;
            res[pos] = has[g] ? (dir < 0 ? wdiff(lead[g], p[0]) : wdiff(p[0], lead[g])) : wdiff(p[0], init_px[g]);
            if (cnt > 1 && prev_walk_set(&w, px + prev_pos[g], prev_cnt[g], dir) < 0) { free(w.tmp); return -2; }
            for (int64_t k = 1; k < cnt; k++) {
                int64_t gap = dir < 0 ? wdiff(p[k - 1], p[k]) : wdiff(p[k], p[k - 1]);
                res[pos + k] = wdiff(gap, prev_walk_gap(&w, p[k - 1]));
            }
            lead[g] = p[0];
            has[g] = 1;
            prev_pos[g] = pos;
            prev_cnt[g] = cnt;
            pos += cnt;
        }
    }
    free(w.tmp);
    return 0;
}

/* One run of a mode 3 block: p[0] is set; the later prices from residuals r against the previous run R (in
   the group's direction, falling when `down`). A run that lists the previous run's levels again (the common
   snapshot) is R itself: with R strictly ordered, p[0] == R[0] and every residual 0, each walk lands on the
   next level of R. Otherwise a cursor walks R, moving back by binary search when a price moves back. */
static inline __attribute__((always_inline)) int prev_run(const int64_t *R, int64_t nR, int strict, const int64_t *r,
                                                         int64_t *p, int64_t cnt, const int down) {
    if (strict && cnt <= nR && p[0] == R[0]) {
        int64_t acc = 0;
        for (int64_t k = 1; k < cnt; k++) acc |= r[k];
        if (!acc) { memcpy(p + 1, R + 1, sizeof(int64_t) * (size_t)(cnt - 1)); return 1; }
    }
    int64_t j = 0; /* the first row starts the cursor at the top of R (rows usually start near its best) */
    int64_t lastq = p[0];
    int started = 1;
    for (int64_t k = 1; k < cnt; k++) {
        int64_t q = p[k - 1];
        if (k == 1) lastq = q;
        if (!started || (down ? q > lastq : q < lastq)) {
            int64_t lo = 0, hi = nR;
            while (lo < hi) {
                int64_t mid = lo + (hi - lo) / 2;
                if (down ? R[mid] < q : R[mid] > q) hi = mid; else lo = mid + 1;
            }
            j = lo;
            started = 1;
        }
        while (j < nR && (down ? R[j] >= q : R[j] <= q)) j++;
        lastq = q;
        int64_t G = j < nR ? (int64_t)(down ? (uint64_t)q - (uint64_t)R[j] : (uint64_t)R[j] - (uint64_t)q) : 1;
        int64_t step = wadd(r[k], G);
        p[k] = down ? wdiff(q, step) : wadd(q, step);
    }
    return 0;
}

/* The prices of one run of group g (cnt rows at px + pos) from its residuals */
static inline int prev_rebuild_run(PrevState *st, int g, int dir, const int64_t *res, int64_t *px, int64_t pos,
                                   int64_t cnt, int64_t init_px_g) {
    const int64_t *r = res + pos;
    int64_t *p = px + pos;
    p[0] = st->has[g] ? (dir < 0 ? wdiff(st->lead[g], r[0]) : wadd(st->lead[g], r[0])) : wadd(init_px_g, r[0]);
    int copied = 0;
    if (cnt > 1) {
        const int64_t *R = px + st->prev_pos[g];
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
        copied = dir < 0 ? prev_run(R, nR, strict, r, p, cnt, 1) : prev_run(R, nR, strict, r, p, cnt, 0);
    }
    st->known[g] = (uint8_t)copied; /* a copy of a strictly ordered run is one too */
    st->lead[g] = p[0];
    st->has[g] = 1;
    st->prev_pos[g] = pos;
    st->prev_cnt[g] = cnt;
    return 0;
}

/* Reader: the prices of a mode 3 block from its residuals (the inverse of ladder_prev_residuals) */
static int ladder_prev_prices(const AuraSchema *s, const int64_t *res, int64_t *px, int64_t *const *gc,
                              const int64_t *init_px, int64_t n_parent) {
    PrevState st;
    memset(&st, 0, sizeof(st));
    int dirs[AURA_MAX_GROUPS];
    for (int g = 0; g < s->num_groups; g++) {
        int dir = s->group_dirs[g];
        dirs[g] = dir ? dir : ((g == 0 && s->num_groups >= 2) ? -1 : 1);
    }
    int64_t pos = 0;
    for (int64_t m = 0; m < n_parent; m++) {
        for (int g = 0; g < s->num_groups; g++) {
            int64_t cnt = gc[g][m];
            if (cnt <= 0) continue;
            if (prev_rebuild_run(&st, g, dirs[g], res, px, pos, cnt, init_px[g]) < 0) { free(st.w.tmp); return -2; }
            pos += cnt;
        }
    }
    free(st.w.tmp);
    return 0;
}
