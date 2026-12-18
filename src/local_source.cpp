#include "mpvx/library_source.hpp"
#include "fs_util.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>

namespace mpvx {

namespace fs = std::filesystem;

// --- FileRangeReader ---------------------------------------------------------------------------

std::unique_ptr<FileRangeReader> FileRangeReader::open(const fs::path& path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return nullptr;
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        return nullptr;
    }
    return std::unique_ptr<FileRangeReader>(new FileRangeReader(fd, static_cast<uint64_t>(st.st_size)));
}

FileRangeReader::~FileRangeReader() {
    if (fd_ >= 0) ::close(fd_);
}

std::optional<std::size_t> FileRangeReader::read_at(uint64_t offset, std::span<std::byte> out) {
    std::size_t done = 0;
    while (done < out.size()) {
        const ssize_t n = ::pread(fd_, out.data() + done, out.size() - done, static_cast<off_t>(offset + done));
        if (n < 0) {
            if (errno == EINTR) continue;
            return std::nullopt;
        }
        if (n == 0) break;
        done += static_cast<std::size_t>(n);
    }
    return done;
}

// --- LocalSource -------------------------------------------------------------------------------

namespace {

bool lexically_within(std::string_view inner, std::string_view outer) noexcept {
    if (inner == outer) return true;
    if (outer == "/") return inner.starts_with('/');
    return inner.size() > outer.size() && inner.starts_with(outer) && inner[outer.size()] == '/';
}

std::string strip_trailing_slashes(std::string s) {
    while (s.size() > 1 && s.back() == '/') s.pop_back();
    return s;
}

} // namespace

LocalSource::LocalSource(fs::path root)
    : root_(std::move(root))
    , root_str_(strip_trailing_slashes(root_.string()))
    , canonical_root_(canonicalize_local_path(root_str_))
{
    if (canonical_root_.empty()) {
        canonical_root_ = root_str_;
    }
}

std::string LocalSource::display_name() const {
    const fs::path p(root_str_);
    return p.filename().empty() ? root_str_ : p.filename().string();
}

SourceAvailability LocalSource::availability() const {
    std::error_code ec;
    return fs::is_directory(root_, ec) ? SourceAvailability::Ready : SourceAvailability::Missing;
}

bool LocalSource::contains(std::string_view folder) const {
    const std::string f = strip_trailing_slashes(std::string(folder));
    if (lexically_within(f, root_str_) || lexically_within(f, canonical_root_)) {
        return true;
    }
    if (f.empty() || f.front() != '/') return false;
    const std::string cf = canonicalize_local_path(f);
    return !cf.empty() && lexically_within(cf, canonical_root_);
}

std::string LocalSource::history_key(const SourceEntry& e) const {
    std::string out;
    if (e.is_symlink) {
        out = canonicalize_local_path(e.id);
        if (out.empty()) out = e.id;
        return out;
    }
    if (root_str_ == canonical_root_) {
        out = e.id;
        return out;
    }
    if (e.id == root_str_) {
        out = canonical_root_;
        return out;
    }
    if (root_str_ == "/" && e.id.starts_with('/')) {
        out = e.id;
        return out;
    }
    if (e.id.size() > root_str_.size() && e.id.starts_with(root_str_) && e.id[root_str_.size()] == '/') {
        out.reserve(canonical_root_.size() + (e.id.size() - root_str_.size()));
        out.append(canonical_root_);
        out.append(e.id.substr(root_str_.size()));
        return out;
    }
    out = canonicalize_local_path(e.id);
    if (out.empty()) out = e.id;
    return out;
}

std::string LocalSource::parent_folder(std::string_view folder) const {
    const std::string f = strip_trailing_slashes(std::string(folder));
    if (f == root_str_ || !contains(f)) return {};
    return fs::path(f).parent_path().string();
}

std::vector<LibrarySource::Crumb> LocalSource::crumbs(std::string_view folder) const {
    std::vector<Crumb> out;
    out.push_back({display_name(), root_.string()});
    const fs::path cur(folder);
    if (cur == root_) return out;
    // Same rule the single-root scanner always used: components of relative(cur, root), unless
    // the folder is outside the root (a ".." path).
    std::error_code ec;
    const fs::path rel = fs::relative(cur, root_, ec);
    if (ec || rel.empty() || rel.native()[0] == '.') return out;
    fs::path accum = root_;
    for (const auto& part : rel) {
        if (part == ".") continue;
        accum /= part;
        out.push_back({part.string(), accum.string()});
    }
    return out;
}

