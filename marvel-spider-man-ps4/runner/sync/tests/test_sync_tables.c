// SPDX-License-Identifier: GPL-2.0-or-later
// Host test for the sync registry (r29 hash tables): many guest mutexes, destroy and reuse of
// the slot, lazily created static mutexes, contended locking across threads, a condition wait,
// and the per-call cost. Build: cc -O2 -pthread -I.. test_sync_tables.c ../bb_switch_sync.c
#include "bb_switch_sync.h"
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

typedef int32_t (*Init)(void **, void **, const char *);
typedef int32_t (*One)(void **);
typedef int32_t (*Wait)(void **, void **);

static void *alloc_guest(size_t bytes, void *opaque)
{
    (void)opaque;
    void *p = NULL;
    return posix_memalign(&p, 4096, bytes) ? NULL : p;
}

static BbSwitchSync sync;
static uintptr_t fn(const char *nid)
{
    const uintptr_t f = bb_switch_sync_resolve(nid, 0, &sync);
    if (!f) { fprintf(stderr, "missing %s\n", nid); exit(1); }
    return f;
}

static Init mutex_init, cond_init;
static One mutex_lock, mutex_unlock, mutex_destroy, cond_signal, cond_destroy;
static Wait cond_wait;
static void *shared;
static long counter;
enum { THREADS = 4, ROUNDS = 200000 };

static void *hammer(void *unused)
{
    (void)unused;
    for (int i = 0; i < ROUNDS; ++i) {
        assert(mutex_lock(&shared) == 0);
        ++counter;
        assert(mutex_unlock(&shared) == 0);
    }
    return NULL;
}

static void *cond_mutex, *cond_obj;
static int ready;
static void *waiter(void *unused)
{
    (void)unused;
    assert(mutex_lock(&cond_mutex) == 0);
    while (!ready) assert(cond_wait(&cond_obj, &cond_mutex) == 0);
    assert(mutex_unlock(&cond_mutex) == 0);
    return NULL;
}

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

int main(void)
{
    assert(bb_switch_sync_init(&sync, alloc_guest, NULL, NULL) == 0);
    mutex_init = (Init)fn("cmo1RIYva9o#p#J");
    mutex_lock = (One)fn("9UK1vLZQft4#p#J");
    mutex_unlock = (One)fn("tn3VlD0hG60#p#J");
    mutex_destroy = (One)fn("2Of0f+3mhhE#p#J");
    cond_init = (Init)fn("2Tb92quprl0#p#J");
    cond_wait = (Wait)fn("WKAXJ4XBPQ4#p#J");
    cond_signal = (One)fn("kDh-NfxgMtE#p#J");
    cond_destroy = (One)fn("g+PZd2hiacg#p#J");

    // Many mutexes (the game makes thousands), every other one destroyed.
    enum { N = 20000 };
    void **slots = calloc(N, sizeof(*slots));
    for (int i = 0; i < N; ++i) assert(mutex_init(&slots[i], NULL, "m") == 0);
    for (int i = 0; i < N; ++i) {
        assert(mutex_lock(&slots[i]) == 0);
        assert(mutex_unlock(&slots[i]) == 0);
    }
    for (int i = 0; i < N; i += 2) assert(mutex_destroy(&slots[i]) == 0);
    for (int i = 0; i < N; i += 2) assert(mutex_lock(&slots[i]) != 0); // destroyed: rejected
    for (int i = 1; i < N; i += 2) {
        assert(mutex_lock(&slots[i]) == 0);
        assert(mutex_unlock(&slots[i]) == 0);
    }
    // More after the destroys: the table grows past its tombstones.
    void **more = calloc(N, sizeof(*more));
    for (int i = 0; i < N; ++i) assert(mutex_init(&more[i], NULL, "m2") == 0);
    for (int i = 1; i < N; i += 2) assert(mutex_lock(&slots[i]) == 0 && mutex_unlock(&slots[i]) == 0);
    for (int i = 0; i < N; ++i) assert(mutex_lock(&more[i]) == 0 && mutex_unlock(&more[i]) == 0);

    // A static (zero) mutex is created on first lock.
    void *lazy = NULL;
    assert(mutex_lock(&lazy) == 0 && lazy && mutex_unlock(&lazy) == 0);

    // Contended: counts must add up.
    assert(mutex_init(&shared, NULL, "shared") == 0);
    pthread_t t[THREADS];
    const double t0 = now();
    for (int i = 0; i < THREADS; ++i) pthread_create(&t[i], NULL, hammer, NULL);
    for (int i = 0; i < THREADS; ++i) pthread_join(t[i], NULL);
    const double t1 = now();
    assert(counter == (long)THREADS * ROUNDS);

    // Uncontended cost per lock+unlock with 40,000 other mutexes registered.
    const double u0 = now();
    for (int i = 0; i < 1000000; ++i) { mutex_lock(&slots[1]); mutex_unlock(&slots[1]); }
    const double u1 = now();

    // Condition wait and signal.
    assert(mutex_init(&cond_mutex, NULL, "cm") == 0 && cond_init(&cond_obj, NULL, "c") == 0);
    pthread_t w;
    pthread_create(&w, NULL, waiter, NULL);
    struct timespec pause = {0, 20000000};
    nanosleep(&pause, NULL);
    assert(mutex_lock(&cond_mutex) == 0);
    ready = 1;
    assert(cond_signal(&cond_obj) == 0);
    assert(mutex_unlock(&cond_mutex) == 0);
    pthread_join(w, NULL);
    assert(cond_destroy(&cond_obj) == 0);

    printf("PASS sync tables: %d mutexes, %d destroyed; contended %.0f ns per lock+unlock pair "
           "(%d threads); uncontended %.0f ns per pair\n", 2 * N, N / 2,
           (t1 - t0) * 1e9 / ((double)THREADS * ROUNDS), THREADS, (u1 - u0) * 1e9 / 1e6);
    bb_switch_sync_shutdown(&sync);
    return 0;
}
