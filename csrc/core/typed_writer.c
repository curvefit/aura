/* typed_writer.c: the typed writer (aura_writer_open, aura_writer_write; aura_writer_finish and
   aura_writer_close of writer.c end it) and aura_last_error. A binding passes column names, a logical type per
   column and Arrow-layout buffers; everything about how a column is stored is decided here, from the first
   block_rows rows (the representation step: physical kind, decimal scale, exceptions, nulls, text stored as
   numbers, the time column, the column order), and every batch is converted to the lanes of the container
   writer of writer.c.
   May call: everything before it (util, schema, planner, writer).
   docs/SPEC.md: 1.1-1.3, 1.5, 1.6, 3.3, 3.4. Included by the unity file csrc/aura.c. */

/* ---- Error text ------------------------------------------------------------------------------------- */
static _Thread_local char g_last_error[1024];

const char *aura_last_error(void) { return g_last_error; }

/* the message may quote the one before it (terr(rc, "cannot join '%s': %s", path, g_last_error)): it is formatted
   apart and then copied, since vsnprintf into the buffer it reads from is undefined (on aarch64 glibc the prefix
   came out repeated and the reason was cut off) */
static int terr(int rc, const char *fmt, ...) {
    char msg[sizeof(g_last_error)];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    memcpy(g_last_error, msg, sizeof(msg));
    return rc;
}

/* ---- Logical types ------------------------------------------------------------------------------------ */
static const char *const LT_NAMES[AURA_T_COUNT] = {
    "null", "bool", "int8", "int16", "int32", "int64", "uint8", "uint16", "uint32", "uint64",
    "float16", "float32", "float64", "decimal", "timestamp", "date32", "date64", "time32", "time64",
    "duration", "string", "binary", "fixed_binary", "uuid"};

/* Bytes per value of a fixed-width type as the caller holds it (BOOL: staged as 1 byte); 0 for text and NULL */
static uint32_t lt_width(const AuraLogical *t) {
    switch (t->type) {
    case AURA_T_BOOL: case AURA_T_INT8: case AURA_T_UINT8: return 1;
    case AURA_T_INT16: case AURA_T_UINT16: case AURA_T_FLOAT16: return 2;
    case AURA_T_INT32: case AURA_T_UINT32: case AURA_T_FLOAT32: case AURA_T_DATE32: case AURA_T_TIME32: return 4;
    case AURA_T_INT64: case AURA_T_UINT64: case AURA_T_FLOAT64: case AURA_T_TIMESTAMP: case AURA_T_DATE64:
    case AURA_T_TIME64: case AURA_T_DURATION: return 8;
    case AURA_T_DECIMAL: return t->dec_width;
    case AURA_T_FIXED_BINARY: return t->fixed_width;
    case AURA_T_UUID: return 16;
    default: return 0;
    }
}
static int lt_offsets(uint8_t t) { return t == AURA_T_STRING || t == AURA_T_BINARY; }
static int lt_signed_int(uint8_t t) { return t >= AURA_T_INT8 && t <= AURA_T_INT64; }
static int lt_int(uint8_t t) { return t >= AURA_T_INT8 && t <= AURA_T_UINT64; }

/* A logical type given by a caller (docs/SPEC.md 3.3 ranges); 0 or the reason */
static const char *lt_check(const AuraLogical *t) {
    if (t->type >= AURA_T_COUNT) return "unknown logical type";
    if (t->hold > AURA_HOLD_DICT) return "unknown holding hint";
    if (t->hold == AURA_HOLD_DICT) {
        if (!lt_int(t->dict_index) || t->dict_ordered > 1) return "dictionary index type must be an integer type";
    } else if (t->dict_index || t->dict_ordered) {
        return "dictionary index type set without the dictionary holding hint";
    }
    if ((t->hold == AURA_HOLD_LARGE || t->hold == AURA_HOLD_VIEW) && !lt_offsets(t->type))
        return "the large and view holding hints are for strings and binary only";
    int has_unit = t->type == AURA_T_TIMESTAMP || t->type == AURA_T_TIME32 || t->type == AURA_T_TIME64 ||
                   t->type == AURA_T_DURATION;
    if (!has_unit && t->unit) return "a unit on a type without one";
    if ((t->type == AURA_T_TIMESTAMP || t->type == AURA_T_DURATION) && t->unit > AURA_UNIT_NS) return "unknown unit";
    if (t->type == AURA_T_TIME32 && t->unit > AURA_UNIT_MS) return "time32 takes the unit s or ms";
    if (t->type == AURA_T_TIME64 && t->unit != AURA_UNIT_US && t->unit != AURA_UNIT_NS) return "time64 takes the unit us or ns";
    if (!memchr(t->tz, 0, sizeof(t->tz))) return "time zone name longer than 63 bytes";
    if (t->type != AURA_T_TIMESTAMP && t->tz[0]) return "a time zone on a type other than timestamp";
    if (t->type == AURA_T_DECIMAL) {
        if (t->dec_width != 4 && t->dec_width != 8 && t->dec_width != 16 && t->dec_width != 32)
            return "decimal width must be 4, 8, 16 or 32 bytes";
        if (t->dec_precision < 1 || t->dec_precision > 76) return "decimal precision must be 1 .. 76";
        if (t->dec_scale > 76) return "decimal scale must be 0 .. 76";
    } else if (t->dec_width || t->dec_precision || t->dec_scale) {
        return "decimal parameters on a type other than decimal";
    }
    if (t->type == AURA_T_FIXED_BINARY ? (t->fixed_width < 1 || t->fixed_width > (1u << 24)) : t->fixed_width != 0)
        return "fixed width must be 1 .. 2^24 bytes, and only for fixed_binary";
    return NULL;
}

/* ---- Reading caller buffers ---------------------------------------------------------------------------- */
static inline int in_null(const AuraArrayIn *a, int64_t j) {
    if (!a->validity) return 0;
    if (a->flags & AURA_IN_NULL_BYTES) return a->validity[j] != 0;
    return !((a->validity[j >> 3] >> (j & 7)) & 1);
}
static inline int in_bool(const AuraArrayIn *a, int64_t j) {
    const uint8_t *v = (const uint8_t *)a->values;
    if (a->flags & AURA_IN_BOOL_BYTES) return v[j] != 0;
    return (v[j >> 3] >> (j & 7)) & 1;
}
/* An integer-like value of width 1, 2, 4 or 8 bytes, sign- or zero-extended */
static inline int64_t in_int(const void *values, int64_t j, uint32_t w, int sgn) {
    const uint8_t *p = (const uint8_t *)values + (size_t)j * w;
    switch (w) {
    case 1: return sgn ? (int64_t)(int8_t)p[0] : (int64_t)p[0];
    case 2: { uint16_t v; memcpy(&v, p, 2); return sgn ? (int64_t)(int16_t)v : (int64_t)v; }
    case 4: { uint32_t v; memcpy(&v, p, 4); return sgn ? (int64_t)(int32_t)v : (int64_t)v; }
    default: { int64_t v; memcpy(&v, p, 8); return v; }
    }
}
static inline int64_t in_off(const void *offs, int wide, int64_t j) {
    if (wide) { int64_t v; memcpy(&v, (const uint8_t *)offs + 8 * (size_t)j, 8); return v; }
    int32_t v;
    memcpy(&v, (const uint8_t *)offs + 4 * (size_t)j, 4);
    return v;
}
/* Row j of a text column: offsets + bytes, dictionary, or fixed width */
static inline void in_text(const AuraArrayIn *a, const AuraLogical *t, int64_t j, const uint8_t **p, int64_t *len) {
    int wide = (a->flags & AURA_IN_OFFSETS64) != 0;
    if (t->type == AURA_T_FIXED_BINARY) {
        *p = (const uint8_t *)a->values + (size_t)j * t->fixed_width;
        *len = t->fixed_width;
    } else if (a->flags & AURA_IN_DICT) {
        int32_t k;
        memcpy(&k, (const uint8_t *)a->values + 4 * (size_t)j, 4);
        int64_t o0 = in_off(a->dict_offsets, wide, k), o1 = in_off(a->dict_offsets, wide, (int64_t)k + 1);
        *p = a->dict_bytes + o0;
        *len = o1 - o0;
    } else {
        int64_t o0 = in_off(a->offsets, wide, j), o1 = in_off(a->offsets, wide, j + 1);
        *p = (const uint8_t *)a->values + o0;
        *len = o1 - o0;
    }
}
/* Decimal row j: low and high 64-bit words; 0 when a 32-byte value does not fit 128 bits */
static inline int in_dec(const void *values, int64_t j, uint32_t w, int64_t *lo, int64_t *hi) {
    const uint8_t *p = (const uint8_t *)values + (size_t)j * w;
    if (w <= 8) { *lo = in_int(p, 0, w, 1); *hi = *lo >> 63; return 1; }
    memcpy(lo, p, 8);
    memcpy(hi, p + 8, 8);
    if (w == 32) {
        int64_t a, b;
        memcpy(&a, p + 16, 8);
        memcpy(&b, p + 24, 8);
        if (a != (*hi >> 63) || b != (*hi >> 63)) return 0;
    }
    return 1;
}

/* Every byte of s[0 .. n) is below 0x80 */
static int ascii_only(const uint8_t *s, int64_t n) {
    uint64_t acc = 0;
    int64_t k = 0;
    for (; k + 8 <= n; k += 8) {
        uint64_t v;
        memcpy(&v, s + k, 8);
        acc |= v;
    }
    for (; k < n; k++) acc |= s[k];
    return !(acc & 0x8080808080808080ull);
}

/* RFC 3629 UTF-8 (no surrogates, no overlong forms, at most U+10FFFF); the index of the first bad byte or -1 */
static int64_t utf8_bad(const uint8_t *s, int64_t n) {
    int64_t i = 0;
    while (i < n) {
        uint8_t c = s[i];
        if (c < 0x80) { i++; continue; }
        int k;
        uint32_t cp;
        if ((c & 0xE0) == 0xC0) { k = 1; cp = c & 0x1F; }
        else if ((c & 0xF0) == 0xE0) { k = 2; cp = c & 0x0F; }
        else if ((c & 0xF8) == 0xF0) { k = 3; cp = c & 0x07; }
        else return i;
        if (n - i <= k) return i;
        for (int q = 1; q <= k; q++) {
            if ((s[i + q] & 0xC0) != 0x80) return i;
            cp = (cp << 6) | (s[i + q] & 0x3F);
        }
        if ((k == 1 && cp < 0x80) || (k == 2 && cp < 0x800) || (k == 3 && cp < 0x10000) || cp > 0x10FFFF ||
            (cp >= 0xD800 && cp <= 0xDFFF))
            return i;
        i += k + 1;
    }
    return -1;
}

/* ---- The typed writer's state ---------------------------------------------------------------------------- */
/* Rows held until the plan is made: values in their own width (BOOL one byte), text as int64 offsets + bytes
   (fixed binary in its width), a null byte per row once a null was seen. A writer that holds every row (a book)
   stages STRING / BINARY columns as ids instead: ids[r] indexes a dictionary of distinct values (offs: dn + 1
   offsets into data), so equal text is an equal id (0 under a null). */
typedef struct {
    uint8_t *data;
    int64_t  cap;      /* bytes */
    int64_t  nbytes;   /* text bytes */
    int64_t *offs;     /* text: rows + 1, or with ids the dictionary's dn + 1 */
    int64_t  ocap;
    uint8_t *nulls;
    int64_t  ncap;
    int32_t *ids;      /* text staged as ids (book): one per row */
    int64_t  idcap;
    int64_t  dn;       /* entries of the dictionary */
    uint64_t *ht;      /* its hash table: (hash32 << 32) | (entry + 1), 0 empty */
    int64_t  hcap;
    uint64_t hseed[2]; /* per-stage secret hash seeds (s0 nonzero once initialized) */
    uint8_t  borrowed; /* 1 when data points directly into caller buffers (do not free) */
} TStage;

/* How one column is stored (the representation step) */
typedef struct {
    uint8_t kind, scale, flags, domain;
    int16_t exact_scale;  /* FLOAT64: smallest exact scale of the sample (255 none); -1 not a candidate */
    int16_t stated_scale; /* AURA_REL_SCALE, or -1 */
    uint8_t has_null, has_nan, has_wide;
    uint8_t places_fit;   /* a places column (4.7): the most places at which the sampled values fit int64 */
    /* text stored as numbers (1.6): AuraColumn's text_* fields */
    uint8_t text_form, text_arg, text_ndig, text_pos[18], text_lit[64];
} TPlan;

struct TypedIn {
    uint32_t       n;
    char         (*names)[AURA_MAX_NAME];
    AuraLogical   *types;
    uint32_t       block_rows;
    uint8_t        profile;
    uint32_t       flags;
    int32_t        time_stated;   /* caller index of AURA_REL_TIME, or -1 */
    int16_t       *stated_scale;  /* per caller column, -1 none */
    AuraMeta      *meta;          /* copies */
    uint32_t       nmeta;
    AuraRelation  *rel;           /* copies (columns strdup'd) */
    uint32_t       nrel;
    int            planned;
    TPlan         *plan;          /* per caller column */
    uint32_t      *perm;          /* inner column j holds caller column perm[j] */
    TStage        *st;
    int64_t        st_rows;
    /* conversion scratch, block_rows rows (cv_cols: inner columns, w->schema.num_columns; a book with gaps
       stores two hidden columns while omitting the derived side, so cv_cols can exceed t->n) */
    uint32_t       cv_cols;
    void         **cv_buf;        /* per inner column: lazily sized to exact element width */
    size_t        *cv_bcap;       /* allocated byte capacity of cv_buf[j] */
    uint8_t      **cv_null;
    int64_t       *cv_ncap;       /* allocated row capacity of cv_null[j] */
    int64_t      **cv_hi;
    int64_t       *cv_hcap;       /* allocated row capacity of cv_hi[j] */
    int64_t        cv_cap;
    int64_t       *tx_offs;       /* interning: offsets of one run of strings */
    int32_t       *tx_ids;
    int64_t       *tx_map;        /* dictionary input: entry -> id + 1 (0 = not seen in this batch) */
    int64_t        tx_cap, tx_ids_cap, tx_map_cap;
    uint8_t       *tx_bytes;
    int64_t        tx_bytes_cap;
    /* text forms: the value of the last row of the form, per inner column (an exception row repeats it, so the
       lane stays smooth whatever the batches were) */
    int64_t       *tf_prev;
    uint8_t      (*tf_prev16)[16];
    /* a book (docs/SPEC.md 7.9): every row is held until finish (book_input.c), unless every role is stated */
    int            hold_all;      /* AURA_W_BOOK, or a wide snapshot table to fold (AURA_W_FOLD_SNAPSHOTS) */
    int            stream;        /* AURA_W_BOOK with every role stated: written as its messages complete */
    struct BookStream *bs;        /* its state once planned (book_input.c) */
    int            grouped;       /* aura_writer_write_book_grouped: messages + level counts streaming */
    struct BookGrouped *bg;       /* its state (book_input.c) */
    uint8_t       *role;          /* per caller column: the role stated for it (AURA_ROLE_*), 0 none */
    uint8_t        none_snapshot; /* AURA_REL_ROLE SNAPSHOT with no column: the book has no snapshot flag */
    AuraBookSuggestion *suggest;  /* aura_writer_book_suggest: decide the roles, write nothing */
    uint8_t        side_values;   /* the bid and ask values of the side were stated */
    AuraValue      side_v[2];     /* copies (text in side_text) */
    uint8_t        side_text[2][AURA_MAX_NAME];
    struct BookWide *wide;        /* the layout of a wide snapshot table, found from the names and types */
    int            book;          /* the file is written as a book: no column reordering by the planner */
    uint8_t       *bmemo;         /* book_input.c: per caller column, what st_book_number found (1 number, 2 not;
                                     4 quantity, 8 not) and the exact decimal scale of a float column */
    uint8_t       *bscale;
    /* a saved plan (AuraWriteOptions.plan): the file is written with its column descriptions, nothing is discovered */
    AuraSchema    *saved;
    AuraDerived   *saved_derived;
    /* a saved plan of an order book (saved_fit_book): its roles are taken as stated and the coding is planned again;
       the plan is kept for the marks of who decided each role (book_plan_marks) */
    AuraSchema    *book_plan;
    AuraDerived   *book_plan_derived;
    uint32_t      *saved_at;      /* per caller column: its stored column in the plan */
    /* stated relations (AURA_REL_PREDICT, AURA_REL_PLAIN), per caller column */
    int16_t       *rel_op;        /* the stated predictor, or -1 */
    int32_t       *rel_a, *rel_b; /* its references as caller columns, -1 none */
    uint8_t       *rel_plain;
    uint8_t       *rel_key;       /* 1 when AURA_REL_KEY stated for caller column c (Format 1.2) */
    int            no_discover;   /* AURA_W_NO_DISCOVER: only what is stated */
    int            one_batch;     /* AURA_W_ONE_BATCH: single batch before finish (zero-copy planning) */
    int            one_batch_used;
    int            wrote;         /* at least one batch was written (or columns were given at aura_writer_open) */
};

static void tstage_free(TStage *s) {
    if (!s->borrowed) free(s->data);
    free(s->offs); free(s->nulls); free(s->ids); free(s->ht);
    memset(s, 0, sizeof(*s));
}

static int grow(void **p, int64_t *cap, int64_t need, size_t esz);

/* The id of text p[0 .. len) in staged column s's dictionary, added when new; -1 when out of memory */
static int64_t tstage_text_id(TStage *s, const uint8_t *p, int64_t len) {
    if (!s->hseed[0]) dict_seed_pair(s, &s->hseed[0], &s->hseed[1]);
    if (2 * (s->dn + 1) > s->hcap) { /* grow and rehash using cached h32 tags (no string re-reads) */
        int64_t nc = s->hcap ? 2 * s->hcap : 1024;
        uint64_t *nh = (uint64_t *)calloc((size_t)nc, sizeof(uint64_t));
        if (!nh) return -1;
        uint64_t nm = (uint64_t)(nc - 1);
        for (int64_t j = 0; j < s->hcap; j++) {
            uint64_t e = s->ht[j];
            if (!e) continue;
            uint64_t q = (e >> 32) & nm;
            while (nh[q]) q = (q + 1) & nm;
            nh[q] = e;
        }
        free(s->ht);
        s->ht = nh;
        s->hcap = nc;
    }
    uint64_t h32 = dict_hash(len ? p : NULL, len, s->hseed[0], s->hseed[1]) >> 32;
    uint64_t mask = (uint64_t)(s->hcap - 1);
    uint64_t j = h32 & mask;
    for (;;) {
        uint64_t e = s->ht[j];
        if (!e) break;
        if ((e >> 32) == h32) {
            int64_t k = (int64_t)(uint32_t)e - 1, l = s->offs[k + 1] - s->offs[k];
            if (l == len && (len == 0 || !memcmp(s->data + s->offs[k], p, (size_t)len))) return k;
        }
        j = (j + 1) & mask;
    }
    if (s->dn >= INT32_MAX - 1) return -1;
    if (grow((void **)&s->offs, &s->ocap, s->dn + 2, sizeof(int64_t)) != AURA_OK ||
        grow((void **)&s->data, &s->cap, s->nbytes + len + 1, 1) != AURA_OK)
        return -1;
    if (s->dn == 0) s->offs[0] = 0;
    if (len) memcpy(s->data + s->nbytes, p, (size_t)len);
    s->nbytes += len;
    s->offs[s->dn + 1] = s->nbytes;
    s->ht[j] = (h32 << 32) | (uint64_t)(s->dn + 1);
    return s->dn++;
}

/* Rows [j0, j0 + n) of text array a appended to staged column s as ids (at row `have`); a dictionary input's
   entries are looked up once each */
static int tstage_text_ids(TStage *s, const AuraArrayIn *a, const AuraLogical *ty, int64_t j0, int64_t n, int64_t have) {
    if (grow((void **)&s->ids, &s->idcap, have + n, sizeof(int32_t)) != AURA_OK) return AURA_ERR_NOMEM;
    if (!s->offs) { /* an empty dictionary: offs[0] = 0 */
        if (grow((void **)&s->offs, &s->ocap, 1, sizeof(int64_t)) != AURA_OK) return AURA_ERR_NOMEM;
        s->offs[0] = 0;
    }
    int64_t *emap = NULL;
    if (a->flags & AURA_IN_DICT) {
        emap = (int64_t *)malloc(sizeof(int64_t) * (size_t)(a->dict_len + 1));
        if (!emap) return AURA_ERR_NOMEM;
        for (int64_t k = 0; k <= a->dict_len; k++) emap[k] = -1;
    }
    /* text given by offsets: a row that repeats the row before it (a constant column, the side of a book's level
       rows, a symbol in runs) takes its id after one compare, without the hash */
    const uint8_t *pp = NULL;
    int64_t plen = -1, pid = 0;
    for (int64_t r = 0; r < n; r++) {
        if (in_null(a, j0 + r)) { s->ids[have + r] = 0; continue; }
        int32_t k = 0;
        if (emap) {
            memcpy(&k, (const uint8_t *)a->values + 4 * (size_t)(j0 + r), 4);
            if (emap[k] >= 0) { s->ids[have + r] = (int32_t)emap[k]; continue; }
        }
        const uint8_t *p = NULL;
        int64_t len = 0;
        in_text(a, ty, j0 + r, &p, &len);
        if (len == plen && text_same(p, pp, len)) { s->ids[have + r] = (int32_t)pid; continue; }
        int64_t id = tstage_text_id(s, p, len);
        if (id < 0) { free(emap); return AURA_ERR_NOMEM; }
        if (emap) emap[k] = id;
        else { pp = p; plen = len; pid = id; }
        s->ids[have + r] = (int32_t)id;
    }
    free(emap);
    return AURA_OK;
}

/* The book input (book_input.c, after this module) */
struct BookWide;
struct BookStream;
struct BookGrouped;
static void book_wide_free(struct BookWide *b);
static int  book_wide_detect(TypedIn *t);
static int  book_finish(AuraWriter *w);
static void book_stream_free(struct BookStream *bs);
static int  book_stream_eligible(const TypedIn *t);
static int  book_stream_write(AuraWriter *w, const AuraArrayIn *cols, int64_t rows);
static int  book_stream_finish(AuraWriter *w);
static void book_grouped_free(struct BookGrouped *bg);
static int  book_grouped_finish(AuraWriter *w);

