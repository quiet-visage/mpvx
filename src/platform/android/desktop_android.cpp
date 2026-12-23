// Android backend of mpvx/platform/desktop.hpp. Nothing asks for either yet: plugins and Google
// Drive come with docs/android-port-spec.md §7.
#include "mpvx/platform/desktop.hpp"

namespace mpvx::platform {

bool network_metered() { return false; }
void desktop_notify(std::string, std::string, std::string) {}

} // namespace mpvx::platform
