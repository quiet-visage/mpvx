#pragma once

// Waits for the browser at the end of a sign-in (docs/google-drive-spec.md §4.3): a one-shot
// listener on 127.0.0.1. For the built-in Google Drive; plugins use plugin/sign_in.hpp.

#include "mpvx/cloud.hpp"

#include <atomic>
#include <string>
#include <string_view>
#include <variant>

namespace mpvx::cloud::oauth {

// --- Loopback callback parsing (pure; fuzzed as fuzz_oauth_callback, §12.4) ---
struct CallbackIncomplete {};
struct CallbackRejected {};  // wrong method, path or Host: 400, keep listening
struct CallbackResult {
    std::string code;
    std::string state;
    std::string error;
};
using CallbackParse = std::variant<CallbackIncomplete, CallbackRejected, CallbackResult>;
// Parses the raw bytes of one HTTP request received on 127.0.0.1:<port>.
[[nodiscard]] CallbackParse parse_callback_request(std::string_view raw, int port);
[[nodiscard]] std::string percent_decode(std::string_view s);

class LoopbackListener {
public:
    static Result<LoopbackListener> bind();  // 127.0.0.1:0, IPv4 only
    LoopbackListener(LoopbackListener&&) noexcept;
    LoopbackListener& operator=(LoopbackListener&&) noexcept;
    LoopbackListener(const LoopbackListener&) = delete;
    ~LoopbackListener();

    [[nodiscard]] int port() const noexcept { return port_; }
    [[nodiscard]] std::string redirect_uri() const;
    // Waits for the one valid callback: code + matching state. Other requests get 400 and the
    // wait continues. Fails on timeout, cancel, state mismatch or an ?error= reply.
    Result<std::string> wait_for_code(std::string_view state, int timeout_s, const std::atomic<bool>& cancel);

private:
    LoopbackListener(int fd, int port) : fd_(fd), port_(port) {}
    int fd_{-1};
    int port_{0};
};

} // namespace mpvx::cloud::oauth
