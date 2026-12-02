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
 * A book with several values per level (docs/replay.md, "Several values per level"; bench/book_values.py builds one
 * from an update book and generated value columns) adds:
 *   decode_first   aura_file_read_replay with AURA_REPLAY_FIRST_VALUE (the arrays of the first value alone)
 *   stepv          the inline step aura_stepv; the caller reads EVERY value at both bests through the two sources
 *                  and adds them into the sum
 *   stepv_ix       aura_stepv, the sum of ask - bid only
 *   batched_src    aura_replay_book_rows_src, 4,096 rows per call: indexes, sizes and the source of each best
 *   batched_vals   aura_replay_book_rows_values, 4,096 rows per call: indexes, sources and EVERY value at both bests
 *                  after every row as arrays, written by the apply itself
 *   batched_all    batched_src, then aura_replay_values_at for every further value at both bests (the same arrays
 *                  by a second pass over the sources)
 * The lines above then run on the file's first value (the arrays' `size` and `start`), which is what a caller
 * that wants one value does.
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

enum { M_DECODE, M_BATCHED, M_STEP, M_STEP_LEVELS, M_STEP_IX, M_APPLY, M_CALL1, M_GROUPS, M_GROUPS1, M_DBN_PLAIN, M_DBN_FAST,
       M_MESSAGES, M_CHANGES, M_CHANGES_MSG, M_CHANGES_LEVELS, M_AT8, M_AT1,
       M_V_DECODE1, M_V_STEP, M_V_STEP_IX, M_V_BATCHED, M_V_BATCHED_VALS, M_V_BATCHED_ALL, NMODES };
static const char *MODE_NAME[NMODES] = {
    "decode: aura_file_read_replay (not a replay)", "batched: aura_replay_book_rows x 4096",
    "one by one: aura_step + 4 bests read", "one by one: aura_step_levels + 2 book reads",
    "one by one: aura_step_levels, levels only", "apply only: book[index] = size",
    "library call per row: book_rows(b, 1)", "groups: book_groups x 4096, no outputs",
    "groups: book_groups(b, 1) + book_best", "DBN records: replay_mbo (plain)",
    "DBN records: replay_mbo_fast (optimised)",
    "per message: book_messages x 4096", "changed rows: book_changes x 4096",
    "changed rows: book_changes x 4096 + message",
    "changed rows: book_changes, levels only", "at times: book_at, an ask every 8 messages",
    "at times: book_at, an ask every message",
    "decode, first value only", "one by one: aura_stepv + every value read",
    "one by one: aura_stepv, levels only", "batched: book_rows_src x 4096 (sources)",
    "batched: book_rows_values x 4096, every value", "batched: book_rows_src + values_at, every value"};

static const AuraReplay *R;
static const int64_t *grows;
static int64_t NBLK, NROWS, MAXL;
static uint32_t *bk32;
static int64_t *bk64;
static uint32_t *ring_b, *ring_a;
static int64_t *ring_q0, *ring_q1;
static int NV;                 /* values per level of the read */
static int32_t *srcbk;         /* the step's book of sources */
static int32_t *ring_s0, *ring_s1;
static int64_t *ring_v;        /* 14 gathered value arrays of RING rows */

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

/* Several values per level: the step is the same for any number of values; the caller's reads are one load per
   value and best. NV values of 32 bits and 16-bit indexes (the usual block) get a loop with the count as a
   constant; any other block reads through aura_value_at. */
#define VALS32(K) + (uint64_t)((const uint32_t *)o->value[K])[s.bid_src] - (uint64_t)((const uint32_t *)o->value[K])[s.ask_src]
#define VAL0 + (uint64_t)sz[s.bid_src] - (uint64_t)sz[s.ask_src] /* value 0 is the loop's size array */
#define STEPV_FN(NAME, IX_T, READS)                                                                                 \
    __attribute__((noinline)) static uint64_t NAME(const AuraReplayBlock *o, uint64_t acc) {                        \
        BLOCK_LOOP(AuraStepV, aura_stepv_start, aura_stepv_clear, srcbk, IX_T, uint32_t,                            \
                   (aura_stepv(&s, ix[row], sz[row] != 0, row), acc += (uint64_t)(s.ask - s.bid) READS));           \
        return acc;                                                                                                 \
    }
