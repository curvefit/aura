/* container.c: container reader (AuraFile): parsing and validating the container, opening files and buffers,
   accessors, metadata, string dictionary decoding, and block selection by time.
   May call: util, isa, checksum, lane_decode, schema, and the public read API (aura.h).
   docs/SPEC.md: 3, 8, 10. Included by the unity file csrc/aura.c. */

/* Reusable scratch across all chunks of a single rdict_decode() call. */
typedef struct {
    uint16_t *sym;
    int64_t   sym_cap;
    uint16_t *csym;
    int64_t   csym_cap;
    uint8_t  *nbuf;      /* narrow lane output: uint8_t[sb|nlit] or int16_t[sb] */
    size_t    nbuf_cap;
    int64_t  *lz_buf;    /* 3 * ns + 1 int64_t for ll, ml, of in rdict_lz */
    int64_t   lz_cap;
} RDictScratch;

static void rdict_scratch_free(RDictScratch *sc) {
    free(sc->sym);
    free(sc->csym);
    free(sc->nbuf);
    free(sc->lz_buf);
    memset(sc, 0, sizeof *sc);
}

static int rdict_ensure_u16(uint16_t **p, int64_t *cap, int64_t need) {
    if (need <= *cap) return AURA_OK;
    if ((uint64_t)need > SIZE_MAX / sizeof(uint16_t)) return AURA_ERR_NOMEM;
    uint16_t *nb = (uint16_t *)realloc(*p, sizeof(uint16_t) * (size_t)need);
    if (!nb) return AURA_ERR_NOMEM;
    *p = nb;
    *cap = need;
    return AURA_OK;
}

static int rdict_ensure_nbuf(RDictScratch *sc, size_t need) {
    if (need == 0) need = 1;
    if (need <= sc->nbuf_cap) return AURA_OK;
    uint8_t *nb = (uint8_t *)realloc(sc->nbuf, need);
    if (!nb) return AURA_ERR_NOMEM;
    sc->nbuf = nb;
    sc->nbuf_cap = need;
    return AURA_OK;
}

static inline int rdict_narrow_range(const int64_t *restrict src, uint8_t *restrict out_u8,
                                     int16_t *restrict out_i16, int64_t n) {
    if (out_u8) {
        uint64_t bad = 0;
        for (int64_t k = 0; k < n; k++) {
            uint64_t v = (uint64_t)src[k];
            bad |= v;
            out_u8[k] = (uint8_t)v;
        }
        return (bad >> 8) ? AURA_ERR_CORRUPT : AURA_OK;
    }
    uint64_t bad = 0;
    for (int64_t k = 0; k < n; k++) {
        uint64_t u = (uint64_t)src[k] + 255ULL;
        bad |= (uint64_t)(u > 510ULL);
        out_i16[k] = (int16_t)src[k];
    }
    return bad ? AURA_ERR_CORRUPT : AURA_OK;
}

/* Decode an integer lane directly into uint8_t ([0..255]) or int16_t ([-255..255]) without allocating an
   8-byte/element int64_t buffer. Preserves every lane mode and bounds check of dec_lane_int(), returning
   AURA_ERR_NOMEM on allocation failure and AURA_ERR_CORRUPT on malformed input. */
