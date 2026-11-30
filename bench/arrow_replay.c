/* The order book as Arrow arrays (what a Parquet read gives), replayed by C loops over the Arrow buffers.
 *
 * Arrow is a general table layout, and these loops show what it takes to use that layout for one job: apply every
 * update and have the best bid and ask level and size after each. bench/arrow_replay.py dumps the buffers of the
 * columns pyarrow decoded (timestamp, side, snapshot flag, price, size) into a folder in RAM; this program maps them
 * and replays. No Python runs in a timed loop. Three variants, each its own line:
 *
 *   a_direct       straight from the Arrow columns. Per update the price becomes a book position by a subtraction and a
 *                  multiply by the inverse tick; the side comes from the side column without a branch; the book is
 *                  two halves of one array of doubles (bids mirrored, so "lower is better" on both sides). Tick and
 *                  base come from a first pass over the price column that is timed and reported on its own line.
 *   b_positions    Arrow's best case: the positions are computed once up front into a new int32 array (side and the
 *                  "this row starts a snapshot" flag in the same word), a pass timed and reported on its own line with
 *                  its bytes. The replay loop then reads position and size only, in batches of 8 (when none of the
 *                  8 beats or empties a best, the 8 stores are all there is to do), the shape of the optimised DBN loop.
 *   c_hash         a hash map keyed by price (what a user who does not know the tick would write): open addressing
 *                  with backward-shift deletion, a dense array of the resting levels per side, a scan of that array
 *                  when a best level empties.
 *
 * Message rules are those of bench/replay.c replay_flat (a snapshot message that does not continue a run of snapshot
 * rows with the same time clears the book first). Answers: after every update row the best bid and ask price and size
 * are written into a 4,096 row ring (4 doubles per row), as the batched Aura call and the DBN loops write theirs.
 * In the check run (not timed) every variant's answers are hashed on the grid (price number, size number): the three
 * must agree. A column type that cannot be replayed this way (decimal prices) is converted to int64 ticks by the
 * separately timed pass; the files of the set have float64 prices and sizes.
 */
#define _GNU_SOURCE
#include <linux/perf_event.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <immintrin.h>

typedef int64_t i64;
#define RING 4096

static int pfd[3] = {-1, -1, -1};
static int pe(uint32_t cfg, int grp) {
    struct perf_event_attr a;
    memset(&a, 0, sizeof a);
    a.type = PERF_TYPE_HARDWARE; a.size = sizeof a; a.config = cfg; a.disabled = grp < 0;
    a.exclude_kernel = 1; a.exclude_hv = 1; a.read_format = PERF_FORMAT_GROUP;
    return (int)syscall(SYS_perf_event_open, &a, 0, -1, grp, 0);
}
static int pc_open(void) {
    pfd[0] = pe(PERF_COUNT_HW_CPU_CYCLES, -1);
    if (pfd[0] < 0) return -1;
    pfd[1] = pe(PERF_COUNT_HW_INSTRUCTIONS, pfd[0]);
    pfd[2] = pe(PERF_COUNT_HW_BRANCH_MISSES, pfd[0]);
    return pfd[1] < 0 || pfd[2] < 0 ? -1 : 0;
}
static void pc_start(void) { ioctl(pfd[0], PERF_EVENT_IOC_RESET, PERF_IOC_FLAG_GROUP); ioctl(pfd[0], PERF_EVENT_IOC_ENABLE, PERF_IOC_FLAG_GROUP); }
static void pc_stop(uint64_t out[3]) {
    ioctl(pfd[0], PERF_EVENT_IOC_DISABLE, PERF_IOC_FLAG_GROUP);
    uint64_t b[4] = {0};
    out[0] = out[1] = out[2] = 0;
    if (read(pfd[0], b, sizeof b) > 0) for (uint64_t i = 0; i < b[0] && i < 3; i++) out[i] = b[1 + i];
}
static int cmp_u64(const void *a, const void *b) { uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return x < y ? -1 : x > y; }
static void *xal(size_t n) {
    void *p = aligned_alloc(64, (n + 127) / 64 * 64);
    if (!p) { fprintf(stderr, "out of memory (%zu)\n", n); exit(2); }
    memset(p, 0, (n + 127) / 64 * 64);
    return p;
}
static void *slurp(const char *dir, const char *name, size_t *len) {
    char path[1024];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    void *m = xal((size_t)sz + 64);
    if (fread(m, 1, (size_t)sz, fp) != (size_t)sz) exit(2);
    fclose(fp);
    if (len) *len = (size_t)sz;
    return m;
}

