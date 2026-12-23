#pragma once

// mpvx-plugin.json: what a plugin is and what it asks for (docs/plugin-system-spec.md §4.2, §10.3).

#include "mpvx/plugin.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace mpvx::plugin {

inline constexpr std::size_t kMaxManifestBytes = 256u << 10;
inline constexpr std::string_view kManifestName = "mpvx-plugin.json";

enum class PluginSettingKind : uint8_t { Toggle, Choice, Number, Text, Folder, Executable, Button };

struct PluginSettingOption {
    std::string value;
    std::string label;
};

using PluginSettingValue = std::variant<bool, double, std::string>;

struct PluginSetting {
    std::string key;
    PluginSettingKind kind{PluginSettingKind::Toggle};
    std::string label, help, group;
    PluginSettingValue fallback;  // the manifest's `default`; "" for Folder, Executable and Button
    std::vector<PluginSettingOption> options;                // Choice
    double min{0}, max{0}, step{0};                          // Number
    std::string placeholder;                                 // Text
    std::size_t max_length{kMaxTextSetting};                 // Text, in bytes
    std::string command;                                     // Button

    static constexpr std::size_t kMaxTextSetting = 4096;     // the TOML reader's limit
};

struct PluginCommand {
    std::string id;
    std::string label;
    std::vector<std::string> contexts;  // player, item, link, global
    std::string shortcut;               // "" = none
};

struct Manifest {
    int manifest{1};
    std::string id, name, version, description, author, license, homepage;
    int protocol{0};
    enum class Runtime : uint8_t { Native, Python3 } runtime{Runtime::Native};
    std::string entry, min_version;
    std::vector<std::string> activation;
    std::vector<Permission> permissions;
    std::vector<SchemeRule> schemes;
    std::vector<std::string> stream_hosts, auth_hosts, links;
    std::vector<PluginSetting> settings;
    std::vector<PluginCommand> commands;

    [[nodiscard]] bool has(Permission p) const noexcept;
    [[nodiscard]] bool activates_on(std::string_view what) const noexcept;
};

struct ManifestError {
    std::string field;  // "" for the file as a whole
    std::string message;
    friend bool operator==(const ManifestError&, const ManifestError&) = default;
};

[[nodiscard]] std::expected<Manifest, ManifestError> parse_manifest(std::string_view json);
// The manifest of a plugin's folder. Also checks that run.entry is a file in it, not a symlink.
[[nodiscard]] std::expected<Manifest, ManifestError> load_package(const std::filesystem::path& folder);
// The same, but returns everything that is wrong with it; the manifest is only usable if that's nothing.
[[nodiscard]] std::vector<ManifestError> check_package(const std::filesystem::path& folder, Manifest& manifest);

// SemVer 2.0 precedence: <0, 0 or >0. nullopt if either isn't a semantic version.
[[nodiscard]] std::optional<int> compare_versions(std::string_view a, std::string_view b);

[[nodiscard]] bool is_plugin_id(std::string_view s) noexcept;     // [a-z][a-z0-9-]{1,31}
[[nodiscard]] bool is_host_name(std::string_view s) noexcept;     // lowercase, at least two labels, no IP address
[[nodiscard]] bool is_host_pattern(std::string_view s) noexcept;  // the same, or "*." and one of those
// `host` in any case. "*.example.com" covers every depth below example.com, but not itself.
[[nodiscard]] bool host_matches(std::string_view host, const std::vector<std::string>& patterns);

} // namespace mpvx::plugin
