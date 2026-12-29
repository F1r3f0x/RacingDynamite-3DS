#pragma once

#include <rd/core/context.hpp>

#include <cmath>

namespace rd::ctr {

struct RaceBestLap {
    double seconds = 0.0;

    // Sample after every tick, even with CAR hidden. The core overwrites lap_best
    // at each crossing and only keeps the first three splits in Pursuit.
    void update(const EngineContext& ctx) noexcept {
        const auto& racers = ctx.world.racers;
        if (!ctx.game.in_race || racers.empty() || racers.front().completed_laps <= 0) {
            seconds = 0.0;
            return;
        }
        const double last = racers.front().lap_best;
        if (last > 0.0 && std::isfinite(last) && (seconds == 0.0 || last < seconds))
            seconds = last;
    }
};

} // namespace rd::ctr
