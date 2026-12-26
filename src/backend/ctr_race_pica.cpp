#include "backend/ctr_race_pica.hpp"

#include "backend/ctr_log.hpp"
#include "rd_pica_race3d_vsh_shbin.h"

#include <rd/core/gfx/finish_hud.h>
#include <rd/core/gfx/font_scan.h>
#include <rd/core/gfx/hud_layout.h>
#include <rd/core/gfx/hud_motion.h>
#include <rd/core/gfx/pursue_hud.h>
#include <rd/core/gfx/race_notices.h>
#include <rd/enhanced/interpolation.hpp>
#include <rd/enhanced/lut_blend.hpp>
#include <rd/enhanced/track_seam_stitcher.hpp>

#include <3ds.h>
#include <citro3d.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

extern "C" {
// Offset 0 of citro3d's C3D_Context is gxCmdQueue_s (verified from libcitro3d renderqueue.o).
extern gxCmdQueue_s __C3D_Context;
}

namespace rd::ctr {
namespace {

constexpr double kLisaNearW = 16.0;
constexpr double kLisaFarW = 24000.0;
constexpr double kMaxViewDist = 11000.0;
constexpr double kAngleScale = -0.0017453292519943333; // -pi / 1800
constexpr std::array<rd::u8, 7> kTrackBg = {189, 41, 121, 103, 114, 190, 229};
// Original Ignition only fills g_viewportTrackBackground[track] in orbit camera mode;
// during normal racing, a dark ground-matched backdrop keeps wide-mode depth-only clears
// clean while preventing any sub-pixel PICA200 T-junction slit from flashing bright sky cyan.
constexpr std::array<rd::hal::RgbColor, 7> kTrackGroundBg = {{
    {24, 34, 18}, // 0: Canada (dark forest earth)
    {56, 44, 30}, // 1: USA (dark desert soil)
    {12, 48, 56}, // 2: Carib (dark ocean teal; top 25px sky strip pal[114] still drawn above)
    {24, 24, 28}, // 3: Japan (dark asphalt)
    {26, 30, 36}, // 4: Iceland (dark volcanic slate)
    {28, 30, 34}, // 5: Austria (dark mountain shadow)
    {28, 22, 14}, // 6: Brazil (dark jungle soil)
}};
constexpr rd::i32 kNumBlendBuckets = 1024;
constexpr std::size_t kMaxDynVerts = 8192;      // 24 B/vert -> 192 KiB per dynamic VBO (2x = 384 KiB)
constexpr std::size_t kMaxStaticVerts = 57344;  // 20 B/vert -> 1120 KiB (< 65535 for uint16_t indices)
constexpr std::size_t kMaxStaticIndices = 81920; // 2 B/idx -> 160 KiB contiguous right after static_vbo
constexpr std::size_t kMaxWorldFrameIndices = 32768; // 2 B/idx -> 64 KiB x2 coalesced frame WorldCell IBO
constexpr float kInv255 = 1.0f / 255.0f;
constexpr std::size_t kVramReserveBytes = 512u * 1024u;
constexpr std::size_t kStagingBytes = 256u * 256u * 4u; // 256 KiB temp upload staging

constexpr std::array<float, 8> kZbBuckets = {
    0.0f,       // 0: default opaque
    0.00015f,   // 1: material>=100 / op==21 / extended_run
    0.00018f,   // 2: cutout material>=100 / op==22
    0.00005f,   // 3: default cutout
    -0.00008f,  // 4: TrackSeamStitcher (behind valid road surface)
    0.00025f,   // 5: baked static op==19/23 (.SHD translucent)
    0.00045f,   // 6: baked static op==20 (.SHD solid shadow)
    0.00030f,   // 7: GPU-baked rain weather ribbons (GPU_CULL_NONE)
};

constexpr rd::i32 kWorldCellSize = 2500;

inline rd::i32 floor_div_i32(rd::i32 x, rd::i32 cell) noexcept {
    return (x >= 0) ? (x / cell) : -((-x + cell - 1) / cell);
}

// PICA200 8x8 tile Morton (Z-order) index table:
// For a pixel at local (lx, ly) inside an 8x8 tile, its linear offset in the tile is kMortonLut[ly * 8 + lx].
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

inline uint16_t next_pow2_tex(rd::u32 v) noexcept {
    rd::u32 p = 64;
    while (p < v && p < 1024) p <<= 1;
    return static_cast<uint16_t>(p);
}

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

enum class DrawState : rd::u8 {
    sky_solid = 0,
    solid_opaque = 1,
    tex_opaque = 2,
    tex_cutout = 3,
    solid_blend = 4,
    tex_blend = 5,
};

inline int16_t pack_uv_s16(float uv) noexcept {
    const float scaled = uv * 1024.0f;
    const int q = static_cast<int>(scaled >= 0.0f ? (scaled + 0.5f) : (scaled - 0.5f));
    return static_cast<int16_t>(std::clamp(q, -32768, 32767));
}

inline int16_t pack_uv_fp16_s16(rd::i32 uv_fp16) noexcept {
    const rd::i32 q = (uv_fp16 >= 0) ? ((uv_fp16 + 32) >> 6) : -((-uv_fp16 + 32) >> 6);
    return static_cast<int16_t>(std::clamp<rd::i32>(q, -32768, 32767));
}

inline void wrap_tri_uv_fp16(rd::i32 uv[6]) noexcept {
    constexpr rd::i32 kLimit = 30 * 65536;
    for (int axis = 0; axis < 2; ++axis) {
        const rd::i32 a = uv[axis];
        const rd::i32 b = uv[axis + 2];
        const rd::i32 c = uv[axis + 4];
        if (a > kLimit || a < -kLimit || b > kLimit || b < -kLimit || c > kLimit || c < -kLimit) {
            const rd::i32 mn = std::min({a, b, c});
            const rd::i32 shift = (mn >> 16) << 16;
            uv[axis] -= shift;
            uv[axis + 2] -= shift;
            uv[axis + 4] -= shift;
        }
    }
}

inline uint8_t pack_c8(float v) noexcept {
    const float c = std::clamp(v, 0.0f, 1.0f);
    return static_cast<uint8_t>(c * 255.0f + 0.5f);
}

struct PicaStaticVert {
    float x, y, z;
    int16_t u, v;
    uint8_t r, g, b, a;
};
static_assert(sizeof(PicaStaticVert) == 20);

struct PicaDynVert {
    float x, y, z, w;
    int16_t u, v;
    uint8_t r, g, b, a;
};
static_assert(sizeof(PicaDynVert) == 24);

struct TriVerts {
    PicaDynVert v0, v1, v2;
};

struct QuadVerts {
    PicaDynVert v0, v1, v2, v3;
};

struct BlendBucketTri {
    rd::i32 next = -1;
    DrawState state = DrawState::solid_blend;
    rd::i32 page_id = -1;
    PicaDynVert v0{}, v1{}, v2{};
};

struct DrawBatch {
    rd::u32 first = 0;
    rd::u32 count = 0;
    DrawState state = DrawState::solid_opaque;
    rd::i32 page_id = -1;
};

struct BakedSlice {
    rd::u32 first = 0;
    rd::u32 count = 0;
    DrawState state = DrawState::tex_opaque;
    rd::i32 page_id = -1;
    rd::u8 zb_bucket = 0;
};

struct BakedMeshKey {
    rd::u16 sheet = 0;
    rd::u8 mat_biased = 0;
    rd::u8 adaptive = 0;
    const rd::u8* mesh_ptr = nullptr;
    std::size_t mesh_size = 0;

    bool operator==(const BakedMeshKey& o) const noexcept {
        return sheet == o.sheet && mat_biased == o.mat_biased && adaptive == o.adaptive &&
               mesh_ptr == o.mesh_ptr && mesh_size == o.mesh_size;
    }
};

struct BakedMeshKeyHash {
    std::size_t operator()(const BakedMeshKey& k) const noexcept {
        std::size_t h = reinterpret_cast<std::uintptr_t>(k.mesh_ptr);
        h ^= (k.mesh_size * 2654435761u) + 0x9e3779b9u + (h << 6) + (h >> 2);
        h ^= (static_cast<std::size_t>(k.sheet) << 16) ^
             (static_cast<std::size_t>(k.mat_biased) << 1) ^ k.adaptive;
        return h;
    }
};

struct BakedMesh {
    std::vector<BakedSlice> slices;
    const rd::u8* mesh_ptr = nullptr;
    std::size_t mesh_size = 0;
    rd::u16 sheet = 0;
    bool has_dynamic_ops = false;
    bool fully_baked = false;
};

struct ObjectMvp {
    std::array<float, 4> rows[4];
};

struct StaticDrawCmd {
    DrawState state = DrawState::tex_opaque;
    rd::i32 page_id = -1;
    rd::u8 zb_bucket = 0;
    bool mirrored = false;
    rd::u8 ibo_src = 0; // 0 = static_ibo, 1 = frame_world_ibo[0], 2 = frame_world_ibo[1]
    rd::u16 mvp_idx = 0;
    rd::u32 first = 0;
    rd::u32 count = 0;
    float depth_zc = 0.0f;
};

struct WorldCellKey {
    rd::i16 vis_region = 0;
    rd::i32 gx = 0;
    rd::i32 gz = 0;
    bool operator==(const WorldCellKey& o) const noexcept {
        return vis_region == o.vis_region && gx == o.gx && gz == o.gz;
    }
};

struct WorldCellKeyHash {
    std::size_t operator()(const WorldCellKey& k) const noexcept {
        std::size_t h = static_cast<std::size_t>(k.gx) * 73856093u;
        h ^= static_cast<std::size_t>(k.gz) * 19349663u;
        h ^= static_cast<std::size_t>(static_cast<rd::u16>(k.vis_region)) * 83492791u;
        return h;
    }
};

struct WorldCell {
    rd::i16 vis_region = 0;
    float center_x = 0.0f;
    float center_y = 0.0f;
    float center_z = 0.0f;
    float half_x = 0.0f;
    float half_y = 0.0f;
    float half_z = 0.0f;
    std::vector<BakedSlice> opaque_slices;
    std::vector<BakedSlice> cutout_slices;
    std::vector<BakedSlice> blend_slices;
};

struct HudBatch {
    rd::u32 first = 0;
    rd::u32 count = 0;
    C3D_Tex* tex = nullptr; // nullptr = untextured solid/alpha color
};

struct ViewportPass {
    // PICA200 sideways framebuffer viewport coordinates.
    ::u32 px = 0, py = 0, pw = 240, ph = 400;
    bool scissor = false;
    rd::u32 static_opaque_begin = 0;
    rd::u32 static_opaque_end = 0;
    rd::u32 static_cutout_begin = 0;
    rd::u32 static_cutout_end = 0;
    rd::u32 static_blend_begin = 0;
    rd::u32 static_blend_end = 0;
    rd::u32 dyn_sky_begin = 0;
    rd::u32 dyn_sky_end = 0;
    rd::u32 dyn_opaque_begin = 0;
    rd::u32 dyn_opaque_end = 0;
    rd::u32 dyn_cutout_begin = 0;
    rd::u32 dyn_cutout_end = 0;
    rd::u32 dyn_blend_begin = 0;
    rd::u32 dyn_blend_end = 0;
};

struct CachedPage {
    rd::u16 sheet = 0;
    rd::u32 page_offset = 0;
    rd::u8 kind = 0; // 0 = RGBA5551 (opaque+cutout), 1 = RGBA4 (.SHD), 2 = RGBA4 (.PAN)
    bool in_vram = false;
    C3D_Tex tex{};
};

struct HudTexEntry {
    const rd::u8* key = nullptr;
    uint16_t tw = 0;
    uint16_t th = 0;
    bool in_vram = false;
    C3D_Tex tex{};
};

struct CameraBasis {
    std::array<double, 3> cam_pos{};
    std::array<double, 9> view_mat{};
    double scale_x = 220.0;
    double scale_y = 220.0;
    double depth_bias = 10.0;
    double min_depth = 40.0;
    double vp_w = 400.0;
    double vp_h = 240.0;
    double half_tan_x = 1.0;
    double half_tan_y = 1.0;
    double hypot_x = 1.0;
    double hypot_y = 1.0;
    bool mirrored = false;
};

struct FastVert {
    float xc, yc, w, depth_lisa;
};

struct ProjParams {
    float cx_scale;
    float cy_scale;
    float cz_a;
    float cz_b;
    float half_vp_w;
    float half_vp_h;
    float scale_x;
    float scale_y;
    float inv_vp_w;
    float inv_vp_h;
    bool mirrored;
};

inline rd::i32 normalize_angle_tenths(rd::i16 a) noexcept {
    rd::i32 v = static_cast<rd::i32>(a);
    if (v < 0) {
        v += ((3599 - v) / 3600) * 3600;
    } else if (v > 3600) {
        v -= ((v - 1) / 3600) * 3600;
    }
    return v;
}

CameraBasis build_camera_basis(const rd::gfx::LisaCamera& cam, int vp_w, int vp_h, double scale_x,
                               double scale_y, double depth_bias) noexcept {
    CameraBasis basis{};
    basis.cam_pos = cam.position;
    basis.scale_x = scale_x;
    basis.scale_y = scale_y;
    basis.depth_bias = depth_bias;
    basis.min_depth = depth_bias * 4.0;
    basis.vp_w = static_cast<double>(std::max<int>(1, vp_w));
    basis.vp_h = static_cast<double>(std::max<int>(1, vp_h));
    basis.half_tan_x = (basis.vp_w * 0.5) / basis.scale_x;
    basis.half_tan_y = (basis.vp_h * 0.5) / basis.scale_y;
    basis.hypot_x = std::hypot(1.0, basis.half_tan_x);
    basis.hypot_y = std::hypot(1.0, basis.half_tan_y);
    basis.mirrored = (cam.zoom <= 0.0);

    const double ax = cam.rotation[0] * kAngleScale;
    const double ay = cam.rotation[1] * kAngleScale;
    const double az = cam.rotation[2] * kAngleScale;
    const double cx = std::cos(ax), sx = std::sin(ax);
    const double cy = std::cos(ay), sy = std::sin(ay);
    const double cz = std::cos(az), sz = std::sin(az);
    const double zoom = cam.zoom;

    basis.view_mat = {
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
    return basis;
}

std::array<double, 9> compute_local_rotation_f64(const std::array<rd::u16, 3>& param,
                                                  std::span<const rd::f32> sine_table) noexcept {
    if (param[0] == 0 && param[1] == 0 && param[2] == 0) {
        return {1.0, 0.0, 0.0, 0.0, -1.0, 0.0, 0.0, 0.0, 1.0};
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
    return {
        cr * cp + sp * t0,
        t0 * cp - sp * cr,
        cy * sr,
        -(sp * cy),
        -(cy * cp),
        sy,
        t1 * sp - sr * cp,
        sr * sp + t1 * cp,
        cy * cr,
    };
}

// Float-only local point rotation for 1-vertex rotated particles (turbo flames/bursts).
// Matches compute_local_rotation_f64() * (fx, fy, fz) without building a 3x3 double matrix.
inline void rotate_local_point_f32(const std::array<rd::u16, 3>& param,
                                   std::span<const rd::f32> sine_table,
                                   float fx, float fy, float fz,
                                   float& out_x, float& out_y, float& out_z) noexcept {
    const rd::i32 yaw = normalize_angle_tenths(static_cast<rd::i16>(param[0]));
    const rd::i32 roll = normalize_angle_tenths(static_cast<rd::i16>(param[1]));
    const rd::i32 pitch = normalize_angle_tenths(static_cast<rd::i16>(param[2]));

    float cy, cr, cp, sy, sr, sp;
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
        cy = static_cast<float>(std::cos(ay)); sy = static_cast<float>(std::sin(ay));
        cr = static_cast<float>(std::cos(ar)); sr = static_cast<float>(std::sin(ar));
        cp = static_cast<float>(std::cos(ap)); sp = static_cast<float>(std::sin(ap));
    }

    const float t0 = sy * sr;
    const float t1 = sy * cr;
    if (fy == 0.0f) {
        out_x = (cr * cp + sp * t0) * fx + (cy * sr) * fz;
        out_y = -(sp * cy) * fx + sy * fz;
        out_z = (t1 * sp - sr * cp) * fx + (cy * cr) * fz;
    } else {
        out_x = (cr * cp + sp * t0) * fx + (t0 * cp - sp * cr) * fy + (cy * sr) * fz;
        out_y = -(sp * cy) * fx - (cy * cp) * fy + sy * fz;
        out_z = (t1 * sp - sr * cp) * fx + (sr * sp + t1 * cp) * fy + (cy * cr) * fz;
    }
}

std::array<float, 9> build_object_matrix_f32(const CameraBasis& basis,
                                             const std::array<rd::u16, 3>& param,
                                             std::span<const rd::f32> sine_table) noexcept {
    const auto& cm = basis.view_mat;
    if (param[0] == 0 && param[1] == 0 && param[2] == 0) {
        return {
            static_cast<float>(cm[0]), static_cast<float>(-cm[1]), static_cast<float>(cm[2]),
            static_cast<float>(cm[3]), static_cast<float>(-cm[4]), static_cast<float>(cm[5]),
            static_cast<float>(cm[6]), static_cast<float>(-cm[7]), static_cast<float>(cm[8]),
        };
    }

    const auto r = compute_local_rotation_f64(param, sine_table);
    return {
        static_cast<float>(r[0] * cm[0] + r[3] * cm[1] + r[6] * cm[2]),
        static_cast<float>(r[1] * cm[0] + r[4] * cm[1] + r[7] * cm[2]),
        static_cast<float>(r[2] * cm[0] + r[5] * cm[1] + r[8] * cm[2]),

        static_cast<float>(r[0] * cm[3] + r[3] * cm[4] + r[6] * cm[5]),
        static_cast<float>(r[1] * cm[3] + r[4] * cm[4] + r[7] * cm[5]),
        static_cast<float>(r[2] * cm[3] + r[5] * cm[4] + r[8] * cm[5]),

        static_cast<float>(r[0] * cm[6] + r[3] * cm[7] + r[6] * cm[8]),
        static_cast<float>(r[1] * cm[6] + r[4] * cm[7] + r[7] * cm[8]),
        static_cast<float>(r[2] * cm[6] + r[5] * cm[7] + r[8] * cm[8]),
    };
}

std::array<float, 9> build_object_matrix_interp_f32(const CameraBasis& basis,
                                                    const std::array<double, 3>& angles_tenths,
                                                    bool has_rotation,
                                                    std::span<const rd::f32> sine_table) noexcept {
    const auto& cm = basis.view_mat;
    if (!has_rotation) {
        return {
            static_cast<float>(cm[0]), static_cast<float>(-cm[1]), static_cast<float>(cm[2]),
            static_cast<float>(cm[3]), static_cast<float>(-cm[4]), static_cast<float>(cm[5]),
            static_cast<float>(cm[6]), static_cast<float>(-cm[7]), static_cast<float>(cm[8]),
        };
    }

    float cy, sy, cr, sr, cp, sp;
    if (sine_table.size() == 8100) {
        const rd::f32* sin_tbl = sine_table.data();
        const rd::f32* cos_tbl = sin_tbl + 900;
        auto sample_sc = [&](double deg_tenths, bool negate, float& out_s, float& out_c) noexcept {
            double a = deg_tenths;
            if (a < 0.0 || a >= 3600.0) {
                a -= std::floor(a * (1.0 / 3600.0)) * 3600.0;
            }
            const int idx0 = static_cast<int>(a);
            const float frac = static_cast<float>(a - static_cast<double>(idx0));
            const int i0 = std::clamp(idx0, 0, 3599);
            const int i1 = i0 + 1;
            const int base0 = negate ? (5400 - i0) : (1800 + i0);
            const int base1 = negate ? (5400 - i1) : (1800 + i1);
            out_s = sin_tbl[base0] + (sin_tbl[base1] - sin_tbl[base0]) * frac;
            out_c = cos_tbl[base0] + (cos_tbl[base1] - cos_tbl[base0]) * frac;
        };
        sample_sc(angles_tenths[0], true, sy, cy);
        sample_sc(angles_tenths[1], true, sr, cr);
        sample_sc(angles_tenths[2], false, sp, cp);
    } else {
        constexpr double kTenthsToRad = 0.1 * 0.017453292519943334;
        const double ay = (3600.0 - angles_tenths[0]) * kTenthsToRad;
        const double ar = (3600.0 - angles_tenths[1]) * kTenthsToRad;
        const double ap = angles_tenths[2] * kTenthsToRad;
        cy = static_cast<float>(std::cos(ay)); sy = static_cast<float>(std::sin(ay));
        cr = static_cast<float>(std::cos(ar)); sr = static_cast<float>(std::sin(ar));
        cp = static_cast<float>(std::cos(ap)); sp = static_cast<float>(std::sin(ap));
    }

    const float t0 = sy * sr;
    const float r00 = cr * cp + sp * t0;
    const float r01 = t0 * cp - sp * cr;
    const float r02 = cy * sr;
    const float r10 = -(sp * cy);
    const float r11 = -(cy * cp);
    const float r12 = sy;
    const float t1 = sy * cr;
    const float r20 = t1 * sp - sr * cp;
    const float r21 = sr * sp + t1 * cp;
    const float r22 = cy * cr;

    const float cm0 = static_cast<float>(cm[0]), cm1 = static_cast<float>(cm[1]), cm2 = static_cast<float>(cm[2]);
    const float cm3 = static_cast<float>(cm[3]), cm4 = static_cast<float>(cm[4]), cm5 = static_cast<float>(cm[5]);
    const float cm6 = static_cast<float>(cm[6]), cm7 = static_cast<float>(cm[7]), cm8 = static_cast<float>(cm[8]);

    return {
        r00 * cm0 + r10 * cm1 + r20 * cm2,
        r01 * cm0 + r11 * cm1 + r21 * cm2,
        r02 * cm0 + r12 * cm1 + r22 * cm2,

        r00 * cm3 + r10 * cm4 + r20 * cm5,
        r01 * cm3 + r11 * cm4 + r21 * cm5,
        r02 * cm3 + r12 * cm4 + r22 * cm5,

        r00 * cm6 + r10 * cm7 + r20 * cm8,
        r01 * cm6 + r11 * cm7 + r21 * cm8,
        r02 * cm6 + r12 * cm7 + r22 * cm8,
    };
}

inline ObjectMvp build_object_mvp(const ProjParams& pp, const float* m,
                                  float bx, float by, float bz, float depth_bias) noexcept {
    const float cz_m = 0.5f * (pp.cz_a - 1.0f);
    const float cz_off = 0.5f * pp.cz_b;
    const float bw = bz + depth_bias;
    const float cy_s = pp.cy_scale;
    const float ncx_s = -pp.cx_scale;
    ObjectMvp out{};
    out.rows[0] = {cy_s * m[3], cy_s * m[4], cy_s * m[5], cy_s * by};
    out.rows[1] = {ncx_s * m[0], ncx_s * m[1], ncx_s * m[2], ncx_s * bx};
    out.rows[2] = {cz_m * m[6], cz_m * m[7], cz_m * m[8], cz_m * bw + cz_off};
    out.rows[3] = {m[6], m[7], m[8], bw};
    return out;
}

inline bool is_object_in_frustum_f64(const CameraBasis& basis,
                                     const std::array<double, 3>& obj_pos,
                                     double radius) noexcept {
    const double rx = obj_pos[0] - basis.cam_pos[0];
    const double ry = obj_pos[1] - basis.cam_pos[1];
    const double rz = obj_pos[2] - basis.cam_pos[2];
    const auto& vm = basis.view_mat;
    const double zc = vm[6] * rx + vm[7] * ry + vm[8] * rz;
    const double w = basis.depth_bias + zc;

    if (w + radius <= 1.0) return false;
    if (zc - radius > 12000.0) return false;

    const double w_pos = std::max(0.0, w);
    const double xc = vm[0] * rx + vm[1] * ry + vm[2] * rz;
    if (std::abs(xc) > basis.half_tan_x * w_pos + radius * basis.hypot_x) return false;

    const double yc = vm[3] * rx + vm[4] * ry + vm[5] * rz;
    if (std::abs(yc) > basis.half_tan_y * w_pos + radius * basis.hypot_y) return false;
    return true;
}

inline bool is_object_in_frustum_f32(float cam_x, float cam_y, float cam_z,
                                     const float* vm, float depth_bias,
                                     float half_tan_x, float half_tan_y,
                                     float hypot_x, float hypot_y,
                                     float ox, float oy, float oz, float radius,
                                     float& out_bx, float& out_by, float& out_bz) noexcept {
    const float rx = ox - cam_x;
    const float ry = oy - cam_y;
    const float rz = oz - cam_z;
    const float zc = vm[6] * rx + vm[7] * ry + vm[8] * rz;
    const float w = depth_bias + zc;

    if (w + radius <= 1.0f) return false;
    if (zc - radius > 12000.0f) return false;

    const float w_pos = (w > 0.0f) ? w : 0.0f;
    const float xc = vm[0] * rx + vm[1] * ry + vm[2] * rz;
    if (std::abs(xc) > half_tan_x * w_pos + radius * hypot_x) return false;

    const float yc = vm[3] * rx + vm[4] * ry + vm[5] * rz;
    if (std::abs(yc) > half_tan_y * w_pos + radius * hypot_y) return false;
    out_bx = xc;
    out_by = yc;
    out_bz = zc;
    return true;
}

inline bool is_object_in_frustum(const CameraBasis& basis, const std::array<rd::i32, 3>& obj_pos,
                                 double radius) noexcept {
    return is_object_in_frustum_f64(
        basis,
        {static_cast<double>(obj_pos[0]), static_cast<double>(obj_pos[1]),
         static_cast<double>(obj_pos[2])},
        radius);
}

inline bool is_front_facing_f32(bool mirrored, const FastVert& a, const FastVert& b,
                                const FastVert& c) noexcept {
    const float det = a.xc * (b.yc * c.w - b.w * c.yc) -
                      a.yc * (b.xc * c.w - b.w * c.xc) +
                      a.w * (b.xc * c.yc - b.yc * c.xc);
    return mirrored ? (det > 0.0f) : (det < 0.0f);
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

inline void apply_primitive_material_bias(rd::i32& depth, rd::i16 material) noexcept {
    if (material >= 100) {
        depth -= (material == 210) ? 84 : 92;
    }
}

inline uint16_t pack_rgba5551(rd::hal::RgbColor c, bool opaque) noexcept {
    const uint16_t r5 = static_cast<uint16_t>(c.r >> 3);
    const uint16_t g5 = static_cast<uint16_t>(c.g >> 3);
    const uint16_t b5 = static_cast<uint16_t>(c.b >> 3);
    return static_cast<uint16_t>((r5 << 11) | (g5 << 6) | (b5 << 1) | (opaque ? 1u : 0u));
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
    const auto to8 = [](float v) -> uint32_t {
        const int q = static_cast<int>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f));
        return static_cast<uint32_t>(std::clamp(q, 0, 255));
    };
    return (to8(e.add_r) << 24) | (to8(e.add_g) << 16) | (to8(e.add_b) << 8) | to8(e.mul);
}

inline rd::u8 to_u8(float v) noexcept {
    const int q = static_cast<int>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f));
    return static_cast<rd::u8>(std::clamp(q, 0, 255));
}

struct ClipPolyVert {
    float gx;
    float gy;
    float w;
    float u;
    float tv;
};

template <typename PlaneFn>
inline int clip_poly_plane(const ClipPolyVert* in, int in_count, ClipPolyVert* out,
                           PlaneFn eval_dist) noexcept {
    if (in_count < 3) return 0;
    int out_count = 0;
    ClipPolyVert prev = in[in_count - 1];
    float prev_d = eval_dist(prev);
    bool prev_in = (prev_d >= 0.0f);

    for (int i = 0; i < in_count; ++i) {
        const ClipPolyVert& cur = in[i];
        const float cur_d = eval_dist(cur);
        const bool cur_in = (cur_d >= 0.0f);

        if (cur_in != prev_in) {
            const float denom = prev_d - cur_d;
            const float t = (denom != 0.0f) ? std::clamp(prev_d / denom, 0.0f, 1.0f) : 0.0f;
            if (out_count < 8) {
                out[out_count++] = ClipPolyVert{
                    prev.gx + (cur.gx - prev.gx) * t,
                    prev.gy + (cur.gy - prev.gy) * t,
                    prev.w + (cur.w - prev.w) * t,
                    prev.u + (cur.u - prev.u) * t,
                    prev.tv + (cur.tv - prev.tv) * t,
                };
            }
        }
        if (cur_in && out_count < 8) {
            out[out_count++] = cur;
        }
        prev = cur;
        prev_d = cur_d;
        prev_in = cur_in;
    }
    return out_count;
}

inline unsigned clip_outcode(const ClipPolyVert& v, float near_w) noexcept {
    unsigned code = 0;
    if (v.w < near_w) code |= 1u;
    if (v.gx < -v.w) code |= 2u;
    if (v.gx > v.w) code |= 4u;
    if (v.gy < -v.w) code |= 8u;
    if (v.gy > v.w) code |= 16u;
    return code;
}

inline int clip_tri_frustum(const ProjParams& pp,
                            const FastVert& v0, float u0, float tv0,
                            const FastVert& v1, float u1, float tv1,
                            const FastVert& v2, float u2, float tv2,
                            float near_w, ClipPolyVert out[8], bool& was_clipped) noexcept {
    was_clipped = false;
    const ClipPolyVert tri[3] = {
        {pp.cx_scale * v0.xc, pp.cy_scale * v0.yc, v0.w, u0, tv0},
        {pp.cx_scale * v1.xc, pp.cy_scale * v1.yc, v1.w, u1, tv1},
        {pp.cx_scale * v2.xc, pp.cy_scale * v2.yc, v2.w, u2, tv2},
    };

    const unsigned c0 = clip_outcode(tri[0], near_w);
    const unsigned c1 = clip_outcode(tri[1], near_w);
    const unsigned c2 = clip_outcode(tri[2], near_w);

    if ((c0 & c1 & c2) != 0u) return 0;
    const unsigned cross = c0 | c1 | c2;
    if (cross == 0u) {
        out[0] = tri[0];
        out[1] = tri[1];
        out[2] = tri[2];
        return 3;
    }

    was_clipped = true;
    ClipPolyVert buf_a[8];
    ClipPolyVert buf_b[8];
    const ClipPolyVert* src = tri;
    ClipPolyVert* dst = buf_a;
    int n = 3;

    auto run_plane = [&](auto eval_dist) noexcept -> bool {
        n = clip_poly_plane(src, n, dst, eval_dist);
        if (n < 3) return false;
        src = dst;
        dst = (dst == buf_a) ? buf_b : buf_a;
        return true;
    };

    if ((cross & 1u) && !run_plane([near_w](const ClipPolyVert& v) { return v.w - near_w; })) return 0;
    if ((cross & 2u) && !run_plane([](const ClipPolyVert& v) { return v.gx + v.w; })) return 0;
    if ((cross & 4u) && !run_plane([](const ClipPolyVert& v) { return v.w - v.gx; })) return 0;
    if ((cross & 8u) && !run_plane([](const ClipPolyVert& v) { return v.gy + v.w; })) return 0;
    if ((cross & 16u) && !run_plane([](const ClipPolyVert& v) { return v.w - v.gy; })) return 0;

    for (int i = 0; i < n; ++i) out[i] = src[i];
    return n;
}

inline PicaDynVert make_clip_vert_raw(const ProjParams& pp, float gx, float gy, float w, float z_bias,
                                      float u, float v_uv,
                                      rd::u8 r, rd::u8 g, rd::u8 b, rd::u8 a) noexcept {
    const float w_safe = std::max(static_cast<float>(kLisaNearW), w);
    const float gl_z = pp.cz_a * w_safe + pp.cz_b;
    const float raw_z = 0.5f * (gl_z - w_safe) - z_bias * w_safe;
    const float pica_z = std::clamp(raw_z, -0.9999f * w_safe, -0.0001f * w_safe);
    return PicaDynVert{
        gy,
        -gx,
        pica_z,
        w_safe,
        pack_uv_s16(u * (1.0f / 256.0f)),
        pack_uv_s16(1.0f - v_uv * (1.0f / 256.0f)),
        r, g, b, a,
    };
}

inline PicaDynVert make_clip_vert_raw_f32(const ProjParams& pp, float gx, float gy, float w, float z_bias,
                                          float u, float v_uv,
                                          float r, float g, float b, float a) noexcept {
    return make_clip_vert_raw(pp, gx, gy, w, z_bias, u, v_uv,
                              pack_c8(r), pack_c8(g), pack_c8(b), pack_c8(a));
}

inline float pica_z_from_w(const ProjParams& pp, float w, float z_bias) noexcept {
    const float w_safe = std::max(static_cast<float>(kLisaNearW), w);
    const float gl_z_ndc = pp.cz_a + pp.cz_b / w_safe;
    return std::clamp(0.5f * (gl_z_ndc - 1.0f) - z_bias, -0.9999f, -0.0001f);
}

inline float pica_z_from_inv_w(const ProjParams& pp, float inv_w, float z_bias) noexcept {
    const float gl_z_ndc = pp.cz_a + pp.cz_b * inv_w;
    return std::clamp(0.5f * (gl_z_ndc - 1.0f) - z_bias, -0.9999f, -0.0001f);
}

inline PicaDynVert make_screen_vert_notex(const ProjParams& pp, float sx, float sy, float pica_z,
                                          rd::u8 r, rd::u8 g, rd::u8 b, rd::u8 a,
                                          float w_safe = 1.0f) noexcept {
    const float vp_w = pp.half_vp_w * 2.0f;
    const float vp_h = pp.half_vp_h * 2.0f;
    const float cx = std::clamp(sx, 0.0f, vp_w);
    const float cy = std::clamp(sy, 0.0f, vp_h);
    const float gl_x = cx * pp.inv_vp_w * 2.0f - 1.0f;
    const float gl_y = 1.0f - cy * pp.inv_vp_h * 2.0f;
    return PicaDynVert{gl_y * w_safe, -gl_x * w_safe, pica_z * w_safe, w_safe, 0, 1024, r, g, b, a};
}

inline PicaDynVert make_screen_vert_uv16(const ProjParams& pp, float sx, float sy, float pica_z,
                                         int16_t su, int16_t sv,
                                         rd::u8 r, rd::u8 g, rd::u8 b, rd::u8 a,
                                         float w_safe = 1.0f) noexcept {
    const float vp_w = pp.half_vp_w * 2.0f;
    const float vp_h = pp.half_vp_h * 2.0f;
    const float cx = std::clamp(sx, 0.0f, vp_w);
    const float cy = std::clamp(sy, 0.0f, vp_h);
    const float gl_x = cx * pp.inv_vp_w * 2.0f - 1.0f;
    const float gl_y = 1.0f - cy * pp.inv_vp_h * 2.0f;
    return PicaDynVert{gl_y * w_safe, -gl_x * w_safe, pica_z * w_safe, w_safe, su, sv, r, g, b, a};
}

