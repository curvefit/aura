/* block_decode.c: block decoder: the depth sinks, per-worker scratch (thread-local), exceptions and
   decode_block.
   May call: util, lane_decode, simd, book, schema, predictors, book_replay.
   docs/SPEC.md: 4.2-4.6, 7.7.
   Included by the unity file csrc/aura.c twice on x86-64: the baseline pass and the AVX2 pass. */

#ifndef AURA_VARIANT /* used outside the decode path only */
static void ws_free(WorkerScratch *ws) {
    if (!ws) return;
    free(ws->sym_buf); free(ws->csym_buf);
    free(ws->res_buf); free(ws->spc_buf); free(ws->ctx_buf);
    free(ws->rle_buf);
    free(ws->key_dir_step); free(ws->key_dir_state);
    free(ws->key_ht_step); free(ws->key_ht_state);
    free(ws->ladder_res);
    for (int sc = 0; sc < MAX_STATE_COLS; sc++) { free(ws->state_res[sc]); free(ws->state_spc[sc]); }
    for (int g = 0; g < AURA_MAX_GROUPS; g++) free(ws->gc_buf[g]);
    for (int i = 0; i < AURA_MAX_COLUMNS; i++) { free(ws->col_buf[i]); free(ws->null_buf[i]); }
    free(ws->exc_buf);
    free(ws->lvl_tab);
    free(ws->lvl_tab_f64);
    free(ws->lvl64);
    free(ws->lvl_idx);
    free(ws->lvl_grp);
    free(ws->bk_val);
    free(ws->bk_stamp);
    free(ws->bk_rest);
    free(ws->bk_clr);
    free(ws->bk_view);
    free(ws->msg_rows);
    free(ws->sz32);
    free(ws->bschema);
}

#define WS_TLS_MAX_BYTES (16ULL << 20) /* 16 MiB per worker thread in TLS */
static uint64_t ws_mem_bytes(const WorkerScratch *ws) {
    uint64_t b = 0;
    b += (uint64_t)ws->sym_cap * 2 * sizeof(uint16_t);
    b += (uint64_t)ws->row_cap * (sizeof(int64_t) + 2);
    b += (uint64_t)ws->rle_cap * sizeof(int64_t);
    b += (uint64_t)ws->key_dir_step_cap * sizeof(KeyDirStep);
    b += (uint64_t)ws->key_dir_state_cap * sizeof(KeyDirState);
    b += (uint64_t)ws->key_ht_step_cap * sizeof(KeyStepHTSlot);
    b += (uint64_t)ws->key_ht_state_cap * sizeof(KeyStateHTSlot);
    b += (uint64_t)ws->ladder_cap * sizeof(int64_t);
    for (int sc = 0; sc < MAX_STATE_COLS; sc++)
        b += (uint64_t)ws->state_cap[sc] * (sizeof(int64_t) + 2);
    for (int g = 0; g < AURA_MAX_GROUPS; g++)
        if (ws->gc_buf[g]) b += (uint64_t)ws->gc_cap * sizeof(int64_t);
    for (int i = 0; i < AURA_MAX_COLUMNS; i++) {
        b += (uint64_t)ws->col_cap[i] * sizeof(int64_t);
        b += (uint64_t)ws->null_cap[i];
    }
    b += (uint64_t)ws->exc_cap * sizeof(int64_t);
    b += (uint64_t)ws->tab_cap * sizeof(int64_t);
    b += (uint64_t)ws->tab_f64_cap * sizeof(double);
    b += (uint64_t)ws->lvl64_cap * sizeof(int64_t);
    b += (uint64_t)ws->idx_cap + (uint64_t)(ws->idx_cap / 4);
    b += (uint64_t)ws->bk_cap * sizeof(int64_t);
    b += (uint64_t)ws->stamp_cap * sizeof(uint32_t);
    b += (uint64_t)ws->rest_cap * 3 * sizeof(uint32_t);
    b += (uint64_t)ws->view_cap * sizeof(int64_t);
    b += (uint64_t)ws->mrows_cap * sizeof(int64_t);
    b += (uint64_t)ws->sz32_cap * sizeof(uint32_t);
    return b;
}

static void ws_trim_for_tls(WorkerScratch *ws) {
    if (ws_mem_bytes(ws) <= WS_TLS_MAX_BYTES) return;
    for (int i = 2; i < AURA_MAX_COLUMNS; i++) {
        if (ws->col_buf[i]) { free(ws->col_buf[i]); ws->col_buf[i] = NULL; ws->col_cap[i] = 0; }
        if (ws->null_buf[i]) { free(ws->null_buf[i]); ws->null_buf[i] = NULL; ws->null_cap[i] = 0; }
    }
    if (ws->exc_cap > 65536) { free(ws->exc_buf); ws->exc_buf = NULL; ws->exc_cap = 0; ws->exc_n = 0; }
    if (ws->rle_cap > 65536) { free(ws->rle_buf); ws->rle_buf = NULL; ws->rle_cap = 0; }
    if (ws_mem_bytes(ws) <= WS_TLS_MAX_BYTES) return;
    if (ws->key_ht_step_cap > 65536) {
        free(ws->key_ht_step); ws->key_ht_step = NULL; ws->key_ht_step_cap = 0; ws->key_ht_step_epoch = 0;
    }
    if (ws->key_ht_state_cap > 65536) {
        free(ws->key_ht_state); ws->key_ht_state = NULL; ws->key_ht_state_cap = 0; ws->key_ht_state_epoch = 0;
    }
    if (ws_mem_bytes(ws) <= WS_TLS_MAX_BYTES) return;
    free(ws->key_dir_step); ws->key_dir_step = NULL; ws->key_dir_step_cap = 0; ws->key_dir_step_epoch = 0;
    free(ws->key_dir_state); ws->key_dir_state = NULL; ws->key_dir_state_cap = 0; ws->key_dir_state_epoch = 0;
}
#endif

static int ws_ensure_rows(WorkerScratch *ws, int64_t need) {
    if (need < 65568) need = 65568;
    if (ws->row_cap < need) {
        int64_t *nr = (int64_t *)realloc(ws->res_buf, sizeof(int64_t) * (size_t)need);
        uint8_t *ns = (uint8_t *)realloc(ws->spc_buf, (size_t)need);
        uint8_t *nc = (uint8_t *)realloc(ws->ctx_buf, (size_t)need);
        if (!nr || !ns || !nc) {
            if (nr) ws->res_buf = nr;
            if (ns) ws->spc_buf = ns;
            if (nc) ws->ctx_buf = nc;
            return -1;
        }
        ws->res_buf = nr; ws->spc_buf = ns; ws->ctx_buf = nc;
        ws->row_cap = need;
    }
    int64_t s_need = need + IL_W;
    if (ws->sym_cap < s_need) {
        uint16_t *ns  = (uint16_t *)realloc(ws->sym_buf, sizeof(uint16_t) * (size_t)s_need);
        uint16_t *ncs = (uint16_t *)realloc(ws->csym_buf, sizeof(uint16_t) * (size_t)s_need);
        if (!ns || !ncs) {
            if (ns) ws->sym_buf = ns;
            if (ncs) ws->csym_buf = ncs;
            return -1;
        }
        ws->sym_buf = ns; ws->csym_buf = ncs;
        ws->sym_cap = s_need;
    }
    return 0;
}

static int64_t *ws_get_col(WorkerScratch *ws, uint32_t column, int64_t n) {
    int64_t need = n < 65536 ? 65536 : n;
    if (ws->col_cap[column] < need) {
        int64_t *p = (int64_t *)realloc(ws->col_buf[column], sizeof(int64_t) * (size_t)need);
        if (!p) return NULL;
        ws->col_buf[column] = p;
        ws->col_cap[column] = need;
    }
    return ws->col_buf[column];
}

static uint8_t *ws_get_null_raw(WorkerScratch *ws, uint32_t column, int64_t n) {
    int64_t need = n < 65536 ? 65536 : n;
    if (ws->null_cap[column] < need) {
        uint8_t *p = (uint8_t *)realloc(ws->null_buf[column], (size_t)need);
        if (!p) return NULL;
        ws->null_buf[column] = p;
        ws->null_cap[column] = need;
    }
    return ws->null_buf[column];
}

static inline int64_t *alloc_col_slot(WorkerScratch *ws, uint32_t i, int64_t n, uint8_t *busy, int16_t *slot, uint32_t nc) {
    uint32_t s = 0;
    while (s < nc && busy[s]) s++;
    if (s >= nc) return NULL;
    int64_t *p = ws_get_col(ws, s, n);
    if (!p) return NULL;
    busy[s] = 1;
    slot[i] = (int16_t)s;
    return p;
}

static inline uint8_t *alloc_null_slot(WorkerScratch *ws, uint32_t i, int64_t n, uint8_t *busy, int16_t *slot, uint32_t nc) {
    uint32_t s = 0;
    while (s < nc && busy[s]) s++;
    if (s >= nc) return NULL;
    uint8_t *p = ws_get_null_raw(ws, s, n);
    if (!p) return NULL;
    busy[s] = 1;
    slot[i] = (int16_t)s;
    return p;
}

#define DEC_LANE_EX(r_ptr, vals, spc, nsp, ctxp, nct, len, pconst, phspec, fl) \
    dec_lane_base((r_ptr), (vals), (spc), (nsp), (ctxp), (nct), (len), (pconst), (phspec), \
                  ws->sym_buf, ws->sym_cap, ws->csym_buf, ws->sym_cap, &ws->rle_buf, &ws->rle_cap, (fl))
#define DEC_LANE(r_ptr, vals, spc, nsp, ctxp, nct, len, pconst) \
    DEC_LANE_EX((r_ptr), (vals), (spc), (nsp), (ctxp), (nct), (len), (pconst), NULL, 0)

/* Exception section of the column being decoded (enc_exceptions): rows are checked to rise, stay inside the block
   and avoid null rows; they are kept in ws->exc_buf until the column is emitted immediately after. skip_only:
   validate the count and step over. */
static int dec_exceptions(BufR *r, WorkerScratch *ws, int64_t n, const uint8_t *nulls, int skip_only, int wide) {
    uint64_t m = br_uv(r);
    if (r->err || m > (uint64_t)n) return -1;
    ws->exc_n = 0;
    if (m == 0) return 0;
    int lanes = wide ? 3 : 2;
    if (skip_only) {
        for (int l = 0; l < lanes; l++) if (skip_lane(r) < 0) return -1;
        return 0;
    }
    if (ws->exc_cap < lanes * (int64_t)m) {
        int64_t *p = (int64_t *)realloc(ws->exc_buf, sizeof(int64_t) * (size_t)lanes * (size_t)m);
        if (!p) return -2;
        ws->exc_buf = p;
        ws->exc_cap = lanes * (int64_t)m;
    }
    int64_t *rows = ws->exc_buf, *dlt = rows + m;
    if (DEC_LANE(r, rows, NULL, 0, NULL, 1, (int64_t)m, NULL) < 0) return -1;
    if (DEC_LANE(r, dlt, NULL, 0, NULL, 1, (int64_t)m, NULL) < 0) return -1;
    if (wide && DEC_LANE(r, dlt + m, NULL, 0, NULL, 1, (int64_t)m, NULL) < 0) return -1;
    int64_t prev = -1;
    for (uint64_t j = 0; j < m; j++) {
        if (rows[j] < 0 || rows[j] >= n - 1 - prev) return -1;
        prev += 1 + rows[j];
        rows[j] = prev;
        if (nulls && nulls[prev]) return -1;
    }
    ws->exc_n = (int64_t)m;
    return 0;
}

/* INT64 column: the exception rows hold hi:(tick + delta). Read as doubles they are converted; read as int64
   the high words go to o->hi (every row gets one), and without o->hi a value beyond int64 is an error. */
