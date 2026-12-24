// Google Drive plugin: folders and lists of files (docs/plugin-system-spec.md §9, §13.2,
// docs/google-drive-spec.md §6).
#include "fake_mpvx.hpp"

#include <catch2/catch_test_macros.hpp>

using namespace mpvx;
using namespace mpvx::test;
using plugin::ErrorCode;
using Texts = std::vector<std::string>;

namespace {

// ROOT ┬ Films ┬ A.mkv, A.srt
//      │       └ Old ─ B.mkv
//      └ notes.txt, Link → B.mkv
void fill(FakeGoogle& g) {
    g.add_file(drive_folder("films", "Films", "ROOT"));
    g.add_file(drive_folder("old", "Old", "films"));
    FakeFile a = drive_file("a", "A.mkv", "films");
    a.md5 = "0123";
    a.width = 1920;
    a.height = 1080;
    a.duration_ms = 60'000;
    a.thumbnail = "https://lh3.googleusercontent.com/x=s220";
    g.add_file(a);
    g.add_file(drive_file("asub", "A.srt", "films", "application/x-subrip"));
    g.add_file(drive_file("b", "B.mkv", "old"));
    g.add_file(drive_file("notes", "notes.txt", "ROOT", "text/plain"));
    FakeFile link = drive_file("link", "Link", "ROOT", "application/vnd.google-apps.shortcut");
    link.shortcut_target = "b";
    link.shortcut_target_mime = "video/x-matroska";
    g.add_file(link);
}

} // namespace

TEST_CASE("Drive plugin: the whole list, then only what has changed", "[gdrive][library]") {
    FakeMpvx m;
    fill(m.google);
    m.google.add_file(drive_file("sent", "Sent.mkv", ""));             // shared by somebody
    m.google.add_file(drive_file("hidden", "Hidden.mkv", "theirs"));  // in a folder that this account can't see
    m.start();
    m.connect();
    m.sync();
    const std::string mine = m.folders().at(0).substr(m.folders().at(0).rfind('/') + 1);  // the mpvx folder
    const Texts all{"A.mkv<films", "A.srt<films", "B.mkv<old", "Films<root", "Hidden.mkv<theirs,shared-with-me", "Link<root", "My Drive<", "Old<films", "Sent.mkv<shared-with-me", "Shared with me<", "mpvx<root"};
    REQUIRE(m.listed() == all);
    const auto a = *m.node("a");
    REQUIRE(a.kind == "video");
    REQUIRE(a.size == 10);
    REQUIRE(a.tag == "0123");
    REQUIRE(a.duration == 60.0);
    REQUIRE(a.height == 1080);
    REQUIRE(a.thumb == true);
    REQUIRE(a.mtime_ms == 1'767'323'045'000);
    REQUIRE(m.node("link")->target == "b");
    REQUIRE(m.node("link")->kind == "video");
    REQUIRE(m.node(mine)->kind == "folder");

    m.google.clear_requests();
    m.google.remove_file("asub");
    m.google.update_file(drive_file("c", "C.mkv", "old"));
    m.google.update_file(drive_file("b", "B2.mkv", "films"));
    m.google.update_file(drive_file("a", "A.txt", "films", "text/plain"));  // not a video any more
    m.sync();
    REQUIRE(m.google.count("GET", "/drive/v3/files") == 0);  // no list of everything
    const Texts changed{"B2.mkv<films", "C.mkv<old", "Films<root", "Hidden.mkv<theirs,shared-with-me", "Link<root", "My Drive<", "Old<films", "Sent.mkv<shared-with-me", "Shared with me<", "mpvx<root"};
    REQUIRE(m.listed() == changed);

    // After a restart, too.
    m.stop();
    m.start();
    REQUIRE(wait_until([&] { return m.state_of("me1") == "ready"; }));
    m.google.clear_requests();
    m.google.update_file(drive_file("d", "D.mkv", "films"));
    m.google.update_file(drive_file("e", "E.mkv", "other"));
    m.sync();
    REQUIRE(m.google.count("GET", "/drive/v3/files") == 0);
    REQUIRE(m.node("d")->parents == Texts{"films"});
    REQUIRE(m.node("e")->parents == Texts{"other", "shared-with-me"});

    // Google has forgotten the position.
    m.google.fail({.path_prefix = "/drive/v3/changes", .status = 410, .reason = "gone"});
    m.google.remove_file("d");
    m.sync();
    REQUIRE_FALSE(m.node("d"));
    REQUIRE(m.node("c"));
    REQUIRE(m.wrong == "");
}

TEST_CASE("Drive plugin: long lists come in pages", "[gdrive][library]") {
    FakeMpvx m;
    m.google.add_file(drive_folder("many", "Many", "ROOT"));
    for (int i = 0; i < 2500; ++i) m.google.add_file(drive_file(std::format("f{}", i), std::format("{}.mkv", i), "many"));
    m.start();
    m.connect();
    m.sync();
    REQUIRE(m.lists["me1"].nodes.size() == 2504);
    REQUIRE(m.lists["me1"].pages >= 3);
    for (int i = 0; i < 1500; ++i) m.google.remove_file(std::format("f{}", i));
    m.sync();
    REQUIRE(m.lists["me1"].nodes.size() == 1004);
    REQUIRE(m.wrong == "");
}

