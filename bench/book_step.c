/* Applying the updates of an Aura book file in memory: batched, one by one in the caller's own loop, and apply
 * only, with user-space cycles, instructions and branch misses per update row from perf_event_open; and the same
 * for DBN records through bench/replay.c's loops. Decode (file bytes in RAM to the replay arrays) is timed and
 * printed on its own line: decode and replay are separate steps and are never added up.
 *
 *   batched      aura_replay_book_rows, 4,096 rows per call: the best bid and ask (index and size) after every row,
 *                into a 4,096-row buffer the next call reuses (a consumer that reads every row while it is hot)
 *   step         the inline one-by-one step of aura.h in a plain loop: per row aura_step, then the caller reads
 *                the four best values and adds (ask - bid) + bid size - ask size into a sum (an action between
 *                two updates that depends on both bests and both sizes)
 *   step_levels  aura_step_levels (the bests without their sizes); the caller reads the two sizes from the book,
 *                same sum
 *   step_ix      aura_step_levels, the sum of ask - bid only (levels only, the output of the owner's loop J)
 *   apply        book[index] = size and nothing else (the floor of any apply)
 *   call_1       aura_replay_book_rows(b, 1, ...) once per row (the library call for one row)
 *   groups       aura_replay_book_groups, 4,096 groups per call, no per-row outputs (the batched apply for a caller
 *                that reads the book only between calls; aura_replay_book_best once per call)
 *   groups_1     aura_replay_book_groups(b, 1) and aura_replay_book_best after every group (the bests at every
 *                group boundary through the library calls)
 *   dbn_plain    replay_mbo of bench/replay.c on the DBN records (best bid and ask after every message)
 *   dbn_fast     replay_mbo_fast of bench/replay.c (no side branch, multiply for divide, 8 records at a time)
 * Per row = per update row of the Aura file; the DBN lines are per DBN record (one record per update row for an
 * update book). Snapshot clears are applied after their group in every Aura loop (aura_step_clear).
 *
 * Before the timed rounds every Aura loop is checked on every row against the batched call and against a plain
 * loop that scans for the best after every row: the program prints the rows that differ and exits 1 if any do.
 *
 * Build (from the repository root; the core built the way the Python package builds it, the program with the
 * flags a caller would use):
 *   cc -O3 -std=c11 -c csrc/aura.c -o aura.o
 *   cc -O2 -march=native -Icsrc -o book_step bench/book_step.c aura.o -lpthread -lm
 * Run on one quiet core with the file in RAM (bench/book_step.py does both):
 *   taskset -c 3 ./book_step book.aura [--rounds 7] [--dbn book.dbn]
 */
#include "replay.c" /* the DBN loops and the counters (bu_perf_*) */

#include <stdio.h>

#include "aura.h"

#define RING 4096 /* rows of the batched call's output buffer: 4 x 16 KB, stays in L1/L2 */

