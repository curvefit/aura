/* container.c: container reader (AuraFile): parsing and validating the container, opening files and buffers,
   accessors, metadata, string dictionary decoding, and block selection by time.
   May call: util, isa, checksum, lane_decode, schema, and the public read API (aura.h).
   docs/SPEC.md: 3, 8, 10. Included by the unity file csrc/aura.c. */

/* Reusable per-decode scratch across dictionary chunks (eliminates per-chunk malloc/free of sym/csym/lit/lv). */
typedef struct {
    int64_t  *bv;
    int64_t   bv_cap;
    uint8_t  *lit;
    int64_t   lit_cap;
    int64_t  *lv;
    int64_t   lv_cap;
    uint16_t *sym;
    uint16_t *csym;
    int64_t   sym_cap;
} RDictScratch;

static int rdict_scratch_sym(RDictScratch *sc, int64_t n) {
    if (n <= 0) return AURA_OK;
    int64_t need = n + IL_W;
    if (need <= sc->sym_cap) return AURA_OK;
    uint16_t *ns = (uint16_t *)realloc(sc->sym, sizeof(uint16_t) * (size_t)need);
    uint16_t *nc = (uint16_t *)realloc(sc->csym, sizeof(uint16_t) * (size_t)need);
    if (!ns || !nc) {
        if (ns) sc->sym = ns;
        if (nc) sc->csym = nc;
        return AURA_ERR_NOMEM;
    }
    sc->sym = ns;
    sc->csym = nc;
    sc->sym_cap = need;
    return AURA_OK;
}

static void rdict_scratch_free(RDictScratch *sc) {
    free(sc->bv);
    free(sc->lit);
    free(sc->lv);
    free(sc->sym);
    free(sc->csym);
}

/* Decode a located record into flat buffers. count / total / body_len were bounds-checked at open. */
/* A chunk of byte_mode 2 (8.3): its clen bytes written at arena[at ..) from LZ sequences, whose matches reach back
   into the bytes of the record decoded before them (arena[0 .. at + bytes written so far)). Every length, offset and
   literal is checked against what is there before it is used. */
static int rdict_lz(BufR *r, uint8_t *arena, int64_t at, int64_t clen, RDictScratch *sc) {
    const uint64_t nseq = br_uv(r);
    /* a sequence writes at least DICT_LZ_MIN bytes: no more sequences than that allows */
    if (r->err || nseq > (uint64_t)clen / DICT_LZ_MIN) return AURA_ERR_CORRUPT;
    const int64_t ns = (int64_t)nseq, need = 3 * ns + 1;
    if (need > sc->bv_cap) {
        int64_t *nb = (int64_t *)realloc(sc->bv, sizeof(int64_t) * (size_t)need);
        if (!nb) return AURA_ERR_NOMEM;
        sc->bv = nb;
        sc->bv_cap = need;
    }
    if (rdict_scratch_sym(sc, ns + 1) != AURA_OK) return AURA_ERR_NOMEM;
    int64_t *ll = sc->bv, *ml = ll + ns + 1, *of = ml + ns;
    if (dec_lane_int_ex(r, ll, NULL, 0, NULL, 1, ns + 1, NULL, sc->sym, sc->sym_cap, sc->csym, sc->sym_cap, NULL, NULL) < 0 ||
        dec_lane_int_ex(r, ml, NULL, 0, NULL, 1, ns, NULL, sc->sym, sc->sym_cap, sc->csym, sc->sym_cap, NULL, NULL) < 0 ||
        dec_lane_int_ex(r, of, NULL, 0, NULL, 1, ns, NULL, sc->sym, sc->sym_cap, sc->csym, sc->sym_cap, NULL, NULL) < 0)
        return AURA_ERR_CORRUPT;
    int64_t nlit = 0;
    for (int64_t k = 0; k <= ns; k++) {
        if (ll[k] < 0 || ll[k] > clen - nlit) return AURA_ERR_CORRUPT;
        nlit += ll[k];
    }
    if (nlit > sc->lit_cap) {
        uint8_t *nl = (uint8_t *)realloc(sc->lit, (size_t)nlit);
        if (!nl) return AURA_ERR_NOMEM;
        sc->lit = nl;
        sc->lit_cap = nlit;
    }
    if (nlit > sc->lv_cap) {
        int64_t *nlv = (int64_t *)realloc(sc->lv, sizeof(int64_t) * (size_t)nlit);
        if (!nlv) return AURA_ERR_NOMEM;
        sc->lv = nlv;
        sc->lv_cap = nlit;
    }
    if (rdict_scratch_sym(sc, nlit) != AURA_OK) return AURA_ERR_NOMEM;
    uint8_t *lit = sc->lit;
    int64_t *lv = sc->lv;
    if (dec_lane_int_ex(r, lv, NULL, 0, NULL, 1, nlit, NULL, sc->sym, sc->sym_cap, sc->csym, sc->sym_cap, NULL, NULL) < 0)
        return AURA_ERR_CORRUPT;
    {
        uint64_t acc = 0;
        for (int64_t k = 0; k < nlit; k++) {
            uint64_t v = (uint64_t)lv[k];
            acc |= v;
            lit[k] = (uint8_t)v;
        }
        if (acc > 255) return AURA_ERR_CORRUPT;
    }
    int rc = AURA_OK;
    int64_t pos = at, li = 0, rep[3] = {1, 4, 8};
    const int64_t end = at + clen;
    for (int64_t k = 0; rc == AURA_OK && k <= ns; k++) {
        if (ll[k] > end - pos) { rc = AURA_ERR_CORRUPT; break; }
        if (ll[k] > 0) memcpy(arena + pos, lit + li, (size_t)ll[k]);
        pos += ll[k];
        li += ll[k];
        if (k == ns) break;
        /* the offset: codes 0 .. 2 repeat one of the last three, else code - 2 is a new one */
        int64_t o;
        const int64_t c = of[k];
        if (c < 0) { rc = AURA_ERR_CORRUPT; break; }
        if (c < 3) {
            o = rep[c];
            for (int64_t q = c; q > 0; q--) rep[q] = rep[q - 1];
        } else {
            if (c - 2 > pos) { rc = AURA_ERR_CORRUPT; break; }
            o = c - 2;
            rep[2] = rep[1];
            rep[1] = rep[0];
        }
        rep[0] = o;
        const int64_t m = ml[k];
        if (m < 0 || m > end - pos - DICT_LZ_MIN || o < 1 || o > pos) { rc = AURA_ERR_CORRUPT; break; }
        const int64_t mlen = m + DICT_LZ_MIN;
        const uint8_t *src = arena + pos - o;
        uint8_t *dst = arena + pos;
        if (o >= mlen) memcpy(dst, src, (size_t)mlen);
        else for (int64_t q = 0; q < mlen; q++) dst[q] = src[q]; /* overlapping: a run */
        pos += mlen;
    }
    if (rc == AURA_OK && (pos != end || li != nlit)) rc = AURA_ERR_CORRUPT;
    return rc;
}

/* Decoded bytes of a scratch file written between two drops of its mapping from the process's memory */
#define SCRATCH_STEP (INT64_C(64) << 20)

