// Drive index, delta sync and DriveSource (docs/google-drive-spec.md §6.2–6.5, §12.1 "Drive tree").
#include "cloud/drive_index.hpp"
#include "cloud/drive_source.hpp"
#include "cloud/json.hpp"
#include "cloud/oauth.hpp"
#include "mpvx/library.hpp"
#include "support/cloud_test_util.hpp"
#include "support/fake_google.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <condition_variable>
#include <format>
#include <fstream>
#include <mutex>

using namespace mpvx;
using namespace mpvx::cloud;

namespace {

IndexNode folder(std::string id, std::string name, std::vector<std::string> parents) {
    IndexNode n;
    n.id = std::move(id);
    n.name = std::move(name);
    n.kind = NodeKind::Folder;
    n.mime = std::string(kFolderMime);
    n.parents = std::move(parents);
    return n;
}

IndexNode video(std::string id, std::string name, std::vector<std::string> parents, uint64_t size = 100) {
    IndexNode n;
    n.id = std::move(id);
    n.name = std::move(name);
    n.kind = NodeKind::Video;
    n.parents = std::move(parents);
    n.size = size;
    return n;
}

std::shared_ptr<DriveApi> api_for(test::FakeGoogle& g) {
    auto ep = g.endpoints();
    auto tp = std::make_shared<TokenProvider>([ep]() -> cloud::Result<std::pair<std::string, int64_t>> {
        auto t = oauth::refresh(ep, "cid", "secret", "rt-1");
        if (!t) return std::unexpected(t.error());
        return std::pair{t->access_token, t->expires_in};
    }, TokenProvider::Clock{}, 0.0);
    return std::make_shared<DriveApi>(ep, tp, 0.0);
}

std::vector<std::string> child_names(const DriveIndex& idx, std::string_view folder_id) {
    std::vector<std::string> out;
    idx.children(folder_id, [&](const IndexNode& n) {
        out.push_back(n.name);
        return true;
    });
    std::ranges::sort(out);
    return out;
}

} // namespace

