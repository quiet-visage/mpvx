#pragma once

// The browser's sign-in for one site (docs/plugin-system-spec.md §10.9). mpvx reads the cookies
// through yt-dlp, outside the sandbox, and only those of the site leave this file.

#include "mpvx/plugin.hpp"
#include "plugin/loop.hpp"

#include <atomic>
#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace mpvx::plugin {

inline constexpr std::size_t kMaxCookies = 4u << 20;        // of the whole browser
inline constexpr std::size_t kMaxSiteCookies = 256u << 10;  // of one site
inline constexpr std::string_view kCookieHeader = "# Netscape HTTP Cookie File\n";

// The registrable domain of a web address: "https://www.bbc.co.uk/x" → "bbc.co.uk". Other names of
// a site give its main one: "https://youtu.be/x" → "youtube.com". nullopt for IP addresses, names
// without such a domain, and anything but http and https.
[[nodiscard]] std::optional<std::string> cookie_site(std::string_view url);

// The lines of `netscape` that belong to `site`, unchanged and without kCookieHeader.
[[nodiscard]] std::string filter_cookies(std::string_view netscape, std::string_view site);

// yt-dlp's value for --cookies-from-browser: "firefox", or "firefox:/path/of/the/profile".
[[nodiscard]] std::string cookie_source(const BrowserSignIn& browser);

// What the user agreed to, for plugins.json: changing the browser or its profile asks again.
[[nodiscard]] std::string cookie_grant(std::string_view site, const BrowserSignIn& browser);

// Blocking, for up to `timeout`. The complete set of cookies is never written to disk.
[[nodiscard]] Result<std::string> read_cookies(const BrowserSignIn& browser, std::string_view site, std::chrono::milliseconds timeout,
                                               const std::atomic<bool>* cancel);

// Reads on a thread of its own, one request after the other, because the keyring can wait for the user.
class CookieReader {
public:
    CookieReader(std::function<void(std::function<void()>)> post, double time_scale) : post_(std::move(post)), time_scale_(time_scale) {}
    ~CookieReader() { stop(); }
    CookieReader(const CookieReader&) = delete;
    CookieReader& operator=(const CookieReader&) = delete;

    void read(BrowserSignIn browser, std::string site, std::function<void(Result<std::string>)> answer);  // through `post`
    void quit() { quitting_ = true; }  // what still waits ends soon. Any thread.
    void stop();

private:
    const std::function<void(std::function<void()>)> post_;
    const double time_scale_;
    std::atomic<bool> quitting_{false};
    Worker worker_;  // last, so that it ends first
};

} // namespace mpvx::plugin
