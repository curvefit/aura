/* book_input.c: order books written through the typed writer (docs/SPEC.md 7.9). A binding hands over the book as
   ordinary typed columns and, for what it knows, the roles (AURA_REL_ROLE: side, price, quantity, snapshot flag,
   message columns, level fields; AURA_REL_TIME: the time). With AURA_W_BOOK every row is held until finish; then
   the roles nobody stated are found from the types and the values (names only as the last tie-break), the rows are
   grouped into messages (a new message where the time, the snapshot flag or a message column changes, or where the
   side goes from ask back to bid), every other column that is constant within each message is stored once per
   message, the side becomes the rows' groups (and a derived column that gives it back on read), and the two-level
   schema is coded by the container writer. With AURA_W_FOLD_SNAPSHOTS (or a book call with no flat role stated), a
   table whose names and types lay out a wide snapshot table (one price and one quantity column per level and side)
   is folded into a book the same way. Roles that cannot be decided, or values that break a book's rules, are an
   error naming what to state: a book is only written when asked for, never a plain table instead.
   May call: everything before it (the typed writer's staging, planning and conversion, the container writer).
   docs/SPEC.md: 7.9. Included by the unity file csrc/aura.c. */

/* ---- Wide snapshot tables: the layout from the names and types ------------------------------------------- */
struct BookWide {
    uint32_t  nlev[2];     /* levels per side */
    uint32_t *px[2];       /* caller column of the price of level k of side g */
    uint32_t *qt[2];
    uint8_t  *is_level;    /* per caller column */
};

static void book_wide_free(struct BookWide *b) {
    if (!b) return;
    for (int g = 0; g < 2; g++) { free(b->px[g]); free(b->qt[g]); }
    free(b->is_level);
    free(b);
}

/* One level column name (lower case) against the two layouts: <side>[s][sep]<number><seps><word> ("bid_0_price",
   "bids[0].price", "bid0px") and <side>[s][sep]<word>[sep]<number> ("bid_price_0", "bp1"), where side is bid, ask,
   b or a. The first layout that matches wins, as in a regular expression with these alternatives in this order:
   side words longest first, the optional 's' and separator taken when they fit. 1 with *side (0 bid, 1 ask), *idx
   and the word. */
static int wide_name(const char *nm, int pat, int *side, int64_t *idx, char *word) {
    static const char *const SIDES[] = {"bid", "ask", "b", "a"};
    for (int a = 0; a < 4; a++) {
        size_t la = strlen(SIDES[a]);
        if (strncmp(nm, SIDES[a], la)) continue;
        for (int ws = 1; ws >= 0; ws--) {
            const char *p0 = nm + la;
            if (ws) { if (*p0 != 's') continue; p0++; }
            for (int wsep = 1; wsep >= 0; wsep--) {
                const char *p = p0;
                if (wsep) {
                    if (pat == 0 ? !(*p == '[' || *p == '.' || *p == '_') : !(*p == '.' || *p == '_')) continue;
                    p++;
                }
                if (pat == 0) { /* digits, then any of "]._", then letters to the end */
                    const char *d = p;
                    while (*p >= '0' && *p <= '9') p++;
                    if (p == d || p - d > 9) continue;
                    int64_t v = 0;
                    for (const char *q = d; q < p; q++) v = v * 10 + (*q - '0');
                    while (*p == ']' || *p == '.' || *p == '_') p++;
                    const char *l = p;
                    while (*p >= 'a' && *p <= 'z') p++;
                    if (p == l || *p || p - l >= AURA_MAX_NAME) continue;
                    memcpy(word, l, (size_t)(p - l));
                    word[p - l] = 0;
                    *side = SIDES[a][0] == 'b' ? 0 : 1;
                    *idx = v;
                    return 1;
                } else { /* letters, an optional separator, digits to the end */
                    const char *l = p;
                    while (*p >= 'a' && *p <= 'z') p++;
                    if (p == l || p - l >= AURA_MAX_NAME) continue;
                    const char *le = p;
                    if (*p == '.' || *p == '_') p++;
                    const char *d = p;
                    while (*p >= '0' && *p <= '9') p++;
                    if (p == d || *p || p - d > 9) continue;
                    int64_t v = 0;
                    for (const char *q = d; q < p; q++) v = v * 10 + (*q - '0');
                    memcpy(word, l, (size_t)(le - l));
                    word[le - l] = 0;
                    *side = SIDES[a][0] == 'b' ? 0 : 1;
                    *idx = v;
                    return 1;
                }
            }
        }
    }
    return 0;
}

/* A table is a wide snapshot table when one of the two name layouts covers, on both sides, at least 2 levels with
   consecutive numbers, each with one price and one quantity column, the prices all of one type (FLOAT64 or INT64,
   held plainly) and the quantities too. Then every row is held until finish (book_wide). */
static int book_wide_detect(TypedIn *t) {
    const uint32_t n = t->n;
    int64_t *gi = (int64_t *)malloc(sizeof(int64_t) * n);
    int8_t *gs = (int8_t *)malloc(n), *gk = (int8_t *)malloc(n);
    if (!gi || !gs || !gk) { free(gi); free(gs); free(gk); return AURA_ERR_NOMEM; }
    int rc = AURA_OK;
    for (int pat = 0; pat < 2 && !t->wide; pat++) {
        int any = 0, ok = 1;
        for (uint32_t c = 0; c < n; c++) {
            char low[AURA_MAX_NAME], word[AURA_MAX_NAME];
            size_t k = 0;
            for (; t->names[c][k] && k < AURA_MAX_NAME - 1; k++) {
                char ch = t->names[c][k];
                low[k] = (char)(ch >= 'A' && ch <= 'Z' ? ch + 32 : ch);
            }
            low[k] = 0;
            int side;
            int64_t idx;
            gk[c] = -1;
            if (!wide_name(low, pat, &side, &idx, word)) continue;
            int kind = word_in(word, W_WIDE_PRICE) ? 0 : word_in(word, W_WIDE_QTY) ? 1 : -1;
            if (kind < 0) continue;
            for (uint32_t q = 0; q < c; q++)
                if (gk[q] == kind && gs[q] == side && gi[q] == idx) ok = 0; /* one level, two price columns */
            gs[c] = (int8_t)side;
            gi[c] = idx;
            gk[c] = (int8_t)kind;
            any = 1;
        }
        if (!any || !ok) continue;
        /* per side: consecutive numbers from the smallest, a price and a quantity at each, at least 2 levels */
        int64_t lo[2] = {INT64_MAX, INT64_MAX}, hi[2] = {-1, -1};
        uint32_t cnt[2][2] = {{0, 0}, {0, 0}};
        for (uint32_t c = 0; c < n; c++) {
            if (gk[c] < 0) continue;
            if (gi[c] < lo[gs[c]]) lo[gs[c]] = gi[c];
            if (gi[c] > hi[gs[c]]) hi[gs[c]] = gi[c];
            cnt[gs[c]][gk[c]]++;
        }
        for (int g = 0; g < 2 && ok; g++)
            if (hi[g] < 0 || cnt[g][0] != cnt[g][1] || cnt[g][0] < 2 || (int64_t)cnt[g][0] != hi[g] - lo[g] + 1) ok = 0;
        /* one type for all prices and one for all quantities, double or int64 held plainly */
        int ty[2] = {-1, -1};
        for (uint32_t c = 0; c < n && ok; c++) {
            if (gk[c] < 0) continue;
            const AuraLogical *lg = &t->types[c];
            if ((lg->type != AURA_T_FLOAT64 && lg->type != AURA_T_INT64) || lg->hold != AURA_HOLD_PLAIN) ok = 0;
            else if (ty[gk[c]] < 0) ty[gk[c]] = lg->type;
            else if (ty[gk[c]] != lg->type) ok = 0;
        }
        if (!ok) continue;
        struct BookWide *b = (struct BookWide *)calloc(1, sizeof(struct BookWide));
        if (!b) { rc = AURA_ERR_NOMEM; break; }
        b->is_level = (uint8_t *)calloc(n, 1);
        for (int g = 0; g < 2; g++) {
            b->nlev[g] = cnt[g][0];
            b->px[g] = (uint32_t *)malloc(sizeof(uint32_t) * cnt[g][0]);
            b->qt[g] = (uint32_t *)malloc(sizeof(uint32_t) * cnt[g][0]);
        }
        if (!b->is_level || !b->px[0] || !b->px[1] || !b->qt[0] || !b->qt[1]) { book_wide_free(b); rc = AURA_ERR_NOMEM; break; }
        for (uint32_t c = 0; c < n; c++) {
            if (gk[c] < 0) continue;
            uint32_t k = (uint32_t)(gi[c] - lo[gs[c]]);
            (gk[c] ? b->qt : b->px)[gs[c]][k] = c;
            b->is_level[c] = 1;
        }
        t->wide = b;
        t->hold_all = 1;
    }
    free(gi); free(gs); free(gk);
    return rc;
}

/* ---- Staged values ---------------------------------------------------------------------------------------- */
/* Rows a and b of staged column c hold the same value (bit patterns; text bytes; two nulls are the same) */
static int st_same(const TypedIn *t, uint32_t c, int64_t a, int64_t b) {
    const TStage *s = &t->st[c];
    int na = s->nulls && s->nulls[a], nb = s->nulls && s->nulls[b];
    if (na || nb) return na == nb;
    if (t->types[c].type == AURA_T_NULL) return 1;
    if (s->ids) return s->ids[a] == s->ids[b]; /* text staged as ids of distinct values */
    if (s->offs) {
        int64_t la = s->offs[a + 1] - s->offs[a], lb = s->offs[b + 1] - s->offs[b];
        return la == lb && (la == 0 || !memcmp(s->data + s->offs[a], s->data + s->offs[b], (size_t)la));
    }
    uint32_t w = lt_width(&t->types[c]);
    return !memcmp(s->data + (size_t)a * w, s->data + (size_t)b * w, w);
}

/* Types whose int64 lane holds signed values */
static int st_signed(uint8_t ty) {
    return lt_signed_int(ty) || ty == AURA_T_TIMESTAMP || ty == AURA_T_DURATION || ty == AURA_T_DATE32 ||
           ty == AURA_T_DATE64 || ty == AURA_T_TIME32 || ty == AURA_T_TIME64;
}

static int is_num_type(uint8_t ty) {
    return lt_int(ty) || ty == AURA_T_FLOAT32 || ty == AURA_T_FLOAT64 || ty == AURA_T_DECIMAL;
}

/* Rows a and b of number column c compared exactly: -1, 0, 1 (no nulls; floats are exact decimals here) */
static int st_cmp(const TypedIn *t, uint32_t c, int64_t a, int64_t b) {
    const TStage *s = &t->st[c];
    const AuraLogical *lg = &t->types[c];
    const uint8_t ty = lg->type;
    if (ty == AURA_T_FLOAT64 || ty == AURA_T_FLOAT32) {
        double x, y;
        if (ty == AURA_T_FLOAT64) { memcpy(&x, s->data + 8 * a, 8); memcpy(&y, s->data + 8 * b, 8); }
        else { float fx, fy; memcpy(&fx, s->data + 4 * a, 4); memcpy(&fy, s->data + 4 * b, 4); x = fx; y = fy; }
        return (x > y) - (x < y);
    }
    if (ty == AURA_T_UINT64) {
        uint64_t x, y;
        memcpy(&x, s->data + 8 * a, 8);
        memcpy(&y, s->data + 8 * b, 8);
        return (x > y) - (x < y);
    }
    if (ty == AURA_T_DECIMAL) {
        int64_t xl, xh, yl, yh;
        in_dec(s->data, a, lg->dec_width, &xl, &xh);
        in_dec(s->data, b, lg->dec_width, &yl, &yh);
        if (xh != yh) return xh < yh ? -1 : 1;
        return ((uint64_t)xl > (uint64_t)yl) - ((uint64_t)xl < (uint64_t)yl);
    }
    int64_t x = in_int(s->data, a, lt_width(lg), st_signed(ty)), y = in_int(s->data, b, lt_width(lg), st_signed(ty));
    return (x > y) - (x < y);
}

static int st_has_null(const TypedIn *t, uint32_t c, int64_t n) {
    const TStage *s = &t->st[c];
    if (t->types[c].type == AURA_T_NULL) return n > 0;
    for (int64_t r = 0; s->nulls && r < n; r++) if (s->nulls[r]) return 1;
    return 0;
}

/* No value of number column c is negative (a quantity); 0 with the reason when one is */
static int st_nonneg(const TypedIn *t, uint32_t c, int64_t n, char *why, size_t wcap) {
    const TStage *s = &t->st[c];
    const AuraLogical *lg = &t->types[c];
    const uint8_t ty = lg->type;
    int64_t neg = 0; /* rows below zero, in a loop per type */
#define NN_LOOP(T) { const uint8_t *d = s->data; for (int64_t r = 0; r < n; r++) { T x; memcpy(&x, d + sizeof(T) * (size_t)r, sizeof(T)); neg += x < 0; } }
    switch (ty) {
    case AURA_T_FLOAT64: NN_LOOP(double) break;
    case AURA_T_FLOAT32: NN_LOOP(float) break;
    case AURA_T_INT8: NN_LOOP(int8_t) break;
    case AURA_T_INT16: NN_LOOP(int16_t) break;
    case AURA_T_INT32: case AURA_T_DATE32: case AURA_T_TIME32: NN_LOOP(int32_t) break;
    case AURA_T_INT64: case AURA_T_TIMESTAMP: case AURA_T_DATE64: case AURA_T_TIME64: case AURA_T_DURATION: NN_LOOP(int64_t) break;
    case AURA_T_DECIMAL:
        for (int64_t r = 0; r < n; r++) { int64_t lo, hi; in_dec(s->data, r, lg->dec_width, &lo, &hi); neg += hi < 0; }
        break;
    default: break; /* unsigned */
    }
#undef NN_LOOP
    if (!neg) return 1;
    snprintf(why, wcap, "'%s' has negative values; an order book needs quantities >= 0", t->names[c]);
    return 0;
}

/* Some value of number column c in rows [0, n) is zero (no nulls) */
static int st_any_zero(const TypedIn *t, uint32_t c, int64_t n) {
    const TStage *s = &t->st[c];
    const AuraLogical *lg = &t->types[c];
    const uint8_t ty = lg->type;
    if (ty == AURA_T_FLOAT64 || ty == AURA_T_FLOAT32) {
        for (int64_t r = 0; r < n; r++) {
            double x;
            if (ty == AURA_T_FLOAT64) memcpy(&x, s->data + 8 * (size_t)r, 8);
            else { float f; memcpy(&f, s->data + 4 * (size_t)r, 4); x = f; }
            if (x == 0.0) return 1;
        }
        return 0;
    }
    if (ty == AURA_T_DECIMAL) {
        for (int64_t r = 0; r < n; r++) { int64_t lo, hi; in_dec(s->data, r, lg->dec_width, &lo, &hi); if (!lo && !hi) return 1; }
        return 0;
    }
    const uint32_t wd = lt_width(lg);
    for (int64_t r = 0; r < n; r++) if (!in_int(s->data, r, wd, 0)) return 1;
    return 0;
}

/* Column c's rows [0, n) as prices or quantities of a book: integers (uint64 below 2^63), exact decimal floats
   (no NaN, infinity or -0.0) or decimals within int64, no nulls; 0 when not, with the reason in why */
static int st_book_number_(TypedIn *t, uint32_t c, int64_t n, int qty, char *why, size_t wcap) {
    const TStage *s = &t->st[c];
    const AuraLogical *lg = &t->types[c];
    const uint8_t ty = lg->type;
    const char *nm = t->names[c];
    if (!is_num_type(ty) && ty != AURA_T_TIMESTAMP && ty != AURA_T_DURATION) {
        snprintf(why, wcap, "'%s' must be a non-null integer or exact decimal column to build an order book (it is %s). "
                 "Store this table with aura.write() instead.", nm, LT_NAMES[ty]);
        return 0;
    }
    if (st_has_null(t, c, n)) {
        snprintf(why, wcap, "'%s' must be a non-null integer or exact decimal column to build an order book (it has "
                 "nulls). Store this table with aura.write() instead.", nm);
        return 0;
    }
    if (ty == AURA_T_UINT64) {
        for (int64_t r = 0; r < n; r++) {
            uint64_t u;
            memcpy(&u, s->data + 8 * r, 8);
            if (u >> 63) {
                snprintf(why, wcap, "'%s' holds uint64 values of 2**63 or more; order-book prices and quantities must "
                         "fit int64. Store this table with aura.write() instead.", nm);
                return 0;
            }
        }
    } else if (ty == AURA_T_FLOAT64 || ty == AURA_T_FLOAT32) {
        for (int64_t r = 0; r < n; r++) {
            double x;
            if (ty == AURA_T_FLOAT64) memcpy(&x, s->data + 8 * r, 8);
            else { float f; memcpy(&f, s->data + 4 * r, 4); x = f; }
            if (x == 0 && signbit(x)) {
                snprintf(why, wcap, "'%s' holds -0.0 at row %lld; an order-book column stores exact decimals, which "
                         "have no negative zero. Replace it with 0.0, or store the table with aura.write() to keep it.",
                         nm, (long long)r);
                return 0;
            }
        }
        uint8_t sc = ty == AURA_T_FLOAT64 ? aura_f64_decimal_scale((const double *)(const void *)s->data, NULL, n)
                                          : aura_f32_decimal_scale((const float *)(const void *)s->data, NULL, n);
        if (t->bscale) t->bscale[c] = sc;
        if (sc == 255) {
            uint8_t near = ty == AURA_T_FLOAT64 ? aura_f64_round_scale((const double *)(const void *)s->data, NULL, n, 4)
                                                : aura_f32_round_scale((const float *)(const void *)s->data, NULL, n, 4);
            if (near != 255) {
                int64_t bad = ty == AURA_T_FLOAT64 ? aura_f64_first_inexact((const double *)(const void *)s->data, NULL, n, near)
                                                   : aura_f32_first_inexact((const float *)(const void *)s->data, NULL, n, near);
                double x = 0;
                if (bad >= 0) {
                    if (ty == AURA_T_FLOAT64) memcpy(&x, s->data + 8 * bad, 8);
                    else { float f; memcpy(&f, s->data + 4 * bad, 4); x = f; }
                }
                snprintf(why, wcap, "'%s' must be a non-null integer or exact decimal column to build an order book "
                         "(%.17g at row %lld is off the %u-decimal grid by floating-point rounding; round with "
                         "np.round(..., %u), or store this table with aura.write() instead).", nm, x, (long long)bad,
                         near, near);
            } else {
                snprintf(why, wcap, "'%s' must be a non-null integer or exact decimal column to build an order book (it "
                         "is %s with values that are not exact decimals, or it has NaN). Store this table with "
                         "aura.write() instead.", nm, LT_NAMES[ty]);
            }
            return 0;
        }
    } else if (ty == AURA_T_DECIMAL && lg->dec_scale > 18) {
        snprintf(why, wcap, "'%s' is a decimal of scale %u; order-book prices and quantities have at most 18 places. "
                 "Store this table with aura.write() instead.", nm, lg->dec_scale);
        return 0;
    } else if (ty == AURA_T_DECIMAL && lg->dec_width > 8) {
        for (int64_t r = 0; r < n; r++) {
            int64_t lo, hi;
            if (!in_dec(s->data, r, lg->dec_width, &lo, &hi) || hi != (lo >> 63)) {
                snprintf(why, wcap, "'%s' holds a decimal beyond int64 at row %lld; order-book prices and quantities "
                         "must fit int64. Store this table with aura.write() instead.", nm, (long long)r);
                return 0;
            }
        }
    }
    if (qty) return st_nonneg(t, c, n, why, wcap);
    return 1;
}

/* st_book_number once per column and question (the rows do not change while the book is built); the reason
   of a refusal is worked out again when it is asked for */
static int st_book_number(TypedIn *t, uint32_t c, int64_t n, int qty, char *why, size_t wcap) {
    if (!t->bmemo) {
        t->bmemo = (uint8_t *)calloc(t->n, 1);
        t->bscale = (uint8_t *)calloc(t->n, 1);
        if (!t->bmemo || !t->bscale) { snprintf(why, wcap, "out of memory"); return 0; }
    }
    uint8_t m = t->bmemo[c];
    if (!(m & 3)) m |= st_book_number_(t, c, n, 0, why, wcap) ? 1 : 2;
    if ((m & 2) || !qty) { t->bmemo[c] = m; return (m & 2) ? st_book_number_(t, c, n, 0, why, wcap) : 1; }
    if (!(m & 12)) m |= st_nonneg(t, c, n, why, wcap) ? 4 : 8;
    t->bmemo[c] = m;
    return (m & 8) ? st_nonneg(t, c, n, why, wcap) : 1;
}

/* The rows the role rule looks at to choose the side and the price: the first max(block_rows, AURA_DEFAULT_BLOCK)
   (a book's first block of messages may hold very few rows; the default block is the format's own sample size,
   not a value of the data). What it chooses is then checked on every row. */
static int64_t guess_rows(const TypedIn *t, int64_t n) {
    const int64_t s = t->block_rows > AURA_DEFAULT_BLOCK ? (int64_t)t->block_rows : AURA_DEFAULT_BLOCK;
    return n < s ? n : s;
}

/* ---- The side --------------------------------------------------------------------------------------------- */
/* The value class of row r of side column c: the row's value compared with the two values in v (0 or 1), or -1 */
typedef struct {
    int      n;             /* distinct values seen, at most 2 */
    int64_t  first[2];      /* the first row of each */
} SideVals;

static int side_type_ok(uint8_t ty) {
    return ty == AURA_T_BOOL || lt_int(ty) || ty == AURA_T_STRING || ty == AURA_T_BINARY;
}
/* ... or NULL for a table without rows (a binding's type of an empty column of unknown type) */
static int side_type_ok_n(uint8_t ty, int64_t n) { return side_type_ok(ty) || (ty == AURA_T_NULL && n == 0); }

/* The distinct values of side column c (at most 2; 3 means more) and each row's class (0 or 1) */
static int side_classes(const TypedIn *t, uint32_t c, int64_t n, uint8_t *cls, SideVals *v) {
    v->n = 0;
    const TStage *s = &t->st[c];
    const uint32_t w = lt_width(&t->types[c]);
    if (s->ids && !s->nulls) {
        /* text staged as ids: each row's id against the first two seen */
        int32_t x0 = -1, x1 = -1;
        for (int64_t r = 0; r < n; r++) {
            const int32_t x = s->ids[r];
            int k;
            if (x == x0) k = 0;
            else if (x == x1) k = 1;
            else if (v->n == 0) { x0 = x; v->first[v->n++] = r; k = 0; }
            else if (v->n == 1) { x1 = x; v->first[v->n++] = r; k = 1; }
            else { v->n = 3; return 0; }
            if (cls) cls[r] = (uint8_t)k;
        }
        return 1;
    }
    if (!s->offs && !s->nulls && w == 1 && t->types[c].type != AURA_T_NULL) {
        /* bytes (a bool, an int8): which of the 256 values occur, then each row's class from a table */
        uint8_t seen[256] = {0}, cl[256];
        int64_t first[256];
        const uint8_t *d = s->data;
        for (int64_t r = 0; r < n; r++) if (!seen[d[r]]) { seen[d[r]] = 1; first[d[r]] = r; }
        int nv = 0;
        int64_t f0 = -1, f1 = -1;
        for (int x = 0; x < 256; x++) if (seen[x]) { nv++; if (f0 < 0 || first[x] < f0) { f1 = f0; f0 = first[x]; } else if (f1 < 0 || first[x] < f1) f1 = first[x]; }
        if (nv > 2) { v->n = 3; return 0; }
        v->n = nv;
        if (nv > 0) { v->first[0] = f0; cl[d[f0]] = 0; }
        if (nv > 1) { v->first[1] = f1; cl[d[f1]] = 1; }
        if (cls) for (int64_t r = 0; r < n; r++) cls[r] = cl[d[r]];
        return 1;
    }
    if (!s->offs && !s->nulls && (w == 2 || w == 4 || w == 8) && t->types[c].type != AURA_T_NULL) {
        /* a fixed-width column without nulls: each row against the first two values seen, in one pass */
        uint64_t x0 = 0, x1 = 0, x;
        for (int64_t r = 0; r < n; r++) {
            x = 0;
            memcpy(&x, s->data + (size_t)r * w, w);
            int k;
            if (v->n && x == x0) k = 0;
            else if (v->n > 1 && x == x1) k = 1;
            else if (v->n == 0) { x0 = x; v->first[v->n++] = r; k = 0; }
            else if (v->n == 1) { x1 = x; v->first[v->n++] = r; k = 1; }
            else { v->n = 3; return 0; }
            if (cls) cls[r] = (uint8_t)k;
        }
        return 1;
    }
    if (s->offs && !s->nulls) {
        /* text without nulls: each row's bytes against the first two values seen */
        const uint8_t *p0 = NULL, *p1 = NULL;
        int64_t l0 = -1, l1 = -1;
        for (int64_t r = 0; r < n; r++) {
            const uint8_t *p = s->data + s->offs[r];
            const int64_t l = s->offs[r + 1] - s->offs[r];
            int k;
            if (l == l0 && !memcmp(p, p0, (size_t)l)) k = 0;
            else if (l == l1 && !memcmp(p, p1, (size_t)l)) k = 1;
            else if (v->n == 0) { p0 = p; l0 = l; v->first[v->n++] = r; k = 0; }
            else if (v->n == 1) { p1 = p; l1 = l; v->first[v->n++] = r; k = 1; }
            else { v->n = 3; return 0; }
            if (cls) cls[r] = (uint8_t)k;
        }
        return 1;
    }
    for (int64_t r = 0; r < n; r++) {
        int k = 0;
        while (k < v->n && !st_same(t, c, r, v->first[k])) k++;
        if (k == v->n) {
            if (v->n == 2) { v->n = 3; return 0; }
            v->first[v->n++] = r;
        }
        if (cls) cls[r] = (uint8_t)k;
    }
    return 1;
}

/* Row r's side value as an AuraDerived value (bool 1 byte, integers 8 bytes, text bytes); 0 when text is too long */
static int side_value_of(const TypedIn *t, uint32_t c, int64_t r, uint8_t *out, uint8_t *len) {
    const TStage *s = &t->st[c];
    const AuraLogical *lg = &t->types[c];
    if (lg->type == AURA_T_BOOL) { out[0] = s->data[r] ? 1 : 0; *len = 1; return 1; }
    if (lt_int(lg->type)) {
        uint64_t u = (uint64_t)in_int(s->data, r, lt_width(lg), lt_signed_int(lg->type));
        for (int q = 0; q < 8; q++) out[q] = (uint8_t)(u >> (8 * q));
        *len = 8;
        return 1;
    }
    const int64_t e = s->ids ? s->ids[r] : r; /* text as ids: entry ids[r] of the staged dictionary */
    int64_t l = s->offs[e + 1] - s->offs[e];
    if (l >= AURA_MAX_NAME) return 0;
    memcpy(out, s->data + s->offs[e], (size_t)l);
    *len = (uint8_t)l;
    return 1;
}

/* A word list match of text (case-insensitive) */
static int text_word(const uint8_t *p, int64_t len, const char *const *list) {
    char w[AURA_MAX_NAME];
    if (len <= 0 || len >= AURA_MAX_NAME) return 0;
    for (int64_t k = 0; k < len; k++) w[k] = (char)(p[k] >= 'A' && p[k] <= 'Z' ? p[k] + 32 : p[k]);
    w[len] = 0;
    return word_in(w, list);
}

/* Which side the prices put each class on, over the first n rows: every row against the last row of the other
   class (ties skipped). For "class 0 is the bid side" the share of class 0's comparisons that put it below, and the
   share of class 1's that put it above, must both pass half; the other way round for class 1. +1: class 0 is bids,
   -1: class 1 is bids, 0: neither. *score: the smaller of the two shares of the winner (0 .. 1). Both classes must
   agree, so a column that only grows (a sequence number) or a class seen in bursts gives no side. */
