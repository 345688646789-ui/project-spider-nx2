// SPDX-License-Identifier: GPL-2.0-or-later
// The loading screen's console side (bb_loading.h). The picture is the launcher's
// (bb_launcher_draw_loading); this file keeps the steps, draws the first half on the shared screen
// (bb_screen.h) from a thread of its own, and hands each picture of the second half to the
// renderer. The screen closes only for the renderer.
#include <switch.h>

#include "bb_launcher.h"
#include "bb_loading.h"
#include "bb_screen.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern const char bb_build_label[];

enum { WIDTH = 1280, HEIGHT = 720, RECENT = 8 };
enum { HALF_NONE, HALF_FRAMEBUFFER, HALF_RENDERER };

static const char SHADERS[] = "Preparing shaders";

static Mutex lock;              // everything below; the threads hold it only while drawing
static BbLauncher *menu;        // its fonts and grounds; NULL when not showing
static int half;                // HALF_*
static Framebuffer *fb;         // the first half's screen (bb_screen_open)
static uint32_t *canvas;        // the first half's picture, copied to the framebuffer
static Thread thread;           // the first half's
static volatile bool thread_stop;
static char step[96];
static char recent[RECENT][96]; // the steps before it, oldest first
static int recent_count;
static uint32_t shaders_done, shaders_total;
static uint64_t serial, drawn_serial = (uint64_t)-1; // what changed, and the change last drawn
static bool renderer_asked;           // the renderer has asked for a picture (it is presenting)

// "5,120".
static void thousands(char *out, size_t size, uint32_t v)
{
    if (v >= 1000000) snprintf(out, size, "%u,%03u,%03u", v / 1000000, v / 1000 % 1000, v % 1000);
    else if (v >= 1000) snprintf(out, size, "%u,%03u", v / 1000, v % 1000);
    else snprintf(out, size, "%u", v);
}

static void push_recent(const char *text)
{
    if (!text[0]) return;
    if (recent_count == RECENT) {
        memmove(recent[0], recent[1], sizeof(recent[0]) * (RECENT - 1));
        --recent_count;
    }
    snprintf(recent[recent_count++], sizeof(recent[0]), "%s", text);
}

// Under the lock.
static void set_step(const char *text)
{
    if (!text || !text[0] || !strcmp(text, step)) return;
    if (!strcmp(step, SHADERS) && shaders_total) {
        char count[24], ready[64];
        thousands(count, sizeof(count), shaders_total);
        snprintf(ready, sizeof(ready), "Shaders ready (%s)", count);
        push_recent(ready);
    } else {
        push_recent(step);
    }
    snprintf(step, sizeof(step), "%s", text);
    shaders_done = shaders_total = 0;
    ++serial;
}

// Under the lock: the picture into `pixels`. 1 drawn, 0 unchanged, -1 not showing.
static int draw(uint32_t *pixels, int width, int height, int stride)
{
    if (!menu) return -1;
    if (serial == drawn_serial) return 0;
    const char *list[RECENT];
    for (int i = 0; i < recent_count; ++i) list[i] = recent[i];
    const BbLauncherLoading l = {step, (int)shaders_done, (int)shaders_total, list, recent_count};
    bb_launcher_draw_loading(menu, &l, pixels, width, height, stride);
    drawn_serial = serial;
    return 1;
}

// The first half: a picture when something changed, checked about 30 times a second.
// It also logs when its first picture is on screen and, about once a second, that it is still
// running, so a log that stops shows how long the process lived after its last other line.
static void framebuffer_thread(void *argument)
{
    (void)argument;
    const uint64_t started = armTicksToNs(armGetSystemTick()) / 1000000ull;
    unsigned pictures = 0;
    bool told_no_buffer = false;
    while (!thread_stop) {
        mutexLock(&lock);
        const int drew = draw(canvas, WIDTH, HEIGHT, WIDTH);
        mutexUnlock(&lock);
        if (drew == 1) {
            u32 stride = 0;
            uint8_t *screen = framebufferBegin(fb, &stride);
            if (screen) {
                for (int y = 0; y < HEIGHT; ++y)
                    memcpy(screen + (size_t)y * stride, canvas + (size_t)y * WIDTH, WIDTH * sizeof(uint32_t));
                framebufferEnd(fb);
                if (!pictures++)
                    fprintf(stderr, "Loading screen: first picture on screen (%llu ms after it started)\n",
                            (unsigned long long)(armTicksToNs(armGetSystemTick()) / 1000000ull - started));
            } else if (!told_no_buffer) {
                told_no_buffer = true;
                fprintf(stderr, "Loading screen: no screen buffer to draw into\n");
            }
        }
        svcSleepThread(33000000LL);
    }
}

