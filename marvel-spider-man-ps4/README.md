# Marvel's Spider-Man (PS4 -> Nintendo Switch 2) — ⚠️ ALPHA / WORK IN PROGRESS

**Port made by CATLANTERN with Grok Bot**

> **⚠️ ALPHA / EARLY WORK IN PROGRESS:** This is an active, experimental static-recompilation port
> of *Marvel's Spider-Man* (PS4, `CUSA11995`, v1.19) for the Nintendo Switch 2 running on `kaiHEN`,
> built by adapting the `bloodborne-ounce` static recompiler, PS4 HLE runner, and shadPS4-based
> `bbgpu` Vulkan renderer on Mesa NVK (OunceVK).
>
> **LEGAL DISCLAIMER — NO GAME FILES INCLUDED:** This repository contains **zero** copyrighted game
> files, firmware, assets, binaries, or recompiled game code. You must supply your own legally
> owned PS4 dump of *Marvel's Spider-Man* (`CUSA11995`, v1.19) and compile `libsmrecomp.a` locally.
> This project is not affiliated with Sony Interactive Entertainment, Insomniac Games, Marvel, or Nintendo.

---

## Honest Current Alpha Status

Tested on real Nintendo Switch 2 hardware (firmware `23.0.1`, `kaiHEN 20261219.1`, offline):

### `v30` (`0.1.0-s1-v30`) — Hardware-Verified Baseline
- **Reaches live, playable Manhattan web-swinging & character control** on Switch 2.
- **Performance:** **15–18 FPS** in Manhattan (peaks to `20.0 FPS`, steady `18.0–18.2 FPS` once loaded), **30 FPS** in cutscenes, **40–49 FPS** in menus.
- **Stability:** **Zero crashes** across a `1123.8 s` (~19 min) hardware run (no `bad_alloc`, no GPU faults).
- **Saves & Continue working:** `i20-prefs` and `i20slot0-s-autosave` save and load cleanly (`sceSystemServiceParamGetInt` handles `DATE_FORMAT` / `TIME_FORMAT` / `TIME_ZONE` / `SUMMERTIME` / `ENTER_BUTTON_ASSIGN` without tripping `exit(21)`).
- **Pause menu (`CopyPanel`) fixed:** `>= 1 MiB` fallback allocations route to `big-alloc` and `CopyPanel` handles OOM safely without crashing.
- **CPU bottleneck removed:** `Save Thread` spin-loop fixed (`sceSaveDataDialogOpen` stays in `RUNNING` state with `1 ms` throttle instead of burning 99% of a CPU core — nearly doubled Manhattan FPS from `7.6–9.7 FPS` in `v29` to `15–18 FPS` in `v30`).

### `v31` (`0.1.0-s1-v31`) — Current Source (Built, Pending Hardware Verification)
- **Instant boot (`shader_precache = off` default):** Disables synchronous `WarmUp` on startup (which took `368.6 s` / 6.6 min for 916 pipelines in `v30` due to `programs_mutex` contention) while keeping the Mesa on-disk shader cache active.
- **Hardware 2×2 VRS (`VK_KHR_fragment_shading_rate`):** Enables 2×2 coarse shading on large color passes (`>= 640×360`, effectively ~`960×540` fragment shading load while keeping 1080p geometry and HUD intact) without breaking Insomniac compute/GBuffer passes.
- **Queue submit batching (`BB_HONEST_FLUSH_US = 5000`):** Raised from `2000 µs` to `5000 µs` to reduce `vkQueueSubmit` overhead (`693–1164` submits/s in `v30`) while keeping safe fences (`BB_HONEST_LABELS=1`).
- **Audio speech diagnostic logging:** Logs the first 10 `sceAjmBatchStartBuffer` `0x80930005` rejections with pointer addresses in `runner/audio/bb_atrac9_checked.inc` to pinpoint the missing character voice bug.

---

## Architecture & Memory Layout (Developer Handoff)

This port runs inside Switch 2 `OverrideHeap` (**8609 MiB** total) under Horizon OS:

