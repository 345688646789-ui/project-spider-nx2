// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: guest direct memory in GPU-visible chunks, for the PC memory model (BB_GUEST_IN_PLACE).
// On Switch the runtime hands out no chunks and BB_GUEST_IN_PLACE is 0 (bb_switch_bbgpu.c): there
// are no chunks to find, no host memory import and no layer memory module.
#pragma once

#include <cstdint>
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {
class Instance;
}

namespace BbGuestMemory {
struct Chunk {
    std::uint64_t phys = 0; ///< first byte of direct memory it holds
    std::uint64_t size = 0;
    vk::Buffer buffer;      ///< the whole chunk, for transfers
    vk::DeviceMemory memory;
    std::uint32_t index = 0; ///< creation order (stable key)
};

/// Whether the runtime can use such chunks.
bool Usable(const Vulkan::Instance& instance);
/// Whether the PC memory model may run on this GPU.
bool PcModelGpu(const Vulkan::Instance& instance);
/// Whether the chunks are imported host memory.
bool HostImported();
/// Whether the layer's memory module (layer/bblayer_gpu_memory.h) binds the chunk buffers.
bool LayerMemory();
/// The external memory handle type of buffers bound to chunks.
vk::ExternalMemoryHandleTypeFlagBits HandleType();
/// The chunk holding direct memory address `phys`, or null.
const Chunk* Find(std::uint64_t phys);
} // namespace BbGuestMemory
