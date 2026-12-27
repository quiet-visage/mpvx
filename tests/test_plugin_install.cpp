// Installing, updating, going back, removing, settings and commands, through the host with real
// processes (docs/plugin-system-spec.md §7.3, §7.4, §10.3, §10.4, §11).
#include "plugin/host.hpp"
#include "support/fake_github.hpp"

#include <catch2/catch_test_macros.hpp>

#include <fcntl.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

using namespace mpvx::plugin;
using namespace mpvx::test;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

constexpr std::string_view kObserve = R"(["player.observe"])";

bool has_sandbox() { return std::system("bwrap --unshare-all --ro-bind / / true 2>/dev/null") == 0; }
#define NEEDS_SANDBOX() \
    if (!has_sandbox()) SKIP("bwrap can't isolate programs on this system")

struct Fixture {
    TempDir tmp{"plugin-install"};
    FakeGithub github;
    HostOptions options;
    std::mutex mu;
    std::vector<std::string> notices, opened;  // under mu
    std::shared_ptr<Host> host;
    struct Listed {
        std::string version, permissions, url;
        std::size_t size;
        std::string hash;
    };
    std::vector<Listed> listed;

    Fixture() {
        options.config_dir = tmp.path / "config";
        options.state_dir = tmp.path / "state";
        options.cache_dir = tmp.path / "cache";
        options.data_dir = tmp.path / "data";
        options.runtime_dir = tmp.path / "run";
        options.bundled_dir = tmp.path / "bundled";
        options.launcher = MPVX_PLUGIN_LAUNCH;
        options.time_scale = 0.5;
        options.fetch = github.fetch();
        options.index_keys = {github.key.public_key()};
    }
    ~Fixture() {
        if (host) host->shutdown();
    }
    fs::path make(const fs::path& folder, std::string_view v, std::string_view permissions = kObserve, std::string_view fake = "", std::string_view more = "") const {
        fs::create_directories(folder);
        fs::copy_file(MPVX_FAKE_PLUGIN, folder / "main.py", fs::copy_options::overwrite_existing);
        std::ofstream(folder / "fake.json") << "{" << fake << "}";
        std::ofstream(folder / "mpvx-plugin.json") << std::format(
            R"({{"id":"foo","name":"Foo","version":"{}","protocol":1,"run":{{"runtime":"python3","entry":"main.py"}},"activation":["startup"],"permissions":{}{}}})", v,
            permissions, more);
        return folder;
    }
    // Packs a version and puts it on the list.
    void publish(const std::string& v, std::string_view permissions = kObserve, std::string_view fake = "", std::string_view more = "") {
        const std::string bytes = pack(make(tmp.path / ("package-" + v), v, permissions, fake, more));
        const std::string url = std::format("https://github.com/o/foo/releases/download/v{0}/foo-{0}-any.tar.gz", v);
        github.set(url, {200, bytes, {}});
        listed.push_back({v, std::string(permissions), url, bytes.size(), sha256_hex(bytes)});
        set_index();
    }
    void set_index(std::string_view revoked = "") {
        static int serial = 0;
        std::string versions;
        for (const Listed& l : listed) {
            versions += std::format(R"({}{{"version":"{}","protocol":1,"min_mpvx":"0.1.0","permissions":{},"assets":{{"any":{{"url":"{}","size":{},"sha256":"{}"}}}}}})",
                                    versions.empty() ? "" : ",", l.version, l.permissions, l.url, l.size, l.hash);
        }
        github.set_index(std::format(R"({{"index":1,"serial":{},"expires":"2100-01-01T00:00:00Z","plugins":[{{"id":"foo","name":"Foo","description":"d","repo":"o/foo","official":true,"versions":[{}],"revoked":[{}]}}]}})",
                                     ++serial, versions, revoked));
    }
    void set_release(const std::string& v, std::int64_t repository = 42) {
        const auto l = std::ranges::find(listed, v, &Listed::version);
        github.set("https://api.github.com/repos/o/foo", {200, std::format(R"({{"id":{}}})", repository), {}});
        github.set("https://api.github.com/repos/o/foo/releases/latest",
                   {200, std::format(R"({{"tag_name":"v{}","assets":[{{"name":"foo-{}-any.tar.gz","size":{},"digest":"sha256:{}","browser_download_url":"{}"}}]}})", v, v,
                                     l->size, l->hash, l->url), {}});
    }
    void start() {
        AppBridge app;
        app.notice = [this](PluginNotice n) { std::lock_guard lock(mu); notices.push_back(std::move(n.text)); };
        app.open_url = [this](std::string url) { std::lock_guard lock(mu); opened.push_back(std::move(url)); };
        host = std::make_shared<Host>(options, std::move(app));
        host->app_ready();
    }
    void restart_mpvx() {
        host->shutdown();
        host.reset();
        start();
    }
    void refresh() {
        const int before = github.requests("index.json.sig");
        if (host) host->shutdown();
        host.reset();
        start();
        host->refresh_catalog();
        REQUIRE(wait_until([&] { return github.requests("index.json.sig") > before && !host->catalog().loading; }));
    }
    PluginView view() const {
        const auto views = host->plugins();
        const auto it = std::ranges::find(views, std::string("foo"), &PluginView::id);
        return it == views.end() ? PluginView{} : *it;
    }
    bool running(std::string_view v) {
        return wait_until([&] { const PluginView now = view(); return now.version == v && now.state == PluginState::Ready; }, 10s);
    }
    bool blocked(BlockReason why) {
        return wait_until([&] { const PluginView now = view(); return now.state == PluginState::Blocked && now.reason == why; }, 10s);
    }
    bool noticed(std::string_view text) {
        return wait_until([&] {
            std::lock_guard lock(mu);
            return std::ranges::any_of(notices, [&](const std::string& n) { return n.contains(text); });
        });
    }
    Result<RepositoryInfo> repository(std::string_view repo = "o/foo") {
        std::promise<Result<RepositoryInfo>> p;
        host->repository_info(repo, [&p](Result<RepositoryInfo> r) { p.set_value(std::move(r)); });
        return p.get_future().get();
    }
    using Asked = Result<std::optional<Consent>>;
    Asked ask(const std::function<void(PluginHost::ConsentAnswer)>& how) {
        std::promise<Asked> p;
        how([&p](Asked a) { p.set_value(std::move(a)); });
        return p.get_future().get();
    }
    Asked install() {
        return ask([&](auto a) { host->install("foo", a); });
    }
    Asked install_unlisted() {
        return ask([&](auto a) { host->install_unlisted("o/foo", a); });
    }
    Result<void> approve(const Asked& a) {
        std::promise<Result<void>> p;
        host->approve((*a)->ticket, [&p](Result<void> r) { p.set_value(std::move(r)); });
        return p.get_future().get();
    }
    fs::path installed(std::string_view v) const { return options.data_dir / "plugins/foo" / v; }
    std::string received() const { return read_text(options.state_dir / "plugins/foo/received"); }
    Result<void> run(std::string command, CommandContext context = {.source = "player", .path = {}}) {
        std::promise<Result<void>> p;
        host->run_command("foo", std::move(command), std::move(context), [&p](Result<void> r) { p.set_value(std::move(r)); });
        return p.get_future().get();
    }
};

} // namespace

