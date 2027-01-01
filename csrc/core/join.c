/* join.c: files joined block by block (aura_join: docs/SPEC.md 3.12) and files repaired (aura_repair: 3.13).
   Both write a new file through the container writer from the blocks of files that exist: a block is copied byte
   for byte (its checksum with it) whenever its bytes stay valid in the new file (including when files differ only
   in Format 1.2 key_stats, decoding only missing key columns), and is coded again (in parallel waves when dicts
   are already merged) only when block bytes must change (a text id that the merged dictionary numbers differently
   or unified schema conversions).
   May call: everything before it (the writer, the container, the reader, the plan bytes).
   Included by the unity file csrc/aura.c. */

/* A writer for a copy of files of one schema (the schema and derived columns of a file that exists, so text forms
   are allowed, unlike the explicit-schema writer), on path, or in memory when path is NULL */
static int join_writer_open(AuraWriter **out, const char *path, const AuraSchema *schema, const AuraDerived *derived) {
    *out = NULL;
    if (isa_check() != AURA_OK) return AURA_ERR_ISA;
    AuraWriter *w = writer_alloc();
    if (!w) return terr(AURA_ERR_NOMEM, "out of memory");
    w->schema = *schema;
    w->schema.book_flags &= (uint8_t)~AURA_BOOK_EMPTY_ROWS; /* a fact of the rows: set from the files below */
    if (schema->num_derived) {
        w->derived = (AuraDerived *)malloc(sizeof(AuraDerived) * schema->num_derived);
        if (!w->derived) { free(w); return terr(AURA_ERR_NOMEM, "out of memory"); }
        memcpy(w->derived, derived, sizeof(AuraDerived) * schema->num_derived);
    }
    int rc = AURA_OK;
    if (path) rc = writer_create_file(w, path, 0);
    if (rc != AURA_OK) { aura_writer_close(w); return rc; }
    *out = w;
    return AURA_OK;
}

/* Flush dictionary journal only when at least one dictionary column has entries not yet logged. */
static int join_log_dicts_if_dirty(AuraWriter *w) {
    if (!w->dict_fp) return AURA_OK;
    for (uint32_t i = 0; i < w->schema.num_columns; i++) {
        if (col_has_dict(&w->schema.columns[i]) && w->dict_logged[i] < w->dicts[i].count)
            return writer_log_dicts(w);
    }
    return AURA_OK;
}

/* Extract a single stored key-stat slot from file f, block b into *out. */
static void file_block_key_stat_one(const AuraFile *f, int64_t b, int8_t slot, KeyStatTmp *out) {
    const KeyBlkStat *ks = &f->key_stats[b * (int64_t)f->nkey_cols + slot];
    memset(out, 0, sizeof *out);
    out->has_null = ks->has_null;
    out->is_range = ks->is_range;
    out->count = ks->count;
    if (ks->is_range) {
        out->vals[0] = ks->lo;
        out->vals[1] = ks->hi;
    } else if (ks->count > 0) {
        memcpy(out->vals, f->key_set_vals + ks->set_off, sizeof(uint64_t) * ks->count);
    }
}

/* Block bytes p[0 .. len) of a file that exist, with their directory entry src (and key stats when w has key
   columns), as the writer's next block. Callers batch fflush(w->fp) per file / multi-MiB wave. */
static int writer_add_block(AuraWriter *w, const uint8_t *p, uint64_t len, const AuraBlockInfo *src,
                            const KeyStatTmp *kstats) {
    int rc = w->header_written ? AURA_OK : writer_write_header(w);
    if (rc != AURA_OK) return rc;
    if ((rc = writer_reserve_blocks(w, 1)) != AURA_OK) return rc;
    const int64_t bidx = w->nblocks++;
    AuraBlockInfo *bi = &w->blocks[bidx];
    bi->offset      = w->file_pos;
    bi->len         = len;
    bi->parent_rows = src->parent_rows;
    bi->child_rows  = src->child_rows;
    bi->parent_row0 = w->tot_parent;
    bi->child_row0  = w->tot_child;
    bi->min_ts      = src->min_ts;
    bi->max_ts      = src->max_ts;
    bi->crc32       = src->crc32;
    if (w->nkey_cols > 0) {
        if (!kstats) return terr(AURA_ERR_CORRUPT, "internal error: missing block key statistics");
        if ((rc = writer_store_key_stats(w, bidx, kstats)) != AURA_OK) return rc;
    }
    if ((rc = join_log_dicts_if_dirty(w)) != AURA_OK) return rc;
    if ((rc = writer_emit_bytes(w, p, (int64_t)len)) != AURA_OK) return rc;
    w->tot_parent += src->parent_rows;
    w->tot_child  += src->child_rows;
    return AURA_OK;
}

/* Zero-copy transfer of w->mem_out into caller's (*out_buf, *out_len) when out_path == NULL. */
static int writer_take_mem_out(AuraWriter *w, uint8_t **out_buf, int64_t *out_len) {
    if (w->mem_out.data) {
        *out_buf = w->mem_out.data;
        *out_len = w->mem_out.len;
        w->mem_out.data = NULL;
        w->mem_out.len = w->mem_out.cap = 0;
        return AURA_OK;
    }
    if (!(*out_buf = (uint8_t *)malloc(1))) return terr(AURA_ERR_NOMEM, "out of memory");
    *out_len = 0;
    return AURA_OK;
}

static void join_add_book_counts(AuraBookCounts *dst, const AuraBookCounts *src) {
    dst->blocks          += src->blocks;
    dst->blocks_mode2    += src->blocks_mode2;
    dst->blocks_mode3    += src->blocks_mode3;
    dst->blocks_wide     += src->blocks_wide;
    if (src->max_levels > dst->max_levels) dst->max_levels = src->max_levels;
    dst->messages        += src->messages;
    dst->messages_repeat += src->messages_repeat;
    dst->runs_unsorted   += src->runs_unsorted;
}

/* The description line of a file's notes area (3.1.1), when its checksum holds; NULL when it has none */
static char *notes_description(const AuraFile *f) {
    const char *text = NULL;
    uint32_t len = 0;
    if (aura_file_notes(f, &text, &len) != AURA_OK || !text) return NULL;
    const char *key = "description: ";
    const size_t kl = strlen(key);
    for (uint32_t at = 0; at < len;) {
        const char *nl = (const char *)memchr(text + at, '\n', len - at);
        const uint32_t end = nl ? (uint32_t)(nl - text) : len;
        if (end - at > kl && !memcmp(text + at, key, kl)) {
            const size_t n = end - at - kl;
            char *d = (char *)malloc(n + 1);
            if (!d) return NULL;
            memcpy(d, text + at + kl, n);
            d[n] = 0;
            /* a description cut to fit ends in "..." in the area: not the caller's text, so not taken */
            if (n >= 3 && !memcmp(d + n - 3, "...", 3)) { free(d); return NULL; }
            return d;
        }
        at = end + 1;
    }
    return NULL;
}

/* Exact logical-type equality (including holding hints and not_null, unlike same_logical which allows batch hints
   to differ). Returns 0 on match, or 1 (type/params), 2 (not_null), 3 (holding hint). */
static int join_logical_diff(const AuraLogical *a, const AuraLogical *b) {
    if (!same_logical(a, b)) return 1;
    if (a->not_null != b->not_null) return 2;
    if (a->hold != b->hold || a->dict_index != b->dict_index || a->dict_ordered != b->dict_ordered) return 3;
    return 0;
}

static int join_same_text_form(const AuraColumn *a, const AuraColumn *b) {
    if (a->text_form != b->text_form) return 0;
    if (!a->text_form) return 1;
    if (a->text_arg != b->text_arg || a->text_ndig != b->text_ndig) return 0;
    if (a->text_form == AURA_TEXT_TEMPLATE &&
        (memcmp(a->text_pos, b->text_pos, a->text_ndig) || memcmp(a->text_lit, b->text_lit, a->text_arg)))
        return 0;
    return 1;
}

/* Reset a non-LADDER, non-primary-STATE column's predictor/context/omit to safe RAW/NONE when its own
   representation or a column it refers to changed while unifying compatible plans */
static void join_reset_col(AuraSchema *s, uint32_t j, int primary_state) {
    AuraColumn *c = &s->columns[j];
    if (c->pred_op == AURA_OP_LADDER || (int)j == primary_state) return;
    const int was_state = (c->pred_op == AURA_OP_STATE);
    c->pred_op = AURA_OP_RAW;
    c->pred_param = 0;
    c->ref_a = c->ref_b = c->ctx_column = c->cond_column = AURA_NO_COLUMN;
    c->ctx_mode = AURA_CTX_NONE;
    c->column_flags &= (uint8_t)~(AURA_COL_OMIT_WHEN_ZERO | AURA_COL_SHIFT_M1);
    if (was_state) {
        for (uint32_t k = j + 1; k < s->num_columns; k++) {
            if ((int)k == primary_state || s->columns[k].pred_op != AURA_OP_STATE) continue;
            AuraColumn *ck = &s->columns[k];
            ck->pred_op = AURA_OP_RAW;
            ck->pred_param = 0;
            ck->ref_a = ck->ref_b = ck->ctx_column = ck->cond_column = AURA_NO_COLUMN;
            ck->ctx_mode = AURA_CTX_NONE;
            ck->column_flags &= (uint8_t)~(AURA_COL_OMIT_WHEN_ZERO | AURA_COL_SHIFT_M1);
        }
    }
}

/* Reset any later column whose predictor, context or omit condition refers to column i */
static void join_reset_dependents(AuraSchema *s, uint32_t i, int primary_state) {
    for (uint32_t j = i + 1; j < s->num_columns; j++) {
        const AuraColumn *c = &s->columns[j];
        if (c->pred_op == AURA_OP_LADDER || (int)j == primary_state) continue;
        if (c->ref_a == i || c->ref_b == i || c->ctx_column == i ||
            ((c->column_flags & AURA_COL_OMIT_WHEN_ZERO) && c->cond_column == i))
            join_reset_col(s, j, primary_state);
    }
}

/* Demote a secondary STATE column (and any STATE column after it, keeping ladder+state contiguous per 3.4) to RAW */
static void join_demote_state(AuraSchema *s, uint32_t i, int primary_state) {
    for (uint32_t j = i; j < s->num_columns; j++) {
        if ((int)j == primary_state || s->columns[j].pred_op != AURA_OP_STATE) continue;
        join_reset_col(s, j, primary_state);
        join_reset_dependents(s, j, primary_state);
    }
}

/* Check whether a block encoded under f->schema decodes identically byte-for-byte under target_s (when its text
   dictionaries also have identity id maps). block_target <= target_s->block_target, profile, pred_param,
   AURA_ROLE_FOUND, and AURA_COL_KEY_STATS (footer directory only) do not change any block payload byte. */
static int join_blocks_match(const AuraSchema *fs, const AuraSchema *ts, const uint32_t *src_col) {
    if (fs->num_columns != ts->num_columns || fs->num_groups != ts->num_groups) return 0;
    for (uint32_t i = 0; i < ts->num_columns; i++) {
        if (src_col[i] != i) return 0;
        const AuraColumn *a = &fs->columns[i], *b = &ts->columns[i];
        /* the blocks of a places column state their own places (4.7) */
        const int scales = col_has_places(a) && col_has_places(b) ? a->logical.dec_scale == b->logical.dec_scale
                                                                  : a->scale == b->scale;
        if (a->phys_kind != b->phys_kind || a->axis != b->axis || !scales ||
            (a->column_flags & (uint8_t)~AURA_COL_KEY_STATS) != (b->column_flags & (uint8_t)~AURA_COL_KEY_STATS) ||
            a->pred_op != b->pred_op ||
            a->ref_a != b->ref_a || a->ref_b != b->ref_b || a->ctx_mode != b->ctx_mode ||
            a->ctx_column != b->ctx_column || a->cond_column != b->cond_column ||
            !join_same_text_form(a, b))
            return 0;
    }
    return 1;
}

static inline int join_col_name_match(const AuraColumn *c0, const AuraColumn *ck) {
    if (c0->role & AURA_ROLE_HIDDEN)
        return (ck->role & (uint8_t)~AURA_ROLE_FOUND) == (c0->role & (uint8_t)~AURA_ROLE_FOUND);
    return !(ck->role & AURA_ROLE_HIDDEN) && !strcmp(ck->name, c0->name);
}

/* Check shape compatibility of file f against the base file f0, filling src_col[0 .. s0->num_columns) with the
   matching column index in f->schema, and widening target_s / target_d in place so they can represent every file
   bit-exactly. Any un-joinable mismatch fails with an exact message naming the reason. */
