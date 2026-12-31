#include "backend/ctr_log.hpp"

#include <3ds.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <malloc.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string>
#include <sys/stat.h>

namespace rd::ctr {
namespace {

constexpr std::size_t kSocAlign = 0x1000;
constexpr std::size_t kSocBufSize = 0x20000; // 128 KiB page-aligned SOC context

struct LogState {
    LightLock lock{};
    bool lock_init = false;
    std::FILE* fp = nullptr;
    ::u32* soc_buf = nullptr;
    bool soc_initialized = false;
    int sock = -1;
    int net_eagain_streak = 0;
    bool net_partial_line = false;
    ::u64 start_tick = 0;
    std::terminate_handler prev_terminate = nullptr;
};

LogState g_log{};

void make_parent_dirs(const char* file_path) noexcept {
    if (!file_path) return;
    const char* last_slash = std::strrchr(file_path, '/');
    if (!last_slash || last_slash == file_path) return;

    std::string dir(file_path, static_cast<std::size_t>(last_slash - file_path));
    struct stat st{};
    if (stat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) return;

    std::size_t pos = 0;
    const std::size_t colon = dir.find(":/");
    if (colon != std::string::npos) {
        pos = colon + 2;
    } else if (dir[0] == '/') {
        pos = 1;
    }

    while (pos <= dir.size()) {
        const std::size_t slash = dir.find('/', pos);
        const std::string prefix = (slash == std::string::npos) ? dir : dir.substr(0, slash);
        if (!prefix.empty()) {
            mkdir(prefix.c_str(), 0755);
        }
        if (slash == std::string::npos) break;
        pos = slash + 1;
    }
}

void close_net_unlocked() noexcept {
    if (g_log.sock >= 0) {
        ::close(g_log.sock);
        g_log.sock = -1;
    }
    g_log.net_eagain_streak = 0;
    g_log.net_partial_line = false;
    if (g_log.soc_initialized) {
        socExit();
        g_log.soc_initialized = false;
    }
    if (g_log.soc_buf) {
        std::free(g_log.soc_buf);
        g_log.soc_buf = nullptr;
    }
}

void write_file_line_unlocked(const char* tag, const char* msg) noexcept {
    if (!g_log.fp) return;
    const ::u64 elapsed_ms =
        (svcGetSystemTick() - g_log.start_tick) * 1000ULL / static_cast<::u64>(SYSCLOCK_ARM11);
    const unsigned long sec = static_cast<unsigned long>(elapsed_ms / 1000ULL);
    const unsigned long ms = static_cast<unsigned long>(elapsed_ms % 1000ULL);

    char line[576];
    const int n = std::snprintf(line, sizeof(line), "[+%04lu.%03lu][%s] %s\n",
                                sec, ms, tag ? tag : "LOG", msg ? msg : "");
    if (n <= 0) return;
    const std::size_t len = (static_cast<std::size_t>(n) < sizeof(line))
                                ? static_cast<std::size_t>(n)
                                : (sizeof(line) - 1u);
    std::fwrite(line, 1, len, g_log.fp);
    std::fflush(g_log.fp);
}

void try_connect_3dslink_unlocked() noexcept {
    // Only attempt when launched via 3dslink (SD card / Azahar leave __3dslink_host == 0).
    if (__3dslink_host.s_addr == 0) return;

    g_log.soc_buf = static_cast<::u32*>(memalign(kSocAlign, kSocBufSize));
    if (!g_log.soc_buf) return;

    if (R_FAILED(socInit(g_log.soc_buf, static_cast<::u32>(kSocBufSize)))) {
        std::free(g_log.soc_buf);
        g_log.soc_buf = nullptr;
        return;
    }
    g_log.soc_initialized = true;

    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        close_net_unlocked();
        return;
    }

    ::fcntl(fd, F_SETFL, O_NONBLOCK);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr = __3dslink_host;
    addr.sin_port = htons(LINK3DS_COMM_PORT);

    bool connected = false;
    int conn_errno = 0;
    int poll_rc = 0;
    int poll_revents = 0;
    int peer_errno = 0;

    if (::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0) {
        connected = true;
    } else {
        conn_errno = errno;
        if (conn_errno == EINPROGRESS) {
            pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLOUT;
            poll_rc = ::poll(&pfd, 1, 750);
            poll_revents = pfd.revents;
            if (poll_rc > 0) {
                // Verify handshake completion via getpeername() instead of libctru's
                // poll.h POLLERR/POLLHUP bits, which misclassify soc:U writable flags.
                sockaddr_in peer{};
                socklen_t peer_len = sizeof(peer);
                if (::getpeername(fd, reinterpret_cast<sockaddr*>(&peer), &peer_len) == 0) {
                    connected = true;
                } else {
                    peer_errno = errno;
                }
            }
        }
    }

