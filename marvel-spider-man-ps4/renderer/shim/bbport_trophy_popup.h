// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the trophy popup (renderer/bridge/bb_switch_trophy_popup.cpp), drawn over the
// game frame by the presenter (vk_presenter.cpp).
#pragma once

#include <cstdint>
#include <memory>
#include <vector>

namespace BbTrophyPopup {

struct Pixels {
    std::vector<std::uint8_t> rgba;    // width*height RGBA8, sRGB
    std::vector<std::uint16_t> insets; // a row's pixels left out at each end: the rounded corners
};

struct View {
    std::shared_ptr<const Pixels> pixels;
    std::uint32_t width = 0, height = 0;
    std::int32_t x = 0, y = 0; // its top left on the screen; it may run past the right edge
    std::uint64_t serial = 0;  // changes whenever the pixels do
};

// The popup to draw on a screen of this size now, if one is up. The present thread calls it once
// a frame; it costs one atomic load while no trophy is waiting. Always at the top right; the
// overlay panel moves under it.
bool Current(std::uint32_t screen_width, std::uint32_t screen_height, View& view);

} // namespace BbTrophyPopup
