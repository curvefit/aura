/* aura_duckdb.c: Pure C11 DuckDB C Extension wrapping dist/aura.c (Aura Format 1.0).
 *
 * Table functions exposed:
 *   - read_aura(path_or_glob [, start=VARCHAR, end=VARCHAR, where=VARCHAR, verify_crc=BOOLEAN])
 *       Full projection pushdown, block-level time-range pushdown (start/end), and equality
 *       filter pushdown (where='col=val1|val2,col2=val3').
 *   - read_aura_book(path_or_glob [, depth=BIGINT, start=VARCHAR, end=VARCHAR, as_ticks=BOOLEAN,
 *                    verify_crc=BOOLEAN])
 *       Materializes top-K L2 order book snapshots per message as fixed-size ARRAY columns
 *       (ts, bid_px, bid_qty, ask_px, ask_qty) with projection and time-range pushdown.
 */

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <glob.h>
#endif

#include "aura.h"

#if defined(AURA_DUCKDB_MOCK)
#include "aura_duckdb_shim.h"
#else
#include "duckdb_extension.h"
#endif

DUCKDB_EXTENSION_EXTERN

/* ---- Small utilities ------------------------------------------------------------------ */

static char *aura_strdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    char *p = (char *)malloc(n + 1);
    if (p) memcpy(p, s, n + 1);
    return p;
}

typedef struct {
    char  **paths;
    size_t  count;
    size_t  cap;
} PathList;

static void path_list_free(PathList *pl) {
    if (!pl) return;
    for (size_t i = 0; i < pl->count; i++) free(pl->paths[i]);
    free(pl->paths);
    pl->paths = NULL;
    pl->count = pl->cap = 0;
}

static int path_list_push(PathList *pl, const char *p) {
    if (pl->count == pl->cap) {
        size_t nc = pl->cap ? pl->cap * 2 : 8;
        char **np = (char **)realloc(pl->paths, nc * sizeof(char *));
        if (!np) return -1;
        pl->paths = np;
        pl->cap = nc;
    }
    pl->paths[pl->count] = aura_strdup(p);
    if (!pl->paths[pl->count]) return -1;
    pl->count++;
    return 0;
}

static int cmp_str_ptr(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

static int expand_glob_paths(const char *pattern, PathList *out, char *err_buf, size_t err_cap) {
    memset(out, 0, sizeof(*out));
    if (!pattern || !pattern[0]) {
        snprintf(err_buf, err_cap, "read_aura: path cannot be empty");
        return -1;
    }
    int has_glob = strpbrk(pattern, "*?[") != NULL;
    if (!has_glob) {
        if (path_list_push(out, pattern) != 0) {
            snprintf(err_buf, err_cap, "read_aura: out of memory");
            return -1;
        }
        return 0;
    }
#if defined(_WIN32)
    /* Extract directory prefix before last '/' or '\\'. */
    const char *sep = strrchr(pattern, '/');
    const char *bsep = strrchr(pattern, '\\');
    if (bsep && (!sep || bsep > sep)) sep = bsep;
    size_t dlen = sep ? (size_t)(sep - pattern + 1) : 0;

    int wn = MultiByteToWideChar(CP_UTF8, 0, pattern, -1, NULL, 0);
    if (wn <= 0) {
        snprintf(err_buf, err_cap, "read_aura: invalid UTF-8 pattern");
        return -1;
    }
    wchar_t *wpat = (wchar_t *)malloc((size_t)wn * sizeof(wchar_t));
    if (!wpat) return -1;
    MultiByteToWideChar(CP_UTF8, 0, pattern, -1, wpat, wn);

    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(wpat, &fd);
    free(wpat);
    if (h == INVALID_HANDLE_VALUE) {
        snprintf(err_buf, err_cap, "read_aura: no files matched '%s'", pattern);
        return -1;
    }
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        int fn = WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, NULL, 0, NULL, NULL);
        if (fn <= 0) continue;
        char *full = (char *)malloc(dlen + (size_t)fn + 1);
        if (!full) { FindClose(h); path_list_free(out); return -1; }
        if (dlen) memcpy(full, pattern, dlen);
        WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, full + dlen, fn, NULL, NULL);
        if (path_list_push(out, full) != 0) { free(full); FindClose(h); path_list_free(out); return -1; }
        free(full);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (out->count == 0) {
        snprintf(err_buf, err_cap, "read_aura: no files matched '%s'", pattern);
        return -1;
    }
    qsort(out->paths, out->count, sizeof(char *), cmp_str_ptr);
    return 0;
#else
    glob_t g;
    memset(&g, 0, sizeof(g));
    int rc = glob(pattern, GLOB_NOSORT, NULL, &g);
    if (rc != 0 || g.gl_pathc == 0) {
        globfree(&g);
        snprintf(err_buf, err_cap, "read_aura: no files matched '%s'", pattern);
        return -1;
    }
    for (size_t i = 0; i < (size_t)g.gl_pathc; i++) {
        if (path_list_push(out, g.gl_pathv[i]) != 0) {
            globfree(&g);
            path_list_free(out);
            snprintf(err_buf, err_cap, "read_aura: out of memory");
            return -1;
        }
    }
    globfree(&g);
    qsort(out->paths, out->count, sizeof(char *), cmp_str_ptr);
    return 0;
#endif
}

/* ---- AuraLogical -> DuckDB logical type mapping --------------------------------------- */

/* Width of the DuckDB DECIMAL for a decimal column: its precision, or its scale when that is larger (DuckDB has no
   scale above the width). 0: above 38, which DuckDB does not have; the column is a DOUBLE. */
static uint8_t decimal_width(const AuraLogical *lg) {
    uint8_t w = lg->dec_precision > lg->dec_scale ? lg->dec_precision : lg->dec_scale;
    return w <= 38 ? w : 0;
}

