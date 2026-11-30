/* Several values per level (docs/replay.md): the inline step aura_stepv and the batched call with sources
   (aura_replay_book_rows_src, call sizes that change so every remainder and block-end path of the 8-row step is
   used, then aura_replay_values_at for every value; and aura_replay_book_rows_values, which writes the values
   itself) checked on every row of a file against a plain scan that keeps one book per value: both best indexes and EVERY value at both bests. A file with one value per level: the plain
   batched call against the scan. Built by book_values.py as C11 and as C++17 into a small shared library linked to
   the core under test.

   values_check(path, out): out[0] rows compared; rows that differ from the plain scan: out[1] the inline step,
   out[2] the batched call (indexes, sizes, value 0 at the sources), out[3] a gathered value; out[4] values per
   level, out[5] blocks with clears. Returns 0, or a negative error. */
#include <stdlib.h>
#include <string.h>

#include "aura.h"

#ifdef __cplusplus
extern "C" {
#endif
int64_t values_check(const char *path, int64_t *out);
#ifdef __cplusplus
}
#endif

static int64_t at(const void *p, int width, int64_t k) {
    return width == 32 ? (int64_t)((const uint32_t *)p)[k] : ((const int64_t *)p)[k];
}

int64_t values_check(const char *path, int64_t *out) {
    static const int64_t sizes[] = {1, 7, 8, 9, 15, 16, 17, 64, 1000, 4096};
    memset(out, 0, 6 * sizeof(int64_t));
    AuraFile *f = NULL;
    AuraReplay *r = NULL;
    AuraReplayBook *rb = NULL, *rb1 = NULL, *rb2 = NULL;
    void *vb[8] = {0, 0, 0, 0, 0, 0, 0, 0}, *va[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    int64_t rc = 0, calls = 0;
    uint64_t x = 88172645463325252ull;
    if (aura_file_open_path(&f, path, 1)) return -1;
    if (aura_file_read_replay(f, 0, aura_file_num_blocks(f), 1, 1, 0, &r)) { aura_file_close(f); return -2; }
    const int64_t nblk = aura_replay_num_blocks(r);
    const int V = aura_replay_values(r);
    int64_t maxl = 0, maxr = 0;
    for (int64_t b = 0; b < nblk; b++) {
        const AuraReplayBlock *o = aura_replay_block(r, b);
        if (o->levels > maxl) maxl = o->levels;
        if (o->rows > maxr) maxr = o->rows;
    }
    out[4] = V;
    /* the scan's books (one per value), the wanted bests and values per row, the batched outputs */
    int64_t *bk = (int64_t *)calloc((size_t)(maxl + 1) * 8, 8), *wv = (int64_t *)calloc((size_t)(maxr + 1) * 16, 8);
    int64_t *wb = (int64_t *)calloc((size_t)maxr + 1, 8), *wa = (int64_t *)calloc((size_t)maxr + 1, 8);
    uint32_t *hb = (uint32_t *)calloc((size_t)maxr + 1, 4), *ha = (uint32_t *)calloc((size_t)maxr + 1, 4);
    int64_t *hq0 = (int64_t *)calloc((size_t)maxr + 1, 8), *hq1 = (int64_t *)calloc((size_t)maxr + 1, 8);
    int64_t *hv = (int64_t *)calloc((size_t)maxr + 1, 8);
    int32_t *hs0 = (int32_t *)calloc((size_t)maxr + 1, 4), *hs1 = (int32_t *)calloc((size_t)maxr + 1, 4);
    int32_t *src = (int32_t *)calloc((size_t)maxl + 1, 4);
    if (!bk || !wv || !wb || !wa || !hb || !ha || !hq0 || !hq1 || !hv || !hs0 || !hs1 || !src ||
        aura_replay_book_open(r, &rb) || aura_replay_book_open(r, &rb1) || aura_replay_book_open(r, &rb2)) {
        rc = -3;
        goto done;
    }
    for (int j = 0; j < 8; j++) {
        vb[j] = calloc((size_t)maxr + 1, 8);
        va[j] = calloc((size_t)maxr + 1, 8);
        if (!vb[j] || !va[j]) { rc = -3; goto done; }
    }
    if (V < 1 || V > 8) { rc = -6; goto done; }
    for (int64_t b = 0; b < nblk; b++) {
        const AuraReplayBlock *o = aura_replay_block(r, b);
        const int64_t *gr = aura_replay_group_rows(r) + o->group0;
        const int64_t nb = o->bid_levels, nt = o->levels;
        if (o->values != V || o->value[0] != o->size || o->value_start[0] != o->start || o->value_width[0] != o->size_width) {
            rc = -7;
            goto done;
        }
        /* the plain scan: every value's book applied with plain stores, both bests searched from 0 after every row */
        for (int j = 0; j < V; j++)
            for (int64_t n = 0; n < nt; n++) bk[j * (maxl + 1) + n] = at(o->value_start[j], o->value_width[j], n);
        int64_t row = 0, ci = 0;
        for (int64_t g = 0; g < o->groups; g++) {
            for (const int64_t e = row + gr[g]; row < e; row++) {
                const int64_t n = o->index_width == 16 ? ((const uint16_t *)o->index)[row] : ((const uint32_t *)o->index)[row];
                for (int j = 0; j < V; j++) bk[j * (maxl + 1) + n] = at(o->value[j], o->value_width[j], row);
                int64_t b0 = 0, b1 = nb;
                while (b0 < nb && bk[b0] <= 0) b0++;
                while (b1 < nt && bk[b1] <= 0) b1++;
                wb[row] = b0 < nb ? b0 : nt;
                wa[row] = b1;
                for (int j = 0; j < V; j++) {
                    wv[16 * row + j] = b0 < nb ? bk[j * (maxl + 1) + b0] : 0;
                    wv[16 * row + 8 + j] = b1 < nt ? bk[j * (maxl + 1) + b1] : 0;
                }
            }
            for (; ci < o->clears && o->clear_group[ci] == (uint32_t)g; ci++)
                for (int j = 0; j < V; j++) bk[j * (maxl + 1) + o->clear_index[ci]] = 0;
        }
        out[0] += o->rows;
        out[5] += o->clears > 0;
        /* the batched call, call sizes that change */
        for (int64_t got = 0; got < o->rows;) {
            int64_t want = sizes[calls % 11 < 10 ? calls % 11 : 0];
            if (calls % 11 == 10) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; want = 1 + (int64_t)(x % 300); }
            calls++;
            const size_t es = o->size_width == 32 ? 4 : 8;
            void *q0 = (uint8_t *)hq0 + es * (size_t)got, *q1 = (uint8_t *)hq1 + es * (size_t)got;
            const int64_t k = V > 1 ? aura_replay_book_rows_src(rb, want, hb + got, ha + got, q0, q1, hs0 + got, hs1 + got)
                                    : aura_replay_book_rows(rb, want, hb + got, ha + got, q0, q1);
            if (k <= 0 || k > want) { rc = -4; goto done; }
            got += k;
        }
        for (int64_t i = 0; i < o->rows; i++) {
            int bad = (hb[i] < nb ? hb[i] : nt) != wb[i] || ha[i] != wa[i] || at(hq0, o->size_width, i) != wv[16 * i] ||
                      at(hq1, o->size_width, i) != wv[16 * i + 8];
            if (V > 1)
                bad |= hs0[i] < -nt - 1 || hs0[i] >= o->rows || hs1[i] < -nt - 1 || hs1[i] >= o->rows ||
                       aura_value_at(o, 0, hs0[i]) != wv[16 * i] || aura_value_at(o, 0, hs1[i]) != wv[16 * i + 8];
            out[2] += bad;
        }
        if (V > 1) {
            for (int side = 0; side < 2; side++)
                for (int j = 0; j < V; j++) {
                    aura_replay_values_at(o, j, side ? hs1 : hs0, o->rows, hv);
                    for (int64_t i = 0; i < o->rows; i++) out[3] += at(hv, o->value_width[j], i) != wv[16 * i + 8 * side + j];
                }
            /* the call without sources on the same arrays: the same indexes and sizes */
            for (int64_t got = 0; got < o->rows;) {
                const size_t es = o->size_width == 32 ? 4 : 8;
                const int64_t k = aura_replay_book_rows(rb1, 777, hb + got, ha + got, (uint8_t *)hq0 + es * (size_t)got,
                                                        (uint8_t *)hq1 + es * (size_t)got);
                if (k <= 0) { rc = -4; goto done; }
                got += k;
            }
            for (int64_t i = 0; i < o->rows; i++)
                out[2] += (hb[i] < nb ? hb[i] : nt) != wb[i] || ha[i] != wa[i] || at(hq0, o->size_width, i) != wv[16 * i] ||
                          at(hq1, o->size_width, i) != wv[16 * i + 8];
            /* the call that writes the values themselves, call sizes that change; every other value left out in
               every third block (a NULL pair) */
            void *ob[8], *oa[8];
            for (int64_t got = 0; got < o->rows;) {
                int64_t want = sizes[calls % 11 < 10 ? calls % 11 : 0];
                if (calls % 11 == 10) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; want = 1 + (int64_t)(x % 300); }
                calls++;
                for (int j = 0; j < 8; j++) {
                    const int skip = j >= V || (j > 0 && b % 3 == 2 && (j & 1));
                    ob[j] = skip ? NULL : (uint8_t *)vb[j] + (size_t)got * (size_t)(o->value_width[j] / 8);
                    oa[j] = skip ? NULL : (uint8_t *)va[j] + (size_t)got * (size_t)(o->value_width[j] / 8);
                }
                const int64_t k = aura_replay_book_rows_values(rb2, want, hb + got, ha + got, hs0 + got, hs1 + got, ob, oa);
                if (k <= 0 || k > want) { rc = -4; goto done; }
                got += k;
            }
            for (int64_t i = 0; i < o->rows; i++)
                out[2] += (hb[i] < nb ? hb[i] : nt) != wb[i] || ha[i] != wa[i] || aura_value_at(o, 0, hs0[i]) != wv[16 * i] ||
                          aura_value_at(o, 0, hs1[i]) != wv[16 * i + 8];
            for (int j = 0; j < V; j++) {
                if (j > 0 && b % 3 == 2 && (j & 1)) continue;
                for (int64_t i = 0; i < o->rows; i++)
                    out[3] += at(vb[j], o->value_width[j], i) != wv[16 * i + j] || at(va[j], o->value_width[j], i) != wv[16 * i + 8 + j];
            }
            /* the inline step: one store per row, every value read at both sources */
            AuraStepV s = aura_stepv_start(o, src);
            if (!s.src) { rc = -5; goto done; }
            row = 0;
            ci = 0;
            for (int64_t g = 0; g < o->groups; g++) {
                for (const int64_t e = row + gr[g]; row < e; row++) {
                    const uint32_t n = o->index_width == 16 ? ((const uint16_t *)o->index)[row] : ((const uint32_t *)o->index)[row];
                    aura_stepv(&s, n, at(o->value[0], o->value_width[0], row) > 0, row);
                    int bad = s.bid != wb[row] || s.ask != wa[row];
                    for (int j = 0; j < V; j++)
                        bad |= aura_value_at(o, j, s.bid_src) != wv[16 * row + j] || aura_value_at(o, j, s.ask_src) != wv[16 * row + 8 + j];
                    out[1] += bad;
                }
                const int64_t c0 = ci;
                while (ci < o->clears && o->clear_group[ci] == (uint32_t)g) ci++;
                if (ci > c0) s = aura_stepv_clear(s, o->clear_index + c0, ci - c0);
            }
        } else if (aura_stepv_start(o, src).src != NULL || aura_replay_book_rows_src(rb, 1, hb, ha, hq0, hq1, hs0, hs1) != AURA_ERR_ARGS ||
                   aura_replay_book_rows_values(rb, 1, hb, ha, hs0, hs1, vb, va) != AURA_ERR_ARGS) {
            rc = -5; /* a block with one value has no sources: both forms refuse it */
            goto done;
        }
    }
done:
    free(bk);
    free(wv);
    free(wb);
    free(wa);
    free(hb);
    free(ha);
    free(hq0);
    free(hq1);
    free(hv);
    free(hs0);
    free(hs1);
    free(src);
    aura_replay_book_close(rb);
    aura_replay_book_close(rb1);
    aura_replay_book_close(rb2);
    for (int j = 0; j < 8; j++) { free(vb[j]); free(va[j]); }
    aura_replay_free(r);
    aura_file_close(f);
    return rc;
}
