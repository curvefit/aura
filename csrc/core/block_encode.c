/* block_encode.c: block encoder: exceptions and encode_block.
   May call: util, lane_encode, book, schema, predictors, planner.
   docs/SPEC.md: 4.2-4.6. Included by the unity file csrc/aura.c. */

/* Encode one self-contained block (advancing the writer's book between blocks, 7.4, when the block holds a book) */
/* The exception section that ends the payload of an AURA_COL_EXCEPTIONS column (docs/SPEC.md 4.6).
   FLOAT64: the rows whose double is not bit for bit (double)tick / 10^scale, the value every reader
   computes from the tick. INT64: the rows whose 128-bit value does not fit int64.
     uv m; if m > 0: lane of m row gaps (row = previous row + 1 + gap, starting from -1),
                     lane of m deltas (FLOAT64: bits(value) - bits(grid value); INT64: low word - tick),
                     INT64 only: lane of m high words
   The tick lane keeps the nearest tick (the previous one when there is none), so predictors stay smooth. */
static int enc_int_exceptions(BufW *out, const AuraColIn *in, int64_t off, int64_t n, const int64_t *ticks,
                              const uint8_t *nulls, int profile) {
    const int64_t *lo = (in && in->data && !in->input_is_f64 && in->hi) ? (const int64_t *)in->data + off : NULL;
    const int64_t *hi = lo ? in->hi + off : NULL;
    int64_t m = 0;
    for (int64_t k = 0; lo && k < n; k++)
        if (!(nulls && nulls[k]) && hi[k] != (lo[k] >> 63)) m++;
    bw_uv(out, (uint64_t)m);
    if (m == 0) return out->err ? -1 : 0;
    int64_t *buf = (int64_t *)malloc(sizeof(int64_t) * 3 * (size_t)m);
    if (!buf) return -1;
    int64_t *gap = buf, *dlt = buf + m, *hw = buf + 2 * m, j = 0, prev = -1;
    for (int64_t k = 0; k < n; k++) {
        if ((nulls && nulls[k]) || hi[k] == (lo[k] >> 63)) continue;
        gap[j] = k - prev - 1;
        dlt[j] = wdiff(lo[k], ticks[k]);
        hw[j] = hi[k];
        prev = k;
        j++;
    }
    int rc = (enc_lane_int(out, gap, NULL, 0, NULL, 1, m, 0, profile) == 0 &&
              enc_lane_int(out, dlt, NULL, 0, NULL, 1, m, 0, profile) == 0 &&
              enc_lane_int(out, hw, NULL, 0, NULL, 1, m, 0, profile) == 0) ? 0 : -1;
    free(buf);
    return rc;
}

/* The exceptions of a places column (docs/SPEC.md 4.7): the rows whose value is not their tick at the block's places.
   The rest, value - tick * 10^z, is almost always within half a tick: lane of row gaps, lane of the rests' low words,
   lane of their high words less the sign of the low one (0 for a rest that fits int64). */
static int enc_places_exceptions(BufW *out, const AuraColIn *in, int64_t off, int64_t n, const int64_t *ticks, int z,
                                 const uint8_t *nulls, int profile) {
    if (n == 0) { bw_uv(out, 0); return 0; }
    const int64_t *lo = (const int64_t *)in->data + off, *hi = in->hi ? in->hi + off : NULL;
    const u128 mul = p10_128(z);
    int64_t m = 0, cap = 0, prev = -1, *buf = NULL;
    for (int pass = 0; pass < 2; pass++) {
        int64_t j = 0;
        for (int64_t k = 0; k < n; k++) {
            if (nulls && nulls[k]) continue;
            const u128 r = (u128)join128(lo[k], hi ? hi[k] : lo[k] >> 63) - (u128)ticks[k] * mul;
            if (!r) continue;
            if (pass) {
                buf[j] = k - prev - 1;
                buf[cap + j] = (int64_t)r;
                buf[2 * cap + j] = wdiff((int64_t)(uint64_t)(r >> 64), (int64_t)r >> 63);
                prev = k;
            }
            j++;
        }
        if (pass) break;
        m = cap = j;
        bw_uv(out, (uint64_t)m);
        if (m == 0) return out->err ? -1 : 0;
        if (!(buf = (int64_t *)malloc(sizeof(int64_t) * 3 * (size_t)m))) return -1;
    }
    int rc = 0;
    for (int l = 0; l < 3 && rc == 0; l++) rc = enc_lane_int(out, buf + l * cap, NULL, 0, NULL, 1, m, 0, profile);
    free(buf);
    return rc == 0 ? 0 : -1;
}

/* The places of the block's places columns, into the block's schema bs as their scales (4.7). The two references of a
   clamp are compared by their ticks: the one with fewer places takes the other's when its values fit. */
static int block_places(AuraSchema *bs, const AuraColIn *cols, int64_t n_parent, int64_t n_child, int64_t p_off,
                        int64_t c_off) {
    uint8_t fit[AURA_MAX_COLUMNS] = {0}; /* 0: not a places column (a fit of 0 places cannot be raised either) */
    for (uint32_t i = 0; i < bs->num_columns; i++) {
        AuraColumn *sl = &bs->columns[i];
        const int64_t n = sl->axis == 0 ? n_parent : n_child;
        if (!col_has_places(sl) || n == 0) continue;
        BlockPlaces bp;
        if (plan_block_places(sl, &cols[i], sl->axis == 0 ? p_off : c_off, n, &bp) < 0) return -1;
        sl->scale = bp.p;
        fit[i] = bp.fit;
    }
    for (uint32_t i = 0; i < bs->num_columns; i++) {
        const AuraColumn *sl = &bs->columns[i];
        if (sl->pred_op != AURA_OP_CLAMP_HI && sl->pred_op != AURA_OP_CLAMP_LO) continue;
        AuraColumn *a = &bs->columns[sl->ref_a], *b = &bs->columns[sl->ref_b];
        if (a->logical.dec_scale != b->logical.dec_scale) continue;
        if (a->scale < b->scale && b->scale <= fit[sl->ref_a]) a->scale = b->scale;
        else if (b->scale < a->scale && a->scale <= fit[sl->ref_b]) b->scale = a->scale;
    }
    return 0;
}