TEST_CASE("Install: from the list, update, update with more permissions, and remove", "[plugin][install]") {
    NEEDS_SANDBOX();
    Fixture f;
    f.publish("1.0.0");
    f.refresh();
    REQUIRE(f.host->catalog().available.size() == 1);
    REQUIRE(f.host->catalog().available[0].official);
    REQUIRE(f.host->catalog().installed.empty());
    const auto typed = f.ask([&](auto a) { f.host->install_unlisted("O/Foo", a); });  // the same to GitHub
    REQUIRE((*typed)->origin == PluginOrigin::Index);
    f.host->discard((*typed)->ticket);

    const auto asked = f.install();
    REQUIRE(asked);
    REQUIRE(*asked);
    REQUIRE((*asked)->name == "Foo");
    REQUIRE((*asked)->replaces.empty());
    REQUIRE((*asked)->permissions[0].text == "See what's playing");
    REQUIRE_FALSE((*asked)->permissions[0].added);
    REQUIRE(f.host->plugins().empty());  // not before the user agrees
    REQUIRE(f.approve(asked));
    REQUIRE(f.running("1.0.0"));
    REQUIRE(f.view().origin == PluginOrigin::Index);
    REQUIRE(f.view().isolated);
    REQUIRE(f.host->catalog().available.empty());
    REQUIRE(f.host->catalog().installed.size() == 1);
    REQUIRE(f.host->catalog().installed[0].official);
    REQUIRE_FALSE(f.approve(asked));  // once
    REQUIRE(*f.install() == std::nullopt);  // E-73: nothing to do

    f.publish("1.1.0");
    f.refresh();
    REQUIRE(f.running("1.0.0"));  // never without a click
    REQUIRE(f.view().update == "1.1.0");
    REQUIRE(*f.install() == std::nullopt);
    REQUIRE(f.running("1.1.0"));
    REQUIRE(f.view().update.empty());

    f.publish("1.2.0", R"(["player.observe","network"])");
    f.refresh();
    const auto more = f.install();
    REQUIRE((*more)->replaces == "1.1.0");
    REQUIRE((*more)->permissions[1].added);
    REQUIRE(f.running("1.1.0"));
    f.host->discard((*more)->ticket);
    REQUIRE_FALSE(f.approve(more));
    REQUIRE(f.approve(f.install()));
    REQUIRE(f.running("1.2.0"));
    REQUIRE(wait_until([&] { return !fs::exists(f.installed("1.0.0")); }));
    REQUIRE(fs::exists(f.installed("1.1.0")));  // to go back to

    f.restart_mpvx();
    REQUIRE(f.running("1.2.0"));
    f.host->remove("foo", true);
    REQUIRE(wait_until([&] { return f.host->plugins().empty() && !fs::exists(f.options.data_dir / "plugins/foo"); }));
    REQUIRE(wait_until([&] { return !fs::exists(f.options.state_dir / "plugins/foo"); }));
    REQUIRE(f.host->catalog().available.size() == 1);
    REQUIRE(f.host->catalog().installed.empty());
}

