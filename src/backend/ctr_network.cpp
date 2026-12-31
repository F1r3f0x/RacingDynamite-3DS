#include "backend/ctr_network.hpp"

#include "backend/ctr_log.hpp"
#include "backend/ctr_soc.hpp"

#include <3ds.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <vector>

namespace rd::ctr {
namespace {

constexpr ::u64 kConnectTimeoutMs = 3000ull;
constexpr std::size_t kIoThreadStackSize = 16u * 1024u;
constexpr ::s64 kIoWaitTimeoutNs = 8'000'000LL; // 8 ms idle RX poll ceiling

double ticks_to_ms(::u64 ticks) noexcept {
    return static_cast<double>(ticks) * 1000.0 / static_cast<double>(SYSCLOCK_ARM11);
}

void close_fd(int& fd) noexcept {
    if (fd >= 0) {
        ::close(fd);
        fd = -1;
    }
}

void set_nonblocking(int fd) noexcept {
    if (fd < 0) return;
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    } else {
        ::fcntl(fd, F_SETFL, O_NONBLOCK);
    }
}

void configure_peer_socket(int fd) noexcept {
    set_nonblocking(fd);
    int one = 1;
    // Best-effort TCP_NODELAY; ignore unsupported option errors on soc:U.
    (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
}

std::string describe_socket_error(const char* op, int err) {
    switch (err) {
        case ECONNREFUSED: return "Connection refused (is host waiting?)";
        case ETIMEDOUT:    return "Connection timed out";
        case ENETUNREACH:
        case EHOSTUNREACH: return "Network unreachable (check Wi-Fi)";
        case EADDRINUSE:   return "Port already in use";
        case EADDRNOTAVAIL:return "Address unavailable";
        default: {
            char buf[96]{};
            std::snprintf(buf, sizeof(buf), "%s failed (errno=%d)", op ? op : "Socket", err);
            return std::string(buf);
        }
    }
}

} // namespace

struct CtrTcpTransport::IoWorker {
    struct AcceptedPeer {
        int fd = -1;
        rd::u32 addr_be = 0u;
        rd::u16 port = 0u;
    };

    struct Slot {
        int fd = -1;
        bool dead = false;
        bool dead_logged = false;
        int dead_errno = 0;
        std::vector<rd::u8> tx_pending;
        std::vector<rd::u8> rx_ready;
    };

    LightLock lock{};
    LightEvent wake{};
    Thread thread = nullptr;
    bool quit = false;

    int listen_fd = -1;
    bool seal_requested = false;
    rd::u32 accept_limit = 7u;
    std::vector<AcceptedPeer> accepted_queue;

    std::array<Slot, 7> slots{};
    bool any_dead = false;

    // Perf counters protected by lock (reset on take_perf_stats()).
    rd::u32 tx_calls = 0u;
    rd::u32 tx_bytes = 0u;
    ::u64 tx_ticks = 0ull;
    ::u64 max_tx_ticks = 0ull;
    rd::u32 tx_eagain = 0u;
    rd::u32 rx_calls = 0u;
    rd::u32 rx_bytes = 0u;
    ::u64 rx_ticks = 0ull;
    ::u64 max_rx_ticks = 0ull;
    ::u64 core0_ticks = 0ull;

    IoWorker() {
        LightLock_Init(&lock);
        LightEvent_Init(&wake, RESET_ONESHOT);
    }

