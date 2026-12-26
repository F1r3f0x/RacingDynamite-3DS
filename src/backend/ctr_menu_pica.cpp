#include "backend/ctr_menu_pica.hpp"

#include "backend/ctr_log.hpp"
#include "rd_pica_race3d_vsh_shbin.h"

#include <rd/core/gfx/lisa/lisa_packets.h>
#include <rd/core/gfx/lisa/object_matrix.h>
#include <rd/core/gfx/menu_backdrop.hpp>
#include <rd/core/gfx/menu_widgets.h>
#include <rd/enhanced/lut_blend.hpp>

#include <3ds.h>
#include <citro3d.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <span>
#include <vector>

extern "C" {
// Offset 0 of citro3d's C3D_Context is gxCmdQueue_s (verified from libcitro3d renderqueue.o).
extern gxCmdQueue_s __C3D_Context;
}

namespace rd::ctr {
namespace {

constexpr float kMenuLogicalW = 320.0f;
constexpr float kMenuLogicalH = 200.0f;
constexpr int kCanvasH = 240;
constexpr double kMenuNearW = 16.0;
constexpr double kMenuFarW = 24000.0;
constexpr double kAngleScale = -0.0017453292519943333; // -pi / 1800
constexpr std::size_t kMaxMenuDynVerts = 8192;         // 24 B/vert -> 192 KiB x2 LinRAM while in menu
constexpr float kInv255 = 1.0f / 255.0f;
constexpr std::size_t kVramReserveBytes = 512u * 1024u;
constexpr std::size_t kStagingBytes = 256u * 256u * 2u; // 128 KiB temp RGBA5551/RGBA4 upload staging

constexpr std::array<rd::u8, 64> kMortonLut = {
    0x00, 0x01, 0x04, 0x05, 0x10, 0x11, 0x14, 0x15,
    0x02, 0x03, 0x06, 0x07, 0x12, 0x13, 0x16, 0x17,
    0x08, 0x09, 0x0C, 0x0D, 0x18, 0x19, 0x1C, 0x1D,
    0x0A, 0x0B, 0x0E, 0x0F, 0x1A, 0x1B, 0x1E, 0x1F,
    0x20, 0x21, 0x24, 0x25, 0x30, 0x31, 0x34, 0x35,
    0x22, 0x23, 0x26, 0x27, 0x32, 0x33, 0x36, 0x37,
    0x28, 0x29, 0x2C, 0x2D, 0x38, 0x39, 0x3C, 0x3D,
    0x2A, 0x2B, 0x2E, 0x2F, 0x3A, 0x3B, 0x3E, 0x3F,
};

inline bool read_u32_ptr(const rd::u8*& cur, const rd::u8* end, rd::u32& out) noexcept {
    if (cur + 4 > end) return false;
    std::memcpy(&out, cur, 4);
    cur += 4;
    return true;
}

inline bool read_i32_ptr(const rd::u8*& cur, const rd::u8* end, rd::i32& out) noexcept {
    if (cur + 4 > end) return false;
    std::memcpy(&out, cur, 4);
    cur += 4;
    return true;
}

inline uint32_t fnv1a_hash_u32(const rd::u8* data, std::size_t size) noexcept {
    uint32_t h0 = 2166136261u;
    uint32_t h1 = 2166136261u ^ 0x9E3779B9u;
    const std::size_t pairs = size >> 3;
    const rd::u8* p = data;
    for (std::size_t i = 0; i < pairs; ++i, p += 8) {
        uint32_t w0 = 0, w1 = 0;
        std::memcpy(&w0, p, 4);
        std::memcpy(&w1, p + 4, 4);
        h0 ^= w0;
        h0 *= 16777619u;
        h1 ^= w1;
        h1 *= 16777619u;
    }
    const std::size_t rem = size & 7u;
    if (rem >= 4u) {
        uint32_t w = 0;
        std::memcpy(&w, p, 4);
        h0 ^= w;
        h0 *= 16777619u;
        p += 4;
    }
    const std::size_t tail = rem & 3u;
    for (std::size_t i = 0; i < tail; ++i) {
        h1 ^= static_cast<uint32_t>(p[i]);
        h1 *= 16777619u;
    }
    return h0 ^ (h1 * 16777619u);
}

inline uint64_t hash_backdrop_packets(std::span<const rd::gfx::LisaRasterCommand> packets) noexcept {
    uint64_t h = 14695981039346656037ull;
    auto mix = [&](uint32_t v) noexcept {
        h ^= v;
        h *= 1099511628211ull;
    };
    mix(static_cast<uint32_t>(packets.size()));
    for (const auto& cmd : packets) {
        mix(static_cast<uint32_t>(cmd.opcode) | (static_cast<uint32_t>(cmd.sheet) << 8) |
            (static_cast<uint32_t>(cmd.lookup) << 24));
        mix(cmd.payload ^ cmd.page_offset);
        mix(static_cast<uint32_t>(cmd.vertices[0].x) ^ (static_cast<uint32_t>(cmd.vertices[0].y) << 16));
        mix(static_cast<uint32_t>(cmd.vertices[1].x) ^ (static_cast<uint32_t>(cmd.vertices[1].y) << 16));
        mix(static_cast<uint32_t>(cmd.vertices[2].x) ^ (static_cast<uint32_t>(cmd.vertices[2].y) << 16));
    }
    return h;
}

inline rd::i32 polygon_vertex_count(rd::u8 opcode) noexcept {
    switch (opcode) {
        case 1:
        case 2:
        case 7:
        case 8: return 1;
        case 11:
        case 12:
        case 13: return 2;
        case 15:
        case 16:
        case 17:
        case 18:
        case 19:
        case 20:
        case 21:
        case 22:
        case 23: return 3;
        default: return 0;
    }
}

inline uint16_t pack_rgba5551(rd::hal::RgbColor c, bool opaque) noexcept {
    const uint16_t r5 = static_cast<uint16_t>(c.r >> 3);
    const uint16_t g5 = static_cast<uint16_t>(c.g >> 3);
    const uint16_t b5 = static_cast<uint16_t>(c.b >> 3);
    return static_cast<uint16_t>((r5 << 11) | (g5 << 6) | (b5 << 1) | (opaque ? 1u : 0u));
}

inline int16_t pack_uv_s16(float uv) noexcept {
    const float scaled = uv * 1024.0f;
    const int q = static_cast<int>(scaled >= 0.0f ? (scaled + 0.5f) : (scaled - 0.5f));
    return static_cast<int16_t>(std::clamp(q, -32768, 32767));
}

inline int16_t pack_uv_fp16_s16(rd::i32 uv_fp16) noexcept {
    const rd::i32 q = (uv_fp16 >= 0) ? ((uv_fp16 + 32) >> 6) : -((-uv_fp16 + 32) >> 6);
    return static_cast<int16_t>(std::clamp<rd::i32>(q, -32768, 32767));
}

inline uint8_t pack_c8(float v) noexcept {
    const float c = std::clamp(v, 0.0f, 1.0f);
    return static_cast<uint8_t>(c * 255.0f + 0.5f);
}

inline std::array<uint8_t, 4> pack_blend_u8(const rd::enhanced::LutBlendEntry& e) noexcept {
    return {pack_c8(e.add_r), pack_c8(e.add_g), pack_c8(e.add_b), pack_c8(e.mul)};
}

inline uint16_t pack_rgba4(const rd::enhanced::LutBlendEntry& e) noexcept {
    const auto to4 = [](float v) -> uint16_t {
        const int q = static_cast<int>(std::lround(std::clamp(v, 0.0f, 1.0f) * 15.0f));
        return static_cast<uint16_t>(std::clamp(q, 0, 15));
    };
    return static_cast<uint16_t>((to4(e.add_r) << 12) | (to4(e.add_g) << 8) |
                                 (to4(e.add_b) << 4) | to4(e.mul));
}

inline uint32_t pack_rgba8_blend(const rd::enhanced::LutBlendEntry& e) noexcept {
    return (uint32_t(pack_c8(e.add_r)) << 24) | (uint32_t(pack_c8(e.add_g)) << 16) |
           (uint32_t(pack_c8(e.add_b)) << 8) | uint32_t(pack_c8(e.mul));
}

template <typename PixelT>
void morton_swizzle_rect(const rd::u8* src, rd::u32 src_w, rd::u32 src_h, rd::u32 src_pitch,
                         const PixelT* lut, PixelT* dst, uint16_t tw, uint16_t th) noexcept {
    const std::size_t tiles_x = std::size_t(tw) >> 3;
    const std::size_t tiles_y = std::size_t(th) >> 3;
    const PixelT clear_px = lut[0];
    if (src_w == tw && src_h == th && src_pitch == tw) {
        for (std::size_t ty = 0; ty < tiles_y; ++ty) {
            PixelT* tile_row = dst + ty * tiles_x * 64u;
            const std::size_t sy_base = ty * 8u;
            for (std::size_t tx = 0; tx < tiles_x; ++tx) {
                PixelT* tile = tile_row + tx * 64u;
                const std::size_t sx_base = tx * 8u;
                for (std::size_t ly = 0; ly < 8u; ++ly) {
                    const rd::u8* srow = src + (sy_base + ly) * src_pitch + sx_base;
                    const rd::u8* mrow = kMortonLut.data() + ly * 8u;
                    for (std::size_t lx = 0; lx < 8u; ++lx) {
                        tile[mrow[lx]] = lut[srow[lx]];
                    }
                }
            }
        }
        return;
    }
    for (std::size_t ty = 0; ty < tiles_y; ++ty) {
        PixelT* tile_row = dst + ty * tiles_x * 64u;
        const std::size_t sy_base = ty * 8u;
        for (std::size_t tx = 0; tx < tiles_x; ++tx) {
            PixelT* tile = tile_row + tx * 64u;
            const std::size_t sx_base = tx * 8u;
            if (sy_base >= src_h || sx_base >= src_w) {
                std::fill_n(tile, 64u, clear_px);
                continue;
            }
            for (std::size_t ly = 0; ly < 8u; ++ly) {
                const std::size_t sy = sy_base + ly;
                const rd::u8* mrow = kMortonLut.data() + ly * 8u;
                if (sy >= src_h) {
                    for (std::size_t lx = 0; lx < 8u; ++lx) tile[mrow[lx]] = clear_px;
                    continue;
                }
                const rd::u8* srow = src + sy * src_pitch + sx_base;
                for (std::size_t lx = 0; lx < 8u; ++lx) {
                    tile[mrow[lx]] = (sx_base + lx < src_w) ? lut[srow[lx]] : clear_px;
                }
            }
        }
    }
}

// Fast dirty-tile 8x8 Morton swizzle for 320x200 indexed layers into 512x256 textures.
// Padding tiles (tx >= 40 or ty >= 25) remain permanently cleared from ensure_ready().
template <typename PixelT>
void morton_swizzle_320x200_dirty(const rd::u8* src, rd::u8* prev_buf, bool& prev_valid,
                                  const PixelT* lut, PixelT* dst) noexcept {
    constexpr std::size_t kSrcPitch = 320u;
    constexpr std::size_t kTilesXAct = 40u;  // 320 / 8
    constexpr std::size_t kTilesYAct = 25u;  // 200 / 8
    constexpr std::size_t kTilesXTex = 64u;  // 512 / 8

    std::size_t dirty_ty_min = kTilesYAct;
    std::size_t dirty_ty_max = 0u;

    for (std::size_t ty = 0; ty < kTilesYAct; ++ty) {
        PixelT* tile_row = dst + ty * kTilesXTex * 64u;
        const std::size_t sy_base = ty * 8u;
        bool row_dirty = false;
        for (std::size_t tx = 0; tx < kTilesXAct; ++tx) {
            const std::size_t sx_base = tx * 8u;
            if (prev_valid) {
                uint32_t diff = 0u;
                for (std::size_t ly = 0; ly < 8u; ++ly) {
                    const std::size_t off = (sy_base + ly) * kSrcPitch + sx_base;
                    uint32_t a0 = 0, a1 = 0, b0 = 0, b1 = 0;
                    std::memcpy(&a0, src + off, 4);
                    std::memcpy(&a1, src + off + 4, 4);
                    std::memcpy(&b0, prev_buf + off, 4);
                    std::memcpy(&b1, prev_buf + off + 4, 4);
                    diff |= (a0 ^ b0) | (a1 ^ b1);
                }
                if (diff == 0u) continue;
            }
            PixelT* tile = tile_row + tx * 64u;
            for (std::size_t ly = 0; ly < 8u; ++ly) {
                const std::size_t off = (sy_base + ly) * kSrcPitch + sx_base;
                const rd::u8* srow = src + off;
                std::memcpy(prev_buf + off, srow, 8u);
                const rd::u8* mrow = kMortonLut.data() + ly * 8u;
                for (std::size_t lx = 0; lx < 8u; ++lx) {
                    tile[mrow[lx]] = lut[srow[lx]];
                }
            }
            row_dirty = true;
        }
        if (row_dirty) {
            if (ty < dirty_ty_min) dirty_ty_min = ty;
            dirty_ty_max = ty;
        }
    }
    prev_valid = true;

    if (dirty_ty_min <= dirty_ty_max) {
        PixelT* flush_ptr = dst + dirty_ty_min * kTilesXTex * 64u;
        const std::size_t flush_bytes =
            (dirty_ty_max - dirty_ty_min + 1u) * kTilesXTex * 64u * sizeof(PixelT);
        GSPGPU_FlushDataCache(flush_ptr, static_cast<::u32>(flush_bytes));
    }
}

bool upload_tex_2d(C3D_Tex& tex, uint16_t tw, uint16_t th, GPU_TEXCOLOR fmt,
                   const void* morton_src, std::size_t bytes,
                   GPU_TEXTURE_WRAP_PARAM wrap, GPU_TEXTURE_FILTER_PARAM filter,
                   bool allow_vram, bool& out_in_vram) {
    out_in_vram = false;
    const bool try_vram = allow_vram && (vramSpaceFree() >= bytes + kVramReserveBytes);
    if (try_vram && C3D_TexInitVRAM(&tex, tw, th, fmt)) {
        C3D_TexSetWrap(&tex, wrap, wrap);
        C3D_TexSetFilter(&tex, filter, filter);
        GSPGPU_FlushDataCache(const_cast<void*>(morton_src), static_cast<::u32>(bytes));
        C3D_TexLoadImage(&tex, morton_src, GPU_TEXFACE_2D, 0);
        // C3D_SyncTextureCopy ends with gspWaitForEvent(PPF, false), which returns immediately
        // if PPF was already latched; wait on the GX queue before the caller overwrites staging.
        gxCmdQueueWait(&__C3D_Context, -1);
        out_in_vram = true;
        return true;
    }
    if (!C3D_TexInit(&tex, tw, th, fmt)) {
        return false;
    }
    C3D_TexSetWrap(&tex, wrap, wrap);
    C3D_TexSetFilter(&tex, filter, filter);
    std::memcpy(tex.data, morton_src, bytes);
    GSPGPU_FlushDataCache(tex.data, static_cast<::u32>(bytes));
    return true;
}

inline void wait_gpu_idle() noexcept {
    if (C3D_FrameBegin(0)) {
        C3D_FrameEnd(0);
    }
}

inline void set_identity_mvp(int uLoc_mvp) noexcept {
    C3D_FVUnifSet(GPU_VERTEX_SHADER, uLoc_mvp + 0, 1.0f, 0.0f, 0.0f, 0.0f);
    C3D_FVUnifSet(GPU_VERTEX_SHADER, uLoc_mvp + 1, 0.0f, 1.0f, 0.0f, 0.0f);
    C3D_FVUnifSet(GPU_VERTEX_SHADER, uLoc_mvp + 2, 0.0f, 0.0f, 1.0f, 0.0f);
    C3D_FVUnifSet(GPU_VERTEX_SHADER, uLoc_mvp + 3, 0.0f, 0.0f, 0.0f, 1.0f);
}

struct PicaVert {
    float x, y, z, w;
    int16_t u, v;
    uint8_t r, g, b, a;
};
static_assert(sizeof(PicaVert) == 24);

enum class MenuDrawState : rd::u8 {
    solid_opaque_2d = 0,
    solid_blend_2d = 1,
    tex_opaque_2d = 2,
    tex_blend_2d = 3,
    tex_cutout_2d = 4,
    solid_opaque_2d_z = 5,
    solid_blend_2d_z = 6,
    tex_opaque_2d_z = 7,
    tex_blend_2d_z = 8,
    solid_opaque_3d = 9,
    solid_blend_3d = 10,
    tex_opaque_3d = 11,
    tex_cutout_3d = 12,
    tex_blend_3d = 13,
};

struct ObjectMvp {
    std::array<float, 4> rows[4];
};

struct MenuBatch {
    rd::u32 first = 0;
    rd::u32 count = 0;
    MenuDrawState state = MenuDrawState::solid_opaque_2d;
    C3D_Tex* tex = nullptr;
    rd::i32 mvp_idx = -1; // -1 = identity
    int pass = 0;         // 0=backdrop, 1=panel, 2=overlay, 3=3d_cars, 4=wipe
};

struct BdTri {
    MenuDrawState state = MenuDrawState::solid_opaque_2d_z;
    C3D_Tex* tex = nullptr;
    PicaVert v0{};
    PicaVert v1{};
    PicaVert v2{};
};

struct CarTri {
    MenuDrawState state = MenuDrawState::solid_opaque_3d;
    C3D_Tex* tex = nullptr;
    PicaVert v0{};
    PicaVert v1{};
    PicaVert v2{};
};

struct BakedMenuCarSlice {
    MenuDrawState state = MenuDrawState::solid_opaque_3d;
    C3D_Tex* tex = nullptr;
    rd::u32 first = 0;
    rd::u32 count = 0;
};

struct BakedMenuCar {
    const rd::u8* mesh_ptr = nullptr;
    std::size_t mesh_size = 0;
    rd::u16 sheet_idx = 0;
    std::vector<PicaVert> verts;
    std::vector<BakedMenuCarSlice> slices;
};

struct CachedPage {
    rd::u8 group = 0; // 0 = backdrop, 1 = menu car models
    rd::u16 sheet = 0;
    rd::u32 page_offset = 0;
    rd::u8 kind = 0;  // 0 = RGBA5551, 1 = shade RGBA4, 2 = transparent RGBA4
    bool in_vram = false;
    C3D_Tex tex{};
};

inline PicaVert make_2d_vert(float lx, float ly, float u_norm, float v_norm,
                             uint8_t r, uint8_t g, uint8_t b, uint8_t a,
                             float x_ndc_scale = 1.0f, float y_ndc_scale = 1.0f,
                             float z_ndc = -0.5f) noexcept {
    const float gl_x = ((lx / kMenuLogicalW) * 2.0f - 1.0f) * x_ndc_scale;
    const float gl_y = (1.0f - (ly / kMenuLogicalH) * 2.0f) * y_ndc_scale;
    return PicaVert{gl_y, -gl_x, z_ndc, 1.0f,
                    pack_uv_s16(u_norm), pack_uv_s16(1.0f - v_norm),
                    r, g, b, a};
}

inline PicaVert make_2d_vert_uv16(float lx, float ly, int16_t su, int16_t sv,
                                  uint8_t r, uint8_t g, uint8_t b, uint8_t a,
                                  float x_ndc_scale = 1.0f, float y_ndc_scale = 1.0f,
                                  float z_ndc = -0.5f) noexcept {
    const float gl_x = ((lx / kMenuLogicalW) * 2.0f - 1.0f) * x_ndc_scale;
    const float gl_y = (1.0f - (ly / kMenuLogicalH) * 2.0f) * y_ndc_scale;
    return PicaVert{gl_y, -gl_x, z_ndc, 1.0f, su, sv, r, g, b, a};
}

inline PicaVert make_ndc_vert(float gl_x, float gl_y, float u_norm, float v_norm,
                              uint8_t r, uint8_t g, uint8_t b, uint8_t a) noexcept {
    return PicaVert{gl_y, -gl_x, -0.5f, 1.0f,
                    pack_uv_s16(u_norm), pack_uv_s16(1.0f - v_norm),
                    r, g, b, a};
}

inline rd::i32 normalize_angle_tenths(rd::i16 a) noexcept {
    rd::i32 v = static_cast<rd::i32>(a);
    if (v < 0) {
        v += ((3599 - v) / 3600) * 3600;
    } else if (v > 3600) {
        v -= ((v - 1) / 3600) * 3600;
    }
    return v;
}

std::array<double, 9> compute_view_mat_f64(const std::array<double, 3>& rot, double zoom) noexcept {
    const double ax = rot[0] * kAngleScale;
    const double ay = rot[1] * kAngleScale;
    const double az = rot[2] * kAngleScale;
    const double cx = std::cos(ax), sx = std::sin(ax);
    const double cy = std::cos(ay), sy = std::sin(ay);
    const double cz = std::cos(az), sz = std::sin(az);
    return {
        -(cz * cy - sx * sy * sz) * zoom,
        (cx * sz) * zoom,
        -(cz * sy + sx * cy * sz) * zoom,

        -(cy * sz + sx * sy * cz),
        -(cx * cz),
        -(sz * sy - sx * cy * cz),

        -(sy * cx),
        sx,
        cy * cx,
    };
}

std::array<float, 9> build_car_matrix_f32(const std::array<double, 9>& cm,
                                          const std::array<rd::u16, 3>& param,
                                          std::span<const rd::f32> sine_table) noexcept {
    if (param[0] == 0 && param[1] == 0 && param[2] == 0) {
        return {
            static_cast<float>(cm[0]), static_cast<float>(-cm[1]), static_cast<float>(cm[2]),
            static_cast<float>(cm[3]), static_cast<float>(-cm[4]), static_cast<float>(cm[5]),
            static_cast<float>(cm[6]), static_cast<float>(-cm[7]), static_cast<float>(cm[8]),
        };
    }

    const rd::i32 yaw = normalize_angle_tenths(static_cast<rd::i16>(param[0]));
    const rd::i32 roll = normalize_angle_tenths(static_cast<rd::i16>(param[1]));
    const rd::i32 pitch = normalize_angle_tenths(static_cast<rd::i16>(param[2]));

    double cy, cr, cp, sy, sr, sp;
    if (sine_table.size() == 8100) {
        const rd::f32* sin_tbl = sine_table.data();
        const rd::f32* cos_tbl = sin_tbl + 900;
        cy = cos_tbl[5400 - yaw];
        cr = cos_tbl[5400 - roll];
        cp = cos_tbl[1800 + pitch];
        sy = sin_tbl[5400 - yaw];
        sr = sin_tbl[5400 - roll];
        sp = sin_tbl[1800 + pitch];
    } else {
        constexpr double kTenthsToRad = 0.1 * 0.017453292519943334;
        const double ay = static_cast<double>(3600 - yaw) * kTenthsToRad;
        const double ar = static_cast<double>(3600 - roll) * kTenthsToRad;
        const double ap = static_cast<double>(pitch) * kTenthsToRad;
        cy = std::cos(ay); sy = std::sin(ay);
        cr = std::cos(ar); sr = std::sin(ar);
        cp = std::cos(ap); sp = std::sin(ap);
    }

    const double t0 = sy * sr;
    const double t1 = sy * cr;
    const double r00 = cr * cp + sp * t0;
    const double r01 = t0 * cp - sp * cr;
    const double r02 = cy * sr;
    const double r10 = -(sp * cy);
    const double r11 = -(cy * cp);
    const double r12 = sy;
    const double r20 = t1 * sp - sr * cp;
    const double r21 = sr * sp + t1 * cp;
    const double r22 = cy * cr;

    return {
        static_cast<float>(r00 * cm[0] + r10 * cm[1] + r20 * cm[2]),
        static_cast<float>(r01 * cm[0] + r11 * cm[1] + r21 * cm[2]),
        static_cast<float>(r02 * cm[0] + r12 * cm[1] + r22 * cm[2]),

        static_cast<float>(r00 * cm[3] + r10 * cm[4] + r20 * cm[5]),
        static_cast<float>(r01 * cm[3] + r11 * cm[4] + r21 * cm[5]),
        static_cast<float>(r02 * cm[3] + r12 * cm[4] + r22 * cm[5]),

        static_cast<float>(r00 * cm[6] + r10 * cm[7] + r20 * cm[8]),
        static_cast<float>(r01 * cm[6] + r11 * cm[7] + r21 * cm[8]),
        static_cast<float>(r02 * cm[6] + r12 * cm[7] + r22 * cm[8]),
    };
}

ObjectMvp build_car_mvp(float cx_scale, float cy_scale, float cx_shift, float cy_shift,
                        const float* m, float bx, float by, float bz, float depth_bias) noexcept {
    const float cz_a = static_cast<float>((kMenuFarW + kMenuNearW) / (kMenuFarW - kMenuNearW));
    const float cz_b = static_cast<float>((-2.0 * kMenuFarW * kMenuNearW) / (kMenuFarW - kMenuNearW));
    // Map Pass 3 cars into upper depth half z_ndc in [-1.0, -0.5] (depth in [0.5, 1.0])
    // so Pass 0 Z-ordered backdrop (depth <= 0.482) never clips spinning cars.
    const float cz_m = -0.5f + 0.25f * (cz_a - 1.0f);
    const float cz_off = 0.25f * cz_b;
    const float bw = bz + depth_bias;
    // PICA200 sideways framebuffer: outpos.x = gl_y, outpos.y = -gl_x.
    // gl_x = cx_scale * xc + cx_shift * w, gl_y = cy_scale * yc + cy_shift * w.
    ObjectMvp out{};
    out.rows[0] = {cy_scale * m[3] + cy_shift * m[6],
                   cy_scale * m[4] + cy_shift * m[7],
                   cy_scale * m[5] + cy_shift * m[8],
                   cy_scale * by + cy_shift * bw};
    out.rows[1] = {-(cx_scale * m[0] + cx_shift * m[6]),
                   -(cx_scale * m[1] + cx_shift * m[7]),
                   -(cx_scale * m[2] + cx_shift * m[8]),
                   -(cx_scale * bx + cx_shift * bw)};
    out.rows[2] = {cz_m * m[6], cz_m * m[7], cz_m * m[8], cz_m * bw + cz_off};
    out.rows[3] = {m[6], m[7], m[8], bw};
    return out;
}

} // namespace

struct CtrMenuRendererPica::Impl {
    bool initialized = false;
    bool resources_ready = false;
    DVLB_s* vsh_dvlb = nullptr;
    shaderProgram_s program{};
    int uLoc_tintClr = -1;
    int uLoc_mvp = -1;
    int uLoc_zBias = -1;
    int uLoc_stereo = -1;
    C3D_AttrInfo attr_info{};

