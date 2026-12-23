// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <stdint.h>

// Resolve only the six libSceAudioOut function NIDs imported by the pinned
// Bloodborne 1.09 image. Zero means unsupported and must remain a boot trap.
uintptr_t bb_switch_audio_resolve(const char *nid);

// Release audren resources after the guest exits. Safe before audio init.
void bb_switch_audio_shutdown(void);