    if (!connected) {
        char diag[160];
        std::snprintf(diag, sizeof(diag),
                      "3dslink log connect skipped (conn_errno=%d poll_rc=%d revents=0x%x peer_errno=%d)",
                      conn_errno, poll_rc, poll_revents, peer_errno);
        write_file_line_unlocked("NET", diag);
        ::close(fd);
        close_net_unlocked();
        return;
    }

    g_log.sock = fd;
    g_log.net_eagain_streak = 0;
    g_log.net_partial_line = false;
}

void send_line_unlocked(const char* line, std::size_t len) noexcept {
    if (g_log.sock < 0 || !line || len == 0u) return;

    std::size_t offset = 0u;
    if (g_log.net_partial_line) {
        const ssize_t nl = ::send(g_log.sock, "\n", 1, 0);
        if (nl == 1) {
            g_log.net_partial_line = false;
            g_log.net_eagain_streak = 0;
        } else if (nl == 0) {
            write_file_line_unlocked("NET", "log socket closed (sent=0)");
            ::close(g_log.sock);
            g_log.sock = -1;
            g_log.net_eagain_streak = 0;
            g_log.net_partial_line = false;
            return;
        } else {
            const int err = errno;
            if (err == EAGAIN || err == EWOULDBLOCK) {
                if (++g_log.net_eagain_streak >= 16) {
                    write_file_line_unlocked("NET", "log socket stalled (16x EAGAIN); closing");
                    ::close(g_log.sock);
                    g_log.sock = -1;
                    g_log.net_eagain_streak = 0;
                    g_log.net_partial_line = false;
                }
            } else {
                char diag[96];
                std::snprintf(diag, sizeof(diag), "log socket send error (sent=%d errno=%d); closing",
                              static_cast<int>(nl), err);
                write_file_line_unlocked("NET", diag);
                ::close(g_log.sock);
                g_log.sock = -1;
                g_log.net_eagain_streak = 0;
                g_log.net_partial_line = false;
            }
            return;
        }
    }

    // Socket is already O_NONBLOCK via fcntl; pass 0 flags to avoid soc:U sendto flag quirks.
    while (offset < len) {
        const ssize_t sent = ::send(g_log.sock, line + offset, len - offset, 0);
        if (sent > 0) {
            offset += static_cast<std::size_t>(sent);
            g_log.net_eagain_streak = 0;
            g_log.net_partial_line = (offset < len);
            continue;
        }
        if (sent == 0) {
            write_file_line_unlocked("NET", "log socket closed (sent=0)");
            ::close(g_log.sock);
            g_log.sock = -1;
            g_log.net_eagain_streak = 0;
            g_log.net_partial_line = false;
            return;
        }
        const int err = errno;
        if (err == EAGAIN || err == EWOULDBLOCK) {
            if (++g_log.net_eagain_streak >= 16) {
                write_file_line_unlocked("NET", "log socket stalled (16x EAGAIN); closing");
                ::close(g_log.sock);
                g_log.sock = -1;
                g_log.net_eagain_streak = 0;
                g_log.net_partial_line = false;
            }
            return;
        }
        char diag[96];
        std::snprintf(diag, sizeof(diag), "log socket send error (sent=%d errno=%d); closing",
                      static_cast<int>(sent), err);
        write_file_line_unlocked("NET", diag);
        ::close(g_log.sock);
        g_log.sock = -1;
        g_log.net_eagain_streak = 0;
        g_log.net_partial_line = false;
        return;
    }
    g_log.net_partial_line = false;
}

void write_line_unlocked(const char* tag, const char* msg) noexcept {
    if (!g_log.fp && g_log.sock < 0) return;
    const ::u64 elapsed_ms =
        (svcGetSystemTick() - g_log.start_tick) * 1000ULL / static_cast<::u64>(SYSCLOCK_ARM11);
    const unsigned long sec = static_cast<unsigned long>(elapsed_ms / 1000ULL);
    const unsigned long ms = static_cast<unsigned long>(elapsed_ms % 1000ULL);

    char line[576];
    const int n = std::snprintf(line, sizeof(line), "[+%04lu.%03lu][%s] %s\n",
                                sec, ms, tag ? tag : "LOG", msg ? msg : "");
    if (n <= 0) return;
    const std::size_t len = (static_cast<std::size_t>(n) < sizeof(line))
                                ? static_cast<std::size_t>(n)
                                : (sizeof(line) - 1u);
    const bool is_stat = (tag && std::strcmp(tag, "STAT") == 0);
    if (g_log.fp && !is_stat) {
        std::fwrite(line, 1, len, g_log.fp);
        std::fflush(g_log.fp);
    }
    send_line_unlocked(line, len);
}

[[noreturn]] void terminate_hook() noexcept {
    // Avoid heap allocations in the terminate handler (may have been triggered by std::bad_alloc).
    if (g_log.fp || g_log.sock >= 0) {
        const MemStats m = query_mem_stats();
        char msg[256];
        std::snprintf(msg, sizeof(msg),
                      "std::terminate called (likely std::bad_alloc or uncaught exception) | "
                      "heap=%lu/%lu KiB lin_free=%lu/%lu KiB vram_free=%lu KiB",
                      static_cast<unsigned long>(m.heap_used_kib),
                      static_cast<unsigned long>(m.heap_total_kib),
                      static_cast<unsigned long>(m.linear_free_kib),
                      static_cast<unsigned long>(m.linear_total_kib),
                      static_cast<unsigned long>(m.vram_free_kib));
        write_line_unlocked("FATAL", msg);
        if (g_log.fp) {
            std::fclose(g_log.fp);
            g_log.fp = nullptr;
        }
        if (g_log.sock >= 0) {
            ::close(g_log.sock);
            g_log.sock = -1;
        }
    }
    std::abort();
}

bool send_all_locked(const void* data, std::size_t len, rd::u32 timeout_ms) noexcept {
    if (g_log.sock < 0 || !data || len == 0) return false;
    const auto* ptr = static_cast<const rd::u8*>(data);
    std::size_t offset = 0;
    const ::u64 start_tick = svcGetSystemTick();
    const ::u64 timeout_ticks =
        static_cast<::u64>(timeout_ms) * (static_cast<::u64>(SYSCLOCK_ARM11) / 1000ULL);

    while (offset < len) {
        const std::size_t chunk = std::min<std::size_t>(4096u, len - offset);
        const ssize_t sent = ::send(g_log.sock, ptr + offset, chunk, 0);
        if (sent > 0) {
            offset += static_cast<std::size_t>(sent);
            g_log.net_eagain_streak = 0;
            continue;
        }
        if (sent == 0) {
            write_file_line_unlocked("NET", "frame send closed (sent=0)");
            ::close(g_log.sock);
            g_log.sock = -1;
            g_log.net_eagain_streak = 0;
            return false;
        }
        const int err = errno;
        if (err == EAGAIN || err == EWOULDBLOCK) {
            if ((svcGetSystemTick() - start_tick) >= timeout_ticks) {
                write_file_line_unlocked("NET", "frame send timed out; closing log socket");
                ::close(g_log.sock);
                g_log.sock = -1;
                g_log.net_eagain_streak = 0;
                return false;
            }
            svcSleepThread(2'000'000LL);
            continue;
        }
        char diag[96];
        std::snprintf(diag, sizeof(diag), "frame send error (errno=%d); closing log socket", err);
        write_file_line_unlocked("NET", diag);
        ::close(g_log.sock);
        g_log.sock = -1;
        g_log.net_eagain_streak = 0;
        return false;
    }
    return true;
}

} // namespace

