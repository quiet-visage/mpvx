#include "plugin/http_rules.hpp"

#include "plugin/manifest.hpp"

#include <curl/curl.h>

#include <algorithm>
#include <array>
#include <format>
#include <memory>

namespace mpvx::plugin {

namespace {

struct FreeUrl {
    void operator()(CURLU* u) const { curl_url_cleanup(u); }
};
using Url = std::unique_ptr<CURLU, FreeUrl>;

[[nodiscard]] std::string part(CURLU* u, CURLUPart what) {
    char* text = nullptr;
    std::string out;
    if (curl_url_get(u, what, &text, 0) == CURLUE_OK) out = text;
    curl_free(text);
    return out;
}

[[nodiscard]] std::string lower(std::string_view s) {
    std::string out(s);
    std::ranges::transform(out, out.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
    return out;
}

struct Address {
    std::string url;     // as libcurl understood it
    std::string origin;  // scheme, host and port
};

// libcurl reads the address here too, so that both see the same host in it.
[[nodiscard]] Result<Address> check_url(std::string_view url, const std::vector<std::string>& hosts, bool allow_loopback) {
    const auto refuse = [](std::string why) { return fail(ErrorCode::InvalidParams, "http.url " + std::move(why)); };
    if (url.size() > kMaxHttpUrl) return refuse("is longer than 8 KiB");
    if (std::ranges::any_of(url, [](char c) { return c <= ' ' || c >= 0x7f || c == '\\'; })) return refuse("contains a character that isn't allowed");
    constexpr std::string_view kLoopback = "http://127.0.0.1:";
    const bool loopback = allow_loopback && url.starts_with(kLoopback);
    if (!loopback && !url.starts_with("https://")) return refuse("must start with https://");
    const auto host_at = url.find("//") + 2;
    const std::string_view authority = url.substr(host_at, url.find_first_of("/?#", host_at) - host_at);
    if (authority.find_first_of("@%") != std::string_view::npos) return refuse("can't contain a user name");

    const Url u(curl_url());
    if (!u || curl_url_set(u.get(), CURLUPART_URL, std::string(url).c_str(), 0) != CURLUE_OK) return refuse("isn't a valid address");
    const std::string host = part(u.get(), CURLUPART_HOST), port = part(u.get(), CURLUPART_PORT);
    if (!loopback) {
        if (!port.empty() && port != "443") return refuse("can't have a port other than 443");
        if (!host_matches(host, hosts)) return refuse(std::format("is on \"{}\", which isn't in stream_hosts", host.substr(0, 100)));
    } else if (host != "127.0.0.1") {
        return refuse("isn't a valid address");
    }
    return Address{part(u.get(), CURLUPART_URL), loopback ? std::format("http://127.0.0.1:{}", port) : "https://" + lower(host)};
}

[[nodiscard]] bool is_header_name(std::string_view s) {
    constexpr std::string_view kOther = "!#$%&'*+-.^_`|~";
    return !s.empty() && std::ranges::all_of(s, [&](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || kOther.contains(c);
    });
}

// Headers that change what the request asks for, or how the connection works.
[[nodiscard]] bool is_reserved_header(std::string_view name) {
    constexpr std::array<std::string_view, 10> kReserved{"range", "host", "content-length", "connection", "accept-encoding", "transfer-encoding",
                                                         "te", "trailer", "upgrade", "expect"};
    const std::string n = lower(name);
    return std::ranges::contains(kReserved, std::string_view(n)) || n.starts_with("proxy-");
}

// Relative to the address that sent the redirect.
[[nodiscard]] std::string resolve(const std::string& base, std::string_view location) {
    const Url u(curl_url());
    if (!u || curl_url_set(u.get(), CURLUPART_URL, base.c_str(), 0) != CURLUE_OK) return {};
    if (curl_url_set(u.get(), CURLUPART_URL, std::string(location).c_str(), 0) != CURLUE_OK) return {};
    return part(u.get(), CURLUPART_URL);
}

} // namespace

Result<void> check_http_source(const HttpSource& s, const std::vector<std::string>& stream_hosts, bool allow_loopback_http) {
    if (const auto address = check_url(s.url, stream_hosts, allow_loopback_http); !address) return std::unexpected(address.error());
    if (s.headers.size() > kMaxHttpHeaders) return fail(ErrorCode::InvalidParams, "http.headers has more than 32 entries");
    std::size_t bytes = 0;
    for (const auto& [name, value] : s.headers) {
        // The messages leave out the values, which are secrets.
        if (!is_header_name(name)) return fail(ErrorCode::InvalidParams, "http.headers has a name that isn't allowed");
        if (is_reserved_header(name)) return fail(ErrorCode::InvalidParams, std::format("http.headers can't set \"{}\"", name.substr(0, 100)));
        if (std::ranges::any_of(value, [](char c) { return (static_cast<unsigned char>(c) < ' ' && c != '\t') || c == 0x7f; })) {
            return fail(ErrorCode::InvalidParams, std::format("the value of the header \"{}\" has a control character", name.substr(0, 100)));
        }
        bytes += name.size() + value.size();
    }
    if (bytes > kMaxHttpHeaderBytes) return fail(ErrorCode::InvalidParams, "http.headers is larger than 16 KiB");
    return {};
}

sdk::Result<sdk::HttpResponse> http_get(const HttpSource& s, const std::vector<std::string>& stream_hosts, sdk::HttpRequest request,
                                        bool allow_loopback_http) {
    sdk::Result<sdk::HttpResponse> r;
    const auto refused = [&r](std::string message) { r = sdk::fail(sdk::ErrorCode::Refused, std::move(message)); };
    const auto first = check_url(s.url, stream_hosts, allow_loopback_http);
    if (!first) {
        refused(first.error().message);
        return r;
    }
    request.method = "GET";
    request.follow_redirects = false;
    const std::vector<std::string> own = request.headers;
    for (const auto& [name, value] : s.headers) {
        // libcurl takes "Name:" as an order to leave the header out.
        request.headers.push_back(value.find_first_not_of(" \t") == std::string::npos ? name + ";" : name + ": " + value);
    }
    Address now = *first;
    for (int redirects = 0;; ++redirects) {
        request.url = now.url;
        r = sdk::http_perform(request);
        if (!r || !(r->status == 301 || r->status == 302 || r->status == 303 || r->status == 307 || r->status == 308)) return r;
        if (redirects == kMaxHttpRedirects) {
            refused("The server redirected too often.");
            return r;
        }
        auto next = check_url(resolve(now.url, r->header("location")), stream_hosts, allow_loopback_http);
        if (!next) {
            refused("A redirect was refused: " + next.error().message);
            return r;
        }
        if (next->origin != first->origin) request.headers = own;  // for good, even if a later one leads back
        now = std::move(*next);
    }
}

} // namespace mpvx::plugin
