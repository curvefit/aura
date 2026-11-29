/* The one order-book replay every competitor in bench/competitors.py shares, plus cycle counters.
 *
 * Plain on purpose: two flat arrays of resting quantity (bids, asks) indexed by price tick over the price
 * range of the file, the index of the best level of each side, nothing else. A level update sets the
 * quantity; quantity 0 removes the level and, if it was the best, walks to the next resting one. After every
 * message the best bid and ask (price index and quantity) are written, or the best K levels per side.
 * A user of Parquet or DBN could write a faster or a slower replay than this; this one is the same for
 * every format, so the differences between formats are the decode and the front end, not the book.
 *
 * Front ends (what is different per format):
 *   replay_flat   columns: time, side (0 bid / 1 ask), snapshot flag, price, quantity, one row per level update
 *   replay_wide   one row per snapshot message, K bid and K ask level columns (price, quantity)
 *   replay_mbo    DBN order-by-order records (56 bytes), one per level update, F_LAST ends a message
 *
 * Message rules are those of python/tests/book_naive.py: a flat row starts a message when the time changes,
 * the side goes from ask back to bid, or the snapshot flag changes; a snapshot message that does not
 * continue a run of snapshot rows with the same time clears the book first. Every wide row is a clearing
 * snapshot.
 *
 * Output: four arrays (bid price index, bid quantity, ask price index, ask quantity) of `chunk` x K values,
 * written round robin: message m goes to slot m % chunk, so a small chunk stays in cache (the replay of a
 * competitor does not pay for materialising a whole day) and chunk >= messages keeps everything (the
 * verification). A missing level has price index INT64_MIN and quantity 0.
 *
 * Build: gcc -O2 -march=native -shared -fPIC -o libbenchreplay.so bench/replay.c
 */
#define _GNU_SOURCE
#include <linux/perf_event.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>

typedef int64_t i64;
#define MISSING INT64_MIN

typedef struct {
    i64 span;              /* number of price ticks of the file's range */
    double pmin_f, inv_tick_f; /* float prices: index = (p - pmin) * inv_tick, rounded */
    i64 pmin_i;            /* integer prices: same with integers (DBN: 1e-9 units) */
    double inv_tick_i;
    double qmul;           /* float quantity -> integer units */
    i64 K;                 /* levels per side to write after each message (1 = best only) */
    i64 chunk;             /* output slots */
    i64 limit;             /* stop after this many messages (0 = run to the end) */
    i64 *out[4];           /* bid px, bid qty, ask px, ask qty: chunk * K each */
} Cfg;

typedef struct {
    const Cfg *c;
    i64 *q[2];
    i64 best[2];
    i64 pos, msgs, updates;
} Book;

static inline i64 idx_f(const Cfg *c, double p) { return (i64)((p - c->pmin_f) * c->inv_tick_f + 0.5); }
static inline i64 idx_i(const Cfg *c, i64 p) { return (i64)((double)(p - c->pmin_i) * c->inv_tick_i + 0.5); }

static int book_init(Book *b, const Cfg *c) {
    memset(b, 0, sizeof *b);
    b->c = c;
    b->q[0] = calloc((size_t)c->span, 8);
    b->q[1] = calloc((size_t)c->span, 8);
    if (!b->q[0] || !b->q[1]) return -1;
    b->best[0] = -1;
    b->best[1] = c->span;
    return 0;
}

static void book_free(Book *b) {
    free(b->q[0]);
    free(b->q[1]);
}

static void book_clear(Book *b) {
    memset(b->q[0], 0, (size_t)b->c->span * 8);
    memset(b->q[1], 0, (size_t)b->c->span * 8);
    b->best[0] = -1;
    b->best[1] = b->c->span;
}

static inline void apply(Book *b, int side, i64 ix, i64 qty) {
    i64 *q = b->q[side];
    q[ix] = qty;
    b->updates++;
    if (side == 0) {
        if (qty > 0) {
            if (ix > b->best[0]) b->best[0] = ix;
        } else if (ix == b->best[0]) {
            i64 j = ix;
            while (j >= 0 && !q[j]) j--;
            b->best[0] = j;
        }
    } else {
        if (qty > 0) {
            if (ix < b->best[1]) b->best[1] = ix;
        } else if (ix == b->best[1]) {
            i64 j = ix, n = b->c->span;
            while (j < n && !q[j]) j++;
            b->best[1] = j;
        }
    }
}