    // Lazily allocated while menu is active; freed before entering a race.
    C3D_BufInfo dyn_buf_info[2]{};
    PicaVert* dyn_vbo[2] = {nullptr, nullptr};
    int vbo_idx = 0;

    C3D_Tex panel_tex{};
    C3D_Tex overlay_tex[2]{};
    int overlay_draw_idx = 0;
    uint32_t last_panel_hash = 0;
    bool panel_hash_valid = false;
    int last_panel_page = -2;
    std::array<rd::i32, 4> last_panel_rect{0, 0, 0, 0};
    uint32_t last_overlay_hash = 0;
    bool overlay_hash_valid = false;
    bool panel_upload_pending = false;
    std::vector<rd::u8> prev_panel_pixels;
    bool prev_panel_valid = false;
    std::vector<rd::u8> prev_overlay_pixels[2];
    bool prev_overlay_valid[2] = {false, false};

    std::deque<CachedPage> pages;
    C3D_Tex* bd_page_lut[64][3]{};
    rd::u8 last_page_group = 0xFFu;
    rd::u16 last_page_sheet = 0xFFFFu;
    rd::u32 last_page_offset = 0xFFFFFFFFu;
    rd::u8 last_page_kind = 0xFFu;
    C3D_Tex* last_page_tex = nullptr;
    rd::u32 vram_page_count = 0;
    bool last_linear_filter = true;

