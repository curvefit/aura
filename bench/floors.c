/* Hard floors of one core: what the hardware does when nothing else gets in the way.
 *
 * Measured per test, on one pinned core, with user-space cycles and instructions from perf_event_open
 * (so a busy machine moves wall time but hardly moves cycles). Median of ROUNDS rounds; the JSON also has
 * min, max and the spread. Compile and run:
 *
 *     gcc -O2 -march=native -o floors bench/floors.c
 *     taskset -c 5 ./floors --core 5 > floors.json        (bench/floors.py picks a quiet core itself)
 *
 * Tests (each reports cycles per operation and operations per cycle):
 *   store_l1_scalar / store_l1_avx2      independent stores to the same 8 KiB, 8 and 32 bytes each
 *   store_rand_{l1,l2,ram}               stores to random 8-byte slots of a 16 KiB, 256 KiB, 512 MiB array
 *   load_l1_scalar / load_l1_avx2        independent loads from 8 KiB, 8 and 32 bytes each
 *   stream_ram_read                      sequential 32-byte loads over a 1 GiB buffer (bytes per cycle)
 *   branch_mispredict                    extra cycles per mispredicted branch (random against predictable)
 *   dep_load_{l1,l2,l3,ram}              cycles of one dependent load (pointer chase, 64-byte stride)
 *
 * The random slot of a store comes from rotations of one multiplicative hash that is advanced once per
 * eight stores, so address generation costs two ALU operations per store and no dependent chain; the
 * slots of one group are correlated (rotations of the same word), which does not matter for which cache
 * level they hit. The L1 sized array is smaller than the 32 KiB L1D on purpose; the L2 sized one is half
 * of the 512 KiB L2 of a Zen 3 core. The RAM sized tests use madvise(MADV_HUGEPAGE), so the TLB reach is
 * whatever transparent huge pages give; a refusal shows up as a larger latency.
 */
#define _GNU_SOURCE
#include <immintrin.h>
#include <linux/perf_event.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define ROUNDS 9
typedef uint64_t u64;

static int fd_cyc = -1, fd_ins = -1, fd_brm = -1;

static int counter(uint32_t type, u64 config) {
    struct perf_event_attr a;
    memset(&a, 0, sizeof a);
    a.type = type;
    a.size = sizeof a;
    a.config = config;
    a.disabled = 1;
    a.exclude_kernel = 1;
    a.exclude_hv = 1;
    return (int)syscall(SYS_perf_event_open, &a, 0, -1, -1, 0);
}

static void ctr_start(void) {
    int f[3] = {fd_cyc, fd_ins, fd_brm};
    for (int i = 0; i < 3; i++) {
        ioctl(f[i], PERF_EVENT_IOC_RESET, 0);
        ioctl(f[i], PERF_EVENT_IOC_ENABLE, 0);
    }
}

static void ctr_stop(u64 *cyc, u64 *ins, u64 *brm) {
    int f[3] = {fd_cyc, fd_ins, fd_brm};
    for (int i = 0; i < 3; i++) ioctl(f[i], PERF_EVENT_IOC_DISABLE, 0);
    if (read(fd_cyc, cyc, 8) != 8 || read(fd_ins, ins, 8) != 8 || read(fd_brm, brm, 8) != 8) {
        perror("read counter");
        exit(1);
    }
}

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + 1e-9 * (double)t.tv_nsec;
}

#define SINK() __asm__ volatile("" ::: "memory")

static void *big_alloc(size_t bytes) {
    void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        perror("mmap");
        exit(1);
    }
    madvise(p, bytes, MADV_HUGEPAGE);
    memset(p, 1, bytes); /* touch every page now */
    return p;
}

/* ---------------------------------------------------------------------------------------------- */
/* Kernels. Each returns a value that is folded into a sink so nothing is optimised away.         */

static u64 k_store_scalar(volatile u64 *a, u64 words, u64 reps) {
    for (u64 r = 0; r < reps; r++) {
        u64 v = r + 1;
        for (u64 j = 0; j < words; j += 16) {
            a[j + 0] = v; a[j + 1] = v; a[j + 2] = v; a[j + 3] = v;
            a[j + 4] = v; a[j + 5] = v; a[j + 6] = v; a[j + 7] = v;
            a[j + 8] = v; a[j + 9] = v; a[j + 10] = v; a[j + 11] = v;
            a[j + 12] = v; a[j + 13] = v; a[j + 14] = v; a[j + 15] = v;
        }
        SINK();
    }
    return a[0];
}

