// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the performance overlay (config.ini perf_overlay, perf_overlay_items) and the bar shown
// while + and - are held to close the game (bbport_perf_overlay.h). A worker thread gathers the
// numbers twice a second and draws a panel in the console's own font; the presenter copies it over
// the top right of the frame, as it does the trophy popup. config.ini shader_overlay adds a
// "Caching shaders" line while shaders and pipelines compile, whether or not the overlay is on.
#include "bbport_perf_overlay.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "../../third_party/stb/stb_truetype.h"

#include <switch.h>
extern "C" {
// bridge/bb_switch_shared_font.c: the console's font of this PlSharedFontType, or null.
const void* bb_switch_shared_font(int type, std::size_t* size);
// runner/pad/bb_switch_pad_switch.c: how far + and - have been held together, 0 to 1 (1: the
// game closes). Weak: a renderer without the runner has no such hold.
float bb_switch_close_hold(void) __attribute__((weak));
// bridge/bb_switch_memtrack.c: what the port can still allocate, in bytes.
unsigned long long bb_host_heap_free(void) __attribute__((weak));
}

namespace Vulkan { // vk_pipeline_cache.cpp: shaders and pipelines compiled so far
extern std::atomic<std::uint32_t> g_bb_compiles, g_bb_late_compiles;
}

namespace BbPerfOverlay {
namespace {
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using s32 = std::int32_t;
using u64 = std::uint64_t;

struct Rgb {
    u8 r, g, b;
};
// The launcher's palette (runner/launcher/bb_launcher.c), its tan lifted for small text.
constexpr Rgb Ground{17, 16, 15}, Rule{52, 49, 45}, Bone{216, 208, 192}, Tan{150, 143, 132},
              Dim{88, 83, 77}, Blood{186, 66, 60};
// Value colours, muted to sit with the palette above, light enough to read on Ground.
constexpr Rgb Good{126, 184, 108}, Mild{222, 186, 88}, Bad{226, 92, 76};

// Higher is better: `good` and up Good, `mild` and up Mild, below Bad.
Rgb AtLeast(float v, float good, float mild) {
    return v >= good ? Good : v >= mild ? Mild : Bad;
}
// Lower is better: up to `good` Good, up to `mild` Mild, above Bad.
Rgb AtMost(float v, float good, float mild) {
    return v <= good ? Good : v <= mild ? Mild : Bad;
}
// The thresholds. A frame rate of 28 and up holds the game's own 30; 20 to 28 plays, unevenly.
Rgb FpsColour(float fps) {
    return AtLeast(fps, 28, 20);
}
Rgb FrameMsColour(float ms) {
    return AtMost(ms, 1000.0f / 28, 50);
}
// The slowest frame of the last second: a hitch a player sees from ~100 ms.
Rgb WorstColour(float ms) {
    return AtMost(ms, 45, 100);
}
// A clock at its top rate (the port raises them at start; the system can lower them, main.c's
// watchdog sets them back): below 95% of it Mild, below 70% Bad. Unknown top: Bone.
Rgb ClockColour(int mhz, int top) {
    return top > 0 ? AtLeast(float(mhz), 0.95f * float(top), 0.7f * float(top)) : Bone;
}
// The console's temperature (the sensor main.c logs too): warm from 60 °C, hot from 75 °C.
Rgb TemperatureColour(float c) {
    return AtMost(c, 59.5f, 74.5f);
}
// What the port can still allocate: little from 512 MiB down, too little under 256 MiB.
Rgb MemoryColour(std::uint64_t free_bytes) {
    return AtLeast(float(free_bytes >> 20), 512, 256);
}
// The battery: charging, or half and more, Good; under 20% Bad.
Rgb BatteryColour(int percent, bool charging) {
    return charging ? Good : AtLeast(float(percent), 50, 20);
}

struct Canvas {
    std::vector<u8>& rgba;
    int w, h;

    void Blend(int x, int y, Rgb c, int a) {
        if (a <= 0 || x < 0 || y < 0 || x >= w || y >= h) {
            return;
        }
        a = std::min(a, 255);
        u8* p = &rgba[(std::size_t(y) * w + x) * 4];
        p[0] = u8((p[0] * (255 - a) + c.r * a + 127) / 255);
        p[1] = u8((p[1] * (255 - a) + c.g * a + 127) / 255);
        p[2] = u8((p[2] * (255 - a) + c.b * a + 127) / 255);
    }

