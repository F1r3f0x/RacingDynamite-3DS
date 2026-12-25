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
    if (!pc_scancode) return;
    events_.push_back(rd::hal::KeyEvent{pc_scancode, true});
    events_.push_back(rd::hal::KeyEvent{pc_scancode, false});
}

void CtrInput::poll() {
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

    const bool driving = hints_.in_race && !hints_.confirm_prompt && !hints_.results_advance;

    std::array<bool, 256> next{};
    if ((held & KEY_START) != 0) next[kScanEsc] = true;
    if (select_held && !(held & (KEY_L | KEY_R | KEY_X))) next[kScanTab] = true;

    if (!driving) {
        if ((held & KEY_UP) != 0) next[kScanUp] = true;
        if ((held & KEY_DOWN) != 0) next[kScanDown] = true;
        if ((held & KEY_LEFT) != 0) next[kScanLeft] = true;
        if ((held & KEY_RIGHT) != 0) next[kScanRight] = true;

        if ((held & KEY_A) != 0) {
            next[hints_.confirm_prompt ? hints_.confirm_yes_scan : kScanEnter] = true;
        }
        if ((held & KEY_B) != 0) {
            next[hints_.confirm_prompt ? kScanN : kScanEsc] = true;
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
    return true;
}

rd::hal::AnalogAxes CtrInput::axes(rd::u32 device_index) const noexcept {
    if (device_index != 0) return {};

    rd::f32 steer = rescale_cpad(cpad_x_);
    const bool dpad_l = (held_buttons_ & KEY_DLEFT) != 0;
    const bool dpad_r = (held_buttons_ & KEY_DRIGHT) != 0;
    if (dpad_l != dpad_r) steer = dpad_l ? -1.0f : 1.0f;

    const bool driving = hints_.in_race && !hints_.confirm_prompt && !hints_.results_advance;
    if (!driving) {
        return rd::hal::AnalogAxes{steer, 0.0f, 0.0f, 0u, true};
    }

    const bool gas = (held_buttons_ & (KEY_A | KEY_R | KEY_ZR)) != 0;
    const bool brake = (held_buttons_ & (KEY_B | KEY_L | KEY_ZL)) != 0;
    const rd::u32 turbo = (held_buttons_ & KEY_Y) ? 1u : 0u;
    const rd::u32 rear = (held_buttons_ & KEY_X) ? 2u : 0u;

    return rd::hal::AnalogAxes{steer, gas ? 1.0f : 0.0f, brake ? 1.0f : 0.0f, turbo | rear, true};
}

} // namespace rd::ctr
