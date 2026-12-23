/* util.c: small shared helpers: dependency masks, wrapping integer math, zigzag, float-to-tick conversion,
   powers of 10, the growable byte writer (BufW), the bounds-checked reader (BufR), the bit writer and reader,
   and the histogram hash table the planner and the lane encoder count values with.
   May call: nothing.
   docs/SPEC.md: 2.1-2.3. Included by the unity file csrc/aura.c. */

static inline int mask_has(const AuraMask *m, uint32_t i) { return (int)((m->w[i >> 6] >> (i & 63)) & 1ULL); }
static inline void mask_set(AuraMask *m, uint32_t i) { m->w[i >> 6] |= 1ULL << (i & 63); }
static inline void mask_or(AuraMask *d, const AuraMask *a) { for (int k = 0; k < AURA_MASK_WORDS; k++) d->w[k] |= a->w[k]; }
static inline int mask_any_and(const AuraMask *a, const AuraMask *b) {
    for (int k = 0; k < AURA_MASK_WORDS; k++) if (a->w[k] & b->w[k]) return 1;
    return 0;
}
static inline int mask_count(const AuraMask *m) {
    int c = 0;
    for (int k = 0; k < AURA_MASK_WORDS; k++) c += __builtin_popcountll(m->w[k]);
    return c;
}

/* A column with a string dictionary in the file: a STR column, or a column with a text form (its exceptions) */
static inline int col_has_dict(const AuraColumn *sl) { return sl->phys_kind == AURA_KIND_STR || sl->text_form != 0; }
/* A column whose AuraColIn / AuraColOut `hi` words hold something: 128-bit high words, or text exception ids */
static inline int col_has_words(const AuraColumn *sl) {
    return sl->text_form != 0 || ((sl->column_flags & AURA_COL_EXCEPTIONS) && sl->phys_kind == AURA_KIND_INT64);
}

/* A DECIMAL column stored at each block's own number of places (docs/SPEC.md 4.7): its scale is not its type's */
static inline int col_has_places(const AuraColumn *sl) {
    return sl->logical.type == AURA_T_DECIMAL && sl->scale != sl->logical.dec_scale;
}

static inline int64_t wadd(int64_t a, int64_t b) { return (int64_t)((uint64_t)a + (uint64_t)b); }
static inline int64_t wdiff(int64_t a, int64_t b) { return (int64_t)((uint64_t)a - (uint64_t)b); }
static inline uint64_t zz(int64_t v) { return ((uint64_t)v << 1) ^ (uint64_t)(v >> 63); }
static inline int64_t unzz(uint64_t u) { return (int64_t)(u >> 1) ^ -(int64_t)(u & 1); }
static inline uint64_t uabs64(int64_t x) { return x < 0 ? 0ULL - (uint64_t)x : (uint64_t)x; }
static inline int bitlen64(uint64_t v) { return v ? 64 - __builtin_clzll(v) : 0; }

/* Decimal fixed-point conversion. The encoder and the exactness probes below share these two helpers so
   they can never disagree. Ticks are accepted only while |ticks| <= 2^53: every such integer is an exact
   double, so (double)ticks / 10^scale is a single correctly-rounded IEEE division on every platform. */
