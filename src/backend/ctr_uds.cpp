#include "backend/ctr_uds.hpp"

#include "backend/ctr_log.hpp"
#include "backend/ctr_uds_proto.hpp"

#include <3ds.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace rd::ctr {
namespace {

static_assert(sizeof(udsNetworkStruct) == 264, "UdsHostInfo::raw_network size mismatch");

constexpr std::size_t kUdsSharedMemSize = 0x8000u; // 32 KiB (0x1000-aligned)
constexpr ::u32 kUdsRecvBufSize = 0x6000u;         // 24 KiB RX buffer
constexpr std::size_t kUdsScanBufSize = 0x4000u;   // 16 KiB beacon scan scratch
constexpr std::size_t kUdsWorkerStack = 16u * 1024u;
constexpr ::s64 kUdsWorkerWaitNs = 8'000'000LL; // 8 ms idle poll ceiling

double ticks_to_ms(::u64 ticks) noexcept {
    return static_cast<double>(ticks) * 1000.0 / static_cast<double>(SYSCLOCK_ARM11);
}

rd::u64 monotonic_ms() noexcept {
    return static_cast<rd::u64>(svcGetSystemTick()) * 1000ull /
           static_cast<rd::u64>(SYSCLOCK_ARM11);
}

std::string sanitize_uds_name(std::string_view src, std::size_t max_len) {
    std::string out;
    out.reserve(std::min(src.size(), max_len));
    for (char ch : src) {
        if (out.size() >= max_len) break;
        const unsigned char uc = static_cast<unsigned char>(ch);
        if (uc >= 0x20u && uc <= 0x7Eu) {
            out.push_back(static_cast<char>(uc));
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

std::string format_uds_error(const char* op, Result rc) {
    char buf[128]{};
    std::snprintf(buf, sizeof(buf), "%s failed (0x%08lX)", op ? op : "UDS",
                  static_cast<unsigned long>(rc));
    return std::string(buf);
}

} // namespace

struct CtrUdsTransport::Worker {
    struct JoinedPeer {
        rd::u16 node_id = 0u;
        std::string name;
    };

    struct Slot {
        rd::u16 node_id = 0u;
        bool dead = false;
        bool dead_logged = false;
        int dead_rc = 0;
        UdsPeerLink link;
    };

    LightLock lock{};
    LightEvent wake{};
    Thread thread = nullptr;
    bool quit = false;
    bool is_host = false;
    bool seal_requested = false;
    bool sealed = false;
    rd::u32 accept_limit = 7u;
    std::string host_name;
    rd::u8 last_beacon_players = 1u;

    udsBindContext bind_ctx{};
    std::vector<JoinedPeer> joined_queue;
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

    Worker() {
        LightLock_Init(&lock);
        LightEvent_Init(&wake, RESET_ONESHOT);
    }

    static void thread_entry(void* arg) {
        static_cast<CtrUdsTransport*>(arg)->worker_loop();
    }
};

CtrUdsTransport::CtrUdsTransport() = default;

CtrUdsTransport::~CtrUdsTransport() {
    close_session();
    end_discovery();
}

bool CtrUdsTransport::ensure_uds_init(const char* username) {
    if (uds_initialized_) return true;
    // Suspend 3dslink TCP log before switching the 3DS Wi-Fi radio to nwm::UDS
    // exclusive local-wireless mode (SDMC debug.log remains active).
    log_suspend_net();
    const Result rc = udsInit(kUdsSharedMemSize, username);
    if (R_FAILED(rc)) {
        char buf[128]{};
        std::snprintf(buf, sizeof(buf),
                      "Local Wireless unavailable (check switch, 0x%08lX)",
                      static_cast<unsigned long>(rc));
        last_error_ = buf;
        log_printf("UDS", "ERROR: udsInit failed (0x%08lX)", static_cast<unsigned long>(rc));
        return false;
    }
    uds_initialized_ = true;
    return true;
}

void CtrUdsTransport::release_uds_init() {
    if (uds_initialized_) {
        udsExit();
        uds_initialized_ = false;
    }
}

void CtrUdsTransport::end_discovery() {
    if (running_ || network_active_) return;
    release_uds_init();
}

bool CtrUdsTransport::scan_hosts(std::vector<UdsHostInfo>& out, std::string& out_error) {
    out.clear();
    out_error.clear();
    if (running_) {
        out_error = "Close active session before scanning";
        return false;
    }
    if (!ensure_uds_init(nullptr)) {
        out_error = last_error_;
        return false;
    }

    std::vector<rd::u8> scan_buf(kUdsScanBufSize, 0u);
    udsNetworkScanInfo* networks = nullptr;
    std::size_t total = 0u;
    const Result rc = udsScanBeacons(scan_buf.data(), scan_buf.size(), &networks, &total,
                                     kUdsWlanCommId, kUdsAppId8, nullptr, false);
    if (R_FAILED(rc)) {
        if (networks) std::free(networks);
        out_error = format_uds_error("Scan", rc);
        log_printf("UDS", "udsScanBeacons failed (0x%08lX)", static_cast<unsigned long>(rc));
        return false;
    }

    for (std::size_t i = 0; i < total; ++i) {
        const auto& entry = networks[i];
        if ((entry.network.attributes & UDSNETATTR_DisableConnectClients) != 0u) {
            continue;
        }
        if (entry.network.max_nodes > 0u && entry.network.total_nodes >= entry.network.max_nodes) {
            continue;
        }

        std::array<rd::u8, kUdsBeaconAppDataSize> app_raw{};
        std::size_t actual = 0u;
        UdsBeaconAppData app{};
        bool valid_app = false;
        if (R_SUCCEEDED(udsGetNetworkStructApplicationData(&entry.network, app_raw.data(),
                                                           app_raw.size(), &actual)) &&
            decode_uds_beacon_appdata({app_raw.data(), actual}, app)) {
            valid_app = true;
        }
        if (!valid_app) continue;

        UdsHostInfo info{};
        info.host_name = app.host_name;
        if (info.host_name.empty()) {
            char uname[32]{};
            if (R_SUCCEEDED(udsGetNodeInfoUsername(&entry.nodes[0], uname)) && uname[0] != '\0') {
                info.host_name = sanitize_uds_name(uname, 15u);
            }
        }
        if (info.host_name.empty()) info.host_name = "3DS HOST";
        info.cur_players = entry.network.total_nodes > 0u ? entry.network.total_nodes : app.cur_players;
        info.max_players = entry.network.max_nodes > 0u ? entry.network.max_nodes : app.max_players;
        info.channel = entry.datareply_entry.channel ? entry.datareply_entry.channel
                                                     : entry.network.channel;
        std::memcpy(info.host_mac.data(), entry.network.host_macaddress, 6u);
        std::memcpy(info.raw_network.data(), &entry.network, sizeof(udsNetworkStruct));
        out.push_back(std::move(info));
    }

    if (networks) {
        std::free(networks);
    }
    return true;
}

bool CtrUdsTransport::start_worker() {
    if (!io_) return false;
    ::s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    const ::s32 worker_prio = std::min<::s32>(prio + 1, 0x3E);
    io_->thread = threadCreate(Worker::thread_entry, this, kUdsWorkerStack, worker_prio, 0, false);
    if (!io_->thread) {
        log_printf("UDS", "ERROR: threadCreate failed for UDS worker");
        return false;
    }
    return true;
}

void CtrUdsTransport::stop_worker() {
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
    if (network_active_) {
        if (io_->is_host) {
            udsDestroyNetwork();
        } else {
            udsDisconnectNetwork();
        }
        network_active_ = false;
    }
    if (bind_active_) {
        udsUnbind(&io_->bind_ctx);
        bind_active_ = false;
    }
    io_.reset();
}

void CtrUdsTransport::close_session() {
    const bool was_active = running_ || network_active_ || bind_active_ || (io_ != nullptr);
    stop_worker();
    roster_ = {};
    limit_ = 7u;
    cursor_ = 0u;
    channel_ = 0u;
    active_role_ = Setup::cancelled;
    running_ = false;
    lost_ = false;
    room_name_.clear();
    joined_host_name_.clear();
    release_uds_init();
    if (was_active) {
        log_printf("UDS", "session closed");
    }
}

CtrUdsTransport::Setup CtrUdsTransport::open_host(std::string_view host_name) {
    close_session();
    last_error_.clear();

    const std::string clean_name = sanitize_uds_name(host_name, 15u);
    const std::string uds_uname = sanitize_uds_name(clean_name, 10u);
    if (!ensure_uds_init(uds_uname.empty() ? nullptr : uds_uname.c_str())) {
        return Setup::cancelled;
    }

    io_ = std::make_unique<Worker>();
    io_->is_host = true;
    io_->accept_limit = limit_;
    io_->host_name = clean_name.empty() ? "3DS HOST" : clean_name;

    udsNetworkStruct net_struct{};
    udsGenerateDefaultNetworkStruct(&net_struct, kUdsWlanCommId, kUdsAppId8, 8u);
    const Result rc = udsCreateNetwork(&net_struct, kUdsPassphrase.data(), kUdsPassphrase.size(),
                                       &io_->bind_ctx, kUdsDataChannel, kUdsRecvBufSize);
    if (R_FAILED(rc)) {
        last_error_ = format_uds_error("Create room", rc);
        log_printf("UDS", "ERROR: udsCreateNetwork failed (0x%08lX)",
                   static_cast<unsigned long>(rc));
        close_session();
        return Setup::cancelled;
    }
    network_active_ = true;
    bind_active_ = true;

    const auto app = encode_uds_beacon_appdata(io_->host_name, 1u, 8u);
    (void)udsSetApplicationData(app.data(), app.size());
    (void)udsGetChannel(&channel_);

    if (!start_worker()) {
        last_error_ = "Failed to start Local Wireless worker";
        close_session();
        return Setup::cancelled;
    }

    room_name_ = io_->host_name;
    active_role_ = Setup::host;
    running_ = true;
    lost_ = false;
    log_printf("UDS", "hosting Local Wireless room '%s' on ch=%u",
               room_name_.c_str(), static_cast<unsigned>(channel_));
    return Setup::host;
}

CtrUdsTransport::Setup CtrUdsTransport::open_join(const UdsHostInfo& target,
                                                  std::string_view player_name) {
    // Keep UDS initialized if already open from scanning to avoid a radio bounce.
    if (running_ || network_active_ || bind_active_) {
        close_session();
    }
    last_error_.clear();

    const std::string uds_uname = sanitize_uds_name(player_name, 10u);
    if (!ensure_uds_init(uds_uname.empty() ? nullptr : uds_uname.c_str())) {
        return Setup::cancelled;
    }

    io_ = std::make_unique<Worker>();
    io_->is_host = false;

    udsNetworkStruct net_struct{};
    std::memcpy(&net_struct, target.raw_network.data(), sizeof(udsNetworkStruct));
    const Result rc = udsConnectNetwork(&net_struct, kUdsPassphrase.data(), kUdsPassphrase.size(),
                                        &io_->bind_ctx, UDS_HOST_NETWORKNODEID, UDSCONTYPE_Client,
                                        kUdsDataChannel, kUdsRecvBufSize);
    if (R_FAILED(rc)) {
        last_error_ = format_uds_error("Join room", rc);
        log_printf("UDS", "ERROR: udsConnectNetwork failed (0x%08lX)",
                   static_cast<unsigned long>(rc));
        close_session();
        return Setup::cancelled;
    }
    network_active_ = true;
    bind_active_ = true;

    io_->slots[0].node_id = UDS_HOST_NETWORKNODEID;
    refresh();
    (void)udsGetChannel(&channel_);
    if (channel_ == 0u) channel_ = target.channel;

    if (!start_worker()) {
        last_error_ = "Failed to start Local Wireless worker";
        close_session();
        return Setup::cancelled;
    }

    joined_host_name_ = target.host_name;
    active_role_ = Setup::join;
    running_ = true;
    lost_ = false;
    log_printf("UDS", "joined Local Wireless room '%s' on ch=%u",
               joined_host_name_.c_str(), static_cast<unsigned>(channel_));
    return Setup::join;
}

void CtrUdsTransport::kick_io() noexcept {
    if (running_ && io_) {
        LightEvent_Signal(&io_->wake);
    }
}

NetPerfStats CtrUdsTransport::take_perf_stats() noexcept {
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

std::string CtrUdsTransport::endpoint_summary() const {
    if (!running_) return {};
    const std::string ch = channel_ ? (" Ch " + std::to_string(channel_)) : "";
    if (active_role_ == Setup::host) {
        return "LOCAL HOST" + ch + " (" + std::to_string(peer_count()) + " peer" +
               (peer_count() == 1u ? ")" : "s)");
    }
    if (active_role_ == Setup::join) {
        const std::string name = joined_host_name_.empty() ? "3DS" : joined_host_name_;
        return "LOCAL JOIN " + name + ch;
    }
    return {};
}

void CtrUdsTransport::limit_peers(rd::u32 count) {
    limit_ = count;
    if (io_) {
        LightLock_Lock(&io_->lock);
        io_->accept_limit = count;
        LightLock_Unlock(&io_->lock);
    }
}

void CtrUdsTransport::seal() {
    if (!io_) return;
    LightLock_Lock(&io_->lock);
    io_->seal_requested = true;
    LightLock_Unlock(&io_->lock);
    LightEvent_Signal(&io_->wake);
}

void CtrUdsTransport::refresh() {
    rd::u32 ids[7]{};
    int n = 0;
    if (io_) {
        LightLock_Lock(&io_->lock);
        for (rd::u32 i = 0; i < io_->slots.size(); ++i) {
            if (io_->slots[i].node_id != 0u && !io_->slots[i].dead) {
                ids[n++] = i + 1u;
            }
        }
        LightLock_Unlock(&io_->lock);
    }
    rd_poll_roster(&roster_, ids, n);
}

bool CtrUdsTransport::peer_active(rd::u32 slot) const noexcept {
    return slot < peer_count() && roster_.active[slot] != 0;
}

void CtrUdsTransport::service() {
    if (!running_ || lost_ || !io_) return;
    const ::u64 t0 = svcGetSystemTick();

    std::array<int, 7> dead_rcs{};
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
                dead_rcs[i] = slot.dead_rc;
            }
        }
    }
    for (const auto& slot : io_->slots) {
        if (slot.node_id != 0u && !slot.dead && slot.link.has_pending_tx()) {
            has_tx = true;
            break;
        }
    }
    io_->core0_ticks += (svcGetSystemTick() - t0);
    LightLock_Unlock(&io_->lock);

    if (has_dead) {
        for (std::size_t i = 0; i < newly_dead.size(); ++i) {
            if (newly_dead[i]) {
                log_printf("UDS", "peer %u disconnected (rc=0x%08X)",
                           static_cast<unsigned>(i), static_cast<unsigned>(dead_rcs[i]));
            }
        }
        lost_ = true;
        refresh();
    }
    if (has_tx) {
        LightEvent_Signal(&io_->wake);
    }
}

void CtrUdsTransport::poll_players() {
    service();
    if (!running_ || lost_ || !io_) return;

    std::vector<Worker::JoinedPeer> joined;
    LightLock_Lock(&io_->lock);
    if (!io_->joined_queue.empty()) {
        joined.swap(io_->joined_queue);
    }
    LightLock_Unlock(&io_->lock);

    if (joined.empty()) return;

    bool attached_any = false;
    for (const auto& jp : joined) {
        const rd::u32 slot = peer_count();
        if (slot >= 7u || slot >= limit_) {
            continue;
        }
        LightLock_Lock(&io_->lock);
        io_->slots[slot].node_id = jp.node_id;
        io_->slots[slot].dead = false;
        io_->slots[slot].dead_logged = false;
        io_->slots[slot].dead_rc = 0;
        io_->slots[slot].link.reset();
        LightLock_Unlock(&io_->lock);
        refresh();
        attached_any = true;
        log_printf("UDS", "peer %u joined (node=%u name='%s' total=%u)",
                   static_cast<unsigned>(slot), static_cast<unsigned>(jp.node_id),
                   jp.name.c_str(), static_cast<unsigned>(peer_count()));
    }
    if (attached_any) {
        LightEvent_Signal(&io_->wake);
    }
    if (peer_count() >= limit_) {
        seal();
    }
}

bool CtrUdsTransport::send(rd::u32 slot, std::span<const rd::u8> payload) {
    if (!peer_active(slot) || lost_ || !io_ || payload.empty() || payload.size() > kNetMaxPacket) {
        return false;
    }
    const ::u64 t0 = svcGetSystemTick();
    bool ok = false;
    LightLock_Lock(&io_->lock);
    if (io_->slots[slot].node_id != 0u && !io_->slots[slot].dead) {
        ok = io_->slots[slot].link.enqueue(payload);
    }
    io_->core0_ticks += (svcGetSystemTick() - t0);
    LightLock_Unlock(&io_->lock);
    if (!ok) {
        lost_ = true;
        return false;
    }
    return true;
}

std::size_t CtrUdsTransport::receive(rd::u32& slot, std::span<rd::u8> dst) {
    if (!io_) return 0u;
    const bool any = (slot == ~rd::u32{0});
    if (!any && !peer_active(slot)) return 0u;
    const rd::u32 count = peer_count();
    if (any && count == 0u) return 0u;

    const ::u64 t0 = svcGetSystemTick();
    const rd::u32 checks = any ? count : 1u;
    std::size_t got = 0u;
    rd::u32 found_index = 0u;

    LightLock_Lock(&io_->lock);
    for (rd::u32 i = 0; i < checks; ++i) {
        const rd::u32 index = any ? ((cursor_ + i) % count) : slot;
        const std::size_t n = io_->slots[index].link.pop_received(dst);
        if (n > 0u) {
            got = n;
            found_index = index;
            break;
        }
    }
    io_->core0_ticks += (svcGetSystemTick() - t0);
    LightLock_Unlock(&io_->lock);

    if (got == 0u) return 0u;
    slot = found_index;
    cursor_ = found_index + 1u;
    return got;
}

void CtrUdsTransport::worker_loop() {
    struct OutFrame {
        std::size_t slot_idx = 0u;
        rd::u16 dst_node = 0u;
        std::vector<rd::u8> bytes;
    };

    std::array<rd::u8, kUdsMaxFrameSize> rx_buf{};
    std::vector<OutFrame> tx_batch;
    tx_batch.reserve(16);
    rd::u64 last_status_ms = 0u;

    for (;;) {
        const rd::u64 now_ms = monotonic_ms();

        // 1. Check control commands and build outgoing coalesced/reliable frames under short lock.
        bool is_host = false;
        bool do_seal = false;
        rd::u32 accept_limit = 7u;
        std::string host_name;
        rd::u8 last_beacon_players = 1u;
        std::array<rd::u16, 7> known_nodes{};
        rd::u16 queued_node_mask = 0u;
        rd::u32 used_slots = 0u;

        tx_batch.clear();
        LightLock_Lock(&io_->lock);
        if (io_->quit) {
            LightLock_Unlock(&io_->lock);
            break;
        }
        is_host = io_->is_host;
        if (io_->seal_requested && !io_->sealed) {
            do_seal = true;
            io_->seal_requested = false;
            io_->sealed = true;
        }
        accept_limit = io_->accept_limit;
        host_name = io_->host_name;
        last_beacon_players = io_->last_beacon_players;
        for (const auto& jp : io_->joined_queue) {
            if (jp.node_id >= 2u && jp.node_id <= 8u) {
                queued_node_mask |= static_cast<rd::u16>(1u << (jp.node_id - 1u));
            }
        }
        for (std::size_t i = 0; i < io_->slots.size(); ++i) {
            auto& slot = io_->slots[i];
            if (slot.node_id != 0u && !slot.dead) {
                known_nodes[i] = slot.node_id;
                ++used_slots;
                slot.link.build_outgoing_frames(now_ms, [&](std::span<const rd::u8> frame) {
                    tx_batch.push_back({i, slot.node_id, {frame.begin(), frame.end()}});
                });
            }
        }
        used_slots += static_cast<rd::u32>(io_->joined_queue.size());
        LightLock_Unlock(&io_->lock);

        // 2. Execute UDS service calls completely outside the lock.
        if (do_seal && is_host) {
            (void)udsSetNewConnectionsBlocked(true, true, false);
        }

        // Check connection status on event or every 100 ms.
        std::vector<Worker::JoinedPeer> newly_joined;
        std::array<bool, 7> failed{};
        std::array<int, 7> fail_rc{};
        bool host_lost = false;
        rd::u8 updated_beacon_players = last_beacon_players;

        const bool status_changed = udsWaitConnectionStatusEvent(false, false);
        if (status_changed || (now_ms - last_status_ms) >= 100u) {
            last_status_ms = now_ms;
            udsConnectionStatus cs{};
            if (R_SUCCEEDED(udsGetConnectionStatus(&cs))) {
                if (is_host) {
                    if (cs.cur_NetworkNodeID == 0u || (cs.node_bitmask & 0x0001u) == 0u) {
                        host_lost = true;
                    } else {
                        for (std::size_t i = 0; i < known_nodes.size(); ++i) {
                            const rd::u16 nid = known_nodes[i];
                            if (nid >= 2u && nid <= 8u &&
                                (cs.node_bitmask & (1u << (nid - 1u))) == 0u) {
                                failed[i] = true;
                                fail_rc[i] = 0;
                            }
                        }
                        for (rd::u16 nid = 2u; nid <= 8u; ++nid) {
                            if ((cs.node_bitmask & (1u << (nid - 1u))) == 0u) continue;
                            if ((queued_node_mask & (1u << (nid - 1u))) != 0u) continue;
                            bool already = false;
                            for (rd::u16 kn : known_nodes) {
                                if (kn == nid) {
                                    already = true;
                                    break;
                                }
                            }
                            if (already) continue;
                            if (used_slots + newly_joined.size() >= accept_limit ||
                                used_slots + newly_joined.size() >= 7u) {
                                continue;
                            }
                            std::string name;
                            udsNodeInfo ni{};
                            char uname[32]{};
                            if (R_SUCCEEDED(udsGetNodeInformation(nid, &ni)) &&
                                R_SUCCEEDED(udsGetNodeInfoUsername(&ni, uname))) {
                                name = sanitize_uds_name(uname, 15u);
                            }
                            newly_joined.push_back({nid, std::move(name)});
                        }
                        const rd::u8 cur_p = cs.total_nodes > 0u ? cs.total_nodes : 1u;
                        if (cur_p != last_beacon_players) {
                            const auto app = encode_uds_beacon_appdata(host_name, cur_p, 8u);
                            (void)udsSetApplicationData(app.data(), app.size());
                            updated_beacon_players = cur_p;
                        }
                    }
                } else {
                    if (cs.cur_NetworkNodeID == 0u || (cs.node_bitmask & 0x0001u) == 0u ||
                        cs.total_nodes < 2u) {
                        failed[0] = true;
                        fail_rc[0] = 0;
                    }
                }
            }
        }

        // Send coalesced/reliable frames.
        rd::u32 d_tx_calls = 0u;
        rd::u32 d_tx_bytes = 0u;
        ::u64 d_tx_ticks = 0ull;
        ::u64 d_max_tx_ticks = 0ull;
        rd::u32 d_tx_eagain = 0u;

        for (const auto& f : tx_batch) {
            if (failed[f.slot_idx]) continue;
            const ::u64 t0 = svcGetSystemTick();
            const Result rc = udsSendTo(f.dst_node, kUdsDataChannel, UDS_SENDFLAG_Default,
                                        f.bytes.data(), f.bytes.size());
            const ::u64 dt = svcGetSystemTick() - t0;
            ++d_tx_calls;
            d_tx_ticks += dt;
            if (dt > d_max_tx_ticks) d_max_tx_ticks = dt;

            if (R_SUCCEEDED(rc)) {
                d_tx_bytes += static_cast<rd::u32>(f.bytes.size());
            } else if (!UDS_CHECK_SENDTO_FATALERROR(rc)) {
                // Non-fatal 0xC86113F0 (TX busy / dropped frame); reliable packets retry in 50 ms.
                ++d_tx_eagain;
            } else {
                failed[f.slot_idx] = true;
                fail_rc[f.slot_idx] = static_cast<int>(rc);
            }
        }

        // Drain incoming UDS data frames.
        struct InFrame {
            rd::u16 src_node = 0u;
            std::vector<rd::u8> bytes;
        };
        std::vector<InFrame> rx_batch;
        rd::u32 d_rx_calls = 0u;
        rd::u32 d_rx_bytes = 0u;
        ::u64 d_rx_ticks = 0ull;
        ::u64 d_max_rx_ticks = 0ull;

        for (int iter = 0; iter < 32; ++iter) {
            std::size_t actual_size = 0u;
            ::u16 src_node = 0u;
            const ::u64 t0 = svcGetSystemTick();
            const Result rc = udsPullPacket(&io_->bind_ctx, rx_buf.data(), rx_buf.size(),
                                            &actual_size, &src_node);
            const ::u64 dt = svcGetSystemTick() - t0;
            ++d_rx_calls;
            d_rx_ticks += dt;
            if (dt > d_max_rx_ticks) d_max_rx_ticks = dt;

            if (R_FAILED(rc) || actual_size == 0u) break;
            d_rx_bytes += static_cast<rd::u32>(actual_size);
            rx_batch.push_back({src_node, {rx_buf.begin(),
                                           rx_buf.begin() + static_cast<std::ptrdiff_t>(actual_size)}});
        }

        // 3. Publish RX frames, topology updates, and perf deltas under short lock.
        bool more_tx = false;
        bool quit_now = false;
        LightLock_Lock(&io_->lock);
        io_->last_beacon_players = updated_beacon_players;
        if (!newly_joined.empty()) {
            io_->joined_queue.insert(io_->joined_queue.end(),
                                     newly_joined.begin(), newly_joined.end());
        }
        for (const auto& rf : rx_batch) {
            for (auto& slot : io_->slots) {
                if (slot.node_id == rf.src_node && !slot.dead) {
                    (void)slot.link.on_frame_received(rf.bytes);
                    break;
                }
            }
        }
        if (host_lost) {
            io_->any_dead = true;
            for (auto& slot : io_->slots) {
                if (slot.node_id != 0u && !slot.dead) {
                    slot.dead = true;
                    slot.dead_rc = 0;
                }
            }
        }
        for (std::size_t i = 0; i < io_->slots.size(); ++i) {
            auto& slot = io_->slots[i];
            if (failed[i] && slot.node_id == known_nodes[i] && !slot.dead) {
                slot.dead = true;
                slot.dead_rc = fail_rc[i];
                io_->any_dead = true;
            }
            if (slot.node_id != 0u && !slot.dead && slot.link.has_pending_tx()) {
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

        if (quit_now) break;
        if (!more_tx) {
            LightEvent_WaitTimeout(&io_->wake, kUdsWorkerWaitNs);
        }
    }
}

} // namespace rd::ctr
