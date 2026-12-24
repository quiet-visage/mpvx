#include "plugin/process.hpp"

#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <format>
#include <utility>

namespace mpvx::plugin {

namespace {

// §5.5: messages per second. Log lines get the same.
constexpr double kLinesPerSecond = 500;
constexpr double kLineBurst = 2000;
// After the plugin is gone, a pipe holds at most its capacity. A child that outlived it (only
// possible without bwrap) could go on writing.
constexpr std::size_t kMaxAfterExit = 1u << 20;

void close_fd(int& fd) noexcept {
    if (fd >= 0) ::close(fd);
    fd = -1;
}

} // namespace

void LineLimiter::take(std::size_t lines, Time now) {
    const double passed = std::chrono::duration<double>(now - at_).count();
    at_ = now;
    left_ = std::min(burst_, left_ + std::max(0.0, passed) * rate_) - static_cast<double>(lines);
}

std::chrono::milliseconds LineLimiter::wait() const {
    if (left_ >= 0) return std::chrono::milliseconds(0);
    return std::chrono::ceil<std::chrono::milliseconds>(std::chrono::duration<double>(-left_ / rate_));
}

Process::Process(Loop& loop, Handlers handlers, double time_scale)
    : loop_(loop),
      h_(std::move(handlers)),
      time_scale_(time_scale),
      out_{.limit = LineLimiter(kLinesPerSecond, kLineBurst, Loop::Clock::now())},
      err_{.limit = LineLimiter(kLinesPerSecond, kLineBurst, Loop::Clock::now())} {}

std::expected<std::unique_ptr<Process>, std::string> Process::start(Loop& loop, const ProcessSpec& spec, Handlers handlers, double time_scale) {
    std::expected<std::unique_ptr<Process>, std::string> result(std::unique_ptr<Process>(new Process(loop, std::move(handlers), time_scale)));
    Process& p = **result;
    p.group_ = spec.kill_group;
    if (spec.linked) {
        if (std::string problem = p.start_linked(spec.linked); !problem.empty()) result = std::unexpected(std::move(problem));
        return result;
    }

    // stdin is a socket, because writing to one can be told not to raise SIGPIPE (§3.3).
    std::array<int, 2> in{-1, -1}, out{-1, -1}, err{-1, -1};
    const auto close_all = [&] {
        for (auto* pair : {&in, &out, &err}) {
            for (int& fd : *pair) close_fd(fd);
        }
    };
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, in.data()) != 0 || ::pipe2(out.data(), O_CLOEXEC) != 0 ||
        ::pipe2(err.data(), O_CLOEXEC) != 0) {
        result = std::unexpected(std::format("no pipes: {}", std::strerror(errno)));
        close_all();
        return result;
    }

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, in[1], 0);
    posix_spawn_file_actions_adddup2(&actions, out[1], 1);
    posix_spawn_file_actions_adddup2(&actions, err[1], 2);
    posix_spawn_file_actions_addclosefrom_np(&actions, 3);
    if (!spec.folder.empty()) posix_spawn_file_actions_addchdir_np(&actions, spec.folder.c_str());
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    // Its own process group, so that Ctrl+C in mpvx's terminal doesn't reach it before mpvx.
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
    posix_spawnattr_setpgroup(&attr, 0);
    sigset_t set;
    sigemptyset(&set);
    posix_spawnattr_setsigmask(&attr, &set);
    sigfillset(&set);
    posix_spawnattr_setsigdefault(&attr, &set);

    std::vector<char*> argv, env;
    for (const std::string& a : spec.argv) argv.push_back(const_cast<char*>(a.c_str()));
    for (const std::string& e : spec.env) env.push_back(const_cast<char*>(e.c_str()));
    argv.push_back(nullptr);
    env.push_back(nullptr);
    const int rc = spec.argv.empty() ? EINVAL : ::posix_spawn(&p.pid_, argv[0], &actions, &attr, argv.data(), env.data());
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    if (rc != 0) {
        p.pid_ = -1;
        result = std::unexpected(std::format("{}: {}", spec.argv.empty() ? "nothing to run" : spec.argv[0], std::strerror(rc)));
        close_all();
        return result;
    }

    // Nothing else waits for this child, so its ID can't have been reused yet.
    // The system call, because <sys/pidfd.h> can't be used from C++ in some versions of glibc.
    p.pidfd_ = static_cast<int>(::syscall(SYS_pidfd_open, p.pid_, 0));
    p.in_ = std::exchange(in[0], -1);
    p.out_.fd = std::exchange(out[0], -1);
    p.err_.fd = std::exchange(err[0], -1);
    close_all();
    if (p.pidfd_ < 0) {
        result = std::unexpected(std::format("pidfd: {}", std::strerror(errno)));
        return result;
    }
    for (const int fd : {p.in_, p.out_.fd, p.err_.fd}) ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
    loop.watch(p.pidfd_, EPOLLIN, [&p](std::uint32_t) { p.exited(); });
    loop.watch(p.out_.fd, EPOLLIN, [&p](std::uint32_t) { p.read_from(p.out_, p.h_.on_output, false); });
    loop.watch(p.err_.fd, EPOLLIN, [&p](std::uint32_t) { p.read_from(p.err_, p.h_.on_log, false); });
    return result;
}

