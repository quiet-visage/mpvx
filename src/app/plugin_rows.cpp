#include "app/plugin_rows.hpp"

#include <format>
#include <string>
#include <utility>
#include <variant>

namespace mpvx::app {

using plugin::PluginSettingKind;

std::vector<PluginButton> button_rows(const std::vector<plugin::ErrorAction>& actions) {
    std::vector<PluginButton> out;
    for (const plugin::ErrorAction& a : actions) out.push_back({shared(a.label), a.danger});
    return out;
}

SettingRow setting_row(int index, const plugin::SettingView& v) {
    const plugin::PluginSetting& s = v.setting;
    SettingRow r{};
    r.id = index;
    r.label = shared(s.label);
    r.help = shared(s.help);
    r.group = shared(s.group);
    r.choice_index = -1;
    r.modified = v.value != s.fallback;
    r.error = shared(v.problem);
    std::vector<slint::SharedString> choices;
    const auto text = [](const plugin::PluginSettingValue& value) {
        const auto* const t = std::get_if<std::string>(&value);
        return t ? *t : std::string();
    };
    switch (s.kind) {
        case PluginSettingKind::Toggle:
            r.kind = ::SettingKind::Toggle;
            r.bool_value = v.value == plugin::PluginSettingValue(true);
            r.default_text = s.fallback == plugin::PluginSettingValue(true) ? "On" : "Off";
            break;
        case PluginSettingKind::Number: {
            r.kind = ::SettingKind::Slider;
            const auto* const n = std::get_if<double>(&v.value);
            const auto* const fallback = std::get_if<double>(&s.fallback);
            r.number_value = static_cast<float>(n ? *n : s.min);
            r.min = static_cast<float>(s.min);
            r.max = static_cast<float>(s.max);
            r.step = static_cast<float>(s.step);
            r.value_text = shared(std::format("{}", n ? *n : s.min));
            r.default_text = shared(std::format("{}", fallback ? *fallback : s.min));
            break;
        }
        case PluginSettingKind::Choice:
            r.kind = s.options.size() <= 5 ? ::SettingKind::Segmented : ::SettingKind::Dropdown;
            for (std::size_t i = 0; i < s.options.size(); ++i) {
                choices.push_back(shared(s.options[i].label));
                if (s.options[i].value == text(v.value)) r.choice_index = static_cast<int>(i);
                if (s.options[i].value == text(s.fallback)) r.default_text = shared(s.options[i].label);
            }
            break;
        case PluginSettingKind::Text:
            r.kind = ::SettingKind::Text;
            r.value_text = shared(text(v.value));
            r.placeholder = shared(s.placeholder);
            r.default_text = shared(text(s.fallback));
            break;
        case PluginSettingKind::Executable:
        case PluginSettingKind::Folder:
            r.kind = ::SettingKind::Folder;
            r.value_text = shared(text(v.value).empty() ? "None" : text(v.value));
            r.default_text = "None";
            break;
        case PluginSettingKind::Button:
            r.kind = ::SettingKind::Button;
            r.value_text = r.label;
            r.modified = false;
            break;
    }
    r.choices = std::make_shared<slint::VectorModel<slint::SharedString>>(std::move(choices));
    r.items = std::make_shared<slint::VectorModel<RootItem>>();
    return r;
}

} // namespace mpvx::app