/* beside: the file whose folder takes the bytes of the dictionary in a scratch file, NULL to keep them in memory */
static int rdict_decode(RDict *d, const char *beside) {
    int64_t count = d->count, total = d->total, dropped = 0;
    int64_t *offs = (int64_t *)malloc(sizeof(int64_t) * (size_t)(count + 1));
    uint8_t *arena = NULL;
    int scratch = 0;
    if (beside && aura_os_scratch_map(beside, total, &arena) == AURA_OK) scratch = 1;
    else if (beside && errno != ENOTSUP) {
        free(offs);
        return terr(AURA_ERR_IO, "cannot keep the %lld bytes of a text column in a scratch file beside '%s': %s",
                    (long long)total, beside, strerror(errno));
    } else arena = (uint8_t *)malloc((size_t)(total ? total : 1));
    int64_t *pre = NULL, *len = NULL;
    RDictScratch sc;
    memset(&sc, 0, sizeof sc);
    int rc = AURA_ERR_NOMEM;
    if (!offs || !arena) goto fail;
    if (count > 0) {
        int64_t cmax = count < DICT_CHUNK_MAX ? count : DICT_CHUNK_MAX;
        pre = (int64_t *)malloc(sizeof(int64_t) * (size_t)cmax);
        len = (int64_t *)malloc(sizeof(int64_t) * (size_t)cmax);
        if (!pre || !len || rdict_scratch_sym(&sc, cmax) != AURA_OK) goto fail;
    }
    rc = AURA_ERR_CORRUPT;
    offs[0] = 0;
    BufR r = {d->body, d->body + d->body_len, 0};
    int64_t done = 0, used = 0;
    while (done < count) {
        if (scratch && used - dropped >= SCRATCH_STEP) { aura_os_scratch_drop(arena, total); dropped = used; }
        uint64_t n = br_uv(&r);
        uint8_t mode = br_u8(&r);
        if (r.err || n == 0 || n > DICT_CHUNK_MAX || n > (uint64_t)(count - done) || mode > (d->lz_ok ? 2 : 1)) goto fail;
        if (dec_lane_int_ex(&r, pre, NULL, 0, NULL, 1, (int64_t)n, NULL, sc.sym, sc.sym_cap, sc.csym, sc.sym_cap, NULL, NULL) < 0) goto fail;
        if (dec_lane_int_ex(&r, len, NULL, 0, NULL, 1, (int64_t)n, NULL, sc.sym, sc.sym_cap, sc.csym, sc.sym_cap, NULL, NULL) < 0) goto fail;
        /* Resolve lengths and check them all before touching the arena:
           0 <= len, prefix <= min(previous len, len), the chunk fits in what is left of total_bytes */
        int64_t room = total - used, clen = 0, sb = 0, prev_len = 0;
        for (uint64_t j = 0; j < n; j++) {
            int64_t p = pre[j], dl = len[j];
            if (dl < -prev_len || dl > room) goto fail;
            int64_t el = prev_len + dl;
            if (p < 0 || p > prev_len || p > el || el > room - clen) goto fail;
            len[j] = el;
            clen += el;
            sb += el - p;
            prev_len = el;
        }
        if (mode == 2) { /* LZ sequences over the record's bytes (8.3): no front coding */
            for (uint64_t j = 0; j < n; j++) if (pre[j]) goto fail;
            int lrc = rdict_lz(&r, arena, used, clen, &sc);
            if (lrc != AURA_OK) { rc = lrc; goto fail; }
            int64_t pos = used;
            for (uint64_t j = 0; j < n; j++) { pos += len[j]; offs[done + (int64_t)j + 1] = pos; }
            used = pos;
            done += (int64_t)n;
            continue;
        }
        if (sb > sc.bv_cap) {
            int64_t *nb = (int64_t *)realloc(sc.bv, sizeof(int64_t) * (size_t)sb);
            if (!nb) { rc = AURA_ERR_NOMEM; goto fail; }
            sc.bv = nb;
            sc.bv_cap = sb;
        }
        if (rdict_scratch_sym(&sc, sb) != AURA_OK) { rc = AURA_ERR_NOMEM; goto fail; }
        if (dec_lane_int_ex(&r, sc.bv, NULL, 0, NULL, 1, sb, NULL, sc.sym, sc.sym_cap, sc.csym, sc.sym_cap, NULL, NULL) < 0) goto fail;
        const int64_t *bv = sc.bv;
        int64_t pos = used, k = 0, pl = 0;
        const uint8_t *pv = NULL;
        if (mode == 0) {
            uint64_t acc = 0;
            for (int64_t q = 0; q < sb; q++) acc |= (uint64_t)bv[q];
            if (acc > 255) goto fail;
            for (uint64_t j = 0; j < n; j++) {
                int64_t p = pre[j], el = len[j];
                uint8_t *dst = arena + pos;
                if (p > 0) memcpy(dst, pv, (size_t)p);
                for (int64_t q = p; q < el; q++) dst[q] = (uint8_t)bv[k++];
                pv = dst;
                pos += el;
                offs[done + (int64_t)j + 1] = pos;
            }
        } else {
            for (uint64_t j = 0; j < n; j++) {
                int64_t p = pre[j], el = len[j];
                uint8_t *dst = arena + pos;
                if (p > 0) memcpy(dst, pv, (size_t)p);
                for (int64_t q = p; q < el; q++) {
                    int64_t v = bv[k++];
                    if (q < pl) v += pv[q];
                    if ((uint64_t)v > 255) goto fail;
                    dst[q] = (uint8_t)v;
                }
                pv = dst;
                pl = el;
                pos += el;
                offs[done + (int64_t)j + 1] = pos;
            }
        }
        used = pos;
        done += (int64_t)n;
    }
    if (r.err || r.p != r.end || used != total) goto fail;
    free(pre); free(len); rdict_scratch_free(&sc);
    d->offs  = offs;
    d->bytes = arena;
    d->scratch = (uint8_t)scratch;
    if (scratch) aura_os_scratch_drop(arena, total);
    return AURA_OK;

fail:
    free(offs);
    if (scratch) aura_os_scratch_unmap(arena, total); else free(arena);
    free(pre); free(len); rdict_scratch_free(&sc);
    return rc;
}

static void rdict_free(RDict *d) {
    free(d->offs);
    if (d->scratch) aura_os_scratch_unmap(d->bytes, d->total); else free(d->bytes);
}

/* The fields bw_logical writes (writer.c); ranges are checked by validate_schema */
static int br_logical_type(BufR *hr, AuraLogical *lg) {
    lg->type = br_u8(hr);
    switch (lg->type) {
    case AURA_T_TIMESTAMP: {
        lg->unit = br_u8(hr);
        uint64_t zl = br_uv(hr);
        if (hr->err || zl > AURA_MAX_TZ || hr->end - hr->p < (int64_t)zl) return AURA_ERR_CORRUPT;
        memcpy(lg->tz, hr->p, (size_t)zl);
        lg->tz[zl] = '\0';
        if (memchr(lg->tz, 0, (size_t)zl)) return AURA_ERR_CORRUPT; /* a NUL inside the zone name */
        hr->p += zl;
        break;
    }
    case AURA_T_TIME32: case AURA_T_TIME64: case AURA_T_DURATION: lg->unit = br_u8(hr); break;
    case AURA_T_DECIMAL:
        lg->dec_width = br_u8(hr);
        lg->dec_precision = br_u8(hr);
        if (lg->dec_width & AURA_DEC_PLACES) { /* Format 1.3: a places column (4.7) */
            lg->dec_width &= (uint8_t)~AURA_DEC_PLACES;
            if ((lg->dec_scale = br_u8(hr)) == 0) return AURA_ERR_CORRUPT;
        }
        break;
    case AURA_T_FIXED_BINARY: {
        uint64_t fw = br_uv(hr);
        if (fw > (1u << 24)) return AURA_ERR_CORRUPT;
        lg->fixed_width = (uint32_t)fw;
        break;
    }
    default: break;
    }
    lg->hold = br_u8(hr);
    lg->not_null = (uint8_t)((lg->hold & AURA_HOLD_NOT_NULL) != 0); /* Format 1.1 */
    lg->hold &= (uint8_t)~AURA_HOLD_NOT_NULL;
    if (lg->hold == AURA_HOLD_DICT) { lg->dict_index = br_u8(hr); lg->dict_ordered = br_u8(hr); }
    return hr->err ? AURA_ERR_CORRUPT : AURA_OK;
}

static int br_logical(BufR *hr, AuraColumn *sl) {
    uint64_t pos = br_uv(hr);
    if (hr->err || pos >= 2 * AURA_MAX_COLUMNS) return AURA_ERR_CORRUPT;
    sl->position = (uint32_t)pos;
    if (br_logical_type(hr, &sl->logical) != AURA_OK) return AURA_ERR_CORRUPT;
    sl->text_form = br_u8(hr);
    if (sl->text_form == AURA_TEXT_TEMPLATE) {
        sl->text_arg = br_u8(hr);
        if (hr->err || sl->text_arg < 1 || sl->text_arg > 64 || hr->end - hr->p < (int64_t)sl->text_arg)
            return AURA_ERR_CORRUPT;
        memcpy(sl->text_lit, hr->p, sl->text_arg);
        hr->p += sl->text_arg;
        sl->text_ndig = br_u8(hr);
        if (hr->err || sl->text_ndig < 1 || sl->text_ndig > 18 || hr->end - hr->p < (int64_t)sl->text_ndig)
            return AURA_ERR_CORRUPT;
        memcpy(sl->text_pos, hr->p, sl->text_ndig);
        hr->p += sl->text_ndig;
    } else if (sl->text_form == AURA_TEXT_UUID) {
        sl->text_arg = br_u8(hr);
    }
    /* the remaining ranges (positions in order, inside the width, the form fits the type) by validate_schema */
    return hr->err ? AURA_ERR_CORRUPT : AURA_OK;
}

