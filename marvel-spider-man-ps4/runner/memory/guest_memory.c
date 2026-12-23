// SPDX-License-Identifier: MIT
#include "guest_memory.h"
#include "heap_guest.h"

#include <stdlib.h>
#include <string.h>

typedef struct BbLowAllocation { uintptr_t begin, end; } BbLowAllocation;

enum { PAGE_SIZE = 0x1000, MAX_RANDOM_CANDIDATES = 32 };
#define GUEST_VA_LIMIT (UINT64_C(1) << 40)

static Result bad_input(void)
{
    return MAKERESULT(Module_Libnx, LibnxError_BadInput);
}

static Result region_info(InfoType address_kind, InfoType size_kind,
                          uintptr_t *start, uintptr_t *end)
{
    u64 address = 0, size = 0;
    Result rc = svcGetInfo(&address, address_kind, CUR_PROCESS_HANDLE, 0);
    if (R_FAILED(rc)) return rc;
    rc = svcGetInfo(&size, size_kind, CUR_PROCESS_HANDLE, 0);
    if (R_FAILED(rc)) return rc;
    if (size > UINTPTR_MAX - address) return bad_input();
    *start = (uintptr_t)address;
    *end = (uintptr_t)(address + size);
    return 0;
}

static bool overlaps(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d)
{
    return a < d && c < b;
}

// Check the fixed region and, for a random candidate, also exclude special
// address regions that may be unmapped but reserved for the heap or aliasing.
static bool free_span(uintptr_t address, size_t size, size_t guard)
{
    uintptr_t aslr_start, aslr_end, special_start, special_end;
    if (!address || (address & (PAGE_SIZE - 1)) ||
        address < guard || address > UINTPTR_MAX - guard ||
        size > UINTPTR_MAX - address - guard)
        return false;
    const uintptr_t first = address - guard;
    const uintptr_t last = address + size + guard;
    if (last > GUEST_VA_LIMIT ||
        R_FAILED(region_info(InfoType_AslrRegionAddress, InfoType_AslrRegionSize,
                             &aslr_start, &aslr_end)) ||
        first < aslr_start || last > aslr_end)
        return false;

    const InfoType specials[][2] = {
        {InfoType_AliasRegionAddress, InfoType_AliasRegionSize},
        {InfoType_HeapRegionAddress, InfoType_HeapRegionSize},
        {InfoType_StackRegionAddress, InfoType_StackRegionSize},
    };
    for (size_t i = 0; i < sizeof(specials) / sizeof(specials[0]); ++i) {
        if (R_FAILED(region_info(specials[i][0], specials[i][1],
                                 &special_start, &special_end)) ||
            overlaps(first, last, special_start, special_end))
            return false;
    }

    MemoryInfo info = {0};
    u32 page_info = 0;
    if (R_FAILED(svcQueryMemory(&info, &page_info, first)) ||
        info.type != MemType_Unmapped || info.addr > first ||
        info.size > UINTPTR_MAX - info.addr)
        return false;
    return info.addr + info.size >= last;
}

Result bb_guest_space_init(BbGuestSpace *space, size_t size, uintptr_t preferred)
{
    if (!space || !size || (size & (PAGE_SIZE - 1)) ||
        size > GUEST_VA_LIMIT || (preferred & (PAGE_SIZE - 1)))
        return bad_input();
    memset(space, 0, sizeof(*space));
    mutexInit(&space->low_mutex);

    const BbGuestHeapInfo *heap = bb_guest_heap_info();
    if (heap->status == BB_GUEST_HEAP_OK && size <= heap->guest_bytes) {
        space->base = heap->guest_base;
        space->size = size;
        space->heap_backed = true;
        space->low_next = space->base + PAGE_SIZE;
        space->low_limit = space->base +
            (size < BB_GUEST_LOW_BYTES ? size : BB_GUEST_LOW_BYTES) - PAGE_SIZE;
        return 0;
    }

    uintptr_t selected = 0;
    virtmemLock();
    if (preferred && free_span(preferred, size, PAGE_SIZE))
        selected = preferred;
    for (unsigned i = 0; !selected && i < MAX_RANDOM_CANDIDATES; ++i) {
        void *candidate = virtmemFindAslr(size, PAGE_SIZE);
        if (candidate && free_span((uintptr_t)candidate, size, PAGE_SIZE))
            selected = (uintptr_t)candidate;
    }
    if (selected)
        space->reservation = virtmemAddReservation((void *)selected, size);
    virtmemUnlock();

    if (!selected)
        return MAKERESULT(Module_Libnx, LibnxError_NotFound);
    if (!space->reservation)
        return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);

    space->base = selected;
    space->size = size;
    space->low_next = selected + PAGE_SIZE;
    space->low_limit = selected + (size < BB_GUEST_LOW_BYTES ? size : BB_GUEST_LOW_BYTES) - PAGE_SIZE;
    return 0;
}

