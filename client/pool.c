/*
 * pool.c - worker pool used to spread the per-frame renderer work (ray
 * casting columns, sprite columns, anti-aliasing rows) over all CPU cores.
 *
 * pool_run() publishes a job, wakes every worker with a condition variable
 * broadcast and joins in itself.  Work is handed out in small chunks
 * through an atomic counter (dynamic scheduling), so a column full of
 * rifts - which is several times more expensive than a plain wall - does
 * not leave the other cores idle.  The caller returns when the last chunk
 * is finished.
 *
 * System calls / APIs: pthread_create, pthread_join, pthread_mutex_*,
 *                      pthread_cond_*, sysconf(_SC_NPROCESSORS_ONLN)
 */
#include "pool.h"
#include "common.h"

#include <pthread.h>
#include <unistd.h>

#define MAX_WORKERS 15

static pthread_t g_th[MAX_WORKERS];
static int g_nworkers;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_go = PTHREAD_COND_INITIALIZER;   /* a new job is ready  */
static pthread_cond_t g_done = PTHREAD_COND_INITIALIZER; /* a job got finished  */
static unsigned g_gen;          /* job generation number */
static bool g_quit;
static pool_fn g_fn;
static void *g_arg;
static int g_n, g_chunk;
static int g_next;              /* next chunk start (atomic) */
static int g_busy;              /* threads still inside the current job */

static void work(void)
{
    for (;;) {
        int lo = __atomic_fetch_add(&g_next, g_chunk, __ATOMIC_SEQ_CST);
        if (lo >= g_n)
            break;
        int hi = lo + g_chunk < g_n ? lo + g_chunk : g_n;
        g_fn(lo, hi, g_arg);
    }
}

static void *worker(void *unused)
{
    (void)unused;
    unsigned seen = 0;
    pthread_mutex_lock(&g_mu);
    for (;;) {
        while (g_gen == seen && !g_quit)
            pthread_cond_wait(&g_go, &g_mu);
        if (g_quit)
            break;
        seen = g_gen;
        pthread_mutex_unlock(&g_mu);
        work();
        pthread_mutex_lock(&g_mu);
        if (--g_busy == 0)
            pthread_cond_signal(&g_done);
    }
    pthread_mutex_unlock(&g_mu);
    return NULL;
}

int pool_init(int threads)
{
    if (g_nworkers)
        return 0;
    if (threads <= 0) {
        long cores = sysconf(_SC_NPROCESSORS_ONLN);
        threads = cores > 1 ? (int)cores - 1 : 0;
    }
    if (threads > MAX_WORKERS)
        threads = MAX_WORKERS;
    for (int i = 0; i < threads; i++) {
        if (pthread_create(&g_th[i], NULL, worker, NULL) != 0)
            break;
        g_nworkers++;
    }
    return 0;
}

int pool_threads(void)
{
    return g_nworkers + 1;
}

void pool_run(pool_fn fn, int n, void *arg)
{
    if (n <= 0)
        return;
    if (g_nworkers == 0 || n < 8) { /* not worth waking anybody */
        fn(0, n, arg);
        return;
    }
    pthread_mutex_lock(&g_mu);
    g_fn = fn;
    g_arg = arg;
    g_n = n;
    g_chunk = n / (pool_threads() * 6);
    if (g_chunk < 1)
        g_chunk = 1;
    g_next = 0;
    g_busy = g_nworkers;
    g_gen++;
    pthread_cond_broadcast(&g_go);
    pthread_mutex_unlock(&g_mu);
    work(); /* the caller helps */
    pthread_mutex_lock(&g_mu);
    while (g_busy > 0)
        pthread_cond_wait(&g_done, &g_mu);
    pthread_mutex_unlock(&g_mu);
}

void pool_shutdown(void)
{
    pthread_mutex_lock(&g_mu);
    g_quit = true;
    pthread_cond_broadcast(&g_go);
    pthread_mutex_unlock(&g_mu);
    for (int i = 0; i < g_nworkers; i++)
        pthread_join(g_th[i], NULL);
    g_nworkers = 0;
    g_quit = false;
}