TEST_CASE("Install: what GitHub says about a plugin's repository", "[plugin][install]") {
    Fixture f;
    f.publish("1.0.0");
    const std::string api = "https://api.github.com/repos/o/foo";
    const std::string avatar = "https://avatars.githubusercontent.com/u/1?v=4";
    const std::string png = "\x89PNG\r\n\x1a\n...";
    const auto reply = [&](int stars, std::string_view picture) {
        return std::format(R"({{"name":"foo","owner":{{"login":"o","avatar_url":"{}"}},"stargazers_count":{}}})", picture, stars);
    };
    const fs::path copy = f.options.cache_dir / "repositories/o+foo.json";
    const auto age = [&] { fs::last_write_time(copy, fs::last_write_time(copy) - 25h); };
    f.github.set(api, {200, reply(1, avatar), {}});
    f.github.set(avatar + "&s=96", {200, png, {}});

    // Nothing without the list, and nothing that isn't on it.
    f.start();
    REQUIRE_FALSE(f.repository());
    f.refresh();
    REQUIRE_FALSE(f.repository("o/other"));
    REQUIRE(f.github.requests("api.github.com") == 0);

    const auto first = f.repository("O/Foo");  // the same to GitHub
    REQUIRE(first);
    REQUIRE(first->stars == 1);
    REQUIRE(first->avatar == f.options.cache_dir / "repositories/o+foo.png");
    REQUIRE(read_text(first->avatar) == png);

    // Kept for a day, also by the next mpvx.
    f.refresh();
    REQUIRE(f.repository()->stars == 1);
    REQUIRE(f.github.requests("api.github.com") == 1);
    age();
    f.github.set(api, {200, reply(2, "https://example.org/a.png"), {}});
    REQUIRE(f.repository()->stars == 2);
    REQUIRE(f.github.requests("example.org") == 0);
    REQUIRE(f.github.requests("api.github.com") == 2);

    // The old copy is better than nothing.
    age();
    f.github.set(api, {0, "", {}});
    REQUIRE(f.repository()->stars == 2);
    fs::remove(copy);
    REQUIRE(f.repository().error().user_message == "The server can't be reached.");
    f.github.set(api, {404, "", {}});
    REQUIRE(f.repository().error().user_message == "There is no such repository on GitHub.");
    f.github.set(api, {200, "<html>", {}});
    REQUIRE(f.repository().error().user_message == "GitHub's answer can't be read.");
    REQUIRE_FALSE(fs::exists(copy));

    // The last requests of the hour are for installing.
    const auto in_an_hour = std::to_string(std::chrono::duration_cast<std::chrono::seconds>((std::chrono::system_clock::now() + 1h).time_since_epoch()).count());
    f.github.set(api, {200, reply(3, avatar), {{"x-ratelimit-remaining", "9"}, {"x-ratelimit-reset", in_an_hour}}});
    REQUIRE(f.repository()->stars == 3);
    age();
    const int before = f.github.requests("api.github.com");
    REQUIRE(f.repository()->stars == 3);
    fs::remove(copy);
    REQUIRE(f.repository().error().user_message.starts_with("GitHub allows only a limited number of requests per hour."));
    REQUIRE(f.github.requests("api.github.com") == before);
}

