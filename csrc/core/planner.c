/* planner.c: AUTO planning: exact decimal-scale probes for the bindings, clock templates, input conversion to
   ticks, order-0 cost estimates, the decimal scale with exceptions, relationship discovery, the further level
   columns of an order book, and aura_plan_auto.
   May call: util, lane_encode, book, schema, predictors.
   docs/SPEC.md: 5.4. Included by the unity file csrc/aura.c. */

/* ---- Exact decimal-scale probes (used by bindings to choose a lossless fixed-point scale) ---- */

uint8_t aura_f64_decimal_scale(const double *x, const uint8_t *nulls, int64_t n) {
    if (!x || n <= 0) return 0;
    int s = 0;
    for (int64_t i = 0; i < n;) {
        if ((nulls && nulls[i]) || f64_ticks_exact(x[i], P10D[s])) { i++; continue; }
        do { s++; } while (s <= 18 && !f64_ticks_exact(x[i], P10D[s]));
        if (s > 18) return 255;
        i = 0; /* every earlier value must also hold at the larger scale */
    }
    return (uint8_t)s;
}

uint8_t aura_f32_decimal_scale(const float *x, const uint8_t *nulls, int64_t n) {
    if (!x || n <= 0) return 0;
    int s = 0;
    for (int64_t i = 0; i < n;) {
        if ((nulls && nulls[i]) || f32_ticks_exact(x[i], P10D[s])) { i++; continue; }
        do { s++; } while (s <= 18 && !f32_ticks_exact(x[i], P10D[s]));
        if (s > 18) return 255;
        i = 0;
    }
    return (uint8_t)s;
}

int64_t aura_f32_first_inexact(const float *x, const uint8_t *nulls, int64_t n, uint8_t scale) {
    if (!x || scale > 18) return 0;
    double p10 = P10D[scale];
    for (int64_t i = 0; i < n; i++)
        if (!(nulls && nulls[i]) && !f32_ticks_exact(x[i], p10)) return i;
    return -1;
}

int64_t aura_f64_first_inexact(const double *x, const uint8_t *nulls, int64_t n, uint8_t scale) {
    if (!x || scale > 18) return 0;
    double p10 = P10D[scale];
    for (int64_t i = 0; i < n; i++)
        if (!(nulls && nulls[i]) && !f64_ticks_exact(x[i], p10)) return i;
    return -1;
}

uint8_t aura_f64_round_scale(const double *x, const uint8_t *nulls, int64_t n, uint32_t max_ulps) {
    if (!x || n <= 0) return 0;
    int s = 0;
    for (int64_t i = 0; i < n;) {
        if ((nulls && nulls[i]) || f64_ticks_near(x[i], P10D[s], max_ulps)) { i++; continue; }
        do { s++; } while (s <= 18 && !f64_ticks_near(x[i], P10D[s], max_ulps));
        if (s > 18) return 255;
        i = 0;
    }
    return (uint8_t)s;
}

uint8_t aura_f32_round_scale(const float *x, const uint8_t *nulls, int64_t n, uint32_t max_ulps) {
    if (!x || n <= 0) return 0;
    int s = 0;
    for (int64_t i = 0; i < n;) {
        if ((nulls && nulls[i]) || f32_ticks_near(x[i], P10D[s], max_ulps)) { i++; continue; }
        do { s++; } while (s <= 7 && !f32_ticks_near(x[i], P10D[s], max_ulps));
        if (s > 7) return 255;
        i = 0;
    }
    return (uint8_t)s;
}

int64_t aura_f64_count_inexact(const double *x, const uint8_t *nulls, int64_t n, uint8_t scale) {
    if (!x || scale > 18) return -1;
    double p10 = P10D[scale];
    int64_t miss = 0;
    for (int64_t i = 0; i < n; i++)
        if (!(nulls && nulls[i]) && !f64_ticks_exact(x[i], p10)) miss++;
    return miss;
}

/* Convert input column slice to int64 ticks for sample/block processing.
   Returns 0, or -1 when a non-null double cannot be expressed as fixed-point ticks at the column's scale
   (NaN, infinity, or beyond +-2^53 ticks). Rounding to the declared scale is the caller's choice; storing
   0 in place of NaN is not, so such input is refused. */
static int extract_col_i64(const AuraColumn *sl, const AuraColIn *in, int64_t offset, int64_t n, int64_t *out) {
    if (!in || !in->data || n <= 0) { memset(out, 0, sizeof(int64_t) * (size_t)(n > 0 ? n : 0)); return 0; }
    if (sl->phys_kind == AURA_KIND_BOOL) {
        const uint8_t *b = (const uint8_t *)in->data + offset;
        for (int64_t i = 0; i < n; i++) out[i] = b[i] ? 1 : 0;
        return 0;
    }
    if (sl->phys_kind == AURA_KIND_STR) {
        const int32_t *s = (const int32_t *)in->data + offset;
        for (int64_t i = 0; i < n; i++) out[i] = s[i];
        return 0;
    }
    if (in->input_is_f64) {
        const double *d = (const double *)in->data + offset;
        if (sl->scale == 255) {
            memcpy(out, d, sizeof(int64_t) * (size_t)n);
        } else {
            const uint8_t *nl = (in->nulls && (sl->column_flags & AURA_COL_NULLABLE)) ? in->nulls + offset : NULL;
            double mul = P10D[sl->scale];
            int bad = 0, exc = (sl->column_flags & AURA_COL_EXCEPTIONS) != 0;
            int64_t prev = 0;
            for (int64_t i = 0; i < n; i++) {
                if (f64_to_ticks(d[i], mul, &out[i])) prev = out[i];
                else if (exc) out[i] = prev; /* NaN, inf, out of range: an exception on the previous tick */
                else if (!(nl && nl[i])) bad = 1;
            }
            if (bad) return -1;
        }
    } else {
        const int64_t *src = (const int64_t *)in->data + offset;
        memcpy(out, src, sizeof(int64_t) * (size_t)n);
        if ((sl->column_flags & AURA_COL_EXCEPTIONS) && sl->phys_kind == AURA_KIND_INT64 && in->hi && !sl->text_form) {
            /* a 128-bit value beyond int64 is an exception; its tick repeats the previous one */
            const int64_t *hi = in->hi + offset;
            int64_t prev = 0;
            for (int64_t i = 0; i < n; i++) {
                if (hi[i] != (src[i] >> 63)) out[i] = prev;
                else prev = src[i];
            }
        }
    }
    return 0;
}

/* Score order-0 bit cost (entropy + escape bits) of residual array r[0..n) in <20 us! */
/* Order-0 estimate of an L_CDE lane in bits: values seen more than twice are symbols of their own, rarer
   ones are coded like the lane coder's escapes, as their class (6.3: bit length, sign, two bits below the
   top one) plus the raw bits below it */
static double score_residuals(HistHT *ht, const int64_t *r, int64_t n) {
    if (n <= 0) return 0.0;
    hht_clear(ht);
    int64_t raw_bits = 0;
    for (int64_t i = 0; i < n; i++) {
        uint64_t u = zz(r[i]);
        HistEnt *e = hht_insert(ht, u);
        e->cnt++;
    }
    static _Thread_local uint32_t cls_cnt[1024];
    uint16_t used[1024];
    int nused = 0;
    double hsum = 0.0;
    for (int64_t k = 0; k < ht->nslots; k++) {
        HistEnt *e = &ht->t[ht->slots[k]];
        if (e->cnt > 2) {
            double c = (double)e->cnt;
            hsum += c * log2(c);
            continue;
        }
        uint64_t rb;
        int nb;
        uint16_t cls = cde_class(unzz(e->key), 0, 0, &rb, &nb) & 1023;
        if (!cls_cnt[cls]) used[nused++] = cls;
        cls_cnt[cls] += e->cnt;
        raw_bits += (int64_t)nb * e->cnt;
    }
    for (int k = 0; k < nused; k++) {
        double c = (double)cls_cnt[used[k]];
        hsum += c * log2(c);
        cls_cnt[used[k]] = 0;
    }
    int64_t nsym = ht->nslots < 64 ? ht->nslots : 64;
    return (double)n * log2((double)n) - hsum + (double)raw_bits + 12.0 * (double)nsym;
}

/* ---- Decimal scale with exceptions (aura_f64_plan_scale) ---------------------------------------------
   A column whose values almost all sit on a decimal grid used to fall back to raw bits (or a needlessly
   fine scale) because of a handful of values that do not: an average of two prices that lands one ULP off
   x.x5, a few sub-penny prints, a -0.0. With AURA_COL_EXCEPTIONS those values are stored as exceptions and
   the rest as ticks; this picks the scale by estimated size instead of "the smallest scale that fits all". */
#define PLAN_SCALE_SAMPLE 65536

/* Estimated bits of an integer lane: the cheaper of the values and their steps, after dividing out the
   common factor that L_CDE divides out (6.3). */
static double plan_lane_bits(HistHT *ht, const int64_t *x, int64_t n, int64_t *tmp) {
    double best = 0.0;
    for (int pass = 0; pass < 2; pass++) {
        int64_t m = pass ? n - 1 : n;
        if (m <= 0) continue;
        uint64_t g = 0;
        for (int64_t k = 0; k < m; k++) {
            tmp[k] = pass ? wdiff(x[k + 1], x[k]) : x[k];
            if (g != 1) g = gcd64(g, uabs64(tmp[k]));
        }
        if (g > 1 && g <= (uint64_t)INT64_MAX)
            for (int64_t k = 0; k < m; k++) tmp[k] /= (int64_t)g;
        double c = score_residuals(ht, tmp, m);
        if (pass == 0 || c < best) best = c;
    }
    return best;
}

uint8_t aura_f64_plan_scale(const double *x, const uint8_t *nulls, int64_t n, int64_t *out_exceptions) {
    if (out_exceptions) *out_exceptions = 0;
    if (!x || n <= 0) return 0;
    uint8_t exact = aura_f64_decimal_scale(x, nulls, n);
    if (exact == 0) return 0;
    int64_t cap = n < PLAN_SCALE_SAMPLE ? n : PLAN_SCALE_SAMPLE, m = 0, valid = 0;
    double  *v   = (double *)malloc(sizeof(double) * (size_t)cap);
    int64_t *t   = (int64_t *)malloc(sizeof(int64_t) * (size_t)cap);
    int64_t *tmp = (int64_t *)malloc(sizeof(int64_t) * (size_t)cap);
    HistHT ht = {0};
    uint8_t best_s = exact;
    double best = 0.0;
    int have = 0;
    int smax = (exact == 255) ? 18 : (int)exact - 1; /* a scale finer than the exact one never helps */
    if (!v || !t || !tmp || hht_reserve(&ht, cap) < 0) goto done;
    for (int64_t k = 0; k < n && m < cap; k++)
        if (!(nulls && nulls[k])) v[m++] = x[k];
    if (m < 2) goto done;

    for (int s = 0; s <= smax; s++) {
        double p10 = P10D[s], exbits = 0.0;
        int64_t ex = 0, prev = 0, k;
        for (k = 0; k < m; k++) {
            int64_t tk;
            if (f64_to_ticks(v[k], p10, &tk)) prev = tk; else tk = prev;
            t[k] = tk;
            double back = (double)tk / p10;
            if (memcmp(&back, &v[k], sizeof(double)) != 0) {
                if (++ex * 16 > m) break; /* exceptions are for the rare value off the grid */
                uint64_t a, b;
                memcpy(&a, &v[k], 8);
                memcpy(&b, &back, 8);
                exbits += (double)bitlen64(zz((int64_t)(a - b)));
            }
        }
        if (k < m) continue;
        double c = plan_lane_bits(&ht, t, m, tmp) + exbits +
                   (double)ex * (2.0 + (ex ? log2((double)m / (double)ex) : 0.0));
        if (!have || c < best) { best = c; best_s = (uint8_t)s; have = 1; }
    }
    if (have) {
        /* the option without exceptions: the exact scale, or raw bits */
        if (exact == 255) memcpy(t, v, sizeof(int64_t) * (size_t)m);
        else for (int64_t k = 0; k < m; k++) (void)f64_to_ticks(v[k], P10D[exact], &t[k]);
        if (best > plan_lane_bits(&ht, t, m, tmp) * 0.98) best_s = exact; /* must save at least 2% */
    }
    if (best_s != exact) {
        int64_t miss = 0;
        for (int64_t k = 0; k < n; k++) {
            if (nulls && nulls[k]) continue;
            valid++;
            if (!f64_ticks_exact(x[k], P10D[best_s])) miss++;
        }
        if (miss * 16 > valid) best_s = exact; /* the rows after the sample do not fit the grid */
        else if (out_exceptions) *out_exceptions = miss;
    }
done:
    free(v); free(t); free(tmp);
    hht_free(&ht);
    return best_s;
}

