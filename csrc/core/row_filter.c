/* row_filter.c: the row filter of aura_read and aura_scan_* (AuraReadOptions.where). A binding passes each value
   in its own type (AuraValue: an int, a float, text, bytes, a bool, a moment, a day, a decimal as text, null); the
   values are converted here once per read against the column's logical type (decimal text to unscaled integers,
   floats cast to the column's width, moments to the time column's own values, text against the dictionary) and
   matched on the column's values per block: read_surface.c decodes only the blocks that keep a row, and compacts.
   Equality and membership only: a predicate holds on a row whose value equals one of its values (AURA_V_NULL
   among them: a null row; a null never equals a value; NaN only matches a NaN value). Every predicate must hold.
   May call: everything before it (read_surface's read_rows, aura_file_time_ticks).
   docs/SPEC.md: 11.7. Included by the unity file csrc/aura.c. */

enum { FV_I64 = 0, FV_U64, FV_F64, FV_I128, FV_BYTES, FV_BOOL, FV_NONE };

typedef struct {
    const uint8_t *p;
    int64_t        n;
} FBytes;

typedef struct {
    uint8_t        cmp;           /* FV_*: how the column's values compare */
    uint8_t        want_null, want_nan, want_false, want_true;
    uint8_t        is_empty;      /* 1: predicate can never match any row */
    uint8_t        is_all;        /* 1: predicate matches every possible row */
    uint8_t        side_match[2]; /* AURA_ROLE_SIDE: whether group 0 / group 1 matches */
    uint8_t        matches_zero;  /* AURA_ROLE_LEVEL_VALUE with AURA_MISSING_ZERO: whether 0 matches */
    uint32_t       col;           /* the column: stored, or DERIVED_REF + k (a book's derived column, 7.9) */
    uint32_t       out;           /* its output in the filter read */
    int64_t        n;             /* values to compare with, sorted */
    int64_t       *i64;
    uint64_t      *u64;
    double        *f64;
    i128          *i128v;
    FBytes        *bytes;
    uint8_t       *store;         /* the bytes of `bytes` */
    uint8_t       *lut;           /* dictionary text: does entry k match (built at open so workers are read-only) */
    int64_t        nlut;
    int64_t       *match_ids;     /* sorted dictionary ids where lut[id] != 0 (for O(log k) range stats checks) */
    int64_t        nmatch;
    int32_t        single_id;     /* when nmatch == 1: the sole matching dictionary id */
    const int64_t *tf_doffs;      /* text_form exception dict offsets (preloaded at compile) */
    const uint8_t *tf_dbytes;     /* text_form exception dict bytes */
    int64_t        tf_ndict;      /* text_form exception dict count */
} FPred;

struct RowFilter {
    const AuraFile  *f;
    AuraReadOptions  o;      /* the filter read: the caller's window and view, the filter columns, NumPy layouts */
    const char     **names;
    uint32_t         ncols;
    FPred           *p;
    uint32_t         np;
    uint8_t          empty;  /* 1: at least one predicate is provably unsatisfiable */
    AuraValue        bound[2]; /* the window's bounds, copied (a scan reads the filter long after its open) */
    char            *bound_text[2];
    ReadPlan         plan;     /* pre-built read-only plan (avoids O(B^2) window_open per block in filter_rows) */
    int64_t          plan_b0;
    int64_t          plan_b1;
    int              has_plan;
};

static void pred_free(FPred *P) {
    free(P->i64); free(P->u64); free(P->f64); free(P->i128v); free(P->bytes); free(P->store); free(P->lut);
    free(P->match_ids);
}

static void filter_free(RowFilter *F) {
    if (!F) return;
    if (F->has_plan) plan_free(&F->plan);
    for (uint32_t k = 0; k < F->np; k++) pred_free(&F->p[k]);
    free(F->p);
    free(F->names);
    free(F->bound_text[0]);
    free(F->bound_text[1]);
    free(F);
}

static const char *vk_name(uint8_t k) {
    switch (k) {
    case AURA_V_INT: case AURA_V_UINT: return "int";
    case AURA_V_FLOAT: return "float";
    case AURA_V_TEXT: return "str";
    case AURA_V_TIME: return "datetime";
    case AURA_V_DATE: return "date";
    case AURA_V_BOOL: return "bool";
    case AURA_V_BYTES: return "bytes";
    case AURA_V_DECIMAL: return "Decimal";
    default: return "an unknown kind of value";
    }
}

/* ---- Conversions ---------------------------------------------------------------------------------------- */
static int is_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }

/* Decimal text ([sign] digits [. digits] [e [sign] digits], spaces around) times 10^scale as an exact integer of
   magnitude below 2^127: 1 with *out; 0 when the text is not such a number (not a number, inf, nan), the value
   has more decimals than `scale`, or it is out of that range */
static int dec_text_scaled(const char *t, int64_t n, int scale, i128 *out) {
    int64_t i = 0;
    while (i < n && is_space(t[i])) i++;
    while (n > i && is_space(t[n - 1])) n--;
    int neg = 0;
    if (i < n && (t[i] == '+' || t[i] == '-')) { neg = t[i] == '-'; i++; }
    int64_t d0 = i, nd = 0, frac = 0, seen_dot = 0;
    for (; i < n; i++) {
        if (t[i] >= '0' && t[i] <= '9') { nd++; frac += seen_dot; }
        else if (t[i] == '.' && !seen_dot) seen_dot = 1;
        else break;
    }
    if (nd == 0) return 0;
    int64_t d1 = i, e = 0;
    if (i < n && (t[i] == 'e' || t[i] == 'E')) {
        i++;
        int eneg = 0, ed = 0;
        if (i < n && (t[i] == '+' || t[i] == '-')) { eneg = t[i] == '-'; i++; }
        for (; i < n && t[i] >= '0' && t[i] <= '9'; i++, ed++)
            if (e < 1000000) e = e * 10 + (t[i] - '0');
        if (!ed) return 0;
        if (eneg) e = -e;
    }
    if (i != n) return 0;
    /* value = D * 10^k with D the digits read and k = e - frac + scale */
    int64_t k = e - frac + scale;
    /* the significant digits: skip leading zeros, then (k < 0) the last -k digits must be zeros */
    int64_t a = d0;
    while (a < d1 && (t[a] == '0' || t[a] == '.')) a++;
    int64_t b = d1; /* one past the last digit to use */
    if (k < 0) {
        int64_t drop = -k;
        while (drop > 0 && b > a) {
            b--;
            if (t[b] == '.') continue;
            if (t[b] != '0') return 0;
            drop--;
        }
        k = 0;
        if (drop > 0) { *out = 0; return 1; } /* every significant digit dropped: they were zeros, the value is 0 */
    }
    const u128 lim = neg ? ((u128)1 << 127) : (((u128)1 << 127) - 1);
    u128 v = 0;
    for (int64_t j = a; j < b; j++) {
        if (t[j] == '.') continue;
        if (v > (lim - (u128)(t[j] - '0')) / 10) return 0;
        v = v * 10 + (u128)(t[j] - '0');
    }
    for (int64_t j = 0; j < k; j++) {
        if (v == 0) break;
        if (v > lim / 10) return 0;
        v *= 10;
    }
    if (v > lim) return 0;
    *out = neg ? -(i128)(v - 1) - 1 : (i128)v;
    return 1;
}

/* The shortest decimal text that reads back as x (what a binding's float prints as) */
static void dbl_shortest(double x, char *buf, size_t cap) {
    for (int p = 1; p <= 17; p++) {
        snprintf(buf, cap, "%.*e", p - 1, x);
        if (strtod(buf, NULL) == x) return;
    }
}

/* x cast to float32 / float16 (round to nearest even) and widened back; inf when it overflows */
static double cast_f32(double x) {
    if (fabs(x) >= 0x1.ffffffp127) return x < 0 ? -INFINITY : INFINITY; /* half way past FLT_MAX rounds to inf */
    return (double)(float)x;
}
static double cast_f16(double x) {
    double a = fabs(x);
    if (a >= 65520.0) return x < 0 ? -INFINITY : INFINITY; /* half way between 65504 and 2^16 rounds to inf */
    if (a == 0) return x;
    int e;
    frexp(a, &e); /* a = f * 2^e, 0.5 <= f < 1: the unit in the last place is 2^(e - 11), at least 2^-24 */
    int q = e - 11 < -24 ? -24 : e - 11;
    double r = ldexp(nearbyint(ldexp(a, -q)), q);
    return x < 0 ? -r : r;
}

/* A number given for a float, integer or decimal column, as a double; 0 when it is not a number */
static int value_double(const AuraValue *v, double *out) {
    switch (v->kind) {
    case AURA_V_INT: *out = (double)v->i; return 1;
    case AURA_V_UINT: *out = (double)v->u; return 1;
    case AURA_V_FLOAT: *out = v->f; return 1;
    case AURA_V_DECIMAL: {
        char buf[128];
        int64_t n = v->len < 0 ? 0 : v->len;
        char *s = n < (int64_t)sizeof buf ? buf : (char *)malloc((size_t)n + 1);
        if (!s) return -1;
        if (n) memcpy(s, v->text, (size_t)n);
        s[n] = 0;
        char *end;
        double d = strtod(s, &end);
        int ok = end != s;
        if (s != buf) free(s);
        if (!ok) return 0;
        *out = d;
        return 1;
    }
    default: return 0;
    }
}

static int cmp_i64(const void *a, const void *b) { int64_t x = *(const int64_t *)a, y = *(const int64_t *)b; return (x > y) - (x < y); }
static int cmp_u64(const void *a, const void *b) { uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return (x > y) - (x < y); }
static int cmp_f64(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }
static int cmp_i128(const void *a, const void *b) { i128 x, y; memcpy(&x, a, 16); memcpy(&y, b, 16); return (x > y) - (x < y); }
static int cmp_bytes(const void *a, const void *b) {
    const FBytes *x = (const FBytes *)a, *y = (const FBytes *)b;
    if (x->n != y->n) return (x->n > y->n) - (x->n < y->n);
    return x->n ? memcmp(x->p, y->p, (size_t)x->n) : 0;
}

static int has_i64(const FPred *P, int64_t x) {
    if (!P->n || x < P->i64[0] || x > P->i64[P->n - 1]) return 0; /* sorted: outside the values' range */
    if (P->n <= 8) { for (int64_t k = 0; k < P->n; k++) if (P->i64[k] == x) return 1; return 0; }
    int64_t a = 0, b = P->n; /* the first value >= x */
    while (a < b) { int64_t m = (a + b) >> 1; if (P->i64[m] < x) a = m + 1; else b = m; }
    return a < P->n && P->i64[a] == x;
}
static int has_u64(const FPred *P, uint64_t x) {
    if (!P->n || x < P->u64[0] || x > P->u64[P->n - 1]) return 0; /* sorted: outside the values' range */
    if (P->n <= 8) { for (int64_t k = 0; k < P->n; k++) if (P->u64[k] == x) return 1; return 0; }
    int64_t a = 0, b = P->n; /* the first value >= x */
    while (a < b) { int64_t m = (a + b) >> 1; if (P->u64[m] < x) a = m + 1; else b = m; }
    return a < P->n && P->u64[a] == x;
}
static int has_f64(const FPred *P, double x) {
    if (!P->n || x < P->f64[0] || x > P->f64[P->n - 1]) return 0; /* sorted: outside the values' range */
    if (P->n <= 8) { for (int64_t k = 0; k < P->n; k++) if (P->f64[k] == x) return 1; return 0; }
    int64_t a = 0, b = P->n; /* the first value >= x */
    while (a < b) { int64_t m = (a + b) >> 1; if (P->f64[m] < x) a = m + 1; else b = m; }
    return a < P->n && P->f64[a] == x;
}
static int has_i128(const FPred *P, i128 x) {
    if (!P->n || x < P->i128v[0] || x > P->i128v[P->n - 1]) return 0; /* sorted: outside the values' range */
    if (P->n <= 8) { for (int64_t k = 0; k < P->n; k++) if (P->i128v[k] == x) return 1; return 0; }
    int64_t a = 0, b = P->n; /* the first value >= x */
    while (a < b) { int64_t m = (a + b) >> 1; if (P->i128v[m] < x) a = m + 1; else b = m; }
    return a < P->n && P->i128v[a] == x;
}
static int has_bytes(const FPred *P, const uint8_t *p, int64_t n) {
    FBytes key = {p, n};
    if (P->n <= 8) { for (int64_t k = 0; k < P->n; k++) if (!cmp_bytes(&P->bytes[k], &key)) return 1; return 0; }
    return bsearch(&key, P->bytes, (size_t)P->n, sizeof(FBytes), cmp_bytes) != NULL;
}

/* ---- Compiling one predicate ------------------------------------------------------------------------------ */
static int ptype(int rc, const char *nm, const char *want, const AuraValue *v) {
    return terr(rc, "where['%s']: expected %s, got %s", nm, want, vk_name(v->kind));
}

/* The column named nm in the view's columns (a book's table view: its derived columns too, not its hidden ones) */
static int find_column(const AuraFile *f, uint8_t view, const char *nm, uint32_t *out) {
    uint32_t *cols = NULL, nv = 0;
    int rc = view_columns(f, view, &cols, &nv);
    if (rc != AURA_OK) return rc;
    for (uint32_t j = 0; nm && j < nv; j++)
        if (!strcmp(ref_name(f, cols[j]), nm)) { *out = cols[j]; free(cols); return AURA_OK; }
    char list[768];
    size_t p = 0;
    list[0] = 0;
    for (uint32_t j = 0; j < nv && p + 4 < sizeof list; j++)
        p += (size_t)snprintf(list + p, sizeof list - p, "%s'%s'", j ? ", " : "", ref_name(f, cols[j]));
    free(cols);
    return terr(AURA_ERR_NOT_FOUND, "no column named '%s'; available: [%s]", nm ? nm : "(null)", list);
}

static int is_time_type(uint8_t t) {
    return t == AURA_T_TIMESTAMP || t == AURA_T_DATE32 || t == AURA_T_DATE64 || t == AURA_T_TIME32 ||
           t == AURA_T_TIME64 || t == AURA_T_DURATION;
}
static int is_float_type(uint8_t t) { return t == AURA_T_FLOAT16 || t == AURA_T_FLOAT32 || t == AURA_T_FLOAT64; }

