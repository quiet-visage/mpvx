#include "plugin/installer.hpp"

#include "plugin/instance.hpp"
#include "plugin/item_ids.hpp"
#include "sdk/channel.hpp"
#include "sdk/process.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <condition_variable>
#include <format>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace mpvx::plugin {

namespace fs = std::filesystem;

namespace {

constexpr std::chrono::milliseconds kPoll{100};
constexpr std::chrono::hours kLeftOver{24};

struct Usage {
    std::uintmax_t bytes{0};
    std::size_t files{0};
    bool hidden{false};  // there is a folder that can't be read, so the rest means nothing
};

// While tar runs, files appear and change; what can't be read now is counted the next time.
[[nodiscard]] Usage usage_of(const fs::path& folder) {
    Usage u;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(folder, ec); it != fs::recursive_directory_iterator(); it.increment(ec)) {
        ++u.files;
        std::error_code gone;
        if (it->symlink_status(gone).type() == fs::file_type::regular) {
            if (const auto size = it->file_size(gone); !gone) u.bytes += size;
        }
        u.hidden = u.hidden || gone == std::errc::permission_denied;
    }
    u.hidden = u.hidden || ec == std::errc::permission_denied;
    return u;
}

void remove_unless_used(const fs::path& folder) {
    const int fd = ::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    const bool used = fd >= 0 && ::flock(fd, LOCK_EX | LOCK_NB) != 0 && errno == EWOULDBLOCK;
    if (!used) remove_tree(folder);
    if (fd >= 0) ::close(fd);
}

[[nodiscard]] std::optional<InstallError> over(const Usage& u, const InstallLimits& limits) {
    if (u.hidden) return InstallError::ForbiddenEntry;
    if (u.files > limits.files) return InstallError::TooManyFiles;
    if (u.bytes > limits.bytes) return InstallError::TooLarge;
    return std::nullopt;
}

} // namespace

std::vector<std::string> unpack_argv(const fs::path& archive, const fs::path& staging, const SystemLayout& sys) {
    std::vector<std::string> a{"--unshare-all", "--die-with-parent", "--new-session", "--clearenv", "--setenv", "PATH", "/usr/bin",
                               "--setenv",      "LANG",              "C.UTF-8",       "--ro-bind",  "/usr",     "/usr"};
    for (const auto& [folder, link] : sys.root_links) {
        a.append_range(link.empty() ? std::vector<std::string>{"--ro-bind", folder, folder} : std::vector<std::string>{"--symlink", link, folder});
    }
    a.append_range(std::vector<std::string>{"--proc", "/proc", "--dev", "/dev", "--ro-bind", archive.string(), "/archive", "--bind", staging.string(),
                                            "/staging", "--chdir", "/staging", "--"});
    return a;
}

void remove_tree(const fs::path& folder) {
    std::error_code ec;
    fs::permissions(folder, fs::perms::owner_all, fs::perm_options::add | fs::perm_options::nofollow, ec);
    for (auto it = fs::recursive_directory_iterator(folder, ec); it != fs::recursive_directory_iterator(); it.increment(ec)) {
        std::error_code ignored;
        if (it->symlink_status(ignored).type() == fs::file_type::directory) fs::permissions(it->path(), fs::perms::owner_all, fs::perm_options::add, ignored);
    }
    fs::remove_all(folder, ec);
}

