// The library mirror (docs/plugin-system-spec.md §9, §19.1 "Library mirror").
#include "plugin/remote_index.hpp"
#include "support/test_util.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <random>
#include <string>
#include <string_view>
#include <vector>

using namespace mpvx::plugin;
using namespace mpvx::test;
namespace fs = std::filesystem;

namespace {

Node folder(std::string id, std::vector<std::string> parents = {"top"}) {
    Node n;
    n.name = "folder " + id;
    n.id = std::move(id);
    n.parents = std::move(parents);
    n.kind = NodeKind::Folder;
    return n;
}
Node video(std::string id, std::vector<std::string> parents = {"top"}) {
    Node n = folder(std::move(id), std::move(parents));
    n.name = n.id + ".mkv";
    n.kind = NodeKind::Video;
    return n;
}
Node shortcut(std::string id, std::string target) {
    Node n = video(std::move(id));
    n.name = "to " + target;
    n.target = std::move(target);
    return n;
}
Page page(std::vector<Node> upsert, std::vector<std::string> remove = {}, bool done = false) {
    Page p;
    p.space = "s";
    p.upsert = std::move(upsert);
    p.remove = std::move(remove);
    p.done = done;
    return p;
}
Page last(std::vector<Node> upsert, std::string cursor) {
    Page p = page(std::move(upsert), {}, true);
    p.cursor = std::move(cursor);
    return p;
}
Page first(std::vector<Node> upsert) {
    Page p = page(std::move(upsert));
    p.reset = true;
    return p;
}

std::vector<std::string> names(const RemoteIndex& index, std::string_view folder = "top") {
    std::vector<std::string> out;
    index.children("s", folder, [&](const Node& n) { out.push_back(n.name); return true; });
    std::ranges::sort(out);
    return out;
}
using Names = std::vector<std::string>;

struct Fixture {
    TempDir tmp{"remote-index"};
    RemoteIndex index{tmp.path / "mirror"};
    Fixture() { REQUIRE(index.begin_sync("s")); }
};

} // namespace

TEST_CASE("Mirror: the first list appears page by page, a new one at once", "[plugin][mirror]") {
    Fixture f;
    REQUIRE_FALSE(f.index.cursor("s"));
    REQUIRE_FALSE(f.index.begin_sync("s"));  // one is running
    REQUIRE(f.index.apply(first({folder("a"), video("v")})));
    REQUIRE(names(f.index) == Names{"folder a", "v.mkv"});
    REQUIRE_FALSE(f.index.complete("s"));
    REQUIRE(f.index.apply(last({video("w", {"a"})}, "c1")));
    REQUIRE(names(f.index, "a") == Names{"w.mkv"});
    REQUIRE(f.index.complete("s"));
    REQUIRE_FALSE(f.index.syncing("s"));
    REQUIRE(f.index.cursor("s") == "c1");

    REQUIRE(f.index.begin_sync("s"));
    REQUIRE(f.index.apply(first({video("x")})));
    REQUIRE(names(f.index) == Names{"folder a", "v.mkv"});  // the old one stays
    REQUIRE(f.index.size() == 4);
    REQUIRE(f.index.apply(page({video("y")})));
    REQUIRE(names(f.index) == Names{"folder a", "v.mkv"});
    REQUIRE(f.index.cursor("s") == "c1");
    REQUIRE(f.index.apply(last({}, "c2")));
    REQUIRE(names(f.index) == Names{"x.mkv", "y.mkv"});
    REQUIRE(names(f.index, "a").empty());
    REQUIRE(f.index.size() == 2);
    REQUIRE(f.index.cursor("s") == "c2");

    // The plugin ended in the middle.
    REQUIRE(f.index.begin_sync("s"));
    REQUIRE(f.index.apply(first({video("z")})));
    f.index.abandon_sync("s");
    REQUIRE(names(f.index) == Names{"x.mkv", "y.mkv"});
    REQUIRE(f.index.size() == 2);
    REQUIRE(f.index.cursor("s") == "c2");
    REQUIRE(f.index.begin_sync("s"));
    REQUIRE(f.index.apply(last({video("z")}, "c3")));  // only changes
    REQUIRE(names(f.index) == Names{"x.mkv", "y.mkv", "z.mkv"});
}

