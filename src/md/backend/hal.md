# Core HAL Adapters

Covers the non-video HAL implementations in `src/backend/`.

## Clock (`IClock`)
- Use `svcGetSystemTick()` (`SYSCLOCK_ARM11` = 268.11 MHz).
- Advance `monotonic_ms()` once per frame via `begin_frame(50)` clamping each step to at most `50 ms` so track loads or slow Old 3DS frames never trigger a physics catch-up spiral in `rd_race_ticks`. Keep `monotonic_ns()` and `real_ms()` unclamped for FPS and profiling.

## VFS (`IFileSystem`)
- SDMC FAT32 is already case-insensitive. Still normalize `\` to `/` for DOS-style paths from `rd_core`.
- Keep reads rooted at `sdmc:/3ds/RacingDynamite/data/` and writes rooted at `sdmc:/3ds/RacingDynamite/profile/`.
- Cache directory listings in memory during loads. Repeated SD card `stat()` calls slow track loading noticeably on real hardware.

## Input (`IInputSource`) & Native Keyboard (`src/backend/ctr_swkbd.*`)
- Poll via `hidScanInput()`, `hidCircleRead()`, and `hidTouchRead()`. Apply a 15% Circle Pad deadzone (`24 / 156`) to match Linux.
- Expose touch state (`touch_down`, `touch_held`, `touch_x`, `touch_y`, suppressed during scripted autotest), `inject_key_tap(pc_scancode)` (used by the bottom-screen Pause button and `swkbd` commit/cancel), and `request_quit()`.
- `show_name_keyboard()` (`src/backend/ctr_swkbd.*`) invokes libctru's native `SWKBD_TYPE_WESTERN` applet (max 14 chars, `SWKBD_NOTEMPTY_NOTBLANK`), sanitizes input to Ignition's uppercase ASCII charset, and lets `main.cpp` commit into `MenuState` via `draft_name` + synthetic `Enter` (`28`) without touching `upstream/`.
- Separate active driving (`in_race && !paused && results_page == 0`) from menus/prompts so `A`/`B` and `D-Pad` do not double-trigger:
  - **Driving**: `A`/`R`/`ZR` = gas, `B`/`L`/`ZL` = brake/reverse, `Y` = turbo/horn (button bit 0), `X` = rear view (button bit 1), `START` = Esc (`1`), `SELECT` = Tab (`15`).
  - **Menus / Prompts / Results**: emit DirectInput scancodes (`Up=200`, `Down=208`, `Left=203`, `Right=205`, `Enter=28`, `Esc=1`, `N=49`, localized `confirm_yes_scan`) mirroring Linux `GamepadUiHints`, while zeroing analog throttle/brake/buttons.
- Hotkeys: `SELECT + L` toggles 4:3/Full aspect, `SELECT + R` toggles Linear/Nearest filter, `L + R + START + SELECT` exits cleanly to Homebrew Launcher.

## Audio (`IAudioOutput` — `src/backend/ctr_audio.*`)
- Uses **TeakLite DSP hardware channels `2..9`** (`kFirstHwCh = 2`, `kHwChCount = 8`, PIMPL wrapper keeps `<3ds.h>` out of `ctr_audio.hpp`) — Channel `0` is left idle and Channel `1` stays exclusively owned by `CtrCdAudio` (music). Both Old 3DS and New 3DS open at `44100 Hz` because mixing happens entirely on the DSP (`Aud ≈ 0.10 ms`).
- **Core voice clock sync**: `advance_clock(rd::Engine&)` runs **before** `engine.tick()`, advancing elapsed ticks via `svcGetSystemTick()` (clamped `[0, 2.0 s]` with fractional remainder) and calling `engine.context().mixer.advance_voices(frames)` (upstream `55e75074`) so newly triggered sounds always start at `position_int = 0`. `fill_audio(rd::Engine&)` only syncs hardware channels `2..9` after `engine.tick()`, tracks one-shot completion via `wbuf[0].status == NDSP_WBUF_DONE` (keeping the finished slot claimed until the core retires that `(slot, gen, sample)` so completed one-shots never retrigger while `NDSP_WBUF_QUEUED` or below 30 FPS), and resets the clock (`reset_clock()`) whenever `engine.tick()` stalls `> 100 ms` on load screens or after modal freezes (`swkbd`, screenshot streaming). Both methods mirror `Engine::mix_audio()`'s silence gates (`race_paused != 0 || race_load_stage != 0`) so engine loops stop while paused and never start prematurely during track loading.
- **On-demand linear FCRAM PCM cache**: maps `const rd::formats::SoundSampleData*` to `{ weak_ptr owner, linearAlloc data, bytes, length, loop_start, loop_length, bits_per_sample }`, flushed with `DSP_FlushDataCache` before queueing. Active `HwVoiceSlot`s retain a `shared_ptr` `sample_keepalive` so cached buffers are never freed while `ndsp` is reading them; expired entries are pruned on `discard_queued_audio()` or allocation pressure and freed in `close()`.
- Per-channel playback maps `NDSP_FORMAT_MONO_PCM8` / `NDSP_FORMAT_MONO_PCM16` with `NDSP_INTERP_LINEAR`, live rate (`ndspChnSetRate`) and gain (`ndspChnSetMix`) updates, and seamless hardware looping (`wbuf[0]` lead-in + `wbuf[1]` looping body when `loop_remaining != 0`).
- If `sdmc:/3ds/dspfirm.cdc` is missing or `ndspInit()` fails, `available()` stays `false`, `main.cpp` sets `audio_device_failed = true` and `audio = nullptr`, and the game continues silently without crashing.

## CD Music (`ICdAudio` — `src/backend/ctr_cd_audio.*`)
- Streams `track02..08.ogg` (integer-only `libvorbisidec`/Tremor via `PkgConfig::VORBISIDEC`) or 16-bit PCM `.wav` from `sdmc:/3ds/RacingDynamite/music/`, synthesizing the CD TOC directly (Track 1 = virtual data track, Track 2..N = audio tracks) with no `libsndfile` or `nlohmann_json`.
- **Dual-channel hardware streaming (`attach_ndsp_channel(1)`)**: when `ndsp` is active, music streams on dedicated hardware Channel `1` at its native sample rate (`44100 Hz`) via a background worker thread with a `128 KiB` stack (enough for Tremor `ov_open()`/`ov_read()` + newlib stdio on real hardware) pinned to **Core 1** (`APT_SetAppCpuTimeLimit(30)`, fallback any core) woken by `ndspSetCallback` -> `LightEvent`. Decodes directly in bulk into an 8 × `4096`-frame `linearAlloc` ring (`~743 ms` total cushion, `128 KiB` LinRAM), pre-filling up to 4 buffers (`~371 ms`) before queueing on track start/seek so heavy SD card I/O during initial menu load never starves audio. Leaving DSP hardware to resample and mix with SFX costs zero Core 0 CPU (`mix_into()` returns immediately).
- Core 0 transport calls (`play_range`, `seek_frame`, `resume`, `stop`, `set_audio_enabled`) only update locked state and signal the worker event so track transitions never stall the main thread on SDMC I/O; `set_audio_enabled` and `set_user_muted` combine (`audio_enabled_ && !user_muted_`) to mute Channel `1` in hardware via `ndspChnSetMix` so the bottom-screen touch mute button persists across engine track switches.
- `probe_media()` caches its TOC scan after the first call because `Engine::update_menu_music()` polls `probe_media()` while playing and the 3DS SD card cannot be hot-swapped while running.
- When `ndsp` is unavailable, falls back cleanly to the single-stream software `mix_into()` path (used by offline regression checks).

## Network (`INetworkTransport`)
- Start with `hal::NullNetworkTransport` from `rd_core`. A future `soc:` TCP backend can match the Linux wire protocol over Wi-Fi.

## Diagnostics & Crash-Safe Logging (`src/backend/ctr_log.*`)
- Writes timestamped `[+SSSS.mmm][TAG]` entries to `sdmc:/3ds/RacingDynamite/debug.log` (rotating the previous run to `debug.log.prev`, or writing to `<autotest_out_dir>/debug.log` during scripted autotests).
- When launched via `3dslink` (`__3dslink_host.s_addr != 0`, non-autotest), attempts a short non-blocking TCP connect (`750 ms` timeout, `128 KiB` page-aligned `socInit` context, verifying handshake completion via `getpeername()` instead of `libctru`'s `POLLERR`/`POLLHUP` bitmasks which misclassify `soc:U` writable bits on real 3DS hardware) to `__3dslink_host:17491` (`LINK3DS_COMM_PORT`) so `./dev send <3DS_IP> --log` (or `./dev logs`) streams every log line live to the PC terminal and `build/3ds-device.log` via the host `SO_REUSEADDR` listener (`tools/send_3ds.py`) while still writing the SDMC backup. If no server is listening, closes `socExit()` cleanly without stalling.
- Protected by a `LightLock` so both Core 0 and the Core 1 music thread can log safely, formats into a fixed stack buffer (zero heap allocation), and calls `std::fflush()` + `send(..., MSG_DONTWAIT)` on every write so logs survive hard locks or Luma3DS exceptions. Closes the socket cleanly on peer close, hard send error, or `16` consecutive `EAGAIN`/`EWOULDBLOCK` stalls while continuing SDMC logging uninterrupted.
- Installs a `std::set_terminate` handler that records `FATAL` + `query_mem_stats()` (`heap_used/heap_total`, `linear_free/linear_total`, `vram_free`) to both SDMC and socket before aborting.
- Only logs on lifecycle/state/mode transitions, errors, and a 2-second telemetry heartbeat (never per-frame on hot loops).
- Supports inline binary screenshot streaming (`log_send_frame()` -> `@RD_FRAME <tag> <w> <h> <bytes>\n` + raw 3DS BGR24 framebuffer under `g_log.lock`) and remote PC screenshot requests (`log_poll_screenshot_request()` polling non-blocking `'S'` on the TCP socket) decoded into lossless PNGs in `build/3ds-screenshots/` by `tools/send_3ds.py`.