static int join_unify_file(const AuraFile *f0, const char *p0, const AuraFile *f, const char *pk,
                           AuraSchema *ts, AuraDerived *td, uint32_t *src_col) {
    const AuraSchema *s0 = &f0->schema, *sk = &f->schema;
    if (sk->num_groups != s0->num_groups)
        return terr(AURA_ERR_PLAN, "cannot join '%s' to '%s': the files are coded differently (order-book groups: %u vs %u)",
                    pk, p0, sk->num_groups, s0->num_groups);
    for (int g = 0; g < s0->num_groups; g++)
        if (strcmp(sk->group_names[g], s0->group_names[g]) || sk->group_dirs[g] != s0->group_dirs[g])
            return terr(AURA_ERR_PLAN, "cannot join '%s' to '%s': the files are coded differently (order-book group %d "
                        "is '%s' dir=%d in '%s' and '%s' dir=%d in '%s')", pk, p0, g, sk->group_names[g],
                        (int)sk->group_dirs[g], pk, s0->group_names[g], (int)s0->group_dirs[g], p0);
    if (sk->key_mode != s0->key_mode)
        return terr(AURA_ERR_PLAN, "cannot join '%s' to '%s': the files are coded differently (order-book key mode "
                    "differs)", pk, p0);
    if ((sk->book_flags & (uint8_t)~AURA_BOOK_EMPTY_ROWS) != (s0->book_flags & (uint8_t)~AURA_BOOK_EMPTY_ROWS))
        return terr(AURA_ERR_PLAN, "cannot join '%s' to '%s': the files are coded differently (book flags differ: "
                    "snapshot or time presence does not match)", pk, p0);
    if (sk->num_columns != s0->num_columns)
        return terr(AURA_ERR_PLAN, "cannot join '%s' to '%s': the files are coded differently (%u stored columns vs %u)",
                    pk, p0, sk->num_columns, s0->num_columns);
    if (sk->num_derived != s0->num_derived)
        return terr(AURA_ERR_PLAN, "cannot join '%s' to '%s': the files are coded differently (%u derived columns vs %u)",
                    pk, p0, sk->num_derived, s0->num_derived);

    int lad0 = -1, pstate0 = -1, ladk = -1, pstatek = -1;
    for (uint32_t i = 0; i < s0->num_columns; i++) {
        if (s0->columns[i].pred_op == AURA_OP_LADDER && lad0 < 0) lad0 = (int)i;
        if (s0->columns[i].pred_op == AURA_OP_STATE && pstate0 < 0) pstate0 = (int)i;
        if (sk->columns[i].pred_op == AURA_OP_LADDER && ladk < 0) ladk = (int)i;
        if (sk->columns[i].pred_op == AURA_OP_STATE && pstatek < 0) pstatek = (int)i;
    }

    uint8_t used[AURA_MAX_COLUMNS] = {0};
    for (uint32_t i = 0; i < s0->num_columns; i++) {
        const AuraColumn *c0 = &s0->columns[i];
        int32_t m = -1;
        /* O(1) same-index fast path before O(C) fallback */
        if (!used[i] && join_col_name_match(c0, &sk->columns[i])) {
            m = (int32_t)i;
        } else {
            for (uint32_t j = 0; j < sk->num_columns; j++) {
                if (used[j]) continue;
                if (join_col_name_match(c0, &sk->columns[j])) { m = (int32_t)j; break; }
            }
        }
        if (m < 0)
            return terr(AURA_ERR_PLAN, "cannot join '%s' to '%s': the files are coded differently (column '%s' is missing "
                        "in '%s')", pk, p0, c0->name, pk);
        used[m] = 1;
        src_col[i] = (uint32_t)m;
        const AuraColumn *ck = &sk->columns[m];
        const int ld = join_logical_diff(&c0->logical, &ck->logical);
        if (ld == 1) {
            char t0[96], tk[96];
            type_text(&c0->logical, t0, sizeof t0);
            type_text(&ck->logical, tk, sizeof tk);
            return terr(AURA_ERR_PLAN, "cannot join '%s' to '%s': the files are coded differently (column '%s' is %s in "
                        "'%s' and %s in '%s')", pk, p0, c0->name, tk, pk, t0, p0);
        }
        if (ld == 2)
            return terr(AURA_ERR_PLAN, "cannot join '%s' to '%s': the files are coded differently (column '%s' is declared "
                        "not null in one file and nullable in the other)", pk, p0, c0->name);
        if (ld == 3)
            return terr(AURA_ERR_PLAN, "cannot join '%s' to '%s': the files are coded differently (column '%s' has a "
                        "different Arrow holding hint)", pk, p0, c0->name);
        if (!(c0->role & AURA_ROLE_HIDDEN) && c0->position != ck->position)
            return terr(AURA_ERR_PLAN, "cannot join '%s' to '%s': the files are coded differently (column '%s' is at "
                        "position %u in '%s' and %u in '%s')", pk, p0, c0->name, ck->position, pk, c0->position, p0);
        if (c0->axis != ck->axis)
            return terr(AURA_ERR_PLAN, "cannot join '%s' to '%s': the files are coded differently (column '%s' is a %s "
                        "column in '%s' and a %s column in '%s'; state message_columns= and level_columns=)", pk, p0,
                        c0->name, ck->axis ? "level" : "message", pk, c0->axis ? "level" : "message", p0);
        if ((c0->role & (uint8_t)~AURA_ROLE_FOUND) != (ck->role & (uint8_t)~AURA_ROLE_FOUND) ||
            ((c0->column_flags ^ ck->column_flags) & AURA_COL_SNAP_CLEAR))
            return terr(AURA_ERR_PLAN, "cannot join '%s' to '%s': the files are coded differently (column '%s' has a "
                        "different order-book role)", pk, p0, c0->name);
        if ((s0->ts_column == (int32_t)i) != (sk->ts_column == m))
            return terr(AURA_ERR_PLAN, "cannot join '%s' to '%s': the files are coded differently (the time column "
                        "differs)", pk, p0);
        if (((int)i == lad0) != (m == ladk) || ((int)i == pstate0) != (m == pstatek))
            return terr(AURA_ERR_PLAN, "cannot join '%s' to '%s': the files are coded differently (column '%s' has a "
                        "different order-book price/quantity role)", pk, p0, c0->name);
    }

    /* Derived columns (book side or wide-snapshot levels) */
    uint8_t dused[AURA_MAX_COLUMNS] = {0};
    for (uint32_t d = 0; d < s0->num_derived; d++) {
        const AuraDerived *d0 = &f0->derived[d];
        int32_t dm = -1;
        if (!dused[d] && !strcmp(f->derived[d].name, d0->name)) {
            dm = (int32_t)d;
        } else {
            for (uint32_t j = 0; j < sk->num_derived; j++) {
                if (!dused[j] && !strcmp(f->derived[j].name, d0->name)) { dm = (int32_t)j; break; }
            }
        }
        if (dm < 0)
            return terr(AURA_ERR_PLAN, "cannot join '%s' to '%s': the files are coded differently (derived column '%s' is "
                        "missing in '%s')", pk, p0, d0->name, pk);
        dused[dm] = 1;
        const AuraDerived *dk = &f->derived[dm];
        const int ld = join_logical_diff(&d0->logical, &dk->logical);
        if (ld)
            return terr(AURA_ERR_PLAN, "cannot join '%s' to '%s': the files are coded differently (derived column '%s' has "
                        "a different type or nullability)", pk, p0, d0->name);
        if (d0->position != dk->position || (d0->role & (uint8_t)~AURA_ROLE_FOUND) != (dk->role & (uint8_t)~AURA_ROLE_FOUND))
            return terr(AURA_ERR_PLAN, "cannot join '%s' to '%s': the files are coded differently (derived column '%s' has "
                        "a different position or role)", pk, p0, d0->name);
        if ((d0->role & AURA_ROLE_MASK) == AURA_ROLE_SIDE) {
            if (d0->value_len[0] != dk->value_len[0] || d0->value_len[1] != dk->value_len[1] ||
                memcmp(d0->value[0], dk->value[0], d0->value_len[0]) ||
                memcmp(d0->value[1], dk->value[1], d0->value_len[1]))
                return terr(AURA_ERR_PLAN, "cannot join '%s' to '%s': the files are coded differently (side column '%s' "
                            "has different bid/ask values)", pk, p0, d0->name);
        } else {
            if (d0->group != dk->group || d0->level != dk->level || src_col[d0->column] != dk->column)
                return terr(AURA_ERR_PLAN, "cannot join '%s' to '%s': the files are coded differently (derived level "
                            "column '%s' maps differently)", pk, p0, d0->name);
            if (td[d].missing != dk->missing) {
                if (td[d].missing == AURA_MISSING_NONE) td[d].missing = dk->missing;
                else if (dk->missing != AURA_MISSING_NONE)
                    return terr(AURA_ERR_PLAN, "cannot join '%s' to '%s': the files are coded differently (derived column "
                                "'%s' uses different missing-level markers)", pk, p0, d0->name);
            }
        }
    }

    /* Widen target_s so every column can store both f0 and f bit-exactly */
    if (sk->block_target > ts->block_target) ts->block_target = sk->block_target;
    ts->book_flags |= (uint8_t)(sk->book_flags & AURA_BOOK_EMPTY_ROWS);
    for (uint32_t i = 0; i < ts->num_columns; i++) {
        AuraColumn *ct = &ts->columns[i];
        const AuraColumn *ck = &sk->columns[src_col[i]];
        const int is_book_key = ((int)i == lad0 || (int)i == pstate0);
        if (ck->column_flags & AURA_COL_KEY_STATS) ct->column_flags |= AURA_COL_KEY_STATS;
        /* Secondary STATE columns must be STATE in every file, otherwise demote to RAW so no starting book is needed */
        if (ct->pred_op == AURA_OP_STATE && (int)i != pstate0 && ck->pred_op != AURA_OP_STATE)
            join_demote_state(ts, i, pstate0);
        if ((ck->column_flags & AURA_COL_NULLABLE) && !(ct->column_flags & AURA_COL_NULLABLE)) {
            if (is_book_key)
                return terr(AURA_ERR_PLAN, "cannot join '%s' to '%s': the files are coded differently (book column '%s' "
                            "is nullable in '%s')", pk, p0, ct->name, pk);
            if (ct->pred_op == AURA_OP_STATE) join_demote_state(ts, i, pstate0);
            ct->column_flags |= AURA_COL_NULLABLE;
        }
        /* Text columns: if text_form differs, unify as plain AURA_KIND_STR dictionary */
        if (ct->text_form != ck->text_form || !join_same_text_form(ct, ck)) {
            ct->phys_kind = AURA_KIND_STR;
            ct->scale = 0;
            ct->text_form = ct->text_arg = ct->text_ndig = 0;
            memset(ct->text_pos, 0, sizeof ct->text_pos);
            memset(ct->text_lit, 0, sizeof ct->text_lit);
            ct->column_flags &= (uint8_t)~(AURA_COL_EXCEPTIONS | AURA_COL_OMIT_WHEN_ZERO | AURA_COL_SHIFT_M1 |
                                           AURA_COL_UNSIGNED | AURA_COL_F32);
            join_reset_col(ts, i, pstate0);
            join_reset_dependents(ts, i, pstate0);
            continue;
        }
        /* Float columns: different decimal scale or f32/raw representation */
        if (ct->logical.type == AURA_T_FLOAT64 || ct->logical.type == AURA_T_FLOAT32) {
            if (ct->phys_kind != ck->phys_kind || ct->scale != ck->scale ||
                ((ct->column_flags ^ ck->column_flags) & AURA_COL_F32)) {
                if (is_book_key) {
                    if (ct->phys_kind != AURA_KIND_FLOAT64 || ck->phys_kind != AURA_KIND_FLOAT64 ||
                        ct->scale > 18 || ck->scale > 18)
                        return terr(AURA_ERR_PLAN, "cannot join '%s' to '%s': the files are coded differently (order-book "
                                    "column '%s' has incompatible float storage)", pk, p0, ct->name);
                    if (ck->scale > ct->scale) {
                        ct->scale = ck->scale;
                        join_reset_dependents(ts, i, pstate0);
                    }
                } else if (ct->logical.type == AURA_T_FLOAT64) {
                    ct->phys_kind = AURA_KIND_FLOAT64;
                    ct->scale = 255;
                    ct->column_flags &= (uint8_t)~(AURA_COL_EXCEPTIONS | AURA_COL_OMIT_WHEN_ZERO | AURA_COL_SHIFT_M1 |
                                                   AURA_COL_F32);
                    join_reset_col(ts, i, pstate0);
                    join_reset_dependents(ts, i, pstate0);
                } else {
                    ct->phys_kind = AURA_KIND_INT64;
                    ct->scale = 0;
                    ct->column_flags = (uint8_t)((ct->column_flags & AURA_COL_NULLABLE) | AURA_COL_F32);
                    join_reset_col(ts, i, pstate0);
                    join_reset_dependents(ts, i, pstate0);
                }
                continue;
            }
        }
        /* a decimal that one of the files stores at each block's own places (4.7) is stored so in the joined file */
        const int places = col_has_places(ct) || col_has_places(ck);
        if (col_has_places(ck) && !col_has_places(ct) && !is_book_key) ct->scale = ck->scale;
        if (ct->phys_kind != ck->phys_kind || (ct->scale != ck->scale && (is_book_key || !places)) ||
            ((ct->column_flags ^ ck->column_flags) & AURA_COL_UNSIGNED))
            return terr(AURA_ERR_PLAN, "cannot join '%s' to '%s': the files are coded differently (column '%s' has "
                        "incompatible physical storage: kind=%s scale=%u vs kind=%s scale=%u)", pk, p0, ct->name,
                        aura_code_name(AURA_NAME_KIND, ck->phys_kind), ck->scale,
                        aura_code_name(AURA_NAME_KIND, ct->phys_kind), ct->scale);
        if ((ck->column_flags & AURA_COL_EXCEPTIONS) && !(ct->column_flags & AURA_COL_EXCEPTIONS)) {
            if (is_book_key || ts->ts_column == (int32_t)i)
                return terr(AURA_ERR_PLAN, "cannot join '%s' to '%s': the files are coded differently (column '%s' has "
                            "exceptions in '%s')", pk, p0, ct->name, pk);
            if (ct->pred_op == AURA_OP_STATE) join_demote_state(ts, i, pstate0);
            ct->column_flags |= AURA_COL_EXCEPTIONS;
            ct->column_flags &= (uint8_t)~(AURA_COL_OMIT_WHEN_ZERO | AURA_COL_SHIFT_M1);
            ct->cond_column = AURA_NO_COLUMN;
        }
        /* OMIT_WHEN_ZERO on a text column drops strings where cond==0 (setting id=0); clear it unless every file
           has the same flag, cond_column, and entry 0 of the dictionary */
        if ((ct->column_flags & AURA_COL_OMIT_WHEN_ZERO) && (ct->phys_kind == AURA_KIND_STR || ct->text_form)) {
            int keep_omit = (ck->column_flags & AURA_COL_OMIT_WHEN_ZERO) && ct->cond_column < ts->num_columns &&
                            src_col[ct->cond_column] == ck->cond_column;
            if (keep_omit && ct->phys_kind == AURA_KIND_STR) {
                int64_t c0 = 0, ck_cnt = 0;
                const int64_t *o0 = NULL, *ok = NULL;
                const uint8_t *b0 = NULL, *bk = NULL;
                if (aura_file_str_dict(f0, i, &c0, &o0, &b0) != AURA_OK ||
                    aura_file_str_dict(f, src_col[i], &ck_cnt, &ok, &bk) != AURA_OK ||
                    c0 == 0 || ck_cnt == 0 || (o0[1] - o0[0]) != (ok[1] - ok[0]) ||
                    memcmp(b0 + o0[0], bk + ok[0], (size_t)(o0[1] - o0[0])) != 0)
                    keep_omit = 0;
            }
            if (!keep_omit) {
                ct->column_flags &= (uint8_t)~(AURA_COL_OMIT_WHEN_ZERO | AURA_COL_SHIFT_M1);
                ct->cond_column = AURA_NO_COLUMN;
                if (ct->pred_op == AURA_OP_DIFF) join_reset_col(ts, i, pstate0);
            }
        }
    }
    return AURA_OK;
}

