#include "bb_nid.h"
// SPDX-License-Identifier: GPL-2.0-or-later
// Compact heap-backed subset of bloodborne-runtime/src/runtime_memory.c.
// The PS4 guest can only use the one writable Horizon heap view. Every
// incompatible alias or unsupported operation fails; no fake remapping.
#include "bb_switch_ps4mem.h"

#include <inttypes.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PAGE UINT64_C(16384)
#define PS4_LIMIT (UINT64_C(1) << 40)
#define MAX_BLOCKS 4096
#define MAX_REGIONS 4096
#define INVALID ((int32_t)UINT32_C(0x80020016))
#define NO_MEMORY ((int32_t)UINT32_C(0x8002000c))
#define ACCESS ((int32_t)UINT32_C(0x8002000d))
#define NO_SPACE ((int32_t)UINT32_C(0x80020023))
#define MAP_FIXED_FLAG 0x10
#define MAP_NO_OVERWRITE 0x80

enum { REGION_RESERVED = 1, REGION_DIRECT = 2, REGION_FLEX = 3 };
_Static_assert(sizeof(BbSwitchPs4VirtualQuery) == 72,
               "PS4 virtual-query ABI layout must be 72 bytes");

typedef struct {
    uint64_t phys, bytes;
    int type, used;
} DirectBlock;

typedef struct {
    uintptr_t start, end;
    uint64_t phys;
    int kind, prot, type, used;
} Region;

struct BbSwitchPs4Mem {
    uintptr_t arena, direct_base, flex_base;
    size_t arena_bytes, low_bytes, direct_bytes, flex_bytes;
    DirectBlock *blocks;
    Region *regions;
    const Region *mapped_by_address[MAX_REGIONS];
    size_t mapped_count;
    bool mapped_order_stale;
    uint64_t generation; // bumped with every region change (bb_switch_ps4mem_query's cache)
    pthread_mutex_t lock;
    BbSwitchPs4MemLog log;
    void *context;
};

static BbSwitchPs4Mem *active_memory;
// bbgpu bridge: mapping callbacks, called with m->lock released. As the desktop runtime's
// runtime_memory_set_gpu_hooks, every direct and flexible mapping is reported; the renderer
// decides which ranges it tracks.
static BbSwitchPs4GpuHook gpu_map_hook, gpu_unmap_hook;
static void gpu_notify(BbSwitchPs4GpuHook hook, uintptr_t start, uint64_t bytes, int prot)
{
    (void)prot;
    if (hook && bytes) hook(start, bytes);
}

static bool inside(uintptr_t start, uint64_t bytes, uintptr_t base, size_t span)
{
    return bytes && start >= base && start <= UINTPTR_MAX - bytes &&
           bytes <= span && start - base <= span - bytes;
}

static bool overlap(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d)
{
    return a < d && c < b;
}

static uint64_t align_up(uint64_t n, uint64_t alignment)
{
    return (n + alignment - 1) & ~(alignment - 1);
}

static bool valid_alignment(uint64_t alignment, uint64_t max)
{
    return alignment >= PAGE && alignment <= max &&
           !(alignment & (alignment - 1));
}

static void note(BbSwitchPs4Mem *m, const char *message)
{
    if (m->log) m->log(message, m->context);
}

static int free_block(BbSwitchPs4Mem *m)
{
    for (int i = 0; i < MAX_BLOCKS; ++i)
        if (!m->blocks[i].used) return i;
    return -1;
}

static int free_region(BbSwitchPs4Mem *m)
{
    for (int i = 0; i < MAX_REGIONS; ++i)
        if (!m->regions[i].used) return i;
    return -1;
}

static bool direct_allocated(BbSwitchPs4Mem *m, uint64_t phys, uint64_t bytes)
{
    if (phys > m->direct_bytes || bytes > m->direct_bytes - phys)
        return false;
    for (int i = 0; i < MAX_BLOCKS; ++i) {
        const DirectBlock *b = &m->blocks[i];
        if (b->used && phys >= b->phys &&
            bytes <= b->bytes && phys - b->phys <= b->bytes - bytes)
            return true;
    }
    return false;
}

static void regions_changed(BbSwitchPs4Mem *m)
{
    m->mapped_order_stale = true;
    __atomic_add_fetch(&m->generation, 1, __ATOMIC_RELEASE);
}

static int overlap_region(BbSwitchPs4Mem *m, uintptr_t start, uintptr_t end,
                          int ignore_reserved)
{
    for (int i = 0; i < MAX_REGIONS; ++i) {
        Region *r = &m->regions[i];
        if (r->used && (!ignore_reserved || r->kind != REGION_RESERVED) &&
            overlap(start, end, r->start, r->end))
            return i;
    }
    return -1;
}

static int replaceable_region(BbSwitchPs4Mem *m, uintptr_t start, uintptr_t end,
                              int flags)
{
    int existing = overlap_region(m, start, end, 0);
    if (existing < 0) return -1;
    Region *r = &m->regions[existing];
    if (r->kind == REGION_RESERVED && r->start == start && r->end == end)
        return existing;
    if (!(flags & MAP_NO_OVERWRITE) &&
        r->start == start && r->end == end &&
        overlap_region(m, start, end, 1) == existing)
        return existing;
    return -2;
}

static int32_t put_region(BbSwitchPs4Mem *m, uintptr_t start, uint64_t bytes,
                          uint64_t phys, int kind, int prot, int type, int flags)
{
    if (start > UINTPTR_MAX - bytes) return INVALID;
    const uintptr_t end = start + bytes;
    int slot = replaceable_region(m, start, end, flags);
    if (slot == -2) return NO_MEMORY;
    if (slot < 0) slot = free_region(m);
    if (slot < 0) return NO_MEMORY;
    regions_changed(m);
    m->regions[slot] = (Region){start, end, phys, kind, prot, type, 1};
    return 0;
}

