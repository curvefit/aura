/* book_replay.c: book replay on decode: seed parsing, the dense and flat replays, the snapshot merge replay and
   the ladder lead prices of mode 2.
   May call: util, isa, lane_decode, book.
   docs/SPEC.md: 7.2-7.7.
   Included by the unity file csrc/aura.c twice on x86-64: the baseline pass and the AVX2 pass. */

/* The book seed of 7.4, checked as bht_read_seed checks it, into ws->seed_buf (keys and values per group) */
static int seed_parse(BufR *r, WorkerScratch *ws, int n_groups, int n_state_cols, int64_t child_before) {
    uint64_t total = 0;
    int64_t used = 0;
    for (int g = 0; g < n_groups; g++) {
        uint64_t cnt = br_uv(r);
        if (r->err || cnt > (1ULL << 24)) return -1;
        total += cnt;
        if (child_before < 0 || total > (uint64_t)child_before) return -1;
        ws->seed_off[g] = used;
        ws->seed_cnt[g] = (int64_t)cnt;
        if (cnt == 0) continue;
        int64_t need = used + (int64_t)cnt * (1 + n_state_cols);
        if (ws->seed_cap < need) {
            int64_t ncap = need < 4096 ? 4096 : need + need / 2;
            int64_t *nb = (int64_t *)realloc(ws->seed_buf, sizeof(int64_t) * (size_t)ncap);
            if (!nb) return -2;
            ws->seed_buf = nb;
            ws->seed_cap = ncap;
        }
        int64_t *keys = ws->seed_buf + used;
        keys[0] = br_sv(r);
        if (r->err) return -1;
        if (cnt > 1) {
            if (dec_lane_int(r, keys + 1, NULL, 0, NULL, 1, (int64_t)cnt - 1, NULL) < 0) return -1;
            for (uint64_t j = 1; j < cnt; j++) keys[j] = wadd(keys[j - 1], wadd(keys[j], 1));
        } else if (skip_lane(r) < 0) {
            return -1;
        }
        for (int sc = 0; sc < n_state_cols; sc++)
            if (dec_lane_int(r, keys + (size_t)cnt * (1 + sc), NULL, 0, NULL, 1, (int64_t)cnt, NULL) < 0) return -1;
        used = need;
    }
    return 0;
}

/* A parsed seed into the BookHT, as bht_read_seed loads it */
static int seed_to_bht(const WorkerScratch *ws, BookHT *b, int n_groups, int n_state_cols) {
    bht_reset(b);
    for (int g = 0; g < n_groups; g++) {
        int64_t cnt = ws->seed_cnt[g];
        if (cnt == 0) continue;
        const int64_t *keys = ws->seed_buf + ws->seed_off[g];
        for (int64_t j = 0; j < cnt; j++) {
            BookEnt *e = bht_get_or_insert(b, (uint8_t)g, keys[j]);
            if (!e) return -1;
            for (int sc = 0; sc < n_state_cols; sc++) {
                e->curr[sc] = keys[cnt * (1 + sc) + j];
                e->prev[sc] = 0;
            }
            bht_sync_live(b, e);
        }
        if (g < 2) bht_rebuild_side_bbo(b, g);
    }
    return 0;
}

/* STATE replay (7.2, 7.3) of a block without snapshot messages into direct-indexed arrays: entry (g, key) is
   index g * span + key - lo of one array per state column for `curr` and one for `prev`, so there is no
   hashing and no table to grow, and the rows go by in one loop (each row's group from a byte per row, built
   without a branch per group run). Used when the keys of the block and its seed span a narrow range (the
   work to clear the arrays stays proportional to the rows); otherwise the caller replays with the BookHT. A
   block with snapshots also goes to the BookHT, which keeps the list of resting levels that clearing needs.
   Returns 1 when done, 0 when the block does not qualify, -2 when out of memory. */
/* How wide (in ticks) the flat-array books of dense_replay and flat_replay may get before a block replays with
   the BookHT. A window costs its bytes to clear (and in flat_replay to copy when it grows): per tick and group
   two 8-byte values per state column, a 4-byte generation stamp in a block with snapshot messages and a bit of
   the resting bitmap. The limits are bytes, set by the hardware and the block's rows, not by any data:
   - FLAT_ROW_BYTES per row of the block and its seed: 128 bytes are four 32-byte (AVX2-wide) stores, about 4
     cycles on a core that stores 32 bytes per cycle (Zen 3, Skylake), against the 40 or more cycles a row costs
     in the BookHT, so clearing the window never costs more than the rows it saves;
   - at least FLAT_L2_BYTES whatever the rows: a window the size of the per-core L2 cache (512 KiB on Zen 3; 256
     KiB to 2 MiB on current x86-64 and arm64 cores) clears at L2 speed, about 16,000 cycles a block;
   - at most FLAT_L3_BYTES, the shared last-level cache of the target CPU (32 MiB on the Ryzen 7 5800X): past it
     a level not touched lately is a DRAM miss and the BookHT, whose memory follows the levels in use and not
     the price range, does better. It also caps what a hostile file can make a worker allocate. */
#define FLAT_ROW_BYTES 128
#define FLAT_L2_BYTES  (512LL << 10)
#define FLAT_L3_BYTES  (32LL << 20)
static int64_t flat_max_span(int ng, int n_state_cols, int stamps, int64_t rows) {
    int64_t bits = (int64_t)ng * (128 * n_state_cols + 32 * stamps + 1); /* per tick of the window */
    int64_t budget = rows < FLAT_L3_BYTES / FLAT_ROW_BYTES ? rows * FLAT_ROW_BYTES : FLAT_L3_BYTES;
    if (budget < FLAT_L2_BYTES) budget = FLAT_L2_BYTES;
    return budget * 8 / bits;
}

/* The highest set bit below k (-1 if none) and the lowest set bit above k (sp if none) of a level bitmap */
static inline int64_t occ_prev(const uint64_t *bm, int64_t k) {
    int64_t w = k >> 6;
    uint64_t m = bm[w] & ((1ULL << (k & 63)) - 1);
    while (!m) {
        if (w == 0) return -1;
        m = bm[--w];
    }
    return (w << 6) + 63 - __builtin_clzll(m);
}
static inline int64_t occ_next(const uint64_t *bm, int64_t k, int64_t sp) {
    int64_t k1 = k + 1, nw = (sp + 63) >> 6;
    if (k1 >= sp) return sp;
    int64_t w = k1 >> 6;
    uint64_t m = bm[w] & (~0ULL << (k1 & 63));
    while (!m) {
        if (++w >= nw) return sp;
        m = bm[w];
    }
    return (w << 6) + __builtin_ctzll(m);
}

