// mpvx-plugin.json (docs/plugin-system-spec.md §4.2, §10.3, §19.1, E-37…E-42).
#include "plugin/manifest.hpp"
#include "support/test_util.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <string_view>

using namespace mpvx::plugin;
using mpvx::test::TempDir;
namespace fs = std::filesystem;

namespace {

// A small valid manifest whose members can be replaced, added or (with "") removed.
std::string manifest(std::initializer_list<std::pair<std::string_view, std::string_view>> changes = {}) {
    std::vector<std::pair<std::string, std::string>> m{
        {"manifest", "1"},
        {"id", "\"foo\""},
        {"name", "\"Foo\""},
        {"version", "\"1.0.0\""},
        {"protocol", "1"},
        {"run", R"({"runtime":"python3","entry":"main.py"})"},
    };
    for (const auto& [key, value] : changes) {
        const auto it = std::ranges::find(m, key, [](const auto& p) { return std::string_view(p.first); });
        if (it == m.end()) {
            m.emplace_back(key, value);
        } else {
            it->second = value;
        }
    }
    std::string out = "{";
    for (const auto& [key, value] : m) {
        if (!value.empty()) out += std::format("{}\"{}\":{}", out.size() > 1 ? "," : "", key, value);
    }
    return out + "}";
}

std::string bad_field(std::string_view text) {
    const auto m = parse_manifest(text);
    if (m) return "(accepted)";
    INFO(m.error().message);
    CHECK_FALSE(m.error().message.empty());
    return m.error().field;
}
std::string bad_field(std::string_view key, std::string_view value) { return bad_field(manifest({{key, value}})); }

std::string setting(std::string_view body) { return std::format("[{{\"key\":\"k\",\"label\":\"L\",{}}}]", body); }

constexpr std::string_view kFooScheme =
    R"([{"scheme":"foo","file":"foo://{space}/v/{id}","folder":"foo://{space}/d/{id}","history_key":"foo:{id}"}])";

} // namespace

TEST_CASE("Manifest: the Drive plugin's, from the spec", "[plugin][manifest]") {
    const auto m = parse_manifest(R"({
      "manifest": 1, "id": "gdrive", "name": "Google Drive", "version": "1.0.0",
      "description": "Stream from Google Drive and save videos to it.",
      "author": "mpvx", "license": "GPL-3.0-or-later", "homepage": "https://github.com/quiet-visage/mpvx-plugin-gdrive",
      "protocol": 1, "run": { "runtime": "native", "entry": "bin/mpvx-gdrive" },
      "activation": ["scheme", "settings", "command"],
      "permissions": ["network", "secrets", "sign_in", "library.provide", "player.ytdl", "notifications"],
      "schemes": [{ "scheme": "gdrive", "file": "gdrive://{space}/file/{id}", "folder": "gdrive://{space}/folder/{id}",
        "roots": ["gdrive://{space}/root", "gdrive://{space}/drive/{id}", "gdrive://{space}/shared-with-me"],
        "history_key": "gdrive:{id}" }],
      "stream_hosts": ["www.googleapis.com", "*.googleusercontent.com"],
      "auth_hosts": ["accounts.google.com"], "links": ["https://drive.google.com/*"],
      "settings": [{ "key": "save_subtitles", "kind": "toggle", "label": "Save subtitles", "group": "Saving", "default": true }],
      "commands": [{ "id": "save-current", "label": "Save to Drive", "contexts": ["player"] }]
    })");
    REQUIRE(m);
    REQUIRE(m->id == "gdrive");
    REQUIRE(m->runtime == Manifest::Runtime::Native);
    REQUIRE(m->entry == "bin/mpvx-gdrive");
    REQUIRE(m->permissions.size() == 6);
    REQUIRE(m->has(Permission::Network));
    REQUIRE_FALSE(m->has(Permission::PlayerControl));
    REQUIRE(m->activates_on("scheme"));
    REQUIRE_FALSE(m->activates_on("startup"));
    // The rule in the manifest is the one compiled into mpvx.
    const auto builtin = mpvx::SchemeTable::builtin();
    REQUIRE(m->schemes == std::vector(builtin.rules().begin(), builtin.rules().end()));
    REQUIRE(m->settings.size() == 1);
    REQUIRE(m->settings[0].fallback == PluginSettingValue{true});
    REQUIRE(m->commands.size() == 1);
}

