#pragma once
// Port: small questions to the desktop (docs/plugin-system-spec.md §10.4, docs/google-drive-spec.md §6.6).
// linux: D-Bus (src/platform/linux/desktop_linux.cpp)
// android: nothing yet (docs/android-port-spec.md §7)

#include <string>

namespace mpvx::platform {

// Whether the network connection costs money. Blocks for a moment; any thread.
[[nodiscard]] bool network_metered();

// Shows a notification outside the window. A newer one with the same `id` replaces it. Returns at
// once; any thread.
void desktop_notify(std::string id, std::string title, std::string body);

} // namespace mpvx::platform
