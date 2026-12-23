#include "plugin/isolation.hpp"

#include "plugin/manifest.hpp"
#include "sdk/process.hpp"

#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <format>
#include <fstream>
#include <system_error>
#include <utility>

#ifndef SYS_landlock_create_ruleset
#define SYS_landlock_create_ruleset 444
#endif

namespace mpvx::plugin {

namespace fs = std::filesystem;

namespace {

constexpr std::array<std::string_view, 1> kShippedIds{"gdrive"};

[[nodiscard]] AppArmorState apparmor_state() {
    AppArmorState s;
    std::ifstream in("/proc/sys/kernel/apparmor_restrict_unprivileged_userns");
    int value = 0;
    s.restricts_namespaces = (in >> value) && value == 1;
    std::error_code ec;
    s.has_profile = fs::exists("/etc/apparmor.d/mpvx-plugin-launch", ec);
    return s;
}

} // namespace

bool is_shipped(PluginOrigin origin, std::string_view id) noexcept {
    return (origin == PluginOrigin::Bundled || origin == PluginOrigin::Index) && std::ranges::contains(kShippedIds, id);
}

Isolation isolation_for(PluginOrigin origin, std::string_view id, bool allowed_without, bool works) noexcept {
    const bool reviewed = origin == PluginOrigin::Bundled || origin == PluginOrigin::Index;
    Isolation out = Isolation::Blocked;
    if (works && (reviewed || !allowed_without)) {
        out = Isolation::Isolated;
    } else if (allowed_without || is_shipped(origin, id)) {
        out = Isolation::Open;
    }
    return out;
}

IsolationProblem explain_failure(std::string_view output, AppArmorState state, const fs::path& launcher) {
    IsolationProblem p;
    if (state.restricts_namespaces && !state.has_profile) {
        // <prefix>/lib/mpvx/mpvx-plugin-launch → <prefix>/share/mpvx/apparmor/mpvx-plugin-launch
        const fs::path profile = launcher.parent_path().parent_path().parent_path() / "share/mpvx/apparmor/mpvx-plugin-launch";
        p.reason = "This system needs a one-time permission before mpvx can isolate plugins.";
        p.commands = std::format("sudo install -m 644 '{}' /etc/apparmor.d/\nsudo apparmor_parser -r /etc/apparmor.d/mpvx-plugin-launch", profile.string());
    } else {
        p.reason = output.empty() ? "The sandbox can't be started." : std::string(output);
    }
    return p;
}

std::optional<IsolationProblem> check_isolation(const fs::path& launcher, const fs::path& bwrap, SandboxSpec spec, const std::atomic<bool>* cancel) {
    std::optional<IsolationProblem> problem;
    std::error_code ec;
    if (!fs::exists(bwrap, ec)) {
        problem = {"Bubblewrap isn't installed. Install the package \"bubblewrap\".", ""};
    } else if (!fs::exists(launcher, ec)) {
        problem = {std::format("'{}' is missing. Reinstall mpvx.", launcher.string()), ""};
    }
    const SystemLayout sys = probe_system_layout();
    spec.command = {"/usr/bin/true"};
    for (const bool network : {false, true}) {
        if (problem) break;
        spec.network = network;
        std::vector<std::string> argv{launcher.string(), std::to_string(::getpid()), bwrap.string()};
        argv.append_range(sandbox_argv(spec, sys));
        const auto r = sdk::run_process(argv, false, {}, cancel);
        if (r && r->exit_code == 0) continue;
        std::string output;
        if (!r) {
            output = r.error().code == sdk::ErrorCode::Cancelled ? "The check took longer than 5 seconds." : r.error().message;
        } else {
            for (const std::string& line : r->tail) output += (output.empty() ? "" : "\n") + line;
        }
        problem = explain_failure(output, apparmor_state(), launcher);
    }
    return problem;
}

std::string bwrap_note(std::string_view version_output) {
    while (version_output.ends_with('\n')) version_output.remove_suffix(1);
    const auto newer = compare_versions(version_output.substr(version_output.rfind(' ') + 1), "0.12.0");
    if (newer && *newer >= 0) return {};
    return "Your version of bubblewrap has a known security problem. mpvx doesn't use the affected feature, but you should update it.";
}

std::string abstract_socket_note() {
    if (::syscall(SYS_landlock_create_ruleset, nullptr, 0UL, 1U /* LANDLOCK_CREATE_RULESET_VERSION */) >= 6) return {};
    return "On this system, plugins that can use the network may also reach other programs' abstract sockets, for example an X server's. "
           "Linux 6.12 or newer with Landlock prevents that.";
}

} // namespace mpvx::plugin