static int dense_replay(const AuraSchema *s, WorkerScratch *ws, int64_t n_parent, int64_t n_child,
                        int64_t *const *gc, const int64_t *keys, int n_state_cols, int64_t *const *sres,
                        uint8_t *const *sspc, int64_t *const *sout,
                        const DepthSink *view, int64_t p_row0, double p10_px, double p10_qt) {
    const int ng = s->num_groups;
    if (n_child <= 0 || n_state_cols < 1) return 0;
    int64_t lo = keys[0], hi = keys[0];
    for (int64_t i = 1; i < n_child; i++) {
        lo = keys[i] < lo ? keys[i] : lo;
        hi = keys[i] > hi ? keys[i] : hi;
    }
    int64_t seed_total = 0;
    for (int g = 0; g < ng; g++) {
        const int64_t *sk = ws->seed_buf + ws->seed_off[g];
        for (int64_t j = 0; j < ws->seed_cnt[g]; j++) {
            lo = sk[j] < lo ? sk[j] : lo;
            hi = sk[j] > hi ? sk[j] : hi;
        }
        seed_total += ws->seed_cnt[g];
    }
    uint64_t span = (uint64_t)hi - (uint64_t)lo + 1; /* exact: lo <= hi */
    if (span == 0 || span > (uint64_t)flat_max_span(ng, n_state_cols, 0, n_child + seed_total)) return 0;
    const int64_t sp = (int64_t)span, len = sp * ng; /* one column's entries of all groups */
    int64_t need = len * 2 * n_state_cols;
    if (ws->dense_cap < need) {
        int64_t *nb = (int64_t *)realloc(ws->dense_buf, sizeof(int64_t) * (size_t)need);
        if (!nb) return -2;
        ws->dense_buf = nb;
        ws->dense_cap = need;
    }
    if (ws->grp_cap < n_child + 8) {
        uint8_t *nb = (uint8_t *)realloc(ws->grp_buf, (size_t)n_child + 8);
        if (!nb) return -2;
        ws->grp_buf = nb;
        ws->grp_cap = n_child + 8;
    }
    memset(ws->dense_buf, 0, sizeof(int64_t) * (size_t)need);
    for (int g = 0; g < ng; g++) {
        const int64_t *sk = ws->seed_buf + ws->seed_off[g];
        int64_t cnt = ws->seed_cnt[g];
        for (int64_t j = 0; j < cnt; j++) {
            int64_t idx = g * sp + (int64_t)((uint64_t)sk[j] - (uint64_t)lo);
            for (int sc = 0; sc < n_state_cols; sc++) ws->dense_buf[2 * len * sc + idx] = sk[cnt * (1 + sc) + j];
        }
    }
    /* the group of every row: 8 bytes per group run whatever its length (the next run overwrites the spill) */
    uint8_t *grp = ws->grp_buf;
    int64_t pos = 0;
    for (int64_t m = 0; m < n_parent; m++)
        for (int g = 0; g < ng; g++) {
            int64_t cnt = gc[g][m];
            uint64_t v = 0x0101010101010101ULL * (uint64_t)g;
            memcpy(grp + pos, &v, 8);
            if (cnt > 8) memset(grp + pos + 8, g, (size_t)(cnt - 8));
            pos += cnt;
        }
    if (view) {
        /* The depth view (7.7) after every message: groups 0 and 1 keep a bitmap of their resting levels and
           their best one, and the k best levels are the next set bits from there. State column 0 goes
           message by message for it; the others below as without a view. */
        const int64_t nw = ((sp + 63) >> 6) + 1; /* one spare word: occ_prev(., sp) reads word sp / 64 */
        if (ws->occ_cap < 2 * nw) {
            uint64_t *nb = (uint64_t *)realloc(ws->occ_buf, sizeof(uint64_t) * (size_t)(2 * nw));
            if (!nb) return -2;
            ws->occ_buf = nb;
            ws->occ_cap = 2 * nw;
        }
        uint64_t *occ[2] = {ws->occ_buf, ws->occ_buf + nw};
        memset(ws->occ_buf, 0, sizeof(uint64_t) * (size_t)(2 * nw));
        int64_t *curr = ws->dense_buf, *prev = curr + len;
        for (int g = 0; g < 2 && g < ng; g++) {
            const int64_t *sk = ws->seed_buf + ws->seed_off[g];
            for (int64_t j = 0; j < ws->seed_cnt[g]; j++) {
                int64_t k = (int64_t)((uint64_t)sk[j] - (uint64_t)lo);
                uint64_t bit = 1ULL << (k & 63);
                occ[g][k >> 6] = curr[g * sp + k] > 0 ? (occ[g][k >> 6] | bit) : (occ[g][k >> 6] & ~bit);
            }
        }
        int64_t best0 = occ_prev(occ[0], sp), best1 = occ_next(occ[1], -1, sp); /* -1 / sp: side empty */
        const int32_t dk = view->depth_k, dcap = dk <= 64 ? dk : 64;
        const int64_t *rr = sres[0];
        const uint8_t *cc = sspc[0];
        int64_t *oo = sout[0];
        int64_t row = 0;
        for (int64_t m = 0; m < n_parent; m++) {
            int64_t cm = 0;
            for (int g = 0; g < ng; g++) cm += gc[g][m];
            for (int64_t i = row; i < row + cm; i++) {
                int g = grp[i];
                int64_t k = (int64_t)((uint64_t)keys[i] - (uint64_t)lo), idx = (int64_t)g * sp + k;
                uint8_t spc = cc[i];
                int64_t cur = curr[idx], prv = prev[idx];
                int64_t nv = wadd(cur, rr[i]);
                nv = spc == 1 ? 0 : nv;
                nv = spc == 2 ? prv : nv;
                nv = spc == 3 ? cur : nv;
                prev[idx] = spc == 3 ? prv : cur;
                curr[idx] = nv;
                if (oo) oo[i] = nv;
                if (g < 2) {
                    uint64_t bit = 1ULL << (k & 63), *w = &occ[g][k >> 6];
                    if (nv > 0) {
                        *w |= bit;
                        if (g == 0 && k > best0) best0 = k;
                        if (g == 1 && k < best1) best1 = k;
                    } else {
                        *w &= ~bit;
                        if (g == 0 && k == best0) best0 = occ_prev(occ[0], k);
                        if (g == 1 && k == best1) best1 = occ_next(occ[1], k, sp);
                    }
                }
            }
            row += cm;
            int64_t base = (p_row0 + m) * dk;
            for (int g = 0; g < 2; g++) {
                int64_t k = g == 0 ? best0 : best1;
                void *opx = g == 0 ? view->bid_px : view->ask_px, *oqt = g == 0 ? view->bid_qty : view->ask_qty;
                for (int32_t d = 0; d < dcap; d++) {
                    int have = g == 0 ? k >= 0 : k < sp;
                    int64_t pv = have ? (int64_t)((uint64_t)lo + (uint64_t)k) : INT64_MIN;
                    int64_t qv = have ? curr[(int64_t)g * sp + k] : 0;
                    if (view->as_float) {
                        ((double *)opx)[base + d] = pv == INT64_MIN ? NAN : (double)pv / p10_px;
                        ((double *)oqt)[base + d] = (double)qv / p10_qt;
                    } else {
                        ((int64_t *)opx)[base + d] = pv;
                        ((int64_t *)oqt)[base + d] = qv;
                    }
                    if (have) k = g == 0 ? occ_prev(occ[0], k) : occ_next(occ[1], k, sp);
                }
            }
        }
    }
    for (int sc = view ? 1 : 0; sc < n_state_cols; sc++) {
        if (sc > 0 && !sres[sc]) continue;
        /* state columns are independent of each other given the keys: one pass per column */
        int64_t *curr = ws->dense_buf + 2 * len * sc, *prev = curr + len;
        const int64_t *rr = sres[sc];
        const uint8_t *cc = sspc[sc];
        int64_t *oo = sout[sc];
        for (int64_t i = 0; i < n_child; i++) {
            int64_t idx = (int64_t)grp[i] * sp + (int64_t)((uint64_t)keys[i] - (uint64_t)lo);
            uint8_t spc = cc[i];
            int64_t cur = curr[idx], prv = prev[idx];
            int64_t nv = wadd(cur, rr[i]);
            nv = spc == 1 ? 0 : nv;
            nv = spc == 2 ? prv : nv;
            nv = spc == 3 ? cur : nv;
            prev[idx] = spc == 3 ? prv : cur;
            curr[idx] = nv;
            if (oo) oo[i] = nv;
        }
    }
    return 1;
}

/* The flat-array book of flat_replay: per group g and state column sc the current and the previous value of
   the level at key lo + idx, at g * sp + idx; per group a bitmap of the resting levels (curr[0] > 0) and their
   number; the best (highest resting) index of group 0 and the best (lowest) of group 1; and, in a block with
   snapshot messages, the snapshot generation that last touched each level. lo is a multiple of 64 and so is
   sp, so the window grows by whole bitmap words. */