    // A rectangle with soft (fractional) edges.
    void Fill(float x0, float y0, float x1, float y1, Rgb c, int a) {
        for (int y = int(std::floor(y0)); y < int(std::ceil(y1)); ++y) {
            const float cy = std::min(y1, float(y + 1)) - std::max(y0, float(y));
            for (int x = int(std::floor(x0)); x < int(std::ceil(x1)); ++x) {
                const float cx = std::min(x1, float(x + 1)) - std::max(x0, float(x));
                Blend(x, y, c, int(std::lround(a * std::clamp(cx, 0.0f, 1.0f) * std::clamp(cy, 0.0f, 1.0f))));
            }
        }
    }
};

u32 NextCode(const char*& p) {
    const auto c = u8(*p++);
    if (c < 0x80) {
        return c;
    }
    const int extra = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
    u32 code = c & (0x3f >> extra);
    for (int i = 0; i < extra && (u8(*p) & 0xc0) == 0x80; ++i) {
        code = code << 6 | (u8(*p++) & 0x3f);
    }
    return code;
}

class Font {
public:
    bool Load(const unsigned char* data) {
        return data && stbtt_InitFont(&info, data, stbtt_GetFontOffsetForIndex(data, 0));
    }

    float Width(const char* text, float px) const {
        return Run(nullptr, text, 0, 0, px, {}, 0);
    }

    // `text` from x on `baseline`; where it ends.
    float Draw(Canvas& c, const char* text, float x, int baseline, float px, Rgb colour, int a = 255) const {
        return Run(&c, text, x, baseline, px, colour, a);
    }

private:
    float Run(Canvas* c, const char* text, float x, int baseline, float px, Rgb colour, int a) const {
        const float scale = stbtt_ScaleForPixelHeight(&info, px);
        int previous = 0;
        std::vector<u8> bitmap;
        for (const char* p = text; *p;) {
            const int code = int(NextCode(p));
            int glyph = stbtt_FindGlyphIndex(&info, code);
            // A font without the minus sign or the ellipsis gets the plain ones, not a box.
            if (!glyph && code == 0x2212) glyph = stbtt_FindGlyphIndex(&info, '-');
            if (!glyph && code == 0x2026) glyph = stbtt_FindGlyphIndex(&info, '.');
            if (previous) {
                x += stbtt_GetGlyphKernAdvance(&info, previous, glyph) * scale;
            }
            if (c) {
                const float shift = x - std::floor(x);
                int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
                stbtt_GetGlyphBitmapBoxSubpixel(&info, glyph, scale, scale, shift, 0, &x0, &y0, &x1, &y1);
                const int w = x1 - x0, h = y1 - y0;
                if (w > 0 && h > 0 && w < 256 && h < 256) {
                    bitmap.assign(std::size_t(w) * h, 0);
                    stbtt_MakeGlyphBitmapSubpixel(&info, bitmap.data(), w, h, w, scale, scale, shift, 0, glyph);
                    for (int y = 0; y < h; ++y) {
                        for (int px2 = 0; px2 < w; ++px2) {
                            c->Blend(int(std::floor(x)) + x0 + px2, baseline + y0 + y, colour,
                                     bitmap[std::size_t(y) * w + px2] * a / 255);
                        }
                    }
                }
            }
            int advance = 0, bearing = 0;
            stbtt_GetGlyphHMetrics(&info, glyph, &advance, &bearing);
            x += advance * scale;
            previous = glyph;
        }
        return x;
    }

