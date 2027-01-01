/* ohlcv.c: parallel OHLCV bar synthesis over flat/parent-axis trade files (aura_ohlcv, aura_ohlcv_free).
   Decodes only (ts, price[, qty]) plus any predictor dependencies and optional `where` filter columns, skips
   blocks outside [start, end] or excluded by Format 1.2 key_stats, folds contiguous block ranges per worker
   thread on Aura's persistent pool using a register-resident zero-division hot loop into compact paged SoA
   (falling back to a seeded O(1) open-addressed hash table + O(B log B) heapsort on out-of-order streams),
   and emits the stitched bars into columnar output arrays in parallel with bit-exact Markstein FMA scaling.
   May call: everything before it (decode_block_isa, run_pool_job, window_open, filter_open, filter_rows).
   docs/SPEC.md: none (read-side aggregation over Format 1.0+ files). Included by the unity file csrc/aura.c. */

/* ---- Fast exact 64-bit unsigned division by any runtime interval d >= 1 (exact for all n < 2^63) -------- */
typedef struct {
    uint64_t d;
    uint64_t mult;
    unsigned shift;
} OhlcvFastDiv;

static OhlcvFastDiv ohlcv_fastdiv_init(uint64_t d) {
    OhlcvFastDiv fd;
    fd.d = d;
    if (d <= 1) {
        fd.mult = 1;
        fd.shift = 0;
        return fd;
    }
    unsigned l = 63u - (unsigned)__builtin_clzll(d);
    if ((d & (d - 1)) == 0) {
        fd.mult = 0;
        fd.shift = l;
        return fd;
    }
    /* ceil(2^(64 + l) / d): fits in uint64_t since d > 2^l; exact for every n < 2^63 */
    u128 num = ((u128)1 << (64u + l)) + (u128)(d - 1);
    fd.mult = (uint64_t)(num / d);
    fd.shift = l;
    return fd;
}

static inline uint64_t ohlcv_fastdiv_u64(uint64_t n, OhlcvFastDiv fd) {
    if (fd.mult == 0) return n >> fd.shift;
    return (uint64_t)(((u128)n * (u128)fd.mult) >> 64) >> fd.shift;
}

/* Exact mathematical floor(t / tf) * tf in i128 (never overflows signed int64 even near INT64_MIN) */
static inline int64_t ohlcv_floor_bucket(int64_t t, int64_t tf) {
    i128 q = (i128)t / (i128)tf;
    i128 r = (i128)t % (i128)tf;
    if (r < 0) q -= 1;
    i128 b = q * (i128)tf;
    if (b < (i128)INT64_MIN) return INT64_MIN;
    return (int64_t)b;
}

static inline int64_t ohlcv_bucket_fast(int64_t t, int64_t base_ts, int64_t tf, OhlcvFastDiv fd) {
    if (t >= base_ts) {
        uint64_t dt = (uint64_t)t - (uint64_t)base_ts;
        if (dt < ((uint64_t)1 << 63)) {
            uint64_t q = ohlcv_fastdiv_u64(dt, fd);
            return (int64_t)((uint64_t)base_ts + q * (uint64_t)tf);
        }
    }
    return ohlcv_floor_bucket(t, tf);
}

/* ---- Bit-exact int64 ticks / 10^scale -> double (Markstein 3-op FMA for |t| <= 2^51, division above) ---- */
#if defined(AURA_ARM64)
static const double OHLCV_INV_P10D[19] = {
    1.0 / 1e0,  1.0 / 1e1,  1.0 / 1e2,  1.0 / 1e3,  1.0 / 1e4,
    1.0 / 1e5,  1.0 / 1e6,  1.0 / 1e7,  1.0 / 1e8,  1.0 / 1e9,
    1.0 / 1e10, 1.0 / 1e11, 1.0 / 1e12, 1.0 / 1e13, 1.0 / 1e14,
    1.0 / 1e15, 1.0 / 1e16, 1.0 / 1e17, 1.0 / 1e18
};
#endif

static void ohlcv_ticks_to_f64(const int64_t *restrict src, int64_t n, uint8_t scale, double *restrict dst) {
    if (n <= 0) return;
#if defined(AURA_X86)
    emit_f64_strip(src, n, scale, dst, 0, 0);
    return;
#else
    if (scale == 0) {
        for (int64_t i = 0; i < n; i++) dst[i] = (double)src[i];
        return;
    }
#if defined(AURA_ARM64)
    if (scale <= 18 && isa() == ISA_NEON) {
        const double p10 = P10D[scale];
        const double inv = OHLCV_INV_P10D[scale];
        const float64x2_t vp10 = vdupq_n_f64(p10);
        const float64x2_t vinv = vdupq_n_f64(inv);
        const uint64_t bias = UINT64_C(1) << 51;
        const uint64_t ulim = UINT64_C(2) << 51;
        int64_t i = 0;
        for (; i + 2 <= n; i += 2) {
            uint64_t u0 = (uint64_t)src[i] + bias;
            uint64_t u1 = (uint64_t)src[i + 1] + bias;
            if (__builtin_expect((u0 <= ulim) & (u1 <= ulim), 1)) {
                int64x2_t vx = vld1q_s64(src + i);
                float64x2_t vd = vcvtq_f64_s64(vx);
                float64x2_t q0 = vmulq_f64(vd, vinv);
                float64x2_t rem = vfmsq_f64(vd, q0, vp10);
                float64x2_t q = vfmaq_f64(q0, rem, vinv);
                vst1q_f64(dst + i, q);
            } else {
                dst[i]     = (double)src[i] / p10;
                dst[i + 1] = (double)src[i + 1] / p10;
            }
        }
        for (; i < n; i++) dst[i] = (double)src[i] / p10;
        return;
    }
#endif
    const double p10 = P10D[scale <= 22 ? scale : 0];
    for (int64_t i = 0; i < n; i++) dst[i] = (double)src[i] / p10;
#endif
}

/* ---- Duration string parser ("100ms", "1s", "5s", "1m", "7m", "4h", "1d", "1w") ------------------------- */
static int ohlcv_unit_ns(int unit, i128 *out_ns) {
    switch (unit) {
    case AURA_UNIT_NS:   *out_ns = 1; return AURA_OK;
    case AURA_UNIT_US:   *out_ns = 1000; return AURA_OK;
    case AURA_UNIT_MS:   *out_ns = 1000000; return AURA_OK;
    case AURA_UNIT_S:    *out_ns = 1000000000LL; return AURA_OK;
    case AURA_UNIT_DAY_: *out_ns = (i128)86400 * 1000000000LL; return AURA_OK;
    default: return terr(AURA_ERR_ARGS, "ohlcv: unknown time unit %d", unit);
    }
}

static int ohlcv_parse_interval(const char *txt, int unit, int64_t *out) {
    const char *p = txt;
    while (*p && is_space(*p)) p++;
    if (!(*p >= '0' && *p <= '9'))
        return terr(AURA_ERR_ARGS, "ohlcv: invalid interval '%s' (expected e.g. '1s', '100ms', '5m', '1h', '1d')", txt);
    u128 val = 0;
    while (*p >= '0' && *p <= '9') {
        val = val * 10 + (unsigned)(*p - '0');
        if (val > (u128)INT64_MAX)
            return terr(AURA_ERR_ARGS, "ohlcv: interval '%s' overflows", txt);
        p++;
    }
    if (val == 0) return terr(AURA_ERR_ARGS, "ohlcv: interval '%s' must be positive", txt);
    const char *u0 = p;
    while (*p && !is_space(*p)) p++;
    size_t ulen = (size_t)(p - u0);
    while (*p && is_space(*p)) p++;
    if (*p != '\0' || ulen == 0)
        return terr(AURA_ERR_ARGS, "ohlcv: invalid interval '%s' (missing or bad unit)", txt);

    i128 mult_ns = 0;
    if (ulen == 2 && u0[0] == 'n' && u0[1] == 's') mult_ns = 1;
    else if ((ulen == 2 && u0[0] == 'u' && u0[1] == 's') ||
             (ulen == 3 && (uint8_t)u0[0] == 0xC2 && (uint8_t)u0[1] == 0xB5 && u0[2] == 's'))
        mult_ns = 1000;
    else if (ulen == 2 && u0[0] == 'm' && u0[1] == 's') mult_ns = 1000000;
    else if (ulen == 1 && u0[0] == 's') mult_ns = 1000000000LL;
    else if (ulen == 1 && u0[0] == 'm') mult_ns = (i128)60 * 1000000000LL;
    else if (ulen == 1 && u0[0] == 'h') mult_ns = (i128)3600 * 1000000000LL;
    else if (ulen == 1 && u0[0] == 'd') mult_ns = (i128)86400 * 1000000000LL;
    else if (ulen == 1 && u0[0] == 'w') mult_ns = (i128)7 * 86400 * 1000000000LL;
    else return terr(AURA_ERR_ARGS, "ohlcv: unknown interval unit in '%s' (use ns, us, ms, s, m, h, d, w)", txt);

    u128 unit_ns = 0;
    i128 unit_ns_i = 0;
    int rc = ohlcv_unit_ns(unit, &unit_ns_i);
    if (rc != AURA_OK) return rc;
    unit_ns = (u128)unit_ns_i;

    /* val <= INT64_MAX (< 2^63) and mult_ns <= 7d in ns (< 2^50), so val * mult_ns < 2^113 (no overflow) */
    u128 total_ns = val * (u128)mult_ns;
    if (total_ns % unit_ns != 0)
        return terr(AURA_ERR_ARGS, "ohlcv: interval '%s' is finer than or not a multiple of the time column's unit", txt);
    u128 ticks = total_ns / unit_ns;
    if (ticks < 1 || ticks > (u128)(INT64_MAX / 2))
        return terr(AURA_ERR_ARGS, "ohlcv: interval '%s' out of range for the time column's unit", txt);
    *out = (int64_t)ticks;
    return AURA_OK;
}

/* ---- Column decode classification ----------------------------------------------------------------------- */
enum {
    OCOL_I64      = 0, /* decoded directly as int64_t (exact integer or unscaled decimal ticks) */
    OCOL_F64      = 1, /* decoded directly as double via AURA_OUT_F64 */
    OCOL_U64      = 2, /* decoded as int64_t bits of uint64_t, widened to double */
    OCOL_F32_BITS = 3, /* decoded as int64_t low-32 IEEE float32 bits, widened to double */
    OCOL_F16_BITS = 4  /* decoded as int64_t low-16 IEEE float16 bits, widened to double */
};

static int ohlcv_classify_numeric(const AuraColumn *c, const char *role, int *kind, uint8_t *scale, int *tick_ok) {
    if (c->axis != 0)
        return terr(AURA_ERR_SCHEMA, "ohlcv: %s column '%s' is on child axis (expected parent/flat column)", role, c->name);
    if (c->text_form || c->phys_kind == AURA_KIND_STR || c->phys_kind == AURA_KIND_BYTES16 ||
        c->phys_kind == AURA_KIND_BOOL)
        return terr(AURA_ERR_TYPE, "ohlcv: %s column '%s' is not numeric", role, c->name);

    const AuraLogical *lg = &c->logical;
    *scale = 0;
    *tick_ok = 0;
    switch (lg->type) {
    case AURA_T_INT8: case AURA_T_INT16: case AURA_T_INT32: case AURA_T_INT64:
    case AURA_T_UINT8: case AURA_T_UINT16: case AURA_T_UINT32:
        if (c->column_flags & AURA_COL_EXCEPTIONS) { *kind = OCOL_F64; return AURA_OK; }
        *kind = OCOL_I64; *tick_ok = 1; return AURA_OK;
    case AURA_T_UINT64:
        *kind = OCOL_U64; return AURA_OK;
    case AURA_T_FLOAT16:
        *kind = OCOL_F16_BITS; return AURA_OK;
    case AURA_T_FLOAT32:
        if (c->phys_kind == AURA_KIND_INT64) { *kind = OCOL_F32_BITS; return AURA_OK; }
        if (c->scale != 255 && !(c->column_flags & AURA_COL_EXCEPTIONS)) {
            *kind = OCOL_I64; *scale = c->scale; *tick_ok = 1; return AURA_OK;
        }
        *kind = OCOL_F64; return AURA_OK;
    case AURA_T_FLOAT64:
        if (c->scale != 255 && !(c->column_flags & AURA_COL_EXCEPTIONS)) {
            *kind = OCOL_I64; *scale = c->scale; *tick_ok = 1; return AURA_OK;
        }
        *kind = OCOL_F64; return AURA_OK;
    case AURA_T_DECIMAL:
        if (c->phys_kind == AURA_KIND_INT64 &&
            !(c->column_flags & AURA_COL_EXCEPTIONS) && lg->dec_scale <= 18) {
            *kind = OCOL_I64; *scale = lg->dec_scale; *tick_ok = 1; return AURA_OK;
        }
        *kind = OCOL_F64; return AURA_OK;
    default:
        return terr(AURA_ERR_TYPE, "ohlcv: %s column '%s' is not numeric", role, c->name);
    }
}

static void ohlcv_widen_to_f64(const int64_t *src, double *dst, int64_t n, int kind, uint8_t scale) {
    if (kind == OCOL_I64) {
        ohlcv_ticks_to_f64(src, n, scale <= 18 ? scale : 0, dst);
    } else if (kind == OCOL_U64) {
        for (int64_t i = 0; i < n; i++) dst[i] = (double)(uint64_t)src[i];
    } else if (kind == OCOL_F32_BITS) {
        for (int64_t i = 0; i < n; i++) {
            uint32_t u = (uint32_t)src[i];
            float fv;
            memcpy(&fv, &u, 4);
            dst[i] = (double)fv;
        }
    } else if (kind == OCOL_F16_BITS) {
        for (int64_t i = 0; i < n; i++) dst[i] = half_to_double((uint16_t)src[i]);
    }
}

static int ohlcv_find_col(const AuraSchema *s, const char *name, uint32_t *out) {
    for (uint32_t i = 0; i < s->num_columns; i++) {
        if (strcmp(s->columns[i].name, name) == 0) { *out = i; return AURA_OK; }
    }
    return terr(AURA_ERR_NOT_FOUND, "ohlcv: column '%s' not found", name);
}

/* ---- Validity bitmap helper (AURA_OUT_BITMAP_NULLS: 1 = valid, 0 = null, trailing unused bits 1) -------- */
static inline int ohlcv_bitmap_has_null(const uint8_t *bm, int64_t n) {
    const int64_t nb = (n + 7) >> 3;
    int64_t i = 0;
    for (; i + 8 <= nb; i += 8) {
        uint64_t w;
        memcpy(&w, bm + i, 8);
        if (w != ~UINT64_C(0)) return 1;
    }
    for (; i < nb; i++) {
        if (bm[i] != 0xFFu) return 1;
    }
    return 0;
}

static inline int ohlcv_bitmap_is_null(const uint8_t *bm, int64_t i) {
    return ((bm[i >> 3] >> (i & 7)) & 1u) == 0;
}

/* ---- Internal bar representations (full AoS for OOO/overlapping chunks; compact paged SoA for monotonic) - */
enum {
    OFOLD_I64 = 0, /* px_tick && qt_tick: exact int64 OHLC + i128 volume */
    OFOLD_IF  = 1, /* px_tick && !qt_tick: exact int64 OHLC + double volume */
    OFOLD_F64 = 2  /* !px_tick: double OHLC + double volume */
};

typedef struct {
    int64_t ts;
    int64_t open_ts, open_row;
    int64_t close_ts, close_row;
    int64_t open, high, low, close;
    int64_t count;
    i128    volume;
} OhlcvBarI;

typedef struct {
    int64_t ts;
    int64_t open_ts, open_row;
    int64_t close_ts, close_row;
    int64_t open, high, low, close;
    double  volume;
    int64_t count;
} OhlcvBarIF;

typedef struct {
    int64_t ts;
    int64_t open_ts, open_row;
    int64_t close_ts, close_row;
    double  open, high, low, close;
    double  volume;
    int64_t count;
} OhlcvBarF;

typedef struct {
    int64_t open_ts, open_row;
    int64_t close_ts, close_row;
} OhlcvEdgeMeta;

/* Compact monotonic SoA page: 7 contiguous arrays of `cap` 8-byte elements (56 B/bar, zero realloc copies).
   For int64 mode, `vol_hi` is NULL unless a bar's i128 volume overflows int64_t (0 B overhead in the common case). */
typedef struct {
    void    *slab;
    int64_t *vol_hi;
    size_t   len;
    size_t   cap;
} OhlcvPage;

static inline i128 ohlcv_i128_join(int64_t lo, int64_t hi) {
    return (i128)(((u128)(uint64_t)hi << 64) | (u128)(uint64_t)lo);
}

static inline int64_t ohlcv_i128_lo(i128 v) { return (int64_t)(uint64_t)(u128)v; }
static inline int64_t ohlcv_i128_hi(i128 v) { return (int64_t)(uint64_t)((u128)v >> 64); }

static inline int key_before(int64_t t1, int64_t r1, int64_t t2, int64_t r2) {
    return t1 < t2 || (t1 == t2 && r1 < r2);
}

static inline int key_after(int64_t t1, int64_t r1, int64_t t2, int64_t r2) {
    return t1 > t2 || (t1 == t2 && r1 > r2);
}

static inline void merge_bar_i(OhlcvBarI *dst, const OhlcvBarI *src) {
    if (key_before(src->open_ts, src->open_row, dst->open_ts, dst->open_row)) {
        dst->open = src->open;
        dst->open_ts = src->open_ts;
        dst->open_row = src->open_row;
    }
    if (key_after(src->close_ts, src->close_row, dst->close_ts, dst->close_row)) {
        dst->close = src->close;
        dst->close_ts = src->close_ts;
        dst->close_row = src->close_row;
    }
    if (src->high > dst->high) dst->high = src->high;
    if (src->low  < dst->low)  dst->low  = src->low;
    dst->volume += src->volume;
    dst->count  += src->count;
}

static inline void merge_bar_if(OhlcvBarIF *dst, const OhlcvBarIF *src) {
    if (key_before(src->open_ts, src->open_row, dst->open_ts, dst->open_row)) {
        dst->open = src->open;
        dst->open_ts = src->open_ts;
        dst->open_row = src->open_row;
    }
    if (key_after(src->close_ts, src->close_row, dst->close_ts, dst->close_row)) {
        dst->close = src->close;
        dst->close_ts = src->close_ts;
        dst->close_row = src->close_row;
    }
    if (src->high > dst->high) dst->high = src->high;
    if (src->low  < dst->low)  dst->low  = src->low;
    dst->volume += src->volume;
    dst->count  += src->count;
}

