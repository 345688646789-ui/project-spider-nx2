// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "boot_stage.h"

typedef struct {
    uint64_t writes;
    uint64_t bytes;
    uint64_t pointers_rebased;
} BbSwitchPatchStats;

// Apply the upstream runtime's BBPATCH2 blob after the caller has copied the
// boot image into writable guest memory and applied its relocations. The
// mapped image must remain writable through this call. The blob may patch
// slots that held base-relative pointers; those values are rebased here.
int bb_switch_apply_patches(const BbSwitchBootStage *stage,
                            void *mapped_image, size_t mapped_size,
                            BbSwitchPatchStats *stats,
                            char *error, size_t error_size);
