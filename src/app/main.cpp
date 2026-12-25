#include "app/autotest.hpp"
#include "backend/ctr_backend.hpp"
#include "backend/ctr_vfs.hpp"
#include "backend/ctr_video_c3d.hpp"

#include <rd/core/engine.hpp>
#include <rd/core/hal/network.hpp>

#include <3ds.h>

#include <algorithm>
#include <cstdio>
#include <memory>

// Reserve 512 KiB main thread stack (default 3DS stack is ~32 KiB).
extern "C" {
::u32 __stacksize__ = 512 * 1024;
}

namespace {

void wait_for_start_exit(const char* title, const char* line1, const char* line2) {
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

const char* describe_state(const rd::EngineContext& ctx) noexcept {
    if (ctx.intro.elapsed > 0.0 || ctx.intro.started) return "Intro   ";
    if (ctx.game.in_race) {
        if (ctx.platform.race_paused) return "Paused  ";
        if (ctx.world.results.page != 0) return "Results ";
        return "Race    ";
    }
    return "Menu    ";
}

} // namespace

int main(int, char**) {
    // Enable 804 MHz + L2 cache on New 3DS (safe no-op on Old 3DS).
    osSetSpeedupEnable(true);

    gfxInitDefault();
    PrintConsole bottom_console{};
    consoleInit(GFX_BOTTOM, &bottom_console);

    bool is_new_3ds = false;
    APT_CheckNew3DS(&is_new_3ds);

    std::printf("\x1b[1;1HRacing Dynamite 3DS (Phase 1)\n");
    std::printf("Model: %s\n", is_new_3ds ? "New 3DS (804 MHz)" : "Old 3DS (268 MHz)");
    std::printf("Checking SD card data...\n");

    rd::ctr::CtrVfs vfs("sdmc:/3ds/RacingDynamite/data", "sdmc:/3ds/RacingDynamite/profile");
    if (!vfs.has_required_data()) {
        wait_for_start_exit(
            "Missing Ignition game data!",
            "Expected: sdmc:/3ds/RacingDynamite/data/",
            "Run ./dev prepare-assets <GOG_DIR> --azahar");
        gfxExit();
        return 0;
    }

    rd::ctr::CtrVideoC3d video;
    if (!video.open()) {
        wait_for_start_exit(
            "Failed to initialize citro3d/citro2d!",
            "Check GPU/VRAM availability.",
            nullptr);
        gfxExit();
        return 1;
    }

    rd::ctr::CtrClock clock;
    rd::ctr::CtrInput input;
    rd::ctr::NullCdAudio null_cd;
    rd::hal::NullNetworkTransport null_net;

    // EngineContext is large; always allocate on the heap on 3DS.
    auto ctx = std::make_unique<rd::EngineContext>();
    ctx->services.clock = &clock;
    ctx->services.video = &video;
    ctx->services.input = &input;
    ctx->services.vfs = &vfs;
    ctx->services.audio = nullptr;
    ctx->services.audio_device_failed = true;
    ctx->services.automatic_music = false;
    ctx->services.cd_audio = &null_cd;
    ctx->services.network = &null_net;

    rd::Engine engine(*ctx);
    if (!engine.init()) {
        video.close();
        wait_for_start_exit(
            "Engine initialization failed!",
            ctx->world.load_error.empty() ? "Check data/ integrity." : ctx->world.load_error.c_str(),
            nullptr);
        gfxExit();
        return 1;
    }

    // Default fresh 3DS session to Joystick Mode 1 and 320x200.
    ctx->menu.values[12][2] = 1;
    ctx->world.settings.resolution_mode = 0;
    ctx->intro.requested = true;

    rd::ctr::CtrAutoTest autotest;
    if (autotest.load_if_present()) {
        autotest.set_hardware_info(is_new_3ds);
    }

    std::printf("\x1b[2J");

    rd::u64 render_start_ns = 0;
    engine.on_entry = [&](std::string_view name, rd::u32) {
        if (name == "Race_RenderViewportFrame") {
            render_start_ns = clock.monotonic_ns();
        }
    };

    rd::u64 last_status_ms = clock.real_ms();
    rd::u64 last_presents = 0;
    double fps = 0.0;
    double last_tick_ms = 0.0;
    double last_sim_ms = 0.0;
    double last_rnd_ms = 0.0;
    double last_gpu_ms = 0.0;
    bool error_exit = false;

    while (aptMainLoop()) {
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
        hints.confirm_yes_scan = yes_scans[std::min<rd::u32>(5u, w.settings.language_id)];
        input.set_ui_hints(hints);

        if (autotest.active()) {
            autotest.before_tick(*ctx, input);
        }

        input.poll();
        if (input.consume_aspect_toggle()) video.toggle_aspect();
        if (input.consume_filter_toggle()) video.toggle_filter();
        if (input.quit_requested()) break;

        clock.begin_frame(50);
        render_start_ns = 0;
        const rd::u64 prev_presents = video.present_count();
        const rd::u64 t0 = clock.monotonic_ns();
        const bool ok = engine.tick();
        const rd::u64 t1 = clock.monotonic_ns();
        last_tick_ms = static_cast<double>(t1 - t0) / 1'000'000.0;
        last_gpu_ms = (video.present_count() > prev_presents) ? video.last_present_ms() : 0.0;
        last_rnd_ms = (render_start_ns > 0)
                          ? static_cast<double>(t1 - render_start_ns) / 1'000'000.0
                          : 0.0;
        last_sim_ms = std::max(0.0, last_tick_ms - last_rnd_ms - last_gpu_ms);

        if (!ok) {
            if (!input.quit_requested() && !ctx->menu.exit_requested) {
                error_exit = true;
                if (autotest.active()) {
                    autotest.write_failure(*ctx, video,
                        ctx->world.load_error.empty() ? "engine.tick() returned false"
                                                      : ctx->world.load_error);
                }
            }
            break;
        }

        if (autotest.active()) {
            autotest.after_tick(*ctx, video, last_tick_ms, last_sim_ms, last_rnd_ms, last_gpu_ms,
                                linearSpaceFree() / 1024);
            if (autotest.finished()) break;
        }

        const rd::u64 now_ms = clock.real_ms();
        if (now_ms - last_status_ms >= 250) {
            const rd::u64 dt = now_ms - last_status_ms;
            const rd::u64 presents = video.present_count();
            if (dt > 0) {
                fps = static_cast<double>(presents - last_presents) * 1000.0 / static_cast<double>(dt);
            }
            last_presents = presents;
            last_status_ms = now_ms;

            std::printf("\x1b[1;1H");
            std::printf("Racing Dynamite 3DS (Phase 1)       \n");
            std::printf("------------------------------------\n");
            std::printf("Model:  %-24s\n", is_new_3ds ? "New 3DS (804 MHz)" : "Old 3DS (268 MHz)");
            std::printf("State:  %s (page %2ld)        \n",
                        describe_state(*ctx), static_cast<long>(ctx->menu.active_page));
            std::printf("FPS:    %5.1f   Tick: %6.1f ms     \n", fps, last_tick_ms);
            std::printf("Break:  Sim %5.1f Rnd %5.1f GPU %4.1f\n",
                        last_sim_ms, last_rnd_ms, last_gpu_ms);
            std::printf("Video:  %lux%lu  %s  %-7s    \n",
                        static_cast<unsigned long>(video.mode_width()),
                        static_cast<unsigned long>(video.mode_height()),
                        video.is_wide() ? "Full" : "4:3 ",
                        video.is_linear() ? "Linear" : "Nearest");
            std::printf("LinRAM: %5lu KiB free              \n",
                        static_cast<unsigned long>(linearSpaceFree() / 1024));
            std::printf("Audio:  Silent (Phase 2: ndsp)      \n\n");
            std::printf("Controls:                           \n");
            std::printf("  CPad/DPad : Steer / Menu          \n");
            std::printf("  A / R     : Gas / Confirm         \n");
            std::printf("  B / L     : Brake / Back          \n");
            std::printf("  Y / X     : Turbo / Rear View     \n");
            std::printf("  START     : Pause / Skip / Esc    \n");
            std::printf("  SEL + L/R : Aspect / Filter       \n");
            std::printf("  L+R+ST+SL : Exit to Homebrew      \n");
        }
    }

    engine.shutdown();
    video.close();

    if (error_exit && !autotest.active()) {
        wait_for_start_exit(
            "Engine stopped with an error:",
            ctx->world.load_error.empty() ? "(no error message)" : ctx->world.load_error.c_str(),
            nullptr);
    }

    gfxExit();
    return error_exit ? 1 : 0;
}
