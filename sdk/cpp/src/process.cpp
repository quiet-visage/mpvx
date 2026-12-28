#include "sdk/process.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <format>

extern char** environ;

namespace mpvx::sdk {

std::string find_executable(std::string_view name) {
    std::string out;
    if (name.find('/') != std::string_view::npos) {
        if (::access(std::string(name).c_str(), X_OK) == 0) out.assign(name);
        return out;
    }
    const char* path = std::getenv("PATH");
    std::string_view p = path ? path : "/usr/local/bin:/usr/bin:/bin";
    while (!p.empty()) {
        const auto colon = p.find(':');
        const std::string_view dir = p.substr(0, colon);
        p = colon == std::string_view::npos ? std::string_view{} : p.substr(colon + 1);
        if (dir.empty()) continue;
        out.assign(dir);
        out += '/';
        out += name;
        struct stat st{};
        if (::stat(out.c_str(), &st) == 0 && S_ISREG(st.st_mode) && ::access(out.c_str(), X_OK) == 0) return out;
    }
    out.clear();
    return out;
}

Result<ProcessResult> run_process(const std::vector<std::string>& argv, const ProcessOptions& o) {
    if (argv.empty()) return fail(ErrorCode::Process, "Nothing to run.");
    const std::string could_not_start = std::format("Could not start {}.", argv[0].substr(argv[0].rfind('/') + 1));
    int out_pipe[2];
    int err_pipe[2];
    if (::pipe2(out_pipe, O_CLOEXEC) != 0) return fail(ErrorCode::Process, could_not_start);
    if (::pipe2(err_pipe, O_CLOEXEC) != 0) {
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        return fail(ErrorCode::Process, could_not_start);
    }
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&fa, out_pipe[1], 1);
    posix_spawn_file_actions_adddup2(&fa, err_pipe[1], 2);
    if (o.pass_fd >= 0) posix_spawn_file_actions_adddup2(&fa, o.pass_fd, kPassedFd);  // also if it is the same number
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
    posix_spawnattr_setpgroup(&attr, 0);
    sigset_t none;
    sigemptyset(&none);
    posix_spawnattr_setsigmask(&attr, &none);
    sigset_t def;
    sigemptyset(&def);
    sigaddset(&def, SIGPIPE);
    sigaddset(&def, SIGTERM);
    sigaddset(&def, SIGINT);
    posix_spawnattr_setsigdefault(&attr, &def);

    std::vector<std::string> env;
    for (char** e = environ; e && *e; ++e) {
        if (std::string_view(*e).starts_with("PYTHON")) continue;  // of the program that started mpvx
        env.emplace_back(*e);
    }
    std::vector<char*> envp;
    for (auto& e : env) envp.push_back(e.data());
    envp.push_back(nullptr);
    std::vector<std::string> args = argv;
    std::vector<char*> argp;
    for (auto& a : args) argp.push_back(a.data());
    argp.push_back(nullptr);

    pid_t pid = -1;
    const bool has_slash = args[0].find('/') != std::string::npos;
    const int rc = has_slash ? posix_spawn(&pid, args[0].c_str(), &fa, &attr, argp.data(), envp.data())
                             : posix_spawnp(&pid, args[0].c_str(), &fa, &attr, argp.data(), envp.data());
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&attr);
    ::close(out_pipe[1]);
    ::close(err_pipe[1]);
    if (rc != 0) {
        ::close(out_pipe[0]);
        ::close(err_pipe[0]);
        return fail(ErrorCode::Process, std::format("Could not run {}: {}", args[0], std::strerror(rc)));
    }

    ProcessResult res;
    std::deque<std::string> tail;
    std::string line_buf[2];
    pollfd fds[2] = {{out_pipe[0], POLLIN, 0}, {err_pipe[0], POLLIN, 0}};
    bool open[2] = {true, true};
    bool killed = false;
    bool late = false;
    const auto started = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point term_at{};
    auto emit = [&](std::string_view line) {
        if (o.on_line) o.on_line(line);
        tail.emplace_back(line.substr(0, 1000));
        if (tail.size() > 40) tail.pop_front();
    };
    while (open[0] || open[1]) {
        if (o.timeout.count() > 0 && std::chrono::steady_clock::now() - started > o.timeout) late = true;
        if ((late || (o.cancel && o.cancel->load())) && !killed) {
            ::kill(-pid, SIGTERM);  // the whole group: also stops its children, such as yt-dlp's ffmpeg
            killed = true;
            term_at = std::chrono::steady_clock::now();
        }
        if (killed && std::chrono::steady_clock::now() - term_at > std::chrono::seconds(5)) ::kill(-pid, SIGKILL);
        if (::poll(fds, 2, 200) < 0 && errno != EINTR) break;
        for (int i = 0; i < 2; ++i) {
            if (!open[i] || !(fds[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            char buf[16384];
            const ssize_t n = ::read(fds[i].fd, buf, sizeof(buf));
            if (n <= 0) {
                open[i] = false;
                fds[i].fd = -1;
                continue;
            }
            const std::string_view chunk(buf, static_cast<std::size_t>(n));
            if (i == 0 && o.capture_stdout) {
                if (res.stdout_data.size() + chunk.size() <= o.max_stdout) res.stdout_data.append(chunk);
                continue;
            }
            line_buf[i].append(chunk);
            std::size_t nl;
            while ((nl = line_buf[i].find_first_of("\r\n")) != std::string::npos) {
                if (nl > 0) emit(std::string_view(line_buf[i]).substr(0, nl));
                line_buf[i].erase(0, nl + 1);
            }
            if (line_buf[i].size() > 65536) line_buf[i].clear();
        }
    }
    for (auto& lb : line_buf) {
        if (!lb.empty()) emit(lb);
    }
    ::close(out_pipe[0]);
    ::close(err_pipe[0]);
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    res.tail.assign(tail.begin(), tail.end());
    if (o.cancel && o.cancel->load()) return fail(ErrorCode::Cancelled, "Cancelled.");
    if (late) return fail(ErrorCode::Timeout, "The program took too long.");
    res.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
    return res;
}

} // namespace mpvx::sdk
