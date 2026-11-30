/* The inline one-by-one step of aura.h (aura_step, aura_step_levels, aura_step64, aura_step64_levels, with
   aura_step_start / aura_step_clear between blocks and groups) checked on every row of a file against the library's
   batched call (aura_replay_book_rows) and a plain scan of the book. Built by test_book_step.py as C11 and as C++17
   into a small shared library linked to the core under test, and driven from the rig.

   step_check(path, out): out[0] rows compared; rows that differ from the batched call: out[1] aura_step (or
   aura_step64), out[2] aura_step_levels (sizes read from the book), out[3] the plain scan; out[4] blocks with
   clears. Returns 0, or a negative error. */
#include <stdlib.h>
#include <string.h>

#include "aura.h"

#ifdef __cplusplus
extern "C" {
#endif
int64_t step_check(const char *path, int64_t *out);
#ifdef __cplusplus
}
#endif

/* the rows of one block through STEP (either form), each row's four bests compared with the batched call's */
#define STEP_BLOCK(STATE_T, START, CLEAR, BOOK, IX_T, SZ_T, STEP, Q0, Q1, BAD)                                       \
    do {                                                                                                            \
        STATE_T s = START(o, BOOK);                                                                                 \
        const IX_T *ix = (const IX_T *)o->index;                                                                    \
        const SZ_T *sz = (const SZ_T *)o->size;                                                                     \
        int64_t row = 0, ci = 0;                                                                                    \
        for (int64_t g = 0; g < o->groups; g++) {                                                                   \
            for (const int64_t e = row + gr[g]; row < e; row++) {                                                   \
                STEP(&s, ix[row], sz[row]);                                                                         \
                BAD += s.bid != wb[row] || s.ask != wa[row] || (int64_t)(Q0) != wq0[row] || (int64_t)(Q1) != wq1[row]; \
            }                                                                                                       \
            const int64_t c0 = ci;                                                                                  \
            while (ci < o->clears && o->clear_group[ci] == (uint32_t)g) ci++;                                       \
            if (ci > c0) s = CLEAR(s, o->clear_index + c0, ci - c0);                                                \
        }                                                                                                           \
    } while (0)

