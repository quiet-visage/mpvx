// Unpacking and storing plugins (docs/plugin-system-spec.md §11.4, §11.5, E-71…E-73). The archives are
// made with Python and unpacked with the real tar in the real sandbox.
#include "plugin/installer.hpp"
#include "plugin/isolation.hpp"
#include "support/test_util.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <vector>

using namespace mpvx::plugin;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

const SandboxTools kTools{MPVX_PLUGIN_LAUNCH, "/usr/bin/bwrap"};

struct Fixture {
    mpvx::test::TempDir tmp{"installer"};
    fs::path archive = tmp.path / "a.tar.gz";
    fs::path staging = tmp.path / "staging";
    Fixture() { fs::create_directories(staging); }

    // `body` adds to `t`, an open tarfile; `add(name, data)`, `special(name, type, link)`.
    void make(std::string_view body) const {
        const fs::path script = tmp.path / "make.py";
        std::ofstream(script) << R"(import io, sys, tarfile
t = tarfile.open(sys.argv[1], "w:gz", compresslevel=1)
def add(name, data=b"x", mode=0o644):
    i = tarfile.TarInfo(name); i.size = len(data); i.mode = mode
    t.addfile(i, io.BytesIO(data))
def special(name, kind, link=""):
    i = tarfile.TarInfo(name); i.type = kind; i.linkname = link
    t.addfile(i)
def manifest(version="1.0.0"):
    add("mpvx-plugin.json", ('{"manifest":1,"id":"foo","name":"Foo","version":"%s","protocol":1,"run":{"runtime":"python3","entry":"main.py"},"permissions":["player.observe"]}' % version).encode())
    add("main.py", b"pass\n", 0o755)
)" << body << "\nt.close()\n";
        REQUIRE(std::system(std::format("python3 -I '{}' '{}'", script.string(), archive.string()).c_str()) == 0);
    }
    [[nodiscard]] std::string install(const InstallLimits& limits = {}) const {
        if (const auto r = unpack(archive, staging, kTools, limits); !r) return std::format("unpack {}", static_cast<int>(r.error()));
        const auto m = check_unpacked(staging, limits);
        return m ? m->id : std::format("check {}", static_cast<int>(m.error()));
    }
    [[nodiscard]] std::size_t left() const { return static_cast<std::size_t>(std::distance(fs::directory_iterator(staging), {})); }
};
std::string unpack_fails(InstallError e) { return std::format("unpack {}", static_cast<int>(e)); }
std::string check_fails(InstallError e) { return std::format("check {}", static_cast<int>(e)); }

bool sandbox_works() {
    static const bool works = [] {
        const mpvx::test::TempDir d("sandbox");
        SandboxSpec spec{.id = "check", .instance = "i", .plugin_dir = d.path / "p", .state_dir = d.path / "s", .cache_data_dir = d.path / "c",
                         .run_dir = d.path / "r", .command = {}, .read_write = {}, .read_only = {}};
        for (const auto& p : {spec.plugin_dir, spec.state_dir, spec.cache_data_dir, spec.run_dir}) fs::create_directories(p);
        return !check_isolation(kTools.launcher, kTools.bwrap, spec, nullptr);
    }();
    return works;
}
#define NEEDS_SANDBOX() \
    if (!sandbox_works()) SKIP("bwrap can't isolate programs on this system")

} // namespace

TEST_CASE("Installer: unpacks a package and gives its files ordinary permissions", "[plugin][installer]") {
    NEEDS_SANDBOX();
    const Fixture f;
    f.make("manifest(); add('./lib/a.py', b'1', 0o4777); add('lib/b.py', b'2', 0o000)");
    REQUIRE(f.install() == "foo");
    const auto mode = [&](const char* p) { return static_cast<unsigned>(fs::status(f.staging / p).permissions()); };
    REQUIRE(mode("main.py") == 0755);
    REQUIRE(mode("lib") == 0755);
    REQUIRE(mode("lib/a.py") == 0755);
    REQUIRE(mode("lib/b.py") == 0644);
}

