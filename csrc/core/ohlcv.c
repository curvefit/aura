/* ohlcv.c: parallel OHLCV bar synthesis over flat/parent-axis trade files (aura_ohlcv, aura_ohlcv_free).
   Decodes only (ts, price[, qty]) plus any predictor dependencies and optional `where` filter columns, skips
   blocks outside [start, end] or excluded by Format 1.2 key_stats, folds contiguous block ranges per worker
   thread on Aura's persistent pool using a register-resident zero-division hot loop, and scatters the stitched
   bars into columnar output arrays in parallel.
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
        if (scale == 0) {
            for (int64_t i = 0; i < n; i++) dst[i] = (double)src[i];
        } else {
            double p10 = P10D[scale <= 18 ? scale : 0];
            for (int64_t i = 0; i < n; i++) dst[i] = (double)src[i] / p10;
        }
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

/* ---- Internal bar representations (track open/close timestamps + row indices for exact OOO merging) ------ */
typedef struct {
    int64_t ts;
    int64_t open_ts, open_row;
    int64_t close_ts, close_row;
    int64_t open, high, low, close;
    i128    volume;
    int64_t count;
} OhlcvBarI;

typedef struct {
    int64_t ts;
    int64_t open_ts, open_row;
    int64_t close_ts, close_row;
    double  open, high, low, close;
    double  volume;
    int64_t count;
} OhlcvBarF;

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


static int cmp_bar_i_ts(const void *a, const void *b) {
    int64_t x = ((const OhlcvBarI *)a)->ts, y = ((const OhlcvBarI *)b)->ts;
    return (x > y) - (x < y);
}

static int cmp_bar_f_ts(const void *a, const void *b) {
    int64_t x = ((const OhlcvBarF *)a)->ts, y = ((const OhlcvBarF *)b)->ts;
    return (x > y) - (x < y);
}