BbSwitchPs4Mem *bb_switch_ps4mem_create_layout(uintptr_t arena,
                                               size_t arena_bytes,
                                               size_t low_bytes,
                                               size_t direct_bytes,
                                               size_t flex_bytes,
                                               BbSwitchPs4MemLog log,
                                               void *context)
{
    if (active_memory || !arena || (arena & (PAGE - 1)) ||
        (low_bytes & (PAGE - 1)) || (direct_bytes & (PAGE - 1)) ||
        (flex_bytes & (PAGE - 1)) || !low_bytes || !direct_bytes ||
        !flex_bytes || low_bytes > arena_bytes ||
        direct_bytes > arena_bytes - low_bytes ||
        flex_bytes > arena_bytes - low_bytes - direct_bytes ||
        arena > PS4_LIMIT || arena_bytes > PS4_LIMIT - arena)
        return NULL;
    BbSwitchPs4Mem *m = calloc(1, sizeof(*m));
    if (!m) return NULL;
    m->blocks = calloc(MAX_BLOCKS, sizeof(*m->blocks));
    m->regions = calloc(MAX_REGIONS, sizeof(*m->regions));
    if (!m->blocks || !m->regions || pthread_mutex_init(&m->lock, NULL)) {
        free(m->blocks);
        free(m->regions);
        free(m);
        return NULL;
    }
    m->arena = arena;
    m->arena_bytes = arena_bytes;
    m->low_bytes = low_bytes;
    m->direct_base = arena + low_bytes;
    m->direct_bytes = direct_bytes;
    m->flex_base = m->direct_base + direct_bytes;
    m->flex_bytes = flex_bytes;
    m->log = log;
    m->context = context;
    active_memory = m;
    if (m->log) {
        char message[192];
        snprintf(message, sizeof(message),
                 "PS4 memory compact layout: low=%zu MiB direct=%zu MiB "
                 "flexible=%zu MiB optional-extra-direct=0 MiB\n",
                 low_bytes >> 20, direct_bytes >> 20, flex_bytes >> 20);
        note(m, message);
    }
    return m;
}

BbSwitchPs4Mem *bb_switch_ps4mem_create(uintptr_t arena, size_t arena_bytes,
                                        BbSwitchPs4MemLog log, void *context)
{
    return bb_switch_ps4mem_create_layout(arena, arena_bytes,
                                          BB_PS4MEM_LOW_BYTES,
                                          BB_PS4MEM_DIRECT_BYTES,
                                          BB_PS4MEM_FLEX_BYTES, log, context);
}

void bb_switch_ps4mem_destroy(BbSwitchPs4Mem *m)
{
    if (!m) return;
    if (active_memory == m) active_memory = NULL;
    pthread_mutex_destroy(&m->lock);
    free(m->regions);
    free(m->blocks);
    free(m);
}

static uint64_t direct_size(void)
{
    return active_memory ? active_memory->direct_bytes : 0;
}

static int32_t direct_allocate(int64_t low, int64_t high, uint64_t size,
                               uint64_t alignment, int type, int64_t *out)
{
    BbSwitchPs4Mem *m = active_memory;
    if (!m) return NO_MEMORY;
    if (!alignment) alignment = PAGE;
    if (!out || low < 0 || high < 0 || !size || size % PAGE ||
        !valid_alignment(alignment, m->direct_bytes) ||
        type < 0 || type > 10)
        return INVALID;
    const uint64_t end = (uint64_t)high < m->direct_bytes ?
                         (uint64_t)high : m->direct_bytes;
    if ((uint64_t)low >= end || size > end - (uint64_t)low)
        return NO_SPACE;
    // The GPU sees this memory through 2 GiB import windows that cannot overlap on Switch (the
    // driver refuses a second import of the same pages). A GPU binding across a window boundary
    // has no buffer of its own (a staging copy every draw, and GPU writes to it are lost), so an
    // allocation that fits in a window is placed so as not to cross a boundary; only if that
    // finds no room is it placed anywhere.
    const uint64_t window = UINT64_C(2048) << 20;
    pthread_mutex_lock(&m->lock);
    int slot = free_block(m);
    for (int pass = 0; pass < 2 && slot >= 0; ++pass) {
        const bool avoid = pass == 0 && size <= window;
        // One larger than a window (Bloodborne's 2287 MiB GPU heap) must cross a boundary;
        // it starts on one, so the next boundary is as far into it as possible (at 2 GiB of
        // 2.23): a game fills its heap from the start, and few bindings reach that far.
        const bool window_start = pass == 0 && size > window;
        if (pass == 1 && size <= window) {
            char message[160];
            snprintf(message, sizeof(message),
                     "PS4 direct memory: no room for %llu MiB outside a GPU window boundary; it crosses one\n",
                     (unsigned long long)(size >> 20));
            note(m, message);
        }
        uint64_t at = align_up((uint64_t)low, alignment);
        while (at <= end && size <= end - at) {
            bool found = false;
            for (int i = 0; i < MAX_BLOCKS; ++i) {
                DirectBlock *b = &m->blocks[i];
                if (b->used && at < b->phys + b->bytes &&
                    b->phys < at + size) {
                    at = align_up(b->phys + b->bytes, alignment);
                    found = true;
                    break;
                }
            }
            if (!found && avoid && at / window != (at + size - 1) / window) {
                at = align_up((at / window + 1) * window, alignment);
                continue;
            }
            if (!found && window_start && at % window) {
                at = align_up((at / window + 1) * window, alignment);
                continue;
            }
            if (!found) {
                m->blocks[slot] = (DirectBlock){at, size, type, 1};
                *out = (int64_t)at;
                pthread_mutex_unlock(&m->lock);
                if (size >= (UINT64_C(1) << 20)) {
                    char message[176];
                    snprintf(message, sizeof(message),
                             "PS4 direct memory: %llu MiB at %llu MiB (alignment %#llx, type %d)%s\n",
                             (unsigned long long)(size >> 20), (unsigned long long)(at >> 20),
                             (unsigned long long)alignment, type,
                             at / window != (at + size - 1) / window ? ", across a GPU window boundary" : "");
                    note(m, message);
                }
                return 0;
            }
        }
    }
    pthread_mutex_unlock(&m->lock);
    return NO_SPACE;
}


