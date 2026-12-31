#ifndef RD_CTR_BOTTOM_UI_HPP
#define RD_CTR_BOTTOM_UI_HPP

#include "backend/ctr_controls.hpp"
#include "backend/ctr_gpu_wait.hpp"

#include <rd/core/types.hpp>

#include <array>
#include <memory>
#include <string>
#include <vector>

namespace rd::ctr {

enum class BottomUiTab : rd::u8 {
    swap_ui = 0,
    telemetry = 1,
    debug = 2,
    credits = 3,
    cheats,
};

struct BottomUiTelemetry {
    bool is_new_3ds = false;
    bool in_race = false;
    bool paused = false;
    bool splitscreen = false;
    const char* state_label = "Menu";
    rd::i32 menu_page = 0;
    std::array<rd::u32, 7> codes{};

    double fps = 0.0;
    double tick_ms = 0.0;
    double sim_ms = 0.0;
    double rnd_ms = 0.0;
    double lisa_ms = 0.0;
    double hud_ms = 0.0;
    double gpu_conv_ms = 0.0;
    double gpu_sync_ms = 0.0;
    double aud_ms = 0.0;
    float gpu_draw_ms = 0.0f;

    rd::u32 draw_cmds = 0;
    rd::u32 mode_w = 320;
    rd::u32 mode_h = 200;
    rd::u64 linram_free_kib = 0;
    rd::u64 heap_used_kib = 0;
    rd::u64 heap_total_kib = 0;
    rd::u64 vram_free_kib = 0;

    bool wide_aspect = false;
    bool linear_filter = true;
    bool pica_enabled = true;
    bool stereo_active = false;
    bool interp_active = false;
    double pica_build_ms = 0.0;
    rd::u32 pica_tris = 0;
    rd::u32 pica_batches = 0;
    rd::u32 pica_vram_pages = 0;

    bool audio_available = false;
    rd::u32 audio_rate = 0;
    rd::i32 music_tracks = 0;
    rd::i32 music_track = 0;
    bool music_playing = false;
    bool music_hw = false;
    int music_core = -1;
    bool music_muted = false;

    rd::u32 profile_saves = 0;
    std::string net_status; // Active Wi-Fi TCP lobby/session summary (empty when offline)

    // Live race telemetry (valid when in_race == true).
    double speed_phys = 0.0;   // w.physics[0].speed (* 3.6 = km/h)
    double rpm = 0.0;          // r0.rpm (0..100 % of redline)
    rd::i32 gear = 1;          // r0.gear (0=R, 1=1, 2=2)
    rd::i32 lap = 0;
    rd::i32 rank = 0;
    rd::i32 position() const noexcept { return rank > 0 ? rank : 1; }
    double lap_elapsed = 0.0;  // seconds
    double lap_best = 0.0;     // seconds (0 = none)
    double race_elapsed = 0.0; // seconds
    double turbo_charge = 0.0; // 0..100
};

struct BottomUiActions {
    int toggle_cheat = -1;
    bool toggle_aspect = false;
    bool toggle_filter = false;
    bool reset_controls = false;
    bool tab_changed = false;
    bool ui_dirty = false;
};

struct LocalHostRow {
    std::string host_name;
    rd::u8 cur_players = 1u;
    rd::u8 max_players = 8u;
    rd::u8 channel = 0u;
};

struct NetworkDialogUi {
    bool active = false;
    bool local_wireless = false;
    bool join = false;
    bool connecting = false;
    bool scanning = false;
    bool wifi_ok = false;
    int selected_row = 0; // 0=transport, 1=role, 2=ip/rooms, 3=port, 4=start/connect
    int pressed_btn = -1; // 0=local, 1=wifi, 2=host, 3=join, 4=ip, 5=port, 6..8=rooms, 9=cancel, 10=go
    std::string local_ip;
    std::string host_ip;
    rd::u16 port = 31990u;
    std::string room_name;
    std::vector<LocalHostRow> local_hosts;
    int selected_host = 0;
    std::string status;
};

// Hit-test the modal Network Game dialog on the 320x240 bottom touch screen.
// Returns 0=local, 1=wifi, 2=host, 3=join, 4=ip card, 5=port card,
// 6..8=local room rows, 9=cancel, 10=start/connect, or -1.
int network_dialog_hit(rd::u16 x, rd::u16 y, bool local_wireless, bool join) noexcept;

class CtrBottomUi {
  public:
    CtrBottomUi();
    ~CtrBottomUi();

    CtrBottomUi(const CtrBottomUi&) = delete;
    CtrBottomUi& operator=(const CtrBottomUi&) = delete;

    bool init();
    void shutdown();

    BottomUiActions handle_touch(bool down, bool held, rd::u16 x, rd::u16 y, rd::u64 now_ms,
                                 bool in_race);
    // Evaluate with the basic UI state populated, before collecting expensive timing/music data.
    bool needs_debug_stats(const BottomUiTelemetry& t, rd::u64 now_ms) const noexcept;
    void update_telemetry(const BottomUiTelemetry& t, rd::u64 now_ms);
    void set_controls(const CtrControlMap& map) noexcept;
    bool is_remapping() const noexcept;
    CtrAction remapping_action() const noexcept;
    void finish_remap() noexcept;

    BottomUiTab active_tab() const noexcept;
    const char* active_tab_name() const noexcept;
    bool swap_ui_active() const noexcept;

    void mark_dirty() noexcept;
    void show_save_error(rd::u64 now_ms) noexcept;
    void set_network_dialog(const NetworkDialogUi& dlg);
    void clear_network_dialog();
    bool network_dialog_active() const noexcept;
    bool needs_redraw() const noexcept;
    void consume_redraw() noexcept;
    BottomPass race_pass() const noexcept;
    void draw(bool patch_debug = false) const;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace rd::ctr

#endif // RD_CTR_BOTTOM_UI_HPP