static int side_by_prices(const TypedIn *t, const uint8_t *cls, uint32_t px, int64_t n, double *score) {
    int64_t last[2] = {-1, -1}, below[2] = {0, 0}, above[2] = {0, 0};
    const uint8_t *d = t->st[px].data;
    /* the comparison in the column's own type (a loop per type: this runs over every row of every candidate) */
    /* by runs of one class: every row of a run is compared with the row before the run (the latest row of the other
       class); the rows before the first change have nothing to compare with */
#define SBP_LOOP(T)                                                                     \
    {                                                                                   \
        int64_t a = 1;                                                                  \
        while (a < n && cls[a] == cls[0]) a++;                                          \
        while (a < n) {                                                                 \
            const int k = cls[a];                                                       \
            int64_t e = a + 1;                                                          \
            while (e < n && cls[e] == k) e++;                                           \
            T y;                                                                        \
            memcpy(&y, d + sizeof(T) * (size_t)(a - 1), sizeof(T));                     \
            int64_t lo = 0, hi = 0;                                                     \
            for (int64_t r = a; r < e; r++) {                                           \
                T x;                                                                    \
                memcpy(&x, d + sizeof(T) * (size_t)r, sizeof(T));                       \
                lo += x < y;                                                            \
                hi += x > y;                                                            \
            }                                                                           \
            below[k] += lo;                                                             \
            above[k] += hi;                                                             \
            a = e;                                                                      \
        }                                                                               \
    }
    switch (t->types[px].type) {
    case AURA_T_INT8: SBP_LOOP(int8_t) break;
    case AURA_T_INT16: SBP_LOOP(int16_t) break;
    case AURA_T_INT32: case AURA_T_DATE32: case AURA_T_TIME32: SBP_LOOP(int32_t) break;
    case AURA_T_INT64: case AURA_T_TIMESTAMP: case AURA_T_DATE64: case AURA_T_TIME64: case AURA_T_DURATION: SBP_LOOP(int64_t) break;
    case AURA_T_UINT8: SBP_LOOP(uint8_t) break;
    case AURA_T_UINT16: SBP_LOOP(uint16_t) break;
    case AURA_T_UINT32: SBP_LOOP(uint32_t) break;
    case AURA_T_UINT64: SBP_LOOP(uint64_t) break;
    case AURA_T_FLOAT32: SBP_LOOP(float) break;
    case AURA_T_FLOAT64: SBP_LOOP(double) break;
    default:
        for (int64_t r = 0; r < n; r++) {
            int k = cls[r];
            int64_t o = last[1 - k];
            last[k] = r;
            if (o < 0) continue;
            int c = st_cmp(t, px, r, o);
            if (c < 0) below[k]++;
            else if (c > 0) above[k]++;
        }
    }
#undef SBP_LOOP
    if (score) *score = 0;
    const int64_t n0 = below[0] + above[0], n1 = below[1] + above[1];
    if (!n0 || !n1) return 0;
    /* a share counts only when it passes one half by more than a coin would: three standard deviations of a fair
       coin over that many comparisons (sqrt(n) / 2 each), so a column unrelated to the side (a quantity, an id)
       passes about once in 740 tries per class. Not a value fitted to data: the bound of a fair coin. */
    const double b0 = (double)below[0] / (double)n0, a1 = (double)above[1] / (double)n1;
    const double a0 = (double)above[0] / (double)n0, b1 = (double)below[1] / (double)n1;
#define BOOK_PASSES(x, k) ((double)(x) - (double)(k) / 2 > 1.5 * sqrt((double)(k)))
    if (BOOK_PASSES(below[0], n0) && BOOK_PASSES(above[1], n1)) { if (score) *score = b0 < a1 ? b0 : a1; return 1; }
    if (BOOK_PASSES(above[0], n0) && BOOK_PASSES(below[1], n1)) { if (score) *score = a0 < b1 ? a0 : b1; return -1; }
#undef BOOK_PASSES
    return 0;
}

/* The values that mean bid and ask, as AuraDerived values, and every row's side (is_ask). Rule (7.9): the stated
   values; else text that is one bid word and one ask word; else a bool whose column name has an ask word (True =
   ask) or a bid word (True = bid); else integers 0 and 1, 0 = bid; else the prices (side_by_prices); else none
   (0 with the reason). */
static int side_mapping(TypedIn *t, uint32_t c, int32_t px, int64_t n, uint8_t *is_ask, AuraDerived *d, char *why,
                        size_t wcap) {
    const AuraLogical *lg = &t->types[c];
    const char *nm = t->names[c];
    uint8_t *cls = (uint8_t *)malloc((size_t)(n ? n : 1));
    if (!cls) { snprintf(why, wcap, "out of memory"); return -1; }
    SideVals v;
    int ok = 1, bid_class = -1; /* the class that is bids */
    uint8_t val[2][AURA_MAX_NAME], vlen[2] = {0, 0};
    side_classes(t, c, n, cls, &v);
    if (v.n > 2 && !t->side_values) {
        snprintf(why, wcap, "side column '%s' holds more than two values; pass side_values=(bid_value, ask_value)", nm);
        ok = 0;
    }
    for (int k = 0; ok && k < v.n && k < 2; k++)
        if (!side_value_of(t, c, v.first[k], val[k], &vlen[k])) {
            snprintf(why, wcap, "side column '%s' holds a value longer than %d bytes", nm, AURA_MAX_NAME - 1);
            ok = 0;
        }
    if (ok && v.n == 0 && !t->side_values) {
        /* no rows: the type's plain pair */
        memset(val, 0, sizeof val);
        if (lg->type == AURA_T_BOOL) { val[1][0] = 1; vlen[0] = vlen[1] = 1; }
        else if (lt_int(lg->type)) { val[1][0] = 1; vlen[0] = vlen[1] = 8; }
        else { memcpy(val[0], "bid", 3); memcpy(val[1], "ask", 3); vlen[0] = vlen[1] = 3; }
        bid_class = -2;
    } else if (ok && t->side_values) {
        /* the stated pair, in the column's type */
        uint8_t sv[2][AURA_MAX_NAME], sl[2];
        for (int q = 0; q < 2 && ok; q++) {
            const AuraValue *x = &t->side_v[q];
            if (lg->type == AURA_T_BOOL) {
                if (x->kind == AURA_V_BOOL || ((x->kind == AURA_V_INT) && (x->i == 0 || x->i == 1)) ||
                    (x->kind == AURA_V_UINT && x->u <= 1)) { sv[q][0] = (uint8_t)(x->kind == AURA_V_UINT ? x->u : (uint64_t)x->i) != 0; sl[q] = 1; }
                else { snprintf(why, wcap, "side column '%s' holds booleans; side_values must be True / False", nm); ok = -2; }
            } else if (lt_int(lg->type)) {
                if (x->kind != AURA_V_INT && x->kind != AURA_V_UINT && x->kind != AURA_V_BOOL) {
                    snprintf(why, wcap, "side column '%s' holds integers; side_values must be integers", nm);
                    ok = -2;
                    break;
                }
                uint64_t u = x->kind == AURA_V_UINT ? x->u : (uint64_t)x->i;
                for (int b = 0; b < 8; b++) sv[q][b] = (uint8_t)(u >> (8 * b));
                sl[q] = 8;
            } else {
                if (x->kind != AURA_V_TEXT && x->kind != AURA_V_BYTES) {
                    snprintf(why, wcap, "side column '%s' holds text; side_values must be str or bytes", nm);
                    ok = -2;
                    break;
                }
                if (x->len) memcpy(sv[q], x->text, (size_t)x->len);
                sl[q] = (uint8_t)x->len;
            }
        }
        if (ok == 1 && sl[0] == sl[1] && !memcmp(sv[0], sv[1], sl[0])) {
            snprintf(why, wcap, "side_values must be two different values");
            ok = -3;
        }
        if (ok == 1) {
            /* every row one of the two */
            for (int64_t r = 0; r < n && ok == 1; r++) {
                uint8_t rv[AURA_MAX_NAME], rl = 0;
                int a = side_value_of(t, c, r, rv, &rl);
                int isb = a && rl == sl[0] && !memcmp(rv, sv[0], rl), isa = a && rl == sl[1] && !memcmp(rv, sv[1], rl);
                if (!isb && !isa) {
                    snprintf(why, wcap, "side column '%s' has values other than the stated side values", nm);
                    ok = -2;
                }
                is_ask[r] = (uint8_t)isa;
            }
            memcpy(val, sv, sizeof sv);
            memcpy(vlen, sl, sizeof sl);
            bid_class = -2; /* values given: is_ask set */
        }
    } else if (ok && (lg->type == AURA_T_STRING || lg->type == AURA_T_BINARY)) {
        int wb = -1, wa = -1, other = 0;
        for (int k = 0; k < v.n; k++) {
            if (text_word(val[k], vlen[k], W_BID)) { if (wb >= 0) other = 1; wb = k; }
            else if (text_word(val[k], vlen[k], W_ASK)) { if (wa >= 0) other = 1; wa = k; }
            else other = 1;
        }
        if (!other && (wb >= 0 || wa >= 0)) {
            bid_class = wb >= 0 ? wb : 1 - wa;
            if (v.n < 2) { /* one side only: the other's word */
                int k1 = 1 - (wb >= 0 ? wb : wa);
                const char *dw = wb >= 0 ? "ask" : "bid";
                memcpy(val[k1], dw, 3);
                vlen[k1] = 3;
                if (wb < 0) bid_class = k1;
            }
        }
    } else if (ok && lg->type == AURA_T_BOOL) {
        int ask_name = name_has_word(nm, W_ASK_NAME), bid_name = name_has_word(nm, W_BID_NAME);
        if (ask_name || bid_name) {
            /* class k holds value val[k][0]; True = ask (ask word) or True = bid */
            uint8_t true_is_ask = (uint8_t)ask_name;
            val[0][0] = 0; val[1][0] = 1; vlen[0] = vlen[1] = 1;
            for (int64_t r = 0; r < n; r++) is_ask[r] = (uint8_t)((t->st[c].data[r] != 0) == true_is_ask);
            /* bid value first */
            if (true_is_ask) { val[0][0] = 0; val[1][0] = 1; } else { val[0][0] = 1; val[1][0] = 0; }
            bid_class = -2;
        }
    } else if (ok && lt_int(lg->type)) {
        int64_t x[2] = {0, 0};
        int fits = 1;
        for (int k = 0; k < v.n; k++) {
            x[k] = in_int(t->st[c].data, v.first[k], lt_width(lg), lt_signed_int(lg->type));
            if (x[k] != 0 && x[k] != 1) fits = 0;
        }
        if (fits) {
            for (int64_t r = 0; r < n; r++)
                is_ask[r] = (uint8_t)(in_int(t->st[c].data, r, lt_width(lg), lt_signed_int(lg->type)) != 0);
            memset(val, 0, sizeof val);
            val[1][0] = 1;
            vlen[0] = vlen[1] = 8;
            bid_class = -2;
        }
    }
    if (ok == 1 && bid_class == -1 && v.n == 2 && px >= 0) {
        const int64_t ns = guess_rows(t, n);
        int dir = side_by_prices(t, cls, (uint32_t)px, ns, NULL);
        if (dir) bid_class = dir > 0 ? 0 : 1;
    }
    if (ok == 1 && bid_class == -1 && lg->type == AURA_T_BOOL) {
        snprintf(why, wcap, "side column '%s' is boolean, so it is unclear whether True means bid or ask; pass "
                 "side_values=(bid_value, ask_value), e.g. side_values=(True, False)", nm);
        ok = 0;
    } else if (ok == 1 && bid_class == -1) {
        snprintf(why, wcap, "side column '%s': which value is bid and which is ask is unclear; pass "
                 "side_values=(bid_value, ask_value)", nm);
        ok = 0;
    }
    if (ok == 1 && bid_class >= 0) {
        for (int64_t r = 0; r < n; r++) is_ask[r] = (uint8_t)(cls[r] != bid_class);
        if (bid_class == 1) { /* bid value first */
            uint8_t tv[AURA_MAX_NAME], tl = vlen[0];
            memcpy(tv, val[0], AURA_MAX_NAME);
            memcpy(val[0], val[1], AURA_MAX_NAME);
            vlen[0] = vlen[1];
            memcpy(val[1], tv, AURA_MAX_NAME);
            vlen[1] = tl;
        }
    }
    if (ok == 1 && vlen[0] == vlen[1] && !memcmp(val[0], val[1], vlen[0])) {
        snprintf(why, wcap, "side_values must be two different values");
        ok = -3;
    }
    if (ok == 1) {
        memset(d, 0, sizeof *d);
        memcpy(d->name, nm, strlen(nm) + 1);
        d->logical = *lg;
        d->position = c;
        d->role = AURA_ROLE_SIDE;
        for (int q = 0; q < 2; q++) { d->value_len[q] = vlen[q]; memcpy(d->value[q], val[q], vlen[q]); }
    }
    free(cls);
    return ok;
}

/* ---- The roles nobody stated (7.9) ------------------------------------------------------------------------- */

/* Of the columns with ok[c], the one whose name is a word of the list, else the one whose name has such a word,
   when there is exactly one at the best rank; -1 otherwise */
static int32_t by_name(const TypedIn *t, const uint8_t *ok, const char *const *list) {
    int32_t pick[3] = {-1, -1, -1}, cnt[3] = {0, 0, 0};
    for (uint32_t c = 0; c < t->n; c++) {
        if (!ok[c]) continue;
        int r = name_has_word(t->names[c], list);
        if (r) { pick[r] = (int32_t)c; cnt[r]++; }
    }
    if (cnt[2]) return cnt[2] == 1 ? pick[2] : -1;
    return cnt[1] == 1 ? pick[1] : -1;
}

/* Row r of number column c as a double: the order of the values (a test of the role rule, not a stored value) */
static double st_double(const TypedIn *t, uint32_t c, int64_t r) {
    const TStage *s = &t->st[c];
    const AuraLogical *lg = &t->types[c];
    switch (lg->type) {
    case AURA_T_FLOAT64: { double x; memcpy(&x, s->data + 8 * r, 8); return x; }
    case AURA_T_FLOAT32: { float x; memcpy(&x, s->data + 4 * r, 4); return x; }
    case AURA_T_UINT64: { uint64_t x; memcpy(&x, s->data + 8 * r, 8); return (double)x; }
    case AURA_T_DECIMAL: { int64_t lo, hi; in_dec(s->data, r, lg->dec_width, &lo, &hi); return (double)lo; }
    default: return (double)in_int(s->data, r, lt_width(lg), st_signed(lg->type));
    }
}

typedef struct { double v; int64_t r; } BookRank;
static int book_rank_cmp(const void *a, const void *b) {
    const BookRank *x = (const BookRank *)a, *y = (const BookRank *)b;
    return (x->v > y->v) - (x->v < y->v);
}

/* Rank the prices of column px over rows [0, ns) once so book_uncrossed_ranked can test every candidate qty column
   without re-sorting ns prices per q. Returns R (number of distinct prices), or 0 on error. */
static int64_t book_rank_prices(const TypedIn *t, uint32_t px, int64_t ns, BookRank *rk, int64_t *lvl) {
    if (ns <= 0) return 0;
    for (int64_t r = 0; r < ns; r++) { rk[r].v = st_double(t, px, r); rk[r].r = r; }
    qsort(rk, (size_t)ns, sizeof *rk, book_rank_cmp);
    int64_t R = 0;
    for (int64_t k = 0; k < ns; k++) {
        if (k && rk[k].v != rk[k - 1].v) R++;
        lvl[rk[k].r] = R;
    }
    return R + 1;
}

/* The book of rows [0, ns) with side classes cls (bid_class: the class whose prices are lower), pre-ranked prices
   lvl[0..ns) in [0, R) and quantities from column qt (a level rests while its quantity is above 0): after every row
   where both sides rest, is the best bid below the best ask? 1 when it is after more than half of them. */
static int book_uncrossed_ranked(const TypedIn *t, const uint8_t *cls, int bid_class, const int64_t *lvl, int64_t R,
                                 uint32_t qt, int64_t ns, uint64_t *rest[2]) {
    if (ns <= 0 || R <= 0) return 0;
    const int64_t W = (R + 63) / 64;
    memset(rest[0], 0, (size_t)W * 8);
    memset(rest[1], 0, (size_t)W * 8);
    int64_t best[2] = {-1, -1}, both = 0, ok = 0; /* best bid: the highest resting level; best ask: the lowest */
    for (int64_t r = 0; r < ns; r++) {
        const int g = cls[r] != bid_class; /* 0 bid, 1 ask */
        const int64_t k = lvl[r];
        const int on = st_double(t, qt, r) > 0;
        uint64_t *b = rest[g];
        if (on) {
            b[k >> 6] |= 1ULL << (k & 63);
            if (best[g] < 0 || (g == 0 ? k > best[g] : k < best[g])) best[g] = k;
        } else {
            b[k >> 6] &= ~(1ULL << (k & 63));
            if (k == best[g]) { /* the next resting level on that side */
                best[g] = -1;
                if (g == 0) {
                    for (int64_t w = k >> 6; w >= 0 && best[g] < 0; w--) {
                        uint64_t m = b[w] & (w == (k >> 6) ? ((1ULL << (k & 63)) - 1) : ~0ULL);
                        if (m) best[g] = w * 64 + 63 - __builtin_clzll(m);
                    }
                } else {
                    for (int64_t w = k >> 6; w < W && best[g] < 0; w++) {
                        uint64_t m = b[w] & (w == (k >> 6) ? ~((2ULL << (k & 63)) - 1) : ~0ULL);
                        if ((k & 63) == 63 && w == (k >> 6)) m = 0;
                        if (m) best[g] = w * 64 + __builtin_ctzll(m);
                    }
                }
            }
        }
        if (best[0] >= 0 && best[1] >= 0) { both++; ok += best[0] < best[1]; }
    }
    return both > 0 && 2 * ok > both;
}

/* A list of column names for a message: "'a' or 'b'", "'a', 'b' or 'c'" */
static void name_list(const TypedIn *t, const int32_t *cols, int nc, char *out, size_t cap) {
    size_t p = 0;
    out[0] = 0;
    for (int k = 0; k < nc && p + 8 < cap; k++)
        p += (size_t)snprintf(out + p, cap - p, "%s'%s'", k == 0 ? "" : k == nc - 1 ? " or " : ", ", t->names[cols[k]]);
}

/* Add column c to a candidate list (no repeats) */
static void cand_add(int32_t *list, uint32_t *n, int32_t c) {
    for (uint32_t k = 0; k < *n && k < AURA_SUGGEST_CANDIDATES; k++) if (list[k] == c) return;
    if (*n < AURA_SUGGEST_CANDIDATES) list[*n] = c;
    (*n)++;
}

/* Find the side, the price and the quantity nobody stated (SPEC 7.9). An assignment (side, price, quantity) holds by
   the values when the prices split the side's two values (side_by_prices, on the sample) and the book of those three
   columns stays uncrossed (book_uncrossed). Decided by the values when exactly one assignment holds and the side and
   the price cannot be read the other way round (a price column of two values and a numeric side); by the names when
   of several (or of none) exactly one has role words in the names of all the columns it assigns. Otherwise not
   decided: the candidates go to S and *msg says what to state. *dir: the side given by the prices (+1: class 0 of the
   side is bids), 0 when the names chose. */
#define BOOK_PICKS 64
static int guess_book(TypedIn *t, int64_t n, int32_t ts, const uint8_t *numc, int32_t *side, int32_t *px,
                      int32_t *qt, int *dir, AuraBookSuggestion *S, char *msg, size_t mcap) {
    const int64_t ns = guess_rows(t, n);
    char why[8];
    const int st_s = *side >= 0, st_p = *px >= 0, st_q = *qt >= 0;
    uint8_t *cls = (uint8_t *)malloc((size_t)(ns ? ns : 1)), *cand = (uint8_t *)calloc(t->n, 1),
            *two = (uint8_t *)calloc(t->n, 1), *qok = (uint8_t *)calloc(t->n, 1);
    BookRank *rk = NULL;
    int64_t *lvl = NULL;
    uint64_t *rest[2] = {NULL, NULL};
    int64_t rest_wcap = 0, ranked_R = 0;
    int32_t ranked_p = -1;
    int32_t ps[BOOK_PICKS][3];
    int pd[BOOK_PICKS], np = 0, found = 0;
    msg[0] = 0;
    if (!cls || !cand || !two || !qok) { snprintf(msg, mcap, "out of memory"); goto out; }
    for (uint32_t c = 0; c < t->n; c++) qok[c] = numc[c] && st_nonneg(t, c, ns, why, sizeof why);
    for (uint32_t s = 0; s < t->n; s++) {
        if ((st_s && (int32_t)s != *side) ||
            (!st_s && (t->role[s] || (int32_t)s == ts || !side_type_ok_n(t->types[s].type, n) || st_has_null(t, s, n))))
            continue;
        SideVals v;
        side_classes(t, s, ns, cls, &v);
        /* a candidate for the side: BOOL, an integer or text without nulls, two values (or fewer, or with stated
           side values more, with a side word in its name) */
        cand[s] = v.n == 2 || (v.n > 2 ? t->side_values && name_has_word(t->names[s], W_SIDE) : name_has_word(t->names[s], W_SIDE));
        two[s] = v.n == 2;
        if (st_s) cand[s] = 1;
        if (!cand[s] || v.n != 2) continue;
        for (uint32_t p = 0; p < t->n; p++) {
            if (p == s || (st_p && (int32_t)p != *px) || (!st_p && !numc[p])) continue;
            const int d = side_by_prices(t, cls, p, ns, NULL);
            if (!d) continue;
            for (uint32_t q = 0; q < t->n; q++) {
                if (q == s || q == p || (st_q && (int32_t)q != *qt) || (!st_q && !qok[q])) continue;
                if (ns <= 0) continue;
                if (ranked_p != (int32_t)p) {
                    if (!rk) rk = (BookRank *)malloc(sizeof(BookRank) * (size_t)ns);
                    if (!lvl) lvl = (int64_t *)malloc(sizeof(int64_t) * (size_t)ns);
                    if (!rk || !lvl) { snprintf(msg, mcap, "out of memory"); goto out; }
                    ranked_R = book_rank_prices(t, p, ns, rk, lvl);
                    ranked_p = (int32_t)p;
                    const int64_t W = (ranked_R + 63) / 64;
                    if (W > rest_wcap) {
                        uint64_t *r0 = (uint64_t *)realloc(rest[0], (size_t)W * 8);
                        if (!r0) { snprintf(msg, mcap, "out of memory"); goto out; }
                        rest[0] = r0;
                        uint64_t *r1 = (uint64_t *)realloc(rest[1], (size_t)W * 8);
                        if (!r1) { snprintf(msg, mcap, "out of memory"); goto out; }
                        rest[1] = r1;
                        rest_wcap = W;
                    }
                }
                if (!book_uncrossed_ranked(t, cls, d > 0 ? 0 : 1, lvl, ranked_R, q, ns, rest)) continue;
                if (np < BOOK_PICKS) { ps[np][0] = (int32_t)s; ps[np][1] = (int32_t)p; ps[np][2] = (int32_t)q; pd[np] = d; }
                np++;
            }
        }
    }
    if (np > BOOK_PICKS) np = BOOK_PICKS; /* the names below choose among the first ones, or nothing is decided */
    int pick = -1;
    uint8_t ev = AURA_EVIDENCE_VALUES;
    if (np == 1) {
        pick = 0;
        /* the side and the price the other way round: a price column of two values that a numeric side could
           price as well (the test is symmetric then) */
        if (!st_s && !st_p && two[ps[0][1]] && numc[ps[0][0]]) {
            if (name_has_word(t->names[ps[0][0]], W_SIDE) || name_has_word(t->names[ps[0][1]], W_BOOK_PRICE)) ev = AURA_EVIDENCE_NAME;
            else {
                snprintf(msg, mcap, "order book roles are ambiguous: the side and the price cannot be told apart by "
                         "their values ('%s', '%s' hold two values each); state side= and price=",
                         t->names[ps[0][0]], t->names[ps[0][1]]);
                cand_add(S->candidates[AURA_ROLE_SIDE], &S->ncandidates[AURA_ROLE_SIDE], ps[0][0]);
                cand_add(S->candidates[AURA_ROLE_SIDE], &S->ncandidates[AURA_ROLE_SIDE], ps[0][1]);
                cand_add(S->candidates[AURA_ROLE_PRICE], &S->ncandidates[AURA_ROLE_PRICE], ps[0][1]);
                cand_add(S->candidates[AURA_ROLE_PRICE], &S->ncandidates[AURA_ROLE_PRICE], ps[0][0]);
                pick = -1;
            }
        }
    } else if (np > 1) {
        /* the names tell the assignments apart: every column a pick assigns has its role's word */
        int best = -1, cnt = 0;
        for (int k = 0; k < np; k++) {
            int a = st_s ? 2 : name_has_word(t->names[ps[k][0]], W_SIDE), b = st_p ? 2 : name_has_word(t->names[ps[k][1]], W_BOOK_PRICE),
                c = st_q ? 2 : name_has_word(t->names[ps[k][2]], W_BOOK_QTY);
            if (!a || !b || !c) continue;
            int sc = a + b + c;
            if (sc > best) { best = sc; cnt = 1; pick = k; } else if (sc == best) cnt++;
        }
        if (cnt != 1) pick = -1;
        ev = AURA_EVIDENCE_NAME;
        if (pick < 0) {
            /* what the assignments that hold leave open */
            for (int k = 0; k < np; k++) {
                cand_add(S->candidates[AURA_ROLE_SIDE], &S->ncandidates[AURA_ROLE_SIDE], ps[k][0]);
                cand_add(S->candidates[AURA_ROLE_PRICE], &S->ncandidates[AURA_ROLE_PRICE], ps[k][1]);
                cand_add(S->candidates[AURA_ROLE_QTY], &S->ncandidates[AURA_ROLE_QTY], ps[k][2]);
            }
            char a[160], b[160], c[160];
            size_t p = 0;
            p += (size_t)snprintf(msg + p, mcap - p, "order book roles are ambiguous:");
            const char *sep = "";
            static const char *const RW[] = {"side", "price", "quantity"};
            static const uint8_t RR[] = {AURA_ROLE_SIDE, AURA_ROLE_PRICE, AURA_ROLE_QTY};
            char *buf[3] = {a, b, c};
            for (int r = 0; r < 3; r++) {
                const uint32_t nc = S->ncandidates[RR[r]];
                if (nc < 2) continue;
                name_list(t, S->candidates[RR[r]], (int)(nc < AURA_SUGGEST_CANDIDATES ? nc : AURA_SUGGEST_CANDIDATES), buf[r], 160);
                p += (size_t)snprintf(msg + p, mcap - p, "%s %s could be %s", sep, RW[r], buf[r]);
                sep = ";";
            }
            if (p < mcap) snprintf(msg + p, mcap - p, "%s state %s%s%s", sep[0] ? ";" : "",
                                   S->ncandidates[AURA_ROLE_SIDE] > 1 ? "side= " : "",
                                   S->ncandidates[AURA_ROLE_PRICE] > 1 ? "price= " : "",
                                   S->ncandidates[AURA_ROLE_QTY] > 1 ? "qty=" : "");
        }
    } else {
        /* no assignment holds by the values (a book of one side, or crossed throughout): the names alone */
        ev = AURA_EVIDENCE_NAME;
        int32_t s = st_s ? *side : by_name(t, cand, W_SIDE);
        uint8_t *ok = (uint8_t *)calloc(t->n, 1);
        if (!ok) { snprintf(msg, mcap, "out of memory"); goto out; }
        for (uint32_t c = 0; c < t->n; c++) ok[c] = numc[c] && (int32_t)c != s;
        int32_t p = st_p ? *px : by_name(t, ok, W_BOOK_PRICE);
        for (uint32_t c = 0; c < t->n; c++) ok[c] = qok[c] && (int32_t)c != s && (int32_t)c != p;
        int32_t q = st_q ? *qt : by_name(t, ok, W_BOOK_QTY);
        free(ok);
        if (s >= 0 && p >= 0 && q >= 0) { *side = s; *px = p; *qt = q; *dir = 0; found = 1; }
        else {
            for (uint32_t c = 0; c < t->n; c++) {
                if (!st_s && cand[c]) cand_add(S->candidates[AURA_ROLE_SIDE], &S->ncandidates[AURA_ROLE_SIDE], (int32_t)c);
                if (!st_p && numc[c]) cand_add(S->candidates[AURA_ROLE_PRICE], &S->ncandidates[AURA_ROLE_PRICE], (int32_t)c);
                if (!st_q && qok[c]) cand_add(S->candidates[AURA_ROLE_QTY], &S->ncandidates[AURA_ROLE_QTY], (int32_t)c);
            }
            char a[100], b[100];
            name_list(t, S->candidates[AURA_ROLE_SIDE], (int)(S->ncandidates[AURA_ROLE_SIDE] < 8 ? S->ncandidates[AURA_ROLE_SIDE] : 8), a, sizeof a);
            name_list(t, S->candidates[AURA_ROLE_PRICE], (int)(S->ncandidates[AURA_ROLE_PRICE] < 8 ? S->ncandidates[AURA_ROLE_PRICE] : 8), b, sizeof b);
            snprintf(msg, mcap, "order book roles not found: no side, price and quantity columns fit by their values "
                     "(bids priced below asks, an uncrossed book) and the names do not decide (side candidates: %s; "
                     "number columns: %s); state side=, price= and qty=",
                     a[0] ? a : "none", b[0] ? b : "none");
        }
    }
    if (pick >= 0) { *side = ps[pick][0]; *px = ps[pick][1]; *qt = ps[pick][2]; *dir = pd[pick]; found = 1; }
    if (found) {
        S->evidence[AURA_ROLE_SIDE] = st_s ? AURA_EVIDENCE_STATED : ev;
        S->evidence[AURA_ROLE_PRICE] = st_p ? AURA_EVIDENCE_STATED : ev;
        S->evidence[AURA_ROLE_QTY] = st_q ? AURA_EVIDENCE_STATED : ev;
    }
out:
    free(cls); free(cand); free(two); free(qok);
    free(rk); free(lvl); free(rest[0]); free(rest[1]);
    return found;
}

/* ---- Messages ---------------------------------------------------------------------------------------------- */
/* chg[r] |= row r differs from row r - 1 (1 <= r < n) in staged column c: values (bit patterns, text bytes) or
   nulls; the staging holds zeros (empty text) under nulls, so two nulls are the same and a null differs from any
   value but through its null byte */
