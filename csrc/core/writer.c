/* writer.c: container writer (AuraWriter): string dictionary interning and encoding, the header, staging of
   batches, parallel block encoding and the trailer.
   May call: util, isa, checksum, lane_encode, book, schema, planner, block_encode, threading.
   docs/SPEC.md: 3.1-3.8, 8. Included by the unity file csrc/aura.c. */

#define DICT_CHUNK_BYTES (INT64_C(4) << 20) /* a chunk also ends once its suffix bytes reach 4 MiB (fewer lane tables;
                                              a memory bound of writer and reader: lanes of that many items) */

#define DICT_CHUNK_SPAN (INT64_C(64) << 20) /* ... or once its entries take this much, shared prefixes included (the
                                              same memory bound, for long entries that begin alike) */

/* Writer side: entries in one byte arena + int64 offsets (Arrow layout), open-addressing hash table. The arena is in
   memory whole, or from byte `base` on when the entries before it are in the journal only (writer_trim_dict). */
typedef struct {
    uint8_t  *bytes;      /* bytes [base, nbytes) of the arena */
    int64_t   base;
    int64_t   nbytes, cap_bytes;
    int64_t   max_len;    /* the longest entry */
    int64_t  *jpos;       /* where the journal has each entry it holds */
    int64_t   cap_jpos;
    uint32_t *jcrc;       /* ... and the CRC-32 of its bytes, which a read of them from there is held to */
    int64_t   cap_jcrc;
    int64_t  *offs;       /* count + 1 entries, offs[0] = 0 */
    int64_t   count, cap_offs;
    uint64_t *table;      /* (hash32 << 32) | (id + 1); 0 = empty slot */
    uint64_t  tmask;      /* table size - 1 */
    uint64_t  hseed[2];   /* per-dictionary secret hash seeds (s0 nonzero once initialized) */
} WDict;

static aura_once_t g_dict_seed_once = AURA_ONCE_INIT;
static uint64_t g_dict_secret[2] = {0x9E3779B97F4A7C15ULL, 0xC2B2AE3D27D4EB4FULL};

static void dict_seed_global_init(void) {
    uint64_t buf[2] = {0, 0};
    int got = 0;
#if defined(_WIN32)
    HMODULE adv = GetModuleHandleA("advapi32.dll");
    if (!adv) adv = LoadLibraryA("advapi32.dll");
    if (adv) {
        typedef BOOLEAN (WINAPI *RtlGenRandomFn)(PVOID, ULONG);
        FARPROC proc = GetProcAddress(adv, "SystemFunction036");
        RtlGenRandomFn fn = NULL;
        if (proc) {
            memcpy(&fn, &proc, sizeof(fn));
            if (fn(buf, (ULONG)sizeof(buf))) got = 1;
        }
    }
    if (!got) {
        buf[0] = aura_os_seed() ^ (uint64_t)(uintptr_t)&g_dict_secret;
        buf[1] = (uint64_t)GetTickCount64() ^ (uint64_t)(uintptr_t)&buf;
    }
#else
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        size_t off = 0;
        while (off < sizeof(buf)) {
            ssize_t r = read(fd, (uint8_t *)buf + off, sizeof(buf) - off);
            if (r <= 0) break;
            off += (size_t)r;
        }
        close(fd);
        got = (off == sizeof(buf));
    }
    if (!got) {
        buf[0] = aura_os_seed() ^ (uint64_t)(uintptr_t)&g_dict_secret;
        buf[1] = hmix64(aura_os_seed() ^ (uint64_t)(uintptr_t)&buf);
    }
#endif
    g_dict_secret[0] = hmix64(buf[0] ^ 0x9E3779B97F4A7C15ULL);
    g_dict_secret[1] = hmix64(buf[1] ^ 0xC2B2AE3D27D4EB4FULL);
}

static inline void dict_seed_pair(const void *salt, uint64_t *s0, uint64_t *s1) {
    aura_once(&g_dict_seed_once, dict_seed_global_init);
    uint64_t u = (uint64_t)(uintptr_t)salt;
    *s0 = (g_dict_secret[0] ^ hmix64(u)) | 1ULL;
    *s1 = (g_dict_secret[1] ^ hmix64(u ^ 0x9E3779B97F4A7C15ULL)) | 1ULL;
}

static inline uint64_t dict_mum(uint64_t a, uint64_t b) {
    unsigned __int128 r = (unsigned __int128)a * (unsigned __int128)b;
    return (uint64_t)r ^ (uint64_t)(r >> 64);
}

static uint64_t dict_hash(const uint8_t *p, int64_t n, uint64_t s0, uint64_t s1) {
    uint64_t h = s0 ^ ((uint64_t)n * 0xC2B2AE3D27D4EB4FULL);
    uint64_t k = s1;
    while (n >= 8) {
        uint64_t v;
        memcpy(&v, p, 8);
        h = dict_mum(v ^ h, k);
        k = (k + 0x9E3779B97F4A7C15ULL) | 1ULL;
        p += 8;
        n -= 8;
    }
    if (n > 0) {
        uint64_t v = 0;
        memcpy(&v, p, (size_t)n);
        h = dict_mum(v ^ h, k ^ 0x87C37B91114253D5ULL);
    }
    h = dict_mum(h ^ s0, s1 ^ 0xFF51AFD7ED558CCDULL);
    return dict_mum(h, s0 ^ 0xC4CEB9FE1A85EC53ULL);
}

static void wdict_free(WDict *d) {
    free(d->bytes);
    free(d->offs);
    free(d->jpos);
    free(d->jcrc);
    free(d->table);
    memset(d, 0, sizeof(*d));
}

static int wdict_grow_table(WDict *d) {
    uint64_t ncap = d->table ? (d->tmask + 1) * 2 : 1024;
    uint64_t *nt = (uint64_t *)calloc((size_t)ncap, sizeof(uint64_t));
    if (!nt) return AURA_ERR_NOMEM;
    uint64_t nm = ncap - 1;
    if (d->table) {
        for (uint64_t j = 0; j <= d->tmask; j++) {
            uint64_t e = d->table[j];
            if (!e) continue;
            uint64_t k = (e >> 32) & nm;
            while (nt[k]) k = (k + 1) & nm;
            nt[k] = e;
        }
    }
    free(d->table);
    d->table = nt;
    d->tmask = nm;
    return AURA_OK;
}

static int wdict_reserve(WDict *d, int64_t add_bytes) {
    if (d->count + 2 > d->cap_offs) {
        int64_t nc = d->cap_offs ? (d->cap_offs >= (1 << 20) ? d->cap_offs + d->cap_offs / 4 : d->cap_offs * 2) : 1024;
        if (nc < d->count + 2) nc = d->count + 2;
        int64_t *no = (int64_t *)realloc(d->offs, sizeof(int64_t) * (size_t)nc);
        if (!no) return AURA_ERR_NOMEM;
        if (!d->offs) no[0] = 0;
        d->offs = no;
        d->cap_offs = nc;
    }
    if (add_bytes > INT64_MAX / 4 - d->nbytes) return AURA_ERR_OVERFLOW;
    if (!d->bytes || d->nbytes - d->base + add_bytes > d->cap_bytes) {
        int64_t need = d->nbytes - d->base + add_bytes;
        int64_t nc = d->cap_bytes ? d->cap_bytes : 4096;
        while (nc < need) {
            int64_t step = nc >= (INT64_C(16) << 20) ? (nc / 4) : nc;
            if (nc > INT64_MAX / 4 - step) { nc = need; break; }
            nc += step;
        }
        uint8_t *nb = (uint8_t *)realloc(d->bytes, (size_t)nc);
        if (!nb) return AURA_ERR_NOMEM;
        d->bytes = nb;
        d->cap_bytes = nc;
    }
    return AURA_OK;
}

/* Encode one dictionary record (see layout above) and append it to out.
   Per chunk: P[j] = prefix shared with entry j-1, D[j] = len(j) - len(j-1) (entry -1 = ""), and the suffix
   bytes either raw (mode 0) or as byte - previous entry's byte at the same position, 0 past its end (mode 1).
   The encoder codes both byte lanes and keeps the smaller. No CF_COPY anywhere: in text, short-distance
   repeats are frequent enough to switch copies on and the copy symbols then cost more than they save. */
/* ---- Byte mode 2 of a dictionary chunk: LZ sequences (docs/SPEC.md 8.3, Format 1.1) ---------------------------
   The entries of a text column are often long and differ from earlier ones only here and there (the messages of a
   feed: the same keys, symbols and layouts, other numbers), which front coding against the previous entry alone
   does not see. A chunk in byte mode 2 stores its bytes as sequences: so many literal bytes, then a copy of so many
   bytes from so far back in the record's bytes decoded before (any earlier chunk too). The four kinds of numbers go
   to integer lanes, so the lane coders (6) find their statistics; nothing else models the bytes.
   The match finder is a hash chain over the record's bytes: LZ_WINDOW back at most (a memory bound of the writer,
   4 bytes per byte of window; the reader has the whole record and needs no bound), LZ_DEPTH[profile] candidates a
   position, one step of lazy matching. */
#define LZ_HASH_BITS 18
#define LZ_WINDOW    (INT64_C(1) << 24) /* memory bound: 64 MiB of chain for 16 MiB of history */
static const int LZ_DEPTH[3] = {0, 8, 128}; /* fast: no LZ; default; small */
static const int64_t LZ_MIN_NEW[2] = {8, 16}; /* the two shortest matches from a new offset the writer tries */

typedef struct {
    int64_t *head;    /* per hash of 4 bytes: the last position + 1 (0: none) */
    int32_t *chain;   /* per position (& wmask): how far back the previous position of its hash is (0: none) */
    int64_t  window;  /* power of two: positions the chain holds */
    uint64_t wmask;   /* window - 1 */
    int64_t  next;    /* positions [0, next) are in the chain */
    int      depth;
    /* reusable per-chunk sequence scratch */
    int64_t *ll, *ml, *of, *lit;
    int64_t  cap_seq, cap_lit;
} LZState;

static inline uint32_t lz_hash(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return (v * 2654435761u) >> (32 - LZ_HASH_BITS);
}

static inline int64_t lz_match_len(const uint8_t *a, const uint8_t *b, int64_t max) {
    int64_t n = 0;
#if !defined(__BYTE_ORDER__) || __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    while (n + 8 <= max) {
        uint64_t va, vb;
        memcpy(&va, a + n, 8);
        memcpy(&vb, b + n, 8);
        uint64_t diff = va ^ vb;
        if (diff) return n + (__builtin_ctzll(diff) >> 3);
        n += 8;
    }
#endif
    while (n < max && a[n] == b[n]) n++;
    return n;
}

static inline void lz_insert_pos(LZState *z, const uint8_t *b, int64_t p) {
    const uint32_t h = lz_hash(b + p);
    const int64_t prev = z->head[h] - 1;
    z->chain[(uint64_t)p & z->wmask] = prev >= 0 && p - prev < z->window ? (int32_t)(p - prev) : 0;
    z->head[h] = p + 1;
}

/* Positions [z->next, upto) of b (total bytes in all) into the chain */
static void lz_insert(LZState *z, const uint8_t *b, int64_t upto, int64_t total) {
    const int64_t lim = upto < total - 3 ? upto : total - 3;
    int64_t p = z->next;
    if (lim - p >= 16) {
        for (; p + 8 < lim; p++) {
            __builtin_prefetch(&z->head[lz_hash(b + p + 8)], 1, 1);
            lz_insert_pos(z, b, p);
        }
    }
    for (; p < lim; p++) lz_insert_pos(z, b, p);
    if (upto > z->next) z->next = upto;
}

/* What a candidate is worth, in quarters of a byte saved (as zstd's lazy parser counts): 4 a byte copied, less what
   its offset code costs, about its bit length (a repeat, code 0 .. 2, about one) */
static inline int64_t lz_gain(int64_t len, int64_t code) {
    return 4 * len - (code < 3 ? 1 : 64 - __builtin_clzll((uint64_t)code));
}

/* The best candidate for position p (bytes up to lim may be copied), by gain: the three repeat offsets, then the
   chain's matches, nearest first (a farther one wins only by being longer, so a candidate that cannot be longer is
   skipped). *len 0 when none saves anything. */
static int64_t lz_best(const LZState *z, const uint8_t *b, int64_t p, int64_t lim, int64_t total, const int64_t rep[3],
                       int64_t min_new, int64_t *len, int64_t *code) {
    int64_t gain = 0, best_len = 0;
    *len = 0;
    *code = -1;
    const int64_t max = lim - p;
    if (max < DICT_LZ_MIN) return 0;
    uint32_t p4;
    memcpy(&p4, b + p, 4);
    for (int r = 0; r < 3; r++) {
        const int64_t o = rep[r];
        if (o < 1 || o > p) continue;
        uint32_t o4;
        memcpy(&o4, b + p - o, 4);
        if (o4 != p4) continue;
        const int64_t n = 4 + lz_match_len(b + p - o + 4, b + p + 4, max - 4);
        if (lz_gain(n, r) > gain) { gain = lz_gain(n, r); *len = best_len = n; *code = r; }
    }
    if (best_len == max || p + 4 > total) return gain;
    int64_t cand = z->head[lz_hash(b + p)] - 1;
    while (cand >= p) { /* the head may be p itself or later (inserted ahead of the parse): walk back before p */
        const int32_t d = z->chain[(uint64_t)cand & z->wmask];
        if (!d) return gain;
        cand -= d;
    }
    for (int k = 0; k < z->depth && cand >= 0 && p - cand < z->window; k++) {
        if (best_len < max && b[cand + best_len] == b[p + best_len]) {
            uint32_t c4;
            memcpy(&c4, b + cand, 4);
            if (c4 == p4) {
                const int64_t n = 4 + lz_match_len(b + cand + 4, b + p + 4, max - 4);
                const int64_t c = p - cand + 2;
                if (n >= min_new && lz_gain(n, c) > gain) { gain = lz_gain(n, c); *len = n; *code = c; best_len = n; }
                if (n == max) break;
            }
        }
        const int32_t d = z->chain[(uint64_t)cand & z->wmask];
        if (!d) break;
        cand -= d;
    }
    return gain;
}

static int lz_grow_seq(LZState *z, int64_t need) {
    if (need <= z->cap_seq) return AURA_OK;
    int64_t nc = z->cap_seq ? z->cap_seq : 8192;
    while (nc < need) nc *= 2;
    int64_t *nll = (int64_t *)realloc(z->ll, sizeof(int64_t) * (size_t)(nc + 1));
    if (nll) z->ll = nll;
    int64_t *nml = (int64_t *)realloc(z->ml, sizeof(int64_t) * (size_t)nc);
    if (nml) z->ml = nml;
    int64_t *nof = (int64_t *)realloc(z->of, sizeof(int64_t) * (size_t)nc);
    if (nof) z->of = nof;
    if (!nll || !nml || !nof) return AURA_ERR_NOMEM;
    z->cap_seq = nc;
    return AURA_OK;
}

static int lz_grow_lit(LZState *z, int64_t need) {
    if (need <= z->cap_lit) return AURA_OK;
    int64_t nc = z->cap_lit ? z->cap_lit : 16384;
    while (nc < need) nc *= 2;
    int64_t *nlit = (int64_t *)realloc(z->lit, sizeof(int64_t) * (size_t)nc);
    if (!nlit) return AURA_ERR_NOMEM;
    z->lit = nlit;
    z->cap_lit = nc;
    return AURA_OK;
}

/* Bytes b[c0, c1) of a record (total bytes in all) as byte mode 2's sequences into out: uv nseq, the lanes ll, ml,
   of and lit. The chain holds the record's positions before c0 and takes this chunk's. The parse is zstd's lazy one:
   the best candidate at a position by gain, kept unless the next position's best gains more than a literal costs
   (two steps on); a match from a new offset is at least min_new bytes long (a repeat offset at least DICT_LZ_MIN). */
static int lz_encode_chunk(LZState *z, const uint8_t *b, int64_t c0, int64_t c1, int64_t total, int profile,
                           int64_t min_new, BufW *out) {
    if (lz_grow_seq(z, 1) != AURA_OK || lz_grow_lit(z, 1) != AURA_OK) return AURA_ERR_NOMEM;
    int64_t ns = 0, nl = 0, run = 0, rep[3] = {1, 4, 8}, p = c0;
    while (p < c1) {
        if (z->next < p + 1) lz_insert(z, b, p + 1, total); /* every position before p + 1 is a candidate source */
        int64_t len, code, gain = lz_best(z, b, p, c1, total, rep, min_new, &len, &code);
        if (!len) {
            if (nl >= z->cap_lit && lz_grow_lit(z, nl + 1) != AURA_OK) return AURA_ERR_NOMEM;
            z->lit[nl++] = b[p];
            run++;
            p++;
            continue;
        }
        for (int step = 0; step < 2 && p + 1 < c1; step++) { /* lazy: the next position's best, against this one's */
            lz_insert(z, b, p + 2, total);
            int64_t len2, code2;
            const int64_t gain2 = lz_best(z, b, p + 1, c1, total, rep, min_new, &len2, &code2);
            if (!len2 || gain2 <= gain + 4) break;
            if (nl >= z->cap_lit && lz_grow_lit(z, nl + 1) != AURA_OK) return AURA_ERR_NOMEM;
            z->lit[nl++] = b[p]; /* this byte a literal; the match from the next */
            run++;
            p++;
            len = len2;
            code = code2;
            gain = gain2;
        }
        const int64_t o = code < 3 ? rep[code] : code - 2;
        if (code < 3) {
            for (int64_t q = code; q > 0; q--) rep[q] = rep[q - 1];
        } else {
            rep[2] = rep[1];
            rep[1] = rep[0];
        }
        rep[0] = o;
        if (ns >= z->cap_seq && lz_grow_seq(z, ns + 1) != AURA_OK) return AURA_ERR_NOMEM;
        z->ll[ns] = run;
        z->ml[ns] = len - DICT_LZ_MIN;
        z->of[ns] = code;
        ns++;
        run = 0;
        p += len;
    }
    lz_insert(z, b, c1, total);
    z->ll[ns] = run;
    bw_uv(out, (uint64_t)ns);
    int rc = AURA_OK;
    if (enc_lane_int(out, z->ll, NULL, 0, NULL, 1, ns + 1, 0, profile) < 0 ||
        enc_lane_int(out, z->ml, NULL, 0, NULL, 1, ns, 0, profile) < 0 ||
        enc_lane_int(out, z->of, NULL, 0, NULL, 1, ns, 0, profile) < 0 ||
        enc_lane_int(out, z->lit, NULL, 0, NULL, 1, nl, 0, profile) < 0)
        rc = out->err ? out->err : AURA_ERR_NOMEM;
    return rc;
}

