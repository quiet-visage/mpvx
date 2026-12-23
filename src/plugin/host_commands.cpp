// The part of Host for settings and commands (docs/plugin-system-spec.md §7.3, §10.3, §10.4).
#include "plugin/host.hpp"
#include "plugin/wire/codec.hpp"
#include "plugin/wire/lifecycle.hpp"

#include <algorithm>
#include <cstdlib>
#include <format>
#include <utility>

namespace mpvx::plugin {

namespace {

// "https://a.com/x" → "a.com"; "" if it isn't such an address, or names a user or a port.
[[nodiscard]] std::string_view https_host(std::string_view url) {
    constexpr std::string_view scheme = "https://";
    if (!url.starts_with(scheme)) return {};
    url.remove_prefix(scheme.size());
    const std::string_view host = url.substr(0, url.find_first_of("/?#"));
    return host.contains('@') || host.contains(':') || host.contains('\\') ? std::string_view() : host;
}

[[nodiscard]] bool may_open(const Manifest& m, std::string_view url) {
    const std::string_view host = https_host(url);
    if (host.empty() || url.size() > 4096 || std::ranges::any_of(url, [](char c) { return static_cast<unsigned char>(c) <= ' ' || c == '\x7f'; })) return false;
    return host_matches(host, m.auth_hosts) || std::ranges::any_of(m.links, [&](const std::string& link) { return https_host(link) == host; });
}

} // namespace

void Host::evaluate(Session& s) {
    if (!s.manifest) return;
    const char* const home = std::getenv("HOME");
    s.settings = evaluate_settings(*s.manifest, s.values, home ? home : "/",
                                   {options_.config_dir, options_.state_dir, options_.cache_dir, options_.data_dir, options_.runtime_dir});
}

void Host::set_settings(std::string_view id, PluginSettings values) {
    post_to(id, [this, values = std::move(values)](Session& s) {
        if (values == s.values) return;
        s.values = values;
        const PluginSettingsState old = s.settings;
        evaluate(s);
        publish(s);
        if (!s.manifest || !s.run) return;
        if (s.isolated && (old.read_write != s.settings.read_write || old.read_only != s.settings.read_only)) {
            return apply(s, Event::NewVersion);  // what a sandbox shows is set when it starts
        }
        Json json = settings_json(s.settings.settings);
        if (!s.run->ready || json == settings_json(old.settings)) return;
        s.run->channel->notify("settings.changed", wire::encode(wire::SettingsChangedParams{glz::raw_json(std::move(json))}));
    });
}

void Host::allow_without_isolation(std::string_view id, bool allow) {
    post_to(id, [this, allow](Session& s) {
        if (s.origin == PluginOrigin::Development || s.allowed_without == allow) return;
        s.allowed_without = allow;
        save([id = s.id, allow](PluginsFile& f) { f.plugins[id].no_isolation = allow; });
        publish(s);
        // Where isolation works, this changes how it runs. `checked()` decides that, before each start.
        if (s.run) return change(s, {.folder = s.folder, .origin = s.origin, .start = true});
        check(s, Event::Activate);
    });
}

void Host::page_opened(std::string_view id) {
    post_to(id, [this](Session& s) {
        if (s.manifest && s.manifest->activates_on("settings") && !s.run) check(s, Event::Activate);
    });
}

void Host::run_command(std::string_view id, std::string command, CommandContext context, Answer answer) {
    loop_.post([this, id = std::string(id), w = Waiting{std::move(command), std::move(context), std::move(answer), {}}] {
        if (w.context.path.empty() || w.context.folder || w.context.source == "link") return begin_command(id, w);
        worker_.post([this, id, w]() mutable {
            w.item = items_->id_for({w.context.path, {}});
            loop_.post([this, id, w] { begin_command(id, w); });
        });
    });
}

void Host::begin_command(const std::string& id, Waiting w) {
    const auto it = sessions_.find(id);
    if (quitting_) return w.answer(std::unexpected(closing()));
    if (it == sessions_.end() || !it->second->manifest) return w.answer(fail(ErrorCode::NotFound, "no such plugin", "This plugin isn't installed."));
    Session& s = *it->second;
    const PluginState state = s.supervisor.state();
    if (s.run && s.run->ready && state == PluginState::Ready) return send_command(*s.run, std::move(w));
    s.waiting.push_back(std::move(w));
    if (!s.supervisor.enabled()) return drop_waiting(s, "It is turned off.");
    if (state == PluginState::Failed) return drop_waiting(s, "It stopped after repeated errors.");
    if (state == PluginState::Stopped || state == PluginState::Blocked) check(s, Event::Activate);
}

void Host::drop_waiting(Session& s, const std::string& why) {
    const std::string name = s.manifest ? s.manifest->name : s.id;
    for (const Waiting& w : std::exchange(s.waiting, {})) w.answer(fail(ErrorCode::Unavailable, why, std::format("{}: {}", name, why)));
}

void Host::send_command(Run& run, Waiting w) {
    const Manifest& m = *run.session->manifest;
    wire::CommandRunParams p;
    p.command = w.command;
    p.context.source = w.context.source;
    if (const std::string& path = w.context.path; !path.empty()) {
        const bool own = std::ranges::any_of(m.schemes, [&](const SchemeRule& r) { return path.starts_with(r.scheme + "://"); });
        const bool visible = own || w.context.source == "link" || m.has(Permission::PlayerPaths);
        if (w.context.folder) {
            if (visible) p.context.folder = path;
        } else {
            if (!w.item.empty()) p.context.item = w.item;
            if (visible) p.context.uri = path;
        }
    }
    ask(run, "command.run", wire::encode(p),
        [this, &run, answer = std::move(w.answer)](const Result<Json>& r) {
            const Manifest& manifest = *run.session->manifest;
            if (!r) {
                Error e = r.error();
                if (e.user_message.empty()) e.user_message = std::format("{} couldn't do this.", manifest.name);
                return answer(std::unexpected(std::move(e)));
            }
            const auto result = wire::decode<wire::CommandRunResult>(*r == "null" ? "{}" : *r);
            if (result && result->open_url) {
                if (may_open(manifest, *result->open_url)) {
                    with_app([&] { app_.open_url(*result->open_url); });
                } else {
                    problem(*run.session, "asked to open an address that isn't on a server in its \"links\" or \"auth_hosts\"");
                }
            }
            answer({});
        },
        std::nullopt);
}

} // namespace mpvx::plugin
