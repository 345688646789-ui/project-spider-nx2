# Project Spider — Spider-Man: Shattered Dimensions (Nintendo Switch 2 Homebrew Port, WIP)

**Project Spider** is a work-in-progress native Nintendo Switch 2 homebrew port of the Xbox 360 game
*Spider-Man: Shattered Dimensions* (Beenox, 2010). The game's PowerPC executables are statically
recompiled to ARM64 C++ with [ReXGlue](https://github.com/rexglue/rexglue-sdk), and graphics go through
the ReXGlue Xenos Vulkan backend on Mesa NVK (OunceVK).

> **Status: WIP / experimental.** Current source version: **v1.0** (`BUILD_V42`), built on the
> `BUILD_V41` `960x540` performance base. The `V42` polish changes are **pending hardware
> confirmation**. Everything below comes from real tests on one Switch 2 (firmware 23.0.1, kaiHEN).
>
> **Bring your own Xbox 360 dump.** This repository contains no game files, no binaries and no
> recompiled game code. See the legal notice below.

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

- [ReXGlue SDK](https://github.com/rexglue/rexglue-sdk) and the Xenia project it derives from —
  see [`third-party/ReXGlue-LICENSE`](third-party/ReXGlue-LICENSE).
- [ibuhs/SpidermanSDiOS](https://github.com/ibuhs/SpidermanSDiOS) for the base project files,
  game hooks and codegen template.
- Switch 2 homebrew toolchain: devkitPro / devkitA64, libounce, Mesa NVK, kaiHEN.
