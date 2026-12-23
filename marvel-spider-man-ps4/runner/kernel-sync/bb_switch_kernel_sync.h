// SPDX-License-Identifier: GPL-2.0-or-later
// PS4 kernel semaphore and pthread rwlock imports for Bloodborne 1.09.
#pragma once

#include "bb_switch_rwlock.h"
#include "bb_switch_sema.h"

typedef struct {
    BbSwitchSema sema;
    BbSwitchRwlock rwlock;
} BbSwitchKernelSync;

// Initialize once before relocating guest imports. The allocator must return
// guest-addressable memory for opaque rwlock handles. `written` observes
// writes to guest storage, including output IDs and timeout values.
int bb_switch_kernel_sync_init(BbSwitchKernelSync *context,
                               BbSwitchRwlockAlloc alloc_guest,
                               BbSwitchRwlockWritten written, void *opaque);
void bb_switch_kernel_sync_shutdown(BbSwitchKernelSync *context);

// Shape matches BbSwitchRelocOptions.resolve_import. Unknown names and data
// imports remain unresolved. The callback context is ignored; one process
// provider is active at a time, as with the underlying PS4 import ABI.
uintptr_t bb_switch_kernel_sync_resolve(const char *nid, int is_data,
                                         void *context);
