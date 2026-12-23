// SPDX-License-Identifier: GPL-2.0-or-later
#include "bb_switch_kernel_sync.h"

#include <string.h>

static BbSwitchKernelSync *active;

int bb_switch_kernel_sync_init(BbSwitchKernelSync *context,
                               BbSwitchRwlockAlloc alloc_guest,
                               BbSwitchRwlockWritten written, void *opaque)
{
    if (!context || !alloc_guest || active) return -1;
    memset(context, 0, sizeof(*context));
    if (bb_switch_sema_init(&context->sema, written, opaque)) return -1;
    if (bb_switch_rwlock_init(&context->rwlock, alloc_guest, written, opaque)) {
        bb_switch_sema_shutdown(&context->sema);
        return -1;
    }
    active = context;
    return 0;
}

void bb_switch_kernel_sync_shutdown(BbSwitchKernelSync *context)
{
    if (!context || context != active) return;
    active = NULL;
    bb_switch_sema_shutdown(&context->sema);
    bb_switch_rwlock_shutdown(&context->rwlock);
}

uintptr_t bb_switch_kernel_sync_resolve(const char *nid, int is_data,
                                         void *context)
{
    (void)context;
    if (!active) return 0;
    uintptr_t address = bb_switch_sema_resolve(nid, is_data);
    if (address) return address;
    return bb_switch_rwlock_resolve(nid, is_data);
}
