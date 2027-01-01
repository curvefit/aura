/* predictors.c: predictors and contexts: null handling of nullable columns, the integer product, reference
   shift, per-key state (KEY_STEP, KEY_STATE), float expressions, context counts, and the block context builder
   (build_column_ctx).
   May call: util, schema.
   docs/SPEC.md: 4.4, 5.1-5.3.
   Included by the unity file csrc/aura.c twice on x86-64: the baseline pass and the AVX2 pass (decode side). */

/* Null handling for nullable columns (BYTES16 carries its own null lane; LADDER/STATE reject NULLABLE):
   - Both sides forward-fill the value under a null (0 before the first valid row of a block), so a
     nullable column is a well-defined reference/context for later columns.
   - RAW and DIFF mark nulls in-band with a special symbol in the value lane.
   - Every other predictor stores a separate 0/1 null lane immediately before its value lane and predicts
     over the forward-filled values, so e.g. STEP costs nothing extra on a null row. */
static inline int column_null_lane(const AuraColumn *sl) {
    if (!(sl->column_flags & AURA_COL_NULLABLE) || (sl->column_flags & AURA_COL_OMIT_WHEN_ZERO)) return 0;
    if (sl->phys_kind == AURA_KIND_BYTES16) return 0;
    switch (sl->pred_op) {
        case AURA_OP_STEP: case AURA_OP_GRID: case AURA_OP_SIGNED_STEP: case AURA_OP_FLIP:
        case AURA_OP_DIFF_PREV: case AURA_OP_CLAMP_HI: case AURA_OP_CLAMP_LO: case AURA_OP_PRODUCT:
        case AURA_OP_KEY_STEP: case AURA_OP_KEY_STATE: case AURA_OP_DELTA_DIFF: case AURA_OP_FLOAT_EXPR:
        case AURA_OP_FOLLOW:
            return 1;
        default:
            return 0;
    }
}
static inline void null_fill(int64_t *x, const uint8_t *nl, int64_t n, int forward) {
    int64_t last = 0;
    if (forward) { for (int64_t k = 0; k < n; k++) { if (nl[k]) x[k] = last; else last = x[k]; } }
    else         { for (int64_t k = 0; k < n; k++) if (nl[k]) x[k] = 0; }
}

/* Deterministic integer product prediction: round(a * b / 10^shift), or 0 on overflow */
static inline int64_t eval_product_pred(int64_t a, int64_t b, int shift) {
    int64_t p64;
    if (__builtin_expect(!__builtin_mul_overflow(a, b, &p64), 1)) {
        if (shift == 0) {
            if (p64 < (INT64_MIN / 2) || p64 > (INT64_MAX / 2)) return 0;
            return p64;
        }
        if (shift > 0 && shift <= 19) {
            uint64_t half = P10U[shift] >> 1;
            if (p64 >= 0) {
                uint64_t u = (uint64_t)p64;
                if (u <= UINT64_MAX - half) return (int64_t)u64_div_p10(u + half, shift);
            } else {
                uint64_t u = uabs64(p64);
                if (u <= UINT64_MAX - half) return (int64_t)(0ULL - u64_div_p10(u + half, shift));
            }
        }
    }
    __int128 prod = (__int128)a * (__int128)b;
    if (shift > 0) {
        if (shift > 19) return 0;
        __int128 div = (__int128)P10U[shift];
        __int128 half = div / 2;
        prod = (prod >= 0) ? ((prod + half) / div) : ((prod - half) / div);
    } else if (shift < 0) {
        int up = -shift;
        if (up > 19) return 0;
        if (__builtin_mul_overflow(prod, (__int128)P10U[up], &prod)) return 0;
    }
    if (prod < (__int128)(INT64_MIN / 2) || prod > (__int128)(INT64_MAX / 2)) return 0;
    return (int64_t)prod;
}

static inline int op_has_ref_shift(uint8_t op) {
    return op == AURA_OP_DIFF || op == AURA_OP_DIFF_PREV || op == AURA_OP_CLAMP_HI || op == AURA_OP_CLAMP_LO ||
           op == AURA_OP_PRODUCT || op == AURA_OP_DELTA_DIFF;
}

static inline int64_t scale10(int64_t v, int k) {
    if (k == 0) return v;
    if (k > 0) return (int64_t)((uint64_t)v * P10U[k]);
    uint64_t h = P10U[-k] >> 1;
    return v >= 0 ? (int64_t)u64_div_p10((uint64_t)v + h, -k) : (int64_t)(0ULL - u64_div_p10(uabs64(v) + h, -k));
}

#ifndef AURA_VARIANT /* encoder only: not in the AVX2 pass */
/* The prediction of row t of a reference predictor (CLAMP_LO stores prediction - x, the others x - prediction) */
static inline int64_t ref_pred(uint8_t op, int k, int shift0, const int64_t *va, const int64_t *vb, int64_t t) {
    switch (op) {
    case AURA_OP_DIFF:      return scale10(va[t], k);
    case AURA_OP_DIFF_PREV: return scale10(va[t - 1], k);
    case AURA_OP_CLAMP_HI:  return scale10(va[t] > vb[t] ? va[t] : vb[t], k);
    case AURA_OP_CLAMP_LO:  return scale10(va[t] < vb[t] ? va[t] : vb[t], k);
    default:                return eval_product_pred(va[t], vb[t], shift0 - k);
    }
}
#endif

#ifndef AURA_VARIANT /* encoder only: not in the AVX2 pass */
static inline int dec_digits(uint64_t u) {
    int d = 1;
    while (d < 20 && u >= P10U[d]) d++;
    return d;
}
#endif

#ifndef AURA_VARIANT /* encoder only: not in the AVX2 pass */
/* What a reference predictor predicts on row t, and the prediction with shift k: the value itself, or for
   DELTA_DIFF the step of the value from the step of the reference */
static inline int64_t shift_target(uint8_t op, const int64_t *x, int64_t t) {
    return op == AURA_OP_DELTA_DIFF ? wdiff(x[t], x[t - 1]) : x[t];
}
#endif
#ifndef AURA_VARIANT /* encoder only: not in the AVX2 pass */
static inline int64_t shift_pred(uint8_t op, int k, int shift0, const int64_t *va, const int64_t *vb, int64_t t) {
    if (op == AURA_OP_DELTA_DIFF) return wdiff(scale10(va[t], k), scale10(va[t - 1], k));
    return ref_pred(op, k, shift0, va, vb, t);
}
#endif

#ifndef AURA_VARIANT /* encoder only: not in the AVX2 pass */
/* Writer: the shift for this block, by the summed bit length of the residuals on up to 1024 rows. The
   candidates are 0 and the typical digit-count gap between value and prediction, +-1. */
static int choose_ref_shift(uint8_t op, int shift0, const int64_t *x, const int64_t *va, const int64_t *vb, int64_t n) {
    int64_t t0 = (op == AURA_OP_DIFF_PREV || op == AURA_OP_DELTA_DIFF) ? 1 : 0;
    if (n - t0 <= 0) return 0;
    int64_t step = (n - t0) / 1024 + 1;
    int hist[41] = {0}, cnt = 0;
    for (int64_t t = t0; t < n; t += step) {
        int64_t y = shift_target(op, x, t), p = shift_pred(op, 0, shift0, va, vb, t);
        if (y == 0 || p == 0) continue;
        int d = dec_digits(uabs64(y)) - dec_digits(uabs64(p));
        hist[d + 20]++;
        cnt++;
    }
    int cand[4] = {0, 0, 0, 0}, nc = 1;
    if (cnt > 0) {
        int mode = 0;
        for (int d = 1; d < 41; d++) if (hist[d] > hist[mode]) mode = d;
        for (int dk = -1; dk <= 1; dk++) {
            int k = mode - 20 + dk;
            if (k != 0 && k >= -AURA_MAX_REF_SHIFT && k <= AURA_MAX_REF_SHIFT) cand[nc++] = k;
        }
    }
    /* A unit change preserves a relation tightly (price * qty -> notional, ms -> us): a shift counts only if
       the shifted reference lands within 1/16 of the value on 3 rows in 4, as for the PRODUCT screen. Scaled
       far enough, any column matches another's magnitude, which on its own is only an offset. */
    int best = 0;
    uint64_t best_cost = UINT64_MAX;
    for (int c = 0; c < nc; c++) {
        uint64_t cost = 0;
        int64_t rows = 0, near = 0;
        for (int64_t t = t0; t < n; t += step) {
            int64_t y = shift_target(op, x, t);
            uint64_t d = uabs64(wdiff(y, shift_pred(op, cand[c], shift0, va, vb, t)));
            cost += (uint64_t)bitlen64(d) + 1;
            near += d <= uabs64(y) / 16;
            rows++;
        }
        if (c > 0 && near * 4 < rows * 3) continue;
        if (cost < best_cost) { best_cost = cost; best = cand[c]; }
    }
    return best;
}
#endif

