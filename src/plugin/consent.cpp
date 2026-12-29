#include "plugin/consent.hpp"

#include <algorithm>
#include <format>
#include <string_view>
#include <utility>

namespace mpvx::plugin {

namespace {

// "a.com, b.com and c.com"
[[nodiscard]] std::string list_of(const std::vector<std::string>& items) {
    std::string out;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) out += i + 1 == items.size() ? " and " : ", ";
        out += items[i];
    }
    return out;
}

[[nodiscard]] std::string sentence(Permission p, const Manifest& m) {
    switch (p) {
        case Permission::PlayerObserve: return "See what's playing";
        case Permission::PlayerPaths: return "See where your files are stored";
        case Permission::PlayerControl: return "Control playback";
        case Permission::PlayerOpenUri: return "Open any file or address";
        case Permission::PlayerYtdl: return "See the source address of online videos";
        case Permission::PlayerReadFile: return "Read the contents of the video that's playing";
        case Permission::PlayerAddSubtitles: return "Add subtitles to videos";
        case Permission::LibraryRead: return "See your library, playlists and watch history";
        case Permission::PlaylistsWrite: return "Create, change and delete your playlists";
        case Permission::HistoryWrite: return "Mark your videos as watched or not watched";
        case Permission::LibraryProvide:
            return m.stream_hosts.empty() ? "Add its own videos to your library"
                                          : std::format("Add its own videos to your library, loaded from {}", list_of(m.stream_hosts));
        case Permission::Network: return "Use the internet, your local network and services on this computer";
        case Permission::Secrets: return "Store passwords for itself";
        case Permission::SignIn: return m.auth_hosts.empty() ? "Open a sign-in page" : std::format("Open a sign-in page ({})", list_of(m.auth_hosts));
        case Permission::Notifications: return "Show notifications";
        case Permission::BrowserCookies: return "Use your browser's sign-in for a site, after asking you";
    }
    return "";
}

[[nodiscard]] bool emphasized(Permission p) {
    return p == Permission::Network || p == Permission::PlayerOpenUri || p == Permission::PlayerReadFile;
}

[[nodiscard]] std::vector<std::string> with_prefix(std::string_view prefix, const std::vector<std::string>& items) {
    std::vector<std::string> out;
    for (const std::string& s : items) out.push_back(std::format("{}{}", prefix, s));
    return out;
}

} // namespace

std::vector<std::string> approval_of(const Manifest& m) {
    std::vector<std::string> out;
    for (const Permission p : m.permissions) out.emplace_back(permission_name(p));
    out.append_range(with_prefix("stream:", m.stream_hosts));
    out.append_range(with_prefix("auth:", m.auth_hosts));
    out.append_range(with_prefix("link:", m.links));
    std::ranges::sort(out);
    const auto repeated = std::ranges::unique(out);
    out.erase(repeated.begin(), repeated.end());
    return out;
}

bool covers(const std::vector<std::string>& approved, const std::vector<std::string>& needed) {
    return std::ranges::all_of(needed, [&](const std::string& n) { return std::ranges::contains(approved, n); });
}

std::vector<PermissionLine> permission_lines(const Manifest& m, const std::vector<std::string>& approved) {
    std::vector<PermissionLine> out;
    const auto add = [&](std::string text, bool strong, const std::vector<std::string>& needs) {
        out.push_back({std::move(text), strong, !approved.empty() && !covers(approved, needs)});
    };
    for (const Permission p : m.permissions) {
        std::vector<std::string> needs{std::string(permission_name(p))};
        if (p == Permission::LibraryProvide) needs.append_range(with_prefix("stream:", m.stream_hosts));
        if (p == Permission::SignIn) needs.append_range(with_prefix("auth:", m.auth_hosts));
        add(sentence(p, m), emphasized(p), needs);
    }
    // Servers that no sentence above has named.
    if (!m.has(Permission::LibraryProvide) && !m.stream_hosts.empty()) {
        add(std::format("Load data from {}", list_of(m.stream_hosts)), false, with_prefix("stream:", m.stream_hosts));
    }
    if (!m.has(Permission::SignIn) && !m.auth_hosts.empty()) {
        add(std::format("Open pages on {}", list_of(m.auth_hosts)), false, with_prefix("auth:", m.auth_hosts));
    }
    if (!m.links.empty()) add(std::format("Open addresses such as {}", list_of(m.links)), false, with_prefix("link:", m.links));
    return out;
}

std::vector<PermissionLine> grant_lines(const Manifest& m, const Manifest* before, const PluginSettings& values) {
    std::vector<PermissionLine> out;
    for (const PluginSetting& s : m.settings) {
        const bool folder = s.kind == PluginSettingKind::Folder;
        if (!folder && s.kind != PluginSettingKind::Executable) continue;
        const auto value = values.find(s.key);
        const auto* const path = value == values.end() ? nullptr : std::get_if<std::string>(&value->second);
        if (!path || path->empty() || (!folder && path->starts_with("/usr/"))) continue;  // it sees programs there anyway
        const bool chosen = before && std::ranges::any_of(before->settings, [&](const PluginSetting& old) { return old.key == s.key && old.kind == s.kind; });
        if (!chosen) out.push_back({folder ? std::format("Read and change the folder {}", *path) : std::format("Read and run {}", *path), true, false});
    }
    return out;
}

} // namespace mpvx::plugin