typedef struct {
    uint8_t *data;   /* values in the caller's layout: 8, 1, 16 or 4 bytes per row by kind */
    uint8_t *nulls;  /* allocated once a batch brings a null mask for the column */
    int64_t *hi;     /* allocated once a batch brings high words (INT64 column with exceptions) */
    uint8_t  is_f64;
} StageCol;

typedef struct {
    char     name[AURA_MAX_NAME];
    uint8_t  codec;
    uint8_t  flags;
    uint32_t crc32;
    uint64_t offset;
    uint64_t raw_len;
    uint8_t *stored;
    int64_t  stored_len;
} WAttach;

#define WRITE_WAVE_MAX 16

struct AuraWriter {
    AuraSchema     schema;
    int            header_written;
    int            finished;
    FILE          *fp;
    uint64_t       file_pos;
    BufW           mem_out;
    BufW           blk_buf;
    BufW           wave_bufs[WRITE_WAVE_MAX];
    WBook          book;       /* the order book between blocks (7.4) */
    AuraBookCounts book_counts;
    ColumnHint       hints[AURA_MAX_COLUMNS];
    int            hints_ready;
    AuraBlockInfo *blocks;
    int64_t        nblocks;
    int64_t        cap_blocks;
    int64_t        tot_parent;
    int64_t        tot_child;
    MetaKV         meta[AURA_MAX_META];
    uint32_t       nmeta;
    WAttach       *attach;     /* optional named attachments written before dict_offset (SPEC 3.8) */
    uint32_t       nattach;
    WDict          dicts[AURA_MAX_COLUMNS];
    /* Rows that do not fill a block yet. Batches of any size are gathered here so that block boundaries, and
       the AUTO plan made on the first block, do not depend on how the caller sliced the input. */
    StageCol       st_col[AURA_MAX_COLUMNS];
    int64_t       *st_gc[AURA_MAX_GROUPS];
    int64_t        st_p, st_c, st_cap_p, st_cap_c;
    int            failed;     /* first error from coding staged rows; the writer is unusable after it */
    TypedIn       *typed;      /* aura_writer_open: the typed columns in front of this writer (typed_writer.c) */
    char          *target;     /* a writer on a path: the file finish replaces, and the temporary file written */
    char          *tmp;        /*   until then (NULL once renamed) */
    FILE          *dict_fp;    /* sibling dictionary journal (<tmp>.dict) while a file with text columns is written */
    char          *dict_tmp;   /*   so aura_repair can recover a killed write; removed at finish/close */
    int64_t        dict_logged[AURA_MAX_COLUMNS]; /* entries of dicts[i] already flushed to dict_fp */
    int64_t        dict_len;   /* the journal's length: where its next record goes */
    int64_t        text_mem;   /* text held in memory: of a dictionary, and before the plan (aura_set_text_memory) */
    int64_t        st_text, st_text_p, st_text_c; /* text of the first staged messages and level rows (stage_text_full) */
    int            no_fsync;   /* AURA_W_NO_FSYNC */
    AuraDerived   *derived;    /* schema.num_derived columns a book rebuilds (docs/SPEC.md 7.9), set by the book input */
    int            batch_ends_block; /* the book input's batch ends where a block ends (block_extent of all its rows) */
    char          *description; /* the notes area's description line (aura_writer_open), or NULL */
    PlanGain      *gain;       /* per stored column, what the planner priced (aura_writer_suggest); NULL: not planned */
    uint8_t       *stated;     /* per stored column: 1 = its predictor is a stated relation (the planner chooses its form
                                  and context); NULL: none */
    char           time_note[320]; /* a plain table written without a time column: the columns that would
                                      qualify if stated (aura_writer_suggest), "" when none or not asked */
    int64_t        plan_span;  /* rows of the batch being coded that the typed writer held for the plan (its second stage
                                  prices on them), 0: the first block */
    char           book_note[192]; /* a book: what its rows say about it as a book of levels (aura_writer_suggest,
                                      the notes area's "book:" line), "" when nothing */
    uint8_t        header_book_flags; /* schema.book_flags as the written header holds them (a fact of the rows found
                                         after it, AURA_BOOK_EMPTY_ROWS, is written into it at finish) */
    uint8_t        header_version;    /* the version byte the written prefix holds */
    int            header_stale;      /* a metadata value was replaced after the header was written (aura_writer_update_meta) */
    int64_t        header_len;        /* the written header's length */
    int            dict_lz;           /* a dictionary chunk took byte mode 2 (Format 1.1): the file is version 12 */
    int            dict_dirty;        /* any dictionary gained entries since the last writer_log_dicts flush */
    /* Format 1.2 per-block key statistics (nblocks * nkey_cols entries when nkey_cols > 0) */
    uint32_t       nkey_cols;
    uint32_t       key_cols[AURA_MAX_KEY_COLS];
    KeyBlkStat    *key_stats;
    uint64_t      *key_set_vals;
    uint64_t       key_set_len, key_set_cap;
};

static int writer_emit_bytes(AuraWriter *w, const void *p, int64_t n);
static int grow(void **p, int64_t *cap, int64_t need, size_t esz);
static void writer_trim_dict(AuraWriter *w, WDict *d);

/* A write that failed, with what the system says about it */
static int write_err(const AuraWriter *w) {
    return terr(AURA_ERR_IO, "cannot write '%s': %s", w->target ? w->target : "the file", strerror(errno));
}

/* A read of the journal that failed, and bytes in it that are not the ones written there */
static int journal_err(const AuraWriter *w) {
    if (ferror(w->dict_fp)) return terr(AURA_ERR_IO, "cannot read back the text of '%s': %s", w->target, strerror(errno));
    return terr(AURA_ERR_IO, "cannot read back the text of '%s': its dictionary journal was cut short", w->target);
}
static int journal_damaged(const AuraWriter *w) {
    return terr(AURA_ERR_IO, "cannot write '%s': its dictionary journal was damaged while the file was written (the text "
                "read back from it is not the text that was put there)", w->target);
}

/* Entries [0, id) of dictionary d into its window (bytes from d->base on), from the journal; *loaded are there, *at_j
   is where the journal is read next (-1: elsewhere) */
static int wdict_load(AuraWriter *w, WDict *d, int64_t id, int64_t *loaded, int64_t *at_j) {
    while (*loaded < id) {
        const int64_t k = *loaded, at = d->offs[k] - d->base, len = d->offs[k + 1] - d->offs[k];
        if (grow((void **)&d->bytes, &d->cap_bytes, at + len, 1) != AURA_OK) return AURA_ERR_NOMEM;
        /* one entry follows the other after a few bytes of length or record header: read over them, a seek would
           throw the stream's buffer away */
        int64_t skip = d->jpos[k] - *at_j;
        if (*at_j < 0 || skip < 0 || skip > 64) {
            if (aura_os_fseek64(w->dict_fp, d->jpos[k], SEEK_SET) != 0) return journal_err(w);
        } else {
            while (skip-- > 0) if (getc(w->dict_fp) == EOF) return journal_err(w);
        }
        if (len && fread(d->bytes + at, 1, (size_t)len, w->dict_fp) != (size_t)len) return journal_err(w);
        if (aura_crc32(d->bytes + at, len, 0) != d->jcrc[k]) return journal_damaged(w);
        *loaded = k + 1;
        *at_j = d->jpos[k] + len;
    }
    return AURA_OK;
}

/* Bytes of the footer: into the file, the record's checksum and the footer's */
static int footer_emit(AuraWriter *w, const uint8_t *p, int64_t n, uint32_t *crc, uint32_t *fcrc) {
    *crc = aura_crc32(p, n, *crc);
    *fcrc = aura_crc32(p, n, *fcrc);
    return writer_emit_bytes(w, p, n);
}

/* The dictionary's record at the end of the file. One that is in the journal only is read back through a window: the
   chunk being coded and the LZ_WINDOW before it; its coded chunks wait behind the journal's records, as the record
   starts with their length. The bytes are those of a dictionary coded in memory. */
static int wdict_encode(AuraWriter *w, WDict *d, uint32_t *fcrc) {
    const int profile = w->schema.profile;
    const int in_journal = d->base > 0;
    int64_t loaded = in_journal ? 0 : d->count, at_j = -1, spilled = 0;
    uint32_t scrc = 0; /* of the spilled chunks */
    if (in_journal) d->base = 0;
    BufW body = {0}, lw0 = {0}, lw1 = {0}, lz = {0}, lz2 = {0}, pz = {0}, pl = {0};
    int64_t *pre = NULL, *dlen = NULL, *bv0 = NULL, *bv1 = NULL, *zeros = NULL;
    int64_t bv0_cap = 0, bv1_cap = 0;
    int rc = AURA_OK;
    LZState z;
    memset(&z, 0, sizeof z);
    z.depth = LZ_DEPTH[profile <= 2 ? profile : 1];
    int64_t *head0 = NULL; /* the chain's heads at a chunk's start (two parses of it) */
    int64_t chosen_min_new = 0; /* default profile: chosen on first LZ chunk and reused on later chunks */
    if (z.depth && d->nbytes >= 1024) { /* byte mode 2 is worth a try */
        int64_t win = 1024;
        while (win < d->nbytes && win < LZ_WINDOW) win <<= 1;
        if (win > LZ_WINDOW) win = LZ_WINDOW;
        z.window = win;
        z.wmask = (uint64_t)(win - 1);
        z.head = (int64_t *)calloc((size_t)1 << LZ_HASH_BITS, sizeof(int64_t));
        z.chain = (int32_t *)malloc(sizeof(int32_t) * (size_t)z.window);
        head0 = (int64_t *)malloc(sizeof(int64_t) << LZ_HASH_BITS);
        if (!z.head || !z.chain || !head0) {
            free(z.head); free(z.chain); free(head0);
            z.head = NULL; z.chain = NULL; head0 = NULL; z.depth = 0;
        }
    } else {
        z.depth = 0;
    }
    if (d->count > 0) {
        int64_t cmax = d->count < DICT_CHUNK_MAX ? d->count : DICT_CHUNK_MAX;
        pre  = (int64_t *)malloc(sizeof(int64_t) * (size_t)cmax);
        dlen = (int64_t *)malloc(sizeof(int64_t) * (size_t)cmax);
        zeros = (int64_t *)calloc((size_t)cmax, sizeof(int64_t));
        if (!pre || !dlen || !zeros) { rc = AURA_ERR_NOMEM; goto out; }
    }
    for (int64_t i = 0; i < d->count;) {
        int64_t n = 0, sb = 0, prev_len = 0;
        if (in_journal) { /* the window moves by whole LZ_WINDOWs, so the chain's places stay */
            const int64_t gone = (d->offs[i] - LZ_WINDOW - d->base) / LZ_WINDOW * LZ_WINDOW;
            if (gone > 0) {
                memmove(d->bytes, d->bytes + gone, (size_t)(d->offs[loaded] - d->base - gone));
                d->base += gone;
                z.next = z.next > gone ? z.next - gone : 0;
                for (int64_t h = 0; z.head && h < INT64_C(1) << LZ_HASH_BITS; h++) z.head[h] = z.head[h] > gone ? z.head[h] - gone : 0;
            }
        }
        while (i + n < d->count && n < DICT_CHUNK_MAX && sb < DICT_CHUNK_BYTES &&
               d->offs[i + n] - d->offs[i] < DICT_CHUNK_SPAN) {
            int64_t id = i + n;
            if ((rc = wdict_load(w, d, id + 1, &loaded, &at_j)) != AURA_OK) goto out;
            const uint8_t *e = d->bytes + (d->offs[id] - d->base);
            int64_t len = d->offs[id + 1] - d->offs[id], p = 0;
            if (n > 0) {
                const uint8_t *pv = d->bytes + (d->offs[id - 1] - d->base);
                int64_t m = len < prev_len ? len : prev_len;
                p = lz_match_len(pv, e, m);
            }
            pre[n]  = p;
            dlen[n] = len - prev_len;
            sb += len - p;
            prev_len = len;
            n++;
        }
        /* Try byte mode 2 (LZ) first when eligible: when it clearly beats any possible order-0 / RLE byte lane,
           skip allocating bv0/bv1 and running enc_lane_int on millions of raw bytes. */
        const int64_t c0 = d->offs[i] - d->base, c1 = d->offs[i + n] - d->base, total = d->nbytes - d->base;
        /* the chain hashes the 4 bytes from every place on: the first ones after the chunk too */
        while (loaded < d->count && d->offs[loaded] - d->base < c1 + 8)
            if ((rc = wdict_load(w, d, loaded + 1, &loaded, &at_j)) != AURA_OK) goto out;
        int has_lz = 0, lz_auto_win = 0;
        lz.len = lz2.len = pz.len = pl.len = lw0.len = lw1.len = 0;
        if (z.depth && c1 - c0 >= 256) {
            has_lz = 1;
            const int try_both = (profile == AURA_PROFILE_SMALL) || (chosen_min_new == 0);
            if (try_both) {
                const int64_t next0 = z.next;
                memcpy(head0, z.head, sizeof(int64_t) << LZ_HASH_BITS);
                const int lz1rc = lz_encode_chunk(&z, d->bytes, c0, c1, total, profile, LZ_MIN_NEW[0], &lz);
                memcpy(z.head, head0, sizeof(int64_t) << LZ_HASH_BITS);
                z.next = next0;
                if (lz1rc != AURA_OK ||
                    lz_encode_chunk(&z, d->bytes, c0, c1, total, profile, LZ_MIN_NEW[1], &lz2) != AURA_OK) {
                    rc = lz.err ? lz.err : lz2.err ? lz2.err : AURA_ERR_NOMEM;
                    goto out;
                }
                if (lz2.len < lz.len) {
                    BufW t = lz; lz = lz2; lz2 = t;
                    chosen_min_new = LZ_MIN_NEW[1];
                } else {
                    chosen_min_new = LZ_MIN_NEW[0];
                }
                if (profile != AURA_PROFILE_SMALL) { free(head0); head0 = NULL; }
            } else {
                if (lz_encode_chunk(&z, d->bytes, c0, c1, total, profile, chosen_min_new, &lz) != AURA_OK) {
                    rc = lz.err ? lz.err : AURA_ERR_NOMEM;
                    goto out;
                }
            }
            if (enc_lane_int(&pz, zeros, NULL, 0, NULL, 1, n, 0, profile) < 0) {
                rc = pz.err ? pz.err : AURA_ERR_NOMEM;
                goto out;
            }
        } else if (z.depth) {
            lz_insert(&z, d->bytes, c1, total); /* the next chunks' matches may reach back into these bytes */
        }

        /* Lightweight histogram + run-count pass (no bv0/bv1 allocation yet): reused to choose try0/try1
           below so we never scan the chunk twice or allocate an unused 32 MiB bv0/bv1 buffer. */
        uint32_t cnt0[256] = {0}, cnt1[512] = {0};
        int64_t runs0 = 0, runs1 = 0;
        int32_t prev0 = -1, prev1 = -1000;
        int hist_done = 0;
        double h0_bits = 0.0, h1_bits = 0.0;
        if (sb >= 4096 && profile != AURA_PROFILE_SMALL) {
            hist_done = 1;
            for (int64_t j = 0; j < n; j++) {
                const uint8_t *e  = d->bytes + (d->offs[i + j] - d->base);
                const uint8_t *pv = j ? d->bytes + (d->offs[i + j - 1] - d->base) : NULL;
                int64_t len = d->offs[i + j + 1] - d->offs[i + j];
                int64_t p_l = j ? d->offs[i + j] - d->offs[i + j - 1] : 0;
                for (int64_t q = pre[j]; q < len; q++) {
                    int32_t b0 = (int32_t)e[q];
                    int32_t d1 = b0 - (q < p_l ? (int32_t)pv[q] : 0);
                    cnt0[b0]++;
                    cnt1[d1 + 255]++;
                    if (has_lz) {
                        if (b0 != prev0) { runs0++; prev0 = b0; }
                        if (d1 != prev1) { runs1++; prev1 = d1; }
                    }
                }
            }
            double s0 = 0.0, s1 = 0.0, tot = (double)sb * log2((double)sb);
            for (int b = 0; b < 256; b++) if (cnt0[b]) s0 += (double)cnt0[b] * log2((double)cnt0[b]);
            for (int b = 0; b < 511; b++) if (cnt1[b]) s1 += (double)cnt1[b] * log2((double)cnt1[b]);
            h0_bits = tot - s0;
            h1_bits = tot - s1;
            if (has_lz) {
                double h0_bytes = h0_bits / 8.0, h1_bytes = h1_bits / 8.0;
                double lb0 = h0_bytes < (double)runs0 ? h0_bytes : (double)runs0;
                double lb1 = h1_bytes < (double)runs1 ? h1_bytes : (double)runs1;
                double lb = lb0 < lb1 ? lb0 : lb1;
                if ((double)(pz.len + lz.len) < lb * 0.75) lz_auto_win = 1;
            }
        }

        int mode = 2;
        if (!lz_auto_win) {
            int try0 = 1, try1 = 1;
            if (hist_done) {
                if (h0_bits < h1_bits * 0.97) try1 = 0;
                else if (h1_bits < h0_bits * 0.97) try0 = 0;
            }
            if (try0 && sb > bv0_cap) {
                int64_t *n0 = (int64_t *)realloc(bv0, sizeof(int64_t) * (size_t)sb);
                if (!n0) { rc = AURA_ERR_NOMEM; goto out; }
                bv0 = n0;
                bv0_cap = sb;
            }
            if (try1 && sb > bv1_cap) {
                int64_t *n1 = (int64_t *)realloc(bv1, sizeof(int64_t) * (size_t)sb);
                if (!n1) { rc = AURA_ERR_NOMEM; goto out; }
                bv1 = n1;
                bv1_cap = sb;
            }
            int64_t k = 0;
            if (try0 && try1) {
                for (int64_t j = 0; j < n; j++) {
                    const uint8_t *e  = d->bytes + (d->offs[i + j] - d->base);
                    const uint8_t *pv = j ? d->bytes + (d->offs[i + j - 1] - d->base) : NULL;
                    int64_t len = d->offs[i + j + 1] - d->offs[i + j];
                    int64_t p_l = j ? d->offs[i + j] - d->offs[i + j - 1] : 0;
                    for (int64_t q = pre[j]; q < len; q++, k++) {
                        uint8_t b0 = e[q];
                        bv0[k] = b0;
                        bv1[k] = (int64_t)b0 - (q < p_l ? (int64_t)pv[q] : 0);
                    }
                }
            } else if (try0) {
                for (int64_t j = 0; j < n; j++) {
                    const uint8_t *e  = d->bytes + (d->offs[i + j] - d->base);
                    int64_t len = d->offs[i + j + 1] - d->offs[i + j];
                    for (int64_t q = pre[j]; q < len; q++, k++) bv0[k] = e[q];
                }
            } else {
                for (int64_t j = 0; j < n; j++) {
                    const uint8_t *e  = d->bytes + (d->offs[i + j] - d->base);
                    const uint8_t *pv = j ? d->bytes + (d->offs[i + j - 1] - d->base) : NULL;
                    int64_t len = d->offs[i + j + 1] - d->offs[i + j];
                    int64_t p_l = j ? d->offs[i + j] - d->offs[i + j - 1] : 0;
                    for (int64_t q = pre[j]; q < len; q++, k++)
                        bv1[k] = (int64_t)e[q] - (q < p_l ? (int64_t)pv[q] : 0);
                }
            }
            if ((try0 && enc_lane_int(&lw0, bv0, NULL, 0, NULL, 1, sb, 0, profile) < 0) ||
                (try1 && enc_lane_int(&lw1, bv1, NULL, 0, NULL, 1, sb, 0, profile) < 0)) {
                rc = lw0.err ? lw0.err : lw1.err ? lw1.err : AURA_ERR_NOMEM;
                goto out;
            }
            mode = !try0 ? 1 : (!try1 ? 0 : (lw1.len < lw0.len));
            if (enc_lane_int(&pl, pre, NULL, 0, NULL, 1, n, 0, profile) < 0) {
                rc = pl.err ? pl.err : AURA_ERR_NOMEM;
                goto out;
            }
            if (has_lz && pz.len + lz.len < pl.len + (mode ? lw1.len : lw0.len)) mode = 2;
        }
        bw_uv(&body, (uint64_t)n);
        bw_u8(&body, (uint8_t)mode);
        if (mode == 2) bw_bytes(&body, pz.data, pz.len);
        else bw_bytes(&body, pl.data, pl.len);
        if (enc_lane_int(&body, dlen, NULL, 0, NULL, 1, n, 0, profile) < 0) {
            rc = body.err ? body.err : AURA_ERR_NOMEM;
            goto out;
        }
        if (mode == 2) { bw_bytes(&body, lz.data, lz.len); w->dict_lz = 1; }
        else bw_bytes(&body, mode ? lw1.data : lw0.data, mode ? lw1.len : lw0.len);
        i += n;
        if (in_journal && !body.err && body.len >= DICT_CHUNK_BYTES) {
            if (aura_os_fseek64(w->dict_fp, w->dict_len + spilled, SEEK_SET) != 0 ||
                fwrite(body.data, 1, (size_t)body.len, w->dict_fp) != (size_t)body.len) { rc = write_err(w); goto out; }
            scrc = aura_crc32(body.data, body.len, scrc);
            at_j = -1;
            spilled += body.len;
            body.len = 0;
        }
    }
    if (body.err) { rc = body.err; goto out; }

    /* The writer refuses what the reader would refuse (memory bound, docs/SPEC.md 2.2) */
    {
        uint64_t blen = (uint64_t)(spilled + body.len);
        uint64_t budget = blen > (UINT64_MAX - DICT_SLACK) / DICT_RATIO ? UINT64_MAX : DICT_SLACK + DICT_RATIO * blen;
        uint64_t need = (uint64_t)d->nbytes + 8ULL * (uint64_t)d->count;
        if (need > budget) { rc = AURA_ERR_OVERFLOW; goto out; }
    }

    /* the record: count, total bytes, body length, body, checksum; an empty dictionary is its count alone (8.2) */
    pz.len = 0;
    bw_uv(&pz, (uint64_t)d->count);
    if (d->count > 0) {
        bw_uv(&pz, (uint64_t)d->nbytes);
        bw_uv(&pz, (uint64_t)(spilled + body.len));
    }
    if (pz.err) { rc = pz.err; goto out; }
    uint32_t crc = 0, none = 0;
    if ((rc = footer_emit(w, pz.data, pz.len, &crc, fcrc)) != AURA_OK || d->count == 0) goto out;
    if (spilled && aura_os_fseek64(w->dict_fp, w->dict_len, SEEK_SET) != 0) { rc = write_err(w); goto out; }
    uint32_t back = 0;
    for (int64_t at = 0; at < spilled;) {
        const int64_t n = spilled - at < d->cap_bytes ? spilled - at : d->cap_bytes;
        if (fread(d->bytes, 1, (size_t)n, w->dict_fp) != (size_t)n) { rc = journal_err(w); goto out; }
        back = aura_crc32(d->bytes, n, back);
        if ((rc = footer_emit(w, d->bytes, n, &crc, fcrc)) != AURA_OK) goto out;
        at += n;
    }
    if (back != scrc) { rc = journal_damaged(w); goto out; }
    if ((rc = footer_emit(w, body.data, body.len, &crc, fcrc)) != AURA_OK) goto out;
    const uint8_t cb[4] = {(uint8_t)crc, (uint8_t)(crc >> 8), (uint8_t)(crc >> 16), (uint8_t)(crc >> 24)};
    rc = footer_emit(w, cb, 4, &none, fcrc);

out:
    free(body.data); free(lw0.data); free(lw1.data); free(lz.data); free(lz2.data); free(pz.data); free(pl.data);
    free(pre); free(dlen); free(bv0); free(bv1); free(zeros);
    free(z.head); free(z.chain); free(z.ll); free(z.ml); free(z.of); free(z.lit); free(head0);
    return rc;
}