/* ---- Parallel job state (executed on Aura's persistent g_pool via run_pool_job) ------------------------- */
typedef struct {
    OhlcvBarI *bars_i;
    OhlcvBarF *bars_f;
    size_t     len;
    size_t     cap;
    int64_t    rows_seen;
    /* Scatter plan (populated after fast-path boundary merge) */
    size_t     src_start;
    size_t     dst_off;
    size_t     copy_len;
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
    int             use_i64;       /* 1 = fold in OhlcvBarI; 0 = fold in OhlcvBarF */
    int             out_is_ticks;  /* 1 = emit int64_t ticks; 0 = emit double */
    int             verify_crc;
    int64_t         tf;
    int64_t         base_ts;
    OhlcvFastDiv    fdiv;

    int             has_window;
    int64_t         win_lo, win_hi;
    RowFilter      *flt;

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

static int ooo_insert_i(OhlcvChunk *ch, size_t *m_ptr, int64_t b, int64_t t, int64_t row, int64_t p, int64_t q) {
    size_t m = *m_ptr;
    OhlcvBarI *dst = ch->bars_i;
    size_t l = 0, r = m;
    while (l < r) {
        size_t mid = l + (r - l) / 2;
        if (dst[mid].ts < b) l = mid + 1;
        else r = mid;
    }
    if (l < m && dst[l].ts == b) {
        OhlcvBarI *eb = &dst[l];
        if (key_before(t, row, eb->open_ts, eb->open_row))   { eb->open = p;  eb->open_ts = t;  eb->open_row = row; }
        if (key_after(t, row, eb->close_ts, eb->close_row))  { eb->close = p; eb->close_ts = t; eb->close_row = row; }
        if (p > eb->high) eb->high = p;
        if (p < eb->low)  eb->low  = p;
        eb->volume += (i128)q;
        eb->count++;
    } else {
        int rc = chunk_ensure_i(ch, m + 1);
        if (rc != AURA_OK) return rc;
        dst = ch->bars_i;
        if (l < m) memmove(dst + l + 1, dst + l, (m - l) * sizeof(OhlcvBarI));
        dst[l] = (OhlcvBarI){b, t, row, t, row, p, p, p, p, (i128)q, 1};
        *m_ptr = m + 1;
    }
    return AURA_OK;
}

static int ooo_insert_f(OhlcvChunk *ch, size_t *m_ptr, int64_t b, int64_t t, int64_t row, double p, double q) {
    size_t m = *m_ptr;
    OhlcvBarF *dst = ch->bars_f;
    size_t l = 0, r = m;
    while (l < r) {
        size_t mid = l + (r - l) / 2;
        if (dst[mid].ts < b) l = mid + 1;
        else r = mid;
    }
    if (l < m && dst[l].ts == b) {
        OhlcvBarF *eb = &dst[l];
        if (key_before(t, row, eb->open_ts, eb->open_row))   { eb->open = p;  eb->open_ts = t;  eb->open_row = row; }
        if (key_after(t, row, eb->close_ts, eb->close_row))  { eb->close = p; eb->close_ts = t; eb->close_row = row; }
        if (p > eb->high) eb->high = p;
        if (p < eb->low)  eb->low  = p;
        eb->volume += q;
        eb->count++;
    } else {
        int rc = chunk_ensure_f(ch, m + 1);
        if (rc != AURA_OK) return rc;
        dst = ch->bars_f;
        if (l < m) memmove(dst + l + 1, dst + l, (m - l) * sizeof(OhlcvBarF));
        dst[l] = (OhlcvBarF){b, t, row, t, row, p, p, p, p, q, 1};
        *m_ptr = m + 1;
    }
    return AURA_OK;
}

/* Per-worker reusable L2-hot block decode scratch (allocated once per worker thread in fold_worker) */
typedef struct {
    size_t   cap;
    int64_t *ts;
    void    *px;
    void    *qt;
    double  *px_w;
    double  *qt_w;
    uint8_t *ts_null;
    uint8_t *px_null;
    uint8_t *qt_null;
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
    memset(s, 0, sizeof *s);
}

static int ohlcv_scratch_ensure(OhlcvScratch *s, size_t need, int need_qt, int need_px_w, int need_qt_w,
                                int ts_nul, int px_nul, int qt_nul) {
    if (need <= s->cap) return AURA_OK;
    ohlcv_scratch_free(s);
    size_t cap = need < 65536 ? 65536 : need;
    size_t bytes8 = ((cap * 8 + 63) / 64) * 64;
    s->ts = (int64_t *)aura_aligned_alloc(64, bytes8);
    s->px = aura_aligned_alloc(64, bytes8);
    if (need_qt) s->qt = aura_aligned_alloc(64, bytes8);
    if (need_px_w) s->px_w = (double *)aura_aligned_alloc(64, bytes8);
    if (need_qt_w) s->qt_w = (double *)aura_aligned_alloc(64, bytes8);
    if (ts_nul) s->ts_null = (uint8_t *)malloc(cap);
    if (px_nul) s->px_null = (uint8_t *)malloc(cap);
    if (qt_nul) s->qt_null = (uint8_t *)malloc(cap);
    if (!s->ts || !s->px || (need_qt && !s->qt) || (need_px_w && !s->px_w) || (need_qt_w && !s->qt_w) ||
        (ts_nul && !s->ts_null) || (px_nul && !s->px_null) || (qt_nul && !s->qt_null)) {
        ohlcv_scratch_free(s);
        return AURA_ERR_NOMEM;
    }
    s->cap = cap;
    return AURA_OK;
}

static int ohlcv_fold_chunk(OhlcvJob *J, int cidx, WorkerScratch *ws, OhlcvScratch *sc) {
    const AuraFile *f = J->f;
    const AuraSchema *s = &f->schema;
    OhlcvChunk *ch = &J->chunks[cidx];

    const int64_t k0 = (J->nblocks * (int64_t)cidx) / J->nchunks;
    const int64_t k1 = (J->nblocks * (int64_t)(cidx + 1)) / J->nchunks;
    if (k0 >= k1) return AURA_OK;

    const int ts_nul = (s->columns[J->col_ts].column_flags & AURA_COL_NULLABLE) != 0;
    const int px_nul = (s->columns[J->col_px].column_flags & AURA_COL_NULLABLE) != 0;
    const int qt_nul = J->has_qty && !J->px_eq_qt && ((s->columns[J->col_qt].column_flags & AURA_COL_NULLABLE) != 0);
    const int need_px_w = !J->use_i64 && J->px_kind != OCOL_F64;
    const int need_qt_w = !J->use_i64 && J->has_qty && !J->px_eq_qt && J->qt_kind != OCOL_F64;

    AuraColOut *out_cols = (AuraColOut *)calloc(s->num_columns, sizeof(AuraColOut));
    if (!out_cols) return AURA_ERR_NOMEM;

    const int64_t tf = J->tf;
    const uint64_t utf = (uint64_t)tf;
    const int64_t base_ts = J->base_ts;
    const OhlcvFastDiv fdiv = J->fdiv;

    int rc = AURA_OK;
    int has_cur = 0;
    size_t m = 0;

    /* Active bar state in registers */
    int64_t cur_b = 0, op_ts = 0, op_row = 0, cl_ts = 0, cl_row = 0, cnt = 0;
    int64_t op_i = 0, hi_i = 0, lo_i = 0, cl_i = 0;
    i128    vol_i = 0;
    double  op_f = 0.0, hi_f = 0.0, lo_f = 0.0, cl_f = 0.0, vol_f = 0.0;

    for (int64_t k = k0; k < k1 && rc == AURA_OK; k++) {
        if (__atomic_load_n(&J->rc, __ATOMIC_RELAXED) != 0) break;
        const int64_t blk = J->blocks[k];
        const AuraBlockInfo *bi = &f->blocks[blk];
        const int64_t n = bi->parent_rows;
        if (n <= 0) continue;

        uint8_t *rmask = NULL;
        int64_t rn = 0, rkept = n;
        if (J->flt) {
            rc = filter_rows(J->flt, blk, blk + 1, NULL, &rmask, &rn, &rkept);
            if (rc != AURA_OK) break;
            if (rkept == 0) { free(rmask); continue; }
            if (rn != n) { free(rmask); rc = AURA_ERR_CORRUPT; break; }
            if (rkept == n) { free(rmask); rmask = NULL; } /* every row matched: take fast path */
        }

        rc = ohlcv_scratch_ensure(sc, (size_t)n, J->has_qty && !J->px_eq_qt, need_px_w, need_qt_w,
                                  ts_nul, px_nul, qt_nul);
        if (rc != AURA_OK) { free(rmask); break; }

        const uint8_t *bptr = f->data + bi->offset;
        if (J->verify_crc && aura_crc32(bptr, (int64_t)bi->len, 0) != bi->crc32) {
            free(rmask);
            rc = terr(AURA_ERR_CRC, "ohlcv: block %lld checksum mismatch", (long long)blk);
            break;
        }

        out_cols[J->col_ts].data = sc->ts;
        out_cols[J->col_ts].nulls = sc->ts_null;
        out_cols[J->col_ts].out_is_f64 = 0;

        out_cols[J->col_px].data = sc->px;
        out_cols[J->col_px].nulls = sc->px_null;
        out_cols[J->col_px].out_is_f64 = (!J->use_i64 && J->px_kind == OCOL_F64) ? AURA_OUT_F64 : 0;

        if (J->has_qty && !J->px_eq_qt) {
            out_cols[J->col_qt].data = sc->qt;
            out_cols[J->col_qt].nulls = sc->qt_null;
            out_cols[J->col_qt].out_is_f64 = (!J->use_i64 && J->qt_kind == OCOL_F64) ? AURA_OUT_F64 : 0;
        }

        ws->cur_block = 0;
        __atomic_fetch_add(&g_blocks_decoded, 1, __ATOMIC_RELAXED);
        rc = decode_block_isa(s, f->str_count, ws, bptr, (int64_t)bi->len, bi->parent_rows, bi->child_rows,
                              bi->child_row0, 0, 0, &J->exec_mask, &J->want_mask, out_cols, NULL, NULL, 0);
        if (rc != AURA_OK) { free(rmask); break; }

        const int64_t *restrict ts = sc->ts;
        const int64_t row0 = bi->parent_row0;
        const uint8_t *tn = (ts_nul && memchr(sc->ts_null, 1, (size_t)n) != NULL) ? sc->ts_null : NULL;
        const uint8_t *pn = (px_nul && memchr(sc->px_null, 1, (size_t)n) != NULL) ? sc->px_null : NULL;
        const uint8_t *qn = NULL;
        if (J->has_qty) {
            if (J->px_eq_qt) qn = pn;
            else if (qt_nul && memchr(sc->qt_null, 1, (size_t)n) != NULL) qn = sc->qt_null;
        }

        const int check_win = J->has_window && !J->is_interior[k];
        const int slow_checks = check_win || rmask != NULL || tn != NULL || pn != NULL || qn != NULL;

#define PUSH_I(V) do {                                                                                         \
    if (__builtin_expect(m >= ch->cap, 0)) {                                                                   \
        rc = chunk_ensure_i(ch, m + 1);                                                                        \
        if (rc != AURA_OK) break;                                                                              \
        dst = ch->bars_i;                                                                                      \
    }                                                                                                          \
    dst[m++] = (OhlcvBarI){cur_b, op_ts, op_row, cl_ts, cl_row, op_i, hi_i, lo_i, cl_i, (V), cnt};             \
} while (0)
#define OOO_I(Q) do {                                                                                          \
    int64_t b = ohlcv_bucket_fast(t, base_ts, tf, fdiv);                                                       \
    rc = ooo_insert_i(ch, &m, b, t, row0 + i, p, (Q));                                                         \
    dst = ch->bars_i;                                                                                          \
} while (0)
#define PUSH_F(V) do {                                                                                         \
    if (__builtin_expect(m >= ch->cap, 0)) {                                                                   \
        rc = chunk_ensure_f(ch, m + 1);                                                                        \
        if (rc != AURA_OK) break;                                                                              \
        dst = ch->bars_f;                                                                                      \
    }                                                                                                          \
    dst[m++] = (OhlcvBarF){cur_b, op_ts, op_row, cl_ts, cl_row, op_f, hi_f, lo_f, cl_f, (V), cnt};             \
} while (0)
#define OOO_F(Q) do {                                                                                          \
    int64_t b = ohlcv_bucket_fast(t, base_ts, tf, fdiv);                                                       \
    rc = ooo_insert_f(ch, &m, b, t, row0 + i, p, (Q));                                                         \
    dst = ch->bars_f;                                                                                          \
} while (0)

        if (J->use_i64) {
            const int64_t *restrict px = (const int64_t *)sc->px;
            const int64_t *restrict qt = J->has_qty ? (J->px_eq_qt ? px : (const int64_t *)sc->qt) : NULL;
            OhlcvBarI *restrict dst = ch->bars_i;

            if (!slow_checks) {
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
                        }
                    }
                }
            } else {
                for (int64_t i = 0; i < n && rc == AURA_OK; i++) {
                    if (rmask && !rmask[i]) continue;
                    if (tn && tn[i]) continue;
                    if (pn && pn[i]) continue;
                    int64_t t = ts[i];
                    if (check_win && (t < J->win_lo || t > J->win_hi)) continue;
                    int64_t p = px[i];
                    int64_t q = (qt && !(qn && qn[i])) ? qt[i] : 0;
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
            OhlcvBarF *restrict dst = ch->bars_f;

            /* Fast NaN pre-check: if any price/qty is NaN, fall into slow path for this block */
            int has_nan = 0;
            if (!slow_checks) {
                for (int64_t i = 0; i < n; i++) {
                    if (!(px[i] == px[i])) { has_nan = 1; break; }
                }
                if (!has_nan && qt) {
                    for (int64_t i = 0; i < n; i++) {
                        if (!(qt[i] == qt[i])) { has_nan = 1; break; }
                    }
                }
            }

            if (!slow_checks && !has_nan) {
                int64_t i = 0;
                if (!has_cur) {
                    int64_t t = ts[0];
                    cur_b = ohlcv_bucket_fast(t, base_ts, tf, fdiv);
                    op_ts = cl_ts = t;
                    op_row = cl_row = row0;
                    op_f = hi_f = lo_f = cl_f = px[0];
                    vol_f = qt ? qt[0] : 0.0;
                    cnt = 1;
                    has_cur = 1;
                    i = 1;
                }
                ch->rows_seen += n;
                if (qt) {
                    for (; i < n && rc == AURA_OK; i++) {
                        int64_t t = ts[i];
                        double p = px[i], q = qt[i];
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
                        }
                    }
                } else {
                    for (; i < n && rc == AURA_OK; i++) {
                        int64_t t = ts[i];
                        double p = px[i];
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
                        }
                    }
                }
            } else {
                for (int64_t i = 0; i < n && rc == AURA_OK; i++) {
                    if (rmask && !rmask[i]) continue;
                    if (tn && tn[i]) continue;
                    if (pn && pn[i]) continue;
                    double p = px[i];
                    if (!(p == p)) continue; /* NaN price */
                    int64_t t = ts[i];
                    if (check_win && (t < J->win_lo || t > J->win_hi)) continue;
                    double q = 0.0;
                    if (qt && !(qn && qn[i])) {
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
                    }
                }
            }
        }