// One socket for both directions, but two descriptors, because each is watched for something else.
std::string Process::start_linked(const std::function<int(int)>& run) {
    std::array<int, 2> pair{-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair.data()) != 0) return std::format("no socket: {}", std::strerror(errno));
    in_ = pair[0];
    out_.fd = ::fcntl(pair[0], F_DUPFD_CLOEXEC, 3);
    pidfd_ = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (out_.fd < 0 || pidfd_ < 0) {
        close_fd(pair[1]);
        close_fd(out_.fd);
        close_fd(pidfd_);
        return "no more descriptors";
    }
    ::fcntl(in_, F_SETFL, ::fcntl(in_, F_GETFL) | O_NONBLOCK);
    loop_.watch(pidfd_, EPOLLIN, [this](std::uint32_t) { exited(); });
    loop_.watch(out_.fd, EPOLLIN, [this](std::uint32_t) { read_from(out_, h_.on_output, false); });
    thread_ = std::thread([this, run, fd = pair[1]] {
        thread_result_ = run(fd);
        (void)::eventfd_write(pidfd_, 1);
    });
    return "";
}

Process::~Process() {
    *alive_ = false;
    loop_.cancel(hung_);
    close_pipe(out_);
    close_pipe(err_);
    if (waiting_to_write_) loop_.unwatch(in_);
    close_fd(in_);
    if (thread_.joinable()) thread_.join();
    if (pid_ > 0) {
        kill();
        int status = 0;
        while (::waitpid(pid_, &status, 0) < 0 && errno == EINTR) {}
    }
    if (pidfd_ >= 0) loop_.unwatch(pidfd_);
    close_fd(pidfd_);
}

void Process::kill() {
    if (thread_.joinable()) {
        if (const int fd = in_ >= 0 ? in_ : out_.fd; fd >= 0) (void)::shutdown(fd, SHUT_RDWR);
        return;
    }
    if (pid_ <= 0) return;
    if (group_) (void)::kill(-pid_, SIGKILL);
    (void)::kill(pid_, SIGKILL);
}

void Process::close_pipe(Pipe& p) {
    loop_.cancel(std::exchange(p.resume, 0));
    if (p.fd >= 0) loop_.unwatch(p.fd);
    close_fd(p.fd);
}

// `to_end`: whatever is left, after the process ended.
void Process::read_from(Pipe& p, const std::function<void(std::string_view)>& deliver, bool to_end) {
    static thread_local std::array<char, 64 << 10> buf;
    const auto alive = alive_;
    std::size_t total = 0;
    while (p.fd >= 0) {
        const ssize_t n = ::read(p.fd, buf.data(), buf.size());
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) break;
        if (n <= 0) {
            close_pipe(p);
            if (&p == &out_ && !to_end && h_.on_output_end) h_.on_output_end();
            return;
        }
        const std::string_view bytes(buf.data(), static_cast<std::size_t>(n));
        p.limit.take(static_cast<std::size_t>(std::ranges::count(bytes, '\n')), Loop::Clock::now());
        deliver(bytes);
        if (!*alive) return;
        total += bytes.size();
        if (!to_end || total >= kMaxAfterExit) break;  // the others get their turn
    }
    if (!to_end) update_reading(p);
}

