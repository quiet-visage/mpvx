// Playlist files and the store (docs/playlists-queue-spec.md §5.1–§5.2, §7.2, §8).
#include "mpvx/playlists.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;

struct TempDir {
    fs::path path;
    explicit TempDir(std::string_view name) {
        const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() / std::format("mpvx_test_{}_{}", name, unique);
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

// A deterministic clock: every call advances 1 ms.
struct FakeClock {
    std::shared_ptr<std::atomic<int64_t>> t = std::make_shared<std::atomic<int64_t>>(1'795'400'000'000);
    std::function<int64_t()> fn() {
        return [t = t] { return t->fetch_add(1); };
    }
};

mpvx::PlaylistStore::Options opts(const fs::path& dir, FakeClock& clock) {
    return mpvx::PlaylistStore::Options{dir, {}, std::chrono::milliseconds(20), clock.fn()};
}

mpvx::PlaylistEntry video(std::string name, double dur = 1420.5) {
    mpvx::PlaylistEntry e;
    e.key = "/v/" + name;
    e.path = "/v/" + name;
    e.title = name;
    e.duration_sec = dur;
    e.size = 734003200;
    return e;
}

std::string read_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

void write_file(const fs::path& p, std::string_view data) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
}

const std::string kId = "3f2a000000000000000000000000beef";
const std::string kEntry = "9c1e0000000000000000000000000001";

} // namespace

TEST_CASE("Playlist TSV round-trips, escaping tabs and newlines", "[playlists][format]") {
    mpvx::Playlist p;
    p.id = kId;
    p.name = "Anime\\rewatch";
    p.created_at = 1795400000000;
    p.changed_at = 1795486400000;
    mpvx::PlaylistEntry e = video("ep\t01\nfinal.mkv");
    e.id = kEntry;
    e.key = "gdrive:1AbC";
    e.path = "gdrive://acct/file/1AbC";
    e.added_at = 1795400000000;
    p.entries.push_back(e);
    p.extra_lines.push_back("order\t9c1e0000000000000000000000000001\t0.5\t1795400000001");

    const std::string text = mpvx::serialize_playlist(p);
    REQUIRE(text.starts_with("mpvx-playlist\t1\n"));
    auto back = mpvx::parse_playlist(text);
    REQUIRE(back.has_value());
    REQUIRE(*back == p);
    // Unknown line types survive a rewrite unchanged (§5.2, R13).
    REQUIRE(mpvx::serialize_playlist(*back) == text);
}

TEST_CASE("Malformed playlists are rejected, never crash", "[playlists][format][limits]") {
    const std::string head = "mpvx-playlist\t1\nid\t" + kId + "\nname\tX\n";
    const std::string ok_entry = "entry\t" + kEntry + "\t1\t/v/a\t/v/a\tA\t1.5\t10\n";
    REQUIRE(mpvx::parse_playlist(head + ok_entry).has_value());

    const std::vector<std::string> bad = {
        "",
        "not a playlist\n",
        "mpvx-playlist\t0\n",
        "mpvx-playlist\t1\nname\tX\n",                                  // no id
        "mpvx-playlist\t1\nid\t" + kId + "\n",                         // no name
        "mpvx-playlist\t1\nid\tNOTHEX\nname\tX\n",                     // id shape
        head + "entry\t" + kEntry + "\t1\t/v/a\t/v/a\tA\t1.5\n",        // short entry
        head + "entry\tzz\t1\t/v/a\t/v/a\tA\t1.5\t10\n",                // entry id shape
        head + ok_entry + ok_entry,                                     // duplicate entry id
        head + "entry\t" + kEntry + "\t1\t\t/v/a\tA\t1.5\t10\n",        // no media key
        head + "entry\t" + kEntry + "\t1\t/v/a\t/v/a\tA\tnan\t10\n",    // not finite
        head + "entry\t" + kEntry + "\t1\t/v/a\t/v/a\tA\t-1\t10\n",     // negative duration
        head + "entry\t" + kEntry + "\t-5\t/v/a\t/v/a\tA\t1\t10\n",     // negative time
        head + "entry\t" + kEntry + "\t1\t/v/a\t/v/\x01\tA\t1\t10\n",  // control character
        "mpvx-playlist\t1\nid\t" + kId + "\nname\t   \n",              // blank name
        head + "created\tsoon\n",
    };
    for (const auto& text : bad) {
        INFO(text);
        REQUIRE_FALSE(mpvx::parse_playlist(text).has_value());
    }
}

