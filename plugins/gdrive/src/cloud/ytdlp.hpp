#pragma once

// yt-dlp integration (docs/google-drive-spec.md §7.2–7.6): resolution with -J, the staged
// download command, progress parsing, and plan_transfer.

#include "cloud/wire/ytdlp.hpp"
#include "cloud/types.hpp"
#include "sdk/process.hpp"

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mpvx::cloud {

// --- Progress (fuzzed as fuzz_ytdlp_progress) ---
struct YtdlpProgress {
    std::string_view status;  // "downloading", "finished", …
    uint64_t downloaded{0};
    uint64_t total{0};        // total_bytes, else total_bytes_estimate; 0 = unknown
    double speed{0};          // bytes/s
    double eta{-1};           // seconds
};
inline constexpr std::string_view kProgressTemplate =
    "download:mpvx\t%(progress.status)s\t%(progress.downloaded_bytes)s\t%(progress.total_bytes)s\t"
    "%(progress.total_bytes_estimate)s\t%(progress.speed)s\t%(progress.eta)s";
// Total and allocation-free: any malformed line yields nullopt.
[[nodiscard]] std::optional<YtdlpProgress> parse_progress_line(std::string_view line) noexcept;

// --- Planning (§7.4) ---
struct TransferPlan {
    TransferKind kind{TransferKind::Direct};
    std::vector<std::string> format_ids;
    std::string media_url;  // direct only (expires: never persisted)
    std::map<std::string, std::string> http_headers;
    std::optional<uint64_t> size;
    std::string ext;
    std::string title;
    std::string source_key;  // "<extractor_key>:<id>" (dedupe, §7.8)
    std::string webpage_url;
    std::string thumbnail;
};
// Refuses live streams and DRM (§7.2) with ErrorCode::Refused.
[[nodiscard]] Result<TransferPlan> plan_transfer(const wire::ytdlp::InfoDict& info);
[[nodiscard]] Result<wire::ytdlp::InfoDict> parse_info_json(std::string_view json);
[[nodiscard]] Result<wire::ytdlp::Playlist> parse_playlist_json(std::string_view json);  // -J --flat-playlist

// --- Command lines (always "--" before the URL, §7.6) ---
// The cookies of one site, for yt-dlp's --cookies. Only in memory, never on the disk.
class CookieFile {
public:
    explicit CookieFile(std::string_view netscape);
    ~CookieFile();
    CookieFile(const CookieFile&) = delete;
    CookieFile& operator=(const CookieFile&) = delete;
    [[nodiscard]] int fd() const noexcept { return fd_; }  // -1 = it couldn't be made

private:
    int fd_{-1};
};

struct YtdlpConfig {
    std::string binary{"yt-dlp"};
    std::string cookies_from_browser{};            // a browser, or "" = none
    std::shared_ptr<const CookieFile> cookies{};   // or the cookies themselves
    std::string js_runtime{};                      // yt-dlp's --js-runtimes, "" = only what it finds
    // What to do about "Sign in to confirm …"
    std::string sign_in_hint{"This video needs a sign-in: set Settings › Cloud › Browser cookies."};
};
[[nodiscard]] std::vector<std::string> resolve_argv(const YtdlpConfig& c, std::string_view url, std::string_view format,
                                                    bool flat_playlist);
[[nodiscard]] std::vector<std::string> download_argv(const YtdlpConfig& c, std::string_view url,
                                                     const std::vector<std::string>& format_ids, bool mp4,
                                                     const std::string& staging, bool subtitles,
                                                     const std::vector<std::string>& sub_langs, bool have_ffmpeg);
// "bv*+ba/b", rewritten to single-file formats when ffmpeg is missing (§7.3).
[[nodiscard]] std::string effective_format(std::string_view configured, bool have_ffmpeg);

// --- Processes ---
using sdk::find_executable;
using sdk::ProcessResult;
using sdk::run_process;
// With `c.cookies`, if any.
[[nodiscard]] Result<ProcessResult> run_ytdlp(const YtdlpConfig& c, const std::vector<std::string>& argv, sdk::ProcessOptions options);
[[nodiscard]] std::string probe_ytdlp_version(const std::string& binary);

// --- Names (§7.8) ---
// Control characters stripped; truncated to 200 UTF-8 bytes on a code-point boundary.
[[nodiscard]] std::string sanitize_drive_name(std::string_view title, std::string_view ext);
[[nodiscard]] std::string mime_for_ext(std::string_view ext);

} // namespace mpvx::cloud
