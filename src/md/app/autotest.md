# Automated 3DS Regression Testing

Covers `src/app/autotest.*` and `tools/test_3ds.py`.

## Design Intent
- Regression testing runs the real `RacingDynamite.3dsx` inside Azahar (or on hardware) with zero code changes between normal and tested builds.
- `CtrAutoTest` activates only when `sdmc:/3ds/RacingDynamite/autotest.cfg` exists. Normal play has zero overhead.
- Inputs flow through `CtrInput::set_scripted_input(...)` so the test exercises the real `CtrInput` (`CtrUiHints`, DirectInput scancodes, and driving axes) -> `rd::Engine` -> `CtrVideoC3d` pipeline.

## Sequence & Artifacts
- Drives: Language Select (`01_lang`) -> Intro (`02_intro`) -> Main Menu (`03_menu`) -> Single Race Canada + driving (`04_race`) -> Pause (`05_pause`) -> clean exit.
- Isolates profile saves under `<out_dir>/profile/` (`sdmc:/3ds/RacingDynamite/autotest/profile/`) so regression runs never overwrite the user's `profile/IGN_WIN.BTZ` and always start from a fresh profile.
- Verifies Phase 2 & 3 subsystems in `report.json`:
  - `IGN_WIN.BTZ` atomic save and binary round-trip reload (`profile_saved = true`).
  - `ndsp` audio: when `sdmc/3ds/dspfirm.cdc` is present, requires `audio_available = true` and `audio_mixed_frames > 0`; when absent, verifies graceful silent fallback (`audio_available = false`) and runs an offline Tremor OGG seek/decode pass on Track 2 to verify `music_mixed_frames > 0` and `music_nonzero = true`.
  - Split race profiling breakdown: `race_avg_sim_ms`, `race_avg_rnd_ms` (`race_avg_lisa_ms` + `race_avg_hud_ms`, `race_avg_draw_cmds`), `race_avg_gpu_ms` (`race_avg_gpu_conv_ms` + `race_avg_gpu_sync_ms`), and `race_avg_aud_ms` / `race_max_aud_ms`.
- `02_intro.ppm` waits for `CtrVideoC3d::last_frame_has_content()` so opening white/black fade frames are skipped.
- `CtrVideoC3d::save_last_frame_ppm()` dumps the last presented `RGB565` staging buffer (exact pixels sent to PICA200) to SDMC as binary `P6` `.ppm`.
- `report.json` is written atomically (`report.json.tmp` -> `report.json`) so the host watcher (`tools/test_3ds.py`) never reads partial output.
- `tools/test_3ds.py` always deletes `autotest.cfg` in a `finally:` block so subsequent `./dev emu` launches stay interactive.
