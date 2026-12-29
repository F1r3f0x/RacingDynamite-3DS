#include "backend/ctr_backend.hpp"

#include <3ds.h>

#include <algorithm>
#include <cmath>

namespace rd::ctr {
namespace {

constexpr rd::u64 kArm11ClockHz = static_cast<rd::u64>(SYSCLOCK_ARM11);

// DirectInput / PC scancodes expected by rd_core.
constexpr rd::u8 kScanEsc = 1;
constexpr rd::u8 kScanTab = 15;
constexpr rd::u8 kScanEnter = 28;
constexpr rd::u8 kScanN = 49;
constexpr rd::u8 kScanUp = 200;
constexpr rd::u8 kScanLeft = 203;
constexpr rd::u8 kScanRight = 205;
constexpr rd::u8 kScanDown = 208;

rd::f32 rescale_cpad(rd::i16 raw) noexcept {
    constexpr int kDeadzone = 24; // ~15% of 156
    constexpr float kMaxAxis = 156.0f;
    const int mag = std::abs(static_cast<int>(raw));
    if (mag < kDeadzone) return 0.0f;
    const float norm = (static_cast<float>(mag) - static_cast<float>(kDeadzone)) /
                       (kMaxAxis - static_cast<float>(kDeadzone));
    return std::clamp(raw < 0 ? -norm : norm, -1.0f, 1.0f);
}

} // namespace

CtrClock::CtrClock() : start_tick_(svcGetSystemTick()) {}

rd::u64 CtrClock::real_ms() const noexcept {
    const rd::u64 delta = svcGetSystemTick() - start_tick_;
    const rd::u64 secs = delta / kArm11ClockHz;
    const rd::u64 rem = delta % kArm11ClockHz;
    return secs * 1000ull + (rem * 1000ull) / kArm11ClockHz;
}

void CtrClock::begin_frame(rd::u32 max_step_ms) noexcept {
    const rd::u64 now_ms = real_ms();
    const rd::u64 delta = (now_ms >= last_real_ms_) ? (now_ms - last_real_ms_) : 0;
    last_real_ms_ = now_ms;
    if (!active_) return;
    sim_ms_ += std::min<rd::u64>(delta, max_step_ms);
}

rd::u64 CtrClock::monotonic_ns() const noexcept {
    const rd::u64 delta = svcGetSystemTick() - start_tick_;
    const rd::u64 secs = delta / kArm11ClockHz;
    const rd::u64 rem = delta % kArm11ClockHz;
    return secs * 1'000'000'000ull + (rem * 1'000'000'000ull) / kArm11ClockHz;
}

void CtrInput::sync_key(rd::u8 code, bool down) {
    if (!code || held_keys_[code] == down) return;
    held_keys_[code] = down;
    events_.push_back(rd::hal::KeyEvent{code, down});
}

void CtrInput::inject_key_tap(rd::u8 pc_scancode) {
    if (!pc_scancode || injected_tap_state_[pc_scancode] == 1) return;
    // swkbd can return while the cached Enter that opened it is still held.
    // The core's press latch needs a release before it accepts another press.
    sync_key(pc_scancode, false);
    sync_key(pc_scancode, true);
    injected_tap_state_[pc_scancode] = 1;
}

void CtrInput::set_ui_hints(CtrUiHints hints) noexcept {
    if (hints_.confirm_prompt != hints.confirm_prompt || hints_.in_race != hints.in_race ||
        hints_.remap_capture != hints.remap_capture) {
        // Never reinterpret held throttle, brake or menu buttons as a new UI choice.
        blocked_ui_buttons_ |= held_buttons_ & (KEY_A | KEY_B);
    }
    hints_ = hints;
}