/* Column-name hints for the planner. The name is split into lower-case words at '_', other punctuation,
   digits and camelCase boundaries ("bidPx_1" -> "bid", "px"), and whole words are matched, so "points" is
   not a time column and "width" is not an id. A hint only orders the planner's candidates; it never
   changes what can be stored. */
static int name_words(const char *name, char words[8][AURA_MAX_NAME]) {
    int nw = 0; size_t len = 0;
    for (size_t i = 0; name[i] && nw < 8; i++) {
        unsigned char c = (unsigned char)name[i];
        int up = c >= 'A' && c <= 'Z', lo = c >= 'a' && c <= 'z';
        if (!up && !lo) { if (len) { words[nw++][len] = 0; len = 0; } continue; }
        unsigned char prev = i ? (unsigned char)name[i - 1] : 0, next = (unsigned char)name[i + 1];
        int brk = up && ((prev >= 'a' && prev <= 'z') || (prev >= 'A' && prev <= 'Z' && next >= 'a' && next <= 'z'));
        if (brk && len) { words[nw++][len] = 0; len = 0; if (nw == 8) break; }
        words[nw][len++] = (char)(up ? c + 32 : c);
    }
    if (len && nw < 8) words[nw++][len] = 0;
    return nw;
}

static int word_in(const char *w, const char *const *list) {
    for (; *list; list++) if (!strcmp(w, *list)) return 1;
    return 0;
}

static int word_ends(const char *w, const char *suffix) {
    size_t a = strlen(w), b = strlen(suffix);
    return a > b && !strcmp(w + a - b, suffix);
}

/* The time words: a convenience for files whose time column nobody named (a stated time column, or a
   TIMESTAMP column, always wins), and the order hint of infer_domain. No provider or dataset words. */
static const char *const W_TIME[] = {"ts", "time", "timestamp", "datetime", "date", NULL};

static int word_is_time(const char *w) { return word_in(w, W_TIME) || word_ends(w, "time") || word_ends(w, "timestamp"); }

/* A column name made of words of which one is a time word ("ts", "event_time", "TradeTimestamp") */
static int name_is_time(const char *name) {
    char words[8][AURA_MAX_NAME];
    int nw = name_words(name, words);
    for (int i = 0; i < nw; i++) if (word_is_time(words[i])) return 1;
    return 0;
}

static uint8_t infer_domain(const AuraColumn *sl) {
    static const char *const W_PRICE[] = {"px", "price", "open", "high", "low", "close", "bid", "ask", "vwap", "mid", NULL};
    static const char *const W_QTY[]   = {"sz", "qty", "vol", "volume", "size", "amount", "quantity", "notional",
                                          "turnover", NULL};
    static const char *const W_SEQ[]   = {"seq", "sequence", "id", "idx", "index", "nonce", NULL};
    static const char *const W_COUNT[] = {"cnt", "count", "trades", "orders", "num", NULL};
    if (sl->unit_domain) return sl->unit_domain;
    if (sl->phys_kind == AURA_KIND_BOOL || sl->phys_kind == AURA_KIND_BYTES16 || sl->phys_kind == AURA_KIND_STR)
        return 0;
    char words[8][AURA_MAX_NAME];
    int nw = name_words(sl->name, words);
    int t = 0, p = 0, q = 0, sq = 0, c = 0;
    for (int i = 0; i < nw; i++) {
        const char *w = words[i];
        t  |= word_is_time(w);
        p  |= word_in(w, W_PRICE) || word_ends(w, "price") || word_ends(w, "px");
        q  |= word_in(w, W_QTY) || word_ends(w, "qty") || word_ends(w, "size") || word_ends(w, "volume");
        sq |= word_in(w, W_SEQ);
        c  |= word_in(w, W_COUNT);
    }
    if (t) return 1;
    if (q) return 3;   /* "bid_size" is a quantity, not a price */
    if (p) return 2;
    if (sq) return 4;
    if (c) return 5;
    return 0;
}

#define PLAN_TOPK     6 /* candidates priced with the real coder, besides the own-history ones */
#define PLAN_REFS     6 /* references whose pairs are tried as CLAMP_HI / CLAMP_LO */
#define PLAN_SCREEN  64 /* rows a PRODUCT pair is screened on */
#define PLAN_CTX_TOPK 6 /* context candidates priced with the real coder */

typedef struct { double proxy; int64_t bytes; uint8_t op, e; uint16_t a, b; } PlanCand;
#define PLAN_FEXPR_MAX 64 /* FLOAT_EXPR candidates kept per column after the screen */

static inline AuraMask cand_deps_mask(uint32_t i, uint16_t a, uint16_t b, uint16_t cs,
                                      const AuraMask column_deps[AURA_MAX_COLUMNS]) {
    AuraMask m = {{0}};
    mask_set(&m, i);
    if (a != AURA_NO_COLUMN && a < i) mask_or(&m, &column_deps[a]);
    if (b != AURA_NO_COLUMN && b < i) mask_or(&m, &column_deps[b]);
    if (cs != AURA_NO_COLUMN && cs < i) mask_or(&m, &column_deps[cs]);
    return m;
}

static inline int64_t plan_res_len(uint8_t op, int64_t n) {
    if (op == AURA_OP_GRID) return n > 2 ? n - 2 : 0;
    if (op == AURA_OP_STEP || op == AURA_OP_FLIP || op == AURA_OP_SIGNED_STEP ||
        op == AURA_OP_DIFF_PREV || op == AURA_OP_DELTA_DIFF || op == AURA_OP_FOLLOW)
        return n > 1 ? n - 1 : 0;
    return n;
}


/* The columns a candidate's decode work is charged for. FOLLOW's rule form with the gap lane is charged no
   dependency on its reference (it decodes no lane item per row where the rule holds): it is chosen when its lane
   is smaller on the sample than the changes form, and the encoder's per-block rule (fewer exceptions than
   changes) guards each block. The flags form decodes a lane item per row and is charged as usual.
   DEBT(planner-constant): measured on t05, the rule form costs +0.5% instructions per row on a whole read and
   2.1x on a read of the column alone; the charge rework (a measured decode-cost model) decides it finally. */
static inline int plan_cand_nd(uint8_t op, uint8_t e, int nd) {
    return (op == AURA_OP_FOLLOW && e == FOLLOW_GAPS) ? 1 : nd;
}

/* MDL decode-work cost (in bits over `m` rows) of upstream causal dependencies, per-row key hash tables,
   and multi-context rANS state tables. Naturally bounds DAG depth into shallow trees without hard cutoffs! */
static inline double plan_work_bits(const AuraSchema *s, uint8_t op, uint16_t a, int nd, int nctx,
                                    int is_bool, int64_t m) {
    double dep_w = (s->profile == AURA_PROFILE_SMALL) ? 0.125 : 0.5;
    int upstream = nd > 1 ? (nd - 1) : 0;
    double bits = dep_w * (double)upstream * (double)m;
    if (s->profile != AURA_PROFILE_SMALL) {
        if (op == AURA_OP_KEY_STEP || op == AURA_OP_KEY_STATE) {
            int dense_key = (a < s->num_columns && s->columns[a].phys_kind == AURA_KIND_STR);
            bits += (dense_key ? 0.25 : 1.0) * (double)m;
        }
        if (nctx > 1) {
            bits += ((nctx <= 4 || is_bool) ? 0.25 : 0.5) * (double)m;
        }
    }
    return bits;
}

static int plan_rank(uint8_t op) {
    switch (op) {
    case AURA_OP_RAW: return 0;
    case AURA_OP_STEP: case AURA_OP_FLIP: return 1;
    case AURA_OP_FOLLOW: return 4;
    case AURA_OP_GRID: return 2;
    case AURA_OP_DIFF: case AURA_OP_KEY_STEP: return 3;
    case AURA_OP_DIFF_PREV: case AURA_OP_DELTA_DIFF: case AURA_OP_KEY_STATE: return 4;
    case AURA_OP_SIGNED_STEP: return 5;
    case AURA_OP_CLAMP_HI: case AURA_OP_CLAMP_LO: return 6;
    default: return 7; /* PRODUCT, FLOAT_EXPR */
    }
}

/* Residuals of predictor (op, a, b) for column i on the sample, exactly as encode_block forms them; KEY_STATE
   also fills its special codes into spc. When `win_len > 0` (multi-window sample across the first block),
   step-based predictors overwrite the 3 seam jumps between windows with the next in-window step. */
static int64_t plan_residuals(const AuraSchema *s, uint32_t i, uint8_t op, uint16_t a, uint16_t b, uint8_t e,
                              int64_t *const *sample, int64_t n, int64_t win_len, int64_t *r, uint8_t *spc) {
    const int64_t *x = sample[i];
    const int64_t *va = (a != AURA_NO_COLUMN) ? sample[a] : NULL, *vb = (b != AURA_NO_COLUMN) ? sample[b] : NULL;
    switch (op) {
    case AURA_OP_RAW:
        memcpy(r, x, sizeof(int64_t) * (size_t)n);
        return n;
    case AURA_OP_STEP:
        for (int64_t k = 1; k < n; k++) r[k - 1] = wdiff(x[k], x[k - 1]);
        if (win_len > 0) for (int64_t k = win_len; k + 1 < n; k += win_len) r[k - 1] = r[k];
        return n - 1;
    case AURA_OP_FLIP:
        for (int64_t k = 1; k < n; k++) r[k - 1] = (x[k] != 0) ^ (x[k - 1] != 0);
        if (win_len > 0) for (int64_t k = win_len; k + 1 < n; k += win_len) r[k - 1] = r[k];
        return n - 1;
    case AURA_OP_GRID:
        for (int64_t k = 2; k < n; k++) r[k - 2] = wdiff(wdiff(x[k], x[k - 1]), wdiff(x[k - 1], x[k - 2]));
        if (win_len > 0) for (int64_t k = win_len; k + 2 < n; k += win_len) r[k - 2] = r[k - 1] = r[k];
        return n - 2;
    case AURA_OP_DIFF: case AURA_OP_DIFF_PREV: case AURA_OP_CLAMP_HI: case AURA_OP_CLAMP_LO: case AURA_OP_PRODUCT:
    case AURA_OP_DELTA_DIFF: {
        /* the reference shift the writer would pick on this sample (choose_ref_shift) */
        const AuraColumn *cb = b < AURA_MAX_COLUMNS ? &s->columns[b] : &s->columns[i]; /* b is set for PRODUCT */
        int shift0 = (op == AURA_OP_PRODUCT) ? (int)s->columns[a].scale + (int)cb->scale - (int)s->columns[i].scale : 0;
        int64_t ns_shift = (win_len > 0 && (op == AURA_OP_DIFF_PREV || op == AURA_OP_DELTA_DIFF)) ? win_len : n;
        int k = choose_ref_shift(op, shift0, x, va, vb, ns_shift);
        int t0 = (op == AURA_OP_DIFF_PREV || op == AURA_OP_DELTA_DIFF) ? 1 : 0;
        for (int64_t t = t0; t < n; t++) {
            int64_t p = shift_pred(op, k, shift0, va, vb, t), y = shift_target(op, x, t);
            r[t - t0] = (op == AURA_OP_CLAMP_LO) ? wdiff(p, y) : wdiff(y, p);
        }
        if (t0 && win_len > 0) for (int64_t w = win_len; w + 1 < n; w += win_len) r[w - 1] = r[w];
        return n - t0;
    }
    case AURA_OP_FLOAT_EXPR: {
        const AuraColumn *sl = &s->columns[i], *sa = &s->columns[a], *sb = b != AURA_NO_COLUMN ? &s->columns[b] : NULL;
        for (int64_t t = 0; t < n; t++) r[t] = wdiff(fexpr_ord(sl, x[t]), fexpr_row(sl, e, sa, va, sb, vb, t));
        if (win_len > 0 && e >= 1 && e <= 3)
            for (int64_t w = win_len; w + 1 < n; w += win_len) r[w] = r[w + 1];
        return n;
    }
    case AURA_OP_KEY_STEP: case AURA_OP_KEY_STATE:
        memset(spc, 0, (size_t)n);
        if (key_residuals(op, x, va, n, r, spc) < 0) memcpy(r, x, sizeof(int64_t) * (size_t)n); /* priced as RAW */
        return n;
    case AURA_OP_SIGNED_STEP:
        for (int64_t k = 1; k < n; k++) {
            int64_t d = wdiff(x[k], x[k - 1]);
            r[k - 1] = va[k] ? (int64_t)(0ULL - (uint64_t)d) : d;
        }
        if (win_len > 0) for (int64_t k = win_len; k + 1 < n; k += win_len) r[k - 1] = r[k];
        return n - 1;
    case AURA_OP_FOLLOW: {
        /* the block's form as the encoder picks it (the 3 seams of a multi-window sample count as rows) */
        FollowBlock fb;
        follow_block(x, va, n, va ? e : FOLLOW_CHANGES, &fb);
        return follow_items(x, va, n, &fb, r);
    }
    default:
        return 0;
    }
}