static duckdb_logical_type aura_logical_to_duckdb(const AuraLogical *lg) {
    switch (lg->type) {
        case AURA_T_BOOL:      return duckdb_create_logical_type(DUCKDB_TYPE_BOOLEAN);
        case AURA_T_INT8:      return duckdb_create_logical_type(DUCKDB_TYPE_TINYINT);
        case AURA_T_INT16:     return duckdb_create_logical_type(DUCKDB_TYPE_SMALLINT);
        case AURA_T_INT32:     return duckdb_create_logical_type(DUCKDB_TYPE_INTEGER);
        case AURA_T_INT64:     return duckdb_create_logical_type(DUCKDB_TYPE_BIGINT);
        case AURA_T_UINT8:     return duckdb_create_logical_type(DUCKDB_TYPE_UTINYINT);
        case AURA_T_UINT16:    return duckdb_create_logical_type(DUCKDB_TYPE_USMALLINT);
        case AURA_T_UINT32:    return duckdb_create_logical_type(DUCKDB_TYPE_UINTEGER);
        case AURA_T_UINT64:    return duckdb_create_logical_type(DUCKDB_TYPE_UBIGINT);
        case AURA_T_FLOAT32:   return duckdb_create_logical_type(DUCKDB_TYPE_FLOAT);
        case AURA_T_FLOAT64:   return duckdb_create_logical_type(DUCKDB_TYPE_DOUBLE);
        case AURA_T_FLOAT16:   return duckdb_create_logical_type(DUCKDB_TYPE_DOUBLE);
        case AURA_T_DATE32:    return duckdb_create_logical_type(DUCKDB_TYPE_DATE);
        case AURA_T_DATE64:    return duckdb_create_logical_type(DUCKDB_TYPE_TIMESTAMP_MS);
        case AURA_T_TIME32:
        case AURA_T_TIME64:    return duckdb_create_logical_type(DUCKDB_TYPE_TIME);
        case AURA_T_DURATION:  return duckdb_create_logical_type(DUCKDB_TYPE_BIGINT);
        case AURA_T_TIMESTAMP:
            if (lg->tz[0] != '\0') return duckdb_create_logical_type(DUCKDB_TYPE_TIMESTAMP_TZ);
            switch (lg->unit) {
                case AURA_UNIT_S:  return duckdb_create_logical_type(DUCKDB_TYPE_TIMESTAMP_S);
                case AURA_UNIT_MS: return duckdb_create_logical_type(DUCKDB_TYPE_TIMESTAMP_MS);
                case AURA_UNIT_US: return duckdb_create_logical_type(DUCKDB_TYPE_TIMESTAMP);
                case AURA_UNIT_NS: return duckdb_create_logical_type(DUCKDB_TYPE_TIMESTAMP_NS);
                default:           return duckdb_create_logical_type(DUCKDB_TYPE_TIMESTAMP);
            }
        case AURA_T_DECIMAL:
            if (decimal_width(lg))
                return duckdb_create_decimal_type(decimal_width(lg), lg->dec_scale);
            return duckdb_create_logical_type(DUCKDB_TYPE_DOUBLE);
        case AURA_T_STRING:       return duckdb_create_logical_type(DUCKDB_TYPE_VARCHAR);
        case AURA_T_BINARY:
        case AURA_T_FIXED_BINARY:
        case AURA_T_UUID:         return duckdb_create_logical_type(DUCKDB_TYPE_BLOB);
        case AURA_T_NULL:
        default:                  return duckdb_create_logical_type(DUCKDB_TYPE_VARCHAR);
    }
}

/* ---- Parsing start/end bounds and simple `where` pushdown string ---------------------- */

static void parse_time_bound_str(const char *s, AuraValue *out) {
    memset(out, 0, sizeof(*out));
    if (!s || !s[0]) { out->kind = AURA_V_NONE; return; }
    char *endp = NULL;
    errno = 0;
    long long iv = strtoll(s, &endp, 10);
    if (errno == 0 && endp && *endp == '\0') {
        out->kind = AURA_V_INT;
        out->i = (int64_t)iv;
        return;
    }
    out->kind = AURA_V_TEXT;
    out->text = s;
    out->len = (int64_t)strlen(s);
}

typedef struct {
    char         *col_name;
    AuraValue    *vals;
    char        **val_strs;
    uint32_t      nvals;
} ParsedPred;

typedef struct {
    ParsedPred    *items;
    AuraPredicate *c_preds;
    uint32_t       count;
} PredSet;

static void pred_set_free(PredSet *ps) {
    if (!ps) return;
    for (uint32_t i = 0; i < ps->count; i++) {
        free(ps->items[i].col_name);
        for (uint32_t j = 0; j < ps->items[i].nvals; j++) free(ps->items[i].val_strs[j]);
        free(ps->items[i].val_strs);
        free(ps->items[i].vals);
    }
    free(ps->items);
    free(ps->c_preds);
    memset(ps, 0, sizeof(*ps));
}

/* Lookup AuraLogical type for a column name in an open AuraFile. */
static int find_col_logical(const AuraFile *f, const char *name, AuraLogical *out) {
    const AuraSchema *s = aura_file_schema(f);
    for (uint32_t i = 0; i < s->num_columns; i++) {
        if (strcmp(s->columns[i].name, name) == 0) {
            *out = s->columns[i].logical;
            return 1;
        }
    }
    for (uint32_t k = 0; k < s->num_derived; k++) {
        const AuraDerived *d = aura_file_derived(f, k);
        if (d && strcmp(d->name, name) == 0) {
            *out = d->logical;
            return 1;
        }
    }
    return 0;
}

static void parse_pred_value(const AuraLogical *lg, const char *tok, AuraValue *out) {
    memset(out, 0, sizeof(*out));
    if (strcmp(tok, "NULL") == 0 || strcmp(tok, "null") == 0) {
        out->kind = AURA_V_NULL;
        return;
    }
    switch (lg->type) {
        case AURA_T_BOOL:
            out->kind = AURA_V_BOOL;
            out->i = (strcmp(tok, "true") == 0 || strcmp(tok, "TRUE") == 0 || strcmp(tok, "1") == 0) ? 1 : 0;
            return;
        case AURA_T_INT8: case AURA_T_INT16: case AURA_T_INT32: case AURA_T_INT64:
            out->kind = AURA_V_INT;
            out->i = (int64_t)strtoll(tok, NULL, 10);
            return;
        case AURA_T_UINT8: case AURA_T_UINT16: case AURA_T_UINT32: case AURA_T_UINT64:
            out->kind = AURA_V_UINT;
            out->u = (uint64_t)strtoull(tok, NULL, 10);
            return;
        case AURA_T_FLOAT16: case AURA_T_FLOAT32: case AURA_T_FLOAT64:
            out->kind = AURA_V_FLOAT;
            out->f = strtod(tok, NULL);
            return;
        case AURA_T_DECIMAL:
            out->kind = AURA_V_DECIMAL;
            out->text = tok;
            out->len = (int64_t)strlen(tok);
            return;
        case AURA_T_TIMESTAMP: case AURA_T_DATE32: case AURA_T_DATE64:
        case AURA_T_TIME32: case AURA_T_TIME64: case AURA_T_DURATION:
            parse_time_bound_str(tok, out);
            return;
        case AURA_T_BINARY: case AURA_T_FIXED_BINARY: case AURA_T_UUID:
            out->kind = AURA_V_BYTES;
            out->text = tok;
            out->len = (int64_t)strlen(tok);
            return;
        default:
            out->kind = AURA_V_TEXT;
            out->text = tok;
            out->len = (int64_t)strlen(tok);
            return;
    }
}

