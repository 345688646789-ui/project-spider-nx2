// SPDX-License-Identifier: GPL-2.0-or-later
// The shared screen (bb_screen.h) and the boot text's console renderer.
// libounce asks for the console's renderer through the weak getDefaultConsoleRenderer; this one
// draws the same 16x16 font, colours and layout as libounce's own (runtime/devices/console_sw.c,
// libnx's console, ISC), but on the shared screen. Leaving the console (consoleExit) ends its
// frame and keeps the screen open, so the launcher or the loading screen draws on next without
// the display session being closed and opened again.
#include "bb_screen.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

enum { WIDTH = 1280, HEIGHT = 720, TILE = 16 };

static Framebuffer screen;
static bool screen_open;

Framebuffer *bb_screen_open(void)
{
    if (screen_open) return &screen;
    NWindow *window = nwindowGetDefault();
    if (R_FAILED(nwindowSetDimensions(window, WIDTH, HEIGHT))) return NULL;
    if (R_FAILED(framebufferCreate(&screen, window, WIDTH, HEIGHT, PIXEL_FORMAT_RGBA_8888, 2)))
        return NULL;
    if (R_FAILED(framebufferMakeLinear(&screen))) {
        framebufferClose(&screen);
        return NULL;
    }
    screen_open = true;
    return &screen;
}

// The console's frame in progress (framebufferBegin), or NULL.
static uint32_t *pixels;
static uint32_t pixel_stride; // in pixels

void bb_screen_close(void)
{
    if (!screen_open) return;
    if (pixels) framebufferEnd(&screen);
    pixels = NULL;
    framebufferClose(&screen);
    screen_open = false;
}

// ---- the console renderer ----

// The console's 8 colours, bright and faint (the values libnx's console uses).
static const uint8_t palette[24][3] = {
    {0, 0, 0},       {128, 0, 0},     {0, 128, 0},     {128, 128, 0},
    {0, 0, 128},     {128, 0, 128},   {0, 128, 128},   {192, 192, 192},
    {128, 128, 128}, {255, 0, 0},     {0, 255, 0},     {255, 255, 0},
    {0, 0, 255},     {255, 0, 255},   {0, 255, 255},   {255, 255, 255},
    {0, 0, 0},       {64, 0, 0},      {0, 64, 0},      {64, 64, 0},
    {0, 0, 64},      {64, 0, 64},     {0, 64, 64},     {96, 96, 96},
};

static uint32_t from_palette(int index)
{
    if (index < 0 || index >= 24) index = 7;
    return RGBA8_MAXALPHA(palette[index][0], palette[index][1], palette[index][2]);
}

// A custom colour (an escape sequence's RGB) is kept as RGB565.
static uint32_t from_rgb565(uint16_t c)
{
    const uint32_t r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;
    return RGBA8_MAXALPHA((r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2));
}

static uint32_t *frame(void)
{
    if (!pixels && screen_open) {
        u32 stride = 0;
        pixels = framebufferBegin(&screen, &stride);
        pixel_stride = stride / sizeof(uint32_t);
    }
    return pixels;
}

static bool console_init(PrintConsole *con)
{
    if (con->font.tileWidth != TILE || con->font.tileHeight != TILE) return false;
    if (con->consoleWidth * TILE > WIDTH || con->consoleHeight * TILE > HEIGHT) return false;
    return bb_screen_open() != NULL;
}

// The screen stays open for whoever draws next.
static void console_deinit(PrintConsole *con)
{
    (void)con;
    if (pixels) framebufferEnd(&screen);
    pixels = NULL;
}

static void console_draw_char(PrintConsole *con, int x, int y, int c)
{
    uint32_t *out = frame();
    if (!out) return;
    uint32_t fg, bg;
    if (con->flags & CONSOLE_FG_CUSTOM) fg = from_rgb565(con->fg);
    else if (con->flags & CONSOLE_COLOR_BOLD) fg = from_palette(con->fg + 8);
    else if (con->flags & CONSOLE_COLOR_FAINT) fg = from_palette(con->fg + 16);
    else fg = from_palette(con->fg);
    bg = (con->flags & CONSOLE_BG_CUSTOM) ? from_rgb565(con->bg) : from_palette(con->bg);
    if (con->flags & CONSOLE_COLOR_REVERSE) {
        const uint32_t swap = fg;
        fg = bg;
        bg = swap;
    }
    // Each glyph is 16 rows of 16 bits, the leftmost pixel in the top bit.
    const uint16_t *glyph = (const uint16_t *)con->font.gfx + TILE * c;
    for (int row = 0; row < TILE; ++row) {
        uint16_t bits = glyph[row];
        if (row == 7 && (con->flags & CONSOLE_CROSSED_OUT)) bits = 0xffff;
        if (row == 15 && (con->flags & CONSOLE_UNDERLINE)) bits = 0xffff;
        uint32_t *line = out + (size_t)(y * TILE + row) * pixel_stride + (size_t)x * TILE;
        for (int column = 0; column < TILE; ++column)
            line[column] = (bits & (0x8000u >> column)) ? fg : bg;
    }
}

// The window's rows move up one text line (the last line is drawn over next).
static void console_scroll(PrintConsole *con)
{
    uint32_t *out = frame();
    if (!out) return;
    const int x = (con->windowX - 1) * TILE, y = (con->windowY - 1) * TILE;
    const size_t bytes = (size_t)con->windowWidth * TILE * sizeof(uint32_t);
    for (int row = 0; row < (con->windowHeight - 1) * TILE; ++row)
        memmove(out + (size_t)(y + row) * pixel_stride + x,
                out + (size_t)(y + row + TILE) * pixel_stride + x, bytes);
}

static void console_flush(PrintConsole *con)
{
    (void)con;
    if (!frame()) return;
    framebufferEnd(&screen);
    pixels = NULL;
}

static ConsoleRenderer renderer = {
    console_init, console_deinit, console_draw_char, console_scroll, console_flush,
};

ConsoleRenderer *getDefaultConsoleRenderer(void)
{
    return &renderer;
}
