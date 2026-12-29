#include "app/race_pacing.hpp"
#include "backend/ctr_backend.hpp"
#include "backend/ctr_bottom_ui.hpp"
#include "race/race_display.h"

#include <3ds.h>
#include <rd/core/engine.hpp>
#include <rd/enhanced/enhanced_clock.hpp>

#include <cassert>
#include <cmath>
#include <cstring>
#include <memory>

namespace {

void sample(rd::ctr::CtrInput& input, unsigned buttons, unsigned pressed = 0) {
    held = buttons;
    down = pressed;
    input.sample_frame();
}

void test_prompt(int language, int prompt, unsigned button) {
    rd::ctr::CtrInput input;
    rd::input::InputState state;
    rd::ctr::CtrUiHints hints{};
    hints.in_race = prompt == 0; // Enter Play Again while accelerating.
    input.set_ui_hints(hints);
    sample(input, button, button);
    state.poll(input, 20);

    hints.in_race = false;
    hints.confirm_prompt = true;
    hints.confirm_yes_scan = rd::ctr::confirm_scan(language);
    input.set_ui_hints(hints);
    sample(input, button);
    state.poll(input, 40);
    auto confirm = [&] {
        uint8_t keys[256]{};
        for (int code : {21, 36, 31, 24, 49}) keys[code] = state.key(code).held;
        RdConfirmation answer{};
        answer.last = 28;
        answer.pending = 1;
        answer.prompt = prompt;
        answer.language = language;
        answer.credits = 3;
        rd_confirmation(&answer, keys);
        return answer;
    };
    const auto held_answer = confirm();
    assert(!held_answer.exit_flag && !held_answer.request && !held_answer.limit);
    assert(held_answer.credits == 3 && held_answer.prompt == prompt);
    sample(input, 0);
    state.poll(input, 60);
    sample(input, button, button);
    state.poll(input, 80);
    const auto answer = confirm();
    if (button == KEY_B) {
        assert(state.key(49).held && answer.credits == 3 && answer.prompt == 0);
        hints.confirm_prompt = false;
        input.set_ui_hints(hints);
        sample(input, button);
        assert(!input.is_key_held(1)); // Do not also unpause on No.
    } else if (prompt == 2) {
        assert(answer.credits == 2 && answer.request == 1);
    } else if (prompt == 1) {
        assert(answer.exit_flag == 1);
    } else {
        assert(answer.request == 1 && answer.limit);
    }
}

void test_keyboard(bool accept) {
    auto ctx = std::make_unique<rd::EngineContext>();
    auto& menu = ctx->menu;
    menu.active_page = 12;
    menu.selected_item = 0;
    menu.control_delay = 0;
    rd::ctr::CtrInput input;
    sample(input, KEY_A, KEY_A);
    ctx->input.poll(input, 20);
    menu.process_controls(ctx->input);
    assert(menu.editing_name && input.is_key_held(28));
    std::strcpy(menu.draft_name.data(), "TEST123");
    input.inject_key_tap(accept ? 28 : 1);
    sample(input, 0);
    ctx->input.poll(input, 40);
    menu.process_controls(ctx->input);
    assert(!menu.editing_name);
    assert((std::strcmp(menu.saved_settings().player1_custom_name.data(), "TEST123") == 0) == accept);
    sample(input, 0);
    ctx->input.poll(input, 60);
    assert(!ctx->input.key(1).held && !ctx->input.key(28).held);
}

void test_touch() {
    rd::ctr::CtrInput input;
    rd::input::InputState state;
    sample(input, 0);
    const auto first_scan = scans;
    held = down = KEY_TOUCH;
    state.poll(input, 20);
    state.poll(input, 48);
    assert(scans == first_scan && !input.touch_down());
    input.sample_frame();
    assert(input.touch_down() && input.touch_x() == 20 && input.touch_y() == 90);
    sample(input, KEY_TOUCH);
    assert(!input.touch_down() && input.touch_held());
}

void test_pacing(unsigned periods) {
    using rd::ctr::RacePacing;
    rd::enhanced::EnhancedClock clock;
    RacePacing pacing;
    rd::u32 counter = 0xffffff00; // Include counter wrap.
    rd::u64 elapsed = 0;
    rd::u64 last_ui = 0;
    double queued = 0;
    for (int i = 0; i < 600; ++i) {
        const unsigned delta = i == 0 ? 1 : (periods ? periods : (1 + i % 2));
        counter += delta;
        const auto ns = pacing.elapsed_ns(counter);
        elapsed += delta * RacePacing::vblank_ns;
        const int steps = clock.accumulate_race_ns(ns);
        assert(steps >= 0 && steps <= 2);
        for (int j = 0; j < steps; ++j) clock.advance_one_race_step();
        assert(elapsed - clock.monotonic_ns() < clock.kRaceStepNs);
        const auto ms = elapsed / 1'000'000;
        if (RacePacing::refresh_ui(steps, false, true, ms - last_ui)) last_ui = ms;
        assert(ms - last_ui < 250);
        if (i != 0) queued -= ns * 22050.0 / (512.0 * 1e9);
        assert(queued >= 0);
        const auto missing = RacePacing::target_blocks - static_cast<std::size_t>(std::ceil(queued));
        queued += std::min(missing, RacePacing::refill_limit);
    }
    pacing.reset();
    assert(pacing.elapsed_ns(counter + 1000) == RacePacing::vblank_ns);
    assert(pacing.elapsed_ns(counter + 2000) == 3 * RacePacing::vblank_ns);
    assert(RacePacing::refresh_ui(2, false, false, 1000));
    assert(RacePacing::refresh_ui(2, true, false, 0));
}

} // namespace

int main() {
    for (int lang = 0; lang < 6; ++lang) {
        for (int prompt : {0, 1, 2}) {
            test_prompt(lang, prompt, KEY_A);
            test_prompt(lang, prompt, KEY_B);
        }
    }
    test_keyboard(true);
    test_keyboard(false);
    test_touch();
    for (unsigned periods : {0u, 1u, 2u, 3u}) test_pacing(periods);
    rd::ctr::BottomUiTelemetry t{};
    for (int rank : {0, 1, 2, 8}) {
        t.rank = rank;
        assert(t.position() == std::max(1, rank));
    }
}
