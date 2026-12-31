#include "backend/ctr_bottom_ui.hpp"
#include "backend/ctr_gpu_queue.hpp"

#include "rd_ui_icon_t3x.h"
#include "rd_ui_logo_t3x.h"

#include <3ds.h>
#include <citro2d.h>

#include <algorithm>
#include <array>
#include <bitset>
#include <cmath>
#include <cstdio>
#include <cstring>

#ifndef RD_GIT_COMMIT
#define RD_GIT_COMMIT "unknown"
#endif

namespace rd::ctr {
namespace {

struct Rect {
    float x, y, w, h;
    bool contains(rd::u16 px, rd::u16 py) const noexcept {
        return static_cast<float>(px) >= x && static_cast<float>(px) < x + w &&
               static_cast<float>(py) >= y && static_cast<float>(py) < y + h;
    }
};

// Left icon rail: 4 stacked 44x52 buttons inside x = 0..52, y = 0..240.
constexpr float kRailWidth = 52.0f;
constexpr std::array<Rect, 4> kRailBtns = {{
    {4.0f, 6.0f, 44.0f, 52.0f},   // 0: Cheats in menus, Swap UI in races
    {4.0f, 64.0f, 44.0f, 52.0f},  // 1: Telemetry
    {4.0f, 122.0f, 44.0f, 52.0f}, // 2: Debug settings
    {4.0f, 180.0f, 44.0f, 52.0f}, // 3: Credits
}};

constexpr BottomUiTab rail_tab(int index, bool in_race) {
    if (index == 0 && !in_race) return BottomUiTab::cheats;
    return static_cast<BottomUiTab>(index);
}

// MenuState::codes order. The entire row, including its code, is tappable.
struct CheatLabel {
    const char* code;
    const char* effect;
};
constexpr std::array<CheatLabel, 7> kCheats = {{
    {"BANARNE", "Tall cars"},
    {"SURMULE", "All tracks"},
    {"SLASKTRATT", "All cars"},
    {"FILMJOLK", "Wave camera"},
    {"SKUNK", "Wheels only"},
    {"SVINPOLE", "Low camera"},
    {"STRINGS", "Flat opponents"},
}};

constexpr Rect cheat_row(std::size_t index) {
    return {58.0f, 30.0f + 30.0f * static_cast<float>(index), 256.0f, 26.0f};
}

// Debug pane footer buttons (x = 52..320, y = 198..234).
constexpr std::array<Rect, 3> kDebugFooterBtns = {{
    {58.0f, 198.0f, 82.0f, 36.0f},  // 0: Aspect (Hor+ / 4:3)
    {145.0f, 198.0f, 82.0f, 36.0f}, // 1: Filter (Linear / Nearest)
    {232.0f, 198.0f, 82.0f, 36.0f}, // 2: Controls (Remap / Stats)
}};

// Interactive 2x3 action remap tiles + RESET button inside Debug pane (x = 58..314, y = 32..190).
constexpr std::array<Rect, 6> kRemapTiles = {{
    {58.0f, 36.0f, 125.0f, 34.0f},  // 0: Accelerate
    {189.0f, 36.0f, 125.0f, 34.0f}, // 1: Brake
    {58.0f, 76.0f, 125.0f, 34.0f},  // 2: Turbo
    {189.0f, 76.0f, 125.0f, 34.0f}, // 3: Look Back
    {58.0f, 116.0f, 125.0f, 34.0f}, // 4: Shift Up
    {189.0f, 116.0f, 125.0f, 34.0f}, // 5: Shift Down
}};
constexpr Rect kResetBtn{246.0f, 160.0f, 68.0f, 24.0f};

// Full-width modal Network Game setup dialog buttons (320x240).
constexpr std::array<Rect, 11> kNetDlgBtns = {{
    {14.0f, 28.0f, 142.0f, 24.0f},  // 0: LOCAL WIRELESS
    {164.0f, 28.0f, 142.0f, 24.0f}, // 1: WI-FI LAN
    {14.0f, 58.0f, 142.0f, 24.0f},  // 2: HOST GAME
    {164.0f, 58.0f, 142.0f, 24.0f}, // 3: JOIN GAME
    {14.0f, 88.0f, 292.0f, 38.0f},  // 4: Wi-Fi IP card
    {14.0f, 132.0f, 292.0f, 36.0f}, // 5: Wi-Fi TCP Port card
    {14.0f, 88.0f, 292.0f, 25.0f},  // 6: Local Wireless room 0
    {14.0f, 115.0f, 292.0f, 25.0f}, // 7: Local Wireless room 1
    {14.0f, 142.0f, 292.0f, 25.0f}, // 8: Local Wireless room 2
    {14.0f, 196.0f, 142.0f, 34.0f}, // 9: CANCEL
    {164.0f, 196.0f, 142.0f, 34.0f},// 10: START HOST / CONNECT / JOIN ROOM
}};

void draw_framed_box(float x, float y, float w, float h, ::u32 bg, ::u32 border) {
    C2D_DrawRectSolid(x, y, 0.0f, w, h, border);
    C2D_DrawRectSolid(x + 1.0f, y + 1.0f, 0.1f, w - 2.0f, h - 2.0f, bg);
}

void format_lap_time(char* out, std::size_t out_size, double seconds) {
    if (seconds <= 0.0 || !std::isfinite(seconds)) {
        std::snprintf(out, out_size, "--:--.--");
        return;
    }
    const int total_cs = static_cast<int>(std::floor(seconds * 100.0 + 0.5));
    const int mins = total_cs / 6000;
    const int secs = (total_cs / 100) % 60;
    const int cs = total_cs % 100;
    std::snprintf(out, out_size, "%02d:%02d.%02d", mins, secs, cs);
}

const char* gear_label(rd::i32 gear) noexcept {
    if (gear <= 0) return "R";
    if (gear == 1) return "1";
    if (gear == 2) return "2";
    return "3";
}

// Vector icons drawn with citro2d primitives inside each 44x52 rail button.
void draw_icon_cheats(float cx, float cy, ::u32 col) {
    // Five-point star.
    C2D_DrawTriangle(cx, cy - 13, col, cx - 8, cy + 11, col, cx + 3, cy + 3, col, 0.3f);
    C2D_DrawTriangle(cx, cy - 13, col, cx + 8, cy + 11, col, cx - 3, cy + 3, col, 0.3f);
    C2D_DrawTriangle(cx - 13, cy - 4, col, cx + 13, cy - 4, col, cx, cy + 6, col, 0.3f);
}

void draw_icon_swap_ui(float cx, float cy, ::u32 col, ::u32 bg) {
    // Top screen mini frame.
    C2D_DrawRectSolid(cx - 11.0f, cy - 12.0f, 0.3f, 22.0f, 9.0f, col);
    C2D_DrawRectSolid(cx - 9.0f, cy - 10.0f, 0.35f, 18.0f, 5.0f, bg);
    // Bottom screen mini frame (filled accent).
    C2D_DrawRectSolid(cx - 9.0f, cy + 3.0f, 0.3f, 18.0f, 9.0f, col);
    // Up/down swap triangles between screens.
    C2D_DrawTriangle(cx - 4.0f, cy - 1.0f, col, cx - 7.0f, cy + 2.0f, col, cx - 1.0f, cy + 2.0f, col,
                     0.4f);
    C2D_DrawTriangle(cx + 4.0f, cy + 2.0f, col, cx + 1.0f, cy - 1.0f, col, cx + 7.0f, cy - 1.0f, col,
                     0.4f);
}

void draw_icon_telemetry(float cx, float cy, ::u32 col, ::u32 bg) {
    // Outer dial ring (half-gauge look).
    C2D_DrawCircleSolid(cx, cy + 2.0f, 0.3f, 11.0f, col);
    C2D_DrawCircleSolid(cx, cy + 2.0f, 0.35f, 8.5f, bg);
    // Cut bottom chord to make a gauge arc.
    C2D_DrawRectSolid(cx - 12.0f, cy + 6.0f, 0.38f, 24.0f, 8.0f, bg);
    // Needle pointing to ~2 o'clock.
    C2D_DrawLine(cx, cy + 2.0f, col, cx + 7.0f, cy - 5.0f, col, 2.0f, 0.45f);
    C2D_DrawCircleSolid(cx, cy + 2.0f, 0.48f, 2.4f, col);
}

void draw_icon_debug(float cx, float cy, ::u32 col) {
    // 3 horizontal sliders with knobs.
    const float ys[3] = {cy - 7.0f, cy, cy + 7.0f};
    const float kx[3] = {cx - 4.0f, cx + 5.0f, cx - 1.0f};
    for (int i = 0; i < 3; ++i) {
        C2D_DrawRectSolid(cx - 10.0f, ys[i] - 1.0f, 0.3f, 20.0f, 2.0f, col);
        C2D_DrawRectSolid(kx[i] - 2.0f, ys[i] - 3.0f, 0.4f, 4.0f, 6.0f, col);
    }
}

void draw_icon_credits(float cx, float cy, ::u32 col, ::u32 bg) {
    // Info circle with "i" inside.
    C2D_DrawCircleSolid(cx, cy, 0.3f, 10.5f, col);
    C2D_DrawCircleSolid(cx, cy, 0.35f, 8.5f, bg);
    C2D_DrawRectSolid(cx - 1.5f, cy - 5.5f, 0.4f, 3.0f, 2.5f, col);
    C2D_DrawRectSolid(cx - 1.5f, cy - 1.5f, 0.4f, 3.0f, 7.0f, col);
}

} // namespace

struct CtrBottomUi::Impl {
    static constexpr std::size_t kTextCapacity = 4096;
    bool initialized = false;
    C2D_TextBuf text_buf = nullptr;

    C2D_SpriteSheet icon_sheet = nullptr;
    C2D_Image icon_img{};
    bool has_icon = false;

    C2D_SpriteSheet logo_sheet = nullptr;
    C2D_Image logo_img{};
    bool has_logo = false;

    BottomUiTab active_tab = BottomUiTab::credits;
    BottomUiTab race_layout = BottomUiTab::telemetry;
    BottomUiTelemetry telemetry{};
    CtrControlMap controls{};
    bool show_controls = false;
    int remapping_action = -1; // -1 = none, 0..5 = CtrAction

    int pressed_rail = -1;
    int pressed_cheat = -1;
    int pressed_footer = -1;
    int pressed_tile = -1; // 0..5 = remap tile, 6 = reset button

    rd::u64 last_refresh_ms = 0;
    rd::u64 save_warning_until = 0;
    C2D_Text save_warning{};
    bool dirty = true;
    int redraw_frames = 2;