/* The header fields bw_header writes (writer.c; docs/SPEC.md 3.2, 3.3): block rows, groups, the time column, the
   book type, the profile, the metadata, the column descriptions and a book's derived columns, into s (zeroed, with
   num_columns set). meta NULL (a saved plan): the header must hold no metadata. *derived is allocated here and
   belongs to the caller, also when this fails. */
static int br_header(BufR *hr, AuraSchema *s, AuraDerived **derived, MetaKV *meta, uint32_t *nmeta) {
    const uint32_t ncolumns = s->num_columns;
    memset(s->columns, 0, sizeof(AuraColumn) * (size_t)ncolumns);
    s->ts_column = -1;
    { uint64_t bt = br_uv(hr);
      if (hr->err || bt == 0 || bt > (1u << 24)) return AURA_ERR_CORRUPT;
      s->block_target = (uint32_t)bt; }
    s->num_groups   = br_u8(hr);
    if (hr->err || s->num_groups > AURA_MAX_GROUPS) return AURA_ERR_CORRUPT;
    for (int g = 0; g < s->num_groups; g++) {
        uint64_t gl = br_uv(hr);
        if (hr->err || gl >= AURA_MAX_NAME || hr->end - hr->p < (int64_t)gl) return AURA_ERR_CORRUPT;
        if (gl && memchr(hr->p, 0, (size_t)gl)) return AURA_ERR_CORRUPT; /* a name holds no zero byte */
        memcpy(s->group_names[g], hr->p, (size_t)gl);
        s->group_names[g][gl] = '\0';
        hr->p += gl;
        s->group_dirs[g] = (int8_t)br_u8(hr);
    }
    { uint16_t tsc = br_u16le(hr); s->ts_column = (tsc == AURA_NO_COLUMN) ? -1 : (int32_t)tsc; }
    s->key_mode = br_u8(hr);
    s->profile  = br_u8(hr);
    uint64_t nm     = br_uv(hr);
    if (hr->err || nm > AURA_MAX_META || (nm && !meta)) return AURA_ERR_CORRUPT;
    if (nmeta) *nmeta = (uint32_t)nm;
    for (uint32_t m = 0; m < (uint32_t)nm; m++) {
        uint64_t kl = br_uv(hr);
        if (hr->err || kl > 4096 || hr->end - hr->p < (int64_t)kl) return AURA_ERR_CORRUPT;
        meta[m].key = (char *)malloc((size_t)kl + 1);
        if (!meta[m].key) return AURA_ERR_NOMEM;
        memcpy(meta[m].key, hr->p, (size_t)kl);
        meta[m].key[kl] = '\0';
        hr->p += kl;
        uint64_t vl = br_uv(hr);
        if (hr->err || vl > (1ULL << 26) || hr->end - hr->p < (int64_t)vl) return AURA_ERR_CORRUPT;
        meta[m].len = (uint32_t)vl;
        if (vl) {
            meta[m].val = (uint8_t *)malloc((size_t)vl);
            if (!meta[m].val) return AURA_ERR_NOMEM;
            memcpy(meta[m].val, hr->p, (size_t)vl);
            hr->p += vl;
        }
    }

    for (uint32_t i = 0; i < ncolumns; i++) {
        AuraColumn *sl = &s->columns[i];
        uint64_t nl = br_uv(hr);
        if (hr->err || nl == 0 || nl >= AURA_MAX_NAME || hr->end - hr->p < (int64_t)nl) return AURA_ERR_CORRUPT;
        if (memchr(hr->p, 0, (size_t)nl)) return AURA_ERR_CORRUPT; /* a name holds no zero byte: it is a C string to every caller */
        memcpy(sl->name, hr->p, (size_t)nl);
        sl->name[nl] = '\0';
        hr->p += nl;
        if (br_logical(hr, sl) != AURA_OK) return AURA_ERR_CORRUPT;
        sl->phys_kind  = br_u8(hr);
        sl->axis       = br_u8(hr);
        sl->scale      = br_u8(hr);
        sl->column_flags = br_u8(hr);
        sl->pred_op    = br_u8(hr);
        if (sl->pred_op == AURA_OP_FLOAT_EXPR || sl->pred_op == AURA_OP_FOLLOW) {
            sl->pred_param = br_u8(hr); /* the planned form: FLOAT_EXPR's expression, FOLLOW's form (0 .. 3) */
            if (hr->err || sl->pred_param >= (sl->pred_op == AURA_OP_FLOAT_EXPR ? FEXPR_KERNELS : 4)) return AURA_ERR_CORRUPT;
        }
        sl->ref_a      = br_u16le(hr);
        sl->ref_b      = br_u16le(hr);
        sl->ctx_mode   = br_u8(hr);
        sl->ctx_column   = br_u16le(hr);
        sl->cond_column  = br_u16le(hr);
        sl->role         = br_u8(hr);
        if (hr->err) return AURA_ERR_CORRUPT;
        if (sl->logical.type == AURA_T_DECIMAL) {
            if (sl->logical.dec_scale == 0) sl->logical.dec_scale = sl->scale; /* checked by validate_schema */
            else if (sl->logical.dec_scale <= sl->scale) return AURA_ERR_CORRUPT;
        }
    }
    /* the derived columns of a book (7.9) */
    { uint64_t nd = br_uv(hr);
      if (hr->err || nd > AURA_MAX_COLUMNS) return AURA_ERR_CORRUPT;
      s->num_derived = (uint16_t)nd;
      if (nd && !(*derived = (AuraDerived *)calloc((size_t)nd, sizeof(AuraDerived)))) return AURA_ERR_NOMEM; }
    for (uint32_t k = 0; k < s->num_derived; k++) {
        AuraDerived *e = &(*derived)[k];
        uint64_t nl = br_uv(hr);
        if (hr->err || nl == 0 || nl >= AURA_MAX_NAME || hr->end - hr->p < (int64_t)nl) return AURA_ERR_CORRUPT;
        if (memchr(hr->p, 0, (size_t)nl)) return AURA_ERR_CORRUPT; /* a name holds no zero byte: it is a C string to every caller */
        memcpy(e->name, hr->p, (size_t)nl);
        hr->p += nl;
        uint64_t pos = br_uv(hr);
        if (hr->err || pos >= 2 * AURA_MAX_COLUMNS) return AURA_ERR_CORRUPT;
        e->position = (uint32_t)pos;
        if (br_logical_type(hr, &e->logical) != AURA_OK || e->logical.dec_scale) return AURA_ERR_CORRUPT; /* no places (4.7) */
        e->role = br_u8(hr);
        if ((e->role & AURA_ROLE_MASK) == AURA_ROLE_SIDE) {
            for (int v = 0; v < 2; v++) {
                uint64_t vl = br_uv(hr);
                if (hr->err || vl >= AURA_MAX_NAME || hr->end - hr->p < (int64_t)vl) return AURA_ERR_CORRUPT;
                e->value_len[v] = (uint8_t)vl;
                memcpy(e->value[v], hr->p, (size_t)vl);
                hr->p += vl;
            }
        } else {
            e->column = br_u16le(hr);
            e->group = br_u8(hr);
            uint64_t lv = br_uv(hr);
            if (hr->err || lv >= AURA_MAX_MSG_LEVELS) return AURA_ERR_CORRUPT;
            e->level = (uint32_t)lv;
            e->missing = br_u8(hr);
        }
        if (hr->err) return AURA_ERR_CORRUPT;
    }
    if (s->num_derived) s->book_flags = br_u8(hr);
    if (hr->err || hr->p != hr->end) return AURA_ERR_CORRUPT;
    if (s->profile > AURA_PROFILE_SMALL) return AURA_ERR_CORRUPT;
    if (validate_schema(s) != AURA_OK) return AURA_ERR_CORRUPT;
    if (validate_derived(s, *derived, s->num_derived) != AURA_OK) return AURA_ERR_CORRUPT;
    for (uint32_t i = 0; i < ncolumns; i++) /* a file stores the plan the writer chose, never "choose for me" */
        if (s->columns[i].pred_op == AURA_OP_AUTO || s->columns[i].ctx_mode == AURA_CTX_AUTO)
            return AURA_ERR_CORRUPT;
    return AURA_OK;
}