#undef PUSH_I
#undef OOO_I
#undef PUSH_F
#undef OOO_F
        free(rmask);
    }

    if (rc == AURA_OK && has_cur) {
        if (J->use_i64) {
            rc = chunk_ensure_i(ch, m + 1);
            if (rc == AURA_OK)
                ch->bars_i[m++] = (OhlcvBarI){cur_b, op_ts, op_row, cl_ts, cl_row, op_i, hi_i, lo_i, cl_i, vol_i, cnt};
        } else {
            rc = chunk_ensure_f(ch, m + 1);
            if (rc == AURA_OK)
                ch->bars_f[m++] = (OhlcvBarF){cur_b, op_ts, op_row, cl_ts, cl_row, op_f, hi_f, lo_f, cl_f, vol_f, cnt};
        }
    }
    ch->len = m;
    free(out_cols);
    return rc;
}

static void *ohlcv_fold_worker(void *arg) {
    OhlcvJob *J = (OhlcvJob *)arg;
    WorkerScratch *ws = tls_ws_take();
    if (!ws) {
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
        int rc = ohlcv_fold_chunk(J, (int)c, ws, &sc);
        if (rc != AURA_OK) {
            int z = 0;
            __atomic_compare_exchange_n(&J->rc, &z, rc, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            break;
        }
    }
    ohlcv_scratch_free(&sc);
    tls_ws_give(ws);
    return NULL;
}

/* Parallel scatter of stitched chunks into the 7 columnar output arrays */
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
        const double pp = P10D[J->px_scale <= 18 ? J->px_scale : 0];
        const double qp = P10D[J->qt_scale <= 18 ? J->qt_scale : 0];
        if (J->px_scale == 0 && J->qt_scale == 0) {
            for (size_t i = 0; i < len; i++) {
                ots[i]  = src[i].ts;
                oo[i]   = (double)src[i].open;
                oh[i]   = (double)src[i].high;
                ol[i]   = (double)src[i].low;
                oc[i]   = (double)src[i].close;
                ov[i]   = (double)src[i].volume;
                ocnt[i] = src[i].count;
            }
        } else {
            for (size_t i = 0; i < len; i++) {
                ots[i]  = src[i].ts;
                oo[i]   = (double)src[i].open / pp;
                oh[i]   = (double)src[i].high / pp;
                ol[i]   = (double)src[i].low / pp;
                oc[i]   = (double)src[i].close / pp;
                ov[i]   = (double)src[i].volume / qp;
                ocnt[i] = src[i].count;
            }
        }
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
        if (J->use_i64) ohlcv_scatter_slice_i(J, ch->bars_i + ch->src_start, ch->dst_off, ch->copy_len);
        else            ohlcv_scatter_slice_f(J, ch->bars_f + ch->src_start, ch->dst_off, ch->copy_len);
    }
    return NULL;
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

    const int use_i64 = px_tick && qt_tick;
    const int out_is_ticks = ((opt->out_flags & AURA_OUT_TICKS) != 0) && use_i64;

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
    aura_file_deps_mask(f, &want_mask, &exec_mask);

    OhlcvChunk *chunks = (OhlcvChunk *)calloc((size_t)nt, sizeof(OhlcvChunk));
    if (!chunks) { free(blks); free(inter); filter_free(flt); free(ow); return AURA_ERR_NOMEM; }

    int64_t base_ts = (min_ts < INT64_MAX) ? ohlcv_floor_bucket(min_ts, tf) : 0;

    OhlcvJob J;
    memset(&J, 0, sizeof J);
    J.f            = f;
    J.want_mask    = want_mask;
    J.exec_mask    = exec_mask;
    J.col_ts       = col_ts;
    J.col_px       = col_px;
    J.col_qt       = col_qt;
    J.has_qty      = has_qty;
    J.px_eq_qt     = px_eq_qt;
    J.px_kind      = px_kind;
    J.qt_kind      = qt_kind;
    J.px_scale     = px_scale;
    J.qt_scale     = qt_scale;
    J.use_i64      = use_i64;
    J.out_is_ticks = out_is_ticks;
    J.verify_crc   = opt->verify_crc;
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
    J.nchunks      = nt;
    J.chunks       = chunks;

    /* 7. Phase 0: Parallel decode + fold across contiguous block ranges */
    run_pool_job(ohlcv_fold_worker, &J, nt, nt);
    rc = J.rc;

    if (rc == AURA_OK) {
        /* Check if chunks are monotonically ordered (99.999% fast path) vs globally overlapping */
        int ordered = 1;
        int64_t prev_last_ts = INT64_MIN;
        int have_prev = 0;
        int64_t total_rows = 0;
        size_t sum_bars = 0;
        for (int c = 0; c < nt; c++) {
            total_rows += chunks[c].rows_seen;
            sum_bars += chunks[c].len;
            if (chunks[c].len == 0) continue;
            int64_t first_ts = use_i64 ? chunks[c].bars_i[0].ts : chunks[c].bars_f[0].ts;
            int64_t last_ts  = use_i64 ? chunks[c].bars_i[chunks[c].len - 1].ts : chunks[c].bars_f[chunks[c].len - 1].ts;
            if (have_prev && first_ts < prev_last_ts) ordered = 0;
            prev_last_ts = last_ts;
            have_prev = 1;
        }
        ow->pub.rows_scanned = total_rows;

        if (sum_bars == 0) {
            /* 0 valid rows after filtering/nulls */
        } else if (ordered) {
            /* Fast O(T) boundary merge + parallel columnar scatter */
            size_t total_bars = 0;
            int prev_c = -1;
            for (int c = 0; c < nt; c++) {
                OhlcvChunk *ch = &chunks[c];
                ch->src_start = 0;
                if (ch->len == 0) { ch->dst_off = total_bars; ch->copy_len = 0; continue; }
                if (prev_c >= 0) {
                    OhlcvChunk *pch = &chunks[prev_c];
                    if (use_i64) {
                        OhlcvBarI *pb = &pch->bars_i[pch->len - 1];
                        OhlcvBarI *cb = &ch->bars_i[0];
                        if (cb->ts == pb->ts) {
                            merge_bar_i(pb, cb);
                            ch->src_start = 1;
                        }
                    } else {
                        OhlcvBarF *pb = &pch->bars_f[pch->len - 1];
                        OhlcvBarF *cb = &ch->bars_f[0];
                        if (cb->ts == pb->ts) {
                            merge_bar_f(pb, cb);
                            ch->src_start = 1;
                        }
                    }
                }
                ch->dst_off = total_bars;
                ch->copy_len = ch->len - ch->src_start;
                total_bars += ch->copy_len;
                if (ch->copy_len > 0) prev_c = c;
            }

            rc = ohlcv_alloc_arrays(ow, total_bars);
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
                if (nt > 1 && total_bars >= 8192) run_pool_job(ohlcv_scatter_worker, &J, nt, nt);
                else                              ohlcv_scatter_worker(&J);
                rc = J.rc;
            }
        } else {
            /* General path for globally out-of-order / shuffled blocks: sort & merge by ts */
            if (use_i64) {
                OhlcvBarI *all = (OhlcvBarI *)malloc(sum_bars * sizeof(OhlcvBarI));
                if (!all) rc = AURA_ERR_NOMEM;
                else {
                    size_t pos = 0;
                    for (int c = 0; c < nt; c++) {
                        if (chunks[c].len) {
                            memcpy(all + pos, chunks[c].bars_i, chunks[c].len * sizeof(OhlcvBarI));
                            pos += chunks[c].len;
                        }
                    }
                    qsort(all, pos, sizeof(OhlcvBarI), cmp_bar_i_ts);
                    size_t m = 0;
                    for (size_t i = 0; i < pos; i++) {
                        if (m > 0 && all[m - 1].ts == all[i].ts) merge_bar_i(&all[m - 1], &all[i]);
                        else all[m++] = all[i];
                    }
                    rc = ohlcv_alloc_arrays(ow, m);
                    if (rc == AURA_OK) {
                        ow->pub.bars = (int64_t)m;
                        J.out_ts = ow->pub.ts; J.out_o = ow->pub.open; J.out_h = ow->pub.high;
                        J.out_l = ow->pub.low; J.out_c = ow->pub.close; J.out_v = ow->pub.volume;
                        J.out_cnt = ow->pub.count; J.rc = AURA_OK;
                        ohlcv_scatter_slice_i(&J, all, 0, m);
                        rc = J.rc;
                    }
                    free(all);
                }
            } else {
                OhlcvBarF *all = (OhlcvBarF *)malloc(sum_bars * sizeof(OhlcvBarF));
                if (!all) rc = AURA_ERR_NOMEM;
                else {
                    size_t pos = 0;
                    for (int c = 0; c < nt; c++) {
                        if (chunks[c].len) {
                            memcpy(all + pos, chunks[c].bars_f, chunks[c].len * sizeof(OhlcvBarF));
                            pos += chunks[c].len;
                        }
                    }
                    qsort(all, pos, sizeof(OhlcvBarF), cmp_bar_f_ts);
                    size_t m = 0;
                    for (size_t i = 0; i < pos; i++) {
                        if (m > 0 && all[m - 1].ts == all[i].ts) merge_bar_f(&all[m - 1], &all[i]);
                        else all[m++] = all[i];
                    }
                    rc = ohlcv_alloc_arrays(ow, m);
                    if (rc == AURA_OK) {
                        ow->pub.bars = (int64_t)m;
                        J.out_ts = ow->pub.ts; J.out_o = ow->pub.open; J.out_h = ow->pub.high;
                        J.out_l = ow->pub.low; J.out_c = ow->pub.close; J.out_v = ow->pub.volume;
                        J.out_cnt = ow->pub.count; J.rc = AURA_OK;
                        ohlcv_scatter_slice_f(&J, all, 0, m);
                        rc = J.rc;
                    }
                    free(all);
                }
            }
        }
    }

    for (int c = 0; c < nt; c++) {
        free(chunks[c].bars_i);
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