#ifndef AURA_VARIANT /* encoder only: not in the AVX2 pass */
/* Quick 8-row check that a sticky reference shift k from Block 0 still matches this block's units */
static int check_ref_shift(uint8_t op, int shift0, int k, const int64_t *x, const int64_t *va,
                           const int64_t *vb, int64_t n) {
    int64_t t0 = (op == AURA_OP_DIFF_PREV || op == AURA_OP_DELTA_DIFF) ? 1 : 0;
    if (n - t0 <= 0) return 1;
    int64_t step = (n - t0) / 8 + 1;
    int near = 0, nz = 0;
    for (int64_t t = t0; t < n; t += step) {
        int64_t y = shift_target(op, x, t), p = shift_pred(op, k, shift0, va, vb, t);
        if (y == 0 && p == 0) continue;
        nz++;
        if (uabs64(wdiff(y, p)) <= uabs64(y) / 16) near++;
    }
    if (nz == 0) return 1;
    if (near * 4 >= nz * 3) return 1;
    if (k == 0) {
        int64_t p0 = shift_pred(op, 0, shift0, va, vb, t0), y0 = shift_target(op, x, t0);
        if (y0 != 0 && p0 != 0 && dec_digits(uabs64(y0)) == dec_digits(uabs64(p0))) return 1;
    }
    return 0;
}
#endif

/* ---- Per-key state (KEY_STEP, KEY_STATE; docs/SPEC.md 5.1) ----------------------------------------------
   Interleaved series (many symbols in one table) are predicted from the same key's last row, not from the
   previous row of the table. The table lives for one block, so blocks still decode on their own. */
#ifndef AURA_VARIANT /* types, seed counter, and encoder-only hash table: once, in the baseline pass */
typedef struct { int64_t key, curr, prev; uint8_t used; } KeyEnt;
typedef struct { KeyEnt *t; uint64_t cap, n; } KeyHT;

static uint64_t g_key_seed_ctr = 0;

static uint64_t key_ws_seed(WorkerScratch *ws) {
    uint64_t seed = ws->key_hash_seed;
    if (!seed) {
        uint64_t c = __atomic_add_fetch(&g_key_seed_ctr, 1, __ATOMIC_RELAXED);
        seed = hmix64((uint64_t)(uintptr_t)ws ^ (c * 0x9e3779b97f4a7c15ULL));
        if (!seed) seed = 0x517cc1b727220a95ULL;
        ws->key_hash_seed = seed;
    }
    return seed;
}

static void kht_free(KeyHT *h) { free(h->t); h->t = NULL; h->cap = h->n = 0; }

static int kht_grow_to(KeyHT *h, uint64_t min_cap) {
    uint64_t ncap = h->cap ? h->cap * 2 : (min_cap ? min_cap : 256);
    KeyEnt *nt = (KeyEnt *)calloc((size_t)ncap, sizeof(KeyEnt));
    if (!nt) return -1;
    for (uint64_t j = 0; j < h->cap; j++) {
        if (!h->t[j].used) continue;
        uint64_t q = hmix64((uint64_t)h->t[j].key) & (ncap - 1);
        while (nt[q].used) q = (q + 1) & (ncap - 1);
        nt[q] = h->t[j];
    }
    free(h->t);
    h->t = nt;
    h->cap = ncap;
    return 0;
}

static int kht_grow(KeyHT *h) { return kht_grow_to(h, 256); }

/* The entry of key (*fresh = 1 when it was just made, with curr and prev 0), or NULL without memory */
static KeyEnt *kht_get(KeyHT *h, int64_t key, int *fresh) {
    if ((h->n + 1) * 2 > h->cap && kht_grow(h) < 0) return NULL;
    uint64_t q = hmix64((uint64_t)key) & (h->cap - 1);
    while (h->t[q].used && h->t[q].key != key) q = (q + 1) & (h->cap - 1);
    *fresh = !h->t[q].used;
    if (*fresh) { h->t[q].used = 1; h->t[q].key = key; h->t[q].curr = h->t[q].prev = 0; h->n++; }
    return &h->t[q];
}
#endif

/* Keys of a block that fit a bounded range (dictionary ids, small integer codes, ticks) index a compact flat
   array from the smallest one instead of a hash table: one load a row, no probing, no rehashing. The choice
   changes speed only, never the result. */
#define KEY_DIRECT_SPAN 262144
static uint64_t key_direct_span(const int64_t *key, int64_t n, int64_t *base) {
    if (n <= 0) return 0;
    int64_t lo = key[0], hi = key[0];
    for (int64_t t = 1; t < n; t++) {
        lo = key[t] < lo ? key[t] : lo;
        hi = key[t] > hi ? key[t] : hi;
    }
    uint64_t span = (uint64_t)hi - (uint64_t)lo + 1;
    if (span == 0 || span > KEY_DIRECT_SPAN || ((uint64_t)n <= KEY_DIRECT_SPAN && span > 4 * (uint64_t)n + 256))
        return 0;
    *base = lo;
    return span;
}

#ifndef AURA_VARIANT /* encoder only: not in the AVX2 pass */
static inline void key_res_row(uint8_t op, KeyEnt *e, int fresh, const int64_t *x, int64_t t, int64_t *r,
                               uint8_t *spc) {
    if (fresh) e->curr = t ? x[t - 1] : 0;
    int64_t v = x[t];
    if (op == AURA_OP_KEY_STEP) {
        r[t] = wdiff(v, e->curr);
        e->curr = v;
        return;
    }
    if (v == 0) { spc[t] = 1; r[t] = 0; e->prev = e->curr; e->curr = 0; }           /* wipe */
    else if (v == e->curr) { spc[t] = 3; r[t] = 0; }                                /* same */
    else if (e->prev != 0 && v == e->prev) { spc[t] = 2; r[t] = 0; e->prev = e->curr; e->curr = v; } /* undo */
    else { spc[t] = 0; r[t] = wdiff(v, e->curr); e->prev = e->curr; e->curr = v; }  /* delta */
}

/* Writer side of KEY_STEP / KEY_STATE over rows [0, n): residuals in r, special codes in spc (KEY_STATE).
   A key met for the first time in the block starts from the previous row's value (0 on row 0). */
