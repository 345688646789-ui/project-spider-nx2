// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdlib>

#include "video_core/renderer_vulkan/vk_backend_device.h"
#include "video_core/renderer_vulkan/vk_gpu_profiler.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Vulkan {

// The label vk_scheduler.cpp gives the time from a submission's end to the next one's start.
static constexpr u64 IdleKey = 0x5B317ull;

void GpuProfiler::Init(const Instance& instance, Scheduler& scheduler) {
    const char* env = std::getenv("BB_GPU_PROFILE");
    if (!env || env[0] != '1' || instance_ptr) {
        return;
    }
    instance_ptr = new GpuProfiler(instance, scheduler);
}

GpuProfiler::GpuProfiler(const Instance& instance, Scheduler& scheduler_)
    : device{BackendDevice::From(instance)}, scheduler{scheduler_},
      recorder{scheduler_, BackendDevice::From(instance).GetDescriptorHeap(),
               instance.GetDevice()} {
    pool = device.CreateTimestampQueries(NumSlices * SliceQueries, "GPU profile");
    device.ResetQueries(pool.handle, 0, NumSlices * SliceQueries);
    period_ns = device.GetCapabilities().timestamp_period_ns;
    for (auto& k : keys) {
        k.reserve(SliceQueries);
    }
    std::printf("GPU profile: on (timestamp period %.2f ns)\n", period_ns);
}

void GpuProfiler::WriteTimestamp(u64 key) {
    if (used[slice] + 1 >= SliceQueries) {
        return; // the frame's slice is full: the rest of the frame goes to the last label
    }
    // Outside render passes: radv_CmdWriteTimestamp2 crashed inside some. Marks sit where a
    // pass, dispatch or submission ends anyway.
    recorder.EndPass();
    const u32 query = slice * SliceQueries + used[slice]++;
    keys[slice].push_back(key);
    current = key;
    recorder.WriteTimestamp(pool.native, query, true);
}

void GpuProfiler::BeginFrame() {
    // Close the frame: one more timestamp without a label.
    if (used[slice] > 0 && used[slice] < SliceQueries) {
        recorder.EndPass();
        const u32 query = slice * SliceQueries + used[slice]++;
        recorder.WriteTimestamp(pool.native, query, true);
        pending[slice] = true;
    }
    slice = (slice + 1) % NumSlices;
    // The oldest slice: its frame was submitted four frames ago.
    if (pending[slice]) {
        Collect(slice);
    }
    if (used[slice]) {
        device.ResetQueries(pool.handle, slice * SliceQueries, used[slice]);
    }
    used[slice] = 0;
    keys[slice].clear();
    pending[slice] = false;
    Print();
}

void GpuProfiler::Collect(u32 which) {
    const u32 count = used[which];
    std::vector<u64> stamps(count);
    // Four frames on this is complete unless the GPU lags that far: then wait for it.
    if (!device.ReadQueryResults(pool.handle, which * SliceQueries, stamps, true)) {
        return;
    }
    for (u32 i = 0; i + 1 < count; ++i) {
        const double ms = double(stamps[i + 1] - stamps[i]) * period_ns / 1e6;
        auto& total = totals[keys[which][i]];
        total.ms += ms;
        ++total.segments;
    }
    ++frames;
}

void GpuProfiler::Print() {
    const auto now = std::chrono::steady_clock::now();
    if (now - window < std::chrono::seconds(5) || frames == 0) {
        return;
    }
    window = now;
    std::vector<std::pair<u64, Total>> sorted(totals.begin(), totals.end());
    std::ranges::sort(sorted, [](const auto& a, const auto& b) { return a.second.ms > b.second.ms; });
    double sum = 0, idle = 0;
    for (const auto& [key, total] : sorted) {
        sum += total.ms;
        if (key == IdleKey) {
            idle += total.ms;
        }
    }
    // The headline splits the frame into GPU work and the gaps between submissions.
    std::printf("GPU profile: busy %.2f ms/frame, idle between submissions %.2f ms/frame "
                "(%.2f ms/frame in all) over %llu frames, %zu labels\n",
                (sum - idle) / frames, idle / frames, sum / frames,
                static_cast<unsigned long long>(frames), sorted.size());
    for (size_t i = 0; i < std::min<size_t>(sorted.size(), 20); ++i) {
        const auto& [key, total] = sorted[i];
        std::printf("  %6.3f ms/frame %5.1f/frame  %s\n", total.ms / frames,
                    double(total.segments) / frames, described[key].c_str());
    }
    // Every label summed by kind (a pass's size and target count, compute, the rest by name).
    std::unordered_map<std::string, Total> kinds;
    for (const auto& [key, total] : sorted) {
        const std::string& text = described[key];
        std::string kind;
        unsigned w = 0, h = 0;
        if (std::sscanf(text.c_str(), "pass %ux%u", &w, &h) == 2) {
            const size_t open = text.find('['), close = text.find(']');
            unsigned targets = 0;
            bool word = false;
            for (size_t c = open + 1; open != std::string::npos && c < close; ++c) {
                const bool letter = text[c] != ' ' && text[c] != '-';
                targets += letter && !word;
                word = text[c] != ' ';
            }
            kind = std::to_string(w) + "x" + std::to_string(h) + " " + std::to_string(targets) + "t";
        } else if (text.starts_with("dispatch")) {
            kind = "compute";
        } else {
            kind = text.substr(0, std::min(text.find_first_of(":("), size_t(20)));
            if (kind.empty()) {
                kind = text.substr(0, 20);
            }
        }
        auto& k = kinds[kind];
        k.ms += total.ms;
        k.segments += total.segments;
    }
    std::vector<std::pair<std::string, Total>> by_kind(kinds.begin(), kinds.end());
    std::ranges::sort(by_kind, [](const auto& a, const auto& b) { return a.second.ms > b.second.ms; });
    std::string line = "GPU profile by kind (ms/frame, segments/frame):";
    char part[96];
    for (size_t i = 0; i < std::min<size_t>(by_kind.size(), 16); ++i) {
        std::snprintf(part, sizeof(part), " %s %.2f %.0f;", by_kind[i].first.c_str(),
                      by_kind[i].second.ms / frames, double(by_kind[i].second.segments) / frames);
        line += part;
    }
    std::printf("%s\n", line.c_str());
    totals.clear();
    frames = 0;
}

} // namespace Vulkan
