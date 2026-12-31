#include "app/autotest.hpp"
#include "backend/ctr_save.hpp"

#include <3ds.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>

namespace rd::ctr {
namespace {

// Leave time for the release and both bottom LCD buffers between taps.
constexpr int kTapInterval = 4;
constexpr int kCheatRows = 7;

void ensure_dir(const std::string& dir) {
    struct stat st{};
    if (stat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) return;
    mkdir(dir.c_str(), 0755);
}

std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 4);
    for (char ch : s) {
        if (ch == '"' || ch == '\\') {
            out.push_back('\\');
            out.push_back(ch);
        } else if (static_cast<unsigned char>(ch) >= 0x20) {
            out.push_back(ch);
        }
    }
    return out;
}

} // namespace

bool CtrAutoTest::load_if_present(const char* cfg_path) {
    if (!cfg_path) return false;
    std::FILE* fp = std::fopen(cfg_path, "rb");
    if (!fp) return false;

    char line[256]{};
    while (std::fgets(line, sizeof(line), fp)) {
        std::string s(line);
        while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ')) {
            s.pop_back();
        }
        if (s.empty() || s[0] == '#') continue;
        const std::size_t eq = s.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = s.substr(0, eq);
        const std::string val = s.substr(eq + 1);
        if (key == "race_ticks") {
            target_race_ticks_ = std::max(30, std::atoi(val.c_str()));
        } else if (key == "max_ticks") {
            max_ticks_ = std::max(200, std::atoi(val.c_str()));
        } else if (key == "capture") {
            capture_enabled_ = (val != "0" && val != "false");
        } else if (key == "realtime") {
            realtime_ = val == "1" || val == "true";
        } else if (key == "debug_tab") {
            debug_tab_ = val == "1" || val == "true";
        } else if (key == "results") {
            results_test_ = val == "1" || val == "true";
        } else if (key == "net_role") {
            if (val == "host") net_role_ = rd::hal::INetworkTransport::Setup::host;
            else if (val == "join") net_role_ = rd::hal::INetworkTransport::Setup::join;
        } else if (key == "net_endpoint") {
            net_endpoint_ = val;
        } else if (key == "out_dir" && !val.empty()) {
            out_dir_ = val;
        } else if (key == "track") {
            target_track_ = std::clamp(std::atoi(val.c_str()), 0, 6);
        }
    }
    std::fclose(fp);

    ensure_dir(out_dir_);
    active_ = true;
    finished_ = false;
    stage_ = Stage::wait_lang;
    stage_ticks_ = 0;
    total_ticks_ = 0;
    return true;
}

const char* CtrAutoTest::stage_name() const noexcept {
    switch (stage_) {
        case Stage::wait_lang: return "wait_lang";
        case Stage::intro: return "intro";
        case Stage::main_menu: return "main_menu";
        case Stage::menu_touch: return "menu_touch";
        case Stage::menu_locks: return "menu_locks";
        case Stage::net_enter: return "net_enter";
        case Stage::select_single_race: return "select_single_race";
        case Stage::select_car: return "select_car";
        case Stage::select_track: return "select_track";
        case Stage::net_lobby: return "net_lobby";
        case Stage::wait_race_load: return "wait_race_load";
        case Stage::race_drive: return "race_drive";
        case Stage::pause: return "pause";
        case Stage::check_race: return "check_race";
        case Stage::results: return "results";
        case Stage::results_live: return "results_live";
        case Stage::done: return "done";
    }
    return "unknown";
}

void CtrAutoTest::queue_tap(rd::u32 button_mask) noexcept {
    tap_mask_ = button_mask;
    tap_phase_ = 1;
}

bool CtrAutoTest::scripted_touch(rd::u16& x, rd::u16& y) const noexcept {
    if (debug_tab() && stage_ == Stage::race_drive && stage_ticks_ == 0) {
        x = 26;
        y = 148;
        return true;
    }
    if (stage_ != Stage::menu_touch || stage_ticks_ % kTapInterval != 0) return false;
    const int tap = stage_ticks_ / kTapInterval;
    if (tap < 2) {
        x = 26;
        y = tap == 0 ? 90 : 32; // Disabled CAR, then Cheats.
    } else {
        const int row = (tap - 2) % kCheatRows;
        // Keep SURMULE on for the two tracks locked in a new profile.
        if (tap >= 2 + kCheatRows && row == 1 && target_track_ >= 5) return false;
        x = 170;
        y = static_cast<rd::u16>(44 + 30 * row);
    }
    return true;
}

void CtrAutoTest::capture_frame(const CtrVideoC3d& video, const char* filename, bool from_top_fb) {
    if (!capture_enabled_ || !filename) return;
    const std::string path = out_dir_ + "/" + filename;
    if (from_top_fb) {
        video.save_top_framebuffer_ppm(path.c_str());
    } else {
        video.save_last_frame_ppm(path.c_str());
    }
}

