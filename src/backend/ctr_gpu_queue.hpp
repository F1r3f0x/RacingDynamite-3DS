#ifndef RD_CTR_GPU_QUEUE_HPP
#define RD_CTR_GPU_QUEUE_HPP

#include <3ds.h>
#include <citro3d.h>

#include <cstddef>
#include <cstdint>

namespace rd::ctr::gpu {

// A timeout is terminal. Never resubmit work, recycle DMA staging or release
// GPU-visible memory once the queue has failed to drain.
bool hung() noexcept;
bool wait_idle() noexcept;

// Upload a pre-swizzled texture outside the display frame and wait for DMA
// before the caller reuses staging. Fall back to FCRAM when VRAM is scarce.
bool upload_tex_2d(C3D_Tex& tex, std::uint16_t tw, std::uint16_t th, GPU_TEXCOLOR fmt,
                   const void* morton_src, std::size_t bytes, GPU_TEXTURE_WRAP_PARAM wrap,
                   GPU_TEXTURE_FILTER_PARAM filter, bool& out_in_vram);

} // namespace rd::ctr::gpu

#endif // RD_CTR_GPU_QUEUE_HPP
