// SPDX-License-Identifier: GPL-2.0-or-later
// Who holds the host heap, and the big-allocation region. Every allocation of 1 MiB or more
// through malloc/calloc/realloc/memalign/aligned_alloc/posix_memalign and C++ operator new is
// recorded with its caller (the link wraps them: -Wl,--wrap=...); bb_switch_big_alloc_report()
// lists the callers holding the most, and allocations of 16 MiB or more are logged as they happen. Symbolize the addresses against build/runner/bloodborne-ounce.elf.
#include <switch.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <malloc.h>
#include <stdlib.h>
#include <string.h>

#include "bb_bigregion.h"

void *__real_malloc(size_t n);
void __real_free(void *p);
void *__real_calloc(size_t n, size_t m);
void *__real_realloc(void *p, size_t n);
void *__real_memalign(size_t align, size_t n);
void *__real_aligned_alloc(size_t align, size_t n);
int __real_posix_memalign(void **out, size_t align, size_t n);
void *__real__Znwm(size_t n);
void *__real__Znam(size_t n);

enum { BIG_MIN = 1u << 20, BIG_LOG = 16u << 20, BIG_SLOTS = 8192 };
#define BIG_TOMB ((uintptr_t)1)
typedef struct { _Atomic(uintptr_t) ptr; size_t size; uintptr_t caller; } BigSlot;
static BigSlot big[BIG_SLOTS];
static _Atomic size_t big_live, big_count;
static Mutex big_lock;
static _Thread_local int big_busy;

static size_t big_hash(uintptr_t p) { return (size_t)(((p >> 12) * UINT64_C(0x9E3779B97F4A7C15)) >> 51); }

static void big_add(void *p, size_t n, uintptr_t caller)
{
    if (!p || n < BIG_MIN) return;
    mutexLock(&big_lock);
    size_t i = big_hash((uintptr_t)p);
    for (unsigned k = 0; k < BIG_SLOTS; ++k, i = (i + 1) & (BIG_SLOTS - 1)) {
        const uintptr_t q = atomic_load_explicit(&big[i].ptr, memory_order_relaxed);
        if (q == 0 || q == BIG_TOMB) {
            big[i].size = n;
            big[i].caller = caller;
            atomic_store_explicit(&big[i].ptr, (uintptr_t)p, memory_order_release);
            atomic_fetch_add(&big_live, n);
            atomic_fetch_add(&big_count, 1);
            break;
        }
    }
    const size_t live = atomic_load(&big_live);
    mutexUnlock(&big_lock);
    if (n >= BIG_LOG && !big_busy) {
        big_busy = 1;
        fprintf(stderr, "BIGALLOC %zu MiB from %p (live allocations of 1 MiB or more: %zu MiB)\n",
                n >> 20, (void *)caller, live >> 20);
        big_busy = 0;
    }
}

// The tracked slot for p, or NULL; lock-free lookup so every free stays cheap.
static BigSlot *big_find(const void *p)
{
    if (!p || !atomic_load_explicit(&big_count, memory_order_relaxed)) return NULL;
    size_t i = big_hash((uintptr_t)p);
    for (unsigned k = 0; k < BIG_SLOTS; ++k, i = (i + 1) & (BIG_SLOTS - 1)) {
        const uintptr_t q = atomic_load_explicit(&big[i].ptr, memory_order_acquire);
        if (q == (uintptr_t)p) return &big[i];
        if (!q) return NULL;
    }
    return NULL;
}

static void big_del(const void *p)
{
    BigSlot *slot = big_find(p);
    if (!slot) return;
    mutexLock(&big_lock);
    if (atomic_load(&slot->ptr) == (uintptr_t)p) {
        atomic_fetch_sub(&big_live, slot->size);
        atomic_fetch_sub(&big_count, 1);
        atomic_store(&slot->ptr, BIG_TOMB);
    }
    mutexUnlock(&big_lock);
}

#define CALLER ((uintptr_t)__builtin_return_address(0))

// The big-allocation region (bb_bigregion.h), taken from the heap before main while it is
// still in one piece. Allocations of 1 MiB or more go there first and to the heap if it is full;
// smaller ones go to the heap first and there only if the heap has no room.
enum { REGION_MIN = 1u << 20 };
static BbRegion region;
static Mutex region_lock;
static size_t region_fallbacks, region_overflows;
static size_t region_refused_small; // v29: <16 MiB kept out to leave 64 MiB in segment-sized runs

