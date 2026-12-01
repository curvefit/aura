/* Realistic replay scenarios for an order-book file: Aura's replay arrays and DBN records (the plain and the
 * optimised loop of bench/replay.c), user-space cycles, instructions, branch misses and cache misses per update row
 * from perf_event_open, one pinned thread, files in RAM. Nothing here is added to the "best case" numbers of
 * bench/book_step.c: every scenario is its own line.
 *
 *   s1 best case     arrays in RAM, one book, the answers consumed while hot (a 4,096 row buffer reused)
 *   s2 full output   the best bid and ask (index or price tick, and size) written for every update into full-length
 *                    arrays in RAM and not read again
 *   s3 strategy      the update's timestamp is read, the spread and the sizes at both bests decide a data-dependent
 *                    branch, a counter moves and a 64 KB state array is touched at a data-dependent place per update
 *                    (the same strategy code for every format; see STRAT)
 *   s4 one pass      file to replayed, end to end: whole-file decode then replay, Aura block by block (decode a
 *                    block, replay it, the next block), DBN+zstd decompress then replay
 *   s5 decode once   decode, then replay 10 times: cycles per update row per pass of the whole
 *   s6 many books    K = 1, 8, 64 copies of the same day as K symbols, their updates interleaved by group (Aura) or
 *                    message (DBN) in round robin, each with its own book state
 * Scenario 3's variants c, d and f also run through the library calls for backtest logic (docs/replay.md):
 * aura_replay_book_messages (the top once per message), aura_replay_book_changes (the rows that changed the top)
 * and aura_replay_book_at (the top at a list of times), next to the caller-side loops they replace ("aura_lib"
 * lines). Scenario 6 with offsets also runs two merged forms of the K symbols' updates (see s6 below).
 *
 * Build and run: bench/replay_scenarios.py. Aura rows: the file's update rows; DBN: the order-by-order records that
 * are not clear ('R') records. The loops for s3 and s6 that this file holds itself are the inline aura_step (Aura),
 * the plain loop's own book (replay.c apply) and the optimised loop's slot arithmetic in its scalar form
 * (no 8-record batch; the batch cannot call a strategy between two records). Unit throughout: per update row.
 */
#include "replay.c" /* Cfg, Book, apply, replay_mbo, replay_mbo_fast, FSPAN, fx_slot */

#include <stdio.h>
#include <zstd.h>

#include "aura.h"

#define RING 4096
#define NREP 10 /* s5: replays per decode */

static void *xal(size_t n) {
    void *p = aligned_alloc(64, (n + 127) / 64 * 64);
    if (!p) { fprintf(stderr, "out of memory (%zu bytes)\n", n); exit(2); }
    memset(p, 0, (n + 127) / 64 * 64);
    return p;
}
static i64 gcd64(i64 a, i64 b) { if (a < 0) a = -a; if (b < 0) b = -b; while (b) { i64 t = a % b; a = b; b = t; } return a; }
static int cmp_u64(const void *a, const void *b) { uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return x < y ? -1 : x > y; }

/* ---- counters: cycles, instructions, branch misses, cache misses (the generic hardware event) --------------------- */
static int pfd[4] = {-1, -1, -1, -1};
static int have_cm;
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
    { /* last-level cache read misses, its own event: in the group it could keep the group from being scheduled */
        struct perf_event_attr a;
        memset(&a, 0, sizeof a);
        a.type = PERF_TYPE_HW_CACHE; a.size = sizeof a; a.disabled = 1; a.exclude_kernel = 1; a.exclude_hv = 1;
        a.config = PERF_COUNT_HW_CACHE_LL | (PERF_COUNT_HW_CACHE_OP_READ << 8) | ((uint64_t)PERF_COUNT_HW_CACHE_RESULT_MISS << 16);
        pfd[3] = (int)syscall(SYS_perf_event_open, &a, 0, -1, -1, 0);
    }
    have_cm = pfd[3] >= 0;
    return (pfd[1] < 0 || pfd[2] < 0) ? -1 : 0;
}
static void pc_start(void) {
    ioctl(pfd[0], PERF_EVENT_IOC_RESET, PERF_IOC_FLAG_GROUP);
    if (have_cm) ioctl(pfd[3], PERF_EVENT_IOC_RESET, 0);
    ioctl(pfd[0], PERF_EVENT_IOC_ENABLE, PERF_IOC_FLAG_GROUP);
    if (have_cm) ioctl(pfd[3], PERF_EVENT_IOC_ENABLE, 0);
}
static void pc_stop(uint64_t out[4]) {
    ioctl(pfd[0], PERF_EVENT_IOC_DISABLE, PERF_IOC_FLAG_GROUP);
    if (have_cm) ioctl(pfd[3], PERF_EVENT_IOC_DISABLE, 0);
    uint64_t b[4] = {0};
    out[0] = out[1] = out[2] = out[3] = 0;
    if (read(pfd[0], b, sizeof b) > 0) for (uint64_t i = 0; i < b[0] && i < 3; i++) out[i] = b[1 + i];
    if (have_cm && read(pfd[3], &out[3], 8) != 8) out[3] = 0;
}

/* ---- data ---------------------------------------------------------------------------------------------------------- */
static AuraFile *F;
static const AuraReplay *R;
static const int64_t *grows;
static const int64_t *gts; /* the time column of the groups (one per message), in the file's unit */
static int64_t NBLK, NROWS, NGROUPS, MAXL, TICK;
static uint32_t *bk32;
static uint32_t *ring_b, *ring_a;
static void *ring_q0, *ring_q1;
static const uint8_t *drec;
static i64 dn, dupd, dmsgs;
static Cfg dcfg;
static uint8_t *zbuf; static size_t zlen; /* the .dbn.zst file's bytes */
static size_t dbn_head;                   /* bytes before the records in the decompressed stream */
static uint8_t *dec_out;                  /* decompression target (as large as the .dbn file) */
static size_t dec_cap;

/* ---- the strategy (same code for every format) --------------------------------------------------------------------- */
typedef struct { uint64_t st[8192]; int64_t cnt; uint64_t tx; } Strat; /* 64 KB state */
/* ok: both sides rest. w: spread in the format's price unit, t1: one tick in that unit. bsz/asz: sizes at the bests
   (any common scale: only ratios are used). n: the update row's number. tsv: the update's timestamp. */
static inline void strat(Strat *S, int ok, int64_t w, int64_t t1, int64_t bsz, int64_t asz, uint64_t n, uint64_t tsv) {
    S->tx ^= tsv;
    const uint32_t pos = (uint32_t)((uint32_t)n * 0x9E3779B1u) >> 19; /* 13 bits: 8,192 x 8 bytes = 64 KB */
    if (ok) {
        const int k = (w > t1) + (w > 2 * t1) + (w > 3 * t1);
        const int64_t th = 4 + 2 * k; /* the threshold moves with the spread */
        if (bsz * 4 > asz * th) { S->cnt++; S->st[pos] += 3; }
        else if (asz * 4 > bsz * th) { S->cnt--; S->st[pos ^ 0x5A5] += 1; }
        else S->st[pos] += 1;
    }
}
static uint64_t strat_sum(const Strat *S) { uint64_t t = 0; for (int i = 0; i < 8192; i++) t += S->st[i]; return t ^ (uint64_t)S->cnt * 1000003u; }

/* ---- Aura loops: one block by group, the strategy after every update row ------------------------------------------- */
#define GROUP_LOOP(STATE_T, START, CLEAR, BOOK, IX_T, SZ_T, AFTER_ROW)                                              \
    do {                                                                                                            \
        STATE_T s = START(o, BOOK);                                                                                 \
        const IX_T *ix = (const IX_T *)o->index;                                                                    \
        const SZ_T *sz = (const SZ_T *)o->size;                                                                     \
        const int64_t *gr = grows + o->group0;                                                                      \
        int64_t row = 0, ci = 0;                                                                                    \
        for (int64_t g = 0; g < o->groups; g++) {                                                                   \
            const int64_t gend = row + gr[g];                                                                       \
            const uint64_t tsv = gts ? (uint64_t)gts[o->group0 + g] : 0; (void)tsv;                                 \
            for (; row < gend; row++) { AFTER_ROW; }                                                                \
            const int64_t c0 = ci;                                                                                  \
            while (ci < o->clears && o->clear_group[ci] == (uint32_t)g) ci++;                                       \
            if (ci > c0) s = CLEAR(s, o->clear_index + c0, ci - c0);                                                \
        }                                                                                                           \
    } while (0)
#define GROUP_ANY(STEP32, STEP64)                                                                                   \
    do {                                                                                                            \
        if (o->size_width == 32) {                                                                                  \
            if (o->index_width == 16) GROUP_LOOP(AuraStep, aura_step_start, aura_step_clear, bk32, uint16_t, uint32_t, STEP32); \
            else GROUP_LOOP(AuraStep, aura_step_start, aura_step_clear, bk32, uint32_t, uint32_t, STEP32);          \
        } else {                                                                                                    \
            if (o->index_width == 16) GROUP_LOOP(AuraStep64, aura_step64_start, aura_step64_clear, bk64, uint16_t, int64_t, STEP64); \
            else GROUP_LOOP(AuraStep64, aura_step64_start, aura_step64_clear, bk64, uint32_t, int64_t, STEP64);     \
        }                                                                                                           \
    } while (0)
static int64_t *bk64;

static Strat SA, SD, SF; /* the strategy states of the three formats (Aura, DBN plain, DBN optimised) */
static uint64_t run_aura_strategy(void) {
    memset(&SA, 0, sizeof SA);
    uint64_t n = 0;
#define AFTER(S, STEPCALL)                                                                                          \
    (STEPCALL, strat(&SA, S.bid < S.bid_levels && S.ask < S.levels,                                                 \
                     S.bid < S.bid_levels && S.ask < S.levels ? o->price[S.ask] - o->price[S.bid] : 0, TICK,        \
                     S.bid_size, S.ask_size, n++, tsv))
    for (int64_t b = 0; b < NBLK; b++) {
        const AuraReplayBlock *o = aura_replay_block(R, b);
        GROUP_ANY(AFTER(s, aura_step(&s, ix[row], sz[row])), AFTER(s, aura_step64(&s, ix[row], sz[row])));
    }
    return strat_sum(&SA);
}

/* ---- DBN loops with the strategy ----------------------------------------------------------------------------------- */
static uint64_t run_dbn_plain_strategy(void) {
    memset(&SD, 0, sizeof SD);
    Book b;
    if (book_init(&b, &dcfg)) exit(2);
    uint64_t n = 0;
    for (i64 i = 0; i < dn; i++) {
        const uint8_t *r = drec + i * 56;
        if (r[38] == 'R') { book_clear(&b); continue; }
        i64 p; uint32_t sz; uint64_t ts;
        memcpy(&p, r + 24, 8); memcpy(&sz, r + 32, 4); memcpy(&ts, r + 8, 8);
        apply(&b, r[39] == 'A', idx_i(&dcfg, p), (i64)sz);
        const i64 b0 = b.best[0], b1 = b.best[1];
        const int ok = b0 >= 0 && b1 < dcfg.span;
        strat(&SD, ok, ok ? b1 - b0 : 0, 1, ok ? b.q[0][b0] : 0, ok ? b.q[1][b1] : 0, n++, ts);
    }
    book_free(&b);
    return strat_sum(&SD);
}

/* the optimised loop's state and one record, scalar (slot arithmetic of replay_mbo_fast, no side branch) */
typedef struct { uint32_t *book; uint32_t best[2]; } Fx;
static i64 fx_pmin; static int fx_sh; static uint64_t fx_inv; static uint32_t fx_span;
static int fx_init(void) {
    if (dcfg.span >= FSPAN) return -1;
    fx_span = (uint32_t)dcfg.span;
    i64 tick = llround(1.0 / dcfg.inv_tick_i);
    fx_sh = __builtin_ctzll((unsigned long long)tick);
    uint64_t odd = (uint64_t)tick >> fx_sh;
    fx_inv = odd;
    for (int i = 0; i < 6; i++) fx_inv *= 2 - odd * fx_inv;
    fx_pmin = dcfg.pmin_i;
    return 0;
}
static inline void fx_new(Fx *f) { f->book = xal(2 * FSPAN * 4); f->best[0] = f->best[1] = fx_span; }
static inline void fx_rec(Fx *f, const uint8_t *r) {
    if (r[38] == 'R') { memset(f->book, 0, 2 * FSPAN * 4); f->best[0] = f->best[1] = fx_span; return; }
    uint32_t v;
    memcpy(&v, r + 32, 4);
    const uint32_t x = fx_slot(r, fx_pmin, fx_sh, fx_inv, fx_span, (uint32_t)(r[39] == 'A'));
    const uint32_t s = x >> 15, k = x & 0x7FFF, cur = f->best[s];
    f->book[x] = v;
    if ((k < cur && v) || (k == cur && !v)) {
        uint32_t nb = k;
        if (!v) { const uint32_t *zs = f->book + (s << 15); nb = k + 1; while (nb < fx_span && !zs[nb]) nb++; }
        f->best[s] = nb;
    }
}
static uint64_t run_dbn_fast_strategy(void) {
    memset(&SF, 0, sizeof SF);
    Fx f; fx_new(&f);
    uint64_t n = 0;
    for (i64 i = 0; i < dn; i++) {
        const uint8_t *r = drec + i * 56;
        fx_rec(&f, r);
        if (r[38] == 'R') continue;
        uint64_t ts; memcpy(&ts, r + 8, 8);
        const uint32_t b0 = f.best[0], b1 = f.best[1];
        const int ok = b0 < fx_span && b1 < fx_span;
        strat(&SF, ok, ok ? (i64)b1 - (i64)(fx_span - 1 - b0) : 0, 1, ok ? f.book[b0] : 0, ok ? f.book[FSPAN + b1] : 0, n++, ts);
    }
    free(f.book);
    return strat_sum(&SF);
}

