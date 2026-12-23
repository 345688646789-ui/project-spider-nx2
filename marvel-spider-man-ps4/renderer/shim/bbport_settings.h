// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the upscaler and output settings, read at start from bbport.ini (BB_CONFIG overrides
// the path) and then from environment overrides. Readers load the atomics every frame.

#pragma once

#include <array>
#include <atomic>
#include <cstdint>

namespace BbSettings {

enum Upscaler : int { UpscalerOff = 0, UpscalerFsr3 = 1, UpscalerTaa = 2, UpscalerCount };
enum Preset : int { NativeAA = 0, Quality, Balanced, Performance, UltraPerformance, PresetCount };
enum DebugView : int { DebugNone = 0, DebugReactive = 1, DebugMotion = 2, DebugViewCount };
/// Output aspect ratios, and the output resolutions of each: the upscaler's output and the UI's
/// targets. Auto: the group of the monitor the game is on. From bbport 0.6 (8185b88,
/// deadinside28/bloodborne_pc).
enum Aspect : int { AspectAuto = 0, Aspect4x3, Aspect16x10, Aspect16x9, Aspect21x9, Aspect32x9, AspectCount };
struct OutputSize {
    int width = 1920, height = 1080;
    bool operator==(const OutputSize&) const = default;
};
inline constexpr OutputSize OutputDefault{1920, 1080}; ///< the game's own size
constexpr std::uint32_t PackSize(OutputSize s) {
    return std::uint32_t(s.width) | std::uint32_t(s.height) << 16;
}
constexpr OutputSize UnpackSize(std::uint32_t v) {
    return {int(v & 0xffff), int(v >> 16)};
}
/// An aspect ratio's outputs, smallest first.
struct OutputList {
    std::array<OutputSize, 20> sizes{};
    int count = 0;
    const OutputSize* begin() const { return sizes.data(); }
    const OutputSize* end() const { return sizes.data() + count; }
    int IndexOf(OutputSize size) const; ///< -1: not in the list
};
/// The monitor the game's window is on (window.cpp): Auto follows it. 0x0 until known.
void SetMonitor(int width, int height);
/// The output resolutions of an aspect ratio (Auto: the monitor's group and its own size).
OutputList Outputs(int aspect);
/// The output in use: the chosen resolution in the chosen aspect ratio.
OutputSize CurrentOutput();

struct Values {
    std::atomic<int> upscaler{UpscalerOff};
    std::atomic<int> preset{NativeAA};
    std::atomic<bool> sharpen{true};
    std::atomic<float> sharpness{0.3f};
    std::atomic<bool> jitter{true};
    std::atomic<bool> reactive{false};
    std::atomic<bool> object_motion{true};
    std::atomic<float> reactive_scale{1.0f};
    std::atomic<float> reactive_threshold{0.2f};
    std::atomic<float> reactive_max{0.9f};
    std::atomic<int> debug_view{DebugNone};
    std::atomic<int> active_render_width{1920}, active_render_height{1080};
    std::atomic<std::uint32_t> output_res{PackSize(OutputDefault)}; ///< PackSize
    /// 16:9 unless chosen: Auto would change a player's output to the monitor's shape by itself.
    std::atomic<int> aspect{Aspect16x9};

    /// The preset at start, for the explicit BB_RENDER_RES compatibility patch only.
    int startup_preset = NativeAA;
};

Values& Get();

/// Reads the file, then the environment overrides. Called once at start.
void Load();
/// A nonnative startup-patched scene (BB_RENDER_RES) cannot change until a restart.
bool FixedRenderSession();
int RenderPreset();

} // namespace BbSettings