static int writer_emit_bytes(AuraWriter *w, const void *p, int64_t n) {
    if (n <= 0) return AURA_OK;
    if (w->fp) {
        if (fwrite(p, 1, (size_t)n, w->fp) != (size_t)n) return write_err(w);
    } else {
        bw_bytes(&w->mem_out, p, n);
        if (w->mem_out.err) return w->mem_out.err;
    }
    w->file_pos += (uint64_t)n;
    return AURA_OK;
}

/* The caller's position and logical type of a column (docs/SPEC.md 3.3): position, type, the type's
   parameters, the holding hint. A decimal's scale is the column's scale field; a places column (4.7) sets bit 0x80 of
   the width and states its type's scale. */
static void bw_logical_type(BufW *hw, const AuraLogical *lg, int places) {
    bw_u8(hw, lg->type);
    switch (lg->type) {
    case AURA_T_TIMESTAMP: bw_u8(hw, lg->unit); bw_str(hw, lg->tz); break;
    case AURA_T_TIME32: case AURA_T_TIME64: case AURA_T_DURATION: bw_u8(hw, lg->unit); break;
    case AURA_T_DECIMAL:
        bw_u8(hw, (uint8_t)(lg->dec_width | (places ? AURA_DEC_PLACES : 0)));
        bw_u8(hw, lg->dec_precision);
        if (places) bw_u8(hw, lg->dec_scale);
        break;
    case AURA_T_FIXED_BINARY: bw_uv(hw, lg->fixed_width); break;
    default: break;
    }
    bw_u8(hw, (uint8_t)(lg->hold | (lg->not_null ? AURA_HOLD_NOT_NULL : 0))); /* bit 0x80: Format 1.1 */
    if (lg->hold == AURA_HOLD_DICT) { bw_u8(hw, lg->dict_index); bw_u8(hw, lg->dict_ordered); }
}

static void bw_logical(BufW *hw, const AuraColumn *sl) {
    bw_uv(hw, sl->position);
    bw_logical_type(hw, &sl->logical, col_has_places(sl));
    /* text stored as numbers (1.6): the form and its parameters */
    bw_u8(hw, sl->text_form);
    if (sl->text_form == AURA_TEXT_TEMPLATE) {
        bw_u8(hw, sl->text_arg);
        bw_bytes(hw, sl->text_lit, sl->text_arg);
        bw_u8(hw, sl->text_ndig);
        bw_bytes(hw, sl->text_pos, sl->text_ndig);
    } else if (sl->text_form == AURA_TEXT_UUID) {
        bw_u8(hw, sl->text_arg);
    }
}

/* The header fields after the plan text (docs/SPEC.md 3.2, 3.3): block rows, groups, the time column, the book
   type, the profile, the metadata, the column descriptions and a book's derived columns. A saved plan is the same
   bytes without metadata (plan.c). br_header (container.c) reads them. */
static void bw_header(BufW *hw, const AuraSchema *s, const AuraDerived *derived, const MetaKV *meta, uint32_t nmeta) {
    bw_uv(hw, s->block_target ? s->block_target : AURA_DEFAULT_BLOCK);
    bw_u8(hw, s->num_groups);
    for (int g = 0; g < s->num_groups; g++) {
        bw_str(hw, s->group_names[g]);
        bw_u8(hw, (uint8_t)s->group_dirs[g]);
    }
    bw_u16le(hw, s->ts_column < 0 ? (uint16_t)AURA_NO_COLUMN : (uint16_t)s->ts_column);
    bw_u8(hw, s->key_mode);
    bw_u8(hw, s->profile);
    bw_uv(hw, nmeta);
    for (uint32_t m = 0; m < nmeta; m++) {
        bw_str(hw, meta[m].key);
        bw_uv(hw, meta[m].len);
        bw_bytes(hw, meta[m].val, meta[m].len);
    }
    for (uint32_t i = 0; i < s->num_columns; i++) {
        const AuraColumn *sl = &s->columns[i];
        bw_str(hw, sl->name);
        bw_logical(hw, sl);
        bw_u8(hw, sl->phys_kind);
        bw_u8(hw, sl->axis);
        bw_u8(hw, sl->scale);
        bw_u8(hw, sl->column_flags);
        bw_u8(hw, sl->pred_op);
        /* the form the writer planned for a predictor with forms: every block states its own (4.3), a reader of the
           blocks does not use this one; a saved plan does */
        if (sl->pred_op == AURA_OP_FLOAT_EXPR || sl->pred_op == AURA_OP_FOLLOW) bw_u8(hw, sl->pred_param);
        bw_u16le(hw, sl->ref_a);
        bw_u16le(hw, sl->ref_b);
        bw_u8(hw, sl->ctx_mode);
        bw_u16le(hw, sl->ctx_column);
        bw_u16le(hw, sl->cond_column);
        bw_u8(hw, sl->role);
    }
    /* the derived columns of a book (7.9) */
    bw_uv(hw, s->num_derived);
    for (uint32_t k = 0; k < s->num_derived; k++) {
        const AuraDerived *e = &derived[k];
        bw_str(hw, e->name);
        bw_uv(hw, e->position);
        bw_logical_type(hw, &e->logical, 0);
        bw_u8(hw, e->role);
        if ((e->role & AURA_ROLE_MASK) == AURA_ROLE_SIDE) {
            for (int v = 0; v < 2; v++) { bw_uv(hw, e->value_len[v]); bw_bytes(hw, e->value[v], e->value_len[v]); }
        } else {
            bw_u16le(hw, e->column);
            bw_u8(hw, e->group);
            bw_uv(hw, e->level);
            bw_u8(hw, e->missing);
        }
    }
    if (s->num_derived) bw_u8(hw, s->book_flags); /* what the caller stated there is none of */
}

/* The version byte of the writer's file: its schema's, or 12 when a dictionary took byte mode 2 */
static uint8_t writer_version(const AuraWriter *w) {
    const uint8_t v = schema_version(&w->schema, w->derived);
    return w->dict_lz && v < AURA_VERSION_11 ? AURA_VERSION_11 : v;
}

/* The prefix and the header (with the plan text before it) of the writer's schema */
static int writer_header_bytes(AuraWriter *w, uint8_t prefix[16], BufW *out) {
    int rc = validate_schema(&w->schema);
    if (rc == AURA_OK) rc = validate_derived(&w->schema, w->derived, w->schema.num_derived);
    if (rc != AURA_OK) return rc;

    /* the plan text for people (5.5), then the header the reader runs. The small profile stores no text: it is
       what `aura plan export` prints from the column descriptions either way */
    BufW hw = {0}, pt = {0};
    if (w->schema.profile != AURA_PROFILE_SMALL) plan_text_write(&w->schema, w->derived, &pt);
    if (pt.err) { free(pt.data); return pt.err; }
    bw_uv(&hw, (uint64_t)pt.len);
    bw_bytes(&hw, pt.data, pt.len);
    free(pt.data);
    bw_header(&hw, &w->schema, w->derived, w->meta, w->nmeta);
    if (hw.err) { free(hw.data); return hw.err; }
    if (hw.len > (int64_t)UINT32_MAX) { free(hw.data); return AURA_ERR_OVERFLOW; }

    memcpy(prefix, "AURA", 4);
    prefix[4] = writer_version(w); /* 11 unless a feature of Format 1.1 is used */
    prefix[5] = (uint8_t)((w->schema.num_groups > 0 ? AURA_F_CHILD_AXIS : 0) | (w->nmeta > 0 ? AURA_F_HAS_META : 0));
    uint16_t ns = (uint16_t)w->schema.num_columns;
    prefix[6] = (uint8_t)ns; prefix[7] = (uint8_t)(ns >> 8);
    uint32_t hlen = (uint32_t)hw.len;
    prefix[8] = (uint8_t)hlen; prefix[9] = (uint8_t)(hlen >> 8);
    prefix[10] = (uint8_t)(hlen >> 16); prefix[11] = (uint8_t)(hlen >> 24);
    uint32_t hcrc = aura_crc32(prefix, 12, 0);
    hcrc = aura_crc32(hw.data, hw.len, hcrc);
    prefix[12] = (uint8_t)hcrc; prefix[13] = (uint8_t)(hcrc >> 8);
    prefix[14] = (uint8_t)(hcrc >> 16); prefix[15] = (uint8_t)(hcrc >> 24);
    *out = hw;
    return AURA_OK;
}

/* Append any newly interned dictionary entries to the sibling journal (<tmp>.dict) and flush it so every
   block flushed afterwards can be recovered by aura_repair if the writer is killed before finish. Records are
   chunked at ~4 MiB so a single huge batch never buffers the entire dictionary in RAM. */
static int writer_log_dicts(AuraWriter *w) {
    if (!w->dict_fp || !w->dict_dirty) return AURA_OK;
    enum { DICT_LOG_CHUNK = 4 << 20 };
    if (aura_os_fseek64(w->dict_fp, w->dict_len, SEEK_SET) != 0) return write_err(w); /* it may have been read */
    int wrote = 0;
    BufW pay = {0};
    for (uint32_t i = 0; i < w->schema.num_columns; i++) {
        if (!col_has_dict(&w->schema.columns[i])) continue;
        WDict *d = &w->dicts[i];
        int64_t first = w->dict_logged[i];
        if (first < d->count && (grow((void **)&d->jpos, &d->cap_jpos, d->count, sizeof(int64_t)) != AURA_OK ||
                                 grow((void **)&d->jcrc, &d->cap_jcrc, d->count, sizeof(uint32_t)) != AURA_OK)) {
            free(pay.data);
            return AURA_ERR_NOMEM;
        }
        while (first < d->count) {
            pay.len = 0;
            pay.err = 0;
            int64_t id = first;
            while (id < d->count && (id == first || pay.len < DICT_LOG_CHUNK)) {
                const int64_t elen = d->offs[id + 1] - d->offs[id];
                bw_uv(&pay, (uint64_t)elen);
                d->jpos[id] = w->dict_len + 22 + pay.len;
                d->jcrc[id] = aura_crc32(d->bytes + (d->offs[id] - d->base), elen, 0);
                if (elen) bw_bytes(&pay, d->bytes + (d->offs[id] - d->base), elen);
                id++;
            }
            if (pay.err) { free(pay.data); return pay.err; }
            const int64_t cnt = id - first;
            uint8_t hdr[22];
            memcpy(hdr, "DR01", 4);
            hdr[4] = (uint8_t)i; hdr[5] = (uint8_t)(i >> 8);
            const uint32_t ufirst = (uint32_t)first, ucnt = (uint32_t)cnt;
            hdr[6]  = (uint8_t)ufirst;        hdr[7]  = (uint8_t)(ufirst >> 8);
            hdr[8]  = (uint8_t)(ufirst >> 16); hdr[9]  = (uint8_t)(ufirst >> 24);
            hdr[10] = (uint8_t)ucnt;          hdr[11] = (uint8_t)(ucnt >> 8);
            hdr[12] = (uint8_t)(ucnt >> 16);  hdr[13] = (uint8_t)(ucnt >> 24);
            const uint64_t plen = (uint64_t)pay.len;
            for (int b = 0; b < 8; b++) hdr[14 + b] = (uint8_t)(plen >> (8 * b));
            uint32_t crc = aura_crc32(hdr, 22, 0);
            if (pay.len) crc = aura_crc32(pay.data, pay.len, crc);
            uint8_t cbuf[4] = {(uint8_t)crc, (uint8_t)(crc >> 8), (uint8_t)(crc >> 16), (uint8_t)(crc >> 24)};
            if (fwrite(hdr, 1, 22, w->dict_fp) != 22 ||
                (pay.len && fwrite(pay.data, 1, (size_t)pay.len, w->dict_fp) != (size_t)pay.len) ||
                fwrite(cbuf, 1, 4, w->dict_fp) != 4) {
                free(pay.data);
                return write_err(w);
            }
            first = id;
            w->dict_logged[i] = first;
            w->dict_len += 26 + pay.len;
            wrote = 1;
        }
    }
    free(pay.data);
    if (wrote && fflush(w->dict_fp) != 0) return write_err(w);
    w->dict_dirty = 0;
    for (uint32_t i = 0; i < w->schema.num_columns; i++) writer_trim_dict(w, &w->dicts[i]);
    return AURA_OK;
}

/* A dictionary that takes more than its share of memory keeps the later half of it: every entry is in the journal,
   where the rare text that repeats a dropped one is compared (journal_same) and finish reads them back (wdict_load). */
