# Video & Dual-Screen Presentation

Covers `src/backend/ctr_video_c3d.*` and `src/backend/ctr_bottom_ui.*`.

## Top Screen (`400×240`, `IVideoOutput`)
- Do not write directly to the rotated portrait `gfxGetFramebuffer` in production. Use `citro2d` on top of `citro3d` (PICA200) to draw one textured quad so rotation, scaling, aspect ratio, and filtering run on the GPU for free without a custom `.v.pica` shader.
- Convert the engine's 8-bit indexed frame plus `Palette256` into a double-buffered linear `RGB565` staging buffer (`512×256` for `320×200`, `1024×512` for `640×480`, `1024×1024` for `800×600`):
  - Cache `last_palette` / `pal565[256]` and rebuild only when `Palette256` bytes actually change.
  - Pack 4 pixels per iteration into two aligned `uint32_t` stores when `width` is a multiple of 4 (`320×200`, `640×480`, `800×600`).
  - Keep both staging buffers zero-initialized and flush/`C3D_SyncDisplayTransfer` the full power-of-2 `(tex_w, tex_h)` texture on software presents (avoiding partial-height transfer clears inside `set_mode()`).
  - Wait for the GPU queue (`wait_gpu_idle()` via `C3D_FrameBegin(0)`/`C3D_FrameEnd(0)`) before freeing `tex`, `staging`, `hud_tex`, cached track pages, or VBOs so real PICA200 hardware never reads freed VRAM/FCRAM.
  - Reset `C2D_Prepare()`, `C3D_AlphaTest(false, GPU_ALWAYS, 0)`, and standard `C3D_AlphaBlend(GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA)` defensively at the start of `draw_top_and_bottom()` so no PICA200 3D state can leak into menu, pause, or bottom-screen frames.
  - Clear `hud_has_data` via `clear_hud_overlay()` when leaving a race so stale HUD data never flashes on the next race's first frame.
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

## PICA200 Hardware 3D Race Renderer (`src/backend/ctr_race_pica.*` + `src/shaders/race3d.v.pica`)
- Active by default during races (live toggleable to Software `lisa3d` via the bottom-screen **RENDER** button).
- Uses a 5-instruction clip-space `.v.pica` vertex shader (`race3d.v.pica`, assembled via `ctr_add_shader_library` + `dkp_add_embedded_binary_library` into `rd_pica_race3d_vsh_shbin.h`) with a `tintClr` uniform for zero-cost hardware fade-in/fade-out.
- **Zero-cost software raster skip**: during active PICA200 races, `main.cpp` clears `ctx->lisa.camera.render_pass_options[1,2,6,7] = 0` (`Lisa = 0.01 ms`), clears `primary_surface.pixels` to palette index `0` in `engine.on_viewport` right before `rd_core::draw_hud()`, suppresses `CtrVideoC3d::present()` completely (`return;` when `suppress_present`), and uploads only the transparent-keyed `GPU_RGBA5551` HUD overlay (`CtrVideoC3d::update_hud_overlay`) **once** per frame after sim steps complete (preventing double-buffer clobbering of the active GPU HUD texture).
- **CPU 8×8 Morton swizzle (zero `GX_DisplayTransfer` during races)**: calling `C3D_SyncDisplayTransfer` outside `C3D_FrameBegin` while the previous frame is still draining can deadlock `gxCmdQueueStop` + `gspWaitForEvent(PPF)` on real 3DS hardware. Both `CtrRaceRendererPica`'s `256×256` page cache (`GPU_RGBA5551` opaque+cutout, `GPU_RGBA4` `.SHD`/`.PAN` LUT) and `CtrVideoC3d`'s double-buffered `hud_tex[2]` live in linear FCRAM, are swizzled directly on the CPU using `kMortonLut[64]`, and flushed with `GSPGPU_FlushDataCache`. Pages are stored by integer `page_id` (no dangling `C3D_Tex*` on vector growth) with O(1) last-page hit.
- **Visibility & distance culling + direct mesh reads**: applies Ignition's `visibility_region` (`obj.binding.option_c`), fast XZ AABB distance reject (`11,000` units), `kLisaFarW = 24,000` (8× better Z precision), and raw little-endian pointer reads instead of `BinaryReader` in the per-vertex/polygon loop.
- **Hybrid Z-buffer + per-page batching**:
  - Pass 1: Sky quad (`DepthTest(false)` so depth stays cleared to `0` = far).
  - Pass 2: Solid opaque + per-page `opaque_bins` + per-page `cutout_bins` with hardware Z-buffer (`C3D_DepthTest(true, GPU_GREATER, GPU_WRITE_ALL)` and PICA200 depth `pica_z = 0.5 * (gl_z - w) - z_bias * w`, mapping `near -> -1.0 -> depth 1.0` and `far -> 0.0 -> depth 0.0`), cutting ~1,910 tris into ~29 draw calls.
  - Pass 3: Translucent/blended geometry (car shadows, tiremarks, smoke, sparks, billboards) depth-tested (`GPU_WRITE_COLOR`) and painter-sorted in 1024 buckets using hardware `GPU_ONE, GPU_SRC_ALPHA` LUT blending.
- **citro2d interop**: `CtrVideoC3d::open()` allocates a `1 MiB` command buffer (`C3D_DEFAULT_CMDBUF_SIZE * 4`). `CtrRaceRendererPica::draw_prepared()` explicitly restores `C3D_AlphaBlend(GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA)` before `C2D_Prepare()` (since `C2D_Prepare()` does not reset blend state), and `present_pica_race()` disables depth testing around the HUD quad so the HUD always composites over near 3D geometry.
- Supports both 4:3 (`320×240`) and true Hor+ widescreen (`400×240`) plus 2-player split-screen viewports.
