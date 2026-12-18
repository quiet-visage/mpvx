#include "mpvx/playlists.hpp"

#include "fs_util.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <format>
#include <fstream>
#include <iterator>
#include <ranges>
#include <system_error>
#include <utility>

namespace mpvx {

namespace {

namespace fs = std::filesystem;

constexpr std::string_view kMagic = "mpvx-playlist";

std::vector<std::string_view> split_tabs(std::string_view line) {
    std::vector<std::string_view> out;
    std::size_t start = 0;
    while (true) {
        const auto tab = line.find('\t', start);
        if (tab == std::string_view::npos) {
            out.push_back(line.substr(start));
            return out;
        }
        out.push_back(line.substr(start, tab - start));
        start = tab + 1;
    }
}

template <typename T>
bool parse_int(std::string_view s, T& out) {
    if (s.empty()) return false;
    const auto r = std::from_chars(s.data(), s.data() + s.size(), out);
    return r.ec == std::errc() && r.ptr == s.data() + s.size();
}

bool parse_double(std::string_view s, double& out) {
    if (s.empty()) return false;
    const auto r = std::from_chars(s.data(), s.data() + s.size(), out);
    return r.ec == std::errc() && r.ptr == s.data() + s.size() && std::isfinite(out);
}

// A raw (escaped) field: bounded, then unescaped and checked.
std::expected<std::string, std::string> text_field(std::string_view raw, std::string_view what) {
    if (raw.size() > kMaxPlaylistFieldBytes) return std::unexpected(std::format("{} is too long", what));
    std::string v = unescape_tsv_field(raw);
    if (!playlist_text_ok(v)) return std::unexpected(std::format("{} has control characters", what));
    return v;
}

std::string format_double(double v) {
    char buf[64];
    const auto r = std::to_chars(buf, buf + sizeof buf, v);
    return std::string(buf, r.ptr);
}

std::size_t utf8_length(std::string_view s) {
    return static_cast<std::size_t>(std::ranges::count_if(s, [](char c) { return (static_cast<unsigned char>(c) & 0xC0) != 0x80; }));
}

std::optional<std::string> read_bounded(const fs::path& path) {
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    if (ec || size > kMaxPlaylistFileBytes) return std::nullopt;
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::nullopt;
    std::string data(static_cast<std::size_t>(size), '\0');
    in.read(data.data(), static_cast<std::streamsize>(size));
    if (static_cast<std::size_t>(in.gcount()) != size) return std::nullopt;
    return data;
}

int64_t system_now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

} // namespace

bool playlist_text_ok(std::string_view s) noexcept {
    for (char c : s) {
        const auto u = static_cast<unsigned char>(c);
        if (u < 0x20 && u != '\t' && u != '\n' && u != '\r') return false;
        if (u == 0x7F) return false;
    }
    return true;
}

std::optional<std::string> normalize_playlist_name(std::string_view name) {
    auto is_space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; };
    while (!name.empty() && is_space(name.front())) name.remove_prefix(1);
    while (!name.empty() && is_space(name.back())) name.remove_suffix(1);
    if (name.empty() || name.size() > kMaxPlaylistFieldBytes || utf8_length(name) > kMaxPlaylistNameChars) {
        return std::nullopt;
    }
    for (char c : name) {
        const auto u = static_cast<unsigned char>(c);
        if (u < 0x20 || u == 0x7F) return std::nullopt;  // no control characters at all in a name
    }
    return std::string(name);
}

std::string serialize_playlist(const Playlist& p) {
    std::string out;
    out.reserve(128 + p.entries.size() * 160);
    out += std::format("{}\t{}\n", kMagic, std::max(p.version, kPlaylistFormatVersion));
    out += "id\t" + p.id + "\n";
    out += "name\t" + escape_tsv_field(p.name) + "\n";
    out += std::format("created\t{}\n", p.created_at);
    out += std::format("changed\t{}\n", p.changed_at);
    for (const auto& e : p.entries) {
        out += "entry\t";
        out += e.id;
        out += std::format("\t{}\t", e.added_at);
        out += escape_tsv_field(e.key);
        out += '\t';
        out += escape_tsv_field(e.path);
        out += '\t';
        out += escape_tsv_field(e.title);
        out += '\t';
        out += format_double(e.duration_sec);
        out += std::format("\t{}\n", e.size);
    }
    for (const auto& line : p.extra_lines) {
        out += line;
        out += '\n';
    }
    return out;
}