TEST_CASE("Classifier and wire mapping", "[cloud][index]") {
    REQUIRE(classify("a.mkv", "application/octet-stream") == NodeKind::Video);
    REQUIRE(classify("clip", "video/mp4") == NodeKind::Video);
    REQUIRE(classify("a.en.srt", "text/plain") == NodeKind::Subtitle);
    REQUIRE(classify("cover.jpg", "image/jpeg") == NodeKind::Image);
    REQUIRE(classify("x", std::string(kFolderMime)) == NodeKind::Folder);
    REQUIRE_FALSE(classify("notes.txt", "text/plain").has_value());
    REQUIRE(parse_rfc3339_ns("1970-01-01T00:00:01.500Z") == 1'500'000'000);

    auto list = json::read<wire::FileList>(test::read_fixture("files_list.json"));
    REQUIRE(list);
    auto n = node_from_wire(list->files[0]);
    REQUIRE(n);
    REQUIRE(n->kind == NodeKind::Video);
    REQUIRE(n->size == 734003200);
    REQUIRE(n->hint->duration_sec == Catch::Approx(1440.0));
    REQUIRE(n->hint->width == 1920);
    REQUIRE(n->md5 == "d41d8cd98f00b204e9800998ecf8427e");
    REQUIRE(node_from_wire(list->files[1])->kind == NodeKind::Shortcut);
    wire::File bad;
    bad.id = "a/b";
    bad.name = "x.mkv";
    REQUIRE_FALSE(node_from_wire(bad));  // IDs outside the §3.3 charset never enter the index
}

TEST_CASE("Tree: multi-parent files, shortcuts and cycle cut", "[cloud][index]") {
    DriveIndex idx("acct", "/nonexistent/idx.json");
    idx.set_root_id("ROOT");
    idx.upsert(folder("A", "Anime", {"ROOT"}));
    idx.upsert(folder("B", "Movies", {"ROOT"}));
    idx.upsert(video("v1", "Ep01.mkv", {"A", "B"}));  // legacy multi-parent: shows under both
    IndexNode sc;
    sc.id = "s1";
    sc.name = "Link to Anime";
    sc.kind = NodeKind::Shortcut;
    sc.parents = {"B"};
    sc.target = "A";
    idx.upsert(sc);
    IndexNode loop1 = sc;
    loop1.id = "l1";
    loop1.name = "loop";
    loop1.target = "l2";
    IndexNode loop2 = loop1;
    loop2.id = "l2";
    loop2.target = "l1";
    idx.upsert(loop1);
    idx.upsert(loop2);
    idx.upsert(video("orphan", "Shared.mp4", {"SOMEONE_ELSES"}));

    REQUIRE(child_names(idx, "root") == std::vector<std::string>{"Anime", "Movies"});
    REQUIRE(child_names(idx, "A") == std::vector<std::string>{"Ep01.mkv"});
    REQUIRE(child_names(idx, "B") == std::vector<std::string>{"Ep01.mkv", "Link to Anime"});  // cycle dropped
    std::vector<std::string> shared;
    idx.shared_with_me([&](const IndexNode& n) {
        shared.push_back(n.id);
        return true;
    });
    REQUIRE(shared == std::vector<std::string>{"orphan"});
    REQUIRE(idx.path_to("v1", "ROOT")->size() == 2);
    REQUIRE_FALSE(idx.path_to("orphan", "ROOT"));

    // Re-parenting a folder moves its subtree.
    auto moved = folder("A", "Anime", {"B"});
    idx.upsert(moved);
    REQUIRE(child_names(idx, "root") == std::vector<std::string>{"Movies"});
    REQUIRE(idx.path_to("v1", "ROOT"));

    auto changes = json::read<wire::ChangeList>(test::read_fixture("changes.json"));
    REQUIRE(changes);
    idx.upsert(video("9Gone", "gone.mkv", {"A"}));
    idx.upsert(video("8Trash", "x.mp4", {"A"}));
    idx.upsert(video("1AbCvideo", "old.mkv", {"A"}));
    idx.apply_changes(*changes);
    REQUIRE_FALSE(idx.contains("9Gone"));
    REQUIRE_FALSE(idx.contains("8Trash"));
    REQUIRE(idx.node("1AbCvideo")->name == "Renamed.mkv");
    REQUIRE(idx.node("1AbCvideo")->parents == std::vector<std::string>{"3Folder"});
}

TEST_CASE("Two-query build, delta sync and cache", "[cloud][index]") {
    test::CloudTempDir tmp("index");
    test::FakeGoogle g;
    g.add_file({.id = "F1", .name = "Shows", .mime = std::string(kFolderMime), .parents = {"0ARootFolder"}});
    g.add_file({.id = "F2", .name = "Season 1", .mime = std::string(kFolderMime), .parents = {"F1"}});
    g.add_file({.id = "V1", .name = "Show.S01E01.mkv", .mime = "application/octet-stream", .parents = {"F2"}, .content = "abc", .width = 1920, .height = 1080, .duration_ms = 60'000});
    g.add_file({.id = "V2", .name = "Show.S01E01.en.srt", .mime = "text/plain", .parents = {"F2"}, .content = "s"});
    g.add_file({.id = "J1", .name = "notes.txt", .mime = "text/plain", .parents = {"F1"}, .content = "x"});
    auto api = api_for(g);
    const auto file = tmp.path / "acct.index.json";
    DriveIndex idx("acct", file);
    REQUIRE_FALSE(idx.load());
    int pages = 0;
    auto calls = idx.sync(*api, {"user"}, nullptr, [&] { ++pages; });
    REQUIRE(calls);
    REQUIRE(*calls == 4);  // startPageToken, files.get(root), folders, candidates
    REQUIRE(pages == 2);
    REQUIRE(g.count("GET", "/drive/v3/files/F") == 0);  // no per-folder calls
    REQUIRE(idx.root_id() == "0ARootFolder");
    REQUIRE(child_names(idx, "F2") == std::vector<std::string>{"Show.S01E01.en.srt", "Show.S01E01.mkv"});
    REQUIRE_FALSE(idx.contains("J1"));  // junk is filtered out

    // Idle delta: one call per corpus.
    g.clear_requests();
    REQUIRE(idx.sync(*api, {"user"}, nullptr, {}) == 1);
    REQUIRE(g.count("GET", "/drive/v3/changes") == 1);

    // Changes are applied; the token is saved with the index.
    g.update_file({.id = "V3", .name = "Show.S01E02.mkv", .mime = "video/x-matroska", .parents = {"F2"}, .content = "d"});
    g.remove_file("V1");
    REQUIRE(idx.sync(*api, {"user"}, nullptr, {}));
    REQUIRE(idx.contains("V3"));
    REQUIRE_FALSE(idx.contains("V1"));

    DriveIndex reloaded("acct", file);
    REQUIRE(reloaded.load());
    REQUIRE(reloaded.contains("V3"));
    REQUIRE(reloaded.corpora_with_tokens() == std::set<Corpus>{"user"});
    REQUIRE(reloaded.node("V3")->thumb.empty());  // thumbnail links are never cached
    DriveIndex other("someone-else", file);
    REQUIRE_FALSE(other.load());  // wrong account: full rescan
    {
        std::ofstream(file) << "{\"version\":99}";
    }
    DriveIndex bad("acct", file);
    REQUIRE_FALSE(bad.load());
}

TEST_CASE("DriveSource enumerates from the index only", "[cloud][index][source]") {
    test::FakeGoogle g;
    auto idx = std::make_shared<DriveIndex>("0123", "/nonexistent/x.json");
    idx->set_root_id("ROOT");
    idx->upsert(folder("A", "Anime", {"ROOT"}));
    idx->upsert(folder("S1", "Season 1", {"A"}));
    auto v = video("v1", "Ep01", {"S1"}, 4242);
    v.mime = "video/mp4";
    v.md5 = "md5x";
    v.hint = MediaHint{1440, 1920, 1080};
    idx->upsert(v);
    auto ctx = std::make_shared<AccountContext>();
    ctx->account = "0123";
    ctx->set_api(api_for(g));
    ctx->index = idx;
    ctx->info = [] {
        Account a;
        a.id = "0123";
        a.email = "me@example.com";
        a.state = AccountState::Connected;
        a.can_read = true;
        return std::optional<Account>(a);
    };
    DriveSource src(ctx, *parse_cloud_uri("gdrive://0123/root"));
    REQUIRE(src.display_name() == "My Drive");
    REQUIRE(src.icon() == SourceIcon::Cloud);
    REQUIRE(src.availability() == SourceAvailability::Ready);
    REQUIRE(src.tooltip() == "me@example.com");
    const std::string season = "gdrive://0123/folder/S1";
    REQUIRE(src.contains(season));
    REQUIRE_FALSE(src.contains("gdrive://9999/folder/S1"));
    REQUIRE(src.parent_folder(season) == "gdrive://0123/folder/A");
    REQUIRE(src.parent_folder("gdrive://0123/folder/A") == "gdrive://0123/root");
    auto crumbs = src.crumbs(season);
    REQUIRE(crumbs.size() == 3);
    REQUIRE(crumbs[1].name == "Anime");
    std::vector<std::string> seen;
    src.walk(src.root_uri(), 100, [&](SourceEntry& e) {
        if (e.is_file) {
            REQUIRE(e.video);  // no extension, but Drive says video/*
            src.fill_details(e);
            REQUIRE(e.size == 4242);
            REQUIRE(e.content_tag == "md5x");
            REQUIRE(e.hint->duration_sec == Catch::Approx(1440.0));
            REQUIRE(src.playback_uri(e) == "gdrive://0123/file/v1");
            REQUIRE(src.history_key(e) == "gdrive:v1");
        }
        seen.emplace_back(e.name);
        return true;
    });
    REQUIRE(seen.size() == 3);
    REQUIRE(g.requests().empty());  // enumeration never touches the network
    REQUIRE(src.serves("gdrive://0123/file/v1"));
    REQUIRE_FALSE(src.serves("gdrive://0124/file/v1"));

    DriveSource folder_root(ctx, *parse_cloud_uri("gdrive://0123/folder/A"));
    REQUIRE(folder_root.display_name() == "Anime");
    REQUIRE(folder_root.contains(season));
    REQUIRE_FALSE(folder_root.contains("gdrive://0123/root"));
}

TEST_CASE("DriveSource before the account's tokens load", "[cloud][index][source]") {
    // A saved account starts Refreshing (shown as Ready) while check_account loads its tokens on
    // the io thread; thumbnail jobs reaching the source then must not touch the missing client.
    auto idx = std::make_shared<DriveIndex>("0123", "/nonexistent/x.json");
    idx->set_root_id("ROOT");
    auto v = video("v1", "Ep01", {"ROOT"}, 4242);
    v.thumb = "https://lh3.example/thumb";
    idx->upsert(v);
    auto ctx = std::make_shared<AccountContext>();
    ctx->account = "0123";
    ctx->index = idx;
    ctx->info = [] {
        Account a;
        a.id = "0123";
        a.state = AccountState::Refreshing;
        a.can_read = true;
        return std::optional<Account>(a);
    };
    DriveSource src(ctx, *parse_cloud_uri("gdrive://0123/root"));
    REQUIRE(src.availability() == SourceAvailability::Ready);  // the sidebar doesn't flicker
    REQUIRE_FALSE(src.remote_ready());
    REQUIRE_FALSE(src.allow_frame_grab());
    REQUIRE_FALSE(src.thumbnail_bytes("gdrive://0123/file/v1"));
    REQUIRE_FALSE(src.sidecar_cover_bytes("gdrive://0123/file/v1"));
    REQUIRE(src.open_range("gdrive://0123/file/v1") == nullptr);

    test::FakeGoogle g;
    ctx->set_api(api_for(g));
    REQUIRE(src.remote_ready());
}

TEST_CASE("Library scan mixes local and Drive roots", "[cloud][index][source]") {
    test::CloudTempDir tmp("mixed");
    const auto local = tmp.path / "Videos";
    std::filesystem::create_directories(local / "Films");
    std::ofstream(local / "Films" / "Arrival.mkv") << "x";
    test::FakeGoogle g;
    auto idx = std::make_shared<DriveIndex>("0123", tmp.path / "idx.json");
    idx->set_root_id("ROOT");
    idx->upsert(folder("A", "Anime", {"ROOT"}));
    idx->upsert(video("v1", "Show.S01E02.mkv", {"A"}, 10));
    auto ctx = std::make_shared<AccountContext>();
    ctx->account = "0123";
    ctx->set_api(api_for(g));
    ctx->index = idx;
    ctx->info = [] {
        Account a;
        a.id = "0123";
        a.state = AccountState::Connected;
        a.can_read = true;
        return std::optional<Account>(a);
    };

    LibraryService svc;
    svc.set_source_factory([ctx](std::string_view uri) -> std::shared_ptr<LibrarySource> {
        return std::make_shared<DriveSource>(ctx, *parse_cloud_uri(uri));
    });
    std::mutex mu;
    std::condition_variable cv;
    std::shared_ptr<const LibraryViewSnapshot> last;
    LibraryServiceCallbacks cbs;
    cbs.on_snapshot = [&](std::shared_ptr<const LibraryViewSnapshot> s) {
        std::lock_guard lock(mu);
        last = std::move(s);
        cv.notify_all();
    };
    cbs.on_schedule_ui_flush = [&] { svc.flush_pending_updates_on_gui_thread(); };
    svc.initialize(std::move(cbs), {local.string(), "gdrive://0123/root"}, tmp.path / "state", tmp.path / "cache", false);
    std::unique_lock lock(mu);
    REQUIRE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return last && last->shelves_complete; }));
    REQUIRE(last->shelves.size() == 2);
    REQUIRE(last->arena.view(last->shelves[1].title) == "My Drive");
    REQUIRE(last->shelves[1].items.size() == 1);
    REQUIRE(last->arena.view(last->shelves[1].items[0].path) == "gdrive://0123/file/v1");
    REQUIRE(last->arena.view(last->shelves[1].items[0].title) == "Show");
    REQUIRE(last->sidebar_folders[1].icon == SourceIcon::Cloud);
    lock.unlock();
    // Watch history for Drive items is keyed by file id, without the account.
    svc.record_playback_progress("gdrive://0123/file/v1", 30, 100, true);
    REQUIRE(svc.get_watch_entry("gdrive://9999/file/v1")->position_sec == Catch::Approx(30.0));
    svc.shutdown();
}

