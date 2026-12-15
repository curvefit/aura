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
    uint8_t     cmp;      /* FV_*: how the column's values compare */
    uint8_t     want_null, want_nan, want_false, want_true;
    uint32_t    col;      /* the column: stored, or DERIVED_REF + k (a book's derived column, 7.9) */
    uint32_t    out;      /* its output in the filter read */
    int64_t     n;        /* values to compare with, sorted */
    int64_t    *i64;
    uint64_t   *u64;
    double     *f64;
    i128       *i128v;
    FBytes     *bytes;
    uint8_t    *store;    /* the bytes of `bytes` */
    uint8_t    *lut;      /* dictionary text: does entry k match (built at open so workers are read-only) */
    int64_t     nlut;
    int64_t    *match_ids; /* sorted dictionary ids where lut[id] != 0 (for O(log k) range stats checks) */
    int64_t     nmatch;
} FPred;

struct RowFilter {
    const AuraFile  *f;
    AuraReadOptions  o;      /* the filter read: the caller's window and view, the filter columns, NumPy layouts */
    const char     **names;
    uint32_t         ncols;
    FPred           *p;
    uint32_t         np;
    AuraValue        bound[2]; /* the window's bounds, copied (a scan reads the filter long after its open) */
    char            *bound_text[2];
};

static void filter_free(RowFilter *F) {
    if (!F) return;
    for (uint32_t k = 0; k < F->np; k++) {
        FPred *P = &F->p[k];
        free(P->i64); free(P->u64); free(P->f64); free(P->i128v); free(P->bytes); free(P->store); free(P->lut);
        free(P->match_ids);
    }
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
    /* Pre-build the dictionary lookup table once at open so filter_rows is read-only and safe on concurrent
       AuraScan worker threads. */
    if (P->cmp == FV_BYTES) {
        if (P->col < DERIVED_REF) {
            const AuraColumn *c = &s->columns[P->col];
            if (!c->text_form && c->phys_kind == AURA_KIND_STR) {
                int64_t nd = 0;
                const int64_t *doffs = NULL;
                const uint8_t *dbytes = NULL;
                rc = aura_file_str_dict(f, P->col, &nd, &doffs, &dbytes);
                if (rc != AURA_OK) return rc;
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
                }
            }
        } else {
            const AuraDerived *e = &f->derived[P->col - DERIVED_REF];
            if ((e->role & AURA_ROLE_MASK) == AURA_ROLE_SIDE) {
                P->lut = (uint8_t *)malloc(2);
                if (!P->lut) return AURA_ERR_NOMEM;
                P->nlut = 2;
                P->lut[0] = P->n && has_bytes(P, e->value[0], e->value_len[0]);
                P->lut[1] = P->n && has_bytes(P, e->value[1], e->value_len[1]);
            }
        }
    }
    return AURA_OK;
}

static void filter_set_nthreads(RowFilter *F, int32_t nthreads) {
    if (F) F->o.nthreads = nthreads;
}

static int filter_open(const AuraFile *f, const AuraReadOptions *o, RowFilter **out) {
    *out = NULL;
    if (o->nwhere && !o->where) return terr(AURA_ERR_ARGS, "nwhere without where");
    if (o->view == AURA_VIEW_DEPTH) return terr(AURA_ERR_ARGS, "the depth view returns its own columns and takes no where");
    RowFilter *F = (RowFilter *)calloc(1, sizeof(RowFilter));
    if (!F) return AURA_ERR_NOMEM;
    F->f = f;
    F->p = (FPred *)calloc(o->nwhere, sizeof(FPred));
    F->names = (const char **)calloc(o->nwhere, sizeof(char *));
    if (!F->p || !F->names) { filter_free(F); return AURA_ERR_NOMEM; }
    int rc = AURA_OK;
    for (uint32_t k = 0; k < o->nwhere && rc == AURA_OK; k++) {
        FPred *P = &F->p[k];
        rc = pred_compile(f, o, &o->where[k], P);
        F->np = k + 1;
        if (rc != AURA_OK) continue;
        uint32_t j = 0;
        while (j < F->ncols && strcmp(F->names[j], ref_name(f, P->col))) j++;
        if (j == F->ncols) F->names[F->ncols++] = ref_name(f, P->col);
        P->out = j;
    }
    if (rc != AURA_OK) { filter_free(F); return rc; }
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
    F->o.out_flags = AURA_OUT_BOOL_BYTES | AURA_OUT_NULL_BYTES | AURA_OUT_TEXT_DICT;
    *out = F;
    return AURA_OK;
}

/* ---- Matching --------------------------------------------------------------------------------------------- */
/* m[j] &= the value of row j of output o is one of the predicate's values (nulls: want_null) */
static int match_value(FPred *P, const AuraArrayOut *o, uint8_t *m, int64_t n) {
    const uint8_t *nul = o->null_count ? o->validity : NULL; /* bytes, 1 = null */
    const uint8_t vt = o->values_type;
    if (P->cmp == FV_NONE || !o->values) { /* the NULL type: every row is null */
        for (int64_t j = 0; j < n; j++) m[j] &= (nul || !o->values) ? P->want_null : 0;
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
        const uint8_t *v = (const uint8_t *)o->values;
        FILTER_LOOP(v[j] ? P->want_true : P->want_false)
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
        if (o->dict_offsets) { /* ids into the file's dictionary: one test per entry */
            if (!P->lut) {
                const int64_t nd = o->dict_len;
                P->lut = (uint8_t *)malloc((size_t)(nd ? nd : 1));
                if (!P->lut) return AURA_ERR_NOMEM;
                P->nlut = nd;
                for (int64_t k = 0; k < nd; k++) {
                    int64_t a = o->dict_offsets_width == 4 ? ((const int32_t *)o->dict_offsets)[k] : ((const int64_t *)o->dict_offsets)[k];
                    int64_t b = o->dict_offsets_width == 4 ? ((const int32_t *)o->dict_offsets)[k + 1] : ((const int64_t *)o->dict_offsets)[k + 1];
                    P->lut[k] = P->n && has_bytes(P, o->dict_bytes + a, b - a);
                }
            }
            const int32_t *id = (const int32_t *)o->values;
            const int64_t nd = P->nlut;
            FILTER_LOOP(id[j] >= 0 && id[j] < nd && P->lut[id[j]])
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
    AuraResult *r = NULL;
    int rc = read_rows(F->f, &F->o, NULL, 0, lo, hi, blk_allow, &r);
    if (rc != AURA_OK) return rc;
    const int64_t rows = r->rows;
    uint8_t *m = (uint8_t *)malloc((size_t)(rows ? rows : 1));
    if (!m) { aura_result_free(r); return AURA_ERR_NOMEM; }
    memset(m, 1, (size_t)rows);
    for (uint32_t k = 0; k < F->np && rc == AURA_OK; k++) {
        FPred *P = &F->p[k];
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