| Region | Size | Details |
| --- | --- | --- |
| **Guest PS4 Arena** | **5824 MiB** | Low `512 MiB` + Direct `5248 MiB` + Flexible `64 MiB` (under `bbgpu`'s 6 GiB table limit; see `runner/ps4mem/bb_switch_ps4mem.h`) |
| **Host Heap** | **2783 MiB** | General heap + `big-alloc` region + NVK driver allocations |
| **`big-alloc` Region** | **1920 MiB** | Dual-end allocator (`renderer/bridge/bb_bigregion.h`): `>= 16 MiB` driver segments allocate bottom-up, `< 16 MiB` blocks allocate top-down while preserving a **64 MiB** (`BB_REGION_KEEP_LARGE`) contiguous reserve for NVK 16 MiB segments |
| **Insomniac `TextureAlloc`** | **576 MiB phys / 1152 MiB VA** | `36864` × 16 KiB physical pages mapped into a 2× `1152 MiB` virtual "Texture storage" window fitting cleanly inside GPU Window 2 (`4096..5248 MiB`) with zero window crossings |

### Key Spider-Man-Specific Modules
- **`runner/bootrun/source/sm_mem_hooks.c`** — 8 native host hooks replacing Insomniac's `MemPlatform` virtual-address and physical-page allocator (`0x1694ed0`, `0x1694f10`, `0x1694f40`, `0x1695230`, `0x16952d0`, `0x16953e0`, `0x1695530`, `0x1695620`) plus the built-in `TextureAlloc` page-count override at `image+0x5598314`.
- **`runner/hle/sm_switch_hle.c` / `.h`** — Spider-Man PS4 HLE extensions and system service parameters.
- **`runner/file/bb_switch_savedata.inc`** — Non-spinning `sceSaveDataDialogOpen` state machine & save-data handling.
- **`runner/audio/bb_atrac9_checked.inc`** — Checked ATRAC9 / AJM wrapper (currently logging `0x80930005` rejections).
- **`renderer/bridge/bb_bigregion.h`, `bb_switch_memtrack.c`, `bb_switch_perf_overlay.cpp`** — Dual-end host allocator, memory tracker, and on-screen performance overlay.
- **`renderer/shadps4/video_core/renderer_vulkan/`** — Modified shadPS4 Vulkan backend for NVK on Switch 2 (including `bbport_view_guard.*`, VRS 2×2 in `vk_instance.*` / `vk_backend_pipeline.cpp` / `vk_rasterizer.cpp`, submit batching in `vk_scheduler.cpp`, and `vk_pipeline_cache.cpp`).
- **`recomp/bloodborne-recomp/tools/recomp/bbrecomp.c`** — Adapted x86-64 -> C static recompiler used to generate `libsmrecomp.a` from the user's own `eboot.bin`.

---

## Building From Source

### Prerequisites
1. **Switch 2 toolchain** installed under `$DEVKITPRO` (default `/opt/devkitpro`):
   - `devkitA64` (`aarch64-none-elf-gcc`) & `switch-tools`
   - `libounce` (`$DEVKITPRO/libounce/cmake/Switch2.cmake`)
   - `ouncevk` / Mesa NVK (`$DEVKITPRO/portlibs/switch2/lib/libouncevk.a`)
   - Switch portlibs (`libpng16`, `libz`, `libmbedtls`)
2. **Host tools:** `cmake`, `make`, `python3` (>= 3.9), host C/C++ compiler (`gcc` or `clang`).
3. **Vendored dependencies:** Populate `third_party/` per [`third_party/README.md`](third_party/README.md).
4. **Your own legal PS4 dump** of *Marvel's Spider-Man* (`CUSA11995`, v1.19), specifically its decrypted `eboot.bin`.

### Step 1 — Generate `libsmrecomp.a` from your own `eboot.bin`
Use the host recompiler in `recomp/` (`bbrecomp.c`, `scan.c`, `ps4elf.py`, `pointers.py`, `imports.py`, and `recomp/passes/`) — see `recomp/build-library.sh` for the full pipeline — targeting your decrypted `CUSA11995` v1.19 `eboot.bin` and compiling the generated C units with `aarch64-none-elf-gcc` into:
```text
build/sm_recomp/libsmrecomp.a
```
*(Never commit or redistribute `build/sm_recomp/` or `libsmrecomp.a` — they contain code derived from your game binary.)*

### Step 2 — Build the renderer, online module, Zydis, and `bbcpu`
```bash
export DEVKITPRO=/opt/devkitpro
python3 -I renderer/build-renderer.py
python3 -I online/build-online.py
# Build Zydis + libbbcpu-switch2.a (same commands as in build.sh)
```
Or run `DEVKITPRO=/opt/devkitpro BB_RECOMP_LIB_FILE=$PWD/build/sm_recomp/libsmrecomp.a bash build.sh` for a full clean build from scratch.

### Step 3 — Build & verify the `v31` NRO
Once `build/renderer/libbbgpu-switch.a`, `build/online/libbbnet-switch.a`, `build/cpu/libbbcpu-switch2.a`, `build/zydis/`, and `build/sm_recomp/libsmrecomp.a` exist:
```bash
DEVKITPRO=/opt/devkitpro bash build-sm-stage1-v31.sh
```
This builds `build/sm_ps4_stage1_v31.nro` and validates it with `runner/check-nro.py`.

---

## Known Issues & Roadmap (Next Steps for Contributors)

1. **Performance target (`v32` — playable 20–30+ FPS & fast boot):**
   - Add live downgrade toggles directly in the in-game overlay menu (`renderer/bridge/bb_switch_perf_overlay.cpp`): VRS mode, render resolution/scale, shadows/post-processing cuts, and FSR upscaling (FSR 1/2 first; FSR 3 Frame Generation only once base FPS is reliably >= 20–25 FPS).
   - Smooth Manhattan city-streaming hitches: during heavy open-world streaming (`804–1047 s` in `v30`), the `576 MiB` `TextureAlloc` pool saturates (`576/576 MiB`) with occasional `GPU WAIT compute 2s` stalls.
2. **Missing character speech (`sceAjmBatchStartBuffer` -> `0x80930005`):**
   - `0x80930005` (`SCE_AJM_ERROR_INVALID_PARAMETER`) is returned by our own pointer check in `runner/audio/bb_atrac9_checked.inc` before reaching `LibAtrac9`. `v31` logs the rejected pointer addresses so `v32` can fix voice playback cleanly.
3. **Menu city background & suit tessellation artifacts (`stage 0x145` / `325`):**
   - ~40–55 tessellated draws/frame (`LsHs + dynamic_hs`) are currently skipped because hull shader `0xbed85319` triggers `ASSERT(gcn_factor_idx < 4)` at `renderer/shadps4/shader_recompiler/backend/spirv/hull_shader_transform.cpp:424` (triangle tessellation). Needs proper `tess_config` / factor index handling before re-enabling.
4. **Visual & physics glitches under heavy stalls:**
   - Opening cutscene Peter Parker red-skin shader artifact.
   - Occasional character floating / out-of-bounds during severe open-world streaming frame-time spikes (`0.1–8 FPS` stalls).

---

## Credits & License

- **Port made by CATLANTERN with Grok Bot**
- Built on top of `bloodborne-ounce`, `shadPS4` (`video_core` / shader recompiler), `libounce`, `OunceVK` / Mesa NVK, `kaiHEN`, and `LibAtrac9`.
- See [`LICENSE`](LICENSE) (GPL-3.0-or-later).
