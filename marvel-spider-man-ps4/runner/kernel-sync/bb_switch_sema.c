#include "bb_nid.h"
/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Adapted from bloodborne-runtime/src/runtime_sema.c (GPL-2.0-or-later).
 * Preserve its PS4 ABI, token accounting, FIFO scan, and wake results. */
#define _POSIX_C_SOURCE 200809L
#include "bb_switch_sema.h"
#include "../sync/bb_futex.h"
#include "../thread/bb_leave.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define GUEST_ERROR(n) ((int32_t)(UINT32_C(0x80020000) | (n)))
#define NS_PER_SECOND UINT64_C(1000000000)

typedef struct Waiter {
    int32_t need;
    int32_t result;
    int done;
    BbFutexWord word; /* bit 0 set with done; the leave adds 2 (it sleeps on this) */
    clockid_t condition_clock;
    pthread_cond_t event;
    struct Waiter *next;
} Waiter;

/* Every semaphore has its own lock: Horizon hands a contended lock to the thread it wakes, which
 * holds it until it gets a core, so one process-wide lock made the game's threads queue on each
 * other's semaphores. A semaphore is found by id without a lock (a table that never
 * moves) and its memory is never returned to malloc while the game runs: a deleted one is reused
 * for a later semaphore only once no waiter still holds it, and every operation checks the id
 * again under the semaphore's lock (ids are never reused), so one that found it just before the
 * delete gets "no such semaphore" as it would have a moment later. registry_lock orders
 * creation, deletion and shutdown (always taken before a semaphore's lock). */
typedef struct Sema {
    uint32_t id;
    uint32_t attr;
    int32_t count;
    int32_t initial;
    int32_t maximum;
    unsigned active; /* waiters inside wait_count */
    int deleted;
    pthread_mutex_t lock; /* initialized once, never destroyed (an old finder may take it) */
    BbFutexMutex fast;    /* the lock instead of `lock`, unless BB_FAST_LOCKS=0 */
    Waiter *first;
    struct Sema *next; /* free list */
} Sema;

typedef struct SemaState {
    uint32_t next_id;
    _Atomic size_t waiting;
    BbSwitchSemaWritten written;
    void *opaque;
} SemaState;

static pthread_mutex_t registry_lock = PTHREAD_MUTEX_INITIALIZER;
/* Semaphores on the futex lock (bb_futex.h), each waiter sleeping on its own word and woken after
 * the lock is let go: waking under libnx's hand-off mutex makes each woken thread queue on it. */
static int fast_locks = 1;
static SemaState *_Atomic active_state;
static Sema *free_semas; /* deleted and drained, for reuse (under registry_lock) */

static void guest_write(SemaState *state, const void *address, size_t bytes)
{
    if (state->written) state->written((uintptr_t)address, bytes, state->opaque);
}

static void host_check(int result)
{
    if (result) {
        fprintf(stderr, "STOP: semaphore host error %d\n", result);
        abort();
    }
}

static int clock_ns(clockid_t id, uint64_t *value)
{
    struct timespec now;
    if (clock_gettime(id, &now) != 0 || now.tv_sec < 0) return -1;
    *value = (uint64_t)now.tv_sec * NS_PER_SECOND + (uint64_t)now.tv_nsec;
    return 0;
}

static struct timespec as_timespec(uint64_t ns)
{
    struct timespec t;
    t.tv_sec = (time_t)(ns / NS_PER_SECOND);
    t.tv_nsec = (long)(ns % NS_PER_SECOND);
    return t;
}

static void sema_lock(Sema *sema)
{
    if (fast_locks) bb_fmutex_lock(&sema->fast, BB_MUTEX_NORMAL, 0, NULL);
    else host_check(pthread_mutex_lock(&sema->lock));
}

static void sema_unlock(Sema *sema)
{
    if (fast_locks) bb_fmutex_unlock(&sema->fast, BB_MUTEX_NORMAL);
    else host_check(pthread_mutex_unlock(&sema->lock));
}

/* Under the semaphore's lock, the waiter unlinked. With fast locks the caller wakes the word
 * after unlocking (or now, wake_now); the waiter may be gone by then, which a wake survives. */
static void finish_waiter(Waiter *waiter, int32_t result, int wake_now)
{
    waiter->result = result;
    waiter->done = 1;
    if (!fast_locks) {
        host_check(pthread_cond_signal(&waiter->event));
        return;
    }
    atomic_fetch_or_explicit(&waiter->word, 1, memory_order_release);
    if (wake_now) bb_futex_wake(&waiter->word, 1);
}

