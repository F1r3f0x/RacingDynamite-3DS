#ifndef RD_CTR_AUTOTEST_HPP
#define RD_CTR_AUTOTEST_HPP

#include "backend/ctr_audio.hpp"
#include "backend/ctr_backend.hpp"
#include "backend/ctr_cd_audio.hpp"
#include "backend/ctr_profile.hpp"
#include "backend/ctr_video_c3d.hpp"

#include <rd/core/context.hpp>
#include <rd/core/engine.hpp>
#include <rd/core/hal/network.hpp>
#include <rd/core/types.hpp>

#include <string>
#include <vector>

namespace rd::ctr {

class CtrAutoTest {
  public:
    bool load_if_present(const char* cfg_path = "sdmc:/3ds/RacingDynamite/autotest.cfg");
    void set_hardware_info(bool is_new_3ds) noexcept { is_new_3ds_ = is_new_3ds; }

    bool active() const noexcept { return active_; }
    bool fixed_steps() const noexcept { return active_ && !realtime_; }
    bool debug_tab() const noexcept { return active_ && debug_tab_; }
    bool results_test() const noexcept { return active_ && results_test_; }
    bool net_enabled() const noexcept {
        return active_ && net_role_ != rd::hal::INetworkTransport::Setup::cancelled &&
               !net_endpoint_.empty();
    }
    rd::hal::INetworkTransport::Setup net_role() const noexcept { return net_role_; }
    const std::string& net_endpoint() const noexcept { return net_endpoint_; }
    bool scripted_touch(rd::u16& x, rd::u16& y) const noexcept;
    bool finished() const noexcept { return finished_; }
    const std::string& out_dir() const noexcept { return out_dir_; }
    std::string profile_dir() const { return out_dir_ + "/profile"; }

    void before_tick(const rd::EngineContext& ctx, CtrInput& input);
    void record_race_frame(int steps, bool drew_bottom, rd::u64 now_ms, const CtrAudio& audio);
    void after_tick(rd::Engine& engine, const CtrVideoC3d& video, const CtrAudio& audio,
                    CtrCdAudio& cd_audio, CtrProfile& profile,
                    double tick_ms, double sim_ms, double rnd_ms, double lisa_ms, double hud_ms,
                    double gpu_ms, double gpu_conv_ms, double gpu_sync_ms, double aud_ms,
                    rd::u32 draw_cmds, bool pica_enabled, double pica_build_ms,
                    rd::u32 pica_tris, rd::u32 pica_batches, rd::u64 linear_free_kib);
    void write_failure(const rd::EngineContext& ctx, const CtrVideoC3d& video,
                       const CtrAudio& audio, const CtrCdAudio& cd_audio,
                       const CtrProfile& profile, const std::string& reason);

  private:
    enum class Stage {
        wait_lang,
        intro,
        main_menu,
        menu_touch,
        menu_locks,
        net_enter,
        select_single_race,
        select_car,
        select_track,
        net_lobby,
        wait_race_load,
        race_drive,
        pause,
        check_race,
        results,
        results_live,
        done
    };

    const char* stage_name() const noexcept;
    void queue_tap(rd::u32 button_mask) noexcept;
    void capture_frame(const CtrVideoC3d& video, const char* filename, bool from_top_fb = false);
    void write_report(const rd::EngineContext& ctx, const CtrVideoC3d& video,
                      const CtrAudio& audio, const CtrCdAudio& cd_audio,
                      const CtrProfile& profile, bool passed);

    bool active_ = false;
    bool realtime_ = false;
    bool debug_tab_ = false;
    bool results_test_ = false;
    rd::hal::INetworkTransport::Setup net_role_ = rd::hal::INetworkTransport::Setup::cancelled;
    std::string net_endpoint_;
    bool lobby_captured_ = false;
    int lobby_peer_ticks_ = 0;
    int net_peers_seen_ = 0;
    double pause_elapsed_start_ = -1.0;
    bool network_pause_ticked_ = false;
    std::vector<rd::u8> board_pixels_;
    bool stereo_active_ = false;
    int race_steps_ = 0;
    rd::u64 last_bottom_ms_ = 0;
    rd::u64 max_bottom_gap_ms_ = 0;
    int bottom_draws_ = 0;
    int min_sfx_blocks_ = -1;
    bool finished_ = false;
    bool is_new_3ds_ = false;
    bool capture_enabled_ = true;
    int target_track_ = 0;
    bool car_captured_ = false;
    int target_race_ticks_ = 60;
    int max_ticks_ = 6000;
    std::string out_dir_ = "sdmc:/3ds/RacingDynamite/autotest";

    Stage stage_ = Stage::wait_lang;
    int stage_ticks_ = 0;
    int total_ticks_ = 0;
    int menu_lock_step_ = 0;
    int menu_lock_wait_ = 0;

    // 2-tick press + release tap state.
    rd::u32 tap_mask_ = 0;
    int tap_phase_ = 0; // 0=idle, 1=press, 2=release

    int intro_frames_ = 0;
    bool menu_reached_ = false;
    bool race_reached_ = false;
    int race_ticks_ = 0;
    int rolling_ticks_ = 0;
    bool race_captured_ = false;
    bool pause_reached_ = false;
    bool profile_saved_ = false;
    rd::u64 prev_presents_ = 0;
    double peak_speed_ = 0.0;
    rd::u64 min_linear_free_kib_ = ~rd::u64{0};
    double sum_tick_ms_ = 0.0;
    double max_tick_ms_ = 0.0;
    double race_sum_tick_ms_ = 0.0;
    double race_max_tick_ms_ = 0.0;
    double race_sum_sim_ms_ = 0.0;
    double race_sum_rnd_ms_ = 0.0;
    double race_sum_lisa_ms_ = 0.0;
    double race_sum_hud_ms_ = 0.0;
    double race_sum_gpu_ms_ = 0.0;
    double race_sum_gpu_conv_ms_ = 0.0;
    double race_sum_gpu_sync_ms_ = 0.0;
    double race_sum_aud_ms_ = 0.0;
    double race_max_aud_ms_ = 0.0;
    rd::u64 race_sum_draw_cmds_ = 0;
    bool pica_enabled_ = false;
    double race_sum_pica_ms_ = 0.0;
    rd::u64 race_sum_pica_tris_ = 0;
    rd::u64 race_sum_pica_batches_ = 0;
    std::string error_;
};

} // namespace rd::ctr

#endif // RD_CTR_AUTOTEST_HPP
