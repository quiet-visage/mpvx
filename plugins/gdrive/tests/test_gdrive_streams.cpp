// Google Drive plugin: what mpvx needs to play a video, links, and choosing folders
// (docs/plugin-system-spec.md §8, §13.2).
#include "fake_mpvx.hpp"

#include <catch2/catch_test_macros.hpp>

using namespace mpvx;
using namespace mpvx::test;
using plugin::ErrorCode;

namespace {

struct World : FakeMpvx {
    World() {
        google.add_file(drive_folder("films", "Films", "ROOT"));
        FakeFile a = drive_file("a", "A.mkv", "films");
        a.thumbnail = "https://lh3.googleusercontent.com/x=s220";
        google.add_file(a);
        google.add_file(drive_file("sub", "A.en.srt", "films", "application/x-subrip"));
        google.add_file(drive_file("sub2", "B.en.srt", "films", "application/x-subrip"));
        start();
        connect();
    }
    proto::OpenSourceResult open(const std::string& id) {
        const auto r = proto::decode<proto::OpenSourceResult>(call("source.open", std::format(R"({{"uri":"gdrive://me1/file/{}"}})", id)));
        REQUIRE(r);
        return *r;
    }
    plugin::Error open_error(const std::string& uri) {
        const auto r = try_call("source.open", std::format(R"({{"uri":"{}"}})", uri));
        REQUIRE_FALSE(r);
        return r.error();
    }
    std::string renew(int status, std::string_view body = "", int attempt = 1) {
        const auto r = try_call("source.renew", std::format(R"({{"uri":"gdrive://me1/file/a","status":{},"body":"{}","attempt":{}}})", status, body, attempt));
        return r ? *r : "error: " + r.error().user_message;
    }
};

std::string reason(std::string_view r) { return std::format(R"({{\"error\":{{\"code\":403,\"message\":\"x\",\"errors\":[{{\"reason\":\"{}\"}}]}}}})", r); }

} // namespace

TEST_CASE("Drive plugin: opening a file, and a new key for it", "[gdrive][streams]") {
    World m;
    const auto r = m.open("a");
    REQUIRE(r.name == "A.mkv");
    REQUIRE(r.size == 10);
    REQUIRE(r.http->url == m.google.endpoints().api + "/files/a?alt=media&supportsAllDrives=true");
    const std::string key = r.http->headers->at("Authorization");
    REQUIRE(key.starts_with("Bearer at-"));
    REQUIRE(*r.http->expires_in_s > 60);

    REQUIRE(m.renew(0).contains(key));                       // still good
    REQUIRE_FALSE(m.renew(401).contains(key));               // the server didn't want it
    REQUIRE(m.renew(429, "", 3) == R"({"retry_after_ms":4000})");
    REQUIRE(m.renew(403, reason("userRateLimitExceeded")) == R"({"retry_after_ms":1000})");
    REQUIRE(m.renew(403, reason("downloadQuotaExceeded")).starts_with("error: "));
    REQUIRE(m.renew(404) == "error: This file is no longer available to me@example.com.");

    REQUIRE(m.open_error("gdrive://me1/file/none").user_message == "This file is no longer available to me@example.com.");
    REQUIRE(m.open_error("gdrive://me1/folder/films").code == ErrorCode::InvalidParams);
    const auto other = m.open_error("gdrive://who/file/a");
    REQUIRE(other.user_message == "Connect this Google account to play the video.");
    REQUIRE(other.action->command == "sign-in");

    // A new key that isn't good either: it's the account.
    REQUIRE(m.renew(401).contains("Bearer"));
    REQUIRE(m.renew(429, "", 2).contains("retry_after_ms"));
    REQUIRE(m.renew(401, "", 3).starts_with("error: me@example.com needs to sign in again."));
    REQUIRE(wait_until([&] { return m.state_of("me1") == "needs_sign_in"; }));
    REQUIRE(m.open_error("gdrive://me1/file/a").action->command == "reconnect");
    REQUIRE(m.wrong == "");
}

TEST_CASE("Drive plugin: what isn't the end of a sign-in", "[gdrive][streams]") {
    World m;
    const std::string key = m.open("a").http->headers->at("Authorization");
    // The first attempt got no new key, for example because the connection was lost for a moment.
    const std::string next = m.renew(401, "", 2);
    REQUIRE(next.contains("Bearer"));
    REQUIRE_FALSE(next.contains(key));
    REQUIRE(m.state_of("me1") == "ready");

    // The plugin has started again while the video plays, and hasn't read the password yet.
    m.stop();
    m.start();
    REQUIRE(m.renew(401).contains("Bearer"));
    REQUIRE(wait_until([&] { return m.state_of("me1") == "ready"; }));
    REQUIRE(m.wrong == "");
}

TEST_CASE("Drive plugin: a file that Google has flagged plays after a click", "[gdrive][streams]") {
    World m;
    const auto r = m.try_call("source.renew", std::format(R"({{"uri":"gdrive://me1/file/a","status":403,"body":"{}","attempt":1}})", reason("cannotDownloadAbusiveFile")));
    REQUIRE_FALSE(r);
    REQUIRE(r.error().action->label == "Play anyway");
    REQUIRE(r.error().action->args == R"({"file":"a"})");
    REQUIRE(m.refused(r.error().action->command, r.error().action->args) == "");
    REQUIRE(m.open("a").http->url.ends_with("&acknowledgeAbuse=true"));
    REQUIRE_FALSE(m.open("sub").http->url.contains("acknowledgeAbuse"));
}

TEST_CASE("Drive plugin: previews and subtitles", "[gdrive][streams]") {
    World m;
    const std::string preview = m.call("source.thumbnail", R"({"uri":"gdrive://me1/file/a","max_dim":640})");
    REQUIRE(preview.contains(R"("url":"https://lh3.googleusercontent.com/x=s640")"));
    REQUIRE(preview.contains("Bearer at-"));
    REQUIRE(m.call("source.thumbnail", R"({"uri":"gdrive://me1/file/sub","max_dim":640})") == "{}");
    REQUIRE(m.call("source.thumbnail", R"({"uri":"gdrive://me1/file/none","max_dim":640})") == "{}");
    m.google.clear_requests();
    REQUIRE(m.call("source.thumbnail", R"({"uri":"gdrive://me1/file/a","max_dim":320})").contains("=s320"));
    REQUIRE(m.google.requests().empty());  // known already
    REQUIRE(m.call("source.sidecars", R"({"uri":"gdrive://me1/file/a"})") == R"({"files":[{"uri":"gdrive://me1/file/sub","name":"A.en.srt","kind":"subtitle"}]})");
}

TEST_CASE("Drive plugin: links", "[gdrive][streams]") {
    World m;
    REQUIRE(m.call("source.resolve_link", R"({"url":"https://drive.google.com/file/d/a/view"})") == R"({"uri":"gdrive://me1/file/a","kind":"file","name":"A.mkv"})");
    REQUIRE(m.call("source.resolve_link", R"({"url":"https://drive.google.com/open?id=films"})").contains(R"("uri":"gdrive://me1/folder/films","kind":"folder")"));
    // My Drive has an ID as well, but no entry of the list is in a folder with that ID.
    m.google.add_file(drive_folder("ROOT", "My Drive", ""));
    REQUIRE(m.call("source.resolve_link", R"({"url":"https://drive.google.com/drive/folders/ROOT"})") == R"({"uri":"gdrive://me1/root","kind":"folder","name":"My Drive"})");
    REQUIRE(m.try_call("source.resolve_link", R"({"url":"https://drive.google.com/file/d/none/view"})").error().user_message == "None of your connected accounts can open this file.");
    REQUIRE_FALSE(m.try_call("source.resolve_link", R"({"url":"https://drive.google.com/about"})"));

    const auto shown = [&](const std::string& context) { return *m.run("open-in-drive", "{}", context); };
    REQUIRE(shown(R"("uri":"gdrive://me1/file/a")") == R"({"open_url":"https://drive.google.com/file/d/a/view"})");
    REQUIRE(shown(R"("uri":"gdrive://me1/folder/films")") == R"({"open_url":"https://drive.google.com/drive/folders/films"})");
    REQUIRE(shown(R"("folder":"gdrive://me1/root")") == R"({"open_url":"https://drive.google.com/drive/my-drive"})");
    REQUIRE(m.refused("open-in-drive", "{}", R"("uri":"/home/me/a.mkv")") == "This video isn't on Google Drive.");
}

TEST_CASE("Drive plugin: choosing a folder to save to", "[gdrive][streams]") {
    World m;
    const auto entries = [&](const std::string& params) {
        const auto r = proto::decode<proto::BrowseResult>(m.call("source.browse", params));
        REQUIRE(r);
        std::vector<std::string> out;
        for (const auto& e : r->entries) out.push_back(e.name + (e.selectable ? "" : " -") + "|" + e.folder);
        out.emplace_back(r->can_create ? "can create" : "");
        return out;
    };
    using Entries = std::vector<std::string>;
    REQUIRE(entries(R"({"purpose":"save"})") == Entries{"mpvx|mpvx-folder", "My Drive -|root", ""});
    REQUIRE(entries(R"({"purpose":"library"})") == Entries{"My Drive|root", "Shared with me|shared-with-me", ""});
    const std::string own = m.folders().at(0).substr(m.folders().at(0).rfind('/') + 1);
    REQUIRE(entries(R"({"space":"me1","folder":"root","purpose":"save"})") == Entries{"Films -|films", "mpvx|" + own, "can create"});
    REQUIRE(entries(R"({"space":"me1","folder":"films","purpose":"library"})") == Entries{""});

    const std::string made = m.call("source.create_folder", R"({"space":"me1","folder":"root","name":"New"})");
    REQUIRE(made.contains(R"("name":"New","selectable":true)"));
    REQUIRE(entries(R"({"space":"me1","folder":"root","purpose":"save"})").size() == 4);
    REQUIRE_FALSE(m.try_call("source.create_folder", R"({"space":"me1","folder":"root","name":""})"));

    m.will("ui.pick_folder", R"({"space":"me1","folder":"mpvx-folder","name":"mpvx"})");
    REQUIRE(m.refused("set-target") == "");
    REQUIRE(wait_until([&] { return m.row("Default folder for saved videos") && m.row("Default folder for saved videos")->detail == "mpvx · me@example.com"; }));
}

TEST_CASE("Drive plugin: messages that it can't use", "[gdrive][streams]") {
    World m;
    REQUIRE(m.try_call("nonsense", "{}").error().code == ErrorCode::MethodNotFound);
    REQUIRE(m.try_call("source.open", "[]").error().code == ErrorCode::InvalidParams);
    REQUIRE(m.run("nonsense").error().code == ErrorCode::InvalidParams);
    REQUIRE(m.call("ping", "{}") == "null");
}
