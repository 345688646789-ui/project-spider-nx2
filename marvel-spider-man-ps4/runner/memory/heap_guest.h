// SPDX-License-Identifier: MIT
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    BB_GUEST_HEAP_OK = 0,
    BB_GUEST_HEAP_NO_OVERRIDE,
    BB_GUEST_HEAP_TOO_SMALL,
    BB_GUEST_HEAP_ADDRESS_RANGE,
    BB_GUEST_HEAP_BAD_OVERRIDE,
} BbGuestHeapStatus;

typedef struct {
    BbGuestHeapStatus status;
    uintptr_t override_base;
    size_t override_bytes;
    uintptr_t allocator_base;
    size_t allocator_bytes;
    uintptr_t guest_base;
    size_t guest_bytes;
    size_t stale_samples; // allocator words read at start
    size_t stale_held;    // of those, non-zero: an earlier program's data, cleared
    uint64_t clear_ticks;
} BbGuestHeapInfo;

// Link heap_guest.c into an NRO to install its strong __libnx_initheap hook.
// The hook carves the high 6 GiB of KaiHEN's existing OverrideHeap before
// libounce initializes its allocator. The returned addresses are valid only
// for the running NRO; no virtual-memory protection is installed.
const BbGuestHeapInfo *bb_guest_heap_info(void);
bool bb_guest_heap_available(void);