inline PicaDynVert make_screen_vert(const ProjParams& pp, float sx, float sy, float pica_z,
                                    float u, float v_uv,
                                    rd::u8 r, rd::u8 g, rd::u8 b, rd::u8 a) noexcept {
    const float vp_w = pp.half_vp_w * 2.0f;
    const float vp_h = pp.half_vp_h * 2.0f;
    const float cx = std::clamp(sx, 0.0f, vp_w);
    const float cy = std::clamp(sy, 0.0f, vp_h);
    const float gl_x = cx * pp.inv_vp_w * 2.0f - 1.0f;
    const float gl_y = 1.0f - cy * pp.inv_vp_h * 2.0f;
    return PicaDynVert{
        gl_y,
        -gl_x,
        pica_z,
        1.0f,
        pack_uv_s16(u * (1.0f / 256.0f)),
        pack_uv_s16(1.0f - v_uv * (1.0f / 256.0f)),
        r, g, b, a,
    };
}

inline PicaDynVert make_screen_vert_f32(const ProjParams& pp, float sx, float sy, float pica_z,
                                        float u, float v_uv,
                                        float r, float g, float b, float a) noexcept {
    return make_screen_vert(pp, sx, sy, pica_z, u, v_uv,
                            pack_c8(r), pack_c8(g), pack_c8(b), pack_c8(a));
}

inline PicaDynVert make_hud_vert(float canvas_w, float canvas_h, float sx, float sy,
                                 float u_norm, float v_norm,
                                 float r, float g, float b, float a) noexcept {
    const float gl_x = (sx / canvas_w) * 2.0f - 1.0f;
    const float gl_y = 1.0f - (sy / canvas_h) * 2.0f;
    return PicaDynVert{
        gl_y,
        -gl_x,
        -0.5f,
        1.0f,
        pack_uv_s16(u_norm),
        pack_uv_s16(1.0f - v_norm),
        pack_c8(r), pack_c8(g), pack_c8(b), pack_c8(a),
    };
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

} // namespace

struct CtrRaceRendererPica::Impl {
    bool initialized = false;
    DVLB_s* vsh_dvlb = nullptr;
    shaderProgram_s program{};
    int uLoc_tintClr = -1;
    int uLoc_mvp = -1;
    int uLoc_zBias = -1;
    int uLoc_stereo = -1;
    float stereo_focus_w = 1500.0f;

    C3D_AttrInfo dyn_attr_info{};
    C3D_AttrInfo static_attr_info{};
    C3D_BufInfo dyn_buf_info[2]{};
    PicaDynVert* dyn_vbo[2] = {nullptr, nullptr};
    int vbo_idx = 0;

    // Single contiguous allocation holds static_vbo followed immediately by static_ibo and
    // double-buffered frame_world_ibo so osConvertVirtToPhys(ibo + first) >= base_paddr on real HW.
    C3D_BufInfo static_buf_info{};
    rd::u8* static_mem = nullptr;
    PicaStaticVert* static_vbo = nullptr;
    uint16_t* static_ibo = nullptr;
    uint16_t* frame_world_ibo[2] = {nullptr, nullptr};
    std::size_t static_vert_count = 0;
    std::size_t static_index_count = 0;
    bool static_cap_warned = false;

    // Pointer-stable container: C3D_TexBind(0, &pages[id].tex) stores raw C3D_Tex*.
    std::deque<CachedPage> pages;
    rd::u32 vram_page_count = 0;
    bool last_linear_filter = true;

    // O(1) last-page lookup cache.
    rd::u16 last_page_sheet = 0xFFFFu;
    rd::u32 last_page_offset = 0xFFFFFFFFu;
    rd::u8 last_page_kind = 0xFFu;
    rd::i32 last_page_id = -1;

    rd::i32 cached_track_idx = -1;
    const rd::u8* cached_sheet0_ptr = nullptr;
    rd::hal::Palette256 base_palette{};
    std::array<rd::enhanced::LutBlendEntry, 256> shd_blend{};
    std::array<std::array<uint8_t, 4>, 256> shd_blend_u8{};
    std::array<rd::enhanced::LutBlendEntry, 256> pan_blend{};
    std::array<uint32_t, 256> pan_lut_rgba8{};
    bool blends_valid = false;

    float fade_r = 1.0f;
    float fade_g = 1.0f;
    float fade_b = 1.0f;
    rd::hal::Palette256 last_fade_palette{};
    bool fade_palette_valid = false;
    rd::enhanced::TrackSeamStitcher seam_stitcher;

    // Baked static/rigid mesh cache, coalesced world cells & per-object bindings.
    std::array<rd::i32, 3> world_origin{};
    std::vector<WorldCell> world_cells;
    uint64_t cached_world_mask = 0;
    bool cached_world_mirrored = false;
    bool cached_world_valid = false;
    int cached_world_ibo_slot = 0;
    std::vector<StaticDrawCmd> cached_world_opaque;
    std::vector<StaticDrawCmd> cached_world_cutout;
    rd::u32 cached_world_tri_count = 0;
    std::vector<uint8_t> obj_in_world_cell;
    std::vector<uint8_t> obj_world_has_dyn;
    std::vector<rd::u32> active_obj_indices;
    std::unordered_map<BakedMeshKey, rd::i32, BakedMeshKeyHash> baked_mesh_map;
    std::vector<BakedMesh> baked_meshes;
    std::vector<rd::i32> obj_baked_mesh;
    std::vector<std::vector<BakedSlice>> obj_stitch_slices;
    std::vector<uint8_t> obj_is_dynamic;
    std::vector<uint8_t> obj_mutable_mesh;
    std::vector<uint8_t> obj_in_skid_ring;
    std::vector<uint8_t> obj_is_weather;
    std::vector<uint8_t> obj_is_particle;
    std::vector<rd::i8> obj_vehicle_idx;
    struct FlatVertDedup {
        struct Slot {
            PicaStaticVert v{};
            uint16_t idx = 0;
            uint32_t gen = 0;
        };
        std::vector<Slot> table;
        uint32_t cur_gen = 0;

        static uint32_t hash_vert(const PicaStaticVert& v) noexcept {
            uint32_t w[5]{};
            static_assert(sizeof(PicaStaticVert) == sizeof(w));
            std::memcpy(w, &v, sizeof(w));
            uint32_t h = 2166136261u;
            for (int i = 0; i < 5; ++i) {
                h ^= w[i];
                h *= 0x9e3779b1u;
                h ^= h >> 16;
            }
            return h;
        }

        void reset(std::size_t expected_verts) {
            std::size_t need = 1024u;
            const std::size_t target = expected_verts * 2u + 16u;
            while (need < target) need <<= 1u;
            if (table.size() < need) {
                table.assign(need, Slot{});
                cur_gen = 1u;
                return;
            }
            if (++cur_gen == 0u) {
                for (auto& s : table) s.gen = 0u;
                cur_gen = 1u;
            }
        }

        uint16_t intern(const PicaStaticVert& v, std::vector<PicaStaticVert>& local_verts) {
            const std::size_t mask = table.size() - 1u;
            std::size_t pos = static_cast<std::size_t>(hash_vert(v)) & mask;
            for (;;) {
                Slot& s = table[pos];
                if (s.gen != cur_gen) {
                    const uint16_t idx = static_cast<uint16_t>(local_verts.size());
                    local_verts.push_back(v);
                    s.v = v;
                    s.idx = idx;
                    s.gen = cur_gen;
                    return idx;
                }
                if (std::memcmp(&s.v, &v, sizeof(PicaStaticVert)) == 0) {
                    return s.idx;
                }
                pos = (pos + 1u) & mask;
            }
        }

        void release() {
            table.clear();
            table.shrink_to_fit();
            cur_gen = 0u;
        }
    };
    FlatVertDedup bake_dedup;
    std::vector<PicaStaticVert> bake_local_verts;
    std::vector<uint16_t> bake_local_indices;
    struct PendingSkidPatch {
        std::size_t slot = 0;
        std::array<PicaStaticVert, 12> verts{};
    };
    std::vector<PendingSkidPatch> pending_skids;
    rd::u32 skid_vbo_base = 0;
    rd::u32 skid_ibo_base = 0;
    rd::u32 skid_ring_cap = 0;
    rd::u32 skid_active_count = 0;
    std::size_t last_skid_cursor = 0;
    static constexpr rd::u32 kRainMaxStreaks = 100u;
    rd::u32 rain_vbo_base = 0;
    rd::u32 rain_ibo_base = 0;
    rd::u32 rain_cap_streaks = 0;
    rd::i32 rain_staged_type = 0;
    const rd::u8* rain_staged_mesh = nullptr;
    rd::u32 rain_staged_pcount = 0;
    float rain_staged_hwx = 0.0f;
    float rain_staged_hwy = 0.0f;
    float rain_staged_hwz = 0.0f;
    float snow_staged_hyx = 0.0f;
    float snow_staged_hyy = 0.0f;
    float snow_staged_hyz = 0.0f;
    rd::i32 snow_staged_v1x = 0;
    rd::i32 snow_staged_v1z = 0;
    std::vector<PicaStaticVert> pending_rain_verts;
    bool rain_upload_pending = false;
    std::vector<std::array<float, 3>> weather_rel_verts;
    std::array<rd::i32, 8> particle_shd_pid{-1, -1, -1, -1, -1, -1, -1, -1};

    // Native PICA200 HUD textures (.PAN-encoded GPU_RGBA8).
    HudTexEntry hud_panel_tex{};
    HudTexEntry hud_signs_tex{};
    HudTexEntry hud_start_tex{};
    std::deque<HudTexEntry> hud_sprite_tex;
    int hud_tier = 0;
    bool hud_tex_ready = false;

    struct CandidateObj {
        rd::u32 idx = 0;
        float bx = 0.0f;
        float by = 0.0f;
        float bz = 0.0f;
    };

    // Reusable per-frame scratch buffers.
    std::vector<CandidateObj> candidates;
    std::vector<FastVert> proj_verts;
    std::vector<TriVerts> solid_opaque_tris;
    std::vector<TriVerts> line_blend_tris;
    std::vector<TriVerts> weather_tex_blend_tris;
    rd::i32 weather_tex_pid = -1;
    std::vector<std::vector<TriVerts>> opaque_bins;
    std::vector<std::vector<TriVerts>> cutout_bins;
    std::vector<std::vector<QuadVerts>> particle_blend_bins;
    std::array<rd::i32, kNumBlendBuckets> blend_heads{};
    rd::i32 min_blend_b = kNumBlendBuckets;
    rd::i32 max_blend_b = -1;
    std::vector<BlendBucketTri> blend_items;
    std::vector<ObjectMvp> frame_mvps;
    std::vector<StaticDrawCmd> static_draws_opaque;
    std::vector<StaticDrawCmd> static_draws_cutout;
    std::vector<StaticDrawCmd> static_draws_blend;
    std::vector<DrawBatch> dyn_batches;
    std::vector<HudBatch> hud_batches;
    std::vector<HudBatch> bottom_hud_batches;
    std::vector<DrawBatch> last_drawn_batches;
    int last_drawn_vbo_idx = 0;
    int prepared_vbo_idx = 0;
    std::vector<ViewportPass> passes;
    ::u32 hud_vp_px = 0, hud_vp_py = 0, hud_vp_pw = 240, hud_vp_ph = 400;
    bool has_hud_pass = false;
    bool has_bottom_hud_pass = false;
    PicaRaceStats stats{};
    bool vbo_overflow_logged = false;
    bool page_alloc_fail_logged = false;

    void clear_hud_textures_unlocked() {
        auto del = [](HudTexEntry& e) {
            if (e.tex.data) {
                C3D_TexDelete(&e.tex);
                e.tex = {};
            }
            e.key = nullptr;
            e.tw = e.th = 0;
            e.in_vram = false;
        };
        del(hud_panel_tex);
        del(hud_signs_tex);
        del(hud_start_tex);
        for (auto& e : hud_sprite_tex) del(e);
        hud_sprite_tex.clear();
        hud_tier = 0;
        hud_tex_ready = false;
    }

    void clear_pages() {
        const bool had_gpu_res = !pages.empty() || hud_panel_tex.tex.data ||
                                 hud_signs_tex.tex.data || hud_start_tex.tex.data ||
                                 !hud_sprite_tex.empty();
        if (had_gpu_res) {
            const std::size_t count = pages.size();
            const rd::i32 trk = cached_track_idx;
            C3D_TexBind(0, nullptr);
            wait_gpu_idle();
            for (auto& p : pages) {
                C3D_TexDelete(&p.tex);
            }
            pages.clear();
            clear_hud_textures_unlocked();
            log_printf("PICA", "cleared %lu cached pages (trk=%ld, lin_free=%lu KiB, vram_free=%lu KiB)",
                       static_cast<unsigned long>(count), static_cast<long>(trk),
                       static_cast<unsigned long>(linearSpaceFree() / 1024u),
                       static_cast<unsigned long>(vramSpaceFree() / 1024u));
        }
        vram_page_count = 0;
        static_vert_count = 0;
        static_index_count = 0;
        static_cap_warned = false;
        world_origin = {0, 0, 0};
        world_cells.clear();
        cached_world_mask = 0;
        cached_world_mirrored = false;
        cached_world_valid = false;
        cached_world_ibo_slot = 0;
        cached_world_opaque.clear();
        cached_world_cutout.clear();
        cached_world_tri_count = 0;
        obj_in_world_cell.clear();
        obj_world_has_dyn.clear();
        active_obj_indices.clear();
        baked_mesh_map.clear();
        baked_meshes.clear();
        obj_baked_mesh.clear();
        obj_stitch_slices.clear();
        obj_is_dynamic.clear();
        obj_mutable_mesh.clear();
        obj_in_skid_ring.clear();
        obj_is_weather.clear();
        pending_skids.clear();
        skid_vbo_base = 0;
        skid_ibo_base = 0;
        skid_ring_cap = 0;
        skid_active_count = 0;
        last_skid_cursor = 0;
        rain_vbo_base = 0;
        rain_ibo_base = 0;
        rain_cap_streaks = 0;
        rain_staged_type = 0;
        rain_staged_mesh = nullptr;
        rain_staged_pcount = 0;
        rain_staged_hwx = 0.0f;
        rain_staged_hwy = 0.0f;
        rain_staged_hwz = 0.0f;
        snow_staged_hyx = 0.0f;
        snow_staged_hyy = 0.0f;
        snow_staged_hyz = 0.0f;
        snow_staged_v1x = 0;
        snow_staged_v1z = 0;
        pending_rain_verts.clear();
        rain_upload_pending = false;
        weather_rel_verts.clear();
        particle_shd_pid.fill(-1);
        opaque_bins.clear();
        cutout_bins.clear();
        particle_blend_bins.clear();
        last_page_sheet = 0xFFFFu;
        last_page_offset = 0xFFFFFFFFu;
        last_page_kind = 0xFFu;
        last_page_id = -1;
        cached_track_idx = -1;
        cached_sheet0_ptr = nullptr;
        blends_valid = false;
        obj_is_weather.clear();
        obj_is_particle.clear();
        obj_vehicle_idx.clear();
        bake_dedup.release();
        bake_local_verts.clear();
        bake_local_verts.shrink_to_fit();
        bake_local_indices.clear();
        bake_local_indices.shrink_to_fit();
        fade_palette_valid = false;
        seam_stitcher.clear();
        vbo_overflow_logged = false;
        page_alloc_fail_logged = false;
    }

    void update_filter_all(bool linear) {
        if (last_linear_filter == linear) return;
        last_linear_filter = linear;
        const GPU_TEXTURE_FILTER_PARAM f = linear ? GPU_LINEAR : GPU_NEAREST;
        for (auto& p : pages) {
            C3D_TexSetFilter(&p.tex, f, f);
        }
        if (hud_panel_tex.tex.data) C3D_TexSetFilter(&hud_panel_tex.tex, f, f);
        if (hud_signs_tex.tex.data) C3D_TexSetFilter(&hud_signs_tex.tex, f, f);
        if (hud_start_tex.tex.data) C3D_TexSetFilter(&hud_start_tex.tex, f, f);
        for (auto& e : hud_sprite_tex) {
            if (e.tex.data) C3D_TexSetFilter(&e.tex, f, f);
        }
    }

    void update_fade(const rd::hal::Palette256& current_pal) noexcept {
        if (fade_palette_valid &&
            std::memcmp(last_fade_palette.data(), current_pal.data(), sizeof(last_fade_palette)) == 0) {
            return;
        }
        last_fade_palette = current_pal;
        fade_palette_valid = true;
        double sum_base_r = 0.0, sum_base_g = 0.0, sum_base_b = 0.0;
        double sum_cur_r = 0.0, sum_cur_g = 0.0, sum_cur_b = 0.0;
        for (std::size_t i = 1; i < 256; ++i) {
            const auto& b = base_palette[i];
            const auto& c = current_pal[i];
            if (b.r > 16) { sum_base_r += b.r; sum_cur_r += c.r; }
            if (b.g > 16) { sum_base_g += b.g; sum_cur_g += c.g; }
            if (b.b > 16) { sum_base_b += b.b; sum_cur_b += c.b; }
        }
        fade_r = (sum_base_r > 1.0) ? std::clamp(static_cast<float>(sum_cur_r / sum_base_r), 0.0f, 1.0f) : 1.0f;
        fade_g = (sum_base_g > 1.0) ? std::clamp(static_cast<float>(sum_cur_g / sum_base_g), 0.0f, 1.0f) : 1.0f;
        fade_b = (sum_base_b > 1.0) ? std::clamp(static_cast<float>(sum_cur_b / sum_base_b), 0.0f, 1.0f) : 1.0f;
    }

    rd::i32 get_or_upload_page(const rd::gfx::LisaTextures& textures, rd::u16 sheet_idx,
                               rd::u32 page_offset, rd::u8 kind,
                               void* staging = nullptr, bool allow_vram = false) {
        if (last_page_id >= 0 && last_page_sheet == sheet_idx &&
            last_page_offset == page_offset && last_page_kind == kind) {
            return last_page_id;
        }
        for (std::size_t i = 0; i < pages.size(); ++i) {
            const auto& p = pages[i];
            if (p.sheet == sheet_idx && p.page_offset == page_offset && p.kind == kind) {
                last_page_sheet = sheet_idx;
                last_page_offset = page_offset;
                last_page_kind = kind;
                last_page_id = static_cast<rd::i32>(i);
                return last_page_id;
            }
        }
        if (sheet_idx >= textures.sheets.size()) return -1;
        const auto pixels = textures.sheets[sheet_idx].mip_level(0);
        if (page_offset >= pixels.size()) return -1;

        const std::size_t avail = std::min<std::size_t>(65536, pixels.size() - page_offset);
        const rd::u8* src = pixels.data() + page_offset;
        const GPU_TEXCOLOR gpu_fmt = (kind == 0) ? GPU_RGBA5551 : GPU_RGBA4;
        const GPU_TEXTURE_FILTER_PARAM f = last_linear_filter ? GPU_LINEAR : GPU_NEAREST;

        std::array<uint16_t, 256> lut{};
        if (kind == 0) {
            lut[0] = pack_rgba5551(base_palette[0], false);
            for (std::size_t i = 1; i < 256; ++i) {
                lut[i] = pack_rgba5551(base_palette[i], true);
            }
        } else {
            const auto& blend = (kind == 2) ? pan_blend : shd_blend;
            for (std::size_t i = 0; i < 256; ++i) {
                lut[i] = pack_rgba4(blend[i]);
            }
        }

        CachedPage entry{};
        entry.sheet = sheet_idx;
        entry.page_offset = page_offset;
        entry.kind = kind;
        constexpr ::u32 kBytes = 256u * 256u * sizeof(uint16_t);

        if (allow_vram && staging != nullptr) {
            uint16_t* dst = static_cast<uint16_t*>(staging);
            const rd::u32 src_h = static_cast<rd::u32>(std::min<std::size_t>(256, (avail + 255u) / 256u));
            morton_swizzle_rect(src, 256u, src_h, 256u, lut.data(), dst, 256u, 256u);
            if (!upload_tex_2d(entry.tex, 256u, 256u, gpu_fmt, dst, kBytes,
                               GPU_REPEAT, f, true, entry.in_vram)) {
                if (!page_alloc_fail_logged) {
                    page_alloc_fail_logged = true;
                    log_printf("PICA", "ERROR: page alloc(256x256, kind=%u) failed at %lu pages",
                               static_cast<unsigned>(kind), static_cast<unsigned long>(pages.size()));
                }
                return -1;
            }
        } else {
            if (!C3D_TexInit(&entry.tex, 256, 256, gpu_fmt)) {
                if (!page_alloc_fail_logged) {
                    page_alloc_fail_logged = true;
                    log_printf("PICA",
                               "ERROR: C3D_TexInit(256x256, kind=%u) failed at %lu pages (lin_free=%lu KiB)",
                               static_cast<unsigned>(kind), static_cast<unsigned long>(pages.size()),
                               static_cast<unsigned long>(linearSpaceFree() / 1024u));
                }
                return -1;
            }
            C3D_TexSetWrap(&entry.tex, GPU_REPEAT, GPU_REPEAT);
            C3D_TexSetFilter(&entry.tex, f, f);
            uint16_t* dst = static_cast<uint16_t*>(entry.tex.data);
            const rd::u32 src_h = static_cast<rd::u32>(std::min<std::size_t>(256, (avail + 255u) / 256u));
            morton_swizzle_rect(src, 256u, src_h, 256u, lut.data(), dst, 256u, 256u);
            GSPGPU_FlushDataCache(dst, kBytes);
            entry.in_vram = false;
        }

        if (entry.in_vram) ++vram_page_count;
        const rd::i32 id = static_cast<rd::i32>(pages.size());
        pages.push_back(entry);
        opaque_bins.emplace_back();
        opaque_bins.back().reserve(64);
        cutout_bins.emplace_back();
        cutout_bins.back().reserve(32);
        particle_blend_bins.emplace_back();
        particle_blend_bins.back().reserve(32);
        last_page_sheet = sheet_idx;
        last_page_offset = page_offset;
        last_page_kind = kind;
        last_page_id = id;
        return id;
    }