/* ---- s1/s2 for Aura: the batched call -------------------------------------------------------------------------------- */
static uint64_t aura_batched_ring(const AuraReplay *r) {
    AuraReplayBook *bk = NULL;
    if (aura_replay_book_open(r, &bk)) exit(3);
    uint64_t acc = 0;
    for (;;) {
        int64_t got = aura_replay_book_rows(bk, RING, ring_b, ring_a, ring_q0, ring_q1);
        if (got <= 0) break;
        acc += ring_b[got - 1];
    }
    aura_replay_book_close(bk);
    return acc;
}
static uint32_t *fo_b, *fo_a; static void *fo_q0, *fo_q1;
static uint64_t aura_batched_full(void) {
    AuraReplayBook *bk = NULL;
    if (aura_replay_book_open(R, &bk)) exit(3);
    int64_t at = 0;
    uint64_t acc = 0;
    for (;;) {
        /* sizes in the block's width: one block at a time, the call never crosses a block */
        const int64_t want = NROWS - at < (1 << 20) ? NROWS - at : (1 << 20);
        if (want <= 0) break;
        int64_t got = aura_replay_book_rows(bk, want, fo_b + at, fo_a + at, (uint8_t *)fo_q0 + at * 8, (uint8_t *)fo_q1 + at * 8);
        if (got <= 0) break;
        at += got;
    }
    acc = fo_b[at ? at - 1 : 0];
    aura_replay_book_close(bk);
    return acc;
}

/* ---- s4: one pass from the file ---------------------------------------------------------------------------------------- */
static uint64_t aura_whole_then_replay(void) {
    AuraReplay *r = NULL;
    if (aura_file_read_replay(F, 0, aura_file_num_blocks(F), 1, 0, 0, &r)) exit(3);
    uint64_t acc = aura_batched_ring(r);
    aura_replay_free(r);
    return acc;
}
static uint64_t aura_block_by_block(void) {
    uint64_t acc = 0;
    for (int64_t b = 0; b < aura_file_num_blocks(F); b++) {
        AuraReplay *r = NULL;
        if (aura_file_read_replay(F, b, b + 1, 1, 0, 0, &r)) exit(3);
        acc += aura_batched_ring(r);
        aura_replay_free(r);
    }
    return acc;
}
static size_t unzstd(void) {
    ZSTD_DCtx *dc = ZSTD_createDCtx();
    ZSTD_inBuffer in = {zbuf, zlen, 0};
    ZSTD_outBuffer out = {dec_out, dec_cap, 0};
    while (in.pos < in.size) {
        size_t rc = ZSTD_decompressStream(dc, &out, &in);
        if (ZSTD_isError(rc)) { fprintf(stderr, "zstd: %s\n", ZSTD_getErrorName(rc)); exit(3); }
        if (rc == 0 && in.pos == in.size) break;
    }
    ZSTD_freeDCtx(dc);
    return out.pos;
}
static i64 *full_out[4]; /* full-length answer arrays of the DBN loops (s2), made before any timing */
static i64 dbn_replay_plain(const uint8_t *rec, i64 n, i64 chunk) {
    Cfg c = dcfg; c.chunk = chunk; c.K = 1; c.limit = 0;
    if (chunk > RING) for (int k = 0; k < 4; k++) c.out[k] = full_out[k];
    i64 st[2];
    if (replay_mbo(&c, rec, n, st)) exit(3);
    return st[0];
}
static i64 dbn_replay_fast(const uint8_t *rec, i64 n, i64 chunk) {
    Cfg c = dcfg; c.chunk = chunk; c.K = 1; c.limit = 0;
    if (chunk > RING) for (int k = 0; k < 4; k++) c.out[k] = full_out[k];
    i64 st[2];
    if (replay_mbo_fast(&c, rec, n, st)) exit(3);
    return st[0];
}
static uint64_t dbn_zst_then_replay(int fast) {
    size_t got = unzstd();
    const uint8_t *rec = dec_out + dbn_head;
    return (uint64_t)(fast ? dbn_replay_fast(rec, (i64)((got - dbn_head) / 56), RING) : dbn_replay_plain(rec, (i64)((got - dbn_head) / 56), RING));
}

/* ---- s5: decode once, replay NREP times ------------------------------------------------------------------------------------ */
static uint64_t aura_decode_once_replay_n(void) {
    AuraReplay *r = NULL;
    if (aura_file_read_replay(F, 0, aura_file_num_blocks(F), 1, 0, 0, &r)) exit(3);
    uint64_t acc = 0;
    for (int i = 0; i < NREP; i++) acc += aura_batched_ring(r);
    aura_replay_free(r);
    return acc;
}
static uint64_t dbn_zst_decode_once_replay_n(int fast) {
    size_t got = unzstd();
    const uint8_t *rec = dec_out + dbn_head;
    uint64_t acc = 0;
    for (int i = 0; i < NREP; i++) acc += (uint64_t)(fast ? dbn_replay_fast(rec, (i64)((got - dbn_head) / 56), RING) : dbn_replay_plain(rec, (i64)((got - dbn_head) / 56), RING));
    return acc;
}
static uint64_t dbn_replay_n(int fast) {
    uint64_t acc = 0;
    for (int i = 0; i < NREP; i++) acc += (uint64_t)(fast ? dbn_replay_fast(drec, dn, RING) : dbn_replay_plain(drec, dn, RING));
    return acc;
}
static uint64_t dbn_plain_best(void) { return (uint64_t)dbn_replay_plain(drec, dn, RING); }
static uint64_t dbn_fast_best(void) { return (uint64_t)dbn_replay_fast(drec, dn, RING); }
static i64 FULLCH;
static uint64_t dbn_plain_full(void) { return (uint64_t)dbn_replay_plain(drec, dn, FULLCH); }
static uint64_t dbn_fast_full(void) { return (uint64_t)dbn_replay_fast(drec, dn, FULLCH); }

/* ---- s6: many books at once ---------------------------------------------------------------------------------------------------
 * K symbols, each replaying a window of W = ceil(U / 4) units of the same day (a unit is a group for Aura, a message for DBN)
 * with its own book. Two layouts:
 *   identical copies (flattering): every symbol starts at unit 0 and the symbols alternate in strict round robin, so the same
 *     update arrives K times in a row and the branch predictor and the caches learn it;
 *   offset copies: symbol k starts at unit floor(k * U / K) and wraps around the end of the day (a symbol's book at its
 *     start is rebuilt untimed: Aura applies the units of the block before it, DBN replays the messages before it), and the
 *     symbols' units are interleaved in a fixed pseudo-random order (a seeded xorshift stream, the same for every format
 *     whose window has the same length), so adjacent updates in the interleave are unrelated.
 * Check (untimed): the interleaved run's answers (sum over every row of ask - bid + bid size - ask size) must equal the sum
 * of the same symbols replayed one after another, which is the single-book run of each symbol's rows.
 * With offsets, four more forms of the same work (the measurement behind docs/replay.md, "Many symbols in one pass"):
 *   aura_prefetch                  the per-symbol arrays as above, with the books and rows of the message PF_AHEAD steps
 *                                  ahead in the schedule prefetched;
 *   aura_merged_rows               one stream of (symbol, index, size) records in schedule order, built once in memory
 *                                  (8 bytes a row), every record applied to its symbol's state in memory;
 *   aura_merged_messages(_prefetch) the same stream as two arrays (index, size) with one header per message (its rows),
 *                                  a message's rows applied with the symbol's state in registers; with the books of the
 *                                  message PF_AHEAD steps ahead prefetched;
 *   dbn_optimised_merged           the optimised DBN loop over the K symbols' records copied into one stream in schedule
 *                                  order (56 bytes a record; only while the stream is at most MERGED_DBN_MAX bytes).
 * The books' own state is reset from a saved copy before every timed round (untimed). */
#define MAXK 256
static int MK;
static int64_t MU_AURA, MU_DBN;
static const uint8_t *MSCHED; static int64_t MSTEPS;
static void (*g_prep)(void);

typedef struct { AuraStep s; const AuraReplayBlock *o; int64_t blk, g, row, ci; uint32_t *book; } ASym;
static ASym *asym, *ainit; static uint32_t **abook_w, **abook_i;
static inline uint64_t a_group(ASym *y) {
    const AuraReplayBlock *o = y->o;
    const uint16_t *ix = (const uint16_t *)o->index;
    const uint32_t *sz = (const uint32_t *)o->size;
    const int64_t gend = y->row + (grows + o->group0)[y->g];
    AuraStep s = y->s;
    uint64_t acc = 0;
    for (int64_t r = y->row; r < gend; r++) {
        aura_step(&s, ix[r], sz[r]);
        acc += (uint64_t)(s.ask - s.bid + s.bid_size - s.ask_size);
    }
    const int64_t c0 = y->ci;
    int64_t ci = c0;
    while (ci < o->clears && o->clear_group[ci] == (uint32_t)y->g) ci++;
    if (ci > c0) s = aura_step_clear(s, o->clear_index + c0, ci - c0);
    y->ci = ci; y->row = gend;
    if (++y->g == o->groups) { /* the next block (the day wraps) starts from its own starting book */
        y->blk = (y->blk + 1) % NBLK;
        y->o = aura_replay_block(R, y->blk);
        s = aura_step_start(y->o, y->book);
        y->g = y->row = y->ci = 0;
    }
    y->s = s;
    return acc;
}
static void a_setup(int K, const int64_t *start) { /* untimed: books at each symbol's start unit */
    for (int k = 0; k < K; k++) {
        ASym *y = &ainit[k];
        int64_t b = 0;
        while (b + 1 < NBLK && aura_replay_block(R, b + 1)->group0 <= start[k]) b++;
        y->book = abook_i[k]; y->blk = b; y->o = aura_replay_block(R, b); y->g = y->row = y->ci = 0;
        y->s = aura_step_start(y->o, y->book);
        for (int64_t t = start[k] - y->o->group0; t > 0; t--) (void)a_group(y);
    }
}
static int aK;
static void a_prep(void) {
    for (int k = 0; k < aK; k++) {
        asym[k] = ainit[k];
        asym[k].book = abook_w[k];
        memcpy(abook_w[k], abook_i[k], 4 * (size_t)(MAXL + 1));
        asym[k].s.book = abook_w[k];
    }
}
static uint64_t aura_many2(void) {
    uint64_t acc = 0;
    for (int64_t i = 0; i < MSTEPS; i++) acc += a_group(&asym[MSCHED[i]]);
    return acc;
}
/* How far ahead in the schedule the prefetching forms look: a load that misses to L3 or memory takes 50 to 100 cycles on
   this class of CPU and a message here is 6 rows of 5 to 30 cycles, so 4 messages are more than one miss. Not tuned. */
#define PF_AHEAD 4
static uint64_t aura_many2_pf(void) {
    uint64_t acc = 0;
    int64_t i = 0;
    for (; i + PF_AHEAD < MSTEPS; i++) {
        const ASym *y2 = &asym[MSCHED[i + PF_AHEAD]];
        __builtin_prefetch((const uint16_t *)y2->o->index + y2->row);
        __builtin_prefetch((const uint32_t *)y2->o->size + y2->row);
        __builtin_prefetch(y2->s.book + y2->s.bid);
        __builtin_prefetch(y2->s.book + y2->s.ask);
        acc += a_group(&asym[MSCHED[i]]);
    }
    for (; i < MSTEPS; i++) acc += a_group(&asym[MSCHED[i]]);
    return acc;
}
/* The merged forms: the K symbols' rows in schedule order, built once (untimed) from the symbols' start positions.
   A message with clears, and a message that ends its block, take the next entry of a small side list (the clears'
   indexes; the next block, whose book starts from its own starting book). */
typedef struct { const uint32_t *p; int64_t n; const AuraReplayBlock *o; } MCtl;
static uint64_t *mrec;   /* per row: symbol (8 bits), 0 (8 bits; not 0: take the next MCtl), index (16), size (32) */
static uint16_t *mix; static uint32_t *msz, *mhdr; /* per row: index, size; per message: rows, bit 30 clears, bit 31 block end */
static MCtl *mctl;
static int64_t mrec_n, mrows_n, mctl_n;
static void merged_build(int K, int records) {
    typedef struct { int64_t blk, g, row, ci; } Cur;
    Cur cur[MAXK];
    for (int pass = 0; pass < 2; pass++) {
        for (int k = 0; k < K; k++) cur[k] = (Cur){ainit[k].blk, ainit[k].g, ainit[k].row, ainit[k].ci};
        int64_t nr = 0, nc = 0, nrec = 0;
        for (int64_t i = 0; i < MSTEPS; i++) {
            const int k = MSCHED[i];
            Cur *c = &cur[k];
            const AuraReplayBlock *o = aura_replay_block(R, c->blk);
            const uint16_t *ix = (const uint16_t *)o->index;
            const uint32_t *sz = (const uint32_t *)o->size;
            const int64_t n = (grows + o->group0)[c->g];
            uint32_t flags = 0;
            if (pass) {
                if (records) for (int64_t r = 0; r < n; r++) mrec[nrec + r] = (uint64_t)k | (uint64_t)ix[c->row + r] << 16 | (uint64_t)sz[c->row + r] << 32;
                else for (int64_t r = 0; r < n; r++) { mix[nr + r] = ix[c->row + r]; msz[nr + r] = sz[c->row + r]; }
            }
            nr += n; nrec += n; c->row += n;
            const int64_t c0 = c->ci;
            while (c->ci < o->clears && o->clear_group[c->ci] == (uint32_t)c->g) c->ci++;
            if (c->ci > c0) {
                if (pass) { mctl[nc] = (MCtl){o->clear_index + c0, c->ci - c0, NULL}; if (records) mrec[nrec] = (uint64_t)k | 0x100; }
                nc++; nrec++; flags |= 1u << 30;
            }
            if (++c->g == o->groups) {
                c->blk = (c->blk + 1) % NBLK; c->g = c->row = c->ci = 0;
                if (pass) { mctl[nc] = (MCtl){NULL, 0, aura_replay_block(R, c->blk)}; if (records) mrec[nrec] = (uint64_t)k | 0x100; }
                nc++; nrec++; flags |= 1u << 31;
            }
            if (pass && !records) mhdr[i] = (uint32_t)n | flags;
        }
        if (!pass) {
            mrows_n = nr; mctl_n = nc; mrec_n = nrec;
            mctl = xal(sizeof(MCtl) * (size_t)(nc + 1));
            if (records) mrec = xal(8 * (size_t)(nrec + 1));
            else { mix = xal(2 * (size_t)(nr + 1)); msz = xal(4 * (size_t)(nr + 1)); mhdr = xal(4 * (size_t)(MSTEPS + 1)); }
        }
    }
}
static void merged_free(void) { free(mrec); free(mix); free(msz); free(mhdr); free(mctl); mrec = NULL; mix = NULL; msz = mhdr = NULL; mctl = NULL; }
static uint64_t aura_merged_rows(void) {
    uint64_t acc = 0;
    const MCtl *c = mctl;
    for (int64_t i = 0; i < mrec_n; i++) {
        const uint64_t r = mrec[i];
        ASym *y = &asym[r & 255];
        if (__builtin_expect((r & 0xFF00) != 0, 0)) {
            if (c->o) { y->o = c->o; y->s = aura_step_start(c->o, y->book); }
            else y->s = aura_step_clear(y->s, c->p, c->n);
            c++;
            continue;
        }
        aura_step(&y->s, (uint32_t)(r >> 16) & 0xFFFF, (uint32_t)(r >> 32));
        acc += (uint64_t)(y->s.ask - y->s.bid + y->s.bid_size - y->s.ask_size);
    }
    return acc;
}
static inline __attribute__((always_inline)) uint64_t aura_merged_msgs(const int pf) {
    uint64_t acc = 0;
    const MCtl *c = mctl;
    int64_t pos = 0;
    for (int64_t i = 0; i < MSTEPS; i++) {
        if (pf && i + PF_AHEAD < MSTEPS) {
            const ASym *y2 = &asym[MSCHED[i + PF_AHEAD]];
            __builtin_prefetch(y2->s.book + y2->s.bid);
            __builtin_prefetch(y2->s.book + y2->s.ask);
        }
        ASym *y = &asym[MSCHED[i]];
        const uint32_t h = mhdr[i];
        AuraStep s = y->s;
        for (const int64_t e = pos + (h & 0x3FFFFFFF); pos < e; pos++) {
            aura_step(&s, mix[pos], msz[pos]);
            acc += (uint64_t)(s.ask - s.bid + s.bid_size - s.ask_size);
        }
        if (__builtin_expect(h >> 30, 0)) {
            if (h & (1u << 30)) { s = aura_step_clear(s, c->p, c->n); c++; }
            if (h & (1u << 31)) { y->o = c->o; s = aura_step_start(c->o, y->book); c++; }
        }
        y->s = s;
    }
    return acc;
}
static uint64_t aura_merged_m(void) { return aura_merged_msgs(0); }
static uint64_t aura_merged_mp(void) { return aura_merged_msgs(1); }

