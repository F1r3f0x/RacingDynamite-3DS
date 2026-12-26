#include "app/autotest.hpp"
#include "backend/ctr_audio.hpp"
#include "backend/ctr_backend.hpp"
#include "backend/ctr_bottom_ui.hpp"
#include "backend/ctr_cd_audio.hpp"
#include "backend/ctr_log.hpp"
#include "backend/ctr_menu_pica.hpp"
#include "backend/ctr_profile.hpp"
#include "backend/ctr_race_pica.hpp"
#include "backend/ctr_swkbd.hpp"
#include "backend/ctr_vfs.hpp"
#include "backend/ctr_video_c3d.hpp"

#include <rd/core/engine.hpp>
#include <rd/core/hal/network.hpp>
#include <rd/enhanced/enhanced_clock.hpp>
#include <rd/enhanced/interpolation.hpp>

#include <3ds.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <sys/stat.h>

// Reserve 512 KiB main thread stack (default 3DS stack is ~32 KiB) and 16 MiB linear FCRAM
// (~2x peak GPU/audio usage) so Old 3DS gets ~44 MiB application heap instead of libctru's
// default 24 MiB cap.
extern "C" {
::u32 __stacksize__ = 512 * 1024;
::u32 __ctru_linear_heap_size = 16 * 1024 * 1024;
}

namespace {

struct AptSuspendState {
    rd::ctr::CtrVideoC3d* video = nullptr;
    rd::ctr::CtrCdAudio* cd_audio = nullptr;
    rd::ctr::CtrBottomUi* bottom_ui = nullptr;
    bool suspended = false;
    bool just_resumed = false;
    bool pending_auto_pause = false;
    bool log_suspend = false;
    bool log_resume = false;
    APT_HookType last_suspend_type = APTHOOK_ONSUSPEND;
    APT_HookType last_resume_type = APTHOOK_ONRESTORE;
};

void apt_hook_cb(APT_HookType hook, void* param) {
    auto* st = static_cast<AptSuspendState*>(param);
    if (!st) return;
    switch (hook) {
    case APTHOOK_ONSUSPEND:
    case APTHOOK_ONSLEEP:
        if (!st->suspended) {
            st->suspended = true;
            st->last_suspend_type = hook;
            st->log_suspend = true;
            st->pending_auto_pause = true;
            if (st->video) st->video->on_suspend();
            if (st->cd_audio) st->cd_audio->set_suspended(true);
        }
        break;
    case APTHOOK_ONRESTORE:
    case APTHOOK_ONWAKEUP:
        st->suspended = false;
        st->just_resumed = true;
        st->last_resume_type = hook;
        st->log_resume = true;
        if (st->bottom_ui) st->bottom_ui->mark_dirty();
        if (st->cd_audio) st->cd_audio->set_suspended(false);
        break;
    case APTHOOK_ONEXIT:
        st->suspended = false;
        if (st->cd_audio) st->cd_audio->set_suspended(false);
        if (st->video) st->video->on_suspend();
        break;
    default:
        break;
    }
}

void wait_for_start_exit(const char* title, const char* line1, const char* line2) {
    PrintConsole bottom_console{};
    consoleInit(GFX_BOTTOM, &bottom_console);
    std::printf("\x1b[2J\x1b[1;1H");
    std::printf("Racing Dynamite 3DS\n");
    std::printf("===================\n\n");
    std::printf("%s\n\n", title);
    if (line1) std::printf("%s\n", line1);
    if (line2) std::printf("%s\n", line2);
    std::printf("\nPress START to exit.\n");
    while (aptMainLoop()) {
        hidScanInput();
        if (hidKeysDown() & KEY_START) break;
        gfxFlushBuffers();
        gfxSwapBuffers();
        gspWaitForVBlank();
    }
}

void enforce_pica_graphics_options(rd::EngineContext& ctx, bool pica_enabled) noexcept {
    constexpr rd::u32 kPicaLockedGraphicsMask = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3);
    ctx.menu.locked_graphics_mask = pica_enabled ? kPicaLockedGraphicsMask : 0u;
    if (!pica_enabled) return;
    ctx.menu.values[10][0] = 0; // Resolution: 320x200
    ctx.menu.values[10][1] = 3; // Screen Size: Full (screen_size = 3 - values[10][1])
    ctx.menu.values[10][2] = 0; // Mipmap: Off (PICA200 always uploads mip 0)
    ctx.menu.values[10][3] = 1; // Persp. Correction: On (always hardware perspective-correct)
    ctx.world.settings.resolution_mode = 0;
    ctx.world.settings.screen_size = 0;
    ctx.world.settings.mipmapping_enabled = 0;
    ctx.world.settings.perspective_detail = 1;
    if (ctx.menu.active_page == 10 && ctx.menu.selected_item < 4) {
        ctx.menu.selected_item = ctx.menu.previous_selection = ctx.menu.selections[10] = 4;
        ctx.menu.motion.redraw = 1;
    }
}

uint32_t fnv1a_pixels_hash(std::span<const rd::u8> pixels) noexcept {
    uint32_t h = 2166136261u;
    const std::size_t words = pixels.size() >> 2;
    const rd::u8* p = pixels.data();
    for (std::size_t i = 0; i < words; ++i, p += 4) {
        uint32_t w = 0;
        std::memcpy(&w, p, 4);
        h ^= w;
        h *= 16777619u;
    }
    const std::size_t tail = pixels.size() & 3u;
    for (std::size_t i = 0; i < tail; ++i) {
        h ^= static_cast<uint32_t>(p[i]);
        h *= 16777619u;
    }
    return h;
}

const char* describe_state(const rd::EngineContext& ctx) noexcept {
    if (ctx.intro.elapsed > 0.0 || ctx.intro.started) return "Intro";
    if (ctx.game.in_race) {
        if (ctx.platform.race_paused) return "Paused";
        if (ctx.world.results.page != 0) return "Results";
        return "Race";
    }
    return "Menu";
}

} // namespace