TEST_CASE("Mirror: changes, in any order and more than once", "[plugin][mirror]") {
    Fixture f;
    // A child before its parent: hidden until that comes.
    REQUIRE(f.index.apply(page({video("v", {"a"})})));
    REQUIRE(names(f.index).empty());
    REQUIRE_FALSE(f.index.path_to("s", "v", "top"));
    const Page again = page({folder("a"), folder("b"), video("v", {"a", "b", "a"}), video("w", {"b"})}, {"unknown", "v"});
    for (int i = 0; i < 2; ++i) {
        REQUIRE(f.index.apply(again));
        REQUIRE(names(f.index) == Names{"folder a", "folder b"});
        REQUIRE(names(f.index, "a") == Names{"v.mkv"});
        REQUIRE(names(f.index, "b") == Names{"v.mkv", "w.mkv"});
        REQUIRE(f.index.size() == 4);
    }
    // Moved, and renamed.
    Node moved = video("v", {"b"});
    moved.name = "new.mkv";
    REQUIRE(f.index.apply(page({moved})));
    REQUIRE(names(f.index, "a").empty());
    REQUIRE(names(f.index, "b") == Names{"new.mkv", "w.mkv"});
    // Removing a folder hides what is in it, and only that.
    REQUIRE(f.index.apply(page({}, {"b"})));
    REQUIRE(names(f.index) == Names{"folder a"});
    REQUIRE_FALSE(f.index.path_to("s", "w", "top"));
    REQUIRE(f.index.node("s", "w"));
    // `remove` comes first, whatever the order in the page.
    REQUIRE(f.index.apply(page({folder("b")}, {"b"})));
    REQUIRE(names(f.index) == Names{"folder a", "folder b"});
}

TEST_CASE("Mirror: a page is applied completely or not at all", "[plugin][mirror]") {
    Fixture f;
    REQUIRE(f.index.apply(page({video("v")})));
    const auto refused = [&](Page p, std::string_view names_it, ErrorCode code = ErrorCode::InvalidParams) {
        INFO(names_it);
        const auto r = f.index.apply(std::move(p));
        REQUIRE_FALSE(r);
        REQUIRE(r.error().code == code);
        REQUIRE(r.error().message.contains(names_it));
        REQUIRE(names(f.index) == Names{"v.mkv"});
        REQUIRE(f.index.size() == 1);
    };
    refused(page({video("w"), video("../x")}, {"v"}), "../x");
    refused(page({video("w"), video("")}), "\"\"");
    refused(page({video("w", {"a/b"})}), "\"w\"");
    refused(page({video("w", Names(kMaxNodeParents + 1, "a"))}), "\"w\"");
    refused(page({shortcut("w", "a b")}), "\"w\"");
    Node n = video("w");
    n.duration = -1;
    refused(page({n}), "\"w\"");
    refused(page(std::vector<Node>(kMaxPageChanges, video("w")), {"v"}), "1000");
    Page other = page({video("w")});
    other.space = "other";
    refused(std::move(other), "sync", ErrorCode::NotNow);
    REQUIRE(f.index.apply(page(std::vector<Node>(kMaxPageChanges, video("v")))));
    REQUIRE(f.index.apply(page({video("w", Names(kMaxNodeParents, "top"))})));
    REQUIRE(names(f.index) == Names{"v.mkv", "w.mkv"});  // once
}