static void writer_trim_dict(AuraWriter *w, WDict *d) {
    if (d->nbytes - d->base <= w->text_mem) return;
    int64_t lo = 0, hi = d->count; /* the first entry of the bytes that stay */
    while (lo < hi) {
        const int64_t mid = lo + (hi - lo) / 2;
        if (d->offs[mid] < d->nbytes - w->text_mem / 2) lo = mid + 1; else hi = mid;
    }
    const int64_t base = d->offs[lo];
    memmove(d->bytes, d->bytes + (base - d->base), (size_t)(d->nbytes - base));
    d->base = base;
}

/* Is entry id, which is in the journal only, the text p[0 .. len)? 1, 0, or an error. Damage to the journal is found by
   finish, which reads all of it (wdict_load): until then it can at most make a repeated text a second entry. */
static int journal_same(AuraWriter *w, const WDict *d, int64_t id, const uint8_t *p, int64_t len) {
    if (d->jcrc && aura_crc32(p, len, 0) != d->jcrc[id]) return 0;
    uint8_t buf[4096];
    if (aura_os_fseek64(w->dict_fp, d->jpos[id], SEEK_SET) != 0) return journal_err(w);
    for (int64_t at = 0; at < len;) {
        const size_t n = len - at < (int64_t)sizeof buf ? (size_t)(len - at) : sizeof buf;
        if (fread(buf, 1, n, w->dict_fp) != n) return journal_err(w);
        if (memcmp(buf, p + at, n)) return 0;
        at += (int64_t)n;
    }
    return 1;
}

/* Open the sibling dictionary journal (<tmp>.dict) once the header is written, when the schema has text dicts */
static int writer_open_dict_journal(AuraWriter *w, uint32_t header_crc) {
    if (!w->fp || !w->tmp || w->dict_fp) return AURA_OK;
    int has_dict = 0;
    for (uint32_t i = 0; i < w->schema.num_columns; i++) has_dict |= col_has_dict(&w->schema.columns[i]);
    if (!has_dict) return AURA_OK;
    const size_t tlen = strlen(w->tmp);
    char *dp = (char *)malloc(tlen + 6);
    if (!dp) return terr(AURA_ERR_NOMEM, "out of memory");
    memcpy(dp, w->tmp, tlen);
    memcpy(dp + tlen, ".dict", 6);
    int err = 0;
    FILE *dfp = aura_os_create_tmp(dp, &err);
    if (!dfp && err == ENAMETOOLONG) { /* the temporary file's name fits, the journal's 5 bytes longer one does not: */
        free(dp);                      /* the file is written without a journal (repair cannot recover its text) */
        return AURA_OK;
    }
    if (!dfp) {
        free(dp);
        return terr(AURA_ERR_IO, "cannot create dictionary journal for '%s': %s", w->target, strerror(err));
    }
    /* 16-byte journal header: "ADCT" | version=1 | 0,0,0 | header_crc32(u32) | num_columns(u16) | 0,0 */
    const uint16_t nc = (uint16_t)w->schema.num_columns;
    uint8_t jh[16] = {
        'A', 'D', 'C', 'T', 1, 0, 0, 0,
        (uint8_t)header_crc, (uint8_t)(header_crc >> 8), (uint8_t)(header_crc >> 16), (uint8_t)(header_crc >> 24),
        (uint8_t)nc, (uint8_t)(nc >> 8), 0, 0
    };
    if (fwrite(jh, 1, 16, dfp) != 16 || fflush(dfp) != 0) {
        int e = errno;
        fclose(dfp);
        aura_os_remove(dp);
        free(dp);
        return terr(AURA_ERR_IO, "cannot write dictionary journal for '%s': %s", w->target, strerror(e));
    }
    w->dict_fp = dfp;
    w->dict_tmp = dp;
    memset(w->dict_logged, 0, sizeof w->dict_logged);
    w->dict_len = 16;
    for (uint32_t i = 0; i < w->schema.num_columns; i++)
        if (col_has_dict(&w->schema.columns[i]) && w->dicts[i].count > 0) w->dict_dirty = 1;
    return writer_log_dicts(w);
}

static int writer_write_header(AuraWriter *w) {
    uint8_t prefix[16];
    BufW hw = {0};
    int rc = writer_header_bytes(w, prefix, &hw);
    if (rc != AURA_OK) return rc;
    w->header_book_flags = w->schema.book_flags;
    w->header_version = prefix[4];
    w->header_len = hw.len;
    /* the notes area is written at finish, when the rows and the time range are known: spaces until then */
    uint8_t blank[AURA_NOTES_BYTES];
    memset(blank, ' ', sizeof blank);
    rc = writer_emit_bytes(w, prefix, 16);
    if (rc == AURA_OK) rc = writer_emit_bytes(w, blank, sizeof blank);
    if (rc == AURA_OK) rc = writer_emit_bytes(w, hw.data, hw.len);
    free(hw.data);
    if (rc == AURA_OK && w->fp && fflush(w->fp) != 0) rc = write_err(w);
    if (rc == AURA_OK) {
        w->header_written = 1;
        w->nkey_cols = 0;
        for (uint32_t i = 0; i < w->schema.num_columns && w->nkey_cols < AURA_MAX_KEY_COLS; i++)
            if (w->schema.columns[i].column_flags & AURA_COL_KEY_STATS) w->key_cols[w->nkey_cols++] = i;
        rc = writer_open_dict_journal(w, rd32le(prefix + 12));
    }
    return rc;
}

/* ---- The file of a writer on a path: written beside the target, renamed over it at finish ---------------
   The rows go to a hidden temporary file in the target's folder, `.<name>.aura-tmp-<16 hex digits>` (the same
   folder, so the rename stays on one file system), created exclusively: a name that exists already takes new
   digits, at most 16 times. aura_writer_finish flushes it, syncs it to the disk (fsync; F_FULLFSYNC on macOS;
   FlushFileBuffers on Windows), closes it, renames it over the target (POSIX rename / MoveFileExW replace in
   one step) and syncs the folder on POSIX. A reader that opens the target finds the old file or the complete
   new one, also after a crash or a power cut. A writer closed before a successful finish (abandoned, or failed)
   removes its temporary file and leaves the target alone. */
static uint64_t tmp_mix(uint64_t x) { /* splitmix64: spreads the bits of the seed over the 16 digits */
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

static int writer_create_file(AuraWriter *w, const char *path, int no_fsync) {
    size_t len = path ? strlen(path) : 0;
    if (len == 0) return terr(AURA_ERR_ARGS, "cannot create a file with an empty name");
    int found = 0;
    if (aura_os_is_dir(path, &found))
        return terr(AURA_ERR_IO, "cannot create '%s': it is a directory", path);
    const char *slash = aura_os_last_sep(path);
    size_t dlen = slash ? (size_t)(slash - path) : 0;
    const char *base = slash ? slash + 1 : path;
    if (!*base) return terr(AURA_ERR_IO, "cannot create '%s': it is a directory", path);
    char *dir = (char *)malloc(dlen + 3);
    char *tmp = (char *)malloc(len + 32);
    w->target = (char *)malloc(len + 1);
    if (!dir || !tmp || !w->target) { free(dir); free(tmp); return terr(AURA_ERR_NOMEM, "out of memory"); }
    memcpy(w->target, path, len + 1);
    if (slash) {
        size_t clen = dlen ? dlen : 1; /* "/x": the folder is "/" */
#if defined(_WIN32)
        if (dlen == 2 && path[1] == ':') clen = 3; /* "C:\x": keep drive root "C:\" */
#endif
        memcpy(dir, path, clen);
        dir[clen] = 0;
    } else {
        memcpy(dir, ".", 2);
    }
    found = 0;
    int is_dir = aura_os_is_dir(dir, &found);
    if (!found || !is_dir) {
        int e = found ? ENOTDIR : errno;
        int rc = terr(AURA_ERR_IO, "cannot create '%s': %s (directory '%s' does not exist)", path, strerror(e), dir);
        free(dir);
        free(tmp);
        return rc;
    }
    free(dir);
    uint64_t seed = aura_os_seed() ^ (uint64_t)(uintptr_t)w;
    FILE *fp = NULL;
    int err = 0;
    for (int attempt = 0; attempt < 16 && !fp; attempt++) {
        snprintf(tmp, len + 32, "%.*s.%s.aura-tmp-%016llx", (int)(base - path), path, base,
                 (unsigned long long)tmp_mix(seed + (uint64_t)attempt));
        fp = aura_os_create_tmp(tmp, &err);
        if (!fp && err != EEXIST) break;
    }
    if (!fp) {
        int rc = terr(AURA_ERR_IO, "cannot create '%s': %s (temporary file '%s')", path, strerror(err), tmp);
        free(tmp);
        return rc;
    }
    w->fp = fp;
    w->tmp = tmp;
    w->no_fsync = no_fsync;
    return AURA_OK;
}

/* finish: the complete temporary file onto the disk and over the target */
static int writer_land_file(AuraWriter *w) {
    if (w->dict_fp) {
        fclose(w->dict_fp);
        w->dict_fp = NULL;
    }
    FILE *fp = w->fp;
    w->fp = NULL;
    int bad = fflush(fp) != 0;
    int err = bad ? errno : 0;
    if (!bad && !w->no_fsync && aura_os_sync_fp(fp) != 0) { bad = 1; err = errno; }
    if (fclose(fp) != 0 && !bad) { bad = 1; err = errno; }
    if (bad) return terr(AURA_ERR_IO, "cannot write '%s': %s", w->target, strerror(err));
    if (aura_os_replace_file(w->tmp, w->target) != 0)
        return terr(AURA_ERR_IO, "cannot replace '%s' with '%s': %s", w->target, w->tmp, strerror(errno));
    free(w->tmp);
    w->tmp = NULL;
    if (w->dict_tmp) {
        aura_os_remove(w->dict_tmp);
        free(w->dict_tmp);
        w->dict_tmp = NULL;
    }
    if (!w->no_fsync && aura_os_sync_dir(w->target) != 0)
        return terr(AURA_ERR_IO, "'%s' is complete, but its folder could not be synced: %s", w->target,
                    strerror(errno));
    return AURA_OK;
}

static AuraWriter *writer_alloc(void) {
    AuraWriter *w = (AuraWriter *)calloc(1, sizeof(AuraWriter));
    if (w) w->text_mem = text_memory();
    return w;
}

static int writer_init_common(AuraWriter **out, const AuraSchema *schema) {
    if (!out || !schema || schema->num_columns == 0 || schema->num_columns > AURA_MAX_COLUMNS)
        return AURA_ERR_ARGS;
    AuraWriter *w = writer_alloc();
    if (!w) return AURA_ERR_NOMEM;
    w->schema = *schema;
    if (w->schema.block_target == 0) w->schema.block_target = AURA_DEFAULT_BLOCK;
    /* Refuse a schema the coder cannot run before any row is accepted (the header itself is written later).
       Text forms are the typed writer's decision (it sets them when it plans): never part of an explicit schema */
    { int rc = validate_schema(&w->schema); if (rc != AURA_OK) { free(w); return rc; } }
    for (uint32_t i = 0; i < w->schema.num_columns; i++)
        if (w->schema.columns[i].text_form) { free(w); return AURA_ERR_SCHEMA; }
    *out = w;
    return AURA_OK;
}

int aura_writer_open_file(AuraWriter **out, const char *path, const AuraSchema *schema) {
    terr(AURA_OK, "%s", "");
    if (!path) return AURA_ERR_ARGS;
    if (isa_check() != AURA_OK) return AURA_ERR_ISA;
    AuraWriter *w = NULL;
    int rc = writer_init_common(&w, schema);
    if (rc != AURA_OK) return rc;
    rc = writer_create_file(w, path, 0);
    if (rc != AURA_OK) { aura_writer_close(w); return rc; }
    *out = w;
    return AURA_OK;
}

int aura_writer_open_buf(AuraWriter **out, const AuraSchema *schema) {
    if (isa_check() != AURA_OK) return AURA_ERR_ISA;
    return writer_init_common(out, schema);
}

int aura_writer_set_meta(AuraWriter *w, const char *key, const uint8_t *val, uint32_t len) {
    if (!w || !key || w->header_written || w->nblocks > 0 || w->nmeta >= AURA_MAX_META) return AURA_ERR_ARGS;
    if (strlen(key) > 4096 || len > (1u << 26) || (len && !val)) return AURA_ERR_ARGS; /* the reader's limits */
    uint32_t idx = w->nmeta;
    w->meta[idx].key = strdup(key);
    w->meta[idx].val = len ? (uint8_t *)malloc(len) : NULL;
    if (!w->meta[idx].key || (len && !w->meta[idx].val)) return AURA_ERR_NOMEM;
    if (len) memcpy(w->meta[idx].val, val, len);
    w->meta[idx].len = len;
    w->nmeta++;
    return AURA_OK;
}

int aura_writer_update_meta(AuraWriter *w, const char *key, const uint8_t *val, uint32_t len) {
    if (!w || !key || w->finished || (len && !val)) return AURA_ERR_ARGS;
    if (w->failed) return w->failed;
    int found = typed_update_meta(w, key, val, len); /* the options' entries, which the writer gets with its schema */
    if (found < 0) return AURA_ERR_ARGS;
    for (uint32_t m = w->nmeta; m-- > 0;) {
        if (strcmp(w->meta[m].key, key) != 0) continue;
        if (w->meta[m].len != len) return AURA_ERR_ARGS;
        if (len) memcpy(w->meta[m].val, val, len);
        w->header_stale |= w->header_written;
        found = 1;
        break; /* of two entries with one key readers take the later */
    }
    return found ? AURA_OK : AURA_ERR_ARGS;
}

static int attach_encode_rans(const uint8_t *data, int64_t len, BufW *out, int profile) {
    if (len == 0) return AURA_OK;
    int64_t cmax = len < ATTACH_CHUNK_MAX ? len : ATTACH_CHUNK_MAX;
    int64_t *vals = (int64_t *)malloc(sizeof(int64_t) * (size_t)cmax);
    if (!vals) return AURA_ERR_NOMEM;
    int rc = AURA_OK;
    for (int64_t pos = 0; pos < len;) {
        int64_t n = len - pos < ATTACH_CHUNK_MAX ? len - pos : ATTACH_CHUNK_MAX;
        for (int64_t i = 0; i < n; i++) vals[i] = data[pos + i];
        bw_uv(out, (uint64_t)n);
        if (enc_lane_int(out, vals, NULL, 0, NULL, 1, n, 1, profile) < 0 || out->err) {
            rc = out->err ? out->err : AURA_ERR_NOMEM;
            break;
        }
        pos += n;
    }
    free(vals);
    if (rc != AURA_OK) return rc;
    uint64_t blen = (uint64_t)out->len;
    uint64_t budget = blen > (UINT64_MAX - DICT_SLACK) / DICT_RATIO ? UINT64_MAX : DICT_SLACK + DICT_RATIO * blen;
    if ((uint64_t)len > budget) return AURA_ERR_OVERFLOW;
    return AURA_OK;
}

int aura_writer_add_attachment(AuraWriter *w, const char *name, uint8_t codec,
                               const uint8_t *data, int64_t len) {
    if (!w || !name || w->finished || len < 0 || (len > 0 && !data)) return AURA_ERR_ARGS;
    if (w->failed) return w->failed;
    size_t nl = strlen(name);
    if (nl == 0 || nl >= AURA_MAX_NAME) return AURA_ERR_ARGS;
    if (utf8_bad((const uint8_t *)name, (int64_t)nl) >= 0) return AURA_ERR_ARGS;
    if (codec != AURA_ATTACH_RAW && codec != AURA_ATTACH_RANS && codec != AURA_ATTACH_AUTO)
        return AURA_ERR_ARGS;
    if (w->nattach >= AURA_MAX_ATTACHMENTS) return AURA_ERR_ARGS;
    for (uint32_t k = 0; k < w->nattach; k++)
        if (strcmp(w->attach[k].name, name) == 0) return AURA_ERR_ARGS;

    WAttach *na = (WAttach *)realloc(w->attach, sizeof(WAttach) * (size_t)(w->nattach + 1));
    if (!na) return AURA_ERR_NOMEM;
    w->attach = na;
    WAttach *a = &w->attach[w->nattach];
    memset(a, 0, sizeof(*a));
    memcpy(a->name, name, nl + 1);
    a->flags = 0;
    a->raw_len = (uint64_t)len;

    if (codec == AURA_ATTACH_RAW || len == 0) {
        a->codec = (codec == AURA_ATTACH_RANS) ? AURA_ATTACH_RANS : AURA_ATTACH_RAW;
        if (len > 0) {
            a->stored = (uint8_t *)malloc((size_t)len);
            if (!a->stored) return AURA_ERR_NOMEM;
            memcpy(a->stored, data, (size_t)len);
        }
        a->stored_len = len;
    } else {
        BufW cw = {0};
        int rc = attach_encode_rans(data, len, &cw, w->schema.profile);
        if (rc == AURA_OK && (codec == AURA_ATTACH_RANS || cw.len < len)) {
            a->codec = AURA_ATTACH_RANS;
            a->stored = cw.data;
            a->stored_len = cw.len;
        } else {
            free(cw.data);
            if (codec == AURA_ATTACH_RANS) return rc != AURA_OK ? rc : AURA_ERR_OVERFLOW;
            a->codec = AURA_ATTACH_RAW;
            a->stored = (uint8_t *)malloc((size_t)len);
            if (!a->stored) return AURA_ERR_NOMEM;
            memcpy(a->stored, data, (size_t)len);
            a->stored_len = len;
        }
    }
    a->crc32 = aura_crc32(a->stored, a->stored_len, 0);
    w->nattach++;
    return AURA_OK;
}

/* a[0 .. n) == b[0 .. n), for the short strings of a text column (a call into the C library's memcmp costs more
   than the compare of a symbol) */
static inline int text_same(const uint8_t *a, const uint8_t *b, int64_t n) {
    for (; n >= 8; a += 8, b += 8, n -= 8) {
        uint64_t x, y;
        memcpy(&x, a, 8);
        memcpy(&y, b, 8);
        if (x != y) return 0;
    }
    if (n >= 4) {
        uint32_t x, y;
        memcpy(&x, a, 4);
        memcpy(&y, b, 4);
        if (x != y) return 0;
        a += 4; b += 4; n -= 4;
    }
    for (; n > 0; a++, b++, n--)
        if (*a != *b) return 0;
    return 1;
}

int aura_writer_intern(AuraWriter *w, uint32_t column_idx, const uint8_t *bytes, const int64_t *offsets,
                       int64_t count, int32_t *out_ids) {
    if (!w || w->finished || column_idx >= w->schema.num_columns ||
        !col_has_dict(&w->schema.columns[column_idx]) || count < 0)
        return AURA_ERR_ARGS;
    if (count == 0) return AURA_OK;
    if (!offsets || !out_ids || offsets[0] < 0) return AURA_ERR_ARGS;
    for (int64_t i = 0; i < count; i++)
        if (offsets[i + 1] < offsets[i]) return AURA_ERR_ARGS;
    if (!bytes && offsets[count] != offsets[0]) return AURA_ERR_ARGS;

    /* Memory-bound on the random table probe: hash INTERN_PF strings ahead and prefetch their table slot,
       and at half that distance prefetch the offsets of a hash hit (needed for the compare). */
    /* A string that repeats the one before it (a constant column, a symbol or a side in runs) takes its id
       after one compare: no hash, no probe (rep, set when the string's place in the ring is filled). */
    enum { INTERN_PF = 16 };
    uint64_t hring[INTERN_PF];
    uint8_t rep[INTERN_PF];
    WDict *d = &w->dicts[column_idx];
    if (!d->hseed[0]) dict_seed_pair(d, &d->hseed[0], &d->hseed[1]);
#define INTERN_FILL(A) do { \
        const int64_t a_ = (A), alen_ = offsets[a_ + 1] - offsets[a_]; \
        if (a_ > 0 && alen_ == offsets[a_] - offsets[a_ - 1] && \
            text_same(bytes + offsets[a_], bytes + offsets[a_ - 1], alen_)) { \
            hring[a_ % INTERN_PF] = hring[(a_ - 1) % INTERN_PF]; \
            rep[a_ % INTERN_PF] = 1; \
        } else { \
            hring[a_ % INTERN_PF] = dict_hash(alen_ ? bytes + offsets[a_] : NULL, alen_, d->hseed[0], d->hseed[1]) >> 32; \
            rep[a_ % INTERN_PF] = 0; \
            if (d->table) __builtin_prefetch(&d->table[hring[a_ % INTERN_PF] & d->tmask]); \
        } \
    } while (0)
    for (int64_t i = 0; i < count && i < INTERN_PF; i++) INTERN_FILL(i);
    for (int64_t i = 0; i < count; i++) {
        int64_t len = offsets[i + 1] - offsets[i];
        const uint8_t *str = len ? bytes + offsets[i] : NULL;
        uint64_t h32 = hring[i % INTERN_PF];
        const int same = rep[i % INTERN_PF];
        if (i + INTERN_PF < count) INTERN_FILL(i + INTERN_PF);
        if (same && i > 0) { out_ids[i] = out_ids[i - 1]; continue; }
        if (d->table && i + INTERN_PF / 2 < count) {
            uint64_t hb = hring[(i + INTERN_PF / 2) % INTERN_PF];
            uint64_t e = d->table[hb & d->tmask];
            if (e && (e >> 32) == hb) __builtin_prefetch(&d->offs[(uint32_t)e - 1]);
        }
        if (!d->table || (uint64_t)(d->count + 1) * 2 > d->tmask + 1) {
            int rc = wdict_grow_table(d);
            if (rc != AURA_OK) return rc;
        }
        uint64_t j = h32 & d->tmask;
        for (;;) {
            uint64_t e = d->table[j];
            if (!e) {
                if (d->count >= INT32_MAX) return AURA_ERR_OVERFLOW;
                int rc = wdict_reserve(d, len);
                if (rc != AURA_OK) return rc;
                if (len) memcpy(d->bytes + (d->nbytes - d->base), str, (size_t)len);
                if (len > d->max_len) d->max_len = len;
                d->nbytes += len;
                d->offs[d->count + 1] = d->nbytes;
                d->table[j] = (h32 << 32) | (uint64_t)(d->count + 1);
                out_ids[i] = (int32_t)d->count;
                d->count++;
                w->dict_dirty = 1;
                break;
            }
            if ((e >> 32) == h32) {
                int64_t id = (int64_t)(uint32_t)e - 1;
                const int64_t at = d->offs[id] - d->base;
                const int same_text = d->offs[id + 1] - d->offs[id] != len ? 0 : len == 0 ? 1
                                      : at >= 0 ? memcmp(d->bytes + at, str, (size_t)len) == 0
                                      : journal_same(w, d, id, str, len);
                if (same_text < 0) return same_text;
                if (same_text) {
                    out_ids[i] = (int32_t)id;
                    break;
                }
            }
            j = (j + 1) & d->tmask;
        }
    }
#undef INTERN_FILL
    return AURA_OK;
}

