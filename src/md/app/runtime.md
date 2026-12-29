# Runtime and profile saves

Covers `src/app/main.cpp`, `src/app/cheats.hpp`, `src/app/race_best_lap.hpp`, `src/app/race_pacing.hpp`, `src/app/results_board.hpp` and `src/backend/ctr_profile.*`.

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
- Pause uses one input tick and advances real time by at most 50 ms during play. Fixed-step tests keep the 28 ms clock through Pause. Intro, menu and software rendering cap elapsed time at 50 ms. Pause and Results retain the PICA scene with a cached overlay. Check the pixel hash on entry or when any step could have changed the overlay. Interpolation alone cannot change its indexed pixels. Swap UI puts the HUD on the bottom screen only in unpaused, single-player racing without results.
- Release menu GPU resources before baking a race. The last loading tick can enter a race and release the menu backdrop. Check the post-tick state before preparing a menu. A resource failure requests a software redraw on the next tick. A queue timeout ends the loop. Only a successful submission consumes a pending redraw.
- Update `RaceBestLap` after each engine tick on both rendering paths, even when CAR is hidden. The core overwrites `RacerState::lap_best` on every crossing, stores only three splits and shares `timing.track_best` with saved records and other racers. Keep player one's fastest positive, finite lap for this race. Clear it on race exit or when the player has no completed laps.
- Update telemetry before deciding whether to redraw. Allow immediate updates on unburdened frames, pause, touch, resume and dirty UI. Otherwise check telemetry every 250 ms and other panels every 1,000 ms. Check `needs_debug_stats()` before taking the music lock or collecting detailed readings. A skipped check leaves the last complete snapshot and its timestamp intact so continued simulation cannot postpone the one-second refresh. Throttle Debug memory queries to 1 Hz. The independent network log still samples music and memory. Present changed text even on simulation frames. The standing rank from the engine is one-based.
- After submitting a race frame, refill the SFX queue toward four 23.22 ms blocks, mixing up to three blocks according to actual occupancy. At two VBlanks per frame one block cannot cover the interval. Other paths call `audio.fill_audio(engine)` with a three-block target. On a non-presenting tick, redraw a changed UI or yield briefly during a race.
- For native name entry, freeze the clock around `swkbd`. Copy sanitized text into the menu draft. Inject a distinct Enter press to commit or Esc to cancel. Check the selected player's stored name after the menu leaves editing mode and log success only after saving the profile.

## Menu cheats

- The bottom screen reports one row per touch-down. Toggle the matching `MenuState::codes` flag before the engine tick. Ignore changes during pending menu transitions, loading and races. The flags last until exit and stay outside the profile.
- The core polls active codes on menu keys and copies tall cars, wave zoom and the low camera into each new race. Enabling SURMULE on Track Select injects F1, unbound on that page, so the core refreshes the track limit without moving the cursor.
- Turning off an unlock leaves the core's widget limits in place. Restore earned track and difficulty limits with `sync_unlocks` and rebuild the car list with `rd_menu_cars`. Preserve both selected models when available. Before language confirmation, derive the original slot mapping from saved progress. An unlock must leave the player's earned tier and bonus unchanged.
- The core recognizes SKUNK and STRINGS but leaves their race visuals to the port. Lisa borrows independent packed meshes for each car. Hide body and attachment faces for SKUNK. For STRINGS, scale opponent body and wheel heights from the immutable model, skipping local players and genuine crush poses. Leave steering, physics and collisions alone. Apply these changes before PICA bakes the vehicles and before software draws live meshes after steering updates.

## Results board

- Prepare the shared Pause and Results texture in the first synchronized PICA race commit, after baking track resources. Keep the real board draw at the finish so the rows reflect the current standings. Use the track's fitted panel colors only when they match the live surface.
- In a 320×200 PICA race, reuse the engine's 320×480 indexed layer on pages 1, 3 and 5. The first draw and all content changes go through the original renderer. The key includes the page, prompts, layout, fonts, drivers, positions, displayed times, scores and ghost. Exclude unfinished clocks and the live camera.
- Check at the **last** `on_viewport` callback, after input, standings, records and camera setup. On a hit, temporarily clear the page to skip the final software clear and board draw in `Engine::render_race_frame`. PICA's remaining HUD updates touch no indexed pixels and do not read the page. Pair every PICA tick with `finish_tick`, restoring the page even on failure before interpolation, presentation or another tick. Recheck this ordering in `engine.cpp`, `race/camera.cpp` and `race/hud.cpp` after an upstream update.
- A changed reveal position, width or ghost row mask reruns `rd_results_blit` using the original PICA identity lookup. Pursuit reverses the reveal order. Settled rows reuse the indexed surface and uploaded texture. Keep a first step's changes pending if a second step reuses the same pixels. Continue simulating and drawing the world on every normal frame.
- Invalidate on pause, hidden boards, fades, other pages, resource or display changes, suspend/resume and race transitions. Software presentation and awards use the original path. A cache entry never owns any engine storage.

## Suspend, diagnostics and teardown

- The APT hook drains the GPU queue and parks the music worker for HOME suspend or lid sleep. Resume wakes music, dirties both UI buffers, resets clock accumulation, interpolation and presentation statistics, and schedules an Esc tap to pause an active race. The exit hook wakes a suspended worker. Remove the hook before tearing down services.
- `engine.on_entry` and `engine.on_viewport` collect rendering timings. The 2-second network-only STAT stream reports frame interval outliers from submission timestamps, CPU work, GPU drawing time and memory headroom. WAIT pairs the current CPU work with the preceding GPU submission, including across a heartbeat boundary. Skip the first interval after entering PICA racing, screenshots, applets or resume. Keep submission and system tick differences in their own clock domains. SELECT + X or a host screenshot request freezes the clock briefly and captures the display. See [HAL diagnostics](../backend/hal.md).
- Keep a separate ENTRY sample when the pre-tick page was zero and the final page is visible. Use the actual submission interval and sum simulation and post-viewport times across all steps in the frame. Emit it with the next heartbeat to avoid adding log I/O to the transition.
- Normal exit runs `engine.shutdown()` first. The common shutdown path also handles partial initialization. Detach music and join its worker before closing ndsp. Wait for idle before releasing the renderers, UI and video. After a GPU timeout, skip further GPU waits and graphics cleanup that could block or reclaim in-flight buffers.

## Persistence

- `CtrProfile` uses `rd::formats` for Linux/Windows-compatible `IGN_WIN.BTZ` and `GHOSTS/*.GST`. Store settings on the menu hooks, callbacks 4 and 5, name commit and clean exit. Callback 5 resets ghosts. Store trials on the best-trial hook.
- Settings, ghosts, control bindings and cache files share the [temporary file and backup protocol](../backend/hal.md). Log save failures and show a six-second bottom-screen warning. An exit-time save failure uses the console after graphics close.
