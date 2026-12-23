#include "sdk/transport.hpp"

#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <csignal>
#include <cstdint>

namespace mpvx::sdk {

namespace {

class FdTransport final : public Transport {
public:
    // `socket`: in == out, and SIGPIPE must not reach mpvx.
    FdTransport(int in, int out, bool socket) : in_(in), out_(out), socket_(socket), wake_(::eventfd(0, EFD_CLOEXEC)) {}
    ~FdTransport() override {
        ::close(in_);
        if (out_ != in_) ::close(out_);
        ::close(wake_);
    }
    FdTransport(const FdTransport&) = delete;
    FdTransport& operator=(const FdTransport&) = delete;

    std::optional<std::string> read() override {
        std::array<pollfd, 2> fds{pollfd{in_, POLLIN, 0}, pollfd{wake_, POLLIN, 0}};
        while (true) {
            if (::poll(fds.data(), fds.size(), -1) < 0) {
                if (errno == EINTR) continue;
                return std::nullopt;
            }
            if (fds[1].revents != 0) return std::nullopt;
            if (fds[0].revents == 0) continue;
            std::array<char, 65536> buf;
            const ssize_t n = ::read(in_, buf.data(), buf.size());
            if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            if (n <= 0) return std::nullopt;
            return std::string(buf.data(), static_cast<std::size_t>(n));
        }
    }

    bool write(std::string_view bytes) override {
        while (!bytes.empty()) {
            const ssize_t n = socket_ ? ::send(out_, bytes.data(), bytes.size(), MSG_NOSIGNAL) : ::write(out_, bytes.data(), bytes.size());
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && errno == EAGAIN) {
                pollfd p{out_, POLLOUT, 0};
                (void)::poll(&p, 1, -1);
                continue;
            }
            if (n <= 0) return false;
            bytes.remove_prefix(static_cast<std::size_t>(n));
        }
        return true;
    }

    void close() override {
        const std::uint64_t one = 1;
        (void)!::write(wake_, &one, sizeof(one));
    }

private:
    const int in_, out_;
    const bool socket_;
    const int wake_;
};

} // namespace

std::unique_ptr<Transport> pipe_transport() {
    const int in = ::fcntl(STDIN_FILENO, F_DUPFD_CLOEXEC, 3);
    const int out = ::fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 3);
    if (const int null = ::open("/dev/null", O_RDONLY | O_CLOEXEC); null >= 0) {
        ::dup2(null, STDIN_FILENO);
        ::close(null);
    }
    ::dup2(STDERR_FILENO, STDOUT_FILENO);
    // This program is the plugin's own. A write to a pipe that mpvx has closed must fail, not kill it.
    ::signal(SIGPIPE, SIG_IGN);
    return std::make_unique<FdTransport>(in, out, false);
}

std::unique_ptr<Transport> in_process_transport(int fd) { return std::make_unique<FdTransport>(fd, fd, true); }

} // namespace mpvx::sdk
