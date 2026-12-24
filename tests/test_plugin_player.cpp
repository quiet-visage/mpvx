// Player events and the queue in front of a plugin (docs/plugin-system-spec.md §5.4–§5.6).
#include "plugin/outbox.hpp"
#include "plugin/player_watch.hpp"
#include "sdk/json.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <format>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

using namespace mpvx;
using namespace mpvx::plugin;
using namespace std::chrono_literals;

namespace {

const PlayerWatch::Time t0{std::chrono::milliseconds(5'000'000)};

MediaState episode(std::uint64_t load) {
    MediaState s;
    s.load = load;
    s.path = "/v/e" + std::to_string(load) + ".mkv";
    s.title = "Episode " + std::to_string(load);
    s.duration = 1440;
    s.seeks = load;
    s.chapters = {{0, "Opening", 0.0, true}, {1, "Chapter 2", 90.0, false}};
    s.chapter = 0;
    s.tracks = {{1, "video", "", "", "h264", true, false}, {1, "sub", "Full", "en", "ass", false, true}};
    return s;
}

std::string kinds(const std::vector<PlayerWatch::Out>& v) {
    std::string out;
    for (const auto& o : v) out += (out.empty() ? "" : " ") + std::string(event_name(o.event).substr(7));
    return out;
}
const PlayerWatch::Out& of(const std::vector<PlayerWatch::Out>& v, PlayerEvent e) {
    for (const auto& o : v) {
        if (o.event == e) return o;
    }
    FAIL("no " << event_name(e) << " in: " << kinds(v));
    throw 0;
}

} // namespace

TEST_CASE("Player events: a file from start to end", "[plugin][player]") {
    PlayerWatch w;
    REQUIRE(w.load() == 0);
    REQUIRE(w.update({}, t0).empty());

    auto out = w.update(episode(4), t0);
    REQUIRE(kinds(out) == "file tracks chapter clock");
    REQUIRE(w.load() == 1);  // counted from 1, whatever the player counts
    REQUIRE(of(out, PlayerEvent::File).params == R"({"load":1,"title":"Episode 4","duration":1440,"remote":false})");
    REQUIRE(of(out, PlayerEvent::File).params_with_path == R"({"load":1,"title":"Episode 4","duration":1440,"remote":false,"uri":"/v/e4.mkv"})");
    REQUIRE(of(out, PlayerEvent::Chapter).params == R"({"load":1,"index":0,"title":"Opening","start":0,"end":90})");
    REQUIRE(of(out, PlayerEvent::Clock).params == R"({"load":1,"position":0,"speed":1,"paused":false,"buffering":false,"at_ms":5000000})");
    REQUIRE(of(out, PlayerEvent::Tracks).params ==
            R"({"load":1,"tracks":[{"id":1,"kind":"video","title":"","language":"","codec":"h264","selected":true,"external":false},)"
            R"({"id":1,"kind":"subtitle","title":"Full","language":"en","codec":"ass","selected":false,"external":true}]})");

    // The position alone is no news.
    MediaState s = episode(4);
    s.position = 12;
    REQUIRE(w.update(s, t0 + 12s).empty());
    REQUIRE(kinds(w.clock(t0 + 12s)) == "clock");
    s.paused = true;
    REQUIRE(kinds(w.update(s, t0 + 12s)) == "clock");
    ++s.seeks;
    REQUIRE(kinds(w.update(s, t0 + 13s)) == "clock");
    s.position = 95;
    s.chapter = 1;
    out = w.update(s, t0 + 14s);
    // A chapter without a name has an empty title, not mpvx's own "Chapter 2"; the last one ends with the file.
    REQUIRE(of(out, PlayerEvent::Chapter).params == R"({"load":1,"index":1,"title":"","start":90,"end":1440})");
    s.volume = 50;
    REQUIRE(kinds(w.update(s, t0 + 14s)) == "volume");
    s.tracks[1].selected = true;
    REQUIRE(kinds(w.update(s, t0 + 14s)) == "tracks");

    // The end is told once, although keep-open leaves the file open until the next one.
    s.ends = 1;
    s.ended = MediaEnd::Eof;
    out = w.update(s, t0 + 20s);
    REQUIRE(kinds(out) == "ended");
    REQUIRE(out[0].params == R"({"load":1,"reason":"eof"})");
    MediaState none;
    none.volume = 50;
    none.ends = 1;
    none.ended = MediaEnd::Eof;
    out = w.update(none, t0 + 30s);
    REQUIRE(kinds(out) == "file");
    REQUIRE(out[0].params == R"({"load":null})");
    REQUIRE(w.load() == 0);
    REQUIRE(w.clock(t0 + 31s).empty());
}