// ---------------------------------------------------------------------------
// v7: direct-memory hints / fixed addresses outside the identity view.
//
// Spider-Man's memory manager hands out its own virtual addresses
// (0x1000000000 + slot * 2 GiB) and passes them as *addr to
// sceKernelMapDirectMemory with flags = 0; it never reads *addr back (v6 log:
// in_addr=0x1000000000 -> out_addr=identity 0x143ce00000, "HINT IGNORED").
//
// Horizon offers no user syscall that maps the SAME heap pages a second time
// at an arbitrary address while the first mapping stays usable:
//  - svcMapMemory moves pages: the source turns Perm_None (borrowed) and on
//    2.0.0+ the destination must lie in the stack region. The source would be
//    the guest arena that bbgpu imports into NVK and the renderer reads on the CPU.
//  - svcMapProcessMemory keeps the source, but the destination must be in the
//    alias-code region and the source needs FlagCanMapProcess, which heap
//    (Normal) memory does not have; it is a privileged syscall.
//  - svcMapPhysicalMemory / svcMapSharedMemory give NEW pages, not these pages,
//    and the process has only a few MiB of memory left (v6 log: 9020 of 9024 MiB).
// So v7 keeps the mapping behaviour of v6 and records, for every hinted or
// fixed call outside the identity view, the process memory regions and the
// kernel state of the requested address, so the next hardware log shows where
// 0x1000000000 lies and whether it is free.
// ---------------------------------------------------------------------------
#ifdef __SWITCH__
#include <switch.h>

static int hint_regions_logged;

static void log_regions_once(BbSwitchPs4Mem *m)
{
    if (hint_regions_logged) return;
    hint_regions_logged = 1;
    char message[480];
    u64 v[8] = {0};
    const InfoType ids[8] = {
        InfoType_AslrRegionAddress, InfoType_AslrRegionSize,
        InfoType_AliasRegionAddress, InfoType_AliasRegionSize,
        InfoType_HeapRegionAddress, InfoType_HeapRegionSize,
        InfoType_StackRegionAddress, InfoType_StackRegionSize,
    };
    Result rc[8];
    for (int i = 0; i < 8; ++i) rc[i] = svcGetInfo(&v[i], ids[i], CUR_PROCESS_HANDLE, 0);
    u64 remote_addr = 0, remote_size = 0;
    Result rr1 = svcGetInfo(&remote_addr, (InfoType)29, CUR_PROCESS_HANDLE, 0);
    Result rr2 = svcGetInfo(&remote_size, (InfoType)30, CUR_PROCESS_HANDLE, 0);
    u64 total = 0, used = 0;
    svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    snprintf(message, sizeof(message),
             "v7 regions: aslr=%#llx+%#llx (rc %#x/%#x) alias=%#llx+%#llx (rc %#x/%#x) "
             "heap=%#llx+%#llx (rc %#x/%#x) stack=%#llx+%#llx (rc %#x/%#x) remote=%#llx+%#llx (rc %#x/%#x) "
             "arena=%#llx+%#llx mem used=%llu/%llu MiB svcMapProcessMemory hinted=%d\n",
             (unsigned long long)v[0], (unsigned long long)v[1], (unsigned)rc[0], (unsigned)rc[1],
             (unsigned long long)v[2], (unsigned long long)v[3], (unsigned)rc[2], (unsigned)rc[3],
             (unsigned long long)v[4], (unsigned long long)v[5], (unsigned)rc[4], (unsigned)rc[5],
             (unsigned long long)v[6], (unsigned long long)v[7], (unsigned)rc[6], (unsigned)rc[7],
             (unsigned long long)remote_addr, (unsigned long long)remote_size, (unsigned)rr1, (unsigned)rr2,
             (unsigned long long)m->arena, (unsigned long long)m->arena_bytes,
             (unsigned long long)(used >> 20), (unsigned long long)(total >> 20),
             envIsSyscallHinted(0x74) ? 1 : 0);
    note(m, message);
}

// Logs the kernel state of the requested address; changes nothing.
static void hint_probe(BbSwitchPs4Mem *m, const char *what, uintptr_t hint, uintptr_t identity,
                       uint64_t size, int flags)
{
    char message[400];
    log_regions_once(m);
    MemoryInfo info = {0};
    u32 page_info = 0;
    const Result qrc = svcQueryMemory(&info, &page_info, hint);
    snprintf(message, sizeof(message),
             "v7 hint %s: requested=%#llx len=%#llx flags=%#x identity=%#llx NOT ALIASED "
             "(no Horizon syscall shares heap pages at this address); query rc=%#x block=%#llx+%#llx type=%#x perm=%#x attr=%#x\n",
             what, (unsigned long long)hint, (unsigned long long)size, (unsigned)flags,
             (unsigned long long)identity, (unsigned)qrc, (unsigned long long)info.addr,
             (unsigned long long)info.size, (unsigned)info.type, (unsigned)info.perm, (unsigned)info.attr);
    note(m, message);
}
#else
static void hint_probe(BbSwitchPs4Mem *m, const char *what, uintptr_t hint, uintptr_t identity,
                       uint64_t size, int flags)
{
    (void)m; (void)what; (void)hint; (void)identity; (void)size; (void)flags;
}
#endif