TEST_CASE("Guardrails: size, entry count, name and field limits", "[playlists][limits]") {
    REQUIRE_FALSE(mpvx::parse_playlist(std::string(mpvx::kMaxPlaylistFileBytes + 1, 'x')).has_value());

    std::string many = "mpvx-playlist\t1\nid\t" + kId + "\nname\tX\n";
    for (std::size_t i = 0; i <= mpvx::kMaxPlaylistEntries; ++i) {
        many += std::format("entry\t{:032x}\t1\t/v/a\t/v/a\tA\t1\t1\n", i + 1);
    }
    REQUIRE(many.size() < mpvx::kMaxPlaylistFileBytes);
    REQUIRE_FALSE(mpvx::parse_playlist(many).has_value());

    REQUIRE(mpvx::normalize_playlist_name("  Lectures  ") == "Lectures");
    REQUIRE_FALSE(mpvx::normalize_playlist_name("").has_value());
    REQUIRE_FALSE(mpvx::normalize_playlist_name("a\tb").has_value());
    REQUIRE(mpvx::normalize_playlist_name(std::string(mpvx::kMaxPlaylistNameChars, 'a')).has_value());
    REQUIRE_FALSE(mpvx::normalize_playlist_name(std::string(mpvx::kMaxPlaylistNameChars + 1, 'a')).has_value());
    // Characters, not bytes: 200 two-byte characters are fine.
    std::string umlauts;
    for (std::size_t i = 0; i < mpvx::kMaxPlaylistNameChars; ++i) umlauts += "\xC3\xA4";
    REQUIRE(mpvx::normalize_playlist_name(umlauts).has_value());

    const std::string long_title(mpvx::kMaxPlaylistFieldBytes + 1, 't');
    REQUIRE_FALSE(mpvx::parse_playlist("mpvx-playlist\t1\nid\t" + kId + "\nname\tX\nentry\t" + kEntry +
                                       "\t1\t/v/a\t/v/a\t" + long_title + "\t1\t1\n")
                      .has_value());
}

TEST_CASE("The store orders playlists by entry changes; renames don't count", "[playlists][store]") {
    TempDir dir("playlists_order");
    FakeClock clock;
    mpvx::PlaylistStore store(opts(dir.path, clock));
    const auto a = *store.create("Anime rewatch");
    const auto b = *store.create("Lectures");
    REQUIRE(store.list_by_changed().front().id == b);

    REQUIRE(store.add(a, video("ep1.mkv")));
    REQUIRE(store.last_active() == a);
    REQUIRE(store.rename(b, "Lectures 2024"));
    REQUIRE(store.last_active() == a);  // §1.3 #6
    REQUIRE(store.get(b)->name == "Lectures 2024");

    const auto e = *store.add(b, video("talk.mkv"));
    REQUIRE(store.last_active() == b);
    REQUIRE(store.move_entry(a, store.get(a)->entries[0].id, 0));  // a no-op move doesn't count
    REQUIRE(store.last_active() == b);
    REQUIRE(store.add(a, video("ep2.mkv")));
    REQUIRE(store.move_entry(a, store.get(a)->entries[1].id, 0));
    REQUIRE(store.get(a)->entries[0].title == "ep2.mkv");
    REQUIRE(store.last_active() == a);
    REQUIRE(store.remove_entry(b, e));
    REQUIRE(store.last_active() == b);
}

TEST_CASE("Duplicates keep distinct entry ids and Undo removes exactly one", "[playlists][store]") {
    TempDir dir("playlists_dupes");
    FakeClock clock;
    mpvx::PlaylistStore store(opts(dir.path, clock));
    const auto id = *store.create("Watch later");
    const auto first = *store.add(id, video("ep6.mkv"));
    const auto again = *store.add(id, video("ep6.mkv"));
    REQUIRE(first != again);
    REQUIRE(store.containing("/v/ep6.mkv") == std::vector<std::string>{id});
    REQUIRE(store.remove_entry(id, again));  // the toast's Undo
    REQUIRE(store.get(id)->entries.size() == 1);
    REQUIRE(store.get(id)->entries[0].id == first);

    // Undo of Remove puts the entry back where it was.
    auto removed = store.get(id)->entries[0];
    REQUIRE(store.add(id, video("ep7.mkv")));
    REQUIRE(store.remove_entry(id, removed.id));
    REQUIRE(store.restore_entry(id, removed, 0));
    REQUIRE(store.get(id)->entries[0].id == removed.id);
}

