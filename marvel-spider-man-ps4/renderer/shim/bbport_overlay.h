// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the imgui settings menu's interface. Not built on Switch: every entry point is a no-op
// (renderer/bridge/bb_switch_desktop_stubs.cpp).

#pragma once

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {
class Instance;
}

namespace BbOverlay {

/// Present thread, once: the ImGui context and its Vulkan backend.
void Init(const Vulkan::Instance& instance, vk::Format format, u32 image_count);

/// Whether anything is drawn this frame (menu, FPS counter or trophy notice).
bool Visible();

/// Present thread: draws into `view` (layout ColorAttachmentOptimal).
void Render(vk::CommandBuffer cmdbuf, vk::ImageView view, vk::Extent2D extent);

/// The system's thermal state (0 nominal, 1 fair, 2 serious, 3 critical), or -1 where there is
/// none.
int ThermalState();
/// The hottest die sensor in °C, or 0 where the system gives none.
float Temperature();
/// Its name for the overlay and the logs ("nominal" ... "critical"), or null for -1.
const char* ThermalName(int state);

} // namespace BbOverlay
