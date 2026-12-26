# Racing Dynamite 3DS — Architecture & Roadmap

This document defines how **Racing Dynamite 3DS** mirrors the Linux port (`upstream/port/apps/racing_dynamite` + `upstream/port/backends/sdl3`) while keeping `upstream/port/core` completely untouched.

---

## 1. Design Principles

1. **Zero forks in `upstream/`**: `upstream/` is a clean Git submodule tracking `https://github.com/F1r3f0x/RacingDynamite.git` (`master`). All 3DS code lives outside `upstream/`. Any needed core portability fixes are upstreamed first and pulled via `./dev update-upstream`.
2. **Exact core reuse**: Drive `rd::Engine` directly through its inverted, frame-stepped lifecycle (`init()`, `tick()`, `mix_audio()`, `shutdown()`) and six pure HAL interfaces (`EngineContext::services`).
3. **Dual-generation hardware support**: Support both **Old 3DS / 2DS** (268 MHz ARM11, ~64 MB app RAM) and **New 3DS / New 2DS XL** (804 MHz + L2 cache via `osSetSpeedupEnable(true)`, ~124 MB app RAM).
4. **Original renderer first, GPU upgrade path later**: Start with the exact Original software renderer presented via a `citro3d` textured quad on the top screen. Keep the door open for an optional PICA200 hardware 3D race renderer in Phase 3 using the same `on_viewport` / `LisaSystem` inspection hooks used by Linux Enhanced Edition.
5. **Cross-platform save compatibility**: Read and write standard `IGN_WIN.BTZ` and `GHOSTS/*.GST` files via `rd::formats` so profiles remain 1:1 compatible with Linux and Windows.

---

## 2. Planned Repository Layout

```text
RacingDynamite-3DS/
├── .github/workflows/
│   └── release.yml                 # CI host tests, 3DS .3dsx build, and tagged GitHub Releases
├── upstream/                       # Unmodified F1r3f0x/RacingDynamite submodule
├── CMakeLists.txt                  # add_subdirectory(upstream/port) + 3DS targets (.elf/.smdh/.3dsx) + tex3ds assets
├── dev                             # Podman devkitARM build, host test, send, update-upstream
├── assets/                         # Build-ready 3DS art (icon48.png for .smdh, icon64.png & logo_banner.png -> .t3x)
├── docs/
│   ├── architecture.md             # This document
│   ├── icon.png                    # Full-resolution port icon
│   └── logo.png                    # Full-resolution project logo
├── tools/
│   ├── prepare_assets.py           # Extracts & validates GOG/ISO/data assets + music for 3DS/Azahar
│   └── test_3ds.py                 # Automated Azahar end-to-end smoke/regression test runner
└── src/
    ├── md/                         # Module intent per https://srcmd.org/ (entry: src/md/README.md)
    ├── shaders/
    │   └── race3d.v.pica           # PICA200 clip-space 3D vertex shader (picasso -> .shbin)
    ├── backend/                    # 3DS HAL backend (mirrors upstream/port/backends/sdl3)
    │   ├── ctr_audio.hpp/.cpp      # IAudioOutput (ndsp Channel 0 SFX ring)
    │   ├── ctr_backend.hpp/.cpp    # IClock, IInputSource (buttons + touch + key-tap), CtrUiHints
    │   ├── ctr_bottom_ui.hpp/.cpp  # citro2d bottom-screen touch companion & live race/telemetry UI
    │   ├── ctr_cd_audio.hpp/.cpp   # ICdAudio (ndsp Channel 1 + Core 1 Tremor OGG/WAV streamer)
    │   ├── ctr_log.hpp/.cpp        # Thread-safe, crash-safe SDMC logger + memory stats + terminate hook
    │   ├── ctr_menu_pica.hpp/.cpp  # PICA200 hardware 5-pass menu renderer (backdrop, panels, 3D cars, wipe)
    │   ├── ctr_profile.hpp/.cpp    # IGN_WIN.BTZ + GHOSTS/*.GST atomic save/load
    │   ├── ctr_race_pica.hpp/.cpp  # PICA200 hardware 3D race renderer (Z-buffer + LUT blend)
    │   ├── ctr_swkbd.hpp/.cpp      # Native 3DS swkbd applet for player-name entry
    │   ├── ctr_vfs.hpp/.cpp        # IFileSystem (SDMC FAT32, '\' -> '/', texture cache)
    │   └── ctr_video_c3d.hpp/.cpp  # Dual-screen citro3d/citro2d presenter (RGB565, HUD overlay, bottom UI)
    └── app/                        # 3DS entry point (mirrors upstream/port/apps/racing_dynamite)
        ├── autotest.hpp/.cpp       # Automated Azahar/3DS smoke & regression harness
        └── main.cpp                # Startup checks, heap EngineContext, main loop, aptMainLoop()
```