    stbtt_fontinfo info{};
};

std::string Format(const char* format, ...) __attribute__((format(printf, 1, 2)));
std::string Format(const char* format, ...) {
    char text[96];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    return text;
}

std::vector<u8> GroundPixels(int width, int height) {
    std::vector<u8> rgba(std::size_t(width) * height * 4, 0);
    for (std::size_t i = 0; i < rgba.size(); i += 4) {
        rgba[i] = Ground.r, rgba[i + 1] = Ground.g, rgba[i + 2] = Ground.b, rgba[i + 3] = 255;
    }
    return rgba;
}

// Corners rounded by `radius` (0: square): each row's pixels left out at both ends (the presenter
// copies the rest).
Picture Finish(std::vector<u8> rgba, int width, int height, float radius) {
    Picture out;
    auto pixels = std::make_shared<BbTrophyPopup::Pixels>();
    pixels->rgba = std::move(rgba);
    pixels->insets.assign(std::size_t(height), 0);
    for (int y = 0; y < height; ++y) {
        const float from_edge = float(std::min(y, height - 1 - y)) + 0.5f;
        if (from_edge < radius) {
            const float d = radius - from_edge;
            pixels->insets[std::size_t(y)] =
                std::uint16_t(std::lround(radius - std::sqrt(std::max(0.0f, radius * radius - d * d))));
        }
    }
    out.pixels = std::move(pixels);
    out.width = u32(width);
    out.height = u32(height);
    return out;
}

} // namespace

// The items' names, in runner/boot/bb_config.c's order.
namespace {
constexpr const char* ItemNames[] = {"framerate", "frametime", "graph", "clocks", "temperature", "memory", "battery"};
constexpr unsigned ItemCount = sizeof(ItemNames) / sizeof(ItemNames[0]);

// "off", "fps", "full", or item names comma separated.
Mode ParseMode(const char* text) {
    unsigned items = 0;
    const char* p = text ? text : "";
    while (*p) {
        while (*p == ',' || *p == ' ') ++p;
        std::size_t n = 0;
        while (p[n] && p[n] != ',' && p[n] != ' ') ++n;
        const std::string word(p, n);
        if (word == "fps") items |= Fps;
        if (word == "full" || word == "all") items |= Full;
        for (unsigned i = 0; i < ItemCount; ++i) {
            if (word == ItemNames[i]) items |= 1u << i;
        }
        p += n;
    }
    return Mode(items & Full);
}

std::string ModeText(Mode mode) {
    std::string text;
    for (unsigned i = 0; i < ItemCount; ++i) {
        if (mode & (1u << i)) text += (text.empty() ? "" : ",") + std::string(ItemNames[i]);
    }
    return text.empty() ? "off" : text;
}
} // namespace

Picture Draw(const Stats& st, Mode mode, float hold, bool closing, u32 screen_height,
             const unsigned char* font_data) {
    Picture out;
    const bool holding = hold > 0 || closing;
    Font font;
    const bool caching_shown = st.shader_line && st.shader_compiles; // in any mode
    if ((mode == Off && !holding && !caching_shown) || !screen_height || !font.Load(font_data)) {
        return out;
    }
    const float s = float(screen_height) / 1080.0f;
    const float pad = 14 * s, big = 32 * s, text = 18 * s, small = 13 * s, step = 25 * s;
    const float graph_h = 46 * s;

    const std::string fps = Format("%.0f", st.fps);
    const std::string ms = Format("%.1f ms", st.frame_ms);
    // The top line: the frame rate large, the frame time at its right (with the graph, the worst
    // frame of the last second under it); or the frame time alone, large.
    const unsigned items = mode;
    const bool rate = items & ItemFrameRate, time = items & ItemFrameTime, graph = items & ItemGraph;
    const bool top = rate || time;
    const std::string ms_big = Format("%.1f", st.frame_ms), worst = Format("worst %.0f", st.worst_ms);
    // Each value in its colour (Good, Mild, Bad); the labels stay Tan.
    const Rgb fps_colour = FpsColour(st.fps), ms_colour = FrameMsColour(st.frame_ms),
              worst_colour = WorstColour(st.worst_ms);
    struct Row {
        std::string label, value;
        Rgb colour;
    };
    std::vector<Row> rows;
    if (items & ItemClocks) {
        if (st.cpu_mhz >= 0)
            rows.push_back({"CPU clock", Format("%d MHz", st.cpu_mhz), ClockColour(st.cpu_mhz, st.cpu_top_mhz)});
        if (st.gpu_mhz >= 0)
            rows.push_back({"GPU clock", Format("%d MHz", st.gpu_mhz), ClockColour(st.gpu_mhz, st.gpu_top_mhz)});
        if (st.memory_mhz >= 0)
            rows.push_back({"Memory clock", Format("%d MHz", st.memory_mhz),
                            ClockColour(st.memory_mhz, st.memory_top_mhz)});
    }
    if ((items & ItemTemperature) && st.temperature_c > -100)
        rows.push_back({"Temperature", Format("%.0f °C", st.temperature_c), TemperatureColour(st.temperature_c)});
    if ((items & ItemMemory) && st.ram_total)
        rows.push_back({"Memory used",
                        Format("%.1f of %.1f GiB", double(st.ram_used) / (1 << 30), double(st.ram_total) / (1 << 30)),
                        MemoryColour(st.ram_total - st.ram_used)});
    if ((items & ItemBattery) && st.battery >= 0)
        rows.push_back({"Battery", Format("%d%%%s", st.battery, st.charging ? ", charging" : ""),
                        BatteryColour(st.battery, st.charging)});
    const bool lower = graph || !rows.empty();
    const char* hold_text = closing ? "Returning to the launcher…"
                                    : "Keep holding + and − to return to the launcher";

    // The width: the widest line.
    float content = 0;
    if (rate) {
        content = font.Width(fps.c_str(), big) + font.Width(" fps", text);
        if (time) content += 16 * s + font.Width(ms.c_str(), text);
    } else if (time) {
        content = font.Width(ms_big.c_str(), big) + font.Width(" ms", text);
        if (graph) content += 16 * s + font.Width(worst.c_str(), text);
    }
    if (graph) content = std::max(content, 276 * s);
    for (const auto& row : rows)
        content = std::max(content, font.Width(row.label.c_str(), text) + 28 * s + font.Width(row.value.c_str(), text));
    const std::string caching = Format("%u new", st.shader_compiles);
    if (caching_shown) {
        content = std::max(content, font.Width("Caching shaders", text) + 28 * s + font.Width(caching.c_str(), text));
    }
    if (holding) {
        content = std::max(content, font.Width(hold_text, text));
    }
    const int width = int(std::ceil(content + 2 * pad));

    // Laid out twice: measured, then drawn.
    std::vector<u8> rgba;
    int height = 0;
    for (int pass = 0; pass < 2; ++pass) {
        Canvas c{rgba, width, height};
        const bool draw = pass == 1;
        float y = pad;
        const float left = pad, right = float(width) - pad;
        if (top) {
            const int baseline = int(std::lround(y + big * 0.74f));
            if (draw && rate) {
                float x = font.Draw(c, fps.c_str(), left, baseline, big, fps_colour);
                font.Draw(c, " fps", x, baseline, text, Tan);
                if (time && !graph) {
                    font.Draw(c, ms.c_str(), right - font.Width(ms.c_str(), text), baseline, text, ms_colour);
                } else if (time) {
                    font.Draw(c, ms.c_str(), right - font.Width(ms.c_str(), text), baseline - int(text * 0.95f),
                              text, ms_colour);
                    font.Draw(c, worst.c_str(), right - font.Width(worst.c_str(), small), baseline, small,
                              worst_colour);
                }
            } else if (draw) { // the frame time alone
                const float x = font.Draw(c, ms_big.c_str(), left, baseline, big, ms_colour);
                font.Draw(c, " ms", x, baseline, text, Tan);
                if (graph)
                    font.Draw(c, worst.c_str(), right - font.Width(worst.c_str(), text), baseline, text, worst_colour);
            }
            y = float(baseline) + big * 0.26f;
        }
        if (caching_shown) {
            // Shaders being compiled into the cache (a stutter is likely meanwhile).
            const int line = int(std::lround(y + (top ? 6 * s : 0) + text * 0.78f));
            if (draw) {
                font.Draw(c, "Caching shaders", left, line, text, Tan);
                font.Draw(c, caching.c_str(), right - font.Width(caching.c_str(), text), line, text, Bone);
            }
            y = float(line) + text * 0.27f;
        }
        if (lower) {
            // The last frames' times, newest at the right: 0 to 50 ms, lines at 16.7 (60 fps) and
            // 33.3 ms (30 fps), each bar in the frame-time colours.
            const bool above = top || caching_shown;
            if (above) y += graph ? 8 * s : 10 * s;
            const float graph_top = y, bottom = graph ? y + graph_h : y, span = right - left;
            if (draw && graph) {
                c.Fill(left, graph_top, right, bottom, Rgb{12, 11, 11}, 255);
                for (const float at : {16.7f, 33.3f}) {
                    const float gy = bottom - graph_h * at / 50.0f;
                    c.Fill(left, gy, right, gy + std::max(1.0f, s), Dim, 200);
                    const char* mark = at < 20 ? "60" : "30";
                    font.Draw(c, mark, right - font.Width(mark, small * 0.85f) - 3 * s,
                              int(gy) - int(2 * s), small * 0.85f, Dim);
                }
                const std::size_t shown = std::min<std::size_t>(st.history.size(), 120);
                const float bar = span / 120.0f;
                for (std::size_t i = 0; i < shown; ++i) {
                    const float v = st.history[st.history.size() - shown + i];
                    const float x0 = right - float(shown - i) * bar;
                    const float h = graph_h * std::min(v, 50.0f) / 50.0f;
                    c.Fill(x0, bottom - h, x0 + std::max(1.0f, bar - 0.6f * s), bottom, FrameMsColour(v),
                           v > 1000.0f / 28 ? 255 : 190);
                }
            }
            if (graph) y = bottom + 10 * s;
            for (const auto& row : rows) {
                const int baseline = int(std::lround(y + text * 0.78f));
                if (draw) {
                    font.Draw(c, row.label.c_str(), left, baseline, text, Tan);
                    font.Draw(c, row.value.c_str(), right - font.Width(row.value.c_str(), text), baseline, text,
                              row.colour);
                }
                y += step;
            }
            y -= step - text * 1.05f;
        }
        if (holding) {
            if (mode != Off || caching_shown) {
                y += 9 * s;
                if (draw) c.Fill(left, y, right, y + std::max(1.0f, s), Rule, 255);
                y += 9 * s;
            }
            const int baseline = int(std::lround(y + text * 0.78f));
            if (draw) font.Draw(c, hold_text, left, baseline, text, Bone);
            y = float(baseline) + 10 * s;
            if (draw) {
                const float part = closing ? 1.0f : std::clamp(hold, 0.0f, 1.0f);
                c.Fill(left, y, right, y + 3 * s, Dim, 255);
                c.Fill(left, y, left + (right - left) * part, y + 3 * s, Blood, 255);
            }
            y += 3 * s;
        }
        if (!draw) {
            height = int(std::ceil(y + pad));
            rgba = GroundPixels(width, height);
        }
    }

    return Finish(std::move(rgba), width, height, 9 * s);
}

namespace {

// The present thread's frames: their times, the newest 256.
constexpr u32 Stamps = 256;
std::atomic<u64> stamps[Stamps];
std::atomic<u32> stamp_count{0};

u64 NowNs() {
    return u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
                   .count());
}

void FrameStats(Stats& st) {
    const u32 count = stamp_count.load(std::memory_order_acquire);
    const u32 have = std::min(count, Stamps);
    std::vector<u64> times;
    for (u32 i = count - have; i != count; ++i) {
        times.push_back(stamps[i % Stamps].load(std::memory_order_relaxed));
    }
    st.history.clear();
    for (std::size_t i = 1; i < times.size(); ++i) {
        if (times[i] > times[i - 1]) st.history.push_back(float(times[i] - times[i - 1]) / 1e6f);
    }
    const u64 now = NowNs();
    u32 frames = 0;
    float worst = 0;
    for (std::size_t i = times.size(); i-- > 0 && now - times[i] < 1000000000ull;) {
        ++frames;
        if (i > 0) worst = std::max(worst, float(times[i] - times[i - 1]) / 1e6f);
    }
    st.fps = float(frames);
    st.frame_ms = frames ? 1000.0f / float(frames) : 0;
    st.worst_ms = worst;
}

Mode ModeFromSettings() {
    // main.c sets BB_PERF_OVERLAY_ITEMS from config.ini; BB_PERF_OVERLAY (fps or full) in
    // dev/env.txt applies when it is not set.
    const char* items = std::getenv("BB_PERF_OVERLAY_ITEMS");
    return ParseMode(items && *items ? items : std::getenv("BB_PERF_OVERLAY"));
}

// config.ini shader_overlay (main.c: BB_SHADER_OVERLAY 0 or 1); off unless 1.
bool ShaderLineFromSettings() {
    const char* v = std::getenv("BB_SHADER_OVERLAY");
    return v && !std::strcmp(v, "1");
}

// The clocks, the temperature and the battery from the console's services, opened once.
struct Sampler {
    ClkrstSession clocks[3]{};
    bool clock_open[3]{};
    TsSession sensor{};
    bool sensor_open = false, sensor_old = false, battery = false;

