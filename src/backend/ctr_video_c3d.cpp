#include "backend/ctr_video_c3d.hpp"

#include "backend/ctr_gpu_queue.hpp"
#include "backend/ctr_log.hpp"
#include "backend/ctr_texture_page.hpp"

#include <rd/enhanced/lut_blend.hpp>

#include <3ds.h>
#include <citro2d.h>
#include <citro3d.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

extern "C" {
// Offset 0 of citro3d's C3D_Context is gxCmdQueue_s (verified from libcitro3d renderqueue.o).
extern gxCmdQueue_s __C3D_Context;
}

namespace rd::ctr {
namespace gpu {
namespace {

// citro3d owns one global queue. Keep its private layout dependency in this
// translation unit, and share one terminal error across all renderer lifetimes.
std::atomic<bool> failed{false};

bool fail(const char* reason) noexcept {
    if (failed.exchange(true)) return false;
    const auto& q = __C3D_Context;
    log_printf("GPU_HANG", "%s | gxq num=%u cur=%u last=%u cmdbuf=%.1f%%", reason,
               static_cast<unsigned>(q.numEntries), static_cast<unsigned>(q.curEntry),
               static_cast<unsigned>(q.lastEntry), static_cast<double>(C3D_GetCmdBufUsage()) * 100.0);
    if (q.entries) {
        const unsigned n = std::min<unsigned>(q.numEntries, 32u);
        for (unsigned i = 0; i < n; ++i) {
            const auto& e = q.entries[i];
            log_printf("GPU_HANG", "  gx[%u] type=%u a0=0x%08lx a1=0x%08lx a2=0x%08lx",
                       i, static_cast<unsigned>(e.type), static_cast<unsigned long>(e.args[0]),
                       static_cast<unsigned long>(e.args[1]), static_cast<unsigned long>(e.args[2]));
        }
    }
    return false;
}

// A timed gxCmdQueueWait itself sleeps in gspWaitForAnyEvent. Use only
// nonblocking probes so the watchdog still fires if GSP stops signalling.
template <class Ready>
bool wait_until(Ready ready, const char* reason) noexcept {
    if (hung()) return false;
    if (ready()) return true;
    const ::u64 start = svcGetSystemTick();
    do {
        if (svcGetSystemTick() - start >= 3ull * SYSCLOCK_ARM11) return fail(reason);
        svcSleepThread(200'000);
        if (hung()) return false;
    } while (!ready());
    return true;
}

bool idle_now() noexcept {
    return gxCmdQueueWait(&__C3D_Context, 0);
}

bool wait_top_vblank0(::u32 before) noexcept {
    return wait_until([=] { return C3D_FrameCounter(0) != before; }, "VBlank0 timeout (3000ms)");
}

bool begin_frame() noexcept {
    if (!wait_idle()) return false;
    return C3D_FrameBegin(C3D_FRAME_NONBLOCK) || fail("C3D_FrameBegin failed");
}

} // namespace

bool hung() noexcept {
    return failed.load();
}

bool wait_idle() noexcept {
    return wait_until(idle_now, "GX queue timeout (3000ms)");
}

bool upload_tex_2d(C3D_Tex& tex, std::uint16_t tw, std::uint16_t th, GPU_TEXCOLOR fmt,
                   const void* morton_src, std::size_t bytes, GPU_TEXTURE_WRAP_PARAM wrap,
                   GPU_TEXTURE_FILTER_PARAM filter, bool& out_in_vram) {
    constexpr std::size_t kVramReserveBytes = 512u * 1024u;
    if (hung()) return false;
    out_in_vram = vramSpaceFree() >= bytes + kVramReserveBytes && C3D_TexInitVRAM(&tex, tw, th, fmt);
    if (!out_in_vram && !C3D_TexInit(&tex, tw, th, fmt)) return false;
    C3D_TexSetWrap(&tex, wrap, wrap);
    C3D_TexSetFilter(&tex, filter, filter);
    if (!out_in_vram) {
        std::memcpy(tex.data, morton_src, bytes);
        GSPGPU_FlushDataCache(tex.data, static_cast<::u32>(bytes));
        return true;
    }

    // Outside a frame C3D_TexLoadImage can block forever on queue/PPF waits.
    // In a transfer-only frame it just enqueues a GX copy. No target is
    // drawn and only the explicitly flushed staging data is consumed.
    if (!begin_frame()) return false;
    GSPGPU_FlushDataCache(const_cast<void*>(morton_src), static_cast<::u32>(bytes));
    C3D_TexLoadImage(&tex, morton_src, GPU_TEXFACE_2D, 0);
    C3D_FrameEnd(GX_CMDLIST_FLUSH);
    return wait_idle();
}

} // namespace gpu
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

inline uint32_t pack_rgba8_blend(const rd::enhanced::LutBlendEntry& e) noexcept {
    const auto to8 = [](float v) -> uint32_t {
        const int q = static_cast<int>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f));
        return static_cast<uint32_t>(std::clamp(q, 0, 255));
    };
    return (to8(e.add_r) << 24) | (to8(e.add_g) << 16) | (to8(e.add_b) << 8) | to8(e.mul);
}

