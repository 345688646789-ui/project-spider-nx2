// SPDX-License-Identifier: GPL-2.0-or-later
// Bloodborne 1.09 scePthreadRwlock bridge.
#pragma once

#include <stddef.h>
#include <stdint.h>

typedef void *(*BbSwitchRwlockAlloc)(size_t bytes, void *opaque);
typedef void (*BbSwitchRwlockWritten)(uintptr_t address, size_t bytes,
                                      void *opaque);

typedef struct {
    BbSwitchRwlockAlloc alloc_guest;
    BbSwitchRwlockWritten written;
    void *opaque;
    int initialized;
} BbSwitchRwlock;

// The allocator supplies low guest-addressable memory for opaque 8-byte
// tokens. Native pthread objects live only in a checked host registry.
int bb_switch_rwlock_init(BbSwitchRwlock *context,
                          BbSwitchRwlockAlloc alloc_guest,
                          BbSwitchRwlockWritten written, void *opaque);
void bb_switch_rwlock_shutdown(BbSwitchRwlock *context);
uintptr_t bb_switch_rwlock_resolve(const char *nid, int is_data);
