#include "backend/ctr_network_proto.hpp"
#include "backend/ctr_uds_proto.hpp"
#include "tcp_transport.hpp"

#include <arpa/inet.h>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace {

void test_ipv4_and_ports() {
    rd::u32 addr = 0;
    rd::u16 port = 0;

    // Standard and high-octet (.128-.255) LAN IPv4 addresses.
    assert(rd::ctr::parse_ipv4_address("127.0.0.1", addr));
    assert(rd::ctr::format_ipv4(addr) == "127.0.0.1");
    assert(rd::ctr::parse_ipv4_address("192.168.1.200", addr));
    assert(rd::ctr::format_ipv4(addr) == "192.168.1.200");
    assert(rd::ctr::parse_ipv4_address("255.255.255.255", addr));
    assert(rd::ctr::format_ipv4(addr) == "255.255.255.255");
    assert(rd::ctr::parse_ipv4_address("0.0.0.0", addr));
    assert(rd::ctr::format_ipv4(addr) == "0.0.0.0");

    // Reject invalid IPv4 forms.
    assert(!rd::ctr::parse_ipv4_address("", addr));
    assert(!rd::ctr::parse_ipv4_address("192.168.1", addr));
    assert(!rd::ctr::parse_ipv4_address("192.168.1.256", addr));
    assert(!rd::ctr::parse_ipv4_address("192.168.01.1", addr));
    assert(!rd::ctr::parse_ipv4_address("192.168.1.1.1", addr));
    assert(!rd::ctr::parse_ipv4_address("192.168.1.a", addr));
    assert(!rd::ctr::parse_ipv4_address(" 127.0.0.1", addr));

    // Ports and endpoints.
    assert(rd::ctr::parse_port("31990", false, port) && port == 31990);
    assert(rd::ctr::parse_port("65535", false, port) && port == 65535);
    assert(!rd::ctr::parse_port("0", false, port));
    assert(rd::ctr::parse_port("0", true, port) && port == 0);
    assert(!rd::ctr::parse_port("65536", true, port));
    assert(!rd::ctr::parse_port("12a", true, port));

    assert(rd::ctr::parse_ipv4_endpoint("10.0.0.150:31990", false, addr, port));
    assert(rd::ctr::format_ipv4(addr) == "10.0.0.150" && port == 31990);
    assert(rd::ctr::parse_ipv4_endpoint("0.0.0.0:0", true, addr, port));
    assert(addr == 0u && port == 0u);
    assert(!rd::ctr::parse_ipv4_endpoint("127.0.0.1:0", false, addr, port));
    assert(!rd::ctr::parse_ipv4_endpoint("127.0.0.1", false, addr, port));
    assert(!rd::ctr::parse_ipv4_endpoint("127.0.0.1:1:2", false, addr, port));
}

void test_packet_framing() {
    std::vector<rd::u8> wire;
    const std::array<rd::u8, 4> p1{0x11, 0x22, 0x33, 0x44};
    std::vector<rd::u8> p2(198u); // MenuRaceStatePacket size
    for (std::size_t i = 0; i < p2.size(); ++i) p2[i] = static_cast<rd::u8>((i * 7u + 3u) & 0xFFu);

    // Reject empty and oversized payloads.
    assert(!rd::ctr::encode_net_packet(wire, {}));
    std::vector<rd::u8> too_big(rd::ctr::kNetMaxPacket + 1u, 0x5Au);
    assert(!rd::ctr::encode_net_packet(wire, too_big));

    assert(rd::ctr::encode_net_packet(wire, p1));
    assert(rd::ctr::encode_net_packet(wire, p2));
    assert(wire.size() == (5u + p1.size()) + (5u + p2.size()));

    // Feed bytes piecemeal into receiver buffer.
    std::vector<rd::u8> rx;
    std::array<rd::u8, 256> dst{};
    std::size_t n = 0;
    for (std::size_t i = 0; i < 4u + p1.size(); ++i) {
        rx.push_back(wire[i]);
        assert(rd::ctr::decode_net_packet(rx, dst, n) == rd::ctr::NetDecodeStatus::need_more);
    }
    rx.push_back(wire[4u + p1.size()]);
    assert(rd::ctr::decode_net_packet(rx, dst, n) == rd::ctr::NetDecodeStatus::ok);
    assert(n == p1.size() && std::memcmp(dst.data(), p1.data(), p1.size()) == 0);
    assert(rx.empty());

    // Coalesced decode + destination too small drops packet cleanly without corrupting stream.
    rx.insert(rx.end(), wire.begin(), wire.end());
    std::array<rd::u8, 2> tiny{};
    assert(rd::ctr::decode_net_packet(rx, tiny, n) == rd::ctr::NetDecodeStatus::dst_too_small);
    assert(n == 0u);
    assert(rd::ctr::decode_net_packet(rx, dst, n) == rd::ctr::NetDecodeStatus::ok);
    assert(n == p2.size() && std::memcmp(dst.data(), p2.data(), p2.size()) == 0);
    assert(rx.empty());

    // Corrupt signature and invalid length rejected.
    rx = {'X', 'D', 1, 0, 4, 1, 2, 3, 4};
    assert(rd::ctr::decode_net_packet(rx, dst, n) == rd::ctr::NetDecodeStatus::corrupt);
    rx = {'R', 'D', 1, 0, 0};
    assert(rd::ctr::decode_net_packet(rx, dst, n) == rd::ctr::NetDecodeStatus::corrupt);
    rx = {'R', 'D', 1, 0x04, 0x01}; // 1025 > kNetMaxPacket
    assert(rd::ctr::decode_net_packet(rx, dst, n) == rd::ctr::NetDecodeStatus::corrupt);

    // Queue limit guard.
    wire.assign(rd::ctr::kNetQueueLimit - 6u, 0u);
    assert(!rd::ctr::encode_net_packet(wire, p1));
}

