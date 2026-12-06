// Linux UrlOpener backend: spawns xdg-open (docs/android-port-spec.md §3.3, concern C18).
#if defined(__ANDROID__)
#error "src/platform/linux is never compiled for Android"
#endif

#include "mpvx/platform/url_opener.hpp"

#include <spawn.h>
#include <sys/wait.h>

#include <algorithm>
#include <cerrno>
#include <mutex>
#include <string>
#include <vector>

extern char** environ; // NOLINT(readability-redundant-declaration)

namespace mpvx::platform {

namespace {

std::mutex g_mutex;
std::vector<pid_t> g_children; // xdg-open processes not yet reaped

} // namespace

void UrlOpener::reap() {
    std::lock_guard lock(g_mutex);
    std::erase_if(g_children, [](pid_t pid) {
        int status = 0;
        const pid_t res = waitpid(pid, &status, WNOHANG);
        return res == pid || (res < 0 && errno != EINTR);
    });
}

bool UrlOpener::open(std::string_view target) {
    reap();
    if (target.empty()) {
        return false;
    }
    std::string arg(target);
    char prog[] = "xdg-open";
    char* argv[] = {prog, arg.data(), nullptr};
    pid_t pid = -1;
    if (posix_spawnp(&pid, "xdg-open", nullptr, nullptr, argv, environ) != 0 || pid <= 0) {
        return false;
    }
    std::lock_guard lock(g_mutex);
    g_children.push_back(pid);
    return true;
}

static_assert(UrlOpenerPort<UrlOpener>);

} // namespace mpvx::platform