/* By id (ids count up from 1): chunks of slots made on first use under registry_lock and never
 * moved or freed, read without a lock. 64M ids. */
enum { SEMA_CHUNK_BITS = 10, SEMA_CHUNK = 1 << SEMA_CHUNK_BITS, SEMA_CHUNKS = 65536 };
typedef _Atomic(Sema *) SemaSlot;
static _Atomic(SemaSlot *) sema_chunks[SEMA_CHUNKS];

static int by_id_set(uint32_t id, Sema *sema)
{
    const uint32_t c = id >> SEMA_CHUNK_BITS;
    if (c >= SEMA_CHUNKS) return -1;
    SemaSlot *chunk = atomic_load_explicit(&sema_chunks[c], memory_order_relaxed);
    if (!chunk) {
        if (!sema) return 0;
        chunk = calloc(SEMA_CHUNK, sizeof(*chunk));
        if (!chunk) return -1;
        atomic_store_explicit(&sema_chunks[c], chunk, memory_order_release);
    }
    atomic_store_explicit(&chunk[id & (SEMA_CHUNK - 1)], sema, memory_order_release);
    return 0;
}

static Sema *find(uint32_t id)
{
    const uint32_t c = id >> SEMA_CHUNK_BITS;
    if (c >= SEMA_CHUNKS) return NULL;
    SemaSlot *chunk = atomic_load_explicit(&sema_chunks[c], memory_order_acquire);
    return chunk ? atomic_load_explicit(&chunk[id & (SEMA_CHUNK - 1)], memory_order_acquire) : NULL;
}

/* The semaphore `id` names, locked; NULL (nothing locked) when there is none. */
static Sema *lock_live(uint32_t id)
{
    Sema *sema = find(id);
    if (!sema) return NULL;
    sema_lock(sema);
    if (sema->id == id && !sema->deleted) return sema;
    sema_unlock(sema);
    return NULL;
}

/* A deleted semaphore no waiter holds any more, for reuse. Under registry_lock. */
static void release_locked(Sema *sema)
{
    sema->next = free_semas;
    free_semas = sema;
}

static void unlink_waiter(Sema *sema, Waiter *waiter)
{
    Waiter **link = &sema->first;
    while (*link && *link != waiter) link = &(*link)->next;
    if (*link) *link = waiter->next;
}

static int32_t condition_init(Waiter *waiter)
{
    waiter->condition_clock = CLOCK_REALTIME;
    pthread_condattr_t attr;
    if (pthread_condattr_init(&attr) == 0) {
        if (pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0 &&
            pthread_cond_init(&waiter->event, &attr) == 0) {
            waiter->condition_clock = CLOCK_MONOTONIC;
            host_check(pthread_condattr_destroy(&attr));
            return 0;
        }
        host_check(pthread_condattr_destroy(&attr));
    }
    int error = pthread_cond_init(&waiter->event, NULL);
    if (!error) return 0;
    return GUEST_ERROR(error == ENOMEM ? 12 : error == EAGAIN ? 35 : 5);
}

/* Upstream uses a monotonic absolute deadline. With a default pthread condvar,
 * convert its remaining monotonic duration to a realtime absolute deadline. */
static int condition_deadline(const Waiter *waiter, uint64_t deadline_ns,
                              struct timespec *deadline)
{
    uint64_t now;
    if (clock_ns(CLOCK_MONOTONIC, &now)) return EIO;
    if (now >= deadline_ns) return ETIMEDOUT;
    if (waiter->condition_clock == CLOCK_MONOTONIC) {
        *deadline = as_timespec(deadline_ns);
        return 0;
    }
    uint64_t realtime;
    if (clock_ns(CLOCK_REALTIME, &realtime)) return EIO;
    uint64_t remaining = deadline_ns - now;
    *deadline = as_timespec(realtime + remaining);
    return 0;
}

/* Under the semaphore's lock. */
static int32_t wake_all(Sema *sema, int32_t result)
{
    int32_t count = 0;
    while (sema->first) {
        Waiter *waiter = sema->first;
        sema->first = waiter->next;
        ++count;
        finish_waiter(waiter, result, 1);
    }
    return count;
}

