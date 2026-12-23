// SPDX-License-Identifier: GPL-2.0-or-later
// Native host hooks for Insomniac's MemPlatform virtual-address and physical-page
// allocator in Marvel's Spider-Man (PS4, CUSA11995 1.19).
//
// Port made by CATLANTERN with Grok Bot
//
// Why this exists (v8 + v9):
// 1. Insomniac's engine normally assigns fixed virtual addresses starting at
//    0x1000000000 + slot * 2 GiB (in 0x1694ed0 and 0x1695230) and passes them as
//    hints to sceKernelMapDirectMemory(..., flags = 0) inside 0x1694f40 while
//    discarding *out_addr. On Switch 2 (Horizon OS), bb_switch_ps4mem exposes a
//    single identity-mapped direct-memory arena (direct_base + phys), and bbgpu
//    translates GPU addresses strictly inside that identity arena.
// 2. TextureMemAlloc::Init (0x12e4940) allocates a 2x virtual range ("Texture storage")
//    plus a 1x physical page pool ("TextureAlloc" via 0x16953e0) and dynamically
//    remaps 16 KiB pages via sceKernelBatchMap (0x1695530 / 0x1695620). On Switch 2,
//    Horizon OS does not allow arbitrary VA!=identity remapping, so in v9 we:
//    - v10: BB_PS4MEM_DIRECT_BYTES = 5248 MiB so the whole arena is exactly 6 GiB (bbgpu limit).
//    - Cap non-Texture growable virtual reservations >512 MiB to 512 MiB (e.g.
//      0x1633250's 1024 MiB range that commits 1 MiB) so AssetHeap (600) + Growable
//      (512) + CommitIABufferAllocator (586) all fit inside GPU Window 1 (2048..4096 MiB).
//    - Set Insomniac's built-in TextureAlloc page-count override at image+0x5598314
//      to 32768 pages (512 MiB phys -> 1024 MiB 2x virtual "Texture storage"), which
//      fits 100% inside GPU Window 2 (4096..5120 MiB, direct 5248 MiB in v10) with zero window crossings.
//    - Pre-map the entire "Texture storage" range once as a contiguous identity GPU
//      direct region, reuse its backing in 0x16953e0 ("TextureAlloc"), and serve
//      0x1695530 / 0x1695620 in O(1) without fragmenting MAX_REGIONS (4096).

#include <cpu/bbcpu.h>
#include "bb_switch_ps4mem.h"

#include <inttypes.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum {
    SM_OFF_ALLOC_VIRTUAL_RANGE = 0x1694ed0, SM_SIZE_ALLOC_VIRTUAL_RANGE = 58,
    SM_OFF_FREE_VIRTUAL_RANGE  = 0x1694f10, SM_SIZE_FREE_VIRTUAL_RANGE  = 37,
    SM_OFF_ALLOC_AND_MAP_AT    = 0x1694f40, SM_SIZE_ALLOC_AND_MAP_AT    = 666,
    SM_OFF_ALLOC_DIRECT_VA     = 0x1695230, SM_SIZE_ALLOC_DIRECT_VA     = 147,
    SM_OFF_FREE_DIRECT_VA      = 0x16952d0, SM_SIZE_FREE_DIRECT_VA      = 268,
    SM_OFF_ALLOC_PHYS_PAGES    = 0x16953e0, SM_SIZE_ALLOC_PHYS_PAGES    = 332,
    SM_OFF_BATCH_MAP_PAGES     = 0x1695530, SM_SIZE_BATCH_MAP_PAGES     = 235,
    SM_OFF_BATCH_UNMAP_PAGES   = 0x1695620, SM_SIZE_BATCH_UNMAP_PAGES   = 239,
    SM_OFF_TEX_PAGES_OVERRIDE  = 0x5598314,
};