static int key_residuals(uint8_t op, const int64_t *x, const int64_t *key, int64_t n, int64_t *r, uint8_t *spc) {
    if (n <= 0) return 0;
    int64_t base = 0;
    uint64_t span = key_direct_span(key, n, &base);
    if (span) {
        const int do_pf = span > 2048;
        const int64_t n_pf = (do_pf && n > 16) ? n - 16 : 0;
        if (op == AURA_OP_KEY_STEP) {
            int64_t *curr = (int64_t *)malloc((size_t)span * sizeof(int64_t));
            uint8_t *used = (uint8_t *)calloc((size_t)span, 1);
            if (!curr || !used) { free(curr); free(used); return -1; }
            int64_t prev_x = 0, t = 0;
            for (; t < n_pf; t++) {
                uint64_t pidx = (uint64_t)key[t + 16] - (uint64_t)base;
                __builtin_prefetch(used + pidx, 1, 3);
                __builtin_prefetch(curr + pidx, 1, 3);
                uint64_t idx = (uint64_t)key[t] - (uint64_t)base;
                int64_t cur = prev_x;
                if (__builtin_expect(used[idx], 1)) cur = curr[idx];
                else used[idx] = 1;
                int64_t v = x[t];
                r[t] = wdiff(v, cur);
                curr[idx] = v;
                prev_x = v;
            }
            for (; t < n; t++) {
                uint64_t idx = (uint64_t)key[t] - (uint64_t)base;
                int64_t cur = prev_x;
                if (__builtin_expect(used[idx], 1)) cur = curr[idx];
                else used[idx] = 1;
                int64_t v = x[t];
                r[t] = wdiff(v, cur);
                curr[idx] = v;
                prev_x = v;
            }
            free(curr);
            free(used);
            return 0;
        }
        int64_t *cp = (int64_t *)malloc((size_t)(2 * span) * sizeof(int64_t));
        uint8_t *used = (uint8_t *)calloc((size_t)span, 1);
        if (!cp || !used) { free(cp); free(used); return -1; }
        int64_t prev_x = 0, t = 0;
        for (; t < n_pf; t++) {
            uint64_t pidx = (uint64_t)key[t + 16] - (uint64_t)base;
            __builtin_prefetch(used + pidx, 1, 3);
            __builtin_prefetch(cp + 2 * pidx, 1, 3);
            uint64_t idx = (uint64_t)key[t] - (uint64_t)base;
            int64_t cur = prev_x, prv = 0;
            if (__builtin_expect(used[idx], 1)) { cur = cp[2 * idx]; prv = cp[2 * idx + 1]; }
            else used[idx] = 1;
            int64_t v = x[t];
            if (v == 0) { spc[t] = 1; r[t] = 0; cp[2 * idx + 1] = cur; cp[2 * idx] = 0; }
            else if (v == cur) { spc[t] = 3; r[t] = 0; cp[2 * idx + 1] = prv; cp[2 * idx] = cur; }
            else if (prv != 0 && v == prv) { spc[t] = 2; r[t] = 0; cp[2 * idx + 1] = cur; cp[2 * idx] = v; }
            else { spc[t] = 0; r[t] = wdiff(v, cur); cp[2 * idx + 1] = cur; cp[2 * idx] = v; }
            prev_x = v;
        }
        for (; t < n; t++) {
            uint64_t idx = (uint64_t)key[t] - (uint64_t)base;
            int64_t cur = prev_x, prv = 0;
            if (__builtin_expect(used[idx], 1)) { cur = cp[2 * idx]; prv = cp[2 * idx + 1]; }
            else used[idx] = 1;
            int64_t v = x[t];
            if (v == 0) { spc[t] = 1; r[t] = 0; cp[2 * idx + 1] = cur; cp[2 * idx] = 0; }
            else if (v == cur) { spc[t] = 3; r[t] = 0; cp[2 * idx + 1] = prv; cp[2 * idx] = cur; }
            else if (prv != 0 && v == prv) { spc[t] = 2; r[t] = 0; cp[2 * idx + 1] = cur; cp[2 * idx] = v; }
            else { spc[t] = 0; r[t] = wdiff(v, cur); cp[2 * idx + 1] = cur; cp[2 * idx] = v; }
            prev_x = v;
        }
        free(cp);
        free(used);
        return 0;
    }
    KeyHT h = {0};
    for (int64_t t = 0; t < n; t++) {
        int fresh;
        KeyEnt *e = kht_get(&h, key[t], &fresh);
        if (!e) { kht_free(&h); return -1; }
        key_res_row(op, e, fresh, x, t, r, spc);
    }
    kht_free(&h);
    return 0;
}
#endif

static KeyDirStep *key_dir_step_prep(WorkerScratch *ws, uint64_t span, uint32_t *out_ep) {
    if (ws->key_dir_step_cap < span) {
        uint64_t ncap = span + (span >> 4);
        if (ncap < 1024) ncap = 1024;
        if (ncap > KEY_DIRECT_SPAN) ncap = KEY_DIRECT_SPAN;
        KeyDirStep *nt = (KeyDirStep *)calloc((size_t)ncap, sizeof(KeyDirStep));
        if (!nt) return NULL;
        free(ws->key_dir_step);
        ws->key_dir_step = nt;
        ws->key_dir_step_cap = ncap;
        ws->key_dir_step_epoch = 0;
    }
    uint32_t ep = ++ws->key_dir_step_epoch;
    if (__builtin_expect(ep == 0, 0)) {
        memset(ws->key_dir_step, 0, (size_t)ws->key_dir_step_cap * sizeof(KeyDirStep));
        ep = ws->key_dir_step_epoch = 1;
    }
    *out_ep = ep;
    return ws->key_dir_step;
}

static KeyDirState *key_dir_state_prep(WorkerScratch *ws, uint64_t span, uint32_t *out_ep) {
    if (ws->key_dir_state_cap < span) {
        uint64_t ncap = span + (span >> 4);
        if (ncap < 1024) ncap = 1024;
        if (ncap > KEY_DIRECT_SPAN) ncap = KEY_DIRECT_SPAN;
        KeyDirState *nt = (KeyDirState *)calloc((size_t)ncap, sizeof(KeyDirState));
        if (!nt) return NULL;
        free(ws->key_dir_state);
        ws->key_dir_state = nt;
        ws->key_dir_state_cap = ncap;
        ws->key_dir_state_epoch = 0;
    }
    uint32_t ep = ++ws->key_dir_state_epoch;
    if (__builtin_expect(ep == 0, 0)) {
        memset(ws->key_dir_state, 0, (size_t)ws->key_dir_state_cap * sizeof(KeyDirState));
        ep = ws->key_dir_state_epoch = 1;
    }
    *out_ep = ep;
    return ws->key_dir_state;
}

static int key_ht_step_grow(WorkerScratch *ws, uint64_t min_cap, uint32_t ep, uint64_t seed) {
    uint64_t ocap = ws->key_ht_step_cap;
    uint64_t ncap = ocap ? ocap * 2 : (min_cap ? min_cap : 256);
    KeyStepHTSlot *nt = (KeyStepHTSlot *)calloc((size_t)ncap, sizeof(KeyStepHTSlot));
    if (!nt) return -1;
    const KeyStepHTSlot *ot = ws->key_ht_step;
    const uint64_t nmask = ncap - 1;
    for (uint64_t j = 0; j < ocap; j++) {
        if (ot[j].epoch != ep) continue;
        uint64_t q = hmix64((uint64_t)ot[j].key ^ seed) & nmask;
        while (nt[q].epoch == ep) q = (q + 1) & nmask;
        nt[q] = ot[j];
    }
    free(ws->key_ht_step);
    ws->key_ht_step = nt;
    ws->key_ht_step_cap = ncap;
    return 0;
}

static int key_ht_state_grow(WorkerScratch *ws, uint64_t min_cap, uint32_t ep, uint64_t seed) {
    uint64_t ocap = ws->key_ht_state_cap;
    uint64_t ncap = ocap ? ocap * 2 : (min_cap ? min_cap : 256);
    KeyStateHTSlot *nt = (KeyStateHTSlot *)calloc((size_t)ncap, sizeof(KeyStateHTSlot));
    if (!nt) return -1;
    const KeyStateHTSlot *ot = ws->key_ht_state;
    const uint64_t nmask = ncap - 1;
    for (uint64_t j = 0; j < ocap; j++) {
        if (ot[j].epoch != ep) continue;
        uint64_t q = hmix64((uint64_t)ot[j].key ^ seed) & nmask;
        while (nt[q].epoch == ep) q = (q + 1) & nmask;
        nt[q] = ot[j];
    }
    free(ws->key_ht_state);
    ws->key_ht_state = nt;
    ws->key_ht_state_cap = ncap;
    return 0;
}