// v6 diagnostics: every direct-memory mapping call, synced to SD through note() -> report().
// in_addr is the caller's hint (*addr) before the call, out_addr the value after it.
static void diag_map(BbSwitchPs4Mem *m, const char *what, const void *in_addr, int in_valid,
                     uint64_t size, int prot, int flags, int64_t physical, uint64_t alignment,
                     int32_t result, void **out)
{
    char message[320];
    const uintptr_t identity = m ? m->direct_base + (physical > 0 ? (uint64_t)physical : 0) : 0;
    snprintf(message, sizeof(message),
             "v7 %s: in_addr=%s%#llx len=%#llx prot=%#x flags=%#x phys=%#llx align=%#llx ret=%#x out_addr=%s%#llx identity=%#llx%s\n",
             what, in_valid ? "" : "(null ptr) ", (unsigned long long)(in_valid ? (uintptr_t)in_addr : 0),
             (unsigned long long)size, (unsigned)prot, (unsigned)flags,
             (unsigned long long)physical, (unsigned long long)alignment, (unsigned)result,
             out ? "" : "(null ptr) ", (unsigned long long)(out ? (uintptr_t)*out : 0),
             (unsigned long long)identity,
             in_valid && !(flags & MAP_FIXED_FLAG) && in_addr && physical >= 0 && (uintptr_t)in_addr != identity
                 ? " HINT IGNORED (flags without MAP_FIXED 0x10)" : "");
    if (m) note(m, message);
    else { fprintf(stderr, "MEMORY: %s", message); fflush(stderr); }
}

static _Thread_local const char *direct_map_what = "sceKernelMapDirectMemory";

static int32_t direct_map_inner(void **out, uint64_t size, int prot, int flags,
                                int64_t physical, uint64_t alignment);

static int32_t direct_map(void **out, uint64_t size, int prot, int flags,
                          int64_t physical, uint64_t alignment)
{
    // Log *addr as the caller left it (a hint even without MAP_FIXED). If that read faults, the
    // v6 fault handler records it.
    const int in_valid = out != NULL;
    const void *in_addr = in_valid ? *out : NULL;
    const int32_t result = direct_map_inner(out, size, prot, flags, physical, alignment);
    diag_map(active_memory, direct_map_what, in_addr, out != NULL, size, prot, flags,
             physical, alignment, result, out);
    return result;
}

static int32_t direct_map_inner(void **out, uint64_t size, int prot, int flags,
                                int64_t physical, uint64_t alignment)
{
    BbSwitchPs4Mem *m = active_memory;
    if (!m) return NO_MEMORY;
    if (!alignment) alignment = PAGE;
    if (!out || physical < 0 || (uint64_t)physical % PAGE || !size ||
        size % PAGE || !valid_alignment(alignment, m->direct_bytes) ||
        (prot & ~0x37) || (flags & ~(MAP_FIXED_FLAG | MAP_NO_OVERWRITE)))
        return INVALID;
    pthread_mutex_lock(&m->lock);
    if (!direct_allocated(m, (uint64_t)physical, size)) {
        pthread_mutex_unlock(&m->lock);
        return INVALID;
    }
    const uintptr_t address = m->direct_base + (uint64_t)physical;
    const uintptr_t requested = (uintptr_t)*out;
    if (address % alignment) {
        pthread_mutex_unlock(&m->lock);
        return INVALID;
    }
    if ((flags & MAP_FIXED_FLAG) && requested != address) {
        pthread_mutex_unlock(&m->lock);
        hint_probe(m, direct_map_what, requested, address, size, flags);
        note(m, "PS4 direct-memory alias refused: fixed address differs from heap identity view\n");
        return NO_MEMORY;
    }
    int type = 0;
    for (int i = 0; i < MAX_BLOCKS; ++i) {
        DirectBlock *b = &m->blocks[i];
        if (b->used && (uint64_t)physical >= b->phys &&
            size <= b->bytes && (uint64_t)physical - b->phys <= b->bytes - size) {
            type = b->type;
            break;
        }
    }
    const int32_t result = put_region(m, address, size, (uint64_t)physical,
                                      REGION_DIRECT, prot, type, flags);
    if (!result) *out = (void *)address;
    pthread_mutex_unlock(&m->lock);
    if (!result && !(flags & MAP_FIXED_FLAG) && requested && requested != address)
        hint_probe(m, direct_map_what, requested, address, size, flags);
    if (!result) gpu_notify(gpu_map_hook, address, size, prot);
    return result;
}

static int32_t direct_map_named(void **out, uint64_t size, int prot, int flags,
                                int64_t physical, uint64_t alignment,
                                const char *name)
{
    const char *saved = direct_map_what;
    direct_map_what = name && !strcmp(name, "batch") ? "BatchMap MAP_DIRECT" : "sceKernelMapNamedDirectMemory";
    (void)name;
    const int32_t result = direct_map(out, size, prot, flags, physical, alignment);
    direct_map_what = saved;
    return result;
}

static int32_t direct_unmap(void *address, uint64_t size)
{
    BbSwitchPs4Mem *m = active_memory;
    if (!m) return NO_MEMORY;
    if (!address || ((uintptr_t)address & (PAGE - 1)) ||
        !size || (size & (PAGE - 1))) return INVALID;
    pthread_mutex_lock(&m->lock);
    int32_t result = INVALID;
    int unmapped_prot = 0;
    for (int i = 0; i < MAX_REGIONS; ++i) {
        Region *r = &m->regions[i];
        if (r->used && r->start == (uintptr_t)address &&
            r->end - r->start == size) {
            if (r->kind == REGION_FLEX) memset((void *)r->start, 0, size);
            regions_changed(m);
            unmapped_prot = r->prot;
            r->used = 0;
            result = 0;
            break;
        }
    }
    pthread_mutex_unlock(&m->lock);
    if (!result) gpu_notify(gpu_unmap_hook, (uintptr_t)address, size, unmapped_prot);
    return result;
}