MemStats query_mem_stats() noexcept {
    MemStats s{};
    const struct mallinfo mi = mallinfo();
    s.heap_total_kib = static_cast<rd::u32>(envGetHeapSize() / 1024u);
    s.heap_used_kib = static_cast<rd::u32>(static_cast<unsigned int>(mi.uordblks) / 1024u);
    s.linear_total_kib = static_cast<rd::u32>(envGetLinearHeapSize() / 1024u);
    s.linear_free_kib = static_cast<rd::u32>(linearSpaceFree() / 1024u);
    s.vram_free_kib = static_cast<rd::u32>(vramSpaceFree() / 1024u);
    return s;
}

void log_open(const char* path, bool rotate_prev) noexcept {
    if (!path || !path[0]) return;
    if (!g_log.lock_init) {
        LightLock_Init(&g_log.lock);
        g_log.lock_init = true;
    }

    LightLock_Lock(&g_log.lock);
    if (g_log.fp) {
        std::fflush(g_log.fp);
        std::fclose(g_log.fp);
        g_log.fp = nullptr;
    }
    close_net_unlocked();

    make_parent_dirs(path);
    if (rotate_prev) {
        struct stat st{};
        if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) {
            std::string prev(path);
            prev += ".prev";
            std::remove(prev.c_str());
            std::rename(path, prev.c_str());
        }
    }

    g_log.start_tick = svcGetSystemTick();
    g_log.fp = std::fopen(path, "wb");
    if (rotate_prev) {
        try_connect_3dslink_unlocked();
    }
    if (g_log.fp || g_log.sock >= 0) {
        g_log.prev_terminate = std::set_terminate(terminate_hook);
    }
    LightLock_Unlock(&g_log.lock);
}

