/* read_surface.c: the reader surface for bindings: aura_read and aura_scan_* (typed results in buffers the
   result owns), the time-window conversion (aura_read's start / end), file facts (aura_file_info, column order,
   time range, code names) and the text of a refused open (aura_last_error after aura_file_open_*).
   A binding converts its arguments, calls one of these and wraps the buffers; everything about how a column is
   stored (kinds, scales, bit lanes, exceptions, text forms, dictionaries, the time column's order) is applied here.
   May call: everything before it (util, container, reader, threading).
   docs/SPEC.md: 1.3, 11.1-11.4. Included by the unity file csrc/aura.c. */

/* ---- Small helpers ------------------------------------------------------------------------------------ */
static void *rs_alloc(size_t n) { /* 64-byte aligned (cache lines, AVX-512 loads), never NULL for n = 0 */
    return aligned_alloc(64, (n + 63) / 64 * 64 + 64);
}
/* The same from the caller's allocator (AuraReadOptions.allocator; NULL: the C library): every buffer that can
   end up in a result, and its free */
static void *ra_alloc(const AuraAllocator *a, size_t n) {
    return a ? a->alloc(a->ctx, (n + 63) / 64 * 64 + 64) : rs_alloc(n);
}
static void ra_free(const AuraAllocator *a, void *p) {
    if (!p) return;
    if (a) a->free(a->ctx, p);
    else free(p);
}

static size_t dec_elem_size(const AuraColumn *sl) {
    switch (sl->phys_kind) {
    case AURA_KIND_BOOL: return 1;
    case AURA_KIND_STR: return 4;
    case AURA_KIND_BYTES16: return 16;
    default: return 8;
    }
}

/* float16 bits as the equal double; a NaN keeps its payload in the top mantissa bits (quiet) */
static double half_to_double(uint16_t h) {
    int e = (h >> 10) & 0x1F, m = h & 0x3FF;
    if (e == 31 && m) {
        uint64_t u = ((uint64_t)(h >> 15) << 63) | (0x7FF8ULL << 48) | ((uint64_t)m << 42);
        double d;
        memcpy(&d, &u, 8);
        return d;
    }
    double v = e == 0 ? ldexp((double)m, -24) : e == 31 ? INFINITY : ldexp((double)(m | 0x400), e - 25);
    return (h & 0x8000) ? -v : v;
}

static double bits_f64(int64_t v) { double d; memcpy(&d, &v, 8); return d; }

/* float32 from a double that was widened from one (decimal float32 columns): bit exact, NaN payloads kept (a
   plain conversion would quiet a signaling NaN) */
static inline uint32_t f64_to_f32_bits(double d) {
    uint64_t u;
    memcpy(&u, &d, 8);
    if ((u & 0x7FF0000000000000ULL) == 0x7FF0000000000000ULL && (u & 0x000FFFFFFFFFFFFFULL))
        return (uint32_t)((u >> 32) & 0x80000000u) | 0x7F800000u | (uint32_t)((u >> 29) & 0x7FFFFFu);
    float f = (float)d;
    uint32_t b;
    memcpy(&b, &f, 4);
    return b;
}

/* float32 bits as the equal double; a NaN keeps its payload (widened on the bits, never quieted) */
static inline double f32_bits_to_double(uint32_t b) {
    if ((b & 0x7F800000u) == 0x7F800000u && (b & 0x7FFFFFu)) {
        uint64_t u = ((uint64_t)(b >> 31) << 63) | 0x7FF0000000000000ULL | ((uint64_t)(b & 0x7FFFFFu) << 29);
        double d;
        memcpy(&d, &u, 8);
        return d;
    }
    float f;
    memcpy(&f, &b, 4);
    return (double)f;
}

/* ---- Names for `aura info` ---------------------------------------------------------------------------- */
const char *aura_code_name(int what, int code) {
    static const char *const kinds[] = {"int64", "float64", "bool", "bytes16", "str"};
    static const char *const preds[] = {"raw", "step", "grid", "signed_step", "flip", "diff", "diff_prev", "clamp_hi",
                                        "clamp_lo", "product", "ladder", "state", "key_step", "key_state",
                                        "delta_diff", "float_expr", "follow"};
    static const char *const ctxs[] = {"none", "zero2", "dt6", "dt_flip4", "sign3", "depth8", "price_path5"};
    static const char *const forms[] = {"dictionary", "int", "template", "uuid"};
    switch (what) {
    case AURA_NAME_TYPE: return code >= 0 && code < AURA_T_COUNT ? LT_NAMES[code] : "?";
    case AURA_NAME_KIND: return code >= 0 && code <= AURA_KIND_STR ? kinds[code] : "?";
    case AURA_NAME_PRED:
        if (code == AURA_OP_AUTO) return "auto";
        return code >= 0 && code <= AURA_OP_FOLLOW ? preds[code] : "?";
    case AURA_NAME_CTX:
        if (code == AURA_CTX_AUTO) return "auto";
        return code >= 0 && code <= AURA_CTX_PRICE_PATH5 ? ctxs[code] : "?";
    case AURA_NAME_TEXT_FORM: return code >= 0 && code <= AURA_TEXT_UUID ? forms[code] : "?";
    default: return "?";
    }
}

/* ---- File facts ---------------------------------------------------------------------------------------- */
int aura_file_order(const AuraFile *f, uint32_t *out) {
    if (!f || !out) return AURA_ERR_ARGS;
    const uint32_t nc = f->schema.num_columns, npos = nc + f->schema.num_derived;
    if (npos == nc) {
        for (uint32_t i = 0; i < nc; i++) out[f->schema.columns[i].position] = i;
        return AURA_OK;
    }
    /* positions also count the derived columns (7.9): the stored ones in their order */
    uint32_t *at = (uint32_t *)malloc(sizeof(uint32_t) * npos);
    if (!at) return AURA_ERR_NOMEM;
    for (uint32_t p = 0; p < npos; p++) at[p] = UINT32_MAX;
    for (uint32_t i = 0; i < nc; i++) at[f->schema.columns[i].position] = i;
    for (uint32_t p = 0, k = 0; p < npos; p++) if (at[p] != UINT32_MAX) out[k++] = at[p];
    free(at);
    return AURA_OK;
}

/* The time column's values as doubles (float orders) or exact integers (integer orders) */
typedef struct {
    int     ts;      /* stored index, -1 none */
    int     order;   /* AURA_ORDER_* */
    int     isf;     /* compared as doubles: raw double, float32 / float16 bits, ticks of a scaled double */
    double  p10;     /* scaled double: 10^scale */
} TsInfo;

static TsInfo ts_info(const AuraFile *f) {
    TsInfo t = {f->schema.ts_column, AURA_ORDER_INT64, 0, 1.0};
    if (t.ts < 0) return t;
    const AuraColumn *c = &f->schema.columns[t.ts];
    t.order = ts_resolve_order(f, AURA_ORDER_AUTO);
    t.isf = t.order == AURA_ORDER_F64 || t.order == AURA_ORDER_F32 || t.order == AURA_ORDER_F16 ||
            c->phys_kind == AURA_KIND_FLOAT64;
    if (c->phys_kind == AURA_KIND_FLOAT64 && c->scale != 255) t.p10 = pow(10.0, c->scale);
    return t;
}

/* A stored time value in the column's own domain */
static double ts_stored_f(const TsInfo *t, int64_t v) {
    switch (t->order) {
    case AURA_ORDER_F64: return bits_f64(v);
    case AURA_ORDER_F32: { uint32_t b = (uint32_t)v; float x; memcpy(&x, &b, 4); return (double)x; }
    case AURA_ORDER_F16: return half_to_double((uint16_t)v);
    default: return (double)v / t->p10; /* ticks of a scaled double (the decoder's own conversion) */
    }
}

static AuraValue ts_value_of(const TsInfo *t, int64_t v) {
    AuraValue o;
    memset(&o, 0, sizeof o);
    if (t->isf) { o.kind = AURA_V_FLOAT; o.f = ts_stored_f(t, v); }
    else if (t->order == AURA_ORDER_UINT64) { o.kind = AURA_V_UINT; o.u = (uint64_t)v; }
    else { o.kind = AURA_V_INT; o.i = v; }
    return o;
}

/* Smallest and largest non-null, non-NaN time of block b as stored values: 1, 0 (none), or an error */
static int block_range(const AuraFile *f, const TsInfo *t, int64_t b, int64_t *mn, int64_t *mx) {
    int64_t lo, hi;
    int r = ts_block_keys(f, t->order, b, 3, &lo, &hi);
    if (r > 0) { *mn = ts_unkey(t->order, lo); *mx = ts_unkey(t->order, hi); }
    return r;
}

/* The unit a plain integer or float time column counts, guessed from the first block's smallest time: values
   below 1e11 are seconds, below 1e14 milliseconds, below 1e17 microseconds, else nanoseconds (right for every
   time after 1973); AURA_UNIT_MS when no block has a time. */
static int ts_guess_unit(const AuraFile *f, const TsInfo *t, int *unit) {
    for (int64_t b = 0; b < f->nblocks; b++) {
        int64_t mn, mx;
        int r = block_range(f, t, b, &mn, &mx);
        if (r < 0) return r;
        if (!r) continue;
        double a;
        if (t->isf) {
            a = fabs(ts_stored_f(t, mn));
            if (!isfinite(a)) continue;
        } else {
            a = t->order == AURA_ORDER_UINT64 ? (double)(uint64_t)mn : fabs((double)mn);
        }
        *unit = a < 1e11 ? AURA_UNIT_S : a < 1e14 ? AURA_UNIT_MS : a < 1e17 ? AURA_UNIT_US : AURA_UNIT_NS;
        return AURA_OK;
    }
    *unit = AURA_UNIT_MS;
    return AURA_OK;
}

/* The unit of the time column: its type's (timestamps, date64 = ms), days (date32, AURA_UNIT_DAY), or guessed */
#define AURA_UNIT_DAY_ 4
static int ts_unit(const AuraFile *f, const TsInfo *t, int *unit) {
    const AuraLogical *lg = &f->schema.columns[t->ts].logical;
    if (lg->type == AURA_T_TIMESTAMP) { *unit = lg->unit; return AURA_OK; }
    if (lg->type == AURA_T_DATE64) { *unit = AURA_UNIT_MS; return AURA_OK; }
    if (lg->type == AURA_T_DATE32) { *unit = AURA_UNIT_DAY_; return AURA_OK; }
    return ts_guess_unit(f, t, unit);
}

int aura_file_info(const AuraFile *f, AuraFileInfo *out) {
    if (!f || !out) return AURA_ERR_ARGS;
    memset(out, 0, sizeof *out);
    out->ncolumns = f->schema.num_columns;
    out->rows = f->tot_parent;
    out->level_rows = f->tot_child;
    out->blocks = f->nblocks;
    out->groups = f->schema.num_groups;
    out->file_bytes = f->len;
    out->block_rows = f->schema.block_target;
    out->time_column = f->schema.ts_column;
    out->time_unit = 255;
    if (f->schema.ts_column < 0) return AURA_OK;
    TsInfo t = ts_info(f);
    const AuraLogical *lg = &f->schema.columns[t.ts].logical;
    int unit = 255, rc = AURA_OK;
    if (lg->type == AURA_T_TIMESTAMP || lg->type == AURA_T_DATE64 || lg->type == AURA_T_DATE32) rc = ts_unit(f, &t, &unit);
    else if (!t.isf) rc = ts_guess_unit(f, &t, &unit);
    if (rc != AURA_OK) return rc;
    out->time_unit = (uint8_t)unit;
    int got = 0;
    double flo = 0, fhi = 0;
    int64_t slo = 0, shi = 0;
    for (int64_t b = 0; b < f->nblocks; b++) {
        int64_t mn, mx;
        int r = block_range(f, &t, b, &mn, &mx);
        if (r < 0) return r;
        if (!r) continue;
        if (t.isf) {
            double a = ts_stored_f(&t, mn), z = ts_stored_f(&t, mx);
            if (!got || a < flo) flo = a;
            if (!got || z > fhi) fhi = z;
        } else if (t.order == AURA_ORDER_UINT64) {
            if (!got || (uint64_t)mn < (uint64_t)slo) slo = mn;
            if (!got || (uint64_t)mx > (uint64_t)shi) shi = mx;
        } else {
            if (!got || mn < slo) slo = mn;
            if (!got || mx > shi) shi = mx;
        }
        got = 1;
    }
    out->has_time_range = (uint8_t)got;
    if (got) {
        if (t.isf) {
            out->time_min.kind = out->time_max.kind = AURA_V_FLOAT;
            out->time_min.f = flo;
            out->time_max.f = fhi;
        } else {
            out->time_min = ts_value_of(&t, slo);
            out->time_max = ts_value_of(&t, shi);
        }
    }
    return AURA_OK;
}

/* ---- Time windows: start / end values to bounds in the time column's domain ---------------------------------
   Both bounds are inclusive; a value between two values the column can hold is rounded toward the range (a start
   up, an end down). Integer-valued columns (ints, dates, timestamps) compare exact integers; float columns (raw
   doubles, float32 / float16 bit lanes, ticks of a scaled double) compare doubles. A date as the end means the
   whole day. Null and NaN times are in no window. */
typedef __int128 i128;
typedef struct {
    int    set;
    i128   i;   /* integer columns */
    double d;   /* float columns */
} Bound;
typedef struct {
    int     active; /* a bound is set */
    int     empty;  /* no row can be in the window */
    TsInfo  t;
    Bound   lo, hi;
    int64_t ilo, ihi; /* clamped integer bounds (uint64 columns: their bits) */
} Window;

static i128 floordiv128(i128 a, i128 b) { i128 q = a / b; return (a % b != 0 && ((a < 0) != (b < 0))) ? q - 1 : q; }
static i128 ceildiv128(i128 a, i128 b) { return -floordiv128(-a, b); }

typedef unsigned __int128 u128;

static int bits128(u128 x) {
    uint64_t hi = (uint64_t)(x >> 64), lo = (uint64_t)x;
    return hi ? 128 - __builtin_clzll(hi) : lo ? 64 - __builtin_clzll(lo) : 0;
}

/* sign of a - n / D for a finite double a > 0, an integer n > 0 and D > 0, on magnitudes only (no shift of a
   negative number) */
static int cmp_pos(double a, u128 n, u128 D) {
    int e;
    double fr = frexp(a, &e); /* a = fr * 2^e, 0.5 <= fr < 1 */
    u128 lhs = (u128)(uint64_t)ldexp(fr, 53) * D; /* a * D = lhs * 2^(e - 53); D < 2^64 here */
    e -= 53;
    if (e >= 0) {
        if (bits128(lhs) + e > 127) return 1; /* a * D >= 2^127 > n */
        lhs <<= e;
        return lhs > n ? 1 : lhs < n ? -1 : 0;
    }
    int sh = -e;
    if (bits128(n) + sh <= 127) {
        u128 rhs = n << sh;
        return lhs > rhs ? 1 : lhs < rhs ? -1 : 0;
    }
    /* compare lhs with n * 2^sh by shifting lhs right instead; the bits shifted out decide a tie */
    if (sh >= 128) return lhs ? (n ? -1 : 1) : -1;
    u128 q = lhs >> sh, rest = lhs - (q << sh);
    if (q != n) return q > n ? 1 : -1;
    return rest ? 1 : 0;
}

/* sign of d - N/D (D > 0), exactly */
static int cmp_dbl_rat(double d, i128 N, i128 D) {
    if (isinf(d)) return d > 0 ? 1 : -1;
    int sd = (d > 0) - (d < 0), sn = (N > 0) - (N < 0);
    if (sd != sn) return sd > sn ? 1 : -1;
    if (sd == 0) return 0;
    u128 n = sn > 0 ? (u128)N : (u128)0 - (u128)N;
    int c = cmp_pos(fabs(d), n, (u128)D);
    return sd > 0 ? c : -c;
}

/* The double next to N/D on the side of the range: the smallest double >= N/D (up), the largest <= N/D */
static double rat_toward(i128 N, i128 D, int up) {
    double d = (double)N / (double)D;
    for (int k = 0; k < 4 && cmp_dbl_rat(d, N, D) * (up ? 1 : -1) < 0; k++) d = nextafter(d, up ? INFINITY : -INFINITY);
    for (int k = 0; k < 4; k++) {
        double p = nextafter(d, up ? -INFINITY : INFINITY);
        if (cmp_dbl_rat(p, N, D) * (up ? 1 : -1) >= 0) d = p; else break;
    }
    return d;
}