static int32_t direct_release(uint64_t start, uint64_t size)
{
    BbSwitchPs4Mem *m = active_memory;
    if (!m) return NO_MEMORY;
    if (start % PAGE || size % PAGE) return INVALID;
    if (!size) return 0;
    pthread_mutex_lock(&m->lock);
    for (int i = 0; i < MAX_BLOCKS; ++i) {
        DirectBlock *b = &m->blocks[i];
        if (!b->used || b->phys != start || b->bytes != size) continue;
        bool was_mapped = false;
        for (int j = 0; j < MAX_REGIONS; ++j) {
            Region *r = &m->regions[j];
            if (r->used && r->kind == REGION_DIRECT &&
                r->phys < start + size && start < r->phys + (r->end - r->start)) {
                was_mapped = true;
                r->used = 0;
                regions_changed(m);
            }
        }
        memset((void *)(m->direct_base + start), 0, size);
        b->used = 0;
        pthread_mutex_unlock(&m->lock);
        // The identity view puts every alias of this block at direct_base + start.
        if (was_mapped) gpu_notify(gpu_unmap_hook, m->direct_base + start, size, 0);
        return 0;
    }
    pthread_mutex_unlock(&m->lock);
    return INVALID;
}

static int32_t map_flexible_inner(void **inout, uint64_t size, int prot, int flags);

static int32_t map_flexible(void **inout, uint64_t size, int prot, int flags)
{
    const void *in_addr = inout ? *inout : NULL;
    const int32_t result = map_flexible_inner(inout, size, prot, flags);
    if (result || size > (UINT64_C(1) << 20))
        diag_map(active_memory, "MapFlexibleMemory", in_addr, inout != NULL, size, prot, flags,
                 0, 0, result, inout);
    return result;
}

static int32_t map_flexible_inner(void **inout, uint64_t size, int prot, int flags)
{
    BbSwitchPs4Mem *m = active_memory;
    if (!m) return NO_MEMORY;
    if (!inout || !size || size % PAGE ||
        (prot & ~0x37) || (flags & ~(MAP_FIXED_FLAG | MAP_NO_OVERWRITE)))
        return INVALID;
    if (size > m->flex_bytes) {
        note(m, "PS4 flexible-memory compact span exhausted (64 MiB maximum in v25)\n");
        return NO_MEMORY;
    }
    pthread_mutex_lock(&m->lock);
    uintptr_t address = 0;
    if (flags & MAP_FIXED_FLAG) {
        address = (uintptr_t)*inout;
        if ((address & (PAGE - 1)) ||
            !inside(address, size, m->flex_base, m->flex_bytes)) {
            pthread_mutex_unlock(&m->lock);
            note(m, "PS4 flexible-memory alias refused: fixed address is outside heap flexible view\n");
            return NO_MEMORY;
        }
        if (overlap_region(m, address, address + size, 1) >= 0) {
            pthread_mutex_unlock(&m->lock);
            return NO_MEMORY;
        }
    } else {
        for (uint64_t offset = 0; offset <= m->flex_bytes - size;
             offset += PAGE) {
            uintptr_t candidate = m->flex_base + offset;
            if (overlap_region(m, candidate, candidate + size, 0) < 0) {
                address = candidate;
                break;
            }
        }
        if (!address) {
            pthread_mutex_unlock(&m->lock);
            note(m, "PS4 flexible-memory compact span exhausted (64 MiB maximum in v25)\n");
            return NO_MEMORY;
        }
    }
    int32_t result = put_region(m, address, size, 0,
                                 REGION_FLEX, prot, 0, flags);
    if (!result) {
        memset((void *)address, 0, size);
        *inout = (void *)address;
    }
    pthread_mutex_unlock(&m->lock);
    if (!result) gpu_notify(gpu_map_hook, address, size, prot);
    return result;
}

static int32_t map_flexible_named(void **inout, uint64_t size, int prot,
                                  int flags, const char *name)
{
    (void)name;
    return map_flexible(inout, size, prot, flags);
}

static int32_t reserve_range(void **inout, uint64_t size, int flags,
                             uint64_t alignment)
{
    BbSwitchPs4Mem *m = active_memory;
    if (!m) return NO_MEMORY;
    if (!alignment) alignment = PAGE;
    if (!inout || !size || size % PAGE ||
        !valid_alignment(alignment, m->direct_bytes) ||
        (flags & ~MAP_FIXED_FLAG))
        return INVALID;
    pthread_mutex_lock(&m->lock);
    uintptr_t address = 0;
    if (flags & MAP_FIXED_FLAG) {
        address = (uintptr_t)*inout;
        if (address % alignment ||
            !inside(address, size, m->direct_base,
                    m->direct_bytes + m->flex_bytes) ||
            overlap_region(m, address, address + size, 0) >= 0) {
            pthread_mutex_unlock(&m->lock);
            return NO_MEMORY;
        }
    } else {
        const uintptr_t end = m->direct_base + m->direct_bytes + m->flex_bytes;
        for (uintptr_t at = align_up(m->direct_base, alignment);
             at <= end && size <= end - at; at += alignment) {
            if (overlap_region(m, at, at + size, 0) < 0) {
                address = at;
                break;
            }
        }
        if (!address) {
            pthread_mutex_unlock(&m->lock);
            return NO_MEMORY;
        }
    }
    const int32_t result = put_region(m, address, size, 0,
                                      REGION_RESERVED, 0, 0, flags);
    if (!result) *inout = (void *)address;
    pthread_mutex_unlock(&m->lock);
    return result;
}

static int compare_region_start(const void *a, const void *b)
{
    uintptr_t left = (*(const Region *const *)a)->start;
    uintptr_t right = (*(const Region *const *)b)->start;
    return left < right ? -1 : left > right;
}

static void refresh_mapped_order(BbSwitchPs4Mem *m)
{
    if (m->mapped_order_stale) {
        m->mapped_count = 0;
        for (size_t i = 0; i < MAX_REGIONS; ++i) {
            const Region *r = &m->regions[i];
            if (r->used && r->kind != REGION_RESERVED)
                m->mapped_by_address[m->mapped_count++] = r;
        }
        qsort(m->mapped_by_address, m->mapped_count, sizeof(m->mapped_by_address[0]),
              compare_region_start);
        m->mapped_order_stale = false;
    }
}