// Starts the first half on `fb` (open) with `menu` (set). 0, or -1 (everything closed again).
static int start_framebuffer_half(void)
{
    canvas = malloc((size_t)WIDTH * HEIGHT * sizeof(uint32_t));
    thread_stop = false;
    // Core 1: the boot's work stays on the main thread's core, the picture beside it.
    if (!canvas || R_FAILED(threadCreate(&thread, framebuffer_thread, NULL, NULL, 0x20000, 0x2C, 1)) ||
        R_FAILED(threadStart(&thread))) {
        free(canvas);
        canvas = NULL;
        return -1;
    }
    half = HALF_FRAMEBUFFER;
    return 0;
}

// `for_renderer`: the screen closes (the renderer takes the layer); otherwise the boot text
// comes back on it.
static void stop_framebuffer_half(bool for_renderer)
{
    if (half != HALF_FRAMEBUFFER) return;
    thread_stop = true;
    threadWaitForExit(&thread);
    threadClose(&thread);
    if (for_renderer) bb_screen_close();
    fb = NULL;
    free(canvas);
    canvas = NULL;
    half = HALF_NONE;
}

int bb_loading_take(void *framebuffer, BbLauncher *taken)
{
    if (menu || !framebuffer || !taken) return 0;
    fb = (Framebuffer *)framebuffer;
    menu = taken;
    snprintf(step, sizeof(step), "Reading the game");
    ++serial;
    if (start_framebuffer_half()) {
        fb = NULL;
        menu = NULL; // the launcher frees its menu and brings the boot text back as before
        return 0;
    }
    return 1;
}

int bb_loading_begin(const char *config_path)
{
    if (menu) return 0; // taken from the launcher
    BbLauncher *created = bb_launcher_create(config_path, NULL, 0, bb_build_label);
    if (!created) return -1;
    fflush(stdout);
    consoleExit(NULL); // the screen stays open for the picture
    fb = bb_screen_open();
    if (!fb) {
        consoleInit(NULL);
        bb_launcher_destroy(created);
        return -1;
    }
    menu = created;
    if (!step[0]) snprintf(step, sizeof(step), "Reading the game");
    ++serial;
    if (start_framebuffer_half()) {
        fb = NULL;
        consoleInit(NULL);
        bb_launcher_destroy(menu);
        menu = NULL;
        return -1;
    }
    return 0;
}

void bb_loading_step(const char *text)
{
    mutexLock(&lock);
    if (menu) set_step(text);
    mutexUnlock(&lock);
}

void bb_loading_hand_to_renderer(void)
{
    if (half != HALF_FRAMEBUFFER) return;
    stop_framebuffer_half(true); // the thread takes the lock: stopped outside it
    mutexLock(&lock);
    half = HALF_RENDERER;
    ++serial; // the renderer's first picture is drawn whatever changed
    mutexUnlock(&lock);
}

int bb_loading_failed(const char *error)
{
    if (half == HALF_RENDERER && !renderer_asked) return -1; // nothing would show it
    if (half == HALF_FRAMEBUFFER) {
        stop_framebuffer_half(false);
        mutexLock(&lock);
        bb_launcher_destroy(menu);
        menu = NULL;
        mutexUnlock(&lock);
        consoleInit(NULL);
        return 1;
    }
    mutexLock(&lock);
    if (menu) {
        set_step("Could not start the game");
        push_recent("Press + to exit. The log is in sdmc:/switch/sm_ps4/logs.");
        char line[96];
        snprintf(line, sizeof(line), "%s", error && error[0] ? error : "unknown failure");
        push_recent(line);
        ++serial;
    }
    mutexUnlock(&lock);
    return 0;
}

int bb_loading_showing(void)
{
    mutexLock(&lock);
    const int showing = menu != NULL;
    mutexUnlock(&lock);
    return showing;
}

int bb_switch_loading_frame(uint32_t *pixels, int width, int height, int stride)
{
    mutexLock(&lock);
    renderer_asked = true;
    const int drew = half == HALF_RENDERER ? draw(pixels, width, height, stride) : -1;
    mutexUnlock(&lock);
    return drew;
}

void bb_switch_loading_progress(uint32_t done, uint32_t total)
{
    mutexLock(&lock);
    if (menu) {
        set_step(SHADERS);
        if (done != shaders_done || total != shaders_total) {
            shaders_done = done;
            shaders_total = total;
            ++serial;
        }
    }
    mutexUnlock(&lock);
}

void bb_switch_loading_finished(void)
{
    mutexLock(&lock);
    if (half == HALF_RENDERER) {
        bb_launcher_destroy(menu);
        menu = NULL;
        half = HALF_NONE;
    }
    mutexUnlock(&lock);
}
