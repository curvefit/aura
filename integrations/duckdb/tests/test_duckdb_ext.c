/* test_duckdb_ext.c: Standalone C11 test harness exercising every path of aura_duckdb.c
 * (glob expansion, projection pushdown, start/end time-range pushdown, where equality pushdown,
 * and read_aura_book(depth=N) L2 order book arrays) under strict warnings and ASan+UBSan. */

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(_WIN32)
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "aura.h"
#include "aura_duckdb_shim.h"

/* ---- Mock DuckDB C API implementation ------------------------------------------------- */

struct _duckdb_logical_type {
    duckdb_type type;
    uint8_t width, scale;
    duckdb_type child_type;
    idx_t array_size;
};

struct _duckdb_value {
    int kind; /* 0=null, 1=varchar, 2=int64, 3=bool */
    char *str;
    int64_t i64;
    bool b;
};

struct _duckdb_vector {
    duckdb_type type;
    idx_t array_size;
    void *data;
    char **strings;
    size_t *str_lens;
    uint64_t *validity;
    struct _duckdb_vector *child;
    idx_t cap;
};

struct _duckdb_data_chunk {
    struct _duckdb_vector *vecs;
    idx_t ncols;
    idx_t size;
};

struct _duckdb_table_function {
    char *name;
    bool pushdown;
    duckdb_table_function_bind_t bind_fn;
    duckdb_table_function_init_t init_fn;
    duckdb_table_function_t exec_fn;
};

struct _duckdb_connection {
    struct _duckdb_table_function funcs[8];
    int nfuncs;
};

typedef struct { const char *name; struct _duckdb_value val; } NamedArg;

struct _duckdb_bind_info {
    struct _duckdb_value params[4];
    NamedArg named[8];
    int nnamed;
    char *col_names[64];
    struct _duckdb_logical_type col_types[64];
    idx_t ncols;
    void *bind_data;
    duckdb_delete_callback_t destroy;
    char error[512];
};

struct _duckdb_init_info {
    void *bind_data;
    idx_t proj[64];
    idx_t nproj;
    void *init_data;
    duckdb_delete_callback_t destroy;
    char error[512];
};

struct _duckdb_function_info {
    void *bind_data;
    void *init_data;
    char error[512];
};

static char *m_strdup(const char *s) {
    size_t n = strlen(s);
    char *p = (char *)malloc(n + 1);
    memcpy(p, s, n + 1);
    return p;
}

duckdb_logical_type duckdb_create_logical_type(duckdb_type type) {
    duckdb_logical_type t = (duckdb_logical_type)calloc(1, sizeof(*t));
    t->type = type;
    return t;
}
duckdb_logical_type duckdb_create_decimal_type(uint8_t width, uint8_t scale) {
    duckdb_logical_type t = duckdb_create_logical_type(DUCKDB_TYPE_DECIMAL);
    t->width = width; t->scale = scale;
    return t;
}
duckdb_logical_type duckdb_create_array_type(duckdb_logical_type type, idx_t array_size) {
    duckdb_logical_type t = duckdb_create_logical_type(DUCKDB_TYPE_ARRAY);
    t->child_type = type->type; t->array_size = array_size;
    return t;
}
void duckdb_destroy_logical_type(duckdb_logical_type *type) {
    if (type && *type) { free(*type); *type = NULL; }
}

duckdb_table_function duckdb_create_table_function(void) {
    return (duckdb_table_function)calloc(1, sizeof(struct _duckdb_table_function));
}
void duckdb_destroy_table_function(duckdb_table_function *tf) {
    if (tf && *tf) { free((*tf)->name); free(*tf); *tf = NULL; }
}
void duckdb_table_function_set_name(duckdb_table_function tf, const char *name) { tf->name = m_strdup(name); }
void duckdb_table_function_add_parameter(duckdb_table_function tf, duckdb_logical_type t) { (void)tf; (void)t; }
void duckdb_table_function_add_named_parameter(duckdb_table_function tf, const char *n, duckdb_logical_type t) { (void)tf; (void)n; (void)t; }
void duckdb_table_function_set_bind(duckdb_table_function tf, duckdb_table_function_bind_t f) { tf->bind_fn = f; }
void duckdb_table_function_set_init(duckdb_table_function tf, duckdb_table_function_init_t f) { tf->init_fn = f; }
void duckdb_table_function_set_function(duckdb_table_function tf, duckdb_table_function_t f) { tf->exec_fn = f; }
void duckdb_table_function_supports_projection_pushdown(duckdb_table_function tf, bool p) { tf->pushdown = p; }
duckdb_state duckdb_register_table_function(duckdb_connection con, duckdb_table_function tf) {
    struct _duckdb_table_function *dst = &con->funcs[con->nfuncs++];
    *dst = *tf;
    dst->name = m_strdup(tf->name);
    return DuckDBSuccess;
}

