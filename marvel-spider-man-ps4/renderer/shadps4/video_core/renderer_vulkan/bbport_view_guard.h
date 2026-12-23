// bbport-switch v18: keeps every VkImageView inside its VkImage, for NVK.
// Port made by CATLANTERN with Grok Bot
#pragma once
#include "video_core/renderer_vulkan/vk_common.h"

namespace BbViewGuard {
/// Remember how a VkImage was created (mipLevels, arrayLayers, type, format, extent).
void NoteImage(VkImage image, const VkImageCreateInfo& ci);
void ForgetImage(VkImage image);
/// Clamp a view's mip/layer range to the image as created, and to one mip level where NVK
/// turns the image into a single-level one (uncompressed view of a compressed image, 2D view
/// of a 3D image). `site` names the caller for the log.
void Clamp(vk::ImageViewCreateInfo& ci, const char* site);
/// Counters for the periodic GPU telemetry.
unsigned long long ClampTotal();
unsigned long long ClampSinceReport();
}
namespace BbViewGuard {
inline vk::ImageViewCreateInfo Guarded(vk::ImageViewCreateInfo ci, const char* site) {
    Clamp(ci, site);
    return ci;
}
}

/// Stage telemetry (vk_pipeline_cache.cpp): one line every 10 s.
void BbV18NoteStage(unsigned raw, unsigned routed);
void BbV18NoteSkippedStage(unsigned raw);
