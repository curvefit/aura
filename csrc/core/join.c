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
    *data0 = (uint64_t)AURA_HEADER_OFFSET + hlen;
    return AURA_OK;
}

/* Block bytes p[0 .. len) decoded whole (every column, every check of 4 to 8; len < 0: the block's length is not
   known and *used gets it), its rows (*np, *nc) read from its start, its time range into bi */
static int repair_block(const AuraFile *f, WorkerScratch *ws, const uint8_t *p, int64_t len, int scan,
                        int64_t child_before, AuraBlockInfo *bi, int64_t *used, int *empty) {
    const AuraSchema *s = &f->schema;
    BufR r = {p, p + len, 0};
    const uint64_t np = br_uv(&r), nc = s->num_groups ? br_uv(&r) : 0;
    const uint64_t cap_c = (uint64_t)s->block_target * 4 > 262144 ? (uint64_t)s->block_target * 4 : 262144;
    if (r.err || np == 0 || np > s->block_target || (np > 1 ? nc > cap_c : nc > (uint64_t)AURA_MAX_MSG_LEVELS))
        return AURA_ERR_CORRUPT;
    AuraMask all = {{0}}, want = {{0}};
    for (uint32_t i = 0; i < s->num_columns; i++) mask_set(&all, i);
    AuraColOut *outs = (AuraColOut *)calloc(s->num_columns, sizeof(AuraColOut));
    int64_t *tsv = NULL, *gc[AURA_MAX_GROUPS] = {0};
    uint8_t *tsn = NULL;
    int rc = outs ? AURA_OK : AURA_ERR_NOMEM;
    for (int g = 0; g < s->num_groups && rc == AURA_OK; g++)
        if (!(gc[g] = (int64_t *)malloc(8 * (size_t)np))) rc = AURA_ERR_NOMEM;
    if (rc == AURA_OK && s->ts_column >= 0) {
        const int t = s->ts_column;
        mask_set(&want, (uint32_t)t);
        tsv = (int64_t *)malloc(8 * (size_t)np);
        tsn = (uint8_t *)malloc((size_t)np);
        if (!tsv || !tsn) rc = AURA_ERR_NOMEM;
        outs[t].data = tsv;
        outs[t].nulls = (s->columns[t].column_flags & AURA_COL_NULLABLE) ? tsn : NULL;
    }
    ws->scan = scan;
    ws->scan_len = 0;
    if (rc == AURA_OK)
        rc = decode_block_isa(s, f->str_count, ws, p, len, (int64_t)np, (int64_t)nc, child_before, 0, 0, &all, &want,
                              outs, s->num_groups ? gc : NULL, NULL, 0);
    /* a message without levels (a killed writer may not have marked AURA_BOOK_EMPTY_ROWS in its header yet) */
    for (uint64_t k = 0; rc == AURA_OK && s->num_groups && k < np; k++) {
        int64_t lv = 0;
        for (int g = 0; g < s->num_groups; g++) lv += gc[g][k];
        if (!lv) *empty = 1;
    }
    ws->scan = 0;
    if (rc == AURA_OK) {
        *used = ws->scan_len;
        memset(bi, 0, sizeof *bi);
        bi->len = (uint64_t)ws->scan_len;
        bi->parent_rows = (int64_t)np;
        bi->child_rows = (int64_t)nc;
        bi->crc32 = aura_crc32(p, ws->scan_len, 0);
        bi->min_ts = 0;
        bi->max_ts = 0;
        if (tsv) { /* the stored values compared as int64, over the rows whose time is not null (3.7) */
            int64_t mn = INT64_MAX, mx = INT64_MIN;
            for (uint64_t k = 0; k < np; k++) {
                if (outs[s->ts_column].nulls && tsn[k]) continue;
                if (tsv[k] < mn) mn = tsv[k];
                if (tsv[k] > mx) mx = tsv[k];
            }
            bi->min_ts = mn;
            bi->max_ts = mx;
        }
    }
    free(outs);
    free(tsv);
    free(tsn);
    for (int g = 0; g < AURA_MAX_GROUPS; g++) free(gc[g]);
    return rc;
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
        if (dicts && !dict_off) {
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
        free(ids);
    }
    if (rc != AURA_OK) goto done;
    int empty = 0;
    if (directory) {
        for (int64_t b = 0; b < f->nblocks && rc == AURA_OK; b++) {
            const AuraBlockInfo *src = &f->blocks[b];
            const uint8_t *p = map + src->offset;
            AuraBlockInfo bi;
            int64_t used = 0;
            const int good = aura_crc32(p, src->len, 0) == src->crc32 &&
                             repair_block(f, &ws, p, (int64_t)src->len, 0, w->tot_child, &bi, &used, &empty) == AURA_OK &&
                             bi.parent_rows == src->parent_rows && bi.child_rows == src->child_rows;
            if (good) {
                rc = writer_add_block(w, p, src->len, src);
                R.blocks_kept++; R.rows_kept += src->parent_rows; R.level_rows_kept += src->child_rows;
            } else {
                R.blocks_dropped++; R.rows_dropped += src->parent_rows; R.level_rows_dropped += src->child_rows;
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
            int64_t used = 0;
            if (repair_block(f, &ws, map + at, (int64_t)(end - at), 1, w->tot_child, &bi, &used, &empty) != AURA_OK || used <= 0) break;
            rc = writer_add_block(w, map + at, (uint64_t)used, &bi);
            R.blocks_kept++; R.rows_kept += bi.parent_rows; R.level_rows_kept += bi.child_rows;
            at += (uint64_t)used;
        }
        R.bytes_unread = (int64_t)(end - at);
    }
    /* a book of level updates whose blocks hold a message without levels: its row of the table (7.9) */
    if (empty && f->schema.num_derived && (f->derived[0].role & AURA_ROLE_MASK) == AURA_ROLE_SIDE)
        w->schema.book_flags |= AURA_BOOK_EMPTY_ROWS;
    if (rc == AURA_OK) rc = aura_writer_finish(w);
    if (rc == AURA_OK && !out_path) {
        int64_t n = 0;
        const uint8_t *d = aura_writer_buf_data(w, &n);
        if (!(*out_buf = (uint8_t *)malloc((size_t)(n ? n : 1)))) rc = terr(AURA_ERR_NOMEM, "out of memory");
        else { memcpy(*out_buf, d, (size_t)n); *out_len = n; }
    }
done:
    if (w) aura_writer_close(w);
    ws_free(&ws);
    aura_file_close(f); /* unmaps */
    if (report) *report = R;
    return rc;
}
