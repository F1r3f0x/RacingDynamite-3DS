# Core HAL Adapters

Covers the non-video HAL implementations in `src/backend/`.

## Clock (`IClock`)
- Use `svcGetSystemTick()` (`SYSCLOCK_ARM11` = 268.11 MHz).
- Advance `monotonic_ms()` once per frame via `begin_frame(50)` clamping each step to at most `50 ms` so track loads or slow Old 3DS frames never trigger a physics catch-up spiral in `rd_race_ticks`. Keep `monotonic_ns()` and `real_ms()` unclamped for FPS and profiling.

## VFS (`IFileSystem`)
- SDMC FAT32 is already case-insensitive. Still normalize `\` to `/` for DOS-style paths from `rd_core`.
- Keep reads rooted at `sdmc:/3ds/RacingDynamite/data/` and writes rooted at `sdmc:/3ds/RacingDynamite/profile/`.
- Cache directory listings in memory during loads. Repeated SD card `stat()` calls slow track loading noticeably on real hardware.

## Input (`IInputSource`)
- Poll via `hidScanInput()` and `hidCircleRead()`. Apply a 15% Circle Pad deadzone (`24 / 156`) to match Linux.
- Separate active driving (`in_race && !paused && results_page == 0`) from menus/prompts so `A`/`B` and `D-Pad` do not double-trigger:
  - **Driving**: `A`/`R`/`ZR` = gas, `B`/`L`/`ZL` = brake/reverse, `Y` = turbo/horn (button bit 0), `X` = rear view (button bit 1), `START` = Esc (`1`), `SELECT` = Tab (`15`).
  - **Menus / Prompts / Results**: emit DirectInput scancodes (`Up=200`, `Down=208`, `Left=203`, `Right=205`, `Enter=28`, `Esc=1`, `N=49`, localized `confirm_yes_scan`) mirroring Linux `GamepadUiHints`, while zeroing analog throttle/brake/buttons.
- Hotkeys: `SELECT + L` toggles 4:3/Full aspect, `SELECT + R` toggles Linear/Nearest filter, `L + R + START + SELECT` exits cleanly to Homebrew Launcher.

## Audio (`IAudioOutput`)
- Use `ndsp` with a ring of 3–4 `linearAlloc` stereo S16 `ndspWaveBuf` buffers.
- Always call `DSP_FlushDataCache` before `ndspChnWaveBufAdd`, or the DSP will read stale audio from RAM.
- Expose the active sample rate (`22050` Hz on Old 3DS or `44100` Hz if headroom allows) through `sample_rate()`.
- If `sdmc:/3ds/dspfirm.cdc` is missing or `ndspInit()` fails, set `audio_device_failed = true` and continue silently.

## CD Music (`ICdAudio`)
- Stream `track02..08.ogg` (using integer-only `libvorbisidec`/Tremor) or `.wav` from `sdmc:/3ds/RacingDynamite/music/`.
- Synthesize the CD TOC directly from the folder so we avoid linking `libsndfile` or `nlohmann_json`.

## Network (`INetworkTransport`)
- Start with `hal::NullNetworkTransport` from `rd_core`. A future `soc:` TCP backend can match the Linux wire protocol over Wi-Fi.
