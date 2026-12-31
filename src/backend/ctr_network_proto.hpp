#ifndef RD_CTR_NETWORK_PROTO_HPP
#define RD_CTR_NETWORK_PROTO_HPP

#include <rd/core/types.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace rd::ctr {

// Wire framing matches upstream/port/backends/headless/tcp_transport.cpp 1:1
// so 3DS, Azahar, and Linux PCs are cross-play compatible over TCP.
inline constexpr rd::u16 kNetDefaultPort = 31990u;
inline constexpr std::size_t kNetMaxPacket = 1024u;
inline constexpr std::size_t kNetQueueLimit = 65536u;
inline constexpr std::array<rd::u8, 3> kNetSignature{'R', 'D', 1u};
inline constexpr std::size_t kNetHeaderSize = kNetSignature.size() + 2u;

enum class NetworkMode : rd::u8 {
    wifi = 0,
    local = 1,
};

struct NetworkConfig {
    NetworkMode mode = NetworkMode::wifi;
    bool join = false;
    std::string host_ip = "192.168.1.100";
    rd::u16 port = kNetDefaultPort;
};

struct NetPerfStats {
    rd::u32 tx_calls = 0;
    rd::u32 tx_bytes = 0;
    double tx_ms = 0.0;
    double max_tx_ms = 0.0;
    rd::u32 tx_eagain = 0;
    rd::u32 rx_calls = 0;
    rd::u32 rx_bytes = 0;
    double rx_ms = 0.0;
    double max_rx_ms = 0.0;
    double core0_ms = 0.0;
};

inline bool parse_ipv4_address(std::string_view text, rd::u32& out_be) noexcept {
    if (text.empty() || text.size() > 15u) return false;
    std::array<rd::u8, 4> octets{};
    std::size_t pos = 0;
    for (int part = 0; part < 4; ++part) {
        if (pos >= text.size()) return false;
        const std::size_t dot = (part < 3) ? text.find('.', pos) : text.size();
        if (part < 3 && dot == std::string_view::npos) return false;
        const std::string_view seg = text.substr(pos, dot - pos);
        if (seg.empty() || seg.size() > 3u) return false;
        if (seg.size() > 1u && seg[0] == '0') return false;
        unsigned val = 0;
        for (char ch : seg) {
            if (ch < '0' || ch > '9') return false;
            val = val * 10u + static_cast<unsigned>(ch - '0');
        }
        if (val > 255u) return false;
        octets[static_cast<std::size_t>(part)] = static_cast<rd::u8>(val);
        pos = dot + 1u;
    }
    if (pos != text.size() + 1u) return false;
    // Network byte order (big-endian) stored in memory order a.b.c.d for little-endian hosts.
    out_be = static_cast<rd::u32>(octets[0]) |
             (static_cast<rd::u32>(octets[1]) << 8) |
             (static_cast<rd::u32>(octets[2]) << 16) |
             (static_cast<rd::u32>(octets[3]) << 24);
    return true;
}

inline std::string format_ipv4(rd::u32 addr_be) {
    char buf[24]{};
    std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u",
                  static_cast<unsigned>(addr_be & 0xFFu),
                  static_cast<unsigned>((addr_be >> 8) & 0xFFu),
                  static_cast<unsigned>((addr_be >> 16) & 0xFFu),
                  static_cast<unsigned>((addr_be >> 24) & 0xFFu));
    return std::string(buf);
}

inline bool parse_port(std::string_view text, bool allow_zero, rd::u16& out_port) noexcept {
    if (text.empty() || text.size() > 5u) return false;
    for (char ch : text) {
        if (ch < '0' || ch > '9') return false;
    }
    unsigned port = 0;
    const auto res = std::from_chars(text.data(), text.data() + text.size(), port);
    if (res.ec != std::errc{} || res.ptr != text.data() + text.size()) return false;
    if (port > 65535u || (!allow_zero && port == 0u)) return false;
    out_port = static_cast<rd::u16>(port);
    return true;
}

inline bool parse_ipv4_endpoint(std::string_view endpoint, bool allow_zero_port,
                                rd::u32& out_be, rd::u16& out_port) noexcept {
    const std::size_t colon = endpoint.find(':');
    if (colon == std::string_view::npos || colon == 0u ||
        endpoint.find(':', colon + 1u) != std::string_view::npos) {
        return false;
    }
    return parse_ipv4_address(endpoint.substr(0, colon), out_be) &&
           parse_port(endpoint.substr(colon + 1u), allow_zero_port, out_port);
}

inline bool encode_net_packet(std::vector<rd::u8>& output,
                              std::span<const rd::u8> payload) {
    if (payload.empty() || payload.size() > kNetMaxPacket) return false;
    if (output.size() + kNetHeaderSize + payload.size() > kNetQueueLimit) return false;
    output.insert(output.end(), kNetSignature.begin(), kNetSignature.end());
    output.push_back(static_cast<rd::u8>(payload.size() >> 8));
    output.push_back(static_cast<rd::u8>(payload.size() & 0xFFu));
    output.insert(output.end(), payload.begin(), payload.end());
    return true;
}

enum class NetDecodeStatus : rd::u8 {
    need_more = 0,
    ok = 1,
    dst_too_small = 2,
    corrupt = 3,
};

inline NetDecodeStatus decode_net_packet(std::vector<rd::u8>& input,
                                         std::span<rd::u8> dst,
                                         std::size_t& out_size) {
    out_size = 0u;
    if (input.size() < kNetHeaderSize) return NetDecodeStatus::need_more;
    if (input[0] != kNetSignature[0] || input[1] != kNetSignature[1] ||
        input[2] != kNetSignature[2]) {
        return NetDecodeStatus::corrupt;
    }
    const std::size_t bytes =
        (static_cast<std::size_t>(input[3]) << 8) | static_cast<std::size_t>(input[4]);
    if (bytes == 0u || bytes > kNetMaxPacket) {
        return NetDecodeStatus::corrupt;
    }
    if (input.size() < kNetHeaderSize + bytes) {
        return NetDecodeStatus::need_more;
    }
    const bool fits = bytes <= dst.size();
    if (fits) {
        std::copy_n(input.begin() + static_cast<std::ptrdiff_t>(kNetHeaderSize),
                    bytes, dst.begin());
        out_size = bytes;
    }
    input.erase(input.begin(), input.begin() + static_cast<std::ptrdiff_t>(kNetHeaderSize + bytes));
    return fits ? NetDecodeStatus::ok : NetDecodeStatus::dst_too_small;
}

// Persistent network config (sdmc:/3ds/RacingDynamite/profile/network.cfg).
bool load_network_config(const std::string& path, NetworkConfig& out);
bool save_network_config(const std::string& path, const NetworkConfig& cfg);

} // namespace rd::ctr

#endif // RD_CTR_NETWORK_PROTO_HPP
