// What a plugin can see of the system (docs/plugin-system-spec.md §7, §19.2, §28.1, E-43).
#include "plugin/sandbox.hpp"
#include "sdk/process.hpp"
#include "support/test_util.hpp"

#include <catch2/catch_test_macros.hpp>

#include <fcntl.h>
#include <linux/landlock.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace mpvx::plugin;
using mpvx::test::TempDir;
namespace fs = std::filesystem;
using Args = std::vector<std::string>;

namespace {

SandboxSpec spec_in(const fs::path& base) {
    SandboxSpec s;
    s.id = "foo";
    s.instance = "f3a9c1d2";
    s.plugin_dir = base / "plugin";
    s.state_dir = base / "state";
    s.cache_data_dir = base / "cache";
    s.run_dir = base / "run";
    s.command = {"/plugin/main"};
    return s;
}

SystemLayout fedora() {
    return {{{"/lib64", "usr/lib64"}, {"/lib", "usr/lib"}, {"/bin", "usr/bin"}},
            {"/etc/localtime", "/etc/ld.so.cache", "/etc/alternatives", "/etc/ssl", "/etc/pki", "/etc/nsswitch.conf", "/etc/hosts", "/etc/resolv.conf"},
            "/run/systemd/resolve/stub-resolv.conf"};
}

bool has(const Args& a, const Args& part) { return !std::ranges::search(a, part).empty(); }

struct Mount {
    fs::path at;
    bool writable;
};
// Every mount point the arguments create in the sandbox, in order.
std::vector<Mount> mounts(const Args& a) {
    std::vector<Mount> out;
    for (std::size_t i = 0; i < a.size() && a[i] != "--"; ++i) {
        if (a[i] == "--bind" || a[i] == "--ro-bind" || a[i] == "--ro-bind-try" || a[i] == "--symlink") {
            out.push_back({a[i + 2], a[i] == "--bind"});
            i += 2;
        } else if (a[i] == "--proc" || a[i] == "--dev" || a[i] == "--tmpfs") {
            out.push_back({a[i + 1], a[i] == "--tmpfs"});
            i += 1;
        } else if (a[i] == "--setenv") {
            i += 2;
        }
    }
    return out;
}

} // namespace

TEST_CASE("Sandbox: the command line", "[plugin][sandbox]") {
    const SandboxSpec s = spec_in("/x");
    const Args a = sandbox_argv(s, fedora());
    REQUIRE(a.front() == "--unshare-all");
    REQUIRE(has(a, {"--die-with-parent"}));
    REQUIRE(has(a, {"--new-session"}));
    REQUIRE(has(a, {"--clearenv"}));
    REQUIRE(has(a, {"--setenv", "HOME", "/state"}));
    REQUIRE(has(a, {"--setenv", "XDG_RUNTIME_DIR", "/run/mpvx-plugin/f3a9c1d2"}));
    REQUIRE(has(a, {"--symlink", "usr/lib64", "/lib64"}));
    REQUIRE(has(a, {"--ro-bind", "/x/plugin", "/plugin"}));
    REQUIRE(has(a, {"--bind", "/x/state", "/state"}));
    REQUIRE(has(a, {"--bind", "/x/cache", "/cache"}));
    REQUIRE(has(a, {"--bind", "/x/run", "/run/mpvx-plugin"}));
    REQUIRE(has(a, {"--chdir", "/plugin", "--", "/plugin/main"}));
    REQUIRE(a.back() == "/plugin/main");

    // Nothing of the network without the permission.
    REQUIRE_FALSE(has(a, {"--share-net"}));
    REQUIRE_FALSE(has(a, {"/etc/hosts"}));
    REQUIRE_FALSE(has(a, {"/etc/resolv.conf"}));
    SandboxSpec n = s;
    n.network = true;
    const Args b = sandbox_argv(n, fedora());
    REQUIRE(has(b, {"--share-net"}));
    REQUIRE(has(b, {"--ro-bind-try", "/etc/hosts", "/etc/hosts"}));
    REQUIRE_FALSE(has(b, {"/etc/ca-certificates"}));  // not on this system

    // Where /lib is a real folder, it is mounted.
    SystemLayout old = fedora();
    old.root_links = {{"/lib", ""}};
    REQUIRE(has(sandbox_argv(s, old), {"--ro-bind", "/lib", "/lib"}));
}

