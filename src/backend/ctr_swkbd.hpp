#ifndef RD_CTR_SWKBD_HPP
#define RD_CTR_SWKBD_HPP

#include <string>

namespace rd::ctr {

// Opens the native 3DS software keyboard applet for Ignition player name entry
// (up to 14 uppercase ASCII characters). Returns true if the user confirmed a
// non-empty name; false if cancelled.
bool show_name_keyboard(const char* initial_name, std::string& out_name);

} // namespace rd::ctr

#endif // RD_CTR_SWKBD_HPP