void bb_ps4mem_gpu_pin(BbSwitchPs4Mem *m)
{
    pthread_mutex_lock(&m->lock);
}

void bb_ps4mem_gpu_unpin(BbSwitchPs4Mem *m)
{
    pthread_mutex_unlock(&m->lock);
}

static void *ps4mem_span_pinned_impl(BbSwitchPs4Mem *m, uintptr_t address,
                                     size_t bytes, unsigned access, unsigned read_prot_mask)
{
    if (!m || !access || (access & ~3u) || !inside(address, bytes, m->arena, m->arena_bytes))
        return NULL;
    refresh_mapped_order(m);
    const uintptr_t end = address + bytes;
    uintptr_t next = address;
    for (size_t i = 0; i < m->mapped_count; ++i) {
        const Region *r = m->mapped_by_address[i];
        if (r->end <= next) continue;
        if (r->start > next ||
            ((access & 1) && !(r->prot & read_prot_mask)) ||
            ((access & 2) && !(r->prot & 0x22))) return NULL;
        if (r->end >= end) return (void *)address;
        next = r->end;
    }
    return NULL;
}

void *bb_ps4mem_gpu_span_pinned(BbSwitchPs4Mem *m, uintptr_t address,
                                size_t bytes, unsigned access)
{
    return ps4mem_span_pinned_impl(m, address, bytes, access, 0x11u);
}

// v32: AJM audio batch/input buffers in Spider-Man live in "Sound virtual alloc" (prot=0x2, CPU
// write-only in guest metadata but backed by RW host memory). Allow prot & (0x11 | 0x02) for reads
// strictly via this AJM-only helper without weakening unrelated GPU/HLE memory checks.
void *bb_ps4mem_span_pinned_allow_wo(BbSwitchPs4Mem *m, uintptr_t address,
                                     size_t bytes, unsigned access)
{
    return ps4mem_span_pinned_impl(m, address, bytes, access, 0x11u | 0x02u);
}

static int32_t query_protection(const void *address, void **start, void **end,
                                uint32_t *protection)
{
    BbSwitchPs4Mem *m = active_memory;
    if (!m) return NO_MEMORY;
    if ((start && !inside((uintptr_t)start, sizeof(*start), m->arena, m->arena_bytes)) ||
        (end && !inside((uintptr_t)end, sizeof(*end), m->arena, m->arena_bytes)) ||
        (protection && !inside((uintptr_t)protection, sizeof(*protection), m->arena, m->arena_bytes)))
        return (int32_t)UINT32_C(0x8002000e); // EFAULT

    pthread_mutex_lock(&m->lock);
    refresh_mapped_order(m);

    const Region *const *mapped = m->mapped_by_address;
    uintptr_t at = (uintptr_t)address;
    int32_t result = ACCESS;
    for (size_t i = 0; i < m->mapped_count; ++i) {
        if (at < mapped[i]->start) break;
        if (at >= mapped[i]->end) continue;
        uint32_t prot = (uint32_t)mapped[i]->prot;
        size_t first = i, last = i;
        while (first && mapped[first-1]->end == mapped[first]->start &&
               mapped[first-1]->prot == mapped[i]->prot) --first;
        while (last + 1 < m->mapped_count && mapped[last]->end == mapped[last+1]->start &&
               mapped[last+1]->prot == mapped[i]->prot) ++last;
        if (start) memcpy(start, &mapped[first]->start, sizeof(*start));
        if (end) memcpy(end, &mapped[last]->end, sizeof(*end));
        if (protection) memcpy(protection, &prot, sizeof(*protection));
        result = 0;
        break;
    }
    pthread_mutex_unlock(&m->lock);
    return result;
}

static int32_t virtual_query(const void *address, int flags,
                             BbSwitchPs4VirtualQuery *info, uint64_t info_size)
{
    BbSwitchPs4Mem *m = active_memory;
    if (!m) return NO_MEMORY;
    if (!info || info_size != sizeof(*info)) return INVALID;
    pthread_mutex_lock(&m->lock);
    const Region *chosen = NULL;
    for (int i = 0; i < MAX_REGIONS; ++i) {
        Region *r = &m->regions[i];
        if (!r->used) continue;
        if ((uintptr_t)address >= r->start && (uintptr_t)address < r->end) {
            chosen = r;
            break;
        }
        if ((flags & 1) && r->start > (uintptr_t)address &&
            (!chosen || r->start < chosen->start))
            chosen = r;
    }
    if (!chosen) {
        pthread_mutex_unlock(&m->lock);
        return ACCESS;
    }
    memset(info, 0, sizeof(*info));
    info->start = chosen->start;
    info->end = chosen->end;
    info->offset = chosen->kind == REGION_DIRECT ? chosen->phys : 0;
    info->protection = chosen->prot;
    info->memory_type = chosen->type;
    info->flags = (chosen->kind == REGION_FLEX ? 1u : 0) |
                  (chosen->kind == REGION_DIRECT ? 2u : 0) |
                  (chosen->kind != REGION_RESERVED ? 16u : 0);
    const char *name = chosen->kind == REGION_RESERVED ? "reserved" :
                       chosen->kind == REGION_DIRECT ? "direct" : "flexible";
    memcpy(info->name, name, strlen(name) + 1);
    pthread_mutex_unlock(&m->lock);
    return 0;
}

static int32_t direct_memory_type(uint64_t phys, int *type,
                                   void **start, void **end)
{
    BbSwitchPs4Mem *m = active_memory;
    if (!m) return NO_MEMORY;
    pthread_mutex_lock(&m->lock);
    for (int i = 0; i < MAX_BLOCKS; ++i) {
        DirectBlock *b = &m->blocks[i];
        if (b->used && phys >= b->phys && phys - b->phys < b->bytes) {
            if (type) *type = b->type;
            if (start) *start = (void *)(uintptr_t)b->phys;
            if (end) *end = (void *)(uintptr_t)(b->phys + b->bytes);
            pthread_mutex_unlock(&m->lock);
            return 0;
        }
    }
    pthread_mutex_unlock(&m->lock);
    return ACCESS;
}