__attribute__((constructor(101))) static void region_reserve(void)
{
    // Always leave at least 640 MiB in the regular newlib heap for <1 MiB allocations
    // (Mesa NVK/Rust nak shader compiler, SPIR-V, shadPS4 caches, C++ STL, HLE tables).
    enum { REGION_MIN_HEAP_LEAVE_MIB = 640 };
    // v25: 1920 MiB first choice (v20-v24 took 1792): the 128 MiB freed from guest flexible
    // (192 -> 64 MiB) all go to the region; 2048 and up stay out so the regular heap keeps its size.
    // v33: 2048 MiB first choice (still leaves ~735 MiB > 640 MiB for regular heap) to give
    // NVK 8 extra 16 MiB segments and stop big allocations spilling into/fragmenting regular heap.
    // v35: 1920 MiB first choice (leaves ~863 MiB for regular heap so Mesa NVK/Rust NAK
    // shader compilation never starves small allocations; v33/v34's 2048 MiB starved it at 735 MiB).
    // v36: 2048 MiB first choice (leaves ~735 MiB > 640 MiB for regular heap) to absorb
    // Manhattan's 2069-2133 MiB live big allocations without spilling 131 large blocks into
    // regular heap; v35's region_small_last_resort() now protects Rust/NAK <1 MiB allocs.
    static const unsigned sizes_mib[] = {2048, 1920, 1792, 1536, 1024};
    const size_t free_mib = (size_t)(heapGetFreeSize() >> 20);
    for (unsigned k = 0; k < sizeof(sizes_mib) / sizeof(sizes_mib[0]); ++k) {
        if (free_mib <= (size_t)sizes_mib[k] + REGION_MIN_HEAP_LEAVE_MIB) continue;
        const size_t bytes = (size_t)sizes_mib[k] << 20;
        void *base = __real_memalign((size_t)1 << BB_REGION_UNIT_SHIFT, bytes);
        if (!base) continue;
        bb_region_init(&region, base, bytes);
        fprintf(stderr, "Big-allocation region: %u MiB at %p, %llu MiB of the heap left for the rest\n",
                sizes_mib[k], base, (unsigned long long)(heapGetFreeSize() >> 20));
        return;
    }
    fprintf(stderr, "Big-allocation region: none (no room)\n");
}

static void *region_take_ex(size_t n, size_t align, int bypass_reserve)
{
    if (!region.base) return NULL;
    mutexLock(&region_lock);
    void *p = bb_region_alloc_v30(&region, n, align, &region_refused_small, bypass_reserve);
    mutexUnlock(&region_lock);
    return p;
}

static void *region_take(size_t n, size_t align) { return region_take_ex(n, align, 0); }

// Every allocation of 1 MiB or more leaves with the CPU's data cache cleaned and invalidated over
// it. The GPU driver takes its memory here too (16 MiB blocks: native_owner_take_room) and makes
// it uncached for the GPU; dirty lines left from the memory's last use could be written back over
// what the GPU then writes. ~1 ms per 16 MiB.
static _Atomic unsigned long long cleaned_bytes, cleaned_count;
static void big_clean(void *p, size_t n)
{
    if (!p || n < BIG_MIN) return;
    armDCacheFlush(p, n);
    atomic_fetch_add_explicit(&cleaned_bytes, n, memory_order_relaxed);
    if (atomic_fetch_add_explicit(&cleaned_count, 1, memory_order_relaxed) == 0)
        fprintf(stderr, "Big allocations: the CPU data cache is cleaned and invalidated over each\n");
}

// v30: the regular heap refused an allocation of 1 MiB or more: try the region again, this time
// allowed to use the 64 MiB kept for the driver's 16 MiB segments.
static size_t region_reserve_bypassed;
static void *region_last_resort(size_t n, size_t align)
{
    if (n < REGION_MIN) return NULL;
    void *p = region_take_ex(n, align, 1);
    if (p) {
        const size_t k = __atomic_add_fetch(&region_reserve_bypassed, 1, __ATOMIC_RELAXED);
        if (k <= 8)
            fprintf(stderr, "v30: big-alloc last resort: %zu KiB from %lx after the heap refused it"
                            " (reserve bypassed, %zu so far)\n", n >> 10, CALLER, k);
        big_clean(p, n);
    }
    return p;
}

// v35: small (<1 MiB) allocation last resort when the regular heap is full AND the region's
// short runs are exhausted. Never refuse a 64-byte Rust/NAK allocation while long-run room exists
// in the region (refusing it triggers an immediate Rust abort()).
static size_t region_small_reserve_bypassed;
static void *region_small_last_resort(size_t n, size_t align)
{
    void *p = region_take_ex(n, align, 1);
    if (p) {
        const size_t k = __atomic_add_fetch(&region_small_reserve_bypassed, 1, __ATOMIC_RELAXED);
        if (k <= 8)
            fprintf(stderr, "v35: big-alloc small last resort: %zu B from %lx after heap+short-runs refused it"
                            " (reserve bypassed, %zu so far)\n", n, CALLER, k);
    }
    return p;
}

