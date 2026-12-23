#pragma once

// Addresses of the scheme gdrive://, as mpvx-plugin.json describes them.

#include "cloud/types.hpp"

#include <format>
#include <optional>
#include <string>
#include <string_view>

namespace mpvx::gdrive {

struct Address {
    enum class Kind { File, Folder, MyDrive, SharedDrive, SharedWithMe } kind{Kind::File};
    std::string account;
    std::string id;  // "" for MyDrive and SharedWithMe
    friend bool operator==(const Address&, const Address&) = default;
};

// Folders of the lists that mpvx gets. Google has no ID that is known in advance for the first one,
// and no folder at all for the second one.
inline constexpr std::string_view kMyDrive = "root";
inline constexpr std::string_view kSharedWithMe = "shared-with-me";

[[nodiscard]] inline std::optional<Address> parse_address(std::string_view s) {
    constexpr std::string_view scheme = "gdrive://";
    std::optional<Address> out;
    if (!s.starts_with(scheme)) return out;
    s.remove_prefix(scheme.size());
    const auto slash = s.find('/');
    if (slash == std::string_view::npos || !cloud::is_drive_id(s.substr(0, slash))) return out;
    Address a;
    a.account = s.substr(0, slash);
    const std::string_view rest = s.substr(slash + 1);
    using enum Address::Kind;
    if (rest == kMyDrive || rest == kSharedWithMe) {
        a.kind = rest == kMyDrive ? MyDrive : SharedWithMe;
        out = std::move(a);
        return out;
    }
    const auto next = rest.find('/');
    const std::string_view kind = rest.substr(0, next);
    if (next == std::string_view::npos || !cloud::is_drive_id(rest.substr(next + 1))) return out;
    a.id = rest.substr(next + 1);
    if (kind == "file") a.kind = File;
    else if (kind == "folder") a.kind = Folder;
    else if (kind == "drive") a.kind = SharedDrive;
    else return out;
    out = std::move(a);
    return out;
}

[[nodiscard]] inline std::string format_address(const Address& a) {
    using enum Address::Kind;
    switch (a.kind) {
        case File: return std::format("gdrive://{}/file/{}", a.account, a.id);
        case Folder: return std::format("gdrive://{}/folder/{}", a.account, a.id);
        case SharedDrive: return std::format("gdrive://{}/drive/{}", a.account, a.id);
        case MyDrive: return std::format("gdrive://{}/{}", a.account, kMyDrive);
        case SharedWithMe: return std::format("gdrive://{}/{}", a.account, kSharedWithMe);
    }
    return {};
}

// The folder of such an address in the lists that mpvx gets.
[[nodiscard]] inline std::string folder_of(const Address& a) {
    if (a.kind == Address::Kind::MyDrive) return std::string(kMyDrive);
    if (a.kind == Address::Kind::SharedWithMe) return std::string(kSharedWithMe);
    return a.id;  // the first folder of a shared drive has the drive's ID
}

} // namespace mpvx::gdrive
