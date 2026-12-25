#include "backend/ctr_race_pica.hpp"

#include "backend/ctr_log.hpp"
#include "rd_pica_race3d_vsh_shbin.h"

#include <rd/enhanced/interpolation.hpp>
#include <rd/enhanced/lut_blend.hpp>

#include <3ds.h>
#include <citro3d.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <span>
#include <vector>

namespace rd::ctr {
namespace {

constexpr double kLisaNearW = 16.0;
constexpr double kLisaFarW = 24000.0;
constexpr double kMaxViewDist = 11000.0;
constexpr double kAngleScale = -0.0017453292519943333; // -pi / 1800
constexpr std::array<rd::u8, 7> kTrackBg = {189, 41, 121, 103, 114, 190, 229};
constexpr rd::i32 kNumBlendBuckets = 1024;
constexpr std::size_t kMaxVerts = 24576; // 8192 triangles (~688 KiB per VBO)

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

struct PicaVert {
    float x, y, z, w;
    float u, v;
    rd::u8 r, g, b, a;
};
static_assert(sizeof(PicaVert) == 28);

struct TriVerts {
    PicaVert v0, v1, v2;
};

struct BlendBucketTri {
    rd::i32 next = -1;
    DrawState state = DrawState::solid_blend;
    rd::i32 page_id = -1;
    PicaVert v0{}, v1{}, v2{};
};

struct DrawBatch {
    rd::u32 first = 0;
    rd::u32 count = 0;
    DrawState state = DrawState::solid_opaque;
    rd::i32 page_id = -1;
};

struct ViewportPass {
    // PICA200 sideways framebuffer viewport coordinates.
    ::u32 px = 0, py = 0, pw = 240, ph = 400;
    bool scissor = false;
    rd::u32 batch_begin = 0;
    rd::u32 batch_end = 0;
};

struct CachedPage {
    rd::u16 sheet = 0;
    rd::u32 page_offset = 0;
    rd::u8 kind = 0; // 0 = RGBA5551 (opaque+cutout), 1 = RGBA4 (.SHD), 2 = RGBA4 (.PAN)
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
    const double r00 = cr * cp + sp * t0;
    const double r01 = t0 * cp - sp * cr;
    const double r02 = cy * sr;
    const double r10 = -(sp * cy);
    const double r11 = -(cy * cp);
    const double r12 = sy;
    const double t1 = sy * cr;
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

std::array<float, 9> build_object_matrix_interp_f32(const CameraBasis& basis,
                                                    const std::array<double, 3>& angles_tenths,
                                                    bool has_rotation) noexcept {
    const auto& cm = basis.view_mat;
    if (!has_rotation) {
        return {
            static_cast<float>(cm[0]), static_cast<float>(-cm[1]), static_cast<float>(cm[2]),
            static_cast<float>(cm[3]), static_cast<float>(-cm[4]), static_cast<float>(cm[5]),
            static_cast<float>(cm[6]), static_cast<float>(-cm[7]), static_cast<float>(cm[8]),
        };
    }

    constexpr double kTenthsToRad = 0.1 * 0.017453292519943334;
    const double ay = (3600.0 - angles_tenths[0]) * kTenthsToRad;
    const double ar = (3600.0 - angles_tenths[1]) * kTenthsToRad;
    const double ap = angles_tenths[2] * kTenthsToRad;
    const double cy = std::cos(ay), sy = std::sin(ay);
    const double cr = std::cos(ar), sr = std::sin(ar);
    const double cp = std::cos(ap), sp = std::sin(ap);

    const double t0 = sy * sr;
    const double r00 = cr * cp + sp * t0;
    const double r01 = t0 * cp - sp * cr;
    const double r02 = cy * sr;
    const double r10 = -(sp * cy);
    const double r11 = -(cy * cp);
    const double r12 = sy;
    const double t1 = sy * cr;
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

inline rd::u8 to_u8(float v) noexcept {
    const int q = static_cast<int>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f));
    return static_cast<rd::u8>(std::clamp(q, 0, 255));
}

inline PicaVert make_clip_vert(const ProjParams& pp, const FastVert& v, float z_bias,
                               float u, float v_uv,
                               rd::u8 r, rd::u8 g, rd::u8 b, rd::u8 a) noexcept {
    const float gl_x = pp.cx_scale * v.xc;
    const float gl_y = pp.cy_scale * v.yc;
    const float gl_z = pp.cz_a * v.w + pp.cz_b;
    // PICA200 default DepthMap (-1, 0) maps pica_z/w = -1 (near) -> depth 1.0
    // and pica_z/w = 0 (far) -> depth 0.0 (matching GPU_GREATER & clearDepth=0).
    const float pica_z = 0.5f * (gl_z - v.w) - z_bias * v.w;
    return PicaVert{
        gl_y,
        -gl_x,
        pica_z,
        v.w,
        u * (1.0f / 256.0f),
        1.0f - v_uv * (1.0f / 256.0f),
        r, g, b, a,
    };
}

inline float pica_z_from_w(const ProjParams& pp, float w, float z_bias) noexcept {
    const float w_safe = std::max(static_cast<float>(kLisaNearW), w);
    const float gl_z_ndc = pp.cz_a + pp.cz_b / w_safe;
    return std::clamp(0.5f * (gl_z_ndc - 1.0f) - z_bias, -0.9999f, -0.0001f);
}

inline PicaVert make_screen_vert(const ProjParams& pp, float sx, float sy, float pica_z,
                                 float u, float v_uv,
                                 rd::u8 r, rd::u8 g, rd::u8 b, rd::u8 a) noexcept {
    const float gl_x = sx * pp.inv_vp_w * 2.0f - 1.0f;
    const float gl_y = 1.0f - sy * pp.inv_vp_h * 2.0f;
    return PicaVert{
        gl_y,
        -gl_x,
        pica_z,
        1.0f,
        u * (1.0f / 256.0f),
        1.0f - v_uv * (1.0f / 256.0f),
        r, g, b, a,
    };
}

inline void wait_gpu_idle() noexcept {
    // Wait for any queued PICA200/GX commands to finish before freeing textures or VBOs.
    if (C3D_FrameBegin(0)) {
        C3D_FrameEnd(0);
    }
}

} // namespace

struct CtrRaceRendererPica::Impl {
    bool initialized = false;
    DVLB_s* vsh_dvlb = nullptr;
    shaderProgram_s program{};
    int uLoc_tintClr = -1;

