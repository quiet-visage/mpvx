// Linux UrlOpener backend: spawns xdg-open (docs/android-port-spec.md §3.3, concern C18). In a container there may be
// no browser that it can find. The desktop portal opens web addresses with the one of the host then.
#if defined(__ANDROID__)
#error "src/platform/linux is never compiled for Android"
#endif

#include "platform/linux/url_opener_xdg.hpp"

#include "mpvx/platform/url_opener.hpp"

#include <spawn.h>
#include <sys/wait.h>
#ifdef MPVX_HAVE_PORTAL
#include <systemd/sd-bus.h>
#endif

#include <algorithm>
#include <cerrno>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

extern char** environ; // NOLINT(readability-redundant-declaration)

namespace mpvx::platform {

namespace {

std::mutex g_mutex;
std::vector<pid_t> g_children; // xdg-open processes not yet reaped

[[nodiscard]] pid_t spawn_xdg_open(std::string target) {
    char prog[] = "xdg-open";
    char* argv[] = {prog, target.data(), nullptr};
    pid_t pid = -1;
    return posix_spawnp(&pid, "xdg-open", nullptr, nullptr, argv, environ) == 0 ? pid : -1;
}

void reap_later(pid_t pid) {
    std::lock_guard lock(g_mutex);
    g_children.push_back(pid);
}

void open_with_portal(const std::string& url) {
#ifdef MPVX_HAVE_PORTAL
    sd_bus* bus = nullptr;
    if (sd_bus_open_user(&bus) < 0) return;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    (void)sd_bus_call_method(bus, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
                             "org.freedesktop.portal.OpenURI", "OpenURI", &err, nullptr, "ssa{sv}", "", url.c_str(), 0);
    sd_bus_error_free(&err);
    sd_bus_flush_close_unref(bus);
#else
    (void)url;
#endif
}

} // namespace

bool is_web_address(std::string_view target) {
    return target.starts_with("https://") || target.starts_with("http://");
}

void open_or_else(const std::string& target, std::chrono::milliseconds patience, const std::function<void()>& otherwise) {
    const pid_t pid = spawn_xdg_open(target);
    if (pid <= 0) return otherwise();
    const auto end = std::chrono::steady_clock::now() + patience;
    while (std::chrono::steady_clock::now() < end) {
        int status = 0;
        const pid_t done = waitpid(pid, &status, WNOHANG);
        if (done < 0 && errno != EINTR) return;
        if (done == pid) {
            if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) otherwise();
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    reap_later(pid);
}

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
    if (is_web_address(target)) {
        std::thread([url = std::string(target)] {
            open_or_else(url, std::chrono::seconds(10), [&url] { open_with_portal(url); });
        }).detach();
        return true;
    }
    const pid_t pid = spawn_xdg_open(std::string(target));
    if (pid <= 0) return false;
    reap_later(pid);
    return true;
}

static_assert(UrlOpenerPort<UrlOpener>);

} // namespace mpvx::platform