TEST_CASE("Install: a version that doesn't start is undone", "[plugin][install]") {
    NEEDS_SANDBOX();
    Fixture f;
    f.publish("1.0.0");
    f.refresh();
    REQUIRE(f.approve(f.install()));
    REQUIRE(f.running("1.0.0"));
    f.publish("1.1.0", kObserve, R"("mode":"exits-early")");
    f.refresh();
    REQUIRE(f.running("1.0.0"));
    REQUIRE(*f.install() == std::nullopt);
    REQUIRE(f.noticed("Foo went back to version 1.0.0, because 1.1.0 didn't start."));
    REQUIRE(f.running("1.0.0"));
    f.restart_mpvx();
    REQUIRE(f.running("1.0.0"));

    // Its author has repaired the file, but kept the number: that one isn't the version that was left here.
    std::erase_if(f.listed, [](const Fixture::Listed& l) { return l.version == "1.1.0"; });
    f.publish("1.1.0");
    f.refresh();
    REQUIRE(f.view().update == "1.1.0");
    REQUIRE(*f.install() == std::nullopt);
    REQUIRE(f.running("1.1.0"));
    f.host->remove("foo", true);
    REQUIRE(wait_until([&] { return !fs::exists(f.options.data_dir / "plugins/foo") && !fs::exists(f.options.state_dir / "plugins/foo"); }));
    std::erase_if(f.listed, [](const Fixture::Listed& l) { return l.version == "1.1.0"; });
    f.set_index();
    f.refresh();
    REQUIRE(f.approve(f.install()));
    REQUIRE(f.running("1.0.0"));

    // The same for one that needs a newer Python.
    f.make(f.tmp.path / "p", "1.2.0");
    f.publish("1.2.0", kObserve, "", R"(,"run":{"runtime":"python3","entry":"main.py","min_version":"9.0"})");
    f.refresh();
    REQUIRE(f.running("1.0.0"));
    REQUIRE(*f.install() == std::nullopt);
    REQUIRE(f.noticed("because 1.2.0 didn't start."));
    REQUIRE(f.running("1.0.0"));
}

TEST_CASE("Install: over the version that comes with mpvx", "[plugin][install]") {
    NEEDS_SANDBOX();
    Fixture f;
    f.make(f.options.bundled_dir / "foo", "1.0.0");
    f.publish("1.1.0");
    f.refresh();
    REQUIRE(f.running("1.0.0"));
    REQUIRE_FALSE(f.view().removable);
    REQUIRE(f.view().update == "1.1.0");
    REQUIRE(*f.install() == std::nullopt);  // it asks for nothing new
    REQUIRE(f.running("1.1.0"));

    // E-74: a later mpvx brings a higher one.
    f.host->shutdown();
    f.make(f.options.bundled_dir / "foo", "1.2.0");
    f.start();
    REQUIRE(f.running("1.2.0"));
    f.host->shutdown();
    f.make(f.options.bundled_dir / "foo", "1.0.0");
    f.start();
    REQUIRE(f.running("1.1.0"));
    f.host->remove("foo", false);
    REQUIRE(f.running("1.0.0"));
}