TEST_CASE("Continue Watching finds the Drive video watched last, past the shelf previews", "[cloud][index][source][regression]") {
    // The reported bug: on a large Drive root, Home's Continue Watching (and the hero) stayed on
    // an older in-progress video that sorts early, because the row was filtered out of each
    // shelf's first 20 cards by title.
    test::CloudTempDir tmp("cw_drive");
    test::FakeGoogle g;
    auto idx = std::make_shared<DriveIndex>("0123", tmp.path / "idx.json");
    idx->set_root_id("ROOT");
    idx->upsert(folder("S", "Show", {"ROOT"}));
    for (int i = 1; i <= 30; ++i) idx->upsert(video(std::format("e{:02}", i), std::format("Show.S01E{:02}.mkv", i), {"S"}, 10));
    auto ctx = std::make_shared<AccountContext>();
    ctx->account = "0123";
    ctx->set_api(api_for(g));
    ctx->index = idx;
    ctx->info = [] {
        Account a;
        a.id = "0123";
        a.state = AccountState::Connected;
        a.can_read = true;
        return std::optional<Account>(a);
    };
    std::filesystem::create_directories(tmp.path / "state");
    std::ofstream(tmp.path / "state" / "watch-history.tsv") << "gdrive:e01\t300\t1000\t1000\t0\n"
                                                            << "gdrive:e28\t300\t1000\t2000\t0\n"
                                                            << "gdrive:gone\t300\t1000\t3000\t0\n";

    LibraryService svc;
    svc.set_source_factory([ctx](std::string_view uri) -> std::shared_ptr<LibrarySource> {
        return std::make_shared<DriveSource>(ctx, *parse_cloud_uri(uri));
    });
    std::mutex mu;
    std::condition_variable cv;
    std::shared_ptr<const LibraryViewSnapshot> last;
    LibraryServiceCallbacks cbs;
    cbs.on_snapshot = [&](std::shared_ptr<const LibraryViewSnapshot> s) {
        std::lock_guard lock(mu);
        last = std::move(s);
        cv.notify_all();
    };
    cbs.on_schedule_ui_flush = [&] { svc.flush_pending_updates_on_gui_thread(); };
    svc.initialize(std::move(cbs), {"gdrive://0123/root"}, tmp.path / "state", tmp.path / "cache", false);
    {
        std::unique_lock lock(mu);
        REQUIRE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return last && last->shelves_complete; }));
        REQUIRE(last->shelves.size() == 1);
        REQUIRE(last->shelves[0].items.size() == kShelfPreviewCap);  // e28 isn't among the previews
        REQUIRE(last->continue_watching.size() == 2);
        REQUIRE(last->arena.view(last->continue_watching[0].path) == "gdrive://0123/file/e28");
        REQUIRE(last->arena.view(last->continue_watching[1].path) == "gdrive://0123/file/e01");
    }
    svc.shutdown();
}