/* Reader side: rebuild x[0, n) from residuals r and special codes spc using reusable WorkerScratch tables */
static int key_rebuild(WorkerScratch *ws, uint8_t op, int64_t *restrict x, const int64_t *restrict key, int64_t n,
                       const int64_t *restrict r, const uint8_t *restrict spc) {
    if (n <= 0) return 0;
    int64_t base = 0;
    uint64_t span = key_direct_span(key, n, &base);
    if (span) {
        const int do_pf = span > 2048;
        const int64_t n_pf = (do_pf && n > 16) ? n - 16 : 0;
        if (op == AURA_OP_KEY_STEP) {
            uint32_t ep = 0;
            KeyDirStep *restrict dir = key_dir_step_prep(ws, span, &ep);
            if (!dir) return -2;
            int64_t prev_x = 0, t = 0;
            for (; t < n_pf; t++) {
                uint64_t pidx = (uint64_t)key[t + 16] - (uint64_t)base;
                __builtin_prefetch(&dir[pidx], 1, 3);
                uint64_t idx = (uint64_t)key[t] - (uint64_t)base;
                KeyDirStep *e = &dir[idx];
                int64_t cur = prev_x;
                if (__builtin_expect(e->epoch == ep, 1)) cur = e->curr;
                else e->epoch = ep;
                int64_t v = wadd(cur, r[t]);
                e->curr = v;
                x[t] = v;
                prev_x = v;
            }
            for (; t < n; t++) {
                uint64_t idx = (uint64_t)key[t] - (uint64_t)base;
                KeyDirStep *e = &dir[idx];
                int64_t cur = prev_x;
                if (__builtin_expect(e->epoch == ep, 1)) cur = e->curr;
                else e->epoch = ep;
                int64_t v = wadd(cur, r[t]);
                e->curr = v;
                x[t] = v;
                prev_x = v;
            }
            return 0;
        }
        uint32_t ep = 0;
        KeyDirState *restrict dir = key_dir_state_prep(ws, span, &ep);
        if (!dir) return -2;
        int64_t prev_x = 0, t = 0;
        for (; t < n_pf; t++) {
            uint64_t pidx = (uint64_t)key[t + 16] - (uint64_t)base;
            __builtin_prefetch(&dir[pidx], 1, 3);
            uint64_t idx = (uint64_t)key[t] - (uint64_t)base;
            KeyDirState *e = &dir[idx];
            int64_t cur = prev_x, prv = 0;
            if (__builtin_expect(e->epoch == ep, 1)) { cur = e->curr; prv = e->prev; }
            else e->epoch = ep;
            uint8_t c = spc[t];
            int64_t v0 = wadd(cur, r[t]);
            int64_t v = (c & 2) ? ((c & 1) ? cur : prv) : ((c & 1) ? 0 : v0);
            x[t] = v;
            e->prev = (c == 3) ? prv : cur;
            e->curr = v;
            prev_x = v;
        }
        for (; t < n; t++) {
            uint64_t idx = (uint64_t)key[t] - (uint64_t)base;
            KeyDirState *e = &dir[idx];
            int64_t cur = prev_x, prv = 0;
            if (__builtin_expect(e->epoch == ep, 1)) { cur = e->curr; prv = e->prev; }
            else e->epoch = ep;
            uint8_t c = spc[t];
            int64_t v0 = wadd(cur, r[t]);
            int64_t v = (c & 2) ? ((c & 1) ? cur : prv) : ((c & 1) ? 0 : v0);
            x[t] = v;
            e->prev = (c == 3) ? prv : cur;
            e->curr = v;
            prev_x = v;
        }
        return 0;
    }
    const uint64_t cap0 = n >= 4096 ? 1024 : 256;
    const uint64_t seed = key_ws_seed(ws);
    if (op == AURA_OP_KEY_STEP) {
        if (ws->key_ht_step_cap == 0) {
            if (key_ht_step_grow(ws, cap0, 1, seed) < 0) return -2;
            ws->key_ht_step_epoch = 0;
        }
        uint32_t ep = ++ws->key_ht_step_epoch;
        if (__builtin_expect(ep == 0, 0)) {
            memset(ws->key_ht_step, 0, (size_t)ws->key_ht_step_cap * sizeof(KeyStepHTSlot));
            ep = ws->key_ht_step_epoch = 1;
        }
        KeyStepHTSlot *tab = ws->key_ht_step;
        uint64_t cap = ws->key_ht_step_cap, mask = cap - 1, lim = cap >> 1, cnt = 0;
        int64_t prev_x = 0;
        for (int64_t t = 0; t < n; t++) {
            if (cap > 4096 && t + 16 < n) {
                uint64_t pq = hmix64((uint64_t)key[t + 16] ^ seed) & mask;
                __builtin_prefetch(&tab[pq], 1, 3);
            }
            int64_t k = key[t];
            uint64_t q = hmix64((uint64_t)k ^ seed) & mask;
            KeyStepHTSlot *slot = &tab[q];
            if (__builtin_expect(slot->epoch == ep && slot->key == k, 1)) {
                int64_t v = wadd(slot->curr, r[t]);
                slot->curr = v;
                x[t] = v;
                prev_x = v;
                continue;
            }
            while (tab[q].epoch == ep && tab[q].key != k) q = (q + 1) & mask;
            int64_t cur;
            if (tab[q].epoch != ep) {
                if (__builtin_expect(cnt + 1 > lim, 0)) {
                    if (key_ht_step_grow(ws, 0, ep, seed) < 0) return -2;
                    tab = ws->key_ht_step;
                    cap = ws->key_ht_step_cap;
                    mask = cap - 1;
                    lim = cap >> 1;
                    q = hmix64((uint64_t)k ^ seed) & mask;
                    while (tab[q].epoch == ep) q = (q + 1) & mask;
                }
                tab[q].epoch = ep;
                tab[q].key = k;
                cnt++;
                cur = prev_x;
            } else {
                cur = tab[q].curr;
            }
            int64_t v = wadd(cur, r[t]);
            tab[q].curr = v;
            x[t] = v;
            prev_x = v;
        }
        return 0;
    }
    if (ws->key_ht_state_cap == 0) {
        if (key_ht_state_grow(ws, cap0, 1, seed) < 0) return -2;
        ws->key_ht_state_epoch = 0;
    }
    uint32_t ep = ++ws->key_ht_state_epoch;
    if (__builtin_expect(ep == 0, 0)) {
        memset(ws->key_ht_state, 0, (size_t)ws->key_ht_state_cap * sizeof(KeyStateHTSlot));
        ep = ws->key_ht_state_epoch = 1;
    }
    KeyStateHTSlot *tab = ws->key_ht_state;
    uint64_t cap = ws->key_ht_state_cap, mask = cap - 1, lim = cap >> 1, cnt = 0;
    int64_t prev_x = 0;
    for (int64_t t = 0; t < n; t++) {
        if (cap > 4096 && t + 16 < n) {
            uint64_t pq = hmix64((uint64_t)key[t + 16] ^ seed) & mask;
            __builtin_prefetch(&tab[pq], 1, 3);
        }
        int64_t k = key[t];
        uint64_t q = hmix64((uint64_t)k ^ seed) & mask;
        KeyStateHTSlot *slot = &tab[q];
        if (__builtin_expect(slot->epoch == ep && slot->key == k, 1)) {
            int64_t cur = slot->curr, prv = slot->prev;
            uint8_t c = spc[t];
            int64_t v0 = wadd(cur, r[t]);
            int64_t v = (c & 2) ? ((c & 1) ? cur : prv) : ((c & 1) ? 0 : v0);
            x[t] = v;
            slot->prev = (c == 3) ? prv : cur;
            slot->curr = v;
            prev_x = v;
            continue;
        }
        while (tab[q].epoch == ep && tab[q].key != k) q = (q + 1) & mask;
        int64_t cur = prev_x, prv = 0;
        if (tab[q].epoch != ep) {
            if (__builtin_expect(cnt + 1 > lim, 0)) {
                if (key_ht_state_grow(ws, 0, ep, seed) < 0) return -2;
                tab = ws->key_ht_state;
                cap = ws->key_ht_state_cap;
                mask = cap - 1;
                lim = cap >> 1;
                q = hmix64((uint64_t)k ^ seed) & mask;
                while (tab[q].epoch == ep) q = (q + 1) & mask;
            }
            tab[q].epoch = ep;
            tab[q].key = k;
            cnt++;
        } else {
            cur = tab[q].curr;
            prv = tab[q].prev;
        }
        uint8_t c = spc[t];
        int64_t v0 = wadd(cur, r[t]);
        int64_t v = (c & 2) ? ((c & 1) ? cur : prv) : ((c & 1) ? 0 : v0);
        x[t] = v;
        tab[q].prev = (c == 3) ? prv : cur;
        tab[q].curr = v;
        prev_x = v;
    }
    return 0;
}
/* ---- FOLLOW (5.1): a column of at most two values in a block ----------------------------------------
   The block's form: its steps (any values), its changes (two values), or the rule "the value `up` where ref_a rose
   from the row before, `down` where it fell, the row before's value where it did not move" with the rows where the
   rule fails listed as gaps (no entropy decode per row) or flagged in a 0/1 lane that takes contexts. */