/* days from 1970-01-01 of a proleptic Gregorian date (Howard Hinnant's days_from_civil) */
static int64_t days_from_civil(int64_t y, int m, int d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static int dig(const char *s, int64_t n, int64_t at, int cnt, int *v) {
    if (at + cnt > n) return 0;
    int x = 0;
    for (int k = 0; k < cnt; k++) {
        char c = s[at + k];
        if (c < '0' || c > '9') return 0;
        x = x * 10 + (c - '0');
    }
    *v = x;
    return 1;
}

/* ISO 8601: YYYY-MM-DD, optionally followed by T or a space, HH:MM[:SS[.fraction]] and a zone (Z, +HH:MM, +HHMM,
   +HH; none = UTC). Fraction digits beyond the ninth are dropped. 1 with *ns since the epoch and *date_only, 0 for
   text that is not one. */
static int parse_iso(const char *s0, int64_t n0, i128 *ns, int *date_only) {
    int64_t a = 0, n = n0;
    while (a < n && (s0[a] == ' ' || s0[a] == '\t')) a++;
    while (n > a && (s0[n - 1] == ' ' || s0[n - 1] == '\t')) n--;
    const char *s = s0 + a;
    n -= a;
    int y, mo, d, hh = 0, mi = 0, ss = 0;
    if (!dig(s, n, 0, 4, &y) || n < 10 || s[4] != '-' || !dig(s, n, 5, 2, &mo) || s[7] != '-' || !dig(s, n, 8, 2, &d))
        return 0;
    static const int mdays[12] = {31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    if (mo < 1 || mo > 12 || d < 1 || d > mdays[mo - 1] || (mo == 2 && d == 29 && !leap) || y < 1) return 0;
    i128 days = days_from_civil(y, mo, d);
    *date_only = n == 10;
    int64_t frac = 0, off = 0;
    int64_t p = 10;
    if (n > 10) {
        if (s[10] != 'T' && s[10] != ' ' && s[10] != 't') return 0;
        if (!dig(s, n, 11, 2, &hh) || n < 16 || s[13] != ':' || !dig(s, n, 14, 2, &mi)) return 0;
        p = 16;
        if (p < n && s[p] == ':') {
            if (!dig(s, n, 17, 2, &ss)) return 0;
            p = 19;
            if (p < n && (s[p] == '.' || s[p] == ',')) {
                p++;
                int64_t k = 0;
                if (p >= n || s[p] < '0' || s[p] > '9') return 0;
                while (p < n && s[p] >= '0' && s[p] <= '9') {
                    if (k < 9) { frac = frac * 10 + (s[p] - '0'); k++; }
                    p++;
                }
                for (; k < 9; k++) frac *= 10;
            }
        }
        if (hh > 23 || mi > 59 || ss > 59) return 0;
        if (p < n) {
            if ((s[p] == 'Z' || s[p] == 'z') && p + 1 == n) {
                p++;
            } else if (s[p] == '+' || s[p] == '-') {
                int sg = s[p] == '-' ? -1 : 1, oh, om = 0;
                if (!dig(s, n, p + 1, 2, &oh)) return 0;
                int64_t q = p + 3;
                if (q < n && s[q] == ':') q++;
                if (q < n) { if (!dig(s, n, q, 2, &om)) return 0; q += 2; }
                if (q != n || oh > 23 || om > 59) return 0;
                off = sg * (oh * 3600 + om * 60);
                p = n;
            } else {
                return 0;
            }
        }
    }
    if (p != n) return 0;
    *ns = ((days * 86400 + hh * 3600 + mi * 60 + ss - off) * (i128)1000000000) + frac;
    return 1;
}

static const char *const BOUND_NAME[2] = {"end", "start"};

/* One bound: `up` for the start */
static int window_bound(const AuraFile *f, Window *W, const AuraValue *v, int up) {
    const char *what = BOUND_NAME[up];
    Bound *b = up ? &W->lo : &W->hi;
    if (!v || v->kind == AURA_V_NONE) return AURA_OK;
    if (W->t.ts < 0)
        return terr(AURA_ERR_SCHEMA, "%s= was given but this file has no time column to filter on (write it with "
                                     "ts='<column>' to enable time-range reads)", what);
    const int isf = W->t.isf;
    b->set = 1;
    if (v->kind == AURA_V_INT || v->kind == AURA_V_UINT) {
        i128 x = v->kind == AURA_V_INT ? (i128)v->i : (i128)v->u;
        if (isf) b->d = rat_toward(x, 1, up);
        else b->i = x;
        return AURA_OK;
    }
    if (v->kind == AURA_V_FLOAT) {
        if (!isfinite(v->f)) {
            char t[32];
            snprintf(t, sizeof t, "%s", isnan(v->f) ? "nan" : v->f > 0 ? "inf" : "-inf");
            return terr(AURA_ERR_ARGS, "%s=%s is not a time", what, t);
        }
        if (isf) { b->d = v->f; return AURA_OK; }
        double r = up ? ceil(v->f) : floor(v->f);
        b->i = fabs(r) >= 1.6e38 ? (r > 0 ? ((i128)1 << 126) : -((i128)1 << 126)) : (i128)r;
        return AURA_OK;
    }
    /* a moment: nanoseconds since the epoch; a date alone (or as text) at midnight, and as the end its whole day */
    i128 ns;
    int date_only = 0;
    if (v->kind == AURA_V_TIME) {
        ns = (i128)v->i * 1000000000 + v->nanos;
    } else if (v->kind == AURA_V_DATE) {
        ns = (i128)v->i * 86400 * 1000000000;
        date_only = 1;
    } else if (v->kind == AURA_V_TEXT) {
        if (!parse_iso(v->text, v->len, &ns, &date_only))
            return terr(AURA_ERR_ARGS, "cannot parse '%.*s' as a time; use ISO 8601 such as '2026-01-07T14:30:00Z', "
                                       "a datetime, or an integer in the column's own unit",
                        (int)(v->len > 200 ? 200 : v->len), v->text ? v->text : "");
    } else {
        return terr(AURA_ERR_ARGS, "%s= has an unknown value kind %d", what, v->kind);
    }
    int unit;
    int rc = ts_unit(f, &W->t, &unit);
    if (rc != AURA_OK) return rc;
    static const int64_t NS_PER[5] = {1000000000LL, 1000000LL, 1000LL, 1LL, 86400000000000LL};
    i128 D = NS_PER[unit];
    const int whole_day = date_only && !up;
    if (whole_day) ns += (i128)86400 * 1000000000; /* the next midnight, then the last value before it */
    if (isf) {
        double d = rat_toward(ns, D, up);
        if (whole_day && cmp_dbl_rat(d, ns, D) >= 0) d = nextafter(d, -INFINITY);
        b->d = d;
    } else {
        b->i = up ? ceildiv128(ns, D) : floordiv128(ns, D);
        if (whole_day && b->i * D >= ns) b->i -= 1;
    }
    return AURA_OK;
}

/* Bounds of a window, and the blocks [*b0, *b1) that may hold its rows (the span of the blocks whose time range
   meets it) */
/* Block b can hold a row of the window (by the block's smallest and largest time): 1, 0, or an error */
static int window_meets(const AuraFile *f, const Window *W, int64_t b) {
    int64_t mn, mx;
    int r = block_range(f, &W->t, b, &mn, &mx);
    if (r <= 0) return r;
    if (W->t.isf) return !(ts_stored_f(&W->t, mx) < W->lo.d) && !(ts_stored_f(&W->t, mn) > W->hi.d);
    if (W->t.order == AURA_ORDER_UINT64) return (uint64_t)mx >= (uint64_t)W->ilo && (uint64_t)mn <= (uint64_t)W->ihi;
    return mx >= W->ilo && mn <= W->ihi;
}

static int window_open(const AuraFile *f, const AuraValue *start, const AuraValue *end, Window *W, int64_t *b0,
                       int64_t *b1) {
    memset(W, 0, sizeof *W);
    W->t = ts_info(f);
    int rc = window_bound(f, W, start, 1);
    if (rc == AURA_OK) rc = window_bound(f, W, end, 0);
    if (rc != AURA_OK) return rc;
    *b0 = 0;
    *b1 = f->nblocks;
    W->active = W->lo.set || W->hi.set;
    if (!W->active) return AURA_OK;
    if (!W->t.isf) { /* clamp to what the column can hold: a bound beyond it bounds nothing, or leaves nothing */
        const i128 mn = W->t.order == AURA_ORDER_UINT64 ? 0 : (i128)INT64_MIN;
        const i128 mx = W->t.order == AURA_ORDER_UINT64 ? (i128)UINT64_MAX : (i128)INT64_MAX;
        if (W->lo.set) { if (W->lo.i < mn) W->lo.set = 0; else if (W->lo.i > mx) W->empty = 1; }
        if (W->hi.set) { if (W->hi.i > mx) W->hi.set = 0; else if (W->hi.i < mn) W->empty = 1; }
        if (W->t.order == AURA_ORDER_UINT64) {
            W->ilo = W->lo.set ? (int64_t)(uint64_t)W->lo.i : 0;
            W->ihi = W->hi.set ? (int64_t)(uint64_t)W->hi.i : -1;
        } else {
            W->ilo = W->lo.set ? (int64_t)W->lo.i : INT64_MIN;
            W->ihi = W->hi.set ? (int64_t)W->hi.i : INT64_MAX;
        }
        W->active = W->lo.set || W->hi.set;
    } else {
        if (!W->lo.set) W->lo.d = -INFINITY;
        if (!W->hi.set) W->hi.d = INFINITY;
    }
    if (W->empty) { *b0 = *b1 = 0; return AURA_OK; }
    if (!W->active) return AURA_OK;
    int64_t first = -1, last = -1;
    for (int64_t b = 0; b < f->nblocks; b++) {
        int meets = window_meets(f, W, b);
        if (meets < 0) return meets;
        if (meets) { if (first < 0) first = b; last = b; }
    }
    if (first < 0) { *b0 = *b1 = 0; W->empty = 1; }
    else { *b0 = first; *b1 = last + 1; }
    return AURA_OK;
}

/* The blocks of [b0, b1) that can hold a row of the window, one byte each (*run, the caller's to free; NULL when
   every one can). Times that are not in order (two days appended the later one first, a late snapshot) give a
   block whose range spans the others': the window's first and last block then lie far apart, and the blocks
   between them that cannot hold a row are not decoded (a window of 1% of the rows read half of such a file). */
static int window_runs(const AuraFile *f, const Window *W, int64_t b0, int64_t b1, uint8_t **run) {
    *run = NULL;
    if (!W->active || b1 - b0 < 3) return AURA_OK; /* the first and the last block of the span meet it */
    uint8_t *m = (uint8_t *)malloc((size_t)(b1 - b0));
    if (!m) return AURA_ERR_NOMEM;
    int all = 1;
    for (int64_t b = b0; b < b1; b++) {
        int meets = window_meets(f, W, b);
        if (meets < 0) { free(m); return meets; }
        m[b - b0] = (uint8_t)meets;
        all &= meets;
    }
    if (all) free(m);
    else *run = m;
    return AURA_OK;
}

/* keep[i] &= row i's time lies in the window (never a null or NaN time); returns the rows kept. `f64`: the
   column was decoded as doubles (else as stored int64) */
static int64_t window_rows(const Window *W, const void *vals, int f64, const uint8_t *nulls, int64_t n, uint8_t *keep) {
    int64_t cnt = 0;
    if (W->t.isf) {
        const double lo = W->lo.d, hi = W->hi.d;
        for (int64_t i = 0; i < n; i++) {
            double x = f64 ? ((const double *)vals)[i] : ts_stored_f(&W->t, ((const int64_t *)vals)[i]);
            uint8_t k = keep[i] & (uint8_t)(x >= lo) & (uint8_t)(x <= hi) & (uint8_t)!(nulls && nulls[i]);
            keep[i] = k;
            cnt += k;
        }
    } else if (W->t.order == AURA_ORDER_UINT64) {
        const uint64_t lo = (uint64_t)W->ilo, hi = (uint64_t)W->ihi;
        const uint64_t *v = (const uint64_t *)vals;
        for (int64_t i = 0; i < n; i++) {
            uint8_t k = keep[i] & (uint8_t)(v[i] >= lo) & (uint8_t)(v[i] <= hi) & (uint8_t)!(nulls && nulls[i]);
            keep[i] = k;
            cnt += k;
        }
    } else {
        const int64_t lo = W->ilo, hi = W->ihi;
        const int64_t *v = (const int64_t *)vals;
        for (int64_t i = 0; i < n; i++) {
            uint8_t k = keep[i] & (uint8_t)(v[i] >= lo) & (uint8_t)(v[i] <= hi) & (uint8_t)!(nulls && nulls[i]);
            keep[i] = k;
            cnt += k;
        }
    }
    return cnt;
}

/* The value of time column `column` (TIMESTAMP, DATE32, DATE64, TIME32, TIME64, DURATION) that the moment v is
   exactly (a duration for TIME and DURATION columns: AURA_V_TIME as seconds + nanos): 1 with *out, 0 when it lies
   between two values the column can hold (no row can equal it) */
int aura_file_time_ticks(const AuraFile *f, uint32_t column, const AuraValue *v, int64_t *out) {
    if (!f || !v || !out || column >= f->schema.num_columns) return AURA_ERR_ARGS;
    const AuraLogical *lg = &f->schema.columns[column].logical;
    int unit;
    switch (lg->type) {
    case AURA_T_TIMESTAMP: case AURA_T_TIME32: case AURA_T_TIME64: case AURA_T_DURATION: unit = lg->unit; break;
    case AURA_T_DATE64: unit = AURA_UNIT_MS; break;
    case AURA_T_DATE32: unit = AURA_UNIT_DAY_; break;
    default: return terr(AURA_ERR_ARGS, "column '%s' is not a time column", f->schema.columns[column].name);
    }
    i128 ns;
    int date_only = 0;
    if (v->kind == AURA_V_TIME) ns = (i128)v->i * 1000000000 + v->nanos;
    else if (v->kind == AURA_V_DATE) ns = (i128)v->i * 86400 * 1000000000;
    else if (v->kind == AURA_V_TEXT) {
        if (!parse_iso(v->text, v->len, &ns, &date_only))
            return terr(AURA_ERR_ARGS, "cannot parse '%.*s' as a time; use ISO 8601 such as '2026-01-07T14:30:00Z'",
                        (int)(v->len > 200 ? 200 : v->len), v->text ? v->text : "");
    } else if (v->kind == AURA_V_INT) { *out = v->i; return 1; }
    else return terr(AURA_ERR_ARGS, "a time value of an unknown kind %d", v->kind);
    static const int64_t NS_PER[5] = {1000000000LL, 1000000LL, 1000LL, 1LL, 86400000000000LL};
    i128 D = NS_PER[unit];
    if (ns % D) return 0;
    i128 q = ns / D;
    if (q < INT64_MIN || q > INT64_MAX) return 0;
    *out = (int64_t)q;
    return 1;
}

/* ---- Decoded rows: the stored values of the columns a read needs ------------------------------------------- */
typedef struct {
    uint32_t  ncols;
    int64_t   np, nc;          /* parent (message) and child (level) rows */
    int       ngroups;
    void    **data;            /* per stored column; NULL when not decoded */
    uint8_t **nulls;
    int64_t **hi;
    uint8_t  *form;            /* AuraColOut.out_is_f64 the column was decoded with */
    int64_t  *gc[AURA_MAX_GROUPS];
    int       owned;           /* the buffers belong to this struct (else to a scanner's ring) */
    const AuraAllocator *al;   /* where the buffers come from and go back to (NULL: the C library); the result
                                  they are handed to has the same */
} Dec;

static void dec_free(Dec *d) {
    if (d->owned) {
        for (uint32_t i = 0; i < d->ncols; i++) {
            if (d->data) ra_free(d->al, d->data[i]);
            if (d->nulls) ra_free(d->al, d->nulls[i]);
            if (d->hi) ra_free(d->al, d->hi[i]);
        }
        for (int g = 0; g < AURA_MAX_GROUPS; g++) ra_free(d->al, d->gc[g]);
    }
    free(d->data);
    free(d->nulls);
    free(d->hi);
    free(d->form);
    memset(d, 0, sizeof *d);
}

static int dec_init(Dec *d, uint32_t ncols, int ngroups) {
    memset(d, 0, sizeof *d);
    d->ncols = ncols;
    d->ngroups = ngroups;
    d->owned = 1;
    d->data = (void **)calloc(ncols, sizeof(void *));
    d->nulls = (uint8_t **)calloc(ncols, sizeof(uint8_t *));
    d->hi = (int64_t **)calloc(ncols, sizeof(int64_t *));
    d->form = (uint8_t *)calloc(ncols, 1);
    if (!d->data || !d->nulls || !d->hi || !d->form) { dec_free(d); return AURA_ERR_NOMEM; }
    return AURA_OK;
}

/* How a stored column is decoded for out_flags (AuraColOut.out_is_f64) */
static uint8_t decode_form(const AuraColumn *c, uint32_t flags) {
    if (c->phys_kind == AURA_KIND_FLOAT64) {
        if (c->scale == 255 || (c->column_flags & AURA_COL_EXCEPTIONS) || !(flags & AURA_OUT_TICKS)) return AURA_OUT_F64;
        return 0;
    }
    if (c->phys_kind == AURA_KIND_INT64 && c->logical.type == AURA_T_DECIMAL && (flags & AURA_OUT_DEC_F64) &&
        !(flags & AURA_OUT_TICKS))
        return AURA_OUT_F64;
    return 0;
}

/* Decode the columns of `want` on the runs of blocks with run[b - b0] set, into fresh buffers of d (rows of the
   blocks that are left out are not there) */
static int dec_read(const AuraFile *f, int64_t b0, int64_t b1, const uint8_t *run, const AuraMask *want,
                    uint32_t flags, int bitmaps, int nthreads, int verify_crc, Dec *d) {
    const AuraSchema *s = &f->schema;
    int64_t np = 0, nc = 0;
    for (int64_t b = b0; b < b1; b++)
        if (!run || run[b - b0]) { np += f->blocks[b].parent_rows; nc += f->blocks[b].child_rows; }
    d->np = np;
    d->nc = nc;
    AuraColOut *outs = (AuraColOut *)calloc(s->num_columns, sizeof(AuraColOut));
    if (!outs) return AURA_ERR_NOMEM;
    int rc = AURA_OK;
    for (uint32_t i = 0; i < s->num_columns && rc == AURA_OK; i++) {
        if (!mask_has(want, i)) continue;
        const AuraColumn *c = &s->columns[i];
        int64_t n = c->axis ? nc : np;
        d->form[i] = decode_form(c, flags);
        /* Arrow bitmaps straight from the decoder (whole rows, no selection, every block but the last a multiple
           of 8 rows: bitmaps), except for text, whose builder takes null bytes */
        const int bm = ((bitmaps >> c->axis) & 1) && !c->text_form && c->phys_kind != AURA_KIND_STR;
        /* not with AURA_OUT_BOOL_BYTES: the caller asked for a byte per row, whatever the validity is */
        if (bm && c->logical.type == AURA_T_BOOL && !(flags & AURA_OUT_BOOL_BYTES)) d->form[i] |= AURA_OUT_BITMAP_VALS;
        if (bm && (c->column_flags & AURA_COL_NULLABLE)) d->form[i] |= AURA_OUT_BITMAP_NULLS;
        d->data[i] = ra_alloc(d->al, (d->form[i] & AURA_OUT_BITMAP_VALS) ? (size_t)(n + 7) / 8 : dec_elem_size(c) * (size_t)n);
        if (!d->data[i]) rc = AURA_ERR_NOMEM;
        size_t nb = (d->form[i] & AURA_OUT_BITMAP_NULLS) ? (size_t)(n + 7) / 8 : (size_t)n;
        if ((c->column_flags & AURA_COL_NULLABLE) && !(d->nulls[i] = (uint8_t *)ra_alloc(d->al, nb))) rc = AURA_ERR_NOMEM;
        if (col_has_words(c) && !(d->form[i] & AURA_OUT_F64) && !(d->hi[i] = (int64_t *)ra_alloc(d->al, 8 * (size_t)n))) rc = AURA_ERR_NOMEM;
    }
    for (int g = 0; g < s->num_groups && rc == AURA_OK; g++)
        if (!(d->gc[g] = (int64_t *)ra_alloc(d->al, 8 * (size_t)np))) rc = AURA_ERR_NOMEM;
    for (uint32_t i = 0; i < s->num_columns; i++) {
        if (!mask_has(want, i)) continue;
        outs[i].data = d->data[i];
        outs[i].nulls = d->nulls[i];
        outs[i].hi = d->hi[i];
        outs[i].out_is_f64 = d->form[i];
    }
    if (rc == AURA_OK && !run) {
        rc = aura_file_read_blocks(f, b0, b1, want, outs, s->num_groups ? d->gc : NULL, nthreads, verify_crc);
    } else if (rc == AURA_OK) {
        /* the chosen blocks, one after the other in the buffers */
        int64_t n = 0;
        int64_t *list = (int64_t *)malloc(sizeof(int64_t) * (size_t)(b1 > b0 ? b1 - b0 : 1));
        if (!list) rc = AURA_ERR_NOMEM;
        for (int64_t b = b0; b < b1 && list; b++) if (run[b - b0]) list[n++] = b;
        if (rc == AURA_OK) rc = read_block_list(f, list, n, want, outs, s->num_groups ? d->gc : NULL, nthreads, verify_crc);
        free(list);
    }
    free(outs);
    return rc;
}

/* ---- Results ------------------------------------------------------------------------------------------- */
struct AuraResult {
    uint32_t      ncols;
    AuraArrayOut *cols;
    char        **names;
    void        **mem;        /* every buffer the result owns */
    uint32_t      nmem, capmem;
    int64_t       rows;
    int           ngroups;
    int64_t      *counts[AURA_MAX_GROUPS];
    uint8_t      *groups;
    int64_t       b0, b1;
    AuraAllocator al;         /* a copy of the caller's allocator (has_al), which every buffer of mem came from */
    int           has_al;
};
static inline const AuraAllocator *res_al(const AuraResult *r) { return r->has_al ? &r->al : NULL; }

static int res_own(AuraResult *r, void *p) {
    if (!p) return AURA_ERR_NOMEM;
    if (r->nmem == r->capmem) {
        uint32_t cap = r->capmem ? 2 * r->capmem : 16;
        void **m = (void **)realloc(r->mem, sizeof(void *) * cap);
        if (!m) { ra_free(res_al(r), p); return AURA_ERR_NOMEM; }
        r->mem = m;
        r->capmem = cap;
    }
    r->mem[r->nmem++] = p;
    return AURA_OK;
}

static void *res_alloc(AuraResult *r, size_t n) {
    void *p = ra_alloc(res_al(r), n);
    return res_own(r, p) == AURA_OK ? p : NULL;
}

void aura_result_free(AuraResult *r) {
    if (!r) return;
    for (uint32_t k = 0; k < r->nmem; k++) ra_free(res_al(r), r->mem[k]);
    free(r->mem);
    if (r->names) for (uint32_t k = 0; k < r->ncols; k++) free(r->names[k]);
    free(r->names);
    free(r->cols);
    free(r);
}

int64_t aura_result_rows(const AuraResult *r) { return r ? r->rows : 0; }
uint32_t aura_result_ncolumns(const AuraResult *r) { return r ? r->ncols : 0; }
const AuraArrayOut *aura_result_column(const AuraResult *r, uint32_t i) {
    return r && i < r->ncols ? &r->cols[i] : NULL;
}
const int64_t *aura_result_level_counts(const AuraResult *r, uint32_t g) {
    return r && (int)g < r->ngroups ? r->counts[g] : NULL;
}
const uint8_t *aura_result_groups(const AuraResult *r) { return r ? r->groups : NULL; }
void aura_result_blocks(const AuraResult *r, int64_t *b0, int64_t *b1) {
    if (b0) *b0 = r ? r->b0 : 0;
    if (b1) *b1 = r ? r->b1 : 0;
}

/* A buffer of d handed to the result without a copy */
static void *steal(AuraResult *r, void **slot) {
    void *p = *slot;
    *slot = NULL;
    return res_own(r, p) == AURA_OK ? p : NULL;
}

/* Bytes to an LSB-first bitmap, 8 rows per step: bit k is (b[k] != 0), or (b[k] == 0) with `invert`. The fold makes
   bit 0 of every byte the OR of its 8 bits, and the multiply gathers those 8 bits into the top byte (each lands on
   its own bit, so nothing carries). */
static inline uint8_t pack8(uint64_t x) {
    uint64_t y = x | x >> 4;
    y |= y >> 2;
    y |= y >> 1;
    y &= 0x0101010101010101ULL;
    return (uint8_t)((y * 0x0102040810204080ULL) >> 56);
}
static void pack_bits(const uint8_t *b, const int64_t *idx, int64_t n, int invert, uint8_t *out) {
    memset(out, 0, (size_t)(n + 7) / 8);
    int64_t k = 0;
    if (!idx)
        for (; k + 8 <= n; k += 8) {
            uint64_t x;
            memcpy(&x, b + k, 8);
            uint8_t v = pack8(x);
            out[k >> 3] = invert ? (uint8_t)~v : v;
        }
    for (; k < n; k++) {
        int nz = (idx ? b[idx[k]] : b[k]) != 0;
        out[k >> 3] |= (uint8_t)((nz ^ invert) << (k & 7));
    }
}

/* Rows of b[0 .. n) (or b[idx[k]]) that are not 0: a word-wide test first (a column without nulls costs a pass
   of 8-byte loads), then the count */
static int64_t count_nonzero(const uint8_t *b, const int64_t *idx, int64_t n) {
    int64_t cnt = 0;
    if (idx) {
        for (int64_t k = 0; k < n; k++) cnt += b[idx[k]] != 0;
        return cnt;
    }
    uint64_t any = 0;
    int64_t k = 0;
    for (; k + 64 <= n && !any; k += 64) /* stops at the first chunk with a null */
        for (int j = 0; j < 64; j += 8) {
            uint64_t x;
            memcpy(&x, b + k + j, 8);
            any |= x;
        }
    for (; k < n && !any; k++) any |= b[k];
    if (!any) return 0;
    for (k = 0; k < n;) { /* byte compares summed in 8-bit lanes, 255 bytes per lane at most: vectorizes */
        int64_t e = k + 255 * 16 < n ? k + 255 * 16 : n;
        uint32_t c = 0;
        for (; k < e; k++) c += (uint8_t)(b[k] != 0);
        cnt += c;
    }
    return cnt;
}

/* Validity of n output rows from the decoded null bytes (gathered by idx): NULL when no row is null */
static int out_validity(AuraResult *r, uint8_t **slot, int bitmap, const int64_t *idx, int64_t n, uint32_t flags,
                        AuraArrayOut *o) {
    const uint8_t *nulls = *slot;
    o->null_count = 0;
    o->validity = NULL;
    if (!nulls) return AURA_OK;
    if (bitmap) { /* the decoder's validity bitmap (the unused bits of its last byte are 1) */
        const int64_t nbytes = (n + 7) / 8;
        int64_t valid = 0, k = 0;
        for (; k + 8 <= nbytes; k += 8) {
            uint64_t x;
            memcpy(&x, nulls + k, 8);
            valid += __builtin_popcountll(x);
        }
        for (; k < nbytes; k++) valid += __builtin_popcount(nulls[k]);
        o->null_count = nbytes * 8 - valid;
        if (o->null_count) o->validity = (const uint8_t *)steal(r, (void **)slot);
        return !o->null_count || o->validity ? AURA_OK : AURA_ERR_NOMEM;
    }
    int64_t cnt = count_nonzero(nulls, idx, n);
    o->null_count = cnt;
    if (!cnt) return AURA_OK;
    if ((flags & AURA_OUT_NULL_BYTES) && !idx) { /* the decoder's bytes are 0 / 1 already: hand them over */
        o->validity = (const uint8_t *)steal(r, (void **)slot);
        return o->validity ? AURA_OK : AURA_ERR_NOMEM;
    }
    if (flags & AURA_OUT_NULL_BYTES) {
        uint8_t *v = (uint8_t *)res_alloc(r, (size_t)n);
        if (!v) return AURA_ERR_NOMEM;
        if (idx) for (int64_t k = 0; k < n; k++) v[k] = nulls[idx[k]] != 0;
        else for (int64_t k = 0; k < n; k++) v[k] = nulls[k] != 0;
        o->validity = v;
        return AURA_OK;
    }
    uint8_t *v = (uint8_t *)res_alloc(r, (size_t)(n + 7) / 8);
    if (!v) return AURA_ERR_NOMEM;
    pack_bits(nulls, idx, n, 1, v);
    o->validity = v;
    return AURA_OK;
}

/* Values gathered (idx) and narrowed to `w` bytes; signed: the narrow range check of decimals */
static void *narrow_vals(AuraResult *r, const int64_t *v, const int64_t *idx, int64_t n, int w) {
    void *o = res_alloc(r, (size_t)n * (size_t)w);
    if (!o) return NULL;
#define NARROW_(T) { T *q = (T *)o; if (idx) for (int64_t k = 0; k < n; k++) q[k] = (T)v[idx[k]]; \
                                    else for (int64_t k = 0; k < n; k++) q[k] = (T)v[k]; }
    switch (w) {
    case 1: NARROW_(uint8_t) break;
    case 2: NARROW_(uint16_t) break;
    case 4: NARROW_(uint32_t) break;
    default: NARROW_(uint64_t) break;
    }
#undef NARROW_
    return o;
}

static void *gather(AuraResult *r, const void *src, const int64_t *idx, int64_t n, size_t esz) {
    uint8_t *o = (uint8_t *)res_alloc(r, (size_t)n * esz);
    if (!o) return NULL;
    const uint8_t *s = (const uint8_t *)src;
    if (esz == 8) for (int64_t k = 0; k < n; k++) memcpy(o + 8 * k, s + 8 * idx[k], 8);
    else if (esz == 4) for (int64_t k = 0; k < n; k++) memcpy(o + 4 * k, s + 4 * idx[k], 4);
    else if (esz == 1) for (int64_t k = 0; k < n; k++) o[k] = s[idx[k]];
    else for (int64_t k = 0; k < n; k++) memcpy(o + esz * (size_t)k, s + esz * (size_t)idx[k], esz);
    return o;
}

/* The decoded buffer of column i as n output rows: itself when nothing is selected (no copy), else gathered */
static void *rows_of(AuraResult *r, Dec *d, uint32_t i, void **slot, const int64_t *idx, int64_t n, size_t esz) {
    (void)d;
    (void)i;
    return idx ? gather(r, *slot, idx, n, esz) : steal(r, slot);
}

static int out_text(const AuraFile *f, AuraResult *r, Dec *d, uint32_t i, const uint8_t *nulls, const int64_t *idx,
                    int64_t n, uint32_t flags, int nthreads, AuraArrayOut *o);

static int out_column_(const AuraFile *f, AuraResult *r, Dec *d, uint32_t i, const int64_t *idx, int64_t n,
                       uint32_t flags, int nthreads, AuraArrayOut *o);

/* Output column of stored column i: n rows (idx: the decoded rows they are, NULL = rows 0 .. n-1) */
static int out_column(const AuraFile *f, AuraResult *r, Dec *d, uint32_t i, const int64_t *idx, int64_t n,
                      uint32_t flags, int nthreads, AuraArrayOut *o) {
    int rc = out_column_(f, r, d, i, idx, n, flags, nthreads, o);
    if (rc != AURA_OK || o->offsets || !o->values) return rc;
    const AuraLogical *lg = &o->type;
    switch (o->values_type) {
    case AURA_T_BOOL: o->value_bytes = (flags & AURA_OUT_BOOL_BYTES) ? 1 : 0; break;
    case AURA_T_INT8: case AURA_T_UINT8: o->value_bytes = 1; break;
    case AURA_T_INT16: case AURA_T_UINT16: case AURA_T_FLOAT16: o->value_bytes = 2; break;
    case AURA_T_INT32: case AURA_T_UINT32: case AURA_T_FLOAT32: case AURA_T_DATE32: case AURA_T_TIME32:
        o->value_bytes = 4; break;
    case AURA_T_DECIMAL: o->value_bytes = o->value_bytes ? o->value_bytes : lg->dec_width; break;
    case AURA_T_FIXED_BINARY: o->value_bytes = lg->fixed_width; break;
    case AURA_T_UUID: o->value_bytes = 16; break;
    default: o->value_bytes = 8;
    }
    return AURA_OK;
}

static int out_column_(const AuraFile *f, AuraResult *r, Dec *d, uint32_t i, const int64_t *idx, int64_t n,
                      uint32_t flags, int nthreads, AuraArrayOut *o) {
    const AuraColumn *c = &f->schema.columns[i];
    const AuraLogical *lg = &c->logical;
    o->column = i;
    o->type = *lg;
    o->values_type = lg->type;
    o->length = n;
    const uint8_t *nulls = d->nulls[i]; /* still valid after out_validity hands the buffer to the result */
    int rc = out_validity(r, &d->nulls[i], (d->form[i] & AURA_OUT_BITMAP_NULLS) != 0, idx, n, flags, o);
    if (rc != AURA_OK) return rc;
    if (lg->type == AURA_T_NULL) { o->null_count = n; o->values = NULL; if (!(flags & AURA_OUT_NULL_BYTES)) {
            uint8_t *v = (uint8_t *)res_alloc(r, (size_t)(n + 7) / 8);
            if (!v) return AURA_ERR_NOMEM;
            memset(v, 0, (size_t)(n + 7) / 8);
            o->validity = v;
        } else {
            uint8_t *v = (uint8_t *)res_alloc(r, (size_t)n);
            if (!v) return AURA_ERR_NOMEM;
            memset(v, 1, (size_t)n);
            o->validity = v;
        }
        return AURA_OK;
    }
    if (c->text_form || c->phys_kind == AURA_KIND_STR) return out_text(f, r, d, i, nulls, idx, n, flags, nthreads, o);
    const size_t esz = dec_elem_size(c);
    if (c->phys_kind == AURA_KIND_INT64 && d->hi[i] && !(d->form[i] & AURA_OUT_F64) &&
        (lg->type == AURA_T_INT64 || (lg->type == AURA_T_DECIMAL && lg->dec_width <= 8))) {
        /* an int64 lane with high words (an explicit-schema column with exceptions): a value beyond 64 bits gives
           the column 16 bytes per row, low and high word (values_type DECIMAL) */
        const int64_t *lo = (const int64_t *)d->data[i], *hi = d->hi[i];
        int wide = 0;
        for (int64_t k = 0; k < n && !wide; k++) {
            int64_t j = idx ? idx[k] : k;
            wide = hi[j] != (lo[j] >> 63);
        }
        if (wide) {
            int64_t *q = (int64_t *)res_alloc(r, 16 * (size_t)n);
            if (!q) return AURA_ERR_NOMEM;
            for (int64_t k = 0; k < n; k++) {
                int64_t j = idx ? idx[k] : k;
                q[2 * k] = lo[j];
                q[2 * k + 1] = hi[j];
            }
            o->values_type = AURA_T_DECIMAL;
            o->value_bytes = 16;
            o->values = q;
            return AURA_OK;
        }
    }
    if ((flags & AURA_OUT_WIDE) && c->phys_kind == AURA_KIND_INT64 && !(lg->type == AURA_T_DECIMAL && lg->dec_width > 8)) {
        if (lg->type == AURA_T_FLOAT16 || lg->type == AURA_T_FLOAT32) { /* the bit lane as the equal double */
            const int64_t *v = (const int64_t *)d->data[i];
            double *q = (double *)res_alloc(r, 8 * (size_t)n);
            if (!q) return AURA_ERR_NOMEM;
            for (int64_t k = 0; k < n; k++) {
                int64_t b = idx ? v[idx[k]] : v[k];
                if (lg->type == AURA_T_FLOAT16) q[k] = half_to_double((uint16_t)b);
                else q[k] = f32_bits_to_double((uint32_t)b);
            }
            o->values_type = AURA_T_FLOAT64;
            o->values = q;
            return AURA_OK;
        }
        if (!(d->form[i] & AURA_OUT_F64)) {
            o->values_type = AURA_T_INT64;
            o->values = rows_of(r, d, i, &d->data[i], idx, n, 8);
            return o->values ? AURA_OK : AURA_ERR_NOMEM;
        }
    }
    if ((flags & AURA_OUT_WIDE) && lg->type == AURA_T_FLOAT32 && (d->form[i] & AURA_OUT_F64)) {
        /* a decimal float32: the float it was (ticks / 10^s rounded to float32), as the equal double */
        const double *v = (const double *)d->data[i];
        double *q = (double *)res_alloc(r, 8 * (size_t)n);
        if (!q) return AURA_ERR_NOMEM;
        for (int64_t k = 0; k < n; k++) q[k] = f32_bits_to_double(f64_to_f32_bits(idx ? v[idx[k]] : v[k]));
        o->values_type = AURA_T_FLOAT64;
        o->values = q;
        return AURA_OK;
    }
    switch (lg->type) {
    case AURA_T_BOOL: {
        const uint8_t *v = (const uint8_t *)d->data[i];
        if (d->form[i] & AURA_OUT_BITMAP_VALS) { /* the decoder wrote the bitmap */
            o->values = steal(r, &d->data[i]);
            return o->values ? AURA_OK : AURA_ERR_NOMEM;
        }
        if (flags & AURA_OUT_BOOL_BYTES) {
            o->values = rows_of(r, d, i, &d->data[i], idx, n, 1);
            return o->values ? AURA_OK : AURA_ERR_NOMEM;
        }
        uint8_t *bm = (uint8_t *)res_alloc(r, (size_t)(n + 7) / 8);
        if (!bm) return AURA_ERR_NOMEM;
        pack_bits(v, idx, n, 0, bm);
        o->values = bm;
        return AURA_OK;
    }
    case AURA_T_INT8: case AURA_T_UINT8:
        o->values = narrow_vals(r, (const int64_t *)d->data[i], idx, n, 1); break;
    case AURA_T_INT16: case AURA_T_UINT16: case AURA_T_FLOAT16:
        o->values = narrow_vals(r, (const int64_t *)d->data[i], idx, n, 2); break;
    case AURA_T_INT32: case AURA_T_UINT32: case AURA_T_DATE32: case AURA_T_TIME32:
        o->values = narrow_vals(r, (const int64_t *)d->data[i], idx, n, 4); break;
    case AURA_T_FLOAT32:
        if (c->phys_kind == AURA_KIND_INT64) { o->values = narrow_vals(r, (const int64_t *)d->data[i], idx, n, 4); break; }
        if (!(d->form[i] & AURA_OUT_F64)) { o->values_type = AURA_T_INT64; o->values = rows_of(r, d, i, &d->data[i], idx, n, 8); break; }
        {
            const double *v = (const double *)d->data[i];
            uint32_t *q = (uint32_t *)res_alloc(r, 4 * (size_t)n);
            if (!q) return AURA_ERR_NOMEM;
            for (int64_t k = 0; k < n; k++) q[k] = f64_to_f32_bits(idx ? v[idx[k]] : v[k]);
            o->values = q;
        }
        break;
    case AURA_T_FLOAT64:
        if (!(d->form[i] & AURA_OUT_F64)) o->values_type = AURA_T_INT64; /* ticks (AURA_OUT_TICKS) */
        o->values = rows_of(r, d, i, &d->data[i], idx, n, 8);
        break;
    case AURA_T_DECIMAL: {
        if (d->form[i] & AURA_OUT_F64) { o->values_type = AURA_T_FLOAT64; o->values = rows_of(r, d, i, &d->data[i], idx, n, 8); break; }
        const int64_t *lo = (const int64_t *)d->data[i], *hi = d->hi[i];
        const int w = lg->dec_width;
        if (w == 8 && !hi) { o->values = rows_of(r, d, i, &d->data[i], idx, n, 8); break; }
        uint8_t *q = (uint8_t *)res_alloc(r, (size_t)w * (size_t)n);
        if (!q) return AURA_ERR_NOMEM;
        for (int64_t k = 0; k < n; k++) {
            int64_t j = idx ? idx[k] : k, l = lo[j], h = hi ? hi[j] : (l >> 63);
            if (w <= 8) {
                if (h != (l >> 63) || (w == 4 && (l < INT32_MIN || l > INT32_MAX)))
                    return terr(AURA_ERR_CORRUPT, "column '%s': a value does not fit decimal%d (the file is damaged)",
                                c->name, 8 * w);
                if (w == 4) { int32_t x = (int32_t)l; memcpy(q + 4 * k, &x, 4); }
                else memcpy(q + 8 * k, &l, 8);
            } else {
                int64_t words[4] = {l, h, h >> 63, h >> 63};
                memcpy(q + (size_t)w * (size_t)k, words, (size_t)w);
            }
        }
        o->values = q;
        break;
    }
    case AURA_T_FIXED_BINARY: case AURA_T_UUID:
        o->values = rows_of(r, d, i, &d->data[i], idx, n, 16); break;
    default: /* int64, uint64, timestamps, date64, time64, durations */
        o->values = rows_of(r, d, i, &d->data[i], idx, n, esz);
        break;
    }
    return o->values ? AURA_OK : AURA_ERR_NOMEM;
}

/* Text columns: Arrow offsets + bytes (offsets of 4 bytes when the bytes fit 2^31 - 1 and the column was not held
   with large offsets), ids + the dictionary (AURA_OUT_TEXT_DICT, or AURA_OUT_TEXT_DICT_HELD for a column held as
   a dictionary), or fixed_width bytes per row (FIXED_BINARY) */
static int out_text(const AuraFile *f, AuraResult *r, Dec *d, uint32_t i, const uint8_t *nulls, const int64_t *idx,
                    int64_t n, uint32_t flags, int nthreads, AuraArrayOut *o) {
    const AuraColumn *c = &f->schema.columns[i];
    const AuraLogical *lg = &c->logical;
    const int fixed = lg->type == AURA_T_FIXED_BINARY;
    const int want_dict = !c->text_form &&
                          ((flags & AURA_OUT_TEXT_DICT) || ((flags & AURA_OUT_TEXT_DICT_HELD) && lg->hold == AURA_HOLD_DICT));
    if (want_dict) {
        int64_t cnt;
        const int64_t *offs;
        const uint8_t *bytes;
        int rc = aura_file_str_dict(f, i, &cnt, &offs, &bytes);
        if (rc != AURA_OK) return rc;
        for (int64_t k = 0; fixed && k < cnt; k++)
            if (offs[k + 1] - offs[k] != (int64_t)lg->fixed_width)
                return terr(AURA_ERR_CORRUPT, "column '%s': a value is not %u bytes long (the file is damaged)", c->name,
                            lg->fixed_width);
        /* the decoder checked every id: below the dictionary's size on a present row, and below it (or 0 for an
           empty dictionary) on a null or omitted one */
        const int32_t *ids = (const int32_t *)d->data[i];
        int32_t *q = idx ? (int32_t *)gather(r, ids, idx, n, 4) : (int32_t *)steal(r, &d->data[i]);
        if (!q) return AURA_ERR_NOMEM;
        int64_t total = offs[cnt];
        int w = (total <= INT32_MAX && lg->hold != AURA_HOLD_LARGE) ? 4 : 8;
        void *dof = res_alloc(r, (size_t)w * (size_t)(cnt + 1));
        uint8_t *db = (uint8_t *)res_alloc(r, (size_t)total);
        if (!dof || !db) return AURA_ERR_NOMEM;
        if (w == 4) for (int64_t k = 0; k <= cnt; k++) ((int32_t *)dof)[k] = (int32_t)offs[k];
        else memcpy(dof, offs, 8 * (size_t)(cnt + 1));
        if (total) memcpy(db, bytes, (size_t)total);
        o->values_type = AURA_T_INT32;
        o->values = q;
        o->dict_offsets = dof;
        o->dict_bytes = db;
        o->dict_len = cnt;
        o->dict_offsets_width = (uint8_t)w;
        return AURA_OK;
    }
    /* the rows' values, exception words and nulls, gathered to the output rows */
    const void *vals = d->data[i];
    const int64_t *exc = d->hi[i];
    const uint8_t *nl = o->null_count ? nulls : NULL; /* a column without nulls: no test per row */
    const size_t esz = dec_elem_size(c);
    if (idx) {
        void *gv = gather(r, vals, idx, n, esz);
        int64_t *ge = exc ? (int64_t *)gather(r, exc, idx, n, 8) : NULL;
        uint8_t *gn = nl ? (uint8_t *)gather(r, nl, idx, n, 1) : NULL;
        if (!gv || (exc && !ge) || (nl && !gn)) return AURA_ERR_NOMEM;
        vals = gv;
        exc = ge;
        nl = gn;
    }
    int64_t total = aura_file_text(f, i, vals, exc, nl, n, NULL, NULL, NULL, nthreads);
    if (total < 0)
        return total == AURA_ERR_CORRUPT
                   ? terr(AURA_ERR_CORRUPT, "column '%s': the file is damaged: a text column refers to a string outside "
                                            "its dictionary", c->name)
                   : (int)total;
    if (fixed) {
        int64_t *offs = (int64_t *)rs_alloc(8 * (size_t)(n + 1));
        uint8_t *tmp = (uint8_t *)rs_alloc((size_t)total);
        uint8_t *q = (uint8_t *)res_alloc(r, (size_t)lg->fixed_width * (size_t)n);
        int rc = AURA_OK;
        if (!offs || !tmp || !q) rc = AURA_ERR_NOMEM;
        else if (aura_file_text(f, i, vals, exc, nl, n, NULL, offs, tmp, nthreads) != total) rc = AURA_ERR_CORRUPT;
        for (int64_t k = 0; rc == AURA_OK && k < n; k++) {
            uint8_t *row = q + (size_t)lg->fixed_width * (size_t)k;
            if (nl && nl[k]) { memset(row, 0, lg->fixed_width); continue; }
            if (offs[k + 1] - offs[k] != (int64_t)lg->fixed_width)
                rc = terr(AURA_ERR_CORRUPT, "column '%s': a value is not %u bytes long (the file is damaged)", c->name,
                          lg->fixed_width);
            else memcpy(row, tmp + offs[k], lg->fixed_width);
        }
        free(offs);
        free(tmp);
        o->values = q;
        return rc;
    }
    int w = (total <= INT32_MAX && lg->hold != AURA_HOLD_LARGE) ? 4 : 8;
    void *offs = res_alloc(r, (size_t)w * (size_t)(n + 1));
    uint8_t *bytes = (uint8_t *)res_alloc(r, (size_t)total);
    if (!offs || !bytes) return AURA_ERR_NOMEM;
    int64_t got = aura_file_text(f, i, vals, exc, nl, n, w == 4 ? (int32_t *)offs : NULL, w == 8 ? (int64_t *)offs : NULL,
                                 bytes, nthreads);
    if (got != total) return got < 0 ? (int)got : AURA_ERR_CORRUPT;
    o->values = bytes;
    o->offsets = offs;
    o->offsets_width = (uint8_t)w;
    return AURA_OK;
}

/* ---- aura_read ----------------------------------------------------------------------------------------- */
/* Output column references: a stored column's number, or DERIVED_REF + k for derived column k of a book (7.9) */
#define DERIVED_REF 0x10000u

static const char *ref_name(const AuraFile *f, uint32_t ref) {
    return ref >= DERIVED_REF ? f->derived[ref - DERIVED_REF].name : f->schema.columns[ref].name;
}

/* The columns a view has, in the caller's order: the table view of a book (the caller's table: its stored columns
   but the hidden ones, and its derived columns), or every stored column */
static int view_columns(const AuraFile *f, uint8_t view, uint32_t **out, uint32_t *n) {
    const AuraSchema *s = &f->schema;
    const uint32_t ns = s->num_columns, npos = ns + s->num_derived;
    uint32_t *at = (uint32_t *)malloc(sizeof(uint32_t) * (npos ? npos : 1));
    if (!at) return AURA_ERR_NOMEM;
    for (uint32_t p = 0; p < npos; p++) at[p] = UINT32_MAX;
    const int table = view == AURA_VIEW_TABLE;
    for (uint32_t i = 0; i < ns; i++)
        if (!table || !(s->columns[i].role & AURA_ROLE_HIDDEN)) at[s->columns[i].position] = i;
    for (uint32_t k = 0; table && k < s->num_derived; k++) at[f->derived[k].position] = DERIVED_REF + k;
    uint32_t m = 0;
    for (uint32_t p = 0; p < npos; p++) if (at[p] != UINT32_MAX) at[m++] = at[p];
    *out = at;
    *n = m;
    return AURA_OK;
}

/* The columns asked for, in output order (names, or every column of the view in the caller's order) */
static int resolve_columns(const AuraFile *f, const AuraReadOptions *o, uint32_t **cols, uint32_t *n) {
    uint32_t *order = NULL, nv = 0;
    int rc = view_columns(f, o->view, &order, &nv);
    if (rc != AURA_OK) return rc;
    if (!o->columns) { *cols = order; *n = nv; return AURA_OK; }
    uint32_t *out = (uint32_t *)malloc(sizeof(uint32_t) * (o->ncolumns ? o->ncolumns : 1));
    uint8_t *seen = (uint8_t *)calloc(nv ? nv : 1, 1);
    rc = out && seen ? AURA_OK : AURA_ERR_NOMEM;
    for (uint32_t k = 0; rc == AURA_OK && k < o->ncolumns; k++) {
        const char *nm = o->columns[k];
        uint32_t j = nv;
        for (uint32_t q = 0; nm && q < nv; q++)
            if (!strcmp(ref_name(f, order[q]), nm)) { j = q; break; }
        if (j == nv) {
            char list[768];
            size_t p = 0;
            list[0] = 0;
            for (uint32_t q = 0; q < nv && p + 4 < sizeof list; q++)
                p += (size_t)snprintf(list + p, sizeof list - p, "%s'%s'", q ? ", " : "", ref_name(f, order[q]));
            rc = terr(AURA_ERR_NOT_FOUND, "no column named '%s'; available: [%s]", nm ? nm : "(null)", list);
        } else if (seen[j]) {
            rc = terr(AURA_ERR_ARGS, "`columns` lists the name '%s' twice", nm);
        } else {
            seen[j] = 1;
            out[k] = order[j];
        }
    }
    free(order);
    free(seen);
    if (rc != AURA_OK) { free(out); return rc; }
    *cols = out;
    *n = o->ncolumns;
    return AURA_OK;
}

/* The layout of a book's table (7.9): 0 none (a plain or nested table), 1 level updates with a derived side, 2 a
   wide snapshot table */
static int book_layout(const AuraFile *f) {
    if (!f->schema.num_derived) return 0;
    return (f->derived[0].role & AURA_ROLE_MASK) == AURA_ROLE_SIDE ? 1 : 2;
}

static int is_book(const AuraFile *f) {
    int px = 0, qt = 0;
    for (uint32_t i = 0; i < f->schema.num_columns; i++) {
        px |= f->schema.columns[i].pred_op == AURA_OP_LADDER;
        qt |= f->schema.columns[i].pred_op == AURA_OP_STATE;
    }
    return px && qt && f->schema.key_mode == AURA_KEY_GROUP_PRICE && f->schema.num_groups >= 2;
}

static int check_options(const AuraFile *f, const AuraReadOptions *o) {
    if (o->view > AURA_VIEW_DEPTH) return terr(AURA_ERR_ARGS, "unknown view %u", o->view);
    if (o->nthreads < 0) return terr(AURA_ERR_ARGS, "threads must be 0 (automatic) or more");
    if (o->allocator && (!o->allocator->alloc || !o->allocator->free))
        return terr(AURA_ERR_ARGS, "the allocator needs both its alloc and its free function");
    if (o->view == AURA_VIEW_DEPTH) {
        if (!is_book(f))
            return terr(AURA_ERR_SCHEMA, "depth= needs an order-book file (written with aura.write_book); this file is "
                                         "a plain table");
        if (o->depth < 1 || o->depth > 64) return terr(AURA_ERR_ARGS, "depth must be between 1 and 64, got %u", o->depth);
        if (o->columns) return terr(AURA_ERR_ARGS, "the depth view returns its own columns");
    }
    if (o->view == AURA_VIEW_LEVELS && f->schema.num_groups == 0)
        return terr(AURA_ERR_SCHEMA, "the levels view needs a file with message and level rows (an order book)");
    if (o->rows) {
        /* row numbers count the rows of the read without them: with a window or a filter that count needs the
           time or filter column of every block of the range first, which is the read this call is there to avoid */
        if ((o->start && o->start->kind != AURA_V_NONE) || (o->end && o->end->kind != AURA_V_NONE))
            return terr(AURA_ERR_ARGS, "rows= cannot be combined with start= / end=: row numbers count the rows of "
                                       "the whole table, not of a time range");
        if (o->nwhere)
            return terr(AURA_ERR_ARGS, "rows= cannot be combined with where=: row numbers count the rows of the "
                                       "whole table, not the rows a filter keeps");
        if (o->view == AURA_VIEW_DEPTH)
            return terr(AURA_ERR_ARGS, "rows= cannot be combined with depth=: the depth view has one row per "
                                       "message, not per row of the table");
    }
    return AURA_OK;
}

/* Rows kept (keep[i] != 0) as an index list, or NULL with *n = len when every row is */
static int keep_index(const uint8_t *keep, int64_t len, int64_t **idx, int64_t *n) {
    *idx = NULL;
    *n = len;
    if (!keep) return AURA_OK;
    int64_t cnt = 0;
    for (int64_t i = 0; i < len; i++) cnt += keep[i] != 0;
    if (cnt == len) return AURA_OK;
    int64_t *x = (int64_t *)malloc(sizeof(int64_t) * (size_t)(cnt ? cnt : 1));
    if (!x) return AURA_ERR_NOMEM;
    for (int64_t i = 0, k = 0; i < len; i++) if (keep[i]) x[k++] = i;
    *idx = x;
    *n = cnt;
    return AURA_OK;
}

typedef struct {
    const AuraFile *f;
    AuraReadOptions o;
    uint32_t *cols;    /* stored columns in output order */
    uint32_t  ncols;
    AuraMask  want;    /* decode set: outputs plus the time column of a window */
    Window    W;
    RowFilter *flt;    /* a scan's row filter (aura_scan_open) */
} ReadPlan;

static void plan_free(ReadPlan *P) { free(P->cols); P->cols = NULL; filter_free(P->flt); P->flt = NULL; }

static int plan_open(const AuraFile *f, const AuraReadOptions *opt, ReadPlan *P, int64_t *b0, int64_t *b1) {
    memset(P, 0, sizeof *P);
    P->f = f;
    if (opt) P->o = *opt;
    int rc = check_options(f, &P->o);
    if (rc == AURA_OK) rc = window_open(f, P->o.start, P->o.end, &P->W, b0, b1);
    if (rc != AURA_OK) return rc;
    if (P->o.view == AURA_VIEW_DEPTH) return AURA_OK;
    rc = resolve_columns(f, &P->o, &P->cols, &P->ncols);
    if (rc != AURA_OK) return rc;
    for (uint32_t k = 0; k < P->ncols; k++) {
        uint32_t c = P->cols[k];
        if (c < DERIVED_REF) mask_set(&P->want, c);
        else if ((f->derived[c - DERIVED_REF].role & AURA_ROLE_MASK) == AURA_ROLE_LEVEL_VALUE) mask_set(&P->want, f->derived[c - DERIVED_REF].column);
    }
    if (P->W.active) mask_set(&P->want, (uint32_t)P->W.t.ts);
    return AURA_OK;
}

static AuraResult *result_new(const ReadPlan *P, uint32_t ncols) {
    AuraResult *r = (AuraResult *)calloc(1, sizeof(AuraResult));
    if (!r) return NULL;
    r->ncols = ncols;
    r->cols = (AuraArrayOut *)calloc(ncols ? ncols : 1, sizeof(AuraArrayOut));
    r->names = (char **)calloc(ncols ? ncols : 1, sizeof(char *));
    if (!r->cols || !r->names) { aura_result_free(r); return NULL; }
    if (P->o.allocator) { r->al = *P->o.allocator; r->has_al = 1; }
    return r;
}

static int set_name(AuraResult *r, uint32_t k, const char *nm) {
    size_t len = strlen(nm);
    r->names[k] = (char *)malloc(len + 1);
    if (!r->names[k]) return AURA_ERR_NOMEM;
    memcpy(r->names[k], nm, len + 1);
    r->cols[k].name = r->names[k];
    return AURA_OK;
}

/* Repeat every value of src (n_parent items of esz bytes) on the cnt[m] = sum of the group counts of its
   row, into dst. The counts were checked by decode_block to add up to the block's child rows. */
/* Message values repeated on their level rows, and each level row's group. Messages hold a few levels each
   (and groups are empty at random), so a branch on every count mispredicts: each message (or group run)
   writes 8 items without one, the next overwrites the spill, and only longer ones loop. The last 8 rows of
   the block are written exactly, since the rows after them belong to a block another thread may write. */
static void flat_repeat(const void *src, void *dst, size_t esz, int64_t n_parent, int n_groups,
                        const int64_t *const *gc, int64_t n_child) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *sp = (const uint8_t *)src;
    int64_t pos = 0;
    for (int64_t m = 0; m < n_parent; m++) {
        int64_t c = 0;
        for (int g = 0; g < n_groups; g++) c += gc[g][m];
        switch (esz) {
            case 8: {
                uint64_t v; memcpy(&v, sp + 8 * m, 8);
                uint64_t *o = (uint64_t *)(d + 8 * (size_t)pos);
                if (pos + 8 <= n_child) {
                    for (int k = 0; k < 8; k++) o[k] = v;
                    for (int64_t k = 8; k < c; k++) o[k] = v;
                } else {
                    for (int64_t k = 0; k < c; k++) o[k] = v;
                }
                break;
            }
            case 4: {
                uint32_t v; memcpy(&v, sp + 4 * m, 4);
                uint32_t *o = (uint32_t *)(d + 4 * (size_t)pos);
                if (pos + 8 <= n_child) {
                    for (int k = 0; k < 8; k++) o[k] = v;
                    for (int64_t k = 8; k < c; k++) o[k] = v;
                } else {
                    for (int64_t k = 0; k < c; k++) o[k] = v;
                }
                break;
            }
            case 1:
                if (pos + 8 <= n_child) {
                    uint64_t v = 0x0101010101010101ULL * sp[m];
                    memcpy(d + pos, &v, 8);
                    if (c > 8) memset(d + pos + 8, sp[m], (size_t)(c - 8));
                } else {
                    memset(d + pos, sp[m], (size_t)c);
                }
                break;
            default:
                for (int64_t k = 0; k < c; k++) memcpy(d + esz * (size_t)(pos + k), sp + esz * (size_t)m, esz);
                break;
        }
        pos += c;
    }
}