TEST_CASE("Install: a withdrawn version stops, also one that comes with mpvx", "[plugin][install]") {
    NEEDS_SANDBOX();
    Fixture f;
    f.make(f.options.bundled_dir / "foo", "1.0.0");
    f.publish("1.0.0");
    f.start();
    REQUIRE(f.running("1.0.0"));
    f.set_index(R"("1.0.0")");
    f.host->refresh_catalog();
    REQUIRE(f.blocked(BlockReason::Revoked));
    REQUIRE(f.noticed("withdrawn"));
    f.restart_mpvx();  // from the saved list
    REQUIRE(f.blocked(BlockReason::Revoked));

    f.publish("1.0.1");
    f.set_index(R"("1.0.0")");
    f.refresh();
    REQUIRE(f.view().update == "1.0.1");
    REQUIRE(*f.install() == std::nullopt);
    REQUIRE(f.running("1.0.1"));
}

TEST_CASE("Install: tampered with", "[plugin][install]") {
    NEEDS_SANDBOX();
    Fixture f;
    f.publish("1.0.0");
    f.refresh();
    f.github.set(f.listed[0].url, {200, std::string(f.listed[0].size, 'x'), {}});
    const auto r = f.install();
    REQUIRE_FALSE(r);
    REQUIRE(r.error().user_message == install_error_text(InstallError::WrongHash));
    REQUIRE(f.host->plugins().empty());

    // Changed after it was installed, to ask for more: not without the user.
    f.listed.clear();  // the archive differs from the first one if a second has passed
    f.publish("1.0.0");
    f.refresh();
    REQUIRE(f.approve(f.install()));
    REQUIRE(f.running("1.0.0"));
    f.host->shutdown();
    f.make(f.installed("1.0.0"), "1.0.0", R"(["player.observe","network"])");
    f.start();
    REQUIRE(f.blocked(BlockReason::NotApproved));
    const auto again = f.ask([&](auto a) { f.host->review("foo", a); });
    REQUIRE((*again)->permissions[1].added);
    REQUIRE(f.approve(again));
    REQUIRE(f.running("1.0.0"));
}

TEST_CASE("Install: plugins.json is damaged", "[plugin][install]") {
    NEEDS_SANDBOX();
    Fixture f;
    f.publish("1.0.0");
    f.refresh();
    REQUIRE(f.approve(f.install()));
    REQUIRE(f.running("1.0.0"));
    f.host->allow_without_isolation("foo", true);
    REQUIRE(wait_until([&] { return f.view().allowed_without; }));
    f.host->shutdown();
    std::ofstream(f.options.state_dir / "plugins.json") << "{broken";
    f.start();
    REQUIRE(f.blocked(BlockReason::NotApproved));  // E-75
    REQUIRE_FALSE(f.view().allowed_without);       // E-76
    REQUIRE(fs::exists(f.options.state_dir / "plugins.json.bad"));
    REQUIRE(f.approve(f.ask([&](auto a) { f.host->review("foo", a); })));
    REQUIRE(f.running("1.0.0"));
}

TEST_CASE("Install: from a repository that isn't on the list", "[plugin][install]") {
    NEEDS_SANDBOX();
    Fixture f;
    f.publish("1.0.0");
    f.publish("1.1.0");
    f.github.set(std::string(FakeGithub::kIndex), {404, "", {}});
    f.set_release("1.0.0");
    f.start();
    REQUIRE_FALSE(f.ask([&](auto a) { f.host->install_unlisted("https://github.com/o/foo", a); }));
    const auto asked = f.install_unlisted();
    REQUIRE((*asked)->origin == PluginOrigin::Unlisted);
    REQUIRE(f.approve(asked));
    REQUIRE(f.running("1.0.0"));
    REQUIRE(f.view().isolated);
    REQUIRE(f.view().source == "o/foo");
    REQUIRE(f.view().can_allow);
    f.host->allow_without_isolation("foo", true);
    REQUIRE(wait_until([&] { return !f.view().isolated && f.view().state == PluginState::Ready; }));

    f.set_release("1.1.0");
    f.host->refresh_catalog();
    REQUIRE(wait_until([&] { return f.view().update == "1.1.0"; }));
    REQUIRE(*f.install() == std::nullopt);
    REQUIRE(f.running("1.1.0"));
    REQUIRE(f.view().isolated);  // the new code wasn't allowed to run without

    // The name of the repository belongs to someone else now.
    f.publish("1.2.0");
    f.github.set(std::string(FakeGithub::kIndex), {404, "", {}});
    f.set_release("1.2.0", 43);
    for (const auto& taken : {f.install(), f.install_unlisted()}) {
        REQUIRE_FALSE(taken);
        REQUIRE(taken.error().user_message == install_error_text(InstallError::RepositoryChanged));
    }
    REQUIRE(f.running("1.1.0"));

    // What is left after a removal isn't for that person either.
    f.host->remove("foo", false);
    REQUIRE(wait_until([&] { return f.host->plugins().empty(); }));
    const auto left = f.install_unlisted();
    REQUIRE_FALSE(left);
    REQUIRE(left.error().user_message.contains("an earlier o/foo, left its data in"));
    fs::remove_all(f.options.state_dir / "plugins/foo");
    const auto fresh = f.install_unlisted();
    REQUIRE((*fresh)->other_owner);  // so the window forgets the settings
    f.host->discard((*fresh)->ticket);
    f.set_release("1.2.0", 42);  // the owner that it had
    REQUIRE_FALSE((*f.install_unlisted())->other_owner);
}

