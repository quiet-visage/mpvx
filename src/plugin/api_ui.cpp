// What a plugin shows in mpvx (docs/plugin-system-spec.md §10.4, §10.5).
#include "plugin/api.hpp"
#include "plugin/dialogs.hpp"
#include "plugin/jobs.hpp"
#include "plugin/manifest.hpp"
#include "plugin/media_access.hpp"
#include "sdk/wire/codec.hpp"
#include "sdk/wire/ui.hpp"
#include "sdk/channel.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <string>
#include <utility>
#include <variant>

namespace mpvx::plugin {

namespace {

constexpr std::size_t kMaxSections = 32;
constexpr std::size_t kMaxRows = 500;  // of a page
constexpr std::size_t kMaxActions = 8;
constexpr std::size_t kMaxArgs = 4096;  // bytes
constexpr std::size_t kMaxPhases = 8;
constexpr std::size_t kMaxExtensions = 16;

[[nodiscard]] std::unexpected<Error> invalid(std::string text) { return fail(ErrorCode::InvalidParams, std::move(text)); }

// For one line of the window: too long text is cut, and line breaks are spaces.
[[nodiscard]] std::string line(std::string_view s, std::size_t max = 200) {
    std::string out = truncate_chars(s, max);
    std::ranges::replace_if(out, [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7f; }, ' ');
    return out;
}
[[nodiscard]] std::string maybe(const std::optional<std::string>& s, std::size_t max = 200) { return s ? line(*s, max) : std::string(); }
[[nodiscard]] std::string paragraph(std::string_view s) {
    std::string out = truncate_chars(s, 2000);
    std::ranges::replace_if(out, [](char c) { return (static_cast<unsigned char>(c) < 0x20 && c != '\n') || c == 0x7f; }, ' ');
    return out;
}

[[nodiscard]] Result<std::vector<ErrorAction>> actions_of(const std::optional<std::vector<wire::PageAction>>& list) {
    Result<std::vector<ErrorAction>> out;
    if (!list) return out;
    if (list->size() > kMaxActions) {
        out = invalid(std::format("Only {} actions for each row.", kMaxActions));
        return out;
    }
    for (const wire::PageAction& a : *list) {
        const std::string args = a.args ? a.args->str : std::string();
        if (a.label.empty() || !is_command_id(a.command) || args.size() > kMaxArgs || (!args.empty() && !args.starts_with('{'))) {
            out = invalid("An action has a \"label\", a \"command\" ([a-z][a-z0-9-]*) and \"args\", an object of at most 4096 bytes.");
            return out;
        }
        out->push_back({line(a.label, 40), a.command, args, a.danger.value_or(false)});
    }
    return out;
}

void toast(ApiContext& c, Call call) {
    const auto p = wire::decode<wire::ToastParams>(call.params);
    if (!p) return call.reply(std::unexpected(p.error()));
    // Characters, not bytes: those that continue one don't count.
    const auto length = std::ranges::count_if(p->text, [](char ch) { return (static_cast<unsigned char>(ch) & 0xC0) != 0x80; });
    if (length < 1 || static_cast<std::size_t>(length) > kMaxToastLength) return call.reply(invalid(std::format("\"text\" has 1 to {} characters.", kMaxToastLength)));
    const auto now = std::chrono::steady_clock::now();
    if (call.usage->toast && now < *call.usage->toast + kToastInterval) return call.reply(fail(ErrorCode::NotNow, "The last message was only just shown."));
    call.usage->toast = now;
    c.app.notice({call.id, std::format("{}: {}", call.name, line(p->text, kMaxToastLength)), false});
    call.reply(Json("null"));
}

void notify(ApiContext& c, Call call) {
    const auto p = wire::decode<wire::NotifyParams>(call.params);
    if (!p) return call.reply(std::unexpected(p.error()));
    if (p->title.empty()) return call.reply(invalid("\"title\" is empty."));
    const auto now = std::chrono::steady_clock::now();
    if (call.usage->notified && now < *call.usage->notified + kNotifyInterval) return call.reply(fail(ErrorCode::NotNow, "The last notification was only just shown."));
    call.usage->notified = now;
    c.app.notify(std::format("{}: {}", call.name, line(p->title, 100)), line(p->body, 300));
    call.reply(Json("null"));
}

void page(ApiContext& c, Call call) {
    const auto p = wire::decode<wire::PageUiParams>(call.params);
    if (!p) return call.reply(std::unexpected(p.error()));
    std::size_t rows = 0;
    std::vector<PageSection> sections;
    for (const wire::PageSection& s : p->sections) {
        rows += s.rows.size();
        PageSection section{line(s.title), s.kind == "steps", {}};
        for (const wire::PageRow& r : s.rows) {
            auto actions = actions_of(r.actions);
            if (!actions) return call.reply(std::unexpected(actions.error()));
            PageRow row{maybe(r.icon, 32), line(r.title), maybe(r.detail, 300), maybe(r.state, 60), std::nullopt, std::move(*actions)};
            if (r.progress) row.progress = std::clamp(*r.progress, 0.0, 1.0);
            section.rows.push_back(std::move(row));
        }
        sections.push_back(std::move(section));
    }
    if (sections.size() > kMaxSections || rows > kMaxRows) return call.reply(invalid(std::format("A page has at most {} sections and {} rows.", kMaxSections, kMaxRows)));
    c.set_page(call.id, std::move(sections));
    call.reply(Json("null"));
}

// --- Dialogs --------------------------------------------------------------------------------------

[[nodiscard]] Prompt prompt_for(const Call& call, Prompt::Kind kind, std::string_view title, std::string_view text, std::string_view submit) {
    Prompt d;
    d.kind = kind;
    d.plugin = call.id;
    d.plugin_name = call.name;
    d.title = line(title);
    d.text = paragraph(text);
    d.submit = line(submit, 40);
    return d;
}

// `make` gives the result for what the user has answered.
template <class F>
void show(ApiContext& c, Call& call, Prompt d, F make) {
    if (d.title.empty()) return call.reply(invalid("\"title\" is empty."));
    if (const auto may = may_ask(c, call); !may) return call.reply(std::unexpected(may.error()));
    (void)c.dialogs.show(std::move(d), std::move(call.request), [reply = std::move(call.reply), make = std::move(make)](Result<PromptAnswer> a) {
        if (!a) return reply(std::unexpected(a.error()));
        reply(make(*a));
    });
}
[[nodiscard]] Result<Json> closed() { return fail(ErrorCode::Cancelled, "the user closed the dialog"); }

void confirm(ApiContext& c, Call call) {
    const auto p = wire::decode<wire::ConfirmParams>(call.params);
    if (!p) return call.reply(std::unexpected(p.error()));
    Prompt d = prompt_for(call, Prompt::Kind::Confirm, p->title, p->text, p->confirm);
    if (d.submit.empty()) return call.reply(invalid("\"confirm\", the label of the button, is empty."));
    d.danger = p->danger.value_or(false);
    show(c, call, std::move(d), [](const PromptAnswer& a) -> Result<Json> { return wire::encode(wire::ConfirmResult{a.accepted}); });
}

void form(ApiContext& c, Call call) {
    const auto p = wire::decode<wire::FormParams>(call.params);
    if (!p) return call.reply(std::unexpected(p.error()));
    auto fields = parse_form(p->fields.str);
    if (!fields) return call.reply(invalid(std::format("\"{}\" {}", fields.error().field, fields.error().message)));
    Prompt d = prompt_for(call, Prompt::Kind::Form, p->title, p->text.value_or(""), p->submit);
    if (d.submit.empty()) return call.reply(invalid("\"submit\", the label of the button, is empty."));
    d.fields = std::move(*fields);
    show(c, call, std::move(d), [](const PromptAnswer& a) -> Result<Json> {
        if (!a.accepted) return closed();
        using Value = std::variant<bool, double, std::string, std::vector<std::string>>;
        std::map<std::string, Value> values;
        for (const auto& [key, value] : a.values) std::visit([&](const auto& v) { values.emplace(key, v); }, value);
        for (const auto& [key, chosen] : a.checked) values.emplace(key, chosen);
        return wire::encode(wire::FormResult{glz::raw_json(sdk::json::write(values))});
    });
}

void pick_file(ApiContext& c, Call call) {
    const auto p = wire::decode<wire::PickFileParams>(call.params);
    if (!p) return call.reply(std::unexpected(p.error()));
    Prompt d = prompt_for(call, Prompt::Kind::PickFile, p->title, "", "");
    d.extensions = p->extensions.value_or(std::vector<std::string>());
    const auto odd = [](const std::string& e) {
        return e.empty() || e.size() > 16 || !std::ranges::all_of(e, [](char ch) { return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '.'; });
    };
    if (d.extensions.size() > kMaxExtensions || std::ranges::any_of(d.extensions, odd)) return call.reply(invalid("\"extensions\" are lowercase, such as \"json\"."));
    show(c, call, std::move(d), [](const PromptAnswer& a) -> Result<Json> {
        if (!a.accepted) return closed();
        return wire::encode(wire::PickFileResult{to_valid_utf8(a.file.filename().string()), base64(a.contents)});
    });
}

void pick_folder(ApiContext& c, Call call) {
    const auto p = wire::decode<wire::PickFolderParams>(call.params);
    if (!p) return call.reply(std::unexpected(p.error()));
    if (p->purpose != "library" && p->purpose != "save") return call.reply(invalid("\"purpose\" is library or save."));
    Prompt d = prompt_for(call, Prompt::Kind::PickFolder, p->title, "", "");
    d.purpose = p->purpose;
    d.space = p->space.value_or("");
    show(c, call, std::move(d), [](const PromptAnswer& a) -> Result<Json> {
        if (!a.accepted) return closed();
        return wire::encode(wire::PickFolderResult{a.space, a.folder, a.name});
    });
}

// --- Jobs -----------------------------------------------------------------------------------------

[[nodiscard]] std::optional<JobView::State> job_state(std::string_view s) noexcept {
    if (s == "queued") return JobView::State::Queued;
    if (s == "running") return JobView::State::Running;
    if (s == "paused") return JobView::State::Paused;
    if (s == "failed") return JobView::State::Failed;
    if (s == "done") return JobView::State::Done;
    return std::nullopt;
}

void update_job(ApiContext& c, Call call) {
    const auto p = wire::decode<wire::JobParams>(call.params);
    if (!p) return call.reply(std::unexpected(p.error()));
    const auto state = job_state(p->state);
    if (!state) return call.reply(invalid("\"state\" is queued, running, paused, failed or done."));
    if (p->id.empty() || p->id.size() > 64 || p->title.empty()) return call.reply(invalid("A job has a \"title\" and an \"id\" of at most 64 bytes."));
    if (p->phases && p->phases->size() > kMaxPhases) return call.reply(invalid(std::format("Only {} phases for each job.", kMaxPhases)));
    auto actions = actions_of(p->actions);
    if (!actions) return call.reply(std::unexpected(actions.error()));
    JobView job;
    job.state = *state;
    job.plugin = call.id;
    job.plugin_name = call.name;
    job.id = p->id;
    job.title = line(p->title);
    job.detail = maybe(p->detail);
    job.unit = maybe(p->unit, 16);
    job.message = maybe(p->message, 300);
    for (const wire::JobPhase& phase : p->phases.value_or(std::vector<wire::JobPhase>())) {
        const double total = std::max(phase.total, 0.0);
        const double done = std::max(phase.done, 0.0);
        job.phases.push_back({line(phase.label, 40), total > 0 ? std::min(done, total) : done, total});
    }
    if (p->eta_s && *p->eta_s >= 0) job.eta_s = p->eta_s;
    job.actions = std::move(*actions);
    if (!c.jobs.update(std::move(job))) return call.reply(fail(ErrorCode::NotNow, std::format("Only {} jobs at a time.", Jobs::kMaxJobs)));
    c.changed_soon();
    call.reply(Json("null"));
}

void remove_job(ApiContext& c, Call call) {
    const auto p = wire::decode<wire::JobRemoveParams>(call.params);
    if (!p) return call.reply(std::unexpected(p.error()));
    if (c.jobs.remove(call.id, p->id)) c.changed_soon();
    call.reply(Json("null"));
}

} // namespace

Result<void> may_ask(const ApiContext& c, const Call& call) {
    if (!call.commanding) return fail(ErrorCode::NotNow, "This works only while the user waits for a command.");
    if (c.dialogs.open(call.id)) return fail(ErrorCode::NotNow, "Another dialog is open.");
    return {};
}

std::span<const Method> ui_methods() {
    static const std::array methods{
        Method{"ui.toast", {}, toast},
        Method{"ui.notify", {Permission::Notifications}, notify},
        Method{"ui.page", {}, page},
        Method{"ui.confirm", {}, confirm},
        Method{"ui.form", {}, form},
        Method{"ui.pick_file", {}, pick_file},
        Method{"ui.pick_folder", {}, pick_folder},
        Method{"jobs.update", {}, update_job},
        Method{"jobs.remove", {}, remove_job},
    };
    return methods;
}

} // namespace mpvx::plugin
