// The plugin host with real processes (docs/plugin-system-spec.md §6, §19.2, §26).
//
// Most cases run tests/support/fake-plugin.py without isolation, so they work everywhere. Deadlines
// are shortened with HostOptions::time_scale.
#include "plugin/host.hpp"
#include "sdk/client.hpp"
#include "sdk/transport.hpp"
#include "sdk/wire/codec.hpp"
#include "sdk/wire/lifecycle.hpp"
#include "support/test_util.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <signal.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

using namespace mpvx::plugin;
using namespace mpvx::test;
using namespace std::chrono_literals;
using mpvx::MediaState;
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

namespace {

constexpr std::string_view kAll = R"(["player.observe","player.control","library.read"])";

// Makes a copy of the fake plugin. `fake`: the members of fake.json.
fs::path make_fake(const fs::path& parent, std::string_view id, std::string_view fake, std::string_view permissions = kAll, std::string_view more = "") {
    const fs::path folder = parent / id;
    fs::create_directories(folder);
    fs::copy_file(MPVX_FAKE_PLUGIN, folder / "main.py", fs::copy_options::overwrite_existing);
    std::ofstream(folder / "fake.json") << "{" << fake << "}";
    std::ofstream(folder / "mpvx-plugin.json") << std::format(
        R"({{"id":"{}","name":"Fake","version":"1.0.0","protocol":1,"run":{{"runtime":"python3","entry":"main.py"}},"permissions":{}{}}})", id, permissions, more);
    return folder;
}

struct Fixture {
    TempDir tmp{"plugin-host"};
    HostOptions options;
    std::mutex mu;
    MediaState media;                // under mu
    std::vector<std::string> calls;  // under mu
    std::vector<PluginNotice> notices;
    std::vector<std::string> roots;  // the user's library folders, under mu
    std::shared_ptr<Host> host;

    explicit Fixture(double time_scale = 0.3) {
        options.state_dir = tmp.path / "state";
        options.cache_dir = tmp.path / "cache";
        options.data_dir = tmp.path / "data";
        options.runtime_dir = tmp.path / "run";
        options.bundled_dir = tmp.path / "bundled";
        options.launcher = MPVX_PLUGIN_LAUNCH;
        options.time_scale = time_scale;
    }
    ~Fixture() {
        if (host) host->shutdown();
    }
    // The user lets it run without isolation.
    void allow(const std::string& id) const {
        (void)Registry(options.state_dir).update([&](PluginsFile& f) { f.plugins[id].no_isolation = true; });
    }
    // The fake plugin through --plugin-dev, not isolated.
    void start_fake(std::string_view fake, std::string_view permissions = kAll, std::string_view more = "") {
        options.dev = DevPlugin{make_fake(tmp.path / "dev", "fake", fake, permissions, more), false};
        start();
        host->restart("fake");
    }
    void start() {
        AppBridge app;
        const auto call = [this](std::string s) { std::lock_guard lock(mu); calls.push_back(std::move(s)); };
        app.media = [this] { std::lock_guard lock(mu); return media; };
        app.seek = [=](double to, bool) { call(std::format("seek {}", to)); };
        app.stop = [=] { call("stop"); };
        app.library_roots = [this] { std::lock_guard lock(mu); return roots; };
        app.set_paused = [=](bool p) { call(p ? "pause" : "play"); };
        app.notice = [this](PluginNotice n) { std::lock_guard lock(mu); notices.push_back(std::move(n)); };
        host = std::make_shared<Host>(options, std::move(app));
        host->app_ready();
    }
    void open_file(std::uint64_t load) {
        {
            std::lock_guard lock(mu);
            media.load = load;
            media.path = "/videos/a.mkv";
            media.title = "A";
            media.duration = 100;
        }
        host->media_changed();
    }
    PluginView view(std::string_view id = "fake") const {
        for (const auto& v : host->plugins()) {
            if (v.id == id) return v;
        }
        return {};
    }
    bool wait_state(PluginState s, std::string_view id = "fake", std::chrono::milliseconds limit = 10s) {
        return wait_until([&] { return view(id).state == s; }, limit);
    }
    std::size_t count(std::string_view s) {
        std::lock_guard lock(mu);
        return static_cast<std::size_t>(std::ranges::count(calls, s));
    }
    std::string received(std::string_view id = "fake") const { return read_text(options.state_dir / "plugins" / id / "received"); }
    std::size_t starts(std::string_view id = "fake") const { return read_text(options.state_dir / "plugins" / id / "starts").size(); }
    std::string all_log(std::string_view id = "fake") const {
        std::string out;
        for (const auto& l : host->log(id)) out += l + "\n";
        return out;
    }
    bool wait_log(std::string_view text) {
        return wait_until([&] { return all_log().contains(text); });
    }
    std::string bad() const {
        std::string out;
        for (const auto& p : host->problems("fake")) out += p + "\n";
        return out;
    }
};

} // namespace

