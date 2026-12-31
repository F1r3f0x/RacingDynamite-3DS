#ifndef RD_CTR_SKID_RING_HPP
#define RD_CTR_SKID_RING_HPP

#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

namespace rd::ctr {

inline constexpr float kRaceMaxParallaxNdc = 0.032f;

// Each axle leaves two strips. The core writes four op 20 triangles sharing
// one material, in this order (race/particles.cpp).
class SkidRing {
  public:
    static constexpr unsigned kVerts = 8;
    static constexpr std::array<unsigned, 12> kIndices{0, 1, 2, 2, 1, 3, 4, 5, 6, 6, 5, 7};
    static constexpr unsigned kGroup = 8;

    void reset(unsigned capacity) {
        capacity_ = capacity;
        groups_.assign((capacity + kGroup - 1) / kGroup, {});
        dirty_ = false;
    }

    // Slots arrive in ring order. Restart the bounds on each new pass through
    // a group. During wrap, prepare() keeps its still-live old tail visible.
    template <typename Vertex>
    void record(unsigned slot, const Vertex* vertices) noexcept {
        auto& group = groups_[slot / kGroup];
        if (slot % kGroup == 0) {
            group.lo = group.hi = {vertices[0].x, vertices[0].y, vertices[0].z};
        }
        for (unsigned i = 0; i < kVerts; ++i) {
            const auto& v = vertices[i];
            group.lo[0] = std::min(group.lo[0], v.x);
            group.lo[1] = std::min(group.lo[1], v.y);
            group.lo[2] = std::min(group.lo[2], v.z);
            group.hi[0] = std::max(group.hi[0], v.x);
            group.hi[1] = std::max(group.hi[1], v.y);
            group.hi[2] = std::max(group.hi[2], v.z);
        }
    }

    // Use the actual world MVP, including camera zoom and mirror. Clip X is
    // vertical on the rotated LCD. Expand clip Y for both eyes at any slider
    // value: |shift| <= maxParallax * (w + focus) for every visible point.
    unsigned prepare(const std::array<float, 4> (&mvp)[4], float focus,
                     unsigned active, unsigned cursor, bool split) noexcept {
        const float parallax = kRaceMaxParallaxNdc;
        const Plane planes[] = {
            plane(mvp[3], mvp[0], 1.f, 1.f, 0.f),
            plane(mvp[3], mvp[0], 1.f, -1.f, 0.f),
            plane(mvp[3], mvp[1], 1.f + parallax, 1.f, parallax * focus),
            plane(mvp[3], mvp[1], 1.f + parallax, -1.f, parallax * focus),
        };
        unsigned visible = 0;
        for (unsigned first = 0; first < active; first += kGroup) {
            auto& group = groups_[first / kGroup];
            // A split frame shares one index list between two cameras.
            const bool overwriting = active == capacity_ && first < cursor && cursor < first + kGroup;
            bool draw = split || overwriting;
            if (!draw) {
                draw = true;
                for (const auto& p : planes) {
                    // The corner farthest inside still fails this plane.
                    if (p[0] * (p[0] < 0 ? group.lo[0] : group.hi[0]) +
                        p[1] * (p[1] < 0 ? group.lo[1] : group.hi[1]) +
                        p[2] * (p[2] < 0 ? group.lo[2] : group.hi[2]) + p[3] < 0.f) {
                        draw = false;
                        break;
                    }
                }
            }
            group.next = draw ? static_cast<std::uint16_t>(visible) : kHidden;
            dirty_ |= group.current != group.next;
            if (draw) visible += std::min(kGroup, active - first);
        }
        return visible * kIndices.size();
    }

    // The GPU may still read the old list in prepare(). Repack only after
    // it drains, in original slot order. Groups that kept their output offset
    // already have the right indices. Prefill a growing group so appending
    // within it changes only the draw count.
    bool commit(std::uint16_t* out, unsigned base) noexcept {
        if (!dirty_) return false;
        for (unsigned first = 0; first < capacity_; first += kGroup) {
            auto& group = groups_[first / kGroup];
            if (group.current == group.next) continue;
            group.current = group.next;
            if (group.current == kHidden) continue;
            auto* dst = out + group.current * kIndices.size();
            const unsigned end = std::min(first + kGroup, capacity_);
            for (unsigned slot = first; slot < end; ++slot) {
                for (auto index : kIndices) {
                    *dst++ = static_cast<std::uint16_t>(base + slot * kVerts + index);
                }
            }
        }
        dirty_ = false;
        return true;
    }

  private:
    using Plane = std::array<float, 4>;
    static Plane plane(const Plane& w, const Plane& axis, float scale, float sign, float pad) noexcept {
        Plane p;
        for (unsigned i = 0; i < 4; ++i) p[i] = scale * w[i] + sign * axis[i];
        p[3] += pad + 16.f; // Leave headroom for PICA200 float24 rounding.
        return p;
    }

    // Slot offsets fit in 16 bits because the VBO itself uses 16-bit indices.
    static constexpr std::uint16_t kHidden = 0xffff;
    struct Group {
        std::array<float, 3> lo{}, hi{};
        std::uint16_t current = kHidden, next = kHidden;
    };
    std::vector<Group> groups_;
    unsigned capacity_ = 0;
    bool dirty_ = false;
};

} // namespace rd::ctr

#endif // RD_CTR_SKID_RING_HPP