static inline void merge_bar_f(OhlcvBarF *dst, const OhlcvBarF *src) {
    if (key_before(src->open_ts, src->open_row, dst->open_ts, dst->open_row)) {
        dst->open = src->open;
        dst->open_ts = src->open_ts;
        dst->open_row = src->open_row;
    }
    if (key_after(src->close_ts, src->close_row, dst->close_ts, dst->close_row)) {
        dst->close = src->close;
        dst->close_ts = src->close_ts;
        dst->close_row = src->close_row;
    }
    if (src->high > dst->high) dst->high = src->high;
    if (src->low  < dst->low)  dst->low  = src->low;
    dst->volume += src->volume;
    dst->count  += src->count;
}

/* Guaranteed worst-case O(n log n) in-place heapsort by (ts, open_row) (immune to adversarial qsort inputs) */
static inline int bar_i_less(const OhlcvBarI *a, const OhlcvBarI *b) {
    return a->ts < b->ts || (a->ts == b->ts && a->open_row < b->open_row);
}

static void ohlcv_heapsort_i(OhlcvBarI *a, size_t n) {
    if (n < 2) return;
    for (size_t start = n / 2; start > 0;) {
        start--;
        size_t root = start;
        OhlcvBarI val = a[root];
        for (;;) {
            size_t child = root * 2 + 1;
            if (child >= n) break;
            if (child + 1 < n && bar_i_less(&a[child], &a[child + 1])) child++;
            if (!bar_i_less(&val, &a[child])) break;
            a[root] = a[child];
            root = child;
        }
        a[root] = val;
    }
    for (size_t end = n; end > 1;) {
        end--;
        OhlcvBarI val = a[end];
        a[end] = a[0];
        size_t root = 0;
        for (;;) {
            size_t child = root * 2 + 1;
            if (child >= end) break;
            if (child + 1 < end && bar_i_less(&a[child], &a[child + 1])) child++;
            if (!bar_i_less(&val, &a[child])) break;
            a[root] = a[child];
            root = child;
        }
        a[root] = val;
    }
}

static inline int bar_if_less(const OhlcvBarIF *a, const OhlcvBarIF *b) {
    return a->ts < b->ts || (a->ts == b->ts && a->open_row < b->open_row);
}

static void ohlcv_heapsort_if(OhlcvBarIF *a, size_t n) {
    if (n < 2) return;
    for (size_t start = n / 2; start > 0;) {
        start--;
        size_t root = start;
        OhlcvBarIF val = a[root];
        for (;;) {
            size_t child = root * 2 + 1;
            if (child >= n) break;
            if (child + 1 < n && bar_if_less(&a[child], &a[child + 1])) child++;
            if (!bar_if_less(&val, &a[child])) break;
            a[root] = a[child];
            root = child;
        }
        a[root] = val;
    }
    for (size_t end = n; end > 1;) {
        end--;
        OhlcvBarIF val = a[end];
        a[end] = a[0];
        size_t root = 0;
        for (;;) {
            size_t child = root * 2 + 1;
            if (child >= end) break;
            if (child + 1 < end && bar_if_less(&a[child], &a[child + 1])) child++;
            if (!bar_if_less(&val, &a[child])) break;
            a[root] = a[child];
            root = child;
        }
        a[root] = val;
    }
}

static inline int bar_f_less(const OhlcvBarF *a, const OhlcvBarF *b) {
    return a->ts < b->ts || (a->ts == b->ts && a->open_row < b->open_row);
}

static void ohlcv_heapsort_f(OhlcvBarF *a, size_t n) {
    if (n < 2) return;
    for (size_t start = n / 2; start > 0;) {
        start--;
        size_t root = start;
        OhlcvBarF val = a[root];
        for (;;) {
            size_t child = root * 2 + 1;
            if (child >= n) break;
            if (child + 1 < n && bar_f_less(&a[child], &a[child + 1])) child++;
            if (!bar_f_less(&val, &a[child])) break;
            a[root] = a[child];
            root = child;
        }
        a[root] = val;
    }
    for (size_t end = n; end > 1;) {
        end--;
        OhlcvBarF val = a[end];
        a[end] = a[0];
        size_t root = 0;
        for (;;) {
            size_t child = root * 2 + 1;
            if (child >= end) break;
            if (child + 1 < end && bar_f_less(&a[child], &a[child + 1])) child++;
            if (!bar_f_less(&val, &a[child])) break;
            a[root] = a[child];
            root = child;
        }
        a[root] = val;
    }
}

/* ---- Inline single-decode `where=` descriptor (avoids double CRC-32 and double block decode) ------------ */
#define OHLCV_MAX_INLINE_FLT 16

typedef struct {
    uint32_t col;
    int8_t   reuse;     /* -1 = own scratch slot; 0 = ts, 1 = px, 2 = qt */
    uint8_t  phys_kind; /* AURA_KIND_STR / BOOL / INT64 */
    uint8_t  nullable;
} OhlcvFltCol;

typedef struct {
    const FPred *fp;
    int          ucol;
    uint8_t      single_str;
    int32_t      single_id;
} OhlcvFltPred;

/* ---- Parallel job state (executed on Aura's persistent g_pool via run_pool_job) ------------------------- */
typedef struct {
    OhlcvPage    *pages;
    size_t        npages;
    size_t        pages_cap;
    OhlcvEdgeMeta first_meta;
    OhlcvEdgeMeta last_meta;

    OhlcvBarI    *bars_i;
    OhlcvBarIF   *bars_if;
    OhlcvBarF    *bars_f;
    size_t        len;
    size_t        cap;
    int           is_compact;
    int64_t       rows_seen;

    /* Scatter plan (populated after fast-path boundary merge) */
    size_t        src_start;
    size_t        dst_off;
    size_t        copy_len;
} OhlcvChunk;

typedef struct {
    const AuraFile *f;
    AuraMask        want_mask;
    AuraMask        exec_mask;
    uint32_t        col_ts, col_px, col_qt;
    int             has_qty;
    int             px_eq_qt;
    int             px_kind, qt_kind;
    uint8_t         px_scale, qt_scale;
    int             fold_mode;     /* OFOLD_I64 / OFOLD_IF / OFOLD_F64 */
    int             out_is_ticks;  /* 1 = emit int64_t ticks; 0 = emit double */
    int             verify_crc;
    int             force_full;    /* 1 = re-fold compact chunks with full per-bar open/close metadata */
    int64_t         tf;
    int64_t         base_ts;
    OhlcvFastDiv    fdiv;

    int             has_window;
    int64_t         win_lo, win_hi;
    RowFilter      *flt;
    int             inline_flt;
    int             nfltc;
    int             nfltp;
    OhlcvFltCol     fltc[OHLCV_MAX_INLINE_FLT];
    OhlcvFltPred    fltp[OHLCV_MAX_INLINE_FLT];

    const int64_t  *blocks;
    const uint8_t  *is_interior;
    int64_t         nblocks;
    int             nchunks;
    OhlcvChunk     *chunks;

    int64_t         next_chunk;
    int             rc;

    /* Parallel scatter targets (Phase 1) */
    int64_t        *out_ts;
    void           *out_o, *out_h, *out_l, *out_c, *out_v;
    int64_t        *out_cnt;
} OhlcvJob;

/* ---- Compact paged SoA management ----------------------------------------------------------------------- */
static void chunk_pages_free(OhlcvChunk *ch) {
    for (size_t p = 0; p < ch->npages; p++) {
        free(ch->pages[p].slab);
        free(ch->pages[p].vol_hi);
    }
    free(ch->pages);
    ch->pages = NULL;
    ch->npages = 0;
    ch->pages_cap = 0;
}

static int chunk_page_new(OhlcvChunk *ch, OhlcvPage **out_pg) {
    if (ch->npages >= ch->pages_cap) {
        size_t ncap = ch->pages_cap ? ch->pages_cap * 2 : 8;
        OhlcvPage *np = (OhlcvPage *)realloc(ch->pages, ncap * sizeof(OhlcvPage));
        if (!np) return AURA_ERR_NOMEM;
        ch->pages = np;
        ch->pages_cap = ncap;
    }
    /* Start tiny (256 bars = 14 KiB) for coarse intervals, ramp to 4096 bars (224 KiB = 32 KiB/col, L1/L2 hot) */
    const size_t cap = ch->npages == 0 ? 256 : ch->npages == 1 ? 1024 : 4096;
    void *slab = malloc(cap * 7 * sizeof(int64_t));
    if (!slab) return AURA_ERR_NOMEM;
    OhlcvPage *pg = &ch->pages[ch->npages++];
    pg->slab = slab;
    pg->vol_hi = NULL;
    pg->len = 0;
    pg->cap = cap;
    *out_pg = pg;
    return AURA_OK;
}

static int page_ensure_vol_hi(OhlcvPage *pg, size_t filled) {
    if (pg->vol_hi) return AURA_OK;
    int64_t *hi = (int64_t *)malloc(pg->cap * sizeof(int64_t));
    if (!hi) return AURA_ERR_NOMEM;
    const int64_t *vlo = (const int64_t *)pg->slab + 5 * pg->cap;
    for (size_t j = 0; j < filled; j++) hi[j] = vlo[j] < 0 ? -1 : 0;
    pg->vol_hi = hi;
    return AURA_OK;
}

/* ---- Full AoS storage + seeded O(1) open-addressed hash table for OOO chunks ---------------------------- */
static int chunk_ensure_i(OhlcvChunk *ch, size_t need) {
    if (need <= ch->cap) return AURA_OK;
    size_t ncap = ch->cap ? ch->cap * 2 : 256;
    while (ncap < need) {
        if (ncap > SIZE_MAX / (2 * sizeof(OhlcvBarI))) return AURA_ERR_NOMEM;
        ncap *= 2;
    }
    OhlcvBarI *p = (OhlcvBarI *)realloc(ch->bars_i, ncap * sizeof(OhlcvBarI));
    if (!p) return AURA_ERR_NOMEM;
    ch->bars_i = p;
    ch->cap = ncap;
    return AURA_OK;
}

static int chunk_ensure_if(OhlcvChunk *ch, size_t need) {
    if (need <= ch->cap) return AURA_OK;
    size_t ncap = ch->cap ? ch->cap * 2 : 256;
    while (ncap < need) {
        if (ncap > SIZE_MAX / (2 * sizeof(OhlcvBarIF))) return AURA_ERR_NOMEM;
        ncap *= 2;
    }
    OhlcvBarIF *p = (OhlcvBarIF *)realloc(ch->bars_if, ncap * sizeof(OhlcvBarIF));
    if (!p) return AURA_ERR_NOMEM;
    ch->bars_if = p;
    ch->cap = ncap;
    return AURA_OK;
}

static int chunk_ensure_f(OhlcvChunk *ch, size_t need) {
    if (need <= ch->cap) return AURA_OK;
    size_t ncap = ch->cap ? ch->cap * 2 : 256;
    while (ncap < need) {
        if (ncap > SIZE_MAX / (2 * sizeof(OhlcvBarF))) return AURA_ERR_NOMEM;
        ncap *= 2;
    }
    OhlcvBarF *p = (OhlcvBarF *)realloc(ch->bars_f, ncap * sizeof(OhlcvBarF));
    if (!p) return AURA_ERR_NOMEM;
    ch->bars_f = p;
    ch->cap = ncap;
    return AURA_OK;
}

static aura_once_t g_ohlcv_seed_once = AURA_ONCE_INIT;
static uint64_t g_ohlcv_base_seed = 0;

static void ohlcv_seed_init(void) {
    g_ohlcv_base_seed = hmix64(aura_os_seed() ^ (uint64_t)(uintptr_t)&g_ohlcv_base_seed);
    if (!g_ohlcv_base_seed) g_ohlcv_base_seed = 0x243f6a8885a308d3ULL;
}

typedef struct {
    uint32_t *slots; /* bar index + 1; 0 = empty */
    size_t    cap;
    size_t    mask;
    uint64_t  seed;
} OhlcvHT;

static inline uint64_t ohlcv_ht_hash(int64_t ts, uint64_t seed) {
    uint64_t x = (uint64_t)ts ^ seed;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return x;
}

static int ohlcv_ht_grow_i(OhlcvHT *ht, const OhlcvBarI *bars, size_t m) {
    size_t ncap = ht->cap ? ht->cap * 2 : 512;
    while ((m + 1) * 2 > ncap) {
        if (ncap > SIZE_MAX / (2 * sizeof(uint32_t))) return AURA_ERR_NOMEM;
        ncap *= 2;
    }
    uint32_t *ns = (uint32_t *)calloc(ncap, sizeof(uint32_t));
    if (!ns) return AURA_ERR_NOMEM;
    const size_t nmask = ncap - 1;
    const uint64_t seed = ht->seed;
    for (size_t i = 0; i < m; i++) {
        size_t pos = (size_t)ohlcv_ht_hash(bars[i].ts, seed) & nmask;
        while (ns[pos]) pos = (pos + 1) & nmask;
        ns[pos] = (uint32_t)(i + 1);
    }
    free(ht->slots);
    ht->slots = ns;
    ht->cap = ncap;
    ht->mask = nmask;
    return AURA_OK;
}

static int ohlcv_ht_grow_if(OhlcvHT *ht, const OhlcvBarIF *bars, size_t m) {
    size_t ncap = ht->cap ? ht->cap * 2 : 512;
    while ((m + 1) * 2 > ncap) {
        if (ncap > SIZE_MAX / (2 * sizeof(uint32_t))) return AURA_ERR_NOMEM;
        ncap *= 2;
    }
    uint32_t *ns = (uint32_t *)calloc(ncap, sizeof(uint32_t));
    if (!ns) return AURA_ERR_NOMEM;
    const size_t nmask = ncap - 1;
    const uint64_t seed = ht->seed;
    for (size_t i = 0; i < m; i++) {
        size_t pos = (size_t)ohlcv_ht_hash(bars[i].ts, seed) & nmask;
        while (ns[pos]) pos = (pos + 1) & nmask;
        ns[pos] = (uint32_t)(i + 1);
    }
    free(ht->slots);
    ht->slots = ns;
    ht->cap = ncap;
    ht->mask = nmask;
    return AURA_OK;
}

static int ohlcv_ht_grow_f(OhlcvHT *ht, const OhlcvBarF *bars, size_t m) {
    size_t ncap = ht->cap ? ht->cap * 2 : 512;
    while ((m + 1) * 2 > ncap) {
        if (ncap > SIZE_MAX / (2 * sizeof(uint32_t))) return AURA_ERR_NOMEM;
        ncap *= 2;
    }
    uint32_t *ns = (uint32_t *)calloc(ncap, sizeof(uint32_t));
    if (!ns) return AURA_ERR_NOMEM;
    const size_t nmask = ncap - 1;
    const uint64_t seed = ht->seed;
    for (size_t i = 0; i < m; i++) {
        size_t pos = (size_t)ohlcv_ht_hash(bars[i].ts, seed) & nmask;
        while (ns[pos]) pos = (pos + 1) & nmask;
        ns[pos] = (uint32_t)(i + 1);
    }
    free(ht->slots);
    ht->slots = ns;
    ht->cap = ncap;
    ht->mask = nmask;
    return AURA_OK;
}

/* Push completed cur_b (which is strictly > all buckets already in ht) into bars_i + ht in O(1) */
static int ohlcv_ht_push_new_i(OhlcvChunk *ch, OhlcvHT *ht, size_t *m_ptr, OhlcvBarI bar) {
    size_t m = *m_ptr;
    if (m >= (size_t)UINT32_MAX - 1) return AURA_ERR_NOMEM;
    int rc = chunk_ensure_i(ch, m + 1);
    if (rc != AURA_OK) return rc;
    if ((m + 1) * 2 > ht->cap) {
        rc = ohlcv_ht_grow_i(ht, ch->bars_i, m);
        if (rc != AURA_OK) return rc;
    }
    ch->bars_i[m] = bar;
    size_t pos = (size_t)ohlcv_ht_hash(bar.ts, ht->seed) & ht->mask;
    while (ht->slots[pos]) pos = (pos + 1) & ht->mask;
    ht->slots[pos] = (uint32_t)(m + 1);
    *m_ptr = m + 1;
    return AURA_OK;
}

static int ohlcv_ht_push_new_if(OhlcvChunk *ch, OhlcvHT *ht, size_t *m_ptr, OhlcvBarIF bar) {
    size_t m = *m_ptr;
    if (m >= (size_t)UINT32_MAX - 1) return AURA_ERR_NOMEM;
    int rc = chunk_ensure_if(ch, m + 1);
    if (rc != AURA_OK) return rc;
    if ((m + 1) * 2 > ht->cap) {
        rc = ohlcv_ht_grow_if(ht, ch->bars_if, m);
        if (rc != AURA_OK) return rc;
    }
    ch->bars_if[m] = bar;
    size_t pos = (size_t)ohlcv_ht_hash(bar.ts, ht->seed) & ht->mask;
    while (ht->slots[pos]) pos = (pos + 1) & ht->mask;
    ht->slots[pos] = (uint32_t)(m + 1);
    *m_ptr = m + 1;
    return AURA_OK;
}

static int ohlcv_ht_push_new_f(OhlcvChunk *ch, OhlcvHT *ht, size_t *m_ptr, OhlcvBarF bar) {
    size_t m = *m_ptr;
    if (m >= (size_t)UINT32_MAX - 1) return AURA_ERR_NOMEM;
    int rc = chunk_ensure_f(ch, m + 1);
    if (rc != AURA_OK) return rc;
    if ((m + 1) * 2 > ht->cap) {
        rc = ohlcv_ht_grow_f(ht, ch->bars_f, m);
        if (rc != AURA_OK) return rc;
    }
    ch->bars_f[m] = bar;
    size_t pos = (size_t)ohlcv_ht_hash(bar.ts, ht->seed) & ht->mask;
    while (ht->slots[pos]) pos = (pos + 1) & ht->mask;
    ht->slots[pos] = (uint32_t)(m + 1);
    *m_ptr = m + 1;
    return AURA_OK;
}

/* Fold an out-of-order row (b < cur_b) into bars_i via ht in O(1), preserving exact row-by-row order */
static int ohlcv_ht_ooo_i(OhlcvChunk *ch, OhlcvHT *ht, size_t *m_ptr, int64_t b, int64_t t, int64_t row,
                          int64_t p, int64_t q) {
    if (ht->cap) {
        OhlcvBarI *dst = ch->bars_i;
        size_t pos = (size_t)ohlcv_ht_hash(b, ht->seed) & ht->mask;
        for (;;) {
            uint32_t s = ht->slots[pos];
            if (!s) break;
            OhlcvBarI *eb = &dst[s - 1];
            if (eb->ts == b) {
                if (key_before(t, row, eb->open_ts, eb->open_row))  { eb->open = p;  eb->open_ts = t;  eb->open_row = row; }
                if (key_after(t, row, eb->close_ts, eb->close_row)) { eb->close = p; eb->close_ts = t; eb->close_row = row; }
                if (p > eb->high) eb->high = p;
                if (p < eb->low)  eb->low  = p;
                eb->volume += (i128)q;
                eb->count++;
                return AURA_OK;
            }
            pos = (pos + 1) & ht->mask;
        }
    }
    return ohlcv_ht_push_new_i(ch, ht, m_ptr, (OhlcvBarI){b, t, row, t, row, p, p, p, p, 1, (i128)q});
}