/* Bytes the real lane coder spends on r (with contexts when given). Pricing on fewer rows or in the fast
   profile was tried and misjudges columns that matter: on NYSE quotes a per-symbol counter looked cheaper
   raw than stepped on 1024 rows and then cost twice as much over the day. */
static int64_t plan_lane_bytes(const int64_t *r, const uint8_t *spc, int nsp, int64_t m, const uint8_t *ctx, int nctx,
                               int profile) {
    BufW w = {0};
    int64_t len = INT64_MAX;
    if (enc_lane_int(&w, r, nsp ? spc : NULL, nsp, nctx > 1 ? ctx : NULL, nctx, m, 1, profile) == 0 && !w.err) len = w.len;
    free(w.data);
    return len;
}

/* Order-0 estimate of a lane coded with contexts: the estimate of each context's items on their own */
static double plan_ctx_proxy(HistHT *ht, const int64_t *r, int64_t m, const uint8_t *ctx, int nctx, int64_t *tmp) {
    int64_t start[257] = {0};
    for (int64_t k = 0; k < m; k++) start[ctx[k] + 1]++;
    for (int c = 0; c < nctx; c++) start[c + 1] += start[c];
    int64_t pos[256];
    for (int c = 0; c < nctx; c++) pos[c] = start[c];
    for (int64_t k = 0; k < m; k++) tmp[pos[ctx[k]]++] = r[k];
    double bits = 0.0;
    for (int c = 0; c < nctx; c++)
        if (start[c + 1] > start[c]) bits += score_residuals(ht, tmp + start[c], start[c + 1] - start[c]);
    return bits;
}

/* The order-0 estimate of a lane; special codes (KEY_STATE) count as symbols of their own. A lane of IEEE
   bit patterns may be coded as L_SPLIT (6.9), so it is also estimated as its top bits plus B raw bits. */
static double plan_proxy(HistHT *ht, const int64_t *r, const uint8_t *spc, int64_t m, int64_t *tmp) {
    if (!spc) {
        double est = score_residuals(ht, r, m);
        int B = m >= 64 ? split_bits(r, m) : 0;
        if (B) {
            for (int64_t t = 0; t < m; t++) tmp[t] = (int64_t)((uint64_t)r[t] >> B);
            double sp = score_residuals(ht, tmp, m) + (double)m * B;
            if (sp < est) est = sp;
        }
        return est;
    }
    for (int64_t t = 0; t < m; t++) tmp[t] = spc[t] ? (int64_t)(0x7FFFFFFFFFFFFF00ULL + spc[t]) : r[t];
    return score_residuals(ht, tmp, m);
}

static int plan_cmp_proxy(const void *p, const void *q) {
    double a = ((const PlanCand *)p)->proxy, b = ((const PlanCand *)q)->proxy;
    return (a > b) - (a < b);
}

static int plan_cmp_rank(const void *p, const void *q) {
    const PlanCand *a = (const PlanCand *)p, *b = (const PlanCand *)q;
    int ra = plan_rank(a->op), rb = plan_rank(b->op);
    if (ra != rb) return ra - rb;
    return (a->a != b->a) ? (int)a->a - (int)b->a : (int)a->b - (int)b->b;
}

/* ---- FOLLOW: the column whose moves a two-value column follows ------------------------------------
   Found from values only: every numeric column on the axis with more than two values on the sample is tried as
   the reference. A cheap screen on rows spread over the sample (the rule is checked row by row against the row
   before, so any row can be checked on its own) keeps a reference only when the rule fails on fewer of them than
   the column changes on; the best PLAN_TOPK of those are counted on the whole sample, and the one with the fewest
   exceptions is kept when it also has fewer exceptions than the column has changes there. Work: at most
   PLAN_FOLLOW_SCREEN rows per (column, reference) pair, then PLAN_TOPK full counts per column. */
#define PLAN_FOLLOW_SCREEN 64 /* rows of the screen: DEBT(planner-constant), like PLAN_SCREEN of the products */
static int follow_rule_ok(const AuraColumn *sa) {
    return sa->phys_kind == AURA_KIND_INT64 || sa->phys_kind == AURA_KIND_FLOAT64;
}
static int follow_partner(const AuraSchema *s, uint32_t i, uint32_t lim, int64_t *const *sample, const uint8_t *few,
                          int64_t n, int64_t *out_m) {
    const int64_t *x = sample[i];
    if (n < 4 || !x) return -1;
    int64_t x0 = x[0], y = x0;
    for (int64_t k = 1; k < n && y == x0; k++) y = x[k];
    if (y == x0) return -1; /* one value: nothing to follow */
    int64_t rows[PLAN_FOLLOW_SCREEN];
    int nr = 0;
    for (int j = 0; j < PLAN_FOLLOW_SCREEN; j++) {
        int64_t k = 1 + (int64_t)j * (n - 1) / PLAN_FOLLOW_SCREEN;
        if (nr == 0 || rows[nr - 1] != k) rows[nr++] = k;
    }
    int64_t c_scr = 0;
    for (int j = 0; j < nr; j++) c_scr += x[rows[j]] != x[rows[j] - 1];
    struct { int64_t e; uint32_t a; } top[PLAN_TOPK];
    int ntop = 0;
    for (uint32_t a = 0; a < lim; a++) {
        if (a == i || !sample[a] || few[a] || s->columns[a].axis != s->columns[i].axis || !follow_rule_ok(&s->columns[a]))
            continue;
        const int64_t *va = sample[a];
        int64_t e1 = 0, e2 = 0;
        for (int j = 0; j < nr; j++) {
            int64_t k = rows[j];
            e1 += x[k] != follow_rule(va, k, x[k - 1], x0, y);
            e2 += x[k] != follow_rule(va, k, x[k - 1], y, x0);
        }
        int64_t e = e1 < e2 ? e1 : e2;
        if (e >= c_scr) continue;
        int pos = ntop < PLAN_TOPK ? ntop++ : PLAN_TOPK;
        if (pos == PLAN_TOPK) { if (e >= top[PLAN_TOPK - 1].e) continue; pos = PLAN_TOPK - 1; }
        while (pos > 0 && top[pos - 1].e > e) { top[pos] = top[pos - 1]; pos--; }
        top[pos].e = e; top[pos].a = a;
    }
    int best = -1;
    int64_t best_m = 0;
    for (int t = 0; t < ntop; t++) {
        FollowBlock fb;
        follow_block(x, sample[top[t].a], n, FOLLOW_GAPS, &fb);
        if (fb.form != FOLLOW_GAPS) continue;
        if (best < 0 || fb.m < best_m) { best = (int)top[t].a; best_m = fb.m; }
    }
    if (out_m) *out_m = best_m;
    return best;
}

/* rows of rows8 where the product a*b of two float references is within 1/16 of the value */
static int fexpr_near16(const AuraColumn *sl, const AuraColumn *sa, const AuraColumn *sb, const int64_t *x,
                        const int64_t *va, const int64_t *vb, const int64_t *rows8) {
    int near = 0;
    for (int j = 0; j < 8; j++) {
        int64_t k = rows8[j];
        double v = fexpr_value(sl, x[k]), p = fexpr_value(sa, va[k]) * fexpr_value(sb, vb[k]);
        near += isfinite(v) && isfinite(p) && fabs(v - p) * 16.0 <= fabs(v);
    }
    return near;
}

static int plan_column_unified(AuraSchema *s, uint32_t i, int64_t mp, int64_t mc, int64_t win_p,
                             int64_t *const *sample, int64_t *const *group_counts, int snap_column,
                             const uint8_t *is_flag, const uint8_t *is_key, const uint8_t *few,
                             const AuraMask column_deps[AURA_MAX_COLUMNS],
                             HistHT *ht, int64_t *r, uint8_t *ctx, int64_t *out_bytes) {
    AuraColumn *sl = &s->columns[i];
    if (out_bytes) *out_bytes = INT64_MAX; /* lane bytes of the choice on the sample, contexts included */
    int64_t n = (sl->axis == 0) ? mp : mc;
    int64_t win_len = (sl->axis == 0) ? win_p : 0;
    const int64_t *x = sample[i];
    int is_bool = sl->phys_kind == AURA_KIND_BOOL;
    int64_t cap = 16 + 5 * (int64_t)i + PLAN_REFS * PLAN_REFS + (int64_t)i * ((int64_t)i + 1) / 2 + PLAN_FEXPR_MAX;
    PlanCand *c = (PlanCand *)malloc(sizeof(PlanCand) * (size_t)cap);
    uint8_t *spc = (uint8_t *)malloc((size_t)(n > 0 ? n : 1));
    int64_t *tmp = (int64_t *)malloc(sizeof(int64_t) * (size_t)(n > 0 ? n : 1));
    PlanCand *cc = (PlanCand *)malloc(sizeof(PlanCand) * (6 * (size_t)(i + 1) + 1));
    int rc = AURA_ERR_NOMEM;
    if (!c || !spc || !tmp || !cc) goto done;
    int64_t nc = 0;
#define PLAN_ADDE(OP, A, B, E) do { \
        AuraMask dm_ = cand_deps_mask(i, (A), (B), AURA_NO_COLUMN, column_deps); \
        int nd_ = plan_cand_nd((OP), (E), mask_count(&dm_)); \
        int64_t m_ = plan_residuals(s, i, (OP), (A), (B), (E), sample, n, win_len, r, spc); \
        c[nc].proxy = plan_proxy(ht, r, (OP) == AURA_OP_KEY_STATE ? spc : NULL, m_, tmp) \
                    + plan_work_bits(s, (OP), (A), nd_, 1, is_bool, m_); \
        c[nc].bytes = -1; \
        c[nc].op = (OP); c[nc].a = (A); c[nc].b = (B); c[nc].e = (E); nc++; \
    } while (0)
