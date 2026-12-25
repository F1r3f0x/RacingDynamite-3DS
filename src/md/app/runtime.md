# Runtime & Profile Saves

Covers `src/app/main.cpp` and `src/backend/ctr_profile.*`.

## Startup & Hardware Setup
- Call `osSetSpeedupEnable(true)` before engine init so New 3DS gets 804 MHz and L2 cache. This call is a safe no-op on Old 3DS. Query `APT_CheckNew3DS` for bottom-screen diagnostics.
- Export `extern "C" { u32 __stacksize__ = 512 * 1024; }` and construct `rd::EngineContext` with `std::make_unique`. Never place `EngineContext` on the stack.
- Keep `<3ds.h>` and `<citro2d.h>` out of `src/backend/*.hpp` headers (use PIMPL or `.cpp`-only includes) so libctru's global `u32`/`u8` typedefs never collide with `rd::u32`/`rd::u8`.
- Check for `sdmc:/3ds/RacingDynamite/data/` before initializing the engine. If missing, print a clear path error on the bottom console and wait for `START` to exit cleanly.

## Main Loop
- Mirror Linux `upstream/port/apps/racing_dynamite/main.cpp`: drive `rd::Engine::tick()` inside `aptMainLoop()`.
- Handle HOME/sleep suspend cleanly without breaking race delta timers.
- Keep audio refill (`fill_audio`) tied to the frame loop so `ndsp` buffers stay fed without blocking forever.
- Default fresh 3DS profiles to `resolution_mode = 0` (`320×200`) and Joystick Mode 1 so menus and driving work immediately with low CPU cost.

## Profile Saves (`CtrProfile`)
- Linux `profile.hpp` uses `O_PATH`, `unlinkat`, and `mkstemp`, which are unavailable or unsafe on 3DS newlib.
- Use standard `std::fopen`, write to a temp file, close, then `std::rename` (with `std::remove` on failure).
- Keep `IGN_WIN.BTZ` and `GHOSTS/*.GST` serialized through `rd::formats` so saves stay 1:1 binary-compatible with Linux and Windows.
