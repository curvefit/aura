/* threading.c: the persistent thread pool (run_pool_job) and its fork handling, and the per-thread decode scratch
   (tls_ws_take / tls_ws_give).
   May call: book, block_decode (to free scratch); workers run by pointer.
   docs/SPEC.md: none. Included by the unity file csrc/aura.c. */

/* Persistent Thread Pool (fork-safe, thread-local WorkerScratch reuse) */
static pthread_key_t g_ws_key;
static pthread_once_t g_ws_once = PTHREAD_ONCE_INIT;
static void tls_ws_free(void *p) { if (p) { ws_free((WorkerScratch *)p); free(p); } }
static void tls_ws_init(void) { pthread_key_create(&g_ws_key, tls_ws_free); }

static WorkerScratch *tls_ws_take(void) {
    pthread_once(&g_ws_once, tls_ws_init);
    WorkerScratch *ws = (WorkerScratch *)pthread_getspecific(g_ws_key);
    if (ws) { pthread_setspecific(g_ws_key, NULL); return ws; }
    ws = (WorkerScratch *)calloc(1, sizeof(WorkerScratch));
    if (!ws || bht_init(&ws->bht, 4096) < 0) { ws_free(ws); free(ws); return NULL; }
    return ws;
}

static void tls_ws_give(WorkerScratch *ws) {
    if (!ws) return;
    if (ws->bht.cap > (1ULL << 18) || ws->row_cap > (1LL << 21)) { ws_free(ws); free(ws); return; }
    if (pthread_getspecific(g_ws_key) || pthread_setspecific(g_ws_key, ws) != 0) {
        ws_free(ws); free(ws);
    }
}

static struct {
    pthread_mutex_t mu;
    pthread_cond_t  go, done;
    int             n, want, active, busy;
    int64_t         gen;
    void           *(*worker)(void *);
    void           *arg;
} g_pool = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0, 0, 0, 0, NULL, NULL};

static pthread_once_t g_pool_once = PTHREAD_ONCE_INIT;
static void pool_fork_child(void) {
    pthread_mutex_init(&g_pool.mu, NULL);
    pthread_cond_init(&g_pool.go, NULL);
    pthread_cond_init(&g_pool.done, NULL);
    g_pool.n = g_pool.want = g_pool.active = g_pool.busy = 0;
    g_pool.gen = 0; g_pool.worker = NULL; g_pool.arg = NULL;
}
static void pool_init_once(void) { pthread_atfork(NULL, NULL, pool_fork_child); }

static void *pool_thread_main(void *unused) {
    (void)unused;
    int64_t seen = 0;
    pthread_mutex_lock(&g_pool.mu);
    for (;;) {
        while (!(g_pool.want > 0 && g_pool.gen != seen))
            pthread_cond_wait(&g_pool.go, &g_pool.mu);
        seen = g_pool.gen;
        g_pool.want--;
        g_pool.active++;
        void *(*fn)(void *) = g_pool.worker;
        void *arg = g_pool.arg;
        pthread_mutex_unlock(&g_pool.mu);
        fn(arg);
        pthread_mutex_lock(&g_pool.mu);
        if (--g_pool.active == 0) pthread_cond_signal(&g_pool.done);
    }
    return NULL;
}

static void run_pool_job(void *(*worker)(void *), void *arg, int64_t nitems, int32_t nthreads) {
    if (nitems <= 0) return;
    if (nthreads <= 0) {
        long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
        nthreads = ncpu > 0 ? (int32_t)ncpu : 4;
    }
    if (nthreads > nitems) nthreads = (int32_t)nitems;
    if (nthreads > 64) nthreads = 64;
    if (nthreads <= 1) {
        worker(arg);
        return;
    }

    pthread_once(&g_pool_once, pool_init_once);
    int helpers = nthreads - 1;
    pthread_mutex_lock(&g_pool.mu);
    if (!g_pool.busy) {
        g_pool.busy = 1;
        while (g_pool.n < helpers) {
            pthread_t th;
            if (pthread_create(&th, NULL, pool_thread_main, NULL) != 0) break;
            pthread_detach(th);
            g_pool.n++;
        }
        g_pool.worker = worker;
        g_pool.arg    = arg;
        g_pool.want   = helpers < g_pool.n ? helpers : g_pool.n;
        g_pool.gen++;
        pthread_cond_broadcast(&g_pool.go);
        pthread_mutex_unlock(&g_pool.mu);

        worker(arg);

        pthread_mutex_lock(&g_pool.mu);
        g_pool.want = 0;
        while (g_pool.active > 0) pthread_cond_wait(&g_pool.done, &g_pool.mu);
        g_pool.worker = NULL;
        g_pool.arg    = NULL;
        g_pool.busy   = 0;
        pthread_mutex_unlock(&g_pool.mu);
        return;
    }
    pthread_mutex_unlock(&g_pool.mu);

    /* Fallback if pool is busy on another thread */
    pthread_t th[64];
    int started = 0;
    for (int i = 0; i < helpers; i++)
        if (pthread_create(&th[i], NULL, worker, arg) == 0) started++;
    worker(arg);
    for (int i = 0; i < started; i++) pthread_join(th[i], NULL);
}