/* The notes area's own checksum line (3.1.1): its last 16 bytes are "crc32: " + 8 lower-case hex digits + "\n", the
   CRC-32 of the 496 bytes before them */
static int notes_crc_ok(const uint8_t *n) {
    char want[17];
    snprintf(want, sizeof want, "crc32: %08x\n", aura_crc32(n, AURA_NOTES_BYTES - 16, 0));
    return memcmp(n + AURA_NOTES_BYTES - 16, want, 16) == 0;
}

/* The dictionary section [d0, d1) of file f (3.6, 8.2): one record per STR or text-form column, located (bodies are
   decoded and their checksums checked on first use); the section must hold them exactly */
static int dict_section_parse(AuraFile *f, const uint8_t *d0, const uint8_t *d1) {
    const uint32_t ncolumns = f->schema.num_columns;
    BufR dr = {d0, d1, 0};
    for (uint32_t i = 0; i < ncolumns; i++) {
        if (!col_has_dict(&f->schema.columns[i])) continue;
        RDict *d = &f->dicts[i];
        d->lz_ok = f->version >= AURA_VERSION_11;
        const uint8_t *rec = dr.p;
        uint64_t cnt  = br_uv(&dr);
        if (dr.err) return AURA_ERR_CORRUPT;
        if (cnt == 0) continue; /* an empty dictionary is its count alone (8.2): nothing to decode or check */
        uint64_t tot  = br_uv(&dr);
        uint64_t blen = br_uv(&dr);
        if (dr.err || blen > (uint64_t)(dr.end - dr.p)) return AURA_ERR_CORRUPT;
        d->body     = dr.p;
        d->body_len = (int64_t)blen;
        dr.p += blen;
        d->rec      = rec;
        d->rec_len  = dr.p - rec;
        d->rec_crc  = br_u32le(&dr);
        if (dr.err) return AURA_ERR_CORRUPT;
        /* Bounds: ids are int32; every chunk takes >= DICT_MIN_CHUNK bytes and holds <= DICT_CHUNK_MAX entries;
           decoded memory (bytes + 8 B per offset) stays within DICT_SLACK + DICT_RATIO * body_len. */
        uint64_t budget = blen > (UINT64_MAX - DICT_SLACK) / DICT_RATIO ? UINT64_MAX : DICT_SLACK + DICT_RATIO * blen;
        if (cnt > INT32_MAX || cnt > (blen / DICT_MIN_CHUNK) * DICT_CHUNK_MAX ||
            tot > budget || 8 * cnt > budget - tot)
            return AURA_ERR_CORRUPT;
        d->count = (int64_t)cnt;
        d->total = (int64_t)tot;
        f->str_count[i] = (int64_t)cnt;
    }
    if (dr.err || dr.p != dr.end) return AURA_ERR_CORRUPT;
    return AURA_OK;
}

