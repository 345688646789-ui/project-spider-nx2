#pragma once
#if defined(__GNUC__) && !defined(__clang__)
#include <bit>
#include <cstdint>
inline constexpr uint8_t  __builtin_rotateleft8(uint8_t x, uint8_t s)   noexcept { return std::rotl(x, static_cast<int>(s & 7)); }
inline constexpr uint16_t __builtin_rotateleft16(uint16_t x, uint16_t s) noexcept { return std::rotl(x, static_cast<int>(s & 15)); }
inline constexpr uint32_t __builtin_rotateleft32(uint32_t x, uint32_t s) noexcept { return std::rotl(x, static_cast<int>(s & 31)); }
inline constexpr uint64_t __builtin_rotateleft64(uint64_t x, uint64_t s) noexcept { return std::rotl(x, static_cast<int>(s & 63)); }
inline constexpr uint8_t  __builtin_rotateright8(uint8_t x, uint8_t s)   noexcept { return std::rotr(x, static_cast<int>(s & 7)); }
inline constexpr uint16_t __builtin_rotateright16(uint16_t x, uint16_t s) noexcept { return std::rotr(x, static_cast<int>(s & 15)); }
inline constexpr uint32_t __builtin_rotateright32(uint32_t x, uint32_t s) noexcept { return std::rotr(x, static_cast<int>(s & 31)); }
inline constexpr uint64_t __builtin_rotateright64(uint64_t x, uint64_t s) noexcept { return std::rotr(x, static_cast<int>(s & 63)); }
#endif