/* A column with a text form (1.6): the rows whose text is not of the form (in->hi[k] = id + 1, the id into the
   column's dictionary): uv m; if m > 0: lane of m row gaps, lane of m ids */
static int enc_text_exceptions(BufW *out, const AuraColIn *in, int64_t off, int64_t n, const uint8_t *nulls,
                               int profile) {
    const int64_t *hw = in && in->hi ? in->hi + off : NULL;
    int64_t m = 0;
    for (int64_t k = 0; hw && k < n; k++) m += !(nulls && nulls[k]) && hw[k] != 0;
    bw_uv(out, (uint64_t)m);
    if (m == 0) return out->err ? -1 : 0;
    int64_t *buf = (int64_t *)malloc(sizeof(int64_t) * 2 * (size_t)m);
    if (!buf) return -1;
    int64_t *gap = buf, *ids = buf + m, j = 0, prev = -1;
    for (int64_t k = 0; k < n; k++) {
        if ((nulls && nulls[k]) || hw[k] == 0) continue;
        gap[j] = k - prev - 1;
        ids[j] = hw[k] - 1;
        prev = k;
        j++;
    }
    int rc = (enc_lane_int(out, gap, NULL, 0, NULL, 1, m, 0, profile) == 0 &&
              enc_lane_int(out, ids, NULL, 0, NULL, 1, m, 0, profile) == 0) ? 0 : -1;
    free(buf);
    return rc;
}

static int enc_exceptions(BufW *out, const AuraColumn *sl, const AuraColIn *in, int64_t off, int64_t n,
                          const int64_t *ticks, const uint8_t *nulls, int profile) {
    if (sl->text_form) return enc_text_exceptions(out, in, off, n, nulls, profile);
    if (sl->phys_kind == AURA_KIND_INT64) return enc_int_exceptions(out, in, off, n, ticks, nulls, profile);
    int64_t m = 0;
    int64_t *gap = NULL, *dlt = NULL;
    const double *d = (in && in->data && in->input_is_f64) ? (const double *)in->data + off : NULL;
    double p10 = P10D[sl->scale <= 18 ? sl->scale : 0];
    for (int64_t k = 0; d && k < n; k++) {
        double back = (double)ticks[k] / p10;
        if (!(nulls && nulls[k]) && memcmp(&back, &d[k], sizeof(double)) != 0) m++;
    }
    bw_uv(out, (uint64_t)m);
    if (m == 0) return out->err ? -1 : 0;
    gap = (int64_t *)malloc(sizeof(int64_t) * (size_t)m);
    dlt = (int64_t *)malloc(sizeof(int64_t) * (size_t)m);
    int rc = -1;
    if (gap && dlt) {
        int64_t j = 0, prev = -1;
        for (int64_t k = 0; k < n; k++) {
            double back = (double)ticks[k] / p10;
            if ((nulls && nulls[k]) || memcmp(&back, &d[k], sizeof(double)) == 0) continue;
            uint64_t a, b;
            memcpy(&a, &d[k], 8);
            memcpy(&b, &back, 8);
            gap[j] = k - prev - 1;
            dlt[j] = (int64_t)(a - b);
            prev = k;
            j++;
        }
        if (enc_lane_int(out, gap, NULL, 0, NULL, 1, m, 0, profile) == 0 &&
            enc_lane_int(out, dlt, NULL, 0, NULL, 1, m, 0, profile) == 0) rc = 0;
    }
    free(gap);
    free(dlt);
    return rc;
}

/* Chunked L1-resident encoder counterpart of fexpr_block (predictors.c): converts references once per chunk
   and executes the exact same IEEE-754 ops in the exact same order (FP_CONTRACT OFF), skipping ap for e >= 4. */
static void fexpr_residuals(const AuraColumn *sl, int e, const AuraColumn *sa, const int64_t *va,
                            const AuraColumn *sb, const int64_t *vb, const int64_t *xv, int64_t n, int64_t *res) {
    double ad[FEXPR_CHUNK + 1], bd[FEXPR_CHUNK], pd[FEXPR_CHUNK];
    const int f32 = sl->phys_kind == AURA_KIND_INT64;
    const int need_prev = (e >= 1 && e <= 3);
    for (int64_t k0 = 0; k0 < n; k0 += FEXPR_CHUNK) {
        int64_t m = n - k0 < FEXPR_CHUNK ? n - k0 : FEXPR_CHUNK;
        if (need_prev) {
            if (k0) fexpr_values(sa, va + k0 - 1, 1, ad);
            else ad[0] = NAN;
        }
        fexpr_values(sa, va + k0, m, ad + 1);
        if (e >= 4) {
            if (vb) fexpr_values(sb, vb + k0, m, bd);
            else memset(bd, 0, sizeof(double) * (size_t)m);
        }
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
        const int64_t *x = xv + k0;
        int64_t *r = res + k0;
        if (f32) {
            for (int64_t k = 0; k < m; k++) {
                double p = pd[k] != pd[k] ? 0.0 : pd[k];
                float f = (float)p;
                uint32_t u;
                memcpy(&u, &f, 4);
                r[k] = wdiff((int64_t)ord32((uint32_t)x[k]), (int64_t)ord32(u));
            }
        } else {
            for (int64_t k = 0; k < m; k++) {
                double p = pd[k] != pd[k] ? 0.0 : pd[k];
                uint64_t u;
                memcpy(&u, &p, 8);
                r[k] = wdiff((int64_t)ord64((uint64_t)x[k]), (int64_t)ord64(u));
            }
        }
    }
}

