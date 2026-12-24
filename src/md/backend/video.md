# Video & Dual-Screen Presentation

Covers `src/backend/ctr_video_c3d.*` and bottom-screen UI.

## Top Screen (`400×240`, `IVideoOutput`)
- Do not write directly to the rotated portrait `gfxGetFramebuffer` in production. Use a `citro3d` (PICA200) textured quad instead so rotation, scaling, aspect ratio, and filtering run on the GPU for free.
- Convert the engine's 8-bit indexed frame plus `Palette256` into a double-buffered linear `RGBA5551` (or `RGB565`) texture (`512×256` for `320×200`, `1024×512` for `640×480`).
- Double-buffer the linear staging texture to avoid tearing or GPU stalls while the CPU writes the next frame.
- Transfer the linear texture into tiled VRAM via `C3D_SyncDisplayTransfer` / `GX_DisplayTransfer`.
- Support aspect toggle (4:3 `320×240` vs full `400×240`) and nearest/linear filter toggle without reconfiguring `rd_core`.

## Bottom Screen (`320×240`)
- Start with `consoleInit(GFX_BOTTOM, ...)` showing FPS, tick/render ms, free heap and linear RAM, active state/track, and missing-asset errors.
- Replace or augment with a `citro2d` touch companion panel and native `swkbd` name entry in later work.

## Future PICA200 3D Escape Hatch
- Keep the exact Original software renderer first.
- If software `lisa3d` rasterization misses frame-rate targets on hardware, intercept completed race scenes via `Engine::on_viewport` and submit geometry to `citro3d`. Do not fork `rd_core` to do this.
