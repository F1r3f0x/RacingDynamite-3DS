#include "backend/ctr_net_mux.hpp"

namespace rd::ctr {

rd::hal::INetworkTransport& CtrNetworkTransport::current() noexcept {
    if (active_mode_ == NetworkMode::local) return uds_;
    return tcp_;
}

const rd::hal::INetworkTransport& CtrNetworkTransport::current() const noexcept {
    if (active_mode_ == NetworkMode::local) return uds_;
    return tcp_;
}

bool CtrNetworkTransport::scan_local_hosts(std::vector<UdsHostInfo>& out, std::string& out_error) {
    tcp_.close_session();
    return uds_.scan_hosts(out, out_error);
}

void CtrNetworkTransport::end_local_discovery() {
    uds_.end_discovery();
}

void CtrNetworkTransport::kick_io() noexcept {
    if (active_mode_ == NetworkMode::local) {
        uds_.kick_io();
    } else {
        tcp_.kick_io();
    }
}

NetPerfStats CtrNetworkTransport::take_perf_stats() noexcept {
    if (active_mode_ == NetworkMode::local) {
        return uds_.take_perf_stats();
    }
    return tcp_.take_perf_stats();
}

std::string CtrNetworkTransport::endpoint_summary() const {
    if (active_mode_ == NetworkMode::local) {
        return uds_.endpoint_summary();
    }
    return tcp_.endpoint_summary();
}

CtrNetworkTransport::Setup CtrNetworkTransport::setup_session() {
    close_session();
    last_error_.clear();

    if (tcp_.is_configured()) {
        active_mode_ = NetworkMode::wifi;
        tcp_.connect_pump = connect_pump;
        const Setup res = tcp_.setup_session();
        if (res == Setup::cancelled) last_error_ = tcp_.last_error();
        return res;
    }

    if (!prompt) {
        last_error_ = "Network UI unavailable";
        return Setup::cancelled;
    }

    struct SetupGuard {
        CtrTcpTransport::SetupDoneFn& fn;
        ~SetupGuard() {
            if (fn) fn();
        }
    } guard{on_setup_done};

    for (;;) {
        NetworkConfig draft = config_;
        const PromptResult choice = prompt(draft, last_error_);
        if (choice.role == Setup::cancelled) {
            uds_.end_discovery();
            last_error_.clear();
            return Setup::cancelled;
        }
        config_ = draft;
        config_.mode = choice.mode;
        config_.join = (choice.role == Setup::join);

        if (choice.mode == NetworkMode::wifi) {
            uds_.end_discovery();
            active_mode_ = NetworkMode::wifi;
            tcp_.connect_pump = connect_pump;
            const Setup res = tcp_.open_direct(choice.role, config_);
            if (res != Setup::cancelled) {
                last_error_.clear();
                return res;
            }
            last_error_ = tcp_.last_error();
            continue;
        }

        tcp_.close_session();
        active_mode_ = NetworkMode::local;
        const Setup res = (choice.role == Setup::host)
                              ? uds_.open_host(choice.local_name)
                              : uds_.open_join(choice.local_target, choice.local_name);
        if (res != Setup::cancelled) {
            last_error_.clear();
            return res;
        }
        last_error_ = uds_.last_error();
    }
}

void CtrNetworkTransport::close_session() {
    tcp_.close_session();
    uds_.close_session();
}

void CtrNetworkTransport::poll_players() {
    current().poll_players();
}

void CtrNetworkTransport::service() {
    current().service();
}

void CtrNetworkTransport::limit_peers(rd::u32 count) {
    tcp_.limit_peers(count);
    uds_.limit_peers(count);
}

void CtrNetworkTransport::seal() {
    current().seal();
}

bool CtrNetworkTransport::active() const noexcept {
    return current().active();
}

bool CtrNetworkTransport::disconnected() const noexcept {
    return current().disconnected();
}

rd::u32 CtrNetworkTransport::peer_count() const noexcept {
    return current().peer_count();
}

bool CtrNetworkTransport::peer_active(rd::u32 slot) const noexcept {
    return current().peer_active(slot);
}

bool CtrNetworkTransport::send(rd::u32 slot, std::span<const rd::u8> payload) {
    return current().send(slot, payload);
}

std::size_t CtrNetworkTransport::receive(rd::u32& slot, std::span<rd::u8> dst) {
    return current().receive(slot, dst);
}

} // namespace rd::ctr
