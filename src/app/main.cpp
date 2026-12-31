#include "app/autotest.hpp"
#include "app/cheats.hpp"
#include "app/menu_locks.hpp"
#include "app/race_best_lap.hpp"
#include "app/race_pacing.hpp"
#include "app/results_board.hpp"
#include "backend/ctr_audio.hpp"
#include "backend/ctr_backend.hpp"
#include "backend/ctr_bottom_ui.hpp"
#include "backend/ctr_cd_audio.hpp"
#include "backend/ctr_gpu_wait.hpp"
#include "backend/ctr_log.hpp"
#include "backend/ctr_menu_pica.hpp"
#include "backend/ctr_net_mux.hpp"
#include "backend/ctr_profile.hpp"
#include "backend/ctr_race_pica.hpp"
#include "backend/ctr_soc.hpp"
#include "backend/ctr_swkbd.hpp"
#include "backend/ctr_vfs.hpp"
#include "backend/ctr_video_c3d.hpp"

#include <rd/core/engine.hpp>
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

// Reserve 512 KiB main thread stack (default 3DS stack is ~32 KiB) and 12 MiB linear FCRAM
// (~3.2 MiB headroom above ~8.8 MiB peak GPU/audio usage) so Old 3DS gets ~48 MiB application
// heap instead of libctru's default 24 MiB cap.
extern "C" {
::u32 __stacksize__ = 512 * 1024;
::u32 __ctru_linear_heap_size = 12 * 1024 * 1024;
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

struct BoardTiming {
    unsigned count = 0;
    rd::u64 ns = 0;
    void record(rd::u64 elapsed) {
        ++count;
        ns += elapsed;
    }
    unsigned avg_us() const { return count ? unsigned(ns / count / 1000) : 0; }
};

unsigned us(rd::u64 ticks) {
    return static_cast<unsigned>((ticks * 1'000'000 + SYSCLOCK_ARM11 / 2) / SYSCLOCK_ARM11);
}

// The longest interval in a two-second window can belong to the chase camera
// or a later reveal. Keep the first Results submission separately until logging.
struct ResultsEntry {
    double frame_ms = 0, sim_ms = 0, hud_ms = 0, build_ms = 0, overlay_ms = 0;
    rd::ctr::GpuWait wait{};
    rd::ctr::HudUpload upload{};
};

void log_gpu_waits(const rd::ctr::GpuWaitWindow& w, bool autotest) {
    if (!w.count) return;
    // On hardware keep the two-second heartbeat off the SD card, even with Debug open.
    const auto write = autotest ? rd::ctr::log_printf : rd::ctr::log_net_printf;
    const auto& p = w.peak;
    const auto& prev = w.previous;
    const char* cause = p.guard == rd::ctr::TearGuard::busy ? "busy" :
                        p.guard == rd::ctr::TearGuard::late ? "late" : "none";
    write("WAIT",
          "%s tab=%s n=%u past=%u busy=%u late=%u vb_us=%u gx_us=%u guard_us=%u max_gd=%.1f "
          "| full=%u patch=%u copy=%u dbg19=%u dbg25=%u after_dbg=%u "
          "| peak=%.1fms lap=%d reason=%s peak_past=%d peak_vb_us=%u peak_gx_us=%u "
          "peak_guard_us=%u submit_us=%u dbg=%s sim=%.1f build=%.1f "
          "| prev_gd=%.1f prev_dbg=%s stereo=%d t=%u b=%u c=%u db=%u lb=%u",
          w.state, w.tab, unsigned(w.count), unsigned(w.past_vblank), unsigned(w.busy_guards),
          unsigned(w.late_guards), us(w.vblank_ticks), us(w.queue_ticks), us(w.guard_ticks),
          double(w.max_draw_ms), unsigned(w.debug_full), unsigned(w.debug_patches), unsigned(w.debug_copies),
          unsigned(w.debug_over19), unsigned(w.debug_over25), unsigned(w.guards_after_debug),
          w.peak_ms, int(w.lap), cause, int(p.past_vblank), us(p.vblank_ticks), us(p.queue_ticks),
          us(p.guard_ticks), us(p.submit_ticks), pass_name(w.debug), w.sim_ms, w.build_ms,
          double(p.draw_ms), pass_name(prev.debug), int(prev.stereo), unsigned(prev.triangles),
          unsigned(prev.batches), unsigned(prev.candidates), unsigned(prev.dynamic_blend),
          unsigned(prev.line_blend));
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
        video.set_bottom_drawer([&](bool patch) { bottom_ui.draw(patch); });
    }
    rd::ctr::log_printf("INIT", "bottom_ui=%d", bottom_ok ? 1 : 0);

    rd::ctr::CtrRaceRendererPica pica_race;
    const bool pica_ready = pica_race.init();
    bool pica_enabled = pica_ready;
    rd::ctr::CtrMenuRendererPica pica_menu;
    bool pica_menu_ready = pica_menu.init();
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
    rd::ctr::CtrNetworkTransport net;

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
    ctx->services.network = &net;

    // Music owns a worker and an ndsp callback even before engine.init(). All
    // partial and normal shutdown paths must detach it before releasing ndsp.
    auto shutdown_backends = [&] {
        cd_audio.detach_ndsp();
        audio.close();
        const bool idle = video.wait_idle();
        if (idle) {
            pica_menu.shutdown();
            pica_race.shutdown();
            bottom_ui.shutdown();
        }
        video.close();
        return idle && !video.gpu_hung();
    };

    rd::Engine engine(*ctx);
    if (!engine.init()) {
        rd::ctr::log_printf("INIT", "ERROR: engine.init() failed: %s",
                            ctx->world.load_error.empty() ? "(none)" : ctx->world.load_error.c_str());
        const bool idle = shutdown_backends();
        rd::ctr::log_close();
        if (!idle) return 1;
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
    // Always lock disabled 3DS menu rows (Splitscreen, Player 2 Options, and
    // software-only Graphics rows while PICA200 3D is active).
    rd::ctr::enforce_3ds_menu_locks(*ctx, pica_enabled);

    const std::string controls_path = std::string(profile_dir) + "/controls.cfg";
    rd::ctr::CtrControlMap control_map = rd::ctr::CtrControlMap::defaults();
    const bool loaded_controls = rd::ctr::load_control_map(controls_path, control_map);
    input.set_controls(control_map);
    bottom_ui.set_controls(control_map);

    const std::string network_cfg_path = std::string(profile_dir) + "/network.cfg";
    rd::ctr::NetworkConfig network_cfg{};
    const bool loaded_net_cfg = rd::ctr::load_network_config(network_cfg_path, network_cfg);
    net.set_config(network_cfg);
    if (autotest.active() && autotest.net_enabled()) {
        if (!net.configure(autotest.net_role(), autotest.net_endpoint())) {
            rd::ctr::log_printf("NET", "ERROR: invalid autotest net config (%s)",
                                autotest.net_endpoint().c_str());
        }
    }
    rd::ctr::log_printf("INIT", "network=%s (mode=%s role=%s ip=%s port=%u)",
                        loaded_net_cfg ? "cfg" : "default",
                        network_cfg.mode == rd::ctr::NetworkMode::local ? "local" : "wifi",
                        network_cfg.join ? "join" : "host",
                        network_cfg.host_ip.c_str(),
                        static_cast<unsigned>(network_cfg.port));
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
    bool save_warning_pending = false;
    auto report_save_error = [&](const char* message) {
        rd::ctr::log_printf("SAVE", "%s", message);
        bottom_ui.show_save_error(real_clock.real_ms());
        save_warning_pending = true;
    };
    auto store_profile = [&](bool reset_ghosts = false) {
        if (profile.store(engine, reset_ghosts)) return true;
        report_save_error(profile.last_error().c_str());
        return false;
    };
    auto store_controls = [&] {
        if (!rd::ctr::save_control_map(controls_path, control_map)) {
            report_save_error("Failed to save controls.cfg");
        }
    };
    engine.on_menu_settings_applied = [&] { store_profile(); };
    engine.on_best_trial = [&](const rd::formats::GstGhost& best) {
        if (!profile.save_trial(best)) report_save_error(profile.last_error().c_str());
    };

    ctx->intro.requested = true;

    rd::u64 render_start_ns = 0;
    rd::u64 viewport_done_ns = 0;
    rd::ctr::ResultsBoardCache board;
    BoardTiming rebuild, reveal, reuse;
    engine.on_entry = [&](std::string_view name, rd::u32) {
        if (name == "Race_RenderViewportFrame") {
            render_start_ns = real_clock.monotonic_ns();
            rd::ctr::apply_vehicle_cheats(*ctx);
        }
    };
    engine.on_viewport = [&](std::size_t view) {
        viewport_done_ns = real_clock.monotonic_ns();
        if (ctx->world.results.page && ctx->services.skip_software_race_render)
            board.on_viewport(*ctx, view);
    };

    rd::u64 prev_loop_ns = real_clock.monotonic_ns();
    rd::ctr::RaceBestLap best_lap;
    rd::ctr::RacePacing pacing;
    rd::u64 prev_present_ns = 0;
    double ft_min_ms = 1e9;
    double ft_max_ms = 0.0;
    rd::u32 ft_over19 = 0;
    rd::u32 ft_over25 = 0;
    rd::u32 ft_count = 0;
    rd::ctr::GpuWaitWindow waits{};
    ResultsEntry entry{};
    rd::ctr::GpuScene previous_scene{};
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
    int pending_name_page = 0;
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

    auto finish_modal_timing = [&] {
        bottom_ui.clear_network_dialog();
        // Wait briefly for confirm/cancel buttons to be released so they do not
        // leak into the menu page behind the modal dialog.
        const rd::u64 wait_start = real_clock.real_ms();
        while (aptMainLoop() && (real_clock.real_ms() - wait_start) < 500u) {
            hidScanInput();
            if ((hidKeysHeld() & (KEY_A | KEY_B | KEY_TOUCH)) == 0u) break;
            audio.fill_audio(engine);
            gspWaitForVBlank();
        }
        enh_clock.set_frozen(false);
        audio.reset_clock();
        prev_loop_ns = real_clock.monotonic_ns();
        pacing.reset();
        prev_present_ns = 0;
        last_fps_ms = real_clock.real_ms();
        last_presents = video.present_count();
        bottom_ui.mark_dirty();
    };
    net.on_setup_done = finish_modal_timing;

    net.connect_pump = [&]() -> bool {
        if (!aptMainLoop()) return false;
        hidScanInput();
        const ::u32 down = hidKeysDown();
        if (down & KEY_B) return false;
        if (down & KEY_TOUCH) {
            touchPosition tp{};
            hidTouchRead(&tp);
            if (rd::ctr::network_dialog_hit(tp.px, tp.py, false, true) == 9) return false;
        }
        audio.fill_audio(engine);
        return true;
    };

    net.prompt = [&](rd::ctr::NetworkConfig& cfg,
                     const std::string& error_msg) -> rd::ctr::CtrNetworkTransport::PromptResult {
        using Setup = rd::hal::INetworkTransport::Setup;
        using Result = rd::ctr::CtrNetworkTransport::PromptResult;
        Result out{};
        if (autotest.active()) return out;

        enh_clock.set_frozen(true);
        const auto& saved_s = ctx->menu.saved_settings();
        const auto name_end = std::find(saved_s.player1_custom_name.begin(),
                                        saved_s.player1_custom_name.end(), '\0');
        std::string player_name(saved_s.player1_custom_name.begin(), name_end);
        if (player_name.empty()) player_name = "3DS";

        rd::ctr::NetworkDialogUi dlg{};
        dlg.active = true;
        dlg.local_wireless = (cfg.mode == rd::ctr::NetworkMode::local);
        dlg.join = cfg.join;
        dlg.connecting = false;
        dlg.scanning = false;
        dlg.wifi_ok = !dlg.local_wireless && rd::ctr::soc_wifi_connected();
        dlg.local_ip = dlg.local_wireless ? std::string{} : rd::ctr::soc_local_ipv4_string(true);
        dlg.host_ip = cfg.host_ip;
        dlg.port = cfg.port;
        dlg.room_name = player_name;
        dlg.selected_row = 0;
        dlg.selected_host = 0;
        dlg.pressed_btn = -1;
        dlg.status = error_msg;

        std::vector<rd::ctr::UdsHostInfo> scanned_hosts;
        rd::u64 last_scan_ms = 0u;

        auto push_dlg = [&] {
            bottom_ui.set_network_dialog(dlg);
            video.present_ui_only();
            bottom_ui.consume_redraw();
            video.present_ui_only();
            bottom_ui.consume_redraw();
        };

        auto do_local_scan = [&] {
            dlg.scanning = true;
            dlg.status.clear();
            push_dlg();
            std::string scan_err;
            const bool ok_scan = net.scan_local_hosts(scanned_hosts, scan_err);
            dlg.scanning = false;
            dlg.local_hosts.clear();
            for (const auto& h : scanned_hosts) {
                dlg.local_hosts.push_back({h.host_name, h.cur_players, h.max_players, h.channel});
            }
            if (dlg.selected_host >= static_cast<int>(dlg.local_hosts.size())) {
                dlg.selected_host = 0;
            }
            if (!ok_scan && !scan_err.empty()) {
                dlg.status = scan_err;
            }
            last_scan_ms = real_clock.real_ms();
            push_dlg();
        };

        auto switch_to_wifi = [&] {
            if (!dlg.local_wireless) return;
            dlg.local_wireless = false;
            scanned_hosts.clear();
            dlg.local_hosts.clear();
            dlg.selected_host = 0;
            dlg.status.clear();
            net.end_local_discovery();
            dlg.wifi_ok = rd::ctr::soc_wifi_connected();
            dlg.local_ip = rd::ctr::soc_local_ipv4_string(true);
        };

        auto switch_to_local = [&] {
            if (dlg.local_wireless) return;
            dlg.local_wireless = true;
            dlg.status.clear();
            last_scan_ms = 0u;
        };

        auto row_enabled = [&](int row) -> bool {
            if (row == 0 || row == 1 || row == 4) return true;
            if (dlg.local_wireless) {
                return row == 2 && dlg.join && !dlg.local_hosts.empty();
            }
            if (row == 2) return dlg.join;
            return row == 3;
        };

        auto step_row = [&](int dir) {
            for (int tries = 0; tries < 5; ++tries) {
                dlg.selected_row = (dlg.selected_row + dir + 5) % 5;
                if (row_enabled(dlg.selected_row)) break;
            }
        };

        push_dlg();
        if (dlg.local_wireless && dlg.join) {
            do_local_scan();
        }

        auto edit_ip = [&] {
            std::string entered;
            if (rd::ctr::show_ipv4_keyboard(dlg.host_ip.c_str(), entered)) {
                dlg.host_ip = entered;
                dlg.status.clear();
            }
        };
        auto edit_port = [&] {
            rd::u16 entered = dlg.port;
            bool invalid = false;
            if (rd::ctr::show_port_keyboard(dlg.port, entered, &invalid)) {
                dlg.port = entered;
                dlg.status.clear();
            } else if (invalid) {
                dlg.status = "Port must be 1-65535";
            }
        };

        while (aptMainLoop()) {
            hidScanInput();
            const ::u32 down = hidKeysDown();
            const ::u32 held = hidKeysHeld();
            touchPosition tp{};
            hidTouchRead(&tp);
            bool changed = false;

            if ((held & (KEY_L | KEY_R | KEY_START | KEY_SELECT)) ==
                (KEY_L | KEY_R | KEY_START | KEY_SELECT)) {
                return out;
            }

            if (down & KEY_B) {
                return out;
            }

            if (dlg.local_wireless && dlg.join) {
                const rd::u64 now_ms = real_clock.real_ms();
                if ((down & KEY_Y) || (last_scan_ms == 0u) || (now_ms - last_scan_ms >= 1500u)) {
                    do_local_scan();
                }
            }

            if (down & (KEY_DUP | KEY_CPAD_UP)) {
                step_row(-1);
                changed = true;
            } else if (down & (KEY_DDOWN | KEY_CPAD_DOWN)) {
                step_row(+1);
                changed = true;
            } else if (down & (KEY_DLEFT | KEY_CPAD_LEFT)) {
                if (dlg.selected_row == 0 && !dlg.local_wireless) {
                    switch_to_local();
                    changed = true;
                } else if (dlg.selected_row == 1 && dlg.join) {
                    dlg.join = false;
                    dlg.status.clear();
                    changed = true;
                } else if (dlg.selected_row == 2 && dlg.local_wireless && dlg.join &&
                           !dlg.local_hosts.empty()) {
                    const int n = static_cast<int>(std::min<std::size_t>(dlg.local_hosts.size(), 3u));
                    dlg.selected_host = (dlg.selected_host + n - 1) % n;
                    changed = true;
                }
            } else if (down & (KEY_DRIGHT | KEY_CPAD_RIGHT)) {
                if (dlg.selected_row == 0 && dlg.local_wireless) {
                    switch_to_wifi();
                    changed = true;
                } else if (dlg.selected_row == 1 && !dlg.join) {
                    dlg.join = true;
                    dlg.status.clear();
                    last_scan_ms = 0u;
                    changed = true;
                } else if (dlg.selected_row == 2 && dlg.local_wireless && dlg.join &&
                           !dlg.local_hosts.empty()) {
                    const int n = static_cast<int>(std::min<std::size_t>(dlg.local_hosts.size(), 3u));
                    dlg.selected_host = (dlg.selected_host + 1) % n;
                    changed = true;
                }
            }

            bool confirm = false;
            if (down & KEY_A) {
                if (dlg.selected_row == 0) {
                    if (dlg.local_wireless) switch_to_wifi();
                    else switch_to_local();
                    changed = true;
                } else if (dlg.selected_row == 1) {
                    dlg.join = !dlg.join;
                    dlg.status.clear();
                    last_scan_ms = 0u;
                    changed = true;
                } else if (dlg.selected_row == 2) {
                    if (dlg.local_wireless && dlg.join) {
                        confirm = true;
                    } else if (!dlg.local_wireless && dlg.join) {
                        edit_ip();
                        changed = true;
                    }
                } else if (dlg.selected_row == 3 && !dlg.local_wireless) {
                    edit_port();
                    changed = true;
                } else if (dlg.selected_row == 4) {
                    confirm = true;
                }
            }

            const int hit = (held & KEY_TOUCH)
                                ? rd::ctr::network_dialog_hit(tp.px, tp.py, dlg.local_wireless, dlg.join)
                                : -1;
            if (hit != dlg.pressed_btn) {
                dlg.pressed_btn = hit;
                changed = true;
            }
            if (down & KEY_TOUCH) {
                switch (hit) {
                    case 0:
                        switch_to_local();
                        dlg.selected_row = 0;
                        changed = true;
                        break;
                    case 1:
                        switch_to_wifi();
                        dlg.selected_row = 0;
                        changed = true;
                        break;
                    case 2:
                        dlg.join = false;
                        dlg.selected_row = 1;
                        dlg.status.clear();
                        changed = true;
                        break;
                    case 3:
                        dlg.join = true;
                        dlg.selected_row = 1;
                        dlg.status.clear();
                        last_scan_ms = 0u;
                        changed = true;
                        break;
                    case 4:
                        if (!dlg.local_wireless && dlg.join) {
                            dlg.selected_row = 2;
                            edit_ip();
                            changed = true;
                        }
                        break;
                    case 5:
                        if (!dlg.local_wireless) {
                            dlg.selected_row = 3;
                            edit_port();
                            changed = true;
                        }
                        break;
                    case 6:
                    case 7:
                    case 8:
                        if (dlg.local_wireless && dlg.join) {
                            const int idx = hit - 6;
                            if (idx < static_cast<int>(dlg.local_hosts.size())) {
                                dlg.selected_host = idx;
                                dlg.selected_row = 2;
                                changed = true;
                            }
                        }
                        break;
                    case 9:
                        return out;
                    case 10:
                        dlg.selected_row = 4;
                        confirm = true;
                        break;
                    default:
                        break;
                }
            }

            if (confirm) {
                if (dlg.local_wireless) {
                    if (dlg.join) {
                        if (scanned_hosts.empty() ||
                            dlg.selected_host < 0 ||
                            dlg.selected_host >= static_cast<int>(scanned_hosts.size())) {
                            do_local_scan();
                            continue;
                        }
                        out.local_target = scanned_hosts[static_cast<std::size_t>(dlg.selected_host)];
                    }
                    cfg.mode = rd::ctr::NetworkMode::local;
                    cfg.join = dlg.join;
                    if (!rd::ctr::save_network_config(network_cfg_path, cfg)) {
                        report_save_error("Failed to save network.cfg");
                    }
                    dlg.connecting = true;
                    dlg.pressed_btn = -1;
                    push_dlg();
                    out.mode = rd::ctr::NetworkMode::local;
                    out.role = dlg.join ? Setup::join : Setup::host;
                    out.local_name = player_name;
                    return out;
                }

                rd::u32 parsed_ip = 0u;
                if (dlg.join && !rd::ctr::parse_ipv4_address(dlg.host_ip, parsed_ip)) {
                    dlg.status = "Invalid IPv4 address";
                    changed = true;
                } else if (dlg.port == 0u) {
                    dlg.status = "Port must be 1-65535";
                    changed = true;
                } else {
                    cfg.mode = rd::ctr::NetworkMode::wifi;
                    cfg.join = dlg.join;
                    if (dlg.join) cfg.host_ip = rd::ctr::format_ipv4(parsed_ip);
                    cfg.port = dlg.port;
                    if (!rd::ctr::save_network_config(network_cfg_path, cfg)) {
                        report_save_error("Failed to save network.cfg");
                    }
                    dlg.connecting = true;
                    dlg.pressed_btn = -1;
                    push_dlg();
                    out.mode = rd::ctr::NetworkMode::wifi;
                    out.role = dlg.join ? Setup::join : Setup::host;
                    return out;
                }
            }

            if (changed) {
                push_dlg();
            }
            audio.fill_audio(engine);
            gspWaitForVBlank();
        }

        return out;
    };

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
            pacing.reset();
            prev_present_ns = 0;
            last_fps_ms = real_clock.real_ms();
            last_presents = video.present_count();
            last_log_ms = last_fps_ms;
            ft_min_ms = 1e9;
            ft_max_ms = 0.0;
            ft_over19 = 0;
            ft_over25 = 0;
            ft_count = 0;
            waits = {};
            entry = {};
            board = {};
            rebuild = reveal = reuse = {};
            enh_clock.reset_accumulator();
            interp.reset();
            audio.reset_clock();
            if (net.active()) (void)net.take_perf_stats();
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

        rd::ctr::CtrUiHints hints{};
        hints.in_race = in_race && !paused && page == 0;
        hints.confirm_prompt = in_race && (w.pause.prompt != 0 || play_again);
        hints.results_advance = in_race && !paused && !hints.confirm_prompt &&
                                page > 0 && page < 7 && w.settings.game_mode == 0;
        hints.remap_capture = !autotest.active() && bottom_ui.is_remapping();
        hints.confirm_yes_scan = rd::ctr::confirm_scan(w.settings.language_id);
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

        input.sample_frame();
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
                store_controls();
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
        auto touch_x = input.touch_x(), touch_y = input.touch_y();
        const bool tap = autotest.scripted_touch(touch_x, touch_y);
        const auto ui_actions = bottom_ui.handle_touch(tap || input.touch_down(), tap || input.touch_held(),
                                                       touch_x, touch_y, touch_now_ms, in_race);
        if (ui_actions.tab_changed) {
            rd::ctr::log_printf("UI", "tab -> %s", bottom_ui.active_tab_name());
        }
        if (ui_actions.toggle_cheat >= 0 && !in_race && !ctx->game.race_load_stage &&
            !ctx->menu.pending_callback) {
            rd::ctr::toggle_cheat(ctx->menu, input, ui_actions.toggle_cheat);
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
            store_controls();
            rd::ctr::log_printf("UI", "reset controls to defaults");
        }

        if (input.quit_requested()) break;

        const bool net_log = !autotest.active() && rd::ctr::log_net_connected();
        if (!autotest.active()) {
            bool net_shot_req = false;
            if (net_log && (touch_now_ms - last_shot_poll_ms >= 200)) {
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
                pacing.reset();
                prev_present_ns = 0;
            }
        }

        audio.advance_clock(engine);

        const bool pica_race_active = pica_enabled && pica_ready && in_race &&
                                      ctx->world.timing.active &&
                                      !ctx->world.racers.empty() && !ctx->world.cameras.empty();
        const bool test_log = autotest.debug_tab() || autotest.results_test();
        const bool measure_race = pica_race_active && (net_log || test_log);
        const bool consecutive = measure_race && was_pica_race && prev_present_ns != 0;
        rd::ctr::GpuWait wait{};
        rd::ctr::HudUpload overlay_upload{};
        auto debug_pass = rd::ctr::BottomPass::skip;

        bool ok = true;
        bool presented = false;
        bool audio_filled = false;
        bool bottom_ui_updated = false;
        double aud_ms = 0.0;
        auto run_bottom_ui_update = [&](rd::u64 ui_now_ms) {
            rd::ctr::BottomUiTelemetry telem{};
            telem.is_new_3ds = is_new_3ds;
            telem.in_race = ctx->game.in_race != 0;
            telem.paused = ctx->platform.race_paused != 0;
            telem.splitscreen = ctx->world.settings.game_splitscreen != 0;
            telem.state_label = describe_state(*ctx);
            telem.menu_page = ctx->menu.active_page;
            telem.net_status = net.endpoint_summary();
            if (!telem.in_race) telem.codes = ctx->menu.codes;
            telem.wide_aspect = video.is_wide();
            telem.linear_filter = video.is_linear();
            telem.pica_enabled = pica_enabled && pica_ready;
            telem.stereo_active = (osGet3DSliderState() > 0.01f);
            telem.interp_active = interp_active;
            // The music getters acquire the decoder lock. Only Debug uses
            // those values, memory queries or detailed frame statistics.
            if (bottom_ui.active_tab() == rd::ctr::BottomUiTab::debug) {
                // Only move last_ui_push_ms on a real refresh. Under load the
                // one-second deadline must run from the last complete sample.
                if (!bottom_ui.needs_debug_stats(telem, ui_now_ms)) return;
                const auto& ui_pstats = pica_race.last_stats();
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
                if (last_debug_mem_ms == 0 || (ui_now_ms - last_debug_mem_ms) >= 1000u) {
                    cached_debug_mem = rd::ctr::query_mem_stats();
                    last_debug_mem_ms = ui_now_ms;
                }
                telem.linram_free_kib = cached_debug_mem.linear_free_kib;
                telem.heap_used_kib = cached_debug_mem.heap_used_kib;
                telem.heap_total_kib = cached_debug_mem.heap_total_kib;
                telem.vram_free_kib = cached_debug_mem.vram_free_kib;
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
            }
            if (telem.in_race && !ctx->world.racers.empty() &&
                (!in_race || bottom_ui.active_tab() == rd::ctr::BottomUiTab::telemetry)) {
                const auto& r0 = ctx->world.racers[0];
                telem.speed_phys =
                    !ctx->world.physics.empty() ? ctx->world.physics[0].speed : r0.speed_metric;
                telem.rpm = r0.rpm;
                telem.gear = r0.gear;
                telem.lap = r0.completed_laps;
                telem.rank = r0.current_standing_rank;
                telem.lap_elapsed = r0.lap_elapsed;
                telem.lap_best = best_lap.seconds;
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
            const bool network_race =
                (w.settings.multiplayer_mode == 3 || w.settings.multiplayer_mode == 4);
            const bool local_paused = paused && !network_race;
            const bool first_race_frame = !was_pica_race;
            if (first_race_frame) {
                enh_clock.enter_race_mode();
                interp.reset();
                pacing.reset();
                prev_pica_stats = {};
                was_paused_pica = false;
                if (net.active()) (void)net.take_perf_stats();
            }
            was_pica_race = true;

            if (was_paused_pica && !local_paused) {
                enh_clock.enter_race_mode();
                interp.reset();
                pacing.reset();
            }

            int steps = 0;
            if (local_paused) {
                steps = 1;
                // Keep screenshot I/O and VBlank timing out of scripted finish times.
                if (autotest.fixed_steps()) enh_clock.advance_one_race_step();
                else enh_clock.advance_realtime_ns(std::min<rd::u64>(dt_ns, 50'000'000ull));
            } else if (autotest.fixed_steps()) {
                steps = 1;
            } else {
                steps = enh_clock.accumulate_race_ns(pacing.elapsed_ns(video.vblank_counter()));
            }
            const bool pause_only_step = (!local_paused && force_pause_step && steps == 0);
            if (pause_only_step) steps = 1;
            const rd::u64 frame_t0 = real_clock.monotonic_ns();
            double sum_sim_step = 0.0;
            double sum_rnd_step = 0.0;
            double sum_lisa_step = 0.0;
            double sum_hud_step = 0.0;
            bool check_overlay = !was_race_overlay;

            ctx->services.skip_software_race_render = true;

            for (int s = 0; s < steps; ++s) {
                if (!local_paused && !pause_only_step) {
                    if (interp_active) interp.capture_before_tick(*ctx);
                    enh_clock.advance_one_race_step();
                }

                render_start_ns = 0;
                viewport_done_ns = 0;
                if (w.raster.display_dirty) board = {};
                const rd::u64 st0 = real_clock.monotonic_ns();
                ok = engine.tick();
                const auto pass = board.finish_tick(*ctx, ok);
                const rd::u64 st1 = real_clock.monotonic_ns();
                if (!ok) break;
                best_lap.update(*ctx);
                using Pass = rd::ctr::ResultsBoardCache::Pass;
                // A second step can reuse a board that the first step changed.
                check_overlay |= pass != Pass::reuse;
                if (measure_race && pass != Pass::bypass && viewport_done_ns) {
                    auto& sample = pass == Pass::rebuild ? rebuild : pass == Pass::reveal ? reveal : reuse;
                    sample.record(st1 - viewport_done_ns);
                }

                const bool local_paused_step =
                    (ctx->platform.race_paused != 0) && !network_race;
                if (!local_paused && !pause_only_step && interp_active && ctx->game.in_race != 0 &&
                    ctx->world.timing.active && !local_paused_step) {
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

                if (local_paused_step || ctx->game.in_race == 0) {
                    break;
                }
            }
            if (net.active()) net.kick_io();

            video.set_suppress_present(false);

            if (ok && ctx->game.in_race != 0) {
                const bool paused_now = (ctx->platform.race_paused != 0);
                const bool local_paused_now = paused_now && !network_race;
                if (was_paused_pica && !local_paused_now) {
                    enh_clock.enter_race_mode();
                    interp.reset();
                    pacing.reset();
                }
                was_paused_pica = local_paused_now;

                const bool use_interp_now = interp_active && !local_paused_now;
                const double alpha =
                    (autotest.fixed_steps() || !use_interp_now)
                        ? 1.0
                        : enh_clock.interpolation_alpha(true);
                const bool show_results_overlay =
                    (ctx->world.results.page != 0 && !ctx->world.results_fading());
                const bool show_race_overlay = show_results_overlay || paused_now;
                bool upload_overlay = false;
                // Interpolation and settled Results leave the indexed overlay unchanged.
                if (show_race_overlay && check_overlay) {
                    const uint32_t h = fnv1a_pixels_hash(ctx->primary_surface.pixels);
                    if (!was_race_overlay || h != last_overlay_hash) {
                        upload_overlay = true;
                        last_overlay_hash = h;
                    }
                }
                // Release menu GPU resources before baking track pages/VBOs so VRAM never collides.
                pica_menu.release_resources();
                // Bake static track/car VBOs and upload textures to VRAM BEFORE C3D_FrameBegin.
                if (first_race_frame) rd::ctr::apply_vehicle_cheats(*ctx);
                const bool track_ready = pica_race.ensure_track_ready(*ctx, video.is_linear());
                const bool hud_on_bottom =
                    bottom_ui.swap_ui_active() && !paused_now && ctx->world.results.page == 0 &&
                    ctx->world.settings.game_splitscreen == 0;
                // Refresh before deciding whether to draw. Dirty text must reach the
                // display even if every frame has one or more simulation steps.
                const rd::u64 ui_now_ms = real_clock.real_ms();
                const bool immediate = paused_now || ui_actions.ui_dirty || force_ui_present ||
                                       bottom_ui.needs_redraw();
                if (pacing.refresh_ui(steps, immediate,
                                      bottom_ui.active_tab() == rd::ctr::BottomUiTab::telemetry,
                                      ui_now_ms - last_ui_push_ms)) {
                    run_bottom_ui_update(ui_now_ms);
                }
                bottom_ui_updated = true;
                const auto bottom = hud_on_bottom ? rd::ctr::BottomPass::redraw : bottom_ui.race_pass();
                const bool redraw_bottom = bottom != rd::ctr::BottomPass::skip;
                if (bottom_ui.active_tab() == rd::ctr::BottomUiTab::debug) debug_pass = bottom;
                const bool stereo_now = (osGet3DSliderState() > 0.01f);
                presented = track_ready && video.present_pica_race(
                    [&] {
                        return pica_race.prepare_frame(*ctx, video.is_wide(), video.is_linear(),
                                                       use_interp_now ? &interp : nullptr, alpha,
                                                       true, stereo_now, hud_on_bottom);
                    },
                    [&] {
                        pica_race.commit_gpu_uploads(video.is_linear());
                        if (first_race_frame) video.prepare_hud_overlay();
                        if (upload_overlay) {
                            const auto& surf = ctx->primary_surface;
                            overlay_upload = video.update_hud_overlay(
                                {rd::u32(surf.width), rd::u32(surf.height), rd::u32(surf.width),
                                 surf.pixels, &surf.palette},
                                ctx->world.raster.panel_lookup, pica_race.panel_colors(*ctx));
                        } else if (!show_race_overlay && was_race_overlay) {
                            video.clear_hud_overlay();
                        }
                    },
                    [&](float eye_slider, bool flip_vbo) {
                        pica_race.draw_prepared(eye_slider, flip_vbo);
                    },
                    show_race_overlay, bottom, !video.is_wide(),
                    [&] {
                        const rd::u64 aud_t0 = real_clock.monotonic_ns();
                        audio.fill_audio_budgeted(engine, pacing.target_blocks, pacing.refill_limit);
                        aud_ms = static_cast<double>(real_clock.monotonic_ns() - aud_t0) / 1'000'000.0;
                        audio_filled = true;
                    },
                    hud_on_bottom ? std::function<void()>([&] { pica_race.draw_bottom_hud(); })
                                  : std::function<void()>{},
                    consecutive ? &wait : nullptr);
                was_race_overlay = show_race_overlay;
                if (presented && redraw_bottom) bottom_ui.consume_redraw();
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
                } else if (!presented) {
                    rd::ctr::log_printf("VIDEO", "Race setup failed, using software rendering");
                    pica_enabled = false;
                    ctx->services.skip_software_race_render = false;
                    ctx->world.raster.display_dirty = true;
                    rd::ctr::enforce_3ds_menu_locks(*ctx, false);
                    pica_race.release_track_textures();
                    video.clear_hud_overlay();
                } else if (autotest.active() && !paused_now) {
                    autotest.record_race_frame(steps, redraw_bottom, real_clock.real_ms(), audio);
                }
                prev_pica_stats = pica_race.last_stats();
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
            if (was_pica_race) board = {};
            was_pica_race = false;
            was_paused_pica = false;
            ctx->services.skip_software_race_render = false;
            video.set_suppress_present(false);
            if (!in_race) {
                // A menu draw can run inside tick(). Parse a newly selected pane
                // before that draw uses the shared text buffer.
                if (ui_actions.ui_dirty) run_bottom_ui_update(real_clock.real_ms());
                was_race_overlay = false;
                last_overlay_hash = 0;
                interp.reset();
                pica_race.release_track_textures();
                video.clear_hud_overlay();
            }

            if (!in_race) {
                rd::ctr::enforce_3ds_menu_locks(*ctx, pica_enabled);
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
            if (net.active()) net.kick_io();
            if (bottom_ui.network_dialog_active()) {
                finish_modal_timing();
            }
            best_lap.update(*ctx);
            presented = (video.present_count() > prev_presents);
            tick_ms = static_cast<double>(t1 - t0) / 1'000'000.0;
            // The last loading tick can enter the race and release the backdrop.
            // Test post-tick state before interpreting a missing backdrop as failure.
            const bool menu_gpu_now = ok && !in_race && !ctx->game.in_race &&
                                      pica_enabled && pica_menu_ready &&
                                      ctx->menu_graphics.gpu_menu_active &&
                                      ctx->game.race_load_stage == 0 &&
                                      ctx->world.loading.top.empty();
            if (menu_gpu_now) {
                const bool menu_ready = pica_menu.ensure_ready(*ctx, video.is_linear());
                const bool redraw_bottom = bottom_ui.needs_redraw();
                const bool stereo_now = (osGet3DSliderState() > 0.01f);
                presented = menu_ready && video.present_pica_race(
                    [&] {
                        return pica_menu.prepare_frame(*ctx, video.is_wide(), video.is_linear(),
                                                       stereo_now);
                    },
                    [&] { pica_menu.commit_gpu_uploads(*ctx, video.is_linear()); },
                    [&](float eye_slider, bool flip_vbo) {
                        pica_menu.draw_prepared(eye_slider, flip_vbo);
                    },
                    false, redraw_bottom ? rd::ctr::BottomPass::redraw : rd::ctr::BottomPass::skip, true,
                    [&] {
                        const rd::u64 aud_t0 = real_clock.monotonic_ns();
                        audio.fill_audio(engine);
                        aud_ms = static_cast<double>(real_clock.monotonic_ns() - aud_t0) / 1'000'000.0;
                        audio_filled = true;
                        run_bottom_ui_update(real_clock.real_ms());
                        bottom_ui_updated = true;
                    });
                if (presented && redraw_bottom) bottom_ui.consume_redraw();
                if (!presented && !video.gpu_hung()) {
                    rd::ctr::log_printf("VIDEO", "Menu setup failed, using software menus");
                    pica_menu_ready = false;
                    ctx->services.skip_software_menu_3d = false;
                    ctx->menu.motion.redraw = 1;
                    pica_menu.release_resources();
                }
                tick_ms = static_cast<double>(real_clock.monotonic_ns() - t0) / 1'000'000.0;
            } else if (ctx->game.in_race || !ctx->menu_graphics.gpu_menu_active || !pica_enabled) {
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

        if (video.gpu_hung()) {
            error_exit = true;
            autotest.write_failure(*ctx, video, audio, cd_audio, profile, "GPU timeout");
            break;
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
                if (consecutive) {
                    const auto lap = w.racers.empty() ? 0 : w.racers[0].completed_laps + 1;
                    waits.record(wait, previous_scene, dt_ms, debug_pass, sim_ms,
                                 prev_pica_stats.cpu_build_ms, lap, describe_state(*ctx),
                                 bottom_ui.active_tab_name());
                    if (!page && w.results.page && !w.results_fading()) {
                        entry = {dt_ms, sim_ms, hud_ms, prev_pica_stats.cpu_build_ms,
                                 gpu_conv_ms, wait, overlay_upload};
                    }
                }
            }
            if (measure_race) {
                // Preserve the predecessor across heartbeat boundaries. The
                // next queue probe belongs to the scene just submitted.
                previous_scene = {debug_pass, video.stereo_active(), prev_pica_stats.triangles,
                                  prev_pica_stats.batches, prev_pica_stats.candidates,
                                  prev_pica_stats.dyn_blend_tris, prev_pica_stats.line_blend_tris};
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
                pending_name_page = ctx->menu.active_page;
            } else {
                input.inject_key_tap(1); // Esc cancels name edit cleanly
                rd::ctr::log_printf("UI", "swkbd cancelled");
            }
            enh_clock.set_frozen(false);
            audio.reset_clock();
            prev_loop_ns = real_clock.monotonic_ns();
            pacing.reset();
            prev_present_ns = 0;
            last_fps_ms = real_clock.real_ms();
            last_presents = video.present_count();
            bottom_ui.mark_dirty();
        }
        if (pending_name_page && !ctx->menu.editing_name) {
            const auto& settings = ctx->menu.saved_settings();
            const auto& name = pending_name_page == 12 ? settings.player1_custom_name
                                                       : settings.player2_custom_name;
            if (std::strncmp(name.data(), ctx->menu.draft_name.data(), name.size()) != 0) {
                rd::ctr::log_printf("UI", "swkbd draft was not applied");
            } else if (store_profile()) {
                rd::ctr::log_printf("UI", "swkbd name saved");
            }
            pending_name_page = 0;
        }
        prev_editing_name = ctx->menu.editing_name;

        if (ctx->menu.callback == 4 || ctx->menu.callback == 5) {
            store_profile(ctx->menu.callback == 5);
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
            if (net_log || test_log) {
                log_gpu_waits(waits, test_log);
                const auto write = test_log ? rd::ctr::log_printf : rd::ctr::log_net_printf;
                if (entry.frame_ms > 0) {
                    const auto& e = entry;
                    write("ENTRY", "Results frame_ms=%.2f sim_ms=%.2f hud_ms=%.2f build_ms=%.2f "
                          "vb_us=%u gx_us=%u guard_us=%u submit_us=%u overlay_us=%u upload=%d alloc=%d fit=%d",
                          e.frame_ms, e.sim_ms, e.hud_ms, e.build_ms, us(e.wait.vblank_ticks),
                          us(e.wait.queue_ticks), us(e.wait.guard_ticks), us(e.wait.submit_ticks),
                          unsigned(e.overlay_ms * 1000.0 + 0.5), int(e.upload.uploaded),
                          int(e.upload.allocated), int(e.upload.fitted));
                }
                if (rebuild.count || reveal.count || reuse.count) {
                    write("BOARD", "rebuild=%u reveal=%u reuse=%u rebuild_us=%u reveal_us=%u reuse_us=%u",
                          rebuild.count, reveal.count, reuse.count,
                          rebuild.avg_us(), reveal.avg_us(), reuse.avg_us());
                }
            }
            if (net_log && net.active()) {
                const auto ns = net.take_perf_stats();
                rd::ctr::log_net_printf(
                    "NET_STAT",
                    "tx=%lu(%luB,%.1fms,max=%.1fms,eag=%lu) rx=%lu(%luB,%.1fms,max=%.1fms) c0=%.2fms",
                    static_cast<unsigned long>(ns.tx_calls),
                    static_cast<unsigned long>(ns.tx_bytes),
                    ns.tx_ms, ns.max_tx_ms,
                    static_cast<unsigned long>(ns.tx_eagain),
                    static_cast<unsigned long>(ns.rx_calls),
                    static_cast<unsigned long>(ns.rx_bytes),
                    ns.rx_ms, ns.max_rx_ms, ns.core0_ms);
            }
            rebuild = reveal = reuse = {};
            entry = {};
            waits = {};
            ft_min_ms = 1e9;
            ft_max_ms = 0.0;
            ft_over19 = 0;
            ft_over25 = 0;
            ft_count = 0;
        }

        if (!bottom_ui_updated) {
            run_bottom_ui_update(now_ms);
        }

        if ((ui_actions.ui_dirty || force_ui_present || save_warning_pending) && !presented) {
            video.present_ui_only();
        } else if (!presented && ctx->game.in_race != 0 && ctx->platform.race_paused == 0) {
            svcSleepThread(1'000'000LL);
        }
        save_warning_pending = false;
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
        store_profile();
    }

    engine.shutdown();
    const bool idle = shutdown_backends();
    rd::ctr::log_close();
    if (!idle) return 1;

    if (save_warning_pending && !autotest.active()) {
        wait_for_start_exit("Save failed!", "Check the SD card and free space.", nullptr);
    } else if (error_exit && !autotest.active()) {
        wait_for_start_exit(
            "Engine stopped with an error:",
            ctx->world.load_error.empty() ? "(no error message)" : ctx->world.load_error.c_str(),
            nullptr);
    }

    gfxExit();
    return error_exit ? 1 : 0;
}
