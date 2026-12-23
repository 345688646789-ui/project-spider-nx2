// SPDX-License-Identifier: GPL-2.0-or-later
// Host test for r161's locks (bb_futex.h) through the game's entry points: exclusion and exact
// counts under contention, recursive and error-checking mutexes, timed locks, conditions handing
// items between threads, rwlock exclusion and a read lock taken again while a writer waits.
// Build: cc -O2 -pthread -I.. -I../../thread -I../../kernel-sync test_sync_futex.c ../bb_switch_sync.c \
//        ../../kernel-sync/bb_switch_rwlock.c test_leave_stub.c (macOS: also -include mac_rwlock_shim.h)
// Run as is, and with BB_FAST_LOCKS=0 for libnx's (here the host's) locks.
#include "bb_switch_sync.h"
#include "bb_switch_rwlock.h"
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#define ERR(n) ((int32_t)(UINT32_C(0x80020000) | (n)))
typedef int32_t (*Init)(void **, void **, const char *);
typedef int32_t (*One)(void **);
typedef int32_t (*Type)(void **, int);
typedef int32_t (*Timed)(void **, uint32_t);
typedef int32_t (*Wait)(void **, void **);
typedef int32_t (*TimedWait)(void **, void **, uint32_t);
typedef int32_t (*RwInit)(void **, void *const *, const char *);

static void *alloc_guest(size_t bytes, void *opaque)
{
    (void)opaque;
    void *p = NULL;
    return posix_memalign(&p, 4096, bytes) ? NULL : p;
}

static BbSwitchSync sync_ctx;
static BbSwitchRwlock rw_context;
static Init mutex_init, cond_init;
static One attr_init, mutex_lock, mutex_unlock, mutex_trylock, cond_signal, cond_broadcast;
static Type attr_type;
static Timed mutex_timedlock;
static Wait cond_wait;
static TimedWait cond_timedwait;
static RwInit rw_init;
static One rw_read, rw_write, rw_tryread, rw_trywrite, rw_unlock, rw_destroy;

static uintptr_t fn(const char *nid)
{
    uintptr_t f = bb_switch_sync_resolve(nid, 0, &sync_ctx);
    if (!f) f = bb_switch_rwlock_resolve(nid, 0);
    if (!f) { fprintf(stderr, "missing %s\n", nid); exit(1); }
    return f;
}

#ifdef __APPLE__
// macOS has no timed rwlock calls: tries until the deadline (BB_FAST_LOCKS=0 runs only).
static int timed_try(pthread_rwlock_t *r, const struct timespec *end, int write)
{
    for (;;) {
        const int e = write ? pthread_rwlock_trywrlock(r) : pthread_rwlock_tryrdlock(r);
        if (e != EBUSY) return e;
        struct timespec t;
        clock_gettime(CLOCK_REALTIME, &t);
        if (t.tv_sec > end->tv_sec || (t.tv_sec == end->tv_sec && t.tv_nsec >= end->tv_nsec)) return ETIMEDOUT;
        usleep(100);
    }
}
int bb_test_rwlock_timedrdlock(pthread_rwlock_t *r, const struct timespec *end) { return timed_try(r, end, 0); }
int bb_test_rwlock_timedwrlock(pthread_rwlock_t *r, const struct timespec *end) { return timed_try(r, end, 1); }
#endif

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

// 1. One mutex, many threads.
enum { THREADS = 8, ROUNDS = 200000 };
static void *shared_mutex;
static long shared_count;
static void *counter(void *unused)
{
    (void)unused;
    for (int i = 0; i < ROUNDS; ++i) {
        assert(mutex_lock(&shared_mutex) == 0);
        ++shared_count;
        assert(mutex_unlock(&shared_mutex) == 0);
    }
    return NULL;
}

// 2-4. Recursive, error-checking and timed.
static void *other_mutex;
static int32_t other_result;
static void *try_other(void *unused)
{
    (void)unused;
    other_result = mutex_trylock(&other_mutex);
    if (!other_result) mutex_unlock(&other_mutex);
    return NULL;
}
static void *unlock_other(void *unused)
{
    (void)unused;
    other_result = mutex_unlock(&other_mutex);
    return NULL;
}
static void *timed_other(void *unused)
{
    (void)unused;
    other_result = mutex_timedlock(&other_mutex, 20000);
    if (!other_result) mutex_unlock(&other_mutex);
    return NULL;
}

