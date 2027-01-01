/* reader.c: read paths: text materialization for the bindings, read jobs, aura_file_read_blocks / _flat /
   _depth / _wide, the block buffer and the scanner.
   May call: util, checksum, block_decode, threading, container.
   docs/SPEC.md: 7.7, 11.1, 11.2. Included by the unity file csrc/aura.c. */

/* ---- Text materialization for bindings (aura_file_text): dictionary ids as their strings, and the text forms
   (1.6) formatted back: integers as decimal text, templates, UUIDs; exception rows from the dictionary ---- */

/* Decimal digits of |x| plus the sign: the digit count from the bit length (bits * 1233 >> 12 is floor(bits *
   log10(2)), one too small or exact), then one compare with the power of 10 it may reach; no loop, no branch */
static inline int dec_len_i64(int64_t x) {
    static const uint64_t P10[20] = {1ULL, 10ULL, 100ULL, 1000ULL, 10000ULL, 100000ULL, 1000000ULL, 10000000ULL,
                                     100000000ULL, 1000000000ULL, 10000000000ULL, 100000000000ULL, 1000000000000ULL,
                                     10000000000000ULL, 100000000000000ULL, 1000000000000000ULL,
                                     10000000000000000ULL, 100000000000000000ULL, 1000000000000000000ULL,
                                     10000000000000000000ULL};
    uint64_t u = x < 0 ? 0ULL - (uint64_t)x : (uint64_t)x;
    int t = ((64 - __builtin_clzll(u | 1)) * 1233) >> 12;
    return t + ((u | 1) >= P10[t]) + (x < 0); /* (u | 1): 0 has one digit */
}
#define TEXT_CHUNK 65536
#define TEXT_TAB_W 16      /* dictionary entries up to this long are copied with one fixed-size store */
#define TEXT_TAB_MAX 65536 /* ... when the dictionary has at most this many entries */

typedef struct {
    int            form;        /* AURA_TEXT_*: AURA_TEXT_DICT = every row is a dictionary id (ids) */
    const AuraColumn *col;      /* the column (template layout, UUID spelling) */
    const int64_t *v;           /* AURA_TEXT_INT / _TEMPLATE values */
    const uint8_t *b16;         /* AURA_TEXT_UUID values */
    const int64_t *exc;         /* text forms: 0, or id + 1 of the row's dictionary entry; may be NULL */
    const int64_t *dict_offs;
    const uint8_t *dict_bytes;
    int64_t        ndict;
    const int32_t *ids;
    const uint8_t *nulls;
    int64_t        n;
    int32_t       *offs32;
    int64_t       *offs64;
    uint8_t       *out;
    const uint8_t *tab;         /* entries padded to TEXT_TAB_W bytes, or NULL */
    int64_t       *chunk;       /* bytes of every chunk, then (write pass) where it starts; nchunks + 1 */
    int64_t        nchunks;
    int            write;       /* 0: count bytes, 1: write */
    int64_t        next;
    int            err;
} TextJob;

static const char D2_DIGITS[201] =
    "00010203040506070809101112131415161718192021222324252627282930313233343536373839"
    "40414243444546474849505152535455565758596061626364656667686970717273747576777879"
    "8081828384858687888990919293949596979899";

/* Bytes of row i of a text form that is not an exception */
static inline int64_t text_form_len(const TextJob *J, int64_t i) {
    switch (J->form) {
    case AURA_TEXT_INT: return dec_len_i64(J->v[i]);
    case AURA_TEXT_TEMPLATE: return J->col->text_arg;
    default: return J->col->text_arg >= AURA_UUID_HEX_LOWER ? 32 : 36;
    }
}

static inline uint8_t *put_dec_i64(uint8_t *o, int64_t x, int len) {
    o += len;
    uint64_t u = x < 0 ? 0ULL - (uint64_t)x : (uint64_t)x;
    while (u >= 100000000ULL) {
        uint32_t lo = (uint32_t)(u % 100000000ULL);
        u /= 100000000ULL;
        uint32_t d0 = lo % 100u; lo /= 100u;
        uint32_t d1 = lo % 100u; lo /= 100u;
        uint32_t d2 = lo % 100u; uint32_t d3 = lo / 100u;
        o -= 8;
        memcpy(o + 6, D2_DIGITS + 2 * d0, 2);
        memcpy(o + 4, D2_DIGITS + 2 * d1, 2);
        memcpy(o + 2, D2_DIGITS + 2 * d2, 2);
        memcpy(o,     D2_DIGITS + 2 * d3, 2);
    }
    uint32_t u32 = (uint32_t)u;
    while (u32 >= 100u) {
        unsigned r = u32 % 100u;
        u32 /= 100u;
        o -= 2;
        memcpy(o, D2_DIGITS + 2 * r, 2);
    }
    if (u32 >= 10u) { o -= 2; memcpy(o, D2_DIGITS + 2 * u32, 2); }
    else *--o = (uint8_t)('0' + u32);
    if (x < 0) *--o = '-';
    return o;
}

/* A template value: the layout's bytes with the decimal digits of x in the digit positions, the last position
   the least significant (floor division: a value with more digits keeps its low ones).
   When avail >= 32 and w <= 32, the literal copy uses fixed-size 16/32B stores (text_lit is 64B). */
static inline void put_template_avail(uint8_t *o, const AuraColumn *c, int64_t x, int64_t avail) {
    const int w = c->text_arg;
    if (avail >= 32 && w <= 32) {
        memcpy(o, c->text_lit, 16);
        if (w > 16) memcpy(o + 16, c->text_lit + 16, 16);
    } else {
        memcpy(o, c->text_lit, (size_t)w);
    }
    int k = c->text_ndig - 1;
    if (x >= 0) {
        uint64_t u = (uint64_t)x;
        while (k >= 7 && u >= 100000000ULL) {
            uint32_t lo = (uint32_t)(u % 100000000ULL);
            u /= 100000000ULL;
            uint32_t d0 = lo % 100u; lo /= 100u;
            uint32_t d1 = lo % 100u; lo /= 100u;
            uint32_t d2 = lo % 100u; uint32_t d3 = lo / 100u;
            o[c->text_pos[k]]     = (uint8_t)D2_DIGITS[2 * d0 + 1];
            o[c->text_pos[k - 1]] = (uint8_t)D2_DIGITS[2 * d0];
            o[c->text_pos[k - 2]] = (uint8_t)D2_DIGITS[2 * d1 + 1];
            o[c->text_pos[k - 3]] = (uint8_t)D2_DIGITS[2 * d1];
            o[c->text_pos[k - 4]] = (uint8_t)D2_DIGITS[2 * d2 + 1];
            o[c->text_pos[k - 5]] = (uint8_t)D2_DIGITS[2 * d2];
            o[c->text_pos[k - 6]] = (uint8_t)D2_DIGITS[2 * d3 + 1];
            o[c->text_pos[k - 7]] = (uint8_t)D2_DIGITS[2 * d3];
            k -= 8;
        }
        if (u <= UINT32_MAX) {
            uint32_t u32 = (uint32_t)u;
            for (; k >= 1; k -= 2) {
                unsigned d = u32 % 100u;
                u32 /= 100u;
                o[c->text_pos[k]] = (uint8_t)D2_DIGITS[2 * d + 1];
                o[c->text_pos[k - 1]] = (uint8_t)D2_DIGITS[2 * d];
            }
            if (k == 0) o[c->text_pos[0]] = (uint8_t)('0' + u32 % 10u);
        } else {
            for (; k >= 1; k -= 2) {
                unsigned d = (unsigned)(u % 100);
                u /= 100;
                o[c->text_pos[k]] = (uint8_t)D2_DIGITS[2 * d + 1];
                o[c->text_pos[k - 1]] = (uint8_t)D2_DIGITS[2 * d];
            }
            if (k == 0) o[c->text_pos[0]] = (uint8_t)('0' + u % 10);
        }
    } else {
        for (; k >= 0; k--) {
            int64_t q = x / 10, r = x % 10;
            if (r < 0) { r += 10; q -= 1; }
            o[c->text_pos[k]] = (uint8_t)('0' + r);
            x = q;
        }
    }
}

static inline void put_template(uint8_t *o, const AuraColumn *c, int64_t x) {
    put_template_avail(o, c, x, c->text_arg);
}

/* hex[c][b]: the two hex digits of byte b, lower (c = 0) or upper case (c = 1), in memory order */
static uint16_t HEX2[2][256];
static aura_once_t hex2_once = AURA_ONCE_INIT;
static void hex2_init(void) {
    for (int c = 0; c < 2; c++)
        for (int b = 0; b < 256; b++) {
            const char *d = c ? "0123456789ABCDEF" : "0123456789abcdef";
            uint8_t two[2] = {(uint8_t)d[b >> 4], (uint8_t)d[b & 15]};
            memcpy(&HEX2[c][b], two, 2);
        }
}

static inline void put_uuid(uint8_t *o, const uint8_t *b, uint8_t spelling) {
    const uint16_t *hx = HEX2[spelling & 1];
    if (spelling <= AURA_UUID_UPPER) { /* 8-4-4-4-12 */
        static const uint8_t at[16] = {0, 2, 4, 6, 9, 11, 14, 16, 19, 21, 24, 26, 28, 30, 32, 34};
        for (int k = 0; k < 16; k++) memcpy(o + at[k], &hx[b[k]], 2);
        o[8] = o[13] = o[18] = o[23] = '-';
    } else {
        for (int k = 0; k < 16; k++) memcpy(o + 2 * k, &hx[b[k]], 2);
    }
}

static int64_t text_chunk_bytes(const TextJob *J, int64_t r0, int64_t r1, int *bad) {
    int64_t pos = 0;
    uint64_t lim = (uint64_t)J->ndict;
    if (J->form == AURA_TEXT_INT && !J->exc) {
        const int64_t *v = J->v;
        if (!J->nulls) {
            for (int64_t i = r0; i < r1; i++) pos += dec_len_i64(v[i]);
        } else {
            for (int64_t i = r0; i < r1; i++) pos += J->nulls[i] ? 0 : dec_len_i64(v[i]);
        }
        return pos;
    }
    if (J->form == AURA_TEXT_TEMPLATE || J->form == AURA_TEXT_UUID) {
        /* fixed width: count the rows of the form, then add the exception rows' entries */
        int64_t w = text_form_len(J, 0), rows = 0;
        for (int64_t i = r0; i < r1; i++) {
            if (J->nulls && J->nulls[i]) continue;
            int64_t e = J->exc ? J->exc[i] : 0;
            if (!e) { rows++; continue; }
            uint64_t k = (uint64_t)e - 1;
            if (k >= lim) { *bad = 1; return 0; }
            pos += J->dict_offs[k + 1] - J->dict_offs[k];
        }
        return pos + rows * w;
    }
    if (J->form == AURA_TEXT_DICT) {
        const int32_t *ids = J->ids;
        const int64_t *doff = J->dict_offs;
        if (!J->nulls) {
            for (int64_t i = r0; i < r1; i++) {
                uint64_t k = (uint64_t)(int64_t)ids[i];
                if (k >= lim) { *bad = 1; return 0; }
                pos += doff[k + 1] - doff[k];
            }
        } else {
            for (int64_t i = r0; i < r1; i++) {
                if (J->nulls[i]) continue;
                uint64_t k = (uint64_t)(int64_t)ids[i];
                if (k >= lim) { *bad = 1; return 0; }
                pos += doff[k + 1] - doff[k];
            }
        }
        return pos;
    }
    for (int64_t i = r0; i < r1; i++) { /* integer text with exception words */
        if (J->nulls && J->nulls[i]) continue;
        int64_t e = J->exc[i];
        if (e == 0) { pos += dec_len_i64(J->v[i]); continue; }
        uint64_t k = (uint64_t)e - 1;
        if (k >= lim) { *bad = 1; return 0; }
        pos += J->dict_offs[k + 1] - J->dict_offs[k];
    }
    return pos;
}

