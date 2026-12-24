// The library folders and files of a plugin, as the library sees them
// (docs/plugin-system-spec.md §8, §9.3).
#include "plugin/remote_provider.hpp"
#include "support/range_server.hpp"
#include "support/schemes.hpp"
#include "support/test_util.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace mpvx;
using namespace mpvx::plugin;
using namespace mpvx::test;

namespace {

constexpr const char* kRoot = "foo://1/top";

Node node(std::string id, NodeKind kind, std::string name, std::vector<std::string> parents = {"t"}) {
    Node n;
    n.id = std::move(id);
    n.kind = kind;
    n.name = std::move(name);
    n.parents = std::move(parents);
    return n;
}

struct World {
    SchemeGuard scheme{"foo", "foo"};
    TempDir dir{"remote_provider"};
    bool metered{false};
    std::vector<std::pair<std::string, std::string>> asked;
    std::function<RemoteProvider::Reply(std::string_view method, const Json& params)> answer = [](std::string_view, const Json&) {
        return RemoteProvider::Reply{fail(ErrorCode::NotFound, "gone", "This file is gone."), true};
    };
    std::shared_ptr<RemoteProvider> provider = make();

    std::shared_ptr<RemoteProvider> make() {
        RemoteProvider::Setup s;
        s.id = "foo";
        s.cache_dir = dir.path / "foo";
        s.allow_loopback_http = true;
        s.time_scale = 0.01;
        s.metered = [this] { return metered; };
        auto made = std::make_shared<RemoteProvider>(std::move(s), [this](std::string method, Json params, std::chrono::milliseconds, const std::atomic<bool>*) {
            asked.emplace_back(method, params);
            return answer(method, params);
        });
        made->use_manifest("Foo", {"video.example.com"});
        return made;
    }
    void describe(RemoteRoot::State state = RemoteRoot::State::Ready) const {
        RemoteRoot r;
        r.uri = kRoot;
        r.space = "1";
        r.folder = "t";
        r.name = "My Foo";
        r.detail = "me@foo";
        r.state = state;
        provider->set_roots({r});
    }
    // t: a.mkv, a.en.srt, a.jpg, cover.jpg, and the folder d with b.mkv, which contains t again.
    void fill() const {
        Page p;
        p.space = "1";
        p.reset = true;
        p.done = true;
        p.cursor = "c1";
        Node a = node("a", NodeKind::Video, "a.mkv");
        a.size = 1000;
        a.mtime_ms = 5;
        a.duration = 60.0;
        a.tag = "v1";
        a.thumb = true;
        p.upsert = {node("t", NodeKind::Folder, "Top", {"d"}),
                    a,
                    node("s", NodeKind::Subtitle, "a.en.srt"),
                    node("p", NodeKind::Image, "a.jpg"),
                    node("c", NodeKind::Image, "cover.jpg"),
                    node("d", NodeKind::Folder, "Deep"),
                    node("b", NodeKind::Video, "b.mkv", {"d"})};
        REQUIRE(provider->index().begin_sync("1"));
        REQUIRE(provider->index().apply(std::move(p)));
    }
    RemoteSource source(const char* uri = kRoot) const { return {provider, uri, *scheme_table().parse(uri)}; }
};

std::vector<std::string> names(RemoteSource& s, std::string_view folder, std::size_t budget = 0) {
    std::vector<std::string> out;
    const auto visit = [&](SourceEntry& e) {
        out.emplace_back(e.name);
        return true;
    };
    if (budget == 0) {
        s.list(folder, visit);
    } else {
        s.walk(folder, budget, visit);
    }
    std::ranges::sort(out);
    return out;
}

RemoteProvider::Reply ok(std::string json) { return {Json(std::move(json)), true}; }

} // namespace