void test_network_config_persistence() {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "rd_ctr_net_cfg_test";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string path = (dir / "network.cfg").string();

    rd::ctr::NetworkConfig saved{};
    saved.mode = rd::ctr::NetworkMode::local;
    saved.join = true;
    saved.host_ip = "192.168.50.199";
    saved.port = 24700u;
    assert(rd::ctr::save_network_config(path, saved));

    rd::ctr::NetworkConfig loaded{};
    assert(rd::ctr::load_network_config(path, loaded));
    assert(loaded.mode == rd::ctr::NetworkMode::local);
    assert(loaded.join == saved.join);
    assert(loaded.host_ip == saved.host_ip);
    assert(loaded.port == saved.port);

    // Corrupt primary missing -> recover from backup on second save.
    saved.mode = rd::ctr::NetworkMode::wifi;
    saved.join = false;
    saved.port = 31990u;
    assert(rd::ctr::save_network_config(path, saved));
    fs::rename(path, path + ".bak");
    assert(rd::ctr::load_network_config(path, loaded));
    assert(loaded.mode == rd::ctr::NetworkMode::wifi);
    assert(!loaded.join && loaded.port == 31990u);

    // Legacy config without mode= defaults cleanly to wifi.
    {
        std::FILE* fp = std::fopen(path.c_str(), "wb");
        assert(fp != nullptr);
        std::fputs("role=join\nhost_ip=10.0.0.5\nport=31990\n", fp);
        std::fclose(fp);
    }
    assert(rd::ctr::load_network_config(path, loaded));
    assert(loaded.mode == rd::ctr::NetworkMode::wifi && loaded.join &&
           loaded.host_ip == "10.0.0.5" && loaded.port == 31990u);

    fs::remove_all(dir);
}

void test_uds_beacon_appdata() {
    const auto raw = rd::ctr::encode_uds_beacon_appdata("F1r3f0x\x01RoomNameExtraLong", 3u, 8u);
    rd::ctr::UdsBeaconAppData dec{};
    assert(rd::ctr::decode_uds_beacon_appdata(raw, dec));
    assert(dec.cur_players == 3u && dec.max_players == 8u);
    assert(dec.host_name == "F1r3f0xRoomName"); // sanitized and truncated to 15 chars

    auto bad_magic = raw;
    bad_magic[0] = 'X';
    assert(!rd::ctr::decode_uds_beacon_appdata(bad_magic, dec));

    auto bad_ver = raw;
    bad_ver[4] = 99u;
    assert(!rd::ctr::decode_uds_beacon_appdata(bad_ver, dec));

    auto bad_max = raw;
    bad_max[6] = 0u;
    assert(!rd::ctr::decode_uds_beacon_appdata(bad_max, dec));
}

void test_uds_reliability_classification() {
    // Non-198-byte lobby/barrier packets must be reliable.
    const std::array<rd::u8, 64> lobby{};
    assert(rd::ctr::uds_payload_needs_reliability(lobby));

    // 198-byte packet with type != 5 must be reliable.
    std::array<rd::u8, 198> pkt{};
    pkt[0] = 3u;
    assert(rd::ctr::uds_payload_needs_reliability(pkt));

    // Ordinary 198-byte type=5 race state packet is unreliable.
    pkt[0] = 5u;
    assert(!rd::ctr::uds_payload_needs_reliability(pkt));

    // Nonzero command (+0x06) or event (+0x08) upgrades race packet to reliable.
    pkt[6] = 10u;
    assert(rd::ctr::uds_payload_needs_reliability(pkt));
    pkt[6] = 0u;
    pkt[8] = 102u;
    assert(rd::ctr::uds_payload_needs_reliability(pkt));
}