// The renderer asks this for every guest write it notes (runtime_memory_note_write); the last
// few answers are kept per thread until a region changes. 16: the draw recording thread binds
// buffers from many mappings, and a miss scans the table.
enum { QUERY_CACHE = 16 };
static _Thread_local struct {
    const BbSwitchPs4Mem *m;
    uint64_t generation;
    unsigned next;
    BbSwitchPs4VirtualQuery q[QUERY_CACHE];
} recent;

int bb_switch_ps4mem_query(BbSwitchPs4Mem *m, uintptr_t address, BbSwitchPs4VirtualQuery *out)
{
    if (!m || !out) return -1;
    if (recent.m == m && recent.generation == __atomic_load_n(&m->generation, __ATOMIC_ACQUIRE))
        for (int i = 0; i < QUERY_CACHE; ++i)
            if (address >= recent.q[i].start && address < recent.q[i].end) {
                *out = recent.q[i];
                return 0;
            }
    pthread_mutex_lock(&m->lock);
    if (recent.m != m || recent.generation != m->generation) {
        memset(&recent, 0, sizeof(recent));
        recent.m = m;
        recent.generation = m->generation;
    }
    int found = -1;
    for (int i = 0; i < MAX_REGIONS; ++i) {
        const Region *r = &m->regions[i];
        if (!r->used || address < r->start || address >= r->end) continue;
        memset(out, 0, sizeof(*out));
        out->start = r->start;
        out->end = r->end;
        out->offset = r->kind == REGION_DIRECT ? r->phys : 0;
        out->protection = r->prot;
        out->memory_type = r->type;
        out->flags = (r->kind == REGION_FLEX ? 1u : 0) | (r->kind == REGION_DIRECT ? 2u : 0) |
                     (r->kind != REGION_RESERVED ? 16u : 0);
        recent.q[recent.next++ % QUERY_CACHE] = *out;
        found = 0;
        break;
    }
    pthread_mutex_unlock(&m->lock);
    return found;
}

uintptr_t bb_switch_ps4mem_direct_base(BbSwitchPs4Mem *m)
{
    return m ? m->direct_base : 0;
}

int bb_switch_ps4mem_pool(BbSwitchPs4Mem *m, uintptr_t *base, uint64_t *bytes)
{
    if (!m || !base || !bytes || m->flex_base != m->direct_base + m->direct_bytes) return -1;
    *base = m->direct_base;
    *bytes = (uint64_t)m->direct_bytes + m->flex_bytes;
    return 0;
}

void bb_switch_ps4mem_set_gpu_hooks(BbSwitchPs4Mem *m, BbSwitchPs4GpuHook map,
                                    BbSwitchPs4GpuHook unmap)
{
    if (!m) return;
    gpu_map_hook = map;
    gpu_unmap_hook = unmap;
    if (!map) return;
    // Replay GPU-visible mappings made before the renderer started (snapshot, then call).
    uintptr_t (*spans)[2] = calloc(MAX_REGIONS, sizeof(*spans));
    if (!spans) return;
    int count = 0;
    pthread_mutex_lock(&m->lock);
    for (int i = 0; i < MAX_REGIONS; ++i) {
        const Region *r = &m->regions[i];
        if (r->used && r->kind != REGION_RESERVED) {
            spans[count][0] = r->start;
            spans[count][1] = r->end - r->start;
            ++count;
        }
    }
    pthread_mutex_unlock(&m->lock);
    for (int i = 0; i < count; ++i) map(spans[i][0], spans[i][1]);
    free(spans);
}

typedef struct {
    void *start;
    uint64_t offset;
    uint64_t length;
    int8_t protection;
    int8_t type;
    int16_t reserved;
    int32_t operation;
} Ps4BatchMapEntry;
_Static_assert(sizeof(Ps4BatchMapEntry) == 32, "PS4 BatchMapEntry must be 32 bytes");

extern bool sm_mem_hooks_is_premapped_va(uintptr_t va, uint64_t bytes) __attribute__((weak));

static int32_t batch_map_flags(Ps4BatchMapEntry *entries, int32_t count,
                               int32_t *out_count, int32_t flags)
{
    int32_t result = 0;
    int32_t processed = 0;
    for (int32_t i = 0; i < count; ++i, ++processed) {
        if (!entries || entries[i].length == 0 ||
            entries[i].operation < 0 || entries[i].operation > 4) {
            result = INVALID;
            break;
        }
        Ps4BatchMapEntry *e = &entries[i];
        switch (e->operation) {
        case 0: // MAP_DIRECT
            if (sm_mem_hooks_is_premapped_va &&
                sm_mem_hooks_is_premapped_va((uintptr_t)e->start, e->length)) {
                result = 0;
                break;
            }
            result = direct_map_named(&e->start, e->length, (int)(uint8_t)e->protection,
                                      flags, (int64_t)e->offset, 0, "batch");
            break;
        case 1: // UNMAP
            if (sm_mem_hooks_is_premapped_va &&
                sm_mem_hooks_is_premapped_va((uintptr_t)e->start, e->length)) {
                result = 0;
                break;
            }
            result = direct_unmap(e->start, e->length);
            break;
        case 2: // PROTECT (flat writable guest heap; update tracked prot if present)
            if (active_memory) {
                pthread_mutex_lock(&active_memory->lock);
                for (int r = 0; r < MAX_REGIONS; ++r) {
                    Region *reg = &active_memory->regions[r];
                    if (reg->used && reg->start == (uintptr_t)e->start &&
                        reg->end - reg->start == e->length) {
                        reg->prot = (int)(uint8_t)e->protection;
                        break;
                    }
                }
                pthread_mutex_unlock(&active_memory->lock);
            }
            result = 0;
            break;
        case 3: // MAP_FLEXIBLE
            result = map_flexible_named(&e->start, e->length, (int)(uint8_t)e->protection,
                                        flags, "batch");
            break;
        case 4: // TYPE_PROTECT
            if (active_memory) {
                pthread_mutex_lock(&active_memory->lock);
                for (int r = 0; r < MAX_REGIONS; ++r) {
                    Region *reg = &active_memory->regions[r];
                    if (reg->used && reg->start == (uintptr_t)e->start &&
                        reg->end - reg->start == e->length) {
                        reg->prot = (int)(uint8_t)e->protection;
                        reg->type = (int)(uint8_t)e->type;
                        break;
                    }
                }
                pthread_mutex_unlock(&active_memory->lock);
            }
            result = 0;
            break;
        default:
            result = INVALID;
            break;
        }
        if (result != 0) break;
    }
    if (out_count) *out_count = processed;
    return result;
}