    int top_mhz[3] = {-1, -1, -1}; // each clock's top offered rate (the colours)

    Sampler() {
        if (R_SUCCEEDED(clkrstInitialize())) {
            const PcvModuleId ids[3] = {PcvModuleId_CpuBus, PcvModuleId_GPU, PcvModuleId_EMC};
            for (int i = 0; i < 3; ++i) {
                clock_open[i] = R_SUCCEEDED(clkrstOpenSession(&clocks[i], ids[i], 3));
                u32 rates[32] = {};
                s32 count = 0;
                PcvClockRatesListType type{};
                if (clock_open[i] && R_SUCCEEDED(clkrstGetPossibleClockRates(&clocks[i], rates, 32, &type, &count))) {
                    for (s32 k = 0; k < count && k < 32; ++k) top_mhz[i] = std::max(top_mhz[i], int(rates[k] / 1000000));
                }
            }
        }
        if (R_SUCCEEDED(tsInitialize())) {
            if (hosversionAtLeast(10, 0, 0))
                sensor_open = R_SUCCEEDED(tsOpenSession(&sensor, TsDeviceCode_LocationExternal));
            else
                sensor_old = true;
        }
        battery = R_SUCCEEDED(psmInitialize());
        std::printf("Performance overlay: clocks %d%d%d, temperature %s, battery %s\n", clock_open[0],
                    clock_open[1], clock_open[2], sensor_open || sensor_old ? "yes" : "no",
                    battery ? "yes" : "no");
    }