TEST_CASE("Player events: from one file to the next", "[plugin][player]") {
    PlayerWatch w;
    (void)w.update(episode(1), t0);
    MediaState next = episode(2);
    next.ends = 1;
    next.ended = MediaEnd::Replaced;
    auto out = w.update(next, t0);
    REQUIRE(kinds(out) == "ended file tracks chapter clock");  // also what is the same as before
    REQUIRE(out[0].params == R"({"load":1,"reason":"replaced"})");
    REQUIRE(w.load() == 2);

    // Two files went by before mpvx looked again.
    next = episode(5);
    next.ends = 3;
    next.ended = MediaEnd::Error;
    out = w.update(next, t0);
    REQUIRE(out[0].params == R"({"load":2,"reason":"replaced"})");
    REQUIRE(w.load() == 3);

    // mpv moved to the next entry of an address that is a playlist by itself.
    MediaState entry = next;
    entry.path = "https://x/2";
    entry.ends = 4;
    entry.ended = MediaEnd::Eof;
    out = w.update(entry, t0);
    REQUIRE(kinds(out) == "ended file tracks chapter clock");
    REQUIRE(out[0].params == R"({"load":3,"reason":"eof"})");
    REQUIRE(w.load() == 4);

    MediaState stopped;
    stopped.ends = 5;
    out = w.update(stopped, t0);
    REQUIRE(kinds(out) == "ended file");
    REQUIRE(out[0].params == R"({"load":4,"reason":"stopped"})");
    REQUIRE(w.update(stopped, t0).empty());
}

TEST_CASE("Player events: values that exist right now", "[plugin][player]") {
    // §5.4: a plugin that starts in the middle gets these and nothing else.
    PlayerWatch w;
    const auto now = [&] {
        std::string out;
        for (const PlayerEvent e : kPlayerEvents) {
            REQUIRE(player_event_from(event_name(e)) == e);
            if (w.current(e, t0)) out += std::string(event_name(e).substr(7)) + " ";
        }
        return out;
    };
    REQUIRE(now() == "file volume ");
    MediaState s = episode(1);
    s.chapter = -1;
    (void)w.update(s, t0);
    REQUIRE(now() == "file clock tracks volume ");  // before the first chapter
    s.chapter = 1;
    (void)w.update(s, t0);
    REQUIRE(now() == "file clock chapter tracks volume ");
    s.chapter = 7;  // the list isn't there yet
    (void)w.update(s, t0);
    REQUIRE(now() == "file clock tracks volume ");
    REQUIRE_FALSE(player_event_from("player.play"));

    // A live stream, and numbers JSON can't hold.
    MediaState live = episode(2);
    live.duration = 0;
    live.chapter = 1;
    live.path = "https://x/y";
    live.position = std::numeric_limits<double>::quiet_NaN();
    const auto out = w.update(live, t0);
    REQUIRE(of(out, PlayerEvent::File).params == R"({"load":2,"title":"Episode 2","duration":null,"remote":true})");
    REQUIRE(of(out, PlayerEvent::Chapter).params.ends_with(R"("end":null})"));
    REQUIRE(of(out, PlayerEvent::Clock).params.contains(R"("position":0,)"));
}