static int ohlcv_ht_ooo_if(OhlcvChunk *ch, OhlcvHT *ht, size_t *m_ptr, int64_t b, int64_t t, int64_t row,
                           int64_t p, double q) {
    if (ht->cap) {
        OhlcvBarIF *dst = ch->bars_if;
        size_t pos = (size_t)ohlcv_ht_hash(b, ht->seed) & ht->mask;
        for (;;) {
            uint32_t s = ht->slots[pos];
            if (!s) break;
            OhlcvBarIF *eb = &dst[s - 1];
            if (eb->ts == b) {
                if (key_before(t, row, eb->open_ts, eb->open_row))  { eb->open = p;  eb->open_ts = t;  eb->open_row = row; }
                if (key_after(t, row, eb->close_ts, eb->close_row)) { eb->close = p; eb->close_ts = t; eb->close_row = row; }
                if (p > eb->high) eb->high = p;
                if (p < eb->low)  eb->low  = p;
                eb->volume += q;
                eb->count++;
                return AURA_OK;
            }
            pos = (pos + 1) & ht->mask;
        }
    }
    return ohlcv_ht_push_new_if(ch, ht, m_ptr, (OhlcvBarIF){b, t, row, t, row, p, p, p, p, q, 1});
}

static int ohlcv_ht_ooo_f(OhlcvChunk *ch, OhlcvHT *ht, size_t *m_ptr, int64_t b, int64_t t, int64_t row,
                          double p, double q) {
    if (ht->cap) {
        OhlcvBarF *dst = ch->bars_f;
        size_t pos = (size_t)ohlcv_ht_hash(b, ht->seed) & ht->mask;
        for (;;) {
            uint32_t s = ht->slots[pos];
            if (!s) break;
            OhlcvBarF *eb = &dst[s - 1];
            if (eb->ts == b) {
                if (key_before(t, row, eb->open_ts, eb->open_row))  { eb->open = p;  eb->open_ts = t;  eb->open_row = row; }
                if (key_after(t, row, eb->close_ts, eb->close_row)) { eb->close = p; eb->close_ts = t; eb->close_row = row; }
                if (p > eb->high) eb->high = p;
                if (p < eb->low)  eb->low  = p;
                eb->volume += q;
                eb->count++;
                return AURA_OK;
            }
            pos = (pos + 1) & ht->mask;
        }
    }
    return ohlcv_ht_push_new_f(ch, ht, m_ptr, (OhlcvBarF){b, t, row, t, row, p, p, p, p, q, 1});
}

/* ---- Per-worker reusable L2-hot block decode scratch ---------------------------------------------------- */
typedef struct {
    size_t   cap;
    int64_t *ts;
    void    *px;
    void    *qt;
    double  *px_w;
    double  *qt_w;
    uint8_t *ts_null;  /* 1-bit validity bitmap (ceil(cap / 8) bytes) */
    uint8_t *px_null;
    uint8_t *qt_null;
    void    *fdat[OHLCV_MAX_INLINE_FLT];
    uint8_t *fnul[OHLCV_MAX_INLINE_FLT]; /* 1-bit validity bitmap */
    uint8_t *rmask;
} OhlcvScratch;

static void ohlcv_scratch_free(OhlcvScratch *s) {
    aura_aligned_free(s->ts);
    aura_aligned_free(s->px);
    aura_aligned_free(s->qt);
    aura_aligned_free(s->px_w);
    aura_aligned_free(s->qt_w);
    free(s->ts_null);
    free(s->px_null);
    free(s->qt_null);
    for (int i = 0; i < OHLCV_MAX_INLINE_FLT; i++) {
        free(s->fdat[i]);
        free(s->fnul[i]);
    }
    free(s->rmask);
    memset(s, 0, sizeof *s);
}

static int ohlcv_scratch_ensure(OhlcvScratch *s, size_t need, int need_qt, int need_px_w, int need_qt_w,
                                int ts_nul, int px_nul, int qt_nul, const OhlcvJob *J) {
    if (need <= s->cap) return AURA_OK;
    ohlcv_scratch_free(s);
    size_t cap = need < 65536 ? 65536 : need;
    size_t bytes8 = ((cap * 8 + 63) / 64) * 64;
    size_t bm_bytes = ((cap + 7) >> 3) + 8;
    s->ts = (int64_t *)aura_aligned_alloc(64, bytes8);
    s->px = aura_aligned_alloc(64, bytes8);
    if (need_qt) s->qt = aura_aligned_alloc(64, bytes8);
    if (need_px_w) s->px_w = (double *)aura_aligned_alloc(64, bytes8);
    if (need_qt_w) s->qt_w = (double *)aura_aligned_alloc(64, bytes8);
    if (ts_nul) s->ts_null = (uint8_t *)malloc(bm_bytes);
    if (px_nul) s->px_null = (uint8_t *)malloc(bm_bytes);
    if (qt_nul) s->qt_null = (uint8_t *)malloc(bm_bytes);
    if (!s->ts || !s->px || (need_qt && !s->qt) || (need_px_w && !s->px_w) || (need_qt_w && !s->qt_w) ||
        (ts_nul && !s->ts_null) || (px_nul && !s->px_null) || (qt_nul && !s->qt_null)) {
        ohlcv_scratch_free(s);
        return AURA_ERR_NOMEM;
    }
    if (J->inline_flt && J->nfltp > 0) {
        s->rmask = (uint8_t *)malloc(cap);
        if (!s->rmask) { ohlcv_scratch_free(s); return AURA_ERR_NOMEM; }
        for (int u = 0; u < J->nfltc; u++) {
            if (J->fltc[u].reuse >= 0) continue;
            size_t esz = J->fltc[u].phys_kind == AURA_KIND_BOOL ? 1 :
                         J->fltc[u].phys_kind == AURA_KIND_STR  ? 4 : 8;
            s->fdat[u] = malloc(cap * esz);
            if (!s->fdat[u]) { ohlcv_scratch_free(s); return AURA_ERR_NOMEM; }
            if (J->fltc[u].nullable) {
                s->fnul[u] = (uint8_t *)malloc(bm_bytes);
                if (!s->fnul[u]) { ohlcv_scratch_free(s); return AURA_ERR_NOMEM; }
            }
        }
    }
    s->cap = cap;
    return AURA_OK;
}

/* Evaluate compiled inline predicates directly over decoded scratch buffers into sc->rmask[0..n). */
static int64_t ohlcv_eval_inline_flt(const OhlcvJob *J, const OhlcvScratch *sc, int64_t n) {
    uint8_t *restrict m = sc->rmask;
    for (int p = 0; p < J->nfltp; p++) {
        const OhlcvFltPred *op = &J->fltp[p];
        const FPred *P = op->fp;
        const OhlcvFltCol *fc = &J->fltc[op->ucol];
        const void *dat = fc->reuse == 0 ? (const void *)sc->ts :
                          fc->reuse == 1 ? sc->px :
                          fc->reuse == 2 ? sc->qt : sc->fdat[op->ucol];
        const uint8_t *bm = NULL;
        if (fc->nullable) {
            const uint8_t *raw_bm = fc->reuse == 0 ? sc->ts_null :
                                    fc->reuse == 1 ? sc->px_null :
                                    fc->reuse == 2 ? sc->qt_null : sc->fnul[op->ucol];
            if (raw_bm && ohlcv_bitmap_has_null(raw_bm, n)) bm = raw_bm;
        }
        const int first = (p == 0);
        if (fc->phys_kind == AURA_KIND_STR) {
            const int32_t *restrict ids = (const int32_t *)dat;
            if (!bm && op->single_str) {
                const int32_t tid = op->single_id;
                if (first) {
                    for (int64_t i = 0; i < n; i++) m[i] = (uint8_t)(ids[i] == tid);
                } else {
                    for (int64_t i = 0; i < n; i++) m[i] &= (uint8_t)(ids[i] == tid);
                }
            } else {
                const uint8_t *restrict lut = P->lut;
                const uint64_t nlut = (uint64_t)P->nlut;
                const uint8_t wn = P->want_null;
                if (!bm) {
                    if (first) {
                        for (int64_t i = 0; i < n; i++) {
                            uint64_t id = (uint64_t)(int64_t)ids[i];
                            m[i] = id < nlut ? lut[id] : 0;
                        }
                    } else {
                        for (int64_t i = 0; i < n; i++) {
                            uint64_t id = (uint64_t)(int64_t)ids[i];
                            m[i] &= id < nlut ? lut[id] : 0;
                        }
                    }
                } else {
                    for (int64_t i = 0; i < n; i++) {
                        uint8_t hit;
                        if (ohlcv_bitmap_is_null(bm, i)) hit = wn;
                        else {
                            uint64_t id = (uint64_t)(int64_t)ids[i];
                            hit = id < nlut ? lut[id] : 0;
                        }
                        m[i] = first ? hit : (uint8_t)(m[i] & hit);
                    }
                }
            }
        } else if (fc->phys_kind == AURA_KIND_BOOL) {
            const uint8_t *restrict bv = (const uint8_t *)dat;
            const uint8_t wt = P->want_true, wf = P->want_false, wn = P->want_null;
            if (!bm) {
                if (first) {
                    for (int64_t i = 0; i < n; i++) m[i] = bv[i] ? wt : wf;
                } else {
                    for (int64_t i = 0; i < n; i++) m[i] &= bv[i] ? wt : wf;
                }
            } else {
                for (int64_t i = 0; i < n; i++) {
                    uint8_t hit = ohlcv_bitmap_is_null(bm, i) ? wn : (bv[i] ? wt : wf);
                    m[i] = first ? hit : (uint8_t)(m[i] & hit);
                }
            }
        } else if (P->cmp == FV_U64) {
            const uint64_t *restrict uv = (const uint64_t *)dat;
            const uint8_t wn = P->want_null;
            if (!bm && P->n == 1) {
                const uint64_t t0 = P->u64[0];
                if (first) { for (int64_t i = 0; i < n; i++) m[i] = (uint8_t)(uv[i] == t0); }
                else       { for (int64_t i = 0; i < n; i++) m[i] &= (uint8_t)(uv[i] == t0); }
            } else if (!bm && P->n == 2) {
                const uint64_t t0 = P->u64[0], t1 = P->u64[1];
                if (first) { for (int64_t i = 0; i < n; i++) m[i] = (uint8_t)((uv[i] == t0) | (uv[i] == t1)); }
                else       { for (int64_t i = 0; i < n; i++) m[i] &= (uint8_t)((uv[i] == t0) | (uv[i] == t1)); }
            } else {
                for (int64_t i = 0; i < n; i++) {
                    uint8_t hit = (bm && ohlcv_bitmap_is_null(bm, i)) ? wn : (uint8_t)(P->n > 0 && has_u64(P, uv[i]));
                    m[i] = first ? hit : (uint8_t)(m[i] & hit);
                }
            }
        } else {
            const int64_t *restrict iv = (const int64_t *)dat;
            const uint8_t wn = P->want_null;
            if (!bm && P->n == 1) {
                const int64_t t0 = P->i64[0];
                if (first) { for (int64_t i = 0; i < n; i++) m[i] = (uint8_t)(iv[i] == t0); }
                else       { for (int64_t i = 0; i < n; i++) m[i] &= (uint8_t)(iv[i] == t0); }
            } else if (!bm && P->n == 2) {
                const int64_t t0 = P->i64[0], t1 = P->i64[1];
                if (first) { for (int64_t i = 0; i < n; i++) m[i] = (uint8_t)((iv[i] == t0) | (iv[i] == t1)); }
                else       { for (int64_t i = 0; i < n; i++) m[i] &= (uint8_t)((iv[i] == t0) | (iv[i] == t1)); }
            } else {
                for (int64_t i = 0; i < n; i++) {
                    uint8_t hit = (bm && ohlcv_bitmap_is_null(bm, i)) ? wn : (uint8_t)(P->n > 0 && has_i64(P, iv[i]));
                    m[i] = first ? hit : (uint8_t)(m[i] & hit);
                }
            }
        }
    }
    int64_t kept = 0;
    for (int64_t i = 0; i < n; i++) kept += m[i];
    return kept;
}

/* Cold-path bar push / OOO helpers kept noinline so the hot fold loops stay 100% register-resident with zero spills */
static __attribute__((noinline)) int ohlcv_push_i_cold(
    OhlcvChunk *ch, OhlcvHT *ht, int use_compact, OhlcvPage **apg_p, int64_t **sb_p,
    size_t *p_cap_p, size_t *p_idx_p, size_t *p_fast_lim_p, size_t *m_p,
    int64_t cur_b, int64_t op_ts, int64_t op_row, int64_t cl_ts, int64_t cl_row,
    int64_t op_i, int64_t hi_i, int64_t lo_i, int64_t cl_i, i128 vol_i, int64_t cnt) {
    if (!use_compact) {
        return ohlcv_ht_push_new_i(ch, ht, m_p,
                                   (OhlcvBarI){cur_b, op_ts, op_row, cl_ts, cl_row,
                                               op_i, hi_i, lo_i, cl_i, cnt, vol_i});
    }
    OhlcvPage *apg = *apg_p;
    size_t p_idx = *p_idx_p, p_cap = *p_cap_p;
    if (p_idx >= p_cap) {
        if (apg) apg->len = p_idx;
        int rc = chunk_page_new(ch, &apg);
        if (rc != AURA_OK) return rc;
        *apg_p = apg;
        *sb_p = (int64_t *)apg->slab;
        p_cap = *p_cap_p = apg->cap;
        p_idx = 0;
    }
    if (*m_p == 0) ch->first_meta = (OhlcvEdgeMeta){op_ts, op_row, cl_ts, cl_row};
    int64_t *sb = *sb_p;
    sb[0 * p_cap + p_idx] = cur_b;
    sb[1 * p_cap + p_idx] = op_i;
    sb[2 * p_cap + p_idx] = hi_i;
    sb[3 * p_cap + p_idx] = lo_i;
    sb[4 * p_cap + p_idx] = cl_i;
    sb[5 * p_cap + p_idx] = ohlcv_i128_lo(vol_i);
    sb[6 * p_cap + p_idx] = cnt;
    if (apg->vol_hi != NULL || vol_i < (i128)INT64_MIN || vol_i > (i128)INT64_MAX) {
        int rc = page_ensure_vol_hi(apg, p_idx);
        if (rc != AURA_OK) return rc;
        apg->vol_hi[p_idx] = ohlcv_i128_hi(vol_i);
        *p_fast_lim_p = 0;
    } else {
        *p_fast_lim_p = p_cap;
    }
    *p_idx_p = p_idx + 1;
    (*m_p)++;
    return AURA_OK;
}

static __attribute__((noinline)) int ohlcv_push_if_cold(
    OhlcvChunk *ch, OhlcvHT *ht, int use_compact, OhlcvPage **apg_p, int64_t **sb_p,
    size_t *p_cap_p, size_t *p_idx_p, size_t *p_fast_lim_p, size_t *m_p,
    int64_t cur_b, int64_t op_ts, int64_t op_row, int64_t cl_ts, int64_t cl_row,
    int64_t op_i, int64_t hi_i, int64_t lo_i, int64_t cl_i, double vol_f, int64_t cnt) {
    if (!use_compact) {
        return ohlcv_ht_push_new_if(ch, ht, m_p,
                                    (OhlcvBarIF){cur_b, op_ts, op_row, cl_ts, cl_row,
                                                 op_i, hi_i, lo_i, cl_i, vol_f, cnt});
    }
    OhlcvPage *apg = *apg_p;
    size_t p_idx = *p_idx_p, p_cap = *p_cap_p;
    if (p_idx >= p_cap) {
        if (apg) apg->len = p_idx;
        int rc = chunk_page_new(ch, &apg);
        if (rc != AURA_OK) return rc;
        *apg_p = apg;
        *sb_p = (int64_t *)apg->slab;
        p_cap = *p_cap_p = apg->cap;
        p_idx = 0;
    }
    if (*m_p == 0) ch->first_meta = (OhlcvEdgeMeta){op_ts, op_row, cl_ts, cl_row};
    int64_t *sb = *sb_p;
    double *db = (double *)apg->slab;
    sb[0 * p_cap + p_idx] = cur_b;
    sb[1 * p_cap + p_idx] = op_i;
    sb[2 * p_cap + p_idx] = hi_i;
    sb[3 * p_cap + p_idx] = lo_i;
    sb[4 * p_cap + p_idx] = cl_i;
    db[5 * p_cap + p_idx] = vol_f;
    sb[6 * p_cap + p_idx] = cnt;
    *p_fast_lim_p = p_cap;
    *p_idx_p = p_idx + 1;
    (*m_p)++;
    return AURA_OK;
}

static __attribute__((noinline)) int ohlcv_push_f_cold(
    OhlcvChunk *ch, OhlcvHT *ht, int use_compact, OhlcvPage **apg_p, int64_t **sb_p,
    size_t *p_cap_p, size_t *p_idx_p, size_t *p_fast_lim_p, size_t *m_p,
    int64_t cur_b, int64_t op_ts, int64_t op_row, int64_t cl_ts, int64_t cl_row,
    double op_f, double hi_f, double lo_f, double cl_f, double vol_f, int64_t cnt) {
    if (!use_compact) {
        return ohlcv_ht_push_new_f(ch, ht, m_p,
                                   (OhlcvBarF){cur_b, op_ts, op_row, cl_ts, cl_row,
                                               op_f, hi_f, lo_f, cl_f, vol_f, cnt});
    }
    OhlcvPage *apg = *apg_p;
    size_t p_idx = *p_idx_p, p_cap = *p_cap_p;
    if (p_idx >= p_cap) {
        if (apg) apg->len = p_idx;
        int rc = chunk_page_new(ch, &apg);
        if (rc != AURA_OK) return rc;
        *apg_p = apg;
        *sb_p = (int64_t *)apg->slab;
        p_cap = *p_cap_p = apg->cap;
        p_idx = 0;
    }
    if (*m_p == 0) ch->first_meta = (OhlcvEdgeMeta){op_ts, op_row, cl_ts, cl_row};
    int64_t *sb = *sb_p;
    double *db = (double *)apg->slab;
    sb[0 * p_cap + p_idx] = cur_b;
    db[1 * p_cap + p_idx] = op_f;
    db[2 * p_cap + p_idx] = hi_f;
    db[3 * p_cap + p_idx] = lo_f;
    db[4 * p_cap + p_idx] = cl_f;
    db[5 * p_cap + p_idx] = vol_f;
    sb[6 * p_cap + p_idx] = cnt;
    *p_fast_lim_p = p_cap;
    *p_idx_p = p_idx + 1;
    (*m_p)++;
    return AURA_OK;
}

