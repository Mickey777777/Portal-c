/*
 * pool.h - a small pthread worker pool for data-parallel loops.
 */
#ifndef RIFT_POOL_H
#define RIFT_POOL_H

/* fn is called with disjoint sub-ranges [lo, hi) that together cover [0, n) */
typedef void (*pool_fn)(int lo, int hi, void *arg);

int  pool_init(int threads); /* 0 = one per online CPU core (minus one, max 15) */
void pool_run(pool_fn fn, int n, void *arg);
int  pool_threads(void);     /* workers + the calling thread */
void pool_shutdown(void);

#endif