#ifndef AURA_VARIANT /* constants: once */
enum { FOLLOW_STEPS = 0, FOLLOW_CHANGES = 1, FOLLOW_GAPS = 2, FOLLOW_FLAGS = 3 };
#endif

#ifndef AURA_VARIANT /* encoder only: the reader's follow_fill has the same compares */
/* The rule's value on row k >= 1, from the reference and the row before's value */
static inline int64_t follow_rule(const int64_t *a, int64_t k, int64_t prev, int64_t up, int64_t down) {
    return a[k] > a[k - 1] ? up : (a[k] < a[k - 1] ? down : prev);
}

typedef struct { uint8_t form; int64_t x0, y, up, down, m, changes; } FollowBlock;

/* The form of a block of n values x (reference a, or NULL) for the planned form `planned` (1, 2 or 3): steps when
   the block holds more than two values; else the rule's form when it lists fewer rows than the changes do (a count
   that falls out of one pass), else the changes. Which value goes with a rise is the assignment with fewer
   exceptions, decided on the block itself. */
static void follow_block(const int64_t *x, const int64_t *a, int64_t n, int planned, FollowBlock *fb) {
    memset(fb, 0, sizeof(*fb));
    fb->form = FOLLOW_CHANGES;
    if (n <= 0) return;
    int64_t x0 = x[0], y = x0;
    for (int64_t k = 1; k < n; k++) {
        if (x[k] == x0 || x[k] == y) continue;
        if (y != x0) { fb->form = FOLLOW_STEPS; fb->x0 = x0; return; }
        y = x[k];
    }
    fb->x0 = x0;
    fb->y = y;
    int64_t c = 0, e1 = 0, e2 = 0;
    for (int64_t k = 1; k < n; k++) {
        c += x[k] != x[k - 1];
        if (a) {
            e1 += x[k] != follow_rule(a, k, x[k - 1], x0, y);
            e2 += x[k] != follow_rule(a, k, x[k - 1], y, x0);
        }
    }
    fb->changes = c;
    if (!a || planned < FOLLOW_GAPS) return;
    fb->up = e2 < e1 ? y : x0;
    fb->down = e2 < e1 ? x0 : y;
    fb->m = e2 < e1 ? e2 : e1;
    if (fb->m < c) fb->form = (uint8_t)planned;
}

/* The lane items of the block's form; returns their number */
static int64_t follow_items(const int64_t *x, const int64_t *a, int64_t n, const FollowBlock *fb, int64_t *r) {
    if (n <= 1) return 0;
    int64_t j = 0, last = 0;
    switch (fb->form) {
    case FOLLOW_STEPS:
        for (int64_t k = 1; k < n; k++) r[k - 1] = wdiff(x[k], x[k - 1]);
        return n - 1;
    case FOLLOW_CHANGES:
        for (int64_t k = 1; k < n; k++) r[k - 1] = x[k] != x[k - 1];
        return n - 1;
    case FOLLOW_FLAGS:
        for (int64_t k = 1; k < n; k++) r[k - 1] = x[k] != follow_rule(a, k, x[k - 1], fb->up, fb->down);
        return n - 1;
    default: /* FOLLOW_GAPS: row of exception e = row(e-1) + 1 + gap, row(-1) = 0 */
        for (int64_t k = 1; k < n; k++)
            if (x[k] != follow_rule(a, k, x[k - 1], fb->up, fb->down)) { r[j++] = k - last - 1; last = k; }
        return j;
    }
}
#endif

/* Reader: rows 1 .. n-1 of a rule form from the reference and one 0/1 flag per row (flag[k] for row k), x[0] set */
static inline void follow_fill(int64_t *restrict x, const int64_t *restrict a, int64_t n, const uint8_t *restrict flag,
                               int64_t up, int64_t down) {
    int64_t cur = x[0], t = up ^ down;
    for (int64_t k = 1; k < n; k++) {
        int64_t u = a[k] > a[k - 1] ? up : (a[k] < a[k - 1] ? down : cur);
        cur = u ^ (t & (0 - (int64_t)(flag[k] & 1)));
        x[k] = cur;
    }
}

static inline uint64_t ord64(uint64_t u) { return (u >> 63) ? ~u : (u ^ (1ULL << 63)); }
static inline uint64_t unord64(uint64_t o) { return (o >> 63) ? (o ^ (1ULL << 63)) : ~o; }
static inline uint32_t ord32(uint32_t u) { return (u >> 31) ? ~u : (u ^ 0x80000000u); }
static inline uint32_t unord32(uint32_t o) { return (o >> 31) ? (o ^ 0x80000000u) : ~o; }

#ifndef AURA_VARIANT /* encoder only: not in the AVX2 pass */
static inline int fexpr_target_ok(const AuraColumn *sl) {
    return (sl->phys_kind == AURA_KIND_FLOAT64 && sl->scale == 255) ||
           (sl->phys_kind == AURA_KIND_INT64 && (sl->column_flags & AURA_COL_F32));
}
#endif

#ifndef AURA_VARIANT /* encoder only (the reader runs fexpr_block): not in the AVX2 pass */
/* A column's stored value as a number: raw double bits, float32 bits, or ticks / 10^scale */
static inline double fexpr_value(const AuraColumn *sl, int64_t v) {
    if (sl->phys_kind == AURA_KIND_FLOAT64 && sl->scale == 255) { double d; memcpy(&d, &v, 8); return d; }
    if (sl->phys_kind == AURA_KIND_INT64 && (sl->column_flags & AURA_COL_F32)) {
        uint32_t u = (uint32_t)v; float f; memcpy(&f, &u, 4); return (double)f;
    }
    double d = (double)v;
    return (sl->scale >= 1 && sl->scale <= 76) ? d / P10D[sl->scale] : d; /* above 18: a places column's block (4.7) */
}

/* Expression e of a (this row), ap (a on the previous row) and b. No multiply-add pattern, so no compiler
   can fuse one into an FMA and change the bits. */
static inline double fexpr_eval(int e, double a, double ap, double b) {
    switch (e) {
    case 0:  return a;
    case 1:  return (a - ap) / ap;
    case 2:  return ((a - ap) / ap) * 100.0;
    case 3:  return ((a - ap) / ap) * 10000.0;
    case 4:  return a + b;
    case 5:  return a - b;
    case 6:  return 0.5 * (a + b);
    case 7:  return a * b;
    case 8:  return a / b;
    case 9:  return b / a;
    case 10: return a / (a + b);
    default: return (a - b) / (a + b);
    }
}

