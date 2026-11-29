/* block_decode.c: block decoder: the depth sinks, per-worker scratch (thread-local), exceptions and
   decode_block.
   May call: util, lane_decode, simd, book, schema, predictors, book_replay.
   docs/SPEC.md: 4.2-4.6, 7.7.
   Included by the unity file csrc/aura.c twice on x86-64: the baseline pass and the AVX2 pass. */

/* One block of level column values x (block order: per message, the bids then the asks) as one column per
   level: level k of group g of message m goes to column (g ? cols[0] : 0) + k at row row0 + m, and the
   columns of levels a message lacks get `empty` (and absent 1). Done 64 messages at a time, so the
   reads of x stay in L1 and every column is written in runs. */
static int wide_scatter(const uint64_t *x, int64_t n_parent, int64_t n_child, int64_t *const *gc,
                        const int32_t cols[2], void *const *out, uint8_t *const *absent, int64_t row0,
                        uint64_t empty) {
    enum { CH = 64 };
    int64_t pos = 0;
    for (int64_t m0 = 0; m0 < n_parent; m0 += CH) {
        int64_t nm = n_parent - m0 < CH ? n_parent - m0 : CH;
        int64_t start[2][CH], cnt[2][CH];
        for (int64_t j = 0; j < nm; j++) {
            for (int g = 0; g < 2; g++) {
                int64_t c = gc[g][m0 + j];
                if (c < 0 || c > cols[g] || c > n_child - pos) return AURA_ERR_CORRUPT;
                start[g][j] = pos;
                cnt[g][j] = c;
                pos += c;
            }
        }
        for (int g = 0; g < 2; g++) {
            for (int32_t k = 0; k < cols[g]; k++) {
                int32_t col = (g ? cols[0] : 0) + k;
                if (!out[col]) continue;
                uint64_t *dst = (uint64_t *)out[col] + row0 + m0;
                uint8_t *ab = (absent && absent[col]) ? absent[col] + row0 + m0 : NULL;
                for (int64_t j = 0; j < nm; j++) {
                    int have = k < cnt[g][j];
                    dst[j] = have ? x[start[g][j] + k] : empty;
                    if (ab) ab[j] = (uint8_t)!have;
                }
            }
        }
    }
    return pos == n_child ? AURA_OK : AURA_ERR_CORRUPT;
}

