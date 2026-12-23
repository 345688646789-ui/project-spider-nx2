// SPDX-License-Identifier: GPL-2.0-or-later
// A region of the host heap kept for allocations of 1 MiB or more (GPU memory chunks, driver
// blocks, thread stacks). In the general heap, thousands of small allocations split the free space
// until a 4 MiB driver chunk finds no gap; here big allocations only meet each other, in 64 KiB
// units, first fit. Not thread-safe on its own: the caller holds a lock.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum { BB_REGION_UNIT_SHIFT = 16, BB_REGION_MAX_UNITS = 65536 }; // up to 4 GiB

typedef struct {
    uint8_t *base;
    size_t units;      // the region's size in units
    size_t used;       // units handed out
    size_t hint;       // no free unit below this one
    uint64_t map[BB_REGION_MAX_UNITS / 64];  // a set bit is a unit in use
    uint32_t length[BB_REGION_MAX_UNITS];    // at an allocation's first unit: its units
} BbRegion;

static inline int bb_region_bit(const BbRegion *r, size_t i)
{
    return (int)((r->map[i >> 6] >> (i & 63)) & 1);
}

static inline void bb_region_mark(BbRegion *r, size_t start, size_t count, int on)
{
    for (size_t i = start; i < start + count; ++i) {
        const uint64_t bit = UINT64_C(1) << (i & 63);
        if (on) r->map[i >> 6] |= bit;
        else r->map[i >> 6] &= ~bit;
    }
}

static inline void bb_region_init(BbRegion *r, void *base, size_t bytes)
{
    memset(r, 0, sizeof(*r));
    r->base = (uint8_t *)base;
    r->units = bytes >> BB_REGION_UNIT_SHIFT;
    if (r->units > BB_REGION_MAX_UNITS) r->units = BB_REGION_MAX_UNITS;
}

static inline int bb_region_owns(const BbRegion *r, const void *p)
{
    return r->base && (const uint8_t *)p >= r->base &&
           (const uint8_t *)p < r->base + (r->units << BB_REGION_UNIT_SHIFT);
}

// v29: allocations below 16 MiB (and the small <1 MiB spills of a full heap) are kept apart from
// the driver's 16 MiB (+64 KiB) segments: they go into runs too short for such a segment first,
// then top-down from the high end, and never if that would leave less than BB_REGION_KEEP_LARGE
// bytes of free space in runs long enough for a segment. Segments of 16 MiB or more stay
// bottom-up first fit. In v28 small blocks sprinkled through the long runs by first fit cut the
// 56-64 MiB free into runs of at most 12 MiB.
enum {
    BB_REGION_LARGE = 16u << 20,
    BB_REGION_SEGMENT_UNITS = ((16u << 20) + (64u << 10)) >> BB_REGION_UNIT_SHIFT, // 257
    BB_REGION_KEEP_LARGE = 64u << 20,
};

// Free bytes in runs of at least 'units' (a scan).
static inline size_t bb_region_free_in_long_runs(const BbRegion *r, size_t units)
{
    size_t total = 0, run = 0;
    for (size_t i = 0; i <= r->units; ++i) {
        if (i < r->units && !bb_region_bit(r, i)) {
            ++run;
            continue;
        }
        if (run >= units) total += run;
        run = 0;
    }
    return total << BB_REGION_UNIT_SHIFT;
}

static inline void bb_region_commit(BbRegion *r, size_t i, size_t count)
{
    bb_region_mark(r, i, count, 1);
    r->length[i] = (uint32_t)count;
    r->used += count;
}

// Bottom-up first fit (the original search). Returns the start unit or SIZE_MAX.
static inline size_t bb_region_find_low(const BbRegion *r, size_t count, size_t align, size_t step)
{
    const uintptr_t base = (uintptr_t)r->base;
    size_t i = r->hint;
    for (;;) {
        if (step > 1) {
            const uintptr_t at = base + (i << BB_REGION_UNIT_SHIFT);
            const uintptr_t aligned = (at + align - 1) & ~(uintptr_t)(align - 1);
            i = (aligned - base) >> BB_REGION_UNIT_SHIFT;
        }
        if (i + count > r->units) return SIZE_MAX;
        if ((i & 63) == 0 && r->map[i >> 6] == ~UINT64_C(0)) {
            i += 64;
            continue;
        }
        size_t k = 0;
        while (k < count && !bb_region_bit(r, i + k)) ++k;
        if (k == count) return i;
        i += k + 1;
    }
}

// Places 'count' units as high as possible inside the free run [rs, re), honouring align.
// Returns the start unit or SIZE_MAX.
static inline size_t bb_region_place_high(const BbRegion *r, size_t rs, size_t re, size_t count,
                                          size_t align, size_t step)
{
    if (re - rs < count) return SIZE_MAX;
    size_t i = re - count;
    if (step > 1) {
        const uintptr_t base = (uintptr_t)r->base;
        const uintptr_t at = base + (i << BB_REGION_UNIT_SHIFT);
        const uintptr_t aligned = at & ~(uintptr_t)(align - 1);
        if (aligned < base) return SIZE_MAX;
        i = (aligned - base) >> BB_REGION_UNIT_SHIFT;
    }
    return i >= rs ? i : SIZE_MAX;
}

