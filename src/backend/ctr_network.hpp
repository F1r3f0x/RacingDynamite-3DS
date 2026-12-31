#ifndef RD_CTR_NETWORK_HPP
#define RD_CTR_NETWORK_HPP

#include "backend/ctr_network_proto.hpp"

#include <rd/core/hal/network.hpp>
#include <rd/core/hal/roster.h>
#include <rd/core/types.hpp>

#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace rd::ctr {

// 3DS Wi-Fi LAN TCP transport using libctru soc:U, wire-compatible with
// upstream/port/backends/headless/tcp_transport.cpp (3DS <-> 3DS / Azahar / Linux).
// Offloads all steady-state socket I/O to a background Core 0 worker thread so
// Core 0's 60 FPS simulation and PICA200 render loop never stall on soc:U IPC.
class CtrTcpTransport final : public rd::hal::INetworkTransport {
  public:
    // Invoked by setup_session() when not pre-configured. Receives the current config
    // and any previous error message; updates cfg and returns host/join/cancelled.
    using PromptFn = std::function<Setup(NetworkConfig& cfg, const std::string& error_msg)>;
    // Optional pump invoked during non-blocking connect() waits; returning false cancels connect.
    using ConnectPumpFn = std::function<bool()>;
    // Invoked once after an interactive prompt loop exits (whether confirmed or cancelled).
    using SetupDoneFn = std::function<void()>;

    CtrTcpTransport();
    CtrTcpTransport(const CtrTcpTransport&) = delete;
    CtrTcpTransport& operator=(const CtrTcpTransport&) = delete;
    ~CtrTcpTransport() override;

    PromptFn prompt;
    ConnectPumpFn connect_pump;
    SetupDoneFn on_setup_done;

    void set_config(const NetworkConfig& cfg) { config_ = cfg; }
    const NetworkConfig& config() const noexcept { return config_; }

    // Pre-configure role and endpoint (IPv4:PORT) for scripted / autotest sessions.
    bool configure(Setup role, std::string_view endpoint);
    void clear_configured() noexcept;
    bool is_configured() const noexcept { return configured_role_ != Setup::cancelled; }
    Setup open_direct(Setup role, const NetworkConfig& cfg);

    Setup active_role() const noexcept { return active_role_; }
    rd::u16 bound_port() const noexcept { return bound_port_; }
    const std::string& last_error() const noexcept { return last_error_; }
    std::string endpoint_summary() const;

    // Signals the background I/O thread to flush coalesced outgoing packets immediately.
    void kick_io() noexcept;
    // Atomically snapshots and resets the background I/O & Core 0 timing counters.
    NetPerfStats take_perf_stats() noexcept;

    Setup setup_session() override;
    void close_session() override;
    void poll_players() override;
    void service() override;
    void limit_peers(rd::u32 count) override;
    void seal() override;
    bool active() const noexcept override { return running_; }
    bool disconnected() const noexcept override { return lost_; }
    rd::u32 peer_count() const noexcept override { return static_cast<rd::u32>(roster_.count); }
    bool peer_active(rd::u32 slot) const noexcept override;
    bool send(rd::u32 slot, std::span<const rd::u8> payload) override;
    std::size_t receive(rd::u32& slot, std::span<rd::u8> dst) override;

  private:
    struct IoWorker;

    Setup open_session(Setup role, rd::u32 addr_be, rd::u16 port);
    bool start_io_thread();
    void stop_io_thread();
    void io_thread_loop();
    void refresh();

    NetworkConfig config_{};
    Setup configured_role_ = Setup::cancelled;
    rd::u32 configured_addr_be_ = 0u;
    rd::u16 configured_port_ = 0u;

    Setup active_role_ = Setup::cancelled;
    rd::u32 limit_ = 7u;
    rd::u32 cursor_ = 0u;
    rd::u16 bound_port_ = 0u;
    bool soc_held_ = false;
    bool running_ = false;
    bool lost_ = false;
    RdRoster roster_{};
    std::unique_ptr<IoWorker> io_;
    std::string local_ip_;
    std::string last_error_;
};

} // namespace rd::ctr

#endif // RD_CTR_NETWORK_HPP
