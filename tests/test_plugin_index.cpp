// The signed list of plugins and GitHub's releases (docs/plugin-system-spec.md §11.3, §11.4, E-68, E-69).
#include "plugin/index.hpp"
#include "plugin/index_client.hpp"
#include "support/sign_util.hpp"
#include "support/test_util.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <vector>

using namespace mpvx::plugin;
using mpvx::test::SigningKey;
using namespace std::chrono_literals;

namespace {

const std::string kHash(64, 'a');

std::string version(std::string_view v, std::string_view more = {}, std::string_view platform = "any") {
    return std::format(R"({{"version":"{}","protocol":1,"min_mpvx":"0.1.0","permissions":["player.observe"],"assets":{{"{}":{{"url":"https://github.com/o/foo/releases/download/v{}/foo.tar.gz","size":10,"sha256":"{}"}}}}{}}})",
                       v, platform, v, kHash, more);
}
std::string index(std::string_view versions, std::string_view revoked = "", int serial = 7) {
    return std::format(R"({{"index":1,"serial":{},"expires":"2027-03-22T00:00:00Z","plugins":[{{"id":"foo","name":"Foo","description":"d","repo":"o/foo","official":true,"versions":[{}],"revoked":[{}]}}]}})",
                       serial, versions, revoked);
}

} // namespace

TEST_CASE("Index: signed by one of the two keys, over exactly these bytes", "[plugin][index]") {
    const SigningKey current, next, stranger;
    const std::vector<PublicKey> keys{current.public_key(), next.public_key()};
    const std::string text = index(version("1.0.0"));
    REQUIRE(verify_index(text, current.sign(text), keys));
    REQUIRE(verify_index(text, next.sign(text), keys));
    REQUIRE_FALSE(verify_index(text, stranger.sign(text), keys));
    REQUIRE_FALSE(verify_index(text, current.sign(text), {}));
    REQUIRE_FALSE(verify_index(text, "", keys));
    REQUIRE_FALSE(verify_index(text + " ", current.sign(text), keys));
    REQUIRE_FALSE(verify_index(text, current.sign(text) + "x", keys));
    for (std::size_t i = 0; i < text.size(); i += 13) {
        std::string changed = text;
        changed[i] ^= 1;
        REQUIRE_FALSE(verify_index(changed, current.sign(text), keys));
    }
}

TEST_CASE("Index: mpvx knows two different keys", "[plugin][index]") {
    const auto& keys = index_keys();
    REQUIRE(keys.size() == 2);
    REQUIRE(keys[0] != keys[1]);  // the second one replaces the first when that is lost
    REQUIRE(keys[0].front() == 0x85);
    REQUIRE(keys[0].back() == 0xec);
    REQUIRE(keys[1].front() == 0x80);
    REQUIRE(keys[1].back() == 0xda);
}

TEST_CASE("Index: version, serial and expiry", "[plugin][index]") {
    const auto good = read_index(index(version("1.0.0")), 7);  // E-68: the same serial again
    REQUIRE(good);
    REQUIRE(good->serial == 7);
    REQUIRE(good->find("foo")->official);
    REQUIRE(good->find("bar") == nullptr);
    REQUIRE(read_index(index(version("1.0.0")), 8).error() == InstallError::OldSerial);

    // E-69
    const auto day = [&](int n) { return good->expires + std::chrono::days(n); };
    REQUIRE_FALSE(good->outdated(day(29)));
    REQUIRE(good->outdated(day(31)));

    for (const char* bad : {"", "[]", R"({"index":2,"serial":1,"expires":"2027-03-22T00:00:00Z"})", R"({"index":1,"serial":-1,"expires":"2027-03-22T00:00:00Z"})",
                            R"({"index":1,"serial":1,"expires":"2027-02-30T00:00:00Z"})", R"({"index":1,"serial":1,"expires":"soon"})", R"({"index":1,"serial":1})"}) {
        CAPTURE(bad);
        REQUIRE(read_index(bad, 0).error() == InstallError::BadIndex);
    }
}