    static void thread_entry(void* arg) {
        static_cast<CtrTcpTransport*>(arg)->io_thread_loop();
    }
};

CtrTcpTransport::CtrTcpTransport() = default;

CtrTcpTransport::~CtrTcpTransport() {
    close_session();
}

bool CtrTcpTransport::configure(Setup role, std::string_view endpoint) {
    if (running_ || role == Setup::cancelled) return false;
    rd::u32 addr_be = 0u;
    rd::u16 port = 0u;
    if (!parse_ipv4_endpoint(endpoint, role == Setup::host, addr_be, port)) {
        return false;
    }
    configured_role_ = role;
    configured_addr_be_ = addr_be;
    configured_port_ = port;
    config_.join = (role == Setup::join);
    if (role == Setup::join) config_.host_ip = format_ipv4(addr_be);
    if (port != 0u) config_.port = port;
    return true;
}

void CtrTcpTransport::clear_configured() noexcept {
    configured_role_ = Setup::cancelled;
    configured_addr_be_ = 0u;
    configured_port_ = 0u;
}

std::string CtrTcpTransport::endpoint_summary() const {
    if (!running_) return {};
    if (active_role_ == Setup::host) {
        const std::string ip = local_ip_.empty() ? "0.0.0.0" : local_ip_;
        return "HOST " + ip + ":" + std::to_string(bound_port_) +
               " (" + std::to_string(peer_count()) + " peer" +
               (peer_count() == 1u ? ")" : "s)");
    }
    if (active_role_ == Setup::join) {
        return "JOIN " + config_.host_ip + ":" + std::to_string(config_.port);
    }
    return {};
}

void CtrTcpTransport::kick_io() noexcept {
    if (running_ && io_) {
        LightEvent_Signal(&io_->wake);
    }
}

NetPerfStats CtrTcpTransport::take_perf_stats() noexcept {
    NetPerfStats out{};
    if (!io_) return out;
    LightLock_Lock(&io_->lock);
    out.tx_calls = io_->tx_calls;
    out.tx_bytes = io_->tx_bytes;
    out.tx_ms = ticks_to_ms(io_->tx_ticks);
    out.max_tx_ms = ticks_to_ms(io_->max_tx_ticks);
    out.tx_eagain = io_->tx_eagain;
    out.rx_calls = io_->rx_calls;
    out.rx_bytes = io_->rx_bytes;
    out.rx_ms = ticks_to_ms(io_->rx_ticks);
    out.max_rx_ms = ticks_to_ms(io_->max_rx_ticks);
    out.core0_ms = ticks_to_ms(io_->core0_ticks);

    io_->tx_calls = 0u;
    io_->tx_bytes = 0u;
    io_->tx_ticks = 0ull;
    io_->max_tx_ticks = 0ull;
    io_->tx_eagain = 0u;
    io_->rx_calls = 0u;
    io_->rx_bytes = 0u;
    io_->rx_ticks = 0ull;
    io_->max_rx_ticks = 0ull;
    io_->core0_ticks = 0ull;
    LightLock_Unlock(&io_->lock);
    return out;
}

bool CtrTcpTransport::start_io_thread() {
    if (!io_) return false;
    ::s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    const ::s32 worker_prio = std::min<::s32>(prio + 1, 0x3E);
    // Run on Core 0 one priority below main so socket IPC never preempts Sim/PICA,
    // runs automatically during VBlank0 idle waits, and never steals Core 1 OGG CPU.
    io_->thread = threadCreate(IoWorker::thread_entry, this, kIoThreadStackSize,
                               worker_prio, 0, false);
    if (!io_->thread) {
        log_printf("NET", "ERROR: threadCreate failed for network I/O worker");
        return false;
    }
    return true;
}

void CtrTcpTransport::stop_io_thread() {
    if (!io_) return;
    if (io_->thread) {
        LightLock_Lock(&io_->lock);
        io_->quit = true;
        LightLock_Unlock(&io_->lock);
        LightEvent_Signal(&io_->wake);
        threadJoin(io_->thread, U64_MAX);
        threadFree(io_->thread);
        io_->thread = nullptr;
    }
    // Worker thread is now fully joined; safe to close all remaining sockets.
    close_fd(io_->listen_fd);
    for (auto& ap : io_->accepted_queue) {
        close_fd(ap.fd);
    }
    io_->accepted_queue.clear();
    for (auto& s : io_->slots) {
        close_fd(s.fd);
        s.tx_pending.clear();
        s.rx_ready.clear();
    }
    io_.reset();
}

void CtrTcpTransport::io_thread_loop() {
    std::array<std::vector<rd::u8>, 7> tx_local{};
    std::array<std::size_t, 7> tx_off{};
    std::array<rd::u8, 4096> rx_scratch{};
    std::array<std::vector<rd::u8>, 7> rx_tmp{};
    std::vector<IoWorker::AcceptedPeer> newly_accepted;
    std::vector<int> close_fds;
    newly_accepted.reserve(7);
    close_fds.reserve(8);

    for (;;) {
        int close_listen = -1;
        int listen_fd = -1;
        rd::u32 accept_cap = 0u;
        std::array<int, 7> fds{};
        fds.fill(-1);
        std::array<std::size_t, 7> rx_room{};
        std::array<bool, 7> tx_overflow{};

        // 1. Snapshot sockets & drain pending TX buffers under short lock.
        LightLock_Lock(&io_->lock);
        if (io_->quit) {
            LightLock_Unlock(&io_->lock);
            break;
        }
        if (io_->seal_requested) {
            close_listen = io_->listen_fd;
            io_->listen_fd = -1;
            io_->seal_requested = false;
        }
        listen_fd = io_->listen_fd;
        rd::u32 active_slots = 0u;
        for (std::size_t i = 0; i < io_->slots.size(); ++i) {
            auto& slot = io_->slots[i];
            fds[i] = slot.fd;
            if (slot.fd >= 0) {
                ++active_slots;
                rx_room[i] = (slot.rx_ready.size() < kNetQueueLimit)
                                 ? (kNetQueueLimit - slot.rx_ready.size())
                                 : 0u;
                if (!slot.tx_pending.empty()) {
                    if (tx_off[i] > 0u) {
                        tx_local[i].erase(tx_local[i].begin(),
                                          tx_local[i].begin() + static_cast<std::ptrdiff_t>(tx_off[i]));
                        tx_off[i] = 0u;
                    }
                    if (tx_local[i].size() + slot.tx_pending.size() > kNetQueueLimit) {
                        tx_overflow[i] = true;
                    } else {
                        tx_local[i].insert(tx_local[i].end(),
                                           slot.tx_pending.begin(), slot.tx_pending.end());
                    }
                    slot.tx_pending.clear();
                }
            } else {
                tx_local[i].clear();
                tx_off[i] = 0u;
            }
        }
        const rd::u32 used_total = active_slots + static_cast<rd::u32>(io_->accepted_queue.size());
        if (listen_fd >= 0 && io_->accept_limit > used_total && used_total < 7u) {
            accept_cap = std::min<rd::u32>(io_->accept_limit - used_total, 7u - used_total);
        }
        LightLock_Unlock(&io_->lock);

        // 2. Run all non-blocking soc:U syscalls outside the lock.
        close_fd(close_listen);

        newly_accepted.clear();
        while (listen_fd >= 0 && newly_accepted.size() < accept_cap) {
            sockaddr_in peer_addr{};
            socklen_t peer_len = sizeof(peer_addr);
            const int cfd = ::accept(listen_fd, reinterpret_cast<sockaddr*>(&peer_addr), &peer_len);
            if (cfd < 0) break;
            configure_peer_socket(cfd);
            newly_accepted.push_back({
                cfd,
                static_cast<rd::u32>(peer_addr.sin_addr.s_addr),
                ntohs(peer_addr.sin_port),
            });
        }

        std::array<bool, 7> failed{};
        std::array<int, 7> fail_errno{};
        rd::u32 d_tx_calls = 0u;
        rd::u32 d_tx_bytes = 0u;
        ::u64 d_tx_ticks = 0ull;
        ::u64 d_max_tx_ticks = 0ull;
        rd::u32 d_tx_eagain = 0u;
        rd::u32 d_rx_calls = 0u;
        rd::u32 d_rx_bytes = 0u;
        ::u64 d_rx_ticks = 0ull;
        ::u64 d_max_rx_ticks = 0ull;

        for (std::size_t i = 0; i < fds.size(); ++i) {
            rx_tmp[i].clear();
            const int fd = fds[i];
            if (fd < 0) continue;

            if (tx_overflow[i]) {
                failed[i] = true;
                fail_errno[i] = ENOBUFS;
                continue;
            }

            // Coalesced non-blocking TX.
            while (tx_off[i] < tx_local[i].size()) {
                const std::size_t rem = tx_local[i].size() - tx_off[i];
                const ::u64 t0 = svcGetSystemTick();
                const ssize_t n = ::send(fd, tx_local[i].data() + tx_off[i], rem, MSG_DONTWAIT);
                const ::u64 dt = svcGetSystemTick() - t0;
                ++d_tx_calls;
                d_tx_ticks += dt;
                if (dt > d_max_tx_ticks) d_max_tx_ticks = dt;

                if (n > 0) {
                    d_tx_bytes += static_cast<rd::u32>(n);
                    tx_off[i] += static_cast<std::size_t>(n);
                    if (tx_off[i] >= tx_local[i].size()) {
                        tx_local[i].clear();
                        tx_off[i] = 0u;
                    }
                    continue;
                }
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                    ++d_tx_eagain;
                    break;
                }
                failed[i] = true;
                fail_errno[i] = (n == 0) ? EPIPE : errno;
                break;
            }

            // Non-blocking RX drain; stop immediately when n < want to avoid a wasted EAGAIN IPC.
            while (!failed[i] && rx_room[i] > 0u) {
                const std::size_t want = std::min(rx_scratch.size(), rx_room[i]);
                const ::u64 t0 = svcGetSystemTick();
                const ssize_t n = ::recv(fd, rx_scratch.data(), want, MSG_DONTWAIT);
                const ::u64 dt = svcGetSystemTick() - t0;
                ++d_rx_calls;
                d_rx_ticks += dt;
                if (dt > d_max_rx_ticks) d_max_rx_ticks = dt;

                if (n > 0) {
                    const std::size_t got = static_cast<std::size_t>(n);
                    d_rx_bytes += static_cast<rd::u32>(got);
                    rx_tmp[i].insert(rx_tmp[i].end(), rx_scratch.begin(),
                                     rx_scratch.begin() + static_cast<std::ptrdiff_t>(got));
                    rx_room[i] -= got;
                    if (got < want) break;
                    continue;
                }
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                    break;
                }
                failed[i] = true;
                fail_errno[i] = (n == 0) ? 0 : errno;
                break;
            }
        }

