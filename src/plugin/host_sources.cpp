// The part of Host for videos from plugins (docs/plugin-system-spec.md §8, §9).
#include "plugin/host.hpp"
#include "sdk/wire/codec.hpp"
#include "sdk/wire/source.hpp"

#include <algorithm>
#include <format>
#include <utility>

namespace mpvx::plugin {

using namespace std::chrono_literals;

namespace {

constexpr auto kSidecarsDeadline = 5s;
constexpr auto kLinkDeadline = 10s;
constexpr auto kNotice = 50ms;  // how late a waiting thread sees that it should give up
constexpr std::size_t kMaxSidecars = 50;
constexpr std::string_view kFrameSetting = "frame_thumbnails";

[[nodiscard]] bool takes_link(const Manifest& m, std::string_view url) {
    return std::ranges::any_of(m.links, [&](std::string_view link) { return link.ends_with('*') ? url.starts_with(link.substr(0, link.size() - 1)) : url == link; });
}

} // namespace

// --- Questions from other threads -----------------------------------------------------------------

void Host::Question::answer(RemoteProvider::Reply r) {
    {
        std::lock_guard lock(mutex);
        if (reply) return;
        reply = std::move(r);
    }
    cv.notify_all();
}

RemoteProvider::Reply Host::ask_and_wait(const std::string& id, std::string method, Json params, Ms deadline, const std::atomic<bool>* cancel) {
    const auto q = std::make_shared<Question>();
    q->method = std::move(method);
    q->params = std::move(params);
    q->until = Loop::Clock::now() + scaled(deadline);
    loop_.post([this, id, q] { begin_question(id, q); });

    std::unique_lock lock(q->mutex);
    while (!q->reply) {
        const bool quitting = quitting_;
        if (quitting || (cancel && *cancel)) {
            lock.unlock();
            q->dropped = true;
            if (!quitting) {
                loop_.post([this, q] {
                    if (const auto run = q->run.lock(); run && !run->over) run->channel->cancel(q->request);
                });
            }
            return {quitting ? std::unexpected(closing()) : fail(ErrorCode::Cancelled, "cancelled"), true};
        }
        q->cv.wait_for(lock, kNotice);
    }
    return std::move(*q->reply);
}

void Host::begin_question(const std::string& id, const std::shared_ptr<Question>& q) {
    const auto it = sessions_.find(id);
    if (it == sessions_.end()) return q->answer({fail(ErrorCode::Unavailable, "not installed", "The plugin for this address isn't installed."), true});
    Session& s = *it->second;
    const std::string name = s.manifest ? s.manifest->name : s.id;
    send_or_wait(s,
                 {.send = [this, q, name](Run& run) {
                      if (q->dropped) return;
                      q->run = run.session->run;
                      q->request = run.channel->request(q->method, q->params, [q, name](Result<Json> r) {
                          const auto asked = q->run.lock();
                          const bool ended = !r && (!asked || asked->over);
                          if (!r && r.error().user_message.empty()) {
                              r.error().user_message = r.error().code != ErrorCode::Unavailable ? std::format("{} can't do this.", name)
                                                       : ended                                  ? std::format("{} has stopped.", name)
                                                                                                : std::format("{} didn't answer.", name);
                          }
                          q->answer({std::move(r), !ended});
                      }, q->until);
                      arm_tick(run);
                  },
                  .drop = [q, name](const std::string& why) { q->answer({fail(ErrorCode::Unavailable, why, std::format("{}: {}", name, why)), true}); },
                  .late = [q, name] { q->answer({fail(ErrorCode::Unavailable, "not running", std::format("{} isn't running.", name)), false}); }},
                 q->until);
}

void Host::ask_provider(const std::string& id, std::string method, Json params, Ms deadline, OnReply reply) {
    const auto it = sessions_.find(id);
    const auto gone = [reply](const std::string& why) { reply(fail(ErrorCode::Unavailable, why)); };
    if (quitting_ || it == sessions_.end()) return gone("not installed");
    const auto until = Loop::Clock::now() + scaled(deadline);
    send_or_wait(*it->second,
                 {.send = [this, method = std::move(method), params = std::move(params), reply, until](Run& run) {
                      (void)run.channel->request(method, params, reply, until);
                      arm_tick(run);
                  },
                  .drop = gone,
                  .late = [gone] { gone("not running"); }},
                 until);
}

// --- Library folders ------------------------------------------------------------------------------

Result<void> Host::register_schemes(mpv_handle* handle, bool is_player) { return hub_->register_schemes(handle, is_player); }
std::shared_ptr<LibrarySource> Host::make_source(std::string_view root_uri) { return hub_->make_source(root_uri); }
std::optional<Error> Host::last_stream_error(std::string_view uri) const { return hub_->last_stream_error(uri); }

// The user has a library folder of this plugin.
void Host::needed(const std::string& id) {
    if (quitting_) return;
    needed_.insert(id);
    with_app([&] {
        sync_->load(id);
        sync_->sync_new(id);
    });
    if (const auto it = sessions_.find(id); it != sessions_.end() && !it->second->run && wanted(*it->second)) check(*it->second, Event::Activate);
}

std::vector<std::string> Host::folders_of(const Session& s) {
    std::vector<std::string> out;
    with_app([&] { out = app_.library_roots(); });
    std::erase_if(out, [&](const std::string& uri) { return scheme_table().owner(uri) != s.id; });
    return out;
}

void Host::tell_folders(Run& run) {
    if (run.over || !run.ready || run.session->manifest->schemes.empty()) return;
    std::vector<std::string> now = folders_of(*run.session);
    if (now == run.folders) return;
    run.folders = std::move(now);
    std::string line = encode(Notification{"library.folders", wire::encode(wire::FoldersParams{run.folders})});
    trace(run, "→", line);
    run.process->send_state("library.folders", std::move(line));
}

void Host::set_presence(const Session& s) {
    const bool provides = std::ranges::contains(scheme_table().rules(), s.id, &SchemeRule::owner);
    if (!provides) return;
    const PluginState state = s.supervisor.state();
    const bool usable = s.manifest && s.supervisor.enabled() && state != PluginState::Blocked && state != PluginState::Failed;
    const auto provider = hub_->provider(s.id);
    const auto frames = std::ranges::find_if(s.settings.settings, [](const SettingView& v) { return v.setting.key == kFrameSetting; });
    const bool* const wants_frames = frames == s.settings.settings.end() ? nullptr : std::get_if<bool>(&frames->value);
    provider->set_frame_grabs(!wants_frames || *wants_frames);
    if (provider->set_presence(usable ? RemotePresence::Usable : RemotePresence::Off)) {
        loop_.post([this] { with_app([this] { app_.sources_changed(); }); });  // not from here, see retire()
    }
}

LibraryFolderView Host::library_folder(std::string_view root_uri) const {
    using enum LibraryFolderView::State;
    LibraryFolderView v;
    const auto provider = hub_->provider_of(root_uri);
    if (!provider) {
        v.message = "The plugin for this folder isn't installed.";
        return v;
    }
    const RemoteRoot r = provider->root(root_uri);
    v.plugin = provider->id();
    v.plugin_name = provider->name();
    v.name = r.name;
    v.detail = r.detail;
    v.message = r.message;
    v.action = r.action;
    v.state = static_cast<LibraryFolderView::State>(r.state);
    if (provider->presence() == RemotePresence::Usable) return v;

    v.action.reset();
    if (provider->presence() == RemotePresence::NotInstalled) {
        v.message = std::format("The plugin \"{}\" isn't installed.", v.plugin_name);
        v.fix = LibraryFolderView::Fix::Install;
        return v;
    }
    std::lock_guard lock(views_mutex_);
    const auto it = published_.find(v.plugin);
    const bool on = it != published_.end() && it->second.view.enabled;
    v.fix = on ? LibraryFolderView::Fix::ShowPlugin : LibraryFolderView::Fix::TurnOn;
    if (!on) {
        v.message = std::format("{} is turned off.", v.plugin_name);
    } else {
        v.message = it->second.view.message.empty() ? std::format("{} stopped after repeated errors.", v.plugin_name) : it->second.view.message;
    }
    return v;
}

void Host::sync_library(bool asked) {
    loop_.post([this, asked] {
        for (const auto& [id, s] : sessions_) {
            if (s->run) tell_folders(*s->run);
        }
        for (const std::string& id : needed_) with_app([&] { sync_->sync_all(id, asked); });
    });
}

// --- Opened files and links -------------------------------------------------------------------------

void Host::find_subtitles(std::string_view uri, SubtitlesAnswer answer) {
    loop_.post([this, uri = std::string(uri), answer = std::move(answer)] {
        const auto file = scheme_table().parse(uri);
        const auto provider = hub_->provider_of(uri);
        if (!file || file->kind != RemoteUriKind::File || !provider) return answer({});
        if (provider->index().node(file->space, file->id)) return answer(sidecar_subtitles(provider->index(), *file));
        // An opened link: only the plugin knows what is next to it.
        ask_provider(provider->id(), "source.sidecars", wire::encode(wire::SidecarsParams{uri}), kSidecarsDeadline, [answer, id = provider->id()](const Result<Json>& r) {
            std::vector<std::string> uris;
            const auto found = r ? wire::decode<wire::SidecarsResult>(*r) : std::unexpected(r.error());
            for (const wire::Sidecar& s : found ? found->files : std::vector<wire::Sidecar>{}) {
                const auto u = scheme_table().parse(s.uri);
                if (s.kind == "subtitle" && u && u->kind == RemoteUriKind::File && scheme_table().owner(s.uri) == id && uris.size() < kMaxSidecars) uris.push_back(s.uri);
            }
            answer(std::move(uris));
        });
    });
}

void Host::open_link(std::string_view url, LinkAnswer answer) {
    loop_.post([this, url = std::string(url), answer = std::move(answer)] {
        const auto it = std::ranges::find_if(sessions_, [&](const auto& s) {
            const auto& m = s.second->manifest;
            return m && m->has(Permission::LibraryProvide) && s.second->supervisor.enabled() && takes_link(*m, url);
        });
        if (it == sessions_.end()) return answer(fail(ErrorCode::NotFound, "no plugin plays such links"));
        const std::string id = it->first;
        const std::string name = it->second->manifest->name;
        ask_provider(id, "source.resolve_link", wire::encode(wire::ResolveLinkParams{url}), kLinkDeadline, [answer, id, name](const Result<Json>& r) {
            const auto found = r ? wire::decode<wire::ResolveLinkResult>(*r) : std::unexpected(r.error());
            const auto u = found ? scheme_table().parse(found->uri) : std::nullopt;
            if (!u || scheme_table().owner(found->uri) != id || (u->kind == RemoteUriKind::File) != (found->kind == "file")) {
                Error e = found ? fail(ErrorCode::Internal, "the answer isn't an address of this plugin").error() : found.error();
                if (e.user_message.empty()) e.user_message = std::format("{} can't open this link.", name);
                return answer(std::unexpected(std::move(e)));
            }
            answer(OpenedLink{found->uri, found->name.value_or(""), u->kind != RemoteUriKind::File});
        });
    });
}

} // namespace mpvx::plugin