TEST_CASE("Index: what this mpvx doesn't understand is left out", "[plugin][index]") {
    std::string unknown_permission = version("2.0.0");
    unknown_permission.replace(unknown_permission.find("player.observe"), 14, "player.telepathy");
    std::string other_host = version("2.1.0");
    other_host.replace(other_host.find("github.com"), 10, "evil.org.x");
    std::string bad_hash = version("2.2.0");
    bad_hash.replace(bad_hash.find(kHash), 64, std::string(64, 'g'));
    const auto r = read_index(index(version("1.0.0", R"(,"new_member":[1])") + "," + unknown_permission + "," + other_host + "," + bad_hash + "," + version("latest")), 0);
    REQUIRE(r);
    REQUIRE(r->find("foo")->versions.size() == 1);

    std::string bad_entry = index(version("1.0.0"));
    bad_entry.replace(bad_entry.find("\"foo\""), 5, "\"../x\"");
    REQUIRE(read_index(bad_entry, 0)->plugins.empty());
}

TEST_CASE("Index: the best version for this system", "[plugin][index]") {
    const auto best = [](std::string_view versions, std::string_view revoked = "") {
        const auto r = read_index(index(versions, revoked), 0);
        const auto offer = best_offer(*r->find("foo"), "0.2.0", "linux-x86_64");
        return offer ? offer->version : std::string("none");
    };
    REQUIRE(best(version("1.9.0") + "," + version("1.10.0") + "," + version("1.2.0")) == "1.10.0");
    REQUIRE(best(version("1.0.0") + "," + version("1.1.0"), "\"1.1.0\"") == "1.0.0");
    REQUIRE(best(version("1.0.0", "", "linux-aarch64")) == "none");
    REQUIRE(best(version("1.0.0", "", "linux-x86_64")) == "1.0.0");
    std::string newer_mpvx = version("3.0.0");
    newer_mpvx.replace(newer_mpvx.find("0.1.0"), 5, "0.3.0");
    std::string newer_protocol = version("4.0.0");
    newer_protocol.replace(newer_protocol.find("\"protocol\":1"), 12, "\"protocol\":2");
    REQUIRE(best(version("1.0.0") + "," + newer_mpvx + "," + newer_protocol) == "1.0.0");
    REQUIRE(best("") == "none");
    REQUIRE(read_index(index(version("1.0.0"), "\"0.9.0\""), 0)->revoked("foo", "0.9.0"));
}

TEST_CASE("Unlisted plugins: the release's version, files and checksums", "[plugin][index]") {
    const auto r = read_release(std::format(
        R"({{"id":1,"tag_name":"v1.2.0","assets":[{{"name":"foo-1.2.0-any.tar.gz","size":5,"digest":"sha256:{}","browser_download_url":"https://github.com/o/foo/a"}},{{"name":"old.tar.gz","size":5,"digest":null,"browser_download_url":"https://github.com/o/foo/b"}},{{"name":"x","size":5,"digest":null,"browser_download_url":"http://evil.org/"}}]}})",
        std::string(64, 'B')));
    REQUIRE(r);
    REQUIRE(r->version == "1.2.0");
    REQUIRE(r->assets.size() == 2);
    REQUIRE(r->assets[0].sha256 == std::string(64, 'b'));
    REQUIRE_FALSE(read_release(R"({"tag_name":"nightly","assets":[]})"));
    REQUIRE_FALSE(read_release(R"({"message":"Not Found"})"));

    const auto pick = [](std::vector<std::string> names, std::string hash = kHash) {
        std::vector<Asset> assets;
        for (std::string& n : names) assets.push_back({std::move(n), "https://github.com/", hash, 1});
        const auto a = pick_unlisted_asset(assets, "linux-x86_64");
        return a ? a->name : std::string(install_error_text(a.error()));
    };
    REQUIRE(pick({"a-any.tar.gz", "a-linux-x86_64.tar.gz", "a-linux-aarch64.tar.gz"}) == "a-linux-x86_64.tar.gz");
    REQUIRE(pick({"a-any.tar.gz", "a-linux-aarch64.tar.gz"}) == "a-any.tar.gz");
    REQUIRE(pick({"a-any.tar.gz", "b-any.tar.gz"}) == install_error_text(InstallError::NoMatchingAsset));
    REQUIRE(pick({"a.zip"}) == install_error_text(InstallError::NoMatchingAsset));
    REQUIRE(pick({"a-any.tar.gz"}, "") == install_error_text(InstallError::NoDigest));

    REQUIRE(parse_digest("sha256:" + kHash) == kHash);
    for (const std::string& bad : {kHash, "sha512:" + kHash, "sha256:" + kHash + "a", std::string("sha256:"), std::string()}) REQUIRE_FALSE(parse_digest(bad));
    for (const char* good : {"o/r", "quiet-visage/mpvx-plugin_1.x"}) REQUIRE(is_repository(good));
    for (const char* bad : {"", "o", "o/", "/r", "o/r/x", "o/..", "o r/x", "-o/r", "https://github.com/o/r"}) REQUIRE_FALSE(is_repository(bad));
    REQUIRE(same_repository("Quiet-Visage/mpvx", "quiet-visage/MPVX"));
    REQUIRE_FALSE(same_repository("o/r", "o/r2"));
}

