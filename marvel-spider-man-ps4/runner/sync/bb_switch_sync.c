#include "bb_nid.h"
// SPDX-License-Identifier: GPL-2.0-or-later
// PS4 pthread pointer-to-handle ABI adapted from bloodborne-runtime's
// runtime_mutex.c (GPL-2.0-or-later). Guest tokens are never dereferenced;
// checked host registries reject stale or forged handles.
#define _XOPEN_SOURCE 700
#include "bb_switch_sync.h"
#include "../thread/bb_leave.h"
#include "bb_futex.h"

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define ERR(n) ((int32_t)(UINT32_C(0x80020000) | (n)))
#define DESTROYED ((void *)(uintptr_t)2)
#define GUEST_POINTER_LIMIT (UINT64_C(1) << 40)

typedef struct Attr Attr;
typedef struct Mutex Mutex;
typedef struct Cond Cond;
struct Attr { void *token; int type, protocol; Attr *next; };
struct Mutex {
    void *token;
    pthread_mutex_t native;
    unsigned inflight;
    Mutex *next;
    BbFutexMutex fast; // bb_futex.h, unless BB_FAST_LOCKS=0
    int type;          // BB_MUTEX_*
};
struct Cond {
    void *token;
    pthread_cond_t native;
    unsigned inflight;
    Cond *next;
    BbFutexCond fast;
};
typedef struct { int64_t seconds, nanoseconds; } GuestTimespec;

static BbSwitchSync *active;
static int fast_locks = 1; // BB_FAST_LOCKS=0 keeps libnx's mutexes and conditions
static pthread_mutex_t registry_lock = PTHREAD_MUTEX_INITIALIZER;
static Attr *attrs;
static Mutex *mutexes;
static Cond *conds;
static uint8_t *token_next, *token_end;
enum { TOKEN_SLAB_BYTES = 4096 };

// Token -> object hash tables, used under registry_lock. Tokens are never recycled, so a
// destroyed object leaves its token with a NULL object (a tombstone) until the next resize.
typedef struct { void *token, *object; } TableSlot;
typedef struct { TableSlot *slots; size_t mask, used; } Table;
static Table attr_table, mutex_table, cond_table;
static size_t table_hash(const void *token)
{
    uint64_t x = (uint64_t)(uintptr_t)token >> 3;
    x ^= x >> 33; x *= UINT64_C(0xff51afd7ed558ccd); x ^= x >> 33;
    return (size_t)x;
}
static void *table_find(const Table *t, const void *token)
{
    if (!t->slots) return NULL;
    for (size_t i = table_hash(token) & t->mask;; i = (i + 1) & t->mask) {
        if (t->slots[i].token == token) return t->slots[i].object;
        if (!t->slots[i].token) return NULL;
    }
}
static int table_put(Table *t, void *token, void *object)
{
    if (!t->slots || (t->used + 1) * 2 > t->mask + 1) {
        const size_t old_size = t->slots ? t->mask + 1 : 0;
        const size_t size = old_size ? old_size * 2 : 4096;
        TableSlot *slots = calloc(size, sizeof(*slots));
        if (!slots) return ENOMEM;
        Table grown = {slots, size - 1, 0};
        for (size_t i = 0; i < old_size; ++i)
            if (t->slots[i].token && t->slots[i].object) {
                size_t j = table_hash(t->slots[i].token) & grown.mask;
                while (grown.slots[j].token) j = (j + 1) & grown.mask;
                grown.slots[j] = t->slots[i];
                ++grown.used;
            }
        free(t->slots);
        *t = grown;
    }
    size_t i = table_hash(token) & t->mask;
    while (t->slots[i].token && t->slots[i].token != token) i = (i + 1) & t->mask;
    if (!t->slots[i].token) ++t->used;
    t->slots[i].token = token;
    t->slots[i].object = object;
    return 0;
}
static void table_del(Table *t, const void *token)
{
    if (!t->slots) return;
    for (size_t i = table_hash(token) & t->mask;; i = (i + 1) & t->mask) {
        if (t->slots[i].token == token) { t->slots[i].object = NULL; return; }
        if (!t->slots[i].token) return;
    }
}
static void table_clear(Table *t)
{
    free(t->slots);
    *t = (Table){0};
}

static int32_t ps4_error(int error)
{
    if (!error) return 0;
    switch (error) {
    case EPERM: return ERR(1);
    case ENOMEM: return ERR(12);
    case EBUSY: return ERR(16);
    case EINVAL: return ERR(22);
    case EAGAIN: return ERR(35);
    case EDEADLK: return ERR(11);
    case ETIMEDOUT: return ERR(60);
    default:
        fprintf(stderr, "STOP unexpected native pthread error %d\n", error);
        abort();
    }
}