TEST_CASE("Player events: a title that is only a part of the address", "[plugin][player]") {
    // mpv makes one from the address of a video that has none. Only plugins that may see addresses get it.
    PlayerWatch w;
    std::uint64_t load = 0;
    const auto hidden = [&](std::string path, std::string title) {
        MediaState s = episode(++load);
        s.path = std::move(path);
        s.title = std::move(title);
        const auto out = w.update(s, t0);
        REQUIRE(of(out, PlayerEvent::File).params_with_path.contains(std::format(R"("title":"{}")", s.title)));
        const std::string& params = of(out, PlayerEvent::File).params;
        REQUIRE(params.contains(R"("title":"")") != params.contains(std::format(R"("title":"{}")", s.title)));
        return params.contains(R"("title":"")");
    };
    REQUIRE(hidden("https://host/a%20film.mkv?token=SECRET", "a film.mkv?token=SECRET"));
    REQUIRE(hidden("https://host/100%.mkv", "100%.mkv"));
    REQUIRE(hidden("http://me:PASSWORD@host/", "http://me:PASSWORD@host/"));
    REQUIRE_FALSE(hidden("https://host/watch?v=1", "A Film"));
    REQUIRE_FALSE(hidden("https://host/film/watch", "film"));  // the page's own title
    REQUIRE_FALSE(hidden("/videos/A Film.mkv", "A Film.mkv"));
}

TEST_CASE("Outbox: order, partial writes and replaced events", "[plugin][outbox]") {
    Outbox o;
    REQUIRE(o.empty());
    REQUIRE(o.front().empty());
    REQUIRE(o.push("one\n", t0));
    o.push_state("clock", "clock1\n", t0);
    o.push_state("file", "file1\n", t0);
    o.push_reply("reply\n", true, t0);
    o.push_state("clock", "clock2\n", t0);  // behind the file it belongs to
    const auto take = [&] {
        std::string s(o.front());
        o.written(s.size(), t0);
        return s;
    };
    o.written(2, t0);
    REQUIRE(o.front() == "e\n");
    REQUIRE(take() == "e\n");
    REQUIRE(take() == "file1\n");
    REQUIRE(take() == "reply\n");
    o.written(3, t0);
    o.push_state("clock", "clock3\n", t0);  // the front one is on its way already
    REQUIRE(take() == "ck2\n");
    REQUIRE(take() == "clock3\n");
    REQUIRE(o.empty());
}

TEST_CASE("Outbox: a plugin that doesn't read", "[plugin][outbox]") {
    Outbox o;
    const std::string half(kMaxOutbox / 2, 'x');
    REQUIRE(o.push(std::string(3 * kMaxOutbox, 'y'), t0));  // alone, any size
    REQUIRE(o.full());
    REQUIRE(o.full_since() == t0);
    o.written(3 * kMaxOutbox, t0 + 1s);
    REQUIRE_FALSE(o.full());
    REQUIRE_FALSE(o.full_since());

    REQUIRE(o.push(half, t0));
    REQUIRE(o.push("little\n", t0));
    REQUIRE_FALSE(o.full());
    REQUIRE_FALSE(o.push(half, t0 + 2s));  // refused: from here on it counts as full
    REQUIRE(o.full_since() == t0 + 2s);
    REQUIRE_FALSE(o.push(half, t0 + 3s));
    REQUIRE(o.full_since() == t0 + 2s);
    // Replies and events are never lost.
    o.push_reply("reply\n", true, t0 + 3s);
    for (int i = 0; i < 10'000; ++i) o.push_state("clock", "clock\n", t0 + 3s);
    o.written(half.size() - 1, t0 + 4s);
    REQUIRE(o.full_since() == t0 + 2s);
    o.written(1, t0 + 4s);
    REQUIRE_FALSE(o.full_since());
    REQUIRE(o.front() == "little\n");

    // Video data has its own limit.
    Outbox data;
    for (int i = 0; i < 4; ++i) data.push_reply(std::string(kMaxOutbox, 'z'), false, t0);
    REQUIRE_FALSE(data.full());
    REQUIRE(data.push("event\n", t0));
}

TEST_CASE("Outbox: replies to player.read have their own limit", "[plugin][outbox]") {
    Outbox o;
    const std::string big(kMaxOutbox + 5, 'x');
    for (int i = 0; i < 4; ++i) o.push_reply(big, false, t0);
    REQUIRE(o.uncounted() == 4);
    REQUIRE_FALSE(o.full());
    REQUIRE(o.push("event\n", t0));
    o.written(big.size() - 1, t0);
    REQUIRE(o.uncounted() == 4);  // until all of it was read
    o.written(1, t0);
    REQUIRE(o.uncounted() == 3);
    for (int i = 0; i < 3; ++i) o.written(big.size(), t0);
    REQUIRE(o.uncounted() == 0);
    REQUIRE(o.front() == "event\n");
}
