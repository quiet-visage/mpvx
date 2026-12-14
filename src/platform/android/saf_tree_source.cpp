// SafTreeSource (docs/android-port-spec.md §6.2): a LibrarySource over a Storage Access
// Framework tree (ACTION_OPEN_DOCUMENT_TREE with a persisted grant), enumerated through
// DocumentsContract in MpvxActivity. The library service is unchanged: folders and files are
// named by their tree document URIs,
//   root:    content://<authority>/tree/<tree-id>
//   entries: content://<authority>/tree/<tree-id>/document/<document-id>
// which openFileDescriptor accepts, so they are also the playback URIs. Watch-history keys are
// content_media_key() of the playback URI (content://<authority>/<document-id>, §6.4).
#include "android_platform.hpp"
#include "jni_bridge.hpp"

#include "mpvx/library_source.hpp"
#include "mpvx/watch_history.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <print>
#include <unordered_map>

namespace mpvx::platform::android {

namespace {

constexpr char kSep = '\x1f'; // field separator of the rows MpvxActivity returns

// One document row: uri, name, mime, size, mtime (ms), document id.
struct Row {
    std::string uri;
    std::string name;
    std::string mime;
    uint64_t size{0};
    int64_t mtime_ms{0};
    bool is_dir() const { return mime == "vnd.android.document/directory"; }
};

std::optional<Row> parse_row(std::string_view line) {
    std::string_view f[6];
    std::size_t n = 0;
    while (n < 6) {
        const auto p = line.find(kSep);
        f[n++] = line.substr(0, p);
        if (p == std::string_view::npos) break;
        line.remove_prefix(p + 1);
    }
    if (n < 5 || f[0].empty()) return std::nullopt;
    Row r{.uri = std::string(f[0]), .name = std::string(f[1]), .mime = std::string(f[2]), .size = 0, .mtime_ms = 0};
    r.size = std::strtoull(std::string(f[3]).c_str(), nullptr, 10);
    r.mtime_ms = std::strtoll(std::string(f[4]).c_str(), nullptr, 10);
    return r;
}

std::vector<Row> call_rows(const char* method, std::string_view a, std::string_view b) {
    std::vector<Row> rows;
    JNIEnv* env = jni::env();
    if (env == nullptr) return rows;
    jstring ja = jni::to_jstring(env, a);
    jstring jb = jni::to_jstring(env, b);
    for (const auto& line : jni::call_string_array(method, "(Ljava/lang/String;Ljava/lang/String;)[Ljava/lang/String;", ja, jb)) {
        if (auto r = parse_row(line)) rows.push_back(std::move(*r));
    }
    env->DeleteLocalRef(ja);
    env->DeleteLocalRef(jb);
    return rows;
}

std::optional<std::string> call_str1(const char* method, std::string_view a) {
    JNIEnv* env = jni::env();
    if (env == nullptr) return std::nullopt;
    jstring ja = jni::to_jstring(env, a);
    auto out = jni::call_string(method, "(Ljava/lang/String;)Ljava/lang/String;", ja);
    env->DeleteLocalRef(ja);
    return out;
}

// "content://<authority>/tree/<tree-id>" of any URI below a tree, or "".
std::string tree_root_of(std::string_view uri) {
    constexpr std::string_view scheme = "content://";
    if (!uri.starts_with(scheme)) return {};
    const auto slash = uri.find('/', scheme.size());
    if (slash == std::string_view::npos || uri.substr(slash, 6) != "/tree/") return {};
    const auto end = uri.find('/', slash + 6);
    return std::string(uri.substr(0, end));
}

class FdRangeReader final : public RangeReader {
public:
    FdRangeReader(int fd, uint64_t size) : fd_(fd), size_(size) {}
    ~FdRangeReader() override { ::close(fd_); }
    FdRangeReader(const FdRangeReader&) = delete;
    FdRangeReader& operator=(const FdRangeReader&) = delete;

    std::optional<std::size_t> read_at(uint64_t offset, std::span<std::byte> out) override {
        std::size_t done = 0;
        while (done < out.size()) {
            const ssize_t n = ::pread64(fd_, out.data() + done, out.size() - done, static_cast<off64_t>(offset + done));
            if (n < 0) {
                if (errno == EINTR) continue;
                return std::nullopt;
            }
            if (n == 0) break;
            done += static_cast<std::size_t>(n);
        }
        return done;
    }
    uint64_t size() const noexcept override { return size_; }

private:
    int fd_;
    uint64_t size_;
};

class SafTreeSource final : public LibrarySource {
public:
    explicit SafTreeSource(std::string root) : root_(std::move(root)) {
        const auto auth_end = root_.find('/', std::string_view("content://").size());
        authority_prefix_ = root_.substr(0, auth_end + 1); // "content://<authority>/"
    }

    const std::string& root_uri() const noexcept override { return root_; }

    std::string display_name() const override {
        std::lock_guard lock(mutex_);
        if (name_.empty()) name_ = call_str1("documentName", root_).value_or("Folder");
        return name_;
    }

    SourceIcon icon() const noexcept override { return SourceIcon::Folder; }

    SourceAvailability availability() const override {
        // Asked often by the scanner and the UI; the answer changes only when the user revokes
        // the grant or ejects the volume.
        const auto now = std::chrono::steady_clock::now();
        std::lock_guard lock(mutex_);
        if (now - availability_at_ > std::chrono::seconds(5)) {
            JNIEnv* env = jni::env();
            bool ok = false;
            if (env != nullptr) {
                jstring j = jni::to_jstring(env, root_);
                ok = jni::call_bool("treeAvailable", "(Ljava/lang/String;)Z", j);
                env->DeleteLocalRef(j);
            }
            availability_ = ok ? SourceAvailability::Ready : SourceAvailability::Missing;
            availability_at_ = now;
        }
        return availability_;
    }