/* Parse container from memory slice */
static int parse_aura_container(AuraFile *f, int verify_crc) {
    if (f->len < 16) return AURA_ERR_CORRUPT;
    const uint8_t *p = f->data;
    if (memcmp(p, "AURA", 4) != 0) return AURA_ERR_CORRUPT;
    /* before the length: a small file of an older version is shorter */
    if (p[4] < AURA_VERSION || p[4] > AURA_VERSION_MAX) return AURA_ERR_VERSION;
    f->version = p[4];
    if (f->len < AURA_MIN_FILE) return AURA_ERR_CORRUPT;
    if (p[5] & ~(AURA_F_CHILD_AXIS | AURA_F_HAS_META))
        return AURA_ERR_VERSION; /* a feature this reader lacks */
    uint16_t ncolumns = rd16le(p + 6);
    uint32_t hlen   = rd32le(p + 8);
    uint32_t hcrc   = rd32le(p + 12);
    if (ncolumns == 0 || ncolumns > AURA_MAX_COLUMNS || (int64_t)AURA_HEADER_OFFSET + (int64_t)hlen + AURA_TRAILER_LEN > f->len)
        return AURA_ERR_CORRUPT;
    const uint8_t *h0 = p + AURA_HEADER_OFFSET; /* the plan text and the header follow the notes area */

    /* the header checksum covers the prefix, the plan text and the header: not the notes area, which has its own
       (an edit of the notes can never make the file invalid) */
    if (verify_crc) {
        uint32_t calc = aura_crc32(p, 12, 0);
        calc = aura_crc32(h0, hlen, calc);
        if (calc != hcrc) return AURA_ERR_CRC;
    }

    /* Trailer: index_offset | dict_offset | num_blocks | footer_crc32 | attach_dir_len | "AIX1".
       Footer = dictionary section [dict_off, idx_off) + block directory [idx_off, attach_dir_off)
              + optional attachment directory [attach_dir_off, foot_end). */
    const uint8_t *tr = p + f->len - AURA_TRAILER_LEN;
    if (memcmp(tr + 28, "AIX1", 4) != 0) return AURA_ERR_CORRUPT;
    uint64_t idx_off  = rd64le(tr);
    uint64_t dict_off = rd64le(tr + 8);
    uint32_t nblocks  = rd32le(tr + 16);
    uint32_t fcrc     = rd32le(tr + 20);
    uint32_t adir_len = rd32le(tr + 24);
    uint64_t data0    = (uint64_t)AURA_HEADER_OFFSET + hlen;
    uint64_t foot_end = (uint64_t)(f->len - AURA_TRAILER_LEN);
    if (dict_off < data0 || dict_off > idx_off || idx_off > foot_end ||
        (uint64_t)adir_len > foot_end - idx_off)
        return AURA_ERR_CORRUPT;
    uint64_t attach_dir_off = foot_end - (uint64_t)adir_len;
    int64_t idx_len = (int64_t)(attach_dir_off - idx_off);
    if (verify_crc && aura_crc32(p + dict_off, (int64_t)(foot_end - dict_off), 0) != fcrc)
        return AURA_ERR_CRC;

    /* The plan text (5.5): for people; skipped, never parsed (the column descriptions below are what a reader runs) */
    BufR hr = {h0, h0 + hlen, 0};
    { uint64_t tl = br_uv(&hr);
      if (hr.err || tl > (uint64_t)(hr.end - hr.p)) return AURA_ERR_CORRUPT;
      f->plan_text = hr.p;
      f->plan_text_len = (int64_t)tl;
      hr.p += tl; }
    /* Parse Schema Header. f came zeroed from file_alloc: aura_schema_init's other fields, without clearing all of
       AuraSchema's columns (sized by the build's limit) again */
    f->schema.num_columns    = ncolumns;
    { int rc = br_header(&hr, &f->schema, &f->derived, f->meta, &f->nmeta);
      if (rc != AURA_OK) return rc; }
    /* a feature of Format 1.1 needs the version byte 12: a file of version 11 that holds one is damaged */
    if (schema_version(&f->schema, f->derived) > f->version) return AURA_ERR_CORRUPT;
    f->deps_mask = (AuraMask *)calloc(ncolumns, sizeof(AuraMask));
    f->str_count = (int64_t *)calloc(ncolumns, sizeof(int64_t));
    f->dicts = (RDict *)calloc(ncolumns, sizeof(RDict));
    if (!f->deps_mask || !f->str_count || !f->dicts) return AURA_ERR_NOMEM;
    compute_deps_masks(&f->schema, f->deps_mask);
    memset(f->key_slot, -1, sizeof f->key_slot);
    f->nkey_cols = 0;
    for (uint32_t i = 0; i < ncolumns; i++)
        if (f->schema.columns[i].column_flags & AURA_COL_KEY_STATS) {
            f->key_slot[i] = (int8_t)f->nkey_cols;
            f->key_cols[f->nkey_cols++] = i;
        }

    /* Locate the dictionary records (one per STR or text-form column, column order); bodies are decoded on
       first use */
    { int rc = dict_section_parse(f, p + dict_off, p + idx_off);
      if (rc != AURA_OK) return rc; }

    /* Parse Block Directory (an entry takes >= 9 bytes, 10 with child rows, plus 1 byte per key_stats column) */
    uint64_t min_entry = (uint64_t)(f->schema.num_groups > 0 ? 10 : 9) + (uint64_t)f->nkey_cols;
    if ((uint64_t)nblocks > (uint64_t)idx_len / min_entry) return AURA_ERR_CORRUPT;
    f->nblocks = nblocks;
    if (nblocks > 0) {
        f->blocks = (AuraBlockInfo *)calloc(nblocks, sizeof(AuraBlockInfo));
        if (!f->blocks) return AURA_ERR_NOMEM;
        if (f->nkey_cols > 0) {
            f->key_stats = (KeyBlkStat *)calloc((size_t)nblocks * f->nkey_cols, sizeof(KeyBlkStat));
            if (!f->key_stats) return AURA_ERR_NOMEM;
        }
    }
    uint64_t kset_cap = 0;
    BufR ir = {p + idx_off, p + idx_off + idx_len, 0};
    uint64_t cur_off = 0, blocks_end = data0;
    int64_t  cur_ts = 0, p_acc = 0, c_acc = 0;
    for (uint32_t b = 0; b < nblocks; b++) {
        AuraBlockInfo *bi = &f->blocks[b];
        cur_off += br_uv(&ir);
        bi->offset      = cur_off;
        bi->len         = br_uv(&ir);
        bi->parent_rows = (int64_t)br_uv(&ir);
        bi->child_rows  = (f->schema.num_groups > 0) ? (int64_t)br_uv(&ir) : 0;
        cur_ts          = wadd(cur_ts, br_sv(&ir));
        bi->min_ts      = cur_ts;
        bi->max_ts      = wadd(cur_ts, (int64_t)br_uv(&ir));
        bi->crc32       = br_u32le(&ir);
        bi->parent_row0 = p_acc;
        bi->child_row0  = c_acc;
        /* Blocks lie in [data0, dict_off); written blocks never exceed block_target parent rows, nor the
           writer's level budget (one message may exceed it on its own, up to AURA_MAX_MSG_LEVELS) */
        int64_t c_cap = 4 * (int64_t)f->schema.block_target > 262144 ? 4 * (int64_t)f->schema.block_target : 262144;
        if (bi->parent_rows <= 1) c_cap = AURA_MAX_MSG_LEVELS;
        if (ir.err || bi->parent_rows < 0 || bi->child_rows < 0 ||
            (uint64_t)bi->parent_rows > f->schema.block_target || bi->child_rows > c_cap ||
            (bi->parent_rows == 0 && bi->child_rows != 0) ||
            bi->parent_rows > INT64_MAX - p_acc || bi->child_rows > INT64_MAX - c_acc ||
            bi->offset < data0 || bi->len > dict_off || bi->offset > dict_off - bi->len)
            return AURA_ERR_CORRUPT;
        for (uint32_t k = 0; k < f->nkey_cols; k++) {
            const uint32_t col = f->key_cols[k];
            const AuraColumn *kc = &f->schema.columns[col];
            KeyBlkStat *ks = &f->key_stats[(size_t)b * f->nkey_cols + k];
            const uint8_t tag = br_u8(&ir);
            if (ir.err) return AURA_ERR_CORRUPT;
            ks->has_null = (uint8_t)(tag & 1u);
            ks->is_range = (uint8_t)((tag >> 1) & 1u);
            const uint8_t cnt = (uint8_t)(tag >> 2);
            if (ks->has_null && !(kc->column_flags & AURA_COL_NULLABLE)) return AURA_ERR_CORRUPT;
            if (ks->is_range && cnt != 0) return AURA_ERR_CORRUPT;
            if (!ks->is_range && cnt > AURA_KEY_SET_MAX) return AURA_ERR_CORRUPT;
            if (bi->parent_rows == 0 && (ks->has_null || ks->is_range || cnt > 0)) return AURA_ERR_CORRUPT;
            if (bi->parent_rows > 0 && !ks->has_null && !ks->is_range && cnt == 0) return AURA_ERR_CORRUPT;
            const int is_str = kc->phys_kind == AURA_KIND_STR;
            const int is_u = col_key_is_unsigned(kc);
            const uint64_t bias = is_u ? 0 : (UINT64_C(1) << 63);
            const uint64_t max_u = is_str ? (f->str_count[col] > 0 ? (uint64_t)f->str_count[col] - 1 : 0) : UINT64_MAX;
            if (ks->is_range) {
                if (is_str && f->str_count[col] == 0) return AURA_ERR_CORRUPT;
                uint64_t lo_raw = is_u ? br_uv(&ir) : (uint64_t)br_sv(&ir);
                uint64_t span = br_uv(&ir);
                if (ir.err) return AURA_ERR_CORRUPT;
                uint64_t lo_u = lo_raw ^ bias;
                if (lo_u > max_u || span > max_u - lo_u) return AURA_ERR_CORRUPT;
                ks->lo = lo_raw;
                ks->hi = (lo_u + span) ^ bias;
            } else if (cnt > 0) {
                if (is_str && f->str_count[col] == 0) return AURA_ERR_CORRUPT;
                if (f->key_set_len + cnt > kset_cap) {
                    uint64_t nc = kset_cap ? kset_cap * 2 : 256;
                    while (nc < f->key_set_len + cnt) nc *= 2;
                    uint64_t *nv = (uint64_t *)realloc(f->key_set_vals, sizeof(uint64_t) * (size_t)nc);
                    if (!nv) return AURA_ERR_NOMEM;
                    f->key_set_vals = nv;
                    kset_cap = nc;
                }
                ks->count = cnt;
                ks->set_off = f->key_set_len;
                uint64_t first_raw = is_u ? br_uv(&ir) : (uint64_t)br_sv(&ir);
                if (ir.err) return AURA_ERR_CORRUPT;
                uint64_t prev_u = first_raw ^ bias;
                if (prev_u > max_u) return AURA_ERR_CORRUPT;
                f->key_set_vals[f->key_set_len++] = first_raw;
                for (uint8_t j = 1; j < cnt; j++) {
                    uint64_t gap = br_uv(&ir);
                    if (ir.err || gap == UINT64_MAX) return AURA_ERR_CORRUPT;
                    uint64_t step = gap + 1;
                    if (step > max_u - prev_u) return AURA_ERR_CORRUPT;
                    prev_u += step;
                    f->key_set_vals[f->key_set_len++] = prev_u ^ bias;
                }
                ks->lo = first_raw;
                ks->hi = prev_u ^ bias;
            }
        }
        if (bi->offset + bi->len > blocks_end) blocks_end = bi->offset + bi->len;
        p_acc += bi->parent_rows;
        c_acc += bi->child_rows;
    }
    if (ir.err || ir.p != ir.end) return AURA_ERR_CORRUPT;
    f->tot_parent = p_acc;
    f->tot_child  = c_acc;

    /* Parse optional attachment directory (docs/SPEC.md 3.8). Unknown codecs are accepted here so normal readers
       skip attachments cleanly; payloads lie in [blocks_end, dict_off), non-overlapping and in order. */
    if (adir_len > 0) {
        BufR ar = {p + attach_dir_off, p + foot_end, 0};
        uint64_t na = br_uv(&ar);
        if (ar.err || na == 0 || na > AURA_MAX_ATTACHMENTS) return AURA_ERR_CORRUPT;
        f->attachments = (AuraAttachmentInfo *)calloc((size_t)na, sizeof(AuraAttachmentInfo));
        if (!f->attachments) return AURA_ERR_NOMEM;
        f->nattachments = (uint32_t)na;
        uint64_t prev_end = blocks_end;
        for (uint32_t k = 0; k < (uint32_t)na; k++) {
            AuraAttachmentInfo *a = &f->attachments[k];
            uint64_t nl = br_uv(&ar);
            if (ar.err || nl == 0 || nl >= AURA_MAX_NAME || ar.end - ar.p < (int64_t)nl) return AURA_ERR_CORRUPT;
            if (memchr(ar.p, 0, (size_t)nl) || utf8_bad(ar.p, (int64_t)nl) >= 0) return AURA_ERR_CORRUPT;
            memcpy(a->name, ar.p, (size_t)nl);
            a->name[nl] = '\0';
            ar.p += nl;
            for (uint32_t j = 0; j < k; j++)
                if (strcmp(f->attachments[j].name, a->name) == 0) return AURA_ERR_CORRUPT;
            a->codec      = br_u8(&ar);
            a->flags      = br_u8(&ar);
            a->offset     = br_uv(&ar);
            a->stored_len = br_uv(&ar);
            a->raw_len    = br_uv(&ar);
            a->crc32      = br_u32le(&ar);
            if (ar.err) return AURA_ERR_CORRUPT;
            if (a->offset < prev_end || a->stored_len > dict_off || a->offset > dict_off - a->stored_len)
                return AURA_ERR_CORRUPT;
            if (a->codec == AURA_ATTACH_RAW && a->stored_len != a->raw_len) return AURA_ERR_CORRUPT;
            if (a->codec == AURA_ATTACH_RANS) {
                if (a->raw_len == 0) {
                    if (a->stored_len != 0) return AURA_ERR_CORRUPT;
                } else {
                    uint64_t budget = a->stored_len > (UINT64_MAX - DICT_SLACK) / DICT_RATIO
                                    ? UINT64_MAX : DICT_SLACK + DICT_RATIO * a->stored_len;
                    if (a->stored_len == 0 || a->raw_len > budget || a->raw_len > (uint64_t)INT64_MAX)
                        return AURA_ERR_CORRUPT;
                }
            }
            prev_end = a->offset + a->stored_len;
        }
        if (ar.err || ar.p != ar.end) return AURA_ERR_CORRUPT;
    }
    return AURA_OK;
}