inline rd::u64 ticks_to_ns(::u64 ticks) noexcept {
    const rd::u64 secs = ticks / SYSCLOCK_ARM11;
    const rd::u64 rem = ticks % SYSCLOCK_ARM11;
    return secs * 1'000'000'000ull + (rem * 1'000'000'000ull) / SYSCLOCK_ARM11;
}

} // namespace

struct CtrVideoC3d::Impl {
    bool initialized = false;
    C3D_RenderTarget* top_target = nullptr;
    C3D_RenderTarget* top_target_right = nullptr;
    C3D_RenderTarget* bottom_target = nullptr;
    bool stereo_enabled = false;
    BottomDrawFn bottom_drawer;
    C3D_Tex tex{};
    bool tex_valid = false;
    Tex3DS_SubTexture subtex{};
    uint16_t* staging[2] = {nullptr, nullptr};
    int buf_idx = 0;

    // Single-buffered linear RGBA8 HUD overlay (updated only after C3D_FrameBegin when
    // PICA200 is 100% idle; encodes .PAN (add_rgb, mul) for authentic glass highlights & wipe).
    C3D_Tex hud_tex{};
    bool hud_tex_valid = false;
    Tex3DS_SubTexture hud_subtex{};
    rd::u32 hud_w = 0;
    rd::u32 hud_h = 0;
    uint16_t hud_tex_w = 0;
    uint16_t hud_tex_h = 0;
    bool hud_has_data = false;
    std::array<rd::hal::RgbColor, 256> hud_last_palette{};
    std::array<rd::enhanced::LutBlendEntry, 256> hud_pan_blend{};
    std::array<uint32_t, 256> hud_pal8888{};
    const rd::u8* hud_last_lut_ptr = nullptr;
    bool hud_palette_valid = false;
    std::vector<uint8_t> hud_tile_nonempty;
    double pending_hud_conv_ms = 0.0;

    bool suppress_present = false;
    bool prev_pica_submitted = false;
    ::u32 prev_vb_at_submit = 0;
    rd::u64 last_submit_ns = 0;
    float last_gpu_draw_ms = 0.0f;
    rd::u32 tear_guard_count = 0;

    std::array<rd::hal::RgbColor, 256> last_palette{};
    std::array<uint16_t, 256> pal565{};
    bool palette_valid = false;

    rd::u32 width = 0;
    rd::u32 height = 0;
    uint16_t tex_w = 0;
    uint16_t tex_h = 0;
    bool wide_aspect = true;
    bool linear_filter = true;
    rd::u64 present_count = 0;
    double last_present_ms = 0.0;
    double last_conv_ms = 0.0;
    double last_sync_ms = 0.0;

    void release_hud_surface_unlocked() {
        if (hud_tex_valid) {
            C3D_TexDelete(&hud_tex);
            hud_tex_valid = false;
        }
        hud_palette_valid = false;
        hud_last_lut_ptr = nullptr;
        hud_tile_nonempty.clear();
        hud_w = 0;
        hud_h = 0;
        hud_tex_w = 0;
        hud_tex_h = 0;
        hud_has_data = false;
    }