    C3D_AttrInfo attr_info{};
    C3D_BufInfo buf_info[2]{};
    PicaVert* vbo[2] = {nullptr, nullptr};
    int vbo_idx = 0;

    std::vector<CachedPage> pages;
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
    std::array<rd::enhanced::LutBlendEntry, 256> pan_blend{};
    bool blends_valid = false;

    float fade_r = 1.0f;
    float fade_g = 1.0f;
    float fade_b = 1.0f;

    // Reusable per-frame scratch buffers.
    std::vector<rd::u32> candidates;
    std::vector<FastVert> proj_verts;
    std::vector<TriVerts> solid_opaque_tris;
    std::vector<std::vector<TriVerts>> opaque_bins;
    std::vector<std::vector<TriVerts>> cutout_bins;
    std::array<rd::i32, kNumBlendBuckets> blend_heads{};
    std::vector<BlendBucketTri> blend_items;
    std::vector<DrawBatch> batches;
    std::vector<ViewportPass> passes;
    PicaRaceStats stats{};
    bool vbo_overflow_logged = false;
    bool page_alloc_fail_logged = false;

    void clear_pages() {
        if (!pages.empty()) {
            const std::size_t count = pages.size();
            const rd::i32 trk = cached_track_idx;
            wait_gpu_idle();
            for (auto& p : pages) {
                C3D_TexDelete(&p.tex);
            }
            pages.clear();
            log_printf("PICA", "cleared %lu cached pages (trk=%ld, lin_free=%lu KiB)",
                       static_cast<unsigned long>(count), static_cast<long>(trk),
                       static_cast<unsigned long>(linearSpaceFree() / 1024u));
        }
        opaque_bins.clear();
        cutout_bins.clear();
        last_page_sheet = 0xFFFFu;
        last_page_offset = 0xFFFFFFFFu;
        last_page_kind = 0xFFu;
        last_page_id = -1;
        cached_track_idx = -1;
        cached_sheet0_ptr = nullptr;
        blends_valid = false;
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
    }

    void update_fade(const rd::hal::Palette256& current_pal) noexcept {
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
                               rd::u32 page_offset, rd::u8 kind) {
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

        CachedPage entry{};
        entry.sheet = sheet_idx;
        entry.page_offset = page_offset;
        entry.kind = kind;
        // Allocate in linear FCRAM for direct CPU 8x8 Morton swizzle (no GX_DisplayTransfer
        // deadlock risk mid-race, and keeps VRAM free for framebuffers/depth buffers).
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
        const GPU_TEXTURE_FILTER_PARAM f = last_linear_filter ? GPU_LINEAR : GPU_NEAREST;
        C3D_TexSetFilter(&entry.tex, f, f);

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

        // Direct CPU 8x8 Morton swizzle into PICA200 tiled linear texture.
        // PICA200 row 0 maps to v = 1.0 (matching GX_TRANSFER_FLIP_VERT(0) & v_pica = 1 - v/256).
        uint16_t* dst = static_cast<uint16_t*>(entry.tex.data);
        constexpr std::size_t kTilesX = 32; // 256 / 8
        constexpr std::size_t kTilesY = 32; // 256 / 8
        if (avail >= 65536) {
            for (std::size_t ty = 0; ty < kTilesY; ++ty) {
                uint16_t* tile_row = dst + ty * kTilesX * 64u;
                const std::size_t sy_base = ty * 8u;
                for (std::size_t tx = 0; tx < kTilesX; ++tx) {
                    uint16_t* tile = tile_row + tx * 64u;
                    const std::size_t sx_base = tx * 8u;
                    for (std::size_t ly = 0; ly < 8u; ++ly) {
                        const rd::u8* srow = src + (sy_base + ly) * 256u + sx_base;
                        const rd::u8* mrow = kMortonLut.data() + ly * 8u;
                        for (std::size_t lx = 0; lx < 8u; ++lx) {
                            tile[mrow[lx]] = lut[srow[lx]];
                        }
                    }
                }
            }
        } else {
            for (std::size_t ty = 0; ty < kTilesY; ++ty) {
                uint16_t* tile_row = dst + ty * kTilesX * 64u;
                const std::size_t sy_base = ty * 8u;
                for (std::size_t tx = 0; tx < kTilesX; ++tx) {
                    uint16_t* tile = tile_row + tx * 64u;
                    const std::size_t sx_base = tx * 8u;
                    for (std::size_t ly = 0; ly < 8u; ++ly) {
                        const std::size_t row_off = (sy_base + ly) * 256u + sx_base;
                        const rd::u8* mrow = kMortonLut.data() + ly * 8u;
                        for (std::size_t lx = 0; lx < 8u; ++lx) {
                            const std::size_t si = row_off + lx;
                            tile[mrow[lx]] = (si < avail) ? lut[src[si]] : uint16_t{0};
                        }
                    }
                }
            }
        }

        constexpr ::u32 kBytes = 256u * 256u * sizeof(uint16_t);
        GSPGPU_FlushDataCache(dst, kBytes);

        const rd::i32 id = static_cast<rd::i32>(pages.size());
        pages.push_back(entry);
        opaque_bins.emplace_back();
        opaque_bins.back().reserve(128);
        cutout_bins.emplace_back();
        cutout_bins.back().reserve(64);
        last_page_sheet = sheet_idx;
        last_page_offset = page_offset;
        last_page_kind = kind;
        last_page_id = id;
        return id;
    }

