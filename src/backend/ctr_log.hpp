#ifndef RD_CTR_LOG_HPP
#define RD_CTR_LOG_HPP

#include <rd/core/types.hpp>

namespace rd::ctr {

struct MemStats {
    rd::u32 heap_total_kib = 0;
    rd::u32 heap_used_kib = 0;
    rd::u32 linear_total_kib = 0;
    rd::u32 linear_free_kib = 0;
    rd::u32 vram_free_kib = 0;
};

MemStats query_mem_stats() noexcept;

void log_open(const char* path, bool rotate_prev = true) noexcept;
void log_close() noexcept;
void log_suspend_net() noexcept;
bool log_net_connected() noexcept;
bool log_poll_screenshot_request() noexcept;
bool log_send_frame(const char* tag, rd::u16 fb_w, rd::u16 fb_h,
                    const rd::u8* bgr24_data, rd::u32 byte_len) noexcept;

void log_printf(const char* tag, const char* fmt, ...) noexcept
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;

void log_net_printf(const char* tag, const char* fmt, ...) noexcept
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;

} // namespace rd::ctr

#endif // RD_CTR_LOG_HPP