/* Parse "col1=a|b,col2=42" into AuraPredicate[] for equality pushdown. */
static int parse_where_str(const AuraFile *f, const char *expr, PredSet *out, char *err, size_t err_cap) {
    memset(out, 0, sizeof(*out));
    if (!expr || !expr[0]) return 0;

    char *copy = aura_strdup(expr);
    if (!copy) return -1;

    /* Count comma-separated clauses */
    uint32_t cap = 1;
    for (const char *p = copy; *p; p++) if (*p == ',') cap++;
    out->items = (ParsedPred *)calloc(cap, sizeof(ParsedPred));
    out->c_preds = (AuraPredicate *)calloc(cap, sizeof(AuraPredicate));
    if (!out->items || !out->c_preds) { free(copy); pred_set_free(out); return -1; }

    char *cursor = copy;
    while (*cursor) {
        char *comma = strchr(cursor, ',');
        if (comma) *comma = '\0';
        while (*cursor == ' ' || *cursor == '\t') cursor++;
        if (*cursor) {
            char *eq = strchr(cursor, '=');
            if (!eq || eq == cursor) {
                snprintf(err, err_cap, "read_aura: invalid where clause '%s' (expected 'col=val' or 'col=v1|v2')", cursor);
                free(copy); pred_set_free(out); return -1;
            }
            *eq = '\0';
            char *cname = cursor;
            char *cend = eq - 1;
            while (cend > cname && (*cend == ' ' || *cend == '\t')) *cend-- = '\0';
            AuraLogical lg;
            if (!find_col_logical(f, cname, &lg)) {
                snprintf(err, err_cap, "read_aura: where column '%s' not found in schema", cname);
                free(copy); pred_set_free(out); return -1;
            }
            char *vpart = eq + 1;
            uint32_t nv = 1;
            for (char *p = vpart; *p; p++) if (*p == '|') nv++;
            ParsedPred *pp = &out->items[out->count];
            pp->col_name = aura_strdup(cname);
            pp->vals = (AuraValue *)calloc(nv, sizeof(AuraValue));
            pp->val_strs = (char **)calloc(nv, sizeof(char *));
            if (!pp->col_name || !pp->vals || !pp->val_strs) {
                free(copy); pred_set_free(out); return -1;
            }
            char *vc = vpart;
            uint32_t vi = 0;
            while (vi < nv) {
                char *bar = strchr(vc, '|');
                if (bar) *bar = '\0';
                pp->val_strs[vi] = aura_strdup(vc);
                if (!pp->val_strs[vi]) { free(copy); pred_set_free(out); return -1; }
                parse_pred_value(&lg, pp->val_strs[vi], &pp->vals[vi]);
                vi++;
                if (!bar) break;
                vc = bar + 1;
            }
            pp->nvals = vi;
            out->c_preds[out->count].column = pp->col_name;
            out->c_preds[out->count].values = pp->vals;
            out->c_preds[out->count].nvalues = pp->nvals;
            out->count++;
        }
        if (!comma) break;
        cursor = comma + 1;
    }
    free(copy);
    return 0;
}

/* ---- Copy one AuraArrayOut slice [row0, row0 + count) into a DuckDB vector ------------ */

static int bitmap_is_valid(const uint8_t *bm, int64_t idx) {
    return (bm[idx >> 3] >> (idx & 7)) & 1;
}

/* Value i of a decimal buffer, w bytes per value (4, 8, 16 or 32, two's complement). 128 bits hold every value Aura
   stores: the upper half of a 32-byte value is its sign. */
static __int128 decimal_at(const uint8_t *src, idx_t i, uint32_t w) {
    src += (size_t)i * w;
    if (w == 4) { int32_t v; memcpy(&v, src, 4); return v; }
    if (w == 8) { int64_t v; memcpy(&v, src, 8); return v; }
    __int128 v;
    memcpy(&v, src, 16);
    return v;
}

/* The double nearest v / 10^scale. Rounded once: a rounded v divided by 10^scale is often the double next to it. */
static double decimal_to_double(__int128 v, uint8_t scale) {
    unsigned __int128 u = v < 0 ? -(unsigned __int128)v : (unsigned __int128)v;
    if (u == 0) return 0.0;
    double d;
    if (scale <= 19) {
        /* 10^scale < 2^64, so u shifted to the top of its 128 bits gives a quotient of 64 bits or more. A double keeps
           53 of them; a remainder counts as a set last bit. */
        uint64_t hi = (uint64_t)(u >> 64), p10 = 1;
        int up = hi ? __builtin_clzll(hi) : 64 + __builtin_clzll((uint64_t)u);
        for (uint8_t k = 0; k < scale; k++) p10 *= 10;
        u <<= up;
        d = ldexp((double)(u / p10 | (u % p10 != 0)), -up);
    } else {
        /* strtod takes all digits; the text has no decimal point, so the locale does not matter */
        const uint64_t e19 = 10000000000000000000ull;
        char text[64];
        snprintf(text, sizeof(text), "%llu%019llue-%u", (unsigned long long)(u / e19), (unsigned long long)(u % e19), scale);
        d = strtod(text, NULL);
    }
    return v < 0 ? -d : d;
}