TEST_CASE("Mirror: pages without a sync", "[plugin][mirror]") {
    Fixture f;
    f.index.abandon_sync("s");
    REQUIRE(f.index.apply(page({video("v")}, {}, true)).error().code == ErrorCode::NotNow);  // never complete so far
    REQUIRE(f.index.begin_sync("s"));
    REQUIRE(f.index.apply(last({}, "c1")));
    REQUIRE(f.index.apply(page({video("v")}, {}, true)));  // a file that was just uploaded
    REQUIRE(names(f.index) == Names{"v.mkv"});
    REQUIRE(f.index.cursor("s") == "c1");
    REQUIRE(f.index.apply(page({}, {"v"})).error().code == ErrorCode::NotNow);
    REQUIRE(f.index.apply(last({}, "c2")).error().code == ErrorCode::NotNow);
    Page p = first({});
    p.done = true;
    REQUIRE(f.index.apply(p).error().code == ErrorCode::NotNow);
    REQUIRE(names(f.index) == Names{"v.mkv"});
    REQUIRE_FALSE(f.index.begin_sync("a/b"));
    REQUIRE_FALSE(f.index.begin_sync(".."));
}

TEST_CASE("Mirror: a page that stands alone doesn't end a sync", "[plugin][mirror]") {
    Fixture f;
    // A file that was uploaded just before the plugin got to the first sync.
    const auto alone = f.index.apply(page({video("new")}, {}, true));
    REQUIRE(alone);
    REQUIRE(alone->changed);
    REQUIRE_FALSE(alone->ended);
    REQUIRE(f.index.syncing("s"));
    REQUIRE_FALSE(f.index.complete("s"));
    REQUIRE(f.index.apply(last({video("v")}, "c1"))->ended);
    REQUIRE(names(f.index) == Names{"new.mkv", "v.mkv"});

    // While a new list is being made, it is for both.
    REQUIRE(f.index.begin_sync("s"));
    REQUIRE(f.index.apply(first({video("v")})));
    REQUIRE(f.index.apply(page({video("w")}, {"new"}, true)));
    REQUIRE(names(f.index) == Names{"v.mkv", "w.mkv"});
    REQUIRE(f.index.cursor("s") == "c1");
    REQUIRE(f.index.apply(last({}, "c2"))->ended);
    REQUIRE(names(f.index) == Names{"v.mkv", "w.mkv"});
    REQUIRE(f.index.cursor("s") == "c2");
}

TEST_CASE("Mirror: a list that lacks a page isn't complete", "[plugin][mirror]") {
    Fixture f;
    REQUIRE(f.index.apply(last({video("a")}, "c1")));
    REQUIRE(f.index.begin_sync("s"));
    const Node bad = video("../b");
    REQUIRE_FALSE(f.index.apply(page({bad})));
    REQUIRE(f.index.apply(page({video("c")})));
    REQUIRE(f.index.apply(last({}, "c2")).error().message == kPageMissing);
    REQUIRE(f.index.cursor("s") == "c1");  // from where the next sync lists it again
    // The plugin can start over.
    REQUIRE(f.index.apply(first({video("d")})));
    REQUIRE(f.index.apply(last({}, "c3")));
    REQUIRE(names(f.index) == Names{"d.mkv"});
    // A page that stands alone isn't a part of the list.
    REQUIRE(f.index.begin_sync("s"));
    REQUIRE_FALSE(f.index.apply(page({bad}, {}, true)));
    REQUIRE(f.index.apply(last({}, "c4")));
}

TEST_CASE("Mirror: what a page has changed, and what is saved", "[plugin][mirror]") {
    Fixture f;
    const auto changed = [&](Page p) {
        const auto r = f.index.apply(std::move(p));
        REQUIRE(r);
        return r->changed;
    };
    const auto saved = [&] {
        RemoteIndex again(f.tmp.path / "mirror");
        REQUIRE(again.load());
        return std::pair(again.cursor("s").value_or(""), names(again));
    };
    REQUIRE(changed(page({video("a", {"x", "top"})})));
    REQUIRE_FALSE(changed(page({video("a", {"top", "x", "x"})}, {"unknown"})));
    REQUIRE(changed(last({}, "c1")));  // it is complete now
    REQUIRE(f.index.begin_sync("s"));
    REQUIRE_FALSE(changed(last({video("a", {"top", "x"})}, "c2")));
    REQUIRE(saved() == std::pair(std::string("c2"), Names{"a.mkv"}));
    REQUIRE(f.index.begin_sync("s"));
    REQUIRE(changed(page({video("b")})));
    REQUIRE_FALSE(changed(last({}, "c2")));
    REQUIRE(saved() == std::pair(std::string("c2"), Names{"a.mkv", "b.mkv"}));
    REQUIRE(f.index.begin_sync("s"));
    REQUIRE_FALSE(changed(first({video("c")})));  // nobody sees it yet
    REQUIRE(changed(last({}, "c3")));
    REQUIRE(saved() == std::pair(std::string("c3"), Names{"c.mkv"}));
}

