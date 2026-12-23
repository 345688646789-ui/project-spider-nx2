// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void bb_guest_copy_bind(uintptr_t guest_base, size_t guest_bytes);
// Copies from base + offset only when the whole span lies in the guest address space.
int bb_guest_copy(uintptr_t base, size_t offset, void *out, size_t bytes);

#ifdef __cplusplus
}
#endif