static u64 k_store_avx2(__m256i *a, u64 vecs, u64 reps) {
    for (u64 r = 0; r < reps; r++) {
        __m256i v = _mm256_set1_epi64x((long long)(r + 1));
        for (u64 j = 0; j < vecs; j += 8) {
            _mm256_store_si256(a + j + 0, v); _mm256_store_si256(a + j + 1, v);
            _mm256_store_si256(a + j + 2, v); _mm256_store_si256(a + j + 3, v);
            _mm256_store_si256(a + j + 4, v); _mm256_store_si256(a + j + 5, v);
            _mm256_store_si256(a + j + 6, v); _mm256_store_si256(a + j + 7, v);
        }
        SINK();
    }
    return (u64)_mm256_extract_epi64(a[0], 0);
}

static inline u64 rotr(u64 x, int r) { return (x >> r) | (x << (64 - r)); }

/* n stores (multiple of 8) to random 8-byte slots of a power-of-two sized array */
static u64 k_store_rand(volatile u64 *a, u64 mask, u64 n) {
    u64 s = 0x9E3779B97F4A7C15ull;
    for (u64 i = 0; i < n; i += 8) {
        s = s * 6364136223846793005ull + 1442695040888963407ull;
        u64 h = (s ^ (s >> 32)) * 0xD6E8FEB86659FD93ull;
        a[rotr(h, 0) & mask] = i; a[rotr(h, 8) & mask] = i; a[rotr(h, 16) & mask] = i;
        a[rotr(h, 24) & mask] = i; a[rotr(h, 32) & mask] = i; a[rotr(h, 40) & mask] = i;
        a[rotr(h, 48) & mask] = i; a[rotr(h, 56) & mask] = i;
    }
    return a[0];
}

static u64 k_load_scalar(const u64 *a, u64 words, u64 reps) {
    u64 s0 = 0, s1 = 0, s2 = 0, s3 = 0, s4 = 0, s5 = 0, s6 = 0, s7 = 0;
    for (u64 r = 0; r < reps; r++) {
        for (u64 j = 0; j < words; j += 8) {
            const u64 *p = a + j; /* one add-from-memory per word: one load, one instruction */
            __asm__ volatile("add 0(%8), %0\n add 8(%8), %1\n add 16(%8), %2\n add 24(%8), %3\n"
                             "add 32(%8), %4\n add 40(%8), %5\n add 48(%8), %6\n add 56(%8), %7"
                             : "+r"(s0), "+r"(s1), "+r"(s2), "+r"(s3), "+r"(s4), "+r"(s5), "+r"(s6), "+r"(s7)
                             : "r"(p) : "memory", "cc");
        }
    }
    return s0 + s1 + s2 + s3 + s4 + s5 + s6 + s7;
}

static u64 k_load_avx2(const __m256i *a, u64 vecs, u64 reps) {
    __m256i s0 = _mm256_setzero_si256(), s1 = s0, s2 = s0, s3 = s0;
    for (u64 r = 0; r < reps; r++) {
        for (u64 j = 0; j < vecs; j += 8) {
            s0 = _mm256_add_epi64(s0, _mm256_load_si256(a + j + 0));
            s1 = _mm256_add_epi64(s1, _mm256_load_si256(a + j + 1));
            s2 = _mm256_add_epi64(s2, _mm256_load_si256(a + j + 2));
            s3 = _mm256_add_epi64(s3, _mm256_load_si256(a + j + 3));
            s0 = _mm256_add_epi64(s0, _mm256_load_si256(a + j + 4));
            s1 = _mm256_add_epi64(s1, _mm256_load_si256(a + j + 5));
            s2 = _mm256_add_epi64(s2, _mm256_load_si256(a + j + 6));
            s3 = _mm256_add_epi64(s3, _mm256_load_si256(a + j + 7));
        }
        SINK();
    }
    s0 = _mm256_add_epi64(_mm256_add_epi64(s0, s1), _mm256_add_epi64(s2, s3));
    return (u64)(_mm256_extract_epi64(s0, 0) + _mm256_extract_epi64(s0, 3));
}