/* Leaving for the launcher: every waiter wakes to find the leave (bb_leave.h). */
static void wake_waiters(void)
{
    host_check(pthread_mutex_lock(&registry_lock));
    if (atomic_load_explicit(&active_state, memory_order_acquire)) {
        for (uint32_t c = 0; c < SEMA_CHUNKS; ++c) {
            SemaSlot *chunk = atomic_load_explicit(&sema_chunks[c], memory_order_relaxed);
            if (!chunk) continue;
            for (uint32_t i = 0; i < SEMA_CHUNK; ++i) {
                Sema *sema = atomic_load_explicit(&chunk[i], memory_order_relaxed);
                if (!sema) continue;
                sema_lock(sema);
                for (Waiter *waiter = sema->first; waiter; waiter = waiter->next) {
                    if (fast_locks) {
                        atomic_fetch_add_explicit(&waiter->word, 2, memory_order_release);
                        bb_futex_wake(&waiter->word, 1);
                    } else {
                        host_check(pthread_cond_signal(&waiter->event));
                    }
                }
                sema_unlock(sema);
            }
        }
    }
    host_check(pthread_mutex_unlock(&registry_lock));
}

int bb_switch_sema_init(BbSwitchSema *context, BbSwitchSemaWritten written,
                        void *opaque)
{
    static int waker_added;
    if (!waker_added) {
        waker_added = 1;
        bb_leave_add_waker(wake_waiters);
    }
    if (!context) return -1;
    SemaState *state = calloc(1, sizeof(*state));
    if (!state) return -1;
    state->next_id = 1;
    state->written = written;
    state->opaque = opaque;
    host_check(pthread_mutex_lock(&registry_lock));
    if (atomic_load(&active_state) || context->state) {
        host_check(pthread_mutex_unlock(&registry_lock));
        free(state);
        return -1;
    }
    const char *fast_env = getenv("BB_FAST_LOCKS");
    fast_locks = !(fast_env && fast_env[0] == '0');
    atomic_store_explicit(&active_state, state, memory_order_release);
    context->state = state;
    host_check(pthread_mutex_unlock(&registry_lock));
    return 0;
}

static int32_t sem_create(uint32_t *out, const char *name, uint32_t attr,
                          int32_t initial, int32_t maximum, const void *options)
{
    if (!out || !name || attr > 2 || initial < 0 || maximum <= 0 ||
        initial > maximum || options) return GUEST_ERROR(22);
    host_check(pthread_mutex_lock(&registry_lock));
    SemaState *state = atomic_load_explicit(&active_state, memory_order_relaxed);
    if (!state) {
        host_check(pthread_mutex_unlock(&registry_lock));
        return GUEST_ERROR(13);
    }
    if (state->next_id == UINT32_MAX) {
        host_check(pthread_mutex_unlock(&registry_lock));
        return GUEST_ERROR(28);
    }
    Sema *sema = free_semas;
    if (sema) {
        free_semas = sema->next;
    } else {
        sema = calloc(1, sizeof(*sema));
        if (!sema || pthread_mutex_init(&sema->lock, NULL)) {
            host_check(pthread_mutex_unlock(&registry_lock));
            free(sema);
            return GUEST_ERROR(12);
        }
    }
    const uint32_t id = state->next_id;
    /* A reused one may be locked meanwhile by an operation that found it under its old id. */
    sema_lock(sema);
    sema->id = id;
    sema->attr = attr;
    sema->count = sema->initial = initial;
    sema->maximum = maximum;
    sema->active = 0;
    sema->deleted = 0;
    sema->first = NULL;
    sema->next = NULL;
    sema_unlock(sema);
    if (by_id_set(id, sema)) {
        sema->deleted = 1;
        release_locked(sema);
        host_check(pthread_mutex_unlock(&registry_lock));
        return GUEST_ERROR(12);
    }
    ++state->next_id;
    *out = id;
    guest_write(state, out, sizeof(*out));
    host_check(pthread_mutex_unlock(&registry_lock));
    return 0;
}