/* 0, or -1 when a value does not fit the column's DuckDB type */
static int copy_aura_col_to_duckdb(const AuraArrayOut *col, int64_t row0, idx_t count, duckdb_vector vec) {
    const uint8_t *val_bm = col->validity;
    uint64_t *dst_valid = NULL;
    if (val_bm && col->null_count > 0) {
        duckdb_vector_ensure_validity_writable(vec);
        dst_valid = duckdb_vector_get_validity(vec);
        for (idx_t i = 0; i < count; i++) {
            if (!bitmap_is_valid(val_bm, row0 + (int64_t)i)) {
                duckdb_validity_set_row_invalid(dst_valid, i);
            }
        }
    }

    uint8_t t = col->values_type;
    if (t == AURA_T_NULL) {
        duckdb_vector_ensure_validity_writable(vec);
        dst_valid = duckdb_vector_get_validity(vec);
        for (idx_t i = 0; i < count; i++) duckdb_validity_set_row_invalid(dst_valid, i);
        return 0;
    }

    if (t == AURA_T_BOOL) {
        bool *dst = (bool *)duckdb_vector_get_data(vec);
        const uint8_t *src = (const uint8_t *)col->values;
        for (idx_t i = 0; i < count; i++) {
            dst[i] = bitmap_is_valid(src, row0 + (int64_t)i) != 0;
        }
        return 0;
    }

    if (t == AURA_T_STRING || t == AURA_T_BINARY) {
        const uint8_t *bytes = (const uint8_t *)col->values;
        for (idx_t i = 0; i < count; i++) {
            int64_t r = row0 + (int64_t)i;
            if (val_bm && col->null_count > 0 && !bitmap_is_valid(val_bm, r)) continue;
            int64_t o0, o1;
            if (col->offsets_width == 4) {
                const int32_t *offs = (const int32_t *)col->offsets;
                o0 = offs[r]; o1 = offs[r + 1];
            } else {
                const int64_t *offs = (const int64_t *)col->offsets;
                o0 = offs[r]; o1 = offs[r + 1];
            }
            duckdb_vector_assign_string_element_len(vec, i, (const char *)(bytes + o0), (idx_t)(o1 - o0));
        }
        return 0;
    }

    if (t == AURA_T_FIXED_BINARY || t == AURA_T_UUID) {
        uint32_t w = (t == AURA_T_UUID) ? 16u : col->type.fixed_width;
        const uint8_t *bytes = (const uint8_t *)col->values;
        for (idx_t i = 0; i < count; i++) {
            int64_t r = row0 + (int64_t)i;
            if (val_bm && col->null_count > 0 && !bitmap_is_valid(val_bm, r)) continue;
            duckdb_vector_assign_string_element_len(vec, i, (const char *)(bytes + (size_t)r * w), (idx_t)w);
        }
        return 0;
    }

    if (t == AURA_T_TIME32) {
        /* DuckDB TIME is int64 microseconds since midnight. */
        int64_t *dst = (int64_t *)duckdb_vector_get_data(vec);
        const int32_t *src = (const int32_t *)col->values + row0;
        int64_t mul = (col->type.unit == AURA_UNIT_S) ? 1000000LL : 1000LL;
        for (idx_t i = 0; i < count; i++) dst[i] = (int64_t)src[i] * mul;
        return 0;
    }

    if (t == AURA_T_TIME64) {
        int64_t *dst = (int64_t *)duckdb_vector_get_data(vec);
        const int64_t *src = (const int64_t *)col->values + row0;
        if (col->type.unit == AURA_UNIT_NS) {
            for (idx_t i = 0; i < count; i++) dst[i] = src[i] / 1000LL;
        } else {
            memcpy(dst, src, (size_t)count * sizeof(int64_t));
        }
        return 0;
    }

    if (t == AURA_T_TIMESTAMP && col->type.tz[0] != '\0') {
        /* DuckDB TIMESTAMP_TZ is int64 microseconds since Unix epoch. */
        int64_t *dst = (int64_t *)duckdb_vector_get_data(vec);
        const int64_t *src = (const int64_t *)col->values + row0;
        switch (col->type.unit) {
            case AURA_UNIT_S:
            case AURA_UNIT_MS: {
                int64_t mul = (col->type.unit == AURA_UNIT_S) ? 1000000LL : 1000LL;
                for (idx_t i = 0; i < count; i++) {
                    if (val_bm && !bitmap_is_valid(val_bm, row0 + (int64_t)i)) continue;
                    if (__builtin_mul_overflow(src[i], mul, &dst[i])) return -1;
                }
                break;
            }
            case AURA_UNIT_NS: for (idx_t i = 0; i < count; i++) dst[i] = src[i] / 1000LL; break;
            default:           memcpy(dst, src, (size_t)count * sizeof(int64_t)); break;
        }
        return 0;
    }

    if (t == AURA_T_FLOAT16) {
        double *dst = (double *)duckdb_vector_get_data(vec);
        const uint16_t *src = (const uint16_t *)col->values + row0;
        for (idx_t i = 0; i < count; i++) {
            uint16_t h = src[i];
            int s = (h >> 15) & 1, e = (h >> 10) & 0x1F, m = h & 0x3FF;
            double v;
            if (e == 0) v = (m == 0) ? (s ? -0.0 : 0.0) : ((s ? -1.0 : 1.0) * (double)m * 5.960464477539063e-8);
            else if (e == 31) v = m ? (0.0 / 0.0) : (s ? (-1.0 / 0.0) : (1.0 / 0.0));
            else {
                uint64_t u = ((uint64_t)s << 63) | ((uint64_t)(e - 15 + 1023) << 52) | ((uint64_t)m << 42);
                memcpy(&v, &u, 8);
            }
            dst[i] = v;
        }
        return 0;
    }

    if (t == AURA_T_DECIMAL) {
        uint32_t sw = col->value_bytes;
        void *dst = duckdb_vector_get_data(vec);
        const uint8_t *src = (const uint8_t *)col->values + (size_t)row0 * sw;
        /* An INT64 column with a value beyond 64 bits comes as 16-byte decimals; DuckDB has it as BIGINT. */
        uint8_t p = (col->type.type == AURA_T_DECIMAL) ? decimal_width(&col->type) : 18;
        if (p == 0) {
            for (idx_t i = 0; i < count; i++)
                ((double *)dst)[i] = decimal_to_double(decimal_at(src, i, sw), col->type.dec_scale);
            return 0;
        }
        /* DuckDB DECIMAL physical storage width: <=4 -> i16, <=9 -> i32, <=18 -> i64, <=38 -> i128. */
        size_t dw = (p <= 4) ? 2 : (p <= 9) ? 4 : (p <= 18) ? 8 : 16;
        if (sw == dw) {
            memcpy(dst, src, (size_t)count * dw);
            return 0;
        }
        for (idx_t i = 0; i < count; i++) {
            if (val_bm && !bitmap_is_valid(val_bm, row0 + (int64_t)i)) continue;
            __int128 v = decimal_at(src, i, sw);
            if ((v >> (8 * dw - 1)) != (v >> 127)) return -1;
            memcpy((uint8_t *)dst + (size_t)i * dw, &v, dw);
        }
        return 0;
    }

    /* Fixed-width primitive memcpy (INT8/16/32/64, UINT8/16/32/64, FLOAT32/64, DATE32, DATE64, TIMESTAMP, DURATION). */
    size_t eb = col->value_bytes ? (size_t)col->value_bytes : 8;
    const uint8_t *src = (const uint8_t *)col->values + (size_t)row0 * eb;
    void *dst = duckdb_vector_get_data(vec);
    memcpy(dst, src, (size_t)count * eb);
    return 0;
}

