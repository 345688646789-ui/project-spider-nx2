// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the performance overlay (config.ini perf_overlay, perf_overlay_items) and the bar shown
// while + and - are held to close the game (renderer/bridge/bb_switch_perf_overlay.cpp): one panel
// at the top right, drawn over the game frame by the presenter (vk_presenter.cpp) under the trophy
// popup while one shows.
#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "bbport_trophy_popup.h"

namespace BbPerfOverlay {

/// A game frame was presented (the present thread; one atomic store).
void Frame();

/// The overlay panel to draw on a screen of this size now. `below`: the trophy popup's lower edge
/// while one shows (0 none). False when nothing is to be drawn.
bool Current(std::uint32_t screen_width, std::uint32_t screen_height, std::int32_t below,
             BbTrophyPopup::View& view);

// A Mode is a set of Items (config.ini perf_overlay_items).
enum Item : unsigned {
    ItemFrameRate = 1u << 0,
    ItemFrameTime = 1u << 1,
    ItemGraph = 1u << 2,       // the last frames' times
    ItemClocks = 1u << 3,      // CPU, GPU and memory
    ItemTemperature = 1u << 4,
    ItemMemory = 1u << 5,
    ItemBattery = 1u << 6,
};
enum Mode : unsigned { Off = 0, Fps = ItemFrameRate | ItemFrameTime, Full = (1u << 7) - 1 };
struct Stats {
    float fps = 0, frame_ms = 0, worst_ms = 0; // over the last second
    std::vector<float> history;                // recent frames' times in ms, oldest first
    int cpu_mhz = -1, gpu_mhz = -1, memory_mhz = -1; // -1: not known
    int cpu_top_mhz = -1, gpu_top_mhz = -1, memory_top_mhz = -1; // the top rates offered
    float temperature_c = -1000;                     // below -100: not known
    int battery = -1;                                // percent; -1: not known
    bool charging = false;
    // The port's own memory (its heap with the big-allocation region; bb_host_heap_free), in
    // bytes; 0: not known. Not the process's: the loader's heap makes that nearly all of it.
    std::uint64_t ram_used = 0, ram_total = 0;
    std::uint32_t shader_compiles = 0; // shaders and pipelines compiled in the last second
    bool shader_line = false; // config.ini shader_overlay: the "Caching shaders" line, even when Off
};
struct Picture {
    std::shared_ptr<BbTrophyPopup::Pixels> pixels;
    std::uint32_t width = 0, height = 0;
};
/// `hold` 0 none, up to 1 as + and - are held; `closing`: the hold is complete. `font`: TrueType
/// bytes (the console's standard font). An empty picture when there is nothing to show.
Picture Draw(const Stats& stats, Mode mode, float hold, bool closing, std::uint32_t screen_height,
             const unsigned char* font);

} // namespace BbPerfOverlay

// The in-game menu (runner/launcher/bb_ingame_switch.c, + and - tapped): a still panel
// at the right of the screen, the full height. While it shows the presenter draws it in place of
// the trophy popup and the performance overlay.
namespace BbIngamePanel {
/// The panel to draw on a screen of this size now; false while the menu is closed. The present
/// thread calls it once a frame (one atomic load while closed).
bool Current(std::uint32_t screen_width, std::uint32_t screen_height, BbTrophyPopup::View& view);
} // namespace BbIngamePanel