void CtrInput::sample_frame() {
    hidScanInput();
    ::u32 held = hidKeysHeld();
    ::u32 down = hidKeysDown();
    circlePosition cpad{};
    hidCircleRead(&cpad);
    touchPosition touch{};
    hidTouchRead(&touch);

    if (scripted_enabled_) {
        held = scripted_held_;
        down = scripted_down_;
        cpad.dx = scripted_cpad_x_;
        cpad.dy = scripted_cpad_y_;
        touch_down_ = false;
        touch_held_ = false;
        touch_x_ = 0;
        touch_y_ = 0;
    } else {
        touch_down_ = (down & KEY_TOUCH) != 0;
        touch_held_ = (held & KEY_TOUCH) != 0;
        if (touch_held_ || touch_down_) {
            touch_x_ = touch.px;
            touch_y_ = touch.py;
        }
    }

    held_buttons_ = held;
    blocked_ui_buttons_ &= held & ~down;
    cpad_x_ = cpad.dx;
    cpad_y_ = cpad.dy;

    constexpr ::u32 kExitChord = KEY_L | KEY_R | KEY_START | KEY_SELECT;
    if ((held & kExitChord) == kExitChord) {
        quit_ = true;
    }

    const bool select_held = (held & KEY_SELECT) != 0;
    if (select_held && (down & KEY_L)) aspect_toggle_ = true;
    if (select_held && (down & KEY_R)) filter_toggle_ = true;
    if (select_held && (down & KEY_X)) screenshot_requested_ = true;

    if (hints_.remap_capture) {
        CtrButton pressed = CtrButton::a;
        if (ctr_first_pressed_button(down, pressed)) {
            has_remapped_btn_ = true;
            remapped_btn_ = pressed;
        }
        // Keep game keys released while capturing a remap button press.
        injected_tap_state_.fill(0);
        for (unsigned code = 1; code < held_keys_.size(); ++code) {
            if (held_keys_[code]) sync_key(static_cast<rd::u8>(code), false);
        }
        return;
    }

    const bool driving = hints_.in_race && !hints_.confirm_prompt && !hints_.results_advance;

    std::array<bool, 256> next{};
    if ((held & KEY_START) != 0) next[kScanEsc] = true;
    if (select_held && !(held & (KEY_L | KEY_R | KEY_X))) next[kScanTab] = true;

    if (!driving) {
        if ((held & KEY_UP) != 0) next[kScanUp] = true;
        if ((held & KEY_DOWN) != 0) next[kScanDown] = true;
        if ((held & KEY_LEFT) != 0) next[kScanLeft] = true;
        if ((held & KEY_RIGHT) != 0) next[kScanRight] = true;

        const ::u32 ui_held = held & ~blocked_ui_buttons_;
        if ((ui_held & KEY_A) != 0) {
            next[hints_.confirm_prompt ? hints_.confirm_yes_scan : kScanEnter] = true;
        }
        if ((ui_held & KEY_B) != 0) {
            next[hints_.confirm_prompt ? kScanN : kScanEsc] = true;
        }
    } else {
        const ::u32 drive_held = select_held ? (held & ~(KEY_L | KEY_R | KEY_X)) : held;
        // Manual gearbox shift up/down (works in both Analog Joystick Mode 1 and Keyboard mode).
        if (hints_.p1_keys[4] && (drive_held & ctr_button_mask(controls_.shift_up)) != 0u) {
            next[hints_.p1_keys[4]] = true;
        }
        if (hints_.p1_keys[5] && (drive_held & ctr_button_mask(controls_.shift_down)) != 0u) {
            next[hints_.p1_keys[5]] = true;
        }
        if (hints_.keyboard_mode) {
            const float steer = rescale_cpad(cpad_x_);
            const bool steer_l = ((held & KEY_DLEFT) != 0) || (steer < -0.25f);
            const bool steer_r = ((held & KEY_DRIGHT) != 0) || (steer > 0.25f);
            if (hints_.p1_keys[0] && steer_l) next[hints_.p1_keys[0]] = true;
            if (hints_.p1_keys[1] && steer_r) next[hints_.p1_keys[1]] = true;
            if (hints_.p1_keys[2] && (drive_held & ctr_button_mask(controls_.accelerate)) != 0u) {
                next[hints_.p1_keys[2]] = true;
            }
            if (hints_.p1_keys[3] && (drive_held & ctr_button_mask(controls_.brake)) != 0u) {
                next[hints_.p1_keys[3]] = true;
            }
            if (hints_.p1_keys[6] && (drive_held & ctr_button_mask(controls_.turbo)) != 0u) {
                next[hints_.p1_keys[6]] = true;
            }
            if (hints_.p1_keys[7] && (drive_held & ctr_button_mask(controls_.rear_view)) != 0u) {
                next[hints_.p1_keys[7]] = true;
            }
        }
    }

    for (unsigned code = 1; code < next.size(); ++code) {
        if (injected_tap_state_[code] == 1) {
            // Keep injected press held across steps==0 frames until Engine consumes it.
            next[code] = true;
        } else if (injected_tap_state_[code] == 2) {
            // Engine already consumed the press on the previous tick; allow normal release now.
            injected_tap_state_[code] = 0;
        }
    }

    for (unsigned code = 1; code < next.size(); ++code) {
        if (held_keys_[code] != next[code]) {
            sync_key(static_cast<rd::u8>(code), next[code]);
        }
    }
}

bool CtrInput::pop_key_event(rd::hal::KeyEvent& out) {
    if (events_.empty()) return false;
    out = events_.front();
    events_.pop_front();
    if (out.pressed && injected_tap_state_[out.pc_scancode] == 1) {
        injected_tap_state_[out.pc_scancode] = 2;
    }
    return true;
}

rd::hal::AnalogAxes CtrInput::axes(rd::u32 device_index) const noexcept {
    if (device_index != 0) return {};

    rd::f32 steer = rescale_cpad(cpad_x_);
    const bool dpad_l = (held_buttons_ & KEY_DLEFT) != 0;
    const bool dpad_r = (held_buttons_ & KEY_DRIGHT) != 0;
    if (dpad_l != dpad_r) steer = dpad_l ? -1.0f : 1.0f;

    const bool driving = !hints_.remap_capture && hints_.in_race && !hints_.confirm_prompt &&
                         !hints_.results_advance;
    if (!driving) {
        return rd::hal::AnalogAxes{steer, 0.0f, 0.0f, 0u, true};
    }

    const ::u32 drive_held =
        (held_buttons_ & KEY_SELECT) ? (held_buttons_ & ~(KEY_L | KEY_R | KEY_X)) : held_buttons_;
    const bool gas = (drive_held & ctr_button_mask(controls_.accelerate)) != 0u;
    const bool brake = (drive_held & ctr_button_mask(controls_.brake)) != 0u;
    const rd::u32 turbo = (drive_held & ctr_button_mask(controls_.turbo)) ? 1u : 0u;
    const rd::u32 rear = (drive_held & ctr_button_mask(controls_.rear_view)) ? 2u : 0u;

    return rd::hal::AnalogAxes{steer, gas ? 1.0f : 0.0f, brake ? 1.0f : 0.0f, turbo | rear, true};
}

} // namespace rd::ctr