TEST_CASE("Installer: what a package may not contain", "[plugin][installer]") {
    NEEDS_SANDBOX();
    struct Case {
        const char* body;
        std::string expected;
    };
    for (const auto& [body, expected] : std::vector<Case>{
             {"manifest(); special('l', tarfile.SYMTYPE, '/etc/passwd')", check_fails(InstallError::ForbiddenEntry)},
             {"manifest(); special('l', tarfile.LNKTYPE, 'main.py')", check_fails(InstallError::ForbiddenEntry)},
             {"manifest(); special('p', tarfile.FIFOTYPE)", check_fails(InstallError::ForbiddenEntry)},
             {"manifest(); add('bad\\udcff')", check_fails(InstallError::ForbiddenEntry)},
             {"add('foo/mpvx-plugin.json')", check_fails(InstallError::BadManifest)},
             {"add('mpvx-plugin.json', b'{}')", check_fails(InstallError::BadManifest)},
             {"", check_fails(InstallError::BadManifest)},
             {"manifest(); add('../escaped')", unpack_fails(InstallError::BadArchive)},
         }) {
        const Fixture f;
        CAPTURE(body);
        f.make(body);
        REQUIRE(f.install() == expected);
        REQUIRE_FALSE(fs::exists(f.tmp.path / "escaped"));
    }
    // A link out of the folder, and a file through it.
    const Fixture f;
    f.make(std::format("manifest(); special('out', tarfile.SYMTYPE, '{}'); add('out/planted')", f.tmp.path.string()));
    REQUIRE(f.install() != "foo");
    REQUIRE_FALSE(fs::exists(f.tmp.path / "planted"));
    std::ofstream(f.archive) << "not an archive";
    REQUIRE(f.install() == unpack_fails(InstallError::BadArchive));
}

TEST_CASE("Installer: a folder can't hide what is in it from the limits", "[plugin][installer]") {
    NEEDS_SANDBOX();
    for (const char* mode : {"0o000", "0o300", "0o444", "0o600"}) {
        const Fixture f;
        CAPTURE(mode);
        f.make(std::format("manifest()\ni = tarfile.TarInfo('d'); i.type = tarfile.DIRTYPE; i.mode = {}\nt.addfile(i)\nfor n in range(60): add('d/f%d' % n)", mode));
        const std::string r = f.install({.bytes = 4u << 20, .files = 50, .time = 20s});
        remove_tree(f.staging);
        REQUIRE((r == unpack_fails(InstallError::ForbiddenEntry) || r == unpack_fails(InstallError::TooManyFiles)));
    }
}

TEST_CASE("Installer: the package's folder doesn't look like one that was left over", "[plugin][installer]") {
    NEEDS_SANDBOX();
    const Fixture f;
    f.make("i = tarfile.TarInfo('.'); i.type = tarfile.DIRTYPE; i.mode = 0o755; i.mtime = 1000\nt.addfile(i)\nmanifest()");  // tar -C folder -cz .
    REQUIRE(f.install() == "foo");
    REQUIRE(fs::file_time_type::clock::now() - fs::last_write_time(f.staging) < 1h);
}

TEST_CASE("Installer: stops a package that is too large, has too many files or takes too long", "[plugin][installer]") {
    NEEDS_SANDBOX();
    const InstallLimits small{.bytes = 4u << 20, .files = 50, .time = 20s};
    const Fixture one;
    one.make("manifest(); add('big', bytes(8 << 20))");
    const std::string r = one.install(small);
    REQUIRE((r == unpack_fails(InstallError::TooLarge) || r == unpack_fails(InstallError::BadArchive)));
    REQUIRE((!fs::exists(one.staging / "big") || fs::file_size(one.staging / "big") <= (4u << 20) + 512));

    const Fixture many;
    many.make("manifest()\nfor i in range(12): add('f%d' % i, bytes(1 << 20))");
    REQUIRE(many.install(small) == unpack_fails(InstallError::TooLarge));

    const Fixture files;
    files.make("manifest()\nfor i in range(80): add('f%d' % i, b'')");
    REQUIRE(files.install(small) == unpack_fails(InstallError::TooManyFiles));

    // tar waits for a pipe that nobody writes to.
    const Fixture slow;
    REQUIRE(std::system(std::format("mkfifo '{}'", slow.archive.string()).c_str()) == 0);
    const auto start = std::chrono::steady_clock::now();
    REQUIRE(slow.install({.time = 300ms}) == unpack_fails(InstallError::TimedOut));
    std::atomic<bool> cancel{true};
    REQUIRE_FALSE(unpack(slow.archive, slow.staging, kTools, {}, &cancel));
    REQUIRE(std::chrono::steady_clock::now() - start < 10s);
}