#define PLAN_ADD(OP, A, B) PLAN_ADDE(OP, A, B, 0)
#define PLAN_REF_OK(A) ((A) < i && sample[(A)] && s->columns[(A)].axis == sl->axis && \
                        s->columns[(A)].phys_kind != AURA_KIND_BYTES16)
/* a value reference: dictionary ids are labels in first-seen order, so a number column never takes one as a
   value to subtract, clamp or multiply (as a flag, a key, a context or between two string columns it may) */
#define PLAN_VALUE_REF_OK(A) (PLAN_REF_OK(A) && (sl->phys_kind == AURA_KIND_STR || \
                              s->columns[(A)].phys_kind != AURA_KIND_STR))

    PLAN_ADD(AURA_OP_RAW, AURA_NO_COLUMN, AURA_NO_COLUMN);
    if (is_bool) {
        PLAN_ADD(AURA_OP_FLIP, AURA_NO_COLUMN, AURA_NO_COLUMN);
    } else {
        PLAN_ADD(AURA_OP_STEP, AURA_NO_COLUMN, AURA_NO_COLUMN);
        if (n >= 3) PLAN_ADD(AURA_OP_GRID, AURA_NO_COLUMN, AURA_NO_COLUMN);
        int64_t n_own = nc;
        double own_best_proxy = c[0].proxy;
        for (int64_t k = 1; k < n_own; k++) if (c[k].proxy < own_best_proxy) own_best_proxy = c[k].proxy;
        for (uint32_t a = 0; a < i; a++) {
            if (!PLAN_REF_OK(a)) continue;
            if (PLAN_VALUE_REF_OK(a)) {
                int64_t diff_idx = nc;
                PLAN_ADD(AURA_OP_DIFF, (uint16_t)a, AURA_NO_COLUMN);
                /* On wide tables (i >= 16), only run lagged/delta-diff when DIFF wasn't orders of magnitude off
                   or on the most recent few columns */
                int try_lag = (i < 16) || (a + 4 >= i) ||
                              (diff_idx < nc && c[diff_idx].proxy <= own_best_proxy * 2.5);
                if (try_lag) {
                    PLAN_ADD(AURA_OP_DIFF_PREV, (uint16_t)a, AURA_NO_COLUMN);
                    if (s->columns[a].phys_kind != AURA_KIND_BOOL) PLAN_ADD(AURA_OP_DELTA_DIFF, (uint16_t)a, AURA_NO_COLUMN);
                } else if (s->columns[a].phys_kind != AURA_KIND_BOOL && s->columns[a].scale != sl->scale) {
                    /* Different scales (e.g. exch_ms -> recv_ns): DELTA_DIFF can relate steps where DIFF cannot */
                    PLAN_ADD(AURA_OP_DELTA_DIFF, (uint16_t)a, AURA_NO_COLUMN);
                }
            }
            if (is_flag[a]) PLAN_ADD(AURA_OP_SIGNED_STEP, (uint16_t)a, AURA_NO_COLUMN);
        }
        /* Keys: any earlier column with between 2 and n/2 distinct values on the sample, by value only. The
           two keys whose KEY_STEP estimate is best are also tried with KEY_STATE. */
        int64_t key_lo = nc;
        for (uint32_t a = 0; a < i; a++) {
            if (!PLAN_REF_OK(a)) continue;
            if (is_key[a]) PLAN_ADD(AURA_OP_KEY_STEP, (uint16_t)a, AURA_NO_COLUMN);
        }
        if (nc > key_lo) {
            qsort(c + key_lo, (size_t)(nc - key_lo), sizeof(PlanCand), plan_cmp_proxy);
            int64_t key_hi = nc;
            for (int64_t k = key_lo; k < key_hi && k < key_lo + 2; k++) PLAN_ADD(AURA_OP_KEY_STATE, c[k].a, AURA_NO_COLUMN);
        }
        /* the references that predict the value best, for the pair predictors */
        int refs[PLAN_REFS], nref = 0;
        {
            int64_t m0 = nc;
            PlanCand *srt = (PlanCand *)malloc(sizeof(PlanCand) * (size_t)(m0 - n_own + 1));
            if (!srt) goto done;
            int64_t t = 0;
            for (int64_t k = n_own; k < m0; k++) if (c[k].op == AURA_OP_DIFF) srt[t++] = c[k];
            qsort(srt, (size_t)t, sizeof(PlanCand), plan_cmp_proxy);
            for (int64_t k = 0; k < t && nref < PLAN_REFS; k++) refs[nref++] = srt[k].a;
            free(srt);
        }
        for (int p = 0; p < nref; p++)
            for (int q = p + 1; q < nref; q++) {
                uint16_t a = (uint16_t)(refs[p] < refs[q] ? refs[p] : refs[q]);
                uint16_t b = (uint16_t)(refs[p] < refs[q] ? refs[q] : refs[p]);
                PLAN_ADD(AURA_OP_CLAMP_HI, a, b);
                PLAN_ADD(AURA_OP_CLAMP_LO, a, b);
            }
        if (sl->scale != 255) {
            int64_t ns = n < PLAN_SCREEN ? n : PLAN_SCREEN;
            int64_t ns_quick = (i >= 16 && ns > 8) ? 8 : ns;
            for (uint32_t a = 0; a < i; a++) {
                if (!PLAN_REF_OK(a) || s->columns[a].scale == 255 || s->columns[a].phys_kind == AURA_KIND_STR) continue;
                for (uint32_t b = a; b < i; b++) {
                    if (!PLAN_REF_OK(b) || s->columns[b].scale == 255 || s->columns[b].phys_kind == AURA_KIND_STR) continue;
                    int shift = (int)s->columns[a].scale + (int)s->columns[b].scale - (int)sl->scale;
                    if (shift < -18 || shift > 18) continue;
                    int ks = choose_ref_shift(AURA_OP_PRODUCT, shift, x, sample[a], sample[b], ns_quick);
                    if (ns_quick < ns) {
                        int64_t qnear = 0;
                        for (int64_t k = 0; k < ns_quick; k++) {
                            uint64_t d = uabs64(wdiff(x[k], eval_product_pred(sample[a][k], sample[b][k], shift - ks)));
                            if (d <= uabs64(x[k]) / 16) qnear++;
                        }
                        if (qnear * 2 < ns_quick) continue;
                        ks = choose_ref_shift(AURA_OP_PRODUCT, shift, x, sample[a], sample[b], ns);
                    }
                    int64_t near = 0;
                    for (int64_t k = 0; k < ns; k++) {
                        uint64_t d = uabs64(wdiff(x[k], eval_product_pred(sample[a][k], sample[b][k], shift - ks)));
                        if (d <= uabs64(x[k]) / 16) near++;
                    }
                    if (near * 4 >= ns * 3) PLAN_ADD(AURA_OP_PRODUCT, (uint16_t)a, (uint16_t)b);
                }
            }
        }
        /* Float expressions: each of the 12 over every earlier number column (or ordered pair), screened on
           8 rows spread over the sample: a candidate stays when its median distance there is <= 64 ULP */
        if (fexpr_target_ok(sl)) {
            int64_t rows8[8];
            int nr = 0;
            for (int j = 0; j < 8 && n > 1; j++) {
                int64_t rpos = 1 + (int64_t)j * (n - 1) / 8;
                if (win_len > 0 && (rpos % win_len) == 0 && rpos + 1 < n) rpos++;
                rows8[nr++] = rpos;
            }
            int kept_fx = 0;
            for (uint32_t a = 0; a < i && nr == 8 && kept_fx < PLAN_FEXPR_MAX; a++) {
                const AuraColumn *sa = &s->columns[a];
                if (!PLAN_REF_OK(a) || (sa->phys_kind != AURA_KIND_INT64 && sa->phys_kind != AURA_KIND_FLOAT64)) continue;
                for (uint32_t b = AURA_NO_COLUMN; ; b = (b == AURA_NO_COLUMN) ? 0 : b + 1) {
                    if (b != AURA_NO_COLUMN && b >= i) break;
                    const AuraColumn *sb = (b != AURA_NO_COLUMN) ? &s->columns[b] : NULL;
                    if (sb && (b == a || !PLAN_REF_OK(b) ||
                               (sb->phys_kind != AURA_KIND_INT64 && sb->phys_kind != AURA_KIND_FLOAT64))) continue;
                    int e0 = sb ? 4 : 0, e1 = sb ? FEXPR_KERNELS : 4;
                    for (int e = e0; e < e1 && kept_fx < PLAN_FEXPR_MAX; e++) {
                        if (sb && (e == 4 || e == 6 || e == 7) && b < a) continue; /* symmetric: one order */
                        uint64_t d[8];
                        for (int j = 0; j < 8; j++)
                            d[j] = uabs64(wdiff(fexpr_ord(sl, x[rows8[j]]),
                                                fexpr_row(sl, e, sa, sample[a], sb, sb ? sample[b] : NULL, rows8[j])));
                        int small = 0;
                        for (int j = 0; j < 8; j++) small += d[j] <= 64;
                        /* a product (a notional from a volume and a price of the bar) is priced by the coder when
                           it lands within 1/16 of the value, as PRODUCT is screened: its residual may be wide */
                        if (e == 7 && small < 4) small = fexpr_near16(sl, sa, sb, x, sample[a], sample[b], rows8);
                        if (small >= 4) { PLAN_ADDE(AURA_OP_FLOAT_EXPR, (uint16_t)a, (uint16_t)b, (uint8_t)e); kept_fx++; }
                    }
                }
            }
        }
    }
    /* A column of two values: as its changes, or following the moves of another column (FOLLOW) */
    if (few[i]) {
        if (!is_bool) PLAN_ADDE(AURA_OP_FOLLOW, AURA_NO_COLUMN, AURA_NO_COLUMN, FOLLOW_CHANGES);
        int fp = follow_partner(s, i, i, sample, few, n, NULL);
        if (fp >= 0) {
            PLAN_ADDE(AURA_OP_FOLLOW, (uint16_t)fp, AURA_NO_COLUMN, FOLLOW_GAPS);
            PLAN_ADDE(AURA_OP_FOLLOW, (uint16_t)fp, AURA_NO_COLUMN, FOLLOW_FLAGS);
        }
    }