// 5. Producers and consumers.
enum { PRODUCERS = 4, CONSUMERS = 4, ITEMS = 50000 };
static void *queue_mutex, *queue_cond;
static long queued, consumed, produced_done;
static void *producer(void *unused)
{
    (void)unused;
    for (int i = 0; i < ITEMS; ++i) {
        assert(mutex_lock(&queue_mutex) == 0);
        ++queued;
        if (i % 64 == 0) cond_broadcast(&queue_cond);
        else cond_signal(&queue_cond);
        assert(mutex_unlock(&queue_mutex) == 0);
    }
    assert(mutex_lock(&queue_mutex) == 0);
    ++produced_done;
    cond_broadcast(&queue_cond);
    assert(mutex_unlock(&queue_mutex) == 0);
    return NULL;
}
static void *consumer(void *unused)
{
    (void)unused;
    assert(mutex_lock(&queue_mutex) == 0);
    for (;;) {
        while (!queued && produced_done < PRODUCERS) assert(cond_wait(&queue_cond, &queue_mutex) == 0);
        if (!queued) break;
        --queued;
        ++consumed;
    }
    assert(mutex_unlock(&queue_mutex) == 0);
    return NULL;
}

// 6. Rwlock readers and writers.
enum { READERS = 6, WRITERS = 2, RW_ROUNDS = 100000 };
static void *rw;
static int readers_in, writer_in;
static long writes, reads;
static void *reader(void *unused)
{
    (void)unused;
    for (int i = 0; i < RW_ROUNDS; ++i) {
        assert(rw_read(&rw) == 0);
        __atomic_add_fetch(&readers_in, 1, __ATOMIC_SEQ_CST);
        assert(!__atomic_load_n(&writer_in, __ATOMIC_SEQ_CST));
        __atomic_add_fetch(&reads, 1, __ATOMIC_RELAXED);
        __atomic_sub_fetch(&readers_in, 1, __ATOMIC_SEQ_CST);
        assert(rw_unlock(&rw) == 0);
    }
    return NULL;
}
static void *writer(void *unused)
{
    (void)unused;
    for (int i = 0; i < RW_ROUNDS / 10; ++i) {
        assert(rw_write(&rw) == 0);
        assert(!__atomic_exchange_n(&writer_in, 1, __ATOMIC_SEQ_CST));
        assert(!__atomic_load_n(&readers_in, __ATOMIC_SEQ_CST));
        ++writes;
        __atomic_store_n(&writer_in, 0, __ATOMIC_SEQ_CST);
        assert(rw_unlock(&rw) == 0);
    }
    return NULL;
}

// 7. A thread holding a read lock reads again while a writer waits.
static void *rw2;
static int writer2_done;
static void *writer2(void *unused)
{
    (void)unused;
    assert(rw_write(&rw2) == 0);
    __atomic_store_n(&writer2_done, 1, __ATOMIC_SEQ_CST);
    assert(rw_unlock(&rw2) == 0);
    return NULL;
}