std::expected<Playlist, std::string> parse_playlist(std::string_view text) {
    if (text.size() > kMaxPlaylistFileBytes) return std::unexpected("file is too large");
    Playlist p;
    bool header = false;
    bool have_id = false;
    bool have_name = false;
    std::unordered_set<std::string> entry_ids;
    std::size_t pos = 0;
    while (pos <= text.size()) {
        auto nl = text.find('\n', pos);
        if (nl == std::string_view::npos) nl = text.size();
        std::string_view line = text.substr(pos, nl - pos);
        pos = nl + 1;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty()) {
            if (nl == text.size()) break;
            continue;
        }
        const auto f = split_tabs(line);
        if (!header) {
            int version = 0;
            if (f.size() != 2 || f[0] != kMagic || !parse_int(f[1], version) || version < 1) {
                return std::unexpected("not an mpvx playlist");
            }
            p.version = version;
            header = true;
            continue;
        }
        const std::string_view type = f[0];
        if (type == "id") {
            if (f.size() != 2 || !is_hex_id(f[1]) || have_id) return std::unexpected("bad id line");
            p.id = std::string(f[1]);
            have_id = true;
        } else if (type == "name") {
            if (f.size() != 2 || have_name) return std::unexpected("bad name line");
            auto raw = text_field(f[1], "name");
            if (!raw) return std::unexpected(raw.error());
            auto name = normalize_playlist_name(*raw);
            if (!name) return std::unexpected("bad name");
            p.name = std::move(*name);
            have_name = true;
        } else if (type == "created" || type == "changed") {
            int64_t v = 0;
            if (f.size() != 2 || !parse_int(f[1], v) || v < 0) return std::unexpected("bad timestamp");
            (type == "created" ? p.created_at : p.changed_at) = v;
        } else if (type == "entry") {
            if (f.size() != 8) return std::unexpected("bad entry line");
            if (p.entries.size() >= kMaxPlaylistEntries) return std::unexpected("too many entries");
            PlaylistEntry e;
            if (!is_hex_id(f[1])) return std::unexpected("bad entry id");
            e.id = std::string(f[1]);
            if (!entry_ids.insert(e.id).second) return std::unexpected("duplicate entry id");
            if (!parse_int(f[2], e.added_at) || e.added_at < 0) return std::unexpected("bad entry time");
            auto key = text_field(f[3], "key");
            auto path = text_field(f[4], "path");
            auto title = text_field(f[5], "title");
            if (!key) return std::unexpected(key.error());
            if (!path) return std::unexpected(path.error());
            if (!title) return std::unexpected(title.error());
            if (key->empty() || path->empty()) return std::unexpected("entry without a video");
            e.key = std::move(*key);
            e.path = std::move(*path);
            e.title = std::move(*title);
            if (!parse_double(f[6], e.duration_sec) || e.duration_sec < 0) return std::unexpected("bad duration");
            if (!parse_int(f[7], e.size)) return std::unexpected("bad size");
            p.entries.push_back(std::move(e));
        } else {
            // Unknown line types are kept and written back unchanged (§5.2), within limits.
            if (line.size() > 4 * kMaxPlaylistFieldBytes || p.extra_lines.size() >= 2 * kMaxPlaylistEntries) {
                return std::unexpected("too much unknown data");
            }
            if (!playlist_text_ok(line)) return std::unexpected("control characters");
            p.extra_lines.emplace_back(line);
        }
    }
    if (!header) return std::unexpected("empty file");
    if (!have_id || !have_name) return std::unexpected("missing id or name");
    return p;
}