static duckdb_value clone_val(const struct _duckdb_value *src) {
    duckdb_value v = (duckdb_value)calloc(1, sizeof(*v));
    *v = *src;
    if (src->str) v->str = m_strdup(src->str);
    return v;
}
duckdb_value duckdb_bind_get_parameter(duckdb_bind_info info, idx_t idx) { return clone_val(&info->params[idx]); }
duckdb_value duckdb_bind_get_named_parameter(duckdb_bind_info info, const char *name) {
    for (int i = 0; i < info->nnamed; i++)
        if (strcmp(info->named[i].name, name) == 0) return clone_val(&info->named[i].val);
    return NULL;
}
void duckdb_bind_add_result_column(duckdb_bind_info info, const char *name, duckdb_logical_type type) {
    idx_t i = info->ncols++;
    info->col_names[i] = m_strdup(name);
    info->col_types[i] = *type;
}
void duckdb_bind_set_bind_data(duckdb_bind_info info, void *bd, duckdb_delete_callback_t d) { info->bind_data = bd; info->destroy = d; }
void duckdb_bind_set_error(duckdb_bind_info info, const char *e) { snprintf(info->error, sizeof(info->error), "%s", e); }

void *duckdb_init_get_bind_data(duckdb_init_info info) { return info->bind_data; }
idx_t duckdb_init_get_column_count(duckdb_init_info info) { return info->nproj; }
idx_t duckdb_init_get_column_index(duckdb_init_info info, idx_t i) { return info->proj[i]; }
void duckdb_init_set_init_data(duckdb_init_info info, void *id, duckdb_delete_callback_t d) { info->init_data = id; info->destroy = d; }
void duckdb_init_set_error(duckdb_init_info info, const char *e) { snprintf(info->error, sizeof(info->error), "%s", e); }

void *duckdb_function_get_bind_data(duckdb_function_info info) { return info->bind_data; }
void *duckdb_function_get_init_data(duckdb_function_info info) { return info->init_data; }
void duckdb_function_set_error(duckdb_function_info info, const char *e) { snprintf(info->error, sizeof(info->error), "%s", e); }

char *duckdb_get_varchar(duckdb_value v) { return v && v->str ? m_strdup(v->str) : NULL; }
int64_t duckdb_get_int64(duckdb_value v) { return v ? v->i64 : 0; }
bool duckdb_get_bool(duckdb_value v) { return v ? v->b : false; }
bool duckdb_is_null_value(duckdb_value v) { return !v || v->kind == 0; }
void duckdb_destroy_value(duckdb_value *v) { if (v && *v) { free((*v)->str); free(*v); *v = NULL; } }
void duckdb_free(void *p) { free(p); }

idx_t duckdb_vector_size(void) { return 2048; }
duckdb_vector duckdb_data_chunk_get_vector(duckdb_data_chunk c, idx_t i) { return &c->vecs[i]; }
void duckdb_data_chunk_set_size(duckdb_data_chunk c, idx_t s) { c->size = s; }
void *duckdb_vector_get_data(duckdb_vector v) { return v->data; }
uint64_t *duckdb_vector_get_validity(duckdb_vector v) { return v->validity; }
void duckdb_vector_ensure_validity_writable(duckdb_vector v) {
    if (!v->validity) {
        size_t nw = (size_t)((v->cap + 63) / 64);
        v->validity = (uint64_t *)malloc(nw * sizeof(uint64_t));
        memset(v->validity, 0xFF, nw * sizeof(uint64_t));
    }
}
void duckdb_validity_set_row_invalid(uint64_t *val, idx_t row) { val[row / 64] &= ~(1ULL << (row % 64)); }
void duckdb_vector_assign_string_element_len(duckdb_vector v, idx_t idx, const char *s, idx_t len) {
    free(v->strings[idx]);
    v->strings[idx] = (char *)malloc((size_t)len + 1);
    memcpy(v->strings[idx], s, (size_t)len);
    v->strings[idx][len] = '\0';
    v->str_lens[idx] = (size_t)len;
}
duckdb_vector duckdb_array_vector_get_child(duckdb_vector v) { return v->child; }

