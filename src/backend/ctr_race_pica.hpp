#ifndef RD_CTR_RACE_PICA_HPP
#define RD_CTR_RACE_PICA_HPP

#include <rd/core/context.hpp>
#include <rd/core/types.hpp>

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

    // Build dynamic vertex batches and per-object MVP draw list (plus native PICA200 HUD,
    // circular wipe, and screen corners when draw_hud is true). Writes only to the idle
    // double-buffered dyn_vbo[vbo_idx] and stages skid patches, so it may overlap PICA200
    // rasterization of the previous frame.
    bool prepare_frame(const rd::EngineContext& ctx, bool wide_aspect, bool linear_filter,
                       const rd::enhanced::InterpolationState* interp, double alpha,
                       bool draw_hud = true, bool stereo_active = false);

    // Apply staged skid-ring writes and texture filter updates. Must run after C3D_FrameBegin(...)
    // when the PICA200 is idle.
    void commit_gpu_uploads(bool linear_filter);

    // Draw the prepared 3D scene (and native HUD pass if prepared) onto the bound top_target.
    // eye_slider is 0 in mono, -slider for Left eye, +slider for Right eye; flip_vbo should be
    // true only on the final eye of the frame so both eyes read the same dyn_vbo.
    // Caller must call C2D_Prepare() afterward before any C2D draws.
    void draw_prepared(float eye_slider = 0.0f, bool flip_vbo = true);

    const PicaRaceStats& last_stats() const noexcept;
    void log_last_batches() const;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace rd::ctr

#endif // RD_CTR_RACE_PICA_HPP