// Stops reading while the plugin is too noisy or doesn't read its replies: its pipe fills up and
// makes it wait. Unwatched rather than watched for nothing, because epoll always reports a hang-up.
void Process::update_reading(Pipe& p) {
    if (p.fd < 0) return;
    const auto wait = p.limit.wait();
    const bool pause = wait.count() > 0 || (&p == &out_ && outbox_.full());
    if (wait.count() > 0 && p.resume == 0) {
        p.resume = loop_.at(Loop::Clock::now() + wait, [this, &p] {
            p.resume = 0;
            p.limit.take(0, Loop::Clock::now());
            update_reading(p);
        });
    }
    if (pause == p.paused) return;
    p.paused = pause;
    if (pause) {
        loop_.unwatch(p.fd);
    } else {
        loop_.watch(p.fd, EPOLLIN, [this, &p](std::uint32_t) { read_from(p, &p == &out_ ? h_.on_output : h_.on_log, false); });
    }
}

bool Process::send(std::string line) {
    if (in_ < 0 || closing_) return false;
    const bool ok = outbox_.push(std::move(line), Loop::Clock::now());
    after_push();
    return ok;
}

void Process::send_state(std::string_view kind, std::string line) {
    if (in_ < 0 || closing_) return;
    outbox_.push_state(kind, std::move(line), Loop::Clock::now());
    after_push();
}

void Process::send_reply(std::string line, bool counted) {
    if (in_ < 0 || closing_) return;
    outbox_.push_reply(std::move(line), counted, Loop::Clock::now());
    after_push();
}

void Process::after_push() {
    if (!waiting_to_write_) flush();
    if (const auto since = outbox_.full_since(); since && hung_ == 0) {
        hung_ = loop_.at(*since + std::chrono::duration_cast<Loop::Clock::duration>(kOutboxPatience * time_scale_), [this] {
            hung_ = 0;
            if (h_.on_hung) h_.on_hung();
        });
    } else if (!since) {
        loop_.cancel(std::exchange(hung_, 0));
    }
    update_reading(out_);
}

void Process::flush() {
    bool blocked = false;
    while (in_ >= 0 && !outbox_.empty() && !blocked) {
        const std::string_view bytes = outbox_.front();
        const ssize_t n = ::send(in_, bytes.data(), bytes.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n >= 0) {
            outbox_.written(static_cast<std::size_t>(n), Loop::Clock::now());
        } else if (errno == EAGAIN) {
            blocked = true;
        } else if (errno != EINTR) {  // it closed its stdin, or it is gone
            outbox_ = {};
            closing_ = true;
        }
    }
    if (blocked != waiting_to_write_) {
        waiting_to_write_ = blocked;
        if (blocked) {
            loop_.watch(in_, EPOLLOUT, [this](std::uint32_t) {
                flush();
                after_push();
            });
        } else {
            loop_.unwatch(in_);
        }
    }
    if (closing_ && !blocked && in_ >= 0) {
        (void)::shutdown(in_, SHUT_WR);  // a thread's socket has a second descriptor
        close_fd(in_);
    }
}

void Process::close_input() {
    closing_ = true;
    if (!waiting_to_write_) flush();
}

void Process::exited() {
    siginfo_t info{};
    if (thread_.joinable()) {
        thread_.join();
        info.si_code = CLD_EXITED;
        info.si_status = thread_result_;
    } else if (::waitid(P_PIDFD, static_cast<id_t>(pidfd_), &info, WEXITED | WNOHANG) != 0) {
        if (errno != ECHILD) return;
        info.si_code = CLD_EXITED;  // it has ended, but the kernel didn't keep how
    } else if (info.si_pid == 0) {
        return;
    }
    loop_.unwatch(pidfd_);
    if (group_) (void)::kill(-pid_, SIGKILL);  // what it left behind
    pid_ = -1;
    loop_.cancel(std::exchange(hung_, 0));
    const auto alive = alive_;
    read_from(out_, h_.on_output, true);
    if (*alive) read_from(err_, h_.on_log, true);
    if (!*alive) return;
    close_pipe(out_);
    close_pipe(err_);
    const bool by_signal = info.si_code != CLD_EXITED;
    h_.on_exit(by_signal ? 0 : info.si_status, by_signal ? info.si_status : 0);
}

} // namespace mpvx::plugin