/* sequential 32-byte loads over a buffer much larger than the L3, 4 accumulators */
static u64 k_stream(const __m256i *a, u64 vecs) {
    __m256i s0 = _mm256_setzero_si256(), s1 = s0, s2 = s0, s3 = s0;
    for (u64 j = 0; j < vecs; j += 8) {
        s0 = _mm256_add_epi64(s0, _mm256_load_si256(a + j + 0));
        s1 = _mm256_add_epi64(s1, _mm256_load_si256(a + j + 1));
        s2 = _mm256_add_epi64(s2, _mm256_load_si256(a + j + 2));
        s3 = _mm256_add_epi64(s3, _mm256_load_si256(a + j + 3));
        s0 = _mm256_add_epi64(s0, _mm256_load_si256(a + j + 4));
        s1 = _mm256_add_epi64(s1, _mm256_load_si256(a + j + 5));
        s2 = _mm256_add_epi64(s2, _mm256_load_si256(a + j + 6));
        s3 = _mm256_add_epi64(s3, _mm256_load_si256(a + j + 7));
    }
    s0 = _mm256_add_epi64(_mm256_add_epi64(s0, s1), _mm256_add_epi64(s2, s3));
    return (u64)(_mm256_extract_epi64(s0, 0) + _mm256_extract_epi64(s0, 3));
}

/* n branches on bits of `bits`; the two arms are asm so the compiler cannot turn them into a cmov */
static u64 k_branch(const uint8_t *bits, u64 n) {
    u64 x = 0, y = 0;
    for (u64 i = 0; i < n; i++) {
        if (bits[i]) {
            __asm__ volatile("add $1, %0" : "+r"(x));
        } else {
            __asm__ volatile("add $2, %0" : "+r"(y));
        }
    }
    return x + y;
}

static u64 k_chase(const u64 *a, u64 steps) {
    u64 p = 0;
    for (u64 i = 0; i < steps; i += 8) {
        p = a[p]; p = a[p]; p = a[p]; p = a[p];
        p = a[p]; p = a[p]; p = a[p]; p = a[p];
    }
    return p;
}

/* ---------------------------------------------------------------------------------------------- */

typedef struct { double cyc, ins, brm, sec; } Sample;
static u64 g_sink;

