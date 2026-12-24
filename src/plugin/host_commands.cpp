// The part of Host for settings and commands (docs/plugin-system-spec.md §7.3, §10.3, §10.4).
#include "plugin/host.hpp"
#include "sdk/wire/codec.hpp"
#include "sdk/wire/lifecycle.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <format>
#include <utility>

namespace mpvx::plugin {

namespace {

constexpr std::chrono::minutes kUserWaits{10};  // for a plugin, after a command or an answer to it
constexpr int kMaxClosed = 2;                   // dialogs of one command, one after the other. Drive also goes on after one.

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
    loop_.post([this, id = std::string(id), values] { values_[id] = values; });
    post_to(id, [this, values = std::move(values)](Session& s) {
        if (values == s.values) return;
        s.values = values;
        const PluginSettingsState old = s.settings;
        evaluate(s);
        publish(s);
        if (!s.manifest) return;
        const bool grants = old.read_write != s.settings.read_write || old.read_only != s.settings.read_only;
        const PluginState state = s.supervisor.state();
        // A folder that was missing can be why it didn't start.
        if (grants && (state == PluginState::Backoff || state == PluginState::Failed)) return check(s, Event::NewVersion);
        if (!s.run) return;
        if (s.isolated && grants) return apply(s, Event::NewVersion);  // what a sandbox shows is set when it starts
        tell_settings(*s.run);
    });
}

// A plugin that hasn't answered `initialize` yet gets them right after that.
void Host::tell_settings(Run& run) {
    if (run.over || !run.ready) return;
    Json now = settings_json(run.session->settings.settings);
    if (now == run.settings) return;
    run.settings = now;
    run.channel->notify("settings.changed", wire::encode(wire::SettingsChangedParams{glz::raw_json(std::move(now))}));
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

void Host::set_browser(BrowserSignIn browser) {
    loop_.post([this, browser = std::move(browser)] { browser_ = browser; });
}

// Drive has a setting of its own for the program that reads the cookies (§10.9). It isn't one that a sandboxed plugin
// could have written: evaluate_settings() refuses that.
BrowserSignIn Host::browser_for(const std::string& id) const {
    BrowserSignIn out = browser_;
    const auto it = sessions_.find(id);
    if (it == sessions_.end()) return out;
    for (const SettingView& v : it->second->settings.settings) {
        const auto* const path = std::get_if<std::string>(&v.value);
        if (v.setting.key == "ytdlp_path" && v.setting.kind == PluginSettingKind::Executable && path && !path->empty()) out.ytdlp = *path;
    }
    return out;
}

// With every browser: the page doesn't tell them apart.
void Host::forget_site(std::string_view id, std::string_view site) {
    post_to(id, [this, start = std::string(site) + ' '](Session& s) {
        save([id = s.id, start](PluginsFile& f) {
            std::erase_if(f.plugins[id].cookies, [&](const std::string& grant) { return grant.starts_with(start); });
        });
        publish(s);
    });
}

void Host::page_opened(std::string_view id) {
    post_to(id, [this](Session& s) {
        const bool stopping = s.supervisor.state() == PluginState::Stopping;
        if (s.manifest && s.manifest->activates_on("settings") && (!s.run || stopping)) check(s, Event::Activate);
    });
}

void Host::run_command(std::string_view id, std::string command, CommandContext context, Answer answer) {
    loop_.post([this, id = std::string(id), c = Command{std::move(command), std::move(context), std::move(answer), {}}] {
        if (c.context.path.empty() || c.context.folder || c.context.source == "link") return begin_command(id, c);
        worker_.post([this, id, c]() mutable {
            c.item = items_->id_for({c.context.path, {}});
            loop_.post([this, id, c] { begin_command(id, c); });
        });
    });
}

void Host::begin_command(const std::string& id, const Command& c) {
    const auto it = sessions_.find(id);
    if (quitting_) return c.answer(std::unexpected(closing()));
    if (it == sessions_.end() || !it->second->manifest) return c.answer(fail(ErrorCode::NotFound, "no such plugin", "This plugin isn't installed."));
    Session& s = *it->second;
    send_or_wait(s, {.send = [this, c](Run& run) { send_command(run, c); },
                     .drop = [&s, answer = c.answer](const std::string& why) {
                         answer(fail(ErrorCode::Unavailable, why, std::format("{}: {}", s.manifest ? s.manifest->name : s.id, why)));
                     }});
}

void Host::send_or_wait(Session& s, Waiting w, std::optional<Loop::Time> until) {
    const PluginState state = s.supervisor.state();
    if (s.run && s.run->ready && state == PluginState::Ready) return w.send(*s.run);
    if (until) {
        w.timer = loop_.at(*until, [this, id = s.id, number = loop_.next_timer()] {
            const auto it = sessions_.find(id);
            if (it == sessions_.end()) return;
            const auto late = std::ranges::find(it->second->waiting, number, &Waiting::timer);
            if (late == it->second->waiting.end()) return;
            const auto fn = std::move(late->late);
            it->second->waiting.erase(late);
            fn();
        });
    }
    s.waiting.push_back(std::move(w));
    if (!s.supervisor.enabled()) return drop_waiting(s, "It is turned off.");
    if (state == PluginState::Failed) return drop_waiting(s, "It stopped after repeated errors.");
    if (state == PluginState::Stopped || state == PluginState::Blocked || state == PluginState::Stopping) check(s, Event::Activate);
}

void Host::drop_waiting(Session& s, const std::string& why) {
    for (const Waiting& w : std::exchange(s.waiting, {})) {
        loop_.cancel(w.timer);
        w.drop(why);
    }
}

void Host::send_command(Run& run, const Command& c) {
    const Manifest& m = *run.manifest;
    wire::CommandRunParams p;
    p.command = c.command;
    p.context.source = c.context.source;
    if (!c.context.args.empty()) p.args = glz::raw_json(c.context.args);
    if (!c.context.job.empty()) p.context.job = c.context.job;
    if (const std::string& path = c.context.path; !path.empty()) {
        const bool own = std::ranges::any_of(m.schemes, [&](const SchemeRule& r) { return path.starts_with(r.scheme + "://"); });
        const bool visible = own || c.context.source == "link" || m.has(Permission::PlayerPaths);
        if (c.context.folder) {
            if (visible) p.context.folder = path;
        } else {
            if (!c.item.empty()) p.context.item = c.item;
            if (visible) p.context.uri = path;
        }
    }
    const int number = ++run.last_command;
    run.commands[number] = 0;
    run.user_waits_until = Loop::Clock::now() + kUserWaits;
    run.closed_dialogs = 0;
    const std::int64_t id = ask(run, "command.run", wire::encode(p),
        [this, &run, number, answer = c.answer](const Result<Json>& r) {
            const bool waited = user_waits(run);
            run.commands.erase(number);
            const Manifest& manifest = *run.manifest;
            if (!r) {
                Error e = r.error();
                if (e.user_message.empty() && e.code != ErrorCode::Cancelled) e.user_message = std::format("{} couldn't do this.", manifest.name);
                return answer(std::unexpected(std::move(e)));
            }
            const auto result = wire::decode<wire::CommandRunResult>(*r == "null" ? "{}" : *r);
            if (result && result->open_url && waited) {  // not hours later
                if (may_open(manifest, *result->open_url)) {
                    with_app([&] { app_.open_url(*result->open_url); });
                } else {
                    problem(*run.session, "asked to open an address that isn't on a server in its \"links\" or \"auth_hosts\"");
                }
            }
            answer({});
        },
        std::nullopt);
    if (const auto it = run.commands.find(number); it != run.commands.end()) it->second = id;
}

bool Host::user_waits(const Run& run) const { return !run.commands.empty() && run.user_waits_until && Loop::Clock::now() < *run.user_waits_until; }

// A dialog covers the whole window, so a plugin that opens one after the other would keep the user from everything,
// also from turning it off.
void Host::user_answered(const std::string& plugin, bool accepted) {
    const auto it = sessions_.find(plugin);
    if (it == sessions_.end() || !it->second->run) return;
    Run& run = *it->second->run;
    run.closed_dialogs = accepted ? 0 : run.closed_dialogs + 1;
    if (accepted && run.user_waits_until) run.user_waits_until = Loop::Clock::now() + kUserWaits;
    if (run.closed_dialogs < kMaxClosed) return;
    run.user_waits_until.reset();
    for (const auto& [number, id] : run.commands) run.channel->cancel(id);
}

} // namespace mpvx::plugin