/* A message column of the flat book view without a row selection, when messages have many level rows: the kept
   messages' values repeated on their level rows by flat_repeat, then the output stage on those rows */
static int out_repeated(const AuraFile *f, AuraResult *r, Dec *d, uint32_t i, const int64_t *pidx, int64_t np,
                        int64_t nc, uint32_t flags, int nthreads, AuraArrayOut *o) {
    const AuraColumn *c = &f->schema.columns[i];
    Dec t;
    int rc = dec_init(&t, f->schema.num_columns, 0);
    if (rc != AURA_OK) return rc;
    t.al = d->al;
    t.np = nc;
    t.form[i] = d->form[i];
    const int64_t *gc[AURA_MAX_GROUPS];
    for (int g = 0; g < f->schema.num_groups; g++) gc[g] = r->counts[g];
    void *src[3] = {d->data[i], d->nulls[i], d->hi[i]};
    void **dst[3] = {&t.data[i], (void **)&t.nulls[i], (void **)&t.hi[i]};
    const size_t sz[3] = {dec_elem_size(c), 1, 8};
    for (int k = 0; k < 3 && rc == AURA_OK; k++) {
        if (!src[k]) continue;
        const void *from = src[k];
        void *tmp = NULL;
        if (pidx && np) { /* the kept messages first */
            tmp = rs_alloc(sz[k] * (size_t)np);
            if (!tmp) { rc = AURA_ERR_NOMEM; break; }
            for (int64_t m = 0; m < np; m++)
                memcpy((uint8_t *)tmp + sz[k] * (size_t)m, (const uint8_t *)src[k] + sz[k] * (size_t)pidx[m], sz[k]);
            from = tmp;
        }
        *dst[k] = ra_alloc(t.al, sz[k] * (size_t)nc);
        if (!*dst[k]) rc = AURA_ERR_NOMEM;
        else if (np) flat_repeat(from, *dst[k], sz[k], np, f->schema.num_groups, gc, nc);
        free(tmp);
    }
    if (rc == AURA_OK) rc = out_column(f, r, &t, i, NULL, nc, flags, nthreads, o);
    dec_free(&t);
    return rc;
}