/* ========================================================================================
 * Table Function 1: read_aura(path_or_glob [, start, end, where, verify_crc])
 * ======================================================================================== */

typedef struct {
    PathList    files;
    char      **col_names;
    uint32_t    ncols;
    char       *start_str;
    char       *end_str;
    AuraValue   start_val;
    AuraValue   end_val;
    PredSet     preds;
    uint8_t     verify_crc;
} AuraBindData;

static void aura_bind_destroy(void *p) {
    AuraBindData *b = (AuraBindData *)p;
    if (!b) return;
    path_list_free(&b->files);
    for (uint32_t i = 0; i < b->ncols; i++) free(b->col_names[i]);
    free(b->col_names);
    free(b->start_str);
    free(b->end_str);
    pred_set_free(&b->preds);
    free(b);
}

static void read_aura_bind(duckdb_bind_info info) {
    char err[512] = "";
    duckdb_value pval = duckdb_bind_get_parameter(info, 0);
    char *pattern = duckdb_get_varchar(pval);
    duckdb_destroy_value(&pval);
    if (!pattern) {
        duckdb_bind_set_error(info, "read_aura: expected a file path or glob string");
        return;
    }

    AuraBindData *bd = (AuraBindData *)calloc(1, sizeof(AuraBindData));
    if (!bd) { duckdb_free(pattern); duckdb_bind_set_error(info, "read_aura: out of memory"); return; }

    if (expand_glob_paths(pattern, &bd->files, err, sizeof(err)) != 0) {
        duckdb_free(pattern);
        aura_bind_destroy(bd);
        duckdb_bind_set_error(info, err);
        return;
    }
    duckdb_free(pattern);

    /* Named parameters: start, end, where, verify_crc */
    duckdb_value v_start = duckdb_bind_get_named_parameter(info, "start");
    if (v_start) {
        if (!duckdb_is_null_value(v_start)) {
            char *s = duckdb_get_varchar(v_start);
            bd->start_str = aura_strdup(s);
            duckdb_free(s);
            parse_time_bound_str(bd->start_str, &bd->start_val);
        }
        duckdb_destroy_value(&v_start);
    }
    duckdb_value v_end = duckdb_bind_get_named_parameter(info, "end");
    if (v_end) {
        if (!duckdb_is_null_value(v_end)) {
            char *s = duckdb_get_varchar(v_end);
            bd->end_str = aura_strdup(s);
            duckdb_free(s);
            parse_time_bound_str(bd->end_str, &bd->end_val);
        }
        duckdb_destroy_value(&v_end);
    }
    duckdb_value v_crc = duckdb_bind_get_named_parameter(info, "verify_crc");
    if (v_crc) {
        if (!duckdb_is_null_value(v_crc)) bd->verify_crc = duckdb_get_bool(v_crc) ? 1 : 0;
        duckdb_destroy_value(&v_crc);
    }

    /* Inspect first file to register output columns in caller's table order. */
    AuraFile *f0 = NULL;
    if (aura_file_open_path(&f0, bd->files.paths[0], bd->verify_crc) != AURA_OK) {
        snprintf(err, sizeof(err), "read_aura: %s", aura_last_error());
        aura_bind_destroy(bd);
        duckdb_bind_set_error(info, err);
        return;
    }

    duckdb_value v_where = duckdb_bind_get_named_parameter(info, "where");
    if (v_where) {
        if (!duckdb_is_null_value(v_where)) {
            char *ws = duckdb_get_varchar(v_where);
            int wrc = parse_where_str(f0, ws, &bd->preds, err, sizeof(err));
            duckdb_free(ws);
            if (wrc != 0) {
                duckdb_destroy_value(&v_where);
                aura_file_close(f0);
                aura_bind_destroy(bd);
                duckdb_bind_set_error(info, err);
                return;
            }
        }
        duckdb_destroy_value(&v_where);
    }

    /* Collect visible table columns (stored non-hidden + derived) ordered by `.position`. */
    const AuraSchema *s = aura_file_schema(f0);
    uint32_t total = s->num_columns + s->num_derived;
    typedef struct { uint32_t pos; const char *name; AuraLogical lg; } VisCol;
    VisCol *vis = (VisCol *)calloc(total ? total : 1, sizeof(VisCol));
    uint32_t nvis = 0;
    for (uint32_t i = 0; i < s->num_columns; i++) {
        if (s->columns[i].role & AURA_ROLE_HIDDEN) continue;
        vis[nvis].pos = s->columns[i].position;
        vis[nvis].name = s->columns[i].name;
        vis[nvis].lg = s->columns[i].logical;
        nvis++;
    }
    for (uint32_t k = 0; k < s->num_derived; k++) {
        const AuraDerived *d = aura_file_derived(f0, k);
        if (!d) continue;
        vis[nvis].pos = d->position;
        vis[nvis].name = d->name;
        vis[nvis].lg = d->logical;
        nvis++;
    }
    /* Sort by original table position (insertion sort — at most AURA_MAX_COLUMNS). */
    for (uint32_t i = 1; i < nvis; i++) {
        VisCol key = vis[i];
        uint32_t j = i;
        while (j > 0 && vis[j - 1].pos > key.pos) { vis[j] = vis[j - 1]; j--; }
        vis[j] = key;
    }

    bd->col_names = (char **)calloc(nvis ? nvis : 1, sizeof(char *));
    bd->ncols = nvis;
    for (uint32_t i = 0; i < nvis; i++) {
        bd->col_names[i] = aura_strdup(vis[i].name);
        duckdb_logical_type dt = aura_logical_to_duckdb(&vis[i].lg);
        duckdb_bind_add_result_column(info, vis[i].name, dt);
        duckdb_destroy_logical_type(&dt);
    }

    free(vis);
    aura_file_close(f0);
    duckdb_bind_set_bind_data(info, bd, aura_bind_destroy);
}