/* Rescale an exact decimal tick t from scale s0 to s1 (0 <= s0 < s1 <= 18), verifying no overflow and IEEE-754
   bit-exactness for the logical float type (FLOAT64 or FLOAT32). Returns 0 on failure. */
static int join_rescale_tick(int64_t t, uint8_t s0, uint8_t s1, uint8_t log_type, int64_t *out) {
    static const int64_t P10I[19] = {
        1LL, 10LL, 100LL, 1000LL, 10000LL, 100000LL, 1000000LL, 10000000LL, 100000000LL, 1000000000LL,
        10000000000LL, 100000000000LL, 1000000000000LL, 10000000000000LL, 100000000000000LL,
        1000000000000000LL, 10000000000000000LL, 100000000000000000LL, 1000000000000000000LL
    };
    const int64_t mul = P10I[s1 - s0];
    if (t > INT64_MAX / mul || t < INT64_MIN / mul) return 0;
    const int64_t nt = t * mul;
    if (nt == INT64_MIN) return 0; /* INT64_MIN is reserved for missing price in depth views */
    const double d0 = (double)t / P10D[s0], d1 = (double)nt / P10D[s1];
    if (log_type == AURA_T_FLOAT32) {
        if (f64_to_f32_bits(d0) != f64_to_f32_bits(d1)) return 0;
    } else {
        if (memcmp(&d0, &d1, sizeof(double)) != 0) return 0;
    }
    *out = nt;
    return 1;
}

/* ---- Persistent per-worker recode buffer (eliminates per-block malloc/free churn) ----------------------- */
#define JOIN_TF_BATCH 4096

typedef struct {
    AuraColOut *outs;
    AuraColIn  *cin;
    void      **extra;
    size_t     *out_dcap;
    size_t     *out_ncap;
    size_t     *out_hcap;
    size_t     *extra_cap;
    uint32_t    ncols_fs;
    uint32_t    ncols_ts;
    int64_t    *gc[AURA_MAX_GROUPS];
    size_t      gc_cap[AURA_MAX_GROUPS];
    int64_t    *book_cur;
    size_t      book_cur_cap;
    uint8_t    *tf_buf;
    size_t      tf_buf_cap;
    int64_t     tf_offs[JOIN_TF_BATCH + 1];
} RecodeBuf;

static void recode_buf_free(RecodeBuf *rb) {
    if (!rb) return;
    for (uint32_t i = 0; rb->outs && i < rb->ncols_fs; i++) {
        free(rb->outs[i].data);
        free(rb->outs[i].nulls);
        free(rb->outs[i].hi);
    }
    for (uint32_t i = 0; rb->extra && i < rb->ncols_ts; i++) free(rb->extra[i]);
    for (int g = 0; g < AURA_MAX_GROUPS; g++) free(rb->gc[g]);
    free(rb->outs);
    free(rb->cin);
    free(rb->extra);
    free(rb->out_dcap);
    free(rb->out_ncap);
    free(rb->out_hcap);
    free(rb->extra_cap);
    free(rb->book_cur);
    free(rb->tf_buf);
    memset(rb, 0, sizeof *rb);
}

static int recode_buf_init(RecodeBuf *rb, uint32_t ncols_fs, uint32_t ncols_ts) {
    if (rb->outs && rb->ncols_fs >= ncols_fs && rb->ncols_ts >= ncols_ts) return AURA_OK;
    recode_buf_free(rb);
    rb->outs      = (AuraColOut *)calloc(ncols_fs ? ncols_fs : 1, sizeof(AuraColOut));
    rb->out_dcap  = (size_t *)calloc(ncols_fs ? ncols_fs : 1, sizeof(size_t));
    rb->out_ncap  = (size_t *)calloc(ncols_fs ? ncols_fs : 1, sizeof(size_t));
    rb->out_hcap  = (size_t *)calloc(ncols_fs ? ncols_fs : 1, sizeof(size_t));
    rb->cin       = (AuraColIn *)calloc(ncols_ts ? ncols_ts : 1, sizeof(AuraColIn));
    rb->extra     = (void **)calloc(ncols_ts ? ncols_ts : 1, sizeof(void *));
    rb->extra_cap = (size_t *)calloc(ncols_ts ? ncols_ts : 1, sizeof(size_t));
    if (!rb->outs || !rb->out_dcap || !rb->out_ncap || !rb->out_hcap ||
        !rb->cin || !rb->extra || !rb->extra_cap) {
        recode_buf_free(rb);
        return terr(AURA_ERR_NOMEM, "out of memory");
    }
    rb->ncols_fs = ncols_fs;
    rb->ncols_ts = ncols_ts;
    return AURA_OK;
}

static int rb_ensure_bytes(void **ptr, size_t *cap, size_t need) {
    if (need == 0) need = 1;
    if (need <= *cap && *ptr) return AURA_OK;
    void *np = realloc(*ptr, need);
    if (!np) return terr(AURA_ERR_NOMEM, "out of memory");
    *ptr = np;
    *cap = need;
    return AURA_OK;
}

/* Load block b's own starting book seed from f into dst_book before recoding block b, mapping any string STATE
   column ids and rescaling price/quantity ticks if ts widened their decimal scale. */
static int join_load_block_book_into(WBook *dst_book, const AuraSchema *ts, const AuraFile *f, int64_t b,
                                     const uint32_t *src_col, int32_t *const *map, WorkerScratch *ws, RecodeBuf *rb) {
    const AuraSchema *fs = &f->schema;
    if (ts->num_groups == 0) return AURA_OK;
    int dst_lad = -1, src_lad = -1, dst_S = 0, src_S = 0;
    int dst_scol[MAX_STATE_COLS], src_scol[MAX_STATE_COLS];
    for (uint32_t i = 0; i < ts->num_columns; i++) {
        if (ts->columns[i].pred_op == AURA_OP_LADDER && dst_lad < 0) dst_lad = (int)i;
        if (ts->columns[i].pred_op == AURA_OP_STATE && dst_S < MAX_STATE_COLS) dst_scol[dst_S++] = (int)i;
    }
    for (uint32_t i = 0; i < fs->num_columns; i++) {
        if (fs->columns[i].pred_op == AURA_OP_LADDER && src_lad < 0) src_lad = (int)i;
        if (fs->columns[i].pred_op == AURA_OP_STATE && src_S < MAX_STATE_COLS) src_scol[src_S++] = (int)i;
    }
    for (int g = 0; g < ts->num_groups; g++) dst_book->n[g] = 0;
    const AuraBlockInfo *bi = &f->blocks[b];
    if (dst_lad < 0 || src_lad < 0 || dst_S == 0 || bi->parent_rows == 0) return AURA_OK;
    BufR r = {f->data + bi->offset, f->data + bi->offset + bi->len, 0};
    const uint64_t np = br_uv(&r), nc = br_uv(&r);
    if (r.err || (int64_t)np != bi->parent_rows || (int64_t)nc != bi->child_rows)
        return terr(AURA_ERR_CORRUPT, "block %lld is damaged", (long long)b);
    for (int g = 0; g < fs->num_groups; g++)
        if (skip_lane(&r) < 0) return terr(AURA_ERR_CORRUPT, "block %lld is damaged", (long long)b);

    LevelLayout lay = {{0}, {0}, 0, 2, 0};
    int prc = book_parse(&r, ws, fs->num_groups, bi->child_rows, bi->child_row0, 1, &lay);
    if (prc == -2) return terr(AURA_ERR_NOMEM, "out of memory");
    if (prc < 0) return terr(AURA_ERR_CORRUPT, "block %lld book table is damaged", (long long)b);
    prc = book_seed(&r, ws, &lay, src_S, 1);
    if (prc == -2) return terr(AURA_ERR_NOMEM, "out of memory");
    if (prc < 0) return terr(AURA_ERR_CORRUPT, "block %lld starting book is damaged", (long long)b);
    if (lay.T == 0) return AURA_OK;

    const AuraColumn *s_lad = &fs->columns[src_lad], *t_lad = &ts->columns[dst_lad];
    if (t_lad->phys_kind == AURA_KIND_FLOAT64 && s_lad->scale < t_lad->scale) {
        for (int64_t n = 0; n < lay.T; n++) {
            int64_t nt;
            if (!join_rescale_tick(ws->lvl_tab[n], s_lad->scale, t_lad->scale, t_lad->logical.type, &nt))
                return terr(AURA_ERR_PLAN, "column '%s' cannot be rescaled exactly from scale %u to %u (write the files "
                            "with the same stated scale)", t_lad->name, s_lad->scale, t_lad->scale);
            ws->lvl_tab[n] = nt;
        }
    }

    size_t need_cur = (size_t)dst_S * (size_t)lay.T * sizeof(int64_t);
    int rc = rb_ensure_bytes((void **)&rb->book_cur, &rb->book_cur_cap, need_cur);
    if (rc != AURA_OK) return rc;
    int64_t *cur = rb->book_cur;
    for (int ds = 0; ds < dst_S && rc == AURA_OK; ds++) {
        const uint32_t ti = (uint32_t)dst_scol[ds], si = src_col[ti];
        int ss = -1;
        for (int q = 0; q < src_S; q++) if ((uint32_t)src_scol[q] == si) { ss = q; break; }
        if (ss < 0) { rc = terr(AURA_ERR_CORRUPT, "internal error: missing source state column"); break; }
        const int64_t *sv = ws->bk_val + BOOK_SLOTS * (int64_t)ss * lay.T;
        const int64_t *s0v = ws->bk_val; /* primary state column (qty > 0 means level rests) */
        int64_t *dv = cur + (size_t)ds * (size_t)lay.T;
        const AuraColumn *sc = &fs->columns[si], *tc = &ts->columns[ti];
        if (tc->phys_kind == AURA_KIND_STR && map && map[ti]) {
            for (int64_t n = 0; n < lay.T; n++) {
                if (s0v[n] <= 0) { dv[n] = 0; continue; }
                if (sv[n] < 0 || sv[n] >= f->str_count[si]) { rc = terr(AURA_ERR_CORRUPT, "block %lld has a bad string id", (long long)b); break; }
                dv[n] = map[ti][sv[n]];
            }
        } else if (tc->phys_kind == AURA_KIND_FLOAT64 && sc->scale < tc->scale) {
            for (int64_t n = 0; n < lay.T; n++) {
                if (s0v[n] <= 0) { dv[n] = 0; continue; }
                if (!join_rescale_tick(sv[n], sc->scale, tc->scale, tc->logical.type, &dv[n])) {
                    rc = terr(AURA_ERR_PLAN, "column '%s' cannot be rescaled exactly from scale %u to %u (write the files "
                              "with the same stated scale)", tc->name, sc->scale, tc->scale);
                    break;
                }
            }
        } else {
            memcpy(dv, sv, sizeof(int64_t) * (size_t)lay.T);
        }
    }
    if (rc == AURA_OK && wbook_from_levels(dst_book, ts->num_groups, dst_S, &lay, ws->lvl_tab, cur) < 0)
        rc = terr(AURA_ERR_NOMEM, "out of memory");
    return rc;
}

/* Single-pass materialization of a source text_form column's n rows into plain AURA_KIND_STR ids interned in w's
   column ti, reusing rb->extra[ti] and rb->tf_buf instead of two full aura_file_text passes + 3 allocs per block. */
static int join_text_form_to_str(AuraWriter *w, uint32_t ti, const AuraFile *f, uint32_t si,
                                 const void *vals, const int64_t *exc, const uint8_t *nulls, int64_t n,
                                 RecodeBuf *rb, int32_t **out_ids) {
    *out_ids = NULL;
    int rc = rb_ensure_bytes(&rb->extra[ti], &rb->extra_cap[ti], sizeof(int32_t) * (size_t)(n ? n : 1));
    if (rc != AURA_OK) return rc;
    int32_t *ids = (int32_t *)rb->extra[ti];
    if (n == 0) { *out_ids = ids; return AURA_OK; }

    const AuraColumn *sc = &f->schema.columns[si];
    if (sc->text_form == AURA_TEXT_UUID) aura_once(&hex2_once, hex2_init);

    int64_t ndict = 0;
    const int64_t *doffs = NULL;
    const uint8_t *dbytes = NULL;
    if (exc) {
        rc = aura_file_str_dict(f, si, &ndict, &doffs, &dbytes);
        if (rc != AURA_OK) return terr(rc, "cannot materialize text column '%s'", sc->name);
    }

    const int64_t *iv = (const int64_t *)vals;
    const uint8_t *b16 = (const uint8_t *)vals;
    const int64_t uuid_len = sc->text_arg >= AURA_UUID_HEX_LOWER ? 32 : 36;

    int64_t r = 0;
    while (r < n) {
        if (nulls && nulls[r]) { ids[r++] = 0; continue; }
        int64_t batch_start = r;
        int64_t bcnt = 0;
        int64_t pos = 0;
        rb->tf_offs[0] = 0;
        while (r < n && bcnt < JOIN_TF_BATCH && !(nulls && nulls[r])) {
            int64_t elen = 0;
            int64_t e = exc ? exc[r] : 0;
            if (e > 0) {
                uint64_t dk = (uint64_t)e - 1;
                if (dk >= (uint64_t)ndict)
                    return terr(AURA_ERR_CORRUPT, "cannot materialize text column '%s'", sc->name);
                elen = doffs[dk + 1] - doffs[dk];
            } else if (sc->text_form == AURA_TEXT_INT) {
                elen = dec_len_i64(iv[r]);
            } else if (sc->text_form == AURA_TEXT_TEMPLATE) {
                elen = sc->text_arg;
            } else {
                elen = uuid_len;
            }
            if ((uint64_t)pos + (uint64_t)elen > (uint64_t)INT64_MAX / 2)
                return terr(AURA_ERR_NOMEM, "out of memory");
            if ((size_t)(pos + elen) > rb->tf_buf_cap) {
                size_t ncap = rb->tf_buf_cap ? rb->tf_buf_cap : 65536;
                while (ncap < (size_t)(pos + elen)) {
                    if (ncap > SIZE_MAX / 2) { ncap = (size_t)(pos + elen); break; }
                    ncap *= 2;
                }
                rc = rb_ensure_bytes((void **)&rb->tf_buf, &rb->tf_buf_cap, ncap);
                if (rc != AURA_OK) return rc;
            }
            if (e > 0) {
                if (elen) memcpy(rb->tf_buf + pos, dbytes + doffs[e - 1], (size_t)elen);
            } else if (sc->text_form == AURA_TEXT_INT) {
                put_dec_i64(rb->tf_buf + pos, iv[r], (int)elen);
            } else if (sc->text_form == AURA_TEXT_TEMPLATE) {
                put_template(rb->tf_buf + pos, sc, iv[r]);
            } else {
                put_uuid(rb->tf_buf + pos, b16 + 16 * r, sc->text_arg);
            }
            pos += elen;
            bcnt++;
            rb->tf_offs[bcnt] = pos;
            r++;
            if (pos >= (4 << 20)) break; /* cap per-batch staging memory on huge exception strings */
        }
        rc = aura_writer_intern(w, ti, rb->tf_buf, rb->tf_offs, bcnt, ids + batch_start);
        if (rc != AURA_OK) {
            if (rc != AURA_ERR_IO)
                rc = terr(rc, "cannot join: the merged dictionary of column '%s' is too large", w->schema.columns[ti].name);
            return rc;
        }
    }
    *out_ids = ids;
    return AURA_OK;
}

