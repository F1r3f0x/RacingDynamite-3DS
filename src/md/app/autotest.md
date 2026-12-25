# Automated 3DS Regression Testing

Covers `src/app/autotest.*` and `tools/test_3ds.py`.

## Design Intent
- Regression testing runs the real `RacingDynamite.3dsx` inside Azahar (or on hardware) with zero code changes between normal and tested builds.
- `CtrAutoTest` activates only when `sdmc:/3ds/RacingDynamite/autotest.cfg` exists. Normal play has zero overhead.
- Inputs flow through `CtrInput::set_scripted_input(...)` so the test exercises the real `CtrInput` (`CtrUiHints`, DirectInput scancodes, and driving axes) -> `rd::Engine` -> `CtrVideoC3d` pipeline.

## Sequence & Artifacts
- Drives: Language Select (`01_lang`) -> Intro (`02_intro`) -> Main Menu (`03_menu`) -> Car Select (`03b_car_select`, optional capture from GPU top FB) -> Single Race on `track=<0..6>` (default `0`, unlocking all 7 tracks in-memory when `track >= course_count()`) + driving (`04_race`) -> Pause (`05_pause`) -> clean exit. `tools/test_3ds.py --track N` tests one track; `--all-tracks` sweeps `0..6` into `<out>/track_0..track_6` and prints a summary table.
- Isolates profile saves under `<out_dir>/profile/` (`sdmc:/3ds/RacingDynamite/autotest/profile/`) so regression runs never overwrite the user's `profile/IGN_WIN.BTZ` and always start from a fresh profile.
- Verifies Phase 2 & 3 subsystems in `report.json`:
  - `IGN_WIN.BTZ` atomic save and binary round-trip reload (`profile_saved = true`).
  - `ndsp` audio: when `sdmc/3ds/dspfirm.cdc` is present, requires `audio_available = true` and `audio_mixed_frames > 0`; when absent, verifies graceful silent fallback (`audio_available = false`) and runs an offline Tremor OGG seek/decode pass on Track 2 to verify `music_mixed_frames > 0` and `music_nonzero = true`.
  - Split race profiling breakdown: `race_avg_sim_ms`, `race_avg_rnd_ms` (`race_avg_lisa_ms` + `race_avg_hud_ms`, `race_avg_draw_cmds`), `race_avg_gpu_ms` (`race_avg_gpu_conv_ms` + `race_avg_gpu_sync_ms`), and `race_avg_aud_ms` / `race_max_aud_ms`.
- `02_intro.ppm` waits for `CtrVideoC3d::last_frame_has_content()` so opening white/black fade frames are skipped.
- `CtrVideoC3d::save_last_frame_ppm()` dumps the last presented `RGB565` staging buffer for software frames (`01_lang`, `02_intro`, `03_menu`, `05_pause`), while `CtrVideoC3d::save_top_framebuffer_ppm()` reads the actual rotated `400×240` GSP top framebuffer after VBlank for `04_race.ppm` when PICA200 3D is active so visual regression checks verify the real GPU-rendered 3D scene + HUD.
- Logs PICA200 3D telemetry (`pica_enabled`, `race_avg_pica_ms`, `race_avg_pica_tris`, `race_avg_pica_batches`) alongside split `Sim / Rnd(Lisa+HUD) / GPU(Conv+Sync) / Aud` timings in `report.json`.
- `report.json` is written atomically (`report.json.tmp` -> `report.json`) so the host watcher (`tools/test_3ds.py`) never reads partial output.
- `tools/test_3ds.py` always deletes `autotest.cfg` in a `finally:` block so subsequent `./dev emu` launches stay interactive.