#define SM_PAGE_16K           UINT64_C(0x4000)
#define SM_ALIGN_2M           UINT64_C(0x200000)
#define SM_MAX_RANGES         256
#define SM_GROWABLE_TRIGGER_BYTES (UINT64_C(512) << 20)
#define SM_GROWABLE_CAP_BYTES     (UINT64_C(64) << 20)
// v17: 36864 * 16 KiB = 576 MiB physical -> 2x = 1152 MiB virtual "Texture storage"
// Fits 100% inside GPU Window 2 (4096..5248 MiB = 1152 MiB) with zero window crossings.
#define SM_TEX_PHYS_PAGES     UINT32_C(36864)
#define SM_OFF_TEX_ALLOC_OBJ  UINT64_C(0x525f6c0)
#define SM_OFF_TEX_TOTAL_PGS  UINT64_C(0x4d0)
#define SM_OFF_TEX_USED_PGS   UINT64_C(0x4d4)
#define SM_OFF_TEX_COND       UINT64_C(0x500)
#define SM_OFF_TEX_PENDING    UINT64_C(0x508)

typedef struct {
    uintptr_t base;
    uint64_t  size;
    int64_t   phys;
    bool      used;
    bool      premapped;
} SmReservedRange;

static uint64_t g_image_base;
static void (*g_report)(const char *format, ...);
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static SmReservedRange g_ranges[SM_MAX_RANGES];
static uint64_t g_fallback_slot = 0x100;

// Identity-backed Texture storage and Sound virtual alloc tracking
static uintptr_t g_tex_base;
static uint64_t  g_tex_size;
static int64_t   g_tex_phys;
static uint64_t  g_tex_map_calls;
static uint64_t  g_tex_unmap_calls;

static uintptr_t g_sound_base;
static uint64_t  g_sound_size;
static int64_t   g_sound_phys;

static const char *safe_name(uint64_t guest_ptr)
{
    if (!guest_ptr || !g_image_base) return "<null>";
    if (guest_ptr >= g_image_base && guest_ptr < g_image_base + UINT64_C(0x5fb6000)) {
        const char *s = (const char *)(uintptr_t)guest_ptr;
        if ((unsigned char)s[0] >= 0x20 && (unsigned char)s[0] < 0x7f) return s;
    }
    return "<ptr>";
}

static void mem_type_to_ps4(uint32_t mem_type, int *out_prot, int *out_dmem_type)
{
    // Exact tables from eboot.elf @ 0x2d473ac (prot) and 0x2d473bc (dmem_type)
    static const int k_prot[4]      = { 0x02, 0x11, 0x32, 0x32 };
    static const int k_dmem_type[4] = { 0,    0xa,  0,    3    };
    if (mem_type <= 3) {
        *out_prot = k_prot[mem_type];
        *out_dmem_type = k_dmem_type[mem_type];
    } else {
        *out_prot = 0x11;
        *out_dmem_type = 0xa;
    }
}

static uint64_t pick_align(uint64_t page_size, uint64_t total_bytes)
{
    uint64_t a = page_size;
    if (a < SM_PAGE_16K || (a & (a - 1)) != 0) a = SM_PAGE_16K;
    if (total_bytes >= SM_ALIGN_2M && a < SM_ALIGN_2M) a = SM_ALIGN_2M;
    return a;
}

static void apply_tex_pages_override(const char *when)
{
    if (!g_image_base) return;
    volatile uint32_t *slot = (volatile uint32_t *)(uintptr_t)(g_image_base + SM_OFF_TEX_PAGES_OVERRIDE);
    const uint32_t prev = *slot;
    if (prev != SM_TEX_PHYS_PAGES) {
        *slot = SM_TEX_PHYS_PAGES;
        if (g_report) {
            g_report("SM_V12_ALLOC: Set TextureAlloc override [image+0x5598314] %u -> %u pages (%u MiB phys / %u MiB virt) (%s)\n",
                     prev, (unsigned)SM_TEX_PHYS_PAGES,
                     (unsigned)((SM_TEX_PHYS_PAGES * SM_PAGE_16K) >> 20),
                     (unsigned)((SM_TEX_PHYS_PAGES * 2u * SM_PAGE_16K) >> 20), when);
        }
    }
}