/* returns 1 when the message limit is reached */
static inline int emit(Book *b) {
    const Cfg *c = b->c;
    i64 K = c->K, o = b->pos * K;
    for (int s = 0; s < 2; s++) {
        i64 *px = c->out[2 * s] + o, *qy = c->out[2 * s + 1] + o, *q = b->q[s];
        i64 k = 0, j = b->best[s];
        if (s == 0) {
            for (; j >= 0 && k < K; j--)
                if (q[j]) { px[k] = j; qy[k] = q[j]; k++; }
        } else {
            for (; j < c->span && k < K; j++)
                if (q[j]) { px[k] = j; qy[k] = q[j]; k++; }
        }
        for (; k < K; k++) { px[k] = MISSING; qy[k] = 0; }
    }
    if (++b->pos == c->chunk) b->pos = 0;
    b->msgs++;
    return c->limit && b->msgs >= c->limit;
}

/* stats: messages, level updates applied */
int replay_flat(const Cfg *c, i64 n, const i64 *ts, const uint8_t *side, const uint8_t *snap, int price_is_f64,
                const void *price, int qty_is_f64, const void *qty, i64 *stats) {
    Book b;
    if (book_init(&b, c)) return -1;
    for (i64 i = 0; i < n; i++) {
        int start = i == 0 || ts[i] != ts[i - 1] || (side[i - 1] == 1 && side[i] == 0) ||
                    (snap && snap[i] != snap[i - 1]);
        if (start) {
            if (i && emit(&b)) goto done;
            int run = i > 0 && snap && snap[i - 1] && ts[i] == ts[i - 1];
            if (snap && snap[i] && !run) book_clear(&b);
        }
        i64 ix = price_is_f64 ? idx_f(c, ((const double *)price)[i]) : idx_i(c, ((const i64 *)price)[i]);
        i64 qv = qty_is_f64 ? (i64)(((const double *)qty)[i] * c->qmul + 0.5) : ((const i64 *)qty)[i];
        apply(&b, side[i], ix, qv);
    }
    if (n) emit(&b);
done:
    stats[0] = b.msgs;
    stats[1] = b.updates;
    book_free(&b);
    return 0;
}

/* bpx, bq, apx, aq: K column pointers each; a NaN price is an absent level */
int replay_wide(const Cfg *c, i64 n, i64 K, const double *const *bpx, const double *const *bq,
                const double *const *apx, const double *const *aq, i64 *stats) {
    Book b;
    if (book_init(&b, c)) return -1;
    i64 *prev[2] = {malloc((size_t)K * 8), malloc((size_t)K * 8)};
    i64 np[2] = {0, 0};
    for (i64 i = 0; i < n; i++) {
        for (int s = 0; s < 2; s++) { /* clearing snapshot: remove what the last one listed, then apply */
            for (i64 k = 0; k < np[s]; k++) b.q[s][prev[s][k]] = 0;
            np[s] = 0;
        }
        b.best[0] = -1;
        b.best[1] = c->span;
        for (i64 k = 0; k < K; k++) {
            double p = bpx[k][i];
            if (p == p) {
                i64 ix = idx_f(c, p), qv = (i64)(bq[k][i] * c->qmul + 0.5);
                apply(&b, 0, ix, qv);
                if (qv) prev[0][np[0]++] = ix;
            }
        }
        for (i64 k = 0; k < K; k++) {
            double p = apx[k][i];
            if (p == p) {
                i64 ix = idx_f(c, p), qv = (i64)(aq[k][i] * c->qmul + 0.5);
                apply(&b, 1, ix, qv);
                if (qv) prev[1][np[1]++] = ix;
            }
        }
        if (emit(&b)) break;
    }
    stats[0] = b.msgs;
    stats[1] = b.updates;
    free(prev[0]);
    free(prev[1]);
    book_free(&b);
    return 0;
}

/* DBN order-by-order records, 56 bytes: price i64 @24, size u32 @32, flags u8 @36, action @38, side @39.
 * action 'R' clears the book; every other record sets the level (side 'B' or 'A') to `size`. F_LAST (0x80)
 * ends a message. */