static int32_t batch_map(Ps4BatchMapEntry *entries, int32_t count, int32_t *out_count)
{
    static uint32_t bm_logged = 0;
    const int32_t result = batch_map_flags(entries, count, out_count, MAP_FIXED_FLAG);
    if (active_memory && (result != 0 || __atomic_fetch_add(&bm_logged, 1, __ATOMIC_RELAXED) < 5u)) {
        char message[200];
        snprintf(message, sizeof(message),
                 "v7 sceKernelBatchMap: entries=%p count=%d flags=%#x (fixed) ret=%#x processed=%d\n",
                 (void *)entries, count, (unsigned)MAP_FIXED_FLAG, (unsigned)result,
                 out_count ? *out_count : -1);
        note(active_memory, message);
    }
    return result;
}

uintptr_t bb_switch_ps4mem_resolve(const char *nid, int is_data, void *context)
{
    if (!nid || is_data || !context || context != active_memory) return 0;
#define NID(key, target) if (bb_nid_eq(nid, key)) return (uintptr_t)(target)
    NID("pO96TwzOm5E#p#J", direct_size);
    NID("rTXw65xmLIA#p#J", direct_allocate);
    NID("L-Q3LEjIbgA#p#J", direct_map);
    NID("MBuItvba6z8#p#J", direct_release);
    NID("cQke9UuBQOk#p#J", direct_unmap);
    NID("IWIBBdTHit4#p#J", map_flexible);
    NID("mL8NDH86iQI#p#J", map_flexible_named);
    NID("teiItL2boFw#p#J", direct_unmap);
    NID("7oxv3PPCumo#p#J", reserve_range);
    NID("rVjRvHJ0X6c#p#J", virtual_query);
    NID("WFcfL2lzido#p#J", query_protection);
    NID("BC+OG5m9+bw#p#J", direct_memory_type);
    NID("2SKEx6bSq-4#p#J", batch_map);
    NID("sceKernelBatchMap", batch_map);
    NID("sceKernelGetDirectMemorySize", direct_size);
    NID("sceKernelAllocateDirectMemory", direct_allocate);
    NID("sceKernelMapDirectMemory", direct_map);
    NID("sceKernelMapNamedDirectMemory", direct_map_named);
    NID("sceKernelReleaseDirectMemory", direct_release);
    NID("sceKernelMunmap", direct_unmap);
    NID("sceKernelMapFlexibleMemory", map_flexible);
    NID("sceKernelMapNamedFlexibleMemory", map_flexible_named);
    NID("sceKernelReleaseFlexibleMemory", direct_unmap);
    NID("sceKernelReserveVirtualRange", reserve_range);
    NID("sceKernelVirtualQuery", virtual_query);
    NID("sceKernelQueryMemoryProtection", query_protection);
    NID("sceKernelGetDirectMemoryType", direct_memory_type);
#undef NID
    return 0;
}

// --- v8 Spider-Man MemPlatform native hook helpers ---
uintptr_t bb_switch_ps4mem_active_direct_base(void)
{
    return active_memory ? active_memory->direct_base : 0;
}

uint64_t bb_switch_ps4mem_direct_size(void)
{
    return direct_size();
}

int32_t bb_switch_ps4mem_direct_allocate(int64_t low, int64_t high, uint64_t size,
                                         uint64_t alignment, int type, int64_t *out)
{
    return direct_allocate(low, high, size, alignment, type, out);
}

int32_t bb_switch_ps4mem_direct_map(void **out, uint64_t size, int prot, int flags,
                                    int64_t physical, uint64_t alignment)
{
    return direct_map(out, size, prot, flags, physical, alignment);
}

int32_t bb_switch_ps4mem_direct_release(uint64_t start, uint64_t size)
{
    return direct_release(start, size);
}

int32_t bb_switch_ps4mem_virtual_query_active(uintptr_t address, BbSwitchPs4VirtualQuery *out)
{
    return virtual_query((const void *)address, 0, out, sizeof(*out));
}

// v20 telemetry: flexible memory mapped now and its peak.
static uint64_t flex_peak_bytes;

void bb_switch_ps4mem_flex_usage(uint64_t *current, uint64_t *peak, uint64_t *total)
{
    BbSwitchPs4Mem *m = active_memory;
    uint64_t now = 0;
    if (m) {
        pthread_mutex_lock(&m->lock);
        for (int i = 0; i < MAX_REGIONS; ++i) {
            const Region *r = &m->regions[i];
            if (r->used && r->kind == REGION_FLEX) now += r->end - r->start;
        }
        if (now > flex_peak_bytes) flex_peak_bytes = now;
        pthread_mutex_unlock(&m->lock);
    }
    if (current) *current = now;
    if (peak) *peak = flex_peak_bytes;
    if (total) *total = m ? m->flex_bytes : 0;
}