/* ---- the Arrow columns (buffers as pyarrow gave them) ------------------------------------------------------------- */
static i64 N;
static const i64 *TS;           /* timestamp, int64 */
static const double *PX, *QT;   /* price, size: float64 */
static const uint8_t *SIDE;     /* bool bitmap (side_kind 0: 1 = bid) or string data (side_kind 1) */
static const int32_t *SOFF;     /* string offsets */
static const uint8_t *SNAP;     /* bool bitmap or NULL */
static int side_kind;           /* 0: bool "is bid", 1: string, first byte 'a' = ask */
static i64 DISTINCT;

static inline int side_ask(i64 i) {
    if (side_kind == 0) return !((SIDE[i >> 3] >> (i & 7)) & 1);
    return SIDE[SOFF[i]] == 'a';
}
static inline int snap_at(i64 i) { return SNAP ? (SNAP[i >> 3] >> (i & 7)) & 1 : 0; }

/* the grid (found by pass 1) */
static double pmin_f, inv_f, tick_f, pmul_d, qmul_d;
static i64 SPAN;

static double ring[RING][4]; /* bid price, bid size, ask price, ask size */
static uint64_t chk_acc;
static int chk_on;
static inline uint64_t mix(double bp, double bq, double ap, double aq) {
    return (uint64_t)llround(bp * pmul_d) * 7u + (uint64_t)llround(bq * qmul_d) * 13u + (uint64_t)llround(ap * pmul_d) * 17u + (uint64_t)llround(aq * qmul_d) * 19u;
}
static inline void chk_ring(int n) {
    if (chk_on) for (int k = 0; k < n; k++) chk_acc = chk_acc * 31u + mix(ring[k][0], ring[k][1], ring[k][2], ring[k][3]);
}

/* ---- pass 1: the grid: decimal scale of the prices and sizes, the lowest price and the tick ----------------------------- */
static uint64_t pass_grid(void) {
    int pk = 0, qk = 0;
    static const double P10[10] = {1, 10, 100, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9};
    double lo = INFINITY;
    for (i64 i = 0; i < N; i++) {
        double p = PX[i], q = QT[i];
        while (pk < 9 && nearbyint(p * P10[pk]) / P10[pk] != p) pk++;
        while (qk < 9 && nearbyint(q * P10[qk]) / P10[qk] != q) qk++;
        if (p < lo) lo = p;
    }
    const double pm = P10[pk];
    const i64 n0 = llround(lo * pm);
    i64 g = 0;
    for (i64 i = 0; i < N; i++) {
        i64 a = g, b = llround(PX[i] * pm) - n0;
        while (b) { i64 t = a % b; a = b; b = t; }
        g = a;
    }
    if (g == 0) g = 1;
    i64 hi = n0;
    for (i64 i = 0; i < N; i++) { i64 v = llround(PX[i] * pm); if (v > hi) hi = v; }
    pmul_d = pm; qmul_d = P10[qk];
    pmin_f = (double)n0 / pm;
    inv_f = pm / (double)g;
    tick_f = (double)g / pm;
    SPAN = (hi - n0) / g + 1;
    return (uint64_t)SPAN;
}
static inline i64 ix_of(double p) { return (i64)((p - pmin_f) * inv_f + 0.5); }
static inline double price_of(i64 ix) { return pmin_f + (double)ix * tick_f; }

