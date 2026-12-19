#include "fs_util.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <print>
#include <random>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

namespace mpvx {

namespace {

std::filesystem::path resolve_link_target(const std::filesystem::path& link) {
    std::filesystem::path out;
    std::error_code ec;
    if (!std::filesystem::is_symlink(link, ec)) {
        out = link;
        return out;
    }
    out = std::filesystem::canonical(link, ec);
    if (!ec) return out;
    // Dangling link: follow it one level so the file is created where the link points.
    out = std::filesystem::read_symlink(link, ec);
    if (ec) {
        out = link;
    } else if (!out.is_absolute()) {
        out = link.parent_path() / out;
    }
    return out;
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

// Logs why `target` could not be written; `err` is the errno of the call that failed.
bool write_failed(const std::filesystem::path& target, int err) {
    std::println(stderr, "[mpvx] Could not write {}: {}", target.string(), std::strerror(err));
    return false;
}

bool replace_file(const std::filesystem::path& target, std::string_view data, mode_t mode, bool durable) {
    std::error_code ec;
    const std::filesystem::path dir = target.parent_path();
    if (!dir.empty()) std::filesystem::create_directories(dir, ec);

    static std::atomic<uint64_t> tmp_seq{0};
    const pid_t pid = ::getpid();
    std::string tmp;
    int fd = -1;
    for (int attempt = 0; attempt < 64; ++attempt) {
        const uint64_t seq = tmp_seq.fetch_add(1, std::memory_order_relaxed);
        tmp = target.string() + "." + std::to_string(pid) + "." + std::to_string(seq) + ".tmp";
        fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
        if (fd >= 0) break;
        if (errno != EEXIST) break;
    }
    if (fd < 0) return write_failed(target, errno);
    int err = write_all(fd, data) && (!durable || ::fsync(fd) == 0) ? 0 : errno;
    if (::close(fd) != 0 && err == 0) err = errno;
    if (err == 0 && ::rename(tmp.c_str(), target.c_str()) != 0) err = errno;
    if (err != 0) {
        ::unlink(tmp.c_str());
        return write_failed(target, err);
    }
    if (!durable) return true;
    const int dfd = ::open(dir.empty() ? "." : dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) {
        (void)::fsync(dfd);
        ::close(dfd);
    }
    return true;
}

} // namespace

bool write_file_atomic(const std::filesystem::path& target_in, std::string_view data, bool durable) {
    const std::filesystem::path target = resolve_link_target(target_in);
    mode_t mode = 0644;
    struct stat st{};
    if (::stat(target.c_str(), &st) == 0) mode = st.st_mode & 07777;
    return replace_file(target, data, mode, durable);
}

bool write_private_file_atomic(const std::filesystem::path& target, std::string_view data) {
    return replace_file(target, data, 0600, /*durable=*/true);
}

ScopedFileLock::ScopedFileLock(const std::filesystem::path& lock_path, std::chrono::milliseconds timeout) {
    std::error_code ec;
    const std::filesystem::path dir = lock_path.parent_path();
    if (!dir.empty()) std::filesystem::create_directories(dir, ec);

    const int fd = ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0644);
    if (fd < 0) return;

    const auto deadline = std::chrono::steady_clock::now() + std::max(timeout, std::chrono::milliseconds(0));
    auto backoff = std::chrono::milliseconds(1);
    while (true) {
        if (::flock(fd, LOCK_EX | LOCK_NB) == 0) {
            fd_ = fd;
            return;
        }
        if (errno == EINTR) continue;
#if EWOULDBLOCK != EAGAIN
        if (errno != EWOULDBLOCK && errno != EAGAIN) {
#else
        if (errno != EAGAIN) {
#endif
            ::close(fd);
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            ::close(fd);
            return;
        }
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
        std::this_thread::sleep_for(std::min(backoff, std::max(remaining, std::chrono::milliseconds(1))));
        backoff = std::min(backoff * 2, std::chrono::milliseconds(16));
    }
}

ScopedFileLock::~ScopedFileLock() { unlock(); }

ScopedFileLock::ScopedFileLock(ScopedFileLock&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}

ScopedFileLock& ScopedFileLock::operator=(ScopedFileLock&& other) noexcept {
    if (this != &other) {
        unlock();
        fd_ = std::exchange(other.fd_, -1);
    }
    return *this;
}

void ScopedFileLock::unlock() noexcept {
    if (fd_ >= 0) {
        (void)::flock(fd_, LOCK_UN);
        ::close(fd_);
        fd_ = -1;
    }
}

std::string canonicalize_local_path(std::string_view path) noexcept {
    std::string out;
    if (path.empty() || path.find('\0') != std::string_view::npos) return out;
    try {
        const std::filesystem::path p(path);
        std::error_code ec;
        std::filesystem::path resolved = std::filesystem::weakly_canonical(p, ec);
        if (ec || resolved.empty()) {
            ec.clear();
            resolved = std::filesystem::absolute(p, ec).lexically_normal();
            if (ec || resolved.empty()) {
                resolved = p.lexically_normal();
            }
        }
        out = resolved.string();
        while (out.size() > 1 && out.back() == '/') out.pop_back();
    } catch (...) {
        out.clear();
    }
    return out;
}

std::string escape_tsv_field(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char c : sv) {
        if (c == '\\') {
            out += "\\\\";
        } else if (c == '\t') {
            out += "\\t";
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\r') {
            out += "\\r";
        } else {
            out.push_back(c);
        }
    }
    return out;
}

std::string unescape_tsv_field(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (size_t i = 0; i < sv.size(); ++i) {
        if (sv[i] == '\\' && i + 1 < sv.size()) {
            const char next = sv[i + 1];
            char decoded = 0;
            if (next == '\\') {
                decoded = '\\';
            } else if (next == 't') {
                decoded = '\t';
            } else if (next == 'n') {
                decoded = '\n';
            } else if (next == 'r') {
                decoded = '\r';
            }
            if (decoded != 0) {
                out.push_back(decoded);
                ++i;
                continue;
            }
        }
        out.push_back(sv[i]);
    }
    return out;
}

std::string random_hex_id() {
    std::array<unsigned char, 16> bytes{};
    std::size_t got = 0;
    while (got < bytes.size()) {
        const ssize_t n = ::getrandom(bytes.data() + got, bytes.size() - got, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        got += static_cast<std::size_t>(n);
    }
    if (got < bytes.size()) {
        std::random_device rd;
        for (auto& b : bytes) b = static_cast<unsigned char>(rd());
    }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(32, '0');
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        out[2 * i] = kHex[bytes[i] >> 4];
        out[2 * i + 1] = kHex[bytes[i] & 0x0F];
    }
    return out;
}

bool is_hex_id(std::string_view s) noexcept {
    if (s.size() != 32) return false;
    for (char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

} // namespace mpvx