/* Returns AURA_OK (0) on fold, 1 if chunk must restart in full mode, or < 0 on error. */
static __attribute__((noinline)) int ohlcv_ooo_i_cold(
    OhlcvChunk *ch, OhlcvHT *ht, int *use_compact_p, OhlcvPage **apg_p, int64_t **sb_p,
    size_t *p_cap_p, size_t *p_idx_p, size_t *p_fast_lim_p, size_t *m_p,
    int64_t t, int64_t base_ts, int64_t tf, OhlcvFastDiv fdiv, int64_t row, int64_t p, int64_t q) {
    if (*use_compact_p) {
        if (*m_p == 0) {
            *use_compact_p = 0;
            chunk_pages_free(ch);
            *apg_p = NULL; *sb_p = NULL; *p_cap_p = *p_idx_p = *p_fast_lim_p = 0;
        } else {
            return 1; /* restart chunk in full mode */
        }
    }
    int64_t b = ohlcv_bucket_fast(t, base_ts, tf, fdiv);
    return ohlcv_ht_ooo_i(ch, ht, m_p, b, t, row, p, q);
}

static __attribute__((noinline)) int ohlcv_ooo_if_cold(
    OhlcvChunk *ch, OhlcvHT *ht, int *use_compact_p, OhlcvPage **apg_p, int64_t **sb_p,
    size_t *p_cap_p, size_t *p_idx_p, size_t *p_fast_lim_p, size_t *m_p,
    int64_t t, int64_t base_ts, int64_t tf, OhlcvFastDiv fdiv, int64_t row, int64_t p, double q) {
    if (*use_compact_p) {
        if (*m_p == 0) {
            *use_compact_p = 0;
            chunk_pages_free(ch);
            *apg_p = NULL; *sb_p = NULL; *p_cap_p = *p_idx_p = *p_fast_lim_p = 0;
        } else {
            return 1; /* restart chunk in full mode */
        }
    }
    int64_t b = ohlcv_bucket_fast(t, base_ts, tf, fdiv);
    return ohlcv_ht_ooo_if(ch, ht, m_p, b, t, row, p, q);
}

static __attribute__((noinline)) int ohlcv_ooo_f_cold(
    OhlcvChunk *ch, OhlcvHT *ht, int *use_compact_p, OhlcvPage **apg_p, int64_t **sb_p,
    size_t *p_cap_p, size_t *p_idx_p, size_t *p_fast_lim_p, size_t *m_p,
    int64_t t, int64_t base_ts, int64_t tf, OhlcvFastDiv fdiv, int64_t row, double p, double q) {
    if (*use_compact_p) {
        if (*m_p == 0) {
            *use_compact_p = 0;
            chunk_pages_free(ch);
            *apg_p = NULL; *sb_p = NULL; *p_cap_p = *p_idx_p = *p_fast_lim_p = 0;
        } else {
            return 1; /* restart chunk in full mode */
        }
    }
    int64_t b = ohlcv_bucket_fast(t, base_ts, tf, fdiv);
    return ohlcv_ht_ooo_f(ch, ht, m_p, b, t, row, p, q);
}

static int ohlcv_fold_chunk(OhlcvJob *J, int cidx, WorkerScratch *ws, OhlcvScratch *sc, AuraColOut *out_cols) {
    const AuraFile *f = J->f;
    const AuraSchema *s = &f->schema;
    OhlcvChunk *ch = &J->chunks[cidx];

    const int64_t k0 = (J->nblocks * (int64_t)cidx) / J->nchunks;
    const int64_t k1 = (J->nblocks * (int64_t)(cidx + 1)) / J->nchunks;
    if (k0 >= k1) return AURA_OK;

    const int ts_nul = (s->columns[J->col_ts].column_flags & AURA_COL_NULLABLE) != 0;
    const int px_nul = (s->columns[J->col_px].column_flags & AURA_COL_NULLABLE) != 0;
    const int qt_nul = J->has_qty && !J->px_eq_qt && ((s->columns[J->col_qt].column_flags & AURA_COL_NULLABLE) != 0);
    const int need_px_w = (J->fold_mode == OFOLD_F64) && J->px_kind != OCOL_F64;
    const int need_qt_w = (J->fold_mode != OFOLD_I64) && J->has_qty && !J->px_eq_qt && J->qt_kind != OCOL_F64;

    const int64_t tf = J->tf;
    const uint64_t utf = (uint64_t)tf;
    const int64_t base_ts = J->base_ts;
    const OhlcvFastDiv fdiv = J->fdiv;

    int use_compact = J->force_full ? 0 : 1;
    OhlcvHT ht;
    memset(&ht, 0, sizeof ht);
    aura_once(&g_ohlcv_seed_once, ohlcv_seed_init);
    ht.seed = hmix64(g_ohlcv_base_seed ^ (uint64_t)(uintptr_t)ch ^ ((uint64_t)(uint32_t)cidx << 32) ^
                     ((uint64_t)tf * 0x9e3779b97f4a7c15ULL));

restart_full:;
    int rc = AURA_OK;
    int has_cur = 0;
    size_t m = 0;
    ch->rows_seen = 0;

    /* Minimal compact page cursor: only 4 locals (p_fast_lim == 0 forces cold helper for bar 0 / full mode / vol_hi) */
    OhlcvPage *apg = NULL;
    int64_t *sb = NULL;
    size_t p_idx = 0, p_cap = 0, p_fast_lim = 0;

    /* Active bar state in registers */
    int64_t cur_b = 0, op_ts = 0, op_row = 0, cl_ts = 0, cl_row = 0, cnt = 0;
    int64_t op_i = 0, hi_i = 0, lo_i = 0, cl_i = 0;
    i128    vol_i = 0;
    double  op_f = 0.0, hi_f = 0.0, lo_f = 0.0, cl_f = 0.0, vol_f = 0.0;

    int restart_needed = 0;

#define PUSH_I(V) do {                                                                                         \
    i128 vv_ = (V);                                                                                            \
    if (__builtin_expect(p_idx < p_fast_lim && (i128)(int64_t)vv_ == vv_, 1)) {                                \
        sb[0 * p_cap + p_idx] = cur_b;                                                                         \
        sb[1 * p_cap + p_idx] = op_i;                                                                          \
        sb[2 * p_cap + p_idx] = hi_i;                                                                          \
        sb[3 * p_cap + p_idx] = lo_i;                                                                          \
        sb[4 * p_cap + p_idx] = cl_i;                                                                          \
        sb[5 * p_cap + p_idx] = (int64_t)vv_;                                                                  \
        sb[6 * p_cap + p_idx] = cnt;                                                                           \
        p_idx++;                                                                                               \
        m++;                                                                                                   \
    } else {                                                                                                   \
        rc = ohlcv_push_i_cold(ch, &ht, use_compact, &apg, &sb, &p_cap, &p_idx, &p_fast_lim, &m,               \
                               cur_b, op_ts, op_row, cl_ts, cl_row, op_i, hi_i, lo_i, cl_i, vv_, cnt);         \
    }                                                                                                          \
} while (0)

#define OOO_I(Q) do {                                                                                          \
    int orc_ = ohlcv_ooo_i_cold(ch, &ht, &use_compact, &apg, &sb, &p_cap, &p_idx, &p_fast_lim, &m,             \
                                t, base_ts, tf, fdiv, row0 + i, p, (Q));                                       \
    if (orc_ == 1) { restart_needed = 1; break; }                                                              \
    rc = orc_;                                                                                                 \
} while (0)

#define PUSH_IF(V) do {                                                                                        \
    if (__builtin_expect(p_idx < p_fast_lim, 1)) {                                                             \
        double *db_ = (double *)sb;                                                                            \
        sb[0 * p_cap + p_idx]  = cur_b;                                                                        \
        sb[1 * p_cap + p_idx]  = op_i;                                                                         \
        sb[2 * p_cap + p_idx]  = hi_i;                                                                         \
        sb[3 * p_cap + p_idx]  = lo_i;                                                                         \
        sb[4 * p_cap + p_idx]  = cl_i;                                                                         \
        db_[5 * p_cap + p_idx] = (V);                                                                          \
        sb[6 * p_cap + p_idx]  = cnt;                                                                          \
        p_idx++;                                                                                               \
        m++;                                                                                                   \
    } else {                                                                                                   \
        rc = ohlcv_push_if_cold(ch, &ht, use_compact, &apg, &sb, &p_cap, &p_idx, &p_fast_lim, &m,              \
                                cur_b, op_ts, op_row, cl_ts, cl_row, op_i, hi_i, lo_i, cl_i, (V), cnt);        \
    }                                                                                                          \
} while (0)

#define OOO_IF(Q) do {                                                                                         \
    int orc_ = ohlcv_ooo_if_cold(ch, &ht, &use_compact, &apg, &sb, &p_cap, &p_idx, &p_fast_lim, &m,            \
                                 t, base_ts, tf, fdiv, row0 + i, p, (Q));                                      \
    if (orc_ == 1) { restart_needed = 1; break; }                                                              \
    rc = orc_;                                                                                                 \
} while (0)

#define PUSH_F(V) do {                                                                                         \
    if (__builtin_expect(p_idx < p_fast_lim, 1)) {                                                             \
        double *db_ = (double *)sb;                                                                            \
        sb[0 * p_cap + p_idx]  = cur_b;                                                                        \
        db_[1 * p_cap + p_idx] = op_f;                                                                         \
        db_[2 * p_cap + p_idx] = hi_f;                                                                         \
        db_[3 * p_cap + p_idx] = lo_f;                                                                         \
        db_[4 * p_cap + p_idx] = cl_f;                                                                         \
        db_[5 * p_cap + p_idx] = (V);                                                                          \
        sb[6 * p_cap + p_idx]  = cnt;                                                                          \
        p_idx++;                                                                                               \
        m++;                                                                                                   \
    } else {                                                                                                   \
        rc = ohlcv_push_f_cold(ch, &ht, use_compact, &apg, &sb, &p_cap, &p_idx, &p_fast_lim, &m,               \
                               cur_b, op_ts, op_row, cl_ts, cl_row, op_f, hi_f, lo_f, cl_f, (V), cnt);         \
    }                                                                                                          \
} while (0)

