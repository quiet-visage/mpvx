#pragma once

// libcurl wrapper (docs/google-drive-spec.md §3.1, §5.6, §10). Blocking requests on the calling
// thread, with one reused easy handle per thread (keep-alive, HTTP/2). For service threads only.

#include "sdk/error.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mpvx::sdk {

struct HttpResponse;

struct HttpRequest {
    std::string method{"GET"};
    std::string url;
    std::vector<std::string> headers;  // "Name: value"
    std::string body;                  // request body (POST/PUT), unless read_body is set
    // Streaming request body: fill `buf`, return bytes written (0 = end). Size in body_size.
    std::function<std::size_t(char* buf, std::size_t len)> read_body;
    int64_t body_size{-1};
    // Streaming response body: return false to abort. When set, HttpResponse::body stays empty.
    std::function<bool(std::string_view chunk)> on_data;
    // Called once with status + headers before the first 2xx body byte reaches on_data; return
    // false to abort (integrity checks, §5.3).
    std::function<bool(const HttpResponse&)> on_head;
    const std::atomic<bool>* cancel{nullptr};  // abort as soon as this turns true
    long timeout_ms{60'000};                   // whole transfer; 0 = none
    long connect_timeout_ms{10'000};
    long low_speed_seconds{30};                // abort when < 1 B/s for this long (0 = off)
    bool follow_redirects{true};               // at most 5, and only to https
    bool compressed{true};                     // let the server compress the body
};

struct HttpResponse {
    long status{0};
    std::vector<std::pair<std::string, std::string>> headers;  // names lowercased
    std::string body;

    [[nodiscard]] std::string_view header(std::string_view lower_name) const noexcept;
};

[[nodiscard]] Result<HttpResponse> http_perform(const HttpRequest& req);

// --- Helpers ----------------------------------------------------------------------------------

[[nodiscard]] std::string url_escape(std::string_view s);
[[nodiscard]] std::string form_encode(std::initializer_list<std::pair<std::string_view, std::string_view>> fields);
[[nodiscard]] std::string redact_for_log(std::string_view text);  // §10.1
void debug_log(std::string_view what);                            // only when MPVX_CLOUD_DEBUG is set

// Exponential backoff with full jitter (§4.4, §5.6). attempt starts at 0.
[[nodiscard]] std::chrono::milliseconds backoff_delay(int attempt, std::chrono::milliseconds base,
                                                      std::chrono::milliseconds cap, double scale = 1.0);
// Sleeps in small steps; returns false if `cancel` turned true.
bool sleep_cancellable(std::chrono::milliseconds d, const std::atomic<bool>* cancel);

} // namespace mpvx::sdk
