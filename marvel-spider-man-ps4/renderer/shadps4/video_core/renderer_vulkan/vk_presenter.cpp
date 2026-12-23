#include "video_core/renderer_vulkan/bbport_view_guard.h"
// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "bbport_switch_step.h"
#ifdef __SWITCH__
#include <chrono>
#include <cstdint>
void BbSwitchPerfPresent(uint64_t present_ns); // vk_scheduler.cpp: the 2 s perf line
#include "bbport_trophy_popup.h"
#include "bbport_perf_overlay.h"
#endif
#include "common/debug.h"
#include "common/elf_info.h"
#include "common/io_file.h"
#include "common/path_util.h"
#include "common/singleton.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "sdl_window.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/renderdoc.h"
#include "video_core/renderer_vulkan/vk_platform.h"
#include "bbport_overlay.h"
#include "bbport_timeline.h"
#include "video_core/renderer_vulkan/vk_temporal_upscaler.h"
#include "video_core/renderer_vulkan/vk_presenter.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/texture_cache/image.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <csetjmp>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <functional>
#include <fstream>
#include <iomanip>
#include <limits>
#include <memory>
#include <span>
#include <sstream>
#include <system_error>
#include <thread>
#include <vector>
#include <vk_mem_alloc.h>

// bbport-switch: the loading screen's boot side (runner/port/launcher/bb_loading.h); weak, so
// a renderer without the runner shows none.
extern "C" {
__attribute__((weak)) int bb_switch_loading_frame(uint32_t* pixels, int width, int height, int stride);
__attribute__((weak)) void bb_switch_loading_finished(void);
}

namespace Vulkan {
static std::atomic<bool> g_fsr1_enabled{false};
} // namespace Vulkan

extern "C" void bb_switch_renderer_set_fsr1(int enable) {
    const bool next = enable != 0;
    const bool prev = Vulkan::g_fsr1_enabled.exchange(next, std::memory_order_relaxed);
    if (next != prev) {
        std::fprintf(stderr, "v33: overlay FSR 1.0 -> %s\n", next ? "on" : "off");
    }
}

