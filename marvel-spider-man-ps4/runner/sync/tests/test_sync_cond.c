// SPDX-License-Identifier: GPL-2.0-or-later
// Host test for r150's lock-free condition lookup: pairs of threads hand a turn back and forth
// through their own condition (signal and wait), while another thread keeps creating, signalling,
// broadcasting and destroying conditions, and a third signals one of those as it is destroyed.
// Build: cc -O2 -pthread -I.. -I../../thread test_sync_cond.c ../bb_switch_sync.c test_leave_stub.c
#include "bb_switch_sync.h"
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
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
static Init mutex_init, cond_init;
static One mutex_lock, mutex_unlock, cond_signal, cond_broadcast, cond_destroy;
static Wait cond_wait;

static uintptr_t fn(const char *nid)
{
    const uintptr_t f = bb_switch_sync_resolve(nid, 0, &sync);
    assert(f);
    return f;
}

enum { PAIRS = 3, TURNS = 50000, CHURN = 20000 };
typedef struct { void *mutex, *cond; int turn; } Pair;
static Pair pairs[PAIRS];
typedef struct { Pair *pair; int side; } Side;

static void *player(void *argument)
{
    Side *s = argument;
    Pair *p = s->pair;
    for (int i = 0; i < TURNS; ++i) {
        assert(mutex_lock(&p->mutex) == 0);
        while (p->turn != s->side) assert(cond_wait(&p->cond, &p->mutex) == 0);
        p->turn = !s->side;
        assert(cond_signal(&p->cond) == 0);
        assert(mutex_unlock(&p->mutex) == 0);
    }
    return NULL;
}

static void *_Atomic racing;
static atomic_int churn_done;
static unsigned long raced_ok, raced_refused;

static void *churn(void *unused)
{
    (void)unused;
    for (int i = 0; i < CHURN; ++i) {
        void *c = NULL;
        assert(cond_init(&c, NULL, "churn") == 0);
        atomic_store(&racing, c);
        assert(cond_signal(&c) == 0);
        assert(cond_broadcast(&c) == 0);
        int32_t r;
        while ((r = cond_destroy(&c)) != 0) assert(r == (int32_t)0x80020010); // EBUSY: a signal in flight
        assert(cond_signal(&c) != 0);
    }
    atomic_store(&churn_done, 1);
    return NULL;
}

static void *racer(void *unused)
{
    (void)unused;
    while (!atomic_load(&churn_done)) {
        void *c = atomic_load(&racing);
        if (!c) continue;
        if (cond_signal(&c) == 0) ++raced_ok;
        else ++raced_refused;
    }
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
    cond_init = (Init)fn("2Tb92quprl0#p#J");
    cond_wait = (Wait)fn("WKAXJ4XBPQ4#p#J");
    cond_signal = (One)fn("kDh-NfxgMtE#p#J");
    cond_broadcast = (One)fn("JGgj7Uvrl+A#p#J");
    cond_destroy = (One)fn("g+PZd2hiacg#p#J");

    void *lazy = NULL; // a static initializer: made at its first use
    assert(cond_signal(&lazy) == 0 && lazy);
    assert(cond_destroy(&lazy) == 0);

    for (int i = 0; i < PAIRS; ++i) {
        assert(mutex_init(&pairs[i].mutex, NULL, "m") == 0);
        assert(cond_init(&pairs[i].cond, NULL, "c") == 0);
    }
    const double start = now();
    pthread_t threads[PAIRS * 2 + 2];
    Side sides[PAIRS * 2];
    for (int i = 0; i < PAIRS * 2; ++i) {
        sides[i] = (Side){&pairs[i / 2], i & 1};
        assert(pthread_create(&threads[i], NULL, player, &sides[i]) == 0);
    }
    assert(pthread_create(&threads[PAIRS * 2], NULL, churn, NULL) == 0);
    assert(pthread_create(&threads[PAIRS * 2 + 1], NULL, racer, NULL) == 0);
    for (int i = 0; i < PAIRS * 2 + 2; ++i) assert(pthread_join(threads[i], NULL) == 0);
    for (int i = 0; i < PAIRS; ++i) {
        assert(pairs[i].turn == 0);
        assert(cond_destroy(&pairs[i].cond) == 0);
    }
    printf("ok: %d pairs x %d turns in %.2f s; %d conditions made and destroyed meanwhile; "
           "racing signals %lu taken, %lu refused\n",
           PAIRS, TURNS, now() - start, CHURN, raced_ok, raced_refused);
    bb_switch_sync_shutdown(&sync);
    return 0;
}