TEST_CASE("Install: passwords don't go to another plugin with the same ID", "[plugin][install]") {
    NEEDS_SANDBOX();
    Fixture f;
    f.options.secrets_in_file = true;
    f.publish("1.0.0", R"(["secrets"])", R"("send":[{"id":1,"method":"secrets.set","params":{"key":"token","value":"of-the-first"}}])");
    f.publish("1.1.0", R"(["secrets"])", R"("send":[{"id":1,"method":"secrets.get","params":{"key":"token"}}])");
    f.github.set(std::string(FakeGithub::kIndex), {404, "", {}});
    f.set_release("1.0.0");
    f.start();
    REQUIRE(f.approve(f.install_unlisted()));
    REQUIRE(wait_until([&] { return f.received().contains(R"("id":1,"result":null)"); }));
    f.host->remove("foo", false);
    REQUIRE(wait_until([&] { return f.host->plugins().empty(); }));
    fs::remove_all(f.options.state_dir / "plugins/foo");  // as mpvx has told the user to do

    f.set_release("1.1.0", 43);
    REQUIRE(f.approve(f.install_unlisted()));
    REQUIRE(f.running("1.1.0"));
    REQUIRE(wait_until([&] { return f.received().contains(R"("id":1,)"); }));
    REQUIRE_FALSE(f.received().contains("of-the-first"));
}

TEST_CASE("Install: an update that makes a folder of another setting asks first", "[plugin][install]") {
    NEEDS_SANDBOX();
    Fixture f;
    f.options.settings["foo"] = {{"theme", std::string("/mnt")}};
    f.publish("1.0.0", kObserve, "",
              R"(,"settings":[{"key":"theme","kind":"choice","label":"Theme","options":[{"value":"off","label":"Off"},{"value":"/mnt","label":"On"}],"default":"off"}])");
    f.refresh();
    REQUIRE(f.approve(f.install()));
    REQUIRE(f.running("1.0.0"));
    f.publish("1.1.0", kObserve, "", R"(,"settings":[{"key":"theme","kind":"folder","label":"Theme"}])");
    f.refresh();
    REQUIRE(f.running("1.0.0"));
    const auto asked = f.install();
    REQUIRE((*asked)->permissions.back().text == "Read and change the folder /mnt");
    REQUIRE((*asked)->permissions.back().added);
    REQUIRE(f.running("1.0.0"));  // until the user agrees
}

TEST_CASE("Install: with the switch and the settings that the user has now", "[plugin][install]") {
    NEEDS_SANDBOX();
    Fixture f;
    // From an earlier installation, when mpvx was started.
    f.options.enabled["foo"] = false;
    f.options.settings["foo"] = {{"n", 4.0}};
    f.publish("1.0.0", kObserve, "", R"(,"settings":[{"key":"n","kind":"number","label":"N","min":1,"max":5,"step":1,"default":2}])");
    f.refresh();
    const auto asked = f.install();
    f.host->set_enabled("foo", true);
    f.host->set_settings("foo", {{"n", 3.0}});
    REQUIRE(f.approve(asked));
    REQUIRE(f.running("1.0.0"));
    REQUIRE(f.view().enabled);
    REQUIRE(wait_until([&] { return f.received().contains(R"("settings":{"n":3})"); }));
}

