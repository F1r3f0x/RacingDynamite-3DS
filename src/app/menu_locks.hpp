#pragma once

#include <rd/core/context.hpp>

namespace rd::ctr {

inline constexpr rd::u32 kPicaLockedGraphicsMask =
    (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3);
inline constexpr rd::u32 kLockedMultiplayerMask = (1u << 0); // Splitscreen
inline constexpr rd::u32 kLockedOptionsMask = (1u << 4);     // Player 2 Options

inline void enforce_3ds_menu_locks(rd::EngineContext& ctx, bool pica_enabled) noexcept {
    auto& m = ctx.menu;
    m.locked_graphics_mask = pica_enabled ? kPicaLockedGraphicsMask : 0u;
    m.locked_rows_mask[20] = kLockedMultiplayerMask;
    m.locked_rows_mask[22] = kLockedOptionsMask;

    // 2-player split-screen is disabled on 3DS.
    if (ctx.game.in_race == 0) {
        ctx.world.settings.game_splitscreen = 0;
    }

    if (pica_enabled) {
        m.values[10][0] = 0; // Resolution: 320x200
        m.values[10][1] = 3; // Screen Size: Full (screen_size = 3 - values[10][1])
        m.values[10][2] = 0; // Mipmap: Off (PICA200 always uploads mip 0)
        m.values[10][3] = 1; // Persp. Correction: On (always hardware perspective-correct)
        ctx.world.settings.resolution_mode = 0;
        ctx.world.settings.screen_size = 0;
        ctx.world.settings.mipmapping_enabled = 0;
        ctx.world.settings.perspective_detail = 1;
    }

    auto clamp_page = [&](rd::i32 page, rd::i32 rows, rd::u32 locked) {
        if (m.active_page != page || !locked) return;
        const rd::u32 enabled = ((1u << rows) - 1u) & ~locked;
        if (enabled && !(enabled & (1u << m.selected_item))) {
            for (rd::i32 r = 0; r < rows; ++r) {
                if (enabled & (1u << r)) {
                    m.selected_item = m.previous_selection = m.selections[page] = r;
                    m.motion.redraw = 1;
                    break;
                }
            }
        }
    };
    clamp_page(10, 6, m.locked_rows(10));
    clamp_page(20, 2, m.locked_rows(20));
    clamp_page(22, 7, m.locked_rows(22));
}

} // namespace rd::ctr
