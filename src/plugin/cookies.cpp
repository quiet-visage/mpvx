#include "plugin/cookies.hpp"

#include "sdk/process.hpp"

#include <arpa/inet.h>
#include <curl/curl.h>
#include <libpsl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <format>
#include <memory>
#include <ranges>
#include <utility>

namespace mpvx::plugin {

namespace {

constexpr std::chrono::minutes kReadTimeout{2};

struct Alias {
    std::string_view name, site;
};
constexpr std::array kAliases{Alias{"youtu.be", "youtube.com"}, Alias{"twitter.com", "x.com"}};

struct CurlUrlFree {
    void operator()(CURLU* u) const noexcept { curl_url_cleanup(u); }
};
struct CurlFree {
    void operator()(char* p) const noexcept { curl_free(p); }
};

// Browsers read a name whose last part is a number as an IP address: "127.1", "0x7f.1".
[[nodiscard]] bool is_ip(std::string_view host) {
    if (host.starts_with('[') || host.contains(':')) return true;
    const std::string_view last = host.substr(host.rfind('.') + 1);  // the whole name if there is no dot
    if (last.starts_with("0x")) return true;
    return std::ranges::all_of(last, [](char c) { return c >= '0' && c <= '9'; });
}

// Everything in the file, then overwritten. It only ever existed in memory.
[[nodiscard]] Result<std::string> take(int fd) {
    std::string out;
    const off_t size = ::lseek(fd, 0, SEEK_END);
    const bool fits = size >= 0 && static_cast<std::size_t>(size) <= kMaxCookies;
    if (fits) {
        out.resize(static_cast<std::size_t>(size));
        std::size_t at = 0;
        while (at < out.size()) {
            const ssize_t n = ::pread(fd, out.data() + at, out.size() - at, static_cast<off_t>(at));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            at += static_cast<std::size_t>(n);
        }
        out.resize(at);
    }
    if (size > 0) {
        if (void* const p = ::mmap(nullptr, static_cast<std::size_t>(size), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0); p != MAP_FAILED) {
            ::explicit_bzero(p, static_cast<std::size_t>(size));
            ::munmap(p, static_cast<std::size_t>(size));
        }
    }
    Result<std::string> result = std::move(out);
    if (!fits) result = fail(ErrorCode::Unavailable, "too many cookies", "The browser has more cookies than mpvx can read.");
    return result;
}

// yt-dlp's last line that starts with ERROR, without the user's name in a path.
[[nodiscard]] std::string reason_in(const std::vector<std::string>& tail) {
    std::string line = "yt-dlp couldn't read the browser's cookies.";
    const auto it = std::ranges::find_if(tail | std::views::reverse, [](const std::string& l) { return l.starts_with("ERROR"); });
    if (it == std::ranges::rend(tail)) return line;
    line = *it;
    if (const char* const home = std::getenv("HOME"); home && std::string_view(home).size() > 1) {
        const std::string_view dir(home);
        for (std::size_t at = 0; (at = line.find(dir, at)) != std::string::npos; ++at) line.replace(at, dir.size(), "~");
    }
    return line;
}

} // namespace

std::optional<std::string> cookie_site(std::string_view url) {
    std::optional<std::string> site;
    if (url.size() > (8u << 10) || url.contains('\0')) return site;
    const std::unique_ptr<CURLU, CurlUrlFree> u(curl_url());
    char* part = nullptr;
    if (!u || curl_url_set(u.get(), CURLUPART_URL, std::string(url).c_str(), 0) != CURLUE_OK) return site;
    if (curl_url_get(u.get(), CURLUPART_SCHEME, &part, 0) != CURLUE_OK) return site;
    const std::unique_ptr<char, CurlFree> scheme(part);
    if (std::string_view(scheme.get()) != "https" && std::string_view(scheme.get()) != "http") return site;
    if (curl_url_get(u.get(), CURLUPART_HOST, &part, CURLU_URLDECODE) != CURLUE_OK) return site;
    const std::unique_ptr<char, CurlFree> raw(part);
    std::string host(raw.get());
    std::ranges::transform(host, host.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
    if (host.ends_with('.')) host.pop_back();
    // Before libpsl, which answers "0.1" for "127.0.0.1".
    if (host.empty() || host.starts_with('.') || host.contains("..") || is_ip(host)) return site;
    const char* const domain = psl_registrable_domain(psl_builtin(), host.c_str());
    if (!domain) return site;
    site = domain;
    if (const auto it = std::ranges::find(kAliases, *site, &Alias::name); it != kAliases.end()) site = std::string(it->site);
    return site;
}

std::string filter_cookies(std::string_view netscape, std::string_view site) {
    constexpr std::string_view kHttpOnly = "#HttpOnly_";
    std::string out;
    if (site.empty()) return out;
    for (const auto part : std::views::split(netscape, '\n')) {
        std::string_view line(part);
        if (line.ends_with('\r')) line.remove_suffix(1);
        std::string_view cookie = line;
        if (cookie.starts_with(kHttpOnly)) cookie.remove_prefix(kHttpOnly.size());
        if (cookie.starts_with('#') || std::ranges::count(cookie, '\t') != 6) continue;
        if (std::ranges::any_of(cookie, [](char c) { return (static_cast<unsigned char>(c) < 0x20 && c != '\t') || c == 0x7f; })) continue;
        std::string domain(cookie.substr(0, cookie.find('\t')));
        std::ranges::transform(domain, domain.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
        std::string_view d = domain;
        if (d.starts_with('.')) d.remove_prefix(1);
        const bool below = d.size() > site.size() && d.ends_with(site) && d[d.size() - site.size() - 1] == '.';
        if (d != site && !below) continue;
        out += line;
        out += '\n';
    }
    return out;
}

std::string cookie_source(const BrowserSignIn& b) { return b.profile.empty() ? b.browser : std::format("{}:{}", b.browser, b.profile.string()); }

std::string cookie_grant(std::string_view site, const BrowserSignIn& b) { return std::format("{} {}", site, cookie_source(b)); }

Result<std::string> read_cookies(const BrowserSignIn& browser, std::string_view site, std::chrono::milliseconds timeout, const std::atomic<bool>* cancel) {
    Result<std::string> out;
    const int fd = ::memfd_create("mpvx-cookies", MFD_CLOEXEC);  // yt-dlp gets a copy, and no other program
    // yt-dlp refuses an empty file.
    if (fd < 0 || ::write(fd, kCookieHeader.data(), kCookieHeader.size()) != static_cast<ssize_t>(kCookieHeader.size())) {
        if (fd >= 0) ::close(fd);
        out = fail(ErrorCode::Unavailable, std::format("memfd: {}", std::strerror(errno)), "The browser's cookies can't be read.");
        return out;
    }
    sdk::ProcessOptions o;
    o.cancel = cancel;
    o.timeout = timeout;
    o.pass_fd = fd;
    // Without an address, so nothing is downloaded, and yt-dlp ends with 2.
    const auto run = sdk::run_process({browser.ytdlp.empty() ? "yt-dlp" : browser.ytdlp, "--ignore-config", "--cookies-from-browser", cookie_source(browser),
                                       "--cookies", std::format("/proc/self/fd/{}", sdk::kPassedFd)},
                                      o);
    auto all = take(fd);
    ::close(fd);
    if (!run) {
        const std::string_view why = run.error().code == sdk::ErrorCode::Timeout     ? "Reading the browser's sign-in took too long. Is your keyring locked?"
                                     : run.error().code == sdk::ErrorCode::Cancelled ? ""
                                                                                     : "yt-dlp can't be run. Install it, or choose where it is.";
        out = fail(ErrorCode::Unavailable, "yt-dlp didn't finish", std::string(why));
    } else if (run->exit_code != 0 && run->exit_code != 2) {
        out = fail(ErrorCode::Unavailable, std::format("yt-dlp ended with {}", run->exit_code), reason_in(run->tail));
    } else if (!all) {
        out = std::unexpected(all.error());
    } else if (std::ranges::count(*all, '\t') == 0) {
        out = fail(ErrorCode::Unavailable, "there are no cookies", std::format("{} has no cookies that yt-dlp can read.", browser.name));
    } else {
        std::string kept = filter_cookies(*all, site);
        if (kept.empty()) {
            out = fail(ErrorCode::NotFound, "no cookies for this site", std::format("{} has no sign-in for {}.", browser.name, site));
        } else if (kept.size() > kMaxSiteCookies) {
            out = fail(ErrorCode::Unavailable, "too many cookies", std::format("{} has too many cookies for {}.", browser.name, site));
        } else {
            out = std::string(kCookieHeader) + kept;
        }
    }
    if (all) ::explicit_bzero(all->data(), all->size());
    return out;
}

void CookieReader::read(BrowserSignIn browser, std::string site, std::function<void(Result<std::string>)> answer) {
    worker_.post([this, browser = std::move(browser), site = std::move(site), answer = std::move(answer)] {
        const auto timeout = std::chrono::duration_cast<std::chrono::milliseconds>(kReadTimeout * time_scale_);
        Result<std::string> r = fail(ErrorCode::Unavailable, "mpvx is closing");
        if (!quitting_) r = read_cookies(browser, site, timeout, &quitting_);
        post_([answer, r = std::move(r)]() mutable { answer(std::move(r)); });
    });
}

void CookieReader::stop() {
    quit();
    worker_.stop();
}

} // namespace mpvx::plugin