static void typed_free(TypedIn *t) {
    if (!t) return;
    for (uint32_t i = 0; t->st && i < t->n; i++) tstage_free(&t->st[i]);
    for (uint32_t i = 0; t->cv_buf && t->cv_null && t->cv_hi && i < t->cv_cols; i++) { free(t->cv_buf[i]); free(t->cv_null[i]); free(t->cv_hi[i]); }
    for (uint32_t m = 0; m < t->nmeta; m++) { free((void *)t->meta[m].key); free((void *)t->meta[m].value); }
    for (uint32_t r = 0; r < t->nrel; r++) {
        free((void *)t->rel[r].column);
        free((void *)t->rel[r].ref_a);
        free((void *)t->rel[r].ref_b);
        if (t->rel[r].values) { for (int v = 0; v < 2; v++) free((void *)t->rel[r].values[v].text); free((void *)t->rel[r].values); }
    }
    free(t->rel);
    free(t->meta); free(t->names); free(t->types); free(t->stated_scale); free(t->plan); free(t->perm);
    free(t->st); free(t->cv_buf); free(t->cv_bcap); free(t->cv_null); free(t->cv_ncap); free(t->cv_hi); free(t->cv_hcap);
    free(t->tx_offs); free(t->tx_ids); free(t->tx_map); free(t->tx_bytes);
    free(t->tf_prev); free(t->tf_prev16);
    free(t->role);
    free(t->saved); free(t->saved_derived); free(t->saved_at);
    free(t->book_plan); free(t->book_plan_derived);
    free(t->rel_op); free(t->rel_a); free(t->rel_b); free(t->rel_plain); free(t->rel_key);
    free(t->bmemo);
    free(t->bscale);
    book_wide_free(t->wide);
    book_stream_free(t->bs);
    book_grouped_free(t->bg);
    free(t);
}

static int grow(void **p, int64_t *cap, int64_t need, size_t esz) {
    if (need <= *cap) return AURA_OK;
    int64_t nc = *cap ? *cap : 256;
    while (nc < need) {
        if ((size_t)nc * esz >= (16u << 20)) {
            int64_t step = nc / 4;
            if (step < 1) step = 1;
            if (nc > INT64_MAX / 4 - step) { nc = need; break; }
            nc += step;
        } else {
            nc *= 2;
        }
    }
    void *np = realloc(*p, (size_t)nc * esz);
    if (!np) return AURA_ERR_NOMEM;
    *p = np;
    *cap = nc;
    return AURA_OK;
}

/* ---- Stated relations and saved plans (docs/SPEC.md 5.5) --------------------------------------------------- */
static int same_logical(const AuraLogical *a, const AuraLogical *b);
static void type_text(const AuraLogical *t, char *buf, size_t cap);

/* Relation r: a predictor for caller column c (AURA_REL_PREDICT), or "store it as it is" (AURA_REL_PLAIN) */
static int stated_relation(TypedIn *t, uint32_t r, uint32_t c) {
    const AuraRelation *rel = &t->rel[r];
    const char *nm = t->names[c];
    if (t->flags & (AURA_W_BOOK | AURA_W_FOLD_SNAPSHOTS))
        return terr(AURA_ERR_PLAN, "relation %u: a predictor or a plain column cannot be stated for a book (its columns are "
                    "coded against the book); state the book's roles", r);
    if (t->rel_op[c] >= 0 || t->rel_plain[c])
        return terr(AURA_ERR_PLAN, "relation %u: column '%s' has two stated relations", r, nm);
    if (rel->kind == AURA_REL_PLAIN) {
        if (t->stated_scale[c] >= 0 && t->stated_scale[c] != 255)
            return terr(AURA_ERR_PLAN, "relation %u: column '%s' is stated plain and with a decimal scale", r, nm);
        t->rel_plain[c] = 1;
        return AURA_OK;
    }
    const uint8_t op = rel->code;
    if (op > AURA_OP_FOLLOW || op == AURA_OP_LADDER || op == AURA_OP_STATE)
        return terr(AURA_ERR_PLAN, "relation %u: column '%s': %u is not a predictor a table column can be stated with "
                    "(AURA_OP_RAW .. AURA_OP_FOLLOW without LADDER and STATE, which are a book's)", r, nm, op);
    const char *opn = aura_code_name(AURA_NAME_PRED, op);
    int32_t ref[2] = {-1, -1};
    const char *rn[2] = {rel->ref_a, rel->ref_b};
    for (int k = 0; k < 2; k++) {
        if (!rn[k]) continue;
        for (uint32_t i = 0; i < t->n; i++) if (!strcmp(t->names[i], rn[k])) ref[k] = (int32_t)i;
        if (ref[k] < 0)
            return terr(AURA_ERR_PLAN, "relation %u: column '%s': its reference '%s' is not a column of the table", r, nm, rn[k]);
        if (ref[k] == (int32_t)c)
            return terr(AURA_ERR_PLAN, "relation %u: column '%s' cannot be predicted from itself", r, nm);
    }
    const int need_a = op == AURA_OP_SIGNED_STEP || op == AURA_OP_DIFF || op == AURA_OP_DIFF_PREV || op == AURA_OP_CLAMP_HI ||
                       op == AURA_OP_CLAMP_LO || op == AURA_OP_PRODUCT || op == AURA_OP_KEY_STEP || op == AURA_OP_KEY_STATE ||
                       op == AURA_OP_DELTA_DIFF || op == AURA_OP_FLOAT_EXPR;
    const int need_b = op == AURA_OP_CLAMP_HI || op == AURA_OP_CLAMP_LO || op == AURA_OP_PRODUCT;
    const int may_a = need_a || op == AURA_OP_FOLLOW, may_b = need_b || op == AURA_OP_FLOAT_EXPR;
    if (need_a && ref[0] < 0)
        return terr(AURA_ERR_PLAN, "relation %u: column '%s': the predictor %s needs a reference column (ref_a)", r, nm, opn);
    if (need_b && ref[1] < 0)
        return terr(AURA_ERR_PLAN, "relation %u: column '%s': the predictor %s needs two reference columns (ref_a, ref_b)", r, nm, opn);
    if ((ref[0] >= 0 && !may_a) || (ref[1] >= 0 && !may_b))
        return terr(AURA_ERR_PLAN, "relation %u: column '%s': the predictor %s takes %s", r, nm, opn,
                    may_a ? "one reference column" : "no reference column");
    const uint8_t ty = t->types[c].type;
    if (op == AURA_OP_FLOAT_EXPR) {
        if (ty != AURA_T_FLOAT32 && ty != AURA_T_FLOAT64)
            return terr(AURA_ERR_PLAN, "relation %u: column '%s': the predictor float_expr is for float columns, not %s", r, nm, LT_NAMES[ty]);
        if (t->stated_scale[c] >= 0 && t->stated_scale[c] != 255)
            return terr(AURA_ERR_PLAN, "relation %u: column '%s': float_expr codes raw floats; the column also has a stated "
                        "decimal scale", r, nm);
    }
    if (op == AURA_OP_FLIP && ty != AURA_T_BOOL && ty != AURA_T_NULL)
        return terr(AURA_ERR_PLAN, "relation %u: column '%s': the predictor flip is for boolean columns, not %s", r, nm, LT_NAMES[ty]);
    const int b16 = ty == AURA_T_UUID || (ty == AURA_T_FIXED_BINARY && t->types[c].fixed_width == 16);
    if (b16 && op != AURA_OP_RAW)
        return terr(AURA_ERR_PLAN, "relation %u: column '%s': a 16-byte column is stored raw; it takes no predictor", r, nm);
    for (int k = 0; k < 2; k++) {
        if (ref[k] < 0) continue;
        const AuraLogical *rt = &t->types[ref[k]];
        if (rt->type == AURA_T_UUID || (rt->type == AURA_T_FIXED_BINARY && rt->fixed_width == 16))
            return terr(AURA_ERR_PLAN, "relation %u: column '%s': the 16-byte column '%s' cannot be a reference", r, nm, rn[k]);
    }
    t->rel_op[c] = op;
    t->rel_a[c] = ref[0];
    t->rel_b[c] = ref[1];
    return AURA_OK;
}

/* The stated predictors together: a column's references are stored before it, so they must not form a circle */
static int stated_check(TypedIn *t) {
    for (uint32_t c = 0; c < t->n; c++) {
        if (t->rel_op[c] == AURA_OP_FLOAT_EXPR && t->stated_scale[c] >= 0 && t->stated_scale[c] != 255)
            return terr(AURA_ERR_PLAN, "column '%s': float_expr codes raw floats; the column also has a stated decimal scale", t->names[c]);
        if (t->rel_plain[c] && t->stated_scale[c] >= 0 && t->stated_scale[c] != 255)
            return terr(AURA_ERR_PLAN, "column '%s' is stated plain and with a decimal scale", t->names[c]);
        if (t->rel_op[c] < 0) continue;
        /* walk the references of references: more steps than columns is a circle */
        uint32_t *stack = (uint32_t *)malloc(sizeof(uint32_t) * (size_t)(t->n + 1) * 2);
        uint8_t *seen = (uint8_t *)calloc(t->n, 1);
        if (!stack || !seen) { free(stack); free(seen); return terr(AURA_ERR_NOMEM, "out of memory"); }
        uint32_t top = 0;
        int loop = 0;
        stack[top++] = c;
        while (top && !loop) {
            uint32_t x = stack[--top];
            for (int k = 0; k < 2; k++) {
                int32_t a = k ? t->rel_b[x] : t->rel_a[x];
                if (a < 0 || t->rel_op[x] < 0) continue;
                if ((uint32_t)a == c) { loop = 1; break; }
                if (!seen[a]) { seen[a] = 1; stack[top++] = (uint32_t)a; }
            }
        }
        free(stack);
        free(seen);
        if (loop)
            return terr(AURA_ERR_PLAN, "the stated predictors refer to each other in a circle through column '%s': a column "
                        "is predicted only from columns stored before it", t->names[c]);
    }
    return AURA_OK;
}

static int saved_fit_book(TypedIn *t);

/* A saved plan against the table: exactly the table's columns with exactly their types, in any order; and only
   what a table writer can store without losing a value whatever the data is. The first mismatch is the message. */
static int saved_fit(TypedIn *t) {
    const AuraSchema *sv = t->saved;
    if (sv->key_mode != AURA_KEY_NONE || sv->num_groups || sv->num_derived)
        return saved_fit_book(t);
    /* a table's plan: the file is that table, whatever the call says about a book or a fold */
    t->flags &= ~(uint32_t)(AURA_W_BOOK | AURA_W_FOLD_SNAPSHOTS);
    uint8_t *used = (uint8_t *)calloc(sv->num_columns, 1);
    if (!used) return terr(AURA_ERR_NOMEM, "out of memory");
    int rc = AURA_OK;
    for (uint32_t c = 0; c < t->n && rc == AURA_OK; c++) {
        uint32_t j = 0;
        while (j < sv->num_columns && strcmp(sv->columns[j].name, t->names[c])) j++;
        if (j == sv->num_columns) {
            rc = terr(AURA_ERR_PLAN, "the saved plan does not fit the table: column '%s' of the table is not in the plan", t->names[c]);
            break;
        }
        const AuraColumn *pc = &sv->columns[j];
        if (!same_logical(&pc->logical, &t->types[c])) {
            char got[96], want[96];
            type_text(&t->types[c], got, sizeof got);
            type_text(&pc->logical, want, sizeof want);
            rc = terr(AURA_ERR_PLAN, "the saved plan does not fit the table: column '%s' is %s in the table and %s in the plan",
                      t->names[c], got, want);
            break;
        }
        used[j] = 1;
        t->saved_at[c] = j;
        if (pc->axis || pc->role || (pc->column_flags & AURA_COL_SNAP_CLEAR) || pc->pred_op == AURA_OP_LADDER || pc->pred_op == AURA_OP_STATE)
            rc = terr(AURA_ERR_PLAN, "the saved plan does not fit the table: column '%s' is a book column in the plan", t->names[c]);
        else if ((pc->column_flags & AURA_COL_OMIT_WHEN_ZERO) && (pc->phys_kind == AURA_KIND_STR || pc->text_form))
            rc = terr(AURA_ERR_PLAN, "the saved plan cannot be used: column '%s' is text stored only where '%s' is not 0 "
                      "(omit_when_zero), which would lose the text of the other rows; remove the flag", t->names[c],
                      sv->columns[pc->cond_column].name);
        else if (sv->ts_column == (int32_t)j && pc->phys_kind == AURA_KIND_FLOAT64 && pc->scale != 255)
            rc = terr(AURA_ERR_PLAN, "the saved plan cannot be used: the time column '%s' is a float at %u decimals, and a "
                      "time column cannot keep the values off that grid; store it raw (scale=raw)", t->names[c], pc->scale);
    }
    for (uint32_t j = 0; j < sv->num_columns && rc == AURA_OK; j++)
        if (!used[j])
            rc = terr(AURA_ERR_PLAN, "the saved plan does not fit the table: the plan's column '%s' is not in the table", sv->columns[j].name);
    free(used);
    return rc;
}

/* A saved plan of an order book (docs/SPEC.md 5.5) carries the book decision, not the coding. The roles its file was
   written with, stated or found then, are taken as stated: the time column (or that there is none), the side with
   the two values that mean bid and ask, the price, the quantity, the snapshot flag (or that there is none), the
   message and level columns; a wide snapshot table is folded. How the book's columns are coded is planned again
   from the rows: the same rows give the same choices, so the plan's own table gives the plan's file byte for byte.
   The table must have the plan's columns (by name, with their types); what the caller's flags and relations say
   about a book is not used. */
static int saved_fit_book(TypedIn *t) {
    const AuraSchema *sv = t->saved;
    const AuraDerived *sd = t->saved_derived;
    int wide = 0, flat = 0, has_snapshot = 0;
    for (uint32_t k = 0; k < sv->num_derived; k++) {
        const uint8_t r = sd[k].role & AURA_ROLE_MASK;
        wide |= r == AURA_ROLE_LEVEL_VALUE;
        flat += r == AURA_ROLE_SIDE;
    }
    if (sv->num_groups != 2 || (wide != 0) == (flat != 0) || flat > 1)
        return terr(AURA_ERR_PLAN, "the saved plan cannot be used: it is not the plan of an order book this release "
                    "writes (two groups, and a side column or the level columns of a wide snapshot table)");
    t->flags &= ~(uint32_t)(AURA_W_BOOK | AURA_W_FOLD_SNAPSHOTS | AURA_W_NO_TIME);
    t->flags |= wide ? AURA_W_FOLD_SNAPSHOTS : AURA_W_BOOK;
    uint32_t want = sv->num_derived, got = 0;
    for (uint32_t j = 0; j < sv->num_columns; j++) want += !(sv->columns[j].role & AURA_ROLE_HIDDEN);
    for (uint32_t c = 0; c < t->n; c++) {
        const AuraLogical *lg = NULL;
        uint8_t role = 0;
        const AuraDerived *side = NULL;
        for (uint32_t j = 0; j < sv->num_columns && !lg; j++)
            if (!(sv->columns[j].role & AURA_ROLE_HIDDEN) && !strcmp(sv->columns[j].name, t->names[c])) {
                lg = &sv->columns[j].logical;
                role = sv->columns[j].role & AURA_ROLE_MASK;
                if (sv->ts_column == (int32_t)j) role = AURA_ROLE_TIME;
                if (sv->columns[j].column_flags & AURA_COL_KEY_STATS) t->rel_key[c] = 1;
            }
        for (uint32_t k = 0; k < sv->num_derived && !lg; k++)
            if (!strcmp(sd[k].name, t->names[c])) {
                lg = &sd[k].logical;
                if ((sd[k].role & AURA_ROLE_MASK) == AURA_ROLE_SIDE) side = &sd[k];
            }
        if (!lg)
            return terr(AURA_ERR_PLAN, "the saved plan does not fit the table: column '%s' of the table is not in the plan", t->names[c]);
        if (!same_logical(lg, &t->types[c])) {
            char have[96], plan[96];
            type_text(&t->types[c], have, sizeof have);
            type_text(lg, plan, sizeof plan);
            return terr(AURA_ERR_PLAN, "the saved plan does not fit the table: column '%s' is %s in the table and %s in the plan",
                        t->names[c], have, plan);
        }
        got++;
        if (role == AURA_ROLE_TIME) t->time_stated = (int32_t)c;
        else if (!wide && ((role >= AURA_ROLE_PRICE && role <= AURA_ROLE_LEVEL) || role == AURA_ROLE_GAP)) {
            t->role[c] = role;
            has_snapshot |= role == AURA_ROLE_SNAPSHOT;
        }
        if (side) {
            /* the side and its two values, in the column's type (AuraDerived.value) */
            const uint8_t ty = t->types[c].type;
            t->role[c] = AURA_ROLE_SIDE;
            for (int v = 0; v < 2; v++) {
                AuraValue *x = &t->side_v[v];
                memset(x, 0, sizeof *x);
                const uint8_t len = side->value_len[v];
                if (ty == AURA_T_BOOL) {
                    x->kind = AURA_V_BOOL;
                    x->i = len ? side->value[v][0] != 0 : 0;
                } else if (lt_int(ty)) {
                    uint64_t u = 0;
                    for (int b = 0; b < 8 && b < len; b++) u |= (uint64_t)side->value[v][b] << (8 * b);
                    x->kind = AURA_V_UINT;
                    x->u = u;
                } else {
                    if (len >= AURA_MAX_NAME)
                        return terr(AURA_ERR_PLAN, "the saved plan is damaged (a side value of %u bytes)", len);
                    memcpy(t->side_text[v], side->value[v], len);
                    x->kind = AURA_V_BYTES;
                    x->text = (const char *)t->side_text[v];
                    x->len = len;
                }
            }
            t->side_values = 1;
        }
    }
    if (got != want) {
        /* the first column of the plan the table does not have */
        for (uint32_t j = 0; j < sv->num_columns + sv->num_derived; j++) {
            const char *nm = j < sv->num_columns ? sv->columns[j].name : sd[j - sv->num_columns].name;
            uint32_t c = 0;
            if (j < sv->num_columns && (sv->columns[j].role & AURA_ROLE_HIDDEN)) continue;
            while (c < t->n && strcmp(t->names[c], nm)) c++;
            if (c == t->n)
                return terr(AURA_ERR_PLAN, "the saved plan does not fit the table: the plan's column '%s' is not in the table", nm);
        }
        return terr(AURA_ERR_PLAN, "the saved plan does not fit the table: the plan names a column twice");
    }
    if (t->time_stated < 0) t->flags |= AURA_W_NO_TIME; /* the plan's book has no time column */
    if (!wide && !has_snapshot) t->none_snapshot = 1;    /* nor a snapshot flag: none is looked for */
    t->book_plan = t->saved;
    t->book_plan_derived = t->saved_derived;
    t->saved = NULL;
    t->saved_derived = NULL;
    return AURA_OK;
}

/* ---- Open ----------------------------------------------------------------------------------------------- */
/* The columns of the file: names and types checked, the stated relations applied (at open, or at the first batch
   of a writer opened without columns) */