namespace Vulkan {

bool CanBlitToSwapchain(const vk::PhysicalDevice physical_device, vk::Format format) {
    const vk::FormatProperties props{physical_device.getFormatProperties(format)};
    return static_cast<bool>(props.optimalTilingFeatures & vk::FormatFeatureFlagBits::eBlitDst);
}

[[nodiscard]] vk::ImageSubresourceLayers MakeImageSubresourceLayers() {
    return vk::ImageSubresourceLayers{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .mipLevel = 0,
        .baseArrayLayer = 0,
        .layerCount = 1,
    };
}

[[nodiscard]] vk::ImageBlit MakeImageBlit(s32 frame_width, s32 frame_height, s32 dst_width,
                                          s32 dst_height, s32 offset_x, s32 offset_y) {
    return vk::ImageBlit{
        .srcSubresource = MakeImageSubresourceLayers(),
        .srcOffsets =
            std::array{
                vk::Offset3D{
                    .x = 0,
                    .y = 0,
                    .z = 0,
                },
                vk::Offset3D{
                    .x = frame_width,
                    .y = frame_height,
                    .z = 1,
                },
            },
        .dstSubresource = MakeImageSubresourceLayers(),
        .dstOffsets =
            std::array{
                vk::Offset3D{
                    .x = offset_x,
                    .y = offset_y,
                    .z = 0,
                },
                vk::Offset3D{
                    .x = offset_x + dst_width,
                    .y = offset_y + dst_height,
                    .z = 1,
                },
            },
    };
}

[[nodiscard]] vk::ImageBlit MakeImageBlitStretch(s32 frame_width, s32 frame_height,
                                                 s32 swapchain_width, s32 swapchain_height) {
    return MakeImageBlit(frame_width, frame_height, swapchain_width, swapchain_height, 0, 0);
}

static vk::Rect2D FitImage(s32 frame_width, s32 frame_height, s32 swapchain_width,
                           s32 swapchain_height) {
    float frame_aspect = static_cast<float>(frame_width) / frame_height;
    float swapchain_aspect = static_cast<float>(swapchain_width) / swapchain_height;

    u32 dst_width = swapchain_width;
    u32 dst_height = swapchain_height;

    if (frame_aspect > swapchain_aspect) {
        dst_height = static_cast<s32>(swapchain_width / frame_aspect);
    } else {
        dst_width = static_cast<s32>(swapchain_height * frame_aspect);
    }

    const s32 offset_x = (swapchain_width - dst_width) / 2;
    const s32 offset_y = (swapchain_height - dst_height) / 2;

    return vk::Rect2D{{offset_x, offset_y}, {dst_width, dst_height}};
}

[[nodiscard]] vk::ImageBlit MakeImageBlitFit(s32 frame_width, s32 frame_height, s32 swapchain_width,
                                             s32 swapchain_height) {
    const auto& dst_rect = FitImage(frame_width, frame_height, swapchain_width, swapchain_height);

    return MakeImageBlit(frame_width, frame_height, dst_rect.extent.width, dst_rect.extent.height,
                         dst_rect.offset.x, dst_rect.offset.y);
}

// bbport: screenshot capture and ImGui overlays removed; the port presents directly.

// bbport-switch: the loading screen (vk_presenter.h). Its own picture image, upload buffer,
// command buffer and fence; the swapchain's own semaphores, as Present uses them. The game's
// Present stops it (joined) before touching the swapchain, so they never meet.
LoadingScreen::LoadingScreen(const Instance& instance_, Swapchain& swapchain_)
    : instance{instance_}, swapchain{swapchain_} {
    if (bb_switch_loading_frame && swapchain.GetHandle()) {
        thread = std::jthread([this](std::stop_token token) { Run(token); });
    }
}

LoadingScreen::~LoadingScreen() {
    Stop();
}

void LoadingScreen::Stop() {
    if (!thread.joinable()) {
        return;
    }
    thread.request_stop();
    thread.join();
    if (bb_switch_loading_finished) {
        bb_switch_loading_finished();
    }
}

void LoadingScreen::Run(std::stop_token token) {
    constexpr u32 W = 1280, H = 720; // the boot draws it at the launcher's size; scaled here
    std::vector<u32> picture(std::size_t(W) * H);
    if (bb_switch_loading_frame(picture.data(), W, H, W) < 0) {
        return; // the boot shows none
    }
    const vk::Device device = instance.GetDevice();
    const VmaAllocator allocator = instance.GetAllocator();
    // The picture's bytes are R8G8B8A8; with an sRGB screen they are read as sRGB, so the blit
    // passes them through unchanged, as the launcher drew them.
    const vk::Format surface = swapchain.GetSurfaceFormat().format;
    const bool srgb = surface == vk::Format::eB8G8R8A8Srgb || surface == vk::Format::eR8G8B8A8Srgb ||
                      surface == vk::Format::eA8B8G8R8SrgbPack32;
    const VkFormat format = srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;

    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation buffer_alloc = VK_NULL_HANDLE;
    VmaAllocationInfo buffer_info{};
    const VkBufferCreateInfo buffer_ci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                       .size = VkDeviceSize(W) * H * 4,
                                       .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
    const VmaAllocationCreateInfo host_ci{
        .flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST};
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation image_alloc = VK_NULL_HANDLE;
    const VkImageCreateInfo image_ci{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                     .imageType = VK_IMAGE_TYPE_2D,
                                     .format = format,
                                     .extent = {W, H, 1},
                                     .mipLevels = 1,
                                     .arrayLayers = 1,
                                     .samples = VK_SAMPLE_COUNT_1_BIT,
                                     .tiling = VK_IMAGE_TILING_OPTIMAL,
                                     .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                     .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                                     .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    const VmaAllocationCreateInfo device_ci{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    vk::CommandPool pool{};
    vk::CommandBuffer cmdbuf{};
    vk::Fence fence{};
    bool ready = vmaCreateBuffer(allocator, &buffer_ci, &host_ci, &buffer, &buffer_alloc, &buffer_info) ==
                     VK_SUCCESS &&
                 buffer_info.pMappedData &&
                 vmaCreateImage(allocator, &image_ci, &device_ci, &image, &image_alloc, nullptr) == VK_SUCCESS;
    if (image) BbViewGuard::NoteImage(image, image_ci);
    if (ready) {
        auto [pool_result, made_pool] = device.createCommandPool(
            {.flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer,
             .queueFamilyIndex = instance.GetGraphicsQueueFamilyIndex()});
        pool = pool_result == vk::Result::eSuccess ? made_pool : vk::CommandPool{};
        if (pool) {
            auto [buffers_result, buffers] = device.allocateCommandBuffers(
                {.commandPool = pool, .level = vk::CommandBufferLevel::ePrimary, .commandBufferCount = 1});
            if (buffers_result == vk::Result::eSuccess && !buffers.empty()) {
                cmdbuf = buffers[0];
            }
        }
        auto [fence_result, made_fence] = device.createFence({});
        fence = fence_result == vk::Result::eSuccess ? made_fence : vk::Fence{};
        ready = pool && cmdbuf && fence;
    }
    if (!ready) {
        std::printf("Loading screen: could not set up its picture on the GPU; none shown by the renderer\n");
    }

    const vk::ImageSubresourceRange range{.aspectMask = vk::ImageAspectFlagBits::eColor,
                                          .baseMipLevel = 0,
                                          .levelCount = 1,
                                          .baseArrayLayer = 0,
                                          .layerCount = 1};
    const auto barrier = [&](vk::Image target, vk::ImageLayout from, vk::ImageLayout to,
                             vk::AccessFlags src, vk::AccessFlags dst) {
        return vk::ImageMemoryBarrier{.srcAccessMask = src,
                                      .dstAccessMask = dst,
                                      .oldLayout = from,
                                      .newLayout = to,
                                      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                      .image = target,
                                      .subresourceRange = range};
    };
    u32 presented = 0;
    bool drawn = true; // the probe above drew the first picture
    auto next = std::chrono::steady_clock::now();
    while (ready && !token.stop_requested()) {
        if (!drawn) {
            const int drew = bb_switch_loading_frame(picture.data(), W, H, W);
            if (drew < 0) {
                break;
            }
            if (drew == 0) { // nothing new: look again soon
                std::this_thread::sleep_for(std::chrono::milliseconds(33));
                continue;
            }
        }
        drawn = false;
        std::memcpy(buffer_info.pMappedData, picture.data(), picture.size() * sizeof(u32));
        vmaFlushAllocation(allocator, buffer_alloc, 0, VK_WHOLE_SIZE);
        if (!swapchain.AcquireNextImage()) {
            std::printf("Loading screen: the screen changed (swapchain to recreate); the renderer stops "
                        "showing it\n");
            break;
        }
        const vk::Image target = swapchain.Image();
        const vk::Extent2D extent = swapchain.GetExtent();
        const vk::Image picture_image{image};
        (void)cmdbuf.reset();
        (void)cmdbuf.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        const std::array to_write{
            barrier(picture_image, vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal,
                    vk::AccessFlagBits::eNone, vk::AccessFlagBits::eTransferWrite),
            barrier(target, vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal,
                    vk::AccessFlagBits::eNone, vk::AccessFlagBits::eTransferWrite),
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eTransfer,
                               {}, {}, {}, to_write);
        const vk::BufferImageCopy copy{
            .bufferOffset = 0,
            .bufferRowLength = 0,
            .bufferImageHeight = 0,
            .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .imageOffset = {0, 0, 0},
            .imageExtent = {W, H, 1},
        };
        cmdbuf.copyBufferToImage(vk::Buffer{buffer}, picture_image, vk::ImageLayout::eTransferDstOptimal, copy);
        const vk::ClearColorValue black{std::array<float, 4>{0.0f, 0.0f, 0.0f, 1.0f}};
        cmdbuf.clearColorImage(target, vk::ImageLayout::eTransferDstOptimal, black, range);
        const std::array to_blit{
            barrier(picture_image, vk::ImageLayout::eTransferDstOptimal, vk::ImageLayout::eTransferSrcOptimal,
                    vk::AccessFlagBits::eTransferWrite, vk::AccessFlagBits::eTransferRead),
            barrier(target, vk::ImageLayout::eTransferDstOptimal, vk::ImageLayout::eTransferDstOptimal,
                    vk::AccessFlagBits::eTransferWrite, vk::AccessFlagBits::eTransferWrite),
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eTransfer, {},
                               {}, {}, to_blit);
        cmdbuf.blitImage(picture_image, vk::ImageLayout::eTransferSrcOptimal, target,
                         vk::ImageLayout::eTransferDstOptimal,
                         MakeImageBlitFit(s32(W), s32(H), s32(extent.width), s32(extent.height)),
                         vk::Filter::eLinear);
        const vk::ImageMemoryBarrier to_present =
            barrier(target, vk::ImageLayout::eTransferDstOptimal, vk::ImageLayout::ePresentSrcKHR,
                    vk::AccessFlagBits::eTransferWrite, vk::AccessFlagBits::eNone);
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eBottomOfPipe,
                               {}, {}, {}, to_present);
        (void)cmdbuf.end();
        const vk::Semaphore acquired = swapchain.GetImageAcquiredSemaphore();
        const vk::Semaphore present_ready = swapchain.GetPresentReadySemaphore();
        const vk::PipelineStageFlags wait_stage = vk::PipelineStageFlagBits::eAllCommands;
        const vk::SubmitInfo submit{.waitSemaphoreCount = 1,
                                    .pWaitSemaphores = &acquired,
                                    .pWaitDstStageMask = &wait_stage,
                                    .commandBufferCount = 1,
                                    .pCommandBuffers = &cmdbuf,
                                    .signalSemaphoreCount = 1,
                                    .pSignalSemaphores = &present_ready};
        {
            std::scoped_lock submit_lock{Scheduler::submit_mutex};
            if (instance.GetGraphicsQueue().submit(submit, fence) != vk::Result::eSuccess) {
                std::printf("Loading screen: its submission failed; the renderer stops showing it\n");
                ready = false;
                break;
            }
            swapchain.Present();
        }
        (void)device.waitForFences(fence, VK_TRUE, std::numeric_limits<u64>::max());
        (void)device.resetFences(fence);
        ++presented;
        // About 30 pictures a second at most.
        next = std::max(next + std::chrono::milliseconds(33), std::chrono::steady_clock::now());
        std::this_thread::sleep_until(next);
    }
    if (fence) {
        device.destroyFence(fence);
    }
    if (pool) {
        device.destroyCommandPool(pool); // and its command buffer
    }
    if (image) {
        BbViewGuard::ForgetImage(image);
        vmaDestroyImage(allocator, image, image_alloc);
    }
    if (buffer) {
        vmaDestroyBuffer(allocator, buffer, buffer_alloc);
    }
    std::printf("Loading screen: %u pictures presented by the renderer\n", presented);
}

Presenter::Presenter(Frontend::WindowSDL& window_, AmdGpu::Liverpool* liverpool_)
    : window{window_}, liverpool{liverpool_},
      backend_device{window, EmulatorSettings.GetGpuId(), EmulatorSettings.IsVkValidationEnabled(),
                     EmulatorSettings.IsVkCrashDiagnosticEnabled()},
      instance{backend_device.GetInstance()}, draw_scheduler{backend_device.GetScheduler()},
      present_scheduler{instance}, flip_scheduler{instance},
      swapchain{instance, window}, runtime{instance, draw_scheduler},
      rasterizer{std::make_unique<Rasterizer>(backend_device, instance, draw_scheduler, runtime,
                                              liverpool)},
      texture_cache{rasterizer->GetTextureCache()} {
    const u32 num_images = swapchain.ImageCount();
    const vk::Device device = instance.GetDevice();

    // Create presentation frames.
    present_frames.resize(num_images);
    for (u32 i = 0; i < num_images; i++) {
        Frame& frame = present_frames[i];
        frame.id = i;
        auto fence = Check<"create present done fence">(
            device.createFence({.flags = vk::FenceCreateFlagBits::eSignaled}));
        frame.present_done = fence;
        free_queue.push(&frame);
    }

    fsr_settings.enable = EmulatorSettings.IsFsrEnabled();
    fsr_settings.use_rcas = EmulatorSettings.IsRcasEnabled();
    g_fsr1_enabled.store(fsr_settings.enable, std::memory_order_relaxed);
    fsr_settings.rcas_attenuation =
        static_cast<float>(EmulatorSettings.GetRcasAttenuation() / 1000.f);

    fsr_pass.Create(backend_device, num_images);
    pp_pass.Create(backend_device, swapchain.GetSurfaceFormat().format);
    BbOverlay::Init(instance, swapchain.GetSurfaceFormat().format, num_images);

}

Presenter::~Presenter() {

    draw_scheduler.Finish();
    present_scheduler.Finish();
    flip_scheduler.Finish();
    Check(draw_scheduler.CommandBuffer().reset());
    Check(present_scheduler.CommandBuffer().reset());
    Check(flip_scheduler.CommandBuffer().reset());

    const vk::Device device = instance.GetDevice();
    for (auto& frame : present_frames) {
        backend_device.DestroyImageView(frame.view_alloc.handle);
        backend_device.DestroyImage(frame.image_alloc.handle);
        device.destroyFence(frame.present_done);
    }
}

bool Presenter::IsVideoOutSurface(const AmdGpu::ColorBuffer& color_buffer) const {
    return std::ranges::find(vo_buffers_addr, color_buffer.Address()) != vo_buffers_addr.cend();
}

void Presenter::RecreateFrame(Frame* frame, u32 width, u32 height) {
    namespace Backend = VideoCore::Backend;
    // The GPU is past the frame (its present fence); the device frees it after the next
    // submission all the same.
    backend_device.DestroyImageView(frame->view_alloc.handle);
    backend_device.DestroyImage(frame->image_alloc.handle);

    const auto format = swapchain.ImageFormat();
    frame->image_alloc = backend_device.CreateImage(
        {
            .format = format,
            .width = width,
            .height = height,
            .usage = Backend::ImageUse::ColorAttachment | Backend::ImageUse::TransferDestination |
                     Backend::ImageUse::TransferSource | Backend::ImageUse::Sampled,
        },
        fmt::format("Frame image #{}", frame->id));
    ASSERT_MSG(frame->image_alloc.handle, "Failed to create frame image #{}", frame->id);
    frame->view_alloc =
        backend_device.CreateImageView(frame->image_alloc.handle, {.format = format}, {});
    frame->image = NativeImage(frame->image_alloc.native);
    frame->image_view = vk::ImageView{reinterpret_cast<VkImageView>(frame->view_alloc.native)};
    frame->width = width;
    frame->height = height;

    frame->is_hdr = swapchain.GetHDR();
}

void Presenter::WaitPresentDone(const Frame* frame) {
    while (true) {
        vk::Result result = instance.GetDevice().waitForFences(frame->present_done, false,
                                                               std::numeric_limits<u64>::max());
        if (result == vk::Result::eSuccess) {
            break;
        }
        if (result == vk::Result::eTimeout) {
            continue;
        }
        if (result == vk::Result::eErrorDeviceLost) {
            Breadcrumbs::ReportDeviceLost("waiting for a frame");
        }
        ASSERT_MSG(result != vk::Result::eErrorDeviceLost,
                   "Device lost during waiting for a frame");
    }
}

Frame* Presenter::PrepareLastFrame() {
    if (last_submit_frame == nullptr) {
        return nullptr;
    }

    Frame* frame = last_submit_frame;
    WaitPresentDone(frame);

    auto& scheduler = flip_scheduler;
    scheduler.EndRendering();
    const auto cmdbuf = scheduler.CommandBuffer();

    const auto frame_subresources = vk::ImageSubresourceRange{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .baseMipLevel = 0,
        .levelCount = 1,
        .baseArrayLayer = 0,
        .layerCount = VK_REMAINING_ARRAY_LAYERS,
    };

    const auto pre_barrier =
        vk::ImageMemoryBarrier2{.srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentRead,
                                .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                                .oldLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                                .newLayout = vk::ImageLayout::eGeneral,
                                .image = frame->image,
                                .subresourceRange{frame_subresources}};

    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &pre_barrier,
    });