/* Decode block b of file f directly via decode_block_isa into reusable RecodeBuf (CRC already verified by caller),
   applying schema conversions and dictionary id remaps into rb->cin. When w_for_intern is NULL, text_form -> STR
   must not be needed (guaranteed on parallel recode waves). */
static int join_decode_prepare_block(const AuraSchema *ts, const AuraFile *f, int64_t b, const uint32_t *src_col,
                                     int32_t *const *map, const AuraMask *all_mask, WorkerScratch *ws, RecodeBuf *rb,
                                     AuraWriter *w_for_intern) {
    const AuraSchema *fs = &f->schema;
    const AuraBlockInfo *bi = &f->blocks[b];
    const int64_t np = bi->parent_rows, nc = bi->child_rows;
    int rc = recode_buf_init(rb, fs->num_columns, ts->num_columns);
    if (rc != AURA_OK) return rc;

    for (uint32_t i = 0; i < ts->num_columns && rc == AURA_OK; i++) {
        const uint32_t si = src_col ? src_col[i] : i;
        const AuraColumn *sc = &fs->columns[si], *tc = &ts->columns[i];
        const int64_t n = sc->axis ? nc : np;
        const size_t n1 = (size_t)(n ? n : 1);
        const int f64_exc = sc->phys_kind == AURA_KIND_FLOAT64 && sc->scale != 255 && (sc->column_flags & AURA_COL_EXCEPTIONS);
        const int to_raw_f64 = tc->phys_kind == AURA_KIND_FLOAT64 && tc->scale == 255 &&
                               sc->phys_kind == AURA_KIND_FLOAT64 && sc->scale != 255;
        const int to_raw_f32 = (tc->column_flags & AURA_COL_F32) && sc->phys_kind == AURA_KIND_FLOAT64;
        const int f64 = f64_exc || to_raw_f64 || to_raw_f32;
        rb->outs[si].out_is_f64 = f64 ? AURA_OUT_F64 : 0;
        rc = rb_ensure_bytes(&rb->outs[si].data, &rb->out_dcap[si], n1 * dec_elem_size(sc));
        if (rc == AURA_OK && (sc->column_flags & AURA_COL_NULLABLE))
            rc = rb_ensure_bytes((void **)&rb->outs[si].nulls, &rb->out_ncap[si], n1);
        if (rc == AURA_OK && col_has_words(sc) && !f64)
            rc = rb_ensure_bytes((void **)&rb->outs[si].hi, &rb->out_hcap[si], 8 * n1);
    }
    for (int g = 0; g < fs->num_groups && rc == AURA_OK; g++)
        rc = rb_ensure_bytes((void **)&rb->gc[g], &rb->gc_cap[g], 8 * (size_t)(np ? np : 1));
    if (rc != AURA_OK) return rc;

    ws->cur_block = 0;
    rc = decode_block_isa(fs, f->str_count, ws, f->data + bi->offset, (int64_t)bi->len, np, nc, bi->child_row0,
                          0, 0, all_mask, all_mask, rb->outs, fs->num_groups ? rb->gc : NULL, NULL, 0);
    if (rc != AURA_OK) return rc;

    for (uint32_t i = 0; i < ts->num_columns && rc == AURA_OK; i++) {
        const uint32_t si = src_col ? src_col[i] : i;
        const AuraColumn *sc = &fs->columns[si], *tc = &ts->columns[i];
        const int64_t n = tc->axis ? nc : np;
        const uint8_t *snul = (sc->column_flags & AURA_COL_NULLABLE) ? rb->outs[si].nulls : NULL;
        int64_t *shi = (col_has_words(sc) && !rb->outs[si].out_is_f64) ? rb->outs[si].hi : NULL;
        memset(&rb->cin[i], 0, sizeof(AuraColIn));
        if (sc->text_form && tc->phys_kind == AURA_KIND_STR) {
            if (!w_for_intern) return terr(AURA_ERR_CORRUPT, "internal error: unexpected text_form conversion");
            int32_t *ids = NULL;
            rc = join_text_form_to_str(w_for_intern, i, f, si, rb->outs[si].data, shi, snul, n, rb, &ids);
            rb->cin[i].data = ids;
            rb->cin[i].nulls = snul;
            continue;
        }
        if ((tc->column_flags & AURA_COL_F32) && sc->phys_kind == AURA_KIND_FLOAT64) {
            rc = rb_ensure_bytes(&rb->extra[i], &rb->extra_cap[i], sizeof(int64_t) * (size_t)(n ? n : 1));
            if (rc != AURA_OK) break;
            int64_t *bits = (int64_t *)rb->extra[i];
            const double *dv = (const double *)rb->outs[si].data;
            for (int64_t r = 0; r < n; r++)
                bits[r] = (snul && snul[r]) ? 0 : (int64_t)f64_to_f32_bits(dv[r]);
            rb->cin[i].data = bits;
            rb->cin[i].nulls = snul;
            continue;
        }
        if (tc->phys_kind == AURA_KIND_FLOAT64 && tc->scale <= 18 &&
            sc->phys_kind == AURA_KIND_FLOAT64 && sc->scale < tc->scale) {
            int64_t *v = (int64_t *)rb->outs[si].data;
            for (int64_t r = 0; r < n; r++) {
                if (snul && snul[r]) { v[r] = 0; continue; }
                if (!join_rescale_tick(v[r], sc->scale, tc->scale, tc->logical.type, &v[r])) {
                    rc = terr(AURA_ERR_PLAN, "column '%s' cannot be rescaled exactly from scale %u to %u (write the files "
                              "with the same stated scale)", tc->name, sc->scale, tc->scale);
                    break;
                }
            }
        }
        if (rc != AURA_OK) break;
        if (map && map[i] && tc->phys_kind == AURA_KIND_STR) {
            int32_t *v = (int32_t *)rb->outs[si].data;
            const int64_t lim = f->str_count[si];
            for (int64_t r = 0; r < n; r++) {
                if (snul && snul[r]) { v[r] = 0; continue; }
                if (v[r] < 0 || v[r] >= lim) { rc = terr(AURA_ERR_CORRUPT, "block %lld has a bad string id", (long long)b); break; }
                v[r] = map[i][v[r]];
            }
        }
        if (rc == AURA_OK && map && map[i] && tc->text_form && shi) {
            const int64_t lim = f->str_count[si];
            for (int64_t r = 0; r < n; r++) {
                if (shi[r] <= 0) continue;
                if (shi[r] - 1 >= lim) { rc = terr(AURA_ERR_CORRUPT, "block %lld has a bad text exception id", (long long)b); break; }
                shi[r] = (int64_t)map[i][shi[r] - 1] + 1;
            }
        }
        rb->cin[i].data = rb->outs[si].data;
        rb->cin[i].nulls = snul;
        rb->cin[i].input_is_f64 = (rb->outs[si].out_is_f64 && tc->scale != 255) ? 1 : 0;
        rb->cin[i].hi = shi;
    }
    return rc;
}

/* Recode a single block sequentially (used when !w->hints_ready, text_form->STR, block_text_near, or repair). */
static int join_recode_block_one(AuraWriter *w, const AuraFile *f, int64_t b, const uint32_t *src_col,
                                 int32_t *const *map, const AuraMask *all_mask, int load_seed,
                                 WorkerScratch *ws, RecodeBuf *rb) {
    const AuraSchema *ts = &w->schema;
    const AuraBlockInfo *bi = &f->blocks[b];
    const int64_t np = bi->parent_rows, nc = bi->child_rows;
    int rc = AURA_OK;
    if (load_seed && ts->num_groups > 0)
        rc = join_load_block_book_into(&w->book, ts, f, b, src_col, map, ws, rb);
    if (rc == AURA_OK)
        rc = join_decode_prepare_block(ts, f, b, src_col, map, all_mask, ws, rb, w);
    if (rc != AURA_OK) return rc;

    if (!w->header_written && (rc = writer_write_header(w)) != AURA_OK) return rc;

    /* If a single block's text approaches text_mem/4, delegate to aura_writer_write_batch so block_text_cut applies */
    if (block_text_near(w, np, nc)) {
        w->batch_ends_block = 1;
        rc = aura_writer_write_batch(w, np, nc, ts->num_groups ? (const int64_t *const *)rb->gc : NULL, rb->cin);
        w->batch_ends_block = 0;
        if (rc == AURA_OK && w->st_p) rc = writer_flush_stage(w, 1);
        if (rc != AURA_OK && rc != AURA_ERR_IO)
            rc = terr(rc, "cannot code block %lld again: %s", (long long)b, aura_strerror(rc));
        return rc;
    }

    int64_t min_ts = 0, max_ts = 0;
    rc = encode_block(&w->schema, &w->book, &w->book_counts,
                      w->hints_ready ? w->hints : NULL, w->hints_ready ? NULL : w->hints,
                      np, nc, ts->num_groups ? (const int64_t *const *)rb->gc : NULL, rb->cin,
                      0, 0, &w->blk_buf, &min_ts, &max_ts);
    if (rc != AURA_OK)
        return terr(rc, "cannot code block %lld again: %s", (long long)b, aura_strerror(rc));
    w->hints_ready = 1;

    AuraBlockInfo nbi;
    memset(&nbi, 0, sizeof nbi);
    nbi.len         = (uint64_t)w->blk_buf.len;
    nbi.parent_rows = np;
    nbi.child_rows  = nc;
    nbi.min_ts      = min_ts;
    nbi.max_ts      = max_ts;
    nbi.crc32       = aura_crc32(w->blk_buf.data, w->blk_buf.len, 0);

    KeyStatTmp ktmp[AURA_MAX_KEY_COLS];
    if (w->nkey_cols > 0) {
        for (uint32_t s = 0; s < w->nkey_cols; s++) {
            uint32_t col = w->key_cols[s];
            key_stat_compute(&w->schema.columns[col], rb->cin[col].data, rb->cin[col].nulls, 0, np, &ktmp[s]);
        }
    }
    return writer_add_block(w, w->blk_buf.data, (uint64_t)w->blk_buf.len, &nbi, w->nkey_cols > 0 ? ktmp : NULL);
}

/* ---- Parallel recoding wave across aura_cpu_count() threads (self-contained blocks) --------------------- */
typedef struct {
    const AuraFile   *f;
    const char       *in_path;
    const AuraSchema *ts;
    const ColumnHint *hints;
    const uint32_t   *src_col;
    int32_t *const   *map;
    AuraMask          all_mask;
    int64_t           b0;
    int64_t           wave;
    uint32_t          nkey_cols;
    const uint32_t   *key_cols;
    BufW             *bufs;
    KeyStatTmp       *ktmp;
    int64_t           min_ts[WRITE_WAVE_MAX];
    int64_t           max_ts[WRITE_WAVE_MAX];
    uint32_t          crcs[WRITE_WAVE_MAX];
    AuraBookCounts    bcounts[WRITE_WAVE_MAX];
    WBook             last_book;
    int               slot_rc[WRITE_WAVE_MAX];
    char              slot_err[WRITE_WAVE_MAX][384];
    int64_t           next_slot;
} JoinRecodeJob;

static void *join_recode_worker(void *arg) {
    JoinRecodeJob *J = (JoinRecodeJob *)arg;
    WorkerScratch *ws = tls_ws_take();
    RecodeBuf rb;
    memset(&rb, 0, sizeof rb);
    WBook lbook;
    memset(&lbook, 0, sizeof lbook);

    for (;;) {
        int64_t s = __atomic_fetch_add(&J->next_slot, 1, __ATOMIC_RELAXED);
        if (s >= J->wave) break;
        if (!ws) {
            J->slot_rc[s] = AURA_ERR_NOMEM;
            snprintf(J->slot_err[s], sizeof J->slot_err[s], "out of memory");
            continue;
        }
        g_last_error[0] = 0;
        const int64_t b = J->b0 + s;
        const AuraBlockInfo *bi = &J->f->blocks[b];
        const uint8_t *p = J->f->data + bi->offset;
        if (aura_crc32(p, bi->len, 0) != bi->crc32) {
            J->slot_rc[s] = AURA_ERR_CRC;
            snprintf(J->slot_err[s], sizeof J->slot_err[s],
                     "cannot join '%s': block %lld is damaged (its checksum does not hold); "
                     "aura repair writes the file without it", J->in_path, (long long)b);
            continue;
        }
        int rc = AURA_OK;
        if (J->ts->num_groups > 0)
            rc = join_load_block_book_into(&lbook, J->ts, J->f, b, J->src_col, J->map, ws, &rb);
        if (rc == AURA_OK)
            rc = join_decode_prepare_block(J->ts, J->f, b, J->src_col, J->map, &J->all_mask, ws, &rb, NULL);
        if (rc == AURA_OK) {
            memset(&J->bcounts[s], 0, sizeof J->bcounts[s]);
            rc = encode_block(J->ts, &lbook, &J->bcounts[s], J->hints, NULL,
                              bi->parent_rows, bi->child_rows,
                              J->ts->num_groups ? (const int64_t *const *)rb.gc : NULL, rb.cin,
                              0, 0, &J->bufs[s], &J->min_ts[s], &J->max_ts[s]);
            if (rc != AURA_OK)
                rc = terr(rc, "cannot code block %lld again: %s", (long long)b, aura_strerror(rc));
        }
        if (rc == AURA_OK) {
            J->crcs[s] = aura_crc32(J->bufs[s].data, J->bufs[s].len, 0);
            if (J->nkey_cols > 0) {
                for (uint32_t k = 0; k < J->nkey_cols; k++) {
                    uint32_t col = J->key_cols[k];
                    key_stat_compute(&J->ts->columns[col], rb.cin[col].data, rb.cin[col].nulls,
                                     0, bi->parent_rows, &J->ktmp[s * (int64_t)J->nkey_cols + k]);
                }
            }
            /* Preserve the final block's ending book so aura_writer_finish notes match sequential recode */
            if (J->ts->num_groups > 0 && s == J->wave - 1) {
                J->last_book = lbook;
                memset(&lbook, 0, sizeof lbook);
            }
        } else {
            J->slot_rc[s] = rc;
            snprintf(J->slot_err[s], sizeof J->slot_err[s], "%s", g_last_error);
        }
    }
    wbook_free(&lbook);
    recode_buf_free(&rb);
    if (ws) tls_ws_give(ws);
    return NULL;
}

