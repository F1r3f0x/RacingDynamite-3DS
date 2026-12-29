#ifndef RD_CTR_TEXTURE_PAGE_HPP
#define RD_CTR_TEXTURE_PAGE_HPP

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace rd::ctr {

// PICA200 stores each 8x8 tile in Morton order.
inline constexpr std::array<std::uint8_t, 64> kMortonLut = {
    0x00, 0x01, 0x04, 0x05, 0x10, 0x11, 0x14, 0x15,
    0x02, 0x03, 0x06, 0x07, 0x12, 0x13, 0x16, 0x17,
    0x08, 0x09, 0x0C, 0x0D, 0x18, 0x19, 0x1C, 0x1D,
    0x0A, 0x0B, 0x0E, 0x0F, 0x1A, 0x1B, 0x1E, 0x1F,
    0x20, 0x21, 0x24, 0x25, 0x30, 0x31, 0x34, 0x35,
    0x22, 0x23, 0x26, 0x27, 0x32, 0x33, 0x36, 0x37,
    0x28, 0x29, 0x2C, 0x2D, 0x38, 0x39, 0x3C, 0x3D,
    0x2A, 0x2B, 0x2E, 0x2F, 0x3A, 0x3B, 0x3E, 0x3F,
};

// Destination is a complete tw x th texture in 8x8 tiles. Missing source
// pixels (including a partial final row of a texture sheet) use palette index 0.
template <typename PixelT>
void morton_swizzle_rect(std::span<const std::uint8_t> src, std::size_t src_w, std::size_t src_h,
                         std::size_t pitch, const PixelT* lut, PixelT* dst,
                         std::uint16_t tw, std::uint16_t th) noexcept {
    const std::size_t tiles_x = tw / 8u;
    const std::size_t tiles_y = th / 8u;
    if (src_w == tw && src_h == th && pitch == tw && src.size() >= std::size_t(tw) * th) {
        // Full pages are by far the most frequent upload. Keep the inner
        // loops free of clipping and length checks.
        for (std::size_t ty = 0; ty < tiles_y; ++ty) {
            for (std::size_t tx = 0; tx < tiles_x; ++tx) {
                PixelT* tile = dst + (ty * tiles_x + tx) * 64u;
                for (std::size_t ly = 0; ly < 8u; ++ly) {
                    const auto* row = src.data() + (ty * 8u + ly) * pitch + tx * 8u;
                    const auto* offsets = kMortonLut.data() + ly * 8u;
                    for (std::size_t lx = 0; lx < 8u; ++lx) tile[offsets[lx]] = lut[row[lx]];
                }
            }
        }
        return;
    }

    std::fill_n(dst, std::size_t(tw) * th, lut[0]);
    const auto width = std::min<std::size_t>({src_w, pitch, tw});
    const auto height = std::min<std::size_t>(src_h, th);
    for (std::size_t y = 0; y < height && !src.empty(); ++y) {
        const auto* offsets = kMortonLut.data() + (y % 8u) * 8u;
        PixelT* tile_row = dst + (y / 8u) * tiles_x * 64u;
        const auto valid = std::min(width, src.size());
        for (std::size_t x = 0; x < valid; ++x) {
            tile_row[(x / 8u) * 64u + offsets[x % 8u]] = lut[src[x]];
        }
        src = src.subspan(std::min(pitch, src.size()));
    }
}

// Start with a texture cleared to lut[0] and one zero flag per active tile.
// Index zero stays transparent across palette changes. Repaint every occupied
// tile with the current palette and clear a vacated tile exactly once.
inline void morton_swizzle_hud(std::span<const std::uint8_t> src, std::size_t width,
                               std::size_t height, std::size_t pitch, const std::uint32_t* lut,
                               std::uint32_t* dst, std::uint16_t tw, std::uint16_t th,
                               std::span<std::uint8_t> tile_nonempty) noexcept {
    const std::size_t cols = width / 8u;
    const std::size_t rows = height / 8u;
    if (width % 8u != 0 || height % 8u != 0 || width > tw || height > th ||
        pitch < width || (height && pitch > src.size() / height) ||
        tile_nonempty.size() < cols * rows) {
        morton_swizzle_rect(src, width, height, pitch, lut, dst, tw, th);
        // A full conversion leaves no occupancy information for the next update.
        std::fill(tile_nonempty.begin(), tile_nonempty.end(), std::uint8_t{1});
        return;
    }

    for (std::size_t ty = 0; ty < rows; ++ty) {
        for (std::size_t tx = 0; tx < cols; ++tx) {
            const auto* block = src.data() + ty * 8u * pitch + tx * 8u;
            auto* tile = dst + (ty * (tw / 8u) + tx) * 64u;
            auto& occupied = tile_nonempty[ty * cols + tx];
            std::uint32_t any = 0;
            for (std::size_t y = 0; y < 8u; ++y) {
                const auto* row = block + y * pitch;
                std::uint32_t lo, hi;
                std::memcpy(&lo, row, 4);
                std::memcpy(&hi, row + 4, 4);
                any |= lo | hi;
            }
            if (any == 0) {
                if (occupied) {
                    std::fill_n(tile, 64u, lut[0]);
                    occupied = 0;
                }
                continue;
            }
            for (std::size_t y = 0; y < 8u; ++y) {
                const auto* row = block + y * pitch;
                const auto* offsets = kMortonLut.data() + y * 8u;
                for (std::size_t x = 0; x < 8u; ++x) tile[offsets[x]] = lut[row[x]];
            }
            occupied = 1;
        }
    }
}

} // namespace rd::ctr

#endif // RD_CTR_TEXTURE_PAGE_HPP
