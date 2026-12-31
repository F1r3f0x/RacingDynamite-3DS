#ifndef RD_CTR_UDS_PROTO_HPP
#define RD_CTR_UDS_PROTO_HPP

#include "backend/ctr_network_proto.hpp"

#include <rd/core/types.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <deque>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace rd::ctr {

// Nintendo 3DS Ad-Hoc Local Wireless (nwm::UDS) protocol constants & framing.
// Zero <3ds.h> dependencies so the entire framing, coalescing, MTU-splitting,
// and selective-reliability state machine is host-tested under ASan/UBSan.
inline constexpr rd::u32 kUdsWlanCommId = 0x52443344u; // "RD3D"
inline constexpr rd::u8 kUdsAppId8 = 0x01u;
inline constexpr rd::u8 kUdsDataChannel = 1u;
inline constexpr std::string_view kUdsPassphrase = "RacingDynamite3DS";
inline constexpr std::size_t kUdsMaxFrameSize = 1478u; // UDS_DATAFRAME_MAXSIZE (0x5C6)

inline constexpr std::array<rd::u8, 3> kUdsFrameMagic{'R', 'U', 1u};
inline constexpr std::size_t kUdsFrameHeaderSize = 10u;
inline constexpr rd::u8 kUdsFlagReliable = 0x01u;
inline constexpr rd::u8 kUdsFlagAckOnly = 0x02u;

inline constexpr rd::u64 kUdsRetransmitMs = 50u;
inline constexpr std::size_t kUdsMaxReliableQueue = 64u;
inline constexpr std::size_t kUdsMaxUnreliableQueue = 16u;
inline constexpr std::size_t kUdsMaxRxQueue = 128u;
inline constexpr std::size_t kUdsMaxOooEntries = 16u;

inline constexpr std::array<rd::u8, 4> kUdsBeaconMagic{'R', 'D', '3', 'D'};
inline constexpr rd::u8 kUdsBeaconProtoVer = 1u;
inline constexpr std::size_t kUdsBeaconAppDataSize = 24u;

struct UdsBeaconAppData {
    rd::u8 cur_players = 1u;
    rd::u8 max_players = 8u;
    std::string host_name;
};

inline std::array<rd::u8, kUdsBeaconAppDataSize> encode_uds_beacon_appdata(
    std::string_view host_name, rd::u8 cur_players, rd::u8 max_players) noexcept {
    std::array<rd::u8, kUdsBeaconAppDataSize> out{};
    out[0] = kUdsBeaconMagic[0];
    out[1] = kUdsBeaconMagic[1];
    out[2] = kUdsBeaconMagic[2];
    out[3] = kUdsBeaconMagic[3];
    out[4] = kUdsBeaconProtoVer;
    out[5] = cur_players;
    out[6] = max_players;
    out[7] = 0u;
    std::size_t dst = 8u;
    for (char ch : host_name) {
        if (dst >= kUdsBeaconAppDataSize - 1u) break;
        const unsigned char uc = static_cast<unsigned char>(ch);
        if (uc >= 0x20u && uc <= 0x7Eu) {
            out[dst++] = uc;
        }
    }
    return out;
}

inline bool decode_uds_beacon_appdata(std::span<const rd::u8> bytes, UdsBeaconAppData& out) {
    if (bytes.size() < kUdsBeaconAppDataSize) return false;
    if (bytes[0] != kUdsBeaconMagic[0] || bytes[1] != kUdsBeaconMagic[1] ||
        bytes[2] != kUdsBeaconMagic[2] || bytes[3] != kUdsBeaconMagic[3]) {
        return false;
    }
    if (bytes[4] != kUdsBeaconProtoVer) return false;
    if (bytes[6] == 0u || bytes[6] > 8u) return false;
    out.cur_players = bytes[5];
    out.max_players = bytes[6];
    out.host_name.clear();
    for (std::size_t i = 8u; i < kUdsBeaconAppDataSize && bytes[i] != 0u; ++i) {
        const rd::u8 ch = bytes[i];
        if (ch >= 0x20u && ch <= 0x7Eu) {
            out.host_name.push_back(static_cast<char>(ch));
        }
    }
    return true;
}