    // Flush frame creation commands.
    frame->ready_semaphore = scheduler.GetWorkSemaphore()->Handle();
    frame->ready_tick = scheduler.CurrentTick();
    SubmitInfo info{};
    scheduler.Flush(info);
    return frame;
}

static vk::Format GetFrameViewFormat(const Libraries::VideoOut::PixelFormat format) {
    switch (format) {
    case Libraries::VideoOut::PixelFormat::A8B8G8R8Srgb:
        return vk::Format::eR8G8B8A8Srgb;
    case Libraries::VideoOut::PixelFormat::A8R8G8B8Srgb:
        return vk::Format::eB8G8R8A8Srgb;
    case Libraries::VideoOut::PixelFormat::A2R10G10B10:
    case Libraries::VideoOut::PixelFormat::A2R10G10B10Srgb:
    case Libraries::VideoOut::PixelFormat::A2R10G10B10Bt2020Pq:
        return vk::Format::eA2R10G10B10UnormPack32;
    default:
        break;
    }
    UNREACHABLE_MSG("Unknown format={}", static_cast<u32>(format));
    return {};
}

Frame* Presenter::PrepareFrame(const Libraries::VideoOut::BufferAttributeGroup& attribute,
                               VAddr cpu_address) {
    BbTimeline::Note(BbTimeline::PipeTask, 4, draw_scheduler.CurrentTick());
    // bbport: scaled upscaler presets: the output-size display buffer drawn by the port.
    TemporalUpscaler::Display display{};
    const bool upscaled = rasterizer->GetUpscaler().DisplayOverride(
        cpu_address, display, GetFrameViewFormat(attribute.attrib.pixel_format));
    VideoCore::ImageId image_id{};
    if (!upscaled) {
        auto desc = VideoCore::TextureCache::ImageDesc{attribute, cpu_address};
        image_id = texture_cache.FindImage(desc);
        texture_cache.UpdateImage(image_id);
    }

    Frame* frame = GetRenderFrame();

    const auto frame_subresources = vk::ImageSubresourceRange{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .baseMipLevel = 0,
        .levelCount = 1,
        .baseArrayLayer = 0,
        .layerCount = VK_REMAINING_ARRAY_LAYERS,
    };

    // bbport: recorded like draws, on the recording threads. CommandBuffer() would first wait
    // for them to record everything handed over before (~90 us a frame of the draw recording
    // thread) and then submit from this thread.
    draw_scheduler.EndRendering();

    VideoCore::ImageViewInfo view_info{};
    view_info.format = FromVk(GetFrameViewFormat(attribute.attrib.pixel_format));
    // Exclude alpha from output frame to avoid blending with UI.
    view_info.mapping.a = VideoCore::Backend::ComponentSwizzle::One;

    vk::ImageView image_view{};
    vk::Extent2D image_size{};
    if (upscaled) {
        image_view = display.view;
        image_size = vk::Extent2D{display.width, display.height};
        // bbport: BB_PRESENT_DUMP_TRIGGER, in the format the frame is shown in (the view's): the
        // display image is created in the render target's format, and A8R8G8B8 frames read it as
        // BGRA. With the image's own format, red and blue came out swapped.
        if (auto& upscaler = rasterizer->GetUpscaler(); upscaler.PresentDumpDue()) {
            upscaler.DumpPresented(display.image, display.width, display.height,
                                   ToVk(view_info.format));
        }
        draw_scheduler.Record([image = display.image](vk::CommandBuffer cmdbuf) {
            const vk::ImageMemoryBarrier2 to_read{
                .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .image = image,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
            };
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_read});
        });
    } else {
        auto& image = texture_cache.GetImage(image_id);
        image_view = image.FindView(view_info).Handle();
        image_size = vk::Extent2D{image.info.size.width, image.info.size.height};
        // bbport: BB_PRESENT_DUMP_TRIGGER for the game's own display buffer too.
        if (auto& upscaler = rasterizer->GetUpscaler(); upscaler.PresentDumpDue()) {
            runtime.Transit(&image, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eTransfer,
                            vk::AccessFlagBits2::eTransferRead);
            runtime.FlushBarriers();
            upscaler.DumpPresented(image.GetImage(), image_size.width, image_size.height,
                                   ToVk(view_info.format));
        }
        runtime.Transit(&image, VideoCore::Backend::ImageAccess::Sampled);
        runtime.FlushBarriers();
    }
    expected_ratio = static_cast<float>(image_size.width) / static_cast<float>(image_size.height);

    // Vulkan has no sRGB variant of the 10-bit format, so an A2R10G10B10Srgb buffer reaches
    // the post process pass still sRGB encoded and has to be decoded there instead.
    pp_settings.srgb_input =
        attribute.attrib.pixel_format == Libraries::VideoOut::PixelFormat::A2R10G10B10Srgb;

    // Numbered here, in command order; marked where the commands are recorded.
    const u32 stream = draw_scheduler.CrumbStream();
    const bool crumbs = Breadcrumbs::Enabled();
    const u32 fsr_crumb = crumbs ? Breadcrumbs::Note(stream, {.name = "presenter FSR"}) : 0;
    const u32 pp_crumb = crumbs ? Breadcrumbs::Note(stream, {.name = "presenter post process"}) : 0;
    auto fsr_live = fsr_settings;
    fsr_live.enable = g_fsr1_enabled.load(std::memory_order_relaxed);
    draw_scheduler.Record([this, frame, image_view, image_size, frame_subresources, stream,
                           fsr_crumb, pp_crumb, fsr = fsr_live,
                           pp = pp_settings](vk::CommandBuffer cmdbuf) {
        // Frames of different submissions may be recorded on two threads at once.
        std::scoped_lock lock{passes_mutex};
        const auto pre_barrier = vk::ImageMemoryBarrier2{
            .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
            .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentRead,
            .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
            .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
            .image = frame->image,
            .subresourceRange{frame_subresources},
        };
        cmdbuf.pipelineBarrier2(vk::DependencyInfo{
            .imageMemoryBarrierCount = 1,
            .pImageMemoryBarriers = &pre_barrier,
        });
        if (fsr_crumb) {
            Breadcrumbs::Mark(cmdbuf, stream, fsr_crumb, false);
        }
        const vk::ImageView input = fsr_pass.Render(cmdbuf, image_view, image_size,
                                                    {frame->width, frame->height}, fsr,
                                                    frame->is_hdr);
        if (fsr_crumb) {
            Breadcrumbs::Mark(cmdbuf, stream, fsr_crumb, true);
            Breadcrumbs::Mark(cmdbuf, stream, pp_crumb, false);
        }
        pp_pass.Render(cmdbuf, input, image_size, *frame, pp);
        if (pp_crumb) {
            Breadcrumbs::Mark(cmdbuf, stream, pp_crumb, true);
        }
    });

    // Flush frame creation commands.
    BbStats::frame_number.fetch_add(1, std::memory_order_relaxed); // bbport: game frames shown
    frame->ready_semaphore = draw_scheduler.GetWorkSemaphore()->Handle();
    frame->ready_tick = draw_scheduler.CurrentTick();
    SubmitInfo info{};
    draw_scheduler.Flush(info);
    BbTimeline::Note(BbTimeline::PipeTask, 5, frame->ready_tick);

    // bbport: the GPU command thread runs at most BB_FRAMES_AHEAD (default 1) guest frames
    // ahead of the GPU: it waits here for the frame that many flips back. When the GPU is the
    // bottleneck it finishes frames at an even rate; without this bound the command thread ran
    // ahead and then blocked wherever a resource ran out, so flips (and the guest's frame
    // timing) came in bursts: 12.5/25 ms alternation at 80 FPS. 0 turns it off.
    static const u32 frames_ahead = [] {
        const char* env = std::getenv("BB_FRAMES_AHEAD");
        return env ? u32(std::max(0, std::atoi(env))) : 1u;
    }();
    if (frames_ahead) {
        recent_frame_ticks.push_back(frame->ready_tick);
        while (recent_frame_ticks.size() > frames_ahead) {
            const u64 tick = recent_frame_ticks.front();
            recent_frame_ticks.pop_front();
            if (recent_frame_ticks.size() == frames_ahead) {
                BbStats::WaitTimer timer{BbStats::present_wait_ns};
                draw_scheduler.Wait(tick);
            }
        }
    }
    return frame;
}

