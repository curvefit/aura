/* threading.c: the persistent thread pool (run_pool_job) and its fork handling, and the per-thread decode scratch
   (tls_ws_take / tls_ws_give).
   May call: book, block_decode (to free scratch); workers run by pointer.
   docs/SPEC.md: none. Included by the unity file csrc/aura.c. */

/* Persistent Thread Pool (fork-safe on POSIX, thread-local WorkerScratch reuse) */
static aura_tls_t g_ws_key;
static aura_once_t g_ws_once = AURA_ONCE_INIT;
static void AURA_TLS_CC tls_ws_free(void *p) { if (p) { ws_free((WorkerScratch *)p); free(p); } }
static void tls_ws_init(void) { aura_tls_create(&g_ws_key, tls_ws_free); }

static WorkerScratch *tls_ws_take(void) {
    aura_once(&g_ws_once, tls_ws_init);
    WorkerScratch *ws = (WorkerScratch *)aura_tls_get(g_ws_key);
    if (ws) { aura_tls_set(g_ws_key, NULL); return ws; }
    ws = (WorkerScratch *)calloc(1, sizeof(WorkerScratch));
    if (!ws) return NULL;
    return ws;
}

static void tls_ws_give(WorkerScratch *ws) {
    if (!ws) return;
    if (ws->bk_cap > (1LL << 22) || ws->row_cap > (1LL << 21)) { ws_free(ws); free(ws); return; }
    ws_trim_for_tls(ws);
    if (ws_mem_bytes(ws) > WS_TLS_MAX_BYTES || aura_tls_get(g_ws_key) || aura_tls_set(g_ws_key, ws) != 0) {
        ws_free(ws); free(ws);
    }
}

static struct {
    aura_mutex_t mu;
    aura_cond_t  go, done;
    int          n, want, active, busy;
    int64_t      gen;
    void        *(*worker)(void *);
    void        *arg;
} g_pool = {AURA_MUTEX_INIT, AURA_COND_INIT, AURA_COND_INIT, 0, 0, 0, 0, 0, NULL, NULL};

static aura_once_t g_pool_once = AURA_ONCE_INIT;
static void pool_fork_child(void) {
    aura_mutex_init(&g_pool.mu);
    aura_cond_init(&g_pool.go);
    aura_cond_init(&g_pool.done);
    g_pool.n = g_pool.want = g_pool.active = g_pool.busy = 0;
    g_pool.gen = 0; g_pool.worker = NULL; g_pool.arg = NULL;
}
static void pool_init_once(void) { aura_atfork_child(pool_fork_child); }

static void *pool_thread_main(void *unused) {
    (void)unused;
    int64_t seen = 0;
    aura_mutex_lock(&g_pool.mu);
    for (;;) {
        while (!(g_pool.want > 0 && g_pool.gen != seen))
            aura_cond_wait(&g_pool.go, &g_pool.mu);
        seen = g_pool.gen;
        g_pool.want--;
        g_pool.active++;
        void *(*fn)(void *) = g_pool.worker;
        void *arg = g_pool.arg;
        aura_mutex_unlock(&g_pool.mu);
        fn(arg);
        aura_mutex_lock(&g_pool.mu);
        if (--g_pool.active == 0) aura_cond_signal(&g_pool.done);
    }
    return NULL;
}

static void run_pool_job(void *(*worker)(void *), void *arg, int64_t nitems, int32_t nthreads) {
    if (nitems <= 0) return;
    if (nthreads <= 0) nthreads = aura_cpu_count();
    if (nthreads > nitems) nthreads = (int32_t)nitems;
    if (nthreads > 64) nthreads = 64;
    if (nthreads <= 1) {
        worker(arg);
        return;
    }

    aura_once(&g_pool_once, pool_init_once);
    int helpers = nthreads - 1;
    aura_mutex_lock(&g_pool.mu);
    if (!g_pool.busy) {
        g_pool.busy = 1;
        while (g_pool.n < helpers) {
            aura_thread_t th;
            if (aura_thread_create(&th, pool_thread_main, NULL) != 0) break;
            aura_thread_detach(th);
            g_pool.n++;
        }
        g_pool.worker = worker;
        g_pool.arg    = arg;
        g_pool.want   = helpers < g_pool.n ? helpers : g_pool.n;
        g_pool.gen++;
        aura_cond_broadcast(&g_pool.go);
        aura_mutex_unlock(&g_pool.mu);

        worker(arg);

        aura_mutex_lock(&g_pool.mu);
        g_pool.want = 0;
        while (g_pool.active > 0) aura_cond_wait(&g_pool.done, &g_pool.mu);
        g_pool.worker = NULL;
        g_pool.arg    = NULL;
        g_pool.busy   = 0;
        aura_mutex_unlock(&g_pool.mu);
        return;
    }
    aura_mutex_unlock(&g_pool.mu);

    /* Fallback if pool is busy on another thread */
    aura_thread_t th[64];
    int started = 0;
    for (int i = 0; i < helpers; i++)
        if (aura_thread_create(&th[i], worker, arg) == 0) started++;
    worker(arg);
    for (int i = 0; i < started; i++) aura_thread_join(th[i]);
}

/* Thresholded pool dispatch: avoid waking sleeping worker threads when total work is too small to amortize
   futex/condvar wakeup and cache transfer, and cap active threads so each gets at least min_per_thread bytes. */
static void run_pool_job_work(void *(*worker)(void *), void *arg, int64_t nitems, int64_t work_bytes,
                              int64_t min_per_thread, int32_t nthreads) {
    if (nitems <= 0) return;
    if (nitems == 1 || nthreads == 1 || (min_per_thread > 0 && work_bytes < 2 * min_per_thread)) {
        worker(arg);
        return;
    }
    int32_t nt = nthreads > 0 ? nthreads : aura_cpu_count();
    if (nt < 1) nt = 1;
    if (min_per_thread > 0) {
        int64_t max_t = work_bytes / min_per_thread;
        if (max_t < 2) {
            worker(arg);
            return;
        }
        if (nt > max_t) nt = (int32_t)max_t;
    }
    run_pool_job(worker, arg, nitems, nt);
}
