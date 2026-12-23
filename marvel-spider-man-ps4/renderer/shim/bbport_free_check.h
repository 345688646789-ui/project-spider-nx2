// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: BB_FREE_CHECK=1, a diagnostic for writes into freed blocks of the game's GPU label
// pool. Not built on Switch: every entry point is a no-op (renderer/bridge/bb_switch_desktop_stubs.cpp).
#pragma once

#include <cstdint>

namespace BbFreeCheck {
enum Source : std::uint32_t {
    Eop,
    Eos,
    EosGds,
    WriteData,
    ComputeWriteData,
    ReleaseMem,
    ConstRam,
    DmaFill,
    DmaCopy,
    BufferDownload,
    ImageDownload,
};
bool Enabled();
/// Before a write of `size` bytes at `address`; `data` (may be null) is what will be written.
/// `seq`: the fence's place in the graphics command stream (NextFenceSeq), 0 for none: a
/// fence written after one that follows it in the stream is reported.
void Check(std::uint64_t address, std::uint64_t size, const void* data, Source source,
           std::uint64_t seq = 0);
/// Numbers the graphics fences in command stream order (0 when the check is off).
std::uint64_t NextFenceSeq();
/// Where the GPU command thread decoded a fence: its label and value, the packet and its command
/// buffer in guest memory, and the submission (Liverpool::SubmitGfx order).
void NoteFenceDecoded(std::uint64_t label, std::uint64_t value, const void* packet,
                      const void* buffer, std::uint64_t submit);
/// BB_LABEL_TRAP: a decoded fence's write starts, and has landed (`write_ns` it took; slow
/// ones are reported). Until then its label is pending.
void NoteFenceWriting(std::uint64_t label);
void NoteFenceWritten(std::uint64_t label, std::uint64_t write_ns = 0);
/// A graphics submission by the guest (sceGnmSubmitCommandBuffers).
void NoteSubmit(std::uint64_t submit, const void* buffer, std::uint64_t size);
} // namespace BbFreeCheck
