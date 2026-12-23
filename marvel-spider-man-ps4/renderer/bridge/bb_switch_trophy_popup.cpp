// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the trophy popup. The runner (runner/hle/bb_switch_trophy.inc) hands over
// each unlock: its id, its grade and name (known only with the player's own trophy key) and its
// icon, a PNG from the game's trophy file. A worker thread draws the panel as the PlayStation lays
// it out (icon; the grade's cup before the name; "Trophy earned!") in the console's
// own font (pl shared fonts through stb_truetype), and the presenter copies it over the top right
// of the screen, sliding in and out, one at a time. The grade's cup is shadPS4's icon for it,
// shipped in the RomFS (romfs:/trophy-icons/<grade>.png).
// Bloodborne's HUD leaves the top right empty; the top left holds the health bar.
#include "bbport_trophy_popup.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <miniz.h>

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "../../third_party/stb/stb_truetype.h"

extern "C" {
// bridge/bb_switch_shared_font.c: the console's font of this PlSharedFontType, or null.
const void* bb_switch_shared_font(int type, std::size_t* size);
void bb_switch_trophy_popup(std::int32_t id, std::int32_t grade, const char* name, const void* icon,
                            std::size_t icon_size);
// runner/audio/bb_switch_trophy_sound.c: the trophy sound, played as a popup appears
// (as shadPS4 does). Weak: a build without the runner's sound has none.
void bb_switch_trophy_sound_play(void) __attribute__((weak));
}