typedef struct { Book b; i64 m; } PSym;
static PSym *psym; static i64 *pq_i[MAXK][2]; static i64 pbest_i[MAXK][2], pm_i[MAXK]; static int pK;
static i64 *msg_start; /* record index of each message start (dmsgs + 1 entries) */
static inline uint64_t p_msg(PSym *y) {
    Book *b = &y->b;
    uint64_t acc = 0;
    for (i64 j = msg_start[y->m]; j < msg_start[y->m + 1]; j++) {
        const uint8_t *r = drec + j * 56;
        if (r[38] == 'R') { book_clear(b); continue; }
        i64 p; uint32_t sz;
        memcpy(&p, r + 24, 8); memcpy(&sz, r + 32, 4);
        apply(b, r[39] == 'A', idx_i(&dcfg, p), (i64)sz);
        const i64 b0 = b->best[0], b1 = b->best[1];
        acc += (uint64_t)(b1 - b0) + (uint64_t)(b0 >= 0 ? b->q[0][b0] : 0) - (uint64_t)(b1 < dcfg.span ? b->q[1][b1] : 0);
    }
    if (++y->m == dmsgs) { y->m = 0; book_clear(b); }
    return acc;
}
static void p_setup(int K, const int64_t *start) {
    Book base;
    if (book_init(&base, &dcfg)) exit(2);
    i64 m = 0;
    for (int k = 0; k < K; k++) {
        while (m < start[k]) { PSym t = {base, m}; (void)p_msg(&t); base = t.b; m++; }
        for (int s2 = 0; s2 < 2; s2++) { memcpy(pq_i[k][s2], base.q[s2], 8 * (size_t)dcfg.span); pbest_i[k][s2] = base.best[s2]; }
        pm_i[k] = m;
    }
    book_free(&base);
}
static void p_prep(void) {
    for (int k = 0; k < pK; k++) {
        for (int s2 = 0; s2 < 2; s2++) { memcpy(psym[k].b.q[s2], pq_i[k][s2], 8 * (size_t)dcfg.span); psym[k].b.best[s2] = pbest_i[k][s2]; }
        psym[k].m = pm_i[k];
    }
}
static uint64_t plain_many2(void) {
    uint64_t acc = 0;
    for (int64_t i = 0; i < MSTEPS; i++) acc += p_msg(&psym[MSCHED[i]]);
    return acc;
}

typedef struct { Fx f; i64 m; } FSym;
static FSym *fsym; static uint32_t *fq_i[MAXK]; static uint32_t fbest_i[MAXK][2]; static i64 fm_i[MAXK]; static int fK;
static inline uint64_t f_msg(FSym *y) {
    Fx *f = &y->f;
    uint64_t acc = 0;
    for (i64 j = msg_start[y->m]; j < msg_start[y->m + 1]; j++) {
        const uint8_t *r = drec + j * 56;
        fx_rec(f, r);
        if (r[38] == 'R') continue;
        acc += (uint64_t)f->best[1] - f->best[0] + f->book[f->best[0]] - f->book[FSPAN + f->best[1]];
    }
    if (++y->m == dmsgs) { y->m = 0; memset(f->book, 0, 2 * FSPAN * 4); f->best[0] = f->best[1] = fx_span; }
    return acc;
}
static void f_setup(int K, const int64_t *start) {
    FSym base; fx_new(&base.f); base.m = 0;
    for (int k = 0; k < K; k++) {
        while (base.m < start[k]) { FSym t = base; (void)f_msg(&t); base = t; base.m = t.m; }
        memcpy(fq_i[k], base.f.book, 2 * FSPAN * 4);
        fbest_i[k][0] = base.f.best[0]; fbest_i[k][1] = base.f.best[1];
        fm_i[k] = base.m;
    }
    free(base.f.book);
}
static void f_prep(void) {
    for (int k = 0; k < fK; k++) { memcpy(fsym[k].f.book, fq_i[k], 2 * FSPAN * 4); fsym[k].f.best[0] = fbest_i[k][0]; fsym[k].f.best[1] = fbest_i[k][1]; fsym[k].m = fm_i[k]; }
}
static uint64_t fast_many2(void) {
    uint64_t acc = 0;
    for (int64_t i = 0; i < MSTEPS; i++) acc += f_msg(&fsym[MSCHED[i]]);
    return acc;
}
/* The same loop over one stream: the records of the scheduled messages copied in schedule order (untimed). The limit
   keeps the stream within this machine's free memory (4 GiB: 64 symbols of a 4-million-record day's quarter). */
#define MERGED_DBN_MAX (4ll << 30)
static uint8_t *mdrec; static uint32_t *mdcnt;
static int merged_dbn_build(int K) {
    i64 m[MAXK], total = 0;
    for (int pass = 0; pass < 2; pass++) {
        for (int k = 0; k < K; k++) m[k] = fm_i[k];
        i64 at = 0;
        for (int64_t i = 0; i < MSTEPS; i++) {
            const int k = MSCHED[i];
            const i64 n = msg_start[m[k] + 1] - msg_start[m[k]];
            if (pass) { memcpy(mdrec + at * 56, drec + msg_start[m[k]] * 56, (size_t)n * 56); mdcnt[i] = (uint32_t)n; }
            at += n;
            if (++m[k] == dmsgs) m[k] = 0;
        }
        if (!pass) {
            total = at;
            if (total * 56 > MERGED_DBN_MAX) return 0;
            mdrec = xal((size_t)total * 56 + 64); mdcnt = xal(4 * (size_t)MSTEPS + 4);
        }
    }
    return 1;
}
static uint64_t fast_merged(void) {
    uint64_t acc = 0;
    const uint8_t *r = mdrec;
    for (int64_t i = 0; i < MSTEPS; i++) {
        FSym *y = &fsym[MSCHED[i]];
        Fx *f = &y->f;
        for (const uint8_t *e = r + (size_t)mdcnt[i] * 56; r < e; r += 56) {
            fx_rec(f, r);
            if (r[38] == 'R') continue;
            acc += (uint64_t)f->best[1] - f->best[0] + f->book[f->best[0]] - f->book[FSPAN + f->best[1]];
        }
        if (++y->m == dmsgs) { y->m = 0; memset(f->book, 0, 2 * FSPAN * 4); f->best[0] = f->best[1] = fx_span; }
    }
    return acc;
}
/* the schedules */
static uint64_t rng_state;
static inline uint64_t xs(void) { rng_state ^= rng_state << 13; rng_state ^= rng_state >> 7; rng_state ^= rng_state << 17; return rng_state; }
static uint8_t *make_sched(int K, int64_t W, int kind) { /* 0 round robin, 1 pseudo-random, 2 one symbol after the other */
    uint8_t *sc = xal((size_t)(K * W) + 64);
    int64_t *rem = xal(8 * (size_t)K);
    for (int k = 0; k < K; k++) rem[k] = W;
    rng_state = 0x9E3779B97F4A7C15ull;
    for (int64_t i = 0; i < K * W; i++) {
        int k;
        if (kind == 0) k = (int)(i % K);
        else if (kind == 2) k = (int)(i / W);
        else { k = (int)(xs() % (uint64_t)K); while (!rem[k]) k = (k + 1) % K; rem[k]--; }
        sc[i] = (uint8_t)k;
    }
    free(rem);
    return sc;
}


/* ---- scenario 3, variants b, c, d (same strategy code as 3a; every loop also runs with the strategy call left out) -------------
 * mode 1: strategy after every update row (3a)     mode 2: once per message, at its last row (3c)
 * mode 3: only for rows after which the best bid level, best ask level or a size at the best differs from before the row (3d)
 * use = 0 leaves the strategy call out (the rest of the loop, including the compare of mode 3 and the consumption of the
 * answers, stays), so the difference of the two runs is the strategy's own cost.  16-bit indexes and 32-bit sizes only. */
static i64 chg_rows[3]; /* rows that changed the top: Aura step loop, DBN plain, DBN optimised (counted by the mode 3 runs) */
static i64 msgs_seen[3];

static inline __attribute__((always_inline)) uint64_t aura_loop(const int mode, const int use, Strat *S) {
    memset(S, 0, sizeof *S);
    uint64_t acc = 0, n = 0, msgs = 0, chg = 0;
    for (int64_t b = 0; b < NBLK; b++) {
        const AuraReplayBlock *o = aura_replay_block(R, b);
        AuraStep s = aura_step_start(o, bk32);
        const uint16_t *ix = (const uint16_t *)o->index;
        const uint32_t *sz = (const uint32_t *)o->size;
        const int64_t *gr = grows + o->group0;
        int64_t row = 0, ci = 0;
        int64_t pb = s.bid, pa = s.ask, pq0 = s.bid_size, pq1 = s.ask_size; /* the state before the block's first row */
        for (int64_t g = 0; g < o->groups; g++) {
            const uint64_t tsv = gts ? (uint64_t)gts[o->group0 + g] : 0;
            const int64_t gend = row + gr[g];
            for (; row < gend; row++) {
                aura_step(&s, ix[row], sz[row]);
                if (mode == 1) {
                    const int ok = s.bid < s.bid_levels && s.ask < s.levels;
                    if (use) strat(S, ok, ok ? o->price[s.ask] - o->price[s.bid] : 0, TICK, s.bid_size, s.ask_size, n, tsv);
                    acc += (uint64_t)(s.ask - s.bid + s.bid_size - s.ask_size);
                } else if (mode == 3) {
                    if (s.bid != pb || s.ask != pa || s.bid_size != pq0 || s.ask_size != pq1) {
                        pb = s.bid; pa = s.ask; pq0 = s.bid_size; pq1 = s.ask_size; chg++;
                        const int ok = s.bid < s.bid_levels && s.ask < s.levels;
                        if (use) strat(S, ok, ok ? o->price[s.ask] - o->price[s.bid] : 0, TICK, s.bid_size, s.ask_size, n, tsv);
                        acc += (uint64_t)(s.ask - s.bid + s.bid_size - s.ask_size);
                    }
                }
                n++;
            }
            const int64_t c0 = ci;
            while (ci < o->clears && o->clear_group[ci] == (uint32_t)g) ci++;
            if (ci > c0) s = aura_step_clear(s, o->clear_index + c0, ci - c0);
            if (mode == 2) {
                const int ok = s.bid < s.bid_levels && s.ask < s.levels;
                if (use) strat(S, ok, ok ? o->price[s.ask] - o->price[s.bid] : 0, TICK, s.bid_size, s.ask_size, msgs, tsv);
                acc += (uint64_t)(s.ask - s.bid + s.bid_size - s.ask_size);
                msgs++;
            }
        }
    }
    chg_rows[0] = (i64)chg; msgs_seen[0] = (i64)msgs;
    return use ? strat_sum(S) : acc;
}
static Strat S3A, S3B;
#define AURA_LOOP_FN(NAME, MODE, USE) static uint64_t NAME(void) { return aura_loop(MODE, USE, &S3A); }
AURA_LOOP_FN(a_m1_s, 1, 1) AURA_LOOP_FN(a_m1_n, 1, 0) AURA_LOOP_FN(a_m2_s, 2, 1) AURA_LOOP_FN(a_m2_n, 2, 0) AURA_LOOP_FN(a_m3_s, 3, 1) AURA_LOOP_FN(a_m3_n, 3, 0)