TEST_CASE("Index: what GitHub says about a repository", "[plugin][index]") {
    const auto r = read_repository(
        R"({"id":1,"name":"foo","owner":{"login":"o","id":2,"avatar_url":"https://avatars.githubusercontent.com/u/2?v=4"},"description":"A plugin",
            "language":"C++","stargazers_count":27,"forks_count":3,"open_issues_count":2,"updated_at":"2026-08-01T00:00:00Z","pushed_at":"2026-07-04T10:00:00Z"})");
    REQUIRE(r);
    REQUIRE(r->info.name == "foo");
    REQUIRE(r->info.owner == "o");
    REQUIRE(r->info.description == "A plugin");
    REQUIRE(r->info.language == "C++");
    REQUIRE((r->info.stars == 27 && r->info.forks == 3 && r->info.issues == 2));
    REQUIRE(r->info.updated == std::chrono::sys_days(std::chrono::year(2026) / 7 / 4) + std::chrono::hours(10));
    REQUIRE(r->avatar_url == "https://avatars.githubusercontent.com/u/2?v=4");

    const auto empty = read_repository(R"({"name":"foo","owner":{"login":"o","avatar_url":null},"description":null,"language":null,"pushed_at":null})");
    REQUIRE(empty);
    REQUIRE((empty->info.description.empty() && empty->info.language.empty() && !empty->info.updated && empty->avatar_url.empty()));
    const auto odd = read_repository(std::format(R"({{"name":"foo","owner":{{"login":"o","avatar_url":"https://example.org/a.png"}},"description":"{}","pushed_at":"soon"}})",
                                                 std::string(500, 'x')));
    REQUIRE(odd);
    REQUIRE(odd->avatar_url.empty());
    REQUIRE(odd->info.description.size() < 210);
    REQUIRE_FALSE(odd->info.updated);
    for (const char* bad : {"", "[]", "{}", R"({"name":"foo"})", R"({"name":"..","owner":{"login":"o"}})", R"({"name":"foo","owner":{"login":"o/x"}})",
                            R"({"name":"foo","owner":{"login":"o"},"stargazers_count":-1})", R"({"name":"foo","owner":{"login":"o"},"forks_count":"many"})"}) {
        INFO(bad);
        REQUIRE_FALSE(read_repository(bad));
    }
}

