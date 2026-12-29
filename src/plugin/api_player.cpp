// The player and the queue (docs/plugin-system-spec.md §5.6; limits in §26, E-22 to E-35).
#include "plugin/api.hpp"
#include "sdk/wire/codec.hpp"
#include "sdk/wire/library.hpp"
#include "sdk/wire/player.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <string>
#include <string_view>
#include <utility>

namespace mpvx::plugin {

namespace {

constexpr double kMinSpeed = 0.25;  // PlaybackConfig::speed
constexpr double kMaxSpeed = 4.0;

const Json kDone = "null";

// Decodes the parameters, runs `fn` and replies: with what it returns, or null for Result<void>.
template <class Params, class F>
void answer(Call& call, F&& fn) {
    const auto p = wire::decode<Params>(call.params);
    if (!p) return call.reply(std::unexpected(p.error()));
    auto r = std::forward<F>(fn)(*p);
    if (!r) return call.reply(std::unexpected(std::move(r).error()));
    if constexpr (std::is_void_v<typename decltype(r)::value_type>) {
        call.reply(kDone);
    } else {
        call.reply(std::move(*r));
    }
}
template <class F>
void command(ApiContext& c, Call& call, F&& fn) {
    answer<wire::LoadParams>(call, [&](const wire::LoadParams& p) {
        auto r = check_open(c, p.load);
        if (r) std::forward<F>(fn)();
        return r;
    });
}

[[nodiscard]] AppBridge::Answer answer_on_loop(ApiContext& c, Call& call) {
    return [reply = std::move(call.reply), post = c.post](Result<void> r) {
        post([reply, r = std::move(r)] { r ? reply(kDone) : reply(std::unexpected(r.error())); });
    };
}

// The commands that also work when nothing is open, because stop() keeps the queue. With `load`
// they are about an open file.
template <class F>
void queue_command(ApiContext& c, Call& call, F&& fn) {
    const auto p = wire::decode<wire::LoadParams>(call.params);
    if (!p) return call.reply(std::unexpected(p.error()));
    const auto open = check_open(c, p->load);
    if (p->load && !open) return call.reply(std::unexpected(open.error()));
    std::forward<F>(fn)(open.has_value());
}

void play(ApiContext& c, Call call) {
    queue_command(c, call, [&](bool open) {
        if (!open) return c.app.queue_play({}, {}, answer_on_loop(c, call));
        c.app.set_paused(false);
        call.reply(kDone);
    });
}
void pause(ApiContext& c, Call call) {
    command(c, call, [&] { c.app.set_paused(true); });
}
void stop(ApiContext& c, Call call) {
    command(c, call, [&] { c.app.stop(); });
}
void next(ApiContext& c, Call call) {
    queue_command(c, call, [&](bool) { c.app.step(1, answer_on_loop(c, call)); });
}
void previous(ApiContext& c, Call call) {
    queue_command(c, call, [&](bool) { c.app.step(-1, answer_on_loop(c, call)); });
}

void seek(ApiContext& c, Call call) {
    answer<wire::SeekParams>(call, [&](const wire::SeekParams& p) -> Result<void> {
        if (p.to.has_value() == p.by.has_value()) return fail(ErrorCode::InvalidParams, "Exactly one of \"to\" and \"by\" is needed.");
        if (const auto r = check_open(c, p.load); !r) return std::unexpected(r.error());
        const MediaState& s = c.watch.state();
        double to = std::max(0.0, p.to ? *p.to : s.position + *p.by);
        if (s.duration > 0) to = std::min(to, s.duration);
        c.app.seek(to, p.exact.value_or(false));
        return {};
    });
}

void set_volume(ApiContext& c, Call call) {
    answer<wire::SetVolumeParams>(call, [&](const wire::SetVolumeParams& p) -> Result<void> {
        if (p.volume < 0) return fail(ErrorCode::InvalidParams, "The volume can't be below 0.");
        if (const auto r = check_open(c, {}); !r) return std::unexpected(r.error());
        c.app.set_volume(std::min(p.volume, c.watch.state().volume_max));
        return {};
    });
}

void set_mute(ApiContext& c, Call call) {
    answer<wire::SetMuteParams>(call, [&](const wire::SetMuteParams& p) {
        auto r = check_open(c, {});
        if (r) c.app.set_muted(p.muted);
        return r;
    });
}

void set_speed(ApiContext& c, Call call) {
    answer<wire::SetSpeedParams>(call, [&](const wire::SetSpeedParams& p) -> Result<void> {
        if (p.speed < kMinSpeed || p.speed > kMaxSpeed) return fail(ErrorCode::InvalidParams, std::format("The speed can be {} to {}.", kMinSpeed, kMaxSpeed));
        if (const auto r = check_open(c, {}); !r) return std::unexpected(r.error());
        c.app.set_speed(p.speed);
        return {};
    });
}

constexpr std::array<std::pair<std::string_view, LoopMode>, 3> kLoopModes{{{"off", LoopMode::Off}, {"video", LoopMode::File}, {"queue", LoopMode::Playlist}}};

// Also when nothing is open: the mode is the player's, not the file's.
void set_loop(ApiContext& c, Call call) {
    answer<wire::SetLoopParams>(call, [&](const wire::SetLoopParams& p) -> Result<void> {
        const auto mode = std::ranges::find(kLoopModes, std::string_view(p.mode), &std::pair<std::string_view, LoopMode>::first);
        if (mode == kLoopModes.end()) return fail(ErrorCode::InvalidParams, "\"mode\" is off, video or queue.");
        c.app.set_loop(mode->second);
        return {};
    });
}

void set_fullscreen(ApiContext& c, Call call) {
    const auto p = wire::decode<wire::SetFullscreenParams>(call.params);
    if (!p) return call.reply(std::unexpected(p.error()));
    c.app.set_fullscreen(p->fullscreen, answer_on_loop(c, call));
}

void set_track(ApiContext& c, Call call) {
    answer<wire::SetTrackParams>(call, [&](const wire::SetTrackParams& p) -> Result<void> {
        if (p.kind != "video" && p.kind != "audio" && p.kind != "subtitle") return fail(ErrorCode::InvalidParams, "\"kind\" is video, audio or subtitle.");
        if (const auto r = check_open(c, p.load); !r) return std::unexpected(r.error());
        const std::string_view type = p.kind == "subtitle" ? std::string_view("sub") : std::string_view(p.kind);
        const auto is_it = [&](const MediaTrack& t) { return t.type == type && t.id == *p.id; };
        if (p.id && !std::ranges::any_of(c.watch.state().tracks, is_it)) return fail(ErrorCode::NotFound, std::format("There is no {} track {}.", p.kind, *p.id));
        c.app.set_track(type, p.id);
        return {};
    });
}

void status(ApiContext& c, Call call) {
    c.refresh_player();
    const auto now = std::chrono::steady_clock::now();
    const auto value = [&](PlayerEvent e) {
        auto out = c.watch.current(e, now);
        if (!out) return Json("null");
        return call.may(Permission::PlayerPaths) && !out->params_with_path.empty() ? out->params_with_path : out->params;
    };
    const auto loop = std::ranges::find(kLoopModes, c.app.loop(), &std::pair<std::string_view, LoopMode>::second);
    call.reply(wire::encode(wire::PlayerStatus{{value(PlayerEvent::File)}, {value(PlayerEvent::Clock)}, {value(PlayerEvent::Chapter)},
                                               {value(PlayerEvent::Tracks)}, {value(PlayerEvent::Volume)}, std::string(loop->first)}));
}

void chapters(ApiContext& c, Call call) {
    answer<wire::LoadParams>(call, [&](const wire::LoadParams& p) -> Result<Json> {
        if (const auto r = check_open(c, p.load); !r) return std::unexpected(r.error());
        const MediaState& s = c.watch.state();
        const auto known = [](double v) { return std::isfinite(v) ? v : 0.0; };
        wire::ChaptersResult out{c.watch.load(), {}};
        for (std::size_t i = 0; i < s.chapters.size(); ++i) {
            const Chapter& chapter = s.chapters[i];
            wire::Chapter w{chapter.named ? chapter.title : std::string(), known(chapter.time), {}};
            if (i + 1 < s.chapters.size()) {
                w.end = known(s.chapters[i + 1].time);
            } else if (known(s.duration) > 0) {
                w.end = s.duration;
            }
            out.chapters.push_back(std::move(w));
        }
        return wire::encode(out);
    });
}

void open(ApiContext& c, Call call) {
    answer<wire::OpenParams>(call, [&](const wire::OpenParams& p) -> Result<void> {
        if (p.item.has_value() == p.uri.has_value()) return fail(ErrorCode::InvalidParams, "Exactly one of \"item\" and \"uri\" is needed.");
        if (p.uri) {
            if (!call.may(Permission::PlayerOpenUri)) return permission_denied(Permission::PlayerOpenUri);
            if (!can_be_opened(*p.uri)) return fail(ErrorCode::InvalidParams, "\"uri\" is an absolute path, or an http(s) address.");
            c.app.open(*p.uri, {});
            return {};
        }
        const auto item = c.items.find(*p.item);
        if (!item || item->folder) return fail(ErrorCode::NotFound, "There is no such video.");
        c.app.open(item->path, item->title);
        return {};
    });
}

void ytdl(ApiContext& c, Call call) {
    answer<wire::LoadParams>(call, [&](const wire::LoadParams& p) -> Result<Json> {
        if (auto r = check_open(c, p.load); !r) return std::unexpected(r.error());
        const YtdlData data = c.app.ytdl();
        if (data.json.empty()) return fail(ErrorCode::NotFound, "yt-dlp didn't open this file.");
        wire::YtdlInfo info;
        if (sdk::json::read_into<sdk::json::kStrictRead>(info, data.json)) return fail(ErrorCode::Internal, "yt-dlp's data can't be read.");
        return wire::encode(wire::YtdlResult{c.watch.load(), info.webpage_url.value_or(""), data.format, {data.json}});
    });
}

// --- Queue ------------------------------------------------------------------------------------

// Looks files up, so on T10.
[[nodiscard]] wire::Item describe(ApiContext& c, const QueueEntry& e) {
    const WatchInfo info = c.app.watch_info(e.path);
    wire::Item item;
    item.item = c.items.id_for({e.path, e.title});
    item.title = title_without_address(e.path, e.title);
    item.kind = "video";
    if (info.duration > 0) item.duration = info.duration;
    if (info.position > 0) item.position = info.position;
    item.watched = info.watched;
    return item;
}

void queue_get(ApiContext& c, Call call) {
    c.app.queue([&c, reply = std::move(call.reply), work = c.work, post = c.post](QueueView view) {
        work([&c, reply, post, view = std::move(view)] {
            wire::QueueResult r;
            for (const QueueEntry& e : view.entries) r.items.push_back(describe(c, e));
            if (view.current) r.current = static_cast<int>(*view.current);
            post([reply, json = wire::encode(r)] { reply(json); });
        });
    });
}

void queue_add(ApiContext& c, Call call) {
    const auto p = wire::decode<wire::QueueAddParams>(call.params);
    if (!p) return call.reply(std::unexpected(p.error()));
    auto item = c.items.find(p->item);
    if (!item || item->folder) return call.reply(fail(ErrorCode::NotFound, "There is no such video."));
    c.app.queue_add(std::move(item->path), std::move(item->title), p->next.value_or(false), answer_on_loop(c, call));
}

// Calls `fn` with the entry that a request names.
template <class F>
void with_entry(ApiContext& c, Call& call, F&& fn) {
    const auto p = wire::decode<wire::QueueRemoveParams>(call.params);
    if (!p) return call.reply(std::unexpected(p.error()));
    if (p->index < 0) return call.reply(fail(ErrorCode::InvalidParams, "\"index\" starts at 0."));
    auto item = c.items.find(p->item);
    if (!item) return call.reply(fail(ErrorCode::Stale, "The queue has changed."));
    std::forward<F>(fn)(static_cast<std::size_t>(p->index), std::move(item->path));
}

void queue_remove(ApiContext& c, Call call) {
    with_entry(c, call, [&](std::size_t index, std::string path) { c.app.queue_remove(index, std::move(path), answer_on_loop(c, call)); });
}

void queue_play(ApiContext& c, Call call) {
    with_entry(c, call, [&](std::size_t index, std::string path) { c.app.queue_play(index, std::move(path), answer_on_loop(c, call)); });
}

void queue_clear(ApiContext& c, Call call) { c.app.queue_clear(answer_on_loop(c, call)); }

} // namespace

Result<void> check_open(ApiContext& c, std::optional<std::uint64_t> load) {
    c.refresh_player();
    const std::uint64_t open = c.watch.load();
    Result<void> r;
    if (load && *load != open) {
        r = fail(ErrorCode::Stale, std::format("File {} is no longer open.", *load));
    } else if (open == 0) {
        r = fail(ErrorCode::NotNow, "Nothing is open.");
    }
    return r;
}

bool can_be_opened(std::string_view uri) noexcept {
    return uri.starts_with('/') || uri.starts_with("https://") || uri.starts_with("http://") || is_remote_uri(uri);
}

std::span<const Method> player_methods() {
    using enum Permission;
    static const std::array methods{
        Method{"player.play", {PlayerControl}, play},
        Method{"player.pause", {PlayerControl}, pause},
        Method{"player.stop", {PlayerControl}, stop},
        Method{"player.next", {PlayerControl}, next},
        Method{"player.previous", {PlayerControl}, previous},
        Method{"player.seek", {PlayerControl}, seek},
        Method{"player.set_volume", {PlayerControl}, set_volume},
        Method{"player.set_mute", {PlayerControl}, set_mute},
        Method{"player.set_speed", {PlayerControl}, set_speed},
        Method{"player.set_loop", {PlayerControl}, set_loop},
        Method{"player.set_fullscreen", {PlayerControl}, set_fullscreen},
        Method{"player.set_track", {PlayerControl}, set_track},
        Method{"player.status", {PlayerObserve}, status},
        Method{"player.chapters", {PlayerObserve}, chapters},
        Method{"player.open", {PlayerControl}, open},
        Method{"player.ytdl", {PlayerYtdl}, ytdl},
        Method{"queue.get", {LibraryRead}, queue_get},
        Method{"queue.add", {LibraryRead, PlayerControl}, queue_add},
        Method{"queue.remove", {LibraryRead, PlayerControl}, queue_remove},
        Method{"queue.clear", {LibraryRead, PlayerControl}, queue_clear},
        Method{"queue.play", {LibraryRead, PlayerControl}, queue_play},
    };
    return methods;
}

} // namespace mpvx::plugin