namespace BbTrophyPopup {
namespace {

using u8 = std::uint8_t;
using u32 = std::uint32_t;
using s32 = std::int32_t;
using u64 = std::uint64_t;
using Clock = std::chrono::steady_clock;

constexpr double SlideSeconds = 0.3, HoldSeconds = 4.4, GapSeconds = 0.4;
constexpr std::size_t MaxWaiting = 64, MaxIcon = 4u << 20;

struct Unlock {
    u64 ticket = 0;
    s32 id = -1, grade = 0;
    std::string name;
    std::vector<u8> icon;
};

struct Image {
    std::shared_ptr<const Pixels> pixels;
    u32 width = 0, height = 0, screen_width = 0, screen_height = 0;
    u64 ticket = 0, serial = 0;
};

// ---------------------------------------------------------------------------------------------
// PNG (non-interlaced, any colour type and bit depth) to RGBA8, inflated by miniz.

u32 Be32(const u8* p) {
    return u32(p[0]) << 24 | u32(p[1]) << 16 | u32(p[2]) << 8 | u32(p[3]);
}

bool DecodePng(const std::vector<u8>& file, std::vector<u8>& rgba, u32& width, u32& height) {
    static const u8 signature[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    if (file.size() < 8 + 25 || std::memcmp(file.data(), signature, 8) != 0) {
        return false;
    }
    u32 depth = 0, type = 0, interlace = 1, palette_size = 0;
    u8 palette[256][4] = {};
    width = height = 0;
    std::vector<u8> idat;
    for (std::size_t at = 8; at + 12 <= file.size();) {
        const u32 length = Be32(&file[at]);
        if (length > file.size() - at - 12) {
            return false;
        }
        const u8* name = &file[at + 4];
        const u8* data = &file[at + 8];
        if (!std::memcmp(name, "IHDR", 4) && length >= 13) {
            width = Be32(data);
            height = Be32(data + 4);
            depth = data[8];
            type = data[9];
            interlace = data[12];
            if (data[10] != 0 || data[11] != 0) {
                return false;
            }
        } else if (!std::memcmp(name, "PLTE", 4)) {
            palette_size = std::min<u32>(length / 3, 256);
            for (u32 i = 0; i < palette_size; ++i) {
                std::memcpy(palette[i], data + 3 * i, 3);
                palette[i][3] = 255;
            }
        } else if (!std::memcmp(name, "tRNS", 4) && type == 3) {
            for (u32 i = 0; i < std::min<u32>(length, 256); ++i) {
                palette[i][3] = data[i];
            }
        } else if (!std::memcmp(name, "IDAT", 4)) {
            idat.insert(idat.end(), data, data + length);
        } else if (!std::memcmp(name, "IEND", 4)) {
            break;
        }
        at += 12 + std::size_t(length);
    }
    u32 channels = 0;
    switch (type) {
    case 0: case 3: channels = 1; break;
    case 2: channels = 3; break;
    case 4: channels = 2; break;
    case 6: channels = 4; break;
    default: return false;
    }
    const bool depth_ok = depth == 8 || (depth == 16 && type != 3) ||
                          ((depth == 1 || depth == 2 || depth == 4) && (type == 0 || type == 3));
    if (!depth_ok || interlace != 0 || width == 0 || height == 0 || width > 4096 || height > 4096 ||
        idat.empty() || (type == 3 && palette_size == 0)) {
        return false;
    }
    const u32 bits = channels * depth;
    const std::size_t stride = (std::size_t(width) * bits + 7) / 8;
    const std::size_t unit = std::max<u32>(1, bits / 8);
    std::size_t length = 0;
    void* inflated = tinfl_decompress_mem_to_heap(idat.data(), idat.size(), &length,
                                                  TINFL_FLAG_PARSE_ZLIB_HEADER);
    if (!inflated) {
        return false;
    }
    const std::unique_ptr<void, void (*)(void*)> owned(inflated, mz_free);
    const u8* raw = static_cast<const u8*>(inflated);
    if (length < (stride + 1) * height) {
        return false;
    }
    std::vector<u8> prev(stride, 0), row(stride, 0);
    rgba.assign(std::size_t(width) * height * 4, 0);
    for (u32 y = 0; y < height; ++y) {
        const u8* in = raw + std::size_t(y) * (stride + 1);
        const u8 filter = *in++;
        for (std::size_t i = 0; i < stride; ++i) {
            const int a = i >= unit ? row[i - unit] : 0;
            const int b = prev[i];
            const int c = i >= unit ? prev[i - unit] : 0;
            int v = in[i];
            switch (filter) {
            case 0: break;
            case 1: v += a; break;
            case 2: v += b; break;
            case 3: v += (a + b) / 2; break;
            case 4: {
                const int p = a + b - c, pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
                v += pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
                break;
            }
            default: return false;
            }
            row[i] = u8(v);
        }
        u8* out = &rgba[std::size_t(y) * width * 4];
        for (u32 x = 0; x < width; ++x, out += 4) {
            const auto sample = [&](u32 channel) -> u32 {
                if (depth == 8) {
                    return row[std::size_t(x) * channels + channel];
                }
                if (depth == 16) {
                    return row[(std::size_t(x) * channels + channel) * 2];
                }
                const std::size_t bit = std::size_t(x) * depth;
                return (row[bit / 8] >> (8 - depth - bit % 8)) & ((1u << depth) - 1);
            };
            switch (type) {
            case 0: {
                u32 v = sample(0);
                if (depth < 8) {
                    v = v * 255 / ((1u << depth) - 1);
                }
                out[0] = out[1] = out[2] = u8(v);
                out[3] = 255;
                break;
            }
            case 2:
                out[0] = u8(sample(0)), out[1] = u8(sample(1)), out[2] = u8(sample(2)), out[3] = 255;
                break;
            case 3:
                if (const u32 i = sample(0); i < palette_size) {
                    std::memcpy(out, palette[i], 4);
                }
                break;
            case 4:
                out[0] = out[1] = out[2] = u8(sample(0));
                out[3] = u8(sample(1));
                break;
            default:
                for (u32 k = 0; k < 4; ++k) {
                    out[k] = u8(sample(k));
                }
                break;
            }
        }
        std::swap(prev, row);
    }
    return true;
}

// ---------------------------------------------------------------------------------------------
// Drawing.

struct Canvas {
    std::vector<u8> rgba;
    int width = 0, height = 0;

    void Fill(int x0, int y0, int x1, int y1, const u8 (&colour)[3]) {
        x0 = std::max(x0, 0), y0 = std::max(y0, 0);
        x1 = std::min(x1, width), y1 = std::min(y1, height);
        for (int y = y0; y < y1; ++y) {
            for (int x = x0; x < x1; ++x) {
                u8* p = &rgba[(std::size_t(y) * width + x) * 4];
                p[0] = colour[0], p[1] = colour[1], p[2] = colour[2], p[3] = 255;
            }
        }
    }
    void Blend(int x, int y, const u8 (&colour)[3], u32 alpha) {
        if (x < 0 || y < 0 || x >= width || y >= height || alpha == 0) {
            return;
        }
        u8* p = &rgba[(std::size_t(y) * width + x) * 4];
        for (int k = 0; k < 3; ++k) {
            p[k] = u8((p[k] * (255 - alpha) + colour[k] * alpha + 127) / 255);
        }
    }
};

// The icon, box-filtered to size x size and laid over the panel at (left, top).
void DrawIcon(Canvas& canvas, const std::vector<u8>& icon, u32 icon_w, u32 icon_h, int left, int top,
              int size) {
    for (int dy = 0; dy < size; ++dy) {
        const u32 sy0 = u32(u64(dy) * icon_h / size);
        const u32 sy1 = std::max(sy0 + 1, u32(u64(dy + 1) * icon_h / size));
        for (int dx = 0; dx < size; ++dx) {
            const u32 sx0 = u32(u64(dx) * icon_w / size);
            const u32 sx1 = std::max(sx0 + 1, u32(u64(dx + 1) * icon_w / size));
            u64 sum[4] = {};
            for (u32 sy = sy0; sy < sy1; ++sy) {
                for (u32 sx = sx0; sx < sx1; ++sx) {
                    const u8* p = &icon[(std::size_t(sy) * icon_w + sx) * 4];
                    sum[0] += u64(p[0]) * p[3], sum[1] += u64(p[1]) * p[3], sum[2] += u64(p[2]) * p[3];
                    sum[3] += p[3];
                }
            }
            if (sum[3] == 0) {
                continue;
            }
            const u8 colour[3] = {u8(sum[0] / sum[3]), u8(sum[1] / sum[3]), u8(sum[2] / sum[3])};
            canvas.Blend(left + dx, top + dy, colour, u32(sum[3] / (u64(sy1 - sy0) * (sx1 - sx0))));
        }
    }
}

std::vector<u32> Codepoints(const std::string& text) {
    std::vector<u32> out;
    for (std::size_t i = 0; i < text.size();) {
        const u32 c = u8(text[i]);
        const auto more = [&](std::size_t k) { return u32(u8(text[i + k])) & 0x3f; };
        if (c < 0x80) {
            out.push_back(c), i += 1;
        } else if ((c >> 5) == 6 && i + 1 < text.size()) {
            out.push_back((c & 0x1f) << 6 | more(1)), i += 2;
        } else if ((c >> 4) == 14 && i + 2 < text.size()) {
            out.push_back((c & 0x0f) << 12 | more(1) << 6 | more(2)), i += 3;
        } else if ((c >> 3) == 30 && i + 3 < text.size()) {
            out.push_back((c & 0x07) << 18 | more(1) << 12 | more(2) << 6 | more(3)), i += 4;
        } else {
            out.push_back(0xfffd), i += 1;
        }
    }
    return out;
}

struct Glyph {
    const stbtt_fontinfo* font;
    int index;
    float scale;
};

class Fonts {
public:
    void Load() {
        // PS4 languages (BB_LANGUAGE, as the runner's trophy list): 9 Korean, 10 Chinese
        // (traditional), 11 Chinese (simplified). The others start with the standard font.
        const char* language = std::getenv("BB_LANGUAGE");
        const int code = language ? std::atoi(language) : 1;
        std::vector<int> order{0, 1, 2, 3, 4};
        const int first = code == 9 ? 4 : code == 10 ? 3 : code == 11 ? 1 : 0;
        std::stable_partition(order.begin(), order.end(), [&](int t) { return t == first; });
        for (const int type : order) {
            std::size_t size = 0;
            const auto* data = static_cast<const unsigned char*>(bb_switch_shared_font(type, &size));
            stbtt_fontinfo info{};
            if (data && stbtt_InitFont(&info, data, stbtt_GetFontOffsetForIndex(data, 0))) {
                fonts.push_back(info);
            }
        }
        std::printf("Trophy popups: %zu system fonts%s\n", fonts.size(),
                    fonts.empty() ? " (none: the popups show the icon only)" : "");
    }

    bool Empty() const {
        return fonts.empty();
    }

    // The line in glyphs at `pixels` high, cut to `max_width` with "..." if it is wider.
    std::vector<Glyph> Line(const std::string& text, float pixels, float max_width) const {
        std::vector<u32> codes = Codepoints(text);
        std::vector<Glyph> line = Shape(codes, pixels);
        if (Width(line) <= max_width) {
            return line;
        }
        while (!codes.empty()) {
            codes.pop_back();
            while (!codes.empty() && codes.back() == ' ') {
                codes.pop_back();
            }
            std::vector<u32> cut = codes;
            cut.insert(cut.end(), {'.', '.', '.'});
            line = Shape(cut, pixels);
            if (Width(line) <= max_width) {
                return line;
            }
        }
        return {};
    }

    static float Width(const std::vector<Glyph>& line) {
        float x = 0;
        for (std::size_t i = 0; i < line.size(); ++i) {
            x += Advance(line, i);
        }
        return x;
    }

    static void Draw(Canvas& canvas, const std::vector<Glyph>& line, float x, int baseline,
                     const u8 (&colour)[3]) {
        std::vector<u8> bitmap;
        for (std::size_t i = 0; i < line.size(); ++i) {
            const Glyph& g = line[i];
            const float shift = x - std::floor(x);
            int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
            stbtt_GetGlyphBitmapBoxSubpixel(g.font, g.index, g.scale, g.scale, shift, 0, &x0, &y0, &x1, &y1);
            const int w = x1 - x0, h = y1 - y0;
            if (w > 0 && h > 0 && w < 512 && h < 512) {
                bitmap.assign(std::size_t(w) * h, 0);
                stbtt_MakeGlyphBitmapSubpixel(g.font, bitmap.data(), w, h, w, g.scale, g.scale, shift, 0,
                                              g.index);
                const int left = int(std::floor(x)) + x0, top = baseline + y0;
                for (int y = 0; y < h; ++y) {
                    for (int px = 0; px < w; ++px) {
                        canvas.Blend(left + px, top + y, colour, bitmap[std::size_t(y) * w + px]);
                    }
                }
            }
            x += Advance(line, i);
        }
    }

private:
    std::vector<Glyph> Shape(const std::vector<u32>& codes, float pixels) const {
        std::vector<Glyph> line;
        for (const u32 code : codes) {
            const stbtt_fontinfo* font = &fonts[0];
            int index = 0;
            for (const auto& f : fonts) {
                if ((index = stbtt_FindGlyphIndex(&f, int(code))) != 0) {
                    font = &f;
                    break;
                }
            }
            line.push_back({font, index, stbtt_ScaleForPixelHeight(font, pixels)});
        }
        return line;
    }

    static float Advance(const std::vector<Glyph>& line, std::size_t i) {
        const Glyph& g = line[i];
        int advance = 0, bearing = 0;
        stbtt_GetGlyphHMetrics(g.font, g.index, &advance, &bearing);
        float x = advance * g.scale;
        if (i + 1 < line.size() && line[i + 1].font == g.font) {
            x += stbtt_GetGlyphKernAdvance(g.font, g.index, line[i + 1].index) * g.scale;
        }
        return x;
    }

    std::vector<stbtt_fontinfo> fonts;
};

// The grade icons, from the folder the runner names (BB_TROPHY_ICON_DIR): platinum.png,
// gold.png, silver.png and bronze.png, shadPS4's, shipped in the NRO's RomFS
// (romfs:/trophy-icons). A grade whose icon cannot be read has none.
struct GradeIcons {
    std::vector<u8> rgba[5];
    u32 width[5] = {}, height[5] = {};

    void Load() {
        const char* dir = std::getenv("BB_TROPHY_ICON_DIR");
        if (!dir || !*dir) {
            return;
        }
        static const char* const names[5] = {nullptr, "platinum", "gold", "silver", "bronze"};
        int found = 0;
        for (int g = 1; g <= 4; ++g) {
            const std::string path = std::string(dir) + "/" + names[g] + ".png";
            std::FILE* f = std::fopen(path.c_str(), "rb");
            if (!f) {
                continue;
            }
            std::vector<u8> file;
            u8 chunk[16384];
            std::size_t n = 0;
            while (file.size() <= MaxIcon && (n = std::fread(chunk, 1, sizeof(chunk), f)) > 0) {
                file.insert(file.end(), chunk, chunk + n);
            }
            std::fclose(f);
            if (file.size() <= MaxIcon && DecodePng(file, rgba[g], width[g], height[g])) {
                ++found;
            } else {
                rgba[g].clear();
                std::printf("Trophy popups: %s is not a PNG the popup can read\n", path.c_str());
            }
        }
        std::printf("Trophy popups: %d of 4 grade icons from %s%s\n", found, dir,
                    found == 4 ? "" : " (no cup for the others)");
    }

    bool Has(s32 grade) const {
        return grade >= 1 && grade <= 4 && !rgba[grade].empty();
    }
};

// The panel for a screen `screen_height` pixels tall (sized for 1080 and scaled), laid out as the
// PlayStation's: the trophy's icon; the grade's cup (GradeIcons) before the name; "Trophy earned!"
// under it. Without the trophy key there is no name or grade: the icon and "Trophy earned!".
Image Compose(const Unlock& unlock, const Fonts& fonts, const GradeIcons& grades, u32 screen_width,
              u32 screen_height) {
    static const u8 background[3] = {30, 29, 34}, edge_colour[3] = {86, 84, 94}, slot[3] = {44, 43, 50};
    static const u8 name_colour[3] = {244, 244, 246}, earned_colour[3] = {150, 150, 158};
    static const char earned[] = "Trophy earned!";
    const float s = std::max(0.4f, float(screen_height) / 1080.0f);
    const auto px = [&](float v) { return std::max(1, int(std::lround(v * s))); };

    Canvas canvas;
    canvas.width = px(640), canvas.height = px(112);
    canvas.rgba.assign(std::size_t(canvas.width) * canvas.height * 4, 0);
    auto pixels = std::make_shared<Pixels>();
    pixels->insets.assign(std::size_t(canvas.height), 0);
    // The rounded panel and its edge, smoothed on the inside. Outside the corners nothing is
    // drawn: the presenter's copy leaves those pixels out (insets), so the game shows there.
    const float half_w = float(canvas.width) * 0.5f, half_h = float(canvas.height) * 0.5f;
    const float radius = 14.0f * s, edge = std::max(1.0f, 1.5f * s);
    for (int y = 0; y < canvas.height; ++y) {
        int inset = 0;
        for (int x = 0; x < canvas.width; ++x) {
            const float qx = std::fabs(float(x) + 0.5f - half_w) - (half_w - radius);
            const float qy = std::fabs(float(y) + 0.5f - half_h) - (half_h - radius);
            const float d = std::hypot(std::max(qx, 0.0f), std::max(qy, 0.0f)) +
                            std::min(std::max(qx, qy), 0.0f) - radius;
            if (d > 0.0f) {
                if (x < canvas.width / 2) {
                    inset = x + 1;
                }
                continue;
            }
            const float b = std::clamp(d + edge + 0.5f, 0.0f, 1.0f);
            u8* p = &canvas.rgba[(std::size_t(y) * canvas.width + x) * 4];
            for (int c = 0; c < 3; ++c) {
                p[c] = u8(std::lround(background[c] + (edge_colour[c] - background[c]) * b));
            }
            p[3] = 255;
        }
        pixels->insets[std::size_t(y)] = std::uint16_t(inset);
    }

    const int icon_size = px(74), icon_left = px(20), icon_top = (canvas.height - icon_size) / 2;
    canvas.Fill(icon_left, icon_top, icon_left + icon_size, icon_top + icon_size, slot);
    std::vector<u8> icon;
    u32 icon_w = 0, icon_h = 0;
    if (!unlock.icon.empty() && DecodePng(unlock.icon, icon, icon_w, icon_h)) {
        DrawIcon(canvas, icon, icon_w, icon_h, icon_left, icon_top, icon_size);
    }

    const int text_left = icon_left + icon_size + px(18), right = canvas.width - px(22);
    const bool graded = unlock.grade >= 1 && unlock.grade <= 4;
    if (graded || !unlock.name.empty()) {
        const int baseline = px(52);
        int name_left = text_left;
        if (graded && grades.Has(unlock.grade)) {
            const int size = px(32);
            DrawIcon(canvas, grades.rgba[unlock.grade], grades.width[unlock.grade],
                     grades.height[unlock.grade], text_left, baseline - px(28), size);
            name_left += size + px(8);
        }
        if (!fonts.Empty()) {
            Fonts::Draw(canvas, fonts.Line(unlock.name, 30.0f * s, float(right - name_left)),
                        float(name_left), baseline, name_colour);
            Fonts::Draw(canvas, fonts.Line(earned, 22.0f * s, float(right - text_left)), float(text_left),
                        px(84), earned_colour);
        }
    } else if (!fonts.Empty()) {
        Fonts::Draw(canvas, fonts.Line(earned, 30.0f * s, float(right - text_left)), float(text_left),
                    canvas.height / 2 + px(10), name_colour);
    }

    pixels->rgba = std::move(canvas.rgba);
    Image image;
    image.pixels = std::move(pixels);
    image.width = u32(canvas.width), image.height = u32(canvas.height);
    image.screen_width = screen_width, image.screen_height = screen_height;
    image.ticket = unlock.ticket;
    return image;
}

// ---------------------------------------------------------------------------------------------
// The queue: the runner's thread adds, the worker draws the first, the present thread shows it.

std::mutex mutex;
std::condition_variable wake;
std::deque<Unlock> waiting; // [0] is shown or drawn next
Image image;                // waiting[0] drawn
u64 next_ticket = 1, next_serial = 1;
u32 want_width = 0, want_height = 0;
bool showing = false;
Clock::time_point shown_at{}, next_start{};
std::atomic<std::size_t> pending{0};
std::once_flag started;

bool NeedsDrawing() {
    return !waiting.empty() && want_height != 0 &&
           (image.ticket != waiting.front().ticket || image.screen_width != want_width ||
            image.screen_height != want_height);
}

// Stop() ends the worker before the port relaunches itself for the launcher.
bool worker_stop; // under mutex
std::atomic<bool> worker_running{false};

void Worker() {
    Fonts fonts;
    fonts.Load();
    GradeIcons grades;
    grades.Load();
    std::unique_lock lock{mutex};
    for (;;) {
        wake.wait(lock, [] { return worker_stop || NeedsDrawing(); });
        if (worker_stop) {
            break;
        }
        const Unlock unlock = waiting.front();
        const u32 width = want_width, height = want_height;
        lock.unlock();
        Image drawn = Compose(unlock, fonts, grades, width, height);
        lock.lock();
        if (!waiting.empty() && waiting.front().ticket == drawn.ticket) {
            drawn.serial = next_serial++;
            image = std::move(drawn);
        }
    }
}

double Ease(double t) { // smoothstep
    t = std::clamp(t, 0.0, 1.0);
    return t * t * (3.0 - 2.0 * t);
}

} // namespace

bool Current(u32 screen_width, u32 screen_height, View& view) {
    if (pending.load(std::memory_order_acquire) == 0) {
        return false;
    }
    std::scoped_lock lock{mutex};
    if (want_width != screen_width || want_height != screen_height) {
        want_width = screen_width, want_height = screen_height;
        wake.notify_one();
    }
    if (waiting.empty() || image.ticket != waiting.front().ticket || !image.pixels) {
        return false; // still being drawn
    }
    const auto now = Clock::now();
    if (!showing) {
        if (now < next_start) {
            return false;
        }
        showing = true;
        shown_at = now;
        if (bb_switch_trophy_sound_play) {
            bb_switch_trophy_sound_play();
        }
    }
    const double t = std::chrono::duration<double>(now - shown_at).count();
    if (t >= 2 * SlideSeconds + HoldSeconds) {
        waiting.pop_front();
        image = {};
        showing = false;
        next_start = now + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(GapSeconds));
        pending.store(waiting.size(), std::memory_order_release);
        wake.notify_one();
        return false;
    }
    const double in = t < SlideSeconds ? Ease(t / SlideSeconds)
                      : t > SlideSeconds + HoldSeconds ? 1.0 - Ease((t - SlideSeconds - HoldSeconds) / SlideSeconds)
                                                       : 1.0;
    const int margin = std::max(1, int(std::lround(32.0 * screen_height / 1080.0)));
    view.pixels = image.pixels;
    view.width = image.width, view.height = image.height;
    const s32 left = s32(screen_width) - margin - s32(image.width);
    view.x = left + s32(std::lround((1.0 - in) * double(image.width + margin)));
    view.y = margin;
    view.serial = image.serial;
    return true;
}

// The worker ends before the port relaunches itself for the launcher.
void Stop() {
    {
        std::scoped_lock lock{mutex};
        worker_stop = true;
    }
    wake.notify_all();
    for (int i = 0; i < 50 && worker_running.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

} // namespace BbTrophyPopup

extern "C" void bb_switch_trophy_popup(std::int32_t id, std::int32_t grade, const char* name,
                                       const void* icon, std::size_t icon_size) {
    using namespace BbTrophyPopup;
    Unlock unlock;
    unlock.id = id, unlock.grade = grade;
    if (name) {
        unlock.name = std::string(name, strnlen(name, 512));
    }
    if (icon && icon_size > 0 && icon_size <= MaxIcon) {
        const auto* bytes = static_cast<const u8*>(icon);
        unlock.icon.assign(bytes, bytes + icon_size);
    }
    std::call_once(started, [] {
        worker_running = true;
        std::thread([] {
            Worker();
            worker_running = false;
        }).detach();
    });
    std::scoped_lock lock{mutex};
    if (waiting.size() >= MaxWaiting) {
        return;
    }
    unlock.ticket = next_ticket++;
    waiting.push_back(std::move(unlock));
    pending.store(waiting.size(), std::memory_order_release);
    wake.notify_one();
}

// The in-game menu's Trophies page (runner/launcher/bb_ingame_switch.c): a trophy icon
// (PNG) decoded here and box-filtered to `size` x `size` RGBA (red in the low byte, straight
// alpha) into `out`. 1 on success.
extern "C" int bb_switch_png_shrink(const void* png, std::size_t png_size, std::uint32_t* out, int size) {
    using namespace BbTrophyPopup;
    if (!png || !out || size <= 0 || png_size == 0 || png_size > MaxIcon) {
        return 0;
    }
    const auto* bytes = static_cast<const u8*>(png);
    const std::vector<u8> file(bytes, bytes + png_size);
    std::vector<u8> rgba;
    u32 width = 0, height = 0;
    if (!DecodePng(file, rgba, width, height) || width == 0 || height == 0) {
        return 0;
    }
    for (int dy = 0; dy < size; ++dy) {
        const u32 sy0 = u32(std::uint64_t(dy) * height / u32(size));
        const u32 sy1 = std::max(sy0 + 1, u32(std::uint64_t(dy + 1) * height / u32(size)));
        for (int dx = 0; dx < size; ++dx) {
            const u32 sx0 = u32(std::uint64_t(dx) * width / u32(size));
            const u32 sx1 = std::max(sx0 + 1, u32(std::uint64_t(dx + 1) * width / u32(size)));
            std::uint64_t r = 0, g = 0, b = 0, a = 0, n = 0;
            for (u32 sy = sy0; sy < sy1 && sy < height; ++sy) {
                for (u32 sx = sx0; sx < sx1 && sx < width; ++sx) {
                    const u8* p = &rgba[(std::size_t(sy) * width + sx) * 4];
                    r += std::uint64_t(p[0]) * p[3], g += std::uint64_t(p[1]) * p[3];
                    b += std::uint64_t(p[2]) * p[3], a += p[3], ++n;
                }
            }
            std::uint32_t v = 0;
            if (a > 0 && n > 0) {
                v = std::uint32_t(r / a) | std::uint32_t(g / a) << 8 | std::uint32_t(b / a) << 16 |
                    std::uint32_t(a / n) << 24;
            }
            out[std::size_t(dy) * std::size_t(size) + std::size_t(dx)] = v;
        }
    }
    return 1;
}
