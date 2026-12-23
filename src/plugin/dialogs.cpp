#include "plugin/dialogs.hpp"

#include "plugin/settings.hpp"

#include <algorithm>
#include <format>
#include <utility>

namespace mpvx::plugin {

bool Dialogs::open(std::string_view plugin) const {
    return std::ranges::any_of(open_, [&](const auto& o) { return o.second.prompt.plugin == plugin; });
}

const Prompt* Dialogs::find(std::uint64_t ticket) const {
    const auto it = open_.find(ticket);
    return it == open_.end() ? nullptr : &it->second.prompt;
}

std::uint64_t Dialogs::show(Prompt p, std::optional<RequestId> request, OnAnswer on_answer) {
    p.ticket = ++last_;
    {
        std::lock_guard lock(mutex_);
        open_.emplace(last_, Open{std::move(p), std::move(request), std::move(on_answer)});
    }
    changed_();
    return last_;
}

void Dialogs::finish(Entry it, Result<PromptAnswer> a) {
    OnAnswer on_answer = std::move(it->second.on_answer);
    {
        std::lock_guard lock(mutex_);
        open_.erase(it);
    }
    on_answer(std::move(a));
    changed_();
}

void Dialogs::answer(std::uint64_t ticket, PromptAnswer a) {
    const auto it = open_.find(ticket);
    if (it == open_.end()) return;
    if (a.accepted) {
        if (it->second.prompt.kind == Prompt::Kind::SignIn) return;  // only the browser can finish it
        if (it->second.prompt.kind == Prompt::Kind::Form) {
            if (std::string problem = complete_form(it->second.prompt.fields, a); !problem.empty()) return refuse(ticket, std::move(problem));
        }
    }
    finish(it, std::move(a));
}

void Dialogs::refuse(std::uint64_t ticket, std::string problem) {
    const auto it = open_.find(ticket);
    if (it == open_.end()) return;
    {
        std::lock_guard lock(mutex_);
        it->second.prompt.problem = std::move(problem);
    }
    changed_();
}

void Dialogs::withdraw(std::uint64_t ticket) {
    const auto it = open_.find(ticket);
    if (it == open_.end()) return;
    {
        std::lock_guard lock(mutex_);
        open_.erase(it);
    }
    changed_();
}

void Dialogs::cancel(std::string_view plugin, const RequestId& request) {
    const auto it = std::ranges::find_if(open_, [&](const auto& o) { return o.second.prompt.plugin == plugin && o.second.request == request; });
    if (it != open_.end()) finish(it, fail(ErrorCode::Cancelled, "cancelled"));
}

void Dialogs::close(std::string_view plugin) {
    const auto it = std::ranges::find_if(open_, [&](const auto& o) { return o.second.prompt.plugin == plugin; });
    if (it != open_.end()) finish(it, fail(ErrorCode::Cancelled, "the plugin has stopped"));
}

std::vector<Prompt> Dialogs::list() const {
    std::lock_guard lock(mutex_);
    std::vector<Prompt> out;
    for (const auto& [ticket, o] : open_) out.push_back(o.prompt);
    return out;
}

std::string complete_form(const std::vector<FormField>& fields, PromptAnswer& a) {
    PluginSettings values;
    std::map<std::string, std::vector<std::string>> checked;
    for (const FormField& f : fields) {
        const PluginSetting& s = f.setting;
        if (f.checklist) {
            const auto it = a.checked.find(s.key);
            std::vector<std::string> chosen;  // in the order of the list
            for (const PluginSettingOption& o : s.options) {
                if (std::ranges::contains(it == a.checked.end() ? f.checked : it->second, o.value)) chosen.push_back(o.value);
            }
            checked.emplace(s.key, std::move(chosen));
            continue;
        }
        const auto it = a.values.find(s.key);
        PluginSettingValue value = it == a.values.end() ? s.fallback : it->second;
        if (const std::string problem = setting_problem(s, value); !problem.empty()) return std::format("{} {}.", s.label, problem);
        values.emplace(s.key, std::move(value));
    }
    a.values = std::move(values);
    a.checked = std::move(checked);
    return {};
}

} // namespace mpvx::plugin
