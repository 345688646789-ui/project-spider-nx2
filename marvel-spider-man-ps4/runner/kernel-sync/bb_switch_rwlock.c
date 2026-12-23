#include "bb_nid.h"
// SPDX-License-Identifier: GPL-2.0-or-later
// Adapted from pinned bloodborne-runtime/src/runtime_rwlock.c (GPL-2.0-or-
// later). Its ownership, lazy-init, and pthread timeout behavior are kept;
// guest-visible handles are allocated in guest memory rather than exposing
// host heap addresses. Non-default attributes return EINVAL explicitly.
//
// Lock and unlock take no global lock: a token's slab gives its rwlock without a lock
// (bb_switch_sync.c's design), and each thread keeps the rwlocks it holds in its own table.
// Create and destroy still hold registry_lock.
#define _GNU_SOURCE
#include "bb_switch_rwlock.h"
#include "../thread/bb_leave.h"
#include "../sync/bb_futex.h"

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define ERR(n) ((int32_t)(UINT32_C(0x80020000) | (n)))
#define GUEST_POINTER_LIMIT (UINT64_C(1) << 40)
enum {
    TOKEN_SLAB_BYTES = 4096,
    SLAB_SLOTS = TOKEN_SLAB_BYTES / sizeof(uintptr_t),
    MAX_SLABS = 4096,
    QUARANTINE = 4096,
    HELD_MAX = 64,
};

typedef struct Rwlock {
    void *token;
    pthread_rwlock_t native;
    BbFutexRw fast; // bb_futex.h: newlib's rwlock takes an inner mutex on every read lock and unlock
} Rwlock;
typedef struct { int64_t seconds, nanoseconds; } GuestTime;
typedef struct { uintptr_t base; uintptr_t *entries; } Slab;

static pthread_mutex_t registry_lock = PTHREAD_MUTEX_INITIALIZER;
static BbSwitchRwlock *active;
static uint8_t *token_next, *token_end;
static Slab slabs[MAX_SLABS];
static size_t slab_count;
static int slabs_unsorted;
// A destroyed rwlock stays readable here for QUARANTINE more destroys: a lock-free reader may
// have just read its pointer.
static Rwlock *quarantine[QUARANTINE];
static size_t quarantine_next;

// The rwlocks this thread holds: its read count, or that it is the writer.
typedef struct { Rwlock *lock; unsigned readers, writer; } Held;
static _Thread_local Held held[HELD_MAX];
static _Thread_local unsigned held_count;
static _Thread_local unsigned read_holds; // read locks this thread holds, of any rwlock
static int fast_locks = 1;                // BB_FAST_LOCKS=0 (dev/env.txt): newlib's rwlock

static int32_t error(int e)
{
    if (!e) return 0;
    switch (e) {
    case EPERM: return ERR(1);
    case EDEADLK: return ERR(11);
    case ENOMEM: return ERR(12);
    case EBUSY: return ERR(16);
    case EINVAL: return ERR(22);
    case EAGAIN: return ERR(35);
    case ETIMEDOUT: return ERR(60);
    default:
        fprintf(stderr, "rwlock: unexpected host error %d\n", e);
        return ERR(5);
    }
}

static BbSwitchRwlock *current(void)
{
    return __atomic_load_n(&active, __ATOMIC_ACQUIRE);
}

static void guest_write(void *address, size_t bytes)
{
    BbSwitchRwlock *a = current();
    if (a && a->written) a->written((uintptr_t)address, bytes, a->opaque);
}

static uintptr_t *slot_entry(uintptr_t token)
{
    const size_t n = __atomic_load_n(&slab_count, __ATOMIC_ACQUIRE);
    size_t found = SIZE_MAX;
    if (__atomic_load_n(&slabs_unsorted, __ATOMIC_RELAXED)) {
        for (size_t i = 0; i < n; ++i)
            if (token - slabs[i].base < TOKEN_SLAB_BYTES) { found = i; break; }
    } else {
        size_t lo = 0, hi = n;
        while (lo < hi) {
            const size_t mid = lo + (hi - lo) / 2;
            if (slabs[mid].base <= token) lo = mid + 1;
            else hi = mid;
        }
        if (lo) found = lo - 1;
    }
    if (found == SIZE_MAX) return NULL;
    const uintptr_t offset = token - slabs[found].base;
    if (offset >= TOKEN_SLAB_BYTES || (offset & (sizeof(uintptr_t) - 1))) return NULL;
    return &slabs[found].entries[offset / sizeof(uintptr_t)];
}