static int apply_int_exceptions(const WorkerScratch *ws, const int64_t *ticks, uint8_t scale,
                                const AuraColOut *o, int64_t off, int64_t n) {
    int64_t m = ws->exc_n;
    const int64_t *rows = ws->exc_buf, *dlt = rows + m, *hw = dlt + m;
    if (o->out_is_f64 & OUT_F64_BITS) {
        double *dst = (double *)o->data + off, p10 = P10D[scale <= 18 ? scale : 0];
        for (int64_t j = 0; j < m; j++)
            dst[rows[j]] = (double)join128(wadd(ticks[rows[j]], dlt[j]), hw[j]) / p10;
        return AURA_OK;
    }
    int64_t *dst = (int64_t *)o->data + off;
    if (o->hi)
        for (int64_t k = 0; k < n; k++) o->hi[off + k] = dst[k] >> 63;
    for (int64_t j = 0; j < m; j++) {
        int64_t lo = wadd(ticks[rows[j]], dlt[j]);
        if (!o->hi && hw[j] != (lo >> 63)) return AURA_ERR_OVERFLOW;
        dst[rows[j]] = lo;
        if (o->hi) o->hi[off + rows[j]] = hw[j];
    }
    return AURA_OK;
}

/* A places column (4.7): row k is ticks[k] * 10^z, and an exception row adds its rest. As doubles a row is its
   128-bit value / 10^D like any decimal (4.6), whatever the block's places; as int64 the low words go to o->data
   (which may be ticks) and the high words to o->hi, and without o->hi a value beyond int64 is an error. A damaged
   file can hold a product beyond 128 bits: it wraps. */
static int emit_places(const WorkerScratch *ws, const int64_t *ticks, int p, int D, const uint8_t *nulls,
                       const AuraColOut *o, int64_t off, int64_t n) {
    const int64_t m = ws->exc_n;
    const int64_t *rows = ws->exc_buf, *lw = rows + m, *hw = lw + m;
    const u128 mul = p10_128(D - p);
#define PLACES_VALUE(j) ((u128)ticks[rows[j]] * mul + (((u128)(uint64_t)(hw[j] + (uint64_t)(lw[j] >> 63)) << 64) | (uint64_t)lw[j]))
    if (o->out_is_f64 & OUT_F64_BITS) {
        /* (double)value without its 128 bits: a tick of at most 2^53 and 10^22 are exact doubles, so their product is
           rounded once. The powers above 22 go to the tick first, which stays exact up to `most`. */
        double *dst = (double *)o->data + off;
        const int over = D - p > 22 ? D - p - 22 : 0;
        const double m0 = P10D[over], m1 = P10D[D - p - over], pd = P10D[D];
        const int64_t most = (INT64_C(1) << 53) / (int64_t)P10U[over];
        uint64_t beyond = 0;
        emit_f64_strip(ticks, n, 0, dst, 0, 0);
        for (int64_t k = 0; k < n; k++) beyond |= (uint64_t)((ticks[k] > most) | (ticks[k] < -most));
        for (int64_t k = 0; k < n; k++) dst[k] = dst[k] * m0 * m1 / pd;
        for (int64_t k = 0; beyond && k < n; k++)
            if (ticks[k] > most || ticks[k] < -most) dst[k] = (double)(i128)((u128)ticks[k] * mul) / pd;
        for (int64_t j = 0; j < m; j++) dst[rows[j]] = (double)(i128)PLACES_VALUE(j) / pd;
        for (int64_t k = 0; nulls && k < n; k++) if (nulls[k]) dst[k] = NAN;
        return AURA_OK;
    }
    int64_t *dst = (int64_t *)o->data + off, *hi = o->hi ? o->hi + off : NULL;
    uint64_t bad = 0;
    for (int64_t j = 0, k = 0; j <= m; j++) {
        /* the exception first: dst may be ticks, and the rows before it do not read its tick */
        const int64_t end = j < m ? rows[j] : n;
        const u128 x = j < m ? PLACES_VALUE(j) : 0;
        for (; k < end; k++) {
            const u128 v = (u128)ticks[k] * mul;
            const int64_t l = (int64_t)v, h = (int64_t)(uint64_t)(v >> 64);
            dst[k] = l;
            if (hi) hi[k] = h;
            else bad |= (uint64_t)(h != (l >> 63) && !(nulls && nulls[k])); /* any value may stand under a null */
        }
        if (j == m) break;
        const int64_t l = (int64_t)x, h = (int64_t)(uint64_t)(x >> 64);
        dst[end] = l;
        if (hi) hi[end] = h;
        else bad |= (uint64_t)(h != (l >> 63));
        k = end + 1;
    }
    /* the tick under a null follows the row before it, whose value it may round up beyond a narrow type: 0 fits all */
    for (int64_t k = 0; nulls && k < n; k++) if (nulls[k]) { dst[k] = 0; if (hi) hi[k] = 0; }
#undef PLACES_VALUE
    return bad ? AURA_ERR_OVERFLOW : AURA_OK;
}

/* Overwrite the exception rows of an emitted double column: grid value of the tick plus the stored delta */
static void apply_exceptions(const WorkerScratch *ws, const int64_t *ticks, uint8_t scale, double *dst) {
    int64_t m = ws->exc_n;
    const int64_t *rows = ws->exc_buf, *dlt = rows + m;
    double p10 = P10D[scale <= 18 ? scale : 0];
    for (int64_t j = 0; j < m; j++) {
        double g = (double)ticks[rows[j]] / p10;
        uint64_t u;
        memcpy(&u, &g, 8);
        u += (uint64_t)dlt[j];
        memcpy(&dst[rows[j]], &u, 8);
    }
}

#ifndef AURA_VARIANT
/* Narrow logical integer / float16 / raw-float32 width and SPEC 10 range [lo, lo + 2^bits); bits == 0 skips check. */
static inline int narrow_int_spec(uint8_t logical_type, int *width, int64_t *lo, int *bits) {
    switch (logical_type) {
    case AURA_T_INT8:  *width = 1; *lo = INT8_MIN;  *bits = 8;  return 1;
    case AURA_T_UINT8: *width = 1; *lo = 0;         *bits = 8;  return 1;
    case AURA_T_INT16: *width = 2; *lo = INT16_MIN; *bits = 16; return 1;
    case AURA_T_UINT16: case AURA_T_FLOAT16: *width = 2; *lo = 0; *bits = 16; return 1;
    case AURA_T_INT32: case AURA_T_DATE32: case AURA_T_TIME32: *width = 4; *lo = INT32_MIN; *bits = 32; return 1;
    case AURA_T_UINT32:  *width = 4; *lo = 0; *bits = 32; return 1;
    case AURA_T_FLOAT32: *width = 4; *lo = 0; *bits = 0;  return 1;
    default: return 0;
    }
}
#endif

/* Overwrite the exception rows of an emitted float32 column: grid double + stored delta, narrowed bit-exact. */
static void apply_exceptions_f32(const WorkerScratch *ws, const int64_t *ticks, uint8_t scale, uint32_t *dst) {
    int64_t m = ws->exc_n;
    const int64_t *rows = ws->exc_buf, *dlt = rows + m;
    double p10 = P10D[scale <= 18 ? scale : 0];
    for (int64_t j = 0; j < m; j++) {
        double g = (double)ticks[rows[j]] / p10;
        uint64_t u;
        memcpy(&u, &g, 8);
        u += (uint64_t)dlt[j];
        double ed;
        memcpy(&ed, &u, 8);
        dst[rows[j]] = simd_f64_to_f32_bits(ed);
    }
}

/* A column with a text form (1.6): every row's exception word, 0 for a row of the form and id + 1 for a row
   whose text is entry id of the column's dictionary (lim entries; a larger id is a damaged file). Without o->hi
   a block holding an exception cannot be handed out. */
static int apply_text_exceptions(const WorkerScratch *ws, uint64_t lim, const AuraColOut *o,
                                 int64_t off, int64_t n) {
    int64_t m = ws->exc_n;
    const int64_t *rows = ws->exc_buf, *ids = rows + m;
    for (int64_t j = 0; j < m; j++)
        if ((uint64_t)ids[j] >= lim) return AURA_ERR_CORRUPT;
    if (!o->hi) return m ? AURA_ERR_ARGS : AURA_OK;
    memset(o->hi + off, 0, sizeof(int64_t) * (size_t)(n > 0 ? n : 0));
    for (int64_t j = 0; j < m; j++) o->hi[off + rows[j]] = ids[j] + 1;
    return AURA_OK;
}

#ifdef AURA_VARIANT
#define check_narrow_col AURA_VNAME(check_narrow_col, AURA_VARIANT)
#endif
/* The values of a column whose logical type is narrower than its int64 lane must fit that type (docs/SPEC.md
   10): int8 .. uint32, date32 and time32, float16 bit patterns. Checked while the int64 output is hot in L2
   (every row: the writer stores 0 under a null); OUT_NARROW is checked inside emit_narrow_int_strip instead. */
static inline int check_narrow_col(const AuraColumn *sl, const AuraColOut *o, int64_t off, int64_t n) {
    if (sl->phys_kind != AURA_KIND_INT64 || !o || !o->data ||
        (o->out_is_f64 & (OUT_F64_BITS | AURA_OUT_BITMAP_VALS | OUT_NARROW)) || n <= 0)
        return AURA_OK;
    int64_t lo;
    int bits;
    switch (sl->logical.type) {
    case AURA_T_INT8:  lo = INT8_MIN;  bits = 8;  break;
    case AURA_T_INT16: lo = INT16_MIN; bits = 16; break;
    case AURA_T_INT32: case AURA_T_DATE32: case AURA_T_TIME32: lo = INT32_MIN; bits = 32; break;
    case AURA_T_UINT8: lo = 0; bits = 8; break;
    case AURA_T_UINT16: case AURA_T_FLOAT16: lo = 0; bits = 16; break;
    case AURA_T_UINT32: lo = 0; bits = 32; break;
    default: return AURA_OK;
    }
    const int64_t *v = (const int64_t *)o->data + off;
    uint64_t acc = 0;
    for (int64_t r = 0; r < n; r++) acc |= ((uint64_t)v[r] - (uint64_t)lo) >> bits;
    return acc ? AURA_ERR_CORRUPT : AURA_OK;
}

