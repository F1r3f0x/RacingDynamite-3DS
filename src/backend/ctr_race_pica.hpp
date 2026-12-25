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

    // Build vertex batches & upload any newly-referenced 256x256 texture pages.
    // Must be called OUTSIDE C3D_FrameBegin(...) so C3D_SyncDisplayTransfer runs
    // synchronously without splitting the GPU command buffer.
    bool prepare_frame(const rd::EngineContext& ctx, bool wide_aspect, bool linear_filter,
                       const rd::enhanced::InterpolationState* interp, double alpha);

    // Draw the prepared 3D scene onto the currently bound top_target.
    // Caller must call C2D_Prepare() afterward before any C2D draws.
    void draw_prepared();

    const PicaRaceStats& last_stats() const noexcept;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace rd::ctr

#endif // RD_CTR_RACE_PICA_HPP
