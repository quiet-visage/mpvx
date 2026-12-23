// Resumable uploads and the transfer queue (docs/google-drive-spec.md §7.5–7.11, §12.1).
#include "cloud/drive_api.hpp"
#include "cloud/json.hpp"
#include "cloud/oauth.hpp"
#include "cloud/transfer_queue.hpp"
#include "support/cloud_test_util.hpp"
#include "support/fake_google.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <fstream>

#include <unistd.h>

using namespace mpvx;
using namespace mpvx::cloud;

namespace {

std::shared_ptr<DriveApi> api_for(test::FakeGoogle& g) {
    auto ep = g.endpoints();
    auto tp = std::make_shared<TokenProvider>([ep]() -> cloud::Result<std::pair<std::string, int64_t>> {
        auto t = oauth::refresh(ep, "cid", "secret", "rt-1");
        if (!t) return std::unexpected(t.error());
        return std::pair{t->access_token, t->expires_in};
    }, TokenProvider::Clock{}, 0.0);
    return std::make_shared<DriveApi>(ep, tp, 0.0);
}

std::string fake_ytdlp() { return std::string(MPVX_SOURCE_DIR) + "/tests/support/fake-yt-dlp"; }

std::vector<std::string> content_ranges(const test::FakeGoogle& g) {
    std::vector<std::string> out;
    for (const auto& r : g.requests()) {
        if (r.method == "PUT" && r.headers.contains("content-range")) out.push_back(r.headers.at("content-range"));
    }
    return out;
}

struct QueueHarness {
    test::FakeGoogle& g;
    std::filesystem::path dir;
    std::shared_ptr<DriveApi> api;
    std::vector<TransferView> finished;
    std::vector<std::pair<std::string, std::string>> uploaded;  // (account, file id)
    std::mutex mu;
    CloudPrefs prefs;  // guarded by mu: workers read it
    std::unique_ptr<TransferQueue> q;  // last, so its workers stop before what they write to goes
    explicit QueueHarness(test::FakeGoogle& fg, std::filesystem::path d, bool workers = true, std::size_t chunk = 256 * 1024,
                          bool start = true, std::filesystem::path chosen_staging = {})
        : g(fg), dir(std::move(d)), api(api_for(fg)) {
        TransferQueue::Deps deps;
        deps.state_dir = dir / "state";
        deps.staging_dir = dir / "staging";
        deps.api_for = [this](const std::string&) { return api; };
        deps.account = [](const std::string& id) {
            Account a;
            a.id = id;
            a.email = "me@example.com";
            a.state = AccountState::Connected;
            a.can_write = true;
            return std::optional<Account>(a);
        };
        prefs.max_active_transfers = 1;
        prefs.staging_dir = std::move(chosen_staging);
        deps.prefs = [this] {
            std::lock_guard lock(mu);
            return prefs;
        };
        deps.ensure_mpvx_folder = [](const std::string&) { return cloud::Result<std::string>(std::string("MPVXF")); };
        deps.ytdlp = [](const std::string&) { return YtdlpConfig{fake_ytdlp(), ""}; };
        deps.have_ffmpeg = [] { return true; };
        deps.on_finished = [this](const TransferView& v) {
            std::lock_guard lock(mu);
            finished.push_back(v);
        };
        deps.on_uploaded = [this](const std::string& acct, const std::string& file_id) {
            std::lock_guard lock(mu);
            uploaded.emplace_back(acct, file_id);
        };
        deps.backoff_scale = 0.0;
        deps.chunk_size = chunk;
        deps.start_workers = workers;
        q = std::make_unique<TransferQueue>(std::move(deps));
        if (start) q->start();
    }
    std::optional<TransferView> view(const std::string& id) {
        for (const auto& v : q->views()) {
            if (v.id == id) return v;
        }
        return std::nullopt;
    }
};

std::string slurp(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

// transfers.json holding one staged transfer "aa" in the given state.
void write_staged_record(const std::filesystem::path& dir, std::string_view state) {
    std::filesystem::create_directories(dir / "state");
    std::ofstream(dir / "state" / "transfers.json") << std::format(
        R"({{"version":1,"transfers":[{{"id":"aa","account":"acct","folder_id":"T","page_url":"https://www.youtube.com/watch?v=x","kind":"staged","state":"{}"}}]}})",
        state);
}

// What yt-dlp leaves behind for a finished download of transfer "aa".
std::filesystem::path write_prepared_video(const std::filesystem::path& staging, std::string_view content) {
    std::filesystem::create_directories(staging / "aa");
    const auto media = staging / "aa" / "media.mkv";
    std::ofstream(media) << content;
    std::ofstream(staging / "aa" / "result.txt") << media.string() << "\n";
    return media;
}

} // namespace

TEST_CASE("Resumable upload: chunk alignment, server-confirmed offsets, status query", "[cloud][upload]") {
    test::FakeGoogle g;
    auto api = api_for(g);
    wire::UploadMeta meta;
    meta.name = "v.mkv";
    meta.mimeType = "video/x-matroska";
    const std::string data(256 * 1024 * 3 + 1000, 'x');
    auto session = api->start_resumable(meta, "video/x-matroska", data.size());
    REQUIRE(session);
    REQUIRE(session->find("/upload/session/") != std::string::npos);

    // Drive keeps only 100 KiB of the first chunk: continue from its Range, not from what was sent.
    g.accept_partial_chunk(100 * 1024);
    const std::size_t chunk = 256 * 1024;
    uint64_t off = 0;
    std::optional<UploadProgress> last;
    while (true) {
        const std::size_t len = std::min<std::size_t>(chunk, data.size() - off);
        auto p = api->put_chunk(*session, off, std::string_view(data).substr(off, len), data.size());
        REQUIRE(p);
        if (p->done) {
            last = *p;
            break;
        }
        off = p->confirmed;
    }
    REQUIRE(last->file->id.starts_with("file"));
    REQUIRE(g.file(last->file->id)->content == data);
    const auto ranges = content_ranges(g);
    REQUIRE(ranges.front() == std::format("bytes 0-{}/{}", chunk - 1, data.size()));
    REQUIRE(ranges[1] == std::format("bytes {}-{}/{}", 100 * 1024, 100 * 1024 + chunk - 1, data.size()));
    for (std::size_t i = 0; i + 1 < ranges.size(); ++i) {
        // Every chunk except the last is a multiple of 256 KiB.
        const auto dash = ranges[i].find('-');
        const auto slash = ranges[i].find('/');
        const uint64_t a = std::stoull(ranges[i].substr(6, dash - 6));
        const uint64_t b = std::stoull(ranges[i].substr(dash + 1, slash - dash - 1));
        REQUIRE((b - a + 1) % (256 * 1024) == 0);
    }

    // Unknown total until the last chunk; status query; expiry.
    auto s2 = api->start_resumable(meta, "video/x-matroska", std::nullopt);
    REQUIRE(api->put_chunk(*s2, 0, std::string(chunk, 'a'), std::nullopt)->confirmed == chunk);
    REQUIRE(content_ranges(g).back() == std::format("bytes 0-{}/*", chunk - 1));
    REQUIRE(api->query_upload(*s2, std::nullopt)->confirmed == chunk);
    REQUIRE(content_ranges(g).back() == "bytes */*");
    auto done = api->put_chunk(*s2, chunk, "tail", chunk + 4);
    REQUIRE(done->done);
    auto s3 = api->start_resumable(meta, "video/x-matroska", 10);
    g.expire_upload_sessions();
    auto expired = api->query_upload(*s3, 10);
    REQUIRE(expired.error().reason == "sessionExpired");
}

TEST_CASE("Transfer queue: direct save streams the source into Drive", "[cloud][transfer]") {
    test::TempDir tmp("tq_direct");
    test::FakeGoogle g;
    const std::string media(700 * 1024, 'm');
    g.add_source("v.mp4", media);
    const auto info_path = tmp.path / "info.json";
    std::ofstream(info_path) << std::format(
        R"({{"id":"v1","title":"Direct \"one\"","ext":"mp4","url":"{}/src/v.mp4","protocol":"http","format_id":"18","webpage_url":"https://example.com/w","extractor_key":"Generic"}})",
        g.base());
    ::setenv("FAKE_YTDLP_JSON", info_path.c_str(), 1);
    QueueHarness h(g, tmp.path);
    wire::TransferRecord rec;
    rec.account = "acct";
    rec.page_url = "https://example.com/w";
    const std::string id = h.q->add(rec);
    REQUIRE(test::wait_until([&] { auto v = h.view(id); return v && v->state == TransferState::Done; }, std::chrono::seconds(20)));
    const auto v = *h.view(id);
    REQUIRE(v.title == "Direct \"one\"");
    REQUIRE(v.kind == TransferKind::Direct);
    auto f = g.file(v.drive_file_id);
    REQUIRE(f);
    REQUIRE(f->content == media);
    REQUIRE(f->name == "Direct \"one\".mp4");
    REQUIRE(f->parents == std::vector<std::string>{"MPVXF"});
    REQUIRE(f->app_properties.at("mpvx_src") == "Generic:v1");
    REQUIRE(h.finished.size() == 1);
    // Session URI persisted, media URL never.
    std::ifstream in(tmp.path / "state" / "transfers.json");
    std::stringstream ss;
    ss << in.rdbuf();
    REQUIRE(ss.str().find("/src/v.mp4") == std::string::npos);
    // Finished saves are session-only: shown now, never written to disk.
    REQUIRE(ss.str().find("\"state\":\"done\"") == std::string::npos);
    REQUIRE(ss.str().find(id) == std::string::npos);
}

