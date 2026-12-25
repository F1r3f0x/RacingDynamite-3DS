#include "backend/ctr_swkbd.hpp"

#include <3ds.h>

#include <cctype>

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

} // namespace rd::ctr