#ifndef AURA_VARIANT /* types and data: once, in the baseline pass (see csrc/aura.c) */
typedef struct {
    int64_t   lo, sp, nw, len;   /* window [lo, lo + sp); nw bitmap words per group (one spare); len = ng * sp */
    int       ng, S;
    int64_t  *v;                 /* column sc: curr at v + 2 * sc * len, prev at v + (2 * sc + 1) * len */
    uint64_t *occ;               /* group g at occ + g * nw */
    uint32_t *gen;               /* ng * sp stamps, or NULL; a block has at most 2^24 messages (block_target is
                                    checked when the file opens), so 32-bit generations never wrap in a block */
    int64_t   rest[AURA_MAX_GROUPS];
    int64_t   best0, best1;      /* -1 / sp: the side has no resting level */
} FlatBook;
#endif

static size_t flat_bytes(int ng, int S, int64_t sp, int64_t nw, int stamps) {
    return sizeof(int64_t) * (size_t)(2 * S) * (size_t)ng * (size_t)sp + sizeof(uint64_t) * (size_t)ng * (size_t)nw +
           (stamps ? sizeof(uint32_t) * (size_t)ng * (size_t)sp : 0);
}

/* (Re)lay the book over [lo, lo + sp) (lo, sp multiples of 64, covering the old window), keeping its levels.
   The book always lives in ws->flat_buf. -2 when out of memory. */
static int flat_place(FlatBook *b, WorkerScratch *ws, int64_t lo, int64_t sp, int stamps) {
    int64_t nw = (sp >> 6) + 1, len = (int64_t)b->ng * sp;
    size_t need = flat_bytes(b->ng, b->S, sp, nw, stamps);
    int fresh = b->v == NULL;
    void *buf;
    if (fresh && ws->flat_cap >= need) {
        buf = ws->flat_buf;
    } else if (fresh) {
        buf = realloc(ws->flat_buf, need);
        if (!buf) return -2;
        ws->flat_buf = buf;
        ws->flat_cap = need;
    } else {
        buf = malloc(need);
        if (!buf) return -2;
    }
    memset(buf, 0, need);
    int64_t *v = (int64_t *)buf;
    uint64_t *occ = (uint64_t *)(void *)(v + (size_t)(2 * b->S) * (size_t)len);
    uint32_t *gen = stamps ? (uint32_t *)(void *)(occ + (size_t)b->ng * (size_t)nw) : NULL;
    if (fresh) {
        b->best0 = -1;
        b->best1 = sp;
    } else {
        int64_t off = (int64_t)((uint64_t)b->lo - (uint64_t)lo); /* >= 0, a multiple of 64 */
        for (int a = 0; a < 2 * b->S; a++)
            for (int g = 0; g < b->ng; g++)
                memcpy(v + (size_t)a * len + (size_t)g * sp + off, b->v + (size_t)a * b->len + (size_t)g * b->sp,
                       sizeof(int64_t) * (size_t)b->sp);
        for (int g = 0; g < b->ng; g++) {
            memcpy(occ + (size_t)g * nw + (off >> 6), b->occ + (size_t)g * b->nw, sizeof(uint64_t) * (size_t)(b->sp >> 6));
            if (gen) memcpy(gen + (size_t)g * sp + off, b->gen + (size_t)g * b->sp, sizeof(uint32_t) * (size_t)b->sp);
        }
        b->best0 = b->best0 >= 0 ? b->best0 + off : -1;
        b->best1 = b->best1 < b->sp ? b->best1 + off : sp;
        free(ws->flat_buf); /* the old window */
        ws->flat_buf = buf;
        ws->flat_cap = need;
    }
    b->lo = lo; b->sp = sp; b->nw = nw; b->len = len;
    b->v = v; b->occ = occ; b->gen = gen;
    return 0;
}

/* Window [lo, lo + sp) around [kmin, kmax] with `margin` on both sides, lo and sp multiples of 64 (whole bitmap
   words); 0 when it does not fit int64 or max_sp ticks. */
static int flat_window(int64_t kmin, int64_t kmax, int64_t margin, int64_t max_sp, int64_t *lo, int64_t *sp) {
    __int128 l = (__int128)kmin - margin, h = (__int128)kmax + margin;
    l -= ((l % 64) + 64) % 64;                         /* down to a multiple of 64 */
    __int128 n = h - l + 1;
    n += (64 - n % 64) % 64;
    if (l < INT64_MIN || l + n - 1 > INT64_MAX || n > max_sp) return 0;
    *lo = (int64_t)l;
    *sp = (int64_t)n;
    return 1;
}

/* The window grown to hold key k, with half the old width again on both sides (so it at least doubles and the
   copies of all grows together cost about the last window), less where that would pass max_sp; 0 when k
   itself does not fit, -2 when out of memory */
static int flat_grow(FlatBook *b, WorkerScratch *ws, int64_t k, int64_t max_sp) {
    int64_t top = b->lo + (b->sp - 1); /* the window fits int64, lo + sp may not */
    int64_t kmin = k < b->lo ? k : b->lo, kmax = k > top ? k : top;
    int64_t lo, sp, lo2, sp2;
    if (!flat_window(kmin, kmax, 0, max_sp, &lo, &sp)) return 0;
    int64_t more = (max_sp - sp) / 2 < b->sp / 2 ? (max_sp - sp) / 2 : b->sp / 2;
    if (more >= 64 && flat_window(kmin, kmax, more - 64, max_sp, &lo2, &sp2)) { /* - 64: room for the rounding */
        lo = lo2;
        sp = sp2;
    }
    int rc = flat_place(b, ws, lo, sp, b->gen != NULL);
    return rc < 0 ? rc : 1;
}

/* next_gap of 7.5 (bht_next_gap) on the flat book: from price p of side g, moving away from the best, the
   distance to the next resting level within 255 ticks of the best, else 1 */
static inline int64_t flat_next_gap(const FlatBook *b, int g, int64_t p) {
    int64_t best = g == 0 ? b->best0 : b->best1;
    if (g == 0 ? best < 0 : best >= b->sp) return 1;
    int64_t bp = (int64_t)((uint64_t)b->lo + (uint64_t)best), d;
    if ((g == 0) ? __builtin_sub_overflow(bp, p, &d) : __builtin_sub_overflow(p, bp, &d)) return 1;
    if (d >= 255 || d < -(1LL << 40)) return 1;
    int64_t from = d < 0 ? 0 : d + 1;
    const uint64_t *bm = b->occ + (size_t)g * b->nw;
    if (g == 0) {
        int64_t top = best - from;            /* the highest index a next level can have */
        if (top < 0) return 1;
        int64_t r = occ_prev(bm, top + 1);
        return (r >= 0 && best - r <= 255) ? (best - r) - d : 1;
    }
    int64_t r = occ_next(bm, best + from - 1, b->sp);
    return (r < b->sp && r - best <= 255) ? (r - best) - d : 1;
}

/* The whole replay of 7.2 on the flat book, for the blocks dense_replay does not take: ladder modes 0 and 1
   (prices rebuilt here, from the flat book's best prices and next_gap) and blocks with snapshot messages (each
   touched level stamped with the snapshot's generation, and clearing walks only the resting levels). Writes
   the prices (modes 0 and 1), the state columns asked for (sout) and the depth view (view). The window starts
   at the block's keys (when known) or the seed and first prices, and grows as keys come; a block whose keys
   would need more than flat_max_span ticks returns 0 and the caller replays it with the BookHT from the start
   (outputs written so far are written again there). Returns 1 when done, 0 to fall back, -2 when out of memory. */