static void text_chunk_write(const TextJob *J, int64_t r0, int64_t r1, int64_t pos, int64_t end) {
    int32_t *o32 = J->offs32;
    int64_t *o64 = J->offs64;
    uint8_t *out = J->out;
    const int64_t *doff = J->dict_offs;
    if (J->form != AURA_TEXT_DICT) {
        if (!J->exc && !J->nulls) {
            if (J->form == AURA_TEXT_UUID) {
                const uint8_t sp = J->col->text_arg;
                const int64_t w = sp >= AURA_UUID_HEX_LOWER ? 32 : 36;
                const uint8_t *b16 = J->b16;
                for (int64_t i = r0; i < r1; i++, pos += w) {
                    if (o32) o32[i] = (int32_t)pos; else o64[i] = pos;
                    put_uuid(out + pos, b16 + 16 * i, sp);
                }
                return;
            }
            if (J->form == AURA_TEXT_TEMPLATE) {
                const AuraColumn *col = J->col;
                const int64_t w = col->text_arg;
                const int64_t *v = J->v;
                for (int64_t i = r0; i < r1; i++, pos += w) {
                    if (o32) o32[i] = (int32_t)pos; else o64[i] = pos;
                    put_template_avail(out + pos, col, v[i], end - pos);
                }
                return;
            }
            if (J->form == AURA_TEXT_INT) {
                const int64_t *v = J->v;
                for (int64_t i = r0; i < r1; i++) {
                    if (o32) o32[i] = (int32_t)pos; else o64[i] = pos;
                    int len = dec_len_i64(v[i]);
                    put_dec_i64(out + pos, v[i], len);
                    pos += len;
                }
                return;
            }
        }
        for (int64_t i = r0; i < r1; i++) {
            if (o32) o32[i] = (int32_t)pos; else o64[i] = pos;
            if (J->nulls && J->nulls[i]) continue;
            int64_t e = J->exc ? J->exc[i] : 0;
            if (e) {
                int64_t a = doff[e - 1], len = doff[e] - a;
                memcpy(out + pos, J->dict_bytes + a, (size_t)len);
                pos += len;
            } else if (J->form == AURA_TEXT_INT) {
                int len = dec_len_i64(J->v[i]);
                put_dec_i64(out + pos, J->v[i], len);
                pos += len;
            } else if (J->form == AURA_TEXT_TEMPLATE) {
                put_template(out + pos, J->col, J->v[i]);
                pos += J->col->text_arg;
            } else {
                put_uuid(out + pos, J->b16 + 16 * i, J->col->text_arg);
                pos += J->col->text_arg >= AURA_UUID_HEX_LOWER ? 32 : 36;
            }
        }
        return;
    }
    if (!J->nulls) {
        const int32_t *ids = J->ids;
        if (J->tab) {
            const uint8_t *tab = J->tab;
            for (int64_t i = r0; i < r1; i++) {
                int64_t k = ids[i];
                if (o32) o32[i] = (int32_t)pos; else o64[i] = pos;
                int64_t a = doff[k], len = doff[k + 1] - a;
                if (end - pos >= TEXT_TAB_W) memcpy(out + pos, tab + TEXT_TAB_W * k, TEXT_TAB_W);
                else memcpy(out + pos, J->dict_bytes + a, (size_t)len);
                pos += len;
            }
        } else {
            const int64_t dtot = doff[J->ndict];
            const uint8_t *dbytes = J->dict_bytes;
            for (int64_t i = r0; i < r1; i++) {
                int64_t k = ids[i];
                if (o32) o32[i] = (int32_t)pos; else o64[i] = pos;
                int64_t a = doff[k], len = doff[k + 1] - a;
                if (len <= 16 && end - pos >= 16 && dtot - a >= 16)
                    memcpy(out + pos, dbytes + a, 16);
                else if (len <= 32 && end - pos >= 32 && dtot - a >= 32)
                    memcpy(out + pos, dbytes + a, 32);
                else
                    memcpy(out + pos, dbytes + a, (size_t)len);
                pos += len;
            }
        }
        return;
    }
    for (int64_t i = r0; i < r1; i++) {
        /* load the row's id before storing its offset: page-aligned buffers put ids[i] and offs32[i] at the
           same 4 KiB offset, and a load behind a store that seems to alias it waits for the store */
        int64_t k = J->ids[i];
        int null = J->nulls[i];
        if (o32) o32[i] = (int32_t)pos; else o64[i] = pos;
        if (null) continue;
        int64_t a = doff[k], len = doff[k + 1] - a;
        /* a fixed-size store may run past the row into the rows after it, which overwrite it; never
           past the chunk's bytes, which another thread writes */
        if (J->tab && end - pos >= TEXT_TAB_W) memcpy(out + pos, J->tab + TEXT_TAB_W * k, TEXT_TAB_W);
        else memcpy(out + pos, J->dict_bytes + a, (size_t)len);
        pos += len;
    }
}

static void *text_worker(void *arg) {
    TextJob *J = (TextJob *)arg;
    for (;;) {
        if (__atomic_load_n(&J->err, __ATOMIC_RELAXED)) break;
        int64_t c = __atomic_fetch_add(&J->next, 1, __ATOMIC_RELAXED);
        if (c >= J->nchunks) break;
        int64_t r0 = c * TEXT_CHUNK, r1 = r0 + TEXT_CHUNK < J->n ? r0 + TEXT_CHUNK : J->n;
        if (!J->write) {
            int bad = 0;
            J->chunk[c] = text_chunk_bytes(J, r0, r1, &bad);
            if (bad) __atomic_store_n(&J->err, 1, __ATOMIC_RELAXED);
        } else {
            text_chunk_write(J, r0, r1, J->chunk[c], J->chunk[c + 1]);
        }
    }
    return NULL;
}

static int any_nonzero_i64(const int64_t *a, int64_t n) {
    int64_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t o = (uint64_t)a[i] | (uint64_t)a[i + 1] | (uint64_t)a[i + 2] | (uint64_t)a[i + 3] |
                     (uint64_t)a[i + 4] | (uint64_t)a[i + 5] | (uint64_t)a[i + 6] | (uint64_t)a[i + 7];
        if (o) return 1;
    }
    for (; i < n; i++) if (a[i]) return 1;
    return 0;
}

static int text_job_init(const AuraFile *f, uint32_t column_idx, const void *values, const int64_t *exc,
                         const uint8_t *nulls, int64_t n, TextJob *J) {
    if (!f || column_idx >= f->schema.num_columns || n < 0 || (n && !values)) return AURA_ERR_ARGS;
    const AuraColumn *sl = &f->schema.columns[column_idx];
    if (!col_has_dict(sl)) return AURA_ERR_ARGS;
    memset(J, 0, sizeof *J);
    J->form = sl->text_form;
    J->col = sl;
    J->nulls = nulls;
    J->n = n;
    if (sl->text_form == AURA_TEXT_UUID) aura_once(&hex2_once, hex2_init);
    if (sl->text_form == AURA_TEXT_UUID) J->b16 = (const uint8_t *)values;
    else if (sl->text_form) J->v = (const int64_t *)values;
    else J->ids = (const int32_t *)values;
    static const int64_t zero_off = 0;
    J->dict_offs = &zero_off;
    int need_dict = !sl->text_form;
    if (sl->text_form && exc && any_nonzero_i64(exc, n)) {
        J->exc = exc;
        need_dict = f->str_count[column_idx] > 0;
    }
    if (need_dict) {
        int rc = aura_file_str_dict(f, column_idx, &J->ndict, &J->dict_offs, &J->dict_bytes);
        if (rc != AURA_OK) return rc;
    }
    return AURA_OK;
}

/* Measure byte total and build chunk[0 .. nchunks] prefix offsets (caller frees *out_chunk).
   For fixed-width UUID/TEMPLATE without exceptions or nulls, computes offsets in O(nchunks) with zero row pass. */
static int64_t text_measure(TextJob *J, int32_t nthreads, int64_t **out_chunk) {
    *out_chunk = NULL;
    J->nchunks = (J->n + TEXT_CHUNK - 1) / TEXT_CHUNK;
    if (J->n == 0) return 0;
    int64_t *chunk = (int64_t *)malloc(sizeof(int64_t) * (size_t)(J->nchunks + 1));
    if (!chunk) return AURA_ERR_NOMEM;
    if ((J->form == AURA_TEXT_UUID || J->form == AURA_TEXT_TEMPLATE) && !J->exc && !J->nulls) {
        const int64_t w = text_form_len(J, 0);
        if (w > 0 && J->n > INT64_MAX / w) { free(chunk); return AURA_ERR_CORRUPT; }
        const int64_t total = J->n * w;
        for (int64_t c = 0; c < J->nchunks; c++) chunk[c] = c * TEXT_CHUNK * w;
        chunk[J->nchunks] = total;
        *out_chunk = chunk;
        return total;
    }
    J->chunk = chunk;
    J->next = 0;
    J->err = 0;
    J->write = 0;
    if (J->nchunks > 1)
        run_pool_job_work(text_worker, J, J->nchunks, J->n * 8, POOL_MIN_WORK_BYTES, nthreads);
    else
        text_worker(J);
    if (J->err) { free(chunk); return AURA_ERR_CORRUPT; }
    int64_t total = 0;
    for (int64_t c = 0; c < J->nchunks; c++) { int64_t b = chunk[c]; chunk[c] = total; total += b; }
    chunk[J->nchunks] = total;
    *out_chunk = chunk;
    return total;
}

/* Fill offsets + bytes reusing chunk[0 .. nchunks] computed by text_measure (eliminates redundant count pass). */
static int64_t text_fill(TextJob *J, int64_t *chunk, int64_t total, int32_t nthreads) {
    if (J->offs32 && J->offs64) return AURA_ERR_ARGS;
    if (!J->out || (!J->offs32 && !J->offs64)) return AURA_ERR_ARGS;
    if (J->n == 0) {
        if (J->offs32) J->offs32[0] = 0; else J->offs64[0] = 0;
        return 0;
    }
    if (J->offs32 && total > INT32_MAX) return AURA_ERR_ARGS;
    uint8_t *tab = NULL;
    if (J->form == AURA_TEXT_DICT && J->ndict > 0 && J->ndict <= TEXT_TAB_MAX && J->n >= 4 * J->ndict) {
        int64_t maxlen = 0;
        for (int64_t k = 0; k < J->ndict; k++) {
            int64_t len = J->dict_offs[k + 1] - J->dict_offs[k];
            if (len > maxlen) maxlen = len;
        }
        if (maxlen <= TEXT_TAB_W && (tab = (uint8_t *)calloc((size_t)J->ndict, TEXT_TAB_W)) != NULL)
            for (int64_t k = 0; k < J->ndict; k++)
                memcpy(tab + TEXT_TAB_W * k, J->dict_bytes + J->dict_offs[k],
                       (size_t)(J->dict_offs[k + 1] - J->dict_offs[k]));
    }
    J->tab = tab;
    J->chunk = chunk;
    J->next = 0;
    J->write = 1;
    if (J->nchunks > 1)
        run_pool_job_work(text_worker, J, J->nchunks, J->n * 8 + total, POOL_MIN_WORK_BYTES, nthreads);
    else
        text_worker(J);
    if (J->offs32) J->offs32[J->n] = (int32_t)total; else J->offs64[J->n] = total;
    free(tab);
    return total;
}

int64_t aura_file_text(const AuraFile *f, uint32_t column_idx, const void *values, const int64_t *exc,
                       const uint8_t *nulls, int64_t n, int32_t *offs32, int64_t *offs64, uint8_t *out,
                       int32_t nthreads) {
    if (offs32 && offs64) return AURA_ERR_ARGS;
    if (out && !offs32 && !offs64) return AURA_ERR_ARGS;
    TextJob J;
    int rc = text_job_init(f, column_idx, values, exc, nulls, n, &J);
    if (rc != AURA_OK) return rc;
    J.offs32 = offs32;
    J.offs64 = offs64;
    J.out = out;
    int64_t *chunk = NULL;
    int64_t total = text_measure(&J, nthreads, &chunk);
    if (total < 0) return total;
    if (out) total = text_fill(&J, chunk, total, nthreads);
    free(chunk);
    return total;
}

/* Blocks decoded by the reads of this process (aura_blocks_decoded) */
static uint64_t g_blocks_decoded;
uint64_t aura_blocks_decoded(void) { return __atomic_load_n(&g_blocks_decoded, __ATOMIC_RELAXED); }

typedef struct {
    const AuraFile  *file;
    int64_t          b0, b1;
    int64_t          base_p0, base_c0;
    const int64_t   *list;      /* a read of listed blocks: entry k of [b0, b1) is block list[k], whose rows go to */
    const int64_t   *list_p0;   /* list_p0[k] / list_c0[k] of the output buffers */
    const int64_t   *list_c0;
    AuraMask         exec_mask;
    AuraMask         want_mask;
    AuraColOut      *out_cols;
    int64_t        **out_gc;
    const DepthSink *dsink;
    int              verify_crc;
    int              use_nt;
    int64_t          next_idx;
    const uint32_t  *preload_dicts;
    int64_t          npreload_dicts;
    int64_t          dict_next;
    int              rc;
} ReadJob;

static size_t out_elem_size(const AuraColumn *sl) {
    switch (sl->phys_kind) {
        case AURA_KIND_BOOL:    return 1;
        case AURA_KIND_STR:     return 4;
        case AURA_KIND_BYTES16: return 16;
        default:                return 8;
    }
}