#undef PLAN_ADD
#undef PLAN_ADDE

    /* Price the own-history candidates (always: the estimate cannot see the runs and copies the coder finds)
       and the best of the rest with the real coder, skipping any of those whose estimate is more than 15%
       above the best estimate */
    {
        int64_t n_base = is_bool ? 2 : (n >= 3 ? 3 : 2);
        if (nc > n_base) qsort(c + n_base, (size_t)(nc - n_base), sizeof(PlanCand), plan_cmp_proxy);
        int64_t npriced = nc < n_base + PLAN_TOPK ? nc : n_base + PLAN_TOPK;
        double best_proxy = c[0].proxy;
        for (int64_t k = 1; k < npriced; k++) if (c[k].proxy < best_proxy) best_proxy = c[k].proxy;
        int64_t kept = 0;
        for (int64_t k = 0; k < npriced; k++) {
            if (k >= n_base && c[k].proxy > best_proxy * 1.15 + 64.0) continue;
            int64_t m = plan_residuals(s, i, c[k].op, c[k].a, c[k].b, c[k].e, sample, n, win_len, r, spc);
            int ks = c[k].op == AURA_OP_KEY_STATE;
            c[k].bytes = plan_lane_bytes(r, spc, ks ? 3 : 0, m, NULL, 1, s->profile);
            c[kept++] = c[k];
        }
        qsort(c, (size_t)kept, sizeof(PlanCand), plan_cmp_rank);
        PlanCand best = c[0];
        AuraMask best_dm = cand_deps_mask(i, best.a, best.b, AURA_NO_COLUMN, column_deps);
        int best_nd = plan_cand_nd(best.op, best.e, mask_count(&best_dm));
        int ref_free = mask_count(&best_dm) - best_nd; /* dependencies the winner is not charged for */
        double best_eff = (double)best.bytes +
                          plan_work_bits(s, best.op, best.a, best_nd, 1, is_bool, plan_res_len(best.op, n)) / 8.0;
        for (int64_t k = 1; k < kept; k++) {
            AuraMask dm = cand_deps_mask(i, c[k].a, c[k].b, AURA_NO_COLUMN, column_deps);
            int nd = plan_cand_nd(c[k].op, c[k].e, mask_count(&dm));
            double eff = (double)c[k].bytes +
                         plan_work_bits(s, c[k].op, c[k].a, nd, 1, is_bool, plan_res_len(c[k].op, n)) / 8.0;
            if (eff < best_eff * 0.99) {
                best = c[k];
                best_dm = dm;
                best_nd = nd;
                best_eff = eff;
            }
        }
        sl->pred_op = best.op;
        sl->ref_a = best.a;
        sl->ref_b = best.b;
        sl->pred_param = (best.op == AURA_OP_FLOAT_EXPR || best.op == AURA_OP_FOLLOW) ? best.e : 0;
        rc = AURA_OK;
        if (out_bytes) *out_bytes = best.bytes;
        if (sl->ctx_mode != AURA_CTX_AUTO) goto done;
        if (best.op == AURA_OP_FOLLOW && best.e == FOLLOW_GAPS) { /* its items are not rows: no contexts */
            sl->ctx_mode = AURA_CTX_NONE;
            sl->ctx_column = AURA_NO_COLUMN;
            goto done;
        }

        /* Contexts for the winner: every mode against every earlier column on the axis, ranked by the
           per-context estimate; the best few are priced with the real coder like the predictors were */
        int kst = best.op == AURA_OP_KEY_STATE;
        int64_t m = plan_residuals(s, i, best.op, best.a, best.b, best.e, sample, n, win_len, r, spc);
        uint8_t best_cm = AURA_CTX_NONE;
        uint16_t best_cs = AURA_NO_COLUMN;
        double best_ctx_eff = (double)best.bytes + plan_work_bits(s, best.op, best.a, best_nd, 1, is_bool, m) / 8.0;
        static const uint8_t modes[] = {AURA_CTX_ZERO2, AURA_CTX_DT6, AURA_CTX_SIGN3, AURA_CTX_PRICE_PATH5,
                                        AURA_CTX_DT_FLIP4, AURA_CTX_DEPTH8};
        /* the estimates see special codes as symbols of their own; pricing gets them as codes */
        int64_t *rp = (int64_t *)malloc(sizeof(int64_t) * (size_t)(m > 0 ? m : 1));
        if (!rp) { rc = AURA_ERR_NOMEM; goto done; }
        for (int64_t t = 0; t < m; t++) rp[t] = (kst && spc[t]) ? (int64_t)(0x7FFFFFFFFFFFFF00ULL + spc[t]) : r[t];
        int64_t ncc = 0;
        int64_t m_est = (i >= 16 && m > 512) ? 512 : m;
        int64_t mp_est = (i >= 16 && sl->axis == 0 && mp > 514) ? (m_est + (mp - m)) : mp;
        double base = score_residuals(ht, rp, m_est) +
                      plan_work_bits(s, best.op, best.a, best_nd, 1, is_bool, m_est);
        for (size_t mi = 0; mi < sizeof(modes); mi++) {
            uint8_t cm = modes[mi];
            if (cm == AURA_CTX_DEPTH8 && (sl->axis != 1 || s->num_groups == 0 || !group_counts)) continue;
            if (cm == AURA_CTX_DT_FLIP4 && best.op != AURA_OP_SIGNED_STEP) continue;
            for (uint32_t cs = 0; cs < i; cs++) {
                if (cm == AURA_CTX_DEPTH8 && cs > 0) break; /* DEPTH8 reads no context column */
                if (cm != AURA_CTX_DEPTH8 && !PLAN_REF_OK(cs)) continue;
                uint16_t ccolumn = (cm == AURA_CTX_DEPTH8) ? (uint16_t)AURA_NO_COLUMN : (uint16_t)cs;
                AuraMask cdm = cand_deps_mask(i, best.a, best.b, ccolumn, column_deps);
                int nd = mask_count(&cdm) - ref_free;
                sl->ctx_mode = cm;
                sl->ctx_column = ccolumn;
                int nctx = 1;
                build_column_ctx(s, i, mp_est, mc, sample, group_counts, snap_column, ctx, &nctx);
                if (nctx <= 1) continue;
                double px = plan_ctx_proxy(ht, rp, m_est, ctx, nctx, tmp) +
                            plan_work_bits(s, best.op, best.a, nd, nctx, is_bool, m_est);
                if (px >= base) continue;
                cc[ncc].proxy = px; cc[ncc].op = cm; cc[ncc].a = ccolumn; cc[ncc].b = AURA_NO_COLUMN; ncc++;
            }
        }
        free(rp);
        qsort(cc, (size_t)ncc, sizeof(PlanCand), plan_cmp_proxy);
        for (int64_t k = 0; k < ncc && k < PLAN_CTX_TOPK && cc[k].proxy <= cc[0].proxy * 1.15 + 64.0; k++) {
            sl->ctx_mode = cc[k].op;
            sl->ctx_column = cc[k].a;
            AuraMask cdm = cand_deps_mask(i, best.a, best.b, cc[k].a, column_deps);
            int nd = mask_count(&cdm) - ref_free;
            int nctx = 1;
            build_column_ctx(s, i, mp, mc, sample, group_counts, snap_column, ctx, &nctx);
            int64_t bb = plan_lane_bytes(r, spc, kst ? 3 : 0, m, ctx, nctx, s->profile);
            double eff = (double)bb + plan_work_bits(s, best.op, best.a, nd, nctx, is_bool, m) / 8.0;
            if (eff < best_ctx_eff * 0.99) {
                best_ctx_eff = eff;
                if (out_bytes) *out_bytes = bb;
                best_cm = cc[k].op;
                best_cs = cc[k].a;
            }
        }
        sl->ctx_mode = best_cm;
        sl->ctx_column = best_cs;
    }
#undef PLAN_REF_OK
#undef PLAN_VALUE_REF_OK
done:
    free(c); free(spc); free(tmp); free(cc);
    return rc;
}

/* ---- Further level columns of an order book --------------------------------------------------------
   A level column planned after the book's price (LADDER) and quantity (STATE) - a second quantity, an order
   count - can have structure that plan_column_unified does not look for, and each kind is a property of the
   data, not of the column's name:
   - it is 0 wherever the book quantity is 0 (a removed level), so only the other rows need storing
     (OMIT_WHEN_ZERO), as they are or as their difference from the book quantity, whichever sign it has;
   - its value persists at a price level from one update of that level to the next, so it is coded against
     the book like the quantity is (one more STATE column, 7.3; the book holds up to MAX_STATE_COLS). The
     book keys a level by its group and price, where KEY_STATE has the price alone: two groups (two venues'
     bids) resting at one price stay apart, and the levels carry over from block to block in the seed.
   Each candidate is priced with the real lane coder on the sample against the generic plan, and replaces
   it only when at least 1% cheaper, as everywhere in the planner, whatever the column is called. */

/* STATE items of column i on the sample, exactly as encode_block forms them in the first block: the rows' level
   numbers (7.4, from an empty starting book) index arrays that replay the primary column, which decides what a
   snapshot clears, next to column i. */
static int64_t plan_state_residuals(const AuraSchema *s, uint32_t i, int prim, int snap_column, int64_t mp,
                                    int64_t mc, int64_t *const *sample, int64_t *const *group_counts,
                                    int64_t *r, uint8_t *spc) {
    int key_column = s->columns[prim].ref_a;
    if (key_column < 0 || key_column >= (int)s->num_columns || !sample[key_column]) return -1;
    int64_t rows = 0;
    for (int64_t m = 0; m < mp; m++)
        for (int g = 0; g < s->num_groups; g++) rows += group_counts[g][m];
    if (rows != mc) return -1;
    LevelLayout lay;
    memset(&lay, 0, sizeof(lay));
    int64_t *tab = NULL, *lvl = (int64_t *)malloc(sizeof(int64_t) * (size_t)(mc + 1));
    if (!lvl || book_levels(s, mp, mc, group_counts, sample[key_column], NULL, &lay, &tab, lvl) < 0) {
        free(lvl); return -1;
    }
    size_t cells = 2 * (size_t)(lay.T ? lay.T : 1);
    int64_t *cur = (int64_t *)calloc(cells, sizeof(int64_t)), *prv = (int64_t *)calloc(cells, sizeof(int64_t));
    uint32_t *stamp = (uint32_t *)malloc(sizeof(uint32_t) * (size_t)(lay.T ? lay.T : 1));
    int64_t rep = -1;
    if (cur && prv && stamp) {
        const int64_t *vals[2] = {sample[prim], sample[i]};
        int64_t *res[2] = {NULL, r};
        uint8_t *sp[2] = {NULL, spc};
        rep = 0;
        book_state_items(mp, s->num_groups, group_counts, lvl, snap_column >= 0 ? sample[snap_column] : NULL, 2, vals,
                         lay.T, cur, prv, stamp, res, sp, &rep);
    }
    free(cur); free(prv); free(stamp); free(lvl); free(tab);
    return rep < 0 ? -1 : mc;
}