TEST_CASE("Sandbox: resolv.conf follows network changes without showing more", "[plugin][sandbox]") {
    SandboxSpec s = spec_in("/x");
    s.network = true;
    SystemLayout sys = fedora();
    REQUIRE(has(sandbox_argv(s, sys), {"--ro-bind-try", "/run/systemd/resolve", "/run/systemd/resolve"}));
    REQUIRE(has(sandbox_argv(s, sys), {"--symlink", "/run/systemd/resolve/stub-resolv.conf", "/etc/resolv.conf"}));
    for (const char* target : {"", "/etc/resolv.conf.real", "/run/resolv.conf", "/run/host/etc/resolv.conf", "/home/u/dns/resolv.conf",
                               "/run/user/1000/x/resolv.conf", "/resolv.conf"}) {
        INFO(target);
        sys.resolv_conf_target = target;
        const Args a = sandbox_argv(s, sys);
        REQUIRE(has(a, {"--ro-bind-try", "/etc/resolv.conf", "/etc/resolv.conf"}));
        if (*target) REQUIRE_FALSE(has(a, {fs::path(target).parent_path().string()}));
    }
}

TEST_CASE("Sandbox: grants", "[plugin][sandbox]") {
    SandboxSpec s = spec_in("/x");
    s.read_write = {"/data/videos"};
    s.read_only = {"/opt/tool", "/usr/bin/ffmpeg"};
    const Args a = sandbox_argv(s, fedora());
    REQUIRE(has(a, {"--bind", "/data/videos", "/data/videos"}));
    REQUIRE(has(a, {"--ro-bind", "/opt/tool", "/opt/tool"}));
    REQUIRE_FALSE(has(a, {"/usr/bin/ffmpeg"}));  // visible already
}

TEST_CASE("Sandbox: which paths can be granted", "[plugin][sandbox]") {
    // Not in /tmp: that is reserved itself.
    const fs::path base = fs::current_path() / std::format("grants-{}", ::getpid());
    struct Cleanup {
        fs::path p;
        ~Cleanup() { fs::remove_all(p); }
    } cleanup{base};
    const fs::path home = base / "home/u";
    const std::vector<fs::path> own{home / ".local/state/mpvx", home / ".config/mpvx"};
    fs::create_directories(home / "Videos/Shows");
    fs::create_directories(home / "Videos2");
    fs::create_directories(own[0] / "plugins");
    std::ofstream(home / "tool") << "#!/bin/sh\n";
    std::ofstream(home / "text") << "x";
    fs::permissions(home / "tool", fs::perms::owner_all);
    const auto check = [&](const fs::path& p, bool exe = false, std::vector<fs::path> others = {}) {
        return check_grant(p, exe, others, home, own);
    };
    const auto error = [&](const fs::path& p, bool exe = false, std::vector<fs::path> others = {}) {
        const auto r = check(p, exe, std::move(others));
        REQUIRE_FALSE(r);
        REQUIRE_FALSE(grant_error_text(r.error()).empty());
        return r.error();
    };

    REQUIRE(check(home / "Videos") == fs::canonical(home / "Videos"));
    REQUIRE(check(home / "tool", true) == fs::canonical(home / "tool"));
    REQUIRE(check("/usr/bin/env", true).has_value());

    REQUIRE(error("Videos") == GrantError::NotAbsolute);
    REQUIRE(error("") == GrantError::NotAbsolute);
    REQUIRE(error(home / "nothing") == GrantError::Missing);  // E-44
    REQUIRE(error(home / "tool") == GrantError::WrongType);
    REQUIRE(error(home / "Videos", true) == GrantError::WrongType);
    REQUIRE(error(home / "text", true) == GrantError::WrongType);
    // E-43
    REQUIRE(error("/") == GrantError::WholeHome);
    REQUIRE(error(home) == GrantError::WholeHome);
    REQUIRE(error(home.parent_path()) == GrantError::WholeHome);
    REQUIRE(error(own[0]) == GrantError::MpvxData);
    REQUIRE(error(own[0] / "plugins") == GrantError::MpvxData);
    REQUIRE(error(home / ".local") == GrantError::MpvxData);
    for (const char* p : {"/usr", "/usr/share", "/etc", "/proc", "/dev", "/tmp", "/run", "/bin", "/lib"}) {
        INFO(p);
        REQUIRE(error(p) == GrantError::Reserved);
    }
    REQUIRE(error("/etc/passwd", true) == GrantError::WrongType);
    for (const auto& [name, to, want] : {std::tuple{"to-home", home, GrantError::WholeHome}, std::tuple{"to-own", own[0], GrantError::MpvxData},
                                         std::tuple{"to-etc", fs::path("/etc"), GrantError::Reserved}}) {
        INFO(name);
        fs::create_directory_symlink(to, home / name);
        REQUIRE(error(home / name) == want);
    }
    REQUIRE(error(home / "Videos/Shows", false, {home / "Videos"}) == GrantError::Nested);
    REQUIRE(error(home / "Videos", false, {home / "Videos/Shows"}) == GrantError::Nested);
    REQUIRE(error(home / "Videos", false, {home / "Videos"}) == GrantError::Nested);
    REQUIRE(check(home / "Videos2", false, {home / "Videos"}));  // a longer name, not a folder inside
}