TEST_CASE("Manifest: permission names", "[plugin][manifest]") {
    for (int i = 0; i <= static_cast<int>(Permission::BrowserCookies); ++i) {
        const auto p = static_cast<Permission>(i);
        REQUIRE_FALSE(permission_name(p).empty());
        REQUIRE(permission_from(permission_name(p)) == p);
    }
    REQUIRE_FALSE(permission_from("discord"));
    REQUIRE_FALSE(permission_from(""));
}

TEST_CASE("Manifest: required fields and types", "[plugin][manifest]") {
    REQUIRE(parse_manifest(manifest()));
    REQUIRE(parse_manifest(manifest({{"manifest", ""}, {"future", R"({"a":[1]})"}})));  // unknown fields are ignored
    for (const char* field : {"id", "name", "version", "protocol", "run"}) {
        INFO(field);
        REQUIRE(bad_field(field, "") == field);
        REQUIRE(bad_field(field, "[]") == field);
        REQUIRE(bad_field(field, "null") == field);
    }
    for (const char* field : {"description", "author", "license", "homepage", "activation", "permissions", "schemes", "stream_hosts",
                              "auth_hosts", "links", "settings", "commands", "manifest"}) {
        INFO(field);
        REQUIRE(bad_field(field, "true") == field);
    }
    REQUIRE(bad_field("").empty());
    REQUIRE(bad_field("[]").empty());
    REQUIRE(bad_field(manifest() + "x").empty());
    REQUIRE(bad_field("{\"id\":\"foo\",\"x\":{oops}}").empty());
    // E-39
    std::string big = manifest();
    big.append(kMaxManifestBytes - big.size(), ' ');
    REQUIRE(parse_manifest(big));
    REQUIRE_FALSE(parse_manifest(big + " "));
}

TEST_CASE("Manifest: id, text and version", "[plugin][manifest]") {
    const auto id = [](std::string s) { return bad_field("id", "\"" + s + "\""); };  // E-40
    REQUIRE(id("ab") == "(accepted)");
    REQUIRE(id("a" + std::string(31, '9')) == "(accepted)");
    for (const std::string& bad : {std::string("a"), std::string("a") + std::string(32, 'b'), std::string("mpvx-x"), std::string("mpvx"),
                                   std::string("1a"), std::string("Ab"), std::string("a_b"), std::string("a.b"), std::string("-a")}) {
        INFO(bad);
        REQUIRE(id(bad) == "id");
    }
    // Dialogs name the plugin, so nobody may be left guessing whose they are (§17).
    for (const char* bad : {" ", "\u200b", "\u3000\u00a0", "Foo\u202e", "Foo\u0085", "mpvx", "MPVX", " mpv x", "mpvx Settings"}) {
        INFO(bad);
        REQUIRE(bad_field("name", std::format("\"{}\"", bad)) == "name");
    }
    for (const char* good : {"Remote for mpvx", "Über", "映画", "می‌خواهم", "👨‍💻"}) {
        INFO(good);
        REQUIRE(bad_field("name", std::format("\"{}\"", good)) == "(accepted)");
    }
    REQUIRE(bad_field("author", "\"mpvx · github.com/quiet-visage/mpvx\"") == "author");
    REQUIRE(bad_field("author", "\"Gal·la\"") == "(accepted)");
    const std::string c64(64, 'x');
    for (const char* field : {"name", "author", "license"}) {
        INFO(field);
        REQUIRE(bad_field(field, "\"" + c64 + "\"") == "(accepted)");
        REQUIRE(bad_field(field, "\"" + c64 + "x\"") == field);
        REQUIRE(bad_field(field, "\"\"") == field);
        REQUIRE(bad_field(field, R"("a\nb")") == field);
        REQUIRE(bad_field(field, R"("a\u0000b")") == field);
    }
    std::string accents;
    for (int i = 0; i < 64; ++i) accents += "é";  // characters, not bytes
    REQUIRE(bad_field("name", "\"" + accents + "\"") == "(accepted)");
    REQUIRE(bad_field("description", "\"" + std::string(300, 'x') + "\"") == "(accepted)");
    REQUIRE(bad_field("description", "\"" + std::string(301, 'x') + "\"") == "description");
    for (const char* v : {"1.0", "1", "v1.0.0", "01.0.0", "1.0.0-", "1.0.0-01", "1.0.0+", "1.0.0-a..b", "", "1.0.0.0", "1.0.0 "}) {
        INFO(v);
        REQUIRE(bad_field("version", std::format("\"{}\"", v)) == "version");
    }
    REQUIRE(bad_field("version", "\"1.0.0-beta.1+build.007\"") == "(accepted)");
    REQUIRE(bad_field("protocol", "0") == "protocol");
    REQUIRE(bad_field("protocol", "1.5") == "protocol");
}

