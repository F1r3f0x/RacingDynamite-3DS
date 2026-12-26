#ifndef RD_CTR_CONTROLS_HPP
#define RD_CTR_CONTROLS_HPP

#include <rd/core/types.hpp>

#include <string>
#include <string_view>

namespace rd::ctr {

enum class CtrAction : rd::u8 {
    accelerate = 0,
    brake,
    turbo,
    rear_view,
    shift_up,
    shift_down,
    count
};

enum class CtrButton : rd::u8 {
    a = 0,
    b,
    x,
    y,
    l,
    r,
    zl,
    zr,
    count
};

// Default 3DS racing control layout — edit these 6 lines to change defaults in code.
struct CtrControlMap {
    CtrButton accelerate = CtrButton::a;
    CtrButton brake      = CtrButton::b;
    CtrButton turbo      = CtrButton::r;
    CtrButton rear_view  = CtrButton::l;
    CtrButton shift_up   = CtrButton::y;
    CtrButton shift_down = CtrButton::x;

    static constexpr CtrControlMap defaults() noexcept { return CtrControlMap{}; }

    constexpr CtrButton button_for(CtrAction action) const noexcept {
        switch (action) {
            case CtrAction::accelerate: return accelerate;
            case CtrAction::brake:      return brake;
            case CtrAction::turbo:      return turbo;
            case CtrAction::rear_view:  return rear_view;
            case CtrAction::shift_up:   return shift_up;
            case CtrAction::shift_down: return shift_down;
            default:                    return CtrButton::a;
        }
    }

    // Assigns `button` to `action`, auto-swapping with any other action that already uses `button`
    // so no action is ever left unbound or duplicated.
    constexpr void set_button(CtrAction action, CtrButton button) noexcept {
        if (static_cast<rd::u8>(action) >= static_cast<rd::u8>(CtrAction::count) ||
            static_cast<rd::u8>(button) >= static_cast<rd::u8>(CtrButton::count)) {
            return;
        }
        const CtrButton prev = button_for(action);
        if (prev == button) return;
        for (rd::u8 i = 0; i < static_cast<rd::u8>(CtrAction::count); ++i) {
            const auto other = static_cast<CtrAction>(i);
            if (other != action && button_for(other) == button) {
                ref_for(other) = prev;
                break;
            }
        }
        ref_for(action) = button;
    }

    constexpr void reset_defaults() noexcept { *this = defaults(); }

    bool operator==(const CtrControlMap&) const noexcept = default;

  private:
    constexpr CtrButton& ref_for(CtrAction action) noexcept {
        switch (action) {
            case CtrAction::accelerate: return accelerate;
            case CtrAction::brake:      return brake;
            case CtrAction::turbo:      return turbo;
            case CtrAction::rear_view:  return rear_view;
            case CtrAction::shift_up:   return shift_up;
            case CtrAction::shift_down: return shift_down;
            default:                    return accelerate;
        }
    }
};

const char* ctr_action_name(CtrAction action) noexcept;
const char* ctr_action_key(CtrAction action) noexcept;
const char* ctr_button_name(CtrButton button) noexcept;
bool ctr_parse_button(std::string_view text, CtrButton& out) noexcept;

// libctru KEY_* helpers (implemented in ctr_controls.cpp to keep <3ds.h> out of headers).
rd::u32 ctr_button_mask(CtrButton button) noexcept;
bool ctr_first_pressed_button(rd::u32 down_mask, CtrButton& out) noexcept;

bool load_control_map(const std::string& path, CtrControlMap& out);
bool save_control_map(const std::string& path, const CtrControlMap& map);

} // namespace rd::ctr

#endif // RD_CTR_CONTROLS_HPP