static int32_t posix_result(int32_t result)
{
    return result ? (int32_t)((uint32_t)result & 0xffff) : 0;
}

static void guest_write(void *address, size_t bytes)
{
    if (active && active->written)
        active->written((uintptr_t)address, bytes, active->opaque);
}

// Lock-free lookup: tokens come from slabs, so a token's slab (a binary search: slabs are guest
// allocations at rising addresses) and its place in it give the object without a lock or a table.
// Entries hold the object, its kind in the low bits. Writers (create, destroy) still hold
// registry_lock. A destroyed mutex waits in a quarantine ring before it is freed: a lock-free
// reader may have just read its pointer.
enum { SLAB_SLOTS = TOKEN_SLAB_BYTES / sizeof(uintptr_t), MAX_SLABS = 8192, QUARANTINE = 4096 };
enum { KIND_COND = 1, KIND_MUTEX = 2 };
typedef struct { uintptr_t base; uintptr_t *entries; } Slab;
static Slab slabs[MAX_SLABS];
static size_t slab_count;
static int slabs_unsorted;
static void *quarantine[QUARANTINE];
static size_t quarantine_next;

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

// Called with registry_lock held.
static void slot_set(void *token, void *object, int kind)
{
    uintptr_t *entry = slot_entry((uintptr_t)token);
    if (entry) __atomic_store_n(entry, object ? (uintptr_t)object | (uintptr_t)kind : 0, __ATOMIC_SEQ_CST);
}

// Called with registry_lock held.
static void quarantine_free(void *object)
{
    free(quarantine[quarantine_next]);
    quarantine[quarantine_next] = object;
    quarantine_next = (quarantine_next + 1) % QUARANTINE;
}