static bool find_reserved_containing(uintptr_t va, uint64_t bytes, int64_t *out_phys)
{
    bool found = false;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < SM_MAX_RANGES; ++i) {
        if (!g_ranges[i].used) continue;
        const uintptr_t start = g_ranges[i].base;
        const uint64_t  span  = g_ranges[i].size;
        if (va >= start && bytes <= span && (uint64_t)(va - start) <= span - bytes) {
            *out_phys = g_ranges[i].phys + (int64_t)(va - start);
            found = true;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return found;
}

static bool inside_range(uintptr_t base, uint64_t size, uint64_t va, uint64_t bytes)
{
    if (!base || !size || !bytes) return false;
    if (va < (uint64_t)base) return false;
    if (bytes > size) return false;
    return (va - (uint64_t)base) <= (size - bytes);
}

static bool inside_tex_storage(uint64_t va, uint64_t bytes)
{
    return inside_range(__atomic_load_n(&g_tex_base, __ATOMIC_ACQUIRE),
                        __atomic_load_n(&g_tex_size, __ATOMIC_ACQUIRE), va, bytes);
}

bool sm_mem_hooks_is_premapped_va(uintptr_t va, uint64_t bytes)
{
    if (inside_tex_storage((uint64_t)va, bytes)) return true;
    return inside_range(__atomic_load_n(&g_sound_base, __ATOMIC_ACQUIRE),
                        __atomic_load_n(&g_sound_size, __ATOMIC_ACQUIRE),
                        (uint64_t)va, bytes);
}

// Hook for 0x1694ed0: Mem_AllocVirtualRange(page_size, page_count, [mem_type], [name])
static uint64_t sm_hook_alloc_virtual_range(uint64_t page_size, uint64_t page_count,
                                            uint64_t mem_type_arg, uint64_t name_ptr)
{
    if (!page_size || !page_count) return 0;
    if (page_count > UINT64_MAX / page_size) return 0;
    const char *name = safe_name(name_ptr);
    const bool is_tex_storage = (strcmp(name, "Texture storage") == 0);
    const bool is_sound_storage = (strcmp(name, "Sound virtual alloc") == 0);

    // Reinforce TextureAlloc override right before TextureMemAlloc::Init runs
    if (strcmp(name, "RenderAlloc") == 0) {
        apply_tex_pages_override("before TextureMemAlloc");
    }

    const uint64_t requested_bytes = page_size * page_count;
    uint64_t alloc_bytes = requested_bytes;
    bool capped = false;
    // Cap huge non-Texture/non-Sound growable virtual ranges (>512 MiB, e.g. 0x1633250's
    // 1024 MiB reservation that commits 1 MiB) to 64 MiB so Sound virtual alloc (512 MiB)
    // fits full-size inside GPU Window 1 alongside AssetHeap + CommitIABufferAllocator + Physics.
    if (!is_tex_storage && !is_sound_storage && alloc_bytes > SM_GROWABLE_TRIGGER_BYTES) {
        alloc_bytes = SM_GROWABLE_CAP_BYTES;
        capped = true;
    }

    const uint64_t dmem_size = bb_switch_ps4mem_direct_size();
    const uintptr_t direct_base = bb_switch_ps4mem_active_direct_base();
    const uint64_t align = pick_align(page_size, alloc_bytes);
    int prot = 0x02, dmem_type = 0;
    mem_type_to_ps4((uint32_t)mem_type_arg, &prot, &dmem_type);

    int64_t phys = 0;
    const int32_t ret = bb_switch_ps4mem_direct_allocate(
        0, (int64_t)dmem_size, alloc_bytes, align, dmem_type, &phys);
    if (ret == 0 && direct_base) {
        const uintptr_t base = direct_base + (uintptr_t)phys;
        bool premapped = false;

        if (is_tex_storage || is_sound_storage) {
            void *out = (void *)base;
            const int32_t mret = bb_switch_ps4mem_direct_map(
                &out, alloc_bytes, prot, 0, phys, align);
            if (mret == 0) {
                premapped = true;
                if (is_tex_storage) {
                    __atomic_store_n(&g_tex_size, alloc_bytes, __ATOMIC_RELEASE);
                    __atomic_store_n(&g_tex_base, base, __ATOMIC_RELEASE);
                    g_tex_phys = phys;
                } else {
                    __atomic_store_n(&g_sound_size, alloc_bytes, __ATOMIC_RELEASE);
                    __atomic_store_n(&g_sound_base, base, __ATOMIC_RELEASE);
                    g_sound_phys = phys;
                }
            } else if (g_report) {
                g_report("SM_V12_ALLOC: ERR %s pre-map failed ret=%#x\n", name, (unsigned)mret);
            }
        }

        bool stored = false;
        pthread_mutex_lock(&g_lock);
        for (int i = 0; i < SM_MAX_RANGES; ++i) {
            if (!g_ranges[i].used) {
                g_ranges[i] = (SmReservedRange){ base, alloc_bytes, phys, true, premapped };
                stored = true;
                break;
            }
        }
        pthread_mutex_unlock(&g_lock);

        if (g_report) {
            g_report("SM_V12_ALLOC: Mem_AllocVirtualRange(page=%#" PRIx64 " count=%" PRIu64
                     " req=%" PRIu64 " MiB alloc=%" PRIu64 " MiB%s align=%#" PRIx64
                     " name=%s) -> identity=%#" PRIxPTR " (phys=%#" PRIx64 " stored=%d premapped=%d)\n",
                     page_size, page_count, requested_bytes >> 20, alloc_bytes >> 20,
                     capped ? " CAPPED" : "", align, name,
                     base, (uint64_t)phys, (int)stored, (int)premapped);
        }
        return (uint64_t)base;
    }

    // Fallback for huge sparse virtual ranges if arena is genuinely full
    pthread_mutex_lock(&g_lock);
    const uint64_t slots = (requested_bytes + UINT64_C(0x7fffffff)) >> 31;
    const uint64_t slot = g_fallback_slot;
    g_fallback_slot += slots ? slots : 1;
    pthread_mutex_unlock(&g_lock);
    const uint64_t fallback_va = UINT64_C(0x1000000000) + (slot << 31);
    if (g_report) {
        g_report("SM_V12_ALLOC: WARN Mem_AllocVirtualRange(page=%#" PRIx64 " count=%" PRIu64
                 " total=%" PRIu64 " MiB name=%s) direct_alloc ret=%#x -> fallback VA=%#" PRIx64 "\n",
                 page_size, page_count, requested_bytes >> 20, name,
                 (unsigned)ret, fallback_va);
    }
    return fallback_va;
}

// Hook for 0x1694f10: Mem_FreeVirtualRange(va)
static uint64_t sm_hook_free_virtual_range(uint64_t va)
{
    int64_t phys = 0;
    uint64_t size = 0;
    bool found = false;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < SM_MAX_RANGES; ++i) {
        if (g_ranges[i].used && g_ranges[i].base == (uintptr_t)va) {
            phys = g_ranges[i].phys;
            size = g_ranges[i].size;
            g_ranges[i].used = false;
            found = true;
            break;
        }
    }
    if ((uintptr_t)va == g_tex_base) {
        __atomic_store_n(&g_tex_base, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&g_tex_size, 0, __ATOMIC_RELEASE);
        g_tex_phys = 0;
    } else if ((uintptr_t)va == g_sound_base) {
        __atomic_store_n(&g_sound_base, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&g_sound_size, 0, __ATOMIC_RELEASE);
        g_sound_phys = 0;
    }
    pthread_mutex_unlock(&g_lock);

    if (found) {
        const int32_t ret = bb_switch_ps4mem_direct_release((uint64_t)phys, size);
        if (g_report) {
            g_report("SM_V12_ALLOC: Mem_FreeVirtualRange(va=%#" PRIx64 ") -> released phys=%#" PRIx64
                     " size=%#" PRIx64 " ret=%#x\n", va, (uint64_t)phys, size, (unsigned)ret);
        }
    } else if (g_report) {
        g_report("SM_V12_ALLOC: Mem_FreeVirtualRange(va=%#" PRIx64 ") -> not in reserved table (noop)\n", va);
    }
    return 1;
}