    bool release_surface() {
        if (hud_tex_valid || tex_valid || staging[0] || staging[1]) {
            if (!gpu::wait_idle()) return false;
            C3D_TexBind(0, nullptr);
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
        return true;
    }

    void apply_filter() {
        const GPU_TEXTURE_FILTER_PARAM f = linear_filter ? GPU_LINEAR : GPU_NEAREST;
        if (tex_valid) C3D_TexSetFilter(&tex, f, f);
        if (hud_tex_valid) {
            C3D_TexSetFilter(&hud_tex, f, f);
        }
    }

    bool ensure_hud_surface(rd::u32 w, rd::u32 h) {
        if (hud_tex_valid && hud_w == w && hud_h == h) return true;
        // Called only by commit_sync_fn, after the previous frame drained.
        if (hud_tex_valid) C3D_TexBind(0, nullptr);
        release_hud_surface_unlocked();
        const uint16_t tw = next_pow2(w);
        const uint16_t th = next_pow2(h);
        const GPU_TEXTURE_FILTER_PARAM f = linear_filter ? GPU_LINEAR : GPU_NEAREST;
        if (!C3D_TexInit(&hud_tex, tw, th, GPU_RGBA8)) {
            log_printf("VIDEO", "ERROR: hud_tex C3D_TexInit(%ux%u RGBA8) failed (lin_free=%lu KiB)",
                       static_cast<unsigned>(tw), static_cast<unsigned>(th),
                       static_cast<unsigned long>(linearSpaceFree() / 1024u));
            return false;
        }
        C3D_TexSetWrap(&hud_tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
        C3D_TexSetFilter(&hud_tex, f, f);
        const std::size_t texels = std::size_t(tw) * std::size_t(th);
        uint32_t* dst32 = static_cast<uint32_t*>(hud_tex.data);
        std::fill_n(dst32, texels, uint32_t{0x000000FFu}); // Transparent (add=0, mul=1.0)
        GSPGPU_FlushDataCache(hud_tex.data, static_cast<::u32>(texels * sizeof(uint32_t)));
        log_printf("VIDEO", "hud_surface %lux%lu (tex %ux%u RGBA8, lin_free=%lu KiB)",
                   static_cast<unsigned long>(w), static_cast<unsigned long>(h),
                   static_cast<unsigned>(tw), static_cast<unsigned>(th),
                   static_cast<unsigned long>(linearSpaceFree() / 1024u));
        hud_tex_valid = true;
        hud_w = w;
        hud_h = h;
        hud_tex_w = tw;
        hud_tex_h = th;
        const std::size_t tiles_x_act = (std::size_t(w) + 7u) >> 3;
        const std::size_t tiles_y_act = (std::size_t(h) + 7u) >> 3;
        hud_tile_nonempty.assign(tiles_x_act * tiles_y_act, uint8_t{1});
        hud_subtex.width = static_cast<::u16>(w);
        hud_subtex.height = static_cast<::u16>(h);
        hud_subtex.left = 0.0f;
        hud_subtex.right = static_cast<float>(w) / static_cast<float>(tw);
        hud_subtex.top = 1.0f;
        hud_subtex.bottom = 1.0f - static_cast<float>(h) / static_cast<float>(th);
        return true;
    }

    static constexpr ::u32 kTopClearRgb565 = 0x0000u;
    static constexpr ::u32 kBottomClearRgb565 = ((16u >> 3) << 11) | ((20u >> 2) << 5) | (28u >> 3);

    static constexpr ::u32 kDisplayTransferFlagsRgb565 =
        GX_TRANSFER_FLIP_VERT(0) |
        GX_TRANSFER_OUT_TILED(0) |
        GX_TRANSFER_RAW_COPY(0) |
        GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGB565) |
        GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB565) |
        GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO);

    void draw_top_and_bottom() {
        // Clear top_target before C2D_Prepare() writes GPU commands to the command list.
        C3D_RenderTargetClear(top_target, C3D_CLEAR_ALL, kTopClearRgb565, 0);

        // Defensively restore citro2d program, alpha-test, and standard alpha-blend state
        // so no PICA200 3D state can ever leak into menu, pause, or bottom-screen frames.
        C2D_Prepare();
        C3D_AlphaTest(false, GPU_ALWAYS, 0);
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA,
                       GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA);

        C2D_SceneBegin(top_target);
        if (tex_valid && width > 0 && height > 0) {
            // Keep 2D software screens (Language, Intro CDP, Pause) aspect-correct 4:3 centered.
            const float x = 40.0f;
            const float y = 0.0f;
            const float dest_w = 320.0f;
            const float dest_h = 240.0f;
            const C2D_Image img{&tex, &subtex};
            C2D_DrawImageAt(img, x, y, 0.5f, nullptr,
                            dest_w / static_cast<float>(width),
                            dest_h / static_cast<float>(height));
        }

        if (bottom_target && bottom_drawer) {
            C2D_Flush();
            C3D_FrameSplit(0);
            C3D_RenderTargetClear(bottom_target, C3D_CLEAR_ALL, kBottomClearRgb565, 0);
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
    // Match native LCD framebuffer format to GPU_RB_RGB565 so real-HW PPF does a
    // supported same-format RGB565->RGB565 DisplayTransfer (up-converting RGB565->RGB8 is invalid on HW).
    gfxSetScreenFormat(GFX_TOP, GSP_RGB565_OES);
    gfxSetScreenFormat(GFX_BOTTOM, GSP_RGB565_OES);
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
    impl_->top_target = C3D_RenderTargetCreate(240, 400, GPU_RB_RGB565, GPU_RB_DEPTH16);
    impl_->bottom_target = C3D_RenderTargetCreate(240, 320, GPU_RB_RGB565, GPU_RB_DEPTH16);
    if (!impl_->top_target || !impl_->bottom_target) {
        log_printf("VIDEO", "ERROR: C3D_RenderTargetCreate failed (top=%d bot=%d)",
                   impl_->top_target ? 1 : 0, impl_->bottom_target ? 1 : 0);
        if (impl_->top_target) C3D_RenderTargetDelete(impl_->top_target);
        if (impl_->bottom_target) C3D_RenderTargetDelete(impl_->bottom_target);
        C2D_Fini();
        C3D_Fini();
        impl_->top_target = nullptr;
        impl_->bottom_target = nullptr;
        return false;
    }
    C3D_RenderTargetSetOutput(impl_->top_target, GFX_TOP, GFX_LEFT, Impl::kDisplayTransferFlagsRgb565);
    C3D_RenderTargetSetOutput(impl_->bottom_target, GFX_BOTTOM, GFX_LEFT, Impl::kDisplayTransferFlagsRgb565);

    // Optional right-eye stereo target (192 KiB RGB565 color ONLY; borrows top_target's DEPTH16).
    impl_->top_target_right = C3D_RenderTargetCreate(240, 400, GPU_RB_RGB565, C3D_DEPTHTYPE(-1));
    if (impl_->top_target_right) {
        C3D_FrameBufDepth(&impl_->top_target_right->frameBuf,
                          impl_->top_target->frameBuf.depthBuf, GPU_RB_DEPTH16);
        C3D_RenderTargetSetOutput(impl_->top_target_right, GFX_TOP, GFX_RIGHT,
                                  Impl::kDisplayTransferFlagsRgb565);
    }

    impl_->initialized = true;
    log_printf("VIDEO",
               "citro3d/citro2d opened (fmt=RGB565/D16, top_r=%d, cmdbuf=%lu KiB, lin_free=%lu KiB, vram_free=%lu KiB)",
               impl_->top_target_right ? 1 : 0,
               static_cast<unsigned long>((C3D_DEFAULT_CMDBUF_SIZE * 4) / 1024u),
               static_cast<unsigned long>(linearSpaceFree() / 1024u),
               static_cast<unsigned long>(vramSpaceFree() / 1024u));
    return true;
}