TEST_CASE("Transfer queue: staged save runs yt-dlp and uploads one video with embedded subtitles", "[cloud][transfer]") {
    test::TempDir tmp("tq_staged");
    test::FakeGoogle g;
    ::setenv("FAKE_YTDLP_JSON", (std::string(MPVX_TEST_DATA_DIR) + "/cloud/ytdlp_merged.json").c_str(), 1);
    ::setenv("FAKE_YTDLP_CONTENT", "merged-video-bytes", 1);
    QueueHarness h(g, tmp.path);
    wire::TransferRecord rec;
    rec.account = "acct";
    rec.page_url = "https://www.youtube.com/watch?v=dQw4w9WgXcQ";
    rec.folder_id = "TARGET";
    rec.folder_name = "Videos";
    const std::string id = h.q->add(rec);
    REQUIRE(test::wait_until([&] { auto v = h.view(id); return v && v->state == TransferState::Done; }, std::chrono::seconds(20)));
    const auto v = *h.view(id);
    REQUIRE(v.kind == TransferKind::Staged);
    REQUIRE(g.file(v.drive_file_id)->content == "merged-video-bytes");
    REQUIRE(g.file(v.drive_file_id)->name == "Merged \"video\".mkv");
    // Subtitles are embedded by yt-dlp: no separate .srt upload.
    for (const auto& r : g.requests()) {
        REQUIRE(r.query.find("uploadType=multipart") == std::string::npos);
        REQUIRE(r.body.find(".srt") == std::string::npos);
    }
    // The new file is handed over for indexing right away (the change feed lags uploads).
    REQUIRE(test::wait_until([&] {
        std::lock_guard lock(h.mu);
        return !h.uploaded.empty();
    }, std::chrono::seconds(5)));
    {
        std::lock_guard lock(h.mu);
        REQUIRE(h.uploaded.front() == std::pair<std::string, std::string>("acct", v.drive_file_id));
    }
    // The cover yt-dlp wrote (media.jpg = FF D8 FF D9) is the Drive thumbnail hint.
    bool hinted = false;
    for (const auto& r : g.requests()) {
        hinted = hinted || (r.query.find("uploadType=resumable") != std::string::npos &&
                            r.body.find("\"contentHints\"") != std::string::npos && r.body.find("_9j_2Q") != std::string::npos &&
                            r.body.find("image/jpeg") != std::string::npos);
    }
    REQUIRE(hinted);
    REQUIRE_FALSE(std::filesystem::exists(tmp.path / "staging" / id));  // cleaned after Done
    ::unsetenv("FAKE_YTDLP_CONTENT");
}

