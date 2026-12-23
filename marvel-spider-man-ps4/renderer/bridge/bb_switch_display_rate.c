// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the window's frame rates for the screen (libounce nwindowSetFrameRates). A rate that 60 Hz
// cannot show evenly (40, uncapped) asks the handheld screen for 120 Hz; VRR wherever the
// system allows it. A 60 Hz TV presents at 60 Hz. BB_DISPLAY_RATES=0 leaves the window at the
// system's default (every refresh at 60 Hz).
#include <switch.h>

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

extern int bb_frame_rate_unlocked(void) __attribute__((weak));
extern int bb_frame_rate_most(void) __attribute__((weak));

static unsigned g_at120 = ~0u, g_at60 = ~0u;

void bb_display_rate_apply(int most)
{
    const char *env = getenv("BB_DISPLAY_RATES");
    if (env && env[0] == '0') return;
    const unsigned at120 = most > 0 && most <= 120 ? (unsigned)most : 0;
    const unsigned at60 = most > 0 && most <= 60 && 60 % most == 0 ? (unsigned)most : 0;
    const Result rc = nwindowSetFrameRates(nwindowGetDefault(), at120, at60, true);
    if (at120 == g_at120 && at60 == g_at60 && R_SUCCEEDED(rc)) return;
    g_at120 = at120;
    g_at60 = at60;
    if (R_SUCCEEDED(rc))
        printf("Display: %u FPS at 120 Hz, %u at 60 Hz (0: every refresh), VRR allowed\n", at120, at60);
    else
        printf("Display: frame rates refused (0x%x); the window presents as before\n", (unsigned)rc);
}

void bb_display_rate_start(void)
{
    const int unlocked = bb_frame_rate_unlocked && bb_frame_rate_unlocked();
    bb_display_rate_apply(unlocked && bb_frame_rate_most ? bb_frame_rate_most() : 30);
}

void bb_display_rate_report(void)
{
    static int last_hz = -1, last_vrr = -1;
    Vi2Display *display = NULL;
    if (R_FAILED(nwindowGetVi2Display(nwindowGetDefault(), &display)) || !display) return;
    u32 hz = 0;
    bool vrr = false;
    const Result rc = vi2QueryDisplayRefreshRate(display, &hz, &vrr);
    if ((int)hz == last_hz && (int)vrr == last_vrr) return;
    last_hz = (int)hz;
    last_vrr = vrr;
    if (R_SUCCEEDED(rc))
        printf("Display: the screen runs at %u Hz, VRR %s\n", (unsigned)hz, vrr ? "on" : "off");
    else
        printf("Display: refresh rate unread (0x%x), VRR %s\n", (unsigned)rc, vrr ? "on" : "off");
}