static AuraFile *file_alloc(void) {
    AuraFile *f = (AuraFile *)malloc(sizeof(AuraFile));
    if (!f) return NULL;
    /* Partial zeroing: skip the 1,024-slot schema.columns array (~230 KiB); br_header zeros [0..ncolumns). */
    memset(f, 0, offsetof(AuraFile, schema) + offsetof(AuraSchema, columns));
    const size_t after = offsetof(AuraFile, schema) + sizeof(AuraSchema);
    memset((uint8_t *)f + after, 0, sizeof(AuraFile) - after);
    if (aura_mutex_init(&f->dict_mu) != 0) { free(f); return NULL; }
    if (aura_cond_init(&f->dict_cv) != 0) { aura_mutex_destroy(&f->dict_mu); free(f); return NULL; }
    memset(f->key_slot, -1, sizeof f->key_slot);
    return f;
}

static int file_open_mem(AuraFile **out, const uint8_t *data, int64_t len, int verify_crc) {
    if (!out || !data || len < 0) return AURA_ERR_ARGS;
    if (isa_check() != AURA_OK) return AURA_ERR_ISA;
    if (len < 16) return AURA_ERR_CORRUPT;
    AuraFile *f = file_alloc();
    if (!f) return AURA_ERR_NOMEM;
    f->data = data;
    f->len  = len;
    int rc = parse_aura_container(f, verify_crc);
    if (rc != AURA_OK) { aura_file_close(f); return rc; }
    *out = f;
    return AURA_OK;
}

static int file_open_path(AuraFile **out, const char *path, int verify_crc) {
    if (!out || !path) return AURA_ERR_ARGS;
    if (isa_check() != AURA_OK) return AURA_ERR_ISA;
    const uint8_t *map = NULL;
    int64_t len = 0;
    int rc = aura_os_mmap_ro(path, &map, &len);
    if (rc != AURA_OK) return rc;

    AuraFile *f = file_alloc();
    if (!f) { aura_os_munmap_ro(map, len); return AURA_ERR_NOMEM; }
    f->data    = map;
    f->len     = len;
    f->is_mmap = 1;
    rc = parse_aura_container(f, verify_crc);
    if (rc != AURA_OK) { aura_file_close(f); return rc; }
    *out = f;
    return AURA_OK;
}

/* Why the core refused to open a file (aura_last_error): head = its first bytes (len of them), tail = its last 4 */
static int open_failure(int rc, const uint8_t *head, int64_t len, const uint8_t *tail, const char *what,
                        const char *hint) {
    if (rc == AURA_ERR_ISA)
        return terr(rc, "cannot read %s: AURA_ISA names an instruction set this CPU or build does not have (it has: "
                        "%s)", what, aura_isa_list());
    if (rc == AURA_ERR_NOMEM) return terr(rc, "cannot read %s: out of memory", what);
    if (rc == AURA_ERR_CORRUPT && len >= 4 && len < AURA_MIN_FILE && memcmp(head, "AURA", 4) == 0)
        return terr(rc, "cannot read %s: it is truncated (%lld bytes; an Aura file has at least %d: the 16-byte prefix, "
                        "the %d-byte notes area and the %d-byte trailer)", what, (long long)len, AURA_MIN_FILE,
                        AURA_NOTES_BYTES, AURA_TRAILER_LEN);
    if (len < 16 || memcmp(head, "AURA", 4) != 0)
        return terr(AURA_ERR_CORRUPT, len ? "%s is not an Aura file (it does not start with the bytes 'AURA')%s"
                                          : "%s is empty, not an Aura file%s", what, hint);
    if (rc == AURA_ERR_VERSION) {
        int v = head[4];
        if (v < AURA_VERSION || v > AURA_VERSION_MAX)
            return terr(rc, "cannot read %s: it is Aura format version %d, this release reads versions %d to %d (formats "
                        "%s to %s).%s", what, v, AURA_VERSION, AURA_VERSION_MAX, AURA_FORMAT_STR, AURA_FORMAT_MAX_STR,
                        v < AURA_VERSION
                        ? " Files of a pre-1.0 format version cannot be read by this release: write the data again "
                          "from its source (re-encode)."
                        : " It was written by a newer release of Aura: read it with that release or a later one.");
        return terr(rc, "cannot read %s: it uses a format feature this release does not know (prefix flags 0x%02x); "
                        "it was written by a newer release of Aura, read it with that release or a later one",
                    what, head[5]);
    }
    if (rc == AURA_ERR_CORRUPT) {
        if (memcmp(tail, "AIX1", 4) != 0)
            return terr(rc, "cannot read %s: it is truncated or its end is damaged (no 'AIX1' trailer)", what);
        return terr(rc, "cannot read %s: it is damaged (its header, block directory or dictionaries do not check out)",
                    what);
    }
    if (rc == AURA_ERR_CRC) return terr(rc, "cannot read %s: checksum mismatch, the file is damaged", what);
    return terr(rc, "cannot read %s: %s", what, aura_strerror(rc));
}

int aura_file_open_mem(AuraFile **out, const uint8_t *data, int64_t len, int verify_crc) {
    int rc = file_open_mem(out, data, len, verify_crc);
    if (rc == AURA_OK || !out || !data || len < 0) return rc;
    static const uint8_t none[4] = {0};
    return open_failure(rc, data, len, len >= 4 ? data + len - 4 : none, "the buffer", "");
}

int aura_file_open_path(AuraFile **out, const char *path, int verify_crc) {
    int rc = file_open_path(out, path, verify_crc);
    if (rc == AURA_OK || !out || !path) return rc;
    char what[600];
    snprintf(what, sizeof what, "'%.580s'", path);
    if (rc == AURA_ERR_IO) {
        int e = errno;
        if (e == ENOTSUP)
            return terr(rc, "%s is not a regular file (a FIFO, device or socket), not an Aura file", what);
        return terr(rc, e == ENOENT ? "no such file: %s" : e == EISDIR ? "%s is a directory, not an Aura file"
                                                                       : "cannot read %s: %s", what, strerror(e));
    }
    uint8_t head[16] = {0}, tail[4] = {0};
    int64_t len = 0;
    FILE *fp = aura_os_fopen_rb(path);
    if (fp) {
        len = (int64_t)fread(head, 1, sizeof head, fp);
        if (len >= 4 && aura_os_fseek64(fp, -4, SEEK_END) == 0 && fread(tail, 1, 4, fp) != 4) memset(tail, 0, 4);
        if (len == 16 && aura_os_fseek64(fp, 0, SEEK_END) == 0) len = aura_os_ftell64(fp);
        fclose(fp);
    }
    /* a table file of another format: say how to bring it in */
    static const char *const ext[] = {".csv", ".csv.gz", ".parquet", ".pq", ".arrow", ".feather", ".json"};
    const char *hint = "";
    size_t pl = strlen(path);
    for (size_t k = 0; k < sizeof ext / sizeof ext[0]; k++) {
        size_t el = strlen(ext[k]);
        if (pl >= el && !aura_strncasecmp(path + pl - el, ext[k], el))
            hint = " - load it with pandas/pyarrow/polars and store it with aura.write(path, table)";
    }
    return open_failure(rc, head, len, tail, what, hint);
}

void aura_file_close(AuraFile *f) {
    if (!f) return;
    if (f->is_mmap && f->data) aura_os_munmap_ro(f->data, f->len);
    free(f->blocks);
    for (uint32_t m = 0; m < f->nmeta; m++) { free(f->meta[m].key); free(f->meta[m].val); }
    for (uint32_t i = 0; f->dicts && i < f->schema.num_columns; i++) { rdict_free(&f->dicts[i]); }
    free(f->spill_beside);
    free(f->dicts);
    free(f->str_count);
    free(f->deps_mask);
    free(f->derived);
    free(f->attachments);
    free(f->key_stats);
    free(f->key_set_vals);
    aura_cond_destroy(&f->dict_cv);
    aura_mutex_destroy(&f->dict_mu);
    free(f);
}