// Top-down search over free runs whose length is in [min_run, max_run). The highest run that
// fits wins. Returns the start unit or SIZE_MAX.
static inline size_t bb_region_find_high(const BbRegion *r, size_t count, size_t align, size_t step,
                                         size_t min_run, size_t max_run)
{
    size_t re = r->units;
    while (re > 0) {
        size_t j = re;
        while (j > 0 && bb_region_bit(r, j - 1)) --j; // skip used units
        if (j == 0) break;
        const size_t run_end = j;
        while (j > 0 && !bb_region_bit(r, j - 1)) --j;
        const size_t run_start = j, run = run_end - run_start;
        if (run >= min_run && run < max_run) {
            const size_t i = bb_region_place_high(r, run_start, run_end, count, align, step);
            if (i != SIZE_MAX) return i;
        }
        re = run_start;
    }
    return SIZE_MAX;
}

// align: a power of two (anything up to the unit size is met by every unit).
// refused_small (may be NULL) counts allocations below 16 MiB refused to keep room for segments.
// v30: bypass_reserve: last resort for an allocation of 1 MiB or more that the regular heap
// refused too. The 64 MiB reserve is ignored then, so a block is only refused when no free run
// fits it (in v29 such an allocation returned NULL with 32 MiB contiguous free in the region).
static inline void *bb_region_alloc_v30(BbRegion *r, size_t bytes, size_t align, size_t *refused_small,
                                       int bypass_reserve)
{
    if (!r->base || !bytes) return NULL;
    const size_t count = (bytes + (((size_t)1) << BB_REGION_UNIT_SHIFT) - 1) >> BB_REGION_UNIT_SHIFT;
    if (count > r->units - r->used) return NULL;
    size_t step = align >> BB_REGION_UNIT_SHIFT;
    if (step == 0) step = 1;
    size_t i;
    if (bytes >= BB_REGION_LARGE) {
        i = bb_region_find_low(r, count, align, step);
        if (i == SIZE_MAX) return NULL;
        bb_region_commit(r, i, count);
        if (i == r->hint) r->hint = i + count;
        return r->base + (i << BB_REGION_UNIT_SHIFT);
    }
    // Below 16 MiB: runs too short for a driver segment first (top-most such run).
    i = bb_region_find_high(r, count, align, step, 0, BB_REGION_SEGMENT_UNITS);
    if (i == SIZE_MAX) {
        // Otherwise the top of a long run, unless that leaves too little long-run free space.
        i = bb_region_find_high(r, count, align, step, BB_REGION_SEGMENT_UNITS, SIZE_MAX);
        if (i == SIZE_MAX) return NULL;
        bb_region_commit(r, i, count);
        if (!bypass_reserve &&
            bb_region_free_in_long_runs(r, BB_REGION_SEGMENT_UNITS) < BB_REGION_KEEP_LARGE) {
            bb_region_mark(r, i, count, 0);
            r->length[i] = 0;
            r->used -= count;
            if (refused_small) ++*refused_small;
            return NULL;
        }
        return r->base + (i << BB_REGION_UNIT_SHIFT);
    }
    bb_region_commit(r, i, count);
    return r->base + (i << BB_REGION_UNIT_SHIFT);
}

static inline void *bb_region_alloc_v29(BbRegion *r, size_t bytes, size_t align, size_t *refused_small)
{
    return bb_region_alloc_v30(r, bytes, align, refused_small, 0);
}

static inline void *bb_region_alloc(BbRegion *r, size_t bytes, size_t align)
{
    return bb_region_alloc_v29(r, bytes, align, NULL);
}

// The bytes usable at p (0 if p is not an allocation's start).
static inline size_t bb_region_size(const BbRegion *r, const void *p)
{
    const size_t i = (size_t)((const uint8_t *)p - r->base) >> BB_REGION_UNIT_SHIFT;
    return (size_t)r->length[i] << BB_REGION_UNIT_SHIFT;
}

// 0 if p is not an allocation's start (left alone).
static inline int bb_region_free(BbRegion *r, void *p)
{
    const size_t offset = (size_t)((uint8_t *)p - r->base);
    if (offset & ((((size_t)1) << BB_REGION_UNIT_SHIFT) - 1)) return 0;
    const size_t i = offset >> BB_REGION_UNIT_SHIFT;
    const size_t count = r->length[i];
    if (!count) return 0;
    bb_region_mark(r, i, count, 0);
    r->length[i] = 0;
    r->used -= count;
    if (i < r->hint) r->hint = i;
    return 1;
}

// Free bytes in runs shorter than `units` (too short for a block of that size; a scan).
static inline size_t bb_region_free_in_short_runs(const BbRegion *r, size_t units)
{
    size_t total = 0, run = 0;
    for (size_t i = 0; i <= r->units; ++i) {
        if (i < r->units && !bb_region_bit(r, i)) {
            ++run;
            continue;
        }
        if (run < units) total += run;
        run = 0;
    }
    return total << BB_REGION_UNIT_SHIFT;
}

// The longest run of free units, in bytes (a scan: for reports).
static inline size_t bb_region_largest_free(const BbRegion *r)
{
    size_t best = 0, run = 0;
    for (size_t i = 0; i < r->units; ++i) {
        if (bb_region_bit(r, i)) run = 0;
        else if (++run > best) best = run;
    }
    return best << BB_REGION_UNIT_SHIFT;
}
