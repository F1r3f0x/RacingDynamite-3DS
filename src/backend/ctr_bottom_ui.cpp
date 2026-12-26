#include "backend/ctr_bottom_ui.hpp"

#include <3ds.h>
#include <citro2d.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>

namespace rd::ctr {
namespace {

struct Rect {
    float x, y, w, h;
    bool contains(rd::u16 px, rd::u16 py) const noexcept {
        return static_cast<float>(px) >= x && static_cast<float>(px) < x + w &&
               static_cast<float>(py) >= y && static_cast<float>(py) < y + h;
    }
};

// 2 rows x 3 columns of finger-friendly 96x40 buttons on the 320x240 bottom screen.
constexpr std::array<Rect, 6> kButtons = {{
    {8.0f, 142.0f, 96.0f, 40.0f},   // 0: Render (PICA 3D / Software)
    {112.0f, 142.0f, 96.0f, 40.0f}, // 1: Aspect (Hor+ Full / 4:3)
    {216.0f, 142.0f, 96.0f, 40.0f}, // 2: Music (On / Muted)
    {8.0f, 190.0f, 96.0f, 40.0f},   // 3: View (Controls / Telemetry)
    {112.0f, 190.0f, 96.0f, 40.0f}, // 4: Pause / Back
    {216.0f, 190.0f, 96.0f, 40.0f}, // 5: Exit (two-tap confirm)
}};

// Interactive 2x3 action remap tiles + RESET button inside the main info card (y = 32..136).
constexpr std::array<Rect, 6> kRemapTiles = {{
    {14.0f, 37.0f, 142.0f, 21.0f},  // 0: Accelerate
    {164.0f, 37.0f, 142.0f, 21.0f}, // 1: Brake
    {14.0f, 62.0f, 142.0f, 21.0f},  // 2: Turbo
    {164.0f, 62.0f, 142.0f, 21.0f}, // 3: Look Back
    {14.0f, 87.0f, 142.0f, 21.0f},  // 4: Shift Up
    {164.0f, 87.0f, 142.0f, 21.0f}, // 5: Shift Down
}};
constexpr Rect kResetBtn{236.0f, 113.0f, 70.0f, 19.0f};

constexpr rd::u64 kExitConfirmWindowMs = 2500;

void draw_framed_box(float x, float y, float w, float h, ::u32 bg, ::u32 border) {
    C2D_DrawRectSolid(x, y, 0.0f, w, h, border);
    C2D_DrawRectSolid(x + 1.0f, y + 1.0f, 0.1f, w - 2.0f, h - 2.0f, bg);
}

} // namespace

struct CtrBottomUi::Impl {
    bool initialized = false;
    C2D_TextBuf text_buf = nullptr;

    BottomUiTelemetry telemetry{};
    CtrControlMap controls{};
    bool show_controls = false;
    int remapping_action = -1; // -1 = none, 0..5 = CtrAction
    int pressed_btn = -1;
    int pressed_tile = -1; // 0..5 = remap tile, 6 = reset button
    bool exit_armed = false;
    rd::u64 exit_arm_ms = 0;
    rd::u64 last_refresh_ms = 0;
    bool dirty = true;
    int redraw_frames = 2;

    // Parsed text items (rebuilt only on telemetry/UI refresh).
    C2D_Text hdr_title{};
    C2D_Text hdr_model{};
    C2D_Text hdr_fps{};

    static constexpr std::size_t kCardLines = 7;
    std::array<C2D_Text, kCardLines> card_lines{};
    std::array<::u32, kCardLines> card_colors{};
    std::size_t card_line_count = 0;

    std::array<C2D_Text, 6> btn_title{};
    std::array<C2D_Text, 6> btn_sub{};
    std::array<C2D_Text, 6> remap_labels{};
    std::array<C2D_Text, 6> remap_values{};
    C2D_Text remap_hint{};
    C2D_Text remap_reset{};

    void parse_text(C2D_Text& out, const char* str) {
        C2D_TextParse(&out, text_buf, str ? str : "");
        C2D_TextOptimize(&out);
    }