/* The values of one predicate in the column's domain */
static int pred_values(const AuraFile *f, const AuraPredicate *q, FPred *P) {
    const char *nm = ref_name(f, P->col);
    const AuraLogical *lg = P->col >= DERIVED_REF ? &f->derived[P->col - DERIVED_REF].logical : &f->schema.columns[P->col].logical;
    const uint8_t t = lg->type;
    const uint32_t nv = q->nvalues;
    int64_t n = 0;
    size_t cap = nv ? nv : 1;
    if (is_float_type(t)) {
        P->cmp = FV_F64;
        if (!(P->f64 = (double *)malloc(8 * cap))) return AURA_ERR_NOMEM;
        for (uint32_t k = 0; k < nv; k++) {
            const AuraValue *v = &q->values[k];
            if (v->kind == AURA_V_NULL) { P->want_null = 1; continue; }
            double x;
            int ok = value_double(v, &x);
            if (ok < 0) return AURA_ERR_NOMEM;
            if (!ok) {
                if (v->kind == AURA_V_DECIMAL) continue; /* text that is no number matches nothing */
                return ptype(AURA_ERR_TYPE, nm, "number", v);
            }
            if (x != x) { P->want_nan = 1; continue; }
            double cx = t == AURA_T_FLOAT16 ? cast_f16(x) : t == AURA_T_FLOAT32 ? cast_f32(x) : x;
            if (isinf(x) || !isinf(cx)) P->f64[n++] = cx;
        }
        qsort(P->f64, (size_t)n, 8, cmp_f64);
    } else if (t == AURA_T_NULL) {
        P->cmp = FV_NONE;
        for (uint32_t k = 0; k < nv; k++) P->want_null |= q->values[k].kind == AURA_V_NULL;
    } else if (t == AURA_T_BOOL) {
        P->cmp = FV_BOOL;
        for (uint32_t k = 0; k < nv; k++) {
            const AuraValue *v = &q->values[k];
            if (v->kind == AURA_V_NULL) P->want_null = 1;
            else if (v->kind != AURA_V_BOOL) return ptype(AURA_ERR_TYPE, nm, "bool", v);
            else if (v->i) P->want_true = 1;
            else P->want_false = 1;
        }
    } else if (t == AURA_T_STRING || t == AURA_T_BINARY || t == AURA_T_FIXED_BINARY || t == AURA_T_UUID) {
        const int text = t == AURA_T_STRING, w16 = t == AURA_T_UUID || (t == AURA_T_FIXED_BINARY && lg->fixed_width == 16);
        P->cmp = FV_BYTES;
        int64_t tot = 0;
        for (uint32_t k = 0; k < nv; k++) {
            const AuraValue *v = &q->values[k];
            if (v->kind == AURA_V_NULL) continue;
            if (v->kind != (text ? AURA_V_TEXT : AURA_V_BYTES))
                return ptype(AURA_ERR_TYPE, nm, text ? "str for text column" : w16 ? "16-byte bytes or UUID" :
                             "bytes for binary column", v);
            if (v->len < 0 || (v->len && !v->text)) return terr(AURA_ERR_ARGS, "where['%s']: a value without its bytes", nm);
            tot += v->len;
        }
        P->bytes = (FBytes *)malloc(sizeof(FBytes) * cap);
        P->store = (uint8_t *)malloc((size_t)(tot ? tot : 1));
        if (!P->bytes || !P->store) return AURA_ERR_NOMEM;
        int64_t at = 0;
        for (uint32_t k = 0; k < nv; k++) {
            const AuraValue *v = &q->values[k];
            if (v->kind == AURA_V_NULL) { P->want_null = 1; continue; }
            if (w16 && v->len != 16) continue; /* bytes of another length match no 16-byte value */
            if (v->len) memcpy(P->store + at, v->text, (size_t)v->len);
            P->bytes[n].p = P->store + at;
            P->bytes[n].n = v->len;
            at += v->len;
            n++;
        }
        qsort(P->bytes, (size_t)n, sizeof(FBytes), cmp_bytes);
    } else if (t == AURA_T_DECIMAL) {
        P->cmp = FV_I128;
        if (!(P->i128v = (i128 *)malloc(16 * cap))) return AURA_ERR_NOMEM;
        const int sc = lg->dec_scale;
        for (uint32_t k = 0; k < nv; k++) {
            const AuraValue *v = &q->values[k];
            i128 x;
            char buf[64];
            switch (v->kind) {
            case AURA_V_NULL: P->want_null = 1; continue;
            case AURA_V_INT: case AURA_V_UINT: {
                char *e = buf + sizeof buf;
                *--e = 0;
                uint64_t m = v->kind == AURA_V_UINT ? v->u : v->i < 0 ? 0 - (uint64_t)v->i : (uint64_t)v->i;
                do { *--e = (char)('0' + m % 10); m /= 10; } while (m);
                if (v->kind == AURA_V_INT && v->i < 0) *--e = '-';
                if (dec_text_scaled(e, (int64_t)strlen(e), sc, &x)) P->i128v[n++] = x;
                continue;
            }
            case AURA_V_FLOAT:
                if (!isfinite(v->f)) continue;
                dbl_shortest(v->f, buf, sizeof buf);
                if (dec_text_scaled(buf, (int64_t)strlen(buf), sc, &x)) P->i128v[n++] = x;
                continue;
            case AURA_V_DECIMAL: case AURA_V_TEXT:
                if (dec_text_scaled(v->text, v->len, sc, &x)) P->i128v[n++] = x;
                continue;
            default: return ptype(AURA_ERR_TYPE, nm, "Decimal or number", v);
            }
        }
        qsort(P->i128v, (size_t)n, 16, cmp_i128);
    } else if (is_time_type(t)) {
        P->cmp = FV_I64;
        if (!(P->i64 = (int64_t *)malloc(8 * cap))) return AURA_ERR_NOMEM;
        for (uint32_t k = 0; k < nv; k++) {
            const AuraValue *v = &q->values[k];
            switch (v->kind) {
            case AURA_V_NULL: P->want_null = 1; continue;
            case AURA_V_INT: P->i64[n++] = v->i; continue; /* the column's own value */
            case AURA_V_UINT: continue;                    /* beyond every value of the column */
            case AURA_V_TEXT: case AURA_V_TIME: case AURA_V_DATE: {
                int64_t x;
                int rc = aura_file_time_ticks(f, P->col, v, &x);
                if (rc < 0) {
                    char why[1024];
                    memcpy(why, aura_last_error(), sizeof why); /* terr writes the same buffer */
                    why[sizeof why - 1] = 0;
                    return terr(rc, "where['%s']: %.900s", nm, why);
                }
                if (rc == 1) P->i64[n++] = x;
                continue;
            }
            default: return ptype(AURA_ERR_TYPE, nm, "a time or an int", v);
            }
        }
        qsort(P->i64, (size_t)n, 8, cmp_i64);
    } else if (t >= AURA_T_INT8 && t <= AURA_T_UINT64) {
        static const int64_t lo[8] = {INT8_MIN, INT16_MIN, INT32_MIN, INT64_MIN, 0, 0, 0, 0};
        static const int64_t hi[8] = {INT8_MAX, INT16_MAX, INT32_MAX, INT64_MAX, UINT8_MAX, UINT16_MAX, UINT32_MAX, 0};
        const int u64 = t == AURA_T_UINT64, ti = t - AURA_T_INT8;
        P->cmp = u64 ? FV_U64 : FV_I64;
        P->i64 = (int64_t *)malloc(8 * cap);
        P->u64 = (uint64_t *)malloc(8 * cap);
        if (!P->i64 || !P->u64) return AURA_ERR_NOMEM;
        for (uint32_t k = 0; k < nv; k++) {
            const AuraValue *v = &q->values[k];
            i128 x;
            switch (v->kind) {
            case AURA_V_NULL: P->want_null = 1; continue;
            case AURA_V_INT: x = v->i; break;
            case AURA_V_UINT: x = (i128)v->u; break;
            case AURA_V_FLOAT:
                if (!isfinite(v->f) || v->f != trunc(v->f) || v->f < -0x1p127 || v->f >= 0x1p127) continue;
                x = (i128)v->f;
                break;
            case AURA_V_DECIMAL:
                if (!dec_text_scaled(v->text, v->len, 0, &x)) continue;
                break;
            default: return ptype(AURA_ERR_TYPE, nm, "number for integer column", v);
            }
            if (u64) { if (x >= 0 && x <= (i128)UINT64_MAX) P->u64[n++] = (uint64_t)x; }
            else if (x >= lo[ti] && x <= hi[ti]) P->i64[n++] = (int64_t)x;
        }
        if (u64) qsort(P->u64, (size_t)n, 8, cmp_u64);
        else qsort(P->i64, (size_t)n, 8, cmp_i64);
        /* an explicit-schema int64 lane may hold values beyond 64 bits (16 bytes per row): compare as i128 */
        if (!u64 && !(P->i128v = (i128 *)malloc(16 * cap))) return AURA_ERR_NOMEM;
        for (int64_t k = 0; !u64 && k < n; k++) P->i128v[k] = P->i64[k];
    } else {
        return terr(AURA_ERR_TYPE, "where['%s']: unsupported column type %u", nm, t);
    }
    P->n = n;
    return AURA_OK;
}

static int pred_compile(const AuraFile *f, const AuraReadOptions *o, const AuraPredicate *q, FPred *P) {
    const AuraSchema *s = &f->schema;
    memset(P, 0, sizeof *P);
    if (q->nvalues && !q->values) return terr(AURA_ERR_ARGS, "where['%s']: nvalues without values", q->column ? q->column : "");
    int rc = find_column(f, o->view, q->column, &P->col);
    if (rc != AURA_OK) return rc;
    if (P->col < DERIVED_REF && o->view == AURA_VIEW_LEVELS && s->columns[P->col].axis == 1)
        return terr(AURA_ERR_ARGS, "where cannot filter level column '%s' when a book is read as messages and levels "
                                   "(nested=True, or a scan)", s->columns[P->col].name);
    rc = pred_values(f, q, P);
    if (rc != AURA_OK) return rc;
    switch (P->cmp) {
    case FV_F64:  P->matches_zero = (uint8_t)has_f64(P, 0.0); break;
    case FV_I64:  P->matches_zero = (uint8_t)has_i64(P, 0); break;
    case FV_U64:  P->matches_zero = (uint8_t)has_u64(P, 0); break;
    case FV_I128: P->matches_zero = (uint8_t)has_i128(P, 0); break;
    case FV_BOOL: P->matches_zero = P->want_false; break;
    default: break;
    }
    const int flat_empty = (o->view == AURA_VIEW_TABLE && book_layout(f) == 1 && book_empty_table(f));
    int may_have_null = 0;
    if (P->col < DERIVED_REF) {
        const AuraColumn *c = &s->columns[P->col];
        may_have_null = (c->logical.type == AURA_T_NULL) ||
                        ((c->column_flags & AURA_COL_NULLABLE) != 0) ||
                        (flat_empty && c->axis == 1);
        if (c->text_form == AURA_TEXT_UUID) aura_once(&hex2_once, hex2_init);
        if (c->text_form && f->str_count[P->col] > 0) {
            rc = aura_file_str_dict(f, P->col, &P->tf_ndict, &P->tf_doffs, &P->tf_dbytes);
            if (rc != AURA_OK) return rc;
        }
        if (P->cmp == FV_BYTES && !c->text_form && c->phys_kind == AURA_KIND_STR) {
            int64_t nd = 0;
            const int64_t *doffs = NULL;
            const uint8_t *dbytes = NULL;
            rc = aura_file_str_dict(f, P->col, &nd, &doffs, &dbytes);
            if (rc != AURA_OK) return rc;
            if (c->logical.type == AURA_T_FIXED_BINARY) {
                for (int64_t k = 0; k < nd; k++)
                    if (doffs[k + 1] - doffs[k] != (int64_t)c->logical.fixed_width)
                        return terr(AURA_ERR_CORRUPT, "column '%s': a value is not %u bytes long (the file is damaged)",
                                    c->name, c->logical.fixed_width);
            }
            P->lut = (uint8_t *)malloc((size_t)(nd ? nd : 1));
            if (!P->lut) return AURA_ERR_NOMEM;
            P->nlut = nd;
            int64_t hits = 0;
            for (int64_t k = 0; k < nd; k++) {
                uint8_t h = (uint8_t)(P->n && has_bytes(P, dbytes + doffs[k], doffs[k + 1] - doffs[k]));
                P->lut[k] = h;
                hits += h;
            }
            if (hits > 0) {
                P->match_ids = (int64_t *)malloc(sizeof(int64_t) * (size_t)hits);
                if (!P->match_ids) return AURA_ERR_NOMEM;
                int64_t at = 0;
                for (int64_t k = 0; k < nd; k++) if (P->lut[k]) P->match_ids[at++] = k;
                P->nmatch = hits;
                if (hits == 1) P->single_id = (int32_t)P->match_ids[0];
            }
        }
    } else {
        const AuraDerived *e = &f->derived[P->col - DERIVED_REF];
        const uint8_t role = e->role & AURA_ROLE_MASK;
        if (role == AURA_ROLE_SIDE) {
            may_have_null = (e->logical.type == AURA_T_NULL) || flat_empty;
            const uint8_t t = e->logical.type;
            if (t == AURA_T_NULL) {
                P->side_match[0] = P->side_match[1] = P->want_null;
            } else if (t == AURA_T_BOOL) {
                P->side_match[0] = (e->value[0][0] != 0) ? P->want_true : P->want_false;
                P->side_match[1] = (e->value[1][0] != 0) ? P->want_true : P->want_false;
            } else if (t >= AURA_T_INT8 && t <= AURA_T_UINT64) {
                for (int g = 0; g < 2; g++) {
                    if (t == AURA_T_UINT64) {
                        uint64_t v = 0; memcpy(&v, e->value[g], 8);
                        P->side_match[g] = (uint8_t)has_u64(P, v);
                    } else {
                        int64_t v = 0;
                        switch (t) {
                        case AURA_T_INT8:   { int8_t x = 0;   memcpy(&x, e->value[g], 1); v = x; break; }
                        case AURA_T_INT16:  { int16_t x = 0;  memcpy(&x, e->value[g], 2); v = x; break; }
                        case AURA_T_INT32:  { int32_t x = 0;  memcpy(&x, e->value[g], 4); v = x; break; }
                        case AURA_T_INT64:  { int64_t x = 0;  memcpy(&x, e->value[g], 8); v = x; break; }
                        case AURA_T_UINT8:  { uint8_t x = 0;  memcpy(&x, e->value[g], 1); v = x; break; }
                        case AURA_T_UINT16: { uint16_t x = 0; memcpy(&x, e->value[g], 2); v = x; break; }
                        case AURA_T_UINT32: { uint32_t x = 0; memcpy(&x, e->value[g], 4); v = x; break; }
                        default: break;
                        }
                        P->side_match[g] = (uint8_t)has_i64(P, v);
                    }
                }
            } else if (P->cmp == FV_BYTES) {
                P->lut = (uint8_t *)malloc(2);
                if (!P->lut) return AURA_ERR_NOMEM;
                P->nlut = 2;
                P->lut[0] = (uint8_t)(P->n && has_bytes(P, e->value[0], e->value_len[0]));
                P->lut[1] = (uint8_t)(P->n && has_bytes(P, e->value[1], e->value_len[1]));
                P->side_match[0] = P->lut[0];
                P->side_match[1] = P->lut[1];
                P->nmatch = P->lut[0] + P->lut[1];
                if (P->nmatch == 1) P->single_id = P->lut[1] ? 1 : 0;
            }
            if (t == AURA_T_NULL) {
                P->is_empty = !P->want_null;
                P->is_all   = P->want_null != 0;
            } else {
                P->is_empty = !P->side_match[0] && !P->side_match[1] && (!may_have_null || !P->want_null);
                P->is_all   =  P->side_match[0] &&  P->side_match[1] && (!may_have_null ||  P->want_null);
            }
            return AURA_OK;
        }
        if (role == AURA_ROLE_LEVEL_VALUE) {
            may_have_null = (e->missing == AURA_MISSING_NULL) ||
                            (e->column < s->num_columns &&
                             ((s->columns[e->column].column_flags & AURA_COL_NULLABLE) != 0 ||
                              s->columns[e->column].logical.type == AURA_T_NULL));
        }
    }
    /* Classify provably unsatisfiable (is_empty) and tautological (is_all) predicates. */
    const int null_can_match = may_have_null && P->want_null;
    const int null_always_ok = !may_have_null || P->want_null;
    switch (P->cmp) {
    case FV_NONE:
        P->is_empty = !P->want_null;
        P->is_all   = P->want_null != 0;
        break;
    case FV_BOOL:
        P->is_empty = !P->want_true && !P->want_false && !null_can_match;
        P->is_all   =  P->want_true &&  P->want_false && null_always_ok;
        break;
    case FV_F64:
        P->is_empty = P->n == 0 && !P->want_nan && !null_can_match;
        break;
    case FV_I64:
    case FV_U64:
    case FV_I128:
        P->is_empty = P->n == 0 && !null_can_match;
        break;
    case FV_BYTES:
        if (P->lut) {
            P->is_empty = P->nmatch == 0 && !null_can_match;
            P->is_all   = P->nlut >= 1 && P->nmatch == P->nlut && null_always_ok;
        } else {
            P->is_empty = P->n == 0 && !null_can_match;
        }
        break;
    default:
        break;
    }
    return AURA_OK;
}

