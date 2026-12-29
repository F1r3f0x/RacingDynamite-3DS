#include "backend/ctr_texture_page.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

template <typename Pixel>
bool check(std::size_t length, unsigned width, unsigned height, unsigned pitch,
           std::uint16_t tw, std::uint16_t th) {
    std::vector<std::uint8_t> src(length);
    std::array<Pixel, 256> lut{};
    for (unsigned i = 0; i < 256; ++i) lut[i] = static_cast<Pixel>(0x1234'0001u + 31u * i);
    for (std::size_t i = 0; i < length; ++i) src[i] = static_cast<std::uint8_t>(i % 255 + 1);
    std::vector<Pixel> out(std::size_t(tw) * th);
    rd::ctr::morton_swizzle_rect(src, width, height, pitch, lut.data(), out.data(), tw, th);

    for (unsigned y = 0; y < th; ++y) {
        for (unsigned x = 0; x < tw; ++x) {
            const std::size_t index = y * pitch + x;
            const bool present = x < width && y < height && index < src.size();
            const Pixel expected = lut[present ? src[index] : 0];
            unsigned offset = (y / 8 * (tw / 8) + x / 8) * 64;
            for (unsigned bit = 0; bit < 3; ++bit) {
                offset |= (x & (1u << bit)) << bit;
                offset |= (y & (1u << bit)) << (bit + 1);
            }
            if (out[offset] != expected) {
                std::fprintf(stderr, "Unexpected texel at %u,%u for %zu-byte input\n", x, y, length);
                return false;
            }
        }
    }
    return true;
}

bool check_hud_tiles() {
    constexpr unsigned width = 16, height = 16, pitch = 19, tw = 32, th = 32;
    std::array<std::uint8_t, pitch * height> src{};
    for (unsigned y = 0; y < height; ++y) src[y * pitch + width] = 1; // Ignore row padding.
    std::array<std::uint32_t, 256> lut{0x000000ffu, 0x11223300u, 0xabcdef80u};
    std::array<std::uint32_t, tw * th> dst{}, expected{};
    dst.fill(lut[0]);
    std::array<std::uint8_t, 4> occupied{};
    const auto update = [&](const char* step, std::array<std::uint8_t, 4> flags) {
        rd::ctr::morton_swizzle_hud(src, width, height, pitch, lut.data(), dst.data(), tw, th,
                                    occupied);
        rd::ctr::morton_swizzle_rect(src, width, height, pitch, lut.data(), expected.data(), tw, th);
        if (dst == expected && occupied == flags) return true;
        std::fprintf(stderr, "HUD tile mismatch during %s\n", step);
        return false;
    };
    src[7 * pitch + 7] = 1;
    src[8 * pitch + 8] = 2;
    if (!update("first reveal", {1, 0, 0, 1})) return false;
    if (!update("repeat", {1, 0, 0, 1})) return false;
    lut[2] = 0x77889940u;
    if (!update("palette change", {1, 0, 0, 1})) return false;
    src[7 * pitch + 7] = 0;
    src[15 * pitch] = 1;
    if (!update("row movement", {0, 0, 1, 1})) return false;
    src.fill(0);
    if (!update("clear", {0, 0, 0, 0})) return false;

    // A marker makes redundant writes to an already empty tile observable.
    dst[0] = 0x12345678u;
    rd::ctr::morton_swizzle_hud(src, width, height, pitch, lut.data(), dst.data(), tw, th, occupied);
    if (dst[0] != 0x12345678u) {
        std::fprintf(stderr, "HUD rewrote a known empty tile\n");
        return false;
    }
    src[8 * pitch + 10] = 2;
    rd::ctr::morton_swizzle_hud(src, 11, 9, pitch, lut.data(), dst.data(), tw, th, occupied);
    rd::ctr::morton_swizzle_rect(src, 11, 9, pitch, lut.data(), expected.data(), tw, th);
    if (dst != expected) {
        std::fprintf(stderr, "HUD partial tile mismatch\n");
        return false;
    }
    src.fill(0);
    return update("clear after partial tiles", {0, 0, 0, 0});
}

} // namespace

int main() {
    for (unsigned n : {0u, 1u, 255u, 256u, 257u, 2047u, 65535u, 65536u}) {
        if (!check<std::uint16_t>(n, 256, 256, 256, 256, 256)) return 1;
    }
    // HUD sub-rectangle with a wider pitch and no trailing padding after its last row.
    if (!check<std::uint32_t>(8 * 19 + 11, 11, 9, 19, 16, 16)) return 1;
    if (!check_hud_tiles()) return 1;
    return 0;
}
