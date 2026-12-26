#ifndef RD_CTR_MENU_PICA_HPP
#define RD_CTR_MENU_PICA_HPP

#include <rd/core/context.hpp>
#include <rd/core/types.hpp>

#include <memory>

namespace rd::ctr {

struct PicaMenuStats {
    rd::u32 triangles = 0;
    rd::u32 batches = 0;
    rd::u32 cached_pages = 0;
    rd::u32 vram_pages = 0;
    double cpu_build_ms = 0.0;
};

class CtrMenuRendererPica {
  public:
    CtrMenuRendererPica();
    ~CtrMenuRendererPica();

    CtrMenuRendererPica(const CtrMenuRendererPica&) = delete;
    CtrMenuRendererPica& operator=(const CtrMenuRendererPica&) = delete;

    bool init();
    void shutdown();

    // Release all lazily allocated menu GPU textures and VBOs (call before entering a race
    // so menu and race never contend for VRAM or linear FCRAM).
    void release_resources();

    // Lazily allocate menu VBOs/textures and pre-upload backdrop/car pages into VRAM
    // (with FCRAM fallback). Must be called OUTSIDE C3D_FrameBegin(...).
    bool ensure_ready(const rd::EngineContext& ctx, bool linear_filter);

    // Build the 5-pass menu draw list (backdrop, panel_layer, 2D overlay, 3D cars, wipe).
    // Writes only to the idle double-buffered dyn_vbo[vbo_idx] and flags dirty texture uploads,
    // so it may overlap PICA200 rasterization of the previous frame.
    bool prepare_frame(const rd::EngineContext& ctx, bool wide_aspect, bool linear_filter,
                       bool stereo_active = false);

    // Apply texture filter changes and Morton-swizzle dirty panel_tex / overlay_tex.
    // Must run after C3D_FrameBegin(...) when the PICA200 is idle.
    void commit_gpu_uploads(const rd::EngineContext& ctx, bool linear_filter);

    // Draw the prepared menu passes onto the bound top_target.
    // Caller must call C2D_Prepare() afterward before any C2D draws.
    void draw_prepared(float eye_slider = 0.0f, bool flip_vbo = true);

    const PicaMenuStats& last_stats() const noexcept;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace rd::ctr

#endif // RD_CTR_MENU_PICA_HPP
