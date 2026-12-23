// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: entry points of renderer modules the Switch build leaves out. They patch the game's x86
// code with native stubs (the game runs in bbcpu here) or draw the imgui settings overlay (not
// built). Every entry point reports "off".
#include <cstdint>
#include "common/types.h"
#include <vulkan/vulkan.hpp>
#include "bbport_overlay.h"
#include "bbport_free_check.h"
#include "bbport_frame_rate.h"
#include "bbport_write_log.h"
#include "bbport_guest_hooks.h"
#include "bbport_gnm_hooks.h"

namespace BbOverlay {
void Init(const Vulkan::Instance&, vk::Format, u32) {}
bool Visible() { return false; }
void Render(vk::CommandBuffer, vk::ImageView, vk::Extent2D) {}
int ThermalState() { return 0; }
float Temperature() { return 0.0f; }
const char* ThermalName(int) { return ""; }
} // namespace BbOverlay

namespace BbFreeCheck {
bool Enabled() { return false; }
void Check(std::uint64_t, std::uint64_t, const void*, Source, std::uint64_t) {}
std::uint64_t NextFenceSeq() { return 0; }
void NoteFenceDecoded(std::uint64_t, std::uint64_t, const void*, const void*, std::uint64_t) {}
void NoteFenceWriting(std::uint64_t) {}
void NoteFenceWritten(std::uint64_t, std::uint64_t) {}
void NoteSubmit(std::uint64_t, const void*, std::uint64_t) {}
} // namespace BbFreeCheck

// The runner's frame rate (runner/boot/bb_frame_rate.c, config.ini fps): unless Unlocked(),
// sceVideoOutSetFlipRate keeps the game's 30 fps flip rate. Weak, for renderer-only builds.
extern "C" __attribute__((weak)) int bb_frame_rate_unlocked(void);
extern "C" __attribute__((weak)) int bb_frame_rate_most(void);

namespace BbFrameRate {
bool Unlocked() { return bb_frame_rate_unlocked && bb_frame_rate_unlocked() != 0; }
int Limit() { return Unlocked() && bb_frame_rate_most ? bb_frame_rate_most() : 30; }
} // namespace BbFrameRate

namespace BbWriteLog {
void Note(std::uint64_t, const void*, std::uint64_t, Source) {}
void NoteIntent(std::uint64_t, const void*, std::uint64_t, Source) {}
void DumpRange(std::uint64_t, std::uint64_t) {}
} // namespace BbWriteLog

namespace BbGuestHooks {
void Install(RangeCallback) {}
} // namespace BbGuestHooks

namespace BbGnmHooks {
void CheckSubmission(const std::uint32_t*, std::uint64_t) {}
DriverWrite::~DriverWrite() {}
} // namespace BbGnmHooks

// bbport: BB_FRAME_STATS from dev/env.txt, which bb_switch_bbgpu.c applies after the
// program started: the renderer's diagnostics switch (BbStats::enabled) is read again then.
#include <cstdlib>
#include "bbport_toggles.h"
extern "C" void bb_switch_stats_refresh(void) {
    const char* env = std::getenv("BB_FRAME_STATS");
    BbStats::enabled = env && env[0] == '1';
}
