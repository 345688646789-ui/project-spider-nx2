// SPDX-License-Identifier: GPL-2.0-or-later
#include "bbport_guest_memory.h"

namespace BbGuestMemory {
bool Usable(const Vulkan::Instance&) {
    return false;
}

bool PcModelGpu(const Vulkan::Instance&) {
    return false;
}

bool HostImported() {
    return false;
}

bool LayerMemory() {
    return false;
}

vk::ExternalMemoryHandleTypeFlagBits HandleType() {
    return vk::ExternalMemoryHandleTypeFlagBits::eDmaBufEXT;
}

const Chunk* Find(std::uint64_t) {
    return nullptr;
}
} // namespace BbGuestMemory