    void rebuild_text() {
        if (!text_buf) return;
        C2D_TextBufClear(text_buf);

        const ::u32 col_white = C2D_Color32(236, 240, 248, 255);
        const ::u32 col_muted = C2D_Color32(158, 174, 198, 255);
        const ::u32 col_cyan = C2D_Color32(94, 212, 245, 255);
        const ::u32 col_amber = C2D_Color32(252, 186, 68, 255);
        const ::u32 col_green = C2D_Color32(110, 224, 146, 255);

        parse_text(hdr_title, "RACING DYNAMITE 3DS");
        parse_text(hdr_model, telemetry.is_new_3ds ? "N3DS" : "O3DS");

        char buf[96]{};
        std::snprintf(buf, sizeof(buf), "%4.1f FPS", telemetry.fps);
        parse_text(hdr_fps, buf);

        card_line_count = 0;
        auto push_line = [&](const char* text, ::u32 color) {
            if (card_line_count >= kCardLines) return;
            parse_text(card_lines[card_line_count], text);
            card_colors[card_line_count] = color;
            ++card_line_count;
        };

        if (show_controls) {
            for (std::size_t i = 0; i < 6; ++i) {
                const auto action = static_cast<CtrAction>(i);
                parse_text(remap_labels[i], ctr_action_name(action));
                if (remapping_action == static_cast<int>(i)) {
                    parse_text(remap_values[i], "PRESS...");
                } else {
                    parse_text(remap_values[i], ctr_button_name(controls.button_for(action)));
                }
            }
            if (remapping_action >= 0) {
                parse_text(remap_hint, "Press A/B/X/Y/L/R/ZL/ZR");
            } else {
                parse_text(remap_hint, "Tap action to remap | SEL+L/R");
            }
            parse_text(remap_reset, "RESET");
        } else if (telemetry.in_race) {
            const int kmh = static_cast<int>(std::round(std::abs(telemetry.speed_metric) * 3.6));
            const int pos = std::max<int>(1, telemetry.rank + 1);
            const int lap = std::max<int>(1, telemetry.lap + 1);
            const int gear = std::max<int>(1, telemetry.gear + 1);
            std::snprintf(buf, sizeof(buf), "POS #%d   LAP %d   GEAR %d   %3d km/h",
                          pos, lap, gear, kmh);
            push_line(buf, col_amber);

            std::snprintf(buf, sizeof(buf), "Tick %4.1fms | S %3.1f  R %4.1f(L%4.1f)  A %3.1f",
                          telemetry.tick_ms, telemetry.sim_ms, telemetry.rnd_ms,
                          telemetry.lisa_ms, telemetry.aud_ms);
            push_line(buf, col_white);

            if (telemetry.pica_enabled) {
                std::snprintf(buf, sizeof(buf), "PICA 3D: %3.1fms | %lu tris (%lu batches)",
                              telemetry.pica_build_ms,
                              static_cast<unsigned long>(telemetry.pica_tris),
                              static_cast<unsigned long>(telemetry.pica_batches));
            } else {
                std::snprintf(buf, sizeof(buf), "GPU Conv %3.1f + Sync %4.1fms | Cmds %lu",
                              telemetry.gpu_conv_ms, telemetry.gpu_sync_ms,
                              static_cast<unsigned long>(telemetry.draw_cmds));
            }
            push_line(buf, col_cyan);

            char aud_part[32]{};
            if (telemetry.audio_available) {
                std::snprintf(aud_part, sizeof(aud_part), "ndsp %.1fkHz",
                              static_cast<double>(telemetry.audio_rate) / 1000.0);
            } else {
                std::snprintf(aud_part, sizeof(aud_part), "Silent");
            }

            char mus_part[32]{};
            if (telemetry.music_tracks <= 0) {
                std::snprintf(mus_part, sizeof(mus_part), "None");
            } else if (telemetry.music_muted) {
                std::snprintf(mus_part, sizeof(mus_part), "Muted");
            } else if (telemetry.music_playing) {
                const char* tag = telemetry.music_hw
                                      ? (telemetry.music_core == 1 ? "C1" : "HW")
                                      : "SW";
                std::snprintf(mus_part, sizeof(mus_part), "Trk %02ld (%s)",
                              static_cast<long>(telemetry.music_track), tag);
            } else {
                std::snprintf(mus_part, sizeof(mus_part), "Idle");
            }

            std::snprintf(buf, sizeof(buf), "Audio: %s | Music: %s", aud_part, mus_part);
            push_line(buf, col_green);

            std::snprintf(buf, sizeof(buf), "LinRAM: %lu KiB | %lux%lu | Saves: %lu",
                          static_cast<unsigned long>(telemetry.linram_free_kib),
                          static_cast<unsigned long>(telemetry.mode_w),
                          static_cast<unsigned long>(telemetry.mode_h),
                          static_cast<unsigned long>(telemetry.profile_saves));
            push_line(buf, col_muted);
        } else {
            std::snprintf(buf, sizeof(buf), "State: %s (Page %ld)  %lux%lu",
                          telemetry.state_label ? telemetry.state_label : "Menu",
                          static_cast<long>(telemetry.menu_page),
                          static_cast<unsigned long>(telemetry.mode_w),
                          static_cast<unsigned long>(telemetry.mode_h));
            push_line(buf, col_white);

            std::snprintf(buf, sizeof(buf), "Tick %4.1fms | GPU Conv %3.1f + Sync %4.1fms",
                          telemetry.tick_ms, telemetry.gpu_conv_ms, telemetry.gpu_sync_ms);
            push_line(buf, col_cyan);

            if (telemetry.audio_available) {
                std::snprintf(buf, sizeof(buf), "Audio: ndsp %.1f kHz  |  LinRAM: %lu KiB",
                              static_cast<double>(telemetry.audio_rate) / 1000.0,
                              static_cast<unsigned long>(telemetry.linram_free_kib));
            } else {
                std::snprintf(buf, sizeof(buf), "Audio: Silent (no dspfirm.cdc) | %lu KiB",
                              static_cast<unsigned long>(telemetry.linram_free_kib));
            }
            push_line(buf, col_green);

            if (telemetry.music_tracks <= 0) {
                std::snprintf(buf, sizeof(buf), "Music: No tracks in music/  |  Saves: %lu",
                              static_cast<unsigned long>(telemetry.profile_saves));
            } else if (telemetry.music_muted) {
                std::snprintf(buf, sizeof(buf), "Music: Muted (%ld tracks)  |  Saves: %lu",
                              static_cast<long>(telemetry.music_tracks),
                              static_cast<unsigned long>(telemetry.profile_saves));
            } else if (telemetry.music_playing) {
                const char* tag = telemetry.music_hw
                                      ? (telemetry.music_core == 1 ? "C1" : "HW")
                                      : "SW";
                std::snprintf(buf, sizeof(buf), "Music: Track %02ld (%s)  |  Saves: %lu",
                              static_cast<long>(telemetry.music_track), tag,
                              static_cast<unsigned long>(telemetry.profile_saves));
            } else {
                std::snprintf(buf, sizeof(buf), "Music: %ld tracks ready  |  Saves: %lu",
                              static_cast<long>(telemetry.music_tracks),
                              static_cast<unsigned long>(telemetry.profile_saves));
            }
            push_line(buf, col_white);

            push_line("Tip: Edit driver name uses native 3DS keyboard.", col_muted);
        }

        // Button labels.
        parse_text(btn_title[0], "RENDER");
        parse_text(btn_sub[0], telemetry.pica_enabled ? "PICA 3D" : "Software");

        parse_text(btn_title[1], "ASPECT");
        parse_text(btn_sub[1], telemetry.wide_aspect ? "Hor+ Full" : "4:3");

        parse_text(btn_title[2], "MUSIC");
        parse_text(btn_sub[2],
                   telemetry.music_tracks <= 0 ? "None"
                                               : (telemetry.music_muted ? "Muted" : "On"));

        parse_text(btn_title[3], "VIEW");
        parse_text(btn_sub[3], show_controls ? "Telemetry" : "Controls");

        parse_text(btn_title[4], telemetry.in_race ? (telemetry.paused ? "RESUME" : "PAUSE") : "BACK");
        parse_text(btn_sub[4], telemetry.in_race ? "START" : "Esc");

        parse_text(btn_title[5], exit_armed ? "EXIT?" : "EXIT");
        parse_text(btn_sub[5], exit_armed ? "Tap Again" : "Homebrew");

        dirty = false;
        redraw_frames = 2;
    }
};

CtrBottomUi::CtrBottomUi() : impl_(std::make_unique<Impl>()) {}

CtrBottomUi::~CtrBottomUi() {
    shutdown();
}

bool CtrBottomUi::init() {
    if (impl_->initialized) return true;
    impl_->text_buf = C2D_TextBufNew(2048);
    if (!impl_->text_buf) return false;
    impl_->initialized = true;
    impl_->dirty = true;
    impl_->redraw_frames = 2;
    impl_->rebuild_text();
    return true;
}

void CtrBottomUi::shutdown() {
    if (!impl_ || !impl_->initialized) return;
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
    return impl_ && impl_->initialized && impl_->show_controls && impl_->remapping_action >= 0;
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

void CtrBottomUi::mark_dirty() noexcept {
    if (impl_) {
        impl_->dirty = true;
        impl_->redraw_frames = 2;
    }
}

bool CtrBottomUi::needs_redraw() const noexcept {
    return impl_ && impl_->initialized && impl_->redraw_frames > 0;
}

void CtrBottomUi::consume_redraw() noexcept {
    if (impl_ && impl_->redraw_frames > 0) {
        --impl_->redraw_frames;
    }
}

BottomUiActions CtrBottomUi::handle_touch(bool down, bool held, rd::u16 x, rd::u16 y,
                                          rd::u64 now_ms, bool /*in_race*/) {
    BottomUiActions actions{};
    if (!impl_->initialized) return actions;

    // Auto-disarm exit confirmation after timeout.
    if (impl_->exit_armed && (now_ms - impl_->exit_arm_ms) >= kExitConfirmWindowMs) {
        impl_->exit_armed = false;
        impl_->dirty = true;
        impl_->redraw_frames = 2;
        actions.ui_dirty = true;
    }

    int hit = -1;
    int tile_hit = -1;
    if (held || down) {
        for (int i = 0; i < static_cast<int>(kButtons.size()); ++i) {
            if (kButtons[static_cast<std::size_t>(i)].contains(x, y)) {
                hit = i;
                break;
            }
        }
        if (hit < 0 && impl_->show_controls) {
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

    if (impl_->pressed_btn != hit || impl_->pressed_tile != tile_hit) {
        impl_->pressed_btn = hit;
        impl_->pressed_tile = tile_hit;
        impl_->redraw_frames = 2;
        actions.ui_dirty = true;
    }

    if (down && tile_hit >= 0) {
        if (impl_->exit_armed) impl_->exit_armed = false;
        if (tile_hit < 6) {
            // Tapping the active action cancels; tapping another action starts listening for it.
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

    if (down && hit >= 0) {
        // Any non-Exit tap disarms Exit confirmation.
        if (hit != 5 && impl_->exit_armed) {
            impl_->exit_armed = false;
        }
        // Any bottom button tap cancels an active remap prompt.
        if (impl_->remapping_action >= 0) {
            impl_->remapping_action = -1;
        }
        switch (hit) {
            case 0:
                actions.toggle_renderer = true;
                break;
            case 1:
                actions.toggle_aspect = true;
                break;
            case 2:
                if (impl_->telemetry.music_tracks > 0) {
                    actions.toggle_music_mute = true;
                }
                break;
            case 3:
                impl_->show_controls = !impl_->show_controls;
                break;
            case 4:
                actions.toggle_pause = true;
                break;
            case 5:
                if (impl_->exit_armed) {
                    actions.request_exit = true;
                    impl_->exit_armed = false;
                } else {
                    impl_->exit_armed = true;
                    impl_->exit_arm_ms = now_ms;
                }
                break;
            default:
                break;
        }
        impl_->dirty = true;
        impl_->redraw_frames = 2;
        actions.ui_dirty = true;
    }

    return actions;
}

void CtrBottomUi::update_telemetry(const BottomUiTelemetry& t, rd::u64 now_ms) {
    if (!impl_->initialized) return;

    const bool state_changed =
        impl_->telemetry.in_race != t.in_race ||
        impl_->telemetry.paused != t.paused ||
        impl_->telemetry.pica_enabled != t.pica_enabled ||
        impl_->telemetry.wide_aspect != t.wide_aspect ||
        impl_->telemetry.linear_filter != t.linear_filter ||
        impl_->telemetry.music_muted != t.music_muted ||
        impl_->telemetry.menu_page != t.menu_page;

    impl_->telemetry = t;

    const rd::u64 refresh_ms = (t.in_race && !t.paused) ? 500u : 200u;
    if (impl_->dirty || state_changed || (now_ms - impl_->last_refresh_ms) >= refresh_ms) {
        impl_->last_refresh_ms = now_ms;
        impl_->rebuild_text();
    }
}

void CtrBottomUi::draw() const {
    if (!impl_->initialized) return;

    // Header bar (0..26) with orange accent underline.
    C2D_DrawRectSolid(0.0f, 0.0f, 0.0f, 320.0f, 25.0f, C2D_Color32(22, 30, 46, 255));
    C2D_DrawRectSolid(0.0f, 25.0f, 0.1f, 320.0f, 2.0f, C2D_Color32(232, 93, 4, 255));

    C2D_DrawText(&impl_->hdr_title, C2D_WithColor, 8.0f, 5.0f, 0.5f, 0.48f, 0.48f,
                 C2D_Color32(248, 250, 252, 255));

    // Hardware badge pill.
    const ::u32 badge_bg = impl_->telemetry.is_new_3ds ? C2D_Color32(34, 110, 74, 255)
                                                       : C2D_Color32(46, 78, 128, 255);
    C2D_DrawRectSolid(200.0f, 4.0f, 0.2f, 42.0f, 17.0f, badge_bg);
    C2D_DrawText(&impl_->hdr_model, C2D_WithColor | C2D_AlignCenter, 221.0f, 6.0f, 0.5f, 0.40f,
                 0.40f, C2D_Color32(240, 246, 255, 255));

    C2D_DrawText(&impl_->hdr_fps, C2D_WithColor, 248.0f, 5.0f, 0.5f, 0.46f, 0.46f,
                 C2D_Color32(252, 186, 68, 255));

    // Main info card (y = 32..136).
    draw_framed_box(8.0f, 32.0f, 304.0f, 104.0f, C2D_Color32(24, 33, 48, 255),
                    C2D_Color32(48, 64, 90, 255));

    if (impl_->show_controls) {
        for (std::size_t i = 0; i < kRemapTiles.size(); ++i) {
            const auto& r = kRemapTiles[i];
            const bool active = (impl_->remapping_action == static_cast<int>(i));
            const bool pressed = (impl_->pressed_tile == static_cast<int>(i));
            ::u32 bg = C2D_Color32(30, 42, 62, 255);
            ::u32 border = C2D_Color32(62, 84, 118, 255);
            ::u32 lbl_col = C2D_Color32(210, 222, 240, 255);
            ::u32 val_col = C2D_Color32(252, 186, 68, 255);
            if (active || pressed) {
                bg = C2D_Color32(204, 82, 8, 255);
                border = C2D_Color32(255, 206, 138, 255);
                lbl_col = C2D_Color32(255, 255, 255, 255);
                val_col = C2D_Color32(255, 246, 210, 255);
            }
            draw_framed_box(r.x, r.y, r.w, r.h, bg, border);
            C2D_DrawText(&impl_->remap_labels[i], C2D_WithColor, r.x + 6.0f, r.y + 4.0f, 0.5f,
                         0.40f, 0.40f, lbl_col);
            C2D_DrawText(&impl_->remap_values[i], C2D_WithColor | C2D_AlignRight,
                         r.x + r.w - 6.0f, r.y + 4.0f, 0.5f, 0.42f, 0.42f, val_col);
        }

        const ::u32 hint_col = (impl_->remapping_action >= 0)
                                   ? C2D_Color32(252, 186, 68, 255)
                                   : C2D_Color32(94, 212, 245, 255);
        C2D_DrawText(&impl_->remap_hint, C2D_WithColor, 14.0f, 117.0f, 0.5f, 0.38f, 0.38f,
                     hint_col);

        const bool reset_pressed = (impl_->pressed_tile == 6);
        draw_framed_box(kResetBtn.x, kResetBtn.y, kResetBtn.w, kResetBtn.h,
                        reset_pressed ? C2D_Color32(204, 82, 8, 255)
                                      : C2D_Color32(52, 36, 44, 255),
                        reset_pressed ? C2D_Color32(255, 206, 138, 255)
                                      : C2D_Color32(138, 78, 86, 255));
        C2D_DrawText(&impl_->remap_reset, C2D_WithColor | C2D_AlignCenter,
                     kResetBtn.x + kResetBtn.w * 0.5f, kResetBtn.y + 3.5f, 0.5f, 0.39f, 0.39f,
                     C2D_Color32(248, 232, 234, 255));
    } else {
        const float line_y0 = 38.0f;
        const float line_step = 16.0f;
        const float scale = 0.41f;
        for (std::size_t i = 0; i < impl_->card_line_count; ++i) {
            C2D_DrawText(&impl_->card_lines[i], C2D_WithColor, 15.0f,
                         line_y0 + static_cast<float>(i) * line_step, 0.5f, scale, scale,
                         impl_->card_colors[i]);
        }
    }

    // Turbo bar at the bottom of the info card while racing (in Telemetry view).
    if (impl_->telemetry.in_race && !impl_->show_controls) {
        const float bar_x = 15.0f;
        const float bar_y = 122.0f;
        const float bar_w = 290.0f;
        const float bar_h = 8.0f;
        const float frac = std::clamp(static_cast<float>(impl_->telemetry.turbo_charge), 0.0f, 1.0f);
        C2D_DrawRectSolid(bar_x, bar_y, 0.2f, bar_w, bar_h, C2D_Color32(14, 18, 26, 255));
        if (frac > 0.01f) {
            const ::u32 bar_col =
                frac > 0.75f ? C2D_Color32(244, 114, 22, 255) : C2D_Color32(56, 189, 248, 255);
            C2D_DrawRectSolid(bar_x + 1.0f, bar_y + 1.0f, 0.3f, (bar_w - 2.0f) * frac, bar_h - 2.0f,
                              bar_col);
        }
    }

    // Touch buttons.
    for (int i = 0; i < static_cast<int>(kButtons.size()); ++i) {
        const auto& r = kButtons[static_cast<std::size_t>(i)];
        const bool pressed = (impl_->pressed_btn == i);

        ::u32 bg = C2D_Color32(32, 43, 64, 255);
        ::u32 border = C2D_Color32(66, 86, 118, 255);
        ::u32 title_col = C2D_Color32(236, 242, 252, 255);
        ::u32 sub_col = C2D_Color32(148, 174, 206, 255);

        if (i == 0 && impl_->telemetry.pica_enabled) {
            bg = C2D_Color32(30, 88, 66, 255);
            border = C2D_Color32(82, 206, 146, 255);
            sub_col = C2D_Color32(180, 248, 210, 255);
        } else if (i == 1 && impl_->telemetry.wide_aspect) {
            bg = C2D_Color32(34, 68, 98, 255);
            border = C2D_Color32(84, 168, 232, 255);
        } else if (i == 2) {
            if (impl_->telemetry.music_tracks <= 0) {
                bg = C2D_Color32(24, 30, 42, 255);
                border = C2D_Color32(42, 52, 68, 255);
                title_col = C2D_Color32(110, 120, 136, 255);
                sub_col = C2D_Color32(92, 102, 116, 255);
            } else if (impl_->telemetry.music_muted) {
                bg = C2D_Color32(92, 48, 28, 255);
                border = C2D_Color32(224, 128, 56, 255);
                sub_col = C2D_Color32(252, 198, 130, 255);
            }
        } else if (i == 3 && impl_->show_controls) {
            bg = C2D_Color32(34, 68, 98, 255);
            border = C2D_Color32(84, 168, 232, 255);
        } else if (i == 5) {
            if (impl_->exit_armed) {
                bg = C2D_Color32(148, 32, 32, 255);
                border = C2D_Color32(248, 108, 108, 255);
                sub_col = C2D_Color32(255, 224, 224, 255);
            } else {
                bg = C2D_Color32(58, 30, 36, 255);
                border = C2D_Color32(128, 64, 72, 255);
            }
        }

        if (pressed) {
            bg = C2D_Color32(232, 93, 4, 255);
            border = C2D_Color32(255, 200, 140, 255);
            title_col = C2D_Color32(255, 255, 255, 255);
            sub_col = C2D_Color32(255, 240, 220, 255);
        }

        draw_framed_box(r.x, r.y, r.w, r.h, bg, border);
        const float cx = r.x + r.w * 0.5f;
        C2D_DrawText(&impl_->btn_title[static_cast<std::size_t>(i)],
                     C2D_WithColor | C2D_AlignCenter, cx, r.y + 6.0f, 0.5f, 0.44f, 0.44f,
                     title_col);
        C2D_DrawText(&impl_->btn_sub[static_cast<std::size_t>(i)],
                     C2D_WithColor | C2D_AlignCenter, cx, r.y + 22.0f, 0.5f, 0.38f, 0.38f, sub_col);
    }
}

} // namespace rd::ctr
