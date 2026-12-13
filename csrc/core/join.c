/* join.c: files joined block by block (aura_join: docs/SPEC.md 3.12) and files repaired (aura_repair: 3.13).
   Both write a new file through the container writer from the blocks of files that exist: a block is copied byte
   for byte (its checksum with it) whenever its bytes stay valid in the new file, and is coded again only when it
   must change (a text id that the merged dictionary numbers differently).
   May call: everything before it (the writer, the container, the reader, the plan bytes).
   Included by the unity file csrc/aura.c. */

/* A writer for a copy of files of one schema (the schema and derived columns of a file that exists, so text forms
   are allowed, unlike the explicit-schema writer), on path, or in memory when path is NULL */
static int join_writer_open(AuraWriter **out, const char *path, const AuraSchema *schema, const AuraDerived *derived) {
    *out = NULL;
    if (isa_check() != AURA_OK) return AURA_ERR_ISA;
    AuraWriter *w = (AuraWriter *)calloc(1, sizeof(AuraWriter));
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

/* Block bytes p[0 .. len) of a file that exist, with their directory entry src, as the writer's next block */
static int writer_add_block(AuraWriter *w, const uint8_t *p, uint64_t len, const AuraBlockInfo *src) {
    int rc = w->header_written ? AURA_OK : writer_write_header(w);
    if (rc != AURA_OK) return rc;
    if ((rc = writer_reserve_blocks(w, 1)) != AURA_OK) return rc;
    AuraBlockInfo *bi = &w->blocks[w->nblocks++];
    bi->offset      = w->file_pos;
    bi->len         = len;
    bi->parent_rows = src->parent_rows;
    bi->child_rows  = src->child_rows;
    bi->parent_row0 = w->tot_parent;
    bi->child_row0  = w->tot_child;
    bi->min_ts      = src->min_ts;
    bi->max_ts      = src->max_ts;
    bi->crc32       = src->crc32;
    if ((rc = writer_emit_bytes(w, p, (int64_t)len)) != AURA_OK) return rc;
    w->tot_parent += src->parent_rows;
    w->tot_child  += src->child_rows;
    return AURA_OK;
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

/* Block b of file f coded again into w with its text ids mapped (map[i]: per dictionary column, the new id of
   every old id; NULL for the other columns): the stored values decoded, the ids changed, one block coded */
static int join_recode_block(AuraWriter *w, const AuraFile *f, int64_t b, int32_t *const *map) {
    const AuraSchema *s = &f->schema;
    const AuraBlockInfo *bi = &f->blocks[b];
    const int64_t np = bi->parent_rows, nc = bi->child_rows;
    AuraColOut *outs = (AuraColOut *)calloc(s->num_columns, sizeof(AuraColOut));
    AuraColIn *cin = (AuraColIn *)calloc(s->num_columns, sizeof(AuraColIn));
    int64_t *gc[AURA_MAX_GROUPS] = {0};
    AuraMask want = {{0}};
    int rc = outs && cin ? AURA_OK : terr(AURA_ERR_NOMEM, "out of memory");
    for (uint32_t i = 0; i < s->num_columns && rc == AURA_OK; i++) {
        const AuraColumn *c = &s->columns[i];
        const int64_t n = c->axis ? nc : np;
        /* the values the writer takes back: a float with exceptions as doubles (its exceptions kept exactly),
           everything else as stored */
        const int f64 = c->phys_kind == AURA_KIND_FLOAT64 && c->scale != 255 && (c->column_flags & AURA_COL_EXCEPTIONS);
        outs[i].out_is_f64 = f64 ? AURA_OUT_F64 : 0;
        outs[i].data = malloc((size_t)(n ? n : 1) * dec_elem_size(c));
        if (c->column_flags & AURA_COL_NULLABLE) outs[i].nulls = (uint8_t *)malloc((size_t)(n ? n : 1));
        if (col_has_words(c) && !f64) outs[i].hi = (int64_t *)malloc(8 * (size_t)(n ? n : 1));
        if (!outs[i].data || ((c->column_flags & AURA_COL_NULLABLE) && !outs[i].nulls) ||
            (col_has_words(c) && !f64 && !outs[i].hi))
            rc = terr(AURA_ERR_NOMEM, "out of memory");
        mask_set(&want, i);
    }
    for (int g = 0; g < s->num_groups && rc == AURA_OK; g++)
        if (!(gc[g] = (int64_t *)malloc(8 * (size_t)(np ? np : 1)))) rc = terr(AURA_ERR_NOMEM, "out of memory");
    if (rc == AURA_OK) rc = aura_file_read_blocks(f, b, b + 1, &want, outs, s->num_groups ? gc : NULL, 1, 1);
    for (uint32_t i = 0; i < s->num_columns && rc == AURA_OK; i++) {
        const AuraColumn *c = &s->columns[i];
        const int64_t n = c->axis ? nc : np;
        if (map[i] && c->phys_kind == AURA_KIND_STR) {
            int32_t *v = (int32_t *)outs[i].data;
            for (int64_t r = 0; r < n; r++)
                if (!(outs[i].nulls && outs[i].nulls[r])) v[r] = map[i][v[r]];
                else v[r] = 0;
        }
        if (map[i] && c->text_form && outs[i].hi)
            for (int64_t r = 0; r < n; r++) if (outs[i].hi[r] > 0) outs[i].hi[r] = (int64_t)map[i][outs[i].hi[r] - 1] + 1;
        cin[i].data = outs[i].data;
        cin[i].nulls = outs[i].nulls;
        cin[i].input_is_f64 = outs[i].out_is_f64 ? 1 : 0;
        cin[i].hi = outs[i].hi;
    }
    if (rc == AURA_OK) {
        if (!w->header_written && (rc = writer_write_header(w)) != AURA_OK) goto done;
        w->batch_ends_block = 1; /* the block ends with these rows: one block as the file had it */
        rc = aura_writer_write_batch(w, np, nc, s->num_groups ? (const int64_t *const *)gc : NULL, cin);
        w->batch_ends_block = 0;
        if (rc == AURA_OK && w->st_p) rc = writer_flush_stage(w, 1);
        if (rc != AURA_OK) rc = terr(rc, "cannot code block %lld again: %s", (long long)b, aura_strerror(rc));
    }
done:
    for (uint32_t i = 0; outs && i < s->num_columns; i++) { free(outs[i].data); free(outs[i].nulls); free(outs[i].hi); }
    for (int g = 0; g < AURA_MAX_GROUPS; g++) free(gc[g]);
    free(outs);
    free(cin);
    return rc;
}

int aura_join(const char *out_path, const char *const *in_paths, uint32_t n_in, uint8_t **out_buf, int64_t *out_len) {
    g_last_error[0] = 0;
    if (!in_paths || n_in == 0 || (!out_path && (!out_buf || !out_len)))
        return terr(AURA_ERR_ARGS, "aura_join: no files to join, or nowhere to put the result");
    if (out_buf) *out_buf = NULL;
    if (out_len) *out_len = 0;
    AuraFile **fs = (AuraFile **)calloc(n_in, sizeof(AuraFile *));
    int32_t **map = (int32_t **)calloc(AURA_MAX_COLUMNS, sizeof(int32_t *));
    uint8_t *recode = (uint8_t *)calloc(n_in, 1), *plan0 = NULL;
    int64_t plan0_len = 0;
    AuraWriter *w = NULL;
    int rc = fs && map && recode ? AURA_OK : terr(AURA_ERR_NOMEM, "out of memory");
    for (uint32_t k = 0; k < n_in && rc == AURA_OK; k++) {
        if (!in_paths[k]) { rc = terr(AURA_ERR_ARGS, "aura_join: file %u has no path", k); break; }
        if ((rc = aura_file_open_path(&fs[k], in_paths[k], 1)) != AURA_OK) {
            rc = terr(rc, "cannot join '%s': %s", in_paths[k], g_last_error[0] ? g_last_error : aura_strerror(rc));
            break;
        }
        const AuraFile *f = fs[k];
        if (f->nattachments)
            { rc = terr(AURA_ERR_ARGS, "cannot join '%s': it has attachments, which belong to one file", in_paths[k]); break; }
        /* the same coding: the same saved plan (5.5; a fact of the rows such as AURA_BOOK_EMPTY_ROWS is not part of
           it), and the same metadata */
        uint8_t *pb = NULL;
        int64_t pl = 0;
        if ((rc = plan_bytes_write(&f->schema, f->derived, &pb, &pl)) != AURA_OK) break;
        if (k == 0) { plan0 = pb; plan0_len = pl; }
        else {
            const int same = pl == plan0_len && !memcmp(pb, plan0, (size_t)pl);
            free(pb);
            if (!same) {
                rc = terr(AURA_ERR_PLAN, "cannot join '%s' to '%s': the files are coded differently (their saved plans "
                          "differ: aura plan export shows both); write the second with the plan of the first "
                          "(aura.write(..., plan=aura.plan(first)), Rust WriteOptions::plan) to join them block by block",
                          in_paths[k], in_paths[0]);
                break;
            }
            int meta = f->nmeta == fs[0]->nmeta;
            for (uint32_t m = 0; meta && m < f->nmeta; m++)
                meta = !strcmp(f->meta[m].key, fs[0]->meta[m].key) && f->meta[m].len == fs[0]->meta[m].len &&
                       !memcmp(f->meta[m].val, fs[0]->meta[m].val, f->meta[m].len);
            if (!meta) {
                rc = terr(AURA_ERR_ARGS, "cannot join '%s' to '%s': their metadata differ (a joined file has one "
                          "header)", in_paths[k], in_paths[0]);
                break;
            }
        }
    }
    if (rc != AURA_OK) goto done;
    const AuraSchema *s = &fs[0]->schema;
    if ((rc = join_writer_open(&w, out_path, s, fs[0]->derived)) != AURA_OK) {
        if (!g_last_error[0]) rc = terr(rc, "cannot write '%s'", out_path ? out_path : "(memory)");
        goto done;
    }
    for (uint32_t m = 0; m < fs[0]->nmeta && rc == AURA_OK; m++)
        rc = aura_writer_set_meta(w, fs[0]->meta[m].key, fs[0]->meta[m].val, fs[0]->meta[m].len);
    w->description = notes_description(fs[0]);
    for (uint32_t k = 0; k < n_in; k++) w->schema.book_flags |= (uint8_t)(fs[k]->schema.book_flags & AURA_BOOK_EMPTY_ROWS);
    /* the merged dictionaries: the first file's entries, then each later file's new entries in its order; a file
       whose entries land elsewhere has its blocks coded again with the ids mapped */
    for (uint32_t k = 0; k < n_in && rc == AURA_OK; k++) {
        for (uint32_t i = 0; i < s->num_columns && rc == AURA_OK; i++) {
            if (!col_has_dict(&s->columns[i])) continue;
            int64_t cnt = 0;
            const int64_t *offs = NULL;
            const uint8_t *bytes = NULL;
            if ((rc = aura_file_str_dict(fs[k], i, &cnt, &offs, &bytes)) != AURA_OK) {
                rc = terr(rc, "cannot join '%s': the dictionary of column '%s' is damaged", in_paths[k], s->columns[i].name);
                break;
            }
            int32_t *ids = (int32_t *)malloc(sizeof(int32_t) * (size_t)(cnt ? cnt : 1));
            if (!ids) { rc = terr(AURA_ERR_NOMEM, "out of memory"); break; }
            if ((rc = aura_writer_intern(w, i, bytes, offs, cnt, ids)) != AURA_OK) {
                free(ids);
                rc = terr(rc, "cannot join: the merged dictionary of column '%s' is too large", s->columns[i].name);
                break;
            }
            int identity = 1;
            for (int64_t j = 0; j < cnt && identity; j++) identity = ids[j] == (int32_t)j;
            if (identity) { free(ids); continue; }
            if (s->num_groups) {
                free(ids);
                rc = terr(AURA_ERR_ARGS, "cannot join '%s' to '%s' block by block: the text column '%s' numbers its "
                          "values differently, and an order book's blocks are not coded again (write the files as one "
                          "book)", in_paths[k], in_paths[0], s->columns[i].name);
                break;
            }
            recode[k] = 1;
            free(map[i]);
            map[i] = ids; /* kept for this file's blocks; freed when the next file's map of the column comes */
        }
        /* the blocks of file k: copied, or coded again with this file's maps */
        const AuraFile *f = fs[k];
        for (int64_t b = 0; b < f->nblocks && rc == AURA_OK; b++) {
            const AuraBlockInfo *bi = &f->blocks[b];
            const uint8_t *p = f->data + bi->offset;
            if (aura_crc32(p, bi->len, 0) != bi->crc32) {
                rc = terr(AURA_ERR_CRC, "cannot join '%s': block %lld is damaged (its checksum does not hold); "
                          "aura repair writes the file without it", in_paths[k], (long long)b);
                break;
            }
            rc = recode[k] ? join_recode_block(w, f, b, map) : writer_add_block(w, p, bi->len, bi);
        }
        for (uint32_t i = 0; i < s->num_columns; i++) { free(map[i]); map[i] = NULL; }
    }
    if (rc == AURA_OK) rc = aura_writer_finish(w);
    if (rc == AURA_OK && !out_path) {
        int64_t len = 0;
        const uint8_t *d = aura_writer_buf_data(w, &len);
        if (!(*out_buf = (uint8_t *)malloc((size_t)(len ? len : 1)))) rc = terr(AURA_ERR_NOMEM, "out of memory");
        else { memcpy(*out_buf, d, (size_t)len); *out_len = len; }
    }
done:
    if (w) aura_writer_close(w);
    for (uint32_t k = 0; fs && k < n_in; k++) if (fs[k]) aura_file_close(fs[k]);
    for (uint32_t i = 0; map && i < AURA_MAX_COLUMNS; i++) free(map[i]);
    free(fs); free(map); free(recode); free(plan0);
    return rc;
}
