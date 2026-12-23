// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "bbport_toggles.h"
#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cstring>

#include "common/alignment.h"
#include "common/assert.h"
#include "common/types.h"
#include "core/devtools/widget/gpu_memory.h"
#include "video_core/renderer_vulkan/vk_backend_device.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"

namespace Vulkan {

using VideoCore::MemoryType;

namespace {

// bbport: staging memory is populated (allocated and cleared) by the kernel on first CPU access,
// ~2 ms per 16 MiB block. Streaming bursts a few seconds apart re-created the blocks trimmed
// in between and copies into them ran at 0.3 GB/s (stutter). Blocks now live 30 s idle, the
// upload ring keeps BB_STAGING_KEEP_MB (512) and is populated at startup.
constexpr u64 RING_IDLE_FRAMES = 3000;
constexpr u64 LARGE_IDLE_FRAMES = 3000;
constexpr u64 PREWARM_BLOCKS = 8;
constexpr u64 LARGE_MIN_GRANULARITY = 64_KB;
constexpr u64 BLOCK_SIZE = 16_MB;

u64 RoundAllocationSize(u64 size) {
    const u64 step = std::max(std::bit_floor(size) / 4, LARGE_MIN_GRANULARITY);
    return Common::AlignUp(size, step);
}

} // Anonymous namespace

StagingBufferPool::StagingBufferPool(const Instance& instance_, Scheduler& scheduler_)
    : instance{instance_}, scheduler{scheduler_} {
    const char* env = std::getenv("BB_STAGING_KEEP_MB");
    keep_blocks = (env ? std::strtoull(env, nullptr, 10) : 512) * 1_MB / BLOCK_SIZE;
    Ring& ring = rings[u32(MemoryType::HostUncached)];
    for (u64 i = 0; i < PREWARM_BLOCKS; ++i) {
        auto& block = ring.blocks.emplace_back(Block{
            .buffer = std::make_unique<VideoCore::StreamBuffer>(
                BackendDevice::From(instance), MemoryType::HostUncached, BLOCK_SIZE),
            .last_used_frame = frame,
        });
        if (!block.buffer->mapped_data.empty()) {
            std::memset(block.buffer->mapped_data.data(), 0, block.buffer->mapped_data.size());
        }
    }
}

StagingBufferPool::~StagingBufferPool() = default;

StagingBufferRef StagingBufferPool::Request(u64 size, MemoryType type, u64 alignment,
                                            bool deferred) {
    Ring& ring = rings[u32(type)];
    if (deferred || size > BLOCK_SIZE) {
        return RequestLarge(size, type, deferred);
    }
    return RequestFromRing(ring, size, alignment, type);
}

StagingBufferRef StagingBufferPool::RequestFromRing(Ring& ring, u64 size, u64 alignment,
                                                    MemoryType type) {
    Block* best{};
    u64 best_offset{};
    for (size_t i = 0; i < ring.blocks.size(); ++i) {
        const size_t index = (ring.current + i) % ring.blocks.size();
        Block* block = &ring.blocks[index];
        if (const auto offset = block->buffer->Reserve(size, alignment, false)) {
            ring.current = index;
            best = block;
            best_offset = *offset;
            break;
        }
    }

    // bbport-switch: the ring is capped (BB_STAGING_CAP_MB, 256). Full at the cap, it waits
    // for the GPU to finish with the block it used longest ago (submitting the current batch
    // first if that block is in it) instead of adding one. Uncapped, the first area's texture
    // burst added ~27 16 MiB blocks in two seconds and the GPU driver ran out of memory (the
    // host heap it shares with everything else on Switch).
    static const size_t cap_blocks = [] {
        const char* env = std::getenv("BB_STAGING_CAP_MB");
        const u64 mb = env ? std::strtoull(env, nullptr, 10) : 256;
        return static_cast<size_t>(std::max<u64>(mb * 1_MB / BLOCK_SIZE, 2));
    }();
    if (!best && ring.blocks.size() >= cap_blocks) {
        size_t oldest = 0;
        for (size_t i = 1; i < ring.blocks.size(); ++i) {
            if (ring.blocks[i].buffer->LastTick() < ring.blocks[oldest].buffer->LastTick()) {
                oldest = i;
            }
        }
        const u64 tick = ring.blocks[oldest].buffer->LastTick();
        if (tick >= scheduler.CurrentTick()) {
            scheduler.Flush();
        }
        scheduler.Wait(tick);
        for (size_t i = 0; i < ring.blocks.size(); ++i) {
            const size_t index = (oldest + i) % ring.blocks.size();
            Block* block = &ring.blocks[index];
            if (const auto offset = block->buffer->Reserve(size, alignment, false)) {
                ring.current = index;
                best = block;
                best_offset = *offset;
                break;
            }
        }
    }

    if (!best) {
        best = &ring.blocks.emplace_back(Block{
            .buffer =
                std::make_unique<VideoCore::StreamBuffer>(BackendDevice::From(instance), type, BLOCK_SIZE),
            .last_used_frame = frame,
        });
        ring.current = ring.blocks.size() - 1;
        best_offset = *best->buffer->Reserve(size, alignment, false);
    }

    auto& buffer = *best->buffer;
    best->last_used_frame = frame;

    StagingBufferRef ref{
        .buffer = &buffer,
        .offset = best_offset,
        .size = size,
        .type = type,
    };
    if (!buffer.mapped_data.empty()) {
        ref.mapped = buffer.mapped_data.data() + best_offset;
    }
    return ref;
}

StagingBufferRef StagingBufferPool::RequestLarge(u64 size, MemoryType type, bool deferred) {
    auto& cache = large_caches[u32(type)];
    const u64 max_size = std::max(size + size / 4, RoundAllocationSize(size));

    LargeBuffer* best{};
    for (LargeBuffer& entry : cache) {
        const u64 entry_size = entry.buffer->SizeBytes();
        if (entry.held || entry_size < size || entry_size > max_size ||
            !scheduler.IsFree(entry.tick)) {
            continue;
        }
        if (!best || entry_size < best->buffer->SizeBytes()) {
            best = &entry;
        }
    }

    // bbport-switch: large staging buffers (uploads over 16 MiB, and the held scratch of
    // GPU texture conversion) are capped too (BB_STAGING_LARGE_CAP_MB, 256). A new one was made
    // whenever the others were still in use by the GPU and none was freed during a burst: the
    // first area's textures grew the GPU driver until it ran out of the host heap. Over the cap,
    // idle ones go first; then the GPU is waited for on the one it used longest ago.
    static const u64 large_cap = [] {
        const char* env = std::getenv("BB_STAGING_LARGE_CAP_MB");
        return (env ? std::strtoull(env, nullptr, 10) : 256) * 1_MB;
    }();
    const auto cache_bytes = [&cache] {
        u64 total = 0;
        for (const LargeBuffer& entry : cache) {
            total += entry.buffer->SizeBytes();
        }
        return total;
    };
    const u64 needed = RoundAllocationSize(size);
    if (!best && cache_bytes() + needed > large_cap) {
        std::erase_if(cache, [this](const LargeBuffer& entry) {
            return !entry.held && scheduler.IsFree(entry.tick);
        });
        for (int round = 0; round < 4 && cache_bytes() + needed > large_cap; ++round) {
            LargeBuffer* oldest{};
            for (LargeBuffer& entry : cache) {
                if (!entry.held && (!oldest || entry.tick < oldest->tick)) {
                    oldest = &entry;
                }
            }
            if (!oldest) {
                break; // all held by uploads still being converted: nothing to wait for here
            }
            const u64 tick = oldest->tick;
            if (tick >= scheduler.CurrentTick()) {
                scheduler.Flush();
            }
            scheduler.Wait(tick);
            for (LargeBuffer& entry : cache) {
                const u64 entry_size = entry.buffer->SizeBytes();
                if (!entry.held && entry_size >= size && entry_size <= max_size &&
                    scheduler.IsFree(entry.tick)) {
                    best = &entry;
                    break;
                }
            }
            if (best) {
                break;
            }
            std::erase_if(cache, [this](const LargeBuffer& entry) {
                return !entry.held && scheduler.IsFree(entry.tick);
            });
        }
    }

    if (!best) {
        best = &cache.emplace_back(LargeBuffer{
            .buffer = std::make_unique<VideoCore::Buffer>(BackendDevice::From(instance), 0, RoundAllocationSize(size),
                                                          type, "StagingBufferPool:Dedicated"),
            .tick = 0,
            .last_used_frame = frame,
            .held = false,
        });
    }

    best->tick = scheduler.CurrentTick();
    best->last_used_frame = frame;
    best->held = deferred;

    VideoCore::Buffer& buffer = *best->buffer;
    StagingBufferRef ref{
        .buffer = &buffer,
        .offset = 0,
        .size = size,
        .type = type,
    };
    if (!buffer.mapped_data.empty()) {
        ref.mapped = buffer.mapped_data.data();
    }
    return ref;
}

void StagingBufferPool::FreeDeferred(const StagingBufferRef& ref) {
    auto& cache = large_caches[u32(ref.type)];
    const auto it = std::ranges::find_if(
        cache, [&](const LargeBuffer& entry) { return entry.buffer.get() == ref.buffer; });
    ASSERT_MSG(it != cache.end() && it->held, "FreeDeferred on an allocation that is not held");
    it->held = false;
    it->tick = scheduler.CurrentTick();
    it->last_used_frame = frame;
}

void StagingBufferPool::TickFrame() {
    ++frame;
    for (Ring& ring : rings) {
        TrimRing(ring);
    }
    for (auto& cache : large_caches) {
        TrimLarge(cache);
    }
    PublishStats();
}

void StagingBufferPool::TrimRing(Ring& ring) {
    auto& blocks = ring.blocks;
    for (size_t i = blocks.size(); i-- > 0;) {
        const Block& block = blocks[i];
        if (blocks.size() <= keep_blocks || frame - block.last_used_frame < RING_IDLE_FRAMES ||
            !scheduler.IsFree(block.buffer->LastTick())) {
            continue;
        }
        blocks.erase(blocks.begin() + i);
        if (i < ring.current) {
            --ring.current;
        } else if (i == ring.current) {
            ring.current = 0;
        }
    }
    if (ring.current >= blocks.size()) {
        ring.current = 0;
    }
}

void StagingBufferPool::TrimLarge(std::vector<LargeBuffer>& cache) {
    // bbport: large buffers are kept for reuse, not destroyed after LARGE_IDLE_FRAMES. With Metal
    // argument buffers (MoltenVK's default; without them our frame rate fell from ~30 to ~4 FPS)
    // a destroyed one was still referenced by later command buffers long after its last use: the
    // device loss reported as VK_ERROR_OUT_OF_DEVICE_MEMORY (a 64 MiB detiler buffer, in every
    // motion-vector boss run). Their total is bounded by the largest uploads.
    // BB_STAGING_TRIM_LARGE=1: trimmed as before.
    static const bool trim = [] {
        const char* env = std::getenv("BB_STAGING_TRIM_LARGE");
        return env && env[0] == '1';
    }();
    if (!trim) {
        return;
    }
    std::erase_if(cache, [this](const LargeBuffer& entry) {
        return !entry.held && frame - entry.last_used_frame >= LARGE_IDLE_FRAMES &&
               scheduler.IsFree(entry.tick);
    });
}

void StagingBufferPool::PublishStats() const {
    using namespace Core::Devtools::Widget;
    if (!GpuMemoryViewer::IsEnabled()) {
        return;
    }
    static constexpr std::array<const char*, NUM_TYPES> names = {"DeviceLocal", "HostUncached",
                                                                 "HostCached"};
    GpuMemoryGroup group{.name = "Staging"};
    for (size_t i = 0; i < NUM_TYPES; ++i) {
        u64 bytes = 0;
        for (const Block& block : rings[i].blocks) {
            bytes += block.buffer->SizeBytes();
        }
        for (const LargeBuffer& entry : large_caches[i]) {
            bytes += entry.buffer->SizeBytes();
        }
        if (bytes != 0) {
            group.rows.push_back({.name = names[i], .bytes = bytes});
        }
    }
    GpuMemoryViewer::Publish(std::move(group));
}

} // namespace Vulkan
