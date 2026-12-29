#include "mpvx/queue.hpp"

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

namespace {

std::vector<mpvx::QueueItem> items(int n, const std::string& prefix = "/v/ep") {
    std::vector<mpvx::QueueItem> out;
    for (int i = 1; i <= n; ++i) out.push_back({prefix + std::to_string(i) + ".mkv", "Episode " + std::to_string(i)});
    return out;
}

mpvx::QueueSource folder() { return {mpvx::QueueSourceKind::Folder, "/v", "v"}; }

} // namespace

TEST_CASE("A queue built with a middle start reaches earlier and later items", "[queue]") {
    mpvx::PlaybackQueue q;
    q.replace(folder(), items(5), 2);
    REQUIRE(q.size() == 5);
    REQUIRE(q.position() == 2);
    REQUIRE(q.current()->path == "/v/ep3.mkv");
    REQUIRE(q.peek_prev()->path == "/v/ep2.mkv");
    REQUIRE(q.peek_next(false)->path == "/v/ep4.mkv");

    REQUIRE(q.back()->path == "/v/ep2.mkv");
    REQUIRE(q.back()->path == "/v/ep1.mkv");
    // At the first entry Previous has nowhere to go: the caller restarts the video (§3.2).
    REQUIRE(q.peek_prev() == nullptr);
    REQUIRE(q.back() == nullptr);
    REQUIRE(q.position() == 0);
}

TEST_CASE("Next stops at the end unless the queue loops", "[queue]") {
    mpvx::PlaybackQueue q;
    q.replace(folder(), items(3), 2);
    REQUIRE(q.peek_next(false) == nullptr);
    REQUIRE(q.advance(false) == nullptr);
    REQUIRE(q.position() == 2);

    REQUIRE(q.peek_next(true)->path == "/v/ep1.mkv");
    REQUIRE(q.advance(true)->path == "/v/ep1.mkv");
    REQUIRE(q.position() == 0);
    // Loop queue never makes Previous wrap backwards.
    REQUIRE(q.peek_prev() == nullptr);
}

TEST_CASE("A queue of one wraps to itself with Loop queue", "[queue]") {
    mpvx::PlaybackQueue q;
    q.replace({mpvx::QueueSourceKind::LoneFile, "", ""}, items(1), 0);
    REQUIRE(q.peek_next(false) == nullptr);
    REQUIRE(q.peek_next(true) == q.current());
}

TEST_CASE("Empty queues and out-of-range starts are safe", "[queue]") {
    mpvx::PlaybackQueue q;
    REQUIRE(q.current() == nullptr);
    REQUIRE(q.advance(true) == nullptr);
    REQUIRE(q.back() == nullptr);
    q.replace(folder(), items(3), 99);
    REQUIRE(q.position() == 2);
    q.replace(folder(), {}, 0);
    REQUIRE(q.empty());
    REQUIRE(q.current() == nullptr);
    REQUIRE(q.peek_next(true) == nullptr);
}

TEST_CASE("Every replace bumps the generation", "[queue]") {
    mpvx::PlaybackQueue q;
    const auto g1 = q.replace(folder(), items(2), 0);
    const auto g2 = q.replace(folder(), items(2), 0);
    REQUIRE(g2 > g1);
    REQUIRE(q.generation() == g2);
    q.clear();
    REQUIRE(q.generation() > g2);
}

TEST_CASE("resolve() swaps a provisional queue for the full list at the current video", "[queue][resolve]") {
    mpvx::PlaybackQueue q;
    const auto gen = q.replace(folder(), {{"/v/ep3.mkv", "Episode 3"}}, 0, /*provisional=*/true);
    REQUIRE(q.provisional());
    REQUIRE(q.peek_next(false) == nullptr);
    REQUIRE(q.resolve(gen, items(5)));
    REQUIRE_FALSE(q.provisional());
    REQUIRE(q.size() == 5);
    REQUIRE(q.position() == 2);
    REQUIRE(q.peek_next(false)->path == "/v/ep4.mkv");
    // Once resolved, a second list for the same generation is ignored.
    REQUIRE_FALSE(q.resolve(gen, items(2)));
    REQUIRE(q.size() == 5);
}

