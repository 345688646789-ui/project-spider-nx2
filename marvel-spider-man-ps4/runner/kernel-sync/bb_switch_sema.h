/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef BB_SWITCH_SEMA_H
#define BB_SWITCH_SEMA_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*BbSwitchSemaWritten)(uintptr_t address, size_t bytes, void *opaque);

/* Zero-initialize before the first init. Only one context may be active. */
typedef struct BbSwitchSema {
    void *state;
} BbSwitchSema;

int bb_switch_sema_init(BbSwitchSema *context, BbSwitchSemaWritten written,
                        void *opaque);
uintptr_t bb_switch_sema_resolve(const char *nid, int is_data);
void bb_switch_sema_shutdown(BbSwitchSema *context);

#ifdef __cplusplus
}
#endif
#endif