// Hook for 0x1694f40: Mem_AllocAndMapAt(va, page_size, page_count, mem_type, name) -> bool
static uint64_t sm_hook_alloc_and_map_at(uint64_t va, uint64_t page_size, uint64_t page_count,
                                         uint64_t mem_type_arg, uint64_t name_ptr)
{
    if (!page_size || !page_count) return 0;
    if (page_count > UINT64_MAX / page_size) return 0;
    const uint64_t total_bytes = page_size * page_count;
    int prot = 0x02, dmem_type = 0;
    mem_type_to_ps4((uint32_t)mem_type_arg, &prot, &dmem_type);

    int64_t phys = 0;
    if (find_reserved_containing((uintptr_t)va, total_bytes, &phys)) {
        void *out = (void *)(uintptr_t)va;
        const int32_t ret = bb_switch_ps4mem_direct_map(
            &out, total_bytes, prot, 0, phys, page_size);
        if (g_report) {
            g_report("SM_V12_ALLOC: Mem_AllocAndMapAt(va=%#" PRIx64 " len=%#" PRIx64
                     " prot=%#x type=%u name=%s) -> IDENTITY ret=%#x actual_out=%#" PRIxPTR "\n",
                     va, total_bytes, prot, (unsigned)mem_type_arg, safe_name(name_ptr),
                     (unsigned)ret, (uintptr_t)out);
        }
        return ret == 0 ? 1 : 0;
    }

    // Fallback: va was not inside a pre-reserved identity range
    const uint64_t dmem_size = bb_switch_ps4mem_direct_size();
    const int32_t aret = bb_switch_ps4mem_direct_allocate(
        0, (int64_t)dmem_size, total_bytes, page_size, dmem_type, &phys);
    if (aret != 0) {
        if (g_report) {
            g_report("SM_V12_ALLOC: ERR Mem_AllocAndMapAt UNRESERVED(va=%#" PRIx64 " len=%#" PRIx64
                     " name=%s) alloc ret=%#x\n", va, total_bytes, safe_name(name_ptr), (unsigned)aret);
        }
        return 0;
    }
    void *out = (void *)(uintptr_t)va;
    const int32_t mret = bb_switch_ps4mem_direct_map(
        &out, total_bytes, prot, 0, phys, page_size);
    if (mret != 0) {
        bb_switch_ps4mem_direct_release((uint64_t)phys, total_bytes);
    }
    if (g_report) {
        g_report("SM_V12_ALLOC: WARN Mem_AllocAndMapAt UNRESERVED(requested=%#" PRIx64 " len=%#" PRIx64
                 " name=%s) -> ret=%#x actual_out=%#" PRIxPTR "\n",
                 va, total_bytes, safe_name(name_ptr), (unsigned)mret, (uintptr_t)out);
    }
    return mret == 0 ? 1 : 0;
}