static int rdict_dec_lane_narrow_sub(BufR *outer_r, uint8_t *out_u8, int16_t *out_i16, int64_t n,
                                     RDictScratch *sc, int sub) {
    const int64_t lo = out_u8 ? 0 : -255;
    const int64_t hi = 255;
    uint64_t lane_len = br_uv(outer_r);
    if (outer_r->err || lane_len > (uint64_t)(outer_r->end - outer_r->p)) return AURA_ERR_CORRUPT;
    BufR r = {outer_r->p, outer_r->p + lane_len, 0};
    outer_r->p += lane_len;

    uint8_t mode = br_u8(&r);
    if (r.err) return AURA_ERR_CORRUPT;
    if (mode == L_EMPTY) return (n == 0 && r.p == r.end) ? AURA_OK : AURA_ERR_CORRUPT;
    if (n == 0) return AURA_ERR_CORRUPT;

    if (mode == L_CONST) {
        uint8_t sp0 = br_u8(&r);
        int64_t v0 = sp0 ? 0 : br_sv(&r);
        if (r.err || r.p != r.end || sp0 != 0 || v0 < lo || v0 > hi) return AURA_ERR_CORRUPT;
        if (out_u8) {
            memset(out_u8, (uint8_t)v0, (size_t)n);
        } else {
            int16_t v16 = (int16_t)v0;
            for (int64_t i = 0; i < n; i++) out_i16[i] = v16;
        }
        return AURA_OK;
    }

    if (mode == L_SPARSE) {
        int nc = br_u8(&r);
        if (r.err || nc != 1) return AURA_ERR_CORRUPT;
        int64_t d0 = br_sv(&r);
        uint64_t nexc = br_uv(&r);
        if (r.err || nexc > (uint64_t)n) return AURA_ERR_CORRUPT;
        if (nexc < (uint64_t)n) {
            if (d0 < lo || d0 > hi) return AURA_ERR_CORRUPT;
            if (out_u8) memset(out_u8, (uint8_t)d0, (size_t)n);
            else { int16_t v16 = (int16_t)d0; for (int64_t i = 0; i < n; i++) out_i16[i] = v16; }
        }
        int64_t prev = -1;
        for (uint64_t j = 0; j < nexc; j++) {
            uint64_t gap = br_uv(&r);
            int64_t ev = br_sv(&r);
            if (r.err || gap >= (uint64_t)(n - 1 - prev) || ev < lo || ev > hi) return AURA_ERR_CORRUPT;
            prev += 1 + (int64_t)gap;
            if (out_u8) out_u8[prev] = (uint8_t)ev;
            else out_i16[prev] = (int16_t)ev;
        }
        return (r.p == r.end) ? AURA_OK : AURA_ERR_CORRUPT;
    }

    if (mode == L_RLE) {
        if (sub) return AURA_ERR_CORRUPT;
        uint64_t R = br_uv(&r);
        if (r.err || R < 1 || R > (uint64_t)n) return AURA_ERR_CORRUPT;
        int64_t tail = n - (int64_t)R;
        /* Decode run values directly into the tail of the narrow output buffer (read before overwritten). */
        int rc = rdict_dec_lane_narrow_sub(&r, out_u8 ? out_u8 + tail : NULL,
                                           out_i16 ? out_i16 + tail : NULL, (int64_t)R, sc, 1);
        if (rc != AURA_OK) return rc;
        /* Zero-allocation fast path when run-length lane is L_CONST (defeats crafted R=n RLE amplification). */
        BufR peek = r;
        uint64_t rl_len = br_uv(&peek);
        if (!peek.err && rl_len <= (uint64_t)(peek.end - peek.p) && rl_len >= 2 && peek.p[0] == L_CONST) {
            BufR c_r = {peek.p + 1, peek.p + rl_len, 0};
            uint8_t sp0 = br_u8(&c_r);
            int64_t l0 = sp0 ? 0 : br_sv(&c_r);
            if (c_r.err || c_r.p != c_r.end || sp0 != 0 || l0 < 0 || (uint64_t)l0 >= (uint64_t)n)
                return AURA_ERR_CORRUPT;
            if ((u128)(uint64_t)(l0 + 1) * (u128)R != (u128)(uint64_t)n) return AURA_ERR_CORRUPT;
            r.p = peek.p + rl_len;
            if (r.p != r.end) return AURA_ERR_CORRUPT;
            if (l0 == 0) return AURA_OK; /* tail == 0: every run has length 1, already in place */
            int64_t len = l0 + 1, pos = 0;
            for (int64_t j = 0; j < (int64_t)R; j++) {
                if (out_u8) {
                    uint8_t v = out_u8[tail + j];
                    memset(out_u8 + pos, v, (size_t)len);
                } else {
                    int16_t v = out_i16[tail + j];
                    for (int64_t q = 0; q < len; q++) out_i16[pos + q] = v;
                }
                pos += len;
            }
            return AURA_OK;
        }
        int64_t *rl = (int64_t *)malloc(sizeof(int64_t) * (size_t)R);
        if (!rl) return AURA_ERR_NOMEM;
        if (rdict_ensure_u16(&sc->sym, &sc->sym_cap, (int64_t)R + IL_W) != AURA_OK) {
            free(rl);
            return AURA_ERR_NOMEM;
        }
        if (dec_lane_base(&r, rl, NULL, 0, NULL, 1, (int64_t)R, NULL, NULL,
                          sc->sym, sc->sym_cap, sc->csym, sc->csym_cap, NULL, NULL, DEC_F_SUB) < 0) {
            free(rl);
            return AURA_ERR_CORRUPT;
        }
        int64_t pos = 0;
        for (int64_t j = 0; j < (int64_t)R; j++) {
            int64_t l = rl[j];
            if (l < 0 || l >= n - pos) { free(rl); return AURA_ERR_CORRUPT; }
            int64_t len = l + 1;
            if (out_u8) {
                uint8_t v = out_u8[tail + j];
                if (len == 1) out_u8[pos] = v;
                else memset(out_u8 + pos, v, (size_t)len);
            } else {
                int16_t v = out_i16[tail + j];
                for (int64_t q = 0; q < len; q++) out_i16[pos + q] = v;
            }
            pos += len;
        }
        free(rl);
        return (pos == n && r.p == r.end) ? AURA_OK : AURA_ERR_CORRUPT;
    }

    if (mode == L_SPLIT) {
        if (sub) return AURA_ERR_CORRUPT;
        /* L_SPLIT wire payload is >= 2.875 * n bytes (cannot amplify RAM); decode via dec_lane_split. */
        int64_t *tmp = (int64_t *)malloc(sizeof(int64_t) * (size_t)n);
        if (!tmp) return AURA_ERR_NOMEM;
        int ok = dec_lane_split(&r, tmp, NULL, NULL, 1, n, sc->sym, sc->sym_cap, sc->csym, sc->csym_cap);
        int rc = (ok == 0) ? rdict_narrow_range(tmp, out_u8, out_i16, n) : AURA_ERR_CORRUPT;
        free(tmp);
        return rc;
    }

    if (mode == L_RAW64) {
        uint8_t hs = br_u8(&r);
        if (r.err || hs != 0) return AURA_ERR_CORRUPT;
        if ((uint64_t)n > UINT64_MAX / 8 || (uint64_t)(r.end - r.p) != 8ULL * (uint64_t)n)
            return AURA_ERR_CORRUPT;
        for (int64_t k = 0; k < n; k++) {
            int64_t v = (int64_t)rd64le(r.p + 8 * k);
            if (v < lo || v > hi) return AURA_ERR_CORRUPT;
            if (out_u8) out_u8[k] = (uint8_t)v;
            else out_i16[k] = (int16_t)v;
        }
        return AURA_OK;
    }

    if (mode != L_CDE) return AURA_ERR_CORRUPT;

    uint8_t cflags = br_u8(&r);
    int is_unsigned = (cflags & CF_UNSIGNED) != 0;
    int has_spec    = (cflags & CF_SENTINEL) != 0;
    int has_copy    = (cflags & CF_COPY) != 0;
    if (r.err || has_spec) return AURA_ERR_CORRUPT;

    uint64_t g = br_uv(&r);
    uint64_t K = br_uv(&r);
    if (r.err || g == 0 || g > (uint64_t)INT64_MAX || K > 256) return AURA_ERR_CORRUPT;
    int64_t dict[256];
    for (uint64_t j = 0; j < K; j++) {
        int64_t dx = is_unsigned ? (int64_t)br_uv(&r) : br_sv(&r);
        dict[j] = (int64_t)((uint64_t)dx * g);
    }
    uint64_t E = br_uv(&r);
    if (r.err || E > 512) return AURA_ERR_CORRUPT;

    int C_nsym = has_copy ? CDE_COPY : 0;
    int S_pre  = C_nsym;
    int S_tot  = S_pre + (int)K + (int)E;
    if (S_tot < 1 || S_tot > CDE_SMAX) return AURA_ERR_CORRUPT;

    CdeSym tab[CDE_SMAX];
    int wide_bits = 0, max_nb = 0;
    for (int s = 0; s < S_pre; s++) {
        tab[s].base = 0; tab[s].mul = 0; tab[s].mask = 0; tab[s].nb = 0; tab[s].spc = 0;
    }
    for (uint64_t j = 0; j < K; j++) {
        CdeSym *t = &tab[S_pre + (int)j];
        t->base = (uint64_t)dict[j]; t->mul = 1; t->mask = 0; t->nb = 0; t->spc = 0;
    }
    for (uint64_t e = 0; e < E; e++) {
        if (r.end - r.p < 2) return AURA_ERR_CORRUPT;
        uint16_t cls = rd16le(r.p);
        r.p += 2;
        int bl = cls & 0x7F, sgn = (cls >> 7) & 1, mant = (cls >> 8) & 3, de = (cls >> 10) & 0x1F;
        if (bl > 64 || de > 18 || (is_unsigned && sgn)) return AURA_ERR_CORRUPT;
        int nb = bl >= 3 ? bl - 3 : 0;
        uint64_t m = P10U[de] * g;
        CdeSym *t = &tab[S_pre + (int)K + (int)e];
        t->base = bl == 0 ? 0ULL : bl == 1 ? 1ULL : bl == 2 ? (2ULL | (uint64_t)mant)
                : ((4ULL | (uint64_t)mant) << nb);
        t->mul = (!is_unsigned && sgn) ? 0ULL - m : m;
        t->nb = (uint8_t)nb;
        t->mask = nb >= 64 ? ~0ULL : (1ULL << nb) - 1ULL;
        t->spc = 0;
        if (nb > 56) wide_bits = 1;
        if (nb > max_nb) max_nb = nb;
    }

    uint8_t coder = br_u8(&r);
    if (r.err) return AURA_ERR_CORRUPT;

    int rc = rdict_ensure_u16(&sc->sym, &sc->sym_cap, n + IL_W);
    if (rc != AURA_OK) return rc;
    uint16_t *sym = sc->sym;

    int sym_rc = -1, hot = -1;
    uint64_t ncold = 0;
    const uint16_t *csym = g_zero_csym;
    if (coder == CODER_SHUF32) {
        int H_hot = br_u8(&r);
        if (!r.err && H_hot >= 1 && H_hot <= 15 && H_hot < S_tot &&
            dec_rans_il32(&r, sym, n, H_hot + 1, NULL, 1) == 0) {
            hot = H_hot;
            ncold = br_uv(&r);
            if (!r.err && ncold <= (uint64_t)n) {
                if (ncold == 0) {
                    sym_rc = 0;
                } else {
                    uint8_t ccoder = br_u8(&r);
                    int S_cold = S_tot - H_hot;
                    rc = rdict_ensure_u16(&sc->csym, &sc->csym_cap, (int64_t)ncold + IL_W);
                    if (rc != AURA_OK) return rc;
                    uint16_t *cs = sc->csym;
                    if (ccoder == 3 && S_cold == 1) { memset(cs, 0, sizeof(uint16_t) * (size_t)ncold); sym_rc = 0; }
                    else if (ccoder == CODER_IL32) sym_rc = dec_rans_il32(&r, cs, (int64_t)ncold, S_cold, NULL, 1);
                    else if (ccoder == CODER_STATIC) sym_rc = dec_rans_static(&r, cs, (int64_t)ncold, S_cold);
                    if (sym_rc == 0) {
                        memset(cs + ncold, 0, sizeof(uint16_t) * IL_W);
                        csym = cs;
                    }
                }
            }
        }
    } else if (coder == 3 && S_tot == 1) {
        memset(sym, 0, sizeof(uint16_t) * (size_t)n);
        sym_rc = 0;
    } else if (coder == CODER_IL32) {
        sym_rc = dec_rans_il32(&r, sym, n, S_tot, NULL, 1);
    } else if (coder == CODER_STATIC) {
        sym_rc = dec_rans_static(&r, sym, n, S_tot);
    }

    uint64_t raw_len = 0;
    if (sym_rc == 0) {
        raw_len = br_uv(&r);
        if (r.err || raw_len != (uint64_t)(r.end - r.p)) sym_rc = -1;
    }
    if (sym_rc < 0) return AURA_ERR_CORRUPT;

    uint8_t tail_rb[64] = {0};
    if (raw_len > 0) {
        size_t tcopy = raw_len > 40 ? 40 : (size_t)raw_len;
        memcpy(tail_rb, r.p + (raw_len - tcopy), tcopy);
    }
    CdeRun R = {
        .t        = tab,
        .rb       = r.p,
        .raw_len  = raw_len,
        .grp_lim  = (raw_len >= 8 && !wide_bits) ? (int64_t)(raw_len - 8) * 8 - 15 * max_nb : -1,
        .tail_rb  = tail_rb,
        .csym     = csym,
        .ncold    = (int64_t)ncold,
        .hot      = hot,
        .nsp      = 0,
        .ncopy    = C_nsym,
        .K        = (int)K,
        .nsym     = S_tot
    };
    CdeCur cur = {0, 0, 0};
    /* Resolve in L1-resident 4096-item strips (32 KiB stack) directly into narrow output (no 8*n int64 buffer). */
    enum { RDICT_STRIP = 4096 };
    int64_t tmp[RDICT_STRIP + CDE_COPY];
    int64_t hist[CDE_COPY];
    for (int64_t pos = 0; pos < n; ) {
        int64_t chunk = n - pos < RDICT_STRIP ? n - pos : RDICT_STRIP;
        const int64_t *src_p;
        if (!C_nsym) {
            int64_t done_v = cde_resolve_vec(&R, &cur, sym + pos, tmp, NULL, chunk, dict, 0);
            if (done_v < 0) cur.err = 1;
            if (!cur.err) cde_resolve_scalar(&R, &cur, sym + pos, tmp, NULL, done_v, chunk);
            src_p = tmp;
        } else if (pos == 0) {
            int64_t done_v = cde_resolve_vec(&R, &cur, sym, tmp, NULL, chunk, dict, 1);
            if (done_v < 0) cur.err = 1;
            if (!cur.err) cde_resolve_scalar(&R, &cur, sym, tmp, NULL, done_v, chunk);
            if (!cur.err && chunk >= CDE_COPY) memcpy(hist, tmp + chunk - CDE_COPY, sizeof hist);
            src_p = tmp;
        } else {
            memcpy(tmp, hist, sizeof hist);
            cde_resolve_scalar(&R, &cur, sym + pos - CDE_COPY, tmp, NULL, CDE_COPY, CDE_COPY + chunk);
            if (!cur.err && chunk >= CDE_COPY) memcpy(hist, tmp + chunk, sizeof hist);
            src_p = tmp + CDE_COPY;
        }
        if (cur.err) return AURA_ERR_CORRUPT;
        rc = rdict_narrow_range(src_p, out_u8 ? out_u8 + pos : NULL, out_i16 ? out_i16 + pos : NULL, chunk);
        if (rc != AURA_OK) return rc;
        pos += chunk;
    }
    if (cur.err || cur.ci != R.ncold) return AURA_ERR_CORRUPT;
    return (((cur.bpos + 7) >> 3) == (int64_t)raw_len) ? AURA_OK : AURA_ERR_CORRUPT;
}

static int rdict_dec_lane_narrow(BufR *outer_r, uint8_t *out_u8, int16_t *out_i16, int64_t n, RDictScratch *sc) {
    return rdict_dec_lane_narrow_sub(outer_r, out_u8, out_i16, n, sc, 0);
}

/* Decode a located record into flat buffers. count / total / body_len were bounds-checked at open. */
/* A chunk of byte_mode 2 (8.3): its clen bytes written at arena[at ..) from LZ sequences, whose matches reach back
   into the bytes of the record decoded before them (arena[0 .. at + bytes written so far)). Every length, offset and
   literal is checked against what is there before it is used. */