static int flat_replay(const AuraSchema *s, WorkerScratch *ws, int64_t n_parent, int64_t n_child,
                       int64_t *const *gc, int rebuild_px, int ladder_mode, int64_t *px, const int64_t *lres,
                       const int64_t *init_px, const int64_t *keys, const int64_t *snapv, int n_state_cols,
                       int64_t *const *sres, uint8_t *const *sspc, int64_t *const *sout,
                       const DepthSink *view, int64_t p_row0, double p10_px, double p10_qt) {
    const int ng = s->num_groups, S = n_state_cols;
    if (n_child <= 0 || S < 1 || ng < 1) return 0;
    int has_snap = 0;
    if (snapv) for (int64_t m = 0; m < n_parent && !has_snap; m++) has_snap = snapv[m] != 0;
    int64_t seed_total = 0, kmin = INT64_MAX, kmax = INT64_MIN;
    for (int g = 0; g < ng; g++) {
        const int64_t *sk = ws->seed_buf + ws->seed_off[g];
        for (int64_t j = 0; j < ws->seed_cnt[g]; j++) {
            kmin = sk[j] < kmin ? sk[j] : kmin;
            kmax = sk[j] > kmax ? sk[j] : kmax;
        }
        seed_total += ws->seed_cnt[g];
    }
    if (!rebuild_px) { /* keys known: the exact window */
        for (int64_t i = 0; i < n_child; i++) {
            kmin = keys[i] < kmin ? keys[i] : kmin;
            kmax = keys[i] > kmax ? keys[i] : kmax;
        }
    } else {
        for (int g = 0; g < ng; g++) { /* each group's first price of the block (init_px), if it has rows */
            int any = 0;
            for (int64_t m = 0; m < n_parent && !any; m++) any = gc[g][m] > 0;
            if (!any) continue;
            kmin = init_px[g] < kmin ? init_px[g] : kmin;
            kmax = init_px[g] > kmax ? init_px[g] : kmax;
        }
    }
    if (kmin > kmax) return 0;
    const int64_t max_sp = flat_max_span(ng, S, has_snap, n_child + seed_total);
    FlatBook B = {0};
    B.ng = ng; B.S = S;
    int64_t lo, sp;
    if (!flat_window(kmin, kmax, 0, max_sp, &lo, &sp)) return 0;
    if (flat_place(&B, ws, lo, sp, has_snap) < 0) return -2;
    int rc = 1;

    /* the seed: values, resting bitmap and counts, best of groups 0 and 1 */
    for (int g = 0; g < ng; g++) {
        const int64_t *sk = ws->seed_buf + ws->seed_off[g];
        int64_t cnt = ws->seed_cnt[g];
        for (int64_t j = 0; j < cnt; j++) {
            int64_t idx = (int64_t)((uint64_t)sk[j] - (uint64_t)B.lo), e = (int64_t)g * B.sp + idx;
            for (int sc = 0; sc < S; sc++) B.v[(size_t)(2 * sc) * B.len + e] = sk[cnt * (1 + sc) + j];
        }
        for (int64_t j = 0; j < cnt; j++) {
            int64_t idx = (int64_t)((uint64_t)sk[j] - (uint64_t)B.lo);
            uint64_t *w = &B.occ[(size_t)g * B.nw + (idx >> 6)], bit = 1ULL << (idx & 63);
            int r = B.v[(int64_t)g * B.sp + idx] > 0;
            if (r && !(*w & bit)) { *w |= bit; B.rest[g]++; }
            if (!r && (*w & bit)) { *w &= ~bit; B.rest[g]--; }
        }
    }
    B.best0 = occ_prev(B.occ, B.sp);
    B.best1 = ng > 1 ? occ_next(B.occ + B.nw, -1, B.sp) : B.sp;

    int64_t lead[AURA_MAX_GROUPS] = {0};
    uint8_t has_lead[AURA_MAX_GROUPS] = {0};
    int dirs[AURA_MAX_GROUPS];
    for (int g = 0; g < ng; g++) {
        dirs[g] = s->group_dirs[g];
        if (dirs[g] == 0) dirs[g] = (g == 0 && ng >= 2) ? -1 : 1;
    }
    uint32_t genv = 0;
    const int32_t dk = view ? view->depth_k : 0, dcap = dk <= 64 ? dk : 64;
    int64_t pos = 0;
    for (int64_t m = 0; m < n_parent; m++) {
        int is_snap = snapv && snapv[m] != 0;
        genv += (uint32_t)is_snap;
        /* a snapshot's stale levels per group: resting at its start and not touched by it */
        int64_t stale[AURA_MAX_GROUPS];
        if (is_snap)
            for (int g = 0; g < ng; g++) stale[g] = B.rest[g];
        for (int g = 0; g < ng; g++) {
            int64_t cnt = gc[g][m];
            if (cnt <= 0) continue;
            if (rebuild_px) {
                int64_t *p = px + pos, r0 = lres[pos];
                int hb = g == 0 ? B.best0 >= 0 : (g == 1 && B.best1 < B.sp);
                if (g < 2 && hb) {
                    int64_t bp = (int64_t)((uint64_t)B.lo + (uint64_t)(g == 0 ? B.best0 : B.best1));
                    p[0] = g == 0 ? wdiff(bp, r0) : wadd(bp, r0);
                } else if (has_lead[g]) {
                    p[0] = dirs[g] < 0 ? wdiff(lead[g], r0) : wadd(lead[g], r0);
                } else {
                    p[0] = wadd(init_px[g], r0);
                }
                lead[g] = p[0];
                has_lead[g] = 1;
                for (int64_t k = 1; k < cnt; k++) {
                    int64_t pg = (ladder_mode == 1 && g < 2) ? flat_next_gap(&B, g, p[k - 1]) : 1;
                    p[k] = dirs[g] < 0 ? wdiff(p[k - 1], wadd(lres[pos + k], pg)) : wadd(p[k - 1], wadd(lres[pos + k], pg));
                }
            }
            for (int64_t k = 0; k < cnt; k++) {
                int64_t i = pos + k;
                uint64_t ui = (uint64_t)keys[i] - (uint64_t)B.lo;
                if (ui >= (uint64_t)B.sp) {
                    int grc = flat_grow(&B, ws, keys[i], max_sp);
                    if (grc <= 0) { rc = grc; goto done; }
                    ui = (uint64_t)keys[i] - (uint64_t)B.lo;
                }
                int64_t idx = (int64_t)ui, e = (int64_t)g * B.sp + idx;
                uint64_t *w = &B.occ[(size_t)g * B.nw + (idx >> 6)], bit = 1ULL << (idx & 63);
                if (is_snap) { /* first touch: the level is as it was when the message began */
                    stale[g] -= B.gen[e] != genv && (*w & bit);
                    B.gen[e] = genv;
                }
                int64_t nv0 = 0;
                for (int sc = 0; sc < S; sc++) {
                    if (sc > 0 && !sres[sc]) continue;
                    int64_t *cp = B.v + (size_t)(2 * sc) * B.len + e, *pp = cp + B.len;
                    uint8_t spc = sspc[sc][i];
                    int64_t cur = *cp, prv = *pp;
                    int64_t nv = wadd(cur, sres[sc][i]);
                    nv = spc == 1 ? 0 : nv;
                    nv = spc == 2 ? prv : nv;
                    nv = spc == 3 ? cur : nv;
                    *pp = spc == 3 ? prv : cur;
                    *cp = nv;
                    if (sout[sc]) sout[sc][i] = nv;
                    if (sc == 0) nv0 = nv;
                }
                if (nv0 > 0) {
                    B.rest[g] += !(*w & bit);
                    *w |= bit;
                    if (g == 0 && idx > B.best0) B.best0 = idx;
                    if (g == 1 && idx < B.best1) B.best1 = idx;
                } else {
                    B.rest[g] -= (*w & bit) != 0;
                    *w &= ~bit;
                    if (g == 0 && idx == B.best0) B.best0 = occ_prev(B.occ, idx);
                    if (g == 1 && idx == B.best1) B.best1 = occ_next(B.occ + B.nw, idx, B.sp);
                }
            }
            pos += cnt;
        }
        if (is_snap) {
            /* 7.6: every resting level not touched by this message, in any group, is cleared; walk the resting
               levels only (from the best outward on the two sides), and only until the group's stale levels are
               gone: a snapshot that lists the whole book has none, and its best prices are already exact */
            for (int g = 0; g < ng; g++) {
                if (stale[g] <= 0) continue;
                uint64_t *bm = B.occ + (size_t)g * B.nw;
                int64_t k, nb = g == 1 ? B.sp : -1;
                if (g == 0) k = B.best0;
                else if (g == 1) k = B.best1;
                else k = occ_next(bm, -1, B.sp);
                while (stale[g] > 0 && k >= 0 && k < B.sp) {
                    int64_t e = (int64_t)g * B.sp + k, nxt = g == 0 ? occ_prev(bm, k) : occ_next(bm, k, B.sp);
                    if (B.gen[e] != genv) {
                        for (int sc = 0; sc < S; sc++) {
                            int64_t *cp = B.v + (size_t)(2 * sc) * B.len + e;
                            cp[B.len] = *cp;
                            *cp = 0;
                        }
                        bm[k >> 6] &= ~(1ULL << (k & 63));
                        B.rest[g]--;
                        stale[g]--;
                    } else if (g == 0 && nb < 0) {
                        nb = k;   /* the first survivor from the top: the new best bid */
                    } else if (g == 1 && nb == B.sp) {
                        nb = k;   /* from the bottom: the new best ask */
                    }
                    k = nxt;
                }
                /* no survivor seen yet: the next resting level (all that remain survive), or none */
                if (g == 0) B.best0 = nb >= 0 ? nb : (k >= 0 && k < B.sp ? k : -1);
                if (g == 1) B.best1 = nb < B.sp ? nb : (k >= 0 && k < B.sp ? k : B.sp);
            }
        }
        if (dk > 0) {
            int64_t base = (p_row0 + m) * dk;
            for (int g = 0; g < 2; g++) {
                int64_t k = g == 0 ? B.best0 : (ng > 1 ? B.best1 : B.sp);
                const uint64_t *bm = B.occ + (size_t)(g < ng ? g : 0) * B.nw;
                void *opx = g == 0 ? view->bid_px : view->ask_px, *oqt = g == 0 ? view->bid_qty : view->ask_qty;
                for (int32_t d = 0; d < dcap; d++) {
                    int have = g == 0 ? k >= 0 : (ng > 1 && k < B.sp);
                    int64_t pv = have ? (int64_t)((uint64_t)B.lo + (uint64_t)k) : INT64_MIN;
                    int64_t qv = have ? B.v[(int64_t)g * B.sp + k] : 0;
                    if (view->as_float) {
                        ((double *)opx)[base + d] = pv == INT64_MIN ? NAN : (double)pv / p10_px;
                        ((double *)oqt)[base + d] = (double)qv / p10_qt;
                    } else {
                        ((int64_t *)opx)[base + d] = pv;
                        ((int64_t *)oqt)[base + d] = qv;
                    }
                    if (have) k = g == 0 ? occ_prev(bm, k) : occ_next(bm, k, B.sp);
                }
            }
        }
    }
done:
    return rc;
}