/* DBN plain loop's own book */
static inline __attribute__((always_inline)) uint64_t dbn_plain_loop(const int mode, const int use, Strat *S) {
    memset(S, 0, sizeof *S);
    Book b;
    if (book_init(&b, &dcfg)) exit(2);
    uint64_t acc = 0, n = 0, msgs = 0, chg = 0;
    i64 pb = -2, pa = -2, pq0 = 0, pq1 = 0;
    for (i64 i = 0; i < dn; i++) {
        const uint8_t *r = drec + i * 56;
        if (r[38] == 'R') { book_clear(&b); continue; }
        i64 p; uint32_t sz;
        memcpy(&p, r + 24, 8); memcpy(&sz, r + 32, 4);
        apply(&b, r[39] == 'A', idx_i(&dcfg, p), (i64)sz);
        const i64 b0 = b.best[0], b1 = b.best[1];
        const int ok = b0 >= 0 && b1 < dcfg.span;
        const i64 q0 = ok ? b.q[0][b0] : 0, q1 = ok ? b.q[1][b1] : 0;
        uint64_t ts = 0;
        if (mode == 1) {
            memcpy(&ts, r + 8, 8);
            if (use) strat(S, ok, ok ? b1 - b0 : 0, 1, q0, q1, n, ts);
            acc += (uint64_t)(b1 - b0 + q0 - q1);
        } else if (mode == 3) {
            if (b0 != pb || b1 != pa || q0 != pq0 || q1 != pq1) {
                pb = b0; pa = b1; pq0 = q0; pq1 = q1; chg++;
                memcpy(&ts, r + 8, 8);
                if (use) strat(S, ok, ok ? b1 - b0 : 0, 1, q0, q1, n, ts);
                acc += (uint64_t)(b1 - b0 + q0 - q1);
            }
        } else if (r[36] & 0x80) { /* mode 2: the last row of the message */
            memcpy(&ts, r + 8, 8);
            if (use) strat(S, ok, ok ? b1 - b0 : 0, 1, q0, q1, msgs, ts);
            acc += (uint64_t)(b1 - b0 + q0 - q1);
        }
        n++;
        msgs += (r[36] >> 7);
    }
    book_free(&b);
    chg_rows[1] = (i64)chg; msgs_seen[1] = (i64)msgs;
    return use ? strat_sum(S) : acc;
}
#define PLAIN_LOOP_FN(NAME, MODE, USE) static uint64_t NAME(void) { return dbn_plain_loop(MODE, USE, &S3B); }
PLAIN_LOOP_FN(p_m1_s, 1, 1) PLAIN_LOOP_FN(p_m1_n, 1, 0) PLAIN_LOOP_FN(p_m2_s, 2, 1) PLAIN_LOOP_FN(p_m2_n, 2, 0) PLAIN_LOOP_FN(p_m3_s, 3, 1) PLAIN_LOOP_FN(p_m3_n, 3, 0)

/* DBN optimised loop's slots, scalar form */
static inline __attribute__((always_inline)) uint64_t dbn_fx_loop(const int mode, const int use, Strat *S) {
    memset(S, 0, sizeof *S);
    Fx f; fx_new(&f);
    uint64_t acc = 0, n = 0, msgs = 0, chg = 0;
    uint32_t pb = 1u << 31, pa = 1u << 31; uint32_t pq0 = 0, pq1 = 0;
    for (i64 i = 0; i < dn; i++) {
        const uint8_t *r = drec + i * 56;
        fx_rec(&f, r);
        if (r[38] == 'R') continue;
        const uint32_t b0 = f.best[0], b1 = f.best[1];
        const int ok = b0 < fx_span && b1 < fx_span;
        const uint32_t q0 = f.book[b0], q1 = f.book[FSPAN + b1];
        uint64_t ts = 0;
        const i64 w = ok ? (i64)b1 - (i64)(fx_span - 1 - b0) : 0;
        if (mode == 1) {
            memcpy(&ts, r + 8, 8);
            if (use) strat(S, ok, w, 1, ok ? q0 : 0, ok ? q1 : 0, n, ts);
            acc += (uint64_t)b1 - b0 + q0 - q1;
        } else if (mode == 3) {
            if (b0 != pb || b1 != pa || q0 != pq0 || q1 != pq1) {
                pb = b0; pa = b1; pq0 = q0; pq1 = q1; chg++;
                memcpy(&ts, r + 8, 8);
                if (use) strat(S, ok, w, 1, ok ? q0 : 0, ok ? q1 : 0, n, ts);
                acc += (uint64_t)b1 - b0 + q0 - q1;
            }
        } else if (r[36] & 0x80) {
            memcpy(&ts, r + 8, 8);
            if (use) strat(S, ok, w, 1, ok ? q0 : 0, ok ? q1 : 0, msgs, ts);
            acc += (uint64_t)b1 - b0 + q0 - q1;
        }
        n++;
        msgs += (r[36] >> 7);
    }
    free(f.book);
    chg_rows[2] = (i64)chg; msgs_seen[2] = (i64)msgs;
    return use ? strat_sum(S) : acc;
}
static Strat S3C;
#define FX_LOOP_FN(NAME, MODE, USE) static uint64_t NAME(void) { return dbn_fx_loop(MODE, USE, &S3C); }
FX_LOOP_FN(f_m1_s, 1, 1) FX_LOOP_FN(f_m1_n, 1, 0) FX_LOOP_FN(f_m2_s, 2, 1) FX_LOOP_FN(f_m2_n, 2, 0) FX_LOOP_FN(f_m3_s, 3, 1) FX_LOOP_FN(f_m3_n, 3, 0)

/* 3b: batch, then the strategy over the answers. Aura: aura_replay_book_rows over 4,096 rows into the reused buffers. */
static uint8_t *chg_mask;
static inline __attribute__((always_inline)) uint64_t aura_batch_loop(const int use, const int topchg, Strat *S) {
    memset(S, 0, sizeof *S);
    AuraReplayBook *bk = NULL;
    if (aura_replay_book_open(R, &bk)) exit(3);
    uint64_t acc = 0, n = 0, chg = 0;
    for (int64_t b = 0; b < NBLK; b++) {
        const AuraReplayBlock *o = aura_replay_block(R, b);
        AuraStep s0 = aura_step_start(o, bk32); /* the answers' convention: bid_levels for an empty bid side */
        uint32_t pb = s0.bid < o->bid_levels ? (uint32_t)s0.bid : (uint32_t)o->bid_levels, pa = (uint32_t)s0.ask;
        uint32_t pq0 = (uint32_t)s0.bid_size, pq1 = (uint32_t)s0.ask_size;
        int64_t lr = 0, g = 0, gend = (grows + o->group0)[0];
        uint64_t tsv = gts ? (uint64_t)gts[o->group0] : 0;
        while (lr < o->rows) {
            const int64_t got = aura_replay_book_rows(bk, RING, ring_b, ring_a, ring_q0, ring_q1);
            if (got <= 0) exit(3);
            const uint32_t *q0 = (const uint32_t *)ring_q0, *q1 = (const uint32_t *)ring_q1;
            if (topchg) {
                chg_mask[0] = (uint8_t)((ring_b[0] != pb) | (ring_a[0] != pa) | (q0[0] != pq0) | (q1[0] != pq1));
                for (int64_t i = 1; i < got; i++)
                    chg_mask[i] = (uint8_t)((ring_b[i] != ring_b[i - 1]) | (ring_a[i] != ring_a[i - 1]) | (q0[i] != q0[i - 1]) | (q1[i] != q1[i - 1]));
                pb = ring_b[got - 1]; pa = ring_a[got - 1]; pq0 = q0[got - 1]; pq1 = q1[got - 1];
            }
            for (int64_t i = 0; i < got; i++, lr++) {
                while (lr >= gend) { g++; gend += (grows + o->group0)[g]; tsv = gts ? (uint64_t)gts[o->group0 + g] : 0; }
                if (topchg && !chg_mask[i]) { n++; continue; }
                chg += topchg;
                const int ok = ring_b[i] < o->bid_levels && ring_a[i] < o->levels;
                if (use) strat(S, ok, ok ? o->price[ring_a[i]] - o->price[ring_b[i]] : 0, TICK, q0[i], q1[i], n, tsv);
                acc += (uint64_t)ring_a[i] - ring_b[i] + q0[i] - q1[i];
                n++;
            }
        }
    }
    aura_replay_book_close(bk);
    chg_rows[0] = topchg ? (i64)chg : chg_rows[0];
    return use ? strat_sum(S) : acc;
}
#define ABATCH_FN(NAME, USE, TOP) static uint64_t NAME(void) { return aura_batch_loop(USE, TOP, &S3A); }
ABATCH_FN(ab_s, 1, 0) ABATCH_FN(ab_n, 0, 0) ABATCH_FN(abt_s, 1, 1) ABATCH_FN(abt_n, 0, 1)

/* ---- 3c, 3d and 3f through the library calls for backtest logic (docs/replay.md) ------------------------------------------------
 * The same strategy calls as the caller-side loops above, on the answers of one call per 4,096 messages, rows or asks:
 * 3c  aura_replay_book_messages: the top after every message; the message's time is the time column's entry
 * 3d  aura_replay_book_changes with the message of each listed row (its time without a walk over the group counts)
 * 3f  aura_replay_book_at on a buffer of 4,096 ask times, the answers of each call belonging to one block
 * 16-bit indexes and 32-bit sizes (3f: the call's sizes are 64-bit in every block). */
static uint32_t *lb_b, *lb_a, *lb_q0, *lb_q1, *lb_row, *lb_grp;
static int64_t *lb_w0, *lb_w1, *lb_t;
static i64 lib_chg, lib_msgs, lib_asks;
static inline __attribute__((always_inline)) uint64_t aura_lib_msgs(const int use, Strat *S) {
    memset(S, 0, sizeof *S);
    AuraReplayBook *bk = NULL;
    if (aura_replay_book_open(R, &bk)) exit(3);
    const AuraTops T = {lb_b, lb_a, lb_q0, lb_q1, NULL, NULL};
    uint64_t acc = 0, msgs = 0;
    for (int64_t b = 0; b < NBLK; b++) {
        const AuraReplayBlock *o = aura_replay_block(R, b);
        const int64_t *px = o->price, *ts = gts ? gts + o->group0 : NULL;
        const uint32_t nb = (uint32_t)o->bid_levels, nt = (uint32_t)o->levels;
        for (int64_t g = 0; g < o->groups;) {
            const int64_t got = aura_replay_book_messages(bk, o->groups - g < RING ? o->groups - g : RING, &T, NULL);
            if (got <= 0) exit(3);
            for (int64_t i = 0; i < got; i++) {
                const int ok = lb_b[i] < nb && lb_a[i] < nt;
                if (use) strat(S, ok, ok ? px[lb_a[i]] - px[lb_b[i]] : 0, TICK, lb_q0[i], lb_q1[i], msgs, ts ? (uint64_t)ts[g + i] : 0);
                acc += (uint64_t)lb_a[i] - lb_b[i] + lb_q0[i] - lb_q1[i];
                msgs++;
            }
            g += got;
        }
    }
    aura_replay_book_close(bk);
    lib_msgs = (i64)msgs;
    return use ? strat_sum(S) : acc;
}
static inline __attribute__((always_inline)) uint64_t aura_lib_changes(const int use, Strat *S) {
    memset(S, 0, sizeof *S);
    AuraReplayBook *bk = NULL;
    if (aura_replay_book_open(R, &bk)) exit(3);
    const AuraTops T = {lb_b, lb_a, lb_q0, lb_q1, NULL, NULL};
    uint64_t acc = 0, chg = 0;
    for (int64_t b = 0; b < NBLK; b++) {
        const AuraReplayBlock *o = aura_replay_block(R, b);
        const int64_t *px = o->price, *ts = gts ? gts + o->group0 : NULL;
        const uint32_t nb = (uint32_t)o->bid_levels, nt = (uint32_t)o->levels;
        for (int64_t lr = 0; lr < o->rows;) {
            int64_t k = 0;
            const int64_t got = aura_replay_book_changes(bk, RING, 0, &T, lb_row, lb_grp, &k);
            if (got <= 0) exit(3);
            for (int64_t i = 0; i < k; i++) {
                const int ok = lb_b[i] < nb && lb_a[i] < nt;
                if (use) strat(S, ok, ok ? px[lb_a[i]] - px[lb_b[i]] : 0, TICK, lb_q0[i], lb_q1[i], (uint64_t)(o->row0 + lb_row[i]), ts ? (uint64_t)ts[lb_grp[i]] : 0);
                acc += (uint64_t)lb_a[i] - lb_b[i] + lb_q0[i] - lb_q1[i];
            }
            chg += (uint64_t)k;
            lr += got;
        }
    }
    aura_replay_book_close(bk);
    lib_chg = (i64)chg;
    return use ? strat_sum(S) : acc;
}
static Strat S3L;
static uint64_t lm_s(void) { return aura_lib_msgs(1, &S3L); }
static uint64_t lm_n(void) { return aura_lib_msgs(0, &S3L); }
static uint64_t lc_s(void) { return aura_lib_changes(1, &S3L); }
static uint64_t lc_n(void) { return aura_lib_changes(0, &S3L); }

/* DBN: the optimised 8-record loop (a resumable copy of replay_mbo_fast that writes an answer for every record) into a
 * 4,096 record ring, then the strategy over the ring */