    // Cached Telemetry display snapshot so unchanged frames skip rebuild_text() + redraw.
    bool has_tel_snapshot = false;
    int last_tel_kmh = -1;
    int last_tel_rpm_val = -1;
    int last_tel_rpm_seg = -1;
    rd::i32 last_tel_gear = -99;
    rd::i32 last_tel_pos = -1;
    rd::i32 last_tel_lap = -1;
    int last_tel_lap_cs = -1;
    int last_tel_best_cs = -1;
    int last_tel_total_cs = -1;
    int last_tel_turbo_pct = -1;

    // Rail micro-labels.
    std::array<C2D_Text, 4> rail_labels{};

    // Right pane header.
    C2D_Text hdr_title{};
    C2D_Text hdr_right{};
    C2D_Text hdr_badge{};

    std::array<C2D_Text, kCheats.size()> cheat_names{};
    std::array<C2D_Text, kCheats.size()> cheat_effects{};

    // Swap UI idle text.
    C2D_Text swap_title{};
    C2D_Text swap_sub1{};
    C2D_Text swap_sub2{};

    // Telemetry pane text.
    C2D_Text tel_speed_val{};
    C2D_Text tel_speed_unit{};
    C2D_Text tel_gear_lbl{};
    C2D_Text tel_gear_val{};
    C2D_Text tel_rpm_lbl{};
    C2D_Text tel_rpm_val{};
    C2D_Text tel_lap_lbl{};
    C2D_Text tel_lap_val{};
    C2D_Text tel_best_lbl{};
    C2D_Text tel_best_val{};
    C2D_Text tel_total_lbl{};
    C2D_Text tel_total_val{};
    C2D_Text tel_turbo_lbl{};

    // Debug pane text.
    static constexpr std::size_t kDebugLines = 9;
    static constexpr std::size_t kFpsRow = kDebugLines;
    static constexpr std::size_t kLineBytes = 96;
    static constexpr float kFpsScale = 0.42f;
    static constexpr float kDebugScale = 0.38f;
    std::array<std::array<char, kLineBytes>, kDebugLines + 1> debug_strings{};
    std::bitset<kDebugLines + 1> debug_changes{};
    bool patch_debug = false;
    std::array<C2D_Text, kDebugLines> debug_lines{};
    std::array<::u32, kDebugLines> debug_colors{};
    std::size_t debug_line_count = 0;
    std::array<C2D_Text, 3> footer_title{};
    std::array<C2D_Text, 3> footer_sub{};
    std::array<C2D_Text, 6> remap_labels{};
    std::array<C2D_Text, 6> remap_values{};
    C2D_Text remap_hint{};
    C2D_Text remap_reset{};

    // Credits pane text.
    C2D_Text cred_name{};
    C2D_Text cred_sub{};
    C2D_Text cred_author{};
    C2D_Text cred_web{};
    C2D_Text cred_gh_lbl{};
    C2D_Text cred_gh_url{};
    C2D_Text cred_build{};
    C2D_Text cred_thx_hdr{};
    C2D_Text cred_thx1{};
    C2D_Text cred_thx2{};
    C2D_Text cred_thx3{};
    C2D_Text cred_thx4{};

    // Network lobby status banner & modal Network Game setup dialog.
    C2D_Text net_banner_text{};
    NetworkDialogUi net_dialog{};
    C2D_Text net_hdr_title{};
    C2D_Text net_hdr_badge{};
    C2D_Text net_local_lbl{};
    C2D_Text net_wifi_lbl{};
    C2D_Text net_host_lbl{};
    C2D_Text net_join_lbl{};
    C2D_Text net_ip_lbl{};
    C2D_Text net_ip_val{};
    C2D_Text net_ip_hint{};
    C2D_Text net_port_lbl{};
    C2D_Text net_port_val{};
    C2D_Text net_port_hint{};
    C2D_Text net_local_info1{};
    C2D_Text net_local_info2{};
    C2D_Text net_local_info3{};
    C2D_Text net_local_empty{};
    std::array<C2D_Text, 3> net_room_name{};
    std::array<C2D_Text, 3> net_room_meta{};
    C2D_Text net_status_txt{};
    C2D_Text net_cancel_lbl{};
    C2D_Text net_go_lbl{};

    void parse_text(C2D_Text& out, const char* str) {
        C2D_TextParse(&out, text_buf, str ? str : "");
        C2D_TextOptimize(&out);
    }

    bool state_changed(const BottomUiTelemetry& t) const noexcept {
        return telemetry.in_race != t.in_race || telemetry.paused != t.paused ||
               telemetry.splitscreen != t.splitscreen || telemetry.wide_aspect != t.wide_aspect ||
               telemetry.linear_filter != t.linear_filter || telemetry.stereo_active != t.stereo_active ||
               telemetry.interp_active != t.interp_active || telemetry.menu_page != t.menu_page ||
               telemetry.net_status != t.net_status ||
               (active_tab == BottomUiTab::cheats && telemetry.codes != t.codes) ||
               (active_tab == BottomUiTab::debug && telemetry.state_label != t.state_label);
    }

    void rebuild_network_dialog_text() {
        if (!text_buf) return;
        C2D_TextBufClear(text_buf);
        parse_text(net_hdr_title, "NETWORK GAME");
        if (net_dialog.local_wireless) {
            parse_text(net_hdr_badge, "3DS AD-HOC");
        } else if (!net_dialog.local_ip.empty()) {
            parse_text(net_hdr_badge, net_dialog.local_ip.c_str());
        } else {
            parse_text(net_hdr_badge, net_dialog.wifi_ok ? "WI-FI ON" : "NO WI-FI");
        }
        parse_text(net_local_lbl, "LOCAL WIRELESS");
        parse_text(net_wifi_lbl, "WI-FI LAN");
        parse_text(net_host_lbl, "HOST GAME");
        parse_text(net_join_lbl, "JOIN GAME");

        if (net_dialog.local_wireless) {
            if (!net_dialog.join) {
                char line1[64]{};
                std::snprintf(line1, sizeof(line1), "ROOM: %s",
                              net_dialog.room_name.empty() ? "3DS HOST" : net_dialog.room_name.c_str());
                parse_text(net_local_info1, line1);
                parse_text(net_local_info2, "3DS <-> 3DS DIRECT (NO ROUTER, UP TO 8)");
                parse_text(net_local_info3, "PAUSES WI-FI WHILE LOCAL SESSION IS ACTIVE");
            } else if (net_dialog.local_hosts.empty()) {
                parse_text(net_local_empty,
                           net_dialog.scanning ? "SCANNING NEARBY 3DS CONSOLES..."
                                               : "NO NEARBY HOSTS FOUND (PRESS Y TO RESCAN)");
            } else {
                const std::size_t count = std::min<std::size_t>(net_dialog.local_hosts.size(), 3u);
                for (std::size_t i = 0; i < count; ++i) {
                    const auto& h = net_dialog.local_hosts[i];
                    parse_text(net_room_name[i],
                               h.host_name.empty() ? "3DS HOST" : h.host_name.c_str());
                    char meta[32]{};
                    if (h.channel > 0u) {
                        std::snprintf(meta, sizeof(meta), "%u/%u  CH %u",
                                      static_cast<unsigned>(h.cur_players),
                                      static_cast<unsigned>(h.max_players),
                                      static_cast<unsigned>(h.channel));
                    } else {
                        std::snprintf(meta, sizeof(meta), "%u/%u",
                                      static_cast<unsigned>(h.cur_players),
                                      static_cast<unsigned>(h.max_players));
                    }
                    parse_text(net_room_meta[i], meta);
                }
            }
        } else {
            if (net_dialog.join) {
                parse_text(net_ip_lbl, "HOST IPV4 ADDRESS");
                parse_text(net_ip_val, net_dialog.host_ip.empty() ? "192.168.1.100"
                                                                  : net_dialog.host_ip.c_str());
                parse_text(net_ip_hint, "TAP OR PRESS A TO EDIT");
            } else {
                parse_text(net_ip_lbl, "THIS 3DS LAN ADDRESS");
                parse_text(net_ip_val, net_dialog.local_ip.empty() ? "0.0.0.0 (ANY)"
                                                                   : net_dialog.local_ip.c_str());
                parse_text(net_ip_hint, "3DS & PC CROSS-PLAY");
            }
            parse_text(net_port_lbl, "TCP PORT");
            char port_buf[16]{};
            std::snprintf(port_buf, sizeof(port_buf), "%u", static_cast<unsigned>(net_dialog.port));
            parse_text(net_port_val, port_buf);
            parse_text(net_port_hint, "TAP OR PRESS A (PC: 31990)");
        }

        if (net_dialog.connecting) {
            parse_text(net_status_txt, "CONNECTING... PRESS B TO CANCEL");
        } else if (net_dialog.scanning) {
            parse_text(net_status_txt, "SCANNING FOR NEARBY 3DS HOSTS...");
        } else if (!net_dialog.status.empty()) {
            parse_text(net_status_txt, net_dialog.status.c_str());
        } else if (net_dialog.local_wireless && net_dialog.join) {
            parse_text(net_status_txt, "U/D: SELECT   Y: RESCAN   A: JOIN   B: BACK");
        } else {
            parse_text(net_status_txt, "L/R: TOGGLE   U/D: ROW   A: OK   B: BACK");
        }
        parse_text(net_cancel_lbl, "CANCEL (B)");
        if (net_dialog.local_wireless && net_dialog.join) {
            parse_text(net_go_lbl, net_dialog.local_hosts.empty() ? "RESCAN (A)" : "JOIN ROOM (A)");
        } else {
            parse_text(net_go_lbl, net_dialog.join ? "CONNECT (A)" : "START HOST (A)");
        }
        dirty = false;
        redraw_frames = 2;
    }