static int typed_set_columns(TypedIn *t, const AuraColumnSpec *columns, uint32_t n) {
    if (!columns || n == 0) return terr(AURA_ERR_TYPE, "cannot write a table with no columns");
    if (n > AURA_MAX_COLUMNS)
        return terr(AURA_ERR_TYPE, "too many columns: %u; this build stores at most %d columns per file", n,
                    AURA_MAX_COLUMNS);
    t->n = n;
    t->names = calloc(n, sizeof(*t->names));
    t->types = (AuraLogical *)calloc(n, sizeof(AuraLogical));
    t->stated_scale = (int16_t *)malloc(sizeof(int16_t) * n);
    t->plan = (TPlan *)calloc(n, sizeof(TPlan));
    t->perm = (uint32_t *)calloc(n, sizeof(uint32_t));
    t->st = (TStage *)calloc(n, sizeof(TStage));
    t->role = (uint8_t *)calloc(n, 1);
    t->saved_at = (uint32_t *)calloc(n, sizeof(uint32_t));
    t->rel_op = (int16_t *)malloc(sizeof(int16_t) * n);
    t->rel_a = (int32_t *)malloc(sizeof(int32_t) * n);
    t->rel_b = (int32_t *)malloc(sizeof(int32_t) * n);
    t->rel_plain = (uint8_t *)calloc(n, 1);
    t->rel_key = (uint8_t *)calloc(n, 1);
    if (!t->names || !t->types || !t->stated_scale || !t->plan || !t->perm || !t->st ||
        !t->role || !t->saved_at || !t->rel_op ||
        !t->rel_a || !t->rel_b || !t->rel_plain || !t->rel_key)
        return terr(AURA_ERR_NOMEM, "out of memory");
    for (uint32_t i = 0; i < n; i++) { t->rel_op[i] = -1; t->rel_a[i] = t->rel_b[i] = -1; }
    int rc;
    rc = AURA_ERR_TYPE; /* a column the file cannot hold: its name or its type */
    for (uint32_t i = 0; i < n; i++) {
        const char *nm = columns[i].name;
        size_t len = nm ? strlen(nm) : 0;
        if (len == 0) { terr(rc, "column %u has no name; column names must be non-empty", i); return rc; }
        if (len >= AURA_MAX_NAME) {
            terr(rc, "column name '%.40s...' is too long (%zu bytes); the limit is %d bytes of UTF-8", nm, len,
                 AURA_MAX_NAME - 1);
            return rc;
        }
        if (utf8_bad((const uint8_t *)nm, (int64_t)len) >= 0) { terr(rc, "column name %u is not UTF-8", i); return rc; }
        for (uint32_t k = 0; k < i; k++)
            if (!strcmp(t->names[k], nm)) {
                terr(rc, "duplicate column name '%s'; column names must be unique", nm);
                return rc;
            }
        memcpy(t->names[i], nm, len + 1);
        const char *why = lt_check(&columns[i].type);
        if (why) { terr(rc, "column '%s': %s", nm, why); return rc; }
        t->types[i] = columns[i].type;
        t->stated_scale[i] = -1;
    }
    /* a saved plan states everything: the relations are not used (precedence: plan > relation > discovery) */
    const int planned = t->saved != NULL; /* a book's plan is not kept as t->saved (saved_fit_book) */
    if (planned && (rc = saved_fit(t)) != AURA_OK) return rc;
    for (uint32_t r = 0; !planned && r < t->nrel; r++) {
        const AuraRelation *rel = &t->rel[r];
        int32_t c = -1;
        for (uint32_t i = 0; rel->column && i < t->n; i++) if (!strcmp(t->names[i], rel->column)) c = (int32_t)i;
        if (rel->kind == AURA_REL_ROLE) {
            const uint8_t code = rel->code;
            static const char *const RN[] = {"", "side", "price", "quantity", "snapshot", "message", "level", "", "",
                                             "", "gap"};
            if (!(t->flags & AURA_W_BOOK))
                return terr(AURA_ERR_SCHEMA, "a book role is stated, but the writer was not opened for a book (AURA_W_BOOK)");
            if ((code < AURA_ROLE_SIDE || code > AURA_ROLE_LEVEL) && code != AURA_ROLE_GAP)
                return terr(AURA_ERR_SCHEMA, "relation %u: unknown book role %u", r, code);
            if ((rel->nvalues && (code != AURA_ROLE_SIDE || rel->nvalues != 2 || !rel->values)))
                return terr(AURA_ERR_SCHEMA, "side values are a pair (bid value, ask value) stated with the side");
            if (!rel->column && code == AURA_ROLE_SNAPSHOT) { t->none_snapshot = 1; continue; }
            if (!rel->column && !(code == AURA_ROLE_SIDE && rel->nvalues))
                return terr(AURA_ERR_SCHEMA, "the %s role needs a column", RN[code]);
            if (rel->column) {
                if (c < 0) return terr(AURA_ERR_SCHEMA, "no such column '%s' (stated as the %s column)", rel->column, RN[code]);
                if (t->role[c]) return terr(AURA_ERR_SCHEMA, "column '%s' is stated with two roles", t->names[c]);
                for (uint32_t i = 0; i < t->n; i++)
                    if (t->role[i] == code && (code <= AURA_ROLE_SNAPSHOT || code == AURA_ROLE_GAP))
                        return terr(AURA_ERR_SCHEMA, "two %s columns stated: '%s' and '%s'", RN[code], t->names[i], t->names[c]);
                if (code == AURA_ROLE_SNAPSHOT && t->none_snapshot)
                    return terr(AURA_ERR_SCHEMA, "a snapshot column and no snapshot column are both stated");
                t->role[c] = code;
            }
            if (rel->nvalues) {
                for (int v = 0; v < 2; v++) {
                    t->side_v[v] = rel->values[v];
                    if ((rel->values[v].kind == AURA_V_TEXT || rel->values[v].kind == AURA_V_BYTES)) {
                        if (rel->values[v].len < 0 || rel->values[v].len >= AURA_MAX_NAME || (rel->values[v].len && !rel->values[v].text))
                            return terr(AURA_ERR_SCHEMA, "a side value of text is at most %d bytes", AURA_MAX_NAME - 1);
                        if (rel->values[v].len) memcpy(t->side_text[v], rel->values[v].text, (size_t)rel->values[v].len);
                        t->side_v[v].text = (const char *)t->side_text[v];
                    }
                }
                t->side_values = 1;
            }
            continue;
        }
        if (c < 0) {
            rc = rel->kind == AURA_REL_PREDICT || rel->kind == AURA_REL_PLAIN ? AURA_ERR_PLAN : AURA_ERR_SCHEMA;
            terr(rc, "no such column '%s' (stated as the %s column)", rel->column ? rel->column : "(null)",
                 rel->kind == AURA_REL_TIME ? "time" : rel->kind == AURA_REL_SCALE ? "scaled" :
                 rel->kind == AURA_REL_KEY ? "key" :
                 rel->kind == AURA_REL_PREDICT ? "predicted" : rel->kind == AURA_REL_PLAIN ? "plain" : "related");
            return rc;
        }
        uint8_t ty = t->types[c].type;
        if (rel->kind == AURA_REL_KEY) {
            const int key_ok = lt_int(ty) || ty == AURA_T_TIMESTAMP || ty == AURA_T_DATE32 || ty == AURA_T_DATE64 ||
                               ty == AURA_T_TIME32 || ty == AURA_T_TIME64 || ty == AURA_T_DURATION ||
                               ty == AURA_T_STRING || ty == AURA_T_BINARY ||
                               (ty == AURA_T_FIXED_BINARY && t->types[c].fixed_width != 16);
            if (!key_ok) {
                rc = terr(AURA_ERR_SCHEMA, "key column '%s' must be an integer, date/time or dictionary text/binary "
                          "column, not %s", t->names[c], LT_NAMES[ty]);
                return rc;
            }
            uint32_t nkey = 0;
            for (uint32_t i = 0; i < t->n; i++) nkey += t->rel_key[i] != 0;
            if (!t->rel_key[c] && nkey >= AURA_MAX_KEY_COLS) {
                rc = terr(AURA_ERR_SCHEMA, "at most %d key columns may be stated", AURA_MAX_KEY_COLS);
                return rc;
            }
            t->rel_key[c] = 1;
            continue;
        }
        if (rel->kind == AURA_REL_PREDICT || rel->kind == AURA_REL_PLAIN) {
            if ((rc = stated_relation(t, r, (uint32_t)c)) != AURA_OK) return rc;
            continue;
        }
        if (rel->kind == AURA_REL_TIME) {
            if (t->time_stated >= 0 || (t->flags & AURA_W_NO_TIME)) {
                rc = terr(AURA_ERR_SCHEMA, "more than one time column stated");
                return rc;
            }
            if (!(lt_int(ty) || ty == AURA_T_FLOAT16 || ty == AURA_T_FLOAT32 || ty == AURA_T_FLOAT64 ||
                  ty == AURA_T_TIMESTAMP || ty == AURA_T_DATE32 || ty == AURA_T_DATE64)) {
                rc = terr(AURA_ERR_SCHEMA, "the time column '%s' must be an integer, float, date or timestamp column, "
                          "not %s", t->names[c], LT_NAMES[ty]);
                return rc;
            }
            t->time_stated = c;
        } else if (rel->kind == AURA_REL_SCALE) {
            if (ty != AURA_T_FLOAT32 && ty != AURA_T_FLOAT64) {
                rc = terr(AURA_ERR_SCHEMA, "a scale can be stated for float columns only; '%s' is %s", t->names[c],
                          LT_NAMES[ty]);
                return rc;
            }
            if (rel->code > 18 && rel->code != 255) {
                rc = terr(AURA_ERR_SCHEMA, "column '%s': scale %u is not 0 .. 18 or 255 (raw)", t->names[c], rel->code);
                return rc;
            }
            if (t->stated_scale[c] >= 0) { rc = terr(AURA_ERR_SCHEMA, "two scales stated for '%s'", t->names[c]); return rc; }
            t->stated_scale[c] = rel->code;
        } else {
            rc = terr(AURA_ERR_SCHEMA, "relation %u: unknown kind %u", r, rel->kind);
            return rc;
        }
    }
    if (!planned && t->time_stated >= 0 && t->role[t->time_stated] && t->role[t->time_stated] != AURA_ROLE_MESSAGE)
        return terr(AURA_ERR_SCHEMA, "column '%s' is stated with two roles", t->names[t->time_stated]);
    if (!planned && (rc = stated_check(t)) != AURA_OK) return rc;
    /* a book holds every row until finish; so does a table whose names and types lay out a wide snapshot table */
    int flat_stated = t->side_values != 0;
    for (uint32_t c = 0; c < t->n; c++)
        flat_stated |= t->role[c] == AURA_ROLE_SIDE || t->role[c] == AURA_ROLE_PRICE || t->role[c] == AURA_ROLE_QTY;
    /* a plain write never searches for a book: the wide layout only when asked (the opt-in, or a book call) */
    if ((t->flags & (AURA_W_FOLD_SNAPSHOTS | AURA_W_BOOK)) && !flat_stated && (rc = book_wide_detect(t)) != AURA_OK)
        return terr(rc, "out of memory");
    if (t->flags & AURA_W_BOOK) {
        if (book_stream_eligible(t)) t->stream = 1; /* nothing to find from all the rows: written as it streams */
        else t->hold_all = 1;
    }
    if ((t->flags & AURA_W_FOLD_SNAPSHOTS) && !t->wide && !(t->flags & AURA_W_BOOK)) /* the opt-in, nothing to fold */
        return terr(AURA_ERR_TYPE, "fold: the columns do not lay out a wide snapshot table (one price and one quantity "
                    "column per level and side, e.g. bid_0_price, bid_0_size, ...)");
    return AURA_OK;
}

int aura_writer_open(AuraWriter **out, const char *path, const AuraColumnSpec *columns, uint32_t ncolumns,
                     const AuraWriteOptions *opt) {
    g_last_error[0] = 0;
    if (!out) return terr(AURA_ERR_ARGS, "aura_writer_open: no output pointer");
    *out = NULL;
    if (isa_check() != AURA_OK) return terr(AURA_ERR_ISA, "AURA_ISA names an instruction set this CPU or build lacks");
    if (columns && ncolumns > AURA_MAX_COLUMNS)
        return terr(AURA_ERR_TYPE, "too many columns: %u; this build stores at most %d columns per file",
                    ncolumns, AURA_MAX_COLUMNS);
    if (columns && ncolumns == 0) return terr(AURA_ERR_TYPE, "cannot write a table with no columns");
    AuraWriteOptions o = {0};
    if (opt) o = *opt;
    if (o.block_rows && (o.block_rows < 16 || o.block_rows > (1u << 24)))
        return terr(AURA_ERR_ARGS, "block_rows must be 16 .. 2^24, got %u", o.block_rows);
    if (o.profile > AURA_PROFILE_SMALL) return terr(AURA_ERR_ARGS, "unknown profile %u", o.profile);
    if (o.flags & ~(uint32_t)(AURA_W_NO_TIME | AURA_W_NO_FSYNC | AURA_W_BOOK | AURA_W_FOLD_SNAPSHOTS | AURA_W_NO_DISCOVER |
                               AURA_W_DISCOVER | AURA_W_ONE_BATCH))
        return terr(AURA_ERR_ARGS, "unknown writer flags 0x%x", o.flags);
    if ((o.flags & AURA_W_DISCOVER) && (o.flags & AURA_W_NO_DISCOVER))
        return terr(AURA_ERR_ARGS, "AURA_W_DISCOVER and AURA_W_NO_DISCOVER are both given");
    if (o.description && !o.description[0]) o.description = NULL;
    { const char *why = description_check(o.description);
      if (why) return terr(AURA_ERR_ARGS, "%s", why); }
    if ((o.plan == NULL) != (o.plan_len == 0) || o.plan_len < 0) return terr(AURA_ERR_ARGS, "plan and plan_len go together");
    AuraSchema *saved = NULL;
    AuraDerived *saved_derived = NULL;
    if (o.plan) {
        int prc = plan_bytes_read(o.plan, o.plan_len, &saved, &saved_derived);
        if (prc != AURA_OK) return prc;
        if (saved->block_target < 16) {
            free(saved); free(saved_derived);
            return terr(AURA_ERR_PLAN, "the saved plan has block_rows below 16");
        }
    }
    if (o.nmeta > AURA_MAX_META || (o.nmeta && !o.meta))
        return terr(AURA_ERR_ARGS, "too many metadata entries: %u (at most %d)", o.nmeta, AURA_MAX_META);
    if (o.nrelations && !o.relations) return terr(AURA_ERR_ARGS, "nrelations without relations");

    TypedIn *t = (TypedIn *)calloc(1, sizeof(TypedIn));
    if (!t) { free(saved); free(saved_derived); return terr(AURA_ERR_NOMEM, "out of memory"); }
    t->saved = saved;
    t->saved_derived = saved_derived;
    t->block_rows = saved ? saved->block_target : o.block_rows ? o.block_rows : AURA_DEFAULT_BLOCK;
    t->profile = saved ? saved->profile : o.profile;
    t->flags = o.flags;
    /* the caller's choice, else the default (aura.h: one line) */
    t->no_discover = (o.flags & AURA_W_DISCOVER) ? 0 : ((o.flags | AURA_W_DEFAULT_FLAGS) & AURA_W_NO_DISCOVER) != 0;
    t->one_batch = (o.flags & AURA_W_ONE_BATCH) != 0;
    t->time_stated = -1;
    t->meta = (AuraMeta *)calloc(o.nmeta ? o.nmeta : 1, sizeof(AuraMeta));
    t->rel = (AuraRelation *)calloc(o.nrelations ? o.nrelations : 1, sizeof(AuraRelation));
    int rc = AURA_ERR_NOMEM;
    if (!t->meta || !t->rel) { terr(rc, "out of memory"); goto fail; }
    rc = AURA_ERR_ARGS;
    for (uint32_t m = 0; m < o.nmeta; m++) {
        const AuraMeta *e = &o.meta[m];
        size_t kl = e->key ? strlen(e->key) : 0;
        if (kl == 0 || kl > 4096 || !strncmp(e->key, "aura:", 5)) {
            terr(rc, "invalid metadata key '%s': keys are 1 .. 4096 bytes and must not start with 'aura:'",
                 e->key ? e->key : "");
            goto fail;
        }
        if (e->value_len > (1u << 26) || (e->value_len && !e->value)) {
            terr(rc, "metadata value of '%s' is longer than 2^26 bytes", e->key);
            goto fail;
        }
        for (uint32_t q = 0; q < m; q++)
            if (!strcmp(t->meta[q].key, e->key)) { terr(rc, "metadata key '%s' given twice", e->key); goto fail; }
        t->meta[m].key = strdup(e->key);
        t->meta[m].value = e->value_len ? (const uint8_t *)malloc(e->value_len) : NULL;
        t->nmeta = m + 1;
        if (!t->meta[m].key || (e->value_len && !t->meta[m].value)) { rc = terr(AURA_ERR_NOMEM, "out of memory"); goto fail; }
        if (e->value_len) memcpy((void *)t->meta[m].value, e->value, e->value_len);
        t->meta[m].value_len = e->value_len;
    }
    /* the relations are kept (a writer opened without columns applies them at its first batch) */
    for (uint32_t r = 0; r < o.nrelations; r++) {
        t->rel[r] = o.relations[r];
        t->rel[r].column = o.relations[r].column ? strdup(o.relations[r].column) : NULL;
        t->rel[r].values = NULL;
        t->rel[r].nvalues = 0;
        const int pred = o.relations[r].kind == AURA_REL_PREDICT;
        t->rel[r].ref_a = pred && o.relations[r].ref_a ? strdup(o.relations[r].ref_a) : NULL;
        t->rel[r].ref_b = pred && o.relations[r].ref_b ? strdup(o.relations[r].ref_b) : NULL;
        t->nrel = r + 1;
        if ((o.relations[r].column && !t->rel[r].column) || (pred && o.relations[r].ref_a && !t->rel[r].ref_a) ||
            (pred && o.relations[r].ref_b && !t->rel[r].ref_b)) { rc = terr(AURA_ERR_NOMEM, "out of memory"); goto fail; }
        const AuraRelation *q = &o.relations[r];
        if (q->nvalues) { /* the side's values (and their text): copied, the caller's may be gone at the first batch */
            if (q->nvalues != 2 || !q->values) { rc = terr(AURA_ERR_SCHEMA, "side values are a pair (bid value, ask value)"); goto fail; }
            AuraValue *cv = (AuraValue *)calloc(2, sizeof(AuraValue));
            if (!cv) { rc = terr(AURA_ERR_NOMEM, "out of memory"); goto fail; }
            for (int v = 0; v < 2; v++) {
                cv[v] = q->values[v];
                if ((cv[v].kind == AURA_V_TEXT || cv[v].kind == AURA_V_BYTES) && cv[v].len > 0 && cv[v].text) {
                    char *tx = (char *)malloc((size_t)cv[v].len);
                    if (!tx) { free(cv); rc = terr(AURA_ERR_NOMEM, "out of memory"); goto fail; }
                    memcpy(tx, cv[v].text, (size_t)cv[v].len);
                    cv[v].text = tx;
                } else if (cv[v].kind == AURA_V_TEXT || cv[v].kind == AURA_V_BYTES) {
                    cv[v].text = NULL;
                }
            }
            t->rel[r].values = cv;
            t->rel[r].nvalues = 2;
        }
    }
    if (columns && (rc = typed_set_columns(t, columns, ncolumns)) != AURA_OK) goto fail;
    if (columns) t->wrote = 1;

    AuraWriter *w = writer_alloc();
    if (!w) { rc = terr(AURA_ERR_NOMEM, "out of memory"); goto fail; }
    w->typed = t;
    if (o.description && !(w->description = strdup(o.description))) {
        aura_writer_close(w);
        return terr(AURA_ERR_NOMEM, "out of memory");
    }
    if (path && (rc = writer_create_file(w, path, (o.flags & AURA_W_NO_FSYNC) != 0)) != AURA_OK) {
        aura_writer_close(w); /* frees t with it */
        return rc;
    }
    *out = w;
    return AURA_OK;
fail:
    typed_free(t);
    return rc;
}

/* ---- Batch checks (before any row is taken) ------------------------------------------------------------ */
static int typed_check_col(const TypedIn *t, uint32_t i, const AuraArrayIn *a, int64_t rows) {
    const AuraLogical *ty = &t->types[i];
    const char *nm = t->names[i];
    uint32_t allowed = AURA_IN_NULL_BYTES | (ty->type == AURA_T_BOOL ? AURA_IN_BOOL_BYTES : 0) |
                       (lt_offsets(ty->type) ? AURA_IN_OFFSETS64 | AURA_IN_DICT : 0);
    if (a->flags & ~allowed) return terr(AURA_ERR_TYPE, "column '%s': input flags 0x%x do not fit a %s column",
                                         nm, a->flags, LT_NAMES[ty->type]);
    if (a->offset < 0 || a->offset > INT64_MAX / 64 - rows)
        return terr(AURA_ERR_ARGS, "column '%s': negative or too large array offset", nm);
    if (ty->not_null && a->validity)
        for (int64_t r = 0; r < rows; r++)
            if (in_null(a, a->offset + r))
                return terr(AURA_ERR_TYPE, "column '%s' is declared not null (nullable=False) but row %lld of this "
                            "batch is null", nm, (long long)r);
    if (rows == 0 || ty->type == AURA_T_NULL) return AURA_OK;
    int64_t j0 = a->offset, j1 = a->offset + rows;
    if (lt_offsets(ty->type)) {
        int wide = (a->flags & AURA_IN_OFFSETS64) != 0;
        if (a->flags & AURA_IN_DICT) {
            if (!a->values || a->dict_len < 0 || !a->dict_offsets || (a->dict_len > 0 && !a->dict_bytes &&
                in_off(a->dict_offsets, wide, a->dict_len) != in_off(a->dict_offsets, wide, 0)))
                return terr(AURA_ERR_ARGS, "column '%s': dictionary input without indices or dictionary", nm);
            if (a->dict_len > INT32_MAX) return terr(AURA_ERR_ARGS, "column '%s': dictionary too large", nm);
            int64_t prev = in_off(a->dict_offsets, wide, 0);
            if (prev < 0) return terr(AURA_ERR_ARGS, "column '%s': negative dictionary offset", nm);
            for (int64_t k = 1; k <= a->dict_len; k++) {
                int64_t o = in_off(a->dict_offsets, wide, k);
                if (o < prev) return terr(AURA_ERR_ARGS, "column '%s': dictionary offsets decrease at entry %lld",
                                          nm, (long long)k - 1);
                if (ty->type == AURA_T_STRING) {
                    int64_t bad = utf8_bad(a->dict_bytes + prev, o - prev);
                    if (bad >= 0)
                        return terr(AURA_ERR_TYPE, "column '%s': dictionary entry %lld is not valid UTF-8 (byte %lld); "
                                    "store bytes as a binary column", nm, (long long)k - 1, (long long)bad);
                }
                prev = o;
            }
            for (int64_t j = j0; j < j1; j++) {
                if (in_null(a, j)) continue;
                int32_t k;
                memcpy(&k, (const uint8_t *)a->values + 4 * (size_t)j, 4);
                if (k < 0 || k >= a->dict_len)
                    return terr(AURA_ERR_ARGS, "column '%s': dictionary index %d at row %lld is outside the "
                                "dictionary of %lld entries", nm, k, (long long)(j - j0), (long long)a->dict_len);
            }
        } else {
            if (!a->offsets) return terr(AURA_ERR_ARGS, "column '%s': text input without offsets", nm);
            int64_t first = in_off(a->offsets, wide, j0), prev = first;
            if (first < 0) return terr(AURA_ERR_ARGS, "column '%s': negative text offset", nm);
            for (int64_t j = j0; j < j1; j++) {
                int64_t o = in_off(a->offsets, wide, j + 1);
                if (o < prev) return terr(AURA_ERR_ARGS, "column '%s': offsets decrease at row %lld", nm,
                                          (long long)(j - j0));
                prev = o;
            }
            if (prev > first && !a->values) return terr(AURA_ERR_ARGS, "column '%s': text offsets without bytes", nm);
            /* UTF-8: bytes that are all ASCII are valid in every row, wherever the rows are cut (one pass of
               8 bytes at a time instead of a walk per row); else row by row */
            if (ty->type == AURA_T_STRING && prev > first && !ascii_only((const uint8_t *)a->values + first, prev - first)) {
                prev = first;
                for (int64_t j = j0; j < j1; j++) {
                    int64_t o = in_off(a->offsets, wide, j + 1);
                    if (o > prev && !in_null(a, j)) {
                        int64_t bad = utf8_bad((const uint8_t *)a->values + prev, o - prev);
                        if (bad >= 0)
                            return terr(AURA_ERR_TYPE, "column '%s': row %lld is not valid UTF-8 (byte %lld); store bytes "
                                        "as a binary column", nm, (long long)(j - j0), (long long)bad);
                    }
                    prev = o;
                }
            }
        }
        return AURA_OK;
    }
    if (!a->values) return terr(AURA_ERR_ARGS, "column '%s': no values buffer", nm);
    if (ty->type == AURA_T_DECIMAL && ty->dec_width == 32) {
        for (int64_t j = j0; j < j1; j++) {
            int64_t lo, hi;
            if (!in_null(a, j) && !in_dec(a->values, j, 32, &lo, &hi))
                return terr(AURA_ERR_OVERFLOW, "column '%s': decimal value at row %lld does not fit in 128 bits; "
                            "cast the column to a narrower decimal or to text", nm, (long long)(j - j0));
        }
    }
    return AURA_OK;
}

static int typed_check_batch(const TypedIn *t, const AuraArrayIn *cols, int64_t rows) {
    for (uint32_t i = 0; i < t->n; i++) {
        int rc = typed_check_col(t, i, &cols[i], rows);
        if (rc != AURA_OK) return rc;
    }
    return AURA_OK;
}

