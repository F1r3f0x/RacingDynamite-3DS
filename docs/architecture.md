# Racing Dynamite 3DS — Architecture & Roadmap

This document defines how **Racing Dynamite 3DS** mirrors the Linux port (`upstream/port/apps/racing_dynamite` + `upstream/port/backends/sdl3`) while keeping `upstream/port/core` completely untouched.

---

## 1. Design Principles

1. **Zero forks in `upstream/`**: `upstream/` is a clean Git submodule tracking `https://github.com/F1r3f0x/RacingDynamite.git` (`master`). All 3DS code lives outside `upstream/`. Any needed core portability fixes are upstreamed first and pulled via `./dev update-upstream`.
2. **Exact core reuse**: Drive `rd::Engine` directly through its inverted, frame-stepped lifecycle (`init()`, `tick()`, `mix_audio()`, `shutdown()`) and six pure HAL interfaces (`EngineContext::services`).
3. **Dual-generation hardware support**: Support both **Old 3DS / 2DS** (268 MHz ARM11, ~64 MB app RAM) and **New 3DS / New 2DS XL** (804 MHz + L2 cache via `osSetSpeedupEnable(true)`, ~124 MB app RAM).
4. **Rendering** — Use PICA200 for menus and races. Keep the original software renderer available for 2D screens and resource failures.
5. **Cross-platform save compatibility**: Read and write standard `IGN_WIN.BTZ` and `GHOSTS/*.GST` files via `rd::formats` so profiles remain 1:1 compatible with Linux and Windows.

---

## 2. Repository Layout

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
├── tests/                          # Host CTest adapters, fixtures and tooling checks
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
    │   ├── ctr_cd_audio_stream.hpp # WAV checks and native PCM cursor
    │   ├── ctr_gpu_queue.hpp       # Shared GPU deadlines and texture transfers
    │   ├── ctr_gpu_wait.hpp        # Bottom passes, tear guard reasons and timing summaries
    │   ├── ctr_log.hpp/.cpp        # Thread-safe, crash-safe SDMC/TCP logger + memory stats + terminate hook
    │   ├── ctr_menu_pica.hpp/.cpp  # PICA200 hardware 5-pass menu renderer (backdrop, panels, 3D cars, wipe)
    │   ├── ctr_net_mux.hpp/.cpp    # Unified INetworkTransport multiplexer (Local Wireless UDS + Wi-Fi LAN TCP)
    │   ├── ctr_network.hpp/.cpp    # Wi-Fi LAN TCP transport (soc:U background I/O worker, Linux cross-play)
    │   ├── ctr_network_cfg.cpp     # Atomic profile/network.cfg load/save (mode/role/host_ip/port)
    │   ├── ctr_network_proto.hpp   # Header-only TCP framing, IPv4/port parsing, config & perf types
    │   ├── ctr_profile.hpp/.cpp    # IGN_WIN.BTZ + GHOSTS/*.GST recoverable save/load
    │   ├── ctr_race_pica.hpp/.cpp  # PICA200 hardware 3D race renderer (Z-buffer + LUT blend)
    │   ├── ctr_save.hpp/.cpp       # Staged replacement and backup recovery
    │   ├── ctr_skid_ring.hpp       # Stereo visibility and ordered indices for tire marks
    │   ├── ctr_soc.hpp/.cpp        # Refcounted process-global soc:U socket service & local IPv4/Wi-Fi helpers
    │   ├── ctr_swkbd.hpp/.cpp      # Native 3DS swkbd applets (driver name, IPv4, TCP port)
    │   ├── ctr_texture_page.hpp    # Bounds-checked Morton texture conversion
    │   ├── ctr_uds.hpp/.cpp        # Ad-Hoc Local Wireless transport (nwm::UDS background worker & scanner)
    │   ├── ctr_uds_proto.hpp       # Header-only UDS selective-reliability, coalescing & beacon protocol
    │   ├── ctr_vfs.hpp/.cpp        # IFileSystem (SDMC FAT32, '\' -> '/', texture cache)
    │   └── ctr_video_c3d.hpp/.cpp  # Dual-screen citro3d/citro2d presenter (RGB565, HUD overlay, bottom UI)
    └── app/                        # 3DS entry point (mirrors upstream/port/apps/racing_dynamite)
        ├── autotest.hpp/.cpp       # Automated Azahar/3DS smoke & regression harness
        ├── cheats.hpp              # Menu unlocks and vehicle display effects
        ├── menu_locks.hpp          # Disabled 3DS menu rows (Splitscreen, Player 2, software GFX)
        ├── race_best_lap.hpp       # Player one's fastest completed lap in the current race
        ├── race_pacing.hpp         # VBlank deltas and refill / redraw limits
        ├── results_board.hpp       # Reuse indexed standings and replay row reveals
        └── main.cpp                # Startup checks, heap EngineContext, main loop, aptMainLoop()
