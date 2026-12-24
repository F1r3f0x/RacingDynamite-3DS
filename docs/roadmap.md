# Racing Dynamite 3DS — Roadmap & Status

Current status and phased delivery plan for the Nintendo 3DS port. For system design and HAL details, see [architecture.md](architecture.md).

## Current State

- **Upstream submodule (`upstream/`)**: Tracks `https://github.com/F1r3f0x/RacingDynamite.git` (`master` @ `7245fb85`). Contains the unmodified Windows C89 oracle (`upstream/decomp/`), OS-free C++20 `rd_core` (with ARM32/newlib portability fixes and a portable 64-bit-limb `u128` fallback for `SoftExt80`), and test suite (`upstream/tests/`, `upstream/port/tests/`).
- **Phase 0**: Complete (`librd_core.a` cross-compiles cleanly for 3DS; `18/18` asset-free host CTest suites pass).
- **Next**: Phase 1 — implement the 3DS HAL backend and bootable `.3dsx` entry point under `src/`.

## Phases

### Phase 0 — Core Cross-Compile *(Complete)*
- `upstream/` submodule linked to `F1r3f0x/RacingDynamite` (`7245fb85`).
- ARM32/newlib portability fixes, portable 64-bit-limb `u128` fallback in `SoftExt80`, and `RD_BUILD_CORE_ONLY` upstreamed cleanly.
- `build/3ds/upstream/port/librd_core.a` builds (`ELF32` `ARM` `v6K`, `VFPv2` hard-float, `devkitARM` 16.1.0, `RD_SOFT_EXT80=ON`) via `./dev build-core`.
- Host tests pass **18/18** asset-free CTest suites with `-DRD_SOFT_EXT80=ON -DRD_FORCE_PORTABLE_U128=1` via `./dev test-host`.

### Phase 1 — Bootable `.3dsx` & Core Bring-Up *(Next)*
- Add 3DS executable + `ctr_create_3dsx` target to root `CMakeLists.txt` and `./dev build` / `./dev send <3DS_IP>`.
- Implement `CtrVfs`, `CtrClock`, `CtrInput`, `CtrVideoC3d` (top-screen `citro3d` quad), bottom-screen debug console, silent audio, and `NullNetworkTransport`.
- **Exit criteria**: Boots on Azahar/Citra and real 3DS, detects `sdmc:/3ds/RacingDynamite/data/`, plays intros, navigates 3D menus, and enters a race on screen.

### Phase 2 — Playable Original Edition
- Add `ndsp` SFX output (`CtrAudio`) and `libvorbisidec`/WAV music streaming (`CtrCdAudio`).
- Add `CtrProfile` (`IGN_WIN.BTZ` + `GHOSTS/*.GST`) and complete `GamepadUiHints` + aspect/filter toggles.
- **Exit criteria**: Full playable Single Race, Championship, Time Trial, persistent saves/ghosts, SFX, and music.

### Phase 3 — Profiling, Touch UI & Optional PICA200 Acceleration
- Profile frame times (physics vs `SoftExt80` vs `lisa3d` raster vs audio) on both Old 3DS and New 3DS.
- Replace/augment bottom-screen console with a `citro2d` touch panel and native `swkbd` name entry.
- Evaluate PICA200 hardware 3D race rendering (via `on_viewport`) and/or Core 1 audio offloading if needed for target frame rates.