/* ---- variant a: straight from the columns ------------------------------------------------------------------------------ */
static uint64_t run_a(void) {
    const i64 span = SPAN;
    double *book = xal(2 * (size_t)span * 8);       /* half 0: bids at slot span-1-ix, half 1: asks at ix */
    i64 best[2] = {span, span};                     /* best slot of each half (lower is better), span = empty */
    uint64_t acc = 0;
    chk_acc = 0;
    for (i64 base = 0; base < N; base += RING) {
        const i64 end = base + RING < N ? base + RING : N;
        for (i64 i = base; i < end; i++) {
            int start = i == 0 || TS[i] != TS[i - 1] || (SNAP && snap_at(i) != snap_at(i - 1));
            if (!start && i > 0) start = side_ask(i - 1) && !side_ask(i);
            if (start && SNAP && snap_at(i) && !(i > 0 && snap_at(i - 1) && TS[i] == TS[i - 1])) {
                memset(book, 0, 2 * (size_t)span * 8);
                best[0] = best[1] = span;
            }
            const int s = side_ask(i);                                   /* no branch: a bit or a byte compare */
            const i64 ix = ix_of(PX[i]);
            const i64 k = s ? ix : span - 1 - ix;                        /* the slot inside the side's half */
            const double q = QT[i];
            book[s * span + k] = q;
            const i64 cur = best[s];
            if ((k < cur && q != 0.0) || (k == cur && q == 0.0)) {
                i64 nb = k;
                if (q == 0.0) { const double *h = book + s * span; nb = k + 1; while (nb < span && h[nb] == 0.0) nb++; }
                best[s] = nb;
            }
            const i64 b0 = best[0], b1 = best[1];
            double *o = ring[i - base];
            o[0] = b0 < span ? price_of(span - 1 - b0) : 0.0; o[1] = b0 < span ? book[b0] : 0.0;
            o[2] = b1 < span ? price_of(b1) : 0.0;            o[3] = b1 < span ? book[span + b1] : 0.0;
        }
        acc += (uint64_t)ring[0][1];
        chk_ring((int)(end - base));
    }
    free(book);
    return acc;
}

/* ---- variant b: positions computed once, then batches of 8 ------------------------------------------------------------------ */
static int32_t *XPOS; /* slot + side * span, bit 30: the row starts a snapshot that clears the book */
#define CLR (1 << 30)
static uint64_t pass_positions(void) {
    const i64 span = SPAN;
    for (i64 i = 0; i < N; i++) {
        int start = i == 0 || TS[i] != TS[i - 1] || (SNAP && snap_at(i) != snap_at(i - 1));
        if (!start && i > 0) start = side_ask(i - 1) && !side_ask(i);
        const int clr = start && SNAP && snap_at(i) && !(i > 0 && snap_at(i - 1) && TS[i] == TS[i - 1]);
        const int s = side_ask(i);
        const i64 ix = ix_of(PX[i]);
        XPOS[i] = (int32_t)((s ? ix : span - 1 - ix) + s * span) | (clr ? CLR : 0);
    }
    return (uint64_t)N;
}
static uint64_t run_b(void) {
    const i64 span = SPAN;
    double *book = xal(2 * (size_t)span * 8);
    i64 best[2] = {span, span};
    uint64_t acc = 0;
    chk_acc = 0;
#define B_ONE(I)                                                                                                    \
    do {                                                                                                            \
        int32_t x_ = XPOS[I];                                                                                       \
        if (x_ & CLR) { memset(book, 0, 2 * (size_t)span * 8); best[0] = best[1] = span; x_ &= ~CLR; }              \
        const int s_ = x_ >= span;                                                                                  \
        const i64 k_ = x_ - s_ * span, cur_ = best[s_];                                                             \
        const double q_ = QT[I];                                                                                    \
        book[x_] = q_;                                                                                              \
        if ((k_ < cur_ && q_ != 0.0) || (k_ == cur_ && q_ == 0.0)) {                                                \
            i64 nb_ = k_;                                                                                           \
            if (q_ == 0.0) { const double *h_ = book + s_ * span; nb_ = k_ + 1; while (nb_ < span && h_[nb_] == 0.0) nb_++; } \
            best[s_] = nb_;                                                                                         \
        }                                                                                                           \
    } while (0)
#define B_OUT(O)                                                                                                    \
    do {                                                                                                            \
        const i64 b0_ = best[0], b1_ = best[1];                                                                     \
        (O)[0] = b0_ < span ? price_of(span - 1 - b0_) : 0.0; (O)[1] = b0_ < span ? book[b0_] : 0.0;                \
        (O)[2] = b1_ < span ? price_of(b1_) : 0.0;            (O)[3] = b1_ < span ? book[span + b1_] : 0.0;         \
    } while (0)
    for (i64 base = 0; base < N; base += RING) {
        const i64 end = base + RING < N ? base + RING : N;
        i64 i = base;
        for (; i + 8 <= end; i += 8) {
            int hit = 0;
            for (int j = 0; j < 8; j++) { /* any row that clears, beats the best of its side or empties it, against the best at the start */
                const int32_t x = XPOS[i + j];
                const int s = (x & ~CLR) >= span;
                const i64 k = (x & ~CLR) - s * span;
                const int z = QT[i + j] == 0.0;
                hit |= (x & CLR) | (z ? k == best[s] : k < best[s]);
            }
            if (__builtin_expect(!hit, 1)) {
                for (int j = 0; j < 8; j++) {
                    const int32_t x = XPOS[i + j];
                    book[x] = QT[i + j];
                    B_OUT(ring[i + j - base]);
                }
            } else {
                for (int j = 0; j < 8; j++) { B_ONE(i + j); B_OUT(ring[i + j - base]); }
            }
        }
        for (; i < end; i++) { B_ONE(i); B_OUT(ring[i - base]); }
        acc += (uint64_t)ring[0][1];
        chk_ring((int)(end - base));
    }
    free(book);
    return acc;
}