int replay_mbo(const Cfg *c, const uint8_t *rec, i64 n, i64 *stats) {
    Book b;
    if (book_init(&b, c)) return -1;
    for (i64 i = 0; i < n; i++) {
        const uint8_t *r = rec + i * 56;
        if (r[38] == 'R') {
            book_clear(&b);
        } else {
            i64 p;
            uint32_t sz;
            memcpy(&p, r + 24, 8);
            memcpy(&sz, r + 32, 4);
            apply(&b, r[39] == 'A', idx_i(c, p), (i64)sz);
        }
        if ((r[36] & 0x80) && emit(&b)) break;
    }
    stats[0] = b.msgs;
    stats[1] = b.updates;
    book_free(&b);
    return 0;
}

/* ------------------------------------------------------------------------------------------------
 * Optimised DBN loop (best bid and ask only, K = 1). The same records and messages as replay_mbo, written
 * the way a DBN user who wants speed would write the loop:
 *   - the price is turned into a slot by an exact division done as one multiply (the prices are exact
 *     multiples of the tick: shift out the tick's power of two, multiply by the inverse of the odd part);
 *   - bids are stored mirrored (slot span-1-k) in their own half of one array, so both sides use the same
 *     "lower slot is better" code and there is no branch on the side;
 *   - one rare branch: a record that beats the best level of its side or empties it, or a clear record;
 *   - eight records at a time are checked against the best levels at the start of the batch with AVX2;
 *     when none of the eight beats or empties a best, the eight stores are all there is to do, and the
 *     best bid and ask are written for every message that ends inside the batch (written for every record,
 *     the slot advances only at a message end, so there is no branch on F_LAST either).
 * The span must be below 32,768 ticks (slots are 15 bits). */
#include <immintrin.h>
#define FSPAN 32768

static inline uint32_t fx_slot(const uint8_t *r, i64 pmin, int sh, uint64_t inv, uint32_t span, uint32_t isa) {
    i64 p;
    memcpy(&p, r + 24, 8);
    uint32_t k = (uint32_t)(((uint64_t)(p - pmin) >> sh) * inv);
    uint32_t ms = 0u - isa;
    return ((k & ms) | ((span - 1 - k) & ~ms)) | (isa << 15);
}