const AuraSchema    *aura_file_schema(const AuraFile *f) { return f ? &f->schema : NULL; }
const AuraDerived   *aura_file_derived(const AuraFile *f, uint32_t k) {
    return f && k < f->schema.num_derived ? &f->derived[k] : NULL;
}
int64_t              aura_file_num_blocks(const AuraFile *f) { return f ? f->nblocks : 0; }
int64_t              aura_file_parent_rows(const AuraFile *f) { return f ? f->tot_parent : 0; }
int64_t              aura_file_child_rows(const AuraFile *f) { return f ? f->tot_child : 0; }
const AuraBlockInfo *aura_file_block_info(const AuraFile *f, int64_t b) {
    return (f && b >= 0 && b < f->nblocks) ? &f->blocks[b] : NULL;
}

void aura_file_deps_mask(const AuraFile *f, const AuraMask *want_mask, AuraMask *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!f || !want_mask) return;
    for (uint32_t i = 0; i < f->schema.num_columns; i++)
        if (mask_has(want_mask, i)) mask_or(out, &f->deps_mask[i]);
}

uint32_t aura_file_str_count(const AuraFile *f, uint32_t column_idx) {
    return (f && column_idx < f->schema.num_columns) ? (uint32_t)f->dicts[column_idx].count : 0;
}

int aura_file_spill(AuraFile *f, const char *beside) {
    if (!f || !beside) return AURA_ERR_ARGS;
    const size_t n = strlen(beside) + 1;
    char *p = (char *)malloc(n);
    if (!p) return AURA_ERR_NOMEM;
    memcpy(p, beside, n);
    free(f->spill_beside);
    f->spill_beside = p;
    f->spill_over = text_memory();
    return AURA_OK;
}

/* Decode a dictionary once; concurrent readers of different columns decode in parallel outside dict_mu, while
   concurrent readers of the same column wait on dict_cv until the first finishes.
   The AuraFile is logically const: only this lazily filled cache is written. */
static int file_dict_load(const AuraFile *cf, uint32_t column_idx) {
    AuraFile *f = (AuraFile *)cf;
    RDict *d = &f->dicts[column_idx];
    int st = __atomic_load_n(&d->state, __ATOMIC_ACQUIRE);
    if (st == 1 || st < 0) return st > 0 ? AURA_OK : st;
    aura_mutex_lock(&f->dict_mu);
    for (;;) {
        st = __atomic_load_n(&d->state, __ATOMIC_RELAXED);
        if (st == 1 || st < 0) {
            aura_mutex_unlock(&f->dict_mu);
            return st > 0 ? AURA_OK : st;
        }
        if (st == 0) {
            __atomic_store_n(&d->state, 2, __ATOMIC_RELAXED);
            break;
        }
        aura_cond_wait(&f->dict_cv, &f->dict_mu);
    }
    const char *beside = (f->spill_beside && d->total > f->spill_over) ? f->spill_beside : NULL;
    aura_mutex_unlock(&f->dict_mu);

    /* Per SPEC 2.4 & 8.4, rec_crc32 is always checked when a non-empty dictionary record is decoded. */
    int rc = (d->rec && aura_crc32(d->rec, d->rec_len, 0) != d->rec_crc) ? AURA_ERR_CRC : rdict_decode(d, beside);
    st = (rc == AURA_OK) ? 1 : rc;

    aura_mutex_lock(&f->dict_mu);
    __atomic_store_n(&d->state, st, __ATOMIC_RELEASE);
    aura_cond_broadcast(&f->dict_cv);
    aura_mutex_unlock(&f->dict_mu);
    return st > 0 ? AURA_OK : st;
}

int aura_file_str_dict(const AuraFile *f, uint32_t column_idx, int64_t *out_count,
                       const int64_t **out_offsets, const uint8_t **out_bytes) {
    if (!f || column_idx >= f->schema.num_columns || !col_has_dict(&f->schema.columns[column_idx]) ||
        !out_count || !out_offsets || !out_bytes)
        return AURA_ERR_ARGS;
    int rc = file_dict_load(f, column_idx);
    if (rc != AURA_OK) return rc;
    const RDict *d = &f->dicts[column_idx];
    *out_count   = d->count;
    *out_offsets = d->offs;
    *out_bytes   = d->bytes;
    return AURA_OK;
}

uint32_t       aura_file_meta_count(const AuraFile *f) { return f ? f->nmeta : 0; }
const char    *aura_file_meta_key(const AuraFile *f, uint32_t idx) { return (f && idx < f->nmeta) ? f->meta[idx].key : NULL; }
const uint8_t *aura_file_meta_val(const AuraFile *f, uint32_t idx, uint32_t *out_len) {
    if (!f || idx >= f->nmeta) return NULL;
    if (out_len) *out_len = f->meta[idx].len;
    return f->meta[idx].val;
}

/* Key of a stored time value that compares as the value does in `order` (AURA_ORDER_*): +0.0 and -0.0 get
   the same key, NaNs sort beyond the infinities. Returns 0 for a value that is not a bit pattern of the
   order (a float32 / float16 order holds 0 .. 2^32 - 1 / 2^16 - 1). */
static int ts_key(int order, int64_t v, int64_t *key) {
    if (order == AURA_ORDER_UINT64) { *key = (int64_t)((uint64_t)v ^ (1ULL << 63)); return 1; }
    if (order == AURA_ORDER_F64) { *key = v < 0 ? -(v & INT64_MAX) : v; return 1; }
    if (order == AURA_ORDER_F32 || order == AURA_ORDER_F16) {
        int64_t sign = (order == AURA_ORDER_F32) ? (1LL << 31) : (1LL << 15);
        if (v < 0 || v >= 2 * sign) return 0;
        *key = v >= sign ? -(v - sign) : v;
        return 1;
    }
    *key = v;
    return 1;
}

/* The stored value of a key of ts_key (+0.0 for the key of both zeros) */
static int64_t ts_unkey(int order, int64_t key) {
    if (order == AURA_ORDER_UINT64) return (int64_t)((uint64_t)key ^ (1ULL << 63));
    if (order == AURA_ORDER_F64) return key < 0 ? (int64_t)((uint64_t)-key | (1ULL << 63)) : key;
    if (order == AURA_ORDER_F32) return key < 0 ? -key + (1LL << 31) : key;
    if (order == AURA_ORDER_F16) return key < 0 ? -key + (1LL << 15) : key;
    return key;
}

/* A NaN of a float order (magnitude bits above the infinity's) */
static int ts_is_nan(int order, int64_t v) {
    if (order == AURA_ORDER_F64) return (uint64_t)(v & INT64_MAX) > 0x7FF0000000000000ULL;
    if (order == AURA_ORDER_F32) return (v & 0x7FFFFFFF) > 0x7F800000;
    if (order == AURA_ORDER_F16) return (v & 0x7FFF) > 0x7C00;
    return 0;
}

/* Keys [*lo, *hi] that hold every non-NaN time of a block whose stored times lie in [mn, mx] as int64
   (the block directory; mn <= mx). Where the int64 order and `order` disagree (values of both signs of a
   float, both halves of uint64) or an end is a NaN, that end is open: the result has bit 0 set when *lo
   may lie far below the block's smallest key, bit 1 when *hi may lie far above its largest. */
static int ts_key_range(int order, int64_t mn, int64_t mx, int64_t *lo, int64_t *hi) {
    int64_t a, b;
    *lo = INT64_MIN;
    *hi = INT64_MAX;
    if (!ts_key(order, mn, &a) || !ts_key(order, mx, &b)) return 3; /* not bit patterns of the order */
    int64_t sign = order == AURA_ORDER_F32 ? (1LL << 31) : order == AURA_ORDER_F16 ? (1LL << 15)
                 : order == AURA_ORDER_F64 ? 0 : -1;
    if (order == AURA_ORDER_UINT64 && mn < 0 && mx >= 0) return 3;
    if (sign >= 0 && mn < sign && mx >= sign) {
        /* both signs: the positive part ends at the largest int64 (F64), the negative part at it (F32/F16) */
        if (sign == 0) { *hi = b; return ts_is_nan(order, mx) ? 3 : 1; }
        *lo = b;
        return ts_is_nan(order, mx) ? 3 : 2;
    }
    int neg = (sign == 0 && mx < 0) || (sign > 0 && mn >= sign);
    int64_t vlo = neg ? mx : mn, vhi = neg ? mn : mx;
    int open = 0;
    if (ts_is_nan(order, vlo)) open |= 1; else *lo = neg ? b : a;
    if (ts_is_nan(order, vhi)) open |= 2; else *hi = neg ? a : b;
    return open;
}