static void filter_set_nthreads(RowFilter *F, int32_t nthreads) {
    if (F) {
        F->o.nthreads = nthreads;
        if (F->has_plan) F->plan.o.nthreads = nthreads;
    }
}

static int filter_is_empty(const RowFilter *F) { return F && F->empty; }
static int filter_is_all(const RowFilter *F) { return F && !F->empty && F->np == 0; }

static int filter_open(const AuraFile *f, const AuraReadOptions *o, RowFilter **out) {
    *out = NULL;
    if (o->nwhere && !o->where) return terr(AURA_ERR_ARGS, "nwhere without where");
    if (o->view == AURA_VIEW_DEPTH) return terr(AURA_ERR_ARGS, "the depth view returns its own columns and takes no where");
    RowFilter *F = (RowFilter *)calloc(1, sizeof(RowFilter));
    if (!F) return AURA_ERR_NOMEM;
    F->f = f;
    F->p = (FPred *)calloc(o->nwhere ? o->nwhere : 1, sizeof(FPred));
    F->names = (const char **)calloc(o->nwhere ? o->nwhere : 1, sizeof(char *));
    if (!F->p || !F->names) { filter_free(F); return AURA_ERR_NOMEM; }
    int rc = AURA_OK;
    for (uint32_t k = 0; k < o->nwhere && rc == AURA_OK; k++) {
        FPred *P = &F->p[k];
        rc = pred_compile(f, o, &o->where[k], P);
        F->np = k + 1;
    }
    if (rc != AURA_OK) { filter_free(F); return rc; }
    /* Check for provably empty conjunction and drop provably tautological predicates (e.g. 100%-matching
       constant-dictionary column on a non-nullable column). */
    uint32_t keep_n = 0;
    for (uint32_t k = 0; k < F->np; k++) {
        if (F->p[k].is_empty) F->empty = 1;
        if (F->p[k].is_all) {
            pred_free(&F->p[k]);
            continue;
        }
        if (keep_n != k) F->p[keep_n] = F->p[k];
        keep_n++;
    }
    F->np = keep_n;
    F->ncols = 0;
    for (uint32_t k = 0; k < F->np; k++) {
        FPred *P = &F->p[k];
        uint32_t j = 0;
        while (j < F->ncols && strcmp(F->names[j], ref_name(f, P->col))) j++;
        if (j == F->ncols) F->names[F->ncols++] = ref_name(f, P->col);
        P->out = j;
    }
    F->o = *o;
    for (int k = 0; k < 2; k++) {
        const AuraValue *v = k ? o->end : o->start;
        if (!v) continue;
        F->bound[k] = *v;
        if (v->kind == AURA_V_TEXT && v->text && v->len > 0) {
            if (!(F->bound_text[k] = (char *)malloc((size_t)v->len))) { filter_free(F); return AURA_ERR_NOMEM; }
            memcpy(F->bound_text[k], v->text, (size_t)v->len);
            F->bound[k].text = F->bound_text[k];
        }
        if (k) F->o.end = &F->bound[1];
        else F->o.start = &F->bound[0];
    }
    F->o.columns = F->names;
    F->o.ncolumns = F->ncols;
    F->o.where = NULL;
    F->o.nwhere = 0;
    F->o.allocator = NULL; /* the filter's own reads never reach the caller */
    F->o.out_flags = AURA_OUT_BOOL_BYTES | AURA_OUT_NULL_BYTES | AURA_OUT_TEXT_IDS_ONLY;
    if (!F->empty && F->np > 0) {
        rc = plan_open(f, &F->o, &F->plan, &F->plan_b0, &F->plan_b1);
        if (rc != AURA_OK) { plan_free(&F->plan); filter_free(F); return rc; }
        F->has_plan = 1;
    }
    *out = F;
    return AURA_OK;
}

/* ---- Matching --------------------------------------------------------------------------------------------- */
/* m[j] &= the value of row j of output o is one of the predicate's values (nulls: want_null).
   Strictly read-only on P so concurrent workers share RowFilter safely without synchronization. */
static int match_value(const FPred *P, const AuraArrayOut *o, uint8_t *m, int64_t n) {
    const uint8_t *nul = o->null_count ? o->validity : NULL; /* bytes, 1 = null */
    const uint8_t vt = o->values_type;
    if (P->cmp == FV_NONE || !o->values) { /* the NULL type: every row is null */
        if (nul || !o->values) {
            if (!P->want_null) memset(m, 0, (size_t)n);
        } else {
            memset(m, 0, (size_t)n);
        }
        return AURA_OK;
    }
#define FILTER_LOOP(EXPR)                                                                                          \
    for (int64_t j = 0; j < n; j++) {                                                                              \
        if (!m[j]) continue;                                                                                       \
        if (nul && nul[j]) { m[j] = P->want_null; continue; }                                                      \
        m[j] = (uint8_t)(EXPR);                                                                                    \
    }
    switch (P->cmp) {
    case FV_BOOL: {
        const uint8_t *restrict v = (const uint8_t *)o->values;
        const uint8_t wt = P->want_true, wf = P->want_false, wn = P->want_null;
        if (!nul) {
            if (wt && !wf)      for (int64_t j = 0; j < n; j++) m[j] &= (uint8_t)(v[j] != 0);
            else if (!wt && wf) for (int64_t j = 0; j < n; j++) m[j] &= (uint8_t)(v[j] == 0);
            else if (!wt && !wf) memset(m, 0, (size_t)n);
        } else {
            for (int64_t j = 0; j < n; j++) m[j] &= nul[j] ? wn : (v[j] ? wt : wf);
        }
        return AURA_OK;
    }
    case FV_F64: case FV_U64: case FV_I64: {
        if (P->cmp == FV_I64 && o->value_bytes == 16) break; /* an int64 lane beyond 64 bits: below */
        /* in strips of rows: the values widened to double / int64, then one vector pass per value to compare with
           (a few values, as a membership test does), or a binary search per row (many) */
        enum { STRIP = 2048 }; /* rows per strip: the widened values and the hits stay in the L1 cache */
        union { double d[STRIP]; int64_t i[STRIP]; uint64_t u[STRIP]; } x;
        uint8_t hit[STRIP];
        const int f = P->cmp == FV_F64;
        if (f && vt != AURA_T_FLOAT64 && vt != AURA_T_FLOAT32 && vt != AURA_T_FLOAT16)
            return terr(AURA_ERR_ARGS, "where: values of type %u are not floats", vt);
        const int sgn = vt != AURA_T_UINT8 && vt != AURA_T_UINT16 && vt != AURA_T_UINT32;
        for (int64_t j0 = 0; j0 < n; j0 += STRIP) {
            const int64_t c = n - j0 < STRIP ? n - j0 : STRIP;
            const double *xd = x.d; /* the strip's values: in place when they are already doubles / 64-bit */
            const int64_t *xi = x.i;
            const uint64_t *xu = x.u;
            if (f) {
                if (vt == AURA_T_FLOAT64) xd = (const double *)o->values + j0;
                else if (vt == AURA_T_FLOAT32) { const float *v = (const float *)o->values + j0; for (int64_t k = 0; k < c; k++) x.d[k] = v[k]; }
                else { const uint16_t *v = (const uint16_t *)o->values + j0; for (int64_t k = 0; k < c; k++) x.d[k] = half_to_double(v[k]); }
            } else if (P->cmp == FV_U64 || o->value_bytes == 8) {
                xi = (const int64_t *)o->values + j0;
                xu = (const uint64_t *)o->values + j0;
            } else {
#define WIDEN(T) { const T *v = (const T *)o->values + j0; for (int64_t k = 0; k < c; k++) x.i[k] = v[k]; }
                switch (o->value_bytes) {
                case 1: if (sgn) WIDEN(int8_t) else WIDEN(uint8_t) break;
                case 2: if (sgn) WIDEN(int16_t) else WIDEN(uint16_t) break;
                case 4: if (sgn) WIDEN(int32_t) else WIDEN(uint32_t) break;
                default: return terr(AURA_ERR_ARGS, "where: integer values of %u bytes", o->value_bytes);
                }
#undef WIDEN
            }
            uint8_t *restrict h = hit; /* restrict: the hit bytes do not alias the values, so the passes vectorize */
            if (P->n <= 2) { /* one vector pass per value */
                memset(h, 0, (size_t)c);
                for (int64_t q = 0; q < P->n; q++) {
                    if (f) { const double t = P->f64[q], *restrict xv = xd; for (int64_t k = 0; k < c; k++) h[k] |= (uint8_t)(xv[k] == t); }
                    else if (P->cmp == FV_U64) { const uint64_t t = P->u64[q], *restrict xv = xu; for (int64_t k = 0; k < c; k++) h[k] |= (uint8_t)(xv[k] == t); }
                    else { const int64_t t = P->i64[q], *restrict xv = xi; for (int64_t k = 0; k < c; k++) h[k] |= (uint8_t)(xv[k] == t); }
                }
            } else if (P->n) { /* a vector pass for the values' range, then a search for the rows inside it */
                if (f) {
                    const double lo = P->f64[0], hi = P->f64[P->n - 1], *restrict xv = xd;
                    for (int64_t k = 0; k < c; k++) h[k] = (uint8_t)((xv[k] >= lo) & (xv[k] <= hi));
                    for (int64_t k0 = 0; k0 < c; k0 += 8) { /* eight rows at a time: most strips have few in range */
                        uint64_t w8 = 0;
                        if (k0 + 8 <= c) memcpy(&w8, h + k0, 8); else w8 = 1;
                        if (!w8) continue;
                        for (int64_t k = k0; k < k0 + 8 && k < c; k++) if (h[k]) h[k] = (uint8_t)has_f64(P, xv[k]);
                    }
                } else if (P->cmp == FV_U64) {
                    const uint64_t lo = P->u64[0], hi = P->u64[P->n - 1], *restrict xv = xu;
                    for (int64_t k = 0; k < c; k++) h[k] = (uint8_t)((xv[k] >= lo) & (xv[k] <= hi));
                    for (int64_t k0 = 0; k0 < c; k0 += 8) { /* eight rows at a time: most strips have few in range */
                        uint64_t w8 = 0;
                        if (k0 + 8 <= c) memcpy(&w8, h + k0, 8); else w8 = 1;
                        if (!w8) continue;
                        for (int64_t k = k0; k < k0 + 8 && k < c; k++) if (h[k]) h[k] = (uint8_t)has_u64(P, xv[k]);
                    }
                } else {
                    const int64_t lo = P->i64[0], hi = P->i64[P->n - 1], *restrict xv = xi;
                    for (int64_t k = 0; k < c; k++) h[k] = (uint8_t)((xv[k] >= lo) & (xv[k] <= hi));
                    for (int64_t k0 = 0; k0 < c; k0 += 8) { /* eight rows at a time: most strips have few in range */
                        uint64_t w8 = 0;
                        if (k0 + 8 <= c) memcpy(&w8, h + k0, 8); else w8 = 1;
                        if (!w8) continue;
                        for (int64_t k = k0; k < k0 + 8 && k < c; k++) if (h[k]) h[k] = (uint8_t)has_i64(P, xv[k]);
                    }
                }
            } else {
                memset(h, 0, (size_t)c);
            }
            if (f && P->want_nan) for (int64_t k = 0; k < c; k++) h[k] |= (uint8_t)(xd[k] != xd[k]);
            uint8_t *mm = m + j0;
            if (nul) {
                const uint8_t *nn = nul + j0, wn = P->want_null;
                for (int64_t k = 0; k < c; k++) mm[k] &= nn[k] ? wn : hit[k];
            } else {
                for (int64_t k = 0; k < c; k++) mm[k] &= hit[k];
            }
        }
        return AURA_OK;
    }
    default: break;
    }
    switch (P->cmp) {
    case FV_I64:
        switch (o->value_bytes) {
        case 16: {
            const uint8_t *v = (const uint8_t *)o->values;
            FILTER_LOOP(({ i128 x; memcpy(&x, v + 16 * j, 16); has_i128(P, x); }))
            return AURA_OK;
        }
        default: return terr(AURA_ERR_ARGS, "where: integer values of %u bytes", o->value_bytes);
        }
    case FV_I128: {
        const uint8_t *v = (const uint8_t *)o->values;
        const uint32_t w = o->value_bytes;
        if (w == 4) { const int32_t *x = (const int32_t *)o->values; FILTER_LOOP(has_i128(P, x[j])) }
        else if (w == 8) { const int64_t *x = (const int64_t *)o->values; FILTER_LOOP(has_i128(P, x[j])) }
        else if (w == 16 || w == 32) {
            FILTER_LOOP(({
                i128 x;
                memcpy(&x, v + (size_t)w * j, 16);
                int fits = 1;
                if (w == 32) { /* the upper half must only repeat the sign of the lower half */
                    uint64_t s = x < 0 ? UINT64_MAX : 0, up[2];
                    memcpy(up, v + (size_t)w * j + 16, 16);
                    fits = up[0] == s && up[1] == s;
                }
                fits && has_i128(P, x);
            }))
        } else {
            return terr(AURA_ERR_ARGS, "where: decimal values of %u bytes", w);
        }
        return AURA_OK;
    }
    case FV_BYTES:
        if (P->lut || o->dict_offsets) { /* ids into the file's dictionary (pre-built P->lut is read-only) */
            const int32_t *restrict id = (const int32_t *)o->values;
            if (P->lut) {
                if (P->nmatch == 0) {
                    if (!nul) memset(m, 0, (size_t)n);
                    else { const uint8_t wn = P->want_null; for (int64_t j = 0; j < n; j++) m[j] &= nul[j] ? wn : 0; }
                } else if (P->nmatch == 1) {
                    const int32_t sid = P->single_id;
                    if (!nul) {
                        for (int64_t j = 0; j < n; j++) m[j] &= (uint8_t)(id[j] == sid);
                    } else {
                        const uint8_t wn = P->want_null;
                        for (int64_t j = 0; j < n; j++) m[j] &= nul[j] ? wn : (uint8_t)(id[j] == sid);
                    }
                } else if (P->nmatch == 2 && P->match_ids) {
                    const int32_t s0 = (int32_t)P->match_ids[0], s1 = (int32_t)P->match_ids[1];
                    if (!nul) {
                        for (int64_t j = 0; j < n; j++) m[j] &= (uint8_t)((id[j] == s0) | (id[j] == s1));
                    } else {
                        const uint8_t wn = P->want_null;
                        for (int64_t j = 0; j < n; j++) m[j] &= nul[j] ? wn : (uint8_t)((id[j] == s0) | (id[j] == s1));
                    }
                } else {
                    const uint8_t *lut = P->lut;
                    const uint64_t nd = (uint64_t)P->nlut;
                    FILTER_LOOP((uint64_t)(int64_t)id[j] < nd && lut[id[j]])
                }
            } else {
                const int64_t nd = o->dict_len;
                const int w4 = o->dict_offsets_width == 4;
                FILTER_LOOP(({
                    int hit = 0;
                    if (id[j] >= 0 && id[j] < nd && P->n) {
                        int64_t a = w4 ? ((const int32_t *)o->dict_offsets)[id[j]] : ((const int64_t *)o->dict_offsets)[id[j]];
                        int64_t b = w4 ? ((const int32_t *)o->dict_offsets)[id[j] + 1] : ((const int64_t *)o->dict_offsets)[id[j] + 1];
                        hit = has_bytes(P, o->dict_bytes + a, b - a);
                    }
                    hit;
                }))
            }
        } else if (o->offsets) { /* text formatted per row (text stored as numbers) */
            const uint8_t *bytes = (const uint8_t *)o->values;
            if (o->offsets_width == 4) { const int32_t *of = (const int32_t *)o->offsets; FILTER_LOOP(P->n && has_bytes(P, bytes + of[j], of[j + 1] - of[j])) }
            else { const int64_t *of = (const int64_t *)o->offsets; FILTER_LOOP(P->n && has_bytes(P, bytes + of[j], of[j + 1] - of[j])) }
        } else { /* fixed-width rows */
            const uint8_t *v = (const uint8_t *)o->values;
            const int64_t w = o->value_bytes;
            FILTER_LOOP(P->n && has_bytes(P, v + w * j, w))
        }
        return AURA_OK;
    default: return terr(AURA_ERR_ARGS, "where: unknown comparison");
    }
#undef FILTER_LOOP
}