static inline int64_t fexpr_pred_ord(const AuraColumn *tsl, double p) {
    if (p != p) p = 0.0;
    if (tsl->phys_kind == AURA_KIND_INT64) {
        float f = (float)p;
        uint32_t u;
        memcpy(&u, &f, 4);
        return (int64_t)ord32(u);
    }
    uint64_t u;
    memcpy(&u, &p, 8);
    return (int64_t)ord64(u);
}
static inline int64_t fexpr_ord(const AuraColumn *tsl, int64_t x) {
    return tsl->phys_kind == AURA_KIND_INT64 ? (int64_t)ord32((uint32_t)x) : (int64_t)ord64((uint64_t)x);
}

/* The ordinal prediction of row t for column sl with expression e over references va (column sa), vb (column sb) */
static inline int64_t fexpr_row(const AuraColumn *sl, int e, const AuraColumn *sa, const int64_t *va,
                                const AuraColumn *sb, const int64_t *vb, int64_t t) {
    double a = fexpr_value(sa, va[t]);
    double ap = t ? fexpr_value(sa, va[t - 1]) : NAN;
    double b = vb ? fexpr_value(sb, vb[t]) : 0.0;
    return fexpr_pred_ord(sl, fexpr_eval(e, a, ap, b));
}
#endif

/* A reference column's values as doubles, rows [k0, k0 + m): one loop per storage, so the compiler can keep the
   kind test out of it (each value is the same IEEE operation as fexpr_value) */
static inline void fexpr_values(const AuraColumn *sl, const int64_t *restrict v, int64_t m, double *restrict out) {
    if (sl->phys_kind == AURA_KIND_FLOAT64 && sl->scale == 255) {
        memcpy(out, v, sizeof(double) * (size_t)m);
    } else if (sl->phys_kind == AURA_KIND_INT64 && (sl->column_flags & AURA_COL_F32)) {
        for (int64_t k = 0; k < m; k++) {
            uint32_t u = (uint32_t)v[k];
            float f;
            memcpy(&f, &u, 4);
            out[k] = (double)f;
        }
    } else if (sl->scale >= 1 && sl->scale <= 18) {
#if defined(AURA_X86)
        emit_f64_strip(v, m, sl->scale, out, 0, 0);
#elif defined(AURA_ARM64)
        const double p10 = P10D[sl->scale];
        if (isa() == ISA_NEON) {
            const double inv = INV_P10D[sl->scale];
            const float64x2_t vp10 = vdupq_n_f64(p10), vinv = vdupq_n_f64(inv);
            const int64x2_t lim = vdupq_n_s64(1LL << 51), nlim = vdupq_n_s64(-(1LL << 51));
            int64_t k = 0;
            for (; k + 2 <= m; k += 2) {
                int64x2_t vx = vld1q_s64(v + k);
                uint64x2_t bad = vorrq_u64(vcgtq_s64(vx, lim), vcltq_s64(vx, nlim));
                if (__builtin_expect((vgetq_lane_u64(bad, 0) | vgetq_lane_u64(bad, 1)) == 0, 1)) {
                    float64x2_t vd  = vcvtq_f64_s64(vx);
                    float64x2_t q0  = vmulq_f64(vd, vinv);
                    float64x2_t rem = vfmsq_f64(vd, q0, vp10);
                    vst1q_f64(out + k, vfmaq_f64(q0, rem, vinv));
                } else {
                    out[k]     = (double)v[k] / p10;
                    out[k + 1] = (double)v[k + 1] / p10;
                }
            }
            for (; k < m; k++) out[k] = (double)v[k] / p10;
        } else {
            for (int64_t k = 0; k < m; k++) out[k] = (double)v[k] / p10;
        }
#else
        const double d = P10D[sl->scale];
        for (int64_t k = 0; k < m; k++) out[k] = (double)v[k] / d;
#endif
    } else if (sl->scale >= 19 && sl->scale <= 76) {
        const double d = P10D[sl->scale];
        for (int64_t k = 0; k < m; k++) out[k] = (double)v[k] / d;
    } else {
        for (int64_t k = 0; k < m; k++) out[k] = (double)v[k];
    }
}

#define FEXPR_CHUNK 256 /* rows per pass: the doubles of a chunk stay in L1 (3 x 2 KB) */
/* Reader: x[k] = unord(ord(pred_e(k)) + r[k]) for a block, in chunks: the references as doubles, the expression
   (one loop per expression), then the ordinals. The same IEEE operations in the same order as fexpr_row, so the
   same bits on every instruction set (no multiply-add pattern exists for a compiler to fuse). */
static void fexpr_block(const AuraColumn *sl, int e, const AuraColumn *sa, const int64_t *va, const AuraColumn *sb,
                        const int64_t *vb, int64_t n, const int64_t *res, int64_t *x) {
    double ad[FEXPR_CHUNK + 1], bd[FEXPR_CHUNK], pd[FEXPR_CHUNK];
    int f32 = sl->phys_kind == AURA_KIND_INT64;
    const int need_ap = (e >= 1 && e <= 3);
    const int need_b  = (e >= 4);
    if (need_b && !vb) memset(bd, 0, sizeof(bd));
    double prev_a = NAN;
    for (int64_t k0 = 0; k0 < n; k0 += FEXPR_CHUNK) {
        int64_t m = n - k0 < FEXPR_CHUNK ? n - k0 : FEXPR_CHUNK;
        /* ad[0] is the row before the chunk (NaN before row 0), ad[1..m] the chunk */
        if (need_ap) ad[0] = prev_a;
        fexpr_values(sa, va + k0, m, ad + 1);
        if (need_ap) prev_a = ad[m];
        if (need_b && vb) fexpr_values(sb, vb + k0, m, bd);
        const double *a = ad + 1, *ap = ad, *b = bd;
        switch (e) {
        case 0:  for (int64_t k = 0; k < m; k++) pd[k] = a[k]; break;
        case 1:  for (int64_t k = 0; k < m; k++) pd[k] = (a[k] - ap[k]) / ap[k]; break;
        case 2:  for (int64_t k = 0; k < m; k++) pd[k] = ((a[k] - ap[k]) / ap[k]) * 100.0; break;
        case 3:  for (int64_t k = 0; k < m; k++) pd[k] = ((a[k] - ap[k]) / ap[k]) * 10000.0; break;
        case 4:  for (int64_t k = 0; k < m; k++) pd[k] = a[k] + b[k]; break;
        case 5:  for (int64_t k = 0; k < m; k++) pd[k] = a[k] - b[k]; break;
        case 6:  for (int64_t k = 0; k < m; k++) pd[k] = 0.5 * (a[k] + b[k]); break;
        case 7:  for (int64_t k = 0; k < m; k++) pd[k] = a[k] * b[k]; break;
        case 8:  for (int64_t k = 0; k < m; k++) pd[k] = a[k] / b[k]; break;
        case 9:  for (int64_t k = 0; k < m; k++) pd[k] = b[k] / a[k]; break;
        case 10: for (int64_t k = 0; k < m; k++) pd[k] = a[k] / (a[k] + b[k]); break;
        default: for (int64_t k = 0; k < m; k++) pd[k] = (a[k] - b[k]) / (a[k] + b[k]); break;
        }
        const int64_t *r = res + k0;
        int64_t *o = x + k0;
        if (f32) {
            for (int64_t k = 0; k < m; k++) {
                double p = pd[k] != pd[k] ? 0.0 : pd[k];
                float f = (float)p;
                uint32_t u;
                memcpy(&u, &f, 4);
                o[k] = (int64_t)unord32((uint32_t)((int64_t)ord32(u) + r[k]));
            }
        } else {
            for (int64_t k = 0; k < m; k++) {
                double p = pd[k] != pd[k] ? 0.0 : pd[k];
                uint64_t u;
                memcpy(&u, &p, 8);
                o[k] = (int64_t)unord64((uint64_t)wadd((int64_t)ord64(u), r[k]));
            }
        }
    }
}