#define AURA_TICK_LIMIT 9007199254740992.0
static inline int f64_to_ticks(double d, double p10, int64_t *out) {
    double r = d * p10;
    if (!(r >= -AURA_TICK_LIMIT && r <= AURA_TICK_LIMIT)) { *out = 0; return 0; } /* NaN, inf, out of range */
    /* llround without a libm call, the same on every CPU: truncate (exact, |r| <= 2^53), then the fraction
       r - t is exact and decides; halves go away from zero */
    int64_t t = (int64_t)r;
    double fr = r - (double)t;
    if (fr >= 0.5) t++;
    else if (fr <= -0.5) t--;
    *out = t;
    return 1;
}
static inline int f64_ticks_exact(double d, double p10) {
    int64_t t;
    if (!f64_to_ticks(d, p10, &t)) return 0;
    double back = (double)t / p10;
    return memcmp(&back, &d, sizeof(double)) == 0; /* bit compare: rejects -0.0 */
}
static inline int f32_ticks_exact(float f, double p10) {
    int64_t t;
    if (!f64_to_ticks((double)f, p10, &t)) return 0;
    float back = (float)((double)t / p10);
    return memcmp(&back, &f, sizeof(float)) == 0;
}
static inline int f64_ticks_near(double d, double p10, uint32_t max_ulps) {
    uint64_t ud, ub;
    memcpy(&ud, &d, 8);
    if (((ud >> 52) & 0x7FFULL) == 0x7FFULL || ud == (1ULL << 63)) return 0;
    if (fabs(d) * p10 > 1e14) return 0;
    int64_t t;
    if (!f64_to_ticks(d, p10, &t)) return 0;
    if (fabs(d * p10 - (double)t) > 1e-2) return 0;
    double back = (double)t / p10;
    memcpy(&ub, &back, 8);
    if ((ud >> 63) != (ub >> 63)) return 0;
    uint64_t diff = ud >= ub ? (ud - ub) : (ub - ud);
    return diff <= (uint64_t)max_ulps;
}
static inline int f32_ticks_near(float f, double p10, uint32_t max_ulps) {
    uint32_t uf, ub;
    memcpy(&uf, &f, 4);
    if (((uf >> 23) & 0xFFu) == 0xFFu || uf == 0x80000000u) return 0;
    double d = (double)f;
    if (fabs(d) * p10 > 1e6) return 0;
    int64_t t;
    if (!f64_to_ticks(d, p10, &t)) return 0;
    if (fabs(d * p10 - (double)t) > 0.0625) return 0;
    float back = (float)((double)t / p10);
    memcpy(&ub, &back, 4);
    if ((uf >> 31) != (ub >> 31)) return 0;
    uint32_t diff = uf >= ub ? (uf - ub) : (ub - uf);
    return diff <= max_ulps;
}
/* Exact unsigned 64-bit division by 10^s (1 <= s <= 18) via 128-bit multiply + 1-step correction */
static inline uint64_t u64_div_p10(uint64_t v, int s) {
    static const uint64_t rcp[19] = {
        0ULL,
        1844674407370955161ULL, 184467440737095516ULL, 18446744073709551ULL,
        1844674407370955ULL,    184467440737095ULL,    18446744073709ULL,
        1844674407370ULL,       184467440737ULL,       18446744073ULL,
        1844674407ULL,          184467440ULL,          18446744ULL,
        1844674ULL,             184467ULL,             18446ULL,
        1844ULL,                184ULL,                18ULL
    };
    if (s <= 0) return v;
    if (s >= 19) return v / P10U[19];
    uint64_t d = P10U[s];
    uint64_t q = (uint64_t)(((unsigned __int128)v * rcp[s]) >> 64);
    return q + (v - q * d >= d);
}

/* 10^e for e in 0 .. 38 */
typedef __int128 i128;
typedef unsigned __int128 u128;
static inline u128 p10_128(int e) { return e <= 19 ? (u128)P10U[e] : (u128)P10U[19] * P10U[e - 19]; }
static inline i128 join128(int64_t lo, int64_t hi) {
    return (i128)(((u128)(uint64_t)hi << 64) | (uint64_t)lo);
}

static uint64_t gcd64(uint64_t a, uint64_t b) {
    if (!a) return b;
    if (!b) return a;
    int shift = __builtin_ctzll(a | b);
    a >>= __builtin_ctzll(a);
    do {
        b >>= __builtin_ctzll(b);
        if (a > b) { uint64_t t = a; a = b; b = t; }
        b -= a;
    } while (b);
    return a << shift;
}

/* 0 -> 0, 1 -> 1, 2..3 -> 2, 4..15 -> 3, 16..127 -> 4, anything else (negative included) -> 5, by bit length */
static inline uint8_t dt_class(int64_t dt) {
    static const uint8_t by_len[65] = {0, 1, 2, 3, 3, 4, 4, 4, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5,
                                       5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5,
                                       5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5};
    return by_len[bitlen64((uint64_t)dt)];
}

static inline uint32_t td_step(int64_t a, int64_t b, uint32_t *last) {
    uint32_t up = b > a, dn = b < a, mv = 0u - (up | dn);
    *last = ((dn << 1) & mv) | (*last & ~mv);
    return *last + (~mv & (uint32_t)(*last < 4));
}

const char *aura_strerror(int err) {
    switch (err) {
        case AURA_OK:           return "ok";
        case AURA_ERR_ARGS:     return "invalid arguments";
        case AURA_ERR_NOMEM:    return "out of memory";
        case AURA_ERR_IO:       return "I/O error";
        case AURA_ERR_CORRUPT:  return "corrupt aura data";
        case AURA_ERR_CRC:      return "CRC32 checksum mismatch";
        case AURA_ERR_VERSION:  return "unsupported Aura format version or feature: a file of another format version must be written again from its source (re-encoded) with this release";
        case AURA_ERR_SCHEMA:   return "invalid aura schema";
        case AURA_ERR_OVERFLOW: return "value out of range for the column";
        case AURA_ERR_ISA:      return "AURA_ISA names an instruction set that this CPU or build does not have "
                                       "(x86-64: scalar, avx2, avx512; arm64: scalar, neon)";
        case AURA_ERR_TYPE:     return "a batch does not fit the column types of the writer";
        case AURA_ERR_NOT_FOUND: return "no column of that name";
        case AURA_ERR_PLAN:     return "a saved plan or a stated relation does not fit the table";
        default:                return "unknown error";
    }
}

