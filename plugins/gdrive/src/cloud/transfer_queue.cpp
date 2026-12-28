#include "cloud/transfer_queue.hpp"

#include "cloud/json.hpp"
#include "cloud/oauth.hpp"
#include "sdk/files.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <deque>
#include <fstream>
#include <random>
#include <sstream>

namespace mpvx::cloud {

namespace wire {
struct TransfersFile {
    int64_t version{1};
    std::vector<TransferRecord> transfers;
};
} // namespace wire

namespace {

int64_t now_s() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string new_id() {
    thread_local std::mt19937_64 rng{std::random_device{}()};
    return std::format("{:016x}{:016x}", rng(), rng());
}

bool transient(const Error& e) {
    return e.code == ErrorCode::Network || e.code == ErrorCode::Timeout || e.code == ErrorCode::RateLimited ||
           (e.code == ErrorCode::Http && e.http_status >= 500);
}

uint64_t free_bytes(const std::filesystem::path& dir) {
    struct statvfs s{};
    if (::statvfs(dir.c_str(), &s) != 0) return UINT64_MAX;
    return static_cast<uint64_t>(s.f_bavail) * s.f_frsize;
}

std::string read_small(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

} // namespace

TransferState transfer_state_from(std::string_view s) {
    if (s == "resolving") return TransferState::Resolving;
    if (s == "downloading") return TransferState::Downloading;
    if (s == "uploading") return TransferState::Uploading;
    if (s == "paused") return TransferState::Paused;
    if (s == "failed") return TransferState::Failed;
    if (s == "done") return TransferState::Done;
    if (s == "cancelled") return TransferState::Cancelled;
    return TransferState::Queued;
}

TransferQueue::TransferQueue(Deps deps) : d_(std::move(deps)) {}

TransferQueue::~TransferQueue() { stop(); }

std::filesystem::path TransferQueue::staging_for(const wire::TransferRecord& r) const {
    // The directory name is the opaque ID, never the title (§7.5.2, §10.8).
    return (r.staging_dir.empty() ? d_.staging_dir : std::filesystem::path(r.staging_dir)) / r.id;
}

void TransferQueue::load_locked() {
    auto f = json::read<wire::TransfersFile>(read_small(d_.state_dir / "transfers.json"));
    records_.clear();
    if (!f) return;
    const int64_t week_ago = now_s() - 7 * 24 * 3600;
    for (auto& r : f->transfers) {
        if (r.id.empty() || r.id.find_first_not_of("0123456789abcdef") != std::string::npos) continue;
        const TransferState s = transfer_state_from(r.state);
        if (s == TransferState::Done) continue;  // session-only; files written before that still list them
        if (s == TransferState::Cancelled && r.updated_at < week_ago) continue;  // pruned
        records_.push_back(std::move(r));
    }
}

void TransferQueue::save_locked(bool force) {
    // Never before the file was loaded: that would replace the saved transfers with an empty list.
    if (!opened_ || read_only_) return;
    const auto now = std::chrono::steady_clock::now();
    if (!force && now - last_save_ < std::chrono::seconds(2)) return;  // progress: at most every 2 s
    last_save_ = now;
    wire::TransfersFile f;
    // Finished saves are shown for this session only; the file keeps what can still be resumed,
    // retried or inspected.
    for (const auto& r : records_) {
        if (transfer_state_from(r.state) != TransferState::Done) f.transfers.push_back(r);
    }
    std::error_code ec;
    std::filesystem::create_directories(d_.state_dir, ec);
    (void)sdk::write_private_file(d_.state_dir / "transfers.json", json::write(f));
}

void TransferQueue::open() {
    std::lock_guard lock(mu_);
    open_locked();
}

void TransferQueue::open_locked() {
    if (opened_ || stopped_) return;
    opened_ = true;
    std::error_code ec;
    std::filesystem::create_directories(d_.state_dir, ec);
    lock_fd_ = ::open((d_.state_dir / "transfers.json.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    read_only_ = lock_fd_ < 0 || ::flock(lock_fd_, LOCK_EX | LOCK_NB) != 0;
    load_locked();
}

void TransferQueue::start() {
    std::lock_guard lock(mu_);
    if (started_ || stopped_) return;
    started_ = true;
    open_locked();
    if (read_only_) return;  // "Transfers are managed by another mpvx window."
    const bool resume = d_.prefs ? d_.prefs().resume_transfers_on_start : true;
    for (auto& r : records_) {
        const TransferState s = transfer_state_from(r.state);
        // Cut off by a crash (still in a running state) or by a normal quit (run() stored it as
        // paused + "interrupted"). A pause by the user has error_code "user" and stays.
        if (s == TransferState::Resolving || s == TransferState::Downloading || s == TransferState::Uploading ||
            (s == TransferState::Paused && r.error_code == "interrupted")) {
            r.state = resume ? "queued" : "paused";
            r.error_code = resume ? "" : "interrupted";
        }
    }
    save_locked(true);
    if (!d_.start_workers) return;
    const int n = std::clamp(d_.prefs ? d_.prefs().max_active_transfers : 1, 1, 3);
    for (int i = 0; i < n; ++i) workers_.emplace_back([this](std::stop_token st) { worker(st); });
}

void TransferQueue::stop() {
    {
        std::lock_guard lock(mu_);
        stopped_ = true;
        for (auto& [id, rt] : runtime_) {
            if (rt.cancel) rt.cancel->store(true);  // reset to null once a run has finished
        }
    }
    for (auto& w : workers_) w.request_stop();
    cv_.notify_all();
    workers_.clear();
    std::lock_guard lock(mu_);
    // Interrupted transfers become Paused/Queued at next start; persist positions now.
    save_locked(true);
    if (lock_fd_ >= 0) {
        ::close(lock_fd_);
        lock_fd_ = -1;
    }
    opened_ = false;  // another instance may own the file from here on
}

std::string TransferQueue::add(wire::TransferRecord rec, std::string info_json) {
    std::string id;
    {
        std::lock_guard lock(mu_);
        open_locked();
        if (!opened_ || read_only_) return id;
        rec.id = new_id();
        rec.state = "queued";
        rec.created_at = rec.updated_at = now_s();
        id = rec.id;
        records_.push_back(std::move(rec));
        runtime_[id].info_json = std::move(info_json);
        save_locked(true);
    }
    cv_.notify_all();
    if (d_.on_changed) d_.on_changed();
    return id;
}

void TransferQueue::update(const std::string& id, const std::function<void(wire::TransferRecord&)>& fn, bool persist) {
    {
        std::lock_guard lock(mu_);
        auto it = std::ranges::find(records_, id, &wire::TransferRecord::id);
        if (it == records_.end()) return;
        const std::string before = it->state;
        fn(*it);
        it->updated_at = now_s();
        if (persist) save_locked(it->state != before);
    }
    if (d_.on_changed) d_.on_changed();
}

void TransferQueue::pause(const std::string& id) {
    {
        std::lock_guard lock(mu_);
        auto it = std::ranges::find(records_, id, &wire::TransferRecord::id);
        if (it == records_.end()) return;
        const TransferState s = transfer_state_from(it->state);
        if (s == TransferState::Done || s == TransferState::Cancelled || s == TransferState::Failed) return;
        it->state = "paused";
        it->error_code = "user";
        if (auto rt = runtime_.find(id); rt != runtime_.end() && rt->second.cancel) {
            rt->second.stop_state = "paused";
            rt->second.cancel->store(true);
        }
        save_locked(true);
    }
    if (d_.on_changed) d_.on_changed();
}

void TransferQueue::resume(const std::string& id) {
    update(id, [this](wire::TransferRecord& r) {
        const auto rt = runtime_.find(r.id);
        const bool ending = rt != runtime_.end() && rt->second.cancel && rt->second.stop_state == "paused";
        if (!ending && transfer_state_from(r.state) != TransferState::Paused) return;
        r.state = "queued";
        r.error_code.clear();
        r.not_before = 0;
        if (ending) rt->second.stop_state = "queued";
    });
    cv_.notify_all();
}

void TransferQueue::retry(const std::string& id) {
    update(id, [](wire::TransferRecord& r) {
        if (transfer_state_from(r.state) == TransferState::Failed) {
            r.state = "queued";
            r.attempts = 0;
            r.not_before = 0;
            r.error_code.clear();
            r.error_message.clear();
        }
    });
    cv_.notify_all();
}

void TransferQueue::cancel(const std::string& id) {
    bool running = false;
    std::filesystem::path staging;
    {
        std::lock_guard lock(mu_);
        auto it = std::ranges::find(records_, id, &wire::TransferRecord::id);
        if (it == records_.end()) return;
        staging = staging_for(*it);
        it->state = "cancelled";
        it->updated_at = now_s();
        if (auto rt = runtime_.find(id); rt != runtime_.end() && rt->second.cancel) {
            rt->second.stop_state = "cancelled";
            rt->second.cancel->store(true);
            running = true;
        }
        save_locked(true);
    }
    if (!running) {
        std::error_code ec;
        std::filesystem::remove_all(staging, ec);
    }
    if (d_.on_changed) d_.on_changed();
}

void TransferQueue::remove(const std::string& id) {
    std::filesystem::path staging;
    {
        std::lock_guard lock(mu_);
        auto it = std::ranges::find(records_, id, &wire::TransferRecord::id);
        if (it == records_.end()) return;
        const TransferState s = transfer_state_from(it->state);
        if (s != TransferState::Done && s != TransferState::Cancelled && s != TransferState::Failed) return;
        staging = staging_for(*it);
        records_.erase(it);
        runtime_.erase(id);
        save_locked(true);
    }
    std::error_code ec;
    std::filesystem::remove_all(staging, ec);
    if (d_.on_changed) d_.on_changed();
}

void TransferQueue::poke() { cv_.notify_all(); }

std::optional<wire::TransferRecord> TransferQueue::record(const std::string& id) const {
    std::lock_guard lock(mu_);
    auto it = std::ranges::find(records_, id, &wire::TransferRecord::id);
    if (it == records_.end()) return std::nullopt;
    return *it;
}

TransferView TransferQueue::view_locked(const wire::TransferRecord& r) const {
    TransferView v;
    v.id = r.id;
    v.title = r.title.empty() ? r.page_url : r.title;
    v.account = r.account;
    if (d_.account) {
        if (auto a = d_.account(r.account)) v.account_email = a->email;
    }
    v.folder_name = r.folder_name.empty() ? std::string("mpvx") : r.folder_name;
    if (!r.playlist_folder.empty()) v.folder_name += " › " + r.playlist_folder;
    v.kind = r.kind == "staged" ? TransferKind::Staged : r.kind == "copy" ? TransferKind::Copy : TransferKind::Direct;
    v.state = transfer_state_from(r.state);
    v.total_bytes = r.total_bytes;
    v.done_bytes = r.confirmed_bytes;
    v.error_message = r.error_message;
    v.drive_file_id = r.drive_file_id;
    v.web_view_link = r.web_view_link;
    v.thumbnail_url = r.thumbnail;
    v.updated_at = r.updated_at;
    if (auto rt = runtime_.find(r.id); rt != runtime_.end()) {
        v.preparing = rt->second.preparing;
        v.speed_bps = rt->second.speed;
        v.eta_s = rt->second.eta;
        if (rt->second.preparing) {
            v.done_bytes = rt->second.downloaded;
            v.total_bytes = rt->second.download_total;
        }
        for (const auto& l : rt->second.tail) v.diagnostic += l + "\n";
    }
    return v;
}

std::vector<TransferView> TransferQueue::views() const {
    std::lock_guard lock(mu_);
    std::vector<TransferView> out;
    for (const auto& r : records_) out.push_back(view_locked(r));
    return out;
}

void TransferQueue::worker(std::stop_token st) {
    const auto waits = [this](const wire::TransferRecord& r, int64_t now) {
        if (r.state != "queued" || r.not_before > now) return false;
        const auto rt = runtime_.find(r.id);
        return rt == runtime_.end() || !rt->second.cancel;  // its last run may still be ending
    };
    // Paused below, until the account can be used again.
    const auto signed_out = [](const wire::TransferRecord& r) { return r.state == "paused" && r.error_code == "needs_sign_in"; };
    while (!st.stop_requested()) {
        std::string id;
        bool changed = false;
        std::shared_ptr<std::atomic<bool>> cancel;
        {
            std::unique_lock lock(mu_);
            cv_.wait_for(lock, st, std::chrono::seconds(5), [&] {
                const int64_t now = now_s();
                for (const auto& r : records_) {
                    if (!waits(r, now) && !signed_out(r)) continue;
                    const auto a = d_.account ? d_.account(r.account) : std::nullopt;
                    if (a && a->state == AccountState::Connected) return true;
                }
                return false;
            });
            if (st.stop_requested()) return;
            const int64_t now = now_s();
            for (auto& r : records_) {
                const bool was_signed_out = signed_out(r);
                if (!was_signed_out && !waits(r, now)) continue;
                const auto a = d_.account ? d_.account(r.account) : std::nullopt;
                if (!a) continue;
                if (a->state == AccountState::NeedsSignIn && !was_signed_out) {
                    r.state = "paused";
                    r.error_code = "needs_sign_in";
                    r.error_message = std::format("{} needs to sign in again.", a->email);
                    changed = true;
                }
                if (a->state != AccountState::Connected) continue;
                if (was_signed_out) {
                    r.state = "queued";
                    r.error_code.clear();
                    r.error_message.clear();
                    changed = true;
                }
                if (!id.empty()) continue;  // the next worker, or the next round
                id = r.id;
                r.state = "resolving";
                auto& rt = runtime_[id];
                rt.cancel = std::make_shared<std::atomic<bool>>(false);
                rt.stop_state.clear();
                cancel = rt.cancel;
                changed = true;
            }
            if (changed) save_locked(true);
        }
        if (changed && d_.on_changed) d_.on_changed();
        if (!id.empty()) run(id, std::move(cancel));
    }
}

void TransferQueue::run(const std::string& id, std::shared_ptr<std::atomic<bool>> cancel) {
    auto rec = record(id);
    if (!rec) return;
    auto r = execute(*rec, *cancel);
    std::optional<TransferView> finished;
    std::string uploaded_account;
    std::string uploaded_file;
    {
        std::lock_guard lock(mu_);
        auto it = std::ranges::find(records_, id, &wire::TransferRecord::id);
        if (it == records_.end()) return;
        std::string stop_state;
        if (auto rt = runtime_.find(id); rt != runtime_.end()) stop_state = rt->second.stop_state;
        // Keep what execute() learned (session URI, offsets, ids), then decide the state.
        const std::string current_state = it->state;
        *it = std::move(*rec);
        if (!stop_state.empty()) {
            it->state = stop_state;  // chosen by the user
            if (stop_state == "queued") it->not_before = 0;
        } else if (r) {
            it->state = "done";
            it->error_code.clear();
            it->error_message.clear();
            uploaded_account = it->account;
            uploaded_file = it->drive_file_id;
        } else if (r.error().code == ErrorCode::Cancelled) {
            it->state = current_state == "cancelled" ? "cancelled" : "paused";
            if (it->error_code.empty()) it->error_code = "interrupted";
        } else if (transient(r.error()) && it->attempts < 5) {
            ++it->attempts;
            // 10 s → 10 min (§7.10).
            const auto delay = std::clamp<int64_t>(static_cast<int64_t>(10 * std::pow(4.0, static_cast<double>(it->attempts - 1)) *
                                                                       d_.backoff_scale),
                                                   0, 600);
            it->not_before = now_s() + delay;
            it->state = "queued";
            it->error_message = r.error().message;
        } else {
            it->state = "failed";
            it->error_code = r.error().reason.empty() ? std::to_string(static_cast<int>(r.error().code)) : r.error().reason;
            it->error_message = r.error().message;
        }
        if (it->state == "paused" && it->error_code == "staging_low_space") it->error_message = "Paused: the staging folder is almost full.";
        it->updated_at = now_s();
        if (it->state == "cancelled") {
            std::error_code ec;
            std::filesystem::remove_all(staging_for(*it), ec);
        }
        if (it->state == "done") {
            std::error_code ec;
            std::filesystem::remove_all(staging_for(*it), ec);  // only after Done (§7.5.2)
        }
        if (it->state == "done" || it->state == "failed") finished = view_locked(*it);
        if (auto rt = runtime_.find(id); rt != runtime_.end()) {
            rt->second.preparing = false;
            rt->second.speed = 0;
            rt->second.cancel.reset();
            rt->second.stop_state.clear();
            rt->second.info_json.clear();
        }
        save_locked(true);
    }
    cv_.notify_all();
    if (d_.on_changed) d_.on_changed();
    if (finished && d_.on_finished) d_.on_finished(*finished);
    if (!uploaded_account.empty() && d_.on_uploaded) d_.on_uploaded(uploaded_account, uploaded_file);
}

namespace {

// Drive's limit for contentHints.thumbnail is 2 MB, and the image is sent base64url-encoded
// (4/3 larger): 1.5 MB raw keeps the encoded hint within it. Only JPEG is sent.
constexpr std::size_t kMaxThumbnailHint = 1'500'000;

std::optional<wire::ContentHints> jpeg_thumbnail_hint(const std::string& bytes) {
    if (bytes.size() <= 3 || bytes.size() > kMaxThumbnailHint || static_cast<unsigned char>(bytes[0]) != 0xFF ||
        static_cast<unsigned char>(bytes[1]) != 0xD8) {
        return std::nullopt;
    }
    return wire::ContentHints{wire::ThumbnailHint{oauth::base64url(bytes), "image/jpeg"}};
}

} // namespace

wire::UploadMeta TransferQueue::make_meta(const wire::TransferRecord& rec, std::string_view ext, std::string_view webpage_url,
                                          const std::filesystem::path& thumb_file) {
    wire::UploadMeta m;
    m.name = sanitize_drive_name(rec.title, ext);
    m.mimeType = mime_for_ext(ext);
    if (!rec.folder_id.empty()) m.parents = std::vector<std::string>{rec.folder_id};
    if (!webpage_url.empty()) m.description = std::string(webpage_url);
    std::map<std::string, std::string> props{{"mpvx_ver", "1"}};
    if (!rec.source_key.empty()) props["mpvx_src"] = rec.source_key;
    m.appProperties = std::move(props);
    // A thumbnail Drive can show before (or instead of) its own (§7.8): the cover yt-dlp wrote
    // for a staged video, else the source's thumbnail URL. JPEG ≤ 2 MB only: anything else is
    // left to Google.
    std::error_code ec;
    if (!thumb_file.empty() && std::filesystem::is_regular_file(thumb_file, ec) &&
        std::filesystem::file_size(thumb_file, ec) <= kMaxThumbnailHint) {
        m.contentHints = jpeg_thumbnail_hint(read_small(thumb_file));
    }
    if (!m.contentHints && !rec.thumbnail.empty() && rec.thumbnail.starts_with("https://")) {
        HttpRequest req;
        req.url = rec.thumbnail;
        req.timeout_ms = 15'000;
        if (auto r = http_perform(req); r && r->status == 200) m.contentHints = jpeg_thumbnail_hint(r->body);
    }
    return m;
}

Result<std::string> TransferQueue::resolve_folder(wire::TransferRecord& rec, DriveApi& api) {
    if (rec.folder_id.empty()) {
        auto f = d_.ensure_mpvx_folder(rec.account);
        if (!f) return f;
        rec.folder_id = *f;
        if (rec.folder_name.empty()) rec.folder_name = "mpvx";
    }
    if (!rec.playlist_folder.empty()) {
        const std::string key = rec.folder_id + "/" + rec.playlist_folder;
        std::string sub;
        {
            std::lock_guard lock(mu_);
            if (auto it = playlist_folders_.find(key); it != playlist_folders_.end()) sub = it->second;
        }
        if (sub.empty()) {
            auto f = api.create_folder(sanitize_drive_name(rec.playlist_folder, ""), rec.folder_id);
            if (!f) return std::unexpected(f.error());
            sub = f->id;
            std::lock_guard lock(mu_);
            playlist_folders_[key] = sub;
            // Later entries of the same playlist reuse it.
            for (auto& r : records_) {
                if (r.playlist_folder == rec.playlist_folder && r.folder_id == rec.folder_id && r.id != rec.id) {
                    r.folder_name = rec.folder_name;
                }
            }
        }
        rec.folder_id = sub;
        rec.folder_name = rec.folder_name + " › " + rec.playlist_folder;
        rec.playlist_folder.clear();
    }
    return rec.folder_id;
}

Result<void> TransferQueue::execute(wire::TransferRecord& rec, const std::atomic<bool>& cancel) {
    auto api = d_.api_for ? d_.api_for(rec.account) : nullptr;
    if (!api) return fail(ErrorCode::NeedsSignIn, "This account needs to sign in again.");
    if (auto f = resolve_folder(rec, *api); !f) return std::unexpected(f.error());
    update(rec.id, [&](wire::TransferRecord& r) {
        r.folder_id = rec.folder_id;
        r.folder_name = rec.folder_name;
        r.playlist_folder.clear();
    });
    if (rec.kind == "copy") return run_copy(rec, *api);

    // Resolution (§7.2): mpv's own result or a cached one on the first run, else yt-dlp -J.
    std::string info_json;
    {
        std::lock_guard lock(mu_);
        if (auto rt = runtime_.find(rec.id); rt != runtime_.end()) info_json = std::exchange(rt->second.info_json, {});
    }
    if (info_json.empty()) {
        const YtdlpConfig yc = d_.ytdlp ? d_.ytdlp(rec.page_url) : YtdlpConfig{};
        std::string fmt;
        for (std::size_t i = 0; i < rec.format_ids.size(); ++i) fmt += (i ? "+" : "") + rec.format_ids[i];
        if (fmt.empty()) fmt = rec.format;
        sdk::ProcessOptions po;
        po.capture_stdout = true;
        po.cancel = &cancel;
        auto pr = run_ytdlp(yc, resolve_argv(yc, rec.page_url, fmt, false), po);
        if (!pr) return std::unexpected(pr.error());
        if (pr->exit_code != 0) {
            std::string line;
            for (const auto& l : pr->tail) {
                if (l.starts_with("ERROR:")) line = l;
            }
            return fail(ErrorCode::Process, std::format("{} Updating yt-dlp often fixes this.", line.empty() ? "yt-dlp failed." : line),
                        0, line);
        }
        info_json = std::move(pr->stdout_data);
    }
    auto info = parse_info_json(info_json);
    if (!info) return std::unexpected(info.error());
    auto plan = plan_transfer(*info);
    if (!plan) return std::unexpected(plan.error());
    rec.kind = plan->kind == TransferKind::Staged ? "staged" : "direct";
    rec.format_ids = plan->format_ids;
    if (rec.title.empty() || rec.title == rec.page_url) rec.title = plan->title;
    if (rec.source_key.empty()) rec.source_key = plan->source_key;
    if (rec.thumbnail.empty()) rec.thumbnail = plan->thumbnail;
    if (plan->size) rec.total_bytes = *plan->size;
    update(rec.id, [&](wire::TransferRecord& r) {
        r.kind = rec.kind;
        r.format_ids = rec.format_ids;
        r.title = rec.title;
        r.source_key = rec.source_key;
        r.thumbnail = rec.thumbnail;
        r.total_bytes = rec.total_bytes;
    });
    return plan->kind == TransferKind::Staged ? run_staged(rec, *plan, *api, cancel) : run_direct(rec, *plan, *api, cancel);
}

Result<void> TransferQueue::run_copy(wire::TransferRecord& rec, DriveApi& api) {
    update(rec.id, [](wire::TransferRecord& r) { r.state = "uploading"; });
    wire::UploadMeta m;
    m.name = rec.title.empty() ? std::string("Copy") : rec.title;
    m.parents = std::vector<std::string>{rec.folder_id};
    m.appProperties = std::map<std::string, std::string>{{"mpvx_ver", "1"}, {"mpvx_src", "gdrive:" + rec.page_url}};
    auto f = api.copy(rec.page_url, m);  // server-side: no bytes pass through mpvx (§7.11)
    if (!f) return std::unexpected(f.error());
    rec.drive_file_id = f->id;
    rec.web_view_link = f->webViewLink.value_or("");
    if (f->size) rec.total_bytes = rec.confirmed_bytes = parse_u64(*f->size).value_or(0);
    return {};
}

// --- Direct (§7.5.1) -------------------------------------------------------------------------

Result<void> TransferQueue::run_direct(wire::TransferRecord& rec, const TransferPlan& plan, DriveApi& api,
                                       const std::atomic<bool>& cancel) {
    const wire::UploadMeta meta = make_meta(rec, plan.ext, plan.webpage_url);
    const std::string mime = mime_for_ext(plan.ext);
    std::optional<uint64_t> total = plan.size;
    uint64_t offset = 0;
    if (!rec.session_uri.empty()) {
        auto st = api.query_upload(rec.session_uri, total);
        if (st && st->done) {
            rec.drive_file_id = st->file->id;
            rec.web_view_link = st->file->webViewLink.value_or("");
            return {};
        }
        if (st && rec.accept_ranges) {
            offset = st->confirmed;
        } else {
            rec.session_uri.clear();  // expired, or the source can't resume: restart from 0
        }
    }
    if (rec.session_uri.empty()) {
        auto s = api.start_resumable(meta, mime, total);
        if (!s) return std::unexpected(s.error());
        rec.session_uri = *s;
        rec.confirmed_bytes = 0;
        offset = 0;
        update(rec.id, [&](wire::TransferRecord& r) {  // persisted before any byte is sent
            r.session_uri = rec.session_uri;
            r.confirmed_bytes = 0;
        });
    }
    update(rec.id, [&](wire::TransferRecord& r) { r.state = "uploading"; });

    // Producer: source GET into a bounded ring (32 MiB). Consumer (this thread): 8 MiB chunks.
    struct Ring {
        std::mutex mu;
        std::condition_variable_any cv;
        std::deque<char> buf;
        bool eof{false};
        std::optional<Error> err;
        bool accept_ranges{false};
        std::optional<uint64_t> length;
    } ring;
    std::atomic<bool> stop_producer{false};
    const std::size_t cap = 32u << 20;
    std::jthread producer([&](std::stop_token) {
        HttpRequest req;
        req.url = plan.media_url;
        for (const auto& [k, v] : plan.http_headers) {
            if (k.find_first_of("\r\n") == std::string::npos && v.find_first_of("\r\n") == std::string::npos) {
                req.headers.push_back(k + ": " + v);  // via CURLOPT_HTTPHEADER, never a command line
            }
        }
        if (offset > 0) req.headers.push_back(std::format("Range: bytes={}-", offset));
        req.timeout_ms = 0;
        req.low_speed_seconds = 60;
        req.cancel = &stop_producer;
        req.on_head = [&](const HttpResponse& h) {
            std::lock_guard lock(ring.mu);
            ring.accept_ranges = h.header("accept-ranges") == "bytes" || h.status == 206;
            if (offset > 0 && h.status != 206) {
                ring.err = Error{ErrorCode::Http, "The source no longer supports resuming."};
                return false;
            }
            if (auto len = parse_u64(h.header("content-length"))) ring.length = *len + offset;
            return true;
        };
        req.on_data = [&](std::string_view chunk) {
            std::unique_lock lock(ring.mu);
            ring.cv.wait(lock, [&] { return ring.buf.size() < cap || stop_producer.load() || cancel.load(); });
            if (stop_producer.load() || cancel.load()) return false;
            ring.buf.insert(ring.buf.end(), chunk.begin(), chunk.end());
            ring.cv.notify_all();
            return true;
        };
        auto r = http_perform(req);
        std::lock_guard lock(ring.mu);
        if (!r && !ring.err) {
            ring.err = r.error();
        } else if (r && r->status >= 400) {
            ring.err = Error{r->status == 403 || r->status == 410 ? ErrorCode::Network : ErrorCode::Http,
                             std::format("The video source returned HTTP {}.", r->status), r->status};
        }
        ring.eof = true;
        ring.cv.notify_all();
    });
    auto stop_all = [&] {
        stop_producer.store(true);
        ring.cv.notify_all();
    };

    std::string chunk;
    while (true) {
        bool final = false;
        {
            std::unique_lock lock(ring.mu);
            ring.cv.wait(lock, [&] { return ring.buf.size() >= d_.chunk_size || ring.eof || cancel.load(); });
            if (cancel.load()) {
                lock.unlock();
                stop_all();
                return fail(ErrorCode::Cancelled, "Cancelled.");
            }
            if (ring.err) {
                const Error e = *ring.err;
                lock.unlock();
                stop_all();
                return std::unexpected(e);
            }
            const std::size_t take = std::min(d_.chunk_size - chunk.size(), ring.buf.size());
            chunk.append(ring.buf.begin(), ring.buf.begin() + static_cast<std::ptrdiff_t>(take));
            ring.buf.erase(ring.buf.begin(), ring.buf.begin() + static_cast<std::ptrdiff_t>(take));
            final = ring.eof && ring.buf.empty();
            if (!total && ring.length) total = ring.length;
            rec.accept_ranges = ring.accept_ranges;
            ring.cv.notify_all();
        }
        if (!final && chunk.size() < d_.chunk_size) continue;
        const std::optional<uint64_t> tot = final ? std::optional<uint64_t>(offset + chunk.size()) : total;
        auto p = api.put_chunk(rec.session_uri, offset, chunk, tot);
        if (!p) {
            stop_all();
            if (p.error().reason == "sessionExpired") rec.session_uri.clear();
            return std::unexpected(p.error());
        }
        if (p->done) {
            stop_all();
            rec.drive_file_id = p->file->id;
            rec.web_view_link = p->file->webViewLink.value_or("");
            rec.confirmed_bytes = offset + chunk.size();
            if (rec.total_bytes == 0) rec.total_bytes = rec.confirmed_bytes;
            return {};
        }
        // Continue from what Drive confirmed, not from what was sent (§7.7).
        const uint64_t sent_end = offset + chunk.size();
        const uint64_t confirmed = std::min(p->confirmed, sent_end);
        if (confirmed < offset) {
            // Drive lost bytes this stream no longer has: start over from its own offset.
            stop_all();
            return fail(ErrorCode::Network, "Google Drive lost part of the upload.");
        }
        chunk.erase(0, static_cast<std::size_t>(confirmed - offset));
        offset = confirmed;
        rec.confirmed_bytes = confirmed;
        update(rec.id, [&](wire::TransferRecord& r) {
            r.confirmed_bytes = confirmed;
            r.accept_ranges = rec.accept_ranges;
            if (total) r.total_bytes = *total;
        });
        if (final && chunk.empty()) {
            stop_all();
            return fail(ErrorCode::Http, "Google Drive did not finish the upload.");
        }
    }
}

// --- Staged (§7.5.2) -------------------------------------------------------------------------

Result<void> TransferQueue::upload_file(wire::TransferRecord& rec, DriveApi& api, const std::filesystem::path& file,
                                        const wire::UploadMeta& meta, const std::atomic<bool>& cancel) {
    std::error_code ec;
    const uint64_t size = std::filesystem::file_size(file, ec);
    if (ec) return fail(ErrorCode::Process, "The prepared video is missing.");
    uint64_t offset = 0;
    if (!rec.session_uri.empty()) {
        auto st = api.query_upload(rec.session_uri, size);
        if (st && st->done) {
            rec.drive_file_id = st->file->id;
            rec.web_view_link = st->file->webViewLink.value_or("");
            return {};
        }
        if (st) {
            offset = st->confirmed;
        } else {
            rec.session_uri.clear();
        }
    }
    if (rec.session_uri.empty()) {
        auto s = api.start_resumable(meta, *meta.mimeType, size);
        if (!s) return std::unexpected(s.error());
        rec.session_uri = *s;
        update(rec.id, [&](wire::TransferRecord& r) {
            r.session_uri = rec.session_uri;
            r.confirmed_bytes = 0;
            r.total_bytes = size;
        });
    }
    {
        std::lock_guard lock(mu_);
        if (auto rt = runtime_.find(rec.id); rt != runtime_.end()) rt->second.preparing = false;
    }
    update(rec.id, [&](wire::TransferRecord& r) {
        r.state = "uploading";
        r.total_bytes = size;
    });
    std::ifstream in(file, std::ios::binary);
    std::string chunk;
    const auto t0 = std::chrono::steady_clock::now();
    const uint64_t start_offset = offset;
    while (true) {
        if (cancel.load()) return fail(ErrorCode::Cancelled, "Cancelled.");
        const uint64_t len = std::min<uint64_t>(d_.chunk_size, size - offset);
        chunk.resize(static_cast<std::size_t>(len));
        in.clear();
        in.seekg(static_cast<std::streamoff>(offset));
        in.read(chunk.data(), static_cast<std::streamsize>(len));
        // Anything short would upload stale or zero bytes as if they were the video.
        if (static_cast<uint64_t>(in.gcount()) != len) {
            return fail(ErrorCode::Process, std::format("Cannot read the prepared video {}.", file.string()));
        }
        auto p = api.put_chunk(rec.session_uri, offset, chunk, size);
        if (!p) {
            if (p.error().reason == "sessionExpired") rec.session_uri.clear();
            return std::unexpected(p.error());
        }
        if (p->done) {
            rec.drive_file_id = p->file->id;
            rec.web_view_link = p->file->webViewLink.value_or("");
            rec.confirmed_bytes = size;
            return {};
        }
        offset = std::min(p->confirmed, offset + len);
        rec.confirmed_bytes = offset;
        const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        {
            std::lock_guard lock(mu_);
            if (auto rt = runtime_.find(rec.id); rt != runtime_.end() && secs > 0) {
                rt->second.speed = static_cast<double>(offset - start_offset) / secs;
                rt->second.eta = rt->second.speed > 0 ? static_cast<double>(size - offset) / rt->second.speed : -1;
            }
        }
        update(rec.id, [&](wire::TransferRecord& r) { r.confirmed_bytes = offset; });
    }
}

namespace {

// Whether a Drive has room for `size` bytes more. A limit of 0: it has none, or it isn't known.
[[nodiscard]] bool fits(uint64_t size, uint64_t limit, uint64_t usage) { return limit == 0 || size <= limit - std::min(usage, limit); }

} // namespace

Result<void> TransferQueue::run_staged(wire::TransferRecord& rec, const TransferPlan& plan, DriveApi& api,
                                       const std::atomic<bool>& cancel) {
    const CloudPrefs prefs = d_.prefs ? d_.prefs() : CloudPrefs{};
    std::error_code ec;
    // A started download stays where it is when the staging folder setting changes; without one
    // (first run, or a retry after "not enough space") the current setting applies.
    if (const auto old = staging_for(rec); !std::filesystem::exists(old, ec) || std::filesystem::is_empty(old, ec)) {
        std::filesystem::remove(old, ec);
        rec.staging_dir = (prefs.staging_dir.is_absolute() ? prefs.staging_dir : d_.staging_dir).string();
        update(rec.id, [&](wire::TransferRecord& r) { r.staging_dir = rec.staging_dir; });
    }
    const std::filesystem::path dir = staging_for(rec);
    std::filesystem::create_directories(dir, ec);
    if (ec) return fail(ErrorCode::DiskFull, std::format("Cannot create {}", dir.string()));

    const std::filesystem::path result_file = dir / "result.txt";
    std::filesystem::path media;
    if (std::filesystem::exists(result_file, ec)) {
        std::string p = read_small(result_file);
        while (!p.empty() && (p.back() == '\n' || p.back() == '\r')) p.pop_back();
        // The folder can have another path now, inside the sandbox or outside of it.
        const std::filesystem::path here = dir / std::filesystem::path(p).filename();
        if (!p.empty() && std::filesystem::exists(p, ec)) media = p;
        else if (std::filesystem::path(p).has_filename() && std::filesystem::exists(here, ec)) media = here;
    }

    if (media.empty()) {
        // Free space: Σ size × 1.1 + 256 MiB, or watch every 5 s and pause at 512 MiB.
        if (plan.size) {
            const uint64_t need = static_cast<uint64_t>(static_cast<double>(*plan.size) * 1.1) + (256u << 20);
            if (free_bytes(dir) < need) {
                return fail(ErrorCode::DiskFull, std::format("Not enough space in {} to prepare this video.", dir.parent_path().string()));
            }
        }
        if (const auto a = d_.account(rec.account); a && plan.size && !fits(*plan.size, a->quota_limit, a->quota_usage)) {
            // The user may have made room since the account was checked.
            const auto about = api.about();
            if (!about) return std::unexpected(about.error());
            const auto bytes = [](const std::optional<std::string>& s) { return s ? parse_u64(*s).value_or(0) : 0; };
            if (about->storageQuota && !fits(*plan.size, bytes(about->storageQuota->limit), bytes(about->storageQuota->usage))) {
                return fail(ErrorCode::StorageFull, std::format("Not enough space in {}'s Drive.", a->email));
            }
        }
        update(rec.id, [](wire::TransferRecord& r) { r.state = "downloading"; });
        {
            std::lock_guard lock(mu_);
            runtime_[rec.id].preparing = true;
        }
        const std::string url = plan.webpage_url.empty() ? rec.page_url : plan.webpage_url;
        const YtdlpConfig yc = d_.ytdlp ? d_.ytdlp(url) : YtdlpConfig{};
        std::atomic<bool> stop{false};
        bool low_space = false;
        auto last_check = std::chrono::steady_clock::now();
        std::jthread forward([&](std::stop_token st) {
            while (!st.stop_requested() && !stop.load()) {
                if (cancel.load()) stop.store(true);
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        });
        sdk::ProcessOptions po;
        po.cancel = &stop;
        po.on_line = [&](std::string_view line) {
            if (auto p = parse_progress_line(line)) {
                std::lock_guard lock(mu_);
                auto& rt = runtime_[rec.id];
                rt.downloaded = p->downloaded;
                if (p->total) rt.download_total = p->total;
                rt.speed = p->speed;
                rt.eta = p->eta;
            } else {
                std::lock_guard lock(mu_);
                auto& tail = runtime_[rec.id].tail;
                tail.emplace_back(line.substr(0, 400));
                if (tail.size() > 40) tail.erase(tail.begin());
            }
            if (std::chrono::steady_clock::now() - last_check > std::chrono::seconds(5)) {
                last_check = std::chrono::steady_clock::now();
                if (free_bytes(dir) < (512u << 20)) {
                    low_space = true;
                    stop.store(true);
                }
            }
            if (d_.on_changed) d_.on_changed();
        };
        auto pr = run_ytdlp(yc,
                            download_argv(yc, url, plan.format_ids, prefs.mp4_container, dir.string(), prefs.save_subtitles,
                                          prefs.subtitle_languages, d_.have_ffmpeg && d_.have_ffmpeg()),
                            po);
        stop.store(true);
        forward.request_stop();
        if (low_space) {
            rec.error_code = "staging_low_space";
            return fail(ErrorCode::Cancelled, "Paused: the staging folder is almost full.");
        }
        if (!pr) return std::unexpected(pr.error());
        if (pr->exit_code != 0) {
            std::string line;
            for (const auto& l : pr->tail) {
                if (l.starts_with("ERROR:")) line = l;
            }
            std::string hint = "Updating yt-dlp often fixes this.";
            if (line.find("Sign in") != std::string::npos || line.find("login") != std::string::npos ||
                line.find("cookies") != std::string::npos) {
                hint = yc.sign_in_hint;
            }
            std::lock_guard lock(mu_);
            runtime_[rec.id].tail = pr->tail;
            return fail(ErrorCode::Process, std::format("{} {}", line.empty() ? std::string("yt-dlp failed.") : line, hint), 0, line);
        }
        std::string p = read_small(result_file);
        while (!p.empty() && (p.back() == '\n' || p.back() == '\r')) p.pop_back();
        media = p;
        if (media.empty() || !std::filesystem::exists(media, ec) || media.parent_path() != dir) {
            return fail(ErrorCode::Process, "yt-dlp did not report the prepared file.");
        }
    }

    std::string ext = media.extension().string();
    if (!ext.empty()) ext.erase(0, 1);
    rec.ext = ext;
    const wire::UploadMeta meta = make_meta(rec, ext, plan.webpage_url, dir / "media.jpg");
    return upload_file(rec, api, media, meta, cancel);
}

} // namespace mpvx::cloud
