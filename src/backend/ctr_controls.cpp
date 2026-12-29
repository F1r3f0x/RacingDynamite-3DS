#include "backend/ctr_controls.hpp"
#include "backend/ctr_save.hpp"

#include <3ds.h>

#include <cctype>
#include <cstdio>
#include <string>

namespace rd::ctr {
namespace {

bool equals_ignore_case(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const unsigned char ca = static_cast<unsigned char>(a[i]);
        const unsigned char cb = static_cast<unsigned char>(b[i]);
        if (std::toupper(ca) != std::toupper(cb)) return false;
    }
    return true;
}

std::string_view trim_view(std::string_view sv) noexcept {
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

const char* ctr_action_name(CtrAction action) noexcept {
    switch (action) {
        case CtrAction::accelerate: return "ACCEL";
        case CtrAction::brake:      return "BRAKE";
        case CtrAction::turbo:      return "TURBO";
        case CtrAction::rear_view:  return "LOOK BK";
        case CtrAction::shift_up:   return "SHIFT +";
        case CtrAction::shift_down: return "SHIFT -";
        default:                    return "?";
    }
}

const char* ctr_action_key(CtrAction action) noexcept {
    switch (action) {
        case CtrAction::accelerate: return "accelerate";
        case CtrAction::brake:      return "brake";
        case CtrAction::turbo:      return "turbo";
        case CtrAction::rear_view:  return "rear_view";
        case CtrAction::shift_up:   return "shift_up";
        case CtrAction::shift_down: return "shift_down";
        default:                    return "";
    }
}

const char* ctr_button_name(CtrButton button) noexcept {
    switch (button) {
        case CtrButton::a:  return "A";
        case CtrButton::b:  return "B";
        case CtrButton::x:  return "X";
        case CtrButton::y:  return "Y";
        case CtrButton::l:  return "L";
        case CtrButton::r:  return "R";
        case CtrButton::zl: return "ZL";
        case CtrButton::zr: return "ZR";
        default:            return "?";
    }
}

bool ctr_parse_button(std::string_view text, CtrButton& out) noexcept {
    const std::string_view s = trim_view(text);
    for (rd::u8 i = 0; i < static_cast<rd::u8>(CtrButton::count); ++i) {
        const auto btn = static_cast<CtrButton>(i);
        if (equals_ignore_case(s, ctr_button_name(btn))) {
            out = btn;
            return true;
        }
    }
    return false;
}

rd::u32 ctr_button_mask(CtrButton button) noexcept {
    switch (button) {
        case CtrButton::a:  return KEY_A;
        case CtrButton::b:  return KEY_B;
        case CtrButton::x:  return KEY_X;
        case CtrButton::y:  return KEY_Y;
        case CtrButton::l:  return KEY_L;
        case CtrButton::r:  return KEY_R;
        case CtrButton::zl: return KEY_ZL;
        case CtrButton::zr: return KEY_ZR;
        default:            return 0u;
    }
}

bool ctr_first_pressed_button(rd::u32 down_mask, CtrButton& out) noexcept {
    for (rd::u8 i = 0; i < static_cast<rd::u8>(CtrButton::count); ++i) {
        const auto btn = static_cast<CtrButton>(i);
        if ((down_mask & ctr_button_mask(btn)) != 0u) {
            out = btn;
            return true;
        }
    }
    return false;
}

bool load_control_map(const std::string& path, CtrControlMap& out) {
    out = CtrControlMap::defaults();
    const std::string saved = recover_save(path);
    if (saved.empty()) return false;
    std::FILE* fp = std::fopen(saved.c_str(), "rb");
    if (!fp) return false;

    bool any_loaded = false;
    char line[256]{};
    while (std::fgets(line, sizeof(line), fp)) {
        const std::string_view sv = trim_view(line);
        if (sv.empty() || sv.front() == '#') continue;
        const std::size_t eq = sv.find('=');
        if (eq == std::string_view::npos) continue;
        const std::string_view key = trim_view(sv.substr(0, eq));
        const std::string_view val = trim_view(sv.substr(eq + 1));
        CtrButton btn = CtrButton::a;
        if (!ctr_parse_button(val, btn)) continue;
        for (rd::u8 i = 0; i < static_cast<rd::u8>(CtrAction::count); ++i) {
            const auto action = static_cast<CtrAction>(i);
            if (equals_ignore_case(key, ctr_action_key(action))) {
                out.set_button(action, btn);
                any_loaded = true;
                break;
            }
        }
    }
    std::fclose(fp);
    return any_loaded;
}

bool save_control_map(const std::string& path, const CtrControlMap& map) {
    std::string text = "# Racing Dynamite 3DS control bindings (A, B, X, Y, L, R, ZL, ZR)\n";
    for (rd::u8 i = 0; i < static_cast<rd::u8>(CtrAction::count); ++i) {
        const auto action = static_cast<CtrAction>(i);
        text += ctr_action_key(action);
        text += '=';
        text += ctr_button_name(map.button_for(action));
        text += '\n';
    }
    return write_save(path, {reinterpret_cast<const rd::u8*>(text.data()), text.size()});
}

} // namespace rd::ctr