// Hook for 0x1695230: Mem_AllocDirectVA(page_size, page_count, mem_type, name) -> void*
static uint64_t sm_hook_alloc_direct_va(uint64_t page_size, uint64_t page_count,
                                        uint64_t mem_type_arg, uint64_t name_ptr)
{
    if (!page_size || !page_count) return 0;
    if (page_count > UINT64_MAX / page_size) return 0;
    const uint64_t total_bytes = page_size * page_count;
    int prot = 0x02, dmem_type = 0;
    mem_type_to_ps4((uint32_t)mem_type_arg, &prot, &dmem_type);

    const uint64_t dmem_size = bb_switch_ps4mem_direct_size();
    int64_t phys = 0;
    const int32_t aret = bb_switch_ps4mem_direct_allocate(
        0, (int64_t)dmem_size, total_bytes, page_size, dmem_type, &phys);
    if (aret != 0) {
        if (g_report) {
            g_report("SM_V12_ALLOC: ERR Mem_AllocDirectVA(len=%#" PRIx64 " type=%u name=%s) alloc ret=%#x\n",
                     total_bytes, (unsigned)mem_type_arg, safe_name(name_ptr), (unsigned)aret);
        }
        return 0;
    }
    void *out = NULL;
    const int32_t mret = bb_switch_ps4mem_direct_map(
        &out, total_bytes, prot, 0, phys, page_size);
    if (mret != 0) {
        bb_switch_ps4mem_direct_release((uint64_t)phys, total_bytes);
        if (g_report) {
            g_report("SM_V12_ALLOC: ERR Mem_AllocDirectVA(len=%#" PRIx64 " type=%u name=%s) map ret=%#x\n",
                     total_bytes, (unsigned)mem_type_arg, safe_name(name_ptr), (unsigned)mret);
        }
        return 0;
    }
    if (g_report) {
        g_report("SM_V12_ALLOC: Mem_AllocDirectVA(len=%#" PRIx64 " align=%#" PRIx64
                 " prot=%#x type=%u name=%s) -> actual_out=%#" PRIxPTR " (phys=%#" PRIx64 ")\n",
                 total_bytes, page_size, prot, (unsigned)mem_type_arg, safe_name(name_ptr),
                 (uintptr_t)out, (uint64_t)phys);
    }
    return (uint64_t)(uintptr_t)out;
}