void test_uds_coalescing_and_mtu_split() {
    rd::ctr::UdsPeerLink tx;
    rd::ctr::UdsPeerLink rx;

    auto make_race_pkt = [](rd::u8 id) {
        std::vector<rd::u8> p(198u, 0u);
        p[0] = 5u; // type = 5 (unreliable)
        p[4] = id; // player_index
        p[197] = static_cast<rd::u8>(id ^ 0x5Au);
        return p;
    };

    // 6 racers coalesce into 1 single UDS frame (10 + 6*200 = 1210 <= 1478).
    for (rd::u8 i = 0; i < 6u; ++i) {
        assert(tx.enqueue(make_race_pkt(i)));
    }
    std::vector<std::vector<rd::u8>> frames;
    tx.build_outgoing_frames(100u, [&](std::span<const rd::u8> f) {
        assert(f.size() <= rd::ctr::kUdsMaxFrameSize);
        frames.emplace_back(f.begin(), f.end());
    });
    assert(frames.size() == 1u);
    assert(frames[0].size() == 10u + 6u * 200u);
    assert(rx.on_frame_received(frames[0]));
    for (rd::u8 i = 0; i < 6u; ++i) {
        std::array<rd::u8, 256> dst{};
        const std::size_t n = rx.pop_received(dst);
        assert(n == 198u && dst[4] == i && dst[197] == static_cast<rd::u8>(i ^ 0x5Au));
    }

    // 8 racers split across 2 frames (7 in frame 1 [1410 B], 1 in frame 2 [210 B]).
    frames.clear();
    for (rd::u8 i = 0; i < 8u; ++i) {
        assert(tx.enqueue(make_race_pkt(i)));
    }
    tx.build_outgoing_frames(128u, [&](std::span<const rd::u8> f) {
        assert(f.size() <= rd::ctr::kUdsMaxFrameSize);
        frames.emplace_back(f.begin(), f.end());
    });
    assert(frames.size() == 2u);
    assert(frames[0].size() == 10u + 7u * 200u);
    assert(frames[1].size() == 10u + 1u * 200u);
    for (const auto& f : frames) assert(rx.on_frame_received(f));
    for (rd::u8 i = 0; i < 8u; ++i) {
        std::array<rd::u8, 256> dst{};
        assert(rx.pop_received(dst) == 198u && dst[4] == i);
    }
}

void test_uds_selective_reliability_under_loss() {
    rd::ctr::UdsPeerLink a;
    rd::ctr::UdsPeerLink b;

    // Queue 4 reliable control packets (seq 1..4) and 1 unreliable race packet.
    for (rd::u8 i = 1; i <= 4u; ++i) {
        const std::array<rd::u8, 12> ctrl{0x77u, i, 0xAAu, 0xBBu};
        assert(a.enqueue(ctrl));
    }
    std::vector<rd::u8> race_pkt(198u, 0u);
    race_pkt[0] = 5u;
    race_pkt[4] = 9u;
    assert(a.enqueue(race_pkt));

    // Initial burst at t=100ms: drop seq 1, deliver seq 3 before seq 2 (out-of-order),
    // duplicate seq 2, and deliver the unreliable race packet immediately.
    std::vector<std::vector<rd::u8>> a_out;
    a.build_outgoing_frames(100u, [&](std::span<const rd::u8> f) {
        a_out.emplace_back(f.begin(), f.end());
    });
    assert(a_out.size() == 5u); // 4 reliable + 1 unreliable

    // Deliver unreliable packet (index 4) -> arrives immediately despite missing seq 1!
    assert(b.on_frame_received(a_out[4]));
    {
        std::array<rd::u8, 256> dst{};
        assert(b.pop_received(dst) == 198u && dst[4] == 9u);
    }
    // Deliver seq 3, seq 2, duplicate seq 2, seq 4 (seq 1 dropped).
    assert(b.on_frame_received(a_out[2])); // seq 3 buffered OOO
    assert(b.on_frame_received(a_out[1])); // seq 2 buffered OOO
    assert(b.on_frame_received(a_out[1])); // duplicate seq 2 ignored
    assert(b.on_frame_received(a_out[3])); // seq 4 buffered OOO
    assert(b.rx_queued_count() == 0u);     // waiting on seq 1

    // At t=120ms (< 50ms retransmit), A should not retransmit yet.
    a_out.clear();
    a.build_outgoing_frames(120u, [&](std::span<const rd::u8> f) {
        a_out.emplace_back(f.begin(), f.end());
    });
    assert(a_out.empty());

    // At t=160ms (>= 50ms), A retransmits unacked seq 1..4; deliver seq 1 -> drains 1,2,3,4 in order!
    a.build_outgoing_frames(160u, [&](std::span<const rd::u8> f) {
        a_out.emplace_back(f.begin(), f.end());
    });
    assert(a_out.size() == 4u);
    assert(b.on_frame_received(a_out[0])); // seq 1 arrives!
    assert(b.rx_queued_count() == 4u);
    for (rd::u8 i = 1; i <= 4u; ++i) {
        std::array<rd::u8, 64> dst{};
        const std::size_t n = b.pop_received(dst);
        assert(n == 12u && dst[0] == 0x77u && dst[1] == i);
    }

    // B emits a standalone ACK (ack=4), clearing A's reliable queue completely.
    std::vector<std::vector<rd::u8>> b_out;
    b.build_outgoing_frames(165u, [&](std::span<const rd::u8> f) {
        b_out.emplace_back(f.begin(), f.end());
    });
    assert(b_out.size() == 1u && b_out[0].size() == rd::ctr::kUdsFrameHeaderSize);
    assert(a.on_frame_received(b_out[0]));
    assert(a.unacked_reliable_count() == 0u);

    // Malformed / truncated frames are rejected cleanly.
    const std::array<rd::u8, 5> short_frame{'R', 'U', 1, 0, 0};
    assert(!b.on_frame_received(short_frame));
    auto bad_magic = b_out[0];
    bad_magic[0] = 'Z';
    assert(!b.on_frame_received(bad_magic));
}

