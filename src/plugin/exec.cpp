// mpvx --plugin-exec <id> [arguments] (docs/plugin-system-spec.md §14.1).
#include "plugin/host.hpp"

#include <signal.h>
#include <sys/prctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <print>
#include <string>
#include <utility>
#include <vector>

namespace mpvx::plugin {

namespace {

constexpr int kCantRun = 3;

[[nodiscard]] std::vector<char*> pointers(std::vector<std::string>& strings) {
    std::vector<char*> out;
    for (std::string& s : strings) out.push_back(s.data());
    out.push_back(nullptr);
    return out;
}

} // namespace

// Nothing is printed to stdout: that belongs to the plugin.
int exec_plugin(const std::string& id, std::vector<std::string> args, HostOptions options) {
    Host host(std::move(options), {});  // without app_ready(), it starts nothing
    auto spec = host.prepare(id, std::move(args));
    if (!spec) {
        std::println(stderr, "mpvx: {}", spec.error());
        return kCantRun;
    }
    const std::vector<char*> argv = pointers(spec->argv);
    const std::vector<char*> env = pointers(spec->env);
    const pid_t self = ::getpid();
    const pid_t child = ::fork();
    if (child == 0) {
        // Only system calls here: mpvx has other threads. mpvx-plugin-launch does the same, but a
        // plugin that isn't isolated runs without it.
        if (::prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || ::getppid() != self) ::_exit(kCantRun);
        if (!spec->folder.empty() && ::chdir(spec->folder.c_str()) != 0) ::_exit(kCantRun);
        ::execve(argv.front(), argv.data(), env.data());
        ::_exit(kCantRun);
    }
    if (child < 0) {
        std::println(stderr, "mpvx: The plugin can't be started: {}", std::strerror(errno));
        return kCantRun;
    }
    int status = 0;
    while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

} // namespace mpvx::plugin
