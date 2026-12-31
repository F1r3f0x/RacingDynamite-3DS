#include "backend/ctr_swkbd.hpp"

#include "backend/ctr_network_proto.hpp"

#include <3ds.h>

#include <cctype>
#include <cstdio>

namespace rd::ctr {
namespace {

bool is_allowed_name_char(unsigned char ch) noexcept {
    if (ch >= 'A' && ch <= 'Z') return true;
    if (ch >= '0' && ch <= '9') return true;
    switch (ch) {
        case ' ':
        case '-':
        case '.':
        case '\'':
        case '_':
        case '!':
            return true;
        default:
            return false;
    }
}

} // namespace

bool show_name_keyboard(const char* initial_name, std::string& out_name) {
    SwkbdState swkbd{};
    swkbdInit(&swkbd, SWKBD_TYPE_WESTERN, 2, 14);
    swkbdSetInitialText(&swkbd, initial_name ? initial_name : "");
    swkbdSetHintText(&swkbd, "Enter driver name (max 14)");
    swkbdSetValidation(&swkbd, SWKBD_NOTEMPTY_NOTBLANK, 0, 0);
    swkbdSetButton(&swkbd, SWKBD_BUTTON_LEFT, "Cancel", false);
    swkbdSetButton(&swkbd, SWKBD_BUTTON_RIGHT, "OK", true);

    char raw[32]{};
    const SwkbdButton btn = swkbdInputText(&swkbd, raw, sizeof(raw));
    if (btn != SWKBD_BUTTON_CONFIRM) {
        return false;
    }

    std::string sanitized;
    sanitized.reserve(14);
    for (std::size_t i = 0; i < sizeof(raw) && raw[i] != '\0' && sanitized.size() < 14; ++i) {
        unsigned char ch = static_cast<unsigned char>(raw[i]);
        if (ch >= 'a' && ch <= 'z') {
            ch = static_cast<unsigned char>(ch - 'a' + 'A');
        }
        if (is_allowed_name_char(ch)) {
            sanitized.push_back(static_cast<char>(ch));
        }
    }

    while (!sanitized.empty() && sanitized.back() == ' ') {
        sanitized.pop_back();
    }
    if (sanitized.empty()) {
        return false;
    }

    out_name = std::move(sanitized);
    return true;
}

bool show_ipv4_keyboard(const char* initial_ip, std::string& out_ip) {
    SwkbdState swkbd{};
    swkbdInit(&swkbd, SWKBD_TYPE_NUMPAD, 2, 15);
    swkbdSetNumpadKeys(&swkbd, '.', 0);
    swkbdSetInitialText(&swkbd, initial_ip ? initial_ip : "");
    swkbdSetHintText(&swkbd, "Host IPv4 (e.g. 192.168.1.100)");
    swkbdSetValidation(&swkbd, SWKBD_NOTEMPTY_NOTBLANK, 0, 0);
    swkbdSetButton(&swkbd, SWKBD_BUTTON_LEFT, "Cancel", false);
    swkbdSetButton(&swkbd, SWKBD_BUTTON_RIGHT, "OK", true);

    char raw[32]{};
    const SwkbdButton btn = swkbdInputText(&swkbd, raw, sizeof(raw));
    if (btn != SWKBD_BUTTON_CONFIRM) {
        return false;
    }

    std::string sanitized;
    sanitized.reserve(15);
    for (std::size_t i = 0; i < sizeof(raw) && raw[i] != '\0' && sanitized.size() < 15; ++i) {
        const char ch = raw[i];
        if ((ch >= '0' && ch <= '9') || ch == '.') {
            sanitized.push_back(ch);
        }
    }
    if (sanitized.empty()) return false;
    out_ip = std::move(sanitized);
    return true;
}

bool show_port_keyboard(rd::u16 initial_port, rd::u16& out_port, bool* out_invalid) {
    if (out_invalid) *out_invalid = false;
    char init_buf[16]{};
    std::snprintf(init_buf, sizeof(init_buf), "%u", static_cast<unsigned>(initial_port));

    SwkbdState swkbd{};
    swkbdInit(&swkbd, SWKBD_TYPE_NUMPAD, 2, 5);
    swkbdSetNumpadKeys(&swkbd, 0, 0);
    swkbdSetInitialText(&swkbd, init_buf);
    swkbdSetHintText(&swkbd, "TCP Port (1-65535)");
    swkbdSetValidation(&swkbd, SWKBD_NOTEMPTY_NOTBLANK, 0, 0);
    swkbdSetButton(&swkbd, SWKBD_BUTTON_LEFT, "Cancel", false);
    swkbdSetButton(&swkbd, SWKBD_BUTTON_RIGHT, "OK", true);

    char raw[16]{};
    const SwkbdButton btn = swkbdInputText(&swkbd, raw, sizeof(raw));
    if (btn != SWKBD_BUTTON_CONFIRM) {
        return false;
    }

    rd::u16 parsed = 0;
    if (!parse_port(raw, false, parsed)) {
        if (out_invalid) *out_invalid = true;
        return false;
    }
    out_port = parsed;
    return true;
}

} // namespace rd::ctr
