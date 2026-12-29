#ifndef RD_CTR_VIDEO_C3D_HPP
#define RD_CTR_VIDEO_C3D_HPP

#include <rd/core/hal/video.hpp>
#include <rd/core/types.hpp>

#include <array>
#include <functional>
#include <memory>
#include <span>

namespace rd::ctr {

struct GpuWait;
enum class BottomPass;

struct HudUpload {
    bool uploaded = false;
    bool allocated = false;
    bool fitted = false;
};

class CtrVideoC3d final : public rd::hal::IVideoOutput {
  public:
    using BottomDrawFn = std::function<void(bool patch)>;

    CtrVideoC3d();
    ~CtrVideoC3d() override;

    CtrVideoC3d(const CtrVideoC3d&) = delete;
    CtrVideoC3d& operator=(const CtrVideoC3d&) = delete;

    bool open();
    void close();
    void on_suspend() noexcept;
    bool wait_idle() noexcept;

    bool set_mode(rd::u32 width, rd::u32 height) override;
    void present(const rd::hal::FrameView& frame) override;
    void set_bottom_drawer(BottomDrawFn fn);
    void set_suppress_present(bool suppress) noexcept;
    void clear_hud_overlay() noexcept;
    // Both run during the synchronized race commit, after GPU work drains.
    void prepare_hud_overlay();
    HudUpload update_hud_overlay(const rd::hal::FrameView& frame, std::span<const rd::u8> panel_lookup,
                                 const std::array<rd::u32, 256>* baked_colors);
    // False means there was no submission. Recover with software rendering
    // unless gpu_hung() is set, in which case all GPU work must stop.
    bool present_pica_race(const std::function<bool()>& prepare_async_fn,
                           const std::function<void()>& commit_sync_fn,
                           const std::function<void(float eye_slider, bool flip_vbo)>& draw_3d_fn,
                           bool draw_hud, BottomPass bottom, bool clear_color,
                           const std::function<void()>& post_submit_fn = {},
                           const std::function<void()>& draw_bottom_hud_fn = {},
                           GpuWait* wait = nullptr);
    void present_ui_only();

    void toggle_aspect() noexcept;
    void toggle_filter() noexcept;
    bool save_last_frame_ppm(const char* path) const;
    bool save_top_framebuffer_ppm(const char* path, bool right_eye = false) const;
    bool save_bottom_framebuffer_ppm(const char* path) const;
    bool capture_framebuffers_to_log(const char* tag) const;
    bool last_frame_has_content() const noexcept;

    bool is_wide() const noexcept;
    bool is_linear() const noexcept;
    bool gpu_hung() const noexcept;
    bool stereo_active() const noexcept;
    rd::u32 mode_width() const noexcept;
    rd::u32 mode_height() const noexcept;
    rd::u64 present_count() const noexcept;
    double last_present_ms() const noexcept;
    double last_conv_ms() const noexcept;
    double last_sync_ms() const noexcept;
    rd::u32 vblank_counter() const noexcept;
    rd::u64 last_submit_ns() const noexcept;
    float last_gpu_draw_ms() const noexcept;
    rd::u32 consume_tear_guards() noexcept;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace rd::ctr

#endif // RD_CTR_VIDEO_C3D_HPP