/* Format 1.2 block pruning: can block b satisfy predicate P given its block-directory key statistics?
   Returns 1 if block b may hold a matching row (or has no key stats for P->col), 0 if it can be skipped safely. */
static int pred_block_may_match(const FPred *P, const AuraFile *f, int64_t b) {
    if (P->col >= f->schema.num_columns) return 1;
    const int8_t slot = f->key_slot[P->col];
    if (slot < 0) return 1;
    const KeyBlkStat *ks = &f->key_stats[b * (int64_t)f->nkey_cols + slot];
    if (P->want_null && ks->has_null) return 1;
    if (!ks->is_range && ks->count == 0) return 0;
    if (P->cmp == FV_BYTES && P->lut) {
        if (P->nmatch == 0) return 0;
        if (!ks->is_range) {
            const uint64_t *vs = f->key_set_vals + ks->set_off;
            for (uint8_t j = 0; j < ks->count; j++)
                if (vs[j] < (uint64_t)P->nlut && P->lut[vs[j]]) return 1;
            return 0;
        }
        if (P->nmatch == 1) {
            const uint64_t id = (uint64_t)P->match_ids[0];
            return id >= ks->lo && id <= ks->hi;
        }
        int64_t a = 0, e = P->nmatch;
        while (a < e) {
            int64_t m = (a + e) >> 1;
            if ((uint64_t)P->match_ids[m] < ks->lo) a = m + 1;
            else e = m;
        }
        return a < P->nmatch && (uint64_t)P->match_ids[a] <= ks->hi;
    }
    if (P->cmp == FV_I64) {
        if (P->n == 0) return 0;
        if (!ks->is_range) {
            const uint64_t *vs = f->key_set_vals + ks->set_off;
            for (uint8_t j = 0; j < ks->count; j++)
                if (has_i64(P, (int64_t)vs[j])) return 1;
            return 0;
        }
        const int64_t lo = (int64_t)ks->lo, hi = (int64_t)ks->hi;
        if (P->i64[P->n - 1] < lo || P->i64[0] > hi) return 0;
        int64_t a = 0, e = P->n;
        while (a < e) {
            int64_t m = (a + e) >> 1;
            if (P->i64[m] < lo) a = m + 1;
            else e = m;
        }
        return a < P->n && P->i64[a] <= hi;
    }
    if (P->cmp == FV_U64) {
        if (P->n == 0) return 0;
        if (!ks->is_range) {
            const uint64_t *vs = f->key_set_vals + ks->set_off;
            for (uint8_t j = 0; j < ks->count; j++)
                if (has_u64(P, vs[j])) return 1;
            return 0;
        }
        const uint64_t lo = ks->lo, hi = ks->hi;
        if (P->u64[P->n - 1] < lo || P->u64[0] > hi) return 0;
        int64_t a = 0, e = P->n;
        while (a < e) {
            int64_t m = (a + e) >> 1;
            if (P->u64[m] < lo) a = m + 1;
            else e = m;
        }
        return a < P->n && P->u64[a] <= hi;
    }
    return 1;
}

static int filter_block_may_match(const RowFilter *F, int64_t b) {
    if (F && F->empty) return 0;
    if (!F || F->f->nkey_cols == 0) return 1;
    for (uint32_t k = 0; k < F->np; k++)
        if (!pred_block_may_match(&F->p[k], F->f, b)) return 0;
    return 1;
}

/* The rows of a read of blocks [lo, hi) (the caller's window and view, restricted to blk_allow[b] != 0 when
   blk_allow is non-NULL) that every predicate holds on: *mask (one byte per row, caller frees), *n rows, *kept of
   them kept */
static int filter_rows(RowFilter *F, int64_t lo, int64_t hi, const uint8_t *blk_allow, uint8_t **mask, int64_t *n,
                       int64_t *kept) {
    *mask = NULL;
    *n = *kept = 0;
    if (F->empty) return AURA_OK;
    if (F->np == 0) {
        /* Every predicate was a tautology (e.g. 100%-matching constant dict): return all rows kept in O(1) when
           no window or empty-row injection requires decoding. */
        const AuraFile *f = F->f;
        const int flat = F->o.view == AURA_VIEW_TABLE && f->schema.num_groups > 0 && book_layout(f) != 2;
        const int has_win = (F->o.start && F->o.start->kind != AURA_V_NONE) ||
                            (F->o.end && F->o.end->kind != AURA_V_NONE);
        if (!has_win && !(flat && book_empty_table(f))) {
            int64_t b0 = lo < 0 ? 0 : lo;
            int64_t b1 = hi > f->nblocks ? f->nblocks : hi;
            if (b1 < b0) b1 = b0;
            int64_t rows = 0;
            for (int64_t b = b0; b < b1; b++) {
                if (blk_allow && !blk_allow[b]) continue;
                rows += flat ? f->blocks[b].child_rows : f->blocks[b].parent_rows;
            }
            uint8_t *m = (uint8_t *)malloc((size_t)(rows ? rows : 1));
            if (!m) return AURA_ERR_NOMEM;
            if (rows) memset(m, 1, (size_t)rows);
            *mask = m;
            *n = rows;
            *kept = rows;
            return AURA_OK;
        }
        /* Window or empty-row injection active with 0 remaining predicates: read only 1 column to count rows. */
        AuraReadOptions o1 = F->o;
        const char *one = f->schema.ts_column >= 0 ? f->schema.columns[f->schema.ts_column].name
                          : (f->schema.num_columns ? f->schema.columns[0].name : NULL);
        if (one) { o1.columns = &one; o1.ncolumns = 1; }
        AuraResult *r = NULL;
        int rc = read_rows(f, &o1, NULL, 0, lo, hi, blk_allow, &r);
        if (rc != AURA_OK) return rc;
        const int64_t rows = r->rows;
        aura_result_free(r);
        uint8_t *m = (uint8_t *)malloc((size_t)(rows ? rows : 1));
        if (!m) return AURA_ERR_NOMEM;
        if (rows) memset(m, 1, (size_t)rows);
        *mask = m;
        *n = rows;
        *kept = rows;
        return AURA_OK;
    }
    if (F->has_plan) {
        if (hi <= F->plan_b0 || lo >= F->plan_b1) return AURA_OK;
        if (F->plan.win_run && hi == lo + 1 && !F->plan.win_run[lo - F->plan.win_b0]) return AURA_OK;
    }
    AuraResult *r = NULL;
    int rc = F->has_plan ? read_rows_with_plan(&F->plan, F->plan_b0, F->plan_b1, NULL, 0, lo, hi, blk_allow, &r)
                         : read_rows(F->f, &F->o, NULL, 0, lo, hi, blk_allow, &r);
    if (rc != AURA_OK) return rc;
    const int64_t rows = r->rows;
    uint8_t *m = (uint8_t *)malloc((size_t)(rows ? rows : 1));
    if (!m) { aura_result_free(r); return AURA_ERR_NOMEM; }
    memset(m, 1, (size_t)rows);
    for (uint32_t k = 0; k < F->np && rc == AURA_OK; k++) {
        const FPred *P = &F->p[k];
        const AuraArrayOut *o = &r->cols[P->out];
        if (o->length != rows) rc = terr(AURA_ERR_ARGS, "where['%s']: not one value per row", o->name);
        else rc = match_value(P, o, m, rows);
    }
    aura_result_free(r);
    if (rc != AURA_OK) { free(m); return rc; }
    int64_t c = 0;
    for (int64_t j = 0; j < rows; j++) c += m[j];
    *mask = m;
    *n = rows;
    *kept = c;
    return AURA_OK;
}

/* ---- Single-pass streaming block-by-block filter-then-compact engine (F3) --------------------------------- */

/* Evaluate predicate P directly against decoded raw block buffer (data, nul, hi) starting at row `off` for `n`
   rows, updating m[0..n) in place (m[j] &= matches(row off + j)). Strictly read-only on P and f. */