TEST_CASE("resolve() is ignored after a replace or when the current video is missing", "[queue][resolve]") {
    mpvx::PlaybackQueue q;
    const auto old_gen = q.replace(folder(), {{"/v/ep3.mkv", "Episode 3"}}, 0, true);
    q.replace(folder(), {{"/w/other.mkv", "Other"}}, 0, true);
    REQUIRE_FALSE(q.resolve(old_gen, items(5)));  // the user played something else meanwhile
    REQUIRE(q.size() == 1);
    REQUIRE(q.current()->path == "/w/other.mkv");

    const auto gen = q.generation();
    REQUIRE_FALSE(q.resolve(gen, items(5)));  // renamed meanwhile: the queue stays at one
    REQUIRE(q.size() == 1);
    REQUIRE(q.provisional());

    // A non-provisional queue never takes a resolved list.
    const auto full = q.replace(folder(), items(2), 0);
    REQUIRE_FALSE(q.resolve(full, items(5)));
    REQUIRE(q.size() == 2);
}

TEST_CASE("keep_current() leaves one entry, and ends a provisional queue", "[queue][resolve]") {
    mpvx::PlaybackQueue q;
    q.keep_current();
    REQUIRE(q.empty());
    q.replace(folder(), items(5), 2);
    q.keep_current();
    REQUIRE(q.size() == 1);
    REQUIRE(q.position() == 0);
    REQUIRE(q.current()->path == "/v/ep3.mkv");

    const auto gen = q.replace(folder(), {{"/v/ep3.mkv", "Episode 3"}}, 0, true);
    q.keep_current();
    REQUIRE_FALSE(q.provisional());
    REQUIRE_FALSE(q.resolve(gen, items(5)));
    REQUIRE(q.size() == 1);
}

TEST_CASE("Guardrail: a huge list is cut to a window around the start", "[queue][limits]") {
    std::vector<mpvx::QueueItem> big;
    big.reserve(mpvx::kMaxQueueItems + 5000);
    for (std::size_t i = 0; i < mpvx::kMaxQueueItems + 5000; ++i) big.push_back({"/v/" + std::to_string(i), ""});
    mpvx::PlaybackQueue q;
    q.replace(folder(), big, 12000);
    REQUIRE(q.size() == mpvx::kMaxQueueItems);
    REQUIRE(q.current()->path == "/v/12000");

    q.replace(folder(), big, 3);  // near the start: the window starts at 0
    REQUIRE(q.size() == mpvx::kMaxQueueItems);
    REQUIRE(q.position() == 3);
    REQUIRE(q.items().front().path == "/v/0");

    q.replace(folder(), big, big.size() - 1);  // near the end: the window ends at the end
    REQUIRE(q.size() == mpvx::kMaxQueueItems);
    REQUIRE(q.current()->path == big.back().path);
    REQUIRE(q.peek_next(false) == nullptr);
}

TEST_CASE("Queue titles name the episode when the card title is the show", "[queue]") {
    REQUIRE(mpvx::video_display_title("Frieren", "S01E06") == "Frieren · S01E06");
    REQUIRE(mpvx::video_display_title("Lecture 3", "") == "Lecture 3");
    REQUIRE(mpvx::video_display_title("", "S01E06") == "S01E06");
    REQUIRE(mpvx::video_display_title("Show S01E06", "S01E06") == "Show S01E06");  // no repeat
}