static int memchr_nonzero(const uint8_t *p, int64_t n) {
    int64_t k = 0;
    for (; k + 8 <= n; k += 8) { uint64_t v; memcpy(&v, p + k, 8); if (v) return 1; }
    for (; k < n; k++) if (p[k]) return 1;
    return 0;
}

/* Every STR id on a present (non-NULL, non-omitted) row must be a valid dictionary id */
static int writer_check_str_ids(const AuraWriter *w, int64_t parent_rows, int64_t child_rows, const AuraColIn *cols) {
    const AuraSchema *s = &w->schema;
    for (uint32_t i = 0; i < s->num_columns; i++) {
        const AuraColumn *sl = &s->columns[i];
        if (sl->text_form) {
            /* an exception word names an entry of the column's dictionary */
            int64_t n = sl->axis == 0 ? parent_rows : child_rows;
            const int64_t *hw = cols[i].hi;
            for (int64_t k = 0; hw && k < n; k++)
                if (hw[k] < 0 || hw[k] > w->dicts[i].count) return AURA_ERR_ARGS;
            continue;
        }
        if (sl->phys_kind != AURA_KIND_STR) continue;
        int64_t n = (sl->axis == 0) ? parent_rows : child_rows;
        if (n <= 0) continue;
        uint64_t lim = (uint64_t)w->dicts[i].count;
        const int32_t *ids = (const int32_t *)cols[i].data;
        const uint8_t *nl = ((sl->column_flags & AURA_COL_NULLABLE) && cols[i].nulls) ? cols[i].nulls : NULL;
        int64_t *cv = NULL;
        const uint8_t *cn = NULL;
        if ((sl->column_flags & AURA_COL_OMIT_WHEN_ZERO) && sl->cond_column < i && s->columns[sl->cond_column].axis == sl->axis) {
            const AuraColumn *cs = &s->columns[sl->cond_column];
            cv = (int64_t *)malloc(sizeof(int64_t) * (size_t)n);
            if (!cv) return AURA_ERR_NOMEM;
            extract_col_i64(cs, &cols[sl->cond_column], 0, n, cv);
            if (cols[sl->cond_column].nulls && (cs->column_flags & AURA_COL_NULLABLE)) cn = cols[sl->cond_column].nulls;
        }
        int bad = 0;
        for (int64_t k = 0; k < n && !bad; k++) {
            if (nl && nl[k]) continue;
            if (cv && ((cn && cn[k]) || cv[k] == 0)) continue;
            int64_t v = ids ? ids[k] : 0;
            if (v < 0 || (uint64_t)v >= lim) bad = 1;
        }
        free(cv);
        if (bad) return AURA_ERR_ARGS;
    }
    return AURA_OK;
}

static inline size_t stage_esz(const AuraColumn *sl) {
    return sl->phys_kind == AURA_KIND_BOOL ? 1 : sl->phys_kind == AURA_KIND_BYTES16 ? 16
         : sl->phys_kind == AURA_KIND_STR ? 4 : 8;
}

/* Compute per-block key statistics (Format 1.2) for one key column over rows [p0, p0 + n): exact sorted set when
   <= AURA_KEY_SET_MAX distinct non-null values exist, else inclusive [min, max] range, plus has_null. */
static void key_stat_compute(const AuraColumn *c, const void *data, const uint8_t *nulls, int64_t p0, int64_t n,
                             KeyStatTmp *out) {
    memset(out, 0, sizeof *out);
    if (n <= 0) return;
    const uint8_t *nl = (nulls && (c->column_flags & AURA_COL_NULLABLE)) ? nulls + p0 : NULL;
    const int is_str = c->phys_kind == AURA_KIND_STR;
    const int is_u = col_key_is_unsigned(c);
    const uint64_t bias = is_u ? 0 : (UINT64_C(1) << 63);
    const int32_t *sv = (is_str && data) ? (const int32_t *)data + p0 : NULL;
    const int64_t *iv = (!is_str && data) ? (const int64_t *)data + p0 : NULL;
    uint64_t vals[AURA_KEY_SET_MAX];
    int cnt = 0, is_range = 0;
    uint64_t lo_u = 0, hi_u = 0, last_u = 0;
    int have_last = 0;
    for (int64_t r = 0; r < n; r++) {
        if (nl && nl[r]) { out->has_null = 1; continue; }
        uint64_t raw = is_str ? (sv ? (uint64_t)(uint32_t)sv[r] : 0) : (iv ? (uint64_t)iv[r] : 0);
        uint64_t u = raw ^ bias;
        if (have_last && u == last_u) continue;
        last_u = u;
        have_last = 1;
        if (!is_range) {
            int lo = 0, hi = cnt;
            while (lo < hi) {
                int mid = (lo + hi) >> 1;
                if (vals[mid] < u) lo = mid + 1;
                else hi = mid;
            }
            if (lo < cnt && vals[lo] == u) continue;
            if (cnt < AURA_KEY_SET_MAX) {
                if (lo < cnt) memmove(vals + lo + 1, vals + lo, sizeof(uint64_t) * (size_t)(cnt - lo));
                vals[lo] = u;
                cnt++;
            } else {
                is_range = 1;
                lo_u = vals[0];
                hi_u = vals[AURA_KEY_SET_MAX - 1];
                if (u < lo_u) lo_u = u;
                if (u > hi_u) hi_u = u;
            }
        } else {
            if (u < lo_u) lo_u = u;
            if (u > hi_u) hi_u = u;
        }
    }
    out->is_range = (uint8_t)is_range;
    if (is_range) {
        out->count = 0;
        out->vals[0] = lo_u ^ bias;
        out->vals[1] = hi_u ^ bias;
    } else {
        out->count = (uint8_t)cnt;
        for (int j = 0; j < cnt; j++) out->vals[j] = vals[j] ^ bias;
    }
}

static int writer_store_key_stats(AuraWriter *w, int64_t blk_idx, const KeyStatTmp *tmp) {
    if (w->nkey_cols == 0) return AURA_OK;
    for (uint32_t k = 0; k < w->nkey_cols; k++) {
        KeyBlkStat *ks = &w->key_stats[blk_idx * (int64_t)w->nkey_cols + k];
        memset(ks, 0, sizeof *ks);
        ks->has_null = tmp[k].has_null;
        ks->is_range = tmp[k].is_range;
        ks->count = tmp[k].count;
        if (ks->is_range) {
            ks->lo = tmp[k].vals[0];
            ks->hi = tmp[k].vals[1];
        } else if (ks->count > 0) {
            if (w->key_set_len + ks->count > w->key_set_cap) {
                uint64_t ncap = w->key_set_cap ? w->key_set_cap * 2 : 256;
                while (ncap < w->key_set_len + ks->count) ncap *= 2;
                uint64_t *nv = (uint64_t *)realloc(w->key_set_vals, sizeof(uint64_t) * (size_t)ncap);
                if (!nv) return AURA_ERR_NOMEM;
                w->key_set_vals = nv;
                w->key_set_cap = ncap;
            }
            ks->set_off = w->key_set_len;
            memcpy(w->key_set_vals + w->key_set_len, tmp[k].vals, sizeof(uint64_t) * ks->count);
            w->key_set_len += ks->count;
            ks->lo = tmp[k].vals[0];
            ks->hi = tmp[k].vals[ks->count - 1];
        }
    }
    return AURA_OK;
}

/* Lightweight sequential WBook pre-pass for parallel order-book write waves (WRITE_WAVE_MAX blocks).
   Computes the exact starting WBook wave_wb[k] for each block k = 1..wave without touching mode 2/3,
   rANS, or non-book columns. Any block containing a snapshot clears all earlier state, so only messages
   from the last snapshot in the block onward are replayed. Returns 0 on success, 1 to fall back to
   sequential encoding (e.g. overflow/unsupported column flag), or < 0 on OOM. */
typedef struct {
    int64_t  px;
    int64_t  val[MAX_STATE_COLS];
    uint32_t slot;
} PreEnt;

typedef struct {
    PreEnt   *ent;
    int64_t   n, cap;
    uint32_t *tab;   /* 1-based index into ent[], 0 = empty */
    uint64_t  tcap, tmask, seed;
} PreMap;

static void premap_free(PreMap *m) {
    free(m->ent);
    free(m->tab);
    memset(m, 0, sizeof(*m));
}

static void premap_clear(PreMap *m) {
    if (!m->tab) { m->n = 0; return; }
    for (int64_t i = 0; i < m->n; i++) m->tab[m->ent[i].slot] = 0;
    m->n = 0;
}

static int premap_init(PreMap *m, uint64_t seed) {
    memset(m, 0, sizeof(*m));
    m->tcap = 1024;
    m->tmask = m->tcap - 1;
    m->seed = seed ? seed : 0x9e3779b97f4a7c15ULL;
    m->cap = 512;
    m->tab = (uint32_t *)calloc((size_t)m->tcap, sizeof(uint32_t));
    m->ent = (PreEnt *)malloc(sizeof(PreEnt) * (size_t)m->cap);
    if (!m->tab || !m->ent) { premap_free(m); return -1; }
    return 0;
}

static int premap_grow_tab(PreMap *m) {
    uint64_t ncap = m->tcap * 2;
    uint32_t *nt = (uint32_t *)calloc((size_t)ncap, sizeof(uint32_t));
    if (!nt) return -1;
    uint64_t nmask = ncap - 1, seed = m->seed;
    for (int64_t i = 0; i < m->n; i++) {
        uint64_t p = hmix64((uint64_t)m->ent[i].px ^ seed) & nmask;
        while (nt[p]) p = (p + 1) & nmask;
        nt[p] = (uint32_t)(i + 1);
        m->ent[i].slot = (uint32_t)p;
    }
    free(m->tab);
    m->tab = nt;
    m->tcap = ncap;
    m->tmask = nmask;
    return 0;
}

static int premap_set(PreMap *m, int64_t px, const int64_t *v, int S) {
    uint64_t p = hmix64((uint64_t)px ^ m->seed) & m->tmask;
    for (;;) {
        uint32_t id = m->tab[p];
        if (!id) break;
        PreEnt *e = &m->ent[id - 1];
        if (e->px == px) {
            for (int sc = 0; sc < S; sc++) e->val[sc] = v[sc];
            return 0;
        }
        p = (p + 1) & m->tmask;
    }
    if (v[0] <= 0) return 0; /* not resting before and not resting now */
    if ((uint64_t)(m->n + 1) * 2 > m->tcap) {
        if (premap_grow_tab(m) < 0) return -1;
        p = hmix64((uint64_t)px ^ m->seed) & m->tmask;
        while (m->tab[p]) p = (p + 1) & m->tmask;
    }
    if (m->n >= m->cap) {
        int64_t ncap = m->cap * 2;
        PreEnt *ne = (PreEnt *)realloc(m->ent, sizeof(PreEnt) * (size_t)ncap);
        if (!ne) return -1;
        m->ent = ne;
        m->cap = ncap;
    }
    PreEnt *e = &m->ent[m->n];
    e->px = px;
    for (int sc = 0; sc < S; sc++) e->val[sc] = v[sc];
    e->slot = (uint32_t)p;
    m->tab[p] = (uint32_t)(m->n + 1);
    m->n++;
    return 0;
}

static int cmp_book_pair(const void *a, const void *b) {
    uint64_t ka = ((const BookPair *)a)->key, kb = ((const BookPair *)b)->key;
    return ka < kb ? -1 : (ka > kb ? 1 : 0);
}

static int premap_snapshot(PreMap *m, int S, WBook *dst, int g) {
    int64_t live = 0;
    for (int64_t i = 0; i < m->n; i++) live += (m->ent[i].val[0] > 0);
    dst->n[g] = dst->cap[g] = live;
    if (live == 0) {
        if (m->n > 256) premap_clear(m);
        return 0;
    }
    dst->px[g] = (int64_t *)malloc(sizeof(int64_t) * (size_t)live);
    dst->val[g] = (int64_t *)malloc(sizeof(int64_t) * (size_t)live * (size_t)S);
    BookPair *bp = (BookPair *)malloc(sizeof(BookPair) * (size_t)live);
    if (!dst->px[g] || !dst->val[g] || !bp) { free(bp); return -1; }
    int64_t k = 0;
    for (int64_t i = 0; i < m->n; i++) {
        if (m->ent[i].val[0] <= 0) continue;
        bp[k].key = (uint64_t)m->ent[i].px ^ (1ULL << 63);
        bp[k].orig = (uint32_t)i;
        bp[k].pad = 0;
        k++;
    }
    qsort(bp, (size_t)live, sizeof(BookPair), cmp_book_pair);
    for (int64_t j = 0; j < live; j++) {
        const PreEnt *e = &m->ent[bp[j].orig];
        dst->px[g][j] = e->px;
        for (int sc = 0; sc < S; sc++) dst->val[g][j * S + sc] = e->val[sc];
    }
    free(bp);
    /* Compact dead wiped levels so the active map stays small across blocks */
    if (m->n > live * 2 + 256) {
        premap_clear(m);
        for (int64_t j = 0; j < live; j++) {
            if (premap_set(m, dst->px[g][j], dst->val[g] + j * S, S) < 0) return -1;
        }
    }
    return 0;
}

static inline int wbook_val_at(const AuraColumn *sl, const AuraColIn *in, int64_t idx, int64_t *out) {
    if (!in || !in->data) { *out = 0; return 0; }
    if (sl->phys_kind == AURA_KIND_BOOL) { *out = ((const uint8_t *)in->data)[idx] ? 1 : 0; return 0; }
    if (sl->phys_kind == AURA_KIND_STR) { *out = ((const int32_t *)in->data)[idx]; return 0; }
    if (in->input_is_f64) {
        if (sl->scale == 255) { memcpy(out, (const double *)in->data + idx, 8); return 0; }
        return f64_to_ticks(((const double *)in->data)[idx], P10D[sl->scale], out) ? 0 : -1;
    }
    memcpy(out, (const uint8_t *)in->data + 8 * (size_t)idx, 8);
    return 0;
}

