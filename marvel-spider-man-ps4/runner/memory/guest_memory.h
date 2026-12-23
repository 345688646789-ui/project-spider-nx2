// SPDX-License-Identifier: MIT
// Sparse guest address space for early Switch 2 runtime bring-up.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <switch.h>

// 5552 MiB: low 512 + direct 4656 + flexible 384. The game's direct allocations reach 4631 MiB;
// everything beyond that is left to the host heap, which the GPU driver grows into.
// v10 Spider-Man: low 512 + direct 5248 + flexible 384 = 6144 MiB (exact 6 GiB, bbgpu table limit).
// v20 Spider-Man: flexible 384 -> 192 MiB (v19 mapped 15 MiB of it): low 512 + direct 5248 + flexible 192 = 5952 MiB;
// the 192 MiB left go to the host heap the GPU driver allocates from.
// v25 Spider-Man: flexible 192 -> 64 MiB (peak mapped 15 MiB): low 512 + direct 5248 + flexible 64 = 5824 MiB;
// the 128 MiB left go to the host heap, all of it to the big-allocation region (1792 -> 1920 MiB).
#define BB_GUEST_COMPACT_BYTES (UINT64_C(5824) << 20)
#define BB_GUEST_LOW_BYTES (UINT64_C(512) << 20)
#define BB_GUEST_IOS_BASE UINT64_C(0x7000000000)

typedef struct {
    uintptr_t base;
    size_t size;
    uintptr_t low_next;
    uintptr_t low_limit;
    bool heap_backed;
    VirtmemReservation *reservation;
    Mutex low_mutex;
    struct BbLowAllocation *low_allocations;
    size_t low_count, low_capacity;
} BbGuestSpace;

// Uses the early heap carve when heap_guest.c is linked and KaiHEN provided a
// sufficiently large OverrideHeap. Otherwise claims an ASLR span for the
// experimental sparse backend. The preferred address only applies there.
Result bb_guest_space_init(BbGuestSpace *space, size_t size, uintptr_t preferred);

// The heap backend is already backed by RAM: map and unmap only validate the
// requested range and do not change permissions or release memory. The sparse
// backend uses svcMapPhysicalMemory, which is not supported in the ASLR region
// on the tested Switch 2. Both address and size must be 4 KiB aligned.
Result bb_guest_map_at(BbGuestSpace *space, uintptr_t address, size_t size);

// A thread-safe bump allocator for guest image, imports and CPU stacks in the
// first 512 MiB. In heap mode the page between allocations is logical padding,
// not a protected guard page. Returns NULL on failure.
void *bb_guest_low_map(BbGuestSpace *space, size_t size);

// Returns whether the span belongs to a live low allocation. Its backing never moves.
bool bb_guest_low_contains(BbGuestSpace *space, uintptr_t address, size_t bytes);

// A run in this process before this one (the game restarted from its menu, back from the game
// with + and -, or started again from the loader) leaves the loader's heap as it was, and the
// guest span is part of it. The PS4 hands out its memory zeroed, and ps4mem counts on a fresh heap
// for that. Reads one word every MiB (the first one sits in the game's image, written by any
// earlier run that started the game); when any holds data, clears the whole span. Returns how many
// did (0: the span was fresh, nothing cleared). `samples` gets how many were read.
size_t bb_guest_space_clear_stale(BbGuestSpace *space, size_t *samples);

// v20 telemetry: bytes of the low area handed out so far, and its size.
void bb_guest_low_usage(size_t *used, size_t *total);
