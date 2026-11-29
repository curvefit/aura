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