static int plan_child_level(AuraSchema *s, uint32_t i, int prim, int px_column, int state_ok, int64_t mp,
                            int64_t mc, int64_t *const *sample, int64_t *const *group_counts, int snap_column,
                            const uint8_t *is_flag, const uint8_t *is_key, const uint8_t *few,
                            const AuraMask column_deps[AURA_MAX_COLUMNS], HistHT *ht, int64_t *r, uint8_t *ctx) {
    AuraColumn *sl = &s->columns[i];
    const AuraColumn orig = *sl;
    int64_t gen_bytes = INT64_MAX;
    int rc = plan_column_unified(s, i, mp, mc, 0, sample, group_counts, snap_column, is_flag, is_key, few, column_deps,
                               ht, r, ctx, &gen_bytes);
    if (rc != AURA_OK || orig.ctx_mode != AURA_CTX_AUTO || mc < 4) return rc;
    int64_t n = mc;
    const int64_t *x = sample[i], *pq = sample[prim];
    int64_t *items = (int64_t *)malloc(sizeof(int64_t) * (size_t)n);
    int64_t *rd = (int64_t *)malloc(sizeof(int64_t) * (size_t)n);
    uint8_t *spc = (uint8_t *)malloc((size_t)n);
    if (!items || !rd || !spc) { free(items); free(rd); free(spc); return AURA_ERR_NOMEM; }
    /* Candidates are compared on the bytes the lane coder spends on the sample. Decode work matters only where
       a choice slows the reads of other columns: a state column is replayed with the book, so every read of
       the book's quantity (a depth view too) decodes it as well; it is charged that work (plan_work_bits, one
       dependency plus its contexts). The generic plan and the omitted rows add no work to other columns. */
    double best = gen_bytes == INT64_MAX ? INFINITY : (double)gen_bytes;
    int omit_ok = 1, shift_ok = 1, choice = 0;
    int64_t nz = 0;
    for (int64_t k = 0; k < n; k++) {
        if (pq[k] == 0) { if (x[k] != 0) omit_ok = 0; }
        else { nz++; if (x[k] < 1) shift_ok = 0; }
    }
    if (omit_ok && nz > 0 && nz < n) {
        for (int pass = 0; pass < 2; pass++) { /* 0: the values (minus one when all >= 1), 1: minus the quantity */
            if (pass == 1) plan_residuals(s, i, AURA_OP_DIFF, (uint16_t)prim, AURA_NO_COLUMN, 0, sample, n, 0, rd, spc);
            int64_t m = 0;
            for (int64_t k = 0; k < n; k++)
                if (pq[k] != 0) items[m++] = pass ? rd[k] : (shift_ok ? x[k] - 1 : x[k]);
            int64_t bytes = plan_lane_bytes(items, NULL, 0, m, NULL, 1, s->profile);
            if (bytes != INT64_MAX && (double)bytes < best * 0.99) { best = (double)bytes; choice = 1 + pass; }
        }
    }
    if (state_ok && plan_state_residuals(s, i, prim, snap_column, mp, mc, sample, group_counts, rd, spc) == n) {
        AuraColumn keep = *sl;
        sl->pred_op = AURA_OP_STATE;
        sl->ctx_mode = AURA_CTX_DEPTH8;
        int nctx = 1;
        build_column_ctx(s, i, mp, mc, sample, group_counts, snap_column, ctx, &nctx);
        *sl = keep;
        int64_t bytes = plan_lane_bytes(rd, spc, 3, n, ctx, nctx, s->profile);
        double eff = (double)bytes + plan_work_bits(s, AURA_OP_STATE, (uint16_t)px_column, 2, nctx, 0, n) / 8.0;
        if (bytes != INT64_MAX && eff < best * 0.99) { best = eff; choice = 3; }
    }
    if (choice) {
        *sl = orig;
        sl->ref_b = AURA_NO_COLUMN;
        sl->ctx_column = AURA_NO_COLUMN;
        sl->pred_param = 0;
        if (choice == 3) {
            sl->pred_op = AURA_OP_STATE;
            sl->ref_a = (uint16_t)px_column;
            sl->ctx_mode = AURA_CTX_DEPTH8;
        } else {
            sl->pred_op = choice == 2 ? AURA_OP_DIFF : AURA_OP_RAW;
            sl->ref_a = choice == 2 ? (uint16_t)prim : AURA_NO_COLUMN;
            sl->ctx_mode = AURA_CTX_NONE;
            sl->column_flags |= AURA_COL_OMIT_WHEN_ZERO;
            if (choice == 1 && shift_ok) sl->column_flags |= AURA_COL_SHIFT_M1;
            sl->cond_column = (uint16_t)prim;
        }
    }
    free(items); free(rd); free(spc);
    return AURA_OK;
}

/* ---- The stored order of related pairs ------------------------------------------------------------
   A column refers only to earlier columns, so a relation between two columns can only be used in one direction:
   the order decides which. For each pair found from the sample's values, the planner prices both orders on the
   sample with the real lane coder and keeps the cheaper total for the two columns:
   - a two-value column X and the column P whose moves it follows (follow_partner): X after P, coded by the rule
     (FOLLOW), against X before P, coded on its own while P may be coded from X's sign (SIGNED_STEP).
   The own-history plans (RAW, STEP; the changes for X) stand for each column's plan without the other: a lower
   bound on what the column planner finds, so a move is made only where the relation wins against them. The
   column planner then prices every candidate again in the new order. Work: one follow_partner search per column
   of two values, and 7 lanes priced per pair found. */
static void plan_price_cand2(const AuraSchema *s, uint32_t i, uint8_t op, uint16_t a, uint16_t rb, uint8_t e,
                             int64_t *const *sample, int64_t n, int64_t win_len, int64_t *r, uint8_t *spc, double *best) {
    int64_t m = plan_residuals(s, i, op, a, rb, e, sample, n, win_len, r, spc);
    int64_t b = plan_lane_bytes(r, NULL, 0, m, NULL, 1, s->profile);
    if (b == INT64_MAX) return;
    int nd = 1 + (a != AURA_NO_COLUMN) + (rb != AURA_NO_COLUMN);
    double eff = (double)b + plan_work_bits(s, op, a, nd, 1, s->columns[i].phys_kind == AURA_KIND_BOOL,
                                            plan_res_len(op, n)) / 8.0;
    if (eff < *best) *best = eff;
}

static void plan_price_cand(const AuraSchema *s, uint32_t i, uint8_t op, uint16_t a, uint8_t e, int64_t *const *sample,
                            int64_t n, int64_t win_len, int64_t *r, uint8_t *spc, double *best) {
    int64_t m = plan_residuals(s, i, op, a, AURA_NO_COLUMN, e, sample, n, win_len, r, spc);
    int64_t b = plan_lane_bytes(r, NULL, 0, m, NULL, 1, s->profile);
    if (b == INT64_MAX) return;
    int nd = plan_cand_nd(op, e, a != AURA_NO_COLUMN ? 2 : 1);
    double eff = (double)b + plan_work_bits(s, op, a, nd, 1, s->columns[i].phys_kind == AURA_KIND_BOOL,
                                            plan_res_len(op, n)) / 8.0;
    if (eff < *best) *best = eff;
}

/* - two number columns of one series (an open and a close): either may be coded from the other's previous row
     (DIFF_PREV) or its own row (DIFF), so the order of two neighbours in a series is priced both ways. A series
     is the columns of one kind and scale within 1/16 of each other on 12 of 16 rows spread over the sample
     (DEBT(planner-constant): the "one series" screen of the typed writer's order); the neighbour of column i is
     the first later column of its series. For i, its neighbour j and the series column h before i: i before j
     costs i (on its own or from h) plus j (on its own or from i); j before i costs j (on its own or from h) plus
     i (on its own or from j); i moves behind j when the second is cheaper by at least 1% of i's own cost. The
     pairs are estimated first (order-0 on 512 rows, as the context search does on wide tables) and an estimated
     win is priced by the lane coder, one lane per term: the plan the estimate picked. A column moves at most once and never behind a
     column that moves. Work for N columns: at most N^2/2 screens of 16 rows (each column stops at its
     neighbour), N pairs estimated (10 lanes each), the wins priced. */
#define PLAN_LAG_SCREEN 16
static int lag_near(const AuraSchema *s, int64_t *const *sample, const int64_t *rows, uint32_t i, uint32_t j) {
    if (s->columns[j].phys_kind != s->columns[i].phys_kind || s->columns[j].scale != s->columns[i].scale) return 0;
    const int64_t *x = sample[i], *y = sample[j];
    int near = 0;
    for (int q = 0; q < PLAN_LAG_SCREEN; q++) {
        uint64_t d = uabs64(wdiff(x[rows[q]], y[rows[q]])), mx = uabs64(x[rows[q]]);
        if (uabs64(y[rows[q]]) > mx) mx = uabs64(y[rows[q]]);
        near += d <= mx / 16;
    }
    return near * 4 >= PLAN_LAG_SCREEN * 3;
}

/* The cheapest plan of column i by the order-0 estimate on m rows: on its own (RAW, STEP), or from column a (DIFF,
   DIFF_PREV) when a is set; *op and *ref name it. With priced set, only that plan is priced by the lane coder on
   the whole sample (the estimate picks, the coder confirms: one lane per term). */
static double lag_cost(const AuraSchema *s, int64_t *const *sample, uint32_t i, int a, int64_t m_est, int64_t mp,
                       int64_t win_p, int priced, HistHT *ht, int64_t *r, uint8_t *spc) {
    static const uint8_t ops[4] = {AURA_OP_RAW, AURA_OP_STEP, AURA_OP_DIFF, AURA_OP_DIFF_PREV};
    double best = INFINITY;
    int bk = 0;
    for (int k = 0; k < 4; k++) {
        if (k >= 2 && a < 0) break;
        uint16_t ra = k < 2 ? AURA_NO_COLUMN : (uint16_t)a;
        plan_residuals(s, i, ops[k], ra, AURA_NO_COLUMN, 0, sample, m_est, 0, r, spc);
        double e = score_residuals(ht, r, plan_res_len(ops[k], m_est));
        if (e < best) { best = e; bk = k; }
    }
    if (!priced) return best;
    double b = INFINITY;
    plan_price_cand(s, i, ops[bk], bk < 2 ? AURA_NO_COLUMN : (uint16_t)a, 0, sample, mp, win_p, r, spc, &b);
    return b;
}

static int plan_lag_order(const AuraSchema *s, int64_t *const *sample, const uint8_t *few, int64_t mp, int64_t win_p,
                          int64_t *r, uint8_t *spc, int32_t *after) {
    uint32_t nc = s->num_columns;
    if (mp < PLAN_LAG_SCREEN + 1) return 0;
    int64_t m_est = mp > 512 ? 512 : mp; /* the estimate's rows, as the context search on wide tables */
    int64_t rows[PLAN_LAG_SCREEN];
    for (int j = 0; j < PLAN_LAG_SCREEN; j++) rows[j] = 1 + (int64_t)j * (mp - 1) / PLAN_LAG_SCREEN;
    int32_t *next = (int32_t *)malloc(sizeof(int32_t) * nc), *prev = (int32_t *)malloc(sizeof(int32_t) * nc);
    uint8_t *target = (uint8_t *)calloc(nc, 1);
    HistHT ht = {0};
    int changed = 0;
    if (!next || !prev || !target || hht_reserve(&ht, mp + 8) < 0) { free(next); free(prev); free(target); hht_free(&ht); return -1; }
#define LAG_OK(c) (sample[(c)] && !few[(c)] && s->columns[(c)].axis == 0 && \
                   (s->columns[(c)].phys_kind == AURA_KIND_INT64 || s->columns[(c)].phys_kind == AURA_KIND_FLOAT64))
    for (uint32_t i = 0; i < nc; i++) { next[i] = prev[i] = -1; if (after[i] >= 0) target[after[i]] = 1; }
    for (uint32_t i = 0; i < nc; i++) {
        if (!LAG_OK(i)) continue;
        for (uint32_t j = i + 1; j < nc && next[i] < 0; j++)
            if (LAG_OK(j) && lag_near(s, sample, rows, i, j)) next[i] = (int32_t)j;
        if (next[i] >= 0 && prev[next[i]] < 0) prev[next[i]] = (int32_t)i;
    }
    for (uint32_t i = 0; i < nc; i++) {
        int j = next[i], h = prev[i];
        if (j < 0 || after[i] >= 0 || after[j] >= 0 || target[i]) continue;
        double keep = 0, swap = 0, own_i = 0;
        for (int priced = 0; priced < 2; priced++) {
            double ci_h = lag_cost(s, sample, i, h, m_est, mp, win_p, priced, &ht, r, spc);
            double cj_i = lag_cost(s, sample, (uint32_t)j, (int)i, m_est, mp, win_p, priced, &ht, r, spc);
            double cj_h = lag_cost(s, sample, (uint32_t)j, h, m_est, mp, win_p, priced, &ht, r, spc);
            double ci_j = lag_cost(s, sample, i, j, m_est, mp, win_p, priced, &ht, r, spc);
            own_i = lag_cost(s, sample, i, -1, m_est, mp, win_p, priced, &ht, r, spc);
            keep = ci_h + cj_i;
            swap = cj_h + ci_j;
            if (!(swap < keep - 0.01 * own_i)) break;
        }
        if (swap < keep - 0.01 * own_i) { after[i] = j; target[j] = 1; changed = 1; }
    }
#undef LAG_OK
    free(next); free(prev); free(target); hht_free(&ht);
    return changed;
}

/* - a product with a wide residual (a bar's notional from its volume and a price of the bar): x = a * b needs a
     and b stored first. For every number column x and pair (a, b) of number columns, a product within 1/16 of x
     on 6 of 8 rows spread over the sample (PRODUCT for decimals, at the scale shift the writer would choose;
     FLOAT_EXPR a*b for a raw float x) is a candidate when a or b is stored after x; the PLAN_TOPK nearest are
     priced by the lane coder against x on its own, and x moves behind the later of the two when the product is
     cheaper by at least 1% (the two must not move themselves). Work bound: N^2/2 pairs of 8 rows per column,
     so only for tables of at most PLAN_PRODUCT_COLS number columns (wider tables keep their order). */
