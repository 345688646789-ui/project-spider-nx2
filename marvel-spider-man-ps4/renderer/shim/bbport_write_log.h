// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: BB_WRITE_LOG=1 — a ring of the writes the GPU emulation makes to guest memory (fences,
// WriteData, DmaData, buffer and image downloads), dumped when the guest faults: which of them
// landed where the guest's data got corrupted. Diagnostic only. Not built on Switch: every entry
// point is a no-op (renderer/bridge/bb_switch_desktop_stubs.cpp).
#pragma once

#include <cstdint>

namespace BbWriteLog {
enum Source : std::uint32_t { Backing, WriteData, Fence, FenceIntent, WriteDataIntent, EosIntent, Dma };
/// BB_WRITE_LOG=1: at the write itself (changes the timing of those writes).
void Note(std::uint64_t address, const void* data, std::uint64_t size, Source source);
/// BB_WRITE_LOG=2: where the GPU command thread decodes a fence or WriteData, off the write
/// path (the address and value it will write later).
void NoteIntent(std::uint64_t address, const void* data, std::uint64_t size, Source source);
/// Logged writes into [address, address + size), newest first (BB_WRITE_LOG=1 or 2).
void DumpRange(std::uint64_t address, std::uint64_t size);
}