/* Null bytes (1 = null, n of them) as an output's validity, in the layout flags ask for */
static int out_nulls(AuraResult *r, const uint8_t *nb, int64_t n, uint32_t flags, AuraArrayOut *o) {
    int64_t cnt = 0;
    for (int64_t k = 0; k < n; k++) cnt += nb[k] != 0;
    o->null_count = cnt;
    o->validity = NULL;
    if (!cnt) return AURA_OK;
    if (flags & AURA_OUT_NULL_BYTES) {
        uint8_t *v = (uint8_t *)res_alloc(r, (size_t)n);
        if (!v) return AURA_ERR_NOMEM;
        memcpy(v, nb, (size_t)n);
        o->validity = v;
        return AURA_OK;
    }
    uint8_t *v = (uint8_t *)res_alloc(r, (size_t)(n + 7) / 8);
    if (!v) return AURA_ERR_NOMEM;
    pack_bits(nb, NULL, n, 1, v);
    o->validity = v;
    return AURA_OK;
}

/* The side of a book of level updates (7.9): each row's value from its group (0 bid, 1 ask), in the column's type */
static int out_side(const AuraFile *f, AuraResult *r, const AuraDerived *e, const uint8_t *grp, int64_t n,
                    uint32_t flags, AuraArrayOut *o) {
    const AuraLogical *lg = &e->logical;
    const uint8_t t = lg->type;
    o->type = *lg;
    o->values_type = t;
    o->length = n;
    (void)f;
    if (t == AURA_T_NULL) { /* every row null (a book without rows) */
        uint8_t *nb = (uint8_t *)malloc((size_t)(n ? n : 1));
        if (!nb) return AURA_ERR_NOMEM;
        memset(nb, 1, (size_t)(n ? n : 1));
        int rc = out_nulls(r, nb, n, flags, o);
        free(nb);
        return rc;
    }
    if (t == AURA_T_BOOL) {
        o->value_bytes = 1;
        if (flags & AURA_OUT_BOOL_BYTES) {
            uint8_t *v = (uint8_t *)res_alloc(r, (size_t)(n ? n : 1));
            if (!v) return AURA_ERR_NOMEM;
            for (int64_t k = 0; k < n; k++) v[k] = e->value[grp[k] != 0][0];
            o->values = v;
            return AURA_OK;
        }
        uint8_t *tmp = (uint8_t *)malloc((size_t)(n ? n : 1)), *bm = (uint8_t *)res_alloc(r, (size_t)(n + 7) / 8 + 1);
        if (!tmp || !bm) { free(tmp); return AURA_ERR_NOMEM; }
        for (int64_t k = 0; k < n; k++) tmp[k] = e->value[grp[k] != 0][0];
        pack_bits(tmp, NULL, n, 0, bm);
        free(tmp);
        o->values = bm;
        return AURA_OK;
    }
    if (t >= AURA_T_INT8 && t <= AURA_T_UINT64) {
        static const uint8_t W[] = {1, 2, 4, 8, 1, 2, 4, 8};
        const uint32_t w = W[t - AURA_T_INT8];
        uint8_t *v = (uint8_t *)res_alloc(r, (size_t)w * (size_t)(n ? n : 1));
        if (!v) return AURA_ERR_NOMEM;
        for (int64_t k = 0; k < n; k++) memcpy(v + (size_t)w * (size_t)k, e->value[grp[k] != 0], w); /* little-endian */
        o->value_bytes = w;
        o->values = v;
        return AURA_OK;
    }
    /* text: ids into the two values, or offsets and bytes */
    const int want_dict = (flags & AURA_OUT_TEXT_DICT) || ((flags & AURA_OUT_TEXT_DICT_HELD) && lg->hold == AURA_HOLD_DICT);
    const int w = lg->hold == AURA_HOLD_LARGE ? 8 : 4;
    if (want_dict) {
        int32_t *ids = (int32_t *)res_alloc(r, 4 * (size_t)(n ? n : 1));
        void *dof = res_alloc(r, (size_t)w * 3);
        uint8_t *db = (uint8_t *)res_alloc(r, (size_t)e->value_len[0] + e->value_len[1] + 1);
        if (!ids || !dof || !db) return AURA_ERR_NOMEM;
        for (int64_t k = 0; k < n; k++) ids[k] = grp[k] != 0;
        int64_t of[3] = {0, e->value_len[0], (int64_t)e->value_len[0] + e->value_len[1]};
        for (int q = 0; q < 3; q++) {
            if (w == 4) ((int32_t *)dof)[q] = (int32_t)of[q];
            else ((int64_t *)dof)[q] = of[q];
        }
        memcpy(db, e->value[0], e->value_len[0]);
        memcpy(db + e->value_len[0], e->value[1], e->value_len[1]);
        o->values_type = AURA_T_INT32;
        o->values = ids;
        o->dict_offsets = dof;
        o->dict_bytes = db;
        o->dict_len = 2;
        o->dict_offsets_width = (uint8_t)w;
        return AURA_OK;
    }
    int64_t total = 0;
    for (int64_t k = 0; k < n; k++) total += e->value_len[grp[k] != 0];
    const int ow = (total <= INT32_MAX && w == 4) ? 4 : 8;
    void *offs = res_alloc(r, (size_t)ow * (size_t)(n + 1));
    uint8_t *bytes = (uint8_t *)res_alloc(r, (size_t)(total ? total : 1));
    if (!offs || !bytes) return AURA_ERR_NOMEM;
    int64_t pos = 0;
    for (int64_t k = 0; k <= n; k++) {
        if (ow == 4) ((int32_t *)offs)[k] = (int32_t)pos;
        else ((int64_t *)offs)[k] = pos;
        if (k == n) break;
        const int g = grp[k] != 0;
        memcpy(bytes + pos, e->value[g], e->value_len[g]);
        pos += e->value_len[g];
    }
    o->values = bytes;
    o->offsets = offs;
    o->offsets_width = (uint8_t)ow;
    return AURA_OK;
}