TEST_CASE("Transfer queue: a cover too large for Drive's encoded thumbnail limit is not sent", "[cloud][transfer]") {
    test::TempDir tmp("tq_bigthumb");
    test::FakeGoogle g;
    ::setenv("FAKE_YTDLP_JSON", (std::string(MPVX_TEST_DATA_DIR) + "/cloud/ytdlp_merged.json").c_str(), 1);
    // 1.6 MB raw is under 2 MB but about 2.1 MB once base64url-encoded: Drive would refuse the
    // metadata, failing the upload. The video is still saved, just without the hint.
    ::setenv("FAKE_YTDLP_THUMB_PAD", "1600000", 1);
    QueueHarness h(g, tmp.path);
    wire::TransferRecord rec;
    rec.account = "acct";
    rec.page_url = "https://www.youtube.com/watch?v=dQw4w9WgXcQ";
    rec.folder_id = "TARGET";
    rec.folder_name = "Videos";
    const std::string id = h.q->add(rec);
    REQUIRE(test::wait_until([&] { auto v = h.view(id); return v && v->state == TransferState::Done; }, std::chrono::seconds(20)));
    for (const auto& r : g.requests()) REQUIRE(r.body.find("\"contentHints\"") == std::string::npos);
    ::unsetenv("FAKE_YTDLP_THUMB_PAD");
}

