#include "backend/ctr_video_c3d.hpp"

#include <3ds.h>
#include <citro2d.h>
#include <citro3d.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <vector>

namespace rd::ctr {
namespace {

uint16_t next_pow2(rd::u32 v) noexcept {
    rd::u32 p = 64;
    while (p < v && p < 1024) p <<= 1;
    return static_cast<uint16_t>(p);
}

inline uint16_t pack_rgb565(rd::hal::RgbColor c) noexcept {
    return static_cast<uint16_t>(((uint16_t(c.r) >> 3) << 11) |
                                 ((uint16_t(c.g) >> 2) << 5) |
                                 (uint16_t(c.b) >> 3));
}

} // namespace

struct CtrVideoC3d::Impl {
    bool initialized = false;
    C3D_RenderTarget* top_target = nullptr;
    C3D_RenderTarget* bottom_target = nullptr;
    BottomDrawFn bottom_drawer;
    C3D_Tex tex{};
    bool tex_valid = false;
    Tex3DS_SubTexture subtex{};
    uint16_t* staging[2] = {nullptr, nullptr};
    int buf_idx = 0;

    std::array<rd::hal::RgbColor, 256> last_palette{};
    std::array<uint16_t, 256> pal565{};
    bool palette_valid = false;

    rd::u32 width = 0;
    rd::u32 height = 0;
    uint16_t tex_w = 0;
    uint16_t tex_h = 0;
    uint16_t transfer_h = 0;
    bool wide_aspect = false;
    bool linear_filter = true;
    rd::u64 present_count = 0;
    double last_present_ms = 0.0;
    double last_conv_ms = 0.0;
    double last_sync_ms = 0.0;

    void release_surface() {
        for (int i = 0; i < 2; ++i) {
            if (staging[i]) {
                linearFree(staging[i]);
                staging[i] = nullptr;
            }
        }
        if (tex_valid) {
            C3D_TexDelete(&tex);
            tex_valid = false;
        }
        palette_valid = false;
        width = 0;
        height = 0;
        tex_w = 0;
        tex_h = 0;
        transfer_h = 0;
        buf_idx = 0;
    }

    void apply_filter() {
        if (!tex_valid) return;
        const GPU_TEXTURE_FILTER_PARAM f = linear_filter ? GPU_LINEAR : GPU_NEAREST;
        C3D_TexSetFilter(&tex, f, f);
    }