TEST_CASE("Drive plugin: shared drives are listed once the user has a folder of theirs", "[gdrive][library]") {
    FakeMpvx m;
    fill(m.google);
    m.google.add_drive("team", "Team");
    FakeFile f = drive_folder("tf", "Shows", "team");
    f.drive_id = "team";
    m.google.add_file(f);
    f = drive_file("tv", "Show.mkv", "tf");
    f.drive_id = "team";
    m.google.add_file(f);
    m.start();
    m.connect();
    m.sync();
    REQUIRE_FALSE(m.node("tv"));

    // Through the dialog that mpvx shows, which asks for the places first.
    const auto places = m.call("source.browse", R"({"purpose":"library"})");
    REQUIRE(places.contains(R"({"space":"me1","folder":"team","name":"Team","selectable":true,"detail":"me@example.com"})"));
    m.will("ui.pick_folder", R"({"space":"me1","folder":"team","name":"Team"})");
    REQUIRE(m.refused("add-folder") == "");
    REQUIRE(m.said("Added “Team” to your library."));
    REQUIRE(m.folders().back() == "gdrive://me1/drive/team");
    REQUIRE(m.root("gdrive://me1/drive/team")->name == "Team (Shared drive)");
    m.sync();
    REQUIRE(m.node("tv")->parents == Texts{"tf"});
    REQUIRE(m.node("tf")->parents == Texts{"team"});
    REQUIRE(m.node("team")->kind == "folder");
    REQUIRE(m.node("a"));  // the rest is still there

    // The user has left the shared drive: only this folder is missing.
    m.google.fail({.path_prefix = "/drive/v3/changes", .status = 404, .reason = "notFound", .count = 1});
    m.will("ui.pick_folder", R"({"space":"me1","folder":"team","name":"Team"})");
    REQUIRE(m.refused("add-folder") == "This folder is in your library already.");
    m.sync();
    REQUIRE(m.wrong == "");
}

TEST_CASE("Drive plugin: a folder that was added with a link", "[gdrive][library]") {
    FakeMpvx m;
    fill(m.google);
    m.start();
    m.connect();
    REQUIRE(m.call("source.resolve_link", R"({"url":"https://drive.google.com/drive/folders/films?usp=sharing"})") == R"({"uri":"gdrive://me1/folder/films","kind":"folder","name":"Films"})");
    REQUIRE_FALSE(m.root("gdrive://me1/folder/films"));
    m.notify("library.folders", R"({"folders":["gdrive://me1/folder/films"]})");
    REQUIRE(wait_until([&] { return m.root("gdrive://me1/folder/films").has_value(); }));
    REQUIRE(m.root("gdrive://me1/folder/films")->name == "Films");
    REQUIRE(m.root("gdrive://me1/folder/films")->folder == "films");
    m.sync();
    m.google.update_file(drive_folder("films", "Movies", "ROOT"));  // renamed on Drive
    m.sync();
    REQUIRE(wait_until([&] { return m.root("gdrive://me1/folder/films")->name == "Movies"; }));
    m.notify("library.folders", R"({"folders":[]})");
    REQUIRE(wait_until([&] { return !m.root("gdrive://me1/folder/films"); }));

    // Of an account that isn't connected.
    m.notify("library.folders", R"({"folders":["gdrive://gone/folder/x"]})");
    REQUIRE(wait_until([&] { return m.root("gdrive://gone/folder/x").has_value(); }));
    REQUIRE(m.root("gdrive://gone/folder/x")->state == "missing");
    REQUIRE(m.root("gdrive://gone/folder/x")->action->command == "sign-in");
    REQUIRE(m.wrong == "");
}

TEST_CASE("Drive plugin: an account that shows mpvx only its own files", "[gdrive][library]") {
    FakeMpvx m;
    m.options.recheck = std::chrono::hours(1);
    m.scope = "https://www.googleapis.com/auth/drive.file";
    m.google.fail({.path_prefix = "/drive/v3/files/root", .status = 404, .reason = "notFound"});
    m.start();
    m.connect();
    m.google.add_file(drive_file("saved", "Saved.mkv", "ROOT"));
    m.sync();
    REQUIRE(m.node("saved"));
    REQUIRE(m.state_of("me1") == "ready");  // so that saving works
    m.google.clear_requests();
    m.sync();
    REQUIRE(m.google.count("GET", "/drive/v3/files") == 0);  // only what has changed
    REQUIRE(m.state_of("me1") == "ready");

    // Once it may see more, everything is listed.
    m.google.add_file(drive_file("other", "Other.mkv", "ROOT"));
    m.scope = "https://www.googleapis.com/auth/drive.readonly https://www.googleapis.com/auth/drive.file";
    m.will_sign_in();
    REQUIRE(m.refused("reconnect", R"({"account":"me1"})") == "");
    m.sync();
    REQUIRE(m.node("other"));
    REQUIRE(m.node("saved")->parents == Texts{"root"});
    REQUIRE(m.wrong == "");
}

TEST_CASE("Drive plugin: Google fails in the middle of a list", "[gdrive][library]") {
    FakeMpvx m;
    m.options.recheck = std::chrono::hours(1);
    fill(m.google);
    m.start();
    m.connect();
    m.sync();
    const Texts before = m.listed();
    m.google.fail({.path_prefix = "/drive/v3/changes", .status = 500, .reason = "backendError", .count = 50});
    {
        std::lock_guard lock(m.mu);
        m.lists["me1"].syncing = true;
    }
    REQUIRE(m.call("library.sync", R"({"space":"me1","cursor":"{\"user\":\"1\"}"})") == "null");
    // mpvx ends the sync when no folder is ready, and starts another one later.
    REQUIRE(wait_until([&] { return m.state_of("me1") == "offline"; }));
    REQUIRE(m.listed() == before);
    REQUIRE(m.wrong == "");
}