#ifndef AURA_NO_SNAP_REPLAY
/* ---- Snapshot replay -----------------------------------------------------------------------------------
   In a block of a two-sided price book (GROUP_PRICE) whose messages are all snapshots, the book after each
   message holds exactly that message's resting levels (7.6). snap_replay keeps those levels of each side as
   arrays in book order (best first) and merges every snapshot against them, instead of a hash lookup per
   level and a bitmap search per ladder step. What no longer rests is parked in a flat window (SnapPark: the
   FlatBook of flat_replay, indexed by price - lo, without stamps): an entry is written when its level stops
   resting (evicted, wiped or never positive) and read when a snapshot lists a price that does not rest, so
   later rows of that price see the same curr/prev as in the generic replay. Results are identical to the
   generic replay (7.2-7.6). It needs each side's rows strictly in book order (bids falling, asks rising),
   which snapshots have, and the parked prices inside flat_max_span; otherwise it returns 1 and the caller
   replays the block with flat_replay (or the BookHT) from its seed. */
#ifndef AURA_VARIANT /* types and data: once, in the baseline pass (see csrc/aura.c) */
typedef struct {
    int64_t *p, *c[MAX_STATE_COLS], *v[MAX_STATE_COLS]; /* price, curr and prev of each state column */
    int64_t  n;
} SnapSide;

typedef struct {
    WorkerScratch *ws;
    int            nsc;
    SnapSide       sd[2][2]; /* [side][generation] */
} SnapBook;
#endif

static void snap_point(SnapBook *b, int64_t *buf, int64_t cap) {
    int nf = 1 + 2 * b->nsc;
    for (int g = 0; g < 2; g++)
        for (int h = 0; h < 2; h++) {
            int64_t *base = buf + (size_t)((g * 2 + h) * nf) * (size_t)cap;
            SnapSide *s = &b->sd[g][h];
            s->p = base;
            for (int sc = 0; sc < b->nsc; sc++) {
                s->c[sc] = base + (size_t)(1 + sc) * (size_t)cap;
                s->v[sc] = base + (size_t)(1 + b->nsc + sc) * (size_t)cap;
            }
        }
}

/* Room for `need` levels in every array, keeping what they hold */
static int snap_reserve(SnapBook *b, int64_t need) {
    WorkerScratch *ws = b->ws;
    if (need <= ws->snap_cap) return 0;
    int64_t cap = ws->snap_cap < 64 ? 64 : ws->snap_cap;
    while (cap < need) cap *= 2;
    int nf = 1 + 2 * b->nsc;
    int64_t *nb = (int64_t *)malloc(sizeof(int64_t) * (size_t)(4 * nf) * (size_t)cap);
    if (!nb) return -1;
    SnapBook old = *b;
    snap_point(b, nb, cap);
    for (int g = 0; g < 2; g++)
        for (int h = 0; h < 2; h++) {
            SnapSide *o = &old.sd[g][h], *s = &b->sd[g][h];
            s->n = o->n;
            if (!o->n) continue;
            memcpy(s->p, o->p, sizeof(int64_t) * (size_t)o->n);
            for (int sc = 0; sc < b->nsc; sc++) {
                memcpy(s->c[sc], o->c[sc], sizeof(int64_t) * (size_t)o->n);
                memcpy(s->v[sc], o->v[sc], sizeof(int64_t) * (size_t)o->n);
            }
        }
    free(ws->snap_buf);
    ws->snap_buf = nb;
    ws->snap_cap = cap;
    return 0;
}

/* The levels that do not rest, by price: the flat window of flat_replay (both groups, curr and prev of every
   state column; its bitmap is not used), laid out at the first level parked and grown as prices come, up to
   max_sp ticks (flat_max_span). A price outside the window was never parked: curr = prev = 0. */
#ifndef AURA_VARIANT /* types and data: once, in the baseline pass (see csrc/aura.c) */
typedef struct {
    FlatBook       fb;
    WorkerScratch *ws;
    int64_t        max_sp;
} SnapPark;
#endif

/* A level that stops resting: its values go to the window, where a later row of that price finds them.
   1 when the window would pass max_sp (the caller falls back), -2 when out of memory. */
static int snap_park(SnapPark *pk, int g, int64_t px, int nsc, const int64_t *curr, const int64_t *prev) {
    FlatBook *b = &pk->fb;
    if (!b->v) {
        int64_t lo, sp;
        if (!flat_window(px, px, 0, pk->max_sp, &lo, &sp)) return 1;
        if (flat_place(b, pk->ws, lo, sp, 0) < 0) return -2;
    }
    uint64_t ui = (uint64_t)px - (uint64_t)b->lo;
    if (ui >= (uint64_t)b->sp) {
        int grc = flat_grow(b, pk->ws, px, pk->max_sp);
        if (grc <= 0) return grc < 0 ? -2 : 1;
        ui = (uint64_t)px - (uint64_t)b->lo;
    }
    int64_t e = (int64_t)g * b->sp + (int64_t)ui;
    for (int sc = 0; sc < nsc; sc++) {
        b->v[(size_t)(2 * sc) * b->len + e] = curr[sc];
        b->v[(size_t)(2 * sc + 1) * b->len + e] = prev[sc];
    }
    return 0;
}

