#pragma once

// Save-to-Drive transfer queue (docs/google-drive-spec.md §7.5, §7.7–7.10).
//
// Records persist in $XDG_STATE_HOME/mpvx/transfers.json (flock'd: a second mpvx instance shows
// them read-only). 1–3 executor threads run Direct (source GET → bounded ring → resumable upload),
// Staged (yt-dlp into staging/<id>/, then upload) and Copy (files.copy) transfers. Upload session
// URIs are persisted before any byte is sent, so an app restart resumes from Drive's confirmed
// offset. Media URLs are never persisted: a transfer re-resolves its page URL before each run.

#include "cloud/drive_api.hpp"
#include "cloud/ytdlp.hpp"

#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace mpvx::cloud {

namespace wire {
struct TransferRecord {
    std::string id;  // 128-bit random, hex
    std::string account;
    std::string folder_id;
    std::string folder_name;
    std::string playlist_folder;   // create this subfolder under folder_id first ("" = none)
    std::string page_url;          // or the Drive file id for copy
    std::vector<std::string> format_ids;
    std::string format;            // -f expression for the first resolution
    std::string kind{"direct"};    // "direct" | "staged" | "copy"
    std::string title;
    std::string ext;
    std::string source_key;
    std::string thumbnail;
    std::string state{"queued"};
    std::string session_uri;
    uint64_t total_bytes{0};
    uint64_t confirmed_bytes{0};
    bool accept_ranges{false};
    std::string error_code;
    std::string error_message;
    std::string drive_file_id;
    std::string web_view_link;
    int64_t attempts{0};
    int64_t not_before{0};
    int64_t created_at{0};
    int64_t updated_at{0};
    // Staging root this transfer uses ("" = the default one, as written by older versions).
    std::string staging_dir;
};
} // namespace wire

class TransferQueue {
public:
    struct Deps {
        std::filesystem::path state_dir;
        std::filesystem::path staging_dir;  // default; CloudPrefs::staging_dir overrides it
        std::function<std::shared_ptr<DriveApi>(const std::string& account)> api_for;
        std::function<std::optional<Account>(const std::string& account)> account;
        std::function<CloudPrefs()> prefs;
        std::function<Result<std::string>(const std::string& account)> ensure_mpvx_folder;
        std::function<YtdlpConfig(const std::string& url)> ytdlp;
        std::function<bool()> have_ffmpeg;
        std::function<void()> on_changed;
        std::function<void(const TransferView&)> on_finished;
        // A finished save: index the new file right away (§6.4); the change feed lags uploads.
        std::function<void(const std::string& account, const std::string& file_id)> on_uploaded;
        double backoff_scale{1.0};
        std::size_t chunk_size{8u << 20};  // multiple of 256 KiB (§7.7)
        bool start_workers{true};
    };

    explicit TransferQueue(Deps deps);
    ~TransferQueue();

    // Takes the file lock and loads transfers.json. start() and add() do it when needed; call it
    // before read_only(), which is only known once the file is open.
    void open();
    void start();
    void stop();  // final: the queue can't be started again

    // Queues a record; `info_json` (optional) is an already-resolved info dict for the first run.
    std::string add(wire::TransferRecord rec, std::string info_json = {});
    void pause(const std::string& id);
    void resume(const std::string& id);
    void cancel(const std::string& id);
    void retry(const std::string& id);
    void remove(const std::string& id);
    void poke();  // an account became Connected, prefs changed

    [[nodiscard]] std::vector<TransferView> views() const;
    [[nodiscard]] bool read_only() const noexcept { return read_only_; }
    [[nodiscard]] std::optional<wire::TransferRecord> record(const std::string& id) const;

private:
    struct Runtime {
        std::shared_ptr<std::atomic<bool>> cancel;  // null unless a worker is running it
        // What the user made of it while it was running, which it becomes when the worker has
        // stopped: "paused", "cancelled", or "queued" if it was resumed before that.
        std::string stop_state;
        uint64_t downloaded{0};
        uint64_t download_total{0};
        double speed{0};
        double eta{-1};
        bool preparing{false};
        std::vector<std::string> tail;
        std::string info_json;
    };

    void worker(std::stop_token st);
    void run(const std::string& id, std::shared_ptr<std::atomic<bool>> cancel);
    Result<void> execute(wire::TransferRecord& rec, const std::atomic<bool>& cancel);
    Result<void> run_direct(wire::TransferRecord& rec, const TransferPlan& plan, DriveApi& api, const std::atomic<bool>& cancel);
    Result<void> run_staged(wire::TransferRecord& rec, const TransferPlan& plan, DriveApi& api, const std::atomic<bool>& cancel);
    Result<void> run_copy(wire::TransferRecord& rec, DriveApi& api);
    Result<void> upload_file(wire::TransferRecord& rec, DriveApi& api, const std::filesystem::path& file,
                             const wire::UploadMeta& meta, const std::atomic<bool>& cancel);
    Result<std::string> resolve_folder(wire::TransferRecord& rec, DriveApi& api);
    // `thumb_file`: the cover yt-dlp wrote next to a staged video, preferred over rec.thumbnail.
    wire::UploadMeta make_meta(const wire::TransferRecord& rec, std::string_view ext, std::string_view webpage_url,
                               const std::filesystem::path& thumb_file = {});

    void update(const std::string& id, const std::function<void(wire::TransferRecord&)>& fn, bool persist = true);
    void open_locked();
    void save_locked(bool force);
    void load_locked();
    [[nodiscard]] TransferView view_locked(const wire::TransferRecord& r) const;
    [[nodiscard]] std::filesystem::path staging_for(const wire::TransferRecord& r) const;

    Deps d_;
    mutable std::mutex mu_;
    std::condition_variable_any cv_;
    std::vector<wire::TransferRecord> records_;
    std::map<std::string, Runtime> runtime_;
    std::map<std::string, std::string> playlist_folders_;  // "<parent>/<name>" → created folder id
    std::chrono::steady_clock::time_point last_save_{};
    std::atomic<bool> read_only_{false};
    int lock_fd_{-1};
    std::vector<std::jthread> workers_;
    bool opened_{false};  // transfers.json is loaded: only then may it be rewritten
    bool started_{false};
    bool stopped_{false};
};

[[nodiscard]] TransferState transfer_state_from(std::string_view s);

} // namespace mpvx::cloud