static int region_owns(const void *p) { return p && bb_region_owns(&region, p); }

static size_t region_usable(const void *p)
{
    mutexLock(&region_lock);
    const size_t n = bb_region_size(&region, p);
    mutexUnlock(&region_lock);
    return n;
}

static void region_give(void *p)
{
    mutexLock(&region_lock);
    const int ok = bb_region_free(&region, p);
    mutexUnlock(&region_lock);
    if (!ok) fprintf(stderr, "Big-allocation region: free of %p, not an allocation\n", p);
}

// Big ones to the region first; anything the heap refused, to the region as a last resort.
static void *alloc_any(size_t n, size_t align)
{
    void *p = NULL;
    if (n >= REGION_MIN) {
        p = region_take(n, align);
        if (p) {
            big_clean(p, n);
            return p;
        }
        ++region_overflows;
    }
    p = align > 16 ? __real_memalign(align, n) : __real_malloc(n);
    if (!p && n >= REGION_MIN) p = region_last_resort(n, align);
    if (!p && n < REGION_MIN) {
        p = region_take(n, align);
        if (!p) p = region_small_last_resort(n, align);
        if (p) ++region_fallbacks;
    }
    big_clean(p, n);
    return p;
}

// Free bytes of the host heap and the region, for the texture cache's collector (it evicts by
// this); cheap enough for every submission. The heap's (libounce, cost unknown) is re-read at most
// every 250 ms, as is the region's free space in runs too short for a 16 MiB driver block, which
// is left out.
static _Atomic uint64_t heap_free_cached, heap_free_tick, region_short_cached;
unsigned long long bb_host_heap_free(void)
{
    const uint64_t now = armGetSystemTick();
    if (now - atomic_load_explicit(&heap_free_tick, memory_order_relaxed) >
        armGetSystemTickFreq() / 4) {
        atomic_store_explicit(&heap_free_tick, now, memory_order_relaxed);
        atomic_store_explicit(&heap_free_cached, heapGetFreeSize(), memory_order_relaxed);
        if (region.units) {
            mutexLock(&region_lock);
            const size_t short_free =
                bb_region_free_in_short_runs(&region, (16u << 20) >> BB_REGION_UNIT_SHIFT);
            mutexUnlock(&region_lock);
            atomic_store_explicit(&region_short_cached, short_free, memory_order_relaxed);
        }
    }
    const size_t region_free = (region.units - region.used) << BB_REGION_UNIT_SHIFT;
    const size_t short_free = atomic_load_explicit(&region_short_cached, memory_order_relaxed);
    return atomic_load_explicit(&heap_free_cached, memory_order_relaxed) +
           (region_free > short_free ? region_free - short_free : 0);
}


// v20 telemetry.
void bb_host_memory_stats(unsigned long long *, unsigned long long *, unsigned long long *,
                         unsigned long long *);
extern void bb_switch_ps4mem_flex_usage(uint64_t *, uint64_t *, uint64_t *) __attribute__((weak));
extern void bb_guest_low_usage(size_t *, size_t *) __attribute__((weak));

