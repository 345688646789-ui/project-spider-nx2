// SPDX-License-Identifier: GPL-2.0-or-later
// Switch 2 entry stage around bloodborne-runtime's existing game preparer.
#pragma once

#include "runtime_prepare.h"
#include <stddef.h>
#include <stdint.h>

typedef struct {
    BbContentProfile content;
    BbBoot boot;
    uint8_t *patches;
    size_t patches_size;
} BbSwitchBootStage;

typedef void (*BbSwitchBootProgress)(const char *step, void *context);

// Reads and checks the user's game, links its PS4 system modules, then builds
// the upstream runtime's patch blob. On success OUT owns all buffers until
// bb_switch_boot_free. The image has not yet been mapped or executed.
int bb_switch_boot_prepare(const char *game_dir, const char *patch_xml,
                           const char *settings, BbSwitchBootStage *out,
                           BbSwitchBootProgress progress, void *context,
                           char *error, size_t error_size);
void bb_switch_boot_free(BbSwitchBootStage *stage);
