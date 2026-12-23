// Google Drive plugin: saving online videos (docs/plugin-system-spec.md §13.2, §13.4,
// docs/google-drive-spec.md §7).
#include "cloud/transfer_queue.hpp"
#include "fake_mpvx.hpp"
#include "gdrive/saving.hpp"
#include "gdrive/settings.hpp"
#include "support/cloud_test_util.hpp"

#include <catch2/catch_test_macros.hpp>

#include <fstream>

using namespace mpvx;
using namespace mpvx::test;
using plugin::ErrorCode;
using Texts = std::vector<std::string>;

namespace {

struct Env {  // for the fake yt-dlp, which is a child of this program
    std::string name;
    Env(std::string n, const std::string& value) : name(std::move(n)) { ::setenv(name.c_str(), value.c_str(), 1); }
    ~Env() { ::unsetenv(name.c_str()); }
    Env(const Env&) = delete;
    Env& operator=(const Env&) = delete;
};

std::string fixture_path(std::string_view name) { return (std::filesystem::path(MPVX_TEST_DATA_DIR) / "cloud" / name).string(); }

struct World : FakeMpvx {
    Env log{"FAKE_YTDLP_LOG", (tmp.path / "ytdlp.log").string()};
    World() {
        settings = std::format(R"({{"ytdlp_path":"{}/tests/support/fake-yt-dlp","save_subtitles":false}})", MPVX_SOURCE_DIR);
        start();
        connect();
        REQUIRE(wait_until([&] { return row("yt-dlp 2026.10.21").has_value(); }));
    }
    void plays(std::string_view fixture, const std::string& address = "https://example.com/watch?v=1") {
        will("player.ytdl", std::format(R"({{"load":1,"webpage_url":"{}","format":"","info":{}}})", address, read_fixture(fixture)));
    }
    std::string first_job() {
        const auto all = all_jobs();
        return all.empty() ? "" : std::format("{} {}", all[0].state, all[0].title);
    }
    std::string mpvx_folder() { return folders().at(0).substr(folders().at(0).rfind('/') + 1); }
    std::string runs() const { return read_text(tmp.path / "ytdlp.log"); }
};
const std::string kHere = R"({"values":{"target":"0"}})";

} // namespace