static inline void snap_find(const SnapPark *pk, int g, int64_t px, int nsc, int64_t *curr, int64_t *prev) {
    const FlatBook *b = &pk->fb;
    uint64_t ui = (uint64_t)px - (uint64_t)b->lo;
    if (!b->v || ui >= (uint64_t)b->sp) {
        for (int sc = 0; sc < nsc; sc++) curr[sc] = prev[sc] = 0;
        return;
    }
    int64_t e = (int64_t)g * b->sp + (int64_t)ui;
    for (int sc = 0; sc < nsc; sc++) {
        curr[sc] = b->v[(size_t)(2 * sc) * b->len + e];
        prev[sc] = b->v[(size_t)(2 * sc + 1) * b->len + e];
    }
}

static inline int snap_evict(SnapPark *pk, int g, const SnapSide *o, int64_t j, int nsc) {
    int64_t z[MAX_STATE_COLS] = {0}, pv[MAX_STATE_COLS];
    for (int sc = 0; sc < nsc; sc++) pv[sc] = o->c[sc][j];
    return snap_park(pk, g, o->p[j], nsc, z, pv);
}

#ifndef AURA_VARIANT /* types and data: once, in the baseline pass (see csrc/aura.c) */
typedef struct {
    const AuraSchema *s;
    int64_t           n_parent, n_child;
    int64_t *const   *gc;            /* group counts of the block */
    const int64_t    *ladder_res;
    int               ladder_mode;
    const int64_t    *init_px;
    int               nsc;
    int64_t *const   *state_res;
    uint8_t *const   *state_spc;
    int64_t          *px_out;        /* the ladder column's values */
    int64_t          *st_out[MAX_STATE_COLS]; /* the state columns that are kept (else NULL) */
    const DepthSink  *dsink;
    int64_t           p_row0;
    double            p10_px, p10_qt;
    int               rebuild3;      /* mode 3 prices not rebuilt yet: rebuild each run before merging it */
} SnapJob;
#endif

/* better(a, b): a is nearer the best price than b on side g (bids: higher, asks: lower) */
#define SNAP_BETTER(g, a, b) ((g) == 0 ? (a) > (b) : (a) < (b))

/* One side of one snapshot message: rebuild its prices (7.5) and merge its rows with the old side o into w.
   The merge pointer j is the first old level not nearer the best than the current price, so before row k it is
   the first old level strictly beyond row k-1: the next resting level that next_gap looks for. Returns 1 when
   the rows are not strictly in book order. */
static inline __attribute__((always_inline)) int snap_side(SnapPark *pk, const SnapJob *J, const int g,
                                                          const SnapSide *o, SnapSide *w, int64_t pos,
                                                          int64_t cnt, int64_t px0, const int walk3) {
    const int nsc = J->nsc, dir = J->s->group_dirs[g] ? J->s->group_dirs[g] : (g == 0 ? -1 : 1);
    const int walk = J->ladder_mode == 1 && o->n > 0;
    /* modes 2 and 3: the prices were rebuilt without the book; walk3: mode 3 prices rebuilt here, against the
       old side o, which then holds exactly the side's previous run (all of it rested) */
    const int ready = J->ladder_mode >= 2 && !walk3;
    const int64_t no = o->n, *op = o->p, best = no ? o->p[0] : 0;
    int64_t *px = J->px_out + pos;
    const int64_t *lr = J->ladder_res + pos;
    int64_t j = 0, nn = 0, p = px0;
    if (nsc == 1) {
        const int64_t *oc = o->c[0], *ov = o->v[0];
        int64_t *wpx = w->p, *wc = w->c[0], *wv = w->v[0];
        const uint8_t *sp = J->state_spc[0] + pos;
        const int64_t *sr = J->state_res[0] + pos;
        int64_t *so = J->st_out[0] ? J->st_out[0] + pos : NULL;
        if (no == cnt && (ready || (g == 0) == (dir < 0))) {
            /* The common snapshot: the same levels as before (prices rebuilt already, or every residual 0: in
               walk mode all inside the window, in gap mode one tick apart), and all still resting. Then the
               prices are the old ones and every row matches its old level. */
            int same;
            if (walk3) {
                int64_t acc = 0;
                for (int64_t k = 1; k < cnt; k++) acc |= lr[k];
                same = acc == 0 && px0 == op[0];
            } else if (ready) {
                same = !memcmp(px, op, sizeof(int64_t) * (size_t)cnt);
            } else {
                int64_t acc = 0;
                for (int64_t k = 0; k < cnt; k++) acc |= lr[k];
                uint64_t far = g == 0 ? (uint64_t)best - (uint64_t)op[cnt - 1] : (uint64_t)op[cnt - 1] - (uint64_t)best;
                same = acc == 0 && (walk ? far <= 255 : far == (uint64_t)(cnt - 1));
            }
            if (same) {
                int64_t bad = 0;
                for (int64_t k = 0; k < cnt; k++) {
                    uint8_t spc = sp[k];
                    int64_t c = oc[k], v = ov[k];
                    int64_t nv = wadd(c, sr[k]);
                    nv = spc == 1 ? 0 : nv;
                    nv = spc == 2 ? v : nv;
                    nv = spc == 3 ? c : nv;
                    wc[k] = nv;
                    wv[k] = spc == 3 ? v : c;
                    bad |= nv <= 0;
                }
                if (!bad) {
                    memcpy(px, op, sizeof(int64_t) * (size_t)cnt);
                    memcpy(wpx, op, sizeof(int64_t) * (size_t)cnt);
                    if (so) memcpy(so, wc, sizeof(int64_t) * (size_t)cnt);
                    w->n = cnt;
                    return 0;
                }
            }
        }
        for (int64_t k = 0; k < cnt; k++) {
            if (k > 0) {
                int64_t q = p;
                if (ready) {
                    p = px[k];
                } else if (walk3) { /* j: the first old level strictly beyond q */
                    int64_t G = j < no ? (int64_t)(dir < 0 ? (uint64_t)q - (uint64_t)op[j] : (uint64_t)op[j] - (uint64_t)q) : 1;
                    p = dir < 0 ? wdiff(q, wadd(lr[k], G)) : wadd(q, wadd(lr[k], G));
                } else {
                    int64_t pg = 1, d;
                    if (walk && j < no &&
                        !((g == 0) ? __builtin_sub_overflow(best, q, &d) : __builtin_sub_overflow(q, best, &d)) &&
                        d < 255 && d >= -(1LL << 40)) {
                        uint64_t dist = g == 0 ? (uint64_t)best - (uint64_t)op[j] : (uint64_t)op[j] - (uint64_t)best;
                        if (dist <= 255) pg = (int64_t)dist - d;
                    }
                    p = dir < 0 ? wdiff(q, wadd(lr[k], pg)) : wadd(q, wadd(lr[k], pg));
                }
                if (!SNAP_BETTER(g, q, p)) return 1;
            }
            px[k] = p;
            while (j < no && SNAP_BETTER(g, op[j], p)) {
                int erc = snap_evict(pk, g, o, j, 1);
                if (erc) return erc;
                j++;
            }
            int64_t c, v;
            if (j < no && op[j] == p) {
                c = oc[j]; v = ov[j]; j++;
            } else {
                snap_find(pk, g, p, 1, &c, &v);
            }
            uint8_t spc = sp[k];
            int64_t nv = wadd(c, sr[k]);
            nv = spc == 1 ? 0 : nv;
            nv = spc == 2 ? v : nv;
            nv = spc == 3 ? c : nv;
            int64_t np = spc == 3 ? v : c;
            if (so) so[k] = nv;
            if (nv > 0) {
                wpx[nn] = p; wc[nn] = nv; wv[nn] = np; nn++;
            } else {
                int prc = snap_park(pk, g, p, 1, &nv, &np);
                if (prc) return prc;
            }
        }
    } else {
        for (int64_t k = 0; k < cnt; k++) {
            if (k > 0) {
                int64_t q = p;
                if (ready) {
                    p = px[k];
                } else if (walk3) { /* j: the first old level strictly beyond q */
                    int64_t G = j < no ? (int64_t)(dir < 0 ? (uint64_t)q - (uint64_t)op[j] : (uint64_t)op[j] - (uint64_t)q) : 1;
                    p = dir < 0 ? wdiff(q, wadd(lr[k], G)) : wadd(q, wadd(lr[k], G));
                } else {
                    int64_t pg = 1, d;
                    if (walk && j < no &&
                        !((g == 0) ? __builtin_sub_overflow(best, q, &d) : __builtin_sub_overflow(q, best, &d)) &&
                        d < 255 && d >= -(1LL << 40)) {
                        uint64_t dist = g == 0 ? (uint64_t)best - (uint64_t)op[j] : (uint64_t)op[j] - (uint64_t)best;
                        if (dist <= 255) pg = (int64_t)dist - d;
                    }
                    p = dir < 0 ? wdiff(q, wadd(lr[k], pg)) : wadd(q, wadd(lr[k], pg));
                }
                if (!SNAP_BETTER(g, q, p)) return 1;
            }
            px[k] = p;
            while (j < no && SNAP_BETTER(g, op[j], p)) {
                int erc = snap_evict(pk, g, o, j, nsc);
                if (erc) return erc;
                j++;
            }
            int64_t cv[MAX_STATE_COLS], pv[MAX_STATE_COLS];
            cv[0] = pv[0] = 0;
            if (j < no && op[j] == p) {
                for (int sc = 0; sc < nsc; sc++) { cv[sc] = o->c[sc][j]; pv[sc] = o->v[sc][j]; }
                j++;
            } else {
                snap_find(pk, g, p, nsc, cv, pv);
            }
            for (int sc = 0; sc < nsc; sc++) {
                uint8_t spc = J->state_spc[sc][pos + k];
                int64_t c = cv[sc], v = pv[sc];
                int64_t nv = wadd(c, J->state_res[sc][pos + k]);
                nv = spc == 1 ? 0 : nv;
                nv = spc == 2 ? v : nv;
                nv = spc == 3 ? c : nv;
                pv[sc] = spc == 3 ? v : c;
                cv[sc] = nv;
                if (J->st_out[sc]) J->st_out[sc][pos + k] = nv;
            }
            if (cv[0] > 0) {
                w->p[nn] = p;
                for (int sc = 0; sc < nsc; sc++) { w->c[sc][nn] = cv[sc]; w->v[sc][nn] = pv[sc]; }
                nn++;
            } else {
                int prc = snap_park(pk, g, p, nsc, cv, pv);
                if (prc) return prc;
            }
        }
    }
    for (; j < no; j++) {
        int erc = snap_evict(pk, g, o, j, nsc);
        if (erc) return erc;
    }
    w->n = nn;
    return 0;
}