TEST_CASE("Transfer queue: Drive link copies server-side", "[cloud][transfer]") {
    test::TempDir tmp("tq_copy");
    test::FakeGoogle g;
    g.add_file({.id = "SRC1", .name = "Shared.mkv", .mime = "video/x-matroska", .parents = {"X"}, .content = "abc"});
    QueueHarness h(g, tmp.path);
    wire::TransferRecord rec;
    rec.account = "acct";
    rec.kind = "copy";
    rec.page_url = "SRC1";
    rec.title = "Shared.mkv";
    rec.folder_id = "DEST";
    const std::string id = h.q->add(rec);
    REQUIRE(test::wait_until([&] { auto v = h.view(id); return v && v->state == TransferState::Done; }));
    REQUIRE(g.file(h.view(id)->drive_file_id)->parents == std::vector<std::string>{"DEST"});
    REQUIRE(g.count("PUT", "/upload") == 0);  // no bytes through mpvx
}

TEST_CASE("Transfer queue: failures, crash recovery, read-only second instance, pruning", "[cloud][transfer]") {
    test::TempDir tmp("tq_recover");
    test::FakeGoogle g;
    {
        ::setenv("FAKE_YTDLP_MODE", "fail", 1);
        QueueHarness h(g, tmp.path);
        wire::TransferRecord rec;
        rec.account = "acct";
        rec.page_url = "https://bad.example/x";
        const std::string id = h.q->add(rec);
        REQUIRE(test::wait_until([&] { auto v = h.view(id); return v && v->state == TransferState::Failed; }));
        REQUIRE(h.view(id)->error_message.find("Updating yt-dlp often fixes this.") != std::string::npos);
        ::unsetenv("FAKE_YTDLP_MODE");
        h.q->remove(id);
        REQUIRE_FALSE(h.view(id));
    }
    // A record left "uploading" by a crash comes back queued (resume at start) or paused.
    const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    std::ofstream(tmp.path / "state" / "transfers.json") << std::format(
        R"({{"version":1,"transfers":[{{"id":"aa","account":"acct","page_url":"u","state":"uploading","session_uri":"s","updated_at":{}}},)"
        R"({{"id":"bb","account":"acct","page_url":"u","state":"cancelled","updated_at":{}}},)"
        R"({{"id":"cc","account":"acct","page_url":"u","state":"cancelled","updated_at":{}}},)"
        R"({{"id":"dd","account":"acct","page_url":"u","state":"done","updated_at":{}}}]}})",
        now, now, now - 8 * 24 * 3600, now);
    QueueHarness first(g, tmp.path, /*workers=*/false);
    REQUIRE(first.view("aa")->state == TransferState::Queued);
    REQUIRE(first.q->record("aa")->session_uri == "s");
    REQUIRE(first.view("bb"));
    REQUIRE_FALSE(first.view("cc"));  // Cancelled more than 7 days ago: pruned
    REQUIRE_FALSE(first.view("dd"));  // Done is session-only (left by an older version)
    REQUIRE_FALSE(first.q->read_only());
    QueueHarness second(g, tmp.path, /*workers=*/false);
    REQUIRE(second.q->read_only());  // flock held by the first instance
    REQUIRE(second.q->add(wire::TransferRecord{}).empty());
}

