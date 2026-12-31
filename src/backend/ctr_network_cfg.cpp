#include "backend/ctr_network_proto.hpp"

#include "backend/ctr_save.hpp"

#include <cstdio>
#include <string>
#include <string_view>

namespace rd::ctr {
namespace {

std::string_view trim_sv(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' ||
                           sv.front() == '\r' || sv.front() == '\n')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' ||
                           sv.back() == '\r' || sv.back() == '\n')) {
        sv.remove_suffix(1);
    }
    return sv;
}

} // namespace

bool load_network_config(const std::string& path, NetworkConfig& out) {
    out = NetworkConfig{};
    const std::string saved = recover_save(path);
    if (saved.empty()) return false;
    std::FILE* fp = std::fopen(saved.c_str(), "rb");
    if (!fp) return false;

    bool any_loaded = false;
    char line[256]{};
    while (std::fgets(line, sizeof(line), fp)) {
        const std::string_view sv = trim_sv(line);
        if (sv.empty() || sv.front() == '#') continue;
        const std::size_t eq = sv.find('=');
        if (eq == std::string_view::npos) continue;
        const std::string_view key = trim_sv(sv.substr(0, eq));
        const std::string_view val = trim_sv(sv.substr(eq + 1));
        if (key == "mode") {
            if (val == "local" || val == "uds" || val == "1") {
                out.mode = NetworkMode::local;
                any_loaded = true;
            } else if (val == "wifi" || val == "tcp" || val == "0") {
                out.mode = NetworkMode::wifi;
                any_loaded = true;
            }
        } else if (key == "role") {
            if (val == "join" || val == "1") {
                out.join = true;
                any_loaded = true;
            } else if (val == "host" || val == "0") {
                out.join = false;
                any_loaded = true;
            }
        } else if (key == "host_ip") {
            rd::u32 parsed_ip = 0;
            if (parse_ipv4_address(val, parsed_ip)) {
                out.host_ip = format_ipv4(parsed_ip);
                any_loaded = true;
            }
        } else if (key == "port") {
            rd::u16 parsed_port = 0;
            if (parse_port(val, false, parsed_port)) {
                out.port = parsed_port;
                any_loaded = true;
            }
        }
    }
    std::fclose(fp);
    return any_loaded;
}

bool save_network_config(const std::string& path, const NetworkConfig& cfg) {
    std::string text = "# Racing Dynamite 3DS network settings\n";
    text += "mode=";
    text += (cfg.mode == NetworkMode::local) ? "local\n" : "wifi\n";
    text += "role=";
    text += cfg.join ? "join\n" : "host\n";
    text += "host_ip=";
    text += cfg.host_ip;
    text += '\n';
    text += "port=";
    text += std::to_string(cfg.port);
    text += '\n';
    return write_save(path, {reinterpret_cast<const rd::u8*>(text.data()), text.size()});
}

} // namespace rd::ctr
