// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <stddef.h>
#include <stdint.h>

// Private stereo, signed-16-bit, 48 kHz sink. The device implementation
// copies samples before returning; callers may reuse their source buffer.
int bb_audio_device_init(void);
void bb_audio_device_exit(void);
int bb_audio_device_open(unsigned port);
void bb_audio_device_close(unsigned port);
int bb_audio_device_submit(unsigned port, const int16_t *stereo, size_t frames);
// Nonzero when the real sink is running: its buffer queue then paces sceAudioOutOutput.
int bb_audio_device_active(void);
// Plays a short sound once on a voice of its own (the trophy chime), over the game's ports.
// Copied before returning. -1 if the sink is not running or the last one is still playing.
int bb_audio_device_play_once(const int16_t *stereo, size_t frames);