TEST_CASE("Drive plugin: saving what is playing", "[gdrive][saving]") {
    World m;
    m.will_not("player.ytdl", ErrorCode::NotFound);
    REQUIRE(m.refused("save-current") == "Only online videos can be saved to Google Drive.");

    m.plays("ytdlp_merged.json");
    m.will("ui.form", [&](const std::string& params) {
        const auto f = proto::decode<proto::FormParams>(params);
        REQUIRE(f);
        REQUIRE(f->title == "Save to Google Drive");
        REQUIRE(f->text == R"(Merged "video")");
        REQUIRE(f->fields.str.contains(R"("label":"mpvx · me@example.com")"));
        REQUIRE(f->fields.str.contains(R"("label":"Another folder…")"));
        return FakeMpvx::Outcome(kHere);
    });
    REQUIRE(m.refused("save-current") == "");
    REQUIRE(m.said("Saving “Merged \"video\"” to Google Drive."));
    REQUIRE(wait_until([&] { return m.first_job() == R"(done Merged "video")"; }));
    REQUIRE(m.google.uploads().size() >= 1);
    const auto job = m.all_jobs()[0];
    REQUIRE(job.detail == "mpvx · me@example.com");
    REQUIRE(job.actions->at(0).label == "Open in Google Drive");
    const auto shown = m.run(job.actions->at(0).command, job.actions->at(0).args->str);
    REQUIRE(shown);
    REQUIRE(shown->starts_with(R"({"open_url":"https://drive.google.com/file/d/)"));
    REQUIRE(m.shown("ui.notify").size() == 1);
    // Every run of yt-dlp asks for the browser's sign-in, and goes on without it.
    REQUIRE(m.shown("cookies.get").size() == 1);
    REQUIRE(m.autostart == false);

    // Known by what it is, not by its address.
    m.plays("ytdlp_merged.json", "https://youtu.be/other");
    m.will("ui.form", kHere);
    m.will("ui.confirm", [&](const std::string& params) {
        REQUIRE(params.contains("This video is in your Drive already"));
        REQUIRE(params.contains("the folder “mpvx”"));
        return FakeMpvx::Outcome(R"({"confirmed":false})");
    });
    REQUIRE(m.refused("save-current") == "");
    REQUIRE(m.all_jobs().size() == 1);

    REQUIRE(m.run("remove", job.actions->at(1).args->str));
    REQUIRE(wait_until([&] { return m.all_jobs().empty(); }));
    REQUIRE(m.wrong == "");
}

TEST_CASE("Drive plugin: videos that can't be saved", "[gdrive][saving]") {
    World m;
    for (const char* bad : {"ytdlp_live.json", "ytdlp_drm.json"}) {
        m.plays(bad);
        m.will("ui.form", kHere);
        REQUIRE_FALSE(m.refused("save-current").empty());
    }
    m.will("ui.form", R"({"values":{"target":"0","url":"example.com"}})");
    REQUIRE(m.refused("save-link").starts_with("Enter the address of a video"));
    const Env fails("FAKE_YTDLP_MODE", "fail");
    m.will("ui.form", R"({"values":{"target":"0","url":"https://example.com/x"}})");
    REQUIRE(m.refused("save-link").contains("Unsupported URL"));
    REQUIRE(m.all_jobs().empty());
    REQUIRE(m.wrong == "");
}

TEST_CASE("Drive plugin: saving a playlist", "[gdrive][saving]") {
    World m;
    const Env flat("FAKE_YTDLP_FLAT_JSON", fixture_path("ytdlp_playlist.json")), json("FAKE_YTDLP_JSON", fixture_path("ytdlp_merged.json"));
    m.will("ui.form", R"({"values":{"target":"0","url":"https://example.com/list"}})");
    m.will("ui.form", [&](const std::string& params) {
        const auto f = proto::decode<proto::FormParams>(params);
        REQUIRE(f);
        REQUIRE(f->title == "My Playlist");
        REQUIRE(f->fields.str.contains(R"("options":[{"value":"0","label":"First"},{"value":"1","label":"Second"}])"));
        REQUIRE(f->fields.str.contains(R"("default":["0","1"])"));
        return FakeMpvx::Outcome(R"({"values":{"videos":["1"],"folder":true}})");
    });
    REQUIRE(m.refused("save-link") == "");
    REQUIRE(m.said("Saving 1 videos to Google Drive."));
    REQUIRE(wait_until([&] { return m.first_job().starts_with("done"); }));
    // In a folder of its own.
    const auto entries = m.call("source.browse", std::format(R"({{"space":"me1","folder":"{}","purpose":"library"}})", m.mpvx_folder()));
    REQUIRE(entries.contains(R"("name":"My Playlist")"));
    REQUIRE(m.runs().contains("https://example.com/watch?v=b"));
    REQUIRE_FALSE(m.runs().contains("https://example.com/watch?v=a"));
    REQUIRE(m.wrong == "");
}

TEST_CASE("Drive plugin: names that mpvx doesn't take as they are", "[gdrive][saving]") {
    World m;
    m.will("ui.pick_folder", std::format(R"({{"space":"me1","folder":"abc","name":"{}\n{}"}})", std::string(50, 'x'), std::string(100, 'y')));
    REQUIRE(m.refused("set-target") == "");
    const std::filesystem::path list = m.tmp.path / "list.json";
    std::ofstream(list) << R"({"_type":"playlist","title":"A\u0007","entries":[{"title":"One\nTwo","url":"https://example.com/1"},{"title":"","url":"https://example.com/2"}]})";
    const Env flat("FAKE_YTDLP_FLAT_JSON", list.string());
    m.will("ui.form", R"({"values":{"target":"0","url":"https://example.com/list"}})");
    m.will_not("ui.form");
    REQUIRE(m.refused("save-link") == "");
    REQUIRE(m.shown("ui.form").size() == 2);
    REQUIRE(m.shown("ui.form").at(1).contains(R"("label":"One Two")"));
    REQUIRE(m.wrong == "");
}

TEST_CASE("Drive plugin: a link to Drive is copied, into a folder of choice", "[gdrive][saving]") {
    World m;
    m.google.add_file(drive_file("theirs", "Theirs.mkv", ""));
    const std::string own = m.mpvx_folder();
    m.will("ui.form", R"({"values":{"target":"other","url":" https://drive.google.com/file/d/theirs/view\n"}})");
    m.will("ui.pick_folder", [&](const std::string& params) {
        REQUIRE(params == R"({"title":"Save to Google Drive","purpose":"save","space":"me1"})");
        return FakeMpvx::Outcome(std::format(R"({{"space":"me1","folder":"{}","name":"mpvx"}})", own));
    });
    REQUIRE(m.refused("save-link") == "");
    REQUIRE(wait_until([&] { return m.first_job() == "done Theirs.mkv"; }));
    REQUIRE(m.google.count("POST", "/drive/v3/files/theirs/copy") == 1);
    REQUIRE(m.runs().empty());
    REQUIRE(m.wrong == "");
}

TEST_CASE("Drive plugin: transfers go on after a restart", "[gdrive][saving]") {
    World m;
    const Env json("FAKE_YTDLP_JSON", fixture_path("ytdlp_merged.json"));  // asked again after an interruption
    {
        const Env slow("FAKE_YTDLP_SLEEP", "30");
        m.plays("ytdlp_merged.json");
        m.will("ui.form", kHere);
        REQUIRE(m.refused("save-current") == "");
        REQUIRE(wait_until([&] { return m.first_job().starts_with("running"); }));
        REQUIRE(wait_until([&] { return m.autostart == true; }));
        const auto job = m.all_jobs()[0];
        REQUIRE(job.unit == "MB");
        REQUIRE(job.phases->at(0).label == "Prepare");
        REQUIRE(job.actions->at(0).label == "Pause");
        // From mpvx's list of jobs, which only knows the job.
        REQUIRE(m.run("pause", "{}", std::format(R"("job":"{}")", job.id)));
        REQUIRE(wait_until([&] { return m.first_job().starts_with("paused"); }));
        REQUIRE(m.run("resume", job.actions->at(0).args->str));
        REQUIRE(wait_until([&] { return m.first_job().starts_with("running"); }));
        m.cut();  // mpvx was killed
    }
    m.start();
    REQUIRE(wait_until([&] { return m.first_job().starts_with("done"); }));
    REQUIRE(wait_until([&] { return m.autostart == false; }));
    REQUIRE(m.wrong == "");
}

TEST_CASE("Drive plugin: another mpvx window has the transfers", "[gdrive][saving]") {
    World m;
    m.stop();
    cloud::TransferQueue::Deps deps;
    deps.state_dir = m.tmp.path / "state";
    deps.staging_dir = m.tmp.path / "x";
    deps.start_workers = false;
    cloud::TransferQueue other(std::move(deps));
    other.open();
    REQUIRE_FALSE(other.read_only());
    m.start();
    REQUIRE(wait_until([&] { return m.row("Transfers are managed by another mpvx window.").has_value(); }));
    m.plays("ytdlp_merged.json");
    REQUIRE(m.refused("save-current") == "Transfers are managed by another mpvx window.");
}

TEST_CASE("Drive plugin: the browser's sign-in reaches yt-dlp without a file", "[gdrive][saving]") {
    World m;
    const std::filesystem::path program = m.tmp.path / "yt-dlp";
    std::ofstream(program) << "#!/bin/sh\nfor a in \"$@\"; do\n  if [ \"$a\" = --version ]; then echo 2026.10.21; exit 0; fi\ndone\n"
                           << "printf '%s\\n' \"$*\" >> " << (m.tmp.path / "args").string() << "\ncat /proc/self/fd/3 >> " << (m.tmp.path / "cookies").string()
                           << "\necho 'ERROR: Sign in to confirm' >&2\nexit 1\n";
    std::filesystem::permissions(program, std::filesystem::perms::owner_all);
    m.notify("settings.changed", std::format(R"({{"values":{{"ytdlp_path":"{}"}}}})", program.string()));
    m.will("ui.form", R"({"values":{"target":"0","url":"https://example.com/x"}})");
    for (int i = 0; i < 2; ++i) m.will("cookies.get", R"({"site":"example.com","cookies":".example.com\tTRUE\t/\tTRUE\t0\tk\tv\n"})");
    const std::string why = m.refused("save-link");
    REQUIRE(why.contains("needs a sign-in"));
    REQUIRE(m.shown("cookies.get").back() == R"({"url":"https://example.com/x"})");
    REQUIRE(read_text(m.tmp.path / "cookies").contains(".example.com\tTRUE\t/\tTRUE\t0\tk\tv\n"));
    REQUIRE(read_text(m.tmp.path / "args").contains("--cookies /proc/self/fd/3"));
    REQUIRE_FALSE(read_text(m.tmp.path / "args").contains("TRUE"));
    REQUIRE(m.wrong == "");
}

TEST_CASE("Drive plugin: which JavaScript runtime yt-dlp gets", "[gdrive][saving]") {
    const auto with = [](std::string_view path, const Texts& installed) {
        const auto t = gdrive::find_js_runtime({}, path, [&](std::string_view name) { return std::ranges::contains(installed, name) ? std::format("/usr/bin/{}", name) : std::string(); });
        return t.js_runtime + "|" + t.js_argument;
    };
    REQUIRE(with("", {}) == "|");
    REQUIRE(with("", {"node", "deno"}) == "deno|");  // used without being asked
    REQUIRE(with("", {"node", "bun"}) == "node|node");
    REQUIRE(with("", {"qjs"}) == "quickjs|quickjs");
    REQUIRE(with("/home/me/.deno/bin/deno", {"node"}) == "deno|deno:/home/me/.deno/bin/deno");
    REQUIRE(with("/opt/node-24/bin/node", {}) == "node|node:/opt/node-24/bin/node");
    REQUIRE(with("/usr/bin/python3", {"node"}) == "|");
}

TEST_CASE("Drive plugin: settings", "[gdrive][saving]") {
    const auto s = gdrive::read_settings(
        R"({"save_format":"b","save_container":"mp4","save_subtitles":false,"subtitle_languages":"de, pt-BR,,de","max_active_transfers":3,"resume_transfers_on_start":false,"staging_dir":"/s","ytdlp_path":"/y","js_runtime":"/j","frame_thumbnails":true})");
    REQUIRE(s.prefs.save_format == "b");
    REQUIRE(s.prefs.mp4_container);
    REQUIRE_FALSE(s.prefs.save_subtitles);
    REQUIRE(s.prefs.subtitle_languages == Texts{"de", "pt-BR"});
    REQUIRE(s.prefs.max_active_transfers == 3);
    REQUIRE_FALSE(s.prefs.resume_transfers_on_start);
    REQUIRE(s.prefs.staging_dir == "/s");
    REQUIRE(s.prefs.ytdlp_path == "/y");
    REQUIRE(s.js_runtime == "/j");
    REQUIRE(gdrive::read_settings("nonsense").prefs.max_active_transfers == 1);
    REQUIRE(gdrive::read_settings(R"({"max_active_transfers":99})").prefs.max_active_transfers == 3);
}