static void st_changes(const TypedIn *t, uint32_t c, int64_t n, uint8_t *chg) {
    const TStage *s = &t->st[c];
    if (t->types[c].type == AURA_T_NULL || n < 2) return;
    if (s->ids) { /* text as ids of distinct values: an integer compare */
        const int32_t *v = s->ids;
        for (int64_t r = 1; r < n; r++) chg[r] |= (uint8_t)(v[r] != v[r - 1]);
    } else if (s->offs) {
        for (int64_t r = 1; r < n; r++) {
            int64_t la = s->offs[r] - s->offs[r - 1], lb = s->offs[r + 1] - s->offs[r];
            chg[r] |= (uint8_t)(la != lb || (la && memcmp(s->data + s->offs[r - 1], s->data + s->offs[r], (size_t)la)));
        }
    } else {
        const uint32_t w = lt_width(&t->types[c]);
        const uint8_t *d = s->data;
        switch (w) {
        case 1: for (int64_t r = 1; r < n; r++) chg[r] |= (uint8_t)(d[r] != d[r - 1]); break;
        case 2: { const uint16_t *v = (const uint16_t *)(const void *)d; for (int64_t r = 1; r < n; r++) chg[r] |= (uint8_t)(v[r] != v[r - 1]); break; }
        case 4: { const uint32_t *v = (const uint32_t *)(const void *)d; for (int64_t r = 1; r < n; r++) chg[r] |= (uint8_t)(v[r] != v[r - 1]); break; }
        case 8: { const uint64_t *v = (const uint64_t *)(const void *)d; for (int64_t r = 1; r < n; r++) chg[r] |= (uint8_t)(v[r] != v[r - 1]); break; }
        default: for (int64_t r = 1; r < n; r++) chg[r] |= (uint8_t)(memcmp(d + (size_t)r * w, d + (size_t)(r - 1) * w, w) != 0); break;
        }
    }
    if (s->nulls) for (int64_t r = 1; r < n; r++) chg[r] |= (uint8_t)(s->nulls[r] != s->nulls[r - 1]);
}

/* Rows [0, n) cut into messages: row 0, a change of a key column (keys[c]), a row of the bid side after one of the
   ask side, and a message without levels (mo[r], or mo NULL: none) is one of its own. cut[r] (n bytes) marks the
   first row of each message, starts (n + 1 room) lists them; returns the number of messages */
static int64_t book_cut(const TypedIn *t, int64_t n, const uint8_t *keys, const uint8_t *is_ask, const uint8_t *mo,
                        uint8_t *cut, int64_t *starts) {
    if (n == 0) { starts[0] = 0; return 0; }
    cut[0] = 1;
    for (int64_t r = 1; r < n; r++) cut[r] = (uint8_t)(is_ask[r - 1] & !is_ask[r]);
    for (uint32_t c = 0; c < t->n; c++) if (keys[c]) st_changes(t, c, n, cut);
    for (int64_t r = 0; mo && r < n; r++)
        if (mo[r]) { cut[r] = 1; if (r + 1 < n) cut[r + 1] = 1; }
    int64_t m = 0;
    for (int64_t r = 0; r < n; r++) if (cut[r]) starts[m++] = r;
    starts[m] = n;
    return m;
}

/* Messages without levels (7.2, 7.9): a row whose price is null is a message of its own with no level rows, and its
   side and its quantity are null too. *mo marks those rows (NULL when there are none), *lvl lists the other rows
   (the level rows) and *nl counts them. A null side or quantity on a level row is refused by the checks of the level
   rows. */
static int book_empty_rows(const TypedIn *t, int32_t side, int32_t px, int32_t qt, int64_t n, uint8_t **mo,
                           int64_t **lvl, int64_t *nl) {
    *mo = NULL;
    *lvl = NULL;
    *nl = n;
    const uint8_t *pn = t->st[px].nulls;
    int64_t k = 0;
    for (int64_t r = 0; pn && r < n; r++) k += pn[r] != 0;
    if (!k) return AURA_OK;
    uint8_t *m = (uint8_t *)malloc((size_t)n);
    int64_t *l = (int64_t *)malloc(sizeof(int64_t) * (size_t)(n - k ? n - k : 1));
    if (!m || !l) { free(m); free(l); return terr(AURA_ERR_NOMEM, "out of memory"); }
    const uint8_t *sn = t->st[side].nulls, *qn = qt >= 0 ? t->st[qt].nulls : NULL;
    int64_t j = 0;
    for (int64_t r = 0; r < n; r++) {
        m[r] = pn[r] != 0;
        if (!m[r]) { l[j++] = r; continue; }
        const int s_null = t->types[side].type == AURA_T_NULL || (sn && sn[r]);
        const int q_null = qt < 0 || t->types[qt].type == AURA_T_NULL || (qn && qn[r]);
        if (!s_null || !q_null) {
            free(m);
            free(l);
            return terr(AURA_ERR_TYPE, "row %lld: '%s' is null but '%s' is not: a row whose price is null is a message "
                        "without levels, and holds neither a side nor a quantity", (long long)r, t->names[px],
                        t->names[s_null ? qt : side]);
        }
    }
    *mo = m;
    *lvl = l;
    *nl = n - k;
    return AURA_OK;
}

/* A level column (stored per level row) holds a null on every message without levels (it has no level row to be on);
   0 with the reason when it does not */
static int book_empty_level_ok(const TypedIn *t, uint32_t c, const uint8_t *mo, int64_t n, char *why, size_t wcap) {
    if (!mo || t->types[c].type == AURA_T_NULL) return 1;
    const uint8_t *nl = t->st[c].nulls;
    for (int64_t r = 0; r < n; r++)
        if (mo[r] && !(nl && nl[r])) {
            snprintf(why, wcap, "row %lld: '%s' has a value on a message without levels (a row whose price is null); a "
                     "level column is null there, or a message column", (long long)r, t->names[c]);
            return 0;
        }
    return 1;
}

/* Column c is constant within every message (cut: the first row of each), with n bytes of scratch */
static int book_constant(const TypedIn *t, uint32_t c, const uint8_t *cut, int64_t n, uint8_t *scratch) {
    if (n < 2) return 1;
    memset(scratch, 0, (size_t)n);
    st_changes(t, c, n, scratch);
    uint8_t bad = 0;
    for (int64_t r = 1; r < n; r++) bad |= (uint8_t)(scratch[r] & !cut[r]);
    return !bad;
}

/* Staged column c reduced to the rows idx[0 .. m) (a message column: its value at the start of each message) */
static int st_gather(TypedIn *t, uint32_t c, const int64_t *idx, int64_t m) {
    TStage *s = &t->st[c];
    const AuraLogical *lg = &t->types[c];
    TStage o;
    memset(&o, 0, sizeof o);
    size_t cnt = (size_t)(m ? m : 1);
    if (s->nulls) {
        if (!(o.nulls = (uint8_t *)malloc(cnt))) return AURA_ERR_NOMEM;
        o.ncap = m;
        for (int64_t k = 0; k < m; k++) o.nulls[k] = s->nulls[idx[k]];
    }
    if (lg->type != AURA_T_NULL && s->ids) {
        /* text as ids: the rows' ids, the same dictionary */
        if (!(o.ids = (int32_t *)malloc(sizeof(int32_t) * cnt))) { tstage_free(&o); return AURA_ERR_NOMEM; }
        o.idcap = m;
        for (int64_t k = 0; k < m; k++) o.ids[k] = s->ids[idx[k]];
        o.data = s->data; o.cap = s->cap; o.nbytes = s->nbytes; o.offs = s->offs; o.ocap = s->ocap;
        o.dn = s->dn; o.ht = s->ht; o.hcap = s->hcap;
        o.hseed[0] = s->hseed[0]; o.hseed[1] = s->hseed[1];
        s->data = NULL; s->offs = NULL; s->ht = NULL;
    } else if (lg->type != AURA_T_NULL) {
        if (s->offs) {
            int64_t tot = 0;
            for (int64_t k = 0; k < m; k++) tot += s->offs[idx[k] + 1] - s->offs[idx[k]];
            o.offs = (int64_t *)malloc(sizeof(int64_t) * (cnt + 1));
            o.data = (uint8_t *)malloc((size_t)(tot ? tot : 1));
            if (!o.offs || !o.data) { tstage_free(&o); return AURA_ERR_NOMEM; }
            o.ocap = m + 1;
            o.cap = tot;
            o.offs[0] = 0;
            for (int64_t k = 0; k < m; k++) {
                int64_t l = s->offs[idx[k] + 1] - s->offs[idx[k]];
                if (l) memcpy(o.data + o.nbytes, s->data + s->offs[idx[k]], (size_t)l);
                o.nbytes += l;
                o.offs[k + 1] = o.nbytes;
            }
        } else {
            uint32_t w = lt_width(lg);
            if (!(o.data = (uint8_t *)malloc(cnt * w))) { tstage_free(&o); return AURA_ERR_NOMEM; }
            o.cap = m * (int64_t)w;
            for (int64_t k = 0; k < m; k++) memcpy(o.data + (size_t)k * w, s->data + (size_t)idx[k] * w, w);
        }
    }
    tstage_free(s);
    *s = o;
    return AURA_OK;
}

/* Blocks per batch of book_feed: match WRITE_WAVE_MAX so order-book waves saturate all worker threads
   (memory-capped by child rows per chunk). Not a value of the data: it changes no byte of the file. */
#define BOOK_CHUNK WRITE_WAVE_MAX

/* ---- Coding the book --------------------------------------------------------------------------------------- */
/* One stored column of the book: the caller column it comes from (or -1 for one the book adds: its values in
   extra, BOOL bytes, one per message) */
typedef struct {
    int32_t        caller;
    const uint8_t *extra;
} BookCol;

/* Stored column col (from caller column c) can be handed to the container writer as its staged values: 8 bytes per
   row in the lane's form (int64, uint64 bits, times; a double the writer turns into ticks, or a raw double's bits), no
   nulls, no text form or exceptions. A wide table's price and quantity rows (wide) are such arrays already. */
static int book_direct(const TypedIn *t, const AuraColumn *col, uint32_t c, int wide) {
    if (col->text_form || (col->column_flags & AURA_COL_EXCEPTIONS)) return 0;
    if (wide && col->axis == 1) return 1;
    const uint8_t ty = t->types[c].type;
    if (t->st[c].nulls || lt_width(&t->types[c]) != 8) return 0;
    if (col->phys_kind == AURA_KIND_INT64)
        return ty == AURA_T_INT64 || ty == AURA_T_UINT64 || ty == AURA_T_TIMESTAMP || ty == AURA_T_DATE64 ||
               ty == AURA_T_TIME64 || ty == AURA_T_DURATION;
    return col->phys_kind == AURA_KIND_FLOAT64 && ty == AURA_T_FLOAT64;
}

/* The schema's columns are set; code the book: messages [0, m) with counts gc[0], gc[1], parent columns from the
   staged (gathered) arrays, child columns from the staged rows (rows of the child axis: idx NULL = the staged rows
   in order, else the staged row of each level row: a wide table's levels). stream: these are not the book's last
   messages (a book that streams), so no batch is taken to end a block. */
static int book_feed(AuraWriter *w, const BookCol *bc, int64_t m, int64_t *const gc[2], const int64_t *crow,
                     const uint8_t *cvals_px, const uint8_t *cvals_qt, int stream) {
    TypedIn *t = w->typed;
    const AuraSchema *sc = &w->schema;
    AuraArrayIn *sa = (AuraArrayIn *)calloc(t->n, sizeof(AuraArrayIn));
    AuraColIn *cin = (AuraColIn *)calloc(sc->num_columns, sizeof(AuraColIn));
    if (!sa || !cin) { free(sa); free(cin); return terr(AURA_ERR_NOMEM, "out of memory"); }
    tstage_arrays(t, sa);
    /* batches of BOOK_CHUNK whole blocks, cut where the writer cuts its blocks (block_extent over all the messages),
       so the writer codes each batch straight from the conversion buffers, which hold one batch */
    int rc = AURA_OK;
    int64_t m0 = 0, c0 = 0;
    while (m0 < m && rc == AURA_OK) {
        int64_t m1 = m0, c1 = c0;
        const int max_b = (!w->hints_ready) ? (BOOK_CHUNK + 1) : BOOK_CHUNK;
        for (int b = 0; b < max_b && m1 < m; b++) {
            int64_t bp, bcn;
            block_extent(sc, m, (const int64_t *const *)gc, m1, &bp, &bcn);
            if (b > 0 && c1 - c0 + bcn > (INT64_C(4) << 20)) break;
            m1 += bp;
            c1 += bcn;
        }
        int64_t nm = m1 - m0, nc = c1 - c0;
        if ((rc = cv_reserve(t, sc->num_columns, nm > nc ? nm : nc)) != AURA_OK) { rc = terr(rc, "out of memory"); break; }
        memset(cin, 0, sizeof(AuraColIn) * sc->num_columns);
        for (uint32_t j = 0; j < sc->num_columns && rc == AURA_OK; j++) {
            const AuraColumn *col = &sc->columns[j];
            if (bc[j].caller < 0) { /* a flag the book adds */
                if ((rc = cv_ensure_buf(t, j, (size_t)(nm ? nm : 1))) != AURA_OK) { rc = terr(rc, "out of memory"); break; }
                uint8_t *o = (uint8_t *)t->cv_buf[j];
                memcpy(o, bc[j].extra + m0, (size_t)nm);
                cin[j].data = o;
                continue;
            }
            const uint32_t c = (uint32_t)bc[j].caller;
            const int64_t at = col->axis ? c0 : m0;
            if (book_direct(t, col, c, crow != NULL)) {
                /* the staged 8-byte values are the lane's already (no nulls): handed over as they are */
                const uint8_t *base = crow && col->axis ? ((col->role & (AURA_ROLE_MASK | AURA_ROLE_HIDDEN)) == (AURA_ROLE_PRICE | AURA_ROLE_HIDDEN) ? cvals_px : cvals_qt)
                                                        : t->st[c].data;
                cin[j].data = base ? base + 8 * (size_t)at : NULL;
                cin[j].input_is_f64 = col->phys_kind == AURA_KIND_FLOAT64 && col->scale != 255;
                continue;
            }
            if (col->axis == 0) {
                rc = convert_column(w, j, &sa[c], &t->types[c], t->names[c], m0, nm, m0, cin);
            } else if (!crow) {
                rc = convert_column(w, j, &sa[c], &t->types[c], t->names[c], c0, nc, c0, cin);
            } else {
                /* a wide table's level rows: their values gathered (price or quantity of each level) */
                const uint8_t *src = (col->role & (AURA_ROLE_MASK | AURA_ROLE_HIDDEN)) == (AURA_ROLE_PRICE | AURA_ROLE_HIDDEN) ? cvals_px : cvals_qt;
                AuraArrayIn a;
                memset(&a, 0, sizeof a);
                a.values = src;
                rc = convert_column(w, j, &a, &t->types[c], t->names[c], c0, nc, c0, cin);
            }
        }
        if (rc != AURA_OK) break;
        const int64_t *g[2] = {gc[0] + m0, gc[1] + m0};
        /* a book that streams: more messages follow these, so the writer closes blocks where its own count does */
        w->batch_ends_block = !stream && m1 < m;
        rc = aura_writer_write_batch(w, nm, nc, g, cin);
        w->batch_ends_block = 0;
        if (rc != AURA_OK) { rc = coding_err(rc, "cannot code the book"); break; }
        m0 = m1;
        c0 = c1;
    }
    free(sa);
    free(cin);
    return rc;
}

/* The schema of a book: groups, book type, the plain settings */
static void book_schema_init(AuraWriter *w) {
    TypedIn *t = w->typed;
    AuraSchema *sc = &w->schema;
    aura_schema_init(sc);
    sc->block_target = t->block_rows;
    sc->profile = t->profile;
    sc->ts_column = AURA_TS_NONE;
    sc->num_groups = 2;
    memcpy(sc->group_names[0], "bids", 5);
    memcpy(sc->group_names[1], "asks", 5);
    sc->group_dirs[0] = -1;
    sc->group_dirs[1] = 1;
    sc->key_mode = AURA_KEY_GROUP_PRICE;
}

/* Add caller column c to the book's schema with its plan (axis, predictor), position and role */
static int book_add(AuraWriter *w, uint32_t c, uint8_t axis, uint8_t op, uint8_t ctx, uint16_t ref, uint8_t role) {
    TypedIn *t = w->typed;
    const TPlan *p = &t->plan[c];
    AuraSchema *sc = &w->schema;
    uint8_t flags = p->flags;
    int idx = aura_schema_add_column(sc, t->names[c], p->kind, axis, p->scale, flags, op, ref, AURA_NO_COLUMN, ctx,
                                     AURA_NO_COLUMN);
    if (idx < 0) return terr(AURA_ERR_SCHEMA, "column '%s' cannot be added", t->names[c]);
    AuraColumn *col = &sc->columns[idx];
    col->logical = t->types[c];
    col->position = c;
    col->unit_domain = p->domain;
    col->role = role;
    if (axis == 0) { /* text stored as numbers: message columns only (rule 19) */
        col->text_form = p->text_form;
        col->text_arg = p->text_arg;
        col->text_ndig = p->text_ndig;
        memcpy(col->text_pos, p->text_pos, sizeof(col->text_pos));
        memcpy(col->text_lit, p->text_lit, sizeof(col->text_lit));
    }
    return idx;
}

/* A plan of a level column without a text form: the dictionary (rule 19) */
static void plan_level(TypedIn *t, uint32_t c) {
    TPlan *p = &t->plan[c];
    if (!p->text_form) return;
    p->text_form = p->text_arg = p->text_ndig = 0;
    memset(p->text_pos, 0, sizeof p->text_pos);
    memset(p->text_lit, 0, sizeof p->text_lit);
    p->kind = AURA_KIND_STR;
    p->flags &= (uint8_t)~AURA_COL_EXCEPTIONS;
    if (t->types[c].type == AURA_T_FIXED_BINARY && t->types[c].fixed_width == 16) p->kind = AURA_KIND_BYTES16;
}

/* The plan of a price or quantity column: integers, or an exact decimal float at its smallest exact scale (or the
   stated one, which must keep every value exact), never exceptions (the book reads them as ticks) */
static int plan_book_number(TypedIn *t, uint32_t c, int64_t n) {
    TPlan *p = &t->plan[c];
    const TStage *s = &t->st[c];
    const uint8_t ty = t->types[c].type;
    p->flags &= (uint8_t)~(AURA_COL_EXCEPTIONS | AURA_COL_NULLABLE | AURA_COL_F32);
    if (ty == AURA_T_FLOAT64 || ty == AURA_T_FLOAT32) {
        p->kind = AURA_KIND_FLOAT64;
        p->scale = n == 0 ? 0 : t->bmemo && (t->bmemo[c] & 1) ? t->bscale[c] /* st_book_number checked it */
                 : ty == AURA_T_FLOAT64 ? aura_f64_decimal_scale((const double *)(const void *)s->data, NULL, n)
                                        : aura_f32_decimal_scale((const float *)(const void *)s->data, NULL, n);
        p->flags &= (uint8_t)~AURA_COL_UNSIGNED;
        const int16_t st = t->stated_scale[c];
        if (st >= 0) {
            if (st > 18 || st < p->scale)
                return terr(AURA_ERR_TYPE, "'%s': the stated scale %d does not hold its values exactly (they need %u "
                            "decimals); an order book stores its prices and quantities as exact decimals", t->names[c],
                            st, p->scale);
            p->scale = (uint8_t)st;
        }
    }
    return AURA_OK;
}

/* The column of a book's saved plan named like caller column c (not hidden), or NULL */
static const AuraColumn *book_plan_column(const TypedIn *t, uint32_t c) {
    const AuraSchema *pl = t->book_plan;
    for (uint32_t j = 0; pl && j < pl->num_columns; j++)
        if (!(pl->columns[j].role & AURA_ROLE_HIDDEN) && !strcmp(pl->columns[j].name, t->names[c])) return &pl->columns[j];
    return NULL;
}

/* A book written with a saved plan (5.5) takes the plan's coding of its columns. The time, the price and the quantity
   are exact (no exceptions): a scale the rows' values are exact at is taken, a smaller one (decimals lost) or another
   kind is an error. Every other column is stored as the plan says (kind, scale, flags, text form; a value off its
   grid is an exception; `more` widens NULLABLE and EXCEPTIONS when further batches may follow). c: a caller column,
   rows: its staged rows. */
static int book_plan_scale(TypedIn *t, uint32_t c, int64_t rows, int exact, int more) {
    const AuraColumn *pc = book_plan_column(t, c);
    TPlan *p = &t->plan[c];
    if (!pc) return AURA_OK;
    if (!exact) { saved_column_plan(t, c, pc, rows, more); p->flags &= (uint8_t)~AURA_COL_SNAP_CLEAR; return AURA_OK; }
    if (pc->phys_kind == p->kind && pc->scale == p->scale) return AURA_OK;
    const uint8_t ty = t->types[c].type;
    int ok = (ty == AURA_T_FLOAT64 || ty == AURA_T_FLOAT32) && p->kind == AURA_KIND_FLOAT64 && pc->phys_kind == p->kind &&
             p->scale != 255 && pc->scale != 255 && pc->scale > p->scale && pc->scale <= 18;
    if (ok && rows > 0) ok = (ty == AURA_T_FLOAT64 ? aura_f64_first_inexact((const double *)(const void *)t->st[c].data, NULL, rows, pc->scale)
                                                   : aura_f32_first_inexact((const float *)(const void *)t->st[c].data, NULL, rows, pc->scale)) < 0;
    if (!ok)
        return terr(AURA_ERR_PLAN, "the saved plan of an order book: column '%s' has kind=%s scale=%u in the plan, but a book "
                    "stores its time, price and quantity exactly and the rows give kind=%s scale=%u (a larger scale the "
                    "values are exact at is taken; a book's column coding is otherwise planned from the rows)", t->names[c],
                    aura_code_name(AURA_NAME_KIND, pc->phys_kind), pc->scale, aura_code_name(AURA_NAME_KIND, p->kind), p->scale);
    p->scale = pc->scale;
    return AURA_OK;
}

/* ... and the plan's predictor, references and context of every column of the book's schema sc. The time, price
   and quantity have the book's own coding: a plan that says otherwise is an error. */
static int book_plan_coding(const TypedIn *t, AuraSchema *sc) {
    const AuraSchema *pl = t->book_plan;
    int demote_state = 0;
    for (uint32_t j = 0; pl && j < sc->num_columns; j++) {
        AuraColumn *c = &sc->columns[j];
        const AuraColumn *pc = NULL;
        for (uint32_t k = 0; k < pl->num_columns && !pc; k++) if (!strcmp(pl->columns[k].name, c->name)) pc = &pl->columns[k];
        if (!pc) continue;
        const uint8_t r = c->role & AURA_ROLE_MASK;
        const int fixed = (int32_t)j == sc->ts_column || r == AURA_ROLE_PRICE || r == AURA_ROLE_QTY;
        if (fixed) {
            if (pc->pred_op != c->pred_op || pc->ctx_mode != (c->ctx_mode == AURA_CTX_AUTO ? AURA_CTX_NONE : c->ctx_mode) ||
                pc->ctx_column != AURA_NO_COLUMN)
                return terr(AURA_ERR_PLAN, "the saved plan of an order book: column '%s' has pred=%s ctx=%s in the plan, but "
                            "a book codes its %s as pred=%s ctx=%s (a book's column coding is planned from the rows)",
                            c->name, aura_code_name(AURA_NAME_PRED, pc->pred_op), aura_code_name(AURA_NAME_CTX, pc->ctx_mode),
                            (int32_t)j == sc->ts_column ? "time" : r == AURA_ROLE_PRICE ? "price" : "quantity", aura_code_name(AURA_NAME_PRED, c->pred_op),
                            aura_code_name(AURA_NAME_CTX, c->ctx_mode == AURA_CTX_AUTO ? AURA_CTX_NONE : c->ctx_mode));
            continue;
        }
        if ((c->column_flags & AURA_COL_OMIT_WHEN_ZERO) && (c->phys_kind == AURA_KIND_STR || c->text_form))
            return terr(AURA_ERR_PLAN, "the saved plan cannot be used: column '%s' is text stored only where '%s' is "
                        "not 0 (omit_when_zero), which would lose the text of the other rows; remove the flag",
                        c->name, pc->cond_column < pl->num_columns ? pl->columns[pc->cond_column].name : "?");
        if (pc->pred_op == AURA_OP_STATE && (c->column_flags & (AURA_COL_NULLABLE | AURA_COL_EXCEPTIONS)) &&
            !(pc->column_flags & (AURA_COL_NULLABLE | AURA_COL_EXCEPTIONS)))
            demote_state = 1;
        if (pc->pred_op == AURA_OP_STATE && demote_state) {
            c->pred_op = AURA_OP_RAW;
            c->pred_param = 0;
            c->ref_a = c->ref_b = c->ctx_column = c->cond_column = AURA_NO_COLUMN;
            c->ctx_mode = AURA_CTX_NONE;
            continue;
        }
        uint16_t ref[4] = {pc->ref_a, pc->ref_b, pc->ctx_column,
                           (c->column_flags & AURA_COL_OMIT_WHEN_ZERO) ? pc->cond_column : (uint16_t)AURA_NO_COLUMN};
        for (int q = 0; q < 4; q++) {
            if (ref[q] == AURA_NO_COLUMN) continue;
            if (ref[q] >= pl->num_columns) return terr(AURA_ERR_PLAN, "the saved plan is damaged (column '%s')", c->name);
            const char *nm = pl->columns[ref[q]].name;
            uint16_t at = AURA_NO_COLUMN;
            for (uint32_t k = 0; k < sc->num_columns; k++) if (!strcmp(sc->columns[k].name, nm)) at = (uint16_t)k;
            if (at == AURA_NO_COLUMN || at >= j)
                return terr(AURA_ERR_PLAN, "the saved plan of an order book: column '%s' refers to '%s', which the book does "
                            "not store before it", c->name, nm);
            ref[q] = at;
        }
        c->pred_op = pc->pred_op;
        c->pred_param = pc->pred_param;
        c->ref_a = ref[0];
        c->ref_b = ref[1];
        c->ctx_mode = pc->ctx_mode;
        c->ctx_column = ref[2];
        c->cond_column = ref[3];
    }
    return AURA_OK;
}

static void book_plan_marks(const TypedIn *t, AuraSchema *sc, AuraDerived *dv);

/* The schema of a flat book (7.9): message columns (time, snapshot flag, message columns as stated, then the others in
   the caller's order), the clear flag, then price, quantity and the other level columns in the caller's order. The
   roles are decided and every column is planned; parent[c] marks the message columns, found[] the found bits of the
   time, the snapshot flag, the price and the quantity. bc[j] gets stored column j's source (caller -1: the clear
   flag, its values set by the caller of this function); the side *d moves to the writer. *clear_at: the clear flag's
   stored column, or -1. */
/* A hidden column of the book: a name no caller column has (base, then base_<k>), its position after the caller's
   (and the hidden columns before it) */
static int book_hidden(AuraWriter *w, const char *base, uint8_t flags, uint8_t role, uint32_t pos) {
    TypedIn *t = w->typed;
    AuraSchema *sc = &w->schema;
    const int idx = aura_schema_add_column(sc, base, AURA_KIND_BOOL, 0, 0, flags, AURA_OP_AUTO, AURA_NO_COLUMN,
                                           AURA_NO_COLUMN, AURA_CTX_AUTO, AURA_NO_COLUMN);
    if (idx < 0) return terr(AURA_ERR_SCHEMA, "too many columns");
    for (int k = 2; ; k++) {
        int taken = 0;
        for (uint32_t c = 0; c < t->n; c++) if (!strcmp(t->names[c], sc->columns[idx].name)) taken = 1;
        if (!taken) break;
        snprintf(sc->columns[idx].name, AURA_MAX_NAME, "%s_%d", base, k);
    }
    sc->columns[idx].position = pos;
    sc->columns[idx].role = (uint8_t)(role | AURA_ROLE_HIDDEN);
    return idx;
}

/* The values of the book's hidden columns for the messages coded next: the clear flag and the unknown flag (7.10) */
static void book_set_extras(const AuraWriter *w, BookCol *bc, const uint8_t *clear, const uint8_t *unknown) {
    for (uint32_t j = 0; j < w->schema.num_columns; j++) {
        if (bc[j].caller >= 0) continue;
        const uint8_t r = w->schema.columns[j].role & AURA_ROLE_MASK;
        bc[j].extra = r == AURA_ROLE_UNKNOWN ? unknown : clear;
    }
}

