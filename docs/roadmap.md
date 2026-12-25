# Racing Dynamite 3DS — Roadmap & Status

Current status and phased delivery plan for the Nintendo 3DS port. For system design and HAL details, see [architecture.md](architecture.md).

## Current State

- **Upstream submodule (`upstream/`)**: Tracks `https://github.com/F1r3f0x/RacingDynamite.git` (`master` @ `2cd90e7a`). Contains the unmodified Windows C89 oracle (`upstream/decomp/`), OS-free C++20 `rd_core` (with ARM32/newlib portability fixes, portable 64-bit-limb `u128` fallback for `SoftExt80`, and bit-exact ground/wheel/spatial-scan optimizations), and test suite (`upstream/tests/`, `upstream/port/tests/`).
- **Phase 0**: Complete (`librd_core.a` cross-compiles cleanly for 3DS; `18/18` asset-free host CTest suites pass).
- **Phase 1**: Verified (`build/3ds/RacingDynamite.3dsx` passes `./dev test-3ds` end-to-end across Language Select, Intro, 3D Menu, Single Race Canada, and Pause; verified on real Old 3DS hardware at 10–20 FPS). With native ARM11 VFPv2 hardware `double` (`-DRD_SOFT_EXT80=OFF`, `RD_USE_SOFT_EXT80=0`), `-O3 -flto=auto`, and upstream bit-exact `Sim` optimizations (`2cd90e7a`), emulated New 3DS race tick time dropped from `684.1 ms` (~1.5 FPS) to **`32.99 ms` (~30.3 FPS, max `35.16 ms`)**: `Sim=2.70 ms`, `Rnd=17.97 ms`, `GPU=12.32 ms`, `29865 KiB` min LinRAM free.
- **Phase 2**: Complete & pushed (`ea029bf`) — verified in Azahar (New 3DS and Old 3DS) with hardware-mixed dual-channel `ndsp` audio (`CtrAudio` Channel `0` SFX + `CtrCdAudio` Channel `1` Core 1 Tremor/WAV music streamer via `APT_SetAppCpuTimeLimit(30)`), `CtrProfile` (`IGN_WIN.BTZ` + `GHOSTS/*.GST`), and `texture_cache` VFS. Offloading music to Core 1 + Channel `1` cut Old 3DS Core 0 audio time by **10.7×** (`7.66 ms` → **`0.71 ms`**).
- **Phase 3 (Complete & Verified in Azahar Old 3DS; ready for real hardware playtest)**:
  - **3A (GPU Upload Optimization & Split Profiling)**: Optimized `CtrVideoC3d` (palette caching, 32-bit packed 4-pixel RGB565 conversion, full power-of-2 height `C3D_SyncDisplayTransfer` matching Phase 1's hardware-verified path) and split `GPU` (`Conv` vs `Sync`) and `Rnd` (`Lisa` vs `HUD`).
  - **3B (`citro2d` Touch Companion UI & Native `swkbd`)**: Replaced the monochrome bottom console with `CtrBottomUi` (live race dashboard + turbo bar, Telemetry/Controls toggle, 6 touch buttons: **Render** `PICA 3D`/`Software`, **Aspect** `Full`/`4:3`, **Music** `On`/`Muted`, **View**, **Pause/Back**, two-tap **Exit**) plus native `swkbd` applet for driver name entry.
  - **3C (PICA200 Hardware 3D Race Renderer + 60 FPS `EnhancedClock`/`InterpolationState` + Diagnostics)**: Implemented `CtrRaceRendererPica` (`src/backend/ctr_race_pica.*`, `src/shaders/race3d.v.pica`) reusing unmodified `upstream/port/enhanced/src/{enhanced_clock,interpolation,lut_blend}.cpp` with hardware Z-buffer, per-page `256×256` `RGBA5551`/`RGBA4` caching, LUT alpha-blending for shadows/tiremarks/particles, Hor+ widescreen (`400×240`) / 4:3 (`320×240`), transparent `RGBA5551` HUD compositing, and fixed `28 ms` sim + 60 Hz frame interpolation. Hardened for real Old 3DS hardware (`wait_gpu_idle()` before freeing GPU buffers, single HUD overlay upload per frame, `__ctru_linear_heap_size = 16 MiB` expanding Old 3DS app heap to `~44 MiB`, `128 KiB` Core 1 OGG stack, defensive `C2D_Prepare` + blend/alpha-test reset) and added crash-safe `CtrLog` diagnostics (`sdmc:/3ds/RacingDynamite/debug.log` + live `3dslink -s` Wi-Fi streaming via `./dev send <3DS_IP> --log`). On emulated **Old 3DS**, `Lisa` dropped from **`16.22 ms` → `0.011 ms`** and race frame time dropped from **`33.64 ms` → `20.12 ms`** (`PICA build=5.91 ms`, `1910` tris in `29.4` batches, `Sim=2.36 ms`, `HUD=2.12 ms`, `GPU=9.43 ms`, `Aud=0.53 ms`, `7441 KiB` min LinRAM free of `16 MiB` linear heap; interpolated frames skip `Sim+HUD+Conv`).

## Phases

### Phase 0 — Core Cross-Compile *(Complete)*
- `upstream/` submodule linked to `F1r3f0x/RacingDynamite` (`7245fb85`).
- ARM32/newlib portability fixes, portable 64-bit-limb `u128` fallback in `SoftExt80`, and `RD_BUILD_CORE_ONLY` upstreamed cleanly.
- `build/3ds/upstream/port/librd_core.a` builds (`ELF32` `ARM` `v6K`, `VFPv2` hard-float, `devkitARM` 16.1.0, `RD_SOFT_EXT80=ON`) via `./dev build-core`.
- Host tests pass **18/18** asset-free CTest suites with `-DRD_SOFT_EXT80=ON -DRD_FORCE_PORTABLE_U128=1` via `./dev test-host`.

### Phase 1 — Bootable `.3dsx` & Core Bring-Up *(Verified)*
- Added `RacingDynamite` executable + `ctr_generate_smdh` + `ctr_create_3dsx` targets to root `CMakeLists.txt` and `./dev build` / `./dev emu` / `./dev send <3DS_IP>` / `./dev test-3ds`.
- Implemented `CtrVfs`, `CtrClock` (with 50 ms frame delta clamp), `CtrInput` (with `CtrUiHints`), `CtrVideoC3d` (top-screen `citro2d`/`citro3d` `GPU_RGB565` quad), bottom-screen debug console with `Sim / Rnd / GPU` telemetry, silent audio, `NullNetworkTransport`, and `CtrAutoTest`.
- **Verification**: `./dev test-3ds` passes end-to-end (Boot → Lang → Intro → 3D Menu → Single Race Canada → Pause) with verified PNG captures in `build/test-3ds/`. Azahar New 3DS race telemetry (`320×200`, progression across optimizations):
  - `SoftExt80` (`-O2`): `Sim=484.74 ms`, `Rnd=189.35 ms`, `GPU=10.01 ms`, `Race avg=684.10 ms` (~1.5 FPS)
  - `VFPv2 double` (`-O2`): `Sim=4.31 ms`, `Rnd=21.28 ms`, `GPU=9.24 ms`, `Race avg=34.83 ms` (~28.7 FPS)
  - `VFPv2 double` + `-O3 -flto=auto`: `Sim=3.18 ms`, `Rnd=17.94 ms`, `GPU=12.04 ms`, `Race avg=33.17 ms` (~30.1 FPS)
  - `+ upstream 2cd90e7a` (bit-exact `ground.cpp` & `lisa_camera.cpp`): **`Sim=2.70 ms`**, **`Rnd=17.97 ms`**, **`GPU=12.32 ms`**, **`Race avg=32.99 ms`** (~30.3 FPS, max `35.16 ms`), `Min LinRAM=29865 KiB free`.

### Phase 2 — Playable Original Edition *(Verified in Azahar Old 3DS & New 3DS; ready for hardware playtest)*
- Implemented `CtrAudio` (`src/backend/ctr_audio.*`): `ndsp` Channel `0` stereo S16 SFX ring (`4 × 2048` @ `44100 Hz` New 3DS; `6 × 1024` @ `22050 Hz` Old 3DS, ~278.6 ms headroom) with graceful silent fallback when `sdmc:/3ds/dspfirm.cdc` is missing.
- Implemented `CtrCdAudio` (`src/backend/ctr_cd_audio.*`): integer-only `libvorbisidec` (Tremor via `PkgConfig::VORBISIDEC`) OGG + 16-bit PCM WAV streaming on dedicated `ndsp` Channel `1` driven by a Core 1 background thread (`APT_SetAppCpuTimeLimit(30)` + `ndspSetCallback`, `4 × 4096`-frame ~371.5 ms ring, native `44100 Hz` hardware resampling & mixing, cached TOC probing, and software fallback).
- Implemented `CtrProfile` (`src/backend/ctr_profile.*`): portable atomic `IGN_WIN.BTZ` + `GHOSTS/*.GST` persistence (1:1 binary compatible with Linux/Windows), fresh-profile defaults (`320×200` + Joystick Mode 1), and `texture_cache` VFS for track shading tables.
- **Verification**: `./dev build` compiles with zero warnings in `src/`; `./dev test-host` passes `18/18`; `./dev test-3ds` passes with live `ndsp` audio and Tremor OGG streaming:
  - **Old 3DS (Azahar) before sound optimization**: `Aud=7.663 ms` avg (`max=19.739 ms`) on Core 0 (`22050 Hz` CPU-mixed).
  - **Old 3DS (Azahar) after dual-channel `ndsp` + Core 1 thread**: **`Aud=0.713 ms`** avg (`max=2.026 ms`, **10.7× faster**), `Audio: available=True` (`22050 Hz`, `342016` frames), `Music: tracks=7` (`638976` native `44100 Hz` frames, `nonzero=True`), `Profile: saved=True`, `Race avg=33.03 ms`, `Min LinRAM=29777 KiB free`.
  - Also verified New 3DS mode (`44100 Hz`) and graceful silent fallback when `sdmc:/3ds/dspfirm.cdc` is absent.

### Phase 3 — Profiling, Touch UI & PICA200 Hardware 3D Acceleration *(Verified in Azahar Old 3DS; ready for hardware playtest)*
- **3A — GPU Upload Optimization & Split Profiling *(Verified)***:
  - Cached `Palette256` -> `RGB565` lookup table, added 4-pixel 32-bit packed conversion loop, and kept full power-of-2 height `C3D_SyncDisplayTransfer` (matching Phase 1's hardware-verified path) for real-hardware stability.
  - Split `GPU` (`Conv` vs `Sync`) and hooked `Engine::on_viewport` to split `Rnd` (`Lisa` vs `HUD`) and count draw commands.
  - **Software baseline on Azahar Old 3DS (`320×200`)**: `Sim=3.03 ms`, `Rnd=18.06 ms` (`Lisa=16.22 ms` + `HUD=1.84 ms`, `400.5` cmds), `GPU=12.55 ms` (`Conv=1.47 ms` + `Sync=11.09 ms` VSync wait), `Aud=0.72 ms`, `Race avg=33.64 ms`, `Min LinRAM=29777 KiB free`.
- **3B — `citro2d` Touch Companion UI & Native `swkbd` *(Verified)***:
  - Replaced bottom-screen text console with `CtrBottomUi` (`src/backend/ctr_bottom_ui.*`) rendered inside `CtrVideoC3d`'s `C3D_FrameBegin`/`C3D_FrameEnd(0)` bracket: live race dashboard (Position, Lap, Gear, Speed, Turbo bar), Telemetry/Controls view toggle, and 6 touch buttons (**Render**, **Aspect**, **Music**, **View**, **Pause/Back**, two-tap **Exit**).
  - Added native 3DS `swkbd` (`src/backend/ctr_swkbd.*`) triggered on player-name editing in Options without modifying `upstream/`.
- **3C — PICA200 Hardware 3D Race Renderer + 60 FPS Interpolation *(Verified)***:
  - Added `CtrRaceRendererPica` (`src/backend/ctr_race_pica.*`) + `src/shaders/race3d.v.pica` (`picasso` -> `rd_pica_race3d_vsh_shbin.h`) reusing unmodified `upstream/port/enhanced/src/{enhanced_clock,interpolation,lut_blend}.cpp` (`28 ms` fixed-step sim + 60 Hz camera/object interpolation).
  - Skips software `lisa3d` rasterization during races (`render_pass_options[1,2,6,7] = 0`), renders opaque & cutout geometry with hardware Z-buffer (`GPU_GREATER`) and per-page `256×256` `RGBA5551` batching, renders shadows/tiremarks/smoke/billboards with `RGBA4` LUT hardware blending (`GPU_ONE, GPU_SRC_ALPHA`), supports Hor+ widescreen (`400×240`) & 4:3 (`320×240`), and composites `rd_core`'s authentic 2D HUD via a transparent-keyed `GPU_RGBA5551` overlay.
  - Added real-hardware stability hardening (`wait_gpu_idle()` before freeing GPU buffers, single HUD overlay upload per frame, `__ctru_linear_heap_size = 16 MiB` giving Old 3DS `~44 MiB` app heap, `128 KiB` Core 1 OGG stack, defensive `C2D_Prepare` + blend/alpha-test reset) and crash-safe `CtrLog` diagnostics (`sdmc:/3ds/RacingDynamite/debug.log` + live `3dslink -s` Wi-Fi streaming via `./dev send <3DS_IP> --log`).
  - **Verification**: `./dev build` (zero warnings), `./dev test-3ds` (PASS on Azahar Old 3DS with real `400×240` PICA200 framebuffer capture `04_race.png` visually verified, live `ndsp` + Core 1 music + `IGN_WIN.BTZ` round-trip), `./dev test-host` (`18/18` PASS), `upstream/` clean:
    - **Azahar Old 3DS (`PICA200 3D`, Morton-swizzled + culled)**: `Sim=2.36 ms`, `Rnd=2.13 ms` (**`Lisa=0.011 ms`** + `HUD=2.12 ms`), `PICA200 3D: build=5.91 ms` (`1910` tris, **`29.4` batches**), `GPU=9.43 ms`, `Aud=0.53 ms`, **`Race avg=20.12 ms`**, `Min LinRAM=7441 KiB free` (of `16 MiB` linear heap). Zero `GX_DisplayTransfer` calls during races (fixes real-hardware mid-race hang), `visibility_region` + XZ distance culling, direct mesh pointer reads, and catch-up step cap (`max_steps = 1` Old 3DS / `2` New 3DS).