typedef struct {
    size_t          file_idx;
    AuraFile       *cur_file;
    AuraScan       *cur_scan;
    const AuraResult *cur_res;
    int64_t         row_off;
    const char    **proj_names;
    uint32_t        nproj;
    int             done;
} AuraInitData;

static void aura_init_destroy(void *p) {
    AuraInitData *st = (AuraInitData *)p;
    if (!st) return;
    if (st->cur_scan) aura_scan_close(st->cur_scan);
    if (st->cur_file) aura_file_close(st->cur_file);
    free((void *)st->proj_names);
    free(st);
}

static void read_aura_init(duckdb_init_info info) {
    AuraBindData *bd = (AuraBindData *)duckdb_init_get_bind_data(info);
    AuraInitData *st = (AuraInitData *)calloc(1, sizeof(AuraInitData));
    if (!st) { duckdb_init_set_error(info, "read_aura: out of memory"); return; }

    idx_t nproj = duckdb_init_get_column_count(info);
    st->nproj = (uint32_t)nproj;
    if (nproj > 0) {
        st->proj_names = (const char **)calloc((size_t)nproj, sizeof(char *));
        if (!st->proj_names) { aura_init_destroy(st); duckdb_init_set_error(info, "read_aura: out of memory"); return; }
        for (idx_t i = 0; i < nproj; i++) {
            idx_t col_id = duckdb_init_get_column_index(info, i);
            if (col_id < bd->ncols) {
                st->proj_names[i] = bd->col_names[col_id];
            } else {
                /* ROW_ID or COUNT(*) dummy projection: project first column cheaply */
                st->proj_names[i] = bd->ncols > 0 ? bd->col_names[0] : NULL;
            }
        }
    }
    duckdb_init_set_init_data(info, st, aura_init_destroy);
}

static int open_next_file_scan(const AuraBindData *bd, AuraInitData *st, char *err, size_t err_cap) {
    if (st->cur_scan) { aura_scan_close(st->cur_scan); st->cur_scan = NULL; }
    if (st->cur_file) { aura_file_close(st->cur_file); st->cur_file = NULL; }
    st->cur_res = NULL;
    st->row_off = 0;

    if (st->file_idx >= bd->files.count) {
        st->done = 1;
        return 0;
    }
    const char *path = bd->files.paths[st->file_idx++];
    if (aura_file_open_path(&st->cur_file, path, bd->verify_crc) != AURA_OK) {
        snprintf(err, err_cap, "read_aura: %s", aura_last_error());
        return -1;
    }

    AuraReadOptions ro;
    memset(&ro, 0, sizeof(ro));
    ro.columns    = st->proj_names;
    ro.ncolumns   = st->nproj;
    ro.start      = bd->start_val.kind != AURA_V_NONE ? &bd->start_val : NULL;
    ro.end        = bd->end_val.kind != AURA_V_NONE ? &bd->end_val : NULL;
    ro.where      = bd->preds.count > 0 ? bd->preds.c_preds : NULL;
    ro.nwhere     = bd->preds.count;
    ro.view       = AURA_VIEW_TABLE;
    ro.nthreads   = 1; /* DuckDB drives parallelism; avoid thread oversubscription */
    ro.verify_crc = bd->verify_crc;

    if (aura_scan_open(&st->cur_scan, st->cur_file, &ro) != AURA_OK) {
        snprintf(err, err_cap, "read_aura: %s", aura_last_error());
        return -1;
    }
    return 1;
}

static void read_aura_func(duckdb_function_info info, duckdb_data_chunk output) {
    AuraBindData *bd = (AuraBindData *)duckdb_function_get_bind_data(info);
    AuraInitData *st = (AuraInitData *)duckdb_function_get_init_data(info);
    char err[512] = "";

    if (st->done) {
        duckdb_data_chunk_set_size(output, 0);
        return;
    }

    /* Advance until we have an active block with unread rows. */
    for (;;) {
        if (st->cur_res && st->row_off < aura_result_rows(st->cur_res)) break;
        if (!st->cur_scan) {
            int r = open_next_file_scan(bd, st, err, sizeof(err));
            if (r < 0) { duckdb_function_set_error(info, err); return; }
            if (r == 0) { duckdb_data_chunk_set_size(output, 0); return; }
        }
        int64_t bidx = 0;
        int nrc = aura_scan_next(st->cur_scan, &st->cur_res, &bidx);
        if (nrc < 0) {
            snprintf(err, sizeof(err), "read_aura: %s", aura_last_error());
            duckdb_function_set_error(info, err);
            return;
        }
        if (nrc == 0) {
            st->cur_res = NULL;
            aura_scan_close(st->cur_scan);
            st->cur_scan = NULL;
            aura_file_close(st->cur_file);
            st->cur_file = NULL;
            continue;
        }
        st->row_off = 0;
    }

    int64_t total_rows = aura_result_rows(st->cur_res);
    idx_t vlen = duckdb_vector_size();
    idx_t rem = (idx_t)(total_rows - st->row_off);
    idx_t take = rem < vlen ? rem : vlen;

    uint32_t rcols = aura_result_ncolumns(st->cur_res);
    for (uint32_t c = 0; c < st->nproj && c < rcols; c++) {
        const AuraArrayOut *col = aura_result_column(st->cur_res, c);
        duckdb_vector vec = duckdb_data_chunk_get_vector(output, (idx_t)c);
        if (copy_aura_col_to_duckdb(col, st->row_off, take, vec) != 0) {
            snprintf(err, sizeof(err), "read_aura: column '%s': a value does not fit the column's DuckDB type", col->name);
            duckdb_function_set_error(info, err);
            return;
        }
    }

    st->row_off += (int64_t)take;
    duckdb_data_chunk_set_size(output, take);
}

/* ========================================================================================
 * Table Function 2: read_aura_book(path_or_glob [, depth=10, start, end, as_ticks, verify_crc])
 * ======================================================================================== */

typedef struct {
    PathList   files;
    uint32_t   depth;
    char      *start_str;
    char      *end_str;
    AuraValue  start_val;
    AuraValue  end_val;
    uint8_t    as_ticks;
    uint8_t    verify_crc;
} AuraBookBindData;

