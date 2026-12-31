#ifndef RD_CTR_SOC_HPP
#define RD_CTR_SOC_HPP

#include <rd/core/types.hpp>

#include <string>

namespace rd::ctr {

// Refcounted process-global libctru soc:U lifecycle shared between CtrLog
// (3dslink log streaming) and CtrTcpTransport (Wi-Fi LAN multiplayer).
bool soc_acquire() noexcept;
void soc_release() noexcept;
bool soc_active() noexcept;

// Returns the 3DS's current LAN IPv4 address (network byte order) or 0 if unavailable.
// Requires soc_active() (or briefly acquires soc:U if needed when query_if_inactive is true).
rd::u32 soc_local_ipv4_be(bool query_if_inactive = false) noexcept;
std::string soc_local_ipv4_string(bool query_if_inactive = false);

// Best-effort Wi-Fi link status via ac:u (informational; emulators may report 0 while
// still supporting host loopback/LAN TCP sockets).
bool soc_wifi_connected() noexcept;

} // namespace rd::ctr

#endif // RD_CTR_SOC_HPP