#define PLAN_PRODUCT_COLS 64 /* the cubic screen's bound: 64^3 * 8 = 2.1 M row tests at most */
static int plan_product_order(const AuraSchema *s, int64_t *const *sample, const uint8_t *few, int64_t mp,
                              int64_t win_p, int64_t *r, uint8_t *spc, int32_t *after) {
    uint32_t nc = s->num_columns, nnum = 0;
#define PRD_OK(c) (sample[(c)] && !few[(c)] && s->columns[(c)].axis == 0 && \
                   (s->columns[(c)].phys_kind == AURA_KIND_INT64 || s->columns[(c)].phys_kind == AURA_KIND_FLOAT64))
    for (uint32_t c = 0; c < nc; c++) nnum += PRD_OK(c);
    if (nnum > PLAN_PRODUCT_COLS || mp < 16) return 0;
    uint8_t *target = (uint8_t *)calloc(nc, 1);
    if (!target) return -1;
    for (uint32_t c = 0; c < nc; c++) if (after[c] >= 0) target[after[c]] = 1;
    int64_t rows[8];
    for (int j = 0; j < 8; j++) rows[j] = 1 + (int64_t)j * (mp - 1) / 8;
    int changed = 0;
    typedef struct { int near; uint32_t a, b; } PrdPair;
    PrdPair *tops = (PrdPair *)calloc((size_t)nc * PLAN_TOPK, sizeof(PrdPair));
    int *ntops = (int *)calloc(nc, sizeof(int));
    uint8_t *factor = (uint8_t *)calloc(nc, 1); /* a factor of another column's product: it stays where it is */
    if (!tops || !ntops || !factor) { free(tops); free(ntops); free(factor); free(target); return -1; }
    for (int pass = 0; pass < 2; pass++)
    for (uint32_t x = 0; x < nc; x++) {
        if (!PRD_OK(x) || after[x] >= 0 || target[x]) continue;
        const AuraColumn *sx = &s->columns[x];
        int fx = fexpr_target_ok(sx);
        if (!fx && sx->scale == 255) continue;
        PrdPair *top = tops + (size_t)x * PLAN_TOPK;
        int ntop = ntops[x];
        if (pass == 1) goto price;
        for (uint32_t a = 0; a < nc; a++) {
            if (a == x || !PRD_OK(a) || after[a] >= 0 || s->columns[a].scale == 255) continue;
            for (uint32_t b = a; b < nc; b++) {
                if (b == x || !PRD_OK(b) || after[b] >= 0 || s->columns[b].scale == 255) continue;
                int near = 0;
                if (fx) {
                    near = fexpr_near16(sx, &s->columns[a], &s->columns[b], sample[x], sample[a], sample[b], rows);
                } else {
                    int shift = (int)s->columns[a].scale + (int)s->columns[b].scale - (int)sx->scale;
                    if (shift < -18 || shift > 18) continue;
                    int ks = choose_ref_shift(AURA_OP_PRODUCT, shift, sample[x], sample[a], sample[b], 64 < mp ? 64 : mp);
                    for (int q = 0; q < 8; q++) {
                        int64_t k = rows[q];
                        uint64_t d = uabs64(wdiff(sample[x][k], eval_product_pred(sample[a][k], sample[b][k], shift - ks)));
                        near += d <= uabs64(sample[x][k]) / 16;
                    }
                }
                if (near < 6) continue;
                int pos = ntop < PLAN_TOPK ? ntop++ : PLAN_TOPK;
                if (pos == PLAN_TOPK) { if (near <= top[PLAN_TOPK - 1].near) continue; pos = PLAN_TOPK - 1; }
                while (pos > 0 && top[pos - 1].near < near) { top[pos] = top[pos - 1]; pos--; }
                top[pos].near = near; top[pos].a = a; top[pos].b = b;
            }
        }
        ntops[x] = ntop;
        for (int t = 0; t < ntop; t++) factor[top[t].a] = factor[top[t].b] = 1;
        if (fx) {
            /* the references of a float computed from others (an expression within 64 ULP on 4 of the 8 rows, the
               column planner's screen) stay where they are too: moving one would break that relation */
            for (uint32_t a = 0; a < nc; a++) {
                if (a == x || !PRD_OK(a)) continue;
                for (uint32_t b = AURA_NO_COLUMN; ; b = (b == AURA_NO_COLUMN) ? 0 : b + 1) {
                    if (b != AURA_NO_COLUMN && b >= nc) break;
                    if (b != AURA_NO_COLUMN && (b == a || b == x || !PRD_OK(b))) continue;
                    const AuraColumn *sb = b != AURA_NO_COLUMN ? &s->columns[b] : NULL;
                    for (int e = sb ? 4 : 0; e < (sb ? FEXPR_KERNELS : 4); e++) {
                        int small = 0;
                        for (int q = 0; q < 8; q++)
                            small += uabs64(wdiff(fexpr_ord(sx, sample[x][rows[q]]),
                                                  fexpr_row(sx, e, &s->columns[a], sample[a], sb, sb ? sample[b] : NULL,
                                                            rows[q]))) <= 64;
                        if (small >= 4) { factor[a] = 1; if (sb) factor[b] = 1; }
                    }
                }
            }
        }
        continue;
    price:
        if (!ntop || factor[x]) continue;
        int any_later = 0; /* only a pair stored after x needs a move */
        for (int t = 0; t < ntop; t++) any_later |= top[t].a > x || top[t].b > x;
        if (!any_later) continue;
        double own = INFINITY, best = INFINITY;
        int best_t = -1;
        plan_price_cand(s, x, AURA_OP_RAW, AURA_NO_COLUMN, 0, sample, mp, win_p, r, spc, &own);
        plan_price_cand(s, x, AURA_OP_STEP, AURA_NO_COLUMN, 0, sample, mp, win_p, r, spc, &own);
        for (int t = 0; t < ntop; t++) {
            double c = INFINITY;
            if ((top[t].a < x && top[t].b < x) || after[top[t].a] >= 0 || after[top[t].b] >= 0) continue;
            if (fx) plan_price_cand2(s, x, AURA_OP_FLOAT_EXPR, (uint16_t)top[t].a, (uint16_t)top[t].b, 7, sample, mp,
                                     win_p, r, spc, &c);
            else plan_price_cand2(s, x, AURA_OP_PRODUCT, (uint16_t)top[t].a, (uint16_t)top[t].b, 0, sample, mp, win_p,
                                  r, spc, &c);
            if (c < best) { best = c; best_t = t; }
        }
        if (best_t >= 0 && best < own * 0.99) {
            uint32_t last = top[best_t].a > top[best_t].b ? top[best_t].a : top[best_t].b;
            after[x] = (int32_t)last;
            target[last] = 1;
            changed = 1;
        }
    }
#undef PRD_OK
    free(target); free(tops); free(ntops); free(factor);
    return changed;
}

static int plan_relation_order(const AuraSchema *s, int64_t *const *sample, const uint8_t *few, const uint8_t *is_flag,
                               int64_t mp, int64_t win_p, uint32_t *perm) {
    uint32_t nc = s->num_columns;
    int64_t *r = (int64_t *)malloc(sizeof(int64_t) * (size_t)(mp + 8));
    uint8_t *spc = (uint8_t *)malloc((size_t)(mp + 8));
    int32_t *after = (int32_t *)malloc(sizeof(int32_t) * nc); /* the column a column is moved behind, or -1 */
    int changed = 0;
    if (!r || !spc || !after) { free(r); free(spc); free(after); return -1; }
    for (uint32_t i = 0; i < nc; i++) after[i] = -1;
    for (uint32_t x = 0; x < nc; x++) {
        if (!few[x] || !sample[x] || s->columns[x].axis != 0) continue;
        int p = follow_partner(s, x, nc, sample, few, mp, NULL);
        if (p < 0 || (uint32_t)p < x) continue; /* no relation, or the order already allows the rule */
        double x_plain = INFINITY, x_rule = INFINITY, p_own = INFINITY, p_signed = INFINITY;
        int is_bool = s->columns[x].phys_kind == AURA_KIND_BOOL;
        plan_price_cand(s, x, AURA_OP_RAW, AURA_NO_COLUMN, 0, sample, mp, win_p, r, spc, &x_plain);
        plan_price_cand(s, x, is_bool ? AURA_OP_FLIP : AURA_OP_FOLLOW, AURA_NO_COLUMN, FOLLOW_CHANGES, sample, mp, win_p,
                        r, spc, &x_plain);
        if (!is_bool) plan_price_cand(s, x, AURA_OP_STEP, AURA_NO_COLUMN, 0, sample, mp, win_p, r, spc, &x_plain);
        plan_price_cand(s, x, AURA_OP_FOLLOW, (uint16_t)p, FOLLOW_GAPS, sample, mp, win_p, r, spc, &x_rule);
        plan_price_cand(s, x, AURA_OP_FOLLOW, (uint16_t)p, FOLLOW_FLAGS, sample, mp, win_p, r, spc, &x_rule);
        plan_price_cand(s, (uint32_t)p, AURA_OP_RAW, AURA_NO_COLUMN, 0, sample, mp, win_p, r, spc, &p_own);
        plan_price_cand(s, (uint32_t)p, AURA_OP_STEP, AURA_NO_COLUMN, 0, sample, mp, win_p, r, spc, &p_own);
        if (is_flag[x])
            plan_price_cand(s, (uint32_t)p, AURA_OP_SIGNED_STEP, (uint16_t)x, 0, sample, mp, win_p, r, spc, &p_signed);
        double with_rule = x_rule + p_own, without = x_plain + (p_signed < p_own ? p_signed : p_own);
        /* the 1% the column planner asks of a new plan, of the column whose plan the order decides */
        if (with_rule < without && without - with_rule >= 0.01 * x_plain) { after[x] = p; changed = 1; }
    }
    int rc_b = plan_lag_order(s, sample, few, mp, win_p, r, spc, after);
    if (rc_b < 0) { free(r); free(spc); free(after); return -1; }
    changed |= rc_b;
    int rc_c = plan_product_order(s, sample, few, mp, win_p, r, spc, after);
    if (rc_c < 0) { free(r); free(spc); free(after); return -1; }
    changed |= rc_c;
    if (changed) {
        /* the new order: every column in place, followed by the columns moved behind it (in their order) */
        uint32_t k = 0;
        for (uint32_t i = 0; i < nc; i++) {
            if (after[i] >= 0) continue;
            perm[k++] = i;
            for (uint32_t j = 0; j < nc; j++) if (after[j] == (int32_t)i) perm[k++] = j;
        }
    }
    free(r); free(spc); free(after);
    return changed;
}

/* aura_plan_auto with a reorder: when perm is not NULL and every column is AUTO without references (a writer
   that owns the column order: the typed writer), the planner may change the stored order; perm[new] = old, and
   the return tells whether it did (1) */
