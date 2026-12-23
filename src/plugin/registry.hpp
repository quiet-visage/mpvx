#pragma once

// plugins.json: what mpvx remembers about plugins (docs/plugin-system-spec.md §11.5).

#include "mpvx/remote_uri.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace mpvx::plugin {

// Member names are the JSON names.
struct PluginRecord {
    std::string failed_version;  // given up on (§6.3); "" = none
    bool autostart{false};       // plugin.set_autostart
    bool no_isolation{false};    // the user lets it run without (§7.4)
    friend bool operator==(const PluginRecord&, const PluginRecord&) = default;
};
struct PluginsFile {
    std::string salt;                 // for item IDs (§5.6)
    std::vector<SchemeRule> schemes;  // kept after a plugin is removed (§3.4)
    std::map<std::string, PluginRecord> plugins;
    friend bool operator==(const PluginsFile&, const PluginsFile&) = default;
};

// Several mpvx windows share the file.
class Registry {
public:
    explicit Registry(std::filesystem::path state_dir);

    // A damaged file is renamed to plugins.json.bad, and everything in it is forgotten (E-75).
    [[nodiscard]] PluginsFile load() const;
    // Applies `change` to the file as it is now. False if it couldn't be written.
    bool update(const std::function<void(PluginsFile&)>& change) const;

private:
    [[nodiscard]] PluginsFile read_locked() const;
    std::filesystem::path file_;
};

// The rules in plugins.json, on top of the built-in one. The app installs them before it reads its
// config and history, which contain such addresses.
[[nodiscard]] SchemeTable saved_schemes(const PluginsFile& file);

} // namespace mpvx::plugin