    void push_blend_tri(rd::i32 bucket, DrawState state, rd::i32 page_id,
                        const PicaVert& a, const PicaVert& b, const PicaVert& c) {
        const rd::i32 bi = std::clamp<rd::i32>(bucket >> 3, 0, kNumBlendBuckets - 1);
        const rd::i32 idx = static_cast<rd::i32>(blend_items.size());
        blend_items.push_back(BlendBucketTri{blend_heads[bi], state, page_id, a, b, c});
        blend_heads[bi] = idx;
    }

    void emit_vbo_tri(PicaVert* vbo_dst, std::size_t& vert_count,
                      DrawState state, rd::i32 page_id,
                      const PicaVert& a, const PicaVert& b, const PicaVert& c) {
        if (vert_count + 3 > kMaxVerts) {
            if (!vbo_overflow_logged) {
                vbo_overflow_logged = true;
                log_printf("PICA", "WARN: VBO vertex cap hit (%lu verts)",
                           static_cast<unsigned long>(kMaxVerts));
            }
            return;
        }
        if (!batches.empty() && batches.back().state == state && batches.back().page_id == page_id) {
            batches.back().count += 3;
        } else {
            batches.push_back(DrawBatch{static_cast<rd::u32>(vert_count), 3u, state, page_id});
        }
        vbo_dst[vert_count + 0] = a;
        vbo_dst[vert_count + 1] = b;
        vbo_dst[vert_count + 2] = c;
        vert_count += 3;
    }

