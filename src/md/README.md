# Racing Dynamite 3DS — Source Intent

`src/` holds the Nintendo 3DS platform layer that drives the unmodified `rd::Engine` from `upstream/port/core`.

Key subtleties across this module:
- Keep `upstream/` immutable. Put all 3DS logic in `src/`.
- Support both Old 3DS (268 MHz ARM11, ~64 MB app RAM) and New 3DS (804 MHz + L2 cache, ~124 MB app RAM).
- Always allocate `rd::EngineContext` on the heap (`std::make_unique`) and set `__stacksize__` >= `512 * 1024`. The default 3DS stack (~32 KB) will overflow immediately.
- Preserve `rd_core` math and aliasing flags (`-fsigned-char -fwrapv -ffp-contract=off -fno-fast-math -fno-strict-aliasing`).

Formal design and status live in [docs/architecture.md](../../docs/architecture.md) and [docs/roadmap.md](../../docs/roadmap.md).

## File Index
- [app/runtime.md](app/runtime.md): entry point, memory/stack rules, main loop, and profile saves
- [backend/hal.md](backend/hal.md): libctru HAL implementations (clock, VFS, input, ndsp audio, music)
- [backend/video.md](backend/video.md): dual-screen citro3d presentation and future PICA200 3D hook
