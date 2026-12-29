# Project Spider — Spider-Man: Shattered Dimensions (Nintendo Switch 2 Homebrew Port, WIP)

**Port made by CATLANTERN with Grok Bot**

**Project Spider** is a work-in-progress native Nintendo Switch 2 homebrew port of the Xbox 360 game
*Spider-Man: Shattered Dimensions* (Beenox, 2010). The game's PowerPC executables are statically
recompiled to ARM64 C++ with [ReXGlue](https://github.com/rexglue/rexglue-sdk), and graphics go through
the ReXGlue Xenos Vulkan backend on Mesa NVK (OunceVK).

> **Status: WIP / experimental.** Current source version: **v1.3.0** (`BUILD_V47`), built on the
> `BUILD_V41` `960x540` performance base, with AMD FSR 1.0 upscaling, LSFG 3.1 frame generation and an in-game menu. Everything below comes from real tests on one Switch 2 (firmware 23.0.1, kaiHEN).
>
> **Bring your own Xbox 360 dump.** This repository contains no game files, no binaries and no
> recompiled game code. See the legal notice below.

---

## ⚠️ New ALPHA Subproject: Marvel's Spider-Man (PS4 → Switch 2)

> **Status: ALPHA / Work in Progress** — see [`marvel-spider-man-ps4/README.md`](marvel-spider-man-ps4/README.md) for full source code, architecture, build instructions, and developer handoff notes.
>
> - Static PS4 recompilation port (`CUSA11995`, v1.19) adapted from `bloodborne-ounce` + shadPS4 `bbgpu` on Switch 2 (`kaiHEN`).
> - Hardware-verified `v30` reaches live playable Manhattan swinging at **15–18 FPS** (cutscenes 30 FPS, menus 40–49 FPS, saves & Continue working, zero crashes over 19 min). `v31` adds instant boot (`shader_precache = off`), hardware 2×2 VRS, and submit batching.
> - **No copyrighted game files or binaries are included** — bring your own legally owned PS4 dump.

---


## v1.3.0 (`BUILD_V47`) — what's new

Engineering update based on an external code audit (the audit itself ran on Linux x86-64 synthetic
tests, not on the console).

- **Native 2x MSAA:** `--gpu.xenos.native_2x_msaa=true`. At startup the port checks that OunceVK
  supports `VK_SAMPLE_COUNT_2_BIT` for the sample-count masks and for the render-target formats
  `R8G8B8A8_UNORM`, `R16G16B16A16_SFLOAT`, `R32_UINT` and `D24S8`. If anything is missing it safely
  falls back to 4x MSAA. The log line `BUILD_V47 MSAA_CAPS:` and the `MSAA_RT` lines show what was
  requested and what was created.
- **File reads (`src/switch2_shims.cpp`):** 1024 per-fd locks instead of the `fd % 64` striped locks,
  plus a 128 KiB read-ahead cache for read-only regular files (at most 2 MiB of RAM), invalidated on
  `close()` and writes. `CMakeLists.txt` now links with `-Wl,--wrap=close`.
- **`pthread_detach` leak fix:** detached threads are handed to a small background reaper thread that
  `pthread_join()`s them, so their Horizon OS resources are released instead of leaking.
- **Honest profiling:** `swap_id` per physical `XE_SWAP`, Vulkan GPU timestamps with
  `timestampPeriod`, valid-bit masking and availability checks, 7 separate GPU buckets
  (`drw`, `xfr`, `rfast`, `rfb`, `clr`, `rcopy`, `tex`, plus overflow), and timings for the queue lock,
  `vkQueueSubmit`, swapchain acquire, FSR and present. See the `BUILD_V47 PERF` / `BUILD_V47 AUDIT`
  lines in `sdmc:/switch/spidermansd/logs/boot_trace.log`, including MSAA render-target counts,
  EDRAM resolve bytes (fast / fallback / readback), I/O cache hits and detach/reap counters.
- **Default overlay preset (`L + R + Down`):** `FRAME GEN: 2X`, `FG MODE: PERF`, `FLOW SCALE: 75%`,
  `FSR 1.0: ON`, `FSR SHARP: HIGH`, `FPS CAP: 30 FPS`, `FPS HUD: OFF`. Frame Generation still needs
  your own licensed `Lossless.dll`; without it the port runs without FG. For a clean native profile,
  turn `FRAME GEN` and `FSR 1.0` off and set `FPS CAP: UNCAPPED` in the menu.
- **Patch fixes:** `patches/0006-rexglue-sdk-fsr1-v46.patch` now contains the pieces that were missing
  for a clean apply on plain rexglue-sdk v0.13.1 (`GetVtxUnpoisonCount`, `RequestRange`,
  `host_viewport_cache_`). New `patches/0007-rexglue-sdk-audit-v47.patch` (applied after `0006`)
  carries the v47 SDK changes, including the `HostViewportCache` sources that `0006` referenced.
- **Hardware result:** the user confirmed **30 FPS unplugged, on battery**, on Switch 2 with `v47`
  (with the default preset, which includes 2x Frame Generation).
- **You must use your own legally obtained Xbox 360 game files** and, for Frame Generation, your own
  licensed Steam copy of Lossless Scaling (`Lossless.dll`). No game files, binaries or recompiled game
  code are in this repository.

**Port made by CATLANTERN with Grok Bot.**

## v1.2.0 (`BUILD_V46`) — what's new

- **Optional AMD FSR 1.0 upscaling (EASU + RCAS)** on the Switch 2 GPU (Vulkan compute, `FP16` path with
  `FP32` fallback) with a sharpness setting. **OFF by default.** GLSL sources are in
  `patches/0006-rexglue-sdk-fsr1-v46.patch`.
- **Optional LSFG 3.1 2x Frame Generation** (needs your own `Lossless.dll`, see v1.1): `~55–60 FPS` output on our test console.
- **Overlay menu `L + R + Down`** now also has `FSR 1.0` (`OFF` / `ON`) and `FSR SHARP` (`LOW` / `MED` / `HIGH`).
- Fix: Noir mode `SharedMemory` vertex unpoison.
- New patch `0006-rexglue-sdk-fsr1-v46.patch` (applied after `0005` by `scripts/apply_patches.sh`).
- **You must use your own legally obtained Xbox 360 game files.** No game files, binaries or recompiled game code are in this repository.

**Port made by CATLANTERN with Grok Bot.**

## v1.1 (`BUILD_V45_FINAL`) — what's new

- **Optional native Lossless Scaling (LSFG 3.1) 2x Frame Generation** on Nintendo Switch 2: the LSFG
  compute passes run on the console GPU through Vulkan (native `FP16`), submitted asynchronously with a
  GPU semaphore (`done_sem_`) and half-frame pacing between the generated and the real frame.
  Shaders are translated at runtime from **your own** `Lossless.dll` (DXBC -> SPIR-V via `dxbc-spirv`)
  and cached on the SD card. Frame Gen is **OFF by default**; without the DLL the port runs normally.
- **In-game overlay menu: `L + R + Down`** (D-pad to move/change; game input is paused while it is open):

  | Item | Values |
  | --- | --- |
  | `FRAME GEN` | `OFF` (default) / `2X` |
  | `FG MODE` | `PERF` / `NORMAL` |
  | `FLOW SCALE` | `25%` / `50%` / `75%` |
  | `FPS CAP` | `30 FPS` (default) / `UNCAPPED` |
  | `FPS HUD` | `OFF` (default) / `ON` |

- **Real Switch 2 benchmark** (handheld, GPU 561 MHz, `960x540`): base `29.7–29.9 FPS`
  (`~60 FPS` output with 2x FG), `p95 = 34.9–36.1 ms`, LSFG GPU compute `1.9 ms` (`PERF`) / `3.5 ms` (`NORMAL`).
  Measured on one console (firmware 23.0.1, kaiHEN); results may differ.

### Legal requirements (v1.1)

1. You must provide your **own legally obtained Xbox 360 dump** of *Spider-Man: Shattered Dimensions*.
2. Frame Generation is optional and requires your **own licensed copy of Lossless Scaling (Steam)**.
   Copy `Lossless.dll` from your install to `SD:/switch/spidermansd/Lossless.dll`. This repository
   contains **no** Lossless Scaling files, shaders or SPIR-V. Without the DLL, Frame Gen stays OFF.
3. Built on open-source work: [lsfg-vk](https://github.com/PancakeTAS/lsfg-vk),
   [dxbc-spirv](https://github.com/doitsujin/dxbc-spirv), [rexglue-sdk](https://github.com/rexglue/rexglue-sdk),
   libounce / OunceVK and kaiHEN. Lossless Scaling belongs to its developer; this project is not affiliated with it.

### v1.1 кратко по-русски

- **Port made by CATLANTERN with Grok Bot.**
- Опциональная **генерация кадров LSFG 3.1 (2x)** прямо на Switch 2; по умолчанию выключена.
  Нужен **свой** купленный Lossless Scaling (Steam): положи `Lossless.dll` в `SD:/switch/spidermansd/`.
- Меню в игре: **`L + R + Вниз`** — `FRAME GEN`, `FG MODE`, `FLOW SCALE`, `FPS CAP` (`30 FPS` / `UNCAPPED`), `FPS HUD`.
- Тест на портативе (561 МГц, `960x540`): база `29.7–29.9 FPS`, `~60 FPS` с FG 2x, `p95 = 34.9–36.1 мс`, LSFG `1.9 / 3.5 мс`.

---

## Legal / DMCA notice

- This repository contains **no game code, no game assets and no binaries**: no `default.xex`,
  no `gamelogic.dll`, no `.pkz` archives, no textures, audio, video, disc images or compiled `.nro`.
- It contains only the Switch 2 port shell, build scripts, the code-generation template and patches
  against the open-source ReXGlue SDK.
- **You must supply your own legally obtained Xbox 360 copy** of the game and dump it yourself:
  Title ID `41560881`, Media ID `06AAF6AB`, disc version `0.0.0.1`. The expected executable hashes are in
  [`disc-manifest.json`](disc-manifest.json).
- Do not upload or share recompiled output (`generated/`), extracted game files or built `.nro` files:
  they contain the game's copyrighted code or data.
- *Spider-Man: Shattered Dimensions* and all related names and characters belong to their respective
  owners. This project is not affiliated with or endorsed by them, Nintendo, Microsoft or Activision.

---

## Кратко по-русски

**Project Spider** — незавершённый (WIP) нативный порт *Spider-Man: Shattered Dimensions* с Xbox 360
на Nintendo Switch 2 через homebrew.

- **Юридически:** в репозитории **нет** файлов игры и рекомпилированного кода игры. Нужен **свой**
  легально купленный диск Xbox 360 (Title ID `41560881`, Media ID `06AAF6AB`, версия `0.0.0.1`).
- **Проверено на Switch 2 (прошивка 23.0.1 + kaiHEN):**
  - запускаются меню и уровни всех четырёх вселенных (Удивительный, Нуар, 2099, Ultimate);
  - в последних сборках `V36–V40` — **0 крашей**;
  - звук работает (`ff_xmaframes_decoder`), утечка аудио-буферов исправлена;
  - освещение чистое у всех четырёх Пауков, костюм Удивительного чистый (`V39`/`V40`);
  - портатив (CPU 1702 МГц, GPU 561 МГц): Нуар `37.7–47.4 FPS` (без ограничения), тяжёлый уровень
    Удивительного (Крэйвен) — медиана `28.7 FPS` (`34.9 мс` в среднем) с пейсером 30 FPS;
  - сборка `V41` с внутренним разрешением `960×540` на железе дала **самую стабильную частоту
    кадров** в портативе.
- **v1.0 (`BUILD_V42`)** — полировка поверх `V41`: счётчик FPS скрыт по умолчанию и включается
  комбинацией **`L + R + Plus`**, **`L + R + Minus`** сохраняет дамп «чёрного ящика», явно задан
  регион US (`--kernel.user_country=103`), метаданные NACP `1.0.0`. Эти правки `V42` **ещё не
  подтверждены тестом на железе**.
- Честно: стабильные 30 FPS в самых тяжёлых сценах в портативе пока не гарантированы.

---

## Verified hardware status

Tested on Nintendo Switch 2, firmware **23.0.1**, **kaiHEN**, launched as a homebrew `.nro`.

| Area | Status |
| --- | --- |
| Boot, main menu | Working |
| Gameplay, all 4 universes (Amazing, Noir, 2099, Ultimate) | Boots and runs menus and levels |
| Stability | 0 crashes in recent builds `V36`–`V40` |
| Audio | Working via `ff_xmaframes_decoder`; audio buffer ring leak fixed |
| Lighting | Clean on all 4 Spider-Men (`V39`/`V40`) |
| Amazing Spider-Man suit texture | Clean (`V39`/`V40`; a rectangular texture corruption seen in `V38` was fixed in `V39`) |
| Long sessions (1–2 h, full levels, bosses, cutscenes) | Not yet systematically tested |

### Performance (handheld: CPU 1702 MHz, GPU 561 MHz), `BUILD_V39` logs

| Scene | Result |
| --- | --- |
| Main menu | ~29–33 FPS |
| Noir | `37.7–47.4 FPS` (uncapped; frame pacer targets 30) |
| Heavy Amazing / Kraven level | median `28.7 FPS` (`34.9 ms` average frame), p90 ~`38.5 ms` |

- A 30 FPS frame pacer (target `33.0 ms` since `V40`) smooths frames that already reach 30 FPS; it
  cannot raise frames that take longer than 33 ms.
- **Honest limit:** in the heaviest handheld scenes the GPU is fill-rate bound, so a rock-solid
  30 FPS everywhere is not guaranteed yet.
- `BUILD_V41` reports a `960×540` video mode to the title so it renders at a lower internal
  resolution (~26.5% fewer pixels). **Confirmed on hardware as the most stable build for frame
  pacing on Switch 2 handheld.** The `960×540` path can be disabled in
  `include/rex/kernel/xboxkrnl.h` (`FillXVideoMode`) after applying the patches.

### v1.0 (`BUILD_V42`)

`BUILD_V42` keeps the `BUILD_V41` `960x540` performance base and adds polish on top:

- on-screen FPS counter **hidden by default**, toggled with **`L + R + Plus`**;
- **`L + R + Minus`** still dumps the black-box crash log;
- explicit US console country (`--kernel.user_country=103`) in addition to English
  (`--kernel.user_language=1`);
- NACP metadata version `1.0.0`.

**The `V42` polish changes have not been confirmed on hardware yet.**

## Controls and hotkeys

Positional Switch layout (the button in the same physical position as on an Xbox 360 pad):

| Switch | Xbox 360 |
| --- | --- |
| `B` (bottom) | A |
| `A` (right) | B |
| `Y` (left) | X |
| `X` (top) | Y |
| `L` / `R` | LB / RB |
| `ZL` / `ZR` | LT / RT |
| `+` / `-` | Start / Back |
| Sticks, D-pad, stick clicks | same |

Hotkeys:

- **`L + R + Plus`** — show/hide the on-screen FPS counter (hidden by default since v1.0).
- **`L + R + Minus`** — dump the black-box crash log to `sdmc:/switch/spidermansd/logs/`.

The in-game button prompt icons are stored in the game's own `.pak` archives, so they still show
Xbox 360 glyphs; this port does not modify game archives.

## Tech stack

- **devkitA64** (aarch64-none-elf GCC) and **libounce** (Switch 2 homebrew runtime, `Switch2.cmake`)
- **ouncevk** / Mesa NVK Vulkan driver
- **libkaihen**
- **rexglue-sdk v0.13.1** (ReXGlue static recompilation runtime + Xenos Vulkan GPU emulation)
- Base game project files and patches from [ibuhs/SpidermanSDiOS](https://github.com/ibuhs/SpidermanSDiOS)
- FFmpeg (rexglue fork) with `ff_xmaframes_decoder` for XMA audio

## Repository layout

```
CMakeLists.txt                 Switch 2 build of the port (links recompiled code you generate yourself)
spidermansd_manifest.toml      ReXGlue codegen manifest
disc-manifest.json             Expected hashes of the supported executables
src/                           Switch 2 entry point, boot trace, heap fix, shims, game-specific hooks
templates/codegen/             Static module registration template for codegen
patches/                       Switch 2 patches against rexglue-sdk v0.13.1 and its submodules
scripts/apply_patches.sh       Clone/patch the SDK
scripts/build_switch2.sh       Build runtime, port and package the .nro
scripts/audit_dmca.sh          Check that no game files or binaries are tracked
third-party/                   License notices of upstream projects
```

### Switch 2 changes in `patches/`

- Switch 2 platform layer: memory, fibers, dynlib, `src/apu/switch2` audio driver,
  `src/hid/switch2` input, `src/ui/switch2`, `nn::vi` Vulkan surface.
- Safe 8-bit non-HDR `resolve_to_texture` gate (HDR/float/gamma resolves stay on the strict path,
  which keeps lighting clean).
- 30 FPS frame pacer (`33.0 ms`) in the Vulkan presenter path.
- `Switch2AudioDriver` buffer ring leak fix.
- 64 MB VMA allocation blocks so freed texture memory returns to the OS.
- 1024-entry descriptor pool.
- `FillXVideoMode` `960×540` toggle (`V41`, confirmed most stable on handheld).
- v1.0 (`V42`): FPS counter hidden by default (`Switch2FpsHudVisible()` in `vulkan_presenter.cpp`),
  `L + R + Plus` toggle in `switch2_input_driver.cpp`.
- SD log commits throttled to once per 10 s (in `src/boot_trace.cpp`).

## Build

All commands run from this repository root. Keep `input/`, `generated/`, `build*/` and `out/`
private — they hold your game files or code derived from them.

### 1. Patch the SDK

(v1.1 also needs [dxbc-spirv](https://github.com/doitsujin/dxbc-spirv) cloned next to this repo, or `-DDXBC_SPIRV_DIR=...`.)

```sh
scripts/apply_patches.sh        # clones rexglue-sdk v0.13.1 into ../rexglue-sdk and applies patches
```

### 2. Provide your own game dump

Extract your own disc dump and place the files as:

```
input/default.xex
input/data/gamelogic.dll
```

Check the SHA-256 hashes against `disc-manifest.json`.

### 3. Recompile the game code

Use a host build of the `rexglue` codegen tool from rexglue-sdk v0.13.1:

```sh
rexglue codegen spidermansd_manifest.toml
```

This writes `generated/default/` and `generated/gamelogic/`.

### 4. Build the NRO

```sh
scripts/build_switch2.sh       # optional: NRO_ICON=/path/to/own_256x256.jpg
```

Optional icon: no icon is included in this repository. If you want one, make your own square
**256×256 JPEG** and either pass it as `NRO_ICON=/path/to/icon.jpg`, or put it at `assets/icon.jpg`
and run with `NRO_ICON=assets/icon.jpg`. `assets/` and `*.jpg` are git-ignored; do not commit
copyrighted cover art.

### 5. Install on the SD card

```
sdmc:/switch/spidermansd/spidermansd.nro
sdmc:/switch/spidermansd/default.xex        (your own dump)
sdmc:/switch/spidermansd/data/...           (your own dump, including data/gamelogic.dll and .pkz files)
```

Logs are written to `sdmc:/switch/spidermansd/logs/`.

## Roadmap

- Nintendo Switch button prompts and a custom controller layout
- Home menu forwarder with cover art
- Longer stability runs and further frame-time work
- Other Xbox 360 Spider-Man titles

## Credits and license

**Port made by CATLANTERN with Grok Bot.**

- [ReXGlue SDK](https://github.com/rexglue/rexglue-sdk) and the Xenia project it derives from —
  see [`third-party/ReXGlue-LICENSE`](third-party/ReXGlue-LICENSE).
- [ibuhs/SpidermanSDiOS](https://github.com/ibuhs/SpidermanSDiOS) for the base project files,
  game hooks and codegen template.
- Switch 2 homebrew toolchain: devkitPro / devkitA64, libounce, Mesa NVK, kaiHEN.