void CtrVideoC3d::on_suspend() noexcept {
    if (!impl_ || !impl_->initialized) return;
    wait_idle();
    impl_->prev_pica_submitted = false;
    impl_->prev_vb_at_submit = 0;
}

bool CtrVideoC3d::wait_idle() noexcept {
    return !impl_ || !impl_->initialized || gpu::wait_idle();
}

void CtrVideoC3d::close() {
    if (!impl_ || !impl_->initialized) return;
    impl_->bottom_drawer = nullptr;
    // C3D_Fini waits indefinitely. On timeout leave GPU allocations to the
    // OS at process exit, since a stalled queue may still reference them.
    if (!wait_idle() || !impl_->release_surface()) return;
    // Detach borrowed DEPTH16 pointer before C3D_Fini() deletes render targets so it is not double-freed.
    if (impl_->top_target_right) {
        C3D_FrameBufDepth(&impl_->top_target_right->frameBuf, nullptr, GPU_RB_DEPTH16);
    }
    if (impl_->stereo_enabled) {
        gfxSet3D(false);
        impl_->stereo_enabled = false;
    }
    C2D_Fini();
    C3D_Fini();
    gfxSetScreenFormat(GFX_TOP, GSP_BGR8_OES);
    gfxSetScreenFormat(GFX_BOTTOM, GSP_BGR8_OES);
    impl_->top_target = nullptr;
    impl_->top_target_right = nullptr;
    impl_->bottom_target = nullptr;
    impl_->prev_pica_submitted = false;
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

void CtrVideoC3d::update_hud_overlay(const rd::hal::FrameView& frame,
                                     std::span<const rd::u8> panel_lookup) {
    if (!impl_->initialized || !frame.palette || frame.width == 0 || frame.height == 0) return;
    if (frame.pitch_bytes < frame.width ||
        frame.pixels.size() < std::size_t(frame.pitch_bytes) * frame.height) {
        return;
    }
    if (!impl_->ensure_hud_surface(frame.width, frame.height)) return;

    const ::u64 t0 = svcGetSystemTick();

    const rd::u8* lut_ptr = (panel_lookup.size() >= 65536) ? panel_lookup.data() : nullptr;
    if (!impl_->hud_palette_valid || impl_->hud_last_lut_ptr != lut_ptr ||
        std::memcmp(impl_->hud_last_palette.data(), frame.palette->data(),
                    sizeof(impl_->hud_last_palette)) != 0) {
        impl_->hud_last_palette = *frame.palette;
        impl_->hud_last_lut_ptr = lut_ptr;
        if (lut_ptr) {
            rd::enhanced::fit_lut_blend_table(panel_lookup, impl_->hud_last_palette,
                                              impl_->hud_pan_blend);
            impl_->hud_pan_blend[0] = {0.0f, 0.0f, 0.0f, 1.0f};
            for (std::size_t i = 0; i < 256; ++i) {
                impl_->hud_pal8888[i] = pack_rgba8_blend(impl_->hud_pan_blend[i]);
            }
        } else {
            impl_->hud_pal8888[0] = 0x000000FFu;
            for (std::size_t i = 1; i < 256; ++i) {
                const auto c = impl_->hud_last_palette[i];
                impl_->hud_pal8888[i] =
                    (uint32_t(c.r) << 24) | (uint32_t(c.g) << 16) | (uint32_t(c.b) << 8);
            }
        }
        impl_->hud_palette_valid = true;
        std::fill(impl_->hud_tile_nonempty.begin(), impl_->hud_tile_nonempty.end(), uint8_t{1});
    }

    const uint32_t* pal = impl_->hud_pal8888.data();
    const uint32_t clear_px = pal[0];
    uint32_t* dst = static_cast<uint32_t*>(impl_->hud_tex.data);
    const rd::u8* src_base = frame.pixels.data();
    const rd::u32 w = impl_->hud_w;
    const rd::u32 h = impl_->hud_h;
    const rd::u32 pitch = frame.pitch_bytes;
    const std::size_t tiles_x_tex = std::size_t(impl_->hud_tex_w) >> 3;
    const std::size_t tiles_x_act = (std::size_t(w) + 7u) >> 3;
    const std::size_t tiles_y_act = (std::size_t(h) + 7u) >> 3;
    uint8_t* tile_flags = impl_->hud_tile_nonempty.data();

    std::size_t dirty_ty_min = tiles_y_act;
    std::size_t dirty_ty_max = 0;

    // Direct CPU 8x8 Morton swizzle into linear RGBA8 texture with fast empty-tile skip.
    if ((w & 7u) == 0 && (h & 7u) == 0) {
        for (std::size_t ty = 0; ty < tiles_y_act; ++ty) {
            uint32_t* tile_row = dst + ty * tiles_x_tex * 64u;
            const std::size_t sy_base = ty * 8u;
            uint8_t* flag_row = tile_flags + ty * tiles_x_act;
            bool row_dirty = false;
            for (std::size_t tx = 0; tx < tiles_x_act; ++tx) {
                const std::size_t sx_base = tx * 8u;
                uint32_t any = 0;
                for (std::size_t ly = 0; ly < 8u; ++ly) {
                    const rd::u8* srow = src_base + (sy_base + ly) * pitch + sx_base;
                    uint32_t w0 = 0, w1 = 0;
                    std::memcpy(&w0, srow, 4);
                    std::memcpy(&w1, srow + 4, 4);
                    any |= w0 | w1;
                }
                uint32_t* tile = tile_row + tx * 64u;
                if (any == 0) {
                    if (flag_row[tx] != 0) {
                        std::fill_n(tile, 64u, clear_px);
                        flag_row[tx] = 0;
                        row_dirty = true;
                    }
                    continue;
                }
                for (std::size_t ly = 0; ly < 8u; ++ly) {
                    const rd::u8* srow = src_base + (sy_base + ly) * pitch + sx_base;
                    const rd::u8* mrow = kMortonLut.data() + ly * 8u;
                    for (std::size_t lx = 0; lx < 8u; ++lx) {
                        tile[mrow[lx]] = pal[srow[lx]];
                    }
                }
                flag_row[tx] = 1;
                row_dirty = true;
            }
            if (row_dirty) {
                if (ty < dirty_ty_min) dirty_ty_min = ty;
                dirty_ty_max = ty;
            }
        }
    } else {
        for (std::size_t ty = 0; ty < tiles_y_act; ++ty) {
            uint32_t* tile_row = dst + ty * tiles_x_tex * 64u;
            const std::size_t sy_base = ty * 8u;
            for (std::size_t tx = 0; tx < tiles_x_act; ++tx) {
                uint32_t* tile = tile_row + tx * 64u;
                const std::size_t sx_base = tx * 8u;
                for (std::size_t ly = 0; ly < 8u; ++ly) {
                    const std::size_t sy = sy_base + ly;
                    const rd::u8* mrow = kMortonLut.data() + ly * 8u;
                    for (std::size_t lx = 0; lx < 8u; ++lx) {
                        const std::size_t sx = sx_base + lx;
                        tile[mrow[lx]] = (sy < h && sx < w)
                                             ? pal[src_base[sy * pitch + sx]]
                                             : clear_px;
                    }
                }
            }
        }
        dirty_ty_min = 0;
        dirty_ty_max = tiles_y_act - 1u;
    }

    if (dirty_ty_min <= dirty_ty_max) {
        uint32_t* flush_ptr = dst + dirty_ty_min * tiles_x_tex * 64u;
        const std::size_t flush_bytes =
            (dirty_ty_max - dirty_ty_min + 1u) * tiles_x_tex * 64u * sizeof(uint32_t);
        GSPGPU_FlushDataCache(flush_ptr, static_cast<::u32>(flush_bytes));
    }

    const ::u64 t1 = svcGetSystemTick();
    impl_->pending_hud_conv_ms =
        static_cast<double>(t1 - t0) * 1000.0 / static_cast<double>(SYSCLOCK_ARM11);
    impl_->hud_has_data = true;
}

bool CtrVideoC3d::present_pica_race(
    const std::function<bool()>& prepare_async_fn,
    const std::function<void()>& commit_sync_fn,
    const std::function<void(float eye_slider, bool flip_vbo)>& draw_3d_fn, bool draw_hud,
    bool redraw_bottom, bool clear_color, const std::function<void()>& post_submit_fn,
    const std::function<void()>& draw_bottom_hud_fn) {
    if (!impl_->initialized || gpu::hung() || !prepare_async_fn || !draw_3d_fn) return false;

    const float slider = std::clamp(osGet3DSliderState(), 0.0f, 1.0f);
    const bool stereo_active = (slider > 0.01f) && (impl_->top_target_right != nullptr);

    // Overlap CPU preparation of frame N (into the idle double-buffered dyn_vbo) with
    // PICA200 rasterization of frame N-1 before waiting for the GPU queue to go idle.
    if (!prepare_async_fn()) return false;

    const ::u64 t_wait0 = svcGetSystemTick();

    // 2. Wait for top-screen VBlank0 so Frame N-1 swaps cleanly onto the LCD and FB[back] is free.
    bool vb_already_passed = false;
    if (impl_->prev_pica_submitted) {
        vb_already_passed = (C3D_FrameCounter(0) != impl_->prev_vb_at_submit);
        if (!gpu::wait_top_vblank0(impl_->prev_vb_at_submit)) return false;
    }

    // 3. Ensure Frame N-1's GPU queue completed (normally 0 ms wait since GPU started at t ~ 1 ms).
    //    If PICA200 was still busy at/after VBlank0 (or took > 14.5 ms when CPU arrived late),
    //    wait one more VBlank0 so GX_DisplayTransfer never overwrites the live scanning front buffer.
    const bool gpu_done_now = gpu::idle_now();
    if (!gpu_done_now && !wait_idle()) return false;
    if (impl_->prev_pica_submitted) {
        const float gpu_ms = C3D_GetDrawingTime();
        impl_->last_gpu_draw_ms = gpu_ms;
        if (!gpu_done_now || (vb_already_passed && gpu_ms > 14.5f)) {
            if (!gpu::wait_top_vblank0(C3D_FrameCounter(0))) return false;
            ++impl_->tear_guard_count;
        }
    }
    if (!gpu::begin_frame()) return false;

    const ::u64 t_wait1 = svcGetSystemTick();

    // PICA200 is now 100% idle: switch hardware 3D barrier cleanly if slider crossed threshold,
    // then commit staged skid patches, filter changes, and dirty menu uploads.
    if (stereo_active != impl_->stereo_enabled) {
        gfxSet3D(stereo_active);
        impl_->stereo_enabled = stereo_active;
    }
    if (commit_sync_fn) commit_sync_fn();

    const ::u64 t_draw0 = svcGetSystemTick();

    // Left eye (or mono center when slider == 0).
    C3D_RenderTargetClear(impl_->top_target,
                          clear_color ? C3D_CLEAR_ALL : C3D_CLEAR_DEPTH,
                          Impl::kTopClearRgb565, 0);
    C3D_FrameDrawOn(impl_->top_target);

    draw_3d_fn(stereo_active ? -slider : 0.0f, !stereo_active);

    // Right eye when stereoscopic 3D slider > 0 (shares DEPTH16 with top_target).
    if (stereo_active) {
        C3D_FrameSplit(0);
        C3D_RenderTargetClear(impl_->top_target_right,
                              clear_color ? C3D_CLEAR_ALL : C3D_CLEAR_DEPTH,
                              Impl::kTopClearRgb565, 0);
        C3D_FrameDrawOn(impl_->top_target_right);
        draw_3d_fn(+slider, true);
    }

    // Switch back to citro2d only when drawing legacy HUD overlay or dirty bottom-screen UI.
    const bool need_bottom = redraw_bottom && impl_->bottom_target && impl_->bottom_drawer;
    const bool need_legacy_hud = draw_hud && impl_->hud_tex_valid && impl_->hud_has_data &&
                                 impl_->hud_w > 0 && impl_->hud_h > 0;
    if (need_legacy_hud || need_bottom) {
        // Flush PICA200 FB/early-depth caches and split 3D shader draw into its own
        // GX_ProcessCommandList before switching to citro2d's shader.
        C3D_FrameSplit(0);
        C2D_Prepare();
        if (need_legacy_hud) {
            const bool exact_1to1 = (impl_->hud_w == 320u && impl_->hud_h == 200u);
            const GPU_TEXTURE_FILTER_PARAM hud_filt =
                exact_1to1 ? GPU_NEAREST : (impl_->linear_filter ? GPU_LINEAR : GPU_NEAREST);
            C3D_TexSetFilter(&impl_->hud_tex, hud_filt, hud_filt);
            auto draw_legacy_on = [&](C3D_RenderTarget* tgt) {
                C2D_SceneBegin(tgt);
                C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
                C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_SRC_ALPHA, GPU_ZERO, GPU_ONE);
                // Composite 320x200 Pause/Results overlay at crisp 1:1 native pixels centered on 400x240.
                const float x = 40.0f;
                const float y = exact_1to1 ? 20.0f : 0.0f;
                const float scale_x = exact_1to1 ? 1.0f : (320.0f / static_cast<float>(impl_->hud_w));
                const float scale_y = exact_1to1 ? 1.0f : (240.0f / static_cast<float>(impl_->hud_h));
                const C2D_Image hud_img{&impl_->hud_tex, &impl_->hud_subtex};
                C2D_DrawImageAt(hud_img, x, y, 0.5f, nullptr, scale_x, scale_y);
                C2D_Flush();
            };
            draw_legacy_on(impl_->top_target);
            if (stereo_active) {
                draw_legacy_on(impl_->top_target_right);
            }
            C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA,
                           GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA);
            C3D_DepthTest(true, GPU_ALWAYS, GPU_WRITE_ALL);
        }

        if (need_bottom) {
            if (need_legacy_hud) {
                C3D_FrameSplit(0);
            }
            C3D_RenderTargetClear(impl_->bottom_target, C3D_CLEAR_ALL, Impl::kBottomClearRgb565, 0);
            C2D_SceneBegin(impl_->bottom_target);
            impl_->bottom_drawer();
            if (draw_bottom_hud_fn) {
                C2D_Flush();
                draw_bottom_hud_fn();
            }
        }
    }

    impl_->prev_vb_at_submit = C3D_FrameCounter(0);
    // Both renderers rely on citro3d's single linear-heap flush before the
    // queue runs. This covers both eyes, VBOs, indices and dirty menu tiles.
    // GX_CMDLIST_FLUSH alone is only safe on our separate DMA upload path.
    C3D_FrameEnd(0);
    impl_->prev_pica_submitted = true;
    const ::u64 t_draw1 = svcGetSystemTick();
    impl_->last_submit_ns = ticks_to_ns(t_draw1);

    // Return immediately while PICA200 rasterizes Frame N; run post_submit_fn (audio fill,
    // bottom UI telemetry rebuild) in parallel with PICA200 (excluded from GPU sync_ticks).
    if (post_submit_fn) post_submit_fn();

    const ::u64 sync_ticks = (t_wait1 - t_wait0) + (t_draw1 - t_draw0);
    const double sync_ms =
        static_cast<double>(sync_ticks) * 1000.0 / static_cast<double>(SYSCLOCK_ARM11);
    impl_->last_conv_ms = impl_->pending_hud_conv_ms;
    impl_->pending_hud_conv_ms = 0.0;
    impl_->last_sync_ms = sync_ms;
    impl_->last_present_ms = impl_->last_conv_ms + sync_ms;
    ++impl_->present_count;
    return true;
}