/* ---- Staging the rows the plan is made from ------------------------------------------------------------ */
static int tstage_append_col(TypedIn *t, uint32_t i, const AuraArrayIn *a, int64_t have, int64_t r0, int64_t n) {
    if (n <= 0) return AURA_OK;
    const AuraLogical *ty = &t->types[i];
    TStage *s = &t->st[i];
    int64_t j0 = a->offset + r0;
    int has_null = ty->type == AURA_T_NULL;
    for (int64_t r = 0; a->validity && r < n && !has_null; r++) has_null = in_null(a, j0 + r);
    if (has_null || s->nulls) {
        int fresh = s->nulls == NULL;
        if (grow((void **)&s->nulls, &s->ncap, have + n, 1) != AURA_OK) return AURA_ERR_NOMEM;
        if (fresh) memset(s->nulls, 0, (size_t)have);
        for (int64_t r = 0; r < n; r++) s->nulls[have + r] = (uint8_t)(ty->type == AURA_T_NULL || in_null(a, j0 + r));
    }
    if (ty->type == AURA_T_NULL) return AURA_OK;
    if (lt_offsets(ty->type) && t->hold_all) { /* a book: text as ids of its distinct values */
        return tstage_text_ids(s, a, ty, j0, n, have);
    }
    if (lt_offsets(ty->type)) {
        if (grow((void **)&s->offs, &s->ocap, have + n + 1, sizeof(int64_t)) != AURA_OK) return AURA_ERR_NOMEM;
        if (have == 0) s->offs[0] = 0;
        int64_t add_bytes = 0;
        for (int64_t r = 0; r < n; r++) {
            const uint8_t *p = NULL;
            int64_t len = 0;
            if (!in_null(a, j0 + r)) in_text(a, ty, j0 + r, &p, &len);
            add_bytes += len;
        }
        if (s->nbytes + add_bytes > s->cap) {
            if (have == 0) {
                int64_t nc = add_bytes > 0 ? add_bytes : 1;
                uint8_t *np = (uint8_t *)realloc(s->data, (size_t)nc);
                if (!np) return AURA_ERR_NOMEM;
                s->data = np;
                s->cap = nc;
            } else if (grow((void **)&s->data, &s->cap, s->nbytes + add_bytes, 1) != AURA_OK) {
                return AURA_ERR_NOMEM;
            }
        }
        for (int64_t r = 0; r < n; r++) {
            const uint8_t *p = NULL;
            int64_t len = 0;
            if (!in_null(a, j0 + r)) in_text(a, ty, j0 + r, &p, &len);
            if (len) memcpy(s->data + s->nbytes, p, (size_t)len);
            s->nbytes += len;
            s->offs[have + r + 1] = s->nbytes;
        }
        return AURA_OK;
    }
    uint32_t w = lt_width(ty);
    if (grow((void **)&s->data, &s->cap, (have + n) * (int64_t)w, 1) != AURA_OK) return AURA_ERR_NOMEM;
    if (ty->type == AURA_T_BOOL) {
        for (int64_t r = 0; r < n; r++) s->data[have + r] = (uint8_t)(!in_null(a, j0 + r) && in_bool(a, j0 + r));
    } else {
        memcpy(s->data + (size_t)have * w, (const uint8_t *)a->values + (size_t)j0 * w, (size_t)n * w);
        for (int64_t r = 0; has_null && r < n; r++)  /* the value under a null is not the caller's: zero it */
            if (in_null(a, j0 + r)) memset(s->data + (size_t)(have + r) * w, 0, w);
    }
    return AURA_OK;
}

static int tstage_append(TypedIn *t, const AuraArrayIn *cols, int64_t r0, int64_t n) {
    if (n <= 0) return AURA_OK; /* an empty batch: nothing to hold (and no buffer to copy from) */
    for (uint32_t i = 0; i < t->n; i++) {
        int rc = tstage_append_col(t, i, &cols[i], t->st_rows, r0, n);
        if (rc != AURA_OK) return rc;
    }
    t->st_rows += n;
    return AURA_OK;
}

/* Populate t->st with the first n rows of cols for immediate planning, borrowing large text/binary payloads
   directly from caller buffers (zero copy) so a huge batch never duplicates its strings in TStage. */
static int tstage_borrow(TypedIn *t, const AuraArrayIn *cols, int64_t n) {
    static const uint8_t empty_b = 0;
    if (n <= 0) return AURA_OK;
    for (uint32_t i = 0; i < t->n; i++) {
        const AuraArrayIn *a = &cols[i];
        const AuraLogical *ty = &t->types[i];
        TStage *s = &t->st[i];
        int64_t j0 = a->offset;
        int has_null = ty->type == AURA_T_NULL;
        for (int64_t r = 0; a->validity && r < n && !has_null; r++) has_null = in_null(a, j0 + r);
        if (has_null) {
            s->nulls = (uint8_t *)malloc((size_t)n);
            if (!s->nulls) return AURA_ERR_NOMEM;
            s->ncap = n;
            for (int64_t r = 0; r < n; r++) s->nulls[r] = (uint8_t)(ty->type == AURA_T_NULL || in_null(a, j0 + r));
        }
        if (ty->type == AURA_T_NULL) continue;
        if (lt_offsets(ty->type)) {
            int wide = (a->flags & AURA_IN_OFFSETS64) != 0;
            if (a->flags & AURA_IN_DICT) {
                s->data = a->dict_bytes ? (uint8_t *)a->dict_bytes : (uint8_t *)&empty_b;
                s->borrowed = 1;
                s->dn = a->dict_len;
                s->offs = (int64_t *)malloc(sizeof(int64_t) * (size_t)(a->dict_len + 1));
                s->ids = (int32_t *)malloc(sizeof(int32_t) * (size_t)n);
                if (!s->offs || !s->ids) return AURA_ERR_NOMEM;
                s->ocap = a->dict_len + 1;
                s->idcap = n;
                for (int64_t k = 0; k <= a->dict_len; k++) s->offs[k] = in_off(a->dict_offsets, wide, k);
                for (int64_t r = 0; r < n; r++) {
                    if (s->nulls && s->nulls[r]) { s->ids[r] = 0; continue; }
                    int32_t k = 0;
                    memcpy(&k, (const uint8_t *)a->values + 4 * (size_t)(j0 + r), 4);
                    s->ids[r] = k;
                }
            } else {
                s->data = a->values ? (uint8_t *)a->values : (uint8_t *)&empty_b;
                s->borrowed = 1;
                s->offs = (int64_t *)malloc(sizeof(int64_t) * (size_t)(n + 1));
                if (!s->offs) return AURA_ERR_NOMEM;
                s->ocap = n + 1;
                for (int64_t r = 0; r <= n; r++) s->offs[r] = in_off(a->offsets, wide, j0 + r);
                s->nbytes = s->offs[n] - s->offs[0];
            }
            continue;
        }
        uint32_t w = lt_width(ty);
        if ((ty->type == AURA_T_FIXED_BINARY && w > 16) || (!has_null && ty->type != AURA_T_BOOL)) {
            s->data = a->values ? (uint8_t *)a->values + (size_t)j0 * w : (uint8_t *)&empty_b;
            s->borrowed = 1;
            continue;
        }
        s->data = (uint8_t *)malloc((size_t)n * w);
        if (!s->data) return AURA_ERR_NOMEM;
        s->cap = n * (int64_t)w;
        if (ty->type == AURA_T_BOOL) {
            for (int64_t r = 0; r < n; r++) s->data[r] = (uint8_t)(!in_null(a, j0 + r) && in_bool(a, j0 + r));
        } else {
            memcpy(s->data, (const uint8_t *)a->values + (size_t)j0 * w, (size_t)n * w);
            for (int64_t r = 0; has_null && r < n; r++)
                if (in_null(a, j0 + r)) memset(s->data + (size_t)r * w, 0, w);
        }
    }
    t->st_rows = n;
    return AURA_OK;
}

/* The staged rows as caller arrays (one per column) */
static void tstage_arrays(const TypedIn *t, AuraArrayIn *out) {
    for (uint32_t i = 0; i < t->n; i++) {
        const TStage *s = &t->st[i];
        memset(&out[i], 0, sizeof(out[i]));
        out[i].values = s->data;
        out[i].offsets = s->offs;
        out[i].validity = s->nulls;
        out[i].flags = AURA_IN_NULL_BYTES | (t->types[i].type == AURA_T_BOOL ? AURA_IN_BOOL_BYTES : 0) |
                       (lt_offsets(t->types[i].type) ? AURA_IN_OFFSETS64 : 0);
        if (s->ids) { /* text as ids into the staged dictionary */
            out[i].values = s->ids;
            out[i].offsets = NULL;
            out[i].dict_offsets = s->offs;
            out[i].dict_bytes = s->data;
            out[i].dict_len = s->dn;
            out[i].flags |= AURA_IN_DICT;
        }
    }
}

/* ---- The representation step -------------------------------------------------------------------------- */
/* IEEE half / single / double bits of row j; NaN tests on the bits */
static inline int f32_is_nan(uint32_t b) { return (b & 0x7F800000u) == 0x7F800000u && (b & 0x007FFFFFu); }

/* A float32 as the double the reader narrows back to it: the exact widening, NaN payloads included (a
   hardware conversion would set the quiet bit of a signaling NaN) */
static inline double f32_widen(uint32_t b) {
    double d;
    if (f32_is_nan(b)) {
        uint64_t u = ((uint64_t)(b >> 31) << 63) | (0x7FFULL << 52) | ((uint64_t)(b & 0x007FFFFFu) << 29);
        memcpy(&d, &u, 8);
        return d;
    }
    float f;
    memcpy(&f, &b, 4);
    return (double)f;
}

/* A float32 for a decimal column at 10^s: the exact double ticks / 10^s when the float is on that grid (so
   only values off the float32 decimal grid, -0.0, inf and NaN become exceptions), else its widening */
static inline double f32_for_scale(uint32_t b, double p10) {
    double x = f32_widen(b);
    int64_t tk;
    if (!f32_is_nan(b) && f64_to_ticks(x, p10, &tk)) {
        double back = (double)tk / p10;
        float fb = (float)back;
        uint32_t bb;
        memcpy(&bb, &fb, 4);
        if (bb == b) return back;
    }
    return x;
}

/* Rows of the sample a float32 column's two representations are coded on to compare them */
/* The rows a representation is priced on: four times the planner's sample of the table (16,384 rows of a full
   block, as before the planner's budget followed the table's size; table_rows as plan_auto_impl takes it) */
static int64_t price_sample_rows(int64_t n, int64_t table_rows) {
    int64_t m = 4 * plan_sample_rows(table_rows > n ? table_rows : n);
    return m < n ? m : n;
}

/* Bytes of one column alone (kind, scale, flags, logical type ty) coded as a block of n rows, the predictors
   planned like a table's (table_rows: plan_auto_impl): the price of a representation. vals: doubles (as_f64) or
   int64. -1 on failure. */
static int64_t price_column(const AuraLogical *ty, uint8_t kind, uint8_t scale, uint8_t flags, const void *vals,
                            int as_f64, const uint8_t *nulls, int64_t n, int64_t table_rows) {
    AuraSchema *ps = (AuraSchema *)malloc(sizeof(AuraSchema));
    if (!ps) return -1;
    aura_schema_init(ps);
    ps->ts_column = AURA_TS_NONE;
    ps->block_target = (uint32_t)(n > 0 ? n : 1);
    int idx = aura_schema_add_column(ps, "c", kind, 0, scale, flags, AURA_OP_AUTO, AURA_NO_COLUMN, AURA_NO_COLUMN,
                                     AURA_CTX_AUTO, AURA_NO_COLUMN);
    if (idx < 0) { free(ps); return -1; }
    ps->columns[0].logical = *ty;
    AuraColIn cin = {vals, (flags & AURA_COL_NULLABLE) ? nulls : NULL, (uint8_t)as_f64, NULL};
    BufW out = {0};
    int64_t mn = 0, mx = 0, bytes = -1;
    g_plan_work.rows += (uint64_t)(n > 0 ? n : 0); /* the rows coded below */
    if (plan_auto_impl(ps, n, 0, NULL, &cin, NULL, NULL, NULL, NULL, table_rows, 0) == AURA_OK &&
        encode_block(ps, NULL, NULL, NULL, NULL, n, 0, NULL, &cin, 0, 0, &out, &mn, &mx) == AURA_OK)
        bytes = out.len;
    free(out.data);
    free(ps);
    return bytes;
}

static int plan_float_column(TypedIn *t, uint32_t i, int64_t n, int more, int is_time) {
    const AuraLogical *ty = &t->types[i];
    const TStage *s = &t->st[i];
    TPlan *p = &t->plan[i];
    const int f32 = ty->type == AURA_T_FLOAT32;
    double  *x_own = NULL;
    float   *f_own = NULL;
    uint8_t *skip  = NULL;
    double  *xd    = NULL;
    int64_t *a2    = NULL;
    const double *x = NULL;
    const float  *f = NULL;

    if (n > 0) {
        if (f32) {
            if (((uintptr_t)s->data & 3u) == 0) {
                f = (const float *)s->data;
            } else {
                f_own = (float *)malloc(sizeof(float) * (size_t)n);
                if (!f_own) return AURA_ERR_NOMEM;
                memcpy(f_own, s->data, sizeof(float) * (size_t)n);
                f = f_own;
            }
            for (int64_t r = 0; r < n; r++) {
                if (s->nulls && s->nulls[r]) continue;
                uint32_t b;
                memcpy(&b, s->data + 4 * (size_t)r, 4);
                if (f32_is_nan(b)) { p->has_nan = 1; break; }
            }
            if (s->nulls || p->has_nan) {
                skip = (uint8_t *)malloc((size_t)n);
                if (!skip) { free(f_own); return AURA_ERR_NOMEM; }
                for (int64_t r = 0; r < n; r++) {
                    int nul = s->nulls && s->nulls[r];
                    uint32_t b;
                    memcpy(&b, s->data + 4 * (size_t)r, 4);
                    skip[r] = (uint8_t)(nul || f32_is_nan(b));
                }
            }
        } else {
            if (((uintptr_t)s->data & 7u) == 0) {
                x = (const double *)s->data;
            } else {
                x_own = (double *)malloc(sizeof(double) * (size_t)n);
                if (!x_own) return AURA_ERR_NOMEM;
                memcpy(x_own, s->data, sizeof(double) * (size_t)n);
                x = x_own;
            }
            for (int64_t r = 0; r < n; r++) {
                if (s->nulls && s->nulls[r]) continue;
                if (isnan(x[r])) { p->has_nan = 1; break; }
            }
            if (s->nulls || p->has_nan) {
                skip = (uint8_t *)malloc((size_t)n);
                if (!skip) { free(x_own); return AURA_ERR_NOMEM; }
                for (int64_t r = 0; r < n; r++) {
                    int nul = s->nulls && s->nulls[r];
                    skip[r] = (uint8_t)(nul || isnan(x[r]));
                }
            }
        }
    }

    p->exact_scale = -1;
    int exc_ok = !is_time;
    uint8_t scale = 255;
    int64_t miss = 0;
    if (is_time) {
        scale = 255; /* the time column is stored raw: its block directory min/max stay exact (D10) */
    } else if (p->stated_scale >= 0) {
        scale = (uint8_t)p->stated_scale;
        miss = 1; /* a stated scale keeps every value off its grid as an exception */
    } else if (!f32) {
        scale = n > 0 ? aura_f64_plan_scale(x, skip, n, &miss) : 0;
        if (scale != 255) p->exact_scale = (int16_t)(miss == 0 ? scale : (n > 0 ? aura_f64_decimal_scale(x, skip, n) : 0));
    } else {
        /* float32: the exact decimal scale of the sample, kept only when the coded sample is no larger than
           the coded 32-bit patterns (both planned and coded by the core on the sample; no fitted digit rule) */
        uint8_t s32 = n > 0 ? aura_f32_decimal_scale(f, skip, n) : 0;
        if (s32 != 255 && n > 0) {
            int64_t table_rows = more ? INT64_MAX : n; /* rows follow: a table of unknown size */
            int64_t m = price_sample_rows(n, table_rows);
            xd = (double *)malloc(sizeof(double) * (size_t)(m > 0 ? m : 1));
            a2 = (int64_t *)malloc(sizeof(int64_t) * (size_t)(m > 0 ? m : 1));
            if (!xd || !a2) { free(x_own); free(f_own); free(skip); free(xd); free(a2); return AURA_ERR_NOMEM; }
            for (int64_t r = 0; r < m; r++) {
                uint32_t b;
                memcpy(&b, s->data + 4 * r, 4);
                xd[r] = (s->nulls && s->nulls[r]) ? 0.0 : f32_for_scale(b, P10D[s32]);
                a2[r] = (s->nulls && s->nulls[r]) ? 0 : (int64_t)b;
            }
            uint8_t nul = (s->nulls || more) ? AURA_COL_NULLABLE : 0;
            int64_t c_dec = price_column(ty, AURA_KIND_FLOAT64, s32, (uint8_t)(nul | (p->has_nan ? AURA_COL_EXCEPTIONS : 0)),
                                         xd, 1, s->nulls, m, table_rows);
            int64_t c_bits = price_column(ty, AURA_KIND_INT64, 0, (uint8_t)(nul | AURA_COL_UNSIGNED | AURA_COL_F32), a2, 0,
                                          s->nulls, m, table_rows);
            if (c_dec < 0 || c_bits < 0) { free(x_own); free(f_own); free(skip); free(xd); free(a2); return AURA_ERR_NOMEM; }
            scale = c_dec <= c_bits ? s32 : 255;
        } else if (n == 0) {
            scale = 0;
        }
    }
    if (scale != 255) {
        p->kind = AURA_KIND_FLOAT64;
        p->scale = scale;
        /* NaN, values off the grid, and rows that may follow: exceptions keep each bit for bit */
        if (exc_ok && (miss || more || p->has_nan)) p->flags |= AURA_COL_EXCEPTIONS;
    } else if (f32) {
        p->kind = AURA_KIND_INT64;  /* the 32-bit pattern in an integer lane */
        p->scale = 0;
        p->flags |= AURA_COL_UNSIGNED | AURA_COL_F32;
    } else {
        p->kind = AURA_KIND_FLOAT64;
        p->scale = 255;
    }
    free(x_own); free(f_own); free(skip); free(xd); free(a2);
    return AURA_OK;
}

/* _harmonize_scales: double columns exact at the same decimal scale share one scale, so a predictor across
   them (ask from bid, high from open) can work. The planner may have moved one to a coarser grid with
   exceptions; the others follow when at most 1 value in 16 of each misses that grid, else the group goes back
   to its exact scale. */
static void plan_harmonize(TypedIn *t, int64_t n, int more, int32_t ts) {
    for (uint32_t i = 0; i < t->n; i++) {
        TPlan *pi = &t->plan[i];
        if ((int32_t)i == ts || pi->exact_scale < 0 || pi->exact_scale == 255 || pi->kind != AURA_KIND_FLOAT64 ||
            pi->stated_scale >= 0)
            continue;
        /* the first column of each group handles the group */
        int first = 1, differ = 0;
        uint8_t target = pi->scale;
        for (uint32_t k = 0; k < t->n; k++) {
            TPlan *pk = &t->plan[k];
            if ((int32_t)k == ts || pk->exact_scale != pi->exact_scale || pk->kind != AURA_KIND_FLOAT64 ||
                pk->stated_scale >= 0)
                continue;
            if (k < i) first = 0;
            if (pk->scale != pi->scale) differ = 1;
            if (pk->scale < target) target = pk->scale;
        }
        if (!first || !differ) continue;
        int fits = 1;
        int64_t *miss = (int64_t *)calloc(t->n, sizeof(int64_t));
        if (!miss) return;
        for (uint32_t k = 0; k < t->n && fits; k++) {
            TPlan *pk = &t->plan[k];
            if ((int32_t)k == ts || pk->exact_scale != pi->exact_scale || pk->kind != AURA_KIND_FLOAT64 ||
                pk->stated_scale >= 0)
                continue;
            const TStage *s = &t->st[k];
            int64_t valid = 0, m = 0;
            for (int64_t r = 0; r < n; r++) {
                double x;
                memcpy(&x, s->data + 8 * r, 8);
                if ((s->nulls && s->nulls[r]) || isnan(x)) continue;
                valid++;
                if (!f64_ticks_exact(x, P10D[target])) m++;
            }
            /* DEBT(planner-constant): "1 value in 16" ported from the Python binding's _harmonize_scales
               (design D13); phase 3 replaces it with a priced choice */
            if (m * 16 > valid) fits = 0;
            miss[k] = m;
        }
        for (uint32_t k = 0; k < t->n; k++) {
            TPlan *pk = &t->plan[k];
            if ((int32_t)k == ts || pk->exact_scale != pi->exact_scale || pk->kind != AURA_KIND_FLOAT64 ||
                pk->stated_scale >= 0)
                continue;
            pk->flags &= (uint8_t)~AURA_COL_EXCEPTIONS;
            pk->scale = fits ? target : (uint8_t)pi->exact_scale;
            if ((fits && miss[k]) || more || pk->has_nan) pk->flags |= AURA_COL_EXCEPTIONS;
        }
        free(miss);
    }
}

/* ---- Text stored as numbers (docs/SPEC.md 1.6) ------------------------------------------------------------
   A text column whose values are numbers spelled one way (canonical integers, UUIDs, fixed-width text that
   differs only in digits) is stored as those numbers; the few values that are not keep their text in the
   column's dictionary as exceptions (each value is tested with text_parse, so whatever the plan, every value
   reads back byte for byte). Detection looks at the shape of the sample's values only. */
/* DEBT(planner-constant): a form is taken when at most 1 non-null sample value in TEXT_MISS_DIV misses it (and,
   for a template, a position is a digit position when at least 15 values in 16 hold a digit there): the bound of
   aura_f64_plan_scale's exceptions, reused; phase 3 replaces it with a priced choice */
#define TEXT_MISS_DIV 16

/* Staged row r of a text column (fixed binary: its width, no offsets) */
static inline void stage_text(const TStage *s, uint32_t fw, int64_t r, const uint8_t **p, int64_t *len) {
    if (s->ids) { const int64_t k = s->ids[r]; *p = s->data + s->offs[k]; *len = s->offs[k + 1] - s->offs[k]; }
    else if (s->offs) { *p = s->data + s->offs[r]; *len = s->offs[r + 1] - s->offs[r]; }
    else { *p = s->data + (size_t)r * fw; *len = fw; }
}

