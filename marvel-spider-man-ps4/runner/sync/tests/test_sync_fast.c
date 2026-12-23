// SPDX-License-Identifier: GPL-2.0-or-later
// Host test for r50's lock-free mutex lookup: threads that each lock their own mutexes (as the
// game's workers do: the global lookup lock was what they queued on), while another thread keeps
// creating, locking and destroying mutexes (destroy racing lookups; tokens from many slabs).
// Build: cc -O2 -pthread -I.. test_sync_fast.c ../bb_switch_sync.c
#include "bb_switch_sync.h"
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

typedef int32_t (*Init)(void **, void **, const char *);
typedef int32_t (*One)(void **);

static void *alloc_guest(size_t bytes, void *opaque)
{
    (void)opaque;
    void *p = NULL;
    return posix_memalign(&p, 4096, bytes) ? NULL : p;
}

static BbSwitchSync sync;
static Init mutex_init;
static One mutex_lock, mutex_unlock, mutex_destroy, mutex_trylock;

static uintptr_t fn(const char *nid)
{
    const uintptr_t f = bb_switch_sync_resolve(nid, 0, &sync);
    if (!f) { fprintf(stderr, "missing %s\n", nid); exit(1); }
    return f;
}

enum { WORKERS = 6, OWN = 8, ROUNDS = 300000 };
static void *own[WORKERS][OWN];
static long counts[WORKERS][OWN];
static int churn_stop; // __atomic: the sanitizer checks the code under test, not this flag
static long churned;

static void *worker(void *arg)
{
    const int w = (int)(intptr_t)arg;
    for (int i = 0; i < ROUNDS; ++i) {
        void **m = &own[w][i % OWN];
        assert(mutex_lock(m) == 0);
        ++counts[w][i % OWN];
        assert(mutex_unlock(m) == 0);
    }
    return NULL;
}

static void *churn(void *unused)
{
    (void)unused;
    while (!__atomic_load_n(&churn_stop, __ATOMIC_RELAXED)) {
        void *m = NULL;
        assert(mutex_init(&m, NULL, "churn") == 0);
        assert(mutex_lock(&m) == 0);
        assert(mutex_unlock(&m) == 0);
        assert(mutex_destroy(&m) == 0);
        // A destroyed token is refused, by the fast path too.
        assert(mutex_lock(&m) != 0);
        ++churned;
    }
    return NULL;
}

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

int main(void)
{
    assert(bb_switch_sync_init(&sync, alloc_guest, NULL, NULL) == 0);
    mutex_init = (Init)fn("cmo1RIYva9o#p#J");
    mutex_lock = (One)fn("9UK1vLZQft4#p#J");
    mutex_unlock = (One)fn("tn3VlD0hG60#p#J");
    mutex_destroy = (One)fn("2Of0f+3mhhE#p#J");
    for (int w = 0; w < WORKERS; ++w)
        for (int k = 0; k < OWN; ++k) assert(mutex_init(&own[w][k], NULL, "own") == 0);
    // Forged and stale tokens are refused.
    void *forged = (void *)(uintptr_t)0x12345678;
    assert(mutex_lock(&forged) != 0);
    void *inside = (void *)((uintptr_t)own[0][0] + 1); // not a token boundary
    assert(mutex_lock(&inside) != 0);

    pthread_t threads[WORKERS], churner;
    assert(pthread_create(&churner, NULL, churn, NULL) == 0);
    const double start = now();
    for (int w = 0; w < WORKERS; ++w)
        assert(pthread_create(&threads[w], NULL, worker, (void *)(intptr_t)w) == 0);
    for (int w = 0; w < WORKERS; ++w) assert(pthread_join(threads[w], NULL) == 0);
    const double seconds = now() - start;
    __atomic_store_n(&churn_stop, 1, __ATOMIC_RELAXED);
    assert(pthread_join(churner, NULL) == 0);
    for (int w = 0; w < WORKERS; ++w)
        for (int k = 0; k < OWN; ++k) assert(counts[w][k] == ROUNDS / OWN);
    printf("PASS sync fast path: %d threads on their own mutexes, %.0f ns per lock+unlock pair; "
           "%ld mutexes created and destroyed meanwhile\n",
           WORKERS, seconds * 1e9 / ROUNDS, churned);
    return 0;
}
