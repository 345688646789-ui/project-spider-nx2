// bbport-switch v18: keeps every VkImageView inside its VkImage, for NVK.
// Port made by CATLANTERN with Grok Bot
#include "common/types.h"
#include "video_core/renderer_vulkan/bbport_view_guard.h"

#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>
#include <unordered_map>

namespace BbViewGuard {
namespace {
struct ImgInfo {
    u32 mips{};
    u32 layers{};
    u32 w{}, h{}, d{};
    vk::Format format{};
    vk::ImageType type{};
    vk::ImageCreateFlags flags{};
};
std::mutex g_mutex;
std::unordered_map<u64, ImgInfo> g_images;
std::atomic<u64> g_clamps{0};
std::atomic<u64> g_reported{0};
std::atomic<u32> g_logged{0};
std::atomic<u64> g_unknown{0};

bool IsCompressed(vk::Format f) {
    const int v = static_cast<int>(f);
    // VK_FORMAT_BC1_RGB_UNORM_BLOCK (131) .. VK_FORMAT_ASTC_12x12_SRGB_BLOCK (184)
    if (v >= 131 && v <= 184) return true;
    // astc hdr / other block formats are not used by the guest; keep the common ones only.
    return false;
}
} // namespace

void NoteImage(VkImage image, const VkImageCreateInfo& ci) {
    if (!image) return;
    ImgInfo i{.mips = std::max(ci.mipLevels, 1u),
              .layers = std::max(ci.arrayLayers, 1u),
              .w = ci.extent.width,
              .h = ci.extent.height,
              .d = ci.extent.depth,
              .format = static_cast<vk::Format>(ci.format),
              .type = static_cast<vk::ImageType>(ci.imageType),
              .flags = static_cast<vk::ImageCreateFlags>(ci.flags)};
    std::scoped_lock lk{g_mutex};
    g_images[reinterpret_cast<u64>(image)] = i;
}

void ForgetImage(VkImage image) {
    if (!image) return;
    std::scoped_lock lk{g_mutex};
    g_images.erase(reinterpret_cast<u64>(image));
}

void Clamp(vk::ImageViewCreateInfo& ci, const char* site) {
    ImgInfo img{};
    {
        std::scoped_lock lk{g_mutex};
        const auto it = g_images.find(reinterpret_cast<u64>(static_cast<VkImage>(ci.image)));
        if (it == g_images.end()) {
            const u64 n = g_unknown.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 8) {
                std::printf("GPU bbport v20: ImageView at %s of an image not recorded (swapchain or "
                            "external), left as is #%llu\n", site, (unsigned long long)n);
                std::fflush(stdout);
            }
            return;
        }
        img = it->second;
    }
    const u32 ob = ci.subresourceRange.baseMipLevel;
    const u32 ol = ci.subresourceRange.levelCount;
    const u32 obl = ci.subresourceRange.baseArrayLayer;
    const u32 olc = ci.subresourceRange.layerCount;
    u32 base = ob, levels = ol, base_layer = obl, layers = olc;
    const char* why = "";

    if (base >= img.mips) base = img.mips - 1;
    u32 left = img.mips - base;
    if (levels == VK_REMAINING_MIP_LEVELS) levels = left;
    if (levels == 0) levels = 1;
    if (levels > left) levels = left;

    // NVK (nvk_image_view.c) replaces the image by one level of it, with num_levels = 1, before
    // it builds the descriptor, when a compressed image is viewed as uncompressed, or a 3D image
    // is viewed as 2D/2D array. Its assert(view->num_levels == 1) is compiled out in release, so
    // a view with more than one mip then trips nil descriptor.rs:422
    // "view.base_level + view.num_levels <= image.num_levels" (Spider-Man v15/v17).
    const bool uncompressed_of_compressed =
        IsCompressed(img.format) && !IsCompressed(ci.format) && ci.format != img.format;
    const bool view_2d_of_3d = img.type == vk::ImageType::e3D &&
                               (ci.viewType == vk::ImageViewType::e2D ||
                                ci.viewType == vk::ImageViewType::e2DArray);
    if ((uncompressed_of_compressed || view_2d_of_3d) && levels != 1) {
        levels = 1;
        why = uncompressed_of_compressed ? " [uncompressed view of compressed: 1 mip]"
                                        : " [2D view of 3D: 1 mip]";
    }