/* ---- Parallel KEY_STATS-only copy wave (decodes only missing key columns, copies block bytes verbatim) -- */
typedef struct {
    const AuraFile *f;
    const char     *in_path;
    const AuraWriter *w;
    AuraMask        kwant;
    AuraMask        kexec;
    int64_t         b0;
    int64_t         wave;
    KeyStatTmp     *ktmp;
    int             slot_rc[WRITE_WAVE_MAX];
    char            slot_err[WRITE_WAVE_MAX][384];
    int64_t         next_slot;
} JoinKeyStatJob;

static void *join_keystat_worker(void *arg) {
    JoinKeyStatJob *J = (JoinKeyStatJob *)arg;
    const AuraSchema *fs = &J->f->schema;
    WorkerScratch *ws = tls_ws_take();
    AuraColOut *outs = (AuraColOut *)calloc(fs->num_columns, sizeof(AuraColOut));
    size_t dcap[AURA_MAX_KEY_COLS] = {0}, ncap[AURA_MAX_KEY_COLS] = {0};

    for (;;) {
        int64_t s = __atomic_fetch_add(&J->next_slot, 1, __ATOMIC_RELAXED);
        if (s >= J->wave) break;
        if (!ws || !outs) {
            J->slot_rc[s] = AURA_ERR_NOMEM;
            snprintf(J->slot_err[s], sizeof J->slot_err[s], "out of memory");
            continue;
        }
        const int64_t b = J->b0 + s;
        const AuraBlockInfo *bi = &J->f->blocks[b];
        const uint8_t *p = J->f->data + bi->offset;
        if (aura_crc32(p, bi->len, 0) != bi->crc32) {
            J->slot_rc[s] = AURA_ERR_CRC;
            snprintf(J->slot_err[s], sizeof J->slot_err[s],
                     "cannot join '%s': block %lld is damaged (its checksum does not hold); "
                     "aura repair writes the file without it", J->in_path, (long long)b);
            continue;
        }
        int rc = AURA_OK;
        const size_t n1 = (size_t)(bi->parent_rows ? bi->parent_rows : 1);
        for (uint32_t j = 0; j < J->w->nkey_cols && rc == AURA_OK; j++) {
            uint32_t col = J->w->key_cols[j];
            if (J->f->key_slot[col] >= 0) continue;
            const AuraColumn *sl = &fs->columns[col];
            rc = rb_ensure_bytes(&outs[col].data, &dcap[j], n1 * dec_elem_size(sl));
            if (rc == AURA_OK && (sl->column_flags & AURA_COL_NULLABLE))
                rc = rb_ensure_bytes((void **)&outs[col].nulls, &ncap[j], n1);
        }
        if (rc == AURA_OK) {
            ws->cur_block = 0;
            rc = decode_block_isa(fs, J->f->str_count, ws, p, (int64_t)bi->len, bi->parent_rows, bi->child_rows,
                                  bi->child_row0, 0, 0, &J->kexec, &J->kwant, outs, NULL, NULL, 0);
        }
        if (rc == AURA_OK) {
            KeyStatTmp *dst = &J->ktmp[s * (int64_t)J->w->nkey_cols];
            for (uint32_t j = 0; j < J->w->nkey_cols; j++) {
                uint32_t col = J->w->key_cols[j];
                int8_t slot = J->f->key_slot[col];
                if (slot >= 0) {
                    file_block_key_stat_one(J->f, b, slot, &dst[j]);
                } else {
                    const AuraColumn *sl = &fs->columns[col];
                    const uint8_t *nl = (sl->column_flags & AURA_COL_NULLABLE) ? outs[col].nulls : NULL;
                    key_stat_compute(sl, outs[col].data, nl, 0, bi->parent_rows, &dst[j]);
                }
            }
        } else {
            J->slot_rc[s] = rc;
            snprintf(J->slot_err[s], sizeof J->slot_err[s], "cannot join '%s': block %lld is damaged",
                     J->in_path, (long long)b);
        }
    }
    if (outs) {
        for (uint32_t j = 0; j < J->w->nkey_cols; j++) {
            uint32_t col = J->w->key_cols[j];
            if (J->f->key_slot[col] < 0) {
                free(outs[col].data);
                free(outs[col].nulls);
            }
        }
        free(outs);
    }
    if (ws) tls_ws_give(ws);
    return NULL;
}

static int file_has_decoded_dict(const AuraFile *f) {
    if (!f || !f->dicts) return 0;
    for (uint32_t i = 0; i < f->schema.num_columns; i++)
        if (f->dicts[i].state) return 1;
    return 0;
}

/* Snapshot of a validated raw dictionary record that mapped strictly 0..count-1 -> 0..count-1 in w->dicts[col].
   Any later file whose on-disk RDict record matches byte-for-byte (with matching rec_crc & lz_ok) is guaranteed
   valid and identity-mapped without decompressing or re-interning its entries. */
typedef struct {
    uint8_t *rec_copy;
    int64_t  rec_len;
    int64_t  count;
    int64_t  total;
    uint32_t rec_crc;
    uint8_t  lz_ok;
    uint8_t  valid;
} JoinDictRef;