static int rdict_lz(BufR *r, uint8_t *arena, int64_t at, int64_t clen, RDictScratch *sc) {
    const uint64_t nseq = br_uv(r);
    /* a sequence writes at least DICT_LZ_MIN bytes: no more sequences than that allows */
    if (r->err || nseq > (uint64_t)clen / DICT_LZ_MIN) return AURA_ERR_CORRUPT;
    const int64_t ns = (int64_t)nseq, need = 3 * ns + 1;
    if (need > sc->lz_cap) {
        if ((uint64_t)need > SIZE_MAX / sizeof(int64_t)) return AURA_ERR_NOMEM;
        int64_t *nb = (int64_t *)realloc(sc->lz_buf, sizeof(int64_t) * (size_t)need);
        if (!nb) return AURA_ERR_NOMEM;
        sc->lz_buf = nb;
        sc->lz_cap = need;
    }
    int rc = rdict_ensure_u16(&sc->sym, &sc->sym_cap, ns + 1 + IL_W);
    if (rc != AURA_OK) return rc;
    int64_t *ll = sc->lz_buf, *ml = ll + ns + 1, *of = ml + ns;
    if (dec_lane_int_ex(r, ll, NULL, 0, NULL, 1, ns + 1, NULL, sc->sym, sc->sym_cap, sc->csym, sc->csym_cap, NULL, NULL) < 0 ||
        dec_lane_int_ex(r, ml, NULL, 0, NULL, 1, ns, NULL, sc->sym, sc->sym_cap, sc->csym, sc->csym_cap, NULL, NULL) < 0 ||
        dec_lane_int_ex(r, of, NULL, 0, NULL, 1, ns, NULL, sc->sym, sc->sym_cap, sc->csym, sc->csym_cap, NULL, NULL) < 0)
        return AURA_ERR_CORRUPT;
    int64_t nlit = 0;
    for (int64_t k = 0; k <= ns; k++) {
        if (ll[k] < 0 || ll[k] > clen - nlit) return AURA_ERR_CORRUPT;
        nlit += ll[k];
    }
    if (ns == 0) {
        if (nlit != clen) return AURA_ERR_CORRUPT;
        return rdict_dec_lane_narrow(r, arena + at, NULL, nlit, sc);
    }
    rc = rdict_ensure_nbuf(sc, (size_t)nlit);
    if (rc != AURA_OK) return rc;
    uint8_t *lit = sc->nbuf;
    rc = rdict_dec_lane_narrow(r, lit, NULL, nlit, sc);
    if (rc != AURA_OK) return rc;
    int64_t pos = at, li = 0, rep[3] = {1, 4, 8};
    const int64_t end = at + clen;
    for (int64_t k = 0; k <= ns; k++) {
        int64_t l = ll[k];
        if (l > end - pos) return AURA_ERR_CORRUPT;
        if (l > 0) {
            memcpy(arena + pos, lit + li, (size_t)l);
            pos += l;
            li += l;
        }
        if (k == ns) break;
        /* the offset: codes 0 .. 2 repeat one of the last three, else code - 2 is a new one */
        int64_t o;
        const int64_t c = of[k];
        if (c < 0) return AURA_ERR_CORRUPT;
        if (c < 3) {
            o = rep[c];
            for (int64_t q = c; q > 0; q--) rep[q] = rep[q - 1];
        } else {
            if (c - 2 > pos) return AURA_ERR_CORRUPT;
            o = c - 2;
            rep[2] = rep[1];
            rep[1] = rep[0];
        }
        rep[0] = o;
        const int64_t m = ml[k];
        if (m < 0 || m > end - pos - DICT_LZ_MIN || o < 1 || o > pos) return AURA_ERR_CORRUPT;
        const int64_t mlen = m + DICT_LZ_MIN;
        const uint8_t *src = arena + pos - o;
        uint8_t *dst = arena + pos;
        if (o >= mlen) {
            memcpy(dst, src, (size_t)mlen);
        } else if (o == 1) {
            memset(dst, src[0], (size_t)mlen);
        } else {
            /* Overlapping periodic run of period o: seed o bytes, then double (done_m is always 2^k * o). */
            memcpy(dst, src, (size_t)o);
            int64_t done_m = o;
            while (done_m < mlen) {
                int64_t step = mlen - done_m < done_m ? mlen - done_m : done_m;
                memcpy(dst + done_m, dst, (size_t)step);
                done_m += step;
            }
        }
        pos += mlen;
    }
    return (pos == end && li == nlit) ? AURA_OK : AURA_ERR_CORRUPT;
}

/* Decoded bytes of a scratch file written between two drops of its mapping from the process's memory */
#define SCRATCH_STEP (INT64_C(64) << 20)

/* beside: the file whose folder takes the bytes of the dictionary in a scratch file, NULL to keep them in memory */
static int rdict_decode(RDict *d, const char *beside) {
    int64_t count = d->count, total = d->total, dropped = 0;
    int64_t *offs = (int64_t *)malloc(sizeof(int64_t) * (size_t)(count + 1));
    uint8_t *arena = NULL;
    int scratch = 0;
    if (beside && aura_os_scratch_map(beside, total, &arena) == AURA_OK) scratch = 1;
    else if (beside && errno != ENOTSUP) {
        free(offs);
        return terr(AURA_ERR_IO, "cannot keep the %lld bytes of a text column in a scratch file beside '%s': %s",
                    (long long)total, beside, strerror(errno));
    } else arena = (uint8_t *)malloc((size_t)(total ? total : 1));
    int64_t *pre = NULL, *len = NULL;
    RDictScratch sc;
    memset(&sc, 0, sizeof sc);
    int rc = AURA_ERR_NOMEM;
    if (!offs || !arena) goto fail;
    if (count > 0) {
        int64_t cmax = count < DICT_CHUNK_MAX ? count : DICT_CHUNK_MAX;
        pre = (int64_t *)malloc(sizeof(int64_t) * (size_t)cmax);
        len = (int64_t *)malloc(sizeof(int64_t) * (size_t)cmax);
        if (!pre || !len) goto fail;
        if (rdict_ensure_u16(&sc.sym, &sc.sym_cap, cmax + IL_W) != AURA_OK) goto fail;
    }
    rc = AURA_ERR_CORRUPT;
    offs[0] = 0;
    BufR r = {d->body, d->body + d->body_len, 0};
    int64_t done = 0, used = 0;
    while (done < count) {
        if (scratch && used - dropped >= SCRATCH_STEP) { aura_os_scratch_drop(arena, total); dropped = used; }
        uint64_t n = br_uv(&r);
        uint8_t mode = br_u8(&r);
        if (r.err || n == 0 || n > DICT_CHUNK_MAX || n > (uint64_t)(count - done) || mode > (d->lz_ok ? 2 : 1)) goto fail;
        if (dec_lane_int_ex(&r, pre, NULL, 0, NULL, 1, (int64_t)n, NULL, sc.sym, sc.sym_cap, sc.csym, sc.csym_cap, NULL, NULL) < 0) goto fail;
        if (dec_lane_int_ex(&r, len, NULL, 0, NULL, 1, (int64_t)n, NULL, sc.sym, sc.sym_cap, sc.csym, sc.csym_cap, NULL, NULL) < 0) goto fail;
        /* Resolve lengths and check them all before touching the arena:
           0 <= len, prefix <= min(previous len, len), the chunk fits in what is left of total_bytes */
        int64_t room = total - used, clen = 0, sb = 0, prev_len = 0;
        for (uint64_t j = 0; j < n; j++) {
            int64_t p = pre[j], dl = len[j];
            if (dl < -prev_len || dl > room) goto fail;
            int64_t el = prev_len + dl;
            if (p < 0 || p > prev_len || p > el || el > room - clen) goto fail;
            len[j] = el;
            clen += el;
            sb += el - p;
            prev_len = el;
        }
        if (mode == 2) { /* LZ sequences over the record's bytes (8.3): no front coding */
            for (uint64_t j = 0; j < n; j++) if (pre[j]) goto fail;
            int lrc = rdict_lz(&r, arena, used, clen, &sc);
            if (lrc != AURA_OK) { rc = lrc; goto fail; }
            int64_t pos = used;
            for (uint64_t j = 0; j < n; j++) { pos += len[j]; offs[done + (int64_t)j + 1] = pos; }
            used = pos;
            done += (int64_t)n;
            continue;
        }
        if (mode == 0) {
            if (sb == clen) {
                /* All prefix lengths are 0: decode suffix bytes straight into arena with zero temp buffer. */
                int nrc = rdict_dec_lane_narrow(&r, arena + used, NULL, sb, &sc);
                if (nrc != AURA_OK) { rc = nrc; goto fail; }
                int64_t pos = used;
                for (uint64_t j = 0; j < n; j++) { pos += len[j]; offs[done + (int64_t)j + 1] = pos; }
                used = pos;
                done += (int64_t)n;
                continue;
            }
            int nrc = rdict_ensure_nbuf(&sc, (size_t)sb);
            if (nrc != AURA_OK) { rc = nrc; goto fail; }
            uint8_t *bv8 = sc.nbuf;
            nrc = rdict_dec_lane_narrow(&r, bv8, NULL, sb, &sc);
            if (nrc != AURA_OK) { rc = nrc; goto fail; }
            int64_t pos = used, k = 0;
            const uint8_t *pv = NULL;
            for (uint64_t j = 0; j < n; j++) {
                int64_t p = pre[j], el = len[j], suf = el - p;
                uint8_t *dst = arena + pos;
                if (p > 0) memcpy(dst, pv, (size_t)p);
                if (suf > 0) { memcpy(dst + p, bv8 + k, (size_t)suf); k += suf; }
                pv = dst;
                pos += el;
                offs[done + (int64_t)j + 1] = pos;
            }
            used = pos;
            done += (int64_t)n;
            continue;
        }
        /* mode == 1: deltas in [-255..255] over previous entry's bytes at positions < pl */
        if ((uint64_t)sb > SIZE_MAX / sizeof(int16_t)) { rc = AURA_ERR_NOMEM; goto fail; }
        int nrc = rdict_ensure_nbuf(&sc, sizeof(int16_t) * (size_t)(sb ? sb : 1));
        if (nrc != AURA_OK) { rc = nrc; goto fail; }
        int16_t *bv16 = (int16_t *)sc.nbuf;
        nrc = rdict_dec_lane_narrow(&r, NULL, bv16, sb, &sc);
        if (nrc != AURA_OK) { rc = nrc; goto fail; }
        int64_t pos = used, k = 0, pl = 0;
        const uint8_t *pv = NULL;
        uint32_t bad = 0;
        for (uint64_t j = 0; j < n; j++) {
            int64_t p = pre[j], el = len[j];
            uint8_t *dst = arena + pos;
            if (p > 0) memcpy(dst, pv, (size_t)p);
            int64_t mid = el < pl ? el : pl;
            for (int64_t q = p; q < mid; q++) {
                uint32_t v = (uint32_t)((int32_t)bv16[k++] + (int32_t)pv[q]);
                bad |= v;
                dst[q] = (uint8_t)v;
            }
            int64_t tail_q = mid > p ? mid : p;
            for (int64_t q = tail_q; q < el; q++) {
                uint32_t v = (uint32_t)(int32_t)bv16[k++];
                bad |= v;
                dst[q] = (uint8_t)v;
            }
            if (bad >> 8) goto fail;
            pv = dst;
            pl = el;
            pos += el;
            offs[done + (int64_t)j + 1] = pos;
        }
        used = pos;
        done += (int64_t)n;
    }
    if (r.err || r.p != r.end || used != total) goto fail;
    free(pre); free(len); rdict_scratch_free(&sc);
    d->offs  = offs;
    d->bytes = arena;
    d->scratch = (uint8_t)scratch;
    if (scratch) aura_os_scratch_drop(arena, total);
    return AURA_OK;

fail:
    free(offs);
    if (scratch) aura_os_scratch_unmap(arena, total); else free(arena);
    free(pre); free(len); rdict_scratch_free(&sc);
    return rc;
}

static void rdict_free(RDict *d) {
    free(d->offs);
    if (d->scratch) aura_os_scratch_unmap(d->bytes, d->total); else free(d->bytes);
}

