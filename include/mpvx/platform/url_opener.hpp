#pragma once
// Port: hand a URL or local path to the system (docs/android-port-spec.md §3.3).
// linux: xdg-open, then the desktop portal for web addresses (src/platform/linux/url_opener_xdg.cpp)
// android: Intent.ACTION_VIEW (Phase 2; Phase 1 logs the request)

#include <concepts>
#include <string_view>

namespace mpvx::platform {

template <class T>
concept UrlOpenerPort = requires(T& t, std::string_view target) {
    { t.open(target) } -> std::same_as<bool>;
    { t.reap() } -> std::same_as<void>;
};

class UrlOpener final {
public:
    // Opens `target` (URL or local path) with the platform's default handler. Returns false if
    // the request could not be started. Thread-safe.
    bool open(std::string_view target);
    // Collects finished helper processes, if the platform starts any. Thread-safe.
    void reap();
};

} // namespace mpvx::platform