TEST_CASE("R14: Destroying the store right after an add leaves the entry on disk", "[playlists][store][regression][R14]") {
    TempDir dir("playlists_flush");
    FakeClock clock;
    std::string id;
    {
        auto o = opts(dir.path, clock);
        o.coalesce = std::chrono::hours(1);  // the writer would never get to it
        mpvx::PlaylistStore store(o);
        id = *store.create("Anime");
        REQUIRE(store.add(id, video("ep1.mkv")));
    }
    mpvx::PlaylistStore reopened(opts(dir.path, clock));
    REQUIRE(reopened.get(id).has_value());
    REQUIRE(reopened.get(id)->entries.size() == 1);
}

TEST_CASE("Writes are coalesced and atomic", "[playlists][store]") {
    TempDir dir("playlists_write");
    FakeClock clock;
    mpvx::PlaylistStore store(opts(dir.path, clock));
    const auto id = *store.create("Anime");
    for (int i = 0; i < 20; ++i) REQUIRE(store.add(id, video(std::format("ep{}.mkv", i))));
    const auto file = dir.path / (id + ".tsv");
    for (int i = 0; i < 200 && !fs::exists(file); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    store.flush();
    auto parsed = mpvx::parse_playlist(read_file(file));
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->entries.size() == 20);
    REQUIRE_FALSE(fs::exists(dir.path / (id + ".tsv.tmp")));
}

TEST_CASE("Broken files are quarantined, never deleted", "[playlists][store][limits]") {
    TempDir dir("playlists_broken");
    write_file(dir.path / (kId + ".tsv"), "garbage\n");
    // Content id that doesn't match the file name is broken too.
    const std::string other = "00000000000000000000000000000abc";
    write_file(dir.path / (other + ".tsv"), "mpvx-playlist\t1\nid\t" + kId + "\nname\tX\n");
    FakeClock clock;
    mpvx::PlaylistStore store(opts(dir.path, clock));
    REQUIRE(store.list_by_changed().empty());
    REQUIRE(store.broken_files().size() == 2);
    REQUIRE(fs::exists(dir.path / (kId + ".tsv.broken")));
    REQUIRE(read_file(dir.path / (kId + ".tsv.broken")) == "garbage\n");
}

TEST_CASE("A newer format version loads read-only and is never rewritten", "[playlists][store]") {
    TempDir dir("playlists_v2");
    const std::string text = "mpvx-playlist\t2\nid\t" + kId + "\nname\tFrom the future\nrenamed_at\t5\n";
    write_file(dir.path / (kId + ".tsv"), text);
    FakeClock clock;
    {
        mpvx::PlaylistStore store(opts(dir.path, clock));
        REQUIRE(store.read_only(kId));
        REQUIRE(store.list_by_changed().front().read_only);
        REQUIRE_FALSE(store.add(kId, video("x.mkv")).has_value());
        REQUIRE_FALSE(store.rename(kId, "Mine now"));
        REQUIRE_FALSE(store.last_active().has_value());  // never the Quick add target
    }
    REQUIRE(read_file(dir.path / (kId + ".tsv")) == text);
}

TEST_CASE("Delete moves to .trash and Undo restores, even before the first write", "[playlists][store]") {
    TempDir dir("playlists_trash");
    FakeClock clock;
    auto o = opts(dir.path, clock);
    o.coalesce = std::chrono::hours(1);
    mpvx::PlaylistStore store(o);
    const auto id = *store.create("Anime");
    REQUIRE(store.add(id, video("ep1.mkv")));
    REQUIRE(store.remove(id));
    REQUIRE_FALSE(store.get(id).has_value());
    REQUIRE(fs::exists(dir.path / ".trash" / (id + ".tsv")));
    REQUIRE_FALSE(fs::exists(dir.path / (id + ".tsv")));
    REQUIRE(store.restore(id));
    REQUIRE(store.get(id)->entries.size() == 1);
    REQUIRE(fs::exists(dir.path / (id + ".tsv")));
    REQUIRE_FALSE(fs::exists(dir.path / ".trash" / (id + ".tsv")));
}