bool CtrVideoC3d::set_mode(rd::u32 width, rd::u32 height) {
    if (!impl_->initialized || gpu::hung() || width == 0 || height == 0 || width > 1024 || height > 1024) {
        return false;
    }
    if (impl_->tex_valid && impl_->width == width && impl_->height == height) {
        return true;
    }

    const uint16_t tw = next_pow2(width);
    const uint16_t th = next_pow2(height);

    if (!impl_->release_surface()) return false;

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
    if (!impl_->initialized || gpu::hung() || !frame.palette) return;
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
    impl_->prev_pica_submitted = false;
    if (!gpu::wait_top_vblank0(C3D_FrameCounter(0)) || !gpu::begin_frame()) return;
    if (impl_->stereo_enabled) {
        gfxSet3D(false);
        impl_->stereo_enabled = false;
    }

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
    impl_->last_submit_ns = ticks_to_ns(t1);
    constexpr double kMsPerTick = 1000.0 / static_cast<double>(SYSCLOCK_ARM11);
    impl_->last_conv_ms = static_cast<double>(t_conv - t0) * kMsPerTick;
    impl_->last_sync_ms = static_cast<double>(t1 - t_conv) * kMsPerTick;
    impl_->last_present_ms = static_cast<double>(t1 - t0) * kMsPerTick;

    impl_->buf_idx ^= 1;
    ++impl_->present_count;
}