    void rebuild_text(bool incremental_debug = false) {
        if (!text_buf) return;
        if (net_dialog.active) {
            rebuild_network_dialog_text();
            return;
        }
        // C2D text references the shared glyph buffer. Append changed rows until
        // a worst-case update might not fit, then reparse the complete panel.
        constexpr auto kMaxUpdate = (kDebugLines + 1) * kLineBytes;
        const bool append = incremental_debug &&
                            C2D_TextBufGetNumGlyphs(text_buf) + kMaxUpdate <= kTextCapacity;
        if (!append) {
            C2D_TextBufClear(text_buf);
            if (save_warning_until) parse_text(save_warning, "Save failed. Check the SD card.");
            if (!telemetry.net_status.empty() && !telemetry.in_race) {
                parse_text(net_banner_text, telemetry.net_status.c_str());
            }
            parse_text(rail_labels[0], telemetry.in_race ? "HUD" : "CHEATS");
            parse_text(rail_labels[1], "CAR");
            parse_text(rail_labels[2], "DBG");
            parse_text(rail_labels[3], "INFO");
        }

        const ::u32 col_white = C2D_Color32(236, 240, 248, 255);
        const ::u32 col_muted = C2D_Color32(154, 170, 196, 255);
        const ::u32 col_cyan = C2D_Color32(94, 212, 245, 255);
        const ::u32 col_amber = C2D_Color32(252, 186, 68, 255);
        const ::u32 col_green = C2D_Color32(110, 224, 146, 255);

        char buf[kLineBytes]{};

        switch (active_tab) {
            case BottomUiTab::cheats: {
                parse_text(hdr_title, "CHEATS");
                int enabled = 0;
                for (std::size_t i = 0; i < kCheats.size(); ++i) {
                    parse_text(cheat_names[i], kCheats[i].code);
                    parse_text(cheat_effects[i], kCheats[i].effect);
                    if (telemetry.codes[i]) ++enabled;
                }
                std::snprintf(buf, sizeof(buf), "%d ACTIVE", enabled);
                parse_text(hdr_right, buf);
                break;
            }

            case BottomUiTab::swap_ui: {
                if (telemetry.splitscreen) {
                    parse_text(swap_title, "SPLIT-SCREEN MODE");
                    parse_text(swap_sub1, "HUD stays on top screen in 2P");
                    parse_text(swap_sub2, "Single-player moves HUD here");
                } else {
                    parse_text(swap_title, "SWAP UI ACTIVE");
                    parse_text(swap_sub1, "Race HUD moves here during racing");
                    parse_text(swap_sub2, "Rally turn sign stays on top screen");
                }
                break;
            }

            case BottomUiTab::telemetry: {
                parse_text(hdr_title, "CAR TELEMETRY");
                if (telemetry.in_race) {
                    const int pos = telemetry.position();
                    const int lap = std::max<int>(1, telemetry.lap + 1);
                    std::snprintf(buf, sizeof(buf), "POS #%d   LAP %d", pos, lap);
                    parse_text(hdr_right, buf);

                    const int kmh =
                        static_cast<int>(std::lround(std::abs(telemetry.speed_phys) * 3.6));
                    std::snprintf(buf, sizeof(buf), "%d", kmh);
                    parse_text(tel_speed_val, buf);
                    parse_text(tel_speed_unit, "km/h");

                    parse_text(tel_gear_lbl, "GEAR");
                    parse_text(tel_gear_val, gear_label(telemetry.gear));

                    const double rpm_pct = std::clamp(telemetry.rpm, 0.0, 100.0);
                    const int rpm_val = static_cast<int>(std::lround(rpm_pct * 80.0));
                    parse_text(tel_rpm_lbl, "RPM");
                    std::snprintf(buf, sizeof(buf), "%4d", rpm_val);
                    parse_text(tel_rpm_val, buf);

                    parse_text(tel_lap_lbl, "LAP");
                    format_lap_time(buf, sizeof(buf), telemetry.lap_elapsed);
                    parse_text(tel_lap_val, buf);

                    parse_text(tel_best_lbl, "BEST");
                    format_lap_time(buf, sizeof(buf), telemetry.lap_best);
                    parse_text(tel_best_val, buf);

                    parse_text(tel_total_lbl, "TOTAL");
                    format_lap_time(buf, sizeof(buf), telemetry.race_elapsed);
                    parse_text(tel_total_val, buf);

                    parse_text(tel_turbo_lbl, "TURBO");
                }
                break;
            }

            case BottomUiTab::debug: {
                if (!append) {
                    parse_text(hdr_title, show_controls ? "CONTROLS REMAP" : "DEBUG SETTINGS");
                    parse_text(hdr_badge, telemetry.is_new_3ds ? "N3DS" : "O3DS");
                    parse_text(footer_title[0], "ASPECT");
                    parse_text(footer_sub[0], telemetry.wide_aspect ? "Hor+" : "4:3");
                    parse_text(footer_title[1], "FILTER");
                    parse_text(footer_sub[1], telemetry.linear_filter ? "Linear" : "Near");
                    parse_text(footer_title[2], "CONTROLS");
                    parse_text(footer_sub[2], show_controls ? "Stats" : "Remap");
                }

                debug_changes.reset();
                auto parse_row = [&](std::size_t row, C2D_Text& text) {
                    auto& cached = debug_strings[row];
                    const float old_width = text.width;
                    if (std::strcmp(cached.data(), buf) != 0) {
                        debug_changes[row] = true;
                        std::memcpy(cached.data(), buf, sizeof(buf));
                    }
                    if (!append || debug_changes[row]) parse_text(text, buf);
                    if (incremental_debug && debug_changes[row]) {
                        // Oversized readings can extend beyond the patch rectangle.
                        const float width = std::max(old_width, text.width);
                        if (row == kFpsRow ? width * kFpsScale > 74.0f : width * kDebugScale > 249.0f)
                            incremental_debug = false;
                    }
                };
                std::snprintf(buf, sizeof(buf), "%4.1f FPS", telemetry.fps);
                parse_row(kFpsRow, hdr_right);

                debug_line_count = 0;
                auto push_line = [&](::u32 color) {
                    if (debug_line_count >= kDebugLines) return;
                    parse_row(debug_line_count, debug_lines[debug_line_count]);
                    debug_colors[debug_line_count] = color;
                    ++debug_line_count;
                };

                if (show_controls) {
                    for (std::size_t i = 0; i < 6; ++i) {
                        const auto action = static_cast<CtrAction>(i);
                        parse_text(remap_labels[i], ctr_action_name(action));
                        if (remapping_action == static_cast<int>(i)) {
                            parse_text(remap_values[i], "PRESS...");
                        } else {
                            parse_text(remap_values[i],
                                       ctr_button_name(controls.button_for(action)));
                        }
                    }
                    if (remapping_action >= 0) {
                        parse_text(remap_hint, "Press A/B/X/Y/L/R/ZL/ZR");
                    } else {
                        parse_text(remap_hint, "Tap action to remap");
                    }
                    parse_text(remap_reset, "RESET");
                } else {
                    std::snprintf(buf, sizeof(buf), "Commit: %s | %s", RD_GIT_COMMIT, __DATE__);
                    push_line(col_amber);

                    std::snprintf(buf, sizeof(buf), "Built: %s | %s | Interp %s", __TIME__,
                                  telemetry.stereo_active ? "3D" : "2D",
                                  telemetry.interp_active ? "On" : "Off");
                    push_line(col_muted);

                    std::snprintf(buf, sizeof(buf), "State: %s (p%ld) | %lux%lu",
                                  telemetry.state_label ? telemetry.state_label : "Menu",
                                  static_cast<long>(telemetry.menu_page),
                                  static_cast<unsigned long>(telemetry.mode_w),
                                  static_cast<unsigned long>(telemetry.mode_h));
                    push_line(col_white);

                    std::snprintf(buf, sizeof(buf), "Tick %4.1f | S %3.1f  R %4.1f  A %3.1f",
                                  telemetry.tick_ms, telemetry.sim_ms, telemetry.rnd_ms,
                                  telemetry.aud_ms);
                    push_line(col_white);

                    std::snprintf(buf, sizeof(buf), "PICA %3.1fms | GPU %4.1fms | %lut/%lub",
                                  telemetry.pica_build_ms,
                                  static_cast<double>(telemetry.gpu_draw_ms),
                                  static_cast<unsigned long>(telemetry.pica_tris),
                                  static_cast<unsigned long>(telemetry.pica_batches));
                    push_line(col_cyan);

                    std::snprintf(buf, sizeof(buf), "VRAM pg:%lu | Conv %3.1f Sync %4.1f",
                                  static_cast<unsigned long>(telemetry.pica_vram_pages),
                                  telemetry.gpu_conv_ms, telemetry.gpu_sync_ms);
                    push_line(col_cyan);

                    char aud_part[24]{};
                    if (telemetry.audio_available) {
                        std::snprintf(aud_part, sizeof(aud_part), "%.1fkHz",
                                      static_cast<double>(telemetry.audio_rate) / 1000.0);
                    } else {
                        std::snprintf(aud_part, sizeof(aud_part), "Silent");
                    }
                    char mus_part[24]{};
                    if (telemetry.music_tracks <= 0) {
                        std::snprintf(mus_part, sizeof(mus_part), "None");
                    } else if (telemetry.music_muted) {
                        std::snprintf(mus_part, sizeof(mus_part), "Muted");
                    } else if (telemetry.music_playing) {
                        std::snprintf(mus_part, sizeof(mus_part), "Trk %02ld",
                                      static_cast<long>(telemetry.music_track));
                    } else {
                        std::snprintf(mus_part, sizeof(mus_part), "Idle");
                    }
                    std::snprintf(buf, sizeof(buf), "Audio: %s | Music: %s", aud_part, mus_part);
                    push_line(col_green);

                    std::snprintf(buf, sizeof(buf), "Heap: %lu/%luK | Lin: %luK",
                                  static_cast<unsigned long>(telemetry.heap_used_kib),
                                  static_cast<unsigned long>(telemetry.heap_total_kib),
                                  static_cast<unsigned long>(telemetry.linram_free_kib));
                    push_line(col_muted);

                    std::snprintf(buf, sizeof(buf), "VRAM free: %luK | Saves: %lu",
                                  static_cast<unsigned long>(telemetry.vram_free_kib),
                                  static_cast<unsigned long>(telemetry.profile_saves));
                    push_line(col_muted);
                }
                break;
            }

            case BottomUiTab::credits: {
                parse_text(hdr_title, "CREDITS");
                parse_text(hdr_right, RD_GIT_COMMIT);

                parse_text(cred_name, "Racing Dynamite 3DS");
                parse_text(cred_sub, "Nintendo 3DS Port");
                parse_text(cred_author, "By F1r3f0x");
                parse_text(cred_web, "https://plabin.cl");

                parse_text(cred_gh_lbl, "Source & Releases (GitHub):");
                parse_text(cred_gh_url, "github.com/F1r3f0x/RacingDynamite-3DS");
                std::snprintf(buf, sizeof(buf), "Build %s (%s)", RD_GIT_COMMIT, __DATE__);
                parse_text(cred_build, buf);

                parse_text(cred_thx_hdr, "SPECIAL THANKS");
                parse_text(cred_thx1, "Thank you to the original developers");
                parse_text(cred_thx2, "at Unique Development Studios (UDS)");
                parse_text(cred_thx3, "and Virgin Interactive for creating");
                parse_text(cred_thx4, "Ignition (1997)!");
                break;
            }
        }

        dirty = false;
        patch_debug = incremental_debug;
        if (patch_debug && debug_changes.none()) return;
        redraw_frames = 2;
    }