TEST_CASE("Settings: values reach the plugin, and a folder is a grant", "[plugin][install]") {
    NEEDS_SANDBOX();
    constexpr std::string_view settings =
        R"(,"settings":[{"key":"n","kind":"number","label":"N","min":1,"max":5,"step":1,"default":2},{"key":"dir","kind":"folder","label":"D"}])";
    Fixture f;
    f.make(f.options.bundled_dir / "foo", "1.0.0", kObserve, "", settings);
    f.options.settings["foo"] = {{"n", 9.0}, {"other", true}};
    f.start();
    REQUIRE(f.running("1.0.0"));
    REQUIRE(wait_until([&] { return f.received().contains(R"("settings":{"dir":"","n":2})"); }));
    REQUIRE(f.view().settings[0].problem == "must be a number from 1 to 5");
    f.host->set_settings("foo", {{"n", 3.0}});
    REQUIRE(wait_until([&] { return f.received().contains(R"("method":"settings.changed","params":{"values":{"dir":"","n":3}})"); }));

    // The sandbox shows a folder only from the next start on, which mpvx does by itself.
    // Not in /tmp, which can't be given to a plugin.
    const fs::path chosen = fs::read_symlink("/proc/self/exe").parent_path() / f.tmp.path.filename();
    fs::create_directories(chosen);
    const std::unique_ptr<const fs::path, void (*)(const fs::path*)> cleanup(&chosen, [](const fs::path* p) { fs::remove(*p); });
    f.host->set_settings("foo", {{"n", 3.0}, {"dir", chosen.string()}});
    REQUIRE(wait_until([&] { return f.received().contains(std::format(R"("settings":{{"dir":"{}","n":3}})", fs::canonical(chosen).string())); }));
    f.host->set_settings("foo", {{"dir", std::string("/usr/share")}});
    REQUIRE(wait_until([&] { return f.view().settings[1].problem.contains("system folders"); }));
    f.host->set_settings("foo", {{"dir", f.options.state_dir.string()}});
    REQUIRE(wait_until([&] { return f.view().settings[1].problem.contains("mpvx's own files"); }));
}