static Rwlock *lookup(uintptr_t token)
{
    if (token < 2) return NULL;
    uintptr_t *entry = slot_entry(token);
    if (!entry) return NULL;
    Rwlock *r = (Rwlock *)__atomic_load_n(entry, __ATOMIC_ACQUIRE);
    return r && r->token == (void *)token ? r : NULL;
}

// Registry lock required. Tokens are never dereferenced and never recycled.
static void *new_token(void)
{
    BbSwitchRwlock *a = current();
    if (!a || !a->alloc_guest) return NULL;
    if (token_next == token_end) {
        uint8_t *slab = a->alloc_guest(TOKEN_SLAB_BYTES, a->opaque);
        if (!slab || (uintptr_t)slab <= 2 ||
            ((uintptr_t)slab & (sizeof(uintptr_t) - 1))) return NULL;
#ifdef __SWITCH__
        if ((uintptr_t)slab > GUEST_POINTER_LIMIT - TOKEN_SLAB_BYTES)
            return NULL;
#endif
        const size_t n = __atomic_load_n(&slab_count, __ATOMIC_RELAXED);
        uintptr_t *entries = calloc(SLAB_SLOTS, sizeof(*entries));
        if (n == MAX_SLABS || !entries) { free(entries); return NULL; }
        if (n && (uintptr_t)slab < slabs[n - 1].base)
            __atomic_store_n(&slabs_unsorted, 1, __ATOMIC_SEQ_CST);
        slabs[n] = (Slab){(uintptr_t)slab, entries};
        __atomic_store_n(&slab_count, n + 1, __ATOMIC_RELEASE);
        token_next = slab;
        token_end = slab + TOKEN_SLAB_BYTES;
    }
    void *token = token_next;
    token_next += sizeof(uintptr_t);
    return token;
}

// Registry lock required.
static void slot_set(void *token, Rwlock *r)
{
    uintptr_t *entry = slot_entry((uintptr_t)token);
    if (entry) __atomic_store_n(entry, (uintptr_t)r, __ATOMIC_SEQ_CST);
}

// Registry lock required.
static void quarantine_put(Rwlock *r)
{
    Rwlock *old = quarantine[quarantine_next];
    if (old) {
        pthread_rwlock_destroy(&old->native);
        free(old);
    }
    quarantine[quarantine_next] = r;
    quarantine_next = (quarantine_next + 1) % QUARANTINE;
}

// Registry lock required.
static int create_locked(void **out)
{
    Rwlock *r = calloc(1, sizeof(*r));
    if (!r) return ENOMEM;
    int e = pthread_rwlock_init(&r->native, NULL);
    if (e) { free(r); return e; }
    r->token = new_token();
    if (!r->token) {
        pthread_rwlock_destroy(&r->native);
        free(r);
        return ENOMEM;
    }
    slot_set(r->token, r);
    *out = r->token;
    guest_write(out, sizeof(*out));
    return 0;
}

static int32_t rw_init(void **out, void *const *attr, const char *name)
{
    (void)name;
    if (!out || (attr && !*attr)) return error(EINVAL);
    // Upstream aborts on non-default attributes. A guest error keeps the
    // entire process alive while refusing unsupported semantics.
    if (attr) return error(EINVAL);
    pthread_mutex_lock(&registry_lock);
    int e = current() ? create_locked(out) : EINVAL;
    pthread_mutex_unlock(&registry_lock);
    return error(e);
}

// The rwlock behind *handle; `create`: a handle still 0 gets one (the static initializer).
static Rwlock *get(void **handle, int create, int *e)
{
    Rwlock *r = current() ? lookup((uintptr_t)*handle) : NULL;
    if (r) return r;
    pthread_mutex_lock(&registry_lock);
    *e = 0;
    if (!current()) *e = EINVAL;
    else if (!*handle && create) *e = create_locked(handle);
    r = *e ? NULL : lookup((uintptr_t)*handle);
    pthread_mutex_unlock(&registry_lock);
    if (!r && !*e) *e = EINVAL;
    return r;
}

static Held *held_find(const Rwlock *r)
{
    for (unsigned i = 0; i < held_count; ++i)
        if (held[i].lock == r) return &held[i];
    return NULL;
}

static void held_drop(Held *h)
{
    if (h->readers || h->writer) return;
    *h = held[--held_count];
}

static int try_write(Rwlock *r)
{
    return fast_locks ? bb_frw_wrlock(&r->fast, 1, NULL) : pthread_rwlock_trywrlock(&r->native);
}
static int unlock_native(Rwlock *r, int reader)
{
    const int e = fast_locks ? (bb_frw_unlock(&r->fast), 0) : pthread_rwlock_unlock(&r->native);
    if (!e && reader && read_holds) --read_holds;
    return e;
}