    void Update(Stats& st) {
        int* mhz[3] = {&st.cpu_mhz, &st.gpu_mhz, &st.memory_mhz};
        int* top[3] = {&st.cpu_top_mhz, &st.gpu_top_mhz, &st.memory_top_mhz};
        for (int i = 0; i < 3; ++i) {
            u32 hz = 0;
            if (clock_open[i] && R_SUCCEEDED(clkrstGetClockRate(&clocks[i], &hz))) *mhz[i] = int(hz / 1000000);
            *top[i] = top_mhz[i];
        }
        if (sensor_open) {
            float t = 0;
            if (R_SUCCEEDED(tsSessionGetTemperature(&sensor, &t))) st.temperature_c = t;
        } else if (sensor_old) {
            s32 t = 0;
            if (R_SUCCEEDED(tsGetTemperature(TsLocation_External, &t))) st.temperature_c = float(t);
        }
        if (battery) {
            u32 percent = 0;
            PsmChargerType charger{};
            if (R_SUCCEEDED(psmGetBatteryChargePercentage(&percent))) st.battery = int(percent);
            if (R_SUCCEEDED(psmGetChargerType(&charger))) st.charging = charger != PsmChargerType_Unconnected;
        }
        // The port's own memory, what it can still allocate (bb_switch_memtrack.c: the heap's
        // free space and the big-allocation region's, re-read at most every 250 ms).
        const u64 total = heapGetTotalSize();
        const u64 free_bytes = bb_host_heap_free ? bb_host_heap_free() : 0;
        if (bb_host_heap_free && total && free_bytes <= total) st.ram_total = total, st.ram_used = total - free_bytes;
    }
};

float Hold() {
    return bb_switch_close_hold ? bb_switch_close_hold() : 0.0f;
}

std::mutex mutex;
Picture shown;    // the panel to copy, and its serial
u64 shown_serial = 0;
u32 screen_width = 0, screen_height = 0;

// The in-game menu's choice (bb_switch_perf_overlay_set_mode); -1 none yet.
std::atomic<int> live_mode{-1};
// The in-game menu's shader overlay (bb_switch_perf_overlay_set_shaders): 0, 1, or -1.
std::atomic<int> live_shaders{-1};

// Stop() ends the worker before the port relaunches itself for the launcher.
std::atomic<bool> worker_stop{false};
std::atomic<bool> worker_running{false};

void Worker(Mode mode, bool shader_line) {
    // `mode` is the start's (config.ini); the in-game menu changes it while the game runs.
    std::size_t size = 0;
    const auto* font = static_cast<const unsigned char*>(bb_switch_shared_font(0, &size)); // Standard
    if (!font) {
        std::printf("Performance overlay: no system font; nothing shown\n");
        return;
    }
    Sampler sampler;
    Stats stats;
    stats.shader_line = shader_line;
    auto next = std::chrono::steady_clock::now();
    int last_hold = -1;
    u32 last_width = 0, last_height = 0;
    u32 last_compiles = 0, previous_compiles = 0;
    bool sampled_compiles = false; // the first sample only sets the base (the boot's compiles)
    while (!worker_stop.load(std::memory_order_acquire)) {
        const float hold = Hold();
        const int hold_step = int(hold * 60); // redrawn as it moves, not every frame
        auto now = std::chrono::steady_clock::now();
        bool redraw = hold_step != last_hold;
        if (const int want = live_mode.load(std::memory_order_acquire); want >= 0 && Mode(want) != mode) {
            mode = Mode(want);
            next = now; // sampled at once
            redraw = true;
        }
        if (const int want = live_shaders.load(std::memory_order_acquire);
            want >= 0 && (want != 0) != stats.shader_line) {
            stats.shader_line = want != 0;
            next = now;
            redraw = true;
        }
        const bool counting = mode != Off || stats.shader_line;
        if (counting && now >= next) {
            const u32 shown_compiles = stats.shader_compiles;
            if (mode != Off) {
                sampler.Update(stats);
                FrameStats(stats);
            }
            // Compiles in the last two samples (about a second).
            const u32 compiles = Vulkan::g_bb_compiles.load(std::memory_order_relaxed) +
                                 Vulkan::g_bb_late_compiles.load(std::memory_order_relaxed);
            const u32 recent = sampled_compiles ? compiles - last_compiles : 0;
            stats.shader_compiles = recent + previous_compiles;
            previous_compiles = recent;
            last_compiles = compiles;
            sampled_compiles = true;
            next = now + std::chrono::milliseconds(500);
            // With the overlay off, redrawn only when the shader line changes.
            redraw |= mode != Off || stats.shader_compiles != shown_compiles;
        } else if (!counting) {
            // Nothing counted meanwhile: the next sample only sets the base again.
            sampled_compiles = false;
            previous_compiles = 0;
            stats.shader_compiles = 0;
        }
        u32 width, height;
        {
            std::scoped_lock lock{mutex};
            width = screen_width;
            height = screen_height;
        }
        redraw |= width != last_width || height != last_height;
        if (redraw && height) {
            Picture panel = Draw(stats, mode, hold, hold >= 1.0f, height, font);
            std::scoped_lock lock{mutex};
            shown = std::move(panel);
            ++shown_serial;
        }
        last_hold = hold_step;
        last_width = width;
        last_height = height;
        std::this_thread::sleep_for(std::chrono::milliseconds(hold > 0 ? 16 : 50));
    }
}

} // namespace