/* ---- variant c: hash map keyed by price -------------------------------------------------------------------------------------- */
typedef struct { uint64_t *key; i64 *pos; /* hash slot -> index in the dense arrays + 1 (0: empty) */
                 double *lp, *lq; i64 n, mask; } Side;
static inline uint64_t hbits(double p) { uint64_t u; memcpy(&u, &p, 8); return u * 0x9E3779B97F4A7C15ull; }
static void side_new(Side *s, i64 cap) {
    s->mask = cap - 1;
    s->key = xal(8 * (size_t)cap); s->pos = xal(8 * (size_t)cap);
    s->lp = xal(8 * (size_t)cap); s->lq = xal(8 * (size_t)cap);
    s->n = 0;
}
static void side_free(Side *s) { free(s->key); free(s->pos); free(s->lp); free(s->lq); }
static inline i64 side_find(const Side *s, double p) {
    uint64_t h = hbits(p) >> 20;
    uint64_t pb; memcpy(&pb, &p, 8);
    for (i64 j = (i64)(h & (uint64_t)s->mask);; j = (j + 1) & s->mask) {
        if (!s->pos[j]) return -1 - j;      /* empty: not found, insert here */
        if (s->key[j] == pb) return j;
    }
}
static inline void side_set(Side *s, double p, double q, int bid, double *bestp, double *bestq) {
    i64 j = side_find(s, p);
    if (q != 0.0) {
        if (j < 0) {
            j = -1 - j;
            uint64_t pb; memcpy(&pb, &p, 8);
            s->key[j] = pb; s->pos[j] = s->n + 1;
            s->lp[s->n] = p; s->lq[s->n] = q; s->n++;
        } else {
            s->lq[s->pos[j] - 1] = q;
        }
        if (*bestq == 0.0 || (bid ? p > *bestp : p < *bestp)) { *bestp = p; *bestq = q; }
        else if (p == *bestp) *bestq = q;
        return;
    }
    if (j < 0) return; /* removing a level that is not there */
    const i64 at = s->pos[j] - 1, last = s->n - 1;
    if (at != last) { /* the last dense entry moves into the hole; its hash slot points to the new place */
        i64 jl = side_find(s, s->lp[last]);
        s->lp[at] = s->lp[last]; s->lq[at] = s->lq[last];
        s->pos[jl] = at + 1;
    }
    s->n--;
    { /* backward-shift deletion in the hash table */
        i64 hole = j;
        for (i64 k = (j + 1) & s->mask; s->pos[k]; k = (k + 1) & s->mask) {
            const i64 home = (i64)((hbits(*(const double *)&s->key[k]) >> 20) & (uint64_t)s->mask);
            if (((k - home) & s->mask) >= ((k - hole) & s->mask)) {
                s->key[hole] = s->key[k]; s->pos[hole] = s->pos[k];
                hole = k;
            }
        }
        s->pos[hole] = 0; s->key[hole] = 0;
    }
    if (p == *bestp) { /* the best level emptied: scan the dense array of resting levels */
        double bp = 0, bq = 0;
        for (i64 k = 0; k < s->n; k++)
            if (bq == 0.0 || (bid ? s->lp[k] > bp : s->lp[k] < bp)) { bp = s->lp[k]; bq = s->lq[k]; }
        *bestp = bp; *bestq = bq;
    }
}
static uint64_t run_c(void) {
    i64 cap = 1;
    while (cap < 4 * DISTINCT + 16) cap <<= 1;
    Side sd[2];
    side_new(&sd[0], cap); side_new(&sd[1], cap);
    double bp[2] = {0, 0}, bq[2] = {0, 0};
    uint64_t acc = 0;
    chk_acc = 0;
    for (i64 base = 0; base < N; base += RING) {
        const i64 end = base + RING < N ? base + RING : N;
        for (i64 i = base; i < end; i++) {
            int start = i == 0 || TS[i] != TS[i - 1] || (SNAP && snap_at(i) != snap_at(i - 1));
            if (!start && i > 0) start = side_ask(i - 1) && !side_ask(i);
            if (start && SNAP && snap_at(i) && !(i > 0 && snap_at(i - 1) && TS[i] == TS[i - 1])) {
                for (int s = 0; s < 2; s++) { memset(sd[s].key, 0, 8 * (size_t)cap); memset(sd[s].pos, 0, 8 * (size_t)cap); sd[s].n = 0; bp[s] = bq[s] = 0; }
            }
            const int s = side_ask(i);
            side_set(&sd[s], PX[i], QT[i], !s, &bp[s], &bq[s]);
            double *o = ring[i - base];
            o[0] = bp[0]; o[1] = bq[0]; o[2] = bp[1]; o[3] = bq[1];
        }
        acc += (uint64_t)ring[0][1];
        chk_ring((int)(end - base));
    }
    side_free(&sd[0]); side_free(&sd[1]);
    return acc;
}