// Classify whether an Ignition core payload requires guaranteed delivery over UDS.
// Lobby roster, race start, load/start barriers, and race packets carrying nonzero
// command (+0x06) or event (+0x08) fields are sent reliably; ordinary 198-byte
// MenuRaceStatePacket (type == 5) state updates are coalesced unreliably so RF
// drops never cause head-of-line blocking stalls.
inline bool uds_payload_needs_reliability(std::span<const rd::u8> payload) noexcept {
    if (payload.size() != 198u) return true;
    const rd::u32 type = static_cast<rd::u32>(payload[0]) |
                         (static_cast<rd::u32>(payload[1]) << 8) |
                         (static_cast<rd::u32>(payload[2]) << 16) |
                         (static_cast<rd::u32>(payload[3]) << 24);
    if (type != 5u) return true;
    const rd::u16 command = static_cast<rd::u16>(payload[6]) |
                            (static_cast<rd::u16>(payload[7]) << 8);
    const rd::u16 event = static_cast<rd::u16>(payload[8]) |
                          (static_cast<rd::u16>(payload[9]) << 8);
    return command != 0u || event != 0u;
}

inline bool uds_seq_before(rd::u16 a, rd::u16 b) noexcept {
    return static_cast<rd::i16>(a - b) < 0;
}

inline bool uds_seq_at_or_before(rd::u16 a, rd::u16 b) noexcept {
    return static_cast<rd::i16>(a - b) <= 0;
}

inline rd::u16 uds_next_seq(rd::u16 seq) noexcept {
    ++seq;
    return seq == 0u ? 1u : seq;
}

// Per-peer UDS link handling selective reliability (ACK + 50 ms retransmit +
// duplicate/out-of-order handling) and coalesced unreliable datagram packing
// within the 1,478-byte UDS frame MTU.
class UdsPeerLink {
  public:
    void reset() {
        tx_reliable_.clear();
        tx_unreliable_.clear();
        rx_packets_.clear();
        rx_ooo_.clear();
        next_tx_seq_ = 1u;
        rx_expected_ = 1u;
        rx_ack_ = 0u;
        ack_dirty_ = false;
    }

    bool enqueue(std::span<const rd::u8> payload) {
        if (payload.empty() || payload.size() > kNetMaxPacket) return false;
        if (uds_payload_needs_reliability(payload)) {
            if (tx_reliable_.size() >= kUdsMaxReliableQueue) return false;
            ReliableEntry entry{};
            entry.seq = next_tx_seq_;
            next_tx_seq_ = uds_next_seq(next_tx_seq_);
            entry.payload.assign(payload.begin(), payload.end());
            tx_reliable_.push_back(std::move(entry));
            return true;
        }
        if (tx_unreliable_.size() >= kUdsMaxUnreliableQueue) {
            tx_unreliable_.pop_front();
        }
        tx_unreliable_.emplace_back(payload.begin(), payload.end());
        return true;
    }