// Called with registry_lock held. Each guest allocation supplies 512 opaque
// handles instead of consuming a page and guard gap for every 8-byte token.
// Tokens are never recycled within the process.
static void *new_token(void)
{
    if (!active || !active->alloc_guest) return NULL;
    if (token_next == token_end) {
        uint8_t *slab = active->alloc_guest(TOKEN_SLAB_BYTES, active->opaque);
        if (!slab || (uintptr_t)slab <= 2 ||
            ((uintptr_t)slab & (sizeof(uintptr_t) - 1)))
            return NULL;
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

static Attr *find_attr(void *token) { return table_find(&attr_table, token); }
static Mutex *find_mutex(void *token) { return table_find(&mutex_table, token); }
static Cond *find_cond(void *token) { return table_find(&cond_table, token); }

// Leaving for the launcher: every condition's waiters wake to find the leave (bb_leave.h).
static void wake_conds(void)
{
    pthread_mutex_lock(&registry_lock);
    for (Cond *cond = conds; cond; cond = cond->next) {
        if (fast_locks) bb_fcond_wake(&cond->fast, BB_FUTEX_ALL);
        else pthread_cond_broadcast(&cond->native);
    }
    pthread_mutex_unlock(&registry_lock);
}

int bb_switch_sync_init(BbSwitchSync *sync, BbSwitchSyncAlloc alloc_guest,
                        BbSwitchSyncWritten written, void *opaque)
{
    if (!sync || !alloc_guest) return -1;
    pthread_mutex_lock(&registry_lock);
    if (active) { pthread_mutex_unlock(&registry_lock); return -1; }
    token_next = token_end = NULL;
    *sync = (BbSwitchSync){.alloc_guest = alloc_guest, .written = written,
                           .opaque = opaque, .initialized = 1};
    const char *fast_env = getenv("BB_FAST_LOCKS");
    fast_locks = !(fast_env && fast_env[0] == '0');
    active = sync;
    pthread_mutex_unlock(&registry_lock);
    static int waker_added;
    if (!waker_added) {
        waker_added = 1;
        bb_leave_add_waker(wake_conds);
    }
    return 0;
}

void bb_switch_sync_shutdown(BbSwitchSync *sync)
{
    if (!sync || sync != active) return;
    pthread_mutex_lock(&registry_lock);
    // Shutdown is after guest threads have stopped; unresolved live objects
    // are process lifetime allocations and must not outlive this provider.
    while (conds) {
        Cond *next = conds->next;
        if (!__atomic_load_n(&conds->inflight, __ATOMIC_ACQUIRE) && !pthread_cond_destroy(&conds->native))
            free(conds);
        // A still-active guest wait retains its native object until process
        // exit; freeing it here would race the waiter.
        conds = next;
    }
    while (mutexes) {
        Mutex *next = mutexes->next;
        if (!__atomic_load_n(&mutexes->inflight, __ATOMIC_ACQUIRE) && !(fast_locks && bb_fmutex_held(&mutexes->fast)) &&
            !pthread_mutex_destroy(&mutexes->native))
            free(mutexes);
        mutexes = next;
    }
    while (attrs) {
        Attr *next = attrs->next;
        free(attrs);
        attrs = next;
    }
    {   // the lock-free lookup's slabs (no guest thread runs now)
        const size_t n = __atomic_load_n(&slab_count, __ATOMIC_ACQUIRE);
        __atomic_store_n(&slab_count, 0, __ATOMIC_SEQ_CST);
        __atomic_store_n(&slabs_unsorted, 0, __ATOMIC_SEQ_CST);
        for (size_t i = 0; i < n; ++i) { free(slabs[i].entries); slabs[i] = (Slab){0}; }
    }
    table_clear(&attr_table);
    table_clear(&mutex_table);
    table_clear(&cond_table);
    token_next = token_end = NULL;
    active = NULL;
    sync->initialized = 0;
    pthread_mutex_unlock(&registry_lock);
}

static int32_t attr_init(void **out)
{
    if (!active || !out) return ps4_error(EINVAL);
    pthread_mutex_lock(&registry_lock);
    Attr *attr = calloc(1, sizeof(*attr));
    void *token = new_token();
    if (!attr || !token) {
        free(attr);
        pthread_mutex_unlock(&registry_lock);
        return ps4_error(ENOMEM);
    }
    attr->token = token;
    attr->type = 1;
    if (table_put(&attr_table, token, attr)) {
        free(attr);
        pthread_mutex_unlock(&registry_lock);
        return ps4_error(ENOMEM);
    }
    attr->next = attrs;
    attrs = attr;
    *out = token;
    guest_write(out, sizeof(*out));
    pthread_mutex_unlock(&registry_lock);
    return 0;
}

static int32_t attr_type(void **slot, int type)
{
    if (!active || !slot || type < 1 || type > 4) return ps4_error(EINVAL);
    pthread_mutex_lock(&registry_lock);
    Attr *attr = find_attr(*slot);
    if (attr) attr->type = type;
    pthread_mutex_unlock(&registry_lock);
    return ps4_error(attr ? 0 : EINVAL);
}

static int32_t attr_protocol(void **slot, int protocol)
{
    if (!active || !slot || protocol < 0 || protocol > 2)
        return ps4_error(EINVAL);
    pthread_mutex_lock(&registry_lock);
    Attr *attr = find_attr(*slot);
    if (attr) attr->protocol = protocol;
    pthread_mutex_unlock(&registry_lock);
    // Upstream records the value; Horizon offers no equivalent PS4 policy.
    return ps4_error(attr ? 0 : EINVAL);
}

static int32_t attr_destroy(void **slot)
{
    if (!active || !slot) return ps4_error(EINVAL);
    pthread_mutex_lock(&registry_lock);
    Attr **link = &attrs;
    while (*link && (*link)->token != *slot) link = &(*link)->next;
    if (!*link) { pthread_mutex_unlock(&registry_lock); return ps4_error(EINVAL); }
    Attr *attr = *link;
    table_del(&attr_table, attr->token);
    *link = attr->next;
    *slot = NULL;
    guest_write(slot, sizeof(*slot));
    pthread_mutex_unlock(&registry_lock);
    free(attr);
    return 0;
}

static int make_mutex(void **out, int type)
{
    if (!active || !out || type < 1 || type > 4) return EINVAL;
    Mutex *mutex = calloc(1, sizeof(*mutex));
    void *token = new_token();
    if (!mutex || !token) { free(mutex); return ENOMEM; }
    pthread_mutexattr_t attr;
    int error = pthread_mutexattr_init(&attr);
    if (!error) {
        const int native_type = type == 2 ? PTHREAD_MUTEX_RECURSIVE :
                                type == 3 ? PTHREAD_MUTEX_NORMAL :
                                            PTHREAD_MUTEX_ERRORCHECK;
        error = pthread_mutexattr_settype(&attr, native_type);
        if (!error) error = pthread_mutex_init(&mutex->native, &attr);
        pthread_mutexattr_destroy(&attr);
    }
    if (error) { free(mutex); return error; }
    mutex->type = type == 2 ? BB_MUTEX_RECURSIVE : type == 3 ? BB_MUTEX_NORMAL : BB_MUTEX_ERRORCHECK;
    mutex->token = token;
    if (table_put(&mutex_table, token, mutex)) {
        pthread_mutex_destroy(&mutex->native);
        free(mutex);
        return ENOMEM;
    }
    mutex->next = mutexes;
    mutexes = mutex;
    slot_set(token, mutex, KIND_MUTEX);
    *out = token;
    guest_write(out, sizeof(*out));
    return 0;
}

static int32_t mutex_init(void **out, void **attr_slot, const char *name)
{
    (void)name;
    if (!active || !out) return ps4_error(EINVAL);
    pthread_mutex_lock(&registry_lock);
    Attr *attr = attr_slot ? find_attr(*attr_slot) : NULL;
    const int type = attr_slot ? (attr ? attr->type : -1) : 1;
    const int error = make_mutex(out, type);
    pthread_mutex_unlock(&registry_lock);
    return ps4_error(error);
}

// The lock-free path: NULL when the token is not a live mutex's (the caller takes the lock).
// Counted in flight before the second look at the entry; destroy clears the entry before it
// checks the count (both sequentially consistent), so one of the two sees the other.
static Mutex *fast_mutex(uintptr_t token)
{
    if (token < 2) return NULL;
    uintptr_t *entry = slot_entry(token);
    if (!entry) return NULL;
    const uintptr_t seen = __atomic_load_n(entry, __ATOMIC_ACQUIRE);
    if ((seen & 3) != KIND_MUTEX) return NULL;
    Mutex *mutex = (Mutex *)(seen & ~(uintptr_t)3);
    __atomic_add_fetch(&mutex->inflight, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(entry, __ATOMIC_SEQ_CST) != seen || mutex->token != (void *)token) {
        __atomic_sub_fetch(&mutex->inflight, 1, __ATOMIC_SEQ_CST);
        return NULL;
    }
    return mutex;
}

// Lock, trylock and unlock use this one: no in-flight count (its atomics would share the lock
// word's cache line with every other thread locking the mutex). The object stays readable after a
// destroy: it waits in the quarantine ring (4096 destroys) before it is freed, and its token check
// fails once the entry is cleared. Destroy tells a held mutex by trying it (mutex_destroy);
// condition waits, which let the mutex go while they wait, still count themselves in (get_mutex).
static Mutex *plain_mutex(uintptr_t token)
{
    if (token < 2) return NULL;
    uintptr_t *entry = slot_entry(token);
    if (!entry) return NULL;
    const uintptr_t seen = __atomic_load_n(entry, __ATOMIC_ACQUIRE);
    if ((seen & 3) != KIND_MUTEX) return NULL;
    Mutex *mutex = (Mutex *)(seen & ~(uintptr_t)3);
    return mutex->token == (void *)token ? mutex : NULL;
}

// The slow path of plain_mutex (a static initializer to create, or a token the slabs do not
// know), counted in flight as get_mutex does; *counted says whether finish_mutex is due.
static int get_plain_mutex(void **slot, int create, Mutex **out, int *counted)
{
    *counted = 0;
    if (!active || !slot) return EINVAL;
    if ((*out = plain_mutex((uintptr_t)*slot))) return 0;
    pthread_mutex_lock(&registry_lock);
    uintptr_t token = (uintptr_t)*slot;
    if (token == 2) { pthread_mutex_unlock(&registry_lock); return EINVAL; }
    if (token < 2 && create) {
        const int error = make_mutex(slot, 1);
        if (error) { pthread_mutex_unlock(&registry_lock); return error; }
        token = (uintptr_t)*slot;
    }
    Mutex *mutex = find_mutex((void *)token);
    if (!mutex) { pthread_mutex_unlock(&registry_lock); return EINVAL; }
    __atomic_add_fetch(&mutex->inflight, 1, __ATOMIC_ACQ_REL);
    *counted = 1;
    *out = mutex;
    pthread_mutex_unlock(&registry_lock);
    return 0;
}

static int get_mutex(void **slot, int create, Mutex **out)
{
    if (!active || !slot) return EINVAL;
    if ((*out = fast_mutex((uintptr_t)*slot))) return 0;
    pthread_mutex_lock(&registry_lock);
    uintptr_t token = (uintptr_t)*slot;
    if (token == 2) { pthread_mutex_unlock(&registry_lock); return EINVAL; }
    if (token < 2 && create) {
        const int error = make_mutex(slot, 1);
        if (error) { pthread_mutex_unlock(&registry_lock); return error; }
        token = (uintptr_t)*slot;
    }
    Mutex *mutex = find_mutex((void *)token);
    if (!mutex) { pthread_mutex_unlock(&registry_lock); return EINVAL; }
    __atomic_add_fetch(&mutex->inflight, 1, __ATOMIC_ACQ_REL);
    *out = mutex;
    pthread_mutex_unlock(&registry_lock);
    return 0;
}

// No global lock: the decrement only lets a later destroy go ahead (a destroy racing it
// sees the count still raised and returns EBUSY).
static void finish_mutex(Mutex *mutex)
{
    __atomic_sub_fetch(&mutex->inflight, 1, __ATOMIC_ACQ_REL);
}

static int timed_mutex_lock(pthread_mutex_t *mutex, const struct timespec *deadline);
static int lock_mutex(Mutex *m) { return fast_locks ? bb_fmutex_lock(&m->fast, m->type, 0, NULL) : pthread_mutex_lock(&m->native); }
static int try_mutex(Mutex *m) { return fast_locks ? bb_fmutex_lock(&m->fast, m->type, 1, NULL) : pthread_mutex_trylock(&m->native); }
static int unlock_mutex(Mutex *m) { return fast_locks ? bb_fmutex_unlock(&m->fast, m->type) : pthread_mutex_unlock(&m->native); }
static int lock_mutex_until(Mutex *m, const struct timespec *end)
{
    return fast_locks ? bb_fmutex_lock(&m->fast, m->type, 0, end) : timed_mutex_lock(&m->native, end);
}

// Lets go of the mutex `token` for a game thread ended while holding it (bb_leave.h
// bb_leave_lock_held), as mutex_unlock does.
static void leave_release_mutex(void *token)
{
    Mutex *mutex = active ? fast_mutex((uintptr_t)token) : NULL;
    if (!mutex) {
        pthread_mutex_lock(&registry_lock);
        mutex = active ? find_mutex(token) : NULL;
        if (mutex) __atomic_add_fetch(&mutex->inflight, 1, __ATOMIC_ACQ_REL);
        pthread_mutex_unlock(&registry_lock);
    }
    if (!mutex) return;
    unlock_mutex(mutex);
    finish_mutex(mutex);
}

static int32_t mutex_lock(void **slot)
{
    // Leaving, and no lock to finish with: the thread ends at the boundary instead.
    if (__builtin_expect(bb_leaving(), 0) && bb_leave_skip_wait(0)) return 0;
    Mutex *mutex;
    int counted;
    int error = get_plain_mutex(slot, 1, &mutex, &counted);
    if (error) return ps4_error(error);
    // No spin first: a spinning thread is not preempted by others of its priority, so the
    // holder could wait for its core.
    error = lock_mutex(mutex);
    if (!error) bb_leave_lock_held(leave_release_mutex, mutex->token);
    if (counted) finish_mutex(mutex);
    return ps4_error(error);
}

static int32_t mutex_trylock(void **slot)
{
    Mutex *mutex;
    int counted;
    int error = get_plain_mutex(slot, 1, &mutex, &counted);
    if (error) return ps4_error(error);
    error = try_mutex(mutex);
    if (!error) bb_leave_lock_held(leave_release_mutex, mutex->token);
    if (counted) finish_mutex(mutex);
    return ps4_error(error);
}

static int32_t mutex_unlock(void **slot)
{
    if (!slot) return ps4_error(EINVAL);
    Mutex *fast = active ? plain_mutex((uintptr_t)*slot) : NULL; // uncounted
    if (fast) {
        const int error = unlock_mutex(fast);
        if (!error) bb_leave_lock_let_go(fast->token);
        return ps4_error(error);
    }
    pthread_mutex_lock(&registry_lock);
    const uintptr_t token = (uintptr_t)*slot;
    if (token < 2) {
        pthread_mutex_unlock(&registry_lock);
        return ps4_error(EPERM);
    }
    Mutex *mutex = find_mutex((void *)token);
    if (!mutex) {
        pthread_mutex_unlock(&registry_lock);
        return ps4_error(EINVAL);
    }
    __atomic_add_fetch(&mutex->inflight, 1, __ATOMIC_ACQ_REL);
    pthread_mutex_unlock(&registry_lock);
    const int error = unlock_mutex(mutex);
    if (!error) bb_leave_lock_let_go(mutex->token);
    finish_mutex(mutex);
    return ps4_error(error);
}

static int32_t mutex_destroy(void **slot)
{
    if (!active || !slot) return ps4_error(EINVAL);
    pthread_mutex_lock(&registry_lock);
    if (*slot == DESTROYED) {
        pthread_mutex_unlock(&registry_lock);
        return ps4_error(EINVAL);
    }
    if ((uintptr_t)*slot < 2) {
        pthread_mutex_unlock(&registry_lock);
        return 0;
    }
    Mutex **link = &mutexes;
    while (*link && (*link)->token != *slot) link = &(*link)->next;
    if (!*link) { pthread_mutex_unlock(&registry_lock); return ps4_error(EINVAL); }
    Mutex *mutex = *link;
    // The entry first, then the count (fast_mutex counts first, then looks again).
    slot_set(mutex->token, NULL, 0);
    // Lock and unlock do not count themselves in (plain_mutex): a held mutex is told by
    // trying it; condition waits (which let it go while they wait) still count.
    int error = __atomic_load_n(&mutex->inflight, __ATOMIC_SEQ_CST) ? EBUSY : 0;
    if (!error) {
        error = try_mutex(mutex);
        if (!error) {
            unlock_mutex(mutex);
            error = pthread_mutex_destroy(&mutex->native);
        } else if (error != EBUSY) {
            error = EBUSY; // held by this thread (an error-checking or recursive mutex): busy
        }
    }
    if (!error) {
        table_del(&mutex_table, mutex->token);
        *link = mutex->next;
        *slot = DESTROYED;
        guest_write(slot, sizeof(*slot));
        quarantine_free(mutex);
    } else {
        slot_set(mutex->token, mutex, KIND_MUTEX);
    }
    pthread_mutex_unlock(&registry_lock);
    return ps4_error(error);
}

static int deadline_after(struct timespec *end, uint32_t usec)
{
    if (clock_gettime(CLOCK_REALTIME, end)) return EINVAL;
    const uint64_t ns = (uint64_t)end->tv_nsec +
                        (uint64_t)(usec % 1000000) * 1000;
    end->tv_sec += (time_t)(usec / 1000000 + ns / 1000000000);
    end->tv_nsec = (long)(ns % 1000000000);
    return 0;
}

// libounce's pthread headers do not expose pthread_mutex_timedlock. This
// follows upstream platform.c's macOS fallback: try, then sleep in bounded
// increments until the CLOCK_REALTIME deadline.
static int timed_mutex_lock(pthread_mutex_t *mutex,
                            const struct timespec *deadline)
{
    for (long pause = 50000;;) {
        const int error = pthread_mutex_trylock(mutex);
        if (error != EBUSY) return error;
        struct timespec now;
        if (clock_gettime(CLOCK_REALTIME, &now)) return EINVAL;
        if (now.tv_sec > deadline->tv_sec ||
            (now.tv_sec == deadline->tv_sec &&
             now.tv_nsec >= deadline->tv_nsec))
            return ETIMEDOUT;
        const struct timespec sleep_time = {0, pause};
        nanosleep(&sleep_time, NULL);
        if (pause < 1000000) pause *= 2;
    }
}

static int32_t mutex_timedlock(void **slot, uint32_t usec)
{
    if (__builtin_expect(bb_leaving(), 0) && bb_leave_skip_wait(0)) return 0;
    Mutex *mutex;
    int error = get_mutex(slot, 1, &mutex);
    if (error) return ps4_error(error);
    struct timespec end;
    error = deadline_after(&end, usec);
    if (!error) error = lock_mutex_until(mutex, &end);
    if (!error) bb_leave_lock_held(leave_release_mutex, mutex->token);
    finish_mutex(mutex);
    return ps4_error(error);
}

static int make_cond(void **out)
{
    if (!active || !out) return EINVAL;
    Cond *cond = calloc(1, sizeof(*cond));
    void *token = new_token();
    if (!cond || !token) { free(cond); return ENOMEM; }
    const int error = pthread_cond_init(&cond->native, NULL);
    if (error) { free(cond); return error; }
    cond->token = token;
    if (table_put(&cond_table, token, cond)) {
        pthread_cond_destroy(&cond->native);
        free(cond);
        return ENOMEM;
    }
    cond->next = conds;
    conds = cond;
    slot_set(token, cond, KIND_COND);
    *out = token;
    guest_write(out, sizeof(*out));
    return 0;
}

static int32_t cond_init(void **out, void **attr, const char *name)
{
    (void)attr;
    (void)name;
    if (!active || !out) return ps4_error(EINVAL);
    pthread_mutex_lock(&registry_lock);
    const int error = make_cond(out);
    pthread_mutex_unlock(&registry_lock);
    return ps4_error(error);
}

// Conditions found without registry_lock, as fast_mutex finds mutexes.
static Cond *fast_cond(uintptr_t token)
{
    if (token < 2) return NULL;
    uintptr_t *entry = slot_entry(token);
    if (!entry) return NULL;
    const uintptr_t seen = __atomic_load_n(entry, __ATOMIC_ACQUIRE);
    if ((seen & 3) != KIND_COND) return NULL;
    Cond *cond = (Cond *)(seen & ~(uintptr_t)3);
    __atomic_add_fetch(&cond->inflight, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(entry, __ATOMIC_SEQ_CST) != seen || cond->token != (void *)token) {
        __atomic_sub_fetch(&cond->inflight, 1, __ATOMIC_SEQ_CST);
        return NULL;
    }
    return cond;
}

static int get_cond(void **slot, Cond **out)
{
    if (!active || !slot) return EINVAL;
    if ((*out = fast_cond((uintptr_t)*slot))) return 0;
    pthread_mutex_lock(&registry_lock);
    uintptr_t token = (uintptr_t)*slot;
    if (token == 2) { pthread_mutex_unlock(&registry_lock); return EINVAL; }
    if (token < 2) {
        const int error = make_cond(slot);
        if (error) { pthread_mutex_unlock(&registry_lock); return error; }
        token = (uintptr_t)*slot;
    }
    Cond *cond = find_cond((void *)token);
    if (!cond) { pthread_mutex_unlock(&registry_lock); return EINVAL; }
    __atomic_add_fetch(&cond->inflight, 1, __ATOMIC_ACQ_REL);
    *out = cond;
    pthread_mutex_unlock(&registry_lock);
    return 0;
}

static void finish_cond(Cond *cond)
{
    __atomic_sub_fetch(&cond->inflight, 1, __ATOMIC_ACQ_REL);
}

static int32_t cond_destroy(void **slot)
{
    if (!active || !slot) return ps4_error(EINVAL);
    pthread_mutex_lock(&registry_lock);
    if (*slot == DESTROYED) {
        pthread_mutex_unlock(&registry_lock);
        return ps4_error(EINVAL);
    }
    if ((uintptr_t)*slot < 2) {
        *slot = DESTROYED;
        guest_write(slot, sizeof(*slot));
        pthread_mutex_unlock(&registry_lock);
        return 0;
    }
    Cond **link = &conds;
    while (*link && (*link)->token != *slot) link = &(*link)->next;
    if (!*link) { pthread_mutex_unlock(&registry_lock); return ps4_error(EINVAL); }
    Cond *cond = *link;
    slot_set(cond->token, NULL, 0); // the entry first, then the count (fast_cond)
    int error = __atomic_load_n(&cond->inflight, __ATOMIC_SEQ_CST) ? EBUSY
                                                                   : pthread_cond_destroy(&cond->native);
    if (!error) {
        table_del(&cond_table, cond->token);
        *link = cond->next;
        *slot = DESTROYED;
        guest_write(slot, sizeof(*slot));
        quarantine_free(cond);
    } else {
        slot_set(cond->token, cond, KIND_COND);
    }
    pthread_mutex_unlock(&registry_lock);
    return ps4_error(error);
}

extern bool sm_mem_hooks_check_tex_cond_wait(const void *cond_slot) __attribute__((weak));

static int32_t cond_wait_until(void **cond_slot, void **mutex_slot,
                               const struct timespec *end)
{
    if (!end && sm_mem_hooks_check_tex_cond_wait &&
        sm_mem_hooks_check_tex_cond_wait(cond_slot))
        return 0;
    // Leaving, and the condition's mutex is the only lock held: let it go; the thread ends
    // at the boundary instead of waiting.
    if (__builtin_expect(bb_leaving(), 0) && bb_leave_skip_wait(1)) {
        Mutex *held;
        if (!get_mutex(mutex_slot, 0, &held)) {
            if (!unlock_mutex(held)) bb_leave_lock_let_go(held->token);
            finish_mutex(held);
        }
        return 0;
    }
    Cond *cond;
    int error = get_cond(cond_slot, &cond);
    if (error) return ps4_error(error);
    Mutex *mutex;
    error = get_mutex(mutex_slot, 0, &mutex);
    if (error) {
        finish_cond(cond);
        return ps4_error(error);
    }
    if (fast_locks) error = bb_fcond_wait(&cond->fast, &mutex->fast, mutex->type, end);
    else error = end ? pthread_cond_timedwait(&cond->native, &mutex->native, end) :
                       pthread_cond_wait(&cond->native, &mutex->native);
    finish_mutex(mutex);
    finish_cond(cond);
    return ps4_error(error);
}

static int32_t cond_wait(void **cond_slot, void **mutex_slot)
{
    return cond_wait_until(cond_slot, mutex_slot, NULL);
}

static int32_t cond_timedwait(void **cond_slot, void **mutex_slot,
                              uint32_t usec)
{
    struct timespec end;
    const int error = deadline_after(&end, usec);
    return error ? ps4_error(error) :
                   cond_wait_until(cond_slot, mutex_slot, &end);
}

static int32_t cond_abs_timedwait(void **cond_slot, void **mutex_slot,
                                  const GuestTimespec *absolute)
{
    if (!absolute || absolute->nanoseconds < 0 ||
        absolute->nanoseconds >= 1000000000)
        return ps4_error(EINVAL);
    const struct timespec end = {
        .tv_sec = (time_t)absolute->seconds,
        .tv_nsec = (long)absolute->nanoseconds,
    };
    return cond_wait_until(cond_slot, mutex_slot, &end);
}

static int32_t cond_signal(void **slot)
{
    Cond *cond;
    const int error = get_cond(slot, &cond);
    if (error) return ps4_error(error);
    const int result = fast_locks ? (bb_fcond_wake(&cond->fast, 1), 0) : pthread_cond_signal(&cond->native);
    finish_cond(cond);
    return ps4_error(result);
}

static int32_t cond_broadcast(void **slot)
{
    Cond *cond;
    const int error = get_cond(slot, &cond);
    if (error) return ps4_error(error);
    const int result = fast_locks ? (bb_fcond_wake(&cond->fast, BB_FUTEX_ALL), 0) : pthread_cond_broadcast(&cond->native);
    finish_cond(cond);
    return ps4_error(result);
}

// POSIX wrappers return positive guest errno; scePthread uses PS4 error codes.
static int32_t posix_attr_init(void **out) { return posix_result(attr_init(out)); }
static int32_t posix_attr_type(void **slot, int type)
{ return posix_result(attr_type(slot, type)); }
static int32_t posix_attr_destroy(void **slot)
{ return posix_result(attr_destroy(slot)); }
static int32_t posix_mutex_init(void **out, void **attr)
{ return posix_result(mutex_init(out, attr, NULL)); }
static int32_t posix_mutex_destroy(void **slot)
{ return posix_result(mutex_destroy(slot)); }
static int32_t posix_mutex_lock(void **slot)
{ return posix_result(mutex_lock(slot)); }
static int32_t posix_mutex_trylock(void **slot)
{ return posix_result(mutex_trylock(slot)); }
static int32_t posix_mutex_unlock(void **slot)
{ return posix_result(mutex_unlock(slot)); }
static int32_t posix_cond_init(void **out, void **attr)
{ return posix_result(cond_init(out, attr, NULL)); }
static int32_t posix_cond_destroy(void **slot)
{ return posix_result(cond_destroy(slot)); }
static int32_t posix_cond_wait(void **cond, void **mutex)
{ return posix_result(cond_wait(cond, mutex)); }
static int32_t posix_cond_timedwait(void **cond, void **mutex,
                                    const GuestTimespec *time)
{ return posix_result(cond_abs_timedwait(cond, mutex, time)); }
static int32_t posix_cond_signal(void **slot)
{ return posix_result(cond_signal(slot)); }
static int32_t posix_cond_broadcast(void **slot)
{ return posix_result(cond_broadcast(slot)); }

uintptr_t bb_switch_sync_resolve(const char *nid, int is_data, void *context)
{
    if (is_data || !active || context != active || !nid) return 0;
#define NID(name, fn) if (bb_nid_eq(nid, name)) return (uintptr_t)(fn)
    NID("dQHWEsJtoE4#I#J", posix_attr_init);
    NID("mDmgMOGVUqg#I#J", posix_attr_type);
    NID("HF7lK46xzjY#I#J", posix_attr_destroy);
    NID("ttHNfU+qDBU#I#J", posix_mutex_init);
    NID("ltCfaGr2JGE#I#J", posix_mutex_destroy);
    NID("7H0iTOciTLo#I#J", posix_mutex_lock);
    NID("K-jXhbt2gn4#I#J", posix_mutex_trylock);
    NID("2Z+PpY6CaJg#I#J", posix_mutex_unlock);
    NID("0TyVk4MSLt0#I#J", posix_cond_init);
    NID("RXXqi4CtF8w#I#J", posix_cond_destroy);
    NID("Op8TBGY5KHg#I#J", posix_cond_wait);
    NID("27bAgiJmOh0#I#J", posix_cond_timedwait);
    NID("2MOy+rUfuhQ#I#J", posix_cond_signal);
    NID("mkx2fVhNMsg#I#J", posix_cond_broadcast);
    NID("F8bUHwAG284#p#J", attr_init);
    NID("iMp8QpE+XO4#p#J", attr_type);
    NID("smWEktiyyG0#p#J", attr_destroy);
    NID("1FGvU0i9saQ#p#J", attr_protocol);
    NID("cmo1RIYva9o#p#J", mutex_init);
    NID("9UK1vLZQft4#p#J", mutex_lock);
    NID("upoVrzMHFeE#p#J", mutex_trylock);
    NID("tn3VlD0hG60#p#J", mutex_unlock);
    NID("2Of0f+3mhhE#p#J", mutex_destroy);
    NID("IafI2PxcPnQ#p#J", mutex_timedlock);
    NID("2Tb92quprl0#p#J", cond_init);
    NID("g+PZd2hiacg#p#J", cond_destroy);
    NID("WKAXJ4XBPQ4#p#J", cond_wait);
    NID("BmMjYxmew1w#p#J", cond_timedwait);
    NID("kDh-NfxgMtE#p#J", cond_signal);
    NID("JGgj7Uvrl+A#p#J", cond_broadcast);
#undef NID
    return 0;
}