    void draw_debug_text(bool patch) const {
        constexpr float y0 = 36.0f;
        constexpr float step = 17.0f;
        // Erase each entire changed row, including any trailing digits from the
        // previous sample. Keep the card border, header badge and footer intact.
        if (patch) {
            if (debug_changes[kFpsRow]) {
                C2D_DrawRectSolid(240.0f, 0.0f, 0.0f, 80.0f, 24.0f, C2D_Color32(20, 28, 44, 255));
            }
            for (std::size_t i = 0; i < debug_line_count; ++i) {
                if (debug_changes[i]) {
                    C2D_DrawRectSolid(59.0f, y0 + static_cast<float>(i) * step - 2.0f, 0.1f,
                                      254.0f, step, C2D_Color32(20, 28, 42, 255));
                }
            }
        }
        if (!patch || debug_changes[kFpsRow]) {
            C2D_DrawText(&hdr_right, C2D_WithColor | C2D_AlignRight, 314.0f, 5.0f, 0.5f,
                         kFpsScale, kFpsScale, C2D_Color32(252, 186, 68, 255));
        }
        for (std::size_t i = 0; i < debug_line_count; ++i) {
            if (!patch || debug_changes[i]) {
                C2D_DrawText(&debug_lines[i], C2D_WithColor, 64.0f,
                             y0 + static_cast<float>(i) * step, 0.5f, kDebugScale, kDebugScale, debug_colors[i]);
            }
        }
    }
};

CtrBottomUi::CtrBottomUi() : impl_(std::make_unique<Impl>()) {}

CtrBottomUi::~CtrBottomUi() {
    shutdown();
}

bool CtrBottomUi::init() {
    if (impl_->initialized) return true;
    impl_->text_buf = C2D_TextBufNew(Impl::kTextCapacity);
    if (!impl_->text_buf) return false;

    impl_->icon_sheet = C2D_SpriteSheetLoadFromMem(rd_ui_icon_t3x, rd_ui_icon_t3x_size);
    if (impl_->icon_sheet && C2D_SpriteSheetCount(impl_->icon_sheet) > 0) {
        impl_->icon_img = C2D_SpriteSheetGetImage(impl_->icon_sheet, 0);
        impl_->has_icon = true;
    }

    impl_->logo_sheet = C2D_SpriteSheetLoadFromMem(rd_ui_logo_t3x, rd_ui_logo_t3x_size);
    if (impl_->logo_sheet && C2D_SpriteSheetCount(impl_->logo_sheet) > 0) {
        impl_->logo_img = C2D_SpriteSheetGetImage(impl_->logo_sheet, 0);
        impl_->has_logo = true;
    }

    impl_->initialized = true;
    impl_->dirty = true;
    impl_->redraw_frames = 2;
    impl_->rebuild_text();
    return true;
}

void CtrBottomUi::shutdown() {
    if (!impl_ || !impl_->initialized || !gpu::wait_idle()) return;
    if (impl_->icon_sheet) {
        C2D_SpriteSheetFree(impl_->icon_sheet);
        impl_->icon_sheet = nullptr;
        impl_->has_icon = false;
    }
    if (impl_->logo_sheet) {
        C2D_SpriteSheetFree(impl_->logo_sheet);
        impl_->logo_sheet = nullptr;
        impl_->has_logo = false;
    }
    if (impl_->text_buf) {
        C2D_TextBufDelete(impl_->text_buf);
        impl_->text_buf = nullptr;
    }
    impl_->initialized = false;
}

void CtrBottomUi::set_controls(const CtrControlMap& map) noexcept {
    if (!impl_) return;
    if (impl_->controls != map) {
        impl_->controls = map;
        impl_->dirty = true;
        impl_->redraw_frames = 2;
    }
}

bool CtrBottomUi::is_remapping() const noexcept {
    return impl_ && impl_->initialized && impl_->active_tab == BottomUiTab::debug &&
           impl_->show_controls && impl_->remapping_action >= 0;
}

CtrAction CtrBottomUi::remapping_action() const noexcept {
    if (!impl_ || impl_->remapping_action < 0 ||
        impl_->remapping_action >= static_cast<int>(CtrAction::count)) {
        return CtrAction::accelerate;
    }
    return static_cast<CtrAction>(impl_->remapping_action);
}

void CtrBottomUi::finish_remap() noexcept {
    if (!impl_) return;
    if (impl_->remapping_action >= 0) {
        impl_->remapping_action = -1;
        impl_->dirty = true;
        impl_->redraw_frames = 2;
    }
}

BottomUiTab CtrBottomUi::active_tab() const noexcept {
    return impl_ ? impl_->active_tab : BottomUiTab::credits;
}

const char* CtrBottomUi::active_tab_name() const noexcept {
    switch (active_tab()) {
        case BottomUiTab::cheats:
            return "Cheats";
        case BottomUiTab::swap_ui:
            return "SwapUI";
        case BottomUiTab::telemetry:
            return "Telemetry";
        case BottomUiTab::debug:
            return "Debug";
        case BottomUiTab::credits:
            return "Credits";
    }
    return "Credits";
}

bool CtrBottomUi::swap_ui_active() const noexcept {
    return impl_ && impl_->active_tab == BottomUiTab::swap_ui;
}

void CtrBottomUi::show_save_error(rd::u64 now_ms) noexcept {
    if (!impl_->initialized) return;
    impl_->save_warning_until = now_ms + 6000u;
    impl_->rebuild_text();
}

int network_dialog_hit(rd::u16 x, rd::u16 y, bool local_wireless, bool join) noexcept {
    for (int i : {0, 1, 2, 3, 9, 10}) {
        if (kNetDlgBtns[static_cast<std::size_t>(i)].contains(x, y)) return i;
    }
    if (!local_wireless) {
        for (int i : {4, 5}) {
            if (kNetDlgBtns[static_cast<std::size_t>(i)].contains(x, y)) return i;
        }
    } else if (join) {
        for (int i : {6, 7, 8}) {
            if (kNetDlgBtns[static_cast<std::size_t>(i)].contains(x, y)) return i;
        }
    }
    return -1;
}

void CtrBottomUi::set_network_dialog(const NetworkDialogUi& dlg) {
    if (!impl_) return;
    impl_->net_dialog = dlg;
    impl_->net_dialog.active = true;
    impl_->patch_debug = false;
    impl_->rebuild_network_dialog_text();
}

void CtrBottomUi::clear_network_dialog() {
    if (!impl_ || !impl_->net_dialog.active) return;
    impl_->net_dialog = {};
    impl_->dirty = true;
    impl_->redraw_frames = 2;
    impl_->patch_debug = false;
    impl_->rebuild_text();
}

bool CtrBottomUi::network_dialog_active() const noexcept {
    return impl_ && impl_->net_dialog.active;
}

void CtrBottomUi::mark_dirty() noexcept {
    if (impl_) {
        impl_->dirty = true;
        impl_->redraw_frames = 2;
    }
}

bool CtrBottomUi::needs_redraw() const noexcept {
    return impl_ && impl_->initialized && impl_->redraw_frames > 0;
}

BottomPass CtrBottomUi::race_pass() const noexcept {
    if (!needs_redraw()) return BottomPass::skip;
    if (impl_->active_tab != BottomUiTab::debug || !impl_->telemetry.in_race ||
        impl_->telemetry.paused || impl_->dirty || impl_->show_controls || impl_->save_warning_until)
        return BottomPass::redraw;
    // Both LCD buffers receive the same image from the dedicated render target.
    if (impl_->redraw_frames == 1) return BottomPass::transfer;
    return impl_->patch_debug ? BottomPass::patch : BottomPass::redraw;
}

void CtrBottomUi::consume_redraw() noexcept {
    if (impl_ && impl_->redraw_frames > 0) {
        --impl_->redraw_frames;
    }
}

BottomUiActions CtrBottomUi::handle_touch(bool down, bool held, rd::u16 x, rd::u16 y,
                                          rd::u64 /*now_ms*/, bool in_race) {
    BottomUiActions actions{};
    if (!impl_->initialized) return actions;

    int rail_hit = -1;
    int cheat_hit = -1;
    int footer_hit = -1;
    int tile_hit = -1;

    if (held || down) {
        for (int i = 0; i < static_cast<int>(kRailBtns.size()); ++i) {
            if (!in_race && rail_tab(i, in_race) == BottomUiTab::telemetry) continue;
            if (kRailBtns[static_cast<std::size_t>(i)].contains(x, y)) {
                rail_hit = i;
                break;
            }
        }
        if (!in_race && impl_->active_tab == BottomUiTab::cheats) {
            for (std::size_t i = 0; i < kCheats.size(); ++i) {
                if (cheat_row(i).contains(x, y)) {
                    cheat_hit = static_cast<int>(i);
                    break;
                }
            }
        }
        if (rail_hit < 0 && impl_->active_tab == BottomUiTab::debug) {
            for (int i = 0; i < static_cast<int>(kDebugFooterBtns.size()); ++i) {
                if (kDebugFooterBtns[static_cast<std::size_t>(i)].contains(x, y)) {
                    footer_hit = i;
                    break;
                }
            }
            if (footer_hit < 0 && impl_->show_controls) {
                for (int i = 0; i < static_cast<int>(kRemapTiles.size()); ++i) {
                    if (kRemapTiles[static_cast<std::size_t>(i)].contains(x, y)) {
                        tile_hit = i;
                        break;
                    }
                }
                if (tile_hit < 0 && kResetBtn.contains(x, y)) {
                    tile_hit = 6;
                }
            }
        }
    }

    if (impl_->pressed_rail != rail_hit || impl_->pressed_cheat != cheat_hit ||
        impl_->pressed_footer != footer_hit ||
        impl_->pressed_tile != tile_hit) {
        impl_->pressed_rail = rail_hit;
        impl_->pressed_cheat = cheat_hit;
        impl_->pressed_footer = footer_hit;
        impl_->pressed_tile = tile_hit;
        impl_->patch_debug = false;
        impl_->redraw_frames = 2;
        actions.ui_dirty = true;
    }

    if (down && rail_hit >= 0) {
        const auto next_tab = rail_tab(rail_hit, in_race);
        if (next_tab == BottomUiTab::swap_ui || next_tab == BottomUiTab::telemetry)
            impl_->race_layout = next_tab;
        finish_remap();
        if (next_tab != BottomUiTab::debug) impl_->show_controls = false;
        if (impl_->active_tab != next_tab) {
            impl_->active_tab = next_tab;
            impl_->has_tel_snapshot = false;
            impl_->dirty = true;
            impl_->redraw_frames = 2;
            actions.tab_changed = true;
            actions.ui_dirty = true;
        }
    }

    if (down && cheat_hit >= 0) {
        actions.toggle_cheat = cheat_hit;
        actions.ui_dirty = true;
    }

    if (down && footer_hit >= 0) {
        if (impl_->remapping_action >= 0) impl_->remapping_action = -1;
        switch (footer_hit) {
            case 0:
                actions.toggle_aspect = true;
                break;
            case 1:
                actions.toggle_filter = true;
                break;
            case 2:
                impl_->show_controls = !impl_->show_controls;
                break;
            default:
                break;
        }
        impl_->dirty = true;
        impl_->redraw_frames = 2;
        actions.ui_dirty = true;
    }

    if (down && tile_hit >= 0) {
        if (tile_hit < 6) {
            impl_->remapping_action = (impl_->remapping_action == tile_hit) ? -1 : tile_hit;
        } else if (tile_hit == 6) {
            impl_->remapping_action = -1;
            impl_->controls.reset_defaults();
            actions.reset_controls = true;
        }
        impl_->dirty = true;
        impl_->redraw_frames = 2;
        actions.ui_dirty = true;
    }

    return actions;
}

bool CtrBottomUi::needs_debug_stats(const BottomUiTelemetry& t, rd::u64 now_ms) const noexcept {
    if (!impl_ || !impl_->initialized || impl_->active_tab != BottomUiTab::debug) return false;
    const rd::u64 refresh_ms = t.in_race && !t.paused ? 1000u : 250u;
    return impl_->dirty || impl_->state_changed(t) ||
           (impl_->save_warning_until && now_ms >= impl_->save_warning_until) ||
           now_ms - impl_->last_refresh_ms >= refresh_ms;
}

void CtrBottomUi::update_telemetry(const BottomUiTelemetry& t, rd::u64 now_ms) {
    if (!impl_->initialized) return;
    if (impl_->save_warning_until && now_ms >= impl_->save_warning_until) {
        impl_->save_warning_until = 0;
        impl_->dirty = true;
    }

    const bool state_changed = impl_->state_changed(t);
    if (impl_->telemetry.in_race != t.in_race) {
        // Leave Debug open across transitions. A menu tap must never move
        // the race HUD, and a race-only tab must never open in the menu.
        auto& tab = impl_->active_tab;
        if (t.in_race && tab != BottomUiTab::debug) {
            tab = impl_->race_layout;
        } else if (!t.in_race && (tab == BottomUiTab::swap_ui || tab == BottomUiTab::telemetry)) {
            tab = BottomUiTab::credits;
        }
        impl_->pressed_rail = impl_->pressed_cheat = -1;
    }
    if (impl_->active_tab == BottomUiTab::debug) {
        // Keep the last complete snapshot when the caller skipped the costly queries.
        if (!needs_debug_stats(t, now_ms)) return;
        const bool incremental = t.in_race && !t.paused && !impl_->show_controls &&
                                 !impl_->save_warning_until && !impl_->dirty &&
                                 !state_changed && !needs_redraw();
        impl_->telemetry = t;
        impl_->last_refresh_ms = now_ms;
        impl_->rebuild_text(incremental);
        return;
    }

    impl_->telemetry = t;

    if (!t.in_race || impl_->active_tab != BottomUiTab::telemetry) {
        impl_->has_tel_snapshot = false;
    }

    // In active Swap UI racing, the left rail text never changes; only rebuild on dirty/state change.
    if (impl_->active_tab == BottomUiTab::swap_ui && t.in_race && !t.paused && !t.splitscreen) {
        if (impl_->dirty || state_changed) {
            impl_->last_refresh_ms = now_ms;
            impl_->rebuild_text();
        }
        return;
    }

    rd::u64 refresh_ms = 500u;
    if (impl_->active_tab == BottomUiTab::telemetry) {
        refresh_ms = (t.in_race && !t.paused) ? 125u : 500u;
    } else {
        // Swap UI idle, Cheats and Credits have static text unless state changes.
        refresh_ms = 2000u;
    }

    if (impl_->dirty || state_changed || (now_ms - impl_->last_refresh_ms) >= refresh_ms) {
        if (impl_->active_tab == BottomUiTab::telemetry && t.in_race) {
            auto to_cs = [](double sec) -> int {
                return (sec > 0.0 && std::isfinite(sec))
                           ? static_cast<int>(std::floor(sec * 100.0 + 0.5))
                           : -1;
            };
            const int kmh = static_cast<int>(std::lround(std::abs(t.speed_phys) * 3.6));
            const double rpm_pct = std::clamp(t.rpm, 0.0, 100.0);
            const int rpm_val = static_cast<int>(std::lround(rpm_pct * 80.0));
            const int rpm_seg = static_cast<int>(std::ceil((rpm_pct / 100.0) * 20.0));
            const rd::i32 pos = t.position();
            const rd::i32 lap = std::max<rd::i32>(1, t.lap + 1);
            const int lap_cs = to_cs(t.lap_elapsed);
            const int best_cs = to_cs(t.lap_best);
            const int total_cs = to_cs(t.race_elapsed);
            const int turbo_pct = static_cast<int>(std::lround(std::clamp(t.turbo_charge, 0.0, 100.0)));

            if (!impl_->dirty && !state_changed && impl_->has_tel_snapshot &&
                kmh == impl_->last_tel_kmh && rpm_val == impl_->last_tel_rpm_val &&
                rpm_seg == impl_->last_tel_rpm_seg && t.gear == impl_->last_tel_gear &&
                pos == impl_->last_tel_pos && lap == impl_->last_tel_lap &&
                lap_cs == impl_->last_tel_lap_cs && best_cs == impl_->last_tel_best_cs &&
                total_cs == impl_->last_tel_total_cs && turbo_pct == impl_->last_tel_turbo_pct) {
                impl_->last_refresh_ms = now_ms;
                return;
            }
            impl_->has_tel_snapshot = true;
            impl_->last_tel_kmh = kmh;
            impl_->last_tel_rpm_val = rpm_val;
            impl_->last_tel_rpm_seg = rpm_seg;
            impl_->last_tel_gear = t.gear;
            impl_->last_tel_pos = pos;
            impl_->last_tel_lap = lap;
            impl_->last_tel_lap_cs = lap_cs;
            impl_->last_tel_best_cs = best_cs;
            impl_->last_tel_total_cs = total_cs;
            impl_->last_tel_turbo_pct = turbo_pct;
        }
        impl_->last_refresh_ms = now_ms;
        impl_->rebuild_text();
    }
}

void CtrBottomUi::draw(bool patch_debug) const {
    if (!impl_->initialized) return;
    if (impl_->net_dialog.active) {
        const auto& d = impl_->net_dialog;
        C2D_DrawRectSolid(0.0f, 0.0f, 0.0f, 320.0f, 240.0f, C2D_Color32(14, 20, 32, 255));
        C2D_DrawRectSolid(0.0f, 0.0f, 0.05f, 320.0f, 26.0f, C2D_Color32(20, 28, 44, 255));
        C2D_DrawRectSolid(0.0f, 22.0f, 0.1f, 320.0f, 2.0f, C2D_Color32(232, 93, 4, 255));
        C2D_DrawText(&impl_->net_hdr_title, C2D_WithColor, 10.0f, 4.0f, 0.5f, 0.44f, 0.44f,
                     C2D_Color32(248, 250, 252, 255));
        C2D_DrawText(&impl_->net_hdr_badge, C2D_WithColor | C2D_AlignRight, 310.0f, 5.0f, 0.5f,
                     0.38f, 0.38f,
                     d.local_wireless
                         ? C2D_Color32(94, 212, 245, 255)
                         : (d.local_ip.empty() ? C2D_Color32(252, 186, 68, 255)
                                               : C2D_Color32(110, 224, 146, 255)));

        auto draw_toggle_btn = [&](int idx, int row, const C2D_Text& lbl, bool chosen) {
            const auto& r = kNetDlgBtns[static_cast<std::size_t>(idx)];
            const bool focused = (d.selected_row == row && chosen);
            const bool pressed = (d.pressed_btn == idx);
            ::u32 bg = chosen ? C2D_Color32(34, 64, 96, 255) : C2D_Color32(22, 31, 48, 255);
            ::u32 border = focused ? C2D_Color32(252, 186, 68, 255)
                                   : (chosen ? C2D_Color32(84, 168, 232, 255)
                                             : C2D_Color32(48, 66, 94, 255));
            if (pressed) {
                bg = C2D_Color32(204, 82, 8, 255);
                border = C2D_Color32(255, 206, 138, 255);
            }
            draw_framed_box(r.x, r.y, r.w, r.h, bg, border);
            C2D_DrawText(&lbl, C2D_WithColor | C2D_AlignCenter, r.x + r.w * 0.5f, r.y + 6.0f,
                         0.5f, 0.41f, 0.41f,
                         chosen ? C2D_Color32(255, 255, 255, 255) : C2D_Color32(154, 174, 204, 255));
        };
        draw_toggle_btn(0, 0, impl_->net_local_lbl, d.local_wireless);
        draw_toggle_btn(1, 0, impl_->net_wifi_lbl, !d.local_wireless);
        draw_toggle_btn(2, 1, impl_->net_host_lbl, !d.join);
        draw_toggle_btn(3, 1, impl_->net_join_lbl, d.join);

        if (d.local_wireless) {
            if (!d.join) {
                draw_framed_box(14.0f, 88.0f, 292.0f, 80.0f, C2D_Color32(18, 28, 44, 255),
                                C2D_Color32(56, 92, 128, 255));
                C2D_DrawText(&impl_->net_local_info1, C2D_WithColor, 22.0f, 96.0f, 0.5f,
                             0.48f, 0.48f, C2D_Color32(252, 186, 68, 255));
                C2D_DrawText(&impl_->net_local_info2, C2D_WithColor, 22.0f, 120.0f, 0.5f,
                             0.37f, 0.37f, C2D_Color32(110, 224, 146, 255));
                C2D_DrawText(&impl_->net_local_info3, C2D_WithColor, 22.0f, 140.0f, 0.5f,
                             0.35f, 0.35f, C2D_Color32(154, 174, 204, 255));
            } else if (d.local_hosts.empty()) {
                draw_framed_box(14.0f, 88.0f, 292.0f, 80.0f, C2D_Color32(18, 26, 40, 255),
                                d.selected_row == 2 ? C2D_Color32(252, 186, 68, 255)
                                                    : C2D_Color32(48, 66, 94, 255));
                C2D_DrawText(&impl_->net_local_empty, C2D_WithColor | C2D_AlignCenter, 160.0f,
                             121.0f, 0.5f, 0.38f, 0.38f,
                             d.scanning ? C2D_Color32(94, 212, 245, 255)
                                        : C2D_Color32(154, 174, 204, 255));
            } else {
                const std::size_t count = std::min<std::size_t>(d.local_hosts.size(), 3u);
                for (std::size_t i = 0; i < count; ++i) {
                    const int btn_id = 6 + static_cast<int>(i);
                    const auto& r = kNetDlgBtns[static_cast<std::size_t>(btn_id)];
                    const bool selected = (d.selected_host == static_cast<int>(i));
                    const bool pressed = (d.pressed_btn == btn_id);
                    ::u32 bg = selected ? C2D_Color32(30, 56, 86, 255) : C2D_Color32(20, 28, 44, 255);
                    ::u32 border = (selected && d.selected_row == 2)
                                       ? C2D_Color32(252, 186, 68, 255)
                                       : (selected ? C2D_Color32(84, 168, 232, 255)
                                                   : C2D_Color32(48, 66, 94, 255));
                    if (pressed) {
                        bg = C2D_Color32(204, 82, 8, 255);
                        border = C2D_Color32(255, 206, 138, 255);
                    }
                    draw_framed_box(r.x, r.y, r.w, r.h, bg, border);
                    C2D_DrawText(&impl_->net_room_name[i], C2D_WithColor, r.x + 8.0f, r.y + 6.0f,
                                 0.5f, 0.42f, 0.42f, C2D_Color32(252, 248, 220, 255));
                    C2D_DrawText(&impl_->net_room_meta[i], C2D_WithColor | C2D_AlignRight,
                                 r.x + r.w - 8.0f, r.y + 6.5f, 0.5f, 0.38f, 0.38f,
                                 C2D_Color32(110, 224, 146, 255));
                }
            }
        } else {
            {
                const auto& r = kNetDlgBtns[4];
                const bool editable = d.join;
                const bool focused = (d.selected_row == 2);
                const bool pressed = editable && (d.pressed_btn == 4);
                ::u32 bg = editable ? C2D_Color32(22, 32, 50, 255) : C2D_Color32(18, 26, 40, 255);
                ::u32 border = focused ? C2D_Color32(252, 186, 68, 255) : C2D_Color32(48, 66, 94, 255);
                if (pressed) {
                    bg = C2D_Color32(110, 56, 22, 255);
                    border = C2D_Color32(255, 206, 138, 255);
                }
                draw_framed_box(r.x, r.y, r.w, r.h, bg, border);
                C2D_DrawText(&impl_->net_ip_lbl, C2D_WithColor, r.x + 8.0f, r.y + 4.0f, 0.5f,
                             0.35f, 0.35f, C2D_Color32(148, 174, 206, 255));
                C2D_DrawText(&impl_->net_ip_hint, C2D_WithColor | C2D_AlignRight, r.x + r.w - 8.0f,
                             r.y + 4.0f, 0.5f, 0.33f, 0.33f, C2D_Color32(94, 212, 245, 255));
                C2D_DrawText(&impl_->net_ip_val, C2D_WithColor, r.x + 8.0f, r.y + 18.0f, 0.5f,
                             0.50f, 0.50f,
                             editable ? C2D_Color32(252, 186, 68, 255) : C2D_Color32(110, 224, 146, 255));
            }

            {
                const auto& r = kNetDlgBtns[5];
                const bool focused = (d.selected_row == 3);
                const bool pressed = (d.pressed_btn == 5);
                ::u32 bg = C2D_Color32(22, 32, 50, 255);
                ::u32 border = focused ? C2D_Color32(252, 186, 68, 255) : C2D_Color32(48, 66, 94, 255);
                if (pressed) {
                    bg = C2D_Color32(110, 56, 22, 255);
                    border = C2D_Color32(255, 206, 138, 255);
                }
                draw_framed_box(r.x, r.y, r.w, r.h, bg, border);
                C2D_DrawText(&impl_->net_port_lbl, C2D_WithColor, r.x + 8.0f, r.y + 4.0f, 0.5f,
                             0.35f, 0.35f, C2D_Color32(148, 174, 206, 255));
                C2D_DrawText(&impl_->net_port_hint, C2D_WithColor | C2D_AlignRight, r.x + r.w - 8.0f,
                             r.y + 4.0f, 0.5f, 0.33f, 0.33f, C2D_Color32(94, 212, 245, 255));
                C2D_DrawText(&impl_->net_port_val, C2D_WithColor, r.x + 8.0f, r.y + 17.0f, 0.5f,
                             0.48f, 0.48f, C2D_Color32(252, 186, 68, 255));
            }
        }

        const ::u32 st_col = (d.connecting || d.scanning)
                                 ? C2D_Color32(94, 212, 245, 255)
                                 : (!d.status.empty() ? C2D_Color32(248, 108, 108, 255)
                                                      : C2D_Color32(154, 174, 204, 255));
        C2D_DrawText(&impl_->net_status_txt, C2D_WithColor | C2D_AlignCenter, 160.0f, 175.0f,
                     0.5f, 0.36f, 0.36f, st_col);

        {
            const auto& rc = kNetDlgBtns[9];
            const bool cp = (d.pressed_btn == 9);
            draw_framed_box(rc.x, rc.y, rc.w, rc.h,
                            cp ? C2D_Color32(180, 48, 48, 255) : C2D_Color32(54, 34, 42, 255),
                            cp ? C2D_Color32(255, 196, 196, 255) : C2D_Color32(142, 78, 88, 255));
            C2D_DrawText(&impl_->net_cancel_lbl, C2D_WithColor | C2D_AlignCenter,
                         rc.x + rc.w * 0.5f, rc.y + 10.0f, 0.5f, 0.42f, 0.42f,
                         C2D_Color32(248, 232, 234, 255));

            const auto& rg = kNetDlgBtns[10];
            const bool gp = (d.pressed_btn == 10);
            const bool gf = (d.selected_row == 4);
            draw_framed_box(rg.x, rg.y, rg.w, rg.h,
                            gp ? C2D_Color32(232, 93, 4, 255) : C2D_Color32(28, 96, 68, 255),
                            (gp || gf) ? C2D_Color32(252, 186, 68, 255)
                                       : C2D_Color32(84, 196, 132, 255));
            C2D_DrawText(&impl_->net_go_lbl, C2D_WithColor | C2D_AlignCenter,
                         rg.x + rg.w * 0.5f, rg.y + 10.0f, 0.5f, 0.42f, 0.42f,
                         C2D_Color32(255, 255, 255, 255));
        }
        return;
    }
    if (patch_debug) {
        impl_->draw_debug_text(true);
        return;
    }

    // Left icon rail background + vertical separator.
    C2D_DrawRectSolid(0.0f, 0.0f, 0.0f, kRailWidth, 240.0f, C2D_Color32(15, 21, 33, 255));
    C2D_DrawRectSolid(kRailWidth - 1.0f, 0.0f, 0.1f, 1.0f, 240.0f, C2D_Color32(44, 58, 82, 255));

    for (int i = 0; i < 4; ++i) {
        const auto& r = kRailBtns[static_cast<std::size_t>(i)];
        const auto tab = rail_tab(i, impl_->telemetry.in_race);
        const bool active = impl_->active_tab == tab;
        const bool pressed = (impl_->pressed_rail == i);

        ::u32 bg = C2D_Color32(22, 31, 48, 255);
        ::u32 border = C2D_Color32(44, 58, 82, 255);
        ::u32 fg = C2D_Color32(154, 174, 204, 255);
        if (active) {
            bg = C2D_Color32(34, 54, 86, 255);
            border = C2D_Color32(232, 93, 4, 255);
            fg = C2D_Color32(250, 252, 255, 255);
        }
        if (tab == BottomUiTab::telemetry && !impl_->telemetry.in_race) {
            bg = C2D_Color32(21, 25, 32, 255);
            border = C2D_Color32(38, 43, 52, 255);
            fg = C2D_Color32(82, 88, 98, 255);
        } else if (pressed) {
            bg = C2D_Color32(204, 82, 8, 255);
            border = C2D_Color32(255, 204, 136, 255);
            fg = C2D_Color32(255, 255, 255, 255);
        }

        draw_framed_box(r.x, r.y, r.w, r.h, bg, border);
        if (active) {
            C2D_DrawRectSolid(0.0f, r.y + 4.0f, 0.2f, 3.0f, r.h - 8.0f,
                              C2D_Color32(232, 93, 4, 255));
        }

        const float icx = r.x + r.w * 0.5f;
        const float icy = r.y + 20.0f;
        switch (tab) {
            case BottomUiTab::cheats:
                draw_icon_cheats(icx, icy, fg);
                break;
            case BottomUiTab::swap_ui:
                draw_icon_swap_ui(icx, icy, fg, bg);
                break;
            case BottomUiTab::telemetry:
                draw_icon_telemetry(icx, icy, fg, bg);
                break;
            case BottomUiTab::debug:
                draw_icon_debug(icx, icy, fg);
                break;
            case BottomUiTab::credits:
                draw_icon_credits(icx, icy, fg, bg);
                break;
        }
        C2D_DrawText(&impl_->rail_labels[static_cast<std::size_t>(i)],
                     C2D_WithColor | C2D_AlignCenter, icx, r.y + 37.0f, 0.5f, 0.34f, 0.34f, fg);
    }

    // Right pane (x = 52..320, y = 0..240).
    auto draw_pane_header = [&]() {
        C2D_DrawRectSolid(kRailWidth, 0.0f, 0.0f, 320.0f - kRailWidth, 24.0f,
                          C2D_Color32(20, 28, 44, 255));
        C2D_DrawRectSolid(kRailWidth, 24.0f, 0.1f, 320.0f - kRailWidth, 2.0f,
                          C2D_Color32(232, 93, 4, 255));
        C2D_DrawText(&impl_->hdr_title, C2D_WithColor, kRailWidth + 8.0f, 5.0f, 0.5f, 0.44f, 0.44f,
                     C2D_Color32(248, 250, 252, 255));
    };

    switch (impl_->active_tab) {
        case BottomUiTab::cheats: {
            draw_pane_header();
            C2D_DrawText(&impl_->hdr_right, C2D_WithColor | C2D_AlignRight, 312.0f, 5.0f, 0.5f,
                         0.42f, 0.42f, C2D_Color32(252, 186, 68, 255));
            const ::u32 green = C2D_Color32(110, 224, 146, 255);
            const ::u32 ink = C2D_Color32(12, 20, 30, 255);
            for (std::size_t i = 0; i < kCheats.size(); ++i) {
                const Rect r = cheat_row(i);
                const bool enabled = impl_->telemetry.codes[i] != 0;
                const bool pressed = impl_->pressed_cheat == static_cast<int>(i);
                const ::u32 bg = enabled ? C2D_Color32(23, 52, 48, 255) : C2D_Color32(22, 31, 48, 255);
                const ::u32 border = enabled ? C2D_Color32(49, 113, 89, 255) : C2D_Color32(48, 66, 94, 255);
                draw_framed_box(r.x, r.y, r.w, r.h, pressed ? C2D_Color32(110, 56, 22, 255) : bg,
                                pressed ? C2D_Color32(252, 186, 68, 255) : border);

                const float x = r.x + 8.0f, y = r.y + 5.0f;
                C2D_DrawRectSolid(x, y, 0.2f, 16, 16, enabled ? green : C2D_Color32(129, 153, 186, 255));
                if (enabled) {
                    C2D_DrawLine(x + 3, y + 8, ink, x + 7, y + 12, ink, 2.5f, 0.4f);
                    C2D_DrawLine(x + 6, y + 12, ink, x + 13, y + 4, ink, 2.5f, 0.4f);
                } else {
                    C2D_DrawRectSolid(x + 1, y + 1, 0.3f, 14, 14, ink);
                }
                C2D_DrawText(&impl_->cheat_effects[i], C2D_WithColor, x + 24, y, 0.5f,
                             0.55f, 0.55f, C2D_Color32(236, 242, 252, 255));
                C2D_DrawText(&impl_->cheat_names[i], C2D_WithColor | C2D_AlignRight, r.x + r.w - 8,
                             y + 2, 0.5f, 0.44f, 0.44f, enabled ? green : C2D_Color32(154, 174, 204, 255));
            }
            break;
        }

        case BottomUiTab::swap_ui: {
            if (impl_->telemetry.in_race && !impl_->telemetry.paused &&
                !impl_->telemetry.splitscreen) {
                // Clean dark canvas for native PICA200 HUD pass drawn right after C2D_Flush().
                C2D_DrawRectSolid(kRailWidth, 0.0f, 0.0f, 320.0f - kRailWidth, 240.0f,
                                  C2D_Color32(10, 14, 22, 255));
            } else {
                C2D_DrawRectSolid(kRailWidth, 0.0f, 0.0f, 320.0f - kRailWidth, 240.0f,
                                  C2D_Color32(14, 20, 32, 255));
                const float pane_cx = kRailWidth + (320.0f - kRailWidth) * 0.5f;
                if (impl_->has_logo && impl_->logo_img.subtex) {
                    const float lw = static_cast<float>(impl_->logo_img.subtex->width);
                    const float lh = static_cast<float>(impl_->logo_img.subtex->height);
                    C2D_DrawImageAt(impl_->logo_img, pane_cx - lw * 0.5f, 26.0f, 0.4f);
                    (void)lh;
                }
                draw_framed_box(64.0f, 134.0f, 244.0f, 76.0f, C2D_Color32(22, 31, 48, 255),
                                C2D_Color32(52, 70, 98, 255));
                C2D_DrawText(&impl_->swap_title, C2D_WithColor | C2D_AlignCenter, pane_cx, 144.0f,
                             0.5f, 0.46f, 0.46f, C2D_Color32(252, 186, 68, 255));
                C2D_DrawText(&impl_->swap_sub1, C2D_WithColor | C2D_AlignCenter, pane_cx, 168.0f,
                             0.5f, 0.40f, 0.40f, C2D_Color32(230, 238, 248, 255));
                C2D_DrawText(&impl_->swap_sub2, C2D_WithColor | C2D_AlignCenter, pane_cx, 186.0f,
                             0.5f, 0.38f, 0.38f, C2D_Color32(148, 172, 202, 255));
            }
            break;
        }

        case BottomUiTab::telemetry: {
            draw_pane_header();
            C2D_DrawText(&impl_->hdr_right, C2D_WithColor | C2D_AlignRight, 312.0f, 5.0f, 0.5f,
                         0.42f, 0.42f, C2D_Color32(252, 186, 68, 255));

            if (impl_->telemetry.in_race) {
                // Speed card (x=58..224, y=32..106) + Gear card (x=230..314, y=32..106).
                draw_framed_box(58.0f, 32.0f, 166.0f, 74.0f, C2D_Color32(20, 28, 42, 255),
                                C2D_Color32(48, 66, 94, 255));
                C2D_DrawText(&impl_->tel_speed_val, C2D_WithColor | C2D_AlignRight, 182.0f, 44.0f,
                             0.5f, 1.45f, 1.45f, C2D_Color32(248, 250, 252, 255));
                C2D_DrawText(&impl_->tel_speed_unit, C2D_WithColor, 186.0f, 78.0f, 0.5f, 0.44f,
                             0.44f, C2D_Color32(148, 174, 206, 255));

                draw_framed_box(230.0f, 32.0f, 84.0f, 74.0f, C2D_Color32(20, 28, 42, 255),
                                C2D_Color32(48, 66, 94, 255));
                C2D_DrawText(&impl_->tel_gear_lbl, C2D_WithColor | C2D_AlignCenter, 272.0f, 38.0f,
                             0.5f, 0.38f, 0.38f, C2D_Color32(148, 174, 206, 255));
                const ::u32 gear_col = (impl_->telemetry.gear <= 0)
                                           ? C2D_Color32(248, 108, 108, 255)
                                           : C2D_Color32(252, 186, 68, 255);
                C2D_DrawText(&impl_->tel_gear_val, C2D_WithColor | C2D_AlignCenter, 272.0f, 54.0f,
                             0.5f, 1.35f, 1.35f, gear_col);

                // RPM gauge card (x=58..314, y=112..154).
                draw_framed_box(58.0f, 112.0f, 256.0f, 42.0f, C2D_Color32(20, 28, 42, 255),
                                C2D_Color32(48, 66, 94, 255));
                C2D_DrawText(&impl_->tel_rpm_lbl, C2D_WithColor, 66.0f, 116.0f, 0.5f, 0.40f, 0.40f,
                             C2D_Color32(148, 174, 206, 255));
                C2D_DrawText(&impl_->tel_rpm_val, C2D_WithColor | C2D_AlignRight, 306.0f, 116.0f,
                             0.5f, 0.42f, 0.42f, C2D_Color32(248, 250, 252, 255));

                const float rpm_frac =
                    std::clamp(static_cast<float>(impl_->telemetry.rpm / 100.0), 0.0f, 1.0f);
                const float rbx = 66.0f, rby = 134.0f, rbw = 240.0f, rbh = 13.0f;
                C2D_DrawRectSolid(rbx, rby, 0.2f, rbw, rbh, C2D_Color32(12, 16, 24, 255));
                constexpr int kSegs = 20;
                const float seg_w = (rbw - 2.0f) / static_cast<float>(kSegs);
                const int lit = static_cast<int>(std::ceil(rpm_frac * static_cast<float>(kSegs)));
                for (int s = 0; s < kSegs; ++s) {
                    const float sx = rbx + 1.0f + static_cast<float>(s) * seg_w;
                    ::u32 scol = C2D_Color32(26, 34, 48, 255);
                    if (s < lit) {
                        if (s >= 17) {
                            scol = C2D_Color32(239, 68, 68, 255);
                        } else if (s >= 13) {
                            scol = C2D_Color32(250, 176, 36, 255);
                        } else {
                            scol = C2D_Color32(74, 222, 128, 255);
                        }
                    }
                    C2D_DrawRectSolid(sx + 0.5f, rby + 1.0f, 0.3f, seg_w - 2.0f, rbh - 2.0f, scol);
                }

                // Lap times + Turbo card (x=58..314, y=160..234).
                draw_framed_box(58.0f, 160.0f, 256.0f, 74.0f, C2D_Color32(20, 28, 42, 255),
                                C2D_Color32(48, 66, 94, 255));
                C2D_DrawText(&impl_->tel_lap_lbl, C2D_WithColor, 66.0f, 166.0f, 0.5f, 0.38f, 0.38f,
                             C2D_Color32(148, 174, 206, 255));
                C2D_DrawText(&impl_->tel_lap_val, C2D_WithColor, 102.0f, 165.0f, 0.5f, 0.46f, 0.46f,
                             C2D_Color32(252, 186, 68, 255));

                C2D_DrawText(&impl_->tel_best_lbl, C2D_WithColor, 194.0f, 166.0f, 0.5f, 0.38f,
                             0.38f, C2D_Color32(148, 174, 206, 255));
                C2D_DrawText(&impl_->tel_best_val, C2D_WithColor | C2D_AlignRight, 306.0f, 166.0f,
                             0.5f, 0.42f, 0.42f, C2D_Color32(110, 224, 146, 255));

                C2D_DrawText(&impl_->tel_total_lbl, C2D_WithColor, 66.0f, 188.0f, 0.5f, 0.38f,
                             0.38f, C2D_Color32(148, 174, 206, 255));
                C2D_DrawText(&impl_->tel_total_val, C2D_WithColor, 114.0f, 187.0f, 0.5f, 0.42f,
                             0.42f, C2D_Color32(236, 240, 248, 255));

                // Turbo bar along bottom of card.
                C2D_DrawText(&impl_->tel_turbo_lbl, C2D_WithColor, 66.0f, 211.0f, 0.5f, 0.36f,
                             0.36f, C2D_Color32(94, 212, 245, 255));
                const float tbx = 114.0f, tby = 213.0f, tbw = 192.0f, tbh = 10.0f;
                const float tfrac =
                    std::clamp(static_cast<float>(impl_->telemetry.turbo_charge * 0.01), 0.0f, 1.0f);
                C2D_DrawRectSolid(tbx, tby, 0.2f, tbw, tbh, C2D_Color32(12, 16, 24, 255));
                if (tfrac > 0.01f) {
                    const ::u32 tcol = tfrac > 0.75f ? C2D_Color32(244, 114, 22, 255)
                                                     : C2D_Color32(56, 189, 248, 255);
                    C2D_DrawRectSolid(tbx + 1.0f, tby + 1.0f, 0.3f, (tbw - 2.0f) * tfrac,
                                      tbh - 2.0f, tcol);
                }
            }
            break;
        }

        case BottomUiTab::debug: {
            draw_pane_header();
            const ::u32 badge_bg = impl_->telemetry.is_new_3ds ? C2D_Color32(34, 110, 74, 255)
                                                               : C2D_Color32(46, 78, 128, 255);
            C2D_DrawRectSolid(202.0f, 4.0f, 0.2f, 38.0f, 16.0f, badge_bg);
            C2D_DrawText(&impl_->hdr_badge, C2D_WithColor | C2D_AlignCenter, 221.0f, 5.5f, 0.5f,
                         0.38f, 0.38f, C2D_Color32(240, 246, 255, 255));

            // Main debug card (y = 30..192).
            draw_framed_box(58.0f, 30.0f, 256.0f, 162.0f, C2D_Color32(20, 28, 42, 255),
                            C2D_Color32(48, 66, 94, 255));
            impl_->draw_debug_text(false);

            if (impl_->show_controls) {
                for (std::size_t i = 0; i < kRemapTiles.size(); ++i) {
                    const auto& r = kRemapTiles[i];
                    const bool active = (impl_->remapping_action == static_cast<int>(i));
                    const bool pressed = (impl_->pressed_tile == static_cast<int>(i));
                    ::u32 bg = C2D_Color32(28, 40, 60, 255);
                    ::u32 border = C2D_Color32(60, 82, 114, 255);
                    ::u32 lbl_col = C2D_Color32(210, 222, 240, 255);
                    ::u32 val_col = C2D_Color32(252, 186, 68, 255);
                    if (active || pressed) {
                        bg = C2D_Color32(204, 82, 8, 255);
                        border = C2D_Color32(255, 206, 138, 255);
                        lbl_col = C2D_Color32(255, 255, 255, 255);
                        val_col = C2D_Color32(255, 246, 210, 255);
                    }
                    draw_framed_box(r.x, r.y, r.w, r.h, bg, border);
                    C2D_DrawText(&impl_->remap_labels[i], C2D_WithColor, r.x + 6.0f, r.y + 4.0f,
                                 0.5f, 0.36f, 0.36f, lbl_col);
                    C2D_DrawText(&impl_->remap_values[i], C2D_WithColor | C2D_AlignRight,
                                 r.x + r.w - 6.0f, r.y + 16.0f, 0.5f, 0.42f, 0.42f, val_col);
                }
                const ::u32 hint_col = (impl_->remapping_action >= 0)
                                           ? C2D_Color32(252, 186, 68, 255)
                                           : C2D_Color32(94, 212, 245, 255);
                C2D_DrawText(&impl_->remap_hint, C2D_WithColor, 64.0f, 166.0f, 0.5f, 0.39f, 0.39f,
                             hint_col);
                const bool reset_pressed = (impl_->pressed_tile == 6);
                draw_framed_box(kResetBtn.x, kResetBtn.y, kResetBtn.w, kResetBtn.h,
                                reset_pressed ? C2D_Color32(204, 82, 8, 255)
                                              : C2D_Color32(54, 34, 42, 255),
                                reset_pressed ? C2D_Color32(255, 206, 138, 255)
                                              : C2D_Color32(142, 78, 88, 255));
                C2D_DrawText(&impl_->remap_reset, C2D_WithColor | C2D_AlignCenter,
                             kResetBtn.x + kResetBtn.w * 0.5f, kResetBtn.y + 5.0f, 0.5f, 0.40f,
                             0.40f, C2D_Color32(248, 232, 234, 255));
            }

            // Compact footer buttons.
            for (int i = 0; i < 3; ++i) {
                const auto& r = kDebugFooterBtns[static_cast<std::size_t>(i)];
                const bool pressed = (impl_->pressed_footer == i);
                const bool highlighted =
                    (i == 0 && impl_->telemetry.wide_aspect) ||
                    (i == 1 && impl_->telemetry.linear_filter) ||
                    (i == 2 && impl_->show_controls);
                ::u32 bg = highlighted ? C2D_Color32(32, 62, 92, 255) : C2D_Color32(28, 38, 56, 255);
                ::u32 border = highlighted ? C2D_Color32(84, 168, 232, 255)
                                           : C2D_Color32(60, 78, 108, 255);
                ::u32 title_col = C2D_Color32(236, 242, 252, 255);
                ::u32 sub_col = C2D_Color32(158, 184, 214, 255);
                if (pressed) {
                    bg = C2D_Color32(232, 93, 4, 255);
                    border = C2D_Color32(255, 200, 140, 255);
                    title_col = C2D_Color32(255, 255, 255, 255);
                    sub_col = C2D_Color32(255, 240, 220, 255);
                }
                draw_framed_box(r.x, r.y, r.w, r.h, bg, border);
                const float cx = r.x + r.w * 0.5f;
                C2D_DrawText(&impl_->footer_title[static_cast<std::size_t>(i)],
                             C2D_WithColor | C2D_AlignCenter, cx, r.y + 4.0f, 0.5f, 0.39f, 0.39f,
                             title_col);
                C2D_DrawText(&impl_->footer_sub[static_cast<std::size_t>(i)],
                             C2D_WithColor | C2D_AlignCenter, cx, r.y + 19.0f, 0.5f, 0.37f, 0.37f,
                             sub_col);
            }
            break;
        }

        case BottomUiTab::credits: {
            draw_pane_header();
            C2D_DrawText(&impl_->hdr_right, C2D_WithColor | C2D_AlignRight, 314.0f, 5.0f, 0.5f,
                         0.40f, 0.40f, C2D_Color32(154, 174, 204, 255));

            // Identity block with embedded 64x64 port icon.
            draw_framed_box(58.0f, 32.0f, 68.0f, 68.0f, C2D_Color32(18, 24, 36, 255),
                            C2D_Color32(232, 93, 4, 255));
            if (impl_->has_icon) {
                C2D_DrawImageAt(impl_->icon_img, 60.0f, 34.0f, 0.4f);
            }
            C2D_DrawText(&impl_->cred_name, C2D_WithColor, 134.0f, 33.0f, 0.5f, 0.46f, 0.46f,
                         C2D_Color32(252, 186, 68, 255));
            C2D_DrawText(&impl_->cred_sub, C2D_WithColor, 134.0f, 52.0f, 0.5f, 0.40f, 0.40f,
                         C2D_Color32(230, 238, 248, 255));
            C2D_DrawText(&impl_->cred_author, C2D_WithColor, 134.0f, 69.0f, 0.5f, 0.41f, 0.41f,
                         C2D_Color32(94, 212, 245, 255));
            C2D_DrawText(&impl_->cred_web, C2D_WithColor, 134.0f, 86.0f, 0.5f, 0.41f, 0.41f,
                         C2D_Color32(110, 224, 146, 255));

            // GitHub & Build card (y = 106..154).
            draw_framed_box(58.0f, 106.0f, 256.0f, 48.0f, C2D_Color32(20, 28, 42, 255),
                            C2D_Color32(48, 66, 94, 255));
            C2D_DrawText(&impl_->cred_gh_lbl, C2D_WithColor, 65.0f, 110.0f, 0.5f, 0.36f, 0.36f,
                         C2D_Color32(148, 174, 206, 255));
            C2D_DrawText(&impl_->cred_gh_url, C2D_WithColor, 65.0f, 123.0f, 0.5f, 0.38f, 0.38f,
                         C2D_Color32(236, 242, 252, 255));
            C2D_DrawText(&impl_->cred_build, C2D_WithColor, 65.0f, 138.0f, 0.5f, 0.35f, 0.35f,
                         C2D_Color32(154, 170, 196, 255));

            // Thank-you card (y = 160..234).
            draw_framed_box(58.0f, 160.0f, 256.0f, 74.0f, C2D_Color32(22, 30, 44, 255),
                            C2D_Color32(72, 90, 120, 255));
            C2D_DrawText(&impl_->cred_thx_hdr, C2D_WithColor, 65.0f, 164.0f, 0.5f, 0.39f, 0.39f,
                         C2D_Color32(252, 186, 68, 255));
            C2D_DrawText(&impl_->cred_thx1, C2D_WithColor, 65.0f, 179.0f, 0.5f, 0.37f, 0.37f,
                         C2D_Color32(230, 238, 248, 255));
            C2D_DrawText(&impl_->cred_thx2, C2D_WithColor, 65.0f, 192.0f, 0.5f, 0.37f, 0.37f,
                         C2D_Color32(230, 238, 248, 255));
            C2D_DrawText(&impl_->cred_thx3, C2D_WithColor, 65.0f, 205.0f, 0.5f, 0.37f, 0.37f,
                         C2D_Color32(230, 238, 248, 255));
            C2D_DrawText(&impl_->cred_thx4, C2D_WithColor, 65.0f, 218.0f, 0.5f, 0.38f, 0.38f,
                         C2D_Color32(110, 224, 146, 255));
            break;
        }
    }
    if (!impl_->telemetry.net_status.empty() && !impl_->telemetry.in_race &&
        !impl_->save_warning_until) {
        C2D_DrawRectSolid(kRailWidth, 0.0f, 0.85f, 320.0f - kRailWidth, 24.0f,
                          C2D_Color32(18, 72, 88, 255));
        C2D_DrawRectSolid(kRailWidth, 24.0f, 0.86f, 320.0f - kRailWidth, 2.0f,
                          C2D_Color32(94, 212, 245, 255));
        C2D_DrawText(&impl_->net_banner_text, C2D_WithColor | C2D_AlignCenter,
                     kRailWidth + (320.0f - kRailWidth) * 0.5f, 5.0f, 0.9f, 0.42f, 0.42f,
                     C2D_Color32(252, 248, 220, 255));
    }
    if (impl_->save_warning_until) {
        C2D_DrawRectSolid(0, 0, 0.9f, 320, 24, C2D_Color32(140, 27, 29, 255));
        C2D_DrawText(&impl_->save_warning, C2D_WithColor | C2D_AlignCenter,
                     160, 4, 1.0f, 0.5f, 0.5f, C2D_Color32(255, 255, 255, 255));
    }
}

} // namespace rd::ctr