/* Distinct values among the staged non-null rows of a text column */
static int64_t text_distinct(const TStage *s, uint32_t fw, int64_t n, int64_t *out) {
    int64_t cap = 64;
    while (cap < 2 * n) cap *= 2;
    int64_t *tab = (int64_t *)malloc(sizeof(int64_t) * (size_t)cap);
    if (!tab) return AURA_ERR_NOMEM;
    memset(tab, 0xFF, sizeof(int64_t) * (size_t)cap);
    uint64_t s0, s1;
    dict_seed_pair(tab, &s0, &s1);
    int64_t nd = 0;
    for (int64_t r = 0; r < n; r++) {
        if (s->nulls && s->nulls[r]) continue;
        const uint8_t *p, *q;
        int64_t len, el;
        stage_text(s, fw, r, &p, &len);
        uint64_t j = dict_hash(len ? p : NULL, len, s0, s1) & (uint64_t)(cap - 1);
        for (;;) {
            int64_t e = tab[j];
            if (e < 0) { tab[j] = r; nd++; break; }
            stage_text(s, fw, e, &q, &el);
            if (el == len && (len == 0 || !memcmp(q, p, (size_t)len))) break;
            j = (j + 1) & (uint64_t)(cap - 1);
        }
    }
    free(tab);
    *out = nd;
    return AURA_OK;
}

/* Non-null staged rows of column i that do not have form c */
static int64_t text_misses(const TStage *s, uint32_t fw, int64_t n, const AuraColumn *c) {
    int64_t miss = 0, v, len;
    uint8_t b16[16];
    const uint8_t *p;
    for (int64_t r = 0; r < n; r++) {
        if (s->nulls && s->nulls[r]) continue;
        stage_text(s, fw, r, &p, &len);
        miss += !text_parse(c, p, len, &v, b16);
    }
    return miss;
}

/* The template layout of the sample: the most common width; a digit position where (almost) every value of that
   width holds a digit (when there are more than 18 such positions, only those where the digit changes); the
   most common byte elsewhere. 0 when there is no layout with a changing digit. */
static int text_template_layout(const TStage *s, uint32_t fw, int64_t n, AuraColumn *c) {
    int64_t wc[65] = {0}, len;
    const uint8_t *p;
    for (int64_t r = 0; r < n; r++) {
        if (s->nulls && s->nulls[r]) continue;
        stage_text(s, fw, r, &p, &len);
        if (len >= 1 && len <= 64) wc[len]++;
    }
    int w = 0;
    for (int k = 1; k <= 64; k++) if (wc[k] > wc[w]) w = k;
    if (w == 0) return 0;
    int64_t (*hist)[256] = calloc((size_t)w, sizeof(*hist));
    if (!hist) return 0;
    int64_t cnt = wc[w];
    for (int64_t r = 0; r < n; r++) {
        if (s->nulls && s->nulls[r]) continue;
        stage_text(s, fw, r, &p, &len);
        if (len != w) continue;
        for (int k = 0; k < w; k++) hist[k][p[k]]++;
    }
    uint8_t digit[64] = {0}, vary[64] = {0}, lit[64];
    int ndig = 0, nvary = 0;
    for (int k = 0; k < w; k++) {
        int64_t d = 0, best = -1;
        int kinds = 0;
        for (int b = 0; b < 256; b++) if (hist[k][b] > best) { best = hist[k][b]; lit[k] = (uint8_t)b; }
        for (int b = '0'; b <= '9'; b++) { d += hist[k][b]; kinds += hist[k][b] > 0; }
        digit[k] = d * TEXT_MISS_DIV >= cnt * (TEXT_MISS_DIV - 1);
        vary[k] = digit[k] && kinds >= 2;
        ndig += digit[k];
        nvary += vary[k];
    }
    free(hist);
    if (nvary == 0) return 0;
    const uint8_t *use = ndig <= 18 ? digit : vary;
    int m = ndig <= 18 ? ndig : nvary;
    if (m > 18) return 0;
    c->text_form = AURA_TEXT_TEMPLATE;
    c->text_arg = (uint8_t)w;
    c->text_ndig = 0;
    for (int k = 0; k < w; k++) {
        c->text_lit[k] = use[k] ? '0' : lit[k];
        if (use[k]) c->text_pos[c->text_ndig++] = (uint8_t)k;
    }
    return 1;
}

/* The text form of text column i (plan fields text_*), or none (the dictionary) */
static int plan_text_column(TypedIn *t, uint32_t i, int64_t n) {
    const TStage *s = &t->st[i];
    TPlan *p = &t->plan[i];
    uint32_t fw = t->types[i].fixed_width;
    int64_t nn = 0;
    for (int64_t r = 0; r < n; r++) nn += !(s->nulls && s->nulls[r]);
    if (nn == 0) return AURA_OK;
    int64_t nd = 0;
    int rc = text_distinct(s, fw, n, &nd);
    if (rc != AURA_OK) return rc;
    /* DEBT(planner-constant): "the dictionary of the sample holds at least a quarter of its non-null rows",
       ported from the Python binding's gate (design 1.1, P-B): below it the dictionary is already the right
       encoding. Phase 3 replaces it with a priced choice */
    if (nd * 4 < nn) return AURA_OK;
    AuraColumn c;
    int64_t lim = nn / TEXT_MISS_DIV, best = -1;
    memset(&c, 0, sizeof(c));
    c.text_form = AURA_TEXT_INT;
    if (text_misses(s, fw, n, &c) <= lim) goto take;
    for (uint8_t sp = AURA_UUID_LOWER; sp <= AURA_UUID_HEX_UPPER; sp++) {
        AuraColumn u;
        memset(&u, 0, sizeof(u));
        u.text_form = AURA_TEXT_UUID;
        u.text_arg = sp;
        int64_t m = text_misses(s, fw, n, &u);
        if (m <= lim && (best < 0 || m < best)) { best = m; c = u; }
    }
    if (best >= 0) goto take;
    memset(&c, 0, sizeof(c));
    if (text_template_layout(s, fw, n, &c) && text_misses(s, fw, n, &c) <= lim) goto take;
    return AURA_OK;
take:
    p->text_form = c.text_form;
    p->text_arg = c.text_arg;
    p->text_ndig = c.text_ndig;
    memcpy(p->text_pos, c.text_pos, sizeof(p->text_pos));
    memcpy(p->text_lit, c.text_lit, sizeof(p->text_lit));
    p->kind = c.text_form == AURA_TEXT_UUID ? AURA_KIND_BYTES16 : AURA_KIND_INT64;
    p->scale = 0;
    p->flags |= AURA_COL_EXCEPTIONS; /* what is not of the form is an exception, in this block or a later one */
    return AURA_OK;
}

/* The plan's text_* fields as a column (for text_parse) */
static void tplan_text(const TPlan *p, AuraColumn *c) {
    memset(c, 0, sizeof(*c));
    c->text_form = p->text_form;
    c->text_arg = p->text_arg;
    c->text_ndig = p->text_ndig;
    memcpy(c->text_pos, p->text_pos, sizeof(c->text_pos));
    memcpy(c->text_lit, p->text_lit, sizeof(c->text_lit));
}

/* Staged column c is a time by its values on its first ns rows (SPEC 7.9 item 1): a TIMESTAMP column; an
   integer or date column that rises (fewer than one fall per two rises between rows); or a float column of finite
   values that never falls, rises at least once and holds a value with a fraction (seconds with fractions; a
   float column of whole numbers that rises in a small table is as likely a price). No nulls in its first n rows. */
static int time_by_values(const TypedIn *t, uint32_t c, int64_t n, int64_t ns) {
    const uint8_t ty = t->types[c].type;
    const TStage *s = &t->st[c];
    if (ty == AURA_T_NULL || n < 1) return 0;
    for (int64_t r = 0; s->nulls && r < n; r++) if (s->nulls[r]) return 0;
    if (ty == AURA_T_TIMESTAMP) return 1;
    if (ns < 2) return 0;
    const uint8_t *dd = s->data;
    if (ty == AURA_T_FLOAT64 || ty == AURA_T_FLOAT32) {
        int up = 0, frac = 0;
        double y = 0.0;
        for (int64_t r = 0; r < ns; r++) {
            double x;
            if (ty == AURA_T_FLOAT64) memcpy(&x, dd + 8 * (size_t)r, 8);
            else { float f; memcpy(&f, dd + 4 * (size_t)r, 4); x = f; }
            if (!isfinite(x) || (r && x < y)) return 0;
            up |= r && x > y;
            frac |= x != floor(x);
            y = x;
        }
        return up && frac;
    }
    if (!(lt_int(ty) || ty == AURA_T_DATE32 || ty == AURA_T_DATE64)) return 0;
    int64_t down = 0, up = 0;
#define MONO_LOOP(T) for (int64_t r = 1; r < ns; r++) { T x, y; memcpy(&x, dd + sizeof(T) * (size_t)r, sizeof(T)); \
                     memcpy(&y, dd + sizeof(T) * (size_t)(r - 1), sizeof(T)); down += x < y; up += x > y; }
    switch (ty) {
    case AURA_T_INT8: MONO_LOOP(int8_t) break;
    case AURA_T_INT16: MONO_LOOP(int16_t) break;
    case AURA_T_INT32: case AURA_T_DATE32: MONO_LOOP(int32_t) break;
    case AURA_T_UINT8: MONO_LOOP(uint8_t) break;
    case AURA_T_UINT16: MONO_LOOP(uint16_t) break;
    case AURA_T_UINT32: MONO_LOOP(uint32_t) break;
    case AURA_T_UINT64: MONO_LOOP(uint64_t) break;
    default: MONO_LOOP(int64_t) break; /* INT64, DATE64 */
    }
#undef MONO_LOOP
    return up > 0 && 2 * down < up;
}

/* A table planned without a time column (none stated, none found by plan_time_column): the columns that would
   qualify if stated, by their values on the first n rows (time_by_values), for aura_writer_suggest */
static void time_note(const TypedIn *t, int64_t n, char *out, size_t cap) {
    size_t p = (size_t)snprintf(out, cap, "none (found: a timestamp column, or an integer or date column named like a "
                                          "time)");
    int k = 0;
    for (uint32_t c = 0; c < t->n && p + 8 < cap; c++) {
        if (!time_by_values(t, c, n, n)) continue;
        p += (size_t)snprintf(out + p, cap - p, "%s'%s'", k++ ? ", " : "; would qualify if stated (ts=): ",
                              t->names[c]);
    }
    if (!k && p + 8 < cap) snprintf(out + p, cap - p, "; no column would qualify (none rises without nulls)");
}

/* The time column (D10): the stated one; else the first timestamp column; else the first integer or date
   column whose name holds a time word (W_TIME, planner.c). -1 for none. */
static int32_t plan_time_column(const TypedIn *t) {
    if (t->flags & AURA_W_NO_TIME) return -1;
    if (t->time_stated >= 0) return t->time_stated;
    for (uint32_t i = 0; i < t->n; i++) if (t->types[i].type == AURA_T_TIMESTAMP) return (int32_t)i;
    for (uint32_t i = 0; i < t->n; i++) {
        uint8_t ty = t->types[i].type;
        if ((lt_int(ty) || ty == AURA_T_DATE32 || ty == AURA_T_DATE64) && name_is_time(t->names[i])) return (int32_t)i;
    }
    return -1;
}

/* Row r of a staged number column as a double, for the order sample; 0 when it has none */
static int stage_number(const TypedIn *t, uint32_t i, int64_t r, double *out) {
    const AuraLogical *ty = &t->types[i];
    const TStage *s = &t->st[i];
    if (s->nulls && s->nulls[r]) return 0;
    if (lt_int(ty->type) || ty->type == AURA_T_TIMESTAMP || ty->type == AURA_T_DATE32 || ty->type == AURA_T_DATE64 ||
        ty->type == AURA_T_TIME32 || ty->type == AURA_T_TIME64 || ty->type == AURA_T_DURATION) {
        int64_t v = in_int(s->data, r, lt_width(ty), ty->type != AURA_T_UINT64 && !(ty->type >= AURA_T_UINT8 && ty->type <= AURA_T_UINT32));
        *out = ty->type == AURA_T_UINT64 ? (double)(uint64_t)v : (double)v;
        return 1;
    }
    if (ty->type == AURA_T_DECIMAL) {
        int64_t lo, hi;
        in_dec(s->data, r, ty->dec_width, &lo, &hi);
        /* a places column (4.7): ticks of the planned places */
        *out = t->plan[i].scale == ty->dec_scale ? (double)lo : (double)join128(lo, hi) / P10D[ty->dec_scale - t->plan[i].scale];
        return 1;
    }
    if (t->plan[i].text_form == AURA_TEXT_INT || t->plan[i].text_form == AURA_TEXT_TEMPLATE) {
        AuraColumn c;
        int64_t v;
        uint8_t b16[16];
        const uint8_t *q;
        int64_t len;
        tplan_text(&t->plan[i], &c);
        stage_text(s, ty->fixed_width, r, &q, &len);
        if (!text_parse(&c, q, len, &v, b16)) return 0;
        *out = (double)v;
        return 1;
    }
    if (ty->type == AURA_T_FLOAT64) { memcpy(out, s->data + 8 * r, 8); return isfinite(*out); }
    if (ty->type == AURA_T_FLOAT32) {
        uint32_t b;
        memcpy(&b, s->data + 4 * r, 4);
        *out = f32_widen(b);
        return isfinite(*out);
    }
    return 0;
}

/* DEBT(planner-constant): the 256-row spread sample, "at most 8 distinct values" for a code, and "within
   1/16 of each other on 3 rows in 4" for one series are ported from the Python binding's _slot_order (design
   D13); phase 3 replaces them with priced choices */
#define ORDER_SAMPLE 256
/* The bytes of staged row r of caller column i (text: its bytes; else its fixed width), or NULL under a null */
static const uint8_t *stage_row(const TypedIn *t, uint32_t i, int64_t r, int64_t *len) {
    const TStage *s = &t->st[i];
    if (t->types[i].type == AURA_T_NULL || (s->nulls && s->nulls[r])) { *len = 0; return NULL; }
    if (s->ids) { const int64_t k = s->ids[r]; *len = s->offs[k + 1] - s->offs[k]; return s->data + s->offs[k]; }
    if (s->offs) { *len = s->offs[r + 1] - s->offs[r]; return s->data + s->offs[r]; }
    uint32_t w = lt_width(&t->types[i]);
    *len = w;
    return s->data + (size_t)r * w;
}

/* The order key of a column among the columns of its tier and series: what its own history costs on the first
   ORDER_SAMPLE + 1 rows, so that a column that is cheap on its own comes first and a costlier one can refer to
   it: for numbers the bits of each step in the column's stored units (ticks at its scale; for raw floats the
   step in units of the last place of the larger value), for other columns the number of rows that differ from
   the row before. A value of the data only, so the order does not depend on the caller's. */
static double order_key(const TypedIn *t, uint32_t i, int64_t n, int tier) {
    int64_t k = n < ORDER_SAMPLE + 1 ? n : ORDER_SAMPLE + 1;
    double key = 0.0;
    if (tier == 1) {
        for (int64_t r = 1; r < k; r++) {
            int64_t la, lb;
            const uint8_t *pa = stage_row(t, i, r - 1, &la), *pb = stage_row(t, i, r, &lb);
            key += (pa == NULL) != (pb == NULL) || la != lb || (pa && memcmp(pa, pb, (size_t)la) != 0);
        }
        return key;
    }
    const TPlan *p = &t->plan[i];
    if (tier == 3) {
        /* raw floats: the larger magnitudes first (a total before its parts, a volume before its share) */
        for (int64_t r = 0; r < k; r++) {
            double a;
            if (stage_number(t, i, r, &a) && a != 0.0) key -= log2(fabs(a));
        }
        return key;
    }
    for (int64_t r = 1; r < k; r++) {
        double a, b;
        if (!stage_number(t, i, r - 1, &a) || !stage_number(t, i, r, &b)) continue;
        double d = fabs(b - a), u;
        if (tier == 3 || p->scale > 18) {
            double m = fabs(a) > fabs(b) ? fabs(a) : fabs(b);
            int ex = 0;
            (void)frexp(m, &ex);
            u = m > 0 ? ldexp(1.0, ex - 53) : 1.0;
        } else {
            u = 1.0 / P10D[p->scale];
        }
        key += log2(1.0 + d / u);
    }
    return key;
}

/* _slot_order: the stored order of the columns, from the data alone (the file keeps each column's position).
   A predictor refers only to earlier columns, so: the time column; booleans, text, 16-byte ids and integer
   codes of a few values (what other columns are predicted under); numbers, a column that lies between others
   of its series (an open, a close) before one that bounds them (a high, a low); raw floats and float bit
   patterns last, so a computed float can refer to every exact column. Ties are broken by order_key, then by
   the caller's order. The planner may still move a column behind another for a relation (5.4). */
static int plan_order(TypedIn *t, int64_t n, int32_t ts) {
    uint32_t nc = t->n;
    int *tier = (int *)calloc(nc, sizeof(int)), *dom = (int *)calloc(nc, sizeof(int));
    double *key = (double *)calloc(nc, sizeof(double));
    double *sv = (double *)malloc(sizeof(double) * nc * ORDER_SAMPLE);
    uint8_t *ok = (uint8_t *)calloc((size_t)nc * ORDER_SAMPLE, 1), *sampled = (uint8_t *)calloc(nc, 1);
    if (!tier || !dom || !sv || !ok || !sampled || !key) {
        free(tier); free(dom); free(sv); free(ok); free(sampled); free(key);
        return AURA_ERR_NOMEM;
    }
    int64_t k = n < ORDER_SAMPLE ? n : ORDER_SAMPLE;
    int64_t rows[ORDER_SAMPLE];
    int64_t nr = 0;
    for (int64_t j = 0; j < k; j++) {  /* evenly spread rows, first and last included, no repeats */
        int64_t r = k > 1 ? j * (n - 1) / (k - 1) : 0;
        if (nr == 0 || rows[nr - 1] != r) rows[nr++] = r;
    }
    for (uint32_t i = 0; i < nc; i++) {
        const TPlan *p = &t->plan[i];
        uint8_t ty = t->types[i].type;
        if ((int32_t)i == ts) { tier[i] = 0; continue; }
        if (p->kind == AURA_KIND_BOOL || p->kind == AURA_KIND_STR || p->kind == AURA_KIND_BYTES16) { tier[i] = 1; continue; }
        int bits = ty == AURA_T_FLOAT16 || (p->flags & AURA_COL_F32) || p->scale == 255;
        tier[i] = bits ? 3 : 2;
        if (bits || (p->has_wide && p->scale == t->types[i].dec_scale) || n == 0) continue;
        int64_t m = 0;
        double *v = sv + (size_t)i * ORDER_SAMPLE;
        uint8_t *o = ok + (size_t)i * ORDER_SAMPLE;
        for (int64_t q = 0; q < nr; q++) { o[q] = (uint8_t)stage_number(t, i, rows[q], &v[q]); m += o[q]; }
        int integer = ty != AURA_T_FLOAT32 && ty != AURA_T_FLOAT64; /* text forms are integers too */
        if (m >= 8 && integer) {
            /* distinct values among the valid sample rows */
            double d[ORDER_SAMPLE];
            int64_t nd = 0;
            for (int64_t q = 0; q < nr && nd <= 8; q++) {
                if (!o[q]) continue;
                int seen = 0;
                for (int64_t z = 0; z < nd && !seen; z++) seen = d[z] == v[q];
                if (!seen) d[nd++] = v[q];
            }
            if (nd <= 8) { tier[i] = 1; continue; } /* an integer code: a side, a venue, a condition */
        }
        sampled[i] = 1;
    }
    /* Dominance relation is symmetric on finite sampled values (stage_number rejects NaN/Inf):
       evaluate each unordered pair (i < j) once and early-exit once columns cross or miss too often. */
    for (uint32_t i = 0; i < nc; i++) {
        if (!sampled[i]) continue;
        for (uint32_t j = i + 1; j < nc; j++) {
            if (!sampled[j] || t->plan[i].scale != t->plan[j].scale) continue;
            const double *a = sv + (size_t)i * ORDER_SAMPLE, *b = sv + (size_t)j * ORDER_SAMPLE;
            const uint8_t *oa = ok + (size_t)i * ORDER_SAMPLE, *ob = ok + (size_t)j * ORDER_SAMPLE;
            int64_t m = 0, near = 0;
            int ge = 1, le = 1;
            for (int64_t q = 0; q < nr; q++) {
                if (!oa[q] || !ob[q]) continue;
                m++;
                double mx = fabs(a[q]) > fabs(b[q]) ? fabs(a[q]) : fabs(b[q]);
                if (fabs(a[q] - b[q]) * 16 <= mx) near++;
                if (!(a[q] >= b[q])) ge = 0;
                if (!(a[q] <= b[q])) le = 0;
                if ((!ge && !le) || (m - near) * 4 > nr) break;
            }
            if (m >= 8 && near * 4 >= m * 3 && (ge || le)) { dom[i]++; dom[j]++; }
        }
    }
    for (uint32_t i = 0; i < nc; i++) if ((int32_t)i != ts) key[i] = order_key(t, i, n, tier[i]);
    /* stable sort by (tier, dom, key, caller index) */
    for (uint32_t i = 0; i < nc; i++) t->perm[i] = i;
    for (uint32_t i = 1; i < nc; i++) {
        uint32_t x = t->perm[i];
        int64_t j = (int64_t)i - 1;
        while (j >= 0) {
            uint32_t y = t->perm[j];
            if (tier[y] < tier[x] || (tier[y] == tier[x] && (dom[y] < dom[x] || (dom[y] == dom[x] && key[y] <= key[x]))))
                break;
            t->perm[j + 1] = y;
            j--;
        }
        t->perm[j + 1] = x;
    }
    free(tier); free(dom); free(sv); free(ok); free(sampled); free(key);
    return AURA_OK;
}

/* A decimal column with a value that leaves int64 at its type's scale, or whose type has more than 18 places: stored
   at each block's own places (4.7) when its values need fewer places than the type has. The scale is the places of
   the sample, which the planner's candidates see. */
static int plan_decimal_places(TypedIn *t, uint32_t i, int64_t n) {
    const AuraLogical *ty = &t->types[i];
    const TStage *s = &t->st[i];
    TPlan *p = &t->plan[i];
    int64_t lo[PLACES_SAMPLE], hi[PLACES_SAMPLE], m = 0;
    for (int64_t q = 0; q < n && q < PLACES_SAMPLE; q++) {
        const int64_t r = places_row(q, n);
        if (s->nulls && s->nulls[r]) continue;
        in_dec(s->data, r, ty->dec_width, &lo[m], &hi[m]);
        m++;
    }
    BlockPlaces bp;
    if (plan_places(lo, hi, m, n, ty->dec_scale, AURA_OP_AUTO, &bp) < 0) return AURA_ERR_NOMEM;
    const int places = bp.p < 18 ? bp.p : 18;
    if (places == ty->dec_scale) return AURA_OK;
    p->scale = (uint8_t)places;
    p->places_fit = bp.fit < 18 ? bp.fit : 18;
    p->flags |= AURA_COL_EXCEPTIONS;
    return AURA_OK;
}