    // LUT tables derived from menu palette.
    rd::hal::Palette256 cached_palette{};
    bool tables_valid = false;
    std::array<rd::enhanced::LutBlendEntry, 256> menu_shade_blend{};
    std::array<rd::enhanced::LutBlendEntry, 256> backdrop_shade_blend{};
    std::array<std::array<uint8_t, 4>, 256> backdrop_shade_u8{};
    std::array<rd::enhanced::LutBlendEntry, 256> backdrop_trans_blend{};
    std::array<std::array<uint8_t, 4>, 256> backdrop_trans_u8{};
    std::array<rd::enhanced::LutBlendEntry, 256> car_trans_blend{};
    std::array<std::array<uint8_t, 4>, 256> car_trans_u8{};
    std::array<uint16_t, 256> panel_lut_rgba4{};
    std::array<uint32_t, 256> menu_shade_lut_rgba8{};
    std::array<uint16_t, 256> page_lut_rgba5551{};
    std::array<uint16_t, 256> bd_shade_lut_rgba4{};
    std::array<uint16_t, 256> bd_trans_lut_rgba4{};
    std::array<uint16_t, 256> car_trans_lut_rgba4{};
    bool car_trans_valid = false;

    std::vector<MenuBatch> batches;
    std::vector<BdTri> bd_opaque_tris;
    std::vector<BdTri> bd_blend_tris;
    std::vector<PicaVert> cached_bd_verts;
    std::vector<MenuBatch> cached_bd_batches;
    uint64_t cached_bd_hash = 0;
    std::size_t cached_bd_pkt_count = 0;
    bool cached_bd_wide = false;
    bool cached_bd_stereo = false;
    bool cached_bd_valid = false;
    std::vector<BakedMenuCar> baked_cars;
    std::vector<ObjectMvp> car_mvps;
    std::vector<float> car_focus_w;
    std::vector<std::array<float, 3>> car_verts_scratch;
    std::vector<CarTri> car_opaque_tris;
    std::vector<CarTri> car_blend_tris;
    ::u32 vp_px = 0, vp_py = 0, vp_pw = 240, vp_ph = 320;
    bool vp_scissor = false;
    PicaMenuStats stats{};

    void release_resources_internal() {
        const bool had = resources_ready || dyn_vbo[0] || dyn_vbo[1] ||
                         panel_tex.data || overlay_tex[0].data || overlay_tex[1].data || !pages.empty();
        if (had) {
            C3D_TexBind(0, nullptr);
            wait_gpu_idle();
            for (auto& p : pages) {
                if (p.tex.data) C3D_TexDelete(&p.tex);
            }
            pages.clear();
            if (panel_tex.data) {
                C3D_TexDelete(&panel_tex);
                panel_tex = {};
            }
            for (int i = 0; i < 2; ++i) {
                if (overlay_tex[i].data) {
                    C3D_TexDelete(&overlay_tex[i]);
                    overlay_tex[i] = {};
                }
            }
            for (int i = 0; i < 2; ++i) {
                if (dyn_vbo[i]) {
                    linearFree(dyn_vbo[i]);
                    dyn_vbo[i] = nullptr;
                }
            }
            log_printf("MENU_PICA", "released resources (lin_free=%lu KiB, vram_free=%lu KiB)",
                       static_cast<unsigned long>(linearSpaceFree() / 1024u),
                       static_cast<unsigned long>(vramSpaceFree() / 1024u));
        }
        vram_page_count = 0;
        std::memset(bd_page_lut, 0, sizeof(bd_page_lut));
        last_page_group = 0xFFu;
        last_page_sheet = 0xFFFFu;
        last_page_offset = 0xFFFFFFFFu;
        last_page_kind = 0xFFu;
        last_page_tex = nullptr;
        last_panel_hash = 0;
        panel_hash_valid = false;
        last_panel_page = -2;
        last_panel_rect = {0, 0, 0, 0};
        last_overlay_hash = 0;
        overlay_hash_valid = false;
        overlay_draw_idx = 0;
        panel_upload_pending = false;
        prev_panel_pixels.clear();
        prev_panel_pixels.shrink_to_fit();
        prev_panel_valid = false;
        for (int i = 0; i < 2; ++i) {
            prev_overlay_pixels[i].clear();
            prev_overlay_pixels[i].shrink_to_fit();
            prev_overlay_valid[i] = false;
        }
        tables_valid = false;
        car_trans_valid = false;
        resources_ready = false;
        batches.clear();
        bd_opaque_tris.clear();
        bd_blend_tris.clear();
        cached_bd_verts.clear();
        cached_bd_batches.clear();
        cached_bd_hash = 0;
        cached_bd_pkt_count = 0;
        cached_bd_valid = false;
        baked_cars.clear();
        car_mvps.clear();
        car_focus_w.clear();
        car_opaque_tris.clear();
        car_blend_tris.clear();
    }

    void update_filter_all(bool linear) {
        if (last_linear_filter == linear) return;
        last_linear_filter = linear;
        const GPU_TEXTURE_FILTER_PARAM f = linear ? GPU_LINEAR : GPU_NEAREST;
        for (auto& p : pages) {
            if (p.tex.data) C3D_TexSetFilter(&p.tex, f, f);
        }
        if (panel_tex.data) C3D_TexSetFilter(&panel_tex, f, f);
        for (int i = 0; i < 2; ++i) {
            if (overlay_tex[i].data) C3D_TexSetFilter(&overlay_tex[i], f, f);
        }
    }

    void ensure_tables(const rd::EngineContext& ctx) {
        const auto& g = ctx.menu_graphics;
        if (tables_valid &&
            std::memcmp(cached_palette.data(), g.palette.data(), sizeof(cached_palette)) == 0 &&
            (car_trans_valid || !g.models || g.models->transparency.size() != 65536)) {
            return;
        }
        cached_palette = g.palette;
        page_lut_rgba5551[0] = pack_rgba5551(cached_palette[0], false);
        for (std::size_t i = 1; i < 256; ++i) {
            page_lut_rgba5551[i] = pack_rgba5551(cached_palette[i], true);
        }

        if (g.shade.size() == 65536) {
            rd::enhanced::fit_lut_blend_table(g.shade, cached_palette, menu_shade_blend);
            // Index 0 in panel_layer / primary_surface is transparent background (no shade blit).
            menu_shade_blend[0] = {0.0f, 0.0f, 0.0f, 1.0f};
            for (std::size_t i = 0; i < 256; ++i) {
                panel_lut_rgba4[i] = pack_rgba4(menu_shade_blend[i]);
                menu_shade_lut_rgba8[i] = pack_rgba8_blend(menu_shade_blend[i]);
            }
        } else {
            menu_shade_lut_rgba8[0] = 0x000000FFu;
            for (std::size_t i = 1; i < 256; ++i) {
                const auto c = cached_palette[i];
                menu_shade_lut_rgba8[i] =
                    (uint32_t(c.r) << 24) | (uint32_t(c.g) << 16) | (uint32_t(c.b) << 8);
            }
        }
        if (g.backdrop) {
            const auto bd_sh = g.backdrop->shade();
            const auto bd_tr = g.backdrop->transparent();
            if (bd_sh.size() == 65536) {
                rd::enhanced::fit_lut_blend_table(bd_sh, cached_palette, backdrop_shade_blend);
                for (std::size_t i = 0; i < 256; ++i) {
                    bd_shade_lut_rgba4[i] = pack_rgba4(backdrop_shade_blend[i]);
                    backdrop_shade_u8[i] = pack_blend_u8(backdrop_shade_blend[i]);
                }
            }
            if (bd_tr.size() == 65536) {
                rd::enhanced::fit_lut_blend_table(bd_tr, cached_palette, backdrop_trans_blend);
                for (std::size_t i = 0; i < 256; ++i) {
                    bd_trans_lut_rgba4[i] = pack_rgba4(backdrop_trans_blend[i]);
                    backdrop_trans_u8[i] = pack_blend_u8(backdrop_trans_blend[i]);
                }
            }
        }
        if (g.models && g.models->transparency.size() == 65536) {
            rd::enhanced::fit_lut_blend_table(g.models->transparency, cached_palette, car_trans_blend);
            for (std::size_t i = 0; i < 256; ++i) {
                car_trans_lut_rgba4[i] = pack_rgba4(car_trans_blend[i]);
                car_trans_u8[i] = pack_blend_u8(car_trans_blend[i]);
            }
            car_trans_valid = true;
        }
        tables_valid = true;
        panel_hash_valid = false;
        overlay_hash_valid = false;
        prev_panel_valid = false;
        prev_overlay_valid[0] = false;
        prev_overlay_valid[1] = false;
        cached_bd_valid = false;
        baked_cars.clear();
    }

