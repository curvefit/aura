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

int aura_template_format(const int64_t *v, int64_t n, const uint8_t *lit, int32_t width, const int32_t *pos,
                         int32_t ndig, uint8_t *out) {
    if (n < 0 || width < 1 || width > 64 || ndig < 0 || ndig > width || (n && (!v || !lit || !out)) || (ndig && !pos))
        return -1;
    for (int k = 0; k < ndig; k++)
        if (pos[k] < 0 || pos[k] >= width) return -1;
    for (int64_t i = 0; i < n; i++) {
        uint8_t *o = out + i * (int64_t)width;
        memcpy(o, lit, (size_t)width);
        int64_t x = v[i];
        int k = ndig - 1;
        if (x >= 0) {
            uint64_t u = (uint64_t)x;
            for (; k >= 1; k -= 2) {
                unsigned d = (unsigned)(u % 100);
                u /= 100;
                o[pos[k]] = (uint8_t)('0' + d % 10);
                o[pos[k - 1]] = (uint8_t)('0' + d / 10);
            }
            if (k == 0) o[pos[0]] = (uint8_t)('0' + u % 10);
        } else {
            for (; k >= 0; k--) {
                int64_t q = x / 10, r = x % 10;
                if (r < 0) { r += 10; q -= 1; }
                o[pos[k]] = (uint8_t)('0' + r);
                x = q;
            }
        }
    }
    return 0;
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
        if ((sl->column_flags & AURA_COL_EXCEPTIONS) && sl->phys_kind == AURA_KIND_INT64 && in->hi) {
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
        op == AURA_OP_DIFF_PREV || op == AURA_OP_DELTA_DIFF)
        return n > 1 ? n - 1 : 0;
    return n;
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
        int shift0 = (op == AURA_OP_PRODUCT)
            ? (int)s->columns[a].scale + (int)s->columns[b].scale - (int)s->columns[i].scale : 0;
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

static int plan_column_unified(AuraSchema *s, uint32_t i, int64_t mp, int64_t mc, int64_t win_p,
                             int64_t *const *sample, int64_t *const *group_counts, int snap_column,
                             const uint8_t *is_flag, const uint8_t *is_key,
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
        int nd_ = mask_count(&dm_); \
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
                        if (small >= 4) { PLAN_ADDE(AURA_OP_FLOAT_EXPR, (uint16_t)a, (uint16_t)b, (uint8_t)e); kept_fx++; }
                    }
                }
            }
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
        int best_nd = mask_count(&best_dm);
        double best_eff = (double)best.bytes +
                          plan_work_bits(s, best.op, best.a, best_nd, 1, is_bool, plan_res_len(best.op, n)) / 8.0;
        for (int64_t k = 1; k < kept; k++) {
            AuraMask dm = cand_deps_mask(i, c[k].a, c[k].b, AURA_NO_COLUMN, column_deps);
            int nd = mask_count(&dm);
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
        sl->pred_param = best.op == AURA_OP_FLOAT_EXPR ? best.e : 0;
        rc = AURA_OK;
        if (out_bytes) *out_bytes = best.bytes;
        if (sl->ctx_mode != AURA_CTX_AUTO) goto done;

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
                int nd = mask_count(&cdm);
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
            int nd = mask_count(&cdm);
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

/* STATE items of column i on the sample, exactly as encode_block forms them in the first block: the book is
   keyed like the planned state columns (by the key column of the primary one, per group under GROUP_PRICE)
   and replays the primary column, which decides what a snapshot clears, next to column i. */
static int64_t plan_state_residuals(const AuraSchema *s, uint32_t i, int prim, int snap_column, int64_t mp,
                                    int64_t mc, int64_t *const *sample, const int64_t *const *group_counts,
                                    int64_t *r, uint8_t *spc) {
    int key_column = s->columns[prim].ref_a;
    if (key_column < 0 || key_column >= (int)s->num_columns || !sample[key_column]) return -1;
    BookHT b = {0};
    if (bht_init(&b, 1024) < 0) return -1;
    const int64_t *pq = sample[prim], *x = sample[i], *keys = sample[key_column];
    const int64_t *snap = (snap_column >= 0) ? sample[snap_column] : NULL;
    int64_t pos = 0;
    for (int64_t m = 0; m < mp && pos < mc; m++) {
        int is_snap = snap && snap[m] != 0;
        if (is_snap) b.gen++;
        for (int g = 0; g < s->num_groups; g++) {
            uint8_t kg = (s->key_mode == AURA_KEY_GROUP_PRICE) ? (uint8_t)g : 0;
            for (int64_t k = 0; k < group_counts[g][m] && pos < mc; k++, pos++) {
                BookEnt *e = bht_get_or_insert(&b, kg, keys[pos]);
                if (!e) { bht_free(&b); return -1; }
                if (is_snap) e->gen = b.gen;
                for (int sc = 0; sc < 2; sc++) {
                    int64_t v = sc ? x[pos] : pq[pos], cur = e->curr[sc], prv = e->prev[sc], res = 0;
                    uint8_t code;
                    if (v == 0) code = 1;                       /* wipe */
                    else if (v == cur) code = 3;                /* same */
                    else if (prv != 0 && v == prv) code = 2;    /* undo */
                    else { code = 0; res = wdiff(v, cur); }     /* delta */
                    if (code != 3) { e->prev[sc] = cur; e->curr[sc] = v; }
                    if (sc) { spc[pos] = code; r[pos] = res; }
                }
                bht_sync_live(&b, e);
            }
        }
        if (is_snap) bht_finish_snapshot(&b, 2, 0, s->num_groups);
    }
    bht_free(&b);
    return pos;
}

static int plan_child_level(AuraSchema *s, uint32_t i, int prim, int px_column, int state_ok, int64_t mp,
                            int64_t mc, int64_t *const *sample, int64_t *const *group_counts, int snap_column,
                            const uint8_t *is_flag, const uint8_t *is_key, const AuraMask column_deps[AURA_MAX_COLUMNS],
                            HistHT *ht, int64_t *r, uint8_t *ctx) {
    AuraColumn *sl = &s->columns[i];
    const AuraColumn orig = *sl;
    int64_t gen_bytes = INT64_MAX;
    int rc = plan_column_unified(s, i, mp, mc, 0, sample, group_counts, snap_column, is_flag, is_key, column_deps, ht,
                               r, ctx, &gen_bytes);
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
    if (state_ok && plan_state_residuals(s, i, prim, snap_column, mp, mc, sample,
                                         (const int64_t *const *)group_counts, rd, spc) == n) {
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

int aura_plan_auto(AuraSchema *s, int64_t parent_rows, int64_t child_rows,
                   const int64_t *const *group_counts, const AuraColIn *cols) {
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
                                                         snap_column, is_flag, is_key, column_deps, &ht, cand_r, ctx_s, NULL);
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
                                           (int64_t *const *)group_counts, snap_column, is_flag, is_key, column_deps,
                                           &ht, cand_r, ctx_s);
                uint16_t dep = (sl->column_flags & AURA_COL_OMIT_WHEN_ZERO) ? sl->cond_column : (uint16_t)AURA_NO_COLUMN;
                column_deps[i] = cand_deps_mask(i, sl->ref_a, sl->ref_b == AURA_NO_COLUMN ? dep : sl->ref_b, sl->ctx_column, column_deps);
                continue;
            }
            if (child_px_idx >= 0 && primary_child_qty < 0 && dom[i] == 3 && !nullable_child) {
                sl->pred_op  = AURA_OP_STATE;
                sl->ref_a    = (uint8_t)child_px_idx;
                sl->ctx_mode = AURA_CTX_DEPTH8;
                primary_child_qty = (int)i;
                if (s->key_mode == AURA_KEY_NONE) s->key_mode = AURA_KEY_GROUP_PRICE;
                column_deps[i] = cand_deps_mask(i, sl->ref_a, AURA_NO_COLUMN, AURA_NO_COLUMN, column_deps);
                continue;
            }
        }

        if (prc == AURA_OK) prc = plan_column_unified(s, i, mp, mc, win_p, sample, (int64_t *const *)group_counts,
                                                     snap_column, is_flag, is_key, column_deps, &ht, cand_r, ctx_s, NULL);
        column_deps[i] = cand_deps_mask(i, sl->ref_a, sl->ref_b, sl->ctx_column, column_deps);
    }

    for (uint32_t i = 0; i < s->num_columns; i++) free(sample[i]);
    free(cand_r);
    free(ctx_s);
    hht_free(&ht);
    return prc;
}