// ------------------------------------------------------------------------------ PlaylistStore

PlaylistStore::PlaylistStore(Options opts) : opts_(std::move(opts)) {
    std::error_code ec;
    fs::create_directories(opts_.dir, ec);
    load_all();
    purge_trash();
    writer_ = std::jthread([this](std::stop_token st) { writer_loop(st); });
}

PlaylistStore::~PlaylistStore() {
    writer_.request_stop();
    cv_.notify_all();
    if (writer_.joinable()) writer_.join();
    flush();  // R14: a quit right after an add isn't lost
}

int64_t PlaylistStore::now() const { return opts_.now_ms ? opts_.now_ms() : system_now_ms(); }

// "Last active" order must be total: two changes in the same millisecond would tie and the order
// would fall back to random ids (Quick add would pick either). Stamps are strictly increasing.
int64_t PlaylistStore::next_stamp_locked() {
    last_stamp_ = std::max(now(), last_stamp_ + 1);
    return last_stamp_;
}

fs::path PlaylistStore::file_for(std::string_view id) const { return opts_.dir / (std::string(id) + ".tsv"); }

fs::path PlaylistStore::trash_for(std::string_view id) const {
    return opts_.dir / ".trash" / (std::string(id) + ".tsv");
}

void PlaylistStore::load_all() {
    std::error_code ec;
    std::vector<fs::path> files;
    for (const auto& de : fs::directory_iterator(opts_.dir, fs::directory_options::skip_permission_denied, ec)) {
        std::error_code tec;
        if (!de.is_regular_file(tec) || de.path().extension() != ".tsv") continue;
        files.push_back(de.path());
    }
    std::ranges::sort(files);
    std::lock_guard lock(mutex_);
    for (const auto& path : files) {
        if (playlists_.size() >= kMaxPlaylists) break;
        const std::string stem = path.stem().string();
        std::optional<std::string> data = read_bounded(path);
        std::expected<Playlist, std::string> parsed =
            data ? parse_playlist(*data) : std::unexpected(std::string("unreadable or too large"));
        if (parsed && parsed->id != stem) parsed = std::unexpected(std::string("id doesn't match the file name"));
        if (parsed && playlists_.contains(parsed->id)) parsed = std::unexpected(std::string("duplicate id"));
        if (!parsed) {
            // Quarantined, never deleted (§5.2).
            std::error_code rec;
            fs::rename(path, fs::path(path.string() + ".broken"), rec);
            broken_.push_back(path.filename().string());
            continue;
        }
        Slot slot;
        slot.read_only = parsed->version > kPlaylistFormatVersion;
        slot.playlist = std::move(*parsed);
        last_stamp_ = std::max(last_stamp_, slot.playlist.changed_at);
        playlists_.emplace(slot.playlist.id, std::move(slot));
    }
}

void PlaylistStore::purge_trash() {
    std::error_code ec;
    const auto cutoff = fs::file_time_type::clock::now() - kPlaylistTrashRetention;
    for (const auto& de : fs::directory_iterator(opts_.dir / ".trash", ec)) {
        std::error_code tec;
        if (de.is_regular_file(tec) && de.last_write_time(tec) < cutoff && !tec) fs::remove(de.path(), tec);
    }
}

PlaylistStore::Slot* PlaylistStore::slot_locked(std::string_view id) {
    auto it = playlists_.find(std::string(id));
    return it == playlists_.end() ? nullptr : &it->second;
}

const PlaylistStore::Slot* PlaylistStore::slot_locked(std::string_view id) const {
    auto it = playlists_.find(std::string(id));
    return it == playlists_.end() ? nullptr : &it->second;
}

std::vector<PlaylistSummary> PlaylistStore::list_by_changed() const {
    std::vector<PlaylistSummary> out;
    {
        std::lock_guard lock(mutex_);
        out.reserve(playlists_.size());
        for (const auto& [id, slot] : playlists_) {
            out.push_back({id, slot.playlist.name, slot.playlist.entries.size(), slot.playlist.changed_at, slot.read_only});
        }
    }
    std::ranges::sort(out, [](const PlaylistSummary& a, const PlaylistSummary& b) {
        if (a.changed_at != b.changed_at) return a.changed_at > b.changed_at;
        return a.id < b.id;  // deterministic order for equal times
    });
    return out;
}

