// SPDX-License-Identifier: GPL-2.0-or-later
// Switch bridge between the bootrun and the general renderer (bbgpu: shadPS4's Liverpool/Vulkan
// video core with GnmDriver, VideoOut and kernel event queues). It replaces the bootrun's own
// PM4 decoders: the game's GNM, VideoOut and event-queue imports go to the renderer, which
// translates its shaders and command buffers generally instead of per captured draw.
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct BbSwitchPs4Mem;

typedef struct {
    struct BbSwitchPs4Mem *memory; // the runner's PS4 direct/flexible memory service
    uintptr_t guest_base;          // the 6 GiB identity-mapped guest arena
    size_t guest_bytes;
    const uint8_t *image;          // the loaded eboot (procparam, renderer image patches)
    uint64_t image_size, procparam;
    const char *title, *serial, *user_dir;
    uint32_t psf_attributes;
} BbSwitchBbgpuConfig;

// Starts the renderer: kernel event queues, SDL window on the default VI layer, Vulkan device,
// GPU command processor. Call after the console framebuffer is released and before guest code
// can reach a GNM import. Returns 0 on success.
int bb_switch_bbgpu_init(const BbSwitchBbgpuConfig *config, char *error, size_t error_size);
// Nonzero once bb_switch_bbgpu_init succeeded.
int bb_switch_bbgpu_active(void);
// Before the port relaunches itself for the launcher, once every game thread has ended:
// stops the renderer's threads (frame output, command processor, presenter, workers) and leaves
// the Vulkan device idle (libnx's exit closes it). Logs through `log`. 0 when every one stopped.
int bb_switch_bbgpu_shutdown(void (*log)(const char *format, ...));
// Threads started through pthread_create still running; `names` lists their numbers and
// start addresses.
int bb_switch_live_threads(char *names, size_t size);
// The renderer's function for an import, or 0 when the renderer does not own it. `symbol` is
// the import's name (bb_switch_import_symbol); `nid` the scoped NID ("hash#lib#mod").
uintptr_t bb_switch_bbgpu_resolve(const char *nid, const char *symbol);

// Writers the interpreter cannot see (file reads into guest memory, native libc copies): call
// after writing so the renderer drops what it cached of the range. Cheap when nothing is watched.
void runtime_memory_note_write(uintptr_t address, uint64_t size);
void runtime_memory_note_cpu_write(uintptr_t address, uint64_t size);

#ifdef __cplusplus
}
#endif