    C3D_Tex* get_or_upload_page(const rd::gfx::LisaTextures& textures, rd::u8 group,
                                rd::u16 sheet_idx, rd::u32 page_offset, rd::u8 kind,
                                void* staging = nullptr, bool allow_vram = false) {
        if (group == 0 && page_offset == 0 && sheet_idx < 64u && kind < 3u) {
            if (C3D_Tex* hit = bd_page_lut[sheet_idx][kind]) return hit;
        }
        if (last_page_tex && last_page_group == group && last_page_sheet == sheet_idx &&
            last_page_offset == page_offset && last_page_kind == kind) {
            return last_page_tex;
        }
        for (auto& p : pages) {
            if (p.group == group && p.sheet == sheet_idx &&
                p.page_offset == page_offset && p.kind == kind) {
                if (group == 0 && page_offset == 0 && sheet_idx < 64u && kind < 3u) {
                    bd_page_lut[sheet_idx][kind] = &p.tex;
                }
                last_page_group = group;
                last_page_sheet = sheet_idx;
                last_page_offset = page_offset;
                last_page_kind = kind;
                last_page_tex = &p.tex;
                return last_page_tex;
            }
        }
        if (sheet_idx >= textures.sheets.size()) return nullptr;
        const auto pixels = textures.sheets[sheet_idx].mip_level(0);
        if (page_offset >= pixels.size()) return nullptr;

        const std::size_t avail = std::min<std::size_t>(65536, pixels.size() - page_offset);
        const rd::u8* src = pixels.data() + page_offset;
        const GPU_TEXCOLOR gpu_fmt = (kind == 0) ? GPU_RGBA5551 : GPU_RGBA4;
        const GPU_TEXTURE_FILTER_PARAM f = last_linear_filter ? GPU_LINEAR : GPU_NEAREST;

        const uint16_t* lut = page_lut_rgba5551.data();
        if (kind == 1) {
            lut = (group == 0) ? bd_shade_lut_rgba4.data() : panel_lut_rgba4.data();
        } else if (kind == 2) {
            lut = (group == 0) ? bd_trans_lut_rgba4.data() : car_trans_lut_rgba4.data();
        }

        CachedPage entry{};
        entry.group = group;
        entry.sheet = sheet_idx;
        entry.page_offset = page_offset;
        entry.kind = kind;
        constexpr std::size_t kBytes = 256u * 256u * sizeof(uint16_t);
        const rd::u32 src_h = static_cast<rd::u32>(std::min<std::size_t>(256, (avail + 255u) / 256u));

        if (allow_vram && staging != nullptr) {
            uint16_t* dst = static_cast<uint16_t*>(staging);
            morton_swizzle_rect(src, 256u, src_h, 256u, lut, dst, 256u, 256u);
            if (!upload_tex_2d(entry.tex, 256u, 256u, gpu_fmt, dst, kBytes,
                               GPU_REPEAT, f, true, entry.in_vram)) {
                return nullptr;
            }
        } else {
            if (!C3D_TexInit(&entry.tex, 256, 256, gpu_fmt)) return nullptr;
            C3D_TexSetWrap(&entry.tex, GPU_REPEAT, GPU_REPEAT);
            C3D_TexSetFilter(&entry.tex, f, f);
            uint16_t* dst = static_cast<uint16_t*>(entry.tex.data);
            morton_swizzle_rect(src, 256u, src_h, 256u, lut, dst, 256u, 256u);
            GSPGPU_FlushDataCache(dst, static_cast<::u32>(kBytes));
            entry.in_vram = false;
        }
        if (entry.in_vram) ++vram_page_count;
        pages.push_back(entry);
        C3D_Tex* tex_ptr = &pages.back().tex;
        if (group == 0 && page_offset == 0 && sheet_idx < 64u && kind < 3u) {
            bd_page_lut[sheet_idx][kind] = tex_ptr;
        }
        last_page_group = group;
        last_page_sheet = sheet_idx;
        last_page_offset = page_offset;
        last_page_kind = kind;
        last_page_tex = tex_ptr;
        return tex_ptr;
    }

    void emit_tri(PicaVert* vbo_dst, std::size_t& vert_count, int pass,
                  MenuDrawState st, C3D_Tex* tex, rd::i32 mvp_idx,
                  const PicaVert& a, const PicaVert& b, const PicaVert& c) {
        if (vert_count + 3 > kMaxMenuDynVerts) return;
        if (!batches.empty() && batches.back().pass == pass && batches.back().state == st &&
            batches.back().tex == tex && batches.back().mvp_idx == mvp_idx) {
            batches.back().count += 3;
        } else {
            batches.push_back(MenuBatch{static_cast<rd::u32>(vert_count), 3u, st, tex, mvp_idx, pass});
        }
        vbo_dst[vert_count + 0] = a;
        vbo_dst[vert_count + 1] = b;
        vbo_dst[vert_count + 2] = c;
        vert_count += 3;
    }

    void emit_quad(PicaVert* vbo_dst, std::size_t& vert_count, int pass,
                   MenuDrawState st, C3D_Tex* tex,
                   float x0, float y0, float x1, float y1,
                   float u0, float v0, float u1, float v1,
                   uint8_t r, uint8_t g, uint8_t b, uint8_t a,
                   float x_ndc_scale = 1.0f, float y_ndc_scale = 1.0f) {
        const PicaVert q0 = make_2d_vert(x0, y0, u0, v0, r, g, b, a, x_ndc_scale, y_ndc_scale);
        const PicaVert q1 = make_2d_vert(x1, y0, u1, v0, r, g, b, a, x_ndc_scale, y_ndc_scale);
        const PicaVert q2 = make_2d_vert(x1, y1, u1, v1, r, g, b, a, x_ndc_scale, y_ndc_scale);
        const PicaVert q3 = make_2d_vert(x0, y1, u0, v1, r, g, b, a, x_ndc_scale, y_ndc_scale);
        emit_tri(vbo_dst, vert_count, pass, st, tex, -1, q0, q1, q2);
        emit_tri(vbo_dst, vert_count, pass, st, tex, -1, q0, q2, q3);
    }

    void emit_ndc_quad(PicaVert* vbo_dst, std::size_t& vert_count, int pass,
                       MenuDrawState st, C3D_Tex* tex,
                       float gx0, float gy0, float gx1, float gy1,
                       float u0, float v0, float u1, float v1,
                       uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        const PicaVert q0 = make_ndc_vert(gx0, gy0, u0, v0, r, g, b, a);
        const PicaVert q1 = make_ndc_vert(gx1, gy0, u1, v0, r, g, b, a);
        const PicaVert q2 = make_ndc_vert(gx1, gy1, u1, v1, r, g, b, a);
        const PicaVert q3 = make_ndc_vert(gx0, gy1, u0, v1, r, g, b, a);
        emit_tri(vbo_dst, vert_count, pass, st, tex, -1, q0, q1, q2);
        emit_tri(vbo_dst, vert_count, pass, st, tex, -1, q0, q2, q3);
    }