static int wbook_wave_prepass(const AuraSchema *s, const WBook *start_wb,
                              const int64_t *const *gc, const AuraColIn *cols,
                              const int64_t *p_starts, const int64_t *c_starts, int64_t wave,
                              int ladder_col, int snap_col, int S, const int *state_cols,
                              WBook *wave_wb) {
    const int ng = s->num_groups;
    const AuraColumn *lsl = &s->columns[ladder_col];
    if (lsl->phys_kind == AURA_KIND_BYTES16 || col_has_places(lsl) ||
        (lsl->column_flags & (AURA_COL_EXCEPTIONS | AURA_COL_NULLABLE))) return 1;
    for (int sc = 0; sc < S; sc++) {
        const AuraColumn *ssl = &s->columns[state_cols[sc]];
        if (ssl->phys_kind == AURA_KIND_BYTES16 || col_has_places(ssl) ||
            (ssl->column_flags & (AURA_COL_EXCEPTIONS | AURA_COL_NULLABLE))) return 1;
    }
    if (snap_col >= 0) {
        const AuraColumn *nsl = &s->columns[snap_col];
        if (nsl->phys_kind == AURA_KIND_BYTES16 || col_has_places(nsl) ||
            (nsl->column_flags & AURA_COL_EXCEPTIONS)) return 1;
    }

    PreMap pm[AURA_MAX_GROUPS];
    memset(pm, 0, sizeof(pm));
    int64_t *snap_tmp = NULL, snap_cap = 0;
    int ret = -1;

    uint64_t seed = hmix64(aura_os_seed() ^ (uint64_t)(uintptr_t)wave_wb);
    for (int g = 0; g < ng; g++) {
        if (premap_init(&pm[g], hmix64(seed + (uint64_t)g)) < 0) goto done;
        for (int64_t j = 0; j < start_wb->n[g]; j++) {
            if (premap_set(&pm[g], start_wb->px[g][j], start_wb->val[g] + j * S, S) < 0) goto done;
        }
    }

    wave_wb[0] = *start_wb; /* shallow read-only alias; never freed via wave_wb[0] */
    for (int64_t k = 0; k < wave; k++) {
        int64_t start_levels = 0;
        for (int g = 0; g < ng; g++) start_levels += wave_wb[k].n[g];
        if (start_levels > (1LL << 24)) { ret = 1; goto done; }

        const int64_t p0 = p_starts[k], bp = p_starts[k + 1] - p0;
        const int64_t c0 = c_starts[k];
        int64_t m_last = -1;
        if (snap_col >= 0 && bp > 0) {
            const AuraColumn *nsl = &s->columns[snap_col];
            const int has_nulls = (nsl->column_flags & AURA_COL_NULLABLE) && cols[snap_col].nulls;
            if (!has_nulls && nsl->phys_kind == AURA_KIND_BOOL && cols[snap_col].data) {
                const uint8_t *sb = (const uint8_t *)cols[snap_col].data + p0;
                for (int64_t m = bp - 1; m >= 0; m--) { if (sb[m]) { m_last = m; break; } }
            } else {
                if (snap_cap < bp) {
                    int64_t *ns = (int64_t *)realloc(snap_tmp, sizeof(int64_t) * (size_t)bp);
                    if (!ns) goto done;
                    snap_tmp = ns; snap_cap = bp;
                }
                if (extract_col_i64(nsl, &cols[snap_col], p0, bp, snap_tmp) < 0) { ret = 1; goto done; }
                if (has_nulls) null_fill(snap_tmp, cols[snap_col].nulls + p0, bp,
                                         !(nsl->column_flags & AURA_COL_OMIT_WHEN_ZERO));
                for (int64_t m = bp - 1; m >= 0; m--) { if (snap_tmp[m] != 0) { m_last = m; break; } }
            }
        }

        int64_t m0 = 0, pos = c0;
        if (m_last >= 0) {
            for (int g = 0; g < ng; g++) premap_clear(&pm[g]);
            for (int g = 0; g < ng; g++) {
                const int64_t *gg = gc[g] + p0;
                for (int64_t m = 0; m < m_last; m++) pos += gg[m];
            }
            m0 = m_last;
        }

        const int fast_i64 = (lsl->phys_kind != AURA_KIND_BOOL && lsl->phys_kind != AURA_KIND_STR &&
                              cols[ladder_col].data != NULL && !cols[ladder_col].input_is_f64);
        int all_state_i64 = fast_i64;
        for (int sc = 0; sc < S && all_state_i64; sc++) {
            const AuraColumn *ssl = &s->columns[state_cols[sc]];
            all_state_i64 = (ssl->phys_kind != AURA_KIND_BOOL && ssl->phys_kind != AURA_KIND_STR &&
                             cols[state_cols[sc]].data != NULL && !cols[state_cols[sc]].input_is_f64);
        }

        if (all_state_i64) {
            const int64_t *lpx = (const int64_t *)cols[ladder_col].data;
            const int64_t *sv[MAX_STATE_COLS];
            for (int sc = 0; sc < S; sc++) sv[sc] = (const int64_t *)cols[state_cols[sc]].data;
            for (int64_t m = m0; m < bp; m++) {
                for (int g = 0; g < ng; g++) {
                    int64_t cnt = gc[g][p0 + m];
                    PreMap *mg = &pm[g];
                    for (int64_t i = pos; i < pos + cnt; i++) {
                        int64_t v[MAX_STATE_COLS];
                        for (int sc = 0; sc < S; sc++) v[sc] = sv[sc][i];
                        if (premap_set(mg, lpx[i], v, S) < 0) goto done;
                    }
                    pos += cnt;
                }
            }
        } else {
            for (int64_t m = m0; m < bp; m++) {
                for (int g = 0; g < ng; g++) {
                    int64_t cnt = gc[g][p0 + m];
                    PreMap *mg = &pm[g];
                    for (int64_t i = pos; i < pos + cnt; i++) {
                        int64_t px = 0, v[MAX_STATE_COLS];
                        if (wbook_val_at(lsl, &cols[ladder_col], i, &px) < 0) { ret = 1; goto done; }
                        for (int sc = 0; sc < S; sc++) {
                            if (wbook_val_at(&s->columns[state_cols[sc]], &cols[state_cols[sc]], i, &v[sc]) < 0) {
                                ret = 1; goto done;
                            }
                        }
                        if (premap_set(mg, px, v, S) < 0) goto done;
                    }
                    pos += cnt;
                }
            }
        }

        for (int g = 0; g < ng; g++) {
            if (premap_snapshot(&pm[g], S, &wave_wb[k + 1], g) < 0) goto done;
        }
    }
    ret = 0;

done:
    free(snap_tmp);
    for (int g = 0; g < ng; g++) premap_free(&pm[g]);
    if (ret != 0) {
        for (int64_t k = 1; k <= wave; k++) wbook_free(&wave_wb[k]);
    }
    return ret;
}

typedef struct {
    const AuraSchema      *schema;
    const ColumnHint      *hints;
    const AuraColIn       *cols;
    const int64_t *const  *group_counts;
    const int64_t         *starts;     /* nb + 1: the first parent row of every block, and the one behind the last */
    const int64_t         *c_starts;   /* nb + 1: child row offsets when num_groups > 0, else NULL */
    WBook                 *wave_wb;    /* nb starting WBooks when book has state cols, else NULL */
    WBook                 *const_wb;   /* read-only empty WBook when num_groups > 0 && !wave_wb */
    int64_t                nb;
    BufW                  *bufs;
    int64_t                bps[WRITE_WAVE_MAX];
    int64_t                bcs[WRITE_WAVE_MAX];
    int64_t                min_ts[WRITE_WAVE_MAX];
    int64_t                max_ts[WRITE_WAVE_MAX];
    uint32_t               crcs[WRITE_WAVE_MAX];
    AuraBookCounts         bcounts[WRITE_WAVE_MAX];
    uint32_t               nkey_cols;
    const uint32_t        *key_cols;
    KeyStatTmp            *key_tmp; /* nb * nkey_cols entries when nkey_cols > 0 */
    int64_t                next_idx;
    int                    rc;
} WriteJob;

