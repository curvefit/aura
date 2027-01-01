/* planner.c: AUTO planning: exact decimal-scale probes for the bindings, clock templates, input conversion to
   ticks, order-0 cost estimates, the decimal scale with exceptions, relationship discovery, the further level
   columns of an order book, and aura_plan_auto.
   May call: util, lane_encode, book, schema, predictors.
   docs/SPEC.md: 5.4. Included by the unity file csrc/aura.c. */

/* ---- Exact decimal-scale probes (used by bindings to choose a lossless fixed-point scale) ---- */

uint8_t aura_f64_decimal_scale(const double *x, const uint8_t *nulls, int64_t n) {
    if (!x || n <= 0) return 0;
    int s = 0;
    int64_t i = 0, verified = 0;
    while (verified < n) {
        if ((nulls && nulls[i]) || f64_ticks_exact(x[i], P10D[s])) {
            verified++;
        } else {
            do { s++; } while (s <= 18 && !f64_ticks_exact(x[i], P10D[s]));
            if (s > 18) return 255;
            verified = 1; /* x[i] holds at s; verify the remaining n - 1 values circularly */
        }
        if (++i == n) i = 0;
    }
    return (uint8_t)s;
}

uint8_t aura_f32_decimal_scale(const float *x, const uint8_t *nulls, int64_t n) {
    if (!x || n <= 0) return 0;
    int s = 0;
    int64_t i = 0, verified = 0;
    while (verified < n) {
        if ((nulls && nulls[i]) || f32_ticks_exact(x[i], P10D[s])) {
            verified++;
        } else {
            do { s++; } while (s <= 18 && !f32_ticks_exact(x[i], P10D[s]));
            if (s > 18) return 255;
            verified = 1;
        }
        if (++i == n) i = 0;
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
    int64_t i = 0, verified = 0;
    while (verified < n) {
        if ((nulls && nulls[i]) || f64_ticks_near(x[i], P10D[s], max_ulps)) {
            verified++;
        } else {
            do { s++; } while (s <= 18 && !f64_ticks_near(x[i], P10D[s], max_ulps));
            if (s > 18) return 255;
            verified = 1;
        }
        if (++i == n) i = 0;
    }
    return (uint8_t)s;
}

uint8_t aura_f32_round_scale(const float *x, const uint8_t *nulls, int64_t n, uint32_t max_ulps) {
    if (!x || n <= 0) return 0;
    int s = 0;
    int64_t i = 0, verified = 0;
    while (verified < n) {
        if ((nulls && nulls[i]) || f32_ticks_near(x[i], P10D[s], max_ulps)) {
            verified++;
        } else {
            do { s++; } while (s <= 7 && !f32_ticks_near(x[i], P10D[s], max_ulps));
            if (s > 7) return 255;
            verified = 1;
        }
        if (++i == n) i = 0;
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

/* Ticks of 128-bit decimals hi:lo (hi NULL: the sign of lo) at z places fewer than their type (4.7): the nearest
   one, half away from zero. A value whose tick does not fit int64 repeats the previous tick, as in 4.6. */
static void dec_ticks(const int64_t *lo, const int64_t *hi, int64_t n, int z, int64_t *out) {
    int64_t prev = 0;
    if (z > 38) { memset(out, 0, sizeof(int64_t) * (size_t)n); return; } /* a 128-bit value is below half a tick */
    const u128 p10 = p10_128(z), p5 = p10 >> z, mask = ((u128)1 << z) - 1;
    u128 inv = (3 * p5) ^ 2; /* 1 / 5^z mod 2^128 by Newton's steps: most values are exact multiples */
    for (int k = 0; k < 5; k++) inv *= 2 - p5 * inv;
    for (int64_t k = 0; k < n; k++) {
        const i128 v = join128(lo[k], hi ? hi[k] : lo[k] >> 63);
        if (!((u128)v & mask) && z <= 27) {
            /* the quotient modulo 2^128: in int64 its product with 5^27 or less stays below 2^126, so it is exact */
            const i128 q = (i128)((u128)(v >> z) * inv);
            if (q == (int64_t)q) { out[k] = prev = (int64_t)q; continue; }
        }
        const u128 u = ((v < 0 ? 0 - (u128)v : (u128)v) + (p10 >> 1)) / p10;
        if (u <= (u128)INT64_MAX) prev = v < 0 ? -(int64_t)u : (int64_t)u;
        out[k] = prev;
    }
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
        if (col_has_places(sl)) {
            dec_ticks(src, in->hi ? in->hi + offset : NULL, n, sl->logical.dec_scale - sl->scale, out);
            return 0;
        }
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

typedef struct { uint64_t screened, estimated, priced, rows; } PlanWork;
static _Thread_local PlanWork g_plan_work; /* counts since the thread started: aura_plan_work */

void aura_plan_work(uint64_t out[4]) {
    if (!out) return;
    out[0] = g_plan_work.screened;
    out[1] = g_plan_work.estimated;
    out[2] = g_plan_work.priced;
    out[3] = g_plan_work.rows;
}

/* Score order-0 bit cost (entropy + escape bits) of residual array r[0..n) in <20 us! */
/* Order-0 estimate of an L_CDE lane in bits: values seen more than twice are symbols of their own, rarer
   ones are coded like the lane coder's escapes, as their class (6.3: bit length, sign, two bits below the
   top one) plus the raw bits below it */
static double score_lane(HistHT *ht, const int64_t *r, int64_t n, int use_dec, uint32_t *cls_cnt, uint16_t *used) {
    if (n <= 0) return 0.0;
    aura_log2_ensure();
    g_plan_work.rows += (uint64_t)n;
    hht_clear(ht);
    int64_t raw_bits = 0;
    for (int64_t i = 0; i < n; i++) {
        uint64_t u = zz(r[i]);
        HistEnt *e = hht_insert(ht, u);
        if (!e) return 1e300;
        e->cnt++;
    }
    int nused = 0;
    double hsum = 0.0;
    for (int64_t k = 0; k < ht->nslots; k++) {
        HistEnt *e = &ht->t[ht->slots[k]];
        if (e->cnt > 2) {
            hsum += (double)e->cnt * aura_log2_u32(e->cnt);
            continue;
        }
        uint64_t rb;
        int nb;
        uint16_t cls = cde_class(unzz(e->key), 0, use_dec ? DEC_EXP_ALL : NULL, &rb, &nb);
        if (!cls_cnt[cls]) used[nused++] = cls;
        cls_cnt[cls] += e->cnt;
        raw_bits += (int64_t)nb * e->cnt;
    }
    for (int k = 0; k < nused; k++) {
        uint32_t cc = cls_cnt[used[k]];
        hsum += (double)cc * aura_log2_u32(cc);
        cls_cnt[used[k]] = 0;
    }
    int64_t nsym = ht->nslots < 64 ? ht->nslots : 64;
    double n_log2 = (uint64_t)n <= 4096ULL ? g_log2_tab[n] : log2((double)n);
    return (double)n * n_log2 - hsum + (double)raw_bits + 12.0 * (double)nsym;
}
static double score_residuals(HistHT *ht, const int64_t *r, int64_t n) {
    static _Thread_local uint32_t cls_cnt[1024];
    uint16_t used[1024];
    return score_lane(ht, r, n, 0, cls_cnt, used);
}

/* ---- Decimal scale with exceptions (aura_f64_plan_scale) ---------------------------------------------
   A column whose values almost all sit on a decimal grid used to fall back to raw bits (or a needlessly
   fine scale) because of a handful of values that do not: an average of two prices that lands one ULP off
   x.x5, a few sub-penny prints, a -0.0. With AURA_COL_EXCEPTIONS those values are stored as exceptions and
   the rest as ticks; this picks the scale by estimated size instead of "the smallest scale that fits all". */
#define PLAN_SCALE_SAMPLE 65536

/* Estimated bits of an integer lane: the cheaper of the values and their steps, after dividing out the
   common factor that L_CDE divides out (6.3). With cls (MAX_ECLS counts and as many used entries) the escape
   classes keep a value's trailing zeros apart, as CF_DECIMAL does. */
static double plan_lane_bits_dec(HistHT *ht, const int64_t *x, int64_t n, int64_t *tmp, uint32_t *cls, uint16_t *used,
                                 int values, int steps) {
    double best = 0.0;
    for (int pass = !values; pass < 1 + steps; pass++) {
        int64_t m = pass ? n - 1 : n;
        if (m <= 0) continue;
        uint64_t g = 0;
        for (int64_t k = 0; k < m; k++) {
            tmp[k] = pass ? wdiff(x[k + 1], x[k]) : x[k];
            if (g != 1) g = gcd64(g, uabs64(tmp[k]));
        }
        if (g > 1 && g <= (uint64_t)INT64_MAX) {
            ExactDiv64 ed = exact_div64_init(g);
            for (int64_t k = 0; k < m; k++) tmp[k] = exact_div64(tmp[k], ed);
        }
        double c = cls ? score_lane(ht, tmp, m, 1, cls, used) : score_residuals(ht, tmp, m);
        if (pass == !values || c < best) best = c;
    }
    return best;
}
static double plan_lane_bits(HistHT *ht, const int64_t *x, int64_t n, int64_t *tmp) {
    return plan_lane_bits_dec(ht, x, n, tmp, NULL, NULL, 1, 1);
}

/* ---- The places of a block of decimals (docs/SPEC.md 4.7) ----------------------------------------------
   A decimal column of 18 or 38 places usually holds values of a few: as ticks of its type they are full of zeros and
   leave int64, where every value is an exception that no predictor sees. A block of a places column states how many
   places its ticks have, and the rare value with more keeps the rest as an exception. */
#define PLACES_SAMPLE 4096
typedef struct {
    uint8_t p;   /* the places chosen */
    uint8_t fit; /* the most places at which every sampled value fits int64, with a bit to spare for differences */
} BlockPlaces;

/* Trailing decimal zeros of u > 0, at most cap */
static int dec_zeros(u128 u, int cap) {
    int e = 0;
    for (int s = 16; s > 0; s >>= 1) {
        while (e + s <= cap) {
            const uint64_t d = P10U[s];
            if ((uint64_t)u & ((1ULL << s) - 1)) break;
            const u128 q = u / d;
            if (q * d != u) break;
            u = q;
            e += s;
        }
    }
    return e;
}

/* The places for m sampled values lo:hi of a type with D places, for a column of predictor op. Candidates (at most
   10): the places that hold every sampled value, fit when that is less, and every number of places that more than 1
   value in 8 needs. The estimate that chose a double's scale above decides: the lane of ticks (RAW) or of their steps
   (another predictor; the cheaper when it is not chosen yet) plus the exceptions, whose lanes of gaps and rests cost up
   to 64 bytes each whatever they hold (the 32 states of 6.6), here the sample's share of the n rows. The fewest places
   within 0.1% of the smallest: a prediction rounded to them leaves nothing behind their digits, and columns related to
   each other come to the same places. */
static int plan_places(const int64_t *lo, const int64_t *hi, int64_t m, int64_t n, int D, uint8_t op, BlockPlaces *out) {
    const int zcap = D < 38 ? D : 38;
    int32_t need[77] = {0};
    u128 top = 0;
    int64_t valued = 0;
    for (int64_t k = 0; k < m; k++) {
        const i128 v = join128(lo[k], hi[k]);
        const u128 u = v < 0 ? 0 - (u128)v : (u128)v;
        if (!u) continue; /* 0 has every number of places */
        if (u > top) top = u;
        need[D - dec_zeros(u, zcap)]++;
        valued++;
    }
    int fit = D;
    while (fit > D - zcap && top / p10_128(D - fit) > (u128)(INT64_MAX / 2)) fit--;
    int most = D; /* the most places a sampled value needs */
    while (most > D - zcap && !need[most]) most--;
    int cand[10] = {0}, nc = 0;
    for (int p = most; p >= D - zcap; p--)
        if (p == most || p == fit || need[p] * 8 > valued) cand[nc++] = p;
    out->p = (uint8_t)cand[0];
    out->fit = (uint8_t)fit;
    if (nc == 1) return 0;
    int64_t *t = (int64_t *)malloc(sizeof(int64_t) * 3 * (size_t)m);
    uint32_t *cls = (uint32_t *)calloc(MAX_ECLS, sizeof(uint32_t));
    uint16_t *used = (uint16_t *)malloc(MAX_ECLS * sizeof(uint16_t));
    HistHT ht = {0};
    int rc = -1;
    if (t && cls && used && hht_reserve(&ht, m) == 0) {
        int64_t *rest = t + m, *tmp = t + 2 * m;
        double bits[10], best = 0.0;
        for (int c = 0; c < nc; c++) {
            const int z = D - cand[c];
            int64_t ex = 0;
            double far = 0.0; /* the high words of rests beyond int64 */
            dec_ticks(lo, hi, m, z, t);
            for (int64_t k = 0; k < m; k++) {
                const i128 r = (i128)((u128)join128(lo[k], hi[k]) - (u128)t[k] * p10_128(z)); /* may wrap, as in 4.7 */
                if (r) rest[ex++] = (int64_t)r;
                if (r != (int64_t)r) far += 2.0 + bitlen64(zz((int64_t)(r >> 64)));
            }
            bits[c] = plan_lane_bits_dec(&ht, t, m, tmp, cls, used, op == AURA_OP_RAW, op != AURA_OP_RAW) +
                       score_lane(&ht, rest, ex, 1, cls, used) + far +
                       (double)ex * (2.0 + (ex ? log2((double)m / (double)ex) : 0.0)) +
                       32.0 * (double)(ex < 32 ? ex : 32) * (double)m / (double)n;
            if (c == 0 || bits[c] < best) best = bits[c];
        }
        while (bits[nc - 1] > 1.001 * best) nc--;
        out->p = (uint8_t)cand[nc - 1];
        rc = 0;
    }
    free(t); free(cls); free(used);
    hht_free(&ht);
    return rc;
}

/* Row q of the at most PLACES_SAMPLE rows of n that the places are chosen on: every row, or four even runs */
static inline int64_t places_row(int64_t q, int64_t n) {
    const int64_t run = PLACES_SAMPLE / 4;
    return n <= PLACES_SAMPLE ? q : q / run * (n - run) / 3 + q % run;
}

/* The places of rows [off, off + n) of a places column (4.7) */
static int plan_block_places(const AuraColumn *sl, const AuraColIn *in, int64_t off, int64_t n, BlockPlaces *out) {
    int64_t lo[PLACES_SAMPLE], hi[PLACES_SAMPLE], m = 0;
    const uint8_t *nl = (in->nulls && (sl->column_flags & AURA_COL_NULLABLE)) ? in->nulls + off : NULL;
    for (int64_t q = 0; in->data && q < n && q < PLACES_SAMPLE; q++) {
        const int64_t k = places_row(q, n);
        if (nl && nl[k]) continue;
        lo[m] = ((const int64_t *)in->data)[off + k];
        hi[m] = in->hi ? in->hi[off + k] : lo[m] >> 63;
        m++;
    }
    return plan_places(lo, hi, m, n, sl->logical.dec_scale, sl->pred_op, out);
}

uint8_t aura_f64_plan_scale(const double *x, const uint8_t *nulls, int64_t n, int64_t *out_exceptions) {
    if (out_exceptions) *out_exceptions = 0;
    if (!x || n <= 0) return 0;
    uint8_t exact = aura_f64_decimal_scale(x, nulls, n);
    if (exact == 0) return 0;
    int64_t cap = n < PLAN_SCALE_SAMPLE ? n : PLAN_SCALE_SAMPLE, m = 0, valid = 0;
    double  *v   = (double *)malloc(sizeof(double) * (size_t)cap);
    int64_t *t   = (int64_t *)malloc(sizeof(int64_t) * (size_t)cap);
    int64_t *tmp = NULL;
    HistHT ht = {0};
    uint8_t best_s = exact;
    double best = 0.0;
    int have = 0;
    int smax = (exact == 255) ? 18 : (int)exact - 1; /* a scale finer than the exact one never helps */
    if (!v || !t) goto done;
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
        if (!tmp) { /* defer HistHT + 512 KiB tmp until at least one scale fits */
            tmp = (int64_t *)malloc(sizeof(int64_t) * (size_t)m);
            if (!tmp || hht_reserve(&ht, m) < 0) goto done;
        }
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

/* The book words (docs/SPEC.md 7.9): the last tie-break of a book's role rule, after the types and the values
   (book_input.c), and the value words of a side column. A convenience that loses to anything stated; general
   words, no provider or dataset spelling. */
static const char *const W_BID[]        = {"bid", "bids", "b", "buy", "buys", NULL};
static const char *const W_ASK[]        = {"ask", "asks", "a", "sell", "sells", "s", "offer", "offers", NULL};
static const char *const W_SIDE[]       = {"side", "bid", "ask", "buy", "sell", NULL};
static const char *const W_ASK_NAME[]   = {"ask", "asks", "sell", "sells", "offer", "offers", NULL};
static const char *const W_BID_NAME[]   = {"bid", "bids", "buy", "buys", NULL};
static const char *const W_BOOK_PRICE[] = {"price", "px", NULL};
static const char *const W_BOOK_QTY[]   = {"qty", "size", "amount", "quantity", "volume", "sz", NULL};
static const char *const W_SNAPSHOT[]   = {"snapshot", NULL};
/* the level columns of a wide snapshot table: the word after (or before) the level number */
static const char *const W_WIDE_PRICE[] = {"price", "px", "p", NULL};
static const char *const W_WIDE_QTY[]   = {"size", "qty", "amount", "quantity", "volume", "vol", "sz", "q", "s", "v", NULL};

/* A column name with a word of the list: 2 when the name is one such word (any case), 1 when one of its words is */
static int name_has_word(const char *name, const char *const *list) {
    char words[8][AURA_MAX_NAME];
    int nw = name_words(name, words);
    if (nw == 1 && word_in(words[0], list) && strlen(words[0]) == strlen(name)) return 2;
    for (int i = 0; i < nw; i++) if (word_in(words[i], list)) return 1;
    return 0;
}

/* AuraColumn.unit_domain of a column whose name must not decide how it is coded */
#define AURA_DOMAIN_NONE 6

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

typedef struct { double proxy; int64_t bytes; uint8_t op, e; uint16_t a, b; int16_t slot; int32_t m; } PlanCand;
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


/* ---- Decode work: one measured table and one rate ----------------------------------------------------
   A candidate is charged the decode work it adds, in instructions per row, at one exchange rate: bits per row that
   one instruction per row of decode work is worth (plan_rate, the planner's one knob between size and decode speed;
   docs/SPEC.md 5.4). The work is the sum of three entries of a measured table:
   - the predictor form's own work (plan_form_ins): a column coded with the form against the same residual lane
     coded as STEP (the same lane, so only the predictor differs), read whole; a form without such a file (FOLLOW,
     FLOAT_EXPR) against the column coded plain (STEP; RAW for a raw float);
   - the context mode (plan_ctx_ins): a STEP column with and without the context (SIGNED_STEP for DT_FLIP4);
   - every reference a read of the column alone decodes (plan_ref_one): a number column (a walk coded by its steps)
     or a dictionary-id or boolean column (a key of 8 values, a flag), read alone.
   Measured on x86-64 with the AVX2 pass (instructions are a property of the code, not of the machine's speed):
   1,000,000-row files written with explicit plans, user-space instruction counter of the reading thread, median of
   5 reads; python/tests/test_decode_cost.py measures every entry again and fails when one is off by more than 25%
   (2 instructions near 0). The residual lane's own decode cost is not charged: it goes with its size, which the
   lane coder prices. Entries in instructions per row. */
static double plan_form_ins(uint8_t op, uint8_t e) {
    switch (op) {
    case AURA_OP_DIFF:        return -1.2; /* a reference added in place of a prefix sum */
    case AURA_OP_DIFF_PREV:   return -1.3;
    case AURA_OP_DELTA_DIFF:  return 1.5;
    case AURA_OP_SIGNED_STEP: return 13.0;
    case AURA_OP_CLAMP_HI: case AURA_OP_CLAMP_LO: return -0.5;
    case AURA_OP_PRODUCT:     return 13.9; /* 13.75 with an exact product, 14.0 with a wide residual */
    case AURA_OP_FLOAT_EXPR:  return 2.1;  /* a * b with a 1% residual, against the column raw */
    case AURA_OP_KEY_STEP:    return 16.6; /* the key's table per row */
    case AURA_OP_KEY_STATE:   return 28.3;
    case AURA_OP_FOLLOW:      return e == FOLLOW_GAPS ? 2.5 : e == FOLLOW_FLAGS ? 9.4 : 0.6; /* 2% exceptions */
    default:                  return 0.0;  /* the own history (RAW, STEP, GRID, FLIP): the baseline */
    }
}
static double plan_ctx_ins(uint8_t cm) {
    switch (cm) {
    case AURA_CTX_ZERO2:       return 2.9;
    case AURA_CTX_SIGN3:       return 3.8;
    case AURA_CTX_DT_FLIP4:    return 6.6;
    case AURA_CTX_DT6:         return 12.2;
    case AURA_CTX_PRICE_PATH5: return 20.9;
    /* not measured (a book's level contexts): the old charge, half a bit per row at the default rate */
    case AURA_CTX_DEPTH8:      return 25.0;
    default:                   return 0.0;
    }
}
#define PLAN_REF_INS       25.3 /* a number reference read for the column alone (a walk coded by its steps) */
#define PLAN_REF_SMALL_INS 10.1 /* a dictionary-id or boolean reference (a key of 8 values 9.8, a flag 10.5) */
static inline double plan_ref_kind(uint8_t kind) {
    return (kind == AURA_KIND_STR || kind == AURA_KIND_BOOL) ? PLAN_REF_SMALL_INS : PLAN_REF_INS;
}
static inline double plan_ref_one(const AuraSchema *s, uint32_t d) {
    return plan_ref_kind(d < s->num_columns ? s->columns[d].phys_kind : AURA_KIND_INT64);
}
/* the references a read of column i alone decodes: the dependency mask dm without i itself */
static double plan_ref_ins(const AuraSchema *s, uint32_t i, const AuraMask *dm) {
    double t = 0.0;
    for (int w = 0; w < (int)(sizeof(dm->w) / sizeof(dm->w[0])); w++)
        for (uint64_t b = dm->w[w]; b; b &= b - 1) {
            uint32_t d = (uint32_t)(w * 64 + __builtin_ctzll(b));
            if (d != i) t += plan_ref_one(s, d);
        }
    return t;
}

double aura_plan_decode_ins(uint8_t pred_op, uint8_t pred_param, uint8_t ctx_mode) {
    if (pred_op == AURA_OP_AUTO) return plan_ref_kind(pred_param);
    return plan_form_ins(pred_op, pred_param) + plan_ctx_ins(ctx_mode);
}

/* The exchange rate (work_rate, internal.h). At its default the planner keeps the relations accepted so far: a bar's
   open from the previous close (10.7 bits per row saved for 24 instructions) and its notional from volume and price
   (10.5 for about 60), the derived ticker's index price from the mark price (0.93 for 26.8). */
static inline double plan_rate(const AuraSchema *s) { return work_rate(s->profile); }

/* The one form the rate disagrees with, which keeps its old charge: FOLLOW's rule form with the gap lane is charged
   no reference. A read of the column alone decodes its reference (27.3 instructions per row against 0.6 for the
   changes form), and the trade files' side columns save 0.36 (t05), 0.18 (t09) and 0.33 (t21) bits per row by it:
   kept at rates up to 0.0066, not at 0.02. A whole read costs it 2.5 instructions per row (its form entry, charged). */
static inline int plan_ref_free(uint8_t op, uint8_t e) { return op == AURA_OP_FOLLOW && e == FOLLOW_GAPS; }

/* The decode work of a candidate in bits over m rows: its form, its context and the references (ref_ins) */
static inline double plan_work_bits(const AuraSchema *s, uint8_t op, uint8_t e, double ref_ins, uint8_t cm, int64_t m) {
    return plan_rate(s) * (double)m * (plan_form_ins(op, e) + plan_ctx_ins(cm) + (plan_ref_free(op, e) ? 0.0 : ref_ins));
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
    g_plan_work.priced++;
    g_plan_work.rows += (uint64_t)(m > 0 ? m : 0);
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

/* ---- Screens: what keeps the search bounded in the number of columns ----------------------------------
   A candidate that involves another column costs a residual over the whole sample and an estimate of it, and the
   number of (column, reference) pairs grows with the square of the columns (the products' triples with the cube).
   So every such candidate is first screened on sketches computed once per column: the column's values on
   PLAN_SKETCH rows spread over the sample and on the row before each. A screen reads two or three sketches (a
   constant number of values per candidate) and prices the candidate's residual there (scr_bits); a column then
   estimates on the whole sample only the PLAN_SCREEN_KEEP candidates whose screen is cheapest, and of those only
   the ones cheaper on the screen than the column on its own: on the whole sample a candidate must beat that by 1%
   and its decode work to be kept. Pairs for a product are tried only with the PLAN_FACTORS columns whose ratio to
   the value is the steadiest over the sketch (one factor of a product leaves the other: a price is steadier than
   the volume it multiplies); a float expression of two columns finds its second column in a value index of 5 rows
   (the expression solved for it, PLAN_FEXPR_NEAR nearest per row), so every pair that passes the expression screen
   (4 of 8 rows within 64 ULP: one of any 5 of those rows) is found. Contexts are ranked on the sketch rows by how
   much they tell about the size of the residual, and the PLAN_CTX_KEEP best are estimated. Everything is chosen by
   values in the stored order: no name, no position in the caller's order.
   Work per column of a table of N columns: N pair screens of a few forms on 64 rows, PLAN_FACTORS * N product pair
   screens of 8 rows, 7 * 5 index lookups per float reference, N * 5 context screens of 64 rows; then a constant
   number of candidates estimated and priced on the sample. */
#define PLAN_SKETCH      64 /* rows of a column's sketch: DEBT(planner-constant), as PLAN_FOLLOW_SCREEN */
#define PLAN_SCREEN_KEEP 16 /* work bound: reference candidates per column estimated on the whole sample */
#define PLAN_FACTORS      6 /* work bound: the factors per column whose pairs are tried as a product */
#define PLAN_FEXPR_NEAR   8 /* work bound: the second columns per row of the value index tried for an expression */
#define PLAN_CTX_KEEP    24 /* work bound: contexts per column estimated on the sample */

typedef struct {
    int64_t z[2 * PLAN_SKETCH]; /* z[2q] = x[row_q - 1], z[2q + 1] = x[row_q] */
    int     dv, dvp, dd;         /* most common decimal digit counts of the values, the rows before, the steps */
    int32_t pk[PLAN_SKETCH];    /* a key column: the last row before row_q with row_q's value, or -1 */
    int32_t pk2[PLAN_SKETCH];   /* and the one before that, or -1 */
    uint64_t cmask[4][8];       /* the sketch rows (bit q) where the context code is c: ZERO2, DT6, SIGN3, PRICE_PATH5 */
    double  zd[2 * PLAN_SKETCH]; /* z as doubles */
    int64_t zs[PLAN_SKETCH];     /* the steps z[2q + 1] - z[2q] */
    uint64_t up, dn;             /* the sketch rows where the column rose, fell */
    double  zsd[PLAN_SKETCH];
    double  lg[8];              /* log10 of |value| on 8 of the rows (NAN where 0 or not finite) */
    double  val8[8];            /* fexpr_value on row8[0..7] (cached once per axis for float_expr screening) */
    double  prev8[8];           /* fexpr_value on row8[0..7] - 1 (NAN when row8[j] == 0) */
    uint8_t lz;                 /* bit j: the value of lg's row j is 0 */
    double  own;                /* screen bits of the column on its own (RAW or STEP) */
    int     ok;
} PlanSketch;

typedef struct { double v; uint32_t col; } PlanIdx;

typedef struct {
    int64_t     row[2][PLAN_SKETCH]; /* the sketch rows of axis 0 and axis 1 */
    int         nq[2];
    int64_t     row8[2][8];          /* the float expression screen's rows (fexpr rows8) */
    int         n8[2];
    PlanSketch *sk;
    PlanIdx    *idx[2][5];           /* number columns by value on row8[0..4], ascending */
    int         nidx[2][5];          /* entries of each row's index (rows leave out NaN columns) */
    int         built[2];            /* the axis's sketches are made (on its first planned column) */
    const AuraSchema *s;
    int64_t *const *sample;
    const uint8_t *is_key;
    int64_t     n[2];
    /* Reusable per-column residual/context caches inside plan_column_unified (eliminates recomputation) */
    int64_t    *rcache;
    uint8_t    *scache;
    uint8_t    *ccache;
    int64_t     cache_stride;
} PlanScreen;

/* k * log2(k) for k = 0..64, written out (the same bits on every machine) */
static const double NLOG2[65] = {
    0.0, 0.0, 2.0, 4.754887502163468, 8.0,
    11.60964047443681, 15.509775004326936, 19.651484454403228, 24.0, 28.52932501298081,
    33.219280948873624, 38.05374780501027, 43.01955000865387, 48.105716335834195, 53.302968908806456,
    58.60335893412778, 64.0, 69.48686830125577, 75.05865002596161, 80.71062275542812,
    86.43856189774725, 92.23866587835397, 98.10749561002054, 104.0419249893113, 110.03910001730775,
    116.09640474436812, 122.21143267166839, 128.38196255841365, 134.6059378176129, 140.88144885869957,
    147.20671786825557, 153.58008562199313, 160.0, 166.46500593882897, 172.97373660251154,
    179.5249055930738, 186.11730005192322, 192.74977452827116, 199.42124551085624, 206.1306865356277,
    212.8771237954945, 219.65963218934144, 226.47733175670794, 233.3293844521902, 240.21499122004107,
    247.13338933483536, 254.0838499786226, 261.06567602884894, 268.0782000346155, 275.1207823616452,
    282.1928094887362, 289.29369244054624, 296.42286534333675, 303.57978409184955, 310.7639251168273,
    317.9747842438563, 325.2118756352258, 332.47473080739024, 339.76289771739914, 347.07593991234864,
    354.41343573651113, 361.7749775913361, 369.16017124398627, 376.56863518049477, 384.0,
};

/* Bits of r[0..nq) as the lane coder codes them (score_residuals on few rows): a value seen more than twice is a
   symbol of its own (two values are tried: those of the first and the middle row), the others are coded by their
   bit length and the bits below the top one; the entropy of those classes plus the raw bits */
static double scr_bits_lim(const int64_t *r, int nq, double limit);
static double scr_bits(const int64_t *r, int nq) { return scr_bits_lim(r, nq, INFINITY); }


/* The lane coder's escape class of a value (cde_class: bit length, sign, the two bits below the top one) and the
   number of raw bits below those */
static inline int scr_class(int64_t v, int *nb) {
    uint64_t u = uabs64(v);
    int bl = bitlen64(u), sh = bl >= 3 ? bl - 3 : 0;
    *nb = sh;
    int mant = bl == 2 ? (int)(u & 1) : bl >= 3 ? (int)((u >> sh) & 3) : 0;
    return bl | (v < 0 ? 128 : 0) | (mant << 8);
}

/* scr_bits, or as soon as a lower bound of it (the raw bits of the rows that are not one of the two values tried as
   symbols) reaches limit, that bound taken to all rows (at least limit: a rank only): an exact early end, a result
   below limit is scr_bits */
static double scr_bits_lim(const int64_t *r, int nq, double limit) {
    int64_t s1 = r[0], s2 = r[nq / 2];
    int raw = 0, n1 = 0, n2 = 0;
    int64_t ilim = limit < 1e9 ? (int64_t)ceil(limit) : INT64_MAX; /* raw is a whole number of bits */
    g_plan_work.screened++;
    for (int q = 0; q < nq; q++) {
        int e1 = r[q] == s1, e2 = r[q] == s2, bl = bitlen64(uabs64(r[q]));
        n1 += e1;
        n2 += e2;
        raw += (e1 | e2) ? 0 : (bl > 3 ? bl - 3 : 0);
        if (raw >= ilim) return (double)raw * nq / (q + 1);
    }
    int u1 = n1 > 2, u2 = n2 > 2 && s2 != s1;
    uint8_t cnt[1024];
    uint64_t seen[16] = {0};
    uint16_t used[PLAN_SKETCH];
    int nu = 0;
    raw = 0;
    for (int q = 0; q < nq; q++) {
        if ((u1 && r[q] == s1) || (u2 && r[q] == s2)) continue;
        int nb, c = scr_class(r[q], &nb);
        raw += nb;
        if (!(seen[c >> 6] >> (c & 63) & 1)) { seen[c >> 6] |= 1ULL << (c & 63); used[nu++] = (uint16_t)c; cnt[c] = 0; }
        cnt[c]++;
    }
    double h = NLOG2[nq] - (u1 ? NLOG2[n1] : 0.0) - (u2 ? NLOG2[n2] : 0.0);
    for (int u = 0; u < nu; u++) h -= NLOG2[cnt[used[u]]];
    return h + raw;
}

static inline uint8_t scr_digits(int64_t v) { return v ? (uint8_t)dec_digits(uabs64(v)) : 0; }

/* choose_ref_shift on the screen: targets y, predictions p at shift 0 (every ps-th value; pd, yd as doubles); kx, kp
   the most common decimal digit counts of the two (0 when all are 0). The candidates are the digit gap +-1, kept where the shifted prediction lands within 1/16
   on 3 rows of 4 (tested with an early end), then the cheapest of those and 0 by the summed bit lengths. */
static int scr_shift(const int64_t *y, const int64_t *p, const double *yd, const double *pd, int ps, int kx, int kp, int nq) {
    int gap = kx - kp;
    if (!kx || !kp || gap == 0) return 0;
    int cand[4] = {0}, nc = 1, fail_max = nq - (3 * nq + 3) / 4;
    for (int dk = -1; dk <= 1; dk++) {
        int k = gap + dk, fails = 0;
        if (k == 0 || k < -AURA_MAX_REF_SHIFT || k > AURA_MAX_REF_SHIFT) continue;
        double pw = k > 0 ? P10D[k] : 1.0 / P10D[-k]; /* the screen's near test in doubles */
        for (int q = 0; q < nq && fails <= fail_max; q++) fails += !(fabs(yd[q] - pd[q * ps] * pw) * 16.0 <= fabs(yd[q]));
        if (fails <= fail_max) cand[nc++] = k;
    }
    if (nc == 1) return 0;
    int best = 0;
    uint64_t best_cost = UINT64_MAX;
    for (int c = 0; c < nc; c++) {
        uint64_t cost = 0;
        for (int q = 0; q < nq; q++) cost += (uint64_t)bitlen64(uabs64(wdiff(y[q], scale10(p[q * ps], cand[c])))) + 1;
        if (cost < best_cost) { best_cost = cost; best = cand[c]; }
    }
    return best;
}

/* the most common of n digit counts (0 counts only when all are 0) */
static int scr_digit_mode(const uint8_t *d, int n, int stride) {
    int h[21] = {0}, best = 0;
    for (int q = 0; q < n; q++) h[d[q * stride] < 21 ? d[q * stride] : 20]++;
    for (int c = 1; c < 21; c++) if (h[c] && (!best || h[c] > h[best])) best = c;
    return best;
}

static int plan_idx_cmp(const void *p, const void *q) {
    const PlanIdx *a = (const PlanIdx *)p, *b = (const PlanIdx *)q;
    if (a->v != b->v) return a->v < b->v ? -1 : 1;
    return (a->col > b->col) - (a->col < b->col);
}

static int scr_num(const AuraColumn *c) { return c->phys_kind == AURA_KIND_INT64 || c->phys_kind == AURA_KIND_FLOAT64; }

static void plan_screen_free(PlanScreen *ps) {
    free(ps->sk);
    free(ps->rcache);
    free(ps->scache);
    free(ps->ccache);
    for (int ax = 0; ax < 2; ax++) for (int j = 0; j < 5; j++) free(ps->idx[ax][j]);
    memset(ps, 0, sizeof(*ps));
}

/* The sketch rows of both axes, spread over the sample as the follow screen spreads them (a window's first row is
   not taken: the row before it is in another window), and the expression screen's rows. The sketches themselves are
   made per axis when its first column is planned (plan_screen_axis). */
static int plan_screen_init(const AuraSchema *s, int64_t *const *sample, const uint8_t *is_key, int64_t mp, int64_t mc,
                            int64_t win_p, PlanScreen *ps) {
    memset(ps, 0, sizeof(*ps));
    ps->s = s; ps->sample = sample; ps->is_key = is_key; ps->n[0] = mp; ps->n[1] = mc;
    ps->sk = (PlanSketch *)calloc(s->num_columns ? s->num_columns : 1, sizeof(PlanSketch));
    if (!ps->sk) return -1;
    for (int ax = 0; ax < 2; ax++) {
        int64_t n = ax ? mc : mp, win = ax ? 0 : win_p;
        int nq = 0;
        for (int q = 0; q < PLAN_SKETCH && n >= 2; q++) {
            int64_t k = 1 + (int64_t)q * (n - 1) / PLAN_SKETCH;
            if (win > 0 && k % win == 0 && k + 1 < n) k++;
            if (nq == 0 || ps->row[ax][nq - 1] < k) ps->row[ax][nq++] = k;
        }
        ps->nq[ax] = nq;
        int n8 = 0;
        for (int j = 0; j < 8 && n > 1; j++) { /* as the expression screen in plan_column_unified */
            int64_t rpos = 1 + (int64_t)j * (n - 1) / 8;
            if (win > 0 && (rpos % win) == 0 && rpos + 1 < n) rpos++;
            ps->row8[ax][n8++] = rpos;
        }
        ps->n8[ax] = n8;
    }
    return 0;
}

#define PLAN_PATH_BACK 256 /* work bound: rows looked back for a column's last move (the PRICE_PATH5 code) */

/* The sketches of the columns of one axis and its value index. Work: PLAN_SKETCH values per column (and up to
   PLAN_PATH_BACK rows before each for the context path), one pass over the sample per key column (the rows of each
   key value before the sketch rows), and a sort of the number columns per index row. */
static int plan_screen_axis(PlanScreen *ps, int ax) {
    if (ps->built[ax]) return 0;
    ps->built[ax] = 1;
    const AuraSchema *s = ps->s;
    uint32_t nc = s->num_columns;
    int nq = ps->nq[ax];
    int64_t n = ps->n[ax];
    HistHT ht = {0};
    int have_key = 0;
    for (uint32_t c = 0; c < nc; c++) have_key |= (s->columns[c].axis ? 1 : 0) == ax && ps->is_key[c] && ps->sample[c];
    if (have_key && hht_reserve(&ht, n + 8) < 0) return -1;
    for (uint32_t c = 0; c < nc; c++) {
        const AuraColumn *sl = &s->columns[c];
        const int64_t *x = ps->sample[c];
        PlanSketch *k = &ps->sk[c];
        if ((sl->axis ? 1 : 0) != ax || !x || nq < 1 || sl->phys_kind == AURA_KIND_BYTES16) continue;
        k->ok = 1;
        for (int q = 0; q < nq; q++) { k->z[2 * q] = x[ps->row[ax][q] - 1]; k->z[2 * q + 1] = x[ps->row[ax][q]]; }
        uint8_t dg[2 * PLAN_SKETCH], ds[PLAN_SKETCH];
        for (int q = 0; q < 2 * nq; q++) { dg[q] = scr_digits(k->z[q]); k->zd[q] = (double)k->z[q]; }
        for (int q = 0; q < nq; q++) {
            int64_t c1 = k->z[2 * q + 1], c0 = k->z[2 * q];
            ds[q] = scr_digits(wdiff(c1, c0));
            k->zs[q] = wdiff(c1, c0);
            k->up |= (uint64_t)(c1 > c0) << q;
            k->dn |= (uint64_t)(c1 < c0) << q;
            k->zsd[q] = (double)k->zs[q];
            k->cmask[0][c1 != c0] |= 1ULL << q;
            k->cmask[1][dt_class(wdiff(c1, c0)) & 7] |= 1ULL << q;
            k->cmask[2][c1 < 0 ? 0 : (c1 == 0 ? 1 : 2)] |= 1ULL << q;
            /* PRICE_PATH5 (td_step): the direction of the last move at or before the row, 4 when none is seen */
            int64_t t = ps->row[ax][q], stop = t > PLAN_PATH_BACK ? t - PLAN_PATH_BACK : 0;
            int code = 4;
            for (int64_t u = t; u > stop && code == 4; u--)
                if (x[u] != x[u - 1]) code = (x[u] < x[u - 1] ? 2 : 0) + (u < t);
            k->cmask[3][code] |= 1ULL << q;
        }
        k->dv = scr_digit_mode(dg + 1, nq, 2);
        k->dvp = scr_digit_mode(dg, nq, 2);
        k->dd = scr_digit_mode(ds, nq, 1);
        int64_t r[PLAN_SKETCH];
        for (int q = 0; q < nq; q++) r[q] = k->z[2 * q + 1];
        k->own = scr_bits(r, nq);
        for (int q = 0; q < nq; q++) r[q] = wdiff(k->z[2 * q + 1], k->z[2 * q]);
        double st = scr_bits(r, nq);
        if (st < k->own) k->own = st;
        for (int j = 0; j < 8; j++) {
            double v = scr_num(sl) ? fexpr_value(sl, k->z[2 * ((2 * j + 1) * nq / 16) + 1]) : 0.0;
            k->lg[j] = (v != 0.0 && isfinite(v)) ? log10(fabs(v)) : NAN;
            if (v == 0.0) k->lz |= (uint8_t)(1u << j);
        }
        if (ps->is_key[c]) {
            hht_clear(&ht);
            for (int64_t t = 0, q = 0; t < n && q < nq; t++) {
                HistEnt *e = hht_insert(&ht, (uint64_t)x[t]);
                if (!e) { hht_free(&ht); return -1; }
                if (t == ps->row[ax][q]) {
                    k->pk[q] = e->cnt ? (int32_t)e->cnt - 1 : -1;
                    k->pk2[q] = e->cnt && e->sym ? (int32_t)e->sym - 1 : -1;
                    q++;
                }
                e->sym = e->cnt;
                e->cnt = (uint32_t)t + 1;
            }
            hht_clear(&ht);
        }
    }
    hht_free(&ht);
    for (uint32_t c = 0; c < nc; c++) {
        const AuraColumn *sl = &s->columns[c];
        if (!ps->sample[c] || (sl->axis ? 1 : 0) != ax || !scr_num(sl)) continue;
        PlanSketch *k = &ps->sk[c];
        for (int j = 0; j < ps->n8[ax]; j++) {
            const int64_t rpos = ps->row8[ax][j];
            k->val8[j]  = fexpr_value(sl, ps->sample[c][rpos]);
            k->prev8[j] = rpos ? fexpr_value(sl, ps->sample[c][rpos - 1]) : NAN;
        }
    }
    for (int j = 0; j < 5 && j < ps->n8[ax]; j++) {
        PlanIdx *ix = (PlanIdx *)malloc(sizeof(PlanIdx) * (nc ? nc : 1));
        if (!ix) return -1;
        int m = 0;
        for (uint32_t c = 0; c < nc; c++) {
            const AuraColumn *sl = &s->columns[c];
            if (!ps->sample[c] || (sl->axis ? 1 : 0) != ax || !scr_num(sl)) continue;
            double v = ps->sk[c].val8[j];
            if (v != v) continue;
            ix[m].v = v; ix[m].col = c; m++;
        }
        qsort(ix, (size_t)m, sizeof(PlanIdx), plan_idx_cmp);
        ps->idx[ax][j] = ix;
        ps->nidx[ax][j] = m;
    }
    return 0;
}

/* The second column b of a two-column expression e with x and a known: f_e(a, b) = x solved for b, and how far b
   may lie from that when f_e(a, b) is within 64 ULP of x (wide: the index only proposes, the screen decides) */
static int fexpr_solve(int e, double x, double a, int f32, double *b, double *w) {
    double v;
    switch (e) {
    case 4:  v = x - a; break;
    case 5:  v = a - x; break;
    case 6:  v = 2.0 * x - a; break;
    case 8:  v = a / x; break;
    case 9:  v = x * a; break;
    case 10: v = a / x - a; break;
    case 11: v = a * (1.0 - x) / (1.0 + x); break;
    default: return 0;
    }
    if (!isfinite(v)) return 0;
    double tol = f32 ? 1.0 / 256 : 1.0 / (1 << 24);
    double mag = fabs(v) + ((e == 8 || e == 9) ? 0.0 : fabs(a) + fabs(x));
    if (e == 11 && a != 0.0) mag += (fabs(a) + fabs(v)) * (fabs(a) + fabs(v)) / fabs(a);
    *b = v;
    *w = tol * mag;
    return 1;
}

typedef struct { double score; uint8_t op, e; uint16_t a, b; } ScrCand;

static int scr_cmp(const void *p, const void *q) {
    const ScrCand *a = (const ScrCand *)p, *b = (const ScrCand *)q;
    if (a->score != b->score) return a->score < b->score ? -1 : 1;
    if (a->op != b->op) return (int)a->op - (int)b->op;
    if (a->a != b->a) return (int)a->a - (int)b->a;
    if (a->b != b->b) return (int)a->b - (int)b->b;
    return (int)a->e - (int)b->e;
}

typedef struct { ScrCand *c; int64_t n, cap; } ScrPool;

static int scr_push(ScrPool *p, double score, uint8_t op, uint16_t a, uint16_t b, uint8_t e) {
    if (p->n == p->cap) {
        int64_t nc = p->cap ? 2 * p->cap : 64;
        ScrCand *q = (ScrCand *)realloc(p->c, sizeof(ScrCand) * (size_t)nc);
        if (!q) return -1;
        p->c = q; p->cap = nc;
    }
    ScrCand *c = &p->c[p->n++];
    c->score = score; c->op = op; c->e = e; c->a = a; c->b = b;
    return 0;
}

/* The columns whose ratio to x (log10 of |x / a| on the sketch's 8 rows) varies least: the factor candidates of a
   product, PLAN_FACTORS at most, ascending by that spread (ties by column). ok(a) says which columns qualify. */
static int scr_factors(const PlanScreen *scr, uint32_t i, uint32_t lim, int (*ok)(const AuraSchema *, uint32_t, uint32_t),
                       const AuraSchema *s, uint16_t *out) {
    const double *lx = scr->sk[i].lg;
    struct { double sp; uint16_t a; } top[PLAN_FACTORS];
    int nt = 0;
    for (uint32_t a = 0; a < lim; a++) {
        if (a == i || !scr->sk[a].ok || !ok(s, i, a)) continue;
        const double *la = scr->sk[a].lg;
        double lo = INFINITY, hi = -INFINITY;
        int rows = 0;
        for (int j = 0; j < 8; j++) {
            double d = lx[j] - la[j];
            if (d != d) continue;
            rows++;
            if (d < lo) lo = d;
            if (d > hi) hi = d;
        }
        if (rows < 4) continue;
        double sp = hi - lo;
        g_plan_work.screened++;
        int pos = nt < PLAN_FACTORS ? nt++ : PLAN_FACTORS;
        if (pos == PLAN_FACTORS) { if (!(sp < top[PLAN_FACTORS - 1].sp)) continue; pos = PLAN_FACTORS - 1; }
        while (pos > 0 && sp < top[pos - 1].sp) { top[pos] = top[pos - 1]; pos--; }
        top[pos].sp = sp; top[pos].a = (uint16_t)a;
    }
    for (int t = 0; t < nt; t++) out[t] = top[t].a;
    return nt;
}

/* Rows of the sketch's 8 where x is within 1/16 of a * b times one power of ten (decades) or of a * b itself,
   by the logs (a row of 0 holds where x and a factor are 0): the cheap test before a product's screen */
static int scr_prod_rows(const PlanSketch *kx, const PlanSketch *ka, const PlanSketch *kb, int decades) {
    const double RND = 6755399441055744.0; /* 1.5 * 2^52: (d + RND) - RND rounds d to an integer */
    int kk[8], nk = 0, zero = 0;
    for (int j = 0; j < 8; j++) {
        if ((kx->lz >> j) & 1) { zero += ((ka->lz | kb->lz) >> j) & 1; continue; }
        double d = kx->lg[j] - ka->lg[j] - kb->lg[j];
        if (!(fabs(d) < 64.0)) continue; /* NAN (a 0) or no product of these */
        double c = decades ? (d + RND) - RND : 0.0;
        if (fabs(d - c) <= 0.03) kk[nk++] = (int)c; /* log10(17/16) = 0.026, and a margin */
    }
    int best = 0;
    for (int u = 0; u < nk; u++) {
        int m = 0;
        for (int v = 0; v < nk; v++) m += kk[v] == kk[u];
        if (m > best) best = m;
    }
    g_plan_work.screened++;
    return best + zero;
}

/* A product within 1/16 is tried only for a value that varies by more than that over the sample (log10 |x| on the 8
   rows spans more than log10(17/16), or the value is 0 on some of them): a steadier value is coded cheaper by its
   own steps than by a residual of up to 1/16 of itself */
static int scr_varies(const PlanSketch *kx) {
    double lo = INFINITY, hi = -INFINITY;
    for (int j = 0; j < 8; j++) {
        double v = kx->lg[j];
        if (v != v) continue;
        if (v < lo) lo = v;
        if (v > hi) hi = v;
    }
    return kx->lz || hi - lo > 0.0263;
}

/* a reference of the column planner: earlier, sampled, sketched, on the axis, not 16-byte */
static inline int scr_ref_ok(const AuraSchema *s, uint32_t i, uint32_t a) {
    return a < i && s->columns[a].axis == s->columns[i].axis && s->columns[a].phys_kind != AURA_KIND_BYTES16;
}
static int scr_prod_ok(const AuraSchema *s, uint32_t i, uint32_t a) {
    return scr_ref_ok(s, i, a) && s->columns[a].scale != 255 && s->columns[a].phys_kind != AURA_KIND_STR;
}
static int scr_fx_ok(const AuraSchema *s, uint32_t i, uint32_t a) { return scr_ref_ok(s, i, a) && scr_num(&s->columns[a]); }

typedef struct { uint16_t a, b; uint8_t e; } FxHit;
static int fx_hit_cmp(const void *p, const void *q) {
    const FxHit *x = (const FxHit *)p, *y = (const FxHit *)q;
    int xa = x->a, ya = y->a, xb = x->b == AURA_NO_COLUMN ? -1 : x->b, yb = y->b == AURA_NO_COLUMN ? -1 : y->b;
    if (xa != ya) return xa - ya;
    if (xb != yb) return xb - yb;
    return (int)x->e - (int)y->e;
}

typedef struct PlanScale PlanScale;
static _Thread_local PlanScale *g_plan_scale;
/* the best keyed candidate of the column on the screen, whatever its bits (the second stage's keyed alternative) */
typedef struct { double score; uint8_t op; uint16_t a; } ScrKey;
static _Thread_local ScrKey g_scr_key;
static void scr_key_note(uint8_t op, uint16_t a, const int64_t *rr, int nq) {
    double sc = scr_bits(rr, nq);
    if (g_scr_key.a == AURA_NO_COLUMN || sc < g_scr_key.score) { g_scr_key.score = sc; g_scr_key.op = op; g_scr_key.a = a; }
}

/* The candidates of column i that read other columns, each with its screen bits: DIFF, DIFF_PREV, DELTA_DIFF,
   SIGNED_STEP, KEY_STEP, KEY_STATE per reference; CLAMP_HI / CLAMP_LO over the PLAN_REFS references whose DIFF screens best;
   PRODUCT and FLOAT_EXPR pairs that pass their screens (as before: within 1/16 on 3 rows of 4 of the first rows for
   PRODUCT, within 64 ULP on 4 of the 8 expression rows, or 1/16 for a*b), found as the screen comment says. */
static int plan_screen_refs(const AuraSchema *s, uint32_t i, int64_t n, int64_t *const *sample, const uint8_t *is_flag,
                            const uint8_t *is_key, const PlanScreen *scr, double own, ScrPool *pool) {
    const AuraColumn *sl = &s->columns[i];
    int ax = sl->axis ? 1 : 0, nq = scr->nq[ax];
    const PlanSketch *ki = &scr->sk[i];
    if (!ki->ok) return 0;
    const int64_t *zi = ki->z, *x = sample[i];
    int64_t y[PLAN_SKETCH], dy[PLAN_SKETCH], p[PLAN_SKETCH], rr[PLAN_SKETCH];
    double yd[PLAN_SKETCH], dyd[PLAN_SKETCH], pd[PLAN_SKETCH];
    for (int q = 0; q < nq; q++) { y[q] = zi[2 * q + 1]; dy[q] = ki->zs[q]; yd[q] = ki->zd[2 * q + 1]; dyd[q] = ki->zsd[q]; }
    struct { double sc; uint16_t a; } top[PLAN_REFS];
    int ntop = 0;
    /* a candidate is kept only below the column's own bits (own) less its decode charge, one dependency at the least */
    double lim = own - plan_work_bits(s, AURA_OP_DIFF_PREV, 0, PLAN_REF_SMALL_INS, 0, nq);
#define SCR_OK(A) (scr_ref_ok(s, i, (A)) && sample[(A)] && scr->sk[(A)].ok)
#define SCR_PUSH(SC, OP, A, B, E) do { if (scr_push(pool, (SC), (OP), (uint16_t)(A), (uint16_t)(B), (uint8_t)(E)) < 0) return -1; } while (0)
#define SCR_TRY(OP, A, B, E) do { double sc_ = scr_bits_lim(rr, nq, lim); if (sc_ < lim) SCR_PUSH(sc_, OP, A, B, E); } while (0)
    for (uint32_t a = 0; a < i; a++) {
        if (!SCR_OK(a)) continue;
        const int64_t *za = scr->sk[a].z;
        const AuraColumn *sa = &s->columns[a];
        if (sl->phys_kind == AURA_KIND_STR || sa->phys_kind != AURA_KIND_STR) {
            const PlanSketch *ka = &scr->sk[a];
            int k = scr_shift(y, za + 1, yd, ka->zd + 1, 2, ki->dv, ka->dv, nq);
            if (k) for (int q = 0; q < nq; q++) rr[q] = wdiff(y[q], scale10(za[2 * q + 1], k));
            else for (int q = 0; q < nq; q++) rr[q] = wdiff(y[q], za[2 * q + 1]);
            double sd = scr_bits_lim(rr, nq, lim); /* also ranks the CLAMP references */
            if (sd < lim) SCR_PUSH(sd, AURA_OP_DIFF, a, AURA_NO_COLUMN, 0);
            if (ntop < PLAN_REFS || sd < top[PLAN_REFS - 1].sc) {
                int pos = ntop < PLAN_REFS ? ntop++ : PLAN_REFS - 1;
                while (pos > 0 && sd < top[pos - 1].sc) { top[pos] = top[pos - 1]; pos--; }
                top[pos].sc = sd; top[pos].a = (uint16_t)a;
            }
            k = scr_shift(y, za, yd, ka->zd, 2, ki->dv, ka->dvp, nq);
            if (k) for (int q = 0; q < nq; q++) rr[q] = wdiff(y[q], scale10(za[2 * q], k));
            else for (int q = 0; q < nq; q++) rr[q] = wdiff(y[q], za[2 * q]);
            SCR_TRY(AURA_OP_DIFF_PREV, a, AURA_NO_COLUMN, 0);
            /* DELTA_DIFF codes the steps of x from those of a: only where the two move the same way more often than not
               (steps that do not go together leave a residual wider than x's own steps) */
            int agree = __builtin_popcountll((ki->up & ka->up) | (ki->dn & ka->dn));
            int disagree = __builtin_popcountll((ki->up & ka->dn) | (ki->dn & ka->up));
            if (sa->phys_kind != AURA_KIND_BOOL && agree > disagree) {
                k = scr_shift(dy, ka->zs, dyd, ka->zsd, 1, ki->dd, ka->dd, nq);
                if (k) for (int q = 0; q < nq; q++) rr[q] = wdiff(dy[q], wdiff(scale10(za[2 * q + 1], k), scale10(za[2 * q], k)));
                else for (int q = 0; q < nq; q++) rr[q] = wdiff(dy[q], ka->zs[q]);
                SCR_TRY(AURA_OP_DELTA_DIFF, a, AURA_NO_COLUMN, 0);
            }
        }
        if (is_flag[a]) {
            for (int q = 0; q < nq; q++) rr[q] = za[2 * q + 1] ? (int64_t)(0ULL - (uint64_t)dy[q]) : dy[q];
            SCR_TRY(AURA_OP_SIGNED_STEP, a, AURA_NO_COLUMN, 0);
        }
        if (is_key[a]) {
            /* every keyed candidate is screened: a key repeats more in a block than on the sketch, so the second stage
               gets the best of them whatever the screen said (g_scr_key) */
            const int32_t *pk = scr->sk[a].pk;
            for (int q = 0; q < nq; q++) {
                int64_t t = scr->row[ax][q];
                rr[q] = wdiff(x[t], pk[q] >= 0 ? x[pk[q]] : x[t - 1]);
            }
            SCR_TRY(AURA_OP_KEY_STEP, a, AURA_NO_COLUMN, 0);
            if (g_plan_scale) scr_key_note(AURA_OP_KEY_STEP, (uint16_t)a, rr, nq);
            /* KEY_STATE: the rows its codes cover (a 0, the key's last value, the one before) as zeros */
            const int32_t *pk2 = scr->sk[a].pk2;
            for (int q = 0; q < nq; q++) {
                int64_t t = scr->row[ax][q], cur = pk[q] >= 0 ? x[pk[q]] : x[t - 1];
                int64_t prv = pk2[q] >= 0 ? x[pk2[q]] : 0;
                rr[q] = (x[t] == 0 || x[t] == cur || (prv != 0 && x[t] == prv)) ? 0 : wdiff(x[t], cur);
            }
            SCR_TRY(AURA_OP_KEY_STATE, a, AURA_NO_COLUMN, 0);
            if (g_plan_scale) scr_key_note(AURA_OP_KEY_STATE, (uint16_t)a, rr, nq);
        }
    }
    for (int u = 0; u < ntop; u++)
        for (int v = u + 1; v < ntop; v++) {
            uint16_t a = top[u].a < top[v].a ? top[u].a : top[v].a, b = top[u].a < top[v].a ? top[v].a : top[u].a;
            const int64_t *za = scr->sk[a].z, *zb = scr->sk[b].z;
            for (int lo = 0; lo < 2; lo++) {
                for (int q = 0; q < nq; q++) {
                    int64_t va = za[2 * q + 1], vb = zb[2 * q + 1];
                    p[q] = (lo ? va < vb : va > vb) ? va : vb;
                    pd[q] = (double)p[q];
                }
                int k = scr_shift(y, p, yd, pd, 1, ki->dv, scr->sk[a].dv, nq);
                for (int q = 0; q < nq; q++) rr[q] = lo ? wdiff(scale10(p[q], k), y[q]) : wdiff(y[q], scale10(p[q], k));
                SCR_TRY(lo ? AURA_OP_CLAMP_LO : AURA_OP_CLAMP_HI, a, b, 0);
            }
        }
    if (sl->scale != 255) {
        /* products: a factor of the PLAN_FACTORS steadiest ratios with any other column (the screen of before) */
        uint16_t fac[PLAN_FACTORS];
        int nf = scr_varies(ki) ? scr_factors(scr, i, i, scr_prod_ok, s, fac) : 0;
        uint8_t isf[AURA_MAX_COLUMNS];
        memset(isf, 0, i);
        for (int t = 0; t < nf; t++) isf[fac[t]] = 1;
        int64_t ns = n < PLAN_SCREEN ? n : PLAN_SCREEN;
        int64_t ns_quick = (i >= 16 && ns > 8) ? 8 : ns;
        for (int t = 0; t < nf; t++)
            for (uint32_t o = 0; o < i; o++) {
                if (!SCR_OK(o) || !scr_prod_ok(s, i, o) || (isf[o] && o < fac[t])) continue;
                uint32_t a = fac[t] < o ? fac[t] : o, b = fac[t] < o ? o : fac[t];
                int shift = (int)s->columns[a].scale + (int)s->columns[b].scale - (int)sl->scale;
                if (shift < -18 || shift > 18) continue;
                if (scr_prod_rows(ki, &scr->sk[a], &scr->sk[b], 1) < 4) continue;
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
                if (near * 4 < ns * 3) continue;
                const int64_t *za = scr->sk[a].z, *zb = scr->sk[b].z;
                for (int q = 0; q < nq; q++) rr[q] = wdiff(y[q], eval_product_pred(za[2 * q + 1], zb[2 * q + 1], shift - ks));
                SCR_TRY(AURA_OP_PRODUCT, a, b, 0);
            }
    }
    if (fexpr_target_ok(sl) && scr->n8[ax] == 8) {
        /* float expressions: of one column, every earlier number column; of two, the second column from the value
           index (a*b: the factor pairs, also within 1/16); screened on the 8 expression rows as before */
        const int64_t *rows8 = scr->row8[ax];
        int64_t x_ord[8];
        for (int j_ = 0; j_ < 8; j_++) x_ord[j_] = fexpr_ord(sl, x[rows8[j_]]);
        const double *xval8 = scr->sk[i].val8;
        FxHit *hit = NULL;
        int64_t nh = 0, hcap = 0;
#define FX_TEST(A, B, E) do { \
            const AuraColumn *sa_ = &s->columns[(A)], *sb_ = (B) != AURA_NO_COLUMN ? &s->columns[(B)] : NULL; \
            const double *av_ = scr->sk[(A)].val8, *ap_ = scr->sk[(A)].prev8; \
            const double *bv_ = sb_ ? scr->sk[(B)].val8 : NULL; \
            int small_ = 0; \
            for (int j_ = 0; j_ < 8; j_++) \
                small_ += uabs64(wdiff(x_ord[j_], fexpr_pred_ord(sl, fexpr_eval((E), av_[j_], ap_[j_], \
                                                                                bv_ ? bv_[j_] : 0.0)))) <= 64; \
            if ((E) == 7 && small_ < 4) small_ = fexpr_near16(sl, sa_, sb_, x, sample[(A)], sample[(B)], rows8); \
            g_plan_work.screened++; \
            if (small_ >= 4) { \
                if (nh == hcap) { \
                    hcap = hcap ? 2 * hcap : 64; \
                    FxHit *h_ = (FxHit *)realloc(hit, sizeof(FxHit) * (size_t)hcap); \
                    if (!h_) { free(hit); return -1; } \
                    hit = h_; \
                } \
                hit[nh].a = (uint16_t)(A); hit[nh].b = (uint16_t)(B); hit[nh].e = (uint8_t)(E); nh++; \
            } \
        } while (0)
        for (uint32_t a = 0; a < i; a++) {
            if (!SCR_OK(a) || !scr_num(&s->columns[a])) continue;
            const double *aval8 = scr->sk[a].val8;
            for (int e = 0; e < 4; e++) FX_TEST(a, AURA_NO_COLUMN, e);
            for (int e = 4; e < FEXPR_KERNELS; e++) {
                if (e == 7) continue;
                FxHit seen[5 * PLAN_FEXPR_NEAR];
                int nseen = 0;
                for (int j = 0; j < 5; j++) {
                    const PlanIdx *ix = scr->idx[ax][j];
                    int m = scr->nidx[ax][j];
                    double bx, w;
                    if (!ix || !fexpr_solve(e, xval8[j], aval8[j], sl->phys_kind == AURA_KIND_INT64, &bx, &w))
                        continue;
                    int lo = 0, hi = m;
                    while (lo < hi) { int mid = (lo + hi) / 2; if (ix[mid].v < bx - w) lo = mid + 1; else hi = mid; }
                    g_plan_work.screened++;
                    for (int t = lo, got = 0; t < m && t < lo + 8 * PLAN_FEXPR_NEAR && ix[t].v <= bx + w &&
                                              got < PLAN_FEXPR_NEAR; t++) {
                        uint32_t b = ix[t].col;
                        if (b >= i || b == a || !SCR_OK(b) || ((e == 4 || e == 6) && b < a)) continue;
                        got++;
                        int dup = 0;
                        for (int u = 0; u < nseen; u++) dup |= seen[u].b == b;
                        if (dup) continue;
                        seen[nseen++].b = (uint16_t)b;
                        FX_TEST(a, b, e);
                    }
                }
            }
        }
        uint16_t fac[PLAN_FACTORS];
        int nf = scr_varies(ki) ? scr_factors(scr, i, i, scr_fx_ok, s, fac) : 0;
        uint8_t isf[AURA_MAX_COLUMNS];
        memset(isf, 0, i);
        for (int t = 0; t < nf; t++) isf[fac[t]] = 1;
        for (int t = 0; t < nf; t++)
            for (uint32_t o = 0; o < i; o++) {
                if (o == fac[t] || !SCR_OK(o) || !scr_num(&s->columns[o]) || (isf[o] && o < fac[t])) continue;
                if (scr_prod_rows(ki, &scr->sk[fac[t]], &scr->sk[o], 0) < 4) continue;
                FX_TEST(fac[t] < o ? fac[t] : o, fac[t] < o ? o : fac[t], 7);
            }
#undef FX_TEST
        /* the order of before (by reference, its pairs, the expression), PLAN_FEXPR_MAX at most */
        if (nh) qsort(hit, (size_t)nh, sizeof(FxHit), fx_hit_cmp);
        for (int64_t h = 0; h < nh && h < PLAN_FEXPR_MAX; h++) {
            const AuraColumn *sa = &s->columns[hit[h].a], *sb = hit[h].b != AURA_NO_COLUMN ? &s->columns[hit[h].b] : NULL;
            const int64_t *za = scr->sk[hit[h].a].z, *zb = sb ? scr->sk[hit[h].b].z : NULL;
            for (int q = 0; q < nq; q++)
                rr[q] = wdiff(fexpr_ord(sl, zi[2 * q + 1]), fexpr_row(sl, hit[h].e, sa, za + 2 * q, sb, zb ? zb + 2 * q : NULL, 1));
            double sc = scr_bits_lim(rr, nq, lim);
            if (sc < lim && scr_push(pool, sc, AURA_OP_FLOAT_EXPR, hit[h].a, hit[h].b, hit[h].e) < 0) { free(hit); return -1; }
        }
        free(hit);
    }
#undef SCR_OK
#undef SCR_PUSH
#undef SCR_TRY
    return 0;
}

/* Where plan_column_unified records what it priced for the column it plans (plan_auto_impl sets it around its own
   calls; the calls that only compare orders leave it NULL) */
static _Thread_local PlanGain *g_plan_gain;

/* ---- The second stage: a short list priced on real blocks --------------------------------------------------------
   The sample (at most 4,096 rows) is the screen; what it cannot see is the scale its decisions apply to. A lane's
   frequency tables and headers are paid once per block, so on 4,096 rows a context's per-class tables weigh 16
   times what they weigh in a 65,536-row block; a keyed predictor (KEY_STEP, KEY_STATE) finds an earlier row of most
   keys in a block and of few in a window of 1,024 rows; and a table whose first block is unlike the rest (an opening
   snapshot, a session's first minutes) is planned for its first block. So a short list per column is priced again
   with the same lane coder on real blocks: the first block and, when the writer holds two or more (the typed writer
   holds PLAN_HOLD_VALUES values before it plans), the last full block it holds, which stands for every held row
   after the first. The list, in this order: the sample's choice; the choice on a second sample laid the same way over
   the later block (plan_column_staged: what the rest proposes when the first block is unlike it); the keyed candidate
   the coder priced cheapest on the sample within the band in which the sample stage prices at all (15% of the
   choice), else the keyed candidate the screen found best (g_scr_key); then, for the chosen predictor, the sample's
   context and the best estimated ones. The plan is the cheapest on the blocks, decode work charged at the writer's
   rate as on the sample; it replaces the sample's choice only when it is cheaper by the planner's 1%, as everywhere,
   and not larger in bytes: the second stage corrects what the sample misjudged about size, it does not trade size
   for decode work the sample stage did not ask for (that trade is made where the rate was applied, on the sample).
   Its work is bounded per column (scale_budget). The prices are independent, so they run on the thread pool; their
   sum is the same whatever the thread count. */
#define PLAN_SCALE_CTX  2 /* work bound: contexts per column priced on the blocks besides the sample's choice */
#define PLAN_SCALE_BAND 1.15 /* the band of the sample stage's own pricing (plan_column_unified: 15% of the best) */

struct PlanScale {
    const AuraSchema *s;
    const AuraColIn  *cols;
    const uint32_t   *cmap;   /* stored column j reads cols[cmap[j]] (the planner reordered the columns), NULL: cols[j] */
    int               nblk;
    int64_t           off[2], len[2];
    double            wt[2];  /* the blocks of len[b] rows that block b stands for */
    int64_t           rows;   /* the rows priced for: sum of wt[b] * len[b] */
    int64_t          *x[2][AURA_MAX_COLUMNS]; /* the blocks' values of a column as the planner's sample has them */
};
/* the column's predictor on a sample of the later block (the same screen and pricing, its own windows), offered to
   the second stage beside the first block's short list: a first block unlike the rest proposes nothing that fits the
   rest */
typedef struct { uint8_t op, e; uint16_t a, b; } PlanAlt;
static _Thread_local const PlanAlt *g_plan_alt;

/* the blocks' values of column c (made once, on the planning thread) */
static int scale_need(PlanScale *ps, uint32_t c) {
    if (c >= ps->s->num_columns) return 0;
    const AuraColumn *sl = &ps->s->columns[c];
    const AuraColIn *in = &ps->cols[ps->cmap ? ps->cmap[c] : c];
    for (int b = 0; b < ps->nblk; b++) {
        if (ps->x[b][c]) continue;
        int64_t *v = (int64_t *)malloc(sizeof(int64_t) * (size_t)(ps->len[b] + 8));
        if (!v) return -1;
        (void)extract_col_i64(sl, in, ps->off[b], ps->len[b], v);
        if ((sl->column_flags & AURA_COL_NULLABLE) && in->nulls) null_fill(v, in->nulls + ps->off[b], ps->len[b], 1);
        ps->x[b][c] = v;
    }
    return 0;
}

static void scale_free(PlanScale *ps) {
    for (int b = 0; b < 2; b++)
        for (uint32_t c = 0; c < AURA_MAX_COLUMNS; c++) free(ps->x[b][c]);
}

/* The second stage's work bound, in lanes per column: the stage prices a candidate on every priced block, and a
   column may spend half a pass over the rows the plan is made for (scale_rows) on it. The writer's own pass codes each
   row of each column once, so the stage adds at most about half of that work (less when the table is longer than
   the rows held), which is what the time a discovered plan may add allows (write time at most 25% longer, the
   encode being at most half of a write's time). A column that cannot price two lanes (its choice and one other)
   keeps the sample's choice: wide tables (2^23 values hold about one block) and tables of less than a block of
   rows. */
static int scale_budget(const PlanScale *ps) {
    int64_t per = 0;
    for (int b = 0; b < ps->nblk; b++) per += ps->len[b];
    return per > 0 ? (int)((ps->rows / 2) / per) : 0;
}

typedef struct {
    uint32_t col;
    uint8_t  op, e;
    uint16_t a, b;
    int      blk;
    const uint8_t *ctx;   /* the block's context codes, NULL: none */
    int      nctx;
    int64_t  bytes;
} ScaleTask;

typedef struct {
    PlanScale *ps;
    ScaleTask *t;
    int64_t    n, next;
    uint64_t   priced, rows; /* summed by the workers */
} ScaleJob;

static void *scale_worker(void *arg) {
    ScaleJob *J = (ScaleJob *)arg;
    PlanScale *ps = J->ps;
    int64_t mx = ps->len[0] > ps->len[1] ? ps->len[0] : ps->len[1];
    int64_t *r = (int64_t *)malloc(sizeof(int64_t) * (size_t)(mx + 8));
    uint8_t *spc = (uint8_t *)malloc((size_t)(mx + 8));
    PlanWork keep = g_plan_work; /* the pool thread's own count is not the planner's: the job sums its own */
    uint64_t priced = 0, rows = 0;
    for (;;) {
        int64_t k = __atomic_fetch_add(&J->next, 1, __ATOMIC_RELAXED);
        if (k >= J->n) break;
        ScaleTask *t = &J->t[k];
        t->bytes = INT64_MAX;
        if (!r || !spc) continue;
        int64_t m = plan_residuals(ps->s, t->col, t->op, t->a, t->b, t->e, ps->x[t->blk], ps->len[t->blk], 0, r, spc);
        t->bytes = plan_lane_bytes(r, spc, t->op == AURA_OP_KEY_STATE ? 3 : 0, m, t->ctx, t->nctx, ps->s->profile);
        priced++;
        rows += (uint64_t)(m > 0 ? m : 0);
    }
    g_plan_work = keep;
    __atomic_fetch_add(&J->priced, priced, __ATOMIC_RELAXED);
    __atomic_fetch_add(&J->rows, rows, __ATOMIC_RELAXED);
    free(r); free(spc);
    return NULL;
}

static int scale_run(PlanScale *ps, ScaleTask *t, int ngroups, double *out);
/* the price of n candidates on the blocks, decode work charged as plan_price_cand charges it on the sample; INFINITY
   where a lane cannot be priced. n <= 8 */
static int scale_price_cands(PlanScale *ps, int n, const uint32_t *col, const uint8_t *op, const uint16_t *a,
                             const uint8_t *e, double *out) {
    ScaleTask tk[8 * 2];
    double sb[8];
    for (int k = 0; k < n; k++) {
        if (scale_need(ps, col[k]) < 0 || scale_need(ps, a[k]) < 0) return -1;
        for (int b = 0; b < ps->nblk; b++)
            tk[k * ps->nblk + b] = (ScaleTask){col[k], op[k], e[k], a[k], AURA_NO_COLUMN, b, NULL, 1, 0};
    }
    scale_run(ps, tk, n, sb);
    for (int k = 0; k < n; k++)
        out[k] = sb[k] < 0 ? INFINITY
               : sb[k] + plan_work_bits(ps->s, op[k], e[k], a[k] != AURA_NO_COLUMN ? plan_ref_one(ps->s, a[k]) : 0.0, 0,
                                        ps->rows) / 8.0;
    return 0;
}

/* price the tasks on the pool; out[k] = the bytes of task group k summed over the blocks with their weights (a task
   group is nblk consecutive tasks); -1 when a lane could not be priced */
static int scale_run(PlanScale *ps, ScaleTask *t, int ngroups, double *out) {
    ScaleJob J = {ps, t, (int64_t)ngroups * ps->nblk, 0, 0, 0};
    run_pool_job(scale_worker, &J, J.n, 0);
    g_plan_work.priced += J.priced;
    g_plan_work.rows += J.rows;
    for (int g = 0; g < ngroups; g++) {
        double v = 0.0;
        for (int b = 0; b < ps->nblk; b++) {
            int64_t by = t[g * ps->nblk + b].bytes;
            if (by == INT64_MAX) { v = -1.0; break; }
            v += ps->wt[b] * (double)by;
        }
        out[g] = v;
    }
    return 0;
}

static int plan_column_unified(AuraSchema *s, uint32_t i, int64_t mp, int64_t mc, int64_t win_p,
                             int64_t *const *sample, int64_t *const *group_counts, int snap_column,
                             const uint8_t *is_flag, const uint8_t *is_key, const uint8_t *few,
                             const AuraMask column_deps[AURA_MAX_COLUMNS], PlanScreen *scr,
                             HistHT *ht, int64_t *r, uint8_t *ctx, int64_t *out_bytes) {
    AuraColumn *sl = &s->columns[i];
    if (out_bytes) *out_bytes = INT64_MAX; /* lane bytes of the choice on the sample, contexts included */
    int64_t n = (sl->axis == 0) ? mp : mc;
    int64_t win_len = (sl->axis == 0) ? win_p : 0;
    int is_bool = sl->phys_kind == AURA_KIND_BOOL;
    if (plan_screen_axis(scr, sl->axis ? 1 : 0) < 0) return AURA_ERR_NOMEM;
    int64_t cap = 16 + PLAN_SCREEN_KEEP; /* own history, the screened, FOLLOW */
    PlanCand *c = (PlanCand *)malloc(sizeof(PlanCand) * (size_t)cap);
    uint8_t *spc = (uint8_t *)malloc((size_t)(n > 0 ? n : 1));
    int64_t *tmp = (int64_t *)malloc(sizeof(int64_t) * (size_t)(n > 0 ? n : 1));
    PlanCand *cc = (PlanCand *)malloc(sizeof(PlanCand) * (PLAN_CTX_KEEP + 1));
    PlanCand *ce = (PlanCand *)malloc(sizeof(PlanCand) * (PLAN_CTX_KEEP + 1)); /* every context estimated (stage 2) */
    int rc = AURA_ERR_NOMEM;
    if (!c || !spc || !tmp || !cc || !ce) goto done;
    int64_t cstride = scr->n[0] > scr->n[1] ? scr->n[0] : scr->n[1];
    if (cstride < n) cstride = n;
    if (cstride > 0 && cstride <= 16384) {
        if (!scr->rcache) {
            scr->rcache = (int64_t *)malloc(sizeof(int64_t) * (size_t)cap * (size_t)cstride);
            if (scr->rcache) scr->cache_stride = cstride;
        }
    }
    const int use_rcache = (scr->rcache != NULL && n > 0 && n <= scr->cache_stride);
    int64_t nc = 0;
#define PLAN_ADDE(OP, A, B, E) do { \
        AuraMask dm_ = cand_deps_mask(i, (A), (B), AURA_NO_COLUMN, column_deps); \
        int kst_ = (OP) == AURA_OP_KEY_STATE; \
        if (kst_ && use_rcache && !scr->scache) \
            scr->scache = (uint8_t *)malloc((size_t)cap * (size_t)scr->cache_stride); \
        int cached_ = use_rcache && nc < cap && (!kst_ || scr->scache != NULL); \
        int64_t *rd_ = cached_ ? (scr->rcache + (size_t)nc * (size_t)scr->cache_stride) : r; \
        uint8_t *sd_ = (cached_ && kst_) ? (scr->scache + (size_t)nc * (size_t)scr->cache_stride) : spc; \
        int64_t m_ = plan_residuals(s, i, (OP), (A), (B), (E), sample, n, win_len, rd_, sd_); \
        c[nc].proxy = plan_proxy(ht, rd_, kst_ ? sd_ : NULL, m_, tmp) \
                    + plan_work_bits(s, (OP), (E), plan_ref_ins(s, i, &dm_), 0, m_); \
        c[nc].bytes = -1; g_plan_work.estimated++; \
        c[nc].op = (OP); c[nc].a = (A); c[nc].b = (B); c[nc].e = (E); \
        c[nc].slot = cached_ ? (int16_t)nc : -1; c[nc].m = (int32_t)m_; nc++; \
    } while (0)
#define PLAN_ADD(OP, A, B) PLAN_ADDE(OP, A, B, 0)
#define PLAN_REF_OK(A) ((A) < i && sample[(A)] && s->columns[(A)].axis == sl->axis && \
                        s->columns[(A)].phys_kind != AURA_KIND_BYTES16)
/* a value reference: dictionary ids are labels in first-seen order, so a number column never takes one as a
   value to subtract, clamp or multiply (as a flag, a key, a context or between two string columns it may) */
#define PLAN_VALUE_REF_OK(A) (PLAN_REF_OK(A) && (sl->phys_kind == AURA_KIND_STR || \
                              s->columns[(A)].phys_kind != AURA_KIND_STR))

    ScrKey key_alt = {0.0, 0, AURA_NO_COLUMN}; /* the best keyed candidate on the screen (second stage) */
    /* a stated predictor (the typed writer's relations): the candidates are its forms, nothing else */
    const int fixed = sl->pred_op != AURA_OP_AUTO;
    if (fixed) {
        const uint8_t op = sl->pred_op;
        const uint16_t fa = sl->ref_a, fb = sl->ref_b;
        if (op == AURA_OP_FOLLOW && fa != AURA_NO_COLUMN) {
            PLAN_ADDE(op, fa, AURA_NO_COLUMN, FOLLOW_GAPS);
            PLAN_ADDE(op, fa, AURA_NO_COLUMN, FOLLOW_FLAGS);
        } else if (op == AURA_OP_FOLLOW) {
            PLAN_ADDE(op, AURA_NO_COLUMN, AURA_NO_COLUMN, FOLLOW_CHANGES);
        } else if (op == AURA_OP_FLOAT_EXPR) { /* expressions 0 .. 3 read one column, 4 .. 11 two */
            for (uint8_t e = (uint8_t)(fb != AURA_NO_COLUMN ? 4 : 0); e < (fb != AURA_NO_COLUMN ? FEXPR_KERNELS : 4); e++)
                PLAN_ADDE(op, fa, fb, e);
        } else {
            PLAN_ADD(op, fa, fb);
        }
        goto price;
    }
    PLAN_ADD(AURA_OP_RAW, AURA_NO_COLUMN, AURA_NO_COLUMN);
    if (is_bool) {
        PLAN_ADD(AURA_OP_FLIP, AURA_NO_COLUMN, AURA_NO_COLUMN);
    } else {
        PLAN_ADD(AURA_OP_STEP, AURA_NO_COLUMN, AURA_NO_COLUMN);
        if (n >= 3) PLAN_ADD(AURA_OP_GRID, AURA_NO_COLUMN, AURA_NO_COLUMN);
        /* the column on its own on the screen rows: the screen's own estimate, or the estimate of the whole sample per row
           where that is higher (a few sketch rows see too few of a column's rare moves) */
        int nq_i = scr->nq[sl->axis ? 1 : 0];
        double own = scr->sk[i].own, own_full = 0.0;
        for (int64_t k = 0; k < nc; k++) {
            int64_t len = plan_res_len(c[k].op, n);
            double per = len > 0 ? c[k].proxy / (double)len * nq_i : 0.0;
            if (k == 0 || per < own_full) own_full = per;
        }
        if (own_full > own) own = own_full;
        ScrPool pool = {0};
        g_scr_key.a = AURA_NO_COLUMN;
        if (plan_screen_refs(s, i, n, sample, is_flag, is_key, scr, own, &pool) < 0) { free(pool.c); goto done; }
        key_alt = g_scr_key;
        /* the cheapest on the screen with their decode work (as on the sample), and cheaper there than the column on
           its own, are estimated on the sample */
        for (int64_t k = 0; k < pool.n; k++) {
            ScrCand *pc = &pool.c[k];
            AuraMask dm = cand_deps_mask(i, pc->a, pc->b, AURA_NO_COLUMN, column_deps);
            pc->score += plan_work_bits(s, pc->op, pc->e, plan_ref_ins(s, i, &dm), 0, nq_i);
        }
        if (pool.n) qsort(pool.c, (size_t)pool.n, sizeof(ScrCand), scr_cmp);
        for (int64_t k = 0, kept = 0; k < pool.n && kept < PLAN_SCREEN_KEEP; k++) {
            if (!(pool.c[k].score < own)) break;
            PLAN_ADDE(pool.c[k].op, pool.c[k].a, pool.c[k].b, pool.c[k].e);
            kept++;
        }
        free(pool.c);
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
price:
    {
        int64_t n_base = fixed ? nc : is_bool ? 2 : (n >= 3 ? 3 : 2);
        if (nc > n_base) qsort(c + n_base, (size_t)(nc - n_base), sizeof(PlanCand), plan_cmp_proxy);
        int64_t npriced = nc < n_base + PLAN_TOPK ? nc : n_base + PLAN_TOPK;
        double best_proxy = c[0].proxy;
        for (int64_t k = 1; k < npriced; k++) if (c[k].proxy < best_proxy) best_proxy = c[k].proxy;
        int64_t kept = 0;
        for (int64_t k = 0; k < npriced; k++) {
            if (k >= n_base && c[k].proxy > best_proxy * 1.15 + 64.0) continue;
            int ks = c[k].op == AURA_OP_KEY_STATE;
            int64_t m;
            const int64_t *rk;
            const uint8_t *sk;
            if (c[k].slot >= 0) {
                rk = scr->rcache + (size_t)c[k].slot * (size_t)scr->cache_stride;
                sk = ks ? (scr->scache + (size_t)c[k].slot * (size_t)scr->cache_stride) : spc;
                m = c[k].m;
            } else {
                m = plan_residuals(s, i, c[k].op, c[k].a, c[k].b, c[k].e, sample, n, win_len, r, spc);
                rk = r; sk = spc;
            }
            c[k].bytes = plan_lane_bytes(rk, sk, ks ? 3 : 0, m, NULL, 1, s->profile);
            c[kept++] = c[k];
        }
        if (g_plan_gain) { /* the column from its own history: the cheapest of the candidates without a reference */
            g_plan_gain->own_bytes = (double)c[0].bytes;
            for (int64_t k = 1; k < n_base && k < kept; k++)
                if ((double)c[k].bytes < g_plan_gain->own_bytes) g_plan_gain->own_bytes = (double)c[k].bytes;
            g_plan_gain->rows = n;
        }
        qsort(c, (size_t)kept, sizeof(PlanCand), plan_cmp_rank);
        PlanCand best = c[0];
        AuraMask best_dm = cand_deps_mask(i, best.a, best.b, AURA_NO_COLUMN, column_deps);
        double best_eff = (double)best.bytes +
                          plan_work_bits(s, best.op, best.e, plan_ref_ins(s, i, &best_dm), 0, plan_res_len(best.op, n)) / 8.0;
        for (int64_t k = 1; k < kept; k++) {
            AuraMask dm = cand_deps_mask(i, c[k].a, c[k].b, AURA_NO_COLUMN, column_deps);
            double eff = (double)c[k].bytes +
                         plan_work_bits(s, c[k].op, c[k].e, plan_ref_ins(s, i, &dm), 0, plan_res_len(c[k].op, n)) / 8.0;
            if (eff < best_eff * 0.99) {
                best = c[k];
                best_dm = dm;
                best_eff = eff;
            }
        }
        /* the second stage: the choice, the later block's choice and the best keyed candidate, on the blocks */
        double scale_base = -1.0; /* the blocks' bytes of the chosen predictor without a context, -1: not priced */
        int scale_left = g_plan_scale ? scale_budget(g_plan_scale) : 0; /* lanes the column may still price */
        if (scale_left >= 2) {
            PlanCand alt[3];
            int nalt = 0;
            alt[nalt++] = best;
            if (g_plan_alt && !(g_plan_alt->op == best.op && g_plan_alt->a == best.a && g_plan_alt->b == best.b &&
                                g_plan_alt->e == best.e)) {
                alt[nalt].op = g_plan_alt->op; alt[nalt].a = g_plan_alt->a; alt[nalt].b = g_plan_alt->b;
                alt[nalt].e = g_plan_alt->e; alt[nalt].bytes = -1; alt[nalt].proxy = 0.0;
                alt[nalt].slot = -1; alt[nalt].m = 0;
                nalt++;
            }
            /* the keyed candidate: the cheapest the coder priced on the sample within the band, else the screen's best */
            PlanCand kc = {0.0, -1, 0, 0, AURA_NO_COLUMN, AURA_NO_COLUMN, -1, 0};
            for (int64_t k = 0; k < kept; k++) {
                if ((c[k].op != AURA_OP_KEY_STEP && c[k].op != AURA_OP_KEY_STATE) || c[k].bytes < 0 || c[k].bytes == INT64_MAX)
                    continue;
                AuraMask dm = cand_deps_mask(i, c[k].a, c[k].b, AURA_NO_COLUMN, column_deps);
                double eff = (double)c[k].bytes +
                             plan_work_bits(s, c[k].op, c[k].e, plan_ref_ins(s, i, &dm), 0, plan_res_len(c[k].op, n)) / 8.0;
                if (eff <= best_eff * PLAN_SCALE_BAND && (kc.a == AURA_NO_COLUMN || c[k].bytes < kc.bytes)) kc = c[k];
            }
            if (kc.a == AURA_NO_COLUMN && key_alt.a != AURA_NO_COLUMN) {
                kc.op = key_alt.op; kc.a = key_alt.a; kc.b = AURA_NO_COLUMN; kc.e = 0; kc.bytes = -1; kc.slot = -1; kc.m = 0;
            }
            if (kc.a != AURA_NO_COLUMN && nalt < scale_left) {
                int dup = 0;
                for (int q = 0; q < nalt; q++) dup |= alt[q].op == kc.op && alt[q].a == kc.a && alt[q].b == kc.b;
                if (!dup) alt[nalt++] = kc;
            }
            if (nalt > scale_left) nalt = scale_left;
            if (nalt > 1) {
                PlanScale *ps = g_plan_scale;
                ScaleTask tk[3 * 2];
                double sb[3];
                int ok = scale_need(ps, i) == 0;
                for (int q = 0; q < nalt && ok; q++) {
                    ok = scale_need(ps, alt[q].a) == 0 && scale_need(ps, alt[q].b) == 0;
                    for (int b = 0; b < ps->nblk; b++)
                        tk[q * ps->nblk + b] = (ScaleTask){i, alt[q].op, alt[q].e, alt[q].a, alt[q].b, b, NULL, 1, 0};
                }
                if (!ok) { rc = AURA_ERR_NOMEM; goto done; }
                scale_run(ps, tk, nalt, sb);
                scale_left -= nalt;
                int pick = 0;
                double eff_s[3];
                for (int q = 0; q < nalt; q++) {
                    AuraMask dm = cand_deps_mask(i, alt[q].a, alt[q].b, AURA_NO_COLUMN, column_deps);
                    eff_s[q] = sb[q] < 0 ? INFINITY
                             : sb[q] + plan_work_bits(s, alt[q].op, alt[q].e, plan_ref_ins(s, i, &dm), 0, ps->rows) / 8.0;
                }
                for (int q = 1; q < nalt; q++)
                    if (eff_s[q] < eff_s[0] * 0.99 && sb[q] <= sb[0] && (pick == 0 || eff_s[q] < eff_s[pick])) pick = q;
                if (pick) {
                    best = alt[pick];
                    best_dm = cand_deps_mask(i, best.a, best.b, AURA_NO_COLUMN, column_deps);
                }
                scale_base = sb[pick];
            }
        }
        sl->pred_op = best.op;
        sl->ref_a = best.a;
        sl->ref_b = best.b;
        sl->pred_param = (best.op == AURA_OP_FLOAT_EXPR || best.op == AURA_OP_FOLLOW) ? best.e : 0;
        rc = AURA_OK;
        if (out_bytes) *out_bytes = best.bytes;
        if (g_plan_gain) g_plan_gain->plan_bytes = (double)best.bytes;
        if (sl->ctx_mode != AURA_CTX_AUTO) goto done;
        if (best.op == AURA_OP_FOLLOW && best.e == FOLLOW_GAPS) { /* its items are not rows: no contexts */
            sl->ctx_mode = AURA_CTX_NONE;
            sl->ctx_column = AURA_NO_COLUMN;
            goto done;
        }

        /* Contexts for the winner: every mode against every earlier column on the axis, ranked by the
           per-context estimate; the best few are priced with the real coder like the predictors were */
        int kst = best.op == AURA_OP_KEY_STATE;
        const int64_t *best_r;
        const uint8_t *best_spc;
        int64_t m;
        if (best.slot >= 0) {
            best_r = scr->rcache + (size_t)best.slot * (size_t)scr->cache_stride;
            best_spc = kst ? (scr->scache + (size_t)best.slot * (size_t)scr->cache_stride) : spc;
            m = best.m;
        } else {
            m = plan_residuals(s, i, best.op, best.a, best.b, best.e, sample, n, win_len, r, spc);
            best_r = r;
            best_spc = spc;
        }
        uint8_t best_cm = AURA_CTX_NONE;
        uint16_t best_cs = AURA_NO_COLUMN;
        double best_ctx_eff = (double)best.bytes + plan_work_bits(s, best.op, best.e, plan_ref_ins(s, i, &best_dm), 0, m) / 8.0;
        static const uint8_t modes[] = {AURA_CTX_ZERO2, AURA_CTX_DT6, AURA_CTX_SIGN3, AURA_CTX_PRICE_PATH5,
                                        AURA_CTX_DT_FLIP4, AURA_CTX_DEPTH8};
        /* the estimates see special codes as symbols of their own; pricing gets them as codes */
        int64_t *rp = (int64_t *)malloc(sizeof(int64_t) * (size_t)(m > 0 ? m : 1));
        if (!rp) { rc = AURA_ERR_NOMEM; goto done; }
        for (int64_t t = 0; t < m; t++) rp[t] = (kst && best_spc[t]) ? (int64_t)(0x7FFFFFFFFFFFFF00ULL + best_spc[t]) : best_r[t];
        int64_t ncc = 0, nce = 0;
        int64_t m_est = (i >= 16 && m > 512) ? 512 : m;
        int64_t mp_est = (i >= 16 && sl->axis == 0 && mp > 514) ? (m_est + (mp - m)) : mp;
        double base = score_residuals(ht, rp, m_est) +
                      plan_work_bits(s, best.op, best.e, plan_ref_ins(s, i, &best_dm), 0, m_est);
        /* the screen: every mode against every earlier column, by how much the context code on the sketch rows tells
           about the bit length of the residual (with a penalty for the counts it adds); the PLAN_CTX_KEEP best */
        ScrPool cpool = {0};
        {
            int ax = sl->axis ? 1 : 0, nq = scr->nq[ax];
            /* the target's rows by the bit length of the residual there: masks over the sketch rows */
            uint64_t vmask = 0, kmask[65] = {0};
            int kcls[65], ncls = 0, nv = 0;
            for (int q = 0; q < nq && scr->sk[i].ok; q++) {
                int64_t t = scr->row[ax][q] - (n - m);
                if (t < 0 || t >= m) continue;
                int c = bitlen64(zz(rp[t]));
                if (!kmask[c]) kcls[ncls++] = c;
                kmask[c] |= 1ULL << q;
                vmask |= 1ULL << q;
                nv++;
            }
            double hbase = NLOG2[nv], pen = nv > 1 ? 0.5 * log2((double)nv) : 0.0;
            for (int l = 0; l < ncls; l++) hbase -= NLOG2[__builtin_popcountll(kmask[kcls[l]])];
            for (size_t mi = 0; mi < sizeof(modes); mi++) {
                uint8_t cm = modes[mi];
                if (cm == AURA_CTX_DEPTH8 && (sl->axis != 1 || s->num_groups == 0 || !group_counts)) continue;
                if (cm == AURA_CTX_DT_FLIP4 && best.op != AURA_OP_SIGNED_STEP) continue;
                if (cm == AURA_CTX_DEPTH8) { /* reads no context column: one candidate */
                    if (scr_push(&cpool, -1.0, cm, AURA_NO_COLUMN, AURA_NO_COLUMN, (uint8_t)mi) < 0) { free(rp); free(cpool.c); rc = AURA_ERR_NOMEM; goto done; }
                    continue;
                }
                int mslot = cm == AURA_CTX_ZERO2 ? 0 : cm == AURA_CTX_DT6 ? 1 : cm == AURA_CTX_SIGN3 ? 2 :
                            cm == AURA_CTX_PRICE_PATH5 ? 3 : -1;
                for (uint32_t cs = 0; cs < i; cs++) {
                    if (!PLAN_REF_OK(cs) || !scr->sk[cs].ok) continue;
                    if (nv < 2) { /* nothing to screen on: every candidate goes to the estimate */
                        if (scr_push(&cpool, 0.0, cm, (uint16_t)cs, AURA_NO_COLUMN, (uint8_t)mi) < 0) { free(rp); free(cpool.c); rc = AURA_ERR_NOMEM; goto done; }
                        continue;
                    }
                    uint64_t cmk[8] = {0};
                    if (mslot >= 0) memcpy(cmk, scr->sk[cs].cmask[mslot], sizeof(cmk));
                    else { /* DT_FLIP4: the context column did not move (x2), the reference's flag flipped */
                        const int64_t *zc = scr->sk[cs].z;
                        const int64_t *zr = best.a < s->num_columns && scr->sk[best.a].ok ? scr->sk[best.a].z : NULL;
                        for (int q = 0; q < nq; q++)
                            cmk[(zc[2 * q + 1] == zc[2 * q]) * 2 + (zr ? ((zr[2 * q + 1] != 0) ^ (zr[2 * q] != 0)) : 0)] |= 1ULL << q;
                    }
                    double hc = 0.0;
                    int nu = 0, ncode = 0;
                    for (int c = 0; c < 8; c++) {
                        uint64_t mc_ = cmk[c] & vmask;
                        if (!mc_) continue;
                        ncode++;
                        hc += NLOG2[__builtin_popcountll(mc_)];
                        for (int l = 0; l < ncls; l++) {
                            int cnt = __builtin_popcountll(mc_ & kmask[kcls[l]]);
                            if (cnt) { hc -= NLOG2[cnt]; nu++; }
                        }
                    }
                    g_plan_work.screened++;
                    if (ncode < 2) continue; /* one code on these rows: it tells nothing */
                    hc += pen * (double)(nu - ncls);
                    if (!(hc < hbase)) continue;
                    if (scr_push(&cpool, hc, cm, (uint16_t)cs, AURA_NO_COLUMN, (uint8_t)mi) < 0) { free(rp); free(cpool.c); rc = AURA_ERR_NOMEM; goto done; }
                }
            }
            if (cpool.n) qsort(cpool.c, (size_t)cpool.n, sizeof(ScrCand), scr_cmp);
        }
        int use_ccache = 0;
        if (mp_est == mp && scr->cache_stride > 0 && n > 0 && n <= scr->cache_stride && cpool.n > 0) {
            if (!scr->ccache) scr->ccache = (uint8_t *)malloc((size_t)PLAN_CTX_KEEP * (size_t)scr->cache_stride);
            use_ccache = scr->ccache != NULL;
        }
        for (int64_t kc = 0; kc < cpool.n && kc < PLAN_CTX_KEEP; kc++) {
            {
                uint8_t cm = cpool.c[kc].op;
                uint16_t ccolumn = cpool.c[kc].a;
                AuraMask cdm = cand_deps_mask(i, best.a, best.b, ccolumn, column_deps);
                sl->ctx_mode = cm;
                sl->ctx_column = ccolumn;
                int nctx = 1;
                uint8_t *cb = use_ccache ? (scr->ccache + (size_t)kc * (size_t)scr->cache_stride) : ctx;
                build_column_ctx(s, i, mp_est, mc, sample, group_counts, snap_column, cb, &nctx);
                if (nctx <= 1) continue;
                double px = plan_ctx_proxy(ht, rp, m_est, cb, nctx, tmp) +
                            plan_work_bits(s, best.op, best.e, plan_ref_ins(s, i, &cdm), cm, m_est);
                if (g_plan_scale) { ce[nce].proxy = px; ce[nce].op = cm; ce[nce].a = ccolumn; ce[nce].b = AURA_NO_COLUMN; nce++; }
                if (px >= base) continue;
                cc[ncc].proxy = px; cc[ncc].op = cm; cc[ncc].a = ccolumn; cc[ncc].b = AURA_NO_COLUMN;
                cc[ncc].slot = use_ccache ? (int16_t)kc : -1; cc[ncc].m = (int32_t)nctx;
                ncc++;
            }
        }
        free(cpool.c);
        free(rp);
        qsort(cc, (size_t)ncc, sizeof(PlanCand), plan_cmp_proxy);
        for (int64_t k = 0; k < ncc && k < PLAN_CTX_TOPK && cc[k].proxy <= cc[0].proxy * 1.15 + 64.0; k++) {
            sl->ctx_mode = cc[k].op;
            sl->ctx_column = cc[k].a;
            AuraMask cdm = cand_deps_mask(i, best.a, best.b, cc[k].a, column_deps);
            int nctx = 1;
            uint8_t *cb;
            if (cc[k].slot >= 0) {
                cb = scr->ccache + (size_t)cc[k].slot * (size_t)scr->cache_stride;
                nctx = cc[k].m;
            } else {
                cb = ctx;
                build_column_ctx(s, i, mp, mc, sample, group_counts, snap_column, ctx, &nctx);
            }
            int64_t bb = plan_lane_bytes(best_r, best_spc, kst ? 3 : 0, m, cb, nctx, s->profile);
            double eff = (double)bb + plan_work_bits(s, best.op, best.e, plan_ref_ins(s, i, &cdm), cc[k].op, m) / 8.0;
            if (eff < best_ctx_eff * 0.99) {
                best_ctx_eff = eff;
                if (out_bytes) *out_bytes = bb;
                if (g_plan_gain) g_plan_gain->plan_bytes = (double)bb;
                best_cm = cc[k].op;
                best_cs = cc[k].a;
            }
        }
        /* the second stage for the context: the sample's choice and the best estimated (whatever the sample's price
           said: a context's tables are what the sample overprices), against none, on the blocks */
        int room = scale_left - (scale_base >= 0.0 ? 0 : 1); /* contexts the column may still price */
        if (g_plan_scale && nce > 0 && room >= 1) {
            PlanScale *ps = g_plan_scale;
            qsort(ce, (size_t)nce, sizeof(PlanCand), plan_cmp_proxy);
            PlanCand cl[2 + PLAN_SCALE_CTX]; /* [0]: none */
            int ncl = 0, inc = 0;
            cl[ncl].op = AURA_CTX_NONE; cl[ncl].a = AURA_NO_COLUMN; ncl++;
            if (best_cm != AURA_CTX_NONE) { cl[ncl].op = best_cm; cl[ncl].a = best_cs; inc = ncl; ncl++; }
            for (int64_t k = 0, more = 0; k < nce && more < PLAN_SCALE_CTX && ncl - 1 < room; k++) {
                int dup = 0;
                for (int q = 1; q < ncl; q++) dup |= ce[k].op == cl[q].op && ce[k].a == cl[q].a;
                if (dup) continue;
                if (ce[k].proxy > base * PLAN_SCALE_BAND + 64.0) break;
                cl[ncl].op = ce[k].op; cl[ncl].a = ce[k].a; ncl++; more++;
            }
            if (ncl > 1) {
                int ok = scale_need(ps, i) == 0 && scale_need(ps, best.a) == 0 && scale_need(ps, best.b) == 0;
                for (int q = 1; q < ncl && ok; q++) ok = scale_need(ps, cl[q].a) == 0;
                ScaleTask tk[(2 + PLAN_SCALE_CTX) * 2];
                uint8_t *cbuf[(2 + PLAN_SCALE_CTX) * 2] = {0};
                double sb[2 + PLAN_SCALE_CTX];
                int q0 = scale_base >= 0.0 ? 1 : 0; /* none is priced already when the predictor was */
                for (int q = q0; q < ncl && ok; q++)
                    for (int b = 0; b < ps->nblk && ok; b++) {
                        ScaleTask *t = &tk[(q - q0) * ps->nblk + b];
                        *t = (ScaleTask){i, best.op, best.e, best.a, best.b, b, NULL, 1, 0};
                        if (q == 0) continue;
                        cbuf[q * 2 + b] = (uint8_t *)malloc((size_t)(ps->len[b] + 8));
                        if (!cbuf[q * 2 + b]) { ok = 0; break; }
                        sl->ctx_mode = cl[q].op;
                        sl->ctx_column = cl[q].a;
                        int nctx = 1;
                        build_column_ctx(s, i, ps->len[b], 0, ps->x[b], NULL, snap_column, cbuf[q * 2 + b], &nctx);
                        t->ctx = nctx > 1 ? cbuf[q * 2 + b] : NULL;
                        t->nctx = nctx;
                    }
                if (ok) {
                    scale_run(ps, tk, ncl - q0, sb + q0);
                    if (q0) sb[0] = scale_base;
                    double eff_s[2 + PLAN_SCALE_CTX];
                    for (int q = 0; q < ncl; q++) {
                        AuraMask cdm = cand_deps_mask(i, best.a, best.b, cl[q].a, column_deps);
                        eff_s[q] = sb[q] < 0 ? INFINITY
                                 : sb[q] + plan_work_bits(s, best.op, best.e, plan_ref_ins(s, i, &cdm), cl[q].op, ps->rows) / 8.0;
                    }
                    int pick = inc;
                    for (int q = 0; q < ncl; q++)
                        if (q != inc && eff_s[q] < eff_s[inc] * 0.99 && sb[q] <= sb[inc] && (pick == inc || eff_s[q] < eff_s[pick]))
                            pick = q;
                    best_cm = cl[pick].op;
                    best_cs = cl[pick].a;
                }
                for (int q = 0; q < (2 + PLAN_SCALE_CTX) * 2; q++) free(cbuf[q]);
                if (!ok) { rc = AURA_ERR_NOMEM; goto done; }
            }
        }
        sl->ctx_mode = best_cm;
        sl->ctx_column = best_cs;
    }
#undef PLAN_REF_OK
#undef PLAN_VALUE_REF_OK
done:
    free(c); free(spc); free(tmp); free(cc); free(ce);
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
                            const AuraMask column_deps[AURA_MAX_COLUMNS], PlanScreen *scr, HistHT *ht, int64_t *r,
                            uint8_t *ctx) {
    AuraColumn *sl = &s->columns[i];
    const AuraColumn orig = *sl;
    int64_t gen_bytes = INT64_MAX;
    int rc = plan_column_unified(s, i, mp, mc, 0, sample, group_counts, snap_column, is_flag, is_key, few, column_deps,
                               scr, ht, r, ctx, &gen_bytes);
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
        double eff = (double)bytes + plan_work_bits(s, AURA_OP_STATE, 0, plan_ref_one(s, (uint32_t)px_column), AURA_CTX_DEPTH8, n) / 8.0;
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
    double ref = (a != AURA_NO_COLUMN ? plan_ref_one(s, a) : 0.0) + (rb != AURA_NO_COLUMN ? plan_ref_one(s, rb) : 0.0);
    double eff = (double)b + plan_work_bits(s, op, e, ref, 0, plan_res_len(op, n)) / 8.0;
    if (eff < *best) *best = eff;
}

static void plan_price_cand(const AuraSchema *s, uint32_t i, uint8_t op, uint16_t a, uint8_t e, int64_t *const *sample,
                            int64_t n, int64_t win_len, int64_t *r, uint8_t *spc, double *best) {
    int64_t m = plan_residuals(s, i, op, a, AURA_NO_COLUMN, e, sample, n, win_len, r, spc);
    int64_t b = plan_lane_bytes(r, NULL, 0, m, NULL, 1, s->profile);
    if (b == INT64_MAX) return;
    double eff = (double)b + plan_work_bits(s, op, e, a != AURA_NO_COLUMN ? plan_ref_one(s, a) : 0.0, 0, plan_res_len(op, n)) / 8.0;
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
     cheaper by at least 1% (the two must not move themselves). The pairs are found as the column planner's screen
     finds them: only for an x that varies by more than 1/16 over the 8 rows, a factor among the PLAN_FACTORS
     columns whose ratio to x varies least there, with any other column, after a log test on the 8 rows; the
     references of a raw float that is an expression of others (within 64 ULP on 4 of the 8 rows) are found through
     the value index of 5 of the rows. Work per column: N ratio spreads, PLAN_FACTORS * N log tests of 8 rows, and
     7 * 5 index lookups per float reference. */
typedef struct { double lg[8]; uint8_t lz; } PrdLog;

static int prd_rows_near(const PrdLog *x, const PrdLog *a, const PrdLog *b, int decades) {
    const double RND = 6755399441055744.0; /* 1.5 * 2^52: (d + RND) - RND rounds d to an integer */
    int kk[8], nk = 0, zero = 0;
    for (int j = 0; j < 8; j++) {
        if ((x->lz >> j) & 1) { zero += ((a->lz | b->lz) >> j) & 1; continue; }
        double d = x->lg[j] - a->lg[j] - b->lg[j];
        if (!(fabs(d) < 64.0)) continue;
        double c = decades ? (d + RND) - RND : 0.0;
        if (fabs(d - c) <= 0.03) kk[nk++] = (int)c;
    }
    int best = 0;
    for (int u = 0; u < nk; u++) {
        int m = 0;
        for (int v = 0; v < nk; v++) m += kk[v] == kk[u];
        if (m > best) best = m;
    }
    g_plan_work.screened++;
    return best + zero;
}

static int plan_product_order(const AuraSchema *s, int64_t *const *sample, const uint8_t *few, int64_t mp,
                              int64_t win_p, int64_t *r, uint8_t *spc, int32_t *after) {
    uint32_t nc = s->num_columns;
#define PRD_OK(c) (sample[(c)] && !few[(c)] && s->columns[(c)].axis == 0 && \
                   (s->columns[(c)].phys_kind == AURA_KIND_INT64 || s->columns[(c)].phys_kind == AURA_KIND_FLOAT64))
    if (mp < 16) return 0;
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
    uint8_t *may_move = (uint8_t *)calloc(nc, 1);
    PrdLog *lg = (PrdLog *)calloc(nc ? nc : 1, sizeof(PrdLog));
    PlanIdx *ix[5] = {0};
    int nix[5] = {0}; /* entries of each: a row leaves out the columns that are NaN there */
    if (!tops || !ntops || !factor || !may_move || !lg) {
        free(tops); free(ntops); free(factor); free(may_move); free(target); free(lg);
        return -1;
    }
    for (uint32_t c = 0; c < nc; c++) {
        if (!PRD_OK(c)) continue;
        for (int j = 0; j < 8; j++) {
            double v = fexpr_value(&s->columns[c], sample[c][rows[j]]);
            lg[c].lg[j] = (v != 0.0 && isfinite(v)) ? log10(fabs(v)) : NAN;
            if (v == 0.0) lg[c].lz |= (uint8_t)(1u << j);
        }
    }
    /* Pass 0a: find candidate product pairs (a, b) for each x and mark their factors */
    for (uint32_t x = 0; x < nc; x++) {
        if (!PRD_OK(x) || after[x] >= 0 || target[x]) continue;
        const AuraColumn *sx = &s->columns[x];
        int fx = fexpr_target_ok(sx);
        if (!fx && sx->scale == 255) continue;
        PrdPair *top = tops + (size_t)x * PLAN_TOPK;
        int ntop = 0;
        {
            /* the factors: the columns whose ratio to x varies least over the 8 rows */
            double lo = INFINITY, hi = -INFINITY;
            for (int j = 0; j < 8; j++) {
                double v = lg[x].lg[j];
                if (v != v) continue;
                if (v < lo) lo = v;
                if (v > hi) hi = v;
            }
            int varies = lg[x].lz || hi - lo > 0.0263;
            struct { double sp; uint32_t a; } fac[PLAN_FACTORS];
            int nf = 0;
            for (uint32_t a = 0; a < nc && varies; a++) {
                if (a == x || !PRD_OK(a) || after[a] >= 0 || s->columns[a].scale == 255) continue;
                double flo = INFINITY, fhi = -INFINITY;
                int nr = 0;
                for (int j = 0; j < 8; j++) {
                    double d = lg[x].lg[j] - lg[a].lg[j];
                    if (d != d) continue;
                    nr++;
                    if (d < flo) flo = d;
                    if (d > fhi) fhi = d;
                }
                if (nr < 4) continue;
                double sp = fhi - flo;
                int pos = nf < PLAN_FACTORS ? nf++ : PLAN_FACTORS;
                if (pos == PLAN_FACTORS) { if (!(sp < fac[PLAN_FACTORS - 1].sp)) continue; pos = PLAN_FACTORS - 1; }
                while (pos > 0 && sp < fac[pos - 1].sp) { fac[pos] = fac[pos - 1]; pos--; }
                fac[pos].sp = sp; fac[pos].a = a;
            }
            for (int t = 0; t < nf; t++)
                for (uint32_t o = 0; o < nc; o++) {
                    if (o == x || !PRD_OK(o) || after[o] >= 0 || s->columns[o].scale == 255) continue;
                    int dup = 0; /* a pair of two factors is tried from the smaller one */
                    for (int u = 0; u < nf; u++) dup |= fac[u].a == o && o < fac[t].a;
                    if (dup) continue;
                    uint32_t a = fac[t].a < o ? fac[t].a : o, b = fac[t].a < o ? o : fac[t].a;
                    if (prd_rows_near(&lg[x], &lg[a], &lg[b], !fx) < 6) continue;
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
    }

    /* Only columns with a later product pair and !factor[x] can move in pass 1; skip ix[0..4] and PRD_FX
       completely when none can move, and otherwise only test PRD_FX pairs touching an unmarked movable column. */
    int rem_move = 0;
    for (uint32_t x = 0; x < nc; x++) {
        if (!PRD_OK(x) || after[x] >= 0 || target[x] || !ntops[x] || factor[x]) continue;
        const PrdPair *top = tops + (size_t)x * PLAN_TOPK;
        int any_later = 0;
        for (int t = 0; t < ntops[x]; t++) any_later |= top[t].a > x || top[t].b > x;
        if (any_later) { may_move[x] = 1; rem_move++; }
    }
    if (rem_move > 0) {
        int ix_built = 0;
        double (*fv)[8] = NULL, (*fp)[8] = NULL;
        for (uint32_t x = 0; x < nc && rem_move > 0; x++) {
            if (!PRD_OK(x) || after[x] >= 0 || target[x]) continue;
            const AuraColumn *sx = &s->columns[x];
            if (!fexpr_target_ok(sx)) continue;
            if (!ix_built) {
                fv = (double (*)[8])malloc(sizeof(double[8]) * (size_t)(nc ? nc : 1));
                fp = (double (*)[8])malloc(sizeof(double[8]) * (size_t)(nc ? nc : 1));
                if (!fv || !fp) {
                    free(fv); free(fp);
                    free(tops); free(ntops); free(factor); free(may_move); free(target); free(lg);
                    for (int k = 0; k < 5; k++) free(ix[k]);
                    return -1;
                }
                for (uint32_t c = 0; c < nc; c++) {
                    if (!PRD_OK(c)) continue;
                    const AuraColumn *sc = &s->columns[c];
                    for (int q = 0; q < 8; q++) {
                        const int64_t rpos = rows[q];
                        fv[c][q] = fexpr_value(sc, sample[c][rpos]);
                        fp[c][q] = rpos ? fexpr_value(sc, sample[c][rpos - 1]) : NAN;
                    }
                }
                for (int j = 0; j < 5; j++) {
                    ix[j] = (PlanIdx *)malloc(sizeof(PlanIdx) * (nc ? nc : 1));
                    if (!ix[j]) {
                        free(fv); free(fp);
                        free(tops); free(ntops); free(factor); free(may_move); free(target); free(lg);
                        for (int k = 0; k < 5; k++) free(ix[k]);
                        return -1;
                    }
                    int m = 0;
                    for (uint32_t c = 0; c < nc; c++) {
                        if (!PRD_OK(c)) continue;
                        double v = fv[c][j];
                        if (v != v) continue;
                        ix[j][m].v = v; ix[j][m].col = c; m++;
                    }
                    qsort(ix[j], (size_t)m, sizeof(PlanIdx), plan_idx_cmp);
                    nix[j] = m;
                }
                ix_built = 1;
            }
            int64_t x_ord[8];
            for (int q_ = 0; q_ < 8; q_++) x_ord[q_] = fexpr_ord(sx, sample[x][rows[q_]]);
            /* the references of a float computed from others (an expression within 64 ULP on 4 of the 8 rows, the
               column planner's screen) stay where they are too: moving one would break that relation */
#define PRD_FX(A, B, E) do { \
                const int has_b_ = (B) != AURA_NO_COLUMN; \
                int small_ = 0; \
                for (int q_ = 0; q_ < 8; q_++) \
                    small_ += uabs64(wdiff(x_ord[q_], fexpr_pred_ord(sx, fexpr_eval((E), fv[(A)][q_], fp[(A)][q_], \
                                                                                    has_b_ ? fv[(B)][q_] : 0.0)))) <= 64; \
                g_plan_work.screened++; \
                if (small_ >= 4) { \
                    if (may_move[(A)] && !factor[(A)]) rem_move--; \
                    factor[(A)] = 1; \
                    if (has_b_) { if (may_move[(B)] && !factor[(B)]) rem_move--; factor[(B)] = 1; } \
                } \
            } while (0)
            for (uint32_t a = 0; a < nc && rem_move > 0; a++) {
                if (a == x || !PRD_OK(a)) continue;
                if (may_move[a] && !factor[a]) {
                    for (int e = 0; e < 4 && !factor[a]; e++) PRD_FX(a, AURA_NO_COLUMN, e);
                }
                for (int e = 4; e < FEXPR_KERNELS && rem_move > 0; e++) {
                    uint32_t seen[5 * PLAN_FEXPR_NEAR];
                    int nseen = 0;
                    for (int j = 0; j < 5 && rem_move > 0; j++) {
                        double bx, w;
                        if (!fexpr_solve(e, fv[x][j], fv[a][j], sx->phys_kind == AURA_KIND_INT64, &bx, &w)) {
                            if (e != 7) continue;
                            bx = fv[x][j] / fv[a][j];
                            if (!isfinite(bx)) continue;
                            w = fabs(bx) * (1.0 / (1 << 24));
                        }
                        int lo = 0, hi = nix[j];
                        while (lo < hi) { int mid = (lo + hi) / 2; if (ix[j][mid].v < bx - w) lo = mid + 1; else hi = mid; }
                        for (int t = lo, got = 0; t < nix[j] && t < lo + 8 * PLAN_FEXPR_NEAR && ix[j][t].v <= bx + w &&
                                                  got < PLAN_FEXPR_NEAR && rem_move > 0; t++) {
                            uint32_t b = ix[j][t].col;
                            if (b == a || b == x) continue;
                            got++;
                            int dup = 0;
                            for (int u = 0; u < nseen; u++) dup |= seen[u] == b;
                            if (dup) continue;
                            seen[nseen++] = b;
                            if ((may_move[a] && !factor[a]) || (may_move[b] && !factor[b]))
                                PRD_FX(a, b, e);
                        }
                    }
                }
            }
#undef PRD_FX
        }
        free(fv); free(fp);
    }

    for (uint32_t x = 0; x < nc && rem_move > 0; x++) {
        if (!may_move[x] || factor[x]) continue;
        const AuraColumn *sx = &s->columns[x];
        int fx = fexpr_target_ok(sx);
        PrdPair *top = tops + (size_t)x * PLAN_TOPK;
        int ntop = ntops[x];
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
    free(target); free(tops); free(ntops); free(factor); free(may_move); free(lg);
    for (int j = 0; j < 5; j++) free(ix[j]);
    return changed;
}

static int plan_relation_order(const AuraSchema *s, int64_t *const *sample, const uint8_t *few, const uint8_t *is_flag,
                               int64_t *const *sample2, const uint8_t *few2, int64_t mp, int64_t win_p, uint32_t *perm) {
    uint32_t nc = s->num_columns;
    int64_t *r = (int64_t *)malloc(sizeof(int64_t) * (size_t)(mp + 8));
    uint8_t *spc = (uint8_t *)malloc((size_t)(mp + 8));
    int32_t *after = (int32_t *)malloc(sizeof(int32_t) * nc); /* the column a column is moved behind, or -1 */
    int changed = 0;
    if (!r || !spc || !after) { free(r); free(spc); free(after); return -1; }
    for (uint32_t i = 0; i < nc; i++) after[i] = -1;
    for (uint32_t x = 0; x < nc; x++) {
        if (!few[x] || !sample[x] || s->columns[x].axis != 0) continue;
        /* the partner on the sample, and with a second stage the partner on the later block's sample (sample2) */
        int pc[2] = {follow_partner(s, x, nc, sample, few, mp, NULL), -1};
        if (g_plan_scale && sample2 && few2[x]) pc[1] = follow_partner(s, x, nc, sample2, few2, mp, NULL);
        int took = -1;
        double took_saving = 0.0;
        for (int w = 0; w < 2; w++) {
            int p = pc[w];
            if (p < 0 || (uint32_t)p < x || (w == 1 && p == pc[0])) continue; /* none, or the order already allows it */
            int is_bool = s->columns[x].phys_kind == AURA_KIND_BOOL;
            int take = 0;
            double saving = 0.0;
            if (w == 0) {
                double x_plain = INFINITY, x_rule = INFINITY, p_own = INFINITY, p_signed = INFINITY;
                plan_price_cand(s, x, AURA_OP_RAW, AURA_NO_COLUMN, 0, sample, mp, win_p, r, spc, &x_plain);
                plan_price_cand(s, x, is_bool ? AURA_OP_FLIP : AURA_OP_FOLLOW, AURA_NO_COLUMN, FOLLOW_CHANGES, sample, mp,
                                win_p, r, spc, &x_plain);
                if (!is_bool) plan_price_cand(s, x, AURA_OP_STEP, AURA_NO_COLUMN, 0, sample, mp, win_p, r, spc, &x_plain);
                plan_price_cand(s, x, AURA_OP_FOLLOW, (uint16_t)p, FOLLOW_GAPS, sample, mp, win_p, r, spc, &x_rule);
                plan_price_cand(s, x, AURA_OP_FOLLOW, (uint16_t)p, FOLLOW_FLAGS, sample, mp, win_p, r, spc, &x_rule);
                plan_price_cand(s, (uint32_t)p, AURA_OP_RAW, AURA_NO_COLUMN, 0, sample, mp, win_p, r, spc, &p_own);
                plan_price_cand(s, (uint32_t)p, AURA_OP_STEP, AURA_NO_COLUMN, 0, sample, mp, win_p, r, spc, &p_own);
                if (is_flag[x])
                    plan_price_cand(s, (uint32_t)p, AURA_OP_SIGNED_STEP, (uint16_t)x, 0, sample, mp, win_p, r, spc, &p_signed);
                double with_rule = x_rule + p_own, without = x_plain + (p_signed < p_own ? p_signed : p_own);
                /* the 1% the column planner asks of a new plan, of the column whose plan the order decides */
                take = with_rule < without && without - with_rule >= 0.01 * x_plain;
                saving = without - with_rule;
            }
            if (g_plan_scale) { /* the second stage: the same terms on the blocks decide */
                uint32_t cl[8];
                uint8_t op[8], e[8];
                uint16_t a[8];
                double v[8];
                int nk = 0;
#define SC_ADD(C, OP, A, E) do { cl[nk] = (C); op[nk] = (OP); a[nk] = (uint16_t)(A); e[nk] = (uint8_t)(E); nk++; } while (0)
                int i_raw = nk; SC_ADD(x, AURA_OP_RAW, AURA_NO_COLUMN, 0);
                int i_alt = nk; SC_ADD(x, is_bool ? AURA_OP_FLIP : AURA_OP_FOLLOW, AURA_NO_COLUMN, FOLLOW_CHANGES);
                int i_stp = is_bool ? i_raw : nk;
                if (!is_bool) SC_ADD(x, AURA_OP_STEP, AURA_NO_COLUMN, 0);
                int i_g   = nk; SC_ADD(x, AURA_OP_FOLLOW, p, FOLLOW_GAPS);
                int i_fl  = nk; SC_ADD(x, AURA_OP_FOLLOW, p, FOLLOW_FLAGS);
                int i_pr  = nk; SC_ADD((uint32_t)p, AURA_OP_RAW, AURA_NO_COLUMN, 0);
                int i_ps  = nk; SC_ADD((uint32_t)p, AURA_OP_STEP, AURA_NO_COLUMN, 0);
                int i_sg  = -1;
                if (is_flag[x]) { i_sg = nk; SC_ADD((uint32_t)p, AURA_OP_SIGNED_STEP, x, 0); }
#undef SC_ADD
                if (scale_price_cands(g_plan_scale, nk, cl, op, a, e, v) < 0) { free(r); free(spc); free(after); return -1; }
                double sx_plain = fmin(v[i_raw], fmin(v[i_alt], v[i_stp])), sx_rule = fmin(v[i_g], v[i_fl]), sp_own = fmin(v[i_pr], v[i_ps]);
                double sp_signed = i_sg >= 0 ? v[i_sg] : INFINITY;
                double s_with = sx_rule + sp_own, s_without = sx_plain + fmin(sp_signed, sp_own);
                if (isfinite(s_with) && isfinite(s_without)) {
                    take = s_with < s_without && s_without - s_with >= 0.01 * sx_plain;
                    saving = s_without - s_with;
                }
            }
            if (take && (took < 0 || saving > took_saving)) { took = p; took_saving = saving; }
        }
        if (took >= 0) { after[x] = took; changed = 1; }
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

/* The second sample: the first block's windows laid over the later priced block */
typedef struct {
    int64_t   *sample[AURA_MAX_COLUMNS];
    uint8_t    is_flag[AURA_MAX_COLUMNS], is_key[AURA_MAX_COLUMNS], few[AURA_MAX_COLUMNS];
    PlanScreen scr;
    int        ok;
} PlanSample2;

/* plan column i on the second sample first (its choice becomes g_plan_alt; nothing else of it is kept), then on the
   first block's sample with the second stage */
static int plan_column_staged(AuraSchema *s, uint32_t i, int64_t mp, int64_t mc, int64_t win_p, int64_t *const *sample,
                              int64_t *const *group_counts, int snap_column, const uint8_t *is_flag,
                              const uint8_t *is_key, const uint8_t *few, const AuraMask column_deps[AURA_MAX_COLUMNS],
                              PlanScreen *scr, HistHT *ht, int64_t *r, uint8_t *ctx, PlanSample2 *s2) {
    PlanAlt alt;
    if (s2 && s2->ok && g_plan_scale) {
        AuraColumn keep = s->columns[i];
        PlanGain *gk = g_plan_gain;
        PlanScale *pk = g_plan_scale;
        g_plan_gain = NULL;
        g_plan_scale = NULL;
        /* its predictor only: the contexts come from the first sample's estimates (half the work) */
        if (s->columns[i].ctx_mode == AURA_CTX_AUTO) s->columns[i].ctx_mode = AURA_CTX_NONE;
        int rc = plan_column_unified(s, i, mp, mc, win_p, s2->sample, group_counts, snap_column, s2->is_flag, s2->is_key,
                                     s2->few, column_deps, &s2->scr, ht, r, ctx, NULL);
        const AuraColumn *sl = &s->columns[i];
        alt = (PlanAlt){sl->pred_op, sl->pred_param, sl->ref_a, sl->ref_b};
        s->columns[i] = keep;
        g_plan_gain = gk;
        g_plan_scale = pk;
        if (rc != AURA_OK) return rc;
        g_plan_alt = &alt;
    }
    int rc = plan_column_unified(s, i, mp, mc, win_p, sample, group_counts, snap_column, is_flag, is_key, few,
                                 column_deps, scr, ht, r, ctx, NULL);
    g_plan_alt = NULL;
    return rc;
}

/* aura_plan_auto with a reorder: when perm is not NULL and every column is AUTO without references (a writer
   that owns the column order: the typed writer), the planner may change the stored order; perm[new] = old, and
   the return tells whether it did (1). gain (optional): per column, what the planner priced. stated (optional): per
   column, 1 = the predictor is a stated relation: the planner keeps it and chooses its form and its context */
/* The planner's budget. A plan is made once, from a sample of the rows it is made for (the table's rows when it
   is planned, at most one block), and every unit of its work is one pass of one candidate over that sample: per
   column at most 23 estimates (the own-history forms, PLAN_SCREEN_KEEP screened ones, FOLLOW), 9 lanes priced with
   the coder, PLAN_CTX_KEEP context estimates and PLAN_CTX_TOPK context lanes priced, 62 passes; the relation
   order, FOLLOW's count and the typed writer's price of a float32 column (two plans on four times the sample)
   bring the worst case to about 150. The sample is one row in PLAN_SAMPLE_SHARE of the rows, so the whole search
   is bounded by about 150 / 16, under 10 passes over the table itself whatever its size (measured: 1.1 to 1.9
   passes per cell on tables of mixed columns, python/tests/test_write_cost.py): a table of 9,000 rows gets a
   search of 560 rows, not the 4,096 of a full block.
   DEBT(planner-constant): the share is a judgement, fixed by the sample a full block always had (4,096 rows of
   65,536, PLAN_SAMPLE_MAX: a larger table keeps exactly that search); PLAN_SAMPLE_MIN keeps enough rows for the
   lane coder's own minimums (128 rows before it looks for copies, 64 per coded stream) on a table that has them.
   Known effect: a lane's fixed header weighs more in a smaller sample, so a reference that saves a small lane
   looks a little better (a chain of dependent columns is about one column longer on a table of 16,000 rows). */
#define PLAN_SAMPLE_SHARE 16
#define PLAN_SAMPLE_MAX   4096
#define PLAN_SAMPLE_MIN   512
static int64_t plan_sample_rows(int64_t rows) {
    int64_t m = rows / PLAN_SAMPLE_SHARE;
    if (m < PLAN_SAMPLE_MIN) m = PLAN_SAMPLE_MIN;
    if (m > PLAN_SAMPLE_MAX) m = PLAN_SAMPLE_MAX;
    return m < rows ? m : rows;
}

/* scale_rows: the rows of cols the second stage may price on (the typed writer's held rows, else the first block;
   0: no second stage) */
/* table_rows: the rows the budget is taken from when they are more than the rows given (rows that follow the
   first block: INT64_MAX, a table of unknown size gets the full sample; the typed writer's price of one column
   on a part of the table: the table's rows), else 0 */
static int plan_auto_impl(AuraSchema *s, int64_t parent_rows, int64_t child_rows,
                          const int64_t *const *group_counts, const AuraColIn *cols, uint32_t *perm, int *reordered,
                          PlanGain *gain, const uint8_t *stated, int64_t table_rows, int64_t scale_rows) {
    if (reordered) *reordered = 0;
    if (!s || !cols) return AURA_ERR_ARGS;
    for (uint32_t i = 0; gain && i < s->num_columns; i++) { gain[i].own_bytes = gain[i].plan_bytes = -1.0; gain[i].rows = 0; }
    int64_t span_p = parent_rows < (int64_t)s->block_target ? parent_rows : (int64_t)s->block_target;
    int64_t mp = plan_sample_rows(table_rows > parent_rows ? table_rows : parent_rows);
    if (mp > span_p) mp = span_p;
    /* a sample that is a part of the rows is four windows spread over them (not their first rows: a session's
       open is not its day); a book's rows (groups) are replayed from the first, so its sample is the first rows */
    int64_t win_p = (s->num_groups == 0 && mp < span_p && mp >= 4) ? mp / 4 : 0;
    if (win_p > 0) mp = 4 * win_p;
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
    AuraMask column_deps[AURA_MAX_COLUMNS]; /* cleared below for this schema's columns (128 KB for all of them) */
    int      snap_column = -1, prc = AURA_OK;
    memset(column_deps, 0, sizeof(AuraMask) * s->num_columns);
    for (uint32_t i = 0; i < s->num_columns; i++) if (s->columns[i].column_flags & AURA_COL_SNAP_CLEAR) snap_column = (int)i;
    if (!cand_r || !ctx_s || hht_reserve(&ht, max_n) < 0) { free(cand_r); free(ctx_s); hht_free(&ht); return AURA_ERR_NOMEM; }

    for (uint32_t i = 0; i < s->num_columns && prc == AURA_OK; i++) {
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
                if (!e) { prc = AURA_ERR_NOMEM; break; }
                if (e->cnt++ == 0) distinct++;
            }
            hht_clear(&ht);
            is_key[i] = (uint8_t)(distinct >= 2 && distinct * 2 <= n);
            few[i] = (uint8_t)(distinct <= 2);
        }
    }

    /* the second stage's blocks: the first, and the last full block of the held rows when there are two or more */
    PlanScale *pscale = NULL;
    if (scale_rows > parent_rows) scale_rows = parent_rows;
    if (scale_rows > mp && s->num_groups == 0 && prc == AURA_OK) {
        pscale = (PlanScale *)calloc(1, sizeof(PlanScale));
        if (!pscale) prc = AURA_ERR_NOMEM;
        else {
            int64_t B = (int64_t)s->block_target;
            pscale->s = s;
            pscale->cols = cols;
            pscale->cmap = NULL; /* perm once the planner reorders the columns */
            pscale->off[0] = 0;
            pscale->len[0] = scale_rows < B ? scale_rows : B;
            pscale->wt[0] = 1.0;
            pscale->nblk = 1;
            if (scale_rows >= 2 * B) {
                int64_t nb = scale_rows / B;
                pscale->off[1] = (nb - 1) * B;
                pscale->len[1] = B;
                pscale->wt[1] = (double)(scale_rows - B) / (double)B;
                pscale->nblk = 2;
            } else {
                pscale->wt[0] = (double)scale_rows / (double)pscale->len[0];
            }
            pscale->rows = scale_rows;
            if (scale_budget(pscale) < 2) { free(pscale); pscale = NULL; } /* not one alternative affordable */
        }
    }

    /* the second sample: the same windows over the later priced block, with its own flags and screen */
    PlanSample2 *s2 = NULL;
    if (pscale && pscale->nblk == 2 && prc == AURA_OK) {
        s2 = (PlanSample2 *)calloc(1, sizeof(PlanSample2));
        if (!s2) prc = AURA_ERR_NOMEM;
        for (uint32_t i = 0; s2 && i < s->num_columns && prc == AURA_OK; i++) {
            const AuraColumn *sl = &s->columns[i];
            if (sl->phys_kind == AURA_KIND_BYTES16 || mp <= 0) continue;
            const AuraColIn *in = &cols[i]; /* the caller's order: the relation order comes after */
            int64_t *v = (int64_t *)malloc(sizeof(int64_t) * (size_t)mp);
            if (!v) { prc = AURA_ERR_NOMEM; break; }
            int nw = win_p > 0 ? 4 : 1;
            int64_t wl = win_p > 0 ? win_p : mp;
            for (int w = 0; w < nw; w++) {
                int64_t off = pscale->off[1] + (nw > 1 ? (int64_t)w * (pscale->len[1] - wl) / 3 : 0);
                (void)extract_col_i64(sl, in, off, wl, v + w * wl);
                if ((sl->column_flags & AURA_COL_NULLABLE) && in->nulls) null_fill(v + w * wl, in->nulls + off, wl, 1);
            }
            s2->sample[i] = v;
            int flg = 1;
            for (int64_t k = 0; k < mp && flg; k++) flg = (uint64_t)v[k] <= 1;
            s2->is_flag[i] = (uint8_t)flg;
            hht_clear(&ht);
            int64_t distinct = 0;
            for (int64_t k = 0; k < mp && distinct * 2 <= mp; k++) {
                HistEnt *e = hht_insert(&ht, (uint64_t)v[k]);
                if (!e) { prc = AURA_ERR_NOMEM; break; }
                if (e->cnt++ == 0) distinct++;
            }
            hht_clear(&ht);
            s2->is_key[i] = (uint8_t)(distinct >= 2 && distinct * 2 <= mp);
            s2->few[i] = (uint8_t)(distinct <= 2);
        }
    }

    g_plan_scale = pscale; /* the relation order prices its pairs on the blocks too */
    int may_reorder = perm && s->num_groups == 0 && s->num_columns > 1;
    for (uint32_t i = 0; i < s->num_columns && may_reorder; i++) {
        const AuraColumn *sl = &s->columns[i];
        if (sl->pred_op != AURA_OP_AUTO || sl->ctx_mode != AURA_CTX_AUTO || sl->ref_a != AURA_NO_COLUMN ||
            sl->ref_b != AURA_NO_COLUMN || sl->ctx_column != AURA_NO_COLUMN || sl->cond_column != AURA_NO_COLUMN ||
            (sl->column_flags & (AURA_COL_OMIT_WHEN_ZERO | AURA_COL_SNAP_CLEAR)))
            may_reorder = 0;
    }
    if (may_reorder && mp >= 4) {
        int ch = plan_relation_order(s, sample, few, is_flag, s2 ? s2->sample : NULL, s2 ? s2->few : NULL, mp, win_p, perm);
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
                if (pscale) { /* the blocks' values follow the columns; the caller's columns keep their order */
                    for (int b = 0; b < pscale->nblk; b++) {
                        memcpy(os, pscale->x[b], sizeof(int64_t *) * nc);
                        for (uint32_t j = 0; j < nc; j++) pscale->x[b][j] = os[perm[j]];
                    }
                    pscale->cmap = perm;
                }
                if (s2) {
                    memcpy(os, s2->sample, sizeof(int64_t *) * nc);
                    memcpy(ob, s2->few, nc); memcpy(ob + nc, s2->is_flag, nc); memcpy(ob + 2 * (size_t)nc, s2->is_key, nc);
                    for (uint32_t j = 0; j < nc; j++) {
                        uint32_t o = perm[j];
                        s2->sample[j] = os[o];
                        s2->few[j] = ob[o]; s2->is_flag[j] = ob[nc + o]; s2->is_key[j] = ob[2 * (size_t)nc + o];
                    }
                }
            }
            free(oc); free(os); free(ob);
        }
    }

    /* the sketches of the column planner's screens, in the stored order */
    PlanScreen scr;
    if (plan_screen_init(s, sample, is_key, mp, mc, win_p, &scr) < 0 && prc == AURA_OK) prc = AURA_ERR_NOMEM;
    if (s2 && prc == AURA_OK) {
        if (plan_screen_init(s, s2->sample, s2->is_key, mp, mc, win_p, &s2->scr) < 0) prc = AURA_ERR_NOMEM;
        else s2->ok = 1;
    }
    int child_px_idx = -1;
    int primary_child_qty = -1;

    g_plan_scale = pscale;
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

        if (sl->pred_op != AURA_OP_AUTO && stated && stated[i] && sl->ctx_mode == AURA_CTX_AUTO) {
            g_plan_gain = gain ? &gain[i] : NULL;
            if (prc == AURA_OK) prc = plan_column_staged(s, i, mp, mc, win_p, sample, (int64_t *const *)group_counts,
                                                         snap_column, is_flag, is_key, few, column_deps, &scr, &ht, cand_r, ctx_s, s2);
            g_plan_gain = NULL;
            if (gain) gain[i].own_bytes = -1.0; /* a stated predictor was not priced against the column alone */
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
            g_plan_gain = gain ? &gain[i] : NULL;
            if (prc == AURA_OK) prc = plan_column_staged(s, i, mp, mc, win_p, sample, (int64_t *const *)group_counts,
                                                         snap_column, is_flag, is_key, few, column_deps, &scr, &ht, cand_r, ctx_s, s2);
            g_plan_gain = NULL;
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
                                           column_deps, &scr, &ht, cand_r, ctx_s);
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

        g_plan_gain = gain ? &gain[i] : NULL;
        if (prc == AURA_OK) prc = plan_column_staged(s, i, mp, mc, win_p, sample, (int64_t *const *)group_counts,
                                                     snap_column, is_flag, is_key, few, column_deps, &scr, &ht, cand_r, ctx_s, s2);
        g_plan_gain = NULL;
        column_deps[i] = cand_deps_mask(i, sl->ref_a, sl->ref_b, sl->ctx_column, column_deps);
    }

    g_plan_scale = NULL;
    if (s2) {
        if (s2->ok) plan_screen_free(&s2->scr);
        for (uint32_t i = 0; i < s->num_columns; i++) free(s2->sample[i]);
        free(s2);
    }
    if (pscale) { scale_free(pscale); free(pscale); }
    plan_screen_free(&scr);
    for (uint32_t i = 0; i < s->num_columns; i++) free(sample[i]);
    free(cand_r);
    free(ctx_s);
    hht_free(&ht);
    return prc;
}

int aura_plan_auto(AuraSchema *s, int64_t parent_rows, int64_t child_rows,
                   const int64_t *const *group_counts, const AuraColIn *cols) {
    return plan_auto_impl(s, parent_rows, child_rows, group_counts, cols, NULL, NULL, NULL, NULL, 0, 0);
}