    u32 img_layers = img.layers;
    if (view_2d_of_3d) {
        img_layers = std::max(img.d >> std::min(base, 31u), 1u);
    }
    if (base_layer >= img_layers) base_layer = img_layers - 1;
    u32 layers_left = img_layers - base_layer;
    if (layers == VK_REMAINING_ARRAY_LAYERS) layers = layers_left;
    if (layers == 0) layers = 1;
    if (layers > layers_left) layers = layers_left;
    // A non-array 2D/1D view has exactly one layer.
    if ((ci.viewType == vk::ImageViewType::e2D || ci.viewType == vk::ImageViewType::e1D) &&
        layers != 1) {
        layers = 1;
    }

    const bool changed = base != ob || levels != ol || base_layer != obl || layers != olc;
    // Resolving VK_REMAINING_* to the levels/layers left is not a clamp by itself.
    const auto resolved = [](u32 requested, u32 left, u32 remaining) {
        u32 v = requested == remaining ? left : requested;
        if (v == 0) v = 1;
        return v > left ? left : v;
    };
    const u32 plain_levels = resolved(ol, img.mips - std::min(base, img.mips - 1), VK_REMAINING_MIP_LEVELS);
    u32 plain_layers = resolved(olc, layers_left, VK_REMAINING_ARRAY_LAYERS);
    (void)plain_layers;
    const bool changed_real = base != ob || base_layer != obl || levels != plain_levels ||
                              layers != resolved(olc, img_layers - base_layer, VK_REMAINING_ARRAY_LAYERS);
    ci.subresourceRange.baseMipLevel = base;
    ci.subresourceRange.levelCount = levels;
    ci.subresourceRange.baseArrayLayer = base_layer;
    ci.subresourceRange.layerCount = layers;
    if (!changed_real) {
        (void)changed;
        return;
    }

    const u64 total = g_clamps.fetch_add(1, std::memory_order_relaxed) + 1;
    const u32 n = g_logged.fetch_add(1, std::memory_order_relaxed);
    if (n < 32) {
        std::printf("GPU bbport v20: clamped ImageView #%llu at %s: mips %u+%u -> %u+%u (image %u), "
                    "layers %u+%u -> %u+%u (image %u), %ux%ux%u %s view %s as %s usage 0x%x%s\n",
                    (unsigned long long)total, site, ob, ol, base, levels, img.mips, obl, olc,
                    base_layer, layers, img_layers, img.w, img.h, img.d,
                    vk::to_string(img.format).c_str(), vk::to_string(ci.viewType).c_str(),
                    vk::to_string(ci.format).c_str(), 0u, why);
        std::fflush(stdout);
    }
}

unsigned long long ClampTotal() { return g_clamps.load(std::memory_order_relaxed); }
unsigned long long ClampSinceReport() {
    const u64 t = g_clamps.load(std::memory_order_relaxed);
    return t - g_reported.exchange(t, std::memory_order_relaxed);
}
} // namespace BbViewGuard

#include <chrono>
#include <map>
namespace {
struct StageStat {
    u64 seen{};
    u64 skipped{};
    u64 routed{};
};
std::mutex g_stage_mutex;
std::map<u32, StageStat> g_stages;
std::chrono::steady_clock::time_point g_last_report{};

void Report() {
    const auto now = std::chrono::steady_clock::now();
    if (g_last_report.time_since_epoch().count() == 0) {
        g_last_report = now;
        return;
    }
    if (now - g_last_report < std::chrono::seconds(10)) return;
    g_last_report = now;
    std::string line;
    u64 seen = 0, skipped = 0;
    char buf[96];
    for (auto& [raw, st] : g_stages) {
        seen += st.seen;
        skipped += st.skipped;
        std::snprintf(buf, sizeof buf, " 0x%x:%llu/%lluskip%s", raw, (unsigned long long)st.seen,
                      (unsigned long long)st.skipped, st.routed ? "(dyn_hs->LsHs)" : "");
        line += buf;
        st.seen = st.skipped = 0;
    }
    std::printf("GPU bbport v20: draws by stage_enable over 10 s: %llu selections, %llu skipped |%s | "
                "ImageView clamps %llu (total %llu)\n",
                (unsigned long long)seen, (unsigned long long)skipped, line.c_str(),
                BbViewGuard::ClampSinceReport(), BbViewGuard::ClampTotal());
    std::fflush(stdout);
}
} // namespace

void BbV18NoteStage(unsigned raw, unsigned routed) {
    std::scoped_lock lk{g_stage_mutex};
    auto& st = g_stages[raw];
    ++st.seen;
    if (raw != routed) ++st.routed;
    Report();
}

void BbV18NoteSkippedStage(unsigned raw) {
    std::scoped_lock lk{g_stage_mutex};
    ++g_stages[raw].skipped;
}
