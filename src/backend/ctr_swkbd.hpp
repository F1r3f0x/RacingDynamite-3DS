#ifndef RD_CTR_SWKBD_HPP
#define RD_CTR_SWKBD_HPP

#include <rd/core/types.hpp>

#include <string>

namespace rd::ctr {

// Opens the native 3DS software keyboard applet for Ignition player name entry
// (up to 14 uppercase ASCII characters). Returns true if the user confirmed a
// non-empty name; false if cancelled.
bool show_name_keyboard(const char* initial_name, std::string& out_name);

// Opens the native 3DS numpad applet with '.' enabled for IPv4 address entry
// (e.g. "192.168.1.100"). Returns true if confirmed with a non-empty value.
bool show_ipv4_keyboard(const char* initial_ip, std::string& out_ip);

// Opens the native 3DS numpad applet for TCP port entry (1..65535).
// Returns true if confirmed with a valid port; sets *out_invalid=true if confirmed with an invalid value.
bool show_port_keyboard(rd::u16 initial_port, rd::u16& out_port, bool* out_invalid = nullptr);

} // namespace rd::ctr

#endif // RD_CTR_SWKBD_HPP