static int book_flat_schema(AuraWriter *w, int32_t ts, int32_t snap, int32_t side, int32_t px, int32_t qt,
                            const uint8_t *parent, const uint8_t found[4], BookCol *bc, AuraDerived **d, int *clear_at) {
    int32_t gap = -1; /* the gap flag (7.10), stated only */
    for (uint32_t c = 0; c < w->typed->n; c++) if (w->typed->role[c] == AURA_ROLE_GAP) gap = (int32_t)c;
    TypedIn *t = w->typed;
    for (uint32_t c = 0; c < t->n; c++)
        if (t->rel_key[c] && !parent[c])
            return terr(AURA_ERR_SCHEMA, "key column '%s' must be a message column (axis 0), not a level or side column",
                        t->names[c]);
    book_schema_init(w);
    AuraSchema *sc = &w->schema;
    uint32_t nb = 0;
    int idx, rc = AURA_OK;
    if (clear_at) *clear_at = -1;
    if (ts >= 0) {
        if ((idx = book_add(w, (uint32_t)ts, 0, AURA_OP_STEP, AURA_CTX_NONE, AURA_NO_COLUMN, AURA_ROLE_TIME | found[0])) < 0) return idx;
        sc->ts_column = idx;
        sc->columns[idx].unit_domain = 1;
        bc[nb++].caller = ts;
    }
    if (snap >= 0) {
        if ((idx = book_add(w, (uint32_t)snap, 0, AURA_OP_AUTO, AURA_CTX_AUTO, AURA_NO_COLUMN, AURA_ROLE_SNAPSHOT | found[1])) < 0) return idx;
        bc[nb++].caller = snap;
    }
    if (gap >= 0) {
        if ((idx = book_add(w, (uint32_t)gap, 0, AURA_OP_AUTO, AURA_CTX_AUTO, AURA_NO_COLUMN, AURA_ROLE_GAP)) < 0) return idx;
        bc[nb++].caller = gap;
    }
    for (int pass = 0; pass < 2; pass++)
        for (uint32_t c = 0; c < t->n; c++) {
            if ((int32_t)c == ts || (int32_t)c == snap || (int32_t)c == gap || !parent[c]) continue;
            if (pass == 0 ? t->role[c] != AURA_ROLE_MESSAGE : t->role[c] == AURA_ROLE_MESSAGE) continue;
            if ((idx = book_add(w, c, 0, AURA_OP_AUTO, AURA_CTX_AUTO, AURA_NO_COLUMN,
                                t->role[c] == AURA_ROLE_MESSAGE ? AURA_ROLE_MESSAGE : 0)) < 0) return idx;
            bc[nb++].caller = (int32_t)c;
        }
    uint32_t hpos = t->n; /* hidden columns: positions after the caller's */
    if (snap >= 0 || gap >= 0) { /* the clear flag: snapshots and gaps clear the book */
        if ((idx = book_hidden(w, "_snapshot_start", AURA_COL_SNAP_CLEAR, AURA_ROLE_CLEAR, hpos++)) < 0) return idx;
        if (clear_at) *clear_at = idx;
        bc[nb].caller = -1;
        bc[nb++].extra = NULL;
    }
    if (gap >= 0) { /* the unknown flag: from a gap to the next snapshot (7.10) */
        if ((idx = book_hidden(w, "_book_unknown", 0, AURA_ROLE_UNKNOWN, hpos++)) < 0) return idx;
        bc[nb].caller = -1;
        bc[nb++].extra = NULL;
    }
    int pi = book_add(w, (uint32_t)px, 1, AURA_OP_LADDER, AURA_CTX_DEPTH8, AURA_NO_COLUMN, AURA_ROLE_PRICE | found[2]);
    if (pi < 0) return pi;
    sc->columns[pi].unit_domain = 2;
    bc[nb++].caller = px;
    if ((idx = book_add(w, (uint32_t)qt, 1, AURA_OP_STATE, AURA_CTX_DEPTH8, (uint16_t)pi, AURA_ROLE_QTY | found[3])) < 0) return idx;
    sc->columns[idx].unit_domain = 3;
    bc[nb++].caller = qt;
    for (uint32_t c = 0; c < t->n; c++) {
        if (parent[c] || (int32_t)c == side || (int32_t)c == px || (int32_t)c == qt) continue;
        if ((idx = book_add(w, c, 1, AURA_OP_AUTO, AURA_CTX_AUTO, AURA_NO_COLUMN,
                            t->role[c] == AURA_ROLE_LEVEL ? AURA_ROLE_LEVEL : 0)) < 0) return idx;
        bc[nb++].caller = (int32_t)c;
    }
    /* positions: the caller's; the clear flag after them */
    sc->num_derived = 1;
    sc->book_flags = (uint8_t)((t->none_snapshot ? AURA_BOOK_NO_SNAPSHOT : 0) | ((t->flags & AURA_W_NO_TIME) ? AURA_BOOK_NO_TIME : 0));
    w->derived = *d;
    *d = NULL;
    book_plan_marks(t, sc, w->derived);
    if (t->book_plan && (rc = book_plan_coding(t, sc)) != AURA_OK) return rc;
    rc = validate_schema(sc);
    if (rc == AURA_OK) rc = validate_derived(sc, w->derived, 1);
    if (rc != AURA_OK && t->book_plan) return terr(rc, "the saved plan of an order book: %s", g_last_error);
    if (rc != AURA_OK) return terr(rc, "internal error: the book's columns do not form a valid schema");
    for (uint32_t k = 0; k < t->nmeta && rc == AURA_OK; k++) {
        rc = aura_writer_set_meta(w, t->meta[k].key, t->meta[k].value, t->meta[k].value_len);
        if (rc != AURA_OK) rc = terr(rc, "metadata key '%s' cannot be stored", t->meta[k].key);
    }
    return rc;
}

/* The flat book (7.9): roles stated or decided (by the values, else by the names), or an error naming what to state */
/* A book written with a saved plan (saved_fit_book): its roles were the plan's, taken as stated. Who decided each
   role when the plan's file was written (the found bits, what was stated to be absent) is information the plan
   carries, so the plan's own table gives the plan's file. */
static void book_plan_marks(const TypedIn *t, AuraSchema *sc, AuraDerived *dv) {
    const AuraSchema *pl = t->book_plan;
    if (!pl) return;
    int has_snapshot = 0;
    for (uint32_t i = 0; i < sc->num_columns; i++) {
        has_snapshot |= (sc->columns[i].role & AURA_ROLE_MASK) == AURA_ROLE_SNAPSHOT;
        for (uint32_t j = 0; j < pl->num_columns; j++)
            if (!strcmp(sc->columns[i].name, pl->columns[j].name) &&
                !((sc->columns[i].role ^ pl->columns[j].role) & (uint8_t)~AURA_ROLE_FOUND)) {
                sc->columns[i].role = pl->columns[j].role;
                break;
            }
    }
    for (uint32_t i = 0; i < sc->num_derived; i++)
        for (uint32_t j = 0; j < pl->num_derived; j++)
            if (!strcmp(dv[i].name, t->book_plan_derived[j].name) &&
                !((dv[i].role ^ t->book_plan_derived[j].role) & (uint8_t)~AURA_ROLE_FOUND)) {
                dv[i].role = t->book_plan_derived[j].role;
                break;
            }
    sc->book_flags = 0;
    if (sc->num_derived) {
        if ((pl->book_flags & AURA_BOOK_NO_TIME) && sc->ts_column < 0) sc->book_flags |= AURA_BOOK_NO_TIME;
        if ((pl->book_flags & AURA_BOOK_NO_SNAPSHOT) && !has_snapshot) sc->book_flags |= AURA_BOOK_NO_SNAPSHOT;
    }
}

static int book_flat(AuraWriter *w) {
    TypedIn *t = w->typed;
    const int64_t n = t->st_rows;
    char why[512] = "";
    int32_t side = -1, px = -1, qt = -1, snap = -1;
    for (uint32_t c = 0; c < t->n; c++) {
        switch (t->role[c]) {
        case AURA_ROLE_SIDE: side = (int32_t)c; break;
        case AURA_ROLE_PRICE: px = (int32_t)c; break;
        case AURA_ROLE_QTY: qt = (int32_t)c; break;
        case AURA_ROLE_SNAPSHOT: snap = (int32_t)c; break;
        default: break;
        }
    }
    AuraBookSuggestion S0, *S = t->suggest ? t->suggest : &S0;
    memset(S, 0, sizeof *S);
    for (int r = 0; r < AURA_ROLE_COUNT; r++) S->column[r] = -1;
    char msg[512] = "";
    /* the time (7.9): stated, or stated none; else the one candidate by the values (time_by_values: a timestamp
       column, an integer or date column without nulls that rises, a float column that never falls), else the one candidate
       with a time word as its whole name (else as a word of it); else not decided */
    int32_t ts = -1;
    uint8_t *mono = (uint8_t *)calloc(t->n, 1); /* the time candidates: not prices or quantities */
    if (!mono) return terr(AURA_ERR_NOMEM, "out of memory");
    if (t->flags & AURA_W_NO_TIME) S->evidence[AURA_ROLE_TIME] = AURA_EVIDENCE_STATED;
    else if (t->time_stated >= 0) { ts = t->time_stated; S->evidence[AURA_ROLE_TIME] = AURA_EVIDENCE_STATED; }
    else {
        int32_t cnt = 0, pick = -1;
        for (uint32_t c = 0; c < t->n; c++) {
            /* judged on the sample, like the side, price and quantity */
            if (t->role[c] || !time_by_values(t, c, n, guess_rows(t, n))) continue;
            mono[c] = 1;
            cnt++;
            pick = (int32_t)c;
        }
        if (cnt == 1) { ts = pick; S->evidence[AURA_ROLE_TIME] = AURA_EVIDENCE_VALUES; }
        else {
            /* the names: among the candidates, or (none: too few rows to rise) among the integer, date and
               timestamp columns without nulls */
            int32_t np[3] = {-1, -1, -1}, nc[3] = {0, 0, 0};
            for (uint32_t c = 0; c < t->n; c++) {
                const uint8_t ty = t->types[c].type;
                if (cnt ? !mono[c] : (t->role[c] || st_has_null(t, c, n) ||
                                      !(lt_int(ty) || ty == AURA_T_DATE32 || ty == AURA_T_DATE64 || ty == AURA_T_TIMESTAMP)))
                    continue;
                char words[8][AURA_MAX_NAME];
                const int nw = name_words(t->names[c], words);
                int r = 0;
                for (int i = 0; i < nw; i++) if (word_is_time(words[i])) r = nw == 1 ? 2 : 1;
                if (r) { np[r] = (int32_t)c; nc[r]++; }
            }
            ts = nc[2] ? (nc[2] == 1 ? np[2] : -1) : nc[1] == 1 ? np[1] : -1;
            if (ts >= 0) S->evidence[AURA_ROLE_TIME] = AURA_EVIDENCE_NAME;
        }
        if (ts < 0) {
            for (uint32_t c = 0; c < t->n; c++) if (mono[c]) cand_add(S->candidates[AURA_ROLE_TIME], &S->ncandidates[AURA_ROLE_TIME], (int32_t)c);
            char l[200];
            name_list(t, S->candidates[AURA_ROLE_TIME], (int)(cnt < AURA_SUGGEST_CANDIDATES ? cnt : AURA_SUGGEST_CANDIDATES), l, sizeof l);
            if (cnt) snprintf(msg, sizeof msg, "order book roles are ambiguous: the time could be %s; state ts= (or ts=False "
                              "for a book without one)", l);
            else snprintf(msg, sizeof msg, "order book roles not found: no time column (a timestamp, an integer column "
                          "that rises, or a float column that never falls); state ts= (or ts=False for a book without one)");
        } else memset(mono, 0, t->n); /* decided: the other candidates may be prices or quantities */
    }
    S->column[AURA_ROLE_TIME] = ts;
    int rc = AURA_OK;
    uint8_t *numc = (uint8_t *)calloc(t->n, 1), *keys = (uint8_t *)calloc(t->n, 1), *parent = (uint8_t *)calloc(t->n, 1);
    uint8_t *is_ask = (uint8_t *)malloc((size_t)(n ? n : 1)), *clear = NULL, *unknown = NULL;
    uint8_t *cut = (uint8_t *)malloc((size_t)(n ? n : 1)), *scratch = (uint8_t *)malloc((size_t)(n ? n : 1));
    int64_t *starts = (int64_t *)malloc(sizeof(int64_t) * (size_t)(n + 1)), *gc[2] = {NULL, NULL};
    BookCol *bc = (BookCol *)calloc(t->n + 1, sizeof(BookCol));
    AuraDerived *d = (AuraDerived *)calloc(1, sizeof(AuraDerived));
    uint8_t *mo = NULL, *is_ask_l = is_ask; /* messages without levels (NULL: none); the level rows' is_ask */
    int64_t *lvl = NULL, nl = n;              /* the level rows (NULL: every row), their number */
    if (!numc || !keys || !parent || !is_ask || !cut || !scratch || !starts || !bc || !d) { rc = terr(AURA_ERR_NOMEM, "out of memory"); goto done; }
#define BOOK_FAIL(...) do { rc = terr(AURA_ERR_TYPE, __VA_ARGS__); goto done; } while (0)
    if (ts < 0 && !(t->flags & AURA_W_NO_TIME)) { rc = terr(AURA_ERR_ARGS, "%s", msg); snprintf(S->message, sizeof S->message, "%s", msg); goto done; }
    /* number columns that can be prices or quantities (unstated) */
    for (uint32_t c = 0; (side < 0 || px < 0 || qt < 0) && c < t->n; c++)
        if (!t->role[c] && (int32_t)c != ts && !(mono && mono[c]) && is_num_type(t->types[c].type) &&
            st_book_number_(t, c, guess_rows(t, n), 0, why, sizeof why)) /* on the sample; the chosen ones on all rows */
            numc[c] = 1;
    why[0] = 0;
    int dir = 0; /* the side by the prices of the found assignment (+1: class 0 is bids), 0 when stated or by names */
    S->evidence[AURA_ROLE_SIDE] = side >= 0 || t->side_values ? AURA_EVIDENCE_STATED : 0;
    S->evidence[AURA_ROLE_PRICE] = px >= 0 ? AURA_EVIDENCE_STATED : 0;
    S->evidence[AURA_ROLE_QTY] = qt >= 0 ? AURA_EVIDENCE_STATED : 0;
    if ((side < 0 || px < 0 || qt < 0) && !guess_book(t, n, ts, numc, &side, &px, &qt, &dir, S, msg, sizeof msg)) {
        rc = terr(AURA_ERR_ARGS, "%s", msg);
        snprintf(S->message, sizeof S->message, "%s", msg);
        goto done;
    }
    S->column[AURA_ROLE_SIDE] = side; S->column[AURA_ROLE_PRICE] = px; S->column[AURA_ROLE_QTY] = qt;
    if (side < 0) BOOK_FAIL("could not find the side column of the book (two values, bid and ask, whose prices lie "
                            "below and above); pass side=...");
    if (px < 0) BOOK_FAIL("could not find the price column of the book; pass price=...");
    /* messages without levels: rows whose price is null (their side and quantity are null too); the side, the price
       and the quantity hold the level rows from here on */
    if ((rc = book_empty_rows(t, side, px, qt, n, &mo, &lvl, &nl)) != AURA_OK) goto done;
    if (mo) {
        if ((rc = st_gather(t, (uint32_t)side, lvl, nl)) != AURA_OK || (rc = st_gather(t, (uint32_t)px, lvl, nl)) != AURA_OK ||
            (rc = st_gather(t, (uint32_t)qt, lvl, nl)) != AURA_OK) { rc = terr(rc, "out of memory"); goto done; }
        if (t->bmemo) t->bmemo[side] = t->bmemo[px] = t->bmemo[qt] = 0; /* judged again on the level rows */
        if (!(is_ask_l = (uint8_t *)malloc((size_t)(nl ? nl : 1)))) { rc = terr(AURA_ERR_NOMEM, "out of memory"); goto done; }
    }
    if (!side_type_ok_n(t->types[side].type, nl))
        BOOK_FAIL("side column '%s' has unsupported type %s", t->names[side], LT_NAMES[t->types[side].type]);
    if (st_has_null(t, (uint32_t)side, nl)) BOOK_FAIL("side column '%s' contains nulls", t->names[side]);
    if (!st_book_number(t, (uint32_t)px, nl, 0, why, sizeof why)) BOOK_FAIL("%s", why);
    {
        int ok = side_mapping(t, (uint32_t)side, px, nl, is_ask_l, d, why, sizeof why);
        if (ok < 0 && ok != -1) { rc = terr(ok == -3 ? AURA_ERR_ARGS : AURA_ERR_TYPE, "%s", why); goto done; }
        if (ok == -1) { rc = terr(AURA_ERR_NOMEM, "out of memory"); goto done; }
        if (ok == 0) BOOK_FAIL("%s", why);
    }
    if (dir && !t->role[side] && !t->side_values) {
        /* a side found by the prices: its values' words (or the convention) must name the same bid side */
        SideVals v;
        side_classes(t, (uint32_t)side, nl, NULL, &v);
        const int class0_bid = !is_ask_l[v.first[0]];
        if (class0_bid != (dir > 0))
            BOOK_FAIL("side column '%s': its values and its prices disagree on which is the bid", t->names[side]);
    }
    if (mo) for (int64_t r = 0, k = 0; r < n; r++) is_ask[r] = mo[r] ? 0 : is_ask_l[k++];
    /* messages: the time, the snapshot flag, the gap flag and the stated message columns are keys */
    if (ts >= 0) keys[ts] = 1;
    int32_t gap = -1;
    for (uint32_t c = 0; c < t->n; c++) {
        if (t->role[c] == AURA_ROLE_MESSAGE || t->role[c] == AURA_ROLE_SNAPSHOT || t->role[c] == AURA_ROLE_GAP) keys[c] = 1;
        if (t->role[c] == AURA_ROLE_GAP) gap = (int32_t)c;
    }
    if (gap >= 0 && t->types[gap].type != AURA_T_BOOL)
        BOOK_FAIL("gap column '%s' must be boolean, is %s", t->names[gap], LT_NAMES[t->types[gap].type]);
    int64_t m = book_cut(t, n, keys, is_ask, mo, cut, starts);
    if (!st_book_number(t, (uint32_t)qt, nl, 1, why, sizeof why)) BOOK_FAIL("%s", why);
    if (ts >= 0 && st_has_null(t, (uint32_t)ts, n))
        BOOK_FAIL("time column '%s' must be a non-null number or timestamp", t->names[ts]);
    if (ts >= 0 && (t->types[ts].type == AURA_T_DECIMAL || t->types[ts].type == AURA_T_DURATION ||
                    t->types[ts].type == AURA_T_TIME32 || t->types[ts].type == AURA_T_TIME64))
        BOOK_FAIL("time column '%s' must be a non-null number or timestamp, is %s", t->names[ts], LT_NAMES[t->types[ts].type]);
    if (snap >= 0 && t->types[snap].type != AURA_T_BOOL)
        BOOK_FAIL("snapshot column '%s' must be boolean, is %s", t->names[snap], LT_NAMES[t->types[snap].type]);
    if (snap < 0 && !t->none_snapshot) {
        /* the snapshot flag: of the bool columns (but the side), the one true on some row whose true messages hold
           more rows on average than its false ones (a snapshot lists whole sides); else a snapshot word decides
           among them; else not decided (a flag never true included) */
        uint8_t *cand = (uint8_t *)calloc(t->n, 1), *pass = (uint8_t *)calloc(t->n, 1);
        if (!cand || !pass) { free(cand); free(pass); rc = terr(AURA_ERR_NOMEM, "out of memory"); goto done; }
        int32_t pick = -1, cnt = 0;
        for (uint32_t c = 0; c < t->n; c++) {
            if (t->role[c] || (int32_t)c == side || t->types[c].type != AURA_T_BOOL) continue;
            /* the messages with this column as one more message column (a snapshot flag is one: a snapshot and an
               update at one time are two messages) */
            memcpy(scratch, cut, (size_t)n);
            st_changes(t, c, n, scratch);
            int64_t rt = 0, mt = 0, rf = 0, mf = 0, r0 = 0;
            for (int64_t r = 1; r <= n; r++) {
                if (r < n && !scratch[r]) continue;
                int on = !(t->st[c].nulls && t->st[c].nulls[r0]) && t->st[c].data[r0];
                if (on) { mt++; rt += r - r0; } else { mf++; rf += r - r0; }
                r0 = r;
            }
            cand[c] = 1; /* any flag could be the snapshot flag; one never true cannot be told from one that is not */
            if (!mt) continue;
            if (mf && rt * mf <= rf * mt) continue;
            pass[c] = 1;
            cnt++; pick = (int32_t)c;
        }
        int ncand = 0;
        for (uint32_t c = 0; c < t->n; c++) ncand += cand[c];
        if (cnt == 1) { snap = pick; S->evidence[AURA_ROLE_SNAPSHOT] = AURA_EVIDENCE_VALUES; }
        else if (ncand) {
            snap = by_name(t, cnt ? pass : cand, W_SNAPSHOT);
            if (snap >= 0) S->evidence[AURA_ROLE_SNAPSHOT] = AURA_EVIDENCE_NAME;
        } else S->evidence[AURA_ROLE_SNAPSHOT] = AURA_EVIDENCE_VALUES; /* no candidate: none, by the values */
        if (ncand && snap < 0) {
            /* a flag that could be the snapshot flag and nothing decides it */
            for (uint32_t c = 0; c < t->n; c++) if (cnt ? pass[c] : cand[c]) cand_add(S->candidates[AURA_ROLE_SNAPSHOT], &S->ncandidates[AURA_ROLE_SNAPSHOT], (int32_t)c);
            char l[200];
            const uint32_t k = S->ncandidates[AURA_ROLE_SNAPSHOT];
            name_list(t, S->candidates[AURA_ROLE_SNAPSHOT], (int)(k < AURA_SUGGEST_CANDIDATES ? k : AURA_SUGGEST_CANDIDATES), l, sizeof l);
            snprintf(msg, sizeof msg, "order book roles are ambiguous: the snapshot flag could be %s%s; state snapshot= "
                     "(or snapshot=False for none)", l, cnt ? "" : " (true on messages no larger than the others)");
            free(cand);
            free(pass);
            rc = terr(AURA_ERR_ARGS, "%s", msg);
            snprintf(S->message, sizeof S->message, "%s", msg);
            goto done;
        }
        free(cand);
        free(pass);
        if (snap >= 0) { keys[snap] = 1; m = book_cut(t, n, keys, is_ask, mo, cut, starts); }
    } else S->evidence[AURA_ROLE_SNAPSHOT] = AURA_EVIDENCE_STATED;
    S->column[AURA_ROLE_SNAPSHOT] = snap;
    /* a book of events, not of levels: without a snapshot flag, a level leaves the book only by a quantity of 0 */
    if (snap < 0 && !st_any_zero(t, (uint32_t)qt, nl)) {
        snprintf(w->book_note, sizeof w->book_note, "no row removes a level (no quantity is 0)");
        if (t->suggest) snprintf(S->message, sizeof S->message, "%s", w->book_note);
    }
    if (t->suggest) goto done; /* aura_book_suggest: the roles only (and the note above) */
    /* the found bit of each role nobody stated (an information bit, 3.3) */
    const uint8_t F_TS = S->evidence[AURA_ROLE_TIME] == AURA_EVIDENCE_STATED ? 0 : AURA_ROLE_FOUND,
                  F_SNAP = S->evidence[AURA_ROLE_SNAPSHOT] == AURA_EVIDENCE_STATED ? 0 : AURA_ROLE_FOUND,
                  F_PX = S->evidence[AURA_ROLE_PRICE] == AURA_EVIDENCE_STATED ? 0 : AURA_ROLE_FOUND,
                  F_QT = S->evidence[AURA_ROLE_QTY] == AURA_EVIDENCE_STATED ? 0 : AURA_ROLE_FOUND;
    if (S->evidence[AURA_ROLE_SIDE] != AURA_EVIDENCE_STATED) d->role |= AURA_ROLE_FOUND;
    /* message columns: the keys, then every other column constant within every message (not the side, price,
       quantity or a stated level field) */
    for (uint32_t c = 0; c < t->n; c++) parent[c] = keys[c];
    for (uint32_t c = 0; c < t->n; c++)
        if (!parent[c] && (int32_t)c != side && (int32_t)c != px && (int32_t)c != qt && t->role[c] != AURA_ROLE_LEVEL &&
            n > 1 && book_constant(t, c, cut, n, scratch))
            parent[c] = 2;
    /* the other level columns: nothing on a message without levels; their level rows from here on */
    for (uint32_t c = 0; mo && c < t->n && rc == AURA_OK; c++) {
        if (parent[c] || (int32_t)c == side || (int32_t)c == px || (int32_t)c == qt) continue;
        if (!book_empty_level_ok(t, c, mo, n, why, sizeof why)) BOOK_FAIL("%s", why);
        if ((rc = st_gather(t, c, lvl, nl)) != AURA_OK) { rc = terr(rc, "out of memory"); goto done; }
    }
    /* level counts per message and side */
    gc[0] = (int64_t *)malloc(sizeof(int64_t) * (size_t)(m ? m : 1));
    gc[1] = (int64_t *)malloc(sizeof(int64_t) * (size_t)(m ? m : 1));
    if (!gc[0] || !gc[1]) { rc = terr(AURA_ERR_NOMEM, "out of memory"); goto done; }
    for (int64_t k = 0; k < m; k++) {
        int64_t a = 0, rows = 0;
        for (int64_t r = starts[k]; r < starts[k + 1]; r++) if (!mo || !mo[r]) { a += is_ask[r]; rows++; }
        gc[1][k] = a;
        gc[0][k] = rows - a;
    }
    /* message columns hold one row per message */
    for (uint32_t c = 0; c < t->n && rc == AURA_OK; c++) if (parent[c]) rc = st_gather(t, c, starts, m);
    if (rc != AURA_OK) { rc = terr(rc, "out of memory"); goto done; }
    if (snap >= 0 || gap >= 0) {
        /* which messages clear the book: the first of each run of snapshot messages with the same time (a null flag
           is not a snapshot), and every message after a gap (7.10); from a gap to the next snapshot the book is
           unknown */
        if (!(clear = (uint8_t *)calloc((size_t)(m ? m : 1), 1))) { rc = terr(AURA_ERR_NOMEM, "out of memory"); goto done; }
        if (gap >= 0 && !(unknown = (uint8_t *)calloc((size_t)(m ? m : 1), 1))) { rc = terr(AURA_ERR_NOMEM, "out of memory"); goto done; }
        const TStage *s = snap >= 0 ? &t->st[snap] : NULL, *gs = gap >= 0 ? &t->st[gap] : NULL;
        uint8_t state = 0;
        for (int64_t k = 0; k < m; k++) {
            const int on = s && !(s->nulls && s->nulls[k]) && s->data[k];
            const int prev = s && k > 0 && !(s->nulls && s->nulls[k - 1]) && s->data[k - 1];
            const int g = gs && !(gs->nulls && gs->nulls[k]) && gs->data[k];
            clear[k] = (uint8_t)((on && !(prev && (ts < 0 || st_same(t, (uint32_t)ts, k - 1, k)))) || g);
            if (on) state = 0;
            else if (g) state = 1;
            if (unknown) unknown[k] = state;
        }
    }
    /* plans: message columns on their message rows, level columns on all rows */
    for (uint32_t c = 0; c < t->n && rc == AURA_OK; c++) {
        if ((int32_t)c == side) continue;
        if ((int32_t)c == px || (int32_t)c == qt) { /* plan_book_number below; plan_column's float search is not needed */
            TPlan *pp = &t->plan[c];
            memset(pp, 0, sizeof *pp);
            pp->kind = AURA_KIND_INT64;
            pp->flags = (t->types[c].type == AURA_T_UINT8 || t->types[c].type == AURA_T_UINT16 ||
                         t->types[c].type == AURA_T_UINT32) ? AURA_COL_UNSIGNED : 0;
            if (t->types[c].type == AURA_T_DECIMAL) pp->scale = t->types[c].dec_scale;
            continue;
        }
        rc = plan_column(t, c, parent[c] ? m : nl, 0, (int32_t)c == ts);
        if (!parent[c]) plan_level(t, c);
    }
    if (rc != AURA_OK) goto done;
    if ((rc = plan_book_number(t, (uint32_t)px, nl)) != AURA_OK || (rc = plan_book_number(t, (uint32_t)qt, nl)) != AURA_OK) goto done;
    if (ts >= 0) t->plan[ts].flags &= (uint8_t)~AURA_COL_EXCEPTIONS;
    for (uint32_t c = 0; t->book_plan && c < t->n && rc == AURA_OK; c++) /* a saved plan's coding (5.5) */
        if ((int32_t)c != side)
            rc = book_plan_scale(t, c, parent[c] ? m : nl, (int32_t)c == ts || (int32_t)c == px || (int32_t)c == qt, 0);
    if (rc != AURA_OK) goto done;
    {
        const uint8_t found[4] = {F_TS, F_SNAP, F_PX, F_QT};
        if ((rc = book_flat_schema(w, ts, snap, side, px, qt, parent, found, bc, &d, NULL)) != AURA_OK) goto done;
        book_set_extras(w, bc, clear, unknown);
        if (mo) w->schema.book_flags |= AURA_BOOK_EMPTY_ROWS; /* a message without levels is a row of the table */
    }
    t->book = 1;
    t->planned = 1;
    rc = book_feed(w, bc, m, gc, NULL, NULL, NULL, 0);
#undef BOOK_FAIL
done:
    free(mono); free(cut); free(scratch);
    if (is_ask_l != is_ask) free(is_ask_l);
    free(unknown);
    free(numc); free(keys); free(parent); free(is_ask); free(clear); free(starts); free(gc[0]); free(gc[1]); free(bc);
    free(d);
    free(mo); free(lvl);
    return rc;
}

/* ---- A book that streams (7.9) -------------------------------------------------------------------------------
   When every role is stated (the time or that there is none, the side, the price, the quantity, the snapshot flag or
   that there is none, and every other column as a message or a level column), nothing about the book is found from
   all of its rows. The writer then plans from its first guess_rows rows (the same rows however the batches split
   them; and, as for any streamed table, with rows to follow: nullable columns, floats with exceptions) and codes the
   messages as they complete. It holds those rows, then one message: the message of the last row it was given may go
   on in the next batch. A float price or quantity is planned at the scale of the first rows, or the one stated; a
   later value with more decimals is an error that says to state the scale. */
struct BookStream {
    int32_t  ts, side, px, qt, snap;
    uint8_t *parent;    /* per caller column: a message column (the time, the snapshot flag, the message columns) */
    BookCol *bc;        /* the stored columns' sources (book_feed) */
    int      fed;       /* a message was coded: last_on and last_ts are its snapshot flag and its time */
    uint8_t  last_on, fed_on;
    uint8_t  last_ts[8], fed_ts[8]; /* fed_*: those of the last message being coded */
    int      any_zero;  /* a quantity of 0 was seen */
    int32_t  gap;       /* the gap flag (7.10), or -1 */
    uint8_t  unk, fed_unk; /* the book is unknown after the messages coded (a gap without a snapshot since) */
};

static void book_stream_free(struct BookStream *bs) {
    if (!bs) return;
    free(bs->parent);
    free(bs->bc);
    free(bs);
}