static int bw_reserve(BufW *w, int64_t extra) {
    if (w->err) return -1;
    if (w->len + extra <= w->cap) return 0;
    int64_t ncap = w->cap ? w->cap * 2 : 4096;
    while (ncap < w->len + extra) ncap *= 2;
    uint8_t *nb = (uint8_t *)realloc(w->data, (size_t)ncap);
    if (!nb) { w->err = AURA_ERR_NOMEM; return -1; }
    w->data = nb;
    w->cap = ncap;
    return 0;
}

static inline void bw_u8(BufW *w, uint8_t b) {
    if (w->len == w->cap && bw_reserve(w, 1) < 0) return;
    w->data[w->len++] = b;
}

static inline void bw_u16le(BufW *w, uint16_t v) {
    if (bw_reserve(w, 2) < 0) return;
    w->data[w->len++] = (uint8_t)v;
    w->data[w->len++] = (uint8_t)(v >> 8);
}

static inline void bw_u32le(BufW *w, uint32_t v) {
    if (bw_reserve(w, 4) < 0) return;
    w->data[w->len++] = (uint8_t)v;
    w->data[w->len++] = (uint8_t)(v >> 8);
    w->data[w->len++] = (uint8_t)(v >> 16);
    w->data[w->len++] = (uint8_t)(v >> 24);
}

static inline void bw_u64le(BufW *w, uint64_t v) {
    if (bw_reserve(w, 8) < 0) return;
    for (int i = 0; i < 8; i++) w->data[w->len++] = (uint8_t)(v >> (8 * i));
}

static inline void bw_uv(BufW *w, uint64_t v) {
    if (bw_reserve(w, 10) < 0) return;
    while (v >= 0x80) { w->data[w->len++] = (uint8_t)(v | 0x80); v >>= 7; }
    w->data[w->len++] = (uint8_t)v;
}

static inline void bw_sv(BufW *w, int64_t v) { bw_uv(w, zz(v)); }

static inline void bw_bytes(BufW *w, const void *src, int64_t n) {
    if (n <= 0) return;
    if (bw_reserve(w, n) < 0) return;
    memcpy(w->data + w->len, src, (size_t)n);
    w->len += n;
}

static inline void bw_str(BufW *w, const char *s) {
    size_t n = strlen(s);
    bw_uv(w, (uint64_t)n);
    bw_bytes(w, s, (int64_t)n);
}

static inline uint8_t br_u8(BufR *r) {
    if (r->p < r->end) return *r->p++;
    r->err = 1;
    return 0;
}