        // 3. Publish received bytes, accepted peers, failures, and perf deltas under short lock.
        close_fds.clear();
        bool more_tx = false;
        bool quit_now = false;
        LightLock_Lock(&io_->lock);
        if (!newly_accepted.empty()) {
            io_->accepted_queue.insert(io_->accepted_queue.end(),
                                       newly_accepted.begin(), newly_accepted.end());
        }
        for (std::size_t i = 0; i < io_->slots.size(); ++i) {
            auto& slot = io_->slots[i];
            if (!rx_tmp[i].empty() && slot.fd == fds[i]) {
                slot.rx_ready.insert(slot.rx_ready.end(), rx_tmp[i].begin(), rx_tmp[i].end());
            }
            if (failed[i] && slot.fd == fds[i]) {
                close_fds.push_back(slot.fd);
                slot.fd = -1;
                slot.dead = true;
                slot.dead_errno = fail_errno[i];
                io_->any_dead = true;
                tx_local[i].clear();
                tx_off[i] = 0u;
            }
            if (slot.fd >= 0 && !slot.tx_pending.empty()) {
                more_tx = true;
            }
        }
        io_->tx_calls += d_tx_calls;
        io_->tx_bytes += d_tx_bytes;
        io_->tx_ticks += d_tx_ticks;
        if (d_max_tx_ticks > io_->max_tx_ticks) io_->max_tx_ticks = d_max_tx_ticks;
        io_->tx_eagain += d_tx_eagain;
        io_->rx_calls += d_rx_calls;
        io_->rx_bytes += d_rx_bytes;
        io_->rx_ticks += d_rx_ticks;
        if (d_max_rx_ticks > io_->max_rx_ticks) io_->max_rx_ticks = d_max_rx_ticks;
        quit_now = io_->quit;
        LightLock_Unlock(&io_->lock);