static bool valid_mapping(const BbGuestSpace *space, uintptr_t address, size_t size)
{
    return space && (space->heap_backed || space->reservation) && size &&
           !(address & (PAGE_SIZE - 1)) && !(size & (PAGE_SIZE - 1)) &&
           address >= space->base && address <= space->base + space->size &&
           size <= space->base + space->size - address;
}

Result bb_guest_map_at(BbGuestSpace *space, uintptr_t address, size_t size)
{
    if (!valid_mapping(space, address, size)) return bad_input();
    if (space->heap_backed) return 0;
    virtmemLock();
    MemoryInfo info = {0};
    u32 page_info = 0;
    Result rc = svcQueryMemory(&info, &page_info, address);
    if (R_SUCCEEDED(rc)) {
        if (info.type != MemType_Unmapped || info.addr > address ||
            info.size > UINTPTR_MAX - info.addr ||
            info.addr + info.size < address + size)
            rc = MAKERESULT(Module_Libnx, LibnxError_AlreadyMapped);
        else
            rc = svcMapPhysicalMemory((void *)address, size);
    }
    virtmemUnlock();
    return rc;
}

static BbGuestSpace *low_space_seen;

void *bb_guest_low_map(BbGuestSpace *space, size_t size)
{
    low_space_seen = space;
    if (!space || (!space->heap_backed && !space->reservation) ||
        !size || size > SIZE_MAX - PAGE_SIZE + 1)
        return NULL;
    const size_t rounded = (size + PAGE_SIZE - 1) & ~(size_t)(PAGE_SIZE - 1);
    mutexLock(&space->low_mutex);
    void *address = NULL;
    if (space->low_next <= space->low_limit &&
        rounded <= space->low_limit - space->low_next) {
        if (space->low_count == space->low_capacity) {
            size_t count = space->low_capacity ? space->low_capacity * 2 : 64;
            BbLowAllocation *entries = realloc(space->low_allocations, count * sizeof(*entries));
            if (!entries) { mutexUnlock(&space->low_mutex); return NULL; }
            space->low_allocations = entries;
            space->low_capacity = count;
        }
        Result rc = bb_guest_map_at(space, space->low_next, rounded);
        if (R_SUCCEEDED(rc)) {
            address = (void *)space->low_next;
            space->low_allocations[space->low_count++] = (BbLowAllocation){space->low_next, space->low_next + rounded};
            space->low_next += rounded + PAGE_SIZE;
        }
    }
    mutexUnlock(&space->low_mutex);
    return address;
}

bool bb_guest_low_contains(BbGuestSpace *space, uintptr_t address, size_t bytes)
{
    if (!space || !bytes || address < space->base || address >= space->low_limit)
        return false;
    mutexLock(&space->low_mutex);
    size_t first = 0, last = space->low_count;
    while (first < last) {
        size_t i = first + (last - first) / 2;
        if (space->low_allocations[i].end <= address) first = i + 1;
        else last = i;
    }
    bool fits = first < space->low_count &&
                space->low_allocations[first].begin <= address &&
                bytes <= space->low_allocations[first].end - address;
    mutexUnlock(&space->low_mutex);
    return fits;
}

size_t bb_guest_space_clear_stale(BbGuestSpace *space, size_t *samples)
{
    if (samples) *samples = 0;
    // The sparse backend maps fresh pages; only the heap carve can hold an earlier run's data.
    if (!space || !space->heap_backed || !space->size) return 0;
    const size_t step = (size_t)1 << 20;
    size_t read = 0, held = 0;
    for (size_t offset = PAGE_SIZE; offset < space->size; offset += step, ++read)
        if (*(const volatile uint64_t *)(space->base + offset)) ++held;
    if (samples) *samples = read;
    if (held) memset((void *)space->base, 0, space->size);
    return held;
}

// v20 telemetry: the low area (image, imports, guest stacks) is a bump allocator that never
// frees, so low_next - base is what it has handed out (plus one padding page per allocation).
void bb_guest_low_usage(size_t *used, size_t *total)
{
    const BbGuestSpace *space = low_space_seen;
    size_t u = 0, t = 0;
    if (space && space->low_limit >= space->base) {
        t = space->low_limit - space->base;
        u = space->low_next > space->base ? space->low_next - space->base : 0;
        if (u > t) u = t;
    }
    if (used) *used = u;
    if (total) *total = t;
}