// Hook for 0x16952d0: Mem_FreeDirectVA(va) -> bool
static uint64_t sm_hook_free_direct_va(uint64_t va)
{
    BbSwitchPs4VirtualQuery info;
    const int32_t qret = bb_switch_ps4mem_virtual_query_active((uintptr_t)va, &info);
    if (qret != 0) {
        if (g_report) {
            g_report("SM_V12_ALLOC: Mem_FreeDirectVA(va=%#" PRIx64 ") -> virtual_query ret=%#x\n",
                     va, (unsigned)qret);
        }
        return 0;
    }
    const uint64_t size = (uint64_t)(info.end - info.start);
    const int32_t rret = bb_switch_ps4mem_direct_release(info.offset, size);
    if (g_report) {
        g_report("SM_V12_ALLOC: Mem_FreeDirectVA(va=%#" PRIx64 ") -> released phys=%#" PRIx64
                 " size=%#" PRIx64 " ret=%#x\n", va, info.offset, size, (unsigned)rret);
    }
    return rret == 0 ? 1 : 0;
}

// Hook for 0x16953e0: Mem_AllocPhysicalPages(out_pages, page_size, page_count, name) -> bool
static uint64_t sm_hook_alloc_physical_pages(uint64_t out_pages_ptr, uint64_t page_size,
                                             uint64_t page_count, uint64_t name_ptr)
{
    if (!out_pages_ptr || !page_size || !page_count) return 0;
    if (page_count > UINT64_MAX / page_size) return 0;
    const uint64_t total_bytes = page_size * page_count;
    const char *name = safe_name(name_ptr);
    uint64_t *out_pages = (uint64_t *)(uintptr_t)out_pages_ptr;

    // TextureAlloc: reuse our identity-backed & pre-mapped Texture storage range!
    if (strcmp(name, "TextureAlloc") == 0 && g_tex_base && g_tex_size >= total_bytes) {
        for (uint64_t i = 0; i < page_count; ++i) {
            out_pages[i] = (uint64_t)g_tex_phys + i * page_size;
        }
        if (g_report) {
            g_report("SM_V12_ALLOC: Mem_AllocPhysicalPages(name=%s page=%#" PRIx64 " count=%" PRIu64
                     " total=%" PRIu64 " MiB) -> REUSED Texture storage identity backing (phys=%#" PRIx64 ")\n",
                     name, page_size, page_count, total_bytes >> 20, (uint64_t)g_tex_phys);
        }
        return 1;
    }

    const uint64_t dmem_size = bb_switch_ps4mem_direct_size();
    int64_t phys = 0;
    const int32_t aret = bb_switch_ps4mem_direct_allocate(
        0, (int64_t)dmem_size, total_bytes, page_size, 3, &phys);
    if (aret != 0) {
        if (g_report) {
            g_report("SM_V12_ALLOC: ERR Mem_AllocPhysicalPages(name=%s total=%" PRIu64 " MiB) alloc ret=%#x\n",
                     name, total_bytes >> 20, (unsigned)aret);
        }
        return 0;
    }
    for (uint64_t i = 0; i < page_count; ++i) {
        out_pages[i] = (uint64_t)phys + i * page_size;
    }
    if (g_report) {
        g_report("SM_V12_ALLOC: Mem_AllocPhysicalPages(name=%s page=%#" PRIx64 " count=%" PRIu64
                 " total=%" PRIu64 " KiB) -> phys=%#" PRIx64 "\n",
                 name, page_size, page_count, total_bytes >> 10, (uint64_t)phys);
    }
    return 1;
}