    template <typename EmitFn>
    void build_outgoing_frames(rd::u64 now_ms, EmitFn&& emit) {
        std::vector<rd::u8> frame;
        frame.reserve(kUdsMaxFrameSize);

        // 1. Reliable packets (initial send or retransmit after kUdsRetransmitMs).
        for (auto& entry : tx_reliable_) {
            const bool due = !entry.sent ||
                             (now_ms >= entry.last_sent_ms &&
                              (now_ms - entry.last_sent_ms) >= kUdsRetransmitMs);
            if (!due) continue;
            frame.clear();
            write_header(frame, kUdsFlagReliable, entry.seq, rx_ack_, 1u);
            append_subpacket(frame, entry.payload);
            entry.sent = true;
            entry.last_sent_ms = now_ms;
            ack_dirty_ = false;
            emit(std::span<const rd::u8>(frame.data(), frame.size()));
        }

        // 2. Unreliable packets coalesced into minimum <= 1,478 B UDS frames.
        while (!tx_unreliable_.empty()) {
            frame.clear();
            write_header(frame, 0u, 0u, rx_ack_, 0u);
            rd::u16 count = 0u;
            while (!tx_unreliable_.empty()) {
                const auto& pkt = tx_unreliable_.front();
                if (frame.size() + 2u + pkt.size() > kUdsMaxFrameSize) {
                    if (count == 0u) {
                        // Single packet somehow exceeds MTU; drop to avoid infinite loop.
                        tx_unreliable_.pop_front();
                    }
                    break;
                }
                append_subpacket(frame, pkt);
                tx_unreliable_.pop_front();
                ++count;
            }
            if (count > 0u) {
                frame[8] = static_cast<rd::u8>(count & 0xFFu);
                frame[9] = static_cast<rd::u8>(count >> 8);
                ack_dirty_ = false;
                emit(std::span<const rd::u8>(frame.data(), frame.size()));
            }
        }

        // 3. Standalone ACK if we received reliable data with no outgoing traffic to piggyback on.
        if (ack_dirty_) {
            frame.clear();
            write_header(frame, kUdsFlagAckOnly, 0u, rx_ack_, 0u);
            ack_dirty_ = false;
            emit(std::span<const rd::u8>(frame.data(), frame.size()));
        }
    }

    bool on_frame_received(std::span<const rd::u8> frame) {
        if (frame.size() < kUdsFrameHeaderSize || frame.size() > kUdsMaxFrameSize) return false;
        if (frame[0] != kUdsFrameMagic[0] || frame[1] != kUdsFrameMagic[1] ||
            frame[2] != kUdsFrameMagic[2]) {
            return false;
        }
        const rd::u8 flags = frame[3];
        const rd::u16 seq = read_u16_le(frame.data() + 4);
        const rd::u16 ack = read_u16_le(frame.data() + 6);
        const rd::u16 count = read_u16_le(frame.data() + 8);

        // Parse and validate all sub-packets before mutating link state.
        std::vector<std::vector<rd::u8>> parsed;
        parsed.reserve(count);
        std::size_t off = kUdsFrameHeaderSize;
        for (rd::u16 i = 0; i < count; ++i) {
            if (off + 2u > frame.size()) return false;
            const rd::u16 len = read_u16_le(frame.data() + off);
            off += 2u;
            if (len == 0u || len > kNetMaxPacket || off + len > frame.size()) return false;
            parsed.emplace_back(frame.begin() + static_cast<std::ptrdiff_t>(off),
                                frame.begin() + static_cast<std::ptrdiff_t>(off + len));
            off += len;
        }
        if (off != frame.size()) return false;

        // Process cumulative ACK for our outgoing reliable queue.
        if (ack != 0u) {
            while (!tx_reliable_.empty() && uds_seq_at_or_before(tx_reliable_.front().seq, ack)) {
                tx_reliable_.pop_front();
            }
        }

        if ((flags & kUdsFlagAckOnly) != 0u) {
            return true;
        }

        if ((flags & kUdsFlagReliable) != 0u) {
            if (seq == 0u) return false;
            ack_dirty_ = true;
            if (seq == rx_expected_) {
                deliver_packets(parsed);
                rx_ack_ = seq;
                rx_expected_ = uds_next_seq(rx_expected_);
                drain_ooo();
            } else if (!uds_seq_before(seq, rx_expected_)) {
                // Future out-of-order reliable frame: buffer until gap closes.
                bool exists = false;
                for (const auto& e : rx_ooo_) {
                    if (e.seq == seq) {
                        exists = true;
                        break;
                    }
                }
                if (!exists && rx_ooo_.size() < kUdsMaxOooEntries) {
                    rx_ooo_.push_back({seq, std::move(parsed)});
                }
            }
            return true;
        }

        // Unreliable frame: deliver immediately without touching sequence numbers.
        deliver_packets(parsed);
        return true;
    }

