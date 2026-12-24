// Library folders and videos of plugins in the app: the user's list, the banner, errors and links
// (docs/plugin-system-spec.md §8.4, §9.1, §12.3).
#include "app/plugin_sources.hpp"
#include "support/plugin_ui.hpp"
#include "support/schemes.hpp"

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace mpvx;
using plugin::LibraryFolderView;
using Is = LibraryFolderView::State;
using Fix = LibraryFolderView::Fix;
using Texts = std::vector<std::string>;

namespace {

LibraryFolderView folder(Is state, Fix fix = Fix::None) {
    LibraryFolderView f;
    f.state = state;
    f.fix = fix;
    f.plugin = "videos";
    f.plugin_name = "Videos";
    f.name = "Films";
    f.detail = "me@example.com";
    return f;
}

struct Harness {
    test::SchemeGuard schemes{"vid", "videos"};
    slint::ComponentHandle<MainWindow> ui = (ensure_slint_testing_backend(), MainWindow::create());
    std::shared_ptr<ConfigStore> store;
    std::shared_ptr<test::FakeHost> host = std::make_shared<test::FakeHost>();
    std::shared_ptr<app::PluginSources> sources;
    plugin::AppBridge bridge;
    Texts said;  // what the user sees, and what mpvx does
    std::vector<std::function<void()>> posted, buttons;
    int rescans{0};

    explicit Harness(const std::string& roots = "") : store(std::make_shared<ConfigStore>(parse_config("[library]\nroots = [" + roots + "]\n"), "/nonexistent-mpvx-test/config.toml")) {
        const auto say = [this](std::string verb) { return [this, verb](const std::string& what) { said.push_back(verb + " " + what); }; };
        sources = app::PluginSources::create(store, {.default_root = [] { return std::string("/home/me/Videos"); },
                                                     .rescan = [this] { ++rescans; },
                                                     .described = [this] { said.emplace_back("described"); },
                                                     .notice = say("notice"),
                                                     .toast =
                                                         [this](const std::string& text, const std::string& button, std::function<void()> fn) {
                                                             said.push_back("toast " + text + " [" + button + "]");
                                                             buttons.push_back(std::move(fn));
                                                         },
                                                     .show_plugin = say("show"),
                                                     .install = say("install"),
                                                     .turn_on = say("on"),
                                                     .play = say("play"),
                                                     .post = [this](std::function<void()> fn) { posted.push_back(std::move(fn)); }});
        sources->bridge(bridge);
    }
    void attach() {
        sources->attach(slint::ComponentWeakHandle(ui), host);
        said.clear();
    }
    void pump() {
        for (const auto& fn : std::exchange(posted, {})) fn();
    }
    [[nodiscard]] const PluginUi& g() const { return ui->global<PluginUi>(); }
    [[nodiscard]] Texts banner() const { return {std::string(g().get_banner_text()), std::string(g().get_banner_button())}; }
    [[nodiscard]] Texts roots() const { return store->config().library.roots; }
};

} // namespace

TEST_CASE("Folder banner: what it says in every state", "[plugin][sources]") {
    using app::folder_banner;
    REQUIRE(folder_banner(folder(Is::Ready)).text.empty());
    REQUIRE(folder_banner(folder(Is::Connecting)).text.empty());
    REQUIRE(folder_banner(folder(Is::Offline)).text == "Films can't be reached.");
    REQUIRE(folder_banner(folder(Is::NeedsSignIn)).text == "Films · me@example.com needs to sign in again.");
    REQUIRE(folder_banner(folder(Is::Missing)).text == "Films isn't there any more.");
    LibraryFolderView f = folder(Is::Missing, Fix::TurnOn);
    f.message = "Videos is turned off.";
    REQUIRE(folder_banner(f) == app::FolderBanner{"Videos is turned off.", "Turn on"});
    f.fix = Fix::Install;
    REQUIRE(folder_banner(f).button == "Install");
    f.fix = Fix::ShowPlugin;
    REQUIRE(folder_banner(f).button == "Show");
    f = folder(Is::NeedsSignIn);
    f.message = "The account was removed.";
    f.action = plugin::ErrorAction{"Reconnect", "connect", "", false};
    REQUIRE(folder_banner(f) == app::FolderBanner{"Videos: The account was removed.", "Reconnect"});
}

