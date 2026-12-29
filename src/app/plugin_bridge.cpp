#include "app/plugin_bridge.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mpvx::app {

void bridge_player(plugin::AppBridge& bridge, const std::shared_ptr<Player>& player) {
    bridge.media = [player] { return player->media_state(); };
    bridge.set_paused = [player](bool paused) { (void)(paused ? player->pause() : player->play()); };
    bridge.seek = [player](double seconds, bool exact) { (void)player->seek(seconds, exact); };
    bridge.set_volume = [player](double volume) { (void)player->set_volume(volume); };
    bridge.set_muted = [player](bool muted) { (void)player->set_mute(muted); };
    bridge.set_speed = [player](double speed) { (void)player->set_speed(speed); };
    bridge.set_track = [player](std::string_view type, std::optional<int> id) {
        const std::string_view property = type == "video" ? "vid" : type == "audio" ? "aid" : "sid";
        (void)player->set_property_async(property, id ? std::to_string(*id) : "no");
    };
    bridge.ytdl = [player] { return plugin::YtdlData{player->ytdl_json(), player->ytdl_format()}; };
    bridge.add_subtitles = [player](const plugin::NewSubtitles& s) { (void)player->add_subtitle_file(s.path, s.select, s.title, s.language); };
}

void bridge_library(plugin::AppBridge& bridge, const std::shared_ptr<LibraryService>& library) {
    using File = std::shared_ptr<RangeReader>;
    bridge.library = [library](const LibraryQuery& query) { return library->query(query); };
    bridge.watch_info = [library](const std::string& path) {
        const auto entry = library->get_watch_entry(path);
        return entry ? plugin::WatchInfo{entry->duration_sec, entry->position_sec, entry->watched} : plugin::WatchInfo{};
    };
    bridge.open_media = [library](const std::string& path) -> plugin::Result<File> {
        auto file = library->open_range(path);
        if (file) return File(std::move(*file));
        switch (file.error()) {
            case OpenRangeError::NotAFile: return plugin::fail(plugin::ErrorCode::Unavailable, "This video isn't a single file.");
            case OpenRangeError::Metered:
                return plugin::fail(plugin::ErrorCode::NotNow, "Remote videos aren't read on metered networks, or while thumbnails of them are turned off.");
            case OpenRangeError::Unavailable: break;
        }
        return plugin::fail(plugin::ErrorCode::Unavailable, "The video can't be read.");
    };
}

void bridge_playlists(plugin::AppBridge& bridge, const std::shared_ptr<const PlaylistStore>& store) {
    bridge.playlists = [store] {
        std::vector<plugin::PlaylistInfo> out;
        for (PlaylistSummary& p : store->list_by_changed()) out.push_back({std::move(p.id), std::move(p.name), p.count});
        return out;
    };
}

plugin::BrowserSignIn browser_sign_in(const ConfigStore& config) {
    const BrowserSignInConfig& c = config.config().browser_sign_in;
    plugin::BrowserSignIn b;
    if (c.browser == SignInBrowser::None) return b;
    const bool firefox = c.browser == SignInBrowser::OtherFirefox;
    const bool other = firefox || c.browser == SignInBrowser::OtherChromium;
    b.browser = other ? (firefox ? "firefox" : "chromium") : std::string(enum_name(c.browser));
    b.name = other ? "your browser" : format_field_value(config.config(), find_config_field("browser_sign_in", "browser").value());
    b.profile = c.profile;
    b.needs_profile = other;
    return b;
}

void use_profile(plugin::HostOptions& options, const platform::AppDirs& dirs, const ConfigStore& config) {
    options.config_dir = config.path().parent_path();
    options.state_dir = dirs.state;
    options.cache_dir = dirs.cache;
    options.data_dir = dirs.data;
    options.enabled = config.plugin_switches();
    options.settings = config.plugin_values();
    options.check_updates = config.config().plugins.check_updates;
    options.browser = browser_sign_in(config);
}