int aura_join(const char *out_path, const char *const *in_paths, uint32_t n_in, uint8_t **out_buf, int64_t *out_len) {
    g_last_error[0] = 0;
    if (!in_paths || n_in == 0 || (!out_path && (!out_buf || !out_len)))
        return terr(AURA_ERR_ARGS, "aura_join: no files to join, or nowhere to put the result");
    if (out_buf) *out_buf = NULL;
    if (out_len) *out_len = 0;

    enum { JOIN_MMAP_CAP = 32 };
    AuraFile **fs = (AuraFile **)calloc(n_in, sizeof(AuraFile *));
    uint32_t *hdr_len = (uint32_t *)calloc(n_in, sizeof(uint32_t));
    uint32_t *hdr_crc = (uint32_t *)calloc(n_in, sizeof(uint32_t));
    int32_t **map = (int32_t **)calloc(AURA_MAX_COLUMNS, sizeof(int32_t *));
    JoinDictRef *dict_ref = (JoinDictRef *)calloc(AURA_MAX_COLUMNS, sizeof(JoinDictRef));
    size_t dict_ref_bytes = 0;
    uint32_t **src_cols = (uint32_t **)calloc(n_in, sizeof(uint32_t *));
    uint8_t *recode = (uint8_t *)calloc(n_in, 1);
    AuraSchema *target_s = (AuraSchema *)calloc(1, sizeof(AuraSchema));
    AuraDerived *target_d = NULL;
    AuraWriter *w = NULL;
    KeyStatTmp *wave_ktmp = NULL;
    WorkerScratch ws;
    memset(&ws, 0, sizeof ws);
    RecodeBuf rb;
    memset(&rb, 0, sizeof rb);
    uint8_t book_empty = 0;

    int rc = fs && hdr_len && hdr_crc && map && dict_ref && src_cols && recode && target_s
             ? AURA_OK : terr(AURA_ERR_NOMEM, "out of memory");

    /* Pass 1: validate compatibility, unify target_s, and bound simultaneous mmaps / decoded dicts */
    for (uint32_t k = 0; k < n_in && rc == AURA_OK; k++) {
        if (!in_paths[k]) { rc = terr(AURA_ERR_ARGS, "aura_join: file %u has no path", k); break; }
        if ((rc = aura_file_open_path(&fs[k], in_paths[k], 1)) != AURA_OK) {
            rc = terr(rc, "cannot join '%s': %s", in_paths[k], g_last_error[0] ? g_last_error : aura_strerror(rc));
            break;
        }
        const AuraFile *f = fs[k];
        if (f->len >= 16) {
            hdr_len[k] = rd32le(f->data + 8);
            hdr_crc[k] = rd32le(f->data + 12);
        }
        if (f->nattachments)
            { rc = terr(AURA_ERR_ARGS, "cannot join '%s': it has attachments, which belong to one file", in_paths[k]); break; }
        book_empty |= (uint8_t)(f->schema.book_flags & AURA_BOOK_EMPTY_ROWS);
        if (k == 0) {
            *target_s = f->schema;
            target_s->book_flags &= (uint8_t)~AURA_BOOK_EMPTY_ROWS;
            if (target_s->num_derived) {
                target_d = (AuraDerived *)malloc(sizeof(AuraDerived) * target_s->num_derived);
                if (!target_d) { rc = terr(AURA_ERR_NOMEM, "out of memory"); break; }
                memcpy(target_d, f->derived, sizeof(AuraDerived) * target_s->num_derived);
            }
            src_cols[0] = (uint32_t *)malloc(sizeof(uint32_t) * target_s->num_columns);
            if (!src_cols[0]) { rc = terr(AURA_ERR_NOMEM, "out of memory"); break; }
            for (uint32_t i = 0; i < target_s->num_columns; i++) src_cols[0][i] = i;
        } else {
            int meta = f->nmeta == fs[0]->nmeta;
            for (uint32_t m = 0; meta && m < f->nmeta; m++)
                meta = !strcmp(f->meta[m].key, fs[0]->meta[m].key) && f->meta[m].len == fs[0]->meta[m].len &&
                       !memcmp(f->meta[m].val, fs[0]->meta[m].val, f->meta[m].len);
            if (!meta) {
                rc = terr(AURA_ERR_ARGS, "cannot join '%s' to '%s': their metadata differ (a joined file has one "
                          "header)", in_paths[k], in_paths[0]);
                break;
            }
            src_cols[k] = (uint32_t *)malloc(sizeof(uint32_t) * target_s->num_columns);
            if (!src_cols[k]) { rc = terr(AURA_ERR_NOMEM, "out of memory"); break; }
            rc = join_unify_file(fs[0], in_paths[0], f, in_paths[k], target_s, target_d, src_cols[k]);
            /* Cap simultaneous open mmaps when n_in > JOIN_MMAP_CAP, and release any Pass-1 decoded dicts */
            if (rc == AURA_OK && (n_in > JOIN_MMAP_CAP || file_has_decoded_dict(f))) {
                aura_file_close(fs[k]);
                fs[k] = NULL;
            }
        }
    }
    if (rc == AURA_OK) {
        if (validate_schema(target_s) != AURA_OK || validate_derived(target_s, target_d, target_s->num_derived) != AURA_OK)
            rc = terr(AURA_ERR_PLAN, "cannot join files: unified schema is invalid (%s)", g_schema_why);
    }
    if (rc != AURA_OK) goto done;
    if ((rc = join_writer_open(&w, out_path, target_s, target_d)) != AURA_OK) {
        if (!g_last_error[0]) rc = terr(rc, "cannot write '%s'", out_path ? out_path : "(memory)");
        goto done;
    }
    for (uint32_t m = 0; m < fs[0]->nmeta && rc == AURA_OK; m++)
        rc = aura_writer_set_meta(w, fs[0]->meta[m].key, fs[0]->meta[m].val, fs[0]->meta[m].len);
    if (rc != AURA_OK) goto done;
    w->description = notes_description(fs[0]);
    w->schema.book_flags |= book_empty;

    const int32_t ncpu = aura_cpu_count();
    uint32_t target_nkey = 0;
    for (uint32_t i = 0; i < target_s->num_columns && target_nkey < AURA_MAX_KEY_COLS; i++)
        if (target_s->columns[i].column_flags & AURA_COL_KEY_STATS) target_nkey++;
    if (target_nkey > 0) {
        wave_ktmp = (KeyStatTmp *)malloc(sizeof(KeyStatTmp) * WRITE_WAVE_MAX * target_nkey);
        if (!wave_ktmp) { rc = terr(AURA_ERR_NOMEM, "out of memory"); goto done; }
    }

    /* Pass 2: stream files one by one, closing each AuraFile immediately after finishing it (O(D) dict RAM). */
    for (uint32_t k = 0; k < n_in && rc == AURA_OK; k++) {
        if (!fs[k]) {
            if ((rc = aura_file_open_path(&fs[k], in_paths[k], 1)) != AURA_OK) {
                rc = terr(rc, "cannot join '%s': %s", in_paths[k], g_last_error[0] ? g_last_error : aura_strerror(rc));
                break;
            }
            if (fs[k]->len < 16 || rd32le(fs[k]->data + 8) != hdr_len[k] || rd32le(fs[k]->data + 12) != hdr_crc[k] ||
                fs[k]->schema.num_columns != target_s->num_columns) {
                rc = terr(AURA_ERR_CORRUPT, "cannot join '%s': file changed while joining", in_paths[k]);
                break;
            }
        }
        const AuraFile *f = fs[k];
        if (!join_blocks_match(&f->schema, target_s, src_cols[k])) recode[k] = 1;
        int has_tf_to_str = 0;
        for (uint32_t i = 0; i < target_s->num_columns && rc == AURA_OK; i++) {
            const uint32_t si = src_cols[k][i];
            const AuraColumn *tc = &target_s->columns[i], *sc = &f->schema.columns[si];
            if (!col_has_dict(tc)) continue;
            if (sc->text_form != tc->text_form) { recode[k] = 1; has_tf_to_str = 1; continue; }
            const RDict *rd = &f->dicts[si];
            if (rd->count == 0) continue;
            if (dict_ref[i].valid &&
                rd->count == dict_ref[i].count &&
                rd->total == dict_ref[i].total &&
                rd->lz_ok == dict_ref[i].lz_ok &&
                rd->rec_len == dict_ref[i].rec_len &&
                rd->rec_crc == dict_ref[i].rec_crc &&
                rd->rec != NULL &&
                memcmp(rd->rec, dict_ref[i].rec_copy, (size_t)rd->rec_len) == 0) {
                continue;
            }
            int64_t cnt = 0;
            const int64_t *offs = NULL;
            const uint8_t *bytes = NULL;
            if ((rc = aura_file_str_dict(f, si, &cnt, &offs, &bytes)) != AURA_OK) {
                rc = terr(rc, "cannot join '%s': the dictionary of column '%s' is damaged", in_paths[k], sc->name);
                break;
            }
            int32_t *ids = (int32_t *)malloc(sizeof(int32_t) * (size_t)(cnt ? cnt : 1));
            if (!ids) { rc = terr(AURA_ERR_NOMEM, "out of memory"); break; }
            if ((rc = aura_writer_intern(w, i, bytes, offs, cnt, ids)) != AURA_OK) {
                free(ids);
                if (rc != AURA_ERR_IO) rc = terr(rc, "cannot join: the merged dictionary of column '%s' is too large", tc->name);
                break;
            }
            int identity = 1;
            for (int64_t j = 0; j < cnt && identity; j++) identity = ids[j] == (int32_t)j;
            if (identity) {
                free(ids);
                if (!dict_ref[i].valid && k + 1 < n_in && rd->rec && rd->rec_len > 0 &&
                    (size_t)rd->rec_len <= (16ULL << 20) && dict_ref_bytes + (size_t)rd->rec_len <= (32ULL << 20)) {
                    uint8_t *cp = (uint8_t *)malloc((size_t)rd->rec_len);
                    if (cp) {
                        memcpy(cp, rd->rec, (size_t)rd->rec_len);
                        dict_ref[i].rec_copy = cp;
                        dict_ref[i].rec_len  = rd->rec_len;
                        dict_ref[i].count    = rd->count;
                        dict_ref[i].total    = rd->total;
                        dict_ref[i].rec_crc  = rd->rec_crc;
                        dict_ref[i].lz_ok    = rd->lz_ok;
                        dict_ref[i].valid    = 1;
                        dict_ref_bytes      += (size_t)rd->rec_len;
                    }
                }
                continue;
            }
            recode[k] = 1;
            free(map[i]);
            map[i] = ids; /* kept for this file's blocks; freed after file k */
        }
        if (rc == AURA_OK && f->nblocks > 0 && !w->header_written) rc = writer_write_header(w);
        if (rc == AURA_OK && f->nblocks > 0) rc = join_log_dicts_if_dirty(w);

        uint64_t unflushed = 0;
        if (rc == AURA_OK && f->nblocks > 0 && !recode[k]) {
            /* Verbatim block-byte copy path (also handles KEY_STATS-only mismatch by decoding only missing key cols) */
            AuraMask kwant = {{0}}, kexec = {{0}};
            int missing_k = 0;
            for (uint32_t j = 0; j < w->nkey_cols; j++) {
                uint32_t col = w->key_cols[j];
                if (f->key_slot[col] < 0) { mask_set(&kwant, col); missing_k = 1; }
            }
            if (!missing_k) {
                for (int64_t b = 0; b < f->nblocks && rc == AURA_OK; b++) {
                    const AuraBlockInfo *bi = &f->blocks[b];
                    const uint8_t *p = f->data + bi->offset;
                    if (aura_crc32(p, bi->len, 0) != bi->crc32) {
                        rc = terr(AURA_ERR_CRC, "cannot join '%s': block %lld is damaged (its checksum does not hold); "
                                  "aura repair writes the file without it", in_paths[k], (long long)b);
                        break;
                    }
                    KeyStatTmp ktmp[AURA_MAX_KEY_COLS];
                    for (uint32_t j = 0; j < w->nkey_cols; j++)
                        file_block_key_stat_one(f, b, f->key_slot[w->key_cols[j]], &ktmp[j]);
                    rc = writer_add_block(w, p, bi->len, bi, w->nkey_cols > 0 ? ktmp : NULL);
                    unflushed += bi->len;
                    if (rc == AURA_OK && w->fp && unflushed >= (4ULL << 20)) {
                        if (fflush(w->fp) != 0) rc = write_err(w);
                        unflushed = 0;
                    }
                }
            } else {
                aura_file_deps_mask(f, &kwant, &kexec);
                for (int64_t b0 = 0; b0 < f->nblocks && rc == AURA_OK;) {
                    const int64_t wave = f->nblocks - b0 < WRITE_WAVE_MAX ? f->nblocks - b0 : WRITE_WAVE_MAX;
                    JoinKeyStatJob KJ;
                    memset(&KJ, 0, sizeof KJ);
                    KJ.f       = f;
                    KJ.in_path = in_paths[k];
                    KJ.w       = w;
                    KJ.kwant   = kwant;
                    KJ.kexec   = kexec;
                    KJ.b0      = b0;
                    KJ.wave    = wave;
                    KJ.ktmp    = wave_ktmp;
                    if (wave >= 2 && ncpu >= 2) run_pool_job(join_keystat_worker, &KJ, wave, 0);
                    else                        join_keystat_worker(&KJ);
                    for (int64_t s = 0; s < wave && rc == AURA_OK; s++) {
                        if (KJ.slot_rc[s] != AURA_OK) {
                            snprintf(g_last_error, sizeof g_last_error, "%s", KJ.slot_err[s]);
                            rc = KJ.slot_rc[s];
                            break;
                        }
                        const AuraBlockInfo *bi = &f->blocks[b0 + s];
                        rc = writer_add_block(w, f->data + bi->offset, bi->len, bi,
                                              &wave_ktmp[s * (int64_t)w->nkey_cols]);
                        unflushed += bi->len;
                    }
                    if (rc == AURA_OK && w->fp && unflushed >= (4ULL << 20)) {
                        if (fflush(w->fp) != 0) rc = write_err(w);
                        unflushed = 0;
                    }
                    b0 += wave;
                }
            }
        } else if (rc == AURA_OK && f->nblocks > 0) {
            /* Recode path: parallel waves when hints are ready and dicts are read-only; sequential fallback otherwise */
            AuraMask all_mask = {{0}};
            for (uint32_t i = 0; i < f->schema.num_columns; i++) mask_set(&all_mask, i);

            for (int64_t b0 = 0; b0 < f->nblocks && rc == AURA_OK;) {
                int64_t rem = f->nblocks - b0;
                int can_wave = w->header_written && w->hints_ready && !has_tf_to_str && rem >= 2 && ncpu >= 2;
                int64_t wave = 1;
                if (can_wave) {
                    int64_t max_w = rem < WRITE_WAVE_MAX ? rem : WRITE_WAVE_MAX;
                    wave = 0;
                    while (wave < max_w) {
                        const AuraBlockInfo *bi = &f->blocks[b0 + wave];
                        if (block_text_near(w, bi->parent_rows, bi->child_rows)) break;
                        wave++;
                    }
                    if (wave < 2) can_wave = 0;
                }
                if (!can_wave) {
                    const AuraBlockInfo *bi = &f->blocks[b0];
                    if (aura_crc32(f->data + bi->offset, bi->len, 0) != bi->crc32) {
                        rc = terr(AURA_ERR_CRC, "cannot join '%s': block %lld is damaged (its checksum does not hold); "
                                  "aura repair writes the file without it", in_paths[k], (long long)b0);
                        break;
                    }
                    rc = join_recode_block_one(w, f, b0, src_cols[k], map, &all_mask, 1, &ws, &rb);
                    unflushed += bi->len;
                    if (rc == AURA_OK && w->fp && unflushed >= (4ULL << 20)) {
                        if (fflush(w->fp) != 0) rc = write_err(w);
                        unflushed = 0;
                    }
                    b0++;
                    continue;
                }
                JoinRecodeJob RJ;
                memset(&RJ, 0, sizeof RJ);
                RJ.f         = f;
                RJ.in_path   = in_paths[k];
                RJ.ts        = &w->schema;
                RJ.hints     = w->hints;
                RJ.src_col   = src_cols[k];
                RJ.map       = map;
                RJ.all_mask  = all_mask;
                RJ.b0        = b0;
                RJ.wave      = wave;
                RJ.nkey_cols = w->nkey_cols;
                RJ.key_cols  = w->key_cols;
                RJ.bufs      = w->wave_bufs;
                RJ.ktmp      = wave_ktmp;
                run_pool_job(join_recode_worker, &RJ, wave, 0);
                for (int64_t s = 0; s < wave; s++) {
                    if (RJ.slot_rc[s] != AURA_OK) {
                        snprintf(g_last_error, sizeof g_last_error, "%s", RJ.slot_err[s]);
                        rc = RJ.slot_rc[s];
                        break;
                    }
                }
                if (rc == AURA_OK) {
                    rc = join_log_dicts_if_dirty(w);
                    if (rc == AURA_OK) rc = writer_reserve_blocks(w, wave);
                    for (int64_t s = 0; s < wave && rc == AURA_OK; s++) {
                        join_add_book_counts(&w->book_counts, &RJ.bcounts[s]);
                        const AuraBlockInfo *sbi = &f->blocks[b0 + s];
                        const int64_t bidx = w->nblocks++;
                        AuraBlockInfo *dbi = &w->blocks[bidx];
                        dbi->offset      = w->file_pos;
                        dbi->len         = (uint64_t)w->wave_bufs[s].len;
                        dbi->parent_rows = sbi->parent_rows;
                        dbi->child_rows  = sbi->child_rows;
                        dbi->parent_row0 = w->tot_parent;
                        dbi->child_row0  = w->tot_child;
                        dbi->min_ts      = RJ.min_ts[s];
                        dbi->max_ts      = RJ.max_ts[s];
                        dbi->crc32       = RJ.crcs[s];
                        if (w->nkey_cols > 0)
                            rc = writer_store_key_stats(w, bidx, &wave_ktmp[s * (int64_t)w->nkey_cols]);
                        if (rc == AURA_OK)
                            rc = writer_emit_bytes(w, w->wave_bufs[s].data, w->wave_bufs[s].len);
                        w->tot_parent += sbi->parent_rows;
                        w->tot_child  += sbi->child_rows;
                        unflushed += (uint64_t)w->wave_bufs[s].len;
                    }
                    if (rc == AURA_OK && w->schema.num_groups > 0) {
                        wbook_free(&w->book);
                        w->book = RJ.last_book;
                        memset(&RJ.last_book, 0, sizeof RJ.last_book);
                    }
                    if (rc == AURA_OK && w->fp && unflushed >= (4ULL << 20)) {
                        if (fflush(w->fp) != 0) rc = write_err(w);
                        unflushed = 0;
                    }
                }
                wbook_free(&RJ.last_book);
                b0 += wave;
            }
        }
        if (rc == AURA_OK && w->fp && unflushed > 0 && fflush(w->fp) != 0) rc = write_err(w);
        for (uint32_t i = 0; i < target_s->num_columns; i++) { free(map[i]); map[i] = NULL; }
        /* Release file k's mmap and decoded dictionaries immediately to bound RAM to O(D) */
        aura_file_close(fs[k]);
        fs[k] = NULL;
    }
    if (rc == AURA_OK) rc = aura_writer_finish(w);
    if (rc == AURA_OK && !out_path) rc = writer_take_mem_out(w, out_buf, out_len);
done:
    if (w) aura_writer_close(w);
    free(wave_ktmp);
    recode_buf_free(&rb);
    ws_free(&ws);
    for (uint32_t k = 0; fs && k < n_in; k++) { if (fs[k]) aura_file_close(fs[k]); if (src_cols) free(src_cols[k]); }
    for (uint32_t i = 0; map && i < AURA_MAX_COLUMNS; i++) free(map[i]);
    for (uint32_t i = 0; dict_ref && i < AURA_MAX_COLUMNS; i++) free(dict_ref[i].rec_copy);
    free(fs); free(hdr_len); free(hdr_crc); free(map); free(dict_ref); free(src_cols); free(recode); free(target_s); free(target_d);
    return rc;
}

/* ---- Repair (docs/SPEC.md 3.13) ---------------------------------------------------------------------------- */

/* An attachment of a file that exists, its stored bytes as they are (any codec), as one of the writer's */
static int writer_add_stored_attachment(AuraWriter *w, const AuraAttachmentInfo *ai, const uint8_t *stored) {
    WAttach *na = (WAttach *)realloc(w->attach, sizeof(WAttach) * (size_t)(w->nattach + 1));
    if (!na) return AURA_ERR_NOMEM;
    w->attach = na;
    WAttach *a = &w->attach[w->nattach];
    memset(a, 0, sizeof(*a));
    memcpy(a->name, ai->name, sizeof a->name);
    a->codec = ai->codec;
    a->flags = ai->flags;
    a->raw_len = ai->raw_len;
    a->stored_len = (int64_t)ai->stored_len;
    if (ai->stored_len) {
        if (!(a->stored = (uint8_t *)malloc((size_t)ai->stored_len))) return AURA_ERR_NOMEM;
        memcpy(a->stored, stored, (size_t)ai->stored_len);
    }
    a->crc32 = ai->crc32;
    w->nattach++;
    return AURA_OK;
}

/* The prefix, the plan text and the header of a file whose footer may be lost: the header's checksum must hold,
   since nothing can be read safely without the header. *data0: where the blocks start. */
