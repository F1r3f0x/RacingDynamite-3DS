#include "backend/ctr_skid_ring.hpp"

#include <array>
#include <cassert>
#include <cstdint>

namespace {
using rd::ctr::SkidRing;
using Matrix = std::array<float, 4>[4];
struct Vertex { float x, y, z; };
constexpr unsigned group = SkidRing::kGroup;
constexpr unsigned base = 123;
constexpr float focus = 1000.f;

// The rotated LCD has vertical clip X, horizontal clip Y and depth w = z.
void test_planes() {
    Matrix mvp{{0, 1, 0, 0}, {1, 0, 0, 0}, {}, {0, 0, 1, 0}};
    SkidRing ring;
    std::array<Vertex, SkidRing::kVerts> vertices;
    auto visible = [&](Vertex point, Vertex last) {
        ring.reset(group);
        vertices.fill(point);
        vertices.back() = last;
        ring.record(0, vertices.data());
        return ring.prepare(mvp, focus, 1, 1, false) == 12;
    };
    for (float sign : {-1.f, 1.f}) {
        Vertex vertical{0, sign * 125, 100};
        Vertex horizontal{sign * 200, 0, 100};
        assert(!visible(vertical, vertical));
        assert(!visible(horizontal, horizontal));
        assert(visible(vertical, {0, sign * 95, 100}));
        // At full slider one eye shifts this corner inward by 28.8 units.
        assert(visible(horizontal, {sign * 125, 0, 100}));
        assert(visible(horizontal, {sign * 200, 0, 210}));
    }
    mvp[1] = {-2, 0, 0, 180};
    assert(visible({90, 0, 100}, {90, 0, 100}));
    assert(!visible({-90, 0, 100}, {-90, 0, 100}));
}

void test_ring() {
    constexpr unsigned capacity = 2 * group + 3;
    Matrix mvp{{0, 1, 0, 0}, {1, 0, 0, 0}, {}, {0, 0, 1, 0}};
    SkidRing ring;
    ring.reset(capacity);
    std::array<std::uint16_t, 12 * 3 * group> indices{};
    auto write = [&](unsigned slot, float x) {
        std::array<Vertex, SkidRing::kVerts> vertices;
        vertices.fill({x, 0, 100});
        ring.record(slot, vertices.data());
    };
    auto check_slot = [&](unsigned offset, unsigned slot) {
        constexpr unsigned order[] = {0, 1, 2, 2, 1, 3, 4, 5, 6, 6, 5, 7};
        for (unsigned i = 0; i < 12; ++i)
            assert(indices[offset * 12 + i] == base + slot * 8 + order[i]);
    };

    write(0, 0);
    assert(ring.prepare(mvp, focus, 1, 1, false) == 12);
    assert(ring.commit(indices.data(), base));
    assert(!ring.commit(indices.data(), base));
    for (unsigned i = 1; i < group; ++i) write(i, 0);
    assert(ring.prepare(mvp, focus, group, group, false) == 12 * group);
    assert(!ring.commit(indices.data(), base));
    check_slot(group - 1, group - 1); // First commit prefilled the growing group.

    for (unsigned i = group; i < capacity; ++i) write(i, i < 2 * group ? 500 : 0);
    assert(ring.prepare(mvp, focus, capacity, 0, false) == 12 * (group + 3));
    assert(ring.commit(indices.data(), base));
    for (unsigned i = 0; i < group + 3; ++i) check_slot(i, i < group ? i : i + group);

    mvp[1][3] = -500;
    assert(ring.prepare(mvp, focus, capacity, 0, false) == 12 * group);
    check_slot(0, 0); // Previous GPU list survives until commit.
    assert(ring.commit(indices.data(), base));
    for (unsigned i = 0; i < group; ++i) check_slot(i, i + group);
    assert(ring.prepare(mvp, focus, capacity, 0, true) == 12 * capacity);
    assert(ring.commit(indices.data(), base));
    for (unsigned i = 0; i < capacity; ++i) check_slot(i, i);
    assert(indices[12 * capacity] == 0);

    mvp[1][3] = 0;
    write(0, 500); // Old visible marks remain until this group is overwritten.
    assert(ring.prepare(mvp, focus, capacity, 1, false) == 12 * (group + 3));
    for (unsigned i = 1; i < group; ++i) write(i, 500);
    assert(ring.prepare(mvp, focus, capacity, group, false) == 12 * 3);
    assert(ring.commit(indices.data(), base));
    check_slot(0, 2 * group);
    ring.reset(capacity);
    indices.fill(0);
    write(0, 0);
    assert(ring.prepare(mvp, focus, 1, 1, false) == 12);
    assert(ring.commit(indices.data(), base));
    check_slot(0, 0);
    assert(indices[12 * group] == 0);
    ring.reset(0);
    assert(ring.prepare(mvp, focus, 0, 0, false) == 0);
    assert(!ring.commit(indices.data(), base));
}

// A moving camera can change the compacted output offsets even on frames
// with no new marks. Check every index through a full-size ring and its tail.
void test_moving_camera() {
    constexpr unsigned capacity = 700;
    constexpr unsigned last_base = 57344 - capacity * SkidRing::kVerts;
    Matrix mvp{{0, 1, 0, 0}, {1, 0, 0, 0}, {}, {0, 0, 1, 0}};
    SkidRing ring;
    ring.reset(capacity);
    std::array<std::uint16_t, 12 * capacity> indices{};
    for (unsigned slot = 0; slot < capacity; ++slot) {
        std::array<Vertex, SkidRing::kVerts> vertices;
        vertices.fill({500.f * ((slot / group) % 5), 0, 100});
        ring.record(slot, vertices.data());
    }
    for (unsigned view : {0u, 1u, 2u, 3u, 4u, 2u, 0u, 5u}) {
        mvp[1][3] = -500.f * view;
        auto count = ring.prepare(mvp, focus, capacity, 0, false);
        ring.commit(indices.data(), last_base);
        unsigned at = 0;
        for (unsigned slot = 0; slot < capacity; ++slot) {
            if ((slot / group) % 5 != view) continue;
            for (auto i : SkidRing::kIndices) {
                assert(indices[at] == last_base + slot * SkidRing::kVerts + i);
                ++at;
            }
        }
        assert(at == count);
    }
}
} // namespace

int main() {
    test_planes();
    test_ring();
    test_moving_camera();
}
