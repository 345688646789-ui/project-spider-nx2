// SPDX-License-Identifier: GPL-2.0-or-later
// The trophy sound (bb_switch_trophy_sound.c).
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// Reads the sound once: `dir`/trophy.wav (shadPS4's custom_trophy file), else the port's own chime.
// The runner calls it as a trophy unlocks, before its popup is queued.
void bb_switch_trophy_sound_prepare(const char *dir);
// Plays it once; the popup calls this as it appears. Nothing before prepare.
void bb_switch_trophy_sound_play(void);

#ifdef __cplusplus
}
#endif
