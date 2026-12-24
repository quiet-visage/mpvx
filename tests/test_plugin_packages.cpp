// Downloading, checking and approving plugins (docs/plugin-system-spec.md §7.2, §11.3, §11.4).
#include "plugin/consent.hpp"
#include "plugin/packages.hpp"
#include "support/fake_github.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <vector>

using namespace mpvx::plugin;
using mpvx::test::FakeGithub;
using mpvx::test::read_text;
using mpvx::test::sha256_hex;
namespace fs = std::filesystem;

namespace {

constexpr const char* kPackageUrl = "https://github.com/o/foo/releases/download/v1.0.0/foo-1.0.0-any.tar.gz";

struct Fixture {
    mpvx::test::TempDir tmp{"packages"};
    FakeGithub github;
    Packages packages{IndexClient(github.fetch(), {github.key.public_key()}, tmp.path / "index.json"), PluginStore(tmp.path / "plugins"),
                      SandboxTools{MPVX_PLUGIN_LAUNCH, "/usr/bin/bwrap"}, nullptr};
    std::string package;

    Fixture() {
        const fs::path p = tmp.path / "package";
        fs::create_directories(p);
        std::ofstream(p / "mpvx-plugin.json") << R"({"manifest":1,"id":"foo","name":"Foo","version":"1.0.0","protocol":1,"run":{"runtime":"python3","entry":"main.py"},"permissions":["player.observe","network"]})";
        std::ofstream(p / "main.py") << "pass\n";
        package = mpvx::test::pack(p);
        github.set(kPackageUrl, {200, package, {}});
    }
    [[nodiscard]] std::string index(int serial = 1, std::string_view version = "1.0.0", std::string_view permissions = R"("network","player.observe")") const {
        return std::format(R"({{"index":1,"serial":{},"expires":"2027-03-22T00:00:00Z","plugins":[{{"id":"foo","name":"Foo","description":"d","repo":"o/foo","versions":[{{"version":"{}","protocol":1,"min_mpvx":"0.1.0","permissions":[{}],"assets":{{"any":{{"url":"{}","size":{},"sha256":"{}"}}}}}}]}}]}})",
                           serial, version, permissions, kPackageUrl, package.size(), sha256_hex(package));
    }
    void set_release(std::string_view tag = "v1.0.0", std::int64_t repository = 42) {
        github.set("https://api.github.com/repos/o/foo", {200, std::format(R"({{"id":{},"full_name":"o/foo"}})", repository), {}});
        github.set("https://api.github.com/repos/o/foo/releases/latest",
                   {200, std::format(R"({{"tag_name":"{}","assets":[{{"name":"foo-1.0.0-any.tar.gz","size":{},"digest":"sha256:{}","browser_download_url":"{}"}}]}})", tag,
                                     package.size(), sha256_hex(package), kPackageUrl), {}});
    }
    [[nodiscard]] std::string get_listed() {
        const auto index = packages.client().refresh(0);
        if (!index) return std::format("index {}", static_cast<int>(index.error().error));
        return outcome(packages.listed(*index->find("foo"), "0.2.0"));
    }
    // "" = a candidate. Nothing may be left of anything else.
    [[nodiscard]] std::string outcome(const Installed<Candidate>& c) const {
        const auto left = std::distance(fs::directory_iterator(tmp.path / "plugins/.staging"), {});
        if (c) return left == 1 && fs::exists(c->folder / "main.py") ? "" : "wrong folder";
        return left == 0 ? std::string(install_error_text(c.error().error)) : "files are left";
    }
};
std::string text_of(InstallError e) { return std::string(install_error_text(e)); }
bool has_sandbox() { return std::system("bwrap --unshare-all --ro-bind / / true 2>/dev/null") == 0; }

} // namespace

TEST_CASE("Index client: keeps the last good list, and checks it again", "[plugin][packages]") {
    Fixture f;
    IndexClient& c = f.packages.client();
    REQUIRE_FALSE(c.saved());
    REQUIRE(c.refresh(0).error().error == InstallError::Offline);
    f.github.set_index(f.index(5));
    REQUIRE(c.refresh(0)->serial == 5);
    REQUIRE(c.saved()->serial == 5);

    f.github.set_index(f.index(4));
    REQUIRE(c.refresh(5).error().error == InstallError::OldSerial);
    REQUIRE(c.saved()->serial == 5);

    // A new list whose signature hasn't been published yet: asked twice, then the copy stays.
    const int before = f.github.requests("index.json.sig");
    f.github.set(std::string(FakeGithub::kIndex), {200, f.index(6), {}});
    REQUIRE(c.refresh(5).error().error == InstallError::BadSignature);
    REQUIRE(f.github.requests("index.json.sig") == before + 2);
    REQUIRE(c.saved()->serial == 5);

    std::ofstream(f.tmp.path / "index.json", std::ios::app) << " ";
    REQUIRE_FALSE(c.saved());
    f.github.set_index(std::string((4u << 20) + 1, ' '));
    REQUIRE(c.refresh(0).error().error == InstallError::BadIndex);
}

