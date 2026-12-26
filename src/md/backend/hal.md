# Core HAL Adapters

Covers the non-video HAL implementations in `src/backend/`.

## Clock (`IClock`)
- Use `svcGetSystemTick()` (`SYSCLOCK_ARM11` = 268.11 MHz).
- Advance `monotonic_ms()` once per frame via `begin_frame(50)` clamping each step to at most `50 ms` so track loads or slow Old 3DS frames never trigger a physics catch-up spiral in `rd_race_ticks`. Keep `monotonic_ns()` and `real_ms()` unclamped for FPS and profiling.

## VFS (`IFileSystem`)
- SDMC FAT32 is already case-insensitive. Still normalize `\` to `/` for DOS-style paths from `rd_core`.
- Keep reads rooted at `sdmc:/3ds/RacingDynamite/data/` and writes rooted at `sdmc:/3ds/RacingDynamite/profile/`.
- Cache directory listings in memory during loads. Repeated SD card `stat()` calls slow track loading noticeably on real hardware.

## Input (`IInputSource`) & Remappable Controls (`src/backend/ctr_controls.*`, `src/backend/ctr_swkbd.*`)
- Poll via `hidScanInput()`, `hidCircleRead()`, and `hidTouchRead()`. Apply a 15% Circle Pad deadzone (`24 / 156`) to match Linux.
- Expose touch state (`touch_down`, `touch_held`, `touch_x`, `touch_y`, suppressed during scripted autotest), `inject_key_tap(pc_scancode)` (used by the bottom-screen Pause button and `swkbd` commit/cancel), and `request_quit()`.
- `CtrControlMap` (`src/backend/ctr_controls.*`, keeping `<3ds.h>` out of `.hpp`) is the single source of truth for the 6 remappable racing actions (`accelerate`, `brake`, `turbo`, `rear_view`, `shift_up`, `shift_down`) across bindable buttons (`A`, `B`, `X`, `Y`, `L`, `R`, `ZL`, `ZR`), with auto-swapping on collision and human-readable persistence in `sdmc:/3ds/RacingDynamite/profile/controls.cfg`.
- `show_name_keyboard()` (`src/backend/ctr_swkbd.*`) invokes libctru's native `SWKBD_TYPE_WESTERN` applet (max 14 chars, `SWKBD_NOTEMPTY_NOTBLANK`), sanitizes input to Ignition's uppercase ASCII charset, and lets `main.cpp` commit into `MenuState` via `draft_name` + synthetic `Enter` (`28`) without touching `upstream/`.
- Separate active driving (`in_race && !paused && results_page == 0`) from menus/prompts and remap capture (`remap_capture`, which intercepts the next physical button press for the bottom-screen remapper without forwarding it to the game):
  - **Driving (default layout, editable in `ctr_controls.hpp` or live on the bottom screen)**: `A` = Accelerate, `B` = Brake, `R` = Turbo/Horn (button bit 0), `L` = Look Back / Rear View (button bit 1), `Y` = Shift Up (`p1_keys[4]`), `X` = Shift Down (`p1_keys[5]`), `START` = Esc (`1`), `SELECT` = Tab (`15`). Manual Shift Up/Down emits Player 1's DirectInput scancodes even in Analog Joystick Mode 1 (which `rd_core`'s `driving.cpp` honors when Manual Gearbox is enabled), and `keyboard_mode` mirrors all 6 actions + steering onto `p1_keys[0..7]`.
  - **Menus / Prompts / Results**: emit DirectInput scancodes (`Up=200`, `Down=208`, `Left=203`, `Right=205`, `Enter=28`, `Esc=1`, `N=49`, localized `confirm_yes_scan`) mirroring Linux `GamepadUiHints`, while zeroing analog throttle/brake/buttons.
- Hotkeys: `SELECT + L` toggles 4:3/Hor+ Full aspect, `SELECT + R` toggles Linear/Nearest filter, `SELECT + X` captures screenshots, `L + R + START + SELECT` exits cleanly to Homebrew Launcher (`SELECT`-chorded `L`/`R`/`X` are suppressed from driving actions).

## Audio (`IAudioOutput` — `src/backend/ctr_audio.*`)
- Uses `rd_core`'s bit-exact software SFX mixer (`engine.mix_audio()`) streaming onto **`ndsp` Channel `0`** (`NDSP_FORMAT_STEREO_PCM16`, `NDSP_INTERP_POLYPHASE`, `NDSP_CLIP_SOFT`, `0.75f` mix gain for headroom alongside Music Channel `1` at `0.55f`; PIMPL wrapper keeps `<3ds.h>` out of `ctr_audio.hpp`).
- Opens at **`22050 Hz`** on Old 3DS (`6 × 512`-frame ring = `12 KiB` LinRAM) and **`44100 Hz`** on New 3DS (`6 × 1024`-frame ring = `24 KiB` LinRAM), keeping **`kTargetQueuedBufs = 3`** (`~69.6 ms` jitter cushion, `~46 ms` menu SFX latency, `Aud ≈ 0.3 ms` avg at 60 FPS with upstream `851b613a`'s hoisted `uint16_t` LUT / `uint64_t` division `Audio_MixSampleRow`, zero LinRAM SFX PCM cache). `discard_queued_audio()` clears Channel `0` and advances `next_buf` so the next refill writes a fresh slot while DSP drains. Exposes `dropped_frames()` (`ndspGetDroppedFrames()`) for `[STAT]` telemetry.
- If `sdmc:/3ds/dspfirm.cdc` is missing or `ndspInit()` fails, `available()` stays `false`, `main.cpp` sets `audio_device_failed = true` and `audio = nullptr`, and the game continues silently without crashing.

## CD Music (`ICdAudio` — `src/backend/ctr_cd_audio.*`)
- Streams `track02..08.ogg` (integer-only `libvorbisidec`/Tremor via `PkgConfig::VORBISIDEC`) or 16-bit PCM `.wav` from `sdmc:/3ds/RacingDynamite/music/`, synthesizing the CD TOC directly (Track 1 = virtual data track, Track 2..N = audio tracks) with no `libsndfile` or `nlohmann_json`.
- **Dual-channel hardware streaming (`attach_ndsp_channel(1)`)**: when `ndsp` is active, music streams on dedicated hardware Channel `1` at its native sample rate (`44100 Hz`, `NDSP_INTERP_POLYPHASE` hardware anti-aliasing filter for `44100 → 32728.5 Hz` downsampling, `0.55f` mix gain for headroom alongside SFX) via a background worker thread with a `128 KiB` stack (enough for Tremor `ov_open()`/`ov_read()` + newlib stdio on real hardware) pinned to **Core 1** (`APT_SetAppCpuTimeLimit(30)` on Old 3DS / `50` on New 3DS, fallback any core) woken by `ndspSetCallback` -> `LightEvent`. Decodes directly in bulk into a `12 × 4096`-frame `linearAlloc` ring (`~1.11 s` total cushion, `192 KiB` LinRAM), pre-filling up to 4 buffers (`~371 ms`) before queueing on track start/seek and sleeping `6 ms` after `ndspChnWaveBufClear()` when busy so DSP DMA drains cleanly before reusing the slab. Exposes `hw_underruns()` and `hw_decode_ms()` telemetry in `[STAT]` (`mus=tN/P(u=...,d=...ms,drop=...)`). Leaving DSP hardware to resample and mix with SFX costs zero Core 0 CPU (`mix_into()` returns immediately).
- Core 1 is the sole caller of `ndspChn*(1, ...)` once running: Core 0 transport and volume calls (`play_range`, `seek_frame`, `resume`, `stop`, `set_audio_enabled`, `set_user_muted`) only update locked state (`cmd_generation` / `vol_dirty`) and signal `wake_event` so track switches and mute toggles never stall Core 0 or race `ndsp` channel state; `attach_ndsp_channel()` initializes `worker_rate = 44100` / `worker_channels = 2` so standard stereo tracks never trigger spurious `ndspChnReset(1)` calls.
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