/* Places columns of one type scale get one scale, the largest of theirs, where their values fit: the planner compares
   the ticks of two columns (a high from an open and a close), as plan_harmonize does for doubles. */
static void harmonize_places(TypedIn *t) {
#define IS_PLACES(c) (t->types[c].type == AURA_T_DECIMAL && t->plan[c].scale != t->types[c].dec_scale)
    uint8_t most[77] = {0}; /* by type scale */
    for (uint32_t i = 0; i < t->n; i++)
        if (IS_PLACES(i) && t->plan[i].scale > most[t->types[i].dec_scale]) most[t->types[i].dec_scale] = t->plan[i].scale;
    for (uint32_t i = 0; i < t->n; i++)
        if (IS_PLACES(i) && most[t->types[i].dec_scale] <= t->plan[i].places_fit) t->plan[i].scale = most[t->types[i].dec_scale];
#undef IS_PLACES
}

/* The representation step of caller column i on its first n staged rows (1.5); is_time: it is the time column */
static int plan_column_raw(TypedIn *t, uint32_t i, int64_t n, int more, int is_time) {
    const AuraLogical *ty = &t->types[i];
    TPlan *p = &t->plan[i];
    const TStage *s = &t->st[i];
    memset(p, 0, sizeof(*p));
    p->exact_scale = -1;
    p->stated_scale = t->stated_scale[i];
    /* stated plain, a stated float_expr (it codes raw floats), or no discovery: no scale search, no text form */
    const int plain = t->rel_plain[i] || t->no_discover || t->rel_op[i] == AURA_OP_FLOAT_EXPR;
    if (plain && p->stated_scale < 0) p->stated_scale = 255;
    for (int64_t r = 0; s->nulls && r < n && !p->has_null; r++) p->has_null = s->nulls[r] != 0;
    /* declared not null: never nullable (a null is refused when it comes, typed_check_batch) */
    if ((p->has_null || more || ty->type == AURA_T_NULL) && !ty->not_null) p->flags |= AURA_COL_NULLABLE;
    switch (ty->type) {
    case AURA_T_NULL: case AURA_T_BOOL: p->kind = AURA_KIND_BOOL; break;
    case AURA_T_UINT8: case AURA_T_UINT16: case AURA_T_UINT32: case AURA_T_FLOAT16:
        p->kind = AURA_KIND_INT64;
        p->flags |= AURA_COL_UNSIGNED;
        break;
    case AURA_T_FLOAT32: case AURA_T_FLOAT64: {
        int rc = plan_float_column(t, i, n, more, is_time);
        if (rc != AURA_OK) return rc;
        break;
    }
    case AURA_T_DECIMAL:
        p->kind = AURA_KIND_INT64;
        p->scale = ty->dec_scale;
        for (int64_t r = 0; r < n && !p->has_wide; r++) {
            int64_t lo, hi;
            if ((s->nulls && s->nulls[r]) || ty->dec_width <= 8) continue;
            in_dec(s->data, r, ty->dec_width, &lo, &hi);
            p->has_wide = hi != (lo >> 63);
        }
        /* values beyond int64 (in the sample, or possible later: precision above 18 digits) are exceptions */
        if (p->has_wide || (more && ty->dec_precision > 18)) p->flags |= AURA_COL_EXCEPTIONS;
        if (ty->dec_scale > 0 && (p->has_wide || ty->dec_scale > 18) && !is_time &&
            plan_decimal_places(t, i, n) != AURA_OK) return AURA_ERR_NOMEM;
        break;
    case AURA_T_TIMESTAMP: case AURA_T_DATE32: case AURA_T_DATE64:
        p->kind = AURA_KIND_INT64;
        p->domain = 1;
        break;
    case AURA_T_STRING: case AURA_T_BINARY: case AURA_T_FIXED_BINARY:
        if (ty->type == AURA_T_FIXED_BINARY && ty->fixed_width == 16) { p->kind = AURA_KIND_BYTES16; break; }
        p->kind = AURA_KIND_STR;
        if (!plain && !t->rel_key[i] && plan_text_column(t, i, n) != AURA_OK) return AURA_ERR_NOMEM;
        break;
    case AURA_T_UUID: p->kind = AURA_KIND_BYTES16; break;
    default: p->kind = AURA_KIND_INT64; break; /* integers, times of day, durations */
    }
    if (t->rel_key[i]) p->flags |= AURA_COL_KEY_STATS;
    return AURA_OK;
}

static int plan_column(TypedIn *t, uint32_t i, int64_t n, int more, int is_time) {
    int rc = plan_column_raw(t, i, n, more, is_time);
    return rc == AURA_OK ? AURA_OK : terr(rc, "out of memory");
}

typedef struct {
    TypedIn *t;
    int64_t  n;
    int      more;
    int32_t  ts;
    int64_t  next;
    int      rc;
    PlanWork work;
} PlanColJob;