/* The level columns of a wide snapshot table (7.9): per kept message k, the value of level `lev` of a side of a
   stored level column (the side's levels start at row b[k] of the decoded level rows, h[k] of them); a level the
   message does not have is null, or NaN in a float output when the table marked missing levels with NaN.

   All the level columns of a read are filled together, tile by tile: a tile is a run of messages whose level rows
   (one stored column's) fit in LEVEL_TILE_BYTES, and every column takes its values of the tile before the next
   tile is touched. One column at a time walked the decoded rows once per column, 100 times over 80 MB for a book
   of 25 levels a side and 200,000 messages: 59% of that read. Tiles are independent, so the pool takes them. */
#define LEVEL_TILE_BYTES (128 << 10) /* a quarter of a 512 KiB L2 cache: the tile of the prices and the tile of
                                        the quantities stay in it while 2 x 2 x levels columns read them */
#define LEVEL_POOL_MIN_BYTES (4 << 20)
typedef struct {
    const int64_t *src;   /* the stored level column, decoded */
    const int64_t *b, *h; /* per kept message: the side's first level row, its number of levels */
    int64_t       *v;     /* the output column */
    int64_t        lev, fill;
    int            plain; /* every kept message has the level */
    uint32_t       out;   /* its place in the result */
    const AuraDerived *e;
} LevelCol;

typedef struct {
    LevelCol *c;
    uint32_t  n;
    int64_t   np, tile, ntiles, next;
} LevelJob;

static void *level_worker(void *arg) {
    LevelJob *J = (LevelJob *)arg;
    for (;;) {
        int64_t t = __atomic_fetch_add(&J->next, 1, __ATOMIC_RELAXED);
        if (t >= J->ntiles) break;
        const int64_t k0 = t * J->tile, k1 = k0 + J->tile < J->np ? k0 + J->tile : J->np;
        for (uint32_t j = 0; j < J->n; j++) {
            const LevelCol *c = &J->c[j];
            const int64_t *src = c->src, *b = c->b, *h = c->h, lev = c->lev, fill = c->fill;
            int64_t *v = c->v;
            if (c->plain) for (int64_t k = k0; k < k1; k++) v[k] = src[b[k] + lev];
            else for (int64_t k = k0; k < k1; k++) v[k] = lev < h[k] ? src[b[k] + lev] : fill;
        }
    }
    return NULL;
}

/* One level column: its output buffer and what the tiles need (*lc) */
static int out_level_open(AuraResult *r, Dec *d, const AuraDerived *e, int64_t *const base[2], int64_t *const have[2],
                          const int64_t least[2], int64_t np, AuraArrayOut *o, LevelCol *lc) {
    const uint32_t c = e->column;
    const int f64 = (d->form[c] & AURA_OUT_F64) != 0;
    o->type = e->logical;
    o->values_type = f64 ? AURA_T_FLOAT64 : AURA_T_INT64;
    o->value_bytes = 8;
    o->length = np;
    int64_t *v = (int64_t *)res_alloc(r, 8 * (size_t)(np ? np : 1));
    if (!v) return AURA_ERR_NOMEM;
    const double qnan = NAN;
    lc->src = (const int64_t *)d->data[c];
    lc->b = base[e->group];
    lc->h = have[e->group];
    lc->v = v;
    lc->lev = e->level;
    lc->fill = 0; /* a missing level: NaN in a float output, else 0 (under a null) */
    if (f64) memcpy(&lc->fill, &qnan, 8);
    lc->plain = e->level < least[e->group];
    o->values = v;
    o->null_count = 0;
    o->validity = NULL;
    return AURA_OK;
}

/* The nulls of a filled level column */
static int out_level_nulls(AuraResult *r, const AuraDerived *e, const LevelCol *lc, int64_t np, uint32_t flags,
                           AuraArrayOut *o) {
    if (lc->plain || (o->values_type == AURA_T_FLOAT64 && e->missing == AURA_MISSING_NAN)) return AURA_OK;
    const int64_t *h = lc->h, lev = lc->lev;
    int64_t absent = 0;
    for (int64_t k = 0; k < np; k++) absent += lev >= h[k];
    if (!absent) return AURA_OK;
    uint8_t *nb = (uint8_t *)malloc((size_t)np);
    if (!nb) return AURA_ERR_NOMEM;
    for (int64_t k = 0; k < np; k++) nb[k] = (uint8_t)(lev >= h[k]);
    int rc = out_nulls(r, nb, np, flags, o);
    free(nb);
    return rc;
}

/* The outputs of a decoded set of rows (whole read, or one block of a scan). keep: the caller's selection over the
   rows of the view (NULL: all). sel (not with keep or a window): the rows of the view to hand out, nsel numbers
   in the decoded rows, in any order and with repeats (a read by row numbers; NULL: none). */