int64_t step_check(const char *path, int64_t *out) {
    memset(out, 0, 5 * sizeof(int64_t));
    AuraFile *f = NULL;
    AuraReplay *r = NULL;
    AuraReplayBook *rb = NULL;
    int64_t rc = 0;
    if (aura_file_open_path(&f, path, 1)) return -1;
    if (aura_file_read_replay(f, 0, aura_file_num_blocks(f), 1, 1, 0, &r)) { aura_file_close(f); return -2; }
    const int64_t nblk = aura_replay_num_blocks(r);
    int64_t maxl = 0, maxr = 0;
    for (int64_t b = 0; b < nblk; b++) {
        const AuraReplayBlock *o = aura_replay_block(r, b);
        if (o->levels > maxl) maxl = o->levels;
        if (o->rows > maxr) maxr = o->rows;
    }
    int64_t *bk = (int64_t *)calloc((size_t)maxl + 1, 8), *sc = (int64_t *)calloc((size_t)maxl + 1, 8);
    uint32_t *hb = (uint32_t *)calloc((size_t)maxr + 1, 4), *ha = (uint32_t *)calloc((size_t)maxr + 1, 4);
    int64_t *hq0 = (int64_t *)calloc((size_t)maxr + 1, 8), *hq1 = (int64_t *)calloc((size_t)maxr + 1, 8);
    int64_t *wb = (int64_t *)calloc((size_t)maxr + 1, 8), *wa = (int64_t *)calloc((size_t)maxr + 1, 8);
    int64_t *wq0 = (int64_t *)calloc((size_t)maxr + 1, 8), *wq1 = (int64_t *)calloc((size_t)maxr + 1, 8);
    if (!bk || !sc || !hb || !ha || !hq0 || !hq1 || !wb || !wa || !wq0 || !wq1 || aura_replay_book_open(r, &rb)) {
        rc = -3;
        goto done;
    }
    for (int64_t b = 0; b < nblk; b++) {
        const AuraReplayBlock *o = aura_replay_block(r, b);
        const int64_t *gr = aura_replay_group_rows(r) + o->group0;
        const int64_t nb = o->bid_levels, nt = o->levels;
        /* the batched call over the whole block, in the step's numbering (an empty bid side is nt) */
        for (int64_t got = 0; got < o->rows;) {
            const int64_t k = aura_replay_book_rows(rb, o->rows - got, hb + got, ha + got, hq0 + got, hq1 + got);
            if (k <= 0) { rc = -4; goto done; }
            got += k;
        }
        for (int64_t i = 0; i < o->rows; i++) {
            wb[i] = hb[i] < nb ? hb[i] : nt;
            wa[i] = ha[i];
            wq0[i] = o->size_width == 32 ? ((const uint32_t *)hq0)[i] : hq0[i];
            wq1[i] = o->size_width == 32 ? ((const uint32_t *)hq1)[i] : hq1[i];
        }
        /* the plain scan: the book applied with plain stores, both bests searched from 0 after every row */
        for (int64_t n = 0; n < nt; n++)
            sc[n] = o->size_width == 32 ? ((const uint32_t *)o->start)[n] : ((const int64_t *)o->start)[n];
        int64_t row = 0, ci = 0;
        for (int64_t g = 0; g < o->groups; g++) {
            for (const int64_t e = row + gr[g]; row < e; row++) {
                const int64_t n = o->index_width == 16 ? ((const uint16_t *)o->index)[row] : ((const uint32_t *)o->index)[row];
                sc[n] = o->size_width == 32 ? ((const uint32_t *)o->size)[row] : ((const int64_t *)o->size)[row];
                int64_t b0 = 0, b1 = nb;
                while (b0 < nb && sc[b0] <= 0) b0++;
                while (b1 < nt && sc[b1] <= 0) b1++;
                if (b0 == nb) b0 = nt;
                const int64_t q0 = b0 < nt ? sc[b0] : 0, q1 = b1 < nt ? sc[b1] : 0;
                out[3] += b0 != wb[row] || b1 != wa[row] || q0 != wq0[row] || q1 != wq1[row];
            }
            for (; ci < o->clears && o->clear_group[ci] == (uint32_t)g; ci++) sc[o->clear_index[ci]] = 0;
        }
        out[0] += o->rows;
        out[4] += o->clears > 0;
        if (o->size_width == 32) {
            uint32_t *b32 = (uint32_t *)bk;
            if (o->index_width == 16) {
                STEP_BLOCK(AuraStep, aura_step_start, aura_step_clear, b32, uint16_t, uint32_t, aura_step, s.bid_size, s.ask_size, out[1]);
                STEP_BLOCK(AuraStep, aura_step_start, aura_step_clear, b32, uint16_t, uint32_t, aura_step_levels, s.book[s.bid], s.book[s.ask], out[2]);
            } else {
                STEP_BLOCK(AuraStep, aura_step_start, aura_step_clear, b32, uint32_t, uint32_t, aura_step, s.bid_size, s.ask_size, out[1]);
                STEP_BLOCK(AuraStep, aura_step_start, aura_step_clear, b32, uint32_t, uint32_t, aura_step_levels, s.book[s.bid], s.book[s.ask], out[2]);
            }
        } else {
            if (o->index_width == 16) {
                STEP_BLOCK(AuraStep64, aura_step64_start, aura_step64_clear, bk, uint16_t, int64_t, aura_step64, s.bid_size, s.ask_size, out[1]);
                STEP_BLOCK(AuraStep64, aura_step64_start, aura_step64_clear, bk, uint16_t, int64_t, aura_step64_levels, s.book[s.bid], s.book[s.ask], out[2]);
            } else {
                STEP_BLOCK(AuraStep64, aura_step64_start, aura_step64_clear, bk, uint32_t, int64_t, aura_step64, s.bid_size, s.ask_size, out[1]);
                STEP_BLOCK(AuraStep64, aura_step64_start, aura_step64_clear, bk, uint32_t, int64_t, aura_step64_levels, s.book[s.bid], s.book[s.ask], out[2]);
            }
        }
        /* a state for the other width is refused (book NULL) */
        if (o->size_width == 32 ? aura_step64_start(o, bk).book != NULL : aura_step_start(o, (uint32_t *)bk).book != NULL) rc = -5;
    }
done:
    if (rb) aura_replay_book_close(rb);
    free(bk); free(sc); free(hb); free(ha); free(hq0); free(hq1); free(wb); free(wa); free(wq0); free(wq1);
    aura_replay_free(r);
    aura_file_close(f);
    return rc;
}
