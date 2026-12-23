#include "plugin/sandbox.hpp"

#include <unistd.h>

#include <algorithm>
#include <array>
#include <string_view>
#include <system_error>

namespace mpvx::plugin {

namespace {

namespace fs = std::filesystem;

// Needed by programs in /usr; nothing personal in them.
constexpr auto kEtcAlways = std::to_array<std::string_view>({"/etc/localtime", "/etc/ld.so.cache", "/etc/alternatives"});
constexpr std::string_view kResolvConf = "/etc/resolv.conf";
constexpr auto kEtcNetwork = std::to_array<std::string_view>({"/etc/ssl", "/etc/pki", "/etc/ca-certificates", "/etc/crypto-policies",
                                                              "/etc/nsswitch.conf", "/etc/hosts", kResolvConf});
constexpr auto kRootFolders = std::to_array<std::string_view>({"/lib64", "/lib", "/bin"});

// Paths the sandbox uses itself.
constexpr auto kReserved = std::to_array<std::string_view>({"/usr", "/etc", "/proc", "/dev", "/tmp", "/run", "/plugin", "/state",
                                                            "/cache", "/bin", "/lib", "/lib64"});

// The folder that holds the file /etc/resolv.conf points to is mounted, so that a replaced file is
// seen (§7.1). Not when that would show the plugin more than the network's own files: a link inside
// /etc, to /run/host/etc (Toolbx), or directly in /run.
[[nodiscard]] bool can_mount_parent(const fs::path& target) {
    const fs::path parent = target.parent_path();
    const auto depth = std::ranges::distance(parent);  // "/" counts as one
    if (depth < 3 || parent.filename() == "etc") return false;
    return std::ranges::none_of(std::to_array<std::string_view>({"/home", "/root", "/var/home", "/run/user", "/tmp", "/etc"}),
                                [&](std::string_view p) { return path_within(parent, p); });
}

} // namespace

bool path_within(const fs::path& inner, const fs::path& outer) {
    const auto [end, ignored] = std::ranges::mismatch(outer, inner);
    return end == outer.end();
}

SystemLayout probe_system_layout() {
    SystemLayout sys;
    std::error_code ec;
    for (const std::string_view f : kRootFolders) {
        const fs::path p(f);
        if (fs::is_symlink(p, ec)) {
            sys.root_links.emplace_back(f, fs::read_symlink(p, ec).string());
        } else if (fs::is_directory(p, ec)) {
            sys.root_links.emplace_back(f, "");
        }
    }
    const auto add = [&](std::string_view f) {
        if (fs::exists(fs::path(f), ec)) sys.etc.emplace_back(f);
    };
    std::ranges::for_each(kEtcAlways, add);
    std::ranges::for_each(kEtcNetwork, add);
    if (fs::is_symlink(fs::path(kResolvConf), ec)) sys.resolv_conf_target = fs::canonical(fs::path(kResolvConf), ec);
    return sys;
}

std::vector<std::string> sandbox_argv(const SandboxSpec& spec, const SystemLayout& sys) {
    std::vector<std::string> a{"--unshare-all", "--die-with-parent", "--new-session", "--clearenv"};
    const auto add = [&a](auto... parts) { (a.emplace_back(parts), ...); };
    const auto bind = [&](const char* how, const fs::path& from, const fs::path& to) { add(how, from.string(), to.string()); };
    const auto has_etc = [&](std::string_view f) { return std::ranges::contains(sys.etc, fs::path(f)); };

    if (spec.network) add("--share-net");
    add("--setenv", "PATH", "/usr/bin", "--setenv", "LANG", "C.UTF-8");
    add("--setenv", "XDG_RUNTIME_DIR", "/run/mpvx-plugin/" + spec.instance);
    add("--setenv", "HOME", "/state", "--setenv", "XDG_CACHE_HOME", "/cache");

    add("--ro-bind", "/usr", "/usr");
    for (const auto& [folder, link] : sys.root_links) {
        if (link.empty()) {
            bind("--ro-bind", folder, folder);
        } else {
            add("--symlink", link, folder);
        }
    }
    add("--proc", "/proc", "--dev", "/dev", "--tmpfs", "/tmp");
    for (const std::string_view f : kEtcAlways) {
        if (has_etc(f)) bind("--ro-bind-try", f, f);
    }
    if (spec.network) {
        for (const std::string_view f : kEtcNetwork) {
            if (!has_etc(f)) continue;
            if (f != kResolvConf || sys.resolv_conf_target.empty() || !can_mount_parent(sys.resolv_conf_target)) {
                bind("--ro-bind-try", f, f);
                continue;
            }
            const fs::path parent = sys.resolv_conf_target.parent_path();
            if (!path_within(parent, "/usr")) bind("--ro-bind-try", parent, parent);
            add("--symlink", sys.resolv_conf_target.string(), std::string(f));
        }
    }

    // Nothing may be mounted below any of these or below a grant: a plugin can write there, and a
    // symlink it planted would redirect the next mount (CVE-2026-87766). check_grant() refuses such
    // grants, and the paths here don't contain each other.
    bind("--ro-bind", spec.plugin_dir, "/plugin");
    bind("--bind", spec.state_dir, "/state");
    bind("--bind", spec.cache_data_dir, "/cache");
    bind("--bind", spec.run_dir, "/run/mpvx-plugin");
    for (const fs::path& p : spec.read_write) bind("--bind", p, p);
    for (const fs::path& p : spec.read_only) {
        if (!path_within(p, "/usr")) bind("--ro-bind", p, p);
    }
    add("--chdir", "/plugin", "--");
    a.insert(a.end(), spec.command.begin(), spec.command.end());
    return a;
}

std::expected<fs::path, GrantError> check_grant(const fs::path& chosen, bool executable, const std::vector<fs::path>& others,
                                                const fs::path& home, const std::vector<fs::path>& mpvx_dirs) {
    if (!chosen.is_absolute()) return std::unexpected(GrantError::NotAbsolute);
    std::error_code ec;
    fs::path p = fs::canonical(chosen, ec);
    if (ec) return std::unexpected(GrantError::Missing);
    if (executable ? !fs::is_regular_file(p, ec) || ::access(p.c_str(), X_OK) != 0 : !fs::is_directory(p, ec)) {
        return std::unexpected(GrantError::WrongType);
    }
    if (executable && path_within(p, "/usr")) return p;  // visible anyway

    // Compared with symlinks resolved on both sides. mpvx's folders may not exist yet.
    const auto overlaps = [&](const fs::path& other) {
        const fs::path o = fs::weakly_canonical(other, ec);
        return !o.empty() && (path_within(p, o) || path_within(o, p));
    };
    if (path_within(fs::weakly_canonical(home, ec), p)) return std::unexpected(GrantError::WholeHome);  // also "/"
    if (std::ranges::any_of(mpvx_dirs, overlaps)) return std::unexpected(GrantError::MpvxData);
    if (std::ranges::any_of(kReserved, [&](std::string_view r) { return path_within(p, r) || path_within(r, p); })) {
        return std::unexpected(GrantError::Reserved);
    }
    if (std::ranges::any_of(others, overlaps)) return std::unexpected(GrantError::Nested);
    return p;
}

std::string grant_error_text(GrantError e) {
    switch (e) {
        case GrantError::NotAbsolute:
            return "Choose a full path, starting with /.";
        case GrantError::Missing:
            return "This doesn't exist.";
        case GrantError::WrongType:
            return "This is not the right kind of file or folder.";
        case GrantError::Reserved:
            return "Plugins can't be given system folders.";
        case GrantError::MpvxData:
            return "Plugins can't be given mpvx's own files.";
        case GrantError::WholeHome:
            return "Choose a folder inside your home folder, not all of it.";
        case GrantError::Nested:
            return "This plugin already has access to this folder, to one inside it, or to one around it.";
    }
    return {};
}

} // namespace mpvx::plugin
