/* Hostile-file fuzzer for the Aura reader: file bytes nobody vouches for, through every read entry point.

   fuzz_hostile <seed_dir> <seed_number> <seconds> <crash_dir>     mutate the seed files and read the mutants
   fuzz_hostile --file <seed_number> <file>...                     read the given files as they are (regressions)

   Build and run: tests/fuzz/run.sh (CONTRIBUTING.md, "Fuzzing the reader"). Built with ASan + UBSan, so a read or
   write outside a buffer, an overflow or a bad shift inside the core stops the run; the fuzzer also checks that
   every buffer a result hands out is as long as the result says (a binding wraps them without looking), that
   offsets do not decrease and that dictionary ids are inside the dictionary. A read that takes longer than the
   time limit counts as a hang. On any of these the input is written to <crash_dir> as
   <why>-s<seed_number>-e<execution>, and the process exits non-zero.

   The run is deterministic for a seed number: the same seed files (sorted by name) and number give the same
   inputs and the same read options in the same order; only how far it gets depends on <seconds>. Each file is
   opened with and without CRC verification: without it a mutation reaches the decoders, which is what an
   attacker who recomputes the checksums gets.

   The notes area and the plan are read on every opened file (aura_file_notes, aura_file_note, aura_file_plan,
   aura_plan_text, aura_plan_parse: the text of a plan parses back to the same plan; a damaged notes area never
   stops an open). The plan text parser also gets text nobody vouches for (`aura write --plan` takes a file from
   the user): the text of the opened file's plan with bytes and words changed, and the plan text stored in the file.
   Every plan the parser accepts for the fuzzer's own small table is used to write that table, and the file must
   read back value for value: a wrong plan may cost size, never data.

   Not a memory test of the allocator: a file may honestly hold very many rows in few bytes, so inputs that claim
   more than MAX_ROWS rows or MAX_CELLS values are opened and inspected but not decoded. */
#define _GNU_SOURCE
#include "aura.h"
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#if defined(__SANITIZE_ADDRESS__)
#define FUZZ_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define FUZZ_ASAN 1
#endif
#endif
#ifdef FUZZ_ASAN
#include <sanitizer/asan_interface.h>
#endif

#define MAX_ROWS   (1LL << 20)  /* rows (and level rows) of an input that is decoded */
#define MAX_CELLS  (1LL << 24)  /* rows x columns of an input that is decoded */
#define MAX_FILE  (1 << 22)
#define MAX_SEEDS  512
#define TIME_LIMIT 30           /* seconds per input, sanitizer build on a loaded machine; the seeds take well under 1 */

static uint8_t cur[MAX_FILE];
static volatile size_t cur_len;
static char crash_dir[512];
static volatile uint64_t exec_no;
static int seed_number;
static uint64_t cnt_open, cnt_decoded, cnt_too_big, cnt_plans, cnt_plan_writes;

/* xorshift128+: one stream for the mutations, one for the read options of the current execution */
typedef struct { uint64_t s[2]; } Rng;
static Rng mut_rng, opt_rng;
static uint64_t rng_next(Rng *r) {
    uint64_t s1 = r->s[0];
    const uint64_t s0 = r->s[1];
    r->s[0] = s0;
    s1 ^= s1 << 23;
    r->s[1] = s1 ^ s0 ^ (s1 >> 18) ^ (s0 >> 5);
    return r->s[1] + s0;
}
static void rng_seed(Rng *r, uint64_t a, uint64_t b) {
    r->s[0] = 0x9E3779B97F4A7C15ULL ^ (a * 0xBF58476D1CE4E5B9ULL);
    r->s[1] = 0x94D049BB133111EBULL + b * 0xD6E8FEB86659FD93ULL + a;
    for (int i = 0; i < 20; i++) rng_next(r);
}
static uint64_t mrn(uint64_t n) { return n ? rng_next(&mut_rng) % n : 0; }
static uint64_t orn(uint64_t n) { return n ? rng_next(&opt_rng) % n : 0; }

static char where[256]; /* what was being checked, for the report */

static void dump(const char *why) {
    char path[700], msg[800];
    snprintf(path, sizeof path, "%s/%s-s%d-e%llu", crash_dir, why, seed_number, (unsigned long long)exec_no);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        ssize_t r = write(fd, cur, cur_len);
        (void)r;
        close(fd);
    }
    int n = snprintf(msg, sizeof msg, "\n[fuzz] %s: input saved to %s (%zu bytes); rerun: fuzz_hostile --file %d %s\n",
                     why, path, (size_t)cur_len, seed_number, path);
    ssize_t r = write(2, msg, (size_t)n);
    (void)r;
}
static void on_abort(int sig) { (void)sig; dump("abort"); _exit(134); }
static void on_fault(int sig) { (void)sig; dump("fault"); _exit(139); }
static void on_alarm(int sig) { (void)sig; dump("timeout"); _exit(142); }

/* A result that would mislead a binding: say what, then stop like a sanitizer report does */
static const char *fail_text; /* a text the failing check was given (a plan text), printed with the failure */
static void fail(const char *what) {
    fprintf(stderr, "\n[fuzz] bad result: %s (%s)\n", what, where);
    if (fail_text) fprintf(stderr, "[fuzz] the text:\n%s\n[fuzz] the core's last error: %s\n", fail_text, aura_last_error());
    abort();
}

/* Every byte of [p, p + n) must be readable */
static void touch(const void *p, int64_t n, const char *what) {
    if (n < 0) fail(what);
    if (n == 0) return;
    if (!p) fail(what);
#ifdef FUZZ_ASAN
    if (__asan_region_is_poisoned((void *)(uintptr_t)p, (size_t)n)) {
        fprintf(stderr, "\n[fuzz] %s: %lld bytes claimed, not all of them allocated (%s)\n", what, (long long)n, where);
        volatile uint8_t x = ((const volatile uint8_t *)p)[n - 1]; /* the sanitizer's own report, when it is the end */
        (void)x;
        abort();
    }
#else
    const volatile uint8_t *b = (const volatile uint8_t *)p;
    uint8_t acc = 0;
    for (int64_t i = 0; i < n; i++) acc ^= b[i];
    (void)acc;
#endif
}

static int64_t offset_at(const void *offs, int w, int64_t i) {
    return w == 8 ? ((const int64_t *)offs)[i] : (int64_t)((const int32_t *)offs)[i];
}
/* n + 1 offsets of width w that start at or above 0 and never decrease; returns the last */
static int64_t check_offsets(const void *offs, int w, int64_t n, const char *what) {
    if (w != 4 && w != 8) fail("offsets width is neither 4 nor 8");
    touch(offs, (n + 1) * w, what);
    int64_t prev = offset_at(offs, w, 0);
    if (prev < 0) fail("negative first offset");
    for (int64_t i = 1; i <= n; i++) {
        const int64_t o = offset_at(offs, w, i);
        if (o < prev) fail("offsets decrease");
        prev = o;
    }
    return prev;
}

static int row_is_null(const AuraArrayOut *o, uint32_t flags, int64_t r) {
    if (!o->validity) return 0;
    return (flags & AURA_OUT_NULL_BYTES) ? o->validity[r] != 0 : !((o->validity[r >> 3] >> (r & 7)) & 1);
}

/* levels: the result has one row per message (the levels view, a scanned book), so its level counts have `rows` entries */
static void check_result(const AuraResult *r, uint32_t flags, int levels) {
    const int64_t rows = aura_result_rows(r);
    const uint32_t nc = aura_result_ncolumns(r);
    if (rows < 0) fail("negative row count");
    for (uint32_t i = 0; i < nc; i++) {
        const AuraArrayOut *o = aura_result_column(r, i);
        if (!o) fail("a result column is NULL");
        snprintf(where, sizeof where, "result column %u '%.64s' type %u values_type %u length %lld list %u value_bytes %u flags 0x%x",
                 i, o->name ? o->name : "", o->type.type, o->values_type, (long long)o->length, o->list_size, o->value_bytes, flags);
        if (o->name) (void)strlen(o->name);
        const int64_t n = o->length, per = o->list_size ? (int64_t)o->list_size : 1;
        if (n < 0 || o->null_count < 0 || o->null_count > n * per) fail("length or null count out of range");
        if (o->validity) touch(o->validity, (flags & AURA_OUT_NULL_BYTES) ? n : (n + 7) / 8, "validity");
        if (o->offsets) {
            const int64_t bytes = check_offsets(o->offsets, o->offsets_width, n, "text offsets");
            touch(o->values, bytes, "text bytes");
        } else if (o->value_bytes) {
            touch(o->values, n * per * (int64_t)o->value_bytes, "values");
        } else if (o->values_type == AURA_T_BOOL && o->values) {
            touch(o->values, (n + 7) / 8, "bool bitmap");
        }
        if (o->dict_offsets) {
            if (o->dict_len < 0) fail("negative dictionary length");
            const int64_t bytes = check_offsets(o->dict_offsets, o->dict_offsets_width, o->dict_len, "dictionary offsets");
            touch(o->dict_bytes, bytes, "dictionary bytes");
            if (o->values_type == AURA_T_INT32 && o->value_bytes == 4 && o->values) {
                const int32_t *ids = (const int32_t *)o->values;
                for (int64_t k = 0; k < n; k++)
                    if (!row_is_null(o, flags, k) && (ids[k] < 0 || ids[k] >= o->dict_len)) fail("dictionary id outside the dictionary");
            }
        }
    }
    where[0] = 0;
    for (uint32_t g = 0; g < AURA_MAX_GROUPS; g++) {
        const int64_t *c = aura_result_level_counts(r, g);
        if (c && levels) touch(c, rows * 8, "level counts");
    }
    const uint8_t *grp = aura_result_groups(r);
    if (grp) touch(grp, rows, "groups");
    int64_t b0, b1;
    aura_result_blocks(r, &b0, &b1);
}