Frame* Presenter::PrepareBlankFrame(bool present_thread) {
    // Request a free presentation frame.
    Frame* frame = GetRenderFrame();

    auto& scheduler = present_thread ? present_scheduler : draw_scheduler;
    scheduler.EndRendering();

    const auto cmdbuf = scheduler.CommandBuffer();

    constexpr vk::ImageSubresourceRange simple_subresource = {
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .levelCount = 1,
        .layerCount = 1,
    };
    const auto pre_barrier = vk::ImageMemoryBarrier2{
        .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentRead,
        .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .image = frame->image,
        .subresourceRange = simple_subresource,
    };

    const auto post_barrier = vk::ImageMemoryBarrier2{
        .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
        .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .newLayout = vk::ImageLayout::eGeneral,
        .image = frame->image,
        .subresourceRange = simple_subresource,
    };

    const vk::RenderingAttachmentInfo attachment = {
        .imageView = frame->image_view,
        .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .loadOp = vk::AttachmentLoadOp::eClear,
        .storeOp = vk::AttachmentStoreOp::eStore,
    };
    const vk::RenderingInfo rendering_info = {
        .renderArea =
            {
                .extent = {frame->width, frame->height},
            },
        .layerCount = 1,
        .colorAttachmentCount = 1u,
        .pColorAttachments = &attachment,
    };

    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &pre_barrier,
    });

    cmdbuf.beginRendering(rendering_info);
    cmdbuf.endRendering();

    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &post_barrier,
    });

    // Flush frame creation commands.
    frame->ready_semaphore = scheduler.GetWorkSemaphore()->Handle();
    frame->ready_tick = scheduler.CurrentTick();
    SubmitInfo info{};
    scheduler.Flush(info);
    return frame;
}