    void draw_top_and_bottom() {
        C2D_TargetClear(top_target, C2D_Color32(0, 0, 0, 255));
        C2D_SceneBegin(top_target);
        if (tex_valid && width > 0 && height > 0) {
            const float x = wide_aspect ? 0.0f : 40.0f;
            const float y = 0.0f;
            const float dest_w = wide_aspect ? 400.0f : 320.0f;
            const float dest_h = 240.0f;
            const C2D_Image img{&tex, &subtex};
            C2D_DrawImageAt(img, x, y, 0.5f, nullptr,
                            dest_w / static_cast<float>(width),
                            dest_h / static_cast<float>(height));
        }

        if (bottom_target && bottom_drawer) {
            C2D_TargetClear(bottom_target, C2D_Color32(16, 20, 28, 255));
            C2D_SceneBegin(bottom_target);
            bottom_drawer();
        }
    }
};

CtrVideoC3d::CtrVideoC3d() : impl_(std::make_unique<Impl>()) {}

CtrVideoC3d::~CtrVideoC3d() {
    close();
}

bool CtrVideoC3d::open() {
    if (impl_->initialized) return true;
    if (!C3D_Init(C3D_DEFAULT_CMDBUF_SIZE)) return false;
    if (!C2D_Init(C2D_DEFAULT_MAX_OBJECTS)) {
        C3D_Fini();
        return false;
    }
    C2D_Prepare();
    impl_->top_target = C2D_CreateScreenTarget(GFX_TOP, GFX_LEFT);
    impl_->bottom_target = C2D_CreateScreenTarget(GFX_BOTTOM, GFX_LEFT);
    if (!impl_->top_target || !impl_->bottom_target) {
        C2D_Fini();
        C3D_Fini();
        impl_->top_target = nullptr;
        impl_->bottom_target = nullptr;
        return false;
    }
    impl_->initialized = true;
    return true;
}

void CtrVideoC3d::close() {
    if (!impl_ || !impl_->initialized) return;
    impl_->bottom_drawer = nullptr;
    impl_->release_surface();
    C2D_Fini();
    C3D_Fini();
    impl_->top_target = nullptr;
    impl_->bottom_target = nullptr;
    impl_->initialized = false;
}

void CtrVideoC3d::set_bottom_drawer(BottomDrawFn fn) {
    impl_->bottom_drawer = std::move(fn);
}

bool CtrVideoC3d::set_mode(rd::u32 width, rd::u32 height) {
    if (!impl_->initialized || width == 0 || height == 0 || width > 1024 || height > 1024) {
        return false;
    }
    if (impl_->tex_valid && impl_->width == width && impl_->height == height) {
        return true;
    }

    const uint16_t tw = next_pow2(width);
    const uint16_t th = next_pow2(height);

    impl_->release_surface();

    // Prefer VRAM for fast sampling, fall back to linear FCRAM if VRAM is tight.
    if (!C3D_TexInitVRAM(&impl_->tex, tw, th, GPU_RGB565)) {
        if (!C3D_TexInit(&impl_->tex, tw, th, GPU_RGB565)) {
            return false;
        }
    }
    impl_->tex_valid = true;
    C3D_TexSetWrap(&impl_->tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
    impl_->apply_filter();

    const std::size_t bytes = std::size_t(tw) * std::size_t(th) * sizeof(uint16_t);
    for (int i = 0; i < 2; ++i) {
        impl_->staging[i] = static_cast<uint16_t*>(linearAlloc(bytes));
        if (!impl_->staging[i]) {
            impl_->release_surface();
            return false;
        }
        std::memset(impl_->staging[i], 0, bytes);
    }

    impl_->width = width;
    impl_->height = height;
    impl_->tex_w = tw;
    impl_->tex_h = th;
    impl_->transfer_h = std::min<uint16_t>(th, static_cast<uint16_t>((height + 7u) & ~7u));
    impl_->buf_idx = 0;

    // Clear the full VRAM texture once so unused bottom rows are black
    // (prevents GPU_LINEAR bleeding when subsequent frames transfer transfer_h rows).
    GSPGPU_FlushDataCache(impl_->staging[0], static_cast<::u32>(bytes));
    C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
    constexpr ::u32 kInitTransferFlags =
        GX_TRANSFER_FLIP_VERT(0) |
        GX_TRANSFER_OUT_TILED(1) |
        GX_TRANSFER_RAW_COPY(0) |
        GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGB565) |
        GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB565) |
        GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO);
    C3D_SyncDisplayTransfer(
        reinterpret_cast<::u32*>(impl_->staging[0]), GX_BUFFER_DIM(tw, th),
        reinterpret_cast<::u32*>(impl_->tex.data), GX_BUFFER_DIM(tw, th),
        kInitTransferFlags);
    C3D_FrameEnd(0);

    // top > bottom keeps Tex3DS_SubTextureRotated() false; combined with
    // GX_TRANSFER_FLIP_VERT(0), Ignition row 0 lands at the top of the screen.
    impl_->subtex.width = static_cast<::u16>(width);
    impl_->subtex.height = static_cast<::u16>(height);
    impl_->subtex.left = 0.0f;
    impl_->subtex.right = static_cast<float>(width) / static_cast<float>(tw);
    impl_->subtex.top = 1.0f;
    impl_->subtex.bottom = 1.0f - static_cast<float>(height) / static_cast<float>(th);
    return true;
}