std::optional<Playlist> PlaylistStore::get(std::string_view id) const {
    std::lock_guard lock(mutex_);
    const Slot* s = slot_locked(id);
    if (!s) return std::nullopt;
    return s->playlist;
}

std::vector<std::string> PlaylistStore::containing(std::string_view media_key) const {
    std::vector<std::string> out;
    std::lock_guard lock(mutex_);
    for (const auto& [id, slot] : playlists_) {
        if (std::ranges::any_of(slot.playlist.entries, [&](const PlaylistEntry& e) { return e.key == media_key; })) {
            out.push_back(id);
        }
    }
    return out;
}

std::optional<std::string> PlaylistStore::last_active() const {
    auto list = list_by_changed();
    for (const auto& s : list) {
        if (!s.read_only) return s.id;
    }
    return std::nullopt;
}

bool PlaylistStore::read_only(std::string_view id) const {
    std::lock_guard lock(mutex_);
    const Slot* s = slot_locked(id);
    return s && s->read_only;
}

std::optional<std::string> PlaylistStore::create(std::string_view name) {
    auto clean = normalize_playlist_name(name);
    if (!clean) return std::nullopt;
    std::string id;
    {
        std::lock_guard lock(mutex_);
        if (playlists_.size() >= kMaxPlaylists) return std::nullopt;
        do {
            id = random_hex_id();
        } while (playlists_.contains(id));
        Slot slot;
        slot.playlist.id = id;
        slot.playlist.name = std::move(*clean);
        slot.playlist.created_at = next_stamp_locked();
        slot.playlist.changed_at = slot.playlist.created_at;
        playlists_.emplace(id, std::move(slot));
        mark_dirty_locked(id);
    }
    notify_changed();
    return id;
}

namespace {

// An entry worth storing: a video, bounded fields, no control characters.
bool entry_ok(const PlaylistEntry& e) {
    if (e.key.empty() || e.path.empty()) return false;
    for (const std::string* s : {&e.key, &e.path, &e.title}) {
        if (s->size() > kMaxPlaylistFieldBytes || !playlist_text_ok(*s)) return false;
    }
    return std::isfinite(e.duration_sec) && e.duration_sec >= 0;
}

} // namespace

std::optional<std::string> PlaylistStore::add(std::string_view playlist_id, PlaylistEntry e) {
    if (!entry_ok(e)) return std::nullopt;
    std::string entry_id;
    {
        std::lock_guard lock(mutex_);
        Slot* s = slot_locked(playlist_id);
        if (!s || s->read_only || s->playlist.entries.size() >= kMaxPlaylistEntries) return std::nullopt;
        do {
            entry_id = random_hex_id();
        } while (std::ranges::any_of(s->playlist.entries, [&](const PlaylistEntry& x) { return x.id == entry_id; }));
        e.id = entry_id;
        e.added_at = now();
        s->playlist.entries.push_back(std::move(e));
        s->playlist.changed_at = next_stamp_locked();
        mark_dirty_locked(s->playlist.id);
    }
    notify_changed();
    return entry_id;
}

std::size_t PlaylistStore::add_all(std::string_view playlist_id, std::vector<PlaylistEntry> entries) {
    std::size_t added = 0;
    {
        std::lock_guard lock(mutex_);
        Slot* s = slot_locked(playlist_id);
        if (!s || s->read_only) return 0;
        for (auto& e : entries) {
            if (s->playlist.entries.size() >= kMaxPlaylistEntries) break;
            if (!entry_ok(e)) continue;
            e.id = random_hex_id();
            e.added_at = now();
            s->playlist.entries.push_back(std::move(e));
            ++added;
        }
        if (added > 0) {
            s->playlist.changed_at = next_stamp_locked();
            mark_dirty_locked(s->playlist.id);
        }
    }
    if (added > 0) notify_changed();
    return added;
}

