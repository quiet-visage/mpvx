// The move of what mpvx's own Google Drive left behind to its plugin (docs/plugin-system-spec.md §13.3).
#include "plugin/legacy_drive.hpp"
#include "support/test_util.hpp"

#include <catch2/catch_test_macros.hpp>

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <string_view>

using namespace mpvx::plugin;
using mpvx::test::read_text;
namespace fs = std::filesystem;

namespace {

struct Old {
    mpvx::test::TempDir tmp{"legacy-drive"};
    LegacyDrive d{tmp.path / "state", tmp.path / "cache", tmp.path / "state/plugins/gdrive", tmp.path / "cache/plugins/gdrive/data"};

    Old() {
        fs::create_directories(d.state);
        fs::create_directories(d.cache);
        write(d.state / "cloud-accounts.json", R"({"version":1,"accounts":[]})");
    }
    static void write(const fs::path& file, std::string_view text) {
        fs::create_directories(file.parent_path());
        std::ofstream(file, std::ios::binary) << text;
    }
    void transfers(std::string_view list) const { write(d.state / "transfers.json", std::format(R"({{"version":1,"transfers":[{}]}})", list)); }
    std::string staging() const { return (d.cache / "staging").string(); }
};

} // namespace

TEST_CASE("Legacy Drive: only the plugin that takes its place gets the sign-ins", "[plugin][legacy]") {
    REQUIRE(succeeds_drive(PluginOrigin::Index, "gdrive"));
    REQUIRE(succeeds_drive(PluginOrigin::Bundled, "gdrive"));
    REQUIRE(succeeds_drive(PluginOrigin::Development, "gdrive"));
    REQUIRE_FALSE(succeeds_drive(PluginOrigin::Unlisted, "gdrive"));
    REQUIRE_FALSE(succeeds_drive(PluginOrigin::Index, "mcp"));
}

TEST_CASE("Legacy Drive: nothing to copy", "[plugin][legacy]") {
    Old o;
    fs::remove(o.d.state / "cloud-accounts.json");
    REQUIRE_FALSE(has_legacy_drive(o.d.state));
    REQUIRE_FALSE(copy_legacy_drive(o.d)->unfinished);
    REQUIRE_FALSE(fs::exists(o.d.plugin_state));
}

TEST_CASE("Legacy Drive: accounts and transfers are copied, and the originals stay", "[plugin][legacy]") {
    Old o;
    const std::string big(2u << 20, 'v');
    Old::write(o.d.cache / "staging/a1/media.mkv", big);
    Old::write(o.d.cache / "staging/a1/result.txt", o.staging() + "/a1/media.mkv\n");
    Old::write(o.d.cache / "staging/a2/media.mkv", big);
    Old::write(o.d.cache / "staging/a3/media.mkv", big);
    o.transfers(std::format(R"({{"id":"a1","state":"uploading","total_bytes":18446744073709551615,"staging_dir":"{0}"}},)"
                            R"({{"id":"a2","state":"done","staging_dir":"{0}"}},)"
                            R"({{"id":"a3","state":"failed","staging_dir":"/mnt/other"}},)"
                            R"({{"id":"../a2","state":"paused","staging_dir":""}})",
                            o.staging()));
    const std::string before = read_text(o.d.state / "transfers.json");

    const auto r = copy_legacy_drive(o.d);
    REQUIRE(r);
    REQUIRE(r->unfinished);
    REQUIRE(read_text(o.d.plugin_state / "cloud-accounts.json") == read_text(o.d.state / "cloud-accounts.json"));
    REQUIRE((fs::status(o.d.plugin_state / "cloud-accounts.json").permissions() & fs::perms::mask) == (fs::perms::owner_read | fs::perms::owner_write));
    REQUIRE(read_text(o.d.state / "transfers.json") == before);
    const std::string after = read_text(o.d.plugin_state / "transfers.json");
    REQUIRE_FALSE(after.contains(o.staging()));
    REQUIRE(after.contains(R"("staging_dir":"/mnt/other")"));
    REQUIRE(after.contains("18446744073709551615"));  // not read as a number on the way

    const fs::path moved = o.d.plugin_cache / "staging";
    REQUIRE(fs::hard_link_count(moved / "a1/media.mkv") == 2);  // takes no space
    REQUIRE(fs::hard_link_count(moved / "a1/result.txt") == 1);
    REQUIRE(read_text(o.d.cache / "staging/a1/media.mkv") == big);
    REQUIRE_FALSE(fs::exists(moved / "a2"));  // finished
    REQUIRE_FALSE(fs::exists(moved / "a3"));  // in another folder
}

TEST_CASE("Legacy Drive: what the plugin has already stays, also when it is repeated", "[plugin][legacy]") {
    Old o;
    o.transfers(R"({"id":"a1","state":"queued"})");
    Old::write(o.d.plugin_state / "transfers.json", "newer");
    REQUIRE(copy_legacy_drive(o.d)->unfinished);
    REQUIRE(read_text(o.d.plugin_state / "transfers.json") == "newer");
    Old::write(o.d.plugin_state / "cloud-accounts.json", "newer");
    REQUIRE(copy_legacy_drive(o.d));
    REQUIRE(read_text(o.d.plugin_state / "cloud-accounts.json") == "newer");
}

TEST_CASE("Legacy Drive: a damaged list of transfers doesn't keep the accounts", "[plugin][legacy]") {
    Old o;
    Old::write(o.d.state / "transfers.json", "{\"transf");
    const auto r = copy_legacy_drive(o.d);
    REQUIRE(r);
    REQUIRE_FALSE(r->unfinished);
    REQUIRE(fs::exists(o.d.plugin_state / "cloud-accounts.json"));
    REQUIRE_FALSE(fs::exists(o.d.plugin_state / "transfers.json"));
}

TEST_CASE("Legacy Drive: another window still uses it", "[plugin][legacy]") {
    Old o;
    const int fd = ::open((o.d.state / "transfers.json.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    REQUIRE(::flock(fd, LOCK_EX | LOCK_NB) == 0);
    const auto r = copy_legacy_drive(o.d);
    ::close(fd);
    REQUIRE_FALSE(r);
    REQUIRE(r.error().contains("Close the other mpvx window"));
    REQUIRE_FALSE(fs::exists(o.d.plugin_state / "cloud-accounts.json"));
    REQUIRE(copy_legacy_drive(o.d));
}
