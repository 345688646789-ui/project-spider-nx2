// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "bb_switch_ps4mem.h"
#include "guest_memory.h"
#include "runtime_prepare.h"

typedef struct {
    BbGuestSpace *space;
    BbSwitchPs4Mem *ps4mem;
    uintptr_t image;
    const BbBoot *boot;
} BbSwitchGpuMemory;

void bb_gpu_memory_pin(void *context);
void bb_gpu_memory_unpin(void *context);
void *bb_gpu_memory_map(void *context, uintptr_t address, size_t bytes, unsigned access);
void *bb_gpu_memory_map_allow_wo(void *context, uintptr_t address, size_t bytes, unsigned access);
