# Runtime and profile saves

Covers `src/app/main.cpp`, `src/app/race_pacing.hpp` and `src/backend/ctr_profile.*`.

## Startup

- Enable `osSetSpeedupEnable(true)` for the New 3DS CPU and L2 cache. Use `APT_SetAppCpuTimeLimit` to give Core 1 up to 30% on Old 3DS and 50% on New 3DS for music decoding.
- Export a 512 KiB main stack and a 16 MiB linear heap. Construct `rd::EngineContext` with `std::make_unique`. Capping linear FCRAM leaves approximately 44 MiB for the application heap on Old 3DS.
- Keep SDK types behind implementation boundaries. The private `ctr_gpu_queue.hpp` includes SDK types for use by renderer implementation files only.
- Open the SDMC log or isolated autotest log at boot. Check `sdmc:/3ds/RacingDynamite/data/` before engine startup. Fatal startup errors use the bottom console and START to exit.
- Initialize video, the bottom UI and both renderers before engine startup. Software SFX play on ndsp channel 0 at 22,050 Hz on Old 3DS or 44,100 Hz on New 3DS. The optional music stream uses channel 1. When DSP firmware is missing, leave the engine audio device unset and continue silently.
- Fresh profiles default to 320×200 and Joystick Mode 1. Lock software-only graphics settings while the PICA race renderer is active. The texture cache uses the profile root.

## Frame loop

- The outer loop installs UI hints and calls `CtrInput::sample_frame()` once. Touch actions and all `Engine::tick()` calls in that frame use the same snapshot. Entering or leaving a confirmation prompt suppresses held A/B choices until a new press.
- Active PICA races use the upstream `EnhancedClock` and `InterpolationState`. `RacePacing` converts unsigned top-screen VBlank counter differences to elapsed time at 16,713,600 ns per period. Both models accept one to three periods per frame. This preserves the full 33.43 ms at 30 FPS and limits catch-up to two 28 ms ticks even with a fractional step carried over. Discard longer stalls. Reset the previous counter after loading, resuming, screenshots or applets.
- Interpolation starts enabled on New 3DS. The 250 ms FPS sample enables it at 33 FPS and disables it below 27 FPS on Old 3DS. Reset snapshots on transitions. Each step captures the previous and current state when interpolation is active. Deterministic autotests use one step and alpha 1. Real-time tests use the normal clock and interpolation.
- Pause uses one input tick and advances real time by at most 50 ms. Intro, menu and software rendering use that same elapsed-time cap. Pause and results retain the PICA scene with a cached overlay. Hash the overlay on entry and after engine ticks. Interpolation alone cannot change its indexed pixels. Swap UI puts the HUD on the bottom screen only in unpaused, single-player racing without results.
- Release menu GPU resources before baking a race. The last loading tick can enter a race and release the menu backdrop. Check the post-tick state before preparing a menu. A resource failure requests a software redraw on the next tick. A queue timeout ends the loop. Only a successful submission consumes a pending redraw.
- Update telemetry before deciding whether to redraw. Allow immediate updates on unburdened frames, pause, touch, resume and dirty UI. Otherwise check telemetry every 250 ms and other panels every 1,000 ms. Collect detailed timings and lock the music stream for diagnostics only on the Debug tab during UI updates. Throttle memory queries there to 1 Hz. The independent network log still samples music and memory. Present changed text even on simulation frames. The standing rank from the engine is one-based.
- After submitting a race frame, refill the SFX queue toward four 23.22 ms blocks, mixing up to three blocks according to actual occupancy. At two VBlanks per frame one block cannot cover the interval. Other paths call `audio.fill_audio(engine)` with a three-block target. On a non-presenting tick, redraw a changed UI or yield briefly during a race.
- For native name entry, freeze the clock around `swkbd`. Copy sanitized text into the menu draft. Inject a distinct Enter press to commit or Esc to cancel. Check the selected player's stored name after the menu leaves editing mode and log success only after saving the profile.

## Suspend, diagnostics and teardown

- The APT hook drains the GPU queue and parks the music worker for HOME suspend or lid sleep. Resume wakes music, dirties both UI buffers, resets clock accumulation, interpolation and presentation statistics, and schedules an Esc tap to pause an active race. The exit hook wakes a suspended worker. Remove the hook before tearing down services.
- `engine.on_entry` and `engine.on_viewport` collect rendering timings. The 2-second network-only STAT stream reports frame interval outliers from submission timestamps, CPU work, GPU drawing time and memory headroom. SELECT + X or a host screenshot request freezes the clock briefly and captures the display. See [HAL diagnostics](../backend/hal.md).
- Normal exit runs `engine.shutdown()` first. The common shutdown path also handles partial initialization. Detach music and join its worker before closing ndsp. Wait for idle before releasing the renderers, UI and video. After a GPU timeout, skip further GPU waits and graphics cleanup that could block or reclaim in-flight buffers.

## Persistence

- `CtrProfile` uses `rd::formats` for Linux/Windows-compatible `IGN_WIN.BTZ` and `GHOSTS/*.GST`. Store settings on the menu hooks, callbacks 4 and 5, name commit and clean exit. Callback 5 resets ghosts. Store trials on the best-trial hook.
- Settings, ghosts, control bindings and cache files share the [temporary file and backup protocol](../backend/hal.md). Log save failures and show a six-second bottom-screen warning. An exit-time save failure uses the console after graphics close.
