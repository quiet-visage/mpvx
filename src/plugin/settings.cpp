#include "plugin/settings.hpp"

#include "plugin/sandbox.hpp"
#include "sdk/json.hpp"

#include <algorithm>
#include <format>
#include <map>
#include <utility>

namespace mpvx::plugin {

std::string setting_problem(const PluginSetting& setting, const PluginSettingValue& value) {
    const auto* const text = std::get_if<std::string>(&value);
    const auto* const number = std::get_if<double>(&value);
    switch (setting.kind) {
        case PluginSettingKind::Toggle: return std::holds_alternative<bool>(value) ? "" : "must be true or false";
        case PluginSettingKind::Number:
            if (number && *number >= setting.min && *number <= setting.max) return "";
            return std::format("must be a number from {} to {}", setting.min, setting.max);
        case PluginSettingKind::Choice:
            if (text && std::ranges::contains(setting.options, *text, &PluginSettingOption::value)) return "";
            return "isn't one of the choices";
        case PluginSettingKind::Text:
            if (!text) return "must be text";
            return text->size() <= setting.max_length ? "" : std::format("must be at most {} bytes long", setting.max_length);
        case PluginSettingKind::Folder:
        case PluginSettingKind::Executable: return text ? "" : "must be a path";
        case PluginSettingKind::Button: return "is a button and has no value";
    }
    return "";
}

PluginSettingsState evaluate_settings(const Manifest& m, const PluginSettings& values, const std::filesystem::path& home,
                                      const std::vector<std::filesystem::path>& mpvx_dirs) {
    PluginSettingsState state;
    std::vector<std::filesystem::path> granted;
    for (const PluginSetting& setting : m.settings) {
        SettingView view{setting, setting.fallback, {}};
        const auto chosen = values.find(setting.key);
        if (chosen != values.end() && setting.kind != PluginSettingKind::Button) {
            view.problem = setting_problem(setting, chosen->second);
            if (view.problem.empty()) view.value = chosen->second;
        }
        const bool executable = setting.kind == PluginSettingKind::Executable;
        const auto* const path = std::get_if<std::string>(&view.value);
        if ((executable || setting.kind == PluginSettingKind::Folder) && path && !path->empty()) {
            if (const auto grant = check_grant(*path, executable, granted, home, mpvx_dirs)) {
                (executable ? state.read_only : state.read_write).push_back(*grant);
                granted.push_back(*grant);
                view.value = grant->string();
            } else {
                view.problem = std::format("{}: {}", *path, grant_error_text(grant.error()));
                view.value = std::string();
            }
        }
        state.settings.push_back(std::move(view));
    }
    return state;
}

Json settings_json(const std::vector<SettingView>& settings) {
    std::map<std::string, PluginSettingValue> values;
    for (const SettingView& s : settings) {
        if (s.setting.kind != PluginSettingKind::Button) values.emplace(s.setting.key, s.value);
    }
    return sdk::json::write(values);
}

} // namespace mpvx::plugin