static int ctx_count_for_mode(uint8_t ctx_mode) {
    switch (ctx_mode) {
        case AURA_CTX_ZERO2:       return 2;
        case AURA_CTX_DT6:         return 6;
        case AURA_CTX_DT_FLIP4:    return 4;
        case AURA_CTX_SIGN3:       return 3;
        case AURA_CTX_DEPTH8:      return 8;
        case AURA_CTX_PRICE_PATH5: return 5;
        default:                   return 1;
    }
}
#if defined(AURA_X86) && !defined(AURA_VARIANT)
/* 16-wide Hillis-Steele prefix propagation for AURA_CTX_PRICE_PATH5: resolves all 16 directions in 4 palignr+blend steps */
static AURA_TGT_AVX2 int64_t price_path5_avx2(const int64_t *restrict cv, int64_t i, int64_t n, int seeded,
                                              uint8_t *restrict out_ctx, uint32_t *io_last) {
    uint32_t last = *io_last;
    const __m128i vzero = _mm_setzero_si128();
    const __m128i v2  = _mm_set1_epi8(2);
    const __m128i v4  = _mm_set1_epi8(4);
    const __m128i v1  = _mm_set1_epi8(1);
    for (; i + 16 <= n; i += 16) {
        uint32_t up_m = 0, dn_m = 0;
        for (int g = 0; g < 4; g++) {
            __m256i p = _mm256_loadu_si256((const __m256i *)(cv + i + 4 * g - 1));
            __m256i c = _mm256_loadu_si256((const __m256i *)(cv + i + 4 * g));
            up_m |= (uint32_t)_mm256_movemask_pd(_mm256_castsi256_pd(_mm256_cmpgt_epi64(c, p))) << (4 * g);
            dn_m |= (uint32_t)_mm256_movemask_pd(_mm256_castsi256_pd(_mm256_cmpgt_epi64(p, c))) << (4 * g);
        }
        uint32_t mv_m = up_m | dn_m;
        if (__builtin_expect(mv_m == 0, 0)) {
            uint8_t code = (uint8_t)(last + (last < 4));
            _mm_storeu_si128((__m128i *)(out_ctx + (i - seeded)), _mm_set1_epi8((char)code));
            continue;
        }
        /* Expand 16-bit masks to 16 bytes (0xFF or 0x00) */
        const __m128i shuf = _mm_setr_epi8(0,0,0,0,0,0,0,0, 1,1,1,1,1,1,1,1);
        const __m128i bit  = _mm_setr_epi8(1,2,4,8,16,32,64,(char)128, 1,2,4,8,16,32,64,(char)128);
        __m128i dn = _mm_cmpeq_epi8(_mm_and_si128(_mm_shuffle_epi8(_mm_cvtsi32_si128((int)dn_m), shuf), bit), bit);
        __m128i mv = _mm_cmpeq_epi8(_mm_and_si128(_mm_shuffle_epi8(_mm_cvtsi32_si128((int)mv_m), shuf), bit), bit);
        __m128i orig_mv = mv;
        __m128i d = _mm_and_si128(dn, v2);
        d  = _mm_blendv_epi8(_mm_alignr_epi8(d,  vzero, 15), d,  mv);
        mv = _mm_or_si128(mv, _mm_alignr_epi8(mv, vzero, 15));
        d  = _mm_blendv_epi8(_mm_alignr_epi8(d,  vzero, 14), d,  mv);
        mv = _mm_or_si128(mv, _mm_alignr_epi8(mv, vzero, 14));
        d  = _mm_blendv_epi8(_mm_alignr_epi8(d,  vzero, 12), d,  mv);
        mv = _mm_or_si128(mv, _mm_alignr_epi8(mv, vzero, 12));
        d  = _mm_blendv_epi8(_mm_alignr_epi8(d,  vzero,  8), d,  mv);
        mv = _mm_or_si128(mv, _mm_alignr_epi8(mv, vzero,  8));
        d  = _mm_blendv_epi8(_mm_set1_epi8((char)last), d, mv);
        __m128i lt4  = _mm_cmpgt_epi8(v4, d);
        __m128i add1 = _mm_and_si128(_mm_andnot_si128(orig_mv, lt4), v1);
        _mm_storeu_si128((__m128i *)(out_ctx + (i - seeded)), _mm_add_epi8(d, add1));
        last = (uint32_t)(uint8_t)_mm_extract_epi8(d, 15);
    }
    *io_last = last;
    return i;
}
#endif