/* The fields bw_logical writes (writer.c); ranges are checked by validate_schema */
static int br_logical_type(BufR *hr, AuraLogical *lg) {
    lg->type = br_u8(hr);
    switch (lg->type) {
    case AURA_T_TIMESTAMP: {
        lg->unit = br_u8(hr);
        uint64_t zl = br_uv(hr);
        if (hr->err || zl > AURA_MAX_TZ || hr->end - hr->p < (int64_t)zl) return AURA_ERR_CORRUPT;
        memcpy(lg->tz, hr->p, (size_t)zl);
        lg->tz[zl] = '\0';
        if (memchr(lg->tz, 0, (size_t)zl)) return AURA_ERR_CORRUPT; /* a NUL inside the zone name */
        hr->p += zl;
        break;
    }
    case AURA_T_TIME32: case AURA_T_TIME64: case AURA_T_DURATION: lg->unit = br_u8(hr); break;
    case AURA_T_DECIMAL:
        lg->dec_width = br_u8(hr);
        lg->dec_precision = br_u8(hr);
        if (lg->dec_width & AURA_DEC_PLACES) { /* Format 1.3: a places column (4.7) */
            lg->dec_width &= (uint8_t)~AURA_DEC_PLACES;
            if ((lg->dec_scale = br_u8(hr)) == 0) return AURA_ERR_CORRUPT;
        }
        break;
    case AURA_T_FIXED_BINARY: {
        uint64_t fw = br_uv(hr);
        if (fw > (1u << 24)) return AURA_ERR_CORRUPT;
        lg->fixed_width = (uint32_t)fw;
        break;
    }
    default: break;
    }
    lg->hold = br_u8(hr);
    lg->not_null = (uint8_t)((lg->hold & AURA_HOLD_NOT_NULL) != 0); /* Format 1.1 */
    lg->hold &= (uint8_t)~AURA_HOLD_NOT_NULL;
    if (lg->hold == AURA_HOLD_DICT) { lg->dict_index = br_u8(hr); lg->dict_ordered = br_u8(hr); }
    return hr->err ? AURA_ERR_CORRUPT : AURA_OK;
}

static int br_logical(BufR *hr, AuraColumn *sl) {
    uint64_t pos = br_uv(hr);
    if (hr->err || pos >= 2 * AURA_MAX_COLUMNS) return AURA_ERR_CORRUPT;
    sl->position = (uint32_t)pos;
    if (br_logical_type(hr, &sl->logical) != AURA_OK) return AURA_ERR_CORRUPT;
    sl->text_form = br_u8(hr);
    if (sl->text_form == AURA_TEXT_TEMPLATE) {
        sl->text_arg = br_u8(hr);
        if (hr->err || sl->text_arg < 1 || sl->text_arg > 64 || hr->end - hr->p < (int64_t)sl->text_arg)
            return AURA_ERR_CORRUPT;
        memcpy(sl->text_lit, hr->p, sl->text_arg);
        hr->p += sl->text_arg;
        sl->text_ndig = br_u8(hr);
        if (hr->err || sl->text_ndig < 1 || sl->text_ndig > 18 || hr->end - hr->p < (int64_t)sl->text_ndig)
            return AURA_ERR_CORRUPT;
        memcpy(sl->text_pos, hr->p, sl->text_ndig);
        hr->p += sl->text_ndig;
    } else if (sl->text_form == AURA_TEXT_UUID) {
        sl->text_arg = br_u8(hr);
    }
    /* the remaining ranges (positions in order, inside the width, the form fits the type) by validate_schema */
    return hr->err ? AURA_ERR_CORRUPT : AURA_OK;
}

/* The header fields bw_header writes (writer.c; docs/SPEC.md 3.2, 3.3): block rows, groups, the time column, the
   book type, the profile, the metadata, the column descriptions and a book's derived columns, into s (zeroed, with
   num_columns set). meta NULL (a saved plan): the header must hold no metadata. *derived is allocated here and
   belongs to the caller, also when this fails. */
static int br_header(BufR *hr, AuraSchema *s, AuraDerived **derived, MetaKV *meta, uint32_t *nmeta) {
    const uint32_t ncolumns = s->num_columns;
    memset(s->columns, 0, sizeof(AuraColumn) * (size_t)ncolumns);
    s->ts_column = -1;
    { uint64_t bt = br_uv(hr);
      if (hr->err || bt == 0 || bt > (1u << 24)) return AURA_ERR_CORRUPT;
      s->block_target = (uint32_t)bt; }
    s->num_groups   = br_u8(hr);
    if (hr->err || s->num_groups > AURA_MAX_GROUPS) return AURA_ERR_CORRUPT;
    for (int g = 0; g < s->num_groups; g++) {
        uint64_t gl = br_uv(hr);
        if (hr->err || gl >= AURA_MAX_NAME || hr->end - hr->p < (int64_t)gl) return AURA_ERR_CORRUPT;
        if (gl && memchr(hr->p, 0, (size_t)gl)) return AURA_ERR_CORRUPT; /* a name holds no zero byte */
        memcpy(s->group_names[g], hr->p, (size_t)gl);
        s->group_names[g][gl] = '\0';
        hr->p += gl;
        s->group_dirs[g] = (int8_t)br_u8(hr);
    }
    { uint16_t tsc = br_u16le(hr); s->ts_column = (tsc == AURA_NO_COLUMN) ? -1 : (int32_t)tsc; }
    s->key_mode = br_u8(hr);
    s->profile  = br_u8(hr);
    uint64_t nm     = br_uv(hr);
    if (hr->err || nm > AURA_MAX_META || (nm && !meta)) return AURA_ERR_CORRUPT;
    if (nmeta) *nmeta = (uint32_t)nm;
    for (uint32_t m = 0; m < (uint32_t)nm; m++) {
        uint64_t kl = br_uv(hr);
        if (hr->err || kl > 4096 || hr->end - hr->p < (int64_t)kl) return AURA_ERR_CORRUPT;
        meta[m].key = (char *)malloc((size_t)kl + 1);
        if (!meta[m].key) return AURA_ERR_NOMEM;
        memcpy(meta[m].key, hr->p, (size_t)kl);
        meta[m].key[kl] = '\0';
        hr->p += kl;
        uint64_t vl = br_uv(hr);
        if (hr->err || vl > (1ULL << 26) || hr->end - hr->p < (int64_t)vl) return AURA_ERR_CORRUPT;
        meta[m].len = (uint32_t)vl;
        if (vl) {
            meta[m].val = (uint8_t *)malloc((size_t)vl);
            if (!meta[m].val) return AURA_ERR_NOMEM;
            memcpy(meta[m].val, hr->p, (size_t)vl);
            hr->p += vl;
        }
    }

    for (uint32_t i = 0; i < ncolumns; i++) {
        AuraColumn *sl = &s->columns[i];
        uint64_t nl = br_uv(hr);
        if (hr->err || nl == 0 || nl >= AURA_MAX_NAME || hr->end - hr->p < (int64_t)nl) return AURA_ERR_CORRUPT;
        if (memchr(hr->p, 0, (size_t)nl)) return AURA_ERR_CORRUPT; /* a name holds no zero byte: it is a C string to every caller */
        memcpy(sl->name, hr->p, (size_t)nl);
        sl->name[nl] = '\0';
        hr->p += nl;
        if (br_logical(hr, sl) != AURA_OK) return AURA_ERR_CORRUPT;
        sl->phys_kind  = br_u8(hr);
        sl->axis       = br_u8(hr);
        sl->scale      = br_u8(hr);
        sl->column_flags = br_u8(hr);
        sl->pred_op    = br_u8(hr);
        if (sl->pred_op == AURA_OP_FLOAT_EXPR || sl->pred_op == AURA_OP_FOLLOW) {
            sl->pred_param = br_u8(hr); /* the planned form: FLOAT_EXPR's expression, FOLLOW's form (0 .. 3) */
            if (hr->err || sl->pred_param >= (sl->pred_op == AURA_OP_FLOAT_EXPR ? FEXPR_KERNELS : 4)) return AURA_ERR_CORRUPT;
        }
        sl->ref_a      = br_u16le(hr);
        sl->ref_b      = br_u16le(hr);
        sl->ctx_mode   = br_u8(hr);
        sl->ctx_column   = br_u16le(hr);
        sl->cond_column  = br_u16le(hr);
        sl->role         = br_u8(hr);
        if (hr->err) return AURA_ERR_CORRUPT;
        if (sl->logical.type == AURA_T_DECIMAL) {
            if (sl->logical.dec_scale == 0) sl->logical.dec_scale = sl->scale; /* checked by validate_schema */
            else if (sl->logical.dec_scale <= sl->scale) return AURA_ERR_CORRUPT;
        }
    }
    /* the derived columns of a book (7.9) */
    { uint64_t nd = br_uv(hr);
      if (hr->err || nd > AURA_MAX_COLUMNS) return AURA_ERR_CORRUPT;
      s->num_derived = (uint16_t)nd;
      if (nd && !(*derived = (AuraDerived *)calloc((size_t)nd, sizeof(AuraDerived)))) return AURA_ERR_NOMEM; }
    for (uint32_t k = 0; k < s->num_derived; k++) {
        AuraDerived *e = &(*derived)[k];
        uint64_t nl = br_uv(hr);
        if (hr->err || nl == 0 || nl >= AURA_MAX_NAME || hr->end - hr->p < (int64_t)nl) return AURA_ERR_CORRUPT;
        if (memchr(hr->p, 0, (size_t)nl)) return AURA_ERR_CORRUPT; /* a name holds no zero byte: it is a C string to every caller */
        memcpy(e->name, hr->p, (size_t)nl);
        hr->p += nl;
        uint64_t pos = br_uv(hr);
        if (hr->err || pos >= 2 * AURA_MAX_COLUMNS) return AURA_ERR_CORRUPT;
        e->position = (uint32_t)pos;
        if (br_logical_type(hr, &e->logical) != AURA_OK || e->logical.dec_scale) return AURA_ERR_CORRUPT; /* no places (4.7) */
        e->role = br_u8(hr);
        if ((e->role & AURA_ROLE_MASK) == AURA_ROLE_SIDE) {
            for (int v = 0; v < 2; v++) {
                uint64_t vl = br_uv(hr);
                if (hr->err || vl >= AURA_MAX_NAME || hr->end - hr->p < (int64_t)vl) return AURA_ERR_CORRUPT;
                e->value_len[v] = (uint8_t)vl;
                memcpy(e->value[v], hr->p, (size_t)vl);
                hr->p += vl;
            }
        } else {
            e->column = br_u16le(hr);
            e->group = br_u8(hr);
            uint64_t lv = br_uv(hr);
            if (hr->err || lv >= AURA_MAX_MSG_LEVELS) return AURA_ERR_CORRUPT;
            e->level = (uint32_t)lv;
            e->missing = br_u8(hr);
        }
        if (hr->err) return AURA_ERR_CORRUPT;
    }
    if (s->num_derived) s->book_flags = br_u8(hr);
    if (hr->err || hr->p != hr->end) return AURA_ERR_CORRUPT;
    if (s->profile > AURA_PROFILE_SMALL) return AURA_ERR_CORRUPT;
    if (validate_schema(s) != AURA_OK) return AURA_ERR_CORRUPT;
    if (validate_derived(s, *derived, s->num_derived) != AURA_OK) return AURA_ERR_CORRUPT;
    for (uint32_t i = 0; i < ncolumns; i++) /* a file stores the plan the writer chose, never "choose for me" */
        if (s->columns[i].pred_op == AURA_OP_AUTO || s->columns[i].ctx_mode == AURA_CTX_AUTO)
            return AURA_ERR_CORRUPT;
    return AURA_OK;
}

