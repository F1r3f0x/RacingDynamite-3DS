#include "app/cheats.hpp"
#include "app/menu_locks.hpp"
#include "app/race_best_lap.hpp"
#include "app/race_pacing.hpp"
#include "app/results_board.hpp"
#include "backend/ctr_backend.hpp"
#include "backend/ctr_bottom_ui.hpp"
#include "backend/ctr_gpu_wait.hpp"
#include "backend/ctr_race_pica.hpp"
#include "race/race_display.h"

#include <3ds.h>
#include <rd/core/engine.hpp>
#include <rd/enhanced/enhanced_clock.hpp>

#include <algorithm>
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

void test_menu_cheats() {
    auto ctx = std::make_unique<rd::EngineContext>();
    rd::ctr::CtrInput input;
    auto& menu = ctx->menu;
    menu.active_page = 23;
    auto earned = menu.saved_settings();
    earned.menu_setting_player_count = 1;
    menu.sync_unlocks(earned);
    assert(menu.course_count() == 6 && menu.available_cars == 8);
    menu.values[16][0] = 6;
    const int second_car = menu.car_map[6];

    for (std::size_t i = 0; i < menu.codes.size(); ++i) {
        rd::ctr::toggle_cheat(menu, input, i);
        assert(menu.codes[i] == 1);
    }
    // A real menu key polls the core's active codes and applies the widget limits.
    sample(input, KEY_DDOWN, KEY_DDOWN);
    ctx->input.poll(input, 20);
    menu.process_controls(ctx->input);
    assert(menu.course_count() == 7 && menu.available_cars == 11);
    for (int i = 0; i < 11; ++i) assert(menu.car_map[i] == i);
    assert(menu.values[16][0] == second_car);

    menu.active_page = 15;
    menu.selected_item = menu.selections[15] = 6;
    menu.values[9][0] = 3;
    menu.values[17][0] = 10;
    rd::MenuState restored;
    assert(restored.load_settings(menu.export_settings()));
    assert(restored.course_count() == 6 && restored.values[9][0] == 1);
    assert(restored.codes == decltype(menu.codes){});

    rd::ctr::toggle_cheat(menu, input, 1);
    assert(menu.course_count() == 6 && menu.available_cars == 11);
    assert(menu.selected_item < 6 && menu.selections[15] < 6 && menu.values[9][0] == 1);
    assert(menu.values[17][0] == 10);
    for (std::size_t i = 0; i < menu.codes.size(); ++i) {
        if (i != 1) rd::ctr::toggle_cheat(menu, input, i);
        assert(menu.codes[i] == 0);
    }
    assert(menu.available_cars == 8 && menu.values[17][0] < 8 && menu.values[16][0] == 6);
    assert(menu.saved_settings().menu_setting_player_count == 1);

    assert(restored.load_settings(menu.export_settings()) && !restored.available_cars);
    rd::ctr::toggle_cheat(restored, input, 2);
    assert(restored.values[16][0] == second_car);
    rd::ctr::toggle_cheat(restored, input, 2);
    assert(restored.values[16][0] == 6);

    // Unlock from Track Select itself, without moving the cursor.
    sample(input, 0);
    menu.selected_item = 3;
    rd::ctr::toggle_cheat(menu, input, 1);
    ctx->input.poll(input, 40);
    menu.process_controls(ctx->input);
    assert(menu.course_count() == 7 && menu.selected_item == 3 && !menu.pending_callback);
}