TEST_CASE("Transfer queue: stopping before start leaves the saved transfers alone", "[cloud][transfer][regression]") {
    test::TempDir tmp("tq_unstarted");
    test::FakeGoogle g;
    write_staged_record(tmp.path, "queued");
    const std::string before = slurp(tmp.path / "state" / "transfers.json");
    {
        // Quit while the service is still checking accounts: start() never ran.
        QueueHarness h(g, tmp.path, /*workers=*/false, 256 * 1024, /*start=*/false);
        h.q->stop();
    }
    REQUIRE(slurp(tmp.path / "state" / "transfers.json") == before);
}

TEST_CASE("Transfer queue: a save made before start keeps the transfers already on disk", "[cloud][transfer][regression]") {
    test::TempDir tmp("tq_early_add");
    test::FakeGoogle g;
    write_staged_record(tmp.path, "queued");
    QueueHarness h(g, tmp.path, /*workers=*/false, 256 * 1024, /*start=*/false);
    wire::TransferRecord rec;
    rec.account = "acct";
    rec.page_url = "https://example.com/w";
    const std::string id = h.q->add(rec);
    REQUIRE_FALSE(id.empty());
    h.q->start();
    REQUIRE(h.view("aa"));
    REQUIRE(h.view(id));
    const std::string saved = slurp(tmp.path / "state" / "transfers.json");
    REQUIRE(saved.find("\"aa\"") != std::string::npos);
    REQUIRE(saved.find(id) != std::string::npos);
}

TEST_CASE("Transfer queue: a transfer interrupted by a normal quit resumes at the next start", "[cloud][transfer][regression]") {
    test::TempDir tmp("tq_quit");
    test::FakeGoogle g;
    ::setenv("FAKE_YTDLP_JSON", (std::string(MPVX_TEST_DATA_DIR) + "/cloud/ytdlp_merged.json").c_str(), 1);
    ::setenv("FAKE_YTDLP_SLEEP", "30", 1);
    std::string running;
    std::string paused;
    {
        QueueHarness h(g, tmp.path);
        wire::TransferRecord rec;
        rec.account = "acct";
        rec.folder_id = "T";
        rec.page_url = "https://www.youtube.com/watch?v=x";
        running = h.q->add(rec);
        paused = h.q->add(rec);
        h.q->pause(paused);
        REQUIRE(test::wait_until([&] { return h.view(running)->state == TransferState::Downloading; }));
        h.q->stop();
    }
    ::unsetenv("FAKE_YTDLP_SLEEP");
    QueueHarness next(g, tmp.path, /*workers=*/false);
    REQUIRE(next.view(running)->state == TransferState::Queued);
    REQUIRE(next.view(paused)->state == TransferState::Paused);  // the user's own pause stays
}

