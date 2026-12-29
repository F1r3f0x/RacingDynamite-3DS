#pragma once

#include <rd/core/context.hpp>
#include <rd/core/results_c.h>

#include <algorithm>
#include <array>
#include <utility>

namespace rd::ctr {

// The engine owns both buffers. result_layer contains the complete board and
// primary_surface holds the currently revealed rows. Neither contains the PICA scene.
class ResultsBoardCache {
  public:
    enum class Pass { bypass, rebuild, reveal, reuse };

    // Only act at the last viewport, after input, standings, records and camera
    // updates. A PICA HUD tick updates state but never writes indexed pixels.
    void on_viewport(EngineContext& ctx, std::size_t view) {
        auto& w = ctx.world;
        auto& r = w.results;
        if (view + 1 != std::size_t(w.raster.view_count)) return;
        const auto& surface = ctx.primary_surface;
        if ((r.page != 1 && r.page != 3 && r.page != 5) || !r.visible || w.results_fading() ||
            !ctx.services.skip_software_race_render || ctx.platform.race_paused || r.fade <= 0 ||
            w.settings.screen_size != 0 || surface.width != 320 || surface.height != 200 ||
            surface.pixels.size() != 320 * 200 || w.racers.empty() || w.racers.size() > 6 ||
            w.players.size() < w.racers.size()) {
            return;
        }

        Key key{};
        key.page = r.page;
        key.mode = w.settings.game_mode;
        key.network = w.settings.multiplayer_mode;
        key.language = w.settings.language_id;
        // Merging split views clears the surface even if its address is unchanged.
        key.merged = w.timing.merged_view;
        key.last_track = w.last_track();
        key.qualified = r.page == 5 && w.qualified();
        key.slots = w.racers.size();
        key.atlas = w.raster.result_sprites.get();
        key.fonts = w.hud_fonts;
        unsigned mask = 0;
        for (std::size_t i = 0; i < w.racers.size(); ++i) {
            const auto& car = w.racers[i];
            auto& row = key.rows[i];
            row.name = w.players[i].driver_name;
            row.car = w.players[i].car_model_id;
            row.finished = car.has_quit_or_finished != 0 && car.finish_position > 0;
            if (r.page == 5) row.score = r.scores[i];
            if (row.finished || r.page == 5) row.place = car.finish_position;
            if (!row.finished) continue;
            if (row.place > 6) return;
            // Non-finishers' clocks keep advancing behind the overlay.
            if (r.page == 1) row.seconds = car.race_time_snapshot;
            mask |= 1u << (row.place - 1);
        }
        const auto& ghost = w.replay.opponent;
        key.rival = w.racers.size() == 1 && !ghost.records.empty();
        if (key.rival) {
            key.ghost_name = ghost.name;
            key.ghost_time = ghost.centiseconds;
            if (mask && r.page != 5) mask = 3;
            mask &= rd_ghost_rows(ghost.centiseconds, w.timing.seconds);
        }
        const Reveal next{mask, key.mode == 3 ? 5 - r.revealed : r.revealed, r.reveal_width};
        if (layer_ && layer_ == w.raster.result_layer.data() &&
            w.raster.result_layer.size() == 320 * 480 && pixels_ == surface.pixels.data() &&
            lookup_ == ctx.renderer_2d.render_lookup() && key == key_) {
            pass_ = next == reveal_ ? Pass::reuse : Pass::reveal;
            // Suppress only render_race_frame's final clear + draw_results.
            // Restore the page before interpolation, input or another tick.
            r.page = 0;
        } else {
            key_ = key;
            pass_ = Pass::rebuild;
        }
        reveal_ = next;
    }

    // Pair with every PICA engine.tick(), even on failure or a two-step frame.
    Pass finish_tick(EngineContext& ctx, bool ok) {
        const Pass pass = std::exchange(pass_, Pass::bypass);
        auto& w = ctx.world;
        if (pass == Pass::reveal || pass == Pass::reuse) w.results.page = key_.page;
        if (!ok || pass == Pass::bypass) {
            layer_ = nullptr;
            return Pass::bypass;
        }
        auto& surface = ctx.primary_surface;
        if (pass == Pass::rebuild) {
            // draw_results restores the identity panel lookup for PICA overlays.
            lookup_ = ctx.renderer_2d.render_lookup();
            pixels_ = surface.pixels.data();
            layer_ = lookup_ ? w.raster.result_layer.data() : nullptr;
        } else if (pass == Pass::reveal) {
            std::fill(surface.pixels.begin(), surface.pixels.end(), 0);
            rd_results_blit(layer_, surface.pixels.data(), lookup_, surface.width, surface.height,
                            key_.page, key_.mode, reveal_.mask, reveal_.position, reveal_.width);
        }
        return pass;
    }

  private:
    struct Row {
        std::array<char, 16> name{};
        int car{}, place{}, score{};
        bool finished{};
        double seconds{};
        bool operator==(const Row&) const = default;
    };
    struct Key {
        int page{}, mode{}, network{}, ghost_time{};
        u32 language{};
        std::size_t slots{};
        bool merged{}, last_track{}, qualified{}, rival{};
        std::array<char, 4> ghost_name{};
        const gfx::SpriteAtlas* atlas{};
        std::array<i32, 9> fonts{};
        std::array<Row, 6> rows{};
        bool operator==(const Key&) const = default;
    } key_;
    struct Reveal {
        unsigned mask{};
        int position{}, width{};
        bool operator==(const Reveal&) const = default;
    } reveal_;

    const u8* layer_ = nullptr;
    const u8* pixels_ = nullptr;
    const u8* lookup_ = nullptr;
    Pass pass_ = Pass::bypass;
};

} // namespace rd::ctr