/* Every role stated (or given by a flat book's saved plan): the book can be written as it streams */
static int book_stream_eligible(const TypedIn *t) {
    if (!(t->flags & AURA_W_BOOK) || t->wide) return 0;
    if (t->time_stated < 0 && !(t->flags & AURA_W_NO_TIME)) return 0;
    int side = 0, px = 0, qt = 0, snap = t->none_snapshot;
    for (uint32_t c = 0; c < t->n; c++) {
        switch (t->role[c]) {
        case AURA_ROLE_SIDE: side = 1; break;
        case AURA_ROLE_PRICE: px = 1; break;
        case AURA_ROLE_QTY: qt = 1; break;
        case AURA_ROLE_SNAPSHOT: snap = 1; break;
        case AURA_ROLE_MESSAGE: case AURA_ROLE_LEVEL: case AURA_ROLE_GAP: break;
        default:
            if ((int32_t)c != t->time_stated && !(t->book_plan && book_plan_column(t, c))) return 0;
            break;
        }
    }
    return side && px && qt && snap;
}

/* Rows idx[0 .. m) of staged column c as a new staging *o; the column's staging is kept (a book that streams stages
   text as offsets, never as ids) */
static int st_gather_copy(const TypedIn *t, uint32_t c, const int64_t *idx, int64_t m, TStage *o) {
    const TStage *s = &t->st[c];
    const AuraLogical *lg = &t->types[c];
    const size_t cnt = (size_t)(m ? m : 1);
    memset(o, 0, sizeof *o);
    if (s->ids) return AURA_ERR_ARGS;
    if (s->nulls) {
        if (!(o->nulls = (uint8_t *)malloc(cnt))) return AURA_ERR_NOMEM;
        o->ncap = m;
        for (int64_t k = 0; k < m; k++) o->nulls[k] = s->nulls[idx[k]];
    }
    if (lg->type == AURA_T_NULL) return AURA_OK;
    if (s->offs) {
        int64_t tot = 0;
        for (int64_t k = 0; k < m; k++) tot += s->offs[idx[k] + 1] - s->offs[idx[k]];
        o->offs = (int64_t *)malloc(sizeof(int64_t) * (cnt + 1));
        o->data = (uint8_t *)malloc((size_t)(tot ? tot : 1));
        if (!o->offs || !o->data) { tstage_free(o); return AURA_ERR_NOMEM; }
        o->ocap = m + 1;
        o->cap = tot;
        o->offs[0] = 0;
        for (int64_t k = 0; k < m; k++) {
            const int64_t l = s->offs[idx[k] + 1] - s->offs[idx[k]];
            if (l) memcpy(o->data + o->nbytes, s->data + s->offs[idx[k]], (size_t)l);
            o->nbytes += l;
            o->offs[k + 1] = o->nbytes;
        }
        return AURA_OK;
    }
    const uint32_t w = lt_width(lg);
    if (!(o->data = (uint8_t *)malloc(cnt * w))) { tstage_free(o); return AURA_ERR_NOMEM; }
    o->cap = m * (int64_t)w;
    for (int64_t k = 0; k < m; k++) memcpy(o->data + (size_t)k * w, s->data + (size_t)idx[k] * w, w);
    return AURA_OK;
}

/* Drop the first k staged rows (a book that streams: the rows of the messages it coded) */
static void tstage_drop_front(TypedIn *t, int64_t k) {
    const int64_t rest = t->st_rows - k;
    if (k <= 0) return;
    for (uint32_t c = 0; c < t->n; c++) {
        TStage *s = &t->st[c];
        const AuraLogical *lg = &t->types[c];
        if (s->nulls && rest > 0) memmove(s->nulls, s->nulls + k, (size_t)rest);
        if (lg->type == AURA_T_NULL) continue;
        if (s->offs) {
            const int64_t base = s->offs[k];
            if (s->nbytes > base) memmove(s->data, s->data + base, (size_t)(s->nbytes - base));
            s->nbytes -= base;
            for (int64_t r = 0; r <= rest; r++) s->offs[r] = s->offs[r + k] - base;
        } else if (s->data) {
            const uint32_t w = lt_width(lg);
            if (rest > 0) memmove(s->data, s->data + (size_t)k * w, (size_t)rest * w);
        }
    }
    t->st_rows = rest;
}

/* is_ask of rows [0, n) of side column c from the side's bid and ask values (d); 0 with the reason when a row holds a
   null or another value */
static int side_rows(const TypedIn *t, uint32_t c, int64_t n, const AuraDerived *d, uint8_t *is_ask, char *why,
                     size_t wcap) {
    const TStage *s = &t->st[c];
    for (int64_t r = 0; r < n; r++) {
        uint8_t v[AURA_MAX_NAME], l = 0;
        const int a = !(s->nulls && s->nulls[r]) && side_value_of(t, c, r, v, &l);
        if (a && l == d->value_len[0] && !memcmp(v, d->value[0], l)) is_ask[r] = 0;
        else if (a && l == d->value_len[1] && !memcmp(v, d->value[1], l)) is_ask[r] = 1;
        else {
            if (s->nulls && s->nulls[r]) snprintf(why, wcap, "side column '%s' contains nulls", t->names[c]);
            else snprintf(why, wcap, "side column '%s' has a value other than the bid and ask values its first rows "
                          "gave (state side_values=(bid_value, ask_value))", t->names[c]);
            return 0;
        }
    }
    return 1;
}

/* A float price or quantity of a book that streams: every value of rows [0, n) is exact at the scale it was planned
   at (its first rows', or the one stated) */
static int book_stream_exact(const TypedIn *t, uint32_t c, int64_t n, char *why, size_t wcap) {
    const uint8_t ty = t->types[c].type, sc = t->plan[c].scale;
    if (ty != AURA_T_FLOAT64 && ty != AURA_T_FLOAT32) return 1;
    const uint8_t *d = t->st[c].data;
    const int64_t bad = ty == AURA_T_FLOAT64 ? aura_f64_first_inexact((const double *)(const void *)d, NULL, n, sc)
                                             : aura_f32_first_inexact((const float *)(const void *)d, NULL, n, sc);
    if (bad < 0) return 1;
    double x;
    if (ty == AURA_T_FLOAT64) memcpy(&x, d + 8 * (size_t)bad, 8);
    else { float f; memcpy(&f, d + 4 * (size_t)bad, 4); x = f; }
    if (t->book_plan)
        snprintf(why, wcap, "'%s': %.17g is not exact at %u decimals, the scale of the saved plan; a book stores its "
                 "price and quantity exactly", t->names[c], x, sc);
    else
        snprintf(why, wcap, "'%s': %.17g is not exact at %u decimals, the scale planned on the book's first rows; a book "
                 "written as its rows arrive plans its price and quantity scales on its first rows, so state the scale of "
                 "'%s' (the decimals of its finest value)", t->names[c], x, sc, t->names[c]);
    return 0;
}

/* The staged columns marked in which[] (the side, the price, the quantity and the level columns) swapped for their
   level rows lvl[0 .. nl) (lvl NULL: nothing to do), the full stagings kept in kept[] until book_rows_back */
static int book_rows_levels(TypedIn *t, const uint8_t *which, const int64_t *lvl, int64_t nl, TStage *kept,
                            uint8_t *swapped) {
    for (uint32_t c = 0; lvl && c < t->n; c++) {
        if (!which[c] || swapped[c]) continue;
        TStage g;
        if (st_gather_copy(t, c, lvl, nl, &g) != AURA_OK) return terr(AURA_ERR_NOMEM, "out of memory");
        kept[c] = t->st[c];
        t->st[c] = g;
        swapped[c] = 1;
    }
    return AURA_OK;
}

static void book_rows_back(TypedIn *t, TStage *kept, uint8_t *swapped) {
    for (uint32_t c = 0; c < t->n; c++)
        if (swapped[c]) { tstage_free(&t->st[c]); t->st[c] = kept[c]; swapped[c] = 0; }
}

/* Plan the book from its held rows (more: rows follow them) and build its schema */
static int book_stream_plan(AuraWriter *w, int more) {
    TypedIn *t = w->typed;
    const int64_t n = t->st_rows;
    char why[512] = "";
    int rc = AURA_OK;
    struct BookStream *bs = (struct BookStream *)calloc(1, sizeof *bs);
    if (!bs) return terr(AURA_ERR_NOMEM, "out of memory");
    t->bs = bs;
    bs->ts = (t->flags & AURA_W_NO_TIME) ? -1 : t->time_stated;
    bs->side = bs->px = bs->qt = bs->snap = -1;
    for (uint32_t c = 0; c < t->n; c++) {
        switch (t->role[c]) {
        case AURA_ROLE_SIDE: bs->side = (int32_t)c; break;
        case AURA_ROLE_PRICE: bs->px = (int32_t)c; break;
        case AURA_ROLE_QTY: bs->qt = (int32_t)c; break;
        case AURA_ROLE_SNAPSHOT: bs->snap = (int32_t)c; break;
        default: break;
        }
    }
    const int32_t ts = bs->ts, side = bs->side, px = bs->px, qt = bs->qt, snap = bs->snap;
    bs->parent = (uint8_t *)calloc(t->n, 1);
    bs->bc = (BookCol *)calloc(t->n + 1, sizeof(BookCol));
    uint8_t *is_ask = (uint8_t *)malloc((size_t)(n ? n : 1)), *cut = (uint8_t *)malloc((size_t)(n ? n : 1));
    int64_t *starts = (int64_t *)malloc(sizeof(int64_t) * (size_t)(n + 1)), *lvl = NULL, nl = n;
    AuraDerived *d = (AuraDerived *)calloc(1, sizeof(AuraDerived));
    TStage *kept = (TStage *)calloc(t->n, sizeof(TStage));
    uint8_t *swapped = (uint8_t *)calloc(t->n, 1), *child = (uint8_t *)calloc(t->n, 1), *mo = NULL, *is_ask_l = is_ask;
    if (!bs->parent || !bs->bc || !is_ask || !cut || !starts || !d || !kept || !swapped || !child) {
        rc = terr(AURA_ERR_NOMEM, "out of memory");
        goto done;
    }
#define BS_FAIL(...) do { rc = terr(AURA_ERR_TYPE, __VA_ARGS__); goto done; } while (0)
    /* message columns: the time, the snapshot flag, the gap flag and the message columns (or axis 0 of a saved plan) */
    if (ts >= 0) bs->parent[ts] = 1;
    bs->gap = -1;
    for (uint32_t c = 0; c < t->n; c++) {
        if (t->role[c] == AURA_ROLE_MESSAGE || t->role[c] == AURA_ROLE_SNAPSHOT || t->role[c] == AURA_ROLE_GAP) bs->parent[c] = 1;
        if (t->book_plan) {
            const AuraColumn *pc = book_plan_column(t, c);
            if (pc && pc->axis == 0) bs->parent[c] = 1;
        }
        if (t->role[c] == AURA_ROLE_GAP) bs->gap = (int32_t)c;
    }
    for (uint32_t c = 0; c < t->n; c++) child[c] = !bs->parent[c];
    if (bs->gap >= 0 && t->types[bs->gap].type != AURA_T_BOOL)
        BS_FAIL("gap column '%s' must be boolean, is %s", t->names[bs->gap], LT_NAMES[t->types[bs->gap].type]);
    /* messages without levels (null price); the level columns hold nothing there */
    if ((rc = book_empty_rows(t, side, px, qt, n, &mo, &lvl, &nl)) != AURA_OK) goto done;
    for (uint32_t c = 0; mo && c < t->n; c++)
        if (child[c] && (int32_t)c != side && (int32_t)c != px && (int32_t)c != qt && !book_empty_level_ok(t, c, mo, n, why, sizeof why))
            BS_FAIL("%s", why);
    if ((rc = book_rows_levels(t, child, lvl, nl, kept, swapped)) != AURA_OK) goto done;
    if (mo && !(is_ask_l = (uint8_t *)malloc((size_t)(nl ? nl : 1)))) { rc = terr(AURA_ERR_NOMEM, "out of memory"); goto done; }
    if (!side_type_ok_n(t->types[side].type, nl))
        BS_FAIL("side column '%s' has unsupported type %s", t->names[side], LT_NAMES[t->types[side].type]);
    if (st_has_null(t, (uint32_t)side, nl)) BS_FAIL("side column '%s' contains nulls", t->names[side]);
    if (!st_book_number_(t, (uint32_t)px, nl, 0, why, sizeof why)) BS_FAIL("%s", why);
    if (!st_book_number_(t, (uint32_t)qt, nl, 1, why, sizeof why)) BS_FAIL("%s", why);
    if (ts >= 0 && st_has_null(t, (uint32_t)ts, n))
        BS_FAIL("time column '%s' must be a non-null number or timestamp", t->names[ts]);
    if (ts >= 0 && (t->types[ts].type == AURA_T_DECIMAL || t->types[ts].type == AURA_T_DURATION ||
                    t->types[ts].type == AURA_T_TIME32 || t->types[ts].type == AURA_T_TIME64))
        BS_FAIL("time column '%s' must be a non-null number or timestamp, is %s", t->names[ts], LT_NAMES[t->types[ts].type]);
    if (snap >= 0 && t->types[snap].type != AURA_T_BOOL)
        BS_FAIL("snapshot column '%s' must be boolean, is %s", t->names[snap], LT_NAMES[t->types[snap].type]);
    {
        const int ok = side_mapping(t, (uint32_t)side, px, nl, is_ask_l, d, why, sizeof why);
        if (ok == -1) { rc = terr(AURA_ERR_NOMEM, "out of memory"); goto done; }
        if (ok < 0) { rc = terr(ok == -3 ? AURA_ERR_ARGS : AURA_ERR_TYPE, "%s", why); goto done; }
        if (ok == 0) BS_FAIL("%s", why);
    }
    if (mo) for (int64_t r = 0, k = 0; r < n; r++) is_ask[r] = mo[r] ? 0 : is_ask_l[k++];
    const int64_t m = book_cut(t, n, bs->parent, is_ask, mo, cut, starts);
    /* plans: message columns on their message rows, level columns on the level rows */
    for (uint32_t c = 0; c < t->n && rc == AURA_OK; c++) {
        if ((int32_t)c == side) continue;
        if ((int32_t)c == px || (int32_t)c == qt) { /* plan_book_number below */
            TPlan *pp = &t->plan[c];
            memset(pp, 0, sizeof *pp);
            pp->kind = AURA_KIND_INT64;
            pp->flags = (t->types[c].type == AURA_T_UINT8 || t->types[c].type == AURA_T_UINT16 ||
                         t->types[c].type == AURA_T_UINT32) ? AURA_COL_UNSIGNED : 0;
            if (t->types[c].type == AURA_T_DECIMAL) pp->scale = t->types[c].dec_scale;
            continue;
        }
        if (bs->parent[c]) {
            TStage g, keep = t->st[c];
            if ((rc = st_gather_copy(t, c, starts, m, &g)) != AURA_OK) { rc = terr(rc, "out of memory"); break; }
            t->st[c] = g;
            rc = plan_column(t, c, m, more, (int32_t)c == ts);
            if (rc == AURA_OK && t->book_plan) rc = book_plan_scale(t, c, m, (int32_t)c == ts, more);
            t->st[c] = keep;
            tstage_free(&g);
        } else {
            rc = plan_column(t, c, nl, more, 0);
            plan_level(t, c);
            if (rc == AURA_OK && t->book_plan) {
                rc = book_plan_scale(t, c, nl, 0, more);
                if (rc == AURA_OK) plan_level(t, c);
            }
        }
    }
    if (rc != AURA_OK) goto done;
    if ((rc = plan_book_number(t, (uint32_t)px, nl)) != AURA_OK || (rc = plan_book_number(t, (uint32_t)qt, nl)) != AURA_OK) goto done;
    if (t->book_plan) {
        if ((rc = book_plan_scale(t, (uint32_t)px, nl, 1, more)) != AURA_OK ||
            (rc = book_plan_scale(t, (uint32_t)qt, nl, 1, more)) != AURA_OK) goto done;
    }
    if (ts >= 0) t->plan[ts].flags &= (uint8_t)~(AURA_COL_EXCEPTIONS | AURA_COL_NULLABLE); /* never null (checked) */
    {
        static const uint8_t stated[4] = {0, 0, 0, 0};
        if ((rc = book_flat_schema(w, ts, snap, side, px, qt, bs->parent, stated, bs->bc, &d, NULL)) != AURA_OK) goto done;
    }
    t->book = 1;
    t->planned = 1;
#undef BS_FAIL
done:
    if (swapped) book_rows_back(t, kept, swapped);
    if (is_ask_l != is_ask) free(is_ask_l);
    free(is_ask); free(cut); free(starts); free(d); free(kept); free(swapped); free(child); free(mo); free(lvl);
    return rc;
}

/* Fast streaming validation for a float price/qty column whose planned scale is already fixed: checks nulls and -0.0,
   then verifies exactness at the planned scale directly without scanning scales 0..18 via aura_f64/f32_decimal_scale.
   Preserves exact multi-error precedence with st_book_number_ -> book_stream_exact on every failure combination. */
static int book_stream_check_num(TypedIn *t, uint32_t c, int64_t nl, int qty, int *inexact, char *why, size_t wcap) {
    const uint8_t ty = t->types[c].type;
    *inexact = 0;
    if (ty != AURA_T_FLOAT64 && ty != AURA_T_FLOAT32) return st_book_number_(t, c, nl, qty, why, wcap);
    if (st_has_null(t, c, nl)) return st_book_number_(t, c, nl, qty, why, wcap);
    const uint8_t *d = t->st[c].data;
    if (ty == AURA_T_FLOAT64) {
        uint64_t neg0 = 0;
        for (int64_t r = 0; r < nl; r++) {
            uint64_t u;
            memcpy(&u, d + 8 * (size_t)r, 8);
            neg0 |= (uint64_t)(u == 0x8000000000000000ULL);
        }
        if (neg0) return st_book_number_(t, c, nl, qty, why, wcap);
    } else {
        uint32_t neg0 = 0;
        for (int64_t r = 0; r < nl; r++) {
            uint32_t u;
            memcpy(&u, d + 4 * (size_t)r, 4);
            neg0 |= (uint32_t)(u == 0x80000000U);
        }
        if (neg0) return st_book_number_(t, c, nl, qty, why, wcap);
    }
    if (nl > 0) {
        const uint8_t sc = t->plan[c].scale;
        const int64_t bad = ty == AURA_T_FLOAT64 ? aura_f64_first_inexact((const double *)(const void *)d, NULL, nl, sc)
                                                 : aura_f32_first_inexact((const float *)(const void *)d, NULL, nl, sc);
        if (bad >= 0) {
            *inexact = 1;
            if (!st_book_number_(t, c, nl, 0, why, wcap)) return 0;
        }
    }
    if (qty && !st_nonneg(t, c, nl, why, wcap)) return 0;
    return 1;
}

/* Code the complete messages among the staged rows (all of them when final) and drop their rows */
static int book_stream_flush(AuraWriter *w, int final) {
    TypedIn *t = w->typed;
    struct BookStream *bs = t->bs;
    const int64_t n = t->st_rows;
    if (n == 0) return AURA_OK;
    char why[512] = "";
    int rc = AURA_OK;
    const int32_t ts = bs->ts, side = bs->side, px = bs->px, qt = bs->qt, snap = bs->snap;
    uint8_t *is_ask = (uint8_t *)malloc((size_t)n), *cut = (uint8_t *)malloc((size_t)n), *clear = NULL, *unknown = NULL;
    int64_t *starts = (int64_t *)malloc(sizeof(int64_t) * (size_t)(n + 1)), *gc[2] = {NULL, NULL}, *lvl = NULL, nl = n;
    TStage *kept = (TStage *)calloc(t->n, sizeof(TStage));
    uint8_t *swapped = (uint8_t *)calloc(t->n, 1), *child = (uint8_t *)calloc(t->n, 1), *mo = NULL, *is_ask_l = is_ask;
    if (!is_ask || !cut || !starts || !kept || !swapped || !child) { rc = terr(AURA_ERR_NOMEM, "out of memory"); goto done; }
#define BS_FAIL(...) do { rc = terr(AURA_ERR_TYPE, __VA_ARGS__); goto done; } while (0)
    for (uint32_t c = 0; c < t->n; c++) child[c] = !bs->parent[c];
    /* the rows of every batch are checked as the book's first rows were */
    if ((rc = book_empty_rows(t, side, px, qt, n, &mo, &lvl, &nl)) != AURA_OK) goto done;
    for (uint32_t c = 0; mo && c < t->n; c++)
        if (child[c] && (int32_t)c != side && (int32_t)c != px && (int32_t)c != qt && !book_empty_level_ok(t, c, mo, n, why, sizeof why))
            BS_FAIL("%s", why);
    if ((rc = book_rows_levels(t, child, lvl, nl, kept, swapped)) != AURA_OK) goto done;
    if (mo && !(is_ask_l = (uint8_t *)malloc((size_t)(nl ? nl : 1)))) { rc = terr(AURA_ERR_NOMEM, "out of memory"); goto done; }
    if (!side_rows(t, (uint32_t)side, nl, w->derived, is_ask_l, why, sizeof why)) BS_FAIL("%s", why);
    int px_inexact = 0, qt_inexact = 0;
    if (!book_stream_check_num(t, (uint32_t)px, nl, 0, &px_inexact, why, sizeof why)) BS_FAIL("%s", why);
    if (!book_stream_check_num(t, (uint32_t)qt, nl, 1, &qt_inexact, why, sizeof why)) BS_FAIL("%s", why);
    if ((px_inexact && !book_stream_exact(t, (uint32_t)px, nl, why, sizeof why)) ||
        (qt_inexact && !book_stream_exact(t, (uint32_t)qt, nl, why, sizeof why)))
        BS_FAIL("%s", why);
    if (!bs->any_zero) bs->any_zero = st_any_zero(t, (uint32_t)qt, nl);
    book_rows_back(t, kept, swapped);
    if (ts >= 0 && st_has_null(t, (uint32_t)ts, n))
        BS_FAIL("time column '%s' must be a non-null number or timestamp", t->names[ts]);
    if (mo) for (int64_t r = 0, k = 0; r < n; r++) is_ask[r] = mo[r] ? 0 : is_ask_l[k++];
    const int64_t m = book_cut(t, n, bs->parent, is_ask, mo, cut, starts);
    const int64_t done = final ? m : m - 1; /* the last message may go on in the next batch */
    if (done <= 0) {
        if (n > AURA_MAX_MSG_LEVELS)
            rc = terr(AURA_ERR_ARGS, "a message of the order book holds more than %lld level rows", (long long)AURA_MAX_MSG_LEVELS);
        goto done;
    }
    const int64_t nr = starts[done];
    int64_t nl_done = nl;
    if (lvl) { nl_done = 0; while (nl_done < nl && lvl[nl_done] < nr) nl_done++; }
    gc[0] = (int64_t *)malloc(sizeof(int64_t) * (size_t)done);
    gc[1] = (int64_t *)malloc(sizeof(int64_t) * (size_t)done);
    const int32_t gap = bs->gap;
    if (snap >= 0 || gap >= 0) clear = (uint8_t *)calloc((size_t)done, 1);
    if (gap >= 0) unknown = (uint8_t *)calloc((size_t)done, 1);
    if (!gc[0] || !gc[1] || ((snap >= 0 || gap >= 0) && !clear) || (gap >= 0 && !unknown)) {
        rc = terr(AURA_ERR_NOMEM, "out of memory");
        goto done;
    }
    int empty = 0;
    for (int64_t k = 0; k < done; k++) {
        int64_t a = 0, rows = 0;
        for (int64_t r = starts[k]; r < starts[k + 1]; r++) if (!mo || !mo[r]) { a += is_ask[r]; rows++; }
        gc[1][k] = a;
        gc[0][k] = rows - a;
        empty |= rows == 0;
    }
    const uint32_t tw = ts >= 0 ? lt_width(&t->types[ts]) : 0;
    bs->fed_unk = bs->unk;
    if (snap >= 0 || gap >= 0) {
        /* the first of each run of snapshot messages with the same time clears the book, across batches too, and so
           does every message after a gap; the book is unknown from a gap to the next snapshot (7.10) */
        const TStage *s = snap >= 0 ? &t->st[snap] : NULL, *gs = gap >= 0 ? &t->st[gap] : NULL;
        for (int64_t k = 0; k < done; k++) {
            const int64_t r = starts[k];
            const int on = s && !(s->nulls && s->nulls[r]) && s->data[r];
            const int g = gs && !(gs->nulls && gs->nulls[r]) && gs->data[r];
            int prev, same;
            if (k == 0) {
                prev = bs->fed && bs->last_on;
                same = ts < 0 || (bs->fed && !memcmp(bs->last_ts, t->st[ts].data + (size_t)r * tw, tw));
            } else {
                const int64_t q = starts[k - 1];
                prev = s && !(s->nulls && s->nulls[q]) && s->data[q];
                same = ts < 0 || st_same(t, (uint32_t)ts, q, r);
            }
            clear[k] = (uint8_t)((on && !(prev && same)) || g);
            if (on) bs->fed_unk = 0;
            else if (g) bs->fed_unk = 1;
            if (unknown) unknown[k] = bs->fed_unk;
        }
    }
    {
        const int64_t r = starts[done - 1];
        bs->fed_on = (uint8_t)(snap >= 0 && !(t->st[snap].nulls && t->st[snap].nulls[r]) && t->st[snap].data[r]);
        if (ts >= 0) memcpy(bs->fed_ts, t->st[ts].data + (size_t)r * tw, tw);
    }
    /* while the messages are coded: the message columns hold one row per message, the level columns their level rows */
    for (uint32_t c = 0; c < t->n; c++) {
        if (!bs->parent[c]) continue;
        TStage g;
        if ((rc = st_gather_copy(t, c, starts, done, &g)) != AURA_OK) { rc = terr(rc, "out of memory"); goto done; }
        kept[c] = t->st[c];
        t->st[c] = g;
        swapped[c] = 1;
    }
    if ((rc = book_rows_levels(t, child, lvl, nl_done, kept, swapped)) != AURA_OK) goto done;
    book_set_extras(w, bs->bc, clear, unknown);
    rc = book_feed(w, bs->bc, done, gc, NULL, NULL, NULL, 1);
    book_rows_back(t, kept, swapped);
    if (rc != AURA_OK) goto done;
    if (empty) w->schema.book_flags |= AURA_BOOK_EMPTY_ROWS; /* a message without levels is a row of the table */
    bs->last_on = bs->fed_on;
    if (ts >= 0) memcpy(bs->last_ts, bs->fed_ts, tw);
    bs->unk = bs->fed_unk;
    bs->fed = 1;
    tstage_drop_front(t, nr);
#undef BS_FAIL
done:
    if (swapped) book_rows_back(t, kept, swapped);
    if (is_ask_l != is_ask) free(is_ask_l);
    free(is_ask); free(cut); free(clear); free(unknown); free(starts); free(gc[0]); free(gc[1]); free(kept); free(swapped);
    free(child); free(mo); free(lvl);
    return rc;
}

/* A batch of a book that streams: held until the plan is made (a row beyond the first guess_rows arrives), then cut
   into messages, the complete ones coded */
static int book_stream_write(AuraWriter *w, const AuraArrayIn *cols, int64_t rows) {
    TypedIn *t = w->typed;
    const int64_t S = guess_rows(t, INT64_MAX);
    int64_t r = 0;
    int rc;
    while (r < rows) {
        if (!t->planned) {
            int64_t take = S - t->st_rows;
            if (take > rows - r) take = rows - r;
            if ((rc = tstage_append(t, cols, r, take)) != AURA_OK) return terr(rc, "out of memory");
            r += take;
            if (r == rows) return AURA_OK; /* the plan waits for a row beyond the held ones, or finish */
            if ((rc = book_stream_plan(w, 1)) != AURA_OK) return rc;
        }
        int64_t wave_cap = t->n ? ((INT64_C(32) << 20) / (int64_t)t->n) : (INT64_C(2) << 20);
        if (wave_cap < S) wave_cap = S;
        if (wave_cap > (INT64_C(4) << 20)) wave_cap = INT64_C(4) << 20;
        int64_t want = rows - r < wave_cap ? rows - r : wave_cap;
        int tfull = 0;
        int64_t take = text_rows(t, cols, r, want, staged_text(t, 0, t->n, t->st_rows), w->text_mem, &tfull);
        if (take == 0) take = rows - r < S ? rows - r : S;
        if ((rc = tstage_append(t, cols, r, take)) != AURA_OK) return terr(rc, "out of memory");
        r += take;
        if ((rc = book_stream_flush(w, 0)) != AURA_OK) return rc;
    }
    return AURA_OK;
}

/* aura_writer_finish of a book that streams: the plan (if no row beyond the first ones came) and the last messages */
static int book_stream_finish(AuraWriter *w) {
    TypedIn *t = w->typed;
    int rc;
    if (!t->planned && (rc = book_stream_plan(w, 0)) != AURA_OK) return rc;
    if ((rc = book_stream_flush(w, 1)) != AURA_OK) return rc;
    /* a book of events, not of levels: without a snapshot flag, a level leaves the book only by a quantity of 0 */
    if (t->bs->snap < 0 && !t->bs->any_zero)
        snprintf(w->book_note, sizeof w->book_note, "no row removes a level (no quantity is 0)");
    return AURA_OK;
}