static void chunk_init(struct _duckdb_data_chunk *ch, const struct _duckdb_bind_info *bi, const idx_t *proj, idx_t nproj) {
    memset(ch, 0, sizeof(*ch));
    ch->ncols = nproj;
    ch->vecs = (struct _duckdb_vector *)calloc((size_t)nproj, sizeof(struct _duckdb_vector));
    idx_t cap = duckdb_vector_size();
    for (idx_t i = 0; i < nproj; i++) {
        struct _duckdb_vector *v = &ch->vecs[i];
        struct _duckdb_logical_type lt = bi->col_types[proj[i]];
        v->type = lt.type;
        v->cap = cap;
        if (lt.type == DUCKDB_TYPE_VARCHAR || lt.type == DUCKDB_TYPE_BLOB) {
            v->strings = (char **)calloc((size_t)cap, sizeof(char *));
            v->str_lens = (size_t *)calloc((size_t)cap, sizeof(size_t));
        } else if (lt.type == DUCKDB_TYPE_ARRAY) {
            v->array_size = lt.array_size;
            v->child = (struct _duckdb_vector *)calloc(1, sizeof(struct _duckdb_vector));
            v->child->type = lt.child_type;
            v->child->cap = cap * lt.array_size;
            v->child->data = calloc((size_t)(cap * lt.array_size), 16);
        } else {
            v->data = calloc((size_t)cap, 16);
        }
    }
}

static void chunk_reset(struct _duckdb_data_chunk *ch) {
    ch->size = 0;
    for (idx_t i = 0; i < ch->ncols; i++) {
        if (ch->vecs[i].validity) {
            size_t nw = (size_t)((ch->vecs[i].cap + 63) / 64);
            memset(ch->vecs[i].validity, 0xFF, nw * sizeof(uint64_t));
        }
    }
}

static void chunk_free(struct _duckdb_data_chunk *ch) {
    for (idx_t i = 0; i < ch->ncols; i++) {
        free(ch->vecs[i].data);
        free(ch->vecs[i].validity);
        if (ch->vecs[i].strings) {
            for (idx_t r = 0; r < ch->vecs[i].cap; r++) free(ch->vecs[i].strings[r]);
            free(ch->vecs[i].strings);
            free(ch->vecs[i].str_lens);
        }
        if (ch->vecs[i].child) {
            free(ch->vecs[i].child->data);
            free(ch->vecs[i].child);
        }
    }
    free(ch->vecs);
}

static void bind_info_cleanup(struct _duckdb_bind_info *bi) {
    if (bi->destroy && bi->bind_data) bi->destroy(bi->bind_data);
    for (idx_t i = 0; i < bi->ncols; i++) free(bi->col_names[i]);
}

/* ---- Helpers to write test .aura table and L2 book files ------------------------------ */

static void write_trade_file(const char *path, int64_t ts0, int64_t n) {
    AuraColumnSpec specs[4];
    memset(specs, 0, sizeof(specs));
    specs[0].name = "ts";    specs[0].type.type = AURA_T_INT64;
    specs[1].name = "sym";   specs[1].type.type = AURA_T_STRING;
    specs[2].name = "price"; specs[2].type.type = AURA_T_FLOAT64;
    specs[3].name = "qty";   specs[3].type.type = AURA_T_INT64;

    AuraWriteOptions wo;
    memset(&wo, 0, sizeof(wo));
    wo.block_rows = 64;

    AuraWriter *w = NULL;
    assert(aura_writer_open(&w, path, specs, 4, &wo) == AURA_OK);

    int64_t *ts = (int64_t *)malloc((size_t)n * sizeof(int64_t));
    double *px = (double *)malloc((size_t)n * sizeof(double));
    uint8_t *px_null = (uint8_t *)calloc((size_t)n, 1);
    int64_t *qty = (int64_t *)malloc((size_t)n * sizeof(int64_t));
    int32_t *offs = (int32_t *)malloc((size_t)(n + 1) * sizeof(int32_t));
    char *sbytes = (char *)malloc((size_t)n * 4);
    const char *syms[3] = {"BTC", "ETH", "SOL"};
    offs[0] = 0;
    for (int64_t i = 0; i < n; i++) {
        ts[i] = ts0 + i;
        px[i] = 100.0 + (double)i * 0.25;
        if (i % 10 == 0) px_null[i] = 1;
        qty[i] = (i + 1) * 10;
        memcpy(sbytes + i * 3, syms[i % 3], 3);
        offs[i + 1] = (int32_t)((i + 1) * 3);
    }
    AuraArrayIn arr[4];
    memset(arr, 0, sizeof(arr));
    arr[0].values = ts;
    arr[1].values = sbytes; arr[1].offsets = offs;
    arr[2].values = px; arr[2].validity = px_null; arr[2].flags = AURA_IN_NULL_BYTES;
    arr[3].values = qty;

    assert(aura_writer_write(w, arr, n) == AURA_OK);
    assert(aura_writer_finish(w) == AURA_OK);
    aura_writer_close(w);
    free(ts); free(px); free(px_null); free(qty); free(offs); free(sbytes);
}

