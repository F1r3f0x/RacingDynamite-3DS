#ifndef RD_CTR_RACE_PICA_HPP
#define RD_CTR_RACE_PICA_HPP

#include <rd/core/context.hpp>
#include <rd/core/types.hpp>

#include <array>
#include <memory>

namespace rd::enhanced {
class InterpolationState;
}

namespace rd::ctr {

struct PicaRaceStats {
    rd::u32 triangles = 0;
    rd::u32 batches = 0;
    rd::u32 cached_pages = 0;
    rd::u32 vram_pages = 0;
    rd::u32 baked_verts = 0;
    rd::u32 op_mask = 0;
    rd::u32 state_mask = 0;
    rd::u32 clipped_tris = 0;
    rd::u32 candidates = 0;
    rd::u32 dyn_blend_tris = 0;
    rd::u32 line_blend_tris = 0;
    rd::u32 nonfinite_verts = 0;
    float min_w = 0.0f;
    float max_abs_ndc = 0.0f;
    float min_z_ndc = 0.0f;
    float max_z_ndc = 0.0f;
    float max_abs_uv = 0.0f;
    double cpu_build_ms = 0.0;
};

class CtrRaceRendererPica {
  public:
    CtrRaceRendererPica();
    ~CtrRaceRendererPica();

    CtrRaceRendererPica(const CtrRaceRendererPica&) = delete;
    CtrRaceRendererPica& operator=(const CtrRaceRendererPica&) = delete;

    bool init();
    void shutdown();
    void release_track_textures();

    // Bake static track/car VBOs and pre-upload textures (including native HUD textures)
    // to VRAM with FCRAM fallback. Must be called OUTSIDE C3D_FrameBegin(...).
    bool ensure_track_ready(const rd::EngineContext& ctx, bool linear_filter);

    // Share the native HUD's fitted .PAN colors only with a matching live overlay.
    const std::array<rd::u32, 256>* panel_colors(const rd::EngineContext& ctx) const noexcept;

    // Build dynamic vertex batches and per-object MVP draw list (plus native PICA200 HUD,
    // circular wipe, and screen corners when draw_hud is true). When hud_on_bottom is true
    // (single-player), race instruments/readouts are emitted into bottom_hud_batches for
    // the 268x240 right pane of the bottom screen while the rally turn sign, start lights,
    // finish panel, notifications, wipe, and corners stay on the top screen.
    bool prepare_frame(const rd::EngineContext& ctx, bool wide_aspect, bool linear_filter,
                       const rd::enhanced::InterpolationState* interp, double alpha,
                       bool draw_hud = true, bool stereo_active = false,
                       bool hud_on_bottom = false);

    // Apply staged skid-ring writes and texture filter updates. Must run after C3D_FrameBegin(...)
    // when the PICA200 is idle.
    void commit_gpu_uploads(bool linear_filter);

    // Draw the prepared 3D scene (and native HUD pass if prepared) onto the bound top_target.
    // eye_slider is 0 in mono, -slider for Left eye, +slider for Right eye; flip_vbo should be
    // true only on the final eye of the frame so both eyes read the same dyn_vbo.
    // Caller must call C2D_Prepare() afterward before any C2D draws.
    void draw_prepared(float eye_slider = 0.0f, bool flip_vbo = true);

    // Draw the prepared bottom-screen native PICA200 HUD onto the bound bottom_target
    // (320x240, right pane x=52..320). Call after C2D_Flush() + C3D_FrameSplit(0).
    void draw_bottom_hud();
    bool has_bottom_hud() const noexcept;

    const PicaRaceStats& last_stats() const noexcept;
    void log_last_batches() const;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace rd::ctr

#endif // RD_CTR_RACE_PICA_HPP