/* A filter value of the kind column o takes: the value of its row `row` where that is simple, else a constant */
static AuraValue value_for(const AuraArrayOut *o, uint32_t flags, int64_t row) {
    AuraValue v;
    memset(&v, 0, sizeof v);
    static const char dec[] = "12.50", stamp[] = "2026-01-07T14:30:00Z";
    static const uint8_t sixteen[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    const int have = row < o->length && !o->list_size && !row_is_null(o, flags, row);
    const uint8_t *p = (const uint8_t *)o->values;
    switch (o->type.type) {
    case AURA_T_NULL: v.kind = AURA_V_NULL; break;
    case AURA_T_BOOL: v.kind = AURA_V_BOOL; v.i = (int64_t)orn(2); break;
    case AURA_T_FLOAT16: case AURA_T_FLOAT32: case AURA_T_FLOAT64:
        v.kind = AURA_V_FLOAT;
        v.f = 1.5;
        if (have && p && o->values_type == AURA_T_FLOAT64 && o->value_bytes == 8) memcpy(&v.f, p + 8 * row, 8);
        if (v.f != v.f || v.f - v.f != 0) v.f = 0.0; /* a bound must be finite */
        break;
    case AURA_T_DECIMAL: v.kind = AURA_V_DECIMAL; v.text = dec; v.len = (int64_t)sizeof dec - 1; break;
    case AURA_T_STRING: case AURA_T_BINARY:
        v.kind = o->type.type == AURA_T_STRING ? AURA_V_TEXT : AURA_V_BYTES;
        v.text = stamp;
        v.len = 4;
        if (have && p && o->offsets) {
            const int64_t a = offset_at(o->offsets, o->offsets_width, row), b = offset_at(o->offsets, o->offsets_width, row + 1);
            v.text = (const char *)p + a;
            v.len = b - a;
        }
        break;
    case AURA_T_FIXED_BINARY: case AURA_T_UUID:
        v.kind = AURA_V_BYTES;
        v.text = (const char *)sixteen;
        v.len = 16;
        if (have && p && o->value_bytes && !o->offsets) { v.text = (const char *)p + (int64_t)o->value_bytes * row; v.len = o->value_bytes; }
        break;
    default: /* integers, timestamps, dates, times, durations */
        v.kind = AURA_V_INT;
        v.i = (int64_t)orn(5) - 2;
        if (have && p && !o->offsets && o->value_bytes >= 1 && o->value_bytes <= 8 && o->values_type != AURA_T_DECIMAL) {
            int64_t x = 0;
            memcpy(&x, p + (int64_t)o->value_bytes * row, o->value_bytes);
            const int sh = 64 - 8 * (int)o->value_bytes;
            const int uns = o->values_type >= AURA_T_UINT8 && o->values_type <= AURA_T_UINT64;
            v.i = uns ? (int64_t)((uint64_t)x) : (int64_t)((uint64_t)x << sh) >> sh;
            if (o->values_type == AURA_T_UINT64) { v.kind = AURA_V_UINT; v.u = (uint64_t)x; }
        }
        if (orn(8) == 0) { v.kind = AURA_V_TEXT; v.text = stamp; v.len = (int64_t)sizeof stamp - 1; }
    }
    if (orn(10) == 0) v.kind = AURA_V_NULL;
    return v;
}

static uint32_t pick_flags(void) {
    static const uint32_t all[] = {AURA_OUT_BOOL_BYTES, AURA_OUT_NULL_BYTES, AURA_OUT_TICKS, AURA_OUT_DEC_F64,
                                   AURA_OUT_TEXT_DICT, AURA_OUT_TEXT_DICT_HELD, AURA_OUT_WIDE};
    uint32_t f = 0;
    if (orn(3) == 0) return 0;
    for (size_t i = 0; i < sizeof all / sizeof *all; i++)
        if (orn(3) == 0) f |= all[i];
    return f;
}

/* aura_read with opt; the result is checked and returned (NULL when the read failed, which is fine) */
static AuraResult *read_view(const AuraFile *f, const AuraReadOptions *opt) {
    AuraResult *r = NULL;
    const int rc = aura_read(f, opt, &r);
    if (rc != 0) {
        (void)strlen(aura_last_error());
        if (r) fail("a failed read left a result");
        return NULL;
    }
    if (!r) fail("a successful read gave no result");
    check_result(r, opt ? opt->out_flags : 0, opt && opt->view == AURA_VIEW_LEVELS);
    return r;
}

static void scan_all(const AuraFile *f, const AuraReadOptions *opt) {
    AuraScan *s = NULL;
    if (aura_scan_open(&s, f, opt) != 0) return;
    const AuraResult *r = NULL;
    int64_t blk = -1;
    int rc;
    while ((rc = aura_scan_next(s, &r, &blk)) == 1) {
        if (!r) fail("a scan step gave no result");
        check_result(r, opt ? opt->out_flags : 0, aura_file_schema(f)->num_groups > 0);
        if (orn(64) == 0) break; /* closing a scan that still has blocks decoding */
    }
    aura_scan_close(s);
}

/* The replay arrays: every array as long as its block says, then the core's batched apply and the inline step on
   them. The inline step does no checks by contract (aura.h), so the arrays themselves must be safe. A book with
   several values per level: read with all of them, with the first alone or with a random choice; every value's
   rows and the starting book in front of them, the step over the book of sources and the batched call with
   sources, each value read at the sources they give. */
static volatile uint64_t value_sink; /* the values read at the sources are used */
static void replay_all(const AuraFile *f, int64_t nb, int nthreads, int verify) {
    AuraReplay *rp = NULL;
    uint32_t flags = orn(2) ? AURA_REPLAY_GROUP_COLUMNS : 0;
    const uint64_t pick = orn(4); /* all values, all, the first alone, a random choice */
    if (pick == 2) flags |= AURA_REPLAY_FIRST_VALUE;
    else if (pick == 3) flags |= (uint32_t)orn(128) << 9;
    int64_t b0 = 0, b1 = nb;
    if (nb > 1 && orn(4) == 0) { b0 = (int64_t)orn((uint64_t)nb); b1 = b0 + 1 + (int64_t)orn((uint64_t)(nb - b0)); }
    if (aura_file_read_replay(f, b0, b1, nthreads, verify, flags, &rp) != 0) {
        if (rp) fail("a failed replay read left a result");
        return;
    }
    if (!rp) fail("a successful replay read gave no result");
    const int64_t nblk = aura_replay_num_blocks(rp), ngroups = aura_replay_groups(rp);
    const int64_t *grows = aura_replay_group_rows(rp);
    if (nblk < 0 || ngroups < 0) fail("negative replay counts");
    touch(grows, ngroups * 8, "replay group rows");
    const AuraSchema *s = aura_file_schema(f);
    for (uint32_t c = 0; c < s->num_columns; c++) {
        const uint8_t *nulls = NULL;
        const void *col = aura_replay_group_column(rp, c, &nulls);
        if (col && s->columns[c].phys_kind == AURA_KIND_INT64) touch(col, ngroups * 8, "replay group column");
        if (nulls) touch(nulls, ngroups, "replay group column nulls");
    }
    const int32_t nv = aura_replay_values(rp);
    if (nv < 1 || nv > 8 || (pick == 2 && nv != 1)) fail("replay value count");
    for (int32_t j = 0; j <= nv; j++) {
        const int32_t c = aura_replay_value_column(rp, j);
        if (j < nv ? (c < 0 || (uint32_t)c >= s->num_columns || aura_replay_column_state(rp, (uint32_t)c) != AURA_REPLAY_COL_VALUE)
                   : c != -1)
            fail("replay value column");
    }
    for (uint32_t c = 0; c <= s->num_columns; c++) {
        const int st = aura_replay_column_state(rp, c);
        if (st < AURA_REPLAY_COL_OTHER || st > AURA_REPLAY_COL_PER_ROW) fail("replay column state");
    }
    int64_t total_rows = 0;
    for (int64_t i = 0; i < nblk; i++) {
        const AuraReplayBlock *o = aura_replay_block(rp, i);
        if (!o) fail("a replay block is NULL");
        if (o->rows < 0 || o->groups < 0 || o->levels < 0 || o->bid_levels < 0 || o->bid_levels > o->levels || o->clears < 0)
            fail("replay block counts out of range");
        if (o->group0 < 0 || o->group0 + o->groups > ngroups || o->row0 != total_rows) fail("replay block position out of range");
        if (o->index_width != 16 && o->index_width != 32) fail("replay index width");
        if (o->size_width != 32 && o->size_width != 64) fail("replay size width");
        total_rows += o->rows;
        touch(o->index, o->rows * (o->index_width / 8), "replay index");
        touch(o->size, o->rows * (o->size_width / 8), "replay size");
        touch(o->price, o->levels * 8, "replay price");
        touch(o->start, o->levels * (o->size_width / 8), "replay start");
        touch(o->clear_group, o->clears * 4, "replay clear groups");
        touch(o->clear_index, o->clears * 4, "replay clear indexes");
        if (o->values != nv || o->value[0] != o->size || o->value_start[0] != o->start || o->value_width[0] != o->size_width)
            fail("replay values of a block");
        for (int32_t j = 0; j < nv; j++) {
            if (o->value_width[j] != 32 && o->value_width[j] != 64) fail("replay value width");
            touch(o->value[j], o->rows * (o->value_width[j] / 8), "replay value rows");
            touch(o->value_start[j], o->levels * (o->value_width[j] / 8), "replay value starting book");
            if (nv > 1) { /* the starting book and a zero sit right in front of the rows */
                const int64_t es = o->value_width[j] / 8;
                if ((const uint8_t *)o->value_start[j] + (o->levels + 1) * es != (const uint8_t *)o->value[j])
                    fail("replay value starting book is not in front of its rows");
                if (aura_value_at(o, j, -1) != 0) fail("replay value at source -1 is not 0");
            }
        }
        int64_t in_groups = 0;
        for (int64_t g = 0; g < o->groups; g++) {
            if (grows[o->group0 + g] < 0) fail("negative replay group rows");
            in_groups += grows[o->group0 + g];
        }
        if (in_groups != o->rows) fail("replay groups do not add up to the block's rows");
        /* the inline step: one row at a time, the group's clears after its rows */
        const uint16_t *i16 = (const uint16_t *)o->index;
        const uint32_t *i32 = (const uint32_t *)o->index;
        int64_t row = 0, cl = 0;
        if (nv > 1) { /* several values: the book of sources, every value read at both bests after every group */
            int32_t *src = (int32_t *)malloc((size_t)(o->levels + 1) * sizeof *src);
            if (src) {
                AuraStepV st = aura_stepv_start(o, src);
                uint64_t sum = 0;
                for (int64_t g = 0; g < o->groups; g++) {
                    for (int64_t e = row + grows[o->group0 + g]; row < e; row++)
                        aura_stepv(&st, o->index_width == 16 ? i16[row] : i32[row], aura_value_at(o, 0, row) > 0, row);
                    const int64_t c0 = cl;
                    while (cl < o->clears && o->clear_group[cl] == (uint32_t)g) cl++;
                    if (cl > c0) st = aura_stepv_clear(st, o->clear_index + c0, cl - c0);
                    if (st.bid > st.levels || st.ask > st.levels || st.bid_src < -o->levels - 1 || st.bid_src >= o->rows ||
                        st.ask_src < -o->levels - 1 || st.ask_src >= o->rows)
                        fail("inline step with values: best or source outside the block");
                    for (int32_t j = 0; j < nv; j++) sum += (uint64_t)(aura_value_at(o, j, st.bid_src) ^ aura_value_at(o, j, st.ask_src));
                }
                value_sink += sum;
                free(src);
            }
            row = 0;
            cl = 0;
        }
        if (o->size_width == 32) {
            uint32_t *book = (uint32_t *)malloc((size_t)(o->levels + 1) * sizeof *book);
            if (!book) continue;
            AuraStep st = aura_step_start(o, book);
            const uint32_t *sz = (const uint32_t *)o->size;
            for (int64_t g = 0; g < o->groups; g++) {
                for (int64_t e = row + grows[o->group0 + g]; row < e; row++) {
                    const uint32_t ix = o->index_width == 16 ? i16[row] : i32[row];
                    if (g & 1) aura_step(&st, ix, sz[row]);
                    else aura_step_levels(&st, ix, sz[row]);
                }
                const int64_t c0 = cl;
                while (cl < o->clears && o->clear_group[cl] == (uint32_t)g) cl++;
                if (cl > c0) st = aura_step_clear(st, o->clear_index + c0, cl - c0);
            }
            if (st.bid > st.levels || st.ask > st.levels) fail("inline step: best outside the book");
            free(book);
        } else {
            int64_t *book = (int64_t *)malloc((size_t)(o->levels + 1) * sizeof *book);
            if (!book) continue;
            AuraStep64 st = aura_step64_start(o, book);
            const int64_t *sz = (const int64_t *)o->size;
            for (int64_t g = 0; g < o->groups; g++) {
                for (int64_t e = row + grows[o->group0 + g]; row < e; row++) {
                    const uint32_t ix = o->index_width == 16 ? i16[row] : i32[row];
                    if (g & 1) aura_step64(&st, ix, sz[row]);
                    else aura_step64_levels(&st, ix, sz[row]);
                }
                const int64_t c0 = cl;
                while (cl < o->clears && o->clear_group[cl] == (uint32_t)g) cl++;
                if (cl > c0) st = aura_step64_clear(st, o->clear_index + c0, cl - c0);
            }
            if (st.bid > st.levels || st.ask > st.levels) fail("inline step: best outside the book");
            free(book);
        }
    }
    /* the core's apply: batches of rows with the bests after every row, whole groups, the top of the book, and the
       calls for backtest logic (the top once per message, the rows that changed it, the top at a list of times: the
       message times are a column of the file or the group counts, the asks random, neither sorted) */
    const int64_t *clock = grows;
    for (uint32_t c = 0; c < s->num_columns && (flags & AURA_REPLAY_GROUP_COLUMNS); c++)
        if (s->columns[c].phys_kind == AURA_KIND_INT64 && aura_replay_group_column(rp, c, NULL)) {
            clock = (const int64_t *)aura_replay_group_column(rp, c, NULL);
            break;
        }
    AuraReplayBook *bk = NULL;
    if (aura_replay_book_open(rp, &bk) == 0 && bk) {
        enum { BATCH = 512 };
        uint32_t bi[BATCH], ai[BATCH];
        int32_t s0[BATCH], s1[BATCH];
        int64_t bs[BATCH], as[BATCH], px[4][8], vals[BATCH], bv[8], av[8];
        static int64_t xb[8][BATCH], xa[8][BATCH];
        AuraBest best;
        uint32_t crow[BATCH], cgrp[BATCH];
        int64_t rend[BATCH], asks[BATCH];
        const AuraTops tops = {bi, ai, bs, as, nv > 1 ? s0 : NULL, nv > 1 ? s1 : NULL};
        const int with_best = (int)orn(2);
        for (int64_t guard = 0; guard < 4 * MAX_ROWS; guard++) {
            int64_t did;
            const uint64_t how = orn(7);
            if (how == 0) did = aura_replay_book_groups(bk, 1 + (int64_t)orn(40));
            else if (how >= 4) { /* the calls for backtest logic: every answer inside the block they name */
                const int64_t n = 1 + (int64_t)orn(BATCH);
                int64_t k = 0, ablk = -1;
                const AuraTops *tp = how == 4 && orn(8) == 0 ? NULL : &tops; /* messages applied without answers */
                if (how == 4) k = did = aura_replay_book_messages(bk, n, tp, orn(2) ? rend : NULL);
                else if (how == 5) did = aura_replay_book_changes(bk, n, (int)orn(2), &tops, crow, orn(2) ? cgrp : NULL, &k);
                else {
                    int64_t t0 = (int64_t)orn(1 << 16) - 256;
                    const int64_t stride = (int64_t)orn(64);
                    for (int64_t i = 0; i < n; i++) asks[i] = orn(16) ? (t0 += (int64_t)orn((uint64_t)stride + 1)) : (int64_t)orn(1 << 16);
                    k = did = aura_replay_book_at(bk, clock, asks, n, &tops, &ablk);
                }
                if (did < 0 || k < 0 || k > n) { if (did >= 0) fail("backtest call: more answers than asked"); break; }
                if (aura_replay_book_best(bk, &best) != 0) fail("replay position after a backtest call");
                if (how == 6 ? (ablk < 0 || ablk >= nblk) : (did > 0 && best.block >= nblk)) fail("backtest call: block out of range");
                const AuraReplayBlock *o = aura_replay_block(rp, how == 6 ? ablk : best.block);
                for (int64_t i = 0; o && tp && i < k; i++) {
                    if (bi[i] > (uint32_t)o->levels || ai[i] > (uint32_t)o->levels) fail("backtest call: best outside the block");
                    if (nv > 1 && (s0[i] < -o->levels - 1 || s0[i] >= o->rows || s1[i] < -o->levels - 1 || s1[i] >= o->rows))
                        fail("backtest call: source outside the block");
                    if (how == 5 && (crow[i] >= (uint64_t)o->rows || (i && crow[i] <= crow[i - 1]))) fail("backtest call: changed rows out of order");
                }
                if (did == 0 && (best.block >= nblk || orn(8) == 0)) break;
                continue;
            }
            else if (how == 1 && nv > 1) {
                did = aura_replay_book_rows_src(bk, 1 + (int64_t)orn(BATCH), bi, ai, bs, as, s0, s1);
                if (did > 0) { /* the rows are of the block the position is in: its values at the sources */
                    if (aura_replay_book_best(bk, &best) != 0 || best.block < 0 || best.block >= nblk) fail("replay position after rows");
                    const AuraReplayBlock *o = aura_replay_block(rp, best.block);
                    for (int64_t k = 0; k < did; k++)
                        if (s0[k] < -o->levels - 1 || s0[k] >= o->rows || s1[k] < -o->levels - 1 || s1[k] >= o->rows)
                            fail("batched apply: source outside the block");
                    const int32_t j = (int32_t)orn((uint64_t)nv);
                    aura_replay_values_at(o, j, orn(2) ? s0 : s1, did, vals);
                    value_sink += (uint64_t)vals[0];
                }
            } else if (how == 2 && nv > 1) { /* the values themselves, some left out */
                void *ob[8], *oa[8];
                const uint64_t leave = orn(256) & ~1ull;
                for (int32_t j = 0; j < 8; j++) {
                    ob[j] = j < nv && !((leave >> j) & 1) ? (void *)xb[j] : NULL;
                    oa[j] = ob[j] ? (void *)xa[j] : NULL;
                }
                did = aura_replay_book_rows_values(bk, 1 + (int64_t)orn(BATCH), bi, ai, s0, s1, ob, oa);
            } else {
                if (how == 1 && aura_replay_book_rows_src(bk, 1, bi, ai, bs, as, s0, s1) != AURA_ERR_ARGS)
                    fail("sources asked of a read with one value");
                did = aura_replay_book_rows(bk, 1 + (int64_t)orn(BATCH), with_best ? bi : NULL, with_best ? ai : NULL,
                                            with_best ? (void *)bs : NULL, with_best ? (void *)as : NULL);
            }
            if (did < 0) break;
            if (aura_replay_book_best(bk, &best) != 0) break;
            if (orn(8) == 0 && aura_replay_book_best_values(bk, bv, av) != 0) fail("best values");
            if (did == 0 && best.block >= nblk) break; /* the end of the read */
            if (orn(16) == 0) aura_replay_book_top(bk, 8, px[0], px[1], px[2], px[3]);
            if (did == 0 && orn(8) == 0) break; /* empty groups and block ends give 0 too: do not spin on them */
        }
        aura_replay_book_close(bk);
    }
    aura_replay_free(rp);
}

/* The stored-form block read under aura_read, which book tools still call with their own buffers */
static void read_stored(const AuraFile *f, const AuraSchema *s, int64_t np, int64_t nc, int64_t nb, int nthreads, int verify) {
    static AuraColOut outs[AURA_MAX_COLUMNS];
    static void *bufs[AURA_MAX_COLUMNS];
    AuraMask m;
    memset(&m, 0, sizeof m);
    memset(outs, 0, sizeof outs);
    memset(bufs, 0, sizeof bufs);
    const uint64_t pick = rng_next(&opt_rng) | rng_next(&opt_rng);
    for (uint32_t i = 0; i < s->num_columns; i++) {
        if (!((pick >> (i & 63)) & 1)) continue;
        m.w[i / 64] |= 1ULL << (i % 64);
        const size_t n = (size_t)(s->columns[i].axis ? nc : np) + 1;
        bufs[i] = malloc(n * 16);
        outs[i].data = bufs[i];
        outs[i].nulls = (uint8_t *)malloc(n);
        outs[i].hi = (int64_t *)malloc(n * 8);
        outs[i].out_is_f64 = (uint8_t)(orn(4) == 0);
    }
    int64_t *gc[AURA_MAX_GROUPS] = {0};
    for (int g = 0; g < s->num_groups && g < AURA_MAX_GROUPS; g++) gc[g] = (int64_t *)malloc(sizeof(int64_t) * (size_t)(np + 1));
    aura_file_read_blocks(f, 0, nb, &m, outs, s->num_groups ? gc : NULL, nthreads, verify);
    for (uint32_t i = 0; i < s->num_columns; i++) { free(bufs[i]); free(outs[i].nulls); free(outs[i].hi); }
    for (int g = 0; g < AURA_MAX_GROUPS; g++) free(gc[g]);
    if (s->num_groups > 0) {
        const int32_t depth = 1 + (int32_t)orn(64);
        const size_t n = (size_t)(np + 1) * (size_t)depth * 8;
        int64_t *ts = (int64_t *)malloc(sizeof(int64_t) * (size_t)(np + 1));
        uint8_t *tsn = (uint8_t *)malloc((size_t)np + 1);
        void *o[4];
        for (int k = 0; k < 4; k++) o[k] = malloc(n);
        aura_file_read_depth_ex(f, 0, nb, depth, (int)orn(2), ts, tsn, o[0], o[1], o[2], o[3], nthreads, verify);
        for (int k = 0; k < 4; k++) free(o[k]);
        free(ts);
        free(tsn);
    }
}

/* ---- The notes area, the plan and the plan text parser ---------------------------------------------------- */
/* The fuzzer's own table for writes with a plan: a clock, two decimal prices, integers with nulls, a flag, words,
   integers as text. Every plan the parser accepts for these columns must store it exactly. */
#define PT_ROWS 257
static int64_t pt_ts[PT_ROWS], pt_n[PT_ROWS];
static double pt_a[PT_ROWS], pt_b[PT_ROWS];
static uint8_t pt_flag[PT_ROWS], pt_n_null[PT_ROWS], pt_w_null[PT_ROWS];
static int32_t pt_w_off[PT_ROWS + 1], pt_d_off[PT_ROWS + 1];
static char pt_w_bytes[PT_ROWS * 8], pt_d_bytes[PT_ROWS * 12];
static char *pt_base; /* the plan text the writer chooses for the table */
static const char *const pt_names[7] = {"ts", "a", "b", "n", "flag", "w", "d"};

static void pt_arrays(AuraColumnSpec *spec, AuraArrayIn *arr, int64_t row0) {
    static const uint8_t types[7] = {AURA_T_INT64, AURA_T_FLOAT64, AURA_T_FLOAT64, AURA_T_INT64, AURA_T_BOOL, AURA_T_STRING,
                                     AURA_T_STRING};
    memset(spec, 0, 7 * sizeof *spec);
    memset(arr, 0, 7 * sizeof *arr);
    for (int c = 0; c < 7; c++) {
        spec[c].name = pt_names[c];
        spec[c].type.type = types[c];
        arr[c].offset = row0;
        arr[c].flags = c == 4 ? AURA_IN_BOOL_BYTES : (c == 3 || c == 5) ? AURA_IN_NULL_BYTES : 0;
    }
    arr[0].values = pt_ts; arr[1].values = pt_a; arr[2].values = pt_b; arr[3].values = pt_n; arr[4].values = pt_flag;
    arr[3].validity = pt_n_null;
    arr[5].values = pt_w_bytes; arr[5].offsets = pt_w_off; arr[5].validity = pt_w_null;
    arr[6].values = pt_d_bytes; arr[6].offsets = pt_d_off;
}

static void pt_init(void) {
    static const char *const words[5] = {"", "bid", "ask", "a longer one", "7"};
    uint64_t x = 88172645463325252ULL;
    int64_t t = 1700000000000LL, px = 250000;
    for (int r = 0; r < PT_ROWS; r++) {
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        t += (int64_t)(x % 50);
        px += (int64_t)((x >> 8) % 5) - 2;
        pt_ts[r] = t;
        pt_a[r] = (double)px / 100.0;
        pt_b[r] = (double)(px + 1 + (int64_t)((x >> 16) % 3)) / 100.0;
        if (r % 61 == 60) pt_b[r] = 0.1 + 0.2;          /* off every short decimal scale */
        if (r == 100) pt_a[r] = -0.0;
        pt_n[r] = (int64_t)((x >> 24) % 1000) - 500;
        pt_n_null[r] = (uint8_t)((x >> 40) % 13 == 0);
        pt_flag[r] = (uint8_t)((x >> 44) & 1);
        pt_w_null[r] = (uint8_t)((x >> 45) % 17 == 0);
        const char *w = words[(x >> 50) % 5];
        memcpy(pt_w_bytes + pt_w_off[r], w, strlen(w));
        pt_w_off[r + 1] = pt_w_off[r] + (int32_t)strlen(w);
        char d[16];
        int dl = r % 37 == 36 ? snprintf(d, sizeof d, "n/a") : snprintf(d, sizeof d, "%lld", (long long)((x >> 20) % 100000) - 300);
        memcpy(pt_d_bytes + pt_d_off[r], d, (size_t)dl);
        pt_d_off[r + 1] = pt_d_off[r] + dl;
    }
    AuraColumnSpec spec[7];
    AuraArrayIn arr[7];
    AuraWriter *w = NULL;
    uint8_t *plan = NULL;
    int64_t plen = 0;
    pt_arrays(spec, arr, 0);
    if (aura_writer_open(&w, NULL, NULL, 0, NULL) != 0 || aura_writer_write_named(w, spec, arr, 7, PT_ROWS) != 0 ||
        aura_writer_finish(w) != 0 || aura_writer_plan(w, &plan, &plen) != 0 || aura_plan_text(plan, plen, &pt_base) != 0) {
        fprintf(stderr, "[fuzz] cannot write the plan table: %s\n", aura_last_error());
        exit(2);
    }
    aura_free(plan);
    aura_writer_close(w);
}

/* Write the table with `plan` (in one batch or two) and read it back: refused cleanly, or every value as written */
static void plan_write(const uint8_t *plan, int64_t plen) {
    AuraColumnSpec spec[7];
    AuraArrayIn arr[7];
    AuraWriter *w = NULL;
    AuraWriteOptions o;
    memset(&o, 0, sizeof o);
    o.plan = plan;
    o.plan_len = plen;
    o.profile = AURA_PROFILE_DEFAULT;
    snprintf(where, sizeof where, "writing the plan table with a parsed plan");
    if (aura_writer_open(&w, NULL, NULL, 0, &o) != 0) { if (w) fail("a failed writer open left a writer"); return; }
    const int64_t cut = orn(2) ? PT_ROWS : (int64_t)orn(PT_ROWS + 1);
    int rc = 0;
    pt_arrays(spec, arr, 0);
    if (cut > 0 || cut == PT_ROWS) rc = aura_writer_write_named(w, spec, arr, 7, cut);
    if (rc == 0 && cut < PT_ROWS) {
        pt_arrays(spec, arr, cut);
        rc = aura_writer_write_named(w, spec, arr, 7, PT_ROWS - cut);
    }
    if (rc == 0) rc = aura_writer_finish(w);
    if (rc != 0) { (void)strlen(aura_last_error()); aura_writer_close(w); return; } /* a plan that does not fit */
    cnt_plan_writes++;
    int64_t flen = 0;
    const uint8_t *fb = aura_writer_buf_data(w, &flen);
    uint8_t *copy = (uint8_t *)malloc((size_t)flen);
    if (!copy) { aura_writer_close(w); return; }
    memcpy(copy, fb, (size_t)flen);
    aura_writer_close(w);
    AuraFile *f = NULL;
    AuraResult *r = NULL;
    AuraReadOptions ro;
    memset(&ro, 0, sizeof ro);
    ro.out_flags = AURA_OUT_BOOL_BYTES | AURA_OUT_NULL_BYTES;
    ro.nthreads = 1;
    ro.verify_crc = 1;
    if (aura_file_open_mem(&f, copy, flen, 1) != 0) fail("a file written with a plan does not open");
    if (aura_read(f, &ro, &r) != 0 || !r) fail("a file written with a plan does not read");
    if (aura_result_rows(r) != PT_ROWS || aura_result_ncolumns(r) != 7) fail("a file written with a plan lost rows or columns");
    for (uint32_t c = 0; c < 7; c++) {
        const AuraArrayOut *oc = aura_result_column(r, c);
        snprintf(where, sizeof where, "column '%s' of the plan table written with a parsed plan", pt_names[c]);
        if (!oc || strcmp(oc->name, pt_names[c]) || oc->length != PT_ROWS) fail("a column is missing or out of place");
        const uint8_t *in_null = c == 3 ? pt_n_null : c == 5 ? pt_w_null : NULL;
        for (int64_t k = 0; k < PT_ROWS; k++) {
            const int isn = oc->validity ? oc->validity[k] != 0 : 0;
            if (isn != (in_null ? in_null[k] != 0 : 0)) fail("a null moved");
            if (isn) continue;
            int same = 1;
            if (c == 0 || c == 3) same = oc->values_type == AURA_T_INT64 && ((const int64_t *)oc->values)[k] == (c == 0 ? pt_ts : pt_n)[k];
            else if (c == 1 || c == 2) same = oc->values_type == AURA_T_FLOAT64 && !memcmp((const double *)oc->values + k, (c == 1 ? pt_a : pt_b) + k, 8);
            else if (c == 4) same = (((const uint8_t *)oc->values)[k] != 0) == (pt_flag[k] != 0);
            else {
                const int32_t *io = c == 5 ? pt_w_off : pt_d_off;
                const char *ib = c == 5 ? pt_w_bytes : pt_d_bytes;
                const int64_t a = offset_at(oc->offsets, oc->offsets_width, k), z = offset_at(oc->offsets, oc->offsets_width, k + 1);
                same = oc->offsets && z - a == io[k + 1] - io[k] && !memcmp((const char *)oc->values + a, ib + io[k], (size_t)(z - a));
            }
            if (!same) fail("a value changed: a plan cost data");
        }
    }
    where[0] = 0;
    aura_result_free(r);
    aura_file_close(f);
    free(copy);
}

/* Change a plan text the way a person or an attacker would: bytes, and whole words of the plan's own vocabulary */
static size_t plan_mutate(char *t, size_t len, size_t cap) {
    static const char *const vocab[] = {
        "pred=raw", "pred=step", "pred=grid", "pred=flip", "pred=diff(a)", "pred=diff(ts)", "pred=diff_prev(b)",
        "pred=signed_step(flag)", "pred=clamp_hi(a,b)", "pred=clamp_lo(n,ts)", "pred=product(a,n)", "pred=key_step(flag)",
        "pred=key_state(w)", "pred=delta_diff(ts)", "pred=float_expr(a)", "pred=float_expr(a,b)", "pred=follow",
        "pred=follow(a)", "pred=ladder", "pred=state(a)", "form=changes", "form=gaps", "form=flags", "form=3", "form=11",
        "kind=int64", "kind=float64", "kind=bool", "kind=str", "kind=bytes16", "scale=0", "scale=2", "scale=18", "scale=raw",
        "flags=nullable", "flags=exceptions", "flags=nullable,exceptions", "flags=omit_when_zero", "flags=unsigned",
        "flags=omit_when_zero,shift_m1", "flags=f32", "flags=snap_clear", "cond=flag", "cond=n", "ctx=zero2", "ctx=dt6",
        "ctx=dt_flip4", "ctx=sign3(a)", "ctx=sign3(n)", "ctx=depth8", "ctx=price_path5", "text=int", "text=uuid(lower)",
        "text=template(\"00:00\",0,1,3,4)", "axis=1", "role=price", "role=time,found", "hold=large", "hold=dict(int8)",
        "time=ts", "time=n", "time=a", "time=w", "time=-", "block_rows=16", "block_rows=17", "block_rows=100",
        "block_rows=16777216", "profile=fast", "profile=small", "book=price", "groups=bids:-1,asks:1", "pos=0", "pos=6",
        "int64", "float64", "string", "bool", "timestamp(ns)", "decimal(18,2,8)", "derived x: string role=side pos=7 values=\"b\",\"a\"",
    };
    const int nm = 1 + (int)orn(4);
    for (int m = 0; m < nm && len > 0; m++) {
        switch (orn(8)) {
        case 0: t[orn(len)] ^= (char)(1u << orn(8)); break;
        case 1: t[orn(len)] = (char)rng_next(&opt_rng); break;
        case 2: { /* cut */
            const size_t p = orn(len), n = 1 + orn(12);
            if (p + n < len) { memmove(t + p, t + p + n, len - p - n); len -= n; }
            break;
        }
        case 3: { /* swap two lines */
            char *l1 = memchr(t, '\n', len);
            if (!l1) break;
            const size_t p = (size_t)(l1 - t) + 1 + orn(len - (size_t)(l1 - t));
            char *a = p < len ? memchr(t + p, '\n', len - p) : NULL, *b = a && a + 1 < t + len ? memchr(a + 1, '\n', len - (size_t)(a + 1 - t)) : NULL;
            char *c = b && b + 1 < t + len ? memchr(b + 1, '\n', len - (size_t)(b + 1 - t)) : NULL;
            if (!c) break;
            const size_t n1 = (size_t)(b - a), n2 = (size_t)(c - b);
            char tmp[512];
            if (n1 > sizeof tmp) break;
            memcpy(tmp, a + 1, n1);
            memmove(a + 1, b + 1, n2);
            memcpy(a + 1 + n2, tmp, n1);
            break;
        }
        default: { /* a word of the vocabulary: over the word at a random place, or put in before it */
            const char *v = vocab[orn(sizeof vocab / sizeof *vocab)];
            const size_t vl = strlen(v);
            size_t p = orn(len), e;
            while (p > 0 && t[p - 1] != ' ' && t[p - 1] != '\n') p--;
            e = p;
            if (orn(4)) while (e < len && t[e] != ' ' && t[e] != '\n') e++;
            if (len - (e - p) + vl + 1 >= cap) break;
            memmove(t + p + vl + (e == p), t + e, len - e);
            memcpy(t + p, v, vl);
            if (e == p) t[p + vl] = ' ';
            len = len - (e - p) + vl + (e == p);
            break;
        }
        }
    }
    t[len] = 0;
    return len;
}

/* Parse a text nobody vouches for; a plan it gives prints and parses back to itself */
static void plan_parse_check(const char *text, int write_it) {
    uint8_t *plan = NULL, *again = NULL;
    int64_t plen = 0, alen = 0;
    char *back = NULL;
    cnt_plans++;
    fail_text = text;
    snprintf(where, sizeof where, "aura_plan_parse of a changed plan text");
    if (aura_plan_parse(text, &plan, &plen) != 0) {
        (void)strlen(aura_last_error());
        if (plan) fail("a failed parse left a plan");
        fail_text = NULL;
        return;
    }
    touch(plan, plen, "plan bytes");
    if (aura_plan_text(plan, plen, &back) != 0 || !back) fail("a parsed plan has no text");
    if (aura_plan_parse(back, &again, &alen) != 0) fail("the text of a parsed plan does not parse");
    if (alen != plen || memcmp(plan, again, (size_t)plen)) fail("a plan changed in a round trip through its text");
    if (write_it) plan_write(plan, plen);
    aura_free(plan);
    aura_free(again);
    aura_free(back);
    fail_text = NULL;
    where[0] = 0;
}

static void plan_surface(const AuraFile *f, size_t size) {
    /* the notes area: always 512 bytes inside the file, damaged or not; a note's value lies inside it */
    const char *notes = NULL, *val = NULL;
    uint32_t nlen = 0, vlen = 0;
    static const char *const keys[] = {"file", "about", "read", "description", "rows", "columns", "time", "plan", "crc32", "", "nothing"};
    snprintf(where, sizeof where, "the notes area");
    const int nrc = aura_file_notes(f, &notes, &nlen);
    if ((nrc != 0 && nrc != AURA_ERR_CRC) || !notes || nlen != AURA_NOTES_BYTES || size < AURA_NOTES_OFFSET + AURA_NOTES_BYTES)
        fail("aura_file_notes did not give the 512 bytes");
    touch(notes, nlen, "notes");
    for (size_t k = 0; k < sizeof keys / sizeof *keys; k++)
        if (aura_file_note(f, keys[k], &val, &vlen) == 0) {
            if (val < notes || val + vlen > notes + nlen) fail("a note's value lies outside the notes area");
            touch(val, vlen, "note value");
        }
    /* the plan text stored after the notes area: bytes of the file, never parsed by a reader; the parser gets them */
    const char *stored = NULL;
    int64_t slen = 0;
    snprintf(where, sizeof where, "the stored plan text");
    if (aura_file_plan_text(f, &stored, &slen) != 0 || slen < 0 || (uint64_t)slen > size) fail("the stored plan text is outside the file");
    touch(stored, slen, "stored plan text");
    static char text[1 << 16];
    if (slen > 0 && (size_t)slen < sizeof text && orn(4) == 0) {
        memcpy(text, stored, (size_t)slen);
        text[slen] = 0;
        plan_parse_check(text, 1);
    }
    /* optional named attachments: inspect every entry, touch stored bytes, decode known codecs within budget */
    uint32_t na = aura_file_num_attachments(f);
    if (na > AURA_MAX_ATTACHMENTS) fail("too many attachments");
    for (uint32_t k = 0; k < na; k++) {
        AuraAttachmentInfo ai;
        snprintf(where, sizeof where, "attachment %u info", k);
        if (aura_file_attachment_info(f, k, &ai) != 0) fail("attachment_info failed for valid index");
        if (ai.offset > size || ai.stored_len > size - ai.offset) fail("attachment range outside file");
        AuraAttachmentInfo found;
        if (aura_file_find_attachment(f, ai.name, &found) != 0) fail("find_attachment missed listed entry");
        const uint8_t *sp = NULL;
        int64_t sn = 0;
        snprintf(where, sizeof where, "attachment '%s' stored", ai.name);
        if (aura_file_attachment_stored(f, ai.name, 0, &sp, &sn) == 0) {
            if (sn != (int64_t)ai.stored_len) fail("stored attachment length mismatch");
            touch(sp, sn, "attachment stored");
        }
        (void)aura_file_attachment_stored(f, ai.name, 1, &sp, &sn);
        if (ai.raw_len <= (1ULL << 22)) {
            uint8_t *dec = NULL;
            int64_t dn = 0;
            snprintf(where, sizeof where, "attachment '%s' decode", ai.name);
            int rc = aura_file_read_attachment(f, ai.name, (int)orn(2), &dec, &dn);
            if (rc == 0) {
                if (dn != (int64_t)ai.raw_len) fail("decoded attachment length mismatch");
                touch(dec, dn, "attachment decoded");
                aura_free(dec);
            }
        }
    }
    /* the file's plan: bytes, text, and back to the same bytes */
    uint8_t *plan = NULL, *again = NULL;
    int64_t plen = 0, alen = 0;
    char *pt = NULL;
    snprintf(where, sizeof where, "the plan of an opened file");
    if (aura_file_plan(f, &plan, &plen) != 0) { (void)strlen(aura_last_error()); return; } /* out of memory */
    if (aura_plan_text(plan, plen, &pt) != 0) { /* two columns of one name: a reader takes the file, a plan text cannot name them */
        if (pt || !strstr(aura_last_error(), "two columns named")) fail("the plan of an opened file has no text");
        aura_free(plan);
        where[0] = 0;
        goto own_table;
    }
    const size_t tl = strlen(pt);
    if (aura_plan_parse(pt, &again, &alen) != 0) fail("the plan text of an opened file does not parse");
    if (alen != plen || memcmp(plan, again, (size_t)plen)) fail("the plan of an opened file changed in a round trip through its text");
    aura_free(again);
    aura_free(plan);
    /* that text, changed */
    if (tl + 256 < sizeof text) {
        memcpy(text, pt, tl + 1);
        plan_mutate(text, tl, sizeof text - 1);
        plan_parse_check(text, 0);
    }
    aura_free(pt);
own_table:;
    /* the fuzzer's own table under a changed plan: refused, or written and read back exactly */
    const size_t bl = strlen(pt_base);
    memcpy(text, pt_base, bl + 1);
    if (orn(8)) plan_mutate(text, bl, sizeof text - 1);
    plan_parse_check(text, 1);
    where[0] = 0;
}

static void target(const uint8_t *data, size_t size) {
    AuraFile *f = NULL;
    /* an exact-size heap copy: a read past the end of the file bytes is a sanitizer report */
    uint8_t *copy = (uint8_t *)malloc(size ? size : 1);
    if (!copy) return;
    memcpy(copy, data, size);
    const int verify_open = orn(4) == 0, verify = orn(4) == 0, nthreads = 1 + (int)orn(2);
    if (aura_file_open_mem(&f, copy, (int64_t)size, verify_open) != 0) {
        (void)strlen(aura_last_error());
        if (f) fail("a failed open left a file");
        free(copy);
        return;
    }
    cnt_open++;
    plan_surface(f, size);
    const AuraSchema *s = aura_file_schema(f);
    const int64_t nb = aura_file_num_blocks(f), np = aura_file_parent_rows(f), nc = aura_file_child_rows(f);
    AuraFileInfo info;
    memset(&info, 0, sizeof info);
    const int have_info = aura_file_info(f, &info) == 0;
    if (s->num_columns > AURA_MAX_COLUMNS || s->num_groups > AURA_MAX_GROUPS || nb < 0 || np < 0 || nc < 0)
        fail("schema or counts out of range");

    /* what a tool looks at before it reads */
    static int64_t col_bytes[AURA_MAX_COLUMNS + 1];
    static uint32_t order[AURA_MAX_COLUMNS];
    aura_file_column_bytes(f, col_bytes);
    if (aura_file_order(f, order) == 0)
        for (uint32_t i = 0; i < s->num_columns; i++)
            if (order[i] >= s->num_columns) fail("column order names a column the file does not have");
    for (uint32_t k = 0; k <= (uint32_t)s->num_derived; k++) { /* the columns a book rebuilds; one past the end is NULL */
        const AuraDerived *dv = aura_file_derived(f, k);
        if (k == s->num_derived) { if (dv) fail("a derived column past the last"); break; }
        if (!dv) fail("a derived column is NULL");
        if (!memchr(dv->name, 0, AURA_MAX_NAME)) fail("a derived column name is not terminated");
        if ((dv->role & AURA_ROLE_MASK) == AURA_ROLE_LEVEL_VALUE && dv->column >= s->num_columns) fail("a derived column comes from a column the file does not have");
        if (dv->value_len[0] > AURA_MAX_NAME || dv->value_len[1] > AURA_MAX_NAME) fail("a side value longer than its buffer");
    }
    AuraMask want, deps;
    memset(&want, 0xFF, sizeof want);
    aura_file_deps_mask(f, &want, &deps);
    for (uint32_t i = 0; i < s->num_columns; i++) {
        int64_t cnt = 0;
        const int64_t *offs = NULL;
        const uint8_t *bytes = NULL;
        if (!memchr(s->columns[i].name, 0, AURA_MAX_NAME)) fail("a column name is not terminated");
        (void)aura_code_name(AURA_NAME_TYPE, s->columns[i].logical.type);
        (void)aura_file_str_count(f, i);
        if (aura_file_str_dict(f, i, &cnt, &offs, &bytes) == 0 && cnt > 0) touch(bytes, check_offsets(offs, 8, cnt, "dictionary"), "dictionary bytes");
    }
    for (uint32_t m = 0; m < aura_file_meta_count(f); m++) {
        uint32_t len = 0;
        const char *k = aura_file_meta_key(f, m);
        const uint8_t *v = aura_file_meta_val(f, m, &len);
        if (k) (void)strlen(k);
        touch(v, len, "metadata value");
    }
    for (int64_t b = 0; b < nb && b < 4096; b++) {
        const AuraBlockInfo *bi = aura_file_block_info(f, b);
        if (!bi) fail("a block has no info");
        if (bi->offset > size || bi->len > size - bi->offset) fail("a block lies outside the file");
        if (bi->parent_rows < 0 || bi->child_rows < 0) fail("negative block rows");
    }
    (void)aura_file_block_info(f, nb);
    (void)aura_file_block_info(f, -1);
    if (have_info && info.time_column >= 0) {
        AuraValue tv;
        int64_t ticks;
        memset(&tv, 0, sizeof tv);
        tv.kind = AURA_V_TEXT;
        tv.text = "2026-01-07T14:30:00.25+01:00";
        tv.len = 28;
        aura_file_time_ticks(f, (uint32_t)info.time_column, &tv, &ticks);
    }

    const int64_t most = np > nc ? np : nc;
    if (np > MAX_ROWS || nc > MAX_ROWS || most * (int64_t)(s->num_columns ? s->num_columns : 1) > MAX_CELLS) {
        cnt_too_big++;
        aura_file_close(f);
        free(copy);
        return;
    }
    cnt_decoded++;
    const int book = s->num_groups > 0;

    /* 1. the table view, every column; kept: the filter values below point into it */
    AuraReadOptions opt;
    memset(&opt, 0, sizeof opt);
    opt.nthreads = nthreads;
    opt.verify_crc = (uint8_t)verify;
    opt.out_flags = pick_flags();
    const uint32_t table_flags = opt.out_flags;
    AuraResult *table = read_view(f, &opt);
    if (orn(16) == 0) aura_result_free(read_view(f, NULL)); /* the defaults */

    /* 2. the book views (on a plain table: the refusal) */
    if (book || orn(8) == 0) {
        opt.out_flags = pick_flags();
        opt.view = AURA_VIEW_LEVELS;
        aura_result_free(read_view(f, &opt));
        opt.view = AURA_VIEW_DEPTH;
        opt.depth = orn(8) ? 1 + (uint32_t)orn(64) : (uint32_t)orn(70);
        if (np * (int64_t)opt.depth <= 4 * MAX_ROWS) aura_result_free(read_view(f, &opt));
        opt.depth = 0;
    }

    /* 3. a time window and a column subset, read and scanned */
    AuraValue t0, t1;
    memset(&t0, 0, sizeof t0);
    memset(&t1, 0, sizeof t1);
    const char *names[4];
    uint32_t nnames = 0;
    if (s->num_columns && orn(2))
        for (nnames = 0; nnames < 1 + orn(3); nnames++) names[nnames] = s->columns[orn(s->num_columns)].name;
    if (have_info && info.has_time_range && orn(4)) {
        t0 = info.time_min;
        t1 = info.time_max;
        if (t0.kind == AURA_V_INT && t1.kind == AURA_V_INT && orn(2)) t1.i = t0.i + (int64_t)(((uint64_t)t1.i - (uint64_t)t0.i) / 2);
        if (orn(8) == 0) { t0.kind = AURA_V_TEXT; t0.text = "2023-11-14"; t0.len = 10; }
    }
    memset(&opt, 0, sizeof opt);
    opt.nthreads = nthreads;
    opt.verify_crc = (uint8_t)verify;
    opt.out_flags = pick_flags();
    opt.columns = nnames ? names : NULL;
    opt.ncolumns = nnames;
    opt.start = &t0;
    opt.end = orn(4) ? &t1 : NULL;
    opt.view = (uint8_t)(book ? orn(3) : 0);
    if (opt.view == AURA_VIEW_DEPTH) { opt.depth = 1 + (uint32_t)orn(10); opt.columns = NULL; opt.ncolumns = 0; }
    aura_result_free(read_view(f, &opt));
    opt.view = 0;
    opt.depth = 0;
    opt.columns = nnames && orn(2) ? names : NULL;
    opt.ncolumns = opt.columns ? nnames : 0;
    scan_all(f, &opt);
    if (orn(4) == 0) scan_all(f, NULL);

    /* 4. row filters: one or two predicates whose values come from the table's own rows */
    if (table && aura_result_ncolumns(table)) {
        const uint32_t ncol = aura_result_ncolumns(table);
        AuraPredicate pr[2];
        AuraValue vals[2][3];
        memset(pr, 0, sizeof pr);
        uint32_t npr = 1 + (uint32_t)orn(2);
        for (uint32_t k = 0; k < npr; k++) {
            const AuraArrayOut *o = aura_result_column(table, (uint32_t)orn(ncol));
            pr[k].column = o->name;
            pr[k].values = vals[k];
            pr[k].nvalues = (uint32_t)orn(4);
            for (uint32_t j = 0; j < pr[k].nvalues; j++)
                vals[k][j] = value_for(o, table_flags, o->length ? (int64_t)orn((uint64_t)o->length) : 0);
        }
        memset(&opt, 0, sizeof opt);
        opt.nthreads = nthreads;
        opt.verify_crc = (uint8_t)verify;
        opt.out_flags = pick_flags();
        opt.where = pr;
        opt.nwhere = npr;
        if (orn(4) == 0) opt.start = &t0;
        aura_result_free(read_view(f, &opt));
        scan_all(f, &opt);
        if (book) { /* the same filter on the stored message and level columns */
            opt.view = AURA_VIEW_LEVELS;
            aura_result_free(read_view(f, &opt));
        }
    }
    /* 4b. a read by row numbers, in each view that takes them: numbers in the rows of the view (repeats, any
       order, both ends), sometimes one past the end or a refused combination (an error, never a crash) */
    {
        uint64_t rows[64];
        memset(&opt, 0, sizeof opt);
        opt.nthreads = nthreads;
        opt.verify_crc = (uint8_t)verify;
        opt.out_flags = pick_flags();
        opt.view = (uint8_t)(book && orn(2) ? AURA_VIEW_LEVELS : AURA_VIEW_TABLE);
        const uint64_t have = table && opt.view == AURA_VIEW_TABLE ? (uint64_t)aura_result_rows(table) : (uint64_t)np;
        const uint32_t n = (uint32_t)orn(65);
        for (uint32_t k = 0; k < n; k++) {
            const uint64_t pick = orn(8);
            rows[k] = !have ? 0 : pick == 0 ? have - 1 : pick == 1 ? 0 : pick == 2 && k ? rows[k - 1] + 1 : orn(have);
            if (orn(64) == 0) rows[k] = have + orn(3);
            if (orn(256) == 0) rows[k] = ~(uint64_t)0 - orn(4);
        }
        opt.rows = rows;
        opt.nrows = n;
        opt.columns = nnames && orn(2) ? names : NULL;
        opt.ncolumns = opt.columns ? nnames : 0;
        AuraResult *r = read_view(f, &opt);
        if (r && aura_result_rows(r) != (int64_t)n)
            fail("a read by row numbers does not have one row per number");
        aura_result_free(r);
        if (orn(8) == 0) {
            if (orn(2)) opt.start = &t0;
            else { opt.view = AURA_VIEW_DEPTH; opt.depth = 2; opt.columns = NULL; opt.ncolumns = 0; }
            aura_result_free(read_view(f, &opt));
            scan_all(f, &opt);
        }
    }
    if (table) aura_result_free(table);

    /* 5. replay arrays and both ways of stepping through them; 6. the stored-form reads */
    if (book || orn(8) == 0) replay_all(f, nb, nthreads, verify);
    read_stored(f, s, np, nc, nb, nthreads, verify);

    aura_file_close(f);
    free(copy);
}

static const int64_t interesting[] = {0, 1, 2, -1, 255, 256, 0x7f, 0x80, 0xffff, 0x10000, 0x7fffffff, 0x80000000LL,
    0xffffffffLL, 1LL << 32, 1LL << 40, 1LL << 62, 0x7fffffffffffffffLL, (int64_t)0x8000000000000000ULL, 65536, 2048,
    4096, 1 << 20, 1 << 26, 1 << 27};

static size_t mutate(uint8_t *b, size_t len, const uint8_t *other, size_t olen) {
    const int nm = 1 + (int)mrn(6);
    for (int k = 0; k < nm; k++) {
        if (len == 0) return 0;
        switch (mrn(14)) {
        case 0: b[mrn(len)] ^= (uint8_t)(1u << mrn(8)); break;
        case 1: b[mrn(len)] = (uint8_t)rng_next(&mut_rng); break;
        case 2: b[mrn(len)] = (rng_next(&mut_rng) & 1) ? 0 : 0xFF; break;
        case 3: { /* a boundary value, 1 to 8 bytes wide */
            const size_t p = mrn(len);
            const int w = 1 << mrn(4);
            const int64_t v = interesting[mrn(sizeof interesting / sizeof *interesting)];
            for (int i = 0; i < w && p + (size_t)i < len; i++) b[p + (size_t)i] = (uint8_t)((uint64_t)v >> (8 * i));
            break;
        }
        case 4: { /* a run of random bytes */
            const size_t p = mrn(len), n = 1 + mrn(16);
            for (size_t i = 0; i < n && p + i < len; i++) b[p + i] = (uint8_t)rng_next(&mut_rng);
            break;
        }
        case 5: /* cut bytes out */
            if (len > 64) {
                const size_t p = mrn(len), n = 1 + mrn(32);
                if (p + n < len) { memmove(b + p, b + p + n, len - p - n); len -= n; }
            }
            break;
        case 6: { /* put random bytes in */
            const size_t p = mrn(len), n = 1 + mrn(32);
            if (len + n < MAX_FILE) {
                memmove(b + p + n, b + p, len - p);
                for (size_t i = 0; i < n; i++) b[p + i] = (uint8_t)rng_next(&mut_rng);
                len += n;
            }
            break;
        }
        case 7: /* cut the end off */
            if (mrn(8) == 0) len = 1 + mrn(len);
            break;
        case 8: /* bytes of another seed file, same place or anywhere */
            if (olen > 16) {
                const size_t p = mrn(len), q = mrn(2) ? mrn(olen - 8) : (p < olen ? p : 0), n = 1 + mrn(64);
                for (size_t i = 0; i < n && p + i < len && q + i < olen; i++) b[p + i] = other[q + i];
            }
            break;
        case 9: { const size_t p = mrn(len); b[p] = (uint8_t)(b[p] + 1 + mrn(3)); break; }
        case 10: { /* the prefix, the notes area, or the plan text and the header behind them */
            size_t lo = 0, n = 16;
            const uint64_t pick = mrn(8);
            if (pick == 1) { lo = AURA_NOTES_OFFSET; n = AURA_NOTES_BYTES; }
            else if (pick >= 2) {
                uint32_t hl = 0;
                if (len >= 12) memcpy(&hl, b + 8, 4);
                lo = AURA_NOTES_OFFSET + AURA_NOTES_BYTES;
                n = hl ? hl : 1;
            }
            if (lo >= len) { lo = 0; n = len; }
            if (lo + n > len) n = len - lo;
            const size_t p = lo + mrn(n);
            b[p] = mrn(3) ? (uint8_t)(b[p] ^ (1u << mrn(8))) : (uint8_t)rng_next(&mut_rng);
            break;
        }
        case 11: { /* the trailer and the end of the block directory */
            const size_t span = len > 96 ? 96 : len, p = len - 1 - mrn(span);
            b[p] = mrn(2) ? (uint8_t)rng_next(&mut_rng) : (uint8_t)(b[p] ^ (1u << mrn(8)));
            break;
        }
        case 12: { /* add a small number to a little-endian field of 2 or 4 bytes (lengths, counts, offsets) */
            const size_t p = mrn(len);
            const int w = mrn(2) ? 2 : 4;
            if (p + (size_t)w <= len) {
                uint32_t v = 0;
                memcpy(&v, b + p, (size_t)w);
                v += (uint32_t)mrn(9) - 4;
                memcpy(b + p, &v, (size_t)w);
            }
            break;
        }
        default: { const size_t p = mrn(len); b[p] = (uint8_t)(b[p] - 1 - mrn(3)); break; }
        }
    }
    return len;
}

static int by_name(const void *a, const void *b) { return strcmp(*(const char *const *)a, *(const char *const *)b); }

static uint8_t *load(const char *path, size_t *len, size_t max) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    uint8_t *buf = (uint8_t *)malloc(max + 1);
    const size_t n = buf ? fread(buf, 1, max + 1, fp) : 0;
    fclose(fp);
    if (!buf || n > max) { free(buf); return NULL; }
    *len = n;
    return buf;
}

