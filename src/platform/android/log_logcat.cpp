// Logging to logcat (docs/android-port-spec.md §5.5, Phase 1 variant): stdout/stderr are
// /dev/null for apps, so both are redirected into pipes whose reader threads forward each
// line to __android_log_write (stdout -> INFO, stderr -> WARN, tag "mpvx").
#include "android_platform.hpp"

#include "mpvx/platform/debug_flag.hpp"

#include <android/log.h>
#include <sys/system_properties.h>
#include <unistd.h>

#include <cstdio>
#include <print>
#include <string>
#include <thread>

namespace mpvx::platform::android {

namespace {

void pump(int fd, int priority) {
    std::string line;
    char buf[1024];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof buf);
        if (n <= 0) break;
        for (ssize_t i = 0; i < n; ++i) {
            if (buf[i] == '\n') {
                __android_log_write(priority, "mpvx", line.c_str());
                line.clear();
            } else {
                line.push_back(buf[i]);
            }
        }
        if (line.size() > 4000) { // logcat truncates long entries anyway
            __android_log_write(priority, "mpvx", line.c_str());
            line.clear();
        }
    }
}

// Returns the write end of a pipe whose reader thread forwards lines to logcat.
int make_sink(int priority) {
    int fds[2];
    if (::pipe(fds) != 0) return -1;
    std::thread([fd = fds[0], priority] { pump(fd, priority); }).detach();
    return fds[1];
}

} // namespace

void start_logcat_pipe() {
    // The pipes are made once per process. They are re-attached on every call: when the activity
    // is recreated in the same process, Slint redirects stdout/stderr again before slint_main().
    static const int out_sink = make_sink(ANDROID_LOG_INFO);
    static const int err_sink = make_sink(ANDROID_LOG_WARN);
    std::fflush(stdout);
    std::fflush(stderr);
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    std::setvbuf(stderr, nullptr, _IOLBF, 0);
    if (out_sink >= 0) ::dup2(out_sink, STDOUT_FILENO);
    if (err_sink >= 0) ::dup2(err_sink, STDERR_FILENO);
}

std::string debug_prop(const char* name) {
    char value[PROP_VALUE_MAX] = {};
    const std::string key = std::string("debug.mpvx.") + name;
    const int len = __system_property_get(key.c_str(), value);
    return len > 0 ? std::string(value, static_cast<size_t>(len)) : std::string{};
}

} // namespace mpvx::platform::android

namespace mpvx::platform {

// Debug switches (spec §5.6): debug.mpvx.<name> system properties.
std::optional<std::string> debug_flag(std::string_view name) {
    const std::string n(name);
    std::string v = android::debug_prop(n.c_str());
    if (v.empty()) return std::nullopt;
    std::println(stderr, "[mpvx] debug switch {} = {}", n, v);
    return v;
}

} // namespace mpvx::platform