TEST_CASE("Host: handshake, then a clean stop", "[plugin][host]") {
    Fixture f;
    f.start_fake(R"("subscribe":["player.volume","player.file","player.clock","player.ended","player.dance"])");
    REQUIRE(f.wait_state(PluginState::Ready));
    REQUIRE(wait_until([&] { return f.received().contains("player.volume"); }));
    const std::string first = f.received();
    REQUIRE(first.starts_with(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocol":1,"host":{"name":"mpvx","version":)"));
    REQUIRE(first.contains(R"("permissions":["player.observe","player.control","library.read"],"settings":{}})"));
    REQUIRE(first.contains(std::format(R"("paths":{{"state":"{}")", (f.options.state_dir / "plugins/fake").string())));
    REQUIRE(first.contains(R"({"jsonrpc":"2.0","method":"player.file","params":{"load":null}})"));
    REQUIRE_FALSE(first.contains("player.clock"));  // nothing is open
    REQUIRE_FALSE(first.contains("player.ended"));
    REQUIRE(read_text(f.options.state_dir / "plugins/fake/flags") == "11");  // python3 -E -s (§4.2)
    REQUIRE(f.wait_log(R"(skipped the unknown event "player.dance")"));
    const auto t0 = Clock::now();
    f.host->shutdown();
    REQUIRE(Clock::now() - t0 < 1s);
    REQUIRE(f.view().state == PluginState::Stopped);
    REQUIRE(f.received().ends_with("\"shutdown\",\"params\":{}}\n"));
    REQUIRE(f.bad().empty());
    REQUIRE(fs::is_empty(f.options.runtime_dir / "fake"));  // its folder for this window is gone
}

TEST_CASE("Host: events reach the plugin, addresses only with permission", "[plugin][host]") {
    const bool paths = GENERATE(false, true);
    Fixture f;
    f.start_fake(R"("subscribe":["player.file","player.clock","player.ended"])", paths ? R"(["player.observe","player.paths"])" : R"(["player.observe"])");
    REQUIRE(f.wait_state(PluginState::Ready));
    f.open_file(1);
    REQUIRE(wait_until([&] { return f.received().contains(R"("title":"A")") && f.received().contains("player.clock"); }));
    REQUIRE(f.received().contains("/videos/a.mkv") == paths);
    // The clock is repeated every 10 s × 0.3.
    const auto clocks = [&] {
        std::size_t n = 0;
        const std::string all = f.received();
        for (auto at = all.find("player.clock"); at != std::string::npos; at = all.find("player.clock", at + 1)) ++n;
        return n;
    };
    const auto before = clocks();
    REQUIRE(wait_until([&] { return clocks() > before; }, 5s));
    {
        std::lock_guard lock(f.mu);
        f.media = {};
        f.media.ends = 1;
        f.media.ended = mpvx::MediaEnd::Eof;
    }
    f.host->media_changed();
    REQUIRE(wait_until([&] { return f.received().contains(R"("method":"player.ended","params":{"load":1,"reason":"eof"})"); }));
}

TEST_CASE("Host: requests, notifications and permissions", "[plugin][host]") {
    Fixture f;
    f.options.trace = [&](std::string_view) {};
    f.start_fake(R"("send":[{"id":1,"method":"player.status"},{"id":"a","method":"player.seek","params":{"to":5}},{"method":"player.seek","params":{"to":7}},
        {"method":"player.ytdl"},{"method":"player.fly"},{"id":2,"method":"player.fly"},{"id":3,"method":"player.stop","params":{"load":9}}])",
                 R"(["player.control"])");
    REQUIRE(wait_until([&] { return f.received().contains(R"("id":3)"); }));
    const std::string got = f.received();
    REQUIRE(got.contains(R"({"jsonrpc":"2.0","id":1,"error":{"code":-32001,)"));
    REQUIRE(got.contains(R"("data":{"permission":"player.observe"})"));
    REQUIRE(got.contains(R"("id":"a","error":{"code":-32004)"));  // nothing is open
    REQUIRE(got.contains(R"("id":2,"error":{"code":-32601)"));
    REQUIRE(got.contains(R"("id":3,"error":{"code":-32005)"));
    REQUIRE_FALSE(got.contains(R"("id":null)"));  // notifications never get a reply
    const std::string bad = f.bad();
    REQUIRE(bad.contains("\"player.ytdl\" was ignored"));
    REQUIRE(bad.contains("\"player.fly\" was ignored"));
    REQUIRE_FALSE(bad.contains("player.seek"));  // nothing wrong with trying
    REQUIRE(f.all_log().contains("\"player.seek\" was ignored: Nothing is open."));
    REQUIRE(f.view().state == PluginState::Ready);
}

TEST_CASE("Host: changes of the library, not too often and only with permission", "[plugin][host]") {
    Fixture f;  // at most one in 0.6 s
    f.start_fake(R"("subscribe":["library.changed"])");
    REQUIRE(f.wait_state(PluginState::Ready));
    const auto received = [&] {
        const std::string all = f.received();
        std::size_t n = 0;
        for (std::size_t at = 0; (at = all.find(R"("method":"library.changed","params":{}})", at)) != std::string::npos; ++at) ++n;
        return n;
    };
    REQUIRE(received() == 0);
    const auto t0 = Clock::now();
    for (int i = 0; i < 20; ++i) {
        f.host->library_changed();
        std::this_thread::sleep_for(5ms);
    }
    REQUIRE(wait_until([&] { return received() == 2; }));  // the first, and all the others
    REQUIRE(Clock::now() - t0 >= 600ms);
    std::this_thread::sleep_for(700ms);
    REQUIRE(received() == 2);

    Fixture other;
    other.start_fake(R"("subscribe":["library.changed"])", R"(["player.observe"])");
    REQUIRE(other.wait_log(R"(without the permission "library.read")"));
}

