// SPDX-License-Identifier: GPL-2.0-or-later
// sceAvPlayer without a video decoder: every movie behaves as one that ended at once.
#pragma once
#include <stdint.h>
// The implementation for an import name (bb_switch_import_symbol), or 0.
uintptr_t bb_switch_avplayer_resolve(const char *symbol);