int main(int, char**) {
    // Enable 804 MHz + L2 cache on New 3DS (safe no-op on Old 3DS) and unlock
    // up to 30% of Core 1 (system core) for background OGG music decoding.
    osSetSpeedupEnable(true);
    APT_SetAppCpuTimeLimit(30);

    gfxInitDefault();

    bool is_new_3ds = false;
    APT_CheckNew3DS(&is_new_3ds);
    if (is_new_3ds) {
        APT_SetAppCpuTimeLimit(50);
    }

    rd::ctr::CtrAutoTest autotest;
    if (autotest.load_if_present()) {
        autotest.set_hardware_info(is_new_3ds);
    }

    if (autotest.active()) {
        const std::string log_path = autotest.out_dir() + "/debug.log";
        rd::ctr::log_open(log_path.c_str(), false);
    } else {
        rd::ctr::log_open("sdmc:/3ds/RacingDynamite/debug.log", true);
    }
    {
        const auto m = rd::ctr::query_mem_stats();
        rd::ctr::log_printf("BOOT",
                            "Racing Dynamite 3DS | model=%s autotest=%d net_log=%d stack=%lu KiB "
                            "heap=%lu/%lu KiB lin_free=%lu/%lu KiB vram_free=%lu KiB",
                            is_new_3ds ? "New3DS" : "Old3DS", autotest.active() ? 1 : 0,
                            rd::ctr::log_net_connected() ? 1 : 0,
                            static_cast<unsigned long>(__stacksize__ / 1024u),
                            static_cast<unsigned long>(m.heap_used_kib),
                            static_cast<unsigned long>(m.heap_total_kib),
                            static_cast<unsigned long>(m.linear_free_kib),
                            static_cast<unsigned long>(m.linear_total_kib),
                            static_cast<unsigned long>(m.vram_free_kib));
    }

    const std::string profile_dir =
        autotest.active() ? autotest.profile_dir() : "sdmc:/3ds/RacingDynamite/profile";

    rd::ctr::CtrVfs vfs("sdmc:/3ds/RacingDynamite/data", profile_dir);
    if (!vfs.has_required_data()) {
        rd::ctr::log_printf("BOOT", "ERROR: missing required Ignition data in sdmc:/3ds/RacingDynamite/data");
        rd::ctr::log_close();
        wait_for_start_exit(
            "Missing Ignition game data!",
            "Expected: sdmc:/3ds/RacingDynamite/data/",
            "Run ./dev prepare-assets <GOG_DIR> --azahar");
        gfxExit();
        return 0;
    }

    rd::ctr::CtrVideoC3d video;
    if (!video.open()) {
        rd::ctr::log_printf("BOOT", "ERROR: CtrVideoC3d::open() failed");
        rd::ctr::log_close();
        wait_for_start_exit(
            "Failed to initialize citro3d/citro2d!",
            "Check GPU/VRAM availability.",
            nullptr);
        gfxExit();
        return 1;
    }

    rd::ctr::CtrBottomUi bottom_ui;
    const bool bottom_ok = bottom_ui.init();
    if (bottom_ok) {
        video.set_bottom_drawer([&] { bottom_ui.draw(); });
    }
    rd::ctr::log_printf("INIT", "bottom_ui=%d", bottom_ok ? 1 : 0);

    rd::ctr::CtrRaceRendererPica pica_race;
    const bool pica_ready = pica_race.init();
    bool pica_enabled = pica_ready;
    rd::ctr::CtrMenuRendererPica pica_menu;
    const bool pica_menu_ready = pica_menu.init();
    rd::ctr::log_printf("INIT", "pica_race=%d pica_menu=%d", pica_ready ? 1 : 0,
                        pica_menu_ready ? 1 : 0);

    rd::ctr::CtrAudio audio;
    audio.open(is_new_3ds ? 44100u : 22050u);
    rd::ctr::log_printf("INIT", "audio=%d rate=%lu Hz (ndsp ch 0 polyphase)",
                        audio.available() ? 1 : 0,
                        static_cast<unsigned long>(audio.sample_rate()));

    rd::ctr::CtrCdAudio cd_audio("sdmc:/3ds/RacingDynamite/music");
    cd_audio.probe_media();
    if (audio.available() && cd_audio.media_present()) {
        cd_audio.attach_ndsp_channel(1);
    }
    rd::ctr::log_printf("INIT", "music media=%d tracks=%ld hw=%d core=%d",
                        cd_audio.media_present() ? 1 : 0,
                        static_cast<long>(cd_audio.audio_track_count()),
                        cd_audio.hw_streaming() ? 1 : 0, cd_audio.hw_thread_core());

    rd::ctr::CtrVfs texture_cache(profile_dir, profile_dir);
    rd::ctr::CtrClock real_clock;
    rd::enhanced::EnhancedClock enh_clock;
    rd::enhanced::InterpolationState interp;
    rd::ctr::CtrInput input;
    rd::hal::NullNetworkTransport null_net;

    // EngineContext is large; always allocate on the heap on 3DS.
    auto ctx = std::make_unique<rd::EngineContext>();
    ctx->services.clock = &enh_clock;
    ctx->services.video = &video;
    ctx->services.input = &input;
    ctx->services.vfs = &vfs;
    ctx->services.texture_cache = &texture_cache;
    if (audio.available()) {
        ctx->services.audio = &audio;
        ctx->services.audio_device_failed = false;
    } else {
        ctx->services.audio = nullptr;
        ctx->services.audio_device_failed = true;
    }
    ctx->services.cd_audio = &cd_audio;
    ctx->services.automatic_music = audio.available();
    ctx->services.network = &null_net;

    rd::Engine engine(*ctx);
    if (!engine.init()) {
        rd::ctr::log_printf("INIT", "ERROR: engine.init() failed: %s",
                            ctx->world.load_error.empty() ? "(none)" : ctx->world.load_error.c_str());
        rd::ctr::log_close();
        audio.close();
        pica_race.shutdown();
        bottom_ui.shutdown();
        video.close();
        wait_for_start_exit(
            "Engine initialization failed!",
            ctx->world.load_error.empty() ? "Check data/ integrity." : ctx->world.load_error.c_str(),
            nullptr);
        gfxExit();
        return 1;
    }

    rd::ctr::CtrProfile profile(profile_dir);
    const bool loaded_profile = profile.load(engine);
    if (!loaded_profile) {
        // Default fresh 3DS profile to Joystick Mode 1.
        ctx->menu.values[12][2] = 1;
    }
    // Always lock software-only Graphics options while PICA200 3D is active.
    enforce_pica_graphics_options(*ctx, pica_enabled);

    const std::string controls_path = std::string(profile_dir) + "/controls.cfg";
    rd::ctr::CtrControlMap control_map = rd::ctr::CtrControlMap::defaults();
    const bool loaded_controls = rd::ctr::load_control_map(controls_path, control_map);
    input.set_controls(control_map);
    bottom_ui.set_controls(control_map);
    rd::ctr::log_printf("INIT",
                        "controls=%s (gas=%s brk=%s trb=%s bak=%s up=%s dn=%s)",
                        loaded_controls ? "cfg" : "default",
                        rd::ctr::ctr_button_name(control_map.accelerate),
                        rd::ctr::ctr_button_name(control_map.brake),
                        rd::ctr::ctr_button_name(control_map.turbo),
                        rd::ctr::ctr_button_name(control_map.rear_view),
                        rd::ctr::ctr_button_name(control_map.shift_up),
                        rd::ctr::ctr_button_name(control_map.shift_down));
    {
        const auto m = rd::ctr::query_mem_stats();
        rd::ctr::log_printf("INIT",
                            "engine=ok profile=%d res_mode=%ld | heap=%lu/%lu KiB lin_free=%lu KiB vram_free=%lu KiB",
                            loaded_profile ? 1 : 0,
                            static_cast<long>(ctx->world.settings.resolution_mode),
                            static_cast<unsigned long>(m.heap_used_kib),
                            static_cast<unsigned long>(m.heap_total_kib),
                            static_cast<unsigned long>(m.linear_free_kib),
                            static_cast<unsigned long>(m.vram_free_kib));
    }
    engine.on_menu_settings_applied = [&] { profile.store(engine); };
    engine.on_best_trial = [&](const rd::formats::GstGhost& best) { profile.save_trial(best); };

    ctx->intro.requested = true;

    rd::u64 render_start_ns = 0;
    rd::u64 viewport_done_ns = 0;
    engine.on_entry = [&](std::string_view name, rd::u32) {
        if (name == "Race_RenderViewportFrame") {
            render_start_ns = real_clock.monotonic_ns();
        }
    };
    engine.on_viewport = [&](std::size_t) {
        viewport_done_ns = real_clock.monotonic_ns();
    };

    rd::u64 prev_loop_ns = real_clock.monotonic_ns();
    constexpr rd::u64 k3dsVblankNs = 16'713'600ull; // 59.8315 Hz 3DS LCD VBlank
    rd::u32 prev_race_vb = 0;
    bool has_race_vb = false;
    rd::u64 prev_present_ns = 0;
    double ft_min_ms = 1e9;
    double ft_max_ms = 0.0;
    rd::u32 ft_over19 = 0;
    rd::u32 ft_over25 = 0;
    rd::u32 ft_count = 0;
    rd::u64 last_fps_ms = real_clock.real_ms();
    rd::u64 last_log_ms = last_fps_ms;
    rd::u64 last_shot_poll_ms = last_fps_ms;
    rd::u64 last_presents = 0;
    double fps = 0.0;
    double last_tick_ms = 0.0;
    double last_sim_ms = 0.0;
    double last_rnd_ms = 0.0;
    double last_lisa_ms = 0.0;
    double last_hud_ms = 0.0;
    double last_gpu_conv_ms = 0.0;
    double last_gpu_sync_ms = 0.0;
    double last_aud_ms = 0.0;
    rd::u64 last_ui_push_ms = 0;
    rd::ctr::MemStats cached_debug_mem{};
    rd::u64 last_debug_mem_ms = 0;
    rd::u32 last_draw_cmds = 0;
    bool was_pica_race = false;
    bool was_race_overlay = false;
    uint32_t last_overlay_hash = 0;
    bool was_paused_pica = false;
    bool prev_editing_name = false;
    bool save_after_name_commit = false;
    bool error_exit = false;
    const char* prev_state_label = nullptr;
    rd::i32 prev_menu_page = -1;
    rd::i32 prev_track_idx = -1;
    rd::i32 prev_results_page = -1;
    bool prev_in_race = false;
    bool prev_paused = false;
    bool prev_pica_active = false;
    bool interp_active = is_new_3ds;
    rd::u32 screenshot_seq = 0;
    rd::ctr::PicaRaceStats prev_pica_stats{};

    AptSuspendState apt_state{&video, &cd_audio, &bottom_ui};
    aptHookCookie apt_cookie{};
    aptHook(&apt_cookie, apt_hook_cb, &apt_state);

    while (aptMainLoop()) {
        bool force_ui_present = false;
        bool force_pause_step = false;
        if (apt_state.just_resumed) {
            apt_state.just_resumed = false;
            if (apt_state.log_suspend) {
                apt_state.log_suspend = false;
                rd::ctr::log_printf("APT", "suspended (hook=%d)",
                                    static_cast<int>(apt_state.last_suspend_type));
            }
            if (apt_state.log_resume) {
                apt_state.log_resume = false;
                rd::ctr::log_printf("APT", "resumed (hook=%d)",
                                    static_cast<int>(apt_state.last_resume_type));
            }
            prev_loop_ns = real_clock.monotonic_ns();
            has_race_vb = false;
            prev_present_ns = 0;
            last_fps_ms = real_clock.real_ms();
            last_presents = video.present_count();
            last_log_ms = last_fps_ms;
            ft_min_ms = 1e9;
            ft_max_ms = 0.0;
            ft_over19 = 0;
            ft_over25 = 0;
            ft_count = 0;
            enh_clock.reset_accumulator();
            interp.reset();
            audio.reset_clock();
            bottom_ui.mark_dirty();
            force_ui_present = true;
        }

        const rd::u64 loop_now_ns = real_clock.monotonic_ns();
        const rd::u64 dt_ns = (loop_now_ns >= prev_loop_ns) ? (loop_now_ns - prev_loop_ns) : 0ull;
        prev_loop_ns = loop_now_ns;

        const auto& w = ctx->world;
        const bool in_race = ctx->game.in_race != 0;
        const bool paused = ctx->platform.race_paused != 0;
        const auto page = w.results.page;
        const bool play_again = in_race && page != 0 && !paused && w.settings.game_mode != 0 &&
                                w.settings.multiplayer_mode != 4;
        constexpr rd::u8 yes_scans[6] = {21, 36, 31, 31, 36, 24};

        rd::ctr::CtrUiHints hints{};
        hints.in_race = in_race && !paused && page == 0;
        hints.confirm_prompt = in_race && (w.pause.prompt != 0 || play_again);
        hints.results_advance = in_race && !paused && !hints.confirm_prompt &&
                                page > 0 && page < 7 && w.settings.game_mode == 0;
        hints.remap_capture = !autotest.active() && bottom_ui.is_remapping();
        hints.confirm_yes_scan = yes_scans[std::min<rd::u32>(5u, w.settings.language_id)];
        if (!w.players.empty()) {
            hints.keyboard_mode = (w.players[0].input_device == 0);
            hints.p1_keys = w.players[0].key_bindings;
        } else {
            const auto& saved = ctx->menu.saved_settings();
            hints.keyboard_mode = (saved.player_control_device[0] == 0);
            hints.p1_keys = saved.key_bindings[0];
        }
        input.set_ui_hints(hints);

        if (autotest.active()) {
            autotest.before_tick(*ctx, input);
        }

        input.poll();
        if (!autotest.active() && apt_state.pending_auto_pause) {
            apt_state.pending_auto_pause = false;
            if (in_race && !paused && page == 0 && ctx->world.timing.active &&
                ctx->world.pause.prompt == 0 && !input.is_key_held(1)) {
                input.inject_key_tap(1);
                force_pause_step = true;
                rd::ctr::log_printf("APT", "auto-paused active race on resume");
            }
        }
        if (!autotest.active() && bottom_ui.is_remapping()) {
            rd::ctr::CtrButton new_btn = rd::ctr::CtrButton::a;
            if (input.consume_remapped_button(new_btn)) {
                const rd::ctr::CtrAction act = bottom_ui.remapping_action();
                control_map.set_button(act, new_btn);
                input.set_controls(control_map);
                bottom_ui.set_controls(control_map);
                bottom_ui.finish_remap();
                rd::ctr::save_control_map(controls_path, control_map);
                rd::ctr::log_printf("UI", "remapped %s -> %s",
                                    rd::ctr::ctr_action_key(act),
                                    rd::ctr::ctr_button_name(new_btn));
            }
        }
        if (input.consume_aspect_toggle()) {
            video.toggle_aspect();
            bottom_ui.mark_dirty();
        }
        if (input.consume_filter_toggle()) {
            video.toggle_filter();
            bottom_ui.mark_dirty();
        }

        const rd::u64 touch_now_ms = real_clock.real_ms();
        const auto ui_actions = bottom_ui.handle_touch(
            input.touch_down(), input.touch_held(), input.touch_x(), input.touch_y(),
            touch_now_ms, in_race);
        if (ui_actions.tab_changed) {
            rd::ctr::log_printf("UI", "tab -> %s", bottom_ui.active_tab_name());
        }
        if (ui_actions.toggle_aspect) {
            video.toggle_aspect();
            rd::ctr::log_printf("UI", "toggle_aspect -> %s", video.is_wide() ? "Hor+" : "4:3");
        }
        if (ui_actions.toggle_filter) {
            video.toggle_filter();
            rd::ctr::log_printf("UI", "toggle_filter -> %s", video.is_linear() ? "Linear" : "Nearest");
        }
        if (ui_actions.reset_controls) {
            control_map.reset_defaults();
            input.set_controls(control_map);
            bottom_ui.set_controls(control_map);
            rd::ctr::save_control_map(controls_path, control_map);
            rd::ctr::log_printf("UI", "reset controls to defaults");
        }

        if (input.quit_requested()) break;

        if (!autotest.active()) {
            bool net_shot_req = false;
            if (rd::ctr::log_net_connected() && (touch_now_ms - last_shot_poll_ms >= 200)) {
                last_shot_poll_ms = touch_now_ms;
                net_shot_req = rd::ctr::log_poll_screenshot_request();
            }
            const bool want_shot = input.consume_screenshot_request() || net_shot_req;
            if (want_shot) {
                enh_clock.set_frozen(true);
                char tag[64];
                std::snprintf(tag, sizeof(tag), "%s_p%ld", describe_state(*ctx),
                              static_cast<long>(ctx->menu.active_page));
                if (rd::ctr::log_net_connected()) {
                    const bool shot_ok = video.capture_framebuffers_to_log(tag);
                    rd::ctr::log_printf("SHOT", "streamed %s (top+bottom) ok=%d", tag,
                                        shot_ok ? 1 : 0);
                } else {
                    ++screenshot_seq;
                    mkdir("sdmc:/3ds/RacingDynamite/screenshots", 0755);
                    char path[160];
                    std::snprintf(path, sizeof(path),
                                  "sdmc:/3ds/RacingDynamite/screenshots/shot_%03lu_%s_top.ppm",
                                  static_cast<unsigned long>(screenshot_seq), tag);
                    const bool shot_ok = video.save_top_framebuffer_ppm(path);
                    rd::ctr::log_printf("SHOT", "saved %s ok=%d", path, shot_ok ? 1 : 0);
                }
                enh_clock.set_frozen(false);
                audio.reset_clock();
                prev_loop_ns = real_clock.monotonic_ns();
                has_race_vb = false;
                prev_present_ns = 0;
            }
        }

        audio.advance_clock(engine);

        const bool pica_race_active = pica_enabled && pica_ready && in_race &&
                                      ctx->world.timing.active &&
                                      !ctx->world.racers.empty() && !ctx->world.cameras.empty();

        bool ok = true;
        bool presented = false;
        bool audio_filled = false;
        bool bottom_ui_updated = false;
        double aud_ms = 0.0;
        auto run_bottom_ui_update = [&](rd::u64 ui_now_ms) {
            const auto ui_pstats = pica_race.last_stats();
            rd::ctr::BottomUiTelemetry telem{};
            telem.is_new_3ds = is_new_3ds;
            telem.in_race = in_race;
            telem.paused = paused;
            telem.splitscreen = ctx->world.settings.game_splitscreen != 0;
            telem.state_label = describe_state(*ctx);
            telem.menu_page = ctx->menu.active_page;
            telem.fps = fps;
            telem.tick_ms = last_tick_ms;
            telem.sim_ms = last_sim_ms;
            telem.rnd_ms = last_rnd_ms;
            telem.lisa_ms = last_lisa_ms;
            telem.hud_ms = last_hud_ms;
            telem.gpu_conv_ms = last_gpu_conv_ms;
            telem.gpu_sync_ms = last_gpu_sync_ms;
            telem.aud_ms = audio_filled ? aud_ms : last_aud_ms;
            telem.gpu_draw_ms = video.last_gpu_draw_ms();
            telem.draw_cmds = last_draw_cmds;
            telem.mode_w = video.mode_width();
            telem.mode_h = video.mode_height();
            if (bottom_ui.active_tab() == rd::ctr::BottomUiTab::debug) {
                if (last_debug_mem_ms == 0 || (ui_now_ms - last_debug_mem_ms) >= 1000u) {
                    cached_debug_mem = rd::ctr::query_mem_stats();
                    last_debug_mem_ms = ui_now_ms;
                }
                telem.linram_free_kib = cached_debug_mem.linear_free_kib;
                telem.heap_used_kib = cached_debug_mem.heap_used_kib;
                telem.heap_total_kib = cached_debug_mem.heap_total_kib;
                telem.vram_free_kib = cached_debug_mem.vram_free_kib;
            } else {
                telem.linram_free_kib = linearSpaceFree() / 1024;
            }
            telem.wide_aspect = video.is_wide();
            telem.linear_filter = video.is_linear();
            telem.pica_enabled = pica_enabled && pica_ready;
            telem.stereo_active = (osGet3DSliderState() > 0.01f);
            telem.interp_active = interp_active;
            telem.pica_build_ms = ui_pstats.cpu_build_ms;
            telem.pica_tris = ui_pstats.triangles;
            telem.pica_batches = ui_pstats.batches;
            telem.pica_vram_pages = ui_pstats.vram_pages;
            telem.audio_available = audio.available();
            telem.audio_rate = audio.sample_rate();
            telem.music_tracks = cd_audio.audio_track_count();
            telem.music_track = cd_audio.current_track();
            telem.music_playing = cd_audio.is_playing();
            telem.music_hw = cd_audio.hw_streaming();
            telem.music_core = cd_audio.hw_thread_core();
            telem.music_muted = cd_audio.user_muted();
            telem.profile_saves = profile.save_count();
            if (in_race && !ctx->world.racers.empty()) {
                const auto& r0 = ctx->world.racers[0];
                telem.speed_phys =
                    !ctx->world.physics.empty() ? ctx->world.physics[0].speed : r0.speed_metric;
                telem.rpm = r0.rpm;
                telem.gear = r0.gear;
                telem.lap = r0.completed_laps;
                telem.rank = r0.current_standing_rank;
                telem.lap_elapsed = r0.lap_elapsed;
                telem.lap_best = r0.lap_best;
                telem.race_elapsed = r0.race_time_snapshot;
                telem.turbo_charge = r0.turbo_charge;
            }
            bottom_ui.update_telemetry(telem, ui_now_ms);
            last_ui_push_ms = ui_now_ms;
        };
        double tick_ms = 0.0;
        double sim_ms = 0.0;
        double rnd_ms = 0.0;
        double lisa_ms = 0.0;
        double hud_ms = 0.0;
        double gpu_ms = 0.0;
        double gpu_conv_ms = 0.0;
        double gpu_sync_ms = 0.0;
        rd::u32 draw_cmds = 0;

        if (pica_race_active) {
            if (!was_pica_race) {
                enh_clock.enter_race_mode();
                interp.reset();
                has_race_vb = false;
                prev_pica_stats = {};
                was_paused_pica = false;
            }
            was_pica_race = true;

            if (was_paused_pica && !paused) {
                enh_clock.enter_race_mode();
                interp.reset();
                has_race_vb = false;
            }

            int steps = 0;
            if (paused) {
                steps = 1;
                enh_clock.advance_realtime_ns(std::min<rd::u64>(dt_ns, 50'000'000ull));
            } else if (autotest.active()) {
                steps = 1;
            } else {
                const rd::u32 vb_now = video.vblank_counter();
                rd::u32 d_vb = 1u;
                if (has_race_vb) {
                    const rd::u32 diff = vb_now - prev_race_vb;
                    d_vb = std::clamp<rd::u32>(diff, 1u, 3u);
                }
                prev_race_vb = vb_now;
                has_race_vb = true;
                // Cap paced_dt_ns strictly below (max_steps + 1) * 28 ms so accumulator never
                // triggers a catch-up clamp or alpha rewind on Old 3DS when 1 VBlank is missed.
                const rd::u64 max_paced_ns = is_new_3ds ? 55'999'999ull : 27'999'999ull;
                const rd::u64 paced_dt_ns = std::min<rd::u64>(
                    static_cast<rd::u64>(d_vb) * k3dsVblankNs, max_paced_ns);
                steps = enh_clock.accumulate_race_ns(paced_dt_ns);
            }
            const bool pause_only_step = (!paused && force_pause_step && steps == 0);
            if (pause_only_step) steps = 1;
            const rd::u64 frame_t0 = real_clock.monotonic_ns();
            double sum_sim_step = 0.0;
            double sum_rnd_step = 0.0;
            double sum_lisa_step = 0.0;
            double sum_hud_step = 0.0;

            ctx->services.skip_software_race_render = true;

            for (int s = 0; s < steps; ++s) {
                if (!paused && !pause_only_step) {
                    if (interp_active) interp.capture_before_tick(*ctx);
                    enh_clock.advance_one_race_step();
                }

                render_start_ns = 0;
                viewport_done_ns = 0;
                const rd::u64 st0 = real_clock.monotonic_ns();
                ok = engine.tick();
                const rd::u64 st1 = real_clock.monotonic_ns();
                if (!ok) break;

                if (!paused && !pause_only_step && interp_active && ctx->game.in_race != 0 &&
                    ctx->world.timing.active && ctx->platform.race_paused == 0) {
                    interp.capture_after_tick(*ctx);
                }

                const double st_ms = static_cast<double>(st1 - st0) / 1'000'000.0;
                const double r_ms = (render_start_ns > 0)
                                        ? static_cast<double>(st1 - render_start_ns) / 1'000'000.0
                                        : 0.0;
                const double l_ms =
                    (render_start_ns > 0 && viewport_done_ns > render_start_ns)
                        ? static_cast<double>(viewport_done_ns - render_start_ns) / 1'000'000.0
                        : 0.0;
                const double h_ms = (viewport_done_ns > 0 && st1 >= viewport_done_ns)
                                        ? static_cast<double>(st1 - viewport_done_ns) / 1'000'000.0
                                        : 0.0;
                sum_rnd_step += r_ms;
                sum_lisa_step += l_ms;
                sum_hud_step += h_ms;
                sum_sim_step += std::max(0.0, st_ms - r_ms);

                if (ctx->platform.race_paused != 0 || ctx->game.in_race == 0) {
                    break;
                }
            }

            video.set_suppress_present(false);

            if (ok && ctx->game.in_race != 0) {
                const bool paused_now = (ctx->platform.race_paused != 0);
                if (was_paused_pica && !paused_now) {
                    enh_clock.enter_race_mode();
                    interp.reset();
                    has_race_vb = false;
                }
                was_paused_pica = paused_now;

                const bool use_interp_now = interp_active && !paused_now;
                const double alpha =
                    (autotest.active() || !use_interp_now)
                        ? 1.0
                        : enh_clock.interpolation_alpha(true);
                const bool show_results_overlay =
                    (ctx->world.results.page != 0 && !ctx->world.results_fading());
                const bool show_race_overlay = show_results_overlay || paused_now;
                bool upload_overlay = false;
                if (show_race_overlay) {
                    const uint32_t h = fnv1a_pixels_hash(ctx->primary_surface.pixels);
                    if (!was_race_overlay || h != last_overlay_hash) {
                        upload_overlay = true;
                        last_overlay_hash = h;
                    }
                }
                // Release menu GPU resources before baking track pages/VBOs so VRAM never collides.
                pica_menu.release_resources();
                // Bake static track/car VBOs and upload textures to VRAM BEFORE C3D_FrameBegin.
                pica_race.ensure_track_ready(*ctx, video.is_linear());
                const bool hud_on_bottom =
                    bottom_ui.swap_ui_active() && !paused_now && ctx->world.results.page == 0 &&
                    ctx->world.settings.game_splitscreen == 0;
                const bool allow_bottom_redraw =
                    hud_on_bottom || paused_now || ui_actions.ui_dirty || steps == 0;
                const bool redraw_bottom =
                    hud_on_bottom || (allow_bottom_redraw && bottom_ui.needs_redraw());
                const bool stereo_now = (osGet3DSliderState() > 0.01f);
                video.present_pica_race(
                    [&] {
                        pica_race.prepare_frame(*ctx, video.is_wide(), video.is_linear(),
                                                use_interp_now ? &interp : nullptr, alpha, true,
                                                stereo_now, hud_on_bottom);
                    },
                    [&] {
                        pica_race.commit_gpu_uploads(video.is_linear());
                        if (upload_overlay) {
                            const auto& surf = ctx->primary_surface;
                            video.update_hud_overlay(
                                {rd::u32(surf.width), rd::u32(surf.height), rd::u32(surf.width),
                                 surf.pixels, &surf.palette},
                                ctx->world.raster.panel_lookup);
                        } else if (!show_race_overlay && was_race_overlay) {
                            video.clear_hud_overlay();
                        }
                    },
                    [&](float eye_slider, bool flip_vbo) {
                        pica_race.draw_prepared(eye_slider, flip_vbo);
                    },
                    show_race_overlay, redraw_bottom, !video.is_wide(),
                    [&] {
                        // Budgeted audio mix: top up to 4 blocks (~92.8 ms cushion, max 2/frame) on
                        // free S=0 ms frames; on Sim frames mix at most 1 emergency block if < 2 queued.
                        if (steps == 0 || paused_now) {
                            const rd::u64 aud_t0 = real_clock.monotonic_ns();
                            audio.fill_audio_budgeted(engine, 4u, 2u);
                            aud_ms = static_cast<double>(real_clock.monotonic_ns() - aud_t0) / 1'000'000.0;
                        } else if (audio.queued_blocks() < 2u) {
                            const rd::u64 aud_t0 = real_clock.monotonic_ns();
                            audio.fill_audio_budgeted(engine, 2u, 1u);
                            aud_ms = static_cast<double>(real_clock.monotonic_ns() - aud_t0) / 1'000'000.0;
                        }
                        audio_filled = true;
                        const rd::u64 ui_now_ms = real_clock.real_ms();
                        const rd::u64 push_period =
                            (bottom_ui.active_tab() == rd::ctr::BottomUiTab::telemetry) ? 250u
                                                                                        : 1000u;
                        if (steps == 0 || paused_now || (ui_now_ms - last_ui_push_ms) >= push_period) {
                            run_bottom_ui_update(ui_now_ms);
                        }
                        bottom_ui_updated = true;
                    },
                    hud_on_bottom ? std::function<void()>([&] { pica_race.draw_bottom_hud(); })
                                  : std::function<void()>{});
                was_race_overlay = show_race_overlay;
                if (redraw_bottom) bottom_ui.consume_redraw();
                if (video.gpu_hung()) {
                    rd::ctr::log_printf(
                        "GPU_HANG",
                        "Previous frame stats: t=%lu b=%lu p=%lu op=0x%lx st=0x%lx clip=%lu "
                        "minw=%.1f ndc=%.1f nf=%lu uv=%.1f z=[%.3f,%.3f]",
                        static_cast<unsigned long>(prev_pica_stats.triangles),
                        static_cast<unsigned long>(prev_pica_stats.batches),
                        static_cast<unsigned long>(prev_pica_stats.cached_pages),
                        static_cast<unsigned long>(prev_pica_stats.op_mask),
                        static_cast<unsigned long>(prev_pica_stats.state_mask),
                        static_cast<unsigned long>(prev_pica_stats.clipped_tris),
                        static_cast<double>(prev_pica_stats.min_w),
                        static_cast<double>(prev_pica_stats.max_abs_ndc),
                        static_cast<unsigned long>(prev_pica_stats.nonfinite_verts),
                        static_cast<double>(prev_pica_stats.max_abs_uv),
                        static_cast<double>(prev_pica_stats.min_z_ndc),
                        static_cast<double>(prev_pica_stats.max_z_ndc));
                    pica_race.log_last_batches();
                    error_exit = true;
                    break;
                }
                prev_pica_stats = pica_race.last_stats();
                presented = true;
            }

            const rd::u64 frame_t1 = real_clock.monotonic_ns();
            tick_ms = static_cast<double>(frame_t1 - frame_t0) / 1'000'000.0;
            sim_ms = sum_sim_step;
            rnd_ms = sum_rnd_step;
            lisa_ms = sum_lisa_step;
            hud_ms = sum_hud_step;
            gpu_ms = presented ? video.last_present_ms() : 0.0;
            gpu_conv_ms = presented ? video.last_conv_ms() : 0.0;
            gpu_sync_ms = presented ? video.last_sync_ms() : 0.0;
            draw_cmds = pica_race.last_stats().triangles;
        } else {
            was_pica_race = false;
            was_paused_pica = false;
            ctx->services.skip_software_race_render = false;
            video.set_suppress_present(false);
            if (!in_race) {
                was_race_overlay = false;
                last_overlay_hash = 0;
                interp.reset();
                pica_race.release_track_textures();
                video.clear_hud_overlay();
            }

            if (pica_enabled && !in_race) {
                enforce_pica_graphics_options(*ctx, true);
            }
            ctx->services.skip_software_menu_3d =
                pica_enabled && pica_menu_ready && !in_race && ctx->game.race_load_stage == 0;
            enh_clock.advance_realtime_ns(std::min<rd::u64>(dt_ns, 50'000'000ull));
            render_start_ns = 0;
            viewport_done_ns = 0;
            const rd::u64 prev_presents = video.present_count();
            const rd::u64 t0 = real_clock.monotonic_ns();
            ok = engine.tick();
            const rd::u64 t1 = real_clock.monotonic_ns();
            presented = (video.present_count() > prev_presents);
            tick_ms = static_cast<double>(t1 - t0) / 1'000'000.0;
            const bool menu_gpu_now = ok && !in_race && pica_enabled && pica_menu_ready &&
                                      ctx->menu_graphics.gpu_menu_active &&
                                      ctx->game.race_load_stage == 0 &&
                                      ctx->world.loading.top.empty();
            if (menu_gpu_now) {
                pica_menu.ensure_ready(*ctx, video.is_linear());
                const bool redraw_bottom = bottom_ui.needs_redraw();
                const bool stereo_now = (osGet3DSliderState() > 0.01f);
                video.present_pica_race(
                    [&] { pica_menu.prepare_frame(*ctx, video.is_wide(), video.is_linear(), stereo_now); },
                    [&] { pica_menu.commit_gpu_uploads(*ctx, video.is_linear()); },
                    [&](float eye_slider, bool flip_vbo) {
                        pica_menu.draw_prepared(eye_slider, flip_vbo);
                    },
                    false, redraw_bottom, true,
                    [&] {
                        const rd::u64 aud_t0 = real_clock.monotonic_ns();
                        audio.fill_audio(engine);
                        aud_ms = static_cast<double>(real_clock.monotonic_ns() - aud_t0) / 1'000'000.0;
                        audio_filled = true;
                        run_bottom_ui_update(real_clock.real_ms());
                        bottom_ui_updated = true;
                    });
                if (redraw_bottom) bottom_ui.consume_redraw();
                presented = true;
                tick_ms = static_cast<double>(real_clock.monotonic_ns() - t0) / 1'000'000.0;
            } else if (in_race || !ctx->menu_graphics.gpu_menu_active || !pica_enabled) {
                pica_menu.release_resources();
            }
            gpu_ms = presented ? video.last_present_ms() : 0.0;
            gpu_conv_ms = presented ? video.last_conv_ms() : 0.0;
            gpu_sync_ms = presented ? video.last_sync_ms() : 0.0;
            rnd_ms = (render_start_ns > 0)
                         ? static_cast<double>(t1 - render_start_ns) / 1'000'000.0
                         : 0.0;
            lisa_ms = (render_start_ns > 0 && viewport_done_ns > render_start_ns)
                          ? static_cast<double>(viewport_done_ns - render_start_ns) / 1'000'000.0
                          : 0.0;
            hud_ms = (viewport_done_ns > 0 && t1 >= viewport_done_ns)
                         ? static_cast<double>(t1 - viewport_done_ns) / 1'000'000.0
                         : 0.0;
            sim_ms = std::max(0.0, tick_ms - rnd_ms - gpu_ms);
            draw_cmds = menu_gpu_now ? pica_menu.last_stats().triangles
                                     : static_cast<rd::u32>(ctx->lisa.draw_commands.size());
        }

        if (presented) {
            const rd::u64 pres_now_ns =
                video.last_submit_ns() ? video.last_submit_ns() : real_clock.monotonic_ns();
            last_tick_ms = tick_ms;
            last_gpu_conv_ms = gpu_conv_ms;
            last_gpu_sync_ms = gpu_sync_ms;
            last_rnd_ms = rnd_ms;
            last_lisa_ms = lisa_ms;
            last_hud_ms = hud_ms;
            last_sim_ms = sim_ms;
            last_draw_cmds = draw_cmds;
            if (prev_present_ns > 0 && pres_now_ns >= prev_present_ns) {
                const double dt_ms = static_cast<double>(pres_now_ns - prev_present_ns) / 1'000'000.0;
                if (dt_ms < ft_min_ms) ft_min_ms = dt_ms;
                if (dt_ms > ft_max_ms) ft_max_ms = dt_ms;
                if (dt_ms > 19.0) ++ft_over19;
                if (dt_ms > 25.0) ++ft_over25;
                ++ft_count;
            }
            prev_present_ns = pres_now_ns;
        }

        if (!ok) {
            if (!input.quit_requested() && !ctx->menu.exit_requested) {
                error_exit = true;
                rd::ctr::log_printf("ERR", "engine.tick() returned false | load_error=%s",
                                    ctx->world.load_error.empty() ? "(none)"
                                                                  : ctx->world.load_error.c_str());
                if (autotest.active()) {
                    autotest.write_failure(
                        *ctx, video, audio, cd_audio, profile,
                        ctx->world.load_error.empty() ? "engine.tick() returned false"
                                                      : ctx->world.load_error);
                }
            }
            break;
        }

        // Native 3DS software keyboard when the user activates player name editing.
        if (!autotest.active() && ctx->menu.editing_name && !prev_editing_name) {
            rd::ctr::log_printf("UI", "opening swkbd for name edit");
            enh_clock.set_frozen(true);
            std::string entered;
            if (rd::ctr::show_name_keyboard(ctx->menu.draft_name.data(), entered)) {
                ctx->menu.draft_name.fill('\0');
                const std::size_t n = std::min<std::size_t>(entered.size(), 14);
                std::memcpy(ctx->menu.draft_name.data(), entered.data(), n);
                input.inject_key_tap(28); // Enter commits draft_name into MenuState::settings_
                save_after_name_commit = true;
                rd::ctr::log_printf("UI", "swkbd committed len=%lu",
                                    static_cast<unsigned long>(n));
            } else {
                input.inject_key_tap(1); // Esc cancels name edit cleanly
                rd::ctr::log_printf("UI", "swkbd cancelled");
            }
            enh_clock.set_frozen(false);
            audio.reset_clock();
            prev_loop_ns = real_clock.monotonic_ns();
            has_race_vb = false;
            prev_present_ns = 0;
            last_fps_ms = real_clock.real_ms();
            last_presents = video.present_count();
            bottom_ui.mark_dirty();
            force_ui_present = true;
        }
        if (save_after_name_commit && !ctx->menu.editing_name) {
            save_after_name_commit = false;
            profile.store(engine);
        }
        prev_editing_name = ctx->menu.editing_name;

        if (ctx->menu.callback == 4 || ctx->menu.callback == 5) {
            profile.store(engine, ctx->menu.callback == 5);
        }
        if (!audio_filled) {
            const rd::u64 aud_t0 = real_clock.monotonic_ns();
            audio.fill_audio(engine);
            aud_ms = static_cast<double>(real_clock.monotonic_ns() - aud_t0) / 1'000'000.0;
        }
        if (presented) {
            last_aud_ms = aud_ms;
        }

        const auto pstats = pica_race.last_stats();
        if (autotest.active()) {
            autotest.after_tick(engine, video, audio, cd_audio, profile,
                                tick_ms, sim_ms, rnd_ms, lisa_ms, hud_ms,
                                gpu_ms, gpu_conv_ms, gpu_sync_ms, aud_ms,
                                draw_cmds, pica_enabled && pica_ready,
                                pstats.cpu_build_ms, pstats.triangles, pstats.batches,
                                linearSpaceFree() / 1024);
            if (autotest.finished()) break;
        }

        const rd::u64 now_ms = real_clock.real_ms();
        if (now_ms - last_fps_ms >= 250) {
            const rd::u64 dt = now_ms - last_fps_ms;
            const rd::u64 presents = video.present_count();
            if (dt > 0) {
                fps = static_cast<double>(presents - last_presents) * 1000.0 / static_cast<double>(dt);
            }
            if (pica_race_active) {
                if (!interp_active && fps >= 33.0) {
                    interp_active = true;
                    interp.reset();
                } else if (interp_active && fps < 27.0 && !is_new_3ds && fps > 0.0) {
                    interp_active = false;
                    interp.reset();
                }
            }
            last_presents = presents;
            last_fps_ms = now_ms;
        }

        const char* cur_state_label = describe_state(*ctx);
        const rd::i32 cur_menu_page = ctx->menu.active_page;
        const rd::i32 cur_track_idx = ctx->world.track.index;
        const rd::i32 cur_results_page = ctx->world.results.page;
        const bool cur_in_race = ctx->game.in_race != 0;
        const bool cur_paused = ctx->platform.race_paused != 0;
        if (cur_state_label != prev_state_label || cur_menu_page != prev_menu_page ||
            cur_in_race != prev_in_race || cur_paused != prev_paused ||
            cur_results_page != prev_results_page || cur_track_idx != prev_track_idx ||
            pica_race_active != prev_pica_active) {
            const auto m = rd::ctr::query_mem_stats();
            rd::ctr::log_printf(
                "STATE",
                "%s page=%ld race=%d paused=%d res_page=%ld trk=%ld pica=%d mode=%lux%lu | "
                "heap=%lu/%lu KiB lin_free=%lu KiB vram_free=%lu KiB",
                cur_state_label, static_cast<long>(cur_menu_page), cur_in_race ? 1 : 0,
                cur_paused ? 1 : 0, static_cast<long>(cur_results_page),
                static_cast<long>(cur_track_idx), pica_race_active ? 1 : 0,
                static_cast<unsigned long>(video.mode_width()),
                static_cast<unsigned long>(video.mode_height()),
                static_cast<unsigned long>(m.heap_used_kib),
                static_cast<unsigned long>(m.heap_total_kib),
                static_cast<unsigned long>(m.linear_free_kib),
                static_cast<unsigned long>(m.vram_free_kib));
            prev_state_label = cur_state_label;
            prev_menu_page = cur_menu_page;
            prev_in_race = cur_in_race;
            prev_paused = cur_paused;
            prev_results_page = cur_results_page;
            prev_track_idx = cur_track_idx;
            prev_pica_active = pica_race_active;
        }

        if (now_ms - last_log_ms >= 2000) {
            last_log_ms = now_ms;
            if (rd::ctr::log_net_connected()) {
                const auto m = rd::ctr::query_mem_stats();
                const bool log_menu_pica = !cur_in_race && pica_enabled && pica_menu_ready &&
                                           ctx->menu_graphics.gpu_menu_active;
                const auto mstats = pica_menu.last_stats();
                const double log_p_ms = log_menu_pica ? mstats.cpu_build_ms : pstats.cpu_build_ms;
                const rd::u32 log_p_t = log_menu_pica ? mstats.triangles : pstats.triangles;
                const rd::u32 log_p_b = log_menu_pica ? mstats.batches : pstats.batches;
                const rd::u32 log_p_p = log_menu_pica ? mstats.cached_pages : pstats.cached_pages;
                const rd::u32 log_p_vp = log_menu_pica ? mstats.vram_pages : pstats.vram_pages;
                const double log_ft_min = (ft_count > 0) ? ft_min_ms : 0.0;
                const double log_ft_max = (ft_count > 0) ? ft_max_ms : 0.0;
                const rd::u32 tg = video.consume_tear_guards();
                rd::ctr::log_net_printf(
                    "STAT",
                    "%s(p%ld) fps=%.1f tick=%.1fms ft=%.1f..%.1fms(>19:%lu,>25:%lu) S=%.1f R=%.1f(L=%.1f H=%.1f) G=%.1f(C=%.1f S=%.1f gd=%.1f tg=%lu) "
                    "A=%.1f | pica=%.1fms/%lut/%lub/%lup(v%lu) bv=%lu c=%lu db=%lu lb=%lu op=0x%lx "
                    "interp=%d | mus=t%ld/%d(u=%lu,d=%.1fms,drop=%lu) | "
                    "heap=%lu/%lu lin=%lu/%lu vram=%lu KiB",
                    cur_state_label, static_cast<long>(cur_menu_page), fps, last_tick_ms,
                    log_ft_min, log_ft_max,
                    static_cast<unsigned long>(ft_over19), static_cast<unsigned long>(ft_over25),
                    last_sim_ms,
                    last_rnd_ms, last_lisa_ms, last_hud_ms, last_gpu_conv_ms + last_gpu_sync_ms,
                    last_gpu_conv_ms, last_gpu_sync_ms,
                    static_cast<double>(video.last_gpu_draw_ms()),
                    static_cast<unsigned long>(tg),
                    last_aud_ms, log_p_ms,
                    static_cast<unsigned long>(log_p_t),
                    static_cast<unsigned long>(log_p_b),
                    static_cast<unsigned long>(log_p_p),
                    static_cast<unsigned long>(log_p_vp),
                    static_cast<unsigned long>(pstats.baked_verts),
                    static_cast<unsigned long>(pstats.candidates),
                    static_cast<unsigned long>(pstats.dyn_blend_tris),
                    static_cast<unsigned long>(pstats.line_blend_tris),
                    static_cast<unsigned long>(pstats.op_mask),
                    interp_active ? 1 : 0,
                    static_cast<long>(cd_audio.current_track()), cd_audio.is_playing() ? 1 : 0,
                    static_cast<unsigned long>(cd_audio.hw_underruns()),
                    cd_audio.hw_decode_ms(),
                    static_cast<unsigned long>(audio.dropped_frames()),
                    static_cast<unsigned long>(m.heap_used_kib),
                    static_cast<unsigned long>(m.heap_total_kib),
                    static_cast<unsigned long>(m.linear_free_kib),
                    static_cast<unsigned long>(m.linear_total_kib),
                    static_cast<unsigned long>(m.vram_free_kib));
            }
            ft_min_ms = 1e9;
            ft_max_ms = 0.0;
            ft_over19 = 0;
            ft_over25 = 0;
            ft_count = 0;
        }

        if (!bottom_ui_updated) {
            run_bottom_ui_update(now_ms);
        }

        if ((ui_actions.ui_dirty || force_ui_present) && !presented) {
            video.present_ui_only();
        } else if (!presented && ctx->game.in_race != 0 && ctx->platform.race_paused == 0) {
            svcSleepThread(1'000'000LL);
        }
    }

    aptUnhook(&apt_cookie);

    {
        const auto m = rd::ctr::query_mem_stats();
        rd::ctr::log_printf("EXIT",
                            "shutting down | error=%d quit=%d menu_exit=%d presents=%llu | "
                            "heap=%lu/%lu KiB lin_free=%lu KiB vram_free=%lu KiB",
                            error_exit ? 1 : 0, input.quit_requested() ? 1 : 0,
                            ctx->menu.exit_requested ? 1 : 0,
                            static_cast<unsigned long long>(video.present_count()),
                            static_cast<unsigned long>(m.heap_used_kib),
                            static_cast<unsigned long>(m.heap_total_kib),
                            static_cast<unsigned long>(m.linear_free_kib),
                            static_cast<unsigned long>(m.vram_free_kib));
    }

    if (!ctx->menu.exit_requested && !autotest.active()) {
        profile.store(engine);
    }

    engine.shutdown();
    audio.close();
    pica_menu.shutdown();
    pica_race.shutdown();
    bottom_ui.shutdown();
    video.close();
    rd::ctr::log_close();

    if (error_exit && !autotest.active()) {
        wait_for_start_exit(
            "Engine stopped with an error:",
            ctx->world.load_error.empty() ? "(no error message)" : ctx->world.load_error.c_str(),
            nullptr);
    }

    gfxExit();
    return error_exit ? 1 : 0;
}