/* Emit a decoded column immediately while hot in L2 cache (NT stores fenced once at block end). */
static int emit_column(const AuraSchema *s, const AuraSchema *fs, const int64_t *str_counts,
                       const WorkerScratch *ws, uint32_t i, int64_t n, int64_t off,
                       int64_t *const *col_i64, uint8_t *const *col_null, const uint8_t *col_direct,
                       uint8_t *spc_buf, const AuraColOut *out_cols, int use_nt) {
    const AuraColumn *sl = &s->columns[i];
    const AuraColOut *o = &out_cols[i];
    if (sl->phys_kind == AURA_KIND_BOOL) {
        const int64_t *xv = col_i64[i];
        if ((o->out_is_f64 & AURA_OUT_BITMAP_VALS) && ((off & 7) == 0)) {
            for (int64_t k = 0; k < n; k++) spc_buf[k] = (uint8_t)(xv[k] != 0);
            pack_u8_to_bitmap(spc_buf, n, (uint8_t *)o->data + (off >> 3), 0, 0);
        } else {
            uint8_t *dst = (uint8_t *)o->data + off;
            for (int64_t k = 0; k < n; k++) dst[k] = (uint8_t)(xv[k] != 0);
        }
        emit_nulls_col(col_null[i], n, o, off);
        return AURA_OK;
    }
    if (sl->phys_kind == AURA_KIND_STR) {
        /* A present row must hold a valid id; NULL / omitted rows carry a forward-filled (or 0) value,
           so they may also be 0 in an empty dictionary. */
        int32_t *dst = (int32_t *)o->data + off;
        const int64_t *xv = col_i64[i];
        uint64_t lim = (uint64_t)str_counts[i], lim_absent = lim ? lim : 1;
        const uint8_t *nl = col_null[i];
        const int64_t *cv = NULL;
        const uint8_t *cn = NULL;
        if ((sl->column_flags & AURA_COL_OMIT_WHEN_ZERO) && sl->cond_column < i && col_i64[sl->cond_column]) {
            cv = col_i64[sl->cond_column];
            cn = col_null[sl->cond_column];
        }
        if (!nl && !cv) {
            uint64_t bad = 0;
            for (int64_t k = 0; k < n; k++) {
                uint64_t v = (uint64_t)xv[k];
                bad |= (v >= lim);
                dst[k] = (int32_t)v;
            }
            if (bad) return AURA_ERR_CORRUPT;
        } else {
            for (int64_t k = 0; k < n; k++) {
                int absent = (nl && nl[k]) || (cv && ((cn && cn[k]) || cv[k] == 0));
                if ((uint64_t)xv[k] >= (absent ? lim_absent : lim)) return AURA_ERR_CORRUPT;
                dst[k] = (int32_t)xv[k];
            }
        }
        emit_nulls_col(col_null[i], n, o, off);
        return AURA_OK;
    }
    if (sl->text_form) {
        /* integer or template text: the numbers as int64, and the exception words */
        if (o->out_is_f64 & OUT_F64_BITS) return AURA_ERR_ARGS;
        if (!col_direct[i])
            emit_numeric_col(col_i64[i], col_null[i], n, 0, o->out_is_f64, o->data, o->nulls, off, use_nt, 0);
        else
            emit_nulls_col(col_null[i], n, o, off);
        return apply_text_exceptions(ws, (uint64_t)str_counts[i], o, off, n);
    }
    if (col_has_places(&fs->columns[i])) {
        emit_nulls_col(col_null[i], n, o, off);
        if (n == 0) return AURA_OK;
        return emit_places(ws, col_i64[i], sl->scale, sl->logical.dec_scale, col_null[i], o, off, n);
    }
    const uint8_t out_mode = o->out_is_f64 & (OUT_NARROW | OUT_F64_BITS);
    if (out_mode == (OUT_NARROW | AURA_OUT_F64) && sl->phys_kind == AURA_KIND_FLOAT64 &&
        sl->logical.type == AURA_T_FLOAT32) {
        emit_nulls_col(col_null[i], n, o, off);
        uint32_t *dst32 = (uint32_t *)o->data + off;
        emit_f32_strip(col_i64[i], n, sl->scale, dst32, use_nt && !col_null[i], 0);
        if (col_null[i]) {
            uint32_t nan32 = simd_f64_to_f32_bits(NAN);
            for (int64_t k = 0; k < n; k++) if (col_null[i][k]) dst32[k] = nan32;
        }
        if ((sl->column_flags & AURA_COL_EXCEPTIONS) && ws->exc_n > 0)
            apply_exceptions_f32(ws, col_i64[i], sl->scale, dst32);
        return AURA_OK;
    }
    if (out_mode == OUT_NARROW && sl->phys_kind == AURA_KIND_INT64 && !(sl->column_flags & AURA_COL_EXCEPTIONS)) {
        int nw = 0, nbits = 0;
        int64_t nlo = 0;
        if (narrow_int_spec(sl->logical.type, &nw, &nlo, &nbits)) {
            emit_nulls_col(col_null[i], n, o, off);
            uint8_t *dst = (uint8_t *)o->data + (size_t)nw * (size_t)off;
            if (emit_narrow_int_strip(col_i64[i], n, dst, nw, nlo, nbits, use_nt, 0) < 0)
                return AURA_ERR_CORRUPT;
            return AURA_OK;
        }
    }
    if (col_direct[i]) {
        emit_nulls_col(col_null[i], n, o, off);
        if (sl->column_flags & AURA_COL_EXCEPTIONS) {
            int erc = apply_int_exceptions(ws, col_i64[i], sl->scale, o, off, n);
            if (erc != AURA_OK) return erc;
        }
        return check_narrow_col(sl, o, off, n);
    }
    int exc = (sl->column_flags & AURA_COL_EXCEPTIONS) != 0;
    int wide = exc && sl->phys_kind == AURA_KIND_INT64;
    /* a double's exceptions cannot be ticks: such a FLOAT64 column is only handed out as doubles */
    if (exc && !wide && !(o->out_is_f64 & OUT_F64_BITS)) return AURA_ERR_ARGS;
    emit_numeric_col(col_i64[i], col_null[i], n, sl->scale, o->out_is_f64, o->data, o->nulls, off, use_nt, 0);
    if (wide) {
        int erc = apply_int_exceptions(ws, col_i64[i], sl->scale, o, off, n);
        if (erc != AURA_OK) return erc;
    } else if (exc && ws->exc_n > 0) {
        apply_exceptions(ws, col_i64[i], sl->scale, (double *)o->data + off);
    }
    return check_narrow_col(sl, o, off, n);
}

