# Racing Dynamite 3DS — Source Intent

`src/` holds the Nintendo 3DS platform layer that drives the unmodified `rd::Engine` from `upstream/port/core`.

Key subtleties across this module:
- Keep `upstream/` immutable. Put all 3DS logic in `src/`.
- Support both Old 3DS (268 MHz ARM11, ~64 MB app RAM) and New 3DS (804 MHz + L2 cache, ~124 MB app RAM).
- Always allocate `rd::EngineContext` on the heap (`std::make_unique`) and set `__stacksize__` >= `512 * 1024`. The default 3DS stack (~32 KB) will overflow immediately.
- Preserve `rd_core` math and aliasing flags (`-fsigned-char -fwrapv -ffp-contract=off -fno-fast-math -fno-strict-aliasing`). 3DS builds default to `-DRD_SOFT_EXT80=OFF` (`RD_USE_SOFT_EXT80=0`) for ARM11 VFPv2 hardware `double` and enable `-O3 -flto=auto` (passing the semantic flags at link time too) for cross-TU inlining.

Formal design and status live in [docs/architecture.md](../../docs/architecture.md) and [docs/roadmap.md](../../docs/roadmap.md).

## File Index
- [app/autotest.md](app/autotest.md): automated Azahar/3DS harness (`--net-role` cross-play), host tests under `tests/` (`network.cpp`, `net_peer.cpp`, `renderer_skid.cpp`), and asset staging
- [app/runtime.md](app/runtime.md): entry point, memory/stack rules, `cheats.hpp`, `menu_locks.hpp`, `race_best_lap.hpp`, `race_pacing.hpp`, `results_board.hpp`, network dialog & pause handling, main loop and profile saves
- [backend/hal.md](backend/hal.md): libctru HAL implementations (clock, VFS, input, ndsp audio, `ctr_cd_audio_stream.hpp`, `ctr_soc.*`, `ctr_network*`, `ctr_uds*`, `ctr_net_mux.*`, `ctr_save.*`, debug logging)
- [backend/video.md](backend/video.md): dual-screen citro3d presentation, PICA200 3D race renderer, and GPU menu renderer, `ctr_gpu_queue.hpp`, `ctr_gpu_wait.hpp`, `ctr_skid_ring.hpp` and `ctr_texture_page.hpp`
