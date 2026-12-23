// SPDX-License-Identifier: GPL-2.0-or-later
// Host test for r52: (1) a guest mutex shared by several threads (the spin before blocking):
// exclusion holds and the count comes out exact; (2) semaphores found by id: thousands created
// (the table grows), deleted ids refused, ping-pong between threads through signal and wait.
// Build: cc -O2 -pthread -I.. -I../../kernel-sync test_sync_r52.c ../bb_switch_sync.c \
//        ../../kernel-sync/bb_switch_sema.c
#include "bb_switch_sync.h"
#include "bb_switch_sema.h"
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

typedef int32_t (*Init)(void **, void **, const char *);
typedef int32_t (*One)(void **);
typedef int32_t (*SemCreate)(uint32_t *, const char *, uint32_t, int32_t, int32_t, const void *);
typedef int32_t (*SemWait)(uint32_t, int32_t, uint32_t *);
typedef int32_t (*SemSignal)(uint32_t, int32_t);
typedef int32_t (*SemDelete)(uint32_t);

static void *alloc_guest(size_t bytes, void *opaque)
{
    (void)opaque;
    void *p = NULL;
    return posix_memalign(&p, 4096, bytes) ? NULL : p;
}

static BbSwitchSync sync;
static BbSwitchSema sema;
static Init mutex_init;
static One mutex_lock, mutex_unlock;
static SemCreate sem_create;
static SemWait sem_wait;
static SemSignal sem_signal;
static SemDelete sem_delete;

enum { THREADS = 6, ROUNDS = 200000, PINGS = 20000 };
static void *shared;
static volatile long counter;
static volatile int inside;

static void *contend(void *unused)
{
    (void)unused;
    for (int i = 0; i < ROUNDS; ++i) {
        assert(mutex_lock(&shared) == 0);
        assert(__atomic_add_fetch(&inside, 1, __ATOMIC_RELAXED) == 1);
        counter = counter + 1;
        __atomic_sub_fetch(&inside, 1, __ATOMIC_RELAXED);
        assert(mutex_unlock(&shared) == 0);
    }
    return NULL;
}

static uint32_t ping, pong;
static void *ponger(void *unused)
{
    (void)unused;
    for (int i = 0; i < PINGS; ++i) {
        assert(sem_wait(ping, 1, NULL) == 0);
        assert(sem_signal(pong, 1) == 0);
    }
    return NULL;
}

static uint32_t doomed;
static int32_t doomed_result;
static void *doomed_waiter(void *unused)
{
    (void)unused;
    doomed_result = sem_wait(doomed, 1, NULL);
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
    mutex_init = (Init)bb_switch_sync_resolve("cmo1RIYva9o#p#J", 0, &sync);
    mutex_lock = (One)bb_switch_sync_resolve("9UK1vLZQft4#p#J", 0, &sync);
    mutex_unlock = (One)bb_switch_sync_resolve("tn3VlD0hG60#p#J", 0, &sync);
    assert(mutex_init && mutex_lock && mutex_unlock);
    assert(mutex_init(&shared, NULL, "shared") == 0);
    pthread_t t[THREADS];
    double start = now();
    for (int i = 0; i < THREADS; ++i) assert(pthread_create(&t[i], NULL, contend, NULL) == 0);
    for (int i = 0; i < THREADS; ++i) assert(pthread_join(t[i], NULL) == 0);
    const double mutex_s = now() - start;
    assert(counter == (long)THREADS * ROUNDS);

    assert(bb_switch_sema_init(&sema, NULL, NULL) == 0);
    sem_create = (SemCreate)bb_switch_sema_resolve("188x57JYp0g#p#J", 0);
    sem_wait = (SemWait)bb_switch_sema_resolve("Zxa0VhQVTsk#p#J", 0);
    sem_signal = (SemSignal)bb_switch_sema_resolve("4czppHBiriw#p#J", 0);
    sem_delete = (SemDelete)bb_switch_sema_resolve("R1Jvn8bSCW8#p#J", 0);
    assert(sem_create && sem_wait && sem_signal && sem_delete);
    // Thousands of ids: the table grows past its first 256 several times.
    static uint32_t ids[3000];
    for (int i = 0; i < 3000; ++i) assert(sem_create(&ids[i], "s", 0, i % 3, 5, NULL) == 0);
    for (int i = 0; i < 3000; ++i) assert(ids[i] == (uint32_t)i + 1);
    // Every third deleted: those are refused (ESRCH-style 0x80020003), the rest still work.
    for (int i = 0; i < 3000; i += 3) assert(sem_delete(ids[i]) == 0);
    for (int i = 0; i < 3000; ++i) {
        const int32_t r = sem_signal(ids[i], 1);
        if (i % 3 == 0) assert(r == (int32_t)0x80020003);
        else assert(r == 0);
    }
    assert(sem_delete(ids[0]) == (int32_t)0x80020003);
    assert(sem_signal(999999, 1) == (int32_t)0x80020003);
    assert(sem_signal(0, 1) == (int32_t)0x80020003);
    // A count of (i % 3) + 1 now: polls of that many succeed.
    uint32_t zero = 0;
    for (int i = 1; i < 3000; i += 3) assert(sem_wait(ids[i], i % 3 + 1, &zero) == 0);
    // Ping-pong.
    assert(sem_create(&ping, "ping", 0, 0, 1, NULL) == 0);
    assert(sem_create(&pong, "pong", 0, 0, 1, NULL) == 0);
    pthread_t p;
    start = now();
    assert(pthread_create(&p, NULL, ponger, NULL) == 0);
    for (int i = 0; i < PINGS; ++i) {
        assert(sem_signal(ping, 1) == 0);
        assert(sem_wait(pong, 1, NULL) == 0);
    }
    assert(pthread_join(p, NULL) == 0);
    const double ping_s = now() - start;
    // Deleted while a thread waits on it (asleep, or still spinning): it gets 0x8002000d.
    for (int round = 0; round < 50; ++round) {
        assert(sem_create(&doomed, "doomed", 0, 0, 1, NULL) == 0);
        pthread_t d;
        assert(pthread_create(&d, NULL, doomed_waiter, NULL) == 0);
        if (round % 2) {
            struct timespec pause = {0, 2000000};
            nanosleep(&pause, NULL);
        }
        assert(sem_delete(doomed) == 0);
        assert(pthread_join(d, NULL) == 0);
        assert(doomed_result == (int32_t)0x8002000d || doomed_result == (int32_t)0x80020003);
    }
    bb_switch_sema_shutdown(&sema);
    printf("PASS r52 sync: %d threads on one mutex, %.0f ns per lock+unlock, count exact; 3000 "
           "semaphores by id, deleted ones refused; %.1f us per ping-pong round\n",
           THREADS, mutex_s * 1e9 / ((double)THREADS * ROUNDS), ping_s * 1e6 / PINGS);
    return 0;
}