void CtrAutoTest::before_tick(const rd::EngineContext& ctx, CtrInput& input) {
    if (!active_ || finished_) return;

    rd::u32 held = 0;
    rd::u32 down = 0;

    if (tap_phase_ == 1) {
        held = tap_mask_;
        down = tap_mask_;
        tap_phase_ = 2;
    } else if (tap_phase_ == 2) {
        held = 0;
        down = 0;
        tap_mask_ = 0;
        tap_phase_ = 0;
    } else {
        switch (stage_) {
            case Stage::race_drive:
                if (ctx.game.in_race && !ctx.platform.race_paused) {
                    held = KEY_A;
                }
                break;
            default:
                break;
        }
    }

    input.set_scripted_input(true, held, down, 0, 0);
}

void CtrAutoTest::record_race_frame(int steps, bool drew_bottom, rd::u64 now_ms,
                                    const CtrAudio& audio) {
    // A framebuffer capture can stall the SD card after the driving sample.
    if (stage_ != Stage::race_drive) return;
    race_steps_ += steps;
    if (!last_bottom_ms_) last_bottom_ms_ = now_ms;
    max_bottom_gap_ms_ = std::max(max_bottom_gap_ms_, now_ms - last_bottom_ms_);
    if (drew_bottom) {
        last_bottom_ms_ = now_ms;
        ++bottom_draws_;
    }
    if (audio.available()) {
        const int blocks = static_cast<int>(audio.queued_blocks());
        if (min_sfx_blocks_ < 0 || blocks < min_sfx_blocks_) min_sfx_blocks_ = blocks;
    }
}