static void aura_book_bind_destroy(void *p) {
    AuraBookBindData *b = (AuraBookBindData *)p;
    if (!b) return;
    path_list_free(&b->files);
    free(b->start_str);
    free(b->end_str);
    free(b);
}

static void read_aura_book_bind(duckdb_bind_info info) {
    char err[512] = "";
    duckdb_value pval = duckdb_bind_get_parameter(info, 0);
    char *pattern = duckdb_get_varchar(pval);
    duckdb_destroy_value(&pval);
    if (!pattern) {
        duckdb_bind_set_error(info, "read_aura_book: expected a file path or glob string");
        return;
    }

    AuraBookBindData *bd = (AuraBookBindData *)calloc(1, sizeof(AuraBookBindData));
    if (!bd) { duckdb_free(pattern); duckdb_bind_set_error(info, "read_aura_book: out of memory"); return; }
    bd->depth = 10;

    if (expand_glob_paths(pattern, &bd->files, err, sizeof(err)) != 0) {
        duckdb_free(pattern);
        aura_book_bind_destroy(bd);
        duckdb_bind_set_error(info, err);
        return;
    }
    duckdb_free(pattern);

    duckdb_value v_depth = duckdb_bind_get_named_parameter(info, "depth");
    if (v_depth) {
        if (!duckdb_is_null_value(v_depth)) {
            int64_t d = duckdb_get_int64(v_depth);
            if (d < 1 || d > 64) {
                duckdb_destroy_value(&v_depth);
                aura_book_bind_destroy(bd);
                duckdb_bind_set_error(info, "read_aura_book: depth must be between 1 and 64");
                return;
            }
            bd->depth = (uint32_t)d;
        }
        duckdb_destroy_value(&v_depth);
    }
    duckdb_value v_start = duckdb_bind_get_named_parameter(info, "start");
    if (v_start) {
        if (!duckdb_is_null_value(v_start)) {
            char *s = duckdb_get_varchar(v_start);
            bd->start_str = aura_strdup(s);
            duckdb_free(s);
            parse_time_bound_str(bd->start_str, &bd->start_val);
        }
        duckdb_destroy_value(&v_start);
    }
    duckdb_value v_end = duckdb_bind_get_named_parameter(info, "end");
    if (v_end) {
        if (!duckdb_is_null_value(v_end)) {
            char *s = duckdb_get_varchar(v_end);
            bd->end_str = aura_strdup(s);
            duckdb_free(s);
            parse_time_bound_str(bd->end_str, &bd->end_val);
        }
        duckdb_destroy_value(&v_end);
    }
    duckdb_value v_ticks = duckdb_bind_get_named_parameter(info, "as_ticks");
    if (v_ticks) {
        if (!duckdb_is_null_value(v_ticks)) bd->as_ticks = duckdb_get_bool(v_ticks) ? 1 : 0;
        duckdb_destroy_value(&v_ticks);
    }
    duckdb_value v_crc = duckdb_bind_get_named_parameter(info, "verify_crc");
    if (v_crc) {
        if (!duckdb_is_null_value(v_crc)) bd->verify_crc = duckdb_get_bool(v_crc) ? 1 : 0;
        duckdb_destroy_value(&v_crc);
    }

    AuraFile *f0 = NULL;
    if (aura_file_open_path(&f0, bd->files.paths[0], bd->verify_crc) != AURA_OK) {
        snprintf(err, sizeof(err), "read_aura_book: %s", aura_last_error());
        aura_book_bind_destroy(bd);
        duckdb_bind_set_error(info, err);
        return;
    }
    const AuraSchema *s = aura_file_schema(f0);
    if (s->key_mode != AURA_KEY_GROUP_PRICE || s->num_groups != 2) {
        aura_file_close(f0);
        aura_book_bind_destroy(bd);
        duckdb_bind_set_error(info, "read_aura_book: file is not a two-sided Aura order book");
        return;
    }

    duckdb_logical_type ts_dt = (s->ts_column >= 0 && (uint32_t)s->ts_column < s->num_columns)
        ? aura_logical_to_duckdb(&s->columns[s->ts_column].logical)
        : duckdb_create_logical_type(DUCKDB_TYPE_BIGINT);
    duckdb_bind_add_result_column(info, "ts", ts_dt);
    duckdb_destroy_logical_type(&ts_dt);

    duckdb_logical_type elem_dt = duckdb_create_logical_type(bd->as_ticks ? DUCKDB_TYPE_BIGINT : DUCKDB_TYPE_DOUBLE);
    duckdb_logical_type arr_dt = duckdb_create_array_type(elem_dt, (idx_t)bd->depth);
    duckdb_bind_add_result_column(info, "bid_px", arr_dt);
    duckdb_bind_add_result_column(info, "bid_qty", arr_dt);
    duckdb_bind_add_result_column(info, "ask_px", arr_dt);
    duckdb_bind_add_result_column(info, "ask_qty", arr_dt);
    duckdb_destroy_logical_type(&arr_dt);
    duckdb_destroy_logical_type(&elem_dt);

    aura_file_close(f0);
    duckdb_bind_set_bind_data(info, bd, aura_book_bind_destroy);
}

typedef struct {
    size_t      file_idx;
    AuraResult *cur_res;
    int64_t     row_off;
    idx_t       proj_ids[5];
    idx_t       nproj;
    int         done;
} AuraBookInitData;

static void aura_book_init_destroy(void *p) {
    AuraBookInitData *st = (AuraBookInitData *)p;
    if (!st) return;
    if (st->cur_res) aura_result_free(st->cur_res);
    free(st);
}

static void read_aura_book_init(duckdb_init_info info) {
    AuraBookInitData *st = (AuraBookInitData *)calloc(1, sizeof(AuraBookInitData));
    if (!st) { duckdb_init_set_error(info, "read_aura_book: out of memory"); return; }
    idx_t np = duckdb_init_get_column_count(info);
    if (np > 5) np = 5;
    st->nproj = np;
    for (idx_t i = 0; i < np; i++) st->proj_ids[i] = duckdb_init_get_column_index(info, i);
    duckdb_init_set_init_data(info, st, aura_book_init_destroy);
}