static int match_block_col_at(const FPred *P, const AuraColumn *c, const void *data, const uint8_t *nul_base,
                              const int64_t *hi_base, int64_t off, int64_t n, uint8_t *m) {
    if (n <= 0) return AURA_OK;
    const AuraLogical *lg = &c->logical;
    const uint8_t t = lg->type;
    const uint8_t *nul = nul_base ? (nul_base + off) : NULL;
    if (P->cmp == FV_NONE || t == AURA_T_NULL) {
        if (!P->want_null) memset(m, 0, (size_t)n);
        return AURA_OK;
    }
    switch (P->cmp) {
    case FV_BOOL: {
        const uint8_t *restrict v = (const uint8_t *)data + off;
        const uint8_t wt = P->want_true, wf = P->want_false, wn = P->want_null;
        if (!nul) {
            if (wt && !wf)       for (int64_t j = 0; j < n; j++) m[j] &= (uint8_t)(v[j] != 0);
            else if (!wt && wf)  for (int64_t j = 0; j < n; j++) m[j] &= (uint8_t)(v[j] == 0);
            else if (!wt && !wf) memset(m, 0, (size_t)n);
        } else {
            for (int64_t j = 0; j < n; j++) m[j] &= nul[j] ? wn : (v[j] ? wt : wf);
        }
        return AURA_OK;
    }
    case FV_F64:
    case FV_U64:
    case FV_I64: {
        enum { STRIP = 2048 };
        union { double d[STRIP]; int64_t i[STRIP]; uint64_t u[STRIP]; } x;
        uint8_t hit[STRIP];
        const int is_f = (P->cmp == FV_F64);
        const int is_u = (P->cmp == FV_U64);
        const int64_t *hi = (!is_f && !is_u && t == AURA_T_INT64 && hi_base) ? (hi_base + off) : NULL;
        for (int64_t j0 = 0; j0 < n; j0 += STRIP) {
            const int64_t c0 = n - j0 < STRIP ? n - j0 : STRIP;
            const int64_t base = off + j0;
            const double *xd = x.d;
            const int64_t *xi = x.i;
            const uint64_t *xu = x.u;
            if (is_f) {
                if (t == AURA_T_FLOAT64) {
                    xd = (const double *)data + base;
                } else if (t == AURA_T_FLOAT32) {
                    if (c->phys_kind == AURA_KIND_INT64) {
                        const int64_t *v = (const int64_t *)data + base;
                        for (int64_t k = 0; k < c0; k++) x.d[k] = f32_bits_to_double((uint32_t)v[k]);
                    } else {
                        const double *v = (const double *)data + base;
                        for (int64_t k = 0; k < c0; k++) x.d[k] = f32_bits_to_double(f64_to_f32_bits(v[k]));
                    }
                } else {
                    const int64_t *v = (const int64_t *)data + base;
                    for (int64_t k = 0; k < c0; k++) x.d[k] = half_to_double((uint16_t)v[k]);
                }
            } else if (is_u) {
                xu = (const uint64_t *)data + base;
            } else {
                const int64_t *v = (const int64_t *)data + base;
                switch (t) {
                case AURA_T_INT8:   for (int64_t k = 0; k < c0; k++) x.i[k] = (int8_t)v[k]; break;
                case AURA_T_UINT8:  for (int64_t k = 0; k < c0; k++) x.i[k] = (uint8_t)v[k]; break;
                case AURA_T_INT16:  for (int64_t k = 0; k < c0; k++) x.i[k] = (int16_t)v[k]; break;
                case AURA_T_UINT16: for (int64_t k = 0; k < c0; k++) x.i[k] = (uint16_t)v[k]; break;
                case AURA_T_INT32:
                case AURA_T_DATE32:
                case AURA_T_TIME32: for (int64_t k = 0; k < c0; k++) x.i[k] = (int32_t)v[k]; break;
                case AURA_T_UINT32: for (int64_t k = 0; k < c0; k++) x.i[k] = (uint32_t)v[k]; break;
                default: xi = v; break;
                }
            }
            uint8_t *restrict h = hit;
            if (P->n == 1) {
                if (is_f) {
                    const double tv = P->f64[0], *restrict xv = xd;
                    for (int64_t k = 0; k < c0; k++) h[k] = (uint8_t)(xv[k] == tv);
                } else if (is_u) {
                    const uint64_t tv = P->u64[0], *restrict xv = xu;
                    for (int64_t k = 0; k < c0; k++) h[k] = (uint8_t)(xv[k] == tv);
                } else {
                    const int64_t tv = P->i64[0], *restrict xv = xi;
                    for (int64_t k = 0; k < c0; k++) h[k] = (uint8_t)(xv[k] == tv);
                }
            } else if (P->n == 2) {
                if (is_f) {
                    const double t0 = P->f64[0], t1 = P->f64[1], *restrict xv = xd;
                    for (int64_t k = 0; k < c0; k++) h[k] = (uint8_t)((xv[k] == t0) | (xv[k] == t1));
                } else if (is_u) {
                    const uint64_t t0 = P->u64[0], t1 = P->u64[1], *restrict xv = xu;
                    for (int64_t k = 0; k < c0; k++) h[k] = (uint8_t)((xv[k] == t0) | (xv[k] == t1));
                } else {
                    const int64_t t0 = P->i64[0], t1 = P->i64[1], *restrict xv = xi;
                    for (int64_t k = 0; k < c0; k++) h[k] = (uint8_t)((xv[k] == t0) | (xv[k] == t1));
                }
            } else if (P->n > 2) {
                if (is_f) {
                    const double lo = P->f64[0], hv = P->f64[P->n - 1], *restrict xv = xd;
                    for (int64_t k = 0; k < c0; k++) h[k] = (uint8_t)((xv[k] >= lo) & (xv[k] <= hv));
                    for (int64_t k0 = 0; k0 < c0; k0 += 8) {
                        uint64_t w8 = 0;
                        if (k0 + 8 <= c0) memcpy(&w8, h + k0, 8); else w8 = 1;
                        if (!w8) continue;
                        for (int64_t k = k0; k < k0 + 8 && k < c0; k++) if (h[k]) h[k] = (uint8_t)has_f64(P, xv[k]);
                    }
                } else if (is_u) {
                    const uint64_t lo = P->u64[0], hv = P->u64[P->n - 1], *restrict xv = xu;
                    for (int64_t k = 0; k < c0; k++) h[k] = (uint8_t)((xv[k] >= lo) & (xv[k] <= hv));
                    for (int64_t k0 = 0; k0 < c0; k0 += 8) {
                        uint64_t w8 = 0;
                        if (k0 + 8 <= c0) memcpy(&w8, h + k0, 8); else w8 = 1;
                        if (!w8) continue;
                        for (int64_t k = k0; k < k0 + 8 && k < c0; k++) if (h[k]) h[k] = (uint8_t)has_u64(P, xv[k]);
                    }
                } else {
                    const int64_t lo = P->i64[0], hv = P->i64[P->n - 1], *restrict xv = xi;
                    for (int64_t k = 0; k < c0; k++) h[k] = (uint8_t)((xv[k] >= lo) & (xv[k] <= hv));
                    for (int64_t k0 = 0; k0 < c0; k0 += 8) {
                        uint64_t w8 = 0;
                        if (k0 + 8 <= c0) memcpy(&w8, h + k0, 8); else w8 = 1;
                        if (!w8) continue;
                        for (int64_t k = k0; k < k0 + 8 && k < c0; k++) if (h[k]) h[k] = (uint8_t)has_i64(P, xv[k]);
                    }
                }
            } else {
                memset(h, 0, (size_t)c0);
            }
            if (is_f && P->want_nan)
                for (int64_t k = 0; k < c0; k++) h[k] |= (uint8_t)(xd[k] != xd[k]);
            if (hi) {
                /* An explicit-schema INT64 lane with exceptions may hold 128-bit values; any value outside
                   int64_t range has hi[j] != (lo[j] >> 63) and cannot match any 64-bit predicate target. */
                const int64_t *hh = hi + j0;
                const int64_t *ll = (const int64_t *)data + base;
                for (int64_t k = 0; k < c0; k++) h[k] &= (uint8_t)(hh[k] == (ll[k] >> 63));
            }
            uint8_t *mm = m + j0;
            if (nul) {
                const uint8_t *nn = nul + j0, wn = P->want_null;
                for (int64_t k = 0; k < c0; k++) mm[k] &= nn[k] ? wn : h[k];
            } else {
                for (int64_t k = 0; k < c0; k++) mm[k] &= h[k];
            }
        }
        return AURA_OK;
    }
    case FV_I128: {
        const int64_t *lo = (const int64_t *)data + off;
        const int64_t *hi = hi_base ? (hi_base + off) : NULL;
        const int w = lg->dec_width;
        if (w == 4 && !hi) {
            for (int64_t j = 0; j < n; j++) {
                if (lo[j] < INT32_MIN || lo[j] > INT32_MAX)
                    return terr(AURA_ERR_CORRUPT, "column '%s': a value does not fit decimal32 (the file is damaged)",
                                c->name);
            }
        }
        for (int64_t j = 0; j < n; j++) {
            if (!m[j]) continue;
            if (nul && nul[j]) { m[j] = P->want_null; continue; }
            int64_t l = lo[j], hv = hi ? hi[j] : (l >> 63);
            i128 x = (i128)(((u128)(uint64_t)hv << 64) | (u128)(uint64_t)l);
            m[j] = (uint8_t)has_i128(P, x);
        }
        return AURA_OK;
    }
    case FV_BYTES: {
        if (!c->text_form && c->phys_kind == AURA_KIND_STR && P->lut) {
            const int32_t *restrict id = (const int32_t *)data + off;
            if (P->nmatch == 0) {
                if (!nul) memset(m, 0, (size_t)n);
                else { const uint8_t wn = P->want_null; for (int64_t j = 0; j < n; j++) m[j] &= nul[j] ? wn : 0; }
            } else if (P->nmatch == 1) {
                const int32_t sid = P->single_id;
                if (!nul) {
                    for (int64_t j = 0; j < n; j++) m[j] &= (uint8_t)(id[j] == sid);
                } else {
                    const uint8_t wn = P->want_null;
                    for (int64_t j = 0; j < n; j++) m[j] &= nul[j] ? wn : (uint8_t)(id[j] == sid);
                }
            } else if (P->nmatch == 2 && P->match_ids) {
                const int32_t s0 = (int32_t)P->match_ids[0], s1 = (int32_t)P->match_ids[1];
                if (!nul) {
                    for (int64_t j = 0; j < n; j++) m[j] &= (uint8_t)((id[j] == s0) | (id[j] == s1));
                } else {
                    const uint8_t wn = P->want_null;
                    for (int64_t j = 0; j < n; j++) m[j] &= nul[j] ? wn : (uint8_t)((id[j] == s0) | (id[j] == s1));
                }
            } else {
                const uint8_t *lut = P->lut;
                const uint64_t nd = (uint64_t)P->nlut;
                if (!nul) {
                    for (int64_t j = 0; j < n; j++)
                        if (m[j]) m[j] = (uint8_t)((uint64_t)(int64_t)id[j] < nd && lut[id[j]]);
                } else {
                    const uint8_t wn = P->want_null;
                    for (int64_t j = 0; j < n; j++) {
                        if (!m[j]) continue;
                        if (nul[j]) { m[j] = wn; continue; }
                        m[j] = (uint8_t)((uint64_t)(int64_t)id[j] < nd && lut[id[j]]);
                    }
                }
            }
            return AURA_OK;
        }
        if (c->text_form) {
            const int64_t *exc = hi_base ? (hi_base + off) : NULL;
            const uint64_t lim = (uint64_t)P->tf_ndict;
            uint8_t tmp[64];
            if (c->text_form == AURA_TEXT_UUID) {
                const uint8_t *b16 = (const uint8_t *)data + 16 * off;
                const int w = c->text_arg >= AURA_UUID_HEX_LOWER ? 32 : 36;
                for (int64_t j = 0; j < n; j++) {
                    if (!m[j]) continue;
                    if (nul && nul[j]) { m[j] = P->want_null; continue; }
                    int64_t e = exc ? exc[j] : 0;
                    if (e) {
                        uint64_t k = (uint64_t)e - 1;
                        if (k >= lim)
                            return terr(AURA_ERR_CORRUPT, "column '%s': the file is damaged: a text column refers to "
                                                          "a string outside its dictionary", c->name);
                        m[j] = (uint8_t)(P->n && has_bytes(P, P->tf_dbytes + P->tf_doffs[k],
                                                           P->tf_doffs[k + 1] - P->tf_doffs[k]));
                    } else if (!P->n) {
                        m[j] = 0;
                    } else {
                        put_uuid(tmp, b16 + 16 * j, c->text_arg);
                        m[j] = (uint8_t)has_bytes(P, tmp, w);
                    }
                }
                return AURA_OK;
            }
            const int64_t *v = (const int64_t *)data + off;
            for (int64_t j = 0; j < n; j++) {
                if (!m[j]) continue;
                if (nul && nul[j]) { m[j] = P->want_null; continue; }
                int64_t e = exc ? exc[j] : 0;
                if (e) {
                    uint64_t k = (uint64_t)e - 1;
                    if (k >= lim)
                        return terr(AURA_ERR_CORRUPT, "column '%s': the file is damaged: a text column refers to "
                                                      "a string outside its dictionary", c->name);
                    m[j] = (uint8_t)(P->n && has_bytes(P, P->tf_dbytes + P->tf_doffs[k],
                                                       P->tf_doffs[k + 1] - P->tf_doffs[k]));
                } else if (!P->n) {
                    m[j] = 0;
                } else if (c->text_form == AURA_TEXT_INT) {
                    int len = dec_len_i64(v[j]);
                    put_dec_i64(tmp, v[j], len);
                    m[j] = (uint8_t)has_bytes(P, tmp, len);
                } else {
                    put_template(tmp, c, v[j]);
                    m[j] = (uint8_t)has_bytes(P, tmp, c->text_arg);
                }
            }
            return AURA_OK;
        }
        if (c->phys_kind == AURA_KIND_BYTES16) {
            const uint8_t *v = (const uint8_t *)data + 16 * off;
            if (P->n == 1 && P->bytes[0].n == 16) {
                uint64_t t0, t1;
                memcpy(&t0, P->bytes[0].p, 8);
                memcpy(&t1, P->bytes[0].p + 8, 8);
                for (int64_t j = 0; j < n; j++) {
                    if (!m[j]) continue;
                    if (nul && nul[j]) { m[j] = P->want_null; continue; }
                    uint64_t a0, a1;
                    memcpy(&a0, v + 16 * j, 8);
                    memcpy(&a1, v + 16 * j + 8, 8);
                    m[j] = (uint8_t)(a0 == t0 && a1 == t1);
                }
            } else {
                for (int64_t j = 0; j < n; j++) {
                    if (!m[j]) continue;
                    if (nul && nul[j]) { m[j] = P->want_null; continue; }
                    m[j] = (uint8_t)(P->n && has_bytes(P, v + 16 * j, 16));
                }
            }
            return AURA_OK;
        }
        return terr(AURA_ERR_ARGS, "where['%s']: unsupported bytes physical kind %u", c->name, c->phys_kind);
    }
    default:
        return terr(AURA_ERR_ARGS, "where: unknown comparison");
    }
}

/* Compute aligned layout of columns in `mask` using explicit per-column `has_hi[i]` and optional `force_c_nulls`
   (when empty_rows injects synthetic null child rows into non-nullable axis-1 columns). */