void CtrVideoC3d::present(const rd::hal::FrameView& frame) {
    if (!impl_->initialized || !impl_->tex_valid || !frame.palette) return;
    if (frame.width != impl_->width || frame.height != impl_->height) {
        if (!set_mode(frame.width, frame.height)) return;
    }
    if (frame.pitch_bytes < frame.width ||
        frame.pixels.size() < std::size_t(frame.pitch_bytes) * frame.height) {
        return;
    }

    const ::u64 t0 = svcGetSystemTick();

    if (!impl_->palette_valid ||
        std::memcmp(impl_->last_palette.data(), frame.palette->data(),
                    sizeof(impl_->last_palette)) != 0) {
        impl_->last_palette = *frame.palette;
        for (std::size_t i = 0; i < 256; ++i) {
            impl_->pal565[i] = pack_rgb565(impl_->last_palette[i]);
        }
        impl_->palette_valid = true;
    }

    const uint16_t* pal565 = impl_->pal565.data();
    uint16_t* dst_buf = impl_->staging[impl_->buf_idx];
    const rd::u8* src_base = frame.pixels.data();
    const rd::u32 w = impl_->width;
    const rd::u32 h = impl_->height;
    const rd::u32 pitch = frame.pitch_bytes;
    const uint16_t tw = impl_->tex_w;

    if ((w & 3u) == 0 && (tw & 1u) == 0) {
        for (rd::u32 y = 0; y < h; ++y) {
            const rd::u8* src_row = src_base + std::size_t(y) * pitch;
            uint32_t* dst32 = reinterpret_cast<uint32_t*>(dst_buf + std::size_t(y) * tw);
            for (rd::u32 x = 0; x < w; x += 4) {
                const uint32_t p0 = pal565[src_row[x]];
                const uint32_t p1 = pal565[src_row[x + 1]];
                const uint32_t p2 = pal565[src_row[x + 2]];
                const uint32_t p3 = pal565[src_row[x + 3]];
                dst32[x >> 1] = p0 | (p1 << 16);
                dst32[(x >> 1) + 1] = p2 | (p3 << 16);
            }
        }
    } else {
        for (rd::u32 y = 0; y < h; ++y) {
            const rd::u8* src_row = src_base + std::size_t(y) * pitch;
            uint16_t* dst_row = dst_buf + std::size_t(y) * tw;
            for (rd::u32 x = 0; x < w; ++x) {
                dst_row[x] = pal565[src_row[x]];
            }
        }
    }

    const uint16_t xfer_h = impl_->transfer_h;
    const std::size_t bytes = std::size_t(tw) * std::size_t(xfer_h) * sizeof(uint16_t);
    GSPGPU_FlushDataCache(dst_buf, static_cast<::u32>(bytes));

    const ::u64 t_conv = svcGetSystemTick();

    // Synchronize with previous GPU frame before overwriting VRAM texture.
    C3D_FrameBegin(C3D_FRAME_SYNCDRAW);

    constexpr ::u32 kTransferFlags =
        GX_TRANSFER_FLIP_VERT(0) |
        GX_TRANSFER_OUT_TILED(1) |
        GX_TRANSFER_RAW_COPY(0) |
        GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGB565) |
        GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB565) |
        GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO);

    C3D_SyncDisplayTransfer(
        reinterpret_cast<::u32*>(dst_buf), GX_BUFFER_DIM(tw, xfer_h),
        reinterpret_cast<::u32*>(impl_->tex.data), GX_BUFFER_DIM(tw, xfer_h),
        kTransferFlags);

    impl_->draw_top_and_bottom();

    C3D_FrameEnd(0);

    const ::u64 t1 = svcGetSystemTick();
    constexpr double kMsPerTick = 1000.0 / static_cast<double>(SYSCLOCK_ARM11);
    impl_->last_conv_ms = static_cast<double>(t_conv - t0) * kMsPerTick;
    impl_->last_sync_ms = static_cast<double>(t1 - t_conv) * kMsPerTick;
    impl_->last_present_ms = static_cast<double>(t1 - t0) * kMsPerTick;

    impl_->buf_idx ^= 1;
    ++impl_->present_count;
}

