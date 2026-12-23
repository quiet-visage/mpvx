#pragma once

// The --plugin-* options (docs/plugin-system-spec.md §16) and where the plugin parts are installed.

#include "mpvx/plugin.hpp"

#include <expected>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mpvx::platform {

struct CommandLine {
    std::string open_target;
    std::optional<plugin::DevPlugin> dev;        // --plugin-dev
    std::optional<std::filesystem::path> check;  // --plugin-check
    std::string exec;                            // --plugin-exec: the plugin's ID
    std::vector<std::string> exec_args;
};

inline constexpr std::string_view kPluginUsage = "Usage: mpvx [file or address]\n"
                                                 "       mpvx --plugin-dev <folder> [--plugin-no-sandbox] [file or address]\n"
                                                 "       mpvx --plugin-check <folder>\n"
                                                 "       mpvx --plugin-exec <plugin> [arguments]\n";

// `args` without the program's name. The error is one line for the user; exit with 2.
[[nodiscard]] std::expected<CommandLine, std::string> parse_command_line(std::span<const char* const> args);

// Installed, `program` is <prefix>/bin/mpvx, and the rest is in <prefix>/lib/mpvx. In a build
// folder, mpvx-plugin-launch is next to it.
[[nodiscard]] plugin::HostOptions plugin_host_options(const std::filesystem::path& program);

} // namespace mpvx::platform
