#pragma once

// Web addresses and headers that a plugin gives mpvx for its videos and thumbnails
// (docs/plugin-system-spec.md §8.2). They must not let a plugin without network access use mpvx to
// reach any other server.

#include "mpvx/plugin.hpp"
#include "sdk/http.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mpvx::plugin {

inline constexpr std::size_t kMaxHttpUrl = 8u << 10;
inline constexpr std::size_t kMaxHttpHeaders = 32;
inline constexpr std::size_t kMaxHttpHeaderBytes = 16u << 10;
inline constexpr int kMaxHttpRedirects = 5;

struct HttpSource {
    std::string url;
    std::vector<std::pair<std::string, std::string>> headers;  // secrets: never logged, saved or given to mpv
    std::optional<double> expires_in_s;
    friend bool operator==(const HttpSource&, const HttpSource&) = default;
};

// `stream_hosts` are the manifest's. `allow_loopback_http` is for tests: it adds http://127.0.0.1:<port>.
[[nodiscard]] Result<void> check_http_source(const HttpSource& s, const std::vector<std::string>& stream_hosts,
                                             bool allow_loopback_http = false);

// GETs `s`, which has passed check_http_source(). Follows at most 5 redirects, each to an address
// that passes the same check. Another server gets none of the plugin's headers. `request` has
// mpvx's own headers and everything but the address. Blocking.
[[nodiscard]] sdk::Result<sdk::HttpResponse> http_get(const HttpSource& s, const std::vector<std::string>& stream_hosts,
                                                      sdk::HttpRequest request, bool allow_loopback_http = false);

} // namespace mpvx::plugin