TEST_CASE("Transfer queue: resuming a transfer before its pause has taken effect", "[cloud][transfer][regression]") {
    test::TempDir tmp("tq_resume");
    test::FakeGoogle g;
    ::setenv("FAKE_YTDLP_JSON", (std::string(MPVX_TEST_DATA_DIR) + "/cloud/ytdlp_merged.json").c_str(), 1);
    ::setenv("FAKE_YTDLP_SLEEP", "30", 1);
    QueueHarness h(g, tmp.path);
    wire::TransferRecord rec;
    rec.account = "acct";
    rec.folder_id = "T";
    rec.page_url = "https://www.youtube.com/watch?v=x";
    const std::string id = h.q->add(rec);
    for (int i = 0; i < 5; ++i) {
        REQUIRE(test::wait_until([&] { return h.view(id)->state == TransferState::Downloading; }));
        h.q->pause(id);
        h.q->resume(id);  // yt-dlp still runs
    }
    REQUIRE(test::wait_until([&] { return h.view(id)->state == TransferState::Downloading; }));
    ::unsetenv("FAKE_YTDLP_SLEEP");
    h.q->pause(id);
    h.q->resume(id);
    h.q->pause(id);  // the last one counts
    REQUIRE(h.view(id)->state == TransferState::Paused);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    REQUIRE(h.view(id)->state == TransferState::Paused);
    h.q->resume(id);
    REQUIRE(test::wait_until([&] { return h.view(id)->state == TransferState::Done; }));

    // One that waits for its turn is paused and resumed as well.
    ::setenv("FAKE_YTDLP_SLEEP", "1", 1);
    const std::string first = h.q->add(rec), second = h.q->add(rec);
    h.q->pause(second);
    h.q->resume(second);
    REQUIRE(test::wait_until([&] { return h.view(first)->state == TransferState::Done && h.view(second)->state == TransferState::Done; }));
    ::unsetenv("FAKE_YTDLP_SLEEP");
}

TEST_CASE("Transfer queue: an unreadable prepared video fails instead of uploading wrong bytes", "[cloud][transfer][regression]") {
    if (::geteuid() == 0) SKIP("root can read any file");
    test::TempDir tmp("tq_short_read");
    test::FakeGoogle g;
    ::setenv("FAKE_YTDLP_JSON", (std::string(MPVX_TEST_DATA_DIR) + "/cloud/ytdlp_merged.json").c_str(), 1);
    write_staged_record(tmp.path, "queued");
    const auto media = write_prepared_video(tmp.path / "staging", "prepared-video");
    std::filesystem::permissions(media, std::filesystem::perms::none);
    QueueHarness h(g, tmp.path);
    REQUIRE(test::wait_until([&] {
        const auto s = h.view("aa")->state;
        return s == TransferState::Failed || s == TransferState::Done;
    }));
    REQUIRE(h.view("aa")->state == TransferState::Failed);
    REQUIRE(std::filesystem::exists(media));  // kept, so Retry can upload it
}

TEST_CASE("Transfer queue: the staging folder setting is used for new transfers", "[cloud][transfer][regression]") {
    test::TempDir tmp("tq_staging_dir");
    test::FakeGoogle g;
    ::setenv("FAKE_YTDLP_JSON", (std::string(MPVX_TEST_DATA_DIR) + "/cloud/ytdlp_merged.json").c_str(), 1);
    const auto chosen = tmp.path / "big-disk";
    SECTION("downloads there and cleans up") {
        ::setenv("FAKE_YTDLP_SLEEP", "1", 1);
        QueueHarness h(g, tmp.path, true, 256 * 1024, true, chosen);
        wire::TransferRecord rec;
        rec.account = "acct";
        rec.folder_id = "T";
        rec.page_url = "https://www.youtube.com/watch?v=x";
        const std::string id = h.q->add(rec);
        REQUIRE(test::wait_until([&] { return std::filesystem::exists(chosen / id); }));
        REQUIRE_FALSE(std::filesystem::exists(tmp.path / "staging" / id));
        {
            std::lock_guard lock(h.mu);
            h.prefs.staging_dir.clear();  // changing the setting doesn't move a running transfer
        }
        REQUIRE(test::wait_until([&] { return h.view(id)->state == TransferState::Done; }));
        REQUIRE_FALSE(std::filesystem::exists(chosen / id));
        ::unsetenv("FAKE_YTDLP_SLEEP");
    }
    SECTION("a video prepared in the old folder is uploaded from there") {
        write_staged_record(tmp.path, "queued");
        write_prepared_video(tmp.path / "staging", "prepared-video");
        QueueHarness h(g, tmp.path, true, 256 * 1024, true, chosen);
        REQUIRE(test::wait_until([&] { return h.view("aa")->state == TransferState::Done; }));
        REQUIRE(g.file(h.view("aa")->drive_file_id)->content == "prepared-video");
        REQUIRE_FALSE(std::filesystem::exists(tmp.path / "staging" / "aa"));
    }
}
