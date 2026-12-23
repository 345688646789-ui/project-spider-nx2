// SPDX-License-Identifier: GPL-2.0-or-later
// The game's mutexes, conditions and rwlocks on a 32-bit word each, waiting in the kernel only
// when they must (Horizon's address arbiter; a pthread stand-in for host tests).
// libnx's mutex hands a contended lock straight to a sleeping waiter, so every lock taken while
// one waits costs a reschedule, and newlib's rwlock takes an inner mutex on every read lock and
// unlock. Here a released lock is free for whoever comes next, and readers share a counter.
#pragma once

#include <errno.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdint.h>
#include <time.h>

#ifdef __SWITCH__
// libnx's svc.h, without <switch.h> (its Mutex type is the sync module's name).
uint32_t svcWaitForAddress(void *address, uint32_t arb_type, int64_t value, int64_t timeout);
uint32_t svcSignalToAddress(void *address, uint32_t signal_type, int32_t value, int32_t count);
#else
#include <pthread.h>
#endif

typedef _Atomic uint32_t BbFutexWord;

#ifdef __SWITCH__
// Waits while *word == expected, at most timeout_ns (-1: no limit); may return early.
static inline void bb_futex_wait(BbFutexWord *word, uint32_t expected, int64_t timeout_ns)
{
    svcWaitForAddress((void *)word, 2 /* ArbitrationType_WaitIfEqual */, (int64_t)(int32_t)expected, timeout_ns);
}
static inline void bb_futex_wake(BbFutexWord *word, int32_t count)
{
    svcSignalToAddress((void *)word, 0 /* SignalType_Signal */, 0, count);
}
static inline uintptr_t bb_thread_key(void)
{
    uintptr_t tls;
    __asm__("mrs %0, tpidrro_el0" : "=r"(tls)); // armGetTls()
    return tls;
}
static inline void bb_cpu_relax(void) { __asm__ volatile("yield"); }
#else
static pthread_mutex_t bb_futex_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t bb_futex_cond = PTHREAD_COND_INITIALIZER;
static inline void bb_futex_wait(BbFutexWord *word, uint32_t expected, int64_t timeout_ns)
{
    pthread_mutex_lock(&bb_futex_lock);
    if (atomic_load(word) == expected) {
        if (timeout_ns < 0) {
            pthread_cond_wait(&bb_futex_cond, &bb_futex_lock);
        } else {
            struct timespec end;
            clock_gettime(CLOCK_REALTIME, &end);
            const int64_t ns = end.tv_nsec + timeout_ns % 1000000000;
            end.tv_sec += (time_t)(timeout_ns / 1000000000 + ns / 1000000000);
            end.tv_nsec = (long)(ns % 1000000000);
            pthread_cond_timedwait(&bb_futex_cond, &bb_futex_lock, &end);
        }
    }
    pthread_mutex_unlock(&bb_futex_lock);
}
static inline void bb_futex_wake(BbFutexWord *word, int32_t count)
{
    (void)word;
    (void)count;
    pthread_mutex_lock(&bb_futex_lock);
    pthread_cond_broadcast(&bb_futex_cond);
    pthread_mutex_unlock(&bb_futex_lock);
}
static inline uintptr_t bb_thread_key(void) { return (uintptr_t)pthread_self(); }
static inline void bb_cpu_relax(void)
{
#if defined(__aarch64__)
    __asm__ volatile("yield");
#elif defined(__x86_64__)
    __asm__ volatile("pause");
#endif
}
#endif

enum { BB_FUTEX_ALL = -1 };

// Nanoseconds left until a CLOCK_REALTIME deadline (0 when past).
static inline int64_t bb_ns_until(const struct timespec *deadline)
{
    struct timespec now;
    if (clock_gettime(CLOCK_REALTIME, &now)) return 0;
    const int64_t ns = (int64_t)(deadline->tv_sec - now.tv_sec) * 1000000000 + (deadline->tv_nsec - now.tv_nsec);
    return ns > 0 ? ns : 0;
}

// ---- Mutex: state 0 free, 1 held, 2 held and someone may sleep on it.
enum { BB_MUTEX_ERRORCHECK = 1, BB_MUTEX_RECURSIVE = 2, BB_MUTEX_NORMAL = 3, BB_MUTEX_SPIN = 100 };
typedef struct {
    BbFutexWord state;
    uint32_t count;           // the holder's depth (recursive mutexes)
    _Atomic uintptr_t owner;  // bb_thread_key() of the holder, 0 when free
} BbFutexMutex;