static int snap_replay_runs(WorkerScratch *ws, const SnapJob *J, PrevState *st);

static int snap_replay(WorkerScratch *ws, const SnapJob *J) {
    PrevState st;
    memset(&st, 0, sizeof(st));
    int rc = snap_replay_runs(ws, J, &st);
    free(st.w.tmp);
    return rc;
}

static int snap_replay_runs(WorkerScratch *ws, const SnapJob *J, PrevState *st) {
    const int nsc = J->nsc;
    SnapBook B;
    B.ws = ws;
    B.nsc = nsc;
    memset(B.sd, 0, sizeof(B.sd));
    /* The seed (7.4, parsed by seed_parse: keys ascending, curr per state column, prev 0): every entry goes to
       the parked window, as the generic replay holds it, and its resting levels (curr > 0) to the sides */
    int64_t nlive[2] = {0, 0}, seed_total = 0, kmin = INT64_MAX, kmax = INT64_MIN;
    for (int g = 0; g < 2; g++) {
        const int64_t *sk = ws->seed_buf + ws->seed_off[g];
        int64_t cnt = ws->seed_cnt[g];
        for (int64_t j = 0; j < cnt; j++) {
            if (j > 0 && sk[j] <= sk[j - 1]) return 1; /* not strictly ascending (wrapped keys): not a book order */
            nlive[g] += sk[cnt + j] > 0;
            kmin = sk[j] < kmin ? sk[j] : kmin;
            kmax = sk[j] > kmax ? sk[j] : kmax;
        }
        seed_total += cnt;
    }
    SnapPark pk;
    memset(&pk, 0, sizeof(pk));
    pk.fb.ng = 2;
    pk.fb.S = nsc;
    pk.ws = ws;
    pk.max_sp = flat_max_span(2, nsc, 0, J->n_child + seed_total);
    if (seed_total > 0) {
        int64_t lo, sp;
        if (!flat_window(kmin, kmax, 0, pk.max_sp, &lo, &sp)) return 1;
        if (flat_place(&pk.fb, ws, lo, sp, 0) < 0) return -2;
    }
    int64_t need = nlive[0] > nlive[1] ? nlive[0] : nlive[1];
    if (ws->snap_cap < 64 || ws->snap_cap < need) {
        if (snap_reserve(&B, need < 64 ? 64 : need) < 0) return -2;
    } else {
        snap_point(&B, ws->snap_buf, ws->snap_cap);
    }
    int cur[2] = {0, 0};
    for (int g = 0; g < 2; g++) {
        const int64_t *sk = ws->seed_buf + ws->seed_off[g];
        int64_t cnt = ws->seed_cnt[g], q = 0;
        SnapSide *o = &B.sd[g][0];
        for (int64_t i = 0; i < cnt; i++) {
            int64_t j = g == 0 ? cnt - 1 - i : i; /* book order: bids highest first, asks lowest first */
            int64_t e = (int64_t)g * pk.fb.sp + (int64_t)((uint64_t)sk[j] - (uint64_t)pk.fb.lo);
            for (int sc = 0; sc < nsc; sc++) pk.fb.v[(size_t)(2 * sc) * pk.fb.len + e] = sk[cnt * (1 + sc) + j];
            if (sk[cnt + j] <= 0) continue;
            o->p[q] = sk[j];
            for (int sc = 0; sc < nsc; sc++) { o->c[sc][q] = sk[cnt * (1 + sc) + j]; o->v[sc][q] = 0; }
            q++;
        }
        o->n = q;
    }

    int64_t lead[2] = {0, 0};
    int has_lead[2] = {0, 0};
    int fresh[2] = {0, 0}; /* mode 3: the side's arrays hold exactly its previous run in this block */
    const int32_t dk = J->dsink ? J->dsink->depth_k : 0;
    int64_t pos = 0;
    for (int64_t m = 0; m < J->n_parent; m++) {
        for (int g = 0; g < 2; g++) {
            int64_t cnt = J->gc[g][m];
            SnapSide *o = &B.sd[g][cur[g]];
            if (cnt > 0) {
                if (cnt > ws->snap_cap) {
                    if (snap_reserve(&B, cnt) < 0) return -2;
                    o = &B.sd[g][cur[g]];
                }
                int dir = J->s->group_dirs[g] ? J->s->group_dirs[g] : (g == 0 ? -1 : 1);
                int64_t r0 = J->ladder_res[pos], px0;
                /* mode 3 rebuilt here: inside the merge when the old side is the previous run (fresh), else first */
                int w3 = J->rebuild3 && fresh[g];
                if (J->rebuild3 && !w3 &&
                    prev_rebuild_run(st, g, dir, J->ladder_res, J->px_out, pos, cnt, J->init_px[g]) < 0)
                    return -2;
                if (w3) px0 = st->has[g] ? (dir < 0 ? wdiff(st->lead[g], r0) : wadd(st->lead[g], r0))
                                         : wadd(J->init_px[g], r0);
                else if (J->ladder_mode >= 2) px0 = J->px_out[pos];
                else if (o->n > 0) px0 = g == 0 ? wdiff(o->p[0], r0) : wadd(o->p[0], r0);
                else if (has_lead[g]) px0 = dir < 0 ? wdiff(lead[g], r0) : wadd(lead[g], r0);
                else px0 = wadd(J->init_px[g], r0);
                lead[g] = px0;
                has_lead[g] = 1;
                int rc = w3 ? (g == 0 ? snap_side(&pk, J, 0, o, &B.sd[g][cur[g] ^ 1], pos, cnt, px0, 1)
                                      : snap_side(&pk, J, 1, o, &B.sd[g][cur[g] ^ 1], pos, cnt, px0, 1))
                            : (g == 0 ? snap_side(&pk, J, 0, o, &B.sd[g][cur[g] ^ 1], pos, cnt, px0, 0)
                                      : snap_side(&pk, J, 1, o, &B.sd[g][cur[g] ^ 1], pos, cnt, px0, 0));
                if (rc) return rc;
                if (w3) { /* what prev_rebuild_run would have left: this run, strictly ordered (checked) */
                    st->lead[g] = J->px_out[pos];
                    st->has[g] = 1;
                    st->prev_pos[g] = pos;
                    st->prev_cnt[g] = cnt;
                    st->known[g] = st->rsorted[g] = st->rstrict[g] = 1;
                }
                fresh[g] = B.sd[g][cur[g] ^ 1].n == cnt; /* every row rests: the new side is this run */
                cur[g] ^= 1;
                pos += cnt;
            } else {
                for (int64_t j = 0; j < o->n; j++) {
                    int erc = snap_evict(&pk, g, o, j, nsc);
                    if (erc) return erc;
                }
                o->n = 0;
                fresh[g] = 0;
            }
        }
        if (dk > 0) {
            const DepthSink *ds = J->dsink;
            int32_t dcap = dk <= 64 ? dk : 64;
            int64_t base = (J->p_row0 + m) * dk;
            for (int g = 0; g < 2; g++) {
                const SnapSide *o = &B.sd[g][cur[g]];
                void *opx = g ? ds->ask_px : ds->bid_px, *oqt = g ? ds->ask_qty : ds->bid_qty;
                for (int32_t d = 0; d < dcap; d++) {
                    int have = d < o->n;
                    int64_t ppx = have ? o->p[d] : INT64_MIN, pq = have ? o->c[0][d] : 0;
                    if (ds->as_float) {
                        ((double *)opx)[base + d] = have ? (double)ppx / J->p10_px : NAN;
                        ((double *)oqt)[base + d] = (double)pq / J->p10_qt;
                    } else {
                        ((int64_t *)opx)[base + d] = ppx;
                        ((int64_t *)oqt)[base + d] = pq;
                    }
                }
            }
        }
    }
    return 0;
}

