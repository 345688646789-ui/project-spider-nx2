# Marvel's Spider-Man (PS4 -> Nintendo Switch 2) — ⚠️ ALPHA / WORK IN PROGRESS

**Port made by CATLANTERN with Grok Bot**

> New AI / contributor? Start with [`AI_HANDOFF.md`](AI_HANDOFF.md) - hard rules, baseline, verified history, ruled-out dead ends, the `v36` log findings, and the prioritized `v37+` plan.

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

Tested on real Nintendo Switch 2 hardware (firmware `23.0.1`, `kaiHEN 20261219.1`, offline, docked/charging clocks):

### `v35` (`0.1.0-s1-v35`) — Hardware-Verified Baseline
- **Reaches live, playable Manhattan web-swinging & character control** on Switch 2 (**7–10 FPS** in open-world Manhattan gameplay).
- **GPU fault `info32 13` fixed in `v33`–`v35` (it returned in the `v36` test, see below):** `Breadcrumbs::ShouldSkipPs` wired into `vk_rasterizer.cpp` (`Draw` / `DrawIndirect`), eliminating the `0x2d7dc720` GPU crash.
- **Zero Rust/NAK `64 bytes failed` aborts:** `region_small_last_resort()` in `bb_switch_memtrack.c` prevents small `<1 MiB` Mesa NVK/Rust shader-compiler allocations from being rejected by `BB_REGION_KEEP_LARGE`.
- **Parallel NAND file I/O & core pinning:** Per-slot `slot_locks[MAX_FILES]` in `bb_switch_file.c` (removed global `file_lock` serialization across 208 open archives), dedicated Switch 2 core pinning (`Render Thread` on core 5, `GpuCommandProcessor` on core 4, `main` + I/O on cores 0–3), lockless `sceVideoOutIsFlipPending`, `Asset Load Thread` progressive backoff, and `BB_BUFFER_STATS=0`/`BB_PASS_BREAKS=0`/`BB_RECOMP_TARGETS=0` hot-path cleanup.
- **Live overlay performance toggles (`Settings -> Performance`):** `FSR 1.0` (default `off`), `2×2 VRS` (default `off`), and `GPU flush` (`2000 µs` default), plus AJM character speech fix (`v32`) and `shader_precache = off` default.
- **Saves & Continue working:** `i20-prefs` and `i20slot0-s-autosave` save and load cleanly.

### `v36` (`0.1.0-s1-v36`) - Current Source; Hardware-Tested 23 Dec 2026
- **Save load still ~8.4 minutes** (log ~188 -> ~690 s). The new `do_read()` timing shows the whole
  save load spent only **~2.7 s** inside `read()` (492.7 MiB, ~182 MiB/s busy), so disk I/O is ruled out.
- **New `Render Thread` 1000 Hz RIP sampler:** during the save load **64.5%** of `Render Thread`
  samples were in the 50x `pause` stub `+0x1691950`, inside the loop `0x1373040`-`0x13730b9`
  (whose exit check `0x139a3e0` always returns 0). Strongest lead for the slow load; not yet proven as the cause.
- **Web-swinging unchanged (user report).** In Manhattan `TextureCache` was in `heap emergency`
  from 728.8 s to 784.8 s and evicted **1179** images between 726 s and 786 s despite the 32-per-sweep cap.
- **Crash at 875.15 s:** GPU `info32 13` (graphics exception) -> `ErrorDeviceLost` -> assertion -> `_Exit(23)`.
  PS `0x2d7dc720` was still being skipped (56,500 skipped draws), so the faulting shader is not identified yet.

---

## Architecture & Memory Layout (Developer Handoff)

This port runs inside Switch 2 `OverrideHeap` (**8609 MiB** total) under Horizon OS:

| Region | Size | Details |
| --- | --- | --- |
| **Guest PS4 Arena** | **5824 MiB** | Low `512 MiB` + Direct `5248 MiB` + Flexible `64 MiB` (under `bbgpu`'s 6 GiB table limit; see `runner/ps4mem/bb_switch_ps4mem.h`) |
| **Host Heap** | **2783 MiB** | General heap + `big-alloc` region + NVK driver allocations |
| **`big-alloc` Region** | **2048 MiB** | Dual-end allocator (`renderer/bridge/bb_bigregion.h`): `>= 16 MiB` driver segments allocate bottom-up, `< 16 MiB` blocks allocate top-down while preserving a **64 MiB** (`BB_REGION_KEEP_LARGE`) contiguous reserve for NVK 16 MiB segments |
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

### Step 3 — Build & verify the `v36` NRO
Once `build/renderer/libbbgpu-switch.a`, `build/online/libbbnet-switch.a`, `build/cpu/libbbcpu-switch2.a`, `build/zydis/`, and `build/sm_recomp/libsmrecomp.a` exist:
```bash
DEVKITPRO=/opt/devkitpro bash build-sm-stage1-v36.sh
```
This builds `build/sm_ps4_stage1_v36.nro` and validates it with `runner/check-nro.py`.

---

## Known Issues & Roadmap (Next Steps for Contributors)

1. **Slow save loading (~9 minutes on hardware in `v35`/`v36`):**
   - Profiling `v35` confirmed disk I/O (`~552 MiB` total, last `~100 s` had zero reads) and `TextureCache` are **not** the bottleneck. During loading, `Render Thread` (`0x1373040` -> `0x1691950` work-stealing spin-wait) renders the 3D loading scene at `6.8 FPS` (`~1,746` draw calls/frame) while `main` spends `~357 s` blocked in `pthread_cond_timedwait` (`0x1373340`) waiting on `Render Thread`, plus an 80-second `222k calls/s` translator spike in dynamic `libc.prx` (`std::basic_string<wchar_t>` at `+0x604e700` / `+0x604fd40`). `v36` added `Render Thread` RIP sampling and `read()` timing; see [`AI_HANDOFF.md`](AI_HANDOFF.md) section 4 for the results.
2. **Open-world Manhattan FPS (`7–10 FPS` in `v35`):**
   - Target is playable 20–30 FPS once city streaming and loading are smooth. Live `FSR 1.0` and `2×2 VRS` toggles are available in `Settings -> Performance` for testing.
3. **Menu city background & suit tessellation artifacts (`stage 0x145` / `325`):**
   - ~40–55 tessellated draws/frame (`LsHs + dynamic_hs`) are currently skipped because hull shader `0xbed85319` triggers `ASSERT(gcn_factor_idx < 4)` at `renderer/shadps4/shader_recompiler/backend/spirv/hull_shader_transform.cpp:424`.
4. **Opening cutscene visual artifact:**
   - Opening cutscene Peter Parker red-skin shader artifact remains to be investigated.

---

## Credits & License

- **Port made by CATLANTERN with Grok Bot**
- Built on top of `bloodborne-ounce`, `shadPS4` (`video_core` / shader recompiler), `libounce`, `OunceVK` / Mesa NVK, `kaiHEN`, and `LibAtrac9`.
- See [`LICENSE`](LICENSE) (GPL-3.0-or-later).
