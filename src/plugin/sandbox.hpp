#pragma once

// What a plugin can see of the system (docs/plugin-system-spec.md §7).

#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace mpvx::plugin {

struct SandboxSpec {
    std::string id, instance;
    std::filesystem::path plugin_dir, state_dir, cache_data_dir, run_dir;
    std::vector<std::string> command;                          // after "--"
    std::vector<std::filesystem::path> read_write, read_only;  // §7.3 grants, from check_grant()
    bool network{false};
};

// What the real system looks like.
struct SystemLayout {
    std::vector<std::pair<std::string, std::string>> root_links;  // {"/lib64","usr/lib64"}; "" = a real folder
    std::vector<std::filesystem::path> etc;                       // the files of §7.1 under /etc that exist
    std::filesystem::path resolv_conf_target;                     // "" = not a symlink
};
[[nodiscard]] SystemLayout probe_system_layout();

// The arguments of bwrap, from "--unshare-all" to the plugin's own command.
[[nodiscard]] std::vector<std::string> sandbox_argv(const SandboxSpec& spec, const SystemLayout& sys);

enum class GrantError : uint8_t { NotAbsolute, Missing, WrongType, Reserved, MpvxData, WholeHome, Nested };

// Whether a plugin may be given the path the user chose. Returns it with every symlink resolved,
// which is the path to mount and to tell the plugin. `others`: what this plugin has already.
[[nodiscard]] std::expected<std::filesystem::path, GrantError> check_grant(
    const std::filesystem::path& chosen, bool executable, const std::vector<std::filesystem::path>& others,
    const std::filesystem::path& home, const std::vector<std::filesystem::path>& mpvx_dirs);
[[nodiscard]] std::string grant_error_text(GrantError e);

// `inner` is `outer` or below it. Both absolute and normal.
[[nodiscard]] bool path_within(const std::filesystem::path& inner, const std::filesystem::path& outer);

} // namespace mpvx::plugin