    HudTexEntry* get_or_upload_hud_sprite_tex(const rd::gfx::SpriteImageEntry& img,
                                              void* staging, bool allow_vram) {
        const rd::u8* key = img.atlas_page ? img.atlas_page : img.standalone_pixels.data();
        if (!key) return nullptr;
        for (auto& e : hud_sprite_tex) {
            if (e.key == key) return &e;
        }

        uint16_t tw = 256, th = 256;
        rd::u32 sw = 256, sh = 256, spitch = 256;
        if (!img.atlas_page) {
            if (img.width <= 0 || img.height <= 0 || img.stride < img.width ||
                img.standalone_pixels.size() < std::size_t(img.stride) * img.height) {
                return nullptr;
            }
            sw = static_cast<rd::u32>(img.width);
            sh = static_cast<rd::u32>(img.height);
            spitch = static_cast<rd::u32>(img.stride);
            tw = next_pow2_tex(sw);
            th = next_pow2_tex(sh);
        }

        const std::size_t bytes = std::size_t(tw) * std::size_t(th) * sizeof(uint32_t);
        const GPU_TEXTURE_FILTER_PARAM f = last_linear_filter ? GPU_LINEAR : GPU_NEAREST;

        HudTexEntry entry{};
        entry.key = key;
        entry.tw = tw;
        entry.th = th;

        if (allow_vram && staging != nullptr && bytes <= kStagingBytes) {
            uint32_t* dst = static_cast<uint32_t*>(staging);
            morton_swizzle_rect(key, sw, sh, spitch, pan_lut_rgba8.data(), dst, tw, th);
            if (!upload_tex_2d(entry.tex, tw, th, GPU_RGBA8, dst, bytes,
                               GPU_CLAMP_TO_EDGE, f, true, entry.in_vram)) {
                return nullptr;
            }
        } else {
            if (!C3D_TexInit(&entry.tex, tw, th, GPU_RGBA8)) return nullptr;
            C3D_TexSetWrap(&entry.tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
            C3D_TexSetFilter(&entry.tex, f, f);
            uint32_t* dst = static_cast<uint32_t*>(entry.tex.data);
            morton_swizzle_rect(key, sw, sh, spitch, pan_lut_rgba8.data(), dst, tw, th);
            GSPGPU_FlushDataCache(dst, static_cast<::u32>(bytes));
            entry.in_vram = false;
        }
        hud_sprite_tex.push_back(entry);
        return &hud_sprite_tex.back();
    }

    void upload_hud_sheet(HudTexEntry& out, const rd::u8* src, rd::u32 sw, rd::u32 sh,
                          rd::u32 spitch, void* staging) {
        if (!src || sw == 0 || sh == 0) return;
        const uint16_t tw = next_pow2_tex(sw);
        const uint16_t th = next_pow2_tex(sh);
        const std::size_t bytes = std::size_t(tw) * std::size_t(th) * sizeof(uint32_t);
        if (bytes > kStagingBytes) return;
        const GPU_TEXTURE_FILTER_PARAM f = last_linear_filter ? GPU_LINEAR : GPU_NEAREST;
        uint32_t* dst = static_cast<uint32_t*>(staging);
        morton_swizzle_rect(src, sw, sh, spitch, pan_lut_rgba8.data(), dst, tw, th);
        out.key = src;
        out.tw = tw;
        out.th = th;
        upload_tex_2d(out.tex, tw, th, GPU_RGBA8, dst, bytes,
                      GPU_CLAMP_TO_EDGE, f, true, out.in_vram);
    }

    void push_blend_tri(rd::i32 bucket, DrawState state, rd::i32 page_id,
                        const PicaDynVert& a, const PicaDynVert& b, const PicaDynVert& c) {
        const rd::i32 bi = std::clamp<rd::i32>(bucket >> 3, 0, kNumBlendBuckets - 1);
        if (bi < min_blend_b) min_blend_b = bi;
        if (bi > max_blend_b) max_blend_b = bi;
        const rd::i32 idx = static_cast<rd::i32>(blend_items.size());
        blend_items.push_back(BlendBucketTri{blend_heads[bi], state, page_id, a, b, c});
        blend_heads[bi] = idx;
    }

    void emit_dyn_tri(PicaDynVert* vbo_dst, std::size_t& vert_count,
                      DrawState state, rd::i32 page_id,
                      const PicaDynVert& a, const PicaDynVert& b, const PicaDynVert& c) {
        if (vert_count + 3 > kMaxDynVerts) {
            if (!vbo_overflow_logged) {
                vbo_overflow_logged = true;
                log_printf("PICA", "WARN: dynamic VBO cap hit (%lu verts)",
                           static_cast<unsigned long>(kMaxDynVerts));
            }
            return;
        }
        if (!dyn_batches.empty() && dyn_batches.back().state == state &&
            dyn_batches.back().page_id == page_id) {
            dyn_batches.back().count += 3;
        } else {
            dyn_batches.push_back(DrawBatch{static_cast<rd::u32>(vert_count), 3u, state, page_id});
        }
        vbo_dst[vert_count + 0] = a;
        vbo_dst[vert_count + 1] = b;
        vbo_dst[vert_count + 2] = c;
        vert_count += 3;
    }

    void emit_bin_batch(PicaDynVert* vbo_dst, std::size_t& vert_count,
                        DrawState state, rd::i32 page_id, const std::vector<TriVerts>& tris) {
        if (tris.empty()) return;
        const std::size_t max_tris = (kMaxDynVerts > vert_count) ? ((kMaxDynVerts - vert_count) / 3u) : 0u;
        const std::size_t n = std::min(tris.size(), max_tris);
        if (n == 0) return;
        const rd::u32 first = static_cast<rd::u32>(vert_count);
        for (std::size_t i = 0; i < n; ++i) {
            vbo_dst[vert_count + 0] = tris[i].v0;
            vbo_dst[vert_count + 1] = tris[i].v1;
            vbo_dst[vert_count + 2] = tris[i].v2;
            vert_count += 3;
        }
        dyn_batches.push_back(DrawBatch{first, static_cast<rd::u32>(n * 3u), state, page_id});
    }

    void emit_quad_bin_batch(PicaDynVert* vbo_dst, std::size_t& vert_count,
                             DrawState state, rd::i32 page_id, const std::vector<QuadVerts>& quads) {
        if (quads.empty()) return;
        const std::size_t max_quads = (kMaxDynVerts > vert_count) ? ((kMaxDynVerts - vert_count) / 6u) : 0u;
        const std::size_t n = std::min(quads.size(), max_quads);
        if (n == 0) return;
        const rd::u32 first = static_cast<rd::u32>(vert_count);
        for (std::size_t i = 0; i < n; ++i) {
            const auto& q = quads[i];
            vbo_dst[vert_count + 0] = q.v0;
            vbo_dst[vert_count + 1] = q.v1;
            vbo_dst[vert_count + 2] = q.v2;
            vbo_dst[vert_count + 3] = q.v0;
            vbo_dst[vert_count + 4] = q.v2;
            vbo_dst[vert_count + 5] = q.v3;
            vert_count += 6;
        }
        dyn_batches.push_back(DrawBatch{first, static_cast<rd::u32>(n * 6u), state, page_id});
    }

    void emit_hud_quad(PicaDynVert* vbo_dst, std::size_t& vert_count, C3D_Tex* tex,
                       float canvas_w, float canvas_h,
                       float x0, float y0, float x1, float y1,
                       float u0, float v0, float u1, float v1,
                       float r = 1.0f, float g = 1.0f, float b = 1.0f, float a = 1.0f,
                       std::vector<HudBatch>* dst_batches = nullptr) {
        if (vert_count + 6 > kMaxDynVerts) return;
        auto& batches = dst_batches ? *dst_batches : hud_batches;
        const PicaDynVert q0 = make_hud_vert(canvas_w, canvas_h, x0, y0, u0, v0, r, g, b, a);
        const PicaDynVert q1 = make_hud_vert(canvas_w, canvas_h, x1, y0, u1, v0, r, g, b, a);
        const PicaDynVert q2 = make_hud_vert(canvas_w, canvas_h, x1, y1, u1, v1, r, g, b, a);
        const PicaDynVert q3 = make_hud_vert(canvas_w, canvas_h, x0, y1, u0, v1, r, g, b, a);
        if (!batches.empty() && batches.back().tex == tex) {
            batches.back().count += 6;
        } else {
            batches.push_back(HudBatch{static_cast<rd::u32>(vert_count), 6u, tex});
        }
        vbo_dst[vert_count + 0] = q0;
        vbo_dst[vert_count + 1] = q1;
        vbo_dst[vert_count + 2] = q2;
        vbo_dst[vert_count + 3] = q0;
        vbo_dst[vert_count + 4] = q2;
        vbo_dst[vert_count + 5] = q3;
        vert_count += 6;
    }

    void emit_hud_tri(PicaDynVert* vbo_dst, std::size_t& vert_count, C3D_Tex* tex,
                      const PicaDynVert& v0, const PicaDynVert& v1, const PicaDynVert& v2,
                      std::vector<HudBatch>* dst_batches = nullptr) {
        if (vert_count + 3 > kMaxDynVerts) return;
        auto& batches = dst_batches ? *dst_batches : hud_batches;
        if (!batches.empty() && batches.back().tex == tex) {
            batches.back().count += 3;
        } else {
            batches.push_back(HudBatch{static_cast<rd::u32>(vert_count), 3u, tex});
        }
        vbo_dst[vert_count + 0] = v0;
        vbo_dst[vert_count + 1] = v1;
        vbo_dst[vert_count + 2] = v2;
        vert_count += 3;
    }

    void emit_hud_sprite(PicaDynVert* vbo_dst, std::size_t& vert_count,
                         const rd::gfx::SpriteAtlas& sprites, rd::gfx::SpriteHandleId handle,
                         float canvas_w, float canvas_h, float sx_scale, float sy_scale,
                         rd::i32 pos_x_fp8, rd::i32 pos_y_fp8, float scale = 1.0f,
                         std::vector<HudBatch>* dst_batches = nullptr) {
        const auto* rec = sprites.get_handle(handle);
        if (!rec || rec->image_id == 0) return;
        const auto img = sprites.get_image(rec->image_id);
        if (img.width <= 0 || img.height <= 0) return;
        HudTexEntry* tex = get_or_upload_hud_sprite_tex(img, nullptr, false);
        if (!tex || !tex->tex.data) return;

        const float ox = static_cast<float>(rec->origin_x) * (1.0f / 256.0f);
        const float oy = static_cast<float>(rec->origin_y) * (1.0f / 256.0f);
        const float px = static_cast<float>(pos_x_fp8) * (1.0f / 256.0f);
        const float py = static_cast<float>(pos_y_fp8) * (1.0f / 256.0f);
        const float x0 = px - ox * scale;
        const float y0 = py - oy * scale;
        const float x1 = x0 + static_cast<float>(img.width) * scale;
        const float y1 = y0 + static_cast<float>(img.height) * scale;
        const float u0 = img.atlas_page ? static_cast<float>(img.atlas_u) / 256.0f : 0.0f;
        const float v0 = img.atlas_page ? static_cast<float>(img.atlas_v) / 256.0f : 0.0f;
        const float u1 = u0 + static_cast<float>(img.width) / static_cast<float>(tex->tw);
        const float v1 = v0 + static_cast<float>(img.height) / static_cast<float>(tex->th);
        emit_hud_quad(vbo_dst, vert_count, &tex->tex, canvas_w, canvas_h,
                      x0 * sx_scale, y0 * sy_scale, x1 * sx_scale, y1 * sy_scale,
                      u0, v0, u1, v1, 1.0f, 1.0f, 1.0f, 1.0f, dst_batches);
    }

    void emit_hud_wipe(PicaDynVert* vbo_dst, std::size_t& vert_count,
                       float canvas_w, float canvas_h, float progress) {
        if (progress >= 100.0f) return;
        const float scale_h = canvas_h / 200.0f;
        const float ry = std::max(0.0f, 4.0f * progress * scale_h);
        const float rx = std::max(0.0f, 0.75f * ry * (canvas_w / std::max(1.0f, canvas_h)));
        const float cx = canvas_w * 0.5f;
        const float cy = canvas_h * 0.5f;
        // Skip once the ellipse completely covers the canvas corners.
        if (rx > 0.0f && ry > 0.0f) {
            const float dx = cx / rx;
            const float dy = cy / ry;
            if (dx * dx + dy * dy <= 0.96f) return;
        }

        const float feather = 12.0f * scale_h;
        const float in_rx = std::max(0.0f, rx - feather);
        const float in_ry = std::max(0.0f, ry - feather);
        const float far_r = std::hypot(cx, cy) + 16.0f;
        constexpr int kSegs = 40;
        constexpr float kTwoPi = 6.28318530717958647692f;

        if (rx <= 0.5f || ry <= 0.5f) {
            emit_hud_quad(vbo_dst, vert_count, nullptr, canvas_w, canvas_h,
                          0.0f, 0.0f, canvas_w, canvas_h, 0.0f, 0.0f, 0.0f, 0.0f,
                          0.0f, 0.0f, 0.0f, 0.0f);
            return;
        }

        for (int i = 0; i < kSegs; ++i) {
            const float a0 = (static_cast<float>(i) / static_cast<float>(kSegs)) * kTwoPi;
            const float a1 = (static_cast<float>(i + 1) / static_cast<float>(kSegs)) * kTwoPi;
            const float c0 = std::cos(a0), s0 = std::sin(a0);
            const float c1 = std::cos(a1), s1 = std::sin(a1);

            const PicaDynVert p_in0 = make_hud_vert(canvas_w, canvas_h, cx + in_rx * c0, cy + in_ry * s0, 0, 0, 0, 0, 0, 1.0f);
            const PicaDynVert p_in1 = make_hud_vert(canvas_w, canvas_h, cx + in_rx * c1, cy + in_ry * s1, 0, 0, 0, 0, 0, 1.0f);
            const PicaDynVert p_mid0 = make_hud_vert(canvas_w, canvas_h, cx + rx * c0, cy + ry * s0, 0, 0, 0, 0, 0, 0.0f);
            const PicaDynVert p_mid1 = make_hud_vert(canvas_w, canvas_h, cx + rx * c1, cy + ry * s1, 0, 0, 0, 0, 0, 0.0f);
            const PicaDynVert p_far0 = make_hud_vert(canvas_w, canvas_h, cx + far_r * c0, cy + far_r * s0, 0, 0, 0, 0, 0, 0.0f);
            const PicaDynVert p_far1 = make_hud_vert(canvas_w, canvas_h, cx + far_r * c1, cy + far_r * s1, 0, 0, 0, 0, 0, 0.0f);

            // Feathered rim (transparent inner edge -> black outer edge).
            emit_hud_tri(vbo_dst, vert_count, nullptr, p_in0, p_mid0, p_mid1);
            emit_hud_tri(vbo_dst, vert_count, nullptr, p_in0, p_mid1, p_in1);
            // Solid black outer mask.
            emit_hud_tri(vbo_dst, vert_count, nullptr, p_mid0, p_far0, p_far1);
            emit_hud_tri(vbo_dst, vert_count, nullptr, p_mid0, p_far1, p_mid1);
        }
    }

    void bake_skid_verts(const rd::gfx::LisaSpatialObject& obj, PicaStaticVert* dst) noexcept {
        if (!obj.linked || obj.released || obj.binding.mesh.empty()) {
            std::memset(dst, 0, 12u * sizeof(PicaStaticVert));
            return;
        }
        const rd::u8* cur = obj.binding.mesh.data();
        const rd::u8* end = cur + obj.binding.mesh.size();
        rd::u32 vcount = 0, pcount = 0;
        if (!read_u32_ptr(cur, end, vcount) || !read_u32_ptr(cur, end, pcount) ||
            vcount > 8u || vcount > static_cast<rd::u32>(end - cur) / 12u) {
            std::memset(dst, 0, 12u * sizeof(PicaStaticVert));
            return;
        }
        const float ox_rel = static_cast<float>(obj.position[0] - world_origin[0]);
        const float oy_rel = static_cast<float>(obj.position[1] - world_origin[1]);
        const float oz_rel = static_cast<float>(obj.position[2] - world_origin[2]);
        std::array<std::array<float, 3>, 8> wverts{};
        for (rd::u32 vi = 0; vi < vcount; ++vi) {
            rd::i32 vx = 0, vy = 0, vz = 0;
            read_i32_ptr(cur, end, vx);
            read_i32_ptr(cur, end, vy);
            read_i32_ptr(cur, end, vz);
            wverts[vi] = {
                ox_rel + static_cast<float>(vx),
                oy_rel - static_cast<float>(vy),
                oz_rel + static_cast<float>(vz),
            };
        }
        std::size_t out_v = 0;
        for (rd::u32 pi = 0; pi < pcount && out_v + 3u <= 12u; ++pi) {
            rd::u32 header = 0;
            if (!read_u32_ptr(cur, end, header)) break;
            const rd::u8 op = static_cast<rd::u8>(header);
            if (op != 20u) break;
            rd::u32 vi[3]{}, payload = 0;
            if (!read_u32_ptr(cur, end, vi[0]) || !read_u32_ptr(cur, end, vi[1]) ||
                !read_u32_ptr(cur, end, vi[2]) || !read_u32_ptr(cur, end, payload)) {
                break;
            }
            if (vi[0] >= vcount || vi[1] >= vcount || vi[2] >= vcount) break;
            const auto& e = shd_blend_u8[static_cast<rd::u8>(payload & 255u)];
            for (int k = 0; k < 3; ++k) {
                const auto& p = wverts[vi[k]];
                dst[out_v++] = PicaStaticVert{p[0], p[1], p[2], 0, 0, e[0], e[1], e[2], e[3]};
            }
        }
        if (out_v < 12u) {
            std::memset(dst + out_v, 0, (12u - out_v) * sizeof(PicaStaticVert));
        }
    }

    void bake_skid_slot(std::size_t slot, const rd::gfx::LisaSpatialObject& obj) noexcept {
        if (!static_vbo || slot >= skid_ring_cap) return;
        bake_skid_verts(obj, static_vbo + skid_vbo_base + slot * 12u);
    }

    rd::i32 bake_mesh(const rd::gfx::LisaTextures& textures,
                      const rd::gfx::LisaObjectDescriptor&, // unused
                      const rd::gfx::LisaSpatialObject& obj,
                      bool adaptive_batches, void* staging) {
        (void)staging;
        const rd::u16 sheet_idx = static_cast<rd::u16>(obj.binding.texture_sheet);
        const rd::i16 material = static_cast<rd::i16>(obj.binding.option_a);
        const BakedMeshKey key{
            sheet_idx,
            static_cast<rd::u8>(material >= 100 ? 1u : 0u),
            static_cast<rd::u8>(adaptive_batches ? 1u : 0u),
            obj.binding.mesh.data(),
            obj.binding.mesh.size(),
        };
        if (auto it = baked_mesh_map.find(key); it != baked_mesh_map.end()) {
            return it->second;
        }
        if (!static_vbo || obj.binding.mesh.empty()) return -1;

        const rd::u8* cur = obj.binding.mesh.data();
        const rd::u8* end = cur + obj.binding.mesh.size();
        rd::u32 vcount = 0, pcount = 0;
        if (!read_u32_ptr(cur, end, vcount) || !read_u32_ptr(cur, end, pcount) ||
            vcount > static_cast<rd::u32>(end - cur) / 12u) {
            return -1;
        }

        std::vector<std::array<float, 3>> verts(vcount);
        for (rd::u32 vi = 0; vi < vcount; ++vi) {
            rd::i32 vx = 0, vy = 0, vz = 0;
            read_i32_ptr(cur, end, vx);
            read_i32_ptr(cur, end, vy);
            read_i32_ptr(cur, end, vz);
            verts[vi] = {static_cast<float>(vx), static_cast<float>(vy), static_cast<float>(vz)};
        }

        struct LocalTri {
            DrawState state;
            rd::i32 page_id;
            rd::u8 zb_bucket;
            PicaStaticVert v0, v1, v2;
        };
        std::vector<LocalTri> collected;
        collected.reserve(pcount);
        bool has_dyn = false;
        bool extended_run = false;

        for (rd::u32 pi = 0; pi < pcount; ++pi) {
            rd::u32 header = 0;
            if (!read_u32_ptr(cur, end, header)) break;
            const rd::u8 op = static_cast<rd::u8>(header);
            const rd::i32 nverts = polygon_vertex_count(op);
            if (nverts == 0) break;
            rd::u32 vi[3]{};
            bool valid = true;
            for (rd::i32 j = 0; j < nverts; ++j) {
                if (!read_u32_ptr(cur, end, vi[j]) || vi[j] >= vcount) {
                    valid = false;
                    break;
                }
            }
            if (!valid) break;
            if (op != 17) extended_run = (op == 21 && adaptive_batches);

            if (op == 1 || op == 2) {
                cur += 4;
                has_dyn = true;
            } else if (op == 11 || op == 12) {
                cur += 4;
                has_dyn = true;
            } else if (op == 13) {
                cur += 12;
                has_dyn = true;
            } else if (op == 7 || op == 8) {
                cur += 28;
                has_dyn = true;
            } else if (op == 20) {
                rd::u32 payload = 0;
                if (!read_u32_ptr(cur, end, payload)) break;
                const auto& e = shd_blend_u8[static_cast<rd::u8>(payload & 255u)];
                const auto& p0 = verts[vi[0]];
                const auto& p1 = verts[vi[1]];
                const auto& p2 = verts[vi[2]];
                collected.push_back(LocalTri{
                    DrawState::solid_blend, -1, 6u,
                    PicaStaticVert{p0[0], p0[1], p0[2], 0, 0, e[0], e[1], e[2], e[3]},
                    PicaStaticVert{p1[0], p1[1], p1[2], 0, 0, e[0], e[1], e[2], e[3]},
                    PicaStaticVert{p2[0], p2[1], p2[2], 0, 0, e[0], e[1], e[2], e[3]},
                });
            } else if (op == 19 || op == 23) {
                rd::i32 uv[6]{};
                rd::u32 page_offset = 0;
                bool ok = true;
                for (int j = 0; j < 6; ++j) {
                    if (!read_i32_ptr(cur, end, uv[j])) ok = false;
                }
                if (!ok || !read_u32_ptr(cur, end, page_offset)) break;
                const rd::i32 pid = get_or_upload_page(textures, sheet_idx, page_offset, 1u, staging, true);
                if (pid < 0) {
                    has_dyn = true;
                    continue;
                }
                wrap_tri_uv_fp16(uv);
                const auto& p0 = verts[vi[0]];
                const auto& p1 = verts[vi[1]];
                const auto& p2 = verts[vi[2]];
                collected.push_back(LocalTri{
                    DrawState::tex_blend, pid, 5u,
                    PicaStaticVert{p0[0], p0[1], p0[2], pack_uv_fp16_s16(uv[0]), pack_uv_fp16_s16(65536 - uv[1]), 255, 255, 255, 255},
                    PicaStaticVert{p1[0], p1[1], p1[2], pack_uv_fp16_s16(uv[2]), pack_uv_fp16_s16(65536 - uv[3]), 255, 255, 255, 255},
                    PicaStaticVert{p2[0], p2[1], p2[2], pack_uv_fp16_s16(uv[4]), pack_uv_fp16_s16(65536 - uv[5]), 255, 255, 255, 255},
                });
            } else if (op == 15 || op == 16) {
                rd::u32 payload = 0;
                if (!read_u32_ptr(cur, end, payload)) break;
                const auto col = base_palette[static_cast<rd::u8>(payload & 255u)];
                const rd::u8 zb = (material >= 100) ? 1u : 0u;
                const auto& p0 = verts[vi[0]];
                const auto& p1 = verts[vi[1]];
                const auto& p2 = verts[vi[2]];
                collected.push_back(LocalTri{
                    DrawState::solid_opaque, -1, zb,
                    PicaStaticVert{p0[0], p0[1], p0[2], 0, 0, col.r, col.g, col.b, 255},
                    PicaStaticVert{p1[0], p1[1], p1[2], 0, 0, col.r, col.g, col.b, 255},
                    PicaStaticVert{p2[0], p2[1], p2[2], 0, 0, col.r, col.g, col.b, 255},
                });
            } else if (op == 17 || op == 18 || op == 21 || op == 22) {
                rd::i32 uv[6]{};
                rd::u32 page_offset = 0;
                bool ok = true;
                for (int j = 0; j < 6; ++j) {
                    if (!read_i32_ptr(cur, end, uv[j])) ok = false;
                }
                if (!ok || !read_u32_ptr(cur, end, page_offset)) break;
                const rd::i32 pid = get_or_upload_page(textures, sheet_idx, page_offset, 0u, staging, true);
                if (pid < 0) {
                    has_dyn = true;
                    continue;
                }
                const bool opaque = (op == 17 || op == 21);
                const DrawState st = opaque ? DrawState::tex_opaque : DrawState::tex_cutout;
                const rd::u8 zb = opaque
                                      ? ((material >= 100 || op == 21 || extended_run) ? 1u : 0u)
                                      : ((material >= 100 || op == 22) ? 2u : 3u);
                wrap_tri_uv_fp16(uv);
                const auto& p0 = verts[vi[0]];
                const auto& p1 = verts[vi[1]];
                const auto& p2 = verts[vi[2]];
                collected.push_back(LocalTri{
                    st, pid, zb,
                    PicaStaticVert{p0[0], p0[1], p0[2], pack_uv_fp16_s16(uv[0]), pack_uv_fp16_s16(65536 - uv[1]), 255, 255, 255, 255},
                    PicaStaticVert{p1[0], p1[1], p1[2], pack_uv_fp16_s16(uv[2]), pack_uv_fp16_s16(65536 - uv[3]), 255, 255, 255, 255},
                    PicaStaticVert{p2[0], p2[1], p2[2], pack_uv_fp16_s16(uv[4]), pack_uv_fp16_s16(65536 - uv[5]), 255, 255, 255, 255},
                });
            }
        }

        BakedMesh bm{};
        bm.mesh_ptr = obj.binding.mesh.data();
        bm.mesh_size = obj.binding.mesh.size();
        bm.sheet = sheet_idx;
        bm.has_dynamic_ops = has_dyn;
        if (collected.empty()) {
            bm.fully_baked = true;
            const rd::i32 id = static_cast<rd::i32>(baked_meshes.size());
            baked_meshes.push_back(std::move(bm));
            baked_mesh_map.emplace(key, id);
            return id;
        }

        std::sort(collected.begin(), collected.end(), [](const LocalTri& a, const LocalTri& b) {
            if (a.state != b.state) return a.state < b.state;
            if (a.page_id != b.page_id) return a.page_id < b.page_id;
            return a.zb_bucket < b.zb_bucket;
        });

        bake_local_verts.clear();
        bake_local_indices.clear();
        bake_local_verts.reserve(collected.size());
        bake_local_indices.reserve(collected.size() * 3u);
        bake_dedup.reset(collected.size() * 3u);

        for (const auto& t : collected) {
            const rd::u32 first = static_cast<rd::u32>(static_index_count + bake_local_indices.size());
            bake_local_indices.push_back(bake_dedup.intern(t.v0, bake_local_verts));
            bake_local_indices.push_back(bake_dedup.intern(t.v1, bake_local_verts));
            bake_local_indices.push_back(bake_dedup.intern(t.v2, bake_local_verts));
            if (!bm.slices.empty() && bm.slices.back().state == t.state &&
                bm.slices.back().page_id == t.page_id && bm.slices.back().zb_bucket == t.zb_bucket) {
                bm.slices.back().count += 3u;
            } else {
                bm.slices.push_back(BakedSlice{first, 3u, t.state, t.page_id, t.zb_bucket});
            }
        }

        if (static_vert_count + bake_local_verts.size() > kMaxStaticVerts ||
            static_index_count + bake_local_indices.size() > kMaxStaticIndices) {
            if (!static_cap_warned) {
                static_cap_warned = true;
                log_printf("PICA", "WARN: static VBO/IBO cap hit (v=%lu/%lu i=%lu/%lu); overflow stays dynamic",
                           static_cast<unsigned long>(static_vert_count),
                           static_cast<unsigned long>(kMaxStaticVerts),
                           static_cast<unsigned long>(static_index_count),
                           static_cast<unsigned long>(kMaxStaticIndices));
            }
            return -1;
        }

        const std::size_t base_v = static_vert_count;
        const std::size_t base_i = static_index_count;
        std::memcpy(static_vbo + base_v, bake_local_verts.data(),
                    bake_local_verts.size() * sizeof(PicaStaticVert));
        for (std::size_t k = 0; k < bake_local_indices.size(); ++k) {
            static_ibo[base_i + k] = static_cast<uint16_t>(base_v + bake_local_indices[k]);
        }
        static_vert_count += bake_local_verts.size();
        static_index_count += bake_local_indices.size();
        bm.fully_baked = true;
        const rd::i32 id = static_cast<rd::i32>(baked_meshes.size());
        baked_meshes.push_back(std::move(bm));
        baked_mesh_map.emplace(key, id);
        return id;
    }
};

CtrRaceRendererPica::CtrRaceRendererPica() : impl_(std::make_unique<Impl>()) {}

CtrRaceRendererPica::~CtrRaceRendererPica() {
    shutdown();
}

bool CtrRaceRendererPica::init() {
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

    AttrInfo_Init(&impl_->dyn_attr_info);
    AttrInfo_AddLoader(&impl_->dyn_attr_info, 0, GPU_FLOAT, 4);         // v0: clip pos (x,y,z,w)
    AttrInfo_AddLoader(&impl_->dyn_attr_info, 1, GPU_SHORT, 2);         // v1: uv * 1024
    AttrInfo_AddLoader(&impl_->dyn_attr_info, 2, GPU_UNSIGNED_BYTE, 4); // v2: rgba 0..255

    AttrInfo_Init(&impl_->static_attr_info);
    AttrInfo_AddLoader(&impl_->static_attr_info, 0, GPU_FLOAT, 3);         // v0: pos (x,y,z, w=1.0)
    AttrInfo_AddLoader(&impl_->static_attr_info, 1, GPU_SHORT, 2);         // v1: uv * 1024
    AttrInfo_AddLoader(&impl_->static_attr_info, 2, GPU_UNSIGNED_BYTE, 4); // v2: rgba 0..255

    const std::size_t dyn_bytes = kMaxDynVerts * sizeof(PicaDynVert);
    for (int i = 0; i < 2; ++i) {
        impl_->dyn_vbo[i] = static_cast<PicaDynVert*>(linearAlloc(dyn_bytes));
        if (!impl_->dyn_vbo[i]) {
            log_printf("PICA", "ERROR: dyn_vbo[%d] (%lu KiB) linearAlloc failed (lin_free=%lu KiB)",
                       i, static_cast<unsigned long>(dyn_bytes / 1024u),
                       static_cast<unsigned long>(linearSpaceFree() / 1024u));
            shutdown();
            return false;
        }
        BufInfo_Init(&impl_->dyn_buf_info[i]);
        BufInfo_Add(&impl_->dyn_buf_info[i], impl_->dyn_vbo[i], sizeof(PicaDynVert), 3, 0x210);
    }

    const std::size_t static_vbo_bytes = kMaxStaticVerts * sizeof(PicaStaticVert);
    const std::size_t static_ibo_bytes = kMaxStaticIndices * sizeof(uint16_t);
    const std::size_t frame_ibo_bytes = kMaxWorldFrameIndices * sizeof(uint16_t);
    const std::size_t static_total_bytes = static_vbo_bytes + static_ibo_bytes + frame_ibo_bytes * 2u;
    impl_->static_mem = static_cast<rd::u8*>(linearAlloc(static_total_bytes));
    if (!impl_->static_mem) {
        log_printf("PICA", "WARN: static_mem (%lu KiB) linearAlloc failed; falling back to dynamic path",
                   static_cast<unsigned long>(static_total_bytes / 1024u));
    } else {
        impl_->static_vbo = reinterpret_cast<PicaStaticVert*>(impl_->static_mem);
        impl_->static_ibo = reinterpret_cast<uint16_t*>(impl_->static_mem + static_vbo_bytes);
        impl_->frame_world_ibo[0] = reinterpret_cast<uint16_t*>(impl_->static_mem + static_vbo_bytes + static_ibo_bytes);
        impl_->frame_world_ibo[1] = reinterpret_cast<uint16_t*>(impl_->static_mem + static_vbo_bytes + static_ibo_bytes + frame_ibo_bytes);
        BufInfo_Init(&impl_->static_buf_info);
        BufInfo_Add(&impl_->static_buf_info, impl_->static_vbo, sizeof(PicaStaticVert), 3, 0x210);
    }

    impl_->solid_opaque_tris.reserve(256);
    impl_->line_blend_tris.reserve(512);
    impl_->weather_tex_blend_tris.reserve(512);
    impl_->blend_heads.fill(-1);
    impl_->min_blend_b = kNumBlendBuckets;
    impl_->max_blend_b = -1;
    impl_->blend_items.reserve(512);
    impl_->frame_mvps.reserve(256);
    impl_->static_draws_opaque.reserve(256);
    impl_->static_draws_cutout.reserve(128);
    impl_->static_draws_blend.reserve(128);
    impl_->dyn_batches.reserve(128);
    impl_->hud_batches.reserve(32);
    impl_->initialized = true;
    log_printf("PICA", "initialized (dyn=%lu KiB x2, static=%lu KiB [vbo=%lu+ibo=%lu+fibo=%lux2], lin_free=%lu KiB, vram_free=%lu KiB)",
               static_cast<unsigned long>(dyn_bytes / 1024u),
               static_cast<unsigned long>(impl_->static_mem ? (static_total_bytes / 1024u) : 0u),
               static_cast<unsigned long>(impl_->static_mem ? (static_vbo_bytes / 1024u) : 0u),
               static_cast<unsigned long>(impl_->static_mem ? (static_ibo_bytes / 1024u) : 0u),
               static_cast<unsigned long>(impl_->static_mem ? (frame_ibo_bytes / 1024u) : 0u),
               static_cast<unsigned long>(linearSpaceFree() / 1024u),
               static_cast<unsigned long>(vramSpaceFree() / 1024u));
    return true;
}

void CtrRaceRendererPica::shutdown() {
    if (!impl_) return;
    if (!impl_->pages.empty() || impl_->dyn_vbo[0] || impl_->dyn_vbo[1] || impl_->static_mem) {
        wait_gpu_idle();
    }
    impl_->clear_pages();
    for (int i = 0; i < 2; ++i) {
        if (impl_->dyn_vbo[i]) {
            linearFree(impl_->dyn_vbo[i]);
            impl_->dyn_vbo[i] = nullptr;
        }
    }
    if (impl_->static_mem) {
        linearFree(impl_->static_mem);
        impl_->static_mem = nullptr;
        impl_->static_vbo = nullptr;
        impl_->static_ibo = nullptr;
        impl_->frame_world_ibo[0] = nullptr;
        impl_->frame_world_ibo[1] = nullptr;
    }
    if (impl_->vsh_dvlb) {
        shaderProgramFree(&impl_->program);
        DVLB_Free(impl_->vsh_dvlb);
        impl_->vsh_dvlb = nullptr;
    }
    impl_->initialized = false;
}

void CtrRaceRendererPica::release_track_textures() {
    if (impl_) impl_->clear_pages();
}

bool CtrRaceRendererPica::ensure_track_ready(const rd::EngineContext& ctx, bool linear_filter) {
    if (!impl_->initialized) return false;
    const auto& w = ctx.world;
    const auto& lisa = ctx.lisa;
    if (w.racers.empty() || w.cameras.empty() || lisa.textures.sheets.empty()) return false;

    const rd::i32 track_idx = std::clamp<rd::i32>(w.track.index, 0, 6);
    const rd::u8* sheet0_ptr = lisa.textures.sheets[0].mip_level(0).data();
    if (impl_->cached_track_idx == track_idx && impl_->cached_sheet0_ptr == sheet0_ptr &&
        impl_->blends_valid) {
        impl_->update_filter_all(linear_filter);
        return true;
    }

    const ::u64 t0 = svcGetSystemTick();
    impl_->clear_pages();
    impl_->last_linear_filter = linear_filter;
    impl_->cached_track_idx = track_idx;
    impl_->cached_sheet0_ptr = sheet0_ptr;

    bool clear_nonzero = false;
    for (const auto& c : w.scene.weather.clear_palette) {
        if (c.r || c.g || c.b) { clear_nonzero = true; break; }
    }
    impl_->base_palette = clear_nonzero ? w.scene.weather.clear_palette : ctx.primary_surface.palette;
    rd::enhanced::fit_lut_blend_table(w.raster.shade, impl_->base_palette, impl_->shd_blend);
    for (std::size_t i = 0; i < 256; ++i) {
        const auto& e = impl_->shd_blend[i];
        impl_->shd_blend_u8[i] = {pack_c8(e.add_r), pack_c8(e.add_g), pack_c8(e.add_b), pack_c8(e.mul)};
    }
    rd::enhanced::fit_lut_blend_table(w.raster.panel_lookup, impl_->base_palette, impl_->pan_blend);
    impl_->pan_blend[0] = {0.0f, 0.0f, 0.0f, 1.0f};
    for (std::size_t i = 0; i < 256; ++i) {
        impl_->pan_lut_rgba8[i] = pack_rgba8_blend(impl_->pan_blend[i]);
    }
    impl_->blends_valid = true;

    impl_->seam_stitcher.ensure_built(ctx);

    void* staging = linearAlloc(kStagingBytes);
    const auto& objs = lisa.spatial_objects;
    impl_->obj_baked_mesh.assign(objs.size(), -1);
    impl_->obj_stitch_slices.assign(objs.size(), {});
    impl_->obj_is_dynamic.assign(objs.size(), 0);
    impl_->obj_mutable_mesh.assign(objs.size(), 0);
    impl_->obj_in_skid_ring.assign(objs.size(), 0);
    impl_->obj_is_weather.assign(objs.size(), 0);
    impl_->obj_is_particle.assign(objs.size(), 0);
    impl_->obj_vehicle_idx.assign(objs.size(), rd::i8{-1});
    impl_->obj_in_world_cell.assign(objs.size(), 0);
    impl_->obj_world_has_dyn.assign(objs.size(), 0);

    auto mark_dyn = [&](rd::u32 idx) {
        if (idx < impl_->obj_is_dynamic.size()) impl_->obj_is_dynamic[idx] = 1;
    };
    auto mark_mutable = [&](rd::u32 idx) {
        if (idx < impl_->obj_is_dynamic.size()) {
            impl_->obj_is_dynamic[idx] = 1;
            impl_->obj_mutable_mesh[idx] = 1;
        }
    };
    for (std::size_t vi = 0; vi < w.scene.vehicles.size(); ++vi) {
        const auto& v = w.scene.vehicles[vi];
        mark_dyn(v.body.object.value);
        if (v.body.object.value < impl_->obj_vehicle_idx.size()) {
            impl_->obj_vehicle_idx[v.body.object.value] = static_cast<rd::i8>(vi);
        }
        for (const auto& wh : v.wheels) {
            mark_dyn(wh.object.value);
            if (wh.object.value < impl_->obj_vehicle_idx.size()) {
                impl_->obj_vehicle_idx[wh.object.value] = static_cast<rd::i8>(vi);
            }
        }
        mark_mutable(v.shadow.object.value);
        mark_dyn(v.projection.object.value);
        mark_dyn(v.name.object.value);
    }
    for (const auto& d : w.scene.scenery_particles) {
        mark_mutable(d.object.value);
        if (d.object.value < impl_->obj_is_particle.size()) impl_->obj_is_particle[d.object.value] = 1;
    }
    for (const auto& d : w.scene.weather.objects) {
        mark_mutable(d.object.value);
        if (d.object.value < impl_->obj_is_weather.size()) impl_->obj_is_weather[d.object.value] = 1;
    }
    for (const auto& d : w.scene.arrows) mark_dyn(d.object.value);
    for (const auto& d : w.scene.flares) mark_dyn(d.object.value);
    for (const auto& d : w.scene.skids) mark_mutable(d.object.value);
    for (const auto& d : w.replay.parts) mark_dyn(d.object.value);
    for (const auto& tr : w.track.animations.tracks) {
        if (tr.object_index < w.scene.placements.size()) {
            mark_dyn(w.scene.placements[tr.object_index].object.value);
        }
    }
    for (std::size_t pi = 0; pi < w.scene.placements.size() && pi < w.track.animations.offsets.size(); ++pi) {
        if (w.track.animations.offsets[pi] != -1) {
            mark_dyn(w.scene.placements[pi].object.value);
        }
    }
    for (const auto& cp : w.scene.checkpoints) {
        if (cp.placement >= 0 && static_cast<std::size_t>(cp.placement) < w.scene.placements.size()) {
            mark_dyn(w.scene.placements[static_cast<std::size_t>(cp.placement)].object.value);
        }
    }

    // Compute world origin (midpoint of eligible static objects) so baked floats stay small/exact.
    bool have_origin = false;
    rd::i32 min_ox = 0, max_ox = 0, min_oy = 0, max_oy = 0, min_oz = 0, max_oz = 0;
    for (rd::u32 oi = 0; oi < objs.size(); ++oi) {
        const auto& obj = objs[oi];
        if (impl_->obj_is_dynamic[oi] || !obj.linked || obj.released || obj.binding.mesh.empty()) continue;
        if (!have_origin) {
            min_ox = max_ox = obj.position[0];
            min_oy = max_oy = obj.position[1];
            min_oz = max_oz = obj.position[2];
            have_origin = true;
        } else {
            min_ox = std::min(min_ox, obj.position[0]);
            max_ox = std::max(max_ox, obj.position[0]);
            min_oy = std::min(min_oy, obj.position[1]);
            max_oy = std::max(max_oy, obj.position[1]);
            min_oz = std::min(min_oz, obj.position[2]);
            max_oz = std::max(max_oz, obj.position[2]);
        }
    }
    if (have_origin) {
        impl_->world_origin = {
            static_cast<rd::i32>((static_cast<rd::i64>(min_ox) + max_ox) / 2),
            static_cast<rd::i32>((static_cast<rd::i64>(min_oy) + max_oy) / 2),
            static_cast<rd::i32>((static_cast<rd::i64>(min_oz) + max_oz) / 2),
        };
    }

    // Phase 1 of bake: coalesce immovable unrotated track chunks (+ stitch + static translucents)
    // into coarse spatial WorldCells sharing one world_mvp per viewport.
    const bool adaptive_batches = lisa.textures.adaptive_batches();
    if (impl_->static_vbo && have_origin) {
        struct CellTri {
            DrawState state;
            rd::i32 page_id;
            rd::u8 zb_bucket;
            PicaStaticVert v0, v1, v2;
        };
        struct CellAccum {
            std::vector<rd::u32> objects;
            std::vector<CellTri> tris;
            float min_x = 1e30f, max_x = -1e30f;
            float min_y = 1e30f, max_y = -1e30f;
            float min_z = 1e30f, max_z = -1e30f;
        };
        std::unordered_map<WorldCellKey, CellAccum, WorldCellKeyHash> cell_map;
        const rd::i32 wox = impl_->world_origin[0];
        const rd::i32 woy = impl_->world_origin[1];
        const rd::i32 woz = impl_->world_origin[2];
        constexpr float kInvUv = 1.0f / 65536.0f;

        for (rd::u32 oi = 0; oi < objs.size(); ++oi) {
            const auto& obj = objs[oi];
            if (impl_->obj_is_dynamic[oi] || !obj.linked || obj.released || obj.binding.mesh.empty()) continue;

            const WorldCellKey key{
                static_cast<rd::i16>(obj.binding.option_c),
                floor_div_i32(obj.position[0], kWorldCellSize),
                floor_div_i32(obj.position[2], kWorldCellSize),
            };
            auto& acc = cell_map[key];
            acc.objects.push_back(oi);

            const rd::u16 sheet_idx = static_cast<rd::u16>(obj.binding.texture_sheet);
            const rd::i16 material = static_cast<rd::i16>(obj.binding.option_a);
            const rd::u8* cur = obj.binding.mesh.data();
            const rd::u8* end = cur + obj.binding.mesh.size();
            rd::u32 vcount = 0, pcount = 0;
            if (!read_u32_ptr(cur, end, vcount) || !read_u32_ptr(cur, end, pcount) ||
                vcount > static_cast<rd::u32>(end - cur) / 12u) {
                continue;
            }

            const float ox_rel = static_cast<float>(obj.position[0] - wox);
            const float oy_rel = static_cast<float>(obj.position[1] - woy);
            const float oz_rel = static_cast<float>(obj.position[2] - woz);
            const bool has_rot =
                (obj.parameter[0] != 0 || obj.parameter[1] != 0 || obj.parameter[2] != 0);
            std::vector<std::array<float, 3>> wverts(vcount);
            if (!has_rot) {
                for (rd::u32 vi = 0; vi < vcount; ++vi) {
                    rd::i32 vx = 0, vy = 0, vz = 0;
                    read_i32_ptr(cur, end, vx);
                    read_i32_ptr(cur, end, vy);
                    read_i32_ptr(cur, end, vz);
                    // Match !has_rot column-1 negation directly in world-relative space.
                    wverts[vi] = {
                        ox_rel + static_cast<float>(vx),
                        oy_rel - static_cast<float>(vy),
                        oz_rel + static_cast<float>(vz),
                    };
                }
            } else {
                const auto r = compute_local_rotation_f64(obj.parameter, lisa.sine);
                for (rd::u32 vi = 0; vi < vcount; ++vi) {
                    rd::i32 vx = 0, vy = 0, vz = 0;
                    read_i32_ptr(cur, end, vx);
                    read_i32_ptr(cur, end, vy);
                    read_i32_ptr(cur, end, vz);
                    const double dvx = static_cast<double>(vx);
                    const double dvy = static_cast<double>(vy);
                    const double dvz = static_cast<double>(vz);
                    wverts[vi] = {
                        ox_rel + static_cast<float>(r[0] * dvx + r[1] * dvy + r[2] * dvz),
                        oy_rel + static_cast<float>(r[3] * dvx + r[4] * dvy + r[5] * dvz),
                        oz_rel + static_cast<float>(r[6] * dvx + r[7] * dvy + r[8] * dvz),
                    };
                }
            }

            auto expand_bounds = [&](const std::array<float, 3>& p) {
                // Convert back to true Y sign only for frustum-sphere bounds (world_origin + p).
                const float fx = static_cast<float>(wox) + p[0];
                const float fy = static_cast<float>(woy) + p[1];
                const float fz = static_cast<float>(woz) + p[2];
                if (fx < acc.min_x) acc.min_x = fx;
                if (fx > acc.max_x) acc.max_x = fx;
                if (fy < acc.min_y) acc.min_y = fy;
                if (fy > acc.max_y) acc.max_y = fy;
                if (fz < acc.min_z) acc.min_z = fz;
                if (fz > acc.max_z) acc.max_z = fz;
            };

            bool extended_run = false;
            bool obj_has_dyn = false;
            for (rd::u32 pi = 0; pi < pcount; ++pi) {
                rd::u32 header = 0;
                if (!read_u32_ptr(cur, end, header)) break;
                const rd::u8 op = static_cast<rd::u8>(header);
                const rd::i32 nverts = polygon_vertex_count(op);
                if (nverts == 0) break;
                rd::u32 vi[3]{};
                bool valid = true;
                for (rd::i32 j = 0; j < nverts; ++j) {
                    if (!read_u32_ptr(cur, end, vi[j]) || vi[j] >= vcount) {
                        valid = false;
                        break;
                    }
                }
                if (!valid) break;
                if (op != 17) extended_run = (op == 21 && adaptive_batches);

                if (op == 1 || op == 2 || op == 11 || op == 12) {
                    cur += 4;
                    obj_has_dyn = true;
                } else if (op == 13) {
                    cur += 12;
                    obj_has_dyn = true;
                } else if (op == 7 || op == 8) {
                    rd::u32 pl[7]{};
                    bool ok = true;
                    for (int j = 0; j < 7; ++j) {
                        if (!read_u32_ptr(cur, end, pl[j])) ok = false;
                    }
                    if (!ok) break;
                    impl_->get_or_upload_page(lisa.textures, sheet_idx, pl[4],
                                              op == 7 ? 1u : 2u, staging, true);
                    obj_has_dyn = true;
                } else if (op == 15 || op == 16 || op == 20) {
                    rd::u32 payload = 0;
                    if (!read_u32_ptr(cur, end, payload)) break;
                    const rd::u8 cidx = static_cast<rd::u8>(payload & 255u);
                    const auto& p0 = wverts[vi[0]];
                    const auto& p1 = wverts[vi[1]];
                    const auto& p2 = wverts[vi[2]];
                    expand_bounds(p0);
                    expand_bounds(p1);
                    expand_bounds(p2);
                    if (op == 20) {
                        const auto& e = impl_->shd_blend_u8[cidx];
                        acc.tris.push_back(CellTri{
                            DrawState::solid_blend, -1, 6u,
                            PicaStaticVert{p0[0], p0[1], p0[2], 0, 0, e[0], e[1], e[2], e[3]},
                            PicaStaticVert{p1[0], p1[1], p1[2], 0, 0, e[0], e[1], e[2], e[3]},
                            PicaStaticVert{p2[0], p2[1], p2[2], 0, 0, e[0], e[1], e[2], e[3]},
                        });
                    } else {
                        const auto col = impl_->base_palette[cidx];
                        const rd::u8 zb = (material >= 100) ? 1u : 0u;
                        acc.tris.push_back(CellTri{
                            DrawState::solid_opaque, -1, zb,
                            PicaStaticVert{p0[0], p0[1], p0[2], 0, 0, col.r, col.g, col.b, 255},
                            PicaStaticVert{p1[0], p1[1], p1[2], 0, 0, col.r, col.g, col.b, 255},
                            PicaStaticVert{p2[0], p2[1], p2[2], 0, 0, col.r, col.g, col.b, 255},
                        });
                    }
                } else {
                    rd::i32 uv[6]{};
                    rd::u32 page_offset = 0;
                    bool ok = true;
                    for (int j = 0; j < 6; ++j) {
                        if (!read_i32_ptr(cur, end, uv[j])) ok = false;
                    }
                    if (!ok || !read_u32_ptr(cur, end, page_offset)) break;
                    const bool opaque = (op == 17 || op == 21);
                    const bool cutout = (op == 18 || op == 22);
                    const rd::u8 kind = (opaque || cutout) ? 0u : 1u;
                    const rd::i32 pid = impl_->get_or_upload_page(
                        lisa.textures, sheet_idx, page_offset, kind, staging, true);
                    if (pid < 0) {
                        obj_has_dyn = true;
                        continue;
                    }
                    const DrawState st = opaque ? DrawState::tex_opaque
                                                : (cutout ? DrawState::tex_cutout : DrawState::tex_blend);
                    const rd::u8 zb = opaque
                                          ? ((material >= 100 || op == 21 || extended_run) ? 1u : 0u)
                                          : (cutout ? ((material >= 100 || op == 22) ? 2u : 3u) : 5u);
                    wrap_tri_uv_fp16(uv);
                    const auto& p0 = wverts[vi[0]];
                    const auto& p1 = wverts[vi[1]];
                    const auto& p2 = wverts[vi[2]];
                    expand_bounds(p0);
                    expand_bounds(p1);
                    expand_bounds(p2);
                    acc.tris.push_back(CellTri{
                        st, pid, zb,
                        PicaStaticVert{p0[0], p0[1], p0[2], pack_uv_fp16_s16(uv[0]), pack_uv_fp16_s16(65536 - uv[1]), 255, 255, 255, 255},
                        PicaStaticVert{p1[0], p1[1], p1[2], pack_uv_fp16_s16(uv[2]), pack_uv_fp16_s16(65536 - uv[3]), 255, 255, 255, 255},
                        PicaStaticVert{p2[0], p2[1], p2[2], pack_uv_fp16_s16(uv[4]), pack_uv_fp16_s16(65536 - uv[5]), 255, 255, 255, 255},
                    });
                }
            }
            if (obj_has_dyn) impl_->obj_world_has_dyn[oi] = 1;

            // Coalesce TrackSeamStitcher triangles directly into the same world cell.
            const auto st_range = impl_->seam_stitcher.range_for_object(oi);
            if (st_range.count > 0) {
                const auto& st_tris = impl_->seam_stitcher.triangles();
                const rd::u8* mesh_base = obj.binding.mesh.data();
                const std::size_t mesh_size = obj.binding.mesh.size();
                for (rd::u32 si = 0; si < st_range.count; ++si) {
                    const auto& st = st_tris[static_cast<std::size_t>(st_range.first + si)];
                    if (static_cast<std::size_t>(st.src_uv_byte_offset) + 28u > mesh_size) continue;
                    const rd::u8* uvp = mesh_base + st.src_uv_byte_offset;
                    rd::i32 uv[6]{};
                    rd::u32 page_offset = 0;
                    std::memcpy(uv, uvp, 24);
                    std::memcpy(&page_offset, uvp + 24, 4);
                    const rd::i32 pid = impl_->get_or_upload_page(
                        lisa.textures, sheet_idx, page_offset, 0u, staging, true);
                    if (pid < 0) continue;
                    const rd::u8 ea = st.edge_vi[0], eb = st.edge_vi[1], ec = st.edge_vi[2];
                    const float ua = uv[2 * ea] * kInvUv, va = uv[2 * ea + 1] * kInvUv;
                    const float ub = uv[2 * eb] * kInvUv, vb = uv[2 * eb + 1] * kInvUv;
                    const float uc = uv[2 * ec] * kInvUv, vc = uv[2 * ec + 1] * kInvUv;
                    PicaStaticVert sv[3]{};
                    for (int k = 0; k < 3; ++k) {
                        const float t = st.uv_t[k];
                        const float eu = ua + (ub - ua) * t;
                        const float ev = va + (vb - va) * t;
                        const float su = eu + (uc - eu) * 0.02f;
                        const float sv_t = ev + (vc - ev) * 0.02f;
                        // world_mvp uses vm_f directly (no Y negate).
                        const std::array<float, 3> wp = {
                            static_cast<float>(st.world_pos[k][0] - wox),
                            static_cast<float>(st.world_pos[k][1] - woy),
                            static_cast<float>(st.world_pos[k][2] - woz),
                        };
                        expand_bounds(wp);
                        sv[k] = PicaStaticVert{wp[0], wp[1], wp[2], pack_uv_s16(su), pack_uv_s16(1.0f - sv_t), 255, 255, 255, 255};
                    }
                    acc.tris.push_back(CellTri{DrawState::tex_opaque, pid, 4u, sv[0], sv[1], sv[2]});
                }
            }
        }

        // Flush accumulated world cells into static_vbo + static_ibo sorted by (state, page_id, zb_bucket).
        for (auto& kv : cell_map) {
            auto& acc = kv.second;
            if (acc.tris.empty()) {
                for (rd::u32 oi : acc.objects) impl_->obj_in_world_cell[oi] = 1;
                continue;
            }
            std::sort(acc.tris.begin(), acc.tris.end(), [](const CellTri& a, const CellTri& b) {
                if (a.state != b.state) return a.state < b.state;
                if (a.page_id != b.page_id) return a.page_id < b.page_id;
                return a.zb_bucket < b.zb_bucket;
            });

            impl_->bake_local_verts.clear();
            impl_->bake_local_indices.clear();
            impl_->bake_local_verts.reserve(acc.tris.size());
            impl_->bake_local_indices.reserve(acc.tris.size() * 3u);
            impl_->bake_dedup.reset(acc.tris.size() * 3u);

            WorldCell cell{};
            cell.vis_region = kv.first.vis_region;
            cell.center_x = 0.5f * (acc.min_x + acc.max_x);
            cell.center_y = 0.5f * (acc.min_y + acc.max_y);
            cell.center_z = 0.5f * (acc.min_z + acc.max_z);
            cell.half_x = 0.5f * (acc.max_x - acc.min_x) + 32.0f;
            cell.half_y = 0.5f * (acc.max_y - acc.min_y) + 32.0f;
            cell.half_z = 0.5f * (acc.max_z - acc.min_z) + 32.0f;

            auto push_slice = [](std::vector<BakedSlice>& list, rd::u32 first,
                                 DrawState st, rd::i32 pid, rd::u8 zb) {
                if (!list.empty() && list.back().state == st &&
                    list.back().page_id == pid && list.back().zb_bucket == zb) {
                    list.back().count += 3u;
                } else {
                    list.push_back(BakedSlice{first, 3u, st, pid, zb});
                }
            };
            for (const auto& t : acc.tris) {
                const rd::u32 first =
                    static_cast<rd::u32>(impl_->static_index_count + impl_->bake_local_indices.size());
                impl_->bake_local_indices.push_back(impl_->bake_dedup.intern(t.v0, impl_->bake_local_verts));
                impl_->bake_local_indices.push_back(impl_->bake_dedup.intern(t.v1, impl_->bake_local_verts));
                impl_->bake_local_indices.push_back(impl_->bake_dedup.intern(t.v2, impl_->bake_local_verts));
                if (t.state == DrawState::tex_cutout) {
                    push_slice(cell.cutout_slices, first, t.state, t.page_id, t.zb_bucket);
                } else if (t.state == DrawState::solid_blend || t.state == DrawState::tex_blend) {
                    push_slice(cell.blend_slices, first, t.state, t.page_id, t.zb_bucket);
                } else {
                    push_slice(cell.opaque_slices, first, t.state, t.page_id, t.zb_bucket);
                }
            }

            if (impl_->static_vert_count + impl_->bake_local_verts.size() > kMaxStaticVerts ||
                impl_->static_index_count + impl_->bake_local_indices.size() > kMaxStaticIndices) {
                if (!impl_->static_cap_warned) {
                    impl_->static_cap_warned = true;
                    log_printf("PICA", "WARN: static VBO/IBO cap hit during world cell bake (v=%lu/%lu i=%lu/%lu)",
                               static_cast<unsigned long>(impl_->static_vert_count),
                               static_cast<unsigned long>(kMaxStaticVerts),
                               static_cast<unsigned long>(impl_->static_index_count),
                               static_cast<unsigned long>(kMaxStaticIndices));
                }
                continue;
            }
            const std::size_t base_v = impl_->static_vert_count;
            const std::size_t base_i = impl_->static_index_count;
            std::memcpy(impl_->static_vbo + base_v, impl_->bake_local_verts.data(),
                        impl_->bake_local_verts.size() * sizeof(PicaStaticVert));
            for (std::size_t k = 0; k < impl_->bake_local_indices.size(); ++k) {
                impl_->static_ibo[base_i + k] = static_cast<uint16_t>(base_v + impl_->bake_local_indices[k]);
            }
            impl_->static_vert_count += impl_->bake_local_verts.size();
            impl_->static_index_count += impl_->bake_local_indices.size();
            for (rd::u32 oi : acc.objects) impl_->obj_in_world_cell[oi] = 1;
            impl_->world_cells.push_back(std::move(cell));
        }
    }

    const std::size_t world_verts = impl_->static_vert_count;
    const std::size_t world_indices = impl_->static_index_count;

    // Reserve persistent GPU world-space skid ring inside static_vbo + static_ibo (zero extra LinRAM).
    if (impl_->static_vbo && have_origin && !w.scene.skids.empty()) {
        const rd::u32 need_skid_verts = static_cast<rd::u32>(w.scene.skids.size()) * 12u;
        if (impl_->static_vert_count + need_skid_verts <= kMaxStaticVerts &&
            impl_->static_index_count + need_skid_verts <= kMaxStaticIndices) {
            impl_->skid_vbo_base = static_cast<rd::u32>(impl_->static_vert_count);
            impl_->skid_ibo_base = static_cast<rd::u32>(impl_->static_index_count);
            impl_->skid_ring_cap = static_cast<rd::u32>(w.scene.skids.size());
            std::memset(impl_->static_vbo + impl_->skid_vbo_base, 0,
                        static_cast<std::size_t>(need_skid_verts) * sizeof(PicaStaticVert));
            for (rd::u32 k = 0; k < need_skid_verts; ++k) {
                impl_->static_ibo[impl_->skid_ibo_base + k] = static_cast<uint16_t>(impl_->skid_vbo_base + k);
            }
            impl_->static_vert_count += need_skid_verts;
            impl_->static_index_count += need_skid_verts;
            impl_->skid_active_count = 0;
            for (std::size_t si = 0; si < w.scene.skids.size(); ++si) {
                const rd::u32 oi = w.scene.skids[si].object.value;
                if (oi < impl_->obj_in_skid_ring.size()) impl_->obj_in_skid_ring[oi] = 1;
                if (oi < objs.size() && objs[oi].linked && !objs[oi].released && !objs[oi].binding.mesh.empty()) {
                    impl_->bake_skid_slot(si, objs[oi]);
                    impl_->skid_active_count = std::max<rd::u32>(impl_->skid_active_count,
                                                                 static_cast<rd::u32>(si + 1));
                }
            }
            impl_->last_skid_cursor = w.scene.skid_cursor % w.scene.skids.size();
        }
    }

    // Reserve persistent GPU static rain ribbon buffer inside static_vbo + static_ibo (8 KiB + 1.2 KiB).
    impl_->rain_vbo_base = 0;
    impl_->rain_ibo_base = 0;
    impl_->rain_cap_streaks = 0;
    impl_->rain_staged_type = 0;
    impl_->rain_staged_mesh = nullptr;
    impl_->rain_staged_pcount = 0;
    impl_->rain_staged_hwx = 0.0f;
    impl_->rain_staged_hwy = 0.0f;
    impl_->rain_staged_hwz = 0.0f;
    impl_->pending_rain_verts.clear();
    impl_->rain_upload_pending = false;
    if (impl_->static_vbo && impl_->static_ibo) {
        constexpr rd::u32 kRainVerts = Impl::kRainMaxStreaks * 4u;
        constexpr rd::u32 kRainIndices = Impl::kRainMaxStreaks * 6u;
        if (impl_->static_vert_count + kRainVerts <= kMaxStaticVerts &&
            impl_->static_index_count + kRainIndices <= kMaxStaticIndices) {
            impl_->rain_vbo_base = static_cast<rd::u32>(impl_->static_vert_count);
            impl_->rain_ibo_base = static_cast<rd::u32>(impl_->static_index_count);
            impl_->rain_cap_streaks = Impl::kRainMaxStreaks;
            std::memset(impl_->static_vbo + impl_->rain_vbo_base, 0,
                        static_cast<std::size_t>(kRainVerts) * sizeof(PicaStaticVert));
            for (rd::u32 j = 0; j < Impl::kRainMaxStreaks; ++j) {
                const uint16_t v = static_cast<uint16_t>(impl_->rain_vbo_base + j * 4u);
                uint16_t* dst_idx = impl_->static_ibo + impl_->rain_ibo_base + j * 6u;
                dst_idx[0] = v;
                dst_idx[1] = static_cast<uint16_t>(v + 1u);
                dst_idx[2] = static_cast<uint16_t>(v + 2u);
                dst_idx[3] = v;
                dst_idx[4] = static_cast<uint16_t>(v + 2u);
                dst_idx[5] = static_cast<uint16_t>(v + 3u);
            }
            impl_->static_vert_count += kRainVerts;
            impl_->static_index_count += kRainIndices;
        }
    }

    // Phase 2 of bake: instanced meshes for cars, animated props, and any overflow.
    rd::gfx::LisaObjectDescriptor dummy_desc{};
    impl_->active_obj_indices.clear();
    for (rd::u32 oi = 0; oi < objs.size(); ++oi) {
        const auto& obj = objs[oi];
        const bool in_cell = impl_->obj_in_world_cell[oi] != 0;
        const bool in_skid_ring = impl_->obj_in_skid_ring[oi] != 0;
        if ((!in_cell || impl_->obj_world_has_dyn[oi]) && !in_skid_ring) {
            impl_->active_obj_indices.push_back(oi);
        }
        if (in_cell || in_skid_ring || obj.released || obj.binding.mesh.empty()) continue;
        if (impl_->obj_mutable_mesh[oi] != 0) continue;

        impl_->obj_baked_mesh[oi] = impl_->bake_mesh(lisa.textures, dummy_desc, obj,
                                                     adaptive_batches, staging);

        // Pre-upload any .SHD/.PAN pages referenced by dynamic/instanced meshes into VRAM.
        const rd::u16 sheet_idx = static_cast<rd::u16>(obj.binding.texture_sheet);
        const rd::u8* cur = obj.binding.mesh.data();
        const rd::u8* end = cur + obj.binding.mesh.size();
        rd::u32 vcount = 0, pcount = 0;
        if (read_u32_ptr(cur, end, vcount) && read_u32_ptr(cur, end, pcount) &&
            vcount <= static_cast<rd::u32>(end - cur) / 12u) {
            cur += std::size_t(vcount) * 12u;
            for (rd::u32 pi = 0; pi < pcount; ++pi) {
                rd::u32 header = 0;
                if (!read_u32_ptr(cur, end, header)) break;
                const rd::u8 op = static_cast<rd::u8>(header);
                const rd::i32 nv = polygon_vertex_count(op);
                if (nv == 0) break;
                if (cur + std::size_t(nv) * 4u > end) break;
                cur += std::size_t(nv) * 4u;
                if (op == 1 || op == 2 || op == 11 || op == 12 || op == 15 || op == 16 || op == 20) {
                    cur += 4;
                } else if (op == 13) {
                    cur += 12;
                } else if (op == 7 || op == 8) {
                    rd::u32 pl[7]{};
                    bool ok = true;
                    for (int j = 0; j < 7; ++j) {
                        if (!read_u32_ptr(cur, end, pl[j])) ok = false;
                    }
                    if (!ok) break;
                    impl_->get_or_upload_page(lisa.textures, sheet_idx, pl[4],
                                              op == 7 ? 1u : 2u, staging, true);
                } else if (op == 19 || op == 23) {
                    rd::u32 pl[7]{};
                    bool ok = true;
                    for (int j = 0; j < 7; ++j) {
                        if (!read_u32_ptr(cur, end, pl[j])) ok = false;
                    }
                    if (!ok) break;
                    impl_->get_or_upload_page(lisa.textures, sheet_idx, pl[6], 1u, staging, true);
                } else {
                    cur += 28;
                }
            }
        }

        // Bake TrackSeamStitcher triangles for non-cell static non-rotated fallback objects.
        const bool has_rot = (obj.parameter[0] != 0 || obj.parameter[1] != 0 || obj.parameter[2] != 0);
        if (impl_->static_vbo && !impl_->obj_is_dynamic[oi] && !has_rot) {
            const auto st_range = impl_->seam_stitcher.range_for_object(oi);
            if (st_range.count > 0) {
                const auto& st_tris = impl_->seam_stitcher.triangles();
                const rd::u8* mesh_base = obj.binding.mesh.data();
                const std::size_t mesh_size = obj.binding.mesh.size();
                auto& out_slices = impl_->obj_stitch_slices[oi];
                for (rd::u32 si = 0; si < st_range.count; ++si) {
                    if (impl_->static_vert_count + 3u > kMaxStaticVerts ||
                        impl_->static_index_count + 3u > kMaxStaticIndices) break;
                    const auto& st = st_tris[static_cast<std::size_t>(st_range.first + si)];
                    if (static_cast<std::size_t>(st.src_uv_byte_offset) + 28u > mesh_size) continue;
                    const rd::u8* uvp = mesh_base + st.src_uv_byte_offset;
                    rd::i32 uv[6]{};
                    rd::u32 page_offset = 0;
                    std::memcpy(uv, uvp, 24);
                    std::memcpy(&page_offset, uvp + 24, 4);
                    const rd::i32 pid = impl_->get_or_upload_page(
                        lisa.textures, sheet_idx, page_offset, 0u, staging, true);
                    if (pid < 0) continue;

                    const rd::u8 ea = st.edge_vi[0], eb = st.edge_vi[1], ec = st.edge_vi[2];
                    const float ua = uv[2 * ea] * (1.0f / 65536.0f), va = uv[2 * ea + 1] * (1.0f / 65536.0f);
                    const float ub = uv[2 * eb] * (1.0f / 65536.0f), vb = uv[2 * eb + 1] * (1.0f / 65536.0f);
                    const float uc = uv[2 * ec] * (1.0f / 65536.0f), vc = uv[2 * ec + 1] * (1.0f / 65536.0f);
                    const rd::u32 first = static_cast<rd::u32>(impl_->static_index_count);
                    for (int k = 0; k < 3; ++k) {
                        const float t = st.uv_t[k];
                        const float su = (ua + (ub - ua) * t) + (uc - (ua + (ub - ua) * t)) * 0.02f;
                        const float sv = (va + (vb - va) * t) + (vc - (va + (vb - va) * t)) * 0.02f;
                        const float lx = static_cast<float>(st.world_pos[k][0] - obj.position[0]);
                        const float ly = -static_cast<float>(st.world_pos[k][1] - obj.position[1]);
                        const float lz = static_cast<float>(st.world_pos[k][2] - obj.position[2]);
                        const uint16_t vi_out = static_cast<uint16_t>(impl_->static_vert_count);
                        impl_->static_vbo[impl_->static_vert_count++] = PicaStaticVert{
                            lx, ly, lz, pack_uv_s16(su), pack_uv_s16(1.0f - sv), 255, 255, 255, 255,
                        };
                        impl_->static_ibo[impl_->static_index_count++] = vi_out;
                    }
                    if (!out_slices.empty() && out_slices.back().page_id == pid) {
                        out_slices.back().count += 3u;
                    } else {
                        out_slices.push_back(BakedSlice{first, 3u, DrawState::tex_opaque, pid, 4u});
                    }
                }
            }
        }
    }
    const std::size_t inst_verts = impl_->static_vert_count - world_verts;

    if (impl_->static_vbo && impl_->static_vert_count > 0) {
        const std::size_t raw_v_bytes = impl_->static_vert_count * sizeof(PicaStaticVert);
        const std::size_t flush_v_bytes =
            std::min<std::size_t>((raw_v_bytes + 31u) & ~std::size_t{31u},
                                  kMaxStaticVerts * sizeof(PicaStaticVert));
        GSPGPU_FlushDataCache(impl_->static_vbo, static_cast<::u32>(flush_v_bytes));
    }
    if (impl_->static_ibo && impl_->static_index_count > 0) {
        const std::size_t raw_i_bytes = impl_->static_index_count * sizeof(uint16_t);
        const std::size_t flush_i_bytes =
            std::min<std::size_t>((raw_i_bytes + 31u) & ~std::size_t{31u},
                                  kMaxStaticIndices * sizeof(uint16_t));
        GSPGPU_FlushDataCache(impl_->static_ibo, static_cast<::u32>(flush_i_bytes));
    }

    // Free temporary bake dedup buffers so they consume zero RAM during the race.
    impl_->bake_dedup.release();
    impl_->bake_local_verts.clear();
    impl_->bake_local_verts.shrink_to_fit();
    impl_->bake_local_indices.clear();
    impl_->bake_local_indices.shrink_to_fit();

    // Pre-upload particle/effect (.SHD sheets 2..7: DIVSPR, LIGHT, SMOKE, DARKSMOK, BOOM, EXSMOKE)
    // into VRAM while outside C3D_FrameBegin so explosions/smoke/snow never stall mid-race.
    if (staging) {
        auto preupload_sheet_shd = [&](rd::u16 sidx) {
            if (sidx >= lisa.textures.sheets.size()) return;
            const auto mip0 = lisa.textures.sheets[sidx].mip_level(0);
            for (rd::u32 off = 0; std::size_t(off) + 65536u <= mip0.size(); off += 65536u) {
                const rd::i32 pid = impl_->get_or_upload_page(lisa.textures, sidx, off, 1u, staging, true);
                if (off == 0u && sidx < impl_->particle_shd_pid.size()) {
                    impl_->particle_shd_pid[sidx] = pid;
                }
            }
        };
        for (rd::u16 sidx : {rd::u16{2}, rd::u16{3}, rd::u16{4}, rd::u16{5}, rd::u16{6}, rd::u16{7}}) {
            preupload_sheet_shd(sidx);
        }
    }

    // Pre-upload native HUD textures into VRAM (with FCRAM fallback) while outside C3D_FrameBegin.
    if (staging) {
        const bool use_tier1 = (w.raster.normal_panel.size() >= 227u * 256u) &&
                               (w.raster.signs[1].size() >= 112u * 112u) &&
                               (w.instruments[1][0] >= 0 && w.instruments[1][1] >= 0 && w.instruments[1][2] >= 0);
        impl_->hud_tier = use_tier1 ? 1 : 0;
        if (use_tier1) {
            // Rows 0..255 cover all non-start-light rects (0..32) of normal_panel in one 256x256 RGBA8 texture;
            // start lights (rect 33) are uploaded separately into hud_start_tex below.
            impl_->upload_hud_sheet(impl_->hud_panel_tex, w.raster.normal_panel.data(),
                                    227u, 256u, 227u, staging);
            impl_->upload_hud_sheet(impl_->hud_signs_tex, w.raster.signs[1].data(),
                                    112u, 112u, 112u, staging);
        } else {
            if (w.raster.small_panel.size() >= 123u * 139u) {
                impl_->upload_hud_sheet(impl_->hud_panel_tex, w.raster.small_panel.data(),
                                        123u, 139u, 123u, staging);
            }
            if (w.raster.signs[0].size() >= 56u * 56u) {
                impl_->upload_hud_sheet(impl_->hud_signs_tex, w.raster.signs[0].data(),
                                        56u, 56u, 56u, staging);
            }
        }
        if (!w.raster.normal_panel.empty()) {
            const auto& h0 = rd_hud_layouts[0];
            const rd::i32* srect = h0.rectangles + 132;
            const rd::i32 npitch = rd_hud_layouts[1].pitch;
            const rd::i32 sw = srect[2];
            const rd::i32 sh_all = srect[3] * 4;
            if (sw > 0 && sh_all > 0 && srect[0] >= 0 && srect[1] >= 0 &&
                srect[0] + sw <= npitch &&
                std::size_t(srect[1] + sh_all) * npitch <= w.raster.normal_panel.size()) {
                impl_->upload_hud_sheet(impl_->hud_start_tex,
                                        w.raster.normal_panel.data() + std::size_t(srect[1]) * npitch + srect[0],
                                        static_cast<rd::u32>(sw), static_cast<rd::u32>(sh_all),
                                        static_cast<rd::u32>(npitch), staging);
            }
        }
        // Pre-upload atlas pages for HUD fonts (matching prepare_frame's hud_fonts) and screen corners.
        const int t = impl_->hud_tier;
        const std::array<rd::i32, 4> preload_fonts = {
            w.instruments[t][0], w.instruments[t][1], w.instruments[t][2],
            ctx.fonts.system_fonts[t > 0 ? 7 : 6],
        };
        for (rd::i32 fid : preload_fonts) {
            if (fid < 0 || static_cast<std::size_t>(fid) >= ctx.fonts.fonts.size()) continue;
            const auto& fslot = ctx.fonts.fonts[static_cast<std::size_t>(fid)];
            for (int g = 0; g < 224; ++g) {
                if (!fslot.glyph_present[g]) continue;
                const auto* rec = ctx.sprites.get_handle(fslot.glyph_handles[g]);
                if (!rec || rec->image_id == 0) continue;
                const auto img = ctx.sprites.get_image(rec->image_id);
                if (img.atlas_page) {
                    impl_->get_or_upload_hud_sprite_tex(img, staging, true);
                }
            }
        }
        for (int ci = 0; ci < 4; ++ci) {
            const auto* rec = ctx.sprites.get_handle(ctx.menu_graphics.corners[ci]);
            if (!rec || rec->image_id == 0) continue;
            const auto img = ctx.sprites.get_image(rec->image_id);
            if (img.atlas_page) {
                impl_->get_or_upload_hud_sprite_tex(img, staging, true);
            }
        }
        impl_->hud_tex_ready = true;
        linearFree(staging);
    }

    const double bake_ms =
        static_cast<double>(svcGetSystemTick() - t0) * 1000.0 / static_cast<double>(SYSCLOCK_ARM11);
    const auto m = query_mem_stats();
    log_printf("PICA",
               "track %ld baked in %.1fms (pal=%s, cells=%lu, w_verts=%lu, i_verts=%lu, idx=%lu(w=%lu), "
               "stitch=%lu, active=%lu/%lu, pages=%lu/%lu vram, hud_tex=%lu, lin_free=%lu KiB, vram_free=%lu KiB)",
               static_cast<long>(track_idx), bake_ms, clear_nonzero ? "clear" : "surface",
               static_cast<unsigned long>(impl_->world_cells.size()),
               static_cast<unsigned long>(world_verts),
               static_cast<unsigned long>(inst_verts),
               static_cast<unsigned long>(impl_->static_index_count),
               static_cast<unsigned long>(world_indices),
               static_cast<unsigned long>(impl_->seam_stitcher.triangles().size()),
               static_cast<unsigned long>(impl_->active_obj_indices.size()),
               static_cast<unsigned long>(objs.size()),
               static_cast<unsigned long>(impl_->vram_page_count),
               static_cast<unsigned long>(impl_->pages.size()),
               static_cast<unsigned long>(impl_->hud_sprite_tex.size()),
               static_cast<unsigned long>(m.linear_free_kib),
               static_cast<unsigned long>(m.vram_free_kib));
    return true;
}

bool CtrRaceRendererPica::prepare_frame(const rd::EngineContext& ctx, bool wide_aspect,
                                        bool linear_filter,
                                        const rd::enhanced::InterpolationState* interp,
                                        double alpha, bool draw_hud, bool stereo_active,
                                        bool hud_on_bottom) {
    if (!impl_->initialized) return false;
    impl_->dyn_batches.clear();
    impl_->hud_batches.clear();
    impl_->bottom_hud_batches.clear();
    impl_->static_draws_opaque.clear();
    impl_->static_draws_cutout.clear();
    impl_->static_draws_blend.clear();
    impl_->frame_mvps.clear();
    impl_->passes.clear();
    impl_->pending_skids.clear();
    impl_->has_hud_pass = false;
    impl_->has_bottom_hud_pass = false;
    impl_->prepared_vbo_idx = impl_->vbo_idx;

    const auto& w = ctx.world;
    const auto& lisa = ctx.lisa;
    if (w.racers.empty() || w.cameras.empty() || lisa.textures.sheets.empty() ||
        !impl_->blends_valid) {
        return false;
    }

    const ::u64 t0 = svcGetSystemTick();

    const rd::i32 track_idx = std::clamp<rd::i32>(w.track.index, 0, 6);
    (void)linear_filter; // Applied in commit_gpu_uploads() once PICA200 is idle.
    impl_->update_fade(ctx.primary_surface.palette);

    const bool split = w.settings.game_splitscreen && !w.timing.merged_view && w.cameras.size() >= 2;
    const int canvas_x = wide_aspect ? 0 : 40;
    const int canvas_w = wide_aspect ? 400 : 320;
    constexpr int kCanvasH = 240;

    struct ViewRect {
        int lx, ly, lw, lh;
    };
    std::array<ViewRect, 2> view_rects{};
    int view_count = 1;
    if (split) {
        view_count = 2;
        const int half_w = canvas_w / 2;
        view_rects[0] = {canvas_x + half_w, 0, canvas_w - half_w, kCanvasH};
        view_rects[1] = {canvas_x, 0, half_w, kCanvasH};
    } else {
        view_rects[0] = {canvas_x, 0, canvas_w, kCanvasH};
    }

    const double scale_y = static_cast<double>(kCanvasH) * (550.0 / 600.0);
    const double scale_x = scale_y;
    constexpr double kDepthBias = 10.0;
    const auto ref_proj = rd_race_projection(800, 600);
    const double proj_norm_w =
        (w.scene.projection.width > 0)
            ? (static_cast<double>(ref_proj.width) / w.scene.projection.width) * (scale_x / 550.0)
            : (scale_x / 550.0);
    const double proj_norm_h =
        (w.scene.projection.height > 0)
            ? (static_cast<double>(ref_proj.height) / w.scene.projection.height) * (scale_y / 550.0)
            : (scale_y / 550.0);

    PicaDynVert* vbo_dst = impl_->dyn_vbo[impl_->vbo_idx];
    std::size_t vert_count = 0;
    rd::u32 static_tri_count = 0;
    rd::u32 frame_op_mask = 0;
    rd::u32 frame_clipped_tris = 0;
    rd::u32 frame_candidates = 0;
    rd::u32 frame_dyn_blend_tris = 0;
    rd::u32 frame_line_blend_tris = 0;
    const float f_proj_norm_w = static_cast<float>(proj_norm_w);
    const float f_proj_norm_h = static_cast<float>(proj_norm_h);
    const float f_scale_y = static_cast<float>(scale_y);

    const bool use_interp = (interp != nullptr) && interp->ready();
    const bool adaptive_batches = lisa.textures.adaptive_batches();
    const auto& objs = lisa.spatial_objects;
    const auto& pal = impl_->base_palette;

    // Stage newly emitted skid marks for GPU-idle commit in commit_gpu_uploads()
    // so prepare_frame() never mutates static_vbo while PICA200 reads it.
    if (impl_->skid_ring_cap > 0 && !w.scene.skids.empty() && impl_->static_vbo) {
        const std::size_t cap = impl_->skid_ring_cap;
        const std::size_t cur = w.scene.skid_cursor % cap;
        while (impl_->last_skid_cursor != cur) {
            const std::size_t slot = impl_->last_skid_cursor;
            const rd::u32 oi = w.scene.skids[slot].object.value;
            if (oi < objs.size()) {
                Impl::PendingSkidPatch patch{};
                patch.slot = slot;
                impl_->bake_skid_verts(objs[oi], patch.verts.data());
                impl_->pending_skids.push_back(patch);
            }
            impl_->last_skid_cursor = (slot + 1) % cap;
            impl_->skid_active_count = std::min<rd::u32>(impl_->skid_active_count + 1u, impl_->skid_ring_cap);
        }
    }

    for (int vi_idx = 0; vi_idx < view_count; ++vi_idx) {
        const auto& vr = view_rects[static_cast<std::size_t>(vi_idx)];
        const float vp_w = static_cast<float>(vr.lw);
        const float vp_h = static_cast<float>(vr.lh);

        ViewportPass pass{};
        pass.px = static_cast<::u32>(240 - (vr.ly + vr.lh));
        pass.py = static_cast<::u32>(400 - (vr.lx + vr.lw));
        pass.pw = static_cast<::u32>(vr.lh);
        pass.ph = static_cast<::u32>(vr.lw);
        pass.scissor = (vr.lw < 400 || vr.lh < 240);

        rd::gfx::LisaCamera cam = lisa.camera;
        if (use_interp) {
            cam = interp->interpolated_camera(static_cast<std::size_t>(vi_idx), alpha);
        } else {
            w.set_race_view(cam, static_cast<std::size_t>(vi_idx));
        }

        const auto basis = build_camera_basis(cam, vr.lw, vr.lh, scale_x, scale_y, kDepthBias);
        const ProjParams pp{
            static_cast<float>(2.0 * basis.scale_x / basis.vp_w),
            static_cast<float>(-2.0 * basis.scale_y / basis.vp_h),
            static_cast<float>((kLisaFarW + kLisaNearW) / (kLisaFarW - kLisaNearW)),
            static_cast<float>((-2.0 * kLisaFarW * kLisaNearW) / (kLisaFarW - kLisaNearW)),
            vp_w * 0.5f,
            vp_h * 0.5f,
            static_cast<float>(basis.scale_x),
            static_cast<float>(basis.scale_y),
            1.0f / vp_w,
            1.0f / vp_h,
            basis.mirrored,
        };

        // Dynamic sky/ground background quads (Early-Z rejected after opaque draws).
        pass.dyn_sky_begin = static_cast<rd::u32>(impl_->dyn_batches.size());
        {
            const auto bg = w.orbit_view
                                ? pal[kTrackBg[static_cast<std::size_t>(track_idx)]]
                                : kTrackGroundBg[static_cast<std::size_t>(track_idx)];
            constexpr float kSkyFarZ = -0.00005f;
            const PicaDynVert q0 = make_screen_vert_notex(pp, 0.0f, 0.0f, kSkyFarZ, bg.r, bg.g, bg.b, 255);
            const PicaDynVert q1 = make_screen_vert_notex(pp, vp_w, 0.0f, kSkyFarZ, bg.r, bg.g, bg.b, 255);
            const PicaDynVert q2 = make_screen_vert_notex(pp, vp_w, vp_h, kSkyFarZ, bg.r, bg.g, bg.b, 255);
            const PicaDynVert q3 = make_screen_vert_notex(pp, 0.0f, vp_h, kSkyFarZ, bg.r, bg.g, bg.b, 255);
            impl_->emit_dyn_tri(vbo_dst, vert_count, DrawState::sky_solid, -1, q0, q1, q2);
            impl_->emit_dyn_tri(vbo_dst, vert_count, DrawState::sky_solid, -1, q0, q2, q3);
        }
        if (track_idx == 2) {
            const float band_h = static_cast<float>(std::lround(vp_h * 25.0f / 200.0f));
            const auto sky = pal[114];
            constexpr float kSkyFarZ = -0.00005f;
            const PicaDynVert q0 = make_screen_vert_notex(pp, 0.0f, 0.0f, kSkyFarZ, sky.r, sky.g, sky.b, 255);
            const PicaDynVert q1 = make_screen_vert_notex(pp, vp_w, 0.0f, kSkyFarZ, sky.r, sky.g, sky.b, 255);
            const PicaDynVert q2 = make_screen_vert_notex(pp, vp_w, band_h, kSkyFarZ, sky.r, sky.g, sky.b, 255);
            const PicaDynVert q3 = make_screen_vert_notex(pp, 0.0f, band_h, kSkyFarZ, sky.r, sky.g, sky.b, 255);
            impl_->emit_dyn_tri(vbo_dst, vert_count, DrawState::sky_solid, -1, q0, q1, q2);
            impl_->emit_dyn_tri(vbo_dst, vert_count, DrawState::sky_solid, -1, q0, q2, q3);
        }
        pass.dyn_sky_end = static_cast<rd::u32>(impl_->dyn_batches.size());

        const std::size_t leader_idx =
            (static_cast<std::size_t>(w.results.leader) < w.cameras.size())
                ? static_cast<std::size_t>(w.results.leader)
                : 0u;
        const rd::i16 vis_region =
            (vi_idx != 0)
                ? static_cast<rd::i16>(w.cameras[static_cast<std::size_t>(vi_idx)].region)
                : (w.timing.finish < 120.0 ? static_cast<rd::i16>(w.cameras[leader_idx].region)
                                           : rd::i16{0});

        const float f_cam_x = static_cast<float>(basis.cam_pos[0]);
        const float f_cam_y = static_cast<float>(basis.cam_pos[1]);
        const float f_cam_z = static_cast<float>(basis.cam_pos[2]);
        const float f_half_tan_x = static_cast<float>(basis.half_tan_x) * (stereo_active ? 1.08f : 1.0f);
        const float f_half_tan_y = static_cast<float>(basis.half_tan_y);
        const float f_hypot_x = static_cast<float>(basis.hypot_x);
        const float f_hypot_y = static_cast<float>(basis.hypot_y);
        const float f_depth_bias = static_cast<float>(basis.depth_bias);
        const float f_min_depth = static_cast<float>(basis.min_depth);
        const float f_near_w = static_cast<float>(kLisaNearW);
        const float f_max_dist = static_cast<float>(kMaxViewDist);
        const auto& vm = basis.view_mat;
        const float vm_f[9] = {
            static_cast<float>(vm[0]), static_cast<float>(vm[1]), static_cast<float>(vm[2]),
            static_cast<float>(vm[3]), static_cast<float>(vm[4]), static_cast<float>(vm[5]),
            static_cast<float>(vm[6]), static_cast<float>(vm[7]), static_cast<float>(vm[8]),
        };
        const float vm_neg_y[9] = {
            vm_f[0], -vm_f[1], vm_f[2],
            vm_f[3], -vm_f[4], vm_f[5],
            vm_f[6], -vm_f[7], vm_f[8],
        };
        const float vm0 = vm_f[0], vm1 = vm_f[1], vm2 = vm_f[2];
        const float vm3 = vm_f[3], vm4 = vm_f[4], vm5 = vm_f[5];
        const float vm6 = vm_f[6], vm7 = vm_f[7], vm8 = vm_f[8];
        const float extra_pad = (use_interp ? 384.0f : 256.0f) + (stereo_active ? 128.0f : 0.0f);

        if (vi_idx == 0) {
            const auto& r0 = w.racers[leader_idx < w.racers.size() ? leader_idx : 0u];
            const double fx = r0.pos_x - basis.cam_pos[0];
            const double fy = -r0.pos_y - basis.cam_pos[1];
            const double fz = r0.pos_z - basis.cam_pos[2];
            const float focus_zc = static_cast<float>(vm[6] * fx + vm[7] * fy + vm[8] * fz);
            impl_->stereo_focus_w = std::clamp(f_depth_bias + focus_zc, 800.0f, 3200.0f);
        }

        auto sort_key = [](const StaticDrawCmd& c) noexcept -> uint64_t {
            return (static_cast<uint64_t>(c.state) << 40) |
                   (static_cast<uint64_t>(static_cast<uint32_t>(c.page_id + 1)) << 24) |
                   (static_cast<uint64_t>(c.zb_bucket) << 16) |
                   static_cast<uint64_t>(c.mvp_idx);
        };
        auto sort_static = [&](std::vector<StaticDrawCmd>& list, rd::u32 begin, rd::u32 end) {
            std::sort(list.begin() + begin, list.begin() + end,
                      [&](const StaticDrawCmd& a, const StaticDrawCmd& b) {
                          return sort_key(a) < sort_key(b);
                      });
        };

        pass.static_opaque_begin = static_cast<rd::u32>(impl_->static_draws_opaque.size());
        pass.static_cutout_begin = static_cast<rd::u32>(impl_->static_draws_cutout.size());
        pass.static_blend_begin = static_cast<rd::u32>(impl_->static_draws_blend.size());

        // Single shared MVP for all coalesced static track WorldCells in this viewport.
        if (!impl_->world_cells.empty()) {
            const rd::u16 world_mvp_idx = static_cast<rd::u16>(impl_->frame_mvps.size());
            const double wrx = static_cast<double>(impl_->world_origin[0]) - basis.cam_pos[0];
            const double wry = static_cast<double>(impl_->world_origin[1]) - basis.cam_pos[1];
            const double wrz = static_cast<double>(impl_->world_origin[2]) - basis.cam_pos[2];
            const float wbx = static_cast<float>(vm[0] * wrx + vm[1] * wry + vm[2] * wrz);
            const float wby = static_cast<float>(vm[3] * wrx + vm[4] * wry + vm[5] * wrz);
            const float wbz = static_cast<float>(vm[6] * wrx + vm[7] * wry + vm[8] * wrz);
            impl_->frame_mvps.push_back(build_object_mvp(pp, vm_f, wbx, wby, wbz, f_depth_bias));

            const float abs_vm6 = std::abs(vm6), abs_vm7 = std::abs(vm7), abs_vm8 = std::abs(vm8);
            const float abs_r0 = std::abs(vm0 - f_half_tan_x * vm6);
            const float abs_r1 = std::abs(vm1 - f_half_tan_x * vm7);
            const float abs_r2 = std::abs(vm2 - f_half_tan_x * vm8);
            const float abs_l0 = std::abs(vm0 + f_half_tan_x * vm6);
            const float abs_l1 = std::abs(vm1 + f_half_tan_x * vm7);
            const float abs_l2 = std::abs(vm2 + f_half_tan_x * vm8);
            const float abs_t0 = std::abs(vm3 - f_half_tan_y * vm6);
            const float abs_t1 = std::abs(vm4 - f_half_tan_y * vm7);
            const float abs_t2 = std::abs(vm5 - f_half_tan_y * vm8);
            const float abs_b0 = std::abs(vm3 + f_half_tan_y * vm6);
            const float abs_b1 = std::abs(vm4 + f_half_tan_y * vm7);
            const float abs_b2 = std::abs(vm5 + f_half_tan_y * vm8);

            const bool can_cache_world = (!split && impl_->world_cells.size() <= 64u);
            uint64_t vis_mask = 0;

            for (std::size_t ci = 0; ci < impl_->world_cells.size(); ++ci) {
                const auto& cell = impl_->world_cells[ci];
                if (vis_region && cell.vis_region && cell.vis_region != vis_region) continue;
                const float crx = cell.center_x - f_cam_x;
                const float crz = cell.center_z - f_cam_z;
                if (std::abs(crx) > f_max_dist + cell.half_x ||
                    std::abs(crz) > f_max_dist + cell.half_z) {
                    continue;
                }
                const float cry = cell.center_y - f_cam_y;
                const float zc = vm6 * crx + vm7 * cry + vm8 * crz;
                const float rz_ext = abs_vm6 * cell.half_x + abs_vm7 * cell.half_y + abs_vm8 * cell.half_z;
                const float w_c = f_depth_bias + zc;
                if (w_c + rz_ext <= 1.0f || zc - rz_ext > 12000.0f) continue;

                const float xc = vm0 * crx + vm1 * cry + vm2 * crz;
                const float hx_w = f_half_tan_x * w_c;
                if (xc - hx_w > abs_r0 * cell.half_x + abs_r1 * cell.half_y + abs_r2 * cell.half_z) continue;
                if (xc + hx_w < -(abs_l0 * cell.half_x + abs_l1 * cell.half_y + abs_l2 * cell.half_z)) continue;

                const float yc = vm3 * crx + vm4 * cry + vm5 * crz;
                const float hy_w = f_half_tan_y * w_c;
                if (yc - hy_w > abs_t0 * cell.half_x + abs_t1 * cell.half_y + abs_t2 * cell.half_z) continue;
                if (yc + hy_w < -(abs_b0 * cell.half_x + abs_b1 * cell.half_y + abs_b2 * cell.half_z)) continue;

                if (can_cache_world) {
                    vis_mask |= (uint64_t{1} << ci);
                } else {
                    for (const auto& sl : cell.opaque_slices) {
                        impl_->static_draws_opaque.push_back(
                            StaticDrawCmd{sl.state, sl.page_id, sl.zb_bucket, basis.mirrored, 0u,
                                          world_mvp_idx, sl.first, sl.count, 0.0f});
                        static_tri_count += sl.count / 3u;
                    }
                    for (const auto& sl : cell.cutout_slices) {
                        impl_->static_draws_cutout.push_back(
                            StaticDrawCmd{sl.state, sl.page_id, sl.zb_bucket, basis.mirrored, 0u,
                                          world_mvp_idx, sl.first, sl.count, 0.0f});
                        static_tri_count += sl.count / 3u;
                    }
                }
                if (!cell.blend_slices.empty()) {
                    for (const auto& sl : cell.blend_slices) {
                        impl_->static_draws_blend.push_back(
                            StaticDrawCmd{sl.state, sl.page_id, sl.zb_bucket, basis.mirrored, 0u,
                                          world_mvp_idx, sl.first, sl.count, zc});
                        static_tri_count += sl.count / 3u;
                    }
                }
            }

            if (can_cache_world) {
                if (!impl_->cached_world_valid || vis_mask != impl_->cached_world_mask ||
                    basis.mirrored != impl_->cached_world_mirrored) {
                    // Rebuild coalesced WorldCell IBO into the idle ping-pong slot (~2-3x/sec).
                    impl_->cached_world_ibo_slot ^= 1;
                    const int slot = impl_->cached_world_ibo_slot;
                    uint16_t* dst_fibo = impl_->frame_world_ibo[slot];
                    const rd::u8 ibo_tag = static_cast<rd::u8>(slot + 1);
                    std::size_t fibo_used = 0;
                    impl_->cached_world_opaque.clear();
                    impl_->cached_world_cutout.clear();
                    rd::u32 tri_sum = 0;

                    for (std::size_t ci = 0; ci < impl_->world_cells.size(); ++ci) {
                        if ((vis_mask & (uint64_t{1} << ci)) == 0u) continue;
                        const auto& cell = impl_->world_cells[ci];
                        for (const auto& sl : cell.opaque_slices) {
                            impl_->cached_world_opaque.push_back(
                                StaticDrawCmd{sl.state, sl.page_id, sl.zb_bucket, basis.mirrored, 0u,
                                              world_mvp_idx, sl.first, sl.count, 0.0f});
                            tri_sum += sl.count / 3u;
                        }
                        for (const auto& sl : cell.cutout_slices) {
                            impl_->cached_world_cutout.push_back(
                                StaticDrawCmd{sl.state, sl.page_id, sl.zb_bucket, basis.mirrored, 0u,
                                              world_mvp_idx, sl.first, sl.count, 0.0f});
                            tri_sum += sl.count / 3u;
                        }
                    }

                    auto coalesce_cached = [&](std::vector<StaticDrawCmd>& list) {
                        if (list.size() < 2u) return;
                        sort_static(list, 0u, static_cast<rd::u32>(list.size()));
                        if (!dst_fibo || !impl_->static_ibo) return;
                        rd::u32 write_pos = 0;
                        rd::u32 i = 0;
                        const rd::u32 n = static_cast<rd::u32>(list.size());
                        while (i < n) {
                            const StaticDrawCmd& first_cmd = list[i];
                            rd::u32 j = i + 1u;
                            rd::u32 total_idx = first_cmd.count;
                            while (j < n &&
                                   list[j].state == first_cmd.state &&
                                   list[j].page_id == first_cmd.page_id &&
                                   list[j].zb_bucket == first_cmd.zb_bucket &&
                                   list[j].mirrored == first_cmd.mirrored &&
                                   list[j].mvp_idx == first_cmd.mvp_idx) {
                                total_idx += list[j].count;
                                ++j;
                            }
                            if (j - i >= 2u && fibo_used + total_idx <= kMaxWorldFrameIndices) {
                                const rd::u32 run_first = static_cast<rd::u32>(fibo_used);
                                uint16_t* out = dst_fibo + fibo_used;
                                for (rd::u32 k = i; k < j; ++k) {
                                    const auto& c = list[k];
                                    std::memcpy(out, impl_->static_ibo + c.first,
                                                static_cast<std::size_t>(c.count) * sizeof(uint16_t));
                                    out += c.count;
                                }
                                fibo_used += total_idx;
                                StaticDrawCmd merged = first_cmd;
                                merged.ibo_src = ibo_tag;
                                merged.first = run_first;
                                merged.count = total_idx;
                                list[write_pos++] = merged;
                            } else {
                                for (rd::u32 k = i; k < j; ++k) {
                                    list[write_pos++] = list[k];
                                }
                            }
                            i = j;
                        }
                        list.resize(write_pos);
                    };

                    coalesce_cached(impl_->cached_world_opaque);
                    coalesce_cached(impl_->cached_world_cutout);

                    if (fibo_used > 0 && dst_fibo) {
                        const std::size_t raw_bytes = fibo_used * sizeof(uint16_t);
                        const std::size_t flush_bytes =
                            std::min<std::size_t>((raw_bytes + 31u) & ~std::size_t{31u},
                                                  kMaxWorldFrameIndices * sizeof(uint16_t));
                        GSPGPU_FlushDataCache(dst_fibo, static_cast<::u32>(flush_bytes));
                    }

                    impl_->cached_world_tri_count = tri_sum;
                    impl_->cached_world_mask = vis_mask;
                    impl_->cached_world_mirrored = basis.mirrored;
                    impl_->cached_world_valid = true;
                }

                impl_->static_draws_opaque.insert(impl_->static_draws_opaque.end(),
                                                  impl_->cached_world_opaque.begin(),
                                                  impl_->cached_world_opaque.end());
                impl_->static_draws_cutout.insert(impl_->static_draws_cutout.end(),
                                                  impl_->cached_world_cutout.begin(),
                                                  impl_->cached_world_cutout.end());
                static_tri_count += impl_->cached_world_tri_count;
            }
            if (impl_->skid_active_count > 0 && impl_->skid_ring_cap > 0) {
                impl_->static_draws_blend.push_back(
                    StaticDrawCmd{DrawState::solid_blend, -1, 6u, basis.mirrored, 0u,
                                  world_mvp_idx, impl_->skid_ibo_base,
                                  impl_->skid_active_count * 12u, 0.0f});
                static_tri_count += impl_->skid_active_count * 4u;
            }
        }

        impl_->candidates.clear();
        auto consider_obj = [&](rd::u32 i) {
            const auto& obj = objs[i];
            if (!obj.linked || obj.released || obj.binding.mesh.empty()) return;
            const rd::i16 obj_region = static_cast<rd::i16>(obj.binding.option_c);
            if (vis_region && obj_region && obj_region != vis_region) return;
            const float base_rad =
                (obj.binding.radius > 0) ? static_cast<float>(obj.binding.radius) : 500.0f;
            const float pad = (base_rad < 100.0f) ? (use_interp ? 96.0f : 48.0f) : extra_pad;
            const float rad = base_rad + pad;
            const float ox = static_cast<float>(obj.position[0]);
            const float oz = static_cast<float>(obj.position[2]);
            if (std::abs(ox - f_cam_x) > f_max_dist + rad ||
                std::abs(oz - f_cam_z) > f_max_dist + rad) {
                return;
            }
            float cbx = 0.0f, cby = 0.0f, cbz = 0.0f;
            if (!is_object_in_frustum_f32(f_cam_x, f_cam_y, f_cam_z, vm_f, f_depth_bias,
                                          f_half_tan_x, f_half_tan_y, f_hypot_x, f_hypot_y,
                                          ox, static_cast<float>(obj.position[1]), oz, rad,
                                          cbx, cby, cbz)) {
                return;
            }
            impl_->candidates.push_back(Impl::CandidateObj{i, cbx, cby, cbz});
        };
        for (rd::u32 i : impl_->active_obj_indices) {
            if (i < objs.size()) consider_obj(i);
        }
        for (rd::u32 i = static_cast<rd::u32>(impl_->obj_in_world_cell.size()); i < objs.size(); ++i) {
            consider_obj(i);
        }

        if (static_cast<std::size_t>(vi_idx) < w.scene.arrows.size() &&
            w.timing.countdown >= 60.0 && w.timing.countdown < 130.0 &&
            (static_cast<rd::i32>(w.timing.countdown * 0.125) % 2) == 0) {
            const rd::u32 h = w.scene.arrows[static_cast<std::size_t>(vi_idx)].object.value;
            if (h < objs.size() && !objs[h].released && !objs[h].binding.mesh.empty()) {
                const float rad =
                    std::max<float>(objs[h].binding.radius ? static_cast<float>(objs[h].binding.radius) : 500.0f, 500.0f) +
                    256.0f;
                float abx = 0.0f, aby = 0.0f, abz = 0.0f;
                if (is_object_in_frustum_f32(f_cam_x, f_cam_y, f_cam_z, vm_f, f_depth_bias,
                                             f_half_tan_x, f_half_tan_y, f_hypot_x, f_hypot_y,
                                             static_cast<float>(objs[h].position[0]),
                                             static_cast<float>(objs[h].position[1]),
                                             static_cast<float>(objs[h].position[2]),
                                             rad, abx, aby, abz)) {
                    bool exists = false;
                    for (const auto& c : impl_->candidates) {
                        if (c.idx == h) { exists = true; break; }
                    }
                    if (!exists) {
                        impl_->candidates.push_back(Impl::CandidateObj{h, abx, aby, abz});
                    }
                }
            }
        }

        impl_->solid_opaque_tris.clear();
        impl_->line_blend_tris.clear();
        impl_->weather_tex_blend_tris.clear();
        impl_->weather_tex_pid = -1;
        for (auto& bin : impl_->opaque_bins) bin.clear();
        for (auto& bin : impl_->cutout_bins) bin.clear();
        for (auto& bin : impl_->particle_blend_bins) bin.clear();
        impl_->min_blend_b = kNumBlendBuckets;
        impl_->max_blend_b = -1;
        impl_->blend_items.clear();
        frame_candidates += static_cast<rd::u32>(impl_->candidates.size());

        constexpr float kLineHalf = 0.65f;
        const rd::u8* cached_weather_mesh = nullptr;
        rd::u32 cached_weather_vcount = 0;
        bool weather_rain_cached = false;
        bool snow_staged_this_frame = false;
        std::array<float, 3> weather_rain_delta{};
        rd::u8 rain_c0 = 0x77u;
        rd::u8 rain_c1 = 0x7bu;

        for (const auto& cand : impl_->candidates) {
            const rd::u32 obj_idx = cand.idx;
            const auto& obj = objs[obj_idx];
            const rd::u16 sheet_idx = static_cast<rd::u16>(obj.binding.texture_sheet);
            const rd::i16 material = static_cast<rd::i16>(obj.binding.option_a);

            const bool in_world_cell =
                (obj_idx < impl_->obj_in_world_cell.size() && impl_->obj_in_world_cell[obj_idx] != 0);
            const rd::i32 baked_id =
                (!in_world_cell && obj_idx < impl_->obj_baked_mesh.size())
                    ? impl_->obj_baked_mesh[obj_idx]
                    : -1;
            const BakedMesh* baked =
                (baked_id >= 0 && static_cast<std::size_t>(baked_id) < impl_->baked_meshes.size())
                    ? &impl_->baked_meshes[static_cast<std::size_t>(baked_id)]
                    : nullptr;
            const rd::i8 veh_idx =
                (obj_idx < impl_->obj_vehicle_idx.size()) ? impl_->obj_vehicle_idx[obj_idx] : rd::i8{-1};
            const bool car_crushed =
                (veh_idx >= 0 && static_cast<std::size_t>(veh_idx) < w.scene.vehicles.size() &&
                 w.scene.vehicles[static_cast<std::size_t>(veh_idx)].crushed);
            const bool skip_baked_ops =
                (!car_crushed && baked != nullptr && baked->fully_baked &&
                 baked->mesh_ptr == obj.binding.mesh.data() &&
                 baked->mesh_size == obj.binding.mesh.size() &&
                 baked->sheet == sheet_idx);
            const bool has_stitch_slices =
                (!in_world_cell && obj_idx < impl_->obj_stitch_slices.size() &&
                 !impl_->obj_stitch_slices[obj_idx].empty());

            const bool is_particle =
                (obj_idx < impl_->obj_is_particle.size() && impl_->obj_is_particle[obj_idx] != 0);

            float bx, by, bz;
            bool has_rot = false;
            bool om_ready = false;
            std::array<float, 9> om{};
            if (use_interp && !is_particle) {
                const auto pose = interp->interpolated_object(obj_idx, alpha);
                const double rx = pose.position[0] - basis.cam_pos[0];
                const double ry = pose.position[1] - basis.cam_pos[1];
                const double rz = pose.position[2] - basis.cam_pos[2];
                bx = static_cast<float>(vm[0] * rx + vm[1] * ry + vm[2] * rz);
                by = static_cast<float>(vm[3] * rx + vm[4] * ry + vm[5] * rz);
                bz = static_cast<float>(vm[6] * rx + vm[7] * ry + vm[8] * rz);
                has_rot = pose.has_rotation;
                if (has_rot) {
                    const bool exact_static_rot =
                        pose.angles_tenths[0] == static_cast<double>(static_cast<rd::i16>(obj.parameter[0])) &&
                        pose.angles_tenths[1] == static_cast<double>(static_cast<rd::i16>(obj.parameter[1])) &&
                        pose.angles_tenths[2] == static_cast<double>(static_cast<rd::i16>(obj.parameter[2]));
                    om = exact_static_rot
                             ? build_object_matrix_f32(basis, obj.parameter, lisa.sine)
                             : build_object_matrix_interp_f32(basis, pose.angles_tenths, true, lisa.sine);
                    om_ready = true;
                }
            } else {
                bx = cand.bx;
                by = cand.by;
                bz = cand.bz;
                has_rot = (obj.parameter[0] != 0 || obj.parameter[1] != 0 || obj.parameter[2] != 0);
                if (has_rot && !is_particle) {
                    om = build_object_matrix_f32(basis, obj.parameter, lisa.sine);
                    om_ready = true;
                }
            }

            // Queue GPU-transformed static slices for this object (zero CPU vertex work!).
            if (skip_baked_ops && (!baked->slices.empty() || has_stitch_slices)) {
                const rd::u16 mvp_idx = static_cast<rd::u16>(impl_->frame_mvps.size());
                const float* m_ptr = has_rot ? om.data() : vm_neg_y;
                impl_->frame_mvps.push_back(build_object_mvp(pp, m_ptr, bx, by, bz, f_depth_bias));
                for (const auto& sl : baked->slices) {
                    const float zc = (sl.state == DrawState::solid_blend || sl.state == DrawState::tex_blend) ? bz : 0.0f;
                    StaticDrawCmd cmd{sl.state, sl.page_id, sl.zb_bucket, basis.mirrored, 0u,
                                      mvp_idx, sl.first, sl.count, zc};
                    if (sl.state == DrawState::tex_cutout) {
                        impl_->static_draws_cutout.push_back(cmd);
                    } else if (sl.state == DrawState::solid_blend || sl.state == DrawState::tex_blend) {
                        impl_->static_draws_blend.push_back(cmd);
                    } else {
                        impl_->static_draws_opaque.push_back(cmd);
                    }
                    static_tri_count += sl.count / 3u;
                }
                if (has_stitch_slices) {
                    for (const auto& sl : impl_->obj_stitch_slices[obj_idx]) {
                        impl_->static_draws_opaque.push_back(
                            StaticDrawCmd{sl.state, sl.page_id, sl.zb_bucket, basis.mirrored, 0u,
                                          mvp_idx, sl.first, sl.count, 0.0f});
                        static_tri_count += sl.count / 3u;
                    }
                }
                if (!baked->has_dynamic_ops) {
                    continue; // Pure static/rigid mesh: skip CPU mesh parse completely!
                }
            }

            const rd::u8* cur = obj.binding.mesh.data();
            const rd::u8* end = cur + obj.binding.mesh.size();
            rd::u32 vcount = 0, pcount = 0;
            if (!read_u32_ptr(cur, end, vcount) || !read_u32_ptr(cur, end, pcount) ||
                vcount > static_cast<rd::u32>(end - cur) / 12u) {
                continue;
            }

            // Fast path for 1-vertex, 1-primitive scenery particles (including rotated turbo flames/bursts):
            // skips double 3x3 matrix build, proj_verts resize, and generic 1024-bucket blend sort.
            if (is_particle && vcount == 1u && pcount == 1u &&
                static_cast<std::size_t>(end - cur) >= 24u) {
                rd::u32 hdr = 0;
                std::memcpy(&hdr, cur + 12, 4);
                const rd::u8 op0 = static_cast<rd::u8>(hdr);
                if (op0 == 1u || op0 == 2u) {
                    rd::i32 vx = 0, vy = 0, vz = 0;
                    rd::u32 vidx = 0, color = 0;
                    std::memcpy(&vx, cur, 4);
                    std::memcpy(&vy, cur + 4, 4);
                    std::memcpy(&vz, cur + 8, 4);
                    std::memcpy(&vidx, cur + 16, 4);
                    std::memcpy(&color, cur + 20, 4);
                    if (vidx == 0u) {
                        frame_op_mask |= (1u << op0);
                        float xc = bx, yc = by, zc = bz;
                        if ((vx | vy | vz) != 0) {
                            float fx, fy, fz;
                            if (has_rot) {
                                rotate_local_point_f32(obj.parameter, lisa.sine,
                                                       static_cast<float>(vx), static_cast<float>(vy),
                                                       static_cast<float>(vz), fx, fy, fz);
                            } else {
                                fx = static_cast<float>(vx);
                                fy = -static_cast<float>(vy);
                                fz = static_cast<float>(vz);
                            }
                            xc += vm0 * fx + vm1 * fy + vm2 * fz;
                            yc += vm3 * fx + vm4 * fy + vm5 * fz;
                            zc += vm6 * fx + vm7 * fy + vm8 * fz;
                        }
                        const float wv = f_depth_bias + zc;
                        const float dl = std::max(f_min_depth, f_min_depth + 4.0f * zc);
                        if (dl > 200.0f && wv > f_near_w) {
                            const float inv_w = 1.0f / wv;
                            const float sx = pp.half_vp_w + pp.scale_x * xc * inv_w;
                            const float sy = pp.half_vp_h + pp.scale_y * yc * inv_w;
                            if (sx >= 0.5f && sx <= vp_w - 0.5f && sy >= 0.5f && sy <= vp_h - 0.5f) {
                                const float pz = pica_z_from_inv_w(pp, inv_w, 0.0003f);
                                const float dx_w = pp.inv_vp_w * wv;
                                const float dy_w = pp.inv_vp_h * wv;
                                const float gx_c = -(sx * pp.inv_vp_w * 2.0f - 1.0f) * wv;
                                const float gy_c = (1.0f - sy * pp.inv_vp_h * 2.0f) * wv;
                                const float pzw = pz * wv;
                                const float gx0 = gx_c + 1.25f * dx_w;
                                const float gx1 = gx_c - 1.25f * dx_w;
                                const float gy_top = gy_c + 1.1f * dy_w;
                                const float gy_bot = gy_c - 1.7f * dy_w;
                                const rd::u8 cidx = static_cast<rd::u8>(color & 255u);
                                if (op0 == 1u) {
                                    const auto c = pal[cidx];
                                    impl_->solid_opaque_tris.push_back({
                                        PicaDynVert{gy_top, gx0, pzw, wv, 0, 1024, c.r, c.g, c.b, 255},
                                        PicaDynVert{gy_top, gx1, pzw, wv, 0, 1024, c.r, c.g, c.b, 255},
                                        PicaDynVert{gy_bot, gx_c, pzw, wv, 0, 1024, c.r, c.g, c.b, 255}});
                                } else {
                                    const auto& e = impl_->shd_blend_u8[cidx];
                                    impl_->line_blend_tris.push_back({
                                        PicaDynVert{gy_top, gx0, pzw, wv, 0, 1024, e[0], e[1], e[2], e[3]},
                                        PicaDynVert{gy_top, gx1, pzw, wv, 0, 1024, e[0], e[1], e[2], e[3]},
                                        PicaDynVert{gy_bot, gx_c, pzw, wv, 0, 1024, e[0], e[1], e[2], e[3]}});
                                }
                            }
                        }
                        continue;
                    }
                } else if (op0 == 7u && static_cast<std::size_t>(end - cur) >= 48u) {
                    rd::i32 vx = 0, vy = 0, vz = 0;
                    rd::u32 vidx = 0;
                    rd::u32 pl[7]{};
                    std::memcpy(&vx, cur, 4);
                    std::memcpy(&vy, cur + 4, 4);
                    std::memcpy(&vz, cur + 8, 4);
                    std::memcpy(&vidx, cur + 16, 4);
                    std::memcpy(pl, cur + 20, 28);
                    if (vidx == 0u) {
                        frame_op_mask |= (1u << 7);
                        float xc = bx, yc = by, zc = bz;
                        if ((vx | vy | vz) != 0) {
                            float fx, fy, fz;
                            if (has_rot) {
                                rotate_local_point_f32(obj.parameter, lisa.sine,
                                                       static_cast<float>(vx), static_cast<float>(vy),
                                                       static_cast<float>(vz), fx, fy, fz);
                            } else {
                                fx = static_cast<float>(vx);
                                fy = -static_cast<float>(vy);
                                fz = static_cast<float>(vz);
                            }
                            xc += vm0 * fx + vm1 * fy + vm2 * fz;
                            yc += vm3 * fx + vm4 * fy + vm5 * fz;
                            zc += vm6 * fx + vm7 * fy + vm8 * fz;
                        }
                        const float wv = f_depth_bias + zc;
                        const float dl = std::max(f_min_depth, f_min_depth + 4.0f * zc);
                        if (dl > 200.0f && wv > f_near_w) {
                            constexpr float kInv256 = 1.0f / 256.0f;
                            constexpr float kInv65536 = 1.0f / 65536.0f;
                            const float u0 = static_cast<float>(static_cast<rd::i32>(pl[0])) * kInv256;
                            const float v0 = static_cast<float>(static_cast<rd::i32>(pl[1])) * kInv256;
                            const float u1 = static_cast<float>(static_cast<rd::i32>(pl[2])) * kInv256;
                            const float v1 = static_cast<float>(static_cast<rd::i32>(pl[3])) * kInv256;
                            const float factor = 4.0f / dl;
                            const float half_w = std::abs((u1 - u0) * (factor * (static_cast<float>(static_cast<rd::i32>(pl[5])) * f_proj_norm_w) * kInv65536)) * 0.5f;
                            const float half_h = std::abs((v1 - v0) * (factor * (static_cast<float>(static_cast<rd::i32>(pl[6])) * f_proj_norm_h) * kInv65536)) * 0.5f;
                            if (half_w >= 0.1f && half_h >= 0.1f) {
                                const float inv_w = 1.0f / wv;
                                const float sx = pp.half_vp_w + pp.scale_x * xc * inv_w;
                                const float sy = pp.half_vp_h + pp.scale_y * yc * inv_w;
                                const float raw_x0 = sx - half_w;
                                const float raw_x1 = sx + half_w;
                                const float raw_y0 = sy - half_h;
                                const float raw_y1 = sy + half_h;
                                if (raw_x1 >= 0.0f && raw_x0 <= vp_w && raw_y1 >= 0.0f && raw_y0 <= vp_h) {
                                    float x0, x1, y0, y1, tu0, tu1, tv0, tv1;
                                    bool emit = true;
                                    bool clipped_uv = false;
                                    if (raw_x0 >= 0.0f && raw_x1 <= vp_w && raw_y0 >= 0.0f && raw_y1 <= vp_h) {
                                        x0 = raw_x0; x1 = raw_x1; y0 = raw_y0; y1 = raw_y1;
                                        tu0 = u0; tu1 = u1; tv0 = v0; tv1 = v1;
                                    } else {
                                        clipped_uv = true;
                                        x0 = std::clamp(raw_x0, 0.0f, vp_w);
                                        x1 = std::clamp(raw_x1, 0.0f, vp_w);
                                        y0 = std::clamp(raw_y0, 0.0f, vp_h);
                                        y1 = std::clamp(raw_y1, 0.0f, vp_h);
                                        if (x1 - x0 < 0.05f || y1 - y0 < 0.05f) {
                                            emit = false;
                                        } else {
                                            const float inv_rw = 1.0f / (raw_x1 - raw_x0);
                                            const float inv_rh = 1.0f / (raw_y1 - raw_y0);
                                            const float du = u1 - u0;
                                            const float dv = v1 - v0;
                                            tu0 = u0 + du * ((x0 - raw_x0) * inv_rw);
                                            tu1 = u0 + du * ((x1 - raw_x0) * inv_rw);
                                            tv0 = v0 + dv * ((y0 - raw_y0) * inv_rh);
                                            tv1 = v0 + dv * ((y1 - raw_y0) * inv_rh);
                                        }
                                    }
                                    if (emit) {
                                        const rd::i32 pid =
                                            (pl[4] == 0u && sheet_idx < impl_->particle_shd_pid.size() &&
                                             impl_->particle_shd_pid[sheet_idx] >= 0)
                                                ? impl_->particle_shd_pid[sheet_idx]
                                                : impl_->get_or_upload_page(lisa.textures, sheet_idx, pl[4], 1u);
                                        if (pid >= 0) {
                                            const float pz = pica_z_from_inv_w(pp, inv_w, 0.00025f);
                                            int16_t su0, su1, sv0, sv1;
                                            if (!clipped_uv) {
                                                su0 = pack_uv_fp16_s16(static_cast<rd::i32>(pl[0]));
                                                su1 = pack_uv_fp16_s16(static_cast<rd::i32>(pl[2]));
                                                sv0 = pack_uv_fp16_s16(65536 - static_cast<rd::i32>(pl[1]));
                                                sv1 = pack_uv_fp16_s16(65536 - static_cast<rd::i32>(pl[3]));
                                            } else {
                                                su0 = pack_uv_s16(tu0 * (1.0f / 256.0f));
                                                su1 = pack_uv_s16(tu1 * (1.0f / 256.0f));
                                                sv0 = pack_uv_s16(1.0f - tv0 * (1.0f / 256.0f));
                                                sv1 = pack_uv_s16(1.0f - tv1 * (1.0f / 256.0f));
                                            }
                                            const float gx0 = -(x0 * pp.inv_vp_w * 2.0f - 1.0f) * wv;
                                            const float gx1 = -(x1 * pp.inv_vp_w * 2.0f - 1.0f) * wv;
                                            const float gy0 = (1.0f - y0 * pp.inv_vp_h * 2.0f) * wv;
                                            const float gy1 = (1.0f - y1 * pp.inv_vp_h * 2.0f) * wv;
                                            const float pzw = pz * wv;
                                            const PicaDynVert q0{gy0, gx0, pzw, wv, su0, sv0, 255, 255, 255, 255};
                                            const PicaDynVert q1{gy0, gx1, pzw, wv, su1, sv0, 255, 255, 255, 255};
                                            const PicaDynVert q2{gy1, gx1, pzw, wv, su1, sv1, 255, 255, 255, 255};
                                            const PicaDynVert q3{gy1, gx0, pzw, wv, su0, sv1, 255, 255, 255, 255};
                                            impl_->particle_blend_bins[static_cast<std::size_t>(pid)].push_back(
                                                QuadVerts{q0, q1, q2, q3});
                                        }
                                    }
                                }
                            }
                        }
                        continue;
                    }
                }
            } else if (is_particle && vcount == 4u && pcount == 4u &&
                       static_cast<std::size_t>(end - cur) >= 96u) {
                // Fast path for 4-point ground snow/dirt meshes (Race_UpdateMeshParticleType8):
                // skips proj_verts resize and generic polygon loop while reusing one 3x3 matrix.
                rd::u32 ops[4]{}, vidxs[4]{}, colors[4]{};
                bool all_points = true;
                for (int f = 0; f < 4; ++f) {
                    const rd::u8* fp = cur + 48 + f * 12;
                    rd::u32 hdr = 0;
                    std::memcpy(&hdr, fp, 4);
                    std::memcpy(&vidxs[f], fp + 4, 4);
                    std::memcpy(&colors[f], fp + 8, 4);
                    ops[f] = hdr & 255u;
                    if ((ops[f] != 1u && ops[f] != 2u) || vidxs[f] >= 4u) {
                        all_points = false;
                        break;
                    }
                }
                if (all_points) {
                    float m0, m1, m2, m3, m4, m5, m6, m7, m8;
                    if (has_rot) {
                        if (!om_ready) {
                            om = build_object_matrix_f32(basis, obj.parameter, lisa.sine);
                            om_ready = true;
                        }
                        m0 = om[0]; m1 = om[1]; m2 = om[2];
                        m3 = om[3]; m4 = om[4]; m5 = om[5];
                        m6 = om[6]; m7 = om[7]; m8 = om[8];
                    } else {
                        m0 = vm0; m1 = -vm1; m2 = vm2;
                        m3 = vm3; m4 = -vm4; m5 = vm5;
                        m6 = vm6; m7 = -vm7; m8 = vm8;
                    }
                    rd::i32 lv[4][3]{};
                    for (int vi = 0; vi < 4; ++vi) {
                        const rd::u8* vp = cur + vi * 12;
                        std::memcpy(&lv[vi][0], vp, 4);
                        std::memcpy(&lv[vi][1], vp + 4, 4);
                        std::memcpy(&lv[vi][2], vp + 8, 4);
                    }
                    for (int f = 0; f < 4; ++f) {
                        const rd::u32 op_f = ops[f];
                        frame_op_mask |= (1u << op_f);
                        const rd::i32* v = lv[vidxs[f]];
                        const float fx = static_cast<float>(v[0]);
                        const float fy = static_cast<float>(v[1]);
                        const float fz = static_cast<float>(v[2]);
                        const float xc = bx + m0 * fx + m1 * fy + m2 * fz;
                        const float yc = by + m3 * fx + m4 * fy + m5 * fz;
                        const float zc = bz + m6 * fx + m7 * fy + m8 * fz;
                        const float wv = f_depth_bias + zc;
                        const float dl = std::max(f_min_depth, f_min_depth + 4.0f * zc);
                        if (dl > 200.0f && wv > f_near_w) {
                            const float inv_w = 1.0f / wv;
                            const float sx = pp.half_vp_w + pp.scale_x * xc * inv_w;
                            const float sy = pp.half_vp_h + pp.scale_y * yc * inv_w;
                            if (sx >= 0.5f && sx <= vp_w - 0.5f && sy >= 0.5f && sy <= vp_h - 0.5f) {
                                const float pz = pica_z_from_inv_w(pp, inv_w, 0.0003f);
                                const float dx_w = pp.inv_vp_w * wv;
                                const float dy_w = pp.inv_vp_h * wv;
                                const float gx_c = -(sx * pp.inv_vp_w * 2.0f - 1.0f) * wv;
                                const float gy_c = (1.0f - sy * pp.inv_vp_h * 2.0f) * wv;
                                const float pzw = pz * wv;
                                const float gx0 = gx_c + 1.25f * dx_w;
                                const float gx1 = gx_c - 1.25f * dx_w;
                                const float gy_top = gy_c + 1.1f * dy_w;
                                const float gy_bot = gy_c - 1.7f * dy_w;
                                const rd::u8 cidx = static_cast<rd::u8>(colors[f] & 255u);
                                if (op_f == 1u) {
                                    const auto c = pal[cidx];
                                    impl_->solid_opaque_tris.push_back({
                                        PicaDynVert{gy_top, gx0, pzw, wv, 0, 1024, c.r, c.g, c.b, 255},
                                        PicaDynVert{gy_top, gx1, pzw, wv, 0, 1024, c.r, c.g, c.b, 255},
                                        PicaDynVert{gy_bot, gx_c, pzw, wv, 0, 1024, c.r, c.g, c.b, 255}});
                                } else {
                                    const auto& e = impl_->shd_blend_u8[cidx];
                                    impl_->line_blend_tris.push_back({
                                        PicaDynVert{gy_top, gx0, pzw, wv, 0, 1024, e[0], e[1], e[2], e[3]},
                                        PicaDynVert{gy_top, gx1, pzw, wv, 0, 1024, e[0], e[1], e[2], e[3]},
                                        PicaDynVert{gy_bot, gx_c, pzw, wv, 0, 1024, e[0], e[1], e[2], e[3]}});
                                }
                            }
                        }
                    }
                    continue;
                }
            }

            const bool is_weather =
                (obj_idx < impl_->obj_is_weather.size() && impl_->obj_is_weather[obj_idx] != 0);

            // GPU-baked static rain ribbon path (weather.type == 1):
            // all 9 cells share one static mesh of <= 100 op==13 streaks; align half-width to camera right
            // so streaks stay crisp and thin (~1.15 world units) from every angle, drawing each visible cell
            // as 1 indexed StaticDrawCmd. Splitscreen falls back to the CPU fast path.
            if (!split && is_weather && !has_rot && w.scene.weather.type == 1 && vcount == pcount * 2u &&
                pcount > 0 && pcount <= impl_->rain_cap_streaks && impl_->static_vbo && impl_->static_ibo &&
                static_cast<std::size_t>(end - cur) >= std::size_t(vcount) * 12u + std::size_t(pcount) * 24u) {
                const rd::u8* poly0 = cur + std::size_t(vcount) * 12u;
                rd::u32 hdr0 = 0;
                std::memcpy(&hdr0, poly0, 4);
                if (static_cast<rd::u8>(hdr0) == 13u) {
                    frame_op_mask |= (1u << 13);
                    constexpr float kRainHalfW = 1.15f;
                    const float len0_sq = vm0 * vm0 + vm1 * vm1 + vm2 * vm2;
                    const float inv_len0_sq = (len0_sq > 1e-6f) ? (1.0f / len0_sq) : 1.0f;
                    const float hwx = vm0 * inv_len0_sq * kRainHalfW;
                    const float hwy = vm1 * inv_len0_sq * kRainHalfW;
                    const float hwz = vm2 * inv_len0_sq * kRainHalfW;
                    const bool need_rain_restage =
                        (impl_->rain_staged_type != 1 ||
                         impl_->rain_staged_pcount != pcount ||
                         impl_->rain_staged_mesh != obj.binding.mesh.data() ||
                         std::abs(hwx - impl_->rain_staged_hwx) +
                         std::abs(hwy - impl_->rain_staged_hwy) +
                         std::abs(hwz - impl_->rain_staged_hwz) > 0.08f);
                    if (need_rain_restage) {
                        rd::u32 pl0 = 0, pl1 = 0;
                        std::memcpy(&pl0, poly0 + 12, 4);
                        std::memcpy(&pl1, poly0 + 16, 4);
                        const auto& e0 = impl_->shd_blend_u8[(pl0 >> 8) & 255u];
                        const auto& e1 = impl_->shd_blend_u8[(pl1 >> 8) & 255u];
                        impl_->pending_rain_verts.resize(static_cast<std::size_t>(pcount) * 4u);
                        for (rd::u32 j = 0; j < pcount; ++j) {
                            const rd::u8* vp = cur + std::size_t(j) * 24u;
                            rd::i32 vx0 = 0, vy0 = 0, vz0 = 0, vx1 = 0, vy1 = 0, vz1 = 0;
                            std::memcpy(&vx0, vp, 4);
                            std::memcpy(&vy0, vp + 4, 4);
                            std::memcpy(&vz0, vp + 8, 4);
                            std::memcpy(&vx1, vp + 12, 4);
                            std::memcpy(&vy1, vp + 16, 4);
                            std::memcpy(&vz1, vp + 20, 4);
                            const float x0 = static_cast<float>(vx0);
                            const float y0 = -static_cast<float>(vy0);
                            const float z0 = static_cast<float>(vz0);
                            const float x1 = static_cast<float>(vx1);
                            const float y1 = -static_cast<float>(vy1);
                            const float z1 = static_cast<float>(vz1);
                            PicaStaticVert* out = impl_->pending_rain_verts.data() + static_cast<std::size_t>(j) * 4u;
                            out[0] = PicaStaticVert{x0 - hwx, y0 - hwy, z0 - hwz, 0, 1024, e0[0], e0[1], e0[2], e0[3]};
                            out[1] = PicaStaticVert{x0 + hwx, y0 + hwy, z0 + hwz, 0, 1024, e0[0], e0[1], e0[2], e0[3]};
                            out[2] = PicaStaticVert{x1 + hwx, y1 + hwy, z1 + hwz, 0, 1024, e1[0], e1[1], e1[2], e1[3]};
                            out[3] = PicaStaticVert{x1 - hwx, y1 - hwy, z1 - hwz, 0, 1024, e1[0], e1[1], e1[2], e1[3]};
                        }
                        impl_->rain_staged_type = 1;
                        impl_->rain_staged_pcount = pcount;
                        impl_->rain_staged_mesh = obj.binding.mesh.data();
                        impl_->rain_staged_hwx = hwx;
                        impl_->rain_staged_hwy = hwy;
                        impl_->rain_staged_hwz = hwz;
                        impl_->rain_upload_pending = true;
                    }
                    const rd::u16 mvp_idx = static_cast<rd::u16>(impl_->frame_mvps.size());
                    impl_->frame_mvps.push_back(build_object_mvp(pp, vm_f, bx, by, bz, f_depth_bias));
                    impl_->static_draws_blend.push_back(
                        StaticDrawCmd{DrawState::solid_blend, -1, 7u, basis.mirrored, 0u,
                                      mvp_idx, impl_->rain_ibo_base, pcount * 6u, bz});
                    static_tri_count += pcount * 2u;
                    continue;
                }
            }

            // GPU-baked snow billboard path (weather.type == 2):
            // reuses rain_vbo_base/rain_ibo_base (<= 100 op==7 quads, zero extra LinRAM).
            // All 9 snow cells share one mesh whose odd vertices drift per tick, so stage once per frame.
            // Read the shared op==7 template from polygon 1 (not polygon 0) because weather.cpp's last-pair
            // drift loop overwrites polygon 0's v0/v1 words with (x + dx, z + dz).
            if (!split && is_weather && !has_rot && w.scene.weather.type == 2 &&
                vcount == pcount && pcount >= 2u && pcount <= impl_->rain_cap_streaks &&
                impl_->static_vbo && impl_->static_ibo &&
                static_cast<std::size_t>(end - cur) >= std::size_t(vcount) * 12u + std::size_t(pcount) * 36u) {
                const rd::u8* poly1 = cur + std::size_t(vcount) * 12u + 36u;
                rd::u32 hdr1 = 0;
                std::memcpy(&hdr1, poly1, 4);
                if (static_cast<rd::u8>(hdr1) == 7u) {
                    rd::u32 pl[7]{};
                    std::memcpy(pl, poly1 + 8, 28);
                    const rd::i32 snow_pid = impl_->get_or_upload_page(lisa.textures, sheet_idx, pl[4], 1u);
                    if (snow_pid >= 0) {
                        frame_op_mask |= (1u << 7);
                        if (!snow_staged_this_frame) {
                            constexpr float kInv256 = 1.0f / 256.0f;
                            constexpr float kInv65536 = 1.0f / 65536.0f;
                            const float u0 = static_cast<float>(static_cast<rd::i32>(pl[0])) * kInv256;
                            const float v0 = static_cast<float>(static_cast<rd::i32>(pl[1])) * kInv256;
                            const float u1 = static_cast<float>(static_cast<rd::i32>(pl[2])) * kInv256;
                            const float v1 = static_cast<float>(static_cast<rd::i32>(pl[3])) * kInv256;
                            const float w_in = static_cast<float>(static_cast<rd::i32>(pl[5]));
                            const float h_in = static_cast<float>(static_cast<rd::i32>(pl[6]));
                            const float rx_cam = 0.5f * std::abs(u1 - u0) * (w_in * f_proj_norm_w * kInv65536) / std::max(1.0f, pp.scale_x);
                            const float ry_cam = 0.5f * std::abs(v1 - v0) * (h_in * f_proj_norm_h * kInv65536) / std::max(1.0f, pp.scale_y);
                            const float len0_sq = vm0 * vm0 + vm1 * vm1 + vm2 * vm2;
                            const float inv_len0_sq = (len0_sq > 1e-6f) ? (1.0f / len0_sq) : 1.0f;
                            const float hxx = vm0 * inv_len0_sq * rx_cam;
                            const float hxy = vm1 * inv_len0_sq * rx_cam;
                            const float hxz = vm2 * inv_len0_sq * rx_cam;
                            const float hyx = vm3 * ry_cam;
                            const float hyy = vm4 * ry_cam;
                            const float hyz = vm5 * ry_cam;
                            rd::i32 vx1 = 0, vz1 = 0;
                            std::memcpy(&vx1, cur + 12, 4);
                            std::memcpy(&vz1, cur + 20, 4);
                            const bool need_snow_restage =
                                (impl_->rain_staged_type != 2 ||
                                 impl_->rain_staged_pcount != pcount ||
                                 impl_->rain_staged_mesh != obj.binding.mesh.data() ||
                                 vx1 != impl_->snow_staged_v1x ||
                                 vz1 != impl_->snow_staged_v1z ||
                                 std::abs(hxx - impl_->rain_staged_hwx) +
                                     std::abs(hxy - impl_->rain_staged_hwy) +
                                     std::abs(hxz - impl_->rain_staged_hwz) +
                                     std::abs(hyx - impl_->snow_staged_hyx) +
                                     std::abs(hyy - impl_->snow_staged_hyy) +
                                     std::abs(hyz - impl_->snow_staged_hyz) >
                                     0.08f);
                            if (need_snow_restage) {
                                const int16_t su0 = pack_uv_s16(u0 * kInv256);
                                const int16_t su1 = pack_uv_s16(u1 * kInv256);
                                const int16_t sv0 = pack_uv_s16(1.0f - v0 * kInv256);
                                const int16_t sv1 = pack_uv_s16(1.0f - v1 * kInv256);
                                impl_->pending_rain_verts.resize(static_cast<std::size_t>(pcount) * 4u);
                                for (rd::u32 j = 0; j < pcount; ++j) {
                                    const rd::u8* vp = cur + std::size_t(j) * 12u;
                                    rd::i32 vx = 0, vy = 0, vz = 0;
                                    std::memcpy(&vx, vp, 4);
                                    std::memcpy(&vy, vp + 4, 4);
                                    std::memcpy(&vz, vp + 8, 4);
                                    const float cx = static_cast<float>(vx);
                                    const float cy = -static_cast<float>(vy);
                                    const float cz = static_cast<float>(vz);
                                    PicaStaticVert* out = impl_->pending_rain_verts.data() + static_cast<std::size_t>(j) * 4u;
                                    out[0] = PicaStaticVert{cx - hxx - hyx, cy - hxy - hyy, cz - hxz - hyz, su0, sv0, 255, 255, 255, 255};
                                    out[1] = PicaStaticVert{cx + hxx - hyx, cy + hxy - hyy, cz + hxz - hyz, su1, sv0, 255, 255, 255, 255};
                                    out[2] = PicaStaticVert{cx + hxx + hyx, cy + hxy + hyy, cz + hxz + hyz, su1, sv1, 255, 255, 255, 255};
                                    out[3] = PicaStaticVert{cx - hxx + hyx, cy - hxy + hyy, cz - hxz + hyz, su0, sv1, 255, 255, 255, 255};
                                }
                                impl_->rain_staged_type = 2;
                                impl_->rain_staged_pcount = pcount;
                                impl_->rain_staged_mesh = obj.binding.mesh.data();
                                impl_->rain_staged_hwx = hxx;
                                impl_->rain_staged_hwy = hxy;
                                impl_->rain_staged_hwz = hxz;
                                impl_->snow_staged_hyx = hyx;
                                impl_->snow_staged_hyy = hyy;
                                impl_->snow_staged_hyz = hyz;
                                impl_->snow_staged_v1x = vx1;
                                impl_->snow_staged_v1z = vz1;
                                impl_->rain_upload_pending = true;
                            }
                            snow_staged_this_frame = true;
                        }
                        const rd::u16 mvp_idx = static_cast<rd::u16>(impl_->frame_mvps.size());
                        impl_->frame_mvps.push_back(build_object_mvp(pp, vm_f, bx, by, bz, f_depth_bias));
                        impl_->static_draws_blend.push_back(
                            StaticDrawCmd{DrawState::tex_blend, snow_pid, 7u, basis.mirrored, 0u,
                                          mvp_idx, impl_->rain_ibo_base, pcount * 6u, bz});
                        static_tri_count += pcount * 2u;
                        continue;
                    }
                }
            }

            // Fallback CPU fast path for rain weather cells if rain_cap_streaks was not reserved.
            if (is_weather && !has_rot && w.scene.weather.type == 1 && vcount == pcount * 2u &&
                pcount > 0 && static_cast<std::size_t>(end - cur) >= std::size_t(vcount) * 12u + std::size_t(pcount) * 24u) {
                const rd::u8* poly0 = cur + std::size_t(vcount) * 12u;
                rd::u32 hdr0 = 0;
                std::memcpy(&hdr0, poly0, 4);
                if (static_cast<rd::u8>(hdr0) == 13u) {
                    if (cached_weather_mesh != obj.binding.mesh.data() ||
                        cached_weather_vcount != vcount || !weather_rain_cached) {
                        impl_->weather_rel_verts.resize(pcount);
                        rd::i32 vx0 = 0, vy0 = 0, vz0 = 0, vx1 = 0, vy1 = 0, vz1 = 0;
                        std::memcpy(&vx0, cur, 4);
                        std::memcpy(&vy0, cur + 4, 4);
                        std::memcpy(&vz0, cur + 8, 4);
                        std::memcpy(&vx1, cur + 12, 4);
                        std::memcpy(&vy1, cur + 16, 4);
                        std::memcpy(&vz1, cur + 20, 4);
                        const float dfx = static_cast<float>(vx1 - vx0);
                        const float dfy = -static_cast<float>(vy1 - vy0);
                        const float dfz = static_cast<float>(vz1 - vz0);
                        weather_rain_delta = {
                            vm0 * dfx + vm1 * dfy + vm2 * dfz,
                            vm3 * dfx + vm4 * dfy + vm5 * dfz,
                            vm6 * dfx + vm7 * dfy + vm8 * dfz,
                        };
                        for (rd::u32 j = 0; j < pcount; ++j) {
                            const rd::u8* vp = cur + std::size_t(j) * 24u;
                            rd::i32 vx = 0, vy = 0, vz = 0;
                            std::memcpy(&vx, vp, 4);
                            std::memcpy(&vy, vp + 4, 4);
                            std::memcpy(&vz, vp + 8, 4);
                            const float fx = static_cast<float>(vx);
                            const float fy = -static_cast<float>(vy);
                            const float fz = static_cast<float>(vz);
                            impl_->weather_rel_verts[j] = {
                                vm0 * fx + vm1 * fy + vm2 * fz,
                                vm3 * fx + vm4 * fy + vm5 * fz,
                                vm6 * fx + vm7 * fy + vm8 * fz,
                            };
                        }
                        rd::u32 pl0 = 0, pl1 = 0;
                        std::memcpy(&pl0, poly0 + 12, 4);
                        std::memcpy(&pl1, poly0 + 16, 4);
                        rain_c0 = static_cast<rd::u8>((pl0 >> 8) & 255u);
                        rain_c1 = static_cast<rd::u8>((pl1 >> 8) & 255u);
                        cached_weather_mesh = obj.binding.mesh.data();
                        cached_weather_vcount = vcount;
                        weather_rain_cached = true;
                    }
                    frame_op_mask |= (1u << 13);
                    const auto& e0 = impl_->shd_blend_u8[rain_c0];
                    const auto& e1 = impl_->shd_blend_u8[rain_c1];
                    const float d_xc = weather_rain_delta[0];
                    const float d_yc = weather_rain_delta[1];
                    const float d_zc = weather_rain_delta[2];
                    for (rd::u32 j = 0; j < pcount; ++j) {
                        const auto& rv = impl_->weather_rel_verts[j];
                        const float za = bz + rv[2];
                        const float zb = za + d_zc;
                        float wa = f_depth_bias + za;
                        float wb = f_depth_bias + zb;
                        if (wa <= f_near_w && wb <= f_near_w) continue;
                        const float dla = std::max(f_min_depth, f_min_depth + 4.0f * za);
                        const float dlb = std::max(f_min_depth, f_min_depth + 4.0f * zb);
                        if (dla + dlb <= 400.0f) continue;
                        float axc = bx + rv[0];
                        float ayc = by + rv[1];
                        float bxc = axc + d_xc;
                        float byc = ayc + d_yc;
                        if (wa < f_near_w) {
                            const float t = (f_near_w - wa) / (wb - wa);
                            axc += (bxc - axc) * t;
                            ayc += (byc - ayc) * t;
                            wa = f_near_w;
                        } else if (wb < f_near_w) {
                            const float t = (f_near_w - wb) / (wa - wb);
                            bxc += (axc - bxc) * t;
                            byc += (ayc - byc) * t;
                            wb = f_near_w;
                        }
                        const float inv_wa = 1.0f / wa;
                        const float inv_wb = 1.0f / wb;
                        const float ax = pp.half_vp_w + pp.scale_x * axc * inv_wa;
                        const float ay = pp.half_vp_h + pp.scale_y * ayc * inv_wa;
                        const float bx_s = pp.half_vp_w + pp.scale_x * bxc * inv_wb;
                        const float by_s = pp.half_vp_h + pp.scale_y * byc * inv_wb;
                        if ((ax < -2.0f && bx_s < -2.0f) || (ax > vp_w + 2.0f && bx_s > vp_w + 2.0f) ||
                            (ay < -2.0f && by_s < -2.0f) || (ay > vp_h + 2.0f && by_s > vp_h + 2.0f)) {
                            continue;
                        }
                        const float dx = bx_s - ax;
                        const float dy = by_s - ay;
                        const float len = std::sqrt(dx * dx + dy * dy);
                        if (len < 1e-4f) continue;
                        const float inv_len = kLineHalf / len;
                        const float nx = -dy * inv_len;
                        const float ny = dx * inv_len;
                        const float pza = pica_z_from_inv_w(pp, inv_wa, 0.0003f);
                        const float pzb = pica_z_from_inv_w(pp, inv_wb, 0.0003f);
                        const PicaDynVert q0 = make_screen_vert_notex(pp, ax + nx, ay + ny, pza, e0[0], e0[1], e0[2], e0[3], wa);
                        const PicaDynVert q1 = make_screen_vert_notex(pp, bx_s + nx, by_s + ny, pzb, e1[0], e1[1], e1[2], e1[3], wb);
                        const PicaDynVert q2 = make_screen_vert_notex(pp, bx_s - nx, by_s - ny, pzb, e1[0], e1[1], e1[2], e1[3], wb);
                        const PicaDynVert q3 = make_screen_vert_notex(pp, ax - nx, ay - ny, pza, e0[0], e0[1], e0[2], e0[3], wa);
                        impl_->line_blend_tris.push_back({q0, q1, q2});
                        impl_->line_blend_tris.push_back({q0, q2, q3});
                    }
                    continue;
                }
            }

            impl_->proj_verts.resize(vcount);
            if (!has_rot) {
                if (is_weather) {
                    if (cached_weather_mesh != obj.binding.mesh.data() ||
                        cached_weather_vcount != vcount) {
                        impl_->weather_rel_verts.resize(vcount);
                        for (rd::u32 vi = 0; vi < vcount; ++vi) {
                            rd::i32 vx = 0, vy = 0, vz = 0;
                            read_i32_ptr(cur, end, vx);
                            read_i32_ptr(cur, end, vy);
                            read_i32_ptr(cur, end, vz);
                            const float fx = static_cast<float>(vx);
                            const float fy = -static_cast<float>(vy);
                            const float fz = static_cast<float>(vz);
                            impl_->weather_rel_verts[vi] = {
                                vm0 * fx + vm1 * fy + vm2 * fz,
                                vm3 * fx + vm4 * fy + vm5 * fz,
                                vm6 * fx + vm7 * fy + vm8 * fz,
                            };
                        }
                        cached_weather_mesh = obj.binding.mesh.data();
                        cached_weather_vcount = vcount;
                    } else {
                        cur += std::size_t(vcount) * 12u;
                    }
                    for (rd::u32 vi = 0; vi < vcount; ++vi) {
                        const auto& rv = impl_->weather_rel_verts[vi];
                        const float zc = bz + rv[2];
                        const float wv = f_depth_bias + zc;
                        const float dl = std::max(f_min_depth, f_min_depth + 4.0f * zc);
                        impl_->proj_verts[vi] = FastVert{bx + rv[0], by + rv[1], wv, dl};
                    }
                } else {
                    for (rd::u32 vi = 0; vi < vcount; ++vi) {
                        rd::i32 vx = 0, vy = 0, vz = 0;
                        read_i32_ptr(cur, end, vx);
                        read_i32_ptr(cur, end, vy);
                        read_i32_ptr(cur, end, vz);
                        const float fx = static_cast<float>(vx);
                        const float fy = -static_cast<float>(vy);
                        const float fz = static_cast<float>(vz);
                        const float xc = bx + vm0 * fx + vm1 * fy + vm2 * fz;
                        const float yc = by + vm3 * fx + vm4 * fy + vm5 * fz;
                        const float zc = bz + vm6 * fx + vm7 * fy + vm8 * fz;
                        const float wv = f_depth_bias + zc;
                        const float dl = std::max(f_min_depth, f_min_depth + 4.0f * zc);
                        impl_->proj_verts[vi] = FastVert{xc, yc, wv, dl};
                    }
                }
            } else {
                if (!om_ready) {
                    om = build_object_matrix_f32(basis, obj.parameter, lisa.sine);
                    om_ready = true;
                }
                const float om0 = om[0], om1 = om[1], om2 = om[2];
                const float om3 = om[3], om4 = om[4], om5 = om[5];
                const float om6 = om[6], om7 = om[7], om8 = om[8];
                for (rd::u32 vi = 0; vi < vcount; ++vi) {
                    rd::i32 vx = 0, vy = 0, vz = 0;
                    read_i32_ptr(cur, end, vx);
                    read_i32_ptr(cur, end, vy);
                    read_i32_ptr(cur, end, vz);
                    const float fx = static_cast<float>(vx);
                    const float fy = static_cast<float>(vy);
                    const float fz = static_cast<float>(vz);
                    const float xc = bx + om0 * fx + om1 * fy + om2 * fz;
                    const float yc = by + om3 * fx + om4 * fy + om5 * fz;
                    const float zc = bz + om6 * fx + om7 * fy + om8 * fz;
                    const float wv = f_depth_bias + zc;
                    const float dl = std::max(f_min_depth, f_min_depth + 4.0f * zc);
                    impl_->proj_verts[vi] = FastVert{xc, yc, wv, dl};
                }
            }

            bool extended_run = false;
            for (rd::u32 pi = 0; pi < pcount; ++pi) {
                rd::u32 header = 0;
                if (!read_u32_ptr(cur, end, header)) break;
                const rd::u8 op = static_cast<rd::u8>(header);
                const rd::i32 nverts = polygon_vertex_count(op);
                if (nverts == 0) break;

                rd::u32 vi[3]{};
                bool valid_indices = true;
                for (rd::i32 j = 0; j < nverts; ++j) {
                    if (!read_u32_ptr(cur, end, vi[j]) || vi[j] >= vcount) {
                        valid_indices = false;
                        break;
                    }
                }
                if (!valid_indices) break;

                if (op != 17) extended_run = (op == 21 && adaptive_batches);
                if (op < 32u) frame_op_mask |= (1u << op);

                if (in_world_cell) {
                    if (op == 15 || op == 16 || op == 20) {
                        cur += 4;
                        continue;
                    }
                    if (op == 17 || op == 18 || op == 19 || op == 21 || op == 22 || op == 23) {
                        cur += 28;
                        continue;
                    }
                } else if (skip_baked_ops) {
                    if (op == 15 || op == 16 || op == 20) {
                        cur += 4;
                        continue;
                    }
                    if (op == 17 || op == 18 || op == 19 || op == 21 || op == 22 || op == 23) {
                        cur += 28;
                        continue;
                    }
                }

                if (op == 1 || op == 2) {
                    rd::u32 color = 0;
                    if (!read_u32_ptr(cur, end, color)) break;
                    const auto& pv = impl_->proj_verts[vi[0]];
                    if (pv.depth_lisa <= 200.0f || pv.w <= f_near_w) continue;
                    const float wv = pv.w;
                    const float inv_w = 1.0f / wv;
                    const float sx = pp.half_vp_w + pp.scale_x * pv.xc * inv_w;
                    const float sy = pp.half_vp_h + pp.scale_y * pv.yc * inv_w;
                    if (sx < 0.5f || sx > vp_w - 0.5f || sy < 0.5f || sy > vp_h - 0.5f) continue;
                    const float pz = pica_z_from_inv_w(pp, inv_w, 0.0003f);
                    const float dx_w = pp.inv_vp_w * wv;
                    const float dy_w = pp.inv_vp_h * wv;
                    const float gx_c = -(sx * pp.inv_vp_w * 2.0f - 1.0f) * wv;
                    const float gy_c = (1.0f - sy * pp.inv_vp_h * 2.0f) * wv;
                    const float pzw = pz * wv;
                    const float gx0 = gx_c + 1.25f * dx_w;
                    const float gx1 = gx_c - 1.25f * dx_w;
                    const float gy_top = gy_c + 1.1f * dy_w;
                    const float gy_bot = gy_c - 1.7f * dy_w;
                    const rd::u8 cidx = static_cast<rd::u8>(color & 255u);
                    if (op == 1) {
                        const auto c = pal[cidx];
                        impl_->solid_opaque_tris.push_back({
                            PicaDynVert{gy_top, gx0, pzw, wv, 0, 1024, c.r, c.g, c.b, 255},
                            PicaDynVert{gy_top, gx1, pzw, wv, 0, 1024, c.r, c.g, c.b, 255},
                            PicaDynVert{gy_bot, gx_c, pzw, wv, 0, 1024, c.r, c.g, c.b, 255}});
                    } else {
                        const auto& e = impl_->shd_blend_u8[cidx];
                        impl_->line_blend_tris.push_back({
                            PicaDynVert{gy_top, gx0, pzw, wv, 0, 1024, e[0], e[1], e[2], e[3]},
                            PicaDynVert{gy_top, gx1, pzw, wv, 0, 1024, e[0], e[1], e[2], e[3]},
                            PicaDynVert{gy_bot, gx_c, pzw, wv, 0, 1024, e[0], e[1], e[2], e[3]}});
                    }
                } else if (op == 11 || op == 12 || op == 13) {
                    rd::u32 payload[3]{};
                    const rd::i32 pwords = (op == 13) ? 3 : 1;
                    bool ok = true;
                    for (rd::i32 j = 0; j < pwords; ++j) {
                        if (!read_u32_ptr(cur, end, payload[j])) ok = false;
                    }
                    if (!ok) break;
                    FastVert a = impl_->proj_verts[vi[0]];
                    FastVert b = impl_->proj_verts[vi[1]];
                    if (a.depth_lisa + b.depth_lisa <= 400.0f) continue;
                    if (a.w <= f_near_w && b.w <= f_near_w) continue;
                    if (a.w < f_near_w) {
                        const float t = (f_near_w - a.w) / (b.w - a.w);
                        a.xc += (b.xc - a.xc) * t;
                        a.yc += (b.yc - a.yc) * t;
                        a.w = f_near_w;
                    } else if (b.w < f_near_w) {
                        const float t = (f_near_w - b.w) / (a.w - b.w);
                        b.xc += (a.xc - b.xc) * t;
                        b.yc += (a.yc - b.yc) * t;
                        b.w = f_near_w;
                    }
                    const float inv_wa = 1.0f / a.w;
                    const float inv_wb = 1.0f / b.w;
                    const float ax = pp.half_vp_w + pp.scale_x * a.xc * inv_wa;
                    const float ay = pp.half_vp_h + pp.scale_y * a.yc * inv_wa;
                    const float bx_s = pp.half_vp_w + pp.scale_x * b.xc * inv_wb;
                    const float by_s = pp.half_vp_h + pp.scale_y * b.yc * inv_wb;
                    if ((ax < -2.0f && bx_s < -2.0f) || (ax > vp_w + 2.0f && bx_s > vp_w + 2.0f) ||
                        (ay < -2.0f && by_s < -2.0f) || (ay > vp_h + 2.0f && by_s > vp_h + 2.0f)) {
                        continue;
                    }
                    const float dx = bx_s - ax;
                    const float dy = by_s - ay;
                    const float len = std::sqrt(dx * dx + dy * dy);
                    if (len < 1e-4f) continue;
                    const float inv_len = kLineHalf / len;
                    const float nx = -dy * inv_len;
                    const float ny = dx * inv_len;
                    const float pza = pica_z_from_inv_w(pp, inv_wa, 0.0003f);
                    const float pzb = pica_z_from_inv_w(pp, inv_wb, 0.0003f);
                    if (op == 13) {
                        const auto& e0 = impl_->shd_blend_u8[(payload[0] >> 8) & 255u];
                        const auto& e1 = impl_->shd_blend_u8[(payload[1] >> 8) & 255u];
                        const PicaDynVert q0 = make_screen_vert_notex(pp, ax + nx, ay + ny, pza, e0[0], e0[1], e0[2], e0[3], a.w);
                        const PicaDynVert q1 = make_screen_vert_notex(pp, bx_s + nx, by_s + ny, pzb, e1[0], e1[1], e1[2], e1[3], b.w);
                        const PicaDynVert q2 = make_screen_vert_notex(pp, bx_s - nx, by_s - ny, pzb, e1[0], e1[1], e1[2], e1[3], b.w);
                        const PicaDynVert q3 = make_screen_vert_notex(pp, ax - nx, ay - ny, pza, e0[0], e0[1], e0[2], e0[3], a.w);
                        impl_->line_blend_tris.push_back({q0, q1, q2});
                        impl_->line_blend_tris.push_back({q0, q2, q3});
                    } else {
                        const auto c = pal[payload[0] & 255u];
                        const PicaDynVert q0 = make_screen_vert_notex(pp, ax + nx, ay + ny, pza, c.r, c.g, c.b, 255, a.w);
                        const PicaDynVert q1 = make_screen_vert_notex(pp, bx_s + nx, by_s + ny, pzb, c.r, c.g, c.b, 255, b.w);
                        const PicaDynVert q2 = make_screen_vert_notex(pp, bx_s - nx, by_s - ny, pzb, c.r, c.g, c.b, 255, b.w);
                        const PicaDynVert q3 = make_screen_vert_notex(pp, ax - nx, ay - ny, pza, c.r, c.g, c.b, 255, a.w);
                        impl_->solid_opaque_tris.push_back({q0, q1, q2});
                        impl_->solid_opaque_tris.push_back({q0, q2, q3});
                    }
                } else if (op == 7 || op == 8) {
                    rd::u32 pl[7]{};
                    bool ok = true;
                    for (int j = 0; j < 7; ++j) {
                        if (!read_u32_ptr(cur, end, pl[j])) ok = false;
                    }
                    if (!ok) break;
                    const auto& pv = impl_->proj_verts[vi[0]];
                    if (pv.depth_lisa <= 200.0f || pv.w <= f_near_w) continue;
                    constexpr float kInv256 = 1.0f / 256.0f;
                    constexpr float kInv65536 = 1.0f / 65536.0f;
                    const float u0 = static_cast<float>(static_cast<rd::i32>(pl[0])) * kInv256;
                    const float v0 = static_cast<float>(static_cast<rd::i32>(pl[1])) * kInv256;
                    const float u1 = static_cast<float>(static_cast<rd::i32>(pl[2])) * kInv256;
                    const float v1 = static_cast<float>(static_cast<rd::i32>(pl[3])) * kInv256;
                    const float du = u1 - u0;
                    const float dv = v1 - v0;
                    const rd::u32 page_offset = pl[4];
                    const float w_in = static_cast<float>(static_cast<rd::i32>(pl[5]));
                    const float h_in = static_cast<float>(static_cast<rd::i32>(pl[6]));
                    float w_fp16, h_fp16;
                    rd::u8 kind;
                    if (op == 7) {
                        const float factor = 4.0f / pv.depth_lisa;
                        w_fp16 = factor * (w_in * f_proj_norm_w);
                        h_fp16 = factor * (h_in * f_proj_norm_h);
                        kind = 1;
                    } else {
                        w_fp16 = 0.0039525693f * f_scale_y * w_in;
                        h_fp16 = 0.0048202063f * f_scale_y * h_in;
                        kind = 2;
                    }
                    const float half_w = std::abs(du * (w_fp16 * kInv65536)) * 0.5f;
                    const float half_h = std::abs(dv * (h_fp16 * kInv65536)) * 0.5f;
                    if (half_w < 0.1f || half_h < 0.1f) continue;
                    const float inv_w = 1.0f / std::max(1.0f, pv.w);
                    const float sx = pp.half_vp_w + pp.scale_x * pv.xc * inv_w;
                    const float sy = pp.half_vp_h + pp.scale_y * pv.yc * inv_w;
                    if (sx + half_w < 0.0f || sx - half_w > vp_w ||
                        sy + half_h < 0.0f || sy - half_h > vp_h) {
                        continue;
                    }
                    const float raw_x0 = sx - half_w;
                    const float raw_x1 = sx + half_w;
                    const float raw_y0 = sy - half_h;
                    const float raw_y1 = sy + half_h;
                    float x0, x1, y0, y1, tu0, tu1, tv0, tv1;
                    if (raw_x0 >= 0.0f && raw_x1 <= vp_w && raw_y0 >= 0.0f && raw_y1 <= vp_h) {
                        x0 = raw_x0;
                        x1 = raw_x1;
                        y0 = raw_y0;
                        y1 = raw_y1;
                        tu0 = u0;
                        tu1 = u1;
                        tv0 = v0;
                        tv1 = v1;
                    } else {
                        x0 = std::clamp(raw_x0, 0.0f, vp_w);
                        x1 = std::clamp(raw_x1, 0.0f, vp_w);
                        y0 = std::clamp(raw_y0, 0.0f, vp_h);
                        y1 = std::clamp(raw_y1, 0.0f, vp_h);
                        if (x1 - x0 < 0.05f || y1 - y0 < 0.05f) continue;
                        const float inv_w_span = 1.0f / (raw_x1 - raw_x0);
                        const float inv_h_span = 1.0f / (raw_y1 - raw_y0);
                        tu0 = u0 + du * ((x0 - raw_x0) * inv_w_span);
                        tu1 = u0 + du * ((x1 - raw_x0) * inv_w_span);
                        tv0 = v0 + dv * ((y0 - raw_y0) * inv_h_span);
                        tv1 = v0 + dv * ((y1 - raw_y0) * inv_h_span);
                    }

                    const rd::i32 pid = impl_->get_or_upload_page(lisa.textures, sheet_idx, page_offset, kind);
                    if (pid < 0) continue;
                    const float pz = pica_z_from_inv_w(pp, inv_w, 0.0003f);
                    const float w_s = std::max(f_near_w, pv.w);
                    const int16_t su0 = pack_uv_s16(tu0 * (1.0f / 256.0f));
                    const int16_t su1 = pack_uv_s16(tu1 * (1.0f / 256.0f));
                    const int16_t sv0 = pack_uv_s16(1.0f - tv0 * (1.0f / 256.0f));
                    const int16_t sv1 = pack_uv_s16(1.0f - tv1 * (1.0f / 256.0f));
                    const PicaDynVert q0 = make_screen_vert_uv16(pp, x0, y0, pz, su0, sv0, 255, 255, 255, 255, w_s);
                    const PicaDynVert q1 = make_screen_vert_uv16(pp, x1, y0, pz, su1, sv0, 255, 255, 255, 255, w_s);
                    const PicaDynVert q2 = make_screen_vert_uv16(pp, x1, y1, pz, su1, sv1, 255, 255, 255, 255, w_s);
                    const PicaDynVert q3 = make_screen_vert_uv16(pp, x0, y1, pz, su0, sv1, 255, 255, 255, 255, w_s);
                    if (is_weather && op == 7 &&
                        (impl_->weather_tex_pid < 0 || impl_->weather_tex_pid == pid)) {
                        impl_->weather_tex_pid = pid;
                        impl_->weather_tex_blend_tris.push_back({q0, q1, q2});
                        impl_->weather_tex_blend_tris.push_back({q0, q2, q3});
                    } else {
                        rd::i32 d = static_cast<rd::i32>(pv.depth_lisa * 2.8f) >> 4;
                        if (material >= 100) d -= 92;
                        impl_->push_blend_tri(d, DrawState::tex_blend, pid, q0, q1, q2);
                        impl_->push_blend_tri(d, DrawState::tex_blend, pid, q0, q2, q3);
                    }
                } else if (op == 15 || op == 16 || op == 20) {
                    rd::u32 payload = 0;
                    if (!read_u32_ptr(cur, end, payload)) break;
                    const auto& p0 = impl_->proj_verts[vi[0]];
                    const auto& p1 = impl_->proj_verts[vi[1]];
                    const auto& p2 = impl_->proj_verts[vi[2]];
                    const float depth_sum = p0.depth_lisa + p1.depth_lisa + p2.depth_lisa;
                    if (depth_sum <= 600.0f) continue;
                    if (p0.w <= f_near_w && p1.w <= f_near_w && p2.w <= f_near_w) continue;
                    if (!is_front_facing_f32(pp.mirrored, p0, p1, p2)) continue;
                    const rd::u8 cidx = static_cast<rd::u8>(payload & 255u);
                    ClipPolyVert clipped[8];
                    bool was_clipped = false;
                    const int n_out = clip_tri_frustum(
                        pp, p0, 0.0f, 0.0f, p1, 0.0f, 0.0f, p2, 0.0f, 0.0f,
                        f_near_w, clipped, was_clipped);
                    if (n_out < 3) continue;
                    if (was_clipped) frame_clipped_tris += static_cast<rd::u32>(n_out - 2);
                    for (int ci = 1; ci + 1 < n_out; ++ci) {
                        const auto& a = clipped[0];
                        const auto& b = clipped[ci];
                        const auto& c = clipped[ci + 1];
                        if (op == 20) {
                            rd::i32 d = static_cast<rd::i32>(depth_sum) >> 4;
                            if (material >= 100) d -= 76;
                            const auto& e = impl_->shd_blend_u8[cidx];
                            constexpr float kShadowBias = 0.00045f;
                            impl_->push_blend_tri(
                                d, DrawState::solid_blend, -1,
                                make_clip_vert_raw(pp, a.gx, a.gy, a.w, kShadowBias, 0.0f, 0.0f, e[0], e[1], e[2], e[3]),
                                make_clip_vert_raw(pp, b.gx, b.gy, b.w, kShadowBias, 0.0f, 0.0f, e[0], e[1], e[2], e[3]),
                                make_clip_vert_raw(pp, c.gx, c.gy, c.w, kShadowBias, 0.0f, 0.0f, e[0], e[1], e[2], e[3]));
                        } else {
                            const auto col = pal[cidx];
                            const float zb = (material >= 100) ? 0.00015f : 0.0f;
                            impl_->solid_opaque_tris.push_back({
                                make_clip_vert_raw(pp, a.gx, a.gy, a.w, zb, 0.0f, 0.0f, col.r, col.g, col.b, 255),
                                make_clip_vert_raw(pp, b.gx, b.gy, b.w, zb, 0.0f, 0.0f, col.r, col.g, col.b, 255),
                                make_clip_vert_raw(pp, c.gx, c.gy, c.w, zb, 0.0f, 0.0f, col.r, col.g, col.b, 255),
                            });
                        }
                    }
                } else {
                    rd::i32 uv[6]{};
                    rd::u32 page_offset = 0;
                    bool ok = true;
                    for (int j = 0; j < 6; ++j) {
                        if (!read_i32_ptr(cur, end, uv[j])) ok = false;
                    }
                    if (!ok || !read_u32_ptr(cur, end, page_offset)) break;
                    const auto& p0 = impl_->proj_verts[vi[0]];
                    const auto& p1 = impl_->proj_verts[vi[1]];
                    const auto& p2 = impl_->proj_verts[vi[2]];
                    const float depth_sum = p0.depth_lisa + p1.depth_lisa + p2.depth_lisa;
                    if (depth_sum <= 600.0f) continue;
                    if (p0.w <= f_near_w && p1.w <= f_near_w && p2.w <= f_near_w) continue;
                    if (!is_front_facing_f32(pp.mirrored, p0, p1, p2)) continue;

                    const float u0 = uv[0] * (1.0f / 256.0f), v0 = uv[1] * (1.0f / 256.0f);
                    const float u1 = uv[2] * (1.0f / 256.0f), v1 = uv[3] * (1.0f / 256.0f);
                    const float u2 = uv[4] * (1.0f / 256.0f), v2 = uv[5] * (1.0f / 256.0f);

                    ClipPolyVert clipped[8];
                    bool was_clipped = false;
                    const int n_out = clip_tri_frustum(
                        pp, p0, u0, v0, p1, u1, v1, p2, u2, v2,
                        f_near_w, clipped, was_clipped);
                    if (n_out < 3) continue;
                    if (was_clipped) frame_clipped_tris += static_cast<rd::u32>(n_out - 2);

                    const bool opaque = (op == 17 || op == 21);
                    const bool cutout = (op == 18 || op == 22);
                    const rd::u8 kind = (opaque || cutout) ? 0u : 1u;
                    const rd::i32 pid = impl_->get_or_upload_page(lisa.textures, sheet_idx, page_offset, kind);
                    if (pid < 0) continue;

                    for (int ci = 1; ci + 1 < n_out; ++ci) {
                        const auto& a = clipped[0];
                        const auto& b = clipped[ci];
                        const auto& c = clipped[ci + 1];
                        if (opaque) {
                            const float zb = (material >= 100 || op == 21 || extended_run) ? 0.00015f : 0.0f;
                            impl_->opaque_bins[static_cast<std::size_t>(pid)].push_back({
                                make_clip_vert_raw(pp, a.gx, a.gy, a.w, zb, a.u, a.tv, 255, 255, 255, 255),
                                make_clip_vert_raw(pp, b.gx, b.gy, b.w, zb, b.u, b.tv, 255, 255, 255, 255),
                                make_clip_vert_raw(pp, c.gx, c.gy, c.w, zb, c.u, c.tv, 255, 255, 255, 255),
                            });
                        } else if (cutout) {
                            const float zb = (material >= 100 || op == 22) ? 0.00018f : 0.00005f;
                            impl_->cutout_bins[static_cast<std::size_t>(pid)].push_back({
                                make_clip_vert_raw(pp, a.gx, a.gy, a.w, zb, a.u, a.tv, 255, 255, 255, 255),
                                make_clip_vert_raw(pp, b.gx, b.gy, b.w, zb, b.u, b.tv, 255, 255, 255, 255),
                                make_clip_vert_raw(pp, c.gx, c.gy, c.w, zb, c.u, c.tv, 255, 255, 255, 255),
                            });
                        } else {
                            rd::i32 d = static_cast<rd::i32>(depth_sum) >> 4;
                            if (op == 23) d -= 80;
                            if (material >= 100) d -= 92;
                            constexpr float kBlendBias = 0.00025f;
                            impl_->push_blend_tri(
                                d, DrawState::tex_blend, pid,
                                make_clip_vert_raw(pp, a.gx, a.gy, a.w, kBlendBias, a.u, a.tv, 255, 255, 255, 255),
                                make_clip_vert_raw(pp, b.gx, b.gy, b.w, kBlendBias, b.u, b.tv, 255, 255, 255, 255),
                                make_clip_vert_raw(pp, c.gx, c.gy, c.w, kBlendBias, c.u, c.tv, 255, 255, 255, 255));
                        }
                    }
                }
            }

            // Fallback dynamic stitch triangles only when not baked into static_vbo.
            if (!has_stitch_slices) {
                const auto st_range = impl_->seam_stitcher.range_for_object(obj_idx);
                if (st_range.count > 0) {
                    const auto& st_tris = impl_->seam_stitcher.triangles();
                    const rd::u8* mesh_base = obj.binding.mesh.data();
                    const std::size_t mesh_size = obj.binding.mesh.size();
                    for (rd::u32 si = 0; si < st_range.count; ++si) {
                        const auto& st = st_tris[static_cast<std::size_t>(st_range.first + si)];
                        if (static_cast<std::size_t>(st.src_uv_byte_offset) + 28u > mesh_size) continue;
                        const rd::u8* uvp = mesh_base + st.src_uv_byte_offset;
                        rd::i32 uv[6]{};
                        rd::u32 page_offset = 0;
                        std::memcpy(uv, uvp, 24);
                        std::memcpy(&page_offset, uvp + 24, 4);

                        FastVert spv[3]{};
                        for (int k = 0; k < 3; ++k) {
                            const float wx = static_cast<float>(st.world_pos[k][0] - basis.cam_pos[0]);
                            const float wy = static_cast<float>(st.world_pos[k][1] - basis.cam_pos[1]);
                            const float wz = static_cast<float>(st.world_pos[k][2] - basis.cam_pos[2]);
                            const float xc = vm0 * wx + vm1 * wy + vm2 * wz;
                            const float yc = vm3 * wx + vm4 * wy + vm5 * wz;
                            const float zc = vm6 * wx + vm7 * wy + vm8 * wz;
                            const float wv = f_depth_bias + zc;
                            const float dl = std::max(f_min_depth, f_min_depth + 4.0f * zc);
                            spv[k] = FastVert{xc, yc, wv, dl};
                        }
                        const float depth_sum = spv[0].depth_lisa + spv[1].depth_lisa + spv[2].depth_lisa;
                        if (depth_sum <= 600.0f) continue;
                        if (spv[0].w <= f_near_w && spv[1].w <= f_near_w && spv[2].w <= f_near_w) continue;
                        if (!is_front_facing_f32(pp.mirrored, spv[0], spv[1], spv[2])) continue;

                        const rd::u8 ea = st.edge_vi[0], eb = st.edge_vi[1], ec = st.edge_vi[2];
                        const float ua = uv[2 * ea] * (1.0f / 256.0f), va = uv[2 * ea + 1] * (1.0f / 256.0f);
                        const float ub = uv[2 * eb] * (1.0f / 256.0f), vb = uv[2 * eb + 1] * (1.0f / 256.0f);
                        const float uc = uv[2 * ec] * (1.0f / 256.0f), vc = uv[2 * ec + 1] * (1.0f / 256.0f);
                        float su[3]{}, sv[3]{};
                        for (int k = 0; k < 3; ++k) {
                            const float t = st.uv_t[k];
                            su[k] = (ua + (ub - ua) * t) + (uc - (ua + (ub - ua) * t)) * 0.02f;
                            sv[k] = (va + (vb - va) * t) + (vc - (va + (vb - va) * t)) * 0.02f;
                        }
                        ClipPolyVert clipped[8];
                        bool was_clipped = false;
                        const int n_out = clip_tri_frustum(
                            pp, spv[0], su[0], sv[0], spv[1], su[1], sv[1], spv[2], su[2], sv[2],
                            f_near_w, clipped, was_clipped);
                        if (n_out < 3) continue;
                        if (was_clipped) frame_clipped_tris += static_cast<rd::u32>(n_out - 2);
                        const rd::i32 pid = impl_->get_or_upload_page(lisa.textures, sheet_idx, page_offset, 0u);
                        if (pid < 0) continue;
                        constexpr float kStitchBias = -0.00008f;
                        auto& bin = impl_->opaque_bins[static_cast<std::size_t>(pid)];
                        for (int ci = 1; ci + 1 < n_out; ++ci) {
                            const auto& a = clipped[0];
                            const auto& b = clipped[ci];
                            const auto& c = clipped[ci + 1];
                            bin.push_back({
                                make_clip_vert_raw(pp, a.gx, a.gy, a.w, kStitchBias, a.u, a.tv, 255, 255, 255, 255),
                                make_clip_vert_raw(pp, b.gx, b.gy, b.w, kStitchBias, b.u, b.tv, 255, 255, 255, 255),
                                make_clip_vert_raw(pp, c.gx, c.gy, c.w, kStitchBias, c.u, c.tv, 255, 255, 255, 255),
                            });
                        }
                    }
                }
            }
        }

        pass.static_opaque_end = static_cast<rd::u32>(impl_->static_draws_opaque.size());
        pass.static_cutout_end = static_cast<rd::u32>(impl_->static_draws_cutout.size());
        pass.static_blend_end = static_cast<rd::u32>(impl_->static_draws_blend.size());

        sort_static(impl_->static_draws_opaque, pass.static_opaque_begin, pass.static_opaque_end);
        sort_static(impl_->static_draws_cutout, pass.static_cutout_begin, pass.static_cutout_end);
        std::sort(impl_->static_draws_blend.begin() + pass.static_blend_begin,
                  impl_->static_draws_blend.begin() + pass.static_blend_end,
                  [](const StaticDrawCmd& a, const StaticDrawCmd& b) {
                      if (a.zb_bucket != b.zb_bucket) return a.zb_bucket < b.zb_bucket;
                      if (a.depth_zc != b.depth_zc) return a.depth_zc > b.depth_zc; // far-to-near
                      if (a.state != b.state) return a.state < b.state;
                      return a.page_id < b.page_id;
                  });

        pass.dyn_opaque_begin = static_cast<rd::u32>(impl_->dyn_batches.size());
        impl_->emit_bin_batch(vbo_dst, vert_count, DrawState::solid_opaque, -1, impl_->solid_opaque_tris);
        for (std::size_t p = 0; p < impl_->opaque_bins.size(); ++p) {
            impl_->emit_bin_batch(vbo_dst, vert_count, DrawState::tex_opaque,
                                  static_cast<rd::i32>(p), impl_->opaque_bins[p]);
        }
        pass.dyn_opaque_end = static_cast<rd::u32>(impl_->dyn_batches.size());

        pass.dyn_cutout_begin = static_cast<rd::u32>(impl_->dyn_batches.size());
        for (std::size_t p = 0; p < impl_->cutout_bins.size(); ++p) {
            impl_->emit_bin_batch(vbo_dst, vert_count, DrawState::tex_cutout,
                                  static_cast<rd::i32>(p), impl_->cutout_bins[p]);
        }
        pass.dyn_cutout_end = static_cast<rd::u32>(impl_->dyn_batches.size());

        pass.dyn_blend_begin = static_cast<rd::u32>(impl_->dyn_batches.size());
        frame_dyn_blend_tris += static_cast<rd::u32>(impl_->blend_items.size());
        frame_line_blend_tris += static_cast<rd::u32>(impl_->line_blend_tris.size());
        if (!impl_->blend_items.empty()) {
            for (rd::i32 b = impl_->max_blend_b; b >= impl_->min_blend_b; --b) {
                rd::i32 idx = impl_->blend_heads[b];
                if (idx < 0) continue;
                impl_->blend_heads[b] = -1;
                for (; idx >= 0; idx = impl_->blend_items[idx].next) {
                    const auto& item = impl_->blend_items[idx];
                    impl_->emit_dyn_tri(vbo_dst, vert_count, item.state, item.page_id,
                                        item.v0, item.v1, item.v2);
                }
            }
        }
        for (std::size_t p = 0; p < impl_->particle_blend_bins.size(); ++p) {
            if (impl_->particle_blend_bins[p].empty()) continue;
            frame_dyn_blend_tris += static_cast<rd::u32>(impl_->particle_blend_bins[p].size() * 2u);
            impl_->emit_quad_bin_batch(vbo_dst, vert_count, DrawState::tex_blend,
                                       static_cast<rd::i32>(p), impl_->particle_blend_bins[p]);
        }
        impl_->emit_bin_batch(vbo_dst, vert_count, DrawState::solid_blend, -1, impl_->line_blend_tris);
        if (impl_->weather_tex_pid >= 0 && !impl_->weather_tex_blend_tris.empty()) {
            frame_line_blend_tris += static_cast<rd::u32>(impl_->weather_tex_blend_tris.size());
            impl_->emit_bin_batch(vbo_dst, vert_count, DrawState::tex_blend,
                                  impl_->weather_tex_pid, impl_->weather_tex_blend_tris);
        }
        pass.dyn_blend_end = static_cast<rd::u32>(impl_->dyn_batches.size());

        impl_->passes.push_back(pass);
    }

    // Phase 3: Native PICA200 HUD + feathered circular wipe + rounded corners.
    if (draw_hud) {
        const float cw = static_cast<float>(canvas_w);
        const float ch = static_cast<float>(kCanvasH);
        impl_->hud_vp_px = 0;
        impl_->hud_vp_py = static_cast<::u32>(400 - (canvas_x + canvas_w));
        impl_->hud_vp_pw = static_cast<::u32>(kCanvasH);
        impl_->hud_vp_ph = static_cast<::u32>(canvas_w);

        const int tier = impl_->hud_tier;
        const auto& h = rd_hud_layouts[tier];
        const auto* coords = h.coordinates;
        const auto& inst = w.instruments[tier];
        const auto& sys = ctx.fonts.system_fonts;
        const std::array<rd::i32, 9> hud_fonts = {
            inst[0], inst[1], inst[2], sys[0], sys[1], sys[4], sys[3], sys[6], sys[7],
        };

        const float sx_scale = cw / 320.0f;
        const float sy_scale = ch / 200.0f;
        const bool show_hud = w.replay.ghost.records.empty() && w.results.page == 0;
        for (int vi_idx = 0; show_hud && vi_idx < view_count; ++vi_idx) {
            if (static_cast<std::size_t>(vi_idx) >= w.racers.size() ||
                static_cast<std::size_t>(vi_idx) >= w.cameras.size() ||
                static_cast<std::size_t>(vi_idx) >= w.physics.size()) {
                continue;
            }
            const auto& r = w.racers[static_cast<std::size_t>(vi_idx)];
            if (r.has_quit_or_finished && w.timing.finish > 120.0) continue;

            const auto& vr = view_rects[static_cast<std::size_t>(vi_idx)];
            float vp_sx, vp_sy;
            if (tier > 0) {
                // Tier 1 (normal_panel): crisp 1:1 native 3DS pixels in single-player (400x240 Hor+ or 320x240 4:3);
                // uniformly shrink in split-screen so left/right elements fit inside half-width viewports.
                vp_sx = split ? (static_cast<float>(vr.lw) / 320.0f) : 1.0f;
                vp_sy = vp_sx;
            } else {
                vp_sy = static_cast<float>(vr.lh) / 200.0f;
                vp_sx = wide_aspect ? vp_sy : (static_cast<float>(vr.lw) / 320.0f);
            }
            const float hud_w_f = static_cast<float>(vr.lw) / vp_sx;
            const float hud_h_f = static_cast<float>(vr.lh) / vp_sy;
            const int hud_w = static_cast<int>(std::lround(hud_w_f));
            const int hud_h = static_cast<int>(std::lround(hud_h_f));
            const float vp_ox = static_cast<float>(vr.lx - canvas_x);
            const float vp_oy = static_cast<float>(vr.ly);
            const bool swap_bottom = hud_on_bottom && !split;

            // Target viewport for swappable HUD instruments/readouts (bottom right pane 52..320 x 0..240 when swapped).
            const float inst_cw = swap_bottom ? 320.0f : cw;
            const float inst_ch = swap_bottom ? 240.0f : ch;
            const float inst_sx = swap_bottom ? (tier > 0 ? 1.0f : (268.0f / 320.0f)) : vp_sx;
            const float inst_sy = swap_bottom ? (tier > 0 ? 1.0f : (240.0f / 200.0f)) : vp_sy;
            const float inst_ox = swap_bottom ? 52.0f : vp_ox;
            const float inst_oy = swap_bottom ? 0.0f : vp_oy;
            const int inst_hud_w = swap_bottom ? (tier > 0 ? 268 : 320) : hud_w;
            const int inst_hud_h = swap_bottom ? (tier > 0 ? 240 : 200) : hud_h;
            std::vector<HudBatch>* inst_dst =
                swap_bottom ? &impl_->bottom_hud_batches : &impl_->hud_batches;

            auto emit_rect_target = [&](std::vector<HudBatch>* dst,
                                        float t_cw, float t_ch, float t_ox, float t_oy, float t_sx, float t_sy,
                                        HudTexEntry& tex, int rx, int ry, int rw, int rh, float dx, float dy) {
                if (!tex.tex.data || tex.tw == 0 || tex.th == 0 || rw <= 0 || rh <= 0) return;
                const float inv_tw = 1.0f / static_cast<float>(tex.tw);
                const float inv_th = 1.0f / static_cast<float>(tex.th);
                impl_->emit_hud_quad(vbo_dst, vert_count, &tex.tex, t_cw, t_ch,
                                     t_ox + dx * t_sx, t_oy + dy * t_sy,
                                     t_ox + (dx + static_cast<float>(rw)) * t_sx,
                                     t_oy + (dy + static_cast<float>(rh)) * t_sy,
                                     static_cast<float>(rx) * inv_tw,
                                     static_cast<float>(ry) * inv_th,
                                     static_cast<float>(rx + rw) * inv_tw,
                                     static_cast<float>(ry + rh) * inv_th,
                                     1.0f, 1.0f, 1.0f, 1.0f, dst);
            };
            auto emit_rect_vp = [&](HudTexEntry& tex, int rx, int ry, int rw, int rh, float dx, float dy) {
                emit_rect_target(&impl_->hud_batches, cw, ch, vp_ox, vp_oy, vp_sx, vp_sy,
                                 tex, rx, ry, rw, rh, dx, dy);
            };
            auto emit_panel_rect_inst = [&](int rect_idx, float dx, float dy) {
                const auto* rc = h.rectangles + 4 * rect_idx;
                emit_rect_target(inst_dst, inst_cw, inst_ch, inst_ox, inst_oy, inst_sx, inst_sy,
                                 impl_->hud_panel_tex, rc[0], rc[1], rc[2], rc[3], dx, dy);
            };
            auto emit_text_target = [&](std::vector<HudBatch>* dst,
                                        float t_cw, float t_ch, float t_ox, float t_oy, float t_sx, float t_sy,
                                        const char* txt, rd::i32 fid, int lx, int ly, int align) {
                if (!txt || !txt[0] || fid < 0 || static_cast<std::size_t>(fid) >= ctx.fonts.fonts.size()) return;
                struct VpTextCtx {
                    Impl* self;
                    PicaDynVert* vbo;
                    std::size_t* vc;
                    const rd::gfx::SpriteAtlas* spr;
                    std::vector<HudBatch>* dst;
                    float cw, ch, vp_ox, vp_oy, vp_sx, vp_sy;
                } tc{impl_.get(), vbo_dst, &vert_count, &ctx.sprites, dst,
                     t_cw, t_ch, t_ox, t_oy, t_sx, t_sy};
                auto* slots = const_cast<RdFontSlot*>(ctx.fonts.fonts.data());
                const int saved = slots[fid].alignment;
                slots[fid].alignment = align;
                rd_font_draw(
                    slots, fid, txt, std::strlen(txt), lx, ly, &tc,
                    [](void* ptr, uint32_t glyph, int32_t gx, int32_t gy) {
                        auto* t = static_cast<VpTextCtx*>(ptr);
                        const auto* rec = t->spr->get_handle(glyph);
                        if (!rec || rec->image_id == 0) return;
                        const auto img = t->spr->get_image(rec->image_id);
                        if (img.width <= 0 || img.height <= 0) return;
                        HudTexEntry* tex = t->self->get_or_upload_hud_sprite_tex(img, nullptr, false);
                        if (!tex || !tex->tex.data) return;
                        const float x0 = static_cast<float>(gx - rec->origin_x) * (1.0f / 256.0f);
                        const float y0 = static_cast<float>(gy - rec->origin_y) * (1.0f / 256.0f);
                        const float u0 = img.atlas_page ? static_cast<float>(img.atlas_u) / 256.0f : 0.0f;
                        const float v0 = img.atlas_page ? static_cast<float>(img.atlas_v) / 256.0f : 0.0f;
                        const float u1 = u0 + static_cast<float>(img.width) / static_cast<float>(tex->tw);
                        const float v1 = v0 + static_cast<float>(img.height) / static_cast<float>(tex->th);
                        t->self->emit_hud_quad(
                            t->vbo, *t->vc, &tex->tex, t->cw, t->ch,
                            t->vp_ox + x0 * t->vp_sx, t->vp_oy + y0 * t->vp_sy,
                            t->vp_ox + (x0 + img.width) * t->vp_sx,
                            t->vp_oy + (y0 + img.height) * t->vp_sy,
                            u0, v0, u1, v1, 1.0f, 1.0f, 1.0f, 1.0f, t->dst);
                    });
                slots[fid].alignment = saved;
            };
            auto emit_text_vp = [&](const char* txt, rd::i32 fid, int lx, int ly, int align) {
                emit_text_target(&impl_->hud_batches, cw, ch, vp_ox, vp_oy, vp_sx, vp_sy,
                                 txt, fid, lx, ly, align);
            };
            auto emit_text_inst = [&](const char* txt, rd::i32 fid, int lx, int ly, int align) {
                emit_text_target(inst_dst, inst_cw, inst_ch, inst_ox, inst_oy, inst_sx, inst_sy,
                                 txt, fid, lx, ly, align);
            };
            auto inst_to_x = [&](float lx) { return inst_ox + lx * inst_sx; };
            auto inst_to_y = [&](float ly) { return inst_oy + ly * inst_sy; };

            rd::u32 local_seed = w.ai_random;
            const auto bounds = rd_hud_bounds(0, 0, hud_w, hud_h,
                                              w.cameras[static_cast<std::size_t>(vi_idx)].height_offset,
                                              ctx.platform.race_paused, &local_seed);
            rd::u32 inst_seed = w.ai_random;
            const auto inst_bounds = swap_bottom
                ? rd_hud_bounds(0, 0, inst_hud_w, inst_hud_h,
                                w.cameras[static_cast<std::size_t>(vi_idx)].height_offset,
                                ctx.platform.race_paused, &inst_seed)
                : bounds;

            // Readouts (lap/time/pos/splits).
            const RdHudTimes times{r.completed_laps, r.current_standing_rank, r.has_quit_or_finished,
                                   r.finish_position, r.race_time_snapshot, r.lap_elapsed,
                                   {r.splits[0], r.splits[1], r.splits[2]}};
            RdHudReadout draws[8]{};
            const rd::i32 rcount = rd_hud_readouts(
                draws, &times, tier, inst_bounds.left, inst_bounds.top, inst_bounds.bottom,
                w.settings.game_mode, static_cast<int>(w.racers.size()),
                w.replay.opponent_pose() != nullptr, w.pursuit.remaining, w.timing.countdown);
            for (rd::i32 i = 0; i < rcount; ++i) {
                const auto& d = draws[i];
                if (d.handle < 3) {
                    emit_panel_rect_inst(d.handle, static_cast<float>(d.x), static_cast<float>(d.y));
                } else {
                    emit_text_inst(d.label, hud_fonts[d.handle >= 23 ? 1 : 0], d.x, d.y, 0);
                }
            }

            // Speedometer dial background.
            emit_panel_rect_inst(3, static_cast<float>(inst_bounds.dial_right + coords[5]),
                                 static_cast<float>(inst_bounds.dial_bottom + coords[6]));

            // Vector tachometer needle (interpolated on smooth frames).
            {
                const double local_angle =
                    use_interp ? interp->interpolated_needle(static_cast<std::size_t>(vi_idx), alpha)
                               : r.needle_angle;
                const double angle = std::min(local_angle, 270.0);
                constexpr double kDegToRad = 0.017453292519943334;
                const double cx_n = static_cast<double>(inst_bounds.dial_right + coords[9]);
                const double cy_n = static_cast<double>(inst_bounds.dial_bottom + coords[10]);
                const double r1 = static_cast<double>(coords[11]);
                const double r2 = static_cast<double>(coords[12]);
                const double a1 = (angle + 180.0) * kDegToRad;
                const double a2 = (angle + 90.0) * kDegToRad;
                const double a3 = angle * kDegToRad;
                const auto& ne = impl_->pan_blend[196];
                impl_->emit_hud_tri(
                    vbo_dst, vert_count, nullptr,
                    make_hud_vert(inst_cw, inst_ch, inst_to_x(static_cast<float>(std::cos(a1) * r1 + cx_n)),
                                  inst_to_y(static_cast<float>(std::sin(a1) * r1 + cy_n)),
                                  0, 0, ne.add_r, ne.add_g, ne.add_b, ne.mul),
                    make_hud_vert(inst_cw, inst_ch, inst_to_x(static_cast<float>(std::cos(a2) * r2 + cx_n)),
                                  inst_to_y(static_cast<float>(std::sin(a2) * r2 + cy_n)),
                                  0, 0, ne.add_r, ne.add_g, ne.add_b, ne.mul),
                    make_hud_vert(inst_cw, inst_ch, inst_to_x(static_cast<float>(std::cos(a3) * r1 + cx_n)),
                                  inst_to_y(static_cast<float>(std::sin(a3) * r1 + cy_n)),
                                  0, 0, ne.add_r, ne.add_g, ne.add_b, ne.mul),
                    inst_dst);
            }

            // Dial hub + speed digits + gear.
            emit_panel_rect_inst(26, static_cast<float>(inst_bounds.dial_right + coords[7]),
                                 static_cast<float>(inst_bounds.dial_bottom + coords[8]));
            const auto spd_str = rd::RacerState::speed_text(w.physics[static_cast<std::size_t>(vi_idx)].speed);
            emit_text_inst(spd_str.c_str(), hud_fonts[2], inst_hud_w + h.text[6], inst_hud_h + h.text[7], 0);
            const rd::i32 gear = static_cast<rd::i32>(r.gear_frame);
            if (gear >= 0 && gear <= 8) {
                emit_panel_rect_inst(4 + gear, static_cast<float>(inst_bounds.right + coords[3]),
                                     static_cast<float>(inst_bounds.bottom + coords[4]));
            }

            // 2-triangle vector turbo bar.
            {
                uint32_t bar_packets[24]{};
                rd_hud_bar(bar_packets, coords, tier, inst_bounds.right, inst_bounds.bottom, r.turbo_charge);
                for (int bi = 0; bi < 2; ++bi) {
                    const uint32_t* pkt = bar_packets + 12 * bi;
                    const auto& be = impl_->pan_blend[pkt[10] & 255u];
                    impl_->emit_hud_tri(
                        vbo_dst, vert_count, nullptr,
                        make_hud_vert(inst_cw, inst_ch, inst_to_x(static_cast<rd::i32>(pkt[1]) / 256.0f),
                                      inst_to_y(static_cast<rd::i32>(pkt[2]) / 256.0f),
                                      0, 0, be.add_r, be.add_g, be.add_b, be.mul),
                        make_hud_vert(inst_cw, inst_ch, inst_to_x(static_cast<rd::i32>(pkt[4]) / 256.0f),
                                      inst_to_y(static_cast<rd::i32>(pkt[5]) / 256.0f),
                                      0, 0, be.add_r, be.add_g, be.add_b, be.mul),
                        make_hud_vert(inst_cw, inst_ch, inst_to_x(static_cast<rd::i32>(pkt[7]) / 256.0f),
                                      inst_to_y(static_cast<rd::i32>(pkt[8]) / 256.0f),
                                      0, 0, be.add_r, be.add_g, be.add_b, be.mul),
                        inst_dst);
                }
            }

            // Boost bezel + icon.
            emit_panel_rect_inst(27, static_cast<float>(inst_bounds.right + coords[13]),
                                 static_cast<float>(inst_bounds.bottom + coords[14]));
            if (r.turbo_icon == 0 || r.turbo_icon == 1) {
                emit_panel_rect_inst(28 + r.turbo_icon, static_cast<float>(inst_bounds.right + coords[15]),
                                     static_cast<float>(inst_bounds.bottom + coords[16]));
            }

            // Road sign (always stays on the top screen).
            if (r.sign_tile >= 0 && r.sign_tile < 16 && impl_->hud_signs_tex.tex.data) {
                const rd::i32* srect = h.rectangles + 136;
                emit_rect_vp(impl_->hud_signs_tex,
                             srect[0] + (r.sign_tile % 4) * srect[2],
                             srect[1] + (r.sign_tile / 4) * srect[3],
                             srect[2], srect[3],
                             hud_w_f * 0.5f - static_cast<float>(srect[2]) * 0.5f,
                             static_cast<float>(bounds.top + coords[27]));
            }

            // Pursuit mode bar (swaps to bottom pane with instruments when Swap UI is active).
            if (w.settings.game_mode == 3 && w.raster.result_sprites && w.racers.size() <= 8) {
                RdProgressCar cars[8]{};
                for (std::size_t i = 0; i < w.racers.size(); ++i) {
                    const auto& car = w.racers[i];
                    cars[i] = {static_cast<int>(w.players[i].car_model_id), car.road_section_index,
                               car.current_standing_rank, car.has_quit_or_finished,
                               car.finish_position, car.elimination_frame};
                }
                RdProgressDraw pdraws[18]{};
                const int pcount = rd_progress_draw(&w.raster.progress, cars,
                                                    static_cast<int>(w.racers.size()),
                                                    vi_idx, 0, 0, 0,
                                                    static_cast<int>(w.track.splines.size()),
                                                    w.timing.elapsed, pdraws);
                for (int i = 0; i < pcount; ++i) {
                    impl_->emit_hud_sprite(vbo_dst, vert_count, *w.raster.result_sprites,
                                           pdraws[i].sprite, inst_cw, inst_ch, inst_sx, inst_sy,
                                           pdraws[i].x + static_cast<rd::i32>(inst_ox * 256.0f / inst_sx),
                                           pdraws[i].y + static_cast<rd::i32>(inst_oy * 256.0f / inst_sy),
                                           1.0f, inst_dst);
                }
            }

            // Start countdown lights.
            if (r.start_panel >= 0 && r.start_panel < 4 && impl_->hud_start_tex.tex.data) {
                const rd::i32* srect = h.rectangles + 132;
                emit_rect_vp(impl_->hud_start_tex, 0, r.start_panel * srect[3], srect[2], srect[3],
                             hud_w_f * 0.5f - static_cast<float>(coords[24]) * 0.5f,
                             static_cast<float>(bounds.top + coords[25]));
            }

            // Finish panel.
            if (w.raster.result_sprites) {
                RdFinishHud local_fh = w.finish_hud;
                const auto finish = rd_finish_draw(&local_fh, vi_idx, w.settings.game_mode,
                                                   static_cast<int>(w.racers.size()),
                                                   r.finish_position, r.has_quit_or_finished,
                                                   w.timing.finish, 0, hud_w,
                                                   bounds.top, bounds.bottom, &local_seed);
                if (finish.place >= 1 && finish.place <= 3) {
                    impl_->emit_hud_sprite(vbo_dst, vert_count, *w.raster.result_sprites,
                                           w.raster.finish_panels[finish.place - 1],
                                           cw, ch, vp_sx, vp_sy,
                                           finish.x + static_cast<rd::i32>(vp_ox * 256.0f / vp_sx),
                                           finish.y + static_cast<rd::i32>(vp_oy * 256.0f / vp_sy),
                                           finish.scale > 0.0f ? finish.scale : 1.0f);
                }
            }

            // Centered race notifications.
            {
                const int nlayout = (tier > 0) ? 7 : 6;
                const RdNoticeView nviews[2] = {{0, hud_w, hud_h}, {0, hud_w, hud_h}};
                RdRaceTextPosition npos[5]{};
                rd_notice_draw(w.notifications.data(), nviews, hud_w, nlayout, npos);
                for (std::size_t i = 0; i < w.notifications.size(); ++i) {
                    if (!npos[i].visible) continue;
                    emit_text_vp(w.notifications[i].text, hud_fonts[nlayout + 1], npos[i].x, npos[i].y, 1);
                }
            }
        }

        // 60 FPS feathered elliptical/circular iris wipe.
        const double cd = use_interp ? interp->interpolated_countdown(alpha) : w.timing.countdown;
        if (cd >= 0.0 && cd < 100.0) {
            impl_->emit_hud_wipe(vbo_dst, vert_count, cw, ch, static_cast<float>(cd));
        }

        // Rounded screen corners (when single-screen or merged view).
        const bool border = (!w.settings.screen_size || w.results.page) &&
                            (!w.settings.game_splitscreen || w.timing.merged_view);
        if (border) {
            const float corner_sx = wide_aspect ? sy_scale : sx_scale;
            const float corner_w_f = cw / corner_sx;
            for (int ci = 0; ci < 4; ++ci) {
                const auto handle = ctx.menu_graphics.corners[ci];
                const auto* rec = ctx.sprites.get_handle(handle);
                if (!rec || rec->image_id == 0) continue;
                const auto img = ctx.sprites.get_image(rec->image_id);
                const float lx = (ci & 1) ? (corner_w_f - static_cast<float>(img.width)) : 0.0f;
                const float ly = (ci & 2) ? (200.0f - static_cast<float>(img.height)) : 0.0f;
                impl_->emit_hud_sprite(vbo_dst, vert_count, ctx.sprites, handle,
                                       cw, ch, corner_sx, sy_scale,
                                       static_cast<rd::i32>(lx * 256.0f),
                                       static_cast<rd::i32>(ly * 256.0f), 1.0f);
            }
        }

        if (w.results_fading()) {
            const double fade = use_interp ? interp->interpolated_results_fade(alpha)
                                           : static_cast<double>(w.results.fade);
            impl_->emit_hud_wipe(vbo_dst, vert_count, cw, ch, static_cast<float>(fade));
        }

        impl_->has_hud_pass = !impl_->hud_batches.empty();
        impl_->has_bottom_hud_pass = !impl_->bottom_hud_batches.empty();
    }

    if (vert_count > 0) {
        const std::size_t raw_bytes = vert_count * sizeof(PicaDynVert);
        const std::size_t flush_bytes =
            std::min<std::size_t>((raw_bytes + 31u) & ~std::size_t{31u},
                                  kMaxDynVerts * sizeof(PicaDynVert));
        GSPGPU_FlushDataCache(vbo_dst, static_cast<::u32>(flush_bytes));
    }

    const ::u64 t1 = svcGetSystemTick();
    impl_->stats.triangles = static_tri_count + static_cast<rd::u32>(vert_count / 3u);
    impl_->stats.batches = static_cast<rd::u32>(
        impl_->static_draws_opaque.size() + impl_->static_draws_cutout.size() +
        impl_->static_draws_blend.size() + impl_->dyn_batches.size() + impl_->hud_batches.size());
    impl_->stats.cached_pages = static_cast<rd::u32>(impl_->pages.size());
    impl_->stats.vram_pages = impl_->vram_page_count;
    impl_->stats.baked_verts = static_cast<rd::u32>(impl_->static_vert_count);
    impl_->stats.op_mask = frame_op_mask;
    impl_->stats.state_mask = 0;
    impl_->stats.clipped_tris = frame_clipped_tris;
    impl_->stats.candidates = frame_candidates;
    impl_->stats.dyn_blend_tris = frame_dyn_blend_tris;
    impl_->stats.line_blend_tris = frame_line_blend_tris;
    impl_->stats.nonfinite_verts = 0;
    impl_->stats.min_w = 1.0f;
    impl_->stats.max_abs_ndc = 1.0f;
    impl_->stats.min_z_ndc = -1.0f;
    impl_->stats.max_z_ndc = 0.0f;
    impl_->stats.max_abs_uv = 1.0f;
    impl_->stats.cpu_build_ms =
        static_cast<double>(t1 - t0) * 1000.0 / static_cast<double>(SYSCLOCK_ARM11);
    return true;
}

void CtrRaceRendererPica::commit_gpu_uploads(bool linear_filter) {
    if (!impl_ || !impl_->initialized) return;
    impl_->update_filter_all(linear_filter);
    if (impl_->rain_upload_pending && impl_->static_vbo && !impl_->pending_rain_verts.empty()) {
        const std::size_t bytes = impl_->pending_rain_verts.size() * sizeof(PicaStaticVert);
        std::memcpy(impl_->static_vbo + impl_->rain_vbo_base,
                    impl_->pending_rain_verts.data(), bytes);
        const std::size_t byte_off = static_cast<std::size_t>(impl_->rain_vbo_base) * sizeof(PicaStaticVert);
        const std::size_t byte_end = byte_off + bytes;
        const std::size_t aligned_off = byte_off & ~std::size_t{31u};
        const std::size_t max_bytes = kMaxStaticVerts * sizeof(PicaStaticVert);
        const std::size_t aligned_end = std::min<std::size_t>((byte_end + 31u) & ~std::size_t{31u}, max_bytes);
        if (aligned_end > aligned_off) {
            GSPGPU_FlushDataCache(reinterpret_cast<rd::u8*>(impl_->static_vbo) + aligned_off,
                                  static_cast<::u32>(aligned_end - aligned_off));
        }
        impl_->rain_upload_pending = false;
    }
    if (impl_->pending_skids.empty() || !impl_->static_vbo) {
        impl_->pending_skids.clear();
        return;
    }
    const std::size_t cap = impl_->skid_ring_cap;
    std::size_t flush_a_start = cap, flush_a_end = 0;
    std::size_t flush_b_start = cap, flush_b_end = 0;
    for (const auto& patch : impl_->pending_skids) {
        if (patch.slot >= cap) continue;
        std::memcpy(impl_->static_vbo + impl_->skid_vbo_base + patch.slot * 12u,
                    patch.verts.data(), sizeof(patch.verts));
        if (flush_a_start == cap) {
            flush_a_start = patch.slot;
            flush_a_end = patch.slot + 1;
        } else if (patch.slot == flush_a_end) {
            flush_a_end = patch.slot + 1;
        } else if (flush_b_start == cap) {
            flush_b_start = patch.slot;
            flush_b_end = patch.slot + 1;
        } else {
            flush_b_end = patch.slot + 1;
        }
    }
    auto flush_slots = [&](std::size_t s0, std::size_t s1) {
        if (s0 >= s1) return;
        const std::size_t byte_off = (static_cast<std::size_t>(impl_->skid_vbo_base) + s0 * 12u) * sizeof(PicaStaticVert);
        const std::size_t byte_end = (static_cast<std::size_t>(impl_->skid_vbo_base) + s1 * 12u) * sizeof(PicaStaticVert);
        const std::size_t aligned_off = byte_off & ~std::size_t{31u};
        const std::size_t max_bytes = kMaxStaticVerts * sizeof(PicaStaticVert);
        const std::size_t aligned_end = std::min<std::size_t>((byte_end + 31u) & ~std::size_t{31u}, max_bytes);
        if (aligned_end > aligned_off) {
            GSPGPU_FlushDataCache(reinterpret_cast<rd::u8*>(impl_->static_vbo) + aligned_off,
                                  static_cast<::u32>(aligned_end - aligned_off));
        }
    };
    flush_slots(flush_a_start, flush_a_end);
    flush_slots(flush_b_start, flush_b_end);
    impl_->pending_skids.clear();
}

void CtrRaceRendererPica::draw_prepared(float eye_slider, bool flip_vbo) {
    if (!impl_->initialized || impl_->passes.empty()) return;

    constexpr float kRaceMaxParallaxNdc = 0.032f;
    const float stereo_x = -eye_slider * kRaceMaxParallaxNdc;
    const float stereo_y = +eye_slider * kRaceMaxParallaxNdc * impl_->stereo_focus_w;

    C3D_BindProgram(&impl_->program);
    C3D_SetAttrInfo(&impl_->dyn_attr_info);
    // Scale tintClr by 1/255 so GPU_UNSIGNED_BYTE vertex colors normalize with zero extra shader ops.
    C3D_FVUnifSet(GPU_VERTEX_SHADER, impl_->uLoc_tintClr,
                  impl_->fade_r * kInv255, impl_->fade_g * kInv255,
                  impl_->fade_b * kInv255, kInv255);
    C3D_FVUnifSet(GPU_VERTEX_SHADER, impl_->uLoc_zBias, 0.0f, 0.0f, 0.0f, 0.0f);
    C3D_FVUnifSet(GPU_VERTEX_SHADER, impl_->uLoc_stereo, stereo_x, stereo_y, 0.0f, 0.0f);
    set_identity_mvp(impl_->uLoc_mvp);

    for (int stage = 1; stage < 6; ++stage) {
        C3D_TexEnvInit(C3D_GetTexEnv(stage));
    }

    int cur_texenv = -1; // 0 = replace, 1 = modulate
    int cur_depth = -1;  // 0 = greater_color (sky), 1 = greater_all, 2 = greater_color_blend
    int cur_alpha = -1;  // 0 = off, 1 = greater 0
    int cur_blend = -1;  // 0 = opaque, 1 = add one/src_alpha

    auto apply_state = [&](DrawState st) {
        int want_texenv = 0, want_depth = 0, want_alpha = 0, want_blend = 0;
        switch (st) {
            case DrawState::sky_solid:
                want_texenv = 0; want_depth = 0; want_alpha = 0; want_blend = 0;
                break;
            case DrawState::solid_opaque:
                want_texenv = 0; want_depth = 1; want_alpha = 0; want_blend = 0;
                break;
            case DrawState::tex_opaque:
                want_texenv = 1; want_depth = 1; want_alpha = 0; want_blend = 0;
                break;
            case DrawState::tex_cutout:
                want_texenv = 1; want_depth = 1; want_alpha = 1; want_blend = 0;
                break;
            case DrawState::solid_blend:
                want_texenv = 0; want_depth = 2; want_alpha = 0; want_blend = 1;
                break;
            case DrawState::tex_blend:
                want_texenv = 1; want_depth = 2; want_alpha = 0; want_blend = 1;
                break;
        }
        if (cur_texenv != want_texenv) {
            C3D_TexEnv* env = C3D_GetTexEnv(0);
            C3D_TexEnvInit(env);
            if (want_texenv == 1) {
                C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
                C3D_TexEnvFunc(env, C3D_Both, GPU_MODULATE);
            } else {
                C3D_TexEnvSrc(env, C3D_Both, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
                C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
            }
            cur_texenv = want_texenv;
        }
        if (cur_depth != want_depth) {
            if (want_depth == 1) {
                C3D_DepthTest(true, GPU_GREATER, GPU_WRITE_ALL);
            } else {
                C3D_DepthTest(true, GPU_GREATER, GPU_WRITE_COLOR);
            }
            cur_depth = want_depth;
        }
        if (cur_alpha != want_alpha) {
            if (want_alpha == 1) {
                C3D_AlphaTest(true, GPU_GREATER, 0);
            } else {
                C3D_AlphaTest(false, GPU_ALWAYS, 0);
            }
            cur_alpha = want_alpha;
        }
        if (cur_blend != want_blend) {
            if (want_blend == 1) {
                C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_SRC_ALPHA, GPU_ZERO, GPU_ONE);
            } else {
                C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
            }
            cur_blend = want_blend;
        }
    };

    bool state_valid = false;
    DrawState cur_state = DrawState::sky_solid;
    rd::i32 cur_page = -2;
    rd::u8 cur_zb = 0xFF;
    rd::i32 cur_mvp = -2; // -1 = identity
    int cur_buf = -1;     // 0 = dyn, 1 = static
    GPU_CULLMODE cur_cull = static_cast<GPU_CULLMODE>(-1);

    auto bind_buf = [&](int which) {
        if (cur_buf == which) return;
        if (which == 1) {
            C3D_SetAttrInfo(&impl_->static_attr_info);
            C3D_SetBufInfo(&impl_->static_buf_info);
        } else {
            C3D_SetAttrInfo(&impl_->dyn_attr_info);
            C3D_SetBufInfo(&impl_->dyn_buf_info[impl_->vbo_idx]);
        }
        cur_buf = which;
    };
    auto bind_cull = [&](GPU_CULLMODE mode) {
        if (cur_cull == mode) return;
        C3D_CullFace(mode);
        cur_cull = mode;
    };
    auto bind_mvp = [&](rd::i32 idx) {
        if (cur_mvp == idx) return;
        if (idx < 0) {
            set_identity_mvp(impl_->uLoc_mvp);
        } else {
            const auto& m = impl_->frame_mvps[static_cast<std::size_t>(idx)];
            for (int r = 0; r < 4; ++r) {
                C3D_FVUnifSet(GPU_VERTEX_SHADER, impl_->uLoc_mvp + r,
                              m.rows[r][0], m.rows[r][1], m.rows[r][2], m.rows[r][3]);
            }
        }
        cur_mvp = idx;
    };
    auto bind_zb = [&](rd::u8 zb) {
        if (cur_zb == zb) return;
        // Shader computes r0.z += zBias.x * r0.w; negate so positive bias moves toward near (-w).
        C3D_FVUnifSet(GPU_VERTEX_SHADER, impl_->uLoc_zBias, -kZbBuckets[zb], 0.0f, 0.0f, 0.0f);
        cur_zb = zb;
    };

    auto draw_static_list = [&](const std::vector<StaticDrawCmd>& list, rd::u32 begin, rd::u32 end) {
        if (begin >= end || !impl_->static_vbo || !impl_->static_ibo) return;
        bind_buf(1);
        for (rd::u32 i = begin; i < end; ++i) {
            const auto& c = list[i];
            if (!state_valid || cur_state != c.state) {
                apply_state(c.state);
                cur_state = c.state;
                state_valid = true;
            }
            if (c.page_id >= 0 && cur_page != c.page_id) {
                C3D_TexBind(0, &impl_->pages[static_cast<std::size_t>(c.page_id)].tex);
                cur_page = c.page_id;
            }
            bind_cull((c.zb_bucket == 4u || c.zb_bucket == 7u)
                          ? GPU_CULL_NONE
                          : (c.mirrored ? GPU_CULL_FRONT_CCW : GPU_CULL_BACK_CCW));
            bind_zb(c.zb_bucket);
            bind_mvp(static_cast<rd::i32>(c.mvp_idx));
            const uint16_t* ibo_base =
                (c.ibo_src == 1u) ? impl_->frame_world_ibo[0]
                                  : ((c.ibo_src == 2u) ? impl_->frame_world_ibo[1] : impl_->static_ibo);
            C3D_DrawElements(GPU_TRIANGLES, static_cast<int>(c.count),
                             C3D_UNSIGNED_SHORT, ibo_base + c.first);
        }
    };

    auto draw_dyn_range = [&](rd::u32 begin, rd::u32 end) {
        if (begin >= end) return;
        bind_buf(0);
        bind_cull(GPU_CULL_NONE);
        bind_zb(0);
        bind_mvp(-1);
        for (rd::u32 i = begin; i < end; ++i) {
            const auto& b = impl_->dyn_batches[i];
            if (b.count == 0) continue;
            if (!state_valid || cur_state != b.state) {
                apply_state(b.state);
                cur_state = b.state;
                state_valid = true;
            }
            if (b.page_id >= 0 && cur_page != b.page_id) {
                C3D_TexBind(0, &impl_->pages[static_cast<std::size_t>(b.page_id)].tex);
                cur_page = b.page_id;
            }
            C3D_DrawArrays(GPU_TRIANGLES, static_cast<int>(b.first), static_cast<int>(b.count));
        }
    };

    // Phase 0: Static Opaque + Dynamic Opaque, then Early-Z rejected Sky/Ground backdrop.
    for (const auto& pass : impl_->passes) {
        C3D_SetViewport(pass.px, pass.py, pass.pw, pass.ph);
        if (pass.scissor) {
            C3D_SetScissor(GPU_SCISSOR_NORMAL, pass.px, pass.py, pass.px + pass.pw, pass.py + pass.ph);
        } else {
            C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
        }
        C3D_FVUnifSet(GPU_VERTEX_SHADER, impl_->uLoc_stereo, stereo_x, stereo_y, 0.0f, 0.0f);
        draw_static_list(impl_->static_draws_opaque, pass.static_opaque_begin, pass.static_opaque_end);
        draw_dyn_range(pass.dyn_opaque_begin, pass.dyn_opaque_end);
        C3D_FVUnifSet(GPU_VERTEX_SHADER, impl_->uLoc_stereo, 0.0f, 0.0f, 0.0f, 0.0f);
        draw_dyn_range(pass.dyn_sky_begin, pass.dyn_sky_end);
    }
    C3D_FVUnifSet(GPU_VERTEX_SHADER, impl_->uLoc_stereo, stereo_x, stereo_y, 0.0f, 0.0f);

    // Phase 1: Cutout (alpha test).
    bool any_cutout = false;
    for (const auto& pass : impl_->passes) {
        if (pass.static_cutout_begin < pass.static_cutout_end || pass.dyn_cutout_begin < pass.dyn_cutout_end) {
            any_cutout = true;
            break;
        }
    }
    if (any_cutout) {
        for (const auto& pass : impl_->passes) {
            if (pass.static_cutout_begin >= pass.static_cutout_end &&
                pass.dyn_cutout_begin >= pass.dyn_cutout_end) {
                continue;
            }
            C3D_SetViewport(pass.px, pass.py, pass.pw, pass.ph);
            if (pass.scissor) {
                C3D_SetScissor(GPU_SCISSOR_NORMAL, pass.px, pass.py, pass.px + pass.pw, pass.py + pass.ph);
            } else {
                C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
            }
            draw_static_list(impl_->static_draws_cutout, pass.static_cutout_begin, pass.static_cutout_end);
            draw_dyn_range(pass.dyn_cutout_begin, pass.dyn_cutout_end);
        }
    }

    // Phase 2: Blended 3D (.SHD / .PAN).
    bool any_blend = false;
    for (const auto& pass : impl_->passes) {
        if (pass.static_blend_begin < pass.static_blend_end ||
            pass.dyn_blend_begin < pass.dyn_blend_end) {
            any_blend = true;
            break;
        }
    }
    if (any_blend) {
        for (const auto& pass : impl_->passes) {
            if (pass.static_blend_begin >= pass.static_blend_end &&
                pass.dyn_blend_begin >= pass.dyn_blend_end) {
                continue;
            }
            C3D_SetViewport(pass.px, pass.py, pass.pw, pass.ph);
            if (pass.scissor) {
                C3D_SetScissor(GPU_SCISSOR_NORMAL, pass.px, pass.py, pass.px + pass.pw, pass.py + pass.ph);
            } else {
                C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
            }
            draw_static_list(impl_->static_draws_blend, pass.static_blend_begin, pass.static_blend_end);
            draw_dyn_range(pass.dyn_blend_begin, pass.dyn_blend_end);
        }
    }

    // Phase 3: Native PICA200 HUD + 60 FPS feathered wipe + rounded screen corners.
    if (impl_->has_hud_pass && !impl_->hud_batches.empty()) {
        C3D_FVUnifSet(GPU_VERTEX_SHADER, impl_->uLoc_stereo, 0.0f, 0.0f, 0.0f, 0.0f);
        C3D_SetViewport(impl_->hud_vp_px, impl_->hud_vp_py, impl_->hud_vp_pw, impl_->hud_vp_ph);
        C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
        bind_buf(0);
        bind_cull(GPU_CULL_NONE);
        bind_zb(0);
        bind_mvp(-1);
        C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
        C3D_AlphaTest(false, GPU_ALWAYS, 0);
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_SRC_ALPHA, GPU_ZERO, GPU_ONE);

        int cur_tex_mode = -1; // 0 = untextured, 1 = textured
        C3D_Tex* cur_tex = nullptr;
        for (const auto& hb : impl_->hud_batches) {
            if (hb.count == 0) continue;
            const int want_mode = hb.tex ? 1 : 0;
            if (cur_tex_mode != want_mode) {
                C3D_TexEnv* env = C3D_GetTexEnv(0);
                C3D_TexEnvInit(env);
                if (want_mode == 1) {
                    C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
                    C3D_TexEnvFunc(env, C3D_Both, GPU_MODULATE);
                } else {
                    C3D_TexEnvSrc(env, C3D_Both, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
                    C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
                }
                cur_tex_mode = want_mode;
            }
            if (hb.tex && cur_tex != hb.tex) {
                C3D_TexBind(0, hb.tex);
                cur_tex = hb.tex;
            }
            C3D_DrawArrays(GPU_TRIANGLES, static_cast<int>(hb.first), static_cast<int>(hb.count));
        }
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
        impl_->last_drawn_vbo_idx = impl_->vbo_idx;
        impl_->last_drawn_batches = impl_->dyn_batches;
        impl_->vbo_idx ^= 1;
    }
}

bool CtrRaceRendererPica::has_bottom_hud() const noexcept {
    return impl_ && impl_->initialized && impl_->has_bottom_hud_pass &&
           !impl_->bottom_hud_batches.empty();
}

void CtrRaceRendererPica::draw_bottom_hud() {
    if (!has_bottom_hud()) return;

    C3D_BindProgram(&impl_->program);
    C3D_SetAttrInfo(&impl_->dyn_attr_info);
    C3D_SetBufInfo(&impl_->dyn_buf_info[impl_->prepared_vbo_idx]);
    C3D_FVUnifSet(GPU_VERTEX_SHADER, impl_->uLoc_tintClr,
                  impl_->fade_r * kInv255, impl_->fade_g * kInv255,
                  impl_->fade_b * kInv255, kInv255);
    C3D_FVUnifSet(GPU_VERTEX_SHADER, impl_->uLoc_zBias, 0.0f, 0.0f, 0.0f, 0.0f);
    C3D_FVUnifSet(GPU_VERTEX_SHADER, impl_->uLoc_stereo, 0.0f, 0.0f, 0.0f, 0.0f);
    set_identity_mvp(impl_->uLoc_mvp);

    C3D_SetViewport(0, 0, 240, 320);
    C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
    C3D_CullFace(GPU_CULL_NONE);
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_AlphaTest(false, GPU_ALWAYS, 0);
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_SRC_ALPHA, GPU_ZERO, GPU_ONE);

