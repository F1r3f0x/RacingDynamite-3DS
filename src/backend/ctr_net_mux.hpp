#ifndef RD_CTR_NET_MUX_HPP
#define RD_CTR_NET_MUX_HPP

#include "backend/ctr_network.hpp"
#include "backend/ctr_uds.hpp"

#include <rd/core/hal/network.hpp>
#include <rd/core/types.hpp>

#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace rd::ctr {

// Unified 3DS INetworkTransport multiplexing between Wi-Fi LAN TCP (soc:U)
// and router-free Ad-Hoc Local Wireless (nwm::UDS).
class CtrNetworkTransport final : public rd::hal::INetworkTransport {
  public:
    struct PromptResult {
        Setup role = Setup::cancelled;
        NetworkMode mode = NetworkMode::wifi;
        UdsHostInfo local_target{};
        std::string local_name;
    };

    using PromptFn = std::function<PromptResult(NetworkConfig& cfg, const std::string& error_msg)>;

    CtrNetworkTransport() = default;
    CtrNetworkTransport(const CtrNetworkTransport&) = delete;
    CtrNetworkTransport& operator=(const CtrNetworkTransport&) = delete;
    ~CtrNetworkTransport() override { close_session(); }

    PromptFn prompt;
    CtrTcpTransport::ConnectPumpFn connect_pump;
    CtrTcpTransport::SetupDoneFn on_setup_done;

    void set_config(const NetworkConfig& cfg) {
        config_ = cfg;
        tcp_.set_config(cfg);
    }
    const NetworkConfig& config() const noexcept { return config_; }

    // Pre-configure a Wi-Fi TCP session (used by scripted / autotest runs).
    bool configure(Setup role, std::string_view endpoint) {
        return tcp_.configure(role, endpoint);
    }
    void clear_configured() noexcept { tcp_.clear_configured(); }

    // Local Wireless discovery helpers for the bottom-screen room browser.
    bool scan_local_hosts(std::vector<UdsHostInfo>& out, std::string& out_error);
    void end_local_discovery();

    NetworkMode active_mode() const noexcept { return active_mode_; }
    void kick_io() noexcept;
    NetPerfStats take_perf_stats() noexcept;
    std::string endpoint_summary() const;
    const std::string& last_error() const noexcept { return last_error_; }

    Setup setup_session() override;
    void close_session() override;
    void poll_players() override;
    void service() override;
    void limit_peers(rd::u32 count) override;
    void seal() override;
    bool active() const noexcept override;
    bool disconnected() const noexcept override;
    rd::u32 peer_count() const noexcept override;
    bool peer_active(rd::u32 slot) const noexcept override;
    bool send(rd::u32 slot, std::span<const rd::u8> payload) override;
    std::size_t receive(rd::u32& slot, std::span<rd::u8> dst) override;

  private:
    rd::hal::INetworkTransport& current() noexcept;
    const rd::hal::INetworkTransport& current() const noexcept;

    CtrTcpTransport tcp_;
    CtrUdsTransport uds_;
    NetworkConfig config_{};
    NetworkMode active_mode_ = NetworkMode::wifi;
    std::string last_error_;
};

} // namespace rd::ctr

#endif // RD_CTR_NET_MUX_HPP