void log_close() noexcept {
    if (!g_log.lock_init) return;
    LightLock_Lock(&g_log.lock);
    if (g_log.fp || g_log.sock >= 0) {
        std::set_terminate(g_log.prev_terminate);
        g_log.prev_terminate = nullptr;
    }
    if (g_log.fp) {
        std::fflush(g_log.fp);
        std::fclose(g_log.fp);
        g_log.fp = nullptr;
    }
    close_net_unlocked();
    LightLock_Unlock(&g_log.lock);
}

bool log_net_connected() noexcept {
    if (!g_log.lock_init) return false;
    LightLock_Lock(&g_log.lock);
    const bool ok = (g_log.sock >= 0);
    LightLock_Unlock(&g_log.lock);
    return ok;
}

bool log_poll_screenshot_request() noexcept {
    if (!g_log.lock_init) return false;
    LightLock_Lock(&g_log.lock);
    bool requested = false;
    if (g_log.sock >= 0) {
        char buf[16];
        const ssize_t n = ::recv(g_log.sock, buf, sizeof(buf), 0);
        if (n > 0) {
            for (ssize_t i = 0; i < n; ++i) {
                if (buf[i] == 'S' || buf[i] == 's') {
                    requested = true;
                }
            }
        } else if (n == 0) {
            write_file_line_unlocked("NET", "log socket closed by peer (recv=0)");
            ::close(g_log.sock);
            g_log.sock = -1;
            g_log.net_eagain_streak = 0;
        } else {
            const int err = errno;
            if (err != EAGAIN && err != EWOULDBLOCK) {
                char diag[96];
                std::snprintf(diag, sizeof(diag), "log socket recv error (errno=%d); closing", err);
                write_file_line_unlocked("NET", diag);
                ::close(g_log.sock);
                g_log.sock = -1;
                g_log.net_eagain_streak = 0;
            }
        }
    }
    LightLock_Unlock(&g_log.lock);
    return requested;
}

bool log_send_frame(const char* tag, rd::u16 fb_w, rd::u16 fb_h,
                    const rd::u8* bgr24_data, rd::u32 byte_len) noexcept {
    if (!g_log.lock_init || !bgr24_data || byte_len == 0 || fb_w == 0 || fb_h == 0) {
        return false;
    }
    LightLock_Lock(&g_log.lock);
    bool ok = false;
    if (g_log.sock >= 0) {
        char hdr[160];
        const int hn = std::snprintf(
            hdr, sizeof(hdr), "@RD_FRAME %s %u %u %lu\n",
            (tag && tag[0]) ? tag : "frame",
            static_cast<unsigned>(fb_w), static_cast<unsigned>(fb_h),
            static_cast<unsigned long>(byte_len));
        if (hn > 0 && static_cast<std::size_t>(hn) < sizeof(hdr)) {
            if (g_log.net_partial_line) {
                if (!send_all_locked("\n", 1u, 500u)) {
                    LightLock_Unlock(&g_log.lock);
                    return false;
                }
                g_log.net_partial_line = false;
            }
            ok = send_all_locked(hdr, static_cast<std::size_t>(hn), 3000u) &&
                 send_all_locked(bgr24_data, byte_len, 3000u);
        }
    }
    LightLock_Unlock(&g_log.lock);
    return ok;
}

void log_printf(const char* tag, const char* fmt, ...) noexcept {
    if (!g_log.lock_init || !fmt) return;

    char msg[512];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(msg, sizeof(msg), fmt, args);
    va_end(args);

    LightLock_Lock(&g_log.lock);
    if (g_log.fp || g_log.sock >= 0) {
        write_line_unlocked(tag, msg);
    }
    LightLock_Unlock(&g_log.lock);
}

void log_net_printf(const char* tag, const char* fmt, ...) noexcept {
    if (!g_log.lock_init || !fmt) return;

    char msg[512];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(msg, sizeof(msg), fmt, args);
    va_end(args);

    LightLock_Lock(&g_log.lock);
    if (g_log.sock >= 0) {
        const ::u64 elapsed_ms =
            (svcGetSystemTick() - g_log.start_tick) * 1000ULL / static_cast<::u64>(SYSCLOCK_ARM11);
        const unsigned long sec = static_cast<unsigned long>(elapsed_ms / 1000ULL);
        const unsigned long ms = static_cast<unsigned long>(elapsed_ms % 1000ULL);

        char line[576];
        const int n = std::snprintf(line, sizeof(line), "[+%04lu.%03lu][%s] %s\n",
                                    sec, ms, tag ? tag : "NET", msg);
        if (n > 0) {
            const std::size_t len = (static_cast<std::size_t>(n) < sizeof(line))
                                        ? static_cast<std::size_t>(n)
                                        : (sizeof(line) - 1u);
            send_line_unlocked(line, len);
        }
    }
    LightLock_Unlock(&g_log.lock);
}

} // namespace rd::ctr