void CtrAutoTest::after_tick(rd::Engine& engine, const CtrVideoC3d& video, const CtrAudio& audio,
                             CtrCdAudio& cd_audio, CtrProfile& profile,
                             double tick_ms, double sim_ms, double rnd_ms, double lisa_ms,
                             double hud_ms, double gpu_ms, double gpu_conv_ms, double gpu_sync_ms,
                             double aud_ms, rd::u32 draw_cmds, bool pica_enabled,
                             double pica_build_ms, rd::u32 pica_tris, rd::u32 pica_batches,
                             rd::u64 linear_free_kib) {
    if (!active_ || finished_) return;
    const auto& ctx = engine.context();

    const bool presented = (video.present_count() > prev_presents_);
    prev_presents_ = video.present_count();

    ++total_ticks_;
    ++stage_ticks_;
    sum_tick_ms_ += tick_ms;
    max_tick_ms_ = std::max(max_tick_ms_, tick_ms);
    min_linear_free_kib_ = std::min(min_linear_free_kib_, linear_free_kib);

    if (ctx.intro.elapsed > 0.0 || ctx.intro.started) {
        intro_frames_ = std::max(intro_frames_, ctx.intro.frame);
    }

    if (total_ticks_ >= max_ticks_) {
        error_ = std::string("Autotest timed out in stage ") + stage_name();
        write_report(ctx, video, audio, cd_audio, profile, false);
        finished_ = true;
        return;
    }

    if (ctx.platform.race_paused) {
        pause_reached_ = true;
        if (results_test_) {
            write_failure(ctx, video, audio, cd_audio, profile, "Unexpected Pause before Results");
            return;
        }
    }

    // Let any active tap finish its release tick before advancing state machine.
    if (tap_phase_ != 0) return;

    const bool in_intro = (ctx.intro.elapsed > 0.0) || ctx.intro.started;

    switch (stage_) {
        case Stage::wait_lang:
            if (video.present_count() > 0 && stage_ticks_ >= 6) {
                capture_frame(video, "01_lang.ppm");
                queue_tap(KEY_A);
                stage_ = Stage::intro;
                stage_ticks_ = 0;
            }
            break;

        case Stage::intro:
            if (in_intro) {
                const bool intro_visible = (ctx.intro.clip >= 1 || ctx.intro.frame >= 20) &&
                                           video.last_frame_has_content();
                if (intro_visible || stage_ticks_ >= 400) {
                    capture_frame(video, "02_intro.ppm");
                    queue_tap(KEY_START);
                    stage_ = Stage::main_menu;
                    stage_ticks_ = 0;
                }
            } else if (stage_ticks_ >= 30 && ctx.menu.active_page == 23) {
                // Intro disabled or finished immediately.
                stage_ = Stage::main_menu;
                stage_ticks_ = 0;
            }
            break;

        case Stage::main_menu:
            if (in_intro) {
                if (stage_ticks_ % 10 == 0) queue_tap(KEY_START);
                break;
            }
            if (ctx.menu.active_page == 23 && ctx.menu.control_delay == 0 &&
                ctx.menu.opening_timer == 0.0 && stage_ticks_ >= 20) {
                menu_reached_ = true;
                capture_frame(video, "03_menu.ppm", pica_enabled && ctx.menu_graphics.gpu_menu_active);
                stage_ = net_enabled() ? Stage::net_enter : Stage::menu_touch;
                stage_ticks_ = 0;
            }
            break;

        case Stage::menu_touch: {
            if (stage_ticks_ % kTapInterval != 0) break;
            const int taps = stage_ticks_ / kTapInterval;
            if (capture_enabled_ && (taps == 1 || taps == 5)) {
                const auto path = out_dir_ + (taps == 1 ? "/03_info.ppm" : "/03_cheats.ppm");
                video.save_bottom_framebuffer_ppm(path.c_str());
            }
            // The first pass checks each row, the second restores it.
            const int row_taps = taps - 2;
            for (int i = 0; i < kCheatRows; ++i) {
                const bool enabled = row_taps > i &&
                    (row_taps <= kCheatRows + i || (i == 1 && target_track_ >= 5));
                if (ctx.menu.codes[i] != enabled) {
                    write_failure(ctx, video, audio, cd_audio, profile,
                                  "Wrong cheat flag at row " + std::to_string(i));
                    return;
                }
            }
            if (row_taps == 2 * kCheatRows) {
                stage_ = Stage::menu_locks;
                menu_lock_step_ = 0;
                menu_lock_wait_ = 0;
                stage_ticks_ = 0;
            }
            break;
        }

        case Stage::menu_locks: {
            if (ctx.menu.control_delay != 0) break;
            switch (menu_lock_step_) {
                case 0: // Main Menu -> Multi Player (page 20)
                    if (ctx.menu.active_page != 23) break;
                    if (ctx.menu.selected_item != 1) {
                        queue_tap(KEY_DDOWN);
                    } else {
                        queue_tap(KEY_A);
                        menu_lock_step_ = 1;
                        menu_lock_wait_ = 0;
                    }
                    break;
                case 1: // Verify Splitscreen (row 0) auto-skipped to Network (row 1)
                    if (ctx.menu.active_page != 20) break;
                    if (ctx.menu.selected_item != 1) {
                        write_failure(ctx, video, audio, cd_audio, profile,
                                      "Splitscreen was not auto-skipped on Multiplayer page");
                        return;
                    }
                    if (++menu_lock_wait_ < 4) break;
                    capture_frame(video, "03c_multiplayer.ppm",
                                  pica_enabled && ctx.menu_graphics.gpu_menu_active);
                    queue_tap(KEY_DUP);
                    menu_lock_step_ = 2;
                    menu_lock_wait_ = 0;
                    break;
                case 2: // Verify Up cannot reach locked Splitscreen row
                    if (ctx.menu.active_page != 20) break;
                    if (++menu_lock_wait_ < 2) break;
                    if (ctx.menu.selected_item != 1) {
                        write_failure(ctx, video, audio, cd_audio, profile,
                                      "Up moved onto locked Splitscreen row");
                        return;
                    }
                    queue_tap(KEY_B);
                    menu_lock_step_ = 3;
                    menu_lock_wait_ = 0;
                    break;
                case 3: // Main Menu -> Options (page 22)
                    if (ctx.menu.active_page != 23) break;
                    if (ctx.menu.selected_item != 2) {
                        queue_tap(KEY_DDOWN);
                    } else {
                        queue_tap(KEY_A);
                        menu_lock_step_ = 4;
                        menu_lock_wait_ = 0;
                    }
                    break;
                case 4: // Capture Options (page 22) and start stepping down
                    if (ctx.menu.active_page != 22) break;
                    if (++menu_lock_wait_ < 4) break;
                    capture_frame(video, "03d_options.ppm",
                                  pica_enabled && ctx.menu_graphics.gpu_menu_active);
                    queue_tap(KEY_DDOWN);
                    menu_lock_step_ = 5;
                    menu_lock_wait_ = 0;
                    break;
                case 5: // Step down to Player 1 Options (row 3), then test skipping row 4
                    if (ctx.menu.active_page != 22) break;
                    if (ctx.menu.selected_item == 4) {
                        write_failure(ctx, video, audio, cd_audio, profile,
                                      "Down landed on locked Player 2 Options row");
                        return;
                    }
                    if (ctx.menu.selected_item < 3) {
                        queue_tap(KEY_DDOWN);
                    } else if (ctx.menu.selected_item == 3) {
                        queue_tap(KEY_DDOWN);
                        menu_lock_step_ = 6;
                        menu_lock_wait_ = 0;
                    }
                    break;
                case 6: // Verify Down skipped row 4 (Player 2 Options) -> row 5 (Restore)
                    if (ctx.menu.active_page != 22) break;
                    if (++menu_lock_wait_ < 2) break;
                    if (ctx.menu.selected_item != 5) {
                        write_failure(ctx, video, audio, cd_audio, profile,
                                      "Down did not skip locked Player 2 Options row");
                        return;
                    }
                    queue_tap(KEY_DUP);
                    menu_lock_step_ = 7;
                    menu_lock_wait_ = 0;
                    break;
                case 7: // Verify Up skipped row 4 -> row 3 (Player 1 Options)
                    if (ctx.menu.active_page != 22) break;
                    if (++menu_lock_wait_ < 2) break;
                    if (ctx.menu.selected_item != 3) {
                        write_failure(ctx, video, audio, cd_audio, profile,
                                      "Up did not skip locked Player 2 Options row");
                        return;
                    }
                    queue_tap(KEY_B);
                    menu_lock_step_ = 8;
                    menu_lock_wait_ = 0;
                    break;
                case 8: // Back on Main Menu -> Single Player
                    if (ctx.menu.active_page != 23) break;
                    if (ctx.menu.selected_item != 0) {
                        queue_tap(KEY_DUP);
                    } else {
                        queue_tap(KEY_A);
                        stage_ = Stage::select_single_race;
                        stage_ticks_ = 0;
                    }
                    break;
            }
            break;
        }

        case Stage::net_enter:
            if (ctx.menu.control_delay != 0) break;
            if (ctx.menu.active_page == 23) {
                if (ctx.menu.selected_item != 1) {
                    queue_tap(KEY_DDOWN);
                } else {
                    queue_tap(KEY_A);
                }
            } else if (ctx.menu.active_page == 20) {
                // Splitscreen (row 0) is auto-skipped, leaving Network Game (row 1) selected.
                if (ctx.menu.selected_item != 1) {
                    write_failure(ctx, video, audio, cd_audio, profile,
                                  "Network Game row was not selected on Multiplayer page");
                    return;
                }
                queue_tap(KEY_A);
            } else if (ctx.menu.active_page == 18) {
                stage_ = Stage::select_single_race;
                stage_ticks_ = 0;
            } else if (ctx.menu.active_page == 16 || ctx.menu.active_page == 17) {
                stage_ = Stage::select_car;
                stage_ticks_ = 0;
            } else if (ctx.menu.active_page == 14) {
                stage_ = Stage::net_lobby;
                stage_ticks_ = 0;
            }
            break;

        case Stage::select_single_race:
            if (ctx.menu.active_page == 23 && ctx.menu.control_delay == 0 && stage_ticks_ >= 20) {
                queue_tap(KEY_A);
                stage_ticks_ = 0;
                break;
            }
            if (ctx.menu.active_page == 16 || ctx.menu.active_page == 17) {
                stage_ = Stage::select_car;
                stage_ticks_ = 0;
                break;
            }
            if (ctx.menu.active_page == 18 && ctx.menu.control_delay == 0) {
                if (ctx.menu.selected_item != 1) {
                    queue_tap(KEY_DDOWN);
                } else {
                    queue_tap(KEY_A);
                }
            }
            break;

        case Stage::select_car:
            if (ctx.menu.active_page == 14) {
                stage_ = Stage::net_lobby;
                stage_ticks_ = 0;
                break;
            }
            if (ctx.menu.active_page == 15) {
                stage_ = Stage::select_track;
                stage_ticks_ = 0;
                break;
            }
            if ((ctx.menu.active_page == 16 || ctx.menu.active_page == 17) &&
                ctx.menu.control_delay == 0 && stage_ticks_ >= 12) {
                if (!car_captured_) {
                    capture_frame(video, "03b_car_select.ppm",
                                  pica_enabled && ctx.menu_graphics.gpu_menu_active);
                    car_captured_ = true;
                }
                queue_tap(KEY_A);
            }
            break;

        case Stage::select_track:
            if (ctx.menu.active_page == 14) {
                stage_ = Stage::net_lobby;
                stage_ticks_ = 0;
                break;
            }
            if (ctx.game.in_race != 0 && ctx.world.timing.active) {
                race_reached_ = true;
                stage_ = Stage::race_drive;
                stage_ticks_ = 0;
                break;
            }
            if (ctx.menu.active_page == 15 && ctx.menu.control_delay == 0) {
                if (target_track_ >= ctx.menu.course_count()) {
                    write_failure(ctx, video, audio, cd_audio, profile, "Requested track stayed locked");
                    break;
                }
                if (stage_ticks_ < 2) break;
                if (ctx.menu.selected_item < target_track_) {
                    queue_tap(KEY_DDOWN);
                } else if (ctx.menu.selected_item > target_track_) {
                    queue_tap(KEY_DUP);
                } else {
                    queue_tap(KEY_A);
                    stage_ = net_enabled() ? Stage::net_lobby : Stage::wait_race_load;
                    stage_ticks_ = 0;
                }
            }
            break;

        case Stage::net_lobby:
            if (ctx.game.in_race != 0 && ctx.world.timing.active) {
                race_reached_ = true;
                stage_ = Stage::race_drive;
                stage_ticks_ = 0;
                break;
            }
            if (ctx.menu.active_page == 14) {
                net_peers_seen_ = std::max(net_peers_seen_, static_cast<int>(ctx.menu.session.peers));
                if (ctx.menu.session.peers > 0) {
                    ++lobby_peer_ticks_;
                }
                if (ctx.menu.session.peers > 0 && lobby_peer_ticks_ >= 8) {
                    if (!lobby_captured_) {
                        capture_frame(video, "03e_lobby.ppm",
                                      pica_enabled && ctx.menu_graphics.gpu_menu_active);
                        if (capture_enabled_) {
                            const auto path = out_dir_ + "/03e_lobby_bottom.ppm";
                            video.save_bottom_framebuffer_ppm(path.c_str());
                        }
                        lobby_captured_ = true;
                    }
                    if (ctx.menu.session.mode == 3 && ctx.menu.control_delay == 0 &&
                        ctx.menu.pending_callback == 0 && lobby_peer_ticks_ >= 16) {
                        queue_tap(KEY_A);
                        stage_ = Stage::wait_race_load;
                        stage_ticks_ = 0;
                    }
                }
            }
            break;

        case Stage::wait_race_load:
            if (ctx.game.in_race != 0 && ctx.world.timing.active) {
                race_reached_ = true;
                stage_ = Stage::race_drive;
                stage_ticks_ = 0;
            } else if (!net_enabled() && ctx.menu.active_page == 15 &&
                       ctx.menu.control_delay == 0 && stage_ticks_ >= 15) {
                queue_tap(KEY_A);
                stage_ticks_ = 0;
            }
            break;

        case Stage::race_drive:
            if (ctx.game.in_race != 0) {
                race_reached_ = true;
                if (!ctx.world.physics.empty()) {
                    const double spd = std::abs(ctx.world.physics[0].speed);
                    peak_speed_ = std::max(peak_speed_, spd);
                }
                if (presented) {
                    ++race_ticks_;
                    race_sum_tick_ms_ += tick_ms;
                    race_max_tick_ms_ = std::max(race_max_tick_ms_, tick_ms);
                    race_sum_sim_ms_ += sim_ms;
                    race_sum_rnd_ms_ += rnd_ms;
                    race_sum_lisa_ms_ += lisa_ms;
                    race_sum_hud_ms_ += hud_ms;
                    race_sum_gpu_ms_ += gpu_ms;
                    race_sum_gpu_conv_ms_ += gpu_conv_ms;
                    race_sum_gpu_sync_ms_ += gpu_sync_ms;
                    race_sum_aud_ms_ += aud_ms;
                    race_max_aud_ms_ = std::max(race_max_aud_ms_, aud_ms);
                    race_sum_draw_cmds_ += draw_cmds;
                    pica_enabled_ = pica_enabled;
                    race_sum_pica_ms_ += pica_build_ms;
                    race_sum_pica_tris_ += pica_tris;
                    race_sum_pica_batches_ += pica_batches;
                    if (!ctx.world.physics.empty() && std::abs(ctx.world.physics[0].speed) > 5.0) {
                        ++rolling_ticks_;
                    }
                    const bool ready = (rolling_ticks_ >= 10 && race_ticks_ >= target_race_ticks_) ||
                                       (race_ticks_ >= std::max(target_race_ticks_ * 2, 400));
                    if (ready) {
                        if (!race_captured_) {
                            capture_frame(video, "04_race.ppm", pica_enabled);
                            stereo_active_ = pica_enabled && video.stereo_active();
                            if (stereo_active_ && capture_enabled_) {
                                const auto path = out_dir_ + "/04_race_right.ppm";
                                video.save_top_framebuffer_ppm(path.c_str(), true);
                            }
                            if (capture_enabled_) {
                                const auto path = out_dir_ + "/04_race_bottom.ppm";
                                video.save_bottom_framebuffer_ppm(path.c_str());
                            }
                            race_captured_ = true;
                        }
                        // Pause would prepare the shared overlay before Results.
                        if (!results_test_) queue_tap(KEY_START);
                        stage_ = results_test_ ? Stage::check_race : Stage::pause;
                        stage_ticks_ = 0;
                    }
                }
            }
            break;

        case Stage::pause:
            if (!ctx.platform.race_paused) {
                if (stage_ticks_ >= 15 && stage_ticks_ % 15 == 0) queue_tap(KEY_START);
                break;
            }
            if (pause_elapsed_start_ < 0.0) {
                pause_elapsed_start_ = ctx.world.timing.elapsed;
            } else if (ctx.world.timing.elapsed > pause_elapsed_start_ + 0.01) {
                network_pause_ticked_ = true;
            }
            if (stage_ticks_ < (net_enabled() ? 15 : 5)) break;
            capture_frame(video, "05_pause.ppm", pica_enabled);
            [[fallthrough]];

        case Stage::check_race: {
            profile_saved_ = profile.store(engine) && profile.verify_saved_settings();
            if (!audio.available() && cd_audio.audio_track_count() > 0 &&
                cd_audio.mixed_music_frames() == 0) {
                rd::hal::CdTrackInfo info{};
                if (cd_audio.query_track(2, info)) {
                    const rd::i32 last = info.start_frame + info.length_frames - 1;
                    const rd::i32 start = std::min(info.start_frame + 150, last);
                    if (cd_audio.play_range(start, last)) {
                        std::array<rd::i16, 4096> scratch{};
                        for (int i = 0; i < 4; ++i) {
                            scratch.fill(0);
                            cd_audio.mix_into(scratch, audio.sample_rate());
                        }
                        cd_audio.stop();
                    }
                }
            }
            if (!profile_saved_) {
                error_ = "Profile did not round-trip";
            } else if (realtime_ && (!pica_enabled_ || race_steps_ == 0 || bottom_draws_ < 2)) {
                error_ = "Race clock or bottom display did not advance";
            } else if (realtime_ && max_bottom_gap_ms_ > (debug_tab_ ? 1200u : 500u)) {
                error_ = debug_tab_ ? "Debug display stalled for more than 1200 ms"
                                    : "Telemetry stalled for more than two refresh periods";
            } else if (realtime_ && audio.available() && min_sfx_blocks_ < 2) {
                error_ = "Low SFX queue after refill";
            }
            if (!results_test_ || !error_.empty()) {
                stage_ = Stage::done;
                write_report(ctx, video, audio, cd_audio, profile, error_.empty());
                finished_ = true;
                break;
            }

            auto& w = engine.context().world;
            if (!pica_enabled || w.racers.size() < 2) {
                write_failure(ctx, video, audio, cd_audio, profile, "Results test needs PICA and two racers");
                break;
            }
            // Let the normal finish sequence run between capture/profile I/O
            // and the first Results frame, including the camera and weather.
            auto& first = w.racers[0];
            first.completed_laps = 3;
            first.has_quit_or_finished = 1;
            first.finish_position = 1;
            w.begin_finish();
            w.finish_hud.age[0] = 0;
            stage_ = Stage::results;
            stage_ticks_ = 0;
            break;
        }

        case Stage::results: {
            const auto& board = ctx.world.results;
            if (!presented || board.page != 1) break;
            if (board.revealed == 0 && board.reveal_width == 319) {
                // A later finisher must invalidate the already drawn board.
                auto& second = engine.context().world.racers[1];
                second.completed_laps = 3;
                second.has_quit_or_finished = 1;
                second.finish_position = 2;
            } else if (board.revealed == 1 && board.reveal_width >= 140 && board.reveal_width < 240 &&
                       board_pixels_.empty()) {
                board_pixels_ = ctx.primary_surface.pixels;
                capture_frame(video, "06_results_reveal.ppm", true);
            } else if (board.revealed == 1 && board.reveal_width == 319) {
                stage_ = Stage::results_live;
                stage_ticks_ = 0;
            }
            break;
        }

        case Stage::results_live:
            // Give both LCD buffers time to receive the settled overlay.
            if (stage_ticks_ == 4) {
                if (board_pixels_.empty() || board_pixels_ == ctx.primary_surface.pixels) {
                    write_failure(ctx, video, audio, cd_audio, profile, "Second results row did not animate");
                    break;
                }
                board_pixels_ = ctx.primary_surface.pixels;
                capture_frame(video, "07_results.ppm", true);
            } else if (stage_ticks_ == 180) {
                if (board_pixels_ != ctx.primary_surface.pixels || !pica_enabled || !presented) {
                    write_failure(ctx, video, audio, cd_audio, profile, "Results board did not stay stable");
                    break;
                }
                capture_frame(video, "08_results_live.ppm", true);
                stage_ = Stage::done;
                write_report(ctx, video, audio, cd_audio, profile, true);
                finished_ = true;
            }
            break;

        case Stage::done:
            finished_ = true;
            break;
    }
}

