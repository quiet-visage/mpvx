#pragma once

// A plugin that provides videos (docs/plugin-system-spec.md §8, §9): its library folders, the
// mirror of what is in them, and its open files. Everything the library and mpv need from it.
// Also stands for a plugin that is turned off or isn't installed, whose folders the user still has
// (§12.3). Any thread, unless it says otherwise.

#include "mpvx/library_source.hpp"
#include "mpvx/plugin.hpp"
#include "plugin/remote_index.hpp"
#include "plugin/remote_stream.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mpvx::plugin {

inline constexpr std::size_t kMaxThumbnail = 8u << 20;
inline constexpr std::chrono::seconds kOpenDeadline{10};  // source.open and source.renew
inline constexpr std::chrono::seconds kThumbnailDeadline{5};

// A library folder, as the plugin describes it (§9.1).
struct RemoteRoot {
    enum class State : std::uint8_t { Ready, Connecting, Offline, NeedsSignIn, Missing } state{State::Connecting};
    std::string uri, space, folder, name, detail, message;
    std::optional<ErrorAction> action;
    friend bool operator==(const RemoteRoot&, const RemoteRoot&) = default;
};
enum class RemotePresence : std::uint8_t { Usable, Off, NotInstalled };

struct RemoteFileInfo {
    std::string name;
    std::shared_ptr<RemoteFile> file;
};

class RemoteProvider : public std::enable_shared_from_this<RemoteProvider> {
public:
    struct Setup {
        std::string id;  // of the plugin
        std::filesystem::path cache_dir;  // ".../plugins/<id>", outside of what the plugin can see
        bool allow_loopback_http{false};
        double time_scale{1.0};
        std::function<bool()> metered{};                         // the connection costs money. Empty: it never does.
        std::shared_ptr<const std::atomic<bool>> closing{};      // mpvx is quitting: ends what has no reader to cancel it
    };
    // Sends a request to the plugin, starting it if necessary, and waits for the answer. Not on T9.
    // `running` is false if it couldn't be asked, because it isn't running.
    struct Reply {
        Result<Json> result;
        bool running{true};
    };
    using Ask = std::function<Reply(std::string method, Json params, std::chrono::milliseconds deadline, const std::atomic<bool>* cancel)>;

    RemoteProvider(Setup setup, Ask ask);

    [[nodiscard]] const std::string& id() const noexcept { return setup_.id; }
    [[nodiscard]] std::string name() const;  // the ID until use_manifest()
    [[nodiscard]] RemoteIndex& index() noexcept { return index_; }
    [[nodiscard]] const RemoteIndex& index() const noexcept { return index_; }

    void use_manifest(std::string name, std::vector<std::string> stream_hosts);
    bool set_presence(RemotePresence p);  // true if that is a change
    [[nodiscard]] RemotePresence presence() const;
    // Reads the mirror and the descriptions of the last session. Takes a while with a large library.
    void load();
    // Replaces the descriptions, and saves them.
    void set_roots(std::vector<RemoteRoot> roots);
    // A folder that the last message didn't mention is Missing. Before the first one, what the
    // last session knew is Connecting.
    [[nodiscard]] RemoteRoot root(std::string_view uri) const;
    [[nodiscard]] std::vector<RemoteRoot> roots() const;
    void stopped();  // the plugin isn't running any more: its folders are Connecting again
    // What is wrong with the folders of a space although the plugin says they are fine. "" = nothing.
    // False if that isn't new.
    bool set_problem(std::string_view space, std::string message);
    void set_frame_grabs(bool allowed) { frame_grabs_ = allowed; }
    // Whether mpvx may load parts of a video that nobody is watching (§10.6). Can wait for the system.
    [[nodiscard]] bool frame_grabs() const { return frame_grabs_ && !(setup_.metered && setup_.metered()); }