static uint32_t (*fxo)[4];
static void fxb_run(Fx *f, const uint8_t *rec, i64 n) {
    const uint32_t span = fx_span;
    uint32_t *book = f->book, best[2] = {f->best[0], f->best[1]};
    const __m256i lo15 = _mm256_set1_epi32(0x7FFF), zero = _mm256_setzero_si256();
#define FB_EMIT(J, ISR) do { fxo[J][0] = best[0] | ((ISR) ? 0x80000000u : 0); fxo[J][1] = book[best[0]]; fxo[J][2] = best[1]; fxo[J][3] = book[FSPAN + best[1]]; } while (0)
#define FB_ONE(J, R, X, V)                                                                                           \
    do {                                                                                                             \
        if ((R)[38] == 'R') { memset(book, 0, 2 * FSPAN * 4); best[0] = best[1] = span; FB_EMIT(J, 1); }            \
        else {                                                                                                       \
            uint32_t x_ = (X), v_ = (V), s_ = x_ >> 15, k_ = x_ & 0x7FFF, cur_ = best[s_];                           \
            book[x_] = v_;                                                                                           \
            if ((k_ < cur_ && v_) || (k_ == cur_ && !v_)) {                                                          \
                uint32_t nb_ = k_;                                                                                   \
                if (!v_) { const uint32_t *zs_ = book + (s_ << 15); nb_ = k_ + 1; while (nb_ < span && !zs_[nb_]) nb_++; } \
                best[s_] = nb_;                                                                                      \
            }                                                                                                        \
            FB_EMIT(J, 0);                                                                                           \
        }                                                                                                            \
    } while (0)
    i64 i = 0;
    for (; i + 8 <= n; i += 8) {
        uint32_t xs8[8], vs[8], clr = 0;
        for (int j = 0; j < 8; j++) {
            const uint8_t *r = rec + (i + j) * 56;
            xs8[j] = fx_slot(r, fx_pmin, fx_sh, fx_inv, span, (uint32_t)(r[39] == 'A'));
            memcpy(&vs[j], r + 32, 4);
            clr |= (uint32_t)(r[38] == 'R');
        }
        __m256i x = _mm256_loadu_si256((const __m256i *)xs8), v = _mm256_loadu_si256((const __m256i *)vs);
        __m256i k = _mm256_and_si256(x, lo15);
        __m256i sm = _mm256_srai_epi32(_mm256_slli_epi32(x, 16), 31);
        __m256i cur = _mm256_blendv_epi8(_mm256_set1_epi32((int)best[0]), _mm256_set1_epi32((int)best[1]), sm);
        __m256i vz = _mm256_cmpeq_epi32(v, zero);
        __m256i hit = _mm256_or_si256(_mm256_andnot_si256(vz, _mm256_cmpgt_epi32(cur, k)), _mm256_and_si256(vz, _mm256_cmpeq_epi32(cur, k)));
        if (__builtin_expect(_mm256_testz_si256(hit, hit) && !clr, 1)) {
            for (int j = 0; j < 8; j++) { book[xs8[j]] = vs[j]; FB_EMIT(i + j, 0); }
        } else {
            for (int j = 0; j < 8; j++) FB_ONE(i + j, rec + (i + j) * 56, xs8[j], vs[j]);
        }
    }
    for (; i < n; i++) {
        const uint8_t *r = rec + i * 56;
        uint32_t x = fx_slot(r, fx_pmin, fx_sh, fx_inv, span, (uint32_t)(r[39] == 'A')), v;
        memcpy(&v, r + 32, 4);
        FB_ONE(i, r, x, v);
    }
    f->best[0] = best[0]; f->best[1] = best[1];
}
static inline __attribute__((always_inline)) uint64_t dbn_fxbatch_loop(const int use, Strat *S) {
    memset(S, 0, sizeof *S);
    Fx f; fx_new(&f);
    uint64_t acc = 0, n = 0;
    for (i64 i = 0; i < dn; i += RING) {
        const i64 c = dn - i < RING ? dn - i : RING;
        fxb_run(&f, drec + i * 56, c);
        for (i64 j = 0; j < c; j++) {
            if (fxo[j][0] >> 31) continue;
            const uint32_t b0 = fxo[j][0], b1 = fxo[j][2], q0 = fxo[j][1], q1 = fxo[j][3];
            const int ok = b0 < fx_span && b1 < fx_span;
            if (use) {
                uint64_t ts; memcpy(&ts, drec + (i + j) * 56 + 8, 8);
                strat(S, ok, ok ? (i64)b1 - (i64)(fx_span - 1 - b0) : 0, 1, ok ? q0 : 0, ok ? q1 : 0, n, ts);
            }
            acc += (uint64_t)b1 - b0 + q0 - q1;
            n++;
        }
    }
    free(f.book);
    return use ? strat_sum(S) : acc;
}
static uint64_t fb_s(void) { return dbn_fxbatch_loop(1, &S3C); }
static uint64_t fb_n(void) { return dbn_fxbatch_loop(0, &S3C); }


/* ---- 3e: the strategy's condition for a whole buffer without branches, then only the rows that matter ---------------------
 * The condition of strat(): both sides rest; k from the spread; A: bid size * 4 > ask size * (4 + 2k); B: the same the other
 * way; neither: otherwise. Three byte masks per buffer (0 / 0xFF), packed into 64-bit words with movemask, then the set bits
 * are walked with ctz. (i) the rows with neither outcome also do their `st[pos] += 1` in a branch-free loop (the same result
 * as 3a); (ii) those rows are skipped (a lighter strategy that acts on triggers only: its own checksum). */
static uint8_t mA[RING] __attribute__((aligned(32))), mB[RING] __attribute__((aligned(32))), mK[RING] __attribute__((aligned(32)));
static uint64_t wA[RING / 64], wB[RING / 64];
static i64 trig_rows, ok_rows;
static inline uint32_t pos_of(uint64_t n) { return (uint32_t)((uint32_t)n * 0x9E3779B1u) >> 19; }
static inline void pack_masks(int64_t got) {
    const int64_t words = (got + 63) / 64;
    for (int64_t i = got; i < words * 64; i++) mA[i] = mB[i] = 0; /* the tail of the last word */
    for (int64_t w = 0; w < words; w++) {
        const __m256i *a = (const __m256i *)(mA + w * 64), *b = (const __m256i *)(mB + w * 64);
        wA[w] = (uint64_t)(uint32_t)_mm256_movemask_epi8(_mm256_load_si256(a)) | ((uint64_t)(uint32_t)_mm256_movemask_epi8(_mm256_load_si256(a + 1)) << 32);
        wB[w] = (uint64_t)(uint32_t)_mm256_movemask_epi8(_mm256_load_si256(b)) | ((uint64_t)(uint32_t)_mm256_movemask_epi8(_mm256_load_si256(b + 1)) << 32);
    }
}
static inline void visit_masks(Strat *S, int64_t got, uint64_t n0, const int exact) {
    pack_masks(got);
    const int64_t words = (got + 63) / 64;
    for (int64_t w = 0; w < words; w++) {
        for (uint64_t m = wA[w]; m; m &= m - 1) { S->cnt++; S->st[pos_of(n0 + (uint64_t)(w * 64 + __builtin_ctzll(m)))] += 3; }
        for (uint64_t m = wB[w]; m; m &= m - 1) { S->cnt--; S->st[pos_of(n0 + (uint64_t)(w * 64 + __builtin_ctzll(m))) ^ 0x5A5] += 1; }
    }
    if (exact) for (int64_t i = 0; i < got; i++) S->st[pos_of(n0 + (uint64_t)i)] += (uint64_t)(mK[i] & ~mA[i] & ~mB[i] & 1); /* neither rows: branch free */
    for (int64_t i = 0; i < got; i++) { trig_rows += (mA[i] | mB[i]) & 1; ok_rows += mK[i] & 1; }
}
/* Aura: indexes and sizes from the batched call's buffers, prices by a table lookup (gather) */
__attribute__((optimize("O3"))) static void a_mask(const AuraReplayBlock *o, int64_t got, const uint32_t *b, const uint32_t *a, const uint32_t *q0, const uint32_t *q1) {
    const int64_t *price = o->price;
    const uint32_t bl = (uint32_t)o->bid_levels, lv = (uint32_t)o->levels;
    const int64_t t1 = TICK;
    for (int64_t i = 0; i < got; i++) {
        const int ok = (b[i] < bl) & (a[i] < lv);
        const uint32_t ib = ok ? b[i] : 0, ia = ok ? a[i] : 0;
        const int64_t w = price[ia] - price[ib];
        const int64_t k = (w > t1) + (w > 2 * t1) + (w > 3 * t1);
        const int64_t th = 4 + 2 * k;
        const int64_t bs = (int64_t)q0[i] * 4, as = (int64_t)q1[i] * 4;
        const int64_t A = bs > (int64_t)q1[i] * th, B = as > (int64_t)q0[i] * th;
        mK[i] = (uint8_t)-ok; mA[i] = (uint8_t)-(ok & A); mB[i] = (uint8_t)-(ok & !A & B);
    }
}
static inline __attribute__((always_inline)) uint64_t aura_mask_loop(const int exact, Strat *S) {
    memset(S, 0, sizeof *S);
    trig_rows = ok_rows = 0;
    AuraReplayBook *bk = NULL;
    if (aura_replay_book_open(R, &bk)) exit(3);
    uint64_t n = 0, tx = 0;
    for (int64_t b = 0; b < NBLK; b++) {
        const AuraReplayBlock *o = aura_replay_block(R, b);
        int64_t lr = 0, g = 0, gend = (grows + o->group0)[0];
        while (lr < o->rows) {
            const int64_t got = aura_replay_book_rows(bk, RING, ring_b, ring_a, ring_q0, ring_q1);
            if (got <= 0) exit(3);
            a_mask(o, got, ring_b, ring_a, (const uint32_t *)ring_q0, (const uint32_t *)ring_q1);
            visit_masks(S, got, n, exact);
            /* the time column once per group the buffer covers (read as stored: one value per message) */
            for (int64_t r = lr, end = lr + got; r < end;) {
                while (r >= gend) { g++; gend += (grows + o->group0)[g]; }
                const int64_t take = (gend < end ? gend : end) - r;
                if (take & 1) tx ^= gts ? (uint64_t)gts[o->group0 + g] : 0;
                r += take;
            }
            lr += got; n += (uint64_t)got;
        }
    }
    aura_replay_book_close(bk);
    S->tx = tx;
    return strat_sum(S);
}
static Strat S3E;
static uint64_t a_mask_exact(void) { return aura_mask_loop(1, &S3E); }
static uint64_t a_mask_trig(void) { return aura_mask_loop(0, &S3E); }
/* DBN: the optimised 8-record loop's ring (answers per record), condition over the ring */
__attribute__((optimize("O3"))) static void d_mask(int64_t got) {
    const int64_t span = fx_span;
    for (int64_t i = 0; i < got; i++) {
        const uint32_t b0 = fxo[i][0] & 0x7FFFFFFFu, b1 = fxo[i][2];
        const int ok = (b0 < fx_span) & (b1 < fx_span) & !(fxo[i][0] >> 31);
        const int64_t w = (int64_t)b1 + (int64_t)b0 - (span - 1);
        const int64_t k = (w > 1) + (w > 2) + (w > 3);
        const int64_t th = 4 + 2 * k;
        const int64_t q0 = fxo[i][1], q1 = fxo[i][3];
        const int64_t A = q0 * 4 > q1 * th, B = q1 * 4 > q0 * th;
        mK[i] = (uint8_t)-ok; mA[i] = (uint8_t)-(ok & A); mB[i] = (uint8_t)-(ok & !A & B);
    }
}
static inline __attribute__((always_inline)) uint64_t dbn_mask_loop(const int exact, Strat *S) {
    memset(S, 0, sizeof *S);
    trig_rows = ok_rows = 0;
    Fx f; fx_new(&f);
    uint64_t n = 0;
    for (i64 i = 0; i < dn; i += RING) {
        const i64 c = dn - i < RING ? dn - i : RING;
        fxb_run(&f, drec + i * 56, c);
        d_mask(c);
        visit_masks(S, c, n, exact);
        n += (uint64_t)c;
        S->tx ^= *(const uint64_t *)(drec + i * 56 + 8);
    }
    free(f.book);
    return strat_sum(S);
}
static uint64_t d_mask_exact(void) { return dbn_mask_loop(1, &S3E); }
static uint64_t d_mask_trig(void) { return dbn_mask_loop(0, &S3E); }

/* ---- 3f: advance to a time -------------------------------------------------------------------------------------------------------
 * The strategy asks for the book every T of the file's time (T in the time column's own unit for Aura, in ns for DBN). Between
 * asks the updates are applied by: (0) Aura apply only (book[index] = size, no best tracking) and a scan for the best at the
 * ask (the scan starts at the block's top level of each side, 8 sizes per load; skipped when nothing changed since the last ask),
 * (1) Aura's batched call without answer buffers, then aura_replay_book_best at the ask, (2) the inline step that tracks the
 * best (the reference: its state at an ask is 3a's state at that row), and DBN's plain loop applying every record. */
