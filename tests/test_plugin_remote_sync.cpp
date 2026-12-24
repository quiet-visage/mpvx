// source.roots, library.sync and library.page (docs/plugin-system-spec.md §9.1, §9.2, §19.1).
#include "plugin/remote_sync.hpp"
#include "support/test_util.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <deque>
#include <filesystem>
#include <format>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using mpvx::install_scheme_table, mpvx::SchemeTable;
using namespace mpvx::plugin;
using namespace mpvx::test;
using namespace std::chrono_literals;

namespace {

struct Schemes {
    Schemes() {
        SchemeTable t = SchemeTable::builtin();
        for (const std::string s : {"foo", "bar"}) {
            REQUIRE(t.add({s, s + "://{space}/file/{id}", s + "://{space}/folder/{id}", {s + "://{space}/top"}, s + ":{id}", s}));
        }
        install_scheme_table(std::move(t));
    }
    ~Schemes() { install_scheme_table(SchemeTable::builtin()); }
    Schemes(const Schemes&) = delete;
    Schemes& operator=(const Schemes&) = delete;
};

std::string root(std::string_view space, std::string_view state = "ready", std::string_view more = "") {
    return std::format(R"({{"uri":"foo://{0}/top","space":"{0}","folder":"t","name":"Foo {0}","state":"{1}"{2}}})", space, state, more);
}
std::string roots(const std::string& list, std::string_view more = "") { return std::format(R"({{"roots":[{}]{}}})", list, more); }
const std::string kAdd = R"(,"add":true)";

// The app, the clock and the plugin "foo".
struct World {
    struct Request {
        std::string method;
        Json params;
        RemoteSync::Reply reply;
    };
    Schemes schemes;
    TempDir dir{"remote_sync"};
    std::vector<std::string> user, removed, suggested;
    int changes{0};
    std::deque<std::function<void()>> tasks;
    std::map<Loop::TimerId, std::pair<Loop::Time, std::function<void()>>> timers;
    Loop::TimerId last_timer{0};
    Loop::Time now{};
    std::vector<Request> requests;

    AppBridge app;
    RemoteHub hub{{dir.path, {}, false, 1.0},
                  [](const std::string&, const std::string&, const Json&, std::chrono::milliseconds, const std::atomic<bool>*) {
                      return RemoteProvider::Reply{fail(ErrorCode::Unavailable, "not in this test"), true};
                  },
                  [](const std::string&) {}};
    RemoteSync sync{{.app = app,
                     .hub = hub,
                     .post = [this](std::function<void()> f) { tasks.push_back(std::move(f)); },
                     .read = [this](std::function<void()> f) { tasks.push_back(std::move(f)); },
                     .after =
                         [this](std::chrono::milliseconds d, std::function<void()> f) {
                             timers[++last_timer] = {now + d, std::move(f)};
                             return last_timer;
                         },
                     .cancel = [this](Loop::TimerId id) { timers.erase(id); },
                     .now = [this] { return now; },
                     .ask = [this](const std::string& plugin, std::string method, Json params, std::chrono::milliseconds, RemoteSync::Reply reply) {
                         REQUIRE(plugin == "foo");
                         requests.push_back({std::move(method), std::move(params), std::move(reply)});
                     },
                     .suggested = [this](const std::string&) { return suggested; },
                     .remember = [this](const std::string&, std::vector<std::string> added) { suggested.append_range(std::move(added)); }}};

    World() {
        app.library_roots = [this] { return user; };
        app.change_library_roots = [this](std::vector<std::string> add, std::vector<std::string> remove) {
            for (const std::string& uri : remove) std::erase(user, uri);
            user.append_range(std::move(add));
        };
        app.sources_changed = [this] { ++changes; };
        hub.provider("foo")->use_manifest("Foo", {});
    }
    void run_tasks() {
        while (!tasks.empty()) {
            const auto f = std::move(tasks.front());
            tasks.pop_front();
            f();
        }
    }
    void pass(std::chrono::milliseconds d) {
        now += d;
        for (auto it = timers.begin(); it != timers.end();) {
            if (it->second.first > now) {
                ++it;
                continue;
            }
            const auto f = std::move(it->second.second);
            timers.erase(it);
            f();
            it = timers.begin();
        }
    }
    Result<Json> tell(const std::string& params, bool commanding = false) {
        std::optional<Result<Json>> out;
        sync.roots("foo", commanding, params, [&](Result<Json> r) { out = std::move(r); });
        run_tasks();
        REQUIRE(out);
        return *out;
    }
    Result<Json> page(const std::string& params) {
        std::optional<Result<Json>> out;
        sync.page("foo", params, [&](Result<Json> r) { out = std::move(r); });
        run_tasks();
        REQUIRE(out);
        return *out;
    }
    RemoteRoot described(const std::string& uri) { return hub.provider("foo")->root(uri); }
    // What the plugin was asked, and forgets it.
    std::vector<std::string> asked() {
        std::vector<std::string> out;
        for (const Request& r : std::exchange(requests, {})) out.push_back(r.method + " " + r.params);
        return out;
    }
};

std::string video(std::string_view id) { return std::format(R"({{"id":"{0}","parents":["t"],"name":"{0}.mkv","kind":"video"}})", id); }

} // namespace

TEST_CASE("Library folders: a plugin suggests them once, and the user keeps the last word", "[plugin][remote][roots]") {
    World w;
    w.user = {"/videos"};
    REQUIRE(w.tell(roots(root("1", "ready", kAdd))) == R"({"added":["foo://1/top"],"refused":[]})");
    REQUIRE(w.user == std::vector<std::string>{"/videos", "foo://1/top"});
    REQUIRE(w.described("foo://1/top").name == "Foo 1");
    REQUIRE(w.tell(roots(root("1", "ready", kAdd))) == R"({"added":[],"refused":[{"uri":"foo://1/top","reason":"already_added"}]})");

    // Removed by the user: only a command of the user brings it back.
    w.user = {"/videos"};
    (void)w.tell(roots(root("1", "ready", kAdd)));
    REQUIRE(w.user == std::vector<std::string>{"/videos"});
    (void)w.tell(roots(root("1", "ready", kAdd)), /*commanding=*/true);
    REQUIRE(w.user == std::vector<std::string>{"/videos", "foo://1/top"});

    // A plugin that starts with an empty list can't remove anything.
    REQUIRE(w.tell(roots("")) == R"({"added":[],"refused":[]})");
    REQUIRE(w.user == std::vector<std::string>{"/videos", "foo://1/top"});
    REQUIRE(w.described("foo://1/top").state == RemoteRoot::State::Missing);

    REQUIRE(w.tell(roots("", R"(,"forget":["foo://1/top","/videos"])")).error().code == ErrorCode::NotNow);
    REQUIRE(w.user.size() == 2);
    REQUIRE(w.tell(roots("", R"(,"forget":["foo://1/top","/videos","bar://1/top"])"), /*commanding=*/true));
    REQUIRE(w.user == std::vector<std::string>{"/videos"});  // only its own
}

TEST_CASE("Library folders: what is refused", "[plugin][remote][roots]") {
    World w;
    const auto reason = [&](const std::string& one) {
        const auto r = w.tell(roots(one));
        REQUIRE(r);
        REQUIRE(w.user.empty());
        const auto at = r->find(R"("reason":")");
        return at == std::string::npos ? std::string("none") : r->substr(at + 10, r->find('"', at + 10) - at - 10);
    };
    REQUIRE(reason(root("1")) == "none");
    for (const char* uri : {"bar://1/top", "gdrive://1/root", "/videos", "https://foo.com/", "file:///videos", "nobody://1/top"}) {
        INFO(uri);
        REQUIRE(reason(std::format(R"({{"uri":"{}","space":"1","folder":"t","name":"F","state":"ready","add":true}})", uri)) == "foreign_scheme");
    }
    for (const char* bad : {R"("uri":"foo://1/file/a","space":"1","folder":"t","name":"F","state":"ready")",
                            R"("uri":"foo://1/other","space":"1","folder":"t","name":"F","state":"ready")",
                            R"("uri":"foo://1/top","space":"2","folder":"t","name":"F","state":"ready")",
                            R"("uri":"foo://1/top","space":"1","folder":"../t","name":"F","state":"ready")",
                            R"("uri":"foo://1/top","space":"1","folder":"t","name":"","state":"ready")",
                            R"("uri":"foo://1/top","space":"1","folder":"t","name":"F","state":"fine")"}) {
        INFO(bad);
        REQUIRE(reason(std::format(R"({{{},"add":true}})", bad)) == "invalid");
    }

    // The limit of the list stays.
    for (int i = 0; i < 31; ++i) w.user.push_back(std::format("/videos/{}", i));
    REQUIRE(w.tell(roots(root("1", "ready", kAdd) + "," + root("2", "ready", kAdd))) == R"({"added":["foo://1/top"],"refused":[{"uri":"foo://2/top","reason":"limit"}]})");
    REQUIRE(w.user.size() == 32);
    std::string many = root("1");
    for (int i = 0; i < 256; ++i) many += "," + root(std::to_string(i));
    REQUIRE(w.tell(roots(many)).error().code == ErrorCode::InvalidParams);
}

TEST_CASE("Sync: when a plugin is asked for a list, and with which cursor", "[plugin][remote][sync]") {
    World w;
    w.user = {"foo://1/top"};
    (void)w.tell(roots(root("1", "connecting") + "," + root("2")));
    REQUIRE(w.asked().empty());  // not ready, and one that the user doesn't have
    (void)w.tell(roots(root("1") + "," + root("2")));
    REQUIRE(w.asked() == std::vector<std::string>{R"(library.sync {"space":"1","cursor":null})"});
    (void)w.tell(roots(root("1")));
    w.sync.sync_all("foo", true);
    REQUIRE(w.asked().empty());  // one at a time

    REQUIRE(w.page(std::format(R"({{"space":"1","reset":true,"upsert":[{}],"done":false}})", video("a"))) == "null");
    REQUIRE(w.hub.provider("foo")->index().node("1", "a"));
    REQUIRE(w.page(std::format(R"({{"space":"1","upsert":[{}],"cursor":"c1","done":true}})", video("b"))) == "null");

    // By itself at most once a minute; when the user asks, at once.
    w.pass(59s);
    w.sync.sync_all("foo", false);
    REQUIRE(w.asked().empty());
    w.sync.sync_all("foo", true);
    REQUIRE(w.asked() == std::vector<std::string>{R"(library.sync {"space":"1","cursor":"c1"})"});
    REQUIRE(w.page(R"({"space":"1","cursor":"c2","done":true})") == "null");
    w.pass(61s);
    w.sync.sync_all("foo", false);
    REQUIRE(w.asked() == std::vector<std::string>{R"(library.sync {"space":"1","cursor":"c2"})"});

    // It died after some pages of a new list: the old one and its cursor stay (E-56).
    REQUIRE(w.page(std::format(R"({{"space":"1","reset":true,"upsert":[{}],"done":false}})", video("z"))) == "null");
    w.sync.stopped("foo");
    REQUIRE(w.hub.provider("foo")->index().node("1", "a"));
    REQUIRE_FALSE(w.hub.provider("foo")->index().node("1", "z"));
    REQUIRE(w.described("foo://1/top").state == RemoteRoot::State::Connecting);
    REQUIRE(w.timers.empty());
    (void)w.tell(roots(root("1")));
    REQUIRE(w.asked() == std::vector<std::string>{R"(library.sync {"space":"1","cursor":"c2"})"});
}

TEST_CASE("Sync: silence, refusals and too many videos", "[plugin][remote][sync]") {
    World w;
    w.user = {"foo://1/top"};
    (void)w.tell(roots(root("1")));
    const auto state = [&] { return std::pair(w.described("foo://1/top").state, w.described("foo://1/top").message); };
    using enum RemoteRoot::State;

    w.pass(119s);
    REQUIRE(w.page(std::format(R"({{"space":"1","reset":true,"upsert":[{}],"done":false}})", video("a"))));
    w.pass(119s);
    REQUIRE(state() == std::pair(Ready, std::string()));
    w.pass(2s);
    REQUIRE(state() == std::pair(Offline, std::string("Foo stopped answering.")));
    REQUIRE(w.page(R"({"space":"1","done":true,"cursor":"c"})").error().code == ErrorCode::NotNow);  // too late

    // Offline: only asked when the user or the window asks for all.
    w.requests.clear();
    w.sync.sync_all("foo", false);
    REQUIRE(w.requests.size() == 1);
    w.requests[0].reply(fail(ErrorCode::Unavailable, "no", "Foo is having a break."));
    REQUIRE(state() == std::pair(Offline, std::string("Foo is having a break.")));
    w.asked();
    w.sync.sync_all("foo", true);
    REQUIRE(w.page(std::format(R"({{"space":"1","reset":true,"upsert":[{}],"cursor":"c","done":true}})", video("a"))));
    REQUIRE(state() == std::pair(Ready, std::string()));  // fine again
}

TEST_CASE("Sync: pages that are refused", "[plugin][remote][sync]") {
    World w;
    w.user = {"foo://1/top"};
    (void)w.tell(roots(root("1")));
    const auto message = [&](const std::string& params) {
        const auto r = w.page(params);
        REQUIRE_FALSE(r);
        REQUIRE(r.error().code == ErrorCode::InvalidParams);
        return r.error().message;
    };
    REQUIRE(message(R"({"space":"9","done":true})").contains("\"9\""));  // E-59
    REQUIRE(message(std::format(R"({{"space":"1","reset":true,"upsert":[{},{{"id":"odd","name":"x","kind":"film"}}],"done":false}})", video("a"))).contains("\"odd\""));
    REQUIRE_FALSE(w.hub.provider("foo")->index().node("1", "a"));
    (void)message("[]");
    (void)message(R"({"space":"1"})");

    // The sync goes on after a page that was refused, if the plugin starts over.
    REQUIRE(w.page(std::format(R"({{"space":"1","reset":true,"upsert":[{}],"cursor":"c","done":true}})", video("a"))));
    REQUIRE(w.hub.provider("foo")->index().node("1", "a"));
    // Without a sync: a file that was just uploaded.
    REQUIRE(w.page(std::format(R"({{"space":"1","upsert":[{}],"done":true}})", video("b"))));
    REQUIRE(w.hub.provider("foo")->index().cursor("1") == "c");
}

TEST_CASE("Sync: its end is told apart from other pages", "[plugin][remote][sync]") {
    World w;
    w.user = {"foo://1/top"};
    (void)w.tell(roots(root("1")));
    REQUIRE(w.page(std::format(R"({{"space":"1","reset":true,"upsert":[{}],"cursor":"c","done":true}})", video("a"))));

    // An upload was finished before the plugin got to the sync, which goes on.
    w.sync.sync_all("foo", true);
    REQUIRE(w.page(std::format(R"({{"space":"1","upsert":[{}],"done":true}})", video("b"))));
    REQUIRE(w.hub.provider("foo")->index().node("1", "b"));
    REQUIRE(w.timers.size() == 1);
    w.pass(121s);
    REQUIRE(w.described("foo://1/top").message == "Foo stopped answering.");

    // A page is missing, whether it could be read or not.
    for (const char* bad : {R"({"space":"1","upsert":[{"id":"odd","name":"x","kind":"film"}],"done":false})", R"({"space":"1","upsert":7,"done":false})"}) {
        INFO(bad);
        w.sync.sync_all("foo", true);
        REQUIRE_FALSE(w.page(bad));
        REQUIRE_FALSE(w.page(R"({"space":"1","cursor":"d","done":true})"));
        REQUIRE(w.described("foo://1/top").message == "The list of videos can't be updated.");
        REQUIRE(w.hub.provider("foo")->index().cursor("1") == "c");
        REQUIRE(w.timers.empty());
    }

    // The app hears of it when that is over, and only if there is something new.
    w.sync.sync_all("foo", true);
    int before = w.changes;
    REQUIRE(w.page(R"({"space":"1","cursor":"d","done":true})"));
    REQUIRE(w.changes == before + 1);
    REQUIRE(w.described("foo://1/top").message.empty());
    w.sync.sync_all("foo", true);
    before = w.changes;
    REQUIRE(w.page(R"({"space":"1","cursor":"e","done":true})"));
    REQUIRE(w.changes == before);
    REQUIRE(w.hub.provider("foo")->index().cursor("1") == "e");
}

TEST_CASE("Sync: again for a folder that the user adds", "[plugin][remote][sync]") {
    World w;
    const auto folder = [](std::string_view id) { return std::format(R"({{"uri":"foo://1/folder/{0}","space":"1","folder":"{0}","name":"{0}","state":"ready"}})", id); };
    const std::string first = R"(library.sync {"space":"1","cursor":null})", next = R"(library.sync {"space":"1","cursor":"c"})";
    w.user = {"foo://1/top"};
    (void)w.tell(roots(root("1")));
    REQUIRE(w.asked() == std::vector<std::string>{first});

    // While the list is being made: once more after it, however many there are.
    w.user.append_range(std::vector<std::string>{"foo://1/folder/a", "foo://1/folder/b"});
    (void)w.tell(roots(root("1") + "," + folder("a")));
    (void)w.tell(roots(root("1") + "," + folder("a") + "," + folder("b")));
    REQUIRE(w.asked().empty());
    REQUIRE(w.page(std::format(R"({{"space":"1","reset":true,"upsert":[{}],"cursor":"c","done":true}})", video("a"))));
    REQUIRE(w.asked() == std::vector<std::string>{next});
    REQUIRE(w.page(R"({"space":"1","cursor":"c","done":true})"));
    REQUIRE(w.asked().empty());

    // Afterwards, at once.
    w.user.emplace_back("foo://1/folder/c");
    (void)w.tell(roots(root("1") + "," + folder("a") + "," + folder("b") + "," + folder("c")));
    REQUIRE(w.asked() == std::vector<std::string>{next});
    REQUIRE(w.page(R"({"space":"1","cursor":"c","done":true})"));
    (void)w.tell(roots(root("1") + "," + folder("a") + "," + folder("b") + "," + folder("c")));
    REQUIRE(w.asked().empty());
}

TEST_CASE("Sync: ends when nothing in the list can be reached, and starts again when it can", "[plugin][remote][sync]") {
    World w;
    w.user = {"foo://1/top"};
    (void)w.tell(roots(root("1")));
    REQUIRE(w.page(std::format(R"({{"space":"1","reset":true,"upsert":[{}],"cursor":"c","done":true}})", video("a"))));
    w.sync.sync_all("foo", true);
    REQUIRE(w.asked().size() == 2);
    // A new sign-in key doesn't end it.
    (void)w.tell(roots(root("1", "connecting")));
    REQUIRE(w.timers.size() == 1);
    REQUIRE(w.page(std::format(R"({{"space":"1","upsert":[{}],"done":false}})", video("b"))));

    (void)w.tell(roots(root("1", "needs_sign_in")));
    REQUIRE(w.timers.empty());
    REQUIRE(w.page(R"({"space":"1","cursor":"d","done":true})").error().code == ErrorCode::NotNow);
    REQUIRE(w.hub.provider("foo")->index().node("1", "a"));
    REQUIRE(w.described("foo://1/top").message.empty());  // what the plugin says about it stays

    (void)w.tell(roots(root("1")));
    REQUIRE(w.asked() == std::vector<std::string>{R"(library.sync {"space":"1","cursor":"c"})"});
}

TEST_CASE("Sync: a list that no folder needs any more is deleted", "[plugin][remote][sync]") {
    World w;
    w.user = {"foo://1/top"};
    (void)w.tell(roots(root("1")));
    REQUIRE(w.page(std::format(R"({{"space":"1","reset":true,"upsert":[{}],"cursor":"c","done":true}})", video("a"))));
    (void)w.tell(roots(""));  // the user still has the folder
    REQUIRE(w.hub.provider("foo")->index().spaces() == std::vector<std::string>{"1"});
    (void)w.tell(roots("", R"(,"forget":["foo://1/top"])"), /*commanding=*/true);
    REQUIRE(w.hub.provider("foo")->index().spaces().empty());
}

TEST_CASE("Sync: it waits until the saved list has been read", "[plugin][remote][sync]") {
    World before;
    before.user = {"foo://1/top"};
    (void)before.tell(roots(root("1")));
    REQUIRE(before.page(std::format(R"({{"space":"1","reset":true,"upsert":[{}],"cursor":"c","done":true}})", video("a"))));

    World w;
    std::filesystem::copy(before.dir.path, w.dir.path, std::filesystem::copy_options::recursive);
    w.user = {"foo://1/top"};
    const auto ignore = [](const Result<Json>&) {};
    w.sync.load("foo");  // the library needs the folder, and the plugin is quicker than the disk
    w.sync.roots("foo", false, roots(root("1")), ignore);
    w.sync.sync_all("foo", true);
    REQUIRE(w.asked().empty());
    w.run_tasks();
    REQUIRE(w.asked() == std::vector<std::string>{R"(library.sync {"space":"1","cursor":"c"})"});  // once, and not everything
    REQUIRE(w.hub.provider("foo")->index().node("1", "a"));
    REQUIRE(w.page(std::format(R"({{"space":"1","upsert":[{}],"cursor":"d","done":true}})", video("b"))));
}

TEST_CASE("Sync: a folder that is removed and added again at once", "[plugin][remote][sync]") {
    World w;
    w.user = {"foo://1/top"};
    (void)w.tell(roots(root("1")));
    REQUIRE(w.page(std::format(R"({{"space":"1","reset":true,"upsert":[{}],"cursor":"c","done":true}})", video("a"))));
    (void)w.asked();
    const auto ignore = [](const Result<Json>&) {};
    w.sync.roots("foo", true, roots("", R"(,"forget":["foo://1/top"])"), ignore);
    w.sync.roots("foo", true, roots(root("1", "ready", kAdd)), ignore);  // before the old list was deleted
    REQUIRE(w.user == std::vector<std::string>{"foo://1/top"});
    w.run_tasks();
    REQUIRE(w.asked().size() == 1);
    REQUIRE(w.page(std::format(R"({{"space":"1","upsert":[{}],"cursor":"d","done":true}})", video("b"))));
}
