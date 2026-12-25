#include "backend/ctr_video_c3d.hpp"

#include "backend/ctr_log.hpp"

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

inline uint16_t pack_rgba5551(rd::hal::RgbColor c, bool opaque) noexcept {
    return static_cast<uint16_t>(((uint16_t(c.r) >> 3) << 11) |
                                 ((uint16_t(c.g) >> 3) << 6) |
                                 ((uint16_t(c.b) >> 3) << 1) |
                                 (opaque ? 1u : 0u));
}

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

inline void wait_gpu_idle() noexcept {
    // Wait for any queued PICA200/GX commands to finish before freeing GPU-referenced buffers.
    if (C3D_FrameBegin(0)) {
        C3D_FrameEnd(0);
    }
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

    // Double-buffered linear RGBA5551 HUD overlay (CPU 8x8 Morton-swizzled, zero GX_DisplayTransfer).
    C3D_Tex hud_tex[2]{};
    bool hud_tex_valid = false;
    Tex3DS_SubTexture hud_subtex{};
    int hud_buf_idx = 0;
    int hud_front_idx = 0;
    rd::u32 hud_w = 0;
    rd::u32 hud_h = 0;
    uint16_t hud_tex_w = 0;
    uint16_t hud_tex_h = 0;
    bool hud_has_data = false;
    std::array<rd::hal::RgbColor, 256> hud_last_palette{};
    std::array<uint16_t, 256> hud_pal5551{};
    bool hud_palette_valid = false;
    double pending_hud_conv_ms = 0.0;

    bool suppress_present = false;

    std::array<rd::hal::RgbColor, 256> last_palette{};
    std::array<uint16_t, 256> pal565{};
    bool palette_valid = false;

    rd::u32 width = 0;
    rd::u32 height = 0;
    uint16_t tex_w = 0;
    uint16_t tex_h = 0;
    bool wide_aspect = false;
    bool linear_filter = true;
    rd::u64 present_count = 0;
    double last_present_ms = 0.0;
    double last_conv_ms = 0.0;
    double last_sync_ms = 0.0;

    void release_hud_surface_unlocked() {
        if (hud_tex_valid) {
            for (int i = 0; i < 2; ++i) {
                C3D_TexDelete(&hud_tex[i]);
            }
            hud_tex_valid = false;
        }
        hud_palette_valid = false;
        hud_w = 0;
        hud_h = 0;
        hud_tex_w = 0;
        hud_tex_h = 0;
        hud_buf_idx = 0;
        hud_front_idx = 0;
        hud_has_data = false;
    }

    void release_hud_surface() {
        if (hud_tex_valid) wait_gpu_idle();
        release_hud_surface_unlocked();
    }

    void release_surface() {
        if (hud_tex_valid || tex_valid || staging[0] || staging[1]) {
            wait_gpu_idle();
        }
        release_hud_surface_unlocked();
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
        buf_idx = 0;
    }

    void apply_filter() {
        const GPU_TEXTURE_FILTER_PARAM f = linear_filter ? GPU_LINEAR : GPU_NEAREST;
        if (tex_valid) C3D_TexSetFilter(&tex, f, f);
        if (hud_tex_valid) {
            C3D_TexSetFilter(&hud_tex[0], f, f);
            C3D_TexSetFilter(&hud_tex[1], f, f);
        }
    }

    bool ensure_hud_surface(rd::u32 w, rd::u32 h) {
        if (hud_tex_valid && hud_w == w && hud_h == h) return true;
        release_hud_surface();
        const uint16_t tw = next_pow2(w);
        const uint16_t th = next_pow2(h);
        const GPU_TEXTURE_FILTER_PARAM f = linear_filter ? GPU_LINEAR : GPU_NEAREST;
        for (int i = 0; i < 2; ++i) {
            if (!C3D_TexInit(&hud_tex[i], tw, th, GPU_RGBA5551)) {
                log_printf("VIDEO", "ERROR: hud_tex[%d] C3D_TexInit(%ux%u) failed (lin_free=%lu KiB)",
                           i, static_cast<unsigned>(tw), static_cast<unsigned>(th),
                           static_cast<unsigned long>(linearSpaceFree() / 1024u));
                if (i == 1) C3D_TexDelete(&hud_tex[0]);
                return false;
            }
            C3D_TexSetWrap(&hud_tex[i], GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
            C3D_TexSetFilter(&hud_tex[i], f, f);
            std::memset(hud_tex[i].data, 0, std::size_t(tw) * std::size_t(th) * sizeof(uint16_t));
            GSPGPU_FlushDataCache(hud_tex[i].data,
                                  static_cast<::u32>(std::size_t(tw) * std::size_t(th) * sizeof(uint16_t)));
        }
        log_printf("VIDEO", "hud_surface %lux%lu (tex %ux%u RGBA5551 x2, lin_free=%lu KiB)",
                   static_cast<unsigned long>(w), static_cast<unsigned long>(h),
                   static_cast<unsigned>(tw), static_cast<unsigned>(th),
                   static_cast<unsigned long>(linearSpaceFree() / 1024u));
        hud_tex_valid = true;
        hud_w = w;
        hud_h = h;
        hud_tex_w = tw;
        hud_tex_h = th;
        hud_buf_idx = 0;
        hud_front_idx = 0;
        hud_subtex.width = static_cast<::u16>(w);
        hud_subtex.height = static_cast<::u16>(h);
        hud_subtex.left = 0.0f;
        hud_subtex.right = static_cast<float>(w) / static_cast<float>(tw);
        hud_subtex.top = 1.0f;
        hud_subtex.bottom = 1.0f - static_cast<float>(h) / static_cast<float>(th);
        return true;
    }

    void draw_top_and_bottom() {
        // Defensively restore citro2d program, alpha-test, and standard alpha-blend state
        // so no PICA200 3D state can ever leak into menu, pause, or bottom-screen frames.
        C2D_Prepare();
        C3D_AlphaTest(false, GPU_ALWAYS, 0);
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA,
                       GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA);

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
    if (!C3D_Init(C3D_DEFAULT_CMDBUF_SIZE * 4)) {
        log_printf("VIDEO", "ERROR: C3D_Init(%lu) failed",
                   static_cast<unsigned long>(C3D_DEFAULT_CMDBUF_SIZE * 4));
        return false;
    }
    if (!C2D_Init(C2D_DEFAULT_MAX_OBJECTS)) {
        log_printf("VIDEO", "ERROR: C2D_Init failed");
        C3D_Fini();
        return false;
    }
    C2D_Prepare();
    impl_->top_target = C2D_CreateScreenTarget(GFX_TOP, GFX_LEFT);
    impl_->bottom_target = C2D_CreateScreenTarget(GFX_BOTTOM, GFX_LEFT);
    if (!impl_->top_target || !impl_->bottom_target) {
        log_printf("VIDEO", "ERROR: C2D_CreateScreenTarget failed (top=%d bot=%d)",
                   impl_->top_target ? 1 : 0, impl_->bottom_target ? 1 : 0);
        C2D_Fini();
        C3D_Fini();
        impl_->top_target = nullptr;
        impl_->bottom_target = nullptr;
        return false;
    }
    impl_->initialized = true;
    log_printf("VIDEO", "citro3d/citro2d opened (cmdbuf=%lu KiB, lin_free=%lu KiB, vram_free=%lu KiB)",
               static_cast<unsigned long>((C3D_DEFAULT_CMDBUF_SIZE * 4) / 1024u),
               static_cast<unsigned long>(linearSpaceFree() / 1024u),
               static_cast<unsigned long>(vramSpaceFree() / 1024u));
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

void CtrVideoC3d::set_suppress_present(bool suppress) noexcept {
    impl_->suppress_present = suppress;
}

void CtrVideoC3d::clear_hud_overlay() noexcept {
    impl_->hud_has_data = false;
}

void CtrVideoC3d::update_hud_overlay(const rd::hal::FrameView& frame) {
    if (!impl_->initialized || !frame.palette || frame.width == 0 || frame.height == 0) return;
    if (frame.pitch_bytes < frame.width ||
        frame.pixels.size() < std::size_t(frame.pitch_bytes) * frame.height) {
        return;
    }
    if (!impl_->ensure_hud_surface(frame.width, frame.height)) return;

    const ::u64 t0 = svcGetSystemTick();

    if (!impl_->hud_palette_valid ||
        std::memcmp(impl_->hud_last_palette.data(), frame.palette->data(),
                    sizeof(impl_->hud_last_palette)) != 0) {
        impl_->hud_last_palette = *frame.palette;
        impl_->hud_pal5551[0] = 0x0000u; // Transparent key (index 0)
        for (std::size_t i = 1; i < 256; ++i) {
            impl_->hud_pal5551[i] = pack_rgba5551(impl_->hud_last_palette[i], true);
        }
        impl_->hud_palette_valid = true;
    }

    const uint16_t* pal = impl_->hud_pal5551.data();
    uint16_t* dst = static_cast<uint16_t*>(impl_->hud_tex[impl_->hud_buf_idx].data);
    const rd::u8* src_base = frame.pixels.data();
    const rd::u32 w = impl_->hud_w;
    const rd::u32 h = impl_->hud_h;
    const rd::u32 pitch = frame.pitch_bytes;
    const std::size_t tiles_x_tex = std::size_t(impl_->hud_tex_w) >> 3;
    const std::size_t tiles_x_act = (std::size_t(w) + 7u) >> 3;
    const std::size_t tiles_y_act = (std::size_t(h) + 7u) >> 3;

    // Direct CPU 8x8 Morton swizzle into linear RGBA5551 texture (zero GX_DisplayTransfer).
    if ((w & 7u) == 0 && (h & 7u) == 0) {
        for (std::size_t ty = 0; ty < tiles_y_act; ++ty) {
            uint16_t* tile_row = dst + ty * tiles_x_tex * 64u;
            const std::size_t sy_base = ty * 8u;
            for (std::size_t tx = 0; tx < tiles_x_act; ++tx) {
                uint16_t* tile = tile_row + tx * 64u;
                const std::size_t sx_base = tx * 8u;
                for (std::size_t ly = 0; ly < 8u; ++ly) {
                    const rd::u8* srow = src_base + (sy_base + ly) * pitch + sx_base;
                    const rd::u8* mrow = kMortonLut.data() + ly * 8u;
                    for (std::size_t lx = 0; lx < 8u; ++lx) {
                        tile[mrow[lx]] = pal[srow[lx]];
                    }
                }
            }
        }
    } else {
        for (std::size_t ty = 0; ty < tiles_y_act; ++ty) {
            uint16_t* tile_row = dst + ty * tiles_x_tex * 64u;
            const std::size_t sy_base = ty * 8u;
            for (std::size_t tx = 0; tx < tiles_x_act; ++tx) {
                uint16_t* tile = tile_row + tx * 64u;
                const std::size_t sx_base = tx * 8u;
                for (std::size_t ly = 0; ly < 8u; ++ly) {
                    const std::size_t sy = sy_base + ly;
                    const rd::u8* mrow = kMortonLut.data() + ly * 8u;
                    for (std::size_t lx = 0; lx < 8u; ++lx) {
                        const std::size_t sx = sx_base + lx;
                        tile[mrow[lx]] = (sy < h && sx < w)
                                             ? pal[src_base[sy * pitch + sx]]
                                             : uint16_t{0};
                    }
                }
            }
        }
    }

    const std::size_t bytes = tiles_y_act * tiles_x_tex * 64u * sizeof(uint16_t);
    GSPGPU_FlushDataCache(dst, static_cast<::u32>(bytes));

    const ::u64 t1 = svcGetSystemTick();
    impl_->pending_hud_conv_ms =
        static_cast<double>(t1 - t0) * 1000.0 / static_cast<double>(SYSCLOCK_ARM11);
    impl_->hud_front_idx = impl_->hud_buf_idx;
    impl_->hud_buf_idx ^= 1;
    impl_->hud_has_data = true;
}

void CtrVideoC3d::present_pica_race(const std::function<void()>& prepare_fn,
                                    const std::function<void()>& draw_3d_fn, bool draw_hud) {
    if (!impl_->initialized) return;

    // Both CtrRaceRendererPica pages and HUD overlay are CPU 8x8 Morton-swizzled into
    // linear textures: zero GX_DisplayTransfer calls and zero C3Di_SplitFrame calls.
    if (prepare_fn) prepare_fn();

    const ::u64 t0 = svcGetSystemTick();

    C3D_FrameBegin(C3D_FRAME_SYNCDRAW);

    C2D_TargetClear(impl_->top_target, C2D_Color32(0, 0, 0, 255));
    C3D_FrameDrawOn(impl_->top_target);

    if (draw_3d_fn) draw_3d_fn();

    // Switch back to citro2d for transparent HUD overlay and bottom-screen UI.
    C2D_Prepare();
    if (draw_hud && impl_->hud_tex_valid && impl_->hud_has_data && impl_->hud_w > 0 &&
        impl_->hud_h > 0) {
        C2D_SceneBegin(impl_->top_target);
        C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
        const float x = impl_->wide_aspect ? 0.0f : 40.0f;
        const float dest_w = impl_->wide_aspect ? 400.0f : 320.0f;
        const float dest_h = 240.0f;
        const C2D_Image hud_img{&impl_->hud_tex[impl_->hud_front_idx], &impl_->hud_subtex};
        C2D_DrawImageAt(hud_img, x, 0.0f, 0.5f, nullptr,
                        dest_w / static_cast<float>(impl_->hud_w),
                        dest_h / static_cast<float>(impl_->hud_h));
        C2D_Flush();
        C3D_DepthTest(true, GPU_GEQUAL, GPU_WRITE_ALL);
    }

    if (impl_->bottom_target && impl_->bottom_drawer) {
        C2D_TargetClear(impl_->bottom_target, C2D_Color32(16, 20, 28, 255));
        C2D_SceneBegin(impl_->bottom_target);
        impl_->bottom_drawer();
    }

    C3D_FrameEnd(0);

    const ::u64 t1 = svcGetSystemTick();
    const double sync_ms =
        static_cast<double>(t1 - t0) * 1000.0 / static_cast<double>(SYSCLOCK_ARM11);
    impl_->last_conv_ms = impl_->pending_hud_conv_ms;
    impl_->pending_hud_conv_ms = 0.0;
    impl_->last_sync_ms = sync_ms;
    impl_->last_present_ms = impl_->last_conv_ms + sync_ms;
    ++impl_->present_count;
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
    bool in_vram = true;
    if (!C3D_TexInitVRAM(&impl_->tex, tw, th, GPU_RGB565)) {
        in_vram = false;
        if (!C3D_TexInit(&impl_->tex, tw, th, GPU_RGB565)) {
            log_printf("VIDEO", "ERROR: set_mode(%lux%lu) tex %ux%u alloc failed (lin=%lu vram=%lu KiB)",
                       static_cast<unsigned long>(width), static_cast<unsigned long>(height),
                       static_cast<unsigned>(tw), static_cast<unsigned>(th),
                       static_cast<unsigned long>(linearSpaceFree() / 1024u),
                       static_cast<unsigned long>(vramSpaceFree() / 1024u));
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
            log_printf("VIDEO", "ERROR: set_mode(%lux%lu) staging[%d] (%lu KiB) alloc failed (lin=%lu KiB)",
                       static_cast<unsigned long>(width), static_cast<unsigned long>(height),
                       i, static_cast<unsigned long>(bytes / 1024u),
                       static_cast<unsigned long>(linearSpaceFree() / 1024u));
            impl_->release_surface();
            return false;
        }
        std::memset(impl_->staging[i], 0, bytes);
    }

    log_printf("VIDEO", "set_mode %lux%lu (tex=%ux%u %s, lin_free=%lu KiB, vram_free=%lu KiB)",
               static_cast<unsigned long>(width), static_cast<unsigned long>(height),
               static_cast<unsigned>(tw), static_cast<unsigned>(th), in_vram ? "VRAM" : "FCRAM",
               static_cast<unsigned long>(linearSpaceFree() / 1024u),
               static_cast<unsigned long>(vramSpaceFree() / 1024u));

    impl_->width = width;
    impl_->height = height;
    impl_->tex_w = tw;
    impl_->tex_h = th;
    impl_->buf_idx = 0;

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
    if (!impl_->initialized || !frame.palette) return;
    if (impl_->suppress_present) return;
    if (!impl_->tex_valid) return;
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

    const uint16_t th = impl_->tex_h;
    const std::size_t bytes = std::size_t(tw) * std::size_t(th) * sizeof(uint16_t);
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
        reinterpret_cast<::u32*>(dst_buf), GX_BUFFER_DIM(tw, th),
        reinterpret_cast<::u32*>(impl_->tex.data), GX_BUFFER_DIM(tw, th),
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

bool CtrVideoC3d::save_top_framebuffer_ppm(const char* path) const {
    if (!path || !impl_->initialized) return false;

    // Wait for GSP to finish transferring the last C3D frame to the top framebuffer.
    gspWaitForVBlank();

    ::u16 fb_w = 0, fb_h = 0;
    const ::u8* fb = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, &fb_w, &fb_h);
    if (!fb || fb_w != 240 || fb_h != 400) return false;

    std::FILE* fp = std::fopen(path, "wb");
    if (!fp) return false;

    constexpr int kOutW = 400;
    constexpr int kOutH = 240;
    std::fprintf(fp, "P6\n%d %d\n255\n", kOutW, kOutH);

    // 3DS top framebuffer is 240x400 BGR8 rotated 90 deg CCW.
    std::vector<rd::u8> row_rgb(static_cast<std::size_t>(kOutW) * 3u);
    for (int y = 0; y < kOutH; ++y) {
        const int src_col = (kOutH - 1) - y;
        for (int x = 0; x < kOutW; ++x) {
            const ::u8* px = fb + (static_cast<std::size_t>(x) * 240u + static_cast<std::size_t>(src_col)) * 3u;
            row_rgb[static_cast<std::size_t>(x) * 3u + 0u] = px[2]; // R
            row_rgb[static_cast<std::size_t>(x) * 3u + 1u] = px[1]; // G
            row_rgb[static_cast<std::size_t>(x) * 3u + 2u] = px[0]; // B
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

inline void wait_gpu_idle() noexcept {
    // Wait for any queued PICA200/GX commands to finish before freeing GPU-referenced buffers.
    if (C3D_FrameBegin(0)) {
        C3D_FrameEnd(0);
    }
}

} // namespace rd::ctr