    int cur_tex_mode = -1;
    C3D_Tex* cur_tex = nullptr;
    for (const auto& hb : impl_->bottom_hud_batches) {
        if (hb.count == 0) continue;
        const int want_mode = hb.tex ? 1 : 0;
        if (cur_tex_mode != want_mode) {
            C3D_TexEnv* env = C3D_GetTexEnv(0);
            C3D_TexEnvInit(env);
            if (want_mode == 1) {
                C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
                C3D_TexEnvFunc(env, C3D_Both, GPU_MODULATE);
            } else {
                C3D_TexEnvSrc(env, C3D_Both, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
                C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
            }
            cur_tex_mode = want_mode;
        }
        if (hb.tex && cur_tex != hb.tex) {
            C3D_TexBind(0, hb.tex);
            cur_tex = hb.tex;
        }
        C3D_DrawArrays(GPU_TRIANGLES, static_cast<int>(hb.first), static_cast<int>(hb.count));
    }

    C3D_TexBind(0, nullptr);
    C3D_DepthTest(true, GPU_ALWAYS, GPU_WRITE_ALL);
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA,
                   GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA);
}

const PicaRaceStats& CtrRaceRendererPica::last_stats() const noexcept {
    return impl_->stats;
}

void CtrRaceRendererPica::log_last_batches() const {
    if (!impl_) return;
    const auto& src = impl_->last_drawn_batches;
    log_printf("GPU_HANG",
               "Hung frame dyn_batches=%lu static_opaque=%lu static_cutout=%lu hud=%lu pages=%lu(vram=%lu):",
               static_cast<unsigned long>(src.size()),
               static_cast<unsigned long>(impl_->static_draws_opaque.size()),
               static_cast<unsigned long>(impl_->static_draws_cutout.size()),
               static_cast<unsigned long>(impl_->hud_batches.size()),
               static_cast<unsigned long>(impl_->pages.size()),
               static_cast<unsigned long>(impl_->vram_page_count));
    const PicaDynVert* vbo = impl_->dyn_vbo[impl_->last_drawn_vbo_idx];
    const std::size_t limit = std::min<std::size_t>(src.size(), 16u);
    for (std::size_t i = 0; i < limit; ++i) {
        const auto& b = src[i];
        if (!vbo || b.count == 0 ||
            static_cast<std::size_t>(b.first) + static_cast<std::size_t>(b.count) > kMaxDynVerts) {
            log_printf("GPU_HANG", "  b[%lu] st=%u pg=%ld first=%lu cnt=%lu",
                       static_cast<unsigned long>(i), static_cast<unsigned>(b.state),
                       static_cast<long>(b.page_id), static_cast<unsigned long>(b.first),
                       static_cast<unsigned long>(b.count));
            continue;
        }
        log_printf("GPU_HANG", "  b[%lu] st=%u pg=%ld first=%lu cnt=%lu",
                   static_cast<unsigned long>(i), static_cast<unsigned>(b.state),
                   static_cast<long>(b.page_id), static_cast<unsigned long>(b.first),
                   static_cast<unsigned long>(b.count));
    }
}

} // namespace rd::ctr