static size_t stream_cols_layout(const AuraSchema *s, const AuraMask *mask, const uint8_t *has_hi,
                                 int force_c_nulls, int64_t np, int64_t nc, uint8_t *base,
                                 void **data, uint8_t **nulls, int64_t **hi) {
    size_t off = 0;
    for (uint32_t i = 0; i < s->num_columns; i++) {
        if (!mask_has(mask, i)) continue;
        const AuraColumn *c = &s->columns[i];
        const size_t n = (size_t)(c->axis ? nc : np);
        const int need_nl = ((c->column_flags & AURA_COL_NULLABLE) != 0) || (c->axis && force_c_nulls);
        const size_t sz[3] = {dec_elem_size(c) * n, need_nl ? n : 0, has_hi[i] ? 8 * n : 0};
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

static void compact_gather_plain(void *dst, const void *src, const int64_t *idx, int64_t n, size_t esz) {
    if (n <= 0) return;
    switch (esz) {
    case 8: {
        uint64_t *d = (uint64_t *)dst;
        const uint64_t *s = (const uint64_t *)src;
        for (int64_t j = 0; j < n; j++) d[j] = s[idx[j]];
        break;
    }
    case 4: {
        uint32_t *d = (uint32_t *)dst;
        const uint32_t *s = (const uint32_t *)src;
        for (int64_t j = 0; j < n; j++) d[j] = s[idx[j]];
        break;
    }
    case 1: {
        uint8_t *d = (uint8_t *)dst;
        const uint8_t *s = (const uint8_t *)src;
        for (int64_t j = 0; j < n; j++) d[j] = s[idx[j]];
        break;
    }
    case 16: {
        uint8_t *d = (uint8_t *)dst;
        const uint8_t *s = (const uint8_t *)src;
        for (int64_t j = 0; j < n; j++) memcpy(d + 16 * (size_t)j, s + 16 * (size_t)idx[j], 16);
        break;
    }
    default: {
        uint8_t *d = (uint8_t *)dst;
        const uint8_t *s = (const uint8_t *)src;
        for (int64_t j = 0; j < n; j++) memcpy(d + esz * (size_t)j, s + esz * (size_t)idx[j], esz);
        break;
    }
    }
}

/* Gather with sentinel idx[j] < 0 representing a synthetic empty-message null row (fill_byte = 0 for data/hi,
   1 for nulls). */
static void compact_gather_vz(void *dst, const void *src, const int64_t *idx, int64_t n, size_t esz, uint8_t fill_byte) {
    if (n <= 0) return;
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (esz == 1) {
        if (!s) {
            for (int64_t j = 0; j < n; j++) d[j] = idx[j] < 0 ? fill_byte : 0;
        } else {
            for (int64_t j = 0; j < n; j++) d[j] = idx[j] < 0 ? fill_byte : s[idx[j]];
        }
        return;
    }
    for (int64_t j = 0; j < n; j++) {
        if (idx[j] < 0) memset(d + esz * (size_t)j, fill_byte, esz);
        else memcpy(d + esz * (size_t)j, s + esz * (size_t)idx[j], esz);
    }
}

typedef struct {
    const AuraFile  *f;
    const ReadPlan  *P;
    const RowFilter *F;
    int              flat, wide, levels, empty_rows;
    uint32_t        *p_preds, nppred;
    uint32_t        *c_preds, ncpred;
    AuraMask         p_want, p_exec, c_want, c_exec, rem_want, rem_exec, rest_mask;
    uint8_t          oform[AURA_MAX_COLUMNS];
    uint8_t          fform[AURA_MAX_COLUMNS];
    uint8_t          s1_form[AURA_MAX_COLUMNS];
    uint8_t          s2_form[AURA_MAX_COLUMNS];
    uint8_t          bb_has_hi[AURA_MAX_COLUMNS];
    uint8_t          out_has_hi[AURA_MAX_COLUMNS];
} StreamCtx;

static int stream_ctx_init(StreamCtx *ctx, const AuraFile *f, const ReadPlan *P, const RowFilter *F) {
    memset(ctx, 0, sizeof *ctx);
    const AuraSchema *s = &f->schema;
    const int layout = book_layout(f);
    ctx->f = f;
    ctx->P = P;
    ctx->F = F;
    ctx->flat       = (P->o.view == AURA_VIEW_TABLE && s->num_groups > 0 && layout != 2);
    ctx->wide       = (P->o.view == AURA_VIEW_TABLE && s->num_groups > 0 && layout == 2);
    ctx->levels     = (P->o.view == AURA_VIEW_LEVELS && s->num_groups > 0);
    ctx->empty_rows = (ctx->flat && layout == 1 && book_empty_table(f));
    if (F->np > 0) {
        ctx->p_preds = (uint32_t *)malloc(sizeof(uint32_t) * F->np);
        ctx->c_preds = (uint32_t *)malloc(sizeof(uint32_t) * F->np);
        if (!ctx->p_preds || !ctx->c_preds) {
            free(ctx->p_preds); free(ctx->c_preds);
            ctx->p_preds = ctx->c_preds = NULL;
            return AURA_ERR_NOMEM;
        }
    }
    uint8_t in_ppred[AURA_MAX_COLUMNS] = {0};
    uint8_t in_cpred[AURA_MAX_COLUMNS] = {0};
    for (uint32_t k = 0; k < F->np; k++) {
        const FPred *pr = &F->p[k];
        if (pr->col < DERIVED_REF) {
            if (s->columns[pr->col].axis == 0) {
                ctx->p_preds[ctx->nppred++] = k;
                mask_set(&ctx->p_want, pr->col);
                in_ppred[pr->col] = 1;
            } else {
                ctx->c_preds[ctx->ncpred++] = k;
                mask_set(&ctx->c_want, pr->col);
                in_cpred[pr->col] = 1;
            }
        } else {
            const AuraDerived *e = &f->derived[pr->col - DERIVED_REF];
            const uint8_t role = e->role & AURA_ROLE_MASK;
            ctx->c_preds[ctx->ncpred++] = k;
            if (role == AURA_ROLE_LEVEL_VALUE && e->column < s->num_columns) {
                mask_set(&ctx->c_want, e->column);
                in_cpred[e->column] = 1;
            }
        }
    }
    if (P->W.active && P->W.t.ts >= 0) mask_set(&ctx->p_want, (uint32_t)P->W.t.ts);
    for (uint32_t i = 0; i < s->num_columns; i++) {
        const AuraColumn *c = &s->columns[i];
        ctx->oform[i] = decode_form(c, P->o.out_flags);
        ctx->fform[i] = decode_form(c, F->o.out_flags);
        ctx->s1_form[i] = in_ppred[i] ? ctx->fform[i] : ctx->oform[i];
        ctx->s2_form[i] = in_cpred[i] ? ctx->fform[i] : ctx->oform[i];
        const int no_tf_exc = (c->text_form != 0 && f->str_count[i] == 0);
        const int cw = col_has_words(c) && !no_tf_exc;
        ctx->out_has_hi[i] = (uint8_t)(cw && !(ctx->oform[i] & AURA_OUT_F64));
        int need_hi = ctx->out_has_hi[i];
        if (cw && mask_has(&ctx->p_want, i) && !(ctx->s1_form[i] & AURA_OUT_F64)) need_hi = 1;
        if (cw && mask_has(&ctx->c_want, i) && !(ctx->s2_form[i] & AURA_OUT_F64)) need_hi = 1;
        ctx->bb_has_hi[i] = (uint8_t)need_hi;
        if (mask_has(&P->want, i)) {
            const int done1 = mask_has(&ctx->p_want, i) && ctx->s1_form[i] == ctx->oform[i];
            const int done2 = mask_has(&ctx->c_want, i) && ctx->s2_form[i] == ctx->oform[i];
            if (!done1 && !done2) mask_set(&ctx->rem_want, i);
        }
        if ((mask_has(&P->want, i) || mask_has(&ctx->c_want, i)) && !mask_has(&ctx->p_want, i))
            mask_set(&ctx->rest_mask, i);
    }
    aura_file_deps_mask(f, &ctx->p_want, &ctx->p_exec);
    aura_file_deps_mask(f, &ctx->c_want, &ctx->c_exec);
    aura_file_deps_mask(f, &ctx->rem_want, &ctx->rem_exec);
    return AURA_OK;
}

static void stream_ctx_free(StreamCtx *ctx) {
    free(ctx->p_preds);
    free(ctx->c_preds);
}

typedef struct {
    int64_t  np, nc;
    uint8_t  has_vz;
    uint8_t *mem; /* single malloc holding gc, vz, and compacted P->want columns */
    int64_t *gc[AURA_MAX_GROUPS];
    uint8_t *vz;
    void    *data[AURA_MAX_COLUMNS];
    uint8_t *nulls[AURA_MAX_COLUMNS];
    int64_t *hi[AURA_MAX_COLUMNS];
} StreamSeg;

typedef struct {
    uint8_t      *p_mem;
    uint8_t      *rest_mem;
    int64_t       maxp, maxc;
    int           rest_ready;
    void         *cols[AURA_MAX_COLUMNS];
    uint8_t      *nulls[AURA_MAX_COLUMNS];
    int64_t      *hi[AURA_MAX_COLUMNS];
    int64_t      *gc[AURA_MAX_GROUPS];
    uint8_t      *pmask;
    uint8_t      *cmask;
    uint8_t      *vmask;
    int64_t      *pkeep;
    int64_t      *ckeep;
    int64_t      *mstart;
    int64_t      *kept_gc[AURA_MAX_GROUPS];
    uint8_t      *kept_vz;
} StreamWorkerBuf;

static int stream_wb_init(StreamWorkerBuf *wb, const StreamCtx *ctx, int64_t maxp, int64_t maxc) {
    memset(wb, 0, sizeof *wb);
    const AuraSchema *s = &ctx->f->schema;
    if (maxp < 1) maxp = 1;
    if (maxc < 1) maxc = 1;
    wb->maxp = maxp;
    wb->maxc = maxc;
    /* Only allocate Stage-1 parent filter buffers up front; Stage-2/3 buffers + gc allocate lazily on first
       block with surviving parent rows so 0-match queries never allocate or fault non-filter columns. */
    if (mask_count(&ctx->p_want) > 0) {
        const size_t psz = stream_cols_layout(s, &ctx->p_want, ctx->bb_has_hi, 0, maxp, 0, NULL, NULL, NULL, NULL);
        wb->p_mem = (uint8_t *)rs_alloc(psz + 64);
        if (!wb->p_mem) return AURA_ERR_NOMEM;
        stream_cols_layout(s, &ctx->p_want, ctx->bb_has_hi, 0, maxp, 0, wb->p_mem, wb->cols, wb->nulls, wb->hi);
    }
    wb->pmask = (uint8_t *)malloc((size_t)maxp + 8);
    wb->pkeep = (int64_t *)malloc(sizeof(int64_t) * ((size_t)maxp + 1));
    if (!wb->pmask || !wb->pkeep) return AURA_ERR_NOMEM;
    return AURA_OK;
}

static int stream_wb_ensure_rest(StreamWorkerBuf *wb, const StreamCtx *ctx) {
    if (wb->rest_ready) return AURA_OK;
    const AuraSchema *s = &ctx->f->schema;
    const int64_t maxp = wb->maxp, maxc = wb->maxc;
    const size_t rsz = stream_cols_layout(s, &ctx->rest_mask, ctx->bb_has_hi, 0, maxp, maxc, NULL, NULL, NULL, NULL);
    const size_t gcsz = s->num_groups ? (((size_t)maxp * 8 + 63) / 64 * 64 + 64) : 0;
    const size_t tot = rsz + gcsz * (size_t)s->num_groups;
    if (tot > 0) {
        wb->rest_mem = (uint8_t *)rs_alloc(tot + 64);
        if (!wb->rest_mem) return AURA_ERR_NOMEM;
        for (int g = 0; g < s->num_groups; g++)
            wb->gc[g] = (int64_t *)(void *)(wb->rest_mem + gcsz * (size_t)g);
        if (rsz > 0)
            stream_cols_layout(s, &ctx->rest_mask, ctx->bb_has_hi, 0, maxp, maxc,
                               wb->rest_mem + gcsz * (size_t)s->num_groups, wb->cols, wb->nulls, wb->hi);
    }
    if (ctx->flat && ctx->ncpred > 0) {
        wb->cmask = (uint8_t *)malloc((size_t)maxc);
        if (!wb->cmask) return AURA_ERR_NOMEM;
    }
    if (ctx->flat) {
        int64_t ckcap = maxc + (ctx->empty_rows ? maxp : 0) + 1;
        wb->ckeep = (int64_t *)malloc(sizeof(int64_t) * (size_t)ckcap);
        if (!wb->ckeep) return AURA_ERR_NOMEM;
    }
    if (ctx->empty_rows) {
        wb->vmask   = (uint8_t *)malloc((size_t)maxp);
        wb->kept_vz = (uint8_t *)malloc((size_t)maxp);
        if (!wb->vmask || !wb->kept_vz) return AURA_ERR_NOMEM;
    }
    if (ctx->wide || ctx->levels) {
        wb->mstart = (int64_t *)malloc(sizeof(int64_t) * (size_t)maxp);
        if (!wb->mstart) return AURA_ERR_NOMEM;
    }
    for (int g = 0; g < s->num_groups; g++) {
        wb->kept_gc[g] = (int64_t *)malloc(sizeof(int64_t) * (size_t)maxp);
        if (!wb->kept_gc[g]) return AURA_ERR_NOMEM;
    }
    wb->rest_ready = 1;
    return AURA_OK;
}

static void stream_wb_free(StreamWorkerBuf *wb) {
    aura_aligned_free(wb->p_mem);
    aura_aligned_free(wb->rest_mem);
    free(wb->pmask);
    free(wb->cmask);
    free(wb->vmask);
    free(wb->pkeep);
    free(wb->ckeep);
    free(wb->mstart);
    free(wb->kept_vz);
    for (int g = 0; g < AURA_MAX_GROUPS; g++) free(wb->kept_gc[g]);
    memset(wb, 0, sizeof *wb);
}

static int filter_eval_block(const StreamCtx *ctx, StreamWorkerBuf *wb, WorkerScratch *ws,
                             int64_t b, StreamSeg *seg) {
    memset(seg, 0, sizeof *seg);
    const AuraFile *f = ctx->f;
    const AuraSchema *s = &f->schema;
    const AuraBlockInfo *bi = &f->blocks[b];
    const uint8_t *bptr = f->data + bi->offset;
    if (ctx->P->o.verify_crc && aura_crc32(bptr, (int64_t)bi->len, 0) != bi->crc32)
        return AURA_ERR_CRC;
    const int64_t pr = bi->parent_rows, cr = bi->child_rows;
    __atomic_fetch_add(&g_blocks_decoded, 1, __ATOMIC_RELAXED);
    if (pr == 0) return AURA_OK;

    AuraColOut outs[AURA_MAX_COLUMNS];
    int gc_decoded = 0;
    int rc = AURA_OK;

    /* ---- Stage 1: Parent-axis filter & time window (out_gc = NULL: skips book/child lanes in O(1)) ---- */
    memset(wb->pmask, 1, (size_t)pr);
    if (ctx->nppred > 0 || ctx->P->W.active) {
        memset(outs, 0, sizeof outs);
        for (uint32_t i = 0; i < s->num_columns; i++) {
            if (!mask_has(&ctx->p_want, i)) continue;
            outs[i].data       = wb->cols[i];
            outs[i].nulls      = wb->nulls[i];
            outs[i].hi         = wb->hi[i];
            outs[i].out_is_f64 = ctx->s1_form[i];
        }
        ws->cur_block = b;
        rc = decode_block_isa(s, f->str_count, ws, bptr, (int64_t)bi->len, pr, cr, bi->child_row0,
                              0, 0, &ctx->p_exec, &ctx->p_want, outs, NULL, NULL, 0);
        if (rc != AURA_OK) return rc;
        if (ctx->P->W.active) {
            const uint32_t ts = (uint32_t)ctx->P->W.t.ts;
            window_rows(&ctx->P->W, wb->cols[ts], (ctx->s1_form[ts] & AURA_OUT_F64) != 0,
                        wb->nulls[ts], pr, wb->pmask);
        }
        for (uint32_t k = 0; k < ctx->nppred && rc == AURA_OK; k++) {
            const FPred *P = &ctx->F->p[ctx->p_preds[k]];
            const uint32_t ci = P->col;
            rc = match_block_col_at(P, &s->columns[ci], wb->cols[ci], wb->nulls[ci], wb->hi[ci],
                                    0, pr, wb->pmask);
        }
        if (rc != AURA_OK) return rc;
        if (first_nonzero_chunk64(wb->pmask, pr) == pr) return AURA_OK;
    }

    /* Lazily allocate Stage-2/3 decode buffers and group_counts now that at least one parent row survived. */
    if ((rc = stream_wb_ensure_rest(wb, ctx)) != AURA_OK) return rc;

    /* ---- Stage 2: Child / derived predicates (only when ncpred > 0) ---- */
    if (ctx->ncpred > 0) {
        memset(outs, 0, sizeof outs);
        for (uint32_t i = 0; i < s->num_columns; i++) {
            if (!mask_has(&ctx->c_want, i)) continue;
            outs[i].data       = wb->cols[i];
            outs[i].nulls      = wb->nulls[i];
            outs[i].hi         = wb->hi[i];
            outs[i].out_is_f64 = ctx->s2_form[i];
        }
        ws->cur_block = b;
        rc = decode_block_isa(s, f->str_count, ws, bptr, (int64_t)bi->len, pr, cr, bi->child_row0,
                              0, 0, &ctx->c_exec, &ctx->c_want, outs, s->num_groups ? wb->gc : NULL, NULL, 0);
        if (rc != AURA_OK) return rc;
        gc_decoded = (s->num_groups > 0);
        if (ctx->flat) {
            int64_t pos = 0;
            for (int64_t m = 0; m < pr; m++) {
                int64_t tot = 0;
                for (int g = 0; g < s->num_groups; g++) tot += wb->gc[g][m];
                if (tot > 0) {
                    memset(wb->cmask + pos, wb->pmask[m], (size_t)tot);
                    pos += tot;
                    if (ctx->empty_rows) wb->vmask[m] = 0;
                } else if (ctx->empty_rows) {
                    wb->vmask[m] = wb->pmask[m];
                }
            }
            for (uint32_t k = 0; k < ctx->ncpred && rc == AURA_OK; k++) {
                const FPred *P = &ctx->F->p[ctx->c_preds[k]];
                if (P->col >= DERIVED_REF) {
                    /* AURA_ROLE_SIDE */
                    int64_t p2 = 0;
                    for (int64_t m = 0; m < pr; m++) {
                        int64_t tot = 0;
                        for (int g = 0; g < s->num_groups; g++) tot += wb->gc[g][m];
                        if (!wb->pmask[m]) { p2 += tot; continue; }
                        if (tot > 0) {
                            for (int g = 0; g < s->num_groups; g++) {
                                const int64_t cnt = wb->gc[g][m];
                                const uint8_t ok = g < 2 ? P->side_match[g] : P->side_match[1];
                                if (!ok && cnt > 0) memset(wb->cmask + p2, 0, (size_t)cnt);
                                p2 += cnt;
                            }
                        } else if (ctx->empty_rows && wb->vmask[m]) {
                            wb->vmask[m] &= P->want_null;
                        }
                    }
                } else {
                    const uint32_t ci = P->col;
                    rc = match_block_col_at(P, &s->columns[ci], wb->cols[ci], wb->nulls[ci], wb->hi[ci],
                                            0, cr, wb->cmask);
                    if (rc == AURA_OK && ctx->empty_rows) {
                        const uint8_t wn = P->want_null;
                        for (int64_t m = 0; m < pr; m++) wb->vmask[m] &= wn;
                    }
                }
            }
            if (rc != AURA_OK) return rc;
            const int any_c = cr > 0 && first_nonzero_chunk64(wb->cmask, cr) < cr;
            const int any_v = ctx->empty_rows && first_nonzero_chunk64(wb->vmask, pr) < pr;
            if (!any_c && !any_v) return AURA_OK;
        } else if (ctx->wide) {
            int64_t acc = 0;
            for (int64_t m = 0; m < pr; m++) {
                wb->mstart[m] = acc;
                for (int g = 0; g < s->num_groups; g++) acc += wb->gc[g][m];
            }
            for (uint32_t k = 0; k < ctx->ncpred && rc == AURA_OK; k++) {
                const FPred *P = &ctx->F->p[ctx->c_preds[k]];
                const AuraDerived *e = &f->derived[P->col - DERIVED_REF];
                const uint32_t ci = e->column;
                const AuraColumn *col = &s->columns[ci];
                const int g = e->group;
                const int64_t lev = e->level;
                for (int64_t m = 0; m < pr; m++) {
                    if (!wb->pmask[m]) continue;
                    if (lev >= wb->gc[g][m]) {
                        if (e->missing == AURA_MISSING_NONE) {
                            rc = terr(AURA_ERR_CORRUPT,
                                      "the file is damaged: a snapshot holds fewer levels than its table has columns");
                            break;
                        }
                        if (e->missing == AURA_MISSING_NULL) wb->pmask[m] = P->want_null;
                        else if (e->missing == AURA_MISSING_NAN) wb->pmask[m] = P->want_nan;
                        else wb->pmask[m] = P->matches_zero;
                    } else {
                        int64_t cidx = wb->mstart[m] + (g ? wb->gc[0][m] : 0) + lev;
                        rc = match_block_col_at(P, col, wb->cols[ci], wb->nulls[ci], wb->hi[ci],
                                                cidx, 1, &wb->pmask[m]);
                        if (rc != AURA_OK) break;
                    }
                }
            }
            if (rc != AURA_OK) return rc;
            if (first_nonzero_chunk64(wb->pmask, pr) == pr) return AURA_OK;
        }
    }

    /* ---- Stage 3: Remaining wanted columns (reusing Stage 1/2 decoded columns whenever forms match) ---- */
    if (mask_count(&ctx->rem_want) > 0 || (s->num_groups > 0 && !gc_decoded)) {
        memset(outs, 0, sizeof outs);
        for (uint32_t i = 0; i < s->num_columns; i++) {
            if (!mask_has(&ctx->rem_want, i)) continue;
            outs[i].data       = wb->cols[i];
            outs[i].nulls      = wb->nulls[i];
            outs[i].hi         = wb->hi[i];
            outs[i].out_is_f64 = ctx->oform[i];
        }
        ws->cur_block = b;
        rc = decode_block_isa(s, f->str_count, ws, bptr, (int64_t)bi->len, pr, cr, bi->child_row0,
                              0, 0, &ctx->rem_exec, &ctx->rem_want, outs,
                              (s->num_groups > 0 && !gc_decoded) ? wb->gc : NULL, NULL, 0);
        if (rc != AURA_OK) return rc;
    }

    /* ---- Block-local compaction in L2 cache ---- */
    int64_t out_np = 0, out_nc = 0;
    uint8_t has_vz = 0;
    int all_p = 0, all_c = 0;

    if (s->num_groups == 0) {
        /* 8-byte fast skip for sparse filters + branchless append inside non-zero words (zero branch
           mispredictions even at 50% random selectivity!). */
        const uint8_t *pm = wb->pmask;
        int64_t *pk = wb->pkeep;
        int64_t m = 0;
        for (; m + 8 <= pr; m += 8) {
            uint64_t w8;
            memcpy(&w8, pm + m, 8);
            if (!w8) continue;
            pk[out_np] = m;     out_np += pm[m];
            pk[out_np] = m + 1; out_np += pm[m + 1];
            pk[out_np] = m + 2; out_np += pm[m + 2];
            pk[out_np] = m + 3; out_np += pm[m + 3];
            pk[out_np] = m + 4; out_np += pm[m + 4];
            pk[out_np] = m + 5; out_np += pm[m + 5];
            pk[out_np] = m + 6; out_np += pm[m + 6];
            pk[out_np] = m + 7; out_np += pm[m + 7];
        }
        for (; m < pr; m++) { pk[out_np] = m; out_np += pm[m]; }
        if (out_np == 0) return AURA_OK;
        all_p = (out_np == pr);
    } else if (ctx->flat) {
        int64_t pos = 0;
        if (ctx->ncpred == 0) {
            for (int64_t m = 0; m < pr; m++) {
                int64_t tot = 0;
                for (int g = 0; g < s->num_groups; g++) tot += wb->gc[g][m];
                if (!wb->pmask[m]) { pos += tot; continue; }
                if (tot > 0) {
                    wb->pkeep[out_np] = m;
                    for (int g = 0; g < s->num_groups; g++) wb->kept_gc[g][out_np] = wb->gc[g][m];
                    if (ctx->empty_rows) wb->kept_vz[out_np] = 0;
                    for (int64_t j = 0; j < tot; j++) wb->ckeep[out_nc++] = pos + j;
                    out_np++;
                    pos += tot;
                } else if (ctx->empty_rows) {
                    wb->pkeep[out_np] = m;
                    for (int g = 0; g < s->num_groups; g++) wb->kept_gc[g][out_np] = 0;
                    wb->kept_vz[out_np] = 1;
                    wb->ckeep[out_nc++] = -1;
                    has_vz = 1;
                    out_np++;
                }
            }
        } else {
            for (int64_t m = 0; m < pr; m++) {
                int64_t tot = 0;
                for (int g = 0; g < s->num_groups; g++) tot += wb->gc[g][m];
                if (!wb->pmask[m]) { pos += tot; continue; }
                if (tot > 0) {
                    int64_t kg[AURA_MAX_GROUPS] = {0};
                    int64_t ktot = 0;
                    for (int g = 0; g < s->num_groups; g++) {
                        const int64_t cnt = wb->gc[g][m];
                        int64_t gkept = 0;
                        const uint8_t *cm = wb->cmask + pos;
                        for (int64_t j = 0; j < cnt; j++) {
                            wb->ckeep[out_nc] = pos + j;
                            uint8_t hit = cm[j];
                            out_nc += hit;
                            gkept += hit;
                        }
                        kg[g] = gkept;
                        ktot += gkept;
                        pos += cnt;
                    }
                    if (ktot > 0) {
                        wb->pkeep[out_np] = m;
                        for (int g = 0; g < s->num_groups; g++) wb->kept_gc[g][out_np] = kg[g];
                        if (ctx->empty_rows) wb->kept_vz[out_np] = 0;
                        out_np++;
                    }
                } else if (ctx->empty_rows && wb->vmask[m]) {
                    wb->pkeep[out_np] = m;
                    for (int g = 0; g < s->num_groups; g++) wb->kept_gc[g][out_np] = 0;
                    wb->kept_vz[out_np] = 1;
                    wb->ckeep[out_nc++] = -1;
                    has_vz = 1;
                    out_np++;
                }
            }
        }
        if (out_np == 0 || out_nc == 0) return AURA_OK;
        all_p = (out_np == pr);
        all_c = (!has_vz && out_nc == cr);
    } else {
        /* wide == 1 or levels == 1: keep every surviving parent message and ALL of its child rows. */
        int64_t acc = 0;
        for (int64_t m = 0; m < pr; m++) {
            int64_t tot = 0;
            for (int g = 0; g < s->num_groups; g++) tot += wb->gc[g][m];
            wb->mstart[m] = acc;
            acc += tot;
            if (!wb->pmask[m]) continue;
            wb->pkeep[out_np] = m;
            for (int g = 0; g < s->num_groups; g++) wb->kept_gc[g][out_np] = wb->gc[g][m];
            out_nc += tot;
            out_np++;
        }
        if (out_np == 0) return AURA_OK;
        all_p = (out_np == pr);
        all_c = (out_nc == cr);
    }

    /* Allocate one contiguous segment for this block's compacted kept rows. */
    const size_t gcsz = s->num_groups ? (((size_t)out_np * 8 + 63) / 64 * 64 + 64) : 0;
    const size_t vzsz = has_vz ? (((size_t)out_np + 63) / 64 * 64 + 64) : 0;
    const size_t csz  = stream_cols_layout(s, &ctx->P->want, ctx->out_has_hi, has_vz, out_np, out_nc,
                                           NULL, NULL, NULL, NULL);
    const size_t tot  = gcsz * (size_t)s->num_groups + vzsz + csz + 64;
    uint8_t *mem = (uint8_t *)malloc(tot ? tot : 64);
    if (!mem) return AURA_ERR_NOMEM;
    size_t off = 0;
    for (int g = 0; g < s->num_groups; g++) {
        seg->gc[g] = (int64_t *)(void *)(mem + off);
        memcpy(seg->gc[g], wb->kept_gc[g], 8 * (size_t)out_np);
        off += gcsz;
    }
    if (has_vz) {
        seg->vz = mem + off;
        memcpy(seg->vz, wb->kept_vz, (size_t)out_np);
        off += vzsz;
    }
    stream_cols_layout(s, &ctx->P->want, ctx->out_has_hi, has_vz, out_np, out_nc,
                       mem + off, seg->data, seg->nulls, seg->hi);

    for (uint32_t i = 0; i < s->num_columns; i++) {
        if (!mask_has(&ctx->P->want, i)) continue;
        const AuraColumn *c = &s->columns[i];
        const size_t esz = dec_elem_size(c);
        if (!c->axis) {
            if (all_p) {
                memcpy(seg->data[i], wb->cols[i], esz * (size_t)out_np);
                if (seg->nulls[i]) memcpy(seg->nulls[i], wb->nulls[i], (size_t)out_np);
                if (seg->hi[i]) memcpy(seg->hi[i], wb->hi[i], 8 * (size_t)out_np);
            } else {
                compact_gather_plain(seg->data[i], wb->cols[i], wb->pkeep, out_np, esz);
                if (seg->nulls[i]) compact_gather_plain(seg->nulls[i], wb->nulls[i], wb->pkeep, out_np, 1);
                if (seg->hi[i]) compact_gather_plain(seg->hi[i], wb->hi[i], wb->pkeep, out_np, 8);
            }
        } else if (out_nc > 0) {
            if (all_c) {
                memcpy(seg->data[i], wb->cols[i], esz * (size_t)out_nc);
                if (seg->nulls[i]) {
                    if (wb->nulls[i]) memcpy(seg->nulls[i], wb->nulls[i], (size_t)out_nc);
                    else memset(seg->nulls[i], 0, (size_t)out_nc);
                }
                if (seg->hi[i]) memcpy(seg->hi[i], wb->hi[i], 8 * (size_t)out_nc);
            } else if (ctx->flat) {
                if (has_vz) {
                    compact_gather_vz(seg->data[i], wb->cols[i], wb->ckeep, out_nc, esz, 0);
                    if (seg->nulls[i]) compact_gather_vz(seg->nulls[i], wb->nulls[i], wb->ckeep, out_nc, 1, 1);
                    if (seg->hi[i]) compact_gather_vz(seg->hi[i], wb->hi[i], wb->ckeep, out_nc, 8, 0);
                } else {
                    compact_gather_plain(seg->data[i], wb->cols[i], wb->ckeep, out_nc, esz);
                    if (seg->nulls[i]) compact_gather_plain(seg->nulls[i], wb->nulls[i], wb->ckeep, out_nc, 1);
                    if (seg->hi[i]) compact_gather_plain(seg->hi[i], wb->hi[i], wb->ckeep, out_nc, 8);
                }
            } else {
                /* wide / levels: copy each surviving message's contiguous child slice */
                uint8_t *dd = (uint8_t *)seg->data[i];
                const uint8_t *sd = (const uint8_t *)wb->cols[i];
                int64_t at = 0;
                for (int64_t k = 0; k < out_np; k++) {
                    const int64_t m = wb->pkeep[k];
                    int64_t cnt = 0;
                    for (int g = 0; g < s->num_groups; g++) cnt += wb->kept_gc[g][k];
                    if (cnt <= 0) continue;
                    const int64_t src0 = wb->mstart[m];
                    memcpy(dd + esz * (size_t)at, sd + esz * (size_t)src0, esz * (size_t)cnt);
                    if (seg->nulls[i]) memcpy(seg->nulls[i] + at, wb->nulls[i] + src0, (size_t)cnt);
                    if (seg->hi[i]) memcpy(seg->hi[i] + at, wb->hi[i] + src0, 8 * (size_t)cnt);
                    at += cnt;
                }
            }
        }
    }
    seg->np     = out_np;
    seg->nc     = out_nc;
    seg->has_vz = has_vz;
    seg->mem    = mem;
    return AURA_OK;
}

typedef struct {
    const StreamCtx  *ctx;
    const int64_t    *blks;
    int64_t           nblk;
    StreamWorkerBuf  *wbs;
    int               nwbs;
    int               taken;
    StreamSeg        *segs;
    int64_t           next;
    int               rc;
    char              err_msg[1024];
} StreamFilterJob;

static void *stream_filter_worker(void *arg) {
    StreamFilterJob *J = (StreamFilterJob *)arg;
    g_last_error[0] = 0;
    WorkerScratch *ws = tls_ws_take();
    const int slot = __atomic_fetch_add(&J->taken, 1, __ATOMIC_RELAXED);
    if (!ws || slot >= J->nwbs) {
        int z = 0;
        if (__atomic_compare_exchange_n(&J->rc, &z, AURA_ERR_NOMEM, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            memcpy(J->err_msg, g_last_error, sizeof J->err_msg);
        if (ws) tls_ws_give(ws);
        return NULL;
    }
    StreamWorkerBuf *wb = &J->wbs[slot];
    for (;;) {
        if (__atomic_load_n(&J->rc, __ATOMIC_RELAXED) != 0) break;
        const int64_t k = __atomic_fetch_add(&J->next, 1, __ATOMIC_RELAXED);
        if (k >= J->nblk) break;
        int rc = filter_eval_block(J->ctx, wb, ws, J->blks[k], &J->segs[k]);
        if (rc != AURA_OK) {
            int z = 0;
            if (__atomic_compare_exchange_n(&J->rc, &z, rc, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
                memcpy(J->err_msg, g_last_error, sizeof J->err_msg);
            break;
        }
    }
    tls_ws_give(ws);
    return NULL;
}

typedef struct {
    const AuraFile  *f;
    const AuraMask  *want;
    const StreamSeg *segs;
    const int64_t   *p_off;
    const int64_t   *c_off;
    int64_t          nblk;
    int              any_vz;
    Dec             *d;
    int64_t          next;
} StreamAssembleJob;

static void *stream_assemble_worker(void *arg) {
    StreamAssembleJob *J = (StreamAssembleJob *)arg;
    const AuraSchema *s = &J->f->schema;
    Dec *d = J->d;
    for (;;) {
        const int64_t k = __atomic_fetch_add(&J->next, 1, __ATOMIC_RELAXED);
        if (k >= J->nblk) break;
        const StreamSeg *sg = &J->segs[k];
        if (!sg->mem) continue;
        const int64_t po = J->p_off[k], co = J->c_off[k];
        for (int g = 0; g < s->num_groups; g++)
            if (sg->np > 0) memcpy(d->gc[g] + po, sg->gc[g], 8 * (size_t)sg->np);
        if (J->any_vz && sg->np > 0) {
            if (sg->has_vz) memcpy(d->vz + po, sg->vz, (size_t)sg->np);
            else memset(d->vz + po, 0, (size_t)sg->np);
        }
        for (uint32_t i = 0; i < s->num_columns; i++) {
            if (!mask_has(J->want, i)) continue;
            const AuraColumn *c = &s->columns[i];
            const size_t esz = dec_elem_size(c);
            const int64_t off = c->axis ? co : po;
            const int64_t sn  = c->axis ? sg->nc : sg->np;
            if (sn <= 0) continue;
            memcpy((uint8_t *)d->data[i] + esz * (size_t)off, sg->data[i], esz * (size_t)sn);
            if (d->nulls[i]) {
                if (sg->nulls[i]) memcpy(d->nulls[i] + off, sg->nulls[i], (size_t)sn);
                else memset(d->nulls[i] + off, 0, (size_t)sn);
            }
            if (d->hi[i]) memcpy(d->hi[i] + off, sg->hi[i], 8 * (size_t)sn);
        }
    }
    return NULL;
}

/* Assemble compacted per-block segments segs[0..nblk) in exact block order into final Dec d (backed by pre->slab
   when pre is pre-sized). Frees every segs[k].mem on completion. */
static int stream_assemble_and_build(const StreamCtx *ctx, StreamSeg *segs, int64_t nblk,
                                     int64_t b0, int64_t b1, int32_t nthreads, AuraResult **out) {
    const AuraFile *f = ctx->f;
    const AuraSchema *s = &f->schema;
    const ReadPlan *P = ctx->P;
    int64_t *p_off = (int64_t *)malloc(sizeof(int64_t) * (size_t)(nblk + 1));
    int64_t *c_off = (int64_t *)malloc(sizeof(int64_t) * (size_t)(nblk + 1));
    if (!p_off || !c_off) { free(p_off); free(c_off); return AURA_ERR_NOMEM; }
    int64_t tot_np = 0, tot_nc = 0;
    int any_vz = 0;
    for (int64_t k = 0; k < nblk; k++) {
        p_off[k] = tot_np;
        c_off[k] = tot_nc;
        tot_np += segs[k].np;
        tot_nc += segs[k].nc;
        any_vz |= segs[k].has_vz;
    }
    p_off[nblk] = tot_np;
    c_off[nblk] = tot_nc;

    ReadPlan P_nowin = *P;
    P_nowin.W.active = 0;

    Dec d;
    int rc = dec_init(&d, s->num_columns, s->num_groups);
    if (rc != AURA_OK) { free(p_off); free(c_off); return rc; }
    d.al = P->o.allocator;
    d.np = tot_np;
    d.nc = tot_nc;

    AuraResult *pre = NULL;
    int slab_axes = 0;
    if (tot_np > 0 && !any_vz) {
        size_t est = plan_result_bytes(&P_nowin, tot_np, tot_nc, 0);
        if (est) {
            pre = result_new(&P_nowin, P_nowin.ncols);
            if (!pre) rc = AURA_ERR_NOMEM;
            else rc = res_slab_init(pre, est);
            if (rc == AURA_OK) {
                d.slab_lo = pre->slab;
                d.slab_cap = pre->slab_cap;
                slab_axes = ctx->flat ? 2 : (ctx->wide ? 1 : 3);
            }
        }
    }
    int64_t total_copy_bytes = 0;
    for (uint32_t i = 0; i < s->num_columns && rc == AURA_OK; i++) {
        if (!mask_has(&P->want, i)) continue;
        const AuraColumn *c = &s->columns[i];
        const int64_t n = c->axis ? tot_nc : tot_np;
        d.form[i] = ctx->oform[i];
        const int has_hi = ctx->out_has_hi[i];
        const int use_slab = pre && ((slab_axes >> c->axis) & 1);
        const size_t dsz = dec_elem_size(c) * (size_t)n;
        if (use_slab && col_steals_data(c, d.form[i], P->o.out_flags, has_hi))
            d.data[i] = res_slab_alloc(pre, dsz);
        if (!d.data[i]) d.data[i] = ra_alloc(d.al, dsz);
        if (!d.data[i]) rc = AURA_ERR_NOMEM;
        total_copy_bytes += (int64_t)dsz;
        const int need_nl = ((c->column_flags & AURA_COL_NULLABLE) != 0) || (c->axis && any_vz);
        if (rc == AURA_OK && need_nl) {
            if (use_slab && (P->o.out_flags & AURA_OUT_NULL_BYTES))
                d.nulls[i] = (uint8_t *)res_slab_alloc(pre, (size_t)n);
            if (!d.nulls[i]) d.nulls[i] = (uint8_t *)ra_alloc(d.al, (size_t)n);
            if (!d.nulls[i]) rc = AURA_ERR_NOMEM;
            total_copy_bytes += n;
        }
        if (rc == AURA_OK && has_hi) {
            d.hi[i] = (int64_t *)ra_alloc(d.al, 8 * (size_t)n);
            if (!d.hi[i]) rc = AURA_ERR_NOMEM;
            total_copy_bytes += 8 * n;
        }
    }
    for (int g = 0; g < s->num_groups && rc == AURA_OK; g++) {
        if (pre) d.gc[g] = (int64_t *)res_slab_alloc(pre, 8 * (size_t)tot_np);
        if (!d.gc[g]) d.gc[g] = (int64_t *)ra_alloc(d.al, 8 * (size_t)tot_np);
        if (!d.gc[g]) rc = AURA_ERR_NOMEM;
        total_copy_bytes += 8 * tot_np;
    }
    if (rc == AURA_OK && any_vz) {
        d.vz = (uint8_t *)malloc((size_t)(tot_np ? tot_np : 1));
        if (!d.vz) rc = AURA_ERR_NOMEM;
    }
    if (rc == AURA_OK && (tot_np > 0 || tot_nc > 0)) {
        StreamAssembleJob AJ = {f, &P->want, segs, p_off, c_off, nblk, any_vz, &d, 0};
        if (nblk > 1 && nthreads != 1 && total_copy_bytes >= 2 * POOL_MIN_WORK_BYTES)
            run_pool_job_work(stream_assemble_worker, &AJ, nblk, total_copy_bytes, POOL_MIN_WORK_BYTES, nthreads);
        else
            stream_assemble_worker(&AJ);
    }
    /* Free per-block compacted segments immediately so build_result runs with minimal peak memory. */
    for (int64_t k = 0; k < nblk; k++) { free(segs[k].mem); segs[k].mem = NULL; }
    free(p_off);
    free(c_off);
    if (rc == AURA_OK) {
        rc = build_result(&P_nowin, &d, NULL, 0, NULL, 0, nthreads, pre, out);
        pre = NULL;
    }
    if (rc == AURA_OK) { (*out)->b0 = b0; (*out)->b1 = b1; }
    dec_free(&d);
    if (pre) aura_result_free(pre);
    return rc;
}

/* Single-pass streaming where= read for aura_read(): O(1) empty/tautology short-circuits, parent-axis pre-filter
   before child expansion, 1 CRC-32 per block, reuse of filter columns in L2, and exact file row order. */
static int filter_read_streaming(const AuraFile *f, const AuraReadOptions *opt, AuraResult **out) {
    RowFilter *F = NULL;
    int rc = filter_open(f, opt, &F);
    if (rc != AURA_OK) return rc;
    if (F->empty) {
        filter_free(F);
        rc = read_rows(f, opt, NULL, 0, 0, 0, NULL, out);
        if (rc == AURA_OK && *out) { (*out)->b0 = 0; (*out)->b1 = 0; }
        return rc;
    }
    if (F->np == 0) {
        filter_free(F);
        return read_rows(f, opt, NULL, 0, 0, INT64_MAX, NULL, out);
    }

    ReadPlan P;
    int64_t b0 = 0, b1 = 0;
    rc = plan_open(f, opt, &P, &b0, &b1);
    if (rc != AURA_OK) { plan_free(&P); filter_free(F); return rc; }

    /* Format 1.2 key_stats block pruning: preserve exact candidate span [b0, b1) for aura_result_blocks(). */
    uint8_t *blk_allow = NULL;
    if (f->nkey_cols > 0 && b1 > b0) {
        blk_allow = (uint8_t *)malloc((size_t)(b1 - b0));
        if (!blk_allow) { plan_free(&P); filter_free(F); return AURA_ERR_NOMEM; }
        for (int64_t b = b0; b < b1; b++) blk_allow[b - b0] = (uint8_t)filter_block_may_match(F, b);
        const int64_t orig_b0 = b0;
        while (b0 < b1 && !blk_allow[b0 - orig_b0]) b0++;
        while (b1 > b0 && !blk_allow[b1 - 1 - orig_b0]) b1--;
        if (b0 > orig_b0 && b1 > b0)
            memmove(blk_allow, blk_allow + (b0 - orig_b0), (size_t)(b1 - b0));
    }

    int64_t *blks = NULL;
    int64_t nblk = 0, maxp = 0, maxc = 0, work_bytes = 0;
    if (b1 > b0) {
        blks = (int64_t *)malloc(sizeof(int64_t) * (size_t)(b1 - b0));
        if (!blks) { free(blk_allow); plan_free(&P); filter_free(F); return AURA_ERR_NOMEM; }
        for (int64_t b = b0; b < b1; b++) {
            if (blk_allow && !blk_allow[b - b0]) continue;
            if (P.win_run && !P.win_run[b - P.win_b0]) continue;
            blks[nblk++] = b;
            if (f->blocks[b].parent_rows > maxp) maxp = f->blocks[b].parent_rows;
            if (f->blocks[b].child_rows > maxc) maxc = f->blocks[b].child_rows;
            work_bytes += (int64_t)f->blocks[b].len + f->blocks[b].parent_rows * 16;
        }
    }
    free(blk_allow);

    if (nblk == 0) {
        free(blks);
        plan_free(&P);
        filter_free(F);
        rc = read_rows(f, opt, NULL, 0, b0, b0, NULL, out);
        if (rc == AURA_OK && *out) { (*out)->b0 = b0; (*out)->b1 = b1; }
        return rc;
    }

    StreamCtx ctx;
    rc = stream_ctx_init(&ctx, f, &P, F);
    if (rc != AURA_OK) { free(blks); plan_free(&P); filter_free(F); return rc; }

    int32_t nt = P.o.nthreads > 0 ? P.o.nthreads : aura_cpu_count();
    if (nt < 1) nt = 1;
    if (nt > 64) nt = 64;
    if ((int64_t)nt > nblk) nt = (int32_t)nblk;
    /* Match run_pool_job_work's single-thread threshold so we don't allocate unused worker buffers. */
    if (nblk <= 1 || P.o.nthreads == 1 || work_bytes < POOL_MIN_WORK_BYTES) nt = 1;

    StreamWorkerBuf *wbs = (StreamWorkerBuf *)calloc((size_t)nt, sizeof(StreamWorkerBuf));
    StreamSeg *segs = (StreamSeg *)calloc((size_t)nblk, sizeof(StreamSeg));
    int nwbs = 0;
    if (!wbs || !segs) rc = AURA_ERR_NOMEM;
    for (int w = 0; w < nt && rc == AURA_OK; w++) {
        rc = stream_wb_init(&wbs[w], &ctx, maxp, maxc);
        nwbs = w + 1;
    }
    if (rc == AURA_OK) {
        StreamFilterJob J = {&ctx, blks, nblk, wbs, nwbs, 0, segs, 0, AURA_OK, {0}};
        if (nt > 1)
            run_pool_job_work(stream_filter_worker, &J, nblk, work_bytes, POOL_MIN_WORK_BYTES, nt);
        else
            stream_filter_worker(&J);
        rc = J.rc;
        if (rc != AURA_OK && J.err_msg[0]) memcpy(g_last_error, J.err_msg, sizeof g_last_error);
    }
    /* Release per-worker decode buffers before assembling final Dec + AuraResult to minimize peak memory. */
    for (int w = 0; w < nwbs; w++) stream_wb_free(&wbs[w]);
    free(wbs);
    free(blks);

    if (rc == AURA_OK) {
        rc = stream_assemble_and_build(&ctx, segs, nblk, b0, b1, P.o.nthreads, out);
    } else {
        for (int64_t k = 0; k < nblk; k++) free(segs[k].mem);
    }
    free(segs);
    stream_ctx_free(&ctx);
    plan_free(&P);
    filter_free(F);
    return rc;
}

/* Single-pass block filter+build for aura_scan (1 CRC-32 per block, reuses decoded filter columns). */
static int filter_scan_block(const AuraScan *s, int64_t b, AuraResult **out) {
    *out = NULL;
    if (!filter_block_may_match(s->P.flt, b)) return AURA_OK;
    const AuraFile *f = s->P.f;
    StreamCtx ctx;
    int rc = stream_ctx_init(&ctx, f, &s->P, s->P.flt);
    if (rc != AURA_OK) return rc;
    WorkerScratch *ws = tls_ws_take();
    if (!ws) { stream_ctx_free(&ctx); return AURA_ERR_NOMEM; }
    StreamWorkerBuf wb;
    rc = stream_wb_init(&wb, &ctx, f->blocks[b].parent_rows, f->blocks[b].child_rows);
    StreamSeg seg;
    memset(&seg, 0, sizeof seg);
    if (rc == AURA_OK) rc = filter_eval_block(&ctx, &wb, ws, b, &seg);
    stream_wb_free(&wb);
    tls_ws_give(ws);
    if (rc == AURA_OK && seg.mem) {
        AuraResult *r = NULL;
        rc = stream_assemble_and_build(&ctx, &seg, 1, b, b + 1, 1, &r);
        if (rc == AURA_OK) {
            if (r->rows == 0) aura_result_free(r);
            else *out = r;
        }
    } else {
        free(seg.mem);
    }
    stream_ctx_free(&ctx);
    return rc;
}