static void install_handlers(void) {
    signal(SIGABRT, on_abort);
    signal(SIGALRM, on_alarm);
#ifndef FUZZ_ASAN /* with ASan its own handler prints the report for a bad address and then aborts */
    signal(SIGSEGV, on_fault);
    signal(SIGBUS, on_fault);
    signal(SIGFPE, on_fault);
    signal(SIGILL, on_fault);
#else
    (void)on_fault;
#endif
}

int main(int argc, char **argv) {
    if (argc >= 4 && !strcmp(argv[1], "--file")) {
        /* read the given files as they are, each under 16 draws of the read options (or the one given as s<n>:<e>) */
        seed_number = atoi(argv[2]);
        snprintf(crash_dir, sizeof crash_dir, "%s", getenv("AURA_FUZZ_CRASH_DIR") ? getenv("AURA_FUZZ_CRASH_DIR") : ".");
        install_handlers();
        pt_init();
        for (int a = 3; a < argc; a++) {
            size_t n = 0;
            uint8_t *buf = load(argv[a], &n, MAX_FILE);
            if (!buf) { fprintf(stderr, "[fuzz] cannot read %s\n", argv[a]); return 2; }
            memcpy(cur, buf, n);
            cur_len = n;
            free(buf);
            /* a saved input is named <why>-s<seed>-e<execution>: that execution's options first */
            const char *e = strstr(argv[a], "-e");
            const char *base = strrchr(argv[a], '/');
            while (e && strstr(e + 1, "-e")) e = strstr(e + 1, "-e");
            const uint64_t first = e && e > (base ? base : argv[a]) ? strtoull(e + 2, NULL, 10) : 0;
            for (uint64_t k = 0; k <= 16; k++) {
                exec_no = k == 0 ? first : k;
                if (exec_no == 0) continue;
                rng_seed(&opt_rng, (uint64_t)seed_number, exec_no);
                alarm(TIME_LIMIT);
                target(cur, cur_len);
                alarm(0);
            }
            fprintf(stderr, "[fuzz] %s: read without a finding (isa %s)\n", argv[a], aura_simd());
        }
        return 0;
    }
    if (argc < 5) {
        fprintf(stderr, "usage: fuzz_hostile <seed_dir> <seed_number> <seconds> <crash_dir>\n"
                        "       fuzz_hostile --file <seed_number> <file>...\n");
        return 2;
    }
    seed_number = atoi(argv[2]);
    const double secs = atof(argv[3]);
    snprintf(crash_dir, sizeof crash_dir, "%s", argv[4]);
    rng_seed(&mut_rng, (uint64_t)seed_number, 0);

    static char *names[MAX_SEEDS];
    static uint8_t *seeds[MAX_SEEDS];
    static size_t slen[MAX_SEEDS];
    int nn = 0, ns = 0;
    DIR *d = opendir(argv[1]);
    struct dirent *e;
    while (d && (e = readdir(d)) && nn < MAX_SEEDS)
        if (e->d_name[0] != '.') names[nn++] = strdup(e->d_name);
    if (d) closedir(d);
    qsort(names, (size_t)nn, sizeof *names, by_name); /* readdir order is not stable: sorted, the run is repeatable */
    for (int i = 0; i < nn; i++) {
        char p[1024];
        snprintf(p, sizeof p, "%s/%s", argv[1], names[i]);
        seeds[ns] = load(p, &slen[ns], 1 << 20);
        if (seeds[ns] && slen[ns] > 0) ns++;
    }
    if (!ns) { fprintf(stderr, "[fuzz] no seed files in %s\n", argv[1]); return 2; }
    install_handlers();
    pt_init();
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    fprintf(stderr, "[fuzz] seed=%d isa=%s %d seed files, %.0f s\n", seed_number, aura_simd(), ns, secs);
    for (;;) {
        const int si = (int)mrn((uint64_t)ns), oi = (int)mrn((uint64_t)ns);
        memcpy(cur, seeds[si], slen[si]);
        cur_len = slen[si];
        if (mrn(16)) cur_len = mutate(cur, cur_len, seeds[oi], slen[oi]); /* one in 16 is a seed as it is */
        exec_no++;
        rng_seed(&opt_rng, (uint64_t)seed_number, exec_no);
        alarm(TIME_LIMIT);
        target(cur, cur_len);
        alarm(0);
        if ((exec_no & 63) == 0) {
            clock_gettime(CLOCK_MONOTONIC, &t1);
            const double el = (double)(t1.tv_sec - t0.tv_sec) + 1e-9 * (double)(t1.tv_nsec - t0.tv_nsec);
            const int done = el >= secs;
            if (done || (exec_no & 4095) == 0)
                fprintf(stderr, "[fuzz] seed=%d %s execs=%llu opened=%llu decoded=%llu too_big=%llu plan_texts=%llu "
                        "plan_writes=%llu elapsed=%.0fs\n", seed_number,
                        done ? "DONE" : "at", (unsigned long long)exec_no, (unsigned long long)cnt_open,
                        (unsigned long long)cnt_decoded, (unsigned long long)cnt_too_big, (unsigned long long)cnt_plans,
                        (unsigned long long)cnt_plan_writes, el);
            if (done) return 0;
        }
    }
}