static int32_t wait_count(uint32_t id, int32_t need, uint32_t *timeout, int block)
{
    SemaState *state = atomic_load_explicit(&active_state, memory_order_acquire);
    if (!state) return GUEST_ERROR(13);
    /* Leaving, and no lock to finish with: the thread ends at the boundary instead. */
    if (block && __builtin_expect(bb_leaving(), 0) && bb_leave_skip_wait(0)) return 0;
    Sema *sema = lock_live(id);
    if (!sema) return GUEST_ERROR(3);
    int32_t result = 0;
    int release = 0;
    if (need <= 0 || need > sema->maximum) result = GUEST_ERROR(22);
    else if (sema->count >= need) sema->count -= need;
    else if (!block) result = GUEST_ERROR(16);
    else if (timeout && !*timeout) result = GUEST_ERROR(60);
    else {
        Waiter waiter = {.need = need};
        result = fast_locks ? 0 : condition_init(&waiter);
        if (!result) {
            uint64_t deadline_ns = 0;
            if (timeout) {
                uint64_t now;
                if (clock_ns(CLOCK_MONOTONIC, &now)) result = GUEST_ERROR(5);
                else deadline_ns = now + (uint64_t)*timeout * 1000;
            }
            if (!result) {
                Waiter **tail = &sema->first;
                while (*tail) tail = &(*tail)->next;
                *tail = &waiter;
                ++sema->active;
                atomic_fetch_add_explicit(&state->waiting, 1, memory_order_relaxed);
                while (fast_locks && !waiter.done) {
                    /* Read under the lock: a signal or the leave after it changes the word. */
                    const uint32_t word = atomic_load_explicit(&waiter.word, memory_order_acquire);
                    int64_t timeout_ns = -1;
                    int timed_out = 0;
                    if (timeout) {
                        uint64_t now;
                        if (clock_ns(CLOCK_MONOTONIC, &now)) timed_out = 1;
                        else if (now >= deadline_ns) timed_out = 1;
                        else timeout_ns = (int64_t)(deadline_ns - now);
                    }
                    if (!timed_out) {
                        sema_unlock(sema);
                        bb_futex_wait(&waiter.word, word, timeout_ns);
                        sema_lock(sema);
                        if (waiter.done) break;
                        if (__builtin_expect(bb_leaving(), 0) && bb_leave_skip_wait(0)) {
                            unlink_waiter(sema, &waiter);
                            waiter.result = 0;
                            waiter.done = 1;
                            break;
                        }
                        continue;
                    }
                    unlink_waiter(sema, &waiter);
                    waiter.result = GUEST_ERROR(60);
                    waiter.done = 1;
                }
                while (!waiter.done) {
                    int error;
                    if (timeout) {
                        struct timespec deadline;
                        error = condition_deadline(&waiter, deadline_ns, &deadline);
                        if (!error) error = pthread_cond_timedwait(&waiter.event,
                                                                    &sema->lock, &deadline);
                    } else {
                        error = pthread_cond_wait(&waiter.event, &sema->lock);
                    }
                    if (waiter.done) break;
                    if (__builtin_expect(bb_leaving(), 0) && bb_leave_skip_wait(0)) {
                        unlink_waiter(sema, &waiter); /* woken for the leave */
                        waiter.result = 0;
                        waiter.done = 1;
                        break;
                    }
                    if (error == ETIMEDOUT) {
                        uint64_t now;
                        if (clock_ns(CLOCK_MONOTONIC, &now)) error = EIO;
                        else if (now < deadline_ns) continue;
                    }
                    if (error) {
                        unlink_waiter(sema, &waiter);
                        waiter.result = GUEST_ERROR(error == ETIMEDOUT ? 60 : 5);
                        waiter.done = 1;
                    }
                }
                result = waiter.result;
                if (timeout) {
                    uint64_t now;
                    if (result || clock_ns(CLOCK_MONOTONIC, &now)) *timeout = 0;
                    else *timeout = now >= deadline_ns ? 0 :
                        (uint32_t)((deadline_ns - now) / 1000);
                    guest_write(state, timeout, sizeof(*timeout));
                }
                if (!fast_locks) host_check(pthread_cond_destroy(&waiter.event));
                release = !--sema->active && sema->deleted;
                atomic_fetch_sub_explicit(&state->waiting, 1, memory_order_release);
            } else if (!fast_locks) {
                host_check(pthread_cond_destroy(&waiter.event));
            }
        }
    }
    sema_unlock(sema);
    if (release) {
        /* The last waiter of a deleted semaphore. */
        host_check(pthread_mutex_lock(&registry_lock));
        release_locked(sema);
        host_check(pthread_mutex_unlock(&registry_lock));
    }
    return result;
}

static int32_t sem_wait(uint32_t id, int32_t need, uint32_t *timeout)
{
    return wait_count(id, need, timeout, 1);
}

static int32_t sem_poll(uint32_t id, int32_t need)
{
    return wait_count(id, need, NULL, 0);
}

static int32_t sem_signal(uint32_t id, int32_t count)
{
    if (!atomic_load_explicit(&active_state, memory_order_acquire)) return GUEST_ERROR(13);
    Sema *sema = lock_live(id);
    if (!sema) return GUEST_ERROR(3);
    int32_t result = 0;
    enum { WAKE_LATER = 16 };
    BbFutexWord *wake[WAKE_LATER];
    unsigned woken = 0;
    if (count <= 0 || count > sema->maximum - sema->count)
        result = GUEST_ERROR(22);
    else {
        sema->count += count;
        Waiter **link = &sema->first;
        while (*link) {
            Waiter *waiter = *link;
            if (waiter->need > sema->count) {
                link = &waiter->next;
                continue;
            }
            sema->count -= waiter->need;
            *link = waiter->next;
            const int later = fast_locks && woken < WAKE_LATER;
            if (later) wake[woken++] = &waiter->word;
            finish_waiter(waiter, 0, !later);
        }
    }
    sema_unlock(sema);
    for (unsigned i = 0; i < woken; ++i) bb_futex_wake(wake[i], 1);
    return result;
}