bool PlaylistStore::remove_entry(std::string_view playlist_id, std::string_view entry_id) {
    {
        std::lock_guard lock(mutex_);
        Slot* s = slot_locked(playlist_id);
        if (!s || s->read_only) return false;
        auto& v = s->playlist.entries;
        auto it = std::ranges::find(v, entry_id, &PlaylistEntry::id);
        if (it == v.end()) return false;
        v.erase(it);
        s->playlist.changed_at = next_stamp_locked();
        mark_dirty_locked(s->playlist.id);
    }
    notify_changed();
    return true;
}

bool PlaylistStore::restore_entry(std::string_view playlist_id, PlaylistEntry e, std::size_t index) {
    if (!is_hex_id(e.id) || !entry_ok(e)) return false;
    {
        std::lock_guard lock(mutex_);
        Slot* s = slot_locked(playlist_id);
        if (!s || s->read_only || s->playlist.entries.size() >= kMaxPlaylistEntries) return false;
        auto& v = s->playlist.entries;
        if (std::ranges::any_of(v, [&](const PlaylistEntry& x) { return x.id == e.id; })) return false;
        v.insert(v.begin() + static_cast<std::ptrdiff_t>(std::min(index, v.size())), std::move(e));
        s->playlist.changed_at = next_stamp_locked();
        mark_dirty_locked(s->playlist.id);
    }
    notify_changed();
    return true;
}

bool PlaylistStore::move_entry(std::string_view playlist_id, std::string_view entry_id, std::size_t to) {
    {
        std::lock_guard lock(mutex_);
        Slot* s = slot_locked(playlist_id);
        if (!s || s->read_only) return false;
        auto& v = s->playlist.entries;
        auto it = std::ranges::find(v, entry_id, &PlaylistEntry::id);
        if (it == v.end()) return false;
        const auto from = static_cast<std::size_t>(std::distance(v.begin(), it));
        to = std::min(to, v.size() - 1);
        if (from == to) return true;
        PlaylistEntry moved = std::move(*it);
        v.erase(it);
        v.insert(v.begin() + static_cast<std::ptrdiff_t>(to), std::move(moved));
        s->playlist.changed_at = next_stamp_locked();
        mark_dirty_locked(s->playlist.id);
    }
    notify_changed();
    return true;
}

bool PlaylistStore::rename(std::string_view playlist_id, std::string_view name) {
    auto clean = normalize_playlist_name(name);
    if (!clean) return false;
    {
        std::lock_guard lock(mutex_);
        Slot* s = slot_locked(playlist_id);
        if (!s || s->read_only) return false;
        s->playlist.name = std::move(*clean);  // renames don't count as activity (§1.3 #6)
        mark_dirty_locked(s->playlist.id);
    }
    notify_changed();
    return true;
}

bool PlaylistStore::relink_entry(std::string_view playlist_id, std::string_view entry_id, std::string path,
                                 std::string key) {
    if (path.empty() || key.empty() || !playlist_text_ok(path) || !playlist_text_ok(key)) return false;
    {
        std::lock_guard lock(mutex_);
        Slot* s = slot_locked(playlist_id);
        if (!s || s->read_only) return false;
        auto it = std::ranges::find(s->playlist.entries, entry_id, &PlaylistEntry::id);
        if (it == s->playlist.entries.end()) return false;
        it->path = std::move(path);
        it->key = std::move(key);
        mark_dirty_locked(s->playlist.id);
    }
    notify_changed();
    return true;
}