// v35: log first 32 failures unconditionally; after 32, ALWAYS log small (<=4096 B) failures
// immediately (they can trigger Rust abort()) and rate-limit larger failures (powers of 2 or >=5s).
static _Thread_local uintptr_t new_caller;
static _Atomic unsigned fail_count, fail_suppressed;
static _Atomic uint64_t fail_last_large_tick;
static void note_fail(void *p, size_t n, uintptr_t caller)
{
    if (p || !n || big_busy) return;
    const unsigned k = atomic_fetch_add(&fail_count, 1) + 1;
    unsigned suppressed = 0;
    if (k > 32 && n > 4096) {
        const uint64_t now = armGetSystemTick();
        const uint64_t prev = atomic_load_explicit(&fail_last_large_tick, memory_order_relaxed);
        const int is_pow2 = (k & (k - 1)) == 0;
        const int timed = (now - prev) >= (5ull * armGetSystemTickFreq());
        if (!is_pow2 && !timed) {
            atomic_fetch_add_explicit(&fail_suppressed, 1, memory_order_relaxed);
            return;
        }
        atomic_store_explicit(&fail_last_large_tick, now, memory_order_relaxed);
        suppressed = atomic_exchange_explicit(&fail_suppressed, 0, memory_order_relaxed);
    }
    big_busy = 1;
    fprintf(stderr, "Out of host memory (#%u, +%u suppressed): %zu bytes (%zu MiB) failed from %p, host heap %llu MiB "
            "free of %llu, live allocations of 1 MiB or more: %zu MiB\n",
            k, suppressed, n, n >> 20, (void *)(new_caller ? new_caller : caller),
            (unsigned long long)(bb_host_heap_free() >> 20),
            (unsigned long long)(heapGetTotalSize() >> 20), atomic_load(&big_live) >> 20);
    {
        // v20 telemetry at the failure.
        unsigned long long rt = 0, rf = 0, rl = 0, hf = 0;
        uint64_t flex = 0, flex_peak = 0, flex_total = 0;
        size_t low = 0, low_total = 0;
        bb_host_memory_stats(&rt, &rf, &rl, &hf);
        if (bb_switch_ps4mem_flex_usage) bb_switch_ps4mem_flex_usage(&flex, &flex_peak, &flex_total);
        if (bb_guest_low_usage) bb_guest_low_usage(&low, &low_total);
        fprintf(stderr, "Memory v20: guest flexible %llu MiB mapped (peak %llu) of %llu; guest low %zu MiB used of %zu; "
                "big-alloc region %llu MiB total, %llu free, largest free run %llu MiB; "
                "regular heap %llu MiB free (64 KiB units)\n",
                (unsigned long long)(flex >> 20), (unsigned long long)(flex_peak >> 20),
                (unsigned long long)(flex_total >> 20), low >> 20, low_total >> 20,
                rt >> 20, rf >> 20, rl >> 20, hf >> 20);
    }
    big_busy = 0;
}

void *__wrap_malloc(size_t n)
{
    void *p = alloc_any(n, 16);
    note_fail(p, n, CALLER);
    big_add(p, n, CALLER);
    return p;
}
void __wrap_free(void *p)
{
    big_del(p);
    if (region_owns(p)) region_give(p);
    else __real_free(p);
}
void *__wrap_calloc(size_t n, size_t m)
{
    void *p = NULL;
    if (m && n <= SIZE_MAX / m) {
        const size_t total = n * m;
        if (total >= REGION_MIN && (p = region_take(total, 16))) {
            memset(p, 0, total);
        } else {
            p = __real_calloc(n, m);
            if (!p && total >= REGION_MIN && (p = region_last_resort(total, 16))) memset(p, 0, total);
            if (!p && total > 0 && total < REGION_MIN) {
                p = region_take(total, 16);
                if (!p) p = region_small_last_resort(total, 16);
                if (p) {
                    memset(p, 0, total);
                    ++region_fallbacks;
                }
            }
        }
        big_clean(p, total);
    }
    if (m && n <= SIZE_MAX / m) note_fail(p, n * m, CALLER);
    if (m && n <= SIZE_MAX / m) big_add(p, n * m, CALLER);
    return p;
}
void *__wrap_realloc(void *old, size_t n)
{
    big_del(old);
    void *p = NULL;
    if (!old) {
        p = n ? alloc_any(n, 16) : NULL;
    } else if (region_owns(old)) {
        // Grows by moving (the region does not resize in place); shrinks in place.
        const size_t have = region_usable(old);
        if (n && n <= have) {
            p = old;
        } else if (!n) {
            region_give(old);
            p = NULL;
        } else if ((p = alloc_any(n, 16))) {
            memcpy(p, old, have);
            region_give(old);
        }
    } else if (!n) {
        __real_free(old);
        p = NULL;
    } else {
        p = __real_realloc(old, n);
        if (!p) {
            const size_t have = malloc_usable_size(old);
            p = region_take(n, 16);
            if (!p) p = (n >= REGION_MIN) ? region_last_resort(n, 16) : region_small_last_resort(n, 16);
            if (p) {
                memcpy(p, old, have < n ? have : n);
                __real_free(old);
                if (n < REGION_MIN) ++region_fallbacks;
                big_clean(p, n);
            }
        }
    }
    note_fail(p, n, CALLER);
    big_add(p ? p : NULL, n, CALLER);
    return p;
}
void *__wrap_memalign(size_t a, size_t n)
{
    void *p = alloc_any(n, a);
    note_fail(p, n, CALLER);
    big_add(p, n, CALLER);
    return p;
}
void *__wrap_aligned_alloc(size_t a, size_t n)
{
    void *p = alloc_any(n, a);
    note_fail(p, n, CALLER);
    big_add(p, n, CALLER);
    return p;
}
int __wrap_posix_memalign(void **out, size_t a, size_t n)
{
    int e = 0;
    void *q = alloc_any(n, a);
    if (q) *out = q;
    else e = __real_posix_memalign(out, a, n);
    if (e) note_fail(NULL, n, CALLER);
    if (!e && out) big_add(*out, n, CALLER);
    return e;
}
// operator new calls malloc (recorded with operator new as the caller): name the real caller.
static void big_recaller(void *p, size_t n, uintptr_t caller)
{
    if (n < BIG_MIN) return;
    BigSlot *slot = big_find(p);
    if (slot) slot->caller = caller;
}
// new_caller names the caller of new if its malloc fails (new then throws std::bad_alloc).
void *__wrap__Znwm(size_t n)
{
    const uintptr_t outer = new_caller;
    new_caller = CALLER;
    void *p = __real__Znwm(n);
    new_caller = outer;
    big_recaller(p, n, CALLER);
    return p;
}
void *__wrap__Znam(size_t n)
{
    const uintptr_t outer = new_caller;
    new_caller = CALLER;
    void *p = __real__Znam(n);
    new_caller = outer;
    big_recaller(p, n, CALLER);
    return p;
}

