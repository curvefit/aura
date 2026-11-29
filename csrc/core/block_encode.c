/* block_encode.c: block encoder: exceptions and encode_block.
   May call: util, lane_encode, book, schema, predictors, planner.
   docs/SPEC.md: 4.2-4.6. Included by the unity file csrc/aura.c. */

/* Encode one self-contained block (advancing writer's persistent BookHT state if 2-axis OP_STATE is used) */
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

static int enc_exceptions(BufW *out, const AuraColumn *sl, const AuraColIn *in, int64_t off, int64_t n,
                          const int64_t *ticks, const uint8_t *nulls, int profile) {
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

static int encode_block(const AuraSchema *s, BookHT *bht,
                        const ColumnHint *in_hints, ColumnHint *out_hints,
                        int64_t n_parent, int64_t n_child,
                        const int64_t *const *group_counts,
                        const AuraColIn *cols, int64_t p_off, int64_t c_off,
                        BufW *out_block, int64_t *out_min_ts, int64_t *out_max_ts) {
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

    int64_t max_rows = (n_parent > n_child ? n_parent : n_child) + 8;
    int64_t *col_i64[AURA_MAX_COLUMNS] = {0};
    int64_t *res_buf = (int64_t *)malloc(sizeof(int64_t) * (size_t)max_rows);
    uint8_t *spc_buf = (uint8_t *)malloc((size_t)max_rows);
    uint8_t *ctx_buf = (uint8_t *)malloc((size_t)max_rows);
    int64_t *gc_local[AURA_MAX_GROUPS] = {0};
    int64_t *ladder_res = NULL, *ladder_walk = NULL;
    int64_t *lead_r0 = NULL;  /* LEAD_AUTO deciding: the first rows' mode-2 residuals (others unused) */
    int64_t *prev_res = NULL; /* LEAD_AUTO deciding: the mode-3 residuals */
    uint8_t *is_first = NULL;
    int ladder_mode = 0; /* 0: gap to the previous level minus one tick; 1: gap minus the walk prediction */
    int64_t *state_res[MAX_STATE_COLS] = {0};
    uint8_t *state_spc[MAX_STATE_COLS] = {0};
    int rc = AURA_ERR_NOMEM;
    if (!res_buf || !spc_buf || !ctx_buf) goto fail;

    /* Extract integer representations of all non-BYTES16 columns for this block */
    for (uint32_t i = 0; i < s->num_columns; i++) {
        const AuraColumn *sl = &s->columns[i];
        int64_t n = (sl->axis == 0) ? n_parent : n_child;
        int64_t off = (sl->axis == 0) ? p_off : c_off;
        if (sl->phys_kind != AURA_KIND_BYTES16 && n > 0) {
            col_i64[i] = (int64_t *)malloc(sizeof(int64_t) * (size_t)n);
            if (!col_i64[i]) goto fail;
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

    /* Child axis header: child_rows, group count lanes, BookHT seed, initial group prices */
    int64_t init_px[AURA_MAX_GROUPS] = {0};
    if (s->num_groups > 0) {
        bw_uv(out_block, (uint64_t)n_child);
        for (int g = 0; g < s->num_groups; g++) {
            gc_local[g] = (int64_t *)malloc(sizeof(int64_t) * (size_t)n_parent);
            if (!gc_local[g]) goto fail;
            memcpy(gc_local[g], group_counts[g] + p_off, sizeof(int64_t) * (size_t)n_parent);
            if (enc_lane_int(out_block, gc_local[g], NULL, 0, NULL, 1, n_parent, 0, s->profile) < 0) goto fail;
        }
        if (n_state_cols > 0) {
            int seed_groups = (s->key_mode == AURA_KEY_GROUP_PRICE) ? s->num_groups : 1;
            if (bht_write_seed(out_block, bht, seed_groups, n_state_cols, s->profile) < 0) goto fail;
            /* Normalize BookHT at block boundary so encoder state matches decoder's bht_read_seed! */
            if (bht_compact(bht, n_state_cols) < 0) goto fail;
            if (s->key_mode == AURA_KEY_GROUP_PRICE) {
                if (s->num_groups >= 1) bht_rebuild_side_bbo(bht, 0);
                if (s->num_groups >= 2) bht_rebuild_side_bbo(bht, 1);
            }
        }
        /* Blocks decode on their own: the lead price of each group starts fresh in every block */
        memset(bht->prev_lead_px, 0, sizeof(bht->prev_lead_px));
        memset(bht->has_lead_px, 0, sizeof(bht->has_lead_px));
        if (ladder_column >= 0 && n_child > 0) {
            /* Find each group's very first price in this block as fallback anchor when HT side is empty */
            int64_t pos = 0;
            uint8_t got_init[AURA_MAX_GROUPS] = {0};
            for (int64_t m = 0; m < n_parent; m++) {
                for (int g = 0; g < s->num_groups; g++) {
                    int64_t cnt = gc_local[g][m];
                    if (cnt > 0 && !got_init[g]) { init_px[g] = col_i64[ladder_column][pos]; got_init[g] = 1; }
                    pos += cnt;
                }
            }
            for (int g = 0; g < s->num_groups; g++) bw_sv(out_block, init_px[g]);
        }
    }

    /* Pre-compute coupled OP_LADDER & OP_STATE residuals in one pass over messages! */
    int ladder_can_walk = s->num_groups > 0 && ladder_column >= 0 && n_state_cols > 0 &&
                          s->key_mode == AURA_KEY_GROUP_PRICE && n_child > 0;
    /* Mode 2 (lead): prices coded without the book, so that they decode without the replay. LEAD: every block;
       LEAD_AUTO: the first block chooses it when its price residuals cost at most LADDER_LEAD_FACTOR times those
       of the better book mode, by the estimate below (later blocks keep the first block's mode, as for modes 0
       and 1). Mode 3 (PREV): mode 2 or 3, the cheaper; LEAD_AUTO prices mode 3 too and takes it when an eighth
       cheaper than mode 2 under the same rule (a hint of 3 then fixes it). A block that uses mode 2 or 3 sets its
       prefix flag (writer_write_header, after the first block with a ladder mode byte); once the header is out, a
       mode whose flag it lacks is denied, so PREV then keeps the first block's mode in every block. */
    /* Once the header is written, a mode whose prefix flag it lacks is denied (writer_write_header) */
    const uint8_t ladder_deny = (out_hints && ladder_column >= 0) ? out_hints[ladder_column].ladder_deny : 0;
    const int may2 = !(ladder_deny & (1u << 2)), may3 = !(ladder_deny & (1u << 3));
    int ladder_prev = ladder_can_walk && (s->columns[ladder_column].pred_param & AURA_LADDER_PREV);
    int ladder_auto = ladder_can_walk && !ladder_prev && (s->columns[ladder_column].pred_param & AURA_LADDER_LEAD_AUTO) &&
                      !(s->columns[ladder_column].pred_param & AURA_LADDER_LEAD);
    int ladder_fixed = ladder_prev ? (!may3 ? 2 : !may2 ? 3 : -2) /* mode 2 or 3, whichever costs less */
                     : (ladder_can_walk && (s->columns[ladder_column].pred_param & AURA_LADDER_LEAD)) ? 2
                     : (ladder_can_walk && in_hints && in_hints[ladder_column].shift_ready &&
                        s->profile != AURA_PROFILE_SMALL)
                     ? (int)in_hints[ladder_column].ladder_mode : -1;
    int ladder_lead = ladder_fixed == 2;
    if (s->num_groups > 0 && (ladder_column >= 0 || n_state_cols > 0) && n_child > 0) {
        if (ladder_column >= 0) {
            ladder_res = (int64_t *)malloc(sizeof(int64_t) * (size_t)n_child);
            if (!ladder_res) goto fail;
            if (ladder_can_walk && ladder_fixed < 0) {
                ladder_walk = (int64_t *)malloc(sizeof(int64_t) * (size_t)n_child);
                if (!ladder_walk) goto fail;
                if (ladder_auto && may2) { /* mode 2 priced next to the book modes */
                    lead_r0 = (int64_t *)malloc(sizeof(int64_t) * (size_t)n_child);
                    is_first = (uint8_t *)calloc((size_t)n_child, 1);
                    if (!lead_r0 || !is_first) goto fail;
                }
                if (ladder_auto && may3) { /* and mode 3 */
                    prev_res = (int64_t *)malloc(sizeof(int64_t) * (size_t)n_child);
                    if (!prev_res) goto fail;
                }
            }
        }
        for (int sc = 0; sc < n_state_cols; sc++) {
            state_res[sc] = (int64_t *)malloc(sizeof(int64_t) * (size_t)n_child);
            state_spc[sc] = (uint8_t *)calloc((size_t)n_child, 1);
            if (!state_res[sc] || !state_spc[sc]) goto fail;
        }

        int64_t pos = 0;
        for (int64_t m = 0; m < n_parent; m++) {
            int is_snap = (snap_column >= 0 && col_i64[snap_column][m] != 0);
            if (is_snap) bht->gen++;
            for (int g = 0; g < s->num_groups; g++) {
                int64_t cnt = gc_local[g][m];
                if (cnt <= 0) continue;
                int dir = s->group_dirs[g];
                if (dir == 0) dir = (g == 0 && s->num_groups >= 2) ? -1 : 1;

                /* 1. OP_LADDER residuals relative to live BBO (before this side's updates) */
                if (ladder_column >= 0) {
                    const int64_t *px = col_i64[ladder_column] + pos;
                    int64_t r0;
                    if (!ladder_lead && !ladder_prev && ladder_fixed != 3 && n_state_cols > 0 &&
                        s->key_mode == AURA_KEY_GROUP_PRICE && g < 2 && bht->has_best[g]) {
                        r0 = (g == 0) ? wdiff(bht->best_px[0], px[0]) : wdiff(px[0], bht->best_px[1]);
                    } else if (bht->has_lead_px[g]) {
                        r0 = (dir < 0) ? wdiff(bht->prev_lead_px[g], px[0]) : wdiff(px[0], bht->prev_lead_px[g]);
                    } else {
                        r0 = wdiff(px[0], init_px[g]);
                    }
                    ladder_res[pos] = r0;
                    if (lead_r0) {
                        lead_r0[pos] = bht->has_lead_px[g]
                            ? ((dir < 0) ? wdiff(bht->prev_lead_px[g], px[0]) : wdiff(px[0], bht->prev_lead_px[g]))
                            : wdiff(px[0], init_px[g]);
                        is_first[pos] = 1;
                    }
                    bht->prev_lead_px[g] = px[0];
                    bht->has_lead_px[g]  = 1;
                    if (ladder_fixed == 1) {
                        for (int64_t k = 1; k < cnt; k++) {
                            int64_t pg = (g < 2) ? bht_next_gap(bht, g, px[k - 1]) : 1;
                            int64_t gap = (dir < 0) ? wdiff(px[k - 1], px[k]) : wdiff(px[k], px[k - 1]);
                            ladder_res[pos + k] = wdiff(gap, pg);
                        }
                    } else {
                        for (int64_t k = 1; k < cnt; k++) {
                            ladder_res[pos + k] = (dir < 0)
                                ? wdiff(wdiff(px[k - 1], px[k]), 1)
                                : wdiff(wdiff(px[k], px[k - 1]), 1);
                        }
                        if (ladder_walk && !ladder_prev) {
                            ladder_walk[pos] = r0;
                            for (int64_t k = 1; k < cnt; k++) {
                                int64_t pg = (g < 2) ? bht_next_gap(bht, g, px[k - 1]) : 1;
                                ladder_walk[pos + k] = wdiff(wadd(ladder_res[pos + k], 1), pg);
                            }
                        }
                    }
                }

                /* 2. OP_STATE transitions on BookHT + live BBO update */
                if (n_state_cols > 0) {
                    uint8_t kg = (s->key_mode == AURA_KEY_GROUP_PRICE) ? (uint8_t)g : 0;
                    int key_column = s->columns[state_columns[0]].ref_a;
                    const int64_t *keys = col_i64[key_column] + pos;
                    for (int64_t k = 0; k < cnt; k++) {
                        BookEnt *e = bht_get_or_insert(bht, kg, keys[k]);
                        if (!e) goto fail;
                        if (is_snap) e->gen = bht->gen;
                        for (int sc = 0; sc < n_state_cols; sc++) {
                            int sidx = state_columns[sc];
                            int64_t v = col_i64[sidx][pos + k];
                            int64_t cur = e->curr[sc], prv = e->prev[sc];
                            if (v == 0) {
                                state_spc[sc][pos + k] = 1; /* Wipe */
                                state_res[sc][pos + k] = 0;
                                e->prev[sc] = cur;
                                e->curr[sc] = 0;
                            } else if (v == cur) {
                                state_spc[sc][pos + k] = 3; /* Same */
                                state_res[sc][pos + k] = 0;
                            } else if (prv != 0 && v == prv) {
                                state_spc[sc][pos + k] = 2; /* Undo */
                                state_res[sc][pos + k] = 0;
                                e->prev[sc] = cur;
                                e->curr[sc] = v;
                            } else {
                                state_spc[sc][pos + k] = 0; /* Delta */
                                state_res[sc][pos + k] = wdiff(v, cur);
                                e->prev[sc] = cur;
                                e->curr[sc] = v;
                            }
                        }
                        bht_sync_live(bht, e);
                        if (!is_snap && s->key_mode == AURA_KEY_GROUP_PRICE && g < 2)
                            bht_update_bbo(bht, g, keys[k], e->curr[0]);
                    }
                }
                pos += cnt;
            }
            if (is_snap && n_state_cols > 0)
                bht_finish_snapshot(bht, n_state_cols, s->key_mode == AURA_KEY_GROUP_PRICE, s->num_groups);
        }
    } else if (s->num_groups > 0 && n_state_cols > 0 && snap_column >= 0 && col_i64[snap_column]) {
        /* A block whose messages carry no levels at all can still hold snapshots, and an empty snapshot
           clears the book. Skipping it would hand stale levels to the next block's seed. */
        for (int64_t m = 0; m < n_parent; m++) {
            if (col_i64[snap_column][m] == 0) continue;
            bht->gen++;
            bht_finish_snapshot(bht, n_state_cols, s->key_mode == AURA_KEY_GROUP_PRICE, s->num_groups);
        }
    }

    /* Prices coded without the book: ladder_res holds mode 2 (lead, then gaps), ladder_walk mode 3; under AUTO,
       prev_res holds mode 3 next to modes 0, 1 and 2; a block fixed to mode 3 by the first block's choice codes
       it in ladder_res */
    if (ladder_prev && ladder_walk &&
        ladder_prev_residuals(s, col_i64[ladder_column], gc_local, init_px, n_parent, ladder_walk) < 0)
        goto fail;
    if (prev_res && ladder_prev_residuals(s, col_i64[ladder_column], gc_local, init_px, n_parent, prev_res) < 0)
        goto fail;
    if (ladder_fixed == 3 && ladder_res &&
        ladder_prev_residuals(s, col_i64[ladder_column], gc_local, init_px, n_parent, ladder_res) < 0)
        goto fail;
    if (ladder_can_walk) {
        if (ladder_fixed >= 0) {
            ladder_mode = ladder_fixed;
        } else if (ladder_prev) {
            uint64_t cost_gap = 0, cost_walk = 0;
            for (int64_t k = 0; k < n_child; k++) {
                uint64_t a = (uint64_t)(ladder_res[k] < 0 ? ~ladder_res[k] : ladder_res[k]);
                uint64_t b = (uint64_t)(ladder_walk[k] < 0 ? ~ladder_walk[k] : ladder_walk[k]);
                cost_gap  += a ? (uint64_t)(66 - __builtin_clzll(a)) : (ladder_res[k] != 0);
                cost_walk += b ? (uint64_t)(66 - __builtin_clzll(b)) : (ladder_walk[k] != 0);
            }
            ladder_mode = 2;
            if (cost_walk < cost_gap) {
                ladder_mode = 3;
                int64_t *t = ladder_res; ladder_res = ladder_walk; ladder_walk = t;
            }
        } else {
            /* Keep whichever residual set is cheaper for this block; one byte tells the reader which */
            uint64_t cost_gap = 0, cost_walk = 0;
            for (int64_t k = 0; k < n_child; k++) {
                uint64_t a = (uint64_t)(ladder_res[k] < 0 ? ~ladder_res[k] : ladder_res[k]);
                uint64_t b = (uint64_t)(ladder_walk[k] < 0 ? ~ladder_walk[k] : ladder_walk[k]);
                cost_gap  += a ? (uint64_t)(66 - __builtin_clzll(a)) : (ladder_res[k] != 0);
                cost_walk += b ? (uint64_t)(66 - __builtin_clzll(b)) : (ladder_walk[k] != 0);
            }
            uint64_t cost_lead = cost_gap;
            if (lead_r0) { /* mode 2 = mode 0 with the first rows against the lead price */
                for (int64_t k = 0; k < n_child; k++) {
                    if (!is_first[k]) continue;
                    uint64_t a = (uint64_t)(ladder_res[k] < 0 ? ~ladder_res[k] : ladder_res[k]);
                    uint64_t b = (uint64_t)(lead_r0[k] < 0 ? ~lead_r0[k] : lead_r0[k]);
                    cost_lead -= a ? (uint64_t)(66 - __builtin_clzll(a)) : (ladder_res[k] != 0);
                    cost_lead += b ? (uint64_t)(66 - __builtin_clzll(b)) : (lead_r0[k] != 0);
                }
            }
            uint64_t cost_prev = UINT64_MAX;
            if (prev_res) {
                cost_prev = 0;
                for (int64_t k = 0; k < n_child; k++) {
                    uint64_t a = (uint64_t)(prev_res[k] < 0 ? ~prev_res[k] : prev_res[k]);
                    cost_prev += a ? (uint64_t)(66 - __builtin_clzll(a)) : (prev_res[k] != 0);
                }
            }
            uint64_t cost_best = cost_walk < cost_gap ? cost_walk : cost_gap;
            /* mode 3 only when clearly cheaper than mode 2 (whose prices rebuild faster): an eighth less */
            if (prev_res && cost_prev * 8 < cost_lead * 7 &&
                (double)cost_prev <= LADDER_LEAD_FACTOR * (double)cost_best) {
                ladder_mode = 3;
                memcpy(ladder_res, prev_res, sizeof(int64_t) * (size_t)n_child);
            } else if (lead_r0 && (double)cost_lead <= LADDER_LEAD_FACTOR * (double)cost_best) {
                ladder_mode = 2;
                for (int64_t k = 0; k < n_child; k++)
                    if (is_first[k]) ladder_res[k] = lead_r0[k];
            } else if (cost_walk < cost_gap) {
                ladder_mode = 1;
                int64_t *t = ladder_res; ladder_res = ladder_walk; ladder_walk = t;
            }
            if (out_hints && !out_hints[ladder_column].shift_ready) {
                out_hints[ladder_column].ladder_mode = (uint8_t)ladder_mode;
                out_hints[ladder_column].shift_ready = 1;
            }
        }
        bw_u8(out_block, (uint8_t)ladder_mode);
        if (out_hints) out_hints[ladder_column].ladder_used |= (uint8_t)(1u << ladder_mode);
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
            BufW b16w = {0};
            if (in_nulls && (sl->column_flags & AURA_COL_NULLABLE)) {
                bw_u8(&b16w, 1); /* has nulllane */
                for (int64_t k = 0; k < n; k++) res_buf[k] = in_nulls[k] ? 1 : 0;
                if (enc_lane_int(&b16w, res_buf, NULL, 0, NULL, 1, n, 0, s->profile) < 0) { free(b16w.data); goto fail; }
            } else if (sl->column_flags & AURA_COL_NULLABLE) {
                bw_u8(&b16w, 0);
            }
            const uint8_t *src16 = (const uint8_t *)cols[i].data + 16 * off;
            if (enc_lane_bytes16(&b16w, src16, n) < 0) { free(b16w.data); goto fail; }
            bw_uv(out_block, (uint64_t)b16w.len);
            bw_bytes(out_block, b16w.data, b16w.len);
            free(b16w.data);
            continue;
        }

        const ColumnHint *ih = in_hints ? &in_hints[i] : NULL;
        ColumnHint *oh = out_hints ? &out_hints[i] : NULL;
        int nctx = 1;
        build_column_ctx(s, i, n_parent, n_child, col_i64, gc_local, snap_column, ctx_buf, &nctx);

        if ((int)i == ladder_column && ladder_res) {
            if (enc_lane_hinted(out_block, ladder_res, NULL, 0, nctx > 1 ? ctx_buf : NULL, nctx, n, 0, s->profile,
                                ih, oh) < 0) goto fail;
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
        int64_t lane_n = n;
        int has_null = 0;
        uint8_t op = sl->pred_op;

        if (column_null_lane(sl)) {
            for (int64_t k = 0; k < n; k++) res_buf[k] = (in_nulls && in_nulls[k]) ? 1 : 0;
            if (enc_lane_int(out_block, res_buf, NULL, 0, NULL, 1, n, 0, s->profile) < 0) goto fail;
        }

        if (op == AURA_OP_RAW) {
            if (!in_nulls) {
                if (n > 0) memcpy(res_buf, xv, sizeof(int64_t) * (size_t)n); /* xv is NULL in a block without rows */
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
            for (int64_t k = 0; k < n; k++)
                res_buf[k] = wdiff(fexpr_ord(sl, xv[k]), fexpr_row(sl, fexpr_k[i], sa, va, sb, vb, k));
        }

        int allow_cp = 1; /* the lane coder keeps copy symbols only where they are cheaper */
        const uint8_t *lane_spc = has_null ? spc_buf : NULL;
        int lane_nsp = has_null ? 1 : 0;
        if (op == AURA_OP_KEY_STATE) { lane_spc = spc_buf; lane_nsp = 3; } /* wipe, undo, same (as STATE) */
        if (enc_lane_hinted(out_block, res_buf, lane_spc, lane_nsp,
                            nctx > 1 ? ctx_buf : NULL, nctx, lane_n, allow_cp, s->profile, ih, oh) < 0) goto fail;
        if ((sl->column_flags & AURA_COL_EXCEPTIONS) &&
            enc_exceptions(out_block, sl, &cols[i], off, n, xv, in_nulls, s->profile) < 0) goto fail;
    }

    rc = out_block->err ? out_block->err : AURA_OK;

fail:
    for (uint32_t i = 0; i < s->num_columns; i++) free(col_i64[i]);
    for (int g = 0; g < AURA_MAX_GROUPS; g++) free(gc_local[g]);
    free(ladder_res);
    free(ladder_walk);
    free(lead_r0);
    free(prev_res);
    free(is_first);
    for (int sc = 0; sc < MAX_STATE_COLS; sc++) { free(state_res[sc]); free(state_spc[sc]); }
    free(res_buf); free(spc_buf); free(ctx_buf);
    return rc;
}