```

---

## 3. Core HAL Mapping

| Core HAL Interface | Linux Port (`sdl3` + `headless`) | Nintendo 3DS Port (`libctru` + `citro3d`) |
| :--- | :--- | :--- |
| **`hal::IClock`** | `SDL_GetPerformanceCounter()` + `RdGameClock` | `CtrClock` measures elapsed time. The engine reads `EnhancedClock` with fixed 28 ms race steps. |
| **`hal::IVideoOutput`** | `SDL_Renderer` uploading `320×200` / `640×480` indexed + `Palette256` | **`citro3d` (PICA200)** on top screen (`400×240`): convert 8-bit indexed frame + `Palette256` into a double-buffered linear `RGBA5551`/`RGB565` texture (`512×256` / `1024×512`), transfer via `C3D_SyncDisplayTransfer` / `GX_DisplayTransfer`, draw one aspect-preserving quad. |
| **`hal::IInputSource`** | SDL gamepad, keyboard and UI hints | Sample HID once per display frame. Engine ticks share the snapshot. Held A/B must be released across confirmation transitions. |
| **`hal::IAudioOutput`** | `SDL_AudioStream` pulled in `fill_audio(engine)` | Software-mixed stereo PCM on ndsp channel 0 at 22,050 Hz on Old 3DS and 44,100 Hz on New 3DS. Silent fallback without DSP firmware. |
| **`hal::ICdAudio`** | `TocCdAudio` using libsndfile | A Core 1 worker streams OGG or PCM WAV to channel 1 through 12 buffers of 4,096 frames at the native rate. Validate file offsets and advance by decoded samples. Unregister callbacks and join the worker before ndsp shutdown, including on startup failure. |
| **`hal::IFileSystem`** | `PosixCaseInsensitiveVfs` | **`CtrVfs`**: SDMC FAT32 (case-insensitive), normalizes `\` -> `/`, reads from `sdmc:/3ds/RacingDynamite/data/`, writes user data to `sdmc:/3ds/RacingDynamite/profile/`. Small directory cache reduces repeated SD `stat()` calls. |
| **`hal::INetworkTransport`** | `TcpTransport` | **`CtrNetworkTransport`** multiplexing **Ad-Hoc Local Wireless** (`CtrUdsTransport` over `nwm::UDS`, selective reliability + coalesced datagrams + beacon room browser, router-free 3DS ↔ 3DS) and **Wi-Fi LAN TCP** (`CtrTcpTransport` over `soc:U`, Linux `{'R','D',1}` framing on port `31990` for 3DS ↔ 3DS / 3DS ↔ PC cross-play). Both use a Core 0 `main_prio + 1` background I/O worker + `kick_io()` coalescing + `[NET_STAT]` telemetry. |

---

## 4. Dual-Screen & Rendering Design

- **Top Screen (`400×240`, Stereoscopic 3D)**: Game output from `rd::Engine`. Default fresh 3DS profiles to `resolution_mode = 0` (`320×200`) to match the screen and keep software rasterization fast (`640×480` remains supported via `citro3d` downscaling). Both LCD screens use native `GSP_RGB565_OES` with `GPU_RB_RGB565` + `GPU_RB_DEPTH16` render targets, plus a `192 KiB` right-eye `RGB565` target sharing `top_target`'s `DEPTH16` buffer for hardware Stereoscopic 3D driven by `osGet3DSliderState()` via an exact off-axis stereo shift in `race3d.v.pica` (zero second-eye CPU scene prep).
- **Bottom Screen (`320×240`)**:
  - **Phase 3 (Active)**: GPU-rendered `citro2d` touch companion panel (`CtrBottomUi`) sharing the same `C3D_FrameBegin`/`C3D_FrameEnd(0)` pass as the top screen, organized as a **4-icon left sidebar (`52×240`)** + right content pane (`268×240`):
    1. **CHEATS / HUD** shares the first slot. In menus, each of seven touch rows toggles a session flag in `MenuState::codes`. In a single-player race, **HUD** moves the native gauges to the bottom via `CtrRaceRendererPica::draw_bottom_hud()`. The turn indicator (`r.sign_tile`), lights, finish panel, notifications, wipe and corners stay on top.
    2. **CAR** is greyed out and ignores taps in the menus. During races it shows speed, RPM, gear, current/best/total lap times and turbo with the HUD on top. The race layout defaults to CAR and remembers the player's choice of HUD or CAR between races.
    3. **Debug Settings**: Expanded diagnostics (git commit, build date/time, 3D/Interp status, FPS, split frame timings, PICA200/VRAM/audio/heap/LinRAM stats) with compact **Aspect** (`Hor+`/`4:3`), **Filter** (`Linear`/`Near`), and **Controls** (interactive 2×3 Controls Remapper) buttons.
    4. **INFO** opens at boot with the embedded `64×64` port icon, project and author links, and credits to Unique Development Studios and Virgin Interactive.
  - [Cheat handling](../src/md/app/runtime.md#menu-cheats) keeps the original code order and earned progression. The core handles tall cars, both camera effects and menu unlocks. The 3DS adapter hides car bodies for SKUNK and scales opponent meshes for STRINGS before the renderer uses them.
  - Also integrates the native `swkbd` applet for driver name, host IPv4, and TCP port entry, a full-width modal bottom-screen **Network Game** Host/Join setup dialog (plus a live `HOST`/`JOIN` IP:port top banner during network menus and lobbies), and embeds `assets/icon48.png` as the Homebrew Launcher `.smdh` icon and `assets/logo_banner.png` (`tex3ds`) for the idle HUD panel. `consoleInit(GFX_BOTTOM, ...)` is used outside graphics initialization for startup and exit errors.
- **PICA200 Hardware 3D Race Renderer + 60 FPS Interpolation (Phase 3C — Active)**: Reuses unmodified `rd::enhanced::{EnhancedClock, InterpolationState, TrackSeamStitcher, fit_lut_blend_table}` from `upstream/port/enhanced/src/` alongside `CtrRaceRendererPica` (`src/backend/ctr_race_pica.*` + `src/shaders/race3d.v.pica`). Sets `ctx->services.skip_software_race_render = true` (upstream `48a09f29` + `6a236ec0`) to skip software background/3D/HUD/wipe/corner/divider pixel work during races, Pause, and Results screens while keeping all HUD/RNG state updates bit-exact, coalesces immovable track chunks (unrotated and static rotated props, including seam stitches and static translucent `op == 19,20,23` geometry) into `2500×2500` spatial `WorldCell`s sharing one `world_mvp` uniform and bitmask-cached `frame_world_ibo[2]`, guards mutable core meshes (`skids`, `scenery_particles`, `weather.objects`) from baking, transforms instanced cars/props (including baked `op == 19,20,23` translucents) on the GPU via `mvp[4]` and the shared stereo and depth-bias uniform `clipOffset`, routes `op == 13` rain streaks and 1-vertex `op == 1,2,7` scenery particles through dedicated float fast paths, uploads race/translucent/HUD textures to VRAM (512 KiB reserve, linear FCRAM fallback), renders the authentic `.PAN`-blended race HUD, 60 FPS feathered elliptical wipe, and rounded corners natively on PICA200 (zero software HUD swizzle), composites Pause and Results `.PAN` overlays onto both Left & Right eyes over the 60 FPS Hor+ 3D scene, throttles bottom-screen redraws to dirty frames, and adapts `InterpolationState` snapshots by FPS on Old 3DS. If a menu or race cannot allocate resources or prepare a frame, request a software redraw on the next tick.
- **Skid marks** use eight vertices per slot. The renderer tests groups of eight marks against both eyes and keeps the entire list for split-screen. It updates the visible index list in slot order only after the previous frame drains. The existing static buffer allocation covers all 700 marks.
- **Frame pacing** — Use up to three VBlanks of elapsed time on both models. This allows at most two 28 ms physics steps. Refill up to three missing blocks toward four queued SFX blocks on every PICA race frame. Update telemetry within 250 ms and Debug within one second under load. Present pending changes independently of step count.
- **Debug redraws** — Collect diagnostics once per second during active races. Reuse the bottom RGB565 target to repaint only changed text, then transfer the same target to the second LCD buffer. Touch, state changes, warnings and resume force full repaints. The detailed log works with any tab selected.
- **GPU ownership** — Keep the private citro3d context layout in `ctr_video_c3d.cpp`. Bound GX completion and VBlank waits to three seconds. A timeout prevents submission and teardown from reusing in-flight GPU memory. Apply live texture filtering only during the synchronized commit. Pure PICA frames flush every dirty linear buffer explicitly and pass `GX_CMDLIST_FLUSH` to `C3D_FrameSplit`/`C3D_FrameEnd` so post-`VBlank0` submission skips citro3d's full linear-heap cache flush; frames drawing with `citro2d` keep `C3D_FrameSplit(0)`/`C3D_FrameEnd(0)`. Shared texture conversion pads an incomplete row with palette index zero.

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
| **Small default main stack (~32 KB)** | Export `u32 __stacksize__ = 512 * 1024;` and `u32 __ctru_linear_heap_size = 12 * 1024 * 1024;` (giving Old 3DS ~48 MiB application heap instead of the 24 MiB default) and heap-allocate `std::make_unique<rd::EngineContext>()`. |
| **Old 3DS (268 MHz / 64 MB) vs New 3DS (804 MHz / 124 MB)** | Call `osSetSpeedupEnable(true)` at startup (no-op on Old 3DS). Default to `320×200` and profile memory usage against the Old 3DS budget. |
| **No `unsigned __int128` / slow software x87 on ARM32** | 3DS builds default to native ARM11 VFPv2 hardware `double` (`-DRD_SOFT_EXT80=OFF` + `RD_USE_SOFT_EXT80=0`) for playable performance on Old 3DS and New 3DS. `-DRD_SOFT_EXT80=ON` remains supported (via the upstream 64-bit-limb `u128` fallback in `ext80.cpp`, verified via `rd_ext80_tests` with `-DRD_FORCE_PORTABLE_U128=1`) if x87-exact determinism is desired. |
| **FAT file replacement** | Close and check the temporary file before moving the old file to a sibling backup. Promote the temporary file, rolling back or recovering the backup on the next read if necessary. Show player-facing save errors. |
| **Missing `dspfirm.cdc` or `data/`** | Print clear diagnostics on the bottom console and exit cleanly (for missing `data/`) or continue silently (for missing `dspfirm.cdc`). |
| **Compiler flags** | Keep `rd_core`'s semantic flags (`-fsigned-char -fwrapv -ffp-contract=off -fno-fast-math -fno-strict-aliasing`) intact across the 3DS build, layered with `-O3 -flto=auto` (at both compile and link time) so GCC can inline across `rd_core`'s ~140 translation units. |

---

## 7. Verification

Host CTest includes the engine and 3DS adapter tests. Azahar runs default to deterministic race stepping. Use `./dev test-3ds --realtime` to exercise VBlank pacing, interpolation, SFX queue depth and bottom redraws. Stereo mode requires distinct left and right captures. See [test intent](../src/md/app/autotest.md) for the isolated SD layout, asset staging and recovery rules.

### Results board

The 3DS adapter checks the current standings after the last camera update. On a change, the engine renders the complete board into its own indexed layer. During animation the adapter runs the original row blit against that layer. When the rows stop changing, the existing overlay remains ready for both eyes without another clear, CPU draw, hash or upload. Camera changes and physics continue independently. See the [rendering hook and invalidation rules](../src/md/app/runtime.md#results-board).

The first synchronized race commit prepares the shared 512 KiB Pause and Results texture after the track has loaded. If linear memory is tight or allocation fails, the presenter retries on first use. The overlay borrows the native HUD's fitted colors when the track's panel lookup and live palette match. A weather change can require a separate fit. Each eye sees the same overlay through the existing frame-end cache flush.

Run `./dev test-3ds --track 2 --results --race-ticks 260` for a scripted finish. Add `--realtime --debug-tab` to exercise the normal scheduler alongside bottom-screen updates. The test stages two finishers and runs the finish camera without opening Pause first. Omit `--results` to test Pause separately.

### Reading GPU waits

`./dev send <3DS_IP> --log` streams `STAT` and a companion `WAIT` line every two seconds during PICA races. The SD log skips both during normal play. `STAT` reports intervals between submissions in `ft`, the latest short FPS sample and recent frame costs. `WAIT` uses consecutive race submissions only. The state, tab and lap identify the longest interval, so counts can span a tab or state change.

| Fields | Meaning |
| --- | --- |
| `n`, `past`, `busy`, `late` | Sample count, arrivals past VBlank, guards for a busy queue, and guards for an idle queue after a late arrival with a prior draw over 14.5 ms. `busy` takes precedence. Their two guard counts sum to `STAT`'s `tg` in uninterrupted race windows. |
| `vb_us`, `gx_us`, `guard_us`, `max_gd` | Total microseconds in the normal VBlank wait and probe, draining a busy queue and waiting for an extra VBlank. Maximum GPU draw time is in milliseconds. Ordinary VBlank time includes spare frame budget. |
| `full`, `patch`, `copy`, `dbg19`, `dbg25`, `after_dbg` | Full Debug repaints, changed-row passes and transfer-only frames. The next two fields count intervals over 19 and 25 ms ending with any of those passes. The last counts guards immediately following one. |
| `peak`, `reason`, `peak_past`, `peak_*_us`, `submit_us`, `dbg`, `sim`, `build` | Longest interval in ms, guard reason, late arrival flag, individual waits and time from frame begin through commit and submission. The Debug pass, simulation and scene preparation (ms) belong to the current frame. |
| `prev_gd`, `prev_dbg`, `stereo`, `t`, `b`, `c`, `db`, `lb` | Previous frame at that peak, whose GPU work was being checked. Draw time (ms), Debug pass, stereo flag, scene triangles, batches, candidate objects, dynamic blend and line blend triangles. |

During a standings display, `BOARD` counts simulation ticks that rebuilt the layer (`rebuild`), animated the existing layer (`reveal`) or retained the settled overlay (`reuse`). Each corresponding `_us` field is the mean CPU time from the last viewport callback through tick completion for that category. It includes any remaining HUD work and excludes GPU upload and waits. Interpolation-only frames have no simulation tick, so these counts can differ from `WAIT n`.

`[ENTRY] Results` records the first submission that opens Results, even when another frame sets the `WAIT` peak. The next heartbeat reports its submission interval (`frame_ms`), simulation, post-viewport HUD work, scene preparation and individual waits. `overlay_us` is part of `submit_us` and includes any first-use setup. On a normal Snake Island finish, look for `upload=1 alloc=0 fit=0`. This means the presenter converted the overlay using existing texture storage and colors.

## 8. Status & Roadmap

See [roadmap.md](roadmap.md) for the current upstream commit, phase status, and exit criteria.
