// SPDX-License-Identifier: GPL-2.0-or-later
// Heap-backed subset of Bloodborne's PS4 direct/flexible memory ABI.
#pragma once

#include <stddef.h>
#include <stdint.h>

#define BB_PS4MEM_LOW_BYTES (UINT64_C(512) << 20)
// The game's direct memory reaches 4631 MiB (see guest_memory.h).
// v10 Spider-Man: 5248 MiB direct; low 512 + direct 5248 + flexible 384 = 6144 MiB = bbgpu 6 GiB table limit (check is > 6 GiB).
#define BB_PS4MEM_DIRECT_BYTES (UINT64_C(5248) << 20)
// v20 Spider-Man: flexible 384 -> 192 MiB (v19 mapped 15 MiB); the arena is 5952 MiB (< 6 GiB bbgpu limit).
// v25 Spider-Man: flexible 192 -> 64 MiB (peak mapped 15 MiB); the arena is 5824 MiB.
#define BB_PS4MEM_FLEX_BYTES (UINT64_C(64) << 20)

typedef struct BbSwitchPs4Mem BbSwitchPs4Mem;
typedef void (*BbSwitchPs4MemLog)(const char *message, void *context);

// Takes a pre-backed, contiguous arena below 1 TiB. Production layout puts
// the image/guest stacks first, followed by direct and flexible memory. This
// service never asks Horizon to create another alias or change page rights.
BbSwitchPs4Mem *bb_switch_ps4mem_create(uintptr_t arena, size_t arena_bytes,
                                        BbSwitchPs4MemLog log, void *context);

// Same contract with small sizes for host tests; all sizes are 16 KiB aligned.
BbSwitchPs4Mem *bb_switch_ps4mem_create_layout(uintptr_t arena,
                                               size_t arena_bytes,
                                               size_t low_bytes,
                                               size_t direct_bytes,
                                               size_t flex_bytes,
                                               BbSwitchPs4MemLog log,
                                               void *context);
void bb_switch_ps4mem_destroy(BbSwitchPs4Mem *memory);

// Matches the boot runner's import callback signature. Returns zero for
// unsupported NIDs or data symbols so the caller installs its named trap.
uintptr_t bb_switch_ps4mem_resolve(const char *nid, int is_data,
                                   void *context);

// Pin the mapping table while borrowing guest backing for a synchronous GPU batch.
// Every successful pin must be released on the same thread after the GPU fence.
void bb_ps4mem_gpu_pin(BbSwitchPs4Mem *memory);
void bb_ps4mem_gpu_unpin(BbSwitchPs4Mem *memory);
void *bb_ps4mem_gpu_span_pinned(BbSwitchPs4Mem *memory, uintptr_t address,
                                size_t bytes, unsigned access);
void *bb_ps4mem_span_pinned_allow_wo(BbSwitchPs4Mem *memory, uintptr_t address,
                                     size_t bytes, unsigned access);

typedef struct {
    uintptr_t start, end;
    uint64_t offset;
    int32_t protection, memory_type;
    uint32_t flags;
    char name[32];
} BbSwitchPs4VirtualQuery;

// --- General renderer (bbgpu) bridge ---------------------------------------------------------
// Containing mapped region of an address (reserved, direct or flexible). Zero on success.
int bb_switch_ps4mem_query(BbSwitchPs4Mem *memory, uintptr_t address,
                           BbSwitchPs4VirtualQuery *out);
// Host address of direct-memory offset 0 (the identity view: address = base + physical).
uintptr_t bb_switch_ps4mem_direct_base(BbSwitchPs4Mem *memory);
// The GPU-importable pool: direct memory followed by flexible memory, one contiguous host range.
// Every direct or flexible mapping lies inside it at offset address - *base. Zero on success.
int bb_switch_ps4mem_pool(BbSwitchPs4Mem *memory, uintptr_t *base, uint64_t *bytes);
// Called with the mapping table unlocked whenever a direct or flexible range is mapped or
// unmapped (as the desktop runtime's GPU hooks). Registering replays every existing mapping
// through map. Either hook may be NULL.
typedef void (*BbSwitchPs4GpuHook)(uintptr_t address, uint64_t bytes);
void bb_switch_ps4mem_set_gpu_hooks(BbSwitchPs4Mem *memory, BbSwitchPs4GpuHook map,
                                    BbSwitchPs4GpuHook unmap);

// --- v8 Spider-Man MemPlatform native hook helpers ---
uintptr_t bb_switch_ps4mem_active_direct_base(void);
uint64_t bb_switch_ps4mem_direct_size(void);
int32_t bb_switch_ps4mem_direct_allocate(int64_t low, int64_t high, uint64_t size,
                                         uint64_t alignment, int type, int64_t *out);
int32_t bb_switch_ps4mem_direct_map(void **out, uint64_t size, int prot, int flags,
                                    int64_t physical, uint64_t alignment);
int32_t bb_switch_ps4mem_direct_release(uint64_t start, uint64_t size);
int32_t bb_switch_ps4mem_virtual_query_active(uintptr_t address, BbSwitchPs4VirtualQuery *out);

// v20 telemetry: bytes of flexible memory mapped now, the most ever mapped at once, and the
// flexible span's size. Cheap (walks the region table under its lock). Zero if not initialized.
void bb_switch_ps4mem_flex_usage(uint64_t *current, uint64_t *peak, uint64_t *total);
