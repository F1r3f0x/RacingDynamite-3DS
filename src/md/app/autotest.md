# 3DS regression tests

Covers `src/app/autotest.*`, `tools/test_3ds.py`, `tools/prepare_assets.py` and `tests/`.

## Host coverage

`./dev test-host` configures the repository root in `build/host-tests`, linking the port tests to the same `rd_core` as the upstream suites. Use software extended precision and portable 64-bit limbs on the host. Run both groups with ASan and UBSan. The two upstream tests requiring the upstream asset directory are skipped when it is absent.

- `runtime.cpp` uses the HID stub in `stubs/3ds.h` with the port's real input adapter, the core keyboard and menu handlers, and all six confirmation languages. Verify that a held button cannot spend a credit, cancel a prompt or accept Play Again. Test name commit and cancellation, touch edges, rank, clock drift, VBlank wrap, stall caps and audio queue coverage.
- `storage.cpp` injects close, promotion and rollback failures with GNU linker wrappers. It exercises real profiles, control bindings and the texture cache. `storage_tools.py` uses temporary installations and a mocked emulator.
- `audio_stream.cpp` verifies WAV bounds and native sample positions across blocks. `renderer_texture.cpp` tests full and partial texture rows and pitched source data.
- `renderer_skid.cpp` checks the shared tire-strip index order, conservative visibility at both stereo edges and in a mirrored view, ring wraparound, the final partial group and split-screen. Check that an index change waits for the synchronized commit.

## Asset preparation

Resolve the actual ISO, data and optional music inputs before modifying the destination. Reject overlap and symlinked target trees. Stage on the destination filesystem so renames stay local. Validate all required assets before replacing the installation. Preserve existing extras unless `--force` requests a clean data tree. Roll back both trees on failure. Keep any unrecovered `.data.previous` or `.music.previous` outside the temporary directory and refuse to overwrite it.

## Azahar and hardware

- Run the same 3DSX used for interactive play. `CtrAutoTest` activates when `sdmc:/3ds/RacingDynamite/autotest.cfg` exists. The host runner creates this file exclusively before clearing the previous test output. It leaves an existing config intact and removes its own file even if process creation or shutdown fails. SIGTERM and Ctrl+C unwind the cleanup path.
- The test profile lives under `<out_dir>/profile/`, separate from the player's profile. Scripted buttons go through `CtrInput`. Touch is disabled. The sequence covers language selection, intro, main menu, car selection, Single Race, driving and Pause. `--track N` selects one track. `--all-tracks` iterates 0–6 and writes separate host results. Locked tracks are unlocked in memory.
- By default each PICA race frame advances one 28 ms step with interpolation alpha 1. `--realtime` writes `realtime=1` to run the normal VBlank scheduler and adaptive interpolation. `race_ticks` counts presentations. `race_steps` counts physics ticks. The real-time check requires scene and bottom display progress, a telemetry gap of at most 500 ms during scripted driving and at least two SFX blocks after refill when DSP is available. These are emulator regression checks. Playback continuity and frame pacing still require hardware measurements.
- Software screens use the RGB565 staging buffer. Wait for visible intro content. Read the rotated 400×240 top framebuffer for GPU screens. Require a separate, nonblank and distinct `04_race_right.ppm` when stereo is active. Never substitute a stale software frame on failed GPU capture.
- Store the profile at Pause and compare its bytes with the exported settings before loading it through a fresh menu state. Check for mixed SFX if DSP firmware is present. When it is absent, verify silent fallback and exercise offline music decoding if tracks are installed.
- Publish `report.json` from a checked and closed temporary file. It contains per-stage results, model, memory, simulation, CPU scene preparation, presentation, SFX and music counters. Presentation time includes synchronization. `tools/test_3ds.py` checks the report and captures and converts PPMs to PNGs when a converter is available.
- For renderer comparisons, use the same model, slider setting and track with `--race-ticks 2000`. Check speed and race captures to match driving paths. `race_avg_pica_ms` includes CPU scene preparation and the synchronized geometry commit. `race_avg_pica_tris` counts the prepared scene once even in stereo. VBlank waiting is part of presentation time.
