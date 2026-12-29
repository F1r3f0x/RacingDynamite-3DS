#pragma once

#include "backend/ctr_backend.hpp"

#include <rd/core/context.hpp>
#include <rd/core/gfx/menu_widgets.h>

#include <algorithm>

namespace rd::ctr {

// Same order as Menu_UpdateCheatCodes and MenuState::codes.
inline void toggle_cheat(MenuState& menu, CtrInput& input, std::size_t index) {
    constexpr std::size_t all_tracks = 1, all_cars = 2;
    if (index >= menu.codes.size()) return;
    menu.codes[index] ^= 1u;
    menu.idle_time = 0;
    menu.motion.redraw = 1;

    // The core reapplies active unlocks on each menu key, but leaves the
    // expanded limits behind when a code is switched off.
    if (index == all_tracks && menu.codes[all_tracks]) {
        // On Track Select, poll the new limit immediately. F1 is unbound
        // on this page, so the cursor stays put.
        if (menu.active_page == 15) input.inject_key_tap(0x3b);
        return;
    }
    if (index != all_tracks && index != all_cars) return;

    // Car selectors store slots in a filtered list. Keep the same models
    // across list changes where possible, including for the second player.
    auto old_map = menu.car_map;
    i32 slots[] = {menu.values[17][0], menu.values[16][0]};
    const auto& saved = menu.saved_settings();
    // Before language confirmation the profile has slots but no car map.
    if (!menu.available_cars)
        rd_menu_cars(saved.menu_setting_player_count, saved.menu_setting_player_mode, old_map.data(), slots);
    if (index == all_tracks) {
        auto progress = saved;
        progress.difficulty_tier = std::min(menu.values[9][0], i32(saved.menu_setting_player_count));
        menu.sync_unlocks(progress);
        menu.motion.track_dirty = 1;
        if (menu.active_page == 15 && menu.selected_item >= menu.course_count()) {
            menu.selected_item = menu.previous_selection = menu.selections[15] = 0;
            menu.motion.track = menu.preview_slot = 0;
        }
    }

    i32 selected[2]{};
    // Tier 4 generates the full identity map without changing earned progress.
    menu.available_cars = rd_menu_cars(menu.codes[all_cars] ? 4 : saved.menu_setting_player_count,
                                       saved.menu_setting_player_mode, menu.car_map.data(), selected);
    const auto end = menu.car_map.begin() + menu.available_cars;
    for (int player = 0; player < 2; ++player) {
        const auto model = old_map[slots[player]];
        const auto found = std::find(menu.car_map.begin(), end, model);
        menu.values[17 - player][0] = found == end ? 0 : i32(found - menu.car_map.begin());
    }
    menu.motion.car_dirty = 1;
    if (menu.active_page == 16 || menu.active_page == 17) menu.motion.car = 0;
}

// SKUNK and STRINGS have menu flags but no race consumers in rd_core.
// Lisa and PICA share per-car streams. Never change the shared model or
// set crushed_ticks, which would also affect steering and collisions.
inline void apply_vehicle_cheats(EngineContext& ctx) {
    const bool wheels_only = ctx.menu.codes[4] != 0;
    const bool flat_opponents = ctx.menu.codes[6] != 0;
    if (!wheels_only && !flat_opponents) return;
    auto& w = ctx.world;
    auto hide = [&](std::size_t stream) {
        // Packed meshes start with two little-endian words (vertices, faces).
        auto& mesh = w.scene.streams[stream];
        if (mesh.size() >= 8) std::fill_n(mesh.begin() + 4, 4, 0);
    };
    auto flatten = [&](std::size_t stream, const formats::MshSubmesh& model) {
        auto mesh = std::span(w.scene.streams[stream]);
        if (mesh.size() < 8 + 12 * model.vertices.size()) return;
        for (std::size_t i = 0; i < model.vertices.size(); ++i)
            BinaryWriter(mesh.subspan(8 + 12 * i + 4)).write_i32_le(model.vertices[i].y / 5);
    };
    const std::size_t local_players = w.settings.game_splitscreen ? 2 : 1;
    for (std::size_t i = 0; i < w.scene.vehicles.size(); ++i) {
        const auto& car = w.scene.vehicles[i];
        const bool flat = flat_opponents && i >= local_players && !car.crushed;
        if (wheels_only) hide(car.body_stream);
        if ((wheels_only || flat) && car.projection.object) hide(car.projection_stream);
        if (!flat) continue;
        const auto& model = w.models[w.players[i].car_model_id];
        if (!wheels_only) flatten(car.body_stream, model.body);
        for (std::size_t j = 0; j < car.wheel_streams.size(); ++j)
            flatten(car.wheel_streams[j], model.wheels[j].mesh);
    }
}

} // namespace rd::ctr