static i64 TS_MULT, ASK_T_UNITS, ASK_T_NS, asks_n[4];
static inline i64 scan_first(const uint32_t *b, i64 lo, i64 hi) {
    i64 i = lo;
    for (; i + 8 <= hi; i += 8) {
        const int z = _mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(_mm256_loadu_si256((const __m256i *)(b + i)), _mm256_setzero_si256())));
        if (z != 0xFF) return i + __builtin_ctz(~z & 0xFF);
    }
    for (; i < hi; i++) if (b[i]) return i;
    return hi;
}
static inline __attribute__((always_inline)) uint64_t aura_ask_loop(const int variant, const int use, Strat *S) {
    memset(S, 0, sizeof *S);
    AuraReplayBook *bk = NULL;
    if (variant == 1 && aura_replay_book_open(R, &bk)) exit(3);
    uint64_t acc = 0, nask = 0;
    i64 next = gts ? gts[0] + ASK_T_UNITS : 0;
    for (int64_t b = 0; b < NBLK; b++) {
        const AuraReplayBlock *o = aura_replay_block(R, b);
        AuraStep s = aura_step_start(o, bk32);
        uint32_t *book = bk32;
        const uint16_t *ix = (const uint16_t *)o->index;
        const uint32_t *sz = (const uint32_t *)o->size;
        const int64_t *gr = grows + o->group0;
        int64_t row = 0, ci = 0, pend = 0;
        int dirty = 1;
        int64_t cb = 0, ca = 0, cq0 = 0, cq1 = 0, cw = 0; /* the last answer (variant 0: reused while nothing changed) */
        for (int64_t g = 0; g < o->groups; g++) {
            const i64 tsg = gts[o->group0 + g];
            while (next < tsg) { /* asks before this message */
                int ok; int64_t w, q0, q1;
                if (variant == 2) {
                    ok = s.bid < s.bid_levels && s.ask < s.levels; w = ok ? o->price[s.ask] - o->price[s.bid] : 0; q0 = s.bid_size; q1 = s.ask_size;
                } else if (variant == 1) {
                    if (pend) { if (aura_replay_book_rows(bk, pend, NULL, NULL, NULL, NULL) != pend) exit(3); pend = 0; }
                    AuraBest bb; aura_replay_book_best(bk, &bb);
                    ok = bb.bid_size > 0 && bb.ask_size > 0 && bb.bid_index < o->bid_levels && bb.ask_index < o->levels; w = ok ? bb.ask_price - bb.bid_price : 0; q0 = bb.bid_size; q1 = bb.ask_size;
                } else {
                    if (dirty) {
                        const i64 ib = scan_first(book, 0, o->bid_levels), ia = scan_first(book, o->bid_levels, o->levels);
                        cb = ib; ca = ia; cq0 = ib < o->bid_levels ? book[ib] : 0; cq1 = ia < o->levels ? book[ia] : 0;
                        cw = (ib < o->bid_levels && ia < o->levels) ? o->price[ia] - o->price[ib] : 0; dirty = 0;
                    }
                    ok = cb < o->bid_levels && ca < o->levels; w = cw; q0 = cq0; q1 = cq1;
                }
                if (use) strat(S, ok, w, TICK, q0, q1, nask, (uint64_t)next);
                acc += (uint64_t)(w + q0 - q1);
                nask++;
                next += ASK_T_UNITS;
            }
            const int64_t gend = row + gr[g];
            if (variant == 2) {
                for (; row < gend; row++) aura_step(&s, ix[row], sz[row]);
                const int64_t c0 = ci;
                while (ci < o->clears && o->clear_group[ci] == (uint32_t)g) ci++;
                if (ci > c0) s = aura_step_clear(s, o->clear_index + c0, ci - c0);
            } else if (variant == 1) {
                pend += gend - row; row = gend;
            } else {
                for (; row < gend; row++) book[ix[row]] = sz[row]; /* apply only */
                const int64_t c0 = ci;
                while (ci < o->clears && o->clear_group[ci] == (uint32_t)g) ci++;
                for (int64_t e = c0; e < ci; e++) book[o->clear_index[e]] = 0;
                dirty = 1;
            }
        }
        if (variant == 1 && pend) { if (aura_replay_book_rows(bk, pend, NULL, NULL, NULL, NULL) != pend) exit(3); }
    }
    if (variant == 1) aura_replay_book_close(bk);
    asks_n[variant] = (i64)nask;
    return use ? strat_sum(S) : acc;
}
static Strat S3F;
static void a_asks_ref(void);
#define ASK_FN(NAME, V, USE) static uint64_t NAME(void) { return aura_ask_loop(V, USE, &S3F); }
ASK_FN(ask0_s, 0, 1) ASK_FN(ask0_n, 0, 0) ASK_FN(ask1_s, 1, 1) ASK_FN(ask1_n, 1, 0) ASK_FN(ask2_s, 2, 1) ASK_FN(ask2_n, 2, 0)
static inline __attribute__((always_inline)) uint64_t dbn_ask_loop(const int use, Strat *S) {
    memset(S, 0, sizeof *S);
    Book b;
    if (book_init(&b, &dcfg)) exit(2);
    uint64_t acc = 0, nask = 0;
    uint64_t t0; memcpy(&t0, drec + 8, 8);
    i64 next = (i64)t0 + ASK_T_NS;
    for (i64 i = 0; i < dn; i++) {
        const uint8_t *r = drec + i * 56;
        uint64_t ts; memcpy(&ts, r + 8, 8);
        while (next < (i64)ts) {
            const i64 b0 = b.best[0], b1 = b.best[1];
            const int ok = b0 >= 0 && b1 < dcfg.span;
            const i64 q0 = ok ? b.q[0][b0] : 0, q1 = ok ? b.q[1][b1] : 0, w = ok ? b1 - b0 : 0;
            if (use) strat(S, ok, w, 1, q0, q1, nask, (uint64_t)next);
            acc += (uint64_t)(w + q0 - q1);
            nask++;
            next += ASK_T_NS;
        }
        if (r[38] == 'R') { book_clear(&b); continue; }
        i64 p; uint32_t sz;
        memcpy(&p, r + 24, 8); memcpy(&sz, r + 32, 4);
        apply(&b, r[39] == 'A', idx_i(&dcfg, p), (i64)sz);
    }
    book_free(&b);
    asks_n[3] = (i64)nask;
    return use ? strat_sum(S) : acc;
}
static void a_asks_ref(void) { (void)aura_ask_loop(2, 0, &S3F); }
static uint64_t dask_s(void) { return dbn_ask_loop(1, &S3F); }
static uint64_t dask_n(void) { return dbn_ask_loop(0, &S3F); }
/* 3f through aura_replay_book_at: the ask times of the loops above (every ASK_T_UNITS after the first message, up
   to the last message's time) written 4,096 at a time into a buffer, one call per buffer and block */
static inline __attribute__((always_inline)) uint64_t aura_lib_at(const int use, Strat *S) {
    memset(S, 0, sizeof *S);
    AuraReplayBook *bk = NULL;
    if (aura_replay_book_open(R, &bk)) exit(3);
    uint64_t acc = 0, nask = 0;
    const i64 last = gts[NGROUPS - 1];
    i64 next = gts[0] + ASK_T_UNITS;
    while (next < last) {
        int64_t m = 0;
        for (; m < RING && next < last; m++, next += ASK_T_UNITS) lb_t[m] = next;
        for (int64_t done = 0; done < m;) {
            const AuraTops T = {lb_b + done, lb_a + done, lb_w0 + done, lb_w1 + done, NULL, NULL};
            int64_t blk = 0;
            const int64_t k = aura_replay_book_at(bk, gts, lb_t + done, m - done, &T, &blk);
            if (k < 0) exit(3);
            const AuraReplayBlock *o = aura_replay_block(R, blk);
            const int64_t *px = o->price;
            const uint32_t nb = (uint32_t)o->bid_levels, nt = (uint32_t)o->levels;
            for (int64_t i = done; i < done + k; i++) {
                const int ok = lb_b[i] < nb && lb_a[i] < nt;
                const int64_t w = ok ? px[lb_a[i]] - px[lb_b[i]] : 0;
                if (use) strat(S, ok, w, TICK, lb_w0[i], lb_w1[i], nask, (uint64_t)lb_t[i]);
                acc += (uint64_t)(w + lb_w0[i] - lb_w1[i]);
                nask++;
            }
            done += k;
        }
    }
    aura_replay_book_close(bk);
    lib_asks = (i64)nask;
    return use ? strat_sum(S) : acc;
}
static uint64_t lat_s(void) { return aura_lib_at(1, &S3F); }
static uint64_t lat_n(void) { return aura_lib_at(0, &S3F); }

/* ---- the DBN file --------------------------------------------------------------------------------------------------------- */
static uint8_t *slurp(const char *path, size_t *len) {
    FILE *fp = fopen(path, "rb");
    if (!fp) { fprintf(stderr, "cannot read %s\n", path); exit(2); }
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    uint8_t *m = xal((size_t)sz + 64);
    if (fread(m, 1, (size_t)sz, fp) != (size_t)sz) exit(2);
    fclose(fp);
    *len = (size_t)sz;
    return m;
}
static void dbn_open(const char *path) {
    size_t sz;
    uint8_t *m = slurp(path, &sz);
    uint32_t hl;
    memcpy(&hl, m + 4, 4);
    dbn_head = 8 + hl;
    drec = m + dbn_head;
    dn = (i64)((sz - dbn_head) / 56);
    dec_cap = sz + 4096;
    i64 pmin = INT64_MAX, pmax = INT64_MIN, g = 0, p0 = 0;
    for (i64 i = 0; i < dn; i++) {
        const uint8_t *r = drec + i * 56;
        if (r[36] & 0x80) dmsgs++;
        if (r[38] == 'R') continue;
        dupd++;
        i64 p;
        memcpy(&p, r + 24, 8);
        if (pmin == INT64_MAX) p0 = p;
        if (p < pmin) pmin = p;
        if (p > pmax) pmax = p;
        g = gcd64(g, p - p0);
    }
    if (g == 0) g = 1;
    memset(&dcfg, 0, sizeof dcfg);
    dcfg.span = (pmax - pmin) / g + 1;
    dcfg.pmin_i = pmin;
    dcfg.inv_tick_i = 1.0 / (double)g;
    dcfg.K = 1;
    dcfg.chunk = RING;
    for (int k = 0; k < 4; k++) dcfg.out[k] = xal(8 * (size_t)RING);
}

/* ---- the harness ---------------------------------------------------------------------------------------------------------------- */
static int ROUNDS = 5, only_s6;
static const char *only_scen; /* --only: a comma-separated list of prefixes of "scenario:format" */
static int first = 1;
static int scen_wanted(const char *scen, const char *fmt) {
    if (!only_scen) return 1;
    char name[160];
    snprintf(name, sizeof name, "%s:%s", scen, fmt);
    for (const char *p = only_scen; *p;) {
        const char *e = strchr(p, ',');
        const size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n && !strncmp(name, p, n)) return 1;
        p += n + (e != NULL);
    }
    return 0;
}
static void emit_line(const char *scen, const char *fmt, const char *label, uint64_t (*fn)(void), int64_t per, int K, uint64_t *check,
                 const char *mem_note) {
    if (only_s6 && strncmp(scen, "s6", 2) && strncmp(scen, "s3", 2)) return; /* --only-new: scenarios 3 (all variants) and 6 */
    if (!scen_wanted(scen, fmt)) return;
    uint64_t T[16][4];
    volatile uint64_t sink = 0;
    int rounds = ROUNDS;
    for (int rd = -1; rd < rounds; rd++) {
        uint64_t c[4];
        if (g_prep) g_prep(); /* untimed: the books start from their saved state */
        pc_start();
        uint64_t v = fn();
        pc_stop(c);
        sink += v;
        if (rd == 0 && check) *check = v;
        if (rd >= 0) memcpy(T[rd], c, sizeof c);
    }
    double med[4], mn;
    for (int j = 0; j < 4; j++) {
        uint64_t x[16];
        for (int k = 0; k < rounds; k++) x[k] = T[k][j];
        qsort(x, (size_t)rounds, 8, cmp_u64);
        med[j] = (double)x[rounds / 2] / (double)per;
        if (j == 0) mn = (double)x[0] / (double)per;
    }
    printf("%s    {\"scenario\": \"%s\", \"format\": \"%s\", \"label\": \"%s\", \"K\": %d, \"per\": %lld, \"cycles\": %.3f, \"cycles_min\": %.3f, "
           "\"instructions\": %.3f, \"branch_misses\": %.5f, \"cache_misses\": %.5f, \"memory\": \"%s\"}",
           first ? "" : ",\n", scen, fmt, label, K, (long long)per, med[0], mn, med[1], med[2], have_cm ? med[3] : -1.0, mem_note);
    first = 0;
    fprintf(stderr, "%-9s %-12s K=%-2d %8.2f cyc/row %8.2f instr %7.4f brmiss %8.4f cmiss  %s\n", scen, fmt, K, med[0], med[1], med[2], med[3], label);
    (void)sink;
}

static uint64_t w_aura_ring(void) { return aura_batched_ring(R); }
static uint64_t w_zst_plain(void) { return dbn_zst_then_replay(0); }
static uint64_t w_zst_fast(void) { return dbn_zst_then_replay(1); }
static uint64_t w_dbn_plain_n(void) { return dbn_replay_n(0); }
static uint64_t w_dbn_fast_n(void) { return dbn_replay_n(1); }
static uint64_t w_zst_plain_n(void) { return dbn_zst_decode_once_replay_n(0); }
static uint64_t w_zst_fast_n(void) { return dbn_zst_decode_once_replay_n(1); }

