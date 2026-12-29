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

} // namespace

int main() {
    for (unsigned n : {0u, 1u, 255u, 256u, 257u, 2047u, 65535u, 65536u}) {
        if (!check<std::uint16_t>(n, 256, 256, 256, 256, 256)) return 1;
    }
    // HUD sub-rectangle with a wider pitch and no trailing padding after its last row.
    if (!check<std::uint32_t>(8 * 19 + 11, 11, 9, 19, 16, 16)) return 1;
    return 0;
}