static int encode_block_ex(const AuraSchema *s, WBook *wb, int advance_wb, AuraBookCounts *bcounts,
                           const ColumnHint *in_hints, ColumnHint *out_hints,
                           int64_t n_parent, int64_t n_child,
                           const int64_t *const *group_counts,
                           const AuraColIn *cols, int64_t p_off, int64_t c_off,
                           BufW *out_block, int64_t *out_min_ts, int64_t *out_max_ts) {
    const AuraSchema *fs = s; /* the file's schema; s is the block's, whose places columns have the block's scale (4.7) */
    AuraSchema *bs = NULL;
    out_block->len = 0;
    out_block->err = 0;
    bw_uv(out_block, (uint64_t)n_parent);
    if (n_parent == 0) {
        *out_min_ts = 0; *out_max_ts = 0;
        return 0;
    }

    /* Identify special structural columns */
    int ladder_column = -1, snap_column = -1, n_state_cols = 0;
    int state_columns[MAX_STATE_COLS];
    int state_ord[AURA_MAX_COLUMNS];
    memset(state_ord, -1, sizeof(state_ord));
    for (uint32_t i = 0; i < s->num_columns; i++) {
        const AuraColumn *sl = &s->columns[i];
        if (sl->pred_op == AURA_OP_LADDER && ladder_column < 0) ladder_column = (int)i;
        if (sl->column_flags & AURA_COL_SNAP_CLEAR) snap_column = (int)i;
        if (sl->pred_op == AURA_OP_STATE && n_state_cols < MAX_STATE_COLS) {
            state_ord[i] = n_state_cols;
            state_columns[n_state_cols++] = (int)i;
        }
    }

    EncodeScratch *es = tls_es_get();
    int use_pool = es && !es->block_busy;
    if (use_pool) es->block_busy = 1;

    int64_t max_rows = (n_parent > n_child ? n_parent : n_child) + 8;
    int64_t *col_i64[AURA_MAX_COLUMNS] = {0};
    int64_t *col_slab_local = NULL;
    int64_t *res_buf = NULL;
    uint8_t *spc_buf = NULL;
    uint8_t *ctx_buf = NULL;
    int64_t *gc_local[AURA_MAX_GROUPS] = {0};
    LevelLayout lay = {{0}, {0}, 0, 2, 0};
    int64_t *lvl = NULL, *tab = NULL, *res2 = NULL, *res3 = NULL, *bk_cur = NULL, *bk_prv = NULL;
    int tab_owned = 0;
    uint32_t *stamp = NULL;
    BufW lane2_local = {0}, lane3_local = {0}, b16w_local = {0};
    BufW *lane2 = use_pool ? &es->lane2 : &lane2_local;
    BufW *lane3 = use_pool ? &es->lane3 : &lane3_local;
    BufW *b16w  = use_pool ? &es->b16w  : &b16w_local;
    lane2->len = 0; lane2->err = 0;
    lane3->len = 0; lane3->err = 0;
    int64_t *state_res[MAX_STATE_COLS] = {0};
    uint8_t *state_spc[MAX_STATE_COLS] = {0};
    FollowBlock *fol = NULL; /* the block's FOLLOW form of each column, allocated when there is one */
    int rc = AURA_ERR_NOMEM;

    if (use_pool) {
        if (es->row_cap < max_rows) {
            int64_t ncap = max_rows < 1024 ? 1024 : max_rows;
            int64_t *nr = (int64_t *)realloc(es->res_buf, sizeof(int64_t) * (size_t)ncap);
            if (!nr) goto fail;
            es->res_buf = nr;
            uint8_t *ns = (uint8_t *)realloc(es->spc_buf, (size_t)ncap);
            if (!ns) goto fail;
            es->spc_buf = ns;
            uint8_t *nc = (uint8_t *)realloc(es->ctx_buf, (size_t)ncap);
            if (!nc) goto fail;
            es->ctx_buf = nc;
            es->row_cap = ncap;
        }
        res_buf = es->res_buf;
        spc_buf = es->spc_buf;
        ctx_buf = es->ctx_buf;
    } else {
        res_buf = (int64_t *)malloc(sizeof(int64_t) * (size_t)max_rows);
        spc_buf = (uint8_t *)malloc((size_t)max_rows);
        ctx_buf = (uint8_t *)malloc((size_t)max_rows);
        if (!res_buf || !spc_buf || !ctx_buf) goto fail;
    }
    for (uint32_t i = 0; i < s->num_columns && !bs; i++) {
        if (!col_has_places(&s->columns[i])) continue;
        const size_t sz = offsetof(AuraSchema, columns) + sizeof(AuraColumn) * (size_t)s->num_columns;
        if (!(bs = (AuraSchema *)malloc(sizeof(AuraSchema)))) goto fail;
        memcpy(bs, s, sz);
        if (block_places(bs, cols, n_parent, n_child, p_off, c_off) < 0) goto fail;
        s = bs;
    }

    /* Extract integer representations of all non-BYTES16 columns for this block.
       Contiguous, aligned, non-null native int64 columns without exceptions/places are zero-copy borrowed;
       all remaining extracted columns share one contiguous pooled slab (zero per-column malloc/free). */
    uint8_t col_borrow[AURA_MAX_COLUMNS] = {0};
    int64_t slab_need = 0;
    for (uint32_t i = 0; i < s->num_columns; i++) {
        const AuraColumn *sl = &s->columns[i];
        int64_t n = (sl->axis == 0) ? n_parent : n_child;
        if (sl->phys_kind == AURA_KIND_BYTES16 || n <= 0) continue;
        int can_borrow = (sl->phys_kind != AURA_KIND_BOOL && sl->phys_kind != AURA_KIND_STR &&
                          cols[i].data != NULL && (((uintptr_t)cols[i].data & 7u) == 0) &&
                          !cols[i].input_is_f64 && !col_has_places(sl) &&
                          !((sl->column_flags & AURA_COL_EXCEPTIONS) && sl->phys_kind == AURA_KIND_INT64 &&
                            cols[i].hi && !sl->text_form) &&
                          !((sl->column_flags & AURA_COL_NULLABLE) && cols[i].nulls));
        col_borrow[i] = (uint8_t)can_borrow;
        if (!can_borrow) slab_need += n;
    }
    int64_t *col_slab = NULL;
    if (slab_need > 0) {
        if (use_pool) {
            if (es->col_slab_cap < slab_need) {
                int64_t *ns = (int64_t *)realloc(es->col_slab, sizeof(int64_t) * (size_t)slab_need);
                if (!ns) goto fail;
                es->col_slab = ns;
                es->col_slab_cap = slab_need;
            }
            col_slab = es->col_slab;
        } else {
            col_slab_local = (int64_t *)malloc(sizeof(int64_t) * (size_t)slab_need);
            if (!col_slab_local) goto fail;
            col_slab = col_slab_local;
        }
    }
    int64_t slab_pos = 0;
    for (uint32_t i = 0; i < s->num_columns; i++) {
        const AuraColumn *sl = &s->columns[i];
        int64_t n = (sl->axis == 0) ? n_parent : n_child;
        int64_t off = (sl->axis == 0) ? p_off : c_off;
        if (sl->phys_kind != AURA_KIND_BYTES16 && n > 0) {
            if (col_borrow[i]) {
                col_i64[i] = (int64_t *)((const int64_t *)cols[i].data + off);
                continue;
            }
            col_i64[i] = col_slab + slab_pos;
            slab_pos += n;
            if (extract_col_i64(sl, &cols[i], off, n, col_i64[i]) < 0) { rc = AURA_ERR_OVERFLOW; goto fail; }
            if ((sl->column_flags & AURA_COL_NULLABLE) && cols[i].nulls)
                null_fill(col_i64[i], cols[i].nulls + off, n, !(sl->column_flags & AURA_COL_OMIT_WHEN_ZERO));
            if (sl->phys_kind == AURA_KIND_STR && (sl->column_flags & AURA_COL_OMIT_WHEN_ZERO) && sl->cond_column < i &&
                col_i64[sl->cond_column]) {
                /* A string id on an absent row is ignored by contract (aura.h): code it as the 0 the reader
                   rebuilds there, so columns predicted from this one and a dense block see what the reader sees */
                const int64_t *cv = col_i64[sl->cond_column];
                int64_t off_c = (s->columns[sl->cond_column].axis == 0) ? p_off : c_off;
                const uint8_t *cn = (cols[sl->cond_column].nulls && (s->columns[sl->cond_column].column_flags & AURA_COL_NULLABLE))
                                  ? (cols[sl->cond_column].nulls + off_c) : NULL;
                for (int64_t k = 0; k < n; k++)
                    if ((cn && cn[k]) || cv[k] == 0) col_i64[i][k] = 0;
            }
        }
    }

    /* Compute min_ts / max_ts for AIX1 index: over the rows whose time is not null. A block without one
       gets min > max (INT64_MAX, INT64_MIN), which no time bound matches. */
    if (s->ts_column >= 0 && s->ts_column < (int)s->num_columns && col_i64[s->ts_column]) {
        const int64_t *tv = col_i64[s->ts_column];
        const uint8_t *tn = (cols[s->ts_column].nulls && (s->columns[s->ts_column].column_flags & AURA_COL_NULLABLE))
                          ? cols[s->ts_column].nulls + p_off : NULL;
        int64_t mn = INT64_MAX, mx = INT64_MIN;
        for (int64_t i = 0; i < n_parent; i++) {
            if (tn && tn[i]) continue;
            if (tv[i] < mn) mn = tv[i];
            if (tv[i] > mx) mx = tv[i];
        }
        *out_min_ts = mn; *out_max_ts = mx;
    } else {
        *out_min_ts = 0; *out_max_ts = 0; /* no time column: the directory carries no range */
    }

    /* Child axis header: child_rows, the group count lanes, then the book section (7.4) */
    if (s->num_groups > 0) {
        bw_uv(out_block, (uint64_t)n_child);
        for (int g = 0; g < s->num_groups; g++) {
            gc_local[g] = (int64_t *)(group_counts[g] + p_off);
            if (enc_lane_int(out_block, gc_local[g], NULL, 0, NULL, 1, n_parent, 0, s->profile) < 0) goto fail;
        }
    }
    if (s->num_groups > 0 && ladder_column >= 0) {
        const int ng = s->num_groups, S = n_state_cols;
        int64_t start_levels = 0;
        for (int g = 0; g < ng; g++) start_levels += wb->n[g];
        /* the reader refuses a starting book beyond 2^24 levels (7.4): refuse to write one */
        if (start_levels > (1LL << 24)) { rc = AURA_ERR_OVERFLOW; goto fail; }
        int64_t bk_need = n_child + 1;
        if (use_pool) {
            if (es->book_row_cap < bk_need) {
                int64_t ncap = bk_need < 1024 ? 1024 : bk_need;
                int64_t *nl = (int64_t *)realloc(es->lvl, sizeof(int64_t) * (size_t)ncap);
                if (!nl) goto fail;
                es->lvl = nl;
                int64_t *n2 = (int64_t *)realloc(es->res2, sizeof(int64_t) * (size_t)ncap);
                if (!n2) goto fail;
                es->res2 = n2;
                int64_t *n3 = (int64_t *)realloc(es->res3, sizeof(int64_t) * (size_t)ncap);
                if (!n3) goto fail;
                es->res3 = n3;
                es->book_row_cap = ncap;
            }
            lvl = es->lvl;
            res2 = es->res2;
            res3 = es->res3;
        } else {
            lvl = (int64_t *)malloc(sizeof(int64_t) * (size_t)bk_need);
            res2 = (int64_t *)malloc(sizeof(int64_t) * (size_t)bk_need);
            res3 = (int64_t *)malloc(sizeof(int64_t) * (size_t)bk_need);
            if (!lvl || !res2 || !res3) goto fail;
        }
        EncodeScratch *bk_es = (use_pool && !es->lane_busy) ? es : NULL;
        tab_owned = (bk_es == NULL);
        if (book_levels_ex(s, n_parent, n_child, gc_local, col_i64[ladder_column], wb, bk_es, &lay, &tab, lvl) < 0)
            goto fail;
        /* Level numbers in mode 2 and in mode 3, each coded by the lane coder; the block keeps the smaller (mode 2
           on a tie: its numbers rebuild as a running sum) */
        int64_t unsorted = 0;
        book_res_lead(s, &lay, lvl, gc_local, n_parent, res2);
        if (book_res_prev(s, &lay, lvl, gc_local, n_parent, res3, &unsorted) < 0) goto fail;
        int nctx = 1;
        build_column_ctx(s, (uint32_t)ladder_column, n_parent, n_child, col_i64, gc_local, snap_column, ctx_buf, &nctx);
        const ColumnHint *ih = in_hints ? &in_hints[ladder_column] : NULL;
        ColumnHint h2 = {0}, h3 = {0};
        if (out_hints) h2 = h3 = out_hints[ladder_column];
        if (enc_lane_hinted(lane2, res2, NULL, 0, nctx > 1 ? ctx_buf : NULL, nctx, n_child, 0, s->profile, ih,
                            out_hints ? &h2 : NULL) < 0 || lane2->err) goto fail;
        if (enc_lane_hinted(lane3, res3, NULL, 0, nctx > 1 ? ctx_buf : NULL, nctx, n_child, 0, s->profile, ih,
                            out_hints ? &h3 : NULL) < 0 || lane3->err) goto fail;
        lay.mode = lane3->len < lane2->len ? 3 : 2;
        if (out_hints) out_hints[ladder_column] = lay.mode == 3 ? h3 : h2;
        bw_u8(out_block, (uint8_t)lay.mode);
        bw_u8(out_block, lay.wide ? 32 : 16);
        if (book_write_table(out_block, ng, &lay, tab, s->profile) < 0) goto fail;
        int64_t repeats = 0;
        if (S > 0) {
            /* the starting book by level number (one lane per state column, 0 where a level does not rest), then
               the items of the block's rows from the same arrays the reader replays */
            int64_t t_need = lay.T ? lay.T : 1;
            int64_t cells = (int64_t)S * t_need;
            if (use_pool) {
                if (es->bk_cells_cap < cells) {
                    int64_t ncap = cells < 4096 ? 4096 : cells;
                    int64_t *nc = (int64_t *)realloc(es->bk_cur, sizeof(int64_t) * (size_t)ncap);
                    if (!nc) goto fail;
                    es->bk_cur = nc;
                    int64_t *np = (int64_t *)realloc(es->bk_prv, sizeof(int64_t) * (size_t)ncap);
                    if (!np) goto fail;
                    es->bk_prv = np;
                    es->bk_cells_cap = ncap;
                }
                if (es->stamp_cap < t_need) {
                    int64_t ncap = t_need < 4096 ? 4096 : t_need;
                    uint32_t *ns = (uint32_t *)realloc(es->stamp, sizeof(uint32_t) * (size_t)ncap);
                    if (!ns) goto fail;
                    es->stamp = ns;
                    es->stamp_cap = ncap;
                }
                bk_cur = es->bk_cur;
                bk_prv = es->bk_prv;
                stamp = es->stamp;
            } else {
                bk_cur = (int64_t *)malloc(sizeof(int64_t) * (size_t)cells);
                bk_prv = (int64_t *)malloc(sizeof(int64_t) * (size_t)cells);
                stamp = (uint32_t *)malloc(sizeof(uint32_t) * (size_t)t_need);
                if (!bk_cur || !bk_prv || !stamp) goto fail;
            }
            wbook_to_levels(wb, ng, S, &lay, tab, bk_cur, bk_prv);
            for (int sc = 0; sc < S; sc++)
                if (enc_lane_int(out_block, bk_cur + (size_t)sc * (size_t)lay.T, NULL, 0, NULL, 1, lay.T, 1,
                                 s->profile) < 0) goto fail;
            const int64_t *vals[MAX_STATE_COLS] = {0};
            for (int sc = 0; sc < S; sc++) {
                vals[sc] = col_i64[state_columns[sc]];
                if (n_child > 0) {
                    if (use_pool) {
                        if (es->state_cap[sc] < n_child) {
                            int64_t ncap = n_child < 1024 ? 1024 : n_child;
                            int64_t *nr = (int64_t *)realloc(es->state_res[sc], sizeof(int64_t) * (size_t)ncap);
                            if (!nr) goto fail;
                            es->state_res[sc] = nr;
                            uint8_t *ns = (uint8_t *)realloc(es->state_spc[sc], (size_t)ncap);
                            if (!ns) goto fail;
                            es->state_spc[sc] = ns;
                            es->state_cap[sc] = ncap;
                        }
                        state_res[sc] = es->state_res[sc];
                        state_spc[sc] = es->state_spc[sc];
                    } else {
                        state_res[sc] = (int64_t *)malloc(sizeof(int64_t) * (size_t)n_child);
                        state_spc[sc] = (uint8_t *)malloc((size_t)n_child);
                        if (!state_res[sc] || !state_spc[sc]) goto fail;
                    }
                    memset(state_spc[sc], 0, (size_t)n_child);
                }
            }
            book_state_items(n_parent, ng, gc_local, lvl, snap_column >= 0 ? col_i64[snap_column] : NULL, S, vals,
                             lay.T, bk_cur, bk_prv, stamp, state_res, state_spc, &repeats);
            if (advance_wb && wbook_from_levels(wb, ng, S, &lay, tab, bk_cur) < 0) goto fail;
        }
        if (bcounts) {
            bcounts->blocks++;
            bcounts->blocks_mode2 += lay.mode == 2;
            bcounts->blocks_mode3 += lay.mode == 3;
            bcounts->blocks_wide += lay.wide;
            if (lay.T > bcounts->max_levels) bcounts->max_levels = lay.T;
            bcounts->messages += n_parent;
            bcounts->messages_repeat += repeats;
            if (lay.mode == 3) bcounts->runs_unsorted += unsorted;
        }
    }

    /* Write scalar seeds + per-block column flags.
       An OMIT_WHEN_ZERO column stores one flag byte per block: bit 0 = values are stored minus one (SHIFT_M1 holds
       on every present row), bit 1 = dense, i.e. this block breaks the "zero and not null wherever the condition
       is zero" rule, so every row is stored. The rule is a property of the data, checked here for every block. */
    uint8_t shift_active[AURA_MAX_COLUMNS] = {0}, omit_dense[AURA_MAX_COLUMNS] = {0};
    int8_t  ref_shift[AURA_MAX_COLUMNS] = {0}; /* per-block decimal shift of the references */
    uint8_t fexpr_k[AURA_MAX_COLUMNS] = {0};   /* per-block FLOAT_EXPR expression */
    for (uint32_t i = 0; i < s->num_columns; i++) {
        const AuraColumn *sl = &s->columns[i];
        int64_t n = (sl->axis == 0) ? n_parent : n_child;
        if (sl->phys_kind == AURA_KIND_BYTES16 || n == 0) continue;
        if (col_has_places(&fs->columns[i])) bw_u8(out_block, sl->scale);

        if ((sl->column_flags & AURA_COL_OMIT_WHEN_ZERO) && sl->cond_column < i && col_i64[sl->cond_column]) {
            const int64_t *cv = col_i64[sl->cond_column];
            int64_t off_c = (s->columns[sl->cond_column].axis == 0) ? p_off : c_off;
            const uint8_t *cn = (cols[sl->cond_column].nulls && (s->columns[sl->cond_column].column_flags & AURA_COL_NULLABLE))
                              ? (cols[sl->cond_column].nulls + off_c) : NULL;
            const uint8_t *xn = (cols[i].nulls && (sl->column_flags & AURA_COL_NULLABLE))
                              ? (cols[i].nulls + ((sl->axis == 0) ? p_off : c_off)) : NULL;
            int dense = 0, shift = (sl->column_flags & AURA_COL_SHIFT_M1) != 0;
            /* (string ids on absent rows were set to 0 above, so only a null there makes a string block dense) */
            for (int64_t k = 0; k < n; k++) {
                if (((cn && cn[k]) || cv[k] == 0) && (col_i64[i][k] != 0 || (xn && xn[k]))) { dense = 1; break; }
            }
            if (dense) shift = 0;
            for (int64_t k = 0; shift && k < n; k++) {
                if ((!cn || !cn[k]) && cv[k] != 0 && col_i64[i][k] < 1) shift = 0;
            }
            shift_active[i] = (uint8_t)shift;
            omit_dense[i]   = (uint8_t)dense;
            bw_u8(out_block, (uint8_t)(shift | (dense << 1)));
        }

        uint8_t op = sl->pred_op;
        if (op == AURA_OP_STEP || op == AURA_OP_SIGNED_STEP || op == AURA_OP_DIFF_PREV || op == AURA_OP_DELTA_DIFF) {
            bw_sv(out_block, col_i64[i][0]);
        } else if (op == AURA_OP_FLIP) {
            bw_u8(out_block, (uint8_t)(col_i64[i][0] != 0));
        } else if (op == AURA_OP_GRID) {
            bw_sv(out_block, col_i64[i][0]);
            if (n >= 2) bw_sv(out_block, col_i64[i][1]);
        } else if (op == AURA_OP_FOLLOW) {
            if (!fol && !(fol = (FollowBlock *)calloc(s->num_columns, sizeof(FollowBlock)))) goto fail;
            const int64_t *va = sl->ref_a != AURA_NO_COLUMN ? col_i64[sl->ref_a] : NULL;
            /* the planned form (pred_param, writer side); a stated FOLLOW without one takes the gaps with a reference */
            int planned = (sl->pred_param >= FOLLOW_CHANGES && sl->pred_param <= FOLLOW_FLAGS) ? sl->pred_param
                        : (va ? FOLLOW_GAPS : FOLLOW_CHANGES);
            FollowBlock *fb = &fol[i];
            follow_block(col_i64[i], va, n, va ? planned : FOLLOW_CHANGES, fb);
            bw_u8(out_block, fb->form);
            if (fb->form == FOLLOW_GAPS || fb->form == FOLLOW_FLAGS) {
                bw_sv(out_block, fb->up);
                bw_sv(out_block, fb->down);
            }
            bw_sv(out_block, fb->x0);
            if (fb->form == FOLLOW_CHANGES) bw_sv(out_block, fb->y);
            if (fb->form == FOLLOW_GAPS) bw_uv(out_block, (uint64_t)fb->m);
        }
        if (op_has_ref_shift(op)) {
            int shift0 = (op == AURA_OP_PRODUCT)
                ? (int)s->columns[sl->ref_a].scale + (int)s->columns[sl->ref_b].scale - (int)sl->scale : 0;
            const int64_t *vb = sl->ref_b != AURA_NO_COLUMN ? col_i64[sl->ref_b] : NULL;
            if (in_hints && in_hints[i].shift_ready && s->profile != AURA_PROFILE_SMALL &&
                check_ref_shift(op, shift0, in_hints[i].ref_shift, col_i64[i], col_i64[sl->ref_a], vb, n)) {
                ref_shift[i] = in_hints[i].ref_shift;
            } else {
                ref_shift[i] = (int8_t)choose_ref_shift(op, shift0, col_i64[i], col_i64[sl->ref_a], vb, n);
                if (out_hints && !out_hints[i].shift_ready) {
                    out_hints[i].ref_shift   = ref_shift[i];
                    out_hints[i].shift_ready = 1;
                }
            }
            bw_sv(out_block, ref_shift[i]);
        }
        if (op == AURA_OP_FLOAT_EXPR) {
            uint8_t e = sl->pred_param < FEXPR_KERNELS ? sl->pred_param : 0;
            if (e >= 4 && sl->ref_b == AURA_NO_COLUMN) e = 0; /* a two-column expression needs ref_b */
            fexpr_k[i] = e;
            bw_u8(out_block, e);
        }
    }

    /* Encode each column lane in order */
    for (uint32_t i = 0; i < s->num_columns; i++) {
        const AuraColumn *sl = &s->columns[i];
        int64_t n   = (sl->axis == 0) ? n_parent : n_child;
        int64_t off = (sl->axis == 0) ? p_off : c_off;
        /* A null mask is honoured only on columns declared NULLABLE (the decoder has no null lane otherwise) */
        const uint8_t *in_nulls = (cols[i].nulls && (sl->column_flags & AURA_COL_NULLABLE)) ? (cols[i].nulls + off) : NULL;

        if (sl->phys_kind == AURA_KIND_BYTES16) {
            b16w->len = 0;
            b16w->err = 0;
            /* a null lane only when the block holds a null: whether the caller passed a mask (which depends on
               how the rows were batched) must not change the bytes */
            int any_null = 0;
            for (int64_t k = 0; in_nulls && k < n && !any_null; k++) any_null = in_nulls[k] != 0;
            if (any_null) {
                bw_u8(b16w, 1); /* has nulllane */
                for (int64_t k = 0; k < n; k++) res_buf[k] = in_nulls[k] ? 1 : 0;
                if (enc_lane_int(b16w, res_buf, NULL, 0, NULL, 1, n, 0, s->profile) < 0) goto fail;
            } else if (sl->column_flags & AURA_COL_NULLABLE) {
                bw_u8(b16w, 0);
            }
            const uint8_t *src16 = (const uint8_t *)cols[i].data + 16 * off;
            if (enc_lane_bytes16(b16w, src16, n) < 0) goto fail;
            /* UUID text (1.6): the exception section closes the column's bytes */
            if ((sl->column_flags & AURA_COL_EXCEPTIONS) &&
                enc_exceptions(b16w, sl, &cols[i], off, n, NULL, in_nulls, s->profile) < 0) goto fail;
            bw_uv(out_block, (uint64_t)b16w->len);
            bw_bytes(out_block, b16w->data, b16w->len);
            continue;
        }

        const ColumnHint *ih = in_hints ? &in_hints[i] : NULL;
        ColumnHint *oh = out_hints ? &out_hints[i] : NULL;
        int nctx = 1;
        build_column_ctx(s, i, n_parent, n_child, col_i64, gc_local, snap_column, ctx_buf, &nctx);

        if ((int)i == ladder_column && s->num_groups > 0) { /* the level lane, coded above */
            const BufW *ll = lay.mode == 3 ? lane3 : lane2;
            bw_bytes(out_block, ll->data, ll->len);
            continue;
        }
        if (state_ord[i] >= 0) {
            int sc = state_ord[i];
            if (enc_lane_hinted(out_block, state_res[sc], state_spc[sc], 3, nctx > 1 ? ctx_buf : NULL, nctx, n, 1,
                                s->profile, ih, oh) < 0) goto fail;
            continue;
        }

        /* Handle OMIT_WHEN_ZERO filtering */
        if ((sl->column_flags & AURA_COL_OMIT_WHEN_ZERO) && sl->cond_column < i && col_i64[sl->cond_column]) {
            const int64_t *cv = col_i64[sl->cond_column];
            int64_t off_c = (s->columns[sl->cond_column].axis == 0) ? p_off : c_off;
            const uint8_t *cn = (cols[sl->cond_column].nulls && (s->columns[sl->cond_column].column_flags & AURA_COL_NULLABLE))
                              ? (cols[sl->cond_column].nulls + off_c) : NULL;
            const int64_t *xv = col_i64[i];
            int64_t act = 0;
            int has_null = 0;
            for (int64_t k = 0; k < n; k++) {
                if (!omit_dense[i] && ((cn && cn[k]) || cv[k] == 0)) continue;
                if (in_nulls && in_nulls[k]) {
                    spc_buf[act] = 1;
                    res_buf[act] = 0;
                    has_null = 1;
                } else {
                    spc_buf[act] = 0;
                    int64_t val = xv[k];
                    if (sl->pred_op == AURA_OP_DIFF && sl->ref_a < i && col_i64[sl->ref_a])
                        val = wdiff(val, scale10(col_i64[sl->ref_a][k], ref_shift[i]));
                    else if (shift_active[i])
                        val -= 1;
                    res_buf[act] = val;
                }
                act++;
            }
            if (enc_lane_hinted(out_block, res_buf, has_null ? spc_buf : NULL, has_null ? 1 : 0,
                                NULL, 1, act, 1, s->profile, ih, oh) < 0) goto fail;
            continue;
        }

        /* Standard causal predictors */
        const int64_t *xv = col_i64[i];
        const int64_t *lane_vals = res_buf;
        int64_t lane_n = n;
        int has_null = 0;
        uint8_t op = sl->pred_op;

        if (column_null_lane(sl)) {
            for (int64_t k = 0; k < n; k++) res_buf[k] = (in_nulls && in_nulls[k]) ? 1 : 0;
            if (enc_lane_int(out_block, res_buf, NULL, 0, NULL, 1, n, 0, s->profile) < 0) goto fail;
        }

        if (op == AURA_OP_RAW) {
            if (!in_nulls) {
                if (n > 0) lane_vals = xv; /* zero-copy: xv is already contiguous int64 */
            } else {
                for (int64_t k = 0; k < n; k++) {
                    if (in_nulls[k]) { spc_buf[k] = 1; res_buf[k] = 0; has_null = 1; }
                    else { spc_buf[k] = 0; res_buf[k] = xv[k]; }
                }
            }
        } else if (op == AURA_OP_STEP) {
            lane_n = n > 0 ? n - 1 : 0;
            for (int64_t k = 1; k < n; k++) res_buf[k - 1] = wdiff(xv[k], xv[k - 1]);
        } else if (op == AURA_OP_GRID) {
            lane_n = n > 2 ? n - 2 : 0;
            for (int64_t k = 2; k < n; k++)
                res_buf[k - 2] = wdiff(wdiff(xv[k], xv[k - 1]), wdiff(xv[k - 1], xv[k - 2]));
        } else if (op == AURA_OP_SIGNED_STEP) {
            lane_n = n > 0 ? n - 1 : 0;
            const int64_t *sd = col_i64[sl->ref_a];
            for (int64_t k = 1; k < n; k++) {
                int64_t d = wdiff(xv[k], xv[k - 1]);
                res_buf[k - 1] = sd[k] ? (int64_t)(0ULL - (uint64_t)d) : d;
            }
        } else if (op == AURA_OP_FLIP) {
            lane_n = n > 0 ? n - 1 : 0;
            for (int64_t k = 1; k < n; k++) res_buf[k - 1] = (xv[k] != 0) ^ (xv[k - 1] != 0);
        } else if (op == AURA_OP_DIFF) {
            const int64_t *va = col_i64[sl->ref_a];
            if (!in_nulls && ref_shift[i] == 0) {
                for (int64_t k = 0; k < n; k++) res_buf[k] = wdiff(xv[k], va[k]);
            } else {
                int ks = ref_shift[i];
                for (int64_t k = 0; k < n; k++) {
                    if (in_nulls && in_nulls[k]) { spc_buf[k] = 1; res_buf[k] = 0; has_null = 1; }
                    else { spc_buf[k] = 0; res_buf[k] = wdiff(xv[k], scale10(va[k], ks)); }
                }
            }
        } else if (op == AURA_OP_DIFF_PREV) {
            lane_n = n > 0 ? n - 1 : 0;
            const int64_t *va = col_i64[sl->ref_a];
            if (ref_shift[i] == 0) {
                for (int64_t k = 1; k < n; k++) res_buf[k - 1] = wdiff(xv[k], va[k - 1]);
            } else {
                int ks = ref_shift[i];
                for (int64_t k = 1; k < n; k++) res_buf[k - 1] = wdiff(xv[k], scale10(va[k - 1], ks));
            }
        } else if (op == AURA_OP_CLAMP_HI) {
            const int64_t *va = col_i64[sl->ref_a], *vb = col_i64[sl->ref_b];
            if (ref_shift[i] == 0) {
                for (int64_t k = 0; k < n; k++) res_buf[k] = wdiff(xv[k], va[k] > vb[k] ? va[k] : vb[k]);
            } else {
                int ks = ref_shift[i];
                for (int64_t k = 0; k < n; k++) res_buf[k] = wdiff(xv[k], scale10(va[k] > vb[k] ? va[k] : vb[k], ks));
            }
        } else if (op == AURA_OP_CLAMP_LO) {
            const int64_t *va = col_i64[sl->ref_a], *vb = col_i64[sl->ref_b];
            if (ref_shift[i] == 0) {
                for (int64_t k = 0; k < n; k++) res_buf[k] = wdiff(va[k] < vb[k] ? va[k] : vb[k], xv[k]);
            } else {
                int ks = ref_shift[i];
                for (int64_t k = 0; k < n; k++) res_buf[k] = wdiff(scale10(va[k] < vb[k] ? va[k] : vb[k], ks), xv[k]);
            }
        } else if (op == AURA_OP_PRODUCT) {
            const int64_t *va = col_i64[sl->ref_a], *vb = col_i64[sl->ref_b];
            int eff_shift = (int)s->columns[sl->ref_a].scale + (int)s->columns[sl->ref_b].scale - (int)sl->scale - ref_shift[i];
            for (int64_t k = 0; k < n; k++)
                res_buf[k] = wdiff(xv[k], eval_product_pred(va[k], vb[k], eff_shift));
        } else if (op == AURA_OP_KEY_STEP || op == AURA_OP_KEY_STATE) {
            memset(spc_buf, 0, (size_t)n);
            if (key_residuals(op, xv, col_i64[sl->ref_a], n, res_buf, spc_buf) < 0) goto fail;
        } else if (op == AURA_OP_DELTA_DIFF) {
            lane_n = n > 0 ? n - 1 : 0;
            const int64_t *va = col_i64[sl->ref_a];
            int ks = ref_shift[i];
            if (ks == 0) {
                for (int64_t k = 1; k < n; k++) res_buf[k - 1] = wdiff(wdiff(xv[k], xv[k - 1]), wdiff(va[k], va[k - 1]));
            } else {
                for (int64_t k = 1; k < n; k++)
                    res_buf[k - 1] = wdiff(wdiff(xv[k], xv[k - 1]), wdiff(scale10(va[k], ks), scale10(va[k - 1], ks)));
            }
        } else if (op == AURA_OP_FLOAT_EXPR) {
            const AuraColumn *sa = &s->columns[sl->ref_a], *sb = sl->ref_b != AURA_NO_COLUMN ? &s->columns[sl->ref_b] : NULL;
            const int64_t *va = col_i64[sl->ref_a], *vb = sb ? col_i64[sl->ref_b] : NULL;
            fexpr_residuals(sl, fexpr_k[i], sa, va, sb, vb, xv, n, res_buf);
        } else if (op == AURA_OP_FOLLOW && n == 0) {
            lane_n = 0; /* child rows a block does not have: no seeds were written, so there is no form */
        } else if (op == AURA_OP_FOLLOW) {
            const int64_t *va = sl->ref_a != AURA_NO_COLUMN ? col_i64[sl->ref_a] : NULL;
            lane_n = follow_items(xv, va, n, &fol[i], res_buf);
            /* the first block's lane hint is kept for the blocks in the planned form (the form can change from
               block to block); a gap lane has no contexts (its items are not rows) */
            int planned = (sl->pred_param >= FOLLOW_CHANGES && sl->pred_param <= FOLLOW_FLAGS) ? sl->pred_param
                        : (va ? FOLLOW_GAPS : FOLLOW_CHANGES);
            if (fol[i].form != planned) { ih = NULL; oh = NULL; }
            if (fol[i].form == FOLLOW_GAPS) nctx = 1;
        }

        int allow_cp = 1; /* the lane coder keeps copy symbols only where they are cheaper */
        const uint8_t *lane_spc = has_null ? spc_buf : NULL;
        int lane_nsp = has_null ? 1 : 0;
        if (op == AURA_OP_KEY_STATE) { lane_spc = spc_buf; lane_nsp = 3; } /* wipe, undo, same (as STATE) */
        if (enc_lane_hinted(out_block, lane_vals, lane_spc, lane_nsp,
                            nctx > 1 ? ctx_buf : NULL, nctx, lane_n, allow_cp, s->profile, ih, oh) < 0) goto fail;
        if (col_has_places(&fs->columns[i])) {
            if (enc_places_exceptions(out_block, &cols[i], off, n, xv, sl->logical.dec_scale - sl->scale, in_nulls,
                                      s->profile) < 0) goto fail;
        } else if ((sl->column_flags & AURA_COL_EXCEPTIONS) &&
            enc_exceptions(out_block, sl, &cols[i], off, n, xv, in_nulls, s->profile) < 0) goto fail;
    }

    rc = out_block->err ? out_block->err : AURA_OK;

fail:
    if (tab_owned) free(tab);
    free(fol);
    free(bs);
    if (use_pool) {
        es->block_busy = 0;
        es_trim(es);
    } else {
        free(col_slab_local);
        free(lvl); free(res2); free(res3); free(bk_cur); free(bk_prv); free(stamp);
        free(lane2_local.data); free(lane3_local.data); free(b16w_local.data);
        for (int sc = 0; sc < MAX_STATE_COLS; sc++) { free(state_res[sc]); free(state_spc[sc]); }
        free(res_buf); free(spc_buf); free(ctx_buf);
    }
    return rc;
}

static int encode_block(const AuraSchema *s, WBook *wb, AuraBookCounts *bcounts,
                        const ColumnHint *in_hints, ColumnHint *out_hints,
                        int64_t n_parent, int64_t n_child,
                        const int64_t *const *group_counts,
                        const AuraColIn *cols, int64_t p_off, int64_t c_off,
                        BufW *out_block, int64_t *out_min_ts, int64_t *out_max_ts) {
    return encode_block_ex(s, wb, 1, bcounts, in_hints, out_hints, n_parent, n_child,
                           group_counts, cols, p_off, c_off, out_block, out_min_ts, out_max_ts);
}
