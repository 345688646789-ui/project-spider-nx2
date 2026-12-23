# AI HANDOFF — Project Spider (Marvel's Spider-Man PS4 → Nintendo Switch 2)

**Port made by CATLANTERN with Grok Bot**

> Read this whole file before changing anything. It records what already works, what has been
> ruled out by hardware tests, and what the latest (`v36`) log actually shows. The goal is that a
> new AI (or the same one after a usage-limit reset) can continue at **`v37`** without repeating
> dead ends or overstating progress.

---

## 1. Project identity & hard rules

| Item | Value |
| --- | --- |
| Game | *Marvel's Spider-Man* PS4, `CUSA11995`, v1.19 (static recompilation of the user's own `eboot.bin`) |
| Target | Nintendo Switch 2, firmware **23.0.1**, **kaiHEN 20261219.1** (launched via Civilization VII 1.0.0 title override, holding R) |
| Base code | `bloodborne-ounce` static recompiler + PS4 HLE runner + shadPS4-based `bbgpu` Vulkan renderer on Mesa NVK (OunceVK) |
| Current baseline | **`v36`** (`0.1.0-s1-v36`), build script `build-sm-stage1-v36.sh` |
| Repository | `345688646789-ui/project-spider-nx2`, folder `marvel-spider-man-ps4/` |

Hard rules (non-negotiable):

1. **Credit signature** `Port made by CATLANTERN with Grok Bot` must stay in the README, in the
   `.nro` NACP author metadata, and in the in-game overlay menu footer.
2. **The Switch 2 stays strictly offline** (never Wi-Fi; the user fears Nintendo would remove kaiHEN).
   Files move over **USB-C via OunceVault + OpenMTP** from the user's Mac (account `alexandr`).
   **Never ask the user to pull the microSD card** — they said that is not an option. Logs come back
   the same wired way.
3. **Never commit or publish** copyrighted game files (`eboot.bin`, archives, saves), binaries
   (`.nro`, `.elf`, `.a`, `.o`, `.nacp`, `.xz` parts), `libsmrecomp.a` (derived from the game), raw console
   logs, or secrets/tokens. Only clean source and documentation.
4. **Honesty rule.** Never exaggerate a breakthrough, never call a fix certain before the user's
   test log confirms it, and never judge FPS from raw `perf:` lines alone — those lines do not say
   what was on screen (pause, menu, loading, or Spider-Man outside the map). The user's own
   impression is the reference. Real Manhattan gameplay is **~7–10 FPS** by the user's feel.
5. **Language with the user:** Russian, informal «ты», warm tone; bold key phrases, bullet lists,
   inline code, SHA-256 hashes, and Mac Terminal commands. Never give direct links to pirated files.
6. User priorities, in order (stated by the user): **(a) the game must start/load normally**
   (menu and the ~9-minute save load), **(b) no loading interruptions while web-swinging**,
   **(c) FPS**, which the user said can wait for now.

---

## 2. Current baseline (`v36`)

### Memory layout (from README / boot log)
| Region | Size |
| --- | --- |
| `OverrideHeap` total | **8609 MiB** |
| Guest PS4 arena | **5824 MiB** (low 512 + direct 5248 + flexible 64) |
| Host heap | **2783 MiB** |
| `big-alloc` region | **2048 MiB** (`v36`; `BB_REGION_KEEP_LARGE` = 64 MiB reserve for NVK 16 MiB segments) |
| Insomniac `TextureAlloc` | **576 MiB** phys / **1152 MiB** VA (36864 × 16 KiB pages) |

### Clocks
On charger: CPU **1702 MHz**, GPU **1389 MHz**, memory **3750 MHz**. The `v36` run logged
CPU 1702 / GPU 1389 MHz throughout, 28→46 °C, charging.

### Build
```bash
DEVKITPRO=/opt/devkitpro bash build-sm-stage1-v36.sh     # -> build/sm_ps4_stage1_v36.nro
```
Invariant: `build/sm_recomp/libsmrecomp.a` ≈ **435 MiB** (455,632,356 bytes), **403,456** functions,
SHA-256 `781eba4ab978d4d42db7ccdb6929aa272e480897b457c19616cff55bf34039a4`. If a rebuild changes it,
something regenerated recompiled code — stop and check.

### Packing for delivery (user downloads parts into `~/Downloads`)
```bash
xz -9 -k -T0 sm_ps4_stage1_v37.nro
split -b 24m -d -a 2 sm_ps4_stage1_v37.nro.xz sm_ps4_stage1_v37.nro.xz.part
sha256sum sm_ps4_stage1_v37.nro
# On the Mac:
cat sm_ps4_stage1_v37.nro.xz.part00 sm_ps4_stage1_v37.nro.xz.part01 sm_ps4_stage1_v37.nro.xz.part02 | xz -dc > sm_ps4_stage1_v37.nro
shasum -a 256 sm_ps4_stage1_v37.nro
```
(`v36`: 270,933,105 bytes, SHA-256 `853eac93dc31ccc34dfc08afdaa0acc01e46e440e7654c6dfdd801920055e278`.)