    bool contains(std::string_view folder) const override {
        return folder == root_ || (folder.starts_with(root_) && folder.substr(root_.size()).starts_with("/document/"));
    }

    std::string parent_folder(std::string_view folder) const override {
        if (folder == root_ || !contains(folder)) return {};
        {
            std::lock_guard lock(mutex_);
            if (auto it = parents_.find(std::string(folder)); it != parents_.end()) return it->second.parent;
        }
        const auto chain = crumbs(folder);
        return chain.size() >= 2 ? chain[chain.size() - 2].folder : root_;
    }

    std::vector<Crumb> crumbs(std::string_view folder) const override {
        if (!contains(folder)) return {};
        std::vector<Crumb> out;
        if (folder == root_) {
            out.push_back({display_name(), root_});
            return out;
        }
        // DocumentsContract.findDocumentPath: root first, `folder` last.
        for (const Row& r : call_rows("documentPath", root_, folder)) out.push_back({r.name, r.uri});
        if (out.empty() || out.front().folder != root_) out.insert(out.begin(), Crumb{display_name(), root_});
        return out;
    }

    void list(std::string_view folder, EntryVisitor visit) override {
        if (!contains(folder)) return;
        const std::string parent(folder);
        for (Row& r : call_rows("listChildren", root_, folder)) {
            remember(r, parent);
            SourceEntry e = entry_for(r);
            if (!visit(e)) return;
        }
    }

    void walk(std::string_view folder, std::size_t budget, EntryVisitor visit) override {
        std::vector<std::string> stack{std::string(folder)};
        std::size_t seen = 0;
        while (!stack.empty() && seen < budget) {
            const std::string cur = std::move(stack.back());
            stack.pop_back();
            std::vector<std::string> subdirs;
            bool stop = false;
            for (Row& r : call_rows("listChildren", root_, cur)) {
                if (seen++ >= budget) break;
                remember(r, cur);
                SourceEntry e = entry_for(r);
                if (!visit(e)) {
                    stop = true;
                    break;
                }
                if (r.is_dir()) subdirs.push_back(r.uri);
            }
            if (stop) return;
            // Depth first, in listing order.
            for (auto it = subdirs.rbegin(); it != subdirs.rend(); ++it) stack.push_back(std::move(*it));
        }
    }

    // Size and time come with the listing.
    void fill_details(SourceEntry& /*e*/) override {}

    std::string folder_of(const SourceEntry& e) const override { return std::string(e.id); }
    std::string playback_uri(const SourceEntry& e) const override { return std::string(e.id); }
    std::string history_key(const SourceEntry& e) const override { return history_key_for(e.id); }

    std::unique_ptr<RangeReader> open_range(std::string_view playback_uri) override {
        const int fd = open_content_fd(playback_uri);
        if (fd < 0) return nullptr;
        struct stat64 st{};
        if (::fstat64(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
            ::close(fd);
            return nullptr;
        }
        return std::make_unique<FdRangeReader>(fd, static_cast<uint64_t>(st.st_size));
    }

    std::optional<std::string> parent_of_file(std::string_view playback_uri) const override {
        if (!contains(playback_uri)) return std::nullopt;
        const std::string p = parent_folder(playback_uri);
        return p.empty() ? std::nullopt : std::optional<std::string>(p);
    }

    bool visit_file(std::string_view playback_uri, EntryVisitor visit) override {
        if (!contains(playback_uri) || playback_uri == root_) return false;
        auto rows = call_rows("documentInfo", root_, playback_uri);
        if (rows.empty() || rows.front().is_dir()) return false;
        SourceEntry e = entry_for(rows.front());
        visit(e);
        return true;
    }

    bool visit_history_key(std::string_view key, EntryVisitor visit) override {
        // content://<authority>/<document-id> -> this tree's document URI for that id.
        if (!key.starts_with(authority_prefix_)) return false;
        const std::string_view doc = key.substr(authority_prefix_.size());
        if (doc.empty() || doc.contains('/')) return false;
        return visit_file(root_ + "/document/" + std::string(doc), visit);
    }

    bool serves(std::string_view playback_uri) const override { return contains(playback_uri); }

private:
    struct Node {
        std::string parent;
    };

    void remember(const Row& r, const std::string& parent) {
        if (!r.is_dir()) return;
        std::lock_guard lock(mutex_);
        parents_[r.uri] = Node{parent};
    }

    static SourceEntry entry_for(const Row& r) {
        SourceEntry e;
        e.id = r.uri;
        e.name = r.name;
        e.is_dir = r.is_dir();
        e.is_file = !e.is_dir;
        e.video = r.mime.starts_with("video/");
        e.size = r.size;
        e.mtime_ns = r.mtime_ms * 1'000'000;
        return e;
    }

    std::string root_;
    std::string authority_prefix_;
    mutable std::mutex mutex_;
    mutable std::string name_;
    mutable SourceAvailability availability_{SourceAvailability::Ready};
    mutable std::chrono::steady_clock::time_point availability_at_{};
    mutable std::unordered_map<std::string, Node> parents_;
};

} // namespace

std::shared_ptr<LibrarySource> make_saf_tree_source(std::string_view uri) {
    std::string root = tree_root_of(uri);
    if (root.empty()) return nullptr;
    return std::make_shared<SafTreeSource>(std::move(root));
}

} // namespace mpvx::platform::android