/* ---- harness ------------------------------------------------------------------------------------------------------------------------ */
static int first = 1, ROUNDS = 5;
static void line(const char *name, const char *label, uint64_t (*fn)(void), double per, const char *extra) {
    uint64_t T[16][3];
    volatile uint64_t sink = 0;
    for (int rd = -1; rd < ROUNDS; rd++) {
        uint64_t c[3];
        pc_start(); sink += fn(); pc_stop(c);
        if (rd >= 0) memcpy(T[rd], c, sizeof c);
    }
    double med[3], mn = 0;
    for (int j = 0; j < 3; j++) {
        uint64_t x[16];
        for (int k = 0; k < ROUNDS; k++) x[k] = T[k][j];
        qsort(x, (size_t)ROUNDS, 8, cmp_u64);
        med[j] = (double)x[ROUNDS / 2] / per;
        if (j == 0) mn = (double)x[0] / per;
    }
    printf("%s    {\"variant\": \"%s\", \"label\": \"%s\", \"per\": %.0f, \"cycles\": %.3f, \"cycles_min\": %.3f, \"instructions\": %.3f, \"branch_misses\": %.5f%s}",
           first ? "" : ",\n", name, label, per, med[0], mn, med[1], med[2], extra);
    first = 0;
    fprintf(stderr, "%-12s %9.2f cyc/row %9.2f instr %8.4f brmiss  %s\n", name, med[0], med[1], med[2], label);
    (void)sink;
}