TEST_CASE("Mirror: limits", "[plugin][mirror]") {
    TempDir tmp("remote-index");
    RemoteIndex index(tmp.path, 3);
    REQUIRE(index.begin_sync("s"));
    REQUIRE(index.begin_sync("t"));
    REQUIRE(index.apply(last({video("a"), video("b")}, "1")));
    Page other = last({video("a")}, "1");
    other.space = "t";
    REQUIRE(index.apply(other));
    const auto r = index.apply(page({video("c")}, {}, true));
    REQUIRE(r.error().message == "This library is too large");
    REQUIRE(index.apply(page({video("c")}, {"a"}, true)));  // as many as before
    REQUIRE(index.apply(page({video("c"), video("c")}, {"c"}, true)));
    REQUIRE(index.size() == 3);
    index.forget("t");
    REQUIRE(index.apply(page({video("d")}, {}, true)));
    // A full library can be listed anew.
    REQUIRE(index.begin_sync("s"));
    REQUIRE(index.apply(first({video("b"), video("c")})));
    REQUIRE(index.apply(last({video("d")}, "1")));
    REQUIRE(index.size() == 3);

    // A name is cut at the start of a character.
    REQUIRE(index.begin_sync("s"));
    Node n = video("d");
    n.name = std::string(kMaxNodeName - 1, 'x') + "é and more";
    REQUIRE(index.apply(last({n}, "2")));
    REQUIRE(index.node("s", "d")->name == std::string(kMaxNodeName - 1, 'x'));
}

TEST_CASE("Mirror: shortcuts and loops", "[plugin][mirror]") {
    Fixture f;
    REQUIRE(f.index.apply(page({folder("a", {"elsewhere"}), video("v", {"a"}), shortcut("s1", "a"), shortcut("s2", "s1"), shortcut("gone", "nothing"), shortcut("self", "self"),
                                shortcut("x", "y"), shortcut("y", "x")})));
    std::vector<Node> seen;
    f.index.children("s", "top", [&](const Node& n) { seen.push_back(n); return true; });
    REQUIRE(seen.size() == 2);
    REQUIRE(names(f.index) == Names{"to a", "to s1"});
    REQUIRE(std::ranges::all_of(seen, [](const Node& n) { return n.id == "a" && n.kind == NodeKind::Folder; }));
    // Eight in a row, but not nine.
    std::vector<Node> chain{video("c0", {"elsewhere"})};
    for (int i = 1; i <= kMaxShortcuts + 1; ++i) chain.push_back(shortcut(std::format("c{}", i), std::format("c{}", i - 1)));
    REQUIRE(f.index.apply(page(chain, {"s1", "s2"})));
    REQUIRE(names(f.index).size() == static_cast<std::size_t>(kMaxShortcuts));

    // Folders that contain each other.
    REQUIRE(f.index.apply(page({folder("l1", {"l2"}), folder("l2", {"l1"}), video("in", {"l1"})})));
    REQUIRE_FALSE(f.index.path_to("s", "in", "top"));
    REQUIRE(f.index.apply(page({folder("l2", {"l1", "top"})})));
    const auto path = f.index.path_to("s", "in", "top");
    REQUIRE(path);
    REQUIRE(path->size() == 3);
    REQUIRE((*path)[0].id == "in");
    REQUIRE((*path)[2].id == "l2");
    REQUIRE(f.index.path_to("s", "top", "top")->empty());
    // Stopping early.
    int visited = 0;
    f.index.children("s", "top", [&](const Node&) { return ++visited < 2; });
    REQUIRE(visited == 2);
}

