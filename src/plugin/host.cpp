#include "plugin/host.hpp"

#include "plugin/consent.hpp"
#include "plugin/trace.hpp"
#include "sdk/wire/codec.hpp"
#include "sdk/wire/lifecycle.hpp"
#include "sdk/process.hpp"

#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <format>
#include <future>
#include <print>
#include <system_error>
#include <utility>

namespace mpvx::plugin {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

// §5.5, §6
constexpr auto kInitializeDeadline = 5s;
constexpr auto kPingDeadline = 10s;
constexpr auto kPingAfter = 30s;
constexpr auto kShutdownDeadline = 2s;
constexpr auto kExitDeadline = 1s;
constexpr auto kIsolationDeadline = 5s;
constexpr auto kLibraryInterval = 2s;      // between two library.changed
constexpr int kMaxMissedDeadlines = 3;

constexpr std::size_t kMaxLogLine = 2000;  // characters

// An app that has no player, or not everything yet.
[[nodiscard]] AppBridge complete(AppBridge app) {
    const auto fill = [](auto& fn, auto fallback) {
        if (!fn) fn = std::move(fallback);
    };
    fill(app.media, [] { return MediaState{}; });
    fill(app.set_paused, [](bool) {});
    fill(app.stop, [] {});
    fill(app.step, [](int, AppBridge::Answer answer) { answer(fail(ErrorCode::NotNow, "There is no queue.")); });
    fill(app.seek, [](double, bool) {});
    fill(app.set_volume, [](double) {});
    fill(app.set_muted, [](bool) {});
    fill(app.set_speed, [](double) {});
    fill(app.loop, [] { return LoopMode::Off; });
    fill(app.set_loop, [](LoopMode) {});
    fill(app.set_fullscreen, [](bool, AppBridge::Answer answer) { answer(fail(ErrorCode::NotNow, "There is no window.")); });
    fill(app.set_track, [](std::string_view, std::optional<int>) {});
    fill(app.open, [](std::string, std::string) {});
    fill(app.ytdl, [] { return YtdlData{}; });
    fill(app.queue, [](std::function<void(QueueView)> answer) { answer({}); });
    fill(app.queue_add, [](std::string, std::string, bool, AppBridge::Answer answer) { answer(fail(ErrorCode::NotNow, "There is no queue.")); });
    fill(app.queue_remove, [](std::size_t, std::string, AppBridge::Answer answer) { answer(fail(ErrorCode::NotNow, "There is no queue.")); });
    fill(app.queue_clear, [](AppBridge::Answer answer) { answer(fail(ErrorCode::NotNow, "There is no queue.")); });
    fill(app.queue_play, [](std::optional<std::size_t>, std::string, AppBridge::Answer answer) { answer(fail(ErrorCode::NotNow, "Nothing is open.")); });
    fill(app.playlists, [] { return std::vector<PlaylistInfo>{}; });
    fill(app.play_playlist, [](PlaylistInfo, std::vector<QueueEntry>, std::size_t, AppBridge::Answer answer) { answer(fail(ErrorCode::NotNow, "There is no queue.")); });
    fill(app.playlist_create, [](const std::string&) -> Result<std::string> { return fail(ErrorCode::NotNow, "There are no playlists."); });
    fill(app.playlist_add, [](const std::string&, const std::vector<QueueEntry>&) -> Result<std::size_t> { return fail(ErrorCode::NotNow, "There are no playlists."); });
    fill(app.playlist_remove, [](const PlaylistPlace&) -> Result<void> { return fail(ErrorCode::NotNow, "There are no playlists."); });
    fill(app.playlist_move, [](const PlaylistPlace&, std::size_t) -> Result<void> { return fail(ErrorCode::NotNow, "There are no playlists."); });
    fill(app.playlist_rename, [](const std::string&, const std::string&) -> Result<void> { return fail(ErrorCode::NotNow, "There are no playlists."); });
    fill(app.playlist_delete, [](const std::string&, const std::string&) -> Result<void> { return fail(ErrorCode::NotNow, "There are no playlists."); });
    fill(app.playlist_restore, [](const std::string&) -> Result<void> { return fail(ErrorCode::NotNow, "There are no playlists."); });
    fill(app.watch_info, [](const std::string&) { return WatchInfo{}; });
    fill(app.mark_watched, [](const std::string&, bool) {});
    fill(app.library, [](const LibraryQuery&) { return LibraryPage{}; });
    fill(app.open_media, [](const std::string&) -> Result<std::shared_ptr<RangeReader>> { return fail(ErrorCode::Unavailable, "The video can't be read."); });
    fill(app.add_subtitles, [](NewSubtitles) {});
    fill(app.library_roots, [] { return std::vector<std::string>{}; });
    fill(app.change_library_roots, [](std::vector<std::string>, std::vector<std::string>) {});
    fill(app.sources_changed, [] {});
    fill(app.metered, [] { return false; });
    fill(app.open_url, [](std::string) {});
    fill(app.notice, [](PluginNotice) {});
    fill(app.notify, [](std::string, std::string) {});
    return app;
}

// "3.9" before "3.10". Missing parts are 0.
[[nodiscard]] bool older_than(std::string_view version, std::string_view needed) {
    while (!needed.empty()) {
        const auto part = [](std::string_view& s) {
            int n = 0;
            for (; !s.empty() && s.front() >= '0' && s.front() <= '9'; s.remove_prefix(1)) n = std::min(n * 10 + (s.front() - '0'), 100'000);
            s.remove_prefix(s.starts_with('.') ? 1 : s.size());
            return n;
        };
        const int have = part(version);
        const int want = part(needed);
        if (have != want) return have < want;
    }
    return false;
}

[[nodiscard]] std::string exit_text(int code, int signal) {
    if (signal != 0) return std::format("was ended by signal {} ({})", signal, ::strsignal(signal));
    switch (code) {
        case 126: return "exited with code 126: the sandbox couldn't be set up";
        case 127: return "exited with code 127: its program couldn't be run";
        default: return std::format("exited with code {}", code);
    }
}

// `ask`, at most once a minute: the answer comes from another program, and is needed for every picture.
[[nodiscard]] std::function<bool()> once_a_minute(std::function<bool()> ask) {
    struct Answer {
        std::mutex mutex;
        std::optional<Loop::Time> at;
        bool value{false};
    };
    return [ask = std::move(ask), last = std::make_shared<Answer>()] {
        std::lock_guard lock(last->mutex);
        const auto now = Loop::Clock::now();
        if (!last->at || now - *last->at > 1min) {
            last->value = ask();
            last->at = now;
        }
        return last->value;
    };
}

[[nodiscard]] std::string blocked_text(const Manifest& m, const IsolationProblem& p) {
    return std::format("mpvx can't isolate plugins on this system, so {} wasn't started. {}", m.name, p.reason);
}

} // namespace

std::shared_ptr<PluginHost> PluginHost::create(HostOptions options, AppBridge app) {
    return std::make_shared<Host>(std::move(options), std::move(app));
}

void install_saved_schemes(const fs::path& state_dir) { install_scheme_table(saved_schemes(Registry(state_dir).load())); }

Host::Host(HostOptions options, AppBridge app)
    : options_(std::move(options))
    , registry_(options_.state_dir)
    , app_(complete(std::move(app)))
    , gate_(std::make_shared<Gate>())
    , store_(options_.data_dir / "plugins")
    , packages_(IndexClient(options_.fetch ? options_.fetch : https_fetch(&quitting_), options_.index_keys.empty() ? index_keys() : options_.index_keys,
                            options_.state_dir / "plugins-index.json"),
                store_, {options_.launcher, options_.bwrap}, &quitting_)
    , cookies_([this](std::function<void()> fn) { loop_.post(std::move(fn)); }, options_.time_scale) {
    gate_->host = this;
    hub_ = std::make_unique<RemoteHub>(
        RemoteHub::Options{options_.cache_dir / "plugins", options_.allow_loopback_http, options_.time_scale, once_a_minute(app_.metered)},
        [this](const std::string& id, std::string method, Json params, Ms deadline, const std::atomic<bool>* cancel) {
            return ask_and_wait(id, std::move(method), std::move(params), deadline, cancel);
        },
        [this](const std::string& id) { loop_.post([this, id] { needed(id); }); });
    loop_.post([this] { load(); });
}

Host::~Host() { Host::shutdown(); }

// --- Called by the app ------------------------------------------------------------------------

void Host::post_to(std::string_view id, std::function<void(Session&)> fn) {
    loop_.post([this, id = std::string(id), fn = std::move(fn)] {
        if (const auto it = sessions_.find(id); it != sessions_.end() && !quitting_) fn(*it->second);
    });
}

void Host::app_ready() {
    loop_.post([this] {
        app_ready_ = true;
        activate_wanted();
        check_index(false);
    });
}

void Host::media_changed() {
    if (quitting_ || media_dirty_.exchange(true)) return;
    loop_.post([this] {
        media_dirty_ = false;
        with_app([this] { refresh_player(); });
    });
}

void Host::library_changed() {
    if (quitting_ || library_dirty_.exchange(true)) return;
    loop_.post([this] {
        library_dirty_ = false;
        send_library_changed();
    });
}

std::expected<ProcessSpec, std::string> Host::prepare(const std::string& id, std::vector<std::string> args) {
    // The check may answer after the function posted here has returned, so everything is copied.
    const auto answer = std::make_shared<std::promise<std::expected<ProcessSpec, std::string>>>();
    auto done = answer->get_future();
    loop_.post([this, id, args = std::move(args), answer] {
        const auto refuse = [answer](std::string why) { answer->set_value(std::unexpected(std::move(why))); };
        const auto it = sessions_.find(id);
        if (it == sessions_.end()) return refuse(std::format("The plugin \"{}\" isn't installed.", id));
        Session& s = *it->second;
        if (!s.supervisor.enabled()) return refuse(std::format("{} is turned off in Settings › Plugins.", s.manifest ? s.manifest->name : id));
        s.prepared = [this, &s, args, answer, refuse](std::string problem) {
            if (!problem.empty()) return refuse(std::move(problem));
            evaluate(s);  // a folder may be gone
            auto sandbox = sandbox_spec(s);
            if (!sandbox) return refuse(sandbox.error());
            answer->set_value(process_spec(s, std::move(*sandbox), args));
        };
        check(s, Event::Activate);
    });
    return done.get();
}

void Host::set_enabled(std::string_view id, bool on) {
    loop_.post([this, id = std::string(id), on] { switches_[id] = on; });
    post_to(id, [this, on](Session& s) {
        apply(s, on ? Event::Enable : Event::Disable);
        if (on && (wanted(s) || s.defect != BlockReason::None)) check(s, Event::Activate);
    });
}

void Host::restart(std::string_view id) {
    // The user may have installed or allowed what was missing. What works is only looked at once.
    worker_.post([this] {
        python_version_.reset();
        if (!isolation_ || !*isolation_) return;
        isolation_.reset();
        notes_found_ = false;
    });
    post_to(id, [this](Session& s) {
        if (s.origin == PluginOrigin::Development) reload(s);
        const PluginState state = s.supervisor.state();
        if (state == PluginState::Starting || state == PluginState::Ready || state == PluginState::Stopping) {
            apply(s, Event::Restart);
        } else {
            check(s, Event::Restart);
        }
    });
}

void Host::set_on_changed(std::function<void()> fn) {
    std::lock_guard lock(on_changed_mutex_);
    on_changed_ = std::move(fn);
}

std::vector<PluginView> Host::plugins() const {
    std::lock_guard lock(views_mutex_);
    std::vector<PluginView> out;
    for (const auto& [id, p] : published_) {
        out.push_back(p.view);
        out.back().page = p.page;
        out.back().own_page = p.view.own_page || !p.page.empty();
    }
    return out;
}

std::vector<std::string> Host::notes() const {
    std::lock_guard lock(views_mutex_);
    return notes_;
}

std::vector<std::string> Host::log(std::string_view id) const {
    std::lock_guard lock(views_mutex_);
    const auto it = published_.find(id);
    return it == published_.end() ? std::vector<std::string>{} : std::vector<std::string>(it->second.log.begin(), it->second.log.end());
}

std::vector<std::string> Host::problems(std::string_view id) const {
    std::lock_guard lock(views_mutex_);
    const auto it = published_.find(id);
    return it == published_.end() ? std::vector<std::string>{} : it->second.problems;
}

void Host::begin_shutdown() {
    quitting_ = true;
    cancel_check_ = true;
    if (Secrets* const s = secrets_ready_.load()) s->quit();
    cookies_.quit();
    hub_->close();
    std::lock_guard lock(app_mutex_);
    app_gone_ = true;
}

void Host::shutdown() {
    if (std::exchange(shut_down_, true)) return;
    begin_shutdown();
    loop_.post([this] {
        for (const auto& [id, s] : sessions_) apply(*s, Event::Quit);
        finish_if_idle();
    });
    {
        std::unique_lock lock(done_mutex_);
        done_.wait_for(lock, scaled(kShutdownDeadline + kExitDeadline), [this] { return all_ended_; });
    }
    loop_.post([this] {
        for (const auto& [id, s] : sessions_) {
            if (s->run) retire(*s);
        }
        ending_.clear();  // kills what is left
        instance_.reset();
    });
    {
        std::lock_guard lock(gate_->mutex);
        gate_->host = nullptr;
    }
    installs_.stop();
    reader_.stop();
    worker_.stop();
    if (Secrets* const s = secrets_ready_.load()) s->stop();
    cookies_.stop();
    loop_.stop();
}

bool Host::with_app(const std::function<void()>& fn) {
    std::lock_guard lock(app_mutex_);
    if (app_gone_) return false;
    fn();
    return true;
}

// --- Loading ----------------------------------------------------------------------------------

void Host::load() {
    file_ = registry_.load();
    if (file_.salt.empty()) {
        (void)registry_.update([](PluginsFile&) {});  // makes one, or finds another window's
        file_ = registry_.load();
        if (file_.salt.empty()) file_.salt = random_hex_128();  // not writable: for this run
    }
    // The app may answer after the host is gone.
    const auto to_loop = [gate = gate_](std::function<void()> task) {
        std::lock_guard lock(gate->mutex);
        if (gate->host) gate->host->loop_.post(std::move(task));
    };
    const auto to_worker = [gate = gate_](std::function<void()> task) {
        std::lock_guard lock(gate->mutex);
        if (gate->host) gate->host->worker_.post(std::move(task));
    };
    const auto to_reader = [gate = gate_](std::function<void()> task) {
        std::lock_guard lock(gate->mutex);
        if (gate->host) gate->host->reader_.post(std::move(task));
    };
    instance_ = std::make_unique<Instance>(options_.runtime_dir);
    items_ = std::make_unique<ItemIds>(file_.salt);
    const auto subtitles = [this] {
        return instance_->prepare(".subtitles").transform([this](const fs::path& folder) { return folder / instance_->id(); });
    };
    const auto to_loop_with_app = [this, to_loop](Loop::Task task) { to_loop([this, task = std::move(task)] { with_app(task); }); };
    media_ = std::make_unique<MediaAccess>(app_.open_media, subtitles, to_reader, to_loop);
    sync_ = std::make_unique<RemoteSync>(RemoteSync::Deps{
        .app = app_,
        .hub = *hub_,
        .post = to_loop_with_app,
        .read = to_reader,
        .after = [this](Ms delay, Loop::Task task) {
            return loop_.at(Loop::Clock::now() + scaled(delay), [this, task = std::move(task)] { with_app(task); });
        },
        .cancel = [this](Loop::TimerId timer) { loop_.cancel(timer); },
        .now = [] { return Loop::Clock::now(); },
        .ask = [this](const std::string& id, std::string method, Json params, Ms deadline, OnReply reply) {
            const auto it = sessions_.find(id);
            if (it == sessions_.end() || !it->second->run || !it->second->run->ready) return;  // stopped() follows, or was there
            ask(*it->second->run, std::move(method), std::move(params), [this, reply = std::move(reply)](Result<Json> r) {
                with_app([&] { reply(std::move(r)); });
            }, deadline);
        },
        .suggested = [this](const std::string& id) { return record(id).suggested; },
        .remember = [this](const std::string& id, std::vector<std::string> added) {
            save([id, added = std::move(added)](PluginsFile& f) {
                for (const std::string& uri : added) {
                    if (!std::ranges::contains(f.plugins[id].suggested, uri)) f.plugins[id].suggested.push_back(uri);
                }
            });
        },
    });
    sign_in_ = std::make_unique<SignIn>(loop_, options_.time_scale);
    const fs::path secrets_file = options_.state_dir / "plugin-secrets.json";
    secrets_ = std::make_unique<Secrets>(Secrets::Deps{
        .file = secrets_file,
        .open = [secrets_file, in_file = options_.secrets_in_file] { return open_secret_store(secrets_file, in_file); },
        .post = to_loop,
        .in_file = [this] {
            secrets_in_file_ = true;
            for (const auto& [id, s] : sessions_) publish(*s);
        },
        .locked = [this] { with_app([this] { app_.notice({"", "Unlock your keyring to continue.", false}); }); },
    });
    secrets_ready_ = secrets_.get();
    if (quitting_) secrets_->quit();
    api_ = std::make_unique<ApiContext>(ApiContext{
        .app = app_,
        .watch = watch_,
        .items = *items_,
        .with_app = [this](const std::function<void()>& fn) { return with_app(fn); },
        .refresh_player = [this] { refresh_player(); },
        .post = to_loop,
        .work = to_worker,
        .read = to_reader,
        .media = *media_,
        .sync = *sync_,
        .dialogs = dialogs_,
        .jobs = jobs_,
        .secrets = *secrets_,
        .sign_in = *sign_in_,
        .cookies = cookies_,
        .browser = [this](const std::string& id) { return browser_for(id); },
        .granted = [this](const std::string& id, const std::string& grant) { return std::ranges::contains(record(id).cookies, grant); },
        .grant = [this](const std::string& id, std::string grant) {
            save([id, grant = std::move(grant)](PluginsFile& f) {
                if (auto& all = f.plugins[id].cookies; !std::ranges::contains(all, grant)) all.push_back(grant);
            });
            if (const auto it = sessions_.find(id); it != sessions_.end()) publish(*it->second);
        },
        .set_page = [this](const std::string& id, std::vector<PageSection> page) { set_page(id, std::move(page)); },
        .changed_soon = [this] { changed_soon(); },
    });

    if (options_.dev) (void)add(options_.dev->folder, PluginOrigin::Development);
    for (const LinkedPlugin& l : options_.linked) {
        const auto m = parse_manifest(l.manifest);
        if (!m) continue;  // its own tests find that
        auto s = std::make_unique<Session>();
        s->id = m->id;
        s->linked = l.run;
        (void)add(std::move(s), m);
    }
    const auto ids_in = [](const fs::path& parent) {
        std::set<std::string> ids;
        std::error_code ec;
        for (const auto& entry : fs::directory_iterator(parent, ec)) {
            if (std::string name = entry.path().filename().string(); is_plugin_id(name) && entry.is_directory(ec)) ids.insert(std::move(name));
        }
        return ids;
    };
    // Of a plugin that comes with mpvx and was updated, the higher version runs (E-74).
    for (const std::string& id : ids_in(options_.bundled_dir)) {
        const auto m = load_package(options_.bundled_dir / id);
        const std::string own = record(id).active;
        if (m && !own.empty() && compare_versions(own, m->version).value_or(0) > 0) add_installed(id);
        (void)add(options_.bundled_dir / id, PluginOrigin::Bundled);
    }
    for (const std::string& id : ids_in(options_.data_dir / "plugins")) add_installed(id);
    if (auto saved = packages_.client().saved()) use_index(std::move(*saved));  // before anything on it starts
    // The user's folders of plugins that are gone (§12.3).
    for (const SchemeRule& rule : scheme_table().rules()) {
        if (sessions_.contains(rule.owner)) continue;
        const auto provider = hub_->provider(rule.owner);
        (void)provider->set_presence(RemotePresence::NotInstalled);
        if (rule.owner == "gdrive") provider->use_manifest("Google Drive", {});  // its folders are from before it was a plugin
    }
    with_app([this] { app_.sources_changed(); });
    activate_wanted();
    with_app([this] { refresh_player(); });
    changed();
}

// nullptr: a plugin with this ID is there already.
Host::Session* Host::add(fs::path folder, PluginOrigin origin) {
    auto s = std::make_unique<Session>();
    s->origin = origin;
    s->folder = std::move(folder);
    const auto m = load_package(s->folder);
    s->id = m ? m->id : s->folder.filename().string();
    return add(std::move(s), m);
}

Host::Session* Host::add(std::unique_ptr<Session> s, const std::expected<Manifest, ManifestError>& m) {
    if (sessions_.contains(s->id)) return nullptr;  // --plugin-dev replaces the installed one

    const bool dev = s->origin == PluginOrigin::Development;
    const auto on = switches_.find(s->id);
    const auto record = file_.plugins.find(s->id);
    const bool failed = !dev && m && record != file_.plugins.end() && record->second.failed_version == m->version;
    s->supervisor = Supervisor(dev || on == switches_.end() || on->second, failed);
    s->allowed_without = dev ? !options_.dev->isolated : record != file_.plugins.end() && record->second.no_isolation;
    if (const auto values = values_.find(s->id); values != values_.end()) s->values = values->second;
    Session& added = *sessions_.emplace(s->id, std::move(s)).first->second;
    use_manifest(added, m);
    publish(added);
    return &added;
}

// Also after the developer changed it.
void Host::reload(Session& s) {
    if (s.linked) return;
    const auto m = load_package(s.folder);
    if (m && m->id != s.id) {
        problem(s, std::format("The plugin's ID is now \"{}\". Start mpvx again to use it.", m->id));
    } else {
        use_manifest(s, m);
    }
}

void Host::use_manifest(Session& s, const std::expected<Manifest, ManifestError>& m) {
    const auto broken = [&](BlockReason why, std::string text) {
        s.defect = why;
        s.defect_text = std::move(text);
        block(s, s.defect, s.defect_text);
    };
    if (!m) {
        const std::string where = m.error().field.empty() ? std::string(kManifestName) : std::format("{}: {}", kManifestName, m.error().field);
        s.manifest.reset();
        return broken(BlockReason::BadPackage, std::format("{}: {}", where, m.error().message));
    }
    s.manifest = *m;
    evaluate(s);
    if (m->has(Permission::BrowserCookies) && s.origin == PluginOrigin::Unlisted) {  // E-93
        return broken(BlockReason::BadPackage, "Only plugins from mpvx's list can use your browser's sign-ins.");
    }
    SchemeTable table = scheme_table();
    for (const SchemeRule& rule : m->schemes) {
        if (table.add(rule)) continue;
        // parse_manifest() has checked everything else.
        const auto owner = std::ranges::find(table.rules(), rule.scheme, &SchemeRule::scheme);
        return broken(BlockReason::Incompatible, std::format("Addresses starting with {}:// already belong to the plugin \"{}\".", rule.scheme,
                                                             owner == table.rules().end() ? "" : owner->owner));
    }
    s.defect = BlockReason::None;
    if (m->schemes.empty()) return;
    const bool more = table.rules().size() > scheme_table().rules().size();
    install_scheme_table(std::move(table));
    // Not from here: a plugin's call into the app may still be running.
    if (more && app_.schemes_added) loop_.post([this] { with_app([this] { app_.schemes_added(); }); });
    hub_->provider(s.id)->use_manifest(m->name, m->stream_hosts);
    if (const auto r = hub_->schemes_changed(); !r) problem(s, r.error().message);
    if (s.origin == PluginOrigin::Development) return;  // lasts for this run
    save([rules = m->schemes](PluginsFile& f) {
        for (const SchemeRule& rule : rules) {
            std::erase_if(f.schemes, [&](const SchemeRule& r) { return r.scheme == rule.scheme; });
            f.schemes.push_back(rule);
        }
    });
}

// Also if nothing changes in `file_`: another mpvx window may have changed the file since it was read.
void Host::save(std::function<void(PluginsFile&)> change) {
    change(file_);
    worker_.post([this, change = std::move(change)] { (void)registry_.update(change); });
}

// --- Starting ---------------------------------------------------------------------------------

bool Host::wanted(const Session& s) const {
    if (!app_ready_ || !s.manifest) return false;
    const auto record = file_.plugins.find(s.id);
    return s.manifest->activates_on("startup") || must_take_over_drive(s) || (record != file_.plugins.end() && record->second.autostart) ||
           (s.manifest->activates_on("scheme") && needed_.contains(s.id)) ||
           (file_opened_ && s.manifest->activates_on("player"));
}

void Host::activate_wanted() {
    for (const auto& [id, s] : sessions_) {
        if (!wanted(*s)) continue;
        const PluginState state = s->supervisor.state();
        if (state == PluginState::Stopped || state == PluginState::Blocked) {
            check(*s, Event::Activate);
        } else {
            apply(*s, Event::Activate);
        }
    }
}

// Everything that must be right before the plugin runs; then `then`, or Blocked.
void Host::check(Session& s, Event then) {
    if (quitting_ || s.checking || !s.supervisor.enabled()) return;
    if (s.defect != BlockReason::None) return block(s, s.defect, s.defect_text);
    const Manifest& m = *s.manifest;
    const bool installed = s.origin == PluginOrigin::Index || s.origin == PluginOrigin::Unlisted;
    if (installed && !covers(record(s.id).approved, approval_of(m))) {
        return block(s, BlockReason::NotApproved, std::format("{} needs your approval before it can run.", m.name));
    }
    if (revoked(s)) return block(s, BlockReason::Revoked, revoked_text(s));
    if (m.protocol != kProtocol) return block(s, BlockReason::Incompatible, std::format("{} needs a different version of mpvx.", m.name));
    const auto spec = sandbox_spec(s);
    if (!spec) return block(s, BlockReason::BadPackage, spec.error());
    if (!s.prepared && must_take_over_drive(s)) return take_over_drive(s, then);

    s.checking = true;
    if (s.linked) {
        loop_.post([this, &s, then] { checked(s, then, {}); });
        return;
    }
    const bool python = m.runtime == Manifest::Runtime::Python3;
    const bool sandbox = isolation_for(s.origin, s.allowed_without, true) == Isolation::Isolated;
    worker_.post([this, id = s.id, generation = s.generation, then, python, needed = m.min_version, sandbox, spec = *spec] {
        begin_check();
        CheckResult r;
        if (python) r.runtime_problem = python_problem(needed);
        if (sandbox && r.runtime_problem.empty()) {
            if (!isolation_) isolation_ = check_isolation(options_.launcher, options_.bwrap, spec, &cancel_check_);
            r.isolation = *isolation_;
            find_notes();
        }
        check_running_ = 0;
        loop_.post([this, id, generation, then, r = std::move(r)] {
            const auto it = sessions_.find(id);
            if (it != sessions_.end() && it->second->generation == generation) checked(*it->second, then, r);
        });
    });
}

bool Host::must_take_over_drive(const Session& s) const {
    return !file_.drive_moved && succeeds_drive(s.origin, s.id) && has_legacy_drive(options_.state_dir);
}

// Not on T10: the files can be on a slow disk, and other plugins shouldn't wait for them.
void Host::take_over_drive(Session& s, Event then) {
    s.checking = true;
    const LegacyDrive d{options_.state_dir, options_.cache_dir, options_.state_dir / "plugins" / s.id, options_.cache_dir / "plugins" / s.id / "data"};
    installs_.post([this, d, id = s.id, name = s.manifest->name, generation = s.generation, then] {
        loop_.post([this, id, name, generation, then, r = copy_legacy_drive(d)] {
            if (!r) return drive_taken_over(id, generation, then, false, std::unexpected(r.error()));
            secrets_->adopt(id, name, legacy_drive_secrets(), legacy_drive_secrets_file(options_.state_dir), [this, id, generation, then, unfinished = r->unfinished](const Result<void>& kept) {
                std::expected<void, std::string> done;
                if (!kept) done = std::unexpected(kept.error().user_message);
                drive_taken_over(id, generation, then, unfinished, done);
            });
        });
    });
}

void Host::drive_taken_over(const std::string& id, std::uint64_t generation, Event then, bool unfinished, const std::expected<void, std::string>& r) {
    if (quitting_) return;
    if (r) {
        save([id, unfinished](PluginsFile& f) {
            f.drive_moved = true;
            if (unfinished) f.plugins[id].autostart = true;  // otherwise they would wait until Drive is used
        });
    }
    const auto it = sessions_.find(id);
    if (it == sessions_.end() || it->second->generation != generation) return;
    Session& s = *it->second;
    s.checking = false;
    if (!r) return block(s, BlockReason::NotReady, r.error());
    say(s, "has the accounts of mpvx's own Google Drive now");
    check(s, then);
}

// On T10. A program that hangs is ended after 5 s.
void Host::begin_check() {
    const std::uint64_t number = ++checks_;
    check_running_ = number;
    cancel_check_ = false;
    if (quitting_) cancel_check_ = true;
    loop_.post([this, number] {
        loop_.cancel(check_timer_);
        check_timer_ = loop_.at(Loop::Clock::now() + std::max<Ms>(scaled(kIsolationDeadline), 1s), [this, number] {
            check_timer_ = 0;
            if (check_running_ == number) cancel_check_ = true;
        });
    });
}

// On T10.
std::string Host::python_problem(std::string_view needed) {
    if (!python_version_) {
        const auto r = sdk::run_process({python_, "--version"}, true, {}, &cancel_check_);
        python_version_ = r && r->exit_code == 0 && r->stdout_data.starts_with("Python ") ? r->stdout_data.substr(7) : "";
        while (python_version_->ends_with('\n')) python_version_->pop_back();
    }
    const std::string what = needed.empty() ? "Python 3" : std::format("Python {} or newer", needed);
    std::string problem;
    if (python_version_->empty()) {
        problem = std::format("This plugin needs {}, which isn't installed.", what);
    } else if (older_than(*python_version_, needed)) {
        problem = std::format("This plugin needs {}. Version {} is installed.", what, *python_version_);
    }
    return problem;
}

// On T10. About bwrap and the kernel, once there is a plugin to isolate.
void Host::find_notes() {
    if (std::exchange(notes_found_, true)) return;
    std::vector<std::string> notes;
    if (!*isolation_) {
        const auto r = sdk::run_process({options_.bwrap.string(), "--version"}, true, {}, &cancel_check_);
        for (std::string note : {bwrap_note(r ? r->stdout_data : ""), abstract_socket_note()}) {
            if (!note.empty()) notes.push_back(std::move(note));
        }
    }
    {
        std::lock_guard lock(views_mutex_);
        notes_ = std::move(notes);
    }
    loop_.post([this] { changed(); });
}

void Host::checked(Session& s, Event then, const CheckResult& r) {
    s.checking = false;
    if (quitting_ || !s.supervisor.enabled() || !s.manifest) return;
    if (revoked(s)) return block(s, BlockReason::Revoked, revoked_text(s));  // since the check began
    if (!r.runtime_problem.empty()) return block(s, BlockReason::MissingRuntime, r.runtime_problem);
    const Isolation how = s.linked ? Isolation::Open : isolation_for(s.origin, s.allowed_without, !r.isolation);
    if (how == Isolation::Blocked) return block(s, BlockReason::NoSandbox, blocked_text(*s.manifest, *r.isolation), r.isolation->commands);

    s.isolated = how == Isolation::Isolated;
    if (s.prepared) return std::exchange(s.prepared, {})("");
    s.reason = BlockReason::None;
    s.message.clear();
    s.commands.clear();
    if (!s.isolated && r.isolation) {
        s.message = std::format("Not isolated on this system. {}", r.isolation->reason);
        s.commands = r.isolation->commands;
    }
    if (s.supervisor.state() == PluginState::Blocked) apply(s, Event::Unblock);
    apply(s, then);
}

void Host::block(Session& s, BlockReason reason, std::string message, std::string commands) {
    if (s.prepared) return std::exchange(s.prepared, {})(message);
    s.reason = reason;
    s.message = std::move(message);
    s.commands = std::move(commands);
    if (s.supervisor.enabled()) problem(s, s.message);
    apply(s, Event::Block);
    // A new version that can't run here at all. Not `NoSandbox`: the old one couldn't either.
    const bool its_fault = reason == BlockReason::MissingRuntime || reason == BlockReason::Incompatible || reason == BlockReason::BadPackage;
    if (s.trial && its_fault) roll_back(s);
}

// Tells the state machine, and does what it says.
void Host::apply(Session& s, Event e) {
    const PluginState before = s.supervisor.state();
    const Step step = s.supervisor.on(e, Loop::Clock::now());
    if (step.state != PluginState::Backoff) loop_.cancel(std::exchange(s.backoff, 0));
    if (step.backoff) {
        s.backoff = loop_.at(Loop::Clock::now() + scaled(*step.backoff), [this, &s] {
            s.backoff = 0;
            apply(s, Event::BackoffOver);
        });
    }
    const bool failed = step.state == PluginState::Failed;
    if (failed != (before == PluginState::Failed) && e != Event::Quit && s.manifest && s.origin != PluginOrigin::Development) {
        save([id = s.id, version = failed ? s.manifest->version : ""](PluginsFile& f) { f.plugins[id].failed_version = version; });
    }
    if (failed && before != PluginState::Failed) {
        // Not from here: a plugin's call into the app may still be running.
        loop_.post([this, notice = PluginNotice{s.id, std::format("{} stopped after repeated errors.", s.manifest ? s.manifest->name : s.id), true}] {
            with_app([&] { app_.notice(notice); });
        });
    }
    publish(s);
    using enum PluginState;
    if (e == Event::InitReply && step.state == Ready) proved(s);
    if (s.trial && (step.state == Backoff || step.state == Failed)) roll_back(s);
    if (step.state == Blocked && !s.change) drop_waiting(s, s.message);
    if (step.state == Failed) drop_waiting(s, "It stopped after repeated errors.");
    if (!s.supervisor.enabled()) drop_waiting(s, "It is turned off.");
    if (step.begin_stop && s.run) begin_stop(s.run);
    if (step.spawn) spawn(s);
}

// The plugin's folders, made if necessary.
std::expected<SandboxSpec, std::string> Host::sandbox_spec(const Session& s) const {
    SandboxSpec spec;
    spec.id = s.id;
    spec.instance = instance_->id();
    spec.plugin_dir = s.folder;
    spec.state_dir = options_.state_dir / "plugins" / s.id;
    spec.cache_data_dir = options_.cache_dir / "plugins" / s.id / "data";
    spec.network = s.manifest->has(Permission::Network);
    spec.read_write = s.settings.read_write;
    spec.read_only = s.settings.read_only;
    std::string problem;
    for (const fs::path& folder : {spec.state_dir, spec.cache_data_dir}) {
        if (problem.empty()) problem = make_private_folder(folder);
    }
    if (problem.empty()) {
        if (auto run_dir = instance_->prepare(s.id)) {
            spec.run_dir = std::move(*run_dir);
        } else {
            problem = run_dir.error();
        }
    }
    std::expected<SandboxSpec, std::string> result(std::move(spec));
    if (!problem.empty()) result = std::unexpected(std::move(problem));
    return result;
}

ProcessSpec Host::process_spec(const Session& s, SandboxSpec sandbox, std::vector<std::string> args) const {
    const bool python = s.manifest->runtime == Manifest::Runtime::Python3;
    const fs::path root = s.isolated ? fs::path("/plugin") : s.folder;
    std::vector<std::string> command;
    if (python) command.append_range(std::vector<std::string>{python_, "-E", "-s"});  // without the user's own modules (§4.2)
    command.push_back((root / s.manifest->entry).string());
    command.append_range(std::move(args));

    ProcessSpec p;
    p.linked = s.linked;
    if (s.linked) return p;
    if (s.isolated) {
        p.argv = {options_.launcher.string(), std::to_string(::getpid()), options_.bwrap.string()};
        sandbox.command = std::move(command);
        p.argv.append_range(sandbox_argv(sandbox, probe_system_layout()));
        p.env = {"PATH=/usr/bin", "LANG=C.UTF-8"};
        return p;
    }
    p.argv = std::move(command);
    p.folder = s.folder.string();
    p.kill_group = true;
    const fs::path runtime = sandbox.run_dir / sandbox.instance;
    p.env = {"PATH=/usr/local/bin:/usr/bin:/bin", "LANG=C.UTF-8", "XDG_RUNTIME_DIR=" + runtime.string(), "XDG_CACHE_HOME=" + sandbox.cache_data_dir.string()};
    for (const char* name : {"HOME", "DISPLAY", "XAUTHORITY", "DBUS_SESSION_BUS_ADDRESS", "XDG_SESSION_TYPE", "XDG_CURRENT_DESKTOP"}) {
        if (const char* value = std::getenv(name)) p.env.push_back(std::format("{}={}", name, value));
    }
    // A plain name is looked up in XDG_RUNTIME_DIR, which is another folder for the plugin.
    if (const char* display = std::getenv("WAYLAND_DISPLAY")) {
        const char* dir = std::getenv("XDG_RUNTIME_DIR");
        p.env.push_back("WAYLAND_DISPLAY=" + (fs::path(dir ? dir : "") / display).string());
    }
    return p;
}

void Host::spawn(Session& s) {
    evaluate(s);  // a folder may be gone, or a symlink now
    auto sandbox = sandbox_spec(s);
    if (!sandbox) {
        problem(s, sandbox.error());
        return apply(s, Event::Fault);
    }
    const ProcessSpec spec = process_spec(s, *sandbox);
    const auto run = std::make_shared<Run>();
    Run* const r = run.get();  // owns the process and the channel, whose callbacks use it
    r->session = &s;
    r->manifest = std::make_shared<const Manifest>(*s.manifest);
    if (s.origin == PluginOrigin::Index || s.origin == PluginOrigin::Unlisted) r->in_use.emplace(s.folder);
    r->heard = Loop::Clock::now();
    if (s.isolated) {
        r->paths = {"/state", "/cache", "/run/mpvx-plugin"};
    } else {
        r->paths = {sandbox->state_dir.string(), sandbox->cache_data_dir.string(), sandbox->run_dir.string()};
    }
    s.run = run;
    open_channel(run);

    Process::Handlers h;
    h.on_output = [this, r](std::string_view bytes) { read_output(*r, bytes); };
    h.on_output_end = [this, r] { output_ended(*r); };
    h.on_log = [this, r](std::string_view bytes) { read_log(*r, bytes); };
    h.on_exit = [this, r](int code, int signal) { exited(*r, code, signal); };
    h.on_hung = [this, r] { fault(*r, "doesn't read its input any more"); };
    auto process = Process::start(loop_, spec, std::move(h), options_.time_scale);
    if (!process) {
        problem(s, std::format("can't be started: {}", process.error()));
        s.run.reset();
        return apply(s, Event::Fault);
    }
    r->process = std::move(*process);
    say(s, s.linked ? "started inside mpvx" : std::format("started, process {}{}", r->process->pid(), s.isolated ? "" : ", without isolation"));
    initialize(*r);
}

void Host::open_channel(const std::shared_ptr<Run>& run) {
    const std::weak_ptr<Run> w = run;
    Run* const r = run.get();
    Channel::Handlers h;
    h.send = [this, r](std::string line) {
        trace(*r, "→", line);
        if (r->process) r->process->send_reply(std::move(line), !r->uncounted);
    };
    h.on_request = [this, w](Request q) {
        if (const auto alive = w.lock()) on_request(alive, std::move(q));
    };
    h.on_notification = [this, w](Notification n) {
        if (const auto alive = w.lock()) on_notification(alive, std::move(n));
    };
    h.on_cancel = [this, id = run->session->id](const RequestId& request) { dialogs_.cancel(id, request); };  // nothing else waits for the user
    h.on_log = [this, r](std::string_view text) { say(*r->session, text); };
    h.on_invalid = [this, r](std::string_view text) { problem(*r->session, std::format("sent an invalid message: {}", text)); };
    h.on_fault = [this, r](std::string_view reason) { fault(*r, std::string(reason)); };
    r->channel = std::make_unique<Channel>(std::move(h));
}

void Host::initialize(Run& run) {
    const Manifest& m = *run.manifest;
    wire::InitializeParams p;
    p.protocol = m.protocol;
    p.host = {"mpvx", MPVX_VERSION, "linux"};
    p.instance = instance_->id();
    p.paths = {run.paths[0], run.paths[1], run.paths[2]};
    for (const Permission permission : m.permissions) p.permissions.emplace_back(permission_name(permission));
    run.settings = settings_json(run.session->settings.settings);
    p.settings = glz::raw_json(run.settings);
    if (!m.schemes.empty()) p.folders = run.folders = folders_of(*run.session);
    ask(run, "initialize", wire::encode(p),
        [this, &run](const Result<Json>& r) {
            if (run.over || run.session->supervisor.state() != PluginState::Starting) return;
            if (!r) {
                fault(run, r.error().code == ErrorCode::Unavailable ? "didn't answer \"initialize\" in time"
                                                                    : std::format("answered \"initialize\" with an error: {}", r.error().message));
            } else {
                initialized(run, *r);
            }
        },
        kInitializeDeadline);
}

void Host::initialized(Run& run, const Json& result) {
    Session& s = *run.session;
    const auto r = wire::decode<wire::InitializeResult>(result);
    if (!r) return fault(run, std::format("answered \"initialize\" with something else: {}", r.error().message));
    if (r->protocol != run.manifest->protocol) return block(s, BlockReason::Incompatible, std::format("{} needs a different version of mpvx.", run.manifest->name));

    run.ready = true;
    tell_folders(run);
    tell_settings(run);
    // Before subscribing, so that nothing is sent twice.
    with_app([this] { refresh_player(); });
    subscribe(run, r->subscribe.value_or(std::vector<std::string>{}));
    apply(s, Event::InitReply);
    const auto now = Loop::Clock::now();
    for (const PlayerEvent e : kPlayerEvents) {
        if (!run.events.contains(e)) continue;
        if (const auto out = watch_.current(e, now)) send_event(run, *out);
    }
    arm_ping(run);
    for (const Waiting& w : std::exchange(s.waiting, {})) {
        loop_.cancel(w.timer);
        w.send(run);
    }
}

void Host::subscribe(Run& run, const std::vector<std::string>& events) {
    const Session& s = *run.session;
    for (const std::string& name : events) {
        const auto event = player_event_from(name);
        if (name == "ping") {
            run.wants_ping = true;
        } else if (name == "library.changed") {
            run.wants_library = run.manifest->has(Permission::LibraryRead);
            if (!run.wants_library) problem(s, "can't get \"library.changed\" without the permission \"library.read\"");
        } else if (!event) {
            say(s, std::format("skipped the unknown event \"{}\"", name));
        } else if (!run.manifest->has(Permission::PlayerObserve)) {
            problem(s, std::format("can't get \"{}\" without the permission \"player.observe\"", name));
        } else {
            run.events.insert(*event);
        }
    }
}

// --- Running ----------------------------------------------------------------------------------

std::int64_t Host::ask(Run& run, std::string method, Json params, OnReply reply, std::optional<Ms> deadline) {
    std::optional<Loop::Time> until;
    if (deadline) until = Loop::Clock::now() + scaled(*deadline);
    const std::int64_t id = run.channel->request(std::move(method), std::move(params), std::move(reply), until);
    arm_tick(run);
    return id;
}

void Host::arm_tick(Run& run) {
    loop_.cancel(std::exchange(run.tick, 0));
    const auto next = run.over ? std::nullopt : run.channel->next_deadline();
    if (!next) return;
    run.tick = loop_.at(*next, [this, &run] {
        run.tick = 0;
        run.channel->tick(Loop::Clock::now());
        if (run.channel->missed_deadlines() >= kMaxMissedDeadlines) fault(run, "didn't answer three times in a row");
        arm_tick(run);
    });
}

// One ping after 30 s of silence, for plugins that asked for it.
void Host::arm_ping(Run& run) {
    if (run.over || !run.wants_ping || run.ping != 0) return;
    run.ping = loop_.at(run.heard + scaled(kPingAfter), [this, &run] {
        run.ping = 0;
        if (Loop::Clock::now() < run.heard + scaled(kPingAfter)) return arm_ping(run);
        ask(run, "ping", "{}",
            [this, &run](const Result<Json>& r) {
                if (run.over) return;
                if (!r && r.error().code == ErrorCode::Unavailable) return fault(run, "didn't answer \"ping\"");
                arm_ping(run);
            },
            kPingDeadline);
    });
}

void Host::read_output(Run& run, std::string_view bytes) {
    run.heard = Loop::Clock::now();
    if (run.over) return;
    if (options_.trace && run.session->origin == PluginOrigin::Development) {
        std::vector<std::string> lines;
        (void)run.trace_lines.feed(bytes, lines);
        for (const std::string& line : lines) trace(run, "←", line);
    }
    run.channel->feed(bytes, run.heard);
    arm_tick(run);
}

void Host::on_request(const std::shared_ptr<Run>& run, Request r) {
    if (!run->ready) {
        return run->channel->reply(r.id, fail(ErrorCode::NotNow, "Answer \"initialize\" first."));
    }
    run_method(run, r.method, std::move(r.params), r.id, [w = std::weak_ptr(run), id = r.id, uncounted = r.method == "player.read"](const Result<Json>& outcome) {
        const auto alive = w.lock();
        if (!alive) return;
        alive->uncounted = uncounted;
        alive->channel->reply(id, outcome);
        alive->uncounted = false;
    });
}

void Host::on_notification(const std::shared_ptr<Run>& run, Notification n) {
    if (!run->ready) return;
    if (n.method == "library.page") return problem(*run->session, "sent \"library.page\" as a notification. Its answer tells when to send the next page.");  // E-14
    run_method(run, n.method, std::move(n.params), std::nullopt, [this, w = std::weak_ptr(run), method = n.method](const Result<Json>& outcome) {
        const auto alive = w.lock();
        if (outcome || !alive) return;
        const auto code = outcome.error().code;
        const std::string text = std::format("\"{}\" was ignored: {}", method, outcome.error().message);
        if (code == ErrorCode::PermissionDenied || code == ErrorCode::MethodNotFound || code == ErrorCode::InvalidParams) {
            problem(*alive->session, text);
        } else {
            say(*alive->session, text);
        }
    });
}

void Host::run_method(const std::shared_ptr<Run>& run, std::string_view method, Json params, std::optional<RequestId> request, OnReply reply) {
    Session& s = *run->session;
    const auto autostart = [this, id = s.id](bool on) { save([id, on](PluginsFile& f) { f.plugins[id].autostart = on; }); };
    const std::size_t unread = run->process ? run->process->uncounted() : 0;
    const bool open = with_app([&] {
        const Manifest& m = *run->manifest;
        dispatch(*api_, method, {m.permissions, std::move(params), reply, autostart, s.id, m.name, s.usage, unread, user_waits(*run), &m, std::move(request)});
    });
    if (!open) reply(std::unexpected(closing()));
}

// With app_mutex_ held.
void Host::refresh_player() {
    if (sessions_.empty()) return;
    broadcast(watch_.update(app_.media(), Loop::Clock::now()));
    if (std::exchange(media_load_, watch_.load()) != watch_.load()) media_->closed();
    if (watch_.load() == 0 || std::exchange(file_opened_, true)) return;
    loop_.post([this] { activate_wanted(); });
}

void Host::broadcast(const std::vector<PlayerWatch::Out>& events) {
    for (const PlayerWatch::Out& e : events) {
        for (const auto& [id, s] : sessions_) {
            if (s->run && s->run->ready && s->run->events.contains(e.event)) send_event(*s->run, e);
        }
        if (e.event != PlayerEvent::Clock) continue;
        loop_.cancel(clock_);
        clock_ = loop_.at(Loop::Clock::now() + scaled(kClockInterval), [this] {
            clock_ = 0;
            with_app([this] { refresh_player(); });
            if (clock_ == 0 && !quitting_) broadcast(watch_.clock(Loop::Clock::now()));  // empty when nothing is open
        });
    }
}

void Host::send_event(Run& run, const PlayerWatch::Out& event) {
    const bool paths = run.manifest->has(Permission::PlayerPaths) && !event.params_with_path.empty();
    const std::string_view name = event_name(event.event);
    std::string line = encode(Notification{std::string(name), paths ? event.params_with_path : event.params});
    trace(run, "→", line);
    if (event.event != PlayerEvent::Ended) {
        run.process->send_state(name, std::move(line));
    } else if (!run.process->send(std::move(line))) {
        say(*run.session, "is too slow: \"player.ended\" was dropped");
    }
}

// Not more often than kLibraryInterval: a sync can change the library many times a second.
void Host::send_library_changed() {
    if (library_soon_ != 0) return;
    const auto now = Loop::Clock::now();
    if (library_sent_ && now < *library_sent_ + scaled(kLibraryInterval)) {
        library_soon_ = loop_.at(*library_sent_ + scaled(kLibraryInterval), [this] {
            library_soon_ = 0;
            send_library_changed();
        });
        return;
    }
    library_sent_ = now;
    const std::string line = encode(Notification{"library.changed", "{}"});
    for (const auto& [id, s] : sessions_) {
        if (!s->run || !s->run->ready || !s->run->wants_library) continue;
        trace(*s->run, "→", line);
        s->run->process->send_state("library.changed", line);
    }
}

// --- Ending -----------------------------------------------------------------------------------

// §6.4: ask, then close its input, then kill it.
void Host::begin_stop(const std::shared_ptr<Run>& run) {
    if (!run->ready) return close_input(*run);  // nothing may be sent before `initialize` is answered
    ask(*run, "shutdown", "{}",
        [this, r = run.get()](const Result<Json>& reply) {
            if (r->over) return;
            if (!reply) problem(*r->session, std::format("didn't answer \"shutdown\": {}", reply.error().message));
            close_input(*r);
        },
        kShutdownDeadline);
}

void Host::close_input(Run& run) {
    run.process->close_input();
    loop_.cancel(run.step);
    run.step = loop_.at(Loop::Clock::now() + scaled(kExitDeadline), [this, &run] {
        run.step = 0;
        problem(*run.session, "didn't exit after \"shutdown\" and was killed");
        run.killed = true;
        run.process->kill();
    });
}

void Host::output_ended(Run& run) {
    if (run.over) return;
    run.channel->finish(Loop::Clock::now());
    if (run.over || run.session->supervisor.state() == PluginState::Stopping) return;
    run.step = loop_.at(Loop::Clock::now() + scaled(kExitDeadline), [this, &run] {
        run.step = 0;
        fault(run, "closed its output");
    });
}

void Host::fault(Run& run, std::string reason) {
    if (run.over) return;
    Session& s = *run.session;
    problem(s, reason);
    run.killed = true;
    run.process->kill();
    retire(s);
    apply(s, Event::Fault);
}

// Its last call: what the process wrote has been read.
void Host::exited(Run& run, int code, int signal) {
    Session& s = *run.session;
    run.in_use.reset();
    if (!run.log_part.empty()) say(s, std::exchange(run.log_part, {}));
    if (!run.over) run.channel->finish(Loop::Clock::now());
    if (!run.over) {
        const bool asked = s.supervisor.state() == PluginState::Stopping;
        if ((!asked || code != 0 || signal != 0) && !run.killed) {
            problem(s, exit_text(code, signal));
        } else {
            say(s, "stopped");
        }
        retire(s);
        apply(s, Event::Exited);
    }
    // Not from inside its own callback.
    loop_.post([this, r = &run] {
        std::erase_if(ending_, [&](const auto& e) { return e.get() == r; });
        continue_changes();
        finish_if_idle();
    });
}

void Host::retire(Session& s) {
    const std::shared_ptr<Run> run = std::exchange(s.run, nullptr);
    run->over = true;
    for (Loop::TimerId* timer : {&run->tick, &run->ping, &run->step}) loop_.cancel(std::exchange(*timer, 0));
    ending_.push_back(run);
    run->channel->close(fail(ErrorCode::Unavailable, "The plugin has stopped.").error());
    // Not from here: a plugin's call into the app may still be running.
    if (!run->manifest->schemes.empty()) loop_.post([this, id = s.id] { with_app([&] { sync_->stopped(id); }); });
    dialogs_.close(s.id);
    if (sign_in_) sign_in_->cancel(s.id);
    bool shown = jobs_.forget(s.id);
    {
        std::lock_guard lock(views_mutex_);
        shown = !std::exchange(published_[s.id].page, {}).empty() || shown;
    }
    if (shown) changed_soon();
}

void Host::finish_if_idle() {
    if (!quitting_ || !ending_.empty()) return;
    if (std::ranges::any_of(sessions_, [](const auto& s) { return s.second->run != nullptr; })) return;
    std::lock_guard lock(done_mutex_);
    all_ended_ = true;
    done_.notify_all();
}

// --- Telling the app --------------------------------------------------------------------------

void Host::say(const Session& s, std::string_view line) {
    std::string text = truncate_chars(to_valid_utf8(line), kMaxLogLine);
    if (options_.trace && s.origin == PluginOrigin::Development) options_.trace(std::format("{}: {}", s.id, text));
    {
        std::lock_guard lock(views_mutex_);
        auto& log = published_[s.id].log;
        log.push_back(std::move(text));
        if (log.size() > kMaxLogLines) log.pop_front();
    }
    changed_soon();
}

void Host::problem(const Session& s, std::string_view text) {
    say(s, std::format("mpvx: {}", text));
    std::lock_guard lock(views_mutex_);
    auto& problems = published_[s.id].problems;
    if (problems.size() < kMaxLogLines) problems.emplace_back(text);
}

void Host::read_log(Run& run, std::string_view bytes) {
    while (!bytes.empty()) {
        const auto end = bytes.find('\n');
        run.log_part.append(bytes.substr(0, std::min(end, kMaxLogLine * 4)));  // the rest of a huge line is dropped
        if (run.log_part.size() > kMaxLogLine * 4) run.log_part.resize(kMaxLogLine * 4);
        if (end == std::string_view::npos) return;
        say(*run.session, std::exchange(run.log_part, {}));
        bytes.remove_prefix(end + 1);
    }
}

void Host::trace(const Run& run, std::string_view arrow, std::string_view line) const {
    if (!options_.trace || run.session->origin != PluginOrigin::Development) return;
    options_.trace(std::format("{} {} {}", run.session->id, arrow, redact(line)));
}

void Host::publish(const Session& s) {
    set_presence(s);
    PluginView v;
    v.id = s.id;
    v.name = s.manifest ? s.manifest->name : s.id;
    v.origin = s.origin;
    if (s.manifest) {
        v.version = s.manifest->version;
        v.author = s.manifest->author;
        v.description = s.manifest->description;
        v.homepage = s.manifest->homepage;
        v.permissions = permission_lines(*s.manifest, {});
        v.settings = s.settings.settings;
        v.actions = s.manifest->commands;
        v.links = s.manifest->links;
        v.own_page = s.manifest->activates_on("settings");
    }
    v.source = record(s.id).repo;
    v.update = s.offer;
    v.removable = s.origin == PluginOrigin::Index || s.origin == PluginOrigin::Unlisted;
    // §7.4: a reviewed plugin runs without isolation only where there is none.
    v.can_allow = s.origin == PluginOrigin::Unlisted || s.reason == BlockReason::NoSandbox ||
                  (s.allowed_without && s.origin != PluginOrigin::Development);
    v.allowed_without = s.allowed_without;
    v.enabled = s.supervisor.enabled();
    v.isolated = s.isolated;
    v.state = s.change && s.run ? PluginState::Stopping : s.supervisor.state();
    v.reason = v.state == PluginState::Blocked ? s.reason : BlockReason::None;
    v.message = s.message;
    v.commands = s.commands;
    v.secrets_in_file = secrets_in_file_ && s.manifest && s.manifest->has(Permission::Secrets);
    for (const std::string& grant : record(s.id).cookies) {
        if (std::string site = grant.substr(0, grant.find(' ')); !std::ranges::contains(v.sites, site)) v.sites.push_back(std::move(site));
    }
    {
        std::lock_guard lock(views_mutex_);
        published_[s.id].view = std::move(v);
    }
    changed();
}

void Host::changed() {
    std::lock_guard lock(on_changed_mutex_);
    if (on_changed_) on_changed_();
}

} // namespace mpvx::plugin
