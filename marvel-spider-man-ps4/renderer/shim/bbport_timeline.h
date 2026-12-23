// SPDX-License-Identifier: GPL-2.0-or-later
// bbport BB_TIMELINE=<file>: a timeline of the frame's way to the GPU (guest submissions and
// waits, decoding, Vulkan submissions, GPU completion), to see where the GPU waits for work.
// Recording starts BB_TIMELINE_START seconds (default 30) after the first event and stops when
// the buffer is full (~15 s of play) or BB_TIMELINE_SECONDS have passed; the file is then written
// once: "ns event arg arg2" per line.
// BB_TIMELINE_START=gameplay: 20 s after the first 5 s of frames with 400 draws or more on
// average (the frame stats call Arm()), so the window is in play whenever the player gets there.
#pragma once

#include <cstring>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <algorithm>
#include <cstdlib>
#include <memory>
#include <thread>

namespace BbTimeline {

enum Event : std::uint32_t {
    GuestSubmit,       ///< arg: queue (0 graphics), arg2: submission number
    GuestSubmitDone,   ///< arg: frame
    GuestWaitBegin,    ///< the guest waits for the previous frame
    GuestWaitEnd,
    DecodeBegin,       ///< arg: queue, arg2: decoded submissions so far
    DecodeEnd,
    PipeTask,          ///< arg: 0 signals flush, 1 frame retired, 2 idle signal, 3 end of frame
    VulkanSubmit,      ///< arg: tick, arg2: 1 on the recording thread
    GpuDone,           ///< arg: tick the GPU has reached
    FrameRetired,      ///< arg: frame
    DecoderIdleBegin,  ///< the GPU command thread has nothing to decode
    DecoderIdleEnd,
};

struct Entry {
    std::uint64_t ns;
    std::uint32_t event;
    std::uint32_t arg;
    std::uint64_t arg2;
};

inline constexpr std::uint64_t Capacity = 400000;

struct State {
    const char* path = std::getenv("BB_TIMELINE");
    bool wait_for_gameplay = [] {
        const char* env = std::getenv("BB_TIMELINE_START");
        return env && std::strcmp(env, "gameplay") == 0;
    }();
    std::int64_t start_ns = [] {
        const char* env = std::getenv("BB_TIMELINE_START");
        if (env && std::strcmp(env, "gameplay") == 0) {
            return std::int64_t(20e9);
        }
        return std::int64_t(env ? std::atof(env) * 1e9 : 30e9);
    }();
    std::int64_t length_ns = [] {
        const char* env = std::getenv("BB_TIMELINE_SECONDS");
        return std::int64_t(env ? std::atof(env) * 1e9 : 0);
    }();
    std::atomic<std::int64_t> first_ns{0};
    std::atomic<std::uint64_t> next{0};
    std::atomic<bool> written{false};
    std::unique_ptr<Entry[]> entries = path ? std::make_unique<Entry[]>(Capacity) : nullptr;
};

inline State& Get() {
    static State state;
    return state;
}

inline std::int64_t Now() {
    return std::chrono::steady_clock::now().time_since_epoch().count();
}

// Written on a thread of its own, through a 1 MiB buffer: hundreds of thousands of lines to the
// SD card would freeze the thread that noted the last event for many seconds.
inline void Write(State& s) {
    if (s.written.exchange(true)) {
        return;
    }
    std::thread([&s] {
        FILE* f = std::fopen(s.path, "w");
        if (!f) {
            return;
        }
        static char buffer[1 << 20];
        std::setvbuf(f, buffer, _IOFBF, sizeof(buffer));
        const std::uint64_t count = std::min<std::uint64_t>(s.next.load(), Capacity);
        for (std::uint64_t i = 0; i < count; ++i) {
            const auto& e = s.entries[i];
            std::fprintf(f, "%llu %u %u %llu\n", (unsigned long long)e.ns, e.event, e.arg,
                         (unsigned long long)e.arg2);
        }
        std::fclose(f);
        std::printf("Timeline: %llu events written to %s\n", (unsigned long long)count, s.path);
    }).detach();
}

inline void Note(Event event, std::uint64_t arg = 0, std::uint64_t arg2 = 0) {
    auto& s = Get();
    if (!s.path) {
        return;
    }
    const std::int64_t now = Now();
    std::int64_t first = s.first_ns.load(std::memory_order_relaxed);
    if (first == 0) {
        if (s.wait_for_gameplay) {
            return; // not armed yet (Arm)
        }
        s.first_ns.compare_exchange_strong(first, now);
        first = s.first_ns.load(std::memory_order_relaxed);
    }
    if (now - first < s.start_ns) {
        return;
    }
    if (s.length_ns && now - first >= s.start_ns + s.length_ns) {
        Write(s);
        return;
    }
    const std::uint64_t index = s.next.fetch_add(1, std::memory_order_relaxed);
    if (index < Capacity) {
        s.entries[index] = {std::uint64_t(now), std::uint32_t(event), std::uint32_t(arg), arg2};
        if (index == Capacity - 1) {
            Write(s);
        }
    }
}

/// BB_TIMELINE_START=gameplay: the frames now are gameplay (the first call counts).
inline void Arm() {
    auto& s = Get();
    if (!s.path || !s.wait_for_gameplay || s.first_ns.load(std::memory_order_relaxed) != 0) {
        return;
    }
    std::int64_t expected = 0;
    if (s.first_ns.compare_exchange_strong(expected, Now())) {
        std::printf("Timeline: gameplay seen, recording starts in %.0f s\n", s.start_ns / 1e9);
    }
}

} // namespace BbTimeline