static void *read_worker(void *arg) {
    ReadJob *J = (ReadJob *)arg;
    WorkerScratch *ws = tls_ws_take();
    if (!ws) {
        int z = 0;
        __atomic_compare_exchange_n(&J->rc, &z, AURA_ERR_NOMEM, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        return NULL;
    }
    const AuraFile *f = J->file;
    /* Overlap independent STR dictionary decode with block decoding across pool workers. */
    while (J->preload_dicts && __atomic_load_n(&J->rc, __ATOMIC_RELAXED) == 0) {
        const int64_t di = __atomic_fetch_add(&J->dict_next, 1, __ATOMIC_RELAXED);
        if (di >= J->npreload_dicts) break;
        const int64_t *doffs = NULL;
        const uint8_t *dbytes = NULL;
        int64_t cnt = 0;
        (void)aura_file_str_dict(f, J->preload_dicts[di], &cnt, &doffs, &dbytes);
    }
    for (;;) {
        if (__atomic_load_n(&J->rc, __ATOMIC_RELAXED) != 0) break;
        const int64_t k = __atomic_fetch_add(&J->next_idx, 1, __ATOMIC_RELAXED);
        if (k >= J->b1) break;
        const int64_t b = J->list ? J->list[k] : k;
        const AuraBlockInfo *bi = &f->blocks[b];
        const uint8_t *bptr = f->data + bi->offset;
        if (J->verify_crc && aura_crc32(bptr, (int64_t)bi->len, 0) != bi->crc32) {
            int z = 0;
            __atomic_compare_exchange_n(&J->rc, &z, AURA_ERR_CRC, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            break;
        }
        ws->cur_block = k - J->b0;
        __atomic_fetch_add(&g_blocks_decoded, 1, __ATOMIC_RELAXED);
        int rc = decode_block_isa(&f->schema, f->str_count, ws, bptr, (int64_t)bi->len,
                              bi->parent_rows, bi->child_rows, bi->child_row0,
                              J->list ? J->list_p0[k] : bi->parent_row0 - J->base_p0,
                              J->list ? J->list_c0[k] : bi->child_row0 - J->base_c0,
                              &J->exec_mask, &J->want_mask, J->out_cols, J->out_gc,
                              J->dsink, J->use_nt);
        if (rc != AURA_OK) {
            int z = 0;
            __atomic_compare_exchange_n(&J->rc, &z, rc, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            break;
        }
    }
    tls_ws_give(ws);
    return NULL;
}

static int64_t read_job_work_bytes(const ReadJob *J) {
    const AuraFile *f = J->file;
    const AuraSchema *s = &f->schema;
    int64_t tot_p = 0, tot_c = 0, comp = 0;
    for (int64_t k = J->b0; k < J->b1; k++) {
        const AuraBlockInfo *bi = &f->blocks[J->list ? J->list[k] : k];
        tot_p += bi->parent_rows;
        tot_c += bi->child_rows;
        comp += (int64_t)bi->len;
    }
    int64_t bytes = J->verify_crc ? (comp >> 2) : 0;
    if (J->dsink) {
        bytes += (tot_p + tot_c) * 16;
        return bytes;
    }
    int64_t p_w = 0, c_w = 0;
    for (uint32_t i = 0; i < s->num_columns; i++) {
        if (!mask_has(&J->exec_mask, i)) continue;
        int64_t esz = (int64_t)out_elem_size(&s->columns[i]);
        if (s->columns[i].axis) c_w += esz;
        else p_w += esz;
    }
    if (J->out_gc && s->num_groups > 0) p_w += 8LL * s->num_groups;
    bytes += tot_p * p_w + tot_c * c_w;
    for (int64_t di = 0; di < J->npreload_dicts; di++)
        bytes += f->dicts[J->preload_dicts[di]].total * 2;
    return bytes;
}

static int run_read_job(ReadJob *J, int32_t nthreads) {
    int64_t nitems = (J->b1 - J->b0) + J->npreload_dicts;
    if (nitems <= 1 || nthreads == 1) {
        read_worker(J);
        return J->rc;
    }
    run_pool_job_work(read_worker, J, nitems, read_job_work_bytes(J), POOL_MIN_WORK_BYTES, nthreads);
    return J->rc;
}

/* Bitmap output writes whole bytes, so every block but the last of the range must hold a multiple of 8 rows
   on the axis of a column read as a bitmap (else two blocks would share a byte) */
static int blocks_aligned(const AuraFile *f, int64_t b0, int64_t b1) {
    if (!f || b0 < 0 || b1 < b0 || b1 > f->nblocks) return 0;
    int mask = 3; /* bit 0 = parent 8-row aligned, bit 1 = child 8-row aligned */
    for (int64_t b = b0; b + 1 < b1 && mask; b++) {
        if (f->blocks[b].parent_rows & 7) mask &= ~1;
        if (f->blocks[b].child_rows & 7)  mask &= ~2;
    }
    return mask;
}

static int read_blocks_preload(const AuraFile *f, int64_t b0, int64_t b1,
                               const AuraMask *want_mask, AuraColOut *out_cols,
                               int64_t **out_group_counts, int32_t nthreads, int verify_crc,
                               const uint32_t *preload_dicts, int64_t npreload_dicts) {
    if (!f || !want_mask || b0 < 0 || b1 < b0 || b1 > f->nblocks) return AURA_ERR_ARGS;
    if (out_cols) {
        int aligned = blocks_aligned(f, b0, b1);
        for (uint32_t i = 0; i < f->schema.num_columns; i++)
            if (mask_has(want_mask, i) && (out_cols[i].out_is_f64 & OUT_BITMAPS) &&
                !((aligned >> f->schema.columns[i].axis) & 1))
                return AURA_ERR_ARGS;
    }
    if (b0 == b1) return AURA_OK;

    AuraMask exec_mask;
    aura_file_deps_mask(f, want_mask, &exec_mask);
    int64_t tot_p = 0, tot_c = 0;
    for (int64_t b = b0; b < b1; b++) { tot_p += f->blocks[b].parent_rows; tot_c += f->blocks[b].child_rows; }
    int n_out_cols = mask_count(want_mask);
    int use_nt = ((tot_p + tot_c) * 8LL * (n_out_cols ? n_out_cols : 1)) >= NT_THRESH;

    ReadJob J = {
        .file           = f,
        .b0             = b0,
        .b1             = b1,
        .base_p0        = f->blocks[b0].parent_row0,
        .base_c0        = f->blocks[b0].child_row0,
        .exec_mask      = exec_mask,
        .want_mask      = *want_mask,
        .out_cols       = out_cols,
        .out_gc         = out_group_counts,
        .dsink          = NULL,
        .verify_crc     = verify_crc,
        .use_nt         = use_nt,
        .next_idx       = b0,
        .preload_dicts  = preload_dicts,
        .npreload_dicts = npreload_dicts,
        .dict_next      = 0,
        .rc             = AURA_OK
    };
    return run_read_job(&J, nthreads);
}

int aura_file_read_blocks(const AuraFile *f, int64_t b0, int64_t b1,
                          const AuraMask *want_mask, AuraColOut *out_cols,
                          int64_t **out_group_counts, int32_t nthreads, int verify_crc) {
    return read_blocks_preload(f, b0, b1, want_mask, out_cols, out_group_counts, nthreads, verify_crc, NULL, 0);
}

/* The same for the n blocks of `blocks` (ascending, each once), one after the other in the buffers: all of them
   are one job of the pool, so blocks that do not touch decode side by side like a range does */
static int read_block_list(const AuraFile *f, const int64_t *blocks, int64_t n, const AuraMask *want_mask,
                           AuraColOut *out_cols, int64_t **out_group_counts, int32_t nthreads, int verify_crc) {
    if (n <= 0) return AURA_OK;
    int64_t *at = (int64_t *)malloc(sizeof(int64_t) * 2 * (size_t)n);
    if (!at) return AURA_ERR_NOMEM;
    int64_t tot_p = 0, tot_c = 0;
    for (int64_t k = 0; k < n; k++) {
        at[k] = tot_p;
        at[n + k] = tot_c;
        tot_p += f->blocks[blocks[k]].parent_rows;
        tot_c += f->blocks[blocks[k]].child_rows;
    }
    int n_out_cols = mask_count(want_mask);
    ReadJob J = {
        .file       = f,
        .b0         = 0,
        .b1         = n,
        .list       = blocks,
        .list_p0    = at,
        .list_c0    = at + n,
        .want_mask  = *want_mask,
        .out_cols   = out_cols,
        .out_gc     = out_group_counts,
        .dsink      = NULL,
        .verify_crc = verify_crc,
        .use_nt     = ((tot_p + tot_c) * 8LL * (n_out_cols ? n_out_cols : 1)) >= NT_THRESH,
        .next_idx   = 0,
        .rc         = AURA_OK
    };
    aura_file_deps_mask(f, want_mask, &J.exec_mask);
    int rc = run_read_job(&J, nthreads);
    free(at);
    return rc;
}

int aura_file_read_depth_ex(const AuraFile *f, int64_t b0, int64_t b1, int32_t depth,
                            int as_float, int64_t *out_ts, uint8_t *out_ts_nulls,
                            void *out_bid_px, void *out_bid_qty,
                            void *out_ask_px, void *out_ask_qty,
                            int32_t nthreads, int verify_crc) {
    if (!f || b0 < 0 || b1 < b0 || b1 > f->nblocks || depth < 1 || depth > 64) return AURA_ERR_ARGS;
    if (!out_bid_px || !out_bid_qty || !out_ask_px || !out_ask_qty) return AURA_ERR_ARGS;
    {
        int has_px = 0, has_qty = 0;
        for (uint32_t i = 0; i < f->schema.num_columns; i++) {
            if (f->schema.columns[i].pred_op == AURA_OP_LADDER) has_px = 1;
            if (f->schema.columns[i].pred_op == AURA_OP_STATE) has_qty = 1;
        }
        if (!has_px || !has_qty || f->schema.key_mode != AURA_KEY_GROUP_PRICE) return AURA_ERR_SCHEMA;
    }
    if (b0 == b1) return AURA_OK;

    /* Needs the ladder (price) column, the primary state (quantity) column and optionally the timestamp */
    AuraMask want = {{0}}, exec = {{0}}, none = {{0}};
    for (uint32_t i = 0; i < f->schema.num_columns; i++) {
        if (f->schema.columns[i].pred_op == AURA_OP_LADDER) mask_set(&want, i);
        if (f->schema.columns[i].pred_op == AURA_OP_STATE) { mask_set(&want, i); break; }
    }
    if ((out_ts || out_ts_nulls) && f->schema.ts_column >= 0) mask_set(&want, (uint32_t)f->schema.ts_column);
    aura_file_deps_mask(f, &want, &exec);

    DepthSink ds = {
        .depth_k  = depth,
        .as_float = as_float,
        .out_ts   = out_ts,
        .out_ts_nulls = out_ts_nulls,
        .bid_px   = out_bid_px,
        .bid_qty  = out_bid_qty,
        .ask_px   = out_ask_px,
        .ask_qty  = out_ask_qty
    };
    ReadJob J = {
        .file       = f,
        .b0         = b0,
        .b1         = b1,
        .base_p0    = f->blocks[b0].parent_row0,
        .base_c0    = f->blocks[b0].child_row0,
        .exec_mask  = exec,
        .want_mask  = none,
        .out_cols   = NULL,
        .out_gc     = NULL,
        .dsink      = &ds,
        .verify_crc = verify_crc,
        .use_nt     = 0,
        .next_idx   = b0,
        .rc         = AURA_OK
    };
    return run_read_job(&J, nthreads);
}

/* ---- Replay arrays (docs/replay.md) ------------------------------------------------------------------- */
struct AuraReplay {
    int64_t          nblocks, ngroups;
    AuraReplayBlock *blk;
    void           **mem;
    int64_t         *group_rows;
    uint32_t         ncols;
    void            *gcol[AURA_MAX_COLUMNS];
    uint8_t         *gnull[AURA_MAX_COLUMNS];
    int32_t          nv;                        /* values of every block */
    int32_t          vcol[MAX_STATE_COLS];      /* the file column of each */
    uint8_t          cstate[AURA_MAX_COLUMNS];  /* AURA_REPLAY_COL_* */
};

void aura_replay_free(AuraReplay *r) {
    if (!r) return;
    for (int64_t b = 0; b < r->nblocks; b++) if (r->mem) aura_aligned_free(r->mem[b]);
    free(r->mem);
    free(r->blk);
    aura_aligned_free(r->group_rows);
    for (uint32_t i = 0; i < AURA_MAX_COLUMNS; i++) { aura_aligned_free(r->gcol[i]); aura_aligned_free(r->gnull[i]); }
    free(r);
}

static void *replay_alloc(size_t n) {
    const size_t sz = (n + 63) / 64 * 64 + 64;
    void *p = aura_aligned_alloc(64, sz);
    if (p) memset(p, 0, sz);
    return p;
}

/* Unzeroed allocation for replay buffers that worker threads overwrite completely; only the trailing alignment
   padding past n is zeroed so the main thread avoids page-faulting multi-MiB arrays before parallel decode. */
static void *replay_alloc_raw(size_t n) {
    const size_t sz = (n + 63) / 64 * 64 + 64;
    uint8_t *p = (uint8_t *)aura_aligned_alloc(64, sz);
    if (p) memset(p + n, 0, sz - n);
    return p;
}

int aura_file_read_replay(const AuraFile *f, int64_t b0, int64_t b1, int32_t nthreads, int verify_crc,
                          uint32_t flags, AuraReplay **out) {
    if (!f || !out || b0 < 0 || b1 < b0 || b1 > f->nblocks ||
        (flags & ~(AURA_REPLAY_GROUP_COLUMNS | AURA_REPLAY_FIRST_VALUE)))
        return AURA_ERR_ARGS;
    *out = NULL;
    const AuraSchema *s = &f->schema;
    int lad = -1, st = -1;
    for (uint32_t i = 0; i < s->num_columns; i++) {
        if (s->columns[i].pred_op == AURA_OP_LADDER && lad < 0) lad = (int)i;
        if (s->columns[i].pred_op == AURA_OP_STATE && st < 0) st = (int)i;
    }
    if (lad < 0 || st < 0 || s->key_mode != AURA_KEY_GROUP_PRICE || s->num_groups != 2) return AURA_ERR_SCHEMA;
    AuraReplay *r = (AuraReplay *)calloc(1, sizeof(AuraReplay));
    if (!r) return AURA_ERR_NOMEM;
    /* The values: the STATE columns in column order (the first is the quantity and always one; a STATE column has
       neither nulls nor exceptions, aura_schema_validate), without the ones the flags leave out. Every other column
       of the level axis but the price is stored per row: the file has no starting value for it. */
    ReplayOutT ro;
    memset(&ro, 0, sizeof(ro));
    for (uint32_t i = 0, sc = 0; i < s->num_columns; i++) {
        const AuraColumn *sl = &s->columns[i];
        if (sl->pred_op != AURA_OP_STATE) {
            r->cstate[i] = sl->axis == 1 && (int)i != lad ? AURA_REPLAY_COL_PER_ROW : AURA_REPLAY_COL_OTHER;
            continue;
        }
        if (sc >= MAX_STATE_COLS) break; /* a schema holds at most MAX_STATE_COLS (aura_schema_validate) */
        if (sc > 0 && (flags & AURA_REPLAY_SKIP_VALUE(sc))) r->cstate[i] = AURA_REPLAY_COL_SKIPPED;
        else {
            r->cstate[i] = AURA_REPLAY_COL_VALUE;
            r->vcol[r->nv] = (int32_t)i;
            ro.vsc[r->nv++] = (uint8_t)sc;
        }
        sc++;
    }
    ro.nv = r->nv;
    /* a source is a 32-bit row number, and the starting book sits below row 0 */
    for (int64_t b = b0; r->nv > 1 && b < b1; b++)
        if (f->blocks[b].child_rows >= (1LL << 30)) { free(r); return AURA_ERR_ARGS; }
    r->nblocks = b1 - b0;
    for (int64_t b = b0; b < b1; b++) r->ngroups += f->blocks[b].parent_rows;
    r->ncols = s->num_columns;
    r->blk = (AuraReplayBlock *)calloc((size_t)(r->nblocks ? r->nblocks : 1), sizeof(AuraReplayBlock));
    r->mem = (void **)calloc((size_t)(r->nblocks ? r->nblocks : 1), sizeof(void *));
    r->group_rows = (int64_t *)replay_alloc_raw(8 * (size_t)r->ngroups);
    if (!r->blk || !r->mem || !r->group_rows) { aura_replay_free(r); return AURA_ERR_NOMEM; }
    /* the message columns when asked for, as aura_file_read_blocks writes them with out_is_f64 = 0 */
    AuraMask want = {{0}}, exec = {{0}};
    AuraColOut cols[AURA_MAX_COLUMNS];
    memset(cols, 0, sizeof(cols));
    for (uint32_t i = 0; i < s->num_columns && (flags & AURA_REPLAY_GROUP_COLUMNS); i++) {
        const AuraColumn *sl = &s->columns[i];
        if (sl->axis != 0 || sl->phys_kind == AURA_KIND_BYTES16) continue;
        r->gcol[i] = replay_alloc_raw(out_elem_size(sl) * (size_t)r->ngroups);
        if (!r->gcol[i]) { aura_replay_free(r); return AURA_ERR_NOMEM; }
        if (sl->column_flags & AURA_COL_NULLABLE) {
            r->gnull[i] = (uint8_t *)replay_alloc_raw((size_t)r->ngroups);
            if (!r->gnull[i]) { aura_replay_free(r); return AURA_ERR_NOMEM; }
        }
        cols[i].data = r->gcol[i];
        cols[i].nulls = r->gnull[i];
        mask_set(&want, i);
    }
    AuraMask need = want;
    mask_set(&need, (uint32_t)lad);
    for (int j = 0; j < r->nv; j++) mask_set(&need, (uint32_t)r->vcol[j]); /* vcol[0] is the first STATE column */
    for (uint32_t i = 0; i < s->num_columns; i++) /* the snapshot flags decide the clears */
        if (s->columns[i].column_flags & AURA_COL_SNAP_CLEAR) mask_set(&need, i);
    aura_file_deps_mask(f, &need, &exec);
    if (b0 == b1) { *out = r; return AURA_OK; }
    ro.blk = r->blk;
    ro.mem = r->mem;
    ro.group_rows = r->group_rows;
    DepthSink ds;
    memset(&ds, 0, sizeof(ds));
    ds.replay = &ro;
    ReadJob J = {
        .file       = f,
        .b0         = b0,
        .b1         = b1,
        .base_p0    = f->blocks[b0].parent_row0,
        .base_c0    = f->blocks[b0].child_row0,
        .exec_mask  = exec,
        .want_mask  = want,
        .out_cols   = cols,
        .out_gc     = NULL,
        .dsink      = &ds,
        .verify_crc = verify_crc,
        .use_nt     = 0,
        .next_idx   = b0,
        .rc         = AURA_OK
    };
    int rc = run_read_job(&J, nthreads);
    for (int64_t b = 0; rc == AURA_OK && b < r->nblocks; b++)
        if (!r->mem[b] && f->blocks[b0 + b].child_rows + f->blocks[b0 + b].parent_rows > 0) rc = AURA_ERR_CORRUPT;
    if (rc != AURA_OK) { aura_replay_free(r); return rc; }
    *out = r;
    return AURA_OK;
}

int64_t aura_replay_num_blocks(const AuraReplay *r) { return r ? r->nblocks : 0; }
const AuraReplayBlock *aura_replay_block(const AuraReplay *r, int64_t i) {
    return (r && i >= 0 && i < r->nblocks) ? &r->blk[i] : NULL;
}
int64_t aura_replay_groups(const AuraReplay *r) { return r ? r->ngroups : 0; }
const int64_t *aura_replay_group_rows(const AuraReplay *r) { return r ? r->group_rows : NULL; }
const void *aura_replay_group_column(const AuraReplay *r, uint32_t column, const uint8_t **nulls) {
    if (nulls) *nulls = NULL;
    if (!r || column >= r->ncols) return NULL;
    if (nulls) *nulls = r->gnull[column];
    return r->gcol[column];
}
int32_t aura_replay_values(const AuraReplay *r) { return r ? r->nv : 0; }
int32_t aura_replay_value_column(const AuraReplay *r, int32_t j) { return (r && j >= 0 && j < r->nv) ? r->vcol[j] : -1; }
int aura_replay_column_state(const AuraReplay *r, uint32_t column) {
    return (r && column < r->ncols) ? r->cstate[column] : AURA_REPLAY_COL_OTHER;
}
void aura_replay_values_at(const AuraReplayBlock *o, int32_t value, const int32_t *src, int64_t n, void *out) {
    if (!o || o->values < 2 || value < 0 || value >= o->values || !src || !out) return;
    if (o->value_width[value] == 32) {
        const uint32_t *v = (const uint32_t *)o->value[value];
        uint32_t *q = (uint32_t *)out;
        for (int64_t k = 0; k < n; k++) q[k] = v[src[k]];
    } else {
        const int64_t *v = (const int64_t *)o->value[value];
        int64_t *q = (int64_t *)out;
        for (int64_t k = 0; k < n; k++) q[k] = v[src[k]];
    }
}

/* The stepping helper: the core's apply (rarr_rows of the instruction-set variant in use) on the result's arrays */
#if defined(AURA_X86)
AURA_TGT_AVX2_PASS static void rarr_rows_avx2_pass(RArr *A, int64_t i0, int64_t i1, uint32_t *ob, uint32_t *oa,
                                                   void *oq0, void *oq1);
AURA_TGT_AVX2_PASS static int64_t rarr_above_call_avx2_pass(const RArr *A, int vw, int64_t k, int64_t end, int use_neon);
#endif
static inline int64_t rbook_above_isa(const RArr *A, int avx2, int neon, int vw, int64_t k, int64_t end) {
#if defined(AURA_X86)
    if (avx2) return rarr_above_call_avx2_pass(A, vw, k, end, 0);
#endif
    (void)avx2;
    return rarr_above_call(A, vw, k, end, neon);
}
static void rarr_rows_isa(RArr *A, int avx2, int64_t i0, int64_t i1, uint32_t *ob, uint32_t *oa, void *oq0,
                          void *oq1) {
#if defined(AURA_X86)
    if (avx2) { rarr_rows_avx2_pass(A, i0, i1, ob, oa, oq0, oq1); return; }
#endif
    (void)avx2;
    rarr_rows(A, i0, i1, ob, oa, oq0, oq1);
}
#if defined(AURA_X86)
AURA_TGT_AVX2_PASS static int rtop_run_avx2_pass(const int64_t *gr, int64_t lim, uint32_t *se, int64_t *kp,
                                                int64_t *ep);
AURA_TGT_AVX2_PASS static int64_t rtop_pack32_avx2_pass(const uint8_t *sm, int nc, int vals, int ns, int ng,
                                                        uint32_t *ob, uint32_t *oa, void *oq0, void *oq1,
                                                        uint32_t *os0, uint32_t *os1, uint32_t *og, uint32_t *orow,
                                                        uint32_t row0, int64_t n, int64_t *done, uint32_t *gm);
AURA_TGT_AVX2_PASS static int64_t rtop_pack64_avx2_pass(const uint8_t *sm, int nc, int vals, int ns, int ng,
                                                        uint32_t *ob, uint32_t *oa, void *oq0, void *oq1,
                                                        uint32_t *os0, uint32_t *os1, uint32_t *og, uint32_t *orow,
                                                        uint32_t row0, int64_t n, int64_t *done, uint32_t *gm);
#endif
/* the same for a block with several values (the book of sources) */
#if defined(AURA_X86)
AURA_TGT_AVX2_PASS static void rsrc_rows_avx2_pass(RSrc *A, int64_t i0, int64_t i1, uint32_t *ob, uint32_t *oa,
                                                   void *oq0, void *oq1, int32_t *os0, int32_t *os1, const RSrcX *X);
#endif
static void rsrc_rows_isa(RSrc *A, int avx2, int64_t i0, int64_t i1, uint32_t *ob, uint32_t *oa, void *oq0,
                          void *oq1, int32_t *os0, int32_t *os1, const RSrcX *X) {
#if defined(AURA_X86)
    if (avx2) { rsrc_rows_avx2_pass(A, i0, i1, ob, oa, oq0, oq1, os0, os1, X); return; }
#endif
    (void)avx2;
    rsrc_rows(A, i0, i1, ob, oa, oq0, oq1, os0, os1, X);
}

struct AuraReplayBook {
    const AuraReplay *r;
    RArr              A;       /* a read with one value: the book of sizes */
    RSrc              S;       /* a read with several values: the book of sources (in bk too) */
    int               vals;    /* the read's values */
    void             *bk;      /* the largest block's levels + 16 sizes */
    int64_t           blk;     /* the current block (nblocks: past the end) */
    int64_t           row, grp, gend, ci; /* next row, next group, end row of that group, next clear entry */
    int64_t           cend;    /* the end row of the group of clear entry ci (the block's rows when none is left) */
    int               avx2;    /* the instruction-set variant, read once */
    int               neon;    /* ARM64 NEON active, read once */
    int               stale;   /* 1: a rows-type call moved the position: the messages that end at or before `row`
                                  count as passed (rbook_pass_groups brings grp and gend up to date). 0: grp is the
                                  position's message exactly, gend its end, and a message that ends at `row` is
                                  not passed yet (the calls that step by message) */
    /* The scratch of the calls for backtest logic: lazily allocated on first call to messages/changes/at */
    void             *smem;
    uint32_t         *sb, *sa; /* best bid and ask index */
    void             *sq0, *sq1; /* their sizes (room for 8 bytes per entry) */
    int32_t          *ss0, *ss1; /* their sources (several values) */
    uint32_t         *se;      /* se[j]: the rows of the first j messages of a run of messages (rbook_run) */
    uint32_t         *sg;      /* the message of every row of a step (the changed rows with their messages) */
    uint32_t         *sc, *so; /* at a list of times: the asks before message j of a run; direct scratch offsets */
    int64_t          *sp;      /* at a list of times: the running maximum of a run's message times */
};

static int rbook_ensure_smem(AuraReplayBook *b) {
    if (__builtin_expect(b->smem != NULL, 1)) return AURA_OK;
    b->smem = replay_alloc(RB_SMEM);
    if (!b->smem) return AURA_ERR_NOMEM;
    uint8_t *sm = (uint8_t *)b->smem;
    b->sq0 = sm + RB_OFF_Q0;
    b->sq1 = sm + RB_OFF_Q1;
    b->sb = (uint32_t *)(sm + RB_OFF_B);
    b->sa = (uint32_t *)(sm + RB_OFF_A);
    b->ss0 = (int32_t *)(sm + RB_OFF_S0);
    b->ss1 = (int32_t *)(sm + RB_OFF_S1);
    b->se = (uint32_t *)(sm + RB_OFF_E);
    b->sg = (uint32_t *)(sm + RB_OFF_G);
    b->sc = (uint32_t *)(sm + RB_OFF_C);
    b->so = (uint32_t *)(sm + RB_OFF_O);
    b->sp = (int64_t *)(sm + RB_OFF_P);
    return AURA_OK;
}

/* Rows of that scratch: RB_CHUNK, and its layout RB_OFF_* (book_replay.c) */

/* cend for the clear entry ci, walking the groups from the position (each group once per block in all) */
static void rbook_cend(AuraReplayBook *b) {
    const AuraReplayBlock *o = &b->r->blk[b->blk];
    if (b->ci >= o->clears) { b->cend = o->rows; return; }
    const int64_t *gr = b->r->group_rows + o->group0;
    int64_t g = b->grp, ge = b->gend;
    while (g < (int64_t)o->clear_group[b->ci]) ge += gr[++g];
    b->cend = ge;
}

/* Apply the clears of the groups that end at the position and step over them (and over empty groups) */
static void rbook_pass_groups(AuraReplayBook *b) {
    const AuraReplayBlock *o = &b->r->blk[b->blk];
    if (b->ci >= o->clears && b->row >= o->rows) { /* no clears left, every row applied: all groups passed */
        b->grp = o->groups;
        b->gend = o->rows;
        return;
    }
    const int64_t *gr = b->r->group_rows + o->group0;
    int cleared = 0;
    while (b->grp < o->groups && b->gend <= b->row) {
        int64_t k0 = b->ci;
        while (b->ci < o->clears && o->clear_group[b->ci] == (uint32_t)b->grp) b->ci++;
        if (b->ci > k0) {
            if (b->vals > 1) rsrc_clear(&b->S, o->clear_index + k0, b->ci - k0);
            else rarr_clear(&b->A, o->clear_index + k0, b->ci - k0);
            cleared = 1;
        }
        b->grp++;
        if (b->grp < o->groups) b->gend += gr[b->grp];
    }
    if (cleared) rbook_cend(b);
}

static void rbook_load(AuraReplayBook *b, int64_t blk) {
    b->blk = blk;
    b->row = b->grp = b->ci = 0;
    if (blk >= b->r->nblocks) return;
    const AuraReplayBlock *o = &b->r->blk[blk];
    if (b->vals > 1) {
        RSrc *S = &b->S;
        S->idx = o->index;
        S->v0 = o->value[0];
        S->iw = o->index_width;
        S->vw = o->value_width[0];
        S->nb = o->bid_levels;
        S->nt = o->levels;
        S->src = (int32_t *)b->bk;
        rsrc_load(S);
    } else {
        RArr *A = &b->A;
        A->idx = o->index;
        A->size = o->size;
        A->iw = o->index_width;
        A->vw = o->size_width;
        A->nb = o->bid_levels;
        A->nt = o->levels;
        A->bk = b->bk;
        rarr_load(A, o->start);
    }
    b->gend = o->groups ? b->r->group_rows[o->group0] : 0;
    rbook_cend(b);
    b->stale = 0; /* before the block's first message: one without rows is passed by the first call that moves */
}

int aura_replay_book_open(const AuraReplay *r, AuraReplayBook **out) {
    if (!r || !out) return AURA_ERR_ARGS;
    AuraReplayBook *b = (AuraReplayBook *)calloc(1, sizeof(AuraReplayBook));
    if (!b) return AURA_ERR_NOMEM;
    int64_t maxl = 0;
    for (int64_t k = 0; k < r->nblocks; k++) if (r->blk[k].levels > maxl) maxl = r->blk[k].levels;
    b->bk = replay_alloc(8 * (size_t)(maxl + 16));
    if (!b->bk) { free(b); return AURA_ERR_NOMEM; }
    b->r = r;
    b->vals = r->nv;
    b->avx2 = isa() >= ISA_AVX2;
    b->neon = isa() == ISA_NEON;
    rbook_load(b, 0);
    *out = b;
    return AURA_OK;
}

void aura_replay_book_close(AuraReplayBook *b) {
    if (!b) return;
    aura_aligned_free(b->bk);
    aura_aligned_free(b->smem);
    free(b);
}

/* past the last row of the current block: load the next one (a rows-type call: messages without rows at the
   block's end count as passed) */
static int rbook_next_block(AuraReplayBook *b) {
    while (b->blk < b->r->nblocks && b->row >= b->r->blk[b->blk].rows) rbook_load(b, b->blk + 1);
    return b->blk < b->r->nblocks;
}

/* the rows of a read with several values (aura_replay_book_rows below, with the sources as two more outputs, and
   with bv / av, value j at both bests into bv[j] / av[j] where they are given: 32-bit values in the apply itself,
   64-bit ones read at the sources afterwards) */
__attribute__((noinline)) static int64_t rbook_rows_src(AuraReplayBook *b, int64_t n, uint32_t *bid_index, uint32_t *ask_index,
                                                        void *bid_size, void *ask_size, int32_t *bid_src, int32_t *ask_src,
                                                        void *const *bv, void *const *av) {
    if (!rbook_next_block(b)) return 0;
    const AuraReplayBlock *o = &b->r->blk[b->blk];
    const size_t es = o->size_width == 32 ? 4 : 8;
    int64_t done = 0, end = b->row + n < o->rows ? b->row + n : o->rows;
    if (b->row < end) b->stale = 1;
    while (b->row < end) {
        const int64_t e = b->cend < end ? b->cend : end;
        if (e > b->row) {
            RSrcX X;
            X.n = 0;
            for (int j = 1; bv && j < o->values; j++) {
                if (!bv[j] || !av[j] || o->value_width[j] != 32) continue;
                X.v[X.n] = (const uint32_t *)o->value[j];
                X.o0[X.n] = (uint32_t *)bv[j] + done;
                X.o1[X.n++] = (uint32_t *)av[j] + done;
            }
            rsrc_rows_isa(&b->S, b->avx2, b->row, e, bid_index ? bid_index + done : NULL, ask_index ? ask_index + done : NULL,
                          bid_size ? (uint8_t *)bid_size + es * (size_t)done : NULL,
                          ask_size ? (uint8_t *)ask_size + es * (size_t)done : NULL, bid_src ? bid_src + done : NULL,
                          ask_src ? ask_src + done : NULL, bv ? &X : NULL);
            for (int j = 1; bv && j < o->values; j++) {
                if (!bv[j] || !av[j] || o->value_width[j] != 64) continue;
                aura_replay_values_at(o, j, bid_src + done, e - b->row, (int64_t *)bv[j] + done);
                aura_replay_values_at(o, j, ask_src + done, e - b->row, (int64_t *)av[j] + done);
            }
        }
        done += e - b->row;
        b->row = e;
        if (b->row >= b->cend) rbook_pass_groups(b);
    }
    return done;
}

/* the rows of a read with one value */
static inline int64_t rbook_rows_one(AuraReplayBook *b, int64_t n, uint32_t *bid_index, uint32_t *ask_index,
                                     void *bid_size, void *ask_size) {
    if (!rbook_next_block(b)) return 0;
    const AuraReplayBlock *o = &b->r->blk[b->blk];
    const size_t es = o->size_width == 32 ? 4 : 8;
    int64_t done = 0, end = b->row + n < o->rows ? b->row + n : o->rows;
    if (b->row < end) b->stale = 1;
    while (b->row < end) {
        /* to the end of the next group with clears at most */
        const int64_t e = b->cend < end ? b->cend : end;
        if (e > b->row)
            rarr_rows_isa(&b->A, b->avx2, b->row, e, bid_index ? bid_index + done : NULL, ask_index ? ask_index + done : NULL,
                          bid_size ? (uint8_t *)bid_size + es * (size_t)done : NULL,
                          ask_size ? (uint8_t *)ask_size + es * (size_t)done : NULL);
        done += e - b->row;
        b->row = e;
        /* groups are passed only where one has clears (cend) or at the block's end; the position's group is
           brought up to date when it is asked for (no group without clears is passed by then) */
        if (b->row >= b->cend) rbook_pass_groups(b);
    }
    return done;
}

int64_t aura_replay_book_rows(AuraReplayBook *b, int64_t n, uint32_t *bid_index, uint32_t *ask_index,
                              void *bid_size, void *ask_size) {
    if (!b || n < 0 || (bid_index && (!ask_index || !bid_size || !ask_size))) return AURA_ERR_ARGS;
    if (b->vals > 1) return rbook_rows_src(b, n, bid_index, ask_index, bid_size, ask_size, NULL, NULL, NULL, NULL);
    return rbook_rows_one(b, n, bid_index, ask_index, bid_size, ask_size);
}

int64_t aura_replay_book_rows_src(AuraReplayBook *b, int64_t n, uint32_t *bid_index, uint32_t *ask_index,
                                  void *bid_size, void *ask_size, int32_t *bid_src, int32_t *ask_src) {
    if (!b || n < 0 || b->vals < 2 || !bid_index || !ask_index || !bid_size || !ask_size || !bid_src || !ask_src)
        return AURA_ERR_ARGS;
    return rbook_rows_src(b, n, bid_index, ask_index, bid_size, ask_size, bid_src, ask_src, NULL, NULL);
}

int64_t aura_replay_book_rows_values(AuraReplayBook *b, int64_t n, uint32_t *bid_index, uint32_t *ask_index,
                                     int32_t *bid_src, int32_t *ask_src, void *const *bid_values, void *const *ask_values) {
    if (!b || n < 0 || b->vals < 2 || !bid_index || !ask_index || !bid_src || !ask_src || !bid_values || !ask_values ||
        !bid_values[0] || !ask_values[0])
        return AURA_ERR_ARGS;
    return rbook_rows_src(b, n, bid_index, ask_index, bid_values[0], ask_values[0], bid_src, ask_src, bid_values, ask_values);
}

int64_t aura_replay_book_groups(AuraReplayBook *b, int64_t n) {
    if (!b || n < 0) return AURA_ERR_ARGS;
    if (n == 0 || !rbook_next_block(b)) return 0;
    rbook_pass_groups(b);
    b->stale = 1;
    const AuraReplayBlock *o = &b->r->blk[b->blk];
    const int64_t *gr = b->r->group_rows + o->group0;
    const int64_t g0 = b->grp, gt = b->grp + n < o->groups ? b->grp + n : o->groups;
    int64_t e = b->gend; /* the end row of group gt - 1 */
    for (int64_t g = b->grp + 1; g < gt; g++) e += gr[g];
    if (e > b->row && b->vals > 1) rbook_rows_src(b, e - b->row, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
    else if (e > b->row) rbook_rows_one(b, e - b->row, NULL, NULL, NULL, NULL);
    rbook_pass_groups(b);
    return b->grp - g0;
}

int aura_replay_book_best(const AuraReplayBook *b, AuraBest *out) {
    if (!b || !out) return AURA_ERR_ARGS;
    if (b->blk < b->r->nblocks && b->stale) rbook_pass_groups((AuraReplayBook *)b); /* the position's group, lazily */
    memset(out, 0, sizeof(*out));
    out->block = b->blk;
    out->row = b->row;
    out->group = b->grp;
    if (b->blk >= b->r->nblocks) {
        out->bid_price = out->ask_price = INT64_MIN;
        return AURA_OK;
    }
    const AuraReplayBlock *o = &b->r->blk[b->blk];
    if (b->vals > 1) { /* the sizes at the bests' sources (0 at source -1) */
        const RSrc *S = &b->S;
        out->bid_index = S->b0;
        out->ask_index = S->b1;
        out->bid_price = S->b0 < S->nb ? o->price[S->b0] : INT64_MIN;
        out->bid_size = aura_value_at(o, 0, S->s0);
        out->ask_price = S->b1 < S->nt ? o->price[S->b1] : INT64_MIN;
        out->ask_size = aura_value_at(o, 0, S->s1);
        return AURA_OK;
    }
    const RArr *A = &b->A;
    out->bid_index = A->b0;
    out->ask_index = A->b1;
    out->bid_price = A->b0 < A->nb ? o->price[A->b0] : INT64_MIN;
    out->bid_size = A->b0 < A->nb ? A->q0 : 0;
    out->ask_price = A->b1 < A->nt ? o->price[A->b1] : INT64_MIN;
    out->ask_size = A->b1 < A->nt ? A->q1 : 0;
    return AURA_OK;
}

int aura_replay_book_best_values(const AuraReplayBook *b, int64_t *bid_values, int64_t *ask_values) {
    if (!b || !bid_values || !ask_values) return AURA_ERR_ARGS;
    AuraBest best;
    aura_replay_book_best(b, &best); /* brings the position's group up to date */
    for (int j = 0; j < b->vals; j++) bid_values[j] = ask_values[j] = 0;
    if (b->blk >= b->r->nblocks) return AURA_OK;
    const AuraReplayBlock *o = &b->r->blk[b->blk];
    if (b->vals > 1) {
        for (int j = 0; j < b->vals; j++) {
            bid_values[j] = aura_value_at(o, j, b->S.s0);
            ask_values[j] = aura_value_at(o, j, b->S.s1);
        }
    } else {
        bid_values[0] = best.bid_size;
        ask_values[0] = best.ask_size;
    }
    return AURA_OK;
}

int aura_replay_book_top(const AuraReplayBook *b, int32_t depth, int64_t *bid_price, int64_t *bid_size,
                         int64_t *ask_price, int64_t *ask_size) {
    if (!b || depth < 0 || !bid_price || !bid_size || !ask_price || !ask_size) return AURA_ERR_ARGS;
    const int ok = b->blk < b->r->nblocks;
    const AuraReplayBlock *o = ok ? &b->r->blk[b->blk] : NULL;
    const RArr *A = &b->A;
    const RSrc *S = &b->S;
    const int vals = b->vals > 1;
/* the size at index k: the book of sizes, or value 0 at the level's source */
#define RB_SIZE(k) (vals ? aura_value_at(o, 0, S->src[k])                                                             \
                         : A->vw == 32 ? (int64_t)((const uint32_t *)A->bk)[k] : ((const int64_t *)A->bk)[k])
    for (int side = 0; side < 2; side++) {
        int64_t *px = side ? ask_price : bid_price, *qt = side ? ask_size : bid_size;
        const int64_t end = ok ? (side ? o->levels : o->bid_levels) : 0;
        int64_t k = ok ? (vals ? (side ? S->b1 : S->b0) : (side ? A->b1 : A->b0)) : 0;
        int32_t d = 0;
        if (!vals && A->vw == 32) {
            const uint32_t *bk32 = (const uint32_t *)A->bk;
            for (; d < depth && k < end; d++) {
                px[d] = o->price[k];
                qt[d] = (int64_t)bk32[k];
                if (d + 1 < depth) {
                    if (k + 1 < end && bk32[k + 1] != 0) k++;
                    else k = rbook_above_isa(A, b->avx2, b->neon, 32, k, end);
                }
            }
        } else if (!vals) {
            const int64_t *bk64 = (const int64_t *)A->bk;
            for (; d < depth && k < end; d++) {
                px[d] = o->price[k];
                qt[d] = bk64[k];
                if (d + 1 < depth) {
                    if (k + 1 < end && bk64[k + 1] > 0) k++;
                    else k = rbook_above_isa(A, b->avx2, b->neon, 64, k, end);
                }
            }
        } else {
            for (; d < depth && k < end; d++) {
                px[d] = o->price[k];
                qt[d] = RB_SIZE(k);
                if (d + 1 < depth) k = rsrc_above(S, S->vw, k, end);
            }
        }
        for (; d < depth; d++) { px[d] = INT64_MIN; qt[d] = 0; }
    }
#undef RB_SIZE
    return AURA_OK;
}

/* ---- Calls for backtest logic (docs/replay.md): the top of the book once per message, at the rows that changed
   it, and at a list of times. All of them run the batched apply (rarr_rows, rsrc_rows) into the book's scratch
   and read the tops they want from it, so the apply is the one every other call uses. ---- */

/* The outputs a call was given: all four of a top, and the sources as a pair for a read with several values only */
static int rtops_ok(const AuraReplayBook *b, const AuraTops *t) {
    if (!t->bid_index || !t->ask_index || !t->bid_size || !t->ask_size) return 0;
    if (!t->bid_src != !t->ask_src) return 0;
    return b->vals > 1 || !t->bid_src;
}

/* The top of the book as it stands into entry k of six arrays (sizes of 8 bytes when w64, else 4; os0 may be
   NULL), as the rows calls write it: bid_levels / levels and size 0 on an empty side, source -1 */
static inline void rbook_state(const AuraReplayBook *b, uint32_t *ob, uint32_t *oa, void *oq0, void *oq1, int32_t *os0,
                               int32_t *os1, int64_t k, int w64) {
    int64_t i0, i1, q0, q1, s0 = -1, s1 = -1;
    if (b->vals > 1) {
        const RSrc *S = &b->S;
        i0 = S->b0; i1 = S->b1; s0 = S->s0; s1 = S->s1;
        q0 = S->v0 ? RS_V0(S, S->vw, s0) : 0;
        q1 = S->v0 ? RS_V0(S, S->vw, s1) : 0;
    } else {
        const RArr *A = &b->A;
        i0 = A->b0; i1 = A->b1;
        q0 = A->b0 < A->nb ? A->q0 : 0;
        q1 = A->b1 < A->nt ? A->q1 : 0;
    }
    ob[k] = (uint32_t)i0;
    oa[k] = (uint32_t)i1;
    if (w64) { ((int64_t *)oq0)[k] = q0; ((int64_t *)oq1)[k] = q1; }
    else { ((uint32_t *)oq0)[k] = (uint32_t)q0; ((uint32_t *)oq1)[k] = (uint32_t)q1; }
    if (os0) { os0[k] = (int32_t)s0; os1[k] = (int32_t)s1; }
}

/* The position as the calls that step by message need it: every message a rows-type call went past is passed, and a
   block whose every message is passed is left for the next (the last block is kept: its book is the read's last).
   0: no message is left in the read. */
static int rbook_exact(AuraReplayBook *b) {
    if (b->blk >= b->r->nblocks) return 0;
    if (b->stale) { rbook_pass_groups(b); b->stale = 0; }
    while (b->grp >= b->r->blk[b->blk].groups) {
        if (b->blk + 1 >= b->r->nblocks) return 0;
        rbook_load(b, b->blk + 1);
    }
    return 1;
}

/* Rows [row, e) of the block applied; with `out` their tops into the scratch (at most RB_CHUNK rows), entry -1 the
   top before them */
static void rbook_apply(AuraReplayBook *b, int64_t e, int out) {
    const AuraReplayBlock *o = &b->r->blk[b->blk];
    if (e > o->rows) e = o->rows;
    if (out) rbook_state(b, b->sb, b->sa, b->sq0, b->sq1, b->ss0, b->ss1, -1, o->size_width == 64);
    if (e <= b->row) return;
    if (b->vals > 1)
        rsrc_rows_isa(&b->S, b->avx2, b->row, e, out ? b->sb : NULL, out ? b->sa : NULL, out ? b->sq0 : NULL,
                      out ? b->sq1 : NULL, out ? b->ss0 : NULL, out ? b->ss1 : NULL, NULL);
    else
        rarr_rows_isa(&b->A, b->avx2, b->row, e, out ? b->sb : NULL, out ? b->sa : NULL, out ? b->sq0 : NULL,
                      out ? b->sq1 : NULL);
    b->row = e;
}

/* The next run of messages (the position exact, a message left in the block): up to mmax messages from the
   position, none with clears, at most RB_CHUNK rows together. se[j] becomes the rows of the first j. Returns their
   number; 0 when the next message has clears or more rows left than the scratch holds (rbook_single takes it). The
   loop leaves once per run, not per message. */
static int64_t rbook_run(AuraReplayBook *b, int64_t mmax) {
    const AuraReplayBlock *o = &b->r->blk[b->blk];
    const int64_t *gr = b->r->group_rows + o->group0 + b->grp;
    int64_t lim = (b->ci < o->clears ? (int64_t)o->clear_group[b->ci] : o->groups) - b->grp;
    if (lim > mmax) lim = mmax;
    if (lim > RB_CHUNK) lim = RB_CHUNK;
    uint32_t *se = b->se;
    int64_t e = b->gend - b->row, k = 0;
    se[0] = 0;
#if defined(AURA_X86)
    if (b->avx2 && e <= RB_CHUNK && rtop_run_avx2_pass(gr, lim, se, &k, &e)) return k; /* 8 messages a step */
#elif defined(AURA_ARM64)
    if (b->neon && e <= RB_CHUNK && rtop_run_neon(gr, lim, se, &k, &e)) return k; /* 4 messages a step */
#endif
    while (k < lim && e <= RB_CHUNK) {
        se[++k] = (uint32_t)e;
        if (k < lim) e += gr[k];
    }
    return k;
}

/* The first k messages of a run slice (se_cur[0] == se_base): their rows, and tops into scratch when out */
static void rbook_run_apply_off(AuraReplayBook *b, const uint32_t *se_cur, uint32_t se_base, int64_t k, int out) {
    const AuraReplayBlock *o = &b->r->blk[b->blk];
    const int64_t e = b->row + (int64_t)(se_cur[k] - se_base);
    rbook_apply(b, e, out);
    if (k == 0) return; /* nothing applied: the position may be inside a message, whose end stays */
    b->grp += k;
    b->gend = b->grp < o->groups ? e + b->r->group_rows[o->group0 + b->grp] : o->rows;
}

static void rbook_run_apply(AuraReplayBook *b, int64_t k, int out) {
    rbook_run_apply_off(b, b->se, 0, k, out);
}

/* The next message alone: its rows, then its clears; its top is the book's state */
static void rbook_single(AuraReplayBook *b) {
    const AuraReplayBlock *o = &b->r->blk[b->blk];
    rbook_apply(b, b->gend, 0);
    const int64_t k0 = b->ci;
    while (b->ci < o->clears && o->clear_group[b->ci] == (uint32_t)b->grp) b->ci++;
    if (b->ci > k0) {
        if (b->vals > 1) rsrc_clear(&b->S, o->clear_index + k0, b->ci - k0);
        else rarr_clear(&b->A, o->clear_index + k0, b->ci - k0);
    }
    b->grp++;
    b->gend = b->grp < o->groups ? b->gend + b->r->group_rows[o->group0 + b->grp] : o->rows;
    if (b->ci > k0) rbook_cend(b);
}

/* The tops after the first 1 .. k messages of a run from the scratch into entries at .. at + k - 1 of the outputs:
   per message one load and one store per array at a position the group counts gave (a message without rows at
   the run's start reads entry -1, the top before the run) */
static void rbook_gather(const AuraReplayBook *b, int64_t k, const AuraTops *t, int64_t at, int w64) {
    const uint32_t *se = b->se + 1;
    uint32_t *ob = t->bid_index + at, *oa = t->ask_index + at;
    if (w64) {
        const int64_t *s0 = (const int64_t *)b->sq0, *s1 = (const int64_t *)b->sq1;
        int64_t *q0 = (int64_t *)t->bid_size + at, *q1 = (int64_t *)t->ask_size + at;
        for (int64_t j = 0; j < k; j++) {
            const int64_t p = (int64_t)se[j] - 1;
            ob[j] = b->sb[p]; oa[j] = b->sa[p]; q0[j] = s0[p]; q1[j] = s1[p];
        }
    } else {
        const uint32_t *s0 = (const uint32_t *)b->sq0, *s1 = (const uint32_t *)b->sq1;
        uint32_t *q0 = (uint32_t *)t->bid_size + at, *q1 = (uint32_t *)t->ask_size + at;
        for (int64_t j = 0; j < k; j++) {
            const int64_t p = (int64_t)se[j] - 1;
            ob[j] = b->sb[p]; oa[j] = b->sa[p]; q0[j] = s0[p]; q1[j] = s1[p];
        }
    }
    if (t->bid_src) {
        int32_t *o0 = t->bid_src + at, *o1 = t->ask_src + at;
        for (int64_t j = 0; j < k; j++) {
            const int64_t p = (int64_t)se[j] - 1;
            o0[j] = b->ss0[p]; o1[j] = b->ss1[p];
        }
    }
}

int64_t aura_replay_book_messages(AuraReplayBook *b, int64_t n, const AuraTops *out, int64_t *row_end) {
    if (!b || n < 0 || (out && !rtops_ok(b, out))) return AURA_ERR_ARGS;
    if (n == 0 || !rbook_exact(b)) return 0;
    if (rbook_ensure_smem(b) != AURA_OK) return AURA_ERR_NOMEM;
    const AuraReplayBlock *o = &b->r->blk[b->blk];
    const int w64 = o->size_width == 64;
    if (n > o->groups - b->grp) n = o->groups - b->grp;
    for (int64_t done = 0; done < n;) {
        const int64_t k = rbook_run(b, n - done), r0 = b->row;
        if (k == 0) {
            rbook_single(b);
            if (out) rbook_state(b, out->bid_index, out->ask_index, out->bid_size, out->ask_size, out->bid_src, out->ask_src, done, w64);
            if (row_end) row_end[done] = b->row;
            done++;
            continue;
        }
        rbook_run_apply(b, k, out != NULL);
        if (out) rbook_gather(b, k, out, done, w64);
        if (row_end) for (int64_t j = 0; j < k; j++) row_end[done + j] = r0 + b->se[j + 1];
        done += k;
    }
    return n;
}

/* The message of every row of rows [r0, e) into sg (rtop_groups). grp and gend may lag behind r0 (a rows-type call
   does not walk the messages); they end as the message of row e - 1 and its end. */
#if defined(AURA_X86)
AURA_TGT_AVX2_PASS static int64_t rtop_merge4_avx2_pass(const int64_t *tm, int64_t mm, const int64_t *ta, int64_t cap,
                                                       const uint32_t *se, uint32_t se_base, uint32_t *so, int64_t *lx);
AURA_TGT_AVX2_PASS static void rtop_groups_avx2_pass(uint32_t *sg, const int64_t *gr, int64_t r0, int64_t e,
                                                     int64_t last, int64_t *grp, int64_t *gend);
#endif
static void rbook_row_groups_at(AuraReplayBook *b, int64_t r0, int64_t e, int64_t *grp, int64_t *gend) {
    const AuraReplayBlock *o = &b->r->blk[b->blk];
    const int64_t *gr = b->r->group_rows + o->group0;
#if defined(AURA_X86)
    if (b->avx2) { rtop_groups_avx2_pass(b->sg, gr, r0, e, o->groups - 1, grp, gend); return; }
#endif
    rtop_groups(b->sg, gr, r0, e, o->groups - 1, grp, gend);
}
static void rbook_row_groups(AuraReplayBook *b, int64_t r0, int64_t e) {
    rbook_row_groups_at(b, r0, e, &b->grp, &b->gend);
}

/* The same as marks (the SIMD pack counts them): a byte per row of [r0, e), 1 at the first row of every message that
   starts after row r0, else 0. Returns the message of row r0; returns -1 immediately (leaving b->grp/gend untouched)
   if an empty message falls inside (r0, e), so the caller falls back to rbook_row_groups once with zero double-work. */
static int64_t rbook_row_marks(AuraReplayBook *b, int64_t r0, int64_t e) {
    const AuraReplayBlock *o = &b->r->blk[b->blk];
    const int64_t *gr = b->r->group_rows + o->group0, last = o->groups - 1;
    uint8_t *mk = (uint8_t *)b->smem + RB_OFF_M; /* entry i: row r0 + i */
    memset(mk, 0, (size_t)(e - r0) + 8);
    int64_t g = b->grp, ge = b->gend;
    while (ge <= r0 && g < last) ge += gr[++g]; /* messages that end at or before row r0 */
    const int64_t g0 = g, n = e - r0;
    int64_t at = ge - r0; /* message g's end, from r0 */
    while (at < n && g < last) {
        mk[at] = 1;
        const int64_t step = gr[++g];
        if (__builtin_expect(step == 0, 0)) return -1;
        at += step;
    }
    b->grp = g;
    b->gend = at + r0;
    return g0;
}

/* Rows 0 .. n - 1 of the scratch packed (for scalar pass or tail rows after the last SIMD step): a byte per row that
   says whether its top differs from the row before, then every output by a loop of one store and one add */
static int64_t rbook_pack(const AuraReplayBook *b, int64_t i0, int64_t n, int cmp_sizes, int w64, uint32_t row0,
                          const AuraTops *t, int64_t at, uint32_t *orow, uint32_t *ogrp) {
    uint8_t m[RB_CHUNK];
    const uint32_t *sb = b->sb, *sa = b->sa;
    for (int64_t i = i0; i < n; i++) m[i] = (uint8_t)((sb[i] != sb[i - 1]) | (sa[i] != sa[i - 1]));
    if (cmp_sizes && b->vals > 1) {
        const int32_t *s0 = b->ss0, *s1 = b->ss1;
        for (int64_t i = i0; i < n; i++) m[i] |= (uint8_t)((s0[i] != s0[i - 1]) | (s1[i] != s1[i - 1]));
    } else if (cmp_sizes && w64) {
        const int64_t *q0 = (const int64_t *)b->sq0, *q1 = (const int64_t *)b->sq1;
        for (int64_t i = i0; i < n; i++) m[i] |= (uint8_t)((q0[i] != q0[i - 1]) | (q1[i] != q1[i - 1]));
    } else if (cmp_sizes) {
        const uint32_t *q0 = (const uint32_t *)b->sq0, *q1 = (const uint32_t *)b->sq1;
        for (int64_t i = i0; i < n; i++) m[i] |= (uint8_t)((q0[i] != q0[i - 1]) | (q1[i] != q1[i - 1]));
    }
    int64_t k = 0;
#define RB_PACK(T, SRC, DST)                                                                                         \
    do {                                                                                                             \
        const T *src_ = (const T *)(SRC);                                                                            \
        T *dst_ = (T *)(DST) + at;                                                                                   \
        k = 0;                                                                                                       \
        for (int64_t i = i0; i < n; i++) { dst_[k] = src_[i]; k += m[i]; }                                           \
    } while (0)
    RB_PACK(uint32_t, sb, t->bid_index);
    RB_PACK(uint32_t, sa, t->ask_index);
    if (w64) { RB_PACK(int64_t, b->sq0, t->bid_size); RB_PACK(int64_t, b->sq1, t->ask_size); }
    else { RB_PACK(uint32_t, b->sq0, t->bid_size); RB_PACK(uint32_t, b->sq1, t->ask_size); }
    if (t->bid_src) { RB_PACK(int32_t, b->ss0, t->bid_src); RB_PACK(int32_t, b->ss1, t->ask_src); }
    if (ogrp) RB_PACK(uint32_t, b->sg, ogrp);
#undef RB_PACK
    k = 0;
    for (int64_t i = i0; i < n; i++) { orow[at + k] = row0 + (uint32_t)i; k += m[i]; }
    return k;
}

int64_t aura_replay_book_changes(AuraReplayBook *b, int64_t n, int levels_only, const AuraTops *out, uint32_t *row,
                                 uint32_t *group, int64_t *changes) {
    if (!b || n < 0 || !out || !rtops_ok(b, out) || !row || !changes) return AURA_ERR_ARGS;
    *changes = 0;
    if (n == 0 || !rbook_next_block(b)) return 0;
    const AuraReplayBlock *o = &b->r->blk[b->blk];
    if (o->rows > (int64_t)UINT32_MAX) return AURA_ERR_ARGS; /* a row number is 32 bits */
    if (rbook_ensure_smem(b) != AURA_OK) return AURA_ERR_NOMEM;
    const int w64 = o->size_width == 64;
    const size_t qes = w64 ? 8 : 4;
    const int use_simd = b->avx2 || b->neon;
    const int64_t start = b->row, end = b->row + n < o->rows ? b->row + n : o->rows;
    int64_t k = 0;
    b->stale = 1;
    while (b->row < end) {
        /* the clears of messages that end here (the top before the next row is the top after them) */
        if (b->row >= b->cend) rbook_pass_groups(b);
        int64_t e = b->cend < end ? b->cend : end;
        if (e > b->row + RB_CHUNK) e = b->row + RB_CHUNK;
        if (e <= b->row) break; /* only when the group counts do not cover the rows */
        const int64_t r0 = b->row, len = e - r0;
        rbook_apply(b, e, 1);
        /* the message of each row: marks when SIMD packing with no empty messages, else rbook_row_groups once */
        int marks = group && use_simd;
        uint32_t gm = 0;
        if (marks) {
            const int64_t g0_m = rbook_row_marks(b, r0, e);
            if (__builtin_expect(g0_m < 0, 0)) { marks = 0; rbook_row_groups(b, r0, e); }
            else gm = (uint32_t)g0_m;
        } else if (group) {
            rbook_row_groups(b, r0, e);
        }
        if (b->row >= b->cend) { /* this row ends a message with clears: its top is the top after them */
            rbook_pass_groups(b);
            rbook_state(b, b->sb, b->sa, b->sq0, b->sq1, b->ss0, b->ss1, len - 1, w64);
        }
        const int64_t k0 = k;
        int64_t i0 = 0;
#if defined(AURA_X86)
        if (b->avx2) {
            if (!w64)
                k += rtop_pack32_avx2_pass((const uint8_t *)b->smem, levels_only ? 2 : 4, b->vals, out->bid_src != NULL,
                                           marks, out->bid_index + k, out->ask_index + k,
                                           (uint8_t *)out->bid_size + qes * (size_t)k,
                                           (uint8_t *)out->ask_size + qes * (size_t)k,
                                           out->bid_src ? (uint32_t *)out->bid_src + k : NULL,
                                           out->ask_src ? (uint32_t *)out->ask_src + k : NULL,
                                           marks ? group + k : NULL, row + k, (uint32_t)r0, len, &i0, &gm);
            else
                k += rtop_pack64_avx2_pass((const uint8_t *)b->smem, levels_only ? 2 : 4, b->vals, out->bid_src != NULL,
                                           marks, out->bid_index + k, out->ask_index + k,
                                           (uint8_t *)out->bid_size + qes * (size_t)k,
                                           (uint8_t *)out->ask_size + qes * (size_t)k,
                                           out->bid_src ? (uint32_t *)out->bid_src + k : NULL,
                                           out->ask_src ? (uint32_t *)out->ask_src + k : NULL,
                                           marks ? group + k : NULL, row + k, (uint32_t)r0, len, &i0, &gm);
        }
#elif defined(AURA_ARM64)
        if (b->neon)
            k += rtop_pack_neon((const uint8_t *)b->smem, levels_only ? 2 : 4, b->vals, out->bid_src != NULL,
                                marks, w64, out->bid_index + k, out->ask_index + k,
                                (uint8_t *)out->bid_size + qes * (size_t)k,
                                (uint8_t *)out->ask_size + qes * (size_t)k,
                                out->bid_src ? (uint32_t *)out->bid_src + k : NULL,
                                out->ask_src ? (uint32_t *)out->ask_src + k : NULL,
                                marks ? group + k : NULL, row + k, (uint32_t)r0, len, &i0, &gm);
#else
        (void)qes;
#endif
        if (group && !marks && k > k0) { /* empty-message fallback: gather group once for changed rows only */
            for (int64_t i = k0; i < k; i++) group[i] = b->sg[row[i] - (uint32_t)r0];
        }
        if (marks && i0 < len) { /* tail rows after the last SIMD step: messages in sg from the marks */
            const uint8_t *mk = (const uint8_t *)b->smem + RB_OFF_M;
            for (int64_t i = i0; i < len; i++) { gm += mk[i]; b->sg[i] = gm; }
        }
        if (i0 < len) k += rbook_pack(b, i0, len, !levels_only, w64, (uint32_t)r0, out, k, row, group);
    }
    *changes = k;
    return b->row - start;
}

/* Entries i0 .. i1 - 1 of the outputs of aura_replay_book_at (sizes as int64_t in every block) filled with entry p
   of the scratch */
static void rtops_fill(const AuraReplayBook *b, const AuraTops *t, int64_t i0, int64_t i1, int64_t p, int w64) {
    if (i0 >= i1) return;
    const uint32_t vb = b->sb[p], va = b->sa[p];
    const int64_t v0 = w64 ? ((const int64_t *)b->sq0)[p] : (int64_t)((const uint32_t *)b->sq0)[p];
    const int64_t v1 = w64 ? ((const int64_t *)b->sq1)[p] : (int64_t)((const uint32_t *)b->sq1)[p];
    for (int64_t i = i0; i < i1; i++) t->bid_index[i] = vb;
    for (int64_t i = i0; i < i1; i++) t->ask_index[i] = va;
    for (int64_t i = i0; i < i1; i++) ((int64_t *)t->bid_size)[i] = v0;
    for (int64_t i = i0; i < i1; i++) ((int64_t *)t->ask_size)[i] = v1;
    if (t->bid_src) {
        const int32_t s0 = b->ss0[p], s1 = b->ss1[p];
        for (int64_t i = i0; i < i1; i++) t->bid_src[i] = s0;
        for (int64_t i = i0; i < i1; i++) t->ask_src[i] = s1;
    }
}

/* Count of sorted entries in times[0 .. n) strictly below t, via gallop + binary search: O(log(c + 1)). */
static inline int64_t rbook_count_before(const int64_t *times, int64_t n, int64_t t) {
    if (n <= 0 || times[0] >= t) return 0;
    int64_t lo = 0, step = 1;
    while (step < n && times[step] < t) { lo = step; step <<= 1; }
    int64_t hi = step < n ? step : n;
    while (lo + 1 < hi) {
        const int64_t mid = lo + ((hi - lo) >> 1);
        if (times[mid] < t) lo = mid;
        else hi = mid;
    }
    return hi;
}

/* Dense-ask merge: computes ONLY sc[0 .. J - 1] (the ask offset before message j) via gallop without writing dead
   so[] entries and without capping asks at RB_CHUNK, handling any number of asks across the cached run in one pass. */
static int64_t rbook_merge_sc(AuraReplayBook *b, const int64_t *tm, int64_t mm, const int64_t *times, int64_t a,
                              int64_t n, int64_t *msgs) {
    uint32_t *sc = b->sc;
    const int64_t alim = n - a > (1LL << 28) ? a + (1LL << 28) : n;
    int64_t j = 0, x = a;
    while (j < mm && x < alim) {
        const int64_t tj = tm[j];
        if (times[x] < tj) x += rbook_count_before(times + x, alim - x, tj);
        if (x >= alim) break;
        sc[j++] = (uint32_t)(x - a);
    }
    *msgs = j;
    return x - a;
}

/* The asks from `a` on against the times tm[0 .. mm) of a run slice: so[i] receives direct scratch offset
   se_cur[j] - se_base (eliminating double indirection in rbook_at_gather), sc[j] the asks before message j. */
static int64_t rbook_merge(AuraReplayBook *b, const int64_t *tm, int64_t mm, const uint32_t *se_cur, uint32_t se_base,
                           const int64_t *times, int64_t a, int64_t n, int64_t *msgs) {
    uint32_t *so = b->so, *sc = b->sc;
    const int64_t aend = n - a < RB_CHUNK ? n : a + RB_CHUNK;
    int64_t j = 0, x = a;
    while (j < mm && x < aend) {
        const int64_t tj = tm[j];
        const uint32_t sv = se_cur[j] - se_base;
        int64_t c;
        if (x + 4 <= n) {
            c = (int64_t)(times[x] < tj) + (times[x + 1] < tj) + (times[x + 2] < tj) + (times[x + 3] < tj);
            for (int t = 0; t < 4; t++) so[x - a + t] = sv;
            if (__builtin_expect(c == 4, 0)) {
                const int64_t x0 = x + 4;
                x = x0;
                while (x + 8 <= aend && times[x + 7] < tj) x += 8;
                for (int64_t i = x0; i < x; i++) so[i - a] = sv;
                continue;
            }
        } else { /* the last asks of the call */
            c = 0;
            while (x + c < n && times[x + c] < tj) { so[x + c - a] = sv; c++; }
            if (x + c == n) { x = n; break; } /* no ask at or after this message */
        }
        x += c;
        sc[j++] = (uint32_t)(x - a);
    }
    *msgs = j;
    return x - a;
}

/* The same for asks that are few against the messages: writes direct scratch offset se_cur[lo] - se_base into so[]. */
static int64_t rbook_rank(AuraReplayBook *b, const int64_t *tm, int64_t mm, const uint32_t *se_cur, uint32_t se_base,
                          const int64_t *times, int64_t a, int64_t n, int64_t *msgs) {
    int64_t *pm = b->sp, top = INT64_MIN;
    for (int64_t j = 0; j < mm; j++) {
        top = tm[j] > top ? tm[j] : top;
        pm[j] = top;
    }
    const int64_t aend = n - a < RB_CHUNK ? n : a + RB_CHUNK;
    uint32_t *so = b->so;
    int64_t x = a, most = 0;
    for (; x < aend; x++) {
        const int64_t t = times[x];
        int64_t lo = 0;
        for (int64_t len = mm; len > 1;) { /* the count of messages at or before the ask is in lo .. lo + len */
            const int64_t half = len >> 1;
            lo += pm[lo + half - 1] <= t ? half : 0;
            len -= half;
        }
        lo += pm[lo] <= t;
        if (lo == mm) break;
        so[x - a] = se_cur[lo] - se_base;
        most = lo > most ? lo : most; /* the last ask's when the asks are sorted */
    }
    *msgs = x < aend ? mm : most;
    return x - a;
}

/* Asks i0 .. i1 - 1 of a run (entries a + i of the outputs) from the scratch: so[i] already holds the direct
   scratch end offset (se_cur[j] - se_base) on every path, eliminating se[so[i]] double indirection. */
static void rbook_at_gather(const AuraReplayBook *b, const AuraTops *out, int64_t a, int64_t i0, int64_t i1,
                            const uint32_t *so, int w64) {
    const uint32_t *sb = b->sb, *sa = b->sa;
    uint32_t *ob = out->bid_index + a, *oa = out->ask_index + a;
    int64_t *q0 = (int64_t *)out->bid_size + a, *q1 = (int64_t *)out->ask_size + a;
#define RB_GATHER(T)                                                                                                   \
    do {                                                                                                               \
        const T *s0 = (const T *)b->sq0, *s1 = (const T *)b->sq1;                                                      \
        for (int64_t i = i0; i < i1; i++) {                                                                            \
            __asm__("" : "+r"(i));                                                                                     \
            const int64_t p = (int64_t)so[i] - 1;                                                                      \
            ob[i] = sb[p]; oa[i] = sa[p]; q0[i] = (int64_t)s0[p]; q1[i] = (int64_t)s1[p];                              \
        }                                                                                                              \
    } while (0)
    if (w64) RB_GATHER(int64_t);
    else RB_GATHER(uint32_t);
#undef RB_GATHER
    if (out->bid_src)
        for (int64_t i = i0; i < i1; i++) {
            const int64_t p = (int64_t)so[i] - 1;
            out->bid_src[a + i] = b->ss0[p]; out->ask_src[a + i] = b->ss1[p];
        }
}

int64_t aura_replay_book_at(AuraReplayBook *b, const int64_t *message_time, const int64_t *times, int64_t n,
                            const AuraTops *out, int64_t *block) {
    if (!b || n < 0 || !message_time || (!times && n) || !out || !rtops_ok(b, out) || b->r->nblocks == 0)
        return AURA_ERR_ARGS;
    const AuraReplay *r = b->r;
    const int more = rbook_exact(b);
    const int64_t blk = b->blk < r->nblocks ? b->blk : r->nblocks - 1;
    const AuraReplayBlock *o = &r->blk[blk];
    const int w64 = o->size_width == 64;
    if (block) *block = blk;
    if (n == 0) return 0;
    if (rbook_ensure_smem(b) != AURA_OK) return AURA_ERR_NOMEM;
    int64_t a = 0;
    int64_t run_off = 0, run_end = 0; /* cached rbook_run slice b->se[run_off .. run_end] across chunks */
    while (more && a < n && b->grp < o->groups) {
        const int64_t *tm = message_time + o->group0 + b->grp;
        /* Quiet-gap fast path: answer all asks strictly before the next message in O(log c) + 1 fill */
        if (times[a] < tm[0]) {
            const int64_t c = rbook_count_before(times + a, n - a, tm[0]);
            rbook_state(b, b->sb, b->sa, b->sq0, b->sq1, b->ss0, b->ss1, -1, w64);
            rtops_fill(b, out, a, a + c, -1, w64);
            a += c;
            continue;
        }
        const int64_t lim_grp = b->ci < o->clears ? (int64_t)o->clear_group[b->ci] : o->groups;
        if (run_off >= run_end || (run_off > 0 && run_end - run_off < 32 && b->grp + (run_end - run_off) < lim_grp)) {
            run_end = rbook_run(b, RB_CHUNK);
            run_off = 0;
        }
        const int64_t mm = run_end - run_off;
        if (mm == 0) {
            /* Single message (clears or > RB_CHUNK rows): times[a] >= tm[0] already guaranteed above */
            rbook_single(b);
            run_off = run_end = 0;
            continue;
        }
        const uint32_t *se_cur = b->se + run_off;
        const uint32_t se_base = se_cur[0];
        const int few = (a + (mm >> 1) >= n || times[a + (mm >> 1)] >= tm[mm - 1]);
        const int64_t avail = n - a;
        const int64_t dense_m = (avail >> 3) < mm ? (avail >> 3) : mm;
        const int dense = !few && dense_m >= 1 && times[a + (dense_m << 3) - 1] < tm[dense_m - 1];
        int64_t lx[5] = {0, 0, 0, 0, 0}, A, J;
        int64_t lanes = 0;
        if (dense) {
            A = rbook_merge_sc(b, tm, mm, times, a, n, &J);
        } else {
#if defined(AURA_X86)
            if (b->avx2 && !few && n - a - 4 > 0) {
                const int64_t cap = n - a - 4 < RB_CHUNK ? n - a - 4 : RB_CHUNK;
                lanes = rtop_merge4_avx2_pass(tm, mm, times + a, cap, se_cur, se_base, b->so, lx);
            }
#elif defined(AURA_ARM64)
            if (b->neon && !few && n - a - 4 > 0) {
                const int64_t cap = n - a - 4 < RB_CHUNK ? n - a - 4 : RB_CHUNK;
                lanes = rtop_merge4_neon(tm, mm, times + a, cap, se_cur, se_base, b->so, lx);
            }
#endif
            if (lanes) { A = lx[4]; J = lanes; }
            else {
                A = few ? rbook_rank(b, tm, mm, se_cur, se_base, times, a, n, &J)
                        : rbook_merge(b, tm, mm, se_cur, se_base, times, a, n, &J);
                lx[1] = lx[2] = lx[3] = lx[4] = A;
            }
        }
        rbook_run_apply_off(b, se_cur, se_base, J, A > 0);
        if (A > 0) {
            if (dense || (!lanes && !few && A >= 8 * J)) {
                int64_t prev = 0;
                for (int64_t j = 0; j <= J; j++) {
                    const int64_t c = j < J ? (int64_t)b->sc[j] : A;
                    rtops_fill(b, out, a + prev, a + c, (int64_t)(se_cur[j] - se_base) - 1, w64);
                    prev = c;
                }
            } else {
                for (int k = 0; k < 4; k++)
                    if (lx[k + 1] > lx[k])
                        rbook_at_gather(b, out, a, lx[k], lx[k + 1], b->so + 4 * k, w64);
            }
        }
        run_off += J;
        a += A;
    }
    if (a < n) { /* every message of the block is applied: the asks before the read's next message, or all */
        const int64_t gi = o->group0 + o->groups;
        int64_t c = n - a;
        if (more && gi < r->ngroups) c = rbook_count_before(times + a, n - a, message_time[gi]);
        rbook_state(b, b->sb, b->sa, b->sq0, b->sq1, b->ss0, b->ss1, -1, w64);
        rtops_fill(b, out, a, a + c, -1, w64);
        a += c;
    }
    return a;
}

static int block_buf_ensure(AuraBlockBuf *b, const AuraSchema *s, int64_t np, int64_t nc) {
    if (np > b->cap_parent) {
        int64_t ncap = np < 65536 ? 65536 : np;
        for (int g = 0; g < s->num_groups; g++) {
            free(b->group_counts[g]);
            b->group_counts[g] = (int64_t *)malloc(sizeof(int64_t) * (size_t)ncap);
            if (!b->group_counts[g]) return AURA_ERR_NOMEM;
        }
        for (uint32_t i = 0; i < s->num_columns; i++) {
            if (s->columns[i].axis != 0) continue;
            size_t esz = (s->columns[i].phys_kind == AURA_KIND_BOOL) ? 1
                       : (s->columns[i].phys_kind == AURA_KIND_STR)  ? 4
                       : (s->columns[i].phys_kind == AURA_KIND_BYTES16) ? 16 : 8;
            free(b->cols[i]);
            b->cols[i] = malloc(esz * (size_t)ncap);
            if (!b->cols[i]) return AURA_ERR_NOMEM;
            if (s->columns[i].column_flags & AURA_COL_NULLABLE) {
                free(b->nulls[i]);
                b->nulls[i] = (uint8_t *)malloc((size_t)ncap);
                if (!b->nulls[i]) return AURA_ERR_NOMEM;
            }
            if (col_has_words(&s->columns[i]) && !b->col_is_f64[i]) {
                free(b->hi[i]);
                b->hi[i] = (int64_t *)malloc(sizeof(int64_t) * (size_t)ncap);
                if (!b->hi[i]) return AURA_ERR_NOMEM;
            }
        }
        b->cap_parent = ncap;
    }
    if (nc > b->cap_child) {
        int64_t ncap = nc < 262144 ? 262144 : nc;
        for (uint32_t i = 0; i < s->num_columns; i++) {
            if (s->columns[i].axis != 1) continue;
            size_t esz = (s->columns[i].phys_kind == AURA_KIND_BOOL) ? 1
                       : (s->columns[i].phys_kind == AURA_KIND_STR)  ? 4
                       : (s->columns[i].phys_kind == AURA_KIND_BYTES16) ? 16 : 8;
            free(b->cols[i]);
            b->cols[i] = malloc(esz * (size_t)ncap);
            if (!b->cols[i]) return AURA_ERR_NOMEM;
            if (s->columns[i].column_flags & AURA_COL_NULLABLE) {
                free(b->nulls[i]);
                b->nulls[i] = (uint8_t *)malloc((size_t)ncap);
                if (!b->nulls[i]) return AURA_ERR_NOMEM;
            }
            if (col_has_words(&s->columns[i]) && !b->col_is_f64[i]) {
                free(b->hi[i]);
                b->hi[i] = (int64_t *)malloc(sizeof(int64_t) * (size_t)ncap);
                if (!b->hi[i]) return AURA_ERR_NOMEM;
            }
        }
        b->cap_child = ncap;
    }
    return AURA_OK;
}

int aura_file_column_bytes(const AuraFile *f, int64_t *out) {
    if (!f || !out) return AURA_ERR_ARGS;
    uint32_t ns = f->schema.num_columns;
    memset(out, 0, sizeof(int64_t) * (ns + 1));
    WorkerScratch *ws = tls_ws_take();
    if (!ws) return AURA_ERR_NOMEM;
    AuraMask none = {{0}};
    int rc = AURA_OK;
    ws->column_bytes = out;
    for (int64_t b = 0; b < f->nblocks && rc == AURA_OK; b++) {
        const AuraBlockInfo *bi = &f->blocks[b];
        rc = decode_block_isa(&f->schema, f->str_count, ws, f->data + bi->offset, (int64_t)bi->len,
                          bi->parent_rows, bi->child_rows, bi->child_row0, 0, 0, &none, &none, NULL, NULL, NULL, 0);
    }
    ws->column_bytes = NULL;
    tls_ws_give(ws);
    if (rc != AURA_OK) return rc;
    for (uint32_t i = 0; i < ns; i++) out[i] += (int64_t)f->dicts[i].rec_len;
    return AURA_OK;
}

/* Prefetching scanner bounds (used by AuraScan in read_surface.c) */
enum { SCAN_MAX_WORKERS = 64, SCAN_MAX_RING = SCAN_MAX_WORKERS + 2 };

/* Block block_idx decoded into buf (its buffers grown to the block), the columns of want_mask; exec_mask: those
   and the columns they are predicted from (aura_file_deps_mask). big_nt: write the columns of a block of NT_THRESH
   bytes or more past the cache, as a read of a block range does (for a caller that reads little of them back). */
static int block_decode_into(const AuraFile *f, int64_t block_idx, const AuraMask *exec_mask, const AuraMask *want_mask,
                             int verify_crc, int big_nt, AuraBlockBuf *buf, WorkerScratch *ws) {
    const AuraBlockInfo *bi = &f->blocks[block_idx];
    int rc = block_buf_ensure(buf, &f->schema, bi->parent_rows, bi->child_rows);
    if (rc != AURA_OK) return rc;
    const uint8_t *bptr = f->data + bi->offset;
    if (verify_crc && aura_crc32(bptr, (int64_t)bi->len, 0) != bi->crc32)
        return AURA_ERR_CRC;

    AuraColOut outs[AURA_MAX_COLUMNS] = {0};
    for (uint32_t i = 0; i < f->schema.num_columns; i++) {
        outs[i].data       = buf->cols[i];
        outs[i].nulls      = buf->nulls[i];
        outs[i].out_is_f64 = buf->col_is_f64[i];
        outs[i].hi         = buf->hi[i];
    }
    __atomic_fetch_add(&g_blocks_decoded, 1, __ATOMIC_RELAXED);
    rc = decode_block_isa(&f->schema, f->str_count, ws, bptr, (int64_t)bi->len,
                      bi->parent_rows, bi->child_rows, bi->child_row0, 0, 0,
                      exec_mask, want_mask, outs, buf->group_counts, NULL,
                      big_nt && (bi->parent_rows + bi->child_rows) * 8LL * (mask_count(want_mask) ? mask_count(want_mask) : 1) >= NT_THRESH);
    if (rc == AURA_OK) {
        buf->parent_rows = bi->parent_rows;
        buf->child_rows  = bi->child_rows;
    }
    return rc;
}
