#include "mpvx/cloud_uri.hpp"

namespace mpvx {

std::optional<CloudUri> parse_cloud_uri(std::string_view s) noexcept {
    if (!s.starts_with(kGdriveScheme)) return std::nullopt;
    s.remove_prefix(kGdriveScheme.size());
    const auto slash = s.find('/');
    if (slash == std::string_view::npos) return std::nullopt;
    const std::string_view account = s.substr(0, slash);
    if (!is_drive_id(account)) return std::nullopt;
    std::string_view rest = s.substr(slash + 1);

    CloudUri u;
    u.account = std::string(account);
    if (rest == "root") {
        u.kind = CloudUriKind::Root;
        return u;
    }
    if (rest == "shared-with-me") {
        u.kind = CloudUriKind::SharedWithMe;
        return u;
    }
    const auto sep = rest.find('/');
    if (sep == std::string_view::npos) return std::nullopt;
    const std::string_view kind = rest.substr(0, sep);
    const std::string_view id = rest.substr(sep + 1);
    if (!is_drive_id(id)) return std::nullopt;
    if (kind == "file") {
        u.kind = CloudUriKind::File;
    } else if (kind == "folder") {
        u.kind = CloudUriKind::Folder;
    } else if (kind == "drive") {
        u.kind = CloudUriKind::Drive;
    } else {
        return std::nullopt;
    }
    u.id = std::string(id);
    return u;
}

std::string format_cloud_uri(const CloudUri& u) {
    std::string out(kGdriveScheme);
    out += u.account;
    switch (u.kind) {
        case CloudUriKind::File:
            out += "/file/";
            out += u.id;
            break;
        case CloudUriKind::Root:
            out += "/root";
            break;
        case CloudUriKind::Folder:
            out += "/folder/";
            out += u.id;
            break;
        case CloudUriKind::Drive:
            out += "/drive/";
            out += u.id;
            break;
        case CloudUriKind::SharedWithMe:
            out += "/shared-with-me";
            break;
    }
    return out;
}

std::string drive_history_key(std::string_view file_id) {
    std::string k = "gdrive:";
    k += file_id;
    return k;
}

} // namespace mpvx