static void write_book_file(const char *path) {
    AuraSchema s;
    aura_schema_init(&s);
    s.num_groups = 2;
    s.key_mode = AURA_KEY_GROUP_PRICE;
    strcpy(s.group_names[0], "bids"); s.group_dirs[0] = -1;
    strcpy(s.group_names[1], "asks"); s.group_dirs[1] = 1;
    s.ts_column = 0;
    assert(aura_schema_add_column(&s, "ts",    AURA_KIND_INT64,   0, 0, 0, AURA_OP_STEP,   AURA_NO_COLUMN, AURA_NO_COLUMN, AURA_CTX_NONE, AURA_NO_COLUMN) == 0);
    assert(aura_schema_add_column(&s, "price", AURA_KIND_FLOAT64, 1, 2, 0, AURA_OP_LADDER, AURA_NO_COLUMN, AURA_NO_COLUMN, AURA_CTX_NONE, AURA_NO_COLUMN) == 1);
    assert(aura_schema_add_column(&s, "qty",   AURA_KIND_FLOAT64, 1, 0, 0, AURA_OP_STATE,  1,              AURA_NO_COLUMN, AURA_CTX_NONE, AURA_NO_COLUMN) == 2);

    AuraWriter *w = NULL;
    assert(aura_writer_open_file(&w, path, &s) == AURA_OK);
    int64_t ts[2] = {1000, 2000};
    int64_t gb[2] = {2, 1}, ga[2] = {2, 1};
    const int64_t *gc[2] = {gb, ga};
    /* msg 0: bids (100.00->10, 99.50->20), asks (100.50->15, 101.00->25)
       msg 1: bid 100.00->0 (removed, best bid becomes 99.50), ask 100.25->5 (new best ask) */
    int64_t px[6]  = {10000, 9950, 10050, 10100, 10000, 10025};
    int64_t qty[6] = {10,    20,   15,    25,    0,     5};
    AuraColIn ci[3] = {{ts, NULL, 0, NULL}, {px, NULL, 0, NULL}, {qty, NULL, 0, NULL}};
    assert(aura_writer_write_batch(w, 2, 6, gc, ci) == AURA_OK);
    assert(aura_writer_finish(w) == AURA_OK);
    aura_writer_close(w);
}

/* A one-block table written with the typed writer; null_row < 0: no nulls. 0: the writer does not take the types */
static int write_table(const char *path, const AuraColumnSpec *specs, uint32_t ncols, const void *const *values,
                        int64_t n, int64_t null_row) {
    AuraWriter *w = NULL;
    if (aura_writer_open(&w, path, specs, ncols, NULL) != AURA_OK) return 0;
    uint8_t *nulls = (uint8_t *)calloc((size_t)n, 1);
    AuraArrayIn arr[8];
    memset(arr, 0, sizeof(arr));
    if (null_row >= 0) nulls[null_row] = 1;
    for (uint32_t i = 0; i < ncols; i++) {
        arr[i].values = values[i];
        if (null_row >= 0) { arr[i].validity = nulls; arr[i].flags = AURA_IN_NULL_BYTES; }
    }
    assert(aura_writer_write(w, arr, n) == AURA_OK);
    assert(aura_writer_finish(w) == AURA_OK);
    aura_writer_close(w);
    free(nulls);
    return 1;
}

/* An int64 column of an explicit schema with values beyond 64 bits (high words); scale 0: INT64, else DECIMAL(18, scale) */
static void write_wide_lane(const char *path, uint8_t scale) {
    AuraSchema s;
    aura_schema_init(&s);
    assert(aura_schema_add_column(&s, "x", AURA_KIND_INT64, 0, scale, AURA_COL_EXCEPTIONS, AURA_OP_AUTO, AURA_NO_COLUMN,
                                  AURA_NO_COLUMN, AURA_CTX_NONE, AURA_NO_COLUMN) == 0);
    int64_t lo[3] = {1, 5, 3}, hi[3] = {0, 1, 0}; /* row 1: 2^64 + 5 */
    AuraColIn ci = {lo, NULL, 0, hi};
    AuraWriter *w = NULL;
    assert(aura_writer_open_file(&w, path, &s) == AURA_OK);
    assert(aura_writer_write_batch(w, 3, 0, NULL, &ci) == AURA_OK);
    assert(aura_writer_finish(w) == AURA_OK);
    aura_writer_close(w);
}