TEST_CASE("Sandbox: nothing is ever mounted below a folder the plugin can write to", "[plugin][sandbox]") {
    std::mt19937 rng(7);
    const auto pick = [&](std::size_t n) { return std::uniform_int_distribution<std::size_t>(0, n - 1)(rng); };
    const std::vector<fs::path> pool{"/data", "/data/a", "/data/a/b", "/data/ab", "/home/u/v", "/home/u/v/w", "/home/u/x", "/opt/t", "/opt", "/srv", "/mnt/d"};
    int with_grants = 0;
    for (int round = 0; round < 2000; ++round) {
        SandboxSpec s = spec_in("/x");
        s.network = pick(2) == 1;
        // As check_grant() leaves them: none inside another.
        std::vector<fs::path> granted;
        for (std::size_t i = pick(6); i > 0; --i) {
            const fs::path& p = pool[pick(pool.size())];
            if (std::ranges::any_of(granted, [&](const fs::path& g) { return path_within(p, g) || path_within(g, p); })) continue;
            granted.push_back(p);
            (pick(2) ? s.read_write : s.read_only).push_back(p);
        }
        with_grants += !granted.empty();
        const auto all = mounts(sandbox_argv(s, fedora()));
        REQUIRE(all.size() >= 10);
        for (const Mount& w : all) {
            if (!w.writable) continue;
            for (const Mount& m : all) {
                INFO(m.at << " below " << w.at);
                REQUIRE((&m == &w || !path_within(m.at, w.at)));
            }
        }
    }
    REQUIRE(with_grants > 1000);
}

// --- With the real bwrap ------------------------------------------------------------------------

namespace {

struct Real {
    TempDir tmp{"plugin-sandbox"};
    SandboxSpec spec = spec_in(tmp.path);
    SystemLayout sys = probe_system_layout();

    Real() {
        for (const auto& d : {spec.plugin_dir, spec.state_dir, spec.cache_data_dir, spec.run_dir / spec.instance}) fs::create_directories(d);
    }
    // Runs a Python script as the plugin. Its last output line, or "exit <code>: <errors>".
    std::string python(std::string_view script) {
        std::ofstream(spec.plugin_dir / "main.py") << script;
        spec.command = {"/usr/bin/python3", "-E", "-s", "main.py"};
        return run();
    }
    std::string run() {
        Args a{MPVX_PLUGIN_LAUNCH, std::to_string(::getpid()), "/usr/bin/bwrap"};
        const Args b = sandbox_argv(spec, sys);
        a.insert(a.end(), b.begin(), b.end());
        return text(mpvx::sdk::run_process(a, true, {}, nullptr));
    }
    static std::string text(const mpvx::sdk::Result<mpvx::sdk::ProcessResult>& r) {
        std::string out;
        if (!r) {
            out = r.error().message;
        } else if (r->exit_code != 0) {
            out = std::format("exit {}:", r->exit_code);
            for (const auto& l : r->tail) out += " " + l;
        } else {
            out = r->stdout_data;
            while (out.ends_with('\n')) out.pop_back();
            out.erase(0, out.rfind('\n') + 1);
        }
        return out;
    }
    // "" if plugins can be isolated here.
    std::string unavailable() {
        spec.command = {"/usr/bin/true"};
        return run();
    }
};

#define REQUIRE_ISOLATION(r)                                                          \
    if (const std::string why = (r).unavailable(); !why.empty()) {                    \
        SKIP("bwrap can't isolate plugins on this system: " << why);                  \
    }

} // namespace

TEST_CASE("Sandbox (real): files", "[plugin][sandbox][real]") {
    Real r;
    REQUIRE_ISOLATION(r);
    const char* home = std::getenv("HOME");
    REQUIRE(home);
    REQUIRE(fs::exists(home));
    const fs::path secret = r.tmp.path / "secret";
    std::ofstream(secret) << "s";
    std::ofstream(r.spec.plugin_dir / "data.txt") << "mine";
    REQUIRE(r.python(std::format(R"(
import os
def seen(p):
    try: os.stat(p); return "yes"
    except OSError: return "no"
def writes(p):
    try: open(p, "w").close(); return "yes"
    except OSError: return "no"
print(open("/plugin/data.txt").read(), seen("{}"), seen("{}"), seen("/etc/passwd"), seen("/var"), seen("/sys"),
      writes("/plugin/x"), writes("/usr/x"), writes("/state/x"), writes("/cache/x"), writes("/tmp/x"), writes(os.environ["XDG_RUNTIME_DIR"] + "/x")))",
                                 home, secret.string())) == "mine no no no no no no no yes yes yes yes");
    REQUIRE(fs::exists(r.spec.state_dir / "x"));
    REQUIRE(fs::exists(r.spec.cache_data_dir / "x"));
    REQUIRE(fs::exists(r.spec.run_dir / r.spec.instance / "x"));
}

