// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <stddef.h>
#include <stdint.h>

typedef void *(*BbSwitchSyncAlloc)(size_t bytes, void *opaque);
typedef void (*BbSwitchSyncWritten)(uintptr_t address, size_t bytes,
                                    void *opaque);

typedef struct {
    BbSwitchSyncAlloc alloc_guest;
    BbSwitchSyncWritten written;
    void *opaque;
    int initialized;
} BbSwitchSync;

// Initialize before resolving PS4 imports. Handle tokens use low guest memory;
// native pthread objects stay in a checked host registry. One process context.
int bb_switch_sync_init(BbSwitchSync *sync, BbSwitchSyncAlloc alloc_guest,
                        BbSwitchSyncWritten written, void *opaque);
void bb_switch_sync_shutdown(BbSwitchSync *sync);

// Exact scoped 1.09 mutex, attribute and condition-variable NIDs only.
// Callback shape matches BbSwitchRelocOptions.resolve_import. Unknown/data
// imports return zero and remain diagnostic traps.
uintptr_t bb_switch_sync_resolve(const char *nid, int is_data, void *context);