/* The notes area's own checksum line (3.1.1): its last 16 bytes are "crc32: " + 8 lower-case hex digits + "\n", the
   CRC-32 of the 496 bytes before them */
static int notes_crc_ok(const uint8_t *n) {
    char want[17];
    snprintf(want, sizeof want, "crc32: %08x\n", aura_crc32(n, AURA_NOTES_BYTES - 16, 0));
    return memcmp(n + AURA_NOTES_BYTES - 16, want, 16) == 0;
}

/* The dictionary section [d0, d1) of file f (3.6, 8.2): one record per STR or text-form column, located (bodies are
   decoded and their checksums checked on first use); the section must hold them exactly */
static int dict_section_parse(AuraFile *f, const uint8_t *d0, const uint8_t *d1) {
    const uint32_t ncolumns = f->schema.num_columns;
    BufR dr = {d0, d1, 0};
    for (uint32_t i = 0; i < ncolumns; i++) {
        if (!col_has_dict(&f->schema.columns[i])) continue;
        RDict *d = &f->dicts[i];
        d->lz_ok = f->version >= AURA_VERSION_11;
        const uint8_t *rec = dr.p;
        uint64_t cnt  = br_uv(&dr);
        if (dr.err) return AURA_ERR_CORRUPT;
        if (cnt == 0) continue; /* an empty dictionary is its count alone (8.2): nothing to decode or check */
        uint64_t tot  = br_uv(&dr);
        uint64_t blen = br_uv(&dr);
        if (dr.err || blen > (uint64_t)(dr.end - dr.p)) return AURA_ERR_CORRUPT;
        d->body     = dr.p;
        d->body_len = (int64_t)blen;
        dr.p += blen;
        d->rec      = rec;
        d->rec_len  = dr.p - rec;
        d->rec_crc  = br_u32le(&dr);
        if (dr.err) return AURA_ERR_CORRUPT;
        /* Bounds: ids are int32; every chunk takes >= DICT_MIN_CHUNK bytes and holds <= DICT_CHUNK_MAX entries;
           decoded memory (bytes + 8 B per offset) stays within DICT_SLACK + DICT_RATIO * body_len. */
        uint64_t budget = blen > (UINT64_MAX - DICT_SLACK) / DICT_RATIO ? UINT64_MAX : DICT_SLACK + DICT_RATIO * blen;
        if (cnt > INT32_MAX || cnt > (blen / DICT_MIN_CHUNK) * DICT_CHUNK_MAX ||
            tot > budget || 8 * cnt > budget - tot)
            return AURA_ERR_CORRUPT;
        d->count = (int64_t)cnt;
        d->total = (int64_t)tot;
        f->str_count[i] = (int64_t)cnt;
    }
    if (dr.err || dr.p != dr.end) return AURA_ERR_CORRUPT;
    return AURA_OK;
}