/* Keys of block b's times: from the directory, and from the decoded time column for the open ends of
   ts_key_range that `need` asks for (bit 0: the low end, bit 1: the high end). Null and NaN times are left
   out. 1 with [*lo, *hi], 0 when the block holds no such time, < 0 when it does not decode. */
static int ts_block_keys(const AuraFile *f, int order, int64_t b, int need, int64_t *lo, int64_t *hi) {
    const AuraBlockInfo *bi = &f->blocks[b];
    if (bi->parent_rows <= 0 || bi->min_ts > bi->max_ts) return 0; /* min > max: no time in the block */
    if (!(ts_key_range(order, bi->min_ts, bi->max_ts, lo, hi) & need)) return 1;
    int ts = f->schema.ts_column;
    int64_t n = bi->parent_rows;
    int64_t *v = (int64_t *)malloc(sizeof(int64_t) * (size_t)n);
    uint8_t *nl = (uint8_t *)malloc((size_t)n);
    AuraColOut *outs = (AuraColOut *)calloc(AURA_MAX_COLUMNS, sizeof(AuraColOut));
    int rc = AURA_ERR_NOMEM, got = 0;
    if (v && nl && outs) {
        AuraMask m = {{0}};
        mask_set(&m, (uint32_t)ts);
        outs[ts].data = v;   /* as stored: ticks, or the bits of a raw double */
        outs[ts].nulls = nl;
        rc = aura_file_read_blocks(f, b, b + 1, &m, outs, NULL, 1, 1);
    }
    for (int64_t i = 0; rc == AURA_OK && i < n; i++) {
        int64_t k;
        if (nl[i] || ts_is_nan(order, v[i]) || !ts_key(order, v[i], &k)) continue;
        if (!got || k < *lo) *lo = k;
        if (!got || k > *hi) *hi = k;
        got = 1;
    }
    free(v);
    free(nl);
    free(outs);
    return rc != AURA_OK ? rc : got;
}

static int ts_resolve_order(const AuraFile *f, int order) {
    if (order != AURA_ORDER_AUTO) return order;
    const AuraColumn *ts = f->schema.ts_column >= 0 ? &f->schema.columns[f->schema.ts_column] : NULL;
    /* the order follows from the column's type and kind (docs/SPEC.md 1.3) */
    if (ts && ts->logical.type == AURA_T_UINT64) return AURA_ORDER_UINT64;
    if (ts && ts->logical.type == AURA_T_FLOAT16) return AURA_ORDER_F16;
    if (ts && ts->phys_kind == AURA_KIND_FLOAT64 && ts->scale == 255) return AURA_ORDER_F64;
    if (ts && ts->phys_kind == AURA_KIND_INT64 && (ts->column_flags & AURA_COL_F32)) return AURA_ORDER_F32;
    return AURA_ORDER_INT64;
}

/* ---- Optional named attachments (docs/SPEC.md 3.8) --------------------------------------------------------- */

uint32_t aura_file_num_attachments(const AuraFile *f) {
    return f ? f->nattachments : 0;
}

int aura_file_attachment_info(const AuraFile *f, uint32_t idx, AuraAttachmentInfo *out) {
    if (!f || !out || idx >= f->nattachments) return AURA_ERR_ARGS;
    *out = f->attachments[idx];
    return AURA_OK;
}

static const AuraAttachmentInfo *find_attachment_ptr(const AuraFile *f, const char *name) {
    if (!f || !name) return NULL;
    for (uint32_t k = 0; k < f->nattachments; k++)
        if (strcmp(f->attachments[k].name, name) == 0) return &f->attachments[k];
    return NULL;
}

int aura_file_find_attachment(const AuraFile *f, const char *name, AuraAttachmentInfo *out) {
    if (!f || !name || !out) return AURA_ERR_ARGS;
    const AuraAttachmentInfo *a = find_attachment_ptr(f, name);
    if (!a) return AURA_ERR_NOT_FOUND;
    *out = *a;
    return AURA_OK;
}

int aura_file_attachment_stored(const AuraFile *f, const char *name, int verify_crc,
                                const uint8_t **out_data, int64_t *out_len) {
    if (!f || !name || !out_data || !out_len) return AURA_ERR_ARGS;
    const AuraAttachmentInfo *a = find_attachment_ptr(f, name);
    if (!a) return AURA_ERR_NOT_FOUND;
    const uint8_t *ptr = f->data + a->offset;
    int64_t len = (int64_t)a->stored_len;
    if (verify_crc && aura_crc32(ptr, len, 0) != a->crc32)
        return terr(AURA_ERR_CRC, "attachment '%s': CRC-32 mismatch", a->name);
    *out_data = ptr;
    *out_len = len;
    return AURA_OK;
}

static int attach_decode_rans(const uint8_t *stored, int64_t stored_len, int64_t raw_len, uint8_t **out_data) {
    if (raw_len == 0) {
        if (stored_len != 0) return AURA_ERR_CORRUPT;
        uint8_t *empty = (uint8_t *)malloc(1);
        if (!empty) return AURA_ERR_NOMEM;
        *out_data = empty;
        return AURA_OK;
    }
    int64_t cmax = raw_len < ATTACH_CHUNK_MAX ? raw_len : ATTACH_CHUNK_MAX;
    uint8_t *out = (uint8_t *)malloc((size_t)raw_len);
    int64_t *vals = (int64_t *)malloc(sizeof(int64_t) * (size_t)cmax);
    if (!out || !vals) { free(out); free(vals); return AURA_ERR_NOMEM; }
    BufR r = {stored, stored + stored_len, 0};
    int64_t done = 0;
    while (done < raw_len) {
        uint64_t n = br_uv(&r);
        if (r.err || n == 0 || n > ATTACH_CHUNK_MAX || n > (uint64_t)(raw_len - done)) goto corrupt;
        if (dec_lane_int(&r, vals, NULL, 0, NULL, 1, (int64_t)n, NULL) < 0) goto corrupt;
        for (uint64_t i = 0; i < n; i++) {
            if ((uint64_t)vals[i] > 255) goto corrupt;
            out[done + (int64_t)i] = (uint8_t)vals[i];
        }
        done += (int64_t)n;
    }
    if (r.err || r.p != r.end || done != raw_len) goto corrupt;
    free(vals);
    *out_data = out;
    return AURA_OK;
corrupt:
    free(out);
    free(vals);
    return AURA_ERR_CORRUPT;
}

int aura_file_read_attachment(const AuraFile *f, const char *name, int verify_crc,
                              uint8_t **out_data, int64_t *out_len) {
    if (!f || !name || !out_data || !out_len) return AURA_ERR_ARGS;
    *out_data = NULL;
    *out_len = 0;
    const AuraAttachmentInfo *a = find_attachment_ptr(f, name);
    if (!a) return AURA_ERR_NOT_FOUND;
    const uint8_t *stored = f->data + a->offset;
    int64_t slen = (int64_t)a->stored_len;
    if (verify_crc && aura_crc32(stored, slen, 0) != a->crc32)
        return terr(AURA_ERR_CRC, "attachment '%s': CRC-32 mismatch", a->name);
    if (a->codec == AURA_ATTACH_RAW) {
        uint8_t *buf = (uint8_t *)malloc((size_t)(a->raw_len ? a->raw_len : 1));
        if (!buf) return AURA_ERR_NOMEM;
        if (a->raw_len) memcpy(buf, stored, (size_t)a->raw_len);
        *out_data = buf;
        *out_len = (int64_t)a->raw_len;
        return AURA_OK;
    }
    if (a->codec == AURA_ATTACH_RANS) {
        int rc = attach_decode_rans(stored, slen, (int64_t)a->raw_len, out_data);
        if (rc != AURA_OK)
            return terr(rc, "attachment '%s': cannot decode rANS payload", a->name);
        *out_len = (int64_t)a->raw_len;
        return AURA_OK;
    }
    return terr(AURA_ERR_VERSION, "attachment '%s': unknown codec %u", a->name, (unsigned)a->codec);
}