static void read_aura_book_func(duckdb_function_info info, duckdb_data_chunk output) {
    AuraBookBindData *bd = (AuraBookBindData *)duckdb_function_get_bind_data(info);
    AuraBookInitData *st = (AuraBookInitData *)duckdb_function_get_init_data(info);
    char err[512] = "";

    if (st->done) {
        duckdb_data_chunk_set_size(output, 0);
        return;
    }

    while (!st->cur_res || st->row_off >= aura_result_rows(st->cur_res)) {
        if (st->cur_res) { aura_result_free(st->cur_res); st->cur_res = NULL; }
        if (st->file_idx >= bd->files.count) {
            st->done = 1;
            duckdb_data_chunk_set_size(output, 0);
            return;
        }
        AuraFile *f = NULL;
        const char *path = bd->files.paths[st->file_idx++];
        if (aura_file_open_path(&f, path, bd->verify_crc) != AURA_OK) {
            snprintf(err, sizeof(err), "read_aura_book: %s", aura_last_error());
            duckdb_function_set_error(info, err);
            return;
        }
        AuraReadOptions ro;
        memset(&ro, 0, sizeof(ro));
        ro.view       = AURA_VIEW_DEPTH;
        ro.depth      = bd->depth;
        ro.start      = bd->start_val.kind != AURA_V_NONE ? &bd->start_val : NULL;
        ro.end        = bd->end_val.kind != AURA_V_NONE ? &bd->end_val : NULL;
        ro.out_flags  = bd->as_ticks ? AURA_OUT_TICKS : 0u;
        ro.nthreads   = 1;
        ro.verify_crc = bd->verify_crc;
        int rc = aura_read(f, &ro, &st->cur_res);
        aura_file_close(f);
        if (rc != AURA_OK) {
            snprintf(err, sizeof(err), "read_aura_book: %s", aura_last_error());
            duckdb_function_set_error(info, err);
            return;
        }
        st->row_off = 0;
    }

    int64_t total = aura_result_rows(st->cur_res);
    idx_t vlen = duckdb_vector_size();
    idx_t rem = (idx_t)(total - st->row_off);
    idx_t take = rem < vlen ? rem : vlen;

    for (idx_t c = 0; c < st->nproj; c++) {
        idx_t orig_col = st->proj_ids[c];
        if (orig_col >= aura_result_ncolumns(st->cur_res)) continue;
        const AuraArrayOut *col = aura_result_column(st->cur_res, (uint32_t)orig_col);
        duckdb_vector vec = duckdb_data_chunk_get_vector(output, c);
        if (orig_col == 0) {
            if (copy_aura_col_to_duckdb(col, st->row_off, take, vec) != 0) {
                duckdb_function_set_error(info, "read_aura_book: a time does not fit the column's DuckDB type");
                return;
            }
        } else {
            /* Fixed-size ARRAY(DOUBLE|BIGINT, depth): copy take * depth elements into child vector. */
            duckdb_vector child = duckdb_array_vector_get_child(vec);
            size_t eb = bd->as_ticks ? sizeof(int64_t) : sizeof(double);
            size_t row_bytes = (size_t)bd->depth * eb;
            const uint8_t *src = (const uint8_t *)col->values + (size_t)st->row_off * row_bytes;
            memcpy(duckdb_vector_get_data(child), src, (size_t)take * row_bytes);
        }
    }

    st->row_off += (int64_t)take;
    duckdb_data_chunk_set_size(output, take);
}

/* ========================================================================================
 * Extension registration entrypoint
 * ======================================================================================== */

static bool register_read_aura(duckdb_connection con) {
    duckdb_table_function tf = duckdb_create_table_function();
    duckdb_table_function_set_name(tf, "read_aura");

    duckdb_logical_type t_varchar = duckdb_create_logical_type(DUCKDB_TYPE_VARCHAR);
    duckdb_logical_type t_bool = duckdb_create_logical_type(DUCKDB_TYPE_BOOLEAN);

    duckdb_table_function_add_parameter(tf, t_varchar);
    duckdb_table_function_add_named_parameter(tf, "start", t_varchar);
    duckdb_table_function_add_named_parameter(tf, "end", t_varchar);
    duckdb_table_function_add_named_parameter(tf, "where", t_varchar);
    duckdb_table_function_add_named_parameter(tf, "verify_crc", t_bool);

    duckdb_table_function_supports_projection_pushdown(tf, true);
    duckdb_table_function_set_bind(tf, read_aura_bind);
    duckdb_table_function_set_init(tf, read_aura_init);
    duckdb_table_function_set_function(tf, read_aura_func);

    duckdb_state st = duckdb_register_table_function(con, tf);
    duckdb_destroy_logical_type(&t_varchar);
    duckdb_destroy_logical_type(&t_bool);
    duckdb_destroy_table_function(&tf);
    return st == DuckDBSuccess;
}

static bool register_read_aura_book(duckdb_connection con) {
    duckdb_table_function tf = duckdb_create_table_function();
    duckdb_table_function_set_name(tf, "read_aura_book");

    duckdb_logical_type t_varchar = duckdb_create_logical_type(DUCKDB_TYPE_VARCHAR);
    duckdb_logical_type t_bigint = duckdb_create_logical_type(DUCKDB_TYPE_BIGINT);
    duckdb_logical_type t_bool = duckdb_create_logical_type(DUCKDB_TYPE_BOOLEAN);

    duckdb_table_function_add_parameter(tf, t_varchar);
    duckdb_table_function_add_named_parameter(tf, "depth", t_bigint);
    duckdb_table_function_add_named_parameter(tf, "start", t_varchar);
    duckdb_table_function_add_named_parameter(tf, "end", t_varchar);
    duckdb_table_function_add_named_parameter(tf, "as_ticks", t_bool);
    duckdb_table_function_add_named_parameter(tf, "verify_crc", t_bool);

    duckdb_table_function_supports_projection_pushdown(tf, true);
    duckdb_table_function_set_bind(tf, read_aura_book_bind);
    duckdb_table_function_set_init(tf, read_aura_book_init);
    duckdb_table_function_set_function(tf, read_aura_book_func);

    duckdb_state st = duckdb_register_table_function(con, tf);
    duckdb_destroy_logical_type(&t_varchar);
    duckdb_destroy_logical_type(&t_bigint);
    duckdb_destroy_logical_type(&t_bool);
    duckdb_destroy_table_function(&tf);
    return st == DuckDBSuccess;
}

DUCKDB_EXTENSION_ENTRYPOINT(duckdb_connection con, duckdb_extension_info info,
                            struct duckdb_extension_access *access) {
    (void)info;
    (void)access;
    if (!register_read_aura(con)) return false;
    if (!register_read_aura_book(con)) return false;
    return true;
}
