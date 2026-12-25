# Racing Dynamite 3DS — Roadmap & Status

Current status and phased delivery plan for the Nintendo 3DS port. For system design and HAL details, see [architecture.md](architecture.md).

## Current State

- **Upstream submodule (`upstream/`)**: Tracks `https://github.com/F1r3f0x/RacingDynamite.git` (`master` @ `2cd90e7a`). Contains the unmodified Windows C89 oracle (`upstream/decomp/`), OS-free C++20 `rd_core` (with ARM32/newlib portability fixes, portable 64-bit-limb `u128` fallback for `SoftExt80`, and bit-exact ground/wheel/spatial-scan optimizations), and test suite (`upstream/tests/`, `upstream/port/tests/`).
- **Phase 0**: Complete (`librd_core.a` cross-compiles cleanly for 3DS; `18/18` asset-free host CTest suites pass).
- **Phase 1**: Verified (`build/3ds/RacingDynamite.3dsx` passes `./dev test-3ds` end-to-end across Language Select, Intro, 3D Menu, Single Race Canada, and Pause; verified on real Old 3DS hardware at 10–20 FPS). With native ARM11 VFPv2 hardware `double` (`-DRD_SOFT_EXT80=OFF`, `RD_USE_SOFT_EXT80=0`), `-O3 -flto=auto`, and upstream bit-exact `Sim` optimizations (`2cd90e7a`), emulated New 3DS race tick time dropped from `684.1 ms` (~1.5 FPS) to **`32.99 ms` (~30.3 FPS, max `35.16 ms`)**: `Sim=2.70 ms`, `Rnd=17.97 ms`, `GPU=12.32 ms`, `29865 KiB` min LinRAM free.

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

### Phase 2 — Playable Original Edition
- Add `ndsp` SFX output (`CtrAudio`) and `libvorbisidec`/WAV music streaming (`CtrCdAudio`).
- Add `CtrProfile` (`IGN_WIN.BTZ` + `GHOSTS/*.GST`) and complete `GamepadUiHints` + aspect/filter toggles.
- **Exit criteria**: Full playable Single Race, Championship, Time Trial, persistent saves/ghosts, SFX, and music.

### Phase 3 — Profiling, Touch UI & Optional PICA200 Acceleration
- Profile and optimize remaining `Rnd` (`lisa3d` software rasterization, `18.0 ms` on emulated New 3DS) and `GPU` upload/VSync (`12.3 ms`) on real Old 3DS and New 3DS hardware.
- Replace/augment bottom-screen console with a `citro2d` touch panel and native `swkbd` name entry.
- Evaluate PICA200 hardware 3D race rendering (via `on_viewport`) and/or Core 1 audio offloading if needed for target frame rates.