---

## 3. Core HAL Mapping

| Core HAL Interface | Linux Port (`sdl3` + `headless`) | Nintendo 3DS Port (`libctru` + `citro3d`) |
| :--- | :--- | :--- |
| **`hal::IClock`** | `SDL_GetPerformanceCounter()` + `RdGameClock` | `svcGetSystemTick()` (`SYSCLOCK_ARM11` = 268.11 MHz) wrapped with `RdGameClock`. |
| **`hal::IVideoOutput`** | `SDL_Renderer` uploading `320×200` / `640×480` indexed + `Palette256` | **`citro3d` (PICA200)** on top screen (`400×240`): convert 8-bit indexed frame + `Palette256` into a double-buffered linear `RGBA5551`/`RGB565` texture (`512×256` / `1024×512`), transfer via `C3D_SyncDisplayTransfer` / `GX_DisplayTransfer`, draw one aspect-preserving quad. |
| **`hal::IInputSource`** | `SDL_Gamepad` + keyboard + `GamepadUiHints` | `hidScanInput()` + `hidCircleRead()` mirroring `GamepadUiHints` (`confirm_prompt`, `results_advance`, `confirm_yes_scan`). |
| **`hal::IAudioOutput`** | `SDL_AudioStream` pulled in `fill_audio(engine)` | **`ndsp` Channels `2..9` (Hardware SFX)**: syncs `rd_core` voice lifetime via `AudioEngine::advance_voices()` (upstream `55e75074`) and maps up to 8 active voices directly to TeakLite DSP channels (`44100 Hz` on both Old 3DS and New 3DS) with on-demand `linearAlloc` PCM caching, hardware pitch/gain/looping (`~0.10 ms` CPU). Falls back silently (`audio_device_failed = true`) when `sdmc:/3ds/dspfirm.cdc` is missing. |
| **`hal::ICdAudio`** | `TocCdAudio` (`libsndfile` + `nlohmann_json`) | **`CtrCdAudio` (`ndsp` Channel `1` + Core 1 thread)**: streams `track02..08.ogg` (integer-only `libvorbisidec`/Tremor) or `.wav` at native `44100 Hz` directly into a `4 × 4096`-frame hardware ring on Core 1 (`APT_SetAppCpuTimeLimit(30)` + `ndspSetCallback`), letting the DSP resample and mix with SFX at zero Core 0 CPU cost. Synthesizes the CD TOC automatically and falls back to software `mix_into()` when `ndsp` is unavailable. |
| **`hal::IFileSystem`** | `PosixCaseInsensitiveVfs` | **`CtrVfs`**: SDMC FAT32 (case-insensitive), normalizes `\` -> `/`, reads from `sdmc:/3ds/RacingDynamite/data/`, writes user data to `sdmc:/3ds/RacingDynamite/profile/`. Small directory cache reduces repeated SD `stat()` calls. |
| **`hal::INetworkTransport`** | `TcpTransport` | **`hal::NullNetworkTransport`** initially (already in `rd_core`). Optional `soc:` TCP backend later for Wi-Fi LAN play compatible with Linux. |

---

## 4. Dual-Screen & Rendering Design

- **Top Screen (`400×240`, Stereoscopic 3D)**: Game output from `rd::Engine`. Default fresh 3DS profiles to `resolution_mode = 0` (`320×200`) to match the screen and keep software rasterization fast (`640×480` remains supported via `citro3d` downscaling). Both LCD screens use native `GSP_RGB565_OES` with `GPU_RB_RGB565` + `GPU_RB_DEPTH16` render targets, plus a `192 KiB` right-eye `RGB565` target sharing `top_target`'s `DEPTH16` buffer for hardware Stereoscopic 3D driven by `osGet3DSliderState()` via an exact off-axis stereo shift in `race3d.v.pica` (zero second-eye CPU scene prep).
- **Bottom Screen (`320×240`)**:
  - **Phase 3 (Active)**: GPU-rendered `citro2d` touch companion panel (`CtrBottomUi`) sharing the same `C3D_FrameBegin`/`C3D_FrameEnd(0)` pass as the top screen, organized as a **4-icon left sidebar (`52×240`)** + right content pane (`268×240`):
    1. **Swap UI**: Moves Ignition's native PICA200 race HUD (timers, position, speedometer dial/needle, gear, turbo bar, pursuit bar) onto the bottom screen via `CtrRaceRendererPica::draw_bottom_hud()` while keeping the rally-style turn indicator (`r.sign_tile`), start lights, finish panel, notifications, circular wipe, and rounded corners on the top screen.
    2. **Telemetry** *(default)*: Live car readout (speed in `km/h`, color-graded RPM bar, gear, current/best/total lap times, and turbo bar) that forces the game HUD onto the top screen.
    3. **Debug Settings**: Expanded diagnostics (git commit, build date/time, 3D/Interp status, FPS, split frame timings, PICA200/VRAM/audio/heap/LinRAM stats) with compact **Aspect** (`Hor+`/`4:3`), **Filter** (`Linear`/`Near`), and **Controls** (interactive 2×3 Controls Remapper) buttons.
    4. **Credits**: Embedded `64×64` port icon (`assets/icon64.png` via `tex3ds`), GitHub URL, author info (`F1r3f0x` / `https://plabin.cl`), and thank-you message to the original *Ignition* (1997) developers (Unique Development Studios (UDS) & Virgin Interactive).
  - Also integrates the native `swkbd` applet for driver name entry, and embeds `assets/icon48.png` as the Homebrew Launcher `.smdh` icon and `assets/logo_banner.png` (`tex3ds`) for idle/menu panels. `consoleInit(GFX_BOTTOM, ...)` is used only for fatal startup/missing-data errors.