// bbport BB_PRESENT_DUMP_TRIGGER (when the upscaler does not own the display): the presented
// frame (layout General here) is written to BB_DUMP_DIR as fNNN_present_<w>x<h>_<fmt>.raw once the
// file named by the trigger exists (tools/grab.sh): the game's own picture, no screen capture.
namespace {
// Copies a color image (in `layout`) to BB_DUMP_DIR/fNNN_<tag>_<w>x<h>_<fmt>.raw once the
// commands ran (tools/raw2png.py converts it).
void DumpColorImage(const Instance& instance, Scheduler& scheduler, vk::CommandBuffer cmdbuf,
                    vk::Image image, vk::ImageLayout layout, u32 width, u32 height,
                    vk::Format format, const char* tag) {
    static int index = 0;
    const char* dir_env = std::getenv("BB_DUMP_DIR");
    const std::string dir{dir_env && dir_env[0] ? dir_env : "out/dump"};
    const VkDeviceSize size = VkDeviceSize(width) * height * 4;
    VkBuffer buffer{};
    std::function<void(const std::string&)> finish;
    {
        const VkBufferCreateInfo buffer_ci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                           .size = size,
                                           .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        const VmaAllocationCreateInfo alloc_ci{
            .flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT,
            .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST};
        VmaAllocation allocation{};
        VmaAllocationInfo info{};
        if (vmaCreateBuffer(instance.GetAllocator(), &buffer_ci, &alloc_ci, &buffer, &allocation,
                            &info) != VK_SUCCESS) {
            return;
        }
        finish = [allocator = instance.GetAllocator(), buffer, allocation, info, size]
                 (const std::string& file) {
            vmaInvalidateAllocation(allocator, allocation, 0, VK_WHOLE_SIZE);
            if (FILE* f = std::fopen(file.c_str(), "wb")) {
                std::fwrite(info.pMappedData, 1, size, f);
                std::fclose(f);
            }
            vmaDestroyBuffer(allocator, buffer, allocation);
        };
    }
    const vk::Buffer vk_buffer{buffer};
    const vk::MemoryBarrier barrier{.srcAccessMask = vk::AccessFlagBits::eMemoryWrite,
                                    .dstAccessMask = vk::AccessFlagBits::eTransferRead};
    cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
                           vk::PipelineStageFlagBits::eTransfer, {}, barrier, {}, {});
    const vk::BufferImageCopy region{.imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                                     .imageExtent = {width, height, 1}};
    cmdbuf.copyImageToBuffer(image, layout, vk_buffer, region);
    const bool bgra = format == vk::Format::eB8G8R8A8Unorm || format == vk::Format::eB8G8R8A8Srgb;
    char path[512];
    std::snprintf(path, sizeof(path), "%s/f%03d_%s_%ux%u_%s.raw", dir.c_str(), index++, tag,
                  width, height, bgra ? "bgra" : "rgba");
    scheduler.DeferPriorityOperation([finish = std::move(finish), file = std::string{path}] {
        finish(file);
    });
}
} // namespace