/* str_counts[i]: dictionary size of STR column i (ids on emitted rows are validated against it) */
static int decode_block(const AuraSchema *s, const int64_t *str_counts, WorkerScratch *ws,
                        const uint8_t *buf, int64_t len,
                        int64_t exp_parent, int64_t exp_child, int64_t child_before,
                        int64_t p_row0, int64_t c_row0,
                        const AuraMask *exec_mask, const AuraMask *want_mask,
                        AuraColOut *out_cols, int64_t **out_group_counts,
                        const DepthSink *dsink, int use_nt) {
    const AuraSchema *fs = s; /* the file's schema; s is the block's, whose places columns have the block's scale (4.7) */
    BufR r = {buf, buf + len, 0};
    /* a depth view needs the book after every message */
    const int depth_view = dsink != NULL && dsink->depth_k > 0;
    uint64_t stored_p = br_uv(&r);
    if (r.err || (int64_t)stored_p != exp_parent) return AURA_ERR_CORRUPT;
    if (exp_parent == 0) return (r.p == r.end) ? AURA_OK : AURA_ERR_CORRUPT;

    const uint32_t nc = s->num_columns;
    int ladder_column = -1, snap_column = -1, n_state_cols = 0;
    int state_columns[MAX_STATE_COLS];
    int state_ord[AURA_MAX_COLUMNS];
    memset(state_ord, -1, sizeof(state_ord[0]) * (size_t)nc);
    for (uint32_t i = 0; i < nc; i++) {
        const AuraColumn *sl = &s->columns[i];
        if (sl->pred_op == AURA_OP_LADDER && ladder_column < 0) ladder_column = (int)i;
        if (sl->column_flags & AURA_COL_SNAP_CLEAR) snap_column = (int)i;
        if (sl->pred_op == AURA_OP_STATE && n_state_cols < MAX_STATE_COLS) {
            state_ord[i] = n_state_cols;
            state_columns[n_state_cols++] = (int)i;
        }
    }

    int64_t n_parent = exp_parent;
    int64_t n_child  = exp_child;
    int64_t max_rows = (n_parent > n_child ? n_parent : n_child) + 8;
    if (ws_ensure_rows(ws, max_rows) < 0) return AURA_ERR_NOMEM;

    /* State columns whose values are needed: requested, or read by another column that runs */
    uint8_t keep_state_col[MAX_STATE_COLS] = {0};
    int last_needed_state = -1;
    for (int sc = 0; sc < n_state_cols; sc++) {
        uint32_t sidx = (uint32_t)state_columns[sc];
        if (mask_has(exec_mask, sidx)) last_needed_state = (int)sidx;
        if (mask_has(want_mask, sidx) && (!out_cols || out_cols[sidx].data)) keep_state_col[sc] = 1;
        for (uint32_t j = sidx + 1; j < s->num_columns && !keep_state_col[sc]; j++) {
            if (!mask_has(exec_mask, j)) continue;
            const AuraColumn *sj = &s->columns[j];
            if (sj->ref_a == sidx || sj->ref_b == sidx || sj->ctx_column == sidx || sj->cond_column == sidx)
                keep_state_col[sc] = 1;
        }
    }

    int64_t *col_i64[AURA_MAX_COLUMNS];
    uint8_t *col_null[AURA_MAX_COLUMNS];
    uint8_t  col_direct[AURA_MAX_COLUMNS];
    uint8_t  col_emitted[AURA_MAX_COLUMNS];
    int32_t  last_use[AURA_MAX_COLUMNS];
    uint8_t  col_slot_busy[AURA_MAX_COLUMNS];
    int16_t  col_slot[AURA_MAX_COLUMNS];
    uint8_t  null_slot_busy[AURA_MAX_COLUMNS];
    int16_t  null_slot[AURA_MAX_COLUMNS];
    int32_t  live_cols[AURA_MAX_COLUMNS];
    int      n_live = 0;
    memset(col_i64, 0, sizeof(col_i64[0]) * (size_t)nc);
    memset(col_null, 0, sizeof(col_null[0]) * (size_t)nc);
    memset(col_direct, 0, sizeof(col_direct[0]) * (size_t)nc);
    memset(col_emitted, 0, sizeof(col_emitted[0]) * (size_t)nc);
    memset(col_slot_busy, 0, sizeof(col_slot_busy[0]) * (size_t)nc);
    memset(null_slot_busy, 0, sizeof(null_slot_busy[0]) * (size_t)nc);
    for (uint32_t j = 0; j < nc; j++) { last_use[j] = -1; col_slot[j] = -1; null_slot[j] = -1; }
    int64_t *gc_local[AURA_MAX_GROUPS] = {0};
    int64_t *res_buf = ws->res_buf;
    uint8_t *spc_buf = ws->spc_buf;
    uint8_t *ctx_buf = ws->ctx_buf;
    int64_t *ladder_res = NULL;
    LevelLayout lay = {{0}, {0}, 0, 2, 0};
    int64_t *state_res[MAX_STATE_COLS] = {0};
    uint8_t *state_spc[MAX_STATE_COLS] = {0};
    int rc = AURA_ERR_CORRUPT;

    {
        int any_axis1_exec = (dsink != NULL);
        for (uint32_t j = 0; j < s->num_columns; j++) {
            if (!mask_has(exec_mask, j)) continue;
            const AuraColumn *sj = &s->columns[j];
            if (sj->axis == 1) any_axis1_exec = 1;
            if (sj->ref_a < j && (int32_t)j > last_use[sj->ref_a]) last_use[sj->ref_a] = (int32_t)j;
            if (sj->ref_b < j && (int32_t)j > last_use[sj->ref_b]) last_use[sj->ref_b] = (int32_t)j;
            if (sj->ctx_column < j && (int32_t)j > last_use[sj->ctx_column]) last_use[sj->ctx_column] = (int32_t)j;
            if ((sj->column_flags & AURA_COL_OMIT_WHEN_ZERO) && sj->cond_column < j &&
                (int32_t)j > last_use[sj->cond_column])
                last_use[sj->cond_column] = (int32_t)j;
        }
        const int32_t end_use = (int32_t)s->num_columns;
        if (any_axis1_exec && snap_column >= 0) last_use[snap_column] = end_use;
        if (dsink && (dsink->out_ts || dsink->out_ts_nulls) && s->ts_column >= 0) last_use[s->ts_column] = end_use;
        for (int sc = 0; sc < n_state_cols; sc++) {
            int sidx = state_columns[sc];
            if (keep_state_col[sc] && last_use[sidx] < last_needed_state)
                last_use[sidx] = last_needed_state;
        }
    }

    /* Child axis header */
    int need_replay = 0, need_levels = 0, px_needed = 0;
    if (s->num_groups > 0) {
        uint64_t stored_c = br_uv(&r);
        if (r.err || (int64_t)stored_c != exp_child) goto fail;
        n_child = (int64_t)stored_c;

        int any_child_exec = (dsink != NULL);
        for (uint32_t i = 0; i < s->num_columns; i++)
            if (s->columns[i].axis == 1 && mask_has(exec_mask, (uint32_t)i)) any_child_exec = 1;

        int gc_missing = 0; /* scratch is per thread and outlives a file: the last one may have had fewer groups */
        for (int g = 0; g < s->num_groups; g++) if (!ws->gc_buf[g]) gc_missing = 1;
        if (any_child_exec && (ws->gc_cap < n_parent || gc_missing)) {
            int64_t gneed = n_parent < 65536 ? 65536 : n_parent;
            if (gneed < ws->gc_cap) gneed = ws->gc_cap;
            for (int g = 0; g < s->num_groups; g++) {
                int64_t *gp = (int64_t *)realloc(ws->gc_buf[g], sizeof(int64_t) * (size_t)gneed);
                if (!gp) { rc = AURA_ERR_NOMEM; goto fail; }
                ws->gc_buf[g] = gp;
            }
            ws->gc_cap = gneed;
        }

        int gc_decoded = 0;
        for (int g = 0; g < s->num_groups; g++) {
            int want_gc = (out_group_counts && out_group_counts[g] != NULL);
            if (any_child_exec || want_gc) {
                gc_decoded = 1;
                gc_local[g] = want_gc ? (out_group_counts[g] + p_row0) : ws->gc_buf[g];
                if (DEC_LANE(&r, gc_local[g], NULL, 0, NULL, 1, n_parent, NULL) < 0) goto fail;
            } else {
                if (skip_lane(&r) < 0) goto fail;
            }
        }

        if (gc_decoded) {
            /* Counts handed to the caller are trusted to add up to the block's child rows (callers repeat
               message values by them), so check them whenever they are decoded, not only for child columns */
            /* every count in 0 ..= C and all of them adding up to C: the same as no running total ever above C
               (the counts are then non-negative), in loops that vectorize */
            uint64_t bad = 0, sum_c = 0;
            for (int g = 0; g < s->num_groups; g++) {
                const int64_t *gcg = gc_local[g];
                if (!gcg) continue;
                for (int64_t m = 0; m < n_parent; m++) {
                    bad |= (uint64_t)(gcg[m] < 0 || gcg[m] > n_child);
                    sum_c += (uint64_t)gcg[m];
                }
            }
            if (bad || sum_c != (uint64_t)n_child) goto fail;
        }

        /* The book section (7.4): the level numbers are rebuilt when the prices, a state column or a depth view are
           read; the starting book is loaded only for the replay (state columns, a depth view) */
        if (ladder_column >= 0) {
            need_replay = n_state_cols > 0 && (depth_view || mask_has(exec_mask, (uint32_t)state_columns[0]));
            need_levels = need_replay || mask_has(exec_mask, (uint32_t)ladder_column);
            int prc = book_parse(&r, ws, s->num_groups, n_child, child_before, need_levels, &lay);
            if (prc == -2) { rc = AURA_ERR_NOMEM; goto fail; }
            if (prc < 0) goto fail;
            prc = book_seed(&r, ws, &lay, n_state_cols, need_replay);
            if (prc == -2) { rc = AURA_ERR_NOMEM; goto fail; }
            if (prc < 0) goto fail;
            /* the prices themselves: when the LADDER column is wanted or another column (not a STATE column) reads it */
            px_needed = out_cols && mask_has(want_mask, (uint32_t)ladder_column) && out_cols[ladder_column].data;
            for (uint32_t j = (uint32_t)ladder_column + 1; j < s->num_columns && !px_needed; j++) {
                const AuraColumn *sj = &s->columns[j];
                if (!mask_has(exec_mask, j) || sj->pred_op == AURA_OP_STATE) continue;
                px_needed = sj->ref_a == (uint16_t)ladder_column || sj->ref_b == (uint16_t)ladder_column ||
                            sj->ctx_column == (uint16_t)ladder_column ||
                            ((sj->column_flags & AURA_COL_OMIT_WHEN_ZERO) && sj->cond_column == (uint16_t)ladder_column);
            }
        }
    }

    /* Read scalar seeds + per-block shift_m1 flags (must read for ALL columns so stream pointer advances!) */
    uint8_t shift_active[AURA_MAX_COLUMNS], omit_dense[AURA_MAX_COLUMNS];
    int8_t  ref_shift[AURA_MAX_COLUMNS];
    uint8_t fexpr_k[AURA_MAX_COLUMNS];
    int64_t seed0[AURA_MAX_COLUMNS], seed1[AURA_MAX_COLUMNS];
    /* FOLLOW: seed0 x[0], seed1 up (or the other value); zero for a column without rows in the block, which has no seeds
       (then no items: an empty lane) */
    int64_t fol_down[AURA_MAX_COLUMNS], fol_m[AURA_MAX_COLUMNS];
    uint8_t fol_form[AURA_MAX_COLUMNS];
    memset(shift_active, 0, sizeof(shift_active[0]) * (size_t)nc);
    memset(omit_dense, 0, sizeof(omit_dense[0]) * (size_t)nc);
    memset(ref_shift, 0, sizeof(ref_shift[0]) * (size_t)nc);
    memset(fexpr_k, 0, sizeof(fexpr_k[0]) * (size_t)nc);
    memset(seed0, 0, sizeof(seed0[0]) * (size_t)nc);
    memset(seed1, 0, sizeof(seed1[0]) * (size_t)nc);
    memset(fol_down, 0, sizeof(fol_down[0]) * (size_t)nc);
    memset(fol_m, 0, sizeof(fol_m[0]) * (size_t)nc);
    memset(fol_form, 0, sizeof(fol_form[0]) * (size_t)nc);
    for (uint32_t i = 0; i < s->num_columns; i++) {
        const AuraColumn *sl = &s->columns[i];
        int64_t n = (sl->axis == 0) ? n_parent : n_child;
        if (sl->phys_kind == AURA_KIND_BYTES16 || n == 0) continue;
        if (col_has_places(&fs->columns[i])) {
            const uint8_t p = br_u8(&r);
            if (r.err || p > sl->logical.dec_scale || sl->logical.dec_scale - p > 38) goto fail;
            if (s == fs) {
                if (!ws->bschema && !(ws->bschema = (AuraSchema *)malloc(sizeof(AuraSchema)))) { rc = AURA_ERR_NOMEM; goto fail; }
                memcpy(ws->bschema, fs, offsetof(AuraSchema, columns) + sizeof(AuraColumn) * (size_t)fs->num_columns);
                s = ws->bschema;
                sl = &s->columns[i];
            }
            ws->bschema->columns[i].scale = p;
        }

        if ((sl->column_flags & AURA_COL_OMIT_WHEN_ZERO) && sl->cond_column < i) {
            uint8_t fb = br_u8(&r);
            if (r.err || fb > 2 || ((fb & 1) && !(sl->column_flags & AURA_COL_SHIFT_M1))) goto fail;
            shift_active[i] = fb & 1;
            omit_dense[i]   = fb >> 1;
        }

        uint8_t op = sl->pred_op;
        if (op == AURA_OP_STEP || op == AURA_OP_SIGNED_STEP || op == AURA_OP_DIFF_PREV || op == AURA_OP_DELTA_DIFF) {
            seed0[i] = br_sv(&r);
        } else if (op == AURA_OP_FLIP) {
            seed0[i] = br_u8(&r);
            if (seed0[i] > 1) goto fail;
        } else if (op == AURA_OP_GRID) {
            seed0[i] = br_sv(&r);
            if (n >= 2) seed1[i] = br_sv(&r);
        } else if (op == AURA_OP_FOLLOW) {
            uint8_t f = br_u8(&r);
            if (r.err || f > FOLLOW_FLAGS || (f >= FOLLOW_GAPS && sl->ref_a == AURA_NO_COLUMN)) goto fail;
            fol_form[i] = f;
            if (f >= FOLLOW_GAPS) { seed1[i] = br_sv(&r); fol_down[i] = br_sv(&r); }
            seed0[i] = br_sv(&r);
            if (f == FOLLOW_CHANGES) seed1[i] = br_sv(&r);
            fol_m[i] = n - 1;
            if (f == FOLLOW_GAPS) {
                uint64_t m = br_uv(&r);
                if (r.err || m > (uint64_t)(n - 1)) goto fail; /* at most one exception per row after the first */
                fol_m[i] = (int64_t)m;
            }
        }
        if (op_has_ref_shift(op)) {
            int64_t k = br_sv(&r);
            if (k < -AURA_MAX_REF_SHIFT || k > AURA_MAX_REF_SHIFT) goto fail;
            ref_shift[i] = (int8_t)k;
        }
        if (op == AURA_OP_FLOAT_EXPR) {
            uint8_t e = br_u8(&r);
            if (r.err || e >= FEXPR_KERNELS || (e >= 4 && sl->ref_b == AURA_NO_COLUMN)) goto fail;
            fexpr_k[i] = e;
        }
        if (r.err) goto fail;
    }

    /* Phase 1 & 2: Unpack wanted/ancestor lanes and emit immediately while L2-hot; skip unused lanes in O(1)! */
    int depth8_built = 0; /* ctx_buf holds the block's DEPTH8 contexts */
    for (uint32_t i = 0; i < s->num_columns; i++) {
        const AuraColumn *sl = &s->columns[i];
        int64_t n   = (sl->axis == 0) ? n_parent : n_child;
        int64_t off = (sl->axis == 0) ? p_row0 : c_row0;

        if (!mask_has(exec_mask, i)) {
            const uint8_t *lane0 = r.p;
            if (i == 0 && ws->column_bytes) ws->column_bytes[s->num_columns] += r.p - buf;
            if (skip_lane(&r) < 0) goto fail;
            if (column_null_lane(sl) && state_ord[i] < 0 && (int)i != ladder_column && skip_lane(&r) < 0) goto fail;
            if ((sl->column_flags & AURA_COL_EXCEPTIONS) && sl->phys_kind != AURA_KIND_BYTES16 &&
                dec_exceptions(&r, ws, n, NULL, 1, sl->phys_kind == AURA_KIND_INT64 && !sl->text_form) < 0)
                goto fail;
            if (ws->column_bytes) ws->column_bytes[i] += r.p - lane0;
            continue;
        }

        if (sl->phys_kind == AURA_KIND_BYTES16) {
            uint64_t blen = br_uv(&r);
            if (r.err || blen > (uint64_t)(r.end - r.p)) goto fail;
            BufR sub = {r.p, r.p + blen, 0};
            r.p += blen;
            if (sl->column_flags & AURA_COL_NULLABLE) {
                uint8_t hn = br_u8(&sub);
                if (sub.err || hn > 1) goto fail;
                if (hn) {
                    int null_const = 0;
                    if (DEC_LANE_EX(&sub, res_buf, NULL, 0, NULL, 1, n, &null_const, NULL, DEC_F_NO_CONST_FILL) < 0)
                        goto fail;
                    if (out_cols && mask_has(want_mask, (uint32_t)i) && out_cols[i].nulls) {
                        if (null_const && n > 0) {
                            if (res_buf[0] == 0) emit_nulls_col(NULL, n, &out_cols[i], off);
                            else emit_all_nulls_col(n, &out_cols[i], off);
                        } else {
                            for (int64_t k = 0; k < n; k++) spc_buf[k] = (uint8_t)(res_buf[k] != 0);
                            emit_nulls_col(spc_buf, n, &out_cols[i], off);
                        }
                    }
                } else if (out_cols && mask_has(want_mask, (uint32_t)i)) {
                    emit_nulls_col(NULL, n, &out_cols[i], off);
                }
            } else if (out_cols && mask_has(want_mask, (uint32_t)i)) {
                emit_nulls_col(NULL, n, &out_cols[i], off);
            }
            if (out_cols && mask_has(want_mask, (uint32_t)i) && out_cols[i].data) {
                uint8_t *dst16 = (uint8_t *)out_cols[i].data + 16 * off;
                if (dec_lane_bytes16(&sub, dst16, n) < 0) goto fail;
                /* UUID text (1.6): the exception section closes the column's bytes */
                if (sl->column_flags & AURA_COL_EXCEPTIONS) {
                    int erc = dec_exceptions(&sub, ws, n, NULL, 0, 0);
                    if (erc == -2) { rc = AURA_ERR_NOMEM; goto fail; }
                    if (erc < 0) goto fail;
                    /* not into rc: every `goto fail` after this column must still report a damaged block */
                    erc = apply_text_exceptions(ws, (uint64_t)str_counts[i], &out_cols[i], off, n);
                    if (erc != AURA_OK) { rc = erc; goto fail; }
                }
                if (sub.p != sub.end) goto fail;
            }
            continue;
        }

        const int want_this    = (out_cols && mask_has(want_mask, (uint32_t)i) && out_cols[i].data != NULL);
        const uint8_t out_mode = want_this ? (out_cols[i].out_is_f64 & (OUT_NARROW | OUT_F64_BITS)) : 0;
        const int want_narrow_f32 = want_this && out_mode == (OUT_NARROW | AURA_OUT_F64) &&
                                    sl->phys_kind == AURA_KIND_FLOAT64 && sl->logical.type == AURA_T_FLOAT32;
        int nw_w = 0, nw_bits = 0;
        int64_t nw_lo = 0;
        const int want_narrow_int = want_this && out_mode == OUT_NARROW && sl->phys_kind == AURA_KIND_INT64 &&
                                    !(sl->column_flags & AURA_COL_EXCEPTIONS) && !sl->text_form &&
                                    narrow_int_spec(sl->logical.type, &nw_w, &nw_lo, &nw_bits);
        const int want_f64     = want_this && !want_narrow_int && !want_narrow_f32 &&
                                 ((out_cols[i].out_is_f64 & OUT_F64_BITS) != 0);
        const int needed_later = last_use[i] > (int32_t)i;

        /* Zero-copy direct decode into caller's int64 buffer when eligible!
           With places or INT64 exceptions, immediate emit overwrites ticks with final values, so keep ticks
           separate in scratch whenever a later column reads this column. */
        if (want_this && !want_f64 && !want_narrow_int && !want_narrow_f32 && sl->phys_kind == AURA_KIND_INT64 &&
            n > 0 && !(needed_later && (col_has_places(&fs->columns[i]) ||
                                        ((sl->column_flags & AURA_COL_EXCEPTIONS) && !sl->text_form)))) {
            col_i64[i] = (int64_t *)out_cols[i].data + off;
            col_direct[i] = 1;
        }

        int nctx = 1;
        /* the level contexts (DEPTH8) depend only on the counts and the snapshot flags: built once per block when
           several level lanes use them (the level numbers and the sizes of a book) */
        const int depth8 = sl->axis == 1 && sl->ctx_mode == AURA_CTX_DEPTH8 && s->num_groups > 0;
        if (depth8 && depth8_built) nctx = ctx_count_for_mode(AURA_CTX_DEPTH8);
        else {
            build_column_ctx(s, i, n_parent, n_child, col_i64, gc_local, snap_column, ctx_buf, &nctx);
            depth8_built = depth8 ? nctx > 1 : (nctx > 1 ? 0 : depth8_built); /* no context: ctx_buf untouched */
        }

        const int fol_direct_str =
            want_this && sl->phys_kind == AURA_KIND_STR && !needed_later &&
            sl->pred_op == AURA_OP_FOLLOW && fol_form[i] == FOLLOW_CHANGES &&
            !(sl->column_flags & (AURA_COL_OMIT_WHEN_ZERO | AURA_COL_EXCEPTIONS));
        const int skip_col_alloc =
            fol_direct_str ||
            (want_this && sl->phys_kind == AURA_KIND_BOOL && !needed_later && sl->pred_op == AURA_OP_FLIP &&
             !(sl->column_flags & (AURA_COL_OMIT_WHEN_ZERO | AURA_COL_EXCEPTIONS))) ||
            (state_ord[i] >= 0 && !keep_state_col[state_ord[i]]) ||
            ((int)i == ladder_column && s->num_groups > 0 && !px_needed);
        if (!col_i64[i] && !skip_col_alloc) {
            col_i64[i] = alloc_col_slot(ws, i, n, col_slot_busy, col_slot, nc);
            if (!col_i64[i]) { rc = AURA_ERR_NOMEM; goto fail; }
        }

        /* The level lane (7.5): level numbers from their residuals, checked once, narrowed for the replay; the
           prices only when they are read (one table lookup per row) */
        if ((int)i == ladder_column && s->num_groups > 0) {
            int64_t lneed = (n < 65536 ? 65536 : n) + 16;
            if (ws->ladder_cap < lneed) {
                int64_t *lp = (int64_t *)realloc(ws->ladder_res, sizeof(int64_t) * (size_t)lneed);
                if (!lp) { rc = AURA_ERR_NOMEM; goto fail; }
                ws->ladder_res = lp;
                ws->ladder_cap = lneed;
            }
            const int use_fused = lay.mode == 2 && s->num_groups == 2 && book_dir(s, 0) < 0 &&
                                  book_dir(s, 1) > 0 && lay.T < (1LL << 31);
            const int64_t l64_need = use_fused ? ((lneed + 1) >> 1) : lneed;
            if (ws->lvl64_cap < l64_need) {
                int64_t *lp = (int64_t *)realloc(ws->lvl64, sizeof(int64_t) * (size_t)l64_need);
                if (!lp) { rc = AURA_ERR_NOMEM; goto fail; }
                ws->lvl64 = lp;
                ws->lvl64_cap = l64_need;
            }
            if ((use_fused || need_replay) && ws->idx_cap < lneed * 4) {
                void *lp = realloc(ws->lvl_idx, (size_t)lneed * 4);
                if (!lp) { rc = AURA_ERR_NOMEM; goto fail; }
                ws->lvl_idx = lp;
                ws->idx_cap = lneed * 4;
            }
            ladder_res = ws->ladder_res;
            if (DEC_LANE(&r, ladder_res, NULL, 0, nctx > 1 ? ctx_buf : NULL, nctx, n, NULL) < 0) goto fail;
            memset(ladder_res + n, 0, 8 * sizeof(int64_t));
            if (use_fused) {
                /* mode-2 two-sided book: replay indices straight from residuals, validated & narrowed in 2 passes
                   (lvl64 holds the 32-bit running sums); also unlocked for px_needed via mirrored level table */
                if (book_lvl_fused(&lay, ladder_res, gc_local, n_parent, n, (uint32_t *)ws->lvl64, ws->lvl_idx) < 0) goto fail;
                if (px_needed) {
                    if (want_this && want_f64 && !needed_later && !(sl->column_flags & AURA_COL_EXCEPTIONS) &&
                        sl->scale != 255 && !col_null[i] && lay.T > 0) {
                        if (ws->tab_f64_cap < lay.T) {
                            double *tp = (double *)realloc(ws->lvl_tab_f64, sizeof(double) * (size_t)lay.T);
                            if (!tp) { rc = AURA_ERR_NOMEM; goto fail; }
                            ws->lvl_tab_f64 = tp;
                            ws->tab_f64_cap = lay.T;
                        }
                        emit_f64_strip(ws->lvl_tab, lay.T, sl->scale, ws->lvl_tab_f64, 0, 0);
                        for (int64_t a = 0, b = lay.cnt[0] - 1; a < b; a++, b--) {
                            double t = ws->lvl_tab_f64[a]; ws->lvl_tab_f64[a] = ws->lvl_tab_f64[b]; ws->lvl_tab_f64[b] = t;
                        }
                        book_prices_f64_idx(ws->lvl_tab_f64, ws->lvl_idx, lay.wide, n, (double *)out_cols[i].data + off);
                        emit_nulls_col(NULL, n, &out_cols[i], off);
                        col_emitted[i] = 1;
                    } else {
                        for (int64_t a = 0, b = lay.cnt[0] - 1; a < b; a++, b--) {
                            int64_t t = ws->lvl_tab[a]; ws->lvl_tab[a] = ws->lvl_tab[b]; ws->lvl_tab[b] = t;
                        }
                        book_prices_idx(ws->lvl_tab, ws->lvl_idx, lay.wide, n, col_i64[i]);
                        if (need_replay) {
                            for (int64_t a = 0, b = lay.cnt[0] - 1; a < b; a++, b--) {
                                int64_t t = ws->lvl_tab[a]; ws->lvl_tab[a] = ws->lvl_tab[b]; ws->lvl_tab[b] = t;
                            }
                        }
                    }
                }
            } else {
                if (lay.mode == 2) {
                    book_lvl_lead(s, &lay, ladder_res, ws->lvl64, gc_local, n_parent, n);
                } else if (book_lvl_prev(s, &lay, ladder_res, ws->lvl64, gc_local, n_parent, n, ws->res_buf, ws->row_cap) < 0) {
                    rc = AURA_ERR_NOMEM; goto fail;
                }
                if (book_lvl_check(s->num_groups, &lay, ws->lvl64, gc_local, n_parent,
                                   need_replay ? ws->lvl_idx : NULL) < 0)
                    goto fail;
                if (px_needed) {
                    /* Convert the small level table (T prices) to double once and gather directly into caller
                       float64 output when no later column needs integer price ticks. */
                    if (want_this && want_f64 && !needed_later && !(sl->column_flags & AURA_COL_EXCEPTIONS) &&
                        sl->scale != 255 && !col_null[i] && lay.T > 0) {
                        if (ws->tab_f64_cap < lay.T) {
                            double *tp = (double *)realloc(ws->lvl_tab_f64, sizeof(double) * (size_t)lay.T);
                            if (!tp) { rc = AURA_ERR_NOMEM; goto fail; }
                            ws->lvl_tab_f64 = tp;
                            ws->tab_f64_cap = lay.T;
                        }
                        emit_f64_strip(ws->lvl_tab, lay.T, sl->scale, ws->lvl_tab_f64, 0, 0);
                        book_prices_f64(ws->lvl_tab_f64, ws->lvl64, n, (double *)out_cols[i].data + off);
                        emit_nulls_col(NULL, n, &out_cols[i], off);
                        col_emitted[i] = 1;
                    } else {
                        book_prices(ws->lvl_tab, ws->lvl64, n, col_i64[i]);
                    }
                }
            }
        } else if (state_ord[i] >= 0) {
            int sc = state_ord[i];
            int64_t sneed = n < 262144 ? 262144 : n;
            if (ws->state_cap[sc] < sneed) {
                int64_t *sr = (int64_t *)realloc(ws->state_res[sc], sizeof(int64_t) * (size_t)sneed);
                /* the kinds, then room for pass 1's second selector per row (book_sizes_t) */
                uint8_t *ss = (uint8_t *)realloc(ws->state_spc[sc], 2 * (size_t)sneed);
                if (!sr || !ss) {
                    if (sr) ws->state_res[sc] = sr;
                    if (ss) ws->state_spc[sc] = ss;
                    rc = AURA_ERR_NOMEM; goto fail;
                }
                ws->state_res[sc] = sr; ws->state_spc[sc] = ss;
                ws->state_cap[sc] = sneed;
            }
            state_res[sc] = ws->state_res[sc];
            state_spc[sc] = ws->state_spc[sc];
            if (DEC_LANE(&r, state_res[sc], state_spc[sc], 3, nctx > 1 ? ctx_buf : NULL, nctx, n, NULL) < 0) goto fail;
        } else if ((sl->column_flags & AURA_COL_OMIT_WHEN_ZERO) && sl->cond_column < i && col_i64[sl->cond_column]) {
            const int64_t *cv = col_i64[sl->cond_column];
            const uint8_t *cn = col_null[sl->cond_column];
            int64_t act = 0;
            if (omit_dense[i]) act = n;
            else for (int64_t k = 0; k < n; k++)
                if ((!cn || !cn[k]) && cv[k] != 0) act++;
            int has_spec = 0;
            if (DEC_LANE_EX(&r, res_buf, spc_buf, 1, NULL, 1, act, NULL, &has_spec, 0) < 0) goto fail;
            if (has_spec && (sl->column_flags & AURA_COL_NULLABLE) && act > 0 && memchr(spc_buf, 1, (size_t)act)) {
                col_null[i] = alloc_null_slot(ws, i, n, null_slot_busy, null_slot, nc);
                if (!col_null[i]) { rc = AURA_ERR_NOMEM; goto fail; }
            }
            uint8_t *nl_out = col_null[i];
            int64_t p = 0;
            int64_t *xv = col_i64[i];
            for (int64_t k = 0; k < n; k++) {
                if (!omit_dense[i] && ((cn && cn[k]) || cv[k] == 0)) {
                    if (nl_out) nl_out[k] = 0;
                    xv[k] = 0;
                } else {
                    if (has_spec && spc_buf[p]) {
                        if (nl_out) nl_out[k] = 1;
                        xv[k] = 0;
                    } else {
                        if (nl_out) nl_out[k] = 0;
                        int64_t val = res_buf[p];
                        if (sl->pred_op == AURA_OP_DIFF && sl->ref_a < i && col_i64[sl->ref_a])
                            val = wadd(scale10(col_i64[sl->ref_a][k], ref_shift[i]), val);
                        else if (shift_active[i])
                            val = wadd(val, 1);
                        xv[k] = val;
                    }
                    p++;
                }
            }
        } else {
            /* Standard causal predictors */
            uint8_t op = sl->pred_op;
            int64_t *xv = col_i64[i];
            int is_const = 0;

            if (column_null_lane(sl)) {
                int null_const = 0;
                if (DEC_LANE_EX(&r, res_buf, NULL, 0, NULL, 1, n, &null_const, NULL, DEC_F_NO_CONST_FILL) < 0) goto fail;
                if (null_const && n > 0) {
                    if ((uint64_t)res_buf[0] > 1) goto fail;
                    if (res_buf[0] == 0) {
                        col_null[i] = NULL; /* no null in this block: skip res_buf fill + null slot alloc */
                    } else {
                        col_null[i] = alloc_null_slot(ws, i, n, null_slot_busy, null_slot, nc);
                        if (!col_null[i]) { rc = AURA_ERR_NOMEM; goto fail; }
                        memset(col_null[i], 1, (size_t)n);
                    }
                } else if (n > 0) {
                    col_null[i] = alloc_null_slot(ws, i, n, null_slot_busy, null_slot, nc);
                    if (!col_null[i]) { rc = AURA_ERR_NOMEM; goto fail; }
                    uint64_t bad = 0;
                    uint8_t any = 0;
                    for (int64_t k = 0; k < n; k++) {
                        uint64_t v = (uint64_t)res_buf[k];
                        bad |= v;
                        col_null[i][k] = (uint8_t)v;
                        any |= (uint8_t)v;
                    }
                    if (bad >> 1) goto fail;
                    if (!any) {
                        col_null[i] = NULL;
                        null_slot_busy[null_slot[i]] = 0;
                        null_slot[i] = -1;
                    }
                }
            }

            if (op == AURA_OP_RAW) {
                const int raw_null = (sl->column_flags & AURA_COL_NULLABLE) != 0;
                int has_spec = 0;
                if (DEC_LANE_EX(&r, xv, spc_buf, 1, nctx > 1 ? ctx_buf : NULL, nctx, n, &is_const, &has_spec, 0) < 0)
                    goto fail;
                if (raw_null) {
                    if (is_const == 2) { /* all-null L_CONST: xv is already 0 */
                        if (want_this && !needed_later && !(sl->column_flags & AURA_COL_EXCEPTIONS) &&
                            !sl->text_form && (col_direct[i] || want_f64 || want_narrow_f32 || want_narrow_int)) {
                            if (want_narrow_f32) {
                                uint32_t *dst32 = (uint32_t *)out_cols[i].data + off;
                                uint32_t nan32 = simd_f64_to_f32_bits(NAN);
                                for (int64_t k = 0; k < n; k++) dst32[k] = nan32;
                            } else if (want_narrow_int) {
                                if (n) memset((uint8_t *)out_cols[i].data + (size_t)nw_w * (size_t)off, 0,
                                              (size_t)nw_w * (size_t)n);
                            } else if (want_f64) {
                                double *dst = (double *)out_cols[i].data + off;
                                for (int64_t k = 0; k < n; k++) dst[k] = NAN;
                            }
                            emit_all_nulls_col(n, &out_cols[i], off);
                            col_emitted[i] = 1;
                        } else {
                            col_null[i] = alloc_null_slot(ws, i, n, null_slot_busy, null_slot, nc);
                            if (!col_null[i]) { rc = AURA_ERR_NOMEM; goto fail; }
                            if (n) memset(col_null[i], 1, (size_t)n);
                        }
                    } else if (!has_spec || !memchr(spc_buf, 1, (size_t)n)) {
                        col_null[i] = NULL; /* no null in this block (the one special code of the lane is 1) */
                    } else {
                        null_fill(xv, spc_buf, n, 1); /* the stored value under a null (SPEC 4.4) */
                        if (want_this && col_direct[i] && !needed_later &&
                            !(sl->column_flags & AURA_COL_EXCEPTIONS) && !sl->text_form) {
                            if (check_narrow_col(sl, &out_cols[i], off, n) != AURA_OK) { rc = AURA_ERR_CORRUPT; goto fail; }
                            emit_nulls_col(spc_buf, n, &out_cols[i], off);
                            col_emitted[i] = 1;
                        } else {
                            col_null[i] = alloc_null_slot(ws, i, n, null_slot_busy, null_slot, nc);
                            if (!col_null[i]) { rc = AURA_ERR_NOMEM; goto fail; }
                            memcpy(col_null[i], spc_buf, (size_t)n);
                        }
                    }
                }
            } else if (op == AURA_OP_STEP) {
                if (n > 1 && DEC_LANE_EX(&r, xv + 1, NULL, 0, nctx > 1 ? ctx_buf : NULL, nctx, n - 1, &is_const,
                                         NULL, DEC_F_NO_CONST_FILL) < 0) goto fail;
                else if (n <= 1 && skip_lane(&r) < 0) goto fail; /* the encoder writes a lane even for 0 rows */
                if (n > 0) simd_prefix_sum_i64(xv, n, seed0[i], is_const);
            } else if (op == AURA_OP_GRID) {
                if (n > 2 && DEC_LANE_EX(&r, res_buf, NULL, 0, nctx > 1 ? ctx_buf : NULL, nctx, n - 2, &is_const,
                                         NULL, DEC_F_NO_CONST_FILL) < 0) goto fail;
                else if (n <= 2 && skip_lane(&r) < 0) goto fail;
                if (n >= 1) xv[0] = seed0[i];
                if (n >= 2) xv[1] = seed1[i];
                if (n > 2 && is_const) {
                    int64_t c0 = res_buf[0];
                    if (c0 == 0) {
                        /* Fixed-interval grid (d2 == 0): pure constant step ramp! */
                        int64_t step = wdiff(seed1[i], seed0[i]);
                        xv[1] = step;
                        simd_prefix_sum_i64(xv, n, seed0[i], 1);
                    } else {
                        int64_t d1 = wdiff(seed1[i], seed0[i]);
                        for (int64_t k = 2; k < n; k++) {
                            d1 = wadd(d1, c0);
                            xv[k] = wadd(xv[k - 1], d1);
                        }
                    }
                } else {
                    int64_t d1 = n >= 2 ? wdiff(seed1[i], seed0[i]) : 0;
                    for (int64_t k = 2; k < n; k++) {
                        d1 = wadd(d1, res_buf[k - 2]);
                        xv[k] = wadd(xv[k - 1], d1);
                    }
                }
            } else if (op == AURA_OP_SIGNED_STEP) {
                if (n > 1 && DEC_LANE(&r, res_buf, NULL, 0, nctx > 1 ? ctx_buf : NULL, nctx, n - 1, NULL) < 0) goto fail;
                else if (n <= 1 && skip_lane(&r) < 0) goto fail;
                if (n > 0) xv[0] = seed0[i];
                const int64_t *restrict sd = col_i64[sl->ref_a];
                int64_t acc = seed0[i];
                for (int64_t k = 1; k < n; k++) {
                    uint64_t neg = 0ULL - (uint64_t)(sd[k] != 0);
                    int64_t d = (int64_t)(((uint64_t)res_buf[k - 1] ^ neg) - neg);
                    acc = wadd(acc, d);
                    xv[k] = acc;
                }
            } else if (op == AURA_OP_FLIP) {
                if (n > 1 && DEC_LANE_EX(&r, res_buf + 1, NULL, 0, nctx > 1 ? ctx_buf : NULL, nctx, n - 1, &is_const,
                                         NULL, DEC_F_NO_CONST_FILL) < 0) goto fail;
                else if (n <= 1 && skip_lane(&r) < 0) goto fail;
                if (is_const && n > 1 && res_buf[1] != 0)
                    for (int64_t k = 2; k < n; k++) res_buf[k] = res_buf[1];
                if (want_this && sl->phys_kind == AURA_KIND_BOOL && !needed_later &&
                    !(sl->column_flags & (AURA_COL_OMIT_WHEN_ZERO | AURA_COL_EXCEPTIONS))) {
                    /* straight into the caller's buffer, as bytes or as a bitmap */
                    int want_bmap = (out_cols[i].out_is_f64 & AURA_OUT_BITMAP_VALS) && ((off & 7) == 0);
                    if (n == 0) {
                        /* nothing to produce */
                    } else if (is_const && n > 1 && res_buf[1] == 0) {
                        int v0 = (int)(seed0[i] & 1);
                        if (want_bmap) pack_u8_to_bitmap(NULL, n, (uint8_t *)out_cols[i].data + (off >> 3), v0, 0);
                        else memset((uint8_t *)out_cols[i].data + off, v0, (size_t)n);
                    } else if (n == 1) {
                        uint8_t v0 = (uint8_t)(seed0[i] & 1);
                        if (want_bmap) ((uint8_t *)out_cols[i].data)[off >> 3] = v0;
                        else ((uint8_t *)out_cols[i].data)[off] = v0;
                    } else {
                        if (want_bmap) {
                            res_buf[0] = seed0[i] & 1;
                            simd_prefix_xor_bitmap(res_buf, (uint8_t *)out_cols[i].data + (off >> 3), n);
                        } else {
                            simd_prefix_xor_u8(res_buf, (uint8_t *)out_cols[i].data + off, n, (uint8_t)seed0[i]);
                        }
                    }
                    emit_nulls_col(col_null[i], n, &out_cols[i], off);
                    col_emitted[i] = 1;
                } else if (n == 0) {
                    /* nothing to produce */
                } else if (is_const && n > 1 && res_buf[1] == 0) {
                    int64_t v0 = seed0[i] & 1;
                    for (int64_t k = 0; k < n; k++) xv[k] = v0;
                } else {
                    /* Fast VPCLMULQDQ + VPSHUFB / NEON prefix-XOR into spc_buf, then widen/emit */
                    simd_prefix_xor_u8(res_buf, spc_buf, n, (uint8_t)seed0[i]);
                    for (int64_t k = 0; k < n; k++) xv[k] = spc_buf[k];
                }
            } else if (op == AURA_OP_DIFF) {
                const int diff_null = (sl->column_flags & AURA_COL_NULLABLE) != 0;
                int has_spec = 0;
                if (DEC_LANE_EX(&r, res_buf, spc_buf, 1, nctx > 1 ? ctx_buf : NULL, nctx, n, &is_const,
                                &has_spec, DEC_F_NO_CONST_FILL) < 0) goto fail;
                const int64_t *restrict va = col_i64[sl->ref_a];
                if (is_const == 1 && n > 0) {
                    int64_t c0 = res_buf[0];
                    if (ref_shift[i] == 0) {
                        if (c0 == 0) memcpy(xv, va, sizeof(int64_t) * (size_t)n);
                        else for (int64_t k = 0; k < n; k++) xv[k] = wadd(va[k], c0);
                    } else {
                        int ks = ref_shift[i];
                        for (int64_t k = 0; k < n; k++) xv[k] = wadd(scale10(va[k], ks), c0);
                    }
                } else {
                    int any_null = diff_null && has_spec && (is_const == 2 || memchr(spc_buf, 1, (size_t)n) != NULL);
                    if (is_const == 2 && any_null) {
                        if (n) memset(xv, 0, sizeof(int64_t) * (size_t)n);
                        col_null[i] = alloc_null_slot(ws, i, n, null_slot_busy, null_slot, nc);
                        if (!col_null[i]) { rc = AURA_ERR_NOMEM; goto fail; }
                        if (n) memset(col_null[i], 1, (size_t)n);
                    } else {
                        if (ref_shift[i] == 0) {
                            for (int64_t k = 0; k < n; k++) xv[k] = wadd(va[k], res_buf[k]);
                        } else {
                            int ks = ref_shift[i];
                            for (int64_t k = 0; k < n; k++) xv[k] = wadd(scale10(va[k], ks), res_buf[k]);
                        }
                        if (any_null) {
                            col_null[i] = alloc_null_slot(ws, i, n, null_slot_busy, null_slot, nc);
                            if (!col_null[i]) { rc = AURA_ERR_NOMEM; goto fail; }
                            memcpy(col_null[i], spc_buf, (size_t)n);
                            null_fill(xv, col_null[i], n, 1);
                        }
                    }
                }
            } else if (op == AURA_OP_DIFF_PREV) {
                if (n > 1 && DEC_LANE(&r, res_buf, NULL, 0, nctx > 1 ? ctx_buf : NULL, nctx, n - 1, NULL) < 0) goto fail;
                else if (n <= 1 && skip_lane(&r) < 0) goto fail;
                if (n > 0) xv[0] = seed0[i];
                const int64_t *restrict va = col_i64[sl->ref_a];
                if (ref_shift[i] == 0) {
                    for (int64_t k = 1; k < n; k++) xv[k] = wadd(va[k - 1], res_buf[k - 1]);
                } else {
                    int ks = ref_shift[i];
                    for (int64_t k = 1; k < n; k++) xv[k] = wadd(scale10(va[k - 1], ks), res_buf[k - 1]);
                }
            } else if (op == AURA_OP_CLAMP_HI) {
                if (DEC_LANE(&r, res_buf, NULL, 0, nctx > 1 ? ctx_buf : NULL, nctx, n, NULL) < 0) goto fail;
                const int64_t *restrict va = col_i64[sl->ref_a], *restrict vb = col_i64[sl->ref_b];
                if (ref_shift[i] == 0) {
                    for (int64_t k = 0; k < n; k++) xv[k] = wadd(va[k] > vb[k] ? va[k] : vb[k], res_buf[k]);
                } else {
                    int ks = ref_shift[i];
                    for (int64_t k = 0; k < n; k++) xv[k] = wadd(scale10(va[k] > vb[k] ? va[k] : vb[k], ks), res_buf[k]);
                }
            } else if (op == AURA_OP_CLAMP_LO) {
                if (DEC_LANE(&r, res_buf, NULL, 0, nctx > 1 ? ctx_buf : NULL, nctx, n, NULL) < 0) goto fail;
                const int64_t *restrict va = col_i64[sl->ref_a], *restrict vb = col_i64[sl->ref_b];
                if (ref_shift[i] == 0) {
                    for (int64_t k = 0; k < n; k++) xv[k] = wdiff(va[k] < vb[k] ? va[k] : vb[k], res_buf[k]);
                } else {
                    int ks = ref_shift[i];
                    for (int64_t k = 0; k < n; k++) xv[k] = wdiff(scale10(va[k] < vb[k] ? va[k] : vb[k], ks), res_buf[k]);
                }
            } else if (op == AURA_OP_PRODUCT) {
                if (DEC_LANE_EX(&r, res_buf, NULL, 0, nctx > 1 ? ctx_buf : NULL, nctx, n, &is_const,
                                NULL, DEC_F_NO_CONST_FILL) < 0) goto fail;
                const int64_t *restrict va = col_i64[sl->ref_a], *restrict vb = col_i64[sl->ref_b];
                int eff_shift = (int)s->columns[sl->ref_a].scale + (int)s->columns[sl->ref_b].scale - (int)sl->scale - ref_shift[i];
                if (is_const && n > 0) {
                    int64_t c0 = res_buf[0];
                    if (c0 == 0) {
                        for (int64_t k = 0; k < n; k++) xv[k] = eval_product_pred(va[k], vb[k], eff_shift);
                    } else {
                        for (int64_t k = 0; k < n; k++) xv[k] = wadd(eval_product_pred(va[k], vb[k], eff_shift), c0);
                    }
                } else {
                    for (int64_t k = 0; k < n; k++)
                        xv[k] = wadd(eval_product_pred(va[k], vb[k], eff_shift), res_buf[k]);
                }
            } else if (op == AURA_OP_KEY_STEP || op == AURA_OP_KEY_STATE) {
                int kst = op == AURA_OP_KEY_STATE;
                if (DEC_LANE(&r, res_buf, kst ? spc_buf : NULL, kst ? 3 : 0, nctx > 1 ? ctx_buf : NULL, nctx, n, NULL) < 0)
                    goto fail;
                int krc = key_rebuild(ws, op, xv, col_i64[sl->ref_a], n, res_buf, spc_buf);
                if (krc == -2) { rc = AURA_ERR_NOMEM; goto fail; }
            } else if (op == AURA_OP_DELTA_DIFF) {
                if (n > 1 && DEC_LANE_EX(&r, xv + 1, NULL, 0, nctx > 1 ? ctx_buf : NULL, nctx, n - 1, &is_const,
                                         NULL, DEC_F_NO_CONST_FILL) < 0) goto fail;
                else if (n <= 1 && skip_lane(&r) < 0) goto fail;
                if (n == 1) {
                    xv[0] = seed0[i];
                } else if (n > 1) {
                    const int64_t *restrict va = col_i64[sl->ref_a];
                    int ks = ref_shift[i];
                    simd_prefix_sum_i64(xv, n, wdiff(seed0[i], scale10(va[0], ks)), is_const);
                    if (ks == 0) {
                        for (int64_t k = 0; k < n; k++) xv[k] = wadd(xv[k], va[k]);
                    } else if (ks > 0) {
                        uint64_t mul = P10U[ks];
                        for (int64_t k = 0; k < n; k++) xv[k] = wadd(xv[k], (int64_t)((uint64_t)va[k] * mul));
                    } else {
                        for (int64_t k = 0; k < n; k++) xv[k] = wadd(xv[k], scale10(va[k], ks));
                    }
                }
            } else if (op == AURA_OP_FOLLOW) {
                uint8_t f = fol_form[i];
                int64_t items = fol_m[i];
                const uint8_t *lctx = (f != FOLLOW_GAPS && nctx > 1) ? ctx_buf : NULL;
                int lnctx = f != FOLLOW_GAPS ? nctx : 1;
                int64_t *dst = f == FOLLOW_STEPS ? xv + 1 : (f == FOLLOW_CHANGES ? res_buf + 1 : res_buf);
                int fl_fol = (f == FOLLOW_STEPS || f == FOLLOW_CHANGES) ? DEC_F_NO_CONST_FILL : 0;
                if (items > 0 && DEC_LANE_EX(&r, dst, NULL, 0, lctx, lnctx, items, &is_const, NULL, fl_fol) < 0)
                    goto fail;
                else if (items <= 0 && skip_lane(&r) < 0) goto fail; /* the encoder writes a lane even for 0 items */
                if (f == FOLLOW_CHANGES && items > 0 && is_const && res_buf[1] != 0)
                    for (int64_t k = 2; k <= items; k++) res_buf[k] = res_buf[1];
                if (f == FOLLOW_STEPS) {
                    simd_prefix_sum_i64(xv, n, seed0[i], items > 0 && is_const);
                } else if (f == FOLLOW_CHANGES) {
                    /* two values: a change swaps them. The parity of the changes up to each row is the prefix
                       XOR of FLIP's kernel; then a select per row */
                    const int64_t v0 = seed0[i], v1 = seed1[i];
                    if (fol_direct_str && !col_null[i]) {
                        int32_t *dst32 = (int32_t *)out_cols[i].data + off;
                        uint64_t lim = (uint64_t)str_counts[i];
                        if (n == 0) {
                            /* nothing to produce */
                        } else if (items > 0 && is_const && res_buf[1] == 0) {
                            if ((uint64_t)v0 >= lim) goto fail;
                            int32_t d0 = (int32_t)v0;
                            for (int64_t k = 0; k < n; k++) dst32[k] = d0;
                        } else {
                            simd_prefix_xor_u8(res_buf, spc_buf, n, 0);
                            if ((uint64_t)v0 >= lim) goto fail;
                            if ((uint64_t)v1 >= lim && memchr(spc_buf, 1, (size_t)n)) goto fail;
                            int32_t d0 = (int32_t)v0, d1 = (int32_t)v1;
                            for (int64_t k = 0; k < n; k++) dst32[k] = spc_buf[k] ? d1 : d0;
                        }
                        emit_nulls_col(NULL, n, &out_cols[i], off);
                        col_emitted[i] = 1;
                    } else {
                        if (!xv) {
                            xv = col_i64[i] = alloc_col_slot(ws, i, n, col_slot_busy, col_slot, nc);
                            if (!xv) { rc = AURA_ERR_NOMEM; goto fail; }
                        }
                        if (items > 0 && is_const && res_buf[1] == 0) {
                            for (int64_t k = 0; k < n; k++) xv[k] = v0;
                        } else {
                            simd_prefix_xor_u8(res_buf, spc_buf, n, 0);
                            for (int64_t k = 0; k < n; k++) xv[k] = spc_buf[k] ? v1 : v0;
                        }
                    }
                } else {
                    /* the rule from the reference's moves; flag[k] marks the rows where it fails */
                    uint8_t *flag = spc_buf;
                    if (f == FOLLOW_FLAGS) {
                        for (int64_t k = 1; k < n; k++) flag[k] = (uint8_t)(res_buf[k - 1] & 1);
                    } else {
                        memset(flag, 0, (size_t)n);
                        int64_t row = 0;
                        for (int64_t e = 0; e < items; e++) {
                            int64_t room = n - 2 - row; /* the largest gap that keeps the row inside the block */
                            if (room < 0 || (uint64_t)res_buf[e] > (uint64_t)room) goto fail;
                            row += 1 + res_buf[e];
                            flag[row] = 1;
                        }
                    }
                    xv[0] = seed0[i];
                    follow_fill(xv, col_i64[sl->ref_a], n, flag, seed1[i], fol_down[i]);
                }
            } else if (op == AURA_OP_FLOAT_EXPR) {
                if (DEC_LANE(&r, res_buf, NULL, 0, nctx > 1 ? ctx_buf : NULL, nctx, n, NULL) < 0) goto fail;
                const AuraColumn *sa = &s->columns[sl->ref_a], *sb = sl->ref_b != AURA_NO_COLUMN ? &s->columns[sl->ref_b] : NULL;
                const int64_t *va = col_i64[sl->ref_a], *vb = sb ? col_i64[sl->ref_b] : NULL;
                fexpr_block(sl, fexpr_k[i], sa, va, sb, vb, n, res_buf, xv);
            }
            if (sl->column_flags & AURA_COL_EXCEPTIONS) {
                int erc = dec_exceptions(&r, ws, n, col_null[i], 0, sl->phys_kind == AURA_KIND_INT64 && !sl->text_form);
                if (erc == -2) { rc = AURA_ERR_NOMEM; goto fail; }
                if (erc < 0) goto fail;
            }
        }

        /* Emit non-state column immediately while its decoded int64 buffer is hot in L2 cache */
        if (state_ord[i] < 0 && want_this && !col_emitted[i]) {
            int erc = emit_column(s, fs, str_counts, ws, i, n, off, col_i64, col_null, col_direct,
                                  spc_buf, out_cols, use_nt);
            if (erc != AURA_OK) { rc = erc; goto fail; }
            col_emitted[i] = 1;
        }

        /* The replay (7.6), once the last state column the read needs is decoded */
        if (need_replay && (int)i == last_needed_state) {
            if (dsink && dsink->out_ts && s->ts_column >= 0 && col_i64[s->ts_column])
                memcpy(dsink->out_ts + p_row0, col_i64[s->ts_column], sizeof(int64_t) * (size_t)n_parent);
            if (dsink && dsink->out_ts_nulls) {
                if (s->ts_column >= 0 && col_null[s->ts_column])
                    memcpy(dsink->out_ts_nulls + p_row0, col_null[s->ts_column], (size_t)n_parent);
                else
                    memset(dsink->out_ts_nulls + p_row0, 0, (size_t)n_parent);
            }
            BookJob J;
            memset(&J, 0, sizeof(J));
            J.L = &lay;
            J.tab = ws->lvl_tab;
            J.idx = ws->lvl_idx;
            J.n_parent = n_parent;
            J.n_child = n_child;
            J.S = n_state_cols;
            J.val = ws->bk_val;
            J.view = depth_view ? dsink : NULL;
            J.p_row0 = p_row0;
            J.c_row0 = c_row0;
            J.rep = dsink ? dsink->replay : NULL;
            J.blk = ws->cur_block;
            if (ws->mrows_cap < n_parent + 1) {
                int64_t *nb = (int64_t *)realloc(ws->msg_rows, sizeof(int64_t) * (size_t)(n_parent + 1));
                if (!nb) { rc = AURA_ERR_NOMEM; goto fail; }
                ws->msg_rows = nb;
                ws->mrows_cap = n_parent + 1;
            }
            if (s->num_groups == 2) {
                int64_t *restrict mr = ws->msg_rows;
                const int64_t *restrict g0 = gc_local[0], *restrict g1 = gc_local[1];
                for (int64_t m = 0; m < n_parent; m++) mr[m] = g0[m] + g1[m];
            } else if (s->num_groups == 1) {
                memcpy(ws->msg_rows, gc_local[0], sizeof(int64_t) * (size_t)n_parent);
            } else {
                memset(ws->msg_rows, 0, sizeof(int64_t) * (size_t)n_parent);
                for (int g = 0; g < s->num_groups; g++)
                    for (int64_t m = 0; m < n_parent; m++) ws->msg_rows[m] += gc_local[g][m];
            }
            J.mrows = ws->msg_rows;
            const int64_t *snapv = (snap_column >= 0 && col_i64[snap_column]) ? col_i64[snap_column] : NULL;
            for (int64_t m = 0; snapv && m < n_parent && !J.snap; m++)
                if (snapv[m] != 0) J.snap = snapv;
            if (J.snap) {
                if (ws->stamp_cap < lay.T + 1) {
                    uint32_t *nb = (uint32_t *)realloc(ws->bk_stamp, sizeof(uint32_t) * (size_t)(lay.T + 1));
                    if (!nb) { rc = AURA_ERR_NOMEM; goto fail; }
                    ws->bk_stamp = nb;
                    ws->stamp_cap = lay.T + 1;
                }
                const int64_t rneed = lay.T + n_child + 1;
                if (ws->rest_cap < rneed) {
                    uint32_t *nb = (uint32_t *)realloc(ws->bk_rest, sizeof(uint32_t) * (size_t)rneed);
                    if (!nb) { rc = AURA_ERR_NOMEM; goto fail; }
                    ws->bk_rest = nb;
                    nb = (uint32_t *)realloc(ws->bk_clr, 2 * sizeof(uint32_t) * (size_t)rneed);
                    if (!nb) { rc = AURA_ERR_NOMEM; goto fail; }
                    ws->bk_clr = nb;
                    ws->rest_cap = rneed;
                }
                J.stamp = ws->bk_stamp;
                J.rest = ws->bk_rest;
                J.clr = ws->bk_clr;
            }
            if (J.view || J.rep) {
                /* the book of column 0, and for a replay read with several values the starting book of each */
                const int64_t vneed = (lay.T + 16) * (J.rep && J.rep->nv > 1 ? 1 + J.rep->nv : 1);
                if (ws->view_cap < vneed) {
                    int64_t *nb = (int64_t *)realloc(ws->bk_view, sizeof(int64_t) * (size_t)vneed);
                    if (!nb) { rc = AURA_ERR_NOMEM; goto fail; }
                    ws->bk_view = nb;
                    ws->view_cap = vneed;
                }
                J.bk = ws->bk_view;
                J.vstart = ws->bk_view + lay.T + 16;
                if (J.view && dsink->depth_k == 1) {
                    if (ws->sz32_cap < n_child + 8) {
                        uint32_t *nb = (uint32_t *)realloc(ws->sz32, sizeof(uint32_t) * (size_t)(n_child + 8));
                        if (!nb) { rc = AURA_ERR_NOMEM; goto fail; }
                        ws->sz32 = nb;
                        ws->sz32_cap = n_child + 8;
                    }
                    J.sz32 = ws->sz32;
                }
            }
            uint32_t rep_values = 0; /* the STATE columns that are values of a replay read */
            for (int j = 0; J.rep && j < J.rep->nv; j++) rep_values |= 1u << J.rep->vsc[j];
            for (int sc = 0; sc < n_state_cols; sc++) {
                /* column 0 decides what rests: it always runs */
                if (sc > 0 && !keep_state_col[sc] && !((rep_values >> sc) & 1)) continue;
                J.sres[sc] = state_res[sc];
                J.sspc[sc] = state_spc[sc];
                J.sspc1[sc] = state_spc[sc] + (n_child < 262144 ? 262144 : n_child);
                J.sout[sc] = keep_state_col[sc] ? col_i64[state_columns[sc]] : NULL;
            }
            if (!J.sres[0]) goto fail;
            if (depth_view && dsink->as_float) {
                int px_scale = s->columns[ladder_column].scale, qty_scale = s->columns[state_columns[0]].scale;
                uint8_t eff_px = (uint8_t)(px_scale <= 22 ? px_scale : 0);
                J.qty_scale = (uint8_t)(qty_scale <= 22 ? qty_scale : 0);
                if (lay.T > 0) {
                    if (ws->tab_f64_cap < lay.T) {
                        double *tp = (double *)realloc(ws->lvl_tab_f64, sizeof(double) * (size_t)lay.T);
                        if (!tp) { rc = AURA_ERR_NOMEM; goto fail; }
                        ws->lvl_tab_f64 = tp;
                        ws->tab_f64_cap = lay.T;
                    }
                    book_f64_from_i64(ws->lvl_tab, lay.T, eff_px, ws->lvl_tab_f64);
                    J.tab_f64 = ws->lvl_tab_f64;
                }
            }
            if (book_replay(&J) < 0) { rc = AURA_ERR_NOMEM; goto fail; }
            if (out_cols) {
                for (int sc = 0; sc < n_state_cols; sc++) {
                    uint32_t sidx = (uint32_t)state_columns[sc];
                    if (mask_has(want_mask, sidx) && !col_emitted[sidx] && out_cols[sidx].data) {
                        int erc = emit_column(s, fs, str_counts, ws, sidx, n_child, c_row0, col_i64, col_null,
                                              col_direct, spc_buf, out_cols, use_nt);
                        if (erc != AURA_OK) { rc = erc; goto fail; }
                        col_emitted[sidx] = 1;
                    }
                }
            }
        }

        /* Release scratch slots whose last consumer was this column (or earlier) */
        if (col_slot[i] >= 0 || null_slot[i] >= 0) {
            if (last_use[i] <= (int32_t)i) {
                if (col_slot[i] >= 0) { col_slot_busy[col_slot[i]] = 0; col_slot[i] = -1; }
                if (null_slot[i] >= 0) { null_slot_busy[null_slot[i]] = 0; null_slot[i] = -1; }
            } else {
                live_cols[n_live++] = (int32_t)i;
            }
        }
        for (int li = 0; li < n_live; ) {
            uint32_t k = (uint32_t)live_cols[li];
            if (last_use[k] <= (int32_t)i) {
                if (col_slot[k] >= 0) { col_slot_busy[col_slot[k]] = 0; col_slot[k] = -1; }
                if (null_slot[k] >= 0) { null_slot_busy[null_slot[k]] = 0; null_slot[k] = -1; }
                live_cols[li] = live_cols[--n_live];
            } else {
                li++;
            }
        }
    }

    if (r.err || (r.p != r.end && !ws->scan)) goto fail;
    ws->scan_len = r.p - buf; /* aura_repair: where the block ends */

    rc = AURA_OK;

fail:
#if defined(AURA_X86)
    if (use_nt && out_cols && isa() >= ISA_AVX2) nt_fence();
#endif
    return rc;
}
#undef DEC_LANE
#undef DEC_LANE_EX
#ifdef AURA_VARIANT
#undef check_narrow_col
#endif

