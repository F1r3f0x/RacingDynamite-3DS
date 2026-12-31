#include "backend/ctr_soc.hpp"

#include "backend/ctr_network_proto.hpp"

#include <3ds.h>
#include <malloc.h>

#include <cstdlib>

namespace rd::ctr {
namespace {

constexpr std::size_t kSocAlign = 0x1000;
constexpr std::size_t kSocBufSize = 0x40000; // 256 KiB page-aligned app-heap SOC context

struct SocState {
    LightLock lock{};
    bool lock_init = false;
    ::u32* buf = nullptr;
    int refcount = 0;
};

SocState g_soc{};

void ensure_lock() noexcept {
    if (!g_soc.lock_init) {
        LightLock_Init(&g_soc.lock);
        g_soc.lock_init = true;
    }
}

} // namespace

bool soc_acquire() noexcept {
    ensure_lock();
    LightLock_Lock(&g_soc.lock);
    if (g_soc.refcount > 0) {
        ++g_soc.refcount;
        LightLock_Unlock(&g_soc.lock);
        return true;
    }

    g_soc.buf = static_cast<::u32*>(memalign(kSocAlign, kSocBufSize));
    if (!g_soc.buf) {
        LightLock_Unlock(&g_soc.lock);
        return false;
    }
    if (R_FAILED(socInit(g_soc.buf, static_cast<::u32>(kSocBufSize)))) {
        std::free(g_soc.buf);
        g_soc.buf = nullptr;
        LightLock_Unlock(&g_soc.lock);
        return false;
    }
    g_soc.refcount = 1;
    LightLock_Unlock(&g_soc.lock);
    return true;
}

void soc_release() noexcept {
    ensure_lock();
    LightLock_Lock(&g_soc.lock);
    if (g_soc.refcount > 0) {
        --g_soc.refcount;
        if (g_soc.refcount == 0) {
            socExit();
            if (g_soc.buf) {
                std::free(g_soc.buf);
                g_soc.buf = nullptr;
            }
        }
    }
    LightLock_Unlock(&g_soc.lock);
}

bool soc_active() noexcept {
    ensure_lock();
    LightLock_Lock(&g_soc.lock);
    const bool active = (g_soc.refcount > 0);
    LightLock_Unlock(&g_soc.lock);
    return active;
}

rd::u32 soc_local_ipv4_be(bool query_if_inactive) noexcept {
    bool acquired = false;
    if (!soc_active()) {
        if (!query_if_inactive) return 0u;
        acquired = soc_acquire();
        if (!acquired) return 0u;
    }
    const long id = gethostid();
    if (acquired) soc_release();
    const rd::u32 addr = static_cast<rd::u32>(static_cast<unsigned long>(id));
    if (addr == 0u || addr == 0xFFFFFFFFu) return 0u;
    return addr;
}

std::string soc_local_ipv4_string(bool query_if_inactive) {
    const rd::u32 addr = soc_local_ipv4_be(query_if_inactive);
    if (addr == 0u) return {};
    return format_ipv4(addr);
}

bool soc_wifi_connected() noexcept {
    if (R_FAILED(acInit())) return false;
    ::u32 status = 0;
    const Result rc = ACU_GetWifiStatus(&status);
    acExit();
    return R_SUCCEEDED(rc) && status != 0u;
}

} // namespace rd::ctr