// The callers holding the most in live allocations of 1 MiB or more.
void bb_switch_big_alloc_report(void)
{
    enum { TOP = 64 };
    static struct { uintptr_t caller; size_t bytes; unsigned blocks; } agg[TOP];
    unsigned used = 0;
    memset(agg, 0, sizeof(agg));
    mutexLock(&big_lock);
    for (unsigned i = 0; i < BIG_SLOTS; ++i) {
        const uintptr_t q = atomic_load_explicit(&big[i].ptr, memory_order_relaxed);
        if (q == 0 || q == BIG_TOMB) continue;
        unsigned j = 0;
        while (j < used && agg[j].caller != big[i].caller) ++j;
        if (j == used) {
            if (used == TOP) continue;
            agg[used++].caller = big[i].caller;
        }
        agg[j].bytes += big[i].size;
        ++agg[j].blocks;
    }
    const size_t live = atomic_load(&big_live);
    mutexUnlock(&big_lock);
    char line[768];
    size_t at = (size_t)snprintf(line, sizeof(line), "Big allocations: %zu MiB live; top callers:", live >> 20);
    for (int k = 0; k < 8; ++k) {
        int best = -1;
        for (unsigned j = 0; j < used; ++j)
            if (agg[j].bytes && (best < 0 || agg[j].bytes > agg[best].bytes)) best = (int)j;
        if (best < 0) break;
        if (at < sizeof(line) - 48)
            at += (size_t)snprintf(line + at, sizeof(line) - at, " %p %zuMiB/%u", (void *)agg[best].caller,
                                   agg[best].bytes >> 20, agg[best].blocks);
        agg[best].bytes = 0;
    }
    mutexLock(&region_lock);
    const size_t region_used = region.used << BB_REGION_UNIT_SHIFT;
    const size_t region_largest = bb_region_largest_free(&region);
    const size_t region_long = bb_region_free_in_long_runs(&region, BB_REGION_SEGMENT_UNITS);
    const size_t refused_small = region_refused_small;
    mutexUnlock(&region_lock);
    big_busy = 1;
    fprintf(stderr, "%s\n", line);
    fprintf(stderr, "Big-allocation region: %zu of %zu MiB in use, largest free run %zu MiB; "
            "%zu big ones went to the heap (region full), %zu small ones came here (heap full); "
            "v29: %zu MiB free in runs for 16 MiB segments, %zu under-16-MiB kept out\n",
            region_used >> 20, (region.units << BB_REGION_UNIT_SHIFT) >> 20, region_largest >> 20,
            region_overflows, region_fallbacks, region_long >> 20, refused_small);
    big_busy = 0;
}

// v20 telemetry: the big-allocation region's total, free and largest free run, and the regular
// heap's free bytes (heapGetFreeSize: whole free 64 KiB units, a lower bound). Cheap.
void bb_host_memory_stats(unsigned long long *region_total, unsigned long long *region_free,
                         unsigned long long *region_largest, unsigned long long *heap_free)
{
    size_t total = 0, used = 0, largest = 0;
    if (region.units) {
        mutexLock(&region_lock);
        total = region.units << BB_REGION_UNIT_SHIFT;
        used = region.used << BB_REGION_UNIT_SHIFT;
        largest = bb_region_largest_free(&region);
        mutexUnlock(&region_lock);
    }
    if (region_total) *region_total = total;
    if (region_free) *region_free = total > used ? total - used : 0;
    if (region_largest) *region_largest = largest;
    if (heap_free) *heap_free = heapGetFreeSize();
}