std::expected<void, InstallError> unpack(const fs::path& archive, const fs::path& staging, const SandboxTools& tools, const InstallLimits& limits,
                                         const std::atomic<bool>* cancel) {
    // tar has no limits of its own. This one is per file, in units of 512 bytes; the totals are checked below.
    const std::string script = std::format("ulimit -f {}; exec /usr/bin/tar -xzf \"$1\" -C \"$2\" --no-same-owner --no-same-permissions", limits.bytes / 512 + 1);
    if (tools.bwrap.empty()) return std::unexpected(InstallError::NoIsolation);
    std::vector<std::string> argv{tools.launcher.string(), std::to_string(::getpid()), tools.bwrap.string()};
    argv.append_range(unpack_argv(archive, staging, probe_system_layout()));
    argv.append_range(std::vector<std::string>{"/usr/bin/sh", "-c", script, "sh", "/archive", "/staging"});

    std::atomic<bool> stop{false};
    std::optional<InstallError> why;
    std::mutex mutex;
    std::condition_variable_any done;
    std::jthread watch([&](const std::stop_token& token) {
        const auto deadline = std::chrono::steady_clock::now() + limits.time;
        std::unique_lock lock(mutex);
        while (!done.wait_for(lock, token, kPoll, [&] { return token.stop_requested(); }) && !token.stop_requested()) {
            why = over(usage_of(staging), limits);
            if (!why && std::chrono::steady_clock::now() > deadline) why = InstallError::TimedOut;
            if (why || (cancel && cancel->load())) {
                stop = true;
                return;
            }
        }
    });
    const auto r = sdk::run_process(argv, false, {}, &stop);
    watch.request_stop();
    watch.join();
    // An archive of "." gives it the time of the author's folder, and it would look like one that was left over.
    std::error_code late;
    fs::last_write_time(staging, fs::file_time_type::clock::now(), late);

    if (!why) why = over(usage_of(staging), limits);
    if (!why && (!r || r->exit_code != 0)) {
        std::error_code ec;
        const bool full = fs::space(staging, ec).available < limits.bytes / 100 && !ec;
        why = full ? InstallError::DiskFull : InstallError::BadArchive;
    }
    if (why) return std::unexpected(*why);
    return {};
}

std::expected<Manifest, InstallError> check_unpacked(const fs::path& staging, const InstallLimits& limits) {
    if (const auto why = over(usage_of(staging), limits)) return std::unexpected(*why);
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(staging, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        const fs::file_status status = it->symlink_status(ec);
        if (ec) break;
        const std::string name = it->path().filename().string();
        const bool folder = status.type() == fs::file_type::directory;
        if ((!folder && status.type() != fs::file_type::regular) || to_valid_utf8(name) != name) return std::unexpected(InstallError::ForbiddenEntry);
        if (!folder && it->hard_link_count(ec) != 1) return std::unexpected(InstallError::ForbiddenEntry);
        const bool runs = folder || (status.permissions() & fs::perms::owner_exec) != fs::perms::none;
        fs::permissions(it->path(), runs ? fs::perms(0755) : fs::perms(0644), ec);
    }
    if (ec) return std::unexpected(InstallError::BadArchive);
    if (const auto why = over(usage_of(staging), limits)) return std::unexpected(*why);  // now that all of it can be seen
    auto manifest = load_package(staging);
    if (!manifest) return std::unexpected(InstallError::BadManifest);
    return std::move(*manifest);
}

std::expected<fs::path, InstallError> PluginStore::make_staging() const {
    const fs::path base = root_ / ".staging";
    std::error_code ec;
    if (!make_private_folder(base).empty()) return std::unexpected(InstallError::DiskFull);
    for (const auto& entry : fs::directory_iterator(base, ec)) {
        if (const auto t = entry.last_write_time(ec); !ec && fs::file_time_type::clock::now() - t > kLeftOver) remove_tree(entry.path());
    }
    fs::path folder = base / random_hex_128();
    if (!make_private_folder(folder).empty()) return std::unexpected(InstallError::DiskFull);
    return folder;
}

std::expected<fs::path, InstallError> PluginStore::put(const fs::path& staging, const Manifest& manifest) const {
    fs::path target = folder(manifest.id, manifest.version);
    std::error_code ec;
    fs::create_directories(target.parent_path(), ec);
    // The version may be there without having been finished: a folder is only complete once it has
    // been renamed, so what is there is complete.
    fs::rename(staging, target, ec);
    if (!ec) return target;
    remove_tree(staging);
    if (fs::is_directory(target, ec)) return target;
    return std::unexpected(InstallError::DiskFull);
}

void PluginStore::prune(std::string_view id, std::string_view keep, std::string_view also) const {
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(root_ / id, ec)) {
        const std::string name = entry.path().filename().string();
        if (name != keep && name != also) remove_unless_used(entry.path());
    }
}

void PluginStore::remove_version(std::string_view id, std::string_view version) const { remove_unless_used(folder(id, version)); }

void PluginStore::remove(std::string_view id) const {
    if (is_plugin_id(id)) remove_tree(root_ / id);
}

InUse::InUse(const fs::path& folder) : fd_(::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)) {
    if (fd_ >= 0) (void)::flock(fd_, LOCK_SH | LOCK_NB);
}

InUse::~InUse() {
    if (fd_ >= 0) ::close(fd_);
}

} // namespace mpvx::plugin
