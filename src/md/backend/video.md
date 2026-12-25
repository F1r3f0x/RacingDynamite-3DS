# Video & Dual-Screen Presentation

Covers `src/backend/ctr_video_c3d.*` and bottom-screen UI.

## Top Screen (`400×240`, `IVideoOutput`)
- Do not write directly to the rotated portrait `gfxGetFramebuffer` in production. Use `citro2d` on top of `citro3d` (PICA200) to draw one textured quad so rotation, scaling, aspect ratio, and filtering run on the GPU for free without a custom `.v.pica` shader.
- Convert the engine's 8-bit indexed frame plus `Palette256` into a double-buffered linear `RGB565` staging buffer (`512×256` for `320×200`, `1024×512` for `640×480`, `1024×1024` for `800×600`), flush with `GSPGPU_FlushDataCache`, wait with `C3D_FrameBegin(C3D_FRAME_SYNCDRAW)`, and transfer to tiled VRAM (`GPU_RGB565`) via `C3D_SyncDisplayTransfer` with `GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(1)`.
- Set `Tex3DS_SubTexture` with `top = 1.0f` and `bottom = 1.0f - (float)height / tex_h` (`top > bottom` keeps `Tex3DS_SubTextureRotated()` false). PICA200 tiled textures already map linear row 0 to `v = 1.0`; setting `GX_TRANSFER_FLIP_VERT(1)` flips the frame upside-down and pushes the padding rows to the top of the screen.
- Support live aspect toggle (4:3 `320×240` vs full `400×240`, `SELECT + L`) and linear/nearest filter toggle (`SELECT + R`) without reconfiguring `rd_core`.
- Never call `gfxSwapBuffers()` directly once `citro3d` is active; `C3D_FrameEnd(0)` handles buffer swap.

## Bottom Screen (`320×240`)
- Start with `consoleInit(GFX_BOTTOM, ...)` showing FPS, tick/render ms, free heap and linear RAM, active state/track, and missing-asset errors.
- Replace or augment with a `citro2d` touch companion panel and native `swkbd` name entry in later work.

## Future PICA200 3D Escape Hatch
- Keep the exact Original software renderer first.
- If software `lisa3d` rasterization misses frame-rate targets on hardware, intercept completed race scenes via `Engine::on_viewport` and submit geometry to `citro3d`. Do not fork `rd_core` to do this.