        for (int fd : close_fds) {
            if (fd >= 0) ::close(fd);
        }

        if (quit_now) break;
        if (!more_tx) {
            LightEvent_WaitTimeout(&io_->wake, kIoWaitTimeoutNs);
        }
    }
}

void CtrTcpTransport::close_session() {
    const bool was_running = running_ || (io_ != nullptr) || soc_held_;
    stop_io_thread();
    roster_ = {};
    limit_ = 7u;
    cursor_ = 0u;
    bound_port_ = 0u;
    active_role_ = Setup::cancelled;
    running_ = false;
    lost_ = false;
    local_ip_.clear();
    if (soc_held_) {
        soc_release();
        soc_held_ = false;
    }
    if (was_running) {
        log_printf("NET", "session closed");
    }
}

void CtrTcpTransport::limit_peers(rd::u32 count) {
    limit_ = count;
    if (io_) {
        LightLock_Lock(&io_->lock);
        io_->accept_limit = count;
        LightLock_Unlock(&io_->lock);
    }
}

void CtrTcpTransport::seal() {
    if (!io_) return;
    LightLock_Lock(&io_->lock);
    io_->seal_requested = true;
    LightLock_Unlock(&io_->lock);
    LightEvent_Signal(&io_->wake);
}

void CtrTcpTransport::refresh() {
    rd::u32 ids[7]{};
    int n = 0;
    if (io_) {
        LightLock_Lock(&io_->lock);
        for (rd::u32 i = 0; i < io_->slots.size(); ++i) {
            if (io_->slots[i].fd >= 0) ids[n++] = i + 1u;
        }
        LightLock_Unlock(&io_->lock);
    }
    rd_poll_roster(&roster_, ids, n);
}