TEST_CASE("Host: nothing works before the plugin is initialized", "[plugin][host]") {
    Fixture f;
    f.start_fake(R"("mode":"asks-early")");
    f.open_file(1);
    REQUIRE(f.wait_state(PluginState::Ready));
    REQUIRE(wait_until([&] { return f.received().contains(R"("id":1,"error":{"code":-32004)"); }));
    REQUIRE(f.count("stop") == 0);
}

TEST_CASE("Host: a plugin starts with the first file, or when mpvx does", "[plugin][host]") {
    Fixture f;
    make_fake(f.options.bundled_dir, "bundled", "", kAll, R"(,"activation":["player"])");
    f.options.bwrap = "/nonexistent";
    f.allow("bundled");
    f.start();
    REQUIRE(wait_until([&] { return f.host->plugins().size() == 1; }));
    std::this_thread::sleep_for(200ms);
    REQUIRE(f.view("bundled").state == PluginState::Stopped);
    f.open_file(1);
    REQUIRE(f.wait_state(PluginState::Ready, "bundled"));
    f.host->shutdown();

    make_fake(f.options.bundled_dir, "bundled", R"("send":[{"id":1,"method":"plugin.set_autostart","params":{"enabled":true}}])", kAll, R"(,"activation":["player"])");
    f.start();
    f.open_file(2);
    REQUIRE(wait_until([&] { return f.received("bundled").contains(R"("id":1,"result":null)"); }));
    f.host->shutdown();
    f.media = {};
    f.start();  // no file this time
    REQUIRE(f.wait_state(PluginState::Ready, "bundled"));
}

TEST_CASE("Host: turned off means not started; turned on starts what is wanted", "[plugin][host]") {
    Fixture f;
    make_fake(f.options.bundled_dir, "bundled", "", kAll, R"(,"activation":["startup"])");
    f.options.bwrap = "/nonexistent";
    f.allow("bundled");
    f.options.enabled["bundled"] = false;
    f.start();
    REQUIRE(wait_until([&] { return f.host->plugins().size() == 1; }));
    f.host->restart("bundled");
    std::this_thread::sleep_for(200ms);
    REQUIRE_FALSE(f.view("bundled").enabled);
    REQUIRE(f.starts("bundled") == 0);
    f.host->set_enabled("bundled", true);
    REQUIRE(f.wait_state(PluginState::Ready, "bundled"));
    f.host->set_enabled("bundled", false);
    REQUIRE(f.wait_state(PluginState::Stopped, "bundled"));
    REQUIRE(f.received("bundled").contains("shutdown"));
    f.host->set_enabled("bundled", true);
    f.host->set_enabled("bundled", false);
    f.host->set_enabled("bundled", true);
    REQUIRE(f.wait_state(PluginState::Ready, "bundled"));
}

TEST_CASE("Host: a crash is followed by a fresh start", "[plugin][host]") {
    Fixture f;
    f.start_fake(R"("mode":"crashes-once")");
    REQUIRE(wait_until([&] { return f.starts() == 2 && f.view().state == PluginState::Ready; }));
    REQUIRE(f.bad() == "exited with code 1\n");
}

TEST_CASE("Host: five failures in a row, then Restart", "[plugin][host]") {
    const std::string mode = GENERATE("exits", "crashes", "exits-early", "refuses", "nonsense");
    INFO(mode);
    Fixture f(0.02);
    f.options.time_scale = 0.02;  // delays of 20, 40, 80 and 160 ms
    make_fake(f.options.bundled_dir, "bundled", std::format(R"("mode":"{}")", mode), kAll, R"(,"activation":["startup"])");
    f.options.bwrap = "/nonexistent";
    f.allow("bundled");
    f.options.time_scale = 0.1;
    f.start();
    REQUIRE(f.wait_state(PluginState::Failed, "bundled"));
    REQUIRE(f.starts("bundled") == 5);
    REQUIRE(wait_until([&] { std::lock_guard lock(f.mu); return f.notices.size() == 1; }));
    REQUIRE(f.notices[0].text.starts_with("Fake "));
    REQUIRE(f.notices[0].can_restart);
    f.host->shutdown();

    f.start();  // remembered for this version
    REQUIRE(f.wait_state(PluginState::Failed, "bundled"));
    std::this_thread::sleep_for(100ms);
    REQUIRE(f.starts("bundled") == 5);
    make_fake(f.options.bundled_dir, "bundled", R"("mode":"good")", kAll, R"(,"activation":["startup"])");
    f.host->restart("bundled");
    REQUIRE(f.wait_state(PluginState::Ready, "bundled"));
    f.host->shutdown();
    f.start();  // and forgotten
    REQUIRE(f.wait_state(PluginState::Ready, "bundled"));
}

