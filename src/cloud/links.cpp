#include "cloud/links.hpp"

#include "mpvx/cloud_uri.hpp"

namespace mpvx::cloud {

namespace {

std::string_view path_segment(std::string_view path, std::size_t& pos) {
    while (pos < path.size() && path[pos] == '/') ++pos;
    const std::size_t start = pos;
    while (pos < path.size() && path[pos] != '/') ++pos;
    return path.substr(start, pos - start);
}

std::optional<std::string> query_param(std::string_view query, std::string_view name) {
    while (!query.empty()) {
        const auto amp = query.find('&');
        const std::string_view kv = query.substr(0, amp);
        query = amp == std::string_view::npos ? std::string_view{} : query.substr(amp + 1);
        const auto eq = kv.find('=');
        if (eq != std::string_view::npos && kv.substr(0, eq) == name) return std::string(kv.substr(eq + 1));
    }
    return std::nullopt;
}

} // namespace

std::optional<DriveLink> parse_drive_link(std::string_view url) {
    if (url.size() > 4096) return std::nullopt;
    std::string_view rest;
    if (url.starts_with("https://")) {
        rest = url.substr(8);
    } else if (url.starts_with("http://")) {
        rest = url.substr(7);
    } else {
        return std::nullopt;
    }
    const auto slash = rest.find('/');
    if (slash == std::string_view::npos) return std::nullopt;
    const std::string_view host = rest.substr(0, slash);
    if (host != "drive.google.com" && host != "docs.google.com") return std::nullopt;
    std::string_view path = rest.substr(slash);
    std::string_view query;
    if (const auto q = path.find('?'); q != std::string_view::npos) {
        query = path.substr(q + 1);
        path = path.substr(0, q);
    }
    if (const auto h = query.find('#'); h != std::string_view::npos) query = query.substr(0, h);
    if (const auto h = path.find('#'); h != std::string_view::npos) path = path.substr(0, h);

    std::size_t pos = 0;
    std::string_view seg = path_segment(path, pos);
    // /u/<n>/… account selector
    if (seg == "u") {
        (void)path_segment(path, pos);
        seg = path_segment(path, pos);
    }
    DriveLink link;
    if (seg == "file") {
        if (path_segment(path, pos) != "d") return std::nullopt;
        link.id = std::string(path_segment(path, pos));
    } else if (seg == "open" || seg == "uc") {
        auto id = query_param(query, "id");
        if (!id) return std::nullopt;
        link.id = std::move(*id);
    } else if (seg == "drive") {
        seg = path_segment(path, pos);
        if (seg == "u") {
            (void)path_segment(path, pos);
            seg = path_segment(path, pos);
        }
        if (seg != "folders") return std::nullopt;
        link.folder = true;
        link.id = std::string(path_segment(path, pos));
    } else {
        return std::nullopt;
    }
    if (!is_drive_id(link.id)) return std::nullopt;
    return link;
}

} // namespace mpvx::cloud