TEST_CASE("Plugin library: folders and files come from the mirror", "[plugin][remote]") {
    World w;
    w.describe();
    w.fill();
    RemoteSource s = w.source();

    REQUIRE(s.display_name() == "My Foo");
    REQUIRE(s.tooltip() == "me@foo");
    REQUIRE(names(s, kRoot) == std::vector<std::string>{"Deep", "a.en.srt", "a.jpg", "a.mkv", "cover.jpg"});
    REQUIRE(names(s, "foo://1/folder/d") == std::vector<std::string>{"Top", "b.mkv"});
    REQUIRE(names(s, "foo://2/folder/d").empty());  // another space
    // The folder that contains itself is walked once, and the budget ends the walk.
    REQUIRE(names(s, kRoot, 1000).size() == 7);
    REQUIRE(names(s, kRoot, 3).size() == 3);

    REQUIRE(s.contains("foo://1/folder/d"));
    REQUIRE_FALSE(s.contains("foo://1/folder/none"));
    REQUIRE(s.parent_folder("foo://1/folder/d") == kRoot);
    REQUIRE(s.parent_folder(kRoot).empty());
    const auto crumbs = s.crumbs("foo://1/folder/d");
    REQUIRE(crumbs.size() == 2);
    REQUIRE(crumbs[0].folder == kRoot);
    REQUIRE(crumbs[1].name == "Deep");

    REQUIRE(s.serves("foo://1/file/a"));
    REQUIRE_FALSE(s.serves("foo://2/file/a"));
    REQUIRE(s.parent_of_file("foo://1/file/a") == kRoot);
    REQUIRE(s.parent_of_file("foo://1/file/b") == "foo://1/folder/d");

    const auto check = [&](SourceEntry& e) {
        s.fill_details(e);
        REQUIRE(e.video);
        REQUIRE(e.size == 1000);
        REQUIRE(e.mtime_ns == 5'000'000);
        REQUIRE(e.content_tag == "v1");
        REQUIRE(s.playback_uri(e) == "foo://1/file/a");
        REQUIRE(s.history_key(e) == "foo:a");
        return true;
    };
    REQUIRE(s.visit_file("foo://1/file/a", check));
    REQUIRE(s.visit_history_key("foo:a", check));
    REQUIRE_FALSE(s.visit_history_key("foo:none", check));
    REQUIRE_FALSE(s.visit_history_key("gdrive:a", check));
    REQUIRE_FALSE(s.visit_file("foo://1/file/s", check));  // not a video

    REQUIRE(sidecar_subtitles(w.provider->index(), *scheme_table().parse("foo://1/file/a")) == std::vector<std::string>{"foo://1/file/s"});
    REQUIRE(sidecar_subtitles(w.provider->index(), *scheme_table().parse("foo://1/file/b")).empty());
    REQUIRE(w.asked.empty());  // nothing of this waits for the plugin
}

TEST_CASE("Plugin library: what a folder's state means", "[plugin][remote]") {
    using enum RemoteRoot::State;
    World w;
    w.fill();
    RemoteSource s = w.source();
    // Before the plugin has said anything, the mirror can be shown but not played.
    REQUIRE(s.availability() == SourceAvailability::Ready);
    REQUIRE_FALSE(s.remote_ready());

    const std::array<std::pair<RemoteRoot::State, SourceAvailability>, 5> expected{{{Ready, SourceAvailability::Ready},
                                                                                    {Connecting, SourceAvailability::Ready},
                                                                                    {Offline, SourceAvailability::Offline},
                                                                                    {NeedsSignIn, SourceAvailability::NeedsSignIn},
                                                                                    {Missing, SourceAvailability::Missing}}};
    for (const auto& [state, available] : expected) {
        w.describe(state);
        REQUIRE(s.availability() == available);
        REQUIRE(s.remote_ready() == (state == Ready));
        REQUIRE(s.allow_frame_grab() == (state == Ready));
    }
    w.describe();
    w.metered = true;
    REQUIRE_FALSE(s.allow_frame_grab());
    REQUIRE(s.remote_ready());
    w.metered = false;
    w.provider->set_frame_grabs(false);
    REQUIRE_FALSE(s.allow_frame_grab());

    w.provider->stopped();
    REQUIRE(s.availability() == SourceAvailability::Ready);
    REQUIRE_FALSE(s.remote_ready());
    w.describe();
    for (const RemotePresence gone : {RemotePresence::Off, RemotePresence::NotInstalled}) {
        w.provider->set_presence(gone);
        REQUIRE(s.availability() == SourceAvailability::Missing);
        REQUIRE(s.display_name() == "My Foo");  // the folder stays, with its name
    }
    w.provider->set_presence(RemotePresence::Usable);
    REQUIRE(s.remote_ready());

    w.provider->set_problem("1", "This library is too large");
    REQUIRE(s.availability() == SourceAvailability::Offline);
    REQUIRE(w.provider->root(kRoot).message == "This library is too large");
    w.provider->set_problem("1", "");
    REQUIRE(s.remote_ready());

    w.provider->set_roots({});  // the plugin doesn't have it any more
    REQUIRE(s.availability() == SourceAvailability::Missing);
}