int main(void)
{
    const char *mode = getenv("BB_FAST_LOCKS");
    assert(bb_switch_sync_init(&sync_ctx, alloc_guest, NULL, NULL) == 0);
    assert(bb_switch_rwlock_init(&rw_context, alloc_guest, NULL, NULL) == 0);
    attr_init = (One)fn("F8bUHwAG284#p#J");
    attr_type = (Type)fn("iMp8QpE+XO4#p#J");
    mutex_init = (Init)fn("cmo1RIYva9o#p#J");
    mutex_lock = (One)fn("9UK1vLZQft4#p#J");
    mutex_trylock = (One)fn("upoVrzMHFeE#p#J");
    mutex_unlock = (One)fn("tn3VlD0hG60#p#J");
    mutex_timedlock = (Timed)fn("IafI2PxcPnQ#p#J");
    cond_init = (Init)fn("2Tb92quprl0#p#J");
    cond_wait = (Wait)fn("WKAXJ4XBPQ4#p#J");
    cond_timedwait = (TimedWait)fn("BmMjYxmew1w#p#J");
    cond_signal = (One)fn("kDh-NfxgMtE#p#J");
    cond_broadcast = (One)fn("JGgj7Uvrl+A#p#J");
    rw_init = (RwInit)fn("6ULAa0fq4jA#p#J");
    rw_read = (One)fn("Ox9i0c7L5w0#p#J");
    rw_write = (One)fn("mqdNorrB+gI#p#J");
    rw_tryread = (One)fn("XD3mDeybCnk#p#J");
    rw_trywrite = (One)fn("bIHoZCTomsI#p#J");
    rw_unlock = (One)fn("+L98PIbGttk#p#J");
    rw_destroy = (One)fn("BB+kb08Tl9A#p#J");
    pthread_t t[16];

    assert(mutex_init(&shared_mutex, NULL, "shared") == 0);
    double start = now();
    for (int i = 0; i < THREADS; ++i) assert(!pthread_create(&t[i], NULL, counter, NULL));
    for (int i = 0; i < THREADS; ++i) pthread_join(t[i], NULL);
    const double mutex_s = now() - start;
    assert(shared_count == (long)THREADS * ROUNDS);

    void *attr = NULL;
    assert(attr_init(&attr) == 0 && attr_type(&attr, 2) == 0);
    assert(mutex_init(&other_mutex, &attr, "recursive") == 0);
    assert(mutex_lock(&other_mutex) == 0 && mutex_lock(&other_mutex) == 0);
    pthread_create(&t[0], NULL, try_other, NULL);
    pthread_join(t[0], NULL);
    assert(other_result == ERR(16));
    assert(mutex_unlock(&other_mutex) == 0);
    pthread_create(&t[0], NULL, try_other, NULL);
    pthread_join(t[0], NULL);
    assert(other_result == ERR(16));
    assert(mutex_unlock(&other_mutex) == 0);
    pthread_create(&t[0], NULL, try_other, NULL);
    pthread_join(t[0], NULL);
    assert(other_result == 0);

    other_mutex = NULL;
    assert(mutex_init(&other_mutex, NULL, "errorcheck") == 0);
    assert(mutex_lock(&other_mutex) == 0);
    assert(mutex_lock(&other_mutex) == ERR(11));
    pthread_create(&t[0], NULL, unlock_other, NULL);
    pthread_join(t[0], NULL);
    assert(other_result == ERR(1));
    start = now();
    pthread_create(&t[0], NULL, timed_other, NULL);
    pthread_join(t[0], NULL);
    const double timed_ms = (now() - start) * 1e3;
    assert(other_result == ERR(60) && timed_ms >= 15 && timed_ms < 500);
    assert(mutex_unlock(&other_mutex) == 0);

    assert(mutex_init(&queue_mutex, NULL, "queue") == 0 && cond_init(&queue_cond, NULL, "queue") == 0);
    start = now();
    for (int i = 0; i < CONSUMERS; ++i) assert(!pthread_create(&t[i], NULL, consumer, NULL));
    for (int i = 0; i < PRODUCERS; ++i) assert(!pthread_create(&t[CONSUMERS + i], NULL, producer, NULL));
    for (int i = 0; i < CONSUMERS + PRODUCERS; ++i) pthread_join(t[i], NULL);
    const double cond_s = now() - start;
    assert(consumed == (long)PRODUCERS * ITEMS && !queued);
    assert(mutex_lock(&queue_mutex) == 0);
    start = now();
    assert(cond_timedwait(&queue_cond, &queue_mutex, 20000) == ERR(60));
    const double cond_timed_ms = (now() - start) * 1e3;
    assert(cond_timed_ms >= 15 && cond_timed_ms < 500);
    assert(mutex_unlock(&queue_mutex) == 0);

    assert(rw_init(&rw, NULL, "rw") == 0);
    start = now();
    for (int i = 0; i < READERS; ++i) assert(!pthread_create(&t[i], NULL, reader, NULL));
    for (int i = 0; i < WRITERS; ++i) assert(!pthread_create(&t[READERS + i], NULL, writer, NULL));
    for (int i = 0; i < READERS + WRITERS; ++i) pthread_join(t[i], NULL);
    const double rw_s = now() - start;
    assert(reads == (long)READERS * RW_ROUNDS && writes == (long)WRITERS * (RW_ROUNDS / 10));
    assert(rw_read(&rw) == 0 && rw_tryread(&rw) == 0 && rw_trywrite(&rw) != 0);
    assert(rw_unlock(&rw) == 0 && rw_unlock(&rw) == 0 && rw_trywrite(&rw) == 0 && rw_unlock(&rw) == 0);
    assert(rw_destroy(&rw) == 0);

    int recursive_read_ok = 0;
    if (!(mode && mode[0] == '0')) { // newlib's rwlock blocks the second read behind the writer
        assert(rw_init(&rw2, NULL, "rw2") == 0);
        assert(rw_read(&rw2) == 0);
        pthread_create(&t[0], NULL, writer2, NULL);
        usleep(20000);
        assert(rw_read(&rw2) == 0);
        assert(!__atomic_load_n(&writer2_done, __ATOMIC_SEQ_CST));
        assert(rw_unlock(&rw2) == 0 && rw_unlock(&rw2) == 0);
        pthread_join(t[0], NULL);
        assert(writer2_done);
        recursive_read_ok = 1;
    }

    printf("PASS sync futex (BB_FAST_LOCKS=%s): %d threads x %d on one mutex %.0f ns per lock+unlock; "
           "%d items through a condition in %.2f s; rwlock %d readers + %d writers %.2f s; "
           "timed lock %.0f ms, timed wait %.0f ms%s\n",
           mode ? mode : "1", THREADS, ROUNDS, mutex_s * 1e9 / ((double)THREADS * ROUNDS),
           PRODUCERS * ITEMS, cond_s, READERS, WRITERS, rw_s, timed_ms, cond_timed_ms,
           recursive_read_ok ? "; read again past a waiting writer" : "");
    return 0;
}