    void emit_bin_batch(PicaVert* vbo_dst, std::size_t& vert_count,
                        DrawState state, rd::i32 page_id, const std::vector<TriVerts>& tris) {
        if (tris.empty()) return;
        const std::size_t max_tris = (kMaxVerts > vert_count) ? ((kMaxVerts - vert_count) / 3u) : 0u;
        const std::size_t n = std::min(tris.size(), max_tris);
        if (n == 0) return;
        const rd::u32 first = static_cast<rd::u32>(vert_count);
        for (std::size_t i = 0; i < n; ++i) {
            vbo_dst[vert_count + 0] = tris[i].v0;
            vbo_dst[vert_count + 1] = tris[i].v1;
            vbo_dst[vert_count + 2] = tris[i].v2;
            vert_count += 3;
        }
        batches.push_back(DrawBatch{first, static_cast<rd::u32>(n * 3u), state, page_id});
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

    AttrInfo_Init(&impl_->attr_info);
    AttrInfo_AddLoader(&impl_->attr_info, 0, GPU_FLOAT, 4);         // v0: clip pos
    AttrInfo_AddLoader(&impl_->attr_info, 1, GPU_FLOAT, 2);         // v1: uv
    AttrInfo_AddLoader(&impl_->attr_info, 2, GPU_UNSIGNED_BYTE, 4); // v2: rgba

    const std::size_t vbo_bytes = kMaxVerts * sizeof(PicaVert);
    for (int i = 0; i < 2; ++i) {
        impl_->vbo[i] = static_cast<PicaVert*>(linearAlloc(vbo_bytes));
        if (!impl_->vbo[i]) {
            log_printf("PICA", "ERROR: vbo[%d] (%lu KiB) linearAlloc failed (lin_free=%lu KiB)",
                       i, static_cast<unsigned long>(vbo_bytes / 1024u),
                       static_cast<unsigned long>(linearSpaceFree() / 1024u));
            shutdown();
            return false;
        }
        BufInfo_Init(&impl_->buf_info[i]);
        BufInfo_Add(&impl_->buf_info[i], impl_->vbo[i], sizeof(PicaVert), 3, 0x210);
    }

    impl_->solid_opaque_tris.reserve(512);
    impl_->blend_items.reserve(1024);
    impl_->batches.reserve(128);
    impl_->initialized = true;
    log_printf("PICA", "initialized (vbo=%lu KiB x2, lin_free=%lu KiB)",
               static_cast<unsigned long>(vbo_bytes / 1024u),
               static_cast<unsigned long>(linearSpaceFree() / 1024u));
    return true;
}

void CtrRaceRendererPica::shutdown() {
    if (!impl_) return;
    if (!impl_->pages.empty() || impl_->vbo[0] || impl_->vbo[1]) {
        wait_gpu_idle();
    }
    impl_->clear_pages();
    for (int i = 0; i < 2; ++i) {
        if (impl_->vbo[i]) {
            linearFree(impl_->vbo[i]);
            impl_->vbo[i] = nullptr;
        }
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

bool CtrRaceRendererPica::prepare_frame(const rd::EngineContext& ctx, bool wide_aspect,
                                        bool linear_filter,
                                        const rd::enhanced::InterpolationState* interp,
                                        double alpha) {
    if (!impl_->initialized) return false;
    const auto& w = ctx.world;
    const auto& lisa = ctx.lisa;
    if (w.racers.empty() || w.cameras.empty() || lisa.textures.sheets.empty()) return false;

    const ::u64 t0 = svcGetSystemTick();

    const rd::i32 track_idx = std::clamp<rd::i32>(w.track.index, 0, 6);
    const rd::u8* sheet0_ptr = lisa.textures.sheets[0].mip_level(0).data();
    if (impl_->cached_track_idx != track_idx || impl_->cached_sheet0_ptr != sheet0_ptr ||
        !impl_->blends_valid) {
        impl_->clear_pages();
        impl_->cached_track_idx = track_idx;
        impl_->cached_sheet0_ptr = sheet0_ptr;

        bool clear_nonzero = false;
        for (const auto& c : w.scene.weather.clear_palette) {
            if (c.r || c.g || c.b) { clear_nonzero = true; break; }
        }
        impl_->base_palette = clear_nonzero ? w.scene.weather.clear_palette
                                            : ctx.primary_surface.palette;
        rd::enhanced::fit_lut_blend_table(w.raster.shade, impl_->base_palette, impl_->shd_blend);
        rd::enhanced::fit_lut_blend_table(w.raster.panel_lookup, impl_->base_palette, impl_->pan_blend);
        impl_->blends_valid = true;
        const auto m = query_mem_stats();
        log_printf("PICA", "track %ld ready (pal=%s, sheets=%lu, heap=%lu/%lu KiB, lin_free=%lu KiB)",
                   static_cast<long>(track_idx), clear_nonzero ? "clear" : "surface",
                   static_cast<unsigned long>(lisa.textures.sheets.size()),
                   static_cast<unsigned long>(m.heap_used_kib),
                   static_cast<unsigned long>(m.heap_total_kib),
                   static_cast<unsigned long>(m.linear_free_kib));
    }

    impl_->update_filter_all(linear_filter);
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

    PicaVert* vbo_dst = impl_->vbo[impl_->vbo_idx];
    std::size_t vert_count = 0;
    impl_->batches.clear();
    impl_->passes.clear();

    const bool use_interp = (interp != nullptr) && interp->ready();
    const bool adaptive_batches = lisa.textures.adaptive_batches();
    const auto& objs = lisa.spatial_objects;
    const auto& pal = impl_->base_palette;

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
        pass.batch_begin = static_cast<rd::u32>(impl_->batches.size());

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

        // Pass 1: Sky background quad (depth test OFF so depth remains cleared to 0 = far).
        {
            const auto bg = pal[kTrackBg[static_cast<std::size_t>(track_idx)]];
            const PicaVert q0 = make_screen_vert(pp, 0.0f, 0.0f, -0.9999f, 0.0f, 0.0f, bg.r, bg.g, bg.b, 255);
            const PicaVert q1 = make_screen_vert(pp, vp_w, 0.0f, -0.9999f, 0.0f, 0.0f, bg.r, bg.g, bg.b, 255);
            const PicaVert q2 = make_screen_vert(pp, vp_w, vp_h, -0.9999f, 0.0f, 0.0f, bg.r, bg.g, bg.b, 255);
            const PicaVert q3 = make_screen_vert(pp, 0.0f, vp_h, -0.9999f, 0.0f, 0.0f, bg.r, bg.g, bg.b, 255);
            impl_->emit_vbo_tri(vbo_dst, vert_count, DrawState::sky_solid, -1, q0, q1, q2);
            impl_->emit_vbo_tri(vbo_dst, vert_count, DrawState::sky_solid, -1, q0, q2, q3);
        }

        if (track_idx == 2) {
            const float band_h = static_cast<float>(std::lround(vp_h * 25.0f / 200.0f));
            const auto sky = pal[114];
            const PicaVert q0 = make_screen_vert(pp, 0.0f, 0.0f, -0.9999f, 0.0f, 0.0f, sky.r, sky.g, sky.b, 255);
            const PicaVert q1 = make_screen_vert(pp, vp_w, 0.0f, -0.9999f, 0.0f, 0.0f, sky.r, sky.g, sky.b, 255);
            const PicaVert q2 = make_screen_vert(pp, vp_w, band_h, -0.9999f, 0.0f, 0.0f, sky.r, sky.g, sky.b, 255);
            const PicaVert q3 = make_screen_vert(pp, 0.0f, band_h, -0.9999f, 0.0f, 0.0f, sky.r, sky.g, sky.b, 255);
            impl_->emit_vbo_tri(vbo_dst, vert_count, DrawState::sky_solid, -1, q0, q1, q2);
            impl_->emit_vbo_tri(vbo_dst, vert_count, DrawState::sky_solid, -1, q0, q2, q3);
        }

        // Active visibility region matching rd_core's RaceWorldState::configure_viewport.
        const std::size_t leader_idx =
            (static_cast<std::size_t>(w.results.leader) < w.cameras.size())
                ? static_cast<std::size_t>(w.results.leader)
                : 0u;
        const rd::i16 vis_region =
            (vi_idx != 0)
                ? static_cast<rd::i16>(w.cameras[static_cast<std::size_t>(vi_idx)].region)
                : (w.timing.finish < 120.0 ? static_cast<rd::i16>(w.cameras[leader_idx].region)
                                           : rd::i16{0});

        // Frustum + visibility_region + XZ distance cull objects.
        impl_->candidates.clear();
        for (rd::u32 i = 0; i < objs.size(); ++i) {
            const auto& obj = objs[i];
            if (!obj.linked || obj.released || obj.binding.mesh.empty()) continue;
            const rd::i16 obj_region = static_cast<rd::i16>(obj.binding.option_c);
            if (vis_region && obj_region && obj_region != vis_region) continue;
            const double rad =
                std::max<double>(obj.binding.radius ? static_cast<double>(obj.binding.radius) : 500.0, 500.0) +
                256.0;
            if (use_interp) {
                const auto pose = interp->interpolated_object(i, alpha);
                if (std::abs(pose.position[0] - basis.cam_pos[0]) > kMaxViewDist + rad ||
                    std::abs(pose.position[2] - basis.cam_pos[2]) > kMaxViewDist + rad) {
                    continue;
                }
                if (!is_object_in_frustum_f64(basis, pose.position, rad)) continue;
            } else {
                const double ox = static_cast<double>(obj.position[0]);
                const double oz = static_cast<double>(obj.position[2]);
                if (std::abs(ox - basis.cam_pos[0]) > kMaxViewDist + rad ||
                    std::abs(oz - basis.cam_pos[2]) > kMaxViewDist + rad) {
                    continue;
                }
                if (!is_object_in_frustum(basis, obj.position, rad)) continue;
            }
            impl_->candidates.push_back(i);
        }

        // Countdown arrow on starting grid.
        if (static_cast<std::size_t>(vi_idx) < w.scene.arrows.size() &&
            w.timing.countdown >= 60.0 && w.timing.countdown < 130.0 &&
            (static_cast<rd::i32>(w.timing.countdown * 0.125) % 2) == 0) {
            const rd::u32 h = w.scene.arrows[static_cast<std::size_t>(vi_idx)].object.value;
            if (h < objs.size() && !objs[h].released && !objs[h].binding.mesh.empty()) {
                const double rad =
                    std::max<double>(objs[h].binding.radius ? static_cast<double>(objs[h].binding.radius) : 500.0, 500.0) +
                    256.0;
                if (is_object_in_frustum(basis, objs[h].position, rad) &&
                    std::find(impl_->candidates.begin(), impl_->candidates.end(), h) == impl_->candidates.end()) {
                    impl_->candidates.push_back(h);
                }
            }
        }

        impl_->solid_opaque_tris.clear();
        for (auto& bin : impl_->opaque_bins) bin.clear();
        for (auto& bin : impl_->cutout_bins) bin.clear();
        impl_->blend_heads.fill(-1);
        impl_->blend_items.clear();

        constexpr float kPtHalf = 0.75f;
        constexpr float kLineHalf = 0.65f;
        const float f_depth_bias = static_cast<float>(basis.depth_bias);
        const float f_min_depth = static_cast<float>(basis.min_depth);
        const float f_near_w = static_cast<float>(kLisaNearW);
        const auto& vm = basis.view_mat;
        const float vm0 = static_cast<float>(vm[0]), vm1 = static_cast<float>(vm[1]), vm2 = static_cast<float>(vm[2]);
        const float vm3 = static_cast<float>(vm[3]), vm4 = static_cast<float>(vm[4]), vm5 = static_cast<float>(vm[5]);
        const float vm6 = static_cast<float>(vm[6]), vm7 = static_cast<float>(vm[7]), vm8 = static_cast<float>(vm[8]);

        for (rd::u32 obj_idx : impl_->candidates) {
            const auto& obj = objs[obj_idx];
            const rd::u16 sheet_idx = static_cast<rd::u16>(obj.binding.texture_sheet);
            const rd::i16 material = static_cast<rd::i16>(obj.binding.option_a);

            const rd::u8* cur = obj.binding.mesh.data();
            const rd::u8* end = cur + obj.binding.mesh.size();
            rd::u32 vcount = 0, pcount = 0;
            if (!read_u32_ptr(cur, end, vcount) || !read_u32_ptr(cur, end, pcount) ||
                vcount > static_cast<rd::u32>(end - cur) / 12u) {
                continue;
            }

            double obj_pos_x, obj_pos_y, obj_pos_z;
            bool has_rot = false;
            std::array<float, 9> om{};
            if (use_interp) {
                const auto pose = interp->interpolated_object(obj_idx, alpha);
                obj_pos_x = pose.position[0];
                obj_pos_y = pose.position[1];
                obj_pos_z = pose.position[2];
                has_rot = pose.has_rotation;
                if (has_rot) {
                    om = build_object_matrix_interp_f32(basis, pose.angles_tenths, true);
                }
            } else {
                obj_pos_x = static_cast<double>(obj.position[0]);
                obj_pos_y = static_cast<double>(obj.position[1]);
                obj_pos_z = static_cast<double>(obj.position[2]);
                has_rot = (obj.parameter[0] != 0 || obj.parameter[1] != 0 || obj.parameter[2] != 0);
                if (has_rot) {
                    om = build_object_matrix_f32(basis, obj.parameter, lisa.sine);
                }
            }

            const double rx = obj_pos_x - basis.cam_pos[0];
            const double ry = obj_pos_y - basis.cam_pos[1];
            const double rz = obj_pos_z - basis.cam_pos[2];
            const float bx = static_cast<float>(vm[0] * rx + vm[1] * ry + vm[2] * rz);
            const float by = static_cast<float>(vm[3] * rx + vm[4] * ry + vm[5] * rz);
            const float bz = static_cast<float>(vm[6] * rx + vm[7] * ry + vm[8] * rz);

            impl_->proj_verts.resize(vcount);
            if (!has_rot) {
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
            } else {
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

                if (op == 1 || op == 2) {
                    rd::u32 color = 0;
                    if (!read_u32_ptr(cur, end, color)) break;
                    const auto& pv = impl_->proj_verts[vi[0]];
                    if (pv.depth_lisa <= 200.0f || pv.w <= f_near_w) continue;
                    const float inv_w = 1.0f / std::max(1.0f, pv.w);
                    const float sx = pp.half_vp_w + pp.scale_x * pv.xc * inv_w;
                    const float sy = pp.half_vp_h + pp.scale_y * pv.yc * inv_w;
                    const float pz = pica_z_from_w(pp, pv.w, 0.0003f);
                    const rd::u8 cidx = static_cast<rd::u8>(color & 255u);
                    if (op == 1) {
                        const auto c = pal[cidx];
                        const PicaVert q0 = make_screen_vert(pp, sx - kPtHalf, sy - kPtHalf, pz, 0, 0, c.r, c.g, c.b, 255);
                        const PicaVert q1 = make_screen_vert(pp, sx + kPtHalf, sy - kPtHalf, pz, 0, 0, c.r, c.g, c.b, 255);
                        const PicaVert q2 = make_screen_vert(pp, sx + kPtHalf, sy + kPtHalf, pz, 0, 0, c.r, c.g, c.b, 255);
                        const PicaVert q3 = make_screen_vert(pp, sx - kPtHalf, sy + kPtHalf, pz, 0, 0, c.r, c.g, c.b, 255);
                        impl_->solid_opaque_tris.push_back({q0, q1, q2});
                        impl_->solid_opaque_tris.push_back({q0, q2, q3});
                    } else {
                        rd::i32 d = (static_cast<rd::i32>(pv.depth_lisa) * 3) >> 4;
                        apply_primitive_material_bias(d, material);
                        const auto& e = impl_->shd_blend[cidx];
                        const rd::u8 r = to_u8(e.add_r), g = to_u8(e.add_g), b = to_u8(e.add_b), a = to_u8(e.mul);
                        const PicaVert q0 = make_screen_vert(pp, sx - kPtHalf, sy - kPtHalf, pz, 0, 0, r, g, b, a);
                        const PicaVert q1 = make_screen_vert(pp, sx + kPtHalf, sy - kPtHalf, pz, 0, 0, r, g, b, a);
                        const PicaVert q2 = make_screen_vert(pp, sx + kPtHalf, sy + kPtHalf, pz, 0, 0, r, g, b, a);
                        const PicaVert q3 = make_screen_vert(pp, sx - kPtHalf, sy + kPtHalf, pz, 0, 0, r, g, b, a);
                        impl_->push_blend_tri(d, DrawState::solid_blend, -1, q0, q1, q2);
                        impl_->push_blend_tri(d, DrawState::solid_blend, -1, q0, q2, q3);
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
                    const float ax = pp.half_vp_w + pp.scale_x * a.xc / std::max(1.0f, a.w);
                    const float ay = pp.half_vp_h + pp.scale_y * a.yc / std::max(1.0f, a.w);
                    const float bx_s = pp.half_vp_w + pp.scale_x * b.xc / std::max(1.0f, b.w);
                    const float by_s = pp.half_vp_h + pp.scale_y * b.yc / std::max(1.0f, b.w);
                    const float dx = bx_s - ax;
                    const float dy = by_s - ay;
                    const float len = std::hypot(dx, dy);
                    if (len < 1e-4f) continue;
                    const float nx = (-dy / len) * kLineHalf;
                    const float ny = (dx / len) * kLineHalf;
                    const float pza = pica_z_from_w(pp, a.w, 0.0003f);
                    const float pzb = pica_z_from_w(pp, b.w, 0.0003f);
                    if (op == 13) {
                        rd::i32 d = (static_cast<rd::i32>(a.depth_lisa) + 2 * static_cast<rd::i32>(b.depth_lisa)) >> 4;
                        apply_primitive_material_bias(d, material);
                        const auto& e0 = impl_->shd_blend[(payload[0] >> 8) & 255u];
                        const auto& e1 = impl_->shd_blend[(payload[1] >> 8) & 255u];
                        const rd::u8 r0 = to_u8(e0.add_r), g0 = to_u8(e0.add_g), b0 = to_u8(e0.add_b), a0 = to_u8(e0.mul);
                        const rd::u8 r1 = to_u8(e1.add_r), g1 = to_u8(e1.add_g), b1 = to_u8(e1.add_b), a1 = to_u8(e1.mul);
                        const PicaVert q0 = make_screen_vert(pp, ax + nx, ay + ny, pza, 0, 0, r0, g0, b0, a0);
                        const PicaVert q1 = make_screen_vert(pp, bx_s + nx, by_s + ny, pzb, 0, 0, r1, g1, b1, a1);
                        const PicaVert q2 = make_screen_vert(pp, bx_s - nx, by_s - ny, pzb, 0, 0, r1, g1, b1, a1);
                        const PicaVert q3 = make_screen_vert(pp, ax - nx, ay - ny, pza, 0, 0, r0, g0, b0, a0);
                        impl_->push_blend_tri(d, DrawState::solid_blend, -1, q0, q1, q2);
                        impl_->push_blend_tri(d, DrawState::solid_blend, -1, q0, q2, q3);
                    } else {
                        const auto c = pal[payload[0] & 255u];
                        const PicaVert q0 = make_screen_vert(pp, ax + nx, ay + ny, pza, 0, 0, c.r, c.g, c.b, 255);
                        const PicaVert q1 = make_screen_vert(pp, bx_s + nx, by_s + ny, pzb, 0, 0, c.r, c.g, c.b, 255);
                        const PicaVert q2 = make_screen_vert(pp, bx_s - nx, by_s - ny, pzb, 0, 0, c.r, c.g, c.b, 255);
                        const PicaVert q3 = make_screen_vert(pp, ax - nx, ay - ny, pza, 0, 0, c.r, c.g, c.b, 255);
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
                    const double u0 = static_cast<double>(static_cast<rd::i32>(pl[0])) / 256.0;
                    const double v0 = static_cast<double>(static_cast<rd::i32>(pl[1])) / 256.0;
                    const double u1 = static_cast<double>(static_cast<rd::i32>(pl[2])) / 256.0;
                    const double v1 = static_cast<double>(static_cast<rd::i32>(pl[3])) / 256.0;
                    const double du = u1 - u0;
                    const double dv = v1 - v0;
                    const rd::u32 page_offset = pl[4];
                    const double w_in = static_cast<double>(static_cast<rd::i32>(pl[5]));
                    const double h_in = static_cast<double>(static_cast<rd::i32>(pl[6]));
                    double w_fp16, h_fp16;
                    rd::u8 kind;
                    if (op == 7) {
                        const double factor = 4.0 / static_cast<double>(pv.depth_lisa);
                        w_fp16 = factor * (w_in * proj_norm_w);
                        h_fp16 = factor * (h_in * proj_norm_h);
                        kind = 1; // .SHD
                    } else {
                        w_fp16 = 0.003952569328248501 * basis.scale_y * w_in;
                        h_fp16 = 0.004820206304829848 * basis.scale_y * h_in;
                        kind = 2; // .PAN
                    }
                    const float half_w = static_cast<float>(std::abs(du * (w_fp16 / 65536.0)) * 0.5);
                    const float half_h = static_cast<float>(std::abs(dv * (h_fp16 / 65536.0)) * 0.5);
                    if (half_w < 0.1f || half_h < 0.1f) continue;
                    const rd::i32 pid = impl_->get_or_upload_page(lisa.textures, sheet_idx, page_offset, kind);
                    if (pid < 0) continue;
                    const float inv_w = 1.0f / std::max(1.0f, pv.w);
                    const float sx = pp.half_vp_w + pp.scale_x * pv.xc * inv_w;
                    const float sy = pp.half_vp_h + pp.scale_y * pv.yc * inv_w;
                    const float pz = pica_z_from_w(pp, pv.w, 0.0003f);
                    rd::i32 d = static_cast<rd::i32>(pv.depth_lisa * 2.8f) >> 4;
                    if (material >= 100) d -= 92;
                    const float fu0 = static_cast<float>(u0), fv0 = static_cast<float>(v0);
                    const float fu1 = static_cast<float>(u1), fv1 = static_cast<float>(v1);
                    const PicaVert q0 = make_screen_vert(pp, sx - half_w, sy - half_h, pz, fu0, fv0, 255, 255, 255, 255);
                    const PicaVert q1 = make_screen_vert(pp, sx + half_w, sy - half_h, pz, fu1, fv0, 255, 255, 255, 255);
                    const PicaVert q2 = make_screen_vert(pp, sx + half_w, sy + half_h, pz, fu1, fv1, 255, 255, 255, 255);
                    const PicaVert q3 = make_screen_vert(pp, sx - half_w, sy + half_h, pz, fu0, fv1, 255, 255, 255, 255);
                    impl_->push_blend_tri(d, DrawState::tex_blend, pid, q0, q1, q2);
                    impl_->push_blend_tri(d, DrawState::tex_blend, pid, q0, q2, q3);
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
                    if (op == 20) {
                        rd::i32 d = static_cast<rd::i32>(depth_sum) >> 4;
                        if (material >= 100) d -= 76;
                        const auto& e = impl_->shd_blend[cidx];
                        const rd::u8 r = to_u8(e.add_r), g = to_u8(e.add_g), b = to_u8(e.add_b), a = to_u8(e.mul);
                        constexpr float kShadowBias = 0.00045f;
                        impl_->push_blend_tri(
                            d, DrawState::solid_blend, -1,
                            make_clip_vert(pp, p0, kShadowBias, 0.0f, 0.0f, r, g, b, a),
                            make_clip_vert(pp, p1, kShadowBias, 0.0f, 0.0f, r, g, b, a),
                            make_clip_vert(pp, p2, kShadowBias, 0.0f, 0.0f, r, g, b, a));
                    } else {
                        const auto c = pal[cidx];
                        const float zb = (material >= 100) ? 0.00015f : 0.0f;
                        impl_->solid_opaque_tris.push_back({
                            make_clip_vert(pp, p0, zb, 0.0f, 0.0f, c.r, c.g, c.b, 255),
                            make_clip_vert(pp, p1, zb, 0.0f, 0.0f, c.r, c.g, c.b, 255),
                            make_clip_vert(pp, p2, zb, 0.0f, 0.0f, c.r, c.g, c.b, 255),
                        });
                    }
                } else {
                    // Opcodes 17, 18, 19, 21, 22, 23: textured triangles.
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

                    const bool opaque = (op == 17 || op == 21);
                    const bool cutout = (op == 18 || op == 22);
                    const rd::u8 kind = (opaque || cutout) ? 0u : 1u;
                    const rd::i32 pid = impl_->get_or_upload_page(lisa.textures, sheet_idx, page_offset, kind);
                    if (pid < 0) continue;

                    const float u0 = uv[0] * (1.0f / 256.0f), v0 = uv[1] * (1.0f / 256.0f);
                    const float u1 = uv[2] * (1.0f / 256.0f), v1 = uv[3] * (1.0f / 256.0f);
                    const float u2 = uv[4] * (1.0f / 256.0f), v2 = uv[5] * (1.0f / 256.0f);

                    if (opaque) {
                        const float zb = (material >= 100 || op == 21 || extended_run) ? 0.00015f : 0.0f;
                        impl_->opaque_bins[static_cast<std::size_t>(pid)].push_back({
                            make_clip_vert(pp, p0, zb, u0, v0, 255, 255, 255, 255),
                            make_clip_vert(pp, p1, zb, u1, v1, 255, 255, 255, 255),
                            make_clip_vert(pp, p2, zb, u2, v2, 255, 255, 255, 255),
                        });
                    } else if (cutout) {
                        const float zb = (material >= 100 || op == 22) ? 0.00018f : 0.00005f;
                        impl_->cutout_bins[static_cast<std::size_t>(pid)].push_back({
                            make_clip_vert(pp, p0, zb, u0, v0, 255, 255, 255, 255),
                            make_clip_vert(pp, p1, zb, u1, v1, 255, 255, 255, 255),
                            make_clip_vert(pp, p2, zb, u2, v2, 255, 255, 255, 255),
                        });
                    } else {
                        rd::i32 d = static_cast<rd::i32>(depth_sum) >> 4;
                        if (op == 23) d -= 80;
                        if (material >= 100) d -= 92;
                        constexpr float kBlendBias = 0.00025f;
                        impl_->push_blend_tri(
                            d, DrawState::tex_blend, pid,
                            make_clip_vert(pp, p0, kBlendBias, u0, v0, 255, 255, 255, 255),
                            make_clip_vert(pp, p1, kBlendBias, u1, v1, 255, 255, 255, 255),
                            make_clip_vert(pp, p2, kBlendBias, u2, v2, 255, 255, 255, 255));
                    }
                }
            }
        }

        // Pass 2: Emit solid opaque + per-page opaque + per-page cutout (Z-buffered, ~15-25 batches).
        impl_->emit_bin_batch(vbo_dst, vert_count, DrawState::solid_opaque, -1, impl_->solid_opaque_tris);
        for (std::size_t p = 0; p < impl_->opaque_bins.size(); ++p) {
            impl_->emit_bin_batch(vbo_dst, vert_count, DrawState::tex_opaque,
                                  static_cast<rd::i32>(p), impl_->opaque_bins[p]);
        }
        for (std::size_t p = 0; p < impl_->cutout_bins.size(); ++p) {
            impl_->emit_bin_batch(vbo_dst, vert_count, DrawState::tex_cutout,
                                  static_cast<rd::i32>(p), impl_->cutout_bins[p]);
        }

        // Pass 3: Emit translucent/blended tris far-to-near (depth-tested, depth-write OFF).
        for (rd::i32 b = kNumBlendBuckets - 1; b >= 0; --b) {
            for (rd::i32 idx = impl_->blend_heads[b]; idx >= 0; idx = impl_->blend_items[idx].next) {
                const auto& item = impl_->blend_items[idx];
                impl_->emit_vbo_tri(vbo_dst, vert_count, item.state, item.page_id,
                                    item.v0, item.v1, item.v2);
            }
        }

        pass.batch_end = static_cast<rd::u32>(impl_->batches.size());
        impl_->passes.push_back(pass);
    }

    if (vert_count > 0) {
        GSPGPU_FlushDataCache(vbo_dst, static_cast<::u32>(vert_count * sizeof(PicaVert)));
    }

    const ::u64 t1 = svcGetSystemTick();
    impl_->stats.triangles = static_cast<rd::u32>(vert_count / 3u);
    impl_->stats.batches = static_cast<rd::u32>(impl_->batches.size());
    impl_->stats.cached_pages = static_cast<rd::u32>(impl_->pages.size());
    impl_->stats.cpu_build_ms =
        static_cast<double>(t1 - t0) * 1000.0 / static_cast<double>(SYSCLOCK_ARM11);
    return true;
}

void CtrRaceRendererPica::draw_prepared() {
    if (!impl_->initialized || impl_->passes.empty()) return;

    C3D_BindProgram(&impl_->program);
    C3D_SetAttrInfo(&impl_->attr_info);
    C3D_SetBufInfo(&impl_->buf_info[impl_->vbo_idx]);
    C3D_FVUnifSet(GPU_VERTEX_SHADER, impl_->uLoc_tintClr, impl_->fade_r, impl_->fade_g,
                  impl_->fade_b, 1.0f);

    C3D_CullFace(GPU_CULL_NONE);

    // Clear unused TEV stages left over from citro2d.
    for (int stage = 1; stage < 6; ++stage) {
        C3D_TexEnvInit(C3D_GetTexEnv(stage));
    }

    bool state_bound = false;
    DrawState cur_state = DrawState::sky_solid;
    rd::i32 cur_page = -2;

    for (const auto& pass : impl_->passes) {
        C3D_SetViewport(pass.px, pass.py, pass.pw, pass.ph);
        if (pass.scissor) {
            C3D_SetScissor(GPU_SCISSOR_NORMAL, pass.px, pass.py, pass.px + pass.pw,
                           pass.py + pass.ph);
        } else {
            C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
        }

        for (rd::u32 bi = pass.batch_begin; bi < pass.batch_end; ++bi) {
            const auto& b = impl_->batches[bi];
            if (b.count == 0) continue;

            if (!state_bound || cur_state != b.state) {
                C3D_TexEnv* env = C3D_GetTexEnv(0);
                C3D_TexEnvInit(env);
                switch (b.state) {
                    case DrawState::sky_solid:
                        C3D_TexEnvSrc(env, C3D_Both, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR,
                                      GPU_PRIMARY_COLOR);
                        C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
                        C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
                        C3D_AlphaTest(false, GPU_ALWAYS, 0);
                        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE,
                                       GPU_ZERO);
                        break;
                    case DrawState::solid_opaque:
                        C3D_TexEnvSrc(env, C3D_Both, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR,
                                      GPU_PRIMARY_COLOR);
                        C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
                        C3D_DepthTest(true, GPU_GREATER, GPU_WRITE_ALL);
                        C3D_AlphaTest(false, GPU_ALWAYS, 0);
                        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE,
                                       GPU_ZERO);
                        break;
                    case DrawState::tex_opaque:
                        C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, GPU_PRIMARY_COLOR,
                                      GPU_PRIMARY_COLOR);
                        C3D_TexEnvFunc(env, C3D_Both, GPU_MODULATE);
                        C3D_DepthTest(true, GPU_GREATER, GPU_WRITE_ALL);
                        C3D_AlphaTest(false, GPU_ALWAYS, 0);
                        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE,
                                       GPU_ZERO);
                        break;
                    case DrawState::tex_cutout:
                        C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, GPU_PRIMARY_COLOR,
                                      GPU_PRIMARY_COLOR);
                        C3D_TexEnvFunc(env, C3D_Both, GPU_MODULATE);
                        C3D_DepthTest(true, GPU_GREATER, GPU_WRITE_ALL);
                        C3D_AlphaTest(true, GPU_GREATER, 0);
                        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE,
                                       GPU_ZERO);
                        break;
                    case DrawState::solid_blend:
                        C3D_TexEnvSrc(env, C3D_Both, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR,
                                      GPU_PRIMARY_COLOR);
                        C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
                        C3D_DepthTest(true, GPU_GREATER, GPU_WRITE_COLOR);
                        C3D_AlphaTest(false, GPU_ALWAYS, 0);
                        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_SRC_ALPHA,
                                       GPU_ZERO, GPU_ONE);
                        break;
                    case DrawState::tex_blend:
                        C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, GPU_PRIMARY_COLOR,
                                      GPU_PRIMARY_COLOR);
                        C3D_TexEnvFunc(env, C3D_Both, GPU_MODULATE);
                        C3D_DepthTest(true, GPU_GREATER, GPU_WRITE_COLOR);
                        C3D_AlphaTest(false, GPU_ALWAYS, 0);
                        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_SRC_ALPHA,
                                       GPU_ZERO, GPU_ONE);
                        break;
                }
                cur_state = b.state;
                state_bound = true;
            }

            if (b.page_id >= 0 && cur_page != b.page_id) {
                C3D_TexBind(0, &impl_->pages[static_cast<std::size_t>(b.page_id)].tex);
                cur_page = b.page_id;
            }

            C3D_DrawArrays(GPU_TRIANGLES, static_cast<int>(b.first), static_cast<int>(b.count));
        }
    }

    // Restore full top-screen viewport, disable scissor/alpha-test, and restore
    // citro2d's expected standard alpha-blending state before C2D_Prepare().
    C3D_SetViewport(0, 0, 240, 400);
    C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
    C3D_AlphaTest(false, GPU_ALWAYS, 0);
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA,
                   GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA);
    impl_->vbo_idx ^= 1;
}

const PicaRaceStats& CtrRaceRendererPica::last_stats() const noexcept {
    return impl_->stats;
}

inline void wait_gpu_idle() noexcept {
    // Wait for any queued PICA200/GX commands to finish before freeing textures or VBOs.
    if (C3D_FrameBegin(0)) {
        C3D_FrameEnd(0);
    }
}

} // namespace rd::ctr
