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
├── upstream/                       # Unmodified F1r3f0x/RacingDynamite submodule
├── CMakeLists.txt                  # add_subdirectory(upstream/port) + 3DS targets (.elf/.smdh/.3dsx)
├── dev                             # Podman devkitARM build, host test, send, update-upstream
├── docs/
│   └── architecture.md             # This document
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
| **`hal::IAudioOutput`** | `SDL_AudioStream` pulled in `fill_audio(engine)` | **`ndsp` Channel `0` (SFX)**: `linearAlloc` `ndspWaveBuf` stereo S16 ring (`4 × 2048` @ `44100 Hz` on New 3DS; `6 × 1024` @ `22050 Hz` on Old 3DS), `DSP_FlushDataCache` before `ndspChnWaveBufAdd`. Falls back silently (`audio_device_failed = true`) when `sdmc:/3ds/dspfirm.cdc` is missing. |
| **`hal::ICdAudio`** | `TocCdAudio` (`libsndfile` + `nlohmann_json`) | **`CtrCdAudio` (`ndsp` Channel `1` + Core 1 thread)**: streams `track02..08.ogg` (integer-only `libvorbisidec`/Tremor) or `.wav` at native `44100 Hz` directly into a `4 × 4096`-frame hardware ring on Core 1 (`APT_SetAppCpuTimeLimit(30)` + `ndspSetCallback`), letting the DSP resample and mix with SFX at zero Core 0 CPU cost. Synthesizes the CD TOC automatically and falls back to software `mix_into()` when `ndsp` is unavailable. |
| **`hal::IFileSystem`** | `PosixCaseInsensitiveVfs` | **`CtrVfs`**: SDMC FAT32 (case-insensitive), normalizes `\` -> `/`, reads from `sdmc:/3ds/RacingDynamite/data/`, writes user data to `sdmc:/3ds/RacingDynamite/profile/`. Small directory cache reduces repeated SD `stat()` calls. |
| **`hal::INetworkTransport`** | `TcpTransport` | **`hal::NullNetworkTransport`** initially (already in `rd_core`). Optional `soc:` TCP backend later for Wi-Fi LAN play compatible with Linux. |

---

## 4. Dual-Screen & Rendering Design

- **Top Screen (`400×240`)**: Game output from `rd::Engine`. Default fresh 3DS profiles to `resolution_mode = 0` (`320×200`) to match the screen and keep software rasterization fast (`640×480` remains supported via `citro3d` downscaling).
- **Bottom Screen (`320×240`)**:
  - **Phase 3 (Active)**: GPU-rendered `citro2d` touch companion panel (`CtrBottomUi`) sharing the same `C3D_FrameBegin`/`C3D_FrameEnd(0)` pass as the top screen — live race dashboard (Position, Lap, Gear, Speed, Turbo bar), split `Sim / Rnd(Lisa) / GPU(Conv+Sync) / Aud` telemetry, Controls view toggle, 6 touch buttons (Aspect, Filter, Music Mute, View, Pause/Back, two-tap Exit), plus native `swkbd` applet for driver name entry. `consoleInit(GFX_BOTTOM, ...)` is used only for fatal startup/missing-data errors.
- **PICA200 Hardware 3D Race Renderer + 60 FPS Interpolation (Phase 3C — Active)**: Reuses unmodified `rd::enhanced::{EnhancedClock, InterpolationState, fit_lut_blend_table}` from `upstream/port/enhanced/src/` alongside `CtrRaceRendererPica` (`src/backend/ctr_race_pica.*` + `src/shaders/race3d.v.pica`). Skips `rd_core`'s software `lisa3d` passes during races (`render_pass_options[1,2,6,7] = 0`), renders tracks/cars/scenery/shadows/billboards on PICA200 with hardware Z-buffer + per-page batching + true Hor+ widescreen (`400×240`) or 4:3 (`320×240`), and composites `rd_core`'s authentic 2D HUD via a transparent-keyed `GPU_RGBA5551` overlay. Live-toggleable back to Original Software (`lisa3d`) from the bottom touch screen.

---

## 5. Controls & `GamepadUiHints`

Mirror the `GamepadUiHints` state machine from `upstream/port/backends/sdl3/sdl_backend.cpp` so confirmation prompts (`Y`/`N` localized per language: EN=`21`, DE/SE=`36`, ES/IT=`31`, FR=`24`) and Championship results advancement (`Enter`=`28`) work cleanly with zero core changes. Fresh profiles default to **Joystick Mode 1**.

| 3DS Input | Racing | Menus / Pause / Results |
| :--- | :--- | :--- |
| **Circle Pad** | Analog steering (15% deadzone) | Navigate menus |
| **D-Pad** | Digital steering | Navigate menus |
| **`A` / `R`** | Accelerate | Confirm / localized `Yes` (`A`) |
| **`B` / `L`** | Brake / Reverse | Back / `No` (`B`) |
| **`Y`** | Turbo boost & horn | — |
| **`X`** | Rear view | — |
| **`START`** | Pause / Resume | Skip intro / Cancel / Back (`Esc`=`1`) |
| **`SELECT`** | Cycle camera / toggle debug overlay | Cycle results camera (`Tab`=`15`) / debug overlay |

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
