// plugins.json and the runtime folders (docs/plugin-system-spec.md §7.1, §11.5, E-75).
#include "plugin/instance.hpp"
#include "plugin/registry.hpp"
#include "support/test_util.hpp"

#include <catch2/catch_test_macros.hpp>

#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace mpvx;
using namespace mpvx::plugin;
using mpvx::test::TempDir;
namespace fs = std::filesystem;

namespace {

const SchemeRule kFoo{"foo", "foo://{space}/file/{id}", "foo://{space}/folder/{id}", {}, "foo:{id}", "foo"};

unsigned mode_of(const fs::path& p) {
    struct stat st{};
    return ::stat(p.c_str(), &st) == 0 ? st.st_mode & 0777 : 0;
}

} // namespace

TEST_CASE("plugins.json: changes are kept, private, and readable again", "[plugin][registry]") {
    TempDir tmp("registry");
    const Registry r(tmp.path / "state");
    REQUIRE(r.load() == PluginsFile{});
    PluginRecord foo;
    foo.failed_version = "1.0.0";
    foo.autostart = true;
    foo.active = "1.1.0";
    foo.previous = "1.0.0";
    foo.trial = true;
    foo.repo = "owner/foo";
    foo.repository = 123456789012;
    foo.approved = {"network", "stream:example.org"};
    foo.suggested = {"foo://1/top"};
    foo.cookies = {"youtube.com firefox"};
    REQUIRE(r.update([&](PluginsFile& f) {
        f.schemes.push_back(kFoo);
        f.plugins["foo"] = foo;
        f.index_serial = 42;
    }));
    const PluginsFile saved = r.load();
    REQUIRE(saved.salt.size() == 32);
    REQUIRE(saved.schemes == std::vector{kFoo});
    REQUIRE(saved.plugins.at("foo") == foo);
    REQUIRE(saved.index_serial == 42);
    REQUIRE(mode_of(tmp.path / "state/plugins.json") == 0600);
    // The salt never changes: item IDs depend on it.
    REQUIRE(r.update([](PluginsFile& f) { f.plugins.clear(); }));
    REQUIRE(r.load().salt == saved.salt);

    const SchemeTable table = saved_schemes(saved);
    REQUIRE(table.parse("foo://a/file/b"));
    REQUIRE(table.parse("gdrive://a/file/b"));
}

TEST_CASE("plugins.json: windows that change it at the same time lose nothing", "[plugin][registry]") {
    TempDir tmp("registry-race");
    std::atomic<int> written{0};
    {
        std::vector<std::jthread> windows;
        for (int w = 0; w < 4; ++w) {
            windows.emplace_back([&, w] {
                const Registry r(tmp.path);
                for (int i = 0; i < 10; ++i) {
                    if (r.update([&](PluginsFile& f) { f.plugins[std::format("p{}-{}", w, i)].autostart = true; })) ++written;
                }
            });
        }
    }
    REQUIRE(written == 40);
    REQUIRE(Registry(tmp.path).load().plugins.size() == 40);
}

TEST_CASE("plugins.json: a damaged file is put aside", "[plugin][registry]") {  // E-75
    TempDir tmp("registry-bad");
    for (const char* text : {"{", "[]", R"({"plugins":{"foo":{"no_isolation":"yes"}}})", ""}) {
        std::ofstream(tmp.path / "plugins.json") << text;
        const Registry r(tmp.path);
        REQUIRE(r.load() == PluginsFile{});
        REQUIRE_FALSE(fs::exists(tmp.path / "plugins.json"));
        REQUIRE(test::read_text(tmp.path / "plugins.json.bad") == text);
        REQUIRE(r.update([](PluginsFile&) {}));  // works again
        REQUIRE(r.load().salt.size() == 32);
    }
}

TEST_CASE("plugins.json: a file that can't be opened isn't replaced", "[plugin][registry]") {
    if (::geteuid() == 0) SKIP("root can open every file");
    const TempDir tmp("registry");
    const Registry r(tmp.path);
    REQUIRE(r.update([](PluginsFile& f) { f.plugins["foo"].autostart = true; }));
    const fs::path file = tmp.path / "plugins.json";
    const std::string before = mpvx::test::read_text(file);
    fs::permissions(file, fs::perms::none);
    REQUIRE(r.load().plugins.empty());
    REQUIRE_FALSE(r.update([](PluginsFile& f) { f.plugins["bar"].autostart = true; }));
    REQUIRE_FALSE(fs::exists(tmp.path / "plugins.json.bad"));
    fs::permissions(file, fs::perms::owner_read | fs::perms::owner_write);
    REQUIRE(mpvx::test::read_text(file) == before);
    REQUIRE(r.load().plugins.contains("foo"));
}

TEST_CASE("plugins.json: a wrong or taken scheme is left out", "[plugin][registry]") {
    SchemeRule reserved = kFoo;
    reserved.scheme = "https";
    SchemeRule taken = kFoo;
    taken.scheme = "gdrive";
    const SchemeTable table = saved_schemes({"", {reserved, taken, kFoo}, {}});
    REQUIRE(table.rules().size() == 2);
    REQUIRE(table.known_scheme("foo://"));
}

TEST_CASE("Runtime folders: private, one per window, and cleaned up", "[plugin][instance]") {
    TempDir tmp("instance");
    const fs::path root = tmp.path / "mpvx";
    auto a = std::make_unique<Instance>(root);
    const Instance b(root);
    REQUIRE(a->id() != b.id());
    REQUIRE(a->prepare("foo") == root / "foo");
    REQUIRE(const_cast<Instance&>(b).prepare("foo") == root / "foo");
    for (const fs::path& p : {root, root / "foo", root / "foo" / a->id(), root / "foo" / b.id()}) REQUIRE(mode_of(p) == 0700);

    // Left by a window that was killed.
    fs::create_directories(root / "foo/dead0000");
    std::ofstream(root / "foo/dead0000/socket") << "x";
    REQUIRE(a->prepare("foo"));
    REQUIRE_FALSE(fs::exists(root / "foo/dead0000"));
    REQUIRE(fs::exists(root / "foo" / b.id()));

    const std::string id = a->id();
    REQUIRE(a->prepare(".subtitles") == root / ".subtitles");  // mpvx's own
    REQUIRE(fs::exists(root / ".subtitles" / id));
    a.reset();
    REQUIRE_FALSE(fs::exists(root / "foo" / id));
    REQUIRE_FALSE(fs::exists(root / ".subtitles" / id));
    REQUIRE(fs::exists(root / "foo" / b.id()));
}

TEST_CASE("Runtime folders: a link in their place is refused", "[plugin][instance]") {
    TempDir tmp("instance-link");
    fs::create_directories(tmp.path / "elsewhere");
    fs::create_directories(tmp.path / "mpvx");
    fs::create_directory_symlink(tmp.path / "elsewhere", tmp.path / "mpvx/foo");
    Instance a(tmp.path / "mpvx");
    const auto r = a.prepare("foo");
    REQUIRE_FALSE(r);
    REQUIRE(r.error().contains("isn't a folder of yours"));
    REQUIRE(fs::is_empty(tmp.path / "elsewhere"));
}