TEST_CASE("Packages: a listed plugin is what the list says", "[plugin][packages]") {
    if (!has_sandbox()) SKIP("bwrap can't isolate programs on this system");
    Fixture f;
    f.github.set_index(f.index());
    REQUIRE(f.get_listed().empty());
    fs::remove_all(f.tmp.path / "plugins/.staging");

    // Tampered with at each step.
    const std::string good = f.package;
    std::string changed = good;
    changed[changed.size() / 2] ^= 1;
    f.github.set(kPackageUrl, {200, changed, {}});
    REQUIRE(f.get_listed() == text_of(InstallError::WrongHash));
    f.github.set(kPackageUrl, {200, good + "x", {}});
    REQUIRE(f.get_listed() == text_of(InstallError::WrongSize));
    f.github.set(kPackageUrl, {200, good.substr(1), {}});
    REQUIRE(f.get_listed() == text_of(InstallError::WrongSize));
    f.github.set(kPackageUrl, {404, "", {}});
    REQUIRE(f.get_listed() == text_of(InstallError::Offline));
    f.github.set(kPackageUrl, {200, good, {}});
    f.github.set_index(f.index(1, "1.0.1"));
    REQUIRE(f.get_listed() == text_of(InstallError::Mismatch));
    f.github.set_index(f.index(1, "1.0.0", R"("player.observe")"));
    REQUIRE(f.get_listed() == text_of(InstallError::Mismatch));
    f.package = "not an archive";
    f.github.set(kPackageUrl, {200, f.package, {}});
    f.github.set_index(f.index());
    REQUIRE(f.get_listed() == text_of(InstallError::BadArchive));
}

TEST_CASE("Packages: an unlisted plugin from GitHub's latest release", "[plugin][packages]") {
    if (!has_sandbox()) SKIP("bwrap can't isolate programs on this system");
    Fixture f;
    f.set_release();
    const auto c = f.packages.unlisted("o/foo", 0);
    REQUIRE(f.outcome(c).empty());
    REQUIRE(c->origin == PluginOrigin::Unlisted);
    REQUIRE(c->repository == 42);
    f.packages.discard(*c);

    REQUIRE(f.outcome(f.packages.unlisted("o/foo", 41)) == text_of(InstallError::RepositoryChanged));
    f.set_release("v1.0.1");
    REQUIRE(f.outcome(f.packages.unlisted("o/foo", 42)) == text_of(InstallError::Mismatch));
    REQUIRE(f.packages.unlisted("nobody/none", 0).error().error == InstallError::Offline);
    REQUIRE(f.packages.unlisted("../x", 0).error().error == InstallError::NoRelease);
}

TEST_CASE("Packages: no request while GitHub refuses them", "[plugin][packages]") {
    Fixture f;
    f.github.set("https://api.github.com/repos/o/foo", {403, "", {{"retry-after", "600"}}});
    const auto first = f.packages.unlisted("o/foo", 0);
    REQUIRE(first.error().error == InstallError::RateLimited);
    REQUIRE(first.error().text.contains("10 minutes"));
    f.set_release();
    REQUIRE(f.packages.unlisted("o/foo", 0).error().error == InstallError::RateLimited);
    REQUIRE(f.github.requests("api.github.com") == 1);

    Fixture g;
    g.github.set("https://api.github.com/repos/o/foo", {404, "", {}});
    REQUIRE(g.packages.unlisted("o/foo", 0).error().error == InstallError::NoRelease);
}

TEST_CASE("Consent: sentences, and what an update adds", "[plugin][packages]") {
    Manifest m;
    m.permissions = {Permission::PlayerObserve, Permission::Network, Permission::LibraryProvide};
    m.stream_hosts = {"a.com", "*.b.com"};
    const auto before = approval_of(m);
    auto lines = permission_lines(m, {});
    REQUIRE(lines.size() == 3);
    REQUIRE(lines[1].emphasized);
    REQUIRE(lines[2].text.contains("a.com and *.b.com"));
    REQUIRE(std::ranges::none_of(lines, &PermissionLine::added));
    REQUIRE(covers(before, approval_of(m)));

    // H-21: a new host needs approval as a new permission does.
    m.stream_hosts.push_back("c.com");
    REQUIRE_FALSE(covers(before, approval_of(m)));
    lines = permission_lines(m, before);
    REQUIRE((!lines[0].added && !lines[1].added && lines[2].added));
    m.links = {"https://c.com/*"};
    REQUIRE(permission_lines(m, approval_of(m)).size() == 4);
    m.stream_hosts.clear();
    m.links.clear();
    m.permissions = {Permission::PlayerObserve};
    REQUIRE(covers(before, approval_of(m)));
}

TEST_CASE("Consent: a path that nobody has chosen for this setting", "[plugin][packages]") {
    using enum PluginSettingKind;
    const auto with = [](PluginSettingKind kind) {
        PluginSetting s;
        s.key = "theme";
        s.kind = kind;
        Manifest m;
        m.settings = {s};
        return m;
    };
    const Manifest choice = with(Choice), folder = with(Folder), program = with(Executable);
    const PluginSettings values{{"theme", std::string("/mnt")}, {"other", std::string("/srv")}};
    REQUIRE(grant_lines(choice, nullptr, values).empty());
    REQUIRE(grant_lines(folder, &folder, values).empty());  // the user has chosen it there
    REQUIRE(grant_lines(folder, &choice, values).at(0).text == "Read and change the folder /mnt");
    REQUIRE(grant_lines(folder, &program, values).size() == 1);
    REQUIRE(grant_lines(program, nullptr, values).at(0).text == "Read and run /mnt");  // from another computer's config.toml
    REQUIRE(grant_lines(folder, &choice, {}).empty());
    REQUIRE(grant_lines(program, nullptr, {{"theme", std::string("/usr/bin/yt-dlp")}}).empty());
}