### Overlay controls
Tap **`+` + `-`** together = in-game menu (Performance: `FSR 1.0`, `VRS`, `GPU flush`; all default off/off/2000 µs).
Hold **`+` + `-`** for 2 s = exit to launcher.

### Symbolication
- Guest PCs in `SAMPLE`/`WHERE`/`WAITS` lines are **offsets into the game image** (`+0x…`).
- Host PCs in the log are runtime addresses with **runner text at `0x8000000`**: ELF vaddr = logged − `0x8000000`.
  Example: `bbgpu FATAL: _Exit(23) from 0x8577654` → `0x577654` = `assert_fail_impl`.

---

## 3. Verified history (`v17` → `v36`) and dead ends

### What works (hardware-verified by the user unless noted)
- Instant boot: first frame ~**14–18 s** (`shader_precache=off`).
- Continue + autosaves (`i20slot0-s-autosave`, `i20-prefs`) load.
- Live Manhattan gameplay and web-swinging at **~7–10 FPS** (user's feel).
- `info32 13` crash from PS `0x2d7dc720`: `Breadcrumbs::ShouldSkipPs` (`vk_breadcrumbs.cpp`) skips that
  shader's draws from its 2nd compile on, wired into `DrawRecord`/`DrawIndirectRecord` (`vk_rasterizer.cpp`).
  **But see §4: `info32 13` came back in `v36`.**
- AJM speech error `0x80930005` fixed at API level (`prot & (0x11 | 0x02)`). The user has not yet
  confirmed hearing speech in Manhattan.
- Parallel NAND I/O: per-file `slot_locks` in `runner/file/bb_switch_file.c` (was one global `file_lock`).
- `Asset Load Thread` progressive backoff (no more ~720k `pthread_yield`/5 s).
- Core pinning (`runner/thread/bb_switch_sched.c`): `Render Thread` → core 5, `GpuCommandProcessor` → core 4, others → cores 0–3.
- `BB_BUFFER_STATS=0`, `BB_PASS_BREAKS=0`, `BB_RECOMP_TARGETS=0`; lockless `sceVideoOutIsFlipPending`.
- Live `VRS` / `GPU flush` / `FSR 1.0` toggles.
- `v35`: `region_small_last_resort()` so small (<1 MiB) allocations are not rejected by the reserve
  (fixed the Rust/NAK `memory allocation of 64 bytes failed` abort of `v34`).

### Already ruled out — do NOT spend builds retrying
| Idea | Why it is ruled out |
| --- | --- |
| NAND / `file_lock` / disk read speed as cause of the 9-minute save load | `v35`: ~552 MiB read in 9 min, last ~100 s had **zero** reads. `v36` `do_read()` timing: the whole save load spent only **~2.7 s** inside `read()` (§4). |
| `VRS 4×4`, `GPU flush 10000` for Manhattan FPS | Manhattan is CPU-bound; GPU submit wait is small relative to frame time. |
| 4-thread shader `WarmUp` | Regressed ~1.9× on `programs_mutex`. |
| `TextureCache` thresholds alone for the save load | No `heap emergency` during the `v35`/`v36` save load. |
| `v36` TextureCache caps (32/sweep, 2 s age) for web-swing streaming | User: "по паутине ничего не изменилось"; log still shows `heap emergency` and **1179 evictions** in 726–786 s (§4). |

---

## 4. `v36` hardware test — forensic findings

Log: one `v36` run, 6400 lines, 0 → **876.34 s**, charging. User report: *"по паутине ничего не
изменилось, всё так же 10 сек и всё падает"* (web-swinging unchanged; ~10 s and it falls/crashes).

Approximate timeline (from log markers; the log cannot show what was on screen):
boot/videos 0–~30 s → intros ~30–157 s → menu/Continue (autosave opened **163.64 s**) →
**save load ~188 → ~690 s (~8.4 min, 6–7.4 fps)** → transition ~690–745 s → **Manhattan ~745–875 s
(log `perf:` 10–13 fps)** → crash **875.15 s**.

### 4.1 Crash at 875.153 s — GPU `info32 13` is BACK
```
[875.153] MESA: error: native: completion join failed: status 7 ... channel error 0xd detail 0x0 status 0xffff
[875.186] GPU channel fd .../dev/nvhost-gpu: error notification status 65535, info32 13 = graphics exception (a shader or fixed-function unit faulted)
[875.213] MESA: error: native: submission failed; the primary arena is poisoned
[876.221] GPU [Debug] <Critical> vk_rasterizer.cpp:672 GpuSignalLoop: Assertion Failed!
[876.225] Device lost while waiting for the GPU
[876.236] vk_scheduler.cpp:1725 Assertion Failed! / Device lost during submit
[876.267] Failed to get master semaphore value: ErrorDeviceLost
[876.295] bbgpu FATAL: _Exit(23) from 0x8577654   (assert_fail_impl)
[876.344] thread 6 end
```
- **Not** an out-of-memory abort (contrast `v34`'s `64 bytes failed`). No `abort` from Rust.
- The known bad PS `0x2d7dc720` was still being skipped: compiled at 186.89 s (#1), 203.98 s (#2),
  **723.11 s (#3)**, and `SKIPPED draw with ps 0x2d7dc720 (compile_count=3, skipped=56500)` at 870.47 s.
  So either `0x2d7dc720` still reaches the GPU through a path the skip does not cover, or **another
  shader/draw** faults. The log does not identify the faulting shader. Right before the fault, new
  shaders were compiling in the background: fs `0xf76401eb`, `0xc31a6071`, vs `0x6d10a4ed`,
  fs `0x5bc87aeb`, `0x94b5d1e3` (874.87–875.14 s) — candidates only, not proven.
- Memory just before: big-alloc 1971 of 2048 MiB, largest free run 16 MiB, regular heap ~137 MiB free (867.8 s).
  One `Out of host memory (#1)`: 16 MiB failed at **728.889 s** from `0x81e68b0` (`native_owner_take_room`,
  NVK native device owner) — survived, not the crash.

### 4.2 NEW Render Thread 1000 Hz RIP sampler during the save load (~190–690 s)
Aggregate over 50 windows / 462,399 samples:
| Guest PC | Share | What it is |
| --- | --- | --- |
| `+0x1691950` | **64.5%** | a stub of **50× `pause`** (`0x1691950`–`0x16919b4`), called from `0x137309f` |
| `+0x16334e0` | 6.0% | allocator-like helper called at `0x1373085` |
| `+0x148f5a0` | 4.3% | resource/queue helper on `0x53e1020`/`0x53e13b0`, called at `0x1373092` |
| `+0x283c530` | 3.3% | |
| `+0x1373048..+0x13730b7` | ~11.6% together | the loop body itself |

The loop (Render Thread):
```
1373040: mov  rdi, r15
1373043: call 0x1350c70          ; returns [r15+0x10]
1373048: test rax, rax
137304b: je   0x13729f8          ; exit only if null
...
1373085: call 0x16334e0
1373092: call 0x148f5a0
137309f: call 0x1691950          ; 50x pause  <-- 64.5% of RT samples
13730b2: call 0x139a3e0          ; = "xor eax,eax; ret"  -> ALWAYS returns 0
13730b7: test al, al
13730b9: je   0x1373040          ; always loops back
```
So the Render Thread spins in this loop, and roughly two thirds of its time is spent in the
50-pause delay. Each `pause` becomes `rc_pause()` → `bb_spin_wait()` = one ARM `yield`
(`runner/bbcpu/src/recomp/rc.h`, `runner/thread/bb_switch_sched.c`). **This is the strongest lead for
the 9-minute load, but it is not yet proven** that the delay is what stretches the load (it may be a
deliberate backoff while waiting on other threads). For comparison: intros 30–157 s `+0x1691950` 52.3%,
Manhattan 748–870 s 46.7%.

`main` during the save load: `+0x148ee97` **43.1%** (right after `call 0x16915e0` in function
`0x148ee70`, resource queue `0x53e1020`). `v36 LOAD` `main_wait` in the save load: 48,576 calls,
**371.9 s** total, avg **7.7 ms** per call (Manhattan: avg 43.8 ms).

Translator spike still present: "into the translator" reached **204,800/s at 540 s**, 198,656/s at 550 s,
146,227/s at 560 s (530–590 s), previously attributed to `libc.prx` `+0x4e700`/`+0x4fd40`
(`std::basic_string<wchar_t>`).

### 4.3 NEW `v36 IO (10s)` — `do_read()` timing (`pread` = 0 calls everywhere)
| Phase (log seconds) | read calls | MiB | time inside read | avg KiB/call | busy MiB/s |
| --- | --- | --- | --- | --- | --- |
| boot 0–30 | 4,837 | 275.6 | 1,128.5 ms | 58.3 | 244 |
| intros 30–157 | 3,217 | 438.4 | 2,216.5 ms | 139.5 | 198 |
| menu 157–188 | 1,263 | 222.8 | 1,053.2 ms | 180.6 | 212 |
| **save load 188–690** | 3,291 | **492.7** | **2,714.1 ms** | 153.3 | 182 |
| transition 690–726 | 307 | 48.7 | 284.4 ms | 162.5 | 171 |
| Manhattan 726–870 | 618 | 69.3 | 806.5 ms | 114.9 | 86 |

No `v36 IO` lines were printed for 607–688 s (no reads in that stretch). **Disk reads cost ~2.7 s of
the ~500 s save load — reading is definitively not the bottleneck.**

### 4.4 NEW `v36 LOAD` + TextureCache in Manhattan
- `TextureCache` image count: 753 (685 s) → **1778 (728.8 s)** → **1939 (740.3 s)** → 1693 → 1482 →
  1258 → 1034 (781.9 s) → 1006 (792 s) → ~1001–1039 until the crash.
- `heap emergency` from **728.8 s to 784.8 s**, evictions per ~5–6 s report: 16, 64, 96, then
  **128** eight times, 107 → **1179 evictions in 726–786 s**, 1249 after 720 s. "0 written back".
  The 32-per-sweep cap limits one sweep, but sweeps run every 16 submissions, so totals stayed large.
- After 790 s evictions dropped to 0–3, with small bursts at 845 s (3) and 851 s (38).
- Host heap free in Manhattan ~137–148 MiB; big-alloc 2007–2023 of 2048 MiB, largest free run 8–16 MiB.
- Conclusion: the `v36` TextureCache change **did not** stop Manhattan texture thrashing, matching the
  user's report. Whether the thrash is what shows the loading icon after ~10–20 s of swinging is
  plausible but not proven by the log.

---

## 5. Prioritized plan for `v37+`

1. **Fix the `v36` crash (`info32 13` at 875.15 s) first — stability.**
   - Find which draw/shader faults now. Add a lightweight "last recorded draws" ring (pipeline hash,
     VS/PS/CS hash, stage_enable, indexed/indirect) dumped at the driver's first GPU error, and check
     every path that can still execute PS `0x2d7dc720`: `DrawRecord`/`DrawIndirectRecord` in
     `vk_rasterizer.cpp` (skip at lines ~2234 and ~2414), plus draws handled by `FilterDraw`,
     tessellation paths, and compute dispatches if the hash can appear there.
   - Check the shaders compiled just before the fault (listed in §4.1).
2. **Attack the ~9-minute save load using the sampler result.**
   - Instrument the loop `0x1373040`–`0x13730b9`: iterations/s, time in `0x148f5a0`, `0x16334e0`,
     and the 50×pause stub, and what `[r15+0x10]` waits for.
   - Candidate experiment (must be tested, not assumed): shorten or neutralise the 50×`pause` at
     `0x1691950` **only for the call at `0x137309f`**, or make `rc_pause` cheaper. Watch for
     timing/sync regressions.
   - Investigate the `libc.prx` `+0x4e700`/`+0x4fd40` translator spike (530–590 s, up to 204.8k/s).
   - Do not revisit disk I/O for this (§3, §4.3).
3. **Manhattan streaming / loading icon while web-swinging.**
   - Find why `heap emergency` still triggers at 728–785 s with ~137–148 MiB host heap free
     (check `total_used_memory` vs `critical_gc_memory`, `room` calculation in
     `texture_cache.cpp` ~1436–1456), and why 1939 → 1006 images were dropped.
   - Consider a time-based sweep budget (e.g. max evictions per second) instead of per-sweep caps.
4. **Reach 20–30+ base FPS** (after loading is acceptable):
   - `renderer/shadps4/video_core/buffer_cache/buffer_cache.cpp`: `UnifiedGuestMemory` path,
     ~83k/s `stream_buffer` copies.
   - `recomp/bloodborne-recomp/tools/recomp/bbrecomp.c`: native ARM64 F16C (`vcvtps2ph`/`vcvtph2ps`)
     + MXCSR handling, and ~4,641 missed addresses (`sm_ps4-recomp-missed.txt`, kept locally, not in repo).
   - Adapt `vk_scene_resolution.cpp` (`SceneTargets`) for 720p/540p + FSR 1.0.
   - FSR 3 / frame generation only once base FPS ≥ 20.
5. **Known visual bugs, deferred until stable 20+ FPS:**
   - stage `0x145` tessellation: `hull_shader_transform.cpp:424`, hull shader `0xbed85319`
     (menu city background & suit artifacts).
   - Peter Parker red-skin artifact in the opening 3D cutscene.

---

## 6. Workflow checklist for the next AI
- [ ] Read this file and `README.md`.
- [ ] Confirm `libsmrecomp.a` hash before building.
- [ ] Make one focused change set per build; keep telemetry cheap.
- [ ] Build `v37`, verify with `runner/check-nro.py`, pack into parts, give SHA-256.
- [ ] Ask the user (in Russian) for the log via USB-C (OunceVault + OpenMTP), never microSD removal.
- [ ] Report results honestly, tied to what the user saw on screen.
- [ ] Push only clean source/docs to GitHub.