TEST_CASE("Manifest: run", "[plugin][manifest]") {
    const auto run = [](std::string_view runtime, std::string_view entry, std::string_view extra = "") {
        return bad_field("run", std::format(R"({{"runtime":"{}","entry":"{}"{}}})", runtime, entry, extra));
    };
    REQUIRE(run("native", "bin/x") == "(accepted)");
    REQUIRE(run("node", "x") == "run.runtime");
    for (const char* entry : {"/bin/sh", "../x", "a/../x", "", ".", "a//b", "a/", "./a", "a\\nb"}) {  // E-41
        INFO(entry);
        REQUIRE(run("native", entry) == "run.entry");
    }
    REQUIRE(run("python3", "main.py", R"(,"min_version":"3.10")") == "(accepted)");
    for (const char* v : {"3.", "x", "3.10.1.2", ">=3", "3.10rc1"}) {
        INFO(v);
        REQUIRE(run("python3", "main.py", std::format(R"(,"min_version":"{}")", v)) == "run.min_version");
    }
    REQUIRE(bad_field("run", R"({"entry":"x"})") == "run.runtime");
    REQUIRE(bad_field("run", R"({"runtime":"native"})") == "run.entry");
}

TEST_CASE("Manifest: permissions and schemes", "[plugin][manifest]") {
    REQUIRE(bad_field("permissions", R"(["network","network"])") == "(accepted)");
    REQUIRE(bad_field("permissions", R"(["network","root"])") == "permissions");  // ignoring it would be unsafe
    REQUIRE(bad_field("permissions", R"(["library.provide"])") == "schemes");
    REQUIRE(bad_field("schemes", kFooScheme) == "schemes");
    const auto schemes = [](std::string_view list) {
        return bad_field(manifest({{"permissions", R"(["library.provide"])"}, {"schemes", list}}));
    };
    REQUIRE(schemes(kFooScheme) == "(accepted)");
    REQUIRE(schemes(R"([{"scheme":"foo","folder":"foo://{space}/d/{id}","history_key":"foo:{id}"}])") == "schemes.file");
    REQUIRE(schemes(R"([{"scheme":"foo","file":"foo://{space}/{id}","folder":"foo://{space}/{id}","history_key":"foo:{id}"}])") == "schemes");
    // E-37, E-38
    REQUIRE(schemes(R"([{"scheme":"https","file":"https://{space}/v/{id}","folder":"https://{space}/d/{id}","history_key":"https:{id}"}])") ==
            "schemes.scheme");
    REQUIRE(schemes(R"([{"scheme":"foo","file":"foo://{space}/v/{id}","folder":"foo://{space}/d/{id}","history_key":"file:{id}"}])") ==
            "schemes.history_key");
    std::string many = "[";
    for (int i = 0; i < 5; ++i) {
        many += std::format(R"({}{{"scheme":"foo{}","file":"foo{}://{{space}}/v/{{id}}","folder":"foo{}://{{space}}/d/{{id}}","history_key":"foo{}:{{id}}"}})",
                            i ? "," : "", i, i, i, i);
    }
    REQUIRE(schemes(many + "]") == "schemes");
    const std::string twice(kFooScheme.substr(1, kFooScheme.size() - 2));
    REQUIRE(schemes("[" + twice + "," + twice + "]") == "schemes.scheme");
}

TEST_CASE("Manifest: hosts and links", "[plugin][manifest]") {
    for (const char* good : {"example.com", "*.example.com", "a-b.example.co", "xn--bcher-kva.example"}) {
        INFO(good);
        REQUIRE(bad_field("stream_hosts", std::format("[\"{}\"]", good)) == "(accepted)");
        REQUIRE(bad_field("auth_hosts", std::format("[\"{}\"]", good)) == "(accepted)");
    }
    for (const char* bad : {"*", "*.com", "a.*.com", "127.0.0.1", "localhost", "a.com:8443", "a.com.", ".a.com", "A.com", "a..com", "",  // E-42
                            "https://a.com", "a.com/x", "*a.com", "**.a.com", "a_b.com", "[::1]", "1.2.3", "a.0x7f", "x.localhost", "b\\u00fccher.de"}) {
        INFO(bad);
        REQUIRE(bad_field("stream_hosts", std::format("[\"{}\"]", bad)) == "stream_hosts");
    }
    std::string many = "[";
    for (int i = 0; i < 33; ++i) many += std::format("{}\"h{}.example.com\"", i ? "," : "", i);
    REQUIRE(bad_field("auth_hosts", many + "]") == "auth_hosts");

    REQUIRE(bad_field("links", R"(["https://drive.google.com/*","https://a.com/x"])") == "(accepted)");
    for (const char* bad : {"http://a.com/*", "https://a.com*", "https://*.a.com/", "https://a.com/*/b", "https://a.com", "https://a.com:1/", "https://u@a.com/"}) {
        INFO(bad);
        REQUIRE(bad_field("links", std::format("[\"{}\"]", bad)) == "links");
    }
    REQUIRE(bad_field("homepage", "\"https://example.com\"") == "(accepted)");
    REQUIRE(bad_field("homepage", "\"http://example.com\"") == "homepage");
    REQUIRE(bad_field("homepage", "\"https://example.com/*\"") == "homepage");
}

TEST_CASE("Manifest: a host is covered by the list", "[plugin][manifest]") {
    const std::vector<std::string> exact{"example.com"};
    const std::vector<std::string> wild{"*.example.com"};
    REQUIRE(host_matches("example.com", exact));
    REQUIRE(host_matches("EXAMPLE.com", exact));  // E-45
    REQUIRE_FALSE(host_matches("a.example.com", exact));
    REQUIRE(host_matches("a.example.com", wild));
    REQUIRE(host_matches("a.b.example.com", wild));
    for (const char* bad : {"example.com", "evil-example.com", "example.com.evil.org", ".example.com", "a.example.com.", "127.0.0.1", ""}) {
        INFO(bad);
        REQUIRE_FALSE(host_matches(bad, wild));
    }
    REQUIRE_FALSE(host_matches("example.com", {}));
}

TEST_CASE("Manifest: settings", "[plugin][manifest]") {
    const auto s = [](std::string_view body) { return bad_field("settings", setting(body)); };
    REQUIRE(s(R"("kind":"toggle","default":false)") == "(accepted)");
    REQUIRE(s(R"("kind":"toggle")") == "settings.k.default");
    REQUIRE(s(R"("kind":"toggle","default":"no")") == "settings.k.default");
    REQUIRE(s(R"("kind":"slider","default":1)") == "settings.kind");
    REQUIRE(s(R"("kind":"number","min":0,"max":10,"step":1,"default":10)") == "(accepted)");
    REQUIRE(s(R"("kind":"number","min":0,"max":10,"step":1,"default":11)") == "settings.k.default");
    REQUIRE(s(R"("kind":"number","min":10,"max":10,"step":1,"default":10)") == "settings.min");
    REQUIRE(s(R"("kind":"number","min":0,"max":10,"step":0,"default":1)") == "settings.step");
    REQUIRE(s(R"("kind":"number","min":0,"max":1e999,"step":1,"default":1)") == "settings.max");
    REQUIRE(s(R"("kind":"choice","options":[{"value":"a","label":"A"},{"value":"b","label":"B"}],"default":"b")") == "(accepted)");
    REQUIRE(s(R"("kind":"choice","options":[{"value":"a","label":"A"},{"value":"b","label":"B"}],"default":"c")") == "settings.k.default");
    REQUIRE(s(R"("kind":"choice","options":[{"value":"a","label":"A"}],"default":"a")") == "settings.options");
    REQUIRE(s(R"("kind":"choice","options":[{"value":"a","label":"A"},{"value":"a","label":"B"}],"default":"a")") == "settings.options.value");
    REQUIRE(s(R"("kind":"text","default":"","max_length":4096)") == "(accepted)");
    REQUIRE(s(R"("kind":"text","default":"","max_length":4097)") == "settings.max_length");
    REQUIRE(s(R"("kind":"text","default":"abc","max_length":2)") == "settings.k.default");
    // A default path would be a grant the user never made.
    REQUIRE(s(R"("kind":"folder")") == "(accepted)");
    REQUIRE(s(R"("kind":"folder","default":"/home")") == "settings.k.default");
    REQUIRE(s(R"("kind":"executable","default":"")") == "settings.k.default");
    REQUIRE(s(R"("kind":"button","command":"go")") == "settings.command");
    REQUIRE(bad_field(manifest({{"settings", setting(R"("kind":"button","command":"go")")}, {"commands", R"([{"id":"go","label":"Go"}])"}})) ==
            "(accepted)");

    REQUIRE(bad_field("settings", R"([{"key":"enabled","label":"L","kind":"toggle","default":true}])") == "settings.key");
    REQUIRE(bad_field("settings", R"([{"key":"a-b","label":"L","kind":"toggle","default":true}])") == "settings.key");
    REQUIRE(bad_field("settings", R"([{"key":"a","kind":"toggle","default":true}])") == "settings.label");
    REQUIRE(bad_field("settings", R"([{"key":"a","label":"L","kind":"toggle","default":true},{"key":"a","label":"M","kind":"toggle","default":true}])") ==
            "settings.key");
    std::string many = "[";
    for (int i = 0; i < 65; ++i) many += std::format(R"({}{{"key":"k{}","label":"L","kind":"toggle","default":true}})", i ? "," : "", i);
    REQUIRE(bad_field("settings", many + "]") == "settings");
}

TEST_CASE("Manifest: commands", "[plugin][manifest]") {
    REQUIRE(bad_field("commands", R"([{"id":"a","label":"A","contexts":["player","orbit"],"shortcut":"Ctrl+K"}])") == "(accepted)");
    REQUIRE(parse_manifest(manifest({{"commands", R"([{"id":"a","label":"A","contexts":["player","orbit"]}])"}}))->commands[0].contexts ==
            std::vector<std::string>{"player"});
    REQUIRE(bad_field("commands", std::format(R"([{{"id":"{}","label":"A"}}])", std::string(24, 'a'))) == "(accepted)");
    REQUIRE(bad_field("commands", std::format(R"([{{"id":"{}","label":"A"}}])", std::string(25, 'a'))) == "commands.id");
    REQUIRE(bad_field("commands", R"([{"id":"a_b","label":"A"}])") == "commands.id");
    REQUIRE(bad_field("commands", R"([{"id":"a"}])") == "commands.label");
    REQUIRE(bad_field("commands", R"([{"id":"a","label":"A"},{"id":"a","label":"B"}])") == "commands.id");
}

TEST_CASE("Versions compare as SemVer 2.0 says", "[plugin][manifest]") {
    // The order given in the standard's own example, and longer numbers.
    const std::vector<std::string> ascending{"1.0.0-alpha", "1.0.0-alpha.1", "1.0.0-alpha.beta", "1.0.0-beta", "1.0.0-beta.2", "1.0.0-beta.11",
                                             "1.0.0-rc.1", "1.0.0", "1.0.1", "1.2.0", "1.10.0", "2.0.0", "2.0.99999999999999999999999"};
    for (std::size_t i = 0; i < ascending.size(); ++i) {
        for (std::size_t j = 0; j < ascending.size(); ++j) {
            INFO(ascending[i] << " and " << ascending[j]);
            const auto c = compare_versions(ascending[i], ascending[j]);
            REQUIRE(c);
            REQUIRE((*c < 0) == (i < j));
            REQUIRE((*c == 0) == (i == j));
        }
    }
    REQUIRE(compare_versions("1.0.0+a", "1.0.0+b") == 0);
    REQUIRE_FALSE(compare_versions("1.0", "1.0.0"));
    REQUIRE_FALSE(compare_versions("1.0.0", ""));
}

TEST_CASE("Package: the entry is a file inside the folder", "[plugin][manifest]") {  // E-41
    TempDir tmp("plugin-package");
    const fs::path dir = tmp.path / "foo";
    fs::create_directories(dir / "bin");
    const auto write = [&](std::string_view entry, std::string_view runtime = "python3") {
        std::ofstream(dir / "mpvx-plugin.json") << manifest({{"run", std::format(R"({{"runtime":"{}","entry":"{}"}})", runtime, entry)}});
    };
    const auto field = [&] {
        const auto m = load_package(dir);
        return m ? std::string("(accepted)") : m.error().field;
    };
    REQUIRE(field().empty());  // no manifest
    write("main.py");
    REQUIRE(field() == "run.entry");
    std::ofstream(dir / "main.py") << "pass\n";
    REQUIRE(field() == "(accepted)");
    write("main.py", "native");
    REQUIRE(field() == "run.entry");  // not executable
    fs::permissions(dir / "main.py", fs::perms::owner_exec, fs::perm_options::add);
    REQUIRE(field() == "(accepted)");
    write("bin");
    REQUIRE(field() == "run.entry");
    fs::create_symlink("/bin/sh", dir / "sh");
    write("sh");
    REQUIRE(field() == "run.entry");
    fs::create_directory_symlink("bin", dir / "link");
    std::ofstream(dir / "bin/x.py") << "pass\n";
    write("link/x.py");
    REQUIRE(field() == "run.entry");
    write("bin/x.py");
    REQUIRE(field() == "(accepted)");
    fs::remove(dir / "mpvx-plugin.json");
    std::ofstream(tmp.path / "elsewhere.json") << manifest();
    fs::create_symlink(tmp.path / "elsewhere.json", dir / "mpvx-plugin.json");
    REQUIRE(field().empty());
}

TEST_CASE("Manifest: a check lists every problem, once per field", "[plugin][manifest]") {
    TempDir tmp("manifest-problems");
    std::ofstream(tmp.path / kManifestName) << R"({"id":"X","name":"","version":"1","protocol":1,"run":{"runtime":"python3","entry":"main.py"},
        "permissions":["nope","player.observe"],"commands":[{"id":"A","label":"a"},{"label":"b"}],"settings":[{"key":"k","kind":"toggle","label":"K"}]})";
    Manifest m;
    std::vector<std::string> fields;
    for (const auto& e : check_package(tmp.path, m)) fields.push_back(e.field);
    REQUIRE(fields == std::vector<std::string>{"id", "name", "version", "permissions", "commands.id", "settings.k.default", "run.entry"});
    std::ofstream(tmp.path / "main.py") << "";
    std::ofstream(tmp.path / kManifestName) << R"({"id":"ab","name":"A","version":"1.0.0","protocol":1,"run":{"runtime":"python3","entry":"main.py"}})";
    REQUIRE(check_package(tmp.path, m).empty());
    REQUIRE(m.id == "ab");
}
