// Headless Linux rd::Engine + TcpTransport peer used to verify live cross-play
// against RacingDynamite.3dsx running in Azahar over real TCP sockets.
#include "headless_backend.hpp"
#include "tcp_transport.hpp"

#include <rd/core/engine.hpp>

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

namespace {

volatile std::sig_atomic_t g_stop_requested = 0;

void handle_signal(int) noexcept {
    g_stop_requested = 1;
}

class PeerClock final : public rd::hal::IClock {
  public:
    rd::u64 monotonic_ms() const noexcept override { return ms_; }
    rd::u64 monotonic_ns() const noexcept override { return ms_ * 1'000'000ull; }
    void advance(rd::u64 delta_ms) noexcept { ms_ += delta_ms; }

  private:
    rd::u64 ms_ = 0;
};

} // namespace

int main(int argc, char** argv) {
    using Setup = rd::hal::INetworkTransport::Setup;
    Setup role = Setup::cancelled;
    std::string endpoint;
    std::string data_dir;
    int track = 0;
    int max_seconds = 90;
    int race_ticks_target = 0; // 0 = run until SIGTERM or timeout

    std::signal(SIGTERM, handle_signal);
    std::signal(SIGINT, handle_signal);

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--host" && i + 1 < argc) {
            role = Setup::host;
            endpoint = argv[++i];
        } else if (arg == "--join" && i + 1 < argc) {
            role = Setup::join;
            endpoint = argv[++i];
        } else if (arg == "--data" && i + 1 < argc) {
            data_dir = argv[++i];
        } else if (arg == "--track" && i + 1 < argc) {
            track = std::clamp(std::atoi(argv[++i]), 0, 6);
        } else if (arg == "--timeout" && i + 1 < argc) {
            max_seconds = std::max(5, std::atoi(argv[++i]));
        } else if (arg == "--race-ticks" && i + 1 < argc) {
            race_ticks_target = std::max(0, std::atoi(argv[++i]));
        } else {
            std::fprintf(stderr, "Usage: ctr_net_peer (--host|--join) IP:PORT --data DIR [--track N]\n");
            return 2;
        }
    }
    if (role == Setup::cancelled || endpoint.empty() || data_dir.empty()) {
        std::fprintf(stderr, "Missing --host/--join or --data\n");
        return 2;
    }

    PeerClock clock;
    rd::headless::HeadlessVideoOutput video;
    rd::headless::HeadlessInputSource input;
    rd::headless::PosixCaseInsensitiveVfs vfs(data_dir);
    rd::headless::TcpTransport tcp;
    if (!tcp.configure(role, endpoint)) {
        std::fprintf(stderr, "[peer] Invalid endpoint: %s\n", endpoint.c_str());
        return 2;
    }

    auto ctx = std::make_unique<rd::EngineContext>();
    ctx->services.clock = &clock;
    ctx->services.video = &video;
    ctx->services.input = &input;
    ctx->services.vfs = &vfs;
    ctx->services.network = &tcp;
    ctx->intro.requested = false;

    rd::Engine engine(*ctx);
    if (!engine.init()) {
        std::fprintf(stderr, "[peer] engine.init() failed: %s\n", ctx->world.load_error.c_str());
        return 1;
    }

    auto step = [&](rd::u64 ms = 28) -> bool {
        clock.advance(ms);
        if (!engine.tick()) {
            std::fprintf(stderr, "[peer] engine.tick() stopped: %s\n", ctx->world.load_error.c_str());
            return false;
        }
        return true;
    };
    auto tap = [&](rd::u8 scan) -> bool {
        input.push_key({scan, true});
        if (!step(16)) return false;
        input.push_key({scan, false});
        if (!step(16)) return false;
        for (int i = 0; i < 40 && ctx->menu.control_delay; ++i) {
            if (!step(16)) return false;
        }
        return true;
    };

    // Wait for Language menu (24) -> Main Menu (23) -> Multi Player (20).
    for (int i = 0; i < 40 && (ctx->game.menu_state != 1 || ctx->menu.active_page != 24); ++i) {
        if (!step(16)) return 1;
    }
    if (!tap(28)) return 1; // Lang -> Main (23)
    if (!tap(208)) return 1; // Down -> Multi Player
    if (!tap(28)) return 1; // Enter -> page 20
    if (!tap(208)) return 1; // Down -> Network Game (row 1)

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(max_seconds);

    // Retry connect if joining before Azahar host starts listening.
    while (ctx->menu.active_page == 20 && !g_stop_requested) {
        if (std::chrono::steady_clock::now() >= deadline) {
            std::fprintf(stderr, "[peer] Timed out opening session on %s\n", endpoint.c_str());
            return 1;
        }
        if (!tap(28)) return 1;
        if (ctx->menu.active_page == 20) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
    }
    if (g_stop_requested) return 1;

    if (role == Setup::host) {
        std::fprintf(stderr, "[peer] Host listening on %s (port=%u)\n",
                     endpoint.c_str(), static_cast<unsigned>(tcp.port()));
        std::fflush(stderr);
        // Mode (18): select Single Race (1).
        while (ctx->menu.active_page == 18 && ctx->menu.selected_item != 1) {
            if (!tap(208)) return 1;
        }
        if (ctx->menu.active_page == 18 && !tap(28)) return 1;
        // Pick a distinct car on the Linux peer so both human cars stand out visually.
        ctx->menu.values[17][0] = 3;
        // Car (17) -> Track (15).
        for (int i = 0; i < 10 && (ctx->menu.active_page == 16 || ctx->menu.active_page == 17); ++i) {
            if (!tap(28)) return 1;
        }
        // Track (15) -> Lobby (14).
        while (ctx->menu.active_page == 15) {
            if (ctx->menu.selected_item < track) {
                if (!tap(208)) return 1;
            } else if (ctx->menu.selected_item > track) {
                if (!tap(200)) return 1;
            } else {
                if (!tap(28)) return 1;
            }
        }
    } else {
        std::fprintf(stderr, "[peer] Joined host %s\n", endpoint.c_str());
        std::fflush(stderr);
        // Pick a distinct car on the Linux peer so both human cars stand out visually.
        ctx->menu.values[17][0] = 3;
        // Client Car (17) -> Lobby (14).
        for (int i = 0; i < 10 && (ctx->menu.active_page == 16 || ctx->menu.active_page == 17); ++i) {
            if (!tap(28)) return 1;
        }
    }

    if (ctx->menu.active_page != 14) {
        std::fprintf(stderr, "[peer] Expected lobby page 14, got %d\n", ctx->menu.active_page);
        return 1;
    }
    std::fprintf(stderr, "[peer] In lobby (mode=%d)\n", ctx->menu.session.mode);
    std::fflush(stderr);

    int lobby_peer_ticks = 0;
    bool host_started = false;
    int race_ticks = 0;
    int seen_mp_mode = 0;
    int max_peers = 0;
    double peak_speed = 0.0;
    bool gas_down = false;

    while (!g_stop_requested && std::chrono::steady_clock::now() < deadline) {
        if (!ctx->game.in_race) {
            if (race_ticks >= 20) {
                // Remote host/peer ended the session cleanly; stop and report success.
                break;
            }
            if (!step(16)) break;
            if (ctx->menu.active_page == 14 && ctx->menu.session.peers > 0) {
                max_peers = std::max(max_peers, static_cast<int>(ctx->menu.session.peers));
                ++lobby_peer_ticks;
                if (role == Setup::host && !host_started && lobby_peer_ticks >= 90 &&
                    ctx->menu.control_delay == 0 && ctx->menu.pending_callback == 0) {
                    std::fprintf(stderr, "[peer] Host starting race (peers=%d)\n", ctx->menu.session.peers);
                    std::fflush(stderr);
                    if (!tap(28)) break;
                    host_started = true;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
        } else if (!ctx->world.timing.active) {
            // wait_for_peers barrier
            if (!step(16)) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        } else {
            if (!gas_down) {
                input.push_key({200, true}); // Up arrow = accelerate in keyboard mode
                gas_down = true;
                seen_mp_mode = ctx->world.settings.multiplayer_mode;
                std::fprintf(stderr, "[peer] Live race started (multiplayer_mode=%d, racers=%zu)\n",
                             seen_mp_mode, ctx->world.racers.size());
                std::fflush(stderr);
            }
            if (!step(28)) break;
            ++race_ticks;
            if (!ctx->world.physics.empty()) {
                peak_speed = std::max(peak_speed, std::abs(ctx->world.physics[0].speed));
            }
            if (race_ticks_target > 0 && race_ticks >= race_ticks_target) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }

    std::fprintf(stderr, "[peer] Done: race_ticks=%d mp_mode=%d peak_speed=%.2f max_peers=%d\n",
                 race_ticks, seen_mp_mode, peak_speed, max_peers);
    std::fflush(stderr);
    engine.shutdown();
    return (race_ticks >= 20 && (seen_mp_mode == 3 || seen_mp_mode == 4)) ? 0 : 1;
}