bool PlaylistStore::remove(std::string_view playlist_id) {
    const std::string id(playlist_id);
    {
        // Under the write lock: a write in flight for this id finishes first, and none follows
        // (it's gone from playlists_), so the file can't reappear after the delete. Written from
        // memory, so a playlist deleted before its first write can still be restored.
        std::lock_guard wlock(write_mutex_);
        std::string data;
        {
            std::lock_guard lock(mutex_);
            const Slot* s = slot_locked(id);
            if (!s) return false;
            data = serialize_playlist(s->playlist);  // the trash copy is the in-memory state
        }
        // Trash first: if it can't be written, the playlist stays as it was.
        if (!write_file_atomic(trash_for(id), data)) return false;
        {
            std::lock_guard lock(mutex_);
            playlists_.erase(id);
            dirty_.erase(id);
        }
        std::error_code ec;
        fs::remove(file_for(id), ec);
    }
    notify_changed();
    return true;
}

bool PlaylistStore::restore(std::string_view playlist_id) {
    const std::string id(playlist_id);
    if (!is_hex_id(id)) return false;
    std::optional<std::string> data;
    {
        std::lock_guard wlock(write_mutex_);
        data = read_bounded(trash_for(id));
    }
    if (!data) return false;
    auto parsed = parse_playlist(*data);
    if (!parsed || parsed->id != id) return false;
    {
        std::lock_guard lock(mutex_);
        if (playlists_.contains(id) || playlists_.size() >= kMaxPlaylists) return false;
        Slot slot;
        slot.read_only = parsed->version > kPlaylistFormatVersion;
        slot.playlist = std::move(*parsed);
        last_stamp_ = std::max(last_stamp_, slot.playlist.changed_at);
        playlists_.emplace(id, std::move(slot));
    }
    {
        std::lock_guard wlock(write_mutex_);
        if (write_file_atomic(file_for(id), *data)) {
            std::error_code ec;
            fs::remove(trash_for(id), ec);
        } else {
            std::lock_guard lock(mutex_);
            mark_dirty_locked(id);  // the writer tries again; the trash copy stays until then
        }
    }
    notify_changed();
    return true;
}

std::vector<std::string> PlaylistStore::broken_files() const {
    std::lock_guard lock(mutex_);
    return broken_;
}

void PlaylistStore::set_on_changed(std::function<void()> fn) {
    std::lock_guard lock(mutex_);
    on_changed_ = std::move(fn);
}

void PlaylistStore::mark_dirty_locked(const std::string& id) {
    dirty_.insert(id);
    cv_.notify_all();
}

void PlaylistStore::notify_changed() {
    std::function<void()> fn;
    {
        std::lock_guard lock(mutex_);
        fn = on_changed_;
    }
    if (!fn) return;
    if (opts_.post) {
        opts_.post(std::move(fn));
    } else {
        fn();
    }
}

void PlaylistStore::writer_loop(std::stop_token stop) {
    while (!stop.stop_requested()) {
        {
            std::unique_lock lock(mutex_);
            cv_.wait(lock, stop, [this] { return !dirty_.empty(); });
            if (stop.stop_requested()) return;
            // Coalesce: changes in the next window join this write (§5.2).
            cv_.wait_for(lock, stop, opts_.coalesce, [] { return false; });
            if (stop.stop_requested()) return;  // the destructor flushes
        }
        std::unordered_set<std::string> ids;
        {
            std::lock_guard lock(mutex_);
            ids.swap(dirty_);
        }
        write_pending(std::move(ids));
    }
}

void PlaylistStore::write_pending(std::unordered_set<std::string> ids) {
    std::lock_guard wlock(write_mutex_);
    for (const auto& id : ids) {
        std::string data;
        {
            std::lock_guard lock(mutex_);
            const Slot* s = slot_locked(id);
            if (!s || s->read_only) continue;  // removed meanwhile, or never rewritten (newer format)
            data = serialize_playlist(s->playlist);
        }
        if (!write_file_atomic(file_for(id), data)) {
            std::lock_guard lock(mutex_);
            dirty_.insert(id);  // try again with the next change
        }
    }
}

void PlaylistStore::flush() {
    std::unordered_set<std::string> ids;
    {
        std::lock_guard lock(mutex_);
        ids.swap(dirty_);
    }
    write_pending(std::move(ids));
}

} // namespace mpvx