TEST_CASE("Sandbox (real): environment, own modules and programs", "[plugin][sandbox][real]") {
    Real r;
    REQUIRE_ISOLATION(r);
    ::setenv("MPVX_TEST_SECRET", "x", 1);
    std::ofstream(r.spec.plugin_dir / "helper.py") << "value = 42\n";
    REQUIRE(r.python("import os, pathlib, helper\nprint(helper.value, pathlib.Path.home(), os.getcwd(), 'MPVX_TEST_SECRET' in os.environ, "
                     "'DBUS_SESSION_BUS_ADDRESS' in os.environ)") == "42 /state /plugin False False");
    for (const char* tool : {"/usr/bin/ffmpeg", "/usr/bin/yt-dlp"}) {
        if (!fs::exists(tool)) continue;
        INFO(tool);
        r.spec.command = {tool, std::string_view(tool).ends_with("ffmpeg") ? "-version" : "--version"};
        REQUIRE_FALSE(r.run().starts_with("exit"));
    }
}

TEST_CASE("Sandbox (real): no descriptor of mpvx's reaches the plugin", "[plugin][sandbox][real]") {
    Real r;
    REQUIRE_ISOLATION(r);
    const int leaked = ::open("/dev/null", O_RDONLY);  // no O_CLOEXEC, like a careless library's
    REQUIRE(leaked > 2);
    const std::string got = r.python("import os\nprint(sorted(int(f) for f in os.listdir('/proc/self/fd') if os.path.exists('/proc/self/fd/' + f)))");
    ::close(leaked);
    REQUIRE(got == "[0, 1, 2]");
}

TEST_CASE("Sandbox (real): network", "[plugin][sandbox][real]") {
    Real r;
    REQUIRE_ISOLATION(r);
    const int s = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(addr);
    REQUIRE(::bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0);
    REQUIRE(::listen(s, 4) == 0);
    REQUIRE(::getsockname(s, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
    const std::string script = std::format(R"(
import socket
try:
    socket.create_connection(("127.0.0.1", {}), 5).close(); print("connected")
except OSError as e: print("refused")
)", ntohs(addr.sin_port));
    REQUIRE(r.python(script) == "refused");
    r.spec.network = true;
    REQUIRE(r.python(script) == "connected");
    ::close(s);
}

TEST_CASE("Sandbox (real): abstract sockets of other programs", "[plugin][sandbox][real]") {
    Real r;
    REQUIRE_ISOLATION(r);
    if (::syscall(SYS_landlock_create_ruleset, nullptr, 0UL, LANDLOCK_CREATE_RULESET_VERSION) < 6) SKIP("needs Landlock ABI 6 (Linux 6.12)");
    const std::string name = std::format("mpvx-test-{}", ::getpid());
    const int s = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path + 1, name.data(), name.size());
    REQUIRE(::bind(s, reinterpret_cast<const sockaddr*>(&addr), static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + name.size())) == 0);
    REQUIRE(::listen(s, 4) == 0);
    const std::string script = std::format("import socket\ns = socket.socket(socket.AF_UNIX)\ntry:\n    s.connect('\\0{}'); print('connected')\n"
                                           "except OSError: print('refused')\n", name);
    r.spec.network = true;  // without it, the sandbox has its own abstract sockets anyway
    REQUIRE(r.python(script) == "refused");
    // The same script outside.
    REQUIRE(Real::text(mpvx::sdk::run_process({"/usr/bin/python3", (r.spec.plugin_dir / "main.py").string()}, true, {}, nullptr)) == "connected");
    ::close(s);
}

TEST_CASE("Sandbox (real): granted paths", "[plugin][sandbox][real]") {
    Real r;
    REQUIRE_ISOLATION(r);
    const fs::path base = fs::canonical(fs::current_path()) / std::format("granted-{}", ::getpid());
    struct Cleanup {
        fs::path p;
        ~Cleanup() { fs::remove_all(p); }
    } cleanup{base};
    fs::create_directories(base / "rw");
    std::ofstream(base / "tool") << "#!/bin/sh\necho ran\n";
    fs::permissions(base / "tool", fs::perms::owner_all);
    std::ofstream(base / "other") << "x";
    r.spec.read_write = {base / "rw"};
    r.spec.read_only = {base / "tool"};
    REQUIRE(r.python(std::format("import os, subprocess\nb = '{}'\nopen(b + '/rw/new', 'w').close()\n"
                                 "try: open(b + '/tool', 'w'); w = 'writable'\nexcept OSError: w = 'read-only'\n"
                                 "print(subprocess.check_output([b + '/tool']).decode().strip(), w, os.path.exists(b + '/other'))",
                                 base.string())) == "ran read-only False");
    REQUIRE(fs::exists(base / "rw/new"));
}