// Lets go of the rwlock `token` for a game thread ended while holding it (bb_leave.h
// bb_leave_lock_held), as rw_unlock does.
static void leave_release_rwlock(void *token)
{
    Rwlock *r = current() ? lookup((uintptr_t)token) : NULL;
    Held *h = r ? held_find(r) : NULL;
    if (h && (h->readers || h->writer) && !unlock_native(r, !h->writer)) {
        if (h->writer) h->writer = 0;
        else --h->readers;
    }
    if (h) held_drop(h);
}

enum Operation { READ, WRITE, TRY_READ, TRY_WRITE, TIMED_READ, TIMED_WRITE };
static int32_t acquire(void **handle, enum Operation op, const GuestTime *time)
{
    if (!handle) return error(EINVAL);
    int writer = op == WRITE || op == TRY_WRITE || op == TIMED_WRITE;
    int attempt = op == TRY_READ || op == TRY_WRITE;
    int timed = op == TIMED_READ || op == TIMED_WRITE;
    // Leaving, and no lock to finish with: the thread ends at the boundary instead.
    if (!attempt && __builtin_expect(bb_leaving(), 0) && bb_leave_skip_wait(0)) return 0;
    int e = 0;
    Rwlock *r = get(handle, 1, &e);
    if (!r) return error(e);
    Held *h = held_find(r);
    if (h && (h->writer || (writer && h->readers))) return error(attempt ? EBUSY : EDEADLK);
    if (h && h->readers == UINT_MAX) return error(EAGAIN);
    if (!h && held_count == HELD_MAX) {
        static int told;
        if (!__atomic_exchange_n(&told, 1, __ATOMIC_RELAXED))
            fprintf(stderr, "rwlock: a thread holds %d rwlocks at once; more are refused\n", HELD_MAX);
        return error(EAGAIN);
    }

    // Timed operations first try the lock, as in upstream and POSIX.
    const int prefer_reader = read_holds > 0;
    if (fast_locks)
        e = writer ? bb_frw_wrlock(&r->fast, attempt || timed, NULL)
                   : bb_frw_rdlock(&r->fast, prefer_reader, attempt || timed, NULL);
    else if (attempt || timed)
        e = writer ? pthread_rwlock_trywrlock(&r->native) :
                     pthread_rwlock_tryrdlock(&r->native);
    else
        e = writer ? pthread_rwlock_wrlock(&r->native) :
                     pthread_rwlock_rdlock(&r->native);
    if (timed && e == EBUSY) {
        if (!time || time->nanoseconds < 0 || time->nanoseconds >= 1000000000)
            e = EINVAL;
        else {
            struct timespec deadline = {
                .tv_sec = (time_t)time->seconds,
                .tv_nsec = (long)time->nanoseconds
            };
            if (fast_locks)
                e = writer ? bb_frw_wrlock(&r->fast, 0, &deadline)
                           : bb_frw_rdlock(&r->fast, prefer_reader, 0, &deadline);
            else
                e = writer ? pthread_rwlock_timedwrlock(&r->native, &deadline) :
                             pthread_rwlock_timedrdlock(&r->native, &deadline);
        }
    }
    if (!e) {
        if (!writer) ++read_holds;
        if (!h) {
            h = &held[held_count++];
            *h = (Held){r, 0, 0};
        }
        if (writer) h->writer = 1;
        else ++h->readers;
        bb_leave_lock_held(leave_release_rwlock, r->token);
    }
    return error(e);
}

static int32_t rw_read(void **r) { return acquire(r, READ, NULL); }
static int32_t rw_write(void **r) { return acquire(r, WRITE, NULL); }
static int32_t rw_tryread(void **r) { return acquire(r, TRY_READ, NULL); }
static int32_t rw_trywrite(void **r) { return acquire(r, TRY_WRITE, NULL); }
static int32_t rw_timedread(void **r, const GuestTime *t)
{ return acquire(r, TIMED_READ, t); }
static int32_t rw_timedwrite(void **r, const GuestTime *t)
{ return acquire(r, TIMED_WRITE, t); }

static int32_t rw_unlock(void **handle)
{
    if (!handle) return error(EINVAL);
    Rwlock *r = current() ? lookup((uintptr_t)*handle) : NULL;
    if (!r) return error(EINVAL);
    Held *h = held_find(r);
    if (!h || (!h->readers && !h->writer)) return error(EPERM);
    int e = unlock_native(r, !h->writer);
    if (!e) {
        if (h->writer) h->writer = 0;
        else --h->readers;
        bb_leave_lock_let_go(r->token);
        held_drop(h);
    }
    return error(e);
}