static int build_result(const ReadPlan *P, Dec *d, const uint8_t *keep, int64_t nkeep, const int64_t *sel,
                        int64_t nsel, int nthreads, AuraResult **out) {
    const AuraFile *f = P->f;
    const AuraSchema *s = &f->schema;
    const uint32_t flags = P->o.out_flags;
    int rc = AURA_OK;
    uint8_t *pk = NULL;            /* parent rows kept by the window */
    int64_t *pidx = NULL, np = d->np;
    int64_t *cidx = NULL, nc = d->nc;
    int64_t *fmsg = NULL;          /* flat view: the message of every row */
    int long_runs = 0;             /* flat view: message values repeated in runs instead of gathered */
    uint8_t *fgrp = NULL;
    int64_t *mstart = NULL;        /* a wide snapshot table: the first level row of every decoded message */
    int64_t *wbase[2] = {NULL, NULL};
    LevelCol *lcols = NULL;        /* a wide snapshot table: its level columns, filled together */
    uint32_t nl = 0;
    int64_t wleast[2] = {INT64_MAX, INT64_MAX}; /* the fewest levels a kept message has on each side */
    AuraResult *r = result_new(P, P->ncols);
    if (!r) return AURA_ERR_NOMEM;
    const int wide = P->o.view == AURA_VIEW_TABLE && book_layout(f) == 2;
    const int flat = P->o.view == AURA_VIEW_TABLE && s->num_groups > 0 && !wide;
    if (wide) {
        /* its rows are its messages; the levels of each must fit its level columns (7.9) */
        int64_t lev[2] = {0, 0};
        for (uint32_t k = 0; k < s->num_derived; k++)
            if ((int64_t)f->derived[k].level + 1 > lev[f->derived[k].group]) lev[f->derived[k].group] = f->derived[k].level + 1;
        const int none = f->derived[0].missing == AURA_MISSING_NONE;
        mstart = (int64_t *)malloc(sizeof(int64_t) * (size_t)(d->np + 1));
        if (!mstart) { rc = AURA_ERR_NOMEM; goto done; }
        int64_t acc = 0;
        for (int64_t m = 0; m < d->np; m++) {
            mstart[m] = acc;
            for (int g = 0; g < 2; g++) {
                int64_t c = d->gc[g][m];
                if (c > lev[g] || (none && c != lev[g]))
                    { rc = terr(AURA_ERR_CORRUPT, "the file is damaged: a snapshot holds more levels than its table has columns"); goto done; }
                acc += c;
            }
        }
        mstart[d->np] = acc;
    }
    /* message rows: the window, then (all views but the flat one) the caller's selection */
    if (P->W.active && d->np) {
        pk = (uint8_t *)malloc((size_t)d->np);
        if (!pk) { rc = AURA_ERR_NOMEM; goto done; }
        memset(pk, 1, (size_t)d->np);
        uint32_t t = (uint32_t)P->W.t.ts;
        window_rows(&P->W, d->data[t], (d->form[t] & AURA_OUT_F64) != 0, d->nulls[t], d->np, pk);
    }
    if (keep && !flat) {
        int64_t cnt = 0;
        if (pk) {
            for (int64_t i = 0; i < d->np; i++) {
                if (!pk[i]) continue;
                if (cnt >= nkeep) { rc = terr(AURA_ERR_ARGS, "the row selection is shorter than the rows of the read"); goto done; }
                pk[i] = keep[cnt++] != 0;
            }
        } else {
            pk = (uint8_t *)malloc((size_t)(d->np ? d->np : 1));
            if (!pk) { rc = AURA_ERR_NOMEM; goto done; }
            for (int64_t i = 0; i < d->np; i++) {
                if (cnt >= nkeep) { rc = terr(AURA_ERR_ARGS, "the row selection is shorter than the rows of the read"); goto done; }
                pk[i] = keep[cnt++] != 0;
            }
        }
        if (cnt != nkeep) { rc = terr(AURA_ERR_ARGS, "the row selection is longer than the rows of the read"); goto done; }
    }
    if ((rc = keep_index(pk, d->np, &pidx, &np)) != AURA_OK) goto done;
    if (sel && !flat) {
        /* the asked rows are messages (or rows of a plain table) */
        pidx = (int64_t *)malloc(sizeof(int64_t) * (size_t)(nsel ? nsel : 1));
        if (!pidx) { rc = AURA_ERR_NOMEM; goto done; }
        if (nsel) memcpy(pidx, sel, sizeof(int64_t) * (size_t)nsel);
        np = nsel;
    }
    r->ngroups = s->num_groups;
    if (s->num_groups) {
        /* level rows of the kept messages; their counts */
        int64_t *start = NULL;
        for (int g = 0; g < s->num_groups; g++) {
            r->counts[g] = pidx ? (int64_t *)gather(r, d->gc[g], pidx, np, 8) : (int64_t *)steal(r, (void **)&d->gc[g]);
            if (!r->counts[g]) { rc = AURA_ERR_NOMEM; goto done; }
        }
        if (pidx) {
            start = (int64_t *)malloc(sizeof(int64_t) * (size_t)(d->np + 1));
            if (!start) { rc = AURA_ERR_NOMEM; goto done; }
            /* the first level row of every decoded message (the kept counts above are copies) */
            int64_t acc = 0;
            for (int64_t m = 0; m < d->np; m++) {
                start[m] = acc;
                for (int g = 0; g < s->num_groups; g++) acc += d->gc[g][m];
            }
            start[d->np] = acc;
            nc = 0;
            for (int64_t k2 = 0; k2 < np; k2++) nc += start[pidx[k2] + 1] - start[pidx[k2]];
            cidx = (int64_t *)malloc(sizeof(int64_t) * (size_t)(nc ? nc : 1));
            if (!cidx) { free(start); rc = AURA_ERR_NOMEM; goto done; }
            int64_t q = 0;
            for (int64_t k2 = 0; k2 < np; k2++)
                for (int64_t j = start[pidx[k2]]; j < start[pidx[k2] + 1]; j++) cidx[q++] = j;
            free(start);
        }
        if (flat && sel) {
            /* the asked level rows: the message and the group of each, found in the first level rows of the
               decoded messages (a message without levels starts where the next one does) */
            int64_t *start = (int64_t *)malloc(sizeof(int64_t) * (size_t)(d->np + 1));
            fgrp = (uint8_t *)res_alloc(r, (size_t)(nsel ? nsel : 1));
            fmsg = (int64_t *)ra_alloc(res_al(r), sizeof(int64_t) * (size_t)(nsel ? nsel : 1));
            cidx = (int64_t *)malloc(sizeof(int64_t) * (size_t)(nsel ? nsel : 1));
            if (!start || !fgrp || !fmsg || !cidx) { free(start); rc = AURA_ERR_NOMEM; goto done; }
            const int ng = s->num_groups;
            int64_t acc = 0;
            for (int64_t m = 0; m < d->np; m++) {
                start[m] = acc;
                for (int g = 0; g < ng; g++) acc += r->counts[g][m];
            }
            start[d->np] = acc;
            if (acc != d->nc) { free(start); rc = terr(AURA_ERR_CORRUPT, "the level counts do not add up (the file is damaged)"); goto done; }
            int64_t m = 0;
            for (int64_t k2 = 0; k2 < nsel; k2++) {
                const int64_t j = sel[k2];
                if (!(m < d->np && start[m] <= j && j < start[m + 1])) { /* else the message of the row before */
                    int64_t lo = 0, hi = d->np; /* the last message that starts at or before row j */
                    while (hi - lo > 1) { const int64_t mid = lo + (hi - lo) / 2; if (start[mid] <= j) lo = mid; else hi = mid; }
                    m = lo;
                }
                int64_t off = j - start[m];
                int g = 0;
                while (g + 1 < ng && off >= r->counts[g][m]) { off -= r->counts[g][m]; g++; }
                cidx[k2] = j;
                fmsg[k2] = m;
                fgrp[k2] = (uint8_t)g;
            }
            free(start);
            nc = nsel;
            r->groups = fgrp;
        } else if (flat) {
            /* every level row of the kept messages: its message and its group; then the caller's selection */
            /* messages of many level rows (snapshot books) repeat their values in runs; short ones (update books)
               gather them by row index, which costs less than a run per message */
            long_runs = !keep && nc >= 8 * np;
            /* the message of every row is wanted by a message column of the read (gathered by it) and by the
               caller's selection; a read of level columns alone (one price column of an update book) skips the
               8 bytes per row, which cost it as much as a fifth of the whole read. The list is a temporary of
               the caller's allocator: memory the size of a result column, fresh from the system on every read
               otherwise. */
            int need_msg = keep != NULL;
            for (uint32_t k = 0; k < P->ncols && !need_msg; k++)
                need_msg = P->cols[k] < DERIVED_REF && s->columns[P->cols[k]].axis == 0;
            fgrp = (uint8_t *)res_alloc(r, (size_t)(nc ? nc : 1));
            fmsg = (long_runs || !need_msg) ? NULL : (int64_t *)ra_alloc(res_al(r), sizeof(int64_t) * (size_t)(nc ? nc : 1));
            if (!fgrp || (!long_runs && need_msg && !fmsg)) { rc = AURA_ERR_NOMEM; goto done; }
            int64_t q = 0;
            const int ng = s->num_groups;
            const int64_t *cg[AURA_MAX_GROUPS]; /* local: the byte stores below may alias anything else */
            for (int g = 0; g < ng; g++) cg[g] = r->counts[g];
            for (int64_t k2 = 0; k2 < np; k2++) {
                const int64_t m = pidx ? pidx[k2] : k2;
                for (int g = 0; g < ng; g++) {
                    const int64_t cnt = cg[g][k2];
                    if ((uint64_t)cnt > (uint64_t)(nc - q)) { rc = terr(AURA_ERR_CORRUPT, "the level counts do not add up (the file is damaged)"); goto done; }
                    if (long_runs) { memset(fgrp + q, g, (size_t)cnt); q += cnt; continue; }
                    if (!fmsg) {
                        /* a few rows a group: eight bytes at once (the buffer has 64 beyond its rows), the rest
                           of a long group after them */
                        const uint64_t pat = 0x0101010101010101ull * (uint64_t)g;
                        memcpy(fgrp + q, &pat, 8);
                        if (cnt > 8) memset(fgrp + q + 8, g, (size_t)(cnt - 8));
                        q += cnt;
                        continue;
                    }
                    for (int64_t j = 0; j < cnt; j++) { fmsg[q] = m; fgrp[q] = (uint8_t)g; q++; }
                }
            }
            if (q != nc) { rc = terr(AURA_ERR_CORRUPT, "the level counts do not add up (the file is damaged)"); goto done; }
            if (keep) {
                if (nkeep != nc) { rc = terr(AURA_ERR_ARGS, "the row selection does not have one entry per row of the read"); goto done; }
                int64_t k2 = 0;
                if (!cidx) {
                    cidx = (int64_t *)malloc(sizeof(int64_t) * (size_t)(nc ? nc : 1));
                    if (!cidx) { rc = AURA_ERR_NOMEM; goto done; }
                    for (int64_t j = 0; j < nc; j++) cidx[j] = j;
                }
                for (int64_t j = 0; j < nc; j++)
                    if (keep[j]) { cidx[k2] = cidx[j]; fmsg[k2] = fmsg[j]; fgrp[k2] = fgrp[j]; k2++; }
                nc = k2;
            }
            r->groups = fgrp;
        }
    }
    r->rows = flat ? nc : np;
    if (wide) {
        /* the first level row of each kept message's sides, for the level columns */
        wbase[0] = (int64_t *)malloc(sizeof(int64_t) * (size_t)(np ? np : 1));
        wbase[1] = (int64_t *)malloc(sizeof(int64_t) * (size_t)(np ? np : 1));
        if (!wbase[0] || !wbase[1]) { rc = AURA_ERR_NOMEM; goto done; }
        for (int64_t k = 0; k < np; k++) {
            const int64_t m = pidx ? pidx[k] : k;
            wbase[0][k] = mstart[m];
            wbase[1][k] = mstart[m] + r->counts[0][k];
            for (int g = 0; g < 2; g++) if (r->counts[g][k] < wleast[g]) wleast[g] = r->counts[g][k];
        }
    }
    for (uint32_t k = 0; k < P->ncols && rc == AURA_OK; k++) {
        uint32_t i = P->cols[k];
        if (i >= DERIVED_REF) {
            const AuraDerived *e = &f->derived[i - DERIVED_REF];
            if ((rc = set_name(r, k, e->name)) != AURA_OK) break;
            if ((e->role & AURA_ROLE_MASK) == AURA_ROLE_SIDE && flat) rc = out_side(f, r, e, fgrp, nc, flags, &r->cols[k]);
            else if ((e->role & AURA_ROLE_MASK) == AURA_ROLE_LEVEL_VALUE && wide) {
                if (!lcols && !(lcols = (LevelCol *)malloc(sizeof(LevelCol) * P->ncols))) { rc = AURA_ERR_NOMEM; break; }
                lcols[nl].out = k;
                lcols[nl].e = e;
                rc = out_level_open(r, d, e, wbase, r->counts, wleast, np, &r->cols[k], &lcols[nl]);
                if (rc == AURA_OK) nl++;
            }
            else rc = terr(AURA_ERR_ARGS, "column '%s' is in the table view only", e->name);
            r->cols[k].column = s->num_columns + (i - DERIVED_REF);
            continue;
        }
        const AuraColumn *c = &s->columns[i];
        if ((rc = set_name(r, k, c->name)) != AURA_OK) break;
        if (flat && c->axis == 0 && long_runs) rc = out_repeated(f, r, d, i, pidx, np, nc, flags, nthreads, &r->cols[k]);
        else if (flat && c->axis == 0) rc = out_column(f, r, d, i, fmsg, nc, flags, nthreads, &r->cols[k]);
        else if (c->axis) rc = out_column(f, r, d, i, cidx, nc, flags, nthreads, &r->cols[k]);
        else rc = out_column(f, r, d, i, pidx, np, flags, nthreads, &r->cols[k]);
    }
    if (rc == AURA_OK && nl && np) {
        /* the level columns, tile by tile (LEVEL_TILE_BYTES): the level rows of a message are d->nc / d->np on
           average */
        LevelJob J = {lcols, nl, np, 0, 0, 0};
        const int64_t per = d->np > 0 ? (d->nc + d->np - 1) / d->np : 1;
        J.tile = LEVEL_TILE_BYTES / (8 * (per > 0 ? per : 1));
        if (J.tile < 16) J.tile = 16; /* a book of thousands of levels: still a few messages a tile */
        J.ntiles = (np + J.tile - 1) / J.tile;
        /* DEBT(read-constant): a judgement, not a measurement of this machine. Waking the pool costs tens of
           microseconds a thread, and 4 MiB of level values are filled in about a millisecond: below that one
           thread fills them. */
        if (8 * np * (int64_t)nl < LEVEL_POOL_MIN_BYTES) level_worker(&J);
        else run_pool_job(level_worker, &J, J.ntiles, nthreads);
        for (uint32_t j = 0; j < nl && rc == AURA_OK; j++)
            rc = out_level_nulls(r, lcols[j].e, &lcols[j], np, flags, &r->cols[lcols[j].out]);
    }
done:
    free(lcols);
    free(pk);
    free(pidx);
    free(cidx);
    ra_free(res_al(r), fmsg);
    free(mstart);
    free(wbase[0]);
    free(wbase[1]);
    if (rc != AURA_OK) { aura_result_free(r); return rc; }
    *out = r;
    return AURA_OK;
}

/* The depth view: the time column (when there is one) and bid_px, bid_qty, ask_px, ask_qty with `depth` values
   per message (price NaN, or INT64_MIN with AURA_OUT_TICKS, and quantity 0 for a level that is not there) */
static int read_depth(const ReadPlan *P, int64_t b0, int64_t b1, AuraResult **out) {
    const AuraFile *f = P->f;
    const int ts = f->schema.ts_column, k = (int)P->o.depth, as_float = !(P->o.out_flags & AURA_OUT_TICKS);
    int64_t np = 0;
    for (int64_t b = b0; b < b1; b++) np += f->blocks[b].parent_rows;
    Dec d;
    int rc = dec_init(&d, f->schema.num_columns, 0);
    if (rc != AURA_OK) return rc;
    d.np = np;
    d.al = P->o.allocator;
    void *bk[4];
    int64_t *tsv = (int64_t *)ra_alloc(d.al, 8 * (size_t)np);
    uint8_t *tsn = (uint8_t *)ra_alloc(d.al, (size_t)np);
    for (int j = 0; j < 4; j++) bk[j] = ra_alloc(d.al, 8 * (size_t)np * (size_t)k);
    if (!tsv || !tsn || !bk[0] || !bk[1] || !bk[2] || !bk[3]) rc = AURA_ERR_NOMEM;
    if (rc == AURA_OK && np)
        rc = aura_file_read_depth_ex(f, b0, b1, k, as_float, tsv, tsn, bk[0], bk[1], bk[2], bk[3], P->o.nthreads,
                                     P->o.verify_crc);
    AuraResult *r = NULL;
    uint8_t *pk = NULL;
    int64_t *pidx = NULL, n = np;
    if (rc == AURA_OK && ts >= 0) {
        /* the time column as the depth view hands it out (stored int64), in its decode form */
        const AuraColumn *c = &f->schema.columns[ts];
        d.form[ts] = decode_form(c, P->o.out_flags);
        if (c->phys_kind == AURA_KIND_FLOAT64 && c->scale != 255 && d.form[ts]) {
            double p10 = pow(10.0, c->scale);
            for (int64_t i = 0; i < np; i++) { double x = (double)tsv[i] / p10; memcpy(&tsv[i], &x, 8); }
        }
        d.data[ts] = tsv;
        tsv = NULL;
        if (c->column_flags & AURA_COL_NULLABLE) { d.nulls[ts] = tsn; tsn = NULL; }
        if (P->W.active && np) {
            pk = (uint8_t *)malloc((size_t)np);
            if (!pk) rc = AURA_ERR_NOMEM;
            else {
                memset(pk, 1, (size_t)np);
                window_rows(&P->W, d.data[ts], (d.form[ts] & AURA_OUT_F64) != 0, d.nulls[ts], np, pk);
            }
        }
    }
    if (rc == AURA_OK) rc = keep_index(pk, np, &pidx, &n);
    const uint32_t nout = (ts >= 0 ? 1u : 0u) + 4u;
    if (rc == AURA_OK && !(r = result_new(P, nout))) rc = AURA_ERR_NOMEM;
    if (rc == AURA_OK) {
        uint32_t o = 0;
        r->rows = n;
        r->b0 = b0;
        r->b1 = b1;
        if (ts >= 0) {
            rc = set_name(r, 0, f->schema.columns[ts].name);
            if (rc == AURA_OK) rc = out_column(f, r, &d, (uint32_t)ts, pidx, n, P->o.out_flags, P->o.nthreads, &r->cols[0]);
            o = 1;
        }
        static const char *const nm[4] = {"bid_px", "bid_qty", "ask_px", "ask_qty"};
        for (int j = 0; j < 4 && rc == AURA_OK; j++) {
            AuraArrayOut *a = &r->cols[o + (uint32_t)j];
            if ((rc = set_name(r, o + (uint32_t)j, nm[j])) != AURA_OK) break;
            memset(&a->type, 0, sizeof a->type);
            a->column = AURA_NO_COLUMN;
            a->type.type = as_float ? AURA_T_FLOAT64 : AURA_T_INT64;
            a->values_type = a->type.type;
            a->length = n;
            a->list_size = (uint32_t)k;
            a->value_bytes = 8;
            if (pidx) {
                a->values = gather(r, bk[j], pidx, n, 8 * (size_t)k);
                if (!a->values) rc = AURA_ERR_NOMEM;
            } else {
                a->values = steal(r, &bk[j]);
                if (!a->values) rc = AURA_ERR_NOMEM;
            }
        }
    }
    for (int j = 0; j < 4; j++) ra_free(d.al, bk[j]);
    ra_free(d.al, tsv);
    ra_free(d.al, tsn);
    free(pk);
    free(pidx);
    dec_free(&d);
    if (rc != AURA_OK) { aura_result_free(r); return rc; }
    *out = r;
    return AURA_OK;
}