static void build_column_ctx(const AuraSchema *s, uint32_t column_idx, int64_t n_parent, int64_t n_child,
                           int64_t *const *col_i64, int64_t *const *group_counts,
                           int snap_column, uint8_t *out_ctx, int *out_nctx) {
    const AuraColumn *sl = &s->columns[column_idx];
    uint8_t cm = sl->ctx_mode;
    int nctx = ctx_count_for_mode(cm);
    *out_nctx = nctx;
    if (nctx <= 1) return;

    if (sl->axis == 1 && cm == AURA_CTX_DEPTH8 && s->num_groups > 0 && group_counts) {
        /* level k of a group: 0 for k = 0, 1 for 1..2, 2 for 3..7, 3 from 8 on; plus 4 in a snapshot message */
        static const uint8_t lead[2][8] = {{0, 1, 1, 2, 2, 2, 2, 2}, {4, 5, 5, 6, 6, 6, 6, 6}};
        int64_t pos = 0;
        const int64_t *snapv = (snap_column >= 0 && col_i64[snap_column]) ? col_i64[snap_column] : NULL;
        int has_snap = 0;
        for (int64_t m = 0; snapv && m < n_parent; m++) {
            if (snapv[m] != 0) { has_snap = 1; break; }
        }
        if (s->num_groups == 2 && !has_snap) {
            const int64_t *g0 = group_counts[0], *g1 = group_counts[1];
            uint64_t lead0;
            memcpy(&lead0, lead[0], 8);
            for (int64_t m = 0; m < n_parent; m++) {
                int64_t c0 = g0[m], c1 = g1[m];
                if (__builtin_expect((uint64_t)c0 <= 8 && (uint64_t)c1 <= 8 && c0 + c1 + 8 <= n_child - pos, 1)) {
                    memcpy(out_ctx + pos, &lead0, 8);
                    pos += c0;
                    memcpy(out_ctx + pos, &lead0, 8);
                    pos += c1;
                    continue;
                }
                int64_t cg[2] = {c0, c1};
                for (int g = 0; g < 2; g++) {
                    int64_t cnt = cg[g];
                    cnt = cnt < 0 ? 0 : cnt;
                    cnt = cnt > n_child - pos ? n_child - pos : cnt;
                    if (pos + 8 <= n_child) memcpy(out_ctx + pos, &lead0, 8);
                    else memcpy(out_ctx + pos, lead[0], (size_t)(cnt < 8 ? cnt : 8));
                    if (__builtin_expect(cnt > 8, 0)) memset(out_ctx + pos + 8, 3, (size_t)(cnt - 8));
                    pos += cnt;
                }
            }
            if (pos < n_child) memset(out_ctx + pos, 0, (size_t)(n_child - pos));
            return;
        }
        for (int64_t m = 0; m < n_parent; m++) {
            int is_snap = (snapv && snapv[m] != 0);
            for (int g = 0; g < s->num_groups; g++) {
                /* without branches on the count (groups are empty or not at random in update feeds): one
                   8-byte store while 8 bytes remain, which the next group overwrites where it spills */
                int64_t cnt = group_counts[g][m];
                cnt = cnt < 0 ? 0 : cnt;
                cnt = cnt > n_child - pos ? n_child - pos : cnt;
                if (pos + 8 <= n_child) memcpy(out_ctx + pos, lead[is_snap], 8);
                else memcpy(out_ctx + pos, lead[is_snap], (size_t)(cnt < 8 ? cnt : 8));
                if (__builtin_expect(cnt > 8, 0)) memset(out_ctx + pos + 8, is_snap ? 7 : 3, (size_t)(cnt - 8));
                pos += cnt;
            }
        }
        if (pos < n_child) memset(out_ctx + pos, 0, (size_t)(n_child - pos));
        return;
    }

    int64_t n = (sl->axis == 0) ? n_parent : n_child;
    if (sl->ctx_column >= s->num_columns || !col_i64[sl->ctx_column]) {
        *out_nctx = 1;
        return;
    }
    const int64_t *cv = col_i64[sl->ctx_column];
    int seeded = (sl->pred_op == AURA_OP_STEP || sl->pred_op == AURA_OP_SIGNED_STEP ||
                  sl->pred_op == AURA_OP_FLIP || sl->pred_op == AURA_OP_DIFF_PREV ||
                  sl->pred_op == AURA_OP_DELTA_DIFF || sl->pred_op == AURA_OP_FOLLOW) ? 1
               : (sl->pred_op == AURA_OP_GRID ? 2 : 0);
    int64_t mlen = n - seeded;
    if (mlen <= 0) { *out_nctx = 1; return; }

    if (cm == AURA_CTX_ZERO2) {
        /* row 0 (only when nothing is seeded) compares with 0; the rest with the row before, a loop the
           compiler vectorizes once that test is out of it */
        int64_t i = 0;
        if (seeded == 0 && mlen > 0) { out_ctx[0] = (uint8_t)(cv[0] != 0); i = 1; }
        for (; i < mlen; i++) out_ctx[i] = (uint8_t)(cv[i + seeded] != cv[i + seeded - 1]);
    } else if (cm == AURA_CTX_DT6) {
        int64_t i = 0;
        if (seeded == 0 && mlen > 0) { out_ctx[0] = 0; i = 1; }
        const int64_t *restrict p = cv + seeded;
        for (; i < mlen; i++) {
            uint64_t u = (uint64_t)p[i] - (uint64_t)p[i - 1];
            out_ctx[i] = (uint8_t)((u >= 1) + (u >= 2) + (u >= 4) + (u >= 16) + (u >= 128));
        }
    } else if (cm == AURA_CTX_DT_FLIP4 && sl->ref_a < s->num_columns && col_i64[sl->ref_a]) {
        const int64_t *restrict sd = col_i64[sl->ref_a];
        int64_t i = 0;
        if (seeded == 0 && mlen > 0) { out_ctx[0] = 0; i = 1; }
        const int64_t *restrict p = cv + seeded;
        const int64_t *restrict sdp = sd + seeded;
        for (; i < mlen; i++) {
            uint8_t dt0  = (uint8_t)(p[i] == p[i - 1]);
            uint8_t flip = (uint8_t)((sdp[i] != 0) ^ (sdp[i - 1] != 0));
            out_ctx[i] = (uint8_t)((dt0 << 1) | flip);
        }
    } else if (cm == AURA_CTX_SIGN3) {
        for (int64_t i = 0; i < mlen; i++) {
            int64_t v = cv[i + seeded];
            out_ctx[i] = (uint8_t)(v < 0 ? 0 : (v == 0 ? 1 : 2));
        }
    } else if (cm == AURA_CTX_PRICE_PATH5) {
        uint32_t last = 4;
        if (seeded == 0 && n > 0) out_ctx[0] = 4;
        int64_t i = 1;
        for (; i < seeded && i < n; i++) (void)td_step(cv[i - 1], cv[i], &last);
#if defined(AURA_X86)
        if (isa() >= ISA_AVX2 && i + 16 <= n)
            i = price_path5_avx2(cv, i, n, seeded, out_ctx, &last);
#elif defined(AURA_ARM64)
        if (isa() == ISA_NEON && i + 16 <= n) {
            const uint8x16_t vzero = vdupq_n_u8(0), v2 = vdupq_n_u8(2), v4 = vdupq_n_u8(4), v1 = vdupq_n_u8(1);
            for (; i + 16 <= n; i += 16) {
                uint16x8_t u0, u1, d0, d1;
                {
                    int64x2_t p0 = vld1q_s64(cv + i - 1),  c0 = vld1q_s64(cv + i + 0);
                    int64x2_t p1 = vld1q_s64(cv + i + 1),  c1 = vld1q_s64(cv + i + 2);
                    int64x2_t p2 = vld1q_s64(cv + i + 3),  c2 = vld1q_s64(cv + i + 4);
                    int64x2_t p3 = vld1q_s64(cv + i + 5),  c3 = vld1q_s64(cv + i + 6);
                    uint32x4_t ua = vmovn_high_u64(vmovn_u64(vcgtq_s64(c0, p0)), vcgtq_s64(c1, p1));
                    uint32x4_t ub = vmovn_high_u64(vmovn_u64(vcgtq_s64(c2, p2)), vcgtq_s64(c3, p3));
                    uint32x4_t da = vmovn_high_u64(vmovn_u64(vcltq_s64(c0, p0)), vcltq_s64(c1, p1));
                    uint32x4_t db = vmovn_high_u64(vmovn_u64(vcltq_s64(c2, p2)), vcltq_s64(c3, p3));
                    u0 = vmovn_high_u32(vmovn_u32(ua), ub);
                    d0 = vmovn_high_u32(vmovn_u32(da), db);
                }
                {
                    int64x2_t p4 = vld1q_s64(cv + i + 7),  c4 = vld1q_s64(cv + i + 8);
                    int64x2_t p5 = vld1q_s64(cv + i + 9),  c5 = vld1q_s64(cv + i + 10);
                    int64x2_t p6 = vld1q_s64(cv + i + 11), c6 = vld1q_s64(cv + i + 12);
                    int64x2_t p7 = vld1q_s64(cv + i + 13), c7 = vld1q_s64(cv + i + 14);
                    uint32x4_t ua = vmovn_high_u64(vmovn_u64(vcgtq_s64(c4, p4)), vcgtq_s64(c5, p5));
                    uint32x4_t ub = vmovn_high_u64(vmovn_u64(vcgtq_s64(c6, p6)), vcgtq_s64(c7, p7));
                    uint32x4_t da = vmovn_high_u64(vmovn_u64(vcltq_s64(c4, p4)), vcltq_s64(c5, p5));
                    uint32x4_t db = vmovn_high_u64(vmovn_u64(vcltq_s64(c6, p6)), vcltq_s64(c7, p7));
                    u1 = vmovn_high_u32(vmovn_u32(ua), ub);
                    d1 = vmovn_high_u32(vmovn_u32(da), db);
                }
                uint8x16_t up = vmovn_high_u16(vmovn_u16(u0), u1);
                uint8x16_t dn = vmovn_high_u16(vmovn_u16(d0), d1);
                uint8x16_t mv = vorrq_u8(up, dn);
                uint8x16_t orig_mv = mv;
                uint8x16_t d = vandq_u8(dn, v2);
                d  = vbslq_u8(mv, d, vextq_u8(vzero, d, 15));
                mv = vorrq_u8(mv, vextq_u8(vzero, mv, 15));
                d  = vbslq_u8(mv, d, vextq_u8(vzero, d, 14));
                mv = vorrq_u8(mv, vextq_u8(vzero, mv, 14));
                d  = vbslq_u8(mv, d, vextq_u8(vzero, d, 12));
                mv = vorrq_u8(mv, vextq_u8(vzero, mv, 12));
                d  = vbslq_u8(mv, d, vextq_u8(vzero, d, 8));
                mv = vorrq_u8(mv, vextq_u8(vzero, mv, 8));
                d  = vbslq_u8(mv, d, vdupq_n_u8((uint8_t)last));
                uint8x16_t lt4  = vcltq_u8(d, v4);
                uint8x16_t add1 = vandq_u8(vbicq_u8(lt4, orig_mv), v1);
                vst1q_u8(out_ctx + (i - seeded), vaddq_u8(d, add1));
                last = vgetq_lane_u8(d, 15);
            }
        }
#endif
        for (; i < n; i++) out_ctx[i - seeded] = (uint8_t)td_step(cv[i - 1], cv[i], &last);
    } else {
        *out_nctx = 1;
    }
}