CtrTcpTransport::Setup CtrTcpTransport::setup_session() {
    close_session();
    last_error_.clear();

    if (configured_role_ != Setup::cancelled) {
        return open_session(configured_role_, configured_addr_be_, configured_port_);
    }
    if (!prompt) {
        last_error_ = "Network UI unavailable";
        return Setup::cancelled;
    }

    struct SetupGuard {
        SetupDoneFn& fn;
        ~SetupGuard() {
            if (fn) fn();
        }
    } guard{on_setup_done};

    for (;;) {
        NetworkConfig draft = config_;
        const Setup choice = prompt(draft, last_error_);
        if (choice == Setup::cancelled) {
            last_error_.clear();
            return Setup::cancelled;
        }
        const Setup res = open_direct(choice, draft);
        if (res != Setup::cancelled) {
            last_error_.clear();
            return res;
        }
    }
}

CtrTcpTransport::Setup CtrTcpTransport::open_direct(Setup role, const NetworkConfig& cfg) {
    close_session();
    last_error_.clear();
    if (role == Setup::cancelled) return Setup::cancelled;
    config_ = cfg;
    rd::u32 addr_be = 0u; // INADDR_ANY when hosting
    if (role == Setup::join) {
        if (!parse_ipv4_address(cfg.host_ip, addr_be)) {
            last_error_ = "Invalid IPv4 address";
            return Setup::cancelled;
        }
        if (cfg.port == 0u) {
            last_error_ = "Port must be 1-65535";
            return Setup::cancelled;
        }
    }
    return open_session(role, addr_be, cfg.port);
}