// Hook for 0x1695530: Mem_BatchMapPages(va, page_size, count, phys_pages) -> va (or 0 on error)
static uint64_t sm_hook_batch_map_pages(uint64_t va, uint64_t page_size,
                                        uint64_t count, uint64_t phys_pages_ptr)
{
    if (!count) return va;
    if (!va || !page_size || count > UINT64_MAX / page_size) return 0;
    const uint64_t total_bytes = page_size * count;

    if (inside_tex_storage(va, total_bytes)) {
        const uint64_t n = __atomic_add_fetch(&g_tex_map_calls, 1, __ATOMIC_RELAXED);
        if (g_report && (n <= 8 || (n % 500) == 0)) {
            g_report("SM_V12_ALLOC: Mem_BatchMapPages(TEX #%llu va=%#" PRIx64 " pages=%" PRIu64
                     " bytes=%#" PRIx64 ") -> IDENTITY-BACKED OK\n",
                     (unsigned long long)n, va, count, total_bytes);
        }
        return va;
    }

    // Non-Texture caller (e.g. PushBuffer tessellation factor ring): map if identity
    const uintptr_t direct_base = bb_switch_ps4mem_active_direct_base();
    if (phys_pages_ptr && direct_base) {
        const uint64_t *phys_pages = (const uint64_t *)(uintptr_t)phys_pages_ptr;
        if (va == (uint64_t)direct_base + phys_pages[0]) {
            void *out = (void *)(uintptr_t)va;
            const int32_t mret = bb_switch_ps4mem_direct_map(
                &out, total_bytes, 0x32, 0, (int64_t)phys_pages[0], page_size);
            if (g_report) {
                g_report("SM_V12_ALLOC: Mem_BatchMapPages(OTHER va=%#" PRIx64 " bytes=%#" PRIx64
                         ") -> IDENTITY ret=%#x\n", va, total_bytes, (unsigned)mret);
            }
            return mret == 0 ? va : 0;
        }
    }

    if (g_report) {
        g_report("SM_V12_ALLOC: WARN Mem_BatchMapPages(NON-TEX non-identity va=%#" PRIx64
                 " pages=%" PRIu64 " bytes=%#" PRIx64 ") -> 0\n",
                 va, count, total_bytes);
    }
    return 0;
}

// Hook for 0x1695620: Mem_BatchUnmapPages(va, page_size, count, phys_pages) -> bool
static uint64_t sm_hook_batch_unmap_pages(uint64_t va, uint64_t page_size,
                                          uint64_t count, uint64_t phys_pages_ptr)
{
    (void)phys_pages_ptr;
    if (!count) return 1;
    const uint64_t total_bytes = (page_size && count <= UINT64_MAX / page_size) ? page_size * count : 0;
    if (inside_tex_storage(va, total_bytes)) {
        const uint64_t n = __atomic_add_fetch(&g_tex_unmap_calls, 1, __ATOMIC_RELAXED);
        if (g_report && (n <= 4 || (n % 500) == 0)) {
            g_report("SM_V12_ALLOC: Mem_BatchUnmapPages(TEX #%llu va=%#" PRIx64 " pages=%" PRIu64
                     ") -> KEPT PREMAPPED OK\n",
                     (unsigned long long)n, va, count);
        }
        return 1;
    }
    return 1;
}

// v17: Self-deadlock guard for TextureMemAlloc::AllocBlocking (0x12e5040).
// Only main calls 0x12e2f90 -> 0x12e50f0 (CondVar::Broadcast + pending=0). If main itself
// exhausts TextureAlloc inside 0x1520690 -> 0x12e5040 while pending != 0, waiting on
// &TextureMemAlloc.cond (image + 0x525fbc0) is a 100% permanent self-deadlock.
bool sm_mem_hooks_check_tex_cond_wait(const void *cond_slot)
{
    if (!g_image_base || !cond_slot) return false;
    if ((uintptr_t)cond_slot != (uintptr_t)(g_image_base + SM_OFF_TEX_ALLOC_OBJ + SM_OFF_TEX_COND))
        return false;
    const uint32_t total_pgs = *(const volatile uint32_t *)(uintptr_t)(g_image_base + SM_OFF_TEX_ALLOC_OBJ + SM_OFF_TEX_TOTAL_PGS);
    const uint32_t used_pgs  = *(const volatile uint32_t *)(uintptr_t)(g_image_base + SM_OFF_TEX_ALLOC_OBJ + SM_OFF_TEX_USED_PGS);
    volatile uint32_t *pending_ptr = (volatile uint32_t *)(uintptr_t)(g_image_base + SM_OFF_TEX_ALLOC_OBJ + SM_OFF_TEX_PENDING);
    const uint32_t pending = *pending_ptr;
    const char *label = bbcpu_get_thread_label();
    if (label && strcmp(label, "main") == 0) {
        static uint64_t g_main_guards;
        const uint64_t n = __atomic_add_fetch(&g_main_guards, 1, __ATOMIC_RELAXED);
        if (g_report && (n <= 20 || (n % 100) == 0)) {
            g_report("SM_V17_TEX_GUARD: main entered TextureMemAlloc CondVar::Wait #%llu "
                     "(used=%u/%u pages = %u/%u MiB, pending=%u KiB) -> breaking self-deadlock (pending=0)\n",
                     (unsigned long long)n, used_pgs, total_pgs,
                     used_pgs >> 6, total_pgs >> 6, pending >> 10);
        }
        *pending_ptr = 0;
        return true;
    }
    static uint64_t g_bg_waits;
    const uint64_t n = __atomic_add_fetch(&g_bg_waits, 1, __ATOMIC_RELAXED);
    if (g_report && (n <= 10 || (n % 100) == 0)) {
        g_report("SM_V17_TEX_WAIT: %s waiting on TextureMemAlloc #%llu "
                 "(used=%u/%u pages = %u/%u MiB, pending=%u KiB)\n",
                 label ? label : "?", (unsigned long long)n,
                 used_pgs, total_pgs, used_pgs >> 6, total_pgs >> 6, pending >> 10);
    }
    return false;
}