int replay_mbo_fast(const Cfg *c, const uint8_t *rec, i64 n, i64 *stats) {
    if (c->K != 1 || c->span >= FSPAN) return -2;
    const uint32_t span = (uint32_t)c->span;
    uint32_t *book = calloc(2 * FSPAN, 4); /* slot span of each half stays 0: an empty side reads quantity 0 */
    if (!book) return -1;
    i64 tick = llround(1.0 / c->inv_tick_i);
    int sh = __builtin_ctzll((unsigned long long)tick);
    uint64_t odd = (uint64_t)tick >> sh, inv = odd;
    for (int i = 0; i < 6; i++) inv *= 2 - odd * inv;
    const i64 pmin = c->pmin_i;
    uint32_t best[2] = {span, span};
    i64 pos = 0, msgs = 0, clears = 0;
    i64 *o0 = c->out[0], *o1 = c->out[1], *o2 = c->out[2], *o3 = c->out[3];
    const __m256i lo15 = _mm256_set1_epi32(0x7FFF), zero = _mm256_setzero_si256();
#define FX_EMIT(LAST)                                                                                        \
    do {                                                                                                     \
        uint32_t b0 = best[0], b1 = best[1];                                                                 \
        o0[pos] = b0 < span ? (i64)(span - 1 - b0) : MISSING;                                                \
        o1[pos] = book[b0];                                                                                  \
        o2[pos] = b1 < span ? (i64)b1 : MISSING;                                                             \
        o3[pos] = book[FSPAN + b1];                                                                          \
        pos += (LAST);                                                                                       \
        msgs += (LAST);                                                                                      \
        if (pos == c->chunk) pos = 0;                                                                        \
    } while (0)
#define FX_ONE(R, X, V)                                                                                      \
    do {                                                                                                     \
        if ((R)[38] == 'R') {                                                                                \
            memset(book, 0, 2 * FSPAN * 4);                                                                  \
            best[0] = best[1] = span;                                                                        \
            clears++;                                                                                        \
        } else {                                                                                             \
            uint32_t x_ = (X), v_ = (V), s_ = x_ >> 15, k_ = x_ & 0x7FFF, cur_ = best[s_];                   \
            book[x_] = v_;                                                                                   \
            if ((k_ < cur_ && v_) || (k_ == cur_ && !v_)) {                                                  \
                uint32_t nb_ = k_;                                                                           \
                if (!v_) {                                                                                   \
                    const uint32_t *zs_ = book + (s_ << 15);                                                 \
                    nb_ = k_ + 1;                                                                            \
                    while (nb_ < span && !zs_[nb_]) nb_++;                                                   \
                }                                                                                            \
                best[s_] = nb_;                                                                              \
            }                                                                                                \
        }                                                                                                    \
        FX_EMIT((R)[36] >> 7);                                                                               \
    } while (0)
    i64 i = 0;
    for (; i + 8 <= n; i += 8) {
        uint32_t xs[8], vs[8], clr = 0, last[8];
        for (int j = 0; j < 8; j++) {
            const uint8_t *r = rec + (i + j) * 56;
            xs[j] = fx_slot(r, pmin, sh, inv, span, (uint32_t)(r[39] == 'A'));
            memcpy(&vs[j], r + 32, 4);
            clr |= (uint32_t)(r[38] == 'R');
            last[j] = (uint32_t)(r[36] >> 7);
        }
        __m256i x = _mm256_loadu_si256((const __m256i *)xs), v = _mm256_loadu_si256((const __m256i *)vs);
        __m256i k = _mm256_and_si256(x, lo15);
        __m256i sm = _mm256_srai_epi32(_mm256_slli_epi32(x, 16), 31);
        __m256i cur = _mm256_blendv_epi8(_mm256_set1_epi32((int)best[0]), _mm256_set1_epi32((int)best[1]), sm);
        __m256i vz = _mm256_cmpeq_epi32(v, zero);
        __m256i hit = _mm256_or_si256(_mm256_andnot_si256(vz, _mm256_cmpgt_epi32(cur, k)),
                                      _mm256_and_si256(vz, _mm256_cmpeq_epi32(cur, k)));
        if (__builtin_expect(_mm256_testz_si256(hit, hit) && !clr, 1)) {
            for (int j = 0; j < 8; j++) {
                book[xs[j]] = vs[j];
                FX_EMIT(last[j]);
            }
        } else {
            for (int j = 0; j < 8; j++) FX_ONE(rec + (i + j) * 56, xs[j], vs[j]);
        }
        if (c->limit && msgs >= c->limit) goto fx_done;
    }
    for (; i < n; i++) {
        const uint8_t *r = rec + i * 56;
        uint32_t x = fx_slot(r, pmin, sh, inv, span, (uint32_t)(r[39] == 'A')), v;
        memcpy(&v, r + 32, 4);
        FX_ONE(r, x, v);
        if (c->limit && msgs >= c->limit) break;
    }
fx_done:
    stats[0] = msgs;
    stats[1] = i < n ? i + 8 - clears : n - clears; /* records applied (a stop at the limit may be up to 7 past it) */
    free(book);
    return 0;
}

/* ------------------------------------------------------------------------------------------------
 * Counters: user-space cycles, instructions, branch misses of the calling thread. */
static int fd[3] = {-1, -1, -1};

static int counter(uint32_t type, uint64_t config) {
    struct perf_event_attr a;
    memset(&a, 0, sizeof a);
    a.type = type;
    a.size = sizeof a;
    a.config = config;
    a.disabled = 1;
    a.inherit = 1; /* threads the library starts later (Arrow, Aura) are counted too */
    a.exclude_kernel = 1;
    a.exclude_hv = 1;
    return (int)syscall(SYS_perf_event_open, &a, 0, -1, -1, 0);
}

int bu_perf_open(void) {
    fd[0] = counter(PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES);
    fd[1] = counter(PERF_TYPE_HARDWARE, PERF_COUNT_HW_INSTRUCTIONS);
    fd[2] = counter(PERF_TYPE_HARDWARE, PERF_COUNT_HW_BRANCH_MISSES);
    return (fd[0] < 0 || fd[1] < 0 || fd[2] < 0) ? -1 : 0;
}

void bu_perf_start(void) {
    for (int i = 0; i < 3; i++) {
        ioctl(fd[i], PERF_EVENT_IOC_RESET, 0);
        ioctl(fd[i], PERF_EVENT_IOC_ENABLE, 0);
    }
}

void bu_perf_stop(uint64_t *out) {
    for (int i = 0; i < 3; i++) ioctl(fd[i], PERF_EVENT_IOC_DISABLE, 0);
    for (int i = 0; i < 3; i++)
        if (read(fd[i], out + i, 8) != 8) out[i] = 0;
}