// Verify 1:1 wire interoperability between ctr_network_proto.hpp and upstream TcpTransport.
void test_tcp_interop_with_upstream() {
    using Setup = rd::hal::INetworkTransport::Setup;
    rd::headless::TcpTransport host;
    assert(host.configure(Setup::host, "127.0.0.1:0"));
    assert(host.setup_session() == Setup::host);
    const rd::u16 port = host.port();
    assert(port != 0u);

    const int client = ::socket(AF_INET, SOCK_STREAM, 0);
    assert(client >= 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    assert(::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
    assert(::connect(client, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0);

    for (int i = 0; i < 50 && host.peer_count() == 0; ++i) {
        host.poll_players();
        ::usleep(1000);
    }
    assert(host.peer_count() == 1u);

    // 3DS wire -> Linux TcpTransport (198-byte MenuRaceStatePacket-sized payload).
    std::vector<rd::u8> payload(198u);
    for (std::size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<rd::u8>(i ^ 0xA5u);
    std::vector<rd::u8> tx;
    assert(rd::ctr::encode_net_packet(tx, payload));
    assert(::send(client, tx.data(), tx.size(), 0) == static_cast<ssize_t>(tx.size()));

    std::array<rd::u8, 1024> rx_buf{};
    rd::u32 slot = ~rd::u32{0};
    std::size_t got = 0;
    for (int i = 0; i < 50 && got == 0; ++i) {
        host.service();
        slot = ~rd::u32{0};
        got = host.receive(slot, rx_buf);
        if (!got) ::usleep(1000);
    }
    assert(slot == 0u && got == payload.size());
    assert(std::memcmp(rx_buf.data(), payload.data(), payload.size()) == 0);

    // Linux TcpTransport -> 3DS wire decoder.
    std::vector<rd::u8> reply(512u);
    for (std::size_t i = 0; i < reply.size(); ++i) reply[i] = static_cast<rd::u8>((i * 13u) & 0xFFu);
    assert(host.send(0u, reply));
    host.service();

    std::vector<rd::u8> rx_stream;
    std::array<rd::u8, 1024> decoded{};
    std::size_t dec_n = 0;
    for (int i = 0; i < 50; ++i) {
        rd::u8 chunk[256]{};
        const ssize_t n = ::recv(client, chunk, sizeof(chunk), MSG_DONTWAIT);
        if (n > 0) rx_stream.insert(rx_stream.end(), chunk, chunk + n);
        const auto st = rd::ctr::decode_net_packet(rx_stream, decoded, dec_n);
        if (st == rd::ctr::NetDecodeStatus::ok) break;
        assert(st == rd::ctr::NetDecodeStatus::need_more);
        ::usleep(1000);
    }
    assert(dec_n == reply.size());
    assert(std::memcmp(decoded.data(), reply.data(), reply.size()) == 0);

    ::close(client);
    host.close_session();
}

} // namespace

int main() {
    test_ipv4_and_ports();
    test_packet_framing();
    test_network_config_persistence();
    test_uds_beacon_appdata();
    test_uds_reliability_classification();
    test_uds_coalescing_and_mtu_split();
    test_uds_selective_reliability_under_loss();
    test_tcp_interop_with_upstream();
    return 0;
}
