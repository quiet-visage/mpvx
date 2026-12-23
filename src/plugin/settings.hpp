#pragma once

// The settings a plugin declares, with the values from config.toml (docs/plugin-system-spec.md §7.3,
// §10.3).

#include "plugin/manifest.hpp"

#include <filesystem>
#include <string>
#include <vector>

namespace mpvx::plugin {

// Why the value can't be used; "" = it can. For folders and programs, only whether it is text.
[[nodiscard]] std::string setting_problem(const PluginSetting& setting, const PluginSettingValue& value);

struct PluginSettingsState {
    std::vector<SettingView> settings;                         // as declared; a value that can't be used is the default
    std::vector<std::filesystem::path> read_write, read_only;  // what the plugin may see because of them
};
// Looks at the file system, so it is done again before every start (H-22).
[[nodiscard]] PluginSettingsState evaluate_settings(const Manifest& m, const PluginSettings& values, const std::filesystem::path& home,
                                                    const std::vector<std::filesystem::path>& mpvx_dirs);

// {"key": value, …} for the plugin: every setting except buttons.
[[nodiscard]] Json settings_json(const std::vector<SettingView>& settings);

} // namespace mpvx::plugin