/* A read of the blocks [lo, hi) of the window (the rows a filter keeps: keep, one byte per row of the same read
   without it, NULL = all) */
static int read_rows(const AuraFile *f, const AuraReadOptions *opt, const uint8_t *keep, int64_t nkeep, int64_t lo,
                     int64_t hi, AuraResult **out) {
    *out = NULL;
    ReadPlan P;
    int64_t b0, b1;
    int rc = plan_open(f, opt, &P, &b0, &b1);
    if (rc != AURA_OK) { plan_free(&P); return rc; }
    if (b0 < lo) b0 = lo;
    if (b1 > hi) b1 = hi;
    if (b1 < b0) b1 = b0;
    if (P.o.view == AURA_VIEW_DEPTH) { rc = read_depth(&P, b0, b1, out); plan_free(&P); return rc; }
    const AuraSchema *s = &f->schema;
    Dec d;
    uint8_t *run = NULL;
    if ((rc = dec_init(&d, s->num_columns, s->num_groups)) != AURA_OK) { plan_free(&P); return rc; }
    d.al = P.o.allocator;
    uint8_t *keep2 = NULL;
    if (keep && b1 > b0) {
        /* the caller's selection: decode only the blocks that keep a row. The rows of the read come from the
           window, which needs the time column (and the level counts of a flat book) first. */
        Dec t;
        AuraMask tm = {{0}};
        if (P.W.active) mask_set(&tm, (uint32_t)P.W.t.ts);
        const int flat = P.o.view == AURA_VIEW_TABLE && s->num_groups > 0 && book_layout(f) != 2;
        rc = dec_init(&t, s->num_columns, s->num_groups);
        if (rc == AURA_OK && (P.W.active || flat))
            rc = dec_read(f, b0, b1, NULL, &tm, P.o.out_flags, 0, P.o.nthreads, P.o.verify_crc, &t);
        run = (uint8_t *)calloc((size_t)(b1 - b0), 1);
        keep2 = (uint8_t *)malloc((size_t)(nkeep ? nkeep : 1));
        if (rc == AURA_OK && (!run || !keep2)) rc = AURA_ERR_NOMEM;
        if (rc == AURA_OK) {
            /* walk the blocks: the window's rows of each, and the selection entries they take */
            int64_t pos = 0, row = 0, kk = 0;
            uint8_t *pk = NULL;
            if (P.W.active && t.np) {
                pk = (uint8_t *)malloc((size_t)t.np);
                if (!pk) rc = AURA_ERR_NOMEM;
                else {
                    memset(pk, 1, (size_t)t.np);
                    uint32_t ts = (uint32_t)P.W.t.ts;
                    window_rows(&P.W, t.data[ts], (t.form[ts] & AURA_OUT_F64) != 0, t.nulls[ts], t.np, pk);
                }
            }
            for (int64_t b = b0; b < b1 && rc == AURA_OK; b++) {
                int64_t pr = f->blocks[b].parent_rows, take = 0;
                for (int64_t m = 0; m < pr; m++, row++) {
                    if (pk && !pk[row]) continue;
                    if (flat) { for (int g = 0; g < s->num_groups; g++) take += t.gc[g][row]; }
                    else take++;
                }
                if (pos + take > nkeep) { rc = terr(AURA_ERR_ARGS, "the row selection is shorter than the rows of the read"); break; }
                int any = 0;
                for (int64_t j = 0; j < take; j++) any |= keep[pos + j] != 0;
                if (any) { run[b - b0] = 1; memcpy(keep2 + kk, keep + pos, (size_t)take); kk += take; }
                pos += take;
            }
            if (rc == AURA_OK && pos != nkeep) rc = terr(AURA_ERR_ARGS, "the row selection is longer than the rows of the read");
            free(pk);
            keep = keep2;
            nkeep = kk;
        }
        dec_free(&t);
    }
    /* bitmaps from the decoder: an Arrow read of whole rows (no window, no selection, not the flat book view) */
    int bitmaps = 0;
    if (!P.W.active && !keep && !(P.o.out_flags & AURA_OUT_NULL_BYTES) && !(P.o.view == AURA_VIEW_TABLE && s->num_groups))
        bitmaps = blocks_aligned(f, b0, b1);
    if (rc == AURA_OK && !run && b1 > b0) rc = window_runs(f, &P.W, b0, b1, &run);
    if (rc == AURA_OK) rc = dec_read(f, b0, b1, run, &P.want, P.o.out_flags, bitmaps, P.o.nthreads, P.o.verify_crc, &d);
    if (rc == AURA_OK) rc = build_result(&P, &d, keep, nkeep, NULL, 0, P.o.nthreads, out);
    if (rc == AURA_OK) { (*out)->b0 = b0; (*out)->b1 = b1; }
    free(run);
    free(keep2);
    dec_free(&d);
    plan_free(&P);
    return rc;
}

/* ---- A read by row numbers (AuraReadOptions.rows) ----------------------------------------------------------
   The footer has the rows of every block, so no block is read to find a row. The blocks that hold an asked row
   are decoded once each, on the reader's threads, into a block buffer of the thread, and only the asked rows
   are copied out of it: the memory of the read is the asked rows and one block per thread, not the touched
   blocks. What is copied is a small decoded table of its own (Dec), the asked rows of every touched block in
   file order and each once, which build_result turns into the result with the order and the repeats of the
   list:
   - rows that are messages (a plain table, a wide snapshot table, the levels view): the asked messages with
     their values and level counts, and all their level rows (kept per block until every block is done, since
     their number is known only then);
   - rows that are level rows (a book of level updates read as its table): the asked level rows; the messages
     that own them, each with the counts of its asked rows per side. A block can own at most as many messages
     as asked rows, so it has that many message places, and the ones it does not use hold no rows. */
typedef struct {
    const AuraFile *f;
    AuraMask        want, exec, f64;
    int             flat, verify_crc;
    int64_t         nblk;
    const int64_t  *blk;   /* the touched blocks, ascending */
    const int64_t  *u0;    /* nblk + 1: where the asked rows of each start in u (and in the copied table) */
    const int64_t  *u;     /* the asked rows of each block, counted in the block, ascending, each once */
    Dec            *d;
    void          **seg;   /* rows that are messages: 3 per block and column, the level rows of its asked messages */
    int64_t        *seg_n; /* per block: how many */
    AuraBlockBuf   *bufs;  /* a block buffer for each thread of the job, taken as the threads start */
    int             nbufs, taken;
    int64_t         next;
    int             rc;
} PickJob;

/* The value, null and word buffers of the columns of `want` on the axes of `axes` (bit 0 messages, np rows; bit 1
   level rows, nc rows), laid out one after the other in one allocation that starts at base: one request to the
   caller's allocator instead of up to three per column, which a binding's allocator is slow at (the Python one
   takes about 10 microseconds a buffer). Each buffer starts on a multiple of 64 and has 64 bytes after its rows,
   as rs_alloc gives. base NULL: nothing is set. Returns the bytes of the allocation. */
static size_t cols_layout(const AuraSchema *s, const AuraMask *want, const uint8_t *is_f64, int axes, int64_t np,
                          int64_t nc, uint8_t *base, void **data, uint8_t **nulls, int64_t **hi) {
    size_t off = 0;
    for (uint32_t i = 0; i < s->num_columns; i++) {
        const AuraColumn *c = &s->columns[i];
        if (!mask_has(want, i) || !((axes >> c->axis) & 1)) continue;
        const size_t n = (size_t)(c->axis ? nc : np);
        const size_t sz[3] = {dec_elem_size(c) * n, (c->column_flags & AURA_COL_NULLABLE) ? n : 0,
                              col_has_words(c) && !is_f64[i] ? 8 * n : 0};
        for (int q = 0; q < 3; q++) {
            if (q && !sz[q]) continue;
            if (base && q == 0) data[i] = base + off;
            if (base && q == 1) nulls[i] = base + off;
            if (base && q == 2) hi[i] = (int64_t *)(void *)(base + off);
            off += (sz[q] + 63) / 64 * 64 + 64;
        }
    }
    return off;
}

static inline void pick_copy(void *dst, int64_t at, const void *src, int64_t from, int64_t n, size_t esz) {
    memcpy((uint8_t *)dst + esz * (size_t)at, (const uint8_t *)src + esz * (size_t)from, esz * (size_t)n);
}

/* The asked rows of block k of the job, out of its decoded buffer */
static int pick_block(PickJob *J, int64_t k, const AuraBlockBuf *bb, int64_t *cs) {
    const AuraSchema *s = &J->f->schema;
    Dec *d = J->d;
    const int64_t base = J->u0[k], cnt = J->u0[k + 1] - base, *rows = J->u + base;
    const int ng = s->num_groups;
    if (ng) {
        /* the first level row of every message of the block; the counts come from the file */
        int64_t acc = 0;
        for (int64_t m = 0; m < bb->parent_rows; m++) {
            cs[m] = acc;
            for (int g = 0; g < ng; g++) {
                const int64_t c = bb->group_counts[g][m];
                if (c < 0 || c > bb->child_rows - acc) return terr(AURA_ERR_CORRUPT, "the level counts do not add up (the file is damaged)");
                acc += c;
            }
        }
        cs[bb->parent_rows] = acc;
    }
    if (!J->flat) {
        int64_t total = 0;
        for (int64_t j = 0; j < cnt && ng; j++) total += cs[rows[j] + 1] - cs[rows[j]];
        if (ng) J->seg_n[k] = total;
        for (uint32_t i = 0; i < s->num_columns; i++) {
            if (!mask_has(&J->want, i)) continue;
            const AuraColumn *c = &s->columns[i];
            const size_t esz = dec_elem_size(c);
            const void *src[3] = {bb->cols[i], bb->nulls[i], bb->hi[i]};
            void *dst[3] = {d->data[i], d->nulls[i], d->hi[i]};
            const size_t sz[3] = {esz, 1, 8};
            /* values; null bytes of a nullable column; the words of a column that has them (as dec_read) */
            const int have[3] = {1, (c->column_flags & AURA_COL_NULLABLE) != 0, col_has_words(c) && !d->form[i]};
            for (int q = 0; q < 3; q++) {
                if (!have[q]) continue;
                if (!c->axis) {
                    for (int64_t j = 0; j < cnt; j++) pick_copy(dst[q], base + j, src[q], rows[j], 1, sz[q]);
                    continue;
                }
                void *seg = malloc(sz[q] * (size_t)(total ? total : 1));
                if (!seg) return AURA_ERR_NOMEM;
                J->seg[(k * (int64_t)s->num_columns + i) * 3 + q] = seg;
                int64_t at = 0;
                for (int64_t j = 0; j < cnt; j++) {
                    const int64_t n = cs[rows[j] + 1] - cs[rows[j]];
                    pick_copy(seg, at, src[q], cs[rows[j]], n, sz[q]);
                    at += n;
                }
            }
        }
        for (int g = 0; g < ng; g++)
            for (int64_t j = 0; j < cnt; j++) d->gc[g][base + j] = bb->group_counts[g][rows[j]];
        return AURA_OK;
    }
    /* level rows: theirs, then the messages that own them, in the places of the block from `base` on */
    for (uint32_t i = 0; i < s->num_columns; i++) {
        if (!mask_has(&J->want, i) || !s->columns[i].axis) continue;
        const size_t esz = dec_elem_size(&s->columns[i]);
        for (int64_t j = 0; j < cnt; j++) pick_copy(d->data[i], base + j, bb->cols[i], rows[j], 1, esz);
        if (d->nulls[i]) for (int64_t j = 0; j < cnt; j++) d->nulls[i][base + j] = bb->nulls[i][rows[j]];
        if (d->hi[i]) for (int64_t j = 0; j < cnt; j++) d->hi[i][base + j] = bb->hi[i][rows[j]];
    }
    int64_t m = 0, used = 0;
    for (int64_t j = 0; j < cnt;) {
        /* the message of row j (rows ascend, so it is at or after the one before); a row past the last level
           row the counts give is a damaged file */
        while (m < bb->parent_rows && cs[m + 1] <= rows[j]) m++;
        if (m >= bb->parent_rows) return terr(AURA_ERR_CORRUPT, "the level counts do not add up (the file is damaged)");
        const int64_t at = base + used++;
        int64_t g0 = cs[m];
        for (int g = 0; g < ng; g++) {
            const int64_t g1 = g0 + bb->group_counts[g][m];
            int64_t n = 0;
            while (j < cnt && rows[j] < g1) { n++; j++; }
            d->gc[g][at] = n;
            g0 = g1;
        }
        for (uint32_t i = 0; i < s->num_columns; i++) {
            if (!mask_has(&J->want, i) || s->columns[i].axis) continue;
            pick_copy(d->data[i], at, bb->cols[i], m, 1, dec_elem_size(&s->columns[i]));
            if (d->nulls[i]) d->nulls[i][at] = bb->nulls[i][m];
            if (d->hi[i]) d->hi[i][at] = bb->hi[i][m];
        }
    }
    return AURA_OK;
}