static int repair_header(AuraFile *f, uint64_t *data0) {
    const uint8_t *p = f->data;
    if (f->len < 16 || memcmp(p, "AURA", 4)) return terr(AURA_ERR_CORRUPT, "it is not an Aura file (no 'AURA' at its start)");
    if (p[4] < AURA_VERSION || p[4] > AURA_VERSION_MAX)
        return terr(AURA_ERR_VERSION, "it is Aura format version %d, this release reads versions %d to %d", p[4],
                    AURA_VERSION, AURA_VERSION_MAX);
    f->version = p[4];
    if (p[5] & ~(AURA_F_CHILD_AXIS | AURA_F_HAS_META))
        return terr(AURA_ERR_VERSION, "it uses a format feature this release does not know (prefix flags 0x%02x)", p[5]);
    const uint16_t ncolumns = rd16le(p + 6);
    const uint32_t hlen = rd32le(p + 8), hcrc = rd32le(p + 12);
    if (ncolumns == 0 || ncolumns > AURA_MAX_COLUMNS || (int64_t)AURA_HEADER_OFFSET + (int64_t)hlen > f->len)
        return terr(AURA_ERR_CORRUPT, "its header is cut or damaged: nothing can be recovered safely");
    const uint8_t *h0 = p + AURA_HEADER_OFFSET;
    if (aura_crc32(h0, hlen, aura_crc32(p, 12, 0)) != hcrc)
        return terr(AURA_ERR_CRC, "its header is damaged (its checksum does not hold): nothing can be recovered safely");
    BufR hr = {h0, h0 + hlen, 0};
    const uint64_t tl = br_uv(&hr);
    if (hr.err || tl > (uint64_t)(hr.end - hr.p)) return terr(AURA_ERR_CORRUPT, "its header is damaged");
    hr.p += tl;
    f->schema.num_columns = ncolumns;
    if (br_header(&hr, &f->schema, &f->derived, f->meta, &f->nmeta) != AURA_OK ||
        schema_version(&f->schema, f->derived) > f->version)
        return terr(AURA_ERR_CORRUPT, "its header is damaged");
    f->deps_mask = (AuraMask *)calloc(ncolumns, sizeof(AuraMask));
    f->str_count = (int64_t *)calloc(ncolumns, sizeof(int64_t));
    f->dicts = (RDict *)calloc(ncolumns, sizeof(RDict));
    if (!f->deps_mask || !f->str_count || !f->dicts) return terr(AURA_ERR_NOMEM, "out of memory");
    compute_deps_masks(&f->schema, f->deps_mask);
    for (uint32_t i = 0; i < AURA_MAX_COLUMNS; i++) f->key_slot[i] = -1;
    f->nkey_cols = 0;
    for (uint32_t i = 0; i < ncolumns && f->nkey_cols < AURA_MAX_KEY_COLS; i++) {
        if (f->schema.columns[i].column_flags & AURA_COL_KEY_STATS) {
            f->key_slot[i] = (int8_t)f->nkey_cols;
            f->key_cols[f->nkey_cols++] = i;
        }
    }
    *data0 = (uint64_t)AURA_HEADER_OFFSET + hlen;
    return AURA_OK;
}

/* Reusable per-file scratch for repair_block (avoids per-block calloc/malloc/free churn). */
typedef struct {
    AuraColOut *outs;
    size_t     *dcap;
    size_t     *ncap;
    size_t     *hcap;
    uint32_t    ncols;
    int64_t    *gc[AURA_MAX_GROUPS];
    size_t      gc_cap[AURA_MAX_GROUPS];
} RepairBuf;

static void repair_buf_free(RepairBuf *rb) {
    if (!rb) return;
    for (uint32_t i = 0; rb->outs && i < rb->ncols; i++) {
        free(rb->outs[i].data);
        free(rb->outs[i].nulls);
        free(rb->outs[i].hi);
    }
    for (int g = 0; g < AURA_MAX_GROUPS; g++) free(rb->gc[g]);
    free(rb->outs);
    free(rb->dcap);
    free(rb->ncap);
    free(rb->hcap);
    memset(rb, 0, sizeof *rb);
}

static int repair_buf_init(RepairBuf *rb, uint32_t ncols) {
    if (rb->outs && rb->ncols >= ncols) return AURA_OK;
    repair_buf_free(rb);
    rb->outs = (AuraColOut *)calloc(ncols ? ncols : 1, sizeof(AuraColOut));
    rb->dcap = (size_t *)calloc(ncols ? ncols : 1, sizeof(size_t));
    rb->ncap = (size_t *)calloc(ncols ? ncols : 1, sizeof(size_t));
    rb->hcap = (size_t *)calloc(ncols ? ncols : 1, sizeof(size_t));
    if (!rb->outs || !rb->dcap || !rb->ncap || !rb->hcap) { repair_buf_free(rb); return AURA_ERR_NOMEM; }
    rb->ncols = ncols;
    return AURA_OK;
}

/* Block bytes p[0 .. len) decoded whole (every column, every check of 4 to 8; scan != 0: block length is not
   known and *used gets it), its rows read from its start, its time range into bi and any key-column statistics
   into kstats[0 .. f->nkey_cols). Only recomputes CRC-32 when scan != 0 (directory mode already verified CRC). */
static int repair_block(const AuraFile *f, WorkerScratch *ws, RepairBuf *rb, const uint8_t *p, int64_t len, int scan,
                        int64_t child_before, AuraBlockInfo *bi, KeyStatTmp *kstats, int64_t *used, int *empty) {
    const AuraSchema *s = &f->schema;
    BufR r = {p, p + len, 0};
    const uint64_t np = br_uv(&r), nc = s->num_groups ? br_uv(&r) : 0;
    const uint64_t cap_c = (uint64_t)s->block_target * 4 > 262144 ? (uint64_t)s->block_target * 4 : 262144;
    if (r.err || np == 0 || np > s->block_target || (np > 1 ? nc > cap_c : nc > (uint64_t)AURA_MAX_MSG_LEVELS))
        return AURA_ERR_CORRUPT;
    AuraMask all = {{0}}, want = {{0}};
    for (uint32_t i = 0; i < s->num_columns; i++) mask_set(&all, i);
    int rc = repair_buf_init(rb, s->num_columns);
    for (int g = 0; g < s->num_groups && rc == AURA_OK; g++)
        rc = rb_ensure_bytes((void **)&rb->gc[g], &rb->gc_cap[g], 8 * (size_t)np);
    if (rc == AURA_OK && s->ts_column >= 0) {
        const uint32_t t = (uint32_t)s->ts_column;
        mask_set(&want, t);
        rc = rb_ensure_bytes(&rb->outs[t].data, &rb->dcap[t], 8 * (size_t)np);
        if (rc == AURA_OK && (s->columns[t].column_flags & AURA_COL_NULLABLE))
            rc = rb_ensure_bytes((void **)&rb->outs[t].nulls, &rb->ncap[t], (size_t)np);
    }
    for (uint32_t k = 0; rc == AURA_OK && k < f->nkey_cols; k++) {
        const uint32_t col = f->key_cols[k];
        const AuraColumn *sl = &s->columns[col];
        mask_set(&want, col);
        rc = rb_ensure_bytes(&rb->outs[col].data, &rb->dcap[col], dec_elem_size(sl) * (size_t)np);
        if (rc == AURA_OK && (sl->column_flags & AURA_COL_NULLABLE))
            rc = rb_ensure_bytes((void **)&rb->outs[col].nulls, &rb->ncap[col], (size_t)np);
    }
    /* Emit every dictionary-backed column (STR and text-form) so decode_block validates every string id
       and text-form exception id against f->str_count[i] (essential when dictionaries came from a journal). */
    for (uint32_t i = 0; rc == AURA_OK && i < s->num_columns; i++) {
        const AuraColumn *sl = &s->columns[i];
        if (!col_has_dict(sl)) continue;
        const uint64_t rn = sl->axis == 0 ? np : nc;
        const size_t nalloc = (size_t)(rn ? rn : 1);
        mask_set(&want, i);
        rc = rb_ensure_bytes(&rb->outs[i].data, &rb->dcap[i], dec_elem_size(sl) * nalloc);
        if (rc == AURA_OK && (sl->column_flags & AURA_COL_NULLABLE))
            rc = rb_ensure_bytes((void **)&rb->outs[i].nulls, &rb->ncap[i], nalloc);
        if (rc == AURA_OK && sl->text_form)
            rc = rb_ensure_bytes((void **)&rb->outs[i].hi, &rb->hcap[i], sizeof(int64_t) * nalloc);
    }
    ws->scan = scan;
    ws->scan_len = 0;
    if (rc == AURA_OK)
        rc = decode_block_isa(s, f->str_count, ws, p, len, (int64_t)np, (int64_t)nc, child_before, 0, 0, &all, &want,
                              rb->outs, s->num_groups ? rb->gc : NULL, NULL, 0);
    /* a message without levels (a killed writer may not have marked AURA_BOOK_EMPTY_ROWS in its header yet) */
    for (uint64_t k = 0; rc == AURA_OK && s->num_groups && k < np; k++) {
        int64_t lv = 0;
        for (int g = 0; g < s->num_groups; g++) lv += rb->gc[g][k];
        if (!lv) *empty = 1;
    }
    ws->scan = 0;
    if (rc == AURA_OK) {
        *used = ws->scan_len;
        memset(bi, 0, sizeof *bi);
        bi->len = (uint64_t)ws->scan_len;
        bi->parent_rows = (int64_t)np;
        bi->child_rows = (int64_t)nc;
        bi->crc32 = scan ? aura_crc32(p, ws->scan_len, 0) : 0;
        bi->min_ts = 0;
        bi->max_ts = 0;
        if (scan && s->ts_column >= 0) { /* the stored values compared as int64, over the rows whose time is not null (3.7) */
            const int64_t *tsv = (const int64_t *)rb->outs[s->ts_column].data;
            const uint8_t *tsn = (s->columns[s->ts_column].column_flags & AURA_COL_NULLABLE)
                                 ? rb->outs[s->ts_column].nulls : NULL;
            int64_t mn = INT64_MAX, mx = INT64_MIN;
            for (uint64_t k = 0; k < np; k++) {
                if (tsn && tsn[k]) continue;
                if (tsv[k] < mn) mn = tsv[k];
                if (tsv[k] > mx) mx = tsv[k];
            }
            bi->min_ts = mn;
            bi->max_ts = mx;
        }
        if (kstats) {
            for (uint32_t k = 0; k < f->nkey_cols; k++) {
                const uint32_t col = f->key_cols[k];
                const uint8_t *nl = (s->columns[col].column_flags & AURA_COL_NULLABLE) ? rb->outs[col].nulls : NULL;
                key_stat_compute(&s->columns[col], rb->outs[col].data, nl, 0, (int64_t)np, &kstats[k]);
            }
        }
    }
    return rc;
}

/* Recover text dictionaries from the sibling journal (<in_path>.dict) written alongside an unfinished
   temporary file while blocks were emitted. Every record is CRC-32 checked; a partial or damaged tail record
   ends the journal cleanly without inventing entries. Returns 1 if a matching journal was loaded, 0 if no
   matching journal exists, or AURA_ERR_NOMEM on allocation failure. */
static int repair_dict_journal(AuraFile *f, const char *in_path, uint32_t header_crc) {
    const size_t plen0 = strlen(in_path);
    char *jpath = (char *)malloc(plen0 + 6);
    if (!jpath) return AURA_ERR_NOMEM;
    memcpy(jpath, in_path, plen0);
    memcpy(jpath + plen0, ".dict", 6);
    const uint8_t *jmap = NULL;
    int64_t jlen = 0;
    const int mrc = aura_os_mmap_ro(jpath, &jmap, &jlen);
    free(jpath);
    if (mrc == AURA_ERR_NOMEM) return AURA_ERR_NOMEM;
    if (mrc != AURA_OK) return 0;
    const uint32_t nc = f->schema.num_columns;
    if (jlen < 16 || memcmp(jmap, "ADCT", 4) != 0 || jmap[4] != 1 || jmap[5] || jmap[6] || jmap[7] ||
        rd32le(jmap + 8) != header_crc || rd16le(jmap + 12) != nc || rd16le(jmap + 14) != 0) {
        aura_os_munmap_ro(jmap, jlen);
        return 0;
    }
    WDict *wd = (WDict *)calloc(nc, sizeof(WDict));
    if (!wd) { aura_os_munmap_ro(jmap, jlen); return AURA_ERR_NOMEM; }
    int nomem = 0;
    int64_t pos = 16;
    while (pos + 26 <= jlen) {
        if (memcmp(jmap + pos, "DR01", 4) != 0) break;
        const uint16_t col = rd16le(jmap + pos + 4);
        const uint32_t first_id = rd32le(jmap + pos + 6);
        const uint32_t cnt = rd32le(jmap + pos + 10);
        const uint64_t plen = rd64le(jmap + pos + 14);
        if (col >= nc || !col_has_dict(&f->schema.columns[col]) || cnt == 0 ||
            plen > (uint64_t)(jlen - pos - 26) || first_id != (uint32_t)wd[col].count ||
            (uint64_t)first_id + (uint64_t)cnt > (uint64_t)INT32_MAX)
            break;
        const uint32_t want_crc = rd32le(jmap + pos + 22 + plen);
        if (aura_crc32(jmap + pos, (int64_t)(22 + plen), 0) != want_crc) break;
        /* Pass 1: validate every entry in the record before mutating wd[col] */
        BufR pr = {jmap + pos + 22, jmap + pos + 22 + plen, 0};
        uint64_t add_bytes = 0;
        int ok = 1;
        for (uint32_t e = 0; e < cnt; e++) {
            const uint64_t elen = br_uv(&pr);
            if (pr.err || elen > (uint64_t)(pr.end - pr.p) || add_bytes > (uint64_t)jlen - elen) { ok = 0; break; }
            pr.p += elen;
            add_bytes += elen;
        }
        if (!ok || pr.p != pr.end) break;
        /* Pass 2: append validated entries into wd[col] */
        WDict *d = &wd[col];
        if (d->count + (int64_t)cnt + 1 > d->cap_offs) {
            int64_t need_offs = d->count + (int64_t)cnt + 1;
            int64_t ncap = d->cap_offs ? d->cap_offs : 64;
            while (ncap < need_offs) {
                if (ncap > INT64_MAX / 2) { ncap = need_offs; break; }
                ncap *= 2;
            }
            if ((uint64_t)ncap > SIZE_MAX / sizeof(int64_t)) { nomem = 1; break; }
            int64_t *no = (int64_t *)realloc(d->offs, sizeof(int64_t) * (size_t)ncap);
            if (!no) { nomem = 1; break; }
            if (!d->offs) no[0] = 0;
            d->offs = no;
            d->cap_offs = ncap;
        }
        if ((uint64_t)d->nbytes + add_bytes > (uint64_t)d->cap_bytes) {
            uint64_t need_b = (uint64_t)d->nbytes + add_bytes;
            uint64_t ncap = d->cap_bytes ? (uint64_t)d->cap_bytes : 256;
            while (ncap < need_b) {
                if (ncap > (uint64_t)INT64_MAX / 2) { ncap = need_b; break; }
                ncap *= 2;
            }
            if (ncap > (uint64_t)SIZE_MAX) { nomem = 1; break; }
            uint8_t *nb = (uint8_t *)realloc(d->bytes, (size_t)ncap);
            if (!nb) { nomem = 1; break; }
            d->bytes = nb;
            d->cap_bytes = (int64_t)ncap;
        }
        pr.p = jmap + pos + 22;
        pr.err = 0;
        for (uint32_t e = 0; e < cnt; e++) {
            const uint64_t elen = br_uv(&pr);
            if (elen) memcpy(d->bytes + d->nbytes, pr.p, (size_t)elen);
            pr.p += elen;
            d->nbytes += (int64_t)elen;
            d->offs[d->count + 1] = d->nbytes;
            d->count++;
        }
        pos += 26 + (int64_t)plen;
    }
    aura_os_munmap_ro(jmap, jlen);
    for (uint32_t i = 0; i < nc && !nomem; i++) {
        if (!col_has_dict(&f->schema.columns[i])) continue;
        WDict *d = &wd[i];
        if (!d->offs) {
            d->offs = (int64_t *)calloc(1, sizeof(int64_t));
            if (!d->offs) { nomem = 1; break; }
        }
        if (!d->bytes) {
            d->bytes = (uint8_t *)malloc(1);
            if (!d->bytes) { nomem = 1; break; }
        }
        f->dicts[i].offs = d->offs;
        f->dicts[i].bytes = d->bytes;
        f->dicts[i].count = d->count;
        f->dicts[i].total = d->nbytes;
        f->dicts[i].state = 1;
        f->str_count[i] = d->count;
        d->offs = NULL;
        d->bytes = NULL;
    }
    for (uint32_t i = 0; i < nc; i++) wdict_free(&wd[i]);
    free(wd);
    if (nomem) {
        for (uint32_t i = 0; i < nc; i++) {
            free(f->dicts[i].offs); f->dicts[i].offs = NULL;
            free(f->dicts[i].bytes); f->dicts[i].bytes = NULL;
            f->dicts[i].count = f->dicts[i].total = 0;
            f->dicts[i].state = 0;
            f->str_count[i] = 0;
        }
        return AURA_ERR_NOMEM;
    }
    return 1;
}

