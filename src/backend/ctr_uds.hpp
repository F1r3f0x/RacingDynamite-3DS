#ifndef RD_CTR_UDS_HPP
#define RD_CTR_UDS_HPP

#include "backend/ctr_network_proto.hpp"

#include <rd/core/hal/network.hpp>
#include <rd/core/hal/roster.h>
#include <rd/core/types.hpp>

#include <array>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace rd::ctr {

// Discovered nearby 3DS Local Wireless (nwm::UDS) host.
// Keeps <3ds.h> out of the header by storing udsNetworkStruct opaquely.
struct UdsHostInfo {
    std::string host_name;
    rd::u8 cur_players = 1u;
    rd::u8 max_players = 8u;
    rd::u8 channel = 0u;
    std::array<rd::u8, 6> host_mac{};
    std::array<rd::u8, 264> raw_network{};
};

// Nintendo 3DS router-free Ad-Hoc Local Wireless (nwm::UDS) transport.
// Runs steady-state UDS send/receive/status polling on a background Core 0
// worker thread (main_prio + 1) with selective reliability for lobby/control/event
// packets and coalesced unreliable datagrams for 35.7 Hz race state updates.
class CtrUdsTransport final : public rd::hal::INetworkTransport {
  public:
    CtrUdsTransport();
    CtrUdsTransport(const CtrUdsTransport&) = delete;
    CtrUdsTransport& operator=(const CtrUdsTransport&) = delete;
    ~CtrUdsTransport() override;

    // Scan for nearby Racing Dynamite 3DS Local Wireless hosts.
    // Initializes UDS if not already initialized; call end_discovery() if cancelled.
    bool scan_hosts(std::vector<UdsHostInfo>& out, std::string& out_error);
    // Exits UDS if initialized only for discovery (restoring infrastructure Wi-Fi).
    void end_discovery();

    Setup open_host(std::string_view host_name);
    Setup open_join(const UdsHostInfo& target, std::string_view player_name);

    void kick_io() noexcept;
    NetPerfStats take_perf_stats() noexcept;
    std::string endpoint_summary() const;
    const std::string& last_error() const noexcept { return last_error_; }

    Setup setup_session() override { return Setup::cancelled; }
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
    struct Worker;

    bool ensure_uds_init(const char* username);
    void release_uds_init();
    bool start_worker();
    void stop_worker();
    void worker_loop();
    void refresh();

    Setup active_role_ = Setup::cancelled;
    rd::u32 limit_ = 7u;
    rd::u32 cursor_ = 0u;
    rd::u8 channel_ = 0u;
    bool uds_initialized_ = false;
    bool network_active_ = false;
    bool bind_active_ = false;
    bool running_ = false;
    bool lost_ = false;
    RdRoster roster_{};
    std::unique_ptr<Worker> io_;
    std::string room_name_;
    std::string joined_host_name_;
    std::string last_error_;
};

} // namespace rd::ctr

#endif // RD_CTR_UDS_HPP
