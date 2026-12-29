# Switch 2 patches

Diffs against upstream [rexglue-sdk v0.13.1](https://github.com/rexglue/rexglue-sdk/releases/tag/v0.13.1)
(`0834472`) and its submodules. Apply them with `scripts/apply_patches.sh`.

| Patch | Applies to | Contents |
| --- | --- | --- |
| `0001-rexglue-sdk-v0.13.1-switch2.patch` | rexglue-sdk root | Switch 2 platform layer (memory, fibers, dynlib), `src/apu/switch2` audio driver, `src/hid/switch2`, `src/ui/switch2`, `nn::vi` Vulkan surface, Xenos Vulkan renderer changes for NVK, CMake changes |
| `0002-ffmpeg-submodule-switch2.patch` | `thirdparty/FFmpeg` (`0604b46`) | Switch 2 aarch64 FFmpeg config (`config_switch2_aarch64.h`) |
| `0003-spdlog-submodule-switch2.patch` | `thirdparty/spdlog` | `tm_gmtoff` guard for Switch |
| `0005-rexglue-sdk-lsfg-v45-final.patch` | rexglue-sdk root, after `0001` | v1.1: `LsfgNx2` LSFG 3.1 compute engine (`lsfg_nx2.*`), optional Vulkan features, presenter 2-pass FG + overlay menu, FPS cap modes, `L + R + Down` menu input |
| `0006-rexglue-sdk-fsr1-v46.patch` | rexglue-sdk root, after `0005` | v1.2.0 (updated in v1.3.0 with missing pieces for a clean apply): `Fsr1Nx2` AMD FSR 1.0 EASU+RCAS (`fsr1_nx2.*`, GLSL sources), presenter FSR pass + menu items `FSR 1.0` / `FSR SHARP`, Noir SharedMemory fix |
| `0004-renderdoc-header-switch2.patch` | `thirdparty/renderdoc/renderdoc_app.h` | Treat `__SWITCH__` like Linux for the calling convention macro |
| `0007-rexglue-sdk-audit-v47.patch` | rexglue-sdk root, after `0006` | v1.3.0 (`BUILD_V47`): native 2x MSAA capability check with 4x fallback and `MSAA_CAPS` log, Vulkan GPU timestamp fixes and 7-bucket GPU counters, `swap_id`, queue/submit/present timings, EDRAM resolve byte counters, `HostViewportCache`, plus SDK changes present in the v47 build |

Notable changes in `0001` (verified on hardware in `BUILD_V39`/`V40` unless noted):

- safe 8-bit non-HDR `resolve_to_texture` gate (`FindResolveDestinationAllowOverlap` only for
  unsigned `k_8_8_8_8` sources with `exp_bias == 0`; HDR, float, gamma and signed resolves keep the strict path);
- 30 FPS frame pacer, target `33.0 ms`;
- `Switch2AudioDriver` audio buffer ring leak fix;
- 64 MB VMA blocks;
- 1024-entry descriptor pool;
- `FillXVideoMode` `960x540` toggle (`BUILD_V41`, confirmed most stable on Switch 2 handheld);
- v1.0 (`BUILD_V42`, polish pending hardware confirmation): on-screen FPS counter hidden by default,
  drawn only when `Switch2FpsHudVisible()` is true (`vulkan_presenter.cpp`); `L + R + Plus` toggles it,
  `L + R + Minus` stays the black-box dump (`switch2_input_driver.cpp`).

The patches contain no game code or game data.