TEST_CASE("resolve() can replace the provisional source", "[queue][resolve]") {
    mpvx::PlaybackQueue q;
    const auto gen = q.replace({mpvx::QueueSourceKind::Folder, "", ""}, {{"/v/ep2.mkv", ""}}, 0, true);
    REQUIRE(q.resolve(gen, items(3), mpvx::QueueSource{mpvx::QueueSourceKind::Folder, "/v", "Anime"}));
    REQUIRE(q.source().name == "Anime");
    REQUIRE(q.position() == 1);
}

// ------------------------------------------------------------------ editing (Up Next, §3.9)

TEST_CASE("Jumping makes an entry current without touching the rest", "[queue][edit]") {
    mpvx::PlaybackQueue q;
    q.replace(folder(), items(5), 1);
    REQUIRE(q.jump_to(3));
    REQUIRE(q.current()->path == "/v/ep4.mkv");
    REQUIRE(q.size() == 5);
    REQUIRE(q.peek_prev()->path == "/v/ep3.mkv");
    REQUIRE_FALSE(q.jump_to(5));
    REQUIRE(q.position() == 3);
}

TEST_CASE("Play next inserts after the current entry; Add to queue appends", "[queue][edit]") {
    mpvx::PlaybackQueue q;
    q.replace(folder(), items(3), 0);
    REQUIRE(q.insert_next({"/x/next.mkv", "Next"}));
    REQUIRE(q.append({"/x/last.mkv", "Last"}));
    REQUIRE(q.position() == 0);
    std::vector<std::string> paths;
    for (const auto& i : q.items()) paths.push_back(i.path);
    REQUIRE(paths == std::vector<std::string>{"/v/ep1.mkv", "/x/next.mkv", "/v/ep2.mkv", "/v/ep3.mkv", "/x/last.mkv"});
    REQUIRE(q.peek_next(false)->path == "/x/next.mkv");
    // Duplicates are allowed.
    REQUIRE(q.append({"/v/ep1.mkv", "Episode 1"}));
    REQUIRE(q.size() == 6);
    // An empty queue: the inserted item becomes current.
    mpvx::PlaybackQueue empty;
    REQUIRE(empty.insert_next({"/a.mkv", "A"}));
    REQUIRE(empty.current()->path == "/a.mkv");
}

TEST_CASE("Removing keeps the current entry; never removes it", "[queue][edit]") {
    mpvx::PlaybackQueue q;
    q.replace(folder(), items(5), 2);
    REQUIRE_FALSE(q.remove_at(2));          // the current entry
    REQUIRE(q.remove_at(0));                // earlier: the position shifts down
    REQUIRE(q.position() == 1);
    REQUIRE(q.current()->path == "/v/ep3.mkv");
    REQUIRE(q.remove_at(3));                // later: the position stays
    REQUIRE(q.current()->path == "/v/ep3.mkv");
    REQUIRE(q.size() == 3);
    REQUIRE_FALSE(q.remove_at(99));
}

TEST_CASE("Editing a provisional queue cancels its pending folder list", "[queue][edit][resolve]") {
    mpvx::PlaybackQueue q;
    const auto gen = q.replace(folder(), {{"/v/ep2.mkv", ""}}, 0, /*provisional=*/true);
    REQUIRE(q.append({"/x/mine.mkv", "Mine"}));
    REQUIRE_FALSE(q.provisional());
    REQUIRE_FALSE(q.resolve(gen, items(5)));  // the user's queue is kept, not merged
    REQUIRE(q.size() == 2);
}

TEST_CASE("Guardrail: the queue refuses inserts beyond its limit", "[queue][edit][limits]") {
    std::vector<mpvx::QueueItem> full(mpvx::kMaxQueueItems, mpvx::QueueItem{"/v/x", ""});
    mpvx::PlaybackQueue q;
    q.replace(folder(), full, 0);
    REQUIRE_FALSE(q.append({"/v/y", ""}));
    REQUIRE_FALSE(q.insert_next({"/v/y", ""}));
    REQUIRE(q.size() == mpvx::kMaxQueueItems);
}