int aura_repair(const char *out_path, const char *in_path, AuraRepairReport *report, uint8_t **out_buf,
                int64_t *out_len) {
    g_last_error[0] = 0;
    if (!in_path || (!out_path && (!out_buf || !out_len)))
        return terr(AURA_ERR_ARGS, "aura_repair: no file to repair, or nowhere to put the result");
    if (out_buf) *out_buf = NULL;
    if (out_len) *out_len = 0;
    AuraRepairReport R;
    memset(&R, 0, sizeof R);
    if (isa_check() != AURA_OK) return AURA_ERR_ISA;
    const uint8_t *map = NULL;
    int64_t len = 0;
    int rc = aura_os_mmap_ro(in_path, &map, &len);
    if (rc != AURA_OK) return terr(rc, "cannot read '%s': %s", in_path, strerror(errno));
    AuraFile *f = file_alloc();
    AuraWriter *w = NULL;
    WorkerScratch ws;
    memset(&ws, 0, sizeof ws);
    RepairBuf rbuf;
    memset(&rbuf, 0, sizeof rbuf);
    RecodeBuf rec_buf;
    memset(&rec_buf, 0, sizeof rec_buf);
    if (!f) { aura_os_munmap_ro(map, len); return terr(AURA_ERR_NOMEM, "out of memory"); }
    f->data = map;
    f->len = len;
    f->is_mmap = 1;
    /* the directory: trusted when the file opens and the checksums of its header and footer hold */
    uint64_t data0 = 0, dict_off = 0;
    int directory = parse_aura_container(f, 1) == AURA_OK;
    if (directory) data0 = (uint64_t)AURA_HEADER_OFFSET + rd32le(map + 8);
    else {
        /* the blocks one after the other from the header on; the dictionaries, when the trailer still says where */
        f->data = NULL; /* the mapping stays: a fresh state for the same bytes */
        aura_file_close(f);
        if (!(f = file_alloc())) { aura_os_munmap_ro(map, len); return terr(AURA_ERR_NOMEM, "out of memory"); }
        f->data = map;
        f->len = len;
        f->is_mmap = 1;
        if ((rc = repair_header(f, &data0)) != AURA_OK) { rc = terr(rc, "cannot repair '%s': %s", in_path, g_last_error); goto done; }
        R.scanned = 1;
        int dicts = 0;
        for (uint32_t i = 0; i < f->schema.num_columns; i++) dicts |= col_has_dict(&f->schema.columns[i]);
        const uint8_t *tr = map + len - AURA_TRAILER_LEN;
        if (len >= (int64_t)(data0 + AURA_TRAILER_LEN) && !memcmp(tr + 28, "AIX1", 4)) {
            const uint64_t io = rd64le(tr), d = rd64le(tr + 8);
            if (d >= data0 && d <= io && io <= (uint64_t)len - AURA_TRAILER_LEN) dict_off = d;
            if (dict_off && dicts && dict_section_parse(f, map + dict_off, map + io) != AURA_OK) dict_off = 0;
        }
        int dicts_ok = !dicts || dict_off != 0;
        if (dicts && !dict_off) {
            int jrc = repair_dict_journal(f, in_path, rd32le(map + 12));
            if (jrc < 0) { rc = terr(jrc, "out of memory"); goto done; }
            dicts_ok = jrc;
        }
        if (!dicts_ok) {
            char names[300] = "";
            size_t at = 0;
            for (uint32_t i = 0; i < f->schema.num_columns && at < sizeof names; i++)
                if (col_has_dict(&f->schema.columns[i]))
                    at += (size_t)snprintf(names + at, sizeof names - at, "%s'%s'", at ? ", " : "", f->schema.columns[i].name);
            rc = terr(AURA_ERR_CORRUPT, "cannot repair '%s': its end is lost (an unfinished or cut file), and with it the "
                      "dictionaries of its text columns %s, which are written last; the text of those columns cannot be "
                      "recovered", in_path, names);
            goto done;
        }
    }
    if ((rc = join_writer_open(&w, out_path, &f->schema, f->derived)) != AURA_OK) {
        if (!g_last_error[0]) rc = terr(rc, "cannot write '%s'", out_path ? out_path : "(memory)");
        goto done;
    }
    for (uint32_t m = 0; m < f->nmeta && rc == AURA_OK; m++) rc = aura_writer_set_meta(w, f->meta[m].key, f->meta[m].val, f->meta[m].len);
    if (rc != AURA_OK) goto done;
    if (directory) w->description = notes_description(f);
    w->schema.book_flags |= (uint8_t)(f->schema.book_flags & AURA_BOOK_EMPTY_ROWS);
    for (uint32_t i = 0; i < f->schema.num_columns && rc == AURA_OK; i++) {
        if (!col_has_dict(&f->schema.columns[i])) continue;
        int64_t cnt = 0;
        const int64_t *offs = NULL;
        const uint8_t *bytes = NULL;
        if ((rc = aura_file_str_dict(f, i, &cnt, &offs, &bytes)) != AURA_OK) {
            rc = terr(rc, "cannot repair '%s': the dictionary of the text column '%s' is damaged, so its text cannot be "
                      "recovered", in_path, f->schema.columns[i].name);
            break;
        }
        int32_t *ids = (int32_t *)malloc(sizeof(int32_t) * (size_t)(cnt ? cnt : 1));
        if (!ids) { rc = terr(AURA_ERR_NOMEM, "out of memory"); break; }
        rc = aura_writer_intern(w, i, bytes, offs, cnt, ids); /* the same ids: the blocks keep their bytes */
        if (rc == AURA_OK) {
            for (int64_t k = 0; k < cnt; k++) {
                if (ids[k] != (int32_t)k) {
                    rc = terr(AURA_ERR_CORRUPT,
                              "cannot repair '%s': the dictionary of the text column '%s' is damaged, so its text "
                              "cannot be recovered",
                              in_path, f->schema.columns[i].name);
                    break;
                }
            }
        }
        free(ids);
    }
    if (rc != AURA_OK) goto done;

    int empty = 0;
    uint64_t unflushed = 0;
    if (directory) {
        AuraMask all_mask = {{0}};
        for (uint32_t i = 0; i < f->schema.num_columns; i++) mask_set(&all_mask, i);
        int prev_recoded = 0;
        for (int64_t b = 0; b < f->nblocks && rc == AURA_OK; b++) {
            const AuraBlockInfo *src = &f->blocks[b];
            const uint8_t *p = map + src->offset;
            AuraBlockInfo bi;
            KeyStatTmp kstats[AURA_MAX_KEY_COLS];
            int64_t used = 0;
            const int crc_ok = (aura_crc32(p, src->len, 0) == src->crc32);
            int empty_tmp = empty;
            int brc = crc_ok ? repair_block(f, &ws, &rbuf, p, (int64_t)src->len, 0, w->tot_child, &bi,
                                            f->nkey_cols ? kstats : NULL, &used, &empty_tmp)
                             : AURA_ERR_CRC;
            if (brc == AURA_ERR_NOMEM) { rc = terr(AURA_ERR_NOMEM, "out of memory"); break; }
            const int good = (brc == AURA_OK && bi.parent_rows == src->parent_rows && bi.child_rows == src->child_rows);
            if (good) {
                empty = empty_tmp;
                if (prev_recoded) {
                    for (int g = 0; g < w->schema.num_groups; g++) w->book.n[g] = 0;
                    prev_recoded = 0;
                }
                rc = writer_add_block(w, p, src->len, src, f->nkey_cols ? kstats : NULL);
                unflushed += src->len;
                R.blocks_kept++; R.rows_kept += src->parent_rows; R.level_rows_kept += src->child_rows;
            } else if (crc_ok && f->schema.num_groups > 0 && src->child_row0 > w->tot_child) {
                /* SPEC 7.4 recovery: an earlier book block was dropped, shrinking w->tot_child below what this
                   intact block's resting starting book needs (T <= C + min(child_before, 2^24)). Verify the block
                   decodes whole under its original child_row0, then recode it from the kept prefix's book state
                   (empty right after a drop, continuous across consecutive recoded blocks) so the repaired file
                   strictly satisfies SPEC 7.4 and recovers all rows instead of cascadingly dropping the book. */
                empty_tmp = empty;
                brc = repair_block(f, &ws, &rbuf, p, (int64_t)src->len, 0, src->child_row0, &bi,
                                   f->nkey_cols ? kstats : NULL, &used, &empty_tmp);
                if (brc == AURA_ERR_NOMEM) { rc = terr(AURA_ERR_NOMEM, "out of memory"); break; }
                if (brc == AURA_OK && bi.parent_rows == src->parent_rows && bi.child_rows == src->child_rows) {
                    empty = empty_tmp;
                    if (!prev_recoded) {
                        for (int g = 0; g < w->schema.num_groups; g++) w->book.n[g] = 0;
                    }
                    rc = join_recode_block_one(w, f, b, NULL, NULL, &all_mask, 0, &ws, &rec_buf);
                    if (rc == AURA_OK) {
                        prev_recoded = 1;
                        unflushed += src->len;
                        R.blocks_kept++; R.rows_kept += src->parent_rows; R.level_rows_kept += src->child_rows;
                    }
                } else {
                    if (prev_recoded) {
                        for (int g = 0; g < w->schema.num_groups; g++) w->book.n[g] = 0;
                        prev_recoded = 0;
                    }
                    R.blocks_dropped++; R.rows_dropped += src->parent_rows; R.level_rows_dropped += src->child_rows;
                }
            } else {
                if (prev_recoded) {
                    for (int g = 0; g < w->schema.num_groups; g++) w->book.n[g] = 0;
                    prev_recoded = 0;
                }
                R.blocks_dropped++; R.rows_dropped += src->parent_rows; R.level_rows_dropped += src->child_rows;
            }
            if (rc == AURA_OK && w->fp && unflushed >= (4ULL << 20)) {
                if (fflush(w->fp) != 0) rc = write_err(w);
                unflushed = 0;
            }
        }
        for (uint32_t k = 0; k < f->nattachments && rc == AURA_OK; k++) {
            const uint8_t *st = NULL;
            int64_t sl = 0;
            if (aura_file_attachment_stored(f, f->attachments[k].name, 1, &st, &sl) == AURA_OK)
                rc = writer_add_stored_attachment(w, &f->attachments[k], st);
            else R.attachments_dropped++;
        }
    } else {
        /* scan: each block decoded whole tells where it ends; the first that does not decode ends the scan (what
           follows it cannot be found: blocks carry no length of their own) */
        const uint64_t end = dict_off ? dict_off : (uint64_t)len;
        uint64_t at = data0;
        while (at < end && rc == AURA_OK) {
            AuraBlockInfo bi;
            KeyStatTmp kstats[AURA_MAX_KEY_COLS];
            int64_t used = 0;
            int brc = repair_block(f, &ws, &rbuf, map + at, (int64_t)(end - at), 1, w->tot_child, &bi,
                                   f->nkey_cols ? kstats : NULL, &used, &empty);
            if (brc == AURA_ERR_NOMEM) { rc = terr(AURA_ERR_NOMEM, "out of memory"); break; }
            if (brc != AURA_OK || used <= 0) break;
            rc = writer_add_block(w, map + at, (uint64_t)used, &bi, f->nkey_cols ? kstats : NULL);
            unflushed += (uint64_t)used;
            if (rc == AURA_OK && w->fp && unflushed >= (4ULL << 20)) {
                if (fflush(w->fp) != 0) rc = write_err(w);
                unflushed = 0;
            }
            R.blocks_kept++; R.rows_kept += bi.parent_rows; R.level_rows_kept += bi.child_rows;
            at += (uint64_t)used;
        }
        R.bytes_unread = (int64_t)(end - at);
    }
    if (rc == AURA_OK && w->fp && unflushed > 0 && fflush(w->fp) != 0) rc = write_err(w);
    /* a book of level updates whose blocks hold a message without levels: its row of the table (7.9) */
    if (empty && f->schema.num_derived && (f->derived[0].role & AURA_ROLE_MASK) == AURA_ROLE_SIDE)
        w->schema.book_flags |= AURA_BOOK_EMPTY_ROWS;
    if (rc == AURA_OK) rc = aura_writer_finish(w);
    if (rc == AURA_OK && !out_path) rc = writer_take_mem_out(w, out_buf, out_len);
done:
    if (w) aura_writer_close(w);
    recode_buf_free(&rec_buf);
    repair_buf_free(&rbuf);
    ws_free(&ws);
    aura_file_close(f); /* unmaps */
    if (report) *report = R;
    return rc;
}