// try: EBUSY instead of waiting. deadline: NULL waits as long as it takes.
static inline int bb_fmutex_lock(BbFutexMutex *m, int type, int try_only, const struct timespec *deadline)
{
    const uintptr_t self = bb_thread_key();
    uint32_t s = 0;
    if (__builtin_expect(atomic_compare_exchange_strong_explicit(&m->state, &s, 1, memory_order_acquire,
                                                                 memory_order_relaxed), 1))
        goto owned;
    if (atomic_load_explicit(&m->owner, memory_order_relaxed) == self) {
        if (type == BB_MUTEX_RECURSIVE) {
            if (m->count == UINT32_MAX) return EAGAIN;
            ++m->count;
            return 0;
        }
        if (try_only) return EBUSY;
        if (type == BB_MUTEX_ERRORCHECK) return EDEADLK;
    }
    if (try_only) return EBUSY;
    for (int i = 0; i < BB_MUTEX_SPIN; ++i) {
        bb_cpu_relax();
        s = atomic_load_explicit(&m->state, memory_order_relaxed);
        if (!s && atomic_compare_exchange_weak_explicit(&m->state, &s, 1, memory_order_acquire, memory_order_relaxed))
            goto owned;
    }
    for (;;) {
        if (!atomic_exchange_explicit(&m->state, 2, memory_order_acquire)) goto owned;
        int64_t timeout = -1;
        if (deadline && (timeout = bb_ns_until(deadline)) <= 0) return ETIMEDOUT;
        bb_futex_wait(&m->state, 2, timeout);
    }
owned:
    atomic_store_explicit(&m->owner, self, memory_order_relaxed);
    m->count = 1;
    return 0;
}

static inline int bb_fmutex_unlock(BbFutexMutex *m, int type)
{
    if (atomic_load_explicit(&m->owner, memory_order_relaxed) != bb_thread_key()) return EPERM;
    if (type == BB_MUTEX_RECURSIVE && m->count > 1) {
        --m->count;
        return 0;
    }
    m->count = 0;
    atomic_store_explicit(&m->owner, 0, memory_order_relaxed);
    if (atomic_exchange_explicit(&m->state, 0, memory_order_release) == 2) bb_futex_wake(&m->state, 1);
    return 0;
}

static inline int bb_fmutex_held(BbFutexMutex *m) { return atomic_load_explicit(&m->state, memory_order_acquire) != 0; }

// ---- Condition: waiters sleep on seq; signal and broadcast move it on.
typedef struct {
    BbFutexWord seq;
    _Atomic uint32_t waiters;
} BbFutexCond;

// The caller holds m (EPERM otherwise); m is held again on return, at its old depth.
static inline int bb_fcond_wait(BbFutexCond *c, BbFutexMutex *m, int type, const struct timespec *deadline)
{
    if (atomic_load_explicit(&m->owner, memory_order_relaxed) != bb_thread_key()) return EPERM;
    atomic_fetch_add_explicit(&c->waiters, 1, memory_order_seq_cst);
    const uint32_t seq = atomic_load_explicit(&c->seq, memory_order_seq_cst);
    const uint32_t depth = m->count;
    m->count = 1;
    bb_fmutex_unlock(m, type);
    int64_t timeout = -1;
    int error = 0;
    if (deadline && (timeout = bb_ns_until(deadline)) <= 0) error = ETIMEDOUT;
    if (!error) bb_futex_wait(&c->seq, seq, timeout);
    atomic_fetch_sub_explicit(&c->waiters, 1, memory_order_relaxed);
    bb_fmutex_lock(m, type, 0, NULL);
    m->count = depth;
    if (!error && deadline && atomic_load_explicit(&c->seq, memory_order_relaxed) == seq && bb_ns_until(deadline) <= 0)
        error = ETIMEDOUT;
    return error;
}

static inline void bb_fcond_wake(BbFutexCond *c, int32_t count)
{
    atomic_fetch_add_explicit(&c->seq, 1, memory_order_seq_cst);
    if (atomic_load_explicit(&c->waiters, memory_order_seq_cst)) bb_futex_wake(&c->seq, count);
}