/* read_aura of every column of a file: its types and its first chunk, or the error */
typedef struct {
    struct _duckdb_bind_info bi;
    struct _duckdb_init_info ii;
    struct _duckdb_function_info fi;
    struct _duckdb_data_chunk ch;
} Scan;

static void scan_open(struct _duckdb_connection *con, char *path, char *where, Scan *s) {
    memset(s, 0, sizeof(*s));
    s->bi.params[0].kind = 1; s->bi.params[0].str = path;
    if (where) { s->bi.named[0].name = "where"; s->bi.named[0].val.kind = 1; s->bi.named[0].val.str = where; s->bi.nnamed = 1; }
    con->funcs[0].bind_fn(&s->bi);
    assert(s->bi.error[0] == '\0');
    s->ii.bind_data = s->bi.bind_data;
    s->ii.nproj = s->bi.ncols;
    for (idx_t k = 0; k < s->ii.nproj; k++) s->ii.proj[k] = k;
    con->funcs[0].init_fn(&s->ii);
    assert(s->ii.error[0] == '\0');
    s->fi.bind_data = s->bi.bind_data;
    s->fi.init_data = s->ii.init_data;
    chunk_init(&s->ch, &s->bi, s->ii.proj, s->ii.nproj);
    con->funcs[0].exec_fn(&s->fi, &s->ch);
}

static void scan_close(Scan *s) {
    chunk_free(&s->ch);
    s->ii.destroy(s->ii.init_data);
    bind_info_cleanup(&s->bi);
}

static AuraColumnSpec decimal_spec(const char *name, uint8_t width, uint8_t precision, uint8_t scale) {
    AuraColumnSpec c;
    memset(&c, 0, sizeof(c));
    c.name = name;
    c.type.type = AURA_T_DECIMAL; c.type.dec_width = width; c.type.dec_precision = precision; c.type.dec_scale = scale;
    return c;
}

#define I128(hi, lo) ((__int128)(((unsigned __int128)(uint64_t)(hi) << 64) | (uint64_t)(lo)))

