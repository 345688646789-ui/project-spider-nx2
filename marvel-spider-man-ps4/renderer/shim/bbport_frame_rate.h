// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the game's frame rate. On Switch the runner decides it (runner/boot/bb_frame_rate.c,
// config.ini fps), read through renderer/bridge/bb_switch_desktop_stubs.cpp.
#pragma once

namespace BbFrameRate {
/// Whether the hooks run the game's frame rate: the video out then shows a frame as soon as the
/// game submits it (the game's own flip rate asks for 30 FPS).
bool Unlocked();
/// The frame rate limit (30 unless unlocked).
int Limit();
} // namespace BbFrameRate