/* Parse container from memory slice */
static int parse_aura_container(AuraFile *f, int verify_crc) {
    if (f->len < 16) return AURA_ERR_CORRUPT;
    const uint8_t *p = f->data;
    if (memcmp(p, "AURA", 4) != 0) return AURA_ERR_CORRUPT;
    /* before the length: a small file of an older version is shorter */
    if (p[4] < AURA_VERSION || p[4] > AURA_VERSION_MAX) return AURA_ERR_VERSION;
    f->version = p[4];
    if (f->len < AURA_MIN_FILE) return AURA_ERR_CORRUPT;
    if (p[5] & ~(AURA_F_CHILD_AXIS | AURA_F_HAS_META))
        return AURA_ERR_VERSION; /* a feature this reader lacks */
    uint16_t ncolumns = rd16le(p + 6);
    uint32_t hlen   = rd32le(p + 8);
    uint32_t hcrc   = rd32le(p + 12);
    if (ncolumns == 0 || ncolumns > AURA_MAX_COLUMNS || (int64_t)AURA_HEADER_OFFSET + (int64_t)hlen + AURA_TRAILER_LEN > f->len)
        return AURA_ERR_CORRUPT;
    const uint8_t *h0 = p + AURA_HEADER_OFFSET; /* the plan text and the header follow the notes area */

    /* the header checksum covers the prefix, the plan text and the header: not the notes area, which has its own
       (an edit of the notes can never make the file invalid) */
    if (verify_crc) {
        uint32_t calc = aura_crc32(p, 12, 0);
        calc = aura_crc32(h0, hlen, calc);
        if (calc != hcrc) return AURA_ERR_CRC;
    }

    /* Trailer: index_offset | dict_offset | num_blocks | footer_crc32 | attach_dir_len | "AIX1".
       Footer = dictionary section [dict_off, idx_off) + block directory [idx_off, attach_dir_off)
              + optional attachment directory [attach_dir_off, foot_end). */
    const uint8_t *tr = p + f->len - AURA_TRAILER_LEN;
    if (memcmp(tr + 28, "AIX1", 4) != 0) return AURA_ERR_CORRUPT;
    uint64_t idx_off  = rd64le(tr);
    uint64_t dict_off = rd64le(tr + 8);
    uint32_t nblocks  = rd32le(tr + 16);
    uint32_t fcrc     = rd32le(tr + 20);
    uint32_t adir_len = rd32le(tr + 24);
    uint64_t data0    = (uint64_t)AURA_HEADER_OFFSET + hlen;
    uint64_t foot_end = (uint64_t)(f->len - AURA_TRAILER_LEN);
    if (dict_off < data0 || dict_off > idx_off || idx_off > foot_end ||
        (uint64_t)adir_len > foot_end - idx_off)
        return AURA_ERR_CORRUPT;
    uint64_t attach_dir_off = foot_end - (uint64_t)adir_len;
    int64_t idx_len = (int64_t)(attach_dir_off - idx_off);
    if (verify_crc && aura_crc32(p + dict_off, (int64_t)(foot_end - dict_off), 0) != fcrc)
        return AURA_ERR_CRC;

    /* The plan text (5.5): for people; skipped, never parsed (the column descriptions below are what a reader runs) */
    BufR hr = {h0, h0 + hlen, 0};
    { uint64_t tl = br_uv(&hr);
      if (hr.err || tl > (uint64_t)(hr.end - hr.p)) return AURA_ERR_CORRUPT;
      f->plan_text = hr.p;
      f->plan_text_len = (int64_t)tl;
      hr.p += tl; }
    /* Parse Schema Header. f came zeroed from file_alloc: aura_schema_init's other fields, without clearing all of
       AuraSchema's columns (sized by the build's limit) again */
    f->schema.num_columns    = ncolumns;
    { int rc = br_header(&hr, &f->schema, &f->derived, f->meta, &f->nmeta);
      if (rc != AURA_OK) return rc; }
    /* a feature of Format 1.1 needs the version byte 12: a file of version 11 that holds one is damaged */
    if (schema_version(&f->schema, f->derived) > f->version) return AURA_ERR_CORRUPT;
    f->deps_mask = (AuraMask *)calloc(ncolumns, sizeof(AuraMask));
    f->str_count = (int64_t *)calloc(ncolumns, sizeof(int64_t));
    f->dicts = (RDict *)calloc(ncolumns, sizeof(RDict));
    if (!f->deps_mask || !f->str_count || !f->dicts) return AURA_ERR_NOMEM;
    compute_deps_masks(&f->schema, f->deps_mask);
    memset(f->key_slot, -1, sizeof f->key_slot);
    f->nkey_cols = 0;
    for (uint32_t i = 0; i < ncolumns; i++)
        if (f->schema.columns[i].column_flags & AURA_COL_KEY_STATS) {
            f->key_slot[i] = (int8_t)f->nkey_cols;
            f->key_cols[f->nkey_cols++] = i;
        }

    /* Locate the dictionary records (one per STR or text-form column, column order); bodies are decoded on
       first use */
    { int rc = dict_section_parse(f, p + dict_off, p + idx_off);
      if (rc != AURA_OK) return rc; }

    /* Parse Block Directory (an entry takes >= 9 bytes, 10 with child rows, plus 1 byte per key_stats column) */
    uint64_t min_entry = (uint64_t)(f->schema.num_groups > 0 ? 10 : 9) + (uint64_t)f->nkey_cols;
    if ((uint64_t)nblocks > (uint64_t)idx_len / min_entry) return AURA_ERR_CORRUPT;
    f->nblocks = nblocks;
    if (nblocks > 0) {
        f->blocks = (AuraBlockInfo *)calloc(nblocks, sizeof(AuraBlockInfo));
        if (!f->blocks) return AURA_ERR_NOMEM;
        if (f->nkey_cols > 0) {
            f->key_stats = (KeyBlkStat *)calloc((size_t)nblocks * f->nkey_cols, sizeof(KeyBlkStat));
            if (!f->key_stats) return AURA_ERR_NOMEM;
        }
    }
    uint64_t kset_cap = 0;
    BufR ir = {p + idx_off, p + idx_off + idx_len, 0};
    uint64_t cur_off = 0, blocks_end = data0;
    int64_t  cur_ts = 0, p_acc = 0, c_acc = 0;
    for (uint32_t b = 0; b < nblocks; b++) {
        AuraBlockInfo *bi = &f->blocks[b];
        cur_off += br_uv(&ir);
        bi->offset      = cur_off;
        bi->len         = br_uv(&ir);
        bi->parent_rows = (int64_t)br_uv(&ir);
        bi->child_rows  = (f->schema.num_groups > 0) ? (int64_t)br_uv(&ir) : 0;
        cur_ts          = wadd(cur_ts, br_sv(&ir));
        bi->min_ts      = cur_ts;
        bi->max_ts      = wadd(cur_ts, (int64_t)br_uv(&ir));
        bi->crc32       = br_u32le(&ir);
        bi->parent_row0 = p_acc;
        bi->child_row0  = c_acc;
        /* Blocks lie in [data0, dict_off); written blocks never exceed block_target parent rows, nor the
           writer's level budget (one message may exceed it on its own, up to AURA_MAX_MSG_LEVELS) */
        int64_t c_cap = 4 * (int64_t)f->schema.block_target > 262144 ? 4 * (int64_t)f->schema.block_target : 262144;
        if (bi->parent_rows <= 1) c_cap = AURA_MAX_MSG_LEVELS;
        if (ir.err || bi->parent_rows < 0 || bi->child_rows < 0 ||
            (uint64_t)bi->parent_rows > f->schema.block_target || bi->child_rows > c_cap ||
            (bi->parent_rows == 0 && bi->child_rows != 0) ||
            bi->parent_rows > INT64_MAX - p_acc || bi->child_rows > INT64_MAX - c_acc ||
            bi->offset < data0 || bi->len > dict_off || bi->offset > dict_off - bi->len)
            return AURA_ERR_CORRUPT;
        for (uint32_t k = 0; k < f->nkey_cols; k++) {
            const uint32_t col = f->key_cols[k];
            const AuraColumn *kc = &f->schema.columns[col];
            KeyBlkStat *ks = &f->key_stats[(size_t)b * f->nkey_cols + k];
            const uint8_t tag = br_u8(&ir);
            if (ir.err) return AURA_ERR_CORRUPT;
            ks->has_null = (uint8_t)(tag & 1u);
            ks->is_range = (uint8_t)((tag >> 1) & 1u);
            const uint8_t cnt = (uint8_t)(tag >> 2);
            if (ks->has_null && !(kc->column_flags & AURA_COL_NULLABLE)) return AURA_ERR_CORRUPT;
            if (ks->is_range && cnt != 0) return AURA_ERR_CORRUPT;
            if (!ks->is_range && cnt > AURA_KEY_SET_MAX) return AURA_ERR_CORRUPT;
            if (bi->parent_rows == 0 && (ks->has_null || ks->is_range || cnt > 0)) return AURA_ERR_CORRUPT;
            if (bi->parent_rows > 0 && !ks->has_null && !ks->is_range && cnt == 0) return AURA_ERR_CORRUPT;
            const int is_str = kc->phys_kind == AURA_KIND_STR;
            const int is_u = col_key_is_unsigned(kc);
            const uint64_t bias = is_u ? 0 : (UINT64_C(1) << 63);
            const uint64_t max_u = is_str ? (f->str_count[col] > 0 ? (uint64_t)f->str_count[col] - 1 : 0) : UINT64_MAX;
            if (ks->is_range) {
                if (is_str && f->str_count[col] == 0) return AURA_ERR_CORRUPT;
                uint64_t lo_raw = is_u ? br_uv(&ir) : (uint64_t)br_sv(&ir);
                uint64_t span = br_uv(&ir);
                if (ir.err) return AURA_ERR_CORRUPT;
                uint64_t lo_u = lo_raw ^ bias;
                if (lo_u > max_u || span > max_u - lo_u) return AURA_ERR_CORRUPT;
                ks->lo = lo_raw;
                ks->hi = (lo_u + span) ^ bias;
            } else if (cnt > 0) {
                if (is_str && f->str_count[col] == 0) return AURA_ERR_CORRUPT;
                if (f->key_set_len + cnt > kset_cap) {
                    uint64_t nc = kset_cap ? kset_cap * 2 : 256;
                    while (nc < f->key_set_len + cnt) nc *= 2;
                    uint64_t *nv = (uint64_t *)realloc(f->key_set_vals, sizeof(uint64_t) * (size_t)nc);
                    if (!nv) return AURA_ERR_NOMEM;
                    f->key_set_vals = nv;
                    kset_cap = nc;
                }
                ks->count = cnt;
                ks->set_off = f->key_set_len;
                uint64_t first_raw = is_u ? br_uv(&ir) : (uint64_t)br_sv(&ir);
                if (ir.err) return AURA_ERR_CORRUPT;
                uint64_t prev_u = first_raw ^ bias;
                if (prev_u > max_u) return AURA_ERR_CORRUPT;
                f->key_set_vals[f->key_set_len++] = first_raw;
                for (uint8_t j = 1; j < cnt; j++) {
                    uint64_t gap = br_uv(&ir);
                    if (ir.err || gap == UINT64_MAX) return AURA_ERR_CORRUPT;
                    uint64_t step = gap + 1;
                    if (step > max_u - prev_u) return AURA_ERR_CORRUPT;
                    prev_u += step;
                    f->key_set_vals[f->key_set_len++] = prev_u ^ bias;
                }
                ks->lo = first_raw;
                ks->hi = prev_u ^ bias;
            }
        }
        if (bi->offset + bi->len > blocks_end) blocks_end = bi->offset + bi->len;
        p_acc += bi->parent_rows;
        c_acc += bi->child_rows;
    }
    if (ir.err || ir.p != ir.end) return AURA_ERR_CORRUPT;
    f->tot_parent = p_acc;
    f->tot_child  = c_acc;

    /* Parse optional attachment directory (docs/SPEC.md 3.8). Unknown codecs are accepted here so normal readers
       skip attachments cleanly; payloads lie in [blocks_end, dict_off), non-overlapping and in order. */
    if (adir_len > 0) {
        BufR ar = {p + attach_dir_off, p + foot_end, 0};
        uint64_t na = br_uv(&ar);
        if (ar.err || na == 0 || na > AURA_MAX_ATTACHMENTS) return AURA_ERR_CORRUPT;
        f->attachments = (AuraAttachmentInfo *)calloc((size_t)na, sizeof(AuraAttachmentInfo));
        if (!f->attachments) return AURA_ERR_NOMEM;
        f->nattachments = (uint32_t)na;
        uint64_t prev_end = blocks_end;
        for (uint32_t k = 0; k < (uint32_t)na; k++) {
            AuraAttachmentInfo *a = &f->attachments[k];
            uint64_t nl = br_uv(&ar);
            if (ar.err || nl == 0 || nl >= AURA_MAX_NAME || ar.end - ar.p < (int64_t)nl) return AURA_ERR_CORRUPT;
            if (memchr(ar.p, 0, (size_t)nl) || utf8_bad(ar.p, (int64_t)nl) >= 0) return AURA_ERR_CORRUPT;
            memcpy(a->name, ar.p, (size_t)nl);
            a->name[nl] = '\0';
            ar.p += nl;
            for (uint32_t j = 0; j < k; j++)
                if (strcmp(f->attachments[j].name, a->name) == 0) return AURA_ERR_CORRUPT;
            a->codec      = br_u8(&ar);
            a->flags      = br_u8(&ar);
            a->offset     = br_uv(&ar);
            a->stored_len = br_uv(&ar);
            a->raw_len    = br_uv(&ar);
            a->crc32      = br_u32le(&ar);
            if (ar.err) return AURA_ERR_CORRUPT;
            if (a->offset < prev_end || a->stored_len > dict_off || a->offset > dict_off - a->stored_len)
                return AURA_ERR_CORRUPT;
            if (a->codec == AURA_ATTACH_RAW && a->stored_len != a->raw_len) return AURA_ERR_CORRUPT;
            if (a->codec == AURA_ATTACH_RANS) {
                if (a->raw_len == 0) {
                    if (a->stored_len != 0) return AURA_ERR_CORRUPT;
                } else {
                    uint64_t budget = a->stored_len > (UINT64_MAX - DICT_SLACK) / DICT_RATIO
                                    ? UINT64_MAX : DICT_SLACK + DICT_RATIO * a->stored_len;
                    if (a->stored_len == 0 || a->raw_len > budget || a->raw_len > (uint64_t)INT64_MAX)
                        return AURA_ERR_CORRUPT;
                }
            }
            prev_end = a->offset + a->stored_len;
        }
        if (ar.err || ar.p != ar.end) return AURA_ERR_CORRUPT;
    }
    return AURA_OK;
}

static AuraFile *file_alloc(void) {
    AuraFile *f = (AuraFile *)malloc(sizeof(AuraFile));
    if (!f) return NULL;
    /* Partial zeroing: skip the 1,024-slot schema.columns array (~230 KiB); br_header zeros [0..ncolumns). */
    memset(f, 0, offsetof(AuraFile, schema) + offsetof(AuraSchema, columns));
    const size_t after = offsetof(AuraFile, schema) + sizeof(AuraSchema);
    memset((uint8_t *)f + after, 0, sizeof(AuraFile) - after);
    if (aura_mutex_init(&f->dict_mu) != 0) { free(f); return NULL; }
    if (aura_cond_init(&f->dict_cv) != 0) { aura_mutex_destroy(&f->dict_mu); free(f); return NULL; }
    memset(f->key_slot, -1, sizeof f->key_slot);
    return f;
}

static int file_open_mem(AuraFile **out, const uint8_t *data, int64_t len, int verify_crc) {
    if (!out || !data || len < 0) return AURA_ERR_ARGS;
    if (isa_check() != AURA_OK) return AURA_ERR_ISA;
    if (len < 16) return AURA_ERR_CORRUPT;
    AuraFile *f = file_alloc();
    if (!f) return AURA_ERR_NOMEM;
    f->data = data;
    f->len  = len;
    int rc = parse_aura_container(f, verify_crc);
    if (rc != AURA_OK) { aura_file_close(f); return rc; }
    *out = f;
    return AURA_OK;
}

static int file_open_path(AuraFile **out, const char *path, int verify_crc) {
    if (!out || !path) return AURA_ERR_ARGS;
    if (isa_check() != AURA_OK) return AURA_ERR_ISA;
    const uint8_t *map = NULL;
    int64_t len = 0;
    int rc = aura_os_mmap_ro(path, &map, &len);
    if (rc != AURA_OK) return rc;

    AuraFile *f = file_alloc();
    if (!f) { aura_os_munmap_ro(map, len); return AURA_ERR_NOMEM; }
    f->data    = map;
    f->len     = len;
    f->is_mmap = 1;
    rc = parse_aura_container(f, verify_crc);
    if (rc != AURA_OK) { aura_file_close(f); return rc; }
    *out = f;
    return AURA_OK;
}