TEST_CASE("Invalid names and entries change nothing", "[playlists][store][limits]") {
    TempDir dir("playlists_invalid");
    FakeClock clock;
    int changes = 0;
    mpvx::PlaylistStore store(opts(dir.path, clock));
    store.set_on_changed([&] { ++changes; });
    REQUIRE_FALSE(store.create("   ").has_value());
    REQUIRE_FALSE(store.create(std::string(300, 'n')).has_value());
    const auto id = *store.create("Ok");
    REQUIRE(changes == 1);
    mpvx::PlaylistEntry bad = video("x.mkv");
    bad.path = std::string("/v/\0x", 5);
    REQUIRE_FALSE(store.add(id, bad).has_value());
    bad = video("x.mkv");
    bad.key.clear();
    REQUIRE_FALSE(store.add(id, bad).has_value());
    REQUIRE_FALSE(store.add("00000000000000000000000000000000", video("x.mkv")).has_value());
    REQUIRE(changes == 1);
    REQUIRE(store.add_all(id, {video("a.mkv"), bad, video("b.mkv")}) == 2);
    REQUIRE(store.get(id)->entries.size() == 2);
}

TEST_CASE("on_changed is delivered through the post function", "[playlists][store]") {
    TempDir dir("playlists_post");
    FakeClock clock;
    std::vector<std::function<void()>> posted;
    auto o = opts(dir.path, clock);
    o.post = [&](std::function<void()> fn) { posted.push_back(std::move(fn)); };
    mpvx::PlaylistStore store(o);
    int changes = 0;
    store.set_on_changed([&] { ++changes; });
    REQUIRE(store.create("A"));
    REQUIRE(changes == 0);
    REQUIRE(posted.size() == 1);
    posted[0]();
    REQUIRE(changes == 1);
}

TEST_CASE("Last-active order is total even when changes share a millisecond", "[playlists][store]") {
    TempDir dir("playlists_same_ms");
    mpvx::PlaylistStore store(mpvx::PlaylistStore::Options{dir.path, {}, std::chrono::milliseconds(20),
                                                           [] { return int64_t{1'795'400'000'000}; }});
    std::vector<std::string> ids;
    for (int i = 0; i < 20; ++i) ids.push_back(*store.create(std::format("P{}", i)));
    REQUIRE(store.last_active() == ids.back());  // newest, never a random pick among ties
    REQUIRE(store.add(ids.front(), video("x.mkv")));
    REQUIRE(store.last_active() == ids.front());
}

TEST_CASE("A playlist whose trash copy can't be written is not deleted", "[playlists][store][regression]") {
    TempDir dir("playlists_trash_fail");
    FakeClock clock;
    mpvx::PlaylistStore store(opts(dir.path, clock));
    const auto id = *store.create("Anime");
    REQUIRE(store.add(id, video("ep1.mkv")));
    // A non-empty directory where the trash file goes makes the write fail.
    fs::create_directories(dir.path / ".trash" / (id + ".tsv") / "x");
    REQUIRE_FALSE(store.remove(id));
    REQUIRE(store.get(id).has_value());
    REQUIRE(store.get(id)->entries.size() == 1);
    store.flush();
    REQUIRE(fs::exists(dir.path / (id + ".tsv")));
}

TEST_CASE("A restore whose file can't be written yet is written later", "[playlists][store][regression]") {
    TempDir dir("playlists_restore_fail");
    FakeClock clock;
    auto o = opts(dir.path, clock);
    o.coalesce = std::chrono::hours(1);
    mpvx::PlaylistStore store(o);
    const auto id = *store.create("Anime");
    REQUIRE(store.add(id, video("ep1.mkv")));
    REQUIRE(store.remove(id));
    const auto file = dir.path / (id + ".tsv");
    fs::create_directories(file / "x");
    REQUIRE(store.restore(id));
    REQUIRE(store.get(id).has_value());
    fs::remove_all(file);
    store.flush();
    REQUIRE(fs::is_regular_file(file));
    REQUIRE(read_file(file).find("ep1.mkv") != std::string::npos);
}