CtrTcpTransport::Setup CtrTcpTransport::open_session(Setup role, rd::u32 addr_be, rd::u16 port) {
    if (!soc_held_) {
        if (!soc_acquire()) {
            last_error_ = "Failed to initialize 3DS sockets (soc:U)";
            log_printf("NET", "ERROR: soc_acquire() failed");
            return Setup::cancelled;
        }
        soc_held_ = true;
    }

    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    auto fail = [&](const char* op, int err) {
        last_error_ = describe_socket_error(op, err);
        log_printf("NET", "open_session(%s) failed: %s",
                   role == Setup::host ? "host" : "join", last_error_.c_str());
        close_fd(fd);
        close_session();
        return Setup::cancelled;
    };
    if (fd < 0) return fail("socket", errno);
    set_nonblocking(fd);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = addr_be;
    auto* sa = reinterpret_cast<sockaddr*>(&addr);

    if (role == Setup::host) {
        int one = 1;
        (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        socklen_t size = sizeof(addr);
        if (::bind(fd, sa, size) != 0) return fail("bind", errno);
        if (::listen(fd, 7) != 0) return fail("listen", errno);
        if (::getsockname(fd, sa, &size) == 0) {
            bound_port_ = ntohs(addr.sin_port);
        } else {
            bound_port_ = port;
        }
        io_ = std::make_unique<IoWorker>();
        io_->listen_fd = fd;
        io_->accept_limit = limit_;
        fd = -1;
        if (!start_io_thread()) {
            last_error_ = "Failed to start network worker thread";
            close_session();
            return Setup::cancelled;
        }
        local_ip_ = soc_local_ipv4_string(false);
        active_role_ = Setup::host;
        running_ = true;
        lost_ = false;
        log_printf("NET", "hosting TCP on %s:%u (bind=%s)",
                   local_ip_.empty() ? "unknown" : local_ip_.c_str(),
                   static_cast<unsigned>(bound_port_),
                   format_ipv4(addr_be).c_str());
        return Setup::host;
    }

    // Client join: non-blocking connect with short poll slices + getpeername verification
    // (avoids libctru poll.h POLLERR/POLLHUP bitmask quirks on real 3DS hardware).
    bool connected = false;
    if (::connect(fd, sa, sizeof(addr)) == 0) {
        connected = true;
    } else {
        const int conn_err = errno;
        if (conn_err != EINPROGRESS && conn_err != EWOULDBLOCK) {
            return fail("connect", conn_err);
        }
        const ::u64 start_tick = svcGetSystemTick();
        const ::u64 timeout_ticks =
            kConnectTimeoutMs * (static_cast<::u64>(SYSCLOCK_ARM11) / 1000ull);
        while (!connected) {
            pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLOUT;
            const int rc = ::poll(&pfd, 1, 50);
            if (rc > 0) {
                sockaddr_in peer{};
                socklen_t peer_len = sizeof(peer);
                if (::getpeername(fd, reinterpret_cast<sockaddr*>(&peer), &peer_len) == 0) {
                    connected = true;
                    break;
                }
                int so_err = 0;
                socklen_t so_len = sizeof(so_err);
                if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &so_len) == 0 && so_err != 0) {
                    return fail("connect", so_err);
                }
                return fail("connect", ECONNREFUSED);
            }
            if (rc < 0 && errno != EINTR) {
                return fail("poll", errno);
            }
            if (connect_pump && !connect_pump()) {
                last_error_ = "Cancelled";
                close_fd(fd);
                close_session();
                return Setup::cancelled;
            }
            if ((svcGetSystemTick() - start_tick) >= timeout_ticks) {
                return fail("connect", ETIMEDOUT);
            }
        }
    }

    configure_peer_socket(fd);
    io_ = std::make_unique<IoWorker>();
    io_->slots[0].fd = fd;
    fd = -1;
    refresh();
    if (!start_io_thread()) {
        last_error_ = "Failed to start network worker thread";
        close_session();
        return Setup::cancelled;
    }
    active_role_ = Setup::join;
    running_ = true;
    lost_ = false;
    log_printf("NET", "connected to host %s:%u",
               format_ipv4(addr_be).c_str(), static_cast<unsigned>(port));
    return Setup::join;
}

bool CtrTcpTransport::peer_active(rd::u32 slot) const noexcept {
    return slot < peer_count() && roster_.active[slot] != 0;
}

void CtrTcpTransport::service() {
    if (!running_ || lost_ || !io_) return;
    const ::u64 t0 = svcGetSystemTick();

    std::array<int, 7> dead_errnos{};
    std::array<bool, 7> newly_dead{};
    bool has_dead = false;
    bool has_tx = false;

    LightLock_Lock(&io_->lock);
    if (io_->any_dead) {
        has_dead = true;
        for (std::size_t i = 0; i < io_->slots.size(); ++i) {
            auto& slot = io_->slots[i];
            if (slot.dead && !slot.dead_logged) {
                slot.dead_logged = true;
                newly_dead[i] = true;
                dead_errnos[i] = slot.dead_errno;
            }
        }
    }
    for (const auto& slot : io_->slots) {
        if (slot.fd >= 0 && !slot.tx_pending.empty()) {
            has_tx = true;
            break;
        }
    }
    io_->core0_ticks += (svcGetSystemTick() - t0);
    LightLock_Unlock(&io_->lock);

    if (has_dead) {
        for (std::size_t i = 0; i < newly_dead.size(); ++i) {
            if (newly_dead[i]) {
                log_printf("NET", "peer %u disconnected (errno=%d)",
                           static_cast<unsigned>(i), dead_errnos[i]);
            }
        }
        lost_ = true;
        refresh();
    }
    if (has_tx) {
        LightEvent_Signal(&io_->wake);
    }
}