static inline uint16_t rd16le(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static inline uint32_t rd32le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline uint64_t rd64le(const uint8_t *p) {
    return (uint64_t)rd32le(p) | ((uint64_t)rd32le(p + 4) << 32);
}

static inline uint16_t br_u16le(BufR *r) {
    if (r->end - r->p < 2) { r->err = AURA_ERR_CORRUPT; return 0; }
    uint16_t v = rd16le(r->p);
    r->p += 2;
    return v;
}
static inline uint32_t br_u32le(BufR *r) {
    if (r->end - r->p < 4) { r->err = 1; return 0; }
    uint32_t v = rd32le(r->p);
    r->p += 4;
    return v;
}

static inline uint64_t br_uv(BufR *r) {
    uint64_t v = 0;
    for (int s = 0; s < 70; s += 7) {
        if (r->p >= r->end) { r->err = 1; return 0; }
        uint8_t b = *r->p++;
        v |= (uint64_t)(b & 0x7f) << s;
        if (!(b & 0x80)) return v;
    }
    r->err = 1;
    return 0;
}

static inline int64_t br_sv(BufR *r) { return unzz(br_uv(r)); }

static inline void bitw_put32(BitW *b, uint64_t v, int nb) {
    b->acc |= v << b->n;
    b->n += nb;
    if (b->n >= 32) {
        bw_u32le(b->w, (uint32_t)b->acc);
        b->acc >>= 32;
        b->n -= 32;
    }
}

static inline void bitw_put(BitW *b, uint64_t v, int nb) {
    if (nb <= 0) return;
    if (nb > 32) {
        bitw_put32(b, v & 0xffffffffULL, 32);
        v >>= 32;
        nb -= 32;
    }
    if (nb) bitw_put32(b, v & ((1ULL << nb) - 1), nb);
}

static inline void bitw_flush(BitW *b) {
    while (b->n > 0) {
        bw_u8(b->w, (uint8_t)b->acc);
        b->acc >>= 8;
        b->n -= 8;
    }
    b->n = 0;
    b->acc = 0;
}

static inline uint64_t rb_bits(const uint8_t *rb, int64_t bit_pos, int nb) {
    if (nb <= 0) return 0;
    uint64_t w8;
    memcpy(&w8, rb + (bit_pos >> 3), 8);
    int sh = (int)(bit_pos & 7);
    if (__builtin_expect(nb <= 56, 1)) {
        return (w8 >> sh) & ((1ULL << nb) - 1);
    }
    uint64_t lo = (w8 >> sh) & 0xffffffffULL, w2;
    int64_t p2 = bit_pos + 32;
    memcpy(&w2, rb + (p2 >> 3), 8);
    int nb2 = nb - 32;
    uint64_t hi = (nb2 == 32) ? (w2 >> (p2 & 7)) & 0xffffffffULL : ((w2 >> (p2 & 7)) & ((1ULL << nb2) - 1));
    return lo | (hi << 32);
}

static inline uint64_t hmix64(uint64_t x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return x;
}

static int hht_reserve(HistHT *h, int64_t n) {
    uint64_t cap = 32;
    while (cap < (uint64_t)n * 2 + 4) cap <<= 1;
    if (h->cap < cap) {
        free(h->t);
        h->t = (HistEnt *)calloc((size_t)cap, sizeof(HistEnt));
        if (!h->t) { h->cap = 0; return -1; }
        h->cap = cap;
    }
    if (h->slotcap < n + 2) {
        free(h->slots);
        h->slots = (uint32_t *)malloc(sizeof(uint32_t) * (size_t)(n + 2));
        if (!h->slots) { h->slotcap = 0; return -1; }
        h->slotcap = n + 2;
    }
    h->mask = h->cap - 1;
    h->nslots = 0;
    return 0;
}

static inline void hht_clear(HistHT *h) {
    for (int64_t i = 0; i < h->nslots; i++) {
        HistEnt *e = &h->t[h->slots[i]];
        e->cnt = 0;
        e->key = 0;
        e->sym = 0;
    }
    h->nslots = 0;
}

static void hht_free(HistHT *h) {
    free(h->t);
    free(h->slots);
    memset(h, 0, sizeof(*h));
}

static inline HistEnt *hht_insert(HistHT *h, uint64_t k) {
    uint64_t i = hmix64(k) & h->mask;
    for (;;) {
        HistEnt *e = &h->t[i];
        if (e->cnt == 0) {
            e->key = k;
            h->slots[h->nslots++] = (uint32_t)i;
            return e;
        }
        if (e->key == k) return e;
        i = (i + 1) & h->mask;
    }
}

static inline HistEnt *hht_find(HistHT *h, uint64_t k) {
    uint64_t i = hmix64(k) & h->mask;
    for (;;) {
        HistEnt *e = &h->t[i];
        if (e->cnt == 0 || e->key == k) return e;
        i = (i + 1) & h->mask;
    }
}

/* The threads an automatic count stands for on this thread: aura_set_threads' number, else the CPUs this process is
   allowed to run on (respects Linux affinity masks / container limits / Win32 groups) */
static _Thread_local int32_t g_auto_threads;
int32_t aura_set_threads(int32_t n) {
    const int32_t was = g_auto_threads;
    g_auto_threads = n > 0 ? n : 0;
    return was;
}
/* The text a writer or a spilled reader made on this thread holds in memory (aura_set_text_memory) */
#define TEXT_MEMORY (INT64_C(256) << 20)
static _Thread_local int64_t g_text_memory;
int64_t aura_set_text_memory(int64_t bytes) {
    const int64_t was = g_text_memory;
    g_text_memory = bytes <= 0 ? 0 : bytes < 4096 ? 4096 : bytes;
    return was;
}
static int64_t text_memory(void) { return g_text_memory ? g_text_memory : TEXT_MEMORY; }

static int32_t aura_cpu_count(void) {
    return g_auto_threads ? g_auto_threads : aura_os_cpu_count();
}