void bridge_queue(plugin::AppBridge& bridge, std::shared_ptr<PlaybackQueue> queue, PluginActions actions,
                  std::function<void(std::function<void()>)> post) {
    using plugin::ErrorCode;
    using Answer = plugin::AppBridge::Answer;
    const auto act = std::make_shared<const PluginActions>(std::move(actions));

    bridge.stop = [post, act] { post([act] { act->stop(); }); };
    bridge.step = [post, act](int by, Answer answer) {
        post([act, by, answer = std::move(answer)] {
            if (act->step(by)) return answer({});
            answer(plugin::fail(ErrorCode::NotNow, by > 0 ? "There is no next video in the queue." : "There is no previous video in the queue."));
        });
    };
    bridge.open = [post, act](std::string path, std::string title) {
        post([act, path = std::move(path), title = std::move(title)] { act->open(path, title); });
    };
    bridge.queue = [post, queue](std::function<void(plugin::QueueView)> answer) {
        post([queue, answer = std::move(answer)] {
            plugin::QueueView view;
            view.entries.reserve(queue->size());
            for (const QueueItem& item : queue->items()) view.entries.push_back({item.path, item.title});
            if (!queue->empty()) view.current = queue->position();
            answer(std::move(view));
        });
    };
    bridge.queue_add = [post, queue, act](std::string path, std::string title, bool next, Answer answer) {
        post([queue, act, next, answer = std::move(answer), item = QueueItem{std::move(path), std::move(title)}] {
            // Nothing to follow: it plays, as "Play next" on a card does.
            if (queue->empty()) {
                act->open(item.path, item.title);
                return answer({});
            }
            if (!(next ? queue->insert_next(item) : queue->append(item))) {
                return answer(plugin::fail(ErrorCode::NotNow, "The queue is full."));
            }
            act->queue_edited();
            answer({});
        });
    };
    bridge.queue_remove = [post, queue, act](std::size_t index, std::string path, Answer answer) {
        post([queue, act, index, answer = std::move(answer), path = std::move(path)] {
            const auto items = queue->items();
            if (index >= items.size() || items[index].path != path) {
                return answer(plugin::fail(ErrorCode::Stale, "The queue has changed."));
            }
            if (!queue->remove_at(index)) {
                return answer(plugin::fail(ErrorCode::NotNow, "The current entry can't be removed."));
            }
            act->queue_edited();
            answer({});
        });
    };
    // The current entry stays, as the user can't remove it either.
    bridge.queue_clear = [post, queue, act](Answer answer) {
        post([queue, act, answer = std::move(answer)] {
            queue->keep_current();
            act->queue_edited();
            answer({});
        });
    };
    bridge.queue_play = [post, queue, act](std::optional<std::size_t> index, std::string path, Answer answer) {
        post([queue, act, index, answer = std::move(answer), path = std::move(path)] {
            const auto items = queue->items();
            if (index && (*index >= items.size() || items[*index].path != path)) {
                return answer(plugin::fail(ErrorCode::Stale, "The queue has changed."));
            }
            if (queue->empty()) return answer(plugin::fail(ErrorCode::NotNow, "Nothing is open."));
            const bool moves = index && *index != queue->position();
            if (moves) (void)queue->jump_to(*index);
            const std::string target = queue->current()->path;
            moves ? act->play_entry(target) : act->show(target);
            act->queue_edited();
            answer({});
        });
    };
    bridge.play_playlist = [post, queue, act](plugin::PlaylistInfo playlist, std::vector<plugin::QueueEntry> entries, std::size_t start, Answer answer) {
        post([queue, act, start, answer = std::move(answer), playlist = std::move(playlist), entries = std::move(entries)] {
            std::vector<QueueItem> items;
            items.reserve(entries.size());
            for (const plugin::QueueEntry& e : entries) items.push_back({e.path, e.title});
            queue->replace({QueueSourceKind::Playlist, playlist.id, playlist.name}, std::move(items), start);
            if (queue->empty()) return answer(plugin::fail(ErrorCode::NotFound, "Nothing in this playlist can be played."));
            const std::string target = queue->current()->path;
            act->show(target);
            act->queue_edited();
            answer({});
        });
    };
}

} // namespace mpvx::app