TEST_CASE("Folder banner: the first folder that needs something, and its button", "[ui][plugin][sources]") {
    Harness h(R"("vid://a/folder/ready", "/home/me/Videos", "vid://a/folder/off", "vid://a/folder/login")");
    h.host->folders["vid://a/folder/ready"] = folder(Is::Ready);
    LibraryFolderView off = folder(Is::Missing, Fix::TurnOn);
    off.message = "Videos is turned off.";
    h.host->folders["vid://a/folder/off"] = off;
    LibraryFolderView login = folder(Is::NeedsSignIn);
    login.action = plugin::ErrorAction{"Reconnect", "connect", R"({"id":2})", false};
    h.host->folders["vid://a/folder/login"] = login;
    h.attach();
    REQUIRE(h.banner() == Texts{"Videos is turned off.", "Turn on"});
    h.g().invoke_banner_clicked();
    REQUIRE(h.said == Texts{"on videos"});

    h.g().invoke_banner_closed();  // not now: the next one
    REQUIRE(h.banner() == Texts{"Films · me@example.com needs to sign in again.", "Reconnect"});
    h.g().invoke_banner_clicked();
    REQUIRE(h.host->calls == Texts{"run videos connect error vid://a/folder/login"});
    REQUIRE(h.host->contexts.at(0).folder);
    REQUIRE(h.host->contexts.at(0).args == R"({"id":2})");
    h.host->answers.at(0)(plugin::fail(plugin::ErrorCode::Internal, "x", "That didn't work."));
    h.pump();
    REQUIRE(h.said.back() == "notice That didn't work.");

    // Fixed, and then something else: it is shown again.
    h.host->folders["vid://a/folder/off"] = folder(Is::Ready);
    h.host->folders["vid://a/folder/login"] = folder(Is::Ready);
    h.bridge.sources_changed();
    h.bridge.sources_changed();
    REQUIRE(h.posted.size() == 1);  // however often it changes
    h.pump();
    REQUIRE(h.banner() == Texts{"", ""});
    REQUIRE(h.rescans == 1);  // the one at the start: at most once per second
    h.host->folders["vid://a/folder/off"] = folder(Is::Offline);
    h.bridge.sources_changed();
    h.pump();
    REQUIRE(h.banner() == Texts{"Films can't be reached.", ""});
    REQUIRE(h.rescans == 1);
    h.g().invoke_banner_clicked();
}

TEST_CASE("Folder banner: several folders with the same problem are closed at once", "[ui][plugin][sources]") {
    Harness h(R"("vid://a/folder/1", "vid://a/folder/2", "vid://a/folder/3")");
    LibraryFolderView off = folder(Is::Missing, Fix::TurnOn);
    off.message = "Videos is turned off.";
    for (const char* name : {"1", "2"}) {
        off.name = name;
        h.host->folders[std::string("vid://a/folder/") + name] = off;
    }
    h.host->folders["vid://a/folder/3"] = folder(Is::Offline);
    h.attach();
    REQUIRE(h.banner() == Texts{"Videos is turned off.", "Turn on"});
    h.g().invoke_banner_closed();
    REQUIRE(h.banner() == Texts{"Films can't be reached.", ""});
    h.g().invoke_banner_closed();
    REQUIRE(h.banner() == Texts{"", ""});  // and not the first one again
    h.g().invoke_banner_closed();  // a late click
}

TEST_CASE("Library folders of plugins: added to the user's list and removed from it", "[ui][plugin][sources]") {
    Harness h;
    h.attach();
    REQUIRE(h.bridge.library_roots().empty());
    // On the host's thread, which asks again at once.
    std::thread([&] {
        h.bridge.change_library_roots({"vid://a/folder/films"}, {});
        REQUIRE(h.bridge.library_roots() == Texts{"vid://a/folder/films"});
    }).join();
    REQUIRE(h.roots().empty());
    h.pump();
    REQUIRE(h.roots() == Texts{"/home/me/Videos", "vid://a/folder/films"});  // an empty list means this folder
    REQUIRE(h.bridge.library_roots() == h.roots());
    REQUIRE(h.host->calls == Texts{"sync"});
    h.bridge.change_library_roots({"vid://a/folder/films", "vid://a/folder/series"}, {});
    h.pump();
    h.bridge.change_library_roots({}, {"vid://a/folder/films", "vid://a/folder/unknown"});
    h.pump();
    REQUIRE(h.roots() == Texts{"/home/me/Videos", "vid://a/folder/series"});
}

TEST_CASE("Library folders of plugins: described in Settings", "[ui][plugin][sources]") {
    Harness h;
    REQUIRE_FALSE(h.sources->describe("vid://a/folder/films"));  // nothing is known yet
    h.attach();
    h.host->folders["vid://a/folder/films"] = folder(Is::Ready);
    auto d = h.sources->describe("vid://a/folder/films");
    REQUIRE(d);
    REQUIRE(d->name == "Films");
    REQUIRE(d->detail == "Videos · me@example.com");
    REQUIRE(d->usable);
    h.host->folders["vid://a/folder/films"] = folder(Is::Missing);
    d = h.sources->describe("vid://a/folder/films");
    REQUIRE_FALSE(d->usable);
    REQUIRE(d->detail == "Films isn't there any more.");
    REQUIRE_FALSE(h.sources->describe("gdrive://a/root"));  // Drive describes its own
    REQUIRE_FALSE(h.sources->describe("/home/me/Videos"));
}

TEST_CASE("Videos of plugins: why one can't be opened, and what helps", "[ui][plugin][sources]") {
    Harness h;
    h.attach();
    h.host->folders["vid://a/file/1"] = folder(Is::Ready);
    REQUIRE_FALSE(h.sources->explain_error("/home/me/a.mkv"));
    REQUIRE_FALSE(h.sources->explain_error("vid://a/file/1"));  // the plugin says nothing
    plugin::Error e;
    e.code = plugin::ErrorCode::Unavailable;
    e.message = "http 503";
    h.host->stream_error = e;
    REQUIRE(h.sources->explain_error("vid://a/file/1"));
    REQUIRE(h.said.back() == "notice Couldn't open this video (http 503).");
    e.user_message = "This file may be harmful.";
    e.action = plugin::ErrorAction{"Play anyway", "allow", R"({"file":"1"})", false};
    h.host->stream_error = e;
    REQUIRE(h.sources->explain_error("vid://a/file/1"));
    REQUIRE(h.said.back() == "toast This file may be harmful. [Play anyway]");
    h.buttons.at(0)();
    REQUIRE(h.host->calls == Texts{"run videos allow error vid://a/file/1"});
    REQUIRE(h.host->contexts.at(0).args == R"({"file":"1"})");
    h.host->answers.at(0)({});
    h.pump();
    REQUIRE(h.said.back() == "play vid://a/file/1");

    LibraryFolderView off = folder(Is::Missing, Fix::TurnOn);
    off.message = "Videos is turned off.";
    h.host->folders["vid://a/file/1"] = off;
    REQUIRE(h.sources->explain_error("vid://a/file/1"));
    REQUIRE(h.said.back() == "toast Videos is turned off. [Turn on]");
    h.buttons.at(1)();
    REQUIRE(h.said.back() == "on videos");
}

TEST_CASE("Links of plugins: a video plays, a folder joins the library", "[ui][plugin][sources]") {
    Harness h(R"("/home/me/Videos")");
    h.attach();
    int others = 0;
    const auto open = [&](plugin::Result<plugin::OpenedLink> answer) {
        h.sources->open_link("https://example.com/x", [&] { ++others; });
        h.host->links.back()(std::move(answer));
        h.pump();
    };
    open(plugin::fail(plugin::ErrorCode::NotFound, "no plugin plays such links"));
    REQUIRE(others == 1);
    REQUIRE(h.said.empty());
    open(plugin::OpenedLink{"vid://a/file/1", "Film", false});
    REQUIRE(h.said.back() == "play vid://a/file/1");
    open(plugin::OpenedLink{"vid://a/folder/films", "Films", true});
    REQUIRE(h.said.back() == "notice Added \"Films\" to your library.");
    REQUIRE(h.roots() == Texts{"/home/me/Videos", "vid://a/folder/films"});
    open(plugin::OpenedLink{"vid://a/folder/films", "Films", true});
    REQUIRE(h.said.back() == "notice This folder is already in your library.");
    std::vector<std::string> many = h.roots();
    for (int i = 0; many.size() < kMaxLibraryRoots; ++i) many.push_back("/videos/" + std::to_string(i));
    (void)h.store->set(*find_config_field("library", "roots"), many);
    REQUIRE(h.roots().size() == kMaxLibraryRoots);
    open(plugin::OpenedLink{"vid://a/folder/more", "More", true});
    REQUIRE(h.said.back() == "notice At most 32 library folders.");
    open(plugin::fail(plugin::ErrorCode::NotFound, "gone", "This video doesn't exist any more."));
    REQUIRE(h.said.back() == "notice This video doesn't exist any more.");
    REQUIRE(others == 1);
}