void CtrVideoC3d::present_ui_only() {
    if (!impl_->initialized) return;
    C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
    impl_->draw_top_and_bottom();
    C3D_FrameEnd(0);
}

void CtrVideoC3d::toggle_aspect() noexcept {
    impl_->wide_aspect = !impl_->wide_aspect;
}

void CtrVideoC3d::toggle_filter() noexcept {
    impl_->linear_filter = !impl_->linear_filter;
    impl_->apply_filter();
}

bool CtrVideoC3d::is_wide() const noexcept { return impl_->wide_aspect; }
bool CtrVideoC3d::is_linear() const noexcept { return impl_->linear_filter; }
rd::u32 CtrVideoC3d::mode_width() const noexcept { return impl_->width; }
rd::u32 CtrVideoC3d::mode_height() const noexcept { return impl_->height; }
rd::u64 CtrVideoC3d::present_count() const noexcept { return impl_->present_count; }
double CtrVideoC3d::last_present_ms() const noexcept { return impl_->last_present_ms; }
double CtrVideoC3d::last_conv_ms() const noexcept { return impl_->last_conv_ms; }
double CtrVideoC3d::last_sync_ms() const noexcept { return impl_->last_sync_ms; }

bool CtrVideoC3d::save_last_frame_ppm(const char* path) const {
    if (!path || !impl_->tex_valid || impl_->present_count == 0) return false;
    const int last_idx = impl_->buf_idx ^ 1;
    const uint16_t* src = impl_->staging[last_idx];
    if (!src) return false;

    std::FILE* fp = std::fopen(path, "wb");
    if (!fp) return false;

    const rd::u32 w = impl_->width;
    const rd::u32 h = impl_->height;
    const uint16_t tw = impl_->tex_w;
    std::fprintf(fp, "P6\n%lu %lu\n255\n",
                 static_cast<unsigned long>(w), static_cast<unsigned long>(h));

    std::vector<rd::u8> row_rgb(std::size_t(w) * 3u);
    for (rd::u32 y = 0; y < h; ++y) {
        const uint16_t* row = src + std::size_t(y) * tw;
        for (rd::u32 x = 0; x < w; ++x) {
            const uint16_t px = row[x];
            row_rgb[x * 3u + 0u] = static_cast<rd::u8>(((px >> 11) & 0x1Fu) * 255u / 31u);
            row_rgb[x * 3u + 1u] = static_cast<rd::u8>(((px >> 5) & 0x3Fu) * 255u / 63u);
            row_rgb[x * 3u + 2u] = static_cast<rd::u8>((px & 0x1Fu) * 255u / 31u);
        }
        if (std::fwrite(row_rgb.data(), 1, row_rgb.size(), fp) != row_rgb.size()) {
            std::fclose(fp);
            return false;
        }
    }
    return std::fclose(fp) == 0;
}

bool CtrVideoC3d::last_frame_has_content() const noexcept {
    if (!impl_->tex_valid || impl_->present_count == 0) return false;
    const uint16_t* src = impl_->staging[impl_->buf_idx ^ 1];
    if (!src) return false;

    const rd::u32 w = impl_->width;
    const rd::u32 h = impl_->height;
    const uint16_t tw = impl_->tex_w;
    const rd::u32 step_x = std::max<rd::u32>(1, w / 20);
    const rd::u32 step_y = std::max<rd::u32>(1, h / 16);

    uint16_t seen[10]{};
    int count = 0;
    for (rd::u32 y = 0; y < h; y += step_y) {
        const uint16_t* row = src + std::size_t(y) * tw;
        for (rd::u32 x = 0; x < w; x += step_x) {
            const uint16_t px = row[x];
            bool found = false;
            for (int i = 0; i < count; ++i) {
                if (seen[i] == px) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                seen[count++] = px;
                if (count >= 10) return true;
            }
        }
    }
    return false;
}

} // namespace rd::ctr