// ---- Rwlock: readers in the low 30 bits of state, BB_RW_WRITER while a writer holds it. Readers
// wait while a writer holds or waits for it, unless the thread already holds a read lock
// (prefer_reader, as FreeBSD's libthr does, so a recursive read never deadlocks on a writer).
enum { BB_RW_WRITER = 1u << 30, BB_RW_READERS = BB_RW_WRITER - 1 };
typedef struct {
    BbFutexWord state;
    _Atomic uint32_t writers_waiting;
    BbFutexWord seq;
    _Atomic uint32_t sleepers;
} BbFutexRw;

static inline void bb_frw_wake_all(BbFutexRw *rw)
{
    if (!atomic_load_explicit(&rw->sleepers, memory_order_seq_cst)) return;
    atomic_fetch_add_explicit(&rw->seq, 1, memory_order_seq_cst);
    bb_futex_wake(&rw->seq, BB_FUTEX_ALL);
}

// Sleeps until seq moves while `blocked` still holds after counting itself in. 1: timed out.
static inline int bb_frw_sleep(BbFutexRw *rw, int writer, int prefer_reader, const struct timespec *deadline)
{
    atomic_fetch_add_explicit(&rw->sleepers, 1, memory_order_seq_cst);
    const uint32_t seq = atomic_load_explicit(&rw->seq, memory_order_seq_cst);
    const uint32_t s = atomic_load_explicit(&rw->state, memory_order_seq_cst);
    const int blocked = writer ? s != 0
                               : (s & BB_RW_WRITER) ||
                                     (!prefer_reader && atomic_load_explicit(&rw->writers_waiting, memory_order_seq_cst));
    int timed_out = 0;
    if (blocked) {
        int64_t timeout = -1;
        if (deadline && (timeout = bb_ns_until(deadline)) <= 0) timed_out = 1;
        else bb_futex_wait(&rw->seq, seq, timeout);
    }
    atomic_fetch_sub_explicit(&rw->sleepers, 1, memory_order_relaxed);
    return timed_out;
}

static inline int bb_frw_rdlock(BbFutexRw *rw, int prefer_reader, int try_only, const struct timespec *deadline)
{
    for (;;) {
        uint32_t s = atomic_load_explicit(&rw->state, memory_order_relaxed);
        if (!(s & BB_RW_WRITER) &&
            (prefer_reader || !atomic_load_explicit(&rw->writers_waiting, memory_order_relaxed))) {
            if ((s & BB_RW_READERS) == BB_RW_READERS) return EAGAIN;
            if (atomic_compare_exchange_weak_explicit(&rw->state, &s, s + 1, memory_order_acquire, memory_order_relaxed))
                return 0;
            continue;
        }
        if (try_only) return EBUSY;
        if (bb_frw_sleep(rw, 0, prefer_reader, deadline)) return ETIMEDOUT;
    }
}

static inline int bb_frw_wrlock(BbFutexRw *rw, int try_only, const struct timespec *deadline)
{
    uint32_t s = 0;
    if (atomic_compare_exchange_strong_explicit(&rw->state, &s, BB_RW_WRITER, memory_order_acquire, memory_order_relaxed))
        return 0;
    if (try_only) return EBUSY;
    atomic_fetch_add_explicit(&rw->writers_waiting, 1, memory_order_seq_cst);
    for (;;) {
        s = 0;
        if (atomic_compare_exchange_strong_explicit(&rw->state, &s, BB_RW_WRITER, memory_order_acquire,
                                                    memory_order_relaxed)) {
            atomic_fetch_sub_explicit(&rw->writers_waiting, 1, memory_order_seq_cst);
            return 0;
        }
        if (bb_frw_sleep(rw, 1, 0, deadline)) {
            atomic_fetch_sub_explicit(&rw->writers_waiting, 1, memory_order_seq_cst);
            bb_frw_wake_all(rw); // readers held back only by this writer
            return ETIMEDOUT;
        }
    }
}

// The caller holds it (the read count or the write lock).
static inline void bb_frw_unlock(BbFutexRw *rw)
{
    const uint32_t s = atomic_load_explicit(&rw->state, memory_order_relaxed);
    if (s & BB_RW_WRITER) {
        atomic_store_explicit(&rw->state, 0, memory_order_seq_cst);
        bb_frw_wake_all(rw);
    } else if (atomic_fetch_sub_explicit(&rw->state, 1, memory_order_seq_cst) == 1) {
        bb_frw_wake_all(rw);
    }
}