#define OOO_F(Q) do {                                                                                          \
    int orc_ = ohlcv_ooo_f_cold(ch, &ht, &use_compact, &apg, &sb, &p_cap, &p_idx, &p_fast_lim, &m,             \
                                t, base_ts, tf, fdiv, row0 + i, p, (Q));                                       \
    if (orc_ == 1) { restart_needed = 1; break; }                                                              \
    rc = orc_;                                                                                                 \
} while (0)

    for (int64_t k = k0; k < k1 && rc == AURA_OK && !restart_needed; k++) {
        if (__atomic_load_n(&J->rc, __ATOMIC_RELAXED) != 0) break;
        const int64_t blk = J->blocks[k];
        const AuraBlockInfo *bi = &f->blocks[blk];
        const int64_t n = bi->parent_rows;
        if (n <= 0) continue;

        uint8_t *rmask = NULL;
        int rmask_owned = 0;
        if (J->flt && !J->inline_flt) {
            int64_t rn = 0, rkept = n;
            rc = filter_rows(J->flt, blk, blk + 1, NULL, &rmask, &rn, &rkept);
            if (rc != AURA_OK) break;
            if (rkept == 0) { free(rmask); continue; }
            if (rn != n) { free(rmask); rc = AURA_ERR_CORRUPT; break; }
            if (rkept == n) { free(rmask); rmask = NULL; }
            else rmask_owned = 1;
        }

        rc = ohlcv_scratch_ensure(sc, (size_t)n, J->has_qty && !J->px_eq_qt, need_px_w, need_qt_w,
                                  ts_nul, px_nul, qt_nul, J);
        if (rc != AURA_OK) { if (rmask_owned) free(rmask); break; }

        const uint8_t *bptr = f->data + bi->offset;
        /* When !inline_flt and J->flt ran filter_rows, filter_rows already checked CRC on blk when verify_crc==1 */
        const int do_crc = J->verify_crc && (J->inline_flt || !J->flt);
        if (do_crc && aura_crc32(bptr, (int64_t)bi->len, 0) != bi->crc32) {
            if (rmask_owned) free(rmask);
            rc = terr(AURA_ERR_CRC, "ohlcv: block %lld checksum mismatch", (long long)blk);
            break;
        }

        out_cols[J->col_ts].data = sc->ts;
        out_cols[J->col_ts].nulls = sc->ts_null;
        out_cols[J->col_ts].out_is_f64 = ts_nul ? AURA_OUT_BITMAP_NULLS : 0;

        out_cols[J->col_px].data = sc->px;
        out_cols[J->col_px].nulls = sc->px_null;
        out_cols[J->col_px].out_is_f64 = (uint8_t)(((J->fold_mode == OFOLD_F64 && J->px_kind == OCOL_F64) ? AURA_OUT_F64 : 0) |
                                                   (px_nul ? AURA_OUT_BITMAP_NULLS : 0));

        if (J->has_qty && !J->px_eq_qt) {
            out_cols[J->col_qt].data = sc->qt;
            out_cols[J->col_qt].nulls = sc->qt_null;
            out_cols[J->col_qt].out_is_f64 = (uint8_t)(((J->fold_mode != OFOLD_I64 && J->qt_kind == OCOL_F64) ? AURA_OUT_F64 : 0) |
                                                       (qt_nul ? AURA_OUT_BITMAP_NULLS : 0));
        }

        if (J->inline_flt) {
            for (int u = 0; u < J->nfltc; u++) {
                if (J->fltc[u].reuse >= 0) continue;
                uint32_t fc = J->fltc[u].col;
                out_cols[fc].data = sc->fdat[u];
                out_cols[fc].nulls = sc->fnul[u];
                out_cols[fc].out_is_f64 = J->fltc[u].nullable ? AURA_OUT_BITMAP_NULLS : 0;
            }
        }

        ws->cur_block = 0;
        __atomic_fetch_add(&g_blocks_decoded, 1, __ATOMIC_RELAXED);
        rc = decode_block_isa(s, f->str_count, ws, bptr, (int64_t)bi->len, bi->parent_rows, bi->child_rows,
                              bi->child_row0, 0, 0, &J->exec_mask, &J->want_mask, out_cols, NULL, NULL, 0);
        if (rc != AURA_OK) { if (rmask_owned) free(rmask); break; }

        const int64_t *restrict ts = sc->ts;
        const int64_t row0 = bi->parent_row0;
        const uint8_t *tn = (ts_nul && ohlcv_bitmap_has_null(sc->ts_null, n)) ? sc->ts_null : NULL;
        const uint8_t *pn = (px_nul && ohlcv_bitmap_has_null(sc->px_null, n)) ? sc->px_null : NULL;
        const uint8_t *qn = NULL;
        if (J->has_qty) {
            if (J->px_eq_qt) qn = pn;
            else if (qt_nul && ohlcv_bitmap_has_null(sc->qt_null, n)) qn = sc->qt_null;
        }
        const int check_win = J->has_window && !J->is_interior[k];

        /* Zero-rmask direct single-ID STR filter fast path (e.g., where={"sym": "BTC"}) */
        const int32_t *direct_str_ids = NULL;
        int32_t direct_str_tid = 0;
        if (J->inline_flt && J->nfltp > 0) {
            int can_direct = (J->nfltp == 1 && J->fltp[0].single_str &&
                              !check_win && !tn && !pn && !qn);
            if (can_direct) {
                const OhlcvFltCol *fc = &J->fltc[J->fltp[0].ucol];
                const uint8_t *fbm = (fc->nullable && fc->reuse < 0) ? sc->fnul[J->fltp[0].ucol] : NULL;
                if (fc->reuse < 0 && (!fbm || !ohlcv_bitmap_has_null(fbm, n))) {
                    direct_str_ids = (const int32_t *)sc->fdat[J->fltp[0].ucol];
                    direct_str_tid = J->fltp[0].single_id;
                } else {
                    can_direct = 0;
                }
            }
            if (!can_direct) {
                int64_t rkept = ohlcv_eval_inline_flt(J, sc, n);
                if (rkept == 0) continue;
                if (rkept < n) rmask = sc->rmask;
            }
        }

        const int slow_checks = check_win || rmask != NULL || tn != NULL || pn != NULL || qn != NULL;

        if (J->fold_mode == OFOLD_I64) {
            const int64_t *restrict px = (const int64_t *)sc->px;
            const int64_t *restrict qt = J->has_qty ? (J->px_eq_qt ? px : (const int64_t *)sc->qt) : NULL;

            if (direct_str_ids) {
                const int32_t *restrict fids = direct_str_ids;
                const int32_t tid = direct_str_tid;
                int64_t matched = 0;
                for (int64_t i = 0; i < n && rc == AURA_OK; i++) {
                    if (fids[i] != tid) continue;
                    int64_t t = ts[i], p = px[i], q = qt ? qt[i] : 0;
                    matched++;
                    if (!has_cur) {
                        cur_b = ohlcv_bucket_fast(t, base_ts, tf, fdiv);
                        op_ts = cl_ts = t;
                        op_row = cl_row = row0 + i;
                        op_i = hi_i = lo_i = cl_i = p;
                        vol_i = (i128)q;
                        cnt = 1;
                        has_cur = 1;
                    } else if (__builtin_expect(((uint64_t)t - (uint64_t)cur_b) < utf, 1)) {
                        if (__builtin_expect(t >= cl_ts, 1)) {
                            cl_ts = t; cl_row = row0 + i; cl_i = p;
                        } else if (key_before(t, row0 + i, op_ts, op_row)) {
                            op_ts = t; op_row = row0 + i; op_i = p;
                        }
                        hi_i = p > hi_i ? p : hi_i;
                        lo_i = p < lo_i ? p : lo_i;
                        vol_i += (i128)q;
                        cnt++;
                    } else if (__builtin_expect(t >= cur_b, 1)) {
                        PUSH_I(vol_i);
                        if (rc != AURA_OK) break;
                        cur_b = ohlcv_bucket_fast(t, base_ts, tf, fdiv);
                        op_ts = cl_ts = t;
                        op_row = cl_row = row0 + i;
                        op_i = hi_i = lo_i = cl_i = p;
                        vol_i = (i128)q;
                        cnt = 1;
                    } else {
                        OOO_I(q);
                        if (restart_needed) break;
                    }
                }
                if (!restart_needed) ch->rows_seen += matched;
            } else if (!slow_checks) {
                int64_t i = 0;
                if (!has_cur) {
                    int64_t t = ts[0];
                    cur_b = ohlcv_bucket_fast(t, base_ts, tf, fdiv);
                    op_ts = cl_ts = t;
                    op_row = cl_row = row0;
                    op_i = hi_i = lo_i = cl_i = px[0];
                    vol_i = qt ? (i128)qt[0] : 0;
                    cnt = 1;
                    has_cur = 1;
                    i = 1;
                }
                ch->rows_seen += n;
                if (qt) {
                    for (; i < n && rc == AURA_OK; i++) {
                        int64_t t = ts[i], p = px[i], q = qt[i];
                        if (__builtin_expect(((uint64_t)t - (uint64_t)cur_b) < utf, 1)) {
                            if (__builtin_expect(t >= cl_ts, 1)) {
                                cl_ts = t; cl_row = row0 + i; cl_i = p;
                            } else if (key_before(t, row0 + i, op_ts, op_row)) {
                                op_ts = t; op_row = row0 + i; op_i = p;
                            }
                            hi_i = p > hi_i ? p : hi_i;
                            lo_i = p < lo_i ? p : lo_i;
                            vol_i += (i128)q;
                            cnt++;
                        } else if (__builtin_expect(t >= cur_b, 1)) {
                            PUSH_I(vol_i);
                            if (rc != AURA_OK) break;
                            cur_b = ohlcv_bucket_fast(t, base_ts, tf, fdiv);
                            op_ts = cl_ts = t;
                            op_row = cl_row = row0 + i;
                            op_i = hi_i = lo_i = cl_i = p;
                            vol_i = (i128)q;
                            cnt = 1;
                        } else {
                            OOO_I(q);
                            if (restart_needed) break;
                        }
                    }
                } else {
                    for (; i < n && rc == AURA_OK; i++) {
                        int64_t t = ts[i], p = px[i];
                        if (__builtin_expect(((uint64_t)t - (uint64_t)cur_b) < utf, 1)) {
                            if (__builtin_expect(t >= cl_ts, 1)) {
                                cl_ts = t; cl_row = row0 + i; cl_i = p;
                            } else if (key_before(t, row0 + i, op_ts, op_row)) {
                                op_ts = t; op_row = row0 + i; op_i = p;
                            }
                            hi_i = p > hi_i ? p : hi_i;
                            lo_i = p < lo_i ? p : lo_i;
                            cnt++;
                        } else if (__builtin_expect(t >= cur_b, 1)) {
                            PUSH_I(0);
                            if (rc != AURA_OK) break;
                            cur_b = ohlcv_bucket_fast(t, base_ts, tf, fdiv);
                            op_ts = cl_ts = t;
                            op_row = cl_row = row0 + i;
                            op_i = hi_i = lo_i = cl_i = p;
                            cnt = 1;
                        } else {
                            OOO_I(0);
                            if (restart_needed) break;
                        }
                    }
                }
            } else {
                for (int64_t i = 0; i < n && rc == AURA_OK; i++) {
                    if (rmask && !rmask[i]) continue;
                    if (tn && ohlcv_bitmap_is_null(tn, i)) continue;
                    if (pn && ohlcv_bitmap_is_null(pn, i)) continue;
                    int64_t t = ts[i];
                    if (check_win && (t < J->win_lo || t > J->win_hi)) continue;
                    int64_t p = px[i];
                    int64_t q = (qt && !(qn && ohlcv_bitmap_is_null(qn, i))) ? qt[i] : 0;
                    ch->rows_seen++;
                    if (!has_cur) {
                        cur_b = ohlcv_bucket_fast(t, base_ts, tf, fdiv);
                        op_ts = cl_ts = t;
                        op_row = cl_row = row0 + i;
                        op_i = hi_i = lo_i = cl_i = p;
                        vol_i = (i128)q;
                        cnt = 1;
                        has_cur = 1;
                    } else if (__builtin_expect(((uint64_t)t - (uint64_t)cur_b) < utf, 1)) {
                        if (__builtin_expect(t >= cl_ts, 1)) {
                            cl_ts = t; cl_row = row0 + i; cl_i = p;
                        } else if (key_before(t, row0 + i, op_ts, op_row)) {
                            op_ts = t; op_row = row0 + i; op_i = p;
                        }
                        hi_i = p > hi_i ? p : hi_i;
                        lo_i = p < lo_i ? p : lo_i;
                        vol_i += (i128)q;
                        cnt++;
                    } else if (__builtin_expect(t >= cur_b, 1)) {
                        PUSH_I(vol_i);
                        if (rc != AURA_OK) break;
                        cur_b = ohlcv_bucket_fast(t, base_ts, tf, fdiv);
                        op_ts = cl_ts = t;
                        op_row = cl_row = row0 + i;
                        op_i = hi_i = lo_i = cl_i = p;
                        vol_i = (i128)q;
                        cnt = 1;
                    } else {
                        OOO_I(q);
                        if (restart_needed) break;
                    }
                }
            }
        } else if (J->fold_mode == OFOLD_IF) {
            const int64_t *restrict px = (const int64_t *)sc->px;
            const double *qt = NULL;
            if (J->has_qty) {
                if (need_qt_w) {
                    ohlcv_widen_to_f64((const int64_t *)sc->qt, sc->qt_w, n, J->qt_kind, J->qt_scale);
                    qt = sc->qt_w;
                } else {
                    qt = (const double *)sc->qt;
                }
            }

            if (direct_str_ids) {
                const int32_t *restrict fids = direct_str_ids;
                const int32_t tid = direct_str_tid;
                int64_t matched = 0;
                for (int64_t i = 0; i < n && rc == AURA_OK; i++) {
                    if (fids[i] != tid) continue;
                    int64_t t = ts[i], p = px[i];
                    double q = 0.0;
                    if (qt) { double qv = qt[i]; if (__builtin_expect(qv == qv, 1)) q = qv; }
                    matched++;
                    if (!has_cur) {
                        cur_b = ohlcv_bucket_fast(t, base_ts, tf, fdiv);
                        op_ts = cl_ts = t;
                        op_row = cl_row = row0 + i;
                        op_i = hi_i = lo_i = cl_i = p;
                        vol_f = q;
                        cnt = 1;
                        has_cur = 1;
                    } else if (__builtin_expect(((uint64_t)t - (uint64_t)cur_b) < utf, 1)) {
                        if (__builtin_expect(t >= cl_ts, 1)) {
                            cl_ts = t; cl_row = row0 + i; cl_i = p;
                        } else if (key_before(t, row0 + i, op_ts, op_row)) {
                            op_ts = t; op_row = row0 + i; op_i = p;
                        }
                        hi_i = p > hi_i ? p : hi_i;
                        lo_i = p < lo_i ? p : lo_i;
                        vol_f += q;
                        cnt++;
                    } else if (__builtin_expect(t >= cur_b, 1)) {
                        PUSH_IF(vol_f);
                        if (rc != AURA_OK) break;
                        cur_b = ohlcv_bucket_fast(t, base_ts, tf, fdiv);
                        op_ts = cl_ts = t;
                        op_row = cl_row = row0 + i;
                        op_i = hi_i = lo_i = cl_i = p;
                        vol_f = q;
                        cnt = 1;
                    } else {
                        OOO_IF(q);
                        if (restart_needed) break;
                    }
                }
                if (!restart_needed) ch->rows_seen += matched;
            } else if (!slow_checks) {
                int64_t i = 0;
                if (!has_cur) {
                    int64_t t = ts[0];
                    double q0 = 0.0;
                    if (qt) { double qv = qt[0]; if (__builtin_expect(qv == qv, 1)) q0 = qv; }
                    cur_b = ohlcv_bucket_fast(t, base_ts, tf, fdiv);
                    op_ts = cl_ts = t;
                    op_row = cl_row = row0;
                    op_i = hi_i = lo_i = cl_i = px[0];
                    vol_f = q0;
                    cnt = 1;
                    has_cur = 1;
                    i = 1;
                }
                if (qt) {
                    for (; i < n && rc == AURA_OK; i++) {
                        int64_t t = ts[i], p = px[i];
                        double q = qt[i];
                        if (__builtin_expect(!(q == q), 0)) q = 0.0;
                        if (__builtin_expect(((uint64_t)t - (uint64_t)cur_b) < utf, 1)) {
                            if (__builtin_expect(t >= cl_ts, 1)) {
                                cl_ts = t; cl_row = row0 + i; cl_i = p;
                            } else if (key_before(t, row0 + i, op_ts, op_row)) {
                                op_ts = t; op_row = row0 + i; op_i = p;
                            }
                            hi_i = p > hi_i ? p : hi_i;
                            lo_i = p < lo_i ? p : lo_i;
                            vol_f += q;
                            cnt++;
                        } else if (__builtin_expect(t >= cur_b, 1)) {
                            PUSH_IF(vol_f);
                            if (rc != AURA_OK) break;
                            cur_b = ohlcv_bucket_fast(t, base_ts, tf, fdiv);
                            op_ts = cl_ts = t;
                            op_row = cl_row = row0 + i;
                            op_i = hi_i = lo_i = cl_i = p;
                            vol_f = q;
                            cnt = 1;
                        } else {
                            OOO_IF(q);
                            if (restart_needed) break;
                        }
                    }
                } else {
                    for (; i < n && rc == AURA_OK; i++) {
                        int64_t t = ts[i], p = px[i];
                        if (__builtin_expect(((uint64_t)t - (uint64_t)cur_b) < utf, 1)) {
                            if (__builtin_expect(t >= cl_ts, 1)) {
                                cl_ts = t; cl_row = row0 + i; cl_i = p;
                            } else if (key_before(t, row0 + i, op_ts, op_row)) {
                                op_ts = t; op_row = row0 + i; op_i = p;
                            }
                            hi_i = p > hi_i ? p : hi_i;
                            lo_i = p < lo_i ? p : lo_i;
                            cnt++;
                        } else if (__builtin_expect(t >= cur_b, 1)) {
                            PUSH_IF(0.0);
                            if (rc != AURA_OK) break;
                            cur_b = ohlcv_bucket_fast(t, base_ts, tf, fdiv);
                            op_ts = cl_ts = t;
                            op_row = cl_row = row0 + i;
                            op_i = hi_i = lo_i = cl_i = p;
                            cnt = 1;
                        } else {
                            OOO_IF(0.0);
                            if (restart_needed) break;
                        }
                    }
                }
                if (!restart_needed) ch->rows_seen += n;
            } else {
                for (int64_t i = 0; i < n && rc == AURA_OK; i++) {
                    if (rmask && !rmask[i]) continue;
                    if (tn && ohlcv_bitmap_is_null(tn, i)) continue;
                    if (pn && ohlcv_bitmap_is_null(pn, i)) continue;
                    int64_t t = ts[i];
                    if (check_win && (t < J->win_lo || t > J->win_hi)) continue;
                    int64_t p = px[i];
                    double q = 0.0;
                    if (qt && !(qn && ohlcv_bitmap_is_null(qn, i))) {
                        double qv = qt[i];
                        if (qv == qv) q = qv;
                    }
                    ch->rows_seen++;
                    if (!has_cur) {
                        cur_b = ohlcv_bucket_fast(t, base_ts, tf, fdiv);
                        op_ts = cl_ts = t;
                        op_row = cl_row = row0 + i;
                        op_i = hi_i = lo_i = cl_i = p;
                        vol_f = q;
                        cnt = 1;
                        has_cur = 1;
                    } else if (__builtin_expect(((uint64_t)t - (uint64_t)cur_b) < utf, 1)) {
                        if (__builtin_expect(t >= cl_ts, 1)) {
                            cl_ts = t; cl_row = row0 + i; cl_i = p;
                        } else if (key_before(t, row0 + i, op_ts, op_row)) {
                            op_ts = t; op_row = row0 + i; op_i = p;
                        }
                        hi_i = p > hi_i ? p : hi_i;
                        lo_i = p < lo_i ? p : lo_i;
                        vol_f += q;
                        cnt++;
                    } else if (__builtin_expect(t >= cur_b, 1)) {
                        PUSH_IF(vol_f);
                        if (rc != AURA_OK) break;
                        cur_b = ohlcv_bucket_fast(t, base_ts, tf, fdiv);
                        op_ts = cl_ts = t;
                        op_row = cl_row = row0 + i;
                        op_i = hi_i = lo_i = cl_i = p;
                        vol_f = q;
                        cnt = 1;
                    } else {
                        OOO_IF(q);
                        if (restart_needed) break;
                    }
                }
            }
        } else {
            const double *px;
            if (need_px_w) {
                ohlcv_widen_to_f64((const int64_t *)sc->px, sc->px_w, n, J->px_kind, J->px_scale);
                px = sc->px_w;
            } else {
                px = (const double *)sc->px;
            }
            const double *qt = NULL;
            if (J->has_qty) {
                if (J->px_eq_qt) qt = px;
                else if (need_qt_w) {
                    ohlcv_widen_to_f64((const int64_t *)sc->qt, sc->qt_w, n, J->qt_kind, J->qt_scale);
                    qt = sc->qt_w;
                } else {
                    qt = (const double *)sc->qt;
                }
            }

            if (direct_str_ids) {
                const int32_t *restrict fids = direct_str_ids;
                const int32_t tid = direct_str_tid;
                int64_t matched = 0;
                for (int64_t i = 0; i < n && rc == AURA_OK; i++) {
                    if (fids[i] != tid) continue;
                    double p = px[i];
                    if (__builtin_expect(!(p == p), 0)) continue;
                    int64_t t = ts[i];
                    double q = 0.0;
                    if (qt) { double qv = qt[i]; if (__builtin_expect(qv == qv, 1)) q = qv; }
                    matched++;
                    if (!has_cur) {
                        cur_b = ohlcv_bucket_fast(t, base_ts, tf, fdiv);
                        op_ts = cl_ts = t;
                        op_row = cl_row = row0 + i;
                        op_f = hi_f = lo_f = cl_f = p;
                        vol_f = q;
                        cnt = 1;
                        has_cur = 1;
                    } else if (__builtin_expect(((uint64_t)t - (uint64_t)cur_b) < utf, 1)) {
                        if (__builtin_expect(t >= cl_ts, 1)) {
                            cl_ts = t; cl_row = row0 + i; cl_f = p;
                        } else if (key_before(t, row0 + i, op_ts, op_row)) {
                            op_ts = t; op_row = row0 + i; op_f = p;
                        }
                        hi_f = p > hi_f ? p : hi_f;
                        lo_f = p < lo_f ? p : lo_f;
                        vol_f += q;
                        cnt++;
                    } else if (__builtin_expect(t >= cur_b, 1)) {
                        PUSH_F(vol_f);
                        if (rc != AURA_OK) break;
                        cur_b = ohlcv_bucket_fast(t, base_ts, tf, fdiv);
                        op_ts = cl_ts = t;
                        op_row = cl_row = row0 + i;
                        op_f = hi_f = lo_f = cl_f = p;
                        vol_f = q;
                        cnt = 1;
                    } else {
                        OOO_F(q);
                        if (restart_needed) break;
                    }
                }
                if (!restart_needed) ch->rows_seen += matched;
            } else if (!slow_checks) {
                /* Handle NaNs inline without two separate 65K-row pre-scans */
                int64_t i = 0, skipped = 0;
                if (!has_cur) {
                    while (i < n && !(px[i] == px[i])) { skipped++; i++; }
                    if (i < n) {
                        int64_t t = ts[i];
                        double q0 = 0.0;
                        if (qt) { double qv = qt[i]; if (__builtin_expect(qv == qv, 1)) q0 = qv; }
                        cur_b = ohlcv_bucket_fast(t, base_ts, tf, fdiv);
                        op_ts = cl_ts = t;
                        op_row = cl_row = row0 + i;
                        op_f = hi_f = lo_f = cl_f = px[i];
                        vol_f = q0;
                        cnt = 1;
                        has_cur = 1;
                        i++;
                    }
                }
                if (qt) {
                    for (; i < n && rc == AURA_OK; i++) {
                        double p = px[i];
                        if (__builtin_expect(!(p == p), 0)) { skipped++; continue; }
                        int64_t t = ts[i];
                        double q = qt[i];
                        if (__builtin_expect(!(q == q), 0)) q = 0.0;
                        if (__builtin_expect(((uint64_t)t - (uint64_t)cur_b) < utf, 1)) {
                            if (__builtin_expect(t >= cl_ts, 1)) {
                                cl_ts = t; cl_row = row0 + i; cl_f = p;
                            } else if (key_before(t, row0 + i, op_ts, op_row)) {
                                op_ts = t; op_row = row0 + i; op_f = p;
                            }
                            hi_f = p > hi_f ? p : hi_f;
                            lo_f = p < lo_f ? p : lo_f;
                            vol_f += q;
                            cnt++;
                        } else if (__builtin_expect(t >= cur_b, 1)) {
                            PUSH_F(vol_f);
                            if (rc != AURA_OK) break;
                            cur_b = ohlcv_bucket_fast(t, base_ts, tf, fdiv);
                            op_ts = cl_ts = t;
                            op_row = cl_row = row0 + i;
                            op_f = hi_f = lo_f = cl_f = p;
                            vol_f = q;
                            cnt = 1;
                        } else {
                            OOO_F(q);
                            if (restart_needed) break;
                        }
                    }
                } else {
                    for (; i < n && rc == AURA_OK; i++) {
                        double p = px[i];
                        if (__builtin_expect(!(p == p), 0)) { skipped++; continue; }
                        int64_t t = ts[i];
                        if (__builtin_expect(((uint64_t)t - (uint64_t)cur_b) < utf, 1)) {
                            if (__builtin_expect(t >= cl_ts, 1)) {
                                cl_ts = t; cl_row = row0 + i; cl_f = p;
                            } else if (key_before(t, row0 + i, op_ts, op_row)) {
                                op_ts = t; op_row = row0 + i; op_f = p;
                            }
                            hi_f = p > hi_f ? p : hi_f;
                            lo_f = p < lo_f ? p : lo_f;
                            cnt++;
                        } else if (__builtin_expect(t >= cur_b, 1)) {
                            PUSH_F(0.0);
                            if (rc != AURA_OK) break;
                            cur_b = ohlcv_bucket_fast(t, base_ts, tf, fdiv);
                            op_ts = cl_ts = t;
                            op_row = cl_row = row0 + i;
                            op_f = hi_f = lo_f = cl_f = p;
                            cnt = 1;
                        } else {
                            OOO_F(0.0);
                            if (restart_needed) break;
                        }
                    }
                }
                if (!restart_needed) ch->rows_seen += (n - skipped);
            } else {
                for (int64_t i = 0; i < n && rc == AURA_OK; i++) {
                    if (rmask && !rmask[i]) continue;
                    if (tn && ohlcv_bitmap_is_null(tn, i)) continue;
                    if (pn && ohlcv_bitmap_is_null(pn, i)) continue;
                    double p = px[i];
                    if (!(p == p)) continue; /* NaN price */
                    int64_t t = ts[i];
                    if (check_win && (t < J->win_lo || t > J->win_hi)) continue;
                    double q = 0.0;
                    if (qt && !(qn && ohlcv_bitmap_is_null(qn, i))) {
                        double qv = qt[i];
                        if (qv == qv) q = qv;
                    }
                    ch->rows_seen++;
                    if (!has_cur) {
                        cur_b = ohlcv_bucket_fast(t, base_ts, tf, fdiv);
                        op_ts = cl_ts = t;
                        op_row = cl_row = row0 + i;
                        op_f = hi_f = lo_f = cl_f = p;
                        vol_f = q;
                        cnt = 1;
                        has_cur = 1;
                    } else if (__builtin_expect(((uint64_t)t - (uint64_t)cur_b) < utf, 1)) {
                        if (__builtin_expect(t >= cl_ts, 1)) {
                            cl_ts = t; cl_row = row0 + i; cl_f = p;
                        } else if (key_before(t, row0 + i, op_ts, op_row)) {
                            op_ts = t; op_row = row0 + i; op_f = p;
                        }
                        hi_f = p > hi_f ? p : hi_f;
                        lo_f = p < lo_f ? p : lo_f;
                        vol_f += q;
                        cnt++;
                    } else if (__builtin_expect(t >= cur_b, 1)) {
                        PUSH_F(vol_f);
                        if (rc != AURA_OK) break;
                        cur_b = ohlcv_bucket_fast(t, base_ts, tf, fdiv);
                        op_ts = cl_ts = t;
                        op_row = cl_row = row0 + i;
                        op_f = hi_f = lo_f = cl_f = p;
                        vol_f = q;
                        cnt = 1;
                    } else {
                        OOO_F(q);
                        if (restart_needed) break;
                    }
                }
            }
        }
        if (rmask_owned) free(rmask);
    }

    if (restart_needed) {
        chunk_pages_free(ch);
        use_compact = 0;
        goto restart_full;
    }

    if (rc == AURA_OK && has_cur) {
        if (use_compact) {
            ch->last_meta = (OhlcvEdgeMeta){op_ts, op_row, cl_ts, cl_row};
            if (J->fold_mode == OFOLD_I64)     { PUSH_I(vol_i); }
            else if (J->fold_mode == OFOLD_IF) { PUSH_IF(vol_f); }
            else                               { PUSH_F(vol_f); }
            if (rc == AURA_OK && apg) apg->len = p_idx;
        } else {
            if (J->fold_mode == OFOLD_I64) {
                rc = chunk_ensure_i(ch, m + 1);
                if (rc == AURA_OK)
                    ch->bars_i[m++] = (OhlcvBarI){cur_b, op_ts, op_row, cl_ts, cl_row,
                                                  op_i, hi_i, lo_i, cl_i, cnt, vol_i};
            } else if (J->fold_mode == OFOLD_IF) {
                rc = chunk_ensure_if(ch, m + 1);
                if (rc == AURA_OK)
                    ch->bars_if[m++] = (OhlcvBarIF){cur_b, op_ts, op_row, cl_ts, cl_row,
                                                    op_i, hi_i, lo_i, cl_i, vol_f, cnt};
            } else {
                rc = chunk_ensure_f(ch, m + 1);
                if (rc == AURA_OK)
                    ch->bars_f[m++] = (OhlcvBarF){cur_b, op_ts, op_row, cl_ts, cl_row,
                                                  op_f, hi_f, lo_f, cl_f, vol_f, cnt};
            }
        }
    }