static void *plan_col_worker(void *arg) {
    PlanColJob *J = (PlanColJob *)arg;
    PlanWork w0 = g_plan_work;
    for (;;) {
        if (__atomic_load_n(&J->rc, __ATOMIC_RELAXED) != AURA_OK) break;
        int64_t i = __atomic_fetch_add(&J->next, 1, __ATOMIC_RELAXED);
        if (i >= (int64_t)J->t->n) break;
        int rc = plan_column_raw(J->t, (uint32_t)i, J->n, J->more, (int32_t)i == J->ts);
        if (rc != AURA_OK) {
            int ok = AURA_OK;
            __atomic_compare_exchange_n(&J->rc, &ok, rc, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            break;
        }
    }
    __atomic_fetch_add(&J->work.screened,  g_plan_work.screened  - w0.screened,  __ATOMIC_RELAXED);
    __atomic_fetch_add(&J->work.estimated, g_plan_work.estimated - w0.estimated, __ATOMIC_RELAXED);
    __atomic_fetch_add(&J->work.priced,    g_plan_work.priced    - w0.priced,    __ATOMIC_RELAXED);
    __atomic_fetch_add(&J->work.rows,      g_plan_work.rows      - w0.rows,      __ATOMIC_RELAXED);
    g_plan_work = w0;
    return NULL;
}

/* A saved plan on the first n staged rows: how each column is stored comes from the plan. Only the two flags that
   keep every value whatever the data is are widened from the rows (nulls; values off a decimal grid or beyond
   int64): on the data the plan was made from they are the plan's own, so the file is the same, byte for byte */
/* Caller column c planned as the saved plan's column pc says (kind, scale, flags, text form) on its first n staged
   rows: a value off the plan's decimal grid becomes an exception */
static void saved_column_plan(TypedIn *t, uint32_t c, const AuraColumn *pc, int64_t n, int more) {
    const AuraLogical *ty = &t->types[c];
    const TStage *s = &t->st[c];
    TPlan *p = &t->plan[c];
    memset(p, 0, sizeof(*p));
    p->exact_scale = -1;
    p->stated_scale = -1;
    for (int64_t r = 0; s->nulls && r < n && !p->has_null; r++) p->has_null = s->nulls[r] != 0;
    p->kind = pc->phys_kind;
    p->scale = pc->scale;
    p->flags = pc->column_flags;
    p->text_form = pc->text_form;
    p->text_arg = pc->text_arg;
    p->text_ndig = pc->text_ndig;
    memcpy(p->text_pos, pc->text_pos, sizeof(p->text_pos));
    memcpy(p->text_lit, pc->text_lit, sizeof(p->text_lit));
    if ((p->has_null || more || ty->type == AURA_T_NULL) && !ty->not_null) p->flags |= AURA_COL_NULLABLE;
    else if (ty->not_null) p->flags &= (uint8_t)~AURA_COL_NULLABLE;
    int exc = 0;
    if (p->kind == AURA_KIND_FLOAT64 && p->scale != 255) {
        const double p10 = P10D[p->scale];
        const int f32 = ty->type == AURA_T_FLOAT32;
        exc = more;
        for (int64_t r = 0; r < n && !exc; r++) {
            if (s->nulls && s->nulls[r]) continue;
            double x;
            if (f32) {
                uint32_t b;
                memcpy(&b, s->data + 4 * r, 4);
                if (f32_is_nan(b)) { exc = 1; break; }
                x = f32_for_scale(b, p10);
            } else {
                memcpy(&x, s->data + 8 * r, 8);
            }
            exc = isnan(x) || !f64_ticks_exact(x, p10);
        }
    } else if (ty->type == AURA_T_DECIMAL) {
        exc = more && ty->dec_precision > 18;
        for (int64_t r = 0; r < n && !exc && ty->dec_width > 8; r++) {
            int64_t lo, hi;
            if (s->nulls && s->nulls[r]) continue;
            in_dec(s->data, r, ty->dec_width, &lo, &hi);
            exc = hi != (lo >> 63);
        }
    }
    if (exc) {
        p->flags |= AURA_COL_EXCEPTIONS;
        p->flags &= (uint8_t)~(AURA_COL_OMIT_WHEN_ZERO | AURA_COL_SHIFT_M1); /* an omit column reads ticks (3.4) */
    }
}

static int saved_plan_columns(TypedIn *t, int64_t n, int more) {
    const AuraSchema *sv = t->saved;
    for (uint32_t c = 0; c < t->n; c++) saved_column_plan(t, c, &sv->columns[t->saved_at[c]], n, more);
    for (uint32_t c = 0; c < t->n; c++) t->perm[t->saved_at[c]] = c;
    return AURA_OK;
}

/* Stated predictors: every column after the columns it is predicted from (the order otherwise kept) */
static int stated_order(TypedIn *t) {
    uint32_t nc = t->n;
    int any = 0;
    for (uint32_t c = 0; c < nc; c++) any |= t->rel_op[c] >= 0 && (t->rel_a[c] >= 0 || t->rel_b[c] >= 0);
    if (!any) return AURA_OK;
    uint32_t *out = (uint32_t *)malloc(sizeof(uint32_t) * nc), *stack = (uint32_t *)malloc(sizeof(uint32_t) * nc * 3);
    uint8_t *done = (uint8_t *)calloc(nc, 1);
    if (!out || !stack || !done) { free(out); free(stack); free(done); return AURA_ERR_NOMEM; }
    uint32_t k = 0;
    for (uint32_t j = 0; j < nc; j++) {
        /* depth first from perm[j]: a column is emitted once its references are (no circle: stated_check) */
        uint32_t top = 0;
        stack[top++] = t->perm[j];
        while (top) {
            uint32_t x = stack[top - 1];
            if (done[x]) { top--; continue; }
            int32_t a = t->rel_op[x] >= 0 ? t->rel_a[x] : -1, b = t->rel_op[x] >= 0 ? t->rel_b[x] : -1;
            if (a >= 0 && !done[a]) { stack[top++] = (uint32_t)a; continue; }
            if (b >= 0 && !done[b]) { stack[top++] = (uint32_t)b; continue; }
            done[x] = 1;
            out[k++] = x;
            top--;
        }
    }
    memcpy(t->perm, out, sizeof(uint32_t) * nc);
    free(out); free(stack); free(done);
    return AURA_OK;
}

/* Whether a decimal in rows [n, rows) leaves int64: the rows held beyond the plan sample. The column is then a places
   column (4.7), as when such a value is in the sample */
static int wide_later(const AuraArrayIn *a, const AuraLogical *ty, int64_t n, int64_t rows) {
    if (ty->type != AURA_T_DECIMAL || !ty->dec_scale || ty->dec_scale > 18 || ty->dec_width <= 8 || ty->dec_precision <= 18) return 0;
    for (int64_t j = a->offset + n; j < a->offset + rows; j++) {
        int64_t lo, hi;
        in_dec(a->values, j, ty->dec_width, &lo, &hi);
        if (hi != (lo >> 63) && !in_null(a, j)) return 1;
    }
    return 0;
}

/* Make the plan from the first n staged rows (the plan sample); `more`: rows beyond them may follow (D3). cols: the
   `rows` rows held (typed_hold_rows), the sample first */
static int typed_plan(AuraWriter *w, int64_t n, int more, const AuraArrayIn *cols, int64_t rows) {
    TypedIn *t = w->typed;
    const AuraSchema *sv = t->saved;
    int32_t ts = -1;
    int rc;
    if (sv) {
        if ((rc = saved_plan_columns(t, n, more)) != AURA_OK) return rc;
        if (sv->ts_column >= 0) ts = (int32_t)t->perm[sv->ts_column];
    } else {
        ts = plan_time_column(t);
        if (ts < 0 && !(t->flags & AURA_W_NO_TIME)) time_note(t, n, w->time_note, sizeof w->time_note);
        int n_exp = 0;
        for (uint32_t i = 0; i < t->n; i++) {
            uint8_t ty = t->types[i].type;
            if (ty == AURA_T_FLOAT32 || ty == AURA_T_FLOAT64 || ty == AURA_T_DECIMAL ||
                ((ty == AURA_T_STRING || ty == AURA_T_BINARY || ty == AURA_T_FIXED_BINARY) &&
                 !t->rel_plain[i] && !t->no_discover && !t->rel_key[i]))
                n_exp++;
        }
        if (n_exp >= 2 && n > 0) {
            PlanColJob J = {t, n, more, ts, 0, AURA_OK, {0, 0, 0, 0}};
            run_pool_job(plan_col_worker, &J, (int64_t)t->n, 0);
            g_plan_work.screened  += J.work.screened;
            g_plan_work.estimated += J.work.estimated;
            g_plan_work.priced    += J.work.priced;
            g_plan_work.rows      += J.work.rows;
            if (J.rc != AURA_OK) return terr(J.rc, "out of memory");
        } else {
            for (uint32_t i = 0; i < t->n; i++) {
                rc = plan_column(t, i, n, more, (int32_t)i == ts);
                if (rc != AURA_OK) return rc;
            }
        }
        for (uint32_t i = 0; i < t->n; i++) {
            if (!t->plan[i].has_wide && (int32_t)i != ts && wide_later(&cols[i], &t->types[i], n, rows) &&
                plan_decimal_places(t, i, n) != AURA_OK) return terr(AURA_ERR_NOMEM, "out of memory");
        }
        if (ts >= 0) {
            uint8_t ty = t->types[ts].type;
            if (t->plan[ts].flags & AURA_COL_EXCEPTIONS)
                return terr(AURA_ERR_SCHEMA, "the time column '%s' cannot take values beyond int64", t->names[ts]);
            if (ty == AURA_T_DECIMAL) return terr(AURA_ERR_SCHEMA, "the time column '%s' cannot be a decimal", t->names[ts]);
            t->plan[ts].domain = 1;
        }
        if (t->no_discover) {
            for (uint32_t i = 0; i < t->n; i++) t->perm[i] = i; /* the caller's order */
        } else {
            plan_harmonize(t, n, more, ts);
            harmonize_places(t);
            rc = plan_order(t, n, ts);
            if (rc != AURA_OK) return terr(rc, "out of memory");
        }
        if (stated_order(t) != AURA_OK) return terr(AURA_ERR_NOMEM, "out of memory");
    }

    /* The container writer's schema: the columns in stored order, each with its caller position and type */
    AuraSchema *sc = &w->schema;
    aura_schema_init(sc);
    sc->block_target = t->block_rows;
    sc->profile = t->profile;
    sc->ts_column = AURA_TS_NONE;
    uint32_t *at = (uint32_t *)malloc(sizeof(uint32_t) * t->n); /* caller column -> stored column */
    free(w->stated);
    w->stated = (uint8_t *)calloc(t->n, 1);
    if (!at || !w->stated) { free(at); return terr(AURA_ERR_NOMEM, "out of memory"); }
    for (uint32_t j = 0; j < t->n; j++) at[t->perm[j]] = j;
    for (uint32_t j = 0; j < t->n; j++) {
        uint32_t c = t->perm[j];
        const TPlan *p = &t->plan[c];
        int idx = aura_schema_add_column(sc, t->names[c], p->kind, 0, p->scale, p->flags, AURA_OP_AUTO, AURA_NO_COLUMN,
                                         AURA_NO_COLUMN, AURA_CTX_AUTO, AURA_NO_COLUMN);
        if (idx < 0) { free(at); return terr(AURA_ERR_SCHEMA, "column '%s' cannot be added", t->names[c]); }
        AuraColumn *col = &sc->columns[idx];
        col->logical = t->types[c];
        col->text_form = p->text_form;
        col->text_arg = p->text_arg;
        col->text_ndig = p->text_ndig;
        memcpy(col->text_pos, p->text_pos, sizeof(col->text_pos));
        memcpy(col->text_lit, p->text_lit, sizeof(col->text_lit));
        col->position = c;
        col->unit_domain = p->domain;
        if ((int32_t)c == ts) sc->ts_column = idx;
        if (sv) { /* the plan's predictor, references, context and omit condition (the same stored places) */
            const AuraColumn *pc = &sv->columns[j];
            col->pred_op = pc->pred_op;
            col->pred_param = pc->pred_param;
            col->ref_a = pc->ref_a;
            col->ref_b = pc->ref_b;
            col->ctx_mode = pc->ctx_mode;
            col->ctx_column = pc->ctx_column;
            col->cond_column = (p->flags & AURA_COL_OMIT_WHEN_ZERO) ? pc->cond_column : (uint16_t)AURA_NO_COLUMN;
        } else if (t->rel_op[c] >= 0) { /* a stated predictor: taken as given; the planner chooses its form and context */
            col->pred_op = (uint8_t)t->rel_op[c];
            col->ref_a = t->rel_a[c] >= 0 ? (uint16_t)at[t->rel_a[c]] : (uint16_t)AURA_NO_COLUMN;
            col->ref_b = t->rel_b[c] >= 0 ? (uint16_t)at[t->rel_b[c]] : (uint16_t)AURA_NO_COLUMN;
            if (p->kind == AURA_KIND_BYTES16) col->ctx_mode = AURA_CTX_NONE;
            else w->stated[idx] = 1;
        } else if (t->rel_plain[c] || t->no_discover) {
            col->pred_op = AURA_OP_RAW;
            col->ctx_mode = AURA_CTX_NONE;
        }
    }
    free(at);
    rc = validate_schema(sc);
    if (rc != AURA_OK) {
        if (sv) return terr(AURA_ERR_PLAN, "the saved plan cannot store this table (its columns do not form a valid schema with "
                            "the table's nulls and values)");
        for (uint32_t c = 0; c < t->n; c++)
            if (t->rel_op[c] >= 0)
                return terr(AURA_ERR_PLAN, "the stated predictors do not fit the table as it is stored (first stated column: "
                            "'%s', predictor %s); docs/SPEC.md 3.4 has the rules", t->names[c],
                            aura_code_name(AURA_NAME_PRED, t->rel_op[c]));
        return terr(rc, "internal error: the planned columns do not form a valid schema");
    }
    for (uint32_t m = 0; m < t->nmeta; m++) {
        rc = aura_writer_set_meta(w, t->meta[m].key, t->meta[m].value, t->meta[m].value_len);
        if (rc != AURA_OK) return terr(rc, "metadata key '%s' cannot be stored", t->meta[m].key);
    }
    t->planned = 1;
    return AURA_OK;
}

/* ---- Conversion to the container writer's lanes ------------------------------------------------------- */
/* Intern rows [j0, j0 + n) of a text column into the dictionary of inner column `ic`, in row order (first-seen
   ids whatever the input layout), writing their ids (0 under nulls) to ids */
static int typed_intern(AuraWriter *w, uint32_t ic, const AuraArrayIn *a, const AuraLogical *ty, int64_t j0,
                        int64_t n, int32_t *ids) {
    TypedIn *t = w->typed;
    if (a->flags & AURA_IN_DICT) {
        /* the dictionary entries the rows use, in the order of their first row */
        /* tx_map is all zeros between calls (the entries a call sets are cleared at its end), so a large dictionary
           given with every batch costs its used entries, not its size */
        const int64_t had = t->tx_map_cap;
        if (grow((void **)&t->tx_map, &t->tx_map_cap, a->dict_len + 1, sizeof(int64_t)) != AURA_OK) return AURA_ERR_NOMEM;
        if (t->tx_map_cap > had) memset(t->tx_map + had, 0, sizeof(int64_t) * (size_t)(t->tx_map_cap - had));
        int64_t used = 0, bytes = 0;
        for (int64_t r = 0; r < n; r++) {
            if (in_null(a, j0 + r)) continue;
            int32_t k;
            memcpy(&k, (const uint8_t *)a->values + 4 * (size_t)(j0 + r), 4);
            if (t->tx_map[k]) continue;
            t->tx_map[k] = -(++used); /* order of first use, resolved to ids below */
            const uint8_t *p;
            int64_t len;
            in_text(a, ty, j0 + r, &p, &len);
            bytes += len;
        }
        if (grow((void **)&t->tx_offs, &t->tx_cap, used + 1, sizeof(int64_t)) != AURA_OK ||
            grow((void **)&t->tx_bytes, &t->tx_bytes_cap, bytes + 1, 1) != AURA_OK) return AURA_ERR_NOMEM;
        if (grow((void **)&t->tx_ids, &t->tx_ids_cap, used + 1, sizeof(int32_t)) != AURA_OK) return AURA_ERR_NOMEM;
        t->tx_offs[0] = 0;
        int64_t q = 0, pos = 0;
        for (int64_t r = 0; r < n && q < used; r++) {
            if (in_null(a, j0 + r)) continue;
            int32_t k;
            memcpy(&k, (const uint8_t *)a->values + 4 * (size_t)(j0 + r), 4);
            if (t->tx_map[k] != -(q + 1)) continue;
            const uint8_t *p;
            int64_t len;
            in_text(a, ty, j0 + r, &p, &len);
            if (len) memcpy(t->tx_bytes + pos, p, (size_t)len);
            pos += len;
            t->tx_offs[++q] = pos;
        }
        int rc = used ? aura_writer_intern(w, ic, t->tx_bytes, t->tx_offs, used, t->tx_ids) : AURA_OK;
        if (rc != AURA_OK) return rc;
        for (int64_t r = 0; r < n; r++) {
            if (in_null(a, j0 + r)) { ids[r] = 0; continue; }
            int32_t k;
            memcpy(&k, (const uint8_t *)a->values + 4 * (size_t)(j0 + r), 4);
            ids[r] = t->tx_ids[-t->tx_map[k] - 1];
        }
        for (int64_t r = 0; r < n; r++) {
            if (in_null(a, j0 + r)) continue;
            int32_t k;
            memcpy(&k, (const uint8_t *)a->values + 4 * (size_t)(j0 + r), 4);
            t->tx_map[k] = 0;
        }
        return AURA_OK;
    }
    /* offsets or fixed width: runs of rows without nulls are contiguous bytes */
    int64_t r = 0;
    while (r < n) {
        if (in_null(a, j0 + r)) { ids[r++] = 0; continue; }
        int64_t e = r;
        while (e < n && !in_null(a, j0 + e)) e++;
        if (grow((void **)&t->tx_offs, &t->tx_cap, e - r + 1, sizeof(int64_t)) != AURA_OK) return AURA_ERR_NOMEM;
        const uint8_t *base = NULL;
        t->tx_offs[0] = 0;
        if (ty->type == AURA_T_FIXED_BINARY) {
            const int64_t fw = ty->fixed_width;
            base = a->values ? (const uint8_t *)a->values + (size_t)(j0 + r) * (size_t)fw : NULL;
            for (int64_t q = 0; q < e - r; q++) t->tx_offs[q + 1] = (q + 1) * fw;
        } else if (a->flags & AURA_IN_OFFSETS64) {
            const uint8_t *ob = (const uint8_t *)a->offsets + 8 * (size_t)(j0 + r);
            int64_t o0;
            memcpy(&o0, ob, 8);
            base = a->values ? (const uint8_t *)a->values + o0 : NULL;
            for (int64_t q = 0; q < e - r; q++) {
                int64_t oq;
                memcpy(&oq, ob + 8 * (size_t)(q + 1), 8);
                t->tx_offs[q + 1] = oq - o0;
            }
        } else {
            const uint8_t *ob = (const uint8_t *)a->offsets + 4 * (size_t)(j0 + r);
            int32_t o0;
            memcpy(&o0, ob, 4);
            base = a->values ? (const uint8_t *)a->values + o0 : NULL;
            for (int64_t q = 0; q < e - r; q++) {
                int32_t oq;
                memcpy(&oq, ob + 4 * (size_t)(q + 1), 4);
                t->tx_offs[q + 1] = (int64_t)oq - (int64_t)o0;
            }
        }
        int rc = aura_writer_intern(w, ic, base ? base : (const uint8_t *)"", t->tx_offs, e - r, ids + r);
        if (rc != AURA_OK) return rc;
        r = e;
    }
    return AURA_OK;
}

/* Ensure per-column conversion buffers hold the required size (lazily allocated at exact element width) */
static inline int cv_ensure_buf(TypedIn *t, uint32_t j, size_t bytes) {
    if (bytes < 1) bytes = 1;
    if (bytes <= t->cv_bcap[j]) return AURA_OK;
    void *nb = realloc(t->cv_buf[j], bytes);
    if (!nb) return AURA_ERR_NOMEM;
    t->cv_buf[j] = nb;
    t->cv_bcap[j] = bytes;
    return AURA_OK;
}
static inline int cv_ensure_null(TypedIn *t, uint32_t j, int64_t n) {
    if (n < 1) n = 1;
    if (n <= t->cv_ncap[j]) return AURA_OK;
    uint8_t *nn = (uint8_t *)realloc(t->cv_null[j], (size_t)n);
    if (!nn) return AURA_ERR_NOMEM;
    t->cv_null[j] = nn;
    t->cv_ncap[j] = n;
    return AURA_OK;
}
static inline int cv_ensure_hi(TypedIn *t, uint32_t j, int64_t n) {
    if (n < 1) n = 1;
    if (n <= t->cv_hcap[j]) return AURA_OK;
    int64_t *nh = (int64_t *)realloc(t->cv_hi[j], sizeof(int64_t) * (size_t)n);
    if (!nh) return AURA_ERR_NOMEM;
    t->cv_hi[j] = nh;
    t->cv_hcap[j] = n;
    return AURA_OK;
}

/* Rows [j0, j0 + n) of a text column with a text form to inner column ic's lane (int64 or 16 bytes) and
   exception words (cv_hi: 0, or id + 1 of the row's text interned in the column's dictionary) */
static int typed_text_form(AuraWriter *w, uint32_t ic, const AuraArrayIn *a, const AuraLogical *ty, int64_t j0,
                           int64_t n, const uint8_t *nl) {
    TypedIn *t = w->typed;
    const AuraColumn *sl = &w->schema.columns[ic];
    int uuid = sl->text_form == AURA_TEXT_UUID;
    if (cv_ensure_buf(t, ic, (uuid ? 16u : 8u) * (size_t)(n ? n : 1)) != AURA_OK ||
        cv_ensure_hi(t, ic, n) != AURA_OK)
        return AURA_ERR_NOMEM;
    int64_t *hw = t->cv_hi[ic];
    int64_t *o = (int64_t *)t->cv_buf[ic];
    uint8_t *o16 = (uint8_t *)t->cv_buf[ic];
    for (int64_t r = 0; r < n; r++) {
        hw[r] = 0;
        if (nl && nl[r]) {
            if (uuid) memset(o16 + 16 * r, 0, 16); else o[r] = 0;
            continue;
        }
        const uint8_t *p;
        int64_t len, v = 0;
        uint8_t b16[16];
        in_text(a, ty, j0 + r, &p, &len);
        if (text_parse(sl, p, len, &v, b16)) {
            if (uuid) { memcpy(o16 + 16 * r, b16, 16); memcpy(t->tf_prev16[ic], b16, 16); }
            else { o[r] = v; t->tf_prev[ic] = v; }
            continue;
        }
        /* not of the form: an exception, its text in the dictionary; the lane repeats the last value */
        int64_t offs[2] = {0, len};
        int32_t id;
        int rc = aura_writer_intern(w, ic, len ? p : (const uint8_t *)"", offs, 1, &id);
        if (rc != AURA_OK) return rc;
        hw[r] = (int64_t)id + 1;
        if (uuid) memcpy(o16 + 16 * r, t->tf_prev16[ic], 16); else o[r] = t->tf_prev[ic];
    }
    return AURA_OK;
}

/* Ensure the per-column conversion slot arrays hold ncols columns; actual column buffers are allocated lazily
   at their exact element width on first non-borrowed use. */
static int cv_reserve(TypedIn *t, uint32_t ncols, int64_t n) {
    if (ncols == 0) return AURA_OK;
    if (n < 1) n = 1;
    if (ncols > t->cv_cols) {
        void **nb = (void **)calloc(ncols, sizeof(void *));
        size_t *nbc = (size_t *)calloc(ncols, sizeof(size_t));
        uint8_t **nn = (uint8_t **)calloc(ncols, sizeof(uint8_t *));
        int64_t *nnc = (int64_t *)calloc(ncols, sizeof(int64_t));
        int64_t **nh = (int64_t **)calloc(ncols, sizeof(int64_t *));
        int64_t *nhc = (int64_t *)calloc(ncols, sizeof(int64_t));
        int64_t *np = (int64_t *)calloc(ncols, sizeof(int64_t));
        uint8_t (*np16)[16] = (uint8_t (*)[16])calloc(ncols, 16);
        if (!nb || !nbc || !nn || !nnc || !nh || !nhc || !np || !np16) {
            free(nb); free(nbc); free(nn); free(nnc); free(nh); free(nhc); free(np); free(np16);
            return AURA_ERR_NOMEM;
        }
        for (uint32_t j = 0; j < t->cv_cols; j++) {
            nb[j] = t->cv_buf[j]; nbc[j] = t->cv_bcap[j];
            nn[j] = t->cv_null[j]; nnc[j] = t->cv_ncap[j];
            nh[j] = t->cv_hi[j]; nhc[j] = t->cv_hcap[j];
            np[j] = t->tf_prev[j]; memcpy(np16[j], t->tf_prev16[j], 16);
        }
        free(t->cv_buf); free(t->cv_bcap); free(t->cv_null); free(t->cv_ncap);
        free(t->cv_hi); free(t->cv_hcap); free(t->tf_prev); free(t->tf_prev16);
        t->cv_buf = nb; t->cv_bcap = nbc; t->cv_null = nn; t->cv_ncap = nnc;
        t->cv_hi = nh; t->cv_hcap = nhc; t->tf_prev = np; t->tf_prev16 = np16;
        t->cv_cols = ncols;
    }
    if (n > t->cv_cap) t->cv_cap = n;
    return AURA_OK;
}

/* Rows [j0, j0 + n) of caller array a (type ty, named nm) to inner column j's lane in cin[j].
   When allow_borrow is set, contiguous aligned non-null native columns are handed over zero-copy. */
static int convert_column_ex(AuraWriter *w, uint32_t j, const AuraArrayIn *a, const AuraLogical *ty, const char *nm,
                             int64_t j0, int64_t n, int64_t r0, AuraColIn *cin, int allow_borrow) {
    TypedIn *t = w->typed;
    const AuraColumn *sl = &w->schema.columns[j];
    uint8_t *nl = NULL;
    int any_null = 0, rc = AURA_OK;
    if (ty->type == AURA_T_NULL) {
        if (cv_ensure_null(t, j, n) != AURA_OK || cv_ensure_buf(t, j, (size_t)(n ? n : 1)) != AURA_OK)
            return AURA_ERR_NOMEM;
        nl = t->cv_null[j];
        if (n) memset(nl, 1, (size_t)n);
        if (n) memset(t->cv_buf[j], 0, (size_t)n);
        cin[j].nulls = n ? nl : NULL;
        cin[j].data = t->cv_buf[j];
        return AURA_OK;
    }
    if (a->validity && n > 0) {
        if (cv_ensure_null(t, j, n) != AURA_OK) return AURA_ERR_NOMEM;
        nl = t->cv_null[j];
        for (int64_t r = 0; r < n; r++) { nl[r] = (uint8_t)in_null(a, j0 + r); any_null |= nl[r]; }
        if (!any_null) nl = NULL;
    }
    cin[j].nulls = any_null ? nl : NULL;
    if (sl->text_form) {
        rc = typed_text_form(w, j, a, ty, j0, n, nl);
        if (rc != AURA_OK) return rc == AURA_ERR_IO ? rc : terr(rc, "column '%s': cannot add its strings", nm);
        cin[j].data = t->cv_buf[j];
        cin[j].hi = t->cv_hi[j];
        return AURA_OK;
    }
    if (sl->phys_kind == AURA_KIND_BOOL) {
        if (cv_ensure_buf(t, j, (size_t)(n ? n : 1)) != AURA_OK) return AURA_ERR_NOMEM;
        uint8_t *o = (uint8_t *)t->cv_buf[j];
        if (!any_null) {
            for (int64_t r = 0; r < n; r++) o[r] = (uint8_t)in_bool(a, j0 + r);
        } else {
            for (int64_t r = 0; r < n; r++) o[r] = (uint8_t)(!nl[r] && in_bool(a, j0 + r));
        }
        cin[j].data = o;
    } else if (sl->phys_kind == AURA_KIND_BYTES16) {
        if (allow_borrow && !any_null && a->values) {
            cin[j].data = (const uint8_t *)a->values + 16 * (size_t)j0;
        } else {
            if (cv_ensure_buf(t, j, 16u * (size_t)(n ? n : 1)) != AURA_OK) return AURA_ERR_NOMEM;
            uint8_t *o = (uint8_t *)t->cv_buf[j];
            if (n) memcpy(o, (const uint8_t *)a->values + 16 * (size_t)j0, 16 * (size_t)n);
            for (int64_t r = 0; any_null && r < n; r++) if (nl[r]) memset(o + 16 * r, 0, 16);
            cin[j].data = o;
        }
    } else if (sl->phys_kind == AURA_KIND_STR) {
        if (cv_ensure_buf(t, j, 4u * (size_t)(n ? n : 1)) != AURA_OK) return AURA_ERR_NOMEM;
        rc = typed_intern(w, j, a, ty, j0, n, (int32_t *)t->cv_buf[j]);
        if (rc != AURA_OK) return rc == AURA_ERR_IO ? rc : terr(rc, "column '%s': cannot add its strings", nm);
        cin[j].data = t->cv_buf[j];
    } else if (sl->phys_kind == AURA_KIND_FLOAT64 && sl->scale != 255) {
        double p10 = P10D[sl->scale];
        int f32 = ty->type == AURA_T_FLOAT32;
        int check_exact = !(sl->column_flags & AURA_COL_EXCEPTIONS) && (!t->book || t->stream);
        if (!f32 && allow_borrow && !any_null && a->values && (((uintptr_t)a->values & 7u) == 0)) {
            const double *src = (const double *)a->values + j0;
            if (check_exact) {
                for (int64_t r = 0; r < n; r++) {
                    if (!f64_ticks_exact(src[r], p10))
                        return terr(AURA_ERR_OVERFLOW, "internal error: column '%s' row %lld is not exact at %u decimals",
                                    nm, (long long)(r0 + r), sl->scale);
                }
            }
            cin[j].data = src;
            cin[j].input_is_f64 = 1;
            return AURA_OK;
        }
        if (cv_ensure_buf(t, j, 8u * (size_t)(n ? n : 1)) != AURA_OK) return AURA_ERR_NOMEM;
        double *o = (double *)t->cv_buf[j];
        for (int64_t r = 0; r < n; r++) {
            if (any_null && nl[r]) { o[r] = 0.0; continue; }
            if (f32) {
                uint32_t b;
                memcpy(&b, (const uint8_t *)a->values + 4 * (size_t)(j0 + r), 4);
                o[r] = f32_for_scale(b, p10);
            } else {
                memcpy(&o[r], (const uint8_t *)a->values + 8 * (size_t)(j0 + r), 8);
            }
            /* without exceptions every value was seen by the plan and is exact; never round one (a book planned every
               row of the column: its plan has seen each value already) */
            if (check_exact && !f64_ticks_exact(o[r], p10))
                return terr(AURA_ERR_OVERFLOW, "internal error: column '%s' row %lld is not exact at %u decimals",
                            nm, (long long)(r0 + r), sl->scale);
        }
        cin[j].data = o;
        cin[j].input_is_f64 = 1;
    } else if (ty->type == AURA_T_DECIMAL) {
        if (cv_ensure_buf(t, j, 8u * (size_t)(n ? n : 1)) != AURA_OK) return AURA_ERR_NOMEM;
        int64_t *o = (int64_t *)t->cv_buf[j];
        int wide = 0;
        for (int64_t r = 0; r < n; r++) {
            int64_t lo = 0, hi = 0;
            if (!(any_null && nl[r])) in_dec(a->values, j0 + r, ty->dec_width, &lo, &hi);
            o[r] = lo;
            if (hi != (lo >> 63)) {
                if (!wide) {
                    if (cv_ensure_hi(t, j, n) != AURA_OK) return AURA_ERR_NOMEM;
                    for (int64_t q = 0; q < r; q++) t->cv_hi[j][q] = o[q] >> 63;
                    wide = 1;
                }
            }
            if (wide) t->cv_hi[j][r] = hi;
        }
        if (wide && !(sl->column_flags & AURA_COL_EXCEPTIONS))
            return terr(AURA_ERR_OVERFLOW, "column '%s': a decimal value beyond int64 in a column of precision %u", nm,
                        ty->dec_precision);
        cin[j].data = o;
        cin[j].hi = wide ? t->cv_hi[j] : NULL;
    } else {
        /* an int64 lane: integers, times, float16 / float32 bit patterns, raw double bits */
        uint32_t wd = lt_width(ty);
        if (wd == 8 && allow_borrow && !any_null && a->values && (((uintptr_t)a->values & 7u) == 0)) {
            cin[j].data = (const uint8_t *)a->values + 8 * (size_t)j0;
            return AURA_OK;
        }
        if (cv_ensure_buf(t, j, 8u * (size_t)(n ? n : 1)) != AURA_OK) return AURA_ERR_NOMEM;
        int64_t *o = (int64_t *)t->cv_buf[j];
        int sgn = lt_signed_int(ty->type) || ty->type == AURA_T_DATE32 || ty->type == AURA_T_TIME32;
        if (wd == 8) { if (n) memcpy(o, (const uint8_t *)a->values + 8 * (size_t)j0, 8 * (size_t)n); }
        else for (int64_t r = 0; r < n; r++) o[r] = in_int(a->values, j0 + r, wd, sgn);
        for (int64_t r = 0; any_null && r < n; r++) if (nl[r]) o[r] = 0;
        cin[j].data = o;
    }
    return AURA_OK;
}

static int convert_column(AuraWriter *w, uint32_t j, const AuraArrayIn *a, const AuraLogical *ty, const char *nm,
                          int64_t j0, int64_t n, int64_t r0, AuraColIn *cin) {
    return convert_column_ex(w, j, a, ty, nm, j0, n, r0, cin, 1);
}

/* Bytes of text in rows [r0, r0 + n) of columns [lo, hi): of strings that are not null, and of every fixed-width value */
static int64_t text_bytes(const TypedIn *t, uint32_t lo, uint32_t hi, const AuraArrayIn *cols, int64_t r0, int64_t n) {
    int64_t sum = 0;
    for (uint32_t i = lo; i < hi; i++) {
        const AuraArrayIn *a = &cols[i];
        const AuraLogical *ty = &t->types[i];
        if (ty->type == AURA_T_FIXED_BINARY) sum += n * (int64_t)ty->fixed_width;
        if (!lt_offsets(ty->type)) continue;
        for (int64_t j = a->offset + r0; j < a->offset + r0 + n; j++) {
            const uint8_t *p;
            int64_t len = 0;
            if (!in_null(a, j)) in_text(a, ty, j, &p, &len);
            sum += len;
        }
    }
    return sum;
}

/* text_bytes of the staged rows of columns [lo, hi) */
static int64_t staged_text(const TypedIn *t, uint32_t lo, uint32_t hi, int64_t rows) {
    int64_t sum = 0;
    for (uint32_t i = lo; i < hi; i++)
        sum += t->types[i].type == AURA_T_FIXED_BINARY ? rows * (int64_t)t->types[i].fixed_width
               : lt_offsets(t->types[i].type) ? t->st[i].nbytes : 0;
    return sum;
}

/* An error of the container writer: an I/O error has said what failed and why, the others are told by their code */
static int coding_err(int rc, const char *what) {
    if (rc == AURA_ERR_IO && g_last_error[0]) return rc;
    return terr(rc, "%s: %s", what, aura_strerror(rc));
}

/* How many of rows [r0, r0 + n) come up to and with the one that brings the text, `have` bytes before them, to `most`:
   n when none does (*full 0) */
static int64_t text_rows(const TypedIn *t, const AuraArrayIn *cols, int64_t r0, int64_t n, int64_t have, int64_t most,
                         int *full) {
    *full = have >= most;
    if (*full || n <= 0) return 0;
    double bound = (double)have; /* what the rows can take at most, without a look at each */
    for (uint32_t i = 0; i < t->n; i++) {
        const AuraArrayIn *a = &cols[i];
        const int wide = (a->flags & AURA_IN_OFFSETS64) != 0;
        int64_t longest = t->types[i].type == AURA_T_FIXED_BINARY ? (int64_t)t->types[i].fixed_width : 0;
        if (lt_offsets(t->types[i].type) && (a->flags & AURA_IN_DICT)) {
            if (a->dict_len > n) longest = most; /* more entries than rows: the rows are fewer to look at */
            for (int64_t k = 0; k < a->dict_len && longest < most; k++) {
                const int64_t len = in_off(a->dict_offsets, wide, k + 1) - in_off(a->dict_offsets, wide, k);
                if (len > longest) longest = len;
            }
        } else if (lt_offsets(t->types[i].type)) {
            bound += (double)(in_off(a->offsets, wide, a->offset + r0 + n) - in_off(a->offsets, wide, a->offset + r0));
        }
        bound += (double)longest * (double)n;
    }
    if (bound < (double)most) return n;
    uint32_t tcols[AURA_MAX_COLUMNS];
    uint32_t nt = 0;
    for (uint32_t i = 0; i < t->n; i++) {
        const uint8_t ty = t->types[i].type;
        if (ty == AURA_T_FIXED_BINARY || lt_offsets(ty)) tcols[nt++] = i;
    }
    int64_t r = 0;
    while (r < n && have < most) {
        const int64_t row = r0 + r++;
        for (uint32_t k = 0; k < nt; k++) {
            const uint32_t i = tcols[k];
            const AuraArrayIn *a = &cols[i];
            const AuraLogical *ty = &t->types[i];
            if (ty->type == AURA_T_FIXED_BINARY) { have += (int64_t)ty->fixed_width; continue; }
            const uint8_t *p;
            int64_t len = 0;
            const int64_t j = a->offset + row;
            if (!in_null(a, j)) in_text(a, ty, j, &p, &len);
            have += len;
        }
    }
    *full = have >= most;
    return r;
}

/* Rows [r0, r0 + n) of the caller's arrays to the container writer, n <= block_rows (or plan_span).
   When drop_stage is set, each caller column's staged buffer is freed as soon as it is converted. */
static int typed_feed_chunk_ex(AuraWriter *w, const AuraArrayIn *cols, int64_t r0, int64_t n, int drop_stage) {
    TypedIn *t = w->typed;
    if (cv_reserve(t, w->schema.num_columns, n) != AURA_OK) return AURA_ERR_NOMEM;
    AuraColIn *cin = (AuraColIn *)calloc(t->n, sizeof(AuraColIn));
    if (!cin) return AURA_ERR_NOMEM;
    int rc = AURA_OK;
    for (uint32_t j = 0; j < t->n && rc == AURA_OK; j++) {
        uint32_t c = t->perm[j];
        /* Never borrow from t->st[c] when drop_stage will immediately free it before aura_writer_write_batch */
        rc = convert_column_ex(w, j, &cols[c], &t->types[c], t->names[c], cols[c].offset + r0, n, r0, cin, !drop_stage);
        if (drop_stage) tstage_free(&t->st[c]);
    }
    if (rc == AURA_OK) {
        rc = aura_writer_write_batch(w, n, 0, NULL, cin);
        if (rc != AURA_OK) coding_err(rc, "cannot code the rows");
    }
    free(cin);
    return rc;
}

static int typed_feed_chunk(AuraWriter *w, const AuraArrayIn *cols, int64_t r0, int64_t n) {
    return typed_feed_chunk_ex(w, cols, r0, n, 0);
}

static int typed_feed(AuraWriter *w, const AuraArrayIn *cols, int64_t r0, int64_t n) {
    TypedIn *t = w->typed;
    const int64_t blk = (int64_t)t->block_rows;
    while (n > 0) {
        int64_t want;
        if (w->st_p > 0 && w->st_p < blk) {
            /* Align a partially staged block back to a block boundary first so subsequent chunks avoid stage_append */
            want = blk - w->st_p;
        } else if (w->header_written && w->hints_ready && w->st_p == 0 && w->schema.num_groups == 0) {
            /* Feed up to WRITE_WAVE_MAX blocks at once so writer_emit fires its parallel wave pool */
            int64_t max_blk = t->n ? ((INT64_C(32) << 20) / (int64_t)t->n) / blk : WRITE_WAVE_MAX;
            if (max_blk < 1) max_blk = 1;
            if (max_blk > WRITE_WAVE_MAX) max_blk = WRITE_WAVE_MAX;
            want = max_blk * blk;
        } else {
            want = blk;
        }
        if (want > n) want = n;
        /* a chunk's text goes into the dictionaries before its rows are coded: no more of it than a block holds */
        int full;
        int64_t k = text_rows(t, cols, r0, want, 0, w->text_mem / 4, &full);
        int rc = typed_feed_chunk(w, cols, r0, k);
        if (rc != AURA_OK) return rc;
        r0 += k;
        n -= k;
    }
    return AURA_OK;
}

/* The container writer's planner moved inner column perm[j] to j: the inner columns' state follows */
static int typed_apply_order(TypedIn *t, const uint32_t *perm) {
    uint32_t nc = t->n;
    if (!t->cv_buf || t->cv_cols < nc) {
        uint32_t *op = (uint32_t *)malloc(sizeof(uint32_t) * nc);
        if (!op) return AURA_ERR_NOMEM;
        memcpy(op, t->perm, sizeof(uint32_t) * nc);
        for (uint32_t j = 0; j < nc; j++) t->perm[j] = op[perm[j]];
        free(op);
        return AURA_OK;
    }
    uint32_t *op = (uint32_t *)malloc(sizeof(uint32_t) * nc);
    void **ob = (void **)malloc(sizeof(void *) * nc * 3);
    size_t *obc = (size_t *)malloc(sizeof(size_t) * nc);
    int64_t *onc = (int64_t *)malloc(sizeof(int64_t) * nc * 2);
    int64_t *otp = (int64_t *)malloc(sizeof(int64_t) * nc);
    uint8_t (*ot16)[16] = (uint8_t (*)[16])malloc(16 * (size_t)nc);
    if (!op || !ob || !obc || !onc || !otp || !ot16) {
        free(op); free(ob); free(obc); free(onc); free(otp); free(ot16);
        return AURA_ERR_NOMEM;
    }
    for (uint32_t j = 0; j < nc; j++) {
        op[j] = t->perm[j];
        ob[j] = t->cv_buf[j]; ob[nc + j] = t->cv_null[j]; ob[2 * nc + j] = t->cv_hi[j];
        obc[j] = t->cv_bcap[j];
        onc[j] = t->cv_ncap[j]; onc[nc + j] = t->cv_hcap[j];
        if (t->tf_prev) otp[j] = t->tf_prev[j];
        if (t->tf_prev16) memcpy(ot16[j], t->tf_prev16[j], 16);
    }
    for (uint32_t j = 0; j < nc; j++) {
        uint32_t o = perm[j];
        t->perm[j] = op[o];
        t->cv_buf[j] = ob[o]; t->cv_null[j] = (uint8_t *)ob[nc + o]; t->cv_hi[j] = (int64_t *)ob[2 * nc + o];
        t->cv_bcap[j] = obc[o];
        t->cv_ncap[j] = onc[o]; t->cv_hcap[j] = onc[nc + o];
        if (t->tf_prev) t->tf_prev[j] = otp[o];
        if (t->tf_prev16) memcpy(t->tf_prev16[j], ot16[o], 16);
    }
    free(op); free(ob); free(obc); free(onc); free(otp); free(ot16);
    return AURA_OK;
}

/* The rows held before the plan is made: a table that is planned by discovery holds more than its first block, so the
   planner's second stage prices its short list on a block past a first block that may not be like the rest (an
   opening snapshot, a session's first minutes): PLAN_HOLD_VALUES values over its columns, at least one block. The
   same rows are held however the batches split them, so the plan does not depend on the split. A saved plan, no
   discovery and a book (which holds every row) plan from the first block. Of long texts fewer rows are held: up to
   the one that brings their text to the text memory (aura_set_text_memory). */
#define PLAN_HOLD_VALUES (1 << 23) /* memory bound: 64 MiB of converted int64 values held before the first block */
static int64_t typed_hold_rows(const TypedIn *t) {
    const int64_t b = (int64_t)t->block_rows, h = t->n ? (int64_t)(PLAN_HOLD_VALUES / t->n) : b;
    return t->saved || t->no_discover || t->hold_all || h <= b ? b : h;
}

/* Plan from the staged rows (the types from the first block_rows of them, the plan from all), code them and drop them */
static int typed_plan_and_flush(AuraWriter *w, int more) {
    TypedIn *t = w->typed;
    int64_t n = t->st_rows < (int64_t)t->block_rows ? t->st_rows : (int64_t)t->block_rows;
    AuraArrayIn *sa = (AuraArrayIn *)calloc(t->n, sizeof(AuraArrayIn));
    if (!sa) return terr(AURA_ERR_NOMEM, "out of memory");
    tstage_arrays(t, sa);
    int rc = typed_plan(w, n, more || t->st_rows > n, sa, t->st_rows);
    if (rc != AURA_OK) { free(sa); return rc; }
    /* more than a block held: the rows go in as one batch, so the planner's second stage sees all of them */
    w->plan_span = t->st_rows > (int64_t)t->block_rows ? t->st_rows : 0;
    if (t->st_rows == 0)
        rc = AURA_OK;
    else if (t->st_rows <= (int64_t)t->block_rows)
        rc = typed_feed_chunk_ex(w, sa, 0, t->st_rows, 1);
    else
        rc = w->plan_span ? typed_feed_chunk_ex(w, sa, 0, t->st_rows, 1) : typed_feed(w, sa, 0, t->st_rows);
    w->plan_span = 0;
    free(sa);
    for (uint32_t i = 0; i < t->n; i++) tstage_free(&t->st[i]);
    t->st_rows = 0;
    return rc;
}

/* A book whose roles are not all stated, and a wide snapshot table to fold, hold every row until finish (the roles,
   the message columns and the fold are decided on all of them). BOOK_HOLD_VALUES bounds what they hold, as a memory
   bound and not a value of the data: 2^30 values over the table's columns, 8 GiB as int64, beyond which the write
   ends in an error that says how to write the book instead (state every role: it then streams). */
#define BOOK_HOLD_VALUES (INT64_C(1) << 30)
static int64_t book_hold_rows(const TypedIn *t) { return BOOK_HOLD_VALUES / (t->n ? t->n : 1); }
static int book_hold_error(const TypedIn *t, int64_t rows) {
    const long long lim = (long long)book_hold_rows(t), have = (long long)t->st_rows;
    if (t->wide)
        return terr(AURA_ERR_ARGS, "a wide snapshot table is held until finish to be folded into a book; %lld rows of %u "
                    "columns would pass the %lld rows it may hold (2^30 values, 8 GiB as int64; %lld held, %lld in this "
                    "batch): write it as several files of at most %lld rows", (long long)(have + rows), t->n, lim, have,
                    (long long)rows, lim);
    return terr(AURA_ERR_ARGS, "an order book whose roles are not all stated is held until finish (its roles and message "
                "columns are found from all of its rows); %lld rows of %u columns would pass the %lld rows it may hold "
                "(2^30 values, 8 GiB as int64; %lld held, %lld in this batch). State every role (ts=, side=, price=, "
                "qty=, snapshot= and each other column in message_columns= or level_columns=) and the book is written "
                "as its rows arrive, in batches of any size; or write it as several files of at most %lld rows",
                (long long)(have + rows), t->n, lim, have, (long long)rows, lim);
}

int aura_writer_write(AuraWriter *w, const AuraArrayIn *cols, int64_t rows) {
    g_last_error[0] = 0;
    if (!w || !w->typed) return terr(AURA_ERR_ARGS, "not a writer from aura_writer_open");
    if (w->finished) return terr(AURA_ERR_ARGS, "this writer is already finished");
    if (w->failed) return terr(w->failed, "an earlier write failed; the writer is unusable");
    if (!cols || rows < 0) return terr(AURA_ERR_ARGS, "aura_writer_write: no columns or a negative row count");
    TypedIn *t = w->typed;
    if (t->grouped) return terr(AURA_ERR_ARGS, "cannot mix grouped and flat writes on the same writer");
    if (!t->n) return terr(AURA_ERR_ARGS, "a writer opened without columns takes named batches (aura_writer_write_named)");
    if (t->one_batch && t->one_batch_used)
        return (w->failed = terr(AURA_ERR_ARGS, "a writer opened with AURA_W_ONE_BATCH accepts only one batch"));
    if (t->hold_all && rows > book_hold_rows(t) - t->st_rows) return (w->failed = book_hold_error(t, rows));
    int rc = typed_check_batch(t, cols, rows);
    if (rc != AURA_OK) return rc;
    t->wrote = 1;
    if (t->one_batch) t->one_batch_used = 1;
    int64_t r = 0;
    if (t->stream) { /* a book with every role stated: its messages are coded as they complete */
        rc = book_stream_write(w, cols, rows);
        if (rc != AURA_OK) w->failed = rc;
        return rc;
    }
    if (t->hold_all) { /* a book: every row until finish */
        rc = tstage_append(t, cols, 0, rows);
        if (rc != AURA_OK) return (w->failed = terr(rc, "out of memory"));
        return AURA_OK;
    }
    if (!t->planned) {
        int64_t hold = typed_hold_rows(t);
        const int64_t room = hold - t->st_rows < rows ? hold - t->st_rows : rows;
        int full;
        const int64_t with = text_rows(t, cols, 0, room, staged_text(t, 0, t->n, t->st_rows), w->text_mem, &full);
        if (full) hold = t->st_rows + with;
        /* Zero-copy planning when no rows are staged yet and this batch triggers planning immediately
           (either a one-shot write or a single batch exceeding the staging hold window). */
        if (t->st_rows == 0 && (t->one_batch || rows > hold)) {
            int64_t span = rows < hold ? rows : hold;
            int64_t plan_n = span < (int64_t)t->block_rows ? span : (int64_t)t->block_rows;
            int more = t->one_batch ? (rows > plan_n) : 1;
            rc = tstage_borrow(t, cols, plan_n);
            if (rc == AURA_OK) rc = typed_plan(w, plan_n, more, cols, span);
            for (uint32_t i = 0; i < t->n; i++) tstage_free(&t->st[i]);
            t->st_rows = 0;
            if (rc != AURA_OK) return (w->failed = rc);
            int64_t feed_n = span;
            if (span > (int64_t)t->block_rows) {
                /* Keep w->plan_span = span unchanged (byte-identical PlanScale & discovery), while aligning/extending
                   the batch past span so post-block-0 blocks run in parallel waves with w->st_p == 0. */
                if (!full && rows > span) {
                    const int64_t blk = (int64_t)t->block_rows;
                    int64_t max_blk = t->n ? ((INT64_C(32) << 20) / (int64_t)t->n) / blk : WRITE_WAVE_MAX;
                    if (max_blk < 2) max_blk = 2;
                    if (max_blk > 1 + WRITE_WAVE_MAX) max_blk = 1 + WRITE_WAVE_MAX;
                    int64_t target = ((span + blk - 1) / blk) * blk;
                    if (target < max_blk * blk) target = max_blk * blk;
                    if (target > rows) target = rows;
                    if (target > span) {
                        int ext_full = 0;
                        int64_t ext_cap = (INT64_C(32) << 20) / (t->n ? (int64_t)t->n : 1);
                        int64_t extra = target - span;
                        if (extra > ext_cap) extra = ext_cap;
                        int64_t ext_ok = text_rows(t, cols, span, extra, 0, w->text_mem / 4, &ext_full);
                        feed_n = span + ext_ok;
                    }
                }
                w->plan_span = span;
                rc = typed_feed_chunk(w, cols, 0, feed_n);
                w->plan_span = 0;
            } else {
                rc = typed_feed(w, cols, 0, span);
            }
            if (rc != AURA_OK) return (w->failed = rc);
            r = feed_n;
            if (r == rows) return AURA_OK;
        } else {
            /* hold the first typed_hold_rows rows; the plan waits until a row beyond them arrives, or finish */
            int64_t take = hold - t->st_rows;
            if (take > rows) take = rows;
            rc = tstage_append(t, cols, 0, take);
            if (rc != AURA_OK) return (w->failed = terr(rc, "out of memory"));
            r = take;
            if (r == rows) return AURA_OK;
            rc = typed_plan_and_flush(w, 1);
            if (rc != AURA_OK) return (w->failed = rc);
        }
    }
    rc = typed_feed(w, cols, r, rows - r);
    if (rc != AURA_OK) w->failed = rc;
    return rc;
}

/* The type fields a batch must repeat (the holding hint and the dictionary index type may differ per batch) */
static int same_logical(const AuraLogical *a, const AuraLogical *b) {
    return a->type == b->type && a->unit == b->unit && a->dec_width == b->dec_width &&
           a->dec_precision == b->dec_precision && a->dec_scale == b->dec_scale && a->fixed_width == b->fixed_width &&
           !strncmp(a->tz, b->tz, sizeof a->tz);
}

static void type_text(const AuraLogical *t, char *buf, size_t cap) {
    if (t->type == AURA_T_DECIMAL) snprintf(buf, cap, "decimal(%u, %u)", t->dec_precision, t->dec_scale);
    else if (t->type == AURA_T_FIXED_BINARY) snprintf(buf, cap, "fixed_binary(%u)", t->fixed_width);
    else if (t->type == AURA_T_TIMESTAMP) snprintf(buf, cap, "timestamp(%s%s%s)", (const char *[]){"s", "ms", "us", "ns"}[t->unit & 3],
                                                   t->tz[0] ? ", " : "", t->tz);
    else snprintf(buf, cap, "%s", t->type < AURA_T_COUNT ? LT_NAMES[t->type] : "?");
}

int aura_writer_write_named(AuraWriter *w, const AuraColumnSpec *columns, const AuraArrayIn *arrays, uint32_t ncolumns,
                            int64_t rows) {
    g_last_error[0] = 0;
    if (!w || !w->typed) return terr(AURA_ERR_ARGS, "not a writer from aura_writer_open");
    if (w->finished) return terr(AURA_ERR_ARGS, "this writer is already finished");
    if (w->failed) return terr(w->failed, "an earlier write failed; the writer is unusable");
    if ((ncolumns && (!columns || !arrays)) || rows < 0)
        return terr(AURA_ERR_ARGS, "aura_writer_write_named: no columns or a negative row count");
    TypedIn *t = w->typed;
    if (t->grouped) return terr(AURA_ERR_ARGS, "cannot mix grouped and flat writes on the same writer");
    if (!t->n) { /* the first batch names the file's columns */
        int rc = typed_set_columns(t, columns, ncolumns);
        if (rc != AURA_OK) return (w->failed = rc);
        return aura_writer_write(w, arrays, rows);
    }
    /* later batches: the same names (in any order) and types; an all-null batch column (type NULL) fits any */
    uint32_t *at = (uint32_t *)malloc(sizeof(uint32_t) * t->n);
    uint8_t *seen = (uint8_t *)calloc(t->n, 1);
    AuraArrayIn *in = (AuraArrayIn *)calloc(t->n, sizeof(AuraArrayIn));
    void **fill = (void **)calloc(2 * (size_t)t->n, sizeof(void *));
    int rc = at && seen && in && fill ? AURA_OK : terr(AURA_ERR_NOMEM, "out of memory");
    char extra[512] = "", missing[512] = "";
    size_t ne = 0, nm = 0;
    for (uint32_t k = 0; rc == AURA_OK && k < ncolumns; k++) {
        const char *name = columns[k].name ? columns[k].name : "";
        uint32_t i;
        if (k < t->n && !seen[k] && strcmp(t->names[k], name) == 0) {
            i = k;
        } else {
            i = 0;
            while (i < t->n && strcmp(t->names[i], name)) i++;
        }
        if (i == t->n || seen[i]) {
            if (i < t->n) { rc = terr(AURA_ERR_TYPE, "the batch has column '%s' twice", name); break; }
            if (ne < sizeof extra) ne += (size_t)snprintf(extra + ne, sizeof extra - ne, "%s'%s'", ne ? ", " : "", name);
            continue;
        }
        seen[i] = 1;
        at[i] = k;
    }
    for (uint32_t i = 0; rc == AURA_OK && i < t->n; i++)
        if (!seen[i] && nm < sizeof missing)
            nm += (size_t)snprintf(missing + nm, sizeof missing - nm, "%s'%s'", nm ? ", " : "", t->names[i]);
    if (rc == AURA_OK && (ne || nm))
        rc = terr(AURA_ERR_TYPE, "every batch must have the same columns as the file%s%s%s%s%s%s",
                  nm ? "; missing: [" : "", missing, nm ? "]" : "", ne ? "; unexpected: [" : "", extra, ne ? "]" : "");
    for (uint32_t i = 0; rc == AURA_OK && i < t->n; i++) {
        const AuraColumnSpec *c = &columns[at[i]];
        in[i] = arrays[at[i]];
        if (c->type.type == AURA_T_NULL && t->types[i].type != AURA_T_NULL) {
            /* every row null: zero values of the file's type */
            const AuraLogical *ty = &t->types[i];
            size_t nb = (size_t)(rows ? rows : 1);
            memset(&in[i], 0, sizeof in[i]);
            fill[2 * i] = malloc(nb);
            if (lt_offsets(ty->type)) fill[2 * i + 1] = calloc(nb + 1, 8);
            else fill[2 * i + 1] = calloc(nb, lt_width(ty) ? lt_width(ty) : 1);
            if (!fill[2 * i] || !fill[2 * i + 1]) { rc = terr(AURA_ERR_NOMEM, "out of memory"); break; }
            memset(fill[2 * i], 1, nb);
            in[i].validity = (const uint8_t *)fill[2 * i];
            in[i].flags = AURA_IN_NULL_BYTES | (ty->type == AURA_T_BOOL ? AURA_IN_BOOL_BYTES : 0);
            if (lt_offsets(ty->type)) { in[i].offsets = fill[2 * i + 1]; in[i].flags |= AURA_IN_OFFSETS64; }
            else in[i].values = fill[2 * i + 1];
        } else if (!same_logical(&c->type, &t->types[i])) {
            char got[96], want[96];
            type_text(&c->type, got, sizeof got);
            type_text(&t->types[i], want, sizeof want);
            rc = terr(AURA_ERR_TYPE, "column '%s': this batch has type %s but the file was created with %s; every "
                      "batch must use the same column types", t->names[i], got, want);
        }
    }
    if (rc == AURA_OK) rc = aura_writer_write(w, in, rows);
    for (uint32_t k = 0; fill && k < 2 * t->n; k++) free(fill[k]);
    free(fill);
    free(in);
    free(seen);
    free(at);
    return rc;
}

int aura_writer_check_batch(AuraWriter *w, const AuraColumnSpec *columns, uint32_t ncolumns, int64_t rows) {
    g_last_error[0] = 0;
    if (!w || !w->typed) return terr(AURA_ERR_ARGS, "not a writer from aura_writer_open");
    if (w->finished) return terr(AURA_ERR_ARGS, "this writer is already finished");
    if (w->failed) return terr(w->failed, "an earlier write failed; the writer is unusable");
    if ((ncolumns && !columns) || rows < 0)
        return terr(AURA_ERR_ARGS, "aura_writer_check_batch: no columns or a negative row count");
    TypedIn *t = w->typed;
    if (t->grouped) return terr(AURA_ERR_ARGS, "cannot mix grouped and flat writes on the same writer");
    if (!t->n) {
        int rc = typed_set_columns(t, columns, ncolumns);
        if (rc != AURA_OK) return (w->failed = rc);
    } else {
        uint8_t *seen = (uint8_t *)calloc(t->n, 1);
        if (!seen) return terr(AURA_ERR_NOMEM, "out of memory");
        char extra[512] = "", missing[512] = "";
        size_t ne = 0, nm = 0;
        int rc = AURA_OK;
        for (uint32_t k = 0; rc == AURA_OK && k < ncolumns; k++) {
            const char *name = columns[k].name ? columns[k].name : "";
            uint32_t i;
            if (k < t->n && !seen[k] && strcmp(t->names[k], name) == 0) {
                i = k;
            } else {
                i = 0;
                while (i < t->n && strcmp(t->names[i], name)) i++;
            }
            if (i == t->n || seen[i]) {
                if (i < t->n) { rc = terr(AURA_ERR_TYPE, "the batch has column '%s' twice", name); break; }
                if (ne < sizeof extra) ne += (size_t)snprintf(extra + ne, sizeof extra - ne, "%s'%s'", ne ? ", " : "", name);
                continue;
            }
            seen[i] = 1;
            const AuraColumnSpec *c = &columns[k];
            if (c->type.type != AURA_T_NULL && !same_logical(&c->type, &t->types[i])) {
                char got[96], want[96];
                type_text(&c->type, got, sizeof got);
                type_text(&t->types[i], want, sizeof want);
                rc = terr(AURA_ERR_TYPE, "column '%s': this batch has type %s but the file was created with %s; every "
                          "batch must use the same column types", t->names[i], got, want);
            }
        }
        for (uint32_t i = 0; rc == AURA_OK && i < t->n; i++)
            if (!seen[i] && nm < sizeof missing)
                nm += (size_t)snprintf(missing + nm, sizeof missing - nm, "%s'%s'", nm ? ", " : "", t->names[i]);
        if (rc == AURA_OK && (ne || nm))
            rc = terr(AURA_ERR_TYPE, "every batch must have the same columns as the file%s%s%s%s%s%s",
                      nm ? "; missing: [" : "", missing, nm ? "]" : "", ne ? "; unexpected: [" : "", extra, ne ? "]" : "");
        free(seen);
        if (rc != AURA_OK) return rc;
    }
    if (t->hold_all && rows > book_hold_rows(t) - t->st_rows) return (w->failed = book_hold_error(t, rows));
    return AURA_OK;
}

/* Replace the value of the options' metadata entry `key` by one of its length: 1, 0 without such an entry, < 0 when it has
   another length */
static int typed_update_meta(AuraWriter *w, const char *key, const uint8_t *val, uint32_t len) {
    TypedIn *t = w->typed;
    for (uint32_t m = 0; t && m < t->nmeta; m++) {
        if (strcmp(t->meta[m].key, key) != 0) continue;
        if (t->meta[m].value_len != len) return -1;
        if (len) memcpy((void *)t->meta[m].value, val, len);
        return 1;
    }
    return 0;
}

static int typed_finish(AuraWriter *w) {
    g_last_error[0] = 0;
    TypedIn *t = w->typed;
    if (!t->n || !t->wrote)
        return terr(AURA_ERR_ARGS, "nothing was written: call write() with at least one batch (an empty one is fine)");
    if (t->grouped) return book_grouped_finish(w);
    if (t->stream) return book_stream_finish(w);
    if (t->planned) return AURA_OK;
    if (t->hold_all) return book_finish(w);
    return typed_plan_and_flush(w, 0);
}