- **PICA200 Hardware 3D Race Renderer + 60 FPS Interpolation (Phase 3C — Active)**: Reuses unmodified `rd::enhanced::{EnhancedClock, InterpolationState, TrackSeamStitcher, fit_lut_blend_table}` from `upstream/port/enhanced/src/` alongside `CtrRaceRendererPica` (`src/backend/ctr_race_pica.*` + `src/shaders/race3d.v.pica`). Sets `ctx->services.skip_software_race_render = true` (upstream `48a09f29` + `6a236ec0`) to skip software background/3D/HUD/wipe/corner/divider pixel work during races, Pause, and Results screens while keeping all HUD/RNG state updates bit-exact, coalesces immovable track chunks (unrotated and static rotated props, including seam stitches and static translucent `op == 19,20,23` geometry) into `2500×2500` spatial `WorldCell`s sharing one `world_mvp` uniform and bitmask-cached `frame_world_ibo[2]`, guards mutable core meshes (`skids`, `scenery_particles`, `weather.objects`) from baking, transforms instanced cars/props (including baked `op == 19,20,23` translucents) on the GPU via `mvp[4]` + `zBias`, routes `op == 13` rain streaks and 1-vertex `op == 1,2,7` scenery particles through dedicated float fast paths, uploads race/translucent/HUD textures to VRAM (512 KiB reserve, linear FCRAM fallback), renders the authentic `.PAN`-blended race HUD, 60 FPS feathered elliptical wipe, and rounded corners natively on PICA200 (zero software HUD swizzle), composites Pause and Results `.PAN` overlays onto both Left & Right eyes over the 60 FPS Hor+ 3D scene, throttles bottom-screen redraws to dirty frames, and adapts `InterpolationState` snapshots by FPS on Old 3DS. Live-toggleable back to Original Software (`lisa3d`) from the bottom touch screen.