void test_vehicle_cheats() {
    auto ctx = std::make_unique<rd::EngineContext>();
    auto& w = ctx->world;
    // Four cars share one source model, each with independent packed draw streams.
    auto& model = w.models[0];
    model.body.vertices = {{0, -50, 0}, {10, 0, 0}, {0, 0, 10}};
    for (auto& wheel : model.wheels) wheel.mesh = model.body;
    std::vector<rd::u8> mesh(8 + 3 * 12 + 20);
    rd::BinaryWriter out(mesh);
    for (int word : {3, 1, 0, -50, 0, 10, 0, 0, 0, 0, 10, 20, 0, 1, 2, 40})
        assert(out.write_i32_le(word));
    auto& cars = w.scene.vehicles;
    auto& streams = w.scene.streams;
    cars.resize(4);
    w.players.resize(4);
    w.racers.resize(4);
    for (auto& car : cars) {
        car.body_stream = streams.size();
        streams.push_back(mesh);
        for (auto& wheel : car.wheel_streams) {
            wheel = streams.size();
            streams.push_back(mesh);
        }
    }
    auto read = [&](std::size_t stream, std::size_t offset) {
        rd::BinaryReader in(streams.at(stream));
        rd::i32 value;
        assert(in.seek(offset) && in.read_i32_le(value));
        return value;
    };
    w.settings.game_splitscreen = 1;
    cars[3].crushed = true;
    ctx->menu.codes[6] = 1;
    rd::ctr::apply_vehicle_cheats(*ctx);
    rd::ctr::apply_vehicle_cheats(*ctx);
    for (std::size_t i = 0; i < cars.size(); ++i) {
        const int height = i == 2 ? -10 : -50;
        assert(read(cars[i].body_stream, 12) == height);
        for (auto wheel : cars[i].wheel_streams) assert(read(wheel, 12) == height);
    }
    assert(model.body.vertices[0].y == -50);
    ctx->menu.codes[4] = 1;
    rd::ctr::apply_vehicle_cheats(*ctx);
    for (const auto& car : cars) {
        assert(read(car.body_stream, 4) == 0);
        for (auto wheel : car.wheel_streams) assert(read(wheel, 4) == 1);
    }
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

void test_results_board() {
    using Cache = rd::ctr::ResultsBoardCache;
    using Pass = Cache::Pass;
    Cache cache;
    auto ctx = std::make_unique<rd::EngineContext>();
    auto& w = ctx->world;
    auto& r = w.results;
    auto& pixels = ctx->primary_surface.pixels;
    ctx->services.skip_software_race_render = true;
    ctx->primary_surface.resize(320, 200);
    w.settings.screen_size = 0;
    w.raster.view_count = 1;
    w.raster.result_layer.assign(320 * 480, 33);
    std::vector<rd::u8> lut(65536);
    for (unsigned i = 0; i < lut.size(); ++i) lut[i] = i >> 8;
    ctx->renderer_2d.set_render_lookup(lut.data());
    w.players.resize(2);
    w.racers.resize(2);
    w.racers[0].has_quit_or_finished = 1;
    w.racers[0].finish_position = 1;
    r.page = 1;

    auto step = [&](Pass expected, bool ok = true) {
        const int page = r.page;
        for (int view = 0; view < w.raster.view_count; ++view) {
            assert(r.page == page);
            cache.on_viewport(*ctx, view);
        }
        const bool hit = expected == Pass::reveal || expected == Pass::reuse;
        assert(r.page == (hit ? 0 : page));
        assert(cache.finish_tick(*ctx, ok) == (ok ? expected : Pass::bypass));
        assert(r.page == page);
    };
    auto check_reveal = [&](unsigned mask, int position) {
        std::vector<rd::u8> expected(320 * 200);
        rd_results_blit(w.raster.result_layer.data(), expected.data(), lut.data(), 320, 200,
                        r.page, w.settings.game_mode, mask, position, r.reveal_width);
        step(Pass::reveal);
        assert(pixels == expected);
    };
    step(Pass::rebuild);
    w.racers[1].race_time_snapshot += 1;
    w.racers[1].finish_position = 2;
    r.cycle_camera();
    r.reveal_width = 150;
    check_reveal(1, 0);
    const auto first = pixels;
    step(Pass::reuse);
    assert(pixels == first);
    w.racers[1].has_quit_or_finished = 1;
    w.racers[1].finish_position = 2;
    step(Pass::rebuild);
    r.revealed = 1;
    check_reveal(3, 1);
    assert(pixels != first);
    w.racers[1].race_time_snapshot += 1;
    step(Pass::rebuild);
    w.players[0].driver_name[0] = 'A';
    step(Pass::rebuild);
    w.settings.language_id = 2;
    step(Pass::rebuild);
    r.page = 3;
    step(Pass::rebuild);
    r.page = 5;
    step(Pass::rebuild);
    ++r.scores[0];
    step(Pass::rebuild);
    w.raster.view_count = 2;
    step(Pass::reuse, false);
    step(Pass::rebuild);
    w.timing.merged_view = true;
    w.raster.view_count = 1;
    step(Pass::rebuild);
    r.visible = false;
    step(Pass::bypass);
    r.visible = true;
    step(Pass::rebuild);
    ctx->platform.race_paused = 1;
    step(Pass::bypass);
    ctx->platform.race_paused = 0;
    r.page = 7;
    step(Pass::bypass);
    r.page = 1;
    w.settings.game_mode = 3;
    step(Pass::rebuild);
    r.revealed = 4;
    check_reveal(3, 1);
    w.settings.game_mode = 1;
    w.racers.resize(1);
    w.replay.opponent.records.resize(1);
    w.replay.opponent.centiseconds = 800;
    r.revealed = 1;
    w.timing.seconds = 7;
    step(Pass::rebuild);
    w.timing.seconds = 8;
    check_reveal(3, 1);
    r.exit = rd::RaceWorldState::Results::quit;
    step(Pass::bypass);
}

void test_race_best_lap() {
    auto ctx = std::make_unique<rd::EngineContext>();
    ctx->game.in_race = 1;
    auto& w = ctx->world;
    w.track.sequence.resize(4);
    w.racers.resize(2);
    w.wheel_surfaces.resize(2);
    w.timing.track_best = 20.0;
    w.racers[1].lap_best = 25.0;
    auto& player = w.racers[0];
    rd::ctr::RaceBestLap best;
    auto cross = [&](double seconds) {
        player.lap_gate = 3;
        player.last_wheel_section = 3;
        player.lap_elapsed = seconds;
        for (auto& wheel : w.wheel_surfaces[0]) wheel.hit.section = 0;
        w.update_lap(0, player.lap_start + seconds);
        best.update(*ctx);
    };

    best.update(*ctx);
    assert(best.seconds == 0.0);
    cross(42.5);
    assert(best.seconds == 42.5);
    player.lap_elapsed = 10.0;
    best.update(*ctx);
    assert(best.seconds == 42.5);
    cross(45.0);
    assert(best.seconds == 42.5);
    cross(41.0);
    assert(best.seconds == 41.0);

    player = {};
    best.update(*ctx);
    assert(best.seconds == 0.0);
    w.settings.game_mode = 3; // Pursuit can outlast the three stored splits.
    for (double time : {49.0, 48.0, 47.0, 46.0, 48.0}) cross(time);
    assert(best.seconds == 46.0);
    ctx->game.in_race = 0;
    best.update(*ctx);
    assert(best.seconds == 0.0);
}

void test_gpu_waits() {
    using namespace rd::ctr;
    // A busy queue wins even if the CPU was late too. Keep the threshold strict.
    assert(classify_guard(false, false, 0.0f) == TearGuard::busy);
    assert(classify_guard(false, true, 20.0f) == TearGuard::busy);
    assert(classify_guard(true, false, 20.0f) == TearGuard::none);
    assert(classify_guard(true, true, 14.5f) == TearGuard::none);
    assert(classify_guard(true, true, 14.51f) == TearGuard::late);

    GpuWaitWindow w{};
    const GpuScene debug{BottomPass::redraw, true, 5100, 83, 47, 120, 2};
    w.record({false, TearGuard::none, 6.1f, 100}, {}, 19.0, BottomPass::redraw, 0, 1, 1, "Race", "Debug");
    w.record({true, TearGuard::busy, 16.2f, 0, 75, 200, 33},
             debug, 33.5, BottomPass::skip, 8, 3, 2, "Race", "SwapUI");
    w.record({true, TearGuard::late, 17.5f, 0, 0, 220}, {}, 25.0, BottomPass::patch, 7, 2, 3, "Race", "Debug");
    w.record({true, TearGuard::none, 9.0f}, debug, 26.0, BottomPass::transfer, 4, 1, 3, "Paused", "Debug");
    assert(w.count == 4 && w.past_vblank == 3);
    assert(w.busy_guards == 1 && w.late_guards == 1 && w.guards_after_debug == 1);
    assert(w.debug_full == 1 && w.debug_patches == 1 && w.debug_copies == 1);
    assert(w.debug_over19 == 2 && w.debug_over25 == 1);
    assert(w.vblank_ticks == 100 && w.queue_ticks == 75 && w.guard_ticks == 420);
    assert(w.peak_ms == 33.5 && w.lap == 2 && w.sim_ms == 8 && w.build_ms == 3);
    assert(w.peak.guard == TearGuard::busy && w.peak.submit_ticks == 33);
    assert(w.peak.draw_ms == 16.2f && w.max_draw_ms == 17.5f);
    assert(w.previous.debug == BottomPass::redraw && w.previous.stereo && w.previous.candidates == 47);
    assert(w.debug == BottomPass::skip && !std::strcmp(w.tab, "SwapUI") && !std::strcmp(w.state, "Race"));
    w = {};
    w.record({}, debug, 16.7, BottomPass::skip, 0, 1, 3, "Race", "Debug");
    assert(w.count == 1 && !w.busy_guards && !w.late_guards && !w.debug_full);
    assert(w.previous.debug == BottomPass::redraw && w.peak_ms == 16.7 && w.guard_ticks == 0);
}

void test_front_wheel_steer() {
    auto rotate_replay = [](const std::array<double, 3>& v, double px, double pz, double deg) {
        const double rad = deg * 0.017453292519943334;
        const double c = std::cos(rad), s = std::sin(rad);
        const double x = v[0] - px, z = v[2] - pz;
        return std::array<double, 3>{x * c - z * s + px, v[1], z * c + x * s + pz};
    };
    auto transform = [](const float m[9], float bx, float by, float bz, const std::array<double, 3>& v) {
        return std::array<double, 3>{
            m[0] * v[0] + m[1] * v[1] + m[2] * v[2] + bx,
            m[3] * v[0] + m[4] * v[1] + m[5] * v[2] + by,
            m[6] * v[0] + m[7] * v[1] + m[8] * v[2] + bz,
        };
    };
    auto check_case = [&](const float base_m[9], float base_bx, float base_by, float base_bz,
                          const std::array<double, 3>& v, float px, float pz,
                          float baked_deg, float cur_deg) {
        const auto v_baked = rotate_replay(v, px, pz, baked_deg);
        const auto v_cur = rotate_replay(v, px, pz, cur_deg);
        const auto expected = transform(base_m, base_bx, base_by, base_bz, v_cur);

        float m[9]{};
        std::copy_n(base_m, 9, m);
        float bx = base_bx, by = base_by, bz = base_bz;
        rd::ctr::apply_front_wheel_steer(m, bx, by, bz, px, pz, cur_deg - baked_deg);
        const auto actual = transform(m, bx, by, bz, v_baked);
        for (int i = 0; i < 3; ++i) {
            assert(std::abs(actual[i] - expected[i]) < 1e-2);
        }
    };

    const float rot_m[9] = {
        0.80f, -0.20f, 0.56f,
        0.35f,  0.91f, -0.22f,
       -0.48f,  0.36f, 0.80f,
    };
    const float neg_y_m[9] = {
        rot_m[0], -rot_m[1], rot_m[2],
        rot_m[3], -rot_m[4], rot_m[5],
        rot_m[6], -rot_m[7], rot_m[8],
    };
    check_case(rot_m, 120.0f, -45.0f, 950.0f, {34.0, -18.0, 52.0}, 28.0f, 40.0f, 12.5f, -23.0f);
    // STRINGS-flattened vertex height (y / 5) and negated-Y matrix both match replay.cpp.
    check_case(neg_y_m, -80.0f, 12.0f, 1400.0f, {34.0, -3.0, 52.0}, 28.0f, 40.0f, 0.0f, 27.5f);
}

void test_3ds_menu_locks() {
    auto ctx = std::make_unique<rd::EngineContext>();
    ctx->world.settings.game_splitscreen = 1;
    ctx->menu.selections[20] = 0; // Splitscreen
    ctx->menu.selections[22] = 4; // Player 2 Options
    rd::ctr::enforce_3ds_menu_locks(*ctx, true);

    assert(ctx->world.settings.game_splitscreen == 0);
    assert(ctx->menu.locked_rows(10) == rd::ctr::kPicaLockedGraphicsMask);
    assert(ctx->menu.locked_rows(20) == rd::ctr::kLockedMultiplayerMask);
    assert(ctx->menu.locked_rows(22) == rd::ctr::kLockedOptionsMask);

    rd::ctr::CtrInput source;
    rd::input::InputState state;
    rd::u32 now = 0;
    auto tap = [&](::u32 btn) {
        source.set_scripted_input(true, btn, btn, 0, 0);
        source.sample_frame();
        state.poll(source, ++now);
        ctx->menu.process_controls(state, 0.0);
        source.set_scripted_input(true, 0, 0, 0, 0);
        source.sample_frame();
        state.poll(source, ++now);
        ctx->menu.process_controls(state, 0.0);
    };

    tap(KEY_A); // Language (24) -> Main (23)
    assert(ctx->menu.active_page == 23);

    // Multiplayer (20): Splitscreen auto-skips to Network and stays unreachable.
    tap(KEY_DDOWN);
    tap(KEY_A);
    assert(ctx->menu.active_page == 20 && ctx->menu.selected_item == 1);
    tap(KEY_DUP);
    assert(ctx->menu.active_page == 20 && ctx->menu.selected_item == 1);
    ctx->menu.selected_item = 0;
    ctx->menu.selections[20] = 0;
    tap(KEY_A);
    assert(ctx->menu.active_page == 20);
    rd::ctr::enforce_3ds_menu_locks(*ctx, true);
    assert(ctx->menu.selected_item == 1);
    tap(KEY_B);
    assert(ctx->menu.active_page == 23);

    // Options (22): Player 2 Options auto-skips on entry and navigation.
    tap(KEY_DDOWN);
    tap(KEY_A);
    assert(ctx->menu.active_page == 22 && ctx->menu.selected_item == 0);
    for (int i = 0; i < 3; ++i) tap(KEY_DDOWN);
    assert(ctx->menu.selected_item == 3);
    tap(KEY_DDOWN); // skips 4 -> 5
    assert(ctx->menu.selected_item == 5);
    tap(KEY_DUP); // skips 4 -> 3
    assert(ctx->menu.selected_item == 3);

    // Software fallback unlocks Graphics rows while keeping Splitscreen & Player 2 locked.
    rd::ctr::enforce_3ds_menu_locks(*ctx, false);
    assert(ctx->menu.locked_rows(10) == 0u);
    assert(ctx->menu.locked_rows(20) == rd::ctr::kLockedMultiplayerMask);
    assert(ctx->menu.locked_rows(22) == rd::ctr::kLockedOptionsMask);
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
    test_menu_cheats();
    test_vehicle_cheats();
    test_results_board();
    test_race_best_lap();
    test_gpu_waits();
    test_front_wheel_steer();
    test_3ds_menu_locks();
    for (unsigned periods : {0u, 1u, 2u, 3u}) test_pacing(periods);
    rd::ctr::BottomUiTelemetry t{};
    for (int rank : {0, 1, 2, 8}) {
        t.rank = rank;
        assert(t.position() == std::max(1, rank));
    }
}