TEST_CASE("Host: plugins that hang are stopped", "[plugin][host]") {
    SECTION("no reply to initialize") {
        Fixture f(0.1);
        f.start_fake(R"("mode":"never-answers")");
        REQUIRE(f.wait_log("didn't answer \"initialize\" in time"));
    }
    SECTION("a late reply is in time, a later one isn't (E-20)") {
        Fixture f(0.4);  // 2 s
        f.start_fake(R"("mode":"answers-late","seconds":1)");
        REQUIRE(f.wait_state(PluginState::Ready));
        Fixture g(0.2);  // 1 s
        g.start_fake(R"("mode":"answers-late","seconds":1.5)");
        REQUIRE(g.wait_log("in time"));
    }
    SECTION("no reply to a ping it asked for") {
        Fixture f(0.03);  // a ping after 0.9 s, 0.3 s to answer
        f.options.time_scale = 0.05;
        f.start_fake(R"("mode":"no-pong","subscribe":["ping"])");
        REQUIRE(f.wait_log("didn't answer \"ping\""));
    }
    SECTION("doesn't read its input") {
        Fixture f(0.1);
        // Replies are never dropped, so 60 large ones fill the queue.
        std::string requests;
        for (int i = 1; i <= 60; ++i) requests += std::format(R"({}{{"id":{},"method":"player.status"}})", i == 1 ? "" : ",", i);
        f.media.title = std::string(100'000, 'x');
        f.media.load = 1;
        f.start_fake(std::format(R"("mode":"deaf","send":[{}])", requests));
        REQUIRE(f.wait_state(PluginState::Ready));
        REQUIRE(f.wait_log("doesn't read its input"));
    }
}

TEST_CASE("Host: ping is only sent to plugins that ask for it, and only in silence", "[plugin][host]") {
    Fixture f(0.01);  // after 0.3 s
    f.options.time_scale = 0.2;
    f.options.time_scale = 0.05;  // 1.5 s, and 0.25 s for initialize
    f.start_fake(R"("subscribe":["ping"])");
    REQUIRE(wait_until([&] { return f.received().contains("\"ping\""); }));
    std::this_thread::sleep_for(100ms);
    REQUIRE(f.view().state == PluginState::Ready);
    Fixture g(0.05);
    g.start_fake("");
    std::this_thread::sleep_for(2s);
    REQUIRE_FALSE(g.received().contains("ping"));
}

TEST_CASE("Host: strange output", "[plugin][host]") {
    SECTION("log lines") {
        Fixture f;
        f.start_fake(R"("mode":"prints")");
        REQUIRE(f.wait_log("to stderr"));
        REQUIRE(f.wait_log("broken text"));
        REQUIRE(f.all_log().contains("hello\n[1]\nÜnïcode\n\uFFFD broken text\n"));
        REQUIRE(f.bad().empty());
        REQUIRE(f.view().state == PluginState::Ready);
    }
    SECTION("nine invalid messages, then ten (E-05)") {
        Fixture f;
        f.start_fake(R"("mode":"invalid","count":9)");
        REQUIRE(wait_until([&] { return f.host->problems("fake").size() == 9; }));
        std::this_thread::sleep_for(100ms);
        REQUIRE(f.view().state == PluginState::Ready);
        REQUIRE(f.received().contains(R"("id":null,"error":{"code":-32700)"));
        Fixture g;
        g.start_fake(R"("mode":"invalid","count":10)");
        REQUIRE(g.wait_log("10 invalid messages within a minute"));
    }
    SECTION("a line that never ends (E-02)") {
        Fixture f;
        f.start_fake(R"("mode":"long-line")");
        REQUIRE(f.wait_log("longer than 4 MiB"));
    }
    SECTION("stdout closed while it runs on") {
        Fixture f;
        f.start_fake(R"("mode":"closes-output")");
        REQUIRE(f.wait_log("closed its output"));
    }
    SECTION("a flood is slowed down, and other calls still get through") {
        Fixture f;
        f.start_fake(R"("mode":"floods")");
        f.open_file(1);
        REQUIRE(wait_until([&] { return f.count("play") > 100; }));
        std::this_thread::sleep_for(500ms);
        REQUIRE(f.count("play") < 4500);
        const auto t0 = Clock::now();
        f.host->set_enabled("fake", false);
        REQUIRE(f.wait_state(PluginState::Stopped));
        REQUIRE(Clock::now() - t0 < 2s);
    }
}

TEST_CASE("Host: a different protocol version", "[plugin][host]") {
    Fixture f;
    f.start_fake(R"("mode":"other-protocol")");
    REQUIRE(f.wait_state(PluginState::Blocked));
    REQUIRE(f.view().reason == BlockReason::Incompatible);
    REQUIRE(f.view().message == "Fake needs a different version of mpvx.");
    Fixture g;
    g.start_fake("", kAll, R"(,"protocol":2)");
    REQUIRE(g.wait_state(PluginState::Blocked));
    REQUIRE(g.starts() == 0);
}

TEST_CASE("Host: quitting never waits long", "[plugin][host]") {
    const std::string mode = GENERATE("ignores-shutdown", "stays", "never-answers", "waits-for-end", "deaf");
    INFO(mode);
    Fixture f;  // 0.6 s and 0.3 s
    f.start_fake(std::format(R"("mode":"{}")", mode));
    REQUIRE(wait_until([&] { return f.starts() == 1; }));
    if (mode != "never-answers") REQUIRE(f.wait_state(PluginState::Ready));
    const auto t0 = Clock::now();
    f.host->shutdown();
    const auto took = Clock::now() - t0;
    REQUIRE(took < 1500ms);  // 0.9 s, and what the machine adds
    if (mode == "waits-for-end") {
        REQUIRE(took < 500ms);
        REQUIRE(f.received().ends_with("{\"method\":\"end of input\"}\n"));
        REQUIRE(f.bad().empty());
    }
}

TEST_CASE("Host: a broken package, repaired while mpvx runs", "[plugin][host]") {
    Fixture f;
    const fs::path folder = make_fake(f.tmp.path / "dev", "fake", "");
    std::ofstream(folder / "mpvx-plugin.json") << "{}";
    f.options.dev = DevPlugin{folder, false};
    f.start();
    REQUIRE(f.wait_state(PluginState::Blocked));
    REQUIRE(f.view().reason == BlockReason::BadPackage);
    REQUIRE(f.view().message == "mpvx-plugin.json: id: is missing");
    make_fake(f.tmp.path / "dev", "fake", "");
    f.host->restart("fake");
    REQUIRE(f.wait_state(PluginState::Ready));
}

TEST_CASE("Host: a package that is broken while the plugin runs", "[plugin][host]") {
    Fixture f;
    f.start_fake(R"("mode":"stays","subscribe":["player.file"])");
    REQUIRE(f.wait_state(PluginState::Ready));
    std::ofstream(f.tmp.path / "dev/fake/mpvx-plugin.json") << "{}";
    f.host->restart("fake");
    // The old process takes a while to end, and its events still come.
    for (std::uint64_t load = 1; load < 500 && f.view().state != PluginState::Blocked; ++load) {
        f.open_file(load);
        std::this_thread::sleep_for(5ms);
    }
    REQUIRE(f.wait_state(PluginState::Blocked));
    REQUIRE(f.view().reason == BlockReason::BadPackage);
}

TEST_CASE("Host: what changes while a plugin starts or ends", "[plugin][host]") {
    constexpr std::string_view more = R"(,"activation":["command"],"commands":[{"id":"go","label":"Go","contexts":["player"]}],)"
                                      R"("settings":[{"key":"n","kind":"number","label":"N","min":1,"max":5,"step":1,"default":2}])";
    Fixture f;
    const auto answered = [&] {
        const auto done = std::make_shared<std::promise<bool>>();
        f.host->run_command("fake", "go", {.source = "player", .path = {}}, [done](const Result<void>& r) { done->set_value(r.has_value()); });
        auto r = done->get_future();
        return r.wait_for(20s) == std::future_status::ready && r.get();
    };
    SECTION("a setting reaches a plugin that hasn't answered yet") {
        f.start_fake(R"("mode":"answers-late","seconds":0.5)", kAll, more);
        REQUIRE(wait_until([&] { return f.starts() == 1; }));
        f.host->set_settings("fake", {{"n", 3.0}});
        REQUIRE(wait_until([&] { return f.received().contains(R"("method":"settings.changed","params":{"values":{"n":3}})"); }));
        REQUIRE(f.received().contains(R"("settings":{"n":2})"));
    }
    SECTION("a command waits for the end of the old process") {
        f.options.dev = DevPlugin{make_fake(f.tmp.path / "dev", "fake", R"("mode":"stays")", kAll, more), false};
        f.start();
        REQUIRE(answered());
        f.host->set_enabled("fake", false);
        f.host->set_enabled("fake", true);
        REQUIRE(answered());
        REQUIRE(f.starts() == 2);
    }
}

TEST_CASE("Host: a command isn't a licence to ask for ever", "[plugin][host]") {
    Fixture f;
    f.options.dev = DevPlugin{make_fake(f.tmp.path / "dev", "fake", R"("mode":"keeps-asking")", kAll,
                                        R"(,"activation":["command"],"commands":[{"id":"go","label":"Go","contexts":["player"]}])"),
                              false};
    f.start();
    const auto ask = [&] { f.host->run_command("fake", "go", {.source = "player", .path = {}}, [](const Result<void>&) {}); };
    const auto answer = [&](bool accepted) {
        REQUIRE(wait_until([&] { return f.host->prompts().size() == 1; }));
        PromptAnswer a;
        a.accepted = accepted;
        const auto ticket = f.host->prompts()[0].ticket;
        f.host->answer_prompt(ticket, a);
        REQUIRE(wait_until([&] { return f.host->prompts().empty() || f.host->prompts()[0].ticket != ticket; }));
    };
    ask();
    for (const bool accepted : {false, true, false, false}) answer(accepted);
    // The second one in a row that the user has closed: it is told to give up, and nothing more is shown.
    REQUIRE(wait_until([&] { return f.received().contains(R"("method":"cancel")") && f.received().contains(R"("id":105,"error")"); }));
    REQUIRE(f.host->prompts().empty());
    ask();  // the user wants something again
    REQUIRE(wait_until([&] { return f.host->prompts().size() == 1; }));
}

TEST_CASE("Host: Restart looks again for what was missing", "[plugin][host][real]") {
    Fixture f;
    f.options.bwrap = f.tmp.path / "bwrap";
    f.options.dev = DevPlugin{make_fake(f.tmp.path / "dev", "fake", ""), true};
    f.start();
    f.host->restart("fake");
    REQUIRE(f.wait_state(PluginState::Blocked));
    REQUIRE(f.view().reason == BlockReason::NoSandbox);
    fs::create_symlink("/usr/bin/bwrap", f.options.bwrap);  // the user has installed it
    const std::string before = f.view().message;
    f.host->restart("fake");
    REQUIRE(wait_until([&] {
        const PluginView now = f.view();
        return now.state == PluginState::Ready || (now.state == PluginState::Blocked && now.message != before);
    }));
    if (f.view().state == PluginState::Blocked) SKIP("bwrap can't isolate plugins on this system: " << f.view().message);
}

TEST_CASE("Host: where mpvx was started with SIGCHLD ignored", "[plugin][host]") {
    struct Ignored {
        void (*before)(int) = ::signal(SIGCHLD, SIG_IGN);
        ~Ignored() { (void)::signal(SIGCHLD, before); }
    } const ignored;
    Fixture f;
    f.start_fake(R"("mode":"crashes-once")");
    REQUIRE(wait_until([&] { return f.starts() == 2 && f.view().state == PluginState::Ready; }));
}

TEST_CASE("Host: an address scheme belongs to one plugin (E-37)", "[plugin][host]") {
    constexpr std::string_view scheme =
        R"(,"schemes":[{{"scheme":"{0}","file":"{0}://{{space}}/file/{{id}}","folder":"{0}://{{space}}/folder/{{id}}","history_key":"{0}:{{id}}"}}])";
    Fixture f;
    f.start_fake("", R"(["library.provide"])", std::vformat(scheme, std::make_format_args("gdrive")));
    REQUIRE(f.wait_state(PluginState::Blocked));
    REQUIRE(f.view().message == "Addresses starting with gdrive:// already belong to the plugin \"gdrive\".");
    Fixture g;
    g.start_fake("", R"(["library.provide"])", std::vformat(scheme, std::make_format_args("hosttest")));
    REQUIRE(g.wait_state(PluginState::Ready));
    REQUIRE(mpvx::is_remote_uri("hosttest://a/file/b"));
    mpvx::install_scheme_table(mpvx::SchemeTable::builtin());
}

TEST_CASE("Host: Google Drive folders from before it was a plugin", "[plugin][host][legacy]") {
    Fixture f;
    f.roots = {"gdrive://0123456789/root"};
    f.start();
    const auto folder = [&] { return f.host->library_folder("gdrive://0123456789/root"); };
    REQUIRE(wait_until([&] { return folder().fix == LibraryFolderView::Fix::Install; }));
    REQUIRE(folder().state == LibraryFolderView::State::Missing);
    REQUIRE(folder().plugin == "gdrive");
    REQUIRE(folder().message == "The plugin \"Google Drive\" isn't installed.");
    REQUIRE(f.host->plugins().empty());
}

TEST_CASE("Host: without a sandbox (E-84, E-85, E-86)", "[plugin][host]") {
    Fixture f;
    f.options.bwrap = "/nonexistent";
    make_fake(f.options.bundled_dir, "bundled", "", kAll, R"(,"activation":["startup"])");
    f.options.dev = DevPlugin{make_fake(f.tmp.path / "dev", "fake", "", kAll, R"(,"activation":["startup"])"), true};
    f.start();
    for (const char* id : {"fake", "bundled"}) {  // no plugin is an exception
        REQUIRE(f.wait_state(PluginState::Blocked, id));
        REQUIRE(f.view(id).reason == BlockReason::NoSandbox);
        REQUIRE(f.view(id).message.contains("Install the package \"bubblewrap\""));
        REQUIRE(f.starts(id) == 0);
    }
    REQUIRE(f.view("bundled").can_allow);
    f.host->shutdown();

    f.allow("bundled");
    f.start();
    REQUIRE(f.wait_state(PluginState::Ready, "bundled"));
    REQUIRE_FALSE(f.view("bundled").isolated);
    REQUIRE(f.view("bundled").message.starts_with("Not isolated on this system."));
}

TEST_CASE("Host: Python missing or too old", "[plugin][host]") {
    Fixture f;
    const fs::path folder = make_fake(f.tmp.path / "dev", "fake", "");
    std::ofstream(folder / "mpvx-plugin.json")
        << R"({"id":"fake","name":"Fake","version":"1.0.0","protocol":1,"run":{"runtime":"python3","entry":"main.py","min_version":"3.99"}})";
    f.options.dev = DevPlugin{folder, false};
    f.start();
    f.host->restart("fake");
    REQUIRE(f.wait_state(PluginState::Blocked));
    REQUIRE(f.view().reason == BlockReason::MissingRuntime);
    REQUIRE(f.view().message.starts_with("This plugin needs Python 3.99 or newer. Version 3."));
}

TEST_CASE("Host: the app isn't called after begin_shutdown(), and calls from the GUI never wait", "[plugin][host]") {
    Fixture f;
    f.start_fake(R"("mode":"floods")");
    f.open_file(1);
    REQUIRE(wait_until([&] { return f.count("play") > 0; }));
    std::chrono::nanoseconds longest{0};
    for (int i = 0; i < 200; ++i) {
        const auto t0 = Clock::now();
        f.host->media_changed();
        (void)f.host->plugins();
        f.host->restart("nobody");
        longest = std::max(longest, Clock::now() - t0);
        std::this_thread::sleep_for(1ms);
    }
    REQUIRE(longest < 20ms);  // far more than it needs, because tests run side by side
    f.host->begin_shutdown();
    const auto n = f.count("play");
    std::this_thread::sleep_for(50ms);
    REQUIRE(f.count("play") == n);
}

TEST_CASE("Host: the folders of windows that are gone are removed", "[plugin][host]") {
    Fixture f;
    fs::create_directories(f.options.runtime_dir / "fake/0badcafe");
    std::ofstream(f.options.runtime_dir / "fake/0badcafe/socket") << "";
    Instance other(f.options.runtime_dir);  // another window
    REQUIRE(other.prepare("fake"));
    f.start_fake("");
    REQUIRE(f.wait_state(PluginState::Ready));
    REQUIRE_FALSE(fs::exists(f.options.runtime_dir / "fake/0badcafe"));
    REQUIRE(fs::exists(f.options.runtime_dir / "fake" / other.id()));
    REQUIRE((fs::status(f.options.runtime_dir / "fake").permissions() & fs::perms::all) == fs::perms::owner_all);
}

TEST_CASE("Host: plugins.json is damaged (E-75)", "[plugin][host]") {
    Fixture f;
    fs::create_directories(f.options.state_dir);
    std::ofstream(f.options.state_dir / "plugins.json") << "{\"salt\": 5";
    f.options.dev = DevPlugin{make_fake(f.tmp.path / "dev", "fake", "", kAll, R"(,"activation":["startup"])"), false};
    f.start();
    REQUIRE(f.wait_state(PluginState::Ready));
    f.host->shutdown();
    REQUIRE(read_text(f.options.state_dir / "plugins.json.bad") == "{\"salt\": 5");
    const auto file = Registry(f.options.state_dir).load();
    REQUIRE(file.salt.size() == 32);
    REQUIRE((fs::status(f.options.state_dir / "plugins.json").permissions() & fs::perms::others_all) == fs::perms::none);
}

TEST_CASE("Plugin check: the exit code says whether the plugin is fine", "[plugin][host]") {
    TempDir tmp("plugin-check");
    HostOptions o;
    o.launcher = MPVX_PLUGIN_LAUNCH;
    o.time_scale = 0.3;
    o.dev = DevPlugin{{}, false};
    const auto check = [&](std::string_view fake, std::string_view permissions = kAll) { return check_plugin(make_fake(tmp.path, "fake", fake, permissions), o); };
    REQUIRE(check("") == 0);
    REQUIRE(check(R"("mode":"prints")") == 0);
    REQUIRE(check(R"("mode":"exits")") == 1);
    REQUIRE(check(R"("mode":"stays")") == 1);
    REQUIRE(check(R"("mode":"invalid","count":1)") == 1);
    REQUIRE(check(R"("subscribe":["player.file"])", "[]") == 1);
    std::ofstream(tmp.path / "fake/mpvx-plugin.json") << "{}";
    REQUIRE(check_plugin(tmp.path / "fake", o) == 1);
    REQUIRE(check_plugin(tmp.path / "missing", o) == 1);
    REQUIRE(check_plugin(MPVX_EXAMPLES "/plugins/chapter-skipper", o) == 0);
}

TEST_CASE("Host (real): an isolated plugin, and the child it leaves behind", "[plugin][host][real]") {
    Fixture f;
    f.options.dev = DevPlugin{make_fake(f.tmp.path / "dev", "fake", R"("mode":"leaves-child")"), true};
    f.start();
    f.open_file(1);
    f.host->restart("fake");
    REQUIRE(wait_until([&] { return f.view().state == PluginState::Ready || f.view().state == PluginState::Blocked; }));
    if (f.view().state == PluginState::Blocked) SKIP("bwrap can't isolate plugins on this system: " << f.view().message);
    REQUIRE(f.view().isolated);
    REQUIRE(wait_until([&] { return f.received().contains(R"("paths":{"state":"/state","cache":"/cache","run":"/run/mpvx-plugin"})"); }));
    const fs::path alive = f.options.state_dir / "plugins/fake/alive";
    REQUIRE(wait_until([&] { return fs::exists(alive); }));
    f.host->shutdown();
    const auto size = fs::file_size(alive);
    std::this_thread::sleep_for(300ms);
    REQUIRE(fs::file_size(alive) == size);
    REQUIRE(f.bad().empty());
}

TEST_CASE("Host: a plugin that is part of mpvx", "[plugin][host][linked]") {
    Fixture f(1.0);
    std::atomic<int> starts{0}, ends{0};
    f.options.linked = {{R"({"id":"part","name":"Part","version":"1.0.0","protocol":1,"run":{"runtime":"native","entry":"bin/part"},"activation":["startup"],
                             "permissions":["player.control"],"commands":[{"id":"stop","label":"Stop"},{"id":"break","label":"Break"}]})",
                         [&](int fd) {
                             ++starts;
                             const auto transport = mpvx::sdk::in_process_transport(fd);
                             mpvx::sdk::Client* self = nullptr;
                             mpvx::sdk::Client client(*transport, {.on_request =
                                                                       [&](const Request& r) {
                                                                           if (r.method == "initialize") return self->reply(r.id, Json(R"({"protocol":1})"));
                                                                           if (r.params.contains("break")) return self->stop();
                                                                           if (r.method == "command.run") self->send("player.stop", "{}");
                                                                           self->reply(r.id, Json("null"));
                                                                           if (r.method == "shutdown") self->stop();
                                                                       },
                                                                   .on_notification = [](const Notification&) {}});
                             self = &client;
                             client.run();
                             ++ends;
                             return 0;
                         }}};
    f.start();
    REQUIRE(f.wait_state(PluginState::Ready, "part"));
    REQUIRE(f.view("part").origin == PluginOrigin::Bundled);
    REQUIRE(f.view("part").message.empty());  // nothing to say about the missing sandbox
    f.open_file(1);
    f.host->run_command("part", "stop", {}, [](const Result<void>&) {});
    REQUIRE(wait_until([&] { return f.count("stop") == 1; }));

    // It ends by itself: like a program that crashed.
    f.host->run_command("part", "break", {}, [](const Result<void>&) {});
    REQUIRE(wait_until([&] { return starts == 2; }));
    REQUIRE(f.wait_state(PluginState::Ready, "part"));
    f.host->set_enabled("part", false);
    REQUIRE(wait_until([&] { return ends == 2; }));
    f.host->set_enabled("part", true);
    REQUIRE(f.wait_state(PluginState::Ready, "part"));
    const auto t0 = Clock::now();
    f.host->shutdown();
    REQUIRE(ends == 3);
    REQUIRE(Clock::now() - t0 < 1s);
}