void sm_mem_hooks_load(uint64_t image, void (*report)(const char *format, ...))
{
    g_image_base = image;
    g_report = report;

    bbcpu_set_native(image + SM_OFF_ALLOC_VIRTUAL_RANGE, (const void *)sm_hook_alloc_virtual_range);
    bbcpu_recomp_exclude(image + SM_OFF_ALLOC_VIRTUAL_RANGE, SM_SIZE_ALLOC_VIRTUAL_RANGE);

    bbcpu_set_native(image + SM_OFF_FREE_VIRTUAL_RANGE, (const void *)sm_hook_free_virtual_range);
    bbcpu_recomp_exclude(image + SM_OFF_FREE_VIRTUAL_RANGE, SM_SIZE_FREE_VIRTUAL_RANGE);

    bbcpu_set_native(image + SM_OFF_ALLOC_AND_MAP_AT, (const void *)sm_hook_alloc_and_map_at);
    bbcpu_recomp_exclude(image + SM_OFF_ALLOC_AND_MAP_AT, SM_SIZE_ALLOC_AND_MAP_AT);

    bbcpu_set_native(image + SM_OFF_ALLOC_DIRECT_VA, (const void *)sm_hook_alloc_direct_va);
    bbcpu_recomp_exclude(image + SM_OFF_ALLOC_DIRECT_VA, SM_SIZE_ALLOC_DIRECT_VA);

    bbcpu_set_native(image + SM_OFF_FREE_DIRECT_VA, (const void *)sm_hook_free_direct_va);
    bbcpu_recomp_exclude(image + SM_OFF_FREE_DIRECT_VA, SM_SIZE_FREE_DIRECT_VA);

    bbcpu_set_native(image + SM_OFF_ALLOC_PHYS_PAGES, (const void *)sm_hook_alloc_physical_pages);
    bbcpu_recomp_exclude(image + SM_OFF_ALLOC_PHYS_PAGES, SM_SIZE_ALLOC_PHYS_PAGES);

    bbcpu_set_native(image + SM_OFF_BATCH_MAP_PAGES, (const void *)sm_hook_batch_map_pages);
    bbcpu_recomp_exclude(image + SM_OFF_BATCH_MAP_PAGES, SM_SIZE_BATCH_MAP_PAGES);

    bbcpu_set_native(image + SM_OFF_BATCH_UNMAP_PAGES, (const void *)sm_hook_batch_unmap_pages);
    bbcpu_recomp_exclude(image + SM_OFF_BATCH_UNMAP_PAGES, SM_SIZE_BATCH_UNMAP_PAGES);

    apply_tex_pages_override("load");

    if (report) {
        report("SM_V12_ALLOC: Installed 8 native Insomniac MemPlatform hooks (0x1694ed0, 0x1694f10, 0x1694f40, 0x1695230, 0x16952d0, 0x16953e0, 0x1695530, 0x1695620)\n");
    }
}
