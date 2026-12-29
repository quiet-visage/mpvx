#include "app/plugin_app.hpp"

#include "mpvx/platform/desktop.hpp"
#include "mpvx/remote_uri.hpp"

#include <algorithm>
#include <format>
#include <print>
#include <utility>

namespace mpvx::app {

namespace {

void on_gui(std::function<void()> fn) { slint::invoke_from_event_loop(std::move(fn)); }

} // namespace

std::shared_ptr<PluginApp> PluginApp::create(Parts parts) {
    std::shared_ptr<PluginApp> self(new PluginApp(std::move(parts)));
    self->start();
    return self;
}

void PluginApp::start() {
    const auto w = window_;
    const auto weak = weak_from_this();
    sources_ = PluginSources::create(
        parts_.config,
        {.default_root = parts_.default_root,
         .rescan = [library = parts_.library] { library->request_refresh(); },
         .described = [w] { if (w->folders_changed) w->folders_changed(); },
         .notice = [w](const std::string& text) { if (w->notice) w->notice(text); },
         .toast =
             [w](const std::string& text, const std::string& button, std::function<void()> fn) {
                 if (w->toast) w->toast(text, button, std::move(fn));
             },
         .show_plugin =
             [weak](const std::string& id) {
                 if (const auto s = weak.lock(); s && s->controller_) s->controller_->show(id);
             },
         .install =
             [weak](const std::string& id) {
                 if (const auto s = weak.lock(); s && s->controller_) s->controller_->install_plugin(id);
             },
         .turn_on =
             [weak](const std::string& id) {
                 if (const auto s = weak.lock(); s && s->controller_) s->controller_->set_enabled(id, true);
             },
         .play = [w](const std::string& uri) { if (w->play) w->play(uri); },
         .post = on_gui});

    plugin::AppBridge bridge;
    bridge_player(bridge, parts_.player);
    bridge_queue(bridge, parts_.queue,
                 PluginActions{.stop = [w] { if (w->actions.stop) w->actions.stop(); },
                               .step = [w](int by) { return w->actions.step && w->actions.step(by); },
                               .open = [w](const std::string& path, const std::string& title) { if (w->actions.open) w->actions.open(path, title); },
                               .play_entry = [w](const std::string& path) { if (w->actions.play_entry) w->actions.play_entry(path); },
                               .show = [w](const std::string& path) { if (w->actions.show) w->actions.show(path); },
                               .queue_edited = [w] { if (w->actions.queue_edited) w->actions.queue_edited(); },
                               .fullscreen = [w](bool on) { return w->actions.fullscreen && w->actions.fullscreen(on); }},
                 on_gui);
    bridge_library(bridge, parts_.library, [w](const std::string& path) {
        on_gui([w, path] { if (w->marking) w->marking(path); });
    });
    bridge_playlists(bridge, parts_.playlists, [w](std::string text, std::function<void()> undo) {
        on_gui([w, text = std::move(text), undo = std::move(undo)] {
            if (w->toast) w->toast(text, "Undo", undo);
        });
    });
    sources_->bridge(bridge);
    bridge.metered = [] { return platform::network_metered(); };
    // A folder whose plugin wasn't known until now, because config.toml came from another computer for example.
    bridge.schemes_added = [library = parts_.library, config = parts_.config] {
        on_gui([library, config] {
            const std::vector<std::string>& roots = config->config().library.roots;
            const std::vector<std::string> shown = library->root_uris();
            const auto missing = [&](const std::string& uri) { return !scheme_table().owner(uri).empty() && !std::ranges::contains(shown, uri); };
            if (std::ranges::any_of(roots, missing)) library->set_roots(roots);
        });
    };
    bridge.open_url = [library = parts_.library](const std::string& url) { library->open_path(url); };
    bridge.notice = [w, weak](plugin::PluginNotice notice) {
        on_gui([w, weak, notice = std::move(notice)] {
            if (!notice.can_restart || !w->toast) {
                if (w->notice) w->notice(notice.text);
                return;
            }
            w->toast(notice.text, "Restart", [weak, id = notice.id] {
                if (const auto s = weak.lock(); s && s->host_) s->host_->restart(id);
            });
        });
    };
    bridge.notify = [w](std::string title, std::string body) {
        on_gui([w, title = std::move(title), body = std::move(body)] {
            if (w->unfocused && w->unfocused()) return platform::desktop_notify("mpvx-plugin", title, body);
            if (w->notice) w->notice(body.empty() ? title : std::format("{}: {}", title, body));
        });
    };
    host_ = plugin::PluginHost::create(std::move(parts_.options), std::move(bridge));
}

void PluginApp::connect(const slint::ComponentHandle<MainWindow>& ui, Window window) {
    *window_ = std::move(window);
    const auto w = window_;
    parts_.player->set_media_observer([host = std::weak_ptr(host_)] {
        if (const auto h = host.lock()) h->media_changed();
    });
    const auto library = parts_.library;
    const auto later = [](std::function<void(DialogResult)> done) {
        return [done = std::move(done)](DialogResult r) { on_gui([done, r = std::move(r)] { done(r); }); };
    };
    const auto pick_file = [library, later](DialogRequest request, std::function<void(DialogResult)> done) {
        const auto answer = later(std::move(done));
        if (!library->open_media_file_dialog(std::move(request), answer)) answer({.status = DialogStatus::Busy, .path = {}});
    };
    controller_ = PluginController::install(
        ui, host_, parts_.config,
        {.pick =
             [library, pick_file, later](bool folder, std::function<void(DialogResult)> done) {
                 if (!folder) return pick_file({.title = "Choose a Program", .directory = false, .start_dir = "/usr/bin", .filters = {}}, std::move(done));
                 const auto answer = later(std::move(done));
                 if (!library->open_external_folder_dialog(answer)) answer({.status = DialogStatus::Busy, .path = {}});
             },
         .pick_file = pick_file,
         .open_url = [library](const std::string& url) { library->open_path(url); },
         .notice = w->notice,
         .current_path = w->current_path,
         .commands_changed = w->commands_changed,
         .open_settings = w->open_settings});
    sources_->attach(slint::ComponentWeakHandle(ui), host_);
}

void PluginApp::register_schemes(mpv_handle* handle, bool is_player) const {
    if (const auto r = host_->register_schemes(handle, is_player); !r) std::println(stderr, "[mpvx] Plugins: {}", r.error().message);
}

std::shared_ptr<LibrarySource> PluginApp::make_source(std::string_view uri) const { return host_->make_source(uri); }

void PluginApp::library_changed() {
    if (host_) host_->library_changed();
}

void PluginApp::browser_changed() { host_->set_browser(browser_sign_in(*parts_.config)); }

void PluginApp::sync(bool asked) {
    if (host_) host_->sync_library(asked);
}

// First as a video or folder of a plugin, then as a command (§10.4).
void PluginApp::open_link(const std::string& url, std::function<void()> otherwise) {
    sources_->open_link(url, [weak = weak_from_this(), url, otherwise = std::move(otherwise)] {
        const auto s = weak.lock();
        if (!s || !s->controller_ || !s->controller_->open_link(url)) otherwise();
    });
}

void PluginApp::begin_shutdown() {
    host_->begin_shutdown();
    parts_.player->set_media_observer({});
    if (controller_) controller_->detach();
    sources_->detach();
}

void PluginApp::shutdown() {
    host_->shutdown();
    controller_.reset();
    *window_ = {};  // its functions hold most of the app
}

} // namespace mpvx::app