STEPV_FN(loop_stepv2, uint16_t, VAL0 VALS32(1))
STEPV_FN(loop_stepv3, uint16_t, VAL0 VALS32(1) VALS32(2))
STEPV_FN(loop_stepv4, uint16_t, VAL0 VALS32(1) VALS32(2) VALS32(3))
STEPV_FN(loop_stepv_ix16, uint16_t, )
STEPV_FN(loop_stepv_ix32, uint32_t, )
__attribute__((noinline)) static uint64_t loop_stepv_any(const AuraReplayBlock *o, uint64_t acc, int read) {
    const int wide = o->value_width[0] == 64, nv = read ? o->values : 0;
#define ANY_ROW(REST)                                                                                               \
    do {                                                                                                            \
        aura_stepv(&s, ix[row], REST, row);                                                                         \
        acc += (uint64_t)(s.ask - s.bid);                                                                           \
        for (int j = 0; j < nv; j++) acc += (uint64_t)(aura_value_at(o, j, s.bid_src) - aura_value_at(o, j, s.ask_src)); \
    } while (0)
    if (o->index_width == 16) {
        if (wide) BLOCK_LOOP(AuraStepV, aura_stepv_start, aura_stepv_clear, srcbk, uint16_t, int64_t, ANY_ROW(sz[row] > 0));
        else BLOCK_LOOP(AuraStepV, aura_stepv_start, aura_stepv_clear, srcbk, uint16_t, uint32_t, ANY_ROW(sz[row] != 0));
    } else {
        if (wide) BLOCK_LOOP(AuraStepV, aura_stepv_start, aura_stepv_clear, srcbk, uint32_t, int64_t, ANY_ROW(sz[row] > 0));
        else BLOCK_LOOP(AuraStepV, aura_stepv_start, aura_stepv_clear, srcbk, uint32_t, uint32_t, ANY_ROW(sz[row] != 0));
    }
    return acc;
}

static uint64_t run_stepv(int read) {
    uint64_t acc = 0;
    for (int64_t b = 0; b < NBLK; b++) {
        const AuraReplayBlock *o = aura_replay_block(R, b);
        int all32 = o->index_width == 16;
        for (int j = 0; j < o->values; j++) all32 &= o->value_width[j] == 32;
        if (!read && o->value_width[0] == 32) acc = o->index_width == 16 ? loop_stepv_ix16(o, acc) : loop_stepv_ix32(o, acc);
        else if (read && all32 && o->values == 2) acc = loop_stepv2(o, acc);
        else if (read && all32 && o->values == 3) acc = loop_stepv3(o, acc);
        else if (read && all32 && o->values == 4) acc = loop_stepv4(o, acc);
        else acc = loop_stepv_any(o, acc, read);
    }
    return acc;
}

static uint64_t run_batched_src(int all) {
    AuraReplayBook *bk = NULL;
    if (aura_replay_book_open(R, &bk)) { fprintf(stderr, "aura_replay_book_open failed\n"); exit(3); }
    uint64_t acc = 0;
    AuraBest e;
    for (;;) {
        int64_t got = aura_replay_book_rows_src(bk, all ? all : RING, ring_b, ring_a, ring_q0, ring_q1, ring_s0, ring_s1);
        if (got <= 0) break;
        acc += ring_b[got - 1] + (uint64_t)ring_s0[got - 1];
        if (all) {
            aura_replay_book_best(bk, &e); /* a call's rows are of one block: the one the position is in */
            const AuraReplayBlock *o = aura_replay_block(R, e.block);
            for (int j = 1; j < NV; j++) {
                aura_replay_values_at(o, j, ring_s0, got, ring_v + (2 * j - 2) * RING);
                aura_replay_values_at(o, j, ring_s1, got, ring_v + (2 * j - 1) * RING);
                acc += (uint64_t)ring_v[(2 * j - 2) * RING];
            }
        }
    }
    aura_replay_book_close(bk);
    return acc;
}

