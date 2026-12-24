#include "plugin/remote_index.hpp"

#include "fs_util.hpp"
#include "sdk/json.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <fstream>
#include <iterator>
#include <mutex>
#include <set>
#include <unordered_set>
#include <utility>

namespace mpvx::plugin {

namespace fs = std::filesystem;

namespace mirror {  // the file; short names, because there can be 500 000 nodes

struct Record {
    std::string i, n;                    // ID, name
    std::vector<std::string> p;          // parents
    int k{0};                            // kind
    std::optional<std::string> t, g;     // target, tag
    std::optional<std::uint64_t> s;      // size
    std::optional<std::int64_t> m;       // mtime_ms
    std::optional<double> d;             // duration
    std::optional<std::uint32_t> w, h;
    std::optional<bool> b;               // thumb
};
struct File {
    int version{0};
    std::string space;
    std::optional<std::string> cursor;
    std::vector<Record> nodes;
};

} // namespace mirror

namespace {

constexpr int kVersion = 1;

[[nodiscard]] std::optional<std::string> filled(const std::string& s) { return s.empty() ? std::nullopt : std::optional(s); }

// At most `max` bytes, not in the middle of a character.
void cut(std::string& s, std::size_t max) {
    if (s.size() <= max) return;
    while (max > 0 && (static_cast<unsigned char>(s[max]) & 0xc0) == 0x80) --max;
    s.resize(max);
}

[[nodiscard]] Result<void> check(const Node& n) {
    const auto refuse = [&](std::string_view why) {
        return fail(ErrorCode::InvalidParams, std::format("the entry \"{}\" {}", n.id.substr(0, 100), why));
    };
    if (!is_remote_id(n.id)) return refuse("has an ID that isn't allowed");
    if (n.parents.size() > kMaxNodeParents) return refuse("has more than 32 parents");
    if (!std::ranges::all_of(n.parents, is_remote_id)) return refuse("has a parent with an ID that isn't allowed");
    if (!n.target.empty() && !is_remote_id(n.target)) return refuse("has a target with an ID that isn't allowed");
    if (n.duration && !(std::isfinite(*n.duration) && *n.duration >= 0)) return refuse("has a duration that isn't allowed");
    return {};
}

} // namespace

RemoteIndex::RemoteIndex(fs::path mirror_dir, std::size_t max_nodes) : dir_(std::move(mirror_dir)), max_nodes_(max_nodes) {}

bool RemoteIndex::Tree::upsert(Node n) {
    std::ranges::sort(n.parents);
    const auto twice = std::ranges::unique(n.parents);
    n.parents.erase(twice.begin(), twice.end());
    if (const auto it = nodes.find(n.id); it != nodes.end() && it->second == n) return false;
    remove(n.id);
    for (const std::string& p : n.parents) children[p].push_back(n.id);
    std::string id = n.id;
    nodes.insert_or_assign(std::move(id), std::move(n));
    return true;
}

bool RemoteIndex::Tree::remove(const std::string& id) {
    const auto it = nodes.find(id);
    if (it == nodes.end()) return false;
    for (const std::string& p : it->second.parents) {
        const auto siblings = children.find(p);
        if (siblings == children.end()) continue;
        std::erase(siblings->second, id);
        if (siblings->second.empty()) children.erase(siblings);
    }
    nodes.erase(it);
    return true;
}

bool RemoteIndex::Tree::apply(const std::vector<std::string>& removed, std::vector<Node> upserted) {
    bool changed = false;
    for (const std::string& id : removed) changed = remove(id) || changed;
    for (Node& n : upserted) changed = upsert(std::move(n)) || changed;
    return changed;
}

const RemoteIndex::Space* RemoteIndex::find(std::string_view space) const {
    const auto it = spaces_.find(space);
    return it == spaces_.end() ? nullptr : &it->second;
}

std::size_t RemoteIndex::size_locked() const {
    std::size_t n = 0;
    for (const auto& [name, s] : spaces_) n += s.tree.nodes.size() + (s.rebuild ? s.rebuild->nodes.size() : 0);
    return n;
}

std::size_t RemoteIndex::size() const {
    std::shared_lock lock(mu_);
    return size_locked();
}

std::optional<std::string> RemoteIndex::cursor(std::string_view space) const {
    std::shared_lock lock(mu_);
    const Space* s = find(space);
    return s ? s->cursor : std::nullopt;
}

bool RemoteIndex::syncing(std::string_view space) const {
    std::shared_lock lock(mu_);
    const Space* s = find(space);
    return s && s->syncing;
}

bool RemoteIndex::complete(std::string_view space) const {
    std::shared_lock lock(mu_);
    const Space* s = find(space);
    return s && s->complete;
}

std::vector<std::string> RemoteIndex::spaces() const {
    std::shared_lock lock(mu_);
    std::vector<std::string> out;
    for (const auto& [name, s] : spaces_) out.push_back(name);
    return out;
}

bool RemoteIndex::begin_sync(std::string_view space) {
    if (!is_remote_id(space)) return false;
    std::unique_lock lock(mu_);
    return !std::exchange(spaces_[std::string(space)].syncing, true);
}

void RemoteIndex::abandon_sync(std::string_view space) {
    std::unique_lock lock(mu_);
    const auto it = spaces_.find(space);
    if (it == spaces_.end()) return;
    it->second.end_sync();
    it->second.rebuild.reset();
}

void RemoteIndex::refuse(std::string_view space) {
    std::unique_lock lock(mu_);
    if (const auto it = spaces_.find(space); it != spaces_.end()) it->second.gap = it->second.syncing;
}

Result<RemoteIndex::Applied> RemoteIndex::apply(Page page) {
    Result<Applied> out;
    Result<void> good;
    if (page.upsert.size() + page.remove.size() > kMaxPageChanges) good = fail(ErrorCode::InvalidParams, "more than 1000 changes in one page");
    for (std::size_t i = 0; good && i < page.upsert.size(); ++i) good = check(page.upsert[i]);
    if (!good) {
        if (!page.alone()) refuse(page.space);
        out = std::unexpected(std::move(good).error());
        return out;
    }
    bool write = false;
    {
        std::unique_lock lock(mu_);
        const auto it = spaces_.find(page.space);
        if (it == spaces_.end() || (!it->second.syncing && !(it->second.complete && page.alone()))) {
            out = fail(ErrorCode::NotNow, "mpvx didn't ask for a sync of this space");
            return out;
        }
        Space& s = it->second;
        const bool of_sync = s.syncing && !page.alone();
        const bool ends_sync = of_sync && page.done;
        if (ends_sync && s.gap && !page.reset) {
            out = fail(ErrorCode::InvalidParams, std::string(kPageMissing));
            return out;
        }
        // The first list appears page by page; a new one only when it is complete.
        const bool fresh = page.reset && s.complete;
        const auto size_after = [&page](const Tree& t) {
            std::unordered_set<std::string_view> added, removed;
            for (const std::string& id : page.remove) {
                if (t.nodes.contains(id)) removed.insert(id);
            }
            for (const Node& n : page.upsert) {
                if (!t.nodes.contains(n.id) || removed.contains(n.id)) added.insert(n.id);
            }
            return t.nodes.size() + added.size() - removed.size();
        };
        // The tree that a rebuild replaces doesn't count: a full library can be listed anew as well.
        const Tree none;
        const Tree& before = page.reset ? none : s.rebuild ? *s.rebuild : s.tree;
        std::size_t total = size_after(before);
        if (s.rebuild && !of_sync) total = std::max(total, size_after(s.tree));
        for (const auto& [name, other] : spaces_) {
            if (&other != &s) total += std::max(other.tree.nodes.size(), other.rebuild ? other.rebuild->nodes.size() : 0);
        }
        if (total > max_nodes_) {
            s.gap = s.gap || of_sync;
            out = fail(ErrorCode::InvalidParams, std::string(kLibraryTooLarge));
            return out;
        }

        if (page.reset) {
            s.gap = false;
            s.rebuild.reset();
            if (fresh) {
                s.rebuild.emplace();
            } else {
                out->changed = !s.tree.nodes.empty();
                s.tree = {};
            }
        }
        for (Node& n : page.upsert) cut(n.name, kMaxNodeName);
        if (s.rebuild) {
            if (!of_sync) out->changed = s.tree.apply(page.remove, page.upsert);  // shown now, and in the new list too
            (void)s.rebuild->apply(page.remove, std::move(page.upsert));
        } else {
            out->changed = s.tree.apply(page.remove, std::move(page.upsert)) || out->changed;
        }
        if (ends_sync) {
            out->changed = out->changed || s.rebuild || !s.complete;
            if (s.rebuild) s.tree = std::move(*std::exchange(s.rebuild, std::nullopt));
            s.unsaved = s.unsaved || s.cursor != page.cursor;
            s.cursor = std::move(page.cursor);
            s.complete = true;
            s.end_sync();
            out->ended = true;
        }
        s.unsaved = s.unsaved || out->changed;
        write = page.done && std::exchange(s.unsaved, false);
    }
    if (write) save(page.space);
    return out;
}

void RemoteIndex::forget(std::string_view space) {
    {
        std::unique_lock lock(mu_);
        const auto it = spaces_.find(space);
        if (it != spaces_.end() && it->second.syncing) return;
        if (it != spaces_.end()) spaces_.erase(it);
    }
    std::error_code ec;
    if (is_remote_id(space)) fs::remove(file_of(space), ec);
}

// --- Reading ------------------------------------------------------------------------------------

std::optional<Node> RemoteIndex::node(std::string_view space, std::string_view id) const {
    std::shared_lock lock(mu_);
    std::optional<Node> out;
    if (const Space* s = find(space)) {
        if (const auto it = s->tree.nodes.find(std::string(id)); it != s->tree.nodes.end()) out = it->second;
    }
    return out;
}

const Node* RemoteIndex::resolve(const Tree& tree, const Node& n) {
    const Node* at = &n;
    for (int i = 0; !at->target.empty(); ++i) {
        const auto it = tree.nodes.find(at->target);
        if (i == kMaxShortcuts || it == tree.nodes.end()) return nullptr;
        at = &it->second;
    }
    return at;
}

void RemoteIndex::children(std::string_view space, std::string_view folder, const std::function<bool(const Node&)>& visit) const {
    std::shared_lock lock(mu_);
    const Space* s = find(space);
    if (!s) return;
    const auto it = s->tree.children.find(std::string(folder));
    if (it == s->tree.children.end()) return;
    for (const std::string& id : it->second) {
        const Node& n = s->tree.nodes.at(id);
        const Node* content = resolve(s->tree, n);
        if (!content) continue;
        if (content == &n) {
            if (!visit(n)) return;
            continue;
        }
        Node shown = *content;
        shown.name = n.name;
        if (!visit(shown)) return;
    }
}

std::optional<std::vector<Node>> RemoteIndex::path_to(std::string_view space, std::string_view id, std::string_view top) const {
    std::shared_lock lock(mu_);
    std::optional<std::vector<Node>> out;
    const Space* s = find(space);
    if (!s) return out;
    if (id == top) {
        out.emplace();
        return out;
    }
    // The shortest way up. Folders can have several parents, and be their own ancestors.
    std::unordered_map<std::string_view, std::string_view> below;  // ancestor -> the entry it was found from
    std::vector<std::string_view> level{id};
    below.emplace(id, std::string_view{});
    while (!level.empty()) {
        std::vector<std::string_view> next;
        for (const std::string_view at : level) {
            const auto it = s->tree.nodes.find(std::string(at));
            if (it == s->tree.nodes.end()) continue;
            for (const std::string& parent : it->second.parents) {
                if (parent == top) {
                    out.emplace();
                    for (std::string_view step = it->first; !step.empty(); step = below.at(step)) out->push_back(s->tree.nodes.at(std::string(step)));
                    std::ranges::reverse(*out);
                    return out;
                }
                if (below.emplace(parent, it->first).second) next.push_back(parent);
            }
        }
        level = std::move(next);
    }
    return out;
}

// --- The file -----------------------------------------------------------------------------------

fs::path RemoteIndex::file_of(std::string_view space) const {
    // IDs can be longer than file names. The space is also in the file, in case two of them collide.
    if (space.size() <= 200) return dir_ / std::format("{}.json", space);
    return dir_ / std::format("{}~{:016x}.json", space.substr(0, 180), std::hash<std::string_view>{}(space));
}

void RemoteIndex::save(std::string_view space) const {
    if (dir_.empty()) return;
    mirror::File f{kVersion, std::string(space), {}, {}};
    {
        std::shared_lock lock(mu_);
        const Space* s = find(space);
        if (!s || !s->complete) return;
        f.cursor = s->cursor;
        f.nodes.reserve(s->tree.nodes.size());
        for (const auto& [id, n] : s->tree.nodes) {
            f.nodes.push_back({n.id, n.name, n.parents, std::to_underlying(n.kind), filled(n.target), filled(n.tag), n.size, n.mtime_ms, n.duration, n.width, n.height,
                               n.thumb ? std::optional(true) : std::nullopt});
        }
    }
    std::error_code ec;
    fs::create_directories(dir_, ec);
    (void)write_file_atomic(file_of(space), sdk::json::write(f), /*durable=*/false);  // if it fails, the next start asks for everything
}

bool RemoteIndex::load_file(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    const std::string text(std::istreambuf_iterator<char>(in), {});
    auto f = sdk::json::read<mirror::File>(text);
    if (!f || f->version != kVersion || !is_remote_id(f->space) || f->nodes.size() > max_nodes_) return false;
    Space s;
    s.cursor = std::move(f->cursor);
    s.complete = true;
    for (mirror::Record& r : f->nodes) {
        Node n{std::move(r.i), std::move(r.n), std::move(r.p), static_cast<NodeKind>(r.k), r.t.value_or(""), r.g.value_or(""), r.s, r.m, r.d, r.w, r.h, r.b.value_or(false)};
        if (r.k < 0 || r.k > std::to_underlying(NodeKind::Image) || !check(n)) return false;
        cut(n.name, kMaxNodeName);
        (void)s.tree.upsert(std::move(n));
    }
    std::unique_lock lock(mu_);
    spaces_.insert_or_assign(std::move(f->space), std::move(s));
    return true;
}

bool RemoteIndex::load() {
    std::error_code ec;
    bool good = true;
    for (const auto& entry : fs::directory_iterator(dir_, ec)) {
        if (entry.path().extension() == ".json") good = load_file(entry.path()) && good;
    }
    return good;
}

} // namespace mpvx::plugin