---

## 5. Controls & `GamepadUiHints`

Mirror the `GamepadUiHints` state machine from `upstream/port/backends/sdl3/sdl_backend.cpp` so confirmation prompts (`Y`/`N` localized per language: EN=`21`, DE/SE=`36`, ES/IT=`31`, FR=`24`) and Championship results advancement (`Enter`=`28`) work cleanly with zero core changes. Fresh profiles default to **Joystick Mode 1**.

| 3DS Input | Racing (Default — Remappable on Bottom Screen) | Menus / Pause / Results |
| :--- | :--- | :--- |
| **Circle Pad** | Analog steering (15% deadzone) | Navigate menus |
| **D-Pad** | Digital steering | Navigate menus |
| **`A`** | Accelerate | Confirm / localized `Yes` (`A`) |
| **`B`** | Brake / Reverse | Back / `No` (`B`) |
| **`R`** | Turbo boost & horn | — |
| **`L`** | Look back (rear view) | — |
| **`Y`** | Shift Up (manual gearbox) | — |
| **`X`** | Shift Down (manual gearbox) | — |
| **`START`** | Pause / Resume | Skip intro / Cancel / Back (`Esc`=`1`) |
| **`SELECT`** | Cycle camera / toggle debug overlay | Cycle results camera (`Tab`=`15`) / debug overlay |

All 6 racing actions can be remapped live via **Debug → Controls** on the bottom touch screen (auto-swapping duplicates, saved to `sdmc:/3ds/RacingDynamite/profile/controls.cfg`) or by editing the 6 default fields at the top of `src/backend/ctr_controls.hpp`.

---

## 6. 3DS Hardware Constraints & Mitigations

| Constraint | Mitigation |
| :--- | :--- |
| **Small default main stack (~32 KB)** | Export `u32 __stacksize__ = 512 * 1024;` and `u32 __ctru_linear_heap_size = 16 * 1024 * 1024;` (giving Old 3DS ~44 MiB application heap instead of the 24 MiB default) and heap-allocate `std::make_unique<rd::EngineContext>()`. |
| **Old 3DS (268 MHz / 64 MB) vs New 3DS (804 MHz / 124 MB)** | Call `osSetSpeedupEnable(true)` at startup (no-op on Old 3DS). Default to `320×200` and profile memory usage against the Old 3DS budget. |
| **No `unsigned __int128` / slow software x87 on ARM32** | 3DS builds default to native ARM11 VFPv2 hardware `double` (`-DRD_SOFT_EXT80=OFF` + `RD_USE_SOFT_EXT80=0`) for playable performance on Old 3DS and New 3DS. `-DRD_SOFT_EXT80=ON` remains supported (via the upstream 64-bit-limb `u128` fallback in `ext80.cpp`, verified via `rd_ext80_tests` with `-DRD_FORCE_PORTABLE_U128=1`) if x87-exact determinism is desired. |
| **No Linux `O_PATH` / `unlinkat` / `mkstemp` on newlib** | `CtrProfile` uses standard `std::fopen`, temp file write, `std::rename`, and `std::remove`. |
| **Missing `dspfirm.cdc` or `data/`** | Print clear diagnostics on the bottom console and exit cleanly (for missing `data/`) or continue silently (for missing `dspfirm.cdc`). |
| **Compiler flags** | Keep `rd_core`'s semantic flags (`-fsigned-char -fwrapv -ffp-contract=off -fno-fast-math -fno-strict-aliasing`) intact across the 3DS build, layered with `-O3 -flto=auto` (at both compile and link time) so GCC can inline across `rd_core`'s ~140 translation units. |

---

## 7. Status & Roadmap

See [roadmap.md](roadmap.md) for the current upstream commit, phase status, and exit criteria.
