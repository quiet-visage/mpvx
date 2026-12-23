#pragma once

// Requests to mpvx with their types. For .cpp files only: it brings in glaze.

#include "cloud/types.hpp"
#include "sdk/client.hpp"
#include "sdk/wire/codec.hpp"

#include <algorithm>
#include <chrono>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace mpvx::gdrive {

namespace proto = plugin::wire;

// How long a dialog, or a keyring that asks for its password, may take.
inline constexpr std::chrono::hours kForTheUser{24};

// Waits for the answer: not on the thread of Client::run().
template <class R, class P>
[[nodiscard]] plugin::Result<R> ask(sdk::Client& mpvx, std::string method, const P& params, std::chrono::milliseconds timeout = std::chrono::seconds(30)) {
    plugin::Result<R> out;
    auto r = mpvx.call(std::move(method), proto::encode(params), timeout);
    if (!r) {
        out = std::unexpected(std::move(r).error());
    } else if constexpr (!std::is_void_v<R>) {
        out = proto::decode<R>(*r);
    }
    return out;
}

// Nobody waits for the answer. A refusal is only written to the log.
template <class P>
void tell(sdk::Client& mpvx, std::string method, const P& params) {
    mpvx.send(method, proto::encode(params), [method](const sdk::Client::Outcome& o) {
        if (!o && o.error().code != plugin::ErrorCode::Unavailable) sdk::debug_log(method + ": " + o.error().message);
    });
}

[[nodiscard]] inline bool has_text(const plugin::Error& e) { return !e.user_message.empty(); }

// For the user. mpvx cuts a longer one.
[[nodiscard]] inline plugin::Error to_mpvx(const cloud::Error& e) {
    plugin::Error out;
    using From = cloud::ErrorCode;
    out.code = e.code == From::NotFound                              ? plugin::ErrorCode::NotFound
               : e.code == From::Cancelled                           ? plugin::ErrorCode::Cancelled
               : e.code == From::Network || e.code == From::Timeout ? plugin::ErrorCode::Unavailable
                                                                     : plugin::ErrorCode::Internal;
    out.message = e.reason.empty() ? e.message : e.message + " (" + e.reason + ")";
    out.user_message = e.message;
    return out;
}

[[nodiscard]] inline cloud::Error from_mpvx(const plugin::Error& e, std::string_view otherwise) {
    using To = cloud::ErrorCode;
    const To code = e.code == plugin::ErrorCode::NotFound ? To::NotFound : e.code == plugin::ErrorCode::Cancelled ? To::Cancelled : To::Unsupported;
    return {code, has_text(e) ? e.user_message : std::string(otherwise), 0, e.message};
}

// For a dialog: names come from users, Google and web pages, and mpvx refuses labels that are empty,
// too long or have control characters.
[[nodiscard]] inline std::string label_text(std::string_view text, std::size_t max, std::string_view otherwise = "Video") {
    std::string s(text);
    std::ranges::replace_if(s, [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7f; }, ' ');
    s = plugin::truncate_chars(s, max);
    if (s.find_first_not_of(' ') == std::string::npos) s = otherwise;
    return s;
}

} // namespace mpvx::gdrive
