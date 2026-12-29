#pragma once

#include <rd/core/types.hpp>

#include <algorithm>

namespace rd::ctr {

enum class BottomPass { skip, redraw, patch, transfer };

constexpr const char* pass_name(BottomPass pass) noexcept {
    switch (pass) {
        case BottomPass::redraw: return "full";
        case BottomPass::patch: return "patch";
        case BottomPass::transfer: return "copy";
        default: return "none";
    }
}

// The queue probe and drawing time describe the PREVIOUS submission. Keep
// durations in system ticks until the heartbeat, without SDK types here.
enum class TearGuard { none, busy, late };

constexpr TearGuard classify_guard(bool queue_idle, bool past_vblank, float draw_ms) noexcept {
    if (!queue_idle) return TearGuard::busy;
    return past_vblank && draw_ms > 14.5f ? TearGuard::late : TearGuard::none;
}

struct GpuWait {
    bool past_vblank = false;
    TearGuard guard = TearGuard::none;
    float draw_ms = 0;
    u64 vblank_ticks = 0;
    u64 queue_ticks = 0;
    u64 guard_ticks = 0;
    u64 submit_ticks = 0;
};

struct GpuScene {
    BottomPass debug = BottomPass::skip;
    bool stereo = false;
    u32 triangles = 0;
    u32 batches = 0;
    u32 candidates = 0;
    u32 dynamic_blend = 0;
    u32 line_blend = 0;
};

struct GpuWaitWindow {
    u32 count = 0;
    u32 past_vblank = 0;
    u32 busy_guards = 0;
    u32 late_guards = 0;
    u32 guards_after_debug = 0;
    u32 debug_full = 0;
    u32 debug_patches = 0;
    u32 debug_copies = 0;
    u32 debug_over19 = 0;
    u32 debug_over25 = 0;
    u64 vblank_ticks = 0;
    u64 queue_ticks = 0;
    u64 guard_ticks = 0;
    float max_draw_ms = 0;

    // Unlike STAT's final-frame values, these all belong to the longest
    // interval between submissions in this window.
    double peak_ms = 0;
    double sim_ms = 0;
    double build_ms = 0;
    GpuWait peak{};
    GpuScene previous{};
    BottomPass debug = BottomPass::skip;
    i32 lap = 0;
    const char* state = "";
    const char* tab = "";

    void record(const GpuWait& wait, const GpuScene& prev, double dt_ms, BottomPass debug_pass,
                double sim, double build, i32 current_lap, const char* state_label,
                const char* tab_name) noexcept {
        ++count;
        past_vblank += wait.past_vblank;
        busy_guards += wait.guard == TearGuard::busy;
        late_guards += wait.guard == TearGuard::late;
        guards_after_debug += prev.debug != BottomPass::skip && wait.guard != TearGuard::none;
        if (debug_pass != BottomPass::skip) {
            debug_full += debug_pass == BottomPass::redraw;
            debug_patches += debug_pass == BottomPass::patch;
            debug_copies += debug_pass == BottomPass::transfer;
            debug_over19 += dt_ms > 19.0;
            debug_over25 += dt_ms > 25.0;
        }
        vblank_ticks += wait.vblank_ticks;
        queue_ticks += wait.queue_ticks;
        guard_ticks += wait.guard_ticks;
        max_draw_ms = std::max(max_draw_ms, wait.draw_ms);
        if (count == 1 || dt_ms > peak_ms) {
            peak_ms = dt_ms;
            sim_ms = sim;
            build_ms = build;
            peak = wait;
            previous = prev;
            debug = debug_pass;
            lap = current_lap;
            state = state_label;
            tab = tab_name;
        }
    }
};

} // namespace rd::ctr
