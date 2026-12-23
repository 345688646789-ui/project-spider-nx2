// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the GPU command thread's (stage A) time by what it was doing, in __rdtsc ticks
// (2.4 GHz). Each Switch charges the time since the last one to the part that was running.
#pragma once
#include <array>
#include <atomic>
#include <cstdint>

namespace BbGfxTime {

enum Part : std::uint32_t {
    Draws,     ///< draw and dispatch packets
    Waits,     ///< label and counter wait packets
    Yielded,   ///< a queue gave way to the others (spinning waits, nested buffers)
    Writes,    ///< memory and label writes: WriteData, DmaData, CopyData, end-of-pipe events
    Registers, ///< register packets
    Other,     ///< other packets, and a submission's start and end
    Commands,  ///< the game's memory commands (map, unmap, protect, readbacks)
    Drain,     ///< waiting for the draw thread to run what it was given
    PipeFull,  ///< waiting for room in the draw pipe
    Idle,      ///< waiting for the game's next submission
    Loop,      ///< between submissions
    Pipelines, ///< pipeline lookups in draw and dispatch packets
    Constants, ///< constant buffer copies in draw and dispatch packets
    Rasterizer, ///< draw and dispatch calls into the rasterizer
    Handoff,    ///< writing a draw's packet for the draw thread
    GpuReads,   ///< reads of GPU results (predication), after the GPU finishes
    Count,
};

inline constexpr const char* names[Count] = {
    "draws", "label waits", "queue switches", "memory writes", "registers", "other packets",
    "memory commands", "draw thread waits", "pipe full", "idle", "between submissions",
    "pipeline lookups", "constant copies", "rasterizer", "hand-off", "GPU result reads",
};

inline std::array<std::atomic<std::uint64_t>, Count> ticks{};
/// Each part's longest single stretch since the last flip took it.
inline std::array<std::atomic<std::uint64_t>, Count> longest{};
inline thread_local bool on_thread = false;
inline thread_local std::uint32_t part = Loop;
inline thread_local std::uint64_t since = 0;

inline void Start() {
    on_thread = true;
    part = Loop;
    since = __rdtsc();
}

/// Returns the part that was running, to switch back to after a nested one.
inline std::uint32_t Switch(std::uint32_t next) {
    if (!on_thread) {
        return next;
    }
    const std::uint64_t now = __rdtsc();
    const std::uint32_t last = part;
    const std::uint64_t spent = now - since;
    auto& total = ticks[last];
    total.store(total.load(std::memory_order_relaxed) + spent, std::memory_order_relaxed);
    if (spent > longest[last].load(std::memory_order_relaxed)) {
        longest[last].store(spent, std::memory_order_relaxed);
    }
    part = next < Count ? next : Other;
    since = now;
    return last;
}

/// Charges what runs in its lifetime to `part`, then switches back.
struct Scope {
    std::uint32_t last;
    explicit Scope(std::uint32_t part) : last{Switch(part)} {}
    ~Scope() {
        Switch(last);
    }
};

} // namespace BbGfxTime