#ifndef AURA_VARIANT
#if defined(AURA_X86)
/* decode_block compiled for AVX2 by the second pass of csrc/aura.c */
AURA_TGT_AVX2_PASS static int decode_block_avx2_pass(const AuraSchema *s, const int64_t *str_counts,
                                                     WorkerScratch *ws, const uint8_t *buf, int64_t len,
                                                     int64_t exp_parent, int64_t exp_child, int64_t child_before,
                                                     int64_t p_row0, int64_t c_row0, const AuraMask *exec_mask,
                                                     const AuraMask *want_mask, AuraColOut *out_cols,
                                                     int64_t **out_group_counts, const DepthSink *dsink, int use_nt);
#endif

/* decode_block of the instruction-set variant in use (AURA_ISA=scalar: the baseline pass) */
static int decode_block_isa(const AuraSchema *s, const int64_t *str_counts, WorkerScratch *ws, const uint8_t *buf,
                            int64_t len, int64_t exp_parent, int64_t exp_child, int64_t child_before,
                            int64_t p_row0, int64_t c_row0, const AuraMask *exec_mask, const AuraMask *want_mask,
                            AuraColOut *out_cols, int64_t **out_group_counts, const DepthSink *dsink, int use_nt) {
#if defined(AURA_X86)
    if (isa() >= ISA_AVX2)
        return decode_block_avx2_pass(s, str_counts, ws, buf, len, exp_parent, exp_child, child_before, p_row0,
                                      c_row0, exec_mask, want_mask, out_cols, out_group_counts, dsink, use_nt);
#endif
    return decode_block(s, str_counts, ws, buf, len, exp_parent, exp_child, child_before, p_row0, c_row0,
                        exec_mask, want_mask, out_cols, out_group_counts, dsink, use_nt);
}
#endif