/* Why the core refused to open a file (aura_last_error): head = its first bytes (len of them), tail = its last 4 */
static int open_failure(int rc, const uint8_t *head, int64_t len, const uint8_t *tail, const char *what,
                        const char *hint) {
    if (rc == AURA_ERR_ISA)
        return terr(rc, "cannot read %s: AURA_ISA names an instruction set this CPU or build does not have (it has: "
                        "%s)", what, aura_isa_list());
    if (rc == AURA_ERR_NOMEM) return terr(rc, "cannot read %s: out of memory", what);
    if (rc == AURA_ERR_CORRUPT && len >= 4 && len < AURA_MIN_FILE && memcmp(head, "AURA", 4) == 0)
        return terr(rc, "cannot read %s: it is truncated (%lld bytes; an Aura file has at least %d: the 16-byte prefix, "
                        "the %d-byte notes area and the %d-byte trailer)", what, (long long)len, AURA_MIN_FILE,
                        AURA_NOTES_BYTES, AURA_TRAILER_LEN);
    if (len < 16 || memcmp(head, "AURA", 4) != 0)
        return terr(AURA_ERR_CORRUPT, len ? "%s is not an Aura file (it does not start with the bytes 'AURA')%s"
                                          : "%s is empty, not an Aura file%s", what, hint);
    if (rc == AURA_ERR_VERSION) {
        int v = head[4];
        if (v < AURA_VERSION || v > AURA_VERSION_MAX)
            return terr(rc, "cannot read %s: it is Aura format version %d, this release reads versions %d to %d (formats "
                        "%s to %s).%s", what, v, AURA_VERSION, AURA_VERSION_MAX, AURA_FORMAT_STR, AURA_FORMAT_MAX_STR,
                        v < AURA_VERSION
                        ? " Files of a pre-1.0 format version cannot be read by this release: write the data again "
                          "from its source (re-encode)."
                        : " It was written by a newer release of Aura: read it with that release or a later one.");
        return terr(rc, "cannot read %s: it uses a format feature this release does not know (prefix flags 0x%02x); "
                        "it was written by a newer release of Aura, read it with that release or a later one",
                    what, head[5]);
    }
    if (rc == AURA_ERR_CORRUPT) {
        if (memcmp(tail, "AIX1", 4) != 0)
            return terr(rc, "cannot read %s: it is truncated or its end is damaged (no 'AIX1' trailer)", what);
        return terr(rc, "cannot read %s: it is damaged (its header, block directory or dictionaries do not check out)",
                    what);
    }
    if (rc == AURA_ERR_CRC) return terr(rc, "cannot read %s: checksum mismatch, the file is damaged", what);
    return terr(rc, "cannot read %s: %s", what, aura_strerror(rc));
}

int aura_file_open_mem(AuraFile **out, const uint8_t *data, int64_t len, int verify_crc) {
    int rc = file_open_mem(out, data, len, verify_crc);
    if (rc == AURA_OK || !out || !data || len < 0) return rc;
    static const uint8_t none[4] = {0};
    return open_failure(rc, data, len, len >= 4 ? data + len - 4 : none, "the buffer", "");
}

int aura_file_open_path(AuraFile **out, const char *path, int verify_crc) {
    int rc = file_open_path(out, path, verify_crc);
    if (rc == AURA_OK || !out || !path) return rc;
    char what[600];
    snprintf(what, sizeof what, "'%.580s'", path);
    if (rc == AURA_ERR_IO) {
        int e = errno;
        if (e == ENOTSUP)
            return terr(rc, "%s is not a regular file (a FIFO, device or socket), not an Aura file", what);
        return terr(rc, e == ENOENT ? "no such file: %s" : e == EISDIR ? "%s is a directory, not an Aura file"
                                                                       : "cannot read %s: %s", what, strerror(e));
    }
    uint8_t head[16] = {0}, tail[4] = {0};
    int64_t len = 0;
    FILE *fp = aura_os_fopen_rb(path);
    if (fp) {
        len = (int64_t)fread(head, 1, sizeof head, fp);
        if (len >= 4 && aura_os_fseek64(fp, -4, SEEK_END) == 0 && fread(tail, 1, 4, fp) != 4) memset(tail, 0, 4);
        if (len == 16 && aura_os_fseek64(fp, 0, SEEK_END) == 0) len = aura_os_ftell64(fp);
        fclose(fp);
    }
    /* a table file of another format: say how to bring it in */
    static const char *const ext[] = {".csv", ".csv.gz", ".parquet", ".pq", ".arrow", ".feather", ".json"};
    const char *hint = "";
    size_t pl = strlen(path);
    for (size_t k = 0; k < sizeof ext / sizeof ext[0]; k++) {
        size_t el = strlen(ext[k]);
        if (pl >= el && !aura_strncasecmp(path + pl - el, ext[k], el))
            hint = " - load it with pandas/pyarrow/polars and store it with aura.write(path, table)";
    }
    return open_failure(rc, head, len, tail, what, hint);
}

void aura_file_close(AuraFile *f) {
    if (!f) return;
    if (f->is_mmap && f->data) aura_os_munmap_ro(f->data, f->len);
    free(f->blocks);
    for (uint32_t m = 0; m < f->nmeta; m++) { free(f->meta[m].key); free(f->meta[m].val); }
    for (uint32_t i = 0; f->dicts && i < f->schema.num_columns; i++) { rdict_free(&f->dicts[i]); }
    free(f->spill_beside);
    free(f->dicts);
    free(f->str_count);
    free(f->deps_mask);
    free(f->derived);
    free(f->attachments);
    free(f->key_stats);
    free(f->key_set_vals);
    aura_cond_destroy(&f->dict_cv);
    aura_mutex_destroy(&f->dict_mu);
    free(f);
}

const AuraSchema    *aura_file_schema(const AuraFile *f) { return f ? &f->schema : NULL; }
const AuraDerived   *aura_file_derived(const AuraFile *f, uint32_t k) {
    return f && k < f->schema.num_derived ? &f->derived[k] : NULL;
}
int64_t              aura_file_num_blocks(const AuraFile *f) { return f ? f->nblocks : 0; }
int64_t              aura_file_parent_rows(const AuraFile *f) { return f ? f->tot_parent : 0; }
int64_t              aura_file_child_rows(const AuraFile *f) { return f ? f->tot_child : 0; }
const AuraBlockInfo *aura_file_block_info(const AuraFile *f, int64_t b) {
    return (f && b >= 0 && b < f->nblocks) ? &f->blocks[b] : NULL;
}

void aura_file_deps_mask(const AuraFile *f, const AuraMask *want_mask, AuraMask *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!f || !want_mask) return;
    for (uint32_t i = 0; i < f->schema.num_columns; i++)
        if (mask_has(want_mask, i)) mask_or(out, &f->deps_mask[i]);
}

uint32_t aura_file_str_count(const AuraFile *f, uint32_t column_idx) {
    return (f && column_idx < f->schema.num_columns) ? (uint32_t)f->dicts[column_idx].count : 0;
}

int aura_file_spill(AuraFile *f, const char *beside) {
    if (!f || !beside) return AURA_ERR_ARGS;
    const size_t n = strlen(beside) + 1;
    char *p = (char *)malloc(n);
    if (!p) return AURA_ERR_NOMEM;
    memcpy(p, beside, n);
    free(f->spill_beside);
    f->spill_beside = p;
    f->spill_over = text_memory();
    return AURA_OK;
}

/* Decode a dictionary once; concurrent readers of different columns decode in parallel outside dict_mu, while
   concurrent readers of the same column wait on dict_cv until the first finishes.
   The AuraFile is logically const: only this lazily filled cache is written. */
static int file_dict_load(const AuraFile *cf, uint32_t column_idx) {
    AuraFile *f = (AuraFile *)cf;
    RDict *d = &f->dicts[column_idx];
    int st = __atomic_load_n(&d->state, __ATOMIC_ACQUIRE);
    if (st == 1 || st < 0) return st > 0 ? AURA_OK : st;
    aura_mutex_lock(&f->dict_mu);
    for (;;) {
        st = __atomic_load_n(&d->state, __ATOMIC_RELAXED);
        if (st == 1 || st < 0) {
            aura_mutex_unlock(&f->dict_mu);
            return st > 0 ? AURA_OK : st;
        }
        if (st == 0) {
            __atomic_store_n(&d->state, 2, __ATOMIC_RELAXED);
            break;
        }
        aura_cond_wait(&f->dict_cv, &f->dict_mu);
    }
    const char *beside = (f->spill_beside && d->total > f->spill_over) ? f->spill_beside : NULL;
    aura_mutex_unlock(&f->dict_mu);

    /* Per SPEC 2.4 & 8.4, rec_crc32 is always checked when a non-empty dictionary record is decoded. */
    int rc = (d->rec && aura_crc32(d->rec, d->rec_len, 0) != d->rec_crc) ? AURA_ERR_CRC : rdict_decode(d, beside);
    st = (rc == AURA_OK) ? 1 : rc;

    aura_mutex_lock(&f->dict_mu);
    __atomic_store_n(&d->state, st, __ATOMIC_RELEASE);
    aura_cond_broadcast(&f->dict_cv);
    aura_mutex_unlock(&f->dict_mu);
    return st > 0 ? AURA_OK : st;
}

int aura_file_str_dict(const AuraFile *f, uint32_t column_idx, int64_t *out_count,
                       const int64_t **out_offsets, const uint8_t **out_bytes) {
    if (!f || column_idx >= f->schema.num_columns || !col_has_dict(&f->schema.columns[column_idx]) ||
        !out_count || !out_offsets || !out_bytes)
        return AURA_ERR_ARGS;
    int rc = file_dict_load(f, column_idx);
    if (rc != AURA_OK) return rc;
    const RDict *d = &f->dicts[column_idx];
    *out_count   = d->count;
    *out_offsets = d->offs;
    *out_bytes   = d->bytes;
    return AURA_OK;
}

uint32_t       aura_file_meta_count(const AuraFile *f) { return f ? f->nmeta : 0; }
const char    *aura_file_meta_key(const AuraFile *f, uint32_t idx) { return (f && idx < f->nmeta) ? f->meta[idx].key : NULL; }
const uint8_t *aura_file_meta_val(const AuraFile *f, uint32_t idx, uint32_t *out_len) {
    if (!f || idx >= f->nmeta) return NULL;
    if (out_len) *out_len = f->meta[idx].len;
    return f->meta[idx].val;
}

/* Key of a stored time value that compares as the value does in `order` (AURA_ORDER_*): +0.0 and -0.0 get
   the same key, NaNs sort beyond the infinities. Returns 0 for a value that is not a bit pattern of the
   order (a float32 / float16 order holds 0 .. 2^32 - 1 / 2^16 - 1). */
static int ts_key(int order, int64_t v, int64_t *key) {
    if (order == AURA_ORDER_UINT64) { *key = (int64_t)((uint64_t)v ^ (1ULL << 63)); return 1; }
    if (order == AURA_ORDER_F64) { *key = v < 0 ? -(v & INT64_MAX) : v; return 1; }
    if (order == AURA_ORDER_F32 || order == AURA_ORDER_F16) {
        int64_t sign = (order == AURA_ORDER_F32) ? (1LL << 31) : (1LL << 15);
        if (v < 0 || v >= 2 * sign) return 0;
        *key = v >= sign ? -(v - sign) : v;
        return 1;
    }
    *key = v;
    return 1;
}