/* A wide snapshot table (7.9): AURA_OK with *plain = 1 when its values do not fit a book */
static int book_wide(AuraWriter *w, int *plain) {
    TypedIn *t = w->typed;
    const struct BookWide *L = t->wide;
    const int64_t n = t->st_rows;
    const uint32_t d = L->nlev[0] + L->nlev[1], db = L->nlev[0];
    *plain = 1;
    if (n == 0) return AURA_OK;
    const int32_t ts = plan_time_column(t);
    if (ts >= 0 && L->is_level[ts]) return AURA_OK;
    /* missing levels: null in price and quantity together, or canonical NaN in both (no other NaN), only at the deep
       end of a side; quantities >= 0 */
    int has_null = 0, has_nan = 0;
    const uint64_t QNAN = 0x7FF8000000000000ULL;
    for (int g = 0; g < 2; g++)
        for (uint32_t k = 0; k < L->nlev[g]; k++)
            for (int q = 0; q < 2; q++) has_null |= st_has_null(t, (q ? L->qt : L->px)[g][k], n);
    uint8_t *miss = (uint8_t *)malloc((size_t)n * d);
    int64_t *cnt[2] = {(int64_t *)malloc(sizeof(int64_t) * (size_t)n), (int64_t *)malloc(sizeof(int64_t) * (size_t)n)};
    int64_t *starts = (int64_t *)malloc(sizeof(int64_t) * (size_t)(n + 1));
    uint8_t *vpx = NULL, *vqt = NULL, *snap = NULL;
    BookCol *bc = (BookCol *)calloc(t->n + 3, sizeof(BookCol));
    AuraDerived *dv = (AuraDerived *)calloc(2 * (size_t)d, sizeof(AuraDerived));
    int rc = AURA_OK;
    if (!miss || !cnt[0] || !cnt[1] || !starts || !bc || !dv) { rc = terr(AURA_ERR_NOMEM, "out of memory"); goto done; }
    const int fpx = t->types[L->px[0][0]].type == AURA_T_FLOAT64, fqt = t->types[L->qt[0][0]].type == AURA_T_FLOAT64;
    /* level column by level column (each a plain array): where a level is missing, and that price and quantity
       agree on it; the quantities that are there are >= 0 */
    for (int g = 0, j = 0; g < 2; g++)
        for (uint32_t k = 0; k < L->nlev[g]; k++, j++) {
            const TStage *sp = &t->st[L->px[g][k]], *sq = &t->st[L->qt[g][k]];
            const uint64_t *vp = (const uint64_t *)(const void *)sp->data, *vq = (const uint64_t *)(const void *)sq->data;
            int64_t bad = 0, nan = 0;
            if (has_null) {
                const uint8_t *np = sp->nulls, *nq = sq->nulls;
                for (int64_t r = 0; r < n; r++) {
                    const uint8_t a0 = np ? np[r] : 0, a1 = nq ? nq[r] : 0;
                    const uint64_t up = a0 ? 0 : vp[r], uq = a1 ? 0 : vq[r];
                    /* a NaN where values are null-marked, or price and quantity missing apart */
                    bad += (fpx && (up & 0x7FFFFFFFFFFFFFFFULL) > 0x7FF0000000000000ULL) |
                           (fqt && (uq & 0x7FFFFFFFFFFFFFFFULL) > 0x7FF0000000000000ULL) | (a0 != a1);
                    bad += !a0 && (fqt ? (uq >> 63) && (uq << 1) : (int64_t)uq < 0); /* a quantity below 0 */
                    miss[(size_t)j * (size_t)n + (size_t)r] = a0;
                }
            } else {
                for (int64_t r = 0; r < n; r++) {
                    const uint64_t up = vp[r], uq = vq[r];
                    const int pn = fpx && (up & 0x7FFFFFFFFFFFFFFFULL) > 0x7FF0000000000000ULL;
                    const int qn = fqt && (uq & 0x7FFFFFFFFFFFFFFFULL) > 0x7FF0000000000000ULL;
                    /* missing: the canonical NaN in both, else no NaN at all */
                    bad += (pn != qn) | (pn & ((up != QNAN) | (uq != QNAN)));
                    bad += !pn && (fqt ? (uq >> 63) && (uq << 1) : (int64_t)uq < 0);
                    nan += pn;
                    miss[(size_t)j * (size_t)n + (size_t)r] = (uint8_t)pn;
                }
            }
            if (bad) goto done;
            has_nan |= nan > 0;
        }
    /* per side, the levels each row has (missing ones come only after the last one there: miss is column-major, one
       level column after the other) */
    for (int g = 0; g < 2; g++) {
        const uint32_t j0 = g ? db : 0, nl = L->nlev[g];
        int64_t *cg = cnt[g], below = 0;
        for (int64_t r = 0; r < n; r++) cg[r] = 0;
        for (uint32_t k = 0; k < nl; k++) {
            const uint8_t *mk = miss + (size_t)(j0 + k) * (size_t)n, *mp = k ? mk - n : NULL;
            for (int64_t r = 0; r < n; r++) {
                cg[r] += !mk[r];
                if (mp) below += mp[r] & !mk[r]; /* a level there below a missing one */
            }
        }
        if (below) goto done;
    }
    for (int64_t r = 0; r < n; r++) starts[r] = r;
    starts[n] = n;
    /* the level rows: per row, the bids then the asks that are there; their prices and quantities must suit a book */
    int64_t nc = 0;
    for (int64_t r = 0; r < n; r++) nc += cnt[0][r] + cnt[1][r];
    vpx = (uint8_t *)malloc(8 * (size_t)(nc ? nc : 1));
    vqt = (uint8_t *)malloc(8 * (size_t)(nc ? nc : 1));
    const size_t nrows = (size_t)(n > 0 ? n : 1);
    snap = (uint8_t *)malloc(nrows);
    if (!vpx || !vqt || !snap) { rc = terr(AURA_ERR_NOMEM, "out of memory"); goto done; }
    memset(snap, 1, nrows);
    {
        const uint8_t **P = (const uint8_t **)malloc(sizeof(void *) * 2 * d);
        if (!P) { rc = terr(AURA_ERR_NOMEM, "out of memory"); goto done; }
        for (int g = 0, j = 0; g < 2; g++)
            for (uint32_t k = 0; k < L->nlev[g]; k++, j++) { P[j] = t->st[L->px[g][k]].data; P[d + j] = t->st[L->qt[g][k]].data; }
        int64_t q = 0;
        for (int64_t r = 0; r < n; r++)
            for (int g = 0; g < 2; g++) {
                const uint32_t j0 = g ? db : 0, c = (uint32_t)cnt[g][r];
                for (uint32_t k = 0; k < c; k++, q++) {
                    memcpy(vpx + 8 * q, P[j0 + k] + 8 * r, 8);
                    memcpy(vqt + 8 * q, P[d + j0 + k] + 8 * r, 8);
                }
            }
        free(P);
    }
    /* the price and quantity rows as two staged columns: checked and planned like a flat book's */
    {
        uint8_t px_scale = 0, qt_scale = 0;
        for (int q = 0; q < 2; q++) {
            const uint8_t *v = q ? vqt : vpx;
            const int f = q ? fqt : fpx;
            uint8_t s = 0;
            /* not a book's value: -0.0 in a float column, INT64_MIN as an integer price: the same 8 bytes, so
               one compare per value that the compiler takes several at a time */
            if (f || !q) {
                uint64_t hit = 0;
                for (int64_t r = 0; r < nc; r++) {
                    uint64_t u;
                    memcpy(&u, v + 8 * r, 8);
                    hit |= (uint64_t)(u == 0x8000000000000000ULL);
                }
                if (hit) goto done;
            }
            if (f) { s = nc ? aura_f64_decimal_scale((const double *)(const void *)v, NULL, nc) : 0; if (s == 255) goto done; }
            if (q) qt_scale = s; else px_scale = s;
        }
        *plain = 0;
        for (uint32_t c = 0; c < t->n; c++)
            if (t->rel_key[c] && L->is_level[c]) {
                rc = terr(AURA_ERR_SCHEMA, "key column '%s' must be a message column (axis 0), not a folded level column",
                          t->names[c]);
                goto done;
            }
        /* plans of the message columns (one row per message: the rows themselves) */
        for (uint32_t c = 0; c < t->n && rc == AURA_OK; c++) if (!L->is_level[c]) rc = plan_column(t, c, n, 0, (int32_t)c == ts);
        if (rc != AURA_OK) goto done;
        if (ts >= 0) t->plan[ts].flags &= (uint8_t)~AURA_COL_EXCEPTIONS;
        book_schema_init(w);
        AuraSchema *sc = &w->schema;
        uint32_t nb = 0;
        int idx;
        for (uint32_t c = 0; c < t->n; c++) {
            if (L->is_level[c]) continue;
            if ((int32_t)c == ts) {
                if ((idx = book_add(w, c, 0, AURA_OP_STEP, AURA_CTX_NONE, AURA_NO_COLUMN,
                                    AURA_ROLE_TIME | (t->time_stated >= 0 ? 0 : AURA_ROLE_FOUND))) < 0) { rc = idx; goto done; }
                sc->ts_column = idx;
                sc->columns[idx].unit_domain = 1;
            } else if ((idx = book_add(w, c, 0, AURA_OP_AUTO, AURA_CTX_AUTO, AURA_NO_COLUMN, 0)) < 0) { rc = idx; goto done; }
            bc[nb++].caller = (int32_t)c;
        }
        /* the names the book adds: free of the caller's */
        const char *base[3] = {"is_snapshot", "price", "qty"};
        char added[3][AURA_MAX_NAME];
        for (int a = 0; a < 3; a++) {
            snprintf(added[a], AURA_MAX_NAME, "%s", base[a]);
            for (int k = 2; ; k++) {
                int taken = 0;
                for (uint32_t c = 0; c < t->n; c++) if (!L->is_level[c] && !strcmp(t->names[c], added[a])) taken = 1;
                for (int b = 0; b < a; b++) if (!strcmp(added[b], added[a])) taken = 1;
                if (!taken) break;
                snprintf(added[a], AURA_MAX_NAME, "%s_%d", base[a], k);
            }
        }
        idx = aura_schema_add_column(sc, added[0], AURA_KIND_BOOL, 0, 0, AURA_COL_SNAP_CLEAR, AURA_OP_AUTO, AURA_NO_COLUMN,
                                     AURA_NO_COLUMN, AURA_CTX_AUTO, AURA_NO_COLUMN);
        if (idx < 0) { rc = terr(AURA_ERR_SCHEMA, "too many columns"); goto done; }
        sc->columns[idx].position = t->n;
        sc->columns[idx].role = AURA_ROLE_CLEAR | AURA_ROLE_HIDDEN;
        bc[nb].caller = -1;
        bc[nb++].extra = snap;
        /* price and quantity: the level columns' type, at the scale of their rows */
        int pi = aura_schema_add_column(sc, added[1], fpx ? AURA_KIND_FLOAT64 : AURA_KIND_INT64, 1, px_scale, 0,
                                        AURA_OP_LADDER, AURA_NO_COLUMN, AURA_NO_COLUMN, AURA_CTX_DEPTH8, AURA_NO_COLUMN);
        if (pi < 0) { rc = terr(AURA_ERR_SCHEMA, "too many columns"); goto done; }
        sc->columns[pi].logical = t->types[L->px[0][0]];
        sc->columns[pi].position = t->n + 1;
        sc->columns[pi].unit_domain = 2;
        sc->columns[pi].role = AURA_ROLE_PRICE | AURA_ROLE_HIDDEN | AURA_ROLE_FOUND; /* by the names */
        bc[nb++].caller = (int32_t)L->px[0][0];
        idx = aura_schema_add_column(sc, added[2], fqt ? AURA_KIND_FLOAT64 : AURA_KIND_INT64, 1, qt_scale, 0,
                                     AURA_OP_STATE, (uint16_t)pi, AURA_NO_COLUMN, AURA_CTX_DEPTH8, AURA_NO_COLUMN);
        if (idx < 0) { rc = terr(AURA_ERR_SCHEMA, "too many columns"); goto done; }
        sc->columns[idx].logical = t->types[L->qt[0][0]];
        sc->columns[idx].position = t->n + 2;
        sc->columns[idx].unit_domain = 3;
        sc->columns[idx].role = AURA_ROLE_QTY | AURA_ROLE_HIDDEN | AURA_ROLE_FOUND;
        bc[nb++].caller = (int32_t)L->qt[0][0];
        /* the level columns as derived columns */
        uint32_t k = 0;
        for (int g = 0; g < 2; g++)
            for (uint32_t l = 0; l < L->nlev[g]; l++)
                for (int q = 0; q < 2; q++) {
                    uint32_t c = (q ? L->qt : L->px)[g][l];
                    AuraDerived *e = &dv[k++];
                    memcpy(e->name, t->names[c], strlen(t->names[c]) + 1);
                    e->logical = t->types[c];
                    e->position = c;
                    e->role = AURA_ROLE_LEVEL_VALUE | AURA_ROLE_FOUND;
                    e->group = (uint8_t)g;
                    e->level = l;
                    e->column = (uint16_t)(q ? idx : pi);
                    e->missing = has_null ? AURA_MISSING_NULL : has_nan ? AURA_MISSING_NAN : AURA_MISSING_NONE;
                }
        sc->num_derived = (uint16_t)(2 * d);
        sc->book_flags = (t->flags & AURA_W_NO_TIME) ? AURA_BOOK_NO_TIME : 0;
        w->derived = dv;
        dv = NULL;
        book_plan_marks(t, sc, w->derived);
        if (t->book_plan && (rc = book_plan_coding(t, sc)) != AURA_OK) goto done;
        rc = validate_schema(sc);
        if (rc == AURA_OK) rc = validate_derived(sc, w->derived, sc->num_derived);
        if (rc != AURA_OK && t->book_plan) { rc = terr(rc, "the saved plan of an order book: %s", g_last_error); goto done; }
        if (rc != AURA_OK) { rc = terr(rc, "internal error: the book's columns do not form a valid schema"); goto done; }
        for (uint32_t q = 0; q < t->nmeta && rc == AURA_OK; q++) {
            rc = aura_writer_set_meta(w, t->meta[q].key, t->meta[q].value, t->meta[q].value_len);
            if (rc != AURA_OK) rc = terr(rc, "metadata key '%s' cannot be stored", t->meta[q].key);
        }
        if (rc != AURA_OK) goto done;
        t->book = 1;
        t->planned = 1;
        rc = book_feed(w, bc, n, cnt, starts, vpx, vqt, 0);
    }
done:
    free(miss); free(cnt[0]); free(cnt[1]); free(starts); free(vpx); free(vqt); free(snap); free(bc); free(dv);
    return rc;
}

static int typed_is_book(const TypedIn *t) { return t && t->book; }

/* aura_writer_finish of a writer that held every row: the book, or the table as it is */
static int book_finish(AuraWriter *w) {
    TypedIn *t = w->typed;
    int plain = 0, rc;
    if (t->wide) { /* a wide snapshot table (laid out by its names), asked for */
        rc = book_wide(w, &plain);
        if (rc == AURA_OK && plain)
            rc = terr(AURA_ERR_TYPE, "the wide snapshot table's values do not fit a book (missing levels in the middle "
                      "of a side, a negative quantity, a NaN that is not a missing level); write it with write");
    } else if (t->flags & AURA_W_BOOK) rc = book_flat(w);
    else rc = AURA_OK, plain = 1;
    if (rc != AURA_OK) return rc;
    if (!plain) return AURA_OK;
    /* the table as it is: planned from its first block of rows, as if it had been streamed */
    t->hold_all = 0;
    return typed_plan_and_flush(w, 0);
}

int aura_writer_book_suggest(AuraWriter *w, AuraBookSuggestion *out) {
    g_last_error[0] = 0;
    if (!w || !w->typed || !out) return terr(AURA_ERR_ARGS, "aura_writer_book_suggest: no writer or no result");
    TypedIn *t = w->typed;
    if (w->finished) return terr(AURA_ERR_ARGS, "this writer is already finished");
    if (t->grouped) return terr(AURA_ERR_ARGS, "aura_writer_book_suggest is for flat or wide book tables");
    if (!(t->flags & AURA_W_BOOK)) return terr(AURA_ERR_ARGS, "aura_writer_book_suggest: a writer opened with AURA_W_BOOK");
    memset(out, 0, sizeof *out);
    for (int r = 0; r < AURA_ROLE_COUNT; r++) out->column[r] = -1;
    if (t->wide) { /* the levels by their names; the time as the table's */
        out->layout = AURA_LAYOUT_WIDE;
        out->column[AURA_ROLE_TIME] = plan_time_column(t);
        out->evidence[AURA_ROLE_TIME] = t->time_stated >= 0 || (t->flags & AURA_W_NO_TIME) ? AURA_EVIDENCE_STATED : AURA_EVIDENCE_NAME;
        out->evidence[AURA_ROLE_PRICE] = out->evidence[AURA_ROLE_QTY] = AURA_EVIDENCE_NAME;
        return AURA_OK;
    }
    if (!t->n) return terr(AURA_ERR_ARGS, "aura_writer_book_suggest: no batch was written");
    if (t->stream) { /* every role stated: nothing is found */
        out->layout = AURA_LAYOUT_FLAT;
        for (uint32_t c = 0; c < t->n; c++) {
            const uint8_t r = t->role[c];
            if (r >= AURA_ROLE_SIDE && r <= AURA_ROLE_SNAPSHOT) out->column[r] = (int32_t)c;
        }
        out->column[AURA_ROLE_TIME] = (t->flags & AURA_W_NO_TIME) ? -1 : t->time_stated;
        static const uint8_t R[] = {AURA_ROLE_TIME, AURA_ROLE_SIDE, AURA_ROLE_PRICE, AURA_ROLE_QTY, AURA_ROLE_SNAPSHOT};
        for (size_t k = 0; k < sizeof R; k++) out->evidence[R[k]] = AURA_EVIDENCE_STATED;
        return AURA_OK;
    }
    t->suggest = out;
    const int rc = book_flat(w);
    t->suggest = NULL;
    if (rc == AURA_OK) out->layout = AURA_LAYOUT_FLAT;
    else if (!out->message[0]) snprintf(out->message, sizeof out->message, "%s", g_last_error);
    return rc;
}

/* ---- Grouped input: messages + level counts + levels (bounded-memory streaming) ----------------------------
   An order book, or without AURA_W_BOOK a plain table of parent rows that own child rows: no column has a role then. */
struct BookGrouped {
    int          plain;             /* no order book */
    uint8_t      ngroups;           /* 2, or 1 for a plain table given without asks */
    uint32_t     n_msg, n_lvl;      /* message cols: 0 .. n_msg - 1; level cols: n_msg .. t->n - 1 */
    int32_t      ts, px, qt, snap, gap;
    uint8_t      found[4];          /* AURA_ROLE_FOUND bits for ts, snap, px, qt */
    AuraDerived *derived_side;      /* optional derived AURA_ROLE_SIDE (if side= stated or flat-book plan) */
    uint32_t    *pos;               /* per caller column: table position */
    BookCol     *bc;                /* per stored column: caller column, or -1 for hidden clear/unknown */
    int64_t      st_msgs, st_lvls;  /* staged message and level counts before planning */
    int64_t     *gc[2];             /* staged bids / asks counts (st_msgs entries) */
    int64_t      gcap;
    int          fed;               /* >= 1 message coded */
    uint8_t      last_on;           /* snapshot flag of the last coded message */
    uint8_t      last_ts[8];        /* timestamp bytes of the last coded message */
    uint8_t      unk;               /* unknown state after the last coded message */
    int          any_zero;          /* a quantity of 0 was seen */
};

static void book_grouped_free(struct BookGrouped *bg) {
    if (!bg) return;
    free(bg->derived_side);
    free(bg->pos);
    free(bg->bc);
    free(bg->gc[0]);
    free(bg->gc[1]);
    free(bg);
}

/* Like book_hidden, avoiding collisions with caller columns AND an optional derived side column name */
static int book_grouped_hidden(AuraWriter *w, const char *base, uint8_t flags, uint8_t role, uint32_t pos,
                               const char *side_name) {
    TypedIn *t = w->typed;
    AuraSchema *sc = &w->schema;
    const int idx = aura_schema_add_column(sc, base, AURA_KIND_BOOL, 0, 0, flags, AURA_OP_AUTO, AURA_NO_COLUMN,
                                           AURA_NO_COLUMN, AURA_CTX_AUTO, AURA_NO_COLUMN);
    if (idx < 0) return terr(AURA_ERR_SCHEMA, "too many columns");
    for (int k = 2; ; k++) {
        int taken = side_name && !strcmp(side_name, sc->columns[idx].name);
        for (uint32_t c = 0; !taken && c < t->n; c++) if (!strcmp(t->names[c], sc->columns[idx].name)) taken = 1;
        for (uint32_t j = 0; !taken && j < (uint32_t)idx; j++) if (!strcmp(sc->columns[j].name, sc->columns[idx].name)) taken = 1;
        if (!taken) break;
        snprintf(sc->columns[idx].name, AURA_MAX_NAME, "%s_%d", base, k);
    }
    sc->columns[idx].position = pos;
    sc->columns[idx].role = (uint8_t)(role | AURA_ROLE_HIDDEN);
    return idx;
}

/* Build a derived side column descriptor for grouped input when the caller explicitly stated side= */
static int book_grouped_make_side(const TypedIn *t, const char *name, uint32_t pos, AuraDerived **out) {
    size_t len = name ? strlen(name) : 0;
    if (len == 0 || len >= AURA_MAX_NAME)
        return terr(AURA_ERR_SCHEMA, "side column name must be 1 .. %d bytes", AURA_MAX_NAME - 1);
    if (utf8_bad((const uint8_t *)name, (int64_t)len) >= 0)
        return terr(AURA_ERR_SCHEMA, "side column name is not valid UTF-8");
    AuraDerived *d = (AuraDerived *)calloc(1, sizeof(AuraDerived));
    if (!d) return terr(AURA_ERR_NOMEM, "out of memory");
    memcpy(d->name, name, len + 1);
    d->position = pos;
    d->role = AURA_ROLE_SIDE;
    if (!t->side_values) {
        d->logical.type = AURA_T_STRING;
        memcpy(d->value[0], "bid", 3); d->value_len[0] = 3;
        memcpy(d->value[1], "ask", 3); d->value_len[1] = 3;
        *out = d;
        return AURA_OK;
    }
    const AuraValue *v0 = &t->side_v[0], *v1 = &t->side_v[1];
    if (v0->kind == AURA_V_BOOL && v1->kind == AURA_V_BOOL) {
        d->logical.type = AURA_T_BOOL;
        d->value[0][0] = v0->i != 0; d->value[1][0] = v1->i != 0;
        d->value_len[0] = d->value_len[1] = 1;
    } else if ((v0->kind == AURA_V_INT || v0->kind == AURA_V_UINT) &&
               (v1->kind == AURA_V_INT || v1->kind == AURA_V_UINT)) {
        const int is_u64 = (v0->kind == AURA_V_UINT && v0->u > (uint64_t)INT64_MAX) ||
                           (v1->kind == AURA_V_UINT && v1->u > (uint64_t)INT64_MAX);
        if (is_u64 && ((v0->kind == AURA_V_INT && v0->i < 0) || (v1->kind == AURA_V_INT && v1->i < 0))) {
            free(d);
            return terr(AURA_ERR_TYPE, "side_values mixes negative integers and values >= 2^63");
        }
        d->logical.type = is_u64 ? AURA_T_UINT64 : AURA_T_INT64;
        for (int q = 0; q < 2; q++) {
            uint64_t u = t->side_v[q].kind == AURA_V_UINT ? t->side_v[q].u : (uint64_t)t->side_v[q].i;
            for (int b = 0; b < 8; b++) d->value[q][b] = (uint8_t)(u >> (8 * b));
            d->value_len[q] = 8;
        }
    } else if ((v0->kind == AURA_V_TEXT && v1->kind == AURA_V_TEXT) ||
               (v0->kind == AURA_V_BYTES && v1->kind == AURA_V_BYTES)) {
        d->logical.type = v0->kind == AURA_V_TEXT ? AURA_T_STRING : AURA_T_BINARY;
        for (int q = 0; q < 2; q++) {
            const AuraValue *x = &t->side_v[q];
            if (x->len < 0 || x->len >= AURA_MAX_NAME) {
                free(d);
                return terr(AURA_ERR_SCHEMA, "a side value of text is at most %d bytes", AURA_MAX_NAME - 1);
            }
            if (x->len) memcpy(d->value[q], x->text, (size_t)x->len);
            d->value_len[q] = (uint8_t)x->len;
        }
    } else {
        free(d);
        return terr(AURA_ERR_TYPE, "side_values must be two values of the same type (bool, int, str or bytes)");
    }
    if (d->value_len[0] == d->value_len[1] && !memcmp(d->value[0], d->value[1], d->value_len[0])) {
        free(d);
        return terr(AURA_ERR_ARGS, "side_values must be two different values");
    }
    *out = d;
    return AURA_OK;
}

/* Match a saved plan of an order book (nested: num_derived == 0, or flat: 1 derived SIDE column) against
   grouped message and level columns. */
static int saved_fit_book_grouped(TypedIn *t, struct BookGrouped *bg) {
    const AuraSchema *sv = t->saved;
    const AuraDerived *sd = t->saved_derived;
    if (sv->key_mode != AURA_KEY_GROUP_PRICE || sv->num_groups != 2)
        return terr(AURA_ERR_PLAN, "the saved plan cannot be used for a grouped book: it is not the plan of a "
                    "two-sided price-level order book");
    int wide = 0, flat = 0;
    for (uint32_t k = 0; k < sv->num_derived; k++) {
        const uint8_t r = sd[k].role & AURA_ROLE_MASK;
        wide |= r == AURA_ROLE_LEVEL_VALUE;
        flat += r == AURA_ROLE_SIDE;
    }
    if (wide || flat > 1 || (sv->num_derived && flat != 1))
        return terr(AURA_ERR_PLAN, "the saved plan cannot be used for a grouped book: wide snapshot plans require "
                    "flat table writes");
    t->flags &= ~(uint32_t)(AURA_W_FOLD_SNAPSHOTS | AURA_W_NO_TIME);
    t->flags |= AURA_W_BOOK;
    uint32_t want_msg = 0, want_lvl = 0, got_msg = 0, got_lvl = 0;
    for (uint32_t j = 0; j < sv->num_columns; j++) {
        if (sv->columns[j].role & AURA_ROLE_HIDDEN) continue;
        if (sv->columns[j].axis == 0) want_msg++;
        else want_lvl++;
    }
    int32_t first_state = -1;
    for (uint32_t j = 0; j < sv->num_columns; j++)
        if (sv->columns[j].pred_op == AURA_OP_STATE && first_state < 0) first_state = (int32_t)j;
    for (uint32_t c = 0; c < t->n; c++) {
        const int is_lvl = c >= bg->n_msg;
        int32_t found = -1;
        for (uint32_t j = 0; j < sv->num_columns; j++) {
            if ((sv->columns[j].role & AURA_ROLE_HIDDEN) || strcmp(sv->columns[j].name, t->names[c])) continue;
            found = (int32_t)j;
            break;
        }
        if (found < 0)
            return terr(AURA_ERR_PLAN, "the saved plan does not fit the grouped book: %s column '%s' is not in the plan",
                        is_lvl ? "level" : "message", t->names[c]);
        const AuraColumn *pc = &sv->columns[found];
        if ((int)pc->axis != is_lvl)
            return terr(AURA_ERR_PLAN, "the saved plan does not fit the grouped book: %s column '%s' is a %s column in the plan",
                        is_lvl ? "level" : "message", t->names[c], pc->axis ? "level" : "message");
        if (!same_logical(&pc->logical, &t->types[c])) {
            char have[96], plan[96];
            type_text(&t->types[c], have, sizeof have);
            type_text(&pc->logical, plan, sizeof plan);
            return terr(AURA_ERR_PLAN, "the saved plan does not fit the grouped book: column '%s' is %s in the batch and %s in the plan",
                        t->names[c], have, plan);
        }
        bg->pos[c] = pc->position;
        t->saved_at[c] = (uint32_t)found;
        if (is_lvl) got_lvl++; else got_msg++;
        const uint8_t role = pc->role & AURA_ROLE_MASK;
        if (!is_lvl) {
            if (pc->column_flags & AURA_COL_KEY_STATS) t->rel_key[c] = 1;
            if (sv->ts_column == found) { bg->ts = (int32_t)c; t->time_stated = (int32_t)c; }
            else if (role == AURA_ROLE_SNAPSHOT ||
                     (bg->snap < 0 && role == 0 && (pc->column_flags & AURA_COL_SNAP_CLEAR) && pc->logical.type == AURA_T_BOOL)) {
                bg->snap = (int32_t)c;
                t->role[c] = AURA_ROLE_SNAPSHOT;
            } else if (role == AURA_ROLE_GAP) {
                bg->gap = (int32_t)c;
                t->role[c] = AURA_ROLE_GAP;
            } else if (role == AURA_ROLE_MESSAGE) {
                t->role[c] = AURA_ROLE_MESSAGE;
            }
        } else {
            if (pc->pred_op == AURA_OP_LADDER || role == AURA_ROLE_PRICE) { bg->px = (int32_t)c; t->role[c] = AURA_ROLE_PRICE; }
            else if (found == first_state || role == AURA_ROLE_QTY) { bg->qt = (int32_t)c; t->role[c] = AURA_ROLE_QTY; }
            else if (role == AURA_ROLE_LEVEL) { t->role[c] = AURA_ROLE_LEVEL; }
        }
    }
    if (got_msg != want_msg || got_lvl != want_lvl) {
        for (uint32_t j = 0; j < sv->num_columns; j++) {
            if (sv->columns[j].role & AURA_ROLE_HIDDEN) continue;
            uint32_t c = 0;
            while (c < t->n && strcmp(t->names[c], sv->columns[j].name)) c++;
            if (c == t->n)
                return terr(AURA_ERR_PLAN, "the saved plan does not fit the grouped book: the plan's %s column '%s' is missing",
                            sv->columns[j].axis ? "level" : "message", sv->columns[j].name);
        }
        return terr(AURA_ERR_PLAN, "the saved plan does not fit the grouped book: column count mismatch");
    }
    if (bg->px < 0 || bg->qt < 0)
        return terr(AURA_ERR_PLAN, "the saved plan does not have both a ladder price column and a state quantity column");
    if (bg->ts < 0) t->flags |= AURA_W_NO_TIME;
    if (bg->snap < 0) t->none_snapshot = 1;
    if (flat == 1) {
        bg->derived_side = (AuraDerived *)malloc(sizeof(AuraDerived));
        if (!bg->derived_side) return terr(AURA_ERR_NOMEM, "out of memory");
        *bg->derived_side = sd[0];
    }
    t->book_plan = t->saved;
    t->book_plan_derived = t->saved_derived;
    t->saved = NULL;
    t->saved_derived = NULL;
    return AURA_OK;
}