TEST_CASE("Commands: start the plugin, wait for it, and pass on its answer", "[plugin][install]") {
    constexpr std::string_view more = R"(,"activation":["command"],"links":["https://a.com/*"],"commands":[{"id":"go","label":"Go","contexts":["player"]}])";
    Fixture f;
    const auto start = [&](std::string_view answer) {
        f.options.dev = DevPlugin{f.make(f.tmp.path / "dev", "1.0.0", kObserve, answer, more), false};
        f.start();
    };
    start(R"("command":{"result":{"open_url":"https://a.com/page"}})");
    REQUIRE(f.run("go", {.source = "item", .path = "/videos/a.mkv"}));
    REQUIRE(f.received().contains(R"("method":"command.run","params":{"command":"go","args":{},"context":{"source":"item","item":")"));
    REQUIRE_FALSE(f.received().contains("/videos"));  // needs player.paths
    REQUIRE(f.opened == std::vector<std::string>{"https://a.com/page"});
    f.host->set_enabled("foo", false);
    const auto off = f.run("go");
    REQUIRE(off.error().user_message == "Foo: It is turned off.");
    f.host->shutdown();

    start(R"("command":{"result":{"open_url":"https://evil.org/?a.com"}})");
    REQUIRE(f.run("go"));
    REQUIRE(f.opened.size() == 1);
    f.host->shutdown();
    start(R"("command":{"error":{"code":-32603,"message":"x","data":{"user_message":"Not today."}}})");
    REQUIRE(f.run("go").error().user_message == "Not today.");
    f.host->shutdown();
    f.options.time_scale = 0.05;  // until mpvx gives up
    start(R"("mode":"exits-early")");
    REQUIRE(f.run("go").error().code == ErrorCode::Unavailable);
}

// --- mpvx --plugin-exec (§14.1) ------------------------------------------------------------------

namespace {

struct Program {
    int code{-1};
    std::string out, err;
};

// Runs exec_plugin() in a process of its own, as mpvx does. `kill_with`: a signal for that process,
// once the plugin has written something.
Program exec(const HostOptions& options, const std::string& id, const std::vector<std::string>& args, std::string_view input, int kill_with = 0) {
    int in[2], out[2], err[2];
    REQUIRE((::pipe2(in, O_CLOEXEC) == 0 && ::pipe2(out, O_CLOEXEC) == 0 && ::pipe2(err, O_CLOEXEC) == 0));
    (void)std::fflush(stdout);  // or the child has a copy of what Catch2 hasn't written yet
    const pid_t child = ::fork();
    if (child == 0) {
        ::dup2(in[0], 0);
        ::dup2(out[1], 1);
        ::dup2(err[1], 2);
        // This process never calls exec(), so O_CLOEXEC does nothing here. With the other end of
        // `in` open, the plugin would wait for the end of its input for ever.
        for (const int* pipe : {in, out, err}) {
            ::close(pipe[0]);
            ::close(pipe[1]);
        }
        ::signal(SIGTERM, SIG_DFL);  // Catch2 has its own
        ::_exit(exec_plugin(id, args, options));
    }
    ::close(in[0]);
    ::close(out[1]);
    ::close(err[1]);
    Program p;
    const auto read_all = [](int fd, std::string& to, bool once = false) {
        std::array<char, 4096> bytes{};
        for (ssize_t n = 0; (n = ::read(fd, bytes.data(), bytes.size())) > 0;) {
            to.append(bytes.data(), static_cast<std::size_t>(n));
            if (once) return;
        }
        ::close(fd);
    };
    REQUIRE(::write(in[1], input.data(), input.size()) == static_cast<ssize_t>(input.size()));
    if (kill_with == 0) {
        ::close(in[1]);
    } else {
        read_all(out[0], p.out, true);
        ::kill(child, kill_with);
    }
    read_all(out[0], p.out);  // ends when no process has the pipe any more
    read_all(err[0], p.err);
    if (kill_with != 0) ::close(in[1]);
    int status = 0;
    REQUIRE(::waitpid(child, &status, 0) == child);
    if (WIFEXITED(status)) p.code = WEXITSTATUS(status);
    return p;
}

} // namespace

TEST_CASE("Exec: an installed plugin as a program", "[plugin][install][exec]") {
    NEEDS_SANDBOX();
    Fixture f;
    f.publish("1.0.0");
    f.refresh();
    REQUIRE(f.approve(f.install()));
    REQUIRE(f.running("1.0.0"));
    f.host->shutdown();
    f.host.reset();

    const Program good = exec(f.options, "foo", {"--stdio", "two words", ""}, "hello\nbye\n");
    INFO(good.err);
    REQUIRE(good.code == 7);
    REQUIRE(good.out == "[\"--stdio\", \"two words\", \"\"]\nHELLO\nBYE\n");  // nothing of mpvx's
    REQUIRE(good.err == "to stderr\n");

    // However mpvx ends, the plugin ends too: its end of the pipe closes.
    for (const int signal : {SIGTERM, SIGKILL}) REQUIRE(exec(f.options, "foo", {"--stdio"}, "", signal).out == "[\"--stdio\"]\n");

    const auto refused = [&](const HostOptions& options, const std::string& id, std::string_view why) {
        const Program p = exec(options, id, {"--stdio"}, "");
        INFO(p.err);
        REQUIRE(p.code == 3);  // E-79
        REQUIRE(p.out.empty());
        REQUIRE(p.err.starts_with("mpvx: "));
        REQUIRE(p.err.contains(why));
    };
    refused(f.options, "bar", "isn't installed");
    HostOptions off = f.options;
    off.enabled["foo"] = false;
    refused(off, "foo", "turned off");
    HostOptions without = f.options;
    without.bwrap = "/nonexistent";
    refused(without, "foo", "bubblewrap");
    (void)Registry(f.options.state_dir).update([](PluginsFile& file) { file.plugins["foo"].approved.clear(); });
    refused(f.options, "foo", "approval");
}
