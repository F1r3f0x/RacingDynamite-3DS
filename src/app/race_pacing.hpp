#pragma once

#include <rd/core/types.hpp>

#include <algorithm>
#include <cstddef>

namespace rd::ctr {

struct RacePacing {
    // At most three LCD periods fit in two 28 ms ticks, including the carried fraction.
    // Bound load/suspend stalls without losing time at 30 FPS on either model.
    static constexpr u64 vblank_ns = 16'713'600;
    u64 elapsed_ns(u32 counter) noexcept {
        const u32 periods = started ? std::clamp<u32>(counter - previous, 1, 3) : 1;
        started = true;
        previous = counter;
        return periods * vblank_ns;
    }
    void reset() noexcept { started = false; }

    // Each SFX block spans 23.22 ms at either rate. Refill from actual queue depth,
    // allowing even a three-VBlank interval to consume more than two blocks.
    static constexpr std::size_t target_blocks = 4;
    static constexpr std::size_t refill_limit = 3;

    static constexpr bool refresh_ui(int steps, bool immediate, bool telemetry,
                                     u64 elapsed_ms) noexcept {
        return immediate || steps == 0 || elapsed_ms >= (telemetry ? 250u : 1000u);
    }

  private:
    bool started = false;
    u32 previous = 0;
};

} // namespace rd::ctr