#endif /* AURA_NO_SNAP_REPLAY */

/* One group run of ladder mode 2 (lead_run8): price p0 on row 0, then each row one tick plus its residual past
   the one before, negated by nm (all ones) for a falling side. Writes 8 rows whatever cnt is (the caller has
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

/* Ladder mode 2 (7.5): every group run's first price against the group's lead price (init_px before the
   group's first row), the later rows one tick plus their residual past the row before; no book involved.
   Runs are short and groups empty at random, so each run writes 8 prices without a branch on its count
   (the next run overwrites the spill) and only longer runs loop. `res` must have 8 readable items past
   n_child; `px` is written only below n_child. */
static inline __attribute__((always_inline)) void
ladder_lead_prices_t(const AuraSchema *s, const int64_t *res, int64_t *px, int64_t *const *gc, const int64_t *init_px,
                     int64_t n_parent, int64_t n_child, LeadRun8Fn lead_run8) {
    uint64_t lead[AURA_MAX_GROUPS], neg[AURA_MAX_GROUPS];
    uint8_t has[AURA_MAX_GROUPS] = {0};
    const int ng = s->num_groups;
    for (int g = 0; g < ng; g++) {
        int dir = s->group_dirs[g];
        if (dir == 0) dir = (g == 0 && ng >= 2) ? -1 : 1;
        neg[g] = dir < 0 ? ~0ULL : 0; /* x -> (x ^ neg) - neg negates for falling prices */
        lead[g] = (uint64_t)init_px[g];
    }
    int64_t pos = 0, m = 0;
    if (ng == 2) {
        /* a book's two sides: leads in registers, one message per step while both runs have room */
        uint64_t l0 = lead[0], l1 = lead[1], f0 = 0, f1 = 0; /* f: the side's negate mask once it has a lead */
        const uint64_t m0 = neg[0], m1 = neg[1];
        const int64_t *g0 = gc[0], *g1 = gc[1];
        uint8_t h0 = 0, h1 = 0;
        for (; m < n_parent; m++) {
            int64_t c0 = g0[m], c1 = g1[m];
            if (pos + c0 + 16 > n_child) break; /* the rest row by row, below */
            uint64_t p = l0 + (((uint64_t)res[pos] ^ f0) - f0);
            lead_run8(res + pos, (uint64_t *)px + pos, c0, p, m0);
            l0 = c0 > 0 ? p : l0;
            h0 |= (uint8_t)(c0 > 0);
            f0 = h0 ? m0 : 0;
            pos += c0;
            p = l1 + (((uint64_t)res[pos] ^ f1) - f1);
            lead_run8(res + pos, (uint64_t *)px + pos, c1, p, m1);
            l1 = c1 > 0 ? p : l1;
            h1 |= (uint8_t)(c1 > 0);
            f1 = h1 ? m1 : 0;
            pos += c1;
        }
        lead[0] = l0;
        lead[1] = l1;
        has[0] = h0;
        has[1] = h1;
    }
    for (; m < n_parent; m++) {
        for (int g = 0; g < ng; g++) {
            int64_t cnt = gc[g][m];
            const int64_t *r = res + pos;
            uint64_t ng_ = has[g] ? neg[g] : 0; /* before the first lead: init_px + r[0] */
            uint64_t p0 = lead[g] + (((uint64_t)r[0] ^ ng_) - ng_);
            uint64_t nm = neg[g];
            if (pos + 8 <= n_child) {
                lead_run8(r, (uint64_t *)px + pos, cnt, p0, nm);
            } else if (cnt > 0) {
                uint64_t *o = (uint64_t *)px + pos, c = 0;
                o[0] = p0;
                for (int64_t k = 1; k < cnt; k++) { c += (uint64_t)r[k] + 1; o[k] = p0 + ((c ^ nm) - nm); }
            }
            lead[g] = cnt > 0 ? p0 : lead[g];
            has[g] |= (uint8_t)(cnt > 0);
            pos += cnt;
        }
    }
}

/* ladder_lead_prices_t compiled for each variant (lead_run8 is a constant there, so it inlines) */
#if defined(AURA_X86) && !defined(AURA_VARIANT) /* hand-written kernels: once, in the baseline pass */
static AURA_TGT_AVX2 void ladder_lead_prices_avx2(const AuraSchema *s, const int64_t *res, int64_t *px,
                                                  int64_t *const *gc, const int64_t *init_px, int64_t n_parent,
                                                  int64_t n_child) {
    ladder_lead_prices_t(s, res, px, gc, init_px, n_parent, n_child, lead_run8_avx2);
}
#endif
static void ladder_lead_prices(const AuraSchema *s, const int64_t *res, int64_t *px, int64_t *const *gc,
                               const int64_t *init_px, int64_t n_parent, int64_t n_child) {
#if defined(AURA_X86)
    if (isa() >= ISA_AVX2) { ladder_lead_prices_avx2(s, res, px, gc, init_px, n_parent, n_child); return; }
#endif
    ladder_lead_prices_t(s, res, px, gc, init_px, n_parent, n_child, lead_run8_scalar);
}
