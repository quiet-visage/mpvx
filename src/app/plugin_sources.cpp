#include "app/plugin_sources.hpp"

#include <algorithm>
#include <chrono>
#include <format>
#include <ranges>

namespace mpvx::app {

using plugin::LibraryFolderView;

namespace {

constexpr std::chrono::milliseconds kRescanInterval{1000};  // while a list arrives page by page

[[nodiscard]] FieldId roots_field() { return *find_config_field("library", "roots"); }

} // namespace

FolderBanner folder_banner(const LibraryFolderView& f) {
    FolderBanner b;
    const std::string folder = f.name.empty() ? f.plugin_name : f.name;
    switch (f.state) {
        case LibraryFolderView::State::Ready:
        case LibraryFolderView::State::Connecting: return b;
        case LibraryFolderView::State::Offline: b.text = f.message.empty() ? std::format("{} can't be reached.", folder) : std::format("{}: {}", f.plugin_name, f.message); break;
        case LibraryFolderView::State::NeedsSignIn:
            b.text = f.message.empty() ? std::format("{}{}{} needs to sign in again.", folder, f.detail.empty() ? "" : " · ", f.detail) : std::format("{}: {}", f.plugin_name, f.message);
            break;
        case LibraryFolderView::State::Missing: b.text = f.message.empty() ? std::format("{} isn't there any more.", folder) : f.message; break;
    }
    if (f.action) {
        b.button = f.action->label;
    } else {
        switch (f.fix) {
            case LibraryFolderView::Fix::TurnOn: b.button = "Turn on"; break;
            case LibraryFolderView::Fix::Install: b.button = f.plugin.empty() ? "" : "Install"; break;
            case LibraryFolderView::Fix::ShowPlugin: b.button = "Show"; break;
            case LibraryFolderView::Fix::None: break;
        }
    }
    return b;
}

std::shared_ptr<PluginSources> PluginSources::create(std::shared_ptr<ConfigStore> store, Hooks hooks) {
    std::shared_ptr<PluginSources> self(new PluginSources(std::move(store), std::move(hooks)));
    self->roots_ = self->store_->config().library.roots;
    return self;
}

void PluginSources::bridge(plugin::AppBridge& bridge) {
    const auto weak = weak_from_this();
    bridge.library_roots = [weak] {
        const auto s = weak.lock();
        if (!s) return std::vector<std::string>();
        std::lock_guard lock(s->mutex_);
        return s->roots_;
    };
    bridge.change_library_roots = [weak](std::vector<std::string> add, std::vector<std::string> remove) {
        const auto s = weak.lock();
        if (!s) return;
        {
            // The host may ask again before the GUI thread has changed the config.
            std::lock_guard lock(s->mutex_);
            for (const std::string& uri : remove) std::erase(s->roots_, uri);
            for (const std::string& uri : add) {
                if (!std::ranges::contains(s->roots_, uri)) s->roots_.push_back(uri);
            }
        }
        s->hooks_.post([weak, add = std::move(add), remove = std::move(remove)] {
            if (const auto self = weak.lock()) self->change_roots(add, remove);
        });
    };
    bridge.sources_changed = [weak] {
        const auto s = weak.lock();
        if (!s || s->posted_.exchange(true)) return;
        s->hooks_.post([weak] {
            if (const auto self = weak.lock()) {
                self->posted_ = false;
                self->sources_changed();
            }
        });
    };
}

void PluginSources::attach(slint::ComponentWeakHandle<MainWindow> ui, std::shared_ptr<plugin::PluginHost> host) {
    ui_ = std::move(ui);
    host_ = std::move(host);
    if (const auto locked = ui_.lock()) {
        const PluginUi& g = (*locked)->global<PluginUi>();
        g.on_banner_clicked([weak = weak_from_this()] {
            if (const auto s = weak.lock()) s->banner_clicked();
        });
        g.on_banner_closed([weak = weak_from_this()] {
            const auto s = weak.lock();
            if (!s || !s->banner_) return;
            s->dismissed_.push_back(folder_banner(*s->banner_));
            s->show_banner();
        });
    }
    sources_changed();
}

void PluginSources::detach() {
    rescan_.stop();
    host_.reset();
}

void PluginSources::roots_changed() {
    {
        std::lock_guard lock(mutex_);
        roots_ = store_->config().library.roots;
    }
    show_banner();
    if (host_) host_->sync_library(false);  // a new folder may have no list yet
}

void PluginSources::change_roots(const std::vector<std::string>& add, const std::vector<std::string>& remove) {
    std::vector<std::string> roots = store_->config().library.roots;
    // An empty list means the default folder, which must not disappear.
    if (roots.empty() && !add.empty() && hooks_.default_root) {
        if (std::string folder = hooks_.default_root(); !folder.empty()) roots.push_back(std::move(folder));
    }
    for (const std::string& uri : remove) std::erase(roots, uri);
    for (const std::string& uri : add) {
        if (!std::ranges::contains(roots, uri)) roots.push_back(uri);
    }
    if (roots != store_->config().library.roots) (void)store_->set(roots_field(), roots);
    roots_changed();  // also if that didn't work
}

void PluginSources::sources_changed() {
    show_banner();
    if (hooks_.described) hooks_.described();
    rescan_soon();
}

// At once, then at most once per second.
void PluginSources::rescan_soon() {
    if (rescan_.running()) {
        rescan_again_ = true;
        return;
    }
    hooks_.rescan();
    rescan_.start(slint::TimerMode::SingleShot, kRescanInterval, [weak = weak_from_this()] {
        const auto s = weak.lock();
        if (s && std::exchange(s->rescan_again_, false)) s->rescan_soon();
    });
}

std::optional<RootDescription> PluginSources::describe(std::string_view uri) const {
    if (!host_ || scheme_table().owner(uri).empty()) return std::nullopt;
    const LibraryFolderView f = host_->library_folder(uri);
    if (f.plugin.empty()) return std::nullopt;
    RootDescription d;
    d.name = f.name.empty() ? std::string(uri) : f.name;
    d.usable = f.state != LibraryFolderView::State::Missing;
    d.detail = f.plugin_name;
    if (!f.detail.empty()) d.detail += " · " + f.detail;
    if (const FolderBanner b = folder_banner(f); !b.text.empty()) d.detail = b.text;
    return d;
}

// The first of the user's folders that needs something.
void PluginSources::show_banner() {
    const auto ui = ui_.lock();
    if (!ui || !host_) return;
    banner_.reset();
    banner_uri_.clear();
    FolderBanner shown;
    for (const std::string& uri : store_->config().library.roots) {
        if (scheme_table().owner(uri).empty()) continue;
        LibraryFolderView f = host_->library_folder(uri);
        if (f.plugin.empty()) continue;  // mpvx itself serves it
        FolderBanner b = folder_banner(f);
        if (b.text.empty() || std::ranges::contains(dismissed_, b)) continue;
        shown = std::move(b);
        banner_ = std::move(f);
        banner_uri_ = uri;
        break;
    }
    const PluginUi& g = (*ui)->global<PluginUi>();
    g.set_banner_text(slint::SharedString(shown.text));
    g.set_banner_button(slint::SharedString(shown.button));
}

void PluginSources::banner_clicked() {
    if (!banner_ || !host_) return;
    const LibraryFolderView f = *banner_;
    if (f.action) return run(f.plugin, *f.action, {.source = "error", .path = banner_uri_, .folder = true});
    fix(f);
}

void PluginSources::fix(const LibraryFolderView& f) {
    switch (f.fix) {
        case LibraryFolderView::Fix::TurnOn: hooks_.turn_on(f.plugin); break;
        case LibraryFolderView::Fix::Install: hooks_.install(f.plugin); break;
        case LibraryFolderView::Fix::ShowPlugin: hooks_.show_plugin(f.plugin); break;
        case LibraryFolderView::Fix::None: break;
    }
}

void PluginSources::run(const std::string& id, const plugin::ErrorAction& action, plugin::CommandContext context, std::function<void()> then) {
    context.args = action.args;
    host_->run_command(id, action.command, std::move(context), [weak = weak_from_this(), post = hooks_.post, then = std::move(then)](const plugin::Result<void>& r) {
        post([weak, then, r] {
            const auto s = weak.lock();
            if (!s) return;
            if (r) {
                if (then) then();
            } else if (!r.error().user_message.empty()) {  // otherwise the user cancelled it
                s->hooks_.notice(r.error().user_message);
            }
        });
    });
}

bool PluginSources::explain_error(const std::string& uri) {
    const std::string id(scheme_table().owner(uri));
    if (!host_ || id.empty()) return false;
    // Turned off, or not installed: the same message as over the library (§12.3).
    if (const LibraryFolderView f = host_->library_folder(uri); f.fix != LibraryFolderView::Fix::None) {
        const FolderBanner b = folder_banner(f);
        if (b.button.empty()) {
            hooks_.notice(b.text);
        } else {
            hooks_.toast(b.text, b.button, [weak = weak_from_this(), f] {
                if (const auto s = weak.lock()) s->fix(f);
            });
        }
        return true;
    }
    const auto e = host_->last_stream_error(uri);
    if (!e) return false;
    const std::string text = e->user_message.empty() ? std::format("Couldn't open this video ({}).", e->message) : e->user_message;
    if (!e->action) {
        hooks_.notice(text);
        return true;
    }
    hooks_.toast(text, e->action->label, [weak = weak_from_this(), id, uri, action = *e->action] {
        const auto s = weak.lock();
        if (!s || !s->host_) return;
        s->run(id, action, {.source = "error", .path = uri}, [weak, uri] {
            if (const auto self = weak.lock()) self->hooks_.play(uri);
        });
    });
    return true;
}

void PluginSources::load_subtitles(const std::string& uri, std::weak_ptr<Player> player, std::function<std::string()> current) {
    if (!host_ || scheme_table().owner(uri).empty() || store_->config().subtitles.auto_load == SubAuto::No) return;
    host_->find_subtitles(uri, [post = hooks_.post, uri, player = std::move(player), current = std::move(current)](std::vector<std::string> found) {
        post([uri, player, current, found = std::move(found)] {
            const auto p = player.lock();
            if (!p || current() != uri) return;  // another video meanwhile
            for (const std::string& subtitles : found) (void)p->add_subtitle_file(subtitles, /*select=*/false);
        });
    });
}

void PluginSources::open_link(const std::string& url, std::function<void()> otherwise) {
    if (!host_) return otherwise();
    host_->open_link(url, [weak = weak_from_this(), post = hooks_.post, otherwise = std::move(otherwise)](plugin::Result<plugin::OpenedLink> r) {
        post([weak, otherwise, r = std::move(r)] {
            const auto s = weak.lock();
            if (!s) return;
            if (!r && r.error().code == plugin::ErrorCode::NotFound && r.error().user_message.empty()) return otherwise();
            if (!r) return s->hooks_.notice(r.error().user_message);
            if (!r->is_folder) return s->hooks_.play(r->uri);
            if (library_root_container(s->store_->config().library.roots, r->uri)) return s->hooks_.notice("This folder is already in your library.");
            s->change_roots({r->uri}, {});
            if (!std::ranges::contains(s->store_->config().library.roots, r->uri)) return s->hooks_.notice(std::format("At most {} library folders.", kMaxLibraryRoots));
            s->hooks_.notice(std::format("Added {} to your library.", r->name.empty() ? "the folder" : std::format("\"{}\"", r->name)));
        });
    });
}

} // namespace mpvx::app
