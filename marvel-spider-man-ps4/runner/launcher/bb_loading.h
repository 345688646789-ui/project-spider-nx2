// SPDX-License-Identifier: GPL-2.0-or-later
// The loading screen, from the launcher to the game's first frame, in place of the boot text and
// a black screen while the renderer starts and prepares shaders.
//
// Two halves, one picture (bb_launcher_draw_loading, in the launcher's look):
//   until the renderer starts, a thread of bb_loading_switch.c draws it on a libnx framebuffer
//   (the launcher's own, handed over when the launcher was shown);
//   from then on the renderer owns the screen, and a thread of its presenter asks for each picture
//   (bb_switch_loading_frame) and presents it, until the game's first frame.
// The boot names the steps (bb_loading_step); the renderer reports the shaders it prepares.
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct BbLauncher BbLauncher;

// bb_launcher_switch.c, as the game starts: the launcher's screen (the shared one,
// bb_screen_open) and menu (its fonts), handed over so the loading screen follows without a
// blink. 1 when taken (the menu is then the loading screen's to free; the screen closes only
// for the renderer), 0 when not.
int bb_loading_take(void *framebuffer, BbLauncher *menu);
// main.c, after the launcher: shows the loading screen (taking the screen from the boot text when
// the launcher was not shown). `config_path`: config.ini (the menu reads it). 0, or -1 when it
// could not (the boot text stays).
int bb_loading_begin(const char *config_path);
// What is happening now ("Reading the game"); the step before it joins the list beneath. NULL or
// "" is ignored. Any thread.
void bb_loading_step(const char *step);
// Before the renderer takes the screen: the framebuffer closed (its thread stopped). The picture
// carries on in the renderer (bb_switch_loading_frame).
void bb_loading_hand_to_renderer(void);
// A start-up failure: before the renderer, the framebuffer closed and the boot console back (1:
// the caller prints the failure there); after it, the loading screen shows `error` (0: the
// caller waits for +), or -1 when the renderer never presented it (nothing to wait on).
int bb_loading_failed(const char *error);
// 1 while the loading screen shows (either half).
int bb_loading_showing(void);

// The renderer's side (renderer/shadps4/video_core/renderer_vulkan/vk_presenter.cpp; weak
// there). The picture into `pixels` (RGBA8, red in the low byte, `stride` pixels a row): 1 drawn,
// 0 unchanged since the last (nothing to present), -1 none (finished, or never shown).
int bb_switch_loading_frame(uint32_t *pixels, int width, int height, int stride);
// Shaders prepared so far, of `total` (PipelineCache::WarmUp).
void bb_switch_loading_progress(uint32_t done, uint32_t total);
// The game's first frame is on screen: the loading screen's memory is freed.
void bb_switch_loading_finished(void);

#ifdef __cplusplus
}
#endif