TEST_CASE("Plugin store: a version that runs isn't deleted", "[plugin][installer]") {
    const mpvx::test::TempDir tmp("store");
    const PluginStore store(tmp.path);
    for (const char* v : {"1.0.0", "1.1.0", "1.2.0"}) fs::create_directories(store.folder("foo", v) / "lib");
    {
        const InUse here(store.folder("foo", "1.0.0")), there(store.folder("foo", "1.0.0"));  // in two windows
        store.prune("foo", "1.2.0", "1.1.0");
        store.remove_version("foo", "1.0.0");
        REQUIRE(fs::exists(store.folder("foo", "1.0.0") / "lib"));
    }
    store.prune("foo", "1.2.0", "1.1.0");
    REQUIRE_FALSE(fs::exists(store.folder("foo", "1.0.0")));
    REQUIRE(fs::exists(store.folder("foo", "1.1.0")));
    const InUse here(store.folder("foo", "1.2.0"));
    store.remove("foo");  // the user doesn't want it at all
    REQUIRE_FALSE(fs::exists(tmp.path / "foo"));
}

TEST_CASE("Installer: nothing is unpacked without isolation", "[plugin][installer]") {
    const Fixture f;
    f.make("manifest()");
    REQUIRE(unpack(f.archive, f.staging, {MPVX_PLUGIN_LAUNCH, ""}).error() == InstallError::NoIsolation);
    REQUIRE(f.left() == 0);
    const auto argv = unpack_argv("/a.tar.gz", "/s", {});
    REQUIRE(std::ranges::contains(argv, std::string("--unshare-all")));
    REQUIRE_FALSE(std::ranges::contains(argv, std::string("--share-net")));
}

TEST_CASE("Plugin store: puts, keeps two versions, and removes", "[plugin][installer]") {
    const mpvx::test::TempDir tmp("store");
    const PluginStore store(tmp.path / "plugins");
    const auto put = [&](const char* version, const char* content) {
        const auto staging = store.make_staging();
        REQUIRE(staging);
        std::ofstream(*staging / "f") << content;
        Manifest m;
        m.id = "foo";
        m.version = version;
        const auto r = store.put(*staging, m);
        REQUIRE(r);
        REQUIRE_FALSE(fs::exists(*staging));
        std::string text;
        std::ifstream(*r / "f") >> text;
        return text;
    };
    REQUIRE(put("1.0.0", "first") == "first");
    REQUIRE(put("1.0.0", "second") == "first");  // E-73
    REQUIRE(put("1.1.0", "x") == "x");
    REQUIRE(put("1.2.0", "x") == "x");
    store.prune("foo", "1.2.0", "1.1.0");
    REQUIRE_FALSE(fs::exists(store.folder("foo", "1.0.0")));
    REQUIRE(fs::exists(store.folder("foo", "1.1.0")));

    const auto fresh = store.make_staging();
    const auto stale = store.make_staging();
    fs::create_directories(*stale / "locked");
    std::ofstream(*stale / "locked/f") << "x";
    fs::permissions(*stale / "locked", fs::perms::none);
    fs::last_write_time(*stale, fs::file_time_type::clock::now() - 25h);
    REQUIRE(store.make_staging());
    REQUIRE(fs::exists(*fresh));
    REQUIRE_FALSE(fs::exists(*stale));

    store.remove("../plugins");  // not an ID
    REQUIRE(fs::exists(store.folder("foo", "1.2.0")));
    store.remove("foo");
    REQUIRE_FALSE(fs::exists(tmp.path / "plugins/foo"));
}
