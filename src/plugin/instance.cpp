#include "plugin/instance.hpp"

#include "plugin/item_ids.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <format>
#include <system_error>
#include <utility>

namespace mpvx::plugin {

namespace fs = std::filesystem;

namespace {

// Not a plugin's folder: an ID can't start with a dot.
[[nodiscard]] fs::path lock_file(const fs::path& root, std::string_view instance) {
    return root / ".instances" / std::format("{}.lock", instance);
}

// Locks are taken before the folders are made, so a folder without one is left over.
[[nodiscard]] bool is_alive(const fs::path& root, std::string_view instance) {
    const int fd = ::open(lock_file(root, instance).c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) return false;
    const bool alive = ::flock(fd, LOCK_EX | LOCK_NB) != 0;
    ::close(fd);
    return alive;
}

} // namespace

std::string make_private_folder(const fs::path& folder) {
    std::error_code ec;
    fs::create_directories(folder.parent_path(), ec);
    if (::mkdir(folder.c_str(), 0700) != 0 && errno != EEXIST) return std::format("'{}' can't be created: {}", folder.string(), std::strerror(errno));
    struct stat st{};
    if (::lstat(folder.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::geteuid()) return std::format("'{}' isn't a folder of yours", folder.string());
    if ((st.st_mode & 0077) != 0) (void)::chmod(folder.c_str(), 0700);
    return {};
}

Instance::Instance(fs::path runtime_dir) : root_(std::move(runtime_dir)), id_(random_hex_128().substr(0, 8)) {}

Instance::~Instance() {
    if (lock_ < 0) return;
    std::error_code ec;
    for (const auto& plugin : fs::directory_iterator(root_, ec)) {
        if (!plugin.path().filename().string().starts_with('.')) fs::remove_all(plugin.path() / id_, ec);
    }
    fs::remove(lock_file(root_, id_), ec);
    ::close(lock_);
}

std::expected<fs::path, std::string> Instance::prepare(std::string_view plugin) {
    std::expected<fs::path, std::string> folder(root_ / plugin);
    std::string problem = make_private_folder(root_);
    if (problem.empty() && lock_ < 0) {
        problem = make_private_folder(root_ / ".instances");
        const fs::path file = lock_file(root_, id_);
        if (problem.empty()) lock_ = ::open(file.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
        if (problem.empty() && (lock_ < 0 || ::flock(lock_, LOCK_EX | LOCK_NB) != 0)) problem = std::format("'{}': {}", file.string(), std::strerror(errno));
    }
    if (problem.empty()) problem = make_private_folder(*folder);
    if (problem.empty()) {
        std::error_code ec;
        for (const auto& entry : fs::directory_iterator(*folder, ec)) {
            const std::string name = entry.path().filename().string();
            if (name == id_ || is_alive(root_, name)) continue;
            fs::remove_all(entry.path(), ec);  // doesn't follow links
            fs::remove(lock_file(root_, name), ec);
        }
        problem = make_private_folder(*folder / id_);
    }
    if (!problem.empty()) folder = std::unexpected(std::move(problem));
    return folder;
}

} // namespace mpvx::plugin