int main(void) {
    char dir[256];
    snprintf(dir, sizeof(dir), "/tmp/aura_duckdb_test_%d", (int)getpid());
    mkdir(dir, 0700);
    char p1[320], p2[320], glob_pat[320], pbook[320];
    snprintf(p1, sizeof(p1), "%s/part_01.aura", dir);
    snprintf(p2, sizeof(p2), "%s/part_02.aura", dir);
    snprintf(glob_pat, sizeof(glob_pat), "%s/part_*.aura", dir);
    snprintf(pbook, sizeof(pbook), "%s/book.aura", dir);

    write_trade_file(p1, 1000, 128);
    write_trade_file(p2, 2000, 128);
    write_book_file(pbook);

    struct _duckdb_connection con;
    memset(&con, 0, sizeof(con));
    assert(aura_duckdb_init_c_api(&con, NULL, NULL));
    assert(con.nfuncs == 2);
    assert(strcmp(con.funcs[0].name, "read_aura") == 0);
    assert(strcmp(con.funcs[1].name, "read_aura_book") == 0);
    assert(con.funcs[0].pushdown == true);
    assert(con.funcs[1].pushdown == true);

    /* Test 1: Glob scan across 2 files with projection pushdown (columns 0=ts, 2=price only) */
    {
        struct _duckdb_bind_info bi;
        memset(&bi, 0, sizeof(bi));
        bi.params[0].kind = 1; bi.params[0].str = glob_pat;
        con.funcs[0].bind_fn(&bi);
        assert(bi.error[0] == '\0');
        assert(bi.ncols == 4);
        assert(strcmp(bi.col_names[0], "ts") == 0);
        assert(strcmp(bi.col_names[2], "price") == 0);

        struct _duckdb_init_info ii;
        memset(&ii, 0, sizeof(ii));
        ii.bind_data = bi.bind_data;
        ii.proj[0] = 0; ii.proj[1] = 2; ii.nproj = 2;
        con.funcs[0].init_fn(&ii);
        assert(ii.error[0] == '\0');

        struct _duckdb_function_info fi = {bi.bind_data, ii.init_data, ""};
        struct _duckdb_data_chunk ch;
        chunk_init(&ch, &bi, ii.proj, ii.nproj);

        int64_t total = 0, nulls = 0;
        for (;;) {
            chunk_reset(&ch);
            con.funcs[0].exec_fn(&fi, &ch);
            assert(fi.error[0] == '\0');
            if (ch.size == 0) break;
            const int64_t *ts = (const int64_t *)ch.vecs[0].data;
            const double *px = (const double *)ch.vecs[1].data;
            const uint64_t *val = ch.vecs[1].validity;
            for (idx_t r = 0; r < ch.size; r++) {
                int64_t exp_ts = (total < 128) ? (1000 + total) : (2000 + (total - 128));
                assert(ts[r] == exp_ts);
                int is_valid = !val || ((val[r / 64] >> (r % 64)) & 1);
                if ((total % 128) % 10 == 0) { assert(!is_valid); nulls++; }
                else { assert(is_valid); assert(fabs(px[r] - (100.0 + (double)(total % 128) * 0.25)) < 1e-9); }
                total++;
            }
        }
        assert(total == 256);
        assert(nulls == 26); /* 13 per 128-row file */
        chunk_free(&ch);
        ii.destroy(ii.init_data);
        bind_info_cleanup(&bi);
    }

    /* Test 2: Time-range pushdown (start='1070', end='1099') + where pushdown ('sym=ETH|SOL') */
    {
        struct _duckdb_bind_info bi;
        memset(&bi, 0, sizeof(bi));
        bi.params[0].kind = 1; bi.params[0].str = glob_pat;
        bi.named[0].name = "start"; bi.named[0].val.kind = 1; bi.named[0].val.str = "1070";
        bi.named[1].name = "end";   bi.named[1].val.kind = 1; bi.named[1].val.str = "1099";
        bi.named[2].name = "where"; bi.named[2].val.kind = 1; bi.named[2].val.str = "sym=ETH|SOL";
        bi.nnamed = 3;

        uint64_t b_before = aura_blocks_decoded();
        con.funcs[0].bind_fn(&bi);
        assert(bi.error[0] == '\0');

        struct _duckdb_init_info ii;
        memset(&ii, 0, sizeof(ii));
        ii.bind_data = bi.bind_data;
        ii.proj[0] = 0; ii.proj[1] = 1; ii.nproj = 2;
        con.funcs[0].init_fn(&ii);
        assert(ii.error[0] == '\0');

        struct _duckdb_function_info fi = {bi.bind_data, ii.init_data, ""};
        struct _duckdb_data_chunk ch;
        chunk_init(&ch, &bi, ii.proj, ii.nproj);

        int64_t kept = 0;
        for (;;) {
            chunk_reset(&ch);
            con.funcs[0].exec_fn(&fi, &ch);
            assert(fi.error[0] == '\0');
            if (ch.size == 0) break;
            const int64_t *ts = (const int64_t *)ch.vecs[0].data;
            for (idx_t r = 0; r < ch.size; r++) {
                assert(ts[r] >= 1070 && ts[r] <= 1099);
                const char *sym = ch.vecs[1].strings[r];
                assert(strcmp(sym, "ETH") == 0 || strcmp(sym, "SOL") == 0);
                kept++;
            }
        }
        uint64_t b_after = aura_blocks_decoded();
        assert(kept == 20); /* 30 timestamps [1070..1099], 2/3 match ETH|SOL */
        assert(b_after - b_before <= 2); /* block-level pruning skipped out-of-range blocks in both files! */
        chunk_free(&ch);
        ii.destroy(ii.init_data);
        bind_info_cleanup(&bi);
    }

    /* Test 3: read_aura_book(pbook, depth=3) */
    {
        struct _duckdb_bind_info bi;
        memset(&bi, 0, sizeof(bi));
        bi.params[0].kind = 1; bi.params[0].str = pbook;
        bi.named[0].name = "depth"; bi.named[0].val.kind = 2; bi.named[0].val.i64 = 3;
        bi.nnamed = 1;
        con.funcs[1].bind_fn(&bi);
        assert(bi.error[0] == '\0');
        assert(bi.ncols == 5);
        assert(bi.col_types[1].type == DUCKDB_TYPE_ARRAY && bi.col_types[1].array_size == 3);

        struct _duckdb_init_info ii;
        memset(&ii, 0, sizeof(ii));
        ii.bind_data = bi.bind_data;
        for (idx_t k = 0; k < 5; k++) ii.proj[k] = k;
        ii.nproj = 5;
        con.funcs[1].init_fn(&ii);
        assert(ii.error[0] == '\0');

        struct _duckdb_function_info fi = {bi.bind_data, ii.init_data, ""};
        struct _duckdb_data_chunk ch;
        chunk_init(&ch, &bi, ii.proj, ii.nproj);
        con.funcs[1].exec_fn(&fi, &ch);
        assert(fi.error[0] == '\0');
        assert(ch.size == 2);

        const int64_t *ts = (const int64_t *)ch.vecs[0].data;
        const double *bpx = (const double *)ch.vecs[1].child->data;
        const double *bqty = (const double *)ch.vecs[2].child->data;
        const double *apx = (const double *)ch.vecs[3].child->data;
        const double *aqty = (const double *)ch.vecs[4].child->data;
        assert(ts[0] == 1000 && ts[1] == 2000);
        /* msg 0: bids [100.0, 99.5, NaN], asks [100.5, 101.0, NaN] */
        assert(fabs(bpx[0] - 100.0) < 1e-9 && fabs(bqty[0] - 10.0) < 1e-9);
        assert(fabs(bpx[1] - 99.5) < 1e-9  && fabs(bqty[1] - 20.0) < 1e-9);
        assert(isnan(bpx[2]) && bqty[2] == 0.0);
        assert(fabs(apx[0] - 100.5) < 1e-9 && fabs(aqty[0] - 15.0) < 1e-9);
        /* msg 1: bid 100.0 removed -> best bid 99.5; ask 100.25 added -> best ask 100.25 */
        assert(fabs(bpx[3] - 99.5) < 1e-9  && fabs(bqty[3] - 20.0) < 1e-9);
        assert(isnan(bpx[4]) && bqty[4] == 0.0);
        assert(fabs(apx[3] - 100.25) < 1e-9 && fabs(aqty[3] - 5.0) < 1e-9);
        assert(fabs(apx[4] - 100.5) < 1e-9  && fabs(aqty[4] - 15.0) < 1e-9);

        chunk_free(&ch);
        ii.destroy(ii.init_data);
        bind_info_cleanup(&bi);
    }

    /* Test 4: decimals wider than DuckDB's 38 digits are the nearest doubles of the whole value */
    {
        /* unscaled values and value / 10^18; the compiler rounds the literals once */
        static const struct { __int128 v; double at18; } want[] = {
            {I128(0, 12500000000000000000ull), 12.5},
            {-I128(0, 12500000000000000000ull), -12.5},
            {0, 0.0}, /* the null row */
            {0, 0.0},
            {1, 1e-18},
            {-1, -1e-18},
            {I128(0, 9007199254740995ull), 0.009007199254740995}, /* 2^53 + 3: rounded once, not twice */
            {I128(0, 9223372036854775807ull), 9.223372036854775807},
            {I128(0, 9223372036854775808ull), 9.223372036854775808},
            {-I128(0, 9223372036854775809ull), -9.223372036854775809},
            {I128(1, 0), 18.446744073709551616},
            {-I128(1, 1), -18.446744073709551617},
            {I128(INT64_MAX, UINT64_MAX), 170141183460469231731.687303715884105727},
            {I128(INT64_MIN, 0), -170141183460469231731.687303715884105728},
            {I128(0, 5574912896965761977ull), 5.574912896965761977}, /* halfway but for the last digits */
        };
        enum { N = sizeof(want) / sizeof(want[0]) };
        __int128 d256[N][2]; /* 32 bytes per value: the value and its sign */
        int32_t d32[N];
        for (int i = 0; i < N; i++) {
            d256[i][0] = want[i].v;
            d256[i][1] = want[i].v < 0 ? -1 : 0;
            d32[i] = (i % 2) ? -125 * i : 125 * i;
        }
        AuraColumnSpec specs[3] = {decimal_spec("scale18", 32, 76, 18), decimal_spec("scale0", 32, 39, 0),
                                   decimal_spec("narrow", 4, 39, 2)};
        const void *values[3] = {d256, d256, d32};
        assert(write_table(p1, specs, 3, values, N, 2));
        Scan s;
        scan_open(&con, p1, NULL, &s);
        assert(s.fi.error[0] == '\0');
        assert(s.ch.size == N);
        for (idx_t c = 0; c < 3; c++) {
            assert(s.bi.col_types[c].type == DUCKDB_TYPE_DOUBLE);
            assert(s.ch.vecs[c].validity && s.ch.vecs[c].validity[0] == ~(uint64_t)4); /* row 2 is null */
        }
        const double *a = (const double *)s.ch.vecs[0].data, *b = (const double *)s.ch.vecs[1].data;
        const double *c = (const double *)s.ch.vecs[2].data;
        for (int i = 0; i < N; i++) {
            if (i == 2) continue;
            assert(a[i] == want[i].at18);
            assert(b[i] == (double)want[i].v);
            assert(c[i] == d32[i] / 100.0);
        }
        scan_close(&s);

        /* more places than 10^19, when the core stores them; the precision fits a DECIMAL but the scale does not */
        AuraColumnSpec places = decimal_spec("scale40", 32, 38, 40);
        const void *one[1] = {d256};
        if (write_table(p1, &places, 1, one, N, -1)) {
            scan_open(&con, p1, NULL, &s);
            assert(s.fi.error[0] == '\0' && s.bi.col_types[0].type == DUCKDB_TYPE_DOUBLE);
            a = (const double *)s.ch.vecs[0].data;
            assert(a[0] == 12.5e-22 && a[1] == -12.5e-22 && a[3] == 0.0 && a[4] == 1e-40);
            assert(a[12] == 170141183460469231731687303715884105727e-40);
            assert(a[13] == -170141183460469231731687303715884105728e-40);
            scan_close(&s);
        }
    }

    /* Test 5: a scale above the precision: DuckDB has no DECIMAL(5, 10), so the column is a DECIMAL(10, 10) */
    {
        int64_t small[3][2] = {{12345, 0}, {-12345, -1}, {0, 0}}; /* 16 bytes per value */
        AuraColumnSpec spec = decimal_spec("x", 16, 5, 10);
        const void *values[1] = {small};
        assert(write_table(p1, &spec, 1, values, 3, -1));
        Scan s;
        scan_open(&con, p1, NULL, &s);
        assert(s.fi.error[0] == '\0');
        assert(s.bi.col_types[0].type == DUCKDB_TYPE_DECIMAL);
        assert(s.bi.col_types[0].width == 10 && s.bi.col_types[0].scale == 10);
        const int64_t *x = (const int64_t *)s.ch.vecs[0].data;
        assert(x[0] == 12345 && x[1] == -12345 && x[2] == 0);
        scan_close(&s);
    }

    /* Test 6: a value that does not fit the column's DuckDB type is an error, not another value; a null is a null */
    {
        AuraColumnSpec specs[2];
        memset(specs, 0, sizeof(specs));
        specs[0] = decimal_spec("dec", 16, 4, 2);
        specs[1].name = "ts"; specs[1].type.type = AURA_T_TIMESTAMP; specs[1].type.unit = AURA_UNIT_S;
        strcpy(specs[1].type.tz, "UTC");
        int64_t fits[3][2] = {{-9999, -1}, {9999, 0}, {0, 0}}, wide[3][2] = {{1, 0}, {100000, 0}, {0, 0}};
        int64_t ts_fits[3] = {-1, 1700000000, 0}, ts_wide[3] = {0, 10000000000000, 0}; /* seconds; DuckDB: microseconds */
        const void *good[2] = {fits, ts_fits}, *bad_dec[2] = {wide, ts_fits}, *bad_ts[2] = {fits, ts_wide};
        Scan s;
        assert(write_table(p1, specs, 2, good, 3, -1));
        scan_open(&con, p1, NULL, &s);
        assert(s.fi.error[0] == '\0');
        assert(((const int16_t *)s.ch.vecs[0].data)[0] == -9999 && ((const int16_t *)s.ch.vecs[0].data)[1] == 9999);
        assert(((const int64_t *)s.ch.vecs[1].data)[0] == -1000000 &&
               ((const int64_t *)s.ch.vecs[1].data)[1] == 1700000000000000);
        scan_close(&s);
        assert(write_table(p1, specs, 2, bad_dec, 3, -1));
        scan_open(&con, p1, NULL, &s);
        assert(strstr(s.fi.error, "column 'dec': a value does not fit"));
        scan_close(&s);
        assert(write_table(p1, specs, 2, bad_ts, 3, -1));
        scan_open(&con, p1, NULL, &s);
        assert(strstr(s.fi.error, "column 'ts': a value does not fit"));
        scan_close(&s);
        for (uint8_t scale = 0; scale <= 2; scale += 2) {
            write_wide_lane(p1, scale);
            scan_open(&con, p1, NULL, &s);
            assert(s.bi.col_types[0].type == (scale ? DUCKDB_TYPE_DECIMAL : DUCKDB_TYPE_BIGINT));
            assert(strstr(s.fi.error, "column 'x': a value does not fit"));
            scan_close(&s);
        }
        /* only the null row 2 is read; under a null the file has the value before it, here one that does not fit */
        const void *bad[2] = {wide, ts_wide};
        assert(write_table(p1, specs, 2, bad, 3, 2));
        scan_open(&con, p1, "ts=NULL", &s);
        assert(s.fi.error[0] == '\0' && s.ch.size == 1);
        assert(s.ch.vecs[0].validity[0] == ~(uint64_t)1 && s.ch.vecs[1].validity[0] == ~(uint64_t)1);
        scan_close(&s);
    }

    for (int i = 0; i < con.nfuncs; i++) free(con.funcs[i].name);
    remove(p1); remove(p2); remove(pbook); rmdir(dir);
    printf("duckdb extension tests passed (glob + projection + start/end + where + read_aura_book + decimals)!\n");
    return 0;
}