TEST_CASE("Mirror: kept on disk with its cursor", "[plugin][mirror]") {
    Fixture f;
    const std::string longest(mpvx::kMaxRemoteIdLength, 'l');
    Node n = video("v", {"top", "a"});
    n.tag = "md5";
    n.size = 1ULL << 40;
    n.mtime_ms = -5;
    n.duration = 1.5;
    n.width = 1920;
    n.height = 1080;
    n.thumb = true;
    REQUIRE(f.index.apply(page({n})));
    {
        RemoteIndex early(f.tmp.path / "mirror");
        REQUIRE(early.load());  // nothing was saved yet, which is fine
        REQUIRE(early.spaces().empty());
    }
    REQUIRE(f.index.apply(last({shortcut("s1", "v")}, "c1")));
    REQUIRE(f.index.begin_sync(longest));
    Page other = last({video("w")}, "c2");
    other.space = longest;
    REQUIRE(f.index.apply(other));

    RemoteIndex loaded(f.tmp.path / "mirror");
    REQUIRE(loaded.load());
    REQUIRE(loaded.spaces() == Names{longest, "s"});
    REQUIRE(loaded.cursor("s") == "c1");
    REQUIRE(loaded.cursor(longest) == "c2");
    REQUIRE(loaded.complete("s"));
    REQUIRE(loaded.node("s", "v") == f.index.node("s", "v"));
    REQUIRE(loaded.node("s", "v")->name == "v.mkv");
    REQUIRE(names(loaded) == names(f.index));
    loaded.forget(longest);

    // A damaged file only costs its own space.
    for (const char* bad : {"", "{", R"({"version":2,"space":"t","nodes":[]})", R"({"version":1,"space":"../t","nodes":[]})", R"({"version":1,"space":"t","nodes":[{"i":"a","n":"a","p":[],"k":9}]})",
                            R"({"version":1,"space":"t","nodes":[{"i":"a/b","n":"a","p":[],"k":1}]})"}) {
        INFO(bad);
        std::ofstream(f.tmp.path / "mirror/t.json") << bad;
        RemoteIndex damaged(f.tmp.path / "mirror");
        REQUIRE_FALSE(damaged.load());
        REQUIRE(damaged.spaces() == Names{"s"});
    }
}

// Whatever comes in, in whatever order: the result is the same as from a complete list.
TEST_CASE("Mirror: random changes give the same tree as a full list", "[plugin][mirror]") {
    Fixture f;
    REQUIRE(f.index.apply(last({}, "0")));
    std::mt19937 rng(7);
    const auto pick = [&](int n) { return static_cast<int>(rng() % static_cast<unsigned>(n)); };
    std::map<std::string, Node> model;
    for (int round = 0; round < 200; ++round) {
        std::vector<Node> upsert;
        std::vector<std::string> remove;
        for (int i = pick(6); i > 0; --i) remove.push_back(std::format("n{}", pick(30)));
        for (int i = pick(6); i > 0; --i) {
            Names parents{"top"};
            for (int k = pick(3); k > 0; --k) parents.push_back(std::format("n{}", pick(30)));
            upsert.push_back(pick(2) == 0 ? folder(std::format("n{}", pick(30)), parents) : video(std::format("n{}", pick(30)), parents));
        }
        for (const auto& id : remove) model.erase(id);
        for (const auto& n : upsert) model[n.id] = n;
        REQUIRE(f.index.apply(page(upsert, remove, true)));
    }
    RemoteIndex full(f.tmp.path / "other");
    REQUIRE(full.begin_sync("s"));
    std::vector<Node> all;
    for (const auto& [id, n] : model) all.push_back(n);
    REQUIRE(full.apply(last(all, "1")));
    REQUIRE(full.size() == f.index.size());
    REQUIRE(names(full) == names(f.index));
    for (int i = 0; i < 30; ++i) {
        const std::string id = std::format("n{}", i);
        REQUIRE(names(full, id) == names(f.index, id));
        REQUIRE(full.node("s", id) == f.index.node("s", id));
        REQUIRE(full.path_to("s", id, "top").has_value() == f.index.path_to("s", id, "top").has_value());
    }
}
