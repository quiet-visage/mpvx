#include "plugin/player_watch.hpp"

#include "sdk/channel.hpp"
#include "sdk/wire/codec.hpp"
#include "sdk/wire/player.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>

namespace mpvx::plugin {

namespace {

constexpr std::array<std::pair<PlayerEvent, std::string_view>, std::size(kPlayerEvents)> kNames{{
    {PlayerEvent::File, "player.file"},
    {PlayerEvent::Clock, "player.clock"},
    {PlayerEvent::Chapter, "player.chapter"},
    {PlayerEvent::Tracks, "player.tracks"},
    {PlayerEvent::Volume, "player.volume"},
    {PlayerEvent::Ended, "player.ended"},
}};

[[nodiscard]] bool same(double a, double b) noexcept { return std::abs(a - b) < 1e-9; }

[[nodiscard]] bool same_track(const MediaTrack& a, const MediaTrack& b) {
    return a.id == b.id && a.type == b.type && a.title == b.title && a.lang == b.lang && a.codec == b.codec &&
           a.selected == b.selected && a.external == b.external;
}

// The same for a track from a web address. mpv doesn't say where a track is from.
[[nodiscard]] std::string track_title(const MediaTrack& t) {
    if (!t.external) return t.title;
    return t.title.contains("://") ? std::string() : t.title.substr(0, t.title.find('?'));
}

// The chapter that is playing, or null.
[[nodiscard]] const Chapter* playing_chapter(const MediaState& s) noexcept {
    if (s.chapter < 0 || static_cast<std::size_t>(s.chapter) >= s.chapters.size()) return nullptr;
    return &s.chapters[static_cast<std::size_t>(s.chapter)];
}
[[nodiscard]] std::optional<double> chapter_end(const MediaState& s) noexcept {
    const std::size_t next = static_cast<std::size_t>(s.chapter) + 1;
    if (next < s.chapters.size()) return s.chapters[next].time;
    if (s.duration > 0) return s.duration;
    return std::nullopt;
}
[[nodiscard]] bool same_chapter(const MediaState& a, const MediaState& b) noexcept {
    const Chapter* x = playing_chapter(a);
    const Chapter* y = playing_chapter(b);
    if (!x || !y) return !x && !y;
    return a.chapter == b.chapter && x->named == y->named && x->title == y->title && same(x->time, y->time) &&
           same(chapter_end(a).value_or(-1), chapter_end(b).value_or(-1));
}

[[nodiscard]] std::string_view reason_name(MediaEnd e) noexcept {
    switch (e) {
        case MediaEnd::Eof: return "eof";
        case MediaEnd::Stopped: return "stopped";
        case MediaEnd::Replaced: return "replaced";
        case MediaEnd::Error: return "error";
    }
    return "stopped";
}

// JSON has no infinity or NaN.
[[nodiscard]] double finite(double v, double otherwise = 0) noexcept { return std::isfinite(v) ? v : otherwise; }

} // namespace

std::string title_without_address(std::string_view path, const std::string& title) {
    if (!path.contains("://")) return title;
    std::string plain;
    const auto digit = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
    for (std::size_t i = 0; i < path.size(); ++i) {
        const int high = path[i] == '%' && i + 2 < path.size() ? digit(path[i + 1]) : -1;
        const int low = high < 0 ? -1 : digit(path[i + 2]);
        plain += low < 0 ? path[i] : static_cast<char>(high * 16 + low);
        if (low >= 0) i += 2;
    }
    return path.ends_with(title) || plain.ends_with(title) || to_valid_utf8(plain).ends_with(title) ? std::string() : title;
}

std::string_view event_name(PlayerEvent e) noexcept { return kNames[static_cast<std::size_t>(e)].second; }

std::optional<PlayerEvent> player_event_from(std::string_view name) noexcept {
    const auto* it = std::ranges::find(kNames, name, &decltype(kNames)::value_type::second);
    return it == kNames.end() ? std::nullopt : std::optional(it->first);
}

PlayerWatch::Out PlayerWatch::ended(MediaEnd reason) const {
    return {PlayerEvent::Ended, wire::encode(wire::PlayerEnded{load_, std::string(reason_name(reason))}), {}};
}

std::vector<PlayerWatch::Out> PlayerWatch::update(MediaState next, Time now) {
    std::vector<Out> out;
    const bool was_open = state_.load != 0;
    const bool open = next.load != 0;
    const bool new_file = open && (!was_open || next.load != state_.load || next.path != state_.path);

    if (const auto ends = next.ends - state_.ends; !end_sent_ && (ends > 0 || new_file || !open)) {
        // More than one: other files went by in between, and the reason is theirs.
        out.push_back(ended(ends == 1 ? next.ended : MediaEnd::Replaced));
        end_sent_ = true;
    }

    const MediaState before = std::exchange(state_, std::move(next));
    const MediaState& s = state_;
    if (new_file) {
        ++load_;
        end_sent_ = false;
    }
    const auto send = [&](PlayerEvent e) {
        if (auto o = current(e, now)) out.push_back(std::move(*o));
    };
    if (new_file || open != was_open || s.title != before.title || !same(s.duration, before.duration)) send(PlayerEvent::File);
    if (open) {
        if (new_file || !std::ranges::equal(s.tracks, before.tracks, same_track)) send(PlayerEvent::Tracks);
        if (new_file || !same_chapter(s, before)) send(PlayerEvent::Chapter);
        if (new_file || s.paused != before.paused || s.buffering != before.buffering || !same(s.speed, before.speed) ||
            s.seeks != before.seeks) {
            send(PlayerEvent::Clock);
        }
    }
    if (!same(s.volume, before.volume) || s.muted != before.muted) send(PlayerEvent::Volume);
    return out;
}

std::vector<PlayerWatch::Out> PlayerWatch::clock(Time now) const {
    std::vector<Out> out;
    if (auto o = current(PlayerEvent::Clock, now)) out.push_back(std::move(*o));
    return out;
}

std::optional<PlayerWatch::Out> PlayerWatch::current(PlayerEvent e, Time now) const {
    const MediaState& s = state_;
    const bool open = s.load != 0;
    std::optional<Out> out;
    switch (e) {
        case PlayerEvent::File: {
            if (!open) {
                out = Out{e, wire::encode_with_nulls(wire::NoFile{}), {}};
                break;
            }
            const std::optional<double> duration = s.duration > 0 && std::isfinite(s.duration) ? std::optional(s.duration) : std::nullopt;
            const bool remote = s.path.contains("://");
            out = Out{e, wire::encode_with_nulls(wire::PlayerFile{load_, title_without_address(s.path, s.title), duration, remote}),
                      wire::encode_with_nulls(wire::PlayerFileWithPath{load_, s.title, duration, remote, s.path})};
            break;
        }
        case PlayerEvent::Clock:
            if (open) {
                const auto at = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
                out = Out{e, wire::encode(wire::PlayerClock{load_, finite(s.position), finite(s.speed, 1), s.paused, s.buffering, at}), {}};
            }
            break;
        case PlayerEvent::Chapter:
            if (const Chapter* c = open ? playing_chapter(s) : nullptr) {
                out = Out{e, wire::encode_with_nulls(wire::PlayerChapter{load_, s.chapter, c->named ? c->title : std::string(), finite(c->time), chapter_end(s)}), {}};
            }
            break;
        case PlayerEvent::Tracks:
            if (open) {
                wire::PlayerTracks t{load_, {}};
                for (const MediaTrack& m : s.tracks) {
                    t.tracks.push_back({m.id, m.type == "sub" ? "subtitle" : m.type, track_title(m), m.lang, m.codec, m.selected, m.external});
                }
                out = Out{e, wire::encode(t), {}};
            }
            break;
        case PlayerEvent::Volume: out = Out{e, wire::encode(wire::PlayerVolume{finite(s.volume, 100), s.muted}), {}}; break;
        case PlayerEvent::Ended: break;
    }
    return out;
}

} // namespace mpvx::plugin
