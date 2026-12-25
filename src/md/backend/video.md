# Video & Dual-Screen Presentation

Covers `src/backend/ctr_video_c3d.*` and `src/backend/ctr_bottom_ui.*`.

## Top Screen (`400×240`, `IVideoOutput`)
- Do not write directly to the rotated portrait `gfxGetFramebuffer` in production. Use `citro2d` on top of `citro3d` (PICA200) to draw one textured quad so rotation, scaling, aspect ratio, and filtering run on the GPU for free without a custom `.v.pica` shader.
- Convert the engine's 8-bit indexed frame plus `Palette256` into a double-buffered linear `RGB565` staging buffer (`512×256` for `320×200`, `1024×512` for `640×480`, `1024×1024` for `800×600`):
  - Cache `last_palette` / `pal565[256]` and rebuild only when `Palette256` bytes actually change.
  - Pack 4 pixels per iteration into two aligned `uint32_t` stores when `width` is a multiple of 4 (`320×200`, `640×480`, `800×600`).
  - Clear the full VRAM texture once in `set_mode()` so unused bottom rows are black (preventing `GPU_LINEAR` edge bleed), then flush and `C3D_SyncDisplayTransfer` only `transfer_h = (height + 7) & ~7` rows per frame (`200` instead of `256` for `320×200`, saving 22% flush/DMA traffic).
- Record `last_conv_ms()` (palette lookup + RGB565 pack + `GSPGPU_FlushDataCache`) separately from `last_sync_ms()` (`C3D_FrameBegin(C3D_FRAME_SYNCDRAW)` + DMA transfer + top/bottom `citro2d` draw + `C3D_FrameEnd(0)`) so actual CPU pixel cost (~`1.5 ms`) is not conflated with VSync sleep.
- Set `Tex3DS_SubTexture` with `top = 1.0f` and `bottom = 1.0f - (float)height / tex_h` (`top > bottom` keeps `Tex3DS_SubTextureRotated()` false). PICA200 tiled textures already map linear row 0 to `v = 1.0`; setting `GX_TRANSFER_FLIP_VERT(1)` flips the frame upside-down and pushes the padding rows to the top of the screen.
- Support live aspect toggle (4:3 `320×240` vs full `400×240`, `SELECT + L` or bottom touch button) and linear/nearest filter toggle (`SELECT + R` or bottom touch button) without reconfiguring `rd_core`.
- Never call `gfxSwapBuffers()` directly once `citro3d` is active; `C3D_FrameEnd(0)` handles buffer swap.

## Bottom Screen (`320×240`, `CtrBottomUi`)
- `CtrVideoC3d::open()` creates both `GFX_TOP` and `GFX_BOTTOM` `citro2d` render targets and invokes `CtrBottomUi::draw()` inside the same `C3D_FrameBegin`/`C3D_FrameEnd(0)` bracket (so bottom-screen rendering adds zero extra VSync waits). `consoleInit(GFX_BOTTOM, ...)` is reserved strictly for fatal startup/missing-data errors before `video.open()` or after `video.close()`.
- `CtrBottomUi` uses a single `C2D_TextBuf(2048)` rebuilt at most every 200 ms or on state/touch change, showing:
  - Header bar with model badge (`O3DS`/`N3DS`) and live FPS.
  - Main info card toggling between **Telemetry / Race Dashboard** (live Position, Lap, Gear, Speed, Turbo bar during races + `Sim / Rnd(Lisa) / GPU(Conv+Sync) / Aud`, draw commands, Audio/Music/LinRAM/Saves) and **Controls Reference**.
  - 6 touch buttons: **Aspect** (`4:3`/`Full`), **Filter** (`Linear`/`Nearest`), **Music** (`On`/`Muted`), **View** (`Controls`/`Telemetry`), **Pause/Back** (`START`/`Esc`), and two-tap **Exit** (`2.5 s` confirm window).
- When a touch interaction occurs on a non-presenting tick (e.g. static menu), `CtrVideoC3d::present_ui_only()` redraws the cached top texture and updated bottom UI immediately.

## Future PICA200 3D Escape Hatch
- Keep the exact Original software renderer first.
- Profiling shows `lisa3d` software rasterization is ~`16.2 ms` (~70% of active CPU work) for ~`400` draw commands/frame. If targeting higher Old 3DS frame rates in Phase 3C, intercept completed race scenes via `Engine::on_viewport` and submit geometry to `citro3d` without forking `rd_core`.