    // source.open. Blocking.
    [[nodiscard]] Result<RemoteFileInfo> open(std::string_view uri, const std::atomic<bool>* cancel = nullptr);
    // source.thumbnail, and the picture that it names. Blocking.
    [[nodiscard]] std::optional<std::string> thumbnail(std::string_view uri, std::uint32_t max_dim);

private:
    [[nodiscard]] Result<Renewal> renew(const RenewRequest& r, const std::atomic<bool>* cancel);
    [[nodiscard]] std::filesystem::path roots_file() const { return setup_.cache_dir / "roots.json"; }
    [[nodiscard]] std::vector<std::string> stream_hosts() const;

    const Setup setup_;
    const Ask ask_;
    RemoteIndex index_;
    std::atomic<bool> frame_grabs_{true};
    mutable std::mutex mu_;
    std::string name_;
    std::vector<std::string> stream_hosts_;
    std::map<std::string, RemoteRoot, std::less<>> roots_;
    std::map<std::string, std::string, std::less<>> problems_;  // by space
    bool described_{false};  // by the plugin, in this session
    RemotePresence presence_{RemotePresence::Usable};
};

// One library folder of such a plugin (§9.3). Reads the mirror only; nothing here waits for the
// plugin but open_range(), thumbnail_bytes() and sidecar_cover_bytes(), which the thumbnail
// worker calls.
class RemoteSource final : public LibrarySource {
public:
    RemoteSource(std::shared_ptr<RemoteProvider> provider, std::string root_uri, RemoteUri root);

    [[nodiscard]] const std::string& root_uri() const noexcept override { return root_uri_; }
    [[nodiscard]] std::string display_name() const override;
    [[nodiscard]] SourceIcon icon() const noexcept override { return SourceIcon::Cloud; }
    [[nodiscard]] SourceAvailability availability() const override;
    [[nodiscard]] bool contains(std::string_view folder) const override;
    [[nodiscard]] std::string parent_folder(std::string_view folder) const override;
    [[nodiscard]] std::vector<Crumb> crumbs(std::string_view folder) const override;
    void list(std::string_view folder, EntryVisitor visit) override;
    void walk(std::string_view folder, std::size_t budget, EntryVisitor visit) override;
    void fill_details(SourceEntry& e) override;
    [[nodiscard]] std::string folder_of(const SourceEntry& e) const override;
    [[nodiscard]] std::string playback_uri(const SourceEntry& e) const override;
    [[nodiscard]] std::string history_key(const SourceEntry& e) const override;
    [[nodiscard]] std::unique_ptr<RangeReader> open_range(std::string_view playback_uri) override;
    [[nodiscard]] bool serves(std::string_view playback_uri) const override;
    [[nodiscard]] std::optional<std::string> parent_of_file(std::string_view playback_uri) const override;
    bool visit_file(std::string_view playback_uri, EntryVisitor visit) override;
    bool visit_history_key(std::string_view key, EntryVisitor visit) override;
    [[nodiscard]] std::optional<std::string> thumbnail_bytes(std::string_view playback_uri, std::uint32_t max_dim = 320) override;
    [[nodiscard]] std::optional<std::string> sidecar_cover_bytes(std::string_view playback_uri) override;
    [[nodiscard]] bool allow_frame_grab() const override;
    [[nodiscard]] bool remote_ready() const override;
    [[nodiscard]] std::string tooltip() const override;

private:
    [[nodiscard]] std::string root_folder() const;  // the node; "" if it isn't known yet
    [[nodiscard]] std::optional<std::string> folder_id(std::string_view folder) const;
    // From a folder up to the root, without the root. nullopt if it isn't in this source.
    [[nodiscard]] std::optional<std::vector<Node>> path(std::string_view folder) const;
    [[nodiscard]] std::optional<Node> file_node(std::string_view playback_uri) const;
    [[nodiscard]] std::vector<Node> children(std::string_view id) const;

    const std::shared_ptr<RemoteProvider> provider_;
    const std::string root_uri_;
    const RemoteUri root_;
};

// Subtitle files next to a video in the mirror whose names start like the video's.
[[nodiscard]] std::vector<std::string> sidecar_subtitles(const RemoteIndex& index, const RemoteUri& video);

} // namespace mpvx::plugin