void Presenter::GrabFrame(Scheduler& scheduler, vk::CommandBuffer cmdbuf, const Frame* frame) {
    static const char* trigger = std::getenv("BB_PRESENT_DUMP_TRIGGER");
    if (!trigger || std::remove(trigger) != 0) {
        return;
    }
    DumpColorImage(instance, scheduler, cmdbuf, frame->image, vk::ImageLayout::eGeneral,
                   frame->width, frame->height, swapchain.GetSurfaceFormat().format, "present");
}

// bbport BB_SCREEN_DUMP_TRIGGER: the window's image as presented (in ePresentSrcKHR), with the
// settings menu and FPS counter over the frame, written like GrabFrame's (fNNN_screen_...).
void Presenter::GrabScreen(Scheduler& scheduler, vk::CommandBuffer cmdbuf, vk::Image image,
                           vk::Extent2D extent) {
    static const char* trigger = std::getenv("BB_SCREEN_DUMP_TRIGGER");
    if (!trigger || std::remove(trigger) != 0) {
        return;
    }
    const vk::ImageSubresourceRange range{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
    const auto transition = [&](vk::ImageLayout from, vk::ImageLayout to, vk::AccessFlags src,
                                vk::AccessFlags dst) {
        const vk::ImageMemoryBarrier barrier{.srcAccessMask = src,
                                             .dstAccessMask = dst,
                                             .oldLayout = from,
                                             .newLayout = to,
                                             .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                             .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                             .image = image,
                                             .subresourceRange = range};
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
                               vk::PipelineStageFlagBits::eAllCommands, {}, {}, {}, barrier);
    };
    transition(vk::ImageLayout::ePresentSrcKHR, vk::ImageLayout::eTransferSrcOptimal,
               vk::AccessFlagBits::eMemoryWrite, vk::AccessFlagBits::eTransferRead);
    DumpColorImage(instance, scheduler, cmdbuf, image, vk::ImageLayout::eTransferSrcOptimal,
                   extent.width, extent.height, swapchain.GetSurfaceFormat().format, "screen");
    transition(vk::ImageLayout::eTransferSrcOptimal, vk::ImageLayout::ePresentSrcKHR,
               vk::AccessFlagBits::eTransferRead, vk::AccessFlagBits::eNone);
}

void Presenter::WaitRendered(const Frame* frame) {
    if (!frame || !frame->ready_semaphore) {
        return;
    }
    const vk::SemaphoreWaitInfo info{
        .semaphoreCount = 1,
        .pSemaphores = &frame->ready_semaphore,
        .pValues = &frame->ready_tick,
    };
    // A lost device ends the wait (the presenter reports it); a timeout waits again.
    while (instance.GetDevice().waitSemaphores(&info, 1'000'000'000) == vk::Result::eTimeout) {
    }
}

#ifdef __SWITCH__
namespace {
// bbport-switch: the trophy popup (bridge/bb_switch_trophy_popup.cpp), copied over the game
// frame in the swapchain's own format. Its pixels go to a host-visible buffer once per popup; a
// buffer is freed once the GPU is past the frame that last read it.
struct PopupUpload {
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation allocation = VK_NULL_HANDLE;
    u64 serial = 0;
    vk::Format format = vk::Format::eUndefined;
};
PopupUpload popup_upload;

bool PackPopup(const std::vector<u8>& rgba, vk::Format format, u32* out) {
    const auto ten = [](u8 v) { return (u32(v) * 1023 + 127) / 255; };
    const std::size_t count = rgba.size() / 4;
    for (std::size_t i = 0; i < count; ++i) {
        const u8* p = &rgba[i * 4];
        switch (format) {
        case vk::Format::eB8G8R8A8Unorm:
        case vk::Format::eB8G8R8A8Srgb:
            out[i] = u32(p[2]) | u32(p[1]) << 8 | u32(p[0]) << 16 | 0xff000000u;
            break;
        case vk::Format::eR8G8B8A8Unorm:
        case vk::Format::eR8G8B8A8Srgb:
        case vk::Format::eA8B8G8R8UnormPack32:
        case vk::Format::eA8B8G8R8SrgbPack32:
            out[i] = u32(p[0]) | u32(p[1]) << 8 | u32(p[2]) << 16 | 0xff000000u;
            break;
        case vk::Format::eA2B10G10R10UnormPack32:
            out[i] = ten(p[0]) | ten(p[1]) << 10 | ten(p[2]) << 20 | 3u << 30;
            break;
        case vk::Format::eA2R10G10B10UnormPack32:
            out[i] = ten(p[2]) | ten(p[1]) << 10 | ten(p[0]) << 20 | 3u << 30;
            break;
        default:
            return false;
        }
    }
    return true;
}

void ReleasePopupUpload(const Instance& instance, Scheduler& scheduler, PopupUpload& slot) {
    if (slot.buffer) {
        scheduler.DeferOperation([allocator = instance.GetAllocator(), buffer = slot.buffer,
                                  allocation = slot.allocation] {
            vmaDestroyBuffer(allocator, buffer, allocation);
        });
    }
    slot = {};
}

// A picture the CPU drew (`view`), copied over the frame through its upload `slot`, after
// the game frame's blit, before the swapchain image leaves TransferDstOptimal. `have` false: none
// now (the slot's buffer is let go). The trophy popup's code, shared with the performance overlay.
void DrawCpuLayer(const Instance& instance, Scheduler& scheduler, vk::CommandBuffer cmdbuf,
                  vk::Image image, vk::Extent2D extent, vk::Format format, PopupUpload& slot,
                  bool have, const BbTrophyPopup::View& view, const char* what) {
    if (!have || !view.pixels) {
        if (slot.buffer || slot.serial) {
            ReleasePopupUpload(instance, scheduler, slot);
        }
        return;
    }
    if (view.serial != slot.serial || format != slot.format) {
        ReleasePopupUpload(instance, scheduler, slot);
        slot.serial = view.serial; // tried, even if it fails below
        slot.format = format;
        const VkBufferCreateInfo buffer_ci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                           .size = VkDeviceSize(view.width) * view.height * 4,
                                           .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
        const VmaAllocationCreateInfo alloc_ci{
            .flags = VMA_ALLOCATION_CREATE_MAPPED_BIT |
                     VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT,
            .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST};
        VkBuffer buffer = VK_NULL_HANDLE;
        VmaAllocation allocation = VK_NULL_HANDLE;
        VmaAllocationInfo info{};
        if (view.pixels->rgba.size() != std::size_t(view.width) * view.height * 4 ||
            view.pixels->insets.size() != view.height ||
            vmaCreateBuffer(instance.GetAllocator(), &buffer_ci, &alloc_ci, &buffer, &allocation,
                            &info) != VK_SUCCESS) {
            return;
        }
        if (!info.pMappedData ||
            !PackPopup(view.pixels->rgba, format, static_cast<u32*>(info.pMappedData))) {
            vmaDestroyBuffer(instance.GetAllocator(), buffer, allocation);
            static bool told = false;
            if (!told) {
                told = true;
                std::printf("%s: the screen's format %s is not supported; not shown\n", what,
                            vk::to_string(format).c_str());
            }
            return;
        }
        vmaFlushAllocation(instance.GetAllocator(), allocation, 0, VK_WHOLE_SIZE);
        slot.buffer = buffer;
        slot.allocation = allocation;
    }
    if (!slot.buffer) {
        return;
    }
    // A region for each band of rows with the same corner inset, on screen only (it slides in
    // from past the right edge).
    std::vector<vk::BufferImageCopy> regions;
    const auto& insets = view.pixels->insets;
    for (u32 row = 0; row < view.height;) {
        const u32 inset = insets[row];
        u32 end = row + 1;
        while (end < view.height && insets[end] == inset) {
            ++end;
        }
        const s64 x0 = std::max<s64>(s64(view.x) + inset, 0);
        const s64 x1 = std::min<s64>(s64(view.x) + s64(view.width) - inset, extent.width);
        const s64 y0 = std::max<s64>(s64(view.y) + row, 0);
        const s64 y1 = std::min<s64>(s64(view.y) + end, extent.height);
        if (x1 > x0 && y1 > y0) {
            regions.push_back(vk::BufferImageCopy{
                .bufferOffset = (VkDeviceSize(y0 - view.y) * view.width + VkDeviceSize(x0 - view.x)) * 4,
                .bufferRowLength = view.width,
                .bufferImageHeight = view.height,
                .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                .imageOffset = {s32(x0), s32(y0), 0},
                .imageExtent = {u32(x1 - x0), u32(y1 - y0), 1},
            });
        }
        row = end;
    }
    if (regions.empty()) {
        return;
    }
    const vk::MemoryBarrier blit_done{
        .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
        .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
    };
    cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eTransfer,
                           vk::DependencyFlagBits::eByRegion, blit_done, {}, {});
    cmdbuf.copyBufferToImage(vk::Buffer{slot.buffer}, image,
                             vk::ImageLayout::eTransferDstOptimal, regions);
}

// The performance overlay (bridge/bb_switch_perf_overlay.cpp) at the top right, under the
// trophy popup while one shows (`below`: its lower edge).
PopupUpload overlay_upload;
PopupUpload panel_upload; // the in-game menu's panel
void DrawPerfOverlay(const Instance& instance, Scheduler& scheduler, vk::CommandBuffer cmdbuf, vk::Image image,
                     vk::Extent2D extent, vk::Format format, s32 below) {
    BbTrophyPopup::View view;
    const bool have = BbPerfOverlay::Current(extent.width, extent.height, below, view) && view.pixels;
    DrawCpuLayer(instance, scheduler, cmdbuf, image, extent, format, overlay_upload, have, view,
                 "Performance overlay");
}

// The trophy popup at the top right; its lower edge, 0 when none shows.
s32 DrawTrophyPopup(const Instance& instance, Scheduler& scheduler, vk::CommandBuffer cmdbuf,
                    vk::Image image, vk::Extent2D extent, vk::Format format) {
    BbTrophyPopup::View view;
    const bool have = BbTrophyPopup::Current(extent.width, extent.height, view) && view.pixels;
    DrawCpuLayer(instance, scheduler, cmdbuf, image, extent, format, popup_upload, have, view,
                 "Trophy popups");
    return have ? view.y + s32(view.height) : 0;
}
} // namespace
#endif