// Busy while any thread holds it (a write try fails) or this one does.
static int32_t rw_destroy(void **handle)
{
    if (!handle) return error(EINVAL);
    pthread_mutex_lock(&registry_lock);
    if (!current()) { pthread_mutex_unlock(&registry_lock); return error(EINVAL); }
    if (!*handle) { pthread_mutex_unlock(&registry_lock); return 0; }
    Rwlock *r = lookup((uintptr_t)*handle);
    if (!r) { pthread_mutex_unlock(&registry_lock); return error(EINVAL); }
    if (held_find(r)) { pthread_mutex_unlock(&registry_lock); return error(EBUSY); }
    int e = try_write(r);
    if (e) { pthread_mutex_unlock(&registry_lock); return error(e == EDEADLK ? EBUSY : e); }
    unlock_native(r, 0);
    slot_set(r->token, NULL);
    quarantine_put(r);
    *handle = (void *)(uintptr_t)1;
    guest_write(handle, sizeof(*handle));
    pthread_mutex_unlock(&registry_lock);
    return 0;
}

int bb_switch_rwlock_init(BbSwitchRwlock *context,
                          BbSwitchRwlockAlloc alloc_guest,
                          BbSwitchRwlockWritten written, void *opaque)
{
    if (!context || !alloc_guest) return -1;
    pthread_mutex_lock(&registry_lock);
    if (current()) { pthread_mutex_unlock(&registry_lock); return -1; }
    *context = (BbSwitchRwlock){.alloc_guest = alloc_guest,
        .written = written, .opaque = opaque, .initialized = 1};
    const char *fast_env = getenv("BB_FAST_LOCKS");
    fast_locks = !(fast_env && fast_env[0] == '0');
    token_next = token_end = NULL;
    __atomic_store_n(&active, context, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&registry_lock);
    return 0;
}

void bb_switch_rwlock_shutdown(BbSwitchRwlock *context)
{
    pthread_mutex_lock(&registry_lock);
    if (!context || context != current()) {
        pthread_mutex_unlock(&registry_lock);
        return;
    }
    __atomic_store_n(&active, NULL, __ATOMIC_RELEASE);
    context->initialized = 0;
    // The boot runner stops guest threads before shutdown. Held ones cannot be destroyed safely
    // and remain until process exit.
    const size_t n = __atomic_load_n(&slab_count, __ATOMIC_RELAXED);
    for (size_t s = 0; s < n; ++s)
        for (size_t i = 0; i < SLAB_SLOTS; ++i) {
            Rwlock *r = (Rwlock *)slabs[s].entries[i];
            if (!r || try_write(r)) continue;
            unlock_native(r, 0);
            slabs[s].entries[i] = 0;
            pthread_rwlock_destroy(&r->native);
            free(r);
        }
    pthread_mutex_unlock(&registry_lock);
}


static int32_t posix_rw_read(void **slot) { return rw_read(slot) == 0 ? 0 : 22; }
static int32_t posix_rw_write(void **slot) { return rw_write(slot) == 0 ? 0 : 22; }
static int32_t posix_rw_unlock(void **slot) { return rw_unlock(slot) == 0 ? 0 : 22; }

uintptr_t bb_switch_rwlock_resolve(const char *nid, int is_data)
{
    if (!nid || is_data || !current()) return 0;
    if (bb_nid_eq(nid, "6ULAa0fq4jA#p#J")) return (uintptr_t)rw_init;
    if (bb_nid_eq(nid, "BB+kb08Tl9A#p#J")) return (uintptr_t)rw_destroy;
    if (bb_nid_eq(nid, "Ox9i0c7L5w0#p#J")) return (uintptr_t)rw_read;
    if (bb_nid_eq(nid, "mqdNorrB+gI#p#J")) return (uintptr_t)rw_write;
    if (bb_nid_eq(nid, "XD3mDeybCnk#p#J")) return (uintptr_t)rw_tryread;
    if (bb_nid_eq(nid, "bIHoZCTomsI#p#J")) return (uintptr_t)rw_trywrite;
    if (bb_nid_eq(nid, "+L98PIbGttk#p#J")) return (uintptr_t)rw_unlock;
    if (bb_nid_eq(nid, "iPtZRWICjrM#p#J")) return (uintptr_t)rw_timedread;
    if (bb_nid_eq(nid, "adh--6nIqTk#p#J")) return (uintptr_t)rw_timedwrite;
    if (bb_nid_eq(nid, "iGjsr1WAtI0#p#J")) return (uintptr_t)posix_rw_read;
    if (bb_nid_eq(nid, "sIlRvQqsN2Y#p#J")) return (uintptr_t)posix_rw_write;
    if (bb_nid_eq(nid, "EgmLo6EWgso#p#J")) return (uintptr_t)posix_rw_unlock;
    return 0;
}