TEST_CASE("Host: a plugin hears which of its folders the user has", "[plugin][host][linked]") {
    Fixture f(1.0);
    std::mutex mu;
    std::vector<std::string> heard;  // under mu
    f.options.linked = {{R"({"id":"vid","name":"Vid","version":"1.0.0","protocol":1,"run":{"runtime":"native","entry":"bin/vid"},"activation":["startup"],
                             "permissions":["library.provide"],"schemes":[{"scheme":"vid","file":"vid://{space}/file/{id}","folder":"vid://{space}/folder/{id}","history_key":"vid:{id}"}]})",
                         [&](int fd) {
                             const auto hear = [&](const std::string& text) {
                                 std::lock_guard lock(mu);
                                 heard.push_back(text);
                             };
                             const auto transport = mpvx::sdk::in_process_transport(fd);
                             mpvx::sdk::Client* self = nullptr;
                             mpvx::sdk::Client client(*transport, {.on_request =
                                                                       [&](const Request& r) {
                                                                           if (r.method == "initialize") {
                                                                               const auto p = wire::decode<wire::InitializeParams>(r.params);
                                                                               hear(p && p->folders ? wire::encode(*p->folders) : "none");
                                                                               return self->reply(r.id, Json(R"({"protocol":1})"));
                                                                           }
                                                                           self->reply(r.id, Json("null"));
                                                                           if (r.method == "shutdown") self->stop();
                                                                       },
                                                                   .on_notification =
                                                                       [&](const Notification& n) {
                                                                           if (n.method == "library.folders") hear(n.params);
                                                                       }});
                             self = &client;
                             client.run();
                             return 0;
                         }}};
    const auto all = [&] {
        std::lock_guard lock(mu);
        return heard;
    };
    f.roots = {"/home/me/Videos", "vid://a/folder/one", "other://a/folder/x"};
    f.start();
    REQUIRE(f.wait_state(PluginState::Ready, "vid"));
    REQUIRE(all() == std::vector<std::string>{R"(["vid://a/folder/one"])"});  // only its own
    {
        std::lock_guard lock(f.mu);
        f.roots.emplace_back("vid://b/folder/two");
    }
    f.host->sync_library(false);
    f.host->sync_library(false);
    REQUIRE(wait_until([&] { return all().size() == 2; }));
    REQUIRE(all().back() == R"({"folders":["vid://a/folder/one","vid://b/folder/two"]})");
    std::this_thread::sleep_for(100ms);
    REQUIRE(all().size() == 2);  // nothing new, nothing said
}