namespace {

bool visit_entry(const fs::directory_entry& de, bool is_dir, bool is_file, bool is_symlink, EntryVisitor& visit) {
    const std::string path = de.path().string();
    const std::string name = de.path().filename().string();
    SourceEntry e;
    e.id = path;
    e.name = name;
    e.is_dir = is_dir;
    e.is_file = is_file;
    e.is_symlink = is_symlink;
    e.native = &de;
    return visit(e);
}

} // namespace

std::optional<std::string> LocalSource::parent_of_file(std::string_view playback_uri) const {
    if (playback_uri.empty() || playback_uri.front() != '/') return std::nullopt;
    return fs::path(playback_uri).parent_path().string();
}

bool LocalSource::visit_file(std::string_view playback_uri, EntryVisitor visit) {
    if (playback_uri.empty() || playback_uri.front() != '/') return false;
    std::error_code ec;
    const fs::directory_entry de(fs::path(playback_uri), ec);
    if (ec || !de.is_regular_file(ec) || ec) return false;
    std::error_code sec;
    const bool sym = de.is_symlink(sec);
    (void)visit_entry(de, /*is_dir=*/false, /*is_file=*/true, sym, visit);
    return true;
}

bool LocalSource::visit_history_key(std::string_view key, EntryVisitor visit) {
    // Local keys are canonical paths. Check against both root_str_ and canonical_root_.
    if (key.empty() || key.front() != '/' || !contains(fs::path(key).parent_path().string())) return false;
    return visit_file(key, visit);
}

void LocalSource::list(std::string_view folder, EntryVisitor visit) {
    std::error_code ec;
    for (const auto& de : fs::directory_iterator(fs::path(folder), fs::directory_options::skip_permission_denied, ec)) {
        std::error_code tec;
        if (de.is_symlink(tec)) continue;
        const bool is_dir = de.is_directory(tec);
        const bool is_file = !is_dir && de.is_regular_file(tec);
        if (!visit_entry(de, is_dir, is_file, /*is_symlink=*/false, visit)) return;
    }
}

void LocalSource::walk(std::string_view folder, std::size_t budget, EntryVisitor visit) {
    std::error_code ec;
    std::size_t visited = 0;
    for (const auto& de :
         fs::recursive_directory_iterator(fs::path(folder), fs::directory_options::skip_permission_denied, ec)) {
        if (++visited > budget) return;
        std::error_code tec;
        // is_regular_file follows symlinks; the iterator itself never descends into a
        // symlinked directory (follow_directory_symlink is not set).
        const bool is_sym = de.is_symlink(tec);
        const bool is_file = de.is_regular_file(tec);
        const bool is_dir = !is_file && !is_sym && de.is_directory(tec);
        if (!visit_entry(de, is_dir, is_file, is_sym, visit)) return;
    }
}

void LocalSource::fill_details(SourceEntry& e) {
    const auto* de = static_cast<const fs::directory_entry*>(e.native);
    std::error_code ec;
    if (de) {
        const auto ftime = de->last_write_time(ec);
        e.mtime_ns = ec ? 0 : std::chrono::duration_cast<std::chrono::nanoseconds>(ftime.time_since_epoch()).count();
        e.size = de->file_size(ec);
        if (ec) e.size = static_cast<uint64_t>(-1);
        return;
    }
    const fs::path p(e.id);
    const auto ftime = fs::last_write_time(p, ec);
    e.mtime_ns = ec ? 0 : std::chrono::duration_cast<std::chrono::nanoseconds>(ftime.time_since_epoch()).count();
    e.size = fs::file_size(p, ec);
    if (ec) e.size = static_cast<uint64_t>(-1);
}

std::unique_ptr<RangeReader> LocalSource::open_range(std::string_view playback_uri) {
    return FileRangeReader::open(fs::path(playback_uri));
}

} // namespace mpvx