static void *pick_worker(void *arg) {
    PickJob *J = (PickJob *)arg;
    const AuraFile *f = J->f;
    WorkerScratch *ws = tls_ws_take();
    const int slot = __atomic_fetch_add(&J->taken, 1, __ATOMIC_RELAXED);
    AuraBlockBuf *bb = slot < J->nbufs ? &J->bufs[slot] : NULL; /* never more threads than the job asked for */
    int64_t *cs = NULL, cap = 0;
    int rc = ws && bb ? AURA_OK : AURA_ERR_NOMEM;
    while (rc == AURA_OK && __atomic_load_n(&J->rc, __ATOMIC_RELAXED) == 0) {
        const int64_t k = __atomic_fetch_add(&J->next, 1, __ATOMIC_RELAXED);
        if (k >= J->nblk) break;
        const int64_t np = f->blocks[J->blk[k]].parent_rows;
        if (f->schema.num_groups && np + 1 > cap) {
            free(cs);
            cap = np + 1;
            if (!(cs = (int64_t *)malloc(sizeof(int64_t) * (size_t)cap))) { rc = AURA_ERR_NOMEM; break; }
        }
        rc = block_decode_into(f, J->blk[k], &J->exec, &J->want, J->verify_crc, 1, bb, ws);
        if (rc == AURA_OK) rc = pick_block(J, k, bb, cs);
    }
    if (rc != AURA_OK) {
        int z = 0;
        __atomic_compare_exchange_n(&J->rc, &z, rc, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    }
    free(cs);
    if (ws) tls_ws_give(ws);
    return NULL;
}

static int read_row_list(const AuraFile *f, const AuraReadOptions *opt, AuraResult **out) {
    ReadPlan P;
    int64_t b0, b1;
    int rc = plan_open(f, opt, &P, &b0, &b1);
    if (rc != AURA_OK) { plan_free(&P); return rc; }
    const AuraSchema *s = &f->schema;
    const int64_t nb = f->nblocks, n = (int64_t)P.o.nrows;
    /* the rows of the view: level rows for a book of level updates read as its table, else messages / rows */
    const int flat = P.o.view == AURA_VIEW_TABLE && s->num_groups > 0 && book_layout(f) != 2;
    PickJob J;
    memset(&J, 0, sizeof J);
    Dec d;
    memset(&d, 0, sizeof d);
    int64_t *first = NULL, *sel = NULL, *u = NULL, *u0 = NULL, *blk = NULL, *fill = NULL;
    uint8_t *slab = NULL, *slab2 = NULL; /* the buffers of the copied table: messages (and asked level rows); level rows */
    void *bufmem[64] = {0};              /* the memory of each thread's block buffer */
    if (P.o.nrows > (uint64_t)INT64_MAX / 64) rc = terr(AURA_ERR_ARGS, "rows= holds too many row numbers");
    if (rc == AURA_OK) {
        first = (int64_t *)malloc(sizeof(int64_t) * (size_t)(nb + 1)); /* the first row of every block */
        sel = (int64_t *)malloc(sizeof(int64_t) * (size_t)(n ? n : 1));
        u = (int64_t *)malloc(sizeof(int64_t) * (size_t)(n ? n : 1));
        u0 = (int64_t *)calloc((size_t)(nb + 2), sizeof(int64_t));
        blk = (int64_t *)malloc(sizeof(int64_t) * (size_t)(nb + 1));
        fill = (int64_t *)malloc(sizeof(int64_t) * (size_t)(nb + 1));
        if (!first || !sel || !u || !u0 || !blk || !fill) rc = AURA_ERR_NOMEM;
    }
    int64_t nblk = 0, total = 0;
    if (rc == AURA_OK) {
        for (int64_t b = 0; b < nb; b++) { first[b] = total; total += flat ? f->blocks[b].child_rows : f->blocks[b].parent_rows; }
        first[nb] = total;
        /* the block of every asked row (sel, for now), and how many each block is asked for (u0[b + 1]) */
        int64_t b = 0;
        for (int64_t k = 0; k < n; k++) {
            const uint64_t row = P.o.rows[k];
            if (row >= (uint64_t)total) {
                rc = terr(AURA_ERR_ARGS, "rows[%lld] is %llu, past the end: the table has %lld rows (numbers 0 to %lld)",
                          (long long)k, (unsigned long long)row, (long long)total, (long long)total - 1);
                break;
            }
            const int64_t j = (int64_t)row;
            if (!(first[b] <= j && j < first[b + 1])) { /* else the block of the row before */
                int64_t lo = 0, hi = nb; /* the last block that starts at or before row j (it is not empty) */
                while (hi - lo > 1) { const int64_t mid = lo + (hi - lo) / 2; if (first[mid] <= j) lo = mid; else hi = mid; }
                b = lo;
            }
            sel[k] = b;
            u0[b + 1]++;
        }
    }
    if (rc == AURA_OK) {
        /* the asked rows of every block, counted in the block: gathered, sorted, each once */
        for (int64_t b = 0; b < nb; b++) { u0[b + 1] += u0[b]; fill[b] = u0[b]; }
        for (int64_t k = 0; k < n; k++) u[fill[sel[k]]++] = (int64_t)P.o.rows[k] - first[sel[k]];
        int64_t w = 0;
        for (int64_t b = 0; b < nb; b++) {
            const int64_t a = u0[b], e = u0[b + 1];
            if (a == e) { fill[b] = -1; continue; }
            int sorted = 1;
            for (int64_t q = a + 1; q < e && sorted; q++) sorted = u[q - 1] < u[q];
            if (!sorted) qsort(u + a, (size_t)(e - a), sizeof(int64_t), cmp_i64);
            /* each once, moved down to where the block's rows start in the copied table (w <= a) */
            fill[b] = nblk;
            blk[nblk] = b;
            first[nblk] = first[b]; /* nblk <= b: from here on first[] is per touched block, as u0 becomes below */
            const int64_t w0 = w;
            for (int64_t q = a; q < e; q++) if (q == a || u[q] != u[q - 1]) u[w++] = u[q];
            u0[nblk++] = w0;
        }
        u0[nblk] = w;
        total = w;
        /* where every asked row is in the copied table */
        int64_t at = 0;
        for (int64_t k = 0; k < n; k++) {
            const int64_t t = fill[sel[k]], x = (int64_t)P.o.rows[k] - first[t];
            int64_t lo = u0[t], hi = u0[t + 1]; /* u[lo] <= x: it is there */
            if (at + 1 >= lo && at + 1 < hi && u[at + 1] == x) lo = at + 1; /* rows asked in order: the next one */
            else while (hi - lo > 1) { const int64_t mid = lo + (hi - lo) / 2; if (u[mid] <= x) lo = mid; else hi = mid; }
            sel[k] = at = lo;
        }
        b0 = nblk ? blk[0] : 0;
        b1 = nblk ? blk[nblk - 1] + 1 : 0;
        rc = dec_init(&d, s->num_columns, s->num_groups);
    }
    if (rc == AURA_OK) {
        /* the copied table: `total` messages (or level rows and as many message places) */
        d.al = P.o.allocator;
        d.np = total;
        d.nc = flat ? total : 0;
        J.f = f;
        J.want = P.want;
        aura_file_deps_mask(f, &P.want, &J.exec);
        J.flat = flat;
        J.verify_crc = P.o.verify_crc;
        J.nblk = nblk;
        J.blk = blk;
        J.u0 = u0;
        J.u = u;
        J.d = &d;
        const size_t rows1 = (size_t)(total ? total : 1);
        for (uint32_t i = 0; i < s->num_columns; i++)
            if (mask_has(&P.want, i) && (d.form[i] = decode_form(&s->columns[i], P.o.out_flags)) != 0) mask_set(&J.f64, i);
        /* the copied table: every buffer but the level counts (which a result may keep) in one allocation; the
           level rows of asked messages come when every block is done */
        d.owned = 0;
        const int axes = flat ? 3 : 1;
        slab = (uint8_t *)ra_alloc(d.al, cols_layout(s, &P.want, d.form, axes, total, total, NULL, NULL, NULL, NULL) + 64);
        if (!slab) rc = AURA_ERR_NOMEM;
        else cols_layout(s, &P.want, d.form, axes, total, total, slab, d.data, d.nulls, d.hi);
        for (int g = 0; g < s->num_groups && rc == AURA_OK; g++) {
            if (!(d.gc[g] = (int64_t *)ra_alloc(d.al, 8 * rows1))) rc = AURA_ERR_NOMEM;
            else memset(d.gc[g], 0, 8 * rows1); /* a message place a block does not use holds no rows */
        }
        if (rc == AURA_OK && !flat && s->num_groups && nblk) {
            J.seg = (void **)calloc((size_t)nblk * s->num_columns * 3, sizeof(void *));
            J.seg_n = (int64_t *)calloc((size_t)nblk, sizeof(int64_t));
            if (!J.seg || !J.seg_n) rc = AURA_ERR_NOMEM;
        }
        /* a block buffer for every thread the job can have (run_pool_job: no more than blocks, 64 at most), as
           large as the largest touched block, from the caller's allocator: a memory pool hands the same memory
           to the next read, where fresh pages from the system cost a read of a 100-column table half its time */
        int64_t maxp = 1, maxc = 1;
        for (int64_t k = 0; k < nblk; k++) {
            if (f->blocks[blk[k]].parent_rows > maxp) maxp = f->blocks[blk[k]].parent_rows;
            if (f->blocks[blk[k]].child_rows > maxc) maxc = f->blocks[blk[k]].child_rows;
        }
        long want_threads = P.o.nthreads > 0 ? P.o.nthreads : sysconf(_SC_NPROCESSORS_ONLN);
        if (want_threads < 1) want_threads = 4;
        if (want_threads > 64) want_threads = 64;
        if (want_threads > nblk) want_threads = (long)nblk;
        if (rc == AURA_OK && nblk) {
            J.bufs = (AuraBlockBuf *)calloc((size_t)want_threads, sizeof(AuraBlockBuf));
            if (!J.bufs) rc = AURA_ERR_NOMEM;
            const size_t one = cols_layout(s, &P.want, d.form, 3, maxp, maxc, NULL, NULL, NULL, NULL);
            const size_t counts = ((size_t)maxp * 8 + 63) / 64 * 64 + 64;
            for (long w = 0; w < want_threads && rc == AURA_OK; w++) {
                AuraBlockBuf *bb = &J.bufs[w];
                uint8_t *m = (uint8_t *)ra_alloc(d.al, one + counts * (size_t)s->num_groups + 64);
                if (!m) { rc = AURA_ERR_NOMEM; break; }
                J.nbufs = (int)w + 1;
                bb->cap_parent = maxp; /* block_buf_ensure: large enough for every block of the job */
                bb->cap_child = maxc;
                for (uint32_t i = 0; i < s->num_columns; i++) bb->col_is_f64[i] = d.form[i];
                for (int g = 0; g < s->num_groups; g++) bb->group_counts[g] = (int64_t *)(void *)(m + counts * (size_t)g);
                cols_layout(s, &P.want, d.form, 3, maxp, maxc, m + counts * (size_t)s->num_groups, bb->cols, bb->nulls, bb->hi);
                bufmem[w] = m;
            }
        }
    }
    if (rc == AURA_OK && nblk) {
        run_pool_job(pick_worker, &J, nblk, P.o.nthreads);
        rc = J.rc;
    }
    if (rc == AURA_OK && J.seg) {
        /* the level rows of the asked messages, block after block */
        for (int64_t k = 0; k < nblk; k++) d.nc += J.seg_n[k];
        slab2 = (uint8_t *)ra_alloc(d.al, cols_layout(s, &P.want, d.form, 2, 0, d.nc, NULL, NULL, NULL, NULL) + 64);
        if (!slab2) rc = AURA_ERR_NOMEM;
        else cols_layout(s, &P.want, d.form, 2, 0, d.nc, slab2, d.data, d.nulls, d.hi);
        for (uint32_t i = 0; i < s->num_columns && rc == AURA_OK; i++) {
            const AuraColumn *c = &s->columns[i];
            if (!mask_has(&P.want, i) || !c->axis) continue;
            void *dst[3] = {d.data[i], d.nulls[i], d.hi[i]};
            const size_t sz[3] = {dec_elem_size(c), 1, 8};
            int64_t at = 0;
            for (int64_t k = 0; k < nblk; k++) {
                for (int q = 0; q < 3; q++)
                    if (dst[q]) pick_copy(dst[q], at, J.seg[(k * (int64_t)s->num_columns + i) * 3 + q], 0, J.seg_n[k], sz[q]);
                at += J.seg_n[k];
            }
        }
    }
    if (rc == AURA_OK) rc = build_result(&P, &d, NULL, 0, sel, n, P.o.nthreads, out);
    if (rc == AURA_OK) { (*out)->b0 = b0; (*out)->b1 = b1; }
    for (int w = 0; w < J.nbufs; w++) ra_free(P.o.allocator, bufmem[w]);
    free(J.bufs);
    ra_free(P.o.allocator, slab);
    ra_free(P.o.allocator, slab2);
    for (int g = 0; g < AURA_MAX_GROUPS; g++) ra_free(P.o.allocator, d.gc[g]); /* those the result did not keep */
    if (J.seg) for (int64_t k = 0; k < nblk * (int64_t)s->num_columns * 3; k++) free(J.seg[k]);
    free(J.seg);
    free(J.seg_n);
    free(first);
    free(sel);
    free(u);
    free(u0);
    free(blk);
    free(fill);
    if (d.data) dec_free(&d);
    plan_free(&P);
    return rc;
}

int aura_read(const AuraFile *f, const AuraReadOptions *opt, AuraResult **out) {
    if (!f || !out) return AURA_ERR_ARGS;
    *out = NULL;
    g_last_error[0] = 0;
    if (opt && opt->rows) return read_row_list(f, opt, out);
    if (!opt || !opt->nwhere) return read_rows(f, opt, NULL, 0, 0, INT64_MAX, out);
    /* the filter columns first; then the wanted columns of the blocks that keep a row */
    RowFilter *F = NULL;
    uint8_t *mask = NULL;
    int64_t n = 0, kept = 0;
    int rc = filter_open(f, opt, &F);
    if (rc == AURA_OK) rc = filter_rows(F, 0, INT64_MAX, &mask, &n, &kept);
    if (rc == AURA_OK) rc = read_rows(f, opt, kept == n ? NULL : mask, n, 0, INT64_MAX, out);
    free(mask);
    filter_free(F);
    return rc;
}

/* ---- aura_scan: one result per block --------------------------------------------------------------------- */
struct AuraScan {
    ReadPlan     P;
    AuraScanner *sc;
    AuraResult  *cur;
    int64_t      b0, b1;
};

int aura_scan_open(AuraScan **out, const AuraFile *f, const AuraReadOptions *opt) {
    if (!out || !f) return AURA_ERR_ARGS;
    *out = NULL;
    g_last_error[0] = 0;
    AuraScan *s = (AuraScan *)calloc(1, sizeof(AuraScan));
    if (!s) return AURA_ERR_NOMEM;
    int rc = plan_open(f, opt, &s->P, &s->b0, &s->b1);
    s->P.o.allocator = NULL; /* a block's result lives until the next block: the C library's memory */
    if (rc == AURA_OK && s->P.o.view == AURA_VIEW_DEPTH)
        rc = terr(AURA_ERR_ARGS, "a scan reads the table or levels view");
    if (rc == AURA_OK && s->P.o.rows)
        rc = terr(AURA_ERR_ARGS, "a scan hands out blocks and takes no row numbers; read them with aura_read");
    if (rc == AURA_OK && s->P.o.view == AURA_VIEW_TABLE && f->schema.num_groups && book_layout(f) != 2) {
        /* a scan of a book hands out its blocks' messages and levels (a wide snapshot table: its rows) */
        s->P.o.view = AURA_VIEW_LEVELS;
        plan_free(&s->P);
        AuraReadOptions o2 = opt ? *opt : (AuraReadOptions){0};
        o2.view = AURA_VIEW_LEVELS;
        rc = plan_open(f, &o2, &s->P, &s->b0, &s->b1);
        s->P.o.allocator = NULL;
    }
    if (rc == AURA_OK && s->P.o.nwhere) rc = filter_open(f, &s->P.o, &s->P.flt);
    AuraMask fm = {{0}};
    for (uint32_t i = 0; rc == AURA_OK && i < f->schema.num_columns; i++)
        if (mask_has(&s->P.want, i) && decode_form(&f->schema.columns[i], s->P.o.out_flags)) mask_set(&fm, i);
    if (rc == AURA_OK)
        rc = scanner_open(&s->sc, f, s->b0, s->b1, &s->P.want, &fm, s->P.o.nthreads, s->P.o.verify_crc);
    if (rc != AURA_OK) { plan_free(&s->P); free(s); return rc; }
    *out = s;
    return AURA_OK;
}

int aura_scan_next(AuraScan *s, const AuraResult **out, int64_t *out_block) {
    if (!s || !out) return AURA_ERR_ARGS;
    *out = NULL;
    aura_result_free(s->cur);
    s->cur = NULL;
    const AuraFile *f = s->P.f;
    for (;;) {
        const AuraBlockBuf *bb;
        int64_t b = 0;
        int rc = scanner_next(s->sc, &bb, &b);
        if (rc <= 0) return rc;
        /* the ring's buffers, copied into the result where an output keeps them as they are (a block buffer is
           the ring's and is decoded into again) */
        Dec d;
        rc = dec_init(&d, f->schema.num_columns, f->schema.num_groups);
        if (rc != AURA_OK) return rc;
        d.np = bb->parent_rows;
        d.nc = bb->child_rows;
        for (uint32_t i = 0; i < f->schema.num_columns && rc == AURA_OK; i++) {
            if (!mask_has(&s->P.want, i)) continue;
            const AuraColumn *c = &f->schema.columns[i];
            int64_t n = c->axis ? d.nc : d.np;
            d.form[i] = bb->col_is_f64[i] ? AURA_OUT_F64 : 0;
            d.data[i] = rs_alloc(dec_elem_size(c) * (size_t)n);
            if (!d.data[i]) { rc = AURA_ERR_NOMEM; break; }
            if (n) memcpy(d.data[i], bb->cols[i], dec_elem_size(c) * (size_t)n); /* a block without level rows
                                                                                  has no level buffers */
            if (n && bb->nulls[i] && (c->column_flags & AURA_COL_NULLABLE)) {
                if (!(d.nulls[i] = (uint8_t *)rs_alloc((size_t)n))) { rc = AURA_ERR_NOMEM; break; }
                memcpy(d.nulls[i], bb->nulls[i], (size_t)n);
            }
            if (n && bb->hi[i]) {
                if (!(d.hi[i] = (int64_t *)rs_alloc(8 * (size_t)n))) { rc = AURA_ERR_NOMEM; break; }
                memcpy(d.hi[i], bb->hi[i], 8 * (size_t)n);
            }
        }
        for (int g = 0; g < f->schema.num_groups && rc == AURA_OK; g++) {
            if (!(d.gc[g] = (int64_t *)rs_alloc(8 * (size_t)d.np))) rc = AURA_ERR_NOMEM;
            else if (d.np) memcpy(d.gc[g], bb->group_counts[g], 8 * (size_t)d.np);
        }
        AuraResult *r = NULL;
        uint8_t *mask = NULL;
        int64_t n = 0, kept = 0;
        /* the filter: its columns of this block, read on their own (a block without a kept row is skipped) */
        if (rc == AURA_OK && s->P.flt) rc = filter_rows(s->P.flt, b, b + 1, &mask, &n, &kept);
        if (rc == AURA_OK && s->P.flt && kept == 0) { free(mask); dec_free(&d); continue; }
        if (rc == AURA_OK) rc = build_result(&s->P, &d, s->P.flt && kept < n ? mask : NULL, n, NULL, 0, 1, &r);
        free(mask);
        dec_free(&d);
        if (rc != AURA_OK) return rc;
        r->b0 = b;
        r->b1 = b + 1;
        if ((s->P.W.active || s->P.flt) && r->rows == 0) { aura_result_free(r); continue; } /* no row of the window */
        s->cur = r;
        *out = r;
        if (out_block) *out_block = b;
        return 1;
    }
}

void aura_scan_close(AuraScan *s) {
    if (!s) return;
    aura_result_free(s->cur);
    scanner_close(s->sc);
    plan_free(&s->P);
    free(s);
}