static uint64_t run_batched_values(void) {
    AuraReplayBook *bk = NULL;
    if (aura_replay_book_open(R, &bk)) { fprintf(stderr, "aura_replay_book_open failed\n"); exit(3); }
    uint64_t acc = 0;
    void *vb[8] = {ring_q0}, *va[8] = {ring_q1};
    for (int j = 1; j < NV; j++) { vb[j] = ring_v + (2 * j - 2) * RING; va[j] = ring_v + (2 * j - 1) * RING; }
    for (;;) {
        int64_t got = aura_replay_book_rows_values(bk, RING, ring_b, ring_a, ring_s0, ring_s1, vb, va);
        if (got <= 0) break;
        acc += ring_b[got - 1] + (uint64_t)ring_v[0];
    }
    aura_replay_book_close(bk);
    return acc;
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

/* The calls for backtest logic alone (the book part: the answers are written, the last one of a call is read).
   Sources too for a read with several values. The clock of the at-times call is the message number. */
static uint32_t *ring_row, *ring_grp;
static int64_t *msg_clock, *ask_t;
static uint64_t run_backtest(int mode) {
    AuraReplayBook *bk = NULL;
    if (aura_replay_book_open(R, &bk)) { fprintf(stderr, "aura_replay_book_open failed\n"); exit(3); }
    const AuraTops T = {ring_b, ring_a, ring_q0, ring_q1, NV > 1 ? ring_s0 : NULL, NV > 1 ? ring_s1 : NULL};
    uint64_t acc = 0;
    if (mode == M_MESSAGES) {
        for (;;) {
            const int64_t got = aura_replay_book_messages(bk, RING, &T, NULL);
            if (got <= 0) break;
            acc += ring_b[got - 1];
        }
    } else if (mode == M_CHANGES || mode == M_CHANGES_MSG || mode == M_CHANGES_LEVELS) {
        for (;;) {
            int64_t k = 0;
            const int64_t got = aura_replay_book_changes(bk, RING, mode == M_CHANGES_LEVELS, &T, ring_row,
                                                         mode == M_CHANGES_MSG ? ring_grp : NULL, &k);
            if (got <= 0) break;
            acc += (uint64_t)k + (k ? ring_b[k - 1] : 0);
        }
    } else {
        const int64_t ng = aura_replay_groups(R), step = mode == M_AT8 ? 8 : 1;
        for (int64_t t = 0; t < ng;) {
            int64_t m = 0;
            for (; m < RING && t < ng; m++, t += step) ask_t[m] = t;
            for (int64_t done = 0; done < m;) {
                const AuraTops T2 = {ring_b + done, ring_a + done, ring_q0 + done, ring_q1 + done,
                                     NV > 1 ? ring_s0 + done : NULL, NV > 1 ? ring_s1 + done : NULL};
                const int64_t k = aura_replay_book_at(bk, msg_clock, ask_t + done, m - done, &T2, NULL);
                if (k < 0) { fprintf(stderr, "aura_replay_book_at failed\n"); exit(3); }
                done += k;
            }
            acc += ring_b[m - 1];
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

/* Several values: the inline step and the batched call with sources (and the gathered values) on every row
   against a plain scan that keeps one book per value */
static int64_t value_at(const void *p, int width, int64_t k) {
    return width == 32 ? (int64_t)((const uint32_t *)p)[k] : ((const int64_t *)p)[k];
}
static int64_t check_values(void) {
    int64_t maxr = 0, bad[4] = {0, 0, 0, 0}; /* the step, the batched call, a gathered value, book_rows_values */
    for (int64_t b = 0; b < NBLK; b++) if (aura_replay_block(R, b)->rows > maxr) maxr = aura_replay_block(R, b)->rows;
    int64_t *bk = xal(8 * (size_t)(MAXL + 1) * (size_t)NV), *wv = xal(8 * 16 * (size_t)maxr);
    int64_t *wb = xal(8 * (size_t)maxr), *wa = xal(8 * (size_t)maxr);
    AuraReplayBook *rb = NULL, *rb2 = NULL;
    if (aura_replay_book_open(R, &rb) || aura_replay_book_open(R, &rb2)) exit(3);
    for (int64_t b = 0; b < NBLK; b++) {
        const AuraReplayBlock *o = aura_replay_block(R, b);
        const int64_t *gr = grows + o->group0, nb = o->bid_levels, nt = o->levels;
        for (int j = 0; j < NV; j++)
            for (int64_t n = 0; n < nt; n++) bk[j * (MAXL + 1) + n] = value_at(o->value_start[j], o->value_width[j], n);
        int64_t row = 0, ci = 0;
        for (int64_t g = 0; g < o->groups; g++) {
            for (const int64_t e = row + gr[g]; row < e; row++) {
                const int64_t n = o->index_width == 16 ? ((const uint16_t *)o->index)[row] : ((const uint32_t *)o->index)[row];
                for (int j = 0; j < NV; j++) bk[j * (MAXL + 1) + n] = value_at(o->value[j], o->value_width[j], row);
                int64_t b0 = 0, b1 = nb;
                while (b0 < nb && bk[b0] <= 0) b0++;
                while (b1 < nt && bk[b1] <= 0) b1++;
                wb[row] = b0 < nb ? b0 : nt;
                wa[row] = b1;
                for (int j = 0; j < NV; j++) {
                    wv[16 * row + j] = b0 < nb ? bk[j * (MAXL + 1) + b0] : 0;
                    wv[16 * row + 8 + j] = b1 < nt ? bk[j * (MAXL + 1) + b1] : 0;
                }
            }
            for (; ci < o->clears && o->clear_group[ci] == (uint32_t)g; ci++)
                for (int j = 0; j < NV; j++) bk[j * (MAXL + 1) + o->clear_index[ci]] = 0;
        }
        for (int64_t got = 0; got < o->rows;) {
            const int64_t k = aura_replay_book_rows_src(rb, RING, ring_b, ring_a, ring_q0, ring_q1, ring_s0, ring_s1);
            if (k <= 0) { fprintf(stderr, "aura_replay_book_rows_src returned %lld\n", (long long)k); exit(3); }
            for (int64_t i = 0; i < k; i++)
                bad[1] += (ring_b[i] < nb ? ring_b[i] : nt) != wb[got + i] || ring_a[i] != wa[got + i] ||
                          value_at(ring_q0, o->size_width, i) != wv[16 * (got + i)] ||
                          value_at(ring_q1, o->size_width, i) != wv[16 * (got + i) + 8];
            for (int j = 0; j < NV; j++)
                for (int side = 0; side < 2; side++) {
                    aura_replay_values_at(o, j, side ? ring_s1 : ring_s0, k, ring_v);
                    for (int64_t i = 0; i < k; i++) bad[2] += value_at(ring_v, o->value_width[j], i) != wv[16 * (got + i) + 8 * side + j];
                }
            got += k;
        }
        for (int64_t got = 0; got < o->rows;) { /* the call that writes the values itself */
            void *vb[8] = {ring_q0}, *va[8] = {ring_q1};
            for (int j = 1; j < NV; j++) { vb[j] = ring_v + (2 * j - 2) * RING; va[j] = ring_v + (2 * j - 1) * RING; }
            const int64_t k = aura_replay_book_rows_values(rb2, RING, ring_b, ring_a, ring_s0, ring_s1, vb, va);
            if (k <= 0) { fprintf(stderr, "aura_replay_book_rows_values returned %lld\n", (long long)k); exit(3); }
            for (int64_t i = 0; i < k; i++) {
                int d = (ring_b[i] < nb ? ring_b[i] : nt) != wb[got + i] || ring_a[i] != wa[got + i];
                for (int j = 0; j < NV; j++)
                    d |= value_at(vb[j], o->value_width[j], i) != wv[16 * (got + i) + j] ||
                         value_at(va[j], o->value_width[j], i) != wv[16 * (got + i) + 8 + j];
                bad[3] += d;
            }
            got += k;
        }
        AuraStepV s = aura_stepv_start(o, srcbk);
        row = 0;
        ci = 0;
        for (int64_t g = 0; g < o->groups; g++) {
            for (const int64_t e = row + gr[g]; row < e; row++) {
                const uint32_t n = o->index_width == 16 ? ((const uint16_t *)o->index)[row] : ((const uint32_t *)o->index)[row];
                aura_stepv(&s, n, value_at(o->value[0], o->value_width[0], row) > 0, row);
                int d = s.bid != wb[row] || s.ask != wa[row];
                for (int j = 0; j < NV; j++)
                    d |= aura_value_at(o, j, s.bid_src) != wv[16 * row + j] || aura_value_at(o, j, s.ask_src) != wv[16 * row + 8 + j];
                bad[0] += d;
            }
            const int64_t c0 = ci;
            while (ci < o->clears && o->clear_group[ci] == (uint32_t)g) ci++;
            if (ci > c0) s = aura_stepv_clear(s, o->clear_index + c0, ci - c0);
        }
    }
    aura_replay_book_close(rb);
    aura_replay_book_close(rb2);
    printf("check, %d values per level: rows that differ from a plain scan of one book per value: aura_stepv %lld, "
           "book_rows_src %lld, values_at %lld, book_rows_values %lld (of %lld rows)\n", NV, (long long)bad[0],
           (long long)bad[1], (long long)bad[2], (long long)bad[3], (long long)NROWS);
    free(bk); free(wv); free(wb); free(wa);
    return bad[0] + bad[1] + bad[2] + bad[3];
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
    int rounds = 7, json = 0, gather_rows = RING;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--rounds") && i + 1 < argc) rounds = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--dbn") && i + 1 < argc) dbn = argv[++i];
        else if (!strcmp(argv[i], "--json")) json = 1;
        else if (!strcmp(argv[i], "--gather-rows") && i + 1 < argc) gather_rows = atoi(argv[++i]);
        else path = argv[i];
    }
    if (!path || rounds < 1 || rounds > 64 || gather_rows < 1 || gather_rows > RING) {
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
    NV = aura_replay_values(R);
    srcbk = xal(4 * (size_t)(MAXL + 1));
    ring_s0 = xal(4 * RING); ring_s1 = xal(4 * RING);
    ring_v = xal(8 * 14 * RING);
    ring_row = xal(4 * RING); ring_grp = xal(4 * RING);
    ask_t = xal(8 * RING);
    msg_clock = xal(8 * (size_t)(aura_replay_groups(R) + 1));
    for (int64_t g = 0; g < aura_replay_groups(R); g++) msg_clock[g] = g;
    Dbn d;
    if (dbn && dbn_open(dbn, &d)) { fprintf(stderr, "cannot read %s\n", dbn); return 2; }
    if (bu_perf_open()) { perror("perf_event_open"); return 2; }
    printf("file %s: %lld blocks, %lld update rows, %lld groups, %d value%s per level, at most %lld levels in a block; isa %s\n",
           path, (long long)NBLK, (long long)NROWS, (long long)aura_replay_groups(R), NV, NV == 1 ? "" : "s", (long long)MAXL,
           aura_simd());
    if (dbn) printf("dbn %s: %lld records, %lld price ticks\n", dbn, (long long)d.n, (long long)d.cfg.span);
    if (check()) return 1;
    if (NV > 1 && check_values()) return 1;
#define SKIP_MODE(m) ((((m) == M_DBN_PLAIN || (m) == M_DBN_FAST) && !dbn) || ((m) >= M_V_DECODE1 && NV < 2))
    uint64_t T[NMODES][64][3];
    volatile uint64_t sink = 0;
    for (int rd = -1; rd < rounds; rd++) { /* round -1 warms up; the modes interleave within each round */
        for (int m = 0; m < NMODES; m++) {
            if (SKIP_MODE(m)) continue;
            uint64_t c[3];
            i64 st[2];
            if (m == M_DECODE || m == M_V_DECODE1) {
                AuraReplay *r2 = NULL;
                bu_perf_start();
                int rc = aura_file_read_replay(f, 0, aura_file_num_blocks(f), 1, 0, m == M_DECODE ? 0 : AURA_REPLAY_FIRST_VALUE, &r2);
                bu_perf_stop(c);
                if (rc) return 3;
                aura_replay_free(r2);
            } else if (m == M_V_STEP || m == M_V_STEP_IX) {
                bu_perf_start();
                sink += run_stepv(m == M_V_STEP);
                bu_perf_stop(c);
            } else if (m == M_V_BATCHED_VALS) {
                bu_perf_start();
                sink += run_batched_values();
                bu_perf_stop(c);
            } else if (m == M_V_BATCHED || m == M_V_BATCHED_ALL) {
                bu_perf_start();
                sink += run_batched_src(m == M_V_BATCHED_ALL ? gather_rows : 0);
                bu_perf_stop(c);
            } else if (m >= M_MESSAGES && m <= M_AT1) {
                bu_perf_start();
                sink += run_backtest(m);
                bu_perf_stop(c);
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
        if (SKIP_MODE(m)) continue;
        const double n = (double)(m == M_DBN_PLAIN || m == M_DBN_FAST ? d.n : NROWS);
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
            mem_rows += o->rows * (o->index_width / 8);
            mem_levels += o->levels * 8; /* the price; then every value's rows and starting book */
            for (int j = 0; j < o->values; j++) {
                mem_rows += o->rows * (o->value_width[j] / 8);
                mem_levels += o->levels * (o->value_width[j] / 8);
            }
            mem_clears += o->clears * 8;
        }
        printf("JSON {\"file\": \"%s\", \"rows\": %lld, \"groups\": %lld, \"blocks\": %lld, \"isa\": \"%s\", "
               "\"rounds\": %d, \"mem_bytes\": {\"rows\": %lld, \"levels\": %lld, \"clears\": %lld, \"groups\": %lld}, \"modes\": {",
               path, (long long)NROWS, (long long)aura_replay_groups(R), (long long)NBLK, aura_simd(), rounds,
               (long long)mem_rows, (long long)mem_levels, (long long)mem_clears, (long long)(8 * aura_replay_groups(R)));
        int first = 1;
        for (int m = 0; m < NMODES; m++) {
            if (SKIP_MODE(m)) continue;
            const double n = (double)(m == M_DBN_PLAIN || m == M_DBN_FAST ? d.n : NROWS);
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
