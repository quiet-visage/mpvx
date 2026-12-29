#pragma once
// The parts of the Linux UrlOpener that its tests use on their own.

#include <chrono>
#include <functional>
#include <string>
#include <string_view>

namespace mpvx::platform {

// Whether `target` is for a browser, and not a file of this computer.
[[nodiscard]] bool is_web_address(std::string_view target);

// Runs xdg-open. `otherwise` is called if it can't be started, or if it fails within `patience`: later than that
// it can be the browser itself that has ended. Blocks until one of them is known.
void open_or_else(const std::string& target, std::chrono::milliseconds patience, const std::function<void()>& otherwise);

} // namespace mpvx::platform
