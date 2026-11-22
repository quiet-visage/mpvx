#include "fs_util.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <string>
#include <system_error>

namespace mpvx {

namespace {

std::filesystem::path resolve_link_target(const std::filesystem::path& link) {
    std::error_code ec;
    if (!std::filesystem::is_symlink(link, ec)) return link;
    if (auto resolved = std::filesystem::canonical(link, ec); !ec) return resolved;
    // Dangling link: follow it one level so the file is created where the link points.
    auto dest = std::filesystem::read_symlink(link, ec);
    if (ec) return link;
    return dest.is_absolute() ? dest : link.parent_path() / dest;
}

bool write_all(int fd, std::string_view data) {
    const char* p = data.data();
    std::size_t left = data.size();
    while (left > 0) {
        const ssize_t n = ::write(fd, p, left);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        p += n;
        left -= static_cast<std::size_t>(n);
    }
    return true;
}

} // namespace

bool write_file_atomic(const std::filesystem::path& target_in, std::string_view data, bool durable) {
    const std::filesystem::path target = resolve_link_target(target_in);
    std::error_code ec;
    const std::filesystem::path dir = target.parent_path();
    if (!dir.empty()) std::filesystem::create_directories(dir, ec);

    mode_t mode = 0644;
    struct stat st{};
    if (::stat(target.c_str(), &st) == 0) mode = st.st_mode & 07777;

    const std::string tmp = target.string() + ".tmp";
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (fd < 0) return false;
    const bool ok = write_all(fd, data) && (!durable || ::fsync(fd) == 0);
    if (::close(fd) != 0 || !ok) {
        ::unlink(tmp.c_str());
        return false;
    }
    if (::rename(tmp.c_str(), target.c_str()) != 0) {
        ::unlink(tmp.c_str());
        return false;
    }
    if (!durable) return true;
    const int dfd = ::open(dir.empty() ? "." : dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) {
        (void)::fsync(dfd);
        ::close(dfd);
    }
    return true;
}

} // namespace mpvx