static int32_t sem_cancel(uint32_t id, int32_t count, int32_t *waiters)
{
    SemaState *state = atomic_load_explicit(&active_state, memory_order_acquire);
    if (!state) return GUEST_ERROR(13);
    Sema *sema = lock_live(id);
    if (!sema) return GUEST_ERROR(3);
    int32_t result = 0;
    if (count > sema->maximum) result = GUEST_ERROR(22);
    else {
        int32_t woken = wake_all(sema, GUEST_ERROR(85));
        if (waiters) {
            *waiters = woken;
            guest_write(state, waiters, sizeof(*waiters));
        }
        sema->count = count < 0 ? sema->initial : count;
    }
    sema_unlock(sema);
    return result;
}

static int32_t sem_delete(uint32_t id)
{
    host_check(pthread_mutex_lock(&registry_lock));
    if (!atomic_load_explicit(&active_state, memory_order_relaxed)) {
        host_check(pthread_mutex_unlock(&registry_lock));
        return GUEST_ERROR(13);
    }
    Sema *sema = lock_live(id);
    if (!sema) {
        host_check(pthread_mutex_unlock(&registry_lock));
        return GUEST_ERROR(3);
    }
    by_id_set(id, NULL);
    sema->deleted = 1;
    wake_all(sema, GUEST_ERROR(13));
    const int release = !sema->active; /* else its last waiter does it */
    sema_unlock(sema);
    if (release) release_locked(sema);
    host_check(pthread_mutex_unlock(&registry_lock));
    return 0;
}

/* Wakes every waiter and waits for them to leave. The semaphores and the state stay allocated
 * (an operation that read them just before may still be using them); they are taken out of the
 * table, so a context initialized later starts empty. */
void bb_switch_sema_shutdown(BbSwitchSema *context)
{
    if (!context) return;
    host_check(pthread_mutex_lock(&registry_lock));
    SemaState *state = (SemaState *)context->state;
    if (!state || state != atomic_load(&active_state)) {
        host_check(pthread_mutex_unlock(&registry_lock));
        return;
    }
    atomic_store_explicit(&active_state, NULL, memory_order_release);
    context->state = NULL;
    for (uint32_t c = 0; c < SEMA_CHUNKS; ++c) {
        SemaSlot *chunk = atomic_load_explicit(&sema_chunks[c], memory_order_relaxed);
        if (!chunk) continue;
        for (uint32_t i = 0; i < SEMA_CHUNK; ++i) {
            Sema *sema = atomic_load_explicit(&chunk[i], memory_order_relaxed);
            if (!sema) continue;
            sema_lock(sema);
            sema->deleted = 1;
            wake_all(sema, GUEST_ERROR(13));
            sema_unlock(sema);
            atomic_store_explicit(&chunk[i], NULL, memory_order_relaxed);
        }
    }
    free_semas = NULL; /* left allocated: a stale finder must not see one reused under a new state */
    host_check(pthread_mutex_unlock(&registry_lock));
    while (atomic_load_explicit(&state->waiting, memory_order_acquire)) {
        const struct timespec pause = {0, 1000000};
        nanosleep(&pause, NULL);
    }
}

uintptr_t bb_switch_sema_resolve(const char *nid, int is_data)
{
    if (!nid || is_data) return 0;
    if (!atomic_load_explicit(&active_state, memory_order_acquire)) return 0;
    if (bb_nid_eq(nid, "188x57JYp0g#p#J")) return (uintptr_t)sem_create;
    if (bb_nid_eq(nid, "Zxa0VhQVTsk#p#J")) return (uintptr_t)sem_wait;
    if (bb_nid_eq(nid, "4czppHBiriw#p#J")) return (uintptr_t)sem_signal;
    if (bb_nid_eq(nid, "12wOHk8ywb0#p#J")) return (uintptr_t)sem_poll;
    if (bb_nid_eq(nid, "4DM06U2BNEY#p#J")) return (uintptr_t)sem_cancel;
    if (bb_nid_eq(nid, "R1Jvn8bSCW8#p#J")) return (uintptr_t)sem_delete;
    return 0;
}