#undef PUSH_I
#undef OOO_I
#undef PUSH_IF
#undef OOO_IF
#undef PUSH_F
#undef OOO_F

    free(ht.slots);
    ht.slots = NULL;

    if (rc == AURA_OK && !use_compact && m > 1) {
        if (J->fold_mode == OFOLD_I64)     ohlcv_heapsort_i(ch->bars_i, m);
        else if (J->fold_mode == OFOLD_IF) ohlcv_heapsort_if(ch->bars_if, m);
        else                               ohlcv_heapsort_f(ch->bars_f, m);
    }

    ch->len = m;
    ch->is_compact = use_compact;
    return rc;
}

static void *ohlcv_fold_worker(void *arg) {
    OhlcvJob *J = (OhlcvJob *)arg;
    WorkerScratch *ws = tls_ws_take();
    AuraColOut *out_cols = (AuraColOut *)calloc(J->f->schema.num_columns, sizeof(AuraColOut));
    if (!ws || !out_cols) {
        free(out_cols);
        if (ws) tls_ws_give(ws);
        int z = 0;
        __atomic_compare_exchange_n(&J->rc, &z, AURA_ERR_NOMEM, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        return NULL;
    }
    OhlcvScratch sc;
    memset(&sc, 0, sizeof sc);
    for (;;) {
        if (__atomic_load_n(&J->rc, __ATOMIC_RELAXED) != 0) break;
        int64_t c = __atomic_fetch_add(&J->next_chunk, 1, __ATOMIC_RELAXED);
        if (c >= J->nchunks) break;
        if (J->force_full && (J->chunks[c].len == 0 || !J->chunks[c].is_compact)) continue;
        if (J->force_full) {
            chunk_pages_free(&J->chunks[c]);
            J->chunks[c].len = 0;
            J->chunks[c].is_compact = 0;
        }
        int rc = ohlcv_fold_chunk(J, (int)c, ws, &sc, out_cols);
        if (rc != AURA_OK) {
            int z = 0;
            __atomic_compare_exchange_n(&J->rc, &z, rc, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            break;
        }
    }
    ohlcv_scratch_free(&sc);
    free(out_cols);
    tls_ws_give(ws);
    return NULL;
}

/* ---- Boundary bar helpers (support merging any combination of compact and full chunks) ------------------ */
static inline int64_t chunk_first_ts(const OhlcvChunk *ch, int fold_mode) {
    if (ch->is_compact) return ((const int64_t *)ch->pages[0].slab)[0];
    if (fold_mode == OFOLD_I64) return ch->bars_i[0].ts;
    if (fold_mode == OFOLD_IF)  return ch->bars_if[0].ts;
    return ch->bars_f[0].ts;
}

static inline int64_t chunk_last_ts(const OhlcvChunk *ch, int fold_mode) {
    if (ch->is_compact) {
        const OhlcvPage *pg = &ch->pages[ch->npages - 1];
        return ((const int64_t *)pg->slab)[pg->len - 1];
    }
    if (fold_mode == OFOLD_I64) return ch->bars_i[ch->len - 1].ts;
    if (fold_mode == OFOLD_IF)  return ch->bars_if[ch->len - 1].ts;
    return ch->bars_f[ch->len - 1].ts;
}

static OhlcvBarI chunk_read_bar_i(const OhlcvChunk *ch, int is_last) {
    if (!ch->is_compact) return is_last ? ch->bars_i[ch->len - 1] : ch->bars_i[0];
    const OhlcvPage *pg = is_last ? &ch->pages[ch->npages - 1] : &ch->pages[0];
    const size_t idx = is_last ? pg->len - 1 : 0;
    const size_t cap = pg->cap;
    const int64_t *sb = (const int64_t *)pg->slab;
    const OhlcvEdgeMeta em = is_last ? ch->last_meta : ch->first_meta;
    i128 vol = pg->vol_hi ? ohlcv_i128_join(sb[5 * cap + idx], pg->vol_hi[idx]) : (i128)sb[5 * cap + idx];
    return (OhlcvBarI){
        sb[0 * cap + idx],
        em.open_ts, em.open_row, em.close_ts, em.close_row,
        sb[1 * cap + idx], sb[2 * cap + idx], sb[3 * cap + idx], sb[4 * cap + idx],
        sb[6 * cap + idx], vol
    };
}

static int chunk_write_last_bar_i(OhlcvChunk *ch, const OhlcvBarI *b) {
    if (!ch->is_compact) {
        ch->bars_i[ch->len - 1] = *b;
        return AURA_OK;
    }
    OhlcvPage *pg = &ch->pages[ch->npages - 1];
    const size_t idx = pg->len - 1;
    const size_t cap = pg->cap;
    int64_t *sb = (int64_t *)pg->slab;
    sb[0 * cap + idx] = b->ts;
    sb[1 * cap + idx] = b->open;
    sb[2 * cap + idx] = b->high;
    sb[3 * cap + idx] = b->low;
    sb[4 * cap + idx] = b->close;
    sb[5 * cap + idx] = ohlcv_i128_lo(b->volume);
    sb[6 * cap + idx] = b->count;
    if (pg->vol_hi || b->volume < (i128)INT64_MIN || b->volume > (i128)INT64_MAX) {
        int rc = page_ensure_vol_hi(pg, pg->len);
        if (rc != AURA_OK) return rc;
        pg->vol_hi[idx] = ohlcv_i128_hi(b->volume);
    }
    ch->last_meta = (OhlcvEdgeMeta){b->open_ts, b->open_row, b->close_ts, b->close_row};
    return AURA_OK;
}

static OhlcvBarIF chunk_read_bar_if(const OhlcvChunk *ch, int is_last) {
    if (!ch->is_compact) return is_last ? ch->bars_if[ch->len - 1] : ch->bars_if[0];
    const OhlcvPage *pg = is_last ? &ch->pages[ch->npages - 1] : &ch->pages[0];
    const size_t idx = is_last ? pg->len - 1 : 0;
    const size_t cap = pg->cap;
    const int64_t *sb = (const int64_t *)pg->slab;
    const double *db = (const double *)pg->slab;
    const OhlcvEdgeMeta em = is_last ? ch->last_meta : ch->first_meta;
    return (OhlcvBarIF){
        sb[0 * cap + idx],
        em.open_ts, em.open_row, em.close_ts, em.close_row,
        sb[1 * cap + idx], sb[2 * cap + idx], sb[3 * cap + idx], sb[4 * cap + idx],
        db[5 * cap + idx], sb[6 * cap + idx]
    };
}

static void chunk_write_last_bar_if(OhlcvChunk *ch, const OhlcvBarIF *b) {
    if (!ch->is_compact) {
        ch->bars_if[ch->len - 1] = *b;
        return;
    }
    OhlcvPage *pg = &ch->pages[ch->npages - 1];
    const size_t idx = pg->len - 1;
    const size_t cap = pg->cap;
    int64_t *sb = (int64_t *)pg->slab;
    double *db = (double *)pg->slab;
    sb[0 * cap + idx] = b->ts;
    sb[1 * cap + idx] = b->open;
    sb[2 * cap + idx] = b->high;
    sb[3 * cap + idx] = b->low;
    sb[4 * cap + idx] = b->close;
    db[5 * cap + idx] = b->volume;
    sb[6 * cap + idx] = b->count;
    ch->last_meta = (OhlcvEdgeMeta){b->open_ts, b->open_row, b->close_ts, b->close_row};
}

static OhlcvBarF chunk_read_bar_f(const OhlcvChunk *ch, int is_last) {
    if (!ch->is_compact) return is_last ? ch->bars_f[ch->len - 1] : ch->bars_f[0];
    const OhlcvPage *pg = is_last ? &ch->pages[ch->npages - 1] : &ch->pages[0];
    const size_t idx = is_last ? pg->len - 1 : 0;
    const size_t cap = pg->cap;
    const int64_t *sb = (const int64_t *)pg->slab;
    const double *db = (const double *)pg->slab;
    const OhlcvEdgeMeta em = is_last ? ch->last_meta : ch->first_meta;
    return (OhlcvBarF){
        sb[0 * cap + idx],
        em.open_ts, em.open_row, em.close_ts, em.close_row,
        db[1 * cap + idx], db[2 * cap + idx], db[3 * cap + idx], db[4 * cap + idx],
        db[5 * cap + idx], sb[6 * cap + idx]
    };
}

static void chunk_write_last_bar_f(OhlcvChunk *ch, const OhlcvBarF *b) {
    if (!ch->is_compact) {
        ch->bars_f[ch->len - 1] = *b;
        return;
    }
    OhlcvPage *pg = &ch->pages[ch->npages - 1];
    const size_t idx = pg->len - 1;
    const size_t cap = pg->cap;
    int64_t *sb = (int64_t *)pg->slab;
    double *db = (double *)pg->slab;
    sb[0 * cap + idx] = b->ts;
    db[1 * cap + idx] = b->open;
    db[2 * cap + idx] = b->high;
    db[3 * cap + idx] = b->low;
    db[4 * cap + idx] = b->close;
    db[5 * cap + idx] = b->volume;
    sb[6 * cap + idx] = b->count;
    ch->last_meta = (OhlcvEdgeMeta){b->open_ts, b->open_row, b->close_ts, b->close_row};
}

/* ---- Parallel emit/scatter into the 7 columnar output arrays -------------------------------------------- */
static void ohlcv_emit_compact_chunk(OhlcvJob *J, const OhlcvChunk *ch) {
    size_t out_pos = ch->dst_off;
    const uint8_t px_sc = J->px_scale <= 18 ? J->px_scale : 0;
    const uint8_t qt_sc = J->qt_scale <= 18 ? J->qt_scale : 0;
    const double qp = P10D[qt_sc];

    for (size_t p = 0; p < ch->npages; p++) {
        const OhlcvPage *pg = &ch->pages[p];
        const size_t start = (p == 0) ? ch->src_start : 0;
        if (start >= pg->len) continue;
        const size_t cnt = pg->len - start;
        const size_t cap = pg->cap;
        const int64_t *sb = (const int64_t *)pg->slab;

        memcpy(J->out_ts + out_pos, sb + 0 * cap + start, cnt * sizeof(int64_t));
        memcpy(J->out_cnt + out_pos, sb + 6 * cap + start, cnt * sizeof(int64_t));

        if (J->fold_mode == OFOLD_I64) {
            if (J->out_is_ticks) {
                memcpy((int64_t *)J->out_o + out_pos, sb + 1 * cap + start, cnt * sizeof(int64_t));
                memcpy((int64_t *)J->out_h + out_pos, sb + 2 * cap + start, cnt * sizeof(int64_t));
                memcpy((int64_t *)J->out_l + out_pos, sb + 3 * cap + start, cnt * sizeof(int64_t));
                memcpy((int64_t *)J->out_c + out_pos, sb + 4 * cap + start, cnt * sizeof(int64_t));
                if (!pg->vol_hi) {
                    memcpy((int64_t *)J->out_v + out_pos, sb + 5 * cap + start, cnt * sizeof(int64_t));
                } else {
                    int64_t *restrict ov = (int64_t *)J->out_v + out_pos;
                    const int64_t *vlo = sb + 5 * cap + start;
                    const int64_t *vhi = pg->vol_hi + start;
                    for (size_t i = 0; i < cnt; i++) {
                        i128 v = ohlcv_i128_join(vlo[i], vhi[i]);
                        if (v < (i128)INT64_MIN || v > (i128)INT64_MAX) {
                            int z = 0;
                            __atomic_compare_exchange_n(&J->rc, &z, AURA_ERR_OVERFLOW, 0,
                                                        __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
                            return;
                        }
                        ov[i] = (int64_t)v;
                    }
                }
            } else {
                ohlcv_ticks_to_f64(sb + 1 * cap + start, (int64_t)cnt, px_sc, (double *)J->out_o + out_pos);
                ohlcv_ticks_to_f64(sb + 2 * cap + start, (int64_t)cnt, px_sc, (double *)J->out_h + out_pos);
                ohlcv_ticks_to_f64(sb + 3 * cap + start, (int64_t)cnt, px_sc, (double *)J->out_l + out_pos);
                ohlcv_ticks_to_f64(sb + 4 * cap + start, (int64_t)cnt, px_sc, (double *)J->out_c + out_pos);
                if (!pg->vol_hi) {
                    ohlcv_ticks_to_f64(sb + 5 * cap + start, (int64_t)cnt, qt_sc, (double *)J->out_v + out_pos);
                } else {
                    double *restrict ov = (double *)J->out_v + out_pos;
                    const int64_t *vlo = sb + 5 * cap + start;
                    const int64_t *vhi = pg->vol_hi + start;
                    if (qt_sc == 0) {
                        for (size_t i = 0; i < cnt; i++) ov[i] = (double)ohlcv_i128_join(vlo[i], vhi[i]);
                    } else {
                        for (size_t i = 0; i < cnt; i++) ov[i] = (double)ohlcv_i128_join(vlo[i], vhi[i]) / qp;
                    }
                }
            }
        } else if (J->fold_mode == OFOLD_IF) {
            const double *db = (const double *)pg->slab;
            ohlcv_ticks_to_f64(sb + 1 * cap + start, (int64_t)cnt, px_sc, (double *)J->out_o + out_pos);
            ohlcv_ticks_to_f64(sb + 2 * cap + start, (int64_t)cnt, px_sc, (double *)J->out_h + out_pos);
            ohlcv_ticks_to_f64(sb + 3 * cap + start, (int64_t)cnt, px_sc, (double *)J->out_l + out_pos);
            ohlcv_ticks_to_f64(sb + 4 * cap + start, (int64_t)cnt, px_sc, (double *)J->out_c + out_pos);
            memcpy((double *)J->out_v + out_pos, db + 5 * cap + start, cnt * sizeof(double));
        } else {
            const double *db = (const double *)pg->slab;
            memcpy((double *)J->out_o + out_pos, db + 1 * cap + start, cnt * sizeof(double));
            memcpy((double *)J->out_h + out_pos, db + 2 * cap + start, cnt * sizeof(double));
            memcpy((double *)J->out_l + out_pos, db + 3 * cap + start, cnt * sizeof(double));
            memcpy((double *)J->out_c + out_pos, db + 4 * cap + start, cnt * sizeof(double));
            memcpy((double *)J->out_v + out_pos, db + 5 * cap + start, cnt * sizeof(double));
        }
        out_pos += cnt;
    }
}

static void ohlcv_scatter_slice_i(OhlcvJob *J, const OhlcvBarI *src, size_t off, size_t len) {
    int64_t *restrict ots = J->out_ts + off;
    int64_t *restrict ocnt = J->out_cnt + off;
    if (J->out_is_ticks) {
        int64_t *restrict oo = (int64_t *)J->out_o + off;
        int64_t *restrict oh = (int64_t *)J->out_h + off;
        int64_t *restrict ol = (int64_t *)J->out_l + off;
        int64_t *restrict oc = (int64_t *)J->out_c + off;
        int64_t *restrict ov = (int64_t *)J->out_v + off;
        for (size_t i = 0; i < len; i++) {
            ots[i] = src[i].ts;
            oo[i]  = src[i].open;
            oh[i]  = src[i].high;
            ol[i]  = src[i].low;
            oc[i]  = src[i].close;
            i128 v = src[i].volume;
            if (v < (i128)INT64_MIN || v > (i128)INT64_MAX) {
                int z = 0;
                __atomic_compare_exchange_n(&J->rc, &z, AURA_ERR_OVERFLOW, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
                return;
            }
            ov[i]   = (int64_t)v;
            ocnt[i] = src[i].count;
        }
    } else {
        double *restrict oo = (double *)J->out_o + off;
        double *restrict oh = (double *)J->out_h + off;
        double *restrict ol = (double *)J->out_l + off;
        double *restrict oc = (double *)J->out_c + off;
        double *restrict ov = (double *)J->out_v + off;
        const uint8_t px_sc = J->px_scale <= 18 ? J->px_scale : 0;
        const uint8_t qt_sc = J->qt_scale <= 18 ? J->qt_scale : 0;
        const double qp = P10D[qt_sc];
        /* Strip-transpose into stack buffers so Markstein FMA vectorizes cleanly even for OOO slices */
        enum { STRIP = 256 };
        int64_t to[STRIP], th[STRIP], tl[STRIP], tc[STRIP], tv[STRIP];
        for (size_t base = 0; base < len; base += STRIP) {
            size_t m = len - base < STRIP ? len - base : STRIP;
            int v_wide = 0;
            for (size_t i = 0; i < m; i++) {
                const OhlcvBarI *b = &src[base + i];
                ots[base + i]  = b->ts;
                ocnt[base + i] = b->count;
                to[i] = b->open;
                th[i] = b->high;
                tl[i] = b->low;
                tc[i] = b->close;
                i128 v = b->volume;
                if (v < (i128)INT64_MIN || v > (i128)INT64_MAX) v_wide = 1;
                tv[i] = (int64_t)v;
            }
            ohlcv_ticks_to_f64(to, (int64_t)m, px_sc, oo + base);
            ohlcv_ticks_to_f64(th, (int64_t)m, px_sc, oh + base);
            ohlcv_ticks_to_f64(tl, (int64_t)m, px_sc, ol + base);
            ohlcv_ticks_to_f64(tc, (int64_t)m, px_sc, oc + base);
            if (!v_wide) {
                ohlcv_ticks_to_f64(tv, (int64_t)m, qt_sc, ov + base);
            } else if (qt_sc == 0) {
                for (size_t i = 0; i < m; i++) ov[base + i] = (double)src[base + i].volume;
            } else {
                for (size_t i = 0; i < m; i++) ov[base + i] = (double)src[base + i].volume / qp;
            }
        }
    }
}

static void ohlcv_scatter_slice_if(OhlcvJob *J, const OhlcvBarIF *src, size_t off, size_t len) {
    int64_t *restrict ots  = J->out_ts + off;
    double  *restrict oo   = (double *)J->out_o + off;
    double  *restrict oh   = (double *)J->out_h + off;
    double  *restrict ol   = (double *)J->out_l + off;
    double  *restrict oc   = (double *)J->out_c + off;
    double  *restrict ov   = (double *)J->out_v + off;
    int64_t *restrict ocnt = J->out_cnt + off;
    const uint8_t px_sc = J->px_scale <= 18 ? J->px_scale : 0;
    enum { STRIP = 256 };
    int64_t to[STRIP], th[STRIP], tl[STRIP], tc[STRIP];
    for (size_t base = 0; base < len; base += STRIP) {
        size_t m = len - base < STRIP ? len - base : STRIP;
        for (size_t i = 0; i < m; i++) {
            const OhlcvBarIF *b = &src[base + i];
            ots[base + i]  = b->ts;
            ov[base + i]   = b->volume;
            ocnt[base + i] = b->count;
            to[i] = b->open;
            th[i] = b->high;
            tl[i] = b->low;
            tc[i] = b->close;
        }
        ohlcv_ticks_to_f64(to, (int64_t)m, px_sc, oo + base);
        ohlcv_ticks_to_f64(th, (int64_t)m, px_sc, oh + base);
        ohlcv_ticks_to_f64(tl, (int64_t)m, px_sc, ol + base);
        ohlcv_ticks_to_f64(tc, (int64_t)m, px_sc, oc + base);
    }
}

static void ohlcv_scatter_slice_f(OhlcvJob *J, const OhlcvBarF *src, size_t off, size_t len) {
    int64_t *restrict ots  = J->out_ts + off;
    double  *restrict oo   = (double *)J->out_o + off;
    double  *restrict oh   = (double *)J->out_h + off;
    double  *restrict ol   = (double *)J->out_l + off;
    double  *restrict oc   = (double *)J->out_c + off;
    double  *restrict ov   = (double *)J->out_v + off;
    int64_t *restrict ocnt = J->out_cnt + off;
    for (size_t i = 0; i < len; i++) {
        ots[i]  = src[i].ts;
        oo[i]   = src[i].open;
        oh[i]   = src[i].high;
        ol[i]   = src[i].low;
        oc[i]   = src[i].close;
        ov[i]   = src[i].volume;
        ocnt[i] = src[i].count;
    }
}

static void *ohlcv_scatter_worker(void *arg) {
    OhlcvJob *J = (OhlcvJob *)arg;
    for (;;) {
        if (__atomic_load_n(&J->rc, __ATOMIC_RELAXED) != 0) break;
        int64_t c = __atomic_fetch_add(&J->next_chunk, 1, __ATOMIC_RELAXED);
        if (c >= J->nchunks) break;
        const OhlcvChunk *ch = &J->chunks[c];
        if (ch->copy_len == 0) continue;
        if (ch->is_compact)                 ohlcv_emit_compact_chunk(J, ch);
        else if (J->fold_mode == OFOLD_I64) ohlcv_scatter_slice_i(J, ch->bars_i + ch->src_start, ch->dst_off, ch->copy_len);
        else if (J->fold_mode == OFOLD_IF)  ohlcv_scatter_slice_if(J, ch->bars_if + ch->src_start, ch->dst_off, ch->copy_len);
        else                                ohlcv_scatter_slice_f(J, ch->bars_f + ch->src_start, ch->dst_off, ch->copy_len);
    }
    return NULL;
}

/* ---- Deterministic 2-pass stack T-way min-heap merge (zero 2x copy / global sort in !ordered) ----------- */
typedef struct {
    int64_t ts;
    int     c;
} OhlcvHeapNode;

static inline int ohlcv_heap_less(OhlcvHeapNode a, OhlcvHeapNode b) {
    return a.ts < b.ts || (a.ts == b.ts && a.c < b.c);
}

static inline void ohlcv_heap_sift_down(OhlcvHeapNode *h, int n, int i) {
    OhlcvHeapNode v = h[i];
    for (;;) {
        int l = i * 2 + 1;
        if (l >= n) break;
        int r = l + 1;
        int s = (r < n && ohlcv_heap_less(h[r], h[l])) ? r : l;
        if (!ohlcv_heap_less(h[s], v)) break;
        h[i] = h[s];
        i = s;
    }
    h[i] = v;
}

static inline int64_t ohlcv_chunk_bar_ts(const OhlcvChunk *ch, size_t idx, int fold_mode) {
    if (fold_mode == OFOLD_I64) return ch->bars_i[idx].ts;
    if (fold_mode == OFOLD_IF)  return ch->bars_if[idx].ts;
    return ch->bars_f[idx].ts;
}

static size_t ohlcv_heap_count_unique(const OhlcvChunk *chunks, int nchunks, int fold_mode) {
    OhlcvHeapNode heap[256];
    size_t pos[256];
    int hn = 0;
    for (int c = 0; c < nchunks; c++) {
        if (chunks[c].len > 0) {
            pos[c] = 0;
            heap[hn++] = (OhlcvHeapNode){ohlcv_chunk_bar_ts(&chunks[c], 0, fold_mode), c};
        }
    }
    for (int i = hn / 2 - 1; i >= 0; i--) ohlcv_heap_sift_down(heap, hn, i);
    size_t unique = 0;
    int64_t last_ts = 0;
    int have = 0;
    while (hn > 0) {
        OhlcvHeapNode top = heap[0];
        if (!have || top.ts != last_ts) {
            unique++;
            last_ts = top.ts;
            have = 1;
        }
        int c = top.c;
        size_t nx = ++pos[c];
        if (nx < chunks[c].len) {
            heap[0] = (OhlcvHeapNode){ohlcv_chunk_bar_ts(&chunks[c], nx, fold_mode), c};
            ohlcv_heap_sift_down(heap, hn, 0);
        } else {
            hn--;
            if (hn > 0) {
                heap[0] = heap[hn];
                ohlcv_heap_sift_down(heap, hn, 0);
            }
        }
    }
    return unique;
}

typedef struct {
    AuraOhlcv pub;
    void     *slab;
} OhlcvOwned;

void aura_ohlcv_free(AuraOhlcv *r) {
    if (!r) return;
    OhlcvOwned *ow = (OhlcvOwned *)r;
    aura_aligned_free(ow->slab);
    free(ow);
}

static int ohlcv_alloc_arrays(OhlcvOwned *ow, size_t nbars) {
    if (nbars == 0) return AURA_OK;
    if (nbars > (SIZE_MAX - 512) / (7 * 8)) return AURA_ERR_NOMEM;
    size_t col_bytes = ((nbars * 8 + 63) / 64) * 64;
    uint8_t *slab = (uint8_t *)aura_aligned_alloc(64, col_bytes * 7);
    if (!slab) return AURA_ERR_NOMEM;
    ow->slab = slab;
    ow->pub.ts     = (int64_t *)(slab + col_bytes * 0);
    ow->pub.open   = (void    *)(slab + col_bytes * 1);
    ow->pub.high   = (void    *)(slab + col_bytes * 2);
    ow->pub.low    = (void    *)(slab + col_bytes * 3);
    ow->pub.close  = (void    *)(slab + col_bytes * 4);
    ow->pub.volume = (void    *)(slab + col_bytes * 5);
    ow->pub.count  = (int64_t *)(slab + col_bytes * 6);
    return AURA_OK;
}

static int ohlcv_logical_is_int_like(uint8_t t) {
    switch (t) {
    case AURA_T_INT8: case AURA_T_INT16: case AURA_T_INT32: case AURA_T_INT64:
    case AURA_T_UINT8: case AURA_T_UINT16: case AURA_T_UINT32: case AURA_T_UINT64:
    case AURA_T_DATE32: case AURA_T_DATE64: case AURA_T_TIME32: case AURA_T_TIME64:
    case AURA_T_TIMESTAMP: case AURA_T_DURATION:
        return 1;
    default:
        return 0;
    }
}

/* Compile RowFilter predicates into single-decode inline form when every predicate is over a stored parent-axis
   STR/BOOL/int column; also detects O(1) unsatisfiable predicates (*empty_out = 1) and drops constant-dict
   100%-matching predicates. */
static void ohlcv_plan_inline_flt(const AuraFile *f, const RowFilter *flt, OhlcvJob *J, int *empty_out) {
    *empty_out = 0;
    J->inline_flt = 0;
    J->nfltc = 0;
    J->nfltp = 0;
    if (!flt || flt->np == 0) {
        J->inline_flt = 1;
        return;
    }
    const AuraSchema *s = &f->schema;
    /* 1. O(1) unsatisfiable predicate short-circuit */
    for (uint32_t k = 0; k < flt->np; k++) {
        const FPred *P = &flt->p[k];
        if (P->want_null) continue;
        if (P->cmp == FV_BYTES && P->lut && P->nmatch == 0) { *empty_out = 1; return; }
        if ((P->cmp == FV_I64 || P->cmp == FV_U64) && P->n == 0) { *empty_out = 1; return; }
        if (P->cmp == FV_BOOL && !P->want_true && !P->want_false) { *empty_out = 1; return; }
    }
    if (flt->np > OHLCV_MAX_INLINE_FLT) return;

    for (uint32_t k = 0; k < flt->np; k++) {
        const FPred *P = &flt->p[k];
        if (P->col >= s->num_columns) { J->nfltc = J->nfltp = 0; return; }
        const AuraColumn *c = &s->columns[P->col];
        if (c->axis != 0 || c->text_form || (c->column_flags & AURA_COL_EXCEPTIONS) || col_has_places(c)) {
            J->nfltc = J->nfltp = 0;
            return;
        }
        int ok = 0;
        if (c->phys_kind == AURA_KIND_STR && P->cmp == FV_BYTES && P->lut != NULL) ok = 1;
        else if (c->phys_kind == AURA_KIND_BOOL && P->cmp == FV_BOOL) ok = 1;
        else if (c->phys_kind == AURA_KIND_INT64 && c->scale == 0 &&
                 (P->cmp == FV_I64 || P->cmp == FV_U64) && ohlcv_logical_is_int_like(c->logical.type)) ok = 1;
        if (!ok) { J->nfltc = J->nfltp = 0; return; }

        /* Drop 100%-matching constant-dictionary predicate (single entry, non-nullable) */
        if (c->phys_kind == AURA_KIND_STR && !(c->column_flags & AURA_COL_NULLABLE) &&
            P->nlut == 1 && P->nmatch == 1)
            continue;

        /* Check reuse against ts/px/qt */
        int8_t reuse = -1;
        if (P->col == J->col_ts) reuse = 0;
        else if (P->col == J->col_px) {
            if (J->fold_mode == OFOLD_F64) { J->nfltc = J->nfltp = 0; return; }
            reuse = 1;
        } else if (J->has_qty && P->col == J->col_qt) {
            if (J->fold_mode != OFOLD_I64) { J->nfltc = J->nfltp = 0; return; }
            reuse = J->px_eq_qt ? 1 : 2;
        }

        int ucol = -1;
        for (int u = 0; u < J->nfltc; u++) {
            if (J->fltc[u].col == P->col) { ucol = u; break; }
        }
        if (ucol < 0) {
            ucol = J->nfltc++;
            J->fltc[ucol].col = P->col;
            J->fltc[ucol].reuse = reuse;
            J->fltc[ucol].phys_kind = c->phys_kind;
            J->fltc[ucol].nullable = (c->column_flags & AURA_COL_NULLABLE) != 0;
        }
        OhlcvFltPred *op = &J->fltp[J->nfltp++];
        op->fp = P;
        op->ucol = ucol;
        op->single_str = (c->phys_kind == AURA_KIND_STR && P->nmatch == 1 && !P->want_null && P->match_ids != NULL);
        op->single_id = op->single_str ? (int32_t)P->match_ids[0] : 0;
    }
    J->inline_flt = 1;
}

int aura_ohlcv(const AuraFile *f, const AuraOhlcvOptions *opt, AuraOhlcv **out) {
    if (!out) return AURA_ERR_ARGS;
    *out = NULL;
    g_last_error[0] = 0;
    if (!f || !opt) return terr(AURA_ERR_ARGS, "ohlcv: null file or options");
    if (!opt->price_column || !opt->price_column[0])
        return terr(AURA_ERR_ARGS, "ohlcv: price_column is required");
    if (opt->nwhere && !opt->where)
        return terr(AURA_ERR_ARGS, "ohlcv: nwhere without where");

    const AuraSchema *s = &f->schema;

    /* 1. Resolve time column and its unit */
    uint32_t col_ts = 0;
    int is_default_ts = 0;
    if (!opt->ts_column || !opt->ts_column[0]) {
        if (s->ts_column < 0 || (uint32_t)s->ts_column >= s->num_columns)
            return terr(AURA_ERR_SCHEMA, "ohlcv: file has no indexed time column; specify ts_column");
        col_ts = (uint32_t)s->ts_column;
        is_default_ts = 1;
    } else {
        int rc = ohlcv_find_col(s, opt->ts_column, &col_ts);
        if (rc != AURA_OK) return rc;
        is_default_ts = (s->ts_column >= 0 && col_ts == (uint32_t)s->ts_column);
    }

    const AuraColumn *tsc = &s->columns[col_ts];
    if (tsc->axis != 0)
        return terr(AURA_ERR_SCHEMA, "ohlcv: time column '%s' must be on parent axis", tsc->name);
    if (tsc->phys_kind != AURA_KIND_INT64 || tsc->text_form || (tsc->column_flags & AURA_COL_EXCEPTIONS) ||
        tsc->logical.type == AURA_T_FLOAT16 || tsc->logical.type == AURA_T_FLOAT32 ||
        tsc->logical.type == AURA_T_DECIMAL)
        return terr(AURA_ERR_TYPE, "ohlcv: time column '%s' must be an integer, date or timestamp column", tsc->name);

    int unit = AURA_UNIT_MS;
    if (is_default_ts) {
        TsInfo ti = ts_info(f);
        int rc = ts_unit(f, &ti, &unit);
        if (rc != AURA_OK) return rc;
    } else {
        const AuraLogical *lg = &tsc->logical;
        if (lg->type == AURA_T_TIMESTAMP || lg->type == AURA_T_TIME32 ||
            lg->type == AURA_T_TIME64 || lg->type == AURA_T_DURATION) unit = lg->unit;
        else if (lg->type == AURA_T_DATE64) unit = AURA_UNIT_MS;
        else if (lg->type == AURA_T_DATE32) unit = AURA_UNIT_DAY_;
        else {
            /* Guess unit from first non-null value if plain integer column */
            unit = AURA_UNIT_MS;
            if (f->nblocks > 0 && f->blocks[0].parent_rows > 0) {
                AuraMask tm; memset(&tm, 0, sizeof tm); mask_set(&tm, col_ts);
                int64_t n0 = f->blocks[0].parent_rows;
                int64_t *buf = (int64_t *)malloc((size_t)n0 * sizeof(int64_t));
                uint8_t *nul = (tsc->column_flags & AURA_COL_NULLABLE) ? (uint8_t *)malloc((size_t)n0) : NULL;
                AuraColOut *oc = (AuraColOut *)calloc(s->num_columns, sizeof(AuraColOut));
                if (buf && oc && (!(tsc->column_flags & AURA_COL_NULLABLE) || nul)) {
                    oc[col_ts].data = buf; oc[col_ts].nulls = nul;
                    if (aura_file_read_blocks(f, 0, 1, &tm, oc, NULL, 1, opt->verify_crc) == AURA_OK) {
                        for (int64_t i = 0; i < n0; i++) {
                            if (nul && nul[i]) continue;
                            double a = fabs((double)buf[i]);
                            unit = a < 1e11 ? AURA_UNIT_S : a < 1e14 ? AURA_UNIT_MS : a < 1e17 ? AURA_UNIT_US : AURA_UNIT_NS;
                            break;
                        }
                    }
                }
                free(buf); free(nul); free(oc);
            }
        }
    }

    /* 2. Resolve interval */
    int64_t tf = 0;
    if (opt->interval_text && opt->interval_text[0]) {
        int rc = ohlcv_parse_interval(opt->interval_text, unit, &tf);
        if (rc != AURA_OK) return rc;
    } else {
        if (opt->interval <= 0 || opt->interval > INT64_MAX / 2)
            return terr(AURA_ERR_ARGS, "ohlcv: interval must be positive (got %lld)", (long long)opt->interval);
        tf = opt->interval;
    }

    /* 3. Resolve price & optional qty columns */
    uint32_t col_px = 0, col_qt = 0;
    int rc = ohlcv_find_col(s, opt->price_column, &col_px);
    if (rc != AURA_OK) return rc;
    int px_kind = 0, px_tick = 0;
    uint8_t px_scale = 0;
    rc = ohlcv_classify_numeric(&s->columns[col_px], "price", &px_kind, &px_scale, &px_tick);
    if (rc != AURA_OK) return rc;

    int has_qty = (opt->qty_column != NULL && opt->qty_column[0] != '\0');
    int qt_kind = OCOL_I64, qt_tick = 1;
    uint8_t qt_scale = 0;
    if (has_qty) {
        rc = ohlcv_find_col(s, opt->qty_column, &col_qt);
        if (rc != AURA_OK) return rc;
        rc = ohlcv_classify_numeric(&s->columns[col_qt], "qty", &qt_kind, &qt_scale, &qt_tick);
        if (rc != AURA_OK) return rc;
    }
    int px_eq_qt = has_qty && (col_px == col_qt);
    if (col_ts == col_px || (has_qty && col_ts == col_qt))
        return terr(AURA_ERR_ARGS, "ohlcv: ts_column cannot be the same as price_column or qty_column");

    const int fold_mode = (px_tick && qt_tick) ? OFOLD_I64 : (px_tick ? OFOLD_IF : OFOLD_F64);
    const int out_is_ticks = ((opt->out_flags & AURA_OUT_TICKS) != 0) && (fold_mode == OFOLD_I64);

    /* 4. Resolve time window & optional row filter */
    Window W;
    memset(&W, 0, sizeof W);
    int64_t b0 = 0, b1 = f->nblocks;
    int has_win = 0;
    int64_t win_lo = INT64_MIN, win_hi = INT64_MAX;
    int empty_win = 0;
    if ((opt->start && opt->start->kind != AURA_V_NONE) || (opt->end && opt->end->kind != AURA_V_NONE)) {
        if (!is_default_ts)
            return terr(AURA_ERR_ARGS, "ohlcv: start/end window requires the file's indexed time column");
        rc = window_open(f, opt->start, opt->end, &W, &b0, &b1);
        if (rc != AURA_OK) return rc;
        has_win = W.active;
        empty_win = W.empty;
        if (W.t.order == AURA_ORDER_UINT64) {
            if (W.lo.set && W.lo.i > (i128)INT64_MAX) empty_win = 1;
            win_lo = W.lo.set ? (int64_t)W.lo.i : 0;
            win_hi = (W.hi.set && W.hi.i <= (i128)INT64_MAX) ? (int64_t)W.hi.i : INT64_MAX;
        } else {
            win_lo = W.ilo;
            win_hi = W.ihi;
        }
    }

    RowFilter *flt = NULL;
    if (opt->nwhere > 0) {
        AuraReadOptions ro;
        memset(&ro, 0, sizeof ro);
        ro.where = opt->where;
        ro.nwhere = opt->nwhere;
        ro.nthreads = 1;
        ro.verify_crc = opt->verify_crc;
        rc = filter_open(f, &ro, &flt);
        if (rc != AURA_OK) return rc;
        filter_set_nthreads(flt, 1);
        if (flt->np == 0) { filter_free(flt); flt = NULL; }
    }

    OhlcvJob J;
    memset(&J, 0, sizeof J);
    J.col_ts   = col_ts;
    J.col_px   = col_px;
    J.col_qt   = col_qt;
    J.has_qty   = has_qty;
    J.px_eq_qt  = px_eq_qt;
    J.fold_mode = fold_mode;
    if (flt) {
        int flt_empty = 0;
        ohlcv_plan_inline_flt(f, flt, &J, &flt_empty);
        if (flt_empty) empty_win = 1;
    }

    /* 5. Collect surviving blocks using block directory time ranges & Format 1.2 key_stats */
    int64_t *blks = NULL;
    uint8_t *inter = NULL;
    int64_t nb = 0;
    int64_t min_ts = INT64_MAX;

    if (!empty_win && b1 > b0) {
        blks = (int64_t *)malloc((size_t)(b1 - b0) * sizeof(int64_t));
        inter = (uint8_t *)malloc((size_t)(b1 - b0));
        if (!blks || !inter) { free(blks); free(inter); filter_free(flt); return AURA_ERR_NOMEM; }

        for (int64_t b = b0; b < b1; b++) {
            if (f->blocks[b].parent_rows <= 0) continue;
            if (has_win) {
                int meets = window_meets(f, &W, b);
                if (meets < 0) { free(blks); free(inter); filter_free(flt); return meets; }
                if (!meets) continue;
            }
            if (flt && !filter_block_may_match(flt, b)) continue;

            uint8_t is_int = 1;
            if (has_win) {
                int64_t mn = 0, mx = 0;
                int br = block_range(f, &W.t, b, &mn, &mx);
                if (br < 0) { free(blks); free(inter); filter_free(flt); return br; }
                is_int = (br > 0 && mn >= win_lo && mx <= win_hi) ? 1 : 0;
                if (br > 0 && mn < min_ts) min_ts = mn;
            } else if (is_default_ts && f->blocks[b].min_ts <= f->blocks[b].max_ts) {
                if (f->blocks[b].min_ts < min_ts) min_ts = f->blocks[b].min_ts;
            }
            inter[nb] = is_int;
            blks[nb++] = b;
        }
    }

    OhlcvOwned *ow = (OhlcvOwned *)calloc(1, sizeof(OhlcvOwned));
    if (!ow) { free(blks); free(inter); filter_free(flt); return AURA_ERR_NOMEM; }
    ow->pub.interval    = tf;
    ow->pub.time_unit   = (uint8_t)unit;
    ow->pub.ts_type     = tsc->logical;
    ow->pub.is_ticks    = (uint8_t)out_is_ticks;
    ow->pub.price_scale = out_is_ticks ? px_scale : 0;
    ow->pub.qty_scale   = (out_is_ticks && has_qty) ? qt_scale : 0;

    if (nb == 0) {
        free(blks); free(inter); filter_free(flt);
        *out = &ow->pub;
        return AURA_OK;
    }

    /* 6. Choose worker count & chunk count */
    int32_t nt = opt->nthreads > 0 ? opt->nthreads : aura_cpu_count();
    if (nt < 1) nt = 1;
    if (nt > 64) nt = 64;
    if (opt->nthreads <= 0 && nb >= 4) {
        /* Auto mode: give each worker >= 2 blocks so SMT threads don't thrash on tiny files */
        int64_t cap_w = nb / 2;
        if (cap_w < 1) cap_w = 1;
        if ((int64_t)nt > cap_w) nt = (int32_t)cap_w;
    }
    if ((int64_t)nt > nb) nt = (int32_t)nb;

    AuraMask want_mask, exec_mask;
    memset(&want_mask, 0, sizeof want_mask);
    mask_set(&want_mask, col_ts);
    mask_set(&want_mask, col_px);
    if (has_qty) mask_set(&want_mask, col_qt);
    if (J.inline_flt) {
        for (int u = 0; u < J.nfltc; u++) mask_set(&want_mask, J.fltc[u].col);
    }
    aura_file_deps_mask(f, &want_mask, &exec_mask);

    int32_t nchunks = nt;
    if (nt > 1 && nb > nt && (flt != NULL || (nb % nt) != 0 || nb > (int64_t)nt * 8)) {
        int64_t want_c = (int64_t)nt * 4;
        if (want_c > nb) want_c = nb;
        if (want_c > 256) want_c = 256;
        nchunks = (int32_t)want_c;
    }

    OhlcvChunk *chunks = (OhlcvChunk *)calloc((size_t)nchunks, sizeof(OhlcvChunk));
    if (!chunks) { free(blks); free(inter); filter_free(flt); free(ow); return AURA_ERR_NOMEM; }

    int64_t base_ts = (min_ts < INT64_MAX) ? ohlcv_floor_bucket(min_ts, tf) : 0;

    J.f            = f;
    J.want_mask    = want_mask;
    J.exec_mask    = exec_mask;
    J.px_kind      = px_kind;
    J.qt_kind      = qt_kind;
    J.px_scale     = px_scale;
    J.qt_scale     = qt_scale;
    J.out_is_ticks = out_is_ticks;
    J.verify_crc   = opt->verify_crc;
    J.force_full   = 0;
    J.tf           = tf;
    J.base_ts      = base_ts;
    J.fdiv         = ohlcv_fastdiv_init((uint64_t)tf);
    J.has_window   = has_win;
    J.win_lo       = win_lo;
    J.win_hi       = win_hi;
    J.flt          = flt;
    J.blocks       = blks;
    J.is_interior  = inter;
    J.nblocks      = nb;
    J.nchunks      = nchunks;
    J.chunks       = chunks;

    /* 7. Phase 0: Parallel decode + fold across work-stolen contiguous block chunks */
    if (nt == 1) ohlcv_fold_worker(&J);
    else         run_pool_job(ohlcv_fold_worker, &J, nchunks, nt);
    rc = J.rc;

    if (rc == AURA_OK) {
        /* Check if chunks are monotonically ordered (99.999% fast path) vs globally overlapping */
        int ordered = 1;
        int64_t prev_last_ts = INT64_MIN;
        int have_prev = 0;
        int64_t total_rows = 0;
        size_t sum_bars = 0;
        int any_compact = 0;
        for (int c = 0; c < nchunks; c++) {
            total_rows += chunks[c].rows_seen;
            sum_bars += chunks[c].len;
            if (chunks[c].len == 0) continue;
            if (chunks[c].is_compact) any_compact = 1;
            int64_t first_ts = chunk_first_ts(&chunks[c], fold_mode);
            int64_t last_ts  = chunk_last_ts(&chunks[c], fold_mode);
            if (have_prev && first_ts < prev_last_ts) ordered = 0;
            prev_last_ts = last_ts;
            have_prev = 1;
        }
        ow->pub.rows_scanned = total_rows;

        if (sum_bars == 0) {
            /* 0 valid rows after filtering/nulls */
        } else if (ordered) {
            /* Fast O(T) boundary merge + parallel columnar emit */
            size_t total_bars = 0;
            int prev_c = -1;
            for (int c = 0; c < nchunks && rc == AURA_OK; c++) {
                OhlcvChunk *ch = &chunks[c];
                ch->src_start = 0;
                if (ch->len == 0) { ch->dst_off = total_bars; ch->copy_len = 0; continue; }
                if (prev_c >= 0) {
                    OhlcvChunk *pch = &chunks[prev_c];
                    if (chunk_first_ts(ch, fold_mode) == chunk_last_ts(pch, fold_mode)) {
                        if (fold_mode == OFOLD_I64) {
                            OhlcvBarI pb = chunk_read_bar_i(pch, 1);
                            OhlcvBarI cb = chunk_read_bar_i(ch, 0);
                            merge_bar_i(&pb, &cb);
                            rc = chunk_write_last_bar_i(pch, &pb);
                            ch->src_start = 1;
                        } else if (fold_mode == OFOLD_IF) {
                            OhlcvBarIF pb = chunk_read_bar_if(pch, 1);
                            OhlcvBarIF cb = chunk_read_bar_if(ch, 0);
                            merge_bar_if(&pb, &cb);
                            chunk_write_last_bar_if(pch, &pb);
                            ch->src_start = 1;
                        } else {
                            OhlcvBarF pb = chunk_read_bar_f(pch, 1);
                            OhlcvBarF cb = chunk_read_bar_f(ch, 0);
                            merge_bar_f(&pb, &cb);
                            chunk_write_last_bar_f(pch, &pb);
                            ch->src_start = 1;
                        }
                    }
                }
                ch->dst_off = total_bars;
                ch->copy_len = ch->len - ch->src_start;
                total_bars += ch->copy_len;
                if (ch->copy_len > 0) prev_c = c;
            }

            if (rc == AURA_OK) rc = ohlcv_alloc_arrays(ow, total_bars);
            if (rc == AURA_OK) {
                ow->pub.bars = (int64_t)total_bars;
                J.out_ts  = ow->pub.ts;
                J.out_o   = ow->pub.open;
                J.out_h   = ow->pub.high;
                J.out_l   = ow->pub.low;
                J.out_c   = ow->pub.close;
                J.out_v   = ow->pub.volume;
                J.out_cnt = ow->pub.count;
                J.next_chunk = 0;
                J.rc = AURA_OK;
                if (nt > 1 && total_bars >= 8192) run_pool_job(ohlcv_scatter_worker, &J, nchunks, nt);
                else                              ohlcv_scatter_worker(&J);
                rc = J.rc;
            }
        } else {
            /* Globally overlapping chunks: if any chunk stayed compact, re-fold it with full open/close metadata
               so exact (ts, row_idx) tie-breaking holds for interior overlapping bars too. */
            if (any_compact) {
                J.force_full = 1;
                J.next_chunk = 0;
                J.rc = AURA_OK;
                if (nt == 1) ohlcv_fold_worker(&J);
                else         run_pool_job(ohlcv_fold_worker, &J, nchunks, nt);
                rc = J.rc;
            }
            if (rc == AURA_OK) {
                /* Deterministic 2-pass stack T-way min-heap merge straight into the single output slab. */
                size_t total_bars = ohlcv_heap_count_unique(chunks, nchunks, fold_mode);
                rc = ohlcv_alloc_arrays(ow, total_bars);
                if (rc == AURA_OK && total_bars > 0) {
                    ow->pub.bars = (int64_t)total_bars;
                    J.out_ts  = ow->pub.ts;
                    J.out_o   = ow->pub.open;
                    J.out_h   = ow->pub.high;
                    J.out_l   = ow->pub.low;
                    J.out_c   = ow->pub.close;
                    J.out_v   = ow->pub.volume;
                    J.out_cnt = ow->pub.count;
                    J.rc      = AURA_OK;

                    OhlcvHeapNode heap[256];
                    size_t pos[256];
                    int hn = 0;
                    for (int c = 0; c < nchunks; c++) {
                        if (chunks[c].len > 0) {
                            pos[c] = 0;
                            heap[hn++] = (OhlcvHeapNode){ohlcv_chunk_bar_ts(&chunks[c], 0, fold_mode), c};
                        }
                    }
                    for (int i = hn / 2 - 1; i >= 0; i--) ohlcv_heap_sift_down(heap, hn, i);

                    enum { MERGE_STRIP = 256 };
                    size_t out_off = 0, sn = 0;
                    if (fold_mode == OFOLD_I64) {
                        OhlcvBarI sbuf[MERGE_STRIP];
                        while (hn > 0 && rc == AURA_OK) {
                            OhlcvHeapNode top = heap[0];
                            OhlcvBarI acc = chunks[top.c].bars_i[pos[top.c]];
                            for (;;) {
                                int c = top.c;
                                size_t nx = ++pos[c];
                                if (nx < chunks[c].len) {
                                    heap[0] = (OhlcvHeapNode){chunks[c].bars_i[nx].ts, c};
                                    ohlcv_heap_sift_down(heap, hn, 0);
                                } else {
                                    hn--;
                                    if (hn > 0) {
                                        heap[0] = heap[hn];
                                        ohlcv_heap_sift_down(heap, hn, 0);
                                    }
                                }
                                if (hn == 0 || heap[0].ts != acc.ts) break;
                                top = heap[0];
                                merge_bar_i(&acc, &chunks[top.c].bars_i[pos[top.c]]);
                            }
                            sbuf[sn++] = acc;
                            if (sn == MERGE_STRIP) {
                                ohlcv_scatter_slice_i(&J, sbuf, out_off, sn);
                                rc = J.rc;
                                out_off += sn;
                                sn = 0;
                            }
                        }
                        if (rc == AURA_OK && sn > 0) {
                            ohlcv_scatter_slice_i(&J, sbuf, out_off, sn);
                            rc = J.rc;
                        }
                    } else if (fold_mode == OFOLD_IF) {
                        OhlcvBarIF sbuf[MERGE_STRIP];
                        while (hn > 0) {
                            OhlcvHeapNode top = heap[0];
                            OhlcvBarIF acc = chunks[top.c].bars_if[pos[top.c]];
                            for (;;) {
                                int c = top.c;
                                size_t nx = ++pos[c];
                                if (nx < chunks[c].len) {
                                    heap[0] = (OhlcvHeapNode){chunks[c].bars_if[nx].ts, c};
                                    ohlcv_heap_sift_down(heap, hn, 0);
                                } else {
                                    hn--;
                                    if (hn > 0) {
                                        heap[0] = heap[hn];
                                        ohlcv_heap_sift_down(heap, hn, 0);
                                    }
                                }
                                if (hn == 0 || heap[0].ts != acc.ts) break;
                                top = heap[0];
                                merge_bar_if(&acc, &chunks[top.c].bars_if[pos[top.c]]);
                            }
                            sbuf[sn++] = acc;
                            if (sn == MERGE_STRIP) {
                                ohlcv_scatter_slice_if(&J, sbuf, out_off, sn);
                                out_off += sn;
                                sn = 0;
                            }
                        }
                        if (sn > 0) ohlcv_scatter_slice_if(&J, sbuf, out_off, sn);
                    } else {
                        OhlcvBarF sbuf[MERGE_STRIP];
                        while (hn > 0) {
                            OhlcvHeapNode top = heap[0];
                            OhlcvBarF acc = chunks[top.c].bars_f[pos[top.c]];
                            for (;;) {
                                int c = top.c;
                                size_t nx = ++pos[c];
                                if (nx < chunks[c].len) {
                                    heap[0] = (OhlcvHeapNode){chunks[c].bars_f[nx].ts, c};
                                    ohlcv_heap_sift_down(heap, hn, 0);
                                } else {
                                    hn--;
                                    if (hn > 0) {
                                        heap[0] = heap[hn];
                                        ohlcv_heap_sift_down(heap, hn, 0);
                                    }
                                }
                                if (hn == 0 || heap[0].ts != acc.ts) break;
                                top = heap[0];
                                merge_bar_f(&acc, &chunks[top.c].bars_f[pos[top.c]]);
                            }
                            sbuf[sn++] = acc;
                            if (sn == MERGE_STRIP) {
                                ohlcv_scatter_slice_f(&J, sbuf, out_off, sn);
                                out_off += sn;
                                sn = 0;
                            }
                        }
                        if (sn > 0) ohlcv_scatter_slice_f(&J, sbuf, out_off, sn);
                    }
                }
            }
        }
    }

    for (int c = 0; c < nchunks; c++) {
        chunk_pages_free(&chunks[c]);
        free(chunks[c].bars_i);
        free(chunks[c].bars_if);
        free(chunks[c].bars_f);
    }
    free(chunks);
    free(blks);
    free(inter);
    filter_free(flt);

    if (rc != AURA_OK) {
        aura_ohlcv_free(&ow->pub);
        return rc;
    }
    *out = &ow->pub;
    return AURA_OK;
}