/* The stored value of a key of ts_key (+0.0 for the key of both zeros) */
static int64_t ts_unkey(int order, int64_t key) {
    if (order == AURA_ORDER_UINT64) return (int64_t)((uint64_t)key ^ (1ULL << 63));
    if (order == AURA_ORDER_F64) return key < 0 ? (int64_t)((uint64_t)-key | (1ULL << 63)) : key;
    if (order == AURA_ORDER_F32) return key < 0 ? -key + (1LL << 31) : key;
    if (order == AURA_ORDER_F16) return key < 0 ? -key + (1LL << 15) : key;
    return key;
}

/* A NaN of a float order (magnitude bits above the infinity's) */
static int ts_is_nan(int order, int64_t v) {
    if (order == AURA_ORDER_F64) return (uint64_t)(v & INT64_MAX) > 0x7FF0000000000000ULL;
    if (order == AURA_ORDER_F32) return (v & 0x7FFFFFFF) > 0x7F800000;
    if (order == AURA_ORDER_F16) return (v & 0x7FFF) > 0x7C00;
    return 0;
}

/* Keys [*lo, *hi] that hold every non-NaN time of a block whose stored times lie in [mn, mx] as int64
   (the block directory; mn <= mx). Where the int64 order and `order` disagree (values of both signs of a
   float, both halves of uint64) or an end is a NaN, that end is open: the result has bit 0 set when *lo
   may lie far below the block's smallest key, bit 1 when *hi may lie far above its largest. */
static int ts_key_range(int order, int64_t mn, int64_t mx, int64_t *lo, int64_t *hi) {
    int64_t a, b;
    *lo = INT64_MIN;
    *hi = INT64_MAX;
    if (!ts_key(order, mn, &a) || !ts_key(order, mx, &b)) return 3; /* not bit patterns of the order */
    int64_t sign = order == AURA_ORDER_F32 ? (1LL << 31) : order == AURA_ORDER_F16 ? (1LL << 15)
                 : order == AURA_ORDER_F64 ? 0 : -1;
    if (order == AURA_ORDER_UINT64 && mn < 0 && mx >= 0) return 3;
    if (sign >= 0 && mn < sign && mx >= sign) {
        /* both signs: the positive part ends at the largest int64 (F64), the negative part at it (F32/F16) */
        if (sign == 0) { *hi = b; return ts_is_nan(order, mx) ? 3 : 1; }
        *lo = b;
        return ts_is_nan(order, mx) ? 3 : 2;
    }
    int neg = (sign == 0 && mx < 0) || (sign > 0 && mn >= sign);
    int64_t vlo = neg ? mx : mn, vhi = neg ? mn : mx;
    int open = 0;
    if (ts_is_nan(order, vlo)) open |= 1; else *lo = neg ? b : a;
    if (ts_is_nan(order, vhi)) open |= 2; else *hi = neg ? a : b;
    return open;
}

/* Keys of block b's times: from the directory, and from the decoded time column for the open ends of
   ts_key_range that `need` asks for (bit 0: the low end, bit 1: the high end). Null and NaN times are left
   out. 1 with [*lo, *hi], 0 when the block holds no such time, < 0 when it does not decode. */
static int ts_block_keys(const AuraFile *f, int order, int64_t b, int need, int64_t *lo, int64_t *hi) {
    const AuraBlockInfo *bi = &f->blocks[b];
    if (bi->parent_rows <= 0 || bi->min_ts > bi->max_ts) return 0; /* min > max: no time in the block */
    if (!(ts_key_range(order, bi->min_ts, bi->max_ts, lo, hi) & need)) return 1;
    int ts = f->schema.ts_column;
    int64_t n = bi->parent_rows;
    int64_t *v = (int64_t *)malloc(sizeof(int64_t) * (size_t)n);
    uint8_t *nl = (uint8_t *)malloc((size_t)n);
    AuraColOut *outs = (AuraColOut *)calloc(AURA_MAX_COLUMNS, sizeof(AuraColOut));
    int rc = AURA_ERR_NOMEM, got = 0;
    if (v && nl && outs) {
        AuraMask m = {{0}};
        mask_set(&m, (uint32_t)ts);
        outs[ts].data = v;   /* as stored: ticks, or the bits of a raw double */
        outs[ts].nulls = nl;
        rc = aura_file_read_blocks(f, b, b + 1, &m, outs, NULL, 1, 1);
    }
    for (int64_t i = 0; rc == AURA_OK && i < n; i++) {
        int64_t k;
        if (nl[i] || ts_is_nan(order, v[i]) || !ts_key(order, v[i], &k)) continue;
        if (!got || k < *lo) *lo = k;
        if (!got || k > *hi) *hi = k;
        got = 1;
    }
    free(v);
    free(nl);
    free(outs);
    return rc != AURA_OK ? rc : got;
}

static int ts_resolve_order(const AuraFile *f, int order) {
    if (order != AURA_ORDER_AUTO) return order;
    const AuraColumn *ts = f->schema.ts_column >= 0 ? &f->schema.columns[f->schema.ts_column] : NULL;
    /* the order follows from the column's type and kind (docs/SPEC.md 1.3) */
    if (ts && ts->logical.type == AURA_T_UINT64) return AURA_ORDER_UINT64;
    if (ts && ts->logical.type == AURA_T_FLOAT16) return AURA_ORDER_F16;
    if (ts && ts->phys_kind == AURA_KIND_FLOAT64 && ts->scale == 255) return AURA_ORDER_F64;
    if (ts && ts->phys_kind == AURA_KIND_INT64 && (ts->column_flags & AURA_COL_F32)) return AURA_ORDER_F32;
    return AURA_ORDER_INT64;
}

/* ---- Optional named attachments (docs/SPEC.md 3.8) --------------------------------------------------------- */

uint32_t aura_file_num_attachments(const AuraFile *f) {
    return f ? f->nattachments : 0;
}

int aura_file_attachment_info(const AuraFile *f, uint32_t idx, AuraAttachmentInfo *out) {
    if (!f || !out || idx >= f->nattachments) return AURA_ERR_ARGS;
    *out = f->attachments[idx];
    return AURA_OK;
}

static const AuraAttachmentInfo *find_attachment_ptr(const AuraFile *f, const char *name) {
    if (!f || !name) return NULL;
    for (uint32_t k = 0; k < f->nattachments; k++)
        if (strcmp(f->attachments[k].name, name) == 0) return &f->attachments[k];
    return NULL;
}

int aura_file_find_attachment(const AuraFile *f, const char *name, AuraAttachmentInfo *out) {
    if (!f || !name || !out) return AURA_ERR_ARGS;
    const AuraAttachmentInfo *a = find_attachment_ptr(f, name);
    if (!a) return AURA_ERR_NOT_FOUND;
    *out = *a;
    return AURA_OK;
}

int aura_file_attachment_stored(const AuraFile *f, const char *name, int verify_crc,
                                const uint8_t **out_data, int64_t *out_len) {
    if (!f || !name || !out_data || !out_len) return AURA_ERR_ARGS;
    const AuraAttachmentInfo *a = find_attachment_ptr(f, name);
    if (!a) return AURA_ERR_NOT_FOUND;
    const uint8_t *ptr = f->data + a->offset;
    int64_t len = (int64_t)a->stored_len;
    if (verify_crc && aura_crc32(ptr, len, 0) != a->crc32)
        return terr(AURA_ERR_CRC, "attachment '%s': CRC-32 mismatch", a->name);
    *out_data = ptr;
    *out_len = len;
    return AURA_OK;
}

static int attach_decode_rans(const uint8_t *stored, int64_t stored_len, int64_t raw_len, uint8_t **out_data) {
    if (raw_len == 0) {
        if (stored_len != 0) return AURA_ERR_CORRUPT;
        uint8_t *empty = (uint8_t *)malloc(1);
        if (!empty) return AURA_ERR_NOMEM;
        *out_data = empty;
        return AURA_OK;
    }
    int64_t cmax = raw_len < ATTACH_CHUNK_MAX ? raw_len : ATTACH_CHUNK_MAX;
    uint8_t *out = (uint8_t *)malloc((size_t)raw_len);
    int64_t *vals = (int64_t *)malloc(sizeof(int64_t) * (size_t)cmax);
    if (!out || !vals) { free(out); free(vals); return AURA_ERR_NOMEM; }
    BufR r = {stored, stored + stored_len, 0};
    int64_t done = 0;
    while (done < raw_len) {
        uint64_t n = br_uv(&r);
        if (r.err || n == 0 || n > ATTACH_CHUNK_MAX || n > (uint64_t)(raw_len - done)) goto corrupt;
        if (dec_lane_int(&r, vals, NULL, 0, NULL, 1, (int64_t)n, NULL) < 0) goto corrupt;
        for (uint64_t i = 0; i < n; i++) {
            if ((uint64_t)vals[i] > 255) goto corrupt;
            out[done + (int64_t)i] = (uint8_t)vals[i];
        }
        done += (int64_t)n;
    }
    if (r.err || r.p != r.end || done != raw_len) goto corrupt;
    free(vals);
    *out_data = out;
    return AURA_OK;
corrupt:
    free(out);
    free(vals);
    return AURA_ERR_CORRUPT;
}

int aura_file_read_attachment(const AuraFile *f, const char *name, int verify_crc,
                              uint8_t **out_data, int64_t *out_len) {
    if (!f || !name || !out_data || !out_len) return AURA_ERR_ARGS;
    *out_data = NULL;
    *out_len = 0;
    const AuraAttachmentInfo *a = find_attachment_ptr(f, name);
    if (!a) return AURA_ERR_NOT_FOUND;
    const uint8_t *stored = f->data + a->offset;
    int64_t slen = (int64_t)a->stored_len;
    if (verify_crc && aura_crc32(stored, slen, 0) != a->crc32)
        return terr(AURA_ERR_CRC, "attachment '%s': CRC-32 mismatch", a->name);
    if (a->codec == AURA_ATTACH_RAW) {
        uint8_t *buf = (uint8_t *)malloc((size_t)(a->raw_len ? a->raw_len : 1));
        if (!buf) return AURA_ERR_NOMEM;
        if (a->raw_len) memcpy(buf, stored, (size_t)a->raw_len);
        *out_data = buf;
        *out_len = (int64_t)a->raw_len;
        return AURA_OK;
    }
    if (a->codec == AURA_ATTACH_RANS) {
        int rc = attach_decode_rans(stored, slen, (int64_t)a->raw_len, out_data);
        if (rc != AURA_OK)
            return terr(rc, "attachment '%s': cannot decode rANS payload", a->name);
        *out_len = (int64_t)a->raw_len;
        return AURA_OK;
    }
    return terr(AURA_ERR_VERSION, "attachment '%s': unknown codec %u", a->name, (unsigned)a->codec);
}