TEST_CASE("Index: what scripts/plugin-index makes is what mpvx accepts", "[plugin][index]") {
    if (std::system("openssl version >/dev/null 2>&1") != 0) SKIP("the openssl command isn't installed");
    const mpvx::test::TempDir tmp("index-tool");
    const auto run = [&](const std::string& command) { return std::system(std::format("cd '{}' && {} >>log 2>&1", tmp.path.string(), command).c_str()) == 0; };
    const std::string tool = std::format("python3 '{}'", MPVX_INDEX_TOOL);
    std::filesystem::create_directories(tmp.path / "plugins");
    std::ofstream(tmp.path / "plugins/foo.json")
        << R"({"id":"foo","name":"Foo","description":"d","repo":"o/foo","official":false,"versions":[)" << version("1.0.0") << R"(],"revoked":["0.9.0"]})";
    REQUIRE(run("openssl genpkey -algorithm ed25519 -out key.pem && openssl pkey -in key.pem -pubout -outform DER -out public.der"));
    const bool made = run(tool + " build plugins --serial 3") && run(tool + " sign index.json --key key.pem");
    INFO(mpvx::test::read_text(tmp.path / "log"));
    REQUIRE(made);

    const std::string der = mpvx::test::read_text(tmp.path / "public.der");
    REQUIRE(der.size() == 44);
    PublicKey key{};
    std::ranges::transform(der.substr(12), key.begin(), [](char c) { return static_cast<std::uint8_t>(c); });
    std::string text = mpvx::test::read_text(tmp.path / "index.json");
    const std::string signature = mpvx::test::read_text(tmp.path / "index.json.sig");
    REQUIRE(verify_index(text, signature, {key}));
    const auto list = read_index(text, 0);
    REQUIRE(list);
    REQUIRE(list->serial == 3);
    REQUIRE(best_offer(*list->find("foo"), "0.1.0", "linux-x86_64")->version == "1.0.0");
    REQUIRE(list->revoked("foo", "0.9.0"));
    text[text.find("1.0.0")] = '2';
    REQUIRE_FALSE(verify_index(text, signature, {key}));

    // It doesn't sign what mpvx would leave out.
    std::ofstream(tmp.path / "index.json") << index(version("1.0"));
    REQUIRE_FALSE(run(tool + " sign index.json --key key.pem"));

    // The browser's sign-ins are only for official plugins.
    std::string cookies = version("1.0.0");
    const auto list_at = cookies.find("\"permissions\":[");
    REQUIRE(list_at != std::string::npos);
    cookies.replace(list_at, cookies.find(']', list_at) + 1 - list_at, R"("permissions":["browser_cookies"])");
    for (const bool official : {true, false}) {
        std::string text_of = index(cookies);
        text_of.replace(text_of.find("\"repo\":\"o/foo\""), 14, "\"repo\":\"quiet-visage/foo\"");
        for (auto at = text_of.find("github.com/o/foo"); at != std::string::npos; at = text_of.find("github.com/o/foo")) text_of.replace(at, 16, "github.com/quiet-visage/foo");
        if (!official) text_of.replace(text_of.find("\"official\":true"), 15, "\"official\":false");
        std::ofstream(tmp.path / "cookies.json") << text_of;
        INFO(text_of);
        REQUIRE(run(tool + " check cookies.json") == official);
    }

    // A published version stays on the list, or mpvx couldn't stop it any more.
    const auto write = [&](const char* name, const std::string& versions, int serial) {
        std::string made_by_others = index(versions, "", serial);
        made_by_others.replace(made_by_others.find("\"official\":true"), 15, "\"official\":false");
        std::ofstream(tmp.path / name) << made_by_others;
    };
    const std::string both = version("1.0.0") + "," + version("1.1.0");
    write("old.json", both, 3);
    write("new.json", both + "," + version("1.2.0-rc.1"), 4);
    REQUIRE(run(tool + " check new.json --previous old.json"));
    for (const std::string& bad : {version("1.0.0"), both + "," + version("1.2.0-01"), both + "," + version("1.2.0-a..b")}) {
        INFO(bad);
        write("new.json", bad, 4);
        REQUIRE_FALSE(run(tool + " check new.json --previous old.json"));
    }
}
