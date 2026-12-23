#pragma once

// The plugin's settings, as mpvx-plugin.json declares them (docs/plugin-system-spec.md §10.3).

#include "cloud/types.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace mpvx::gdrive {

struct Settings {
    cloud::CloudPrefs prefs;
    std::string js_runtime;  // a program, "" = search for one
};

// What mpvx sends has every setting, and each value is valid. Something else gives the defaults.
[[nodiscard]] Settings read_settings(std::string_view json);
// "en, pt-BR" → {"en", "pt-BR"}
[[nodiscard]] std::vector<std::string> split_languages(std::string_view text);

} // namespace mpvx::gdrive
