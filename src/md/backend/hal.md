# Core HAL Adapters

Covers the non-video HAL implementations in `src/backend/`.

## Clock (`IClock`)
- Use `svcGetSystemTick()` (`SYSCLOCK_ARM11` = 268.11 MHz) wrapped with `RdGameClock` so race timers match the Linux millisecond cadence.

## VFS (`IFileSystem`)
- SDMC FAT32 is already case-insensitive. Still normalize `\` to `/` for DOS-style paths from `rd_core`.
- Keep reads rooted at `sdmc:/3ds/RacingDynamite/data/` and writes rooted at `sdmc:/3ds/RacingDynamite/profile/`.
- Cache directory listings in memory during loads. Repeated SD card `stat()` calls slow track loading noticeably on real hardware.

## Input (`IInputSource`)
- Poll via `hidScanInput()` and `hidCircleRead()`. Apply a 15% Circle Pad deadzone to match Linux.
- Map digital inputs as: `A`/`R` = gas, `B`/`L` = brake/reverse, `Y` = turbo/horn, `X` = rear view, `START` = pause/Esc (`1`), `SELECT` = results camera (`Tab` = `15`) or debug overlay toggle.
- Mirror `GamepadUiHints` from `upstream/port/backends/sdl3/sdl_backend.cpp` (`confirm_prompt`, `results_advance`, localized `confirm_yes_scan`). This lets Ignition menus, Y/N prompts, and results screens work without changing `rd_core`.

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