    void emit_wipe(PicaVert* vbo_dst, std::size_t& vert_count, float progress) {
        if (progress >= 100.0f) return;
        const float ry = std::max(0.0f, 4.0f * progress);
        const float rx = std::max(0.0f, 0.75f * ry * (kMenuLogicalW / kMenuLogicalH));
        constexpr float cx = kMenuLogicalW * 0.5f;
        constexpr float cy = kMenuLogicalH * 0.5f;
        if (rx > 0.0f && ry > 0.0f) {
            const float dx = cx / rx;
            const float dy = cy / ry;
            if (dx * dx + dy * dy <= 0.96f) return;
        }
        if (rx <= 0.5f || ry <= 0.5f) {
            emit_quad(vbo_dst, vert_count, 4, MenuDrawState::solid_blend_2d, nullptr,
                      0.0f, 0.0f, kMenuLogicalW, kMenuLogicalH, 0, 0, 0, 0,
                      0.0f, 0.0f, 0.0f, 0.0f);
            return;
        }
        const float feather = 12.0f;
        const float in_rx = std::max(0.0f, rx - feather);
        const float in_ry = std::max(0.0f, ry - feather);
        const float far_r = std::sqrt(cx * cx + cy * cy) + 16.0f;
        constexpr int kSegs = 40;
        constexpr float kTwoPi = 6.28318530717958647692f;
        for (int i = 0; i < kSegs; ++i) {
            const float a0 = (static_cast<float>(i) / static_cast<float>(kSegs)) * kTwoPi;
            const float a1 = (static_cast<float>(i + 1) / static_cast<float>(kSegs)) * kTwoPi;
            const float c0 = std::cos(a0), s0 = std::sin(a0);
            const float c1 = std::cos(a1), s1 = std::sin(a1);
            const PicaVert p_in0 = make_2d_vert(cx + in_rx * c0, cy + in_ry * s0, 0, 0, 0, 0, 0, 255);
            const PicaVert p_in1 = make_2d_vert(cx + in_rx * c1, cy + in_ry * s1, 0, 0, 0, 0, 0, 255);
            const PicaVert p_mid0 = make_2d_vert(cx + rx * c0, cy + ry * s0, 0, 0, 0, 0, 0, 0);
            const PicaVert p_mid1 = make_2d_vert(cx + rx * c1, cy + ry * s1, 0, 0, 0, 0, 0, 0);
            const PicaVert p_far0 = make_2d_vert(cx + far_r * c0, cy + far_r * s0, 0, 0, 0, 0, 0, 0);
            const PicaVert p_far1 = make_2d_vert(cx + far_r * c1, cy + far_r * s1, 0, 0, 0, 0, 0, 0);
            emit_tri(vbo_dst, vert_count, 4, MenuDrawState::solid_blend_2d, nullptr, -1, p_in0, p_mid0, p_mid1);
            emit_tri(vbo_dst, vert_count, 4, MenuDrawState::solid_blend_2d, nullptr, -1, p_in0, p_mid1, p_in1);
            emit_tri(vbo_dst, vert_count, 4, MenuDrawState::solid_blend_2d, nullptr, -1, p_mid0, p_far0, p_far1);
            emit_tri(vbo_dst, vert_count, 4, MenuDrawState::solid_blend_2d, nullptr, -1, p_mid0, p_far1, p_mid1);
        }
    }
};

CtrMenuRendererPica::CtrMenuRendererPica() : impl_(std::make_unique<Impl>()) {}

CtrMenuRendererPica::~CtrMenuRendererPica() {
    shutdown();
}

bool CtrMenuRendererPica::init() {
    if (impl_->initialized) return true;
    impl_->vsh_dvlb = DVLB_ParseFile(
        const_cast<::u32*>(reinterpret_cast<const ::u32*>(rd_pica_race3d_vsh_shbin)),
        rd_pica_race3d_vsh_shbin_size);
    if (!impl_->vsh_dvlb) return false;
    shaderProgramInit(&impl_->program);
    shaderProgramSetVsh(&impl_->program, &impl_->vsh_dvlb->DVLE[0]);
    impl_->uLoc_tintClr = shaderInstanceGetUniformLocation(impl_->program.vertexShader, "tintClr");
    impl_->uLoc_mvp = shaderInstanceGetUniformLocation(impl_->program.vertexShader, "mvp");
    impl_->uLoc_zBias = shaderInstanceGetUniformLocation(impl_->program.vertexShader, "zBias");
    impl_->uLoc_stereo = shaderInstanceGetUniformLocation(impl_->program.vertexShader, "stereo");
    AttrInfo_Init(&impl_->attr_info);
    AttrInfo_AddLoader(&impl_->attr_info, 0, GPU_FLOAT, 4);
    AttrInfo_AddLoader(&impl_->attr_info, 1, GPU_SHORT, 2);
    AttrInfo_AddLoader(&impl_->attr_info, 2, GPU_UNSIGNED_BYTE, 4);
    impl_->batches.reserve(256);
    impl_->car_mvps.reserve(4);
    impl_->car_focus_w.reserve(4);
    impl_->initialized = true;
    return true;
}

void CtrMenuRendererPica::shutdown() {
    if (!impl_) return;
    impl_->release_resources_internal();
    if (impl_->vsh_dvlb) {
        shaderProgramFree(&impl_->program);
        DVLB_Free(impl_->vsh_dvlb);
        impl_->vsh_dvlb = nullptr;
    }
    impl_->initialized = false;
}

void CtrMenuRendererPica::release_resources() {
    if (impl_) impl_->release_resources_internal();
}

bool CtrMenuRendererPica::ensure_ready(const rd::EngineContext& ctx, bool linear_filter) {
    if (!impl_->initialized) return false;
    const auto& g = ctx.menu_graphics;
    if (!g.backdrop) return false;

    impl_->last_linear_filter = linear_filter;
    impl_->ensure_tables(ctx);

    if (impl_->resources_ready) {
        impl_->update_filter_all(linear_filter);
        return true;
    }

    const std::size_t dyn_bytes = kMaxMenuDynVerts * sizeof(PicaVert);
    for (int i = 0; i < 2; ++i) {
        impl_->dyn_vbo[i] = static_cast<PicaVert*>(linearAlloc(dyn_bytes));
        if (!impl_->dyn_vbo[i]) {
            impl_->release_resources_internal();
            return false;
        }
        BufInfo_Init(&impl_->dyn_buf_info[i]);
        BufInfo_Add(&impl_->dyn_buf_info[i], impl_->dyn_vbo[i], sizeof(PicaVert), 3, 0x210);
    }

    const GPU_TEXTURE_FILTER_PARAM f = linear_filter ? GPU_LINEAR : GPU_NEAREST;
    if (!C3D_TexInit(&impl_->panel_tex, 512, 256, GPU_RGBA4) ||
        !C3D_TexInit(&impl_->overlay_tex[0], 512, 256, GPU_RGBA8) ||
        !C3D_TexInit(&impl_->overlay_tex[1], 512, 256, GPU_RGBA8)) {
        impl_->release_resources_internal();
        return false;
    }
    C3D_TexSetWrap(&impl_->panel_tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
    C3D_TexSetFilter(&impl_->panel_tex, f, f);
    std::fill_n(static_cast<uint16_t*>(impl_->panel_tex.data), 512u * 256u, uint16_t{0x000Fu});
    GSPGPU_FlushDataCache(impl_->panel_tex.data, 512u * 256u * sizeof(uint16_t));

    for (int i = 0; i < 2; ++i) {
        C3D_TexSetWrap(&impl_->overlay_tex[i], GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
        C3D_TexSetFilter(&impl_->overlay_tex[i], f, f);
        std::fill_n(static_cast<uint32_t*>(impl_->overlay_tex[i].data), 512u * 256u, uint32_t{0x000000FFu});
        GSPGPU_FlushDataCache(impl_->overlay_tex[i].data, 512u * 256u * sizeof(uint32_t));
        impl_->prev_overlay_pixels[i].assign(320u * 200u, 0u);
        impl_->prev_overlay_valid[i] = false;
    }
    impl_->overlay_draw_idx = 0;

    impl_->prev_panel_pixels.assign(320u * 200u, 0u);
    impl_->prev_panel_valid = false;

    // Pre-upload backdrop & car model textures into VRAM (with FCRAM fallback).
    void* staging = linearAlloc(kStagingBytes);
    const auto& bd_tex = g.backdrop->textures();
    for (std::size_t si = 0; si < bd_tex.sheets.size(); ++si) {
        impl_->get_or_upload_page(bd_tex, 0, static_cast<rd::u16>(si), 0, 0, staging, true);
    }
    if (g.models) {
        const auto& car_tex = g.models->scene.textures;
        for (std::size_t si = 0; si < car_tex.sheets.size(); ++si) {
            const auto pixels = car_tex.sheets[si].mip_level(0);
            for (std::size_t off = 0; off < pixels.size(); off += 65536u) {
                impl_->get_or_upload_page(car_tex, 1, static_cast<rd::u16>(si),
                                          static_cast<rd::u32>(off), 0, staging, true);
            }
        }
    }
    if (staging) linearFree(staging);

    impl_->resources_ready = true;
    log_printf("MENU_PICA", "ready (pages=%lu/%lu vram, lin_free=%lu KiB, vram_free=%lu KiB)",
               static_cast<unsigned long>(impl_->pages.size()),
               static_cast<unsigned long>(impl_->vram_page_count),
               static_cast<unsigned long>(linearSpaceFree() / 1024u),
               static_cast<unsigned long>(vramSpaceFree() / 1024u));
    return true;
}

bool CtrMenuRendererPica::prepare_frame(const rd::EngineContext& ctx, bool wide_aspect,
                                        bool linear_filter, bool stereo_active) {
    if (!impl_->initialized || !impl_->resources_ready) return false;
    const auto& g = ctx.menu_graphics;
    if (!g.backdrop) return false;

    const ::u64 t0 = svcGetSystemTick();
    (void)linear_filter; // Applied in commit_gpu_uploads() once PICA200 is idle.
    impl_->ensure_tables(ctx);
    impl_->batches.clear();
    impl_->car_mvps.clear();
    impl_->car_focus_w.clear();

    const int canvas_x = wide_aspect ? 0 : 40;
    const int canvas_w = wide_aspect ? 400 : 320;
    impl_->vp_px = 0;
    impl_->vp_py = static_cast<::u32>(400 - (canvas_x + canvas_w));
    impl_->vp_pw = static_cast<::u32>(kCanvasH);
    impl_->vp_ph = static_cast<::u32>(canvas_w);
    impl_->vp_scissor = (canvas_w < 400);

    PicaVert* vbo_dst = impl_->dyn_vbo[impl_->vbo_idx];
    std::size_t vert_count = 0;
    constexpr float kInv256 = 1.0f / 256.0f;
    constexpr float kInv65536 = 1.0f / 65536.0f;

    // Full-bleed cover mapping for animated backdrop (matches Linux BackdropAspect::cover):
    // 400/320 = 1.25x vertical scale keeps 4:3 background proportions un-stretched across 400x240.
    // Slightly overscale horizontally when stereo is active so recessed parallax never exposes an edge.
    const float bg_x_scale = stereo_active ? 1.03f : 1.0f;
    const float bg_y_scale = wide_aspect ? 1.25f : 1.0f;
    // Centered 4:3 safe area for menu chrome, panels, overlay, and 3D spinning cars.
    const float ui_x_scale = wide_aspect ? (320.0f / 400.0f) : 1.0f;

    // Pass 0: MenuBackdrop (Z-ordered painter's exact batching + cross-frame cache).
    // Each packet k gets strictly increasing depth (-z_k in [0.002, 0.482]), so opaque
    // triangles can be sorted by (state, tex) to collapse ~246-439 batches down to ~15-35
    // while preserving exact painter's order with Pass 3 cars above depth 0.5.
    const auto& pal = impl_->cached_palette;
    const auto& bd_tex = g.backdrop->textures();
    const auto bd_packets = g.backdrop->packets();
    const uint64_t bd_hash = hash_backdrop_packets(bd_packets);
    if (!impl_->cached_bd_valid || bd_hash != impl_->cached_bd_hash ||
        bd_packets.size() != impl_->cached_bd_pkt_count ||
        wide_aspect != impl_->cached_bd_wide || stereo_active != impl_->cached_bd_stereo) {
        impl_->cached_bd_verts.clear();
        impl_->cached_bd_batches.clear();
        impl_->bd_opaque_tris.clear();
        impl_->bd_blend_tris.clear();

        auto push_bd_cached = [&](MenuDrawState st, C3D_Tex* tex,
                                  const PicaVert& a, const PicaVert& b, const PicaVert& c) {
            const rd::u32 first = static_cast<rd::u32>(impl_->cached_bd_verts.size());
            if (!impl_->cached_bd_batches.empty() && impl_->cached_bd_batches.back().state == st &&
                impl_->cached_bd_batches.back().tex == tex) {
                impl_->cached_bd_batches.back().count += 3;
            } else {
                impl_->cached_bd_batches.push_back(MenuBatch{first, 3u, st, tex, -1, 0});
            }
            impl_->cached_bd_verts.push_back(a);
            impl_->cached_bd_verts.push_back(b);
            impl_->cached_bd_verts.push_back(c);
        };

        const float z_step = 0.480f / static_cast<float>(bd_packets.size() + 2u);
        for (std::size_t k = 0; k < bd_packets.size(); ++k) {
            const auto& cmd = bd_packets[k];
            const float z_k = -(0.002f + static_cast<float>(k + 1u) * z_step);
            if (cmd.opcode == 0) {
                const auto c = pal[cmd.payload & 255u];
                const float z_clr = (k == 0) ? -0.001f : z_k;
                const PicaVert q0 = make_2d_vert(0.0f, 0.0f, 0, 0, c.r, c.g, c.b, 255, 1.0f, 1.0f, z_clr);
                const PicaVert q1 = make_2d_vert(kMenuLogicalW, 0.0f, 0, 0, c.r, c.g, c.b, 255, 1.0f, 1.0f, z_clr);
                const PicaVert q2 = make_2d_vert(kMenuLogicalW, kMenuLogicalH, 0, 0, c.r, c.g, c.b, 255, 1.0f, 1.0f, z_clr);
                const PicaVert q3 = make_2d_vert(0.0f, kMenuLogicalH, 0, 0, c.r, c.g, c.b, 255, 1.0f, 1.0f, z_clr);
                if (k == 0) {
                    // Keep clear quad at bi == 0 with solid_opaque_2d so draw_prepared leaves it unshifted in 3D.
                    push_bd_cached(MenuDrawState::solid_opaque_2d, nullptr, q0, q1, q2);
                    push_bd_cached(MenuDrawState::solid_opaque_2d, nullptr, q0, q2, q3);
                } else {
                    impl_->bd_opaque_tris.push_back(BdTri{MenuDrawState::solid_opaque_2d_z, nullptr, q0, q1, q2});
                    impl_->bd_opaque_tris.push_back(BdTri{MenuDrawState::solid_opaque_2d_z, nullptr, q0, q2, q3});
                }
            } else if (cmd.opcode == 15 || cmd.opcode == 16) {
                const auto c = pal[cmd.payload & 255u];
                const PicaVert v0 = make_2d_vert(cmd.vertices[0].x * kInv256, cmd.vertices[0].y * kInv256, 0, 0, c.r, c.g, c.b, 255, bg_x_scale, bg_y_scale, z_k);
                const PicaVert v1 = make_2d_vert(cmd.vertices[1].x * kInv256, cmd.vertices[1].y * kInv256, 0, 0, c.r, c.g, c.b, 255, bg_x_scale, bg_y_scale, z_k);
                const PicaVert v2 = make_2d_vert(cmd.vertices[2].x * kInv256, cmd.vertices[2].y * kInv256, 0, 0, c.r, c.g, c.b, 255, bg_x_scale, bg_y_scale, z_k);
                impl_->bd_opaque_tris.push_back(BdTri{MenuDrawState::solid_opaque_2d_z, nullptr, v0, v1, v2});
            } else if (cmd.opcode == 19 || cmd.opcode == 20) {
                const bool is_trans = (cmd.lookup == rd::gfx::LisaLookup::transparency);
                const auto& tbl = is_trans ? impl_->backdrop_trans_u8 : impl_->backdrop_shade_u8;
                const auto& e = tbl[cmd.payload & 255u];
                const PicaVert v0 = make_2d_vert(cmd.vertices[0].x * kInv256, cmd.vertices[0].y * kInv256, 0, 0, e[0], e[1], e[2], e[3], bg_x_scale, bg_y_scale, z_k);
                const PicaVert v1 = make_2d_vert(cmd.vertices[1].x * kInv256, cmd.vertices[1].y * kInv256, 0, 0, e[0], e[1], e[2], e[3], bg_x_scale, bg_y_scale, z_k);
                const PicaVert v2 = make_2d_vert(cmd.vertices[2].x * kInv256, cmd.vertices[2].y * kInv256, 0, 0, e[0], e[1], e[2], e[3], bg_x_scale, bg_y_scale, z_k);
                impl_->bd_blend_tris.push_back(BdTri{MenuDrawState::solid_blend_2d_z, nullptr, v0, v1, v2});
            } else if (cmd.opcode == 17) {
                C3D_Tex* tex = impl_->get_or_upload_page(bd_tex, 0, static_cast<rd::u16>(cmd.sheet),
                                                         cmd.page_offset, 0);
                if (!tex) continue;
                const PicaVert v0 = make_2d_vert_uv16(cmd.vertices[0].x * kInv256, cmd.vertices[0].y * kInv256,
                                                      pack_uv_fp16_s16(cmd.uv[0]), pack_uv_fp16_s16(65536 - cmd.uv[1]),
                                                      255, 255, 255, 255, bg_x_scale, bg_y_scale, z_k);
                const PicaVert v1 = make_2d_vert_uv16(cmd.vertices[1].x * kInv256, cmd.vertices[1].y * kInv256,
                                                      pack_uv_fp16_s16(cmd.uv[2]), pack_uv_fp16_s16(65536 - cmd.uv[3]),
                                                      255, 255, 255, 255, bg_x_scale, bg_y_scale, z_k);
                const PicaVert v2 = make_2d_vert_uv16(cmd.vertices[2].x * kInv256, cmd.vertices[2].y * kInv256,
                                                      pack_uv_fp16_s16(cmd.uv[4]), pack_uv_fp16_s16(65536 - cmd.uv[5]),
                                                      255, 255, 255, 255, bg_x_scale, bg_y_scale, z_k);
                impl_->bd_opaque_tris.push_back(BdTri{MenuDrawState::tex_opaque_2d_z, tex, v0, v1, v2});
            } else if (cmd.opcode == 18) {
                const rd::u8 kind = (cmd.lookup == rd::gfx::LisaLookup::transparency) ? 2u : 1u;
                C3D_Tex* tex = impl_->get_or_upload_page(bd_tex, 0, static_cast<rd::u16>(cmd.sheet),
                                                         cmd.page_offset, kind);
                if (!tex) continue;
                const PicaVert v0 = make_2d_vert_uv16(cmd.vertices[0].x * kInv256, cmd.vertices[0].y * kInv256,
                                                      pack_uv_fp16_s16(cmd.uv[0]), pack_uv_fp16_s16(65536 - cmd.uv[1]),
                                                      255, 255, 255, 255, bg_x_scale, bg_y_scale, z_k);
                const PicaVert v1 = make_2d_vert_uv16(cmd.vertices[1].x * kInv256, cmd.vertices[1].y * kInv256,
                                                      pack_uv_fp16_s16(cmd.uv[2]), pack_uv_fp16_s16(65536 - cmd.uv[3]),
                                                      255, 255, 255, 255, bg_x_scale, bg_y_scale, z_k);
                const PicaVert v2 = make_2d_vert_uv16(cmd.vertices[2].x * kInv256, cmd.vertices[2].y * kInv256,
                                                      pack_uv_fp16_s16(cmd.uv[4]), pack_uv_fp16_s16(65536 - cmd.uv[5]),
                                                      255, 255, 255, 255, bg_x_scale, bg_y_scale, z_k);
                impl_->bd_blend_tris.push_back(BdTri{MenuDrawState::tex_blend_2d_z, tex, v0, v1, v2});
            } else if (cmd.opcode == 7) {
                const rd::u8 kind = (cmd.lookup == rd::gfx::LisaLookup::transparency) ? 2u : 1u;
                C3D_Tex* tex = impl_->get_or_upload_page(bd_tex, 0, static_cast<rd::u16>(cmd.sheet),
                                                         cmd.page_offset, kind);
                if (!tex) continue;
                RdQuadCorner pts[6]{};
                rd_quad_triangles(cmd.vertices[0].x, cmd.vertices[0].y, cmd.half_u, cmd.half_v,
                                  cmd.uv.data(), cmd.width, cmd.u_axis_y, cmd.v_axis_x, cmd.height, pts);
                for (int ti = 0; ti < 6; ti += 3) {
                    const PicaVert v0 = make_2d_vert(pts[ti + 0].x * kInv256, pts[ti + 0].y * kInv256,
                                                     pts[ti + 0].u * kInv65536, pts[ti + 0].v * kInv65536, 255, 255, 255, 255, bg_x_scale, bg_y_scale, z_k);
                    const PicaVert v1 = make_2d_vert(pts[ti + 1].x * kInv256, pts[ti + 1].y * kInv256,
                                                     pts[ti + 1].u * kInv65536, pts[ti + 1].v * kInv65536, 255, 255, 255, 255, bg_x_scale, bg_y_scale, z_k);
                    const PicaVert v2 = make_2d_vert(pts[ti + 2].x * kInv256, pts[ti + 2].y * kInv256,
                                                     pts[ti + 2].u * kInv65536, pts[ti + 2].v * kInv65536, 255, 255, 255, 255, bg_x_scale, bg_y_scale, z_k);
                    impl_->bd_blend_tris.push_back(BdTri{MenuDrawState::tex_blend_2d_z, tex, v0, v1, v2});
                }
            }
        }

        // Opaque backdrop triangles carry exact painter's order in Z, so sort freely by (state, tex).
        std::sort(impl_->bd_opaque_tris.begin(), impl_->bd_opaque_tris.end(),
                  [](const BdTri& a, const BdTri& b) {
                      if (a.state != b.state) return static_cast<rd::u8>(a.state) < static_cast<rd::u8>(b.state);
                      return a.tex < b.tex;
                  });
        for (const auto& t : impl_->bd_opaque_tris) {
            push_bd_cached(t.state, t.tex, t.v0, t.v1, t.v2);
        }
        // Keep blended backdrop triangles in exact packet order (depth-tested, no depth write).
        for (const auto& t : impl_->bd_blend_tris) {
            push_bd_cached(t.state, t.tex, t.v0, t.v1, t.v2);
        }
        impl_->cached_bd_hash = bd_hash;
        impl_->cached_bd_pkt_count = bd_packets.size();
        impl_->cached_bd_wide = wide_aspect;
        impl_->cached_bd_stereo = stereo_active;
        impl_->cached_bd_valid = true;
    }

    if (!impl_->cached_bd_verts.empty() && vert_count < kMaxMenuDynVerts) {
        const std::size_t avail_verts = kMaxMenuDynVerts - vert_count;
        const std::size_t copy_verts = std::min(impl_->cached_bd_verts.size(), avail_verts);
        std::memcpy(vbo_dst + vert_count, impl_->cached_bd_verts.data(), copy_verts * sizeof(PicaVert));
        const rd::u32 base_v = static_cast<rd::u32>(vert_count);
        for (const auto& b : impl_->cached_bd_batches) {
            if (b.first >= copy_verts) break;
            const rd::u32 cnt = std::min<rd::u32>(b.count, static_cast<rd::u32>(copy_verts - b.first));
            if (cnt == 0) break;
            impl_->batches.push_back(MenuBatch{base_v + b.first, cnt, b.state, b.tex, -1, 0});
        }
        vert_count += copy_verts;
    }

    // Pass 1: panel_layer (hash-cached 512x256 GPU_RGBA4).
    const auto& pr = g.panel_rect;
    if (pr[3] > pr[1] && pr[2] >= pr[0] && g.panel_layer.size() >= 320u * 200u) {
        const rd::i32 py0 = std::clamp<rd::i32>(pr[1], 0, 200);
        const rd::i32 py1 = std::clamp<rd::i32>(pr[3], 0, 200);
        const std::size_t hash_off = static_cast<std::size_t>(py0) * 320u;
        const std::size_t hash_len = (py1 > py0) ? (static_cast<std::size_t>(py1 - py0) * 320u) : 0u;
        const uint32_t ph = fnv1a_hash_u32(g.panel_layer.data() + hash_off, hash_len);
        const bool rect_changed = (pr[0] != impl_->last_panel_rect[0] ||
                                   pr[1] != impl_->last_panel_rect[1] ||
                                   pr[2] != impl_->last_panel_rect[2] ||
                                   pr[3] != impl_->last_panel_rect[3]);
        if (!impl_->panel_hash_valid || ph != impl_->last_panel_hash ||
            g.panel_page != impl_->last_panel_page || rect_changed) {
            impl_->panel_hash_valid = true;
            impl_->last_panel_hash = ph;
            impl_->last_panel_page = g.panel_page;
            impl_->last_panel_rect = {pr[0], pr[1], pr[2], pr[3]};
            impl_->panel_upload_pending = true;
        }
        const float x0 = static_cast<float>(pr[0]);
        const float y0 = static_cast<float>(pr[1]);
        const float x1 = static_cast<float>(pr[2] + 1);
        const float y1 = static_cast<float>(pr[3]);
        impl_->emit_quad(vbo_dst, vert_count, 1, MenuDrawState::tex_blend_2d, &impl_->panel_tex,
                         x0, y0, x1, y1,
                         x0 / 512.0f, y0 / 256.0f, x1 / 512.0f, y1 / 256.0f,
                         255, 255, 255, 255, ui_x_scale, 1.0f);
    }

    // Pass 2: primary_surface.pixels overlay (logo, flags, previews, selection, corners, notices).
    // Double-buffered so dirty-tile Morton swizzling runs inside prepare_frame() overlapping Frame N-1.
    if (ctx.primary_surface.pixels.size() >= 320u * 200u) {
        const uint32_t oh = fnv1a_hash_u32(ctx.primary_surface.pixels.data(), 320u * 200u);
        if (!impl_->overlay_hash_valid || oh != impl_->last_overlay_hash) {
            const int dst_idx = impl_->overlay_draw_idx ^ 1;
            if (impl_->overlay_tex[dst_idx].data &&
                impl_->prev_overlay_pixels[dst_idx].size() == 320u * 200u) {
                morton_swizzle_320x200_dirty(ctx.primary_surface.pixels.data(),
                                             impl_->prev_overlay_pixels[dst_idx].data(),
                                             impl_->prev_overlay_valid[dst_idx],
                                             impl_->menu_shade_lut_rgba8.data(),
                                             static_cast<uint32_t*>(impl_->overlay_tex[dst_idx].data));
                impl_->overlay_draw_idx = dst_idx;
            }
            impl_->overlay_hash_valid = true;
            impl_->last_overlay_hash = oh;
        }
        C3D_Tex* cur_ov_tex = &impl_->overlay_tex[impl_->overlay_draw_idx];
        if (!wide_aspect) {
            impl_->emit_quad(vbo_dst, vert_count, 2, MenuDrawState::tex_blend_2d, cur_ov_tex,
                             0.0f, 0.0f, kMenuLogicalW, kMenuLogicalH,
                             0.0f, 0.0f, 320.0f / 512.0f, 200.0f / 256.0f,
                             255, 255, 255, 255);
        } else {
            // Centered 4:3 UI excluding the 4 20x20 corner squares so they never float at x=40/360.
            impl_->emit_quad(vbo_dst, vert_count, 2, MenuDrawState::tex_blend_2d, cur_ov_tex,
                             20.0f, 0.0f, 300.0f, 20.0f,
                             20.0f / 512.0f, 0.0f, 300.0f / 512.0f, 20.0f / 256.0f,
                             255, 255, 255, 255, ui_x_scale, 1.0f);
            impl_->emit_quad(vbo_dst, vert_count, 2, MenuDrawState::tex_blend_2d, cur_ov_tex,
                             0.0f, 20.0f, 320.0f, 180.0f,
                             0.0f, 20.0f / 256.0f, 320.0f / 512.0f, 180.0f / 256.0f,
                             255, 255, 255, 255, ui_x_scale, 1.0f);
            impl_->emit_quad(vbo_dst, vert_count, 2, MenuDrawState::tex_blend_2d, cur_ov_tex,
                             20.0f, 180.0f, 300.0f, 200.0f,
                             20.0f / 512.0f, 180.0f / 256.0f, 300.0f / 512.0f, 200.0f / 256.0f,
                             255, 255, 255, 255, ui_x_scale, 1.0f);

            // Re-anchor the 4 20x20 corners flush to the outer 400x240 edges at uniform 1.2x (24x24 px).
            constexpr float kCnrW = (24.0f / 400.0f) * 2.0f; // 0.12
            constexpr float kCnrH = (24.0f / 240.0f) * 2.0f; // 0.20
            impl_->emit_ndc_quad(vbo_dst, vert_count, 2, MenuDrawState::tex_blend_2d, cur_ov_tex,
                                 -1.0f, 1.0f, -1.0f + kCnrW, 1.0f - kCnrH,
                                 0.0f, 0.0f, 20.0f / 512.0f, 20.0f / 256.0f,
                                 255, 255, 255, 255);
            impl_->emit_ndc_quad(vbo_dst, vert_count, 2, MenuDrawState::tex_blend_2d, cur_ov_tex,
                                 1.0f - kCnrW, 1.0f, 1.0f, 1.0f - kCnrH,
                                 300.0f / 512.0f, 0.0f, 320.0f / 512.0f, 20.0f / 256.0f,
                                 255, 255, 255, 255);
            impl_->emit_ndc_quad(vbo_dst, vert_count, 2, MenuDrawState::tex_blend_2d, cur_ov_tex,
                                 -1.0f, -1.0f + kCnrH, -1.0f + kCnrW, -1.0f,
                                 0.0f, 180.0f / 256.0f, 20.0f / 512.0f, 200.0f / 256.0f,
                                 255, 255, 255, 255);
            impl_->emit_ndc_quad(vbo_dst, vert_count, 2, MenuDrawState::tex_blend_2d, cur_ov_tex,
                                 1.0f - kCnrW, -1.0f + kCnrH, 1.0f, -1.0f,
                                 300.0f / 512.0f, 180.0f / 256.0f, 320.0f / 512.0f, 200.0f / 256.0f,
                                 255, 255, 255, 255);
        }
    }

    // Pass 3: MenuModels 3D spinning cars (page 16 / 17).
    const int page = ctx.menu.active_page;
    if ((page == 16 || page == 17) && g.models && g.models->pass_count > 0) {
        const auto& md = *g.models;
        const auto& cam = md.scene.camera;
        const float cx_scale = 2.0f * static_cast<float>(cam.projection_scale_x) / kMenuLogicalW * ui_x_scale;
        const float cy_scale = -2.0f * static_cast<float>(cam.projection_scale_y) / kMenuLogicalH;
        const float depth_bias = static_cast<float>(cam.depth_bias);

        for (int pi = 0; pi < md.pass_count && pi < 4; ++pi) {
            const auto& car_desc = md.car(md.passes[pi].model);
            const rd::u32 obj_idx = car_desc.object.value;
            if (obj_idx >= md.scene.spatial_objects.size()) continue;
            const auto& obj = md.scene.spatial_objects[obj_idx];
            if (obj.binding.mesh.empty()) continue;

            const float cx_shift = (2.0f * static_cast<float>(md.passes[pi].x) / kMenuLogicalW - 1.0f) * ui_x_scale;
            const float cy_shift = 1.0f - 2.0f * static_cast<float>(md.passes[pi].y) / kMenuLogicalH;

            const auto& cpos = md.pass_cam_pos[pi];
            const auto& crot = md.pass_cam_rot[pi];
            const auto vm = compute_view_mat_f64(crot, cam.zoom);
            const std::array<rd::u16, 3> car_param = {
                obj.parameter[0], md.pass_car_angle[pi], obj.parameter[2],
            };
            const auto om = build_car_matrix_f32(vm, car_param, md.scene.sine);
            const double rx = static_cast<double>(obj.position[0]) - cpos[0];
            const double ry = static_cast<double>(obj.position[1]) - cpos[1];
            const double rz = static_cast<double>(obj.position[2]) - cpos[2];
            const float bx = static_cast<float>(vm[0] * rx + vm[1] * ry + vm[2] * rz);
            const float by = static_cast<float>(vm[3] * rx + vm[4] * ry + vm[5] * rz);
            const float bz = static_cast<float>(vm[6] * rx + vm[7] * ry + vm[8] * rz);

            const rd::i32 mvp_idx = static_cast<rd::i32>(impl_->car_mvps.size());
            impl_->car_mvps.push_back(build_car_mvp(cx_scale, cy_scale, cx_shift, cy_shift,
                                                    om.data(), bx, by, bz, depth_bias));
            impl_->car_focus_w.push_back(std::clamp(bz + depth_bias, 200.0f, 4000.0f));

            const rd::u16 sheet_idx = static_cast<rd::u16>(obj.binding.texture_sheet);
            const rd::u8* mesh_ptr = obj.binding.mesh.data();
            const std::size_t mesh_size = obj.binding.mesh.size();
            const BakedMenuCar* baked = nullptr;
            for (const auto& bc : impl_->baked_cars) {
                if (bc.mesh_ptr == mesh_ptr && bc.mesh_size == mesh_size && bc.sheet_idx == sheet_idx) {
                    baked = &bc;
                    break;
                }
            }
            if (!baked) {
                const rd::u8* cur = mesh_ptr;
                const rd::u8* end = cur + mesh_size;
                rd::u32 vcount = 0, pcount = 0;
                if (!read_u32_ptr(cur, end, vcount) || !read_u32_ptr(cur, end, pcount) ||
                    vcount > static_cast<rd::u32>(end - cur) / 12u) {
                    continue;
                }
                auto& verts = impl_->car_verts_scratch;
                verts.resize(vcount);
                for (rd::u32 vi = 0; vi < vcount; ++vi) {
                    rd::i32 vx = 0, vy = 0, vz = 0;
                    read_i32_ptr(cur, end, vx);
                    read_i32_ptr(cur, end, vy);
                    read_i32_ptr(cur, end, vz);
                    verts[vi] = {static_cast<float>(vx), static_cast<float>(vy), static_cast<float>(vz)};
                }
                impl_->car_opaque_tris.clear();
                impl_->car_blend_tris.clear();
                for (rd::u32 fi = 0; fi < pcount; ++fi) {
                    rd::u32 header = 0;
                    if (!read_u32_ptr(cur, end, header)) break;
                    const rd::u8 op = static_cast<rd::u8>(header);
                    const rd::i32 nv = polygon_vertex_count(op);
                    if (nv == 0) break;
                    rd::u32 vi[3]{};
                    bool ok = true;
                    for (rd::i32 j = 0; j < nv; ++j) {
                        if (!read_u32_ptr(cur, end, vi[j]) || vi[j] >= vcount) ok = false;
                    }
                    if (!ok) break;
                    if (op == 1 || op == 2 || op == 11 || op == 12) {
                        cur += 4;
                    } else if (op == 13) {
                        cur += 12;
                    } else if (op == 7 || op == 8) {
                        cur += 28;
                    } else if (op == 15 || op == 16 || op == 20) {
                        rd::u32 payload = 0;
                        if (!read_u32_ptr(cur, end, payload)) break;
                        const rd::u8 cidx = static_cast<rd::u8>(payload & 255u);
                        const auto& p0 = verts[vi[0]];
                        const auto& p1 = verts[vi[1]];
                        const auto& p2 = verts[vi[2]];
                        if (op == 20) {
                            const auto& e = impl_->car_trans_u8[cidx];
                            impl_->car_blend_tris.push_back(CarTri{
                                MenuDrawState::solid_blend_3d, nullptr,
                                PicaVert{p0[0], p0[1], p0[2], 1, 0, 0, e[0], e[1], e[2], e[3]},
                                PicaVert{p1[0], p1[1], p1[2], 1, 0, 0, e[0], e[1], e[2], e[3]},
                                PicaVert{p2[0], p2[1], p2[2], 1, 0, 0, e[0], e[1], e[2], e[3]}});
                        } else {
                            const auto col = pal[cidx];
                            impl_->car_opaque_tris.push_back(CarTri{
                                MenuDrawState::solid_opaque_3d, nullptr,
                                PicaVert{p0[0], p0[1], p0[2], 1, 0, 0, col.r, col.g, col.b, 255},
                                PicaVert{p1[0], p1[1], p1[2], 1, 0, 0, col.r, col.g, col.b, 255},
                                PicaVert{p2[0], p2[1], p2[2], 1, 0, 0, col.r, col.g, col.b, 255}});
                        }
                    } else {
                        rd::i32 uv[6]{};
                        rd::u32 page_offset = 0;
                        for (int j = 0; j < 6; ++j) {
                            if (!read_i32_ptr(cur, end, uv[j])) ok = false;
                        }
                        if (!ok || !read_u32_ptr(cur, end, page_offset)) break;
                        const bool opaque = (op == 17 || op == 21);
                        const bool cutout = (op == 18 || op == 22);
                        const rd::u8 kind = (opaque || cutout) ? 0u : 2u;
                        C3D_Tex* tex = impl_->get_or_upload_page(md.scene.textures, 1, sheet_idx,
                                                                 page_offset, kind);
                        if (!tex) continue;
                        const MenuDrawState st = opaque ? MenuDrawState::tex_opaque_3d
                                                        : (cutout ? MenuDrawState::tex_cutout_3d
                                                                  : MenuDrawState::tex_blend_3d);
                        const auto& p0 = verts[vi[0]];
                        const auto& p1 = verts[vi[1]];
                        const auto& p2 = verts[vi[2]];
                        CarTri tri{
                            st, tex,
                            PicaVert{p0[0], p0[1], p0[2], 1, pack_uv_fp16_s16(uv[0]), pack_uv_fp16_s16(65536 - uv[1]), 255, 255, 255, 255},
                            PicaVert{p1[0], p1[1], p1[2], 1, pack_uv_fp16_s16(uv[2]), pack_uv_fp16_s16(65536 - uv[3]), 255, 255, 255, 255},
                            PicaVert{p2[0], p2[1], p2[2], 1, pack_uv_fp16_s16(uv[4]), pack_uv_fp16_s16(65536 - uv[5]), 255, 255, 255, 255},
                        };
                        if (opaque || cutout) {
                            impl_->car_opaque_tris.push_back(tri);
                        } else {
                            impl_->car_blend_tris.push_back(tri);
                        }
                    }
                }
                // DepthTest is enabled for Pass 3: sort opaque/cutout car triangles once by (state, tex)
                // to collapse ~300 alternating mesh batches down to ~10-15 draw calls per car.
                std::stable_sort(impl_->car_opaque_tris.begin(), impl_->car_opaque_tris.end(),
                                 [](const CarTri& a, const CarTri& b) {
                                     if (a.state != b.state) return static_cast<rd::u8>(a.state) < static_cast<rd::u8>(b.state);
                                     return a.tex < b.tex;
                                 });
                BakedMenuCar entry{};
                entry.mesh_ptr = mesh_ptr;
                entry.mesh_size = mesh_size;
                entry.sheet_idx = sheet_idx;
                entry.verts.reserve((impl_->car_opaque_tris.size() + impl_->car_blend_tris.size()) * 3u);
                auto append_car_tri = [&](const CarTri& t) {
                    const rd::u32 first = static_cast<rd::u32>(entry.verts.size());
                    if (!entry.slices.empty() && entry.slices.back().state == t.state &&
                        entry.slices.back().tex == t.tex) {
                        entry.slices.back().count += 3;
                    } else {
                        entry.slices.push_back(BakedMenuCarSlice{t.state, t.tex, first, 3u});
                    }
                    entry.verts.push_back(t.v0);
                    entry.verts.push_back(t.v1);
                    entry.verts.push_back(t.v2);
                };
                for (const auto& t : impl_->car_opaque_tris) append_car_tri(t);
                for (const auto& t : impl_->car_blend_tris) append_car_tri(t);
                impl_->baked_cars.push_back(std::move(entry));
                baked = &impl_->baked_cars.back();
            }
            if (!baked->verts.empty() && vert_count + baked->verts.size() <= kMaxMenuDynVerts) {
                std::memcpy(vbo_dst + vert_count, baked->verts.data(),
                            baked->verts.size() * sizeof(PicaVert));
                const rd::u32 base_v = static_cast<rd::u32>(vert_count);
                for (const auto& sl : baked->slices) {
                    impl_->batches.push_back(
                        MenuBatch{base_v + sl.first, sl.count, sl.state, sl.tex, mvp_idx, 3});
                }
                vert_count += baked->verts.size();
            }
        }
    }

    // Pass 4: 60 FPS GPU feathered elliptical iris wipe.
    if (ctx.menu.opening_timer > 0.0) {
        impl_->emit_wipe(vbo_dst, vert_count,
                         static_cast<float>(rd_menu_opening_progress(ctx.menu.opening_timer)));
    } else if (ctx.menu.pending_callback > 0 && ctx.menu.pending_callback <= 2) {
        const double timer = ctx.menu.transition_timers[ctx.menu.pending_callback - 1];
        const double progress = std::max(0.0, (28.8 - timer) * 1.7361111111111112 - 10.0);
        impl_->emit_wipe(vbo_dst, vert_count, static_cast<float>(progress));
    }

    if (vert_count > 0) {
        const std::size_t raw_bytes = vert_count * sizeof(PicaVert);
        const std::size_t flush_bytes =
            std::min<std::size_t>((raw_bytes + 31u) & ~std::size_t{31u},
                                  kMaxMenuDynVerts * sizeof(PicaVert));
        GSPGPU_FlushDataCache(vbo_dst, static_cast<::u32>(flush_bytes));
    }

    const ::u64 t1 = svcGetSystemTick();
    impl_->stats.triangles = static_cast<rd::u32>(vert_count / 3u);
    impl_->stats.batches = static_cast<rd::u32>(impl_->batches.size());
    impl_->stats.cached_pages = static_cast<rd::u32>(impl_->pages.size());
    impl_->stats.vram_pages = impl_->vram_page_count;
    impl_->stats.cpu_build_ms =
        static_cast<double>(t1 - t0) * 1000.0 / static_cast<double>(SYSCLOCK_ARM11);
    return true;
}

void CtrMenuRendererPica::commit_gpu_uploads(const rd::EngineContext& ctx, bool linear_filter) {
    if (!impl_ || !impl_->initialized || !impl_->resources_ready) return;
    impl_->update_filter_all(linear_filter);
    const bool need_panel = impl_->panel_upload_pending && impl_->panel_tex.data &&
                            ctx.menu_graphics.panel_layer.size() >= 320u * 200u;
    if (!need_panel) return;

    const ::u64 t0 = svcGetSystemTick();
    if (impl_->prev_panel_pixels.size() == 320u * 200u) {
        morton_swizzle_320x200_dirty(ctx.menu_graphics.panel_layer.data(),
                                     impl_->prev_panel_pixels.data(),
                                     impl_->prev_panel_valid,
                                     impl_->panel_lut_rgba4.data(),
                                     static_cast<uint16_t*>(impl_->panel_tex.data));
        impl_->panel_upload_pending = false;
    }
    impl_->stats.cpu_build_ms +=
        static_cast<double>(svcGetSystemTick() - t0) * 1000.0 / static_cast<double>(SYSCLOCK_ARM11);
}

void CtrMenuRendererPica::draw_prepared(float eye_slider, bool flip_vbo) {
    if (!impl_->initialized || !impl_->resources_ready || impl_->batches.empty()) return;

    C3D_BindProgram(&impl_->program);
    C3D_SetAttrInfo(&impl_->attr_info);
    C3D_SetBufInfo(&impl_->dyn_buf_info[impl_->vbo_idx]);
    C3D_FVUnifSet(GPU_VERTEX_SHADER, impl_->uLoc_tintClr, kInv255, kInv255, kInv255, kInv255);
    C3D_FVUnifSet(GPU_VERTEX_SHADER, impl_->uLoc_zBias, 0.0f, 0.0f, 0.0f, 0.0f);
    C3D_FVUnifSet(GPU_VERTEX_SHADER, impl_->uLoc_stereo, 0.0f, 0.0f, 0.0f, 0.0f);
    set_identity_mvp(impl_->uLoc_mvp);

    for (int stage = 1; stage < 6; ++stage) {
        C3D_TexEnvInit(C3D_GetTexEnv(stage));
    }

    C3D_SetViewport(impl_->vp_px, impl_->vp_py, impl_->vp_pw, impl_->vp_ph);
    if (impl_->vp_scissor) {
        C3D_SetScissor(GPU_SCISSOR_NORMAL, impl_->vp_px, impl_->vp_py,
                       impl_->vp_px + impl_->vp_pw, impl_->vp_py + impl_->vp_ph);
    } else {
        C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
    }

    int cur_texenv = -1; // 0 = primary_color, 1 = texture0 * primary_color
    int cur_depth = -1;  // 0 = off, 1 = greater/write_all, 2 = greater/write_color
    int cur_atest = -1;  // 0 = off, 1 = greater 0
    int cur_blend = -1;  // 0 = opaque, 1 = panel/shade (ONE, SRC_ALPHA), 2 = alpha (SRC_ALPHA, 1-SRC_ALPHA)
    int cur_cull = -1;   // 0 = none, 1 = back_ccw

    auto apply_state = [&](MenuDrawState st) {
        int want_texenv = 0, want_depth = 0, want_atest = 0, want_blend = 0, want_cull = 0;
        switch (st) {
            case MenuDrawState::solid_opaque_2d:
                want_texenv = 0; want_depth = 0; want_atest = 0; want_blend = 0; want_cull = 0;
                break;
            case MenuDrawState::solid_blend_2d:
                want_texenv = 0; want_depth = 0; want_atest = 0; want_blend = 1; want_cull = 0;
                break;
            case MenuDrawState::tex_opaque_2d:
                want_texenv = 1; want_depth = 0; want_atest = 0; want_blend = 0; want_cull = 0;
                break;
            case MenuDrawState::tex_blend_2d:
                want_texenv = 1; want_depth = 0; want_atest = 0; want_blend = 1; want_cull = 0;
                break;
            case MenuDrawState::tex_cutout_2d:
                want_texenv = 1; want_depth = 0; want_atest = 1; want_blend = 2; want_cull = 0;
                break;
            case MenuDrawState::solid_opaque_2d_z:
                want_texenv = 0; want_depth = 1; want_atest = 0; want_blend = 0; want_cull = 0;
                break;
            case MenuDrawState::solid_blend_2d_z:
                want_texenv = 0; want_depth = 2; want_atest = 0; want_blend = 1; want_cull = 0;
                break;
            case MenuDrawState::tex_opaque_2d_z:
                want_texenv = 1; want_depth = 1; want_atest = 0; want_blend = 0; want_cull = 0;
                break;
            case MenuDrawState::tex_blend_2d_z:
                want_texenv = 1; want_depth = 2; want_atest = 0; want_blend = 1; want_cull = 0;
                break;
            case MenuDrawState::solid_opaque_3d:
                want_texenv = 0; want_depth = 1; want_atest = 0; want_blend = 0; want_cull = 1;
                break;
            case MenuDrawState::solid_blend_3d:
                want_texenv = 0; want_depth = 2; want_atest = 0; want_blend = 1; want_cull = 1;
                break;
            case MenuDrawState::tex_opaque_3d:
                want_texenv = 1; want_depth = 1; want_atest = 0; want_blend = 0; want_cull = 1;
                break;
            case MenuDrawState::tex_cutout_3d:
                want_texenv = 1; want_depth = 1; want_atest = 1; want_blend = 0; want_cull = 1;
                break;
            case MenuDrawState::tex_blend_3d:
                want_texenv = 1; want_depth = 2; want_atest = 0; want_blend = 1; want_cull = 1;
                break;
        }
        if (want_texenv != cur_texenv) {
            C3D_TexEnv* env = C3D_GetTexEnv(0);
            C3D_TexEnvInit(env);
            if (want_texenv == 0) {
                C3D_TexEnvSrc(env, C3D_Both, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
                C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
            } else {
                C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
                C3D_TexEnvFunc(env, C3D_Both, GPU_MODULATE);
            }
            cur_texenv = want_texenv;
        }
        if (want_depth != cur_depth) {
            if (want_depth == 0) {
                C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
            } else if (want_depth == 1) {
                C3D_DepthTest(true, GPU_GREATER, GPU_WRITE_ALL);
            } else {
                C3D_DepthTest(true, GPU_GREATER, GPU_WRITE_COLOR);
            }
            cur_depth = want_depth;
        }
        if (want_atest != cur_atest) {
            if (want_atest == 0) {
                C3D_AlphaTest(false, GPU_ALWAYS, 0);
            } else {
                C3D_AlphaTest(true, GPU_GREATER, 0);
            }
            cur_atest = want_atest;
        }
        if (want_blend != cur_blend) {
            if (want_blend == 0) {
                C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
            } else if (want_blend == 1) {
                C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_SRC_ALPHA, GPU_ZERO, GPU_ONE);
            } else {
                C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA,
                               GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA);
            }
            cur_blend = want_blend;
        }
        if (want_cull != cur_cull) {
            C3D_CullFace(want_cull == 0 ? GPU_CULL_NONE : GPU_CULL_BACK_CCW);
            cur_cull = want_cull;
        }
    };

    bool state_valid = false;
    MenuDrawState cur_state = MenuDrawState::solid_opaque_2d;
    C3D_Tex* cur_tex = nullptr;
    rd::i32 cur_mvp = -2;
    float cur_st_x = 0.0f;
    float cur_st_y = 0.0f;
    auto set_stereo = [&](float sx, float sy) {
        if (sx != cur_st_x || sy != cur_st_y) {
            C3D_FVUnifSet(GPU_VERTEX_SHADER, impl_->uLoc_stereo, sx, sy, 0.0f, 0.0f);
            cur_st_x = sx;
            cur_st_y = sy;
        }
    };

    for (std::size_t bi = 0; bi < impl_->batches.size(); ++bi) {
        const auto& b = impl_->batches[bi];
        if (b.count == 0) continue;
        if (b.pass == 0) {
            // Keep Pass 0 solid background clear unshifted; recess animated track backdrop behind UI.
            const bool is_bg_clear = (bi == 0 && b.state == MenuDrawState::solid_opaque_2d && b.count == 6);
            set_stereo(is_bg_clear ? 0.0f : (-eye_slider * 0.012f), 0.0f);
        } else if (b.pass == 3 && b.mvp_idx >= 0 &&
                   static_cast<std::size_t>(b.mvp_idx) < impl_->car_focus_w.size()) {
            constexpr float kMenuCarParallaxNdc = 0.028f;
            const float fw = impl_->car_focus_w[static_cast<std::size_t>(b.mvp_idx)];
            set_stereo(-eye_slider * kMenuCarParallaxNdc, +eye_slider * kMenuCarParallaxNdc * fw);
        } else {
            set_stereo(0.0f, 0.0f);
        }
        if (!state_valid || cur_state != b.state) {
            apply_state(b.state);
            cur_state = b.state;
            state_valid = true;
        }
        if (b.tex && cur_tex != b.tex) {
            C3D_TexBind(0, b.tex);
            cur_tex = b.tex;
        }
        if (cur_mvp != b.mvp_idx) {
            if (b.mvp_idx < 0) {
                set_identity_mvp(impl_->uLoc_mvp);
            } else {
                const auto& m = impl_->car_mvps[static_cast<std::size_t>(b.mvp_idx)];
                for (int r = 0; r < 4; ++r) {
                    C3D_FVUnifSet(GPU_VERTEX_SHADER, impl_->uLoc_mvp + r,
                                  m.rows[r][0], m.rows[r][1], m.rows[r][2], m.rows[r][3]);
                }
            }
            cur_mvp = b.mvp_idx;
        }
        C3D_DrawArrays(GPU_TRIANGLES, static_cast<int>(b.first), static_cast<int>(b.count));
    }

    // Restore clean state before citro2d or frame end.
    C3D_TexBind(0, nullptr);
    C3D_SetViewport(0, 0, 240, 400);
    C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
    C3D_CullFace(GPU_CULL_NONE);
    C3D_DepthTest(true, GPU_ALWAYS, GPU_WRITE_ALL);
    C3D_AlphaTest(false, GPU_ALWAYS, 0);
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA,
                   GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA);
    if (flip_vbo) {
        impl_->vbo_idx ^= 1;
    }
}

const PicaMenuStats& CtrMenuRendererPica::last_stats() const noexcept {
    return impl_->stats;
}

} // namespace rd::ctr
