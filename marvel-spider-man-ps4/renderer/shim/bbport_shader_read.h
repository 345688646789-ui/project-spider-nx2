// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>
#include <cstring>
#include <span>
#include <type_traits>
#include "bb_guest_copy.h"

namespace SwitchShader {
template <typename T>
bool ReadRegisters(std::span<const uint32_t> words, size_t offset, T& value) {
    static_assert(std::is_trivially_copyable_v<T>);
    auto bytes = std::as_bytes(words);
    if (offset > bytes.size() || sizeof(T) > bytes.size() - offset) return false;
    std::memcpy(&value, bytes.data() + offset, sizeof(T));
    return true;
}
}