void CtrVideoC3d::present_ui_only() {
    if (!impl_->initialized) return;
    impl_->prev_pica_submitted = false;
    if (!gpu::wait_top_vblank0(C3D_FrameCounter(0)) || !gpu::begin_frame()) return;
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
bool CtrVideoC3d::gpu_hung() const noexcept { return gpu::hung(); }
bool CtrVideoC3d::stereo_active() const noexcept { return impl_->stereo_enabled; }
rd::u32 CtrVideoC3d::mode_width() const noexcept { return impl_->width; }
rd::u32 CtrVideoC3d::mode_height() const noexcept { return impl_->height; }
rd::u64 CtrVideoC3d::present_count() const noexcept { return impl_->present_count; }
double CtrVideoC3d::last_present_ms() const noexcept { return impl_->last_present_ms; }
double CtrVideoC3d::last_conv_ms() const noexcept { return impl_->last_conv_ms; }
double CtrVideoC3d::last_sync_ms() const noexcept { return impl_->last_sync_ms; }
rd::u32 CtrVideoC3d::vblank_counter() const noexcept { return C3D_FrameCounter(0); }
rd::u64 CtrVideoC3d::last_submit_ns() const noexcept { return impl_->last_submit_ns; }
float CtrVideoC3d::last_gpu_draw_ms() const noexcept { return impl_->last_gpu_draw_ms; }
rd::u32 CtrVideoC3d::consume_tear_guards() noexcept {
    const rd::u32 c = impl_->tear_guard_count;
    impl_->tear_guard_count = 0;
    return c;
}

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

bool CtrVideoC3d::save_top_framebuffer_ppm(const char* path, bool right_eye) const {
    if (!path || !impl_->initialized || (right_eye && !stereo_active())) return false;

    // Wait for GSP to finish transferring the last C3D frame to the top framebuffer.
    if (!gpu::wait_idle() || !gpu::wait_top_vblank0(C3D_FrameCounter(0))) return false;

    ::u16 fb_w = 0, fb_h = 0;
    ::u8* fb = gfxGetFramebuffer(GFX_TOP, right_eye ? GFX_RIGHT : GFX_LEFT, &fb_w, &fb_h);
    if (!fb || fb_w != 240 || fb_h != 400) return false;
    const bool is_565 = (gfxGetScreenFormat(GFX_TOP) == GSP_RGB565_OES);
    GSPGPU_InvalidateDataCache(fb, 240u * 400u * (is_565 ? 2u : 3u));

    std::FILE* fp = std::fopen(path, "wb");
    if (!fp) return false;

    constexpr int kOutW = 400;
    constexpr int kOutH = 240;
    std::fprintf(fp, "P6\n%d %d\n255\n", kOutW, kOutH);

    // 3DS top framebuffer is 240x400 rotated 90 deg CCW (RGB565 or BGR8).
    std::vector<rd::u8> row_rgb(static_cast<std::size_t>(kOutW) * 3u);
    const uint16_t* fb16 = reinterpret_cast<const uint16_t*>(fb);
    for (int y = 0; y < kOutH; ++y) {
        const int src_col = (kOutH - 1) - y;
        for (int x = 0; x < kOutW; ++x) {
            const std::size_t idx = static_cast<std::size_t>(x) * 240u + static_cast<std::size_t>(src_col);
            if (is_565) {
                const uint16_t px = fb16[idx];
                row_rgb[static_cast<std::size_t>(x) * 3u + 0u] = static_cast<rd::u8>(((px >> 11) & 0x1Fu) * 255u / 31u);
                row_rgb[static_cast<std::size_t>(x) * 3u + 1u] = static_cast<rd::u8>(((px >> 5) & 0x3Fu) * 255u / 63u);
                row_rgb[static_cast<std::size_t>(x) * 3u + 2u] = static_cast<rd::u8>((px & 0x1Fu) * 255u / 31u);
            } else {
                const ::u8* px = fb + idx * 3u;
                row_rgb[static_cast<std::size_t>(x) * 3u + 0u] = px[2]; // R
                row_rgb[static_cast<std::size_t>(x) * 3u + 1u] = px[1]; // G
                row_rgb[static_cast<std::size_t>(x) * 3u + 2u] = px[0]; // B
            }
        }
        if (std::fwrite(row_rgb.data(), 1, row_rgb.size(), fp) != row_rgb.size()) {
            std::fclose(fp);
            return false;
        }
    }
    return std::fclose(fp) == 0;
}

bool CtrVideoC3d::capture_framebuffers_to_log(const char* tag) const {
    if (!impl_->initialized || !log_net_connected()) return false;
    const char* base = (tag && tag[0]) ? tag : "shot";

    if (!gpu::wait_idle() || !gpu::wait_top_vblank0(C3D_FrameCounter(0))) return false;

    auto send_screen = [&](gfxScreen_t screen, ::u16 expect_w, ::u16 expect_h, const char* suffix) -> bool {
        ::u16 w = 0, h = 0;
        ::u8* fb = gfxGetFramebuffer(screen, GFX_LEFT, &w, &h);
        if (!fb || w != expect_w || h != expect_h) return false;
        char full_tag[96];
        std::snprintf(full_tag, sizeof(full_tag), "%s_%s", base, suffix);
        const std::size_t npix = std::size_t(w) * std::size_t(h);
        if (gfxGetScreenFormat(screen) == GSP_RGB565_OES) {
            GSPGPU_InvalidateDataCache(fb, static_cast<::u32>(npix * 2u));
            std::vector<::u8> bgr(npix * 3u);
            const uint16_t* src16 = reinterpret_cast<const uint16_t*>(fb);
            for (std::size_t i = 0; i < npix; ++i) {
                const uint16_t px = src16[i];
                bgr[i * 3u + 0u] = static_cast<::u8>((px & 0x1Fu) * 255u / 31u);         // B
                bgr[i * 3u + 1u] = static_cast<::u8>(((px >> 5) & 0x3Fu) * 255u / 63u);  // G
                bgr[i * 3u + 2u] = static_cast<::u8>(((px >> 11) & 0x1Fu) * 255u / 31u); // R
            }
            return log_send_frame(full_tag, w, h, bgr.data(), static_cast<::u32>(bgr.size()));
        }
        const ::u32 bytes = static_cast<::u32>(npix * 3u);
        GSPGPU_InvalidateDataCache(fb, bytes);
        return log_send_frame(full_tag, w, h, fb, bytes);
    };

    const bool top_ok = send_screen(GFX_TOP, 240, 400, "top");
    if (top_ok) {
        send_screen(GFX_BOTTOM, 240, 320, "bottom");
    }
    return top_ok;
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