void Frame() {
    const u32 i = stamp_count.load(std::memory_order_relaxed);
    stamps[i % Stamps].store(NowNs(), std::memory_order_relaxed);
    stamp_count.store(i + 1, std::memory_order_release);
}

bool Current(u32 screen_width_now, u32 screen_height_now, s32 below, BbTrophyPopup::View& view) {
    static std::once_flag started;
    std::call_once(started, [] {
        const Mode mode = ModeFromSettings();
        const bool shader_line = ShaderLineFromSettings();
        std::printf("Performance overlay: %s, shader line %s\n", ModeText(mode).c_str(), shader_line ? "on" : "off");
        worker_running = true;
        std::thread([mode, shader_line] {
            Worker(mode, shader_line); // off: only the hold and the shader line
            worker_running = false;
        }).detach();
    });
    std::scoped_lock lock{mutex};
    screen_width = screen_width_now;
    screen_height = screen_height_now;
    if (!shown.pixels) {
        return false;
    }
    // The top right, under the trophy popup while one shows.
    const s32 margin = s32(std::lround(32.0 * screen_height_now / 1080.0));
    view.pixels = shown.pixels;
    view.width = shown.width;
    view.height = shown.height;
    view.x = s32(screen_width_now) - margin - s32(shown.width);
    view.y = below > 0 ? below + margin / 2 : margin;
    view.serial = shown_serial;
    return true;
}