#ifndef AURA_VARIANT /* used outside the decode path only */
static void ws_free(WorkerScratch *ws) {
    if (!ws) return;
    bht_free(&ws->bht);
    free(ws->sym_buf); free(ws->csym_buf);
    free(ws->res_buf); free(ws->spc_buf); free(ws->ctx_buf);
    free(ws->ladder_res);
    for (int sc = 0; sc < MAX_STATE_COLS; sc++) { free(ws->state_res[sc]); free(ws->state_spc[sc]); }
    for (int g = 0; g < AURA_MAX_GROUPS; g++) free(ws->gc_buf[g]);
    for (int i = 0; i < AURA_MAX_COLUMNS; i++) { free(ws->col_buf[i]); free(ws->null_buf[i]); free(ws->exc_buf[i]); }
    free(ws->snap_buf);
    free(ws->seed_buf);
    free(ws->dense_buf);
    free(ws->grp_buf);
    free(ws->occ_buf);
    free(ws->flat_buf);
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

static uint8_t *ws_get_null(WorkerScratch *ws, uint32_t column, int64_t n) {
    int64_t need = n < 65536 ? 65536 : n;
    if (ws->null_cap[column] < need) {
        uint8_t *p = (uint8_t *)realloc(ws->null_buf[column], (size_t)need);
        if (!p) return NULL;
        ws->null_buf[column] = p;
        ws->null_cap[column] = need;
    }
    memset(ws->null_buf[column], 0, (size_t)(n ? n : 1));
    return ws->null_buf[column];
}

#define DEC_LANE(r_ptr, vals, spc, nsp, ctxp, nct, len, pconst) \
    dec_lane_int_ex((r_ptr), (vals), (spc), (nsp), (ctxp), (nct), (len), (pconst), \
                    ws->sym_buf, ws->sym_cap, ws->csym_buf, ws->sym_cap)

/* Exception section of column i (enc_exceptions): rows are checked to rise, stay inside the block and avoid
   null rows; they are kept in ws until the column is emitted. skip_only: validate the count and step over. */
static int dec_exceptions(BufR *r, WorkerScratch *ws, uint32_t i, int64_t n, const uint8_t *nulls, int skip_only,
                          int wide) {
    uint64_t m = br_uv(r);
    if (r->err || m > (uint64_t)n) return -1;
    ws->exc_n[i] = 0;
    if (m == 0) return 0;
    int lanes = wide ? 3 : 2;
    if (skip_only) {
        for (int l = 0; l < lanes; l++) if (skip_lane(r) < 0) return -1;
        return 0;
    }
    if (ws->exc_cap[i] < lanes * (int64_t)m) {
        int64_t *p = (int64_t *)realloc(ws->exc_buf[i], sizeof(int64_t) * (size_t)lanes * (size_t)m);
        if (!p) return -2;
        ws->exc_buf[i] = p;
        ws->exc_cap[i] = lanes * (int64_t)m;
    }
    int64_t *rows = ws->exc_buf[i], *dlt = rows + m;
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
    ws->exc_n[i] = (int64_t)m;
    return 0;
}

/* INT64 column: the exception rows hold hi:(tick + delta). Read as doubles they are converted; read as int64
   the high words go to o->hi (every row gets one), and without o->hi a value beyond int64 is an error. */
static int apply_int_exceptions(const WorkerScratch *ws, uint32_t i, const int64_t *ticks, uint8_t scale,
                                const AuraColOut *o, int64_t off, int64_t n) {
    int64_t m = ws->exc_n[i];
    const int64_t *rows = ws->exc_buf[i], *dlt = rows + m, *hw = dlt + m;
    if (o->out_is_f64 & OUT_F64_BITS) {
        double *dst = (double *)o->data + off, p10 = P10D[scale <= 18 ? scale : 0];
        for (int64_t j = 0; j < m; j++) {
            uint64_t lo = (uint64_t)ticks[rows[j]] + (uint64_t)dlt[j];
            dst[rows[j]] = (ldexp((double)hw[j], 64) + (double)lo) / p10;
        }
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

/* Overwrite the exception rows of an emitted double column: grid value of the tick plus the stored delta */
static void apply_exceptions(const WorkerScratch *ws, uint32_t i, const int64_t *ticks, uint8_t scale,
                             double *dst) {
    int64_t m = ws->exc_n[i];
    const int64_t *rows = ws->exc_buf[i], *dlt = rows + m;
    double p10 = P10D[scale <= 18 ? scale : 0];
    for (int64_t j = 0; j < m; j++) {
        double g = (double)ticks[rows[j]] / p10;
        uint64_t u;
        memcpy(&u, &g, 8);
        u += (uint64_t)dlt[j];
        memcpy(&dst[rows[j]], &u, 8);
    }
}

/* str_counts[i]: dictionary size of STR column i (ids on emitted rows are validated against it) */
static int decode_block(const AuraSchema *s, const int64_t *str_counts, WorkerScratch *ws,
                        const uint8_t *buf, int64_t len,
                        int64_t exp_parent, int64_t exp_child, int64_t child_before,
                        int64_t p_row0, int64_t c_row0,
                        const AuraMask *exec_mask, const AuraMask *want_mask,
                        AuraColOut *out_cols, int64_t **out_group_counts,
                        const DepthSink *dsink, int use_nt) {
    BookHT *bht = &ws->bht;
    BufR r = {buf, buf + len, 0};
    /* a depth view needs the book after every message; a wide read (aura_file_read_wide) only the level values */
    const int depth_view = dsink != NULL && dsink->depth_k > 0;
    uint64_t stored_p = br_uv(&r);
    if (r.err || (int64_t)stored_p != exp_parent) return AURA_ERR_CORRUPT;
    if (exp_parent == 0) return (r.p == r.end) ? AURA_OK : AURA_ERR_CORRUPT;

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

    int64_t n_parent = exp_parent;
    int64_t n_child  = exp_child;
    int64_t max_rows = (n_parent > n_child ? n_parent : n_child) + 8;
    if (ws_ensure_rows(ws, max_rows) < 0) return AURA_ERR_NOMEM;

    /* State columns whose values are needed: requested, or read by another column that runs */
    uint8_t keep_state_col[MAX_STATE_COLS] = {0};
    for (int sc = 0; sc < n_state_cols; sc++) {
        uint32_t sidx = (uint32_t)state_columns[sc];
        if (mask_has(want_mask, sidx) && (!out_cols || out_cols[sidx].data)) keep_state_col[sc] = 1;
        for (uint32_t j = sidx + 1; j < s->num_columns && !keep_state_col[sc]; j++) {
            if (!mask_has(exec_mask, j)) continue;
            const AuraColumn *sj = &s->columns[j];
            if (sj->ref_a == sidx || sj->ref_b == sidx || sj->ctx_column == sidx || sj->cond_column == sidx)
                keep_state_col[sc] = 1;
        }
    }
    int skip_state = 0; /* ladder mode 2 and no state column needed: the state lanes are skipped, no replay */

    int64_t *col_i64[AURA_MAX_COLUMNS]   = {0};
    uint8_t *col_null[AURA_MAX_COLUMNS]  = {0};
    uint8_t  col_direct[AURA_MAX_COLUMNS] = {0};
    uint8_t  col_emitted[AURA_MAX_COLUMNS] = {0};
    uint8_t  column_needed_later[AURA_MAX_COLUMNS] = {0};
    int64_t *gc_local[AURA_MAX_GROUPS] = {0};
    int64_t *res_buf = ws->res_buf;
    uint8_t *spc_buf = ws->spc_buf;
    uint8_t *ctx_buf = ws->ctx_buf;
    int64_t *ladder_res = NULL;
    int ladder_mode = 0;
    int64_t *state_res[MAX_STATE_COLS] = {0};
    uint8_t *state_spc[MAX_STATE_COLS] = {0};
    int rc = AURA_ERR_CORRUPT;

    {
        int any_axis1_exec = (dsink != NULL);
        for (uint32_t j = 0; j < s->num_columns; j++) {
            if (!mask_has(exec_mask, j)) continue;
            const AuraColumn *sj = &s->columns[j];
            if (sj->axis == 1) any_axis1_exec = 1;
            if (sj->ref_a < j) column_needed_later[sj->ref_a] = 1;
            if (sj->ref_b < j) column_needed_later[sj->ref_b] = 1;
            if (sj->ctx_column < j) column_needed_later[sj->ctx_column] = 1;
            if ((sj->column_flags & AURA_COL_OMIT_WHEN_ZERO) && sj->cond_column < j)
                column_needed_later[sj->cond_column] = 1;
        }
        if (any_axis1_exec && snap_column >= 0) column_needed_later[snap_column] = 1;
        if (dsink && dsink->out_ts && s->ts_column >= 0) column_needed_later[s->ts_column] = 1;
    }

    /* Child axis header */
    int64_t init_px[AURA_MAX_GROUPS] = {0};
    int need_child_replay = 0;
    BufR seed_r = r;
    const int seed_groups = (s->key_mode == AURA_KEY_GROUP_PRICE) ? s->num_groups : 1;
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

        need_child_replay = depth_view ||
                            (ladder_column >= 0 && mask_has(exec_mask, (uint32_t)ladder_column)) ||
                            (n_state_cols > 0 && mask_has(exec_mask, (uint32_t)state_columns[0]));

        /* The seed is checked and stepped over here, and loaded once the ladder mode says whether the replay
           runs (in mode 2 a read of the prices alone does not need the book) */
        seed_r = r;
        if (n_state_cols > 0 && bht_read_seed(&r, bht, seed_groups, n_state_cols, 1, child_before) < 0) goto fail;
        memset(bht->prev_lead_px, 0, sizeof(bht->prev_lead_px));
        memset(bht->has_lead_px, 0, sizeof(bht->has_lead_px));
        if (ladder_column >= 0 && n_child > 0) {
            for (int g = 0; g < s->num_groups; g++) init_px[g] = br_sv(&r);
            if (r.err) goto fail;
        }
    }

    if (s->num_groups > 0 && ladder_column >= 0 && n_state_cols > 0 && s->key_mode == AURA_KEY_GROUP_PRICE && n_child > 0) {
        ladder_mode = br_u8(&r);
        if (r.err || ladder_mode > 3 || (ladder_mode == 2 && !(s->columns[ladder_column].pred_param & AURA_LADDER_LEAD)) ||
            (ladder_mode == 3 && !(s->columns[ladder_column].pred_param & AURA_LADDER_PREV)))
            goto fail;
    }
    if (ladder_mode >= 2 && need_child_replay && !depth_view) {
        int any = 0;
        for (int sc = 0; sc < n_state_cols; sc++) any |= keep_state_col[sc];
        if (!any) { skip_state = 1; need_child_replay = 0; }
    }
    /* Mode 2 without the depth view: a block that fits replays into direct-indexed arrays (dense_replay), so
       the seed goes to the BookHT only when the replay needs it there */
    int seed_parsed = 0;
    if (s->num_groups > 0 && n_state_cols > 0 && need_child_replay) {
        int prc = seed_parse(&seed_r, ws, seed_groups, n_state_cols, child_before);
        if (prc == -2) { rc = AURA_ERR_NOMEM; goto fail; }
        if (prc < 0) goto fail;
        seed_parsed = 1; /* loaded into the BookHT only if the block replays there (below) */
    }

    /* Read scalar seeds + per-block shift_m1 flags (must read for ALL columns so stream pointer advances!) */
    uint8_t shift_active[AURA_MAX_COLUMNS] = {0}, omit_dense[AURA_MAX_COLUMNS] = {0};
    int8_t  ref_shift[AURA_MAX_COLUMNS] = {0};
    uint8_t fexpr_k[AURA_MAX_COLUMNS] = {0};
    int64_t seed0[AURA_MAX_COLUMNS] = {0}, seed1[AURA_MAX_COLUMNS] = {0};
    for (uint32_t i = 0; i < s->num_columns; i++) {
        const AuraColumn *sl = &s->columns[i];
        int64_t n = (sl->axis == 0) ? n_parent : n_child;
        if (sl->phys_kind == AURA_KIND_BYTES16 || n == 0) continue;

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

    /* Phase 1 & 2: Unpack wanted/ancestor lanes; skip unused lanes in 2 instructions! */
    int child_replayed = 0;
    int prices_pending = 0; /* mode 3: the ladder column's prices are rebuilt by the snapshot replay */
    int last_needed_state = -1;
    for (int sc = 0; sc < n_state_cols; sc++)
        if (mask_has(exec_mask, (uint32_t)state_columns[sc])) last_needed_state = state_columns[sc];
    int lad_needed = (ladder_column >= 0 && mask_has(exec_mask, (uint32_t)ladder_column)) ? ladder_column : -1;
    int replay_trigger_column = last_needed_state > lad_needed ? last_needed_state : lad_needed;

    for (uint32_t i = 0; i < s->num_columns; i++) {
        const AuraColumn *sl = &s->columns[i];
        int64_t n   = (sl->axis == 0) ? n_parent : n_child;
        int64_t off = (sl->axis == 0) ? p_row0 : c_row0;

        if (!mask_has(exec_mask, i) || (skip_state && state_ord[i] >= 0)) {
            const uint8_t *lane0 = r.p;
            if (i == 0 && ws->column_bytes) ws->column_bytes[s->num_columns] += r.p - buf;
            if (skip_lane(&r) < 0) goto fail;
            if (column_null_lane(sl) && state_ord[i] < 0 && (int)i != ladder_column && skip_lane(&r) < 0) goto fail;
            if ((sl->column_flags & AURA_COL_EXCEPTIONS) &&
                dec_exceptions(&r, ws, i, n, NULL, 1, sl->phys_kind == AURA_KIND_INT64) < 0) goto fail;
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
                    if (DEC_LANE(&sub, res_buf, NULL, 0, NULL, 1, n, NULL) < 0) goto fail;
                    if (out_cols && mask_has(want_mask, (uint32_t)i) && out_cols[i].nulls) {
                        for (int64_t k = 0; k < n; k++) spc_buf[k] = (uint8_t)(res_buf[k] != 0);
                        emit_nulls_col(spc_buf, n, &out_cols[i], off);
                    }
                } else if (out_cols && mask_has(want_mask, (uint32_t)i)) {
                    emit_nulls_col(NULL, n, &out_cols[i], off);
                }
            } else if (out_cols && mask_has(want_mask, (uint32_t)i)) {
                emit_nulls_col(NULL, n, &out_cols[i], off);
            }
            if (out_cols && mask_has(want_mask, (uint32_t)i) && out_cols[i].data) {
                uint8_t *dst16 = (uint8_t *)out_cols[i].data + 16 * off;
                if (dec_lane_bytes16(&sub, dst16, n) < 0 || sub.p != sub.end) goto fail;
            }
            continue;
        }

        int want_this = (out_cols && mask_has(want_mask, (uint32_t)i) && out_cols[i].data != NULL);
        int want_f64  = want_this ? ((out_cols[i].out_is_f64 & OUT_F64_BITS) != 0) : 0;

        /* Zero-copy direct decode into caller's int64 buffer when eligible! */
        if (want_this && !want_f64 && sl->phys_kind == AURA_KIND_INT64 && n > 0) {
            col_i64[i] = (int64_t *)out_cols[i].data + off;
            col_direct[i] = 1;
        }
        if (sl->column_flags & AURA_COL_NULLABLE) {
            col_null[i] = ws_get_null(ws, i, n);
            if (!col_null[i]) { rc = AURA_ERR_NOMEM; goto fail; }
        }

        int nctx = 1;
        build_column_ctx(s, i, n_parent, n_child, col_i64, gc_local, snap_column, ctx_buf, &nctx);

        if (!col_i64[i] && !(want_this && sl->phys_kind == AURA_KIND_BOOL && !column_needed_later[i] &&
                             sl->pred_op == AURA_OP_FLIP && !(sl->column_flags & (AURA_COL_OMIT_WHEN_ZERO | AURA_COL_EXCEPTIONS)))) {
            col_i64[i] = ws_get_col(ws, i, n);
            if (!col_i64[i]) { rc = AURA_ERR_NOMEM; goto fail; }
        }

        /* Coupled OP_LADDER & OP_STATE: batch-decode SIMD residual lanes first, then replay once! */
        if ((int)i == ladder_column) {
            /* 8 items past the end for ladder_lead_prices, and 4 KiB of room to place the residuals half a
               page away from the prices: they are read right after prices are stored a few rows back, and
               two buffers at the same page offset would make every such load wait on the stores */
            int64_t lneed = (n < 262144 ? 262144 : n) + 8 + 512;
            if (ws->ladder_cap < lneed) {
                int64_t *lp = (int64_t *)realloc(ws->ladder_res, sizeof(int64_t) * (size_t)lneed);
                if (!lp) { rc = AURA_ERR_NOMEM; goto fail; }
                ws->ladder_res = lp;
                ws->ladder_cap = lneed;
            }
            {
                uintptr_t want = ((uintptr_t)col_i64[i] + 2048 - (uintptr_t)ws->ladder_res) & 4095;
                ladder_res = ws->ladder_res + (want >> 3);
            }
            if (DEC_LANE(&r, ladder_res, NULL, 0, nctx > 1 ? ctx_buf : NULL, nctx, n, NULL) < 0) goto fail;
            if (ladder_mode == 2) {
                memset(ladder_res + n, 0, 8 * sizeof(int64_t));
                ladder_lead_prices(s, ladder_res, col_i64[i], gc_local, init_px, n_parent, n);
            } else if (ladder_mode == 3) {
#ifndef AURA_NO_SNAP_REPLAY
                /* a block of snapshots whose quantities are replayed: the merge replay rebuilds each run's prices
                   as it goes (snap_replay), else here */
                int all_snap = need_child_replay && snap_column >= 0 && col_i64[snap_column] && s->num_groups == 2 &&
                               n_state_cols > 0 && s->columns[state_columns[0]].ref_a == ladder_column;
                for (int64_t m = 0; m < n_parent && all_snap; m++) all_snap = col_i64[snap_column][m] != 0;
                prices_pending = all_snap;
#endif
                if (!prices_pending && ladder_prev_prices(s, ladder_res, col_i64[i], gc_local, init_px, n_parent) < 0) {
                    rc = AURA_ERR_NOMEM; goto fail;
                }
            }
        } else if (state_ord[i] >= 0) {
            int sc = state_ord[i];
            int64_t sneed = n < 262144 ? 262144 : n;
            if (ws->state_cap[sc] < sneed) {
                int64_t *sr = (int64_t *)realloc(ws->state_res[sc], sizeof(int64_t) * (size_t)sneed);
                uint8_t *ss = (uint8_t *)realloc(ws->state_spc[sc], (size_t)sneed);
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
            memset(state_spc[sc], 0, (size_t)(n ? n : 1));
            if (DEC_LANE(&r, state_res[sc], state_spc[sc], 3, nctx > 1 ? ctx_buf : NULL, nctx, n, NULL) < 0) goto fail;
        } else if ((sl->column_flags & AURA_COL_OMIT_WHEN_ZERO) && sl->cond_column < i && col_i64[sl->cond_column]) {
            const int64_t *cv = col_i64[sl->cond_column];
            const uint8_t *cn = col_null[sl->cond_column];
            int64_t act = 0;
            if (omit_dense[i]) act = n;
            else for (int64_t k = 0; k < n; k++)
                if ((!cn || !cn[k]) && cv[k] != 0) act++;
            if (DEC_LANE(&r, res_buf, spc_buf, 1, NULL, 1, act, NULL) < 0) goto fail;
            int64_t p = 0;
            int64_t *xv = col_i64[i];
            for (int64_t k = 0; k < n; k++) {
                if (!omit_dense[i] && ((cn && cn[k]) || cv[k] == 0)) {
                    xv[k] = 0;
                } else {
                    if (spc_buf[p]) {
                        if (col_null[i]) col_null[i][k] = 1;
                        xv[k] = 0;
                    } else {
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
                if (DEC_LANE(&r, res_buf, NULL, 0, NULL, 1, n, &null_const) < 0) goto fail;
                if (null_const && n > 0 && res_buf[0] == 0) {
                    col_null[i] = NULL; /* no null in this block: the column takes the paths of a non-null one */
                } else {
                    for (int64_t k = 0; k < n; k++) {
                        if ((uint64_t)res_buf[k] > 1) goto fail;
                        col_null[i][k] = (uint8_t)res_buf[k];
                    }
                }
            }

            if (op == AURA_OP_RAW) {
                if (DEC_LANE(&r, xv, spc_buf, 1, nctx > 1 ? ctx_buf : NULL, nctx, n, NULL) < 0) goto fail;
                if (col_null[i] && !memchr(spc_buf, 1, (size_t)n)) {
                    col_null[i] = NULL; /* no null in this block (the one special code of the lane is 1) */
                } else if (col_null[i]) {
                    memcpy(col_null[i], spc_buf, (size_t)n);
                    null_fill(xv, col_null[i], n, 1);
                }
            } else if (op == AURA_OP_STEP) {
                if (n > 1 && DEC_LANE(&r, xv + 1, NULL, 0, nctx > 1 ? ctx_buf : NULL, nctx, n - 1, &is_const) < 0) goto fail;
                else if (n <= 1 && skip_lane(&r) < 0) goto fail; /* the encoder writes a lane even for 0 rows */
                if (n > 0) simd_prefix_sum_i64(xv, n, seed0[i], is_const);
            } else if (op == AURA_OP_GRID) {
                if (n > 2 && DEC_LANE(&r, res_buf, NULL, 0, nctx > 1 ? ctx_buf : NULL, nctx, n - 2, &is_const) < 0) goto fail;
                else if (n <= 2 && skip_lane(&r) < 0) goto fail;
                if (n >= 1) xv[0] = seed0[i];
                if (n >= 2) xv[1] = seed1[i];
                if (n > 2 && is_const && res_buf[0] == 0) {
                    /* Fixed-interval grid (d2 == 0): pure constant step ramp! */
                    int64_t step = wdiff(seed1[i], seed0[i]);
                    xv[1] = step;
                    simd_prefix_sum_i64(xv, n, seed0[i], 1);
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
                if (n > 1 && DEC_LANE(&r, res_buf, NULL, 0, nctx > 1 ? ctx_buf : NULL, nctx, n - 1, &is_const) < 0) goto fail;
                else if (n <= 1 && skip_lane(&r) < 0) goto fail;
                if (want_this && sl->phys_kind == AURA_KIND_BOOL && !column_needed_later[i] &&
                    !(sl->column_flags & (AURA_COL_OMIT_WHEN_ZERO | AURA_COL_EXCEPTIONS))) {
                    /* straight into the caller's buffer, as bytes or as a bitmap */
                    int want_bmap = (out_cols[i].out_is_f64 & AURA_OUT_BITMAP_VALS) && ((off & 7) == 0);
                    if (n == 0) {
                        /* nothing to produce */
                    } else if (is_const && n > 1 && res_buf[0] == 0) {
                        int v0 = (int)(seed0[i] & 1);
                        if (want_bmap) pack_u8_to_bitmap(NULL, n, (uint8_t *)out_cols[i].data + (off >> 3), v0, 0);
                        else memset((uint8_t *)out_cols[i].data + off, v0, (size_t)n);
                    } else if (n == 1) {
                        uint8_t v0 = (uint8_t)(seed0[i] & 1);
                        if (want_bmap) ((uint8_t *)out_cols[i].data)[off >> 3] = v0;
                        else ((uint8_t *)out_cols[i].data)[off] = v0;
                    } else {
                        memmove(res_buf + 1, res_buf, sizeof(int64_t) * (size_t)(n - 1));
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
                } else if (is_const && n > 1 && res_buf[0] == 0) {
                    int64_t v0 = seed0[i] & 1;
                    for (int64_t k = 0; k < n; k++) xv[k] = v0;
                } else {
                    /* Fast VPCLMULQDQ + VPSHUFB prefix-XOR into spc_buf, then widen/emit */
                    memmove(res_buf + 1, res_buf, sizeof(int64_t) * (size_t)(n - 1));
                    simd_prefix_xor_u8(res_buf, spc_buf, n, (uint8_t)seed0[i]);
                    for (int64_t k = 0; k < n; k++) xv[k] = spc_buf[k];
                }
            } else if (op == AURA_OP_DIFF) {
                if (DEC_LANE(&r, res_buf, spc_buf, 1, nctx > 1 ? ctx_buf : NULL, nctx, n, &is_const) < 0) goto fail;
                if (col_null[i] && !memchr(spc_buf, 1, (size_t)n)) col_null[i] = NULL; /* no null in this block */
                const int64_t *restrict va = col_i64[sl->ref_a];
                if (ref_shift[i] == 0) {
                    if (is_const && res_buf[0] == 0 && !col_null[i])
                        memcpy(xv, va, sizeof(int64_t) * (size_t)n);
                    else
                        for (int64_t k = 0; k < n; k++) xv[k] = wadd(va[k], res_buf[k]);
                } else {
                    int ks = ref_shift[i];
                    for (int64_t k = 0; k < n; k++) xv[k] = wadd(scale10(va[k], ks), res_buf[k]);
                }
                if (col_null[i]) { memcpy(col_null[i], spc_buf, (size_t)n); null_fill(xv, col_null[i], n, 1); }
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
                if (DEC_LANE(&r, res_buf, NULL, 0, nctx > 1 ? ctx_buf : NULL, nctx, n, &is_const) < 0) goto fail;
                const int64_t *restrict va = col_i64[sl->ref_a], *restrict vb = col_i64[sl->ref_b];
                int eff_shift = (int)s->columns[sl->ref_a].scale + (int)s->columns[sl->ref_b].scale - (int)sl->scale - ref_shift[i];
                if (is_const && res_buf[0] == 0) {
                    for (int64_t k = 0; k < n; k++) xv[k] = eval_product_pred(va[k], vb[k], eff_shift);
                } else {
                    for (int64_t k = 0; k < n; k++)
                        xv[k] = wadd(eval_product_pred(va[k], vb[k], eff_shift), res_buf[k]);
                }
            } else if (op == AURA_OP_KEY_STEP || op == AURA_OP_KEY_STATE) {
                int kst = op == AURA_OP_KEY_STATE;
                if (kst) memset(spc_buf, 0, (size_t)(n ? n : 1));
                if (DEC_LANE(&r, res_buf, kst ? spc_buf : NULL, kst ? 3 : 0, nctx > 1 ? ctx_buf : NULL, nctx, n, NULL) < 0)
                    goto fail;
                int krc = key_rebuild(op, xv, col_i64[sl->ref_a], n, res_buf, spc_buf);
                if (krc == -2) { rc = AURA_ERR_NOMEM; goto fail; }
            } else if (op == AURA_OP_DELTA_DIFF) {
                if (n > 1 && DEC_LANE(&r, xv + 1, NULL, 0, nctx > 1 ? ctx_buf : NULL, nctx, n - 1, &is_const) < 0) goto fail;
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
            } else if (op == AURA_OP_FLOAT_EXPR) {
                if (DEC_LANE(&r, res_buf, NULL, 0, nctx > 1 ? ctx_buf : NULL, nctx, n, NULL) < 0) goto fail;
                const AuraColumn *sa = &s->columns[sl->ref_a], *sb = sl->ref_b != AURA_NO_COLUMN ? &s->columns[sl->ref_b] : NULL;
                const int64_t *va = col_i64[sl->ref_a], *vb = sb ? col_i64[sl->ref_b] : NULL;
                for (int64_t k = 0; k < n; k++)
                    xv[k] = fexpr_unord(sl, wadd(fexpr_row(sl, fexpr_k[i], sa, va, sb, vb, k), res_buf[k]));
            }
            if (sl->column_flags & AURA_COL_EXCEPTIONS) {
                int erc = dec_exceptions(&r, ws, i, n, col_null[i], 0, sl->phys_kind == AURA_KIND_INT64);
                if (erc == -2) { rc = AURA_ERR_NOMEM; goto fail; }
                if (erc < 0) goto fail;
            }
        }

        /* Execute fused L2-cache replay once all needed OP_LADDER + OP_STATE lanes are unpacked! */
        if (!child_replayed && need_child_replay && (int)i == replay_trigger_column) {
            child_replayed = 1;
            int px_scale  = (ladder_column >= 0) ? s->columns[ladder_column].scale : 0;
            int qty_scale = (n_state_cols > 0) ? s->columns[state_columns[0]].scale : 0;
            double p10_px = P10D[px_scale <= 22 ? px_scale : 0];
            double p10_qt = P10D[qty_scale <= 22 ? qty_scale : 0];
            int32_t dk = dsink ? dsink->depth_k : 0;
            int64_t top_bpx[64], top_bqt[64], top_apx[64], top_aqt[64];

            if (dsink && dsink->out_ts && s->ts_column >= 0 && col_i64[s->ts_column])
                memcpy(dsink->out_ts + p_row0, col_i64[s->ts_column], sizeof(int64_t) * (size_t)n_parent);
            if (dsink && dsink->out_ts_nulls) {
                if (s->ts_column >= 0 && col_null[s->ts_column])
                    memcpy(dsink->out_ts_nulls + p_row0, col_null[s->ts_column], (size_t)n_parent);
                else
                    memset(dsink->out_ts_nulls + p_row0, 0, (size_t)n_parent);
            }

            /* Replay dispatch (no hashing where it can be avoided):
               - a block made only of snapshots: the merge replay (snap_replay, two-sided price books);
               - any other narrow block, or a snapshot block the merge replay hands back: dense_replay for
                 blocks in modes 2 and 3 without snapshots (prices known, one row loop), flat_replay for the
                 rest (prices of modes 0 and 1 rebuilt in the pass, snapshots by generation);
               - a block whose keys spread too wide: the BookHT (generic replay below). */
            int dense_done = 0, snap_done = 0;
            const int64_t *snapv = (snap_column >= 0 && col_i64[snap_column]) ? col_i64[snap_column] : NULL;
            int has_snap = 0, all_snap = snapv != NULL && n_parent > 0;
            if (snapv)
                for (int64_t m = 0; m < n_parent; m++) { int z = snapv[m] != 0; has_snap |= z; all_snap &= z; }
#ifndef AURA_NO_SNAP_REPLAY /* builds without the merge replay (the tests compare the replays) */
            if (all_snap && seed_parsed && s->num_groups == 2 && s->key_mode == AURA_KEY_GROUP_PRICE &&
                ladder_column >= 0 && ladder_res && n_state_cols > 0 && s->columns[state_columns[0]].ref_a == ladder_column) {
                int ok = 1;
                for (int sc = 0; sc < n_state_cols && ok; sc++) ok = state_res[sc] != NULL;
                if (ok) {
                    SnapJob SJ = {
                        .s = s, .n_parent = n_parent, .n_child = n_child, .gc = gc_local, .ladder_res = ladder_res,
                        .ladder_mode = ladder_mode, .init_px = init_px, .nsc = n_state_cols,
                        .state_res = state_res, .state_spc = state_spc, .px_out = col_i64[ladder_column],
                        .dsink = dsink, .p_row0 = p_row0, .p10_px = p10_px, .p10_qt = p10_qt,
                        .rebuild3 = prices_pending
                    };
                    for (int sc = 0; sc < n_state_cols; sc++)
                        SJ.st_out[sc] = keep_state_col[sc] ? col_i64[state_columns[sc]] : NULL;
                    int src = snap_replay(ws, &SJ);
                    if (src == -2) { rc = AURA_ERR_NOMEM; goto fail; }
                    /* else (1: not in book order, or parked prices too wide) the replays below start again from
                       the seed; the outputs are all written again there */
                    snap_done = src == 0;
                }
            }
#endif
            /* mode-3 prices left to the merge replay that it did not take: rebuilt now */
            if (!snap_done && prices_pending &&
                ladder_prev_prices(s, ladder_res, col_i64[ladder_column], gc_local, init_px, n_parent) < 0) {
                rc = AURA_ERR_NOMEM; goto fail;
            }
            if (!snap_done && seed_parsed && n_state_cols > 0 && state_res[0] && s->key_mode == AURA_KEY_GROUP_PRICE &&
                n_child > 0) {
                int64_t *sout[MAX_STATE_COLS] = {0};
                for (int sc = 0; sc < n_state_cols; sc++)
                    if (keep_state_col[sc]) sout[sc] = col_i64[state_columns[sc]];
                const int64_t *keys = col_i64[s->columns[state_columns[0]].ref_a];
                int drc;
                if (ladder_mode >= 2 && !has_snap)
                    drc = dense_replay(s, ws, n_parent, n_child, gc_local, keys, n_state_cols, state_res, state_spc,
                                       sout, depth_view ? dsink : NULL, p_row0, p10_px, p10_qt);
                else
                    drc = flat_replay(s, ws, n_parent, n_child, gc_local,
                                      ladder_column >= 0 && ladder_res && ladder_mode < 2, ladder_mode,
                                      ladder_column >= 0 ? col_i64[ladder_column] : NULL, ladder_res, init_px, keys, snapv,
                                      n_state_cols, state_res, state_spc, sout, depth_view ? dsink : NULL, p_row0,
                                      p10_px, p10_qt);
                if (drc == -2) { rc = AURA_ERR_NOMEM; goto fail; }
                dense_done = drc == 1;
            }
            if (seed_parsed && !dense_done && !snap_done && seed_to_bht(ws, bht, seed_groups, n_state_cols) < 0) {
                rc = AURA_ERR_NOMEM; goto fail;
            }

            int64_t pos = 0;
            /* best prices and their window serve the ladder (modes 0 and 1) and the depth view */
            const int group_price = s->key_mode == AURA_KEY_GROUP_PRICE && (ladder_mode < 2 || depth_view);
            const int rebuild_px = ladder_mode < 2;
            for (int64_t m = 0; m < ((dense_done || snap_done) ? 0 : n_parent); m++) {
                int is_snap = (snap_column >= 0 && col_i64[snap_column] && col_i64[snap_column][m] != 0);
                if (is_snap) bht->gen++;
                /* Snapshot message: what bht_finish_snapshot would find, gathered while the levels go by (see
                   below); valid while no level is touched twice and resting prices come best first */
                int64_t snap_live0 = bht->nlive, snap_touched_live = 0;
                int snap_slow = !(n_state_cols > 0 && state_res[0]);
                int64_t snap_best[2] = {0, 0};
                int snap_have[2] = {0, 0};
                uint64_t snap_bits[2][4] = {{0}};
                for (int g = 0; g < s->num_groups; g++) {
                    int64_t cnt = gc_local[g][m];
                    if (cnt > 0) {
                        int dir = s->group_dirs[g];
                        if (dir == 0) dir = (g == 0 && s->num_groups >= 2) ? -1 : 1;

                        if (rebuild_px && ladder_column >= 0 && ladder_res) {
                            int64_t *px = col_i64[ladder_column] + pos;
                            int64_t r0  = ladder_res[pos];
                            if (n_state_cols > 0 && s->key_mode == AURA_KEY_GROUP_PRICE && g < 2 && bht->has_best[g]) {
                                px[0] = (g == 0) ? wdiff(bht->best_px[0], r0) : wadd(bht->best_px[1], r0);
                            } else if (bht->has_lead_px[g]) {
                                px[0] = (dir < 0) ? wdiff(bht->prev_lead_px[g], r0) : wadd(bht->prev_lead_px[g], r0);
                            } else {
                                px[0] = wadd(init_px[g], r0);
                            }
                            bht->prev_lead_px[g] = px[0];
                            bht->has_lead_px[g]  = 1;
                            for (int64_t k = 1; k < cnt; k++) {
                                int64_t pg = (ladder_mode && g < 2) ? bht_next_gap(bht, g, px[k - 1]) : 1;
                                px[k] = (dir < 0)
                                    ? wdiff(px[k - 1], wadd(ladder_res[pos + k], pg))
                                    : wadd(px[k - 1], wadd(ladder_res[pos + k], pg));
                            }
                        }

                        if (n_state_cols > 0 && state_res[0]) {
                            uint8_t kg = (s->key_mode == AURA_KEY_GROUP_PRICE) ? (uint8_t)g : 0;
                            int key_column = s->columns[state_columns[0]].ref_a;
                            const int64_t *keys = col_i64[key_column] + pos;
                            for (int64_t k = 0; k < cnt; k++) {
                                BookEnt *e = bht_get_or_insert(bht, kg, keys[k]);
                                if (!e) { rc = AURA_ERR_NOMEM; goto fail; }
                                if (is_snap) {
                                    snap_slow |= e->gen == bht->gen;           /* touched twice */
                                    snap_touched_live += e->live_pos != 0;     /* resting before the message */
                                    e->gen = bht->gen;
                                }
                                for (int sc = 0; sc < n_state_cols; sc++) {
                                    int sidx = state_columns[sc];
                                    if (!state_res[sc]) continue;
                                    /* 0: cur + residual, 1: zero, 2: previous value, 3: unchanged (selects:
                                       the codes are mixed item by item) */
                                    uint8_t spc = state_spc[sc][pos + k];
                                    int64_t cur = e->curr[sc], prv = e->prev[sc];
                                    int64_t nv = wadd(cur, state_res[sc][pos + k]);
                                    nv = spc == 1 ? 0 : nv;
                                    nv = spc == 2 ? prv : nv;
                                    nv = spc == 3 ? cur : nv;
                                    e->prev[sc] = spc == 3 ? prv : cur;
                                    e->curr[sc] = nv;
                                    if (keep_state_col[sc]) col_i64[sidx][pos + k] = nv;
                                }
                                bht_sync_live(bht, e);
                                if (!is_snap && group_price && g < 2)
                                    bht_update_bbo(bht, g, keys[k], e->curr[0]);
                                if (is_snap && group_price && g < 2 && e->curr[0] > 0) {
                                    int64_t key = keys[k];
                                    if (!snap_have[g]) { snap_best[g] = key; snap_have[g] = 1; }
                                    else if (g == 0 ? key > snap_best[0] : key < snap_best[1]) snap_slow = 1;
                                    uint64_t d = (g == 0) ? (uint64_t)snap_best[0] - (uint64_t)key
                                                          : (uint64_t)key - (uint64_t)snap_best[1];
                                    if (d < 256) snap_bits[g][d >> 6] |= 1ULL << (d & 63);
                                }
                            }
                        }
                        pos += cnt;
                    }
                }
                if (is_snap && n_state_cols > 0 && snap_slow) {
                    bht_finish_snapshot(bht, n_state_cols, group_price, s->num_groups);
                } else if (is_snap && n_state_cols > 0) {
                    /* Every level of the message was touched once, so the resting levels the snapshot did not
                       list are the snap_live0 - snap_touched_live untouched ones: evict them as
                       bht_finish_snapshot does (from the end of the live list, so the list ends up the same) and
                       stop there. The resting levels are then exactly the ones gathered above, and their best
                       price came first on each side, so the masks gathered against it are the full rebuild. */
                    int64_t stale = snap_live0 - snap_touched_live;
                    for (int64_t q = bht->nlive - 1; q >= 0 && stale > 0; q--) {
                        BookEnt *e = &bht->t[bht->live[q]];
                        if (e->gen == bht->gen) continue;
                        for (int sc = 0; sc < n_state_cols; sc++) { e->prev[sc] = e->curr[sc]; e->curr[sc] = 0; }
                        bht_sync_live(bht, e);
                        stale--;
                    }
                    if (group_price) {
                        for (int g = 0; g < 2 && g < s->num_groups; g++) {
                            bht->has_best[g] = (uint8_t)snap_have[g];
                            bht->best_px[g]  = snap_have[g] ? snap_best[g] : 0;
                            memcpy(bht->bbo_bits[g], snap_bits[g], 32);
                        }
                    }
                }

                /* Emit materialized Top-K BBO / Depth snapshot for parent message m */
                if (dk > 0) {
                    int32_t dcap = dk <= 64 ? dk : 64;
                    bht_extract_top_k(bht, 0, dcap, top_bpx, top_bqt);
                    bht_extract_top_k(bht, 1, dcap, top_apx, top_aqt);
                    int64_t base = (p_row0 + m) * dk;
                    if (dsink->as_float) {
                        double *obp = (double *)dsink->bid_px + base, *obq = (double *)dsink->bid_qty + base;
                        double *oap = (double *)dsink->ask_px + base, *oaq = (double *)dsink->ask_qty + base;
                        for (int32_t d = 0; d < dcap; d++) {
                            obp[d] = (top_bpx[d] == INT64_MIN) ? NAN : ((double)top_bpx[d] / p10_px);
                            obq[d] = (double)top_bqt[d] / p10_qt;
                            oap[d] = (top_apx[d] == INT64_MIN) ? NAN : ((double)top_apx[d] / p10_px);
                            oaq[d] = (double)top_aqt[d] / p10_qt;
                        }
                    } else {
                        memcpy((int64_t *)dsink->bid_px + base, top_bpx, sizeof(int64_t) * (size_t)dcap);
                        memcpy((int64_t *)dsink->bid_qty + base, top_bqt, sizeof(int64_t) * (size_t)dcap);
                        memcpy((int64_t *)dsink->ask_px + base, top_apx, sizeof(int64_t) * (size_t)dcap);
                        memcpy((int64_t *)dsink->ask_qty + base, top_aqt, sizeof(int64_t) * (size_t)dcap);
                    }
                }
            }
        }
    }

    if (r.err || r.p != r.end) goto fail;

    /* Emit requested columns into caller buffers */
    if (out_cols) {
        for (uint32_t i = 0; i < s->num_columns; i++) {
            if (!mask_has(want_mask, (uint32_t)i) || col_emitted[i]) continue;
            const AuraColumn *sl = &s->columns[i];
            if (sl->phys_kind == AURA_KIND_BYTES16 || !out_cols[i].data) continue;
            int64_t n   = (sl->axis == 0) ? n_parent : n_child;
            int64_t off = (sl->axis == 0) ? p_row0 : c_row0;
            if (sl->phys_kind == AURA_KIND_BOOL) {
                const int64_t *xv = col_i64[i];
                if ((out_cols[i].out_is_f64 & AURA_OUT_BITMAP_VALS) && ((off & 7) == 0)) {
                    for (int64_t k = 0; k < n; k++) spc_buf[k] = (uint8_t)(xv[k] != 0);
                    pack_u8_to_bitmap(spc_buf, n, (uint8_t *)out_cols[i].data + (off >> 3), 0, 0);
                } else {
                    uint8_t *dst = (uint8_t *)out_cols[i].data + off;
                    for (int64_t k = 0; k < n; k++) dst[k] = (uint8_t)(xv[k] != 0);
                }
                emit_nulls_col(col_null[i], n, &out_cols[i], off);
            } else if (sl->phys_kind == AURA_KIND_STR) {
                /* A present row must hold a valid id; NULL / omitted rows carry a forward-filled (or 0) value,
                   so they may also be 0 in an empty dictionary. */
                int32_t *dst = (int32_t *)out_cols[i].data + off;
                const int64_t *xv = col_i64[i];
                uint64_t lim = (uint64_t)str_counts[i], lim_absent = lim ? lim : 1;
                const uint8_t *nl = col_null[i];
                const int64_t *cv = NULL;
                const uint8_t *cn = NULL;
                if ((sl->column_flags & AURA_COL_OMIT_WHEN_ZERO) && sl->cond_column < i && col_i64[sl->cond_column]) {
                    cv = col_i64[sl->cond_column];
                    cn = col_null[sl->cond_column];
                }
                for (int64_t k = 0; k < n; k++) {
                    int absent = (nl && nl[k]) || (cv && ((cn && cn[k]) || cv[k] == 0));
                    if ((uint64_t)xv[k] >= (absent ? lim_absent : lim)) { rc = AURA_ERR_CORRUPT; goto fail; }
                    dst[k] = (int32_t)xv[k];
                }
                emit_nulls_col(col_null[i], n, &out_cols[i], off);
            } else if (col_direct[i]) {
                emit_nulls_col(col_null[i], n, &out_cols[i], off);
                if (sl->column_flags & AURA_COL_EXCEPTIONS) {
                    rc = apply_int_exceptions(ws, i, col_i64[i], sl->scale, &out_cols[i], off, n);
                    if (rc != AURA_OK) goto fail;
                }
            } else {
                int exc = (sl->column_flags & AURA_COL_EXCEPTIONS) != 0;
                int wide = exc && sl->phys_kind == AURA_KIND_INT64;
                /* a double's exceptions cannot be ticks: such a FLOAT64 column is only handed out as doubles */
                if (exc && !wide && !(out_cols[i].out_is_f64 & OUT_F64_BITS)) { rc = AURA_ERR_ARGS; goto fail; }
                emit_numeric_col(col_i64[i], col_null[i], n, sl->scale, out_cols[i].out_is_f64,
                                 out_cols[i].data, out_cols[i].nulls, off, use_nt);
                if (wide) {
                    rc = apply_int_exceptions(ws, i, col_i64[i], sl->scale, &out_cols[i], off, n);
                    if (rc != AURA_OK) goto fail;
                } else if (exc && ws->exc_n[i] > 0) {
                    apply_exceptions(ws, i, col_i64[i], sl->scale, (double *)out_cols[i].data + off);
                }
            }
        }
    }

    /* Wide view: level columns as one column per level, converted in place first */
    if (dsink && dsink->wide_cols[0] + dsink->wide_cols[1] > 0) {
        for (uint32_t i = 0; i < s->num_columns; i++) {
            if (!dsink->wide_out[i] || s->columns[i].axis != 1 || !col_i64[i]) continue;
            const AuraColumn *sl = &s->columns[i];
            const uint64_t *x = (const uint64_t *)col_i64[i];
            uint64_t empty = 0;
            if (dsink->wide_f64[i]) {
                emit_numeric_col(col_i64[i], NULL, n_child, sl->scale, 1, res_buf, NULL, 0, 0);
                x = (const uint64_t *)res_buf;
                double nan = NAN;
                memcpy(&empty, &nan, 8);
            }
            rc = wide_scatter(x, n_parent, n_child, gc_local, dsink->wide_cols, dsink->wide_out[i],
                              dsink->wide_absent[i], p_row0, empty);
            if (rc != AURA_OK) goto fail;
        }
    }

    rc = AURA_OK;

fail:
    return rc;
}
#undef DEC_LANE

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
/* The values of a column whose logical type is narrower than its int64 lane must fit that type (docs/SPEC.md
   10): int8 .. uint32, date32 and time32, float16 bit patterns. Checked on the int64 output of a block (every
   row: the writer stores 0 under a null); a file that holds 300 in a uint8 column is damaged. */
static int check_narrow_out(const AuraSchema *s, const AuraMask *want_mask, const AuraColOut *out_cols,
                            int64_t p_row0, int64_t c_row0, int64_t n_parent, int64_t n_child) {
    for (uint32_t i = 0; i < s->num_columns; i++) {
        const AuraColumn *sl = &s->columns[i];
        if (sl->phys_kind != AURA_KIND_INT64 || !mask_has(want_mask, i)) continue;
        /* every narrow range is 2^bits values from lo: v fits when (v - lo) >> bits is 0, a branch-free OR
           over the rows that the compiler vectorizes */
        int64_t lo;
        int bits;
        switch (sl->logical.type) {
        case AURA_T_INT8:  lo = INT8_MIN;  bits = 8;  break;
        case AURA_T_INT16: lo = INT16_MIN; bits = 16; break;
        case AURA_T_INT32: case AURA_T_DATE32: case AURA_T_TIME32: lo = INT32_MIN; bits = 32; break;
        case AURA_T_UINT8: lo = 0; bits = 8; break;
        case AURA_T_UINT16: case AURA_T_FLOAT16: lo = 0; bits = 16; break;
        case AURA_T_UINT32: lo = 0; bits = 32; break;
        default: continue;
        }
        const AuraColOut *o = &out_cols[i];
        if (!o->data || (o->out_is_f64 & (OUT_F64_BITS | AURA_OUT_BITMAP_VALS))) continue;
        int64_t n = sl->axis ? n_child : n_parent;
        const int64_t *v = (const int64_t *)o->data + (sl->axis ? c_row0 : p_row0);
        uint64_t acc = 0;
        for (int64_t r = 0; r < n; r++) acc |= ((uint64_t)v[r] - (uint64_t)lo) >> bits;
        if (acc) return AURA_ERR_CORRUPT;
    }
    return AURA_OK;
}

/* decode_block of the instruction-set variant in use (AURA_ISA=scalar: the baseline pass) */
static int decode_block_isa(const AuraSchema *s, const int64_t *str_counts, WorkerScratch *ws, const uint8_t *buf,
                            int64_t len, int64_t exp_parent, int64_t exp_child, int64_t child_before,
                            int64_t p_row0, int64_t c_row0, const AuraMask *exec_mask, const AuraMask *want_mask,
                            AuraColOut *out_cols, int64_t **out_group_counts, const DepthSink *dsink, int use_nt) {
    int rc;
#if defined(AURA_X86)
    if (isa() >= ISA_AVX2)
        rc = decode_block_avx2_pass(s, str_counts, ws, buf, len, exp_parent, exp_child, child_before, p_row0,
                                    c_row0, exec_mask, want_mask, out_cols, out_group_counts, dsink, use_nt);
    else
#endif
        rc = decode_block(s, str_counts, ws, buf, len, exp_parent, exp_child, child_before, p_row0, c_row0,
                          exec_mask, want_mask, out_cols, out_group_counts, dsink, use_nt);
    if (rc == AURA_OK && out_cols)
        rc = check_narrow_out(s, want_mask, out_cols, p_row0, c_row0, exp_parent, exp_child);
    return rc;
}
#endif