void CtrTcpTransport::poll_players() {
    service();
    if (!running_ || lost_ || !io_) return;

    std::vector<IoWorker::AcceptedPeer> accepted;
    LightLock_Lock(&io_->lock);
    if (!io_->accepted_queue.empty()) {
        accepted.swap(io_->accepted_queue);
    }
    LightLock_Unlock(&io_->lock);

    if (accepted.empty()) return;

    bool attached_any = false;
    for (auto& ap : accepted) {
        const rd::u32 slot = peer_count();
        if (slot >= 7u || slot >= limit_) {
            close_fd(ap.fd);
            continue;
        }
        LightLock_Lock(&io_->lock);
        io_->slots[slot].fd = ap.fd;
        io_->slots[slot].dead = false;
        io_->slots[slot].dead_logged = false;
        io_->slots[slot].dead_errno = 0;
        io_->slots[slot].tx_pending.clear();
        io_->slots[slot].rx_ready.clear();
        LightLock_Unlock(&io_->lock);
        ap.fd = -1;
        refresh();
        attached_any = true;
        log_printf("NET", "peer %u joined from %s:%u (total=%u)",
                   static_cast<unsigned>(slot),
                   format_ipv4(ap.addr_be).c_str(),
                   static_cast<unsigned>(ap.port),
                   static_cast<unsigned>(peer_count()));
    }
    if (attached_any) {
        LightEvent_Signal(&io_->wake);
    }
    if (peer_count() >= limit_) {
        seal();
    }
}

bool CtrTcpTransport::send(rd::u32 slot, std::span<const rd::u8> payload) {
    if (!peer_active(slot) || lost_ || !io_ || payload.empty() || payload.size() > kNetMaxPacket) {
        return false;
    }
    const ::u64 t0 = svcGetSystemTick();
    bool ok = false;
    LightLock_Lock(&io_->lock);
    if (io_->slots[slot].fd >= 0) {
        ok = encode_net_packet(io_->slots[slot].tx_pending, payload);
    }
    io_->core0_ticks += (svcGetSystemTick() - t0);
    LightLock_Unlock(&io_->lock);
    if (!ok) {
        lost_ = true;
        return false;
    }
    return true;
}

std::size_t CtrTcpTransport::receive(rd::u32& slot, std::span<rd::u8> dst) {
    if (!io_) return 0u;
    const bool any = (slot == ~rd::u32{0});
    if (!any && !peer_active(slot)) return 0u;
    const rd::u32 count = peer_count();
    if (any && count == 0u) return 0u;

    const ::u64 t0 = svcGetSystemTick();
    const rd::u32 checks = any ? count : 1u;
    NetDecodeStatus found_status = NetDecodeStatus::need_more;
    rd::u32 found_index = 0u;
    std::size_t found_bytes = 0u;

    LightLock_Lock(&io_->lock);
    for (rd::u32 i = 0; i < checks; ++i) {
        const rd::u32 index = any ? ((cursor_ + i) % count) : slot;
        auto& data = io_->slots[index].rx_ready;
        std::size_t bytes = 0u;
        const NetDecodeStatus st = decode_net_packet(data, dst, bytes);
        if (st == NetDecodeStatus::need_more) continue;
        found_status = st;
        found_index = index;
        found_bytes = bytes;
        break;
    }
    io_->core0_ticks += (svcGetSystemTick() - t0);
    LightLock_Unlock(&io_->lock);

    if (found_status == NetDecodeStatus::need_more) return 0u;
    if (found_status == NetDecodeStatus::corrupt) {
        log_printf("NET", "corrupt packet framing from peer %u",
                   static_cast<unsigned>(found_index));
        lost_ = true;
        return 0u;
    }
    slot = found_index;
    cursor_ = found_index + 1u;
    return (found_status == NetDecodeStatus::ok) ? found_bytes : 0u;
}

} // namespace rd::ctr
