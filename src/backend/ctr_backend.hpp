#ifndef RD_CTR_BACKEND_HPP
#define RD_CTR_BACKEND_HPP

#include "backend/ctr_controls.hpp"

#include <rd/core/hal/audio.hpp>
#include <rd/core/hal/clock.hpp>
#include <rd/core/hal/game_time.h>
#include <rd/core/hal/input.hpp>
#include <rd/core/types.hpp>

#include <array>
#include <deque>

namespace rd::ctr {

constexpr rd::u8 confirm_scan(rd::u32 language) noexcept {
    constexpr rd::u8 scans[] = {21, 36, 31, 31, 36, 24}; // Y, J, S, S, J, O
    return scans[language < 6 ? language : 5];
}

struct CtrUiHints {
    bool in_race = false;
    bool results_advance = false;
    bool confirm_prompt = false;
    bool remap_capture = false;
    bool keyboard_mode = false;
    rd::u8 confirm_yes_scan = 21; // EN=21(Y), DE/SE=36(J), ES/IT=31(S), FR=24(O)
    std::array<rd::u8, 8> p1_keys{};
};

class CtrClock final : public rd::hal::IClock {
  public:
    CtrClock();

    void set_active(bool active) noexcept { active_ = active; }
    // Advance the simulation clock by real elapsed time clamped to max_step_ms
    // so track loads or slow frames never trigger a physics catch-up spiral.
    void begin_frame(rd::u32 max_step_ms = 50) noexcept;
    rd::u64 real_ms() const noexcept;
    rd::u64 monotonic_ms() const noexcept override { return sim_ms_; }
    rd::u64 monotonic_ns() const noexcept override;

  private:
    rd::u64 start_tick_ = 0;
    rd::u64 last_real_ms_ = 0;
    rd::u64 sim_ms_ = 0;
    bool active_ = true;
};

class CtrInput final : public rd::hal::IInputSource {
  public:
    void set_ui_hints(CtrUiHints hints) noexcept;
    void set_controls(const CtrControlMap& map) noexcept { controls_ = map; }
    const CtrControlMap& controls() const noexcept { return controls_; }
    bool consume_remapped_button(CtrButton& out) noexcept {
        if (!has_remapped_btn_) return false;
        out = remapped_btn_;
        has_remapped_btn_ = false;
        return true;
    }
    void set_scripted_input(bool enabled, rd::u32 held_buttons = 0, rd::u32 down_buttons = 0,
                            rd::i16 cpad_x = 0, rd::i16 cpad_y = 0) noexcept {
        scripted_enabled_ = enabled;
        scripted_held_ = held_buttons;
        scripted_down_ = down_buttons;
        scripted_cpad_x_ = cpad_x;
        scripted_cpad_y_ = cpad_y;
    }

    // The outer loop samples once, even on a frame without a simulation tick.
    // Engine polls consume that snapshot and must never clear a new HID edge.
    void sample_frame();
    void poll() override {}
    bool pop_key_event(rd::hal::KeyEvent& out) override;
    bool is_key_held(rd::u8 pc_scancode) const noexcept override { return held_keys_[pc_scancode]; }
    rd::hal::AnalogAxes axes(rd::u32 device_index) const noexcept override;
    bool quit_requested() const noexcept override { return quit_; }
    void request_quit() noexcept { quit_ = true; }
    void inject_key_tap(rd::u8 pc_scancode);

    bool touch_down() const noexcept { return touch_down_; }
    bool touch_held() const noexcept { return touch_held_; }
    rd::u16 touch_x() const noexcept { return touch_x_; }
    rd::u16 touch_y() const noexcept { return touch_y_; }

    bool consume_aspect_toggle() noexcept {
        const bool v = aspect_toggle_;
        aspect_toggle_ = false;
        return v;
    }
    bool consume_filter_toggle() noexcept {
        const bool v = filter_toggle_;
        filter_toggle_ = false;
        return v;
    }
    bool consume_screenshot_request() noexcept {
        const bool v = screenshot_requested_;
        screenshot_requested_ = false;
        return v;
    }

  private:
    void sync_key(rd::u8 code, bool down);

    CtrUiHints hints_{};
    CtrControlMap controls_{};
    bool has_remapped_btn_ = false;
    CtrButton remapped_btn_ = CtrButton::a;
    bool scripted_enabled_ = false;
    rd::u32 scripted_held_ = 0;
    rd::u32 scripted_down_ = 0;
    rd::i16 scripted_cpad_x_ = 0;
    rd::i16 scripted_cpad_y_ = 0;
    rd::u32 held_buttons_ = 0;
    rd::u32 blocked_ui_buttons_ = 0;
    rd::i16 cpad_x_ = 0;
    rd::i16 cpad_y_ = 0;
    bool touch_down_ = false;
    bool touch_held_ = false;
    rd::u16 touch_x_ = 0;
    rd::u16 touch_y_ = 0;
    bool quit_ = false;
    bool aspect_toggle_ = false;
    bool filter_toggle_ = false;
    bool screenshot_requested_ = false;
    std::array<bool, 256> held_keys_{};
    std::array<rd::u8, 256> injected_tap_state_{}; // 0=none, 1=press queued, 2=consumed (release next poll)
    std::deque<rd::hal::KeyEvent> events_;
};

class NullCdAudio final : public rd::hal::ICdAudio {
  public:
    bool media_present() const noexcept override { return false; }
    rd::i32 track_count() const noexcept override { return 0; }
    rd::i32 total_length_frames() const noexcept override { return 0; }
    bool query_track(rd::i32, rd::hal::CdTrackInfo&) const noexcept override { return false; }
    rd::i32 current_frame() const noexcept override { return 0; }
    rd::i32 current_track() const noexcept override { return 0; }
    bool is_playing() const noexcept override { return false; }
    bool set_audio_enabled(bool) override { return true; }
    bool seek_frame(rd::i32) override { return false; }
    bool play_range(rd::i32, rd::i32) override { return false; }
    bool resume() override { return false; }
    void mix_into(std::span<rd::i16>, rd::u32) override {}
    void stop() override {}
};

} // namespace rd::ctr

#endif // RD_CTR_BACKEND_HPP