void Presenter::Present(Frame* frame, bool is_reusing_frame, bool is_game_frame) {
    BB_SWITCH_STEP_FIRST(3, "present: enter");
    // Free the frame for reuse
    const auto free_frame = [&] {
        if (!is_reusing_frame) {
            last_submit_frame = frame;
            std::scoped_lock fl{free_mutex};
            free_queue.push(frame);
            free_cv.notify_one();
        }
    };

    // bbport-switch: the loading screen shows until the game's first frame, which ends it.
    if (loading.Active()) {
        if (!is_game_frame) {
            free_frame();
            return;
        }
        loading.Stop();
        std::printf("Loading screen: ended at the game's first frame\n");
    }

    // bbport: nothing to present to while the window is minimised (a 0x0 surface, issue #31).
    if (window.GetWidth() == 0 || window.GetHeight() == 0) {
        free_frame();
        return;
    }
    // Recreate the swapchain if the window was resized (or was minimised at the last try).
    if (window.GetWidth() != swapchain.Width() || window.GetHeight() != swapchain.Height() ||
        !swapchain.IsPresentable()) {
        BB_SWITCH_STEP_FIRST(3, "present: swapchain resize");
        swapchain.Resize(window.GetWidth(), window.GetHeight());
        BB_SWITCH_STEP_FIRST(3, "present: swapchain resized");
        if (!swapchain.IsPresentable()) {
            free_frame();
            return;
        }
    }

    BB_SWITCH_STEP_FIRST(3, "present: acquire");
    if (!swapchain.Acquire()) {
        swapchain.Resize(window.GetWidth(), window.GetHeight());
        if (!swapchain.Acquire()) {
            // User resizes the window too fast and GPU can't keep up. Skip this frame.
            LOG_WARNING(Render_Vulkan, "Skipping frame!");
            free_frame();
            return;
        }
    }

    // Reset fence for queue submission. Do it here instead of GetRenderFrame() because we may
    // skip frame because of slow swapchain recreation. If a frame skip occurs, we skip signal
    // the frame's present fence and future GetRenderFrame() call will hang waiting for this frame.
    const auto reset_result = instance.GetDevice().resetFences(frame->present_done);
    ASSERT_MSG(reset_result == vk::Result::eSuccess,
               "Unexpected error resetting present done fence: {}", vk::to_string(reset_result));

    // bbport: the game frame is blitted (letterboxed) straight into the swapchain image.
    const vk::Image swapchain_image = swapchain.Image();
    auto& scheduler = present_scheduler;
    const auto cmdbuf = scheduler.CommandBuffer();
    DumpFinalFrameIfDue(instance, scheduler, cmdbuf, frame->image, frame->width, frame->height,
                        swapchain.GetSurfaceFormat().format);

    if (EmulatorSettings.IsVkHostMarkersEnabled()) {
        cmdbuf.beginDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
            .pLabelName = "Present",
        });
    }

    {
        const vk::Extent2D extent = swapchain.GetExtent();
        SetExpectedGameSize(s32(extent.width), s32(extent.height));
        const vk::ImageSubresourceRange color_range{
            .aspectMask = vk::ImageAspectFlagBits::eColor,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = VK_REMAINING_ARRAY_LAYERS,
        };
        GrabFrame(scheduler, cmdbuf, frame);
        const std::array pre_barriers{
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eNone,
                .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eTransferDstOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = swapchain_image,
                .subresourceRange = color_range,
            },
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
                .dstAccessMask = vk::AccessFlagBits::eTransferRead,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eTransferSrcOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = frame->image,
                .subresourceRange = color_range,
            },
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
                               vk::PipelineStageFlagBits::eTransfer, vk::DependencyFlagBits::eByRegion,
                               {}, {}, pre_barriers);
        const vk::ClearColorValue black{std::array<float, 4>{0.0f, 0.0f, 0.0f, 1.0f}};
        cmdbuf.clearColorImage(swapchain_image, vk::ImageLayout::eTransferDstOptimal, black, color_range);
        const vk::MemoryBarrier clear_done{
            .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
            .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eTransfer,
                               vk::DependencyFlagBits::eByRegion, clear_done, {}, {});
        cmdbuf.blitImage(frame->image, vk::ImageLayout::eTransferSrcOptimal, swapchain_image,
                         vk::ImageLayout::eTransferDstOptimal,
                         MakeImageBlitFit(frame->width, frame->height, extent.width, extent.height),
                         vk::Filter::eLinear);