/* Learn columns, roles and optional derived side on the first grouped batch */
static int book_grouped_set_columns(TypedIn *t, const AuraColumnSpec *msg_cols, uint32_t n_msg,
                                    const AuraColumnSpec *lvl_cols, uint32_t n_lvl) {
    const int plain = !(t->flags & AURA_W_BOOK) && !t->saved;
    if (n_lvl < (plain ? 1u : 2u))
        return terr(AURA_ERR_TYPE, plain ? "a grouped write needs at least one level column"
                                         : "an order book needs at least price and quantity level columns");
    if ((uint64_t)n_msg + (uint64_t)n_lvl > AURA_MAX_COLUMNS)
        return terr(AURA_ERR_TYPE, "too many columns: %llu; this build stores at most %d columns per file",
                    (unsigned long long)n_msg + (unsigned long long)n_lvl, AURA_MAX_COLUMNS);
    const uint32_t n = n_msg + n_lvl;
    t->n = n;
    t->names = calloc(n, sizeof(*t->names));
    t->types = (AuraLogical *)calloc(n, sizeof(AuraLogical));
    t->stated_scale = (int16_t *)malloc(sizeof(int16_t) * n);
    t->plan = (TPlan *)calloc(n, sizeof(TPlan));
    t->perm = (uint32_t *)calloc(n, sizeof(uint32_t));
    t->st = (TStage *)calloc(n, sizeof(TStage));
    t->role = (uint8_t *)calloc(n, 1);
    t->saved_at = (uint32_t *)calloc(n, sizeof(uint32_t));
    t->rel_op = (int16_t *)malloc(sizeof(int16_t) * n);
    t->rel_a = (int32_t *)malloc(sizeof(int32_t) * n);
    t->rel_b = (int32_t *)malloc(sizeof(int32_t) * n);
    t->rel_plain = (uint8_t *)calloc(n, 1);
    t->rel_key = (uint8_t *)calloc(n, 1);
    struct BookGrouped *bg = (struct BookGrouped *)calloc(1, sizeof(*bg));
    if (bg) {
        bg->plain = plain;
        bg->n_msg = n_msg;
        bg->n_lvl = n_lvl;
        bg->ts = bg->px = bg->qt = bg->snap = bg->gap = -1;
        bg->pos = (uint32_t *)calloc(n, sizeof(uint32_t));
        bg->bc = (BookCol *)calloc(n + 3, sizeof(BookCol));
    }
    t->bg = bg;
    if (!t->names || !t->types || !t->stated_scale || !t->plan || !t->perm || !t->st || !t->role ||
        !t->saved_at || !t->rel_op || !t->rel_a || !t->rel_b || !t->rel_plain || !t->rel_key ||
        !bg || !bg->pos || !bg->bc)
        return terr(AURA_ERR_NOMEM, "out of memory");
    for (uint32_t i = 0; i < n; i++) {
        t->rel_op[i] = -1; t->rel_a[i] = t->rel_b[i] = -1;
        t->stated_scale[i] = -1;
        bg->pos[i] = i;
    }
    for (uint32_t i = 0; i < n; i++) {
        const AuraColumnSpec *sp = i < n_msg ? &msg_cols[i] : &lvl_cols[i - n_msg];
        const char *nm = sp->name;
        size_t len = nm ? strlen(nm) : 0;
        if (len == 0) return terr(AURA_ERR_TYPE, "column %u has no name; column names must be non-empty", i);
        if (len >= AURA_MAX_NAME)
            return terr(AURA_ERR_TYPE, "column name '%.40s...' is too long (%zu bytes); the limit is %d bytes of UTF-8",
                        nm, len, AURA_MAX_NAME - 1);
        if (utf8_bad((const uint8_t *)nm, (int64_t)len) >= 0)
            return terr(AURA_ERR_TYPE, "column name %u is not UTF-8", i);
        for (uint32_t k = 0; k < i; k++)
            if (!strcmp(t->names[k], nm))
                return terr(AURA_ERR_TYPE, "duplicate column name '%s'; message and level column names must be unique", nm);
        memcpy(t->names[i], nm, len + 1);
        const char *why = lt_check(&sp->type);
        if (why) return terr(AURA_ERR_TYPE, "column '%s': %s", nm, why);
        t->types[i] = sp->type;
    }
    int rc;
    if (t->saved) {
        if ((rc = saved_fit_book_grouped(t, bg)) != AURA_OK) return rc;
    } else {
        const char *side_name = NULL;
        for (uint32_t r = 0; r < t->nrel; r++) {
            const AuraRelation *rel = &t->rel[r];
            int32_t c = -1;
            for (uint32_t i = 0; rel->column && i < t->n; i++) if (!strcmp(t->names[i], rel->column)) c = (int32_t)i;
            if (rel->kind == AURA_REL_ROLE) {
                const uint8_t code = rel->code;
                static const char *const RN[] = {"", "side", "price", "quantity", "snapshot", "message", "level", "", "",
                                                 "", "gap"};
                if ((code < AURA_ROLE_SIDE || code > AURA_ROLE_LEVEL) && code != AURA_ROLE_GAP)
                    return terr(AURA_ERR_SCHEMA, "relation %u: unknown book role %u", r, code);
                if (rel->nvalues && (code != AURA_ROLE_SIDE || rel->nvalues != 2 || !rel->values))
                    return terr(AURA_ERR_SCHEMA, "side values are a pair (bid value, ask value) stated with the side");
                if (code == AURA_ROLE_SIDE) {
                    if (!rel->column)
                        return terr(AURA_ERR_SCHEMA, "side_values requires side= in grouped book writes");
                    if (side_name)
                        return terr(AURA_ERR_SCHEMA, "two side columns stated: '%s' and '%s'", side_name, rel->column);
                    if (c >= 0)
                        return terr(AURA_ERR_SCHEMA, "side column '%s' is derived from bids/asks counts and must not "
                                    "appear in messages or levels", rel->column);
                    side_name = rel->column;
                    if (rel->nvalues) {
                        for (int v = 0; v < 2; v++) {
                            t->side_v[v] = rel->values[v];
                            if (rel->values[v].kind == AURA_V_TEXT || rel->values[v].kind == AURA_V_BYTES) {
                                if (rel->values[v].len < 0 || rel->values[v].len >= AURA_MAX_NAME ||
                                    (rel->values[v].len && !rel->values[v].text))
                                    return terr(AURA_ERR_SCHEMA, "a side value of text is at most %d bytes", AURA_MAX_NAME - 1);
                                if (rel->values[v].len) memcpy(t->side_text[v], rel->values[v].text, (size_t)rel->values[v].len);
                                t->side_v[v].text = (const char *)t->side_text[v];
                            }
                        }
                        t->side_values = 1;
                    }
                    continue;
                }
                if (!rel->column && code == AURA_ROLE_SNAPSHOT) { t->none_snapshot = 1; continue; }
                if (!rel->column) return terr(AURA_ERR_SCHEMA, "the %s role needs a column", RN[code]);
                if (c < 0) return terr(AURA_ERR_SCHEMA, "no such column '%s' (stated as the %s column)", rel->column, RN[code]);
                const int want_lvl = (code == AURA_ROLE_PRICE || code == AURA_ROLE_QTY || code == AURA_ROLE_LEVEL);
                if (want_lvl && (uint32_t)c < n_msg)
                    return terr(AURA_ERR_SCHEMA, "%s column '%s' must be a level column, not a message column", RN[code], rel->column);
                if (!want_lvl && (uint32_t)c >= n_msg)
                    return terr(AURA_ERR_SCHEMA, "%s column '%s' must be a message column, not a level column", RN[code], rel->column);
                if (t->role[c]) return terr(AURA_ERR_SCHEMA, "column '%s' is stated with two roles", t->names[c]);
                for (uint32_t i = 0; i < t->n; i++)
                    if (t->role[i] == code && (code <= AURA_ROLE_SNAPSHOT || code == AURA_ROLE_GAP))
                        return terr(AURA_ERR_SCHEMA, "two %s columns stated: '%s' and '%s'", RN[code], t->names[i], t->names[c]);
                if (code == AURA_ROLE_SNAPSHOT && t->none_snapshot)
                    return terr(AURA_ERR_SCHEMA, "a snapshot column and no snapshot column are both stated");
                t->role[c] = code;
                if (code == AURA_ROLE_PRICE) bg->px = c;
                else if (code == AURA_ROLE_QTY) bg->qt = c;
                else if (code == AURA_ROLE_SNAPSHOT) bg->snap = c;
                else if (code == AURA_ROLE_GAP) bg->gap = c;
                continue;
            }
            if (c < 0) {
                rc = rel->kind == AURA_REL_PREDICT || rel->kind == AURA_REL_PLAIN ? AURA_ERR_PLAN : AURA_ERR_SCHEMA;
                return terr(rc, "no such column '%s' (stated as the %s column)", rel->column ? rel->column : "(null)",
                            rel->kind == AURA_REL_TIME ? "time" : rel->kind == AURA_REL_SCALE ? "scaled" :
                            rel->kind == AURA_REL_KEY ? "key" :
                            rel->kind == AURA_REL_PREDICT ? "predicted" : rel->kind == AURA_REL_PLAIN ? "plain" : "related");
            }
            const uint8_t ty = t->types[c].type;
            if (rel->kind == AURA_REL_KEY) {
                if ((uint32_t)c >= n_msg)
                    return terr(AURA_ERR_SCHEMA, "key column '%s' must be a message column (axis 0), not a level column", t->names[c]);
                const int key_ok = lt_int(ty) || ty == AURA_T_TIMESTAMP || ty == AURA_T_DATE32 || ty == AURA_T_DATE64 ||
                                   ty == AURA_T_TIME32 || ty == AURA_T_TIME64 || ty == AURA_T_DURATION ||
                                   ty == AURA_T_STRING || ty == AURA_T_BINARY ||
                                   (ty == AURA_T_FIXED_BINARY && t->types[c].fixed_width != 16);
                if (!key_ok)
                    return terr(AURA_ERR_SCHEMA, "key column '%s' must be an integer, date/time or dictionary text/binary "
                                "column, not %s", t->names[c], LT_NAMES[ty]);
                uint32_t nkey = 0;
                for (uint32_t i = 0; i < t->n; i++) nkey += t->rel_key[i] != 0;
                if (!t->rel_key[c] && nkey >= AURA_MAX_KEY_COLS)
                    return terr(AURA_ERR_SCHEMA, "at most %d key columns may be stated", AURA_MAX_KEY_COLS);
                t->rel_key[c] = 1;
            } else if (rel->kind == AURA_REL_TIME) {
                if (t->time_stated >= 0 || (t->flags & AURA_W_NO_TIME))
                    return terr(AURA_ERR_SCHEMA, "more than one time column stated");
                if ((uint32_t)c >= n_msg)
                    return terr(AURA_ERR_SCHEMA, "time column '%s' must be a message column, not a level column", t->names[c]);
                if (!(lt_int(ty) || ty == AURA_T_FLOAT16 || ty == AURA_T_FLOAT32 || ty == AURA_T_FLOAT64 ||
                      ty == AURA_T_TIMESTAMP || ty == AURA_T_DATE32 || ty == AURA_T_DATE64))
                    return terr(AURA_ERR_SCHEMA, "the time column '%s' must be an integer, float, date or timestamp column, "
                                "not %s", t->names[c], LT_NAMES[ty]);
                t->time_stated = c;
                bg->ts = c;
            } else if (rel->kind == AURA_REL_SCALE) {
                if (ty != AURA_T_FLOAT32 && ty != AURA_T_FLOAT64)
                    return terr(AURA_ERR_SCHEMA, "a scale can be stated for float columns only; '%s' is %s", t->names[c], LT_NAMES[ty]);
                if (rel->code > 18 && rel->code != 255)
                    return terr(AURA_ERR_SCHEMA, "column '%s': scale %u is not 0 .. 18 or 255 (raw)", t->names[c], rel->code);
                if (t->stated_scale[c] >= 0) return terr(AURA_ERR_SCHEMA, "two scales stated for '%s'", t->names[c]);
                t->stated_scale[c] = rel->code;
            } else if (rel->kind == AURA_REL_PREDICT || rel->kind == AURA_REL_PLAIN) {
                return terr(AURA_ERR_PLAN, plain ? "relation %u: a predictor or a plain column cannot be stated for grouped rows"
                            : "relation %u: a predictor or a plain column cannot be stated for a book "
                            "(its columns are coded against the book); state the book's roles", r);
            } else {
                return terr(AURA_ERR_SCHEMA, "relation %u: unknown kind %u", r, rel->kind);
            }
        }
        if (plain) {
            t->n = n_msg; /* a level column is never the time */
            bg->ts = plan_time_column(t);
            t->n = n;
            goto roles_done;
        }
        if (t->time_stated >= 0 && t->role[t->time_stated] && t->role[t->time_stated] != AURA_ROLE_MESSAGE)
            return terr(AURA_ERR_SCHEMA, "column '%s' is stated with two roles", t->names[t->time_stated]);
        /* Resolve unstated roles unambiguously by type / name on the right axis */
        if (bg->px < 0) {
            uint8_t *ok = (uint8_t *)calloc(n, 1);
            if (!ok) return terr(AURA_ERR_NOMEM, "out of memory");
            for (uint32_t c = n_msg; c < n; c++) {
                const uint8_t ty = t->types[c].type;
                ok[c] = (int32_t)c != bg->qt && (is_num_type(ty) || ty == AURA_T_TIMESTAMP || ty == AURA_T_DURATION);
            }
            bg->px = by_name(t, ok, W_BOOK_PRICE);
            free(ok);
            if (bg->px < 0) return terr(AURA_ERR_ARGS, "order book price column not found among level columns; state price=");
            bg->found[2] = AURA_ROLE_FOUND;
            t->role[bg->px] = AURA_ROLE_PRICE;
        }
        if (bg->qt < 0) {
            uint8_t *ok = (uint8_t *)calloc(n, 1);
            if (!ok) return terr(AURA_ERR_NOMEM, "out of memory");
            for (uint32_t c = n_msg; c < n; c++) {
                const uint8_t ty = t->types[c].type;
                ok[c] = (int32_t)c != bg->px && (is_num_type(ty) || ty == AURA_T_TIMESTAMP || ty == AURA_T_DURATION);
            }
            bg->qt = by_name(t, ok, W_BOOK_QTY);
            free(ok);
            if (bg->qt < 0) return terr(AURA_ERR_ARGS, "order book quantity column not found among level columns; state qty=");
            bg->found[3] = AURA_ROLE_FOUND;
            t->role[bg->qt] = AURA_ROLE_QTY;
        }
        if (!(t->flags & AURA_W_NO_TIME) && bg->ts < 0) {
            int32_t ts_cnt = 0, ts_pick = -1;
            for (uint32_t c = 0; c < n_msg; c++) {
                if (!t->role[c] && t->types[c].type == AURA_T_TIMESTAMP) { ts_cnt++; ts_pick = (int32_t)c; }
            }
            if (ts_cnt == 1) {
                bg->ts = ts_pick;
            } else {
                int32_t np[3] = {-1, -1, -1}, nc[3] = {0, 0, 0};
                for (uint32_t c = 0; c < n_msg; c++) {
                    const uint8_t ty = t->types[c].type;
                    if (t->role[c] || !(lt_int(ty) || ty == AURA_T_FLOAT32 || ty == AURA_T_FLOAT64 ||
                                        ty == AURA_T_DATE32 || ty == AURA_T_DATE64 || ty == AURA_T_TIMESTAMP))
                        continue;
                    char words[8][AURA_MAX_NAME];
                    const int nw = name_words(t->names[c], words);
                    int rk = 0;
                    for (int i = 0; i < nw; i++) if (word_is_time(words[i])) rk = nw == 1 ? 2 : 1;
                    if (rk) { np[rk] = (int32_t)c; nc[rk]++; }
                }
                bg->ts = nc[2] ? (nc[2] == 1 ? np[2] : -1) : nc[1] == 1 ? np[1] : -1;
            }
            if (bg->ts < 0)
                return terr(AURA_ERR_ARGS, "order book time column not found among message columns; state ts= (or ts=False "
                            "for a book without one)");
            bg->found[0] = AURA_ROLE_FOUND;
        }
        if (!t->none_snapshot && bg->snap < 0) {
            uint8_t *ok = (uint8_t *)calloc(n, 1);
            if (!ok) return terr(AURA_ERR_NOMEM, "out of memory");
            int32_t wcnt = 0;
            for (uint32_t c = 0; c < n_msg; c++) {
                if ((int32_t)c != bg->ts && !t->role[c] && t->types[c].type == AURA_T_BOOL) {
                    ok[c] = 1;
                    if (name_has_word(t->names[c], W_SNAPSHOT)) wcnt++;
                }
            }
            int32_t pick = by_name(t, ok, W_SNAPSHOT);
            free(ok);
            if (pick >= 0) {
                bg->snap = pick;
                bg->found[1] = AURA_ROLE_FOUND;
                t->role[pick] = AURA_ROLE_SNAPSHOT;
            } else if (wcnt > 1) {
                return terr(AURA_ERR_ARGS, "order book snapshot column is ambiguous among message columns; state snapshot= "
                            "(or snapshot=False for none)");
            } else {
                bg->found[1] = AURA_ROLE_FOUND;
            }
        }
        if (side_name) {
            if ((rc = book_grouped_make_side(t, side_name, n_msg, &bg->derived_side)) != AURA_OK) return rc;
            for (uint32_t c = n_msg; c < n; c++) bg->pos[c] = c + 1;
        }
    }
roles_done:
    if (bg->ts >= 0 && (t->types[bg->ts].type == AURA_T_DECIMAL || t->types[bg->ts].type == AURA_T_DURATION ||
                        t->types[bg->ts].type == AURA_T_TIME32 || t->types[bg->ts].type == AURA_T_TIME64))
        return terr(AURA_ERR_TYPE, "time column '%s' must be a non-null number or timestamp, is %s",
                    t->names[bg->ts], LT_NAMES[t->types[bg->ts].type]);
    if (bg->snap >= 0 && t->types[bg->snap].type != AURA_T_BOOL)
        return terr(AURA_ERR_TYPE, "snapshot column '%s' must be boolean, is %s",
                    t->names[bg->snap], LT_NAMES[t->types[bg->snap].type]);
    if (bg->gap >= 0 && t->types[bg->gap].type != AURA_T_BOOL)
        return terr(AURA_ERR_TYPE, "gap column '%s' must be boolean, is %s",
                    t->names[bg->gap], LT_NAMES[t->types[bg->gap].type]);
    t->grouped = 1;
    t->hold_all = 0;
    t->stream = 0;
    if (!plain) t->flags |= AURA_W_BOOK;
    return AURA_OK;
}

/* Direct zero-copy eligibility for an incoming AuraArrayIn column on a grouped book */
static int book_array_direct(const AuraArrayIn *a, const AuraColumn *col, const AuraLogical *lg) {
    if (col->text_form || (col->column_flags & AURA_COL_EXCEPTIONS)) return 0;
    if (a->validity || lt_width(lg) != 8) return 0;
    if (col->phys_kind == AURA_KIND_INT64)
        return lg->type == AURA_T_INT64 || lg->type == AURA_T_UINT64 || lg->type == AURA_T_TIMESTAMP ||
               lg->type == AURA_T_DATE64 || lg->type == AURA_T_TIME64 || lg->type == AURA_T_DURATION;
    return col->phys_kind == AURA_KIND_FLOAT64 && lg->type == AURA_T_FLOAT64;
}

/* Validate one incoming price or quantity AuraArrayIn against the planned scale and book rules (post-plan batches) */
static int book_grouped_check_num_arr(const TypedIn *t, uint32_t c, const AuraArrayIn *a, int64_t n, int64_t row0,
                                      int qty, int *any_zero, char *why, size_t wcap) {
    const AuraLogical *lg = &t->types[c];
    const uint8_t ty = lg->type;
    const char *nm = t->names[c];
    if (n == 0) return 1;
    if (ty == AURA_T_NULL) {
        snprintf(why, wcap, "'%s' must be a non-null integer or exact decimal column to build an order book (it has "
                 "nulls). Store this table with aura.write() instead.", nm);
        return 0;
    }
    if (a->validity) {
        for (int64_t r = 0; r < n; r++)
            if (in_null(a, a->offset + r)) {
                snprintf(why, wcap, "'%s' must be a non-null integer or exact decimal column to build an order book (it has "
                         "nulls). Store this table with aura.write() instead.", nm);
                return 0;
            }
    }
    const uint8_t *base = (const uint8_t *)a->values;
    const int64_t off = a->offset;
    if (ty == AURA_T_UINT64) {
        for (int64_t r = 0; r < n; r++) {
            uint64_t u;
            memcpy(&u, base + 8 * (size_t)(off + r), 8);
            if (u >> 63) {
                snprintf(why, wcap, "'%s' holds uint64 values of 2**63 or more; order-book prices and quantities must "
                         "fit int64. Store this table with aura.write() instead.", nm);
                return 0;
            }
        }
    } else if (ty == AURA_T_FLOAT64 || ty == AURA_T_FLOAT32) {
        const uint8_t sc = t->plan[c].scale;
        for (int64_t r = 0; r < n; r++) {
            double x;
            if (ty == AURA_T_FLOAT64) memcpy(&x, base + 8 * (size_t)(off + r), 8);
            else { float f; memcpy(&f, base + 4 * (size_t)(off + r), 4); x = f; }
            if (x == 0 && signbit(x)) {
                snprintf(why, wcap, "'%s' holds -0.0 at row %lld; an order-book column stores exact decimals, which "
                         "have no negative zero. Replace it with 0.0, or store the table with aura.write() to keep it.",
                         nm, (long long)(row0 + r));
                return 0;
            }
        }
        const int64_t bad = ty == AURA_T_FLOAT64
            ? aura_f64_first_inexact((const double *)(const void *)(base + 8 * (size_t)off), NULL, n, sc)
            : aura_f32_first_inexact((const float *)(const void *)(base + 4 * (size_t)off), NULL, n, sc);
        if (bad >= 0) {
            double x;
            if (ty == AURA_T_FLOAT64) memcpy(&x, base + 8 * (size_t)(off + bad), 8);
            else { float f; memcpy(&f, base + 4 * (size_t)(off + bad), 4); x = f; }
            if (t->book_plan)
                snprintf(why, wcap, "'%s': %.17g is not exact at %u decimals, the scale of the saved plan; a book stores its "
                         "price and quantity exactly", nm, x, sc);
            else
                snprintf(why, wcap, "'%s': %.17g is not exact at %u decimals, the scale planned on the book's first rows; a book "
                         "written as its rows arrive plans its price and quantity scales on its first rows, so state the scale of "
                         "'%s' (the decimals of its finest value)", nm, x, sc, nm);
            return 0;
        }
    } else if (ty == AURA_T_DECIMAL && lg->dec_width > 8) {
        for (int64_t r = 0; r < n; r++) {
            int64_t lo, hi;
            if (!in_dec(base, off + r, lg->dec_width, &lo, &hi) || hi != (lo >> 63)) {
                snprintf(why, wcap, "'%s' holds a decimal beyond int64 at row %lld; order-book prices and quantities "
                         "must fit int64. Store this table with aura.write() instead.", nm, (long long)(row0 + r));
                return 0;
            }
        }
    }
    if (qty) {
        int64_t neg = 0;
        int z = *any_zero;
#define BG_Q_LOOP(T) { for (int64_t r = 0; r < n; r++) { T x; memcpy(&x, base + sizeof(T) * (size_t)(off + r), sizeof(T)); neg += x < 0; z |= (x == 0); } }
        switch (ty) {
        case AURA_T_FLOAT64: BG_Q_LOOP(double) break;
        case AURA_T_FLOAT32: BG_Q_LOOP(float) break;
        case AURA_T_INT8: BG_Q_LOOP(int8_t) break;
        case AURA_T_INT16: BG_Q_LOOP(int16_t) break;
        case AURA_T_INT32: case AURA_T_DATE32: case AURA_T_TIME32: BG_Q_LOOP(int32_t) break;
        case AURA_T_INT64: case AURA_T_TIMESTAMP: case AURA_T_DATE64: case AURA_T_TIME64: case AURA_T_DURATION: BG_Q_LOOP(int64_t) break;
        case AURA_T_DECIMAL:
            for (int64_t r = 0; r < n; r++) { int64_t lo, hi; in_dec(base, off + r, lg->dec_width, &lo, &hi); neg += hi < 0; z |= (!lo && !hi); }
            break;
        default: {
            const uint32_t wd = lt_width(lg);
            for (int64_t r = 0; r < n && !z; r++) z |= (in_int(base, off + r, wd, 0) == 0);
            break;
        }
        }
#undef BG_Q_LOOP
        if (neg) {
            snprintf(why, wcap, "'%s' has negative values; an order book needs quantities >= 0", nm);
            return 0;
        }
        *any_zero = z;
    }
    return 1;
}

/* sa: the rest of a batch, from its level row l0 on (a row in an error counts from the batch's first level row) */
static int book_grouped_check_arrays(const TypedIn *t, struct BookGrouped *bg, const AuraArrayIn *sa,
                                     int64_t n_msgs, int64_t n_lvls, int64_t l0) {
    char why[512] = "";
    if (bg->plain) return AURA_OK;
    if (bg->ts >= 0 && n_msgs > 0 && sa[bg->ts].validity) {
        for (int64_t m = 0; m < n_msgs; m++)
            if (in_null(&sa[bg->ts], sa[bg->ts].offset + m))
                return terr(AURA_ERR_TYPE, "time column '%s' must be a non-null number or timestamp", t->names[bg->ts]);
    }
    if (!book_grouped_check_num_arr(t, (uint32_t)bg->px, &sa[bg->px], n_lvls, l0, 0, &bg->any_zero, why,
                                    sizeof why))
        return terr(AURA_ERR_TYPE, "%s", why);
    if (!book_grouped_check_num_arr(t, (uint32_t)bg->qt, &sa[bg->qt], n_lvls, l0, 1, &bg->any_zero, why,
                                    sizeof why))
        return terr(AURA_ERR_TYPE, "%s", why);
    return AURA_OK;
}