void CtrAutoTest::write_failure(const rd::EngineContext& ctx, const CtrVideoC3d& video,
                                const CtrAudio& audio, const CtrCdAudio& cd_audio,
                                const CtrProfile& profile, const std::string& reason) {
    if (!active_ || finished_) return;
    error_ = reason;
    write_report(ctx, video, audio, cd_audio, profile, false);
    finished_ = true;
}

void CtrAutoTest::write_report(const rd::EngineContext& ctx, const CtrVideoC3d& video,
                               const CtrAudio& audio, const CtrCdAudio& cd_audio,
                               const CtrProfile& profile, bool passed) {
    ensure_dir(out_dir_);
    const std::string tmp = out_dir_ + "/report.json.tmp";
    const std::string dst = out_dir_ + "/report.json";

    const double avg_tick = (total_ticks_ > 0) ? (sum_tick_ms_ / total_ticks_) : 0.0;
    const double race_avg_tick = (race_ticks_ > 0) ? (race_sum_tick_ms_ / race_ticks_) : 0.0;
    const double race_avg_sim = (race_ticks_ > 0) ? (race_sum_sim_ms_ / race_ticks_) : 0.0;
    const double race_avg_rnd = (race_ticks_ > 0) ? (race_sum_rnd_ms_ / race_ticks_) : 0.0;
    const double race_avg_lisa = (race_ticks_ > 0) ? (race_sum_lisa_ms_ / race_ticks_) : 0.0;
    const double race_avg_hud = (race_ticks_ > 0) ? (race_sum_hud_ms_ / race_ticks_) : 0.0;
    const double race_avg_gpu = (race_ticks_ > 0) ? (race_sum_gpu_ms_ / race_ticks_) : 0.0;
    const double race_avg_gpu_conv = (race_ticks_ > 0) ? (race_sum_gpu_conv_ms_ / race_ticks_) : 0.0;
    const double race_avg_gpu_sync = (race_ticks_ > 0) ? (race_sum_gpu_sync_ms_ / race_ticks_) : 0.0;
    const double race_avg_aud = (race_ticks_ > 0) ? (race_sum_aud_ms_ / race_ticks_) : 0.0;
    const double race_avg_cmds =
        (race_ticks_ > 0) ? (static_cast<double>(race_sum_draw_cmds_) / race_ticks_) : 0.0;
    const double race_avg_pica_ms = (race_ticks_ > 0) ? (race_sum_pica_ms_ / race_ticks_) : 0.0;
    const double race_avg_pica_tris =
        (race_ticks_ > 0) ? (static_cast<double>(race_sum_pica_tris_) / race_ticks_) : 0.0;
    const double race_avg_pica_batches =
        (race_ticks_ > 0) ? (static_cast<double>(race_sum_pica_batches_) / race_ticks_) : 0.0;
    const rd::u64 min_lin = (min_linear_free_kib_ == ~rd::u64{0}) ? 0 : min_linear_free_kib_;

    std::FILE* fp = std::fopen(tmp.c_str(), "wb");
    if (!fp) return;

    std::fprintf(fp, "{\n");
    std::fprintf(fp, "  \"boot_ok\": true,\n");
    std::fprintf(fp, "  \"passed\": %s,\n", passed ? "true" : "false");
    std::fprintf(fp, "  \"is_new_3ds\": %s,\n", is_new_3ds_ ? "true" : "false");
    std::fprintf(fp, "  \"stage\": \"%s\",\n", stage_name());
    std::fprintf(fp, "  \"total_ticks\": %d,\n", total_ticks_);
    std::fprintf(fp, "  \"presents\": %llu,\n", static_cast<unsigned long long>(video.present_count()));
    std::fprintf(fp, "  \"mode_width\": %lu,\n", static_cast<unsigned long>(video.mode_width()));
    std::fprintf(fp, "  \"mode_height\": %lu,\n", static_cast<unsigned long>(video.mode_height()));
    std::fprintf(fp, "  \"intro_frames\": %d,\n", intro_frames_);
    std::fprintf(fp, "  \"menu_reached\": %s,\n", menu_reached_ ? "true" : "false");
    std::fprintf(fp, "  \"race_reached\": %s,\n", race_reached_ ? "true" : "false");
    std::fprintf(fp, "  \"track_index\": %ld,\n", static_cast<long>(ctx.world.track.index));
    std::fprintf(fp, "  \"race_ticks\": %d,\n", race_ticks_);
    std::fprintf(fp, "  \"realtime\": %s,\n", realtime_ ? "true" : "false");
    std::fprintf(fp, "  \"debug_tab\": %s,\n", debug_tab_ ? "true" : "false");
    std::fprintf(fp, "  \"results\": %s,\n", results_test_ ? "true" : "false");
    std::fprintf(fp, "  \"stereo_active\": %s,\n", stereo_active_ ? "true" : "false");
    std::fprintf(fp, "  \"race_steps\": %d,\n", race_steps_);
    std::fprintf(fp, "  \"bottom_draws\": %d,\n", bottom_draws_);
    std::fprintf(fp, "  \"max_bottom_gap_ms\": %llu,\n",
                 static_cast<unsigned long long>(max_bottom_gap_ms_));
    std::fprintf(fp, "  \"min_sfx_blocks\": %d,\n", min_sfx_blocks_);
    std::fprintf(fp, "  \"pause_reached\": %s,\n", pause_reached_ ? "true" : "false");
    std::fprintf(fp, "  \"peak_speed\": %.4f,\n", peak_speed_);
    std::fprintf(fp, "  \"avg_tick_ms\": %.3f,\n", avg_tick);
    std::fprintf(fp, "  \"max_tick_ms\": %.3f,\n", max_tick_ms_);
    std::fprintf(fp, "  \"race_avg_tick_ms\": %.3f,\n", race_avg_tick);
    std::fprintf(fp, "  \"race_max_tick_ms\": %.3f,\n", race_max_tick_ms_);
    std::fprintf(fp, "  \"race_avg_sim_ms\": %.3f,\n", race_avg_sim);
    std::fprintf(fp, "  \"race_avg_rnd_ms\": %.3f,\n", race_avg_rnd);
    std::fprintf(fp, "  \"race_avg_lisa_ms\": %.3f,\n", race_avg_lisa);
    std::fprintf(fp, "  \"race_avg_hud_ms\": %.3f,\n", race_avg_hud);
    std::fprintf(fp, "  \"race_avg_gpu_ms\": %.3f,\n", race_avg_gpu);
    std::fprintf(fp, "  \"race_avg_gpu_conv_ms\": %.3f,\n", race_avg_gpu_conv);
    std::fprintf(fp, "  \"race_avg_gpu_sync_ms\": %.3f,\n", race_avg_gpu_sync);
    std::fprintf(fp, "  \"race_avg_aud_ms\": %.3f,\n", race_avg_aud);
    std::fprintf(fp, "  \"race_max_aud_ms\": %.3f,\n", race_max_aud_ms_);
    std::fprintf(fp, "  \"race_avg_draw_cmds\": %.1f,\n", race_avg_cmds);
    std::fprintf(fp, "  \"pica_enabled\": %s,\n", pica_enabled_ ? "true" : "false");
    std::fprintf(fp, "  \"race_avg_pica_ms\": %.3f,\n", race_avg_pica_ms);
    std::fprintf(fp, "  \"race_avg_pica_tris\": %.1f,\n", race_avg_pica_tris);
    std::fprintf(fp, "  \"race_avg_pica_batches\": %.1f,\n", race_avg_pica_batches);
    std::fprintf(fp, "  \"min_linear_free_kib\": %llu,\n", static_cast<unsigned long long>(min_lin));
    std::fprintf(fp, "  \"audio_available\": %s,\n", audio.available() ? "true" : "false");
    std::fprintf(fp, "  \"audio_sample_rate\": %lu,\n", static_cast<unsigned long>(audio.sample_rate()));
    std::fprintf(fp, "  \"audio_mixed_frames\": %llu,\n", static_cast<unsigned long long>(audio.mixed_frames()));
    std::fprintf(fp, "  \"music_tracks\": %ld,\n", static_cast<long>(cd_audio.audio_track_count()));
    std::fprintf(fp, "  \"music_mixed_frames\": %llu,\n", static_cast<unsigned long long>(cd_audio.mixed_music_frames()));
    std::fprintf(fp, "  \"music_nonzero\": %s,\n", cd_audio.has_nonzero_output() ? "true" : "false");
    std::fprintf(fp, "  \"profile_saved\": %s,\n", profile_saved_ ? "true" : "false");
    std::fprintf(fp, "  \"profile_save_count\": %lu,\n", static_cast<unsigned long>(profile.save_count()));
    std::fprintf(fp, "  \"net_enabled\": %s,\n", net_enabled() ? "true" : "false");
    std::fprintf(fp, "  \"net_peers_seen\": %d,\n", net_peers_seen_);
    std::fprintf(fp, "  \"multiplayer_mode\": %ld,\n", static_cast<long>(ctx.world.settings.multiplayer_mode));
    std::fprintf(fp, "  \"network_pause_ticked\": %s,\n", network_pause_ticked_ ? "true" : "false");
    std::fprintf(fp, "  \"load_error\": \"%s\",\n", json_escape(ctx.world.load_error).c_str());
    std::fprintf(fp, "  \"error\": \"%s\"\n", json_escape(error_).c_str());
    std::fprintf(fp, "}\n");
    const bool written = !std::ferror(fp);
    if (std::fclose(fp) != 0 || !written) {
        std::remove(tmp.c_str());
        return;
    }
    promote_save(dst);
}

} // namespace rd::ctr