#ifdef __SWITCH__
        // The in-game menu's panel, in place of the trophy popup and the overlay while it shows.
        BbTrophyPopup::View panel_view;
        const bool panel = BbIngamePanel::Current(extent.width, extent.height, panel_view);
        DrawCpuLayer(instance, scheduler, cmdbuf, swapchain_image, extent,
                     swapchain.GetSurfaceFormat().format, panel_upload, panel, panel_view, "In-game menu");
        if (!panel) {
            const s32 popup_foot = DrawTrophyPopup(instance, scheduler, cmdbuf, swapchain_image, extent,
                                                   swapchain.GetSurfaceFormat().format);
            DrawPerfOverlay(instance, scheduler, cmdbuf, swapchain_image, extent,
                            swapchain.GetSurfaceFormat().format, popup_foot);
        }
        if (is_game_frame && !is_reusing_frame) {
            BbPerfOverlay::Frame(); // the overlay's frame count
        }
#endif
        // bbport: the settings menu / FPS counter over the frame, at display resolution.
        const bool overlay = BbOverlay::Visible();
        const std::array post_barriers{
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
                .dstAccessMask = overlay ? vk::AccessFlagBits::eColorAttachmentRead |
                                               vk::AccessFlagBits::eColorAttachmentWrite
                                         : vk::AccessFlagBits::eNone,
                .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                .newLayout = overlay ? vk::ImageLayout::eColorAttachmentOptimal
                                     : vk::ImageLayout::ePresentSrcKHR,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = swapchain_image,
                .subresourceRange = color_range,
            },
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eTransferRead,
                .dstAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
                .oldLayout = vk::ImageLayout::eTransferSrcOptimal,
                .newLayout = vk::ImageLayout::eGeneral,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = frame->image,
                .subresourceRange = color_range,
            },
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                               vk::PipelineStageFlagBits::eAllCommands,
                               vk::DependencyFlagBits::eByRegion, {}, {}, post_barriers);
        if (overlay) {
            BbOverlay::Render(cmdbuf, swapchain.ImageView(), extent);
            const vk::ImageMemoryBarrier to_present{
                .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
                .dstAccessMask = vk::AccessFlagBits::eNone,
                .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .newLayout = vk::ImageLayout::ePresentSrcKHR,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = swapchain_image,
                .subresourceRange = color_range,
            };
            cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput,
                                   vk::PipelineStageFlagBits::eBottomOfPipe,
                                   vk::DependencyFlagBits::eByRegion, {}, {}, to_present);
        }
        GrabScreen(scheduler, cmdbuf, swapchain_image, extent);
    }
    if (EmulatorSettings.IsVkHostMarkersEnabled()) {
        cmdbuf.endDebugUtilsLabelEXT();
    }

    // Flush vulkan commands.

    // bbport: the frame's submission goes out from a recording thread (BB_ASYNC_SUBMIT); this
    // one, waiting for it on the same queue, must not get there first.
    if (frame->ready_semaphore == draw_scheduler.GetWorkSemaphore()->Handle()) {
        draw_scheduler.WaitSubmitted(frame->ready_tick);
    }
    SubmitInfo info{};
    if (const auto acquired = swapchain.GetImageAcquiredSemaphore()) {
        info.AddWait(acquired);
    }
    info.AddWait(frame->ready_semaphore, frame->ready_tick);
    if (const auto ready = swapchain.GetPresentReadySemaphore()) {
        info.AddSignal(ready);
    }
    info.AddSignal(frame->present_done);
    BB_SWITCH_STEP_FIRST(3, "present: submit");
    scheduler.Flush(info);
    BB_SWITCH_STEP_FIRST(3, "present: submitted");

    // Present to swapchain.
    {
        std::scoped_lock submit_lock{Scheduler::submit_mutex};
        BB_SWITCH_STEP_FIRST(3, "present: queue present");
#ifdef __SWITCH__
        const auto bb_present_t0 = std::chrono::steady_clock::now();
#endif
        if (!swapchain.Present()) {
            swapchain.Resize(window.GetWidth(), window.GetHeight());
        }
#ifdef __SWITCH__
        BbSwitchPerfPresent((uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - bb_present_t0).count());
#endif
    }

    free_frame();
    if (!is_reusing_frame && is_game_frame) {
        DebugState.IncFlipFrameNum();
    }
}

Frame* Presenter::GetRenderFrame() {
    // Wait for free presentation frames
    Frame* frame;
    {
        std::unique_lock lock{free_mutex};
        free_cv.wait(lock, [this] { return !free_queue.empty(); });
        LOG_DEBUG(Render_Vulkan, "Got render frame, remaining {}", free_queue.size() - 1);

        // Take the frame from the queue
        frame = free_queue.front();
        free_queue.pop();
    }

    // Wait for the presentation to be finished so all frame resources are free
    WaitPresentDone(frame);

    if (frame->width != expected_frame_width || frame->height != expected_frame_height ||
        frame->is_hdr != swapchain.GetHDR()) {
        RecreateFrame(frame, expected_frame_width, expected_frame_height);
    }

    return frame;
}

void Presenter::SetExpectedGameSize(s32 width, s32 height) {
    if (width <= 0 || height <= 0) {
        return; // minimised: keep the last size (a 0x0 frame image cannot be made, issue #31)
    }
    const float ratio = (float)width / (float)height;

    expected_frame_height = height;
    expected_frame_width = width;
    if (ratio > expected_ratio) {
        expected_frame_width = static_cast<s32>(height * expected_ratio);
    } else {
        expected_frame_height = static_cast<s32>(width / expected_ratio);
    }
}

} // namespace Vulkan