static int cmp_d(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static double median(double *v, int n) {
    double t[ROUNDS];
    memcpy(t, v, sizeof(double) * (size_t)n);
    qsort(t, (size_t)n, sizeof(double), cmp_d);
    return t[n / 2];
}

static int first = 1;

/* run `fn` ROUNDS times (after one untimed warm-up); report per-op figures. `ops` operations per call. */
#define MEASURE(NAME, UNIT, OPS, CALL, EXTRA)                                                               \
    do {                                                                                                    \
        double cy[ROUNDS], ins[ROUNDS], br[ROUNDS], sec[ROUNDS];                                            \
        double ops_ = (double)(OPS);                                                                        \
        (void)(CALL);                                                                                       \
        for (int r_ = 0; r_ < ROUNDS; r_++) {                                                               \
            u64 c_, i_, b_;                                                                                 \
            double t0_ = now();                                                                             \
            ctr_start();                                                                                    \
            g_sink += (u64)(CALL);                                                                          \
            ctr_stop(&c_, &i_, &b_);                                                                        \
            sec[r_] = now() - t0_;                                                                          \
            cy[r_] = (double)c_ / ops_;                                                                     \
            ins[r_] = (double)i_ / ops_;                                                                    \
            br[r_] = (double)b_ / ops_;                                                                     \
        }                                                                                                   \
        double mc_ = median(cy, ROUNDS), mi_ = median(ins, ROUNDS), mb_ = median(br, ROUNDS);               \
        double lo_ = cy[0], hi_ = cy[0];                                                                    \
        for (int r_ = 1; r_ < ROUNDS; r_++) {                                                               \
            if (cy[r_] < lo_) lo_ = cy[r_];                                                                 \
            if (cy[r_] > hi_) hi_ = cy[r_];                                                                 \
        }                                                                                                   \
        printf("%s    {\"name\": \"%s\", \"unit\": \"%s\", \"cycles_per_op\": %.4f, \"ops_per_cycle\": %.4f, " \
               "\"instructions_per_op\": %.3f, \"branch_misses_per_op\": %.4f, \"cycles_min\": %.4f, "      \
               "\"cycles_max\": %.4f, \"spread_pct\": %.1f, \"seconds_median\": %.5f, \"rounds\": %d%s}",   \
               first ? "" : ",\n", NAME, UNIT, mc_, 1.0 / mc_, mi_, mb_, lo_, hi_, 100.0 * (hi_ - lo_) / mc_, \
               median(sec, ROUNDS), ROUNDS, EXTRA);                                                         \
        first = 0;                                                                                          \
        fflush(stdout);                                                                                     \
        fprintf(stderr, "%-22s %8.3f cycles/%s  (%.3f per cycle, spread %.1f%%)\n", NAME, mc_, UNIT, 1.0 / mc_, \
                100.0 * (hi_ - lo_) / mc_);                                                                 \
    } while (0)

static void *aligned(size_t bytes) {
    void *p = NULL;
    if (posix_memalign(&p, 64, bytes)) exit(1);
    memset(p, 1, bytes);
    return p;
}

int main(int argc, char **argv) {
    int core = -1;
    for (int i = 1; i + 1 < argc; i++)
        if (!strcmp(argv[i], "--core")) core = atoi(argv[i + 1]);
    if (core >= 0) {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(core, &set);
        if (sched_setaffinity(0, sizeof set, &set)) {
            perror("sched_setaffinity");
            return 1;
        }
    }
    fd_cyc = counter(PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES);
    fd_ins = counter(PERF_TYPE_HARDWARE, PERF_COUNT_HW_INSTRUCTIONS);
    fd_brm = counter(PERF_TYPE_HARDWARE, PERF_COUNT_HW_BRANCH_MISSES);
    if (fd_cyc < 0 || fd_ins < 0 || fd_brm < 0) {
        perror("perf_event_open (is kernel.perf_event_paranoid <= 2?)");
        return 1;
    }
    char cpu[256] = "?";
    FILE *ci = fopen("/proc/cpuinfo", "r");
    while (ci && fgets(cpu, sizeof cpu, ci))
        if (!strncmp(cpu, "model name", 10)) break;
    if (ci) fclose(ci);
    char *colon = strchr(cpu, ':');
    char name[256];
    snprintf(name, sizeof name, "%s", colon ? colon + 2 : cpu);
    name[strcspn(name, "\n")] = 0;
    double lavg[3];
    getloadavg(lavg, 3);
    printf("{\n  \"cpu\": \"%s\", \"core\": %d, \"rounds\": %d, \"loadavg_start\": [%.2f, %.2f, %.2f],\n  \"tests\": [\n",
           name, core, ROUNDS, lavg[0], lavg[1], lavg[2]);

    /* stores to L1, independent */
    {
        u64 words = 1024; /* 8 KiB */
        u64 *a = aligned(words * 8);
        u64 reps = 400000; /* 400k * 1024 stores */
        MEASURE("store_l1_scalar", "store", words * reps, k_store_scalar((volatile u64 *)a, words, reps), ", \"bytes_per_op\": 8");
        __m256i *v = aligned(words * 8);
        MEASURE("store_l1_avx2", "store", (words / 4) * reps, k_store_avx2(v, words / 4, reps), ", \"bytes_per_op\": 32");
    }
    /* stores to random slots */
    {
        struct { const char *name; size_t bytes; u64 n; } t[3] = {
            {"store_rand_l1", 16 << 10, 400000000ull}, {"store_rand_l2", 256 << 10, 400000000ull},
            {"store_rand_ram", (size_t)512 << 20, 40000000ull}};
        for (int i = 0; i < 3; i++) {
            volatile u64 *a = (i == 2) ? big_alloc(t[i].bytes) : aligned(t[i].bytes);
            u64 mask = t[i].bytes / 8 - 1;
            MEASURE(t[i].name, "store", t[i].n, k_store_rand(a, mask, t[i].n), ", \"bytes_per_op\": 8");
        }
    }
    /* loads from L1 */
    {
        u64 words = 1024;
        u64 *a = aligned(words * 8);
        u64 reps = 400000;
        MEASURE("load_l1_scalar", "load", words * reps, k_load_scalar(a, words, reps), ", \"bytes_per_op\": 8");
        MEASURE("load_l1_avx2", "load", (words / 4) * reps, k_load_avx2((__m256i *)a, words / 4, reps), ", \"bytes_per_op\": 32");
    }
    /* streaming read from RAM: 1 GiB, far above the 32 MiB L3 */
    {
        size_t bytes = (size_t)1 << 30;
        __m256i *a = big_alloc(bytes);
        u64 vecs = bytes / 32;
        MEASURE("stream_ram_read", "32-byte load", vecs, k_stream(a, vecs), ", \"bytes_per_op\": 32, \"buffer_bytes\": 1073741824");
        munmap(a, bytes);
    }
    /* mispredicted branch: cost = extra cycles of random data over predictable data, per extra miss */
    {
        u64 n = 1 << 24; /* 16 MiB of flags, read in order: a pattern this long cannot be memorised */
        uint8_t *rnd = aligned(n), *pred = aligned(n);
        u64 s = 88172645463325252ull;
        for (u64 i = 0; i < n; i++) {
            s ^= s << 13; s ^= s >> 7; s ^= s << 17;
            rnd[i] = (uint8_t)(s >> 33 & 1);
            pred[i] = 0;
        }
        u64 reps = 12;
        double cp[ROUNDS], cr[ROUNDS], mp[ROUNDS], mr[ROUNDS];
        g_sink += k_branch(rnd, n);
        for (int r = 0; r < ROUNDS; r++) {
            u64 c, i, b;
            ctr_start();
            for (u64 k = 0; k < reps; k++) g_sink += k_branch(pred, n);
            ctr_stop(&c, &i, &b);
            cp[r] = (double)c; mp[r] = (double)b;
            ctr_start();
            for (u64 k = 0; k < reps; k++) g_sink += k_branch(rnd, n);
            ctr_stop(&c, &i, &b);
            cr[r] = (double)c; mr[r] = (double)b;
        }
        double dc[ROUNDS];
        for (int r = 0; r < ROUNDS; r++) dc[r] = (cr[r] - cp[r]) / (mr[r] - mp[r]);
        double mc = median(dc, ROUNDS), lo = dc[0], hi = dc[0];
        for (int r = 1; r < ROUNDS; r++) { if (dc[r] < lo) lo = dc[r]; if (dc[r] > hi) hi = dc[r]; }
        double nb = (double)n * (double)reps;
        printf("%s    {\"name\": \"branch_mispredict\", \"unit\": \"mispredicted branch\", \"cycles_per_op\": %.3f, "
               "\"cycles_min\": %.3f, \"cycles_max\": %.3f, \"spread_pct\": %.1f, \"miss_rate_random\": %.3f, "
               "\"cycles_per_branch_predictable\": %.3f, \"cycles_per_branch_random\": %.3f, \"rounds\": %d}",
               first ? "" : ",\n", mc, lo, hi, 100.0 * (hi - lo) / mc, median(mr, ROUNDS) / nb,
               median(cp, ROUNDS) / nb, median(cr, ROUNDS) / nb, ROUNDS);
        first = 0;
        fprintf(stderr, "%-22s %8.3f cycles per mispredicted branch (random miss rate %.3f)\n", "branch_mispredict", mc,
                median(mr, ROUNDS) / nb);
    }
    /* dependent loads: random cyclic permutation over cache lines (Sattolo), one pointer per line */
    {
        struct { const char *name; size_t bytes; u64 steps; } t[4] = {
            {"dep_load_l1", 16 << 10, 200000000ull}, {"dep_load_l2", 256 << 10, 100000000ull},
            {"dep_load_l3", (size_t)8 << 20, 40000000ull}, {"dep_load_ram", (size_t)1 << 30, 8000000ull}};
        for (int i = 0; i < 4; i++) {
            u64 lines = t[i].bytes / 64;
            u64 *a = (i >= 2) ? big_alloc(t[i].bytes) : aligned(t[i].bytes);
            u64 *perm = malloc(lines * 8);
            for (u64 k = 0; k < lines; k++) perm[k] = k;
            u64 s = 0x2545F4914F6CDD1Dull;
            for (u64 k = lines - 1; k > 0; k--) { /* Sattolo: one cycle through every line */
                s ^= s << 13; s ^= s >> 7; s ^= s << 17;
                u64 j = s % k;
                u64 tmp = perm[k]; perm[k] = perm[j]; perm[j] = tmp;
            }
            for (u64 k = 0; k < lines; k++) a[perm[k] * 8] = perm[(k + 1) % lines] * 8; /* word index of the next line */
            free(perm);
            MEASURE(t[i].name, "dependent load", t[i].steps, k_chase(a, t[i].steps), "");
            if (i == 3) munmap(a, t[i].bytes);
        }
    }
    getloadavg(lavg, 3);
    printf("\n  ],\n  \"loadavg_end\": [%.2f, %.2f, %.2f], \"sink\": %llu\n}\n", lavg[0], lavg[1], lavg[2],
           (unsigned long long)g_sink);
    return 0;
}
