#pragma once

// Whether plugins can be isolated here, and what happens if not (docs/plugin-system-spec.md §7.4).

#include "mpvx/plugin.hpp"
#include "plugin/sandbox.hpp"

#include <atomic>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace mpvx::plugin {

enum class Isolation : uint8_t { Isolated, Open, Blocked };

// The table in §7.4. `works`: the check passed. `allowed_without`: the user lets this plugin run
// without isolation.
[[nodiscard]] Isolation isolation_for(PluginOrigin origin, std::string_view id, bool allowed_without, bool works) noexcept;
// Ships with mpvx: its code ran inside mpvx before.
[[nodiscard]] bool is_shipped(PluginOrigin origin, std::string_view id) noexcept;

struct IsolationProblem {
    std::string reason;    // for the plugin's page
    std::string commands;  // what the user can run once to fix it; "" if unknown
    friend bool operator==(const IsolationProblem&, const IsolationProblem&) = default;
};

// Runs /usr/bin/true with the full command line of §7.1, without and with network. Blocking.
// `spec`: any plugin's, with folders that exist. `cancel` ends it early.
[[nodiscard]] std::optional<IsolationProblem> check_isolation(const std::filesystem::path& launcher, const std::filesystem::path& bwrap,
                                                              SandboxSpec spec, const std::atomic<bool>* cancel);

// Its parts.
struct AppArmorState {
    bool restricts_namespaces{false};  // Ubuntu's sysctl is 1
    bool has_profile{false};           // for mpvx-plugin-launch
};
[[nodiscard]] IsolationProblem explain_failure(std::string_view output, AppArmorState state, const std::filesystem::path& launcher);
// The note for versions of bwrap with CVE-2026-87766, or whose version can't be read. "" = none.
[[nodiscard]] std::string bwrap_note(std::string_view version_output);
// The note for kernels without Landlock's scope for abstract sockets. "" = none.
[[nodiscard]] std::string abstract_socket_note();

} // namespace mpvx::plugin
