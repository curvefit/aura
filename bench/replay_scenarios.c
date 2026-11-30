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

/* ---- s6: K books of the same day, interleaved ---------------------------------------------------------------------------- */
#define MAXK 64
static uint64_t aura_many(int K) {
    uint32_t *books[MAXK];
    for (int k = 0; k < K; k++) books[k] = xal(4 * (size_t)(MAXL + 1));
    uint64_t acc = 0;
    for (int64_t b = 0; b < NBLK; b++) {
        const AuraReplayBlock *o = aura_replay_block(R, b);
        AuraStep st[MAXK];
        for (int k = 0; k < K; k++) st[k] = aura_step_start(o, books[k]);
        const uint16_t *ix = (const uint16_t *)o->index;
        const uint32_t *sz = (const uint32_t *)o->size;
        const int64_t *gr = grows + o->group0;
        int64_t row = 0, ci = 0;
        for (int64_t g = 0; g < o->groups; g++) {
            const int64_t g0 = row, gend = row + gr[g];
            const int64_t c0 = ci;
            while (ci < o->clears && o->clear_group[ci] == (uint32_t)g) ci++;
            for (int k = 0; k < K; k++) { /* this group of the day for symbol k */
                AuraStep s = st[k];
                for (int64_t r = g0; r < gend; r++) {
                    aura_step(&s, ix[r], sz[r]);
                    acc += (uint64_t)(s.ask - s.bid + s.bid_size - s.ask_size);
                }
                if (ci > c0) s = aura_step_clear(s, o->clear_index + c0, ci - c0);
                st[k] = s;
            }
            row = gend;
        }
    }
    for (int k = 0; k < K; k++) free(books[k]);
    return acc;
}
static uint64_t dbn_many_plain(int K) {
    Book bs[MAXK];
    for (int k = 0; k < K; k++) if (book_init(&bs[k], &dcfg)) exit(2);
    uint64_t acc = 0;
    i64 i = 0;
    while (i < dn) { /* one message: records up to F_LAST */
        i64 e = i;
        while (e < dn && !(drec[e * 56 + 36] & 0x80)) e++;
        e = e < dn ? e + 1 : dn;
        for (int k = 0; k < K; k++) {
            Book *b = &bs[k];
            for (i64 j = i; j < e; j++) {
                const uint8_t *r = drec + j * 56;
                if (r[38] == 'R') { book_clear(b); continue; }
                i64 p; uint32_t sz;
                memcpy(&p, r + 24, 8); memcpy(&sz, r + 32, 4);
                apply(b, r[39] == 'A', idx_i(&dcfg, p), (i64)sz);
                const i64 b0 = b->best[0], b1 = b->best[1];
                acc += (uint64_t)(b1 - b0) + (uint64_t)(b0 >= 0 ? b->q[0][b0] : 0) - (uint64_t)(b1 < dcfg.span ? b->q[1][b1] : 0);
            }
        }
        i = e;
    }
    for (int k = 0; k < K; k++) book_free(&bs[k]);
    return acc;
}
static uint64_t dbn_many_fast(int K) {
    Fx fs[MAXK];
    for (int k = 0; k < K; k++) fx_new(&fs[k]);
    uint64_t acc = 0;
    i64 i = 0;
    while (i < dn) {
        i64 e = i;
        while (e < dn && !(drec[e * 56 + 36] & 0x80)) e++;
        e = e < dn ? e + 1 : dn;
        for (int k = 0; k < K; k++) {
            Fx *f = &fs[k];
            for (i64 j = i; j < e; j++) {
                const uint8_t *r = drec + j * 56;
                fx_rec(f, r);
                acc += (uint64_t)f->best[1] - f->best[0] + f->book[f->best[0]] - f->book[FSPAN + f->best[1]];
            }
        }
        i = e;
    }
    for (int k = 0; k < K; k++) free(fs[k].book);
    return acc;
}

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
static int ROUNDS = 5;
static int first = 1;
static void emit_line(const char *scen, const char *fmt, const char *label, uint64_t (*fn)(void), int64_t per, int K, uint64_t *check,
                 const char *mem_note) {
    uint64_t T[16][4];
    volatile uint64_t sink = 0;
    int rounds = ROUNDS;
    for (int rd = -1; rd < rounds; rd++) {
        uint64_t c[4];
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
static uint64_t w_aura_k1(void) { return aura_many(1); }
static uint64_t w_aura_k8(void) { return aura_many(8); }
static uint64_t w_aura_k64(void) { return aura_many(64); }
static uint64_t w_plain_k1(void) { return dbn_many_plain(1); }
static uint64_t w_plain_k8(void) { return dbn_many_plain(8); }
static uint64_t w_plain_k64(void) { return dbn_many_plain(64); }
static uint64_t w_fast_k1(void) { return dbn_many_fast(1); }
static uint64_t w_fast_k8(void) { return dbn_many_fast(8); }
static uint64_t w_fast_k64(void) { return dbn_many_fast(64); }

int main(int argc, char **argv) {
    const char *path = NULL, *dbn = NULL, *dbnz = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--dbn") && i + 1 < argc) dbn = argv[++i];
        else if (!strcmp(argv[i], "--dbn-zst") && i + 1 < argc) dbnz = argv[++i];
        else if (!strcmp(argv[i], "--rounds") && i + 1 < argc) ROUNDS = atoi(argv[++i]);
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
    bk64 = xal(8 * (size_t)(MAXL + 1));
    ring_b = xal(4 * RING); ring_a = xal(4 * RING); ring_q0 = xal(8 * RING); ring_q1 = xal(8 * RING);
    dbn_open(dbn);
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
    if (all16_32) {
        const int Ks[3] = {1, 8, 64};
        uint64_t (*af[3])(void) = {w_aura_k1, w_aura_k8, w_aura_k64};
        uint64_t (*pf[3])(void) = {w_plain_k1, w_plain_k8, w_plain_k64};
        uint64_t (*ff[3])(void) = {w_fast_k1, w_fast_k8, w_fast_k64};
        for (int j = 0; j < 3; j++) {
            snprintf(nb, sizeof nb, "K=%d copies of the same day (same data, not real symbols), round robin by group/message; Aura books %.0f B each = %.2f MB total; DBN plain books %lld B each = %.2f MB; optimised %d B each = %.2f MB",
                     Ks[j], book_aura, book_aura * Ks[j] / 1e6, (long long)(16 * dcfg.span), 16.0 * (double)dcfg.span * Ks[j] / 1e6, 8 * FSPAN, 8.0 * FSPAN * Ks[j] / 1e6);
            const int sv = ROUNDS;
            if (Ks[j] > 1) ROUNDS = ROUNDS < 3 ? ROUNDS : 3;
            emit_line("s6_many_books", "aura", "inline aura_step per symbol, one group at a time", af[j], A * Ks[j], Ks[j], NULL, nb);
            emit_line("s6_many_books", "dbn_plain", "plain loop, one book per symbol, one message at a time", pf[j], D * Ks[j], Ks[j], NULL, nb);
            if (fast_ok) emit_line("s6_many_books", "dbn_optimised", "optimised slots (scalar form), one book per symbol", ff[j], D * Ks[j], Ks[j], NULL, nb);
            ROUNDS = sv;
        }
    }
    printf("\n], \"strategy_checksums\": {\"aura\": %llu, \"dbn_plain\": %llu, \"dbn_optimised\": %llu, \"equal\": %d}}\n", (unsigned long long)ck[0],
           (unsigned long long)ck[1], (unsigned long long)ck[2], ck[0] == ck[1] && (!fast_ok || ck[1] == ck[2]));
    return 0;
}