static int cmp_u64(const void *a, const void *b) {
    const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static void *xal(size_t n) {
    void *p = aligned_alloc(64, (n + 127) / 64 * 64);
    if (!p) { fprintf(stderr, "out of memory\n"); exit(2); }
    memset(p, 0, (n + 127) / 64 * 64);
    return p;
}

/* One block in the caller's loop: rows up to the end of each group with clears, its clears, then the rest. S is
   the state (from START), STEP_ROW the per-row statement over ix[row], sz[row]. */
#define BLOCK_LOOP(STATE_T, START, CLEAR, BOOK, IX_T, SZ_T, STEP_ROW)                                               \
    do {                                                                                                            \
        STATE_T s = START(o, BOOK);                                                                                 \
        const IX_T *ix = (const IX_T *)o->index;                                                                    \
        const SZ_T *sz = (const SZ_T *)o->size;                                                                     \
        const int64_t *gr = grows + o->group0;                                                                      \
        int64_t row = 0, ci = 0, g = 0, gend = o->groups ? gr[0] : 0;                                               \
        if (!o->clears) { /* most blocks of an update book: one plain loop */                                     \
            for (const int64_t end = o->rows; row < end; row++) { STEP_ROW; }                                       \
            break;                                                                                                  \
        }                                                                                                           \
        while (ci < o->clears) {                                                                                    \
            const uint32_t cg = o->clear_group[ci];                                                                 \
            while (g < (int64_t)cg) gend += gr[++g];                                                                \
            for (; row < gend; row++) { STEP_ROW; }                                                                 \
            const int64_t c0 = ci;                                                                                  \
            while (ci < o->clears && o->clear_group[ci] == cg) ci++;                                                \
            s = CLEAR(s, o->clear_index + c0, ci - c0);                                                             \
        }                                                                                                           \
        for (const int64_t end = o->rows; row < end; row++) { STEP_ROW; }                                           \
    } while (0)

/* The same block loop for each of the four width combinations of a block */
#define BLOCK_ANY(STEP32, STEP64)                                                                                   \
    do {                                                                                                            \
        if (o->size_width == 32) {                                                                                  \
            if (o->index_width == 16) BLOCK_LOOP(AuraStep, aura_step_start, aura_step_clear, bk32, uint16_t, uint32_t, STEP32); \
            else BLOCK_LOOP(AuraStep, aura_step_start, aura_step_clear, bk32, uint32_t, uint32_t, STEP32);          \
        } else {                                                                                                    \
            if (o->index_width == 16) BLOCK_LOOP(AuraStep64, aura_step64_start, aura_step64_clear, bk64, uint16_t, int64_t, STEP64); \
            else BLOCK_LOOP(AuraStep64, aura_step64_start, aura_step64_clear, bk64, uint32_t, int64_t, STEP64);     \
        }                                                                                                           \
    } while (0)

enum { M_DECODE, M_BATCHED, M_STEP, M_STEP_LEVELS, M_STEP_IX, M_APPLY, M_CALL1, M_GROUPS, M_GROUPS1, M_DBN_PLAIN, M_DBN_FAST, NMODES };
static const char *MODE_NAME[NMODES] = {
    "decode: aura_file_read_replay (not a replay)", "batched: aura_replay_book_rows x 4096",
    "one by one: aura_step + 4 bests read", "one by one: aura_step_levels + 2 book reads",
    "one by one: aura_step_levels, levels only", "apply only: book[index] = size",
    "library call per row: book_rows(b, 1)", "groups: book_groups x 4096, no outputs",
    "groups: book_groups(b, 1) + book_best", "DBN records: replay_mbo (plain)",
    "DBN records: replay_mbo_fast (optimised)"};

static const AuraReplay *R;
static const int64_t *grows;
static int64_t NBLK, NROWS, MAXL;
static uint32_t *bk32;
static int64_t *bk64;
static uint32_t *ring_b, *ring_a;
static int64_t *ring_q0, *ring_q1;

/* Each loop in a function of its own per block and width, so the compiler sees one plain loop at a time (as in a
   caller's program that knows its block's widths) */
#define STEP_FN1(NAME, STATE_T, START, CLEAR, BOOK, IX_T, SZ_T, STEP_ROW)                                           \
    __attribute__((noinline)) static uint64_t NAME(const AuraReplayBlock *o, uint64_t acc) {                        \
        BLOCK_LOOP(STATE_T, START, CLEAR, BOOK, IX_T, SZ_T, STEP_ROW);                                              \
        return acc;                                                                                                 \
    }
#define STEP_FN(NAME, STEP32, STEP64)                                                                               \
    STEP_FN1(NAME##_16_32, AuraStep, aura_step_start, aura_step_clear, bk32, uint16_t, uint32_t, STEP32)            \
    STEP_FN1(NAME##_32_32, AuraStep, aura_step_start, aura_step_clear, bk32, uint32_t, uint32_t, STEP32)            \
    STEP_FN1(NAME##_16_64, AuraStep64, aura_step64_start, aura_step64_clear, bk64, uint16_t, int64_t, STEP64)       \
    STEP_FN1(NAME##_32_64, AuraStep64, aura_step64_start, aura_step64_clear, bk64, uint32_t, int64_t, STEP64)       \
    static uint64_t NAME(void) {                                                                                    \
        uint64_t acc = 0;                                                                                           \
        for (int64_t b = 0; b < NBLK; b++) {                                                                        \
            const AuraReplayBlock *o = aura_replay_block(R, b);                                                     \
            if (o->size_width == 32) acc = o->index_width == 16 ? NAME##_16_32(o, acc) : NAME##_32_32(o, acc);      \
            else acc = o->index_width == 16 ? NAME##_16_64(o, acc) : NAME##_32_64(o, acc);                          \
        }                                                                                                           \
        return acc;                                                                                                 \
    }
STEP_FN(loop_step, (aura_step(&s, ix[row], sz[row]), acc += (uint64_t)(s.ask - s.bid + s.bid_size - s.ask_size)),
        (aura_step64(&s, ix[row], sz[row]), acc += (uint64_t)(s.ask - s.bid + s.bid_size - s.ask_size)))
STEP_FN(loop_step_levels,
        (aura_step_levels(&s, ix[row], sz[row]), acc += (uint64_t)(s.ask - s.bid + (int64_t)s.book[s.bid] - (int64_t)s.book[s.ask])),
        (aura_step64_levels(&s, ix[row], sz[row]), acc += (uint64_t)(s.ask - s.bid + s.book[s.bid] - s.book[s.ask])))
STEP_FN(loop_step_ix, (aura_step_levels(&s, ix[row], sz[row]), acc += (uint64_t)(s.ask - s.bid)),
        (aura_step64_levels(&s, ix[row], sz[row]), acc += (uint64_t)(s.ask - s.bid)))
STEP_FN(loop_apply, (s.book[ix[row]] = sz[row]), (s.book[ix[row]] = sz[row]))

static uint64_t run_step(int mode) {
    return mode == M_STEP ? loop_step() : mode == M_STEP_LEVELS ? loop_step_levels() : mode == M_STEP_IX ? loop_step_ix() : loop_apply();
}

static uint64_t run_batched(int one) {
    AuraReplayBook *bk = NULL;
    if (aura_replay_book_open(R, &bk)) { fprintf(stderr, "aura_replay_book_open failed\n"); exit(3); }
    uint64_t acc = 0;
    if (!one) {
        for (;;) {
            int64_t got = aura_replay_book_rows(bk, RING, ring_b, ring_a, ring_q0, ring_q1);
            if (got <= 0) break;
            acc += ring_b[got - 1];
        }
    } else {
        for (int64_t k = 0;; k = (k + 1) & (RING - 1)) {
            int64_t got = aura_replay_book_rows(bk, 1, ring_b + k, ring_a + k, ring_q0 + k, ring_q1 + k);
            if (got <= 0) break;
            acc += ring_a[k] - ring_b[k];
        }
    }
    aura_replay_book_close(bk);
    return acc;
}

static uint64_t run_groups(int one) {
    AuraReplayBook *bk = NULL;
    if (aura_replay_book_open(R, &bk)) { fprintf(stderr, "aura_replay_book_open failed\n"); exit(3); }
    uint64_t acc = 0;
    AuraBest b;
    for (;;) {
        const int64_t got = aura_replay_book_groups(bk, one ? 1 : RING);
        if (got <= 0) break;
        aura_replay_book_best(bk, &b);
        acc += (uint64_t)(b.ask_index - b.bid_index + b.bid_size - b.ask_size);
    }
    aura_replay_book_close(bk);
    return acc;
}

/* Check: every row's bests (index, size) of the step loops against the batched call and a plain scan */
static int64_t check(void) {
    uint32_t *hb = xal(4 * (size_t)NROWS), *ha = xal(4 * (size_t)NROWS);
    int64_t *hq0 = xal(8 * (size_t)NROWS), *hq1 = xal(8 * (size_t)NROWS);
    AuraReplayBook *rb = NULL;
    if (aura_replay_book_open(R, &rb)) exit(3);
    for (int64_t b = 0; b < NBLK; b++) { /* the batched call, block by block (sizes widened to 64 bits) */
        const AuraReplayBlock *o = aura_replay_block(R, b);
        for (int64_t got = 0; got < o->rows;) {
            const int64_t n = o->rows - got < RING ? o->rows - got : RING;
            const int64_t k = aura_replay_book_rows(rb, n, ring_b, ring_a, ring_q0, ring_q1);
            if (k <= 0) { fprintf(stderr, "aura_replay_book_rows returned %lld\n", (long long)k); exit(3); }
            for (int64_t j = 0; j < k; j++) {
                const int64_t i = o->row0 + got + j;
                hb[i] = ring_b[j] < o->bid_levels ? ring_b[j] : (uint32_t)o->levels; /* the step's empty side */
                ha[i] = ring_a[j];
                hq0[i] = o->size_width == 32 ? ((uint32_t *)ring_q0)[j] : ring_q0[j];
                hq1[i] = o->size_width == 32 ? ((uint32_t *)ring_q1)[j] : ring_q1[j];
            }
            got += k;
        }
    }
    aura_replay_book_close(rb);
    int64_t bad[4] = {0, 0, 0, 0}; /* step, step_levels, step_ix, plain scan */
#define CMP(K, B, A, Q0, Q1) bad[K] += (B) != hb[o->row0 + row] || (A) != ha[o->row0 + row] || (Q0) != hq0[o->row0 + row] || (Q1) != hq1[o->row0 + row]
    for (int64_t b = 0; b < NBLK; b++) {
        const AuraReplayBlock *o = aura_replay_block(R, b);
        BLOCK_ANY((aura_step(&s, ix[row], sz[row]), CMP(0, s.bid, s.ask, s.bid_size, s.ask_size)),
                  (aura_step64(&s, ix[row], sz[row]), CMP(0, s.bid, s.ask, s.bid_size, s.ask_size)));
        BLOCK_ANY((aura_step_levels(&s, ix[row], sz[row]), CMP(1, s.bid, s.ask, (int64_t)s.book[s.bid], (int64_t)s.book[s.ask])),
                  (aura_step64_levels(&s, ix[row], sz[row]), CMP(1, s.bid, s.ask, s.book[s.bid], s.book[s.ask])));
        BLOCK_ANY((aura_step_levels(&s, ix[row], sz[row]), CMP(2, s.bid, s.ask, hq0[o->row0 + row], hq1[o->row0 + row])),
                  (aura_step64_levels(&s, ix[row], sz[row]), CMP(2, s.bid, s.ask, hq0[o->row0 + row], hq1[o->row0 + row])));
        /* the plain scan: the book applied with plain stores, both bests searched from 0 after every row */
#define SCAN(V)                                                                                                     \
    do {                                                                                                            \
        s.book[ix[row]] = sz[row];                                                                                  \
        int64_t b0 = 0;                                                                                             \
        int64_t b1 = s.bid_levels;                                                                                  \
        while (b0 < s.bid_levels && !(s.book[b0] V)) b0++;                                                          \
        while (b1 < s.levels && !(s.book[b1] V)) b1++;                                                              \
        if (b0 == s.bid_levels) b0 = s.levels;                                                                      \
        CMP(3, b0, b1, (int64_t)s.book[b0] * (b0 < s.levels), (int64_t)s.book[b1] * (b1 < s.levels));               \
    } while (0)
        if (o->rows * (o->levels + 1) < (1LL << 36)) BLOCK_ANY(SCAN(!= 0), SCAN(> 0));
    }
    /* aura_replay_book_groups one group at a time: the bests after every group equal the batched call's at the
       group's last row (groups with clears left out: their bests are after the clears) */
    int64_t badg = 0, ng = 0, cb = -1, cc = 0;
    if (aura_replay_book_open(R, &rb)) exit(3);
    for (AuraBest e; aura_replay_book_groups(rb, 1) > 0;) {
        aura_replay_book_best(rb, &e);
        if (e.block >= NBLK || e.row == 0) continue;
        const AuraReplayBlock *o = aura_replay_block(R, e.block);
        if (e.block != cb) { cb = e.block; cc = 0; }
        while (cc < o->clears && o->clear_group[cc] < (uint32_t)(e.group - 1)) cc++;
        if (cc < o->clears && o->clear_group[cc] == (uint32_t)(e.group - 1)) continue;
        const int64_t i = o->row0 + e.row - 1;
        badg += (e.bid_index < o->bid_levels ? e.bid_index : o->levels) != hb[i] || e.ask_index != ha[i] ||
                e.bid_size != hq0[i] || e.ask_size != hq1[i];
        ng++;
    }
    aura_replay_book_close(rb);
    printf("check: rows that differ from the batched call: aura_step %lld, aura_step_levels %lld, levels only %lld, "
           "plain scan %lld (of %lld rows); groups that differ: book_groups %lld (of %lld)\n", (long long)bad[0],
           (long long)bad[1], (long long)bad[2], (long long)bad[3], (long long)NROWS, (long long)badg, (long long)ng);
    free(hb); free(ha); free(hq0); free(hq1);
    return bad[0] + bad[1] + bad[2] + bad[3] + badg;
}

/* DBN records: the price grid (lowest price, tick = gcd of the differences) and the counters' records */
typedef struct { const uint8_t *rec; i64 n; Cfg cfg; } Dbn;
static i64 gcd64(i64 a, i64 b) { if (a < 0) a = -a; if (b < 0) b = -b; while (b) { i64 t = a % b; a = b; b = t; } return a; }
static int dbn_open(const char *path, Dbn *d) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return -1;
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    uint8_t *m = xal((size_t)sz);
    if (fread(m, 1, (size_t)sz, fp) != (size_t)sz) { fclose(fp); return -1; }
    fclose(fp);
    uint32_t hl;
    memcpy(&hl, m + 4, 4); /* DBN: "DBN" + version, then the metadata length */
    d->rec = m + 8 + hl;
    d->n = (sz - 8 - (long)hl) / 56;
    i64 pmin = INT64_MAX, pmax = INT64_MIN, g = 0, p0 = 0;
    for (i64 i = 0; i < d->n; i++) {
        const uint8_t *r = d->rec + i * 56;
        if (r[38] == 'R') continue;
        i64 p;
        memcpy(&p, r + 24, 8);
        if (pmin == INT64_MAX) p0 = p;
        if (p < pmin) pmin = p;
        if (p > pmax) pmax = p;
        g = gcd64(g, p - p0);
    }
    if (g == 0) g = 1;
    memset(&d->cfg, 0, sizeof(d->cfg));
    d->cfg.span = (pmax - pmin) / g + 1;
    d->cfg.pmin_i = pmin;
    d->cfg.inv_tick_i = 1.0 / (double)g;
    d->cfg.K = 1;
    d->cfg.chunk = RING;
    for (int k = 0; k < 4; k++) d->cfg.out[k] = xal(8 * RING);
    return 0;
}

int main(int argc, char **argv) {
    const char *path = NULL, *dbn = NULL;
    int rounds = 7, json = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--rounds") && i + 1 < argc) rounds = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--dbn") && i + 1 < argc) dbn = argv[++i];
        else if (!strcmp(argv[i], "--json")) json = 1;
        else path = argv[i];
    }
    if (!path || rounds < 1 || rounds > 64) {
        fprintf(stderr, "usage: book_step <file.aura> [--rounds N (1-64)] [--dbn records.dbn] [--json]\n");
        return 2;
    }
    AuraFile *f = NULL;
    if (aura_file_open_path(&f, path, 0)) { fprintf(stderr, "cannot open %s\n", path); return 2; }
    AuraReplay *rp = NULL;
    if (aura_file_read_replay(f, 0, aura_file_num_blocks(f), 1, 0, 0, &rp)) { fprintf(stderr, "read_replay failed\n"); return 2; }
    R = rp;
    grows = aura_replay_group_rows(R);
    NBLK = aura_replay_num_blocks(R);
    for (int64_t b = 0; b < NBLK; b++) {
        const AuraReplayBlock *o = aura_replay_block(R, b);
        NROWS += o->rows;
        if (o->levels > MAXL) MAXL = o->levels;
    }
    if (NROWS == 0) { fprintf(stderr, "no update rows\n"); return 2; }
    bk32 = xal(4 * (size_t)(MAXL + 1));
    bk64 = xal(8 * (size_t)(MAXL + 1));
    ring_b = xal(4 * RING); ring_a = xal(4 * RING);
    ring_q0 = xal(8 * RING); ring_q1 = xal(8 * RING);
    Dbn d;
    if (dbn && dbn_open(dbn, &d)) { fprintf(stderr, "cannot read %s\n", dbn); return 2; }
    if (bu_perf_open()) { perror("perf_event_open"); return 2; }
    printf("file %s: %lld blocks, %lld update rows, %lld groups; isa %s\n", path, (long long)NBLK, (long long)NROWS,
           (long long)aura_replay_groups(R), aura_simd());
    if (dbn) printf("dbn %s: %lld records, %lld price ticks\n", dbn, (long long)d.n, (long long)d.cfg.span);
    if (check()) return 1;
    uint64_t T[NMODES][64][3];
    volatile uint64_t sink = 0;
    for (int rd = -1; rd < rounds; rd++) { /* round -1 warms up; the modes interleave within each round */
        for (int m = 0; m < NMODES; m++) {
            if ((m == M_DBN_PLAIN || m == M_DBN_FAST) && !dbn) continue;
            uint64_t c[3];
            i64 st[2];
            if (m == M_DECODE) {
                AuraReplay *r2 = NULL;
                bu_perf_start();
                int rc = aura_file_read_replay(f, 0, aura_file_num_blocks(f), 1, 0, 0, &r2);
                bu_perf_stop(c);
                if (rc) return 3;
                aura_replay_free(r2);
            } else if (m == M_GROUPS || m == M_GROUPS1) {
                bu_perf_start();
                sink += run_groups(m == M_GROUPS1);
                bu_perf_stop(c);
            } else if (m == M_BATCHED || m == M_CALL1) {
                bu_perf_start();
                sink += run_batched(m == M_CALL1);
                bu_perf_stop(c);
            } else if (m == M_DBN_PLAIN || m == M_DBN_FAST) {
                bu_perf_start();
                int rc = m == M_DBN_PLAIN ? replay_mbo(&d.cfg, d.rec, d.n, st) : replay_mbo_fast(&d.cfg, d.rec, d.n, st);
                bu_perf_stop(c);
                if (rc) { fprintf(stderr, "DBN loop failed (%d)\n", rc); return 3; }
            } else {
                bu_perf_start();
                sink += run_step(m);
                bu_perf_stop(c);
            }
            if (rd >= 0) memcpy(T[m][rd], c, sizeof(c));
        }
    }
    char la[64] = "?";
    FILE *lf = fopen("/proc/loadavg", "r");
    if (lf) { if (!fgets(la, sizeof(la), lf)) la[0] = 0; fclose(lf); }
    printf("%d rounds, load average %s", rounds, la);
    printf("%-46s %9s %9s %9s %9s %8s\n", "per update row (DBN: per record)", "cyc med", "cyc min", "instr", "IPC", "br.miss");
    for (int m = 0; m < NMODES; m++) {
        if ((m == M_DBN_PLAIN || m == M_DBN_FAST) && !dbn) continue;
        const double n = (double)(m >= M_DBN_PLAIN ? d.n : NROWS);
        uint64_t cy[64], in[64], bm[64];
        for (int k = 0; k < rounds; k++) { cy[k] = T[m][k][0]; in[k] = T[m][k][1]; bm[k] = T[m][k][2]; }
        qsort(cy, (size_t)rounds, 8, cmp_u64);
        qsort(in, (size_t)rounds, 8, cmp_u64);
        qsort(bm, (size_t)rounds, 8, cmp_u64);
        printf("%-46s %9.2f %9.2f %9.2f %9.2f %8.4f\n", MODE_NAME[m], cy[rounds / 2] / n, cy[0] / n, in[rounds / 2] / n,
               (double)in[rounds / 2] / (double)cy[rounds / 2], bm[rounds / 2] / n);
    }
    if (json) { /* one line for bench/run.py: per mode medians per row, the in-memory size of the replay arrays */
        int64_t mem_rows = 0, mem_levels = 0, mem_clears = 0;
        for (int64_t b = 0; b < NBLK; b++) {
            const AuraReplayBlock *o = aura_replay_block(R, b);
            mem_rows += o->rows * (o->index_width / 8 + o->size_width / 8);
            mem_levels += o->levels * (8 + o->size_width / 8); /* price and start */
            mem_clears += o->clears * 8;
        }
        printf("JSON {\"file\": \"%s\", \"rows\": %lld, \"groups\": %lld, \"blocks\": %lld, \"isa\": \"%s\", "
               "\"rounds\": %d, \"mem_bytes\": {\"rows\": %lld, \"levels\": %lld, \"clears\": %lld, \"groups\": %lld}, \"modes\": {",
               path, (long long)NROWS, (long long)aura_replay_groups(R), (long long)NBLK, aura_simd(), rounds,
               (long long)mem_rows, (long long)mem_levels, (long long)mem_clears, (long long)(8 * aura_replay_groups(R)));
        int first = 1;
        for (int m = 0; m < NMODES; m++) {
            if ((m == M_DBN_PLAIN || m == M_DBN_FAST) && !dbn) continue;
            const double n = (double)(m >= M_DBN_PLAIN ? d.n : NROWS);
            uint64_t cy[64], in[64], bm[64];
            for (int k = 0; k < rounds; k++) { cy[k] = T[m][k][0]; in[k] = T[m][k][1]; bm[k] = T[m][k][2]; }
            qsort(cy, (size_t)rounds, 8, cmp_u64);
            qsort(in, (size_t)rounds, 8, cmp_u64);
            qsort(bm, (size_t)rounds, 8, cmp_u64);
            printf("%s\"%s\": {\"per\": %.0f, \"cycles\": %.3f, \"cycles_min\": %.3f, \"cycles_max\": %.3f, \"instructions\": %.3f, \"branch_misses\": %.5f}",
                   first ? "" : ", ", MODE_NAME[m], n, cy[rounds / 2] / n, cy[0] / n, cy[rounds - 1] / n, in[rounds / 2] / n, bm[rounds / 2] / n);
            first = 0;
        }
        printf("}}\n");
    }
    aura_replay_free(rp);
    aura_file_close(f);
    return (int)(sink & 0);
}