// The worker ends (within ~50 ms) before the port relaunches itself for the launcher.
void Stop() {
    worker_stop = true;
    for (int i = 0; i < 50 && worker_running.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

} // namespace BbPerfOverlay

// The in-game menu's choice of overlay ("off", "fps" or "full"), at once.
extern "C" void bb_switch_perf_overlay_set_mode(const char* value) {
    using namespace BbPerfOverlay;
    live_mode.store(int(ParseMode(value)), std::memory_order_release);
}

// The in-game menu's items ("framerate,graph", or "off"), at once. The menu calls it when the
// renderer has it (weak there), else set_mode with fps or full.
extern "C" void bb_switch_perf_overlay_set_items(const char* value) {
    bb_switch_perf_overlay_set_mode(value);
}

// The in-game menu's shader overlay (config.ini shader_overlay), at once.
extern "C" void bb_switch_perf_overlay_set_shaders(int on) {
    BbPerfOverlay::live_shaders.store(on ? 1 : 0, std::memory_order_release);
}

extern "C" {
// runner/launcher/bb_ingame_switch.c: the in-game menu's panel (weak: none without the runner).
int bb_ingame_menu_frame(std::uint32_t screen_height, std::uint64_t* seen,
                         void (*copy)(const std::uint32_t* pixels, int width, int height, void* context),
                         void* context) __attribute__((weak));
}

namespace BbIngamePanel {
namespace {
std::shared_ptr<BbTrophyPopup::Pixels> panel;
std::uint32_t panel_width = 0, panel_height = 0;
std::uint64_t panel_serial = 0;

void CopyPanel(const std::uint32_t* pixels, int width, int height, void*) {
    // v30: the panel copy must never throw: in v29 make_shared/assign ran out of host memory
    // when the in-game menu opened and std::bad_alloc escaped into the C menu code
    // (std::terminate). On failure the previous panel (or none) stays.
    std::shared_ptr<BbTrophyPopup::Pixels> p;
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(pixels); // RGBA8, red first
    try {
        if (!pixels || width <= 0 || height <= 0) return;
        p = std::make_shared<BbTrophyPopup::Pixels>();
        p->rgba.assign(bytes, bytes + std::size_t(width) * height * 4);
        p->insets.assign(std::size_t(height), 0);
    } catch (const std::exception& e) {
        static std::atomic<unsigned> failures{0};
        if (failures.fetch_add(1, std::memory_order_relaxed) < 8)
            std::fprintf(stderr, "v30: in-game menu panel copy failed (%s, %dx%d): menu panel skipped\n",
                         e.what(), width, height);
        return;
    }
    panel = std::move(p);
    panel_width = std::uint32_t(width);
    panel_height = std::uint32_t(height);
}
} // namespace

bool Current(std::uint32_t screen_width, std::uint32_t screen_height, BbTrophyPopup::View& view) {
    if (!bb_ingame_menu_frame || !bb_ingame_menu_frame(screen_height, &panel_serial, CopyPanel, nullptr)) {
        panel.reset();
        return false;
    }
    if (!panel) {
        return false;
    }
    view.pixels = panel;
    view.width = panel_width;
    view.height = panel_height;
    view.x = std::int32_t(screen_width) - std::int32_t(panel_width);
    view.y = 0;
    view.serial = panel_serial;
    return true;
}
} // namespace BbIngamePanel