/* Plan the grouped book from its staged sample (more: messages follow) and build w->schema */
static int book_grouped_plan(AuraWriter *w, int more) {
    TypedIn *t = w->typed;
    struct BookGrouped *bg = t->bg;
    const int64_t nm = bg->st_msgs, nl = bg->st_lvls;
    char why[512] = "";
    const int plain = bg->plain;
    if (!plain) {
        if (bg->ts >= 0 && st_has_null(t, (uint32_t)bg->ts, nm))
            return terr(AURA_ERR_TYPE, "time column '%s' must be a non-null number or timestamp", t->names[bg->ts]);
        if (!st_book_number_(t, (uint32_t)bg->px, nl, 0, why, sizeof why)) return terr(AURA_ERR_TYPE, "%s", why);
        if (!st_book_number_(t, (uint32_t)bg->qt, nl, 1, why, sizeof why)) return terr(AURA_ERR_TYPE, "%s", why);
        if (!bg->any_zero) bg->any_zero = st_any_zero(t, (uint32_t)bg->qt, nl);
    }
    int rc = AURA_OK;
    for (uint32_t c = 0; c < t->n && rc == AURA_OK; c++) {
        if ((int32_t)c == bg->px || (int32_t)c == bg->qt) {
            TPlan *pp = &t->plan[c];
            memset(pp, 0, sizeof *pp);
            pp->kind = AURA_KIND_INT64;
            pp->flags = (t->types[c].type == AURA_T_UINT8 || t->types[c].type == AURA_T_UINT16 ||
                         t->types[c].type == AURA_T_UINT32) ? AURA_COL_UNSIGNED : 0;
            if (t->types[c].type == AURA_T_DECIMAL) pp->scale = t->types[c].dec_scale;
            continue;
        }
        if (c < bg->n_msg) {
            rc = plan_column(t, c, nm, more, (int32_t)c == bg->ts);
            if (rc == AURA_OK && t->book_plan) rc = book_plan_scale(t, c, nm, (int32_t)c == bg->ts, more);
        } else {
            rc = plan_column(t, c, nl, more, 0);
            plan_level(t, c);
            if (plain) t->plan[c].domain = AURA_DOMAIN_NONE;
            if (rc == AURA_OK && t->book_plan) {
                rc = book_plan_scale(t, c, nl, 0, more);
                if (rc == AURA_OK) plan_level(t, c);
            }
        }
    }
    if (rc != AURA_OK) return rc;
    if (!plain && ((rc = plan_book_number(t, (uint32_t)bg->px, nl)) != AURA_OK ||
                   (rc = plan_book_number(t, (uint32_t)bg->qt, nl)) != AURA_OK))
        return rc;
    if (t->book_plan) {
        if ((rc = book_plan_scale(t, (uint32_t)bg->px, nl, 1, more)) != AURA_OK ||
            (rc = book_plan_scale(t, (uint32_t)bg->qt, nl, 1, more)) != AURA_OK)
            return rc;
    }
    if (!plain && bg->ts >= 0) t->plan[bg->ts].flags &= (uint8_t)~(AURA_COL_EXCEPTIONS | AURA_COL_NULLABLE);

    book_schema_init(w);
    AuraSchema *sc = &w->schema;
    uint32_t nb = 0;
    int idx;
    if (plain) { /* parent and child rows without a book: every column as the caller has it */
        sc->key_mode = AURA_KEY_NONE;
        sc->num_groups = bg->ngroups;
        sc->group_dirs[0] = sc->group_dirs[1] = 0; /* nothing says that the rows are in an order */
        if (bg->ngroups == 1) {
            memcpy(sc->group_names[0], "items", 6);
            memset(sc->group_names[1], 0, sizeof sc->group_names[1]);
        }
        for (uint32_t c = 0; c < t->n; c++) {
            if ((idx = book_add(w, c, c >= bg->n_msg, AURA_OP_AUTO, AURA_CTX_AUTO, AURA_NO_COLUMN, 0)) < 0) return idx;
            if ((int32_t)c == bg->ts) sc->ts_column = idx;
            bg->bc[nb++].caller = (int32_t)c;
        }
        goto columns_done;
    }
    if (bg->ts >= 0) {
        if ((idx = book_add(w, (uint32_t)bg->ts, 0, AURA_OP_STEP, AURA_CTX_NONE, AURA_NO_COLUMN,
                            AURA_ROLE_TIME | bg->found[0])) < 0) return idx;
        sc->ts_column = idx;
        sc->columns[idx].unit_domain = 1;
        sc->columns[idx].position = bg->pos[bg->ts];
        bg->bc[nb++].caller = bg->ts;
    }
    if (bg->snap >= 0) {
        if ((idx = book_add(w, (uint32_t)bg->snap, 0, AURA_OP_AUTO, AURA_CTX_AUTO, AURA_NO_COLUMN,
                            AURA_ROLE_SNAPSHOT | bg->found[1])) < 0) return idx;
        sc->columns[idx].position = bg->pos[bg->snap];
        bg->bc[nb++].caller = bg->snap;
    }
    if (bg->gap >= 0) {
        if ((idx = book_add(w, (uint32_t)bg->gap, 0, AURA_OP_AUTO, AURA_CTX_AUTO, AURA_NO_COLUMN, AURA_ROLE_GAP)) < 0)
            return idx;
        sc->columns[idx].position = bg->pos[bg->gap];
        bg->bc[nb++].caller = bg->gap;
    }
    if (t->book_plan) {
        for (uint32_t j = 0; j < t->book_plan->num_columns; j++) {
            for (uint32_t c = 0; c < bg->n_msg; c++) {
                if (t->saved_at[c] != j || (int32_t)c == bg->ts || (int32_t)c == bg->snap || (int32_t)c == bg->gap) continue;
                if ((idx = book_add(w, c, 0, AURA_OP_AUTO, AURA_CTX_AUTO, AURA_NO_COLUMN,
                                    t->role[c] == AURA_ROLE_MESSAGE ? AURA_ROLE_MESSAGE : 0)) < 0) return idx;
                sc->columns[idx].position = bg->pos[c];
                bg->bc[nb++].caller = (int32_t)c;
                break;
            }
        }
    } else {
        for (int pass = 0; pass < 2; pass++)
            for (uint32_t c = 0; c < bg->n_msg; c++) {
                if ((int32_t)c == bg->ts || (int32_t)c == bg->snap || (int32_t)c == bg->gap) continue;
                if (pass == 0 ? t->role[c] != AURA_ROLE_MESSAGE : t->role[c] == AURA_ROLE_MESSAGE) continue;
                if ((idx = book_add(w, c, 0, AURA_OP_AUTO, AURA_CTX_AUTO, AURA_NO_COLUMN,
                                    t->role[c] == AURA_ROLE_MESSAGE ? AURA_ROLE_MESSAGE : 0)) < 0) return idx;
                sc->columns[idx].position = bg->pos[c];
                bg->bc[nb++].caller = (int32_t)c;
            }
    }
    /* Pick unused positions for hidden columns (always completing a permutation of 0 .. npos - 1) */
    const uint32_t nhid = (uint32_t)(bg->snap >= 0 || bg->gap >= 0) + (uint32_t)(bg->gap >= 0);
    const uint32_t nd = bg->derived_side ? 1u : 0u;
    const uint32_t npos = t->n + nhid + nd;
    uint8_t *used_pos = (uint8_t *)calloc(npos ? npos : 1, 1);
    if (!used_pos) return terr(AURA_ERR_NOMEM, "out of memory");
    for (uint32_t c = 0; c < t->n; c++) if (bg->pos[c] < npos) used_pos[bg->pos[c]] = 1;
    if (bg->derived_side && bg->derived_side->position < npos) used_pos[bg->derived_side->position] = 1;
    const char *sname = bg->derived_side ? bg->derived_side->name : NULL;
    if (bg->snap >= 0 || bg->gap >= 0) {
        uint32_t hp = 0;
        while (hp < npos && used_pos[hp]) hp++;
        if (hp < npos) used_pos[hp] = 1;
        if ((idx = book_grouped_hidden(w, "_snapshot_start", AURA_COL_SNAP_CLEAR, AURA_ROLE_CLEAR, hp, sname)) < 0) {
            free(used_pos);
            return idx;
        }
        bg->bc[nb].caller = -1;
        bg->bc[nb++].extra = NULL;
    }
    if (bg->gap >= 0) {
        uint32_t hp = 0;
        while (hp < npos && used_pos[hp]) hp++;
        if (hp < npos) used_pos[hp] = 1;
        if ((idx = book_grouped_hidden(w, "_book_unknown", 0, AURA_ROLE_UNKNOWN, hp, sname)) < 0) {
            free(used_pos);
            return idx;
        }
        bg->bc[nb].caller = -1;
        bg->bc[nb++].extra = NULL;
    }
    free(used_pos);
    int pi = book_add(w, (uint32_t)bg->px, 1, AURA_OP_LADDER, AURA_CTX_DEPTH8, AURA_NO_COLUMN, AURA_ROLE_PRICE | bg->found[2]);
    if (pi < 0) return pi;
    sc->columns[pi].unit_domain = 2;
    sc->columns[pi].position = bg->pos[bg->px];
    bg->bc[nb++].caller = bg->px;
    if ((idx = book_add(w, (uint32_t)bg->qt, 1, AURA_OP_STATE, AURA_CTX_DEPTH8, (uint16_t)pi, AURA_ROLE_QTY | bg->found[3])) < 0)
        return idx;
    sc->columns[idx].unit_domain = 3;
    sc->columns[idx].position = bg->pos[bg->qt];
    bg->bc[nb++].caller = bg->qt;
    if (t->book_plan) {
        for (uint32_t j = 0; j < t->book_plan->num_columns; j++) {
            for (uint32_t c = bg->n_msg; c < t->n; c++) {
                if (t->saved_at[c] != j || (int32_t)c == bg->px || (int32_t)c == bg->qt) continue;
                if ((idx = book_add(w, c, 1, AURA_OP_AUTO, AURA_CTX_AUTO, AURA_NO_COLUMN,
                                    t->role[c] == AURA_ROLE_LEVEL ? AURA_ROLE_LEVEL : 0)) < 0) return idx;
                sc->columns[idx].position = bg->pos[c];
                bg->bc[nb++].caller = (int32_t)c;
                break;
            }
        }
    } else {
        for (uint32_t c = bg->n_msg; c < t->n; c++) {
            if ((int32_t)c == bg->px || (int32_t)c == bg->qt) continue;
            if ((idx = book_add(w, c, 1, AURA_OP_AUTO, AURA_CTX_AUTO, AURA_NO_COLUMN,
                                t->role[c] == AURA_ROLE_LEVEL ? AURA_ROLE_LEVEL : 0)) < 0) return idx;
            sc->columns[idx].position = bg->pos[c];
            bg->bc[nb++].caller = (int32_t)c;
        }
    }
columns_done:
    if (bg->derived_side) {
        w->derived = (AuraDerived *)malloc(sizeof(AuraDerived));
        if (!w->derived) return terr(AURA_ERR_NOMEM, "out of memory");
        *w->derived = *bg->derived_side;
        sc->num_derived = 1;
        sc->book_flags = (uint8_t)((t->none_snapshot ? AURA_BOOK_NO_SNAPSHOT : 0) |
                                   ((t->flags & AURA_W_NO_TIME) ? AURA_BOOK_NO_TIME : 0));
    } else {
        sc->num_derived = 0;
        sc->book_flags = 0;
    }
    book_plan_marks(t, sc, w->derived);
    if (t->book_plan && (rc = book_plan_coding(t, sc)) != AURA_OK) return rc;
    rc = validate_schema(sc);
    if (rc == AURA_OK) rc = validate_derived(sc, w->derived, sc->num_derived);
    if (rc != AURA_OK && t->book_plan) return terr(rc, "the saved plan of an order book: %s", g_last_error);
    if (rc != AURA_OK) return terr(rc, "internal error: the book's columns do not form a valid schema");
    for (uint32_t k = 0; k < t->nmeta && rc == AURA_OK; k++) {
        rc = aura_writer_set_meta(w, t->meta[k].key, t->meta[k].value, t->meta[k].value_len);
        if (rc != AURA_OK) rc = terr(rc, "metadata key '%s' cannot be stored", t->meta[k].key);
    }
    if (rc != AURA_OK) return rc;
    t->book = 1;
    t->planned = 1;
    return AURA_OK;
}

/* Feed `m` messages and their levels directly from AuraArrayIn[0 .. t->n) into the container writer in
   BOOK_CHUNK-block slices, computing clear/unknown flags across batches. */
static int book_grouped_feed_arrays(AuraWriter *w, const AuraArrayIn *sa, int64_t m, const int64_t *bids,
                                    const int64_t *asks, int stream) {
    if (m <= 0) return AURA_OK;
    TypedIn *t = w->typed;
    struct BookGrouped *bg = t->bg;
    const AuraSchema *sc = &w->schema;
    const int32_t ts = bg->ts, snap = bg->snap, gap = bg->gap;
    uint8_t *clear = NULL, *unknown = NULL;
    AuraColIn *cin = (AuraColIn *)calloc(sc->num_columns, sizeof(AuraColIn));
    if (!cin) return terr(AURA_ERR_NOMEM, "out of memory");
    if (snap >= 0 || gap >= 0) clear = (uint8_t *)calloc((size_t)m, 1);
    if (gap >= 0) unknown = (uint8_t *)calloc((size_t)m, 1);
    if (((snap >= 0 || gap >= 0) && !clear) || (gap >= 0 && !unknown)) {
        free(clear); free(unknown); free(cin);
        return terr(AURA_ERR_NOMEM, "out of memory");
    }
    const uint32_t tw = ts >= 0 ? lt_width(&t->types[ts]) : 0;
    const uint8_t *ts_base = ts >= 0 ? (const uint8_t *)sa[ts].values : NULL;
    const int64_t ts_off = ts >= 0 ? sa[ts].offset : 0;
    uint8_t fed_unk = bg->unk;
    int empty = 0;
    for (int64_t k = 0; k < m; k++) empty |= (bids[k] == 0 && asks[k] == 0);
    if (snap >= 0 || gap >= 0) {
        const AuraArrayIn *sa_s = snap >= 0 ? &sa[snap] : NULL;
        const AuraArrayIn *sa_g = gap >= 0 ? &sa[gap] : NULL;
        for (int64_t k = 0; k < m; k++) {
            const int on = sa_s && !in_null(sa_s, sa_s->offset + k) && in_bool(sa_s, sa_s->offset + k);
            const int g = sa_g && !in_null(sa_g, sa_g->offset + k) && in_bool(sa_g, sa_g->offset + k);
            int prev, same;
            if (k == 0) {
                prev = bg->fed && bg->last_on;
                same = ts < 0 || (bg->fed && !memcmp(bg->last_ts, ts_base + (size_t)(ts_off + k) * tw, tw));
            } else {
                prev = sa_s && !in_null(sa_s, sa_s->offset + k - 1) && in_bool(sa_s, sa_s->offset + k - 1);
                same = ts < 0 || !memcmp(ts_base + (size_t)(ts_off + k - 1) * tw,
                                         ts_base + (size_t)(ts_off + k) * tw, tw);
            }
            clear[k] = (uint8_t)((on && !(prev && same)) || g);
            if (on) fed_unk = 0;
            else if (g) fed_unk = 1;
            if (unknown) unknown[k] = fed_unk;
        }
    }
    const uint8_t fed_on = (uint8_t)(snap >= 0 && !in_null(&sa[snap], sa[snap].offset + m - 1) &&
                                     in_bool(&sa[snap], sa[snap].offset + m - 1));
    uint8_t fed_ts[8] = {0};
    if (ts >= 0) memcpy(fed_ts, ts_base + (size_t)(ts_off + m - 1) * tw, tw);
    book_set_extras(w, bg->bc, clear, unknown);

    const int64_t *gc[2] = {bids, asks};
    int rc = AURA_OK;
    int64_t m0 = 0, c0 = 0;
    while (m0 < m && rc == AURA_OK) {
        int64_t m1 = m0, c1 = c0;
        const int max_b = (!w->hints_ready) ? (BOOK_CHUNK + 1) : BOOK_CHUNK;
        for (int b = 0; b < max_b && m1 < m; b++) {
            int64_t bp, bcn;
            block_extent(sc, m, gc, m1, &bp, &bcn);
            if (b > 0 && c1 - c0 + bcn > (INT64_C(4) << 20)) break;
            m1 += bp;
            c1 += bcn;
        }
        const int64_t nm = m1 - m0, nc = c1 - c0;
        if ((rc = cv_reserve(t, sc->num_columns, nm > nc ? nm : nc)) != AURA_OK) { rc = terr(rc, "out of memory"); break; }
        memset(cin, 0, sizeof(AuraColIn) * sc->num_columns);
        for (uint32_t j = 0; j < sc->num_columns && rc == AURA_OK; j++) {
            const AuraColumn *col = &sc->columns[j];
            if (bg->bc[j].caller < 0) {
                if ((rc = cv_ensure_buf(t, j, (size_t)(nm ? nm : 1))) != AURA_OK) { rc = terr(rc, "out of memory"); break; }
                uint8_t *o = (uint8_t *)t->cv_buf[j];
                memcpy(o, bg->bc[j].extra + m0, (size_t)nm);
                cin[j].data = o;
                continue;
            }
            const uint32_t c = (uint32_t)bg->bc[j].caller;
            const int64_t at = col->axis ? c0 : m0;
            const int64_t cnt = col->axis ? nc : nm;
            if (book_array_direct(&sa[c], col, &t->types[c])) {
                cin[j].data = cnt > 0 ? (const uint8_t *)sa[c].values + 8 * (size_t)(sa[c].offset + at) : NULL;
                cin[j].input_is_f64 = col->phys_kind == AURA_KIND_FLOAT64 && col->scale != 255;
            } else {
                rc = convert_column(w, j, &sa[c], &t->types[c], t->names[c], sa[c].offset + at, cnt, at, cin);
            }
        }
        if (rc != AURA_OK) break;
        const int64_t *g[2] = {bids + m0, asks + m0};
        w->batch_ends_block = !stream && m1 < m;
        rc = aura_writer_write_batch(w, nm, nc, g, cin);
        w->batch_ends_block = 0;
        if (rc != AURA_OK) { rc = coding_err(rc, "cannot code the book"); break; }
        m0 = m1;
        c0 = c1;
    }
    if (rc == AURA_OK) {
        if (empty && bg->derived_side) w->schema.book_flags |= AURA_BOOK_EMPTY_ROWS;
        bg->last_on = fed_on;
        if (ts >= 0) memcpy(bg->last_ts, fed_ts, tw);
        bg->unk = fed_unk;
        bg->fed = 1;
    }
    free(clear);
    free(unknown);
    free(cin);
    return rc;
}

static int book_grouped_flush_staged(AuraWriter *w, int stream) {
    TypedIn *t = w->typed;
    struct BookGrouped *bg = t->bg;
    int rc = AURA_OK;
    if (bg->st_msgs > 0) {
        AuraArrayIn *sa = (AuraArrayIn *)calloc(t->n, sizeof(AuraArrayIn));
        if (!sa) return terr(AURA_ERR_NOMEM, "out of memory");
        tstage_arrays(t, sa);
        rc = book_grouped_feed_arrays(w, sa, bg->st_msgs, bg->gc[0], bg->gc[1], stream);
        free(sa);
    }
    for (uint32_t i = 0; i < t->n; i++) tstage_free(&t->st[i]);
    free(bg->gc[0]); bg->gc[0] = NULL;
    free(bg->gc[1]); bg->gc[1] = NULL;
    bg->gcap = 0;
    bg->st_msgs = 0;
    bg->st_lvls = 0;
    return rc;
}

static int book_grouped_finish(AuraWriter *w) {
    TypedIn *t = w->typed;
    struct BookGrouped *bg = t->bg;
    int rc;
    if (!t->planned) {
        if ((rc = book_grouped_plan(w, 0)) != AURA_OK) return rc;
        if ((rc = book_grouped_flush_staged(w, 0)) != AURA_OK) return rc;
    }
    if (!bg->plain && bg->snap < 0 && !bg->any_zero && bg->fed)
        snprintf(w->book_note, sizeof w->book_note, "no row removes a level (no quantity is 0)");
    return AURA_OK;
}

/* Match incoming named columns of one axis against stored caller columns [lo, hi), filling `in` and `fill` */
static int book_grouped_match_axis(const TypedIn *t, const char *axis_name, uint32_t lo, uint32_t hi,
                                   const AuraColumnSpec *columns, const AuraArrayIn *arrays, uint32_t ncolumns,
                                   int64_t rows, AuraArrayIn *in, void **fill) {
    const uint32_t want = hi - lo;
    uint32_t *at = (uint32_t *)malloc(sizeof(uint32_t) * (want ? want : 1));
    uint8_t *seen = (uint8_t *)calloc(want ? want : 1, 1);
    int rc = at && seen ? AURA_OK : terr(AURA_ERR_NOMEM, "out of memory");
    char extra[512] = "", missing[512] = "";
    size_t ne = 0, nm = 0;
    for (uint32_t k = 0; rc == AURA_OK && k < ncolumns; k++) {
        const char *name = columns[k].name ? columns[k].name : "";
        uint32_t i = lo;
        while (i < hi && strcmp(t->names[i], name)) i++;
        if (i == hi || seen[i - lo]) {
            if (i < hi) { rc = terr(AURA_ERR_TYPE, "the batch has %s column '%s' twice", axis_name, name); break; }
            if (ne < sizeof extra) ne += (size_t)snprintf(extra + ne, sizeof extra - ne, "%s'%s'", ne ? ", " : "", name);
            continue;
        }
        seen[i - lo] = 1;
        at[i - lo] = k;
    }
    for (uint32_t i = lo; rc == AURA_OK && i < hi; i++)
        if (!seen[i - lo] && nm < sizeof missing)
            nm += (size_t)snprintf(missing + nm, sizeof missing - nm, "%s'%s'", nm ? ", " : "", t->names[i]);
    if (rc == AURA_OK && (ne || nm))
        rc = terr(AURA_ERR_TYPE, "every batch must have the same %s columns as the file%s%s%s%s%s%s", axis_name,
                  nm ? "; missing: [" : "", missing, nm ? "]" : "", ne ? "; unexpected: [" : "", extra, ne ? "]" : "");
    for (uint32_t i = lo; rc == AURA_OK && i < hi; i++) {
        const AuraColumnSpec *c = &columns[at[i - lo]];
        in[i] = arrays[at[i - lo]];
        if (c->type.type == AURA_T_NULL && t->types[i].type != AURA_T_NULL) {
            const AuraLogical *ty = &t->types[i];
            size_t nb = (size_t)(rows ? rows : 1);
            memset(&in[i], 0, sizeof in[i]);
            fill[2 * i] = malloc(nb);
            if (lt_offsets(ty->type)) fill[2 * i + 1] = calloc(nb + 1, 8);
            else fill[2 * i + 1] = calloc(nb, lt_width(ty) ? lt_width(ty) : 1);
            if (!fill[2 * i] || !fill[2 * i + 1]) { rc = terr(AURA_ERR_NOMEM, "out of memory"); break; }
            memset(fill[2 * i], 1, nb);
            in[i].validity = (const uint8_t *)fill[2 * i];
            in[i].flags = AURA_IN_NULL_BYTES | (ty->type == AURA_T_BOOL ? AURA_IN_BOOL_BYTES : 0);
            if (lt_offsets(ty->type)) { in[i].offsets = fill[2 * i + 1]; in[i].flags |= AURA_IN_OFFSETS64; }
            else in[i].values = fill[2 * i + 1];
        } else if (!same_logical(&c->type, &t->types[i])) {
            char got[96], want_t[96];
            type_text(&c->type, got, sizeof got);
            type_text(&t->types[i], want_t, sizeof want_t);
            rc = terr(AURA_ERR_TYPE, "column '%s': this batch has type %s but the file was created with %s; every "
                      "batch must use the same column types", t->names[i], got, want_t);
        }
    }
    free(seen);
    free(at);
    return rc;
}

int aura_writer_write_book_grouped(AuraWriter *w, const AuraColumnSpec *msg_cols, const AuraArrayIn *msg_arr,
                                   uint32_t n_msg, int64_t n_msgs, const int64_t *bids, const int64_t *asks,
                                   const AuraColumnSpec *lvl_cols, const AuraArrayIn *lvl_arr, uint32_t n_lvl,
                                   int64_t n_lvls) {
    g_last_error[0] = 0;
    if (!w || !w->typed) return terr(AURA_ERR_ARGS, "not a writer from aura_writer_open");
    if (w->finished) return terr(AURA_ERR_ARGS, "this writer is already finished");
    if (w->failed) return terr(w->failed, "an earlier write failed; the writer is unusable");
    if (n_msgs < 0 || n_lvls < 0)
        return terr(AURA_ERR_ARGS, "aura_writer_write_book_grouped: negative message or level row count");
    if ((n_msg && (!msg_cols || !msg_arr)) || (n_lvl && (!lvl_cols || !lvl_arr)))
        return terr(AURA_ERR_ARGS, "aura_writer_write_book_grouped: missing column specs or arrays");
    TypedIn *t = w->typed;
    const int plain = t->grouped ? t->bg->plain : !(t->flags & AURA_W_BOOK) && !t->saved;
    if (n_msgs > 0 && (!bids || (!asks && !plain)))
        return terr(AURA_ERR_ARGS, "aura_writer_write_book_grouped: bids and asks count arrays are required");
    if (t->grouped && plain && n_msgs > 0 && (asks != NULL) != (t->bg->ngroups == 2))
        return terr(AURA_ERR_ARGS, "every batch of a grouped write must have the same groups as the first");
    if (!t->grouped && t->n > 0)
        return terr(AURA_ERR_ARGS, "cannot mix flat and grouped writes on the same writer");
    if (!t->grouped && !plain && !(t->flags & AURA_W_BOOK) &&
        !(t->saved->key_mode == AURA_KEY_GROUP_PRICE && t->saved->num_groups == 2))
        return terr(AURA_ERR_ARGS, "a grouped write takes a saved plan of an order book only");
    if (!t->grouped && (t->flags & AURA_W_FOLD_SNAPSHOTS) && !t->saved)
        return terr(AURA_ERR_ARGS, "grouped book writes cannot be combined with AURA_W_FOLD_SNAPSHOTS");

    /* Validate bids and asks counts before modifying writer state */
    int64_t sum = 0;
    for (int64_t m = 0; m < n_msgs; m++) {
        const int64_t nb = bids[m], na = asks ? asks[m] : 0;
        if (nb < 0 || na < 0)
            return terr(AURA_ERR_ARGS, "message %lld has a negative level count (bids=%lld, asks=%lld)",
                        (long long)m, (long long)nb, (long long)na);
        if (nb > AURA_MAX_MSG_LEVELS || na > AURA_MAX_MSG_LEVELS || nb + na > AURA_MAX_MSG_LEVELS)
            return terr(AURA_ERR_ARGS, "message %lld holds more than %lld level rows",
                        (long long)m, (long long)AURA_MAX_MSG_LEVELS);
        if (nb + na > INT64_MAX - sum)
            return terr(AURA_ERR_ARGS, "level counts overflow int64");
        sum += nb + na;
    }
    if (sum != n_lvls)
        return terr(AURA_ERR_ARGS, "bids and asks counts add up to %lld levels, but levels has %lld rows",
                    (long long)sum, (long long)n_lvls);

    int rc = AURA_OK;
    int first = !t->n;
    if (first) {
        rc = book_grouped_set_columns(t, msg_cols, n_msg, lvl_cols, n_lvl);
        if (rc != AURA_OK) return (w->failed = rc);
        t->bg->ngroups = asks ? 2 : 1;
    }
    struct BookGrouped *bg = t->bg;
    int64_t *zeros = NULL; /* the asks of a plain table with one group */
    if (!asks) {
        zeros = (int64_t *)calloc((size_t)(n_msgs ? n_msgs : 1), sizeof(int64_t));
        if (!zeros) return terr(AURA_ERR_NOMEM, "out of memory");
        asks = zeros;
    }
    AuraArrayIn *in = (AuraArrayIn *)calloc(t->n, sizeof(AuraArrayIn));
    AuraArrayIn *slice = (AuraArrayIn *)calloc(t->n, sizeof(AuraArrayIn));
    void **fill = (void **)calloc(2 * (size_t)t->n, sizeof(void *));
    if (!in || !slice || !fill) {
        free(in); free(slice); free(fill); free(zeros);
        return terr(AURA_ERR_NOMEM, "out of memory");
    }
    if (first) {
        for (uint32_t i = 0; i < n_msg; i++) in[i] = msg_arr[i];
        for (uint32_t i = 0; i < n_lvl; i++) in[n_msg + i] = lvl_arr[i];
    } else {
        rc = book_grouped_match_axis(t, "message", 0, bg->n_msg, msg_cols, msg_arr, n_msg, n_msgs, in, fill);
        if (rc == AURA_OK)
            rc = book_grouped_match_axis(t, "level", bg->n_msg, t->n, lvl_cols, lvl_arr, n_lvl, n_lvls, in, fill);
    }
    for (uint32_t i = 0; rc == AURA_OK && i < t->n; i++)
        rc = typed_check_col(t, i, &in[i], i < bg->n_msg ? n_msgs : n_lvls);
    if (rc != AURA_OK) goto cleanup;

    t->wrote = 1;
    if (n_msgs == 0) goto cleanup;

    const int64_t S = guess_rows(t, INT64_MAX);
    int64_t m = 0, l = 0;
    while (m < n_msgs && rc == AURA_OK) {
        if (!t->planned) {
            int64_t take_m = 0, take_l = 0;
            int64_t text = staged_text(t, 0, bg->n_msg, bg->st_msgs) + staged_text(t, bg->n_msg, t->n, bg->st_lvls);
            while (m + take_m < n_msgs && bg->st_msgs + take_m < S && bg->st_lvls + take_l < S && text < w->text_mem) {
                const int64_t nl = bids[m + take_m] + asks[m + take_m];
                text += text_bytes(t, 0, bg->n_msg, in, m + take_m, 1);
                text += text_bytes(t, bg->n_msg, t->n, in, l + take_l, nl);
                take_l += nl;
                take_m++;
            }
            if (take_m > 0) {
                int64_t ng = bg->gcap;
                if (grow((void **)&bg->gc[0], &ng, bg->st_msgs + take_m, sizeof(int64_t)) != AURA_OK) {
                    rc = terr(AURA_ERR_NOMEM, "out of memory");
                    break;
                }
                int64_t ng1 = bg->gcap;
                if (grow((void **)&bg->gc[1], &ng1, bg->st_msgs + take_m, sizeof(int64_t)) != AURA_OK) {
                    rc = terr(AURA_ERR_NOMEM, "out of memory");
                    break;
                }
                bg->gcap = ng < ng1 ? ng : ng1;
                memcpy(bg->gc[0] + bg->st_msgs, bids + m, sizeof(int64_t) * (size_t)take_m);
                memcpy(bg->gc[1] + bg->st_msgs, asks + m, sizeof(int64_t) * (size_t)take_m);
                for (uint32_t i = 0; i < bg->n_msg && rc == AURA_OK; i++)
                    if (tstage_append_col(t, i, &in[i], bg->st_msgs, m, take_m) != AURA_OK)
                        rc = terr(AURA_ERR_NOMEM, "out of memory");
                for (uint32_t i = bg->n_msg; i < t->n && rc == AURA_OK; i++)
                    if (tstage_append_col(t, i, &in[i], bg->st_lvls, l, take_l) != AURA_OK)
                        rc = terr(AURA_ERR_NOMEM, "out of memory");
                if (rc != AURA_OK) break;
                bg->st_msgs += take_m;
                bg->st_lvls += take_l;
                m += take_m;
                l += take_l;
            }
            if (m == n_msgs) break; /* wait for more messages beyond the sample, or finish */
            rc = book_grouped_plan(w, 1);
            if (rc == AURA_OK) rc = book_grouped_flush_staged(w, 1);
            if (rc != AURA_OK) break;
        }
        const int64_t rem_m = n_msgs - m, rem_l = n_lvls - l;
        for (uint32_t i = 0; i < t->n; i++) {
            slice[i] = in[i];
            slice[i].offset += i < bg->n_msg ? m : l;
        }
        rc = book_grouped_check_arrays(t, bg, slice, rem_m, rem_l, l);
        if (rc == AURA_OK) rc = book_grouped_feed_arrays(w, slice, rem_m, bids + m, asks + m, 1);
        m = n_msgs;
        l = n_lvls;
    }
    if (rc != AURA_OK) w->failed = rc;
cleanup:
    for (uint32_t k = 0; k < 2 * t->n; k++) free(fill[k]);
    free(fill);
    free(slice);
    free(in);
    free(zeros);
    return rc;
}