static void *write_worker(void *arg) {
    WriteJob *W = (WriteJob *)arg;
    for (;;) {
        if (__atomic_load_n(&W->rc, __ATOMIC_RELAXED) != 0) break;
        int64_t k = __atomic_fetch_add(&W->next_idx, 1, __ATOMIC_RELAXED);
        if (k >= W->nb) break;
        const int64_t blk_p0 = W->starts[k], bp = W->starts[k + 1] - blk_p0;
        const int64_t blk_c0 = W->c_starts ? W->c_starts[k] : 0;
        const int64_t bc     = W->c_starts ? (W->c_starts[k + 1] - blk_c0) : 0;
        W->bps[k] = bp;
        W->bcs[k] = bc;
        WBook *wb_k = W->wave_wb ? &W->wave_wb[k] : W->const_wb;
        AuraBookCounts *bc_k = W->schema->num_groups > 0 ? &W->bcounts[k] : NULL;
        int rc = encode_block_ex(W->schema, wb_k, 0, bc_k, W->hints, NULL, bp, bc,
                                 W->group_counts, W->cols, blk_p0, blk_c0,
                                 &W->bufs[k], &W->min_ts[k], &W->max_ts[k]);
        if (rc != AURA_OK) {
            int z = 0;
            __atomic_compare_exchange_n(&W->rc, &z, rc, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            break;
        }
        W->crcs[k] = aura_crc32(W->bufs[k].data, W->bufs[k].len, 0);
        for (uint32_t s = 0; s < W->nkey_cols; s++) {
            uint32_t col = W->key_cols[s];
            key_stat_compute(&W->schema->columns[col], W->cols[col].data, W->cols[col].nulls, blk_p0, bp,
                             &W->key_tmp[k * (int64_t)W->nkey_cols + s]);
        }
    }
    return NULL;
}

static int writer_reserve_blocks(AuraWriter *w, int64_t extra) {
    if (w->nblocks + extra <= w->cap_blocks) return AURA_OK;
    int64_t ncap = w->cap_blocks ? w->cap_blocks * 2 : 64;
    while (ncap < w->nblocks + extra) ncap *= 2;
    AuraBlockInfo *nb = (AuraBlockInfo *)realloc(w->blocks, sizeof(AuraBlockInfo) * (size_t)ncap);
    if (!nb) return AURA_ERR_NOMEM;
    w->blocks = nb;
    if (w->nkey_cols > 0) {
        KeyBlkStat *nk = (KeyBlkStat *)realloc(w->key_stats, sizeof(KeyBlkStat) * (size_t)ncap * w->nkey_cols);
        if (!nk) return AURA_ERR_NOMEM;
        w->key_stats = nk;
    }
    w->cap_blocks = ncap;
    return AURA_OK;
}

static int typed_apply_order(TypedIn *t, const uint32_t *perm);

/* The planner changed the stored order (perm[new] = old) before the first block: move the rows in hand (an array
   the writer owns: the typed writer's batch or the staged rows), the staged rows, the dictionaries and the typed
   writer's per-column state to the new places */
static int writer_apply_order(AuraWriter *w, const uint32_t *perm, AuraColIn *cols) {
    uint32_t nc = w->schema.num_columns;
    AuraColIn *oc = (AuraColIn *)malloc(sizeof(AuraColIn) * nc);
    StageCol *os = (StageCol *)malloc(sizeof(StageCol) * nc);
    WDict *od = (WDict *)malloc(sizeof(WDict) * nc);
    if (!oc || !os || !od) { free(oc); free(os); free(od); return AURA_ERR_NOMEM; }
    if (w->typed && typed_apply_order(w->typed, perm) != AURA_OK) { free(oc); free(os); free(od); return AURA_ERR_NOMEM; }
    memcpy(oc, cols, sizeof(AuraColIn) * nc);
    memcpy(os, w->st_col, sizeof(StageCol) * nc);
    memcpy(od, w->dicts, sizeof(WDict) * nc);
    for (uint32_t j = 0; j < nc; j++) {
        cols[j] = oc[perm[j]];
        w->st_col[j] = os[perm[j]];
        w->dicts[j] = od[perm[j]];
    }
    free(oc); free(os); free(od);
    return AURA_OK;
}

/* Code blocks from rows [p0, parent_rows) / [c0, child_rows) of the given arrays. A block is complete when it
   holds block_target messages or the next message would overflow the level budget. With final == 0 the last,
   incomplete block is left alone; *p_end / *c_end report where coding stopped. The first block triggers the
   AUTO plan (on these arrays, which start at row 0 in that case) and the header. */
/* The level budget of a block */
static int64_t block_levels(const AuraSchema *s) {
    return (int64_t)s->block_target * 4 > 262144 ? (int64_t)s->block_target * 4 : 262144;
}

/* The block that starts at message p0: block_target messages, or fewer when the next message would take it over
   the level budget (max(4 * block_target, 262144) level rows; a single message may exceed it); *bp messages, *bc
   level rows. The book input cuts its batches with it (book_input.c), so that they end where blocks end. */
static void block_extent(const AuraSchema *s, int64_t parent_rows, const int64_t *const *group_counts, int64_t p0,
                         int64_t *bp_out, int64_t *bc_out) {
    const int64_t target_p = (int64_t)s->block_target, target_c = block_levels(s);
    int64_t bp = 0, bc = 0;
    while (p0 + bp < parent_rows && bp < target_p) {
        int64_t msg_c = 0;
        for (int g = 0; g < s->num_groups; g++) msg_c += group_counts[g][p0 + bp];
        if (bp > 0 && bc + msg_c > target_c) break;
        bp++;
        bc += msg_c;
    }
    *bp_out = bp;
    *bc_out = bc;
}

/* Does the text of a block of np messages and nc level rows possibly reach its bound (block_text)? */
static int block_text_near(const AuraWriter *w, int64_t np, int64_t nc) {
    double most = 0;
    for (uint32_t i = 0; i < w->schema.num_columns; i++)
        most += (double)w->dicts[i].max_len * (double)(w->schema.columns[i].axis ? nc : np);
    return most >= (double)(w->text_mem / 4);
}

/* Bytes of text in rows [r0, r0 + n) of the columns of one axis (dictionary text; the formatted values of a text form
   are short) */
static int64_t rows_text(const AuraWriter *w, const AuraColIn *cols, int axis, int64_t r0, int64_t n) {
    int64_t sum = 0;
    for (uint32_t i = 0; i < w->schema.num_columns; i++) {
        const AuraColumn *sl = &w->schema.columns[i];
        const WDict *d = &w->dicts[i];
        if (sl->axis != axis || d->max_len == 0) continue;
        const uint8_t *nl = cols[i].nulls;
        const int32_t *ids = sl->text_form ? NULL : (const int32_t *)cols[i].data;
        for (int64_t r = r0; r < r0 + n; r++) {
            if (nl && nl[r]) continue;
            const int64_t id = ids ? ids[r] : sl->text_form && cols[i].hi ? cols[i].hi[r] - 1 : -1;
            if (id >= 0 && id < d->count) sum += d->offs[id + 1] - d->offs[id]; /* the id of an omitted row is anything */
        }
    }
    return sum;
}

static int64_t rows_text_cols(const AuraWriter *w, const AuraColIn *cols, const uint32_t *tcols, uint32_t nt,
                              int64_t r0, int64_t n) {
    int64_t sum = 0;
    for (uint32_t k = 0; k < nt; k++) {
        uint32_t i = tcols[k];
        const AuraColumn *sl = &w->schema.columns[i];
        const WDict *d = &w->dicts[i];
        const uint8_t *nl = cols[i].nulls;
        const int32_t *ids = sl->text_form ? NULL : (const int32_t *)cols[i].data;
        for (int64_t r = r0; r < r0 + n; r++) {
            if (nl && nl[r]) continue;
            const int64_t id = ids ? ids[r] : sl->text_form && cols[i].hi ? cols[i].hi[r] - 1 : -1;
            if (id >= 0 && id < d->count) sum += d->offs[id + 1] - d->offs[id]; /* the id of an omitted row is anything */
        }
    }
    return sum;
}

/* A block also ends with the message that brings its text (every row's, as a reader hands it out) to a quarter of the
   text memory, 64 MiB unless stated: what it takes to read a block is bounded whatever its values are. Cuts the
   block of *bp messages and *bc level rows from (p0, c0) on there; 1 when it did, or when it ends just there. */
static int block_text_cut(const AuraWriter *w, const int64_t *const *group_counts, const AuraColIn *cols, int64_t p0,
                          int64_t c0, int64_t *bp, int64_t *bc) {
    if (!block_text_near(w, *bp, *bc)) return 0;
    uint32_t t0[AURA_MAX_COLUMNS], t1[AURA_MAX_COLUMNS];
    uint32_t n0 = 0, n1 = 0;
    for (uint32_t i = 0; i < w->schema.num_columns; i++) {
        if (w->dicts[i].max_len == 0) continue;
        if (w->schema.columns[i].axis == 0) t0[n0++] = i;
        else t1[n1++] = i;
    }
    int64_t text = 0, c = 0;
    for (int64_t m = 0; m < *bp; m++) {
        int64_t nc = 0;
        for (int g = 0; g < w->schema.num_groups; g++) nc += group_counts[g][p0 + m];
        if (n0) text += rows_text_cols(w, cols, t0, n0, p0 + m, 1);
        if (nc && n1) text += rows_text_cols(w, cols, t1, n1, c0 + c, nc);
        c += nc;
        if (text >= w->text_mem / 4) {
            *bp = m + 1;
            *bc = c;
            return 1;
        }
    }
    return 0;
}

static int writer_emit(AuraWriter *w, int64_t parent_rows, int64_t child_rows,
                       const int64_t *const *group_counts, const AuraColIn *cols,
                       int64_t p0, int64_t c0, int final, int64_t *p_end, int64_t *c_end) {
    int64_t target_p = (int64_t)w->schema.block_target;

    while (p0 < parent_rows) {
        if (w->header_written && w->hints_ready) {
            const int has_groups = w->schema.num_groups > 0;
            int64_t starts[WRITE_WAVE_MAX + 1] = {p0};
            int64_t c_starts[WRITE_WAVE_MAX + 1] = {c0};
            int64_t wave = 0;
            while (wave < WRITE_WAVE_MAX && starts[wave] < parent_rows) {
                int64_t bp = 0, bc = 0;
                if (!has_groups) {
                    bp = parent_rows - starts[wave] < target_p ? parent_rows - starts[wave] : target_p;
                } else {
                    block_extent(&w->schema, parent_rows, group_counts, starts[wave], &bp, &bc);
                }
                const int text_full = block_text_cut(w, group_counts, cols, starts[wave], c_starts[wave], &bp, &bc);
                if (!final && !text_full && bp < target_p && starts[wave] + bp == parent_rows && !w->batch_ends_block)
                    break;
                starts[wave + 1] = starts[wave] + bp;
                c_starts[wave + 1] = c_starts[wave] + bc;
                wave++;
            }
            if (wave >= 2) {
                WBook wave_wb[WRITE_WAVE_MAX + 1];
                memset(wave_wb, 0, sizeof(wave_wb));
                int has_book_state = 0;
                if (has_groups) {
                    int ladder_col = -1, snap_col = -1, S = 0, state_cols[MAX_STATE_COLS];
                    for (uint32_t i = 0; i < w->schema.num_columns; i++) {
                        const AuraColumn *sl = &w->schema.columns[i];
                        if (sl->pred_op == AURA_OP_LADDER && ladder_col < 0) ladder_col = (int)i;
                        if (sl->column_flags & AURA_COL_SNAP_CLEAR) snap_col = (int)i;
                        if (sl->pred_op == AURA_OP_STATE && S < MAX_STATE_COLS) state_cols[S++] = (int)i;
                    }
                    if (ladder_col >= 0 && S > 0) {
                        int pr = wbook_wave_prepass(&w->schema, &w->book, group_counts, cols, starts, c_starts, wave,
                                                    ladder_col, snap_col, S, state_cols, wave_wb);
                        if (pr < 0) return AURA_ERR_NOMEM;
                        if (pr > 0) wave = 0; /* fall back cleanly to sequential block path */
                        else has_book_state = 1;
                    }
                }
                if (wave >= 2) {
                    int rc = writer_reserve_blocks(w, wave);
                    if (rc != AURA_OK) {
                        if (has_book_state) for (int64_t k = 1; k <= wave; k++) wbook_free(&wave_wb[k]);
                        return rc;
                    }
                    KeyStatTmp *ktmp = NULL;
                    if (w->nkey_cols > 0) {
                        ktmp = (KeyStatTmp *)malloc(sizeof(KeyStatTmp) * (size_t)wave * w->nkey_cols);
                        if (!ktmp) {
                            if (has_book_state) for (int64_t k = 1; k <= wave; k++) wbook_free(&wave_wb[k]);
                            return AURA_ERR_NOMEM;
                        }
                    }
                    WriteJob W = {
                        .schema       = &w->schema,
                        .hints        = w->hints,
                        .cols         = cols,
                        .group_counts = has_groups ? group_counts : NULL,
                        .starts       = starts,
                        .c_starts     = has_groups ? c_starts : NULL,
                        .wave_wb      = has_book_state ? wave_wb : NULL,
                        .const_wb     = has_groups && !has_book_state ? &w->book : NULL,
                        .nb           = wave,
                        .bufs         = w->wave_bufs,
                        .nkey_cols    = w->nkey_cols,
                        .key_cols     = w->key_cols,
                        .key_tmp      = ktmp,
                        .next_idx     = 0,
                        .rc           = AURA_OK
                    };
                    run_pool_job(write_worker, &W, wave, 0);
                    if (W.rc != AURA_OK) {
                        if (has_book_state) for (int64_t k = 1; k <= wave; k++) wbook_free(&wave_wb[k]);
                        free(ktmp);
                        return W.rc;
                    }
                    if (has_book_state) {
                        wbook_free(&w->book);
                        w->book = wave_wb[wave];
                        for (int64_t k = 1; k < wave; k++) wbook_free(&wave_wb[k]);
                    }
                    if (has_groups) {
                        for (int64_t k = 0; k < wave; k++) {
                            w->book_counts.blocks          += W.bcounts[k].blocks;
                            w->book_counts.blocks_mode2    += W.bcounts[k].blocks_mode2;
                            w->book_counts.blocks_mode3    += W.bcounts[k].blocks_mode3;
                            w->book_counts.blocks_wide     += W.bcounts[k].blocks_wide;
                            if (W.bcounts[k].max_levels > w->book_counts.max_levels)
                                w->book_counts.max_levels   = W.bcounts[k].max_levels;
                            w->book_counts.messages        += W.bcounts[k].messages;
                            w->book_counts.messages_repeat += W.bcounts[k].messages_repeat;
                            w->book_counts.runs_unsorted   += W.bcounts[k].runs_unsorted;
                        }
                    }
                    if ((rc = writer_log_dicts(w)) != AURA_OK) { free(ktmp); return rc; }
                    for (int64_t k = 0; k < wave; k++) {
                        int64_t bidx = w->nblocks++;
                        AuraBlockInfo *bi = &w->blocks[bidx];
                        bi->offset      = w->file_pos;
                        bi->len         = (uint64_t)w->wave_bufs[k].len;
                        bi->parent_rows = W.bps[k];
                        bi->child_rows  = W.bcs[k];
                        bi->parent_row0 = w->tot_parent;
                        bi->child_row0  = w->tot_child;
                        bi->min_ts      = W.min_ts[k];
                        bi->max_ts      = W.max_ts[k];
                        bi->crc32       = W.crcs[k];
                        if (ktmp && (rc = writer_store_key_stats(w, bidx, ktmp + k * (int64_t)w->nkey_cols)) != AURA_OK) {
                            free(ktmp);
                            return rc;
                        }
                        rc = writer_emit_bytes(w, w->wave_bufs[k].data, w->wave_bufs[k].len);
                        if (rc != AURA_OK) { free(ktmp); return rc; }
                        w->tot_parent += W.bps[k];
                        w->tot_child  += W.bcs[k];
                        p0 += W.bps[k];
                        c0 += W.bcs[k];
                    }
                    if (w->fp && fflush(w->fp) != 0) { free(ktmp); return write_err(w); }
                    free(ktmp);
                    continue;
                }
            }
        }

        int64_t bp = 0, bc = 0;
        if (w->schema.num_groups == 0) {
            bp = (parent_rows - p0 < target_p) ? (parent_rows - p0) : target_p;
        } else {
            block_extent(&w->schema, parent_rows, group_counts, p0, &bp, &bc);
        }
        const int text_full = block_text_cut(w, group_counts, cols, p0, c0, &bp, &bc);
        /* a block that ends with the rows may grow with the next batch, unless the caller knows it ends there */
        if (!final && !text_full && bp < target_p && p0 + bp == parent_rows && !w->batch_ends_block) break;

        if (!w->header_written) {
            int need_auto = 0;
            for (uint32_t i = 0; i < w->schema.num_columns; i++)
                if (w->schema.columns[i].pred_op == AURA_OP_AUTO || w->schema.columns[i].ctx_mode == AURA_CTX_AUTO)
                    need_auto = 1;
            if (need_auto) {
                /* The typed writer owns the column order (the file keeps each column's position), so the planner
                   may change it there; the rows given here, the staged rows and the per-column state follow */
                const int own_order = w->typed && !typed_is_book(w->typed); /* a book keeps its column order (7.9) */
                uint32_t *perm = own_order ? (uint32_t *)malloc(sizeof(uint32_t) * w->schema.num_columns) : NULL;
                if (own_order && !perm) return AURA_ERR_NOMEM;
                int reordered = 0;
                free(w->gain);
                w->gain = (PlanGain *)malloc(sizeof(PlanGain) * w->schema.num_columns);
                if (!w->gain) { free(perm); return AURA_ERR_NOMEM; }
                /* not final: rows follow these, the table's size is not known and the plan gets the full sample */
                /* a first block cut for its text: planned from its rows alone, whatever came with them */
                const int alone = text_full && w->plan_span == 0;
                const int64_t np = alone ? bp : parent_rows, nc = alone ? bc : child_rows;
                int rc = plan_auto_impl(&w->schema, np, nc, group_counts, cols, perm, &reordered, w->gain,
                                        w->stated, final ? 0 : INT64_MAX,
                                        w->plan_span > 0 ? w->plan_span : (np < target_p ? np : target_p));
                if (rc == AURA_OK && reordered) rc = writer_apply_order(w, perm, (AuraColIn *)cols);
                free(perm);
                if (rc != AURA_OK) return rc;
            }
            int rc = writer_write_header(w);
            if (rc != AURA_OK) return rc;
        }

        int64_t min_ts = 0, max_ts = 0;
        int rc = encode_block(&w->schema, &w->book, &w->book_counts, w->hints_ready ? w->hints : NULL,
                              w->hints_ready ? NULL : w->hints,
                              bp, bc, group_counts, cols, p0, c0, &w->blk_buf, &min_ts, &max_ts);
        if (rc != AURA_OK) return rc;
        w->hints_ready = 1;

        rc = writer_reserve_blocks(w, 1);
        if (rc != AURA_OK) return rc;

        int64_t bidx = w->nblocks++;
        AuraBlockInfo *bi = &w->blocks[bidx];
        bi->offset      = w->file_pos;
        bi->len         = (uint64_t)w->blk_buf.len;
        bi->parent_rows = bp;
        bi->child_rows  = bc;
        bi->parent_row0 = w->tot_parent;
        bi->child_row0  = w->tot_child;
        bi->min_ts      = min_ts;
        bi->max_ts      = max_ts;
        bi->crc32       = aura_crc32(w->blk_buf.data, w->blk_buf.len, 0);
        if (w->nkey_cols > 0) {
            KeyStatTmp ktmp[AURA_MAX_KEY_COLS];
            for (uint32_t s = 0; s < w->nkey_cols; s++) {
                uint32_t col = w->key_cols[s];
                key_stat_compute(&w->schema.columns[col], cols[col].data, cols[col].nulls, p0, bp, &ktmp[s]);
            }
            rc = writer_store_key_stats(w, bidx, ktmp);
            if (rc != AURA_OK) return rc;
        }

        rc = writer_log_dicts(w);
        if (rc != AURA_OK) return rc;
        rc = writer_emit_bytes(w, w->blk_buf.data, w->blk_buf.len);
        if (rc != AURA_OK) return rc;
        if (w->fp && fflush(w->fp) != 0) return write_err(w);

        w->tot_parent += bp;
        w->tot_child  += bc;
        p0 += bp;
        c0 += bc;
    }
    *p_end = p0;
    *c_end = c0;
    return AURA_OK;
}

static int stage_reserve(AuraWriter *w, int64_t need_p, int64_t need_c) {
    const AuraSchema *s = &w->schema;
    for (int axis = 0; axis < 2; axis++) {
        int64_t need = axis ? need_c : need_p, cap = axis ? w->st_cap_c : w->st_cap_p;
        if (need <= cap) continue;
        int64_t ncap = cap ? cap : 1024;
        while (ncap < need) ncap *= 2;
        for (uint32_t i = 0; i < s->num_columns; i++) {
            if (s->columns[i].axis != axis) continue;
            StageCol *sc = &w->st_col[i];
            uint8_t *d = (uint8_t *)realloc(sc->data, stage_esz(&s->columns[i]) * (size_t)ncap);
            if (!d) return AURA_ERR_NOMEM;
            sc->data = d;
            if (sc->nulls) {
                uint8_t *nl = (uint8_t *)realloc(sc->nulls, (size_t)ncap);
                if (!nl) return AURA_ERR_NOMEM;
                sc->nulls = nl;
            }
            if (sc->hi) {
                int64_t *hp = (int64_t *)realloc(sc->hi, sizeof(int64_t) * (size_t)ncap);
                if (!hp) return AURA_ERR_NOMEM;
                sc->hi = hp;
            }
        }
        if (axis == 0) {
            for (int g = 0; g < s->num_groups; g++) {
                int64_t *gp = (int64_t *)realloc(w->st_gc[g], sizeof(int64_t) * (size_t)ncap);
                if (!gp) return AURA_ERR_NOMEM;
                w->st_gc[g] = gp;
            }
            w->st_cap_p = ncap;
        } else {
            w->st_cap_c = ncap;
        }
    }
    return AURA_OK;
}

/* Copy messages [p0, p0 + np) and their levels [c0, c0 + nc) behind the rows already staged */
static int stage_append(AuraWriter *w, int64_t p0, int64_t np, int64_t c0, int64_t nc,
                        const int64_t *const *group_counts, const AuraColIn *cols) {
    if (np <= 0) return AURA_OK;
    const AuraSchema *s = &w->schema;
    int rc = stage_reserve(w, w->st_p + np, w->st_c + nc);
    if (rc != AURA_OK) return rc;
    for (uint32_t i = 0; i < s->num_columns; i++) {
        const AuraColumn *sl = &s->columns[i];
        StageCol *sc = &w->st_col[i];
        int64_t have = sl->axis ? w->st_c : w->st_p, off = sl->axis ? c0 : p0, n = sl->axis ? nc : np;
        int64_t cap = sl->axis ? w->st_cap_c : w->st_cap_p;
        size_t esz = stage_esz(sl);
        if (have == 0) sc->is_f64 = cols[i].input_is_f64;
        if (n > 0) memcpy(sc->data + esz * (size_t)have, (const uint8_t *)cols[i].data + esz * (size_t)off, esz * (size_t)n);
        const uint8_t *nl = (sl->column_flags & AURA_COL_NULLABLE) ? cols[i].nulls : NULL;
        if (nl && !sc->nulls) {
            sc->nulls = (uint8_t *)calloc((size_t)(cap ? cap : 1), 1);
            if (!sc->nulls) return AURA_ERR_NOMEM;
        }
        if (sc->nulls && n > 0) {
            if (nl) memcpy(sc->nulls + have, nl + off, (size_t)n);
            else memset(sc->nulls + have, 0, (size_t)n);
        }
        /* high words (text-form columns: exception words): staged once any batch has them; rows without them
           are the sign of their value (text forms: 0, a row of the form) */
        const int64_t *hi = col_has_words(sl) && !cols[i].input_is_f64 ? cols[i].hi : NULL;
        int text = sl->text_form != 0;
        if (hi && !sc->hi) {
            sc->hi = (int64_t *)malloc(sizeof(int64_t) * (size_t)(cap ? cap : 1));
            if (!sc->hi) return AURA_ERR_NOMEM;
            const int64_t *lo = (const int64_t *)sc->data;
            for (int64_t k = 0; k < have; k++) sc->hi[k] = text ? 0 : lo[k] >> 63;
        }
        if (sc->hi && n > 0) {
            if (hi) memcpy(sc->hi + have, hi + off, sizeof(int64_t) * (size_t)n);
            else if (text) memset(sc->hi + have, 0, sizeof(int64_t) * (size_t)n);
            else {
                const int64_t *lo = (const int64_t *)sc->data + have;
                for (int64_t k = 0; k < n; k++) sc->hi[have + k] = lo[k] >> 63;
            }
        }
    }
    for (int g = 0; g < s->num_groups; g++)
        memcpy(w->st_gc[g] + w->st_p, group_counts[g] + p0, sizeof(int64_t) * (size_t)np);
    w->st_p += np;
    w->st_c += nc;
    return AURA_OK;
}

/* Do the staged rows hold a block's text? Counts the rows added since the last call. */
static int stage_text_full(AuraWriter *w) {
    if (!block_text_near(w, w->st_p, w->st_c)) return 0;
    AuraColIn cin[AURA_MAX_COLUMNS];
    for (uint32_t i = 0; i < w->schema.num_columns; i++)
        cin[i] = (AuraColIn){.data = w->st_col[i].data, .nulls = w->st_col[i].nulls, .hi = w->st_col[i].hi};
    w->st_text += rows_text(w, cin, 0, w->st_text_p, w->st_p - w->st_text_p);
    w->st_text += rows_text(w, cin, 1, w->st_text_c, w->st_c - w->st_text_c);
    w->st_text_p = w->st_p;
    w->st_text_c = w->st_c;
    return w->st_text >= w->text_mem / 4;
}

/* Code the complete blocks among the staged rows (all of them when final) and move the rest to the front */
static int writer_flush_stage(AuraWriter *w, int final) {
    if (w->st_p == 0) return AURA_OK;
    const AuraSchema *s = &w->schema;
    /* rows that do not fill a block in any way stay: said by counts, not by a walk over them for every batch */
    if (!final && !w->batch_ends_block && w->st_p < (int64_t)s->block_target && w->st_c <= block_levels(s) &&
        !stage_text_full(w))
        return AURA_OK;
    AuraColIn *cin = (AuraColIn *)calloc(s->num_columns, sizeof(AuraColIn));
    if (!cin) return AURA_ERR_NOMEM;
    const int64_t *gc[AURA_MAX_GROUPS] = {0};
    for (uint32_t i = 0; i < s->num_columns; i++) {
        cin[i].data = w->st_col[i].data;
        cin[i].nulls = w->st_col[i].nulls;
        cin[i].input_is_f64 = w->st_col[i].is_f64;
        cin[i].hi = w->st_col[i].hi;
    }
    for (int g = 0; g < s->num_groups; g++) gc[g] = w->st_gc[g];
    int64_t pe = 0, ce = 0;
    int rc = writer_emit(w, w->st_p, w->st_c, s->num_groups ? gc : NULL, cin, 0, 0, final, &pe, &ce);
    free(cin);
    if (rc != AURA_OK) return rc;
    if (pe > 0) {
        int64_t rp = w->st_p - pe, rcn = w->st_c - ce;
        for (uint32_t i = 0; i < s->num_columns; i++) {
            const AuraColumn *sl = &s->columns[i];
            StageCol *sc = &w->st_col[i];
            int64_t done = sl->axis ? ce : pe, rest = sl->axis ? rcn : rp;
            size_t esz = stage_esz(sl);
            if (rest > 0) {
                memmove(sc->data, sc->data + esz * (size_t)done, esz * (size_t)rest);
                if (sc->nulls) memmove(sc->nulls, sc->nulls + done, (size_t)rest);
                if (sc->hi) memmove(sc->hi, sc->hi + done, sizeof(int64_t) * (size_t)rest);
            }
        }
        for (int g = 0; g < s->num_groups; g++)
            if (rp > 0) memmove(w->st_gc[g], w->st_gc[g] + pe, sizeof(int64_t) * (size_t)rp);
        w->st_p = rp;
        w->st_c = rcn;
        w->st_text = w->st_text_p = w->st_text_c = 0;
    }
    return AURA_OK;
}

int aura_writer_write_batch(AuraWriter *w, int64_t parent_rows, int64_t child_rows,
                            const int64_t *const *group_counts, const AuraColIn *cols) {
    if (!w || w->finished || parent_rows < 0 || child_rows < 0 || !cols) return AURA_ERR_ARGS;
    if (parent_rows == 0) return child_rows == 0 ? AURA_OK : AURA_ERR_ARGS;
    {
        /* The block splitter walks group_counts and the encoder reads child_rows values per child column:
           the counts must be non-negative and add up to child_rows exactly. */
        const AuraSchema *cs = &w->schema;
        if (cs->num_groups == 0) {
            if (child_rows != 0) return AURA_ERR_ARGS;
        } else {
            if (!group_counts) return AURA_ERR_ARGS;
            for (int g = 0; g < cs->num_groups; g++)
                if (!group_counts[g]) return AURA_ERR_ARGS;
            int64_t sum = 0;
            for (int64_t m = 0; m < parent_rows; m++) {
                int64_t msg = 0;
                for (int g = 0; g < cs->num_groups; g++) {
                    int64_t c = group_counts[g][m];
                    if (c < 0 || c > child_rows - sum) return AURA_ERR_ARGS;
                    sum += c;
                    msg += c;
                }
                if (msg > AURA_MAX_MSG_LEVELS) return AURA_ERR_ARGS; /* a block cannot hold such a message */
            }
            if (sum != child_rows) return AURA_ERR_ARGS;
        }
        /* A null on a column that was not declared nullable cannot be stored; refuse it instead of writing 0 */
        for (uint32_t i = 0; i < cs->num_columns; i++) {
            const AuraColumn *sl = &cs->columns[i];
            int64_t n = (sl->axis == 0) ? parent_rows : child_rows;
            if (!cols[i].nulls || (sl->column_flags & AURA_COL_NULLABLE) || n <= 0) continue;
            if (memchr_nonzero(cols[i].nulls, n)) return AURA_ERR_ARGS;
        }
        /* A price-keyed book: the depth view marks a missing level with INT64_MIN, and a level whose
           quantity (the first STATE column) is not positive is not resting. Refuse a price of INT64_MIN
           and a negative quantity instead of storing values that the depth view would misread. */
        if (cs->key_mode == AURA_KEY_GROUP_PRICE && cs->num_groups > 0 && child_rows > 0) {
            int seen_state = 0;
            for (uint32_t i = 0; i < cs->num_columns; i++) {
                const AuraColumn *sl = &cs->columns[i];
                if (sl->axis != 1 || !cols[i].data) continue;
                int is_px = sl->pred_op == AURA_OP_LADDER;
                int is_qty = sl->pred_op == AURA_OP_STATE && !seen_state;
                if (sl->pred_op == AURA_OP_STATE) seen_state = 1;
                if (!is_px && !is_qty) continue;
                if (cols[i].input_is_f64) {
                    /* a double that is not finite never becomes a price or quantity (it fails at coding, maybe
                       only at finish): refuse it here, with this batch */
                    const double *v = (const double *)cols[i].data;
                    for (int64_t r = 0; r < child_rows; r++)
                        if (!isfinite(v[r]) || (is_qty && v[r] < 0)) return AURA_ERR_ARGS;
                } else {
                    const int64_t *v = (const int64_t *)cols[i].data;
                    for (int64_t r = 0; r < child_rows; r++)
                        if (is_px ? v[r] == INT64_MIN : v[r] < 0) return AURA_ERR_ARGS;
                }
            }
        }
    }

    if (w->failed) return w->failed;
    {
        int rc = writer_check_str_ids(w, parent_rows, child_rows, cols);
        if (rc != AURA_OK) return rc;
    }
    /* an F32 column holds float32 bit patterns, so its values are unsigned 32-bit */
    for (uint32_t i = 0; i < w->schema.num_columns; i++) {
        const AuraColumn *sl = &w->schema.columns[i];
        if (!(sl->column_flags & AURA_COL_F32) || !cols[i].data || cols[i].input_is_f64) continue;
        const int64_t *v = (const int64_t *)cols[i].data;
        int64_t n = sl->axis ? child_rows : parent_rows;
        for (int64_t r = 0; r < n; r++)
            if ((uint64_t)v[r] > 0xFFFFFFFFull) return AURA_ERR_ARGS;
    }
    const AuraSchema *s = &w->schema;
    int64_t target_p = (int64_t)s->block_target;

    /* Staged rows were copied in one input representation; a batch in the other one closes the open block */
    if (w->st_p > 0) {
        int same = 1;
        for (uint32_t i = 0; i < s->num_columns; i++)
            if ((w->st_col[i].is_f64 != 0) != (cols[i].input_is_f64 != 0)) same = 0;
        if (!same) {
            int rc = writer_flush_stage(w, 1);
            if (rc != AURA_OK) return (w->failed = rc);
        }
    }

    int64_t p = 0, c = 0;
    while (p < parent_rows) {
        if (w->st_p == 0) {
            /* Nothing pending: code whole blocks straight from the caller's arrays, keep the tail */
            int64_t pe = p, ce = c;
            int rc = writer_emit(w, parent_rows, child_rows, group_counts, cols, p, c, 0, &pe, &ce);
            if (rc != AURA_OK) return (w->failed = rc);
            rc = stage_append(w, pe, parent_rows - pe, ce, child_rows - ce, group_counts, cols);
            if (rc != AURA_OK) return (w->failed = rc);
            break;
        }
        int64_t take = parent_rows - p, tc = 0;
        if (take > target_p - w->st_p) take = target_p - w->st_p;
        if (take < 1) take = 1;
        for (int g = 0; g < s->num_groups; g++)
            for (int64_t m = 0; m < take; m++) tc += group_counts[g][p + m];
        int rc = stage_append(w, p, take, c, tc, group_counts, cols);
        if (rc != AURA_OK) return (w->failed = rc);
        p += take;
        c += tc;
        rc = writer_flush_stage(w, 0);
        if (rc != AURA_OK) return (w->failed = rc);
    }
    return AURA_OK;
}

int aura_writer_finish(AuraWriter *w) {
    if (!w || w->finished) return AURA_ERR_ARGS;
    if (w->failed) return w->failed;
    if (w->typed) {
        int rc = typed_finish(w);
        if (rc != AURA_OK) return (w->failed = rc);
    }
    {
        int rc = writer_flush_stage(w, 1);
        if (rc != AURA_OK) return (w->failed = rc);
    }
    if (!w->header_written) {
        for (uint32_t i = 0; i < w->schema.num_columns; i++) {
            if (w->schema.columns[i].pred_op == AURA_OP_AUTO) w->schema.columns[i].pred_op = AURA_OP_RAW;
            if (w->schema.columns[i].ctx_mode == AURA_CTX_AUTO) w->schema.columns[i].ctx_mode = AURA_CTX_NONE;
        }
        int rc = writer_write_header(w);
        if (rc != AURA_OK) return rc;
    }

    if (w->nblocks > (int64_t)UINT32_MAX) return AURA_ERR_OVERFLOW;

    /* Optional named attachment payloads: stored between the last block and dict_offset, each with its own
       CRC-32 verified on read; normal table readers never touch these bytes (docs/SPEC.md 3.8). */
    for (uint32_t k = 0; k < w->nattach; k++) {
        WAttach *a = &w->attach[k];
        a->offset = w->file_pos;
        int rc = writer_emit_bytes(w, a->stored, a->stored_len);
        if (rc != AURA_OK) return rc;
    }

    /* Dictionary section: one record per STR column and per text-form column, in column order.
       Interning is done, so drop all hash tables first and free each dictionary as soon as it is coded. */
    for (uint32_t i = 0; i < w->schema.num_columns; i++) {
        free(w->dicts[i].table);
        w->dicts[i].table = NULL;
        w->dicts[i].tmask = 0;
    }
    uint64_t dict_offset = w->file_pos;
    uint32_t fcrc = 0;
    {   /* text that no block came after (a joined file without rows) into the journal too */
        int rc = writer_log_dicts(w);
        if (rc != AURA_OK) return rc;
    }
    for (uint32_t i = 0; i < w->schema.num_columns; i++) {
        if (!col_has_dict(&w->schema.columns[i])) continue;
        int rc = wdict_encode(w, &w->dicts[i], &fcrc);
        wdict_free(&w->dicts[i]);
        if (rc != AURA_OK) return (w->failed = rc); /* part of the record may be in the file */
    }

    uint64_t index_offset = w->file_pos;
    BufW iw = {0};
    uint64_t prev_off = 0;
    int64_t  prev_ts  = 0;
    for (int64_t b = 0; b < w->nblocks; b++) {
        const AuraBlockInfo *bi = &w->blocks[b];
        bw_uv(&iw, bi->offset - prev_off);
        bw_uv(&iw, bi->len);
        bw_uv(&iw, (uint64_t)bi->parent_rows);
        if (w->schema.num_groups > 0) bw_uv(&iw, (uint64_t)bi->child_rows);
        bw_sv(&iw, wdiff(bi->min_ts, prev_ts));
        bw_uv(&iw, (uint64_t)wdiff(bi->max_ts, bi->min_ts));
        bw_u32le(&iw, bi->crc32);
        for (uint32_t k = 0; k < w->nkey_cols; k++) {
            const AuraColumn *kc = &w->schema.columns[w->key_cols[k]];
            const KeyBlkStat *ks = &w->key_stats[b * (int64_t)w->nkey_cols + k];
            const int is_u = col_key_is_unsigned(kc);
            const uint64_t bias = is_u ? 0 : (UINT64_C(1) << 63);
            const uint8_t tag = (uint8_t)((ks->has_null ? 1u : 0u) | (ks->is_range ? 2u : ((uint32_t)ks->count << 2)));
            bw_u8(&iw, tag);
            if (ks->is_range) {
                if (is_u) bw_uv(&iw, ks->lo);
                else bw_sv(&iw, (int64_t)ks->lo);
                bw_uv(&iw, (ks->hi ^ bias) - (ks->lo ^ bias));
            } else if (ks->count > 0) {
                const uint64_t *vs = w->key_set_vals + ks->set_off;
                if (is_u) bw_uv(&iw, vs[0]);
                else bw_sv(&iw, (int64_t)vs[0]);
                uint64_t prev_u = vs[0] ^ bias;
                for (uint8_t j = 1; j < ks->count; j++) {
                    uint64_t cur_u = vs[j] ^ bias;
                    bw_uv(&iw, cur_u - prev_u - 1);
                    prev_u = cur_u;
                }
            }
        }
        prev_off = bi->offset;
        prev_ts  = bi->min_ts;
    }
    if (iw.err) { free(iw.data); return iw.err; }
    fcrc = aura_crc32(iw.data, iw.len, fcrc);
    int rc = writer_emit_bytes(w, iw.data, iw.len);
    free(iw.data);
    if (rc != AURA_OK) return rc;

    /* Optional attachment directory: follows the block directory when nattach > 0, covered by footer_crc32 */
    uint32_t attach_dir_len = 0;
    if (w->nattach > 0) {
        BufW aw = {0};
        bw_uv(&aw, (uint64_t)w->nattach);
        for (uint32_t k = 0; k < w->nattach; k++) {
            const WAttach *a = &w->attach[k];
            bw_str(&aw, a->name);
            bw_u8(&aw, a->codec);
            bw_u8(&aw, a->flags);
            bw_uv(&aw, a->offset);
            bw_uv(&aw, (uint64_t)a->stored_len);
            bw_uv(&aw, a->raw_len);
            bw_u32le(&aw, a->crc32);
        }
        if (aw.err) { free(aw.data); return aw.err; }
        if (aw.len > (int64_t)UINT32_MAX) { free(aw.data); return AURA_ERR_OVERFLOW; }
        attach_dir_len = (uint32_t)aw.len;
        fcrc = aura_crc32(aw.data, aw.len, fcrc);
        rc = writer_emit_bytes(w, aw.data, aw.len);
        free(aw.data);
        if (rc != AURA_OK) return rc;
    }

    /* Trailer: index_offset | dict_offset | num_blocks | footer_crc32 | attach_dir_len | "AIX1" */
    uint8_t trailer[AURA_TRAILER_LEN] = {0};
    for (int i = 0; i < 8; i++) trailer[i] = (uint8_t)(index_offset >> (8 * i));
    for (int i = 0; i < 8; i++) trailer[8 + i] = (uint8_t)(dict_offset >> (8 * i));
    uint32_t nb = (uint32_t)w->nblocks;
    for (int i = 0; i < 4; i++) trailer[16 + i] = (uint8_t)(nb >> (8 * i));
    for (int i = 0; i < 4; i++) trailer[20 + i] = (uint8_t)(fcrc >> (8 * i));
    for (int i = 0; i < 4; i++) trailer[24 + i] = (uint8_t)(attach_dir_len >> (8 * i));
    memcpy(trailer + 28, "AIX1", 4);

    rc = writer_emit_bytes(w, trailer, AURA_TRAILER_LEN);
    if (rc != AURA_OK) return rc;
    if (w->schema.num_groups >= 2) { /* a book that ends crossed: its best bid above its best ask */
        int gb = book_dir(&w->schema, 0) < 0 ? 0 : 1, ga = 1 - gb;
        const WBook *b = &w->book;
        if (b->n[gb] > 0 && b->n[ga] > 0 && b->px[gb][b->n[gb] - 1] > b->px[ga][0]) {
            size_t k = strlen(w->book_note);
            snprintf(w->book_note + k, sizeof w->book_note - k, "%sthe book ends crossed (best bid above best ask)",
                     k ? "; " : "");
        }
    }
    if (w->header_stale || w->schema.book_flags != w->header_book_flags || writer_version(w) != w->header_version) {
        /* a fact of the rows found after the header was written (a message without levels, AURA_BOOK_EMPTY_ROWS), or
           metadata values replaced by others of their length (aura_writer_update_meta): the header again, with the
           version it needs. It differs in those bytes alone (the plan text leaves the fact out), so it has the same
           length; the prefix gets the version and the header's checksum. */
        uint8_t prefix[16];
        BufW hw = {0};
        rc = writer_header_bytes(w, prefix, &hw);
        if (rc == AURA_OK && hw.len != w->header_len)
            rc = terr(AURA_ERR_SCHEMA, "internal error: the header does not fit where it was written");
        if (rc != AURA_OK) { free(hw.data); return (w->failed = rc); }
        if (w->fp) {
            if (aura_os_fseek64(w->fp, 0, SEEK_SET) != 0 || fwrite(prefix, 1, 16, w->fp) != 16 ||
                aura_os_fseek64(w->fp, AURA_HEADER_OFFSET, SEEK_SET) != 0 ||
                fwrite(hw.data, 1, (size_t)hw.len, w->fp) != (size_t)hw.len || aura_os_fseek64(w->fp, 0, SEEK_END) != 0) {
                free(hw.data);
                return (w->failed = terr(AURA_ERR_IO, "cannot write '%s': %s", w->target, strerror(errno)));
            }
        } else {
            memcpy(w->mem_out.data, prefix, 16);
            memcpy(w->mem_out.data + AURA_HEADER_OFFSET, hw.data, (size_t)hw.len);
        }
        free(hw.data);
        w->header_book_flags = w->schema.book_flags;
        w->header_version = prefix[4];
        w->header_stale = 0;
    }
    {   /* the notes area (3.1.1), now that the rows and the time range are known */
        uint8_t notes[AURA_NOTES_BYTES];
        notes_build(notes, writer_version(w), &w->schema, w->blocks, w->nblocks, w->tot_parent,
                    w->tot_child, w->description, w->book_note);
        if (w->fp) {
            if (aura_os_fseek64(w->fp, AURA_NOTES_OFFSET, SEEK_SET) != 0 ||
                fwrite(notes, 1, sizeof notes, w->fp) != sizeof notes ||
                aura_os_fseek64(w->fp, 0, SEEK_END) != 0)
                return (w->failed = terr(AURA_ERR_IO, "cannot write '%s': %s", w->target, strerror(errno)));
        } else {
            memcpy(w->mem_out.data + AURA_NOTES_OFFSET, notes, sizeof notes);
        }
    }
    if (w->fp && (rc = writer_land_file(w)) != AURA_OK) return (w->failed = rc);
    w->finished = 1;
    return AURA_OK;
}

const uint8_t *aura_writer_buf_data(const AuraWriter *w, int64_t *out_len) {
    if (!w || w->target) return NULL;
    if (out_len) *out_len = w->mem_out.len;
    return w->mem_out.data;
}

const AuraSchema *aura_writer_schema(const AuraWriter *w) { return w ? &w->schema : NULL; }

int aura_writer_book_counts(const AuraWriter *w, AuraBookCounts *out) {
    if (!w || !out) return AURA_ERR_ARGS;
    *out = w->book_counts;
    return AURA_OK;
}

void aura_writer_close(AuraWriter *w) {
    if (!w) return;
    typed_free(w->typed);
    if (w->fp) fclose(w->fp);
    if (w->dict_fp) fclose(w->dict_fp);
    if (w->tmp) aura_os_remove(w->tmp); /* never finished: the core's own temporary file goes, the target stays */
    if (w->dict_tmp) aura_os_remove(w->dict_tmp);
    free(w->tmp);
    free(w->dict_tmp);
    free(w->target);
    free(w->mem_out.data);
    free(w->blk_buf.data);
    for (int k = 0; k < WRITE_WAVE_MAX; k++) free(w->wave_bufs[k].data);
    free(w->blocks);
    free(w->key_stats);
    free(w->key_set_vals);
    free(w->derived);
    free(w->description);
    free(w->gain);
    free(w->stated);
    wbook_free(&w->book);
    for (uint32_t m = 0; m < w->nmeta; m++) { free(w->meta[m].key); free(w->meta[m].val); }
    for (uint32_t k = 0; k < w->nattach; k++) free(w->attach[k].stored);
    free(w->attach);
    for (uint32_t i = 0; i < AURA_MAX_COLUMNS; i++) wdict_free(&w->dicts[i]);
    for (uint32_t i = 0; i < AURA_MAX_COLUMNS; i++) { free(w->st_col[i].data); free(w->st_col[i].nulls); free(w->st_col[i].hi); }
    for (int g = 0; g < AURA_MAX_GROUPS; g++) free(w->st_gc[g]);
    free(w);
}
