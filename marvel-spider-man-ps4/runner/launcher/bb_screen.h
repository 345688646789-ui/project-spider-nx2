// SPDX-License-Identifier: GPL-2.0-or-later
// One screen from the first line of boot text until the renderer takes the display: the boot
// text, the launcher and the loading screen all draw on the same libnx framebuffer of the default
// window. On Switch 2, libounce tears down the whole display session when the last framebuffer
// closes, and its framebufferBegin/End end the process when a reopened session cannot take or
// show an image.
#pragma once

#include <switch.h>

#ifdef __cplusplus
extern "C" {
#endif

// The screen: 1280x720, RGBA8888, two images, linear. Opened on first use and then kept open.
// NULL when it cannot be opened.
Framebuffer *bb_screen_open(void);
// Closes it, so that the renderer can take the default window's layer. Nothing may draw on it
// afterwards. Harmless when it is not open.
void bb_screen_close(void);

#ifdef __cplusplus
}
#endif