int main(int argc, char **argv) {
    const char *path = NULL, *dbn = NULL, *dbnz = NULL;
    long long ts_unit_arg = 0; /* --ts-unit-ns: the time column's unit when the DBN records are not of this book */
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--dbn") && i + 1 < argc) dbn = argv[++i];
        else if (!strcmp(argv[i], "--dbn-zst") && i + 1 < argc) dbnz = argv[++i];
        else if (!strcmp(argv[i], "--rounds") && i + 1 < argc) ROUNDS = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--only-new")) only_s6 = 1;
        else if (!strcmp(argv[i], "--only") && i + 1 < argc) only_scen = argv[++i];
        else if (!strcmp(argv[i], "--ts-unit-ns") && i + 1 < argc) ts_unit_arg = atoll(argv[++i]);
        else path = argv[i];
    }
    if (!path || !dbn || ROUNDS < 1 || ROUNDS > 16) { fprintf(stderr, "usage: replay_scenarios file.aura --dbn records.dbn [--dbn-zst records.dbn.zst] [--rounds N]\n"); return 2; }
    if (aura_file_open_path(&F, path, 0)) { fprintf(stderr, "cannot open %s\n", path); return 2; }
    AuraReplay *rp = NULL;
    if (aura_file_read_replay(F, 0, aura_file_num_blocks(F), 1, 0, AURA_REPLAY_GROUP_COLUMNS, &rp)) { fprintf(stderr, "read_replay failed\n"); return 2; }
    R = rp;
    grows = aura_replay_group_rows(R);
    NBLK = aura_replay_num_blocks(R);
    NGROUPS = aura_replay_groups(R);
    int all16_32 = 1;
    i64 base = 0, g = 0;
    int have_base = 0;
    for (int64_t b = 0; b < NBLK; b++) {
        const AuraReplayBlock *o = aura_replay_block(R, b);
        NROWS += o->rows;
        if (o->levels > MAXL) MAXL = o->levels;
        if (o->index_width != 16 || o->size_width != 32) all16_32 = 0;
        for (int64_t i = 0; i < o->levels; i++) {
            if (!have_base) { base = o->price[i]; have_base = 1; }
            g = gcd64(g, o->price[i] - base);
        }
    }
    TICK = g ? g : 1;
    for (uint32_t c = 0; c < 64; c++) { /* the first message column that is a 64-bit time (the file's own first parent column) */
        const void *col = aura_replay_group_column(R, c, NULL);
        if (col) { gts = (const int64_t *)col; break; }
    }
    bk32 = xal(4 * (size_t)(MAXL + 1));
    TS_MULT = 0;
    bk64 = xal(8 * (size_t)(MAXL + 1));
    ring_b = xal(4 * RING); ring_a = xal(4 * RING); ring_q0 = xal(8 * RING); ring_q1 = xal(8 * RING);
    dbn_open(dbn);
    if (gts && gts[0] > 0) { uint64_t t0; memcpy(&t0, drec + 8, 8); if (t0 % (uint64_t)gts[0] == 0) TS_MULT = (i64)(t0 / (uint64_t)gts[0]); }
    if (ts_unit_arg > 0) TS_MULT = ts_unit_arg;
    if (dbnz) { zbuf = slurp(dbnz, &zlen); dec_out = xal(dec_cap); }
    if (pc_open()) { perror("perf_event_open"); return 2; }
    const int fast_ok = fx_init() == 0;
    if (have_cm) { /* does the counter count at all here? one streaming pass must give some misses */
        uint64_t c[4];
        pc_start(); volatile uint64_t v = aura_whole_then_replay(); pc_stop(c); (void)v;
        if (c[3] == 0) have_cm = 0;
    }
    FULLCH = dmsgs + 16;
    for (int k = 0; k < 4; k++) full_out[k] = xal(8 * (size_t)FULLCH);
    fo_b = xal(4 * (size_t)NROWS + 64); fo_a = xal(4 * (size_t)NROWS + 64); fo_q0 = xal(8 * (size_t)NROWS + 64); fo_q1 = xal(8 * (size_t)NROWS + 64);
    char nb[256];
    const double stream_aura = 6.0 * (double)NROWS, book_aura = 4.0 * (double)(MAXL + 1);
    fprintf(stderr, "rows %lld, groups %lld, blocks %lld, levels max %lld, tick %lld, dbn records %lld (updates %lld, messages %lld, span %lld), isa %s, cache-miss counter %s\n",
            (long long)NROWS, (long long)NGROUPS, (long long)NBLK, (long long)MAXL, (long long)TICK, (long long)dn, (long long)dupd, (long long)dmsgs,
            (long long)dcfg.span, aura_simd(), have_cm ? "yes" : "no");
    printf("JSON {\"rows\": %lld, \"groups\": %lld, \"blocks\": %lld, \"max_levels\": %lld, \"dbn_records\": %lld, \"dbn_updates\": %lld, \"dbn_messages\": %lld, "
           "\"dbn_span_ticks\": %lld, \"isa\": \"%s\", \"cache_miss_counter\": %d, \"rounds\": %d, \"time_column_found\": %d, \"all_blocks_16_32\": %d, \"sizes\": "
           "{\"aura_arrays_stream_bytes\": %.0f, \"aura_book_state_bytes\": %.0f, \"dbn_stream_bytes\": %lld, \"dbn_plain_book_bytes\": %lld, "
           "\"dbn_optimised_book_bytes\": %d, \"strategy_state_bytes\": %zu, \"l1_bytes\": 32768, \"l2_bytes\": 524288, \"l3_bytes\": 33554432}, \"results\": [\n",
           (long long)NROWS, (long long)NGROUPS, (long long)NBLK, (long long)MAXL, (long long)dn, (long long)dupd, (long long)dmsgs, (long long)dcfg.span, aura_simd(),
           have_cm, ROUNDS, gts != NULL, all16_32, stream_aura, book_aura, (long long)(dn * 56), (long long)(16 * dcfg.span), 8 * FSPAN, sizeof(Strat));
    const int64_t A = NROWS, D = dupd;
    uint64_t ck[8] = {0};
    int s3e_exact_equals_3a = 0, s3e_dbn_equals_3a = 0, s3f_equal[3] = {0, 0, 0}; double s3e_trig_share = 0, s3e_ok_share = 0; long long s3f_asks[3] = {0, 0, 0};
    int s6_ok = 1, s3_check_3a = 0, s3_check_3b = 0, s3_check_3c = 0, s3_check_3d = 0;
    int lib_equal_3c = 0, lib_equal_3d = 0, s3f_lib_equal[3] = {0, 0, 0}, s6_forms_ok = 1;
    char nb2[640];
    snprintf(nb, sizeof nb, "book %.0f B (L1 32 KB, L2 512 KB); arrays %.0f B streamed; answers: 64 KB ring", book_aura, stream_aura);
    emit_line("s1_best", "aura", "aura_replay_book_rows, 4096 rows per call, answers read while hot", w_aura_ring, A, 1, NULL, nb);
    snprintf(nb, sizeof nb, "DBN records %lld B streamed; plain book 2 x span x 8 B = %lld B; answers: 4096-message ring", (long long)(dn * 56), (long long)(16 * dcfg.span));
    emit_line("s1_best", "dbn_plain", "replay_mbo, best bid and ask after every message into a 4096 ring", dbn_plain_best, D, 1, NULL, nb);
    if (fast_ok) {
        snprintf(nb, sizeof nb, "DBN records %lld B streamed; optimised book %d B; answers: 4096-message ring", (long long)(dn * 56), 8 * FSPAN);
        emit_line("s1_best", "dbn_optimised", "replay_mbo_fast (8 records per step), 4096 ring", dbn_fast_best, D, 1, NULL, nb);
    }
    snprintf(nb, sizeof nb, "answers to RAM: Aura %zu B per row x %lld rows = %.0f MB (indexes and sizes, 4 arrays)", (size_t)(4 + 4 + 4 + 4), (long long)A, 16.0 * (double)A / 1e6);
    emit_line("s2_full_output", "aura", "aura_replay_book_rows into full-length arrays (bid index, ask index, bid size, ask size), not read again", aura_batched_full, A, 1, NULL, nb);
    snprintf(nb, sizeof nb, "answers to RAM: DBN loops write 4 x 8 B per message x %lld messages = %.0f MB (per message, not per row)", (long long)dmsgs, 32.0 * (double)dmsgs / 1e6);
    emit_line("s2_full_output", "dbn_plain", "replay_mbo into full-length arrays (one slot per message)", dbn_plain_full, D, 1, NULL, nb);
    if (fast_ok) emit_line("s2_full_output", "dbn_optimised", "replay_mbo_fast into full-length arrays (one slot per message)", dbn_fast_full, D, 1, NULL, nb);
    snprintf(nb, sizeof nb, "strategy state 64 KB + book %.0f B (Aura) / %lld B (DBN plain) / %d B (DBN optimised); stream %.0f / %lld B; Aura reads the group time column", book_aura, (long long)(16 * dcfg.span), 8 * FSPAN, stream_aura, (long long)(dn * 56));
    emit_line("s3_strategy", "aura", "inline aura_step + strategy after every update row (time column, spread, sizes, 64 KB state)", run_aura_strategy, A, 1, &ck[0], nb);
    emit_line("s3_strategy", "dbn_plain", "plain loop's book + the same strategy after every record", run_dbn_plain_strategy, D, 1, &ck[1], nb);
    if (fast_ok) emit_line("s3_strategy", "dbn_optimised", "optimised loop's slots, scalar form, + the same strategy", run_dbn_fast_strategy, D, 1, &ck[2], nb);
    if (all16_32) {
        chg_mask = xal(RING + 64); fxo = xal(16 * (size_t)RING + 64);
        lb_b = xal(4 * RING); lb_a = xal(4 * RING); lb_q0 = xal(4 * RING); lb_q1 = xal(4 * RING); lb_row = xal(4 * RING); lb_grp = xal(4 * RING);
        lb_w0 = xal(8 * RING); lb_w1 = xal(8 * RING); lb_t = xal(8 * RING);
        uint64_t kl[5] = {0};
        snprintf(nb, sizeof nb, "same loops as 3a; '(no strategy)' lines run the same loop with the strategy call left out");
        const int64_t DR = D;
        uint64_t k3[12] = {0};
        emit_line("s3a_each_row", "aura_nostrategy", "3a without the strategy: inline step, answers consumed", a_m1_n, A, 1, NULL, nb);
        emit_line("s3a_each_row", "dbn_plain_nostrategy", "3a without the strategy: plain loop", p_m1_n, DR, 1, NULL, nb);
        if (fast_ok) emit_line("s3a_each_row", "dbn_optimised_nostrategy", "3a without the strategy: optimised slots (scalar)", f_m1_n, DR, 1, NULL, nb);
        emit_line("s3a_each_row", "aura", "3a: strategy after every update row, inline step", a_m1_s, A, 1, &k3[0], nb);
        emit_line("s3a_each_row", "dbn_plain", "3a: strategy after every record, plain loop", p_m1_s, DR, 1, &k3[1], nb);
        if (fast_ok) emit_line("s3a_each_row", "dbn_optimised", "3a: strategy after every record, optimised slots (scalar)", f_m1_s, DR, 1, &k3[2], nb);
        emit_line("s3b_batch_then_strategy", "aura_nostrategy", "3b without the strategy: aura_replay_book_rows over 4096 rows, answers consumed", ab_n, A, 1, NULL, nb);
        emit_line("s3b_batch_then_strategy", "aura", "3b: aura_replay_book_rows over 4096 rows, then the strategy over the answers", ab_s, A, 1, &k3[3], nb);
        if (fast_ok) {
            emit_line("s3b_batch_then_strategy", "dbn_optimised_nostrategy", "3b without the strategy: optimised 8-record loop into a 4096 ring, answers consumed", fb_n, DR, 1, NULL, nb);
            emit_line("s3b_batch_then_strategy", "dbn_optimised", "3b: optimised 8-record loop into a 4096 ring, then the strategy over the ring", fb_s, DR, 1, &k3[4], nb);
        }
        emit_line("s3c_per_message", "aura_nostrategy", "3c without the strategy: apply every row, answers consumed once per message", a_m2_n, A, 1, NULL, nb);
        emit_line("s3c_per_message", "dbn_plain_nostrategy", "3c without the strategy: plain loop", p_m2_n, DR, 1, NULL, nb);
        if (fast_ok) emit_line("s3c_per_message", "dbn_optimised_nostrategy", "3c without the strategy: optimised slots (scalar)", f_m2_n, DR, 1, NULL, nb);
        emit_line("s3c_per_message", "aura", "3c: strategy once per message (group), inline step", a_m2_s, A, 1, &k3[5], nb);
        emit_line("s3c_per_message", "dbn_plain", "3c: strategy once per message (F_LAST record), plain loop", p_m2_s, DR, 1, &k3[6], nb);
        if (fast_ok) emit_line("s3c_per_message", "dbn_optimised", "3c: strategy once per message, optimised slots (scalar)", f_m2_s, DR, 1, &k3[7], nb);
        emit_line("s3c_per_message", "aura_lib_nostrategy", "3c library call without the strategy: aura_replay_book_messages, 4096 messages per call, answers consumed", lm_n, A, 1, NULL, nb);
        emit_line("s3c_per_message", "aura_lib", "3c library call: aura_replay_book_messages, then the strategy over the answers", lm_s, A, 1, &kl[0], nb);
        emit_line("s3d_top_changed", "aura_nostrategy", "3d without the strategy: inline step, compare the four outputs", a_m3_n, A, 1, NULL, nb);
        emit_line("s3d_top_changed", "aura_batch_nostrategy", "3d without the strategy: batched call, neighbour compare over the buffers", abt_n, A, 1, NULL, nb);
        emit_line("s3d_top_changed", "dbn_plain_nostrategy", "3d without the strategy: plain loop, compare", p_m3_n, DR, 1, NULL, nb);
        if (fast_ok) emit_line("s3d_top_changed", "dbn_optimised_nostrategy", "3d without the strategy: optimised slots (scalar), compare", f_m3_n, DR, 1, NULL, nb);
        emit_line("s3d_top_changed", "aura", "3d: strategy only when the top changed, compare in the inline step loop", a_m3_s, A, 1, &k3[8], nb);
        emit_line("s3d_top_changed", "aura_batch", "3d: strategy only when the top changed, neighbour compare over the batched call's buffers", abt_s, A, 1, &k3[9], nb);
        emit_line("s3d_top_changed", "dbn_plain", "3d: strategy only when the top changed, plain loop", p_m3_s, DR, 1, &k3[10], nb);
        if (fast_ok) emit_line("s3d_top_changed", "dbn_optimised", "3d: strategy only when the top changed, optimised slots (scalar)", f_m3_s, DR, 1, &k3[11], nb);
        emit_line("s3d_top_changed", "aura_lib_nostrategy", "3d library call without the strategy: aura_replay_book_changes, 4096 rows per call, the listed rows consumed", lc_n, A, 1, NULL, nb);
        emit_line("s3d_top_changed", "aura_lib", "3d library call: aura_replay_book_changes with the message of each row, then the strategy over the listed rows", lc_s, A, 1, &kl[1], nb);
        { /* 3e: trigger mask */
            uint64_t k3e[4] = {0};
            snprintf(nb, sizeof nb, "buffers of 4096 rows; masks packed with movemask; rows that do not matter are not visited");
            emit_line("s3e_trigger_mask", "aura_exact", "3e(i): batch 4096 rows, condition by branch-free loops, bitmask walk for A and B, branch-free st[pos] += 1 for the neither rows (same result as 3a)", a_mask_exact, A, 1, &k3e[0], nb);
            const i64 tr_a = trig_rows, ok_a = ok_rows;
            emit_line("s3e_trigger_mask", "aura_triggers_only", "3e(ii): the same, acting only on the trigger rows (a lighter strategy; its own checksum)", a_mask_trig, A, 1, &k3e[1], nb);
            if (fast_ok) {
                emit_line("s3e_trigger_mask", "dbn_optimised_exact", "3e(i) over the optimised 8-record loop's ring", d_mask_exact, DR, 1, &k3e[2], nb);
                emit_line("s3e_trigger_mask", "dbn_optimised_triggers_only", "3e(ii) over the ring", d_mask_trig, DR, 1, &k3e[3], nb);
            }
            s3e_exact_equals_3a = k3e[0] == k3[0];
            s3e_dbn_equals_3a = fast_ok && k3e[2] == k3[2];
            s3e_trig_share = ok_a ? (double)tr_a / (double)A : 0; s3e_ok_share = (double)ok_a / (double)A;
        }
        if (gts && TS_MULT > 0) { /* 3f: advance to a time */
            static const char *tn[3] = {"1 ms", "100 ms", "1 s"};
            static const i64 tns[3] = {1000000LL, 100000000LL, 1000000000LL};
            for (int t = 0; t < 3; t++) {
                ASK_T_NS = tns[t]; ASK_T_UNITS = tns[t] / TS_MULT;
                a_asks_ref(); /* counts */
                uint64_t kf[4] = {0};
                snprintf(nb, sizeof nb, "asks every %s of the time column: %lld asks, %.2f update rows between two asks on average", tn[t], (long long)asks_n[2], asks_n[2] ? (double)A / (double)asks_n[2] : 0.0);
                char pre[64]; snprintf(pre, sizeof pre, "s3f_ask_%s", t == 0 ? "1ms" : t == 1 ? "100ms" : "1s");
                emit_line(pre, "aura_apply_scan_nostrategy", "3f(0) without the strategy: apply only (book[index] = size), scan for the best at each ask", ask0_n, A, 1, NULL, nb);
                emit_line(pre, "aura_apply_scan", "3f(0): apply only, scan for the best at each ask, strategy at each ask", ask0_s, A, 1, &kf[0], nb);
                emit_line(pre, "aura_batch_best_nostrategy", "3f(1) without the strategy: aura_replay_book_rows without answer buffers, best read at each ask", ask1_n, A, 1, NULL, nb);
                emit_line(pre, "aura_batch_best", "3f(1): batched call without buffers, aura_replay_book_best at each ask, strategy", ask1_s, A, 1, &kf[1], nb);
                emit_line(pre, "aura_step_nostrategy", "3f(2) without the strategy: inline step tracking the best, read at each ask", ask2_n, A, 1, NULL, nb);
                emit_line(pre, "aura_step", "3f(2): inline step tracking the best (the reference), strategy at each ask", ask2_s, A, 1, &kf[2], nb);
                emit_line(pre, "dbn_plain_nostrategy", "3f without the strategy: plain loop applying every record, best read at each ask", dask_n, DR, 1, NULL, nb);
                emit_line(pre, "dbn_plain", "3f: plain loop applying every record, strategy at each ask", dask_s, DR, 1, &kf[3], nb);
                emit_line(pre, "aura_lib_nostrategy", "3f library call without the strategy: aura_replay_book_at, 4096 asks per call, answers consumed", lat_n, A, 1, NULL, nb);
                emit_line(pre, "aura_lib", "3f library call: aura_replay_book_at, then the strategy over the answers", lat_s, A, 1, &kl[2 + t], nb);
                s3f_lib_equal[t] = kl[2 + t] == kf[2] && lib_asks == asks_n[2];
                s3f_equal[t] = kf[0] == kf[2] && kf[1] == kf[2] && kf[3] == kf[2];
                s3f_asks[t] = asks_n[2];
            }
        }
        /* the counts of the mode 3 runs (the last run of each loop) */
        a_m3_n(); p_m3_n(); if (fast_ok) f_m3_n();
        lib_equal_3c = kl[0] == k3[5]; lib_equal_3d = kl[1] == k3[8];
        s3_check_3b = k3[0] == k3[3] && (!fast_ok || k3[1] == k3[4]);
        s3_check_3c = k3[5] == k3[6] && (!fast_ok || k3[6] == k3[7]);
        s3_check_3d = k3[8] == k3[9] && k3[9] == k3[10] && (!fast_ok || k3[10] == k3[11]);
        s3_check_3a = k3[0] == k3[1] && (!fast_ok || k3[1] == k3[2]);
    }
    snprintf(nb, sizeof nb, "file %s read into RAM first; arrays are made and dropped per call", "bytes");
    emit_line("s4_one_pass", "aura_whole", "whole-file decode, then replay (batched), one pass from the file", aura_whole_then_replay, A, 1, NULL, nb);
    emit_line("s4_one_pass", "aura_blocks", "block by block: decode a block, replay it, the next block", aura_block_by_block, A, 1, NULL, nb);
    if (dbnz) {
        emit_line("s4_one_pass", "dbn_zst_plain", "zstd decompress the whole file, then replay_mbo", w_zst_plain, D, 1, NULL, nb);
        if (fast_ok) emit_line("s4_one_pass", "dbn_zst_optimised", "zstd decompress the whole file, then replay_mbo_fast", w_zst_fast, D, 1, NULL, nb);
    }
    snprintf(nb, sizeof nb, "decode once, then %d replays: cycles per update row per pass (total / %d)", NREP, NREP);
    emit_line("s5_decode_once", "aura", "decode, then 10 batched replays", aura_decode_once_replay_n, A * NREP, 1, NULL, nb);
    emit_line("s5_decode_once", "dbn_plain", "DBN records on disk are the in-memory form: 10 plain replays", w_dbn_plain_n, D * NREP, 1, NULL, nb);
    if (fast_ok) emit_line("s5_decode_once", "dbn_optimised", "10 optimised replays", w_dbn_fast_n, D * NREP, 1, NULL, nb);
    if (dbnz) {
        emit_line("s5_decode_once", "dbn_zst_plain", "zstd decompress, then 10 plain replays", w_zst_plain_n, D * NREP, 1, NULL, nb);
        if (fast_ok) emit_line("s5_decode_once", "dbn_zst_optimised", "zstd decompress, then 10 optimised replays", w_zst_fast_n, D * NREP, 1, NULL, nb);
    }
    if (all16_32 && dmsgs > 0 && (!only_scen || strstr(only_scen, "s6"))) {
        /* message boundaries of the DBN stream, the symbols' state arrays (allocated once for the largest K) */
        msg_start = xal(8 * (size_t)(dmsgs + 2));
        { i64 m = 0; msg_start[0] = 0; for (i64 i = 0; i < dn; i++) if (drec[i * 56 + 36] & 0x80) msg_start[++m] = i + 1; if (m < dmsgs) msg_start[dmsgs] = dn; }
        MU_AURA = NGROUPS; MU_DBN = dmsgs;
        const int64_t WA = (MU_AURA + 3) / 4, WD = (MU_DBN + 3) / 4;
        const int KMAX = 256;
        asym = xal(sizeof(ASym) * KMAX); ainit = xal(sizeof(ASym) * KMAX); abook_w = xal(8 * KMAX); abook_i = xal(8 * KMAX);
        psym = xal(sizeof(PSym) * KMAX); fsym = xal(sizeof(FSym) * KMAX);
        for (int k = 0; k < KMAX; k++) {
            abook_w[k] = xal(4 * (size_t)(MAXL + 1)); abook_i[k] = xal(4 * (size_t)(MAXL + 1));
            if (book_init(&psym[k].b, &dcfg)) exit(2);
            pq_i[k][0] = xal(8 * (size_t)dcfg.span); pq_i[k][1] = xal(8 * (size_t)dcfg.span);
            if (fast_ok) { fx_new(&fsym[k].f); fq_i[k] = xal(2 * FSPAN * 4); }
        }
        const int Ks[4] = {1, 8, 64, 256};
        const int sv = ROUNDS;
        for (int variant = 0; variant < 2; variant++) { /* 0: identical copies (flattering), 1: offsets + pseudo-random order */
            const char *scen = variant ? "s6_many_books_offsets" : "s6_many_books_identical";
            for (int j = 0; j < 4; j++) {
                const int K = Ks[j];
                int64_t sa[MAXK], sd[MAXK];
                for (int k = 0; k < K; k++) { sa[k] = variant ? (int64_t)((__int128)k * MU_AURA / K) : 0; sd[k] = variant ? (int64_t)((__int128)k * MU_DBN / K) : 0; }
                MK = K; aK = pK = fK = K;
                snprintf(nb, sizeof nb, "K=%d, window %lld units each; books: Aura %.0f B each = %.2f MB, DBN plain %lld B each = %.2f MB, DBN optimised %d B each = %.2f MB (L2 0.5 MB, L3 32 MB)",
                         K, (long long)WA, book_aura, book_aura * K / 1e6, (long long)(16 * dcfg.span), 16.0 * (double)dcfg.span * K / 1e6, 8 * FSPAN, 8.0 * FSPAN * K / 1e6);
                const int sch = variant ? 1 : 0;
                uint64_t cka = 0, ckp = 0, ckf = 0, seqa, seqp, seqf = 0;
                /* aura */
                a_setup(K, sa);
                uint8_t *sc = make_sched(K, WA, sch), *sq = make_sched(K, WA, 2);
                MSTEPS = (int64_t)K * WA; g_prep = a_prep;
                MSCHED = sq; a_prep(); seqa = aura_many2();
                MSCHED = sc;
                emit_line(scen, "aura", variant ? "inline aura_step per symbol, one group at a time, offsets + pseudo-random order" : "inline aura_step per symbol, one group at a time, round robin of identical copies", aura_many2, (int64_t)K * ((WA * A) / MU_AURA), K, &cka, nb);
                if (variant) { /* the other forms of the same work (see the header of this section) */
                    const int64_t per = (int64_t)K * ((WA * A) / MU_AURA);
                    uint64_t ckx[4] = {seqa, seqa, seqa, seqa};
                    emit_line(scen, "aura_prefetch", "inline aura_step per symbol, per-symbol arrays, the message 4 steps ahead prefetched (rows and books)", aura_many2_pf, per, K, &ckx[0], nb);
                    if (scen_wanted(scen, "aura_merged_rows")) {
                        merged_build(K, 1);
                        snprintf(nb2, sizeof nb2, "%s; merged stream %lld records x 8 B = %.2f GB", nb, (long long)mrec_n, 8.0 * (double)mrec_n / 1e9);
                        emit_line(scen, "aura_merged_rows", "one stream of (symbol, index, size) records in schedule order, each applied to its symbol's state in memory", aura_merged_rows, per, K, &ckx[1], nb2);
                        merged_free();
                    }
                    if (scen_wanted(scen, "aura_merged_messages")) {
                        merged_build(K, 0);
                        snprintf(nb2, sizeof nb2, "%s; merged arrays %lld rows x 6 B + %lld messages x 4 B = %.2f GB", nb, (long long)mrows_n, (long long)MSTEPS, (6.0 * (double)mrows_n + 4.0 * (double)MSTEPS) / 1e9);
                        emit_line(scen, "aura_merged_messages", "one stream of index and size arrays in schedule order, a header per message, the symbol's state in registers", aura_merged_m, per, K, &ckx[2], nb2);
                        emit_line(scen, "aura_merged_messages_prefetch", "the same with the books of the message 4 steps ahead prefetched", aura_merged_mp, per, K, &ckx[3], nb2);
                        merged_free();
                    }
                    const int same = ckx[0] == seqa && ckx[1] == seqa && ckx[2] == seqa && ckx[3] == seqa;
                    fprintf(stderr, "          check %s K=%d: prefetch and merged forms against one symbol after the other: %s\n", scen, K, same ? "equal" : "DIFFERENT");
                    s6_forms_ok &= same;
                }
                free(sc); free(sq);
                /* dbn plain */
                p_setup(K, sd);
                sc = make_sched(K, WD, sch); sq = make_sched(K, WD, 2);
                MSTEPS = (int64_t)K * WD; g_prep = p_prep; pK = K;
                MSCHED = sq; p_prep(); seqp = plain_many2();
                MSCHED = sc;
                emit_line(scen, "dbn_plain", variant ? "plain loop, one book per symbol, one message at a time, offsets + pseudo-random order" : "plain loop, one book per symbol, round robin of identical copies", plain_many2, (int64_t)K * ((WD * D) / MU_DBN), K, &ckp, nb);
                free(sc); free(sq);
                if (fast_ok) {
                    f_setup(K, sd);
                    sc = make_sched(K, WD, sch); sq = make_sched(K, WD, 2);
                    MSTEPS = (int64_t)K * WD; g_prep = f_prep; fK = K;
                    MSCHED = sq; f_prep(); seqf = fast_many2();
                    MSCHED = sc;
                    emit_line(scen, "dbn_optimised", variant ? "optimised slots (scalar form), one book per symbol, offsets + pseudo-random order" : "optimised slots (scalar form), round robin of identical copies", fast_many2, (int64_t)K * ((WD * D) / MU_DBN), K, &ckf, nb);
                    if (variant && scen_wanted(scen, "dbn_optimised_merged") && merged_dbn_build(K)) {
                        uint64_t ckm = seqf;
                        emit_line(scen, "dbn_optimised_merged", "optimised slots (scalar form), the K symbols' records copied into one stream in schedule order", fast_merged, (int64_t)K * ((WD * D) / MU_DBN), K, &ckm, nb);
                        fprintf(stderr, "          check %s K=%d: dbn_optimised_merged against one symbol after the other: %s\n", scen, K, ckm == seqf ? "equal" : "DIFFERENT");
                        s6_forms_ok &= ckm == seqf;
                    }
                    free(mdrec); free(mdcnt); mdrec = NULL; mdcnt = NULL;
                    free(sc); free(sq);
                }
                g_prep = NULL;
                if (!scen_wanted(scen, "aura") || !scen_wanted(scen, "dbn_plain") || !scen_wanted(scen, "dbn_optimised")) continue; /* --only left a line out: no check */
                fprintf(stderr, "          check %s K=%d: interleaved against one symbol after the other: aura %s, dbn_plain %s%s\n", scen, K, cka == seqa ? "equal" : "DIFFERENT",
                        ckp == seqp ? "equal" : "DIFFERENT", fast_ok ? (ckf == seqf ? ", dbn_optimised equal" : ", dbn_optimised DIFFERENT") : "");
                s6_ok &= cka == seqa && ckp == seqp && (!fast_ok || ckf == seqf);
            }
        }
        ROUNDS = sv;
    }
    printf("\n], \"strategy_checksums\": {\"aura\": %llu, \"dbn_plain\": %llu, \"dbn_optimised\": %llu, \"equal\": %d}, \"many_books_check_equal\": %d, \"s3_checks_equal\": {\"3a_across_formats\": %d, \"3b_equals_3a\": %d, \"3c_across_formats\": %d, \"3d_across_formats_and_paths\": %d}, \"s3e\": {\"exact_equals_3a\": %d, \"dbn_equals_3a\": %d, \"trigger_share_of_rows\": %.4f, \"both_sides_rest_share\": %.4f}, \"s3f\": {\"ts_unit_ns\": %lld, \"equal_1ms_100ms_1s\": [%d, %d, %d], \"asks\": [%lld, %lld, %lld]}, \"top_changed_rows\": {\"aura\": %lld, \"dbn_plain\": %lld, \"dbn_optimised\": %lld}, \"messages_seen\": {\"aura\": %lld, \"dbn_plain\": %lld}, \"many_books_units\": {\"aura_groups\": %lld, \"dbn_messages\": %lld}, \"library_calls\": {\"3c_equals_caller_loop\": %d, \"3d_equals_caller_loop\": %d, \"3f_equal_1ms_100ms_1s\": [%d, %d, %d], \"changed_rows\": %lld, \"messages\": %lld}, \"many_books_forms_equal\": %d}\n", (unsigned long long)ck[0],
           (unsigned long long)ck[1], (unsigned long long)ck[2], ck[0] == ck[1] && (!fast_ok || ck[1] == ck[2]), s6_ok, s3_check_3a, s3_check_3b, s3_check_3c, s3_check_3d, s3e_exact_equals_3a, s3e_dbn_equals_3a, s3e_trig_share, s3e_ok_share, (long long)TS_MULT, s3f_equal[0], s3f_equal[1], s3f_equal[2], s3f_asks[0], s3f_asks[1], s3f_asks[2], (long long)chg_rows[0], (long long)chg_rows[1], (long long)chg_rows[2], (long long)msgs_seen[0], (long long)msgs_seen[1], (long long)NGROUPS, (long long)dmsgs,
           lib_equal_3c, lib_equal_3d, s3f_lib_equal[0], s3f_lib_equal[1], s3f_lib_equal[2], (long long)lib_chg, (long long)lib_msgs, s6_forms_ok);
    return 0;
}
