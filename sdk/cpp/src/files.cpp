#include "sdk/files.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <format>
#include <fstream>

namespace mpvx::sdk {

namespace fs = std::filesystem;

namespace {

[[nodiscard]] bool write_all(int fd, std::string_view data) {
    while (!data.empty()) {
        const ssize_t n = ::write(fd, data.data(), data.size());
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        data.remove_prefix(static_cast<std::size_t>(n));
    }
    return true;
}

} // namespace

bool write_private_file(const fs::path& file, std::string_view data) {
    static std::atomic<unsigned> counter{0};
    const fs::path folder = file.parent_path();
    std::error_code ec;
    if (!folder.empty()) fs::create_directories(folder, ec);
    // In a sandbox the process ID is always the same. So the name can be that of a file which was left behind when the
    // plugin was killed, or which the plugin of another mpvx window is writing.
    fs::path tmp;
    int fd = -1;
    for (int attempt = 0; fd < 0 && attempt < 64; ++attempt) {
        tmp = file.string() + std::format(".{}-{}.tmp", ::getpid(), ++counter);
        fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0 && errno != EEXIST) return false;
    }
    if (fd < 0) return false;
    bool ok = write_all(fd, data) && ::fsync(fd) == 0;
    ok = ::close(fd) == 0 && ok;
    ok = ok && ::rename(tmp.c_str(), file.c_str()) == 0;
    if (!ok) {
        ::unlink(tmp.c_str());
        return false;
    }
    if (const int dir = ::open(folder.empty() ? "." : folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC); dir >= 0) {
        (void)::fsync(dir);
        ::close(dir);
    }
    return true;
}

std::optional<std::string> read_file(const fs::path& file, std::size_t max) {
    std::optional<std::string> out;
    std::error_code ec;
    const auto size = fs::file_size(file, ec);
    if (ec || size > max) return out;
    std::ifstream in(file, std::ios::binary);
    if (!in) return out;
    std::string data(static_cast<std::size_t>(size), '\0');
    in.read(data.data(), static_cast<std::streamsize>(data.size()));
    if (in.bad()) return out;
    data.resize(static_cast<std::size_t>(in.gcount()));
    out = std::move(data);
    return out;
}

FolderLock::FolderLock(const fs::path& folder) : fd_(::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)) {
    for (int i = 0; fd_ >= 0 && i < 100 && ::flock(fd_, LOCK_EX | LOCK_NB) != 0; ++i) ::usleep(20'000);
}

FolderLock::~FolderLock() {
    if (fd_ >= 0) ::close(fd_);
}

} // namespace mpvx::sdk