TEST_CASE("Plugin library: names and mirror are there at the next start", "[plugin][remote]") {
    World w;
    w.describe();
    w.fill();
    w.provider = w.make();
    RemoteSource s = w.source();
    REQUIRE(s.display_name() == "Foo");
    w.provider->load();
    REQUIRE(s.display_name() == "My Foo");
    REQUIRE(s.availability() == SourceAvailability::Ready);
    REQUIRE_FALSE(s.remote_ready());
    REQUIRE(names(s, kRoot).size() == 5);
    REQUIRE(w.provider->index().cursor("1") == "c1");
}

TEST_CASE("Plugin library: opening a file", "[plugin][remote]") {
    World w;
    w.describe();
    w.fill();
    const std::string content = "0123456789";
    const RangeServer server(content);

    w.answer = [&](std::string_view, const Json&) { return ok(std::format(R"({{"name":"a.mkv","size":10,"http":{{"url":"{}"}}}})", server.url())); };
    const auto opened = w.provider->open("foo://1/file/a");
    REQUIRE(opened);
    REQUIRE(opened->name == "a.mkv");
    REQUIRE(opened->file->size() == 10);
    REQUIRE(w.asked == std::vector<std::pair<std::string, std::string>>{{"source.open", R"({"uri":"foo://1/file/a"})"}});
    REQUIRE(w.source().open_range("foo://1/file/a"));

    for (const char* bad : {R"({"name":"a","size":0,"http":{"url":"https://video.example.com/a"}})",
                            R"({"name":"a","size":18446744073709551615,"http":{"url":"https://video.example.com/a"}})",
                            R"({"name":"a","size":10})",
                            R"({"name":"a","size":10,"http":{"url":"https://other.example.com/a"}})",
                            R"({"name":"a","size":10,"http":{"url":"http://video.example.com/a"}})",
                            R"({"name":"a","size":10,"http":{"url":"https://video.example.com/a","headers":{"Host":"x"}}})",
                            R"([])"}) {
        INFO(bad);
        w.answer = [&](std::string_view, const Json&) { return ok(bad); };
        const auto r = w.provider->open("foo://1/file/a");
        REQUIRE_FALSE(r);
        REQUIRE(r.error().code == ErrorCode::Internal);
        REQUIRE(r.error().user_message == "Foo can't play this video.");
    }
    w.answer = [](std::string_view, const Json&) { return RemoteProvider::Reply{fail(ErrorCode::NotFound, "gone", "This file is gone."), true}; };
    REQUIRE(w.provider->open("foo://1/file/a").error().user_message == "This file is gone.");

    w.asked.clear();
    REQUIRE_FALSE(w.provider->open("foo://1/folder/d"));
    REQUIRE_FALSE(w.provider->open("gdrive://1/file/a"));
    REQUIRE(w.asked.empty());
}

TEST_CASE("Plugin library: previews and covers", "[plugin][remote]") {
    World w;
    w.describe();
    w.fill();
    RemoteSource s = w.source();
    const RangeServer server("picture");

    w.answer = [&](std::string_view, const Json&) { return ok(std::format(R"({{"http":{{"url":"{}"}}}})", server.url())); };
    REQUIRE(s.thumbnail_bytes("foo://1/file/a", 320) == "picture");
    REQUIRE(w.asked.back() == std::pair<std::string, std::string>("source.thumbnail", R"({"uri":"foo://1/file/a","max_dim":320})"));
    w.answer = [](std::string_view, const Json&) { return ok("{}"); };
    REQUIRE_FALSE(s.thumbnail_bytes("foo://1/file/a", 320));
    w.asked.clear();
    REQUIRE_FALSE(s.thumbnail_bytes("foo://1/file/b", 320));  // the plugin said that it has none
    REQUIRE(w.asked.empty());

    w.answer = [&](std::string_view, const Json&) { return ok(std::format(R"({{"name":"p","size":7,"http":{{"url":"{}"}}}})", server.url())); };
    REQUIRE(s.sidecar_cover_bytes("foo://1/file/a") == "picture");
    REQUIRE(w.asked.back().second.contains("file/p"));  // a.jpg, not cover.jpg
    REQUIRE_FALSE(s.sidecar_cover_bytes("foo://1/file/b"));
}