    std::size_t pop_received(std::span<rd::u8> dst) {
        if (rx_packets_.empty()) return 0u;
        auto pkt = std::move(rx_packets_.front());
        rx_packets_.pop_front();
        if (pkt.size() > dst.size()) return 0u;
        std::copy(pkt.begin(), pkt.end(), dst.begin());
        return pkt.size();
    }

    bool has_pending_tx() const noexcept {
        if (!tx_unreliable_.empty() || ack_dirty_) return true;
        for (const auto& e : tx_reliable_) {
            if (!e.sent) return true;
        }
        return false;
    }

    std::size_t unacked_reliable_count() const noexcept { return tx_reliable_.size(); }
    std::size_t rx_queued_count() const noexcept { return rx_packets_.size(); }

  private:
    struct ReliableEntry {
        rd::u16 seq = 0u;
        bool sent = false;
        rd::u64 last_sent_ms = 0u;
        std::vector<rd::u8> payload;
    };

    struct OooEntry {
        rd::u16 seq = 0u;
        std::vector<std::vector<rd::u8>> packets;
    };

    static rd::u16 read_u16_le(const rd::u8* p) noexcept {
        return static_cast<rd::u16>(p[0]) | (static_cast<rd::u16>(p[1]) << 8);
    }

    static void write_header(std::vector<rd::u8>& out, rd::u8 flags, rd::u16 seq, rd::u16 ack,
                             rd::u16 count) {
        out.push_back(kUdsFrameMagic[0]);
        out.push_back(kUdsFrameMagic[1]);
        out.push_back(kUdsFrameMagic[2]);
        out.push_back(flags);
        out.push_back(static_cast<rd::u8>(seq & 0xFFu));
        out.push_back(static_cast<rd::u8>(seq >> 8));
        out.push_back(static_cast<rd::u8>(ack & 0xFFu));
        out.push_back(static_cast<rd::u8>(ack >> 8));
        out.push_back(static_cast<rd::u8>(count & 0xFFu));
        out.push_back(static_cast<rd::u8>(count >> 8));
    }

    static void append_subpacket(std::vector<rd::u8>& out, const std::vector<rd::u8>& pkt) {
        const rd::u16 len = static_cast<rd::u16>(pkt.size());
        out.push_back(static_cast<rd::u8>(len & 0xFFu));
        out.push_back(static_cast<rd::u8>(len >> 8));
        out.insert(out.end(), pkt.begin(), pkt.end());
    }

    void deliver_packets(std::vector<std::vector<rd::u8>>& pkts) {
        for (auto& pkt : pkts) {
            if (rx_packets_.size() >= kUdsMaxRxQueue) {
                rx_packets_.pop_front();
            }
            rx_packets_.push_back(std::move(pkt));
        }
    }

    void drain_ooo() {
        for (;;) {
            bool found = false;
            for (auto it = rx_ooo_.begin(); it != rx_ooo_.end(); ++it) {
                if (it->seq == rx_expected_) {
                    deliver_packets(it->packets);
                    rx_ack_ = it->seq;
                    rx_expected_ = uds_next_seq(rx_expected_);
                    rx_ooo_.erase(it);
                    found = true;
                    break;
                }
            }
            if (!found) break;
        }
    }

    std::deque<ReliableEntry> tx_reliable_;
    std::deque<std::vector<rd::u8>> tx_unreliable_;
    std::deque<std::vector<rd::u8>> rx_packets_;
    std::vector<OooEntry> rx_ooo_;
    rd::u16 next_tx_seq_ = 1u;
    rd::u16 rx_expected_ = 1u;
    rd::u16 rx_ack_ = 0u;
    bool ack_dirty_ = false;
};

} // namespace rd::ctr

#endif // RD_CTR_UDS_PROTO_HPP
