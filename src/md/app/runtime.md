# Runtime & Profile Saves

Covers `src/app/main.cpp` and `src/backend/ctr_profile.*`.

## Startup & Hardware Setup
- Call `osSetSpeedupEnable(true)` before engine init so New 3DS gets 804 MHz and L2 cache (safe no-op on Old 3DS), and `APT_SetAppCpuTimeLimit(30)` so both Old 3DS and New 3DS unlock up to 30% of Core 1 (system core) for background OGG music decoding. Query `APT_CheckNew3DS` for bottom-screen diagnostics.
- Export `extern "C" { u32 __stacksize__ = 512 * 1024; }` and construct `rd::EngineContext` with `std::make_unique`. Never place `EngineContext` on the stack.
- Keep `<3ds.h>` and `<citro2d.h>` out of `src/backend/*.hpp` headers (use PIMPL or `.cpp`-only includes) so libctru's global `u32`/`u8` typedefs never collide with `rd::u32`/`rd::u8`.
- Check for `sdmc:/3ds/RacingDynamite/data/` before initializing the engine. If missing, print a clear path error on the bottom console and wait for `START` to exit cleanly.

## Main Loop
- Mirror Linux `upstream/port/apps/racing_dynamite/main.cpp`: drive `rd::Engine::tick()` inside `aptMainLoop()`.
- Open `CtrVideoC3d` + `CtrBottomUi` before `engine.init()` so both screens are driven by `citro2d` in a single `C3D_FrameBegin`/`C3D_FrameEnd` pass (reserving `consoleInit(GFX_BOTTOM, ...)` strictly for fatal startup/missing-data errors).
- Hook `engine.on_entry` (`Race_RenderViewportFrame`) and `engine.on_viewport` for read-only timing of `Rnd` (`lisa_ms` vs `hud_ms`) and `draw_cmds` alongside `CtrVideoC3d`'s split `last_conv_ms()` / `last_sync_ms()`.
- Detect rising edges of `ctx->menu.editing_name` (when `!autotest.active()`), pause `CtrClock`, launch native `swkbd` (`show_name_keyboard`), write sanitized text into `ctx->menu.draft_name`, and inject a synthetic `Enter` (`28`) or `Esc` (`1`) tap via `CtrInput::inject_key_tap` so `MenuState` commits and saves `IGN_WIN.BTZ` cleanly with zero `upstream/` changes.
- Open `CtrAudio` before `engine.init()` so `rd_core`'s mixer configures with the active sample rate (`44100 Hz` New 3DS / `22050 Hz` Old 3DS) and `audio_device_failed` state; attach `CtrCdAudio` to `ndsp` Channel `1` when both audio and music are present; wire `CtrVfs` `texture_cache` on `profile_dir` so track shading tables cache on SDMC.
- Handle HOME/sleep suspend cleanly without breaking race delta timers (`CtrClock::begin_frame(50)` clamps delta jumps; libctru `ndsp` suspends/resumes via APT).
- Keep SFX refill (`audio.fill_audio(engine)`) tied to the frame loop after `engine.tick()`, yield 1 ms (`svcSleepThread(1'000'000LL)`) on non-presenting race-timer polls (or call `video.present_ui_only()` when a touch button updated the bottom UI), and call `audio.close()` **after** `engine.shutdown()` (which detaches/joins `CtrCdAudio`'s Core 1 thread before `ndspExit()`), followed by `bottom_ui.shutdown()` before `video.close()`.
- Default fresh 3DS profiles (when `IGN_WIN.BTZ` is absent) to `resolution_mode = 0` (`320×200`, setting both `ctx->menu.values[10][0] = 0` and `ctx->world.settings.resolution_mode = 0`) and Joystick Mode 1 (`ctx->menu.values[12][2] = 1`).

## Profile Saves (`CtrProfile`)
- Linux `profile.hpp` uses `O_PATH`, `unlinkat`, and `mkstemp`, which are unavailable or unsafe on 3DS newlib.
- `src/backend/ctr_profile.*` uses standard `std::fopen`, writes to `<file>.tmp`, closes, removes destination, then `std::rename` (with `std::remove` on failure), and ignores missing/corrupt files cleanly instead of throwing.
- Keeps `IGN_WIN.BTZ` and `GHOSTS/*.GST` serialized through `rd::formats` so saves stay 1:1 binary-compatible with Linux and Windows; wired to `engine.on_menu_settings_applied`, `engine.on_best_trial`, `ctx->menu.callback == 4 || 5` (with ghost reset on `5`), and clean exit.