int main(int argc, char **argv) {
    const char *dir = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--rounds") && i + 1 < argc) ROUNDS = atoi(argv[++i]);
        else dir = argv[i];
    }
    if (!dir || ROUNDS < 1 || ROUNDS > 16) { fprintf(stderr, "usage: arrow_replay DIR [--rounds N]\n"); return 2; }
    size_t l;
    char *meta = slurp(dir, "meta.txt", &l);
    if (!meta) { fprintf(stderr, "no meta.txt in %s\n", dir); return 2; }
    long long n = 0, distinct = 0, sk = 0;
    int has_snap = 0;
    sscanf(strstr(meta, "n=") + 2, "%lld", &n);
    sscanf(strstr(meta, "distinct_prices=") + 16, "%lld", &distinct);
    sscanf(strstr(meta, "side_kind=") + 10, "%lld", &sk);
    has_snap = strstr(meta, "has_snap=1") != NULL;
    N = n; DISTINCT = distinct; side_kind = (int)sk;
    TS = slurp(dir, "ts.bin", NULL); PX = slurp(dir, "price.bin", NULL); QT = slurp(dir, "qty.bin", NULL);
    SIDE = slurp(dir, "side.bin", NULL);
    SOFF = side_kind ? slurp(dir, "side_offsets.bin", NULL) : NULL;
    SNAP = has_snap ? slurp(dir, "snap.bin", NULL) : NULL;
    if (!TS || !PX || !QT || !SIDE) { fprintf(stderr, "missing buffer files\n"); return 2; }
    if (pc_open()) { perror("perf_event_open"); return 2; }
    XPOS = xal(4 * (size_t)N + 64);
    /* pass 1, timed on its own */
    first = 1;
    printf("JSON {\"rows\": %lld, \"distinct_prices\": %lld, \"side_kind\": \"%s\", \"has_snapshot_column\": %d, \"rounds\": %d, \"results\": [\n", n, distinct, side_kind ? "string" : "bool", has_snap, ROUNDS);
    pass_grid();
    char ex[512];
    snprintf(ex, sizeof ex, ", \"grid\": {\"span_ticks\": %lld, \"tick\": %.10g, \"price_scale\": %.0f, \"size_scale\": %.0f}", (long long)SPAN, tick_f, pmul_d, qmul_d);
    line("pass_grid", "one-time pass: decimal scale, lowest price, tick (gcd of the differences), price range", pass_grid, (double)N, ex);
    line("pass_positions", "one-time conversion for variant b: price to int32 position + side + clear flag, a new array", pass_positions, (double)N,
         ", \"new_bytes_per_row\": 4");
    pass_positions();
    /* check run: every variant's answers hashed on the grid */
    uint64_t h[3];
    chk_on = 1;
    run_a(); h[0] = chk_acc; run_b(); h[1] = chk_acc; run_c(); h[2] = chk_acc;
    chk_on = 0;
    const int agree = h[0] == h[1] && h[1] == h[2];
    const double colb = 8 + 8 + 8 + (side_kind ? 4 + 3 : 0.125) + (has_snap ? 0.125 : 0); /* bytes per row of the columns the loop reads */
    snprintf(ex, sizeof ex, ", \"memory_bytes_per_row\": {\"columns_read\": %.3f, \"extra\": 0, \"book_state_bytes\": %lld}", colb, (long long)(16 * SPAN));
    line("a_direct", "replay straight from the Arrow columns: price to position by multiply, side from the column", run_a, (double)N, ex);
    snprintf(ex, sizeof ex, ", \"memory_bytes_per_row\": {\"columns_read\": 8.0, \"extra\": 4, \"book_state_bytes\": %lld}", (long long)(16 * SPAN));
    line("b_positions", "positions precomputed (int32), batches of 8 over position + size", run_b, (double)N, ex);
    snprintf(ex, sizeof ex, ", \"memory_bytes_per_row\": {\"columns_read\": %.3f, \"extra\": 0, \"book_state_bytes\": %lld}", colb, (long long)(2 * 32 * ((1LL << 20) < 4 * distinct + 16 ? (1LL << 20) : 4 * distinct + 16)));
    line("c_hash", "hash map keyed by price, dense array of levels, scan when the best empties", run_c, (double)N, ex);
    printf("\n], \"answers_agree\": %d, \"answer_hashes\": [%llu, %llu, %llu]}\n", agree, (unsigned long long)h[0], (unsigned long long)h[1], (unsigned long long)h[2]);
    fprintf(stderr, "answers of the three variants agree: %s\n", agree ? "yes" : "NO");
    return 0;
}