static int plan_auto_impl(AuraSchema *s, int64_t parent_rows, int64_t child_rows,
                          const int64_t *const *group_counts, const AuraColIn *cols, uint32_t *perm, int *reordered) {
    if (reordered) *reordered = 0;
    if (!s || !cols) return AURA_ERR_ARGS;
    int64_t span_p = parent_rows < (int64_t)s->block_target ? parent_rows : (int64_t)s->block_target;
    int64_t mp = span_p < 4096 ? span_p : 4096;
    int64_t win_p = (s->num_groups == 0 && span_p >= 8192) ? 1024 : 0;
    int64_t mc = 0;
    if (s->num_groups > 0 && group_counts) {
        for (int64_t m = 0; m < mp; m++)
            for (int g = 0; g < s->num_groups; g++) mc += group_counts[g][m];
        if (mc > child_rows) mc = child_rows;
    } else {
        mc = child_rows < 8192 ? child_rows : 8192;
    }

    int64_t max_n = (mp > mc ? mp : mc) + 8;
    int64_t *sample[AURA_MAX_COLUMNS] = {0};
    int64_t *cand_r = (int64_t *)malloc(sizeof(int64_t) * (size_t)max_n);
    uint8_t *ctx_s  = (uint8_t *)malloc((size_t)max_n);
    HistHT   ht     = {0};
    uint8_t  dom[AURA_MAX_COLUMNS];
    uint8_t  is_flag[AURA_MAX_COLUMNS] = {0};
    uint8_t  is_key[AURA_MAX_COLUMNS]  = {0};
    uint8_t  few[AURA_MAX_COLUMNS]     = {0}; /* at most two distinct values on the sample */
    AuraMask column_deps[AURA_MAX_COLUMNS] = {{{0}}};
    int      snap_column = -1, prc = AURA_OK;
    for (uint32_t i = 0; i < s->num_columns; i++) if (s->columns[i].column_flags & AURA_COL_SNAP_CLEAR) snap_column = (int)i;
    if (!cand_r || !ctx_s || hht_reserve(&ht, max_n) < 0) { free(cand_r); free(ctx_s); hht_free(&ht); return AURA_ERR_NOMEM; }

    for (uint32_t i = 0; i < s->num_columns; i++) {
        AuraColumn *sl = &s->columns[i];
        dom[i] = infer_domain(sl);
        if (s->ts_column == AURA_TS_AUTO && sl->axis == 0 && dom[i] == 1 && !(sl->column_flags & AURA_COL_EXCEPTIONS) &&
            (sl->phys_kind == AURA_KIND_INT64 || sl->phys_kind == AURA_KIND_FLOAT64))
            s->ts_column = (int16_t)i;
        int64_t n = (sl->axis == 0) ? mp : mc;
        if (sl->phys_kind != AURA_KIND_BYTES16 && n > 0) {
            sample[i] = (int64_t *)malloc(sizeof(int64_t) * (size_t)n);
            if (!sample[i]) {
                for (uint32_t k = 0; k < i; k++) free(sample[k]);
                free(cand_r); free(ctx_s); hht_free(&ht); return AURA_ERR_NOMEM;
            }
            if (sl->axis == 0 && win_p > 0) {
                for (int w = 0; w < 4; w++) {
                    int64_t off = (int64_t)w * (span_p - win_p) / 3;
                    (void)extract_col_i64(sl, &cols[i], off, win_p, sample[i] + w * win_p);
                    if ((sl->column_flags & AURA_COL_NULLABLE) && cols[i].nulls)
                        null_fill(sample[i] + w * win_p, cols[i].nulls + off, win_p, 1);
                }
            } else {
                (void)extract_col_i64(sl, &cols[i], 0, n, sample[i]); /* the planner only samples; the encoder validates */
                if ((sl->column_flags & AURA_COL_NULLABLE) && cols[i].nulls) null_fill(sample[i], cols[i].nulls, n, 1);
            }
            int flg = 1;
            for (int64_t k = 0; k < n && flg; k++) flg = (uint64_t)sample[i][k] <= 1;
            is_flag[i] = (uint8_t)flg;
            hht_clear(&ht);
            int64_t distinct = 0;
            for (int64_t k = 0; k < n && distinct * 2 <= n; k++) {
                HistEnt *e = hht_insert(&ht, (uint64_t)sample[i][k]);
                if (e->cnt++ == 0) distinct++;
            }
            hht_clear(&ht);
            is_key[i] = (uint8_t)(distinct >= 2 && distinct * 2 <= n);
            few[i] = (uint8_t)(distinct <= 2);
        }
    }

    int may_reorder = perm && s->num_groups == 0 && s->num_columns > 1;
    for (uint32_t i = 0; i < s->num_columns && may_reorder; i++) {
        const AuraColumn *sl = &s->columns[i];
        if (sl->pred_op != AURA_OP_AUTO || sl->ctx_mode != AURA_CTX_AUTO || sl->ref_a != AURA_NO_COLUMN ||
            sl->ref_b != AURA_NO_COLUMN || sl->ctx_column != AURA_NO_COLUMN || sl->cond_column != AURA_NO_COLUMN ||
            (sl->column_flags & (AURA_COL_OMIT_WHEN_ZERO | AURA_COL_SNAP_CLEAR)))
            may_reorder = 0;
    }
    if (may_reorder && mp >= 4) {
        int ch = plan_relation_order(s, sample, few, is_flag, mp, win_p, perm);
        if (ch < 0) prc = AURA_ERR_NOMEM;
        if (ch > 0) {
            /* apply perm to the columns and everything the planner keeps per column */
            uint32_t nc = s->num_columns;
            AuraColumn *oc = (AuraColumn *)malloc(sizeof(AuraColumn) * nc);
            int64_t **os = (int64_t **)malloc(sizeof(int64_t *) * nc);
            uint8_t *ob = (uint8_t *)malloc(4 * (size_t)nc);
            if (!oc || !os || !ob) { prc = AURA_ERR_NOMEM; }
            else {
                memcpy(oc, s->columns, sizeof(AuraColumn) * nc);
                memcpy(os, sample, sizeof(int64_t *) * nc);
                memcpy(ob, few, nc); memcpy(ob + nc, is_flag, nc); memcpy(ob + 2 * (size_t)nc, is_key, nc);
                memcpy(ob + 3 * (size_t)nc, dom, nc);
                int32_t ts_new = s->ts_column;
                for (uint32_t j = 0; j < nc; j++) {
                    uint32_t o = perm[j];
                    s->columns[j] = oc[o];
                    sample[j] = os[o];
                    few[j] = ob[o]; is_flag[j] = ob[nc + o]; is_key[j] = ob[2 * (size_t)nc + o]; dom[j] = ob[3 * (size_t)nc + o];
                    if (s->ts_column >= 0 && (uint32_t)s->ts_column == o) ts_new = (int32_t)j;
                }
                s->ts_column = ts_new;
                if (reordered) *reordered = 1;
            }
            free(oc); free(os); free(ob);
        }
    }

    int child_px_idx = -1;
    int primary_child_qty = -1;

    for (uint32_t i = 0; i < s->num_columns; i++) {
        AuraColumn *sl = &s->columns[i];

        int64_t n = (sl->axis == 0) ? mp : mc;
        if (sl->phys_kind == AURA_KIND_BYTES16) {
            sl->pred_op = AURA_OP_RAW;
            sl->ctx_mode = AURA_CTX_NONE;
            mask_set(&column_deps[i], i);
            continue;
        }
        if (n < 4) {
            if (sl->pred_op == AURA_OP_AUTO) sl->pred_op = (sl->phys_kind == AURA_KIND_BOOL) ? AURA_OP_FLIP : AURA_OP_RAW;
            if (sl->ctx_mode == AURA_CTX_AUTO) sl->ctx_mode = AURA_CTX_NONE;
            column_deps[i] = cand_deps_mask(i, sl->ref_a, sl->ref_b, sl->ctx_column, column_deps);
            continue;
        }

        if (sl->pred_op != AURA_OP_AUTO) {
            if (sl->axis == 1 && sl->pred_op == AURA_OP_LADDER && child_px_idx < 0) child_px_idx = (int)i;
            if (sl->axis == 1 && sl->pred_op == AURA_OP_STATE && primary_child_qty < 0) primary_child_qty = (int)i;
            if (sl->ctx_mode == AURA_CTX_AUTO) sl->ctx_mode = AURA_CTX_NONE;
            column_deps[i] = cand_deps_mask(i, sl->ref_a, sl->ref_b, sl->ctx_column, column_deps);
            continue;
        }

        if (sl->phys_kind == AURA_KIND_BOOL) {
            if (prc == AURA_OK) prc = plan_column_unified(s, i, mp, mc, win_p, sample, (int64_t *const *)group_counts,
                                                         snap_column, is_flag, is_key, few, column_deps, &ht, cand_r, ctx_s, NULL);
            column_deps[i] = cand_deps_mask(i, sl->ref_a, sl->ref_b, sl->ctx_column, column_deps);
            continue;
        }

        /* Axis 1 (Child) discovery: LADDER on the price, STATE on the quantity, then the further level columns
           by cost (plan_child_level). A column with exceptions is never a book or omit column (validate_schema). */
        if (sl->axis == 1 && !(sl->column_flags & AURA_COL_EXCEPTIONS)) {
            int nullable_child = (sl->column_flags & AURA_COL_NULLABLE) != 0;
            if (dom[i] == 2 && child_px_idx < 0 && s->num_groups > 0 && group_counts && !nullable_child) {
                sl->pred_op  = AURA_OP_LADDER;
                sl->ctx_mode = AURA_CTX_DEPTH8;
                child_px_idx = (int)i;
                if (s->key_mode == AURA_KEY_NONE) s->key_mode = AURA_KEY_GROUP_PRICE;
                mask_set(&column_deps[i], i);
                continue;
            }
            if (child_px_idx >= 0 && primary_child_qty >= 0 && s->num_groups > 0 && group_counts &&
                (sl->phys_kind == AURA_KIND_INT64 || sl->phys_kind == AURA_KIND_FLOAT64)) {
                /* One more state column keeps the book's columns contiguous (3.4 rule 16) only right after them */
                int n_state = 0;
                for (uint32_t j = 0; j < s->num_columns; j++) n_state += s->columns[j].pred_op == AURA_OP_STATE;
                int state_ok = !nullable_child && n_state < MAX_STATE_COLS &&
                               (s->columns[i - 1].pred_op == AURA_OP_STATE || s->columns[i - 1].pred_op == AURA_OP_LADDER);
                if (prc == AURA_OK)
                    prc = plan_child_level(s, i, primary_child_qty, child_px_idx, state_ok, mp, mc, sample,
                                           (int64_t *const *)group_counts, snap_column, is_flag, is_key, few,
                                           column_deps, &ht, cand_r, ctx_s);
                uint16_t dep = (sl->column_flags & AURA_COL_OMIT_WHEN_ZERO) ? sl->cond_column : (uint16_t)AURA_NO_COLUMN;
                column_deps[i] = cand_deps_mask(i, sl->ref_a, sl->ref_b == AURA_NO_COLUMN ? dep : sl->ref_b, sl->ctx_column, column_deps);
                continue;
            }
            if (child_px_idx >= 0 && primary_child_qty < 0 && dom[i] == 3 && !nullable_child) {
                sl->pred_op  = AURA_OP_STATE;
                sl->ref_a    = (uint16_t)child_px_idx;
                sl->ctx_mode = AURA_CTX_DEPTH8;
                primary_child_qty = (int)i;
                if (s->key_mode == AURA_KEY_NONE) s->key_mode = AURA_KEY_GROUP_PRICE;
                column_deps[i] = cand_deps_mask(i, sl->ref_a, AURA_NO_COLUMN, AURA_NO_COLUMN, column_deps);
                continue;
            }
        }

        if (prc == AURA_OK) prc = plan_column_unified(s, i, mp, mc, win_p, sample, (int64_t *const *)group_counts,
                                                     snap_column, is_flag, is_key, few, column_deps, &ht, cand_r, ctx_s, NULL);
        column_deps[i] = cand_deps_mask(i, sl->ref_a, sl->ref_b, sl->ctx_column, column_deps);
    }

    for (uint32_t i = 0; i < s->num_columns; i++) free(sample[i]);
    free(cand_r);
    free(ctx_s);
    hht_free(&ht);
    return prc;
}

int aura_plan_auto(AuraSchema *s, int64_t parent_rows, int64_t child_rows,
                   const int64_t *const *group_counts, const AuraColIn *cols) {
    return plan_auto_impl(s, parent_rows, child_rows, group_counts, cols, NULL, NULL);
}
